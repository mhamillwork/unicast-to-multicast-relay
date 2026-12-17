/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gp_config.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define REF_BATCH		32
#define REF_BUF_SIZE		(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)
#define REF_MAX_EVENTS		16

struct ref_gateway {
	bool			active;
	uint32_t		gw_id;
	struct sockaddr_in	data_dst;
	uint64_t		last_seen_ms;
	uint16_t		groups[GP_MAX_GROUPS];
	size_t			group_count;
};

struct ref_stats {
	uint64_t rx_data_pkts;
	uint64_t tx_data_pkts;
	uint64_t rx_hb_pkts;
	uint64_t drop_bad_cluster;
	uint64_t drop_bad_frame;
	uint64_t drop_oversize;
	uint64_t drop_send_err;
};

struct reflector_ctx {
	const struct gp_config	*cfg;
	int			data_fd;
	int			ctrl_fd;
	int			timer_fd;
	int			sig_fd;
	struct ref_gateway	gws[GP_MAX_GATEWAYS];
	struct ref_stats	stats;
	uint8_t			rx_bufs[REF_BATCH][REF_BUF_SIZE];
	struct iovec		rx_iov[REF_BATCH];
	struct mmsghdr		rx_msgs[REF_BATCH];
	struct sockaddr_in	rx_addrs[REF_BATCH];
	struct mmsghdr		tx_msgs[GP_MAX_GATEWAYS];
	struct iovec		tx_iov[GP_MAX_GATEWAYS];
};

static bool gw_has_group(const struct ref_gateway *gw, uint16_t group_port)
{
	size_t i;

	for (i = 0; i < gw->group_count; i++) {
		if (gw->groups[i] == group_port)
			return true;
	}
	return false;
}

static struct ref_gateway *find_or_alloc_gw(struct reflector_ctx *ctx,
					    uint32_t gw_id)
{
	struct ref_gateway *free_slot = NULL;
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		if (ctx->gws[i].active) {
			if (ctx->gws[i].gw_id == gw_id)
				return &ctx->gws[i];
		} else if (!free_slot) {
			free_slot = &ctx->gws[i];
		}
	}
	return free_slot;
}

static void log_stats(const struct reflector_ctx *ctx)
{
	size_t active_gws = 0;
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		if (ctx->gws[i].active)
			active_gws++;
	}

	gp_info("reflector stats: cluster=%u active_gws=%zu rx_data=%llu "
		"tx_data=%llu rx_hb=%llu drop_cluster=%llu drop_frame=%llu "
		"drop_oversize=%llu drop_tx=%llu",
		ctx->cfg->cluster_id, active_gws,
		(unsigned long long)ctx->stats.rx_data_pkts,
		(unsigned long long)ctx->stats.tx_data_pkts,
		(unsigned long long)ctx->stats.rx_hb_pkts,
		(unsigned long long)ctx->stats.drop_bad_cluster,
		(unsigned long long)ctx->stats.drop_bad_frame,
		(unsigned long long)ctx->stats.drop_oversize,
		(unsigned long long)ctx->stats.drop_send_err);
}

static void handle_ctrl(struct reflector_ctx *ctx)
{
	uint8_t buf[GP_CTRL_HDR_LEN + GP_MAX_GROUPS * 2U];
	uint8_t ack_buf[GP_CTRL_HDR_LEN];
	struct sockaddr_in src;
	socklen_t slen;
	ssize_t n;

	for (;;) {
		struct gp_ctrl_msg msg;
		struct gp_ctrl_msg ack;
		struct ref_gateway *gw;
		size_t ack_len;
		char ip_str[INET_ADDRSTRLEN];

		slen = sizeof(src);
		n = recvfrom(ctx->ctrl_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("ctrl recvfrom failed: %s", strerror(errno));
			break;
		}

		if (gp_decode_ctrl(buf, (size_t)n, &msg) < 0 ||
		    msg.type != GP_CTRL_HB || msg.gw_id == 0 ||
		    msg.data_port == 0) {
			ctx->stats.drop_bad_frame++;
			continue;
		}

		if (msg.cluster_id != ctx->cfg->cluster_id) {
			ctx->stats.drop_bad_cluster++;
			inet_ntop(AF_INET, &src.sin_addr, ip_str,
				  sizeof(ip_str));
			gp_warn("rejecting heartbeat from %s gw=%u: "
				"cluster_id=%u != %u",
				ip_str, msg.gw_id, msg.cluster_id,
				ctx->cfg->cluster_id);
			continue;
		}

		ctx->stats.rx_hb_pkts++;

		gw = find_or_alloc_gw(ctx, msg.gw_id);
		if (!gw) {
			gp_warn("gateway table full (%u); dropping gw=%u",
				GP_MAX_GATEWAYS, msg.gw_id);
			continue;
		}

		if (!gw->active) {
			inet_ntop(AF_INET, &src.sin_addr, ip_str,
				  sizeof(ip_str));
			gp_info("gateway joined: gw=%u endpoint=%s:%u groups=%u",
				msg.gw_id, ip_str, msg.data_port,
				msg.group_count);
		} else {
			gp_debug("hb refresh: gw=%u seq=%u groups=%u",
				 msg.gw_id, msg.seq, msg.group_count);
		}

		gw->active = true;
		gw->gw_id = msg.gw_id;
		memset(&gw->data_dst, 0, sizeof(gw->data_dst));
		gw->data_dst.sin_family = AF_INET;
		gw->data_dst.sin_addr = src.sin_addr;
		gw->data_dst.sin_port = htons(msg.data_port);
		gw->last_seen_ms = gp_now_ms();
		gw->group_count = msg.group_count;
		if (msg.group_count > 0)
			memcpy(gw->groups, msg.groups,
			       msg.group_count * sizeof(uint16_t));

		memset(&ack, 0, sizeof(ack));
		ack.cluster_id = ctx->cfg->cluster_id;
		ack.gw_id = msg.gw_id;
		ack.seq = msg.seq;
		ack.type = GP_CTRL_HB_ACK;

		ack_len = gp_encode_ctrl(ack_buf, sizeof(ack_buf), &ack);
		if (ack_len > 0) {
			if (sendto(ctx->ctrl_fd, ack_buf, ack_len, 0,
				   (struct sockaddr *)&src, sizeof(src)) < 0)
				ctx->stats.drop_send_err++;
		}
	}
}

static void fanout_packet(struct reflector_ctx *ctx,
			  uint8_t *pkt, size_t pkt_len,
			  const struct gp_data_hdr *hdr)
{
	unsigned int tx_cnt = 0;
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		struct ref_gateway *gw = &ctx->gws[i];

		if (!gw->active)
			continue;
		if (gw->gw_id == hdr->sender_id)
			continue;
		if (!gw_has_group(gw, hdr->group_port))
			continue;

		ctx->tx_iov[tx_cnt].iov_base = pkt;
		ctx->tx_iov[tx_cnt].iov_len = pkt_len;
		memset(&ctx->tx_msgs[tx_cnt], 0, sizeof(ctx->tx_msgs[tx_cnt]));
		ctx->tx_msgs[tx_cnt].msg_hdr.msg_name = &gw->data_dst;
		ctx->tx_msgs[tx_cnt].msg_hdr.msg_namelen = sizeof(gw->data_dst);
		ctx->tx_msgs[tx_cnt].msg_hdr.msg_iov = &ctx->tx_iov[tx_cnt];
		ctx->tx_msgs[tx_cnt].msg_hdr.msg_iovlen = 1;
		tx_cnt++;
	}

	if (tx_cnt == 0) {
		gp_trace("fanout: sender=%u group=%u len=%u targets=0",
			 hdr->sender_id, hdr->group_port, hdr->payload_len);
		return;
	}

	gp_trace("fanout: sender=%u group=%u len=%u targets=%u",
		 hdr->sender_id, hdr->group_port, hdr->payload_len, tx_cnt);

	{
		unsigned int sent_total = 0;

		while (sent_total < tx_cnt) {
			int sent = sendmmsg(ctx->data_fd,
					    &ctx->tx_msgs[sent_total],
					    tx_cnt - sent_total, 0);
			if (sent < 0) {
				if (errno == EINTR)
					continue;
				ctx->stats.drop_send_err +=
					(tx_cnt - sent_total);
				break;
			}
			ctx->stats.tx_data_pkts += (uint64_t)sent;
			sent_total += (unsigned int)sent;
		}
	}
}

static void handle_data(struct reflector_ctx *ctx)
{
	for (;;) {
		int n;
		int i;

		for (i = 0; i < REF_BATCH; i++) {
			ctx->rx_iov[i].iov_base = ctx->rx_bufs[i];
			ctx->rx_iov[i].iov_len = sizeof(ctx->rx_bufs[i]);
			memset(&ctx->rx_msgs[i], 0, sizeof(ctx->rx_msgs[i]));
			ctx->rx_msgs[i].msg_hdr.msg_name = &ctx->rx_addrs[i];
			ctx->rx_msgs[i].msg_hdr.msg_namelen =
				sizeof(ctx->rx_addrs[i]);
			ctx->rx_msgs[i].msg_hdr.msg_iov = &ctx->rx_iov[i];
			ctx->rx_msgs[i].msg_hdr.msg_iovlen = 1;
		}

		n = recvmmsg(ctx->data_fd, ctx->rx_msgs, REF_BATCH,
			     MSG_DONTWAIT, NULL);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			gp_warn("data recvmmsg failed: %s", strerror(errno));
			break;
		}
		if (n == 0)
			break;

		for (i = 0; i < n; i++) {
			struct gp_data_hdr hdr;
			size_t len = ctx->rx_msgs[i].msg_len;

			if (gp_decode_data(ctx->rx_bufs[i], len,
					   &hdr, NULL) < 0) {
				ctx->stats.drop_bad_frame++;
				continue;
			}
			if (hdr.cluster_id != ctx->cfg->cluster_id) {
				ctx->stats.drop_bad_cluster++;
				continue;
			}
			if (hdr.payload_len > ctx->cfg->max_payload) {
				ctx->stats.drop_oversize++;
				continue;
			}

			ctx->stats.rx_data_pkts++;
			fanout_packet(ctx, ctx->rx_bufs[i], len, &hdr);
		}
	}
}

static void expire_gateways(struct reflector_ctx *ctx)
{
	uint64_t now = gp_now_ms();
	uint64_t timeout_ms = (uint64_t)ctx->cfg->hb_interval_ms *
			      (uint64_t)ctx->cfg->hb_miss_limit;
	size_t i;

	for (i = 0; i < GP_MAX_GATEWAYS; i++) {
		struct ref_gateway *gw = &ctx->gws[i];

		if (!gw->active)
			continue;
		if (now - gw->last_seen_ms > timeout_ms) {
			char ip_str[INET_ADDRSTRLEN];

			inet_ntop(AF_INET, &gw->data_dst.sin_addr,
				  ip_str, sizeof(ip_str));
			gp_info("gateway expired: gw=%u endpoint=%s:%u",
				gw->gw_id, ip_str,
				ntohs(gw->data_dst.sin_port));
			gw->active = false;
			gw->group_count = 0;
		}
	}
}

static int add_epoll(int epfd, int fd)
{
	struct epoll_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = fd;
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

int gp_run_reflector(const struct gp_config *cfg)
{
	static struct reflector_ctx ctx;
	struct epoll_event events[REF_MAX_EVENTS];
	char ip_str[INET_ADDRSTRLEN];
	int epfd = -1;
	int ret = 0;
	bool running = true;

	memset(&ctx, 0, sizeof(ctx));
	ctx.cfg = cfg;
	ctx.data_fd = -1;
	ctx.ctrl_fd = -1;
	ctx.timer_fd = -1;
	ctx.sig_fd = -1;

	ctx.data_fd = gp_udp_open_bind(cfg->bind_addr, cfg->data_port,
				       true, NULL);
	if (ctx.data_fd < 0)
		return ctx.data_fd;

	ctx.ctrl_fd = gp_udp_open_bind(cfg->bind_addr, cfg->ctrl_port,
				       true, NULL);
	if (ctx.ctrl_fd < 0) {
		ret = ctx.ctrl_fd;
		goto out;
	}

	ctx.timer_fd = gp_timerfd_create_ms(cfg->hb_interval_ms / 2U > 0 ?
					    cfg->hb_interval_ms / 2U : 50U);
	if (ctx.timer_fd < 0) {
		ret = ctx.timer_fd;
		goto out;
	}

	ctx.sig_fd = gp_signalfd_create();
	if (ctx.sig_fd < 0) {
		ret = ctx.sig_fd;
		goto out;
	}

	epfd = epoll_create1(EPOLL_CLOEXEC);
	if (epfd < 0) {
		ret = -errno;
		gp_err("epoll_create1 failed: %s", strerror(errno));
		goto out;
	}

	if (add_epoll(epfd, ctx.data_fd) < 0 ||
	    add_epoll(epfd, ctx.ctrl_fd) < 0 ||
	    add_epoll(epfd, ctx.timer_fd) < 0 ||
	    add_epoll(epfd, ctx.sig_fd) < 0) {
		ret = -errno;
		gp_err("epoll_ctl failed: %s", strerror(errno));
		goto out;
	}

	inet_ntop(AF_INET, &cfg->bind_addr, ip_str, sizeof(ip_str));
	gp_info("reflector started: cluster=%u bind=%s data_port=%u "
		"ctrl_port=%u max_payload=%u timeout=%ums log_level=%s",
		cfg->cluster_id, ip_str, cfg->data_port, cfg->ctrl_port,
		cfg->max_payload, cfg->hb_interval_ms * cfg->hb_miss_limit,
		gp_log_level_name(gp_log_get_level()));

	while (running) {
		int nfds;
		int i;

		nfds = epoll_wait(epfd, events, REF_MAX_EVENTS, -1);
		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			gp_err("epoll_wait failed: %s", strerror(errno));
			break;
		}

		for (i = 0; i < nfds; i++) {
			int fd = events[i].data.fd;

			if (fd == ctx.data_fd) {
				handle_data(&ctx);
			} else if (fd == ctx.ctrl_fd) {
				handle_ctrl(&ctx);
			} else if (fd == ctx.timer_fd) {
				uint64_t exp;

				while (read(ctx.timer_fd, &exp, sizeof(exp)) > 0)
					;
				expire_gateways(&ctx);
			} else if (fd == ctx.sig_fd) {
				struct signalfd_siginfo si;

				while (read(ctx.sig_fd, &si, sizeof(si)) ==
				       (ssize_t)sizeof(si)) {
					if (si.ssi_signo == SIGUSR1) {
						log_stats(&ctx);
					} else if (si.ssi_signo == SIGUSR2) {
						enum gp_log_level lvl;

						lvl = gp_log_cycle_level();
						gp_log_msg(lvl,
							   "log level changed to %s",
							   gp_log_level_name(lvl));
					} else {
						gp_info("signal %u received, stopping",
							si.ssi_signo);
						running = false;
					}
				}
			}
		}
	}

	log_stats(&ctx);

out:
	if (epfd >= 0)
		close(epfd);
	if (ctx.sig_fd >= 0)
		close(ctx.sig_fd);
	if (ctx.timer_fd >= 0)
		close(ctx.timer_fd);
	if (ctx.ctrl_fd >= 0)
		close(ctx.ctrl_fd);
	if (ctx.data_fd >= 0)
		close(ctx.data_fd);
	return ret;
}
