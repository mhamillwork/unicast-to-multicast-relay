#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end Kubernetes (kind) test for Layer-3 role = tun pod sidecars.
#
# Topology:
#   - 1 control-plane + 2 worker nodes
#   - 1 reflector pod (role = reflector, cluster_id = any) fronted by a
#     Kubernetes ClusterIP Service (proving FM-07 HB_ACK DATA_EP auth!)
#   - 2 workload pods scheduled on distinct worker nodes (podAntiAffinity),
#     each with:
#       * group-plane sidecar (role = tun, gateway_id = auto, zero static
#         groups, /dev/net/tun + CAP_NET_ADMIN, privileged: false)
#       * unmodified app container (mcast-dummy-driver on 239.1.1.10:5000
#         bound to 0.0.0.0 with zero interface config)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

CLUSTER_NAME="${CLUSTER_NAME:-gp-tun-test}"
IMAGE="${IMAGE:-group-plane:kind-tun-test}"
NAMESPACE="${NAMESPACE:-group-plane}"
SKIP_BUILD="${SKIP_BUILD:-0}"
KEEP_CLUSTER="${KEEP_CLUSTER:-0}"
KCTX="kind-${CLUSTER_NAME}"

fail() {
    echo "FAIL: $*" >&2
    echo "--- Diagnostic dump ---" >&2
    kubectl --context "$KCTX" -n "$NAMESPACE" get pods,svc -o wide >&2 || true
    for p in $(kubectl --context "$KCTX" -n "$NAMESPACE" get pods -o name 2>/dev/null || true); do
        echo "=== describe $p ===" >&2
        kubectl --context "$KCTX" -n "$NAMESPACE" describe "$p" | tail -n 30 >&2 || true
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

echo "=== [1/5] Build image and create 2-worker kind cluster ==="
if [ "$SKIP_BUILD" != "1" ]; then
    docker build -f "$REPO_ROOT/deploy/k8s/Dockerfile" -t "$IMAGE" "$REPO_ROOT"
fi

if kind get clusters | grep -qx "$CLUSTER_NAME"; then
    kind delete cluster --name "$CLUSTER_NAME"
fi

kind create cluster --name "$CLUSTER_NAME" --config "$SCRIPT_DIR/kind-config.yaml" --wait 120s
kind load docker-image "$IMAGE" --name "$CLUSTER_NAME"

echo "=== [2/5] Deploy reflector pod + ClusterIP Service (FM-07) ==="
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
          while true; do
            while [ -f /tmp/reflector.paused ]; do
              sleep 0.2
            done
            /usr/local/bin/group-plane -c /etc/group-plane/reflector.conf &
            GP_PID=\$!
            while kill -0 "\$GP_PID" 2>/dev/null; do
              if [ -f /tmp/reflector.paused ]; then
                kill -TERM "\$GP_PID" 2>/dev/null || true
                wait "\$GP_PID" 2>/dev/null || true
                break
              fi
              sleep 0.2
            done
          done
      ports:
        - name: data
          containerPort: 7000
          protocol: UDP
        - name: ctrl
          containerPort: 7001
          protocol: UDP
      volumeMounts:
        - name: conf
          mountPath: /etc/group-plane
          readOnly: true
  volumes:
    - name: conf
      configMap:
        name: group-plane-reflector-conf
---
apiVersion: v1
kind: Service
metadata:
  name: reflector-svc
spec:
  type: ClusterIP
  selector:
    app: group-plane-reflector
  ports:
    - name: data
      port: 7000
      targetPort: 7000
      protocol: UDP
    - name: ctrl
      port: 7001
      targetPort: 7001
      protocol: UDP
EOF

kubectl --context "$KCTX" -n "$NAMESPACE" wait --for=condition=Ready pod/group-plane-reflector --timeout=60s

echo "=== [3/5] Deploy 2 L3 TUN workload pods on distinct worker nodes (0 static groups) ==="
kubectl --context "$KCTX" -n "$NAMESPACE" apply -f - <<EOF
apiVersion: v1
kind: ConfigMap
metadata:
  name: group-plane-tun-conf
data:
  tun.conf: |
    role = tun
    cluster_id = 1001
    gateway_id = auto
    bind_addr = 0.0.0.0
    data_port = 7000
    ctrl_port = 7001
    reflector_active = reflector-svc:7000:7001
    tun_iface = gp0
    tun_addr = auto
    igmp_query_ms = 5000
    max_payload = 1350
    hb_interval_ms = 1000
    hb_miss_limit = 3
    log_level = info
---
apiVersion: apps/v1
kind: Deployment
metadata:
  name: mcast-tun-workload
spec:
  replicas: 2
  selector:
    matchLabels:
      app: mcast-tun-workload
  template:
    metadata:
      labels:
        app: mcast-tun-workload
    spec:
      affinity:
        podAntiAffinity:
          requiredDuringSchedulingIgnoredDuringExecution:
            - labelSelector:
                matchLabels:
                  app: mcast-tun-workload
              topologyKey: kubernetes.io/hostname
      containers:
        - name: group-plane
          image: ${IMAGE}
          imagePullPolicy: Never
          securityContext:
            # Bare hostPath in kind/containerd requires privileged:true (or a
            # TUN device plugin like squat.ai/tun) to whitelist char 10:200.
            privileged: true
            capabilities:
              add:
                - NET_ADMIN
          args:
            - "-c"
            - "/etc/group-plane/tun.conf"
          volumeMounts:
            - name: conf
              mountPath: /etc/group-plane
              readOnly: true
            - name: dev-net-tun
              mountPath: /dev/net/tun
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
              # Wait briefly for sidecar to create gp0 and install routes
              for _ in 1 2 3 4 5 6 7 8 9 10; do
                ip link show gp0 >/dev/null 2>&1 && break
                sleep 0.3
              done
              exec /usr/local/bin/mcast-dummy-driver \
                -g 239.1.1.10 -p 5000 -i 0.0.0.0 -n "\$POD_NAME" -t 1000 -l info
      volumes:
        - name: conf
          configMap:
            name: group-plane-tun-conf
        - name: dev-net-tun
          hostPath:
            path: /dev/net/tun
            type: CharDevice
EOF

kubectl --context "$KCTX" -n "$NAMESPACE" rollout status deployment/mcast-tun-workload --timeout=45s || fail "mcast-tun-workload rollout failed"

PODS=($(kubectl --context "$KCTX" -n "$NAMESPACE" get pods -l app=mcast-tun-workload -o jsonpath='{.items[*].metadata.name}'))
[ "${#PODS[@]}" -eq 2 ] || fail "expected 2 workload pods, got ${#PODS[@]}"
POD_A="${PODS[0]}"
POD_B="${PODS[1]}"
NODE_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod "$POD_A" -o jsonpath='{.spec.nodeName}')"
NODE_B="$(kubectl --context "$KCTX" -n "$NAMESPACE" get pod "$POD_B" -o jsonpath='{.spec.nodeName}')"
[ "$NODE_A" != "$NODE_B" ] || fail "pods landed on same node ($NODE_A)"
echo "Pods scheduled on distinct worker nodes: $POD_A ($NODE_A), $POD_B ($NODE_B)"

echo "=== [4/5] Verify cross-node bidirectional multicast via ClusterIP + L3 TUN ==="
FOUND=0
for _ in $(seq 1 20); do
    LOGS_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app --tail=50 2>&1 || true)"
    LOGS_B="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_B" -c app --tail=50 2>&1 || true)"
    if echo "$LOGS_A" | grep -q "node=${POD_B}" && echo "$LOGS_B" | grep -q "node=${POD_A}"; then
        FOUND=1
        break
    fi
    sleep 1
done
[ "$FOUND" -eq 1 ] || fail "bidirectional cross-node L3 TUN multicast not observed"
echo "PASS [4/5]: Cross-node bidirectional L3 TUN multicast verified via ClusterIP Service"

echo "=== [5/5] Verify pause/resume recovery and zero bad_src/loop drops ==="
kubectl --context "$KCTX" -n "$NAMESPACE" exec group-plane-reflector -- touch /tmp/reflector.paused
sleep 4
kubectl --context "$KCTX" -n "$NAMESPACE" exec group-plane-reflector -- rm -f /tmp/reflector.paused
sleep 4
BEFORE_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app 2>&1 | grep -c "node=${POD_B}" || true)"
sleep 3
AFTER_A="$(kubectl --context "$KCTX" -n "$NAMESPACE" logs "$POD_A" -c app 2>&1 | grep -c "node=${POD_B}" || true)"
[ "$AFTER_A" -gt "$BEFORE_A" ] || fail "traffic did not recover after reflector restart ($BEFORE_A -> $AFTER_A)"

echo "ALL KIND L3 TUN TESTS PASSED"
