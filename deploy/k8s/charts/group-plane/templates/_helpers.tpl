{{- define "group-plane.name" -}}
{{- default .Chart.Name .Values.nameOverride | trunc 63 | trimSuffix "-" }}
{{- end }}

{{- define "group-plane.fullname" -}}
{{- if .Values.fullnameOverride }}
{{- .Values.fullnameOverride | trunc 63 | trimSuffix "-" }}
{{- else }}
{{- $name := default .Chart.Name .Values.nameOverride }}
{{- if contains $name .Release.Name }}
{{- .Release.Name | trunc 63 | trimSuffix "-" }}
{{- else }}
{{- printf "%s-%s" .Release.Name $name | trunc 63 | trimSuffix "-" }}
{{- end }}
{{- end }}
{{- end }}

{{- define "group-plane.labels" -}}
helm.sh/chart: {{ printf "%s-%s" .Chart.Name .Chart.Version | replace "+" "_" | trunc 63 | trimSuffix "-" }}
app.kubernetes.io/name: {{ include "group-plane.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
{{- end }}

{{- define "group-plane.reflectorActiveEndpoint" -}}
{{- if .Values.reflector.enabled }}
{{- printf "%s-reflector.%s.svc.cluster.local:%v:%v" (include "group-plane.fullname" .) .Release.Namespace .Values.reflector.dataPort .Values.reflector.ctrlPort }}
{{- else }}
{{- .Values.gateway.reflectorActive }}
{{- end }}
{{- end }}

{{- define "group-plane.gatewayNamespaces" -}}
{{- $nss := .Values.targetNamespaces | default list -}}
{{- if and (ne .Values.clusterMode "cilium") .Values.inject.enabled -}}
{{- $nss = concat $nss (.Values.inject.namespaces | default list) | uniq -}}
{{- end -}}
{{- if not $nss -}}
{{- $nss = list .Release.Namespace -}}
{{- end -}}
{{- toJson $nss -}}
{{- end -}}

{{/*
Webhook scope is the app namespaces only. Never default to the chart
release namespace: the injector cannot admit its own pod if that
namespace is watched before gp-inject is Ready.
*/}}
{{- define "group-plane.injectNamespaces" -}}
{{- $nss := .Values.inject.namespaces | default list -}}
{{- if not $nss -}}
{{- $nss = .Values.targetNamespaces | default list -}}
{{- end -}}
{{- $explicit := .Values.inject.namespaces | default list -}}
{{- $filtered := list -}}
{{- range $nss -}}
{{- if or (ne . $.Release.Namespace) (has . $explicit) -}}
{{- $filtered = append $filtered . -}}
{{- end -}}
{{- end -}}
{{- toJson $filtered -}}
{{- end -}}

{{- define "group-plane.reflectorStandbyEndpoint" -}}
{{- if and .Values.reflector.enabled .Values.reflector.standby.enabled }}
{{- printf "%s-reflector-standby.%s.svc.cluster.local:%v:%v" (include "group-plane.fullname" .) .Release.Namespace .Values.reflector.dataPort .Values.reflector.ctrlPort }}
{{- else }}
{{- .Values.gateway.reflectorStandby }}
{{- end }}
{{- end }}
