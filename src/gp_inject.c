/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "gp_inject.h"
#include "gp_log.h"

#define INJECT_PORT		8443
#define INJECT_REQ_MAX		(256U * 1024U)
#define INJECT_PATCH_MAX	8192U
#define INJECT_B64_MAX		12288U

#ifndef GP_INJECT_NO_MAIN
static volatile sig_atomic_t stop_flag;

static void on_sig(int sig)
{
	(void)sig;
	stop_flag = 1;
}
#endif

static const char b64_tab[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t b64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
	size_t i = 0;
	size_t o = 0;

	if (out_cap < ((in_len + 2U) / 3U) * 4U + 1U)
		return 0;
	while (i < in_len) {
		uint32_t n = (uint32_t)in[i++] << 16;
		int pad = 0;

		if (i < in_len)
			n |= (uint32_t)in[i++] << 8;
		else
			pad++;
		if (i < in_len)
			n |= (uint32_t)in[i++];
		else
			pad++;
		out[o++] = b64_tab[(n >> 18) & 63U];
		out[o++] = b64_tab[(n >> 12) & 63U];
		out[o++] = (pad >= 2) ? '=' : b64_tab[(n >> 6) & 63U];
		out[o++] = (pad >= 1) ? '=' : b64_tab[n & 63U];
	}
	out[o] = '\0';
	return o;
}

static const char *skip_ws(const char *p)
{
	while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
		p++;
	return p;
}

static const char *find_key(const char *json, const char *key)
{
	char pat[80];
	const char *p;

	if (snprintf(pat, sizeof(pat), "\"%s\"", key) >= (int)sizeof(pat))
		return NULL;
	p = json;
	while ((p = strstr(p, pat)) != NULL) {
		const char *q = skip_ws(p + strlen(pat));

		if (*q == ':')
			return skip_ws(q + 1);
		p += strlen(pat);
	}
	return NULL;
}

static bool json_copy_string(const char *p, char *out, size_t out_cap)
{
	size_t n = 0;

	if (!p || *p != '"' || out_cap == 0)
		return false;
	p++;
	while (*p && *p != '"') {
		if (*p == '\\' && p[1])
			p++;
		if (n + 1U >= out_cap)
			return false;
		out[n++] = *p++;
	}
	if (*p != '"')
		return false;
	out[n] = '\0';
	return true;
}

static bool json_has_name(const char *json, const char *name)
{
	char pat[96];

	if (snprintf(pat, sizeof(pat), "\"name\":\"%s\"", name) >= (int)sizeof(pat))
		return false;
	if (strstr(json, pat))
		return true;
	if (snprintf(pat, sizeof(pat), "\"name\": \"%s\"", name) >= (int)sizeof(pat))
		return false;
	return strstr(json, pat) != NULL;
}

static bool label_is(const char *json, const char *key, const char *want)
{
	const char *labels = find_key(json, "labels");
	const char *val;
	char got[32];

	if (!labels || *labels != '{')
		return false;
	val = find_key(labels, key);
	if (!val || !json_copy_string(val, got, sizeof(got)))
		return false;
	return strcmp(got, want) == 0;
}

static bool has_object_key(const char *json, const char *key)
{
	return find_key(json, key) != NULL;
}

static int append_patch(char *patch, size_t cap, size_t *len, const char *item)
{
	int n;

	n = snprintf(patch + *len, cap - *len, "%s%s",
		     *len > 1U ? "," : "", item);
	if (n < 0 || (size_t)n >= cap - *len)
		return -ENOSPC;
	*len += (size_t)n;
	return 0;
}

static int build_sidecar_patch(const struct gp_inject_cfg *cfg, const char *pod,
			       char *patch, size_t cap)
{
	size_t len = 0;
	char item[4096];
	bool cloud = strcmp(cfg->mode, "cloud") == 0;
	const char *pull = cfg->image_pull_policy[0] ?
			   cfg->image_pull_policy : "IfNotPresent";
	const char *probe = cloud ?
			    "ip route get 239.1.1.1 | grep -q 'dev lo'" :
			    "ip route get 239.1.1.1 | grep -q 'dev gp0'";
	int n;

	if (cap < 3)
		return -ENOSPC;
	patch[0] = '[';
	patch[1] = '\0';
	len = 1;

	if (!has_object_key(pod, "annotations")) {
		if (append_patch(patch, cap, &len,
				 "{\"op\":\"add\",\"path\":\"/metadata/annotations\",\"value\":{}}") < 0)
			return -ENOSPC;
	}
	if (append_patch(patch, cap, &len,
			 "{\"op\":\"add\",\"path\":\"/metadata/annotations/group-plane.io~1injected\",\"value\":\"true\"}") < 0)
		return -ENOSPC;

	if (!has_object_key(pod, "initContainers")) {
		if (append_patch(patch, cap, &len,
				 "{\"op\":\"add\",\"path\":\"/spec/initContainers\",\"value\":[]}") < 0)
			return -ENOSPC;
	}
	if (!has_object_key(pod, "volumes")) {
		if (append_patch(patch, cap, &len,
				 "{\"op\":\"add\",\"path\":\"/spec/volumes\",\"value\":[]}") < 0)
			return -ENOSPC;
	}

	if (cloud) {
		n = snprintf(item, sizeof(item),
			     "{\"op\":\"add\",\"path\":\"/spec/initContainers/-\",\"value\":{"
			     "\"name\":\"mcast-lo-setup\",\"image\":\"%s\","
			     "\"imagePullPolicy\":\"%s\","
			     "\"securityContext\":{\"capabilities\":{\"add\":[\"NET_ADMIN\"]}},"
			     "\"command\":[\"/bin/sh\",\"-ec\","
			     "\"ip link set lo multicast on; ip route replace 239.0.0.0/8 dev lo\"]}}",
			     cfg->image, pull);
		if (n < 0 || (size_t)n >= sizeof(item))
			return -ENOSPC;
		if (append_patch(patch, cap, &len, item) < 0)
			return -ENOSPC;
	}

	n = snprintf(item, sizeof(item),
		     "{\"op\":\"add\",\"path\":\"/spec/initContainers/-\",\"value\":{"
		     "\"name\":\"group-plane\",\"image\":\"%s\","
		     "\"imagePullPolicy\":\"%s\","
		     "\"restartPolicy\":\"Always\","
		     "\"env\":[{\"name\":\"GP_LOG_LEVEL\",\"value\":\"%s\"}],"
		     "\"args\":[\"-c\",\"/etc/group-plane/%s.conf\"],"
		     "\"securityContext\":{\"capabilities\":{\"add\":[\"NET_ADMIN\"]}%s},"
		     "\"startupProbe\":{\"exec\":{\"command\":[\"/bin/sh\",\"-c\",\"%s\"]},"
		     "\"initialDelaySeconds\":0,\"periodSeconds\":1,\"failureThreshold\":30},"
		     "\"volumeMounts\":[{\"name\":\"gp-config\",\"mountPath\":\"/etc/group-plane\",\"readOnly\":true}%s],"
		     "\"resources\":{\"requests\":{\"cpu\":\"25m\",\"memory\":\"16Mi\"},"
		     "\"limits\":{\"memory\":\"64Mi\"}}}}",
		     cfg->image, pull, cfg->log_level, cloud ? "cloud" : "tun",
		     cloud ? "" : ",\"privileged\":true",
		     probe,
		     cloud ? "" :
		     ",{\"name\":\"dev-net-tun\",\"mountPath\":\"/dev/net/tun\"}");
	if (n < 0 || (size_t)n >= sizeof(item))
		return -ENOSPC;
	if (append_patch(patch, cap, &len, item) < 0)
		return -ENOSPC;

	n = snprintf(item, sizeof(item),
		     "{\"op\":\"add\",\"path\":\"/spec/volumes/-\",\"value\":{"
		     "\"name\":\"gp-config\",\"configMap\":{\"name\":\"%s\"}}}",
		     cfg->config_map);
	if (n < 0 || (size_t)n >= sizeof(item))
		return -ENOSPC;
	if (append_patch(patch, cap, &len, item) < 0)
		return -ENOSPC;

	if (!cloud) {
		if (append_patch(patch, cap, &len,
				 "{\"op\":\"add\",\"path\":\"/spec/volumes/-\",\"value\":{"
				 "\"name\":\"dev-net-tun\",\"hostPath\":{"
				 "\"path\":\"/dev/net/tun\",\"type\":\"CharDevice\"}}}") < 0)
			return -ENOSPC;
	}

	if (len + 2U > cap)
		return -ENOSPC;
	patch[len++] = ']';
	patch[len] = '\0';
	return 0;
}

static int write_allow(const char *uid, const char *patch_b64,
		       char *out, size_t out_cap)
{
	int n;

	if (patch_b64) {
		n = snprintf(out, out_cap,
			     "{\"apiVersion\":\"admission.k8s.io/v1\","
			     "\"kind\":\"AdmissionReview\",\"response\":{"
			     "\"uid\":\"%s\",\"allowed\":true,"
			     "\"patchType\":\"JSONPatch\",\"patch\":\"%s\"}}",
			     uid, patch_b64);
	} else {
		n = snprintf(out, out_cap,
			     "{\"apiVersion\":\"admission.k8s.io/v1\","
			     "\"kind\":\"AdmissionReview\",\"response\":{"
			     "\"uid\":\"%s\",\"allowed\":true}}",
			     uid);
	}
	if (n < 0 || (size_t)n >= out_cap)
		return -ENOSPC;
	return 0;
}

int gp_inject_handle(const struct gp_inject_cfg *cfg, const char *review,
		     char *out, size_t out_cap)
{
	char uid[80];
	char patch[INJECT_PATCH_MAX];
	char b64[INJECT_B64_MAX];
	const char *uid_p;
	const char *object;
	bool want;

	if (!cfg || !review || !out)
		return -EINVAL;

	uid_p = find_key(review, "uid");
	if (!uid_p || !json_copy_string(uid_p, uid, sizeof(uid)))
		return -EINVAL;
	object = find_key(review, "object");
	if (!object)
		return write_allow(uid, NULL, out, out_cap);

	if (json_has_name(object, "group-plane") ||
	    json_has_name(object, "reflector") ||
	    json_has_name(object, "gp-inject") ||
	    json_has_name(object, "gp-igmp") ||
	    label_is(object, "group-plane.io/injected", "true") ||
	    label_is(object, "app.kubernetes.io/component", "igmp") ||
	    label_is(object, "app.kubernetes.io/component", "bridge") ||
	    label_is(object, "app.kubernetes.io/component", "bridge-standby") ||
	    label_is(object, "app.kubernetes.io/component", "inject") ||
	    label_is(object, "app.kubernetes.io/component", "reflector-active") ||
	    label_is(object, "app.kubernetes.io/component", "reflector-standby"))
		return write_allow(uid, NULL, out, out_cap);

	want = cfg->inject_all ||
	       label_is(object, "group-plane.io/inject", "true");
	if (!want || label_is(object, "group-plane.io/inject", "false"))
		return write_allow(uid, NULL, out, out_cap);

	if (build_sidecar_patch(cfg, object, patch, sizeof(patch)) < 0)
		return -ENOSPC;
	if (b64_encode((const uint8_t *)patch, strlen(patch), b64, sizeof(b64)) == 0)
		return -ENOSPC;
	return write_allow(uid, b64, out, out_cap);
}

#ifndef GP_INJECT_NO_MAIN
static int read_http(SSL *ssl, char *buf, size_t cap, size_t *body_off,
		     size_t *body_len)
{
	size_t n = 0;

	while (n + 1U < cap) {
		int r = SSL_read(ssl, buf + n, (int)(cap - 1U - n));
		const char *hdr_end;
		const char *cl;

		if (r <= 0)
			return -EIO;
		n += (size_t)r;
		buf[n] = '\0';
		hdr_end = strstr(buf, "\r\n\r\n");
		if (!hdr_end)
			continue;
		*body_off = (size_t)(hdr_end + 4 - buf);
		cl = strstr(buf, "Content-Length:");
		if (!cl)
			cl = strstr(buf, "content-length:");
		if (!cl) {
			/* Kubernetes HTTPS probes send GET with no body. */
			*body_len = 0;
			return 0;
		}
		*body_len = (size_t)strtoul(cl + 15, NULL, 10);
		if (*body_off + *body_len > n) {
			if (*body_off + *body_len + 1U > cap)
				return -ENOSPC;
			continue;
		}
		return 0;
	}
	return -ENOSPC;
}

static int write_http(SSL *ssl, int code, const char *ctype, const char *body)
{
	char hdr[256];
	int n;
	size_t body_len = body ? strlen(body) : 0;

	n = snprintf(hdr, sizeof(hdr),
		     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\n"
		     "Content-Length: %zu\r\nConnection: close\r\n\r\n",
		     code, code == 200 ? "OK" : "Bad Request",
		     ctype, body_len);
	if (n < 0 || SSL_write(ssl, hdr, n) != n)
		return -EIO;
	if (body_len > 0 && SSL_write(ssl, body, (int)body_len) != (int)body_len)
		return -EIO;
	return 0;
}

static void load_cfg(struct gp_inject_cfg *cfg)
{
	const char *v;

	memset(cfg, 0, sizeof(*cfg));
	snprintf(cfg->mode, sizeof(cfg->mode), "cloud");
	snprintf(cfg->image, sizeof(cfg->image),
		 "ghcr.io/example/group-plane:1.0.0");
	snprintf(cfg->image_pull_policy, sizeof(cfg->image_pull_policy),
		 "IfNotPresent");
	snprintf(cfg->config_map, sizeof(cfg->config_map), "group-plane-config");
	snprintf(cfg->log_level, sizeof(cfg->log_level), "info");
	cfg->inject_all = true;

	v = getenv("GP_INJECT_MODE");
	if (v && v[0])
		snprintf(cfg->mode, sizeof(cfg->mode), "%s", v);
	v = getenv("GP_INJECT_IMAGE");
	if (v && v[0])
		snprintf(cfg->image, sizeof(cfg->image), "%s", v);
	v = getenv("GP_INJECT_PULL_POLICY");
	if (v && v[0])
		snprintf(cfg->image_pull_policy, sizeof(cfg->image_pull_policy),
			 "%s", v);
	v = getenv("GP_INJECT_CONFIGMAP");
	if (v && v[0])
		snprintf(cfg->config_map, sizeof(cfg->config_map), "%s", v);
	v = getenv("GP_INJECT_LOG_LEVEL");
	if (v && v[0])
		snprintf(cfg->log_level, sizeof(cfg->log_level), "%s", v);
	v = getenv("GP_INJECT_ALL");
	if (v && (strcmp(v, "0") == 0 || strcmp(v, "false") == 0))
		cfg->inject_all = false;
}

int main(int argc, char **argv)
{
	struct gp_inject_cfg cfg;
	SSL_CTX *ctx;
	const char *cert;
	const char *key;
	int fd;
	struct sockaddr_in addr;

	if (argc == 2 && strcmp(argv[1], "-h") == 0) {
		fprintf(stderr, "Usage: gp-inject\n"
			"Env: GP_INJECT_MODE GP_INJECT_IMAGE GP_INJECT_PULL_POLICY\n"
			"     GP_INJECT_CONFIGMAP GP_INJECT_CERT GP_INJECT_KEY\n"
			"     GP_INJECT_ALL\n");
		return 0;
	}

	load_cfg(&cfg);
	cert = getenv("GP_INJECT_CERT");
	key = getenv("GP_INJECT_KEY");
	if (!cert)
		cert = "/etc/gp-inject/tls.crt";
	if (!key)
		key = "/etc/gp-inject/tls.key";

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	ctx = SSL_CTX_new(TLS_server_method());
	if (!ctx) {
		gp_err("SSL_CTX_new failed");
		return 1;
	}
	if (SSL_CTX_use_certificate_file(ctx, cert, SSL_FILETYPE_PEM) != 1 ||
	    SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1) {
		gp_err("failed to load TLS cert or key");
		SSL_CTX_free(ctx);
		return 1;
	}

	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		gp_err("socket failed: %s", strerror(errno));
		SSL_CTX_free(ctx);
		return 1;
	}
	{
		int on = 1;

		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(INJECT_PORT);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(fd, 16) < 0) {
		gp_err("bind/listen failed: %s", strerror(errno));
		close(fd);
		SSL_CTX_free(ctx);
		return 1;
	}
	{
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };

		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	}

	gp_info("gp-inject listening on :%u mode=%s image=%s",
		INJECT_PORT, cfg.mode, cfg.image);

	while (!stop_flag) {
		int cfd = accept(fd, NULL, NULL);
		SSL *ssl;
		char *req;
		char resp[16384];
		size_t body_off = 0;
		size_t body_len = 0;

		if (cfd < 0) {
			if (errno == EINTR || errno == EAGAIN ||
			    errno == EWOULDBLOCK)
				continue;
			break;
		}
		ssl = SSL_new(ctx);
		if (!ssl) {
			close(cfd);
			continue;
		}
		SSL_set_fd(ssl, cfd);
		if (SSL_accept(ssl) != 1) {
			SSL_free(ssl);
			close(cfd);
			continue;
		}

		req = calloc(1, INJECT_REQ_MAX);
		if (!req) {
			SSL_free(ssl);
			close(cfd);
			continue;
		}
		if (read_http(ssl, req, INJECT_REQ_MAX, &body_off, &body_len) == 0) {
			if (strncmp(req, "GET /healthz", 12) == 0) {
				(void)write_http(ssl, 200, "text/plain", "ok");
			} else if (gp_inject_handle(&cfg, req + body_off,
						    resp, sizeof(resp)) == 0) {
				(void)write_http(ssl, 200, "application/json",
						 resp);
			} else {
				(void)write_http(ssl, 400, "text/plain",
						 "bad request");
			}
		}
		free(req);
		SSL_shutdown(ssl);
		SSL_free(ssl);
		close(cfd);
	}

	close(fd);
	SSL_CTX_free(ctx);
	return 0;
}
#endif
