# group-plane

group-plane lets applications that talk to each other with IPv4 UDP multicast keep working when they run in the cloud. The applications do not need to be changed. They can run in Kubernetes pods, on Linux or Windows cloud VMs, or on off-site appliances.

Cloud networks such as an Azure VNet drop multicast packets. group-plane keeps multicast local to each pod, VM, or site, and carries it between them as ordinary unicast UDP. Every cloud network card, VPN, and ExpressRoute link therefore sees only unicast traffic.

The full list of required behavior, and which parts are implemented, is in [`SHALL.md`](SHALL.md).

## Words used in this guide

- **Multicast group:** an address such as `239.1.1.10` that applications send to and listen on. Each application also uses a UDP port, such as `5000`.
- **Member:** any application that sends or receives multicast.
- **Group plane:** the set of members that are allowed to hear each other. Each group plane has its own `cluster_id` number.
- **Gateway:** a group-plane process that sits next to members and talks to the reflector for them.
- **CNI:** the networking plugin a Kubernetes cluster uses for its pods. Cilium is one CNI.
- **Multicast Cilium:** a cluster running Cilium 1.20.x with its multicast feature turned on. [Section 1](#check-whether-your-cluster-has-multicast-cilium) shows how to check.
- **Sidecar:** an extra container that runs inside the same pod as your application.
- **Admin machine:** the computer where you have this repository, `kubectl`, and `helm`, and where `kubectl` is logged in to the cluster you want to change.

## What each piece is

| Piece | What it does | Where it runs |
| --- | --- | --- |
| **IGMP snooper** (`gp-igmp`) | Watches which pods join or send to multicast groups and updates Cilium's multicast tables. Cilium then delivers each packet to the right pods and nodes. The snooper itself does not forward data. | One pod on every node of a multicast Cilium cluster |
| **Bridge** (`role = bridge`) | Passes multicast between a multicast Cilium cluster and members outside that cluster, such as VMs. | One active pod in that cluster, plus an optional standby pod |
| **Reflector** (`role = reflector`) | The central relay. Each gateway sends it one copy of a packet, and it sends that copy to every other gateway that wants the group. | A pod in Kubernetes or a Linux VM, with an optional standby |
| **Gateway** (`role = tun`) | Creates a virtual network interface named `gp0`, picks up the application's multicast there, and relays it to the reflector. This is the default gateway. | A sidecar in each multicast pod, or a service on each application VM |
| **Loopback gateway** (`role = cloud`) | Does the same job using the loopback interface. Use it where `gp0` is not allowed. | A sidecar in each multicast pod, or a service on each application VM |
| **LAN gateway** (`role = lan`) | Connects appliances on a physical network that send multicast directly onto that network. | One Linux machine plugged into that network |
| **Sidecar injector** (`gp-inject`) | Automatically adds the gateway sidecar to new pods. | One Deployment in a cluster that uses sidecar mode |

`group-plane` is a single program. The `role` line in its config file decides whether it acts as a reflector, gateway, bridge, or LAN gateway. `gp-igmp` and `gp-inject` are separate programs.

## Pick your setup

Find the row that matches where your multicast applications run, then follow that section.

| Where your applications run | What to install | Go to |
| --- | --- | --- |
| Only in one Kubernetes cluster, and that cluster has multicast Cilium | The snooper only | [Section 1](#1-kubernetes-only-with-multicast-cilium) |
| In a multicast Cilium cluster and also on VMs or off-site appliances | The snooper, a bridge, a reflector, and a gateway for each outside member | [Section 2](#2-multicast-cilium-cluster-with-vms-or-off-site-members) |
| In a Kubernetes cluster that does not have multicast Cilium | A sidecar in each multicast pod and a reflector | [Section 3](#3-kubernetes-without-multicast-cilium-sidecar-mode) |
| Only on VMs, with no Kubernetes | A reflector and a gateway on each VM | [Section 4](#4-vms-only) |
| On appliances at an off-site location | One LAN gateway at that location | [Section 7](#7-off-site-appliance-lan) |
| In a second Kubernetes cluster that should join the first | That cluster's own setup, pointed at the existing reflector | [Section 8](#8-a-second-kubernetes-cluster) |

Sections 5 and 6 are building blocks that the other sections refer to.

Every gateway role sends the same unicast VXLAN data frames to the reflector. A `tun` VM can exchange ordinary-sized datagrams with a `cloud` gateway, a LAN gateway, or a Cilium-mode bridge.

## Before you deploy

Do these steps once before following any section below. All commands assume your terminal is in the top folder of this repository.

### Build the programs

For a Linux VM or LAN host, copy this repository onto that machine and build there. On Ubuntu, install the build tools with:

```sh
sudo apt-get install -y build-essential libssl-dev
```

Then build and install:

```sh
make all            # creates the programs in the bin/ folder
sudo make install   # copies them to /usr/local/bin
```

For Kubernetes, build a container image on a machine with Docker and upload it to a container registry that your cluster can pull from. Replace `<registry>` with your registry address, for example `myregistry.azurecr.io`.

```sh
docker build -f deploy/k8s/Dockerfile -t <registry>/group-plane:1.0.0 .
docker push <registry>/group-plane:1.0.0
```

### Choose a cluster ID

Pick a number from 1 to 16777215, such as `1001`. That number is the VXLAN VNI. Every reflector, gateway, and bridge that should share multicast must use that same number. A separate set of applications that must stay isolated gets a different number.

- In a config file, this is `cluster_id = 1001`.
- In a Helm values file, set both `gateway.clusterId` and `reflector.clusterId` to it.

### Write reflector addresses

Gateways find the reflector with an address in the form `<host>:7000:7001`. For example, if the reflector VM's private IP is `10.10.0.10`, use `10.10.0.10:7000:7001`.

### Open the network path

In your firewall or Azure network security group, allow UDP ports `7000` and `7001` in both directions between each gateway and each reflector. Port `7000` carries unicast VXLAN data and port `7001` carries membership updates. In Wireshark, Decode As VXLAN on UDP 7000 to see the inner multicast packet.

### Prepare a Helm values file

Kubernetes installs use the Helm chart in `deploy/k8s/charts/group-plane`. Each section names a values file from that folder. Copy that file and edit your copy, so you keep the original:

```sh
CHART=deploy/k8s/charts/group-plane
cp $CHART/values-cilium.yaml my-values.yaml
```

In every values file, replace the placeholder image with the one you pushed:

```yaml
image:
  repository: <registry>/group-plane
  tag: "1.0.0"
```

Run the `helm` and `kubectl` commands on your admin machine. Check which cluster they will change with `kubectl config current-context`.

## 1. Kubernetes only, with multicast Cilium

**Use this when** all of your multicast applications run as pods in one Kubernetes cluster, and that cluster has multicast Cilium.

**What gets installed:** only the IGMP snooper. Cilium carries the multicast between pods, so no bridge or reflector is needed. Your application pods stay as they are.

### Check whether your cluster has multicast Cilium

On your admin machine, run:

```sh
kubectl -n kube-system get ds cilium -o jsonpath='{.spec.template.spec.containers[0].image}'; echo
kubectl -n kube-system get cm cilium-config -o yaml | grep -E 'routing-mode|tunnel-protocol|multicast-enabled|enable-ipsec|enable-wireguard'
```

The cluster qualifies if all of these are true:

- The Cilium image version is `1.20.x`.
- `routing-mode` is `tunnel` and `tunnel-protocol` is `vxlan`.
- `multicast-enabled` is `true`.
- `enable-ipsec` and `enable-wireguard` are off or absent.

If any of these is false, or the cluster has no Cilium, use [section 3](#3-kubernetes-without-multicast-cilium-sidecar-mode). On AKS, multicast Cilium requires a cluster created with no CNI (`--network-plugin none`) and Cilium installed by you. The Cilium that AKS manages for you does not qualify.

When you install Cilium yourself, add these options to your Cilium `helm install` command:

```sh
--set routingMode=tunnel \
--set tunnelProtocol=vxlan \
--set encryption.enabled=false \
--set-string extraConfig.multicast-enabled=true
```

### Install the snooper

1. On your admin machine, copy the values file and set your image in it:

   ```sh
   CHART=deploy/k8s/charts/group-plane
   cp $CHART/values-cilium-snooper-only.yaml my-values.yaml
   ```

2. Install it into the cluster:

   ```sh
   helm upgrade --install group-plane $CHART \
     --namespace group-plane --create-namespace \
     -f my-values.yaml
   ```

3. Wait until the snooper is running on every node:

   ```sh
   kubectl -n group-plane rollout status ds/group-plane-igmp
   ```

The snooper runs with privileged access to each node's network, which it needs to update Cilium's tables. If a snooper pod never becomes Ready, the cluster is probably missing one of the Cilium requirements above.

## 2. Multicast Cilium cluster with VMs or off-site members

**Use this when** some applications run in a multicast Cilium cluster and others run outside it, on VMs or on off-site appliances.

**What gets installed:** the snooper and a bridge in the cluster, a reflector, and a gateway on each outside VM or LAN. Check the cluster first with [the steps in section 1](#check-whether-your-cluster-has-multicast-cilium).

Choose one place for the reflector. Running it inside the cluster needs no extra machines. Running it on VMs keeps it independent of the cluster.

### Option A: reflector inside the cluster

1. On your admin machine, copy `values-cilium.yaml` and add your image, cluster ID, and reflector settings:

   ```sh
   CHART=deploy/k8s/charts/group-plane
   cp $CHART/values-cilium.yaml my-values.yaml
   ```

   ```yaml
   image:
     repository: <registry>/group-plane
     tag: "1.0.0"

   clusterMode: cilium
   inject:
     enabled: false
   cilium:
     standby:
       enabled: true
   gateway:
     clusterId: 1001
   reflector:
     enabled: true
     clusterId: "1001"
     standby:
       enabled: true
     service:
       type: LoadBalancer
   ```

   `LoadBalancer` gives the reflector an address that machines outside the cluster can reach.

2. Install it:

   ```sh
   helm upgrade --install group-plane $CHART \
     --namespace group-plane --create-namespace \
     -f my-values.yaml
   ```

3. Look up the reflector addresses in the `EXTERNAL-IP` column:

   ```sh
   kubectl -n group-plane get svc group-plane-reflector group-plane-reflector-standby
   ```

   Use the `group-plane-reflector` address as `reflector_active` and the `group-plane-reflector-standby` address as `reflector_standby` on each outside member.

### Option B: reflector on VMs

1. Set up the reflector VMs with [section 5](#5-reflector-on-a-vm) and note their private IP addresses.
2. On your admin machine, copy `values-cilium-vm-reflector.yaml` and fill in your image, cluster ID, and those addresses:

   ```sh
   CHART=deploy/k8s/charts/group-plane
   cp $CHART/values-cilium-vm-reflector.yaml my-values.yaml
   ```

   ```yaml
   gateway:
     clusterId: 1001
     reflectorActive: "10.10.0.10:7000:7001"
     reflectorStandby: "10.10.0.11:7000:7001"
   ```

3. Install it:

   ```sh
   helm upgrade --install group-plane $CHART \
     --namespace group-plane --create-namespace \
     -f my-values.yaml
   ```

### Settings for either option

- Both options start a standby bridge that takes over if the active one fails. To skip it, set `cilium.standby.enabled: false`.
- If a pod only listens on a group and no pod in the cluster sends to that group, tell the snooper which port to use:

  ```yaml
  cilium:
    staticGroups:
      - "239.1.1.10 5000"
  ```

### Add the outside members

After the cluster is installed, set up each outside VM with [section 6](#6-gateway-on-a-vm) and each off-site LAN with [section 7](#7-off-site-appliance-lan). Use the same cluster ID and reflector addresses.

## 3. Kubernetes without multicast Cilium (sidecar mode)

**Use this when** your applications run in a Kubernetes cluster that does not have multicast Cilium. This includes the Cilium that AKS manages and any other CNI.

**What gets installed:** a reflector and the sidecar injector. The injector adds a gateway sidecar to each new pod in the namespaces you choose.

1. On your admin machine, make sure the namespaces that hold your multicast applications exist. This example uses `apps`:

   ```sh
   kubectl create namespace apps
   ```

2. Copy `values-sidecar.yaml` to `my-values.yaml` and edit it:

   ```sh
   CHART=deploy/k8s/charts/group-plane
   cp $CHART/values-sidecar.yaml my-values.yaml
   ```

   ```yaml
   image:
     repository: <registry>/group-plane
     tag: "1.0.0"

   clusterMode: sidecar
   targetNamespaces:
     - apps
   gateway:
     mode: tun
     clusterId: 1001
   inject:
     enabled: true
     all: true
     namespaces:
       - apps
   reflector:
     enabled: true
     clusterId: "1001"
     standby:
       enabled: true
   ```

   This runs the reflector inside the cluster. If VMs outside the cluster will also connect to it, add `service: {type: LoadBalancer}` under `reflector`.

   To use reflector VMs from [section 5](#5-reflector-on-a-vm) instead, set `reflector.enabled: false` and add these under `gateway`:

   ```yaml
     reflectorActive: "10.10.0.10:7000:7001"
     reflectorStandby: "10.10.0.11:7000:7001"
   ```

3. Install it:

   ```sh
   helm upgrade --install group-plane $CHART \
     --namespace group-plane --create-namespace \
     -f my-values.yaml
   ```

4. Restart applications that were already running. The injector only changes pods when they are created.

   ```sh
   kubectl -n apps rollout restart deployment
   ```

5. Confirm that a pod now has the sidecar. The output should include `group-plane`:

   ```sh
   kubectl -n apps get pods -o jsonpath='{.items[0].spec.initContainers[*].name}'; echo
   ```

### Choose which pods get a sidecar

By default every new pod in the listed namespaces gets one. To leave one application out, add this label to its pod template (`spec.template.metadata.labels` in its Deployment):

```yaml
group-plane.io/inject: "false"
```

To add sidecars only to chosen applications, set `inject.all: false` in your values file and put `group-plane.io/inject: "true"` on those applications' pod templates.

### If privileged sidecars are not allowed

The injected `tun` sidecar runs as a privileged container so it can create `gp0`. If your cluster policy blocks that, either use a TUN device plugin with the [library chart](#attaching-sidecars-without-the-webhook), or switch to the loopback gateway by setting `gateway.mode: cloud` in your values file.

The loopback gateway finds groups that applications listen on. If an application only sends and never listens, list its group:

```yaml
gateway:
  mode: cloud
  cloud:
    groups:
      - "feed-a 5000 239.1.1.10"
```

### Attaching sidecars without the webhook

Use one of these if your cluster does not allow admission webhooks, or if you want to control the sidecar in your own manifests.

For the library chart or a patch, first install the group-plane chart with the injector turned off. This creates the `group-plane-config` ConfigMap that the sidecar reads:

```sh
helm upgrade --install group-plane deploy/k8s/charts/group-plane \
  --namespace group-plane --create-namespace \
  -f my-values.yaml --set inject.enabled=false
```

Then pick one method:

- **Library chart**, if your application has its own Helm chart. Add `deploy/k8s/charts/group-plane-sidecar` as a dependency in your application's `Chart.yaml`, and add these two lines to the pod spec in your application's Deployment template:

  ```yaml
        initContainers:
          {{- include "group-plane.initContainers" . | nindent 8 }}
        volumes:
          {{- include "group-plane.volumes" . | nindent 8 }}
  ```

  Turn it on in your application's values with `groupPlane.enabled: true`, `groupPlane.mode: tun`, and your image under `groupPlane.image`. If the cluster has the `squat.ai/tun` device plugin, also set `groupPlane.devicePlugin.enabled: true` so the sidecar runs without privileges. The full list of options is at the top of [`_sidecar.tpl`](deploy/k8s/charts/group-plane-sidecar/templates/_sidecar.tpl).

- **Patch**, if you deploy someone else's chart with helmfile. Copy [`tun-native-sidecar.yaml`](deploy/k8s/helmfile/patches/tun-native-sidecar.yaml) or [`cloud-fallback-sidecar.yaml`](deploy/k8s/helmfile/patches/cloud-fallback-sidecar.yaml), change `metadata.name` to your Deployment's name and the image to yours, and list the file under that release's `strategicMergePatches`.

- **Plain manifests**, if you do not use Helm at all. Copy [`pod-sidecar-tun.yaml`](deploy/k8s/pod-sidecar-tun.yaml) or [`pod-sidecar.yaml`](deploy/k8s/pod-sidecar.yaml). Edit the namespace, image, `cluster_id`, and reflector addresses, replace the example application container with yours, and apply it with `kubectl apply -f`. These files include their own ConfigMap, so skip the Helm install above.

If you use helmfile and do want the webhook, start from [`deploy/k8s/helmfile/helmfile.yaml.example`](deploy/k8s/helmfile/helmfile.yaml.example).

## 4. VMs only

**Use this when** your multicast applications run only on VMs and there is no Kubernetes cluster involved.

1. Create one or two small Linux VMs for the reflector and set them up with [section 5](#5-reflector-on-a-vm).
2. On every VM that runs a multicast application, install a gateway with [section 6](#6-gateway-on-a-vm).

## 5. Reflector on a VM

**Use this when** you want the reflector to run on its own Linux VM. Use two VMs if you want a standby that takes over when the first fails.

Log in to each reflector VM, go to the repository folder, and run:

```sh
make all && sudo make install
sudo mkdir -p /etc/group-plane
sudo cp configs/reflector.conf.example /etc/group-plane/reflector.conf
sudoedit /etc/group-plane/reflector.conf
```

In the editor, set `cluster_id` to your number. Use the same file contents on both VMs. Then start the service:

```sh
sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
sudo systemctl daemon-reload
sudo systemctl enable --now group-plane@reflector
systemctl status group-plane@reflector
```

The name after `@` tells the service which config file to read, so `group-plane@reflector` reads `/etc/group-plane/reflector.conf`.

Find each VM's private IP with `hostname -I`. Gateways use the first VM as `reflector_active` and the second as `reflector_standby`.

To share one reflector pair between several isolated group planes, set `cluster_id = any` on the reflector VMs. Give the gateways of each group plane their own number. Traffic stays within the gateways that use the same number.

## 6. Gateway on a VM

**Use this on every VM that runs a multicast application** and needs to reach members elsewhere. Set up the reflector first.

Every gateway config file needs these lines, with your own values:

```ini
cluster_id = 1001
gateway_id = auto
reflector_active = 10.10.0.10:7000:7001
reflector_standby = 10.10.0.11:7000:7001
```

`gateway_id = auto` gives each VM its own identity. If you have no standby reflector, delete the `reflector_standby` line.

### Linux, default (`gp0`)

Log in to the application VM and go to the repository folder. Find the name of the VM's network interface with `ip -o route show default`; it is the word after `dev`. Replace `eth0` below with that name.

```sh
make all && sudo make install
sudo deploy/systemd/azure-vm-tun-setup.sh eth0
sudo mkdir -p /etc/group-plane
sudo cp configs/tun-gw.conf.example /etc/group-plane/tun.conf
sudoedit /etc/group-plane/tun.conf
sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
sudo systemctl daemon-reload
sudo systemctl enable --now group-plane@tun
```

Check that `gp0` exists with `ip link show gp0`. You do not need to list multicast groups; the gateway discovers them.

### Linux, loopback fallback

Use this when the VM cannot use `gp0`.

```sh
make all && sudo make install
sudo deploy/systemd/azure-vm-mcast-setup.sh eth0
sudo mkdir -p /etc/group-plane
sudo cp configs/cloud-gw.conf.example /etc/group-plane/cloud.conf
sudoedit /etc/group-plane/cloud.conf
sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
sudo systemctl daemon-reload
sudo systemctl enable --now group-plane@cloud
```

In the config file, replace the example `group` lines with your own, in the form `group = <name> <port> <address>`. To have the gateway find listening applications by itself, remove those lines and uncomment `auto_discover = true`.

### Keep the Linux network setup after a reboot

The two setup scripts only change the running system. To apply the setup on every boot, install the script you used and create a small service for it. This example is for `gp0`; for loopback, use `azure-vm-mcast-setup.sh` and `group-plane@cloud.service`.

```sh
sudo install -m 0755 deploy/systemd/azure-vm-tun-setup.sh /usr/local/sbin/group-plane-net-setup.sh
sudo tee /etc/systemd/system/group-plane-net.service >/dev/null <<'EOF'
[Unit]
Description=group-plane network setup
After=network-online.target
Wants=network-online.target
Before=group-plane@tun.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/group-plane-net-setup.sh eth0

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl daemon-reload
sudo systemctl enable group-plane-net.service
```

### Windows, default (`gp0`)

1. Build the Windows program. On a Linux machine with `mingw-w64` installed, run `make windows`. On Windows, open the **x64 Native Tools Command Prompt** from Visual Studio in the repository folder and run `deploy\windows\build-msvc.bat`. The result is `bin/group-plane.exe`.
2. Download Wintun from [wintun.net](https://www.wintun.net/) and take `bin/amd64/wintun.dll` from that download.
3. On the Windows VM, open PowerShell as Administrator in the repository folder and run:

   ```powershell
   New-Item -ItemType Directory -Force "C:\Program Files\group-plane", "C:\ProgramData\group-plane"
   Copy-Item bin\group-plane.exe "C:\Program Files\group-plane\"
   Copy-Item <path-to>\wintun.dll "C:\Program Files\group-plane\"
   Copy-Item configs\tun-gw.conf.example C:\ProgramData\group-plane\tun.conf
   notepad C:\ProgramData\group-plane\tun.conf
   ```

4. In Notepad, set the cluster ID and reflector addresses, and change the `gateway_id_file` line to `gateway_id_file = C:\ProgramData\group-plane\gateway_id`. Save the file.
5. Install and start the service:

   ```powershell
   .\deploy\windows\azure-vm-tun-setup.ps1 -InstallService
   Get-Service GroupPlane
   ```

### Windows, loopback fallback

Use this when `wintun.dll` cannot be installed, or when the VM must talk to a bridge or LAN gateway today.

1. Install the Microsoft KM-TEST Loopback Adapter: run `hdwwiz`, choose to add hardware manually, pick **Network adapters**, then **Microsoft**, then **Microsoft KM-TEST Loopback Adapter**.
2. In an Administrator PowerShell in the repository folder:

   ```powershell
   New-Item -ItemType Directory -Force "C:\Program Files\group-plane", "C:\ProgramData\group-plane"
   Copy-Item bin\group-plane.exe "C:\Program Files\group-plane\"
   Copy-Item configs\cloud-gw-win.conf.example C:\ProgramData\group-plane\cloud.conf
   notepad C:\ProgramData\group-plane\cloud.conf
   ```

3. Set the cluster ID and reflector addresses, and replace the example `group` lines with every group your applications use. Windows loopback mode cannot discover groups.
4. Install and start the service:

   ```powershell
   .\deploy\windows\azure-vm-mcast-setup.ps1 -LoopbackIP 198.18.0.1 -InstallService
   ```

## 7. Off-site appliance LAN

**Use this when** appliances at a physical site send multicast on their local network and need to reach members in the cloud. The appliances themselves are not changed.

You need one Linux machine with two network connections: one on the appliances' network (VLAN) and one that can reach the reflector, usually over a VPN or ExpressRoute. Run only one LAN gateway on each VLAN. A second one on the same VLAN makes packets circulate endlessly.

Log in to that machine and go to the repository folder. Use `ip -br addr` to find the interface connected to the appliance network, and replace `eth1` below with its name.

```sh
make all && sudo make install
sudo sysctl -w net.ipv4.conf.eth1.rp_filter=2 net.ipv4.conf.all.rp_filter=2
sudo mkdir -p /etc/group-plane
sudo cp configs/lan-gw.conf.example /etc/group-plane/lan.conf
sudoedit /etc/group-plane/lan.conf
```

In the config file, set `lan_iface` to that interface, fill in `cluster_id` and the reflector addresses, and replace the example `group` lines with the groups your appliances use. Then start it:

```sh
sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
sudo systemctl daemon-reload
sudo systemctl enable --now group-plane@lan
```

To keep the `rp_filter` setting after a reboot, save it in a file:

```sh
printf 'net.ipv4.conf.eth1.rp_filter = 2\nnet.ipv4.conf.all.rp_filter = 2\n' | sudo tee /etc/sysctl.d/90-group-plane.conf
```

If the network switch has IGMP snooping turned on, make sure an IGMP querier is also enabled on that switch. Without one, the switch can stop delivering multicast to this machine. Suggested hardware is in [`docs/edge-device/hardware.rst`](docs/edge-device/hardware.rst).

## 8. A second Kubernetes cluster

**Use this when** applications in another Kubernetes cluster, for example at a remote site, should share multicast with an existing group plane.

The second cluster connects to the reflector you already have and uses the same cluster ID. It does not run its own reflector. The second cluster must be able to reach that reflector over the network.

1. On the admin machine for the second cluster, confirm with `kubectl config current-context` that you are pointed at the second cluster.
2. Copy the values file that matches the second cluster's network:
   - If it has multicast Cilium, use `values-offsite-cilium.yaml`.
   - Otherwise, use `values-offsite-sidecar.yaml` and list its application namespaces in `targetNamespaces` and `inject.namespaces`.
3. In your copy, set the image, `gateway.clusterId`, `gateway.reflectorActive`, and `gateway.reflectorStandby`.
4. Install it:

   ```sh
   helm upgrade --install group-plane deploy/k8s/charts/group-plane \
     --namespace group-plane --create-namespace \
     -f my-values.yaml
   ```

5. For sidecar mode, restart the existing applications in those namespaces as in [section 3](#3-kubernetes-without-multicast-cilium-sidecar-mode).

[`docs/offsite-cluster.rst`](docs/offsite-cluster.rst) is a short page you can give to the team that runs the other cluster.

> **Current limitation:** two multicast Cilium clusters connected to the same reflector do not forward to each other yet.

## Optional: unicast-only clients

`role = node` is for custom applications written to send unicast UDP to a gateway and to register with the `GPM1` protocol described in [`docs/design.rst`](docs/design.rst). Start from [`configs/node-gw.conf.example`](configs/node-gw.conf.example). If your applications use normal multicast, you do not need this.

## Check that it is running

**On a Linux VM or LAN host**, ask group-plane to write its counters to the log, then read the log. Replace `tun` with the role that machine runs.

```sh
sudo kill -USR1 $(pidof group-plane)
journalctl -u group-plane@tun -n 20
```

On a gateway, rising `local_rx`, `local_tx`, `igw_rx`, and `igw_tx` counters show that traffic is flowing. On a reflector, `active_gws` should equal the number of gateways you deployed.

**In Kubernetes**, do the same for the reflector from your admin machine:

```sh
kubectl -n group-plane exec deploy/group-plane-reflector -- /bin/sh -c 'kill -USR1 1'
kubectl -n group-plane logs deploy/group-plane-reflector --tail=20
```

**After editing a config file** on Linux, check it and apply it without restarting:

```sh
/usr/local/bin/group-plane -t -c /etc/group-plane/tun.conf
sudo systemctl reload group-plane@tun
```

To change how much detail is logged, run `sudo kill -USR2 $(pidof group-plane)`. The bridge and `gp-igmp` do not support reload or log-level changes yet. On Windows, apply config changes with `sc.exe control GroupPlane paramchange`.

## Tests

These are for developers working on group-plane. Run them from the repository folder on a Linux machine. The cluster tests need Docker, `kind`, and `kubectl`.

```sh
make test            # unit, fuzz, local cloud, role matrix, memory/CPU
make test-cilium     # Cilium mode on a temporary kind cluster
make test-sidecar    # sidecar mode with default tun injection
make test-qemu       # three temporary QEMU VMs
make sanitize        # unit, fuzz, and local tests with memory error checking
make coverage        # gcov report after unit tests
```

The daily `make test` gate needs Docker. Cluster, QEMU, Windows, and Azure runs are separate. See [`tests/README.md`](tests/README.md).

Terraform test labs for Azure and Proxmox are described in [`deploy/terraform/README.md`](deploy/terraform/README.md).

## More documentation

- [`SHALL.md`](SHALL.md): required behavior and implementation status
- [`docs/requirements.rst`](docs/requirements.rst): scope, performance, and acceptance tests
- [`docs/design.rst`](docs/design.rst): architecture and wire formats
- [`docs/operations.rst`](docs/operations.rst): full config reference and operations
- [`docs/platforms.rst`](docs/platforms.rst): what Azure, AWS, and Cilium support
- [`docs/group-plane.html`](docs/group-plane.html): architecture drawing
- [`docs/group-plane-test.html`](docs/group-plane-test.html): test stage drawing
