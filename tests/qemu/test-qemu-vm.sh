#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Self-contained, rootless QEMU/KVM 3-VM end-to-end test suite for group-plane.
#
# Boots 3 Ubuntu 22.04 cloud-image VMs on /dev/kvm (Reflector + 2 Linux VMs,
# ~1.5 GiB RAM total, zero sudo required) over a private localhost virtual switch
# and verifies:
#   [1/7] Boot, cloud-init completion, and private vnet0 unicast connectivity
#   [2/7] Production systemd units (group-plane@.service with ProtectSystem=strict
#         + StateDirectory=group-plane + ExecReload), config validation, persisted gateway_id
#   [3/7] gp0 (tun) or lo (cloud) routing, rp_filter, nftables drop rules on vnet0
#   [4/7] Bidirectional mcast-dummy-driver + zero self-echo + tun-probe L3 matrix
#         (0.0.0.0 bind, send-only, no SO_REUSEADDR, real remote src_ip + unicast reply,
#          same-port isolation, non-239 multicast, 8192B jumbo UDP fragmentation)
#         + virtual-switch wire-level proof of zero multicast leaks on vnet0
#   [5/7] SIGUSR1 stats + systemctl reload (SIGHUP) without recreating gp0
#   [6/7] systemctl restart recovery + gateway_id persistence across restart
#   [7/7] Full VM1 reboot persistence (systemd, nftables, routes, gateway_id, RX/TX)
#
# Usage:
#   bash tests/qemu/test-qemu-vm.sh [--mode tun|cloud|all] [--skip-reboot] [--keep] [--build-in-vm]
#
# Environment overrides:
#   QEMU_BASE_IMG   Path to an existing Ubuntu 22.04 cloudimg qcow2 (skips download)
#   QEMU_CACHE_DIR  Cache directory for downloaded base image (default: ~/.cache/group-plane-qemu)
#   QEMU_RAM_MB     RAM per VM in MiB (default: 512)
#   QEMU_ALLOW_TCG  Set to 1 to fall back to TCG software emulation if /dev/kvm is absent
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

MODE="tun"
SKIP_REBOOT=0
KEEP_VMS=0
BUILD_IN_VM=0
QEMU_RAM_MB="${QEMU_RAM_MB:-512}"
QEMU_CACHE_DIR="${QEMU_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/group-plane-qemu}"
QEMU_BASE_IMG="${QEMU_BASE_IMG:-}"
QEMU_ALLOW_TCG="${QEMU_ALLOW_TCG:-0}"
UBUNTU_IMG_URL="https://cloud-images.ubuntu.com/jammy/current/jammy-server-cloudimg-amd64.img"

while [ $# -gt 0 ]; do
    case "$1" in
        --mode)        MODE="$2"; shift 2 ;;
        --skip-reboot) SKIP_REBOOT=1; shift ;;
        --keep)        KEEP_VMS=1; shift ;;
        --build-in-vm) BUILD_IN_VM=1; shift ;;
        -h|--help)
            sed -n '2,27p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 2
            ;;
    esac
done

case "$MODE" in
    tun|cloud|all) ;;
    *)
        echo "Invalid --mode '$MODE' (expected tun, cloud, or all)" >&2
        exit 2
        ;;
esac

if [ "$MODE" = "all" ]; then
    extra=()
    [ "$SKIP_REBOOT" -eq 1 ] && extra+=(--skip-reboot)
    [ "$BUILD_IN_VM" -eq 1 ] && extra+=(--build-in-vm)
    echo "================ Running QEMU suite: mode=tun ================"
    bash "$0" --mode tun "${extra[@]}"
    echo "================ Running QEMU suite: mode=cloud ================"
    bash "$0" --mode cloud "${extra[@]}"
    echo "ALL QEMU MODES (tun + cloud) PASSED"
    exit 0
fi

# ---------------------------------------------------------------------------
# Prerequisite checks
# ---------------------------------------------------------------------------
ISO_TOOL=""
if command -v genisoimage >/dev/null 2>&1; then
    ISO_TOOL="genisoimage"
elif command -v mkisofs >/dev/null 2>&1; then
    ISO_TOOL="mkisofs"
elif command -v xorriso >/dev/null 2>&1; then
    ISO_TOOL="xorriso"
else
    echo "ERROR: need genisoimage, mkisofs, or xorriso to build NoCloud seed ISOs" >&2
    exit 1
fi

for tool in qemu-system-x86_64 qemu-img python3 curl ssh ssh-keygen; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "ERROR: missing required tool '$tool'" >&2
        exit 1
    fi
done

QEMU_ACCEL_ARGS=()
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    QEMU_ACCEL_ARGS=(-accel kvm -cpu host)
elif [ "$QEMU_ALLOW_TCG" = "1" ]; then
    echo "WARN: /dev/kvm unavailable; falling back to slow TCG emulation" >&2
    QEMU_ACCEL_ARGS=(-accel tcg -cpu qemu64)
else
    echo "ERROR: /dev/kvm is not read/write accessible (add user to kvm group or set QEMU_ALLOW_TCG=1)" >&2
    exit 1
fi

# Auto-detect whether host glibc is compatible with Ubuntu 22.04 (glibc 2.35).
if [ "$BUILD_IN_VM" -eq 0 ]; then
    HOST_GLIBC="$(ldd --version 2>/dev/null | awk 'NR==1 { print $NF }' || echo "99.99")"
    if ! python3 -c '
import sys
hv = tuple(int(x) for x in sys.argv[1].strip().split(".")[:2])
sys.exit(0 if hv <= (2, 35) else 1)
' "$HOST_GLIBC"; then
        echo "Host glibc ($HOST_GLIBC) > Ubuntu 22.04 (2.35); switching to --build-in-vm"
        BUILD_IN_VM=1
    fi
fi

# ---------------------------------------------------------------------------
# Base cloud image acquisition
# ---------------------------------------------------------------------------
if [ -z "$QEMU_BASE_IMG" ]; then
    mkdir -p "$QEMU_CACHE_DIR"
    QEMU_BASE_IMG="$QEMU_CACHE_DIR/jammy-server-cloudimg-amd64.img"
    if [ ! -f "$QEMU_BASE_IMG" ]; then
        echo "=== Downloading Ubuntu 22.04 cloud image to $QEMU_BASE_IMG (cached once) ==="
        curl -fL --progress-bar "$UBUNTU_IMG_URL" -o "${QEMU_BASE_IMG}.part"
        mv "${QEMU_BASE_IMG}.part" "$QEMU_BASE_IMG"
    fi
elif [ ! -f "$QEMU_BASE_IMG" ]; then
    echo "ERROR: QEMU_BASE_IMG not found: $QEMU_BASE_IMG" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# Ephemeral workspace, ports, and process lifecycle
# ---------------------------------------------------------------------------
WORKDIR="$(mktemp -d -t gp-qemu-${MODE}-XXXXXX)"
HTTP_DIR="$WORKDIR/http"
mkdir -p "$HTTP_DIR"

SWITCH_PID=""
HTTP_PID=""
VM_PIDS=()

cleanup() {
    local rc=$?
    if [ "$KEEP_VMS" -eq 1 ]; then
        echo ""
        echo "=== --keep active: VMs left running in $WORKDIR ==="
        echo "  SSH Reflector: ssh -i $WORKDIR/id_ed25519 -o StrictHostKeyChecking=no -p $SSH_PORT_REF gpadmin@127.0.0.1"
        echo "  SSH VM0      : ssh -i $WORKDIR/id_ed25519 -o StrictHostKeyChecking=no -p $SSH_PORT_VM0 gpadmin@127.0.0.1"
        echo "  SSH VM1      : ssh -i $WORKDIR/id_ed25519 -o StrictHostKeyChecking=no -p $SSH_PORT_VM1 gpadmin@127.0.0.1"
        echo "  Stop manually: kill ${VM_PIDS[*]:-} $SWITCH_PID $HTTP_PID && rm -rf $WORKDIR"
        exit "$rc"
    fi
    for pid in "${VM_PIDS[@]:-}"; do
        [ -n "$pid" ] && kill "$pid" 2>/dev/null || true
    done
    [ -n "$SWITCH_PID" ] && kill "$SWITCH_PID" 2>/dev/null || true
    [ -n "$HTTP_PID" ] && kill "$HTTP_PID" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$WORKDIR"
    exit "$rc"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    for log in "$WORKDIR"/serial-*.log; do
        if [ -f "$log" ]; then
            echo "=== tail $log ===" >&2
            tail -n 30 "$log" >&2 || true
        fi
    done
    exit 1
}

# Allocate 5 free localhost TCP ports atomically
read -r HTTP_PORT SWITCH_PORT SSH_PORT_REF SSH_PORT_VM0 SSH_PORT_VM1 < <(python3 -c '
import socket
socks, ports = [], []
for _ in range(5):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    ports.append(str(s.getsockname()[1]))
    socks.append(s)
for s in socks:
    s.close()
print(" ".join(ports))
')

# ---------------------------------------------------------------------------
# Build and stage artifacts for VMs
# ---------------------------------------------------------------------------
echo "=== [0/7] Preparing binaries, SSH key, virtual switch, and seed ISOs (mode=$MODE) ==="

cp "$REPO_ROOT/deploy/systemd/group-plane.service" "$HTTP_DIR/group-plane.service"
cp "$REPO_ROOT/deploy/systemd/azure-vm-tun-setup.sh" "$HTTP_DIR/azure-vm-tun-setup.sh"
cp "$REPO_ROOT/deploy/systemd/azure-vm-mcast-setup.sh" "$HTTP_DIR/azure-vm-mcast-setup.sh"

if [ "$BUILD_IN_VM" -eq 0 ]; then
    make -C "$REPO_ROOT" -s all build/tun-probe
    cp "$REPO_ROOT/bin/group-plane" "$HTTP_DIR/group-plane"
    cp "$REPO_ROOT/bin/gpctl" "$HTTP_DIR/gpctl"
    cp "$REPO_ROOT/bin/mcast-dummy-driver" "$HTTP_DIR/mcast-dummy-driver"
    cp "$REPO_ROOT/build/tun-probe" "$HTTP_DIR/tun-probe"
else
    tar -C "$REPO_ROOT" -czf "$HTTP_DIR/src.tar.gz" \
        Makefile include src tests/mcast_dummy_driver.c tests/tun_probe.c
fi

ssh-keygen -t ed25519 -N "" -f "$WORKDIR/id_ed25519" -C "gp-qemu-test" >/dev/null
PUB_KEY="$(cat "$WORKDIR/id_ed25519.pub")"

SWITCH_STATS="$WORKDIR/switch.stats"
python3 "$SCRIPT_DIR/vnet_switch.py" \
    --host 127.0.0.1 --port "$SWITCH_PORT" --stats-file "$SWITCH_STATS" \
    >"$WORKDIR/switch.log" 2>&1 &
SWITCH_PID=$!

python3 -m http.server "$HTTP_PORT" --bind 127.0.0.1 --directory "$HTTP_DIR" \
    >"$WORKDIR/http.log" 2>&1 &
HTTP_PID=$!

# Give switch/http server a moment to bind
sleep 0.3
kill -0 "$SWITCH_PID" 2>/dev/null || fail "vnet_switch failed to start"
kill -0 "$HTTP_PID" 2>/dev/null || fail "HTTP artifact server failed to start"

# ---------------------------------------------------------------------------
# Helpers for NoCloud seed ISOs and QEMU launch
# ---------------------------------------------------------------------------
make_seed_iso() {
    local dir="$1" out="$2"
    if [ "$ISO_TOOL" = "xorriso" ]; then
        xorriso -as mkisofs -output "$out" -volid cidata -joliet -rock "$dir" >/dev/null 2>&1
    else
        "$ISO_TOOL" -output "$out" -volid cidata -joliet -rock "$dir" >/dev/null 2>&1
    fi
}

write_netplan() {
    local path="$1" mgmt_mac="$2" vnet_mac="$3" vnet_ip="$4"
    cat >"$path" <<EOF
version: 2
ethernets:
  mgmt0:
    match:
      macaddress: "${mgmt_mac}"
    set-name: mgmt0
    dhcp4: true
  vnet0:
    match:
      macaddress: "${vnet_mac}"
    set-name: vnet0
    addresses:
      - ${vnet_ip}/24
EOF
}

emit_install_bins_snippet() {
    if [ "$BUILD_IN_VM" -eq 0 ]; then
        cat <<EOF
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/group-plane" -o /usr/local/bin/group-plane
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/gpctl" -o /usr/local/bin/gpctl
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/mcast-dummy-driver" -o /usr/local/bin/mcast-dummy-driver
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/tun-probe" -o /usr/local/bin/tun-probe
    chmod 0755 /usr/local/bin/group-plane /usr/local/bin/gpctl /usr/local/bin/mcast-dummy-driver /usr/local/bin/tun-probe
EOF
    else
        cat <<EOF
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq gcc make libc6-dev
    mkdir -p /tmp/gp-src
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/src.tar.gz" | tar -xz -C /tmp/gp-src
    make -C /tmp/gp-src all build/tun-probe
    install -m 0755 /tmp/gp-src/bin/group-plane /usr/local/bin/group-plane
    install -m 0755 /tmp/gp-src/bin/gpctl /usr/local/bin/gpctl
    install -m 0755 /tmp/gp-src/bin/mcast-dummy-driver /usr/local/bin/mcast-dummy-driver
    install -m 0755 /tmp/gp-src/build/tun-probe /usr/local/bin/tun-probe
    rm -rf /tmp/gp-src
EOF
    fi
}

create_reflector_seed() {
    local d="$WORKDIR/seed-ref"
    mkdir -p "$d"
    cat >"$d/meta-data" <<'EOF'
instance-id: gp-qemu-ref-01
local-hostname: gp-qemu-ref
EOF
    write_netplan "$d/network-config" "52:54:00:50:01:10" "52:54:00:50:02:10" "10.50.1.10"
    cat >"$d/user-data" <<EOF
#cloud-config
users:
  - name: gpadmin
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - ${PUB_KEY}

write_files:
  - path: /etc/group-plane/reflector.conf
    permissions: "0644"
    content: |
      role = reflector
      cluster_id = 1001
      bind_addr = 0.0.0.0
      data_port = 7000
      ctrl_port = 7001
      max_payload = 1350
      hb_interval_ms = 1000
      hb_miss_limit = 3
      log_level = info

runcmd:
  - |
    set -eux
$(emit_install_bins_snippet)
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/group-plane.service" -o /etc/systemd/system/group-plane@.service
    systemctl daemon-reload
    systemctl enable --now group-plane@reflector.service
EOF
    make_seed_iso "$d" "$WORKDIR/seed-ref.iso"
}

create_gw_seed() {
    local idx="$1" ip="$2" mgmt_mac="$3" vnet_mac="$4"
    local name="gp-qemu-${idx}"
    local d="$WORKDIR/seed-vm${idx}"
    local setup_script="azure-vm-tun-setup.sh"
    local dummy_iface="0.0.0.0"
    if [ "$MODE" = "cloud" ]; then
        setup_script="azure-vm-mcast-setup.sh"
        dummy_iface="127.0.0.1"
    fi

    mkdir -p "$d"
    cat >"$d/meta-data" <<EOF
instance-id: ${name}-01
local-hostname: ${name}
EOF
    write_netplan "$d/network-config" "$mgmt_mac" "$vnet_mac" "$ip"

    local mode_conf_lines
    if [ "$MODE" = "tun" ]; then
        mode_conf_lines="      tun_iface = gp0
      tun_addr = auto
      igmp_query_ms = 10000"
    else
        mode_conf_lines="      group = feed-a 5000 239.1.1.10"
    fi

    cat >"$d/user-data" <<EOF
#cloud-config
users:
  - name: gpadmin
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - ${PUB_KEY}

write_files:
  - path: /etc/group-plane/${MODE}.conf
    permissions: "0644"
    content: |
      role = ${MODE}
      cluster_id = 1001
      gateway_id = auto
      gateway_id_file = /var/lib/group-plane/gateway_id
      bind_addr = 0.0.0.0
      data_port = 7000
      ctrl_port = 7001
      reflector_active = 10.50.1.10:7000:7001
${mode_conf_lines}
      max_payload = 1350
      hb_interval_ms = 1000
      hb_miss_limit = 3
      log_level = info

  - path: /etc/systemd/system/group-plane-net.service
    permissions: "0644"
    content: |
      [Unit]
      Description=Configure group-plane multicast routing and nftables guard
      After=network-online.target
      Wants=network-online.target

      [Service]
      Type=oneshot
      RemainAfterExit=yes
      ExecStart=/usr/local/sbin/group-plane-mcast-setup.sh vnet0

      [Install]
      WantedBy=multi-user.target

  - path: /etc/systemd/system/group-plane@.service.d/net-order.conf
    permissions: "0644"
    content: |
      [Unit]
      After=group-plane-net.service
      Requires=group-plane-net.service

  - path: /etc/systemd/system/mcast-dummy-driver.service
    permissions: "0644"
    content: |
      [Unit]
      Description=Group Plane Multicast Dummy Driver
      After=group-plane@${MODE}.service
      Wants=group-plane@${MODE}.service

      [Service]
      Type=simple
      ExecStart=/usr/local/bin/mcast-dummy-driver -g 239.1.1.10 -p 5000 -i ${dummy_iface} -n ${name} -t 1000 -l info
      Restart=always
      RestartSec=1s

      [Install]
      WantedBy=multi-user.target

runcmd:
  - |
    set -eux
    if ! command -v nft >/dev/null 2>&1; then
      export DEBIAN_FRONTEND=noninteractive
      apt-get update -qq
      apt-get install -y -qq nftables
    fi
$(emit_install_bins_snippet)
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/group-plane.service" -o /etc/systemd/system/group-plane@.service
    curl -fsSL "http://10.0.2.2:${HTTP_PORT}/${setup_script}" -o /usr/local/sbin/group-plane-mcast-setup.sh
    chmod 0755 /usr/local/sbin/group-plane-mcast-setup.sh
    systemctl daemon-reload
    systemctl enable --now group-plane-net.service
    systemctl enable --now group-plane@${MODE}.service
    systemctl enable --now mcast-dummy-driver.service
EOF
    make_seed_iso "$d" "$WORKDIR/seed-vm${idx}.iso"
}

launch_vm() {
    local name="$1" seed_iso="$2" ssh_port="$3" mgmt_mac="$4" vnet_mac="$5"
    local disk="$WORKDIR/disk-${name}.qcow2"
    qemu-img create -q -f qcow2 -b "$QEMU_BASE_IMG" -F qcow2 "$disk" 4G

    qemu-system-x86_64 \
        "${QEMU_ACCEL_ARGS[@]}" \
        -m "$QEMU_RAM_MB" \
        -smp 1 \
        -display none \
        -serial "file:$WORKDIR/serial-${name}.log" \
        -monitor none \
        -drive "file=${disk},format=qcow2,if=virtio,cache=writeback" \
        -drive "file=${seed_iso},media=cdrom,readonly=on,if=virtio" \
        -netdev "user,id=mgmt,hostfwd=tcp:127.0.0.1:${ssh_port}-:22" \
        -device "virtio-net-pci,netdev=mgmt,mac=${mgmt_mac}" \
        -netdev "socket,id=vnet,connect=127.0.0.1:${SWITCH_PORT}" \
        -device "virtio-net-pci,netdev=vnet,mac=${vnet_mac}" \
        -device virtio-rng-pci \
        >/dev/null 2>&1 &
    VM_PIDS+=("$!")
}

create_reflector_seed
create_gw_seed 0 "10.50.1.20" "52:54:00:50:01:20" "52:54:00:50:02:20"
create_gw_seed 1 "10.50.1.21" "52:54:00:50:01:21" "52:54:00:50:02:21"

launch_vm "ref" "$WORKDIR/seed-ref.iso" "$SSH_PORT_REF" "52:54:00:50:01:10" "52:54:00:50:02:10"
launch_vm "vm0" "$WORKDIR/seed-vm0.iso" "$SSH_PORT_VM0" "52:54:00:50:01:20" "52:54:00:50:02:20"
launch_vm "vm1" "$WORKDIR/seed-vm1.iso" "$SSH_PORT_VM1" "52:54:00:50:01:21" "52:54:00:50:02:21"

# ---------------------------------------------------------------------------
# SSH helpers
# ---------------------------------------------------------------------------
SSH_OPTS=(
    -i "$WORKDIR/id_ed25519"
    -o BatchMode=yes
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o ConnectTimeout=5
    -o LogLevel=ERROR
)

rsh() {
    local port="$1"; shift
    ssh "${SSH_OPTS[@]}" -p "$port" gpadmin@127.0.0.1 "$@"
}

wait_ssh() {
    local label="$1" port="$2" max_wait="${3:-240}"
    local start
    start="$(date +%s)"
    while true; do
        if rsh "$port" "true" 2>/dev/null; then
            return 0
        fi
        if [ $(( $(date +%s) - start )) -ge "$max_wait" ]; then
            fail "Timed out waiting for SSH on $label (port $port)"
        fi
        sleep 2
    done
}

# ---------------------------------------------------------------------------
# [1/7] Boot, cloud-init completion, and vnet0 unicast connectivity
# ---------------------------------------------------------------------------
echo "=== [1/7] Waiting for SSH, cloud-init, and vnet0 connectivity on all 3 VMs ==="
for spec in "ref:$SSH_PORT_REF" "vm0:$SSH_PORT_VM0" "vm1:$SSH_PORT_VM1"; do
    label="${spec%%:*}"
    port="${spec##*:}"
    echo "  Waiting for SSH on $label (127.0.0.1:$port)..."
    wait_ssh "$label" "$port" 240
    echo "  Waiting for cloud-init on $label..."
    if ! rsh "$port" "sudo cloud-init status --wait >/dev/null || sudo cloud-init status | grep -Eq 'status: done'"; then
        echo "  cloud-init output on $label:" >&2
        rsh "$port" "sudo tail -n 40 /var/log/cloud-init-output.log" >&2 || true
        fail "cloud-init failed on $label"
    fi
done

rsh "$SSH_PORT_VM0" "ping -c 2 -W 2 10.50.1.10 >/dev/null && ping -c 2 -W 2 10.50.1.21 >/dev/null" \
    || fail "vnet0 unicast ping between VMs failed"
echo "  OK: all 3 VMs booted and communicating over vnet0 (10.50.1.10 / .20 / .21)"

# ---------------------------------------------------------------------------
# [2/7] Production systemd units, config validation, gateway_id persistence
# ---------------------------------------------------------------------------
echo "=== [2/7] Verifying systemd units, config validation, and StateDirectory gateway_id ==="
check_unit() {
    local label="$1" port="$2" unit="$3"
    rsh "$port" "systemctl is-enabled --quiet '$unit'" || fail "$label: $unit not enabled"
    rsh "$port" "systemctl is-active --quiet '$unit'" || fail "$label: $unit not active"
    echo "  OK $label: $unit (enabled + active)"
}

check_unit "ref" "$SSH_PORT_REF" "group-plane@reflector.service"
rsh "$SSH_PORT_REF" "/usr/local/bin/group-plane -t -c /etc/group-plane/reflector.conf" \
    || fail "ref: config validation failed"

GW0_ID=""
GW1_ID=""
for spec in "vm0:$SSH_PORT_VM0" "vm1:$SSH_PORT_VM1"; do
    label="${spec%%:*}"
    port="${spec##*:}"
    check_unit "$label" "$port" "group-plane-net.service"
    check_unit "$label" "$port" "group-plane@${MODE}.service"
    check_unit "$label" "$port" "mcast-dummy-driver.service"
    rsh "$port" "/usr/local/bin/group-plane -t -c /etc/group-plane/${MODE}.conf" \
        || fail "$label: ${MODE}.conf validation failed"
    gwid="$(rsh "$port" "sudo cat /var/lib/group-plane/gateway_id 2>/dev/null" | tr -d '[:space:]')"
    [ -n "$gwid" ] && [ "$gwid" != "0" ] || fail "$label: /var/lib/group-plane/gateway_id missing or zero (StateDirectory broken?)"
    echo "  OK $label: persisted gateway_id=$gwid"
    if [ "$label" = "vm0" ]; then GW0_ID="$gwid"; else GW1_ID="$gwid"; fi
done
[ "$GW0_ID" != "$GW1_ID" ] || fail "VM0 and VM1 collided on gateway_id=$GW0_ID"

# ---------------------------------------------------------------------------
# [3/7] Routing, gp0/lo flags, rp_filter, and nftables unicast-only guard
# ---------------------------------------------------------------------------
echo "=== [3/7] Verifying interface routing, rp_filter, and nftables guard ==="
check_vm_net() {
    local label="$1" port="$2" expected_ip="$3"
    local rt nft_out
    nft_out="$(rsh "$port" "sudo nft list table inet group_plane")"
    echo "$nft_out" | grep -q 'oifname "vnet0"' || fail "$label: nft missing vnet0 rule: $nft_out"
    echo "$nft_out" | grep -q 'drop' || fail "$label: nft missing drop verdict"

    if [ "$MODE" = "tun" ]; then
        local chk rpf rt_228 rt_ll
        chk="$(rsh "$port" "/usr/local/bin/tun-probe check-iface gp0")"
        echo "  $label gp0: $chk"
        echo "$chk" | grep -q 'mtu=1350' || fail "$label: gp0 MTU != 1350 ($chk)"
        echo "$chk" | grep -q 'up=1' || fail "$label: gp0 not UP ($chk)"
        echo "$chk" | grep -q 'loopback=0' || fail "$label: gp0 has IFF_LOOPBACK ($chk)"
        echo "$chk" | grep -q 'multicast=1' || fail "$label: gp0 missing IFF_MULTICAST ($chk)"
        local gp0_addr
        gp0_addr="$(rsh "$port" "ip -4 -o addr show dev gp0")"
        echo "$gp0_addr" | grep -q "inet ${expected_ip}/32" || fail "$label: gp0 IP != ${expected_ip}/32 ($gp0_addr)"

        rt="$(rsh "$port" "ip route get 239.1.1.10")"
        echo "$rt" | grep -q " dev gp0 " || fail "$label: 239.1.1.10 not routed to gp0 ($rt)"
        rt_228="$(rsh "$port" "ip route get 228.6.7.8")"
        echo "$rt_228" | grep -q " dev gp0 " || fail "$label: 228.6.7.8 not routed to gp0 ($rt_228)"
        rt_ll="$(rsh "$port" "ip route get 224.0.0.251")"
        echo "$rt_ll" | grep -qv " dev gp0 " || fail "$label: link-local 224.0.0.251 stolen by gp0 ($rt_ll)"

        rpf="$(rsh "$port" "cat /proc/sys/net/ipv4/conf/gp0/rp_filter")"
        [ "$rpf" != "1" ] || fail "$label: strict rp_filter=1 on gp0"
        echo "$nft_out" | grep -q "224.0.0.0/4" || fail "$label: nft missing 224.0.0.0/4 drop rule"
        echo "  OK $label: gp0 ($expected_ip/32, MTU 1350, rp_filter=$rpf) + non-link-local routes + nft vnet0 drop"
    else
        rt="$(rsh "$port" "ip route get 239.1.1.10")"
        echo "$rt" | grep -q " dev lo " || fail "$label: 239.1.1.10 not routed to lo ($rt)"
        echo "$nft_out" | grep -q "239.0.0.0/8" || fail "$label: nft missing 239.0.0.0/8 drop rule"
        echo "  OK $label: 239.1.1.10 -> lo + nft vnet0 drop"
    fi
}
check_vm_net "vm0" "$SSH_PORT_VM0" "10.50.1.20"
check_vm_net "vm1" "$SSH_PORT_VM1" "10.50.1.21"

# ---------------------------------------------------------------------------
# [4/7] Bidirectional multicast, zero self-echo, tun-probe L3 matrix, zero leaks
# ---------------------------------------------------------------------------
echo "=== [4/7] Verifying bidirectional multicast and dataplane guarantees ==="
sleep 6

count_rx() {
    local port="$1" from_node="$2"
    rsh "$port" "sudo journalctl -u mcast-dummy-driver --no-pager | grep -c 'RX .*payload=\"dummy node=${from_node} ' || true"
}

RX_0_FROM_1="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
RX_0_SELF="$(count_rx "$SSH_PORT_VM0" "gp-qemu-0")"
RX_1_FROM_0="$(count_rx "$SSH_PORT_VM1" "gp-qemu-0")"
RX_1_SELF="$(count_rx "$SSH_PORT_VM1" "gp-qemu-1")"

echo "  VM0 RX from VM1: $RX_0_FROM_1 (self-echo: $RX_0_SELF)"
echo "  VM1 RX from VM0: $RX_1_FROM_0 (self-echo: $RX_1_SELF)"
[ "$RX_0_FROM_1" -ge 3 ] || fail "VM0 received too few packets from VM1 ($RX_0_FROM_1)"
[ "$RX_1_FROM_0" -ge 3 ] || fail "VM1 received too few packets from VM0 ($RX_1_FROM_0)"
[ "$RX_0_SELF" -eq 0 ] || fail "VM0 saw self-echo loop ($RX_0_SELF)"
[ "$RX_1_SELF" -eq 0 ] || fail "VM1 saw self-echo loop ($RX_1_SELF)"

if [ "$MODE" = "tun" ]; then
    echo "  Running tun-probe L3 assertions across VM0 <-> VM1..."

    # 4a: 0.0.0.0 bind + no SO_REUSEADDR + send-only + real remote src_ip + unicast reply
    rsh "$SSH_PORT_VM1" "/usr/local/bin/tun-probe recv 239.20.0.1 6100 any 0 10000 PONG-FROM-VM1 > /tmp/probe-4a.out 2>&1 &"
    sleep 1
    SEND_4A="$(rsh "$SSH_PORT_VM0" "/usr/local/bin/tun-probe send 239.20.0.1 6100 64 HELLO-4A 5000")"
    sleep 1
    RECV_4A="$(rsh "$SSH_PORT_VM1" "cat /tmp/probe-4a.out")"
    echo "    4a recv: $RECV_4A"
    echo "    4a send: $(echo "$SEND_4A" | tr '\n' ' ')"
    echo "$RECV_4A" | grep -q "RX src=10.50.1.20:" || fail "4a: real remote src_ip 10.50.1.20 not preserved ($RECV_4A)"
    echo "$RECV_4A" | grep -q "head=HELLO-4A" || fail "4a: payload mismatch ($RECV_4A)"
    echo "$SEND_4A" | grep -q "REPLY_RX src=10.50.1.21:6100 payload=PONG-FROM-VM1" \
        || fail "4a: unicast reply back to real sender failed ($SEND_4A)"

    # 4b: Same UDP port (5500) on two distinct multicast IPs (zero crosstalk)
    rsh "$SSH_PORT_VM1" "/usr/local/bin/tun-probe recv 239.10.0.1 5500 mcast 1 8000 > /tmp/probe-4b1.out 2>&1 & /usr/local/bin/tun-probe recv 239.10.0.2 5500 mcast 1 8000 > /tmp/probe-4b2.out 2>&1 &"
    sleep 1
    rsh "$SSH_PORT_VM0" "/usr/local/bin/tun-probe send 239.10.0.1 5500 40 ONLY-GROUP-ONE >/dev/null"
    rsh "$SSH_PORT_VM0" "/usr/local/bin/tun-probe send 239.10.0.2 5500 40 ONLY-GROUP-TWO >/dev/null"
    sleep 1
    R4B1="$(rsh "$SSH_PORT_VM1" "cat /tmp/probe-4b1.out")"
    R4B2="$(rsh "$SSH_PORT_VM1" "cat /tmp/probe-4b2.out")"
    echo "$R4B1" | grep -q "head=ONLY-GROUP-ONE" || fail "4b: group 1 missed ($R4B1)"
    echo "$R4B2" | grep -q "head=ONLY-GROUP-TWO" || fail "4b: group 2 missed ($R4B2)"
    echo "$R4B1" | grep -qv "ONLY-GROUP-TWO" || fail "4b: crosstalk on group 1 ($R4B1)"
    echo "$R4B2" | grep -qv "ONLY-GROUP-ONE" || fail "4b: crosstalk on group 2 ($R4B2)"
    echo "    4b same-port isolation: PASS"

    # 4c: Non-239 multicast range (228.6.7.8:6000)
    rsh "$SSH_PORT_VM1" "/usr/local/bin/tun-probe recv 228.6.7.8 6000 any 0 8000 > /tmp/probe-4c.out 2>&1 &"
    sleep 1
    rsh "$SSH_PORT_VM0" "/usr/local/bin/tun-probe send 228.6.7.8 6000 48 NON239-OK >/dev/null"
    sleep 1
    R4C="$(rsh "$SSH_PORT_VM1" "cat /tmp/probe-4c.out")"
    echo "$R4C" | grep -q "head=NON239-OK" || fail "4c: non-239 multicast failed ($R4C)"
    echo "    4c non-239 (228.6.7.8:6000): PASS"

    # 4d: Jumbo 8192-byte UDP fragmentation over gp0 (MTU 1350) & kernel reassembly
    rsh "$SSH_PORT_VM1" "/usr/local/bin/tun-probe recv 239.30.0.1 6200 any 0 8000 > /tmp/probe-4d.out 2>&1 &"
    sleep 1
    TX_JUMBO="$(rsh "$SSH_PORT_VM0" "/usr/local/bin/tun-probe send 239.30.0.1 6200 8192 JUMBO8K")"
    sleep 1
    RX_JUMBO="$(rsh "$SSH_PORT_VM1" "cat /tmp/probe-4d.out")"
    TX_HASH="$(echo "$TX_JUMBO" | sed -n 's/.*hash=\([0-9a-f]*\).*/\1/p')"
    echo "$RX_JUMBO" | grep -q "len=8192 hash=${TX_HASH}" \
        || fail "4d: jumbo 8192B hash mismatch (tx=$TX_JUMBO rx=$RX_JUMBO)"
    echo "    4d jumbo 8192B fragmentation/reassembly (hash=${TX_HASH}): PASS"
fi

# Verify at the virtual switch itself that ZERO non-link-local IPv4 multicast frames leaked onto vnet0
kill -USR1 "$SWITCH_PID" 2>/dev/null || true
sleep 0.2
SW_STATS="$(cat "$SWITCH_STATS" 2>/dev/null || echo "")"
echo "  Virtual switch wire stats: $SW_STATS"
echo "$SW_STATS" | grep -q "mcast_leaks=0" || fail "Multicast leaked onto vnet0 virtual wire ($SW_STATS)"

# ---------------------------------------------------------------------------
# [5/7] SIGUSR1 stats + SIGHUP live reload via systemctl reload
# ---------------------------------------------------------------------------
echo "=== [5/7] Verifying SIGUSR1 counters and systemctl reload (SIGHUP) ==="
rsh "$SSH_PORT_REF" "sudo pkill -USR1 -x group-plane"
rsh "$SSH_PORT_VM0" "sudo pkill -USR1 -x group-plane"
rsh "$SSH_PORT_VM1" "sudo pkill -USR1 -x group-plane"
sleep 1

REF_STAT="$(rsh "$SSH_PORT_REF" "sudo journalctl -u group-plane@reflector --no-pager | grep 'reflector stats:' | tail -n 1")"
GW0_STAT="$(rsh "$SSH_PORT_VM0" "sudo journalctl -u group-plane@${MODE} --no-pager | grep 'stats:' | tail -n 1")"
GW1_STAT="$(rsh "$SSH_PORT_VM1" "sudo journalctl -u group-plane@${MODE} --no-pager | grep 'stats:' | tail -n 1")"

echo "  Reflector: $REF_STAT"
echo "  VM0 GW   : $GW0_STAT"
echo "  VM1 GW   : $GW1_STAT"

echo "$REF_STAT" | grep -q 'active_gws=2 ' || fail "reflector active_gws != 2 ($REF_STAT)"
echo "$REF_STAT" | grep -q 'drop_cluster=0 drop_frame=0 drop_oversize=0 drop_tx=0' \
    || fail "reflector reported non-zero drops ($REF_STAT)"
for line in "$GW0_STAT" "$GW1_STAT"; do
    echo "$line" | grep -q 'bad_src=0 bad_cluster=0 oversize=0' \
        || fail "gateway reported errors ($line)"
done

if [ "$MODE" = "tun" ]; then
    GP0_IDX_BEFORE="$(rsh "$SSH_PORT_VM0" "cat /sys/class/net/gp0/ifindex")"
fi
BEFORE_RELOAD="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
rsh "$SSH_PORT_VM0" "sudo systemctl reload group-plane@${MODE}.service"
sleep 4
check_unit "vm0" "$SSH_PORT_VM0" "group-plane@${MODE}.service"
if [ "$MODE" = "tun" ]; then
    GP0_IDX_AFTER="$(rsh "$SSH_PORT_VM0" "cat /sys/class/net/gp0/ifindex")"
    [ "$GP0_IDX_BEFORE" = "$GP0_IDX_AFTER" ] \
        || fail "gp0 was recreated during SIGHUP reload ($GP0_IDX_BEFORE -> $GP0_IDX_AFTER)"
fi
AFTER_RELOAD="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
echo "  VM0 RX across systemctl reload (SIGHUP): ${BEFORE_RELOAD} -> ${AFTER_RELOAD}"
[ "$AFTER_RELOAD" -gt "$BEFORE_RELOAD" ] || fail "VM0 stopped receiving after systemctl reload"

# ---------------------------------------------------------------------------
# [6/7] systemctl restart recovery + gateway_id persistence
# ---------------------------------------------------------------------------
echo "=== [6/7] Verifying systemctl restart recovery and gateway_id persistence ==="
BEFORE_RESTART="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
rsh "$SSH_PORT_VM0" "sudo systemctl restart group-plane@${MODE}.service"
sleep 5
check_unit "vm0" "$SSH_PORT_VM0" "group-plane@${MODE}.service"
GW0_ID_AFTER="$(rsh "$SSH_PORT_VM0" "sudo cat /var/lib/group-plane/gateway_id" | tr -d '[:space:]')"
[ "$GW0_ID_AFTER" = "$GW0_ID" ] || fail "VM0 gateway_id changed across restart ($GW0_ID -> $GW0_ID_AFTER)"
AFTER_RESTART="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
echo "  VM0 RX across restart: ${BEFORE_RESTART} -> ${AFTER_RESTART} (gateway_id=$GW0_ID_AFTER preserved)"
[ "$AFTER_RESTART" -gt "$BEFORE_RESTART" ] || fail "VM0 did not resume RX after restart"

# ---------------------------------------------------------------------------
# [7/7] Full VM reboot persistence on VM1
# ---------------------------------------------------------------------------
if [ "$SKIP_REBOOT" -eq 1 ]; then
    echo "=== [7/7] Skipping VM1 reboot persistence test (--skip-reboot) ==="
else
    echo "=== [7/7] Verifying full VM1 reboot persistence ==="
    OLD_BOOT_ID="$(rsh "$SSH_PORT_VM1" "cat /proc/sys/kernel/random/boot_id")"
    BEFORE_REBOOT_VM0="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
    rsh "$SSH_PORT_VM1" "sudo nohup reboot >/dev/null 2>&1 &" || true
    sleep 4

    start="$(date +%s)"
    while true; do
        NEW_BOOT_ID="$(rsh "$SSH_PORT_VM1" "cat /proc/sys/kernel/random/boot_id" 2>/dev/null || true)"
        if [ -n "$NEW_BOOT_ID" ] && [ "$NEW_BOOT_ID" != "$OLD_BOOT_ID" ]; then
            echo "  VM1 rebooted cleanly (boot_id ${OLD_BOOT_ID:0:8} -> ${NEW_BOOT_ID:0:8})"
            break
        fi
        if [ $(( $(date +%s) - start )) -ge 240 ]; then
            fail "Timed out waiting for VM1 to finish rebooting"
        fi
        sleep 3
    done

    # Wait for multi-user boot units (group-plane-net -> group-plane@ -> mcast-dummy-driver)
    for _ in $(seq 1 30); do
        if rsh "$SSH_PORT_VM1" "systemctl is-active --quiet mcast-dummy-driver.service" 2>/dev/null; then
            break
        fi
        sleep 1
    done

    check_unit "vm1" "$SSH_PORT_VM1" "group-plane-net.service"
    check_unit "vm1" "$SSH_PORT_VM1" "group-plane@${MODE}.service"
    check_unit "vm1" "$SSH_PORT_VM1" "mcast-dummy-driver.service"
    check_vm_net "vm1" "$SSH_PORT_VM1" "10.50.1.21"

    GW1_ID_AFTER="$(rsh "$SSH_PORT_VM1" "sudo cat /var/lib/group-plane/gateway_id" | tr -d '[:space:]')"
    [ "$GW1_ID_AFTER" = "$GW1_ID" ] || fail "VM1 gateway_id changed across reboot ($GW1_ID -> $GW1_ID_AFTER)"

    sleep 6
    AFTER_REBOOT_VM0="$(count_rx "$SSH_PORT_VM0" "gp-qemu-1")"
    AFTER_REBOOT_VM1="$(rsh "$SSH_PORT_VM1" "sudo journalctl -b -u mcast-dummy-driver --no-pager | grep -c 'RX .*payload=\"dummy node=gp-qemu-0 ' || true")"
    echo "  Post-reboot RX: VM0 from VM1 (${BEFORE_REBOOT_VM0} -> ${AFTER_REBOOT_VM0}), VM1 current-boot RX from VM0: ${AFTER_REBOOT_VM1} (gateway_id=$GW1_ID_AFTER preserved)"
    [ "$AFTER_REBOOT_VM0" -gt "$BEFORE_REBOOT_VM0" ] || fail "VM0 did not receive fresh packets after VM1 reboot"
    [ "$AFTER_REBOOT_VM1" -ge 2 ] || fail "VM1 did not receive packets from VM0 after reboot ($AFTER_REBOOT_VM1)"
fi

echo "PASS: Rootless QEMU/KVM VM E2E suite succeeded (mode=$MODE)"
