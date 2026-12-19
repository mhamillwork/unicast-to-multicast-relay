{{/*
group-plane-sidecar Helm library chart (Kubernetes >= 1.29 native sidecar).

Usage in an application Helm chart:
  1. Add dependency in Chart.yaml:
       dependencies:
         - name: group-plane-sidecar
           version: "1.0.0"
           repository: "file://../path/to/deploy/k8s/charts/group-plane-sidecar"
  2. Add 2 includes to Deployment / StatefulSet / Job pod template spec:
       initContainers:
         {{- include "group-plane.initContainers" . | nindent 8 }}
       volumes:
         {{- include "group-plane.volumes" . | nindent 8 }}
  3. Enable via values.yaml or helmfile.yaml:
       groupPlane:
         enabled: true
         mode: tun                 # or "cloud"
         configMapName: group-plane-config
         image:
           repository: ghcr.io/example/group-plane
           tag: "1.0.0"
           pullPolicy: IfNotPresent
         logLevel: info
         tunIface: gp0
         privileged: true          # ignored when devicePlugin.enabled is true
         devicePlugin:
           enabled: false
           resource: squat.ai/tun
         resources:
           requests:
             cpu: 25m
             memory: 16Mi
           limits:
             memory: 64Mi
*/}}

{{- define "group-plane.initContainers" -}}
{{- $gp := default dict .Values.groupPlane -}}
{{- if $gp.enabled -}}
{{- $mode := default "tun" $gp.mode -}}
{{- $img := default dict $gp.image -}}
{{- $repo := default "ghcr.io/example/group-plane" $img.repository -}}
{{- $tag := default "1.0.0" $img.tag -}}
{{- $pull := default "IfNotPresent" $img.pullPolicy -}}
{{- $logLevel := default "info" $gp.logLevel -}}
{{- $tunIface := default "gp0" $gp.tunIface -}}
{{- $dp := default dict $gp.devicePlugin -}}
{{- $dpEnabled := default false $dp.enabled -}}
{{- $dpResource := default "squat.ai/tun" $dp.resource -}}
{{- $privileged := true -}}
{{- if hasKey $gp "privileged" -}}
{{- $privileged = $gp.privileged -}}
{{- end -}}
{{- $res := default dict $gp.resources -}}
{{- if eq $mode "tun" -}}
- name: group-plane
  image: "{{ $repo }}:{{ $tag }}"
  imagePullPolicy: {{ $pull }}
  restartPolicy: Always
  securityContext:
    {{- if $dpEnabled }}
    privileged: false
    {{- else }}
    privileged: {{ $privileged }}
    {{- end }}
    capabilities:
      add:
        - NET_ADMIN
  env:
    - name: GP_LOG_LEVEL
      value: {{ $logLevel | quote }}
  args:
    - "-c"
    - "/etc/group-plane/tun.conf"
  startupProbe:
    exec:
      command:
        - /bin/sh
        - -c
        - {{ printf "ip route get 239.1.1.1 | grep -q 'dev %s'" $tunIface | quote }}
    initialDelaySeconds: 0
    periodSeconds: 1
    failureThreshold: 30
  volumeMounts:
    - name: gp-config
      mountPath: /etc/group-plane
      readOnly: true
    {{- if not $dpEnabled }}
    - name: dev-net-tun
      mountPath: /dev/net/tun
    {{- end }}
  {{- if or $dpEnabled $res }}
  resources:
    {{- if $res.requests }}
    requests:
      {{- toYaml $res.requests | nindent 6 }}
    {{- end }}
    {{- if or $dpEnabled $res.limits }}
    limits:
      {{- if $res.limits }}
      {{- toYaml $res.limits | nindent 6 }}
      {{- end }}
      {{- if $dpEnabled }}
      {{ $dpResource }}: 1
      {{- end }}
    {{- end }}
  {{- end }}
{{- else if eq $mode "cloud" -}}
- name: mcast-lo-setup
  image: "{{ $repo }}:{{ $tag }}"
  imagePullPolicy: {{ $pull }}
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
- name: group-plane
  image: "{{ $repo }}:{{ $tag }}"
  imagePullPolicy: {{ $pull }}
  restartPolicy: Always
  env:
    - name: GP_LOG_LEVEL
      value: {{ $logLevel | quote }}
  args:
    - "-c"
    - "/etc/group-plane/cloud.conf"
  startupProbe:
    exec:
      command:
        - /bin/sh
        - -c
        - "ip route get 239.1.1.1 | grep -q 'dev lo'"
    initialDelaySeconds: 0
    periodSeconds: 1
    failureThreshold: 30
  volumeMounts:
    - name: gp-config
      mountPath: /etc/group-plane
      readOnly: true
  {{- if $res }}
  resources:
    {{- toYaml $res | nindent 4 }}
  {{- end }}
{{- else -}}
{{- fail (printf "Unsupported groupPlane.mode '%s' (expected 'tun' or 'cloud')" $mode) -}}
{{- end -}}
{{- end -}}
{{- end -}}

{{- define "group-plane.volumes" -}}
{{- $gp := default dict .Values.groupPlane -}}
{{- if $gp.enabled -}}
{{- $mode := default "tun" $gp.mode -}}
{{- $cmName := default "group-plane-config" $gp.configMapName -}}
{{- $dp := default dict $gp.devicePlugin -}}
{{- $dpEnabled := default false $dp.enabled -}}
- name: gp-config
  configMap:
    name: {{ $cmName }}
{{- if and (eq $mode "tun") (not $dpEnabled) }}
- name: dev-net-tun
  hostPath:
    path: /dev/net/tun
    type: CharDevice
{{- end -}}
{{- end -}}
{{- end -}}
