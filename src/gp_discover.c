/* SPDX-License-Identifier: MIT */
#ifndef _WIN32

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gp_discover.h"
#include "gp_log.h"

static bool logged_igmp_open_err;
static bool logged_udp_open_err;

static bool is_discoverable_mcast_host(uint32_t ip_host)
{
	/* Must be 224.0.0.0/4 */
	if ((ip_host & 0xf0000000U) != 0xe0000000U)
		return false;
	/* Skip RFC 5771 link-local control block 224.0.0.0/24 */
	if ((ip_host & 0xffffff00U) == 0xe0000000U)
		return false;
	return true;
}

static bool inode_is_own(ino_t ino, const ino_t *own, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (own[i] == ino)
			return true;
	}
	return false;
}

static bool has_igmp_ip(const struct gp_discover_snapshot *snap,
			uint32_t ip_host, uint32_t *users_out)
{
	size_t i;

	for (i = 0; i < snap->igmp_count; i++) {
		if (snap->igmp[i].ip == ip_host) {
			if (users_out)
				*users_out = snap->igmp[i].users;
			return true;
		}
	}
	return false;
}

static void add_explicit_group(struct gp_discover_snapshot *snap,
			       uint32_t ip_host, uint16_t port)
{
	size_t i;

	if (port == 0 || snap->explicit_count >= GP_MAX_GROUPS)
		return;
	for (i = 0; i < snap->explicit_count; i++) {
		if (snap->explicit_groups[i].ip == ip_host &&
		    snap->explicit_groups[i].port == port)
			return;
	}
	snap->explicit_groups[snap->explicit_count].ip = ip_host;
	snap->explicit_groups[snap->explicit_count].port = port;
	snap->explicit_count++;
}

static void add_wildcard_port(struct gp_discover_snapshot *snap, uint16_t port)
{
	size_t i;

	if (port == 0 || snap->wildcard_count >= GP_DISCOVER_MAX_WILDCARD)
		return;
	for (i = 0; i < snap->wildcard_count; i++) {
		if (snap->wildcard_ports[i] == port)
			return;
	}
	snap->wildcard_ports[snap->wildcard_count++] = port;
}

static int scan_proc_igmp(unsigned int target_ifindex,
			  struct gp_discover_snapshot *out)
{
	FILE *fp;
	char line[256];
	bool in_target = false;

	fp = fopen("/proc/net/igmp", "r");
	if (!fp) {
		if (!logged_igmp_open_err) {
			gp_err("auto_discover: cannot open /proc/net/igmp: %s",
			       strerror(errno));
			logged_igmp_open_err = true;
		}
		return -1;
	}
	logged_igmp_open_err = false;

	/* Skip header line */
	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return 0;
	}

	while (fgets(line, sizeof(line), fp) != NULL) {
		if (line[0] != '\t' && line[0] != ' ') {
			unsigned int idx = 0;

			if (sscanf(line, "%u", &idx) == 1)
				in_target = (idx == target_ifindex);
			else
				in_target = false;
			continue;
		}

		if (!in_target)
			continue;

		{
			unsigned int raw_saddr = 0;
			unsigned int users = 0;

			if (sscanf(line, " %x %u", &raw_saddr, &users) == 2) {
				uint32_t ip_host = ntohl((uint32_t)raw_saddr);

				if (is_discoverable_mcast_host(ip_host) &&
				    out->igmp_count < GP_DISCOVER_MAX_IGMP) {
					out->igmp[out->igmp_count].ip = ip_host;
					out->igmp[out->igmp_count].users = users;
					out->igmp_count++;
				}
			}
		}
	}

	fclose(fp);
	return 0;
}

static int scan_proc_udp(const ino_t *own_inodes, size_t own_inode_count,
			 struct gp_discover_snapshot *out)
{
	FILE *fp;
	char line[512];

	fp = fopen("/proc/net/udp", "r");
	if (!fp) {
		if (!logged_udp_open_err) {
			gp_err("auto_discover: cannot open /proc/net/udp: %s",
			       strerror(errno));
			logged_udp_open_err = true;
		}
		return -1;
	}
	logged_udp_open_err = false;

	/* Skip header */
	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return 0;
	}

	while (fgets(line, sizeof(line), fp) != NULL) {
		unsigned int sl = 0;
		unsigned int local_raw = 0;
		unsigned int local_port = 0;
		unsigned int rem_raw = 0;
		unsigned int rem_port = 0;
		unsigned int st = 0;
		unsigned int txq = 0;
		unsigned int rxq = 0;
		unsigned int tr = 0;
		unsigned int tm_when = 0;
		unsigned int retrnsmt = 0;
		unsigned int uid = 0;
		unsigned int timeout = 0;
		unsigned long inode = 0;
		int matched;

		matched = sscanf(line,
				 " %u: %x:%x %x:%x %x %x:%x %x:%x %x %u %u %lu",
				 &sl, &local_raw, &local_port,
				 &rem_raw, &rem_port, &st,
				 &txq, &rxq, &tr, &tm_when,
				 &retrnsmt, &uid, &timeout, &inode);
		if (matched < 14)
			continue;
		if (local_port == 0 || local_port > 65535U)
			continue;
		if (inode_is_own((ino_t)inode, own_inodes, own_inode_count))
			continue;

		{
			uint32_t ip_host = ntohl((uint32_t)local_raw);

			if (ip_host == 0U) {
				/* Unconnected wildcard UDP listener */
				if (rem_raw == 0U && rem_port == 0U)
					add_wildcard_port(out,
							  (uint16_t)local_port);
			} else if (is_discoverable_mcast_host(ip_host)) {
				/* Only track if joined on our target iface */
				if (has_igmp_ip(out, ip_host, NULL))
					add_explicit_group(out, ip_host,
							   (uint16_t)local_port);
			}
		}
	}

	fclose(fp);
	return 0;
}

int gp_discover_scan(unsigned int ifindex,
		     const ino_t *own_inodes, size_t own_inode_count,
		     struct gp_discover_snapshot *out)
{
	if (!out)
		return -1;

	memset(out, 0, sizeof(*out));
	if (scan_proc_igmp(ifindex, out) < 0)
		return -1;
	if (scan_proc_udp(own_inodes, own_inode_count, out) < 0)
		return -1;
	return 0;
}

bool gp_discover_is_explicit_active(const struct gp_discover_snapshot *snap,
				    uint32_t group_ip, uint16_t port,
				    uint32_t own_igmp_joins)
{
	uint32_t users = 0;
	size_t i;

	if (!snap || !has_igmp_ip(snap, group_ip, &users))
		return false;
	if (users <= own_igmp_joins)
		return false;

	for (i = 0; i < snap->explicit_count; i++) {
		if (snap->explicit_groups[i].ip == group_ip &&
		    snap->explicit_groups[i].port == port)
			return true;
	}
	return false;
}

bool gp_discover_has_listener(const struct gp_discover_snapshot *snap,
			      uint32_t group_ip, uint16_t port,
			      uint32_t own_igmp_joins)
{
	uint32_t users = 0;
	size_t i;

	if (!snap || !has_igmp_ip(snap, group_ip, &users))
		return false;
	if (users <= own_igmp_joins)
		return false;

	for (i = 0; i < snap->explicit_count; i++) {
		if (snap->explicit_groups[i].ip == group_ip &&
		    snap->explicit_groups[i].port == port)
			return true;
	}
	for (i = 0; i < snap->wildcard_count; i++) {
		if (snap->wildcard_ports[i] == port)
			return true;
	}
	return false;
}

#endif /* !_WIN32 */
