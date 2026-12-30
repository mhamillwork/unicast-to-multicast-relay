#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cilium-mode cluster tests: snooper-only, in-cluster multicast, bridge, failover."""

from __future__ import annotations

import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "lib"))
from cluster import CLUSTER_IMAGE, ensure_cluster_image, ensure_helm, helm, kind_load, kubectl
from harness import REPO_ROOT, fail, main_guard, need_cmd, wait_until


CLUSTER = os.environ.get("CLUSTER_NAME", "gp-cilium")
CTX = f"kind-{CLUSTER}"
NS = "group-plane"
APP = "apps"
CILIUM_VERSION = os.environ.get("CILIUM_VERSION", "1.20.6")
KEEP = os.environ.get("KEEP_CLUSTER") == "1"


def k(*args: str, check: bool = True):
    return kubectl(CTX, *args, check=check)


def cleanup() -> None:
    if not KEEP:
        subprocess.run(["kind", "delete", "cluster", "--name", CLUSTER], capture_output=True)


def pod_logs(name: str) -> str:
    r = k("-n", APP, "logs", name, check=False)
    return (r.stdout or "") + (r.stderr or "")


def rx_count(logs: str, tag: str) -> int:
    return logs.count(f'payload="dummy node={tag} ')


def apply_app(name: str, node: str, drivers: list[str]) -> None:
    body = "\n".join(
        f"          /usr/local/bin/mcast-dummy-driver {d} &" for d in drivers
    )
    yaml = f"""apiVersion: v1
kind: Pod
metadata:
  name: {name}
  labels:
    app: {name}
    group-plane.io/inject: "false"
spec:
  nodeSelector:
    kubernetes.io/hostname: {node}
  restartPolicy: Never
  containers:
    - name: app
      image: {CLUSTER_IMAGE}
      imagePullPolicy: IfNotPresent
      env:
        - name: POD_IP
          valueFrom:
            fieldRef:
              fieldPath: status.podIP
      command: ["/bin/sh", "-ec"]
      args:
        - |
{body}
          wait
"""
    subprocess.run(
        ["kubectl", "--context", CTX, "-n", APP, "apply", "-f", "-"],
        input=yaml, text=True, check=True, capture_output=True,
    )


def apply_standin(name: str, cluster: str, groups: list[tuple[str, int, str]]) -> None:
    group_lines = "\n".join(f"    group = {n} {p} {g}" for n, p, g in groups)
    drivers = "\n".join(
        f"          /usr/local/bin/mcast-dummy-driver -g {g} -p {p} -i 127.0.0.1 -n {name}-{n} -t 150 &"
        for n, p, g in groups
    )
    yaml = f"""apiVersion: v1
kind: ConfigMap
metadata:
  name: {name}-conf
data:
  cloud.conf: |
    role = cloud
    cluster_id = {cluster}
    gateway_id = auto
    bind_addr = 0.0.0.0
    data_port = 7000
    ctrl_port = 7001
    reflector_active = group-plane-reflector.group-plane.svc.cluster.local:7000:7001
    hb_interval_ms = 200
    hb_miss_limit = 3
    log_level = debug
{group_lines}
---
apiVersion: v1
kind: Pod
metadata:
  name: {name}
spec:
  restartPolicy: Never
  containers:
    - name: gw
      image: {CLUSTER_IMAGE}
      imagePullPolicy: IfNotPresent
      securityContext:
        capabilities:
          add: ["NET_ADMIN"]
      volumeMounts:
        - name: cfg
          mountPath: /etc/group-plane
      command: ["/bin/sh", "-ec"]
      args:
        - |
          ip link set lo multicast on
          ip route replace 239.0.0.0/8 dev lo
          /usr/local/bin/group-plane -c /etc/group-plane/cloud.conf &
{drivers}
          wait
  volumes:
    - name: cfg
      configMap:
        name: {name}-conf
"""
    subprocess.run(
        ["kubectl", "--context", CTX, "-n", APP, "apply", "-f", "-"],
        input=yaml, text=True, check=True, capture_output=True,
    )


def run() -> None:
    need_cmd("docker")
    need_cmd("kind")
    need_cmd("kubectl")
    helm_bin = ensure_helm()
    ensure_cluster_image()
    cleanup()
    try:
        print("=== C0/C1: Cilium cluster ===", flush=True)
        subprocess.run(
            [
                "kind", "create", "cluster", "--name", CLUSTER,
                "--config", str(REPO_ROOT / "tests/cluster/cilium/kind-cilium.yaml"),
            ],
            check=True,
        )
        kind_load(CLUSTER, CLUSTER_IMAGE)
        subprocess.run([helm_bin, "repo", "add", "cilium", "https://helm.cilium.io"], check=False)
        subprocess.run([helm_bin, "repo", "update"], check=True)
        helm(
            helm_bin, CTX, "upgrade", "--install", "cilium", "cilium/cilium",
            "--namespace", "kube-system",
            "--version", CILIUM_VERSION,
            "--set", "kubeProxyReplacement=true",
            "--set", "routingMode=tunnel",
            "--set", "tunnelProtocol=vxlan",
            "--set", "encryption.enabled=false",
            "--set-string", "extraConfig.multicast-enabled=true",
            "--set", "ipam.mode=kubernetes",
            "--set", f"k8sServiceHost={CLUSTER}-control-plane",
            "--set", "k8sServicePort=6443",
            "--wait", "--timeout", "5m",
        )
        if not wait_until(60, lambda: k("-n", "kube-system", "get", "pods", "-l", "k8s-app=cilium", check=False).returncode == 0):
            fail("cilium pods missing")
        mcast = k("-n", "kube-system", "get", "cm", "cilium-config",
                  "-o", "jsonpath={.data.multicast-enabled}").stdout.strip()
        if mcast != "true":
            fail(f"Cilium multicast-enabled is {mcast!r}, expected true")
        print("PASS C1 Cilium installed")

        print("=== C2: snooper-only ===", flush=True)
        k("create", "namespace", NS, check=False)
        k("create", "namespace", APP, check=False)
        chart = str(REPO_ROOT / "deploy/k8s/charts/group-plane")
        repo, tag = CLUSTER_IMAGE.split(":", 1)
        helm(
            helm_bin, CTX, "upgrade", "--install", "group-plane", chart,
            "--namespace", NS,
            "-f", str(REPO_ROOT / "deploy/k8s/charts/group-plane/values-cilium-snooper-only.yaml"),
            "--set", f"image.repository={repo}",
            "--set", f"image.tag={tag}",
            "--set", "image.pullPolicy=IfNotPresent",
            "--wait", "--timeout", "120s",
        )
        ds = k("-n", NS, "get", "ds", "-o", "name")
        if "igmp" not in ds.stdout:
            fail(f"snooper-only deploy missing igmp daemonset: {ds.stdout}")
        print("PASS C2 snooper-only")

        print("=== C3: bridge, reflector, in-cluster multicast ===", flush=True)
        helm(
            helm_bin, CTX, "upgrade", "--install", "group-plane", chart,
            "--namespace", NS,
            "--set", "clusterMode=cilium",
            "--set", f"image.repository={repo}",
            "--set", f"image.tag={tag}",
            "--set", "image.pullPolicy=IfNotPresent",
            "--set", "reflector.enabled=true",
            "--set", "reflector.clusterId=1001",
            "--set", "gateway.clusterId=1001",
            "--set", "gateway.reflectorActive=",
            "--set", "gateway.hbIntervalMs=200",
            "--set", "inject.enabled=false",
            "--set", "cilium.standby.enabled=true",
            "--wait", "--timeout", "180s",
        )
        k("-n", NS, "rollout", "status", "ds/group-plane-igmp", "--timeout=180s")
        k("-n", NS, "rollout", "status", "deploy/group-plane-bridge", "--timeout=120s")
        k("-n", NS, "rollout", "status", "deploy/group-plane-reflector", "--timeout=120s")

        nodes = k("get", "nodes", "-l", "!node-role.kubernetes.io/control-plane",
                  "-o", "jsonpath={.items[*].metadata.name}").stdout.split()
        if len(nodes) < 2:
            fail("need two worker nodes")
        apply_app("pod-a", nodes[0], [
            "-g 239.1.1.10 -p 5000 -i $POD_IP -n pod-a-G1 -t 150",
            "-g 239.1.1.20 -p 5000 -i $POD_IP -n pod-a-H -t 150",
        ])
        apply_app("pod-b", nodes[1], [
            "-g 239.1.1.10 -p 5000 -i $POD_IP -n pod-b-G1 -t 150",
            "-g 239.1.1.11 -p 5000 -i $POD_IP -n pod-b-G2 -t 150",
            "-g 239.1.1.20 -p 5000 -i $POD_IP -n pod-b-H -t 150",
        ])
        k("-n", APP, "wait", "--for=condition=Ready", "pod/pod-a", "pod/pod-b", "--timeout=60s")

        def c3_ok() -> bool:
            a, b = pod_logs("pod-a"), pod_logs("pod-b")
            return rx_count(a, "pod-b-G1") >= 2 and rx_count(b, "pod-a-G1") >= 2 and rx_count(a, "pod-b-H") >= 2

        if not wait_until(45, c3_ok, 0.5):
            fail(f"in-cluster multicast failed\npod-a:\n{pod_logs('pod-a')[-800:]}\npod-b:\n{pod_logs('pod-b')[-800:]}")
        print("PASS C3 in-cluster multicast")

        print("=== C4: outside stand-in and bridge failover ===", flush=True)
        apply_standin("vm-a", "1001", [("G1", 5000, "239.1.1.10")])
        apply_standin("vm-rogue", "2002", [("G1", 5000, "239.1.1.10")])
        k("-n", APP, "wait", "--for=condition=Ready", "pod/vm-a", "pod/vm-rogue", "--timeout=60s")

        def c4_ok() -> bool:
            a, va, vr = pod_logs("pod-a"), pod_logs("vm-a"), pod_logs("vm-rogue")
            return (
                rx_count(va, "pod-a-G1") >= 2
                and rx_count(a, "vm-a-G1") >= 2
                and rx_count(va, "pod-a-H") == 0
                and rx_count(vr, "pod-a-G1") == 0
            )

        if not wait_until(25, c4_ok, 0.5):
            fail("cluster/outside reconciliation failed")
        k("-n", NS, "scale", "deploy/group-plane-bridge", "--replicas=0")
        if not wait_until(
            15,
            lambda: "standby taking over" in (
                k("-n", NS, "logs", "deploy/group-plane-bridge-standby", check=False).stdout or ""
            ),
        ):
            fail("standby bridge did not take over")
        print("PASS C4 outside delivery and bridge failover")
        print("ALL CILIUM MODE TESTS PASSED")
    finally:
        cleanup()


if __name__ == "__main__":
    main_guard(run)
