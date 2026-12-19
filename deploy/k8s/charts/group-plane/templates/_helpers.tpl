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
{{- if and .Values.reflector.enabled (not .Values.gateway.reflectorActive) }}
{{- printf "%s-reflector.%s.svc.cluster.local:%v:%v" (include "group-plane.fullname" .) .Release.Namespace .Values.reflector.dataPort .Values.reflector.ctrlPort }}
{{- else }}
{{- .Values.gateway.reflectorActive }}
{{- end }}
{{- end }}

{{- define "group-plane.reflectorStandbyEndpoint" -}}
{{- if and .Values.reflector.enabled .Values.reflector.standby.enabled (not .Values.gateway.reflectorStandby) }}
{{- printf "%s-reflector-standby.%s.svc.cluster.local:%v:%v" (include "group-plane.fullname" .) .Release.Namespace .Values.reflector.dataPort .Values.reflector.ctrlPort }}
{{- else }}
{{- .Values.gateway.reflectorStandby }}
{{- end }}
{{- end }}
