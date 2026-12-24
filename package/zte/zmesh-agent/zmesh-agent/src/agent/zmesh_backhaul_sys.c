/* SPDX-License-Identifier: GPL-2.0-only */
/* zmesh_backhaul_sys.c — bridge, sockets and helper for zmesh_backhaul.c */
#include "zmesh_backhaul.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_link.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define PORT_DISABLED   0U	/* BR_STATE_ */
#define PORT_FORWARDING 3U

static bool net_read(const char *dev, const char *file, unsigned long *val)
{
	char path[128], buf[24];
	ssize_t n;
	int fd;

	(void)snprintf(path, sizeof(path), "/sys/class/net/%.15s/%.40s", dev, file);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, buf, sizeof(buf) - 1U);
	(void)close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	*val = strtoul(buf, NULL, 0);
	return true;
}

static bool net_write(const char *dev, const char *file, const char *val)
{
	char path[128];
	ssize_t n;
	int fd;

	(void)snprintf(path, sizeof(path), "/sys/class/net/%.15s/%.40s", dev, file);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = write(fd, val, strlen(val));
	(void)close(fd);
	return n == (ssize_t)strlen(val);
}

/* RTM_SETLINK with one attribute; AF_BRIDGE: for a port of a bridge */
static bool set_link(uint8_t family, int ifindex, uint16_t type, const void *val, uint16_t len)
{
	struct {
		struct nlmsghdr  nh;
		struct ifinfomsg ifi;
		uint8_t          attr[64];
	} req;
	struct {
		struct nlmsghdr nh;
		struct nlmsgerr err;
		uint8_t         pad[256];
	} ack;
	struct rtattr *rta = (struct rtattr *)(void *)req.attr;
	bool ok = false;
	int fd;

	if (RTA_SPACE(len) > sizeof(req.attr))
		return false;
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return false;
	memset(&req, 0, sizeof(req));
	req.nh.nlmsg_type  = RTM_SETLINK;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.nh.nlmsg_len   = (uint32_t)(NLMSG_LENGTH(sizeof(req.ifi)) + RTA_SPACE(len));
	req.ifi.ifi_family = family;
	req.ifi.ifi_index  = ifindex;
	rta->rta_type = type;
	rta->rta_len  = (uint16_t)RTA_LENGTH(len);
	memcpy(RTA_DATA(rta), val, len);
	if (send(fd, &req, req.nh.nlmsg_len, 0) == (ssize_t)req.nh.nlmsg_len &&
	    recv(fd, &ack, sizeof(ack), 0) >= (ssize_t)NLMSG_LENGTH(sizeof(ack.err)) &&
	    ack.nh.nlmsg_type == NLMSG_ERROR)
		ok = ack.err.error == 0;
	(void)close(fd);
	return ok;
}

struct port_flag { uint16_t type; uint8_t val; };

/* The bridge takes all flags of one message at once */
static bool set_port(int ifindex, const struct port_flag *f, size_t n)
{
	uint8_t buf[56] = { 0 };
	size_t i;

	if (n * RTA_SPACE(1) > sizeof(buf))
		return false;
	for (i = 0U; i < n; ++i) {
		struct rtattr rta = { .rta_len = RTA_LENGTH(1), .rta_type = f[i].type };

		memcpy(buf + i * RTA_SPACE(1), &rta, sizeof(rta));
		buf[i * RTA_SPACE(1) + RTA_LENGTH(0)] = f[i].val;
	}
	return set_link(AF_BRIDGE, ifindex, IFLA_PROTINFO | NLA_F_NESTED, buf,
			(uint16_t)(n * RTA_SPACE(1)));
}

static size_t sys_ports(void *priv, struct zmesh_bh_port *out, size_t max)
{
	struct zmesh_bh_sys *sys = priv;
	char path[128];
	unsigned long v;
	struct dirent *de;
	size_t n = 0U;
	DIR *dir;

	(void)snprintf(path, sizeof(path), "/sys/class/net/%.15s/brif", sys->bridge);
	dir = opendir(path);
	if (!dir)
		return 0U;
	while (n < max && (de = readdir(dir)) != NULL) {
		struct zmesh_bh_port *p = &out[n];

		if (de->d_name[0] == '.' || strcmp(de->d_name, ZMESH_BH_IFNAME) == 0)
			continue;
		(void)snprintf(path, sizeof(path), "/sys/class/net/%.15s/phy80211", de->d_name);
		if (access(path, F_OK) == 0)
			continue;
		memset(p, 0, sizeof(*p));
		(void)snprintf(p->name, sizeof(p->name), "%.15s", de->d_name);
		if (!net_read(p->name, "ifindex", &v))
			continue;
		p->ifindex  = (int)v;
		p->carrier  = net_read(p->name, "carrier", &v) && v == 1UL;
		p->changes  = net_read(p->name, "carrier_changes", &v) ? (uint32_t)v : 0U;
		p->isolated = net_read(p->name, "brport/isolated", &v) && v == 1UL;
		n++;
	}
	(void)closedir(dir);
	return n;
}

static bool mesh_in_bridge(const struct zmesh_bh_sys *sys)
{
	char path[128];

	(void)snprintf(path, sizeof(path), "/sys/class/net/%.15s/brif/" ZMESH_BH_IFNAME,
		       sys->bridge);
	return access(path, F_OK) == 0;
}

static void sys_mesh(void *priv, struct zmesh_bh_mesh *out)
{
	struct zmesh_bh_sys *sys = priv;
	unsigned long v;

	memset(out, 0, sizeof(*out));
	if (!net_read(ZMESH_BH_IFNAME, "ifindex", &v))
		return;
	out->ifindex  = (int)v;
	out->running  = net_read(ZMESH_BH_IFNAME, "carrier", &v) && v == 1UL;
	out->attached = mesh_in_bridge(sys) &&
			net_read(ZMESH_BH_IFNAME, "brport/learning", &v) && v == 1UL;
	out->isolated = net_read(ZMESH_BH_IFNAME, "brport/isolated", &v) && v == 1UL;
}

static void write_marker(const struct zmesh_bh_sys *sys)
{
	FILE *fp = fopen(sys->marker, "w");
	size_t i;

	if (!fp)
		return;
	for (i = 0U; i < ZMESH_BH_MAX_PORTS; ++i)
		if (sys->closed[i][0])
			(void)fprintf(fp, "%s\n", sys->closed[i]);
	(void)fclose(fp);
}

static bool sys_isolate(void *priv, const char *port, bool on)
{
	struct zmesh_bh_sys *sys = priv;
	size_t i, slot = ZMESH_BH_MAX_PORTS;

	for (i = 0U; i < ZMESH_BH_MAX_PORTS; ++i) {
		if (strcmp(sys->closed[i], port) == 0)
			break;
		if (!sys->closed[i][0] && slot == ZMESH_BH_MAX_PORTS)
			slot = i;
	}
	if (on) {
		if (i == ZMESH_BH_MAX_PORTS && slot < ZMESH_BH_MAX_PORTS) {
			(void)snprintf(sys->closed[slot], sizeof(sys->closed[slot]), "%.15s", port);
			write_marker(sys);
		}
		if (!net_write(port, "brport/isolated", "1"))
			return false;
		/* What was learned there has moved */
		(void)net_write(port, "brport/flush", "1");
		return true;
	}
	if (i == ZMESH_BH_MAX_PORTS)
		return true;	/* not closed by us */
	if (!net_write(port, "brport/isolated", "0") && errno != ENOENT)
		return false;
	sys->closed[i][0] = '\0';
	write_marker(sys);
	return true;
}

/*
 * mesh0 is in the bridge since before it was up, see zmesh-backhaul. A closed
 * port is locked, does not learn and is not flooded, so it forwards nothing; the
 * state also keeps the frames of the bridge itself back, but the kernel sets it
 * to forwarding whenever the device gets its carrier. With STP it cannot be set.
 */
static bool sys_attach(void *priv, bool on)
{
	struct zmesh_bh_sys *sys = priv;
	const struct port_flag flags[] = {
		{ IFLA_BRPORT_ISOLATED,      1U },
		{ IFLA_BRPORT_LOCKED,        !on },
		{ IFLA_BRPORT_LEARNING,      on },
		{ IFLA_BRPORT_UNICAST_FLOOD, on },
		{ IFLA_BRPORT_MCAST_FLOOD,   on },
		{ IFLA_BRPORT_BCAST_FLOOD,   on },
	};
	const struct port_flag state = {
		IFLA_BRPORT_STATE, on ? PORT_FORWARDING : PORT_DISABLED
	};
	int idx = (int)if_nametoindex(ZMESH_BH_IFNAME);
	unsigned long learning, now;
	uint32_t none = 0U;

	if (idx == 0 || !mesh_in_bridge(sys))
		return !on;
	if (on) {
		if (!net_read(ZMESH_BH_IFNAME, "brport/isolated", &now) || now != 1UL ||
		    !set_port(idx, flags, sizeof(flags) / sizeof(flags[0])))
			return false;
		(void)set_port(idx, &state, 1U);
		return true;
	}
	if (!net_read(ZMESH_BH_IFNAME, "brport/learning", &learning) || learning != 0UL) {
		if (!set_port(idx, flags, sizeof(flags) / sizeof(flags[0])))
			return set_link(AF_UNSPEC, idx, IFLA_MASTER, &none, sizeof(none));
		(void)net_write(ZMESH_BH_IFNAME, "brport/flush", "1");
	}
	/* Refused while mesh0 is down */
	if (net_read(ZMESH_BH_IFNAME, "brport/state", &now) && now != PORT_DISABLED)
		(void)set_port(idx, &state, 1U);
	return true;
}

static void sys_probe(void *priv, int ifindex, const uint8_t *frame, size_t len)
{
	struct zmesh_bh_sys *sys = priv;
	struct sockaddr_ll sll;

	if (sys->fd < 0)
		return;
	memset(&sll, 0, sizeof(sll));
	sll.sll_family   = AF_PACKET;
	sll.sll_ifindex  = ifindex;
	sll.sll_protocol = htons(ZMESH_BH_ETHERTYPE);
	sll.sll_halen    = 6U;
	memset(sll.sll_addr, 0xFF, 6U);
	(void)sendto(sys->fd, frame, len, MSG_DONTWAIT,
		     (struct sockaddr *)&sll, sizeof(sll));
}

static bool helper_busy(struct zmesh_bh_sys *sys, bool wait)
{
	int st;

	if (sys->helper_pid > 0) {
		pid_t r;

		do {
			r = waitpid(sys->helper_pid, &st, wait ? 0 : WNOHANG);
		} while (r < 0 && errno == EINTR);
		if (r == 0)
			return true;
		sys->helper_pid = 0;
	}
	return false;
}

static bool sys_helper(void *priv, bool up)
{
	struct zmesh_bh_sys *sys = priv;
	pid_t pid;

	if (helper_busy(sys, false))
		return false;
	if (up)
		write_marker(sys);
	pid = fork();
	if (pid < 0)
		return false;
	if (pid == 0) {
		if (up)
			execl(sys->helper, sys->helper, "up", ZMESH_BH_CONF, sys->bridge,
			      (char *)NULL);
		else
			execl(sys->helper, sys->helper, "down", (char *)NULL);
		_exit(127);
	}
	sys->helper_pid = pid;
	if (!up)
		(void)unlink(sys->marker);
	return true;
}

static bool sys_uplink(void *priv, const uint8_t ctrl[6], char *name, size_t sz)
{
	struct zmesh_bh_sys *sys = priv;

	return sys->detect && sys->detect(ctrl, name, sz) == ZMESH_LINK_WIRED && name[0];
}

static void sys_moved(void *priv)
{
	/* ZTE_NPU_CTL_IOC_MESH_ROAM: hardware entries of the old way */
	struct {
		uint8_t  sta_mac[6];
		uint16_t vid;
		uint32_t new_ifindex;
		uint32_t flags;
		uint32_t flushed_fdb;
		uint32_t flushed_flows;
	} req;
	int fd = open("/dev/zx279133-ctl", O_RDWR | O_CLOEXEC);

	(void)priv;
	if (fd < 0)
		return;
	memset(&req, 0, sizeof(req));
	req.flags = 1U;		/* ALL_BACKHAUL */
	(void)ioctl(fd, (unsigned long)_IOWR('N', 0x0b, req), &req);
	(void)close(fd);
}

const struct zmesh_bh_ops zmesh_bh_sys_ops = {
	.ports   = sys_ports,
	.mesh    = sys_mesh,
	.isolate = sys_isolate,
	.attach  = sys_attach,
	.probe   = sys_probe,
	.helper  = sys_helper,
	.uplink  = sys_uplink,
	.moved   = sys_moved,
};

void zmesh_bh_sys_init(struct zmesh_bh_sys *sys, const char *bridge, const char *work_dir)
{
	memset(sys, 0, sizeof(*sys));
	sys->fd    = -1;
	sys->nl_fd = -1;
	(void)snprintf(sys->bridge, sizeof(sys->bridge), "%.15s", bridge);
	(void)snprintf(sys->helper, sizeof(sys->helper), "%s", ZMESH_BH_HELPER);
	(void)snprintf(sys->marker, sizeof(sys->marker), "%.95s/backhaul-ports", work_dir);
}

void zmesh_bh_sys_recover(struct zmesh_bh_sys *sys)
{
	FILE *fp = fopen(sys->marker, "r");
	char port[16];

	if (!fp)
		return;
	(void)sys_attach(sys, false);
	while (fscanf(fp, "%15s", port) == 1)
		if (!strchr(port, '/'))
			(void)net_write(port, "brport/isolated", "0");
	(void)fclose(fp);
	(void)sys_helper(sys, false);
}

void zmesh_bh_sys_sockets(struct zmesh_bh_sys *sys, bool on, bool tap)
{
	struct sock_filter insns[6] = {
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ZMESH_BH_ETHERTYPE, 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ZMESH_ETH_P_1905, 2, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETHERTYPE_ARP, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, 0),
		BPF_STMT(BPF_RET | BPF_K, 64),
	};
	struct sock_fprog prog = { .len = 6U, .filter = insns };
	struct sockaddr_nl nl;

	if (!on) {
		if (sys->fd >= 0)
			(void)close(sys->fd);
		if (sys->nl_fd >= 0)
			(void)close(sys->nl_fd);
		sys->fd    = -1;
		sys->nl_fd = -1;
		return;
	}
	if (sys->fd >= 0 && sys->tap != tap) {
		(void)close(sys->fd);
		sys->fd = -1;
	}
	sys->tap = tap;
	if (sys->fd < 0) {
		sys->fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (sys->fd >= 0) {
			struct sockaddr_ll sll;

			memset(&sll, 0, sizeof(sll));
			sll.sll_family   = AF_PACKET;
			/*
			 * A bridge port hands frames to ETH_P_ALL sockets only.
			 * The other one gets the probes from the bridge device
			 * and costs nothing for the rest of the traffic.
			 */
			sll.sll_protocol = htons(tap ? ETH_P_ALL : ZMESH_BH_ETHERTYPE);
			if (setsockopt(sys->fd, SOL_SOCKET, SO_ATTACH_FILTER,
				       &prog, sizeof(prog)) != 0 ||
			    bind(sys->fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
				(void)close(sys->fd);
				sys->fd = -1;
			}
		}
	}
	if (sys->nl_fd < 0) {
		sys->nl_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
				    NETLINK_ROUTE);
		memset(&nl, 0, sizeof(nl));
		nl.nl_family = AF_NETLINK;
		nl.nl_groups = RTMGRP_LINK;
		if (sys->nl_fd >= 0 &&
		    bind(sys->nl_fd, (struct sockaddr *)&nl, sizeof(nl)) != 0) {
			(void)close(sys->nl_fd);
			sys->nl_fd = -1;
		}
	}
}

void zmesh_bh_sys_rx(struct zmesh_bh_sys *sys, struct zmesh_backhaul *bh)
{
	uint8_t buf[256];	/* only the headers count, the rest is cut */
	struct sockaddr_ll from;
	unsigned int i;
	ssize_t n;

	/* Link changes only wake the main loop, the tick reads the state */
	while (sys->nl_fd >= 0 && recv(sys->nl_fd, buf, sizeof(buf), 0) > 0)
		;
	for (i = 0U; sys->fd >= 0 && i < 256U; ++i) {
		socklen_t fl = sizeof(from);

		n = recvfrom(sys->fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
		if (n < 0)
			break;
		if (from.sll_pkttype != PACKET_OUTGOING)
			zmesh_bh_rx(bh, zmesh_mono_ms(), from.sll_ifindex, buf, (size_t)n);
	}
}

void zmesh_bh_sys_exit(struct zmesh_bh_sys *sys)
{
	(void)helper_busy(sys, true);
	if (access(sys->marker, F_OK) == 0 && sys_helper(sys, false))
		(void)helper_busy(sys, true);
	zmesh_bh_sys_sockets(sys, false, false);
}
