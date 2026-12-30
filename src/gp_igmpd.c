/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gp_cilium_maps.h"
#include "gp_http.h"
#include "gp_igmp.h"
#include "gp_log.h"
#include "gp_mcast_ctrl.h"
#include "gp_net.h"
#include "gp_proto.h"

#define IGMPD_MAX_EVENTS	16
#define IGMPD_FRAME_MAX		2048
#define IGMPD_K8S_BODY		(512 * 1024)
#define IGMPD_MAX_PODS		512
#define IGMPD_MAX_REINJECT	16
#define IGMPD_PARSE_GROUPS	32

struct igmpd_cfg {
	char		config_path[512];
	char		pin_dir[256];
	char		vxlan_iface[16];
	char		cilium_host_iface[16];
	char		bridge_host[256];
	char		peer_service[256];
	uint16_t	gossip_port;
	uint16_t	health_port;
	uint32_t	expire_ms;
	uint32_t	publish_ms;
	uint32_t	startup_grace_ms;
	uint32_t	query_interval_ms;
	uint16_t	http_port;
	enum gp_log_level log_level;
	uint32_t	static_ips[GP_MAX_GROUPS];
	uint16_t	static_ports[GP_MAX_GROUPS];
	size_t		static_count;
	bool		check_only;
	bool		active_querier;
};

struct igmpd_stats {
	uint64_t rx_igmp;
	uint64_t rx_mcast;
	uint64_t joins;
	uint64_t leaves;
	uint64_t groups_created;
	uint64_t publishes;
	uint64_t k8s_ok;
	uint64_t k8s_err;
};

struct igmpd_ctx {
	struct igmpd_cfg	cfg;
	struct gp_mcast_state	state;
	struct gp_cilium_maps	maps;
	struct igmpd_stats	stats;
	int			pkt_fd;
	int			gossip_fd;
	int			health_fd;
	int			http_fd;
	int			timer_fd;
	int			sig_fd;
	int			epfd;
	uint32_t		node_id;
	uint32_t		cilium_ip;
	uint32_t		pub_seq;
	uint64_t		start_ms;
	uint64_t		last_query_ms;
	struct sockaddr_in	bridge_addr;
	bool			bridge_resolved;
	char			k8s_token[4096];
	char			k8s_host[256];
	char			node_name[256];
	uint32_t		pod_ips[IGMPD_MAX_PODS];
	size_t			pod_count;
	bool			k8s_pods_valid;
	bool			dirty;
	struct {
		uint8_t		frame[IGMPD_FRAME_MAX];
		size_t		len;
		unsigned int	ifindex;
	} reinject[IGMPD_MAX_REINJECT];
	size_t			reinject_count;
};

static bool deletes_allowed(const struct igmpd_ctx *ctx);

static char *trim(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
		s++;
	if (*s == '\0')
		return s;
	end = s + strlen(s) - 1;
	while (end > s && (*end == ' ' || *end == '\t' || *end == '\n' ||
			   *end == '\r')) {
		*end = '\0';
		end--;
	}
	return s;
}

static int load_cfg(const char *path, struct igmpd_cfg *cfg)
{
	FILE *fp;
	char line[512];
	int lineno = 0;

	memset(cfg, 0, sizeof(*cfg));
	snprintf(cfg->pin_dir, sizeof(cfg->pin_dir),
		 "/sys/fs/bpf/tc/globals");
	snprintf(cfg->vxlan_iface, sizeof(cfg->vxlan_iface), "cilium_vxlan");
	snprintf(cfg->cilium_host_iface, sizeof(cfg->cilium_host_iface),
		 "cilium_host");
	cfg->gossip_port = GP_DEFAULT_PUB_PORT;
	cfg->health_port = GP_DEFAULT_HEALTH_PORT;
	cfg->expire_ms = 25000;
	cfg->publish_ms = 1000;
	cfg->startup_grace_ms = 15000;
	cfg->query_interval_ms = 125000;
	cfg->http_port = 9080;
	cfg->active_querier = true;
	cfg->log_level = GP_LOG_INFO;
	snprintf(cfg->config_path, sizeof(cfg->config_path), "%s", path);

	fp = fopen(path, "r");
	if (!fp) {
		gp_err("cannot open config '%s': %s", path, strerror(errno));
		return -errno;
	}

	while (fgets(line, sizeof(line), fp) != NULL) {
		char *eq;
		char *key;
		char *val;
		char *hash;

		lineno++;
		hash = strchr(line, '#');
		if (hash)
			*hash = '\0';
		key = trim(line);
		if (*key == '\0')
			continue;
		eq = strchr(key, '=');
		if (!eq) {
			gp_err("%s:%d: expected 'key = value'", path, lineno);
			fclose(fp);
			return -EINVAL;
		}
		*eq = '\0';
		val = trim(eq + 1);
		key = trim(key);

		if (strcmp(key, "bpf_pin_dir") == 0) {
			snprintf(cfg->pin_dir, sizeof(cfg->pin_dir), "%s", val);
		} else if (strcmp(key, "vxlan_iface") == 0) {
			snprintf(cfg->vxlan_iface, sizeof(cfg->vxlan_iface),
				 "%s", val);
		} else if (strcmp(key, "cilium_host_iface") == 0) {
			snprintf(cfg->cilium_host_iface,
				 sizeof(cfg->cilium_host_iface), "%s", val);
		} else if (strcmp(key, "bridge_host") == 0) {
			snprintf(cfg->bridge_host, sizeof(cfg->bridge_host),
				 "%s", val);
		} else if (strcmp(key, "peer_service") == 0) {
			snprintf(cfg->peer_service, sizeof(cfg->peer_service),
				 "%s", val);
		} else if (strcmp(key, "gossip_port") == 0) {
			cfg->gossip_port = (uint16_t)atoi(val);
		} else if (strcmp(key, "health_port") == 0) {
			cfg->health_port = (uint16_t)atoi(val);
		} else if (strcmp(key, "expire_ms") == 0) {
			cfg->expire_ms = (uint32_t)atoi(val);
		} else if (strcmp(key, "publish_ms") == 0) {
			cfg->publish_ms = (uint32_t)atoi(val);
		} else if (strcmp(key, "startup_grace_ms") == 0) {
			cfg->startup_grace_ms = (uint32_t)atoi(val);
		} else if (strcmp(key, "query_interval_ms") == 0) {
			cfg->query_interval_ms = (uint32_t)atoi(val);
		} else if (strcmp(key, "http_port") == 0) {
			cfg->http_port = (uint16_t)atoi(val);
		} else if (strcmp(key, "active_querier") == 0) {
			cfg->active_querier = (strcmp(val, "true") == 0 ||
					       strcmp(val, "1") == 0);
		} else if (strcmp(key, "log_level") == 0) {
			if (gp_log_parse_level(val, &cfg->log_level) < 0) {
				fclose(fp);
				return -EINVAL;
			}
		} else if (strcmp(key, "group") == 0) {
			unsigned int a, b, c, d, port;

			if (cfg->static_count >= GP_MAX_GROUPS ||
			    sscanf(val, "%u.%u.%u.%u %u", &a, &b, &c, &d,
				   &port) != 5) {
				fclose(fp);
				return -EINVAL;
			}
			cfg->static_ips[cfg->static_count] =
				(a << 24) | (b << 16) | (c << 8) | d;
			cfg->static_ports[cfg->static_count] = (uint16_t)port;
			cfg->static_count++;
		} else {
			gp_err("%s:%d: unknown key '%s'", path, lineno, key);
			fclose(fp);
			return -EINVAL;
		}
	}
	fclose(fp);
	if (cfg->gossip_port == 0 || cfg->health_port == 0 ||
	    cfg->http_port == 0)
		return -EINVAL;
	return 0;
}

static int add_epoll(int epfd, int fd)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void load_k8s_token(struct igmpd_ctx *ctx)
{
	FILE *fp;
	const char *host = getenv("KUBERNETES_SERVICE_HOST");
	const char *port = getenv("KUBERNETES_SERVICE_PORT");

	fp = fopen("/var/run/secrets/kubernetes.io/serviceaccount/token", "r");
	if (fp) {
		if (fgets(ctx->k8s_token, sizeof(ctx->k8s_token), fp)) {
			char *nl = strchr(ctx->k8s_token, '\n');

			if (nl)
				*nl = '\0';
		}
		fclose(fp);
	}
	if (host && port)
		snprintf(ctx->k8s_host, sizeof(ctx->k8s_host),
			 "https://%s:%s", host, port);
	{
		const char *node = getenv("NODE_NAME");

		if (node && node[0])
			snprintf(ctx->node_name, sizeof(ctx->node_name),
				 "%s", node);
	}
}

static bool parse_ipv4_text(const char *s, uint32_t *out)
{
	unsigned int a, b, c, d;
	char extra;

	if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4)
		return false;
	if (a > 255U || b > 255U || c > 255U || d > 255U)
		return false;
	*out = (a << 24) | (b << 16) | (c << 8) | d;
	return true;
}

static const char *json_find_key(const char *json, const char *key)
{
	char pat[80];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(json, pat);
	return p;
}

static bool json_string_after(const char *p, char *out, size_t cap)
{
	const char *colon;
	const char *q;
	size_t n = 0;

	if (!p)
		return false;
	colon = strchr(p, ':');
	if (!colon)
		return false;
	q = colon + 1;
	while (*q == ' ' || *q == '\t')
		q++;
	if (*q != '"')
		return false;
	q++;
	while (*q && *q != '"' && n + 1 < cap) {
		out[n++] = *q++;
	}
	out[n] = '\0';
	return n > 0;
}

static void parse_pod_ips(struct igmpd_ctx *ctx, const char *json)
{
	const char *p = json;

	ctx->pod_count = 0;
	while (p && ctx->pod_count < IGMPD_MAX_PODS) {
		char ip[32];
		uint32_t host;

		p = json_find_key(p, "podIP");
		if (!p)
			break;
		if (json_string_after(p, ip, sizeof(ip)) &&
		    parse_ipv4_text(ip, &host) && host != 0) {
			ctx->pod_ips[ctx->pod_count++] = host;
		}
		p += 6;
	}
}

static bool pod_ip_live(const struct igmpd_ctx *ctx, uint32_t pod_ip)
{
	size_t i;

	for (i = 0; i < ctx->pod_count; i++) {
		if (ctx->pod_ips[i] == pod_ip)
			return true;
	}
	return false;
}

static void apply_pod_inventory(struct igmpd_ctx *ctx, uint64_t now_ms)
{
	size_t i;
	uint32_t stale[IGMPD_MAX_PODS];
	size_t stale_n = 0;

	if (!ctx->k8s_pods_valid || !deletes_allowed(ctx))
		return;

	for (i = 0; i < GP_MCAST_MAX_LOCAL; i++) {
		const struct gp_mcast_local *e = &ctx->state.local[i];

		if (!e->active || e->pod_ip == 0)
			continue;
		if (pod_ip_live(ctx, e->pod_ip)) {
			(void)gp_mcast_refresh_pod(&ctx->state, e->pod_ip,
						   now_ms);
		} else if (now_ms >= e->last_seen_ms &&
			   (now_ms - e->last_seen_ms) < 5000ULL) {
			/* Pod status can lag the first IGMP join. */
			continue;
		} else if (stale_n < IGMPD_MAX_PODS) {
			size_t s;
			bool seen = false;

			for (s = 0; s < stale_n; s++) {
				if (stale[s] == e->pod_ip) {
					seen = true;
					break;
				}
			}
			if (!seen)
				stale[stale_n++] = e->pod_ip;
		}
	}
	for (i = 0; i < stale_n; i++)
		(void)gp_mcast_drop_pod(&ctx->state, stale[i]);
}

static void set_cilium_ip(struct igmpd_ctx *ctx, uint32_t host)
{
	if (host == 0)
		return;
	ctx->cilium_ip = host;
	ctx->state.self_cilium_ip = host;
	ctx->node_id = host;
	ctx->state.self_node_id = host;
}

static void parse_node_annotation(struct igmpd_ctx *ctx, const char *json)
{
	static const char *keys[] = {
		"network.cilium.io/ipv4-cilium-host",
		"io.cilium.network.ipv4-cilium-host",
	};
	size_t i;

	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		const char *p = json_find_key(json, keys[i]);
		char ip[32];
		uint32_t host;

		if (json_string_after(p, ip, sizeof(ip)) &&
		    parse_ipv4_text(ip, &host) && host != 0) {
			set_cilium_ip(ctx, host);
			return;
		}
	}
}

static void parse_cilium_internal_ip(struct igmpd_ctx *ctx, const char *json)
{
	const char *node;
	const char *window;
	char namepat[280];
	char ip[32];
	uint32_t host;

	if (ctx->node_name[0] == '\0')
		return;
	snprintf(namepat, sizeof(namepat), "\"name\":\"%s\"", ctx->node_name);
	node = strstr(json, namepat);
	if (!node) {
		snprintf(namepat, sizeof(namepat), "\"name\": \"%s\"",
			 ctx->node_name);
		node = strstr(json, namepat);
	}
	if (!node)
		return;
	window = strstr(node, "CiliumInternalIP");
	if (!window)
		return;
	{
		const char *obj = window;
		const char *ipkey;

		while (obj > node && *obj != '{')
			obj--;
		ipkey = json_find_key(obj, "ip");
		if (!ipkey || ipkey > window + 80)
			ipkey = json_find_key(window, "ip");
		if (!json_string_after(ipkey, ip, sizeof(ip)))
			return;
	}
	if (parse_ipv4_text(ip, &host) && host != 0)
		set_cilium_ip(ctx, host);
}

static void refresh_k8s(struct igmpd_ctx *ctx)
{
	char *body;
	char url[768];
	int status;

	if (ctx->k8s_host[0] == '\0' || ctx->k8s_token[0] == '\0')
		return;

	body = malloc(IGMPD_K8S_BODY);
	if (!body)
		return;

	snprintf(url, sizeof(url),
		 "%s/apis/cilium.io/v2/ciliumnodes", ctx->k8s_host);
	status = gp_http_get(url, ctx->k8s_token,
			     "/var/run/secrets/kubernetes.io/serviceaccount/ca.crt",
			     body, IGMPD_K8S_BODY, NULL);
	if (status == 200) {
		ctx->stats.k8s_ok++;
		parse_cilium_internal_ip(ctx, body);
		gp_debug("listed CiliumNodes (%zu bytes)", strlen(body));
	} else {
		ctx->stats.k8s_err++;
		gp_debug("CiliumNode list failed: status=%d", status);
	}

	if (ctx->node_name[0] != '\0') {
		snprintf(url, sizeof(url), "%s/api/v1/nodes/%s",
			 ctx->k8s_host, ctx->node_name);
		status = gp_http_get(url, ctx->k8s_token,
				     "/var/run/secrets/kubernetes.io/serviceaccount/ca.crt",
				     body, IGMPD_K8S_BODY, NULL);
		if (status == 200) {
			ctx->stats.k8s_ok++;
			parse_node_annotation(ctx, body);
		} else {
			ctx->stats.k8s_err++;
			gp_debug("Node get failed: status=%d", status);
		}
	}

	if (ctx->node_name[0] != '\0') {
		snprintf(url, sizeof(url),
			 "%s/api/v1/pods?fieldSelector=spec.nodeName%%3D%s",
			 ctx->k8s_host, ctx->node_name);
	} else {
		snprintf(url, sizeof(url), "%s/api/v1/pods", ctx->k8s_host);
	}
	status = gp_http_get(url, ctx->k8s_token,
			     "/var/run/secrets/kubernetes.io/serviceaccount/ca.crt",
			     body, IGMPD_K8S_BODY, NULL);
	if (status == 200) {
		ctx->stats.k8s_ok++;
		parse_pod_ips(ctx, body);
		ctx->k8s_pods_valid = true;
		apply_pod_inventory(ctx, gp_now_ms());
		ctx->dirty = true;
	} else {
		ctx->stats.k8s_err++;
	}

	free(body);
}

static void queue_reinject(struct igmpd_ctx *ctx, const uint8_t *frame,
			   size_t len, unsigned int ifindex)
{
	if (ctx->reinject_count >= IGMPD_MAX_REINJECT ||
	    len == 0 || len > IGMPD_FRAME_MAX)
		return;
	memcpy(ctx->reinject[ctx->reinject_count].frame, frame, len);
	ctx->reinject[ctx->reinject_count].len = len;
	ctx->reinject[ctx->reinject_count].ifindex = ifindex;
	ctx->reinject_count++;
}

static void handle_ipv4(struct igmpd_ctx *ctx, const uint8_t *frame,
			const uint8_t *ip, size_t len, size_t frame_len,
			unsigned int ifindex)
{
	size_t ihl;
	uint32_t src;
	uint32_t dst;
	uint64_t now = gp_now_ms();

	if (len < 20 || (ip[0] >> 4) != 4)
		return;
	ihl = (size_t)(ip[0] & 0x0fU) * 4U;
	if (ihl < 20 || ihl > len)
		return;
	src = rd_be32(ip + 12);
	dst = rd_be32(ip + 16);

	if (ip[9] == 2) { /* IGMP */
		uint32_t joins[IGMPD_PARSE_GROUPS];
		uint32_t leaves[IGMPD_PARSE_GROUPS];
		size_t njoins = 0;
		size_t nleaves = 0;
		size_t i;

		ctx->stats.rx_igmp++;
		if (gp_igmp_parse(ip, len, joins, &njoins, IGMPD_PARSE_GROUPS,
				  leaves, &nleaves, IGMPD_PARSE_GROUPS) < 0)
			return;
		for (i = 0; i < njoins; i++) {
			bool known = gp_mcast_group_known(&ctx->state,
							  joins[i]);

			if (gp_mcast_note_join(&ctx->state, joins[i], src,
					       ifindex, now))
				ctx->stats.joins++;
			if (!known)
				queue_reinject(ctx, frame, frame_len, ifindex);
			ctx->dirty = true;
			refresh_k8s(ctx);
		}
		for (i = 0; i < nleaves; i++) {
			if (gp_mcast_note_leave(&ctx->state, leaves[i], src))
				ctx->stats.leaves++;
			ctx->dirty = true;
		}
		return;
	}

	if (ip[9] == 17 && gp_igmp_is_non_linklocal_mcast(dst)) {
		uint16_t dport;

		if (ihl + 4 > len)
			return;
		dport = rd_be16(ip + ihl + 2);
		ctx->stats.rx_mcast++;
		if (gp_mcast_note_send(&ctx->state, dst, dport, now)) {
			ctx->stats.groups_created++;
			ctx->dirty = true;
		}
	}
}

static void handle_packets(struct igmpd_ctx *ctx)
{
	uint8_t frame[IGMPD_FRAME_MAX];
	unsigned int budget;

	for (budget = 0; budget < 128; budget++) {
		struct sockaddr_ll sll;
		socklen_t slen = sizeof(sll);
		ssize_t n;
		uint16_t ethertype;
		size_t off = ETH_HLEN;

		n = recvfrom(ctx->pkt_fd, frame, sizeof(frame), 0,
			     (struct sockaddr *)&sll, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}
		if (n < (ssize_t)ETH_HLEN)
			continue;
		ethertype = rd_be16(frame + 12);
		if (ethertype == ETH_P_8021Q && n >= 18) {
			ethertype = rd_be16(frame + 16);
			off = 18;
		}
		if (ethertype != ETH_P_IP)
			continue;
		handle_ipv4(ctx, frame, frame + off, (size_t)n - off,
			    (size_t)n, sll.sll_ifindex);
	}
}

static void resolve_bridge(struct igmpd_ctx *ctx)
{
	struct in_addr ip;

	if (ctx->cfg.bridge_host[0] == '\0')
		return;
	if (gp_resolve_ipv4(ctx->cfg.bridge_host, &ip) < 0)
		return;
	memset(&ctx->bridge_addr, 0, sizeof(ctx->bridge_addr));
	ctx->bridge_addr.sin_family = AF_INET;
	ctx->bridge_addr.sin_addr = ip;
	ctx->bridge_addr.sin_port = htons(ctx->cfg.gossip_port);
	ctx->bridge_resolved = true;
}

static void publish_membership(struct igmpd_ctx *ctx)
{
	struct gp_pub_msg msg;
	uint8_t buf[GP_PUB_HDR_LEN +
		    GP_PUB_MAX_GROUPS * GP_PUB_GROUP_ENTRY_LEN];
	size_t len;

	memset(&msg, 0, sizeof(msg));
	msg.node_id = ctx->node_id;
	msg.cilium_ip = ctx->cilium_ip;
	msg.seq = ++ctx->pub_seq;
	msg.group_count = (uint16_t)gp_mcast_export_pub(&ctx->state,
							msg.groups,
							GP_PUB_MAX_GROUPS);

	len = gp_encode_pub(buf, sizeof(buf), &msg);
	if (len == 0)
		return;

	if (!ctx->bridge_resolved)
		resolve_bridge(ctx);
	if (ctx->bridge_resolved) {
		(void)sendto(ctx->gossip_fd, buf, len, 0,
			     (struct sockaddr *)&ctx->bridge_addr,
			     sizeof(ctx->bridge_addr));
	}

	if (ctx->cfg.peer_service[0] != '\0') {
		struct addrinfo hints;
		struct addrinfo *res = NULL;
		struct addrinfo *it;
		char port[16];

		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_DGRAM;
		snprintf(port, sizeof(port), "%u", ctx->cfg.gossip_port);
		if (getaddrinfo(ctx->cfg.peer_service, port, &hints, &res) == 0) {
			for (it = res; it != NULL; it = it->ai_next) {
				(void)sendto(ctx->gossip_fd, buf, len, 0,
					     it->ai_addr, it->ai_addrlen);
			}
			freeaddrinfo(res);
		}
	}

	ctx->stats.publishes++;
}

static void handle_gossip(struct igmpd_ctx *ctx)
{
	uint8_t buf[GP_PUB_HDR_LEN +
		    GP_PUB_MAX_GROUPS * GP_PUB_GROUP_ENTRY_LEN];
	unsigned int budget;

	for (budget = 0; budget < 64; budget++) {
		struct gp_pub_msg msg;
		struct sockaddr_in src;
		socklen_t slen = sizeof(src);
		ssize_t n;

		n = recvfrom(ctx->gossip_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}
		if (gp_decode_pub(buf, (size_t)n, &msg) < 0)
			continue;
		(void)gp_mcast_note_peer(&ctx->state, &msg, gp_now_ms());
		ctx->dirty = true;

		/* Reply once so a peer learns us before DNS is complete.
		 * Replies are marked so they do not start a gossip loop.
		 */
		if ((msg.flags & GP_PUB_HDR_FLAG_REPLY) == 0) {
			struct gp_pub_msg reply;
			uint8_t out[sizeof(buf)];
			size_t len;

			memset(&reply, 0, sizeof(reply));
			reply.node_id = ctx->node_id;
			reply.cilium_ip = ctx->cilium_ip;
			reply.seq = ctx->pub_seq;
			reply.flags = GP_PUB_HDR_FLAG_REPLY;
			reply.group_count = (uint16_t)gp_mcast_export_pub(
				&ctx->state, reply.groups, GP_PUB_MAX_GROUPS);
			len = gp_encode_pub(out, sizeof(out), &reply);
			if (len > 0)
				(void)sendto(ctx->gossip_fd, out, len, 0,
					     (struct sockaddr *)&src, slen);
		}
	}
}

static void reinject_joins(struct igmpd_ctx *ctx)
{
	size_t i;

	for (i = 0; i < ctx->reinject_count; i++) {
		struct sockaddr_ll sll;

		memset(&sll, 0, sizeof(sll));
		sll.sll_family = AF_PACKET;
		sll.sll_ifindex = (int)ctx->reinject[i].ifindex;
		sll.sll_halen = ETH_ALEN;
		if (ctx->reinject[i].len >= ETH_HLEN)
			memcpy(sll.sll_addr, ctx->reinject[i].frame, ETH_ALEN);
		(void)sendto(ctx->pkt_fd, ctx->reinject[i].frame,
			     ctx->reinject[i].len, 0,
			     (struct sockaddr *)&sll, sizeof(sll));
	}
	ctx->reinject_count = 0;
}

static bool deletes_allowed(const struct igmpd_ctx *ctx)
{
	return gp_now_ms() - ctx->start_ms >= ctx->cfg.startup_grace_ms;
}

static void reconcile(struct igmpd_ctx *ctx)
{
	struct gp_mcast_plan plan;

	gp_mcast_build_plan(&ctx->state, &plan);
	(void)gp_cilium_apply_plan(&ctx->maps, &plan, deletes_allowed(ctx));
	if (deletes_allowed(ctx))
		gp_mcast_clear_drops(&ctx->state);
	reinject_joins(ctx);
	ctx->dirty = false;
}

static int iface_mac(const char *ifname, uint8_t mac[ETH_ALEN])
{
	struct ifreq ifr;
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	memcpy(mac, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
	return 0;
}

static void send_query_on(struct igmpd_ctx *ctx, const char *ifname)
{
	uint8_t frame[ETH_HLEN + GP_IGMP_QUERY_PKT_LEN];
	uint8_t mac[ETH_ALEN];
	struct sockaddr_ll sll;
	unsigned int ifindex;
	struct in_addr ip;
	size_t qlen;

	ifindex = if_nametoindex(ifname);
	if (ifindex == 0 || iface_mac(ifname, mac) < 0)
		return;
	ip.s_addr = htonl(ctx->cilium_ip);
	if (ip.s_addr == 0)
		return;

	memset(frame, 0, sizeof(frame));
	frame[0] = 0x01;
	frame[1] = 0x00;
	frame[2] = 0x5e;
	frame[3] = 0x00;
	frame[4] = 0x00;
	frame[5] = 0x01;
	memcpy(frame + 6, mac, ETH_ALEN);
	frame[12] = 0x08;
	frame[13] = 0x00;
	qlen = gp_igmp_build_query(frame + ETH_HLEN, GP_IGMP_QUERY_PKT_LEN,
				   ntohl(ip.s_addr), 100);
	if (qlen == 0)
		return;

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_ifindex = (int)ifindex;
	sll.sll_halen = ETH_ALEN;
	memcpy(sll.sll_addr, frame, ETH_ALEN);
	(void)sendto(ctx->pkt_fd, frame, ETH_HLEN + qlen, 0,
		     (struct sockaddr *)&sll, sizeof(sll));
}

static void send_queries(struct igmpd_ctx *ctx)
{
	DIR *dir;
	struct dirent *de;

	if (!ctx->cfg.active_querier)
		return;
	send_query_on(ctx, ctx->cfg.cilium_host_iface);
	dir = opendir("/sys/class/net");
	if (!dir)
		return;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "lxc", 3) == 0)
			send_query_on(ctx, de->d_name);
	}
	closedir(dir);
	ctx->last_query_ms = gp_now_ms();
}

static int open_http_socket(uint16_t port)
{
	int fd;
	int on = 1;
	struct sockaddr_in addr;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(fd, 16) < 0) {
		int saved = errno;

		close(fd);
		return -saved;
	}
	return fd;
}

static void handle_http(struct igmpd_ctx *ctx)
{
	for (;;) {
		int cfd;
		char req[512];
		char resp[192];
		ssize_t n;
		bool ready;
		const char *body;
		int status;

		cfd = accept4(ctx->http_fd, NULL, NULL,
			      SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}
		n = recv(cfd, req, sizeof(req) - 1, 0);
		if (n < 0)
			n = 0;
		req[n] = '\0';
		ready = !ctx->maps.dry_run && ctx->maps.outer_fd >= 0;
		if (strstr(req, "GET /readyz") != NULL) {
			status = ready ? 200 : 503;
			body = ready ? "ok" : "maps-unavailable";
		} else {
			status = 200;
			body = "ok";
		}
		snprintf(resp, sizeof(resp),
			 "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\n"
			 "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
			 status, status == 200 ? "OK" : "Service Unavailable",
			 strlen(body), body);
		(void)send(cfd, resp, strlen(resp), 0);
		close(cfd);
	}
}

static void handle_health(struct igmpd_ctx *ctx)
{
	char buf[64];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		slen = sizeof(src);
		n = recvfrom(ctx->health_fd, buf, sizeof(buf) - 1, 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			break;
		}
		buf[n] = '\0';
		if (n >= 4 && memcmp(buf, "PING", 4) == 0) {
			(void)sendto(ctx->health_fd, "PONG", 4, 0,
				     (struct sockaddr *)&src, slen);
		}
	}
}

static int open_packet_socket(void)
{
	int fd;
	int rcvbuf = 4 * 1024 * 1024;

	fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
		    htons(ETH_P_ALL));
	if (fd < 0) {
		gp_err("AF_PACKET socket failed: %s", strerror(errno));
		return -errno;
	}
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	return fd;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s -c <config_file> [-t] [-h]\n"
		"  -c <path>  configuration file\n"
		"  -t         validate configuration and exit\n",
		prog);
}

int main(int argc, char **argv)
{
	struct igmpd_ctx *ctx;
	const char *cfg_path = NULL;
	bool check_only = false;
	int i;
	int ret = 0;
	bool running = true;
	struct epoll_event events[IGMPD_MAX_EVENTS];
	uint32_t ticks_k8s = 0;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
			cfg_path = argv[++i];
		} else if (strcmp(argv[i], "-t") == 0) {
			check_only = true;
		} else if (strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return EXIT_SUCCESS;
		} else {
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}
	if (!cfg_path) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return EXIT_FAILURE;
	ctx->pkt_fd = -1;
	ctx->gossip_fd = -1;
	ctx->health_fd = -1;
	ctx->http_fd = -1;
	ctx->timer_fd = -1;
	ctx->sig_fd = -1;
	ctx->epfd = -1;
	ctx->maps.outer_fd = -1;

	if (load_cfg(cfg_path, &ctx->cfg) < 0) {
		free(ctx);
		return EXIT_FAILURE;
	}
	gp_log_set_level(ctx->cfg.log_level);
	if (check_only) {
		gp_info("gp-igmp config valid: static_groups=%zu",
			ctx->cfg.static_count);
		free(ctx);
		return EXIT_SUCCESS;
	}

	{
		struct in_addr ip;
		unsigned int ifindex = 0;

		if (gp_iface_info(ctx->cfg.cilium_host_iface, &ip,
				  &ifindex) == 0)
			ctx->cilium_ip = ntohl(ip.s_addr);
	}
	ctx->node_id = ctx->cilium_ip ? ctx->cilium_ip : gp_auto_gateway_id(NULL);
	gp_mcast_state_init(&ctx->state, ctx->node_id, ctx->cilium_ip);
	for (i = 0; i < (int)ctx->cfg.static_count; i++)
		(void)gp_mcast_add_static(&ctx->state, ctx->cfg.static_ips[i],
					  ctx->cfg.static_ports[i]);

	if (gp_cilium_maps_open(&ctx->maps, ctx->cfg.pin_dir,
				ctx->cfg.vxlan_iface) < 0) {
		ret = EXIT_FAILURE;
		goto out;
	}

	ctx->pkt_fd = open_packet_socket();
	if (ctx->pkt_fd < 0) {
		ret = EXIT_FAILURE;
		goto out;
	}
	{
		struct in_addr any = { .s_addr = htonl(INADDR_ANY) };

		ctx->gossip_fd = gp_udp_open_bind(any, ctx->cfg.gossip_port,
						  true, NULL);
		ctx->health_fd = gp_udp_open_bind(any, ctx->cfg.health_port,
						  true, NULL);
	}
	if (ctx->gossip_fd < 0 || ctx->health_fd < 0) {
		ret = EXIT_FAILURE;
		goto out;
	}

	ctx->http_fd = open_http_socket(ctx->cfg.http_port);
	ctx->timer_fd = gp_timerfd_create_ms(ctx->cfg.publish_ms);
	ctx->sig_fd = gp_signalfd_create();
	ctx->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx->http_fd < 0 || ctx->timer_fd < 0 || ctx->sig_fd < 0 ||
	    ctx->epfd < 0) {
		ret = EXIT_FAILURE;
		goto out;
	}
	if (add_epoll(ctx->epfd, ctx->pkt_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->gossip_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->health_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->http_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->timer_fd) < 0 ||
	    add_epoll(ctx->epfd, ctx->sig_fd) < 0) {
		ret = EXIT_FAILURE;
		goto out;
	}

	ctx->start_ms = gp_now_ms();
	load_k8s_token(ctx);
	refresh_k8s(ctx);
	resolve_bridge(ctx);
	reconcile(ctx);
	send_queries(ctx);

	gp_info("gp-igmp started: node=%u cilium_ip=%08x static=%zu dry_run=%d",
		ctx->node_id, ctx->cilium_ip, ctx->cfg.static_count,
		ctx->maps.dry_run ? 1 : 0);

	while (running) {
		int nfds = epoll_wait(ctx->epfd, events, IGMPD_MAX_EVENTS, -1);
		int e;

		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			ret = EXIT_FAILURE;
			break;
		}
		for (e = 0; e < nfds; e++) {
			int fd = events[e].data.fd;

			if (fd == ctx->pkt_fd) {
				handle_packets(ctx);
			} else if (fd == ctx->gossip_fd) {
				handle_gossip(ctx);
			} else if (fd == ctx->health_fd) {
				handle_health(ctx);
			} else if (fd == ctx->http_fd) {
				handle_http(ctx);
			} else if (fd == ctx->timer_fd) {
				uint64_t t;

				if (read(ctx->timer_fd, &t, sizeof(t)) > 0) {
					(void)gp_mcast_expire(&ctx->state,
							      gp_now_ms(),
							      ctx->cfg.expire_ms);
					ticks_k8s++;
					if ((ticks_k8s % 2U) == 0)
						refresh_k8s(ctx);
					if (ctx->cfg.active_querier &&
					    gp_now_ms() - ctx->last_query_ms >=
						    ctx->cfg.query_interval_ms)
						send_queries(ctx);
					reconcile(ctx);
					publish_membership(ctx);
				}
			} else if (fd == ctx->sig_fd) {
				struct signalfd_siginfo si;

				while (read(ctx->sig_fd, &si, sizeof(si)) ==
				       (ssize_t)sizeof(si)) {
					if (si.ssi_signo == SIGUSR1) {
						gp_info("gp-igmp stats: igmp=%llu mcast=%llu joins=%llu leaves=%llu pubs=%llu k8s_ok=%llu k8s_err=%llu",
							(unsigned long long)ctx->stats.rx_igmp,
							(unsigned long long)ctx->stats.rx_mcast,
							(unsigned long long)ctx->stats.joins,
							(unsigned long long)ctx->stats.leaves,
							(unsigned long long)ctx->stats.publishes,
							(unsigned long long)ctx->stats.k8s_ok,
							(unsigned long long)ctx->stats.k8s_err);
					} else if (si.ssi_signo != SIGUSR2) {
						running = false;
					}
				}
			}
			if (ctx->dirty)
				reconcile(ctx);
		}
	}

out:
	gp_cilium_maps_close(&ctx->maps);
	if (ctx->epfd >= 0)
		close(ctx->epfd);
	if (ctx->sig_fd >= 0)
		close(ctx->sig_fd);
	if (ctx->timer_fd >= 0)
		close(ctx->timer_fd);
	if (ctx->health_fd >= 0)
		close(ctx->health_fd);
	if (ctx->http_fd >= 0)
		close(ctx->http_fd);
	if (ctx->gossip_fd >= 0)
		close(ctx->gossip_fd);
	if (ctx->pkt_fd >= 0)
		close(ctx->pkt_fd);
	free(ctx);
	return ret;
}
