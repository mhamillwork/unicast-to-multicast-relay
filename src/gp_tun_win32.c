/* SPDX-License-Identifier: MIT */
#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_config.h"
#include "gp_igmp.h"
#include "gp_log.h"
#include "gp_net.h"
#include "gp_proto.h"

#define TUN_MAX_DRAIN		256
#define TUN_RING_CAPACITY	0x400000U	/* 4 MiB Wintun ring */
#define TUN_PKT_BUF_SIZE	(GP_DATA_HDR_LEN + GP_HARD_MAX_PAYLOAD)

/*
 * Dynamic Wintun 0.14 ABI (zero compile-time WDK dependency; ship signed
 * wintun.dll next to group-plane.exe).
 */
typedef struct _WINTUN_ADAPTER *WINTUN_ADAPTER_HANDLE;
typedef struct _WINTUN_SESSION *WINTUN_SESSION_HANDLE;

typedef WINTUN_ADAPTER_HANDLE (WINAPI *fn_wintun_create_adapter)(
	LPCWSTR name, LPCWSTR tunnel_type, const GUID *requested_guid);
typedef WINTUN_ADAPTER_HANDLE (WINAPI *fn_wintun_open_adapter)(LPCWSTR name);
typedef void (WINAPI *fn_wintun_close_adapter)(WINTUN_ADAPTER_HANDLE adapter);
typedef void (WINAPI *fn_wintun_get_luid)(WINTUN_ADAPTER_HANDLE adapter,
					  NET_LUID *luid);
typedef WINTUN_SESSION_HANDLE (WINAPI *fn_wintun_start_session)(
	WINTUN_ADAPTER_HANDLE adapter, DWORD capacity);
typedef void (WINAPI *fn_wintun_end_session)(WINTUN_SESSION_HANDLE session);
typedef HANDLE (WINAPI *fn_wintun_get_read_wait_event)(
	WINTUN_SESSION_HANDLE session);
typedef BYTE *(WINAPI *fn_wintun_receive_packet)(
	WINTUN_SESSION_HANDLE session, DWORD *packet_size);
typedef void (WINAPI *fn_wintun_release_receive_packet)(
	WINTUN_SESSION_HANDLE session, const BYTE *packet);
typedef BYTE *(WINAPI *fn_wintun_allocate_send_packet)(
	WINTUN_SESSION_HANDLE session, DWORD packet_size);
typedef void (WINAPI *fn_wintun_send_packet)(
	WINTUN_SESSION_HANDLE session, const BYTE *packet);

struct wintun_api {
	HMODULE				dll;
	fn_wintun_create_adapter	create_adapter;
	fn_wintun_open_adapter		open_adapter;
	fn_wintun_close_adapter		close_adapter;
	fn_wintun_get_luid		get_luid;
	fn_wintun_start_session		start_session;
	fn_wintun_end_session		end_session;
	fn_wintun_get_read_wait_event	get_read_wait_event;
	fn_wintun_receive_packet	receive_packet;
	fn_wintun_release_receive_packet release_receive_packet;
	fn_wintun_allocate_send_packet	allocate_send_packet;
	fn_wintun_send_packet		send_packet;
};

struct mcast_prefix {
	uint32_t net_host;
	uint8_t  prefix_len;
};

/* Exact minimal CIDR decomposition of 224.0.1.0 - 239.255.255.255 */
static const struct mcast_prefix non_linklocal_mcast_prefixes[] = {
	{ 0xe0000100U, 24 }, /* 224.0.1.0/24 */
	{ 0xe0000200U, 23 }, /* 224.0.2.0/23 */
	{ 0xe0000400U, 22 }, /* 224.0.4.0/22 */
	{ 0xe0000800U, 21 }, /* 224.0.8.0/21 */
	{ 0xe0001000U, 20 }, /* 224.0.16.0/20 */
	{ 0xe0002000U, 19 }, /* 224.0.32.0/19 */
	{ 0xe0004000U, 18 }, /* 224.0.64.0/18 */
	{ 0xe0008000U, 17 }, /* 224.0.128.0/17 */
	{ 0xe0010000U, 16 }, /* 224.1.0.0/16 */
	{ 0xe0020000U, 15 }, /* 224.2.0.0/15 */
	{ 0xe0040000U, 14 }, /* 224.4.0.0/14 */
	{ 0xe0080000U, 13 }, /* 224.8.0.0/13 */
	{ 0xe0100000U, 12 }, /* 224.16.0.0/12 */
	{ 0xe0200000U, 11 }, /* 224.32.0.0/11 */
	{ 0xe0400000U, 10 }, /* 224.64.0.0/10 */
	{ 0xe0800000U,  9 }, /* 224.128.0.0/9 */
	{ 0xe1000000U,  8 }, /* 225.0.0.0/8 */
	{ 0xe2000000U,  7 }, /* 226.0.0.0/7 */
	{ 0xe4000000U,  6 }, /* 228.0.0.0/6 */
	{ 0xe8000000U,  5 }, /* 232.0.0.0/5 */
};

struct win_tun_stats {
	uint64_t tun_rx_pkts;
	uint64_t tun_tx_pkts;
	uint64_t igmp_rx_pkts;
	uint64_t igmp_queries_tx;
	uint64_t igw_rx_pkts;
	uint64_t igw_tx_pkts;
	uint64_t loop_drops;
	uint64_t bad_src_drops;
	uint64_t bad_cluster_drops;
	uint64_t oversize_drops;
	uint64_t non_ipv4_drops;
	uint64_t tx_errors;
	uint64_t failovers;
};

struct win_tun_ctx {
	struct gp_config	*cfg;
	struct wintun_api	wt;
	WINTUN_ADAPTER_HANDLE	adapter;
	WINTUN_SESSION_HANDLE	session;
	NET_LUID		luid;

	SOCKET			igw_data_sock;
	SOCKET			igw_ctrl_sock;
	WSAEVENT		ev_data;
	WSAEVENT		ev_ctrl;

	uint32_t		gateway_id;
	uint16_t		igw_data_port;
	struct in_addr		tun_ip;
	uint32_t		querier_ip_host;

	bool			ref_resolved[2];
	struct sockaddr_in	ref_data_addr[2];
	struct sockaddr_in	ref_ctrl_addr[2];
	bool			ref_learned_data[2];
	struct sockaddr_in	ref_learned_data_addr[2];
	int			active_ref;
	uint32_t		hb_seq;
	bool			hb_inflight;
	uint32_t		missed_acks;

	struct gp_igmp_table	igmp;
	struct win_tun_stats	stats;

	uint8_t			rx_buf[TUN_PKT_BUF_SIZE];
	uint8_t			frame_buf[TUN_PKT_BUF_SIZE];
};

static uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static int load_wintun_dll(struct wintun_api *wt)
{
	memset(wt, 0, sizeof(*wt));
	wt->dll = LoadLibraryExA("wintun.dll", NULL,
				 LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
				 LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!wt->dll)
		wt->dll = LoadLibraryA("wintun.dll");
	if (!wt->dll) {
		gp_err("cannot load wintun.dll (err=%lu); place signed "
		       "wintun.dll next to group-plane.exe",
		       (unsigned long)GetLastError());
		return -1;
	}

#define LOAD_SYM(field, sym, type) do { \
	FARPROC _p = GetProcAddress(wt->dll, (sym)); \
	if (!_p) { \
		gp_err("wintun.dll missing export '%s'", (sym)); \
		FreeLibrary(wt->dll); \
		wt->dll = NULL; \
		return -1; \
	} \
	memcpy(&wt->field, &_p, sizeof(_p)); \
} while (0)

	LOAD_SYM(create_adapter, "WintunCreateAdapter", fn_wintun_create_adapter);
	LOAD_SYM(open_adapter, "WintunOpenAdapter", fn_wintun_open_adapter);
	LOAD_SYM(close_adapter, "WintunCloseAdapter", fn_wintun_close_adapter);
	LOAD_SYM(get_luid, "WintunGetAdapterLUID", fn_wintun_get_luid);
	LOAD_SYM(start_session, "WintunStartSession", fn_wintun_start_session);
	LOAD_SYM(end_session, "WintunEndSession", fn_wintun_end_session);
	LOAD_SYM(get_read_wait_event, "WintunGetReadWaitEvent",
		 fn_wintun_get_read_wait_event);
	LOAD_SYM(receive_packet, "WintunReceivePacket", fn_wintun_receive_packet);
	LOAD_SYM(release_receive_packet, "WintunReleaseReceivePacket",
		 fn_wintun_release_receive_packet);
	LOAD_SYM(allocate_send_packet, "WintunAllocateSendPacket",
		 fn_wintun_allocate_send_packet);
	LOAD_SYM(send_packet, "WintunSendPacket", fn_wintun_send_packet);
#undef LOAD_SYM

	return 0;
}

static struct in_addr pick_auto_tun_ip(const struct win_tun_ctx *ctx)
{
	struct in_addr ip;

	if (ctx->cfg->has_tun_addr)
		return ctx->cfg->tun_addr;

	if (ctx->ref_resolved[0] &&
	    gp_route_src_ipv4(ctx->ref_data_addr[0].sin_addr, &ip) == 0 &&
	    ip.s_addr != 0 && ntohl(ip.s_addr) != INADDR_LOOPBACK)
		return ip;

	ip.s_addr = htonl(0xc6120001U); /* 198.18.0.1 */
	return ip;
}

static int configure_wintun_ip_and_routes(struct win_tun_ctx *ctx)
{
	MIB_UNICASTIPADDRESS_ROW addr_row;
	MIB_IPINTERFACE_ROW if_row;
	DWORD rc;
	size_t i;

	ctx->tun_ip = pick_auto_tun_ip(ctx);

	InitializeUnicastIpAddressEntry(&addr_row);
	addr_row.InterfaceLuid = ctx->luid;
	addr_row.Address.Ipv4.sin_family = AF_INET;
	addr_row.Address.Ipv4.sin_addr = ctx->tun_ip;
	addr_row.OnLinkPrefixLength = 32;
	addr_row.DadState = IpDadStatePreferred;

	rc = CreateUnicastIpAddressEntry(&addr_row);
	if (rc != NO_ERROR && rc != ERROR_OBJECT_ALREADY_EXISTS) {
		gp_err("CreateUnicastIpAddressEntry(%s) failed: err=%lu",
		       ctx->cfg->tun_iface, (unsigned long)rc);
		return -1;
	}

	InitializeIpInterfaceEntry(&if_row);
	if_row.Family = AF_INET;
	if_row.InterfaceLuid = ctx->luid;
	if (GetIpInterfaceEntry(&if_row) == NO_ERROR) {
		if_row.NlMtu = ctx->cfg->max_payload;
		if_row.SitePrefixLength = 0;
		rc = SetIpInterfaceEntry(&if_row);
		if (rc != NO_ERROR) {
			gp_warn("SetIpInterfaceEntry(MTU=%u) failed: err=%lu",
				ctx->cfg->max_payload, (unsigned long)rc);
		}
	}

	for (i = 0; i < sizeof(non_linklocal_mcast_prefixes) /
			sizeof(non_linklocal_mcast_prefixes[0]); i++) {
		MIB_IPFORWARD_ROW2 rt;

		InitializeIpForwardEntry(&rt);
		rt.InterfaceLuid = ctx->luid;
		rt.DestinationPrefix.Prefix.Ipv4.sin_family = AF_INET;
		rt.DestinationPrefix.Prefix.Ipv4.sin_addr.s_addr =
			htonl(non_linklocal_mcast_prefixes[i].net_host);
		rt.DestinationPrefix.PrefixLength =
			non_linklocal_mcast_prefixes[i].prefix_len;
		rt.NextHop.Ipv4.sin_family = AF_INET;
		rt.NextHop.Ipv4.sin_addr.s_addr = 0;
		rt.Metric = 1;

		rc = CreateIpForwardEntry2(&rt);
		if (rc != NO_ERROR && rc != ERROR_OBJECT_ALREADY_EXISTS) {
			gp_warn("CreateIpForwardEntry2(%08x/%u) failed: err=%lu",
				non_linklocal_mcast_prefixes[i].net_host,
				non_linklocal_mcast_prefixes[i].prefix_len,
				(unsigned long)rc);
		}
	}

	{
		uint32_t th = ntohl(ctx->tun_ip.s_addr);
		uint32_t last = ((th & 0xffU) == 254U) ? 253U : 254U;

		ctx->querier_ip_host = (th & 0xffffff00U) | last;
	}

	return 0;
}

static bool resolve_reflector_slot(struct win_tun_ctx *ctx, int slot)
{
	const struct gp_reflector_ep *ep = &ctx->cfg->reflectors[slot];
	struct in_addr ip;

	if (!ep->configured) {
		ctx->ref_resolved[slot] = false;
		ctx->ref_learned_data[slot] = false;
		return false;
	}
	if (gp_resolve_ipv4(ep->host, &ip) < 0)
		return ctx->ref_resolved[slot];

	ctx->ref_learned_data[slot] = false;
	memset(&ctx->ref_data_addr[slot], 0, sizeof(ctx->ref_data_addr[slot]));
	ctx->ref_data_addr[slot].sin_family = AF_INET;
	ctx->ref_data_addr[slot].sin_addr = ip;
	ctx->ref_data_addr[slot].sin_port = htons(ep->data_port);

	memset(&ctx->ref_ctrl_addr[slot], 0, sizeof(ctx->ref_ctrl_addr[slot]));
	ctx->ref_ctrl_addr[slot].sin_family = AF_INET;
	ctx->ref_ctrl_addr[slot].sin_addr = ip;
	ctx->ref_ctrl_addr[slot].sin_port = htons(ep->ctrl_port);

	ctx->ref_resolved[slot] = true;
	return true;
}

static bool is_configured_reflector_data(const struct win_tun_ctx *ctx,
					 const struct sockaddr_in *src)
{
	int slot;

	for (slot = 0; slot < 2; slot++) {
		if (ctx->ref_resolved[slot] &&
		    gp_sockaddr_eq(src, &ctx->ref_data_addr[slot]))
			return true;
		if (ctx->ref_learned_data[slot] &&
		    gp_sockaddr_eq(src, &ctx->ref_learned_data_addr[slot]))
			return true;
	}
	return false;
}

static bool is_group_subscribed(const struct win_tun_ctx *ctx,
				uint32_t mcast_ip_host)
{
	size_t i;

	if (gp_igmp_contains(&ctx->igmp, mcast_ip_host))
		return true;
	for (i = 0; i < ctx->cfg->group_count; i++) {
		if (ntohl(ctx->cfg->groups[i].lan_group.s_addr) == mcast_ip_host)
			return true;
	}
	return false;
}

static uint16_t collect_subscribed_groups(const struct win_tun_ctx *ctx,
					  struct gp_group_key *out,
					  size_t max_out)
{
	size_t n = gp_igmp_export(&ctx->igmp, out, max_out);
	size_t i;

	for (i = 0; i < ctx->cfg->group_count && n < max_out; i++) {
		uint32_t ip = ntohl(ctx->cfg->groups[i].lan_group.s_addr);
		size_t j;
		bool dup = false;

		if (!gp_igmp_is_non_linklocal_mcast(ip))
			continue;
		for (j = 0; j < n; j++) {
			if (out[j].ip == ip) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			out[n].ip = ip;
			out[n].port = 0;
			n++;
		}
	}
	return (uint16_t)n;
}

static void send_heartbeat(struct win_tun_ctx *ctx)
{
	struct gp_group_key all[GP_MAX_GROUPS];
	uint16_t total;
	uint8_t chunk_total;
	uint8_t c;
	uint32_t seq;

	if (!ctx->ref_resolved[ctx->active_ref] &&
	    !resolve_reflector_slot(ctx, ctx->active_ref)) {
		ctx->hb_inflight = true;
		return;
	}

	total = collect_subscribed_groups(ctx, all, GP_MAX_GROUPS);
	seq = ++ctx->hb_seq;
	chunk_total = (total == 0) ? 1U :
		(uint8_t)((total + GP_CTRL_CHUNK_GROUPS - 1U) /
			  GP_CTRL_CHUNK_GROUPS);

	for (c = 0; c < chunk_total; c++) {
		struct gp_ctrl_msg msg;
		uint8_t buf[GP_CTRL_HDR_LEN +
			    GP_CTRL_CHUNK_GROUPS * GP_CTRL_GROUP_ENTRY_LEN];
		uint16_t off = (uint16_t)(c * GP_CTRL_CHUNK_GROUPS);
		uint16_t rem = (total > off) ? (uint16_t)(total - off) : 0U;
		uint16_t cnt = (rem > GP_CTRL_CHUNK_GROUPS) ?
			(uint16_t)GP_CTRL_CHUNK_GROUPS : rem;
		size_t len;

		memset(&msg, 0, sizeof(msg));
		msg.cluster_id = ctx->cfg->cluster_id;
		msg.gw_id = ctx->gateway_id;
		msg.seq = seq;
		msg.data_port = ctx->igw_data_port;
		msg.type = GP_CTRL_HB;
		msg.chunk_idx = c;
		msg.chunk_total = chunk_total;
		msg.group_count = cnt;
		if (cnt > 0)
			memcpy(msg.groups, &all[off],
			       cnt * sizeof(struct gp_group_key));

		len = gp_encode_ctrl(buf, sizeof(buf), &msg);
		if (len == 0)
			continue;

		if (sendto(ctx->igw_ctrl_sock, (const char *)buf, (int)len, 0,
			   (const struct sockaddr *)&ctx->ref_ctrl_addr[ctx->active_ref],
			   sizeof(ctx->ref_ctrl_addr[ctx->active_ref])) == SOCKET_ERROR)
			ctx->stats.tx_errors++;
	}

	gp_debug("wintun hb sent: ref=%d seq=%u groups=%u chunks=%u",
		 ctx->active_ref, seq, total, chunk_total);
	ctx->hb_inflight = true;
}

static void send_igmp_query(struct win_tun_ctx *ctx)
{
	uint8_t qpkt[GP_IGMP_QUERY_PKT_LEN];
	size_t qlen;
	BYTE *out;

	qlen = gp_igmp_build_query(qpkt, sizeof(qpkt),
				   ctx->querier_ip_host, 10U);
	if (qlen == 0)
		return;

	out = ctx->wt.allocate_send_packet(ctx->session, (DWORD)qlen);
	if (!out) {
		ctx->stats.tx_errors++;
		return;
	}
	memcpy(out, qpkt, qlen);
	ctx->wt.send_packet(ctx->session, out);
	ctx->stats.igmp_queries_tx++;
}

static void handle_tun_rx(struct win_tun_ctx *ctx)
{
	unsigned int budget;
	bool igmp_changed = false;

	for (budget = 0; budget < TUN_MAX_DRAIN; budget++) {
		DWORD pkt_size = 0;
		BYTE *pkt = ctx->wt.receive_packet(ctx->session, &pkt_size);
		uint8_t ver;
		size_t ihl;
		size_t tot_len;
		uint8_t proto;
		uint32_t dst_ip;

		if (!pkt)
			break;

		if (pkt_size < 20U) {
			ctx->wt.release_receive_packet(ctx->session, pkt);
			continue;
		}

		ver = (uint8_t)(pkt[0] >> 4);
		if (ver != 4U) {
			ctx->stats.non_ipv4_drops++;
			ctx->wt.release_receive_packet(ctx->session, pkt);
			continue;
		}

		ihl = (size_t)(pkt[0] & 0x0fU) * 4U;
		tot_len = (size_t)rd_be16(pkt + 2);
		if (ihl < 20U || tot_len < ihl || tot_len > (size_t)pkt_size) {
			ctx->wt.release_receive_packet(ctx->session, pkt);
			continue;
		}

		proto = pkt[9];
		dst_ip = rd_be32(pkt + 16);

		if (proto == 2U) {
			ctx->stats.igmp_rx_pkts++;
			if (gp_igmp_ingest(&ctx->igmp, pkt, tot_len,
					   gp_now_ms()))
				igmp_changed = true;
			ctx->wt.release_receive_packet(ctx->session, pkt);
			continue;
		}

		if (!gp_igmp_is_non_linklocal_mcast(dst_ip)) {
			ctx->wt.release_receive_packet(ctx->session, pkt);
			continue;
		}

		if (tot_len > ctx->cfg->max_payload) {
			ctx->stats.oversize_drops++;
			ctx->wt.release_receive_packet(ctx->session, pkt);
			continue;
		}

		ctx->stats.tun_rx_pkts++;

		if (ctx->ref_resolved[ctx->active_ref]) {
			struct gp_data_hdr hdr;
			size_t frame_len;

			memset(&hdr, 0, sizeof(hdr));
			hdr.cluster_id = ctx->cfg->cluster_id;
			hdr.sender_id = ctx->gateway_id;
			hdr.group_ip = dst_ip;
			hdr.group_port = 0;
			hdr.payload_len = (uint16_t)tot_len;
			hdr.is_l3 = true;

			frame_len = gp_encode_data(ctx->frame_buf,
						   sizeof(ctx->frame_buf),
						   &hdr, pkt);
			if (frame_len > 0) {
				if (sendto(ctx->igw_data_sock,
					   (const char *)ctx->frame_buf,
					   (int)frame_len, 0,
					   (const struct sockaddr *)&ctx->ref_data_addr[ctx->active_ref],
					   sizeof(ctx->ref_data_addr[ctx->active_ref])) == SOCKET_ERROR)
					ctx->stats.tx_errors++;
				else
					ctx->stats.igw_tx_pkts++;
			}
		}

		ctx->wt.release_receive_packet(ctx->session, pkt);
	}

	if (igmp_changed) {
		gp_info("wintun IGMP membership changed: active_groups=%zu",
			ctx->igmp.count);
		send_heartbeat(ctx);
	}
}

static void handle_igw_data(struct win_tun_ctx *ctx)
{
	struct sockaddr_in src;
	int slen;
	int n;
	unsigned int budget;

	for (budget = 0; budget < TUN_MAX_DRAIN; budget++) {
		struct gp_data_hdr hdr;
		const uint8_t *raw_ip = NULL;
		uint8_t ver;
		size_t ihl;
		size_t tot_len;
		uint32_t dst_ip;
		BYTE *out;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_data_sock, (char *)ctx->rx_buf,
			     (int)sizeof(ctx->rx_buf), 0,
			     (struct sockaddr *)&src, &slen);
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();

			if (err == WSAEWOULDBLOCK)
				break;
			if (err == WSAECONNRESET || err == WSAEINTR)
				continue;
			break;
		}

		if (!is_configured_reflector_data(ctx, &src)) {
			ctx->stats.bad_src_drops++;
			continue;
		}
		if (gp_decode_data(ctx->rx_buf, (size_t)n, &hdr, &raw_ip) < 0 ||
		    !hdr.is_l3)
			continue;
		if (hdr.cluster_id != ctx->cfg->cluster_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}
		if (hdr.sender_id == ctx->gateway_id) {
			ctx->stats.loop_drops++;
			continue;
		}
		if (hdr.payload_len > ctx->cfg->max_payload ||
		    hdr.payload_len < 20U) {
			ctx->stats.oversize_drops++;
			continue;
		}

		ver = (uint8_t)(raw_ip[0] >> 4);
		ihl = (size_t)(raw_ip[0] & 0x0fU) * 4U;
		tot_len = (size_t)rd_be16(raw_ip + 2);
		if (ver != 4U || ihl < 20U || tot_len < ihl ||
		    tot_len > hdr.payload_len || raw_ip[9] == 2U)
			continue;

		dst_ip = rd_be32(raw_ip + 16);
		if (dst_ip != hdr.group_ip ||
		    !gp_igmp_is_non_linklocal_mcast(dst_ip))
			continue;
		if (!is_group_subscribed(ctx, dst_ip))
			continue;

		ctx->stats.igw_rx_pkts++;
		out = ctx->wt.allocate_send_packet(ctx->session, (DWORD)tot_len);
		if (!out) {
			ctx->stats.tx_errors++;
			continue;
		}
		memcpy(out, raw_ip, tot_len);
		ctx->wt.send_packet(ctx->session, out);
		ctx->stats.tun_tx_pkts++;
	}
}

static void handle_igw_ctrl(struct win_tun_ctx *ctx)
{
	uint8_t buf[GP_CTRL_BUF_MAX];
	struct sockaddr_in src;
	int slen;
	int n;
	unsigned int budget;

	for (budget = 0; budget < TUN_MAX_DRAIN; budget++) {
		struct gp_ctrl_msg msg;

		slen = sizeof(src);
		n = recvfrom(ctx->igw_ctrl_sock, (char *)buf, (int)sizeof(buf),
			     0, (struct sockaddr *)&src, &slen);
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();

			if (err == WSAEWOULDBLOCK)
				break;
			if (err == WSAECONNRESET || err == WSAEINTR)
				continue;
			break;
		}

		if (!ctx->ref_resolved[ctx->active_ref] ||
		    !gp_sockaddr_eq(&src,
				    &ctx->ref_ctrl_addr[ctx->active_ref])) {
			ctx->stats.bad_src_drops++;
			continue;
		}
		if (gp_decode_ctrl(buf, (size_t)n, &msg) < 0 ||
		    msg.type != GP_CTRL_HB_ACK)
			continue;
		if (msg.cluster_id != ctx->cfg->cluster_id ||
		    msg.gw_id != ctx->gateway_id) {
			ctx->stats.bad_cluster_drops++;
			continue;
		}

		if ((msg.flags & GP_CTRL_FLAG_DATA_EP) != 0 &&
		    msg.group_count >= 1 &&
		    msg.groups[0].ip != 0 && msg.groups[0].port != 0) {
			struct sockaddr_in *la =
				&ctx->ref_learned_data_addr[ctx->active_ref];

			memset(la, 0, sizeof(*la));
			la->sin_family = AF_INET;
			la->sin_addr.s_addr = htonl(msg.groups[0].ip);
			la->sin_port = htons(msg.groups[0].port);
			ctx->ref_learned_data[ctx->active_ref] = true;
		}

		ctx->missed_acks = 0;
		ctx->hb_inflight = false;
	}
}

static void handle_hb_timer(struct win_tun_ctx *ctx)
{
	if (ctx->hb_inflight) {
		ctx->missed_acks++;
		if (ctx->missed_acks >= ctx->cfg->hb_miss_limit) {
			if (ctx->cfg->reflectors[1].configured) {
				int next = ctx->active_ref ^ 1;

				(void)resolve_reflector_slot(ctx, next);
				gp_warn("wintun reflector[%d] missed %u HBs; "
					"failing over to reflector[%d]",
					ctx->active_ref, ctx->missed_acks, next);
				ctx->active_ref = next;
				ctx->missed_acks = 0;
				ctx->stats.failovers++;
			} else {
				(void)resolve_reflector_slot(ctx,
							     ctx->active_ref);
				ctx->missed_acks = 0;
			}
		}
	}
	send_heartbeat(ctx);
}

static void handle_igmp_timer(struct win_tun_ctx *ctx)
{
	uint64_t timeout_ms = (uint64_t)ctx->cfg->igmp_query_ms * 2ULL + 2000ULL;

	if (gp_igmp_expire(&ctx->igmp, gp_now_ms(), timeout_ms)) {
		gp_info("wintun IGMP groups expired: active_groups=%zu",
			ctx->igmp.count);
		send_heartbeat(ctx);
	}
	send_igmp_query(ctx);
}

static void reload_config(struct win_tun_ctx *ctx)
{
	struct gp_config *new_cfg;

	if (ctx->cfg->config_path[0] == '\0')
		return;
	new_cfg = calloc(1, sizeof(*new_cfg));
	if (!new_cfg)
		return;
	if (gp_config_load(ctx->cfg->config_path, new_cfg) < 0 ||
	    new_cfg->role != GP_ROLE_TUN) {
		gp_err("Windows TUN reload failed for '%s'; keeping active config",
		       ctx->cfg->config_path);
		free(new_cfg);
		return;
	}

	ctx->cfg->cluster_id = new_cfg->cluster_id;
	ctx->cfg->max_payload = new_cfg->max_payload;
	ctx->cfg->hb_interval_ms = new_cfg->hb_interval_ms;
	ctx->cfg->hb_miss_limit = new_cfg->hb_miss_limit;
	ctx->cfg->igmp_query_ms = new_cfg->igmp_query_ms;
	ctx->cfg->log_level = new_cfg->log_level;
	gp_log_set_level(new_cfg->log_level);

	ctx->cfg->reflectors[0] = new_cfg->reflectors[0];
	ctx->cfg->reflectors[1] = new_cfg->reflectors[1];
	(void)resolve_reflector_slot(ctx, 0);
	(void)resolve_reflector_slot(ctx, 1);
	if (ctx->active_ref == 1 && !ctx->cfg->reflectors[1].configured)
		ctx->active_ref = 0;

	ctx->cfg->group_count = new_cfg->group_count;
	if (new_cfg->group_count > 0)
		memcpy(ctx->cfg->groups, new_cfg->groups,
		       new_cfg->group_count * sizeof(struct gp_group_cfg));

	send_heartbeat(ctx);
	gp_info("Windows TUN reloaded config: cluster=%u max_payload=%u "
		"igmp_query=%ums log_level=%s",
		ctx->cfg->cluster_id, ctx->cfg->max_payload,
		ctx->cfg->igmp_query_ms,
		gp_log_level_name(gp_log_get_level()));
	free(new_cfg);
}

static void log_stats(const struct win_tun_ctx *ctx)
{
	gp_info("wintun stats: iface=%s cluster=%u gw=%u active_ref=%d "
		"igmp_groups=%zu tun_rx=%llu tun_tx=%llu igmp_rx=%llu "
		"igmp_qtx=%llu igw_rx=%llu igw_tx=%llu loop_drop=%llu "
		"bad_src=%llu bad_cluster=%llu oversize=%llu non_ipv4=%llu "
		"tx_err=%llu failovers=%llu",
		ctx->cfg->tun_iface, ctx->cfg->cluster_id, ctx->gateway_id,
		ctx->active_ref, ctx->igmp.count,
		(unsigned long long)ctx->stats.tun_rx_pkts,
		(unsigned long long)ctx->stats.tun_tx_pkts,
		(unsigned long long)ctx->stats.igmp_rx_pkts,
		(unsigned long long)ctx->stats.igmp_queries_tx,
		(unsigned long long)ctx->stats.igw_rx_pkts,
		(unsigned long long)ctx->stats.igw_tx_pkts,
		(unsigned long long)ctx->stats.loop_drops,
		(unsigned long long)ctx->stats.bad_src_drops,
		(unsigned long long)ctx->stats.bad_cluster_drops,
		(unsigned long long)ctx->stats.oversize_drops,
		(unsigned long long)ctx->stats.non_ipv4_drops,
		(unsigned long long)ctx->stats.tx_errors,
		(unsigned long long)ctx->stats.failovers);
}

int gp_run_tun(struct gp_config *cfg)
{
	struct win_tun_ctx *ctx;
	wchar_t wname[IFNAMSIZ];
	char ip_str[INET_ADDRSTRLEN];
	HANDLE waits[3];
	uint64_t next_hb_ms;
	uint64_t next_igmp_ms;
	int ret = 0;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		gp_err("OOM allocating wintun context");
		return -1;
	}

	ctx->cfg = cfg;
	ctx->igw_data_sock = INVALID_SOCKET;
	ctx->igw_ctrl_sock = INVALID_SOCKET;
	ctx->ev_data = WSA_INVALID_EVENT;
	ctx->ev_ctrl = WSA_INVALID_EVENT;
	gp_igmp_init(&ctx->igmp);
	gp_win_reset_signals();

	if (load_wintun_dll(&ctx->wt) < 0) {
		ret = -1;
		goto out;
	}

	(void)resolve_reflector_slot(ctx, 0);
	(void)resolve_reflector_slot(ctx, 1);

	if (cfg->auto_gateway_id) {
		ctx->gateway_id = gp_auto_gateway_id(cfg->gateway_id_file);
		cfg->gateway_id = ctx->gateway_id;
	} else {
		ctx->gateway_id = cfg->gateway_id;
	}

	MultiByteToWideChar(CP_UTF8, 0, cfg->tun_iface, -1, wname, IFNAMSIZ);
	ctx->adapter = ctx->wt.open_adapter(wname);
	if (!ctx->adapter)
		ctx->adapter = ctx->wt.create_adapter(wname, L"GroupPlane", NULL);
	if (!ctx->adapter) {
		gp_err("WintunCreateAdapter('%s') failed: err=%lu (run as Administrator)",
		       cfg->tun_iface, (unsigned long)GetLastError());
		ret = -1;
		goto out;
	}

	ctx->wt.get_luid(ctx->adapter, &ctx->luid);
	if (configure_wintun_ip_and_routes(ctx) < 0) {
		ret = -1;
		goto out;
	}

	ctx->session = ctx->wt.start_session(ctx->adapter, TUN_RING_CAPACITY);
	if (!ctx->session) {
		gp_err("WintunStartSession failed: err=%lu",
		       (unsigned long)GetLastError());
		ret = -1;
		goto out;
	}

	ctx->igw_data_sock = gp_win_udp_open_bind(cfg->bind_addr, cfg->data_port,
						  true, &ctx->igw_data_port);
	if (ctx->igw_data_sock == INVALID_SOCKET) {
		ret = -1;
		goto out;
	}

	ctx->igw_ctrl_sock = gp_win_udp_open_bind(cfg->bind_addr, cfg->ctrl_port,
						  true, NULL);
	if (ctx->igw_ctrl_sock == INVALID_SOCKET) {
		ret = -1;
		goto out;
	}

	ctx->ev_data = WSACreateEvent();
	ctx->ev_ctrl = WSACreateEvent();
	if (ctx->ev_data == WSA_INVALID_EVENT ||
	    ctx->ev_ctrl == WSA_INVALID_EVENT) {
		ret = -1;
		goto out;
	}
	WSAEventSelect(ctx->igw_data_sock, ctx->ev_data, FD_READ);
	WSAEventSelect(ctx->igw_ctrl_sock, ctx->ev_ctrl, FD_READ);

	waits[0] = ctx->wt.get_read_wait_event(ctx->session);
	waits[1] = ctx->ev_data;
	waits[2] = ctx->ev_ctrl;

	inet_ntop(AF_INET, &ctx->tun_ip, ip_str, sizeof(ip_str));
	gp_info("wintun gateway started: iface=%s ip=%s/32 mtu=%u cluster=%u "
		"gw=%u igw_data_port=%u hb=%ums igmp_query=%ums log_level=%s",
		cfg->tun_iface, ip_str, cfg->max_payload, cfg->cluster_id,
		ctx->gateway_id, ctx->igw_data_port, cfg->hb_interval_ms,
		cfg->igmp_query_ms, gp_log_level_name(gp_log_get_level()));

	send_igmp_query(ctx);
	send_heartbeat(ctx);
	next_hb_ms = gp_now_ms() + cfg->hb_interval_ms;
	next_igmp_ms = gp_now_ms() + cfg->igmp_query_ms;

	while (!gp_win_is_stopping()) {
		uint64_t now = gp_now_ms();
		uint64_t next_due;
		DWORD wait_ms;
		DWORD wr;

		if (gp_win_consume_reload())
			reload_config(ctx);

		if (now >= next_hb_ms) {
			handle_hb_timer(ctx);
			next_hb_ms = now + cfg->hb_interval_ms;
		}
		if (now >= next_igmp_ms) {
			handle_igmp_timer(ctx);
			next_igmp_ms = now + cfg->igmp_query_ms;
		}

		next_due = (next_hb_ms < next_igmp_ms) ? next_hb_ms : next_igmp_ms;
		wait_ms = (next_due > now) ? (DWORD)(next_due - now) : 10;
		if (wait_ms > 250)
			wait_ms = 250;

		wr = WaitForMultipleObjects(3, waits, FALSE, wait_ms);
		if (wr == WAIT_OBJECT_0) {
			handle_tun_rx(ctx);
		} else if (wr == WAIT_OBJECT_0 + 1) {
			WSAResetEvent(ctx->ev_data);
			handle_igw_data(ctx);
		} else if (wr == WAIT_OBJECT_0 + 2) {
			WSAResetEvent(ctx->ev_ctrl);
			handle_igw_ctrl(ctx);
		} else if (wr == WAIT_FAILED) {
			gp_err("WaitForMultipleObjects failed: err=%lu",
			       (unsigned long)GetLastError());
			ret = -1;
			break;
		}
	}

	log_stats(ctx);

out:
	if (ctx->ev_ctrl != WSA_INVALID_EVENT)
		WSACloseEvent(ctx->ev_ctrl);
	if (ctx->ev_data != WSA_INVALID_EVENT)
		WSACloseEvent(ctx->ev_data);
	if (ctx->igw_ctrl_sock != INVALID_SOCKET)
		closesocket(ctx->igw_ctrl_sock);
	if (ctx->igw_data_sock != INVALID_SOCKET)
		closesocket(ctx->igw_data_sock);
	if (ctx->session)
		ctx->wt.end_session(ctx->session);
	if (ctx->adapter)
		ctx->wt.close_adapter(ctx->adapter);
	if (ctx->wt.dll)
		FreeLibrary(ctx->wt.dll);
	free(ctx);
	return ret;
}

#endif /* _WIN32 */
