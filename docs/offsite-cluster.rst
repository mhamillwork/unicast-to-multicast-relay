================
Off-site cluster
================

Hand this page, the chart, and one values file to the other site.
Their applications stay unmodified. Their cluster unicasts to the
Azure reflector. Azure NICs and the path between sites carry no
``239``.

The other site needs:

- the ``group-plane`` image
- unicast reachability to the Azure reflector on UDP ``7000`` and
  ``7001``
- the same ``cluster_id`` as the Azure group plane
- one of the two packages below

Cilium mode, preferred handoff
==============================

Use this when the off-site cluster can run Cilium 1.20.x with VXLAN
and ``multicast-enabled=true``.

::

   helm upgrade --install group-plane deploy/k8s/charts/group-plane \
     --namespace group-plane --create-namespace \
     -f deploy/k8s/charts/group-plane/values-offsite-cilium.yaml

Edit the values file first:

- ``image.repository`` and ``image.tag``
- ``gateway.clusterId``
- ``gateway.reflectorActive``

The chart installs the ``gp-igmp`` DaemonSet and one cluster bridge,
plus an optional standby. Application pods send native ``239`` and
do not run a sidecar.

The off-site bridge uses the same ``cluster_id`` as Azure and talks
to the Azure reflector. ``SHALL.md`` requires that each bridge sees
the other bridge's groups as outside interest, so an Azure
Cilium-mode cluster and an off-site Cilium-mode cluster can share one
group plane. That behavior is still an open item. Until it is done,
the reflector leaves other bridges out of the interest it sends.

Sidecar mode, fallback handoff
==============================

Use this on a Kubernetes cluster whose CNI does not carry multicast.

::

   helm upgrade --install group-plane deploy/k8s/charts/group-plane \
     --namespace group-plane --create-namespace \
     -f deploy/k8s/charts/group-plane/values-offsite-sidecar.yaml

Edit the values file first:

- ``image.repository`` and ``image.tag``
- ``gateway.clusterId``
- ``gateway.reflectorActive``
- ``gateway.mode`` — ``tun`` (``gp0``) by default. Use ``cloud``
  where ``/dev/net/tun`` is not allowed.
- ``targetNamespaces`` and ``inject.namespaces``

The chart installs:

- the sidecar ConfigMap in each listed app namespace
- ``gp-inject``, a mutating webhook

After that, every new pod in those namespaces gets a sidecar
automatically. Existing pods must be recreated. A pod that must stay
untouched sets label ``group-plane.io/inject=false``.

The sidecar speaks ``239`` on the pod's local multicast interface and
unicasts to the Azure reflector. Other Azure members, VMs, and LAN
gateways receive the payload through that reflector.

What the other site does not configure
======================================

Their application containers do not point at the sidecar, the
bridge, or the reflector. Cilium mode uses Cilium. Sidecar mode
injects the sidecar. In both cases the only unicast peer they need is
the Azure reflector address in the values file.
