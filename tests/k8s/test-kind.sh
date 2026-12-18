#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end Kubernetes (kind) test for group-plane pod sidecars.
#
# Topology (single local kind cluster, no cloud required):
#   - 1 control-plane + 2 worker nodes
#   - 1 reflector pod (role = reflector, cluster_id = 1001)
#   - 2 workload pods scheduled on distinct worker nodes (podAntiAffinity),
#     each with:
#       * initContainer (NET_ADMIN): lo multicast on + 239.0.0.0/8 dev lo
#       * group-plane sidecar (role = cloud, gateway_id derived from podIP)
#       * app container (mcast-dummy-driver on 239.1.1.10:5000 via 127.0.0.1)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

CLUSTER_NAME="${CLUSTER_NAME:-gp-test}"
IMAGE="${IMAGE:-group-plane:kind-test}"
NAMESPACE="${NAMESPACE:-group-plane}"
SKIP_BUILD="${SKIP_BUILD:-0}"
KEEP_CLUSTER="${KEEP_CLUSTER:-0}"
KCTX="kind-${CLUSTER_NAME}"

fail() {
    echo "FAIL: $*" >&2
    echo "--- Diagnostic dump ---" >&2
    kubectl --context "$KCTX" -n "$NAMESPACE" get pods -o wide >&2 || true
    for p in $(kubectl --context "$KCTX" -n "$NAMESPACE" get pods -o name 2>/dev/null || true); do
        echo "=== logs for $p ===" >&2
        kubectl --context "$KCTX" -n "$NAMESPACE" logs "$p" --all-containers --tail=40 >&2 || true
    done
    exit 1
}

cleanup() {
    if [ "$KEEP_CLUSTER" != "1" ]; then
        echo "[cleanup] deleting kind cluster '$CLUSTER_NAME'"
        kind delete cluster --name "$CLUSTER_NAME" >/dev/null 2>&1 || true
    else
        echo "[cleanup] KEEP_CLUSTER=1 set; leaving cluster '$CLUSTER_NAME' running"
    fi
}
trap cleanup EXIT

echo "=== [1/6] Build image and create 2-worker kind cluster ==="
if [ "$SKIP_BUILD" != "1" ]; then
    docker build -f "$REPO_ROOT/deploy/k8s/Dockerfile" -t "$IMAGE" "$REPO_ROOT"
fi

if kind get clusters | grep -qx "$CLUSTER_NAME"; then
    kind delete cluster --name "$CLUSTER_NAME"
fi

kind create cluster --name "$CLUSTER_NAME" --config "$SCRIPT_DIR/kind-config.yaml" --wait 120s
kind load docker-image "$IMAGE" --name "$CLUSTER_NAME"

echo "=== [2/6] Deploy in-cluster reflector pod ==="
kubectl --context "$KCTX" create namespace "$NAMESPACE"

kubectl --context "$KCTX" -n "$NAMESPACE" apply -f - <<EOF
apiVersion: v1
kind: ConfigMap
metadata:
  name: group-plane-reflector-conf
data:
  reflector.conf: |
    role = reflector
    cluster_id = any
    bind_addr = 0.0.0.0
    data_port = 7000
    ctrl_port = 7001
    max_payload = 1350
    hb_interval_ms = 1000
    hb_miss_limit = 3
    log_level = debug
---
apiVersion: v1
kind: Pod
metadata:
  name: group-plane-reflector
  labels:
    app: group-plane-reflector
spec:
  containers:
    - name: reflector
      image: ${IMAGE}
      imagePullPolicy: Never
      command:
        - /bin/sh
        - -ec
        - |
          # Small supervisor so the test can cleanly stop/restart reflector
          # at the same Pod IP to verify no-leak + heartbeat re-registration.
          while true; do
            while [ -f /tmp/reflector.paused ]; do
              sleep 0.2
            done
            /usr/local/bin/group-plane -c /etc/group-plane/reflector.conf &
            GP_PID=\$!
            echo "\$GP_PID" > /tmp/gp.pid
            wait "\$GP_PID" || true
            rm -f /tmp/gp.pid
            sleep 0.2
          done
      volumeMounts:
        - name: conf
          mountPath: /etc/group-plane
          readOnly: true
  volumes:
    - name: conf
      configMap:
        name: group-plane-reflector-conf
EOF

kubectl --context "$KCTX" -n "$NAMESPACE" wait --for=condition=Ready pod/group-plane-reflector --timeout=90s
REFLECTOR_IP="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod group-plane-reflector -o jsonpath='{.status.podIP}')"
[ -n "$REFLECTOR_IP" ] || fail "reflector pod IP is empty"
echo "Reflector ready at Pod IP: $REFLECTOR_IP"

echo "=== [3/6] Deploy two sidecar multicast workload pods on distinct worker nodes ==="
kubectl --context "$KCTX" -n "$NAMESPACE" apply -f - <<EOF
apiVersion: v1
kind: ConfigMap
metadata:
  name: group-plane-sidecar-template
data:
  cloud.conf: |
    role = cloud
    cluster_id = 1001
    gateway_id = auto
    bind_addr = 0.0.0.0
    data_port = 7000
    ctrl_port = 7001
    reflector_active = ${REFLECTOR_IP}:7000:7001
    max_payload = 1350
    hb_interval_ms = 1000
    hb_miss_limit = 3
    log_level = info
    auto_discover = true
---
apiVersion: apps/v1
kind: Deployment
metadata:
  name: mcast-workload
spec:
  replicas: 2
  selector:
    matchLabels:
      app: mcast-workload
  template:
    metadata:
      labels:
        app: mcast-workload
    spec:
      affinity:
        podAntiAffinity:
          requiredDuringSchedulingIgnoredDuringExecution:
            - labelSelector:
                matchLabels:
                  app: mcast-workload
              topologyKey: kubernetes.io/hostname
      initContainers:
        - name: mcast-lo-setup
          image: ${IMAGE}
          imagePullPolicy: Never
          securityContext:
            capabilities:
              add:
                - NET_ADMIN
          command:
            - /bin/sh
            - -ec
            - |
              ip link set lo multicast on
              ip route replace 239.0.0.0/8 dev lo
      containers:
        - name: group-plane
          image: ${IMAGE}
          imagePullPolicy: Never
          env:
            - name: GP_LOG_LEVEL
              value: "info"
          args:
            - "-c"
            - "/etc/group-plane/cloud.conf"
          volumeMounts:
            - name: gp-config
              mountPath: /etc/group-plane
              readOnly: true
        - name: app
          image: ${IMAGE}
          imagePullPolicy: Never
          env:
            - name: POD_NAME
              valueFrom:
                fieldRef:
                  fieldPath: metadata.name
          command:
            - /bin/sh
            - -ec
            - |
              exec /usr/local/bin/mcast-dummy-driver -g 239.1.1.10 -p 5000 -i 127.0.0.1 -n "\$POD_NAME" -t 1000 -l info
      volumes:
        - name: gp-config
          configMap:
            name: group-plane-sidecar-template
EOF

kubectl --context "$KCTX" -n "$NAMESPACE" rollout status deployment/mcast-workload --timeout=120s

mapfile -t PODS < <(kubectl --context "$KCTX" -n "$NAMESPACE" get pods -l app=mcast-workload -o jsonpath='{range .items[*]}{.metadata.name}{"\n"}{end}')
[ "${#PODS[@]}" -eq 2 ] || fail "expected 2 workload pods, got ${#PODS[@]}"
POD_A="${PODS[0]}"
POD_B="${PODS[1]}"

NODE_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod "$POD_A" -o jsonpath='{.spec.nodeName}')"
NODE_B="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod "$POD_B" -o jsonpath='{.spec.nodeName}')"
echo "Workload pods: $POD_A (node=$NODE_A), $POD_B (node=$NODE_B)"
[ "$NODE_A" != "$NODE_B" ] || fail "pods scheduled on same node ($NODE_A); anti-affinity failed"

INIT_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod "$POD_A" -o jsonpath='{.status.initContainerStatuses[0].state.terminated.exitCode}')"
INIT_B="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod "$POD_B" -o jsonpath='{.status.initContainerStatuses[0].state.terminated.exitCode}')"
[ "$INIT_A" = "0" ] && [ "$INIT_B" = "0" ] || fail "initContainer failed: A=$INIT_A B=$INIT_B"

echo "=== [4/6] Verify bidirectional multicast and loop suppression ==="
sleep 6

LOGS_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app)"
LOGS_B="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_B" -c app)"

RX_A_FROM_B="$(printf '%s\n' "$LOGS_A" | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"
RX_A_SELF="$(printf '%s\n' "$LOGS_A" | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"
RX_B_FROM_A="$(printf '%s\n' "$LOGS_B" | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"
RX_B_SELF="$(printf '%s\n' "$LOGS_B" | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"

echo "Pod A RX from B: $RX_A_FROM_B (self-echo: $RX_A_SELF)"
echo "Pod B RX from A: $RX_B_FROM_A (self-echo: $RX_B_SELF)"

[ "$RX_A_FROM_B" -ge 3 ] || fail "Pod A received too few packets from Pod B ($RX_A_FROM_B)"
[ "$RX_B_FROM_A" -ge 3 ] || fail "Pod B received too few packets from Pod A ($RX_B_FROM_A)"
[ "$RX_A_SELF" -eq 0 ] || fail "Pod A experienced self-echo loop ($RX_A_SELF)"
[ "$RX_B_SELF" -eq 0 ] || fail "Pod B experienced self-echo loop ($RX_B_SELF)"

echo "=== [5/6] Verify SIGUSR1 stats on reflector and both sidecars ==="
kubectl --context "$KCTX" -n "$NAMESPACE" exec group-plane-reflector -- /bin/sh -c 'kill -USR1 "$(cat /tmp/gp.pid)"'
kubectl --context "$KCTX" -n "$NAMESPACE" exec "$POD_A" -c group-plane -- /bin/sh -c 'kill -USR1 1'
kubectl --context "$KCTX" -n "$NAMESPACE" exec "$POD_B" -c group-plane -- /bin/sh -c 'kill -USR1 1'
sleep 1

REF_STAT="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs group-plane-reflector | grep 'reflector stats:' | tail -n 1 || true)"
GW_A_STAT="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c group-plane | grep 'gateway stats:' | tail -n 1 || true)"
GW_B_STAT="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_B" -c group-plane | grep 'gateway stats:' | tail -n 1 || true)"

echo "Reflector: $REF_STAT"
echo "Sidecar A: $GW_A_STAT"
echo "Sidecar B: $GW_B_STAT"

echo "$REF_STAT" | grep -q 'active_gws=2 ' || fail "reflector did not report active_gws=2"
echo "$REF_STAT" | grep -q 'drop_cluster=0 drop_frame=0 drop_oversize=0 drop_tx=0' || fail "reflector reported non-zero drops"
echo "$GW_A_STAT" | grep -q 'role=cloud ' || fail "sidecar A not in cloud role"
echo "$GW_A_STAT" | grep -q 'bad_src=0 bad_cluster=0 oversize=0 tx_err=0' || fail "sidecar A reported errors"
echo "$GW_B_STAT" | grep -q 'role=cloud ' || fail "sidecar B not in cloud role"
echo "$GW_B_STAT" | grep -q 'bad_src=0 bad_cluster=0 oversize=0 tx_err=0' || fail "sidecar B reported errors"

# Confirm non-zero data counters on reflector and both gateways
for line in "$REF_STAT"; do
    rx_val="$(echo "$line" | sed -n 's/.*rx_data=\([0-9]*\).*/\1/p')"
    tx_val="$(echo "$line" | sed -n 's/.*tx_data=\([0-9]*\).*/\1/p')"
    [ "${rx_val:-0}" -gt 0 ] && [ "${tx_val:-0}" -gt 0 ] || fail "reflector rx_data/tx_data not > 0"
done
for line in "$GW_A_STAT" "$GW_B_STAT"; do
    for field in local_rx local_tx igw_rx igw_tx; do
        val="$(echo "$line" | sed -n "s/.*${field}=\([0-9]*\).*/\1/p")"
        [ "${val:-0}" -gt 0 ] || fail "gateway field $field not > 0 in: $line"
    done
done

echo "=== [6/6] Verify no native CNI leak when reflector stops + auto-recovery on restart ==="
kubectl --context "$KCTX" -n "$NAMESPACE" exec group-plane-reflector -- /bin/sh -c 'touch /tmp/reflector.paused; [ -f /tmp/gp.pid ] && kill -TERM "$(cat /tmp/gp.pid)" || true'
sleep 1

COUNT_A_PAUSED_1="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"
COUNT_B_PAUSED_1="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_B" -c app | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"
sleep 4
COUNT_A_PAUSED_2="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"
COUNT_B_PAUSED_2="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_B" -c app | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"

echo "While reflector paused (4s): Pod A RX ${COUNT_A_PAUSED_1}->${COUNT_A_PAUSED_2}, Pod B RX ${COUNT_B_PAUSED_1}->${COUNT_B_PAUSED_2}"
[ "$COUNT_A_PAUSED_1" -eq "$COUNT_A_PAUSED_2" ] || fail "Pod A kept receiving while reflector was stopped (native leak?)"
[ "$COUNT_B_PAUSED_1" -eq "$COUNT_B_PAUSED_2" ] || fail "Pod B kept receiving while reflector was stopped (native leak?)"

# Restart reflector (fresh state) and verify automatic heartbeat re-registration
kubectl --context "$KCTX" -n "$NAMESPACE" exec group-plane-reflector -- /bin/sh -c 'rm -f /tmp/reflector.paused'
sleep 5

COUNT_A_RESUMED="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"
COUNT_B_RESUMED="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_B" -c app | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"

echo "After reflector restart (5s): Pod A RX ${COUNT_A_PAUSED_2}->${COUNT_A_RESUMED}, Pod B RX ${COUNT_B_PAUSED_2}->${COUNT_B_RESUMED}"
[ "$COUNT_A_RESUMED" -gt "$COUNT_A_PAUSED_2" ] || fail "Pod A did not resume receiving after reflector restart"
[ "$COUNT_B_RESUMED" -gt "$COUNT_B_PAUSED_2" ] || fail "Pod B did not resume receiving after reflector restart"

echo "PASS: Test 1 (kind Kubernetes sidecar E2E) succeeded!"
