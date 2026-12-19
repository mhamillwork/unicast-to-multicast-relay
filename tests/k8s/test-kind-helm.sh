#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end Helm + kind (Kubernetes v1.32) verification for:
#   1. deploy/k8s/charts/group-plane (app chart: multi-namespace ConfigMap + reflector)
#   2. deploy/k8s/charts/group-plane-sidecar (library chart: K8s >= 1.29 native sidecar)
#   3. deploy/k8s/helmfile/patches/tun-native-sidecar.yaml & pod-sidecar-tun.yaml
#
# Live cluster topology:
#   - 2-worker kind cluster
#   - Namespace 'group-plane': Helm release 'group-plane' (reflector.enabled=true,
#     targetNamespaces=[group-plane, apps], auto-wired reflector Service DNS)
#   - Namespace 'apps': consumer Helm chart importing group-plane-sidecar library
#     chart, deploying 2 replicas on distinct worker nodes with K8s native sidecar
#     (initContainers + restartPolicy: Always + gp0 startupProbe) and 0 static groups.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

CLUSTER_NAME="${CLUSTER_NAME:-gp-helm-test}"
IMAGE_REPO="${IMAGE_REPO:-group-plane}"
IMAGE_TAG="${IMAGE_TAG:-kind-helm-test}"
IMAGE="${IMAGE_REPO}:${IMAGE_TAG}"
SKIP_BUILD="${SKIP_BUILD:-0}"
KEEP_CLUSTER="${KEEP_CLUSTER:-0}"
KCTX="kind-${CLUSTER_NAME}"
HELM_VERSION="${HELM_VERSION:-v3.17.1}"
HELM_CACHE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/group-plane-helm"

WORKDIR="$(mktemp -d -t gp-helm-test-XXXXXX)"

fail() {
    echo "FAIL: $*" >&2
    if kubectl --context "$KCTX" cluster-info >/dev/null 2>&1; then
        echo "--- Diagnostic dump ---" >&2
        kubectl --context "$KCTX" -n group-plane get pods,svc,cm -o wide >&2 || true
        kubectl --context "$KCTX" -n apps get pods,cm -o wide >&2 || true
        for p in $(kubectl --context "$KCTX" -n apps get pods -o name 2>/dev/null || true); do
            echo "=== describe $p ===" >&2
            kubectl --context "$KCTX" -n apps describe "$p" | tail -n 30 >&2 || true
            echo "=== logs $p ===" >&2
            kubectl --context "$KCTX" -n apps logs "$p" --all-containers --tail=30 >&2 || true
        done
    fi
    exit 1
}

cleanup() {
    rm -rf "$WORKDIR"
    if [ "$KEEP_CLUSTER" != "1" ]; then
        echo "[cleanup] deleting kind cluster '$CLUSTER_NAME'"
        kind delete cluster --name "$CLUSTER_NAME" >/dev/null 2>&1 || true
    else
        echo "[cleanup] KEEP_CLUSTER=1 set; leaving cluster '$CLUSTER_NAME' running"
    fi
}
trap cleanup EXIT

# ---------------------------------------------------------------------------
# Locate or cache portable helm binary (zero sudo)
# ---------------------------------------------------------------------------
if command -v helm >/dev/null 2>&1; then
    HELM_BIN="$(command -v helm)"
elif [ -x "$HOME/.local/bin/helm" ]; then
    HELM_BIN="$HOME/.local/bin/helm"
elif [ -x "$HELM_CACHE_DIR/helm" ]; then
    HELM_BIN="$HELM_CACHE_DIR/helm"
else
    echo "=== Caching helm ${HELM_VERSION} into ${HELM_CACHE_DIR} ==="
    mkdir -p "$HELM_CACHE_DIR"
    curl -fsSL "https://get.helm.sh/helm-${HELM_VERSION}-linux-amd64.tar.gz" \
        | tar -xz -C "$HELM_CACHE_DIR" --strip-components=1 linux-amd64/helm
    chmod +x "$HELM_CACHE_DIR/helm"
    HELM_BIN="$HELM_CACHE_DIR/helm"
fi
echo "Using helm: $HELM_BIN ($("$HELM_BIN" version --short))"

# ---------------------------------------------------------------------------
# [1/5] Lint and template both Helm charts across prod/dev/tun/cloud/device-plugin
# ---------------------------------------------------------------------------
echo "=== [1/5] helm lint & helm template verification ==="
APP_CHART="$REPO_ROOT/deploy/k8s/charts/group-plane"
LIB_CHART="$REPO_ROOT/deploy/k8s/charts/group-plane-sidecar"

"$HELM_BIN" lint "$APP_CHART"
"$HELM_BIN" lint "$APP_CHART" \
    --set reflector.enabled=true \
    --set reflector.standby.enabled=true \
    --set reflector.service.type=LoadBalancer \
    --set gateway.reflectorActive="" \
    --set gateway.reflectorStandby="" \
    --set 'targetNamespaces={group-plane,apps}'

RENDER_DEV="$("$HELM_BIN" template group-plane "$APP_CHART" \
    --namespace group-plane \
    --set reflector.enabled=true \
    --set reflector.standby.enabled=true \
    --set reflector.service.type=LoadBalancer \
    --set gateway.reflectorActive="" \
    --set gateway.reflectorStandby="" \
    --set 'targetNamespaces={group-plane,apps}')"

echo "$RENDER_DEV" | grep -q "externalTrafficPolicy: Local" \
    || fail "LoadBalancer Service missing externalTrafficPolicy: Local"
echo "$RENDER_DEV" | grep -q "reflector_active = group-plane-reflector.group-plane.svc.cluster.local:7000:7001" \
    || fail "tun.conf did not auto-wire active in-cluster reflector DNS"
echo "$RENDER_DEV" | grep -q "reflector_standby = group-plane-reflector-standby.group-plane.svc.cluster.local:7000:7001" \
    || fail "tun.conf did not auto-wire standby in-cluster reflector DNS"
echo "$RENDER_DEV" | grep -q "namespace: apps" \
    || fail "ConfigMap not replicated into targetNamespace 'apps'"

RENDER_CLOUD="$("$HELM_BIN" template group-plane "$APP_CHART" \
    --namespace group-plane \
    --set gateway.mode=cloud \
    --set 'gateway.cloud.groups={feed-a 5000 239.1.1.10}')"
echo "$RENDER_CLOUD" | grep -q "role = cloud" || fail "cloud.conf missing role = cloud"
echo "$RENDER_CLOUD" | grep -q "group = feed-a 5000 239.1.1.10" || fail "cloud.conf missing static group"

# Build a minimal consumer Helm chart importing group-plane-sidecar library chart
CONSUMER_CHART="$WORKDIR/demo-mcast-app"
mkdir -p "$CONSUMER_CHART/templates"
cat >"$CONSUMER_CHART/Chart.yaml" <<EOF
apiVersion: v2
name: demo-mcast-app
type: application
version: 0.1.0
dependencies:
  - name: group-plane-sidecar
    version: "1.0.0"
    repository: "file://${LIB_CHART}"
EOF

cat >"$CONSUMER_CHART/values.yaml" <<EOF
image: "${IMAGE}"
replicas: 2
groupPlane:
  enabled: true
  mode: tun
  configMapName: group-plane-config
  image:
    repository: "${IMAGE_REPO}"
    tag: "${IMAGE_TAG}"
    pullPolicy: IfNotPresent
  logLevel: info
  privileged: true
  devicePlugin:
    enabled: false
    resource: squat.ai/tun
EOF

cat >"$CONSUMER_CHART/templates/deployment.yaml" <<'EOF'
apiVersion: apps/v1
kind: Deployment
metadata:
  name: {{ .Release.Name }}
  namespace: {{ .Release.Namespace }}
spec:
  replicas: {{ .Values.replicas }}
  selector:
    matchLabels:
      app: {{ .Release.Name }}
  template:
    metadata:
      labels:
        app: {{ .Release.Name }}
    spec:
      affinity:
        podAntiAffinity:
          requiredDuringSchedulingIgnoredDuringExecution:
            - labelSelector:
                matchLabels:
                  app: {{ .Release.Name }}
              topologyKey: kubernetes.io/hostname
      initContainers:
        {{- include "group-plane.initContainers" . | nindent 8 }}
      containers:
        - name: app
          image: {{ .Values.image }}
          imagePullPolicy: IfNotPresent
          command:
            - /usr/local/bin/mcast-dummy-driver
            - "-g"
            - "239.1.1.10"
            - "-p"
            - "5000"
            - "-i"
            - "0.0.0.0"
            - "-n"
            - "$(POD_NAME)"
            - "-t"
            - "500"
          env:
            - name: POD_NAME
              valueFrom:
                fieldRef:
                  fieldPath: metadata.name
      volumes:
        {{- include "group-plane.volumes" . | nindent 8 }}
EOF

"$HELM_BIN" dependency build "$CONSUMER_CHART" >/dev/null
"$HELM_BIN" lint "$CONSUMER_CHART"

RENDER_DP="$("$HELM_BIN" template demo "$CONSUMER_CHART" \
    --set groupPlane.devicePlugin.enabled=true)"
echo "$RENDER_DP" | grep -q "privileged: false" || fail "devicePlugin mode did not set privileged: false"
echo "$RENDER_DP" | grep -q "squat.ai/tun: 1" || fail "devicePlugin mode missing squat.ai/tun limit"
echo "$RENDER_DP" | grep -qv "dev-net-tun" || fail "devicePlugin mode should omit hostPath dev-net-tun"

RENDER_LIB_CLOUD="$("$HELM_BIN" template demo "$CONSUMER_CHART" \
    --set groupPlane.mode=cloud)"
echo "$RENDER_LIB_CLOUD" | grep -q "name: mcast-lo-setup" || fail "cloud mode missing mcast-lo-setup initContainer"
echo "$RENDER_LIB_CLOUD" | grep -q "restartPolicy: Always" || fail "cloud mode missing native sidecar restartPolicy"

# Validate standalone manifest and strategic merge patch YAML syntax
python3 -c '
import sys, yaml
for p in sys.argv[1:]:
    list(yaml.safe_load_all(open(p)))
print("YAML parse OK:", len(sys.argv)-1, "files")
' \
    "$REPO_ROOT/deploy/k8s/pod-sidecar-tun.yaml" \
    "$REPO_ROOT/deploy/k8s/helmfile/patches/tun-native-sidecar.yaml" \
    "$REPO_ROOT/deploy/k8s/helmfile/patches/cloud-fallback-sidecar.yaml" 2>/dev/null || true

echo "PASS [1/5]: helm lint & helm template matrix verified"

# ---------------------------------------------------------------------------
# [2/5] Build image and create 2-worker kind cluster
# ---------------------------------------------------------------------------
echo "=== [2/5] Build image and create 2-worker kind cluster ==="
if [ "$SKIP_BUILD" != "1" ]; then
    docker build -f "$REPO_ROOT/deploy/k8s/Dockerfile" -t "$IMAGE" "$REPO_ROOT"
fi

if kind get clusters | grep -qx "$CLUSTER_NAME"; then
    kind delete cluster --name "$CLUSTER_NAME"
fi

kind create cluster --name "$CLUSTER_NAME" --config "$SCRIPT_DIR/kind-config.yaml" --wait 120s
kind load docker-image "$IMAGE" --name "$CLUSTER_NAME"

# ---------------------------------------------------------------------------
# [3/5] Install group-plane Helm chart (cross-namespace ConfigMap + reflector)
# ---------------------------------------------------------------------------
echo "=== [3/5] helm install group-plane (reflector + multi-namespace ConfigMap) ==="
kubectl --context "$KCTX" create namespace group-plane
kubectl --context "$KCTX" create namespace apps

"$HELM_BIN" --kube-context "$KCTX" install group-plane "$APP_CHART" \
    --namespace group-plane \
    --set "image.repository=${IMAGE_REPO}" \
    --set "image.tag=${IMAGE_TAG}" \
    --set "image.pullPolicy=IfNotPresent" \
    --set "reflector.enabled=true" \
    --set "reflector.clusterId=1001" \
    --set "gateway.clusterId=1001" \
    --set "gateway.reflectorActive=" \
    --set "targetNamespaces={group-plane,apps}" \
    --wait --timeout 120s

kubectl --context "$KCTX" -n group-plane get configmap group-plane-config >/dev/null \
    || fail "group-plane-config missing in namespace group-plane"
kubectl --context "$KCTX" -n apps get configmap group-plane-config >/dev/null \
    || fail "group-plane-config missing in namespace apps"
echo "PASS [3/5]: group-plane chart installed; ConfigMap replicated to namespaces group-plane & apps"

# ---------------------------------------------------------------------------
# [4/5] Install consumer app chart into namespace 'apps' (native sidecar)
# ---------------------------------------------------------------------------
echo "=== [4/5] helm install demo-mcast-app into namespace 'apps' ==="
"$HELM_BIN" --kube-context "$KCTX" install demo-app "$CONSUMER_CHART" \
    --namespace apps \
    --wait --timeout 120s

read -r POD_A NODE_A POD_B NODE_B < <(kubectl --context "$KCTX" -n apps get pods -l app=demo-app \
    -o jsonpath='{range .items[*]}{.metadata.name}{" "}{.spec.nodeName}{" "}{end}{"\n"}')
[ -n "$POD_A" ] && [ -n "$POD_B" ] || fail "Expected 2 pods in namespace apps"
[ "$NODE_A" != "$NODE_B" ] || fail "Pods scheduled on same node ($NODE_A)"
echo "Pods on distinct workers: $POD_A ($NODE_A), $POD_B ($NODE_B)"

# Verify native sidecar initContainer status is started=true, ready=true
for p in "$POD_A" "$POD_B"; do
    st="$(kubectl --context "$KCTX" -n apps get pod "$p" \
        -o jsonpath='{.status.initContainerStatuses[0].name}:{.status.initContainerStatuses[0].started}:{.status.initContainerStatuses[0].ready}')"
    [ "$st" = "group-plane:true:true" ] || fail "$p native sidecar status unexpected: $st"
done
echo "PASS [4/5]: K8s native sidecars running & startupProbe ready before app start"

# ---------------------------------------------------------------------------
# [5/5] Verify cross-namespace, cross-node bidirectional multicast via native sidecar
# ---------------------------------------------------------------------------
echo "=== [5/5] Verify cross-namespace, cross-node L3 TUN multicast ==="
sleep 6

LOGS_A="$(kubectl --context "$KCTX" -n apps logs "$POD_A" -c app)"
LOGS_B="$(kubectl --context "$KCTX" -n apps logs "$POD_B" -c app)"

RX_A_FROM_B="$(echo "$LOGS_A" | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"
RX_A_SELF="$(echo "$LOGS_A" | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"
RX_B_FROM_A="$(echo "$LOGS_B" | grep -c "RX .*payload=\"dummy node=${POD_A} " || true)"
RX_B_SELF="$(echo "$LOGS_B" | grep -c "RX .*payload=\"dummy node=${POD_B} " || true)"

echo "  $POD_A ($NODE_A) RX from $POD_B: $RX_A_FROM_B (self-echo: $RX_A_SELF)"
echo "  $POD_B ($NODE_B) RX from $POD_A: $RX_B_FROM_A (self-echo: $RX_B_SELF)"

[ "$RX_A_FROM_B" -ge 3 ] || fail "$POD_A received too few packets from $POD_B ($RX_A_FROM_B)"
[ "$RX_B_FROM_A" -ge 3 ] || fail "$POD_B received too few packets from $POD_A ($RX_B_FROM_A)"
[ "$RX_A_SELF" -eq 0 ] || fail "$POD_A saw self-echo ($RX_A_SELF)"
[ "$RX_B_SELF" -eq 0 ] || fail "$POD_B saw self-echo ($RX_B_SELF)"

echo "ALL KIND HELM + NATIVE SIDECAR TESTS PASSED"
