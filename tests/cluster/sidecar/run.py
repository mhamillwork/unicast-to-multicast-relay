#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Sidecar-mode cluster test: Helm inject, default tun sidecar, cross-node payload."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "lib"))
from cluster import CLUSTER_IMAGE, ensure_cluster_image, ensure_helm, helm, kind_load, kubectl
from harness import REPO_ROOT, fail, main_guard, need_cmd, wait_until


CLUSTER = os.environ.get("CLUSTER_NAME", "gp-sidecar")
CTX = f"kind-{CLUSTER}"
KEEP = os.environ.get("KEEP_CLUSTER") == "1"


def k(*args: str, check: bool = True):
    return kubectl(CTX, *args, check=check)


def cleanup() -> None:
    if not KEEP:
        subprocess.run(["kind", "delete", "cluster", "--name", CLUSTER], capture_output=True)


def run() -> None:
    need_cmd("docker")
    need_cmd("kind")
    need_cmd("kubectl")
    helm_bin = ensure_helm()
    ensure_cluster_image()
    cleanup()
    try:
        subprocess.run(
            [
                "kind", "create", "cluster", "--name", CLUSTER,
                "--config", str(REPO_ROOT / "tests/cluster/sidecar/kind-config.yaml"),
            ],
            check=True,
        )
        kind_load(CLUSTER, CLUSTER_IMAGE)
        k("create", "namespace", "group-plane")
        k("create", "namespace", "apps")
        repo, tag = CLUSTER_IMAGE.split(":", 1)
        helm(
            helm_bin, CTX, "install", "group-plane",
            str(REPO_ROOT / "deploy/k8s/charts/group-plane"),
            "--namespace", "group-plane",
            "--set", "clusterMode=sidecar",
            "--set", f"image.repository={repo}",
            "--set", f"image.tag={tag}",
            "--set", "image.pullPolicy=IfNotPresent",
            "--set", "reflector.enabled=true",
            "--set", "reflector.clusterId=1001",
            "--set", "gateway.clusterId=1001",
            "--set", "gateway.mode=tun",
            "--set", "gateway.reflectorActive=",
            "--set", "inject.enabled=true",
            "--set", "inject.namespaces={apps}",
            "--set", "targetNamespaces={group-plane,apps}",
            "--set", "gateway.hbIntervalMs=200",
            "--wait", "--timeout", "120s",
        )
        demo = f"""apiVersion: apps/v1
kind: Deployment
metadata:
  name: demo-app
  namespace: apps
spec:
  replicas: 2
  selector:
    matchLabels:
      app: demo-app
  template:
    metadata:
      labels:
        app: demo-app
    spec:
      affinity:
        podAntiAffinity:
          requiredDuringSchedulingIgnoredDuringExecution:
            - labelSelector:
                matchLabels:
                  app: demo-app
              topologyKey: kubernetes.io/hostname
      containers:
        - name: app
          image: {CLUSTER_IMAGE}
          imagePullPolicy: IfNotPresent
          command: ["/usr/local/bin/mcast-dummy-driver"]
          args: ["-g", "239.1.1.10", "-p", "5000", "-i", "0.0.0.0", "-n", "$(POD_NAME)", "-t", "200"]
          env:
            - name: POD_NAME
              valueFrom:
                fieldRef:
                  fieldPath: metadata.name
"""
        subprocess.run(
            ["kubectl", "--context", CTX, "apply", "-f", "-"],
            input=demo, text=True, check=True, capture_output=True,
        )
        if not wait_until(
            90,
            lambda: k("-n", "apps", "get", "pods", "-l", "app=demo-app",
                      "--field-selector=status.phase=Running", "-o", "name", check=False).stdout.count("pod/") >= 2,
            1.0,
        ):
            fail("demo pods did not become ready")

        pods = k("-n", "apps", "get", "pods", "-l", "app=demo-app",
                 "-o", "jsonpath={.items[*].metadata.name}").stdout.split()
        if len(pods) < 2:
            fail(f"expected 2 demo pods, got {pods}")
        for p in pods:
            injected = k("-n", "apps", "get", "pod", p, "-o",
                         "jsonpath={.metadata.annotations.group-plane\\.io/injected}").stdout
            if injected != "true":
                fail(f"{p} was not injected")
            spec = k("-n", "apps", "get", "pod", p, "-o", "jsonpath={.spec.initContainers[*].name} {.spec.containers[*].name}").stdout
            if "group-plane" not in spec:
                fail(f"{p} missing group-plane sidecar: {spec}")

        def heard() -> bool:
            logs = []
            for p in pods:
                r = k("-n", "apps", "logs", p, "-c", "app", check=False)
                logs.append((r.stdout or "") + (r.stderr or ""))
            a, b = logs[0], logs[1]
            return (
                f'payload="dummy node={pods[1]} ' in a
                and f'payload="dummy node={pods[0]} ' in b
                and f'payload="dummy node={pods[0]} ' not in a
                and f'payload="dummy node={pods[1]} ' not in b
            )

        if not wait_until(25, heard, 0.5):
            fail("injected tun sidecars did not exchange payloads")
        print("PASS sidecar inject and cross-node tun delivery")

        victim = pods[0]
        k("-n", "apps", "delete", "pod", victim, "--wait=true")
        if not wait_until(
            60,
            lambda: k("-n", "apps", "get", "pods", "-l", "app=demo-app",
                      "--field-selector=status.phase=Running", "-o", "name", check=False).stdout.count("pod/") >= 2,
            1.0,
        ):
            fail("replacement replica did not start")
        new_pods = k("-n", "apps", "get", "pods", "-l", "app=demo-app",
                     "-o", "jsonpath={.items[*].metadata.name}").stdout.split()
        for p in new_pods:
            injected = k("-n", "apps", "get", "pod", p, "-o",
                         "jsonpath={.metadata.annotations.group-plane\\.io/injected}").stdout
            if injected != "true":
                fail(f"replacement {p} was not injected")
        print("PASS replacement replica injected")
        print("ALL SIDECAR MODE TESTS PASSED")
    finally:
        cleanup()


if __name__ == "__main__":
    main_guard(run)
