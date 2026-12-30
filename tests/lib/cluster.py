# SPDX-License-Identifier: MIT
"""kind/helm helpers for Cilium-mode and sidecar-mode cluster tests."""

from __future__ import annotations

import os
import shutil
import subprocess
import time
import urllib.request
from pathlib import Path

from harness import REPO_ROOT, fail, need_cmd, run, wait_until


HELM_VERSION = os.environ.get("HELM_VERSION", "v3.17.1")
CLUSTER_IMAGE = os.environ.get("CLUSTER_IMAGE", "group-plane:cluster")


def ensure_helm() -> str:
    if shutil.which("helm"):
        return "helm"
    cache = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "group-plane-helm"
    binary = cache / "helm"
    if binary.exists():
        return str(binary)
    cache.mkdir(parents=True, exist_ok=True)
    url = f"https://get.helm.sh/helm-{HELM_VERSION}-linux-amd64.tar.gz"
    tgz = cache / "helm.tgz"
    urllib.request.urlretrieve(url, tgz)
    subprocess.run(["tar", "-xzf", str(tgz), "-C", str(cache)], check=True)
    extracted = cache / "linux-amd64" / "helm"
    extracted.replace(binary)
    binary.chmod(0o755)
    return str(binary)


def ensure_cluster_image() -> None:
    need_cmd("docker")
    dockerfile = REPO_ROOT / "deploy" / "k8s" / "Dockerfile"
    if os.environ.get("SKIP_BUILD") == "1":
        r = subprocess.run(["docker", "image", "inspect", CLUSTER_IMAGE], capture_output=True)
        if r.returncode == 0:
            return
    print(f"=== building cluster image {CLUSTER_IMAGE} ===", flush=True)
    subprocess.run(
        ["docker", "build", "-f", str(dockerfile), "-t", CLUSTER_IMAGE, str(REPO_ROOT)],
        check=True,
    )


def kind_load(cluster: str, image: str) -> None:
    archive = Path(f"/tmp/gp-kind-{cluster}.tar")
    subprocess.run(["docker", "save", "-o", str(archive), image], check=True)
    nodes = subprocess.check_output(["kind", "get", "nodes", "--name", cluster], text=True).split()
    for node in nodes:
        with open(archive, "rb") as fh:
            subprocess.run(
                [
                    "docker", "exec", "--privileged", "-i", node,
                    "ctr", "--namespace=k8s.io", "images", "import",
                    "--snapshotter=overlayfs", "-",
                ],
                stdin=fh,
                check=True,
            )
    archive.unlink(missing_ok=True)


def kubectl(ctx: str, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return run(["kubectl", "--context", ctx, *args], check=check)


def helm(helm_bin: str, ctx: str, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return run([helm_bin, "--kube-context", ctx, *args], check=check)
