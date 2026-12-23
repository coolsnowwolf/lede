// SPDX-License-Identifier: GPL-2.0-only
/*
 * RoomPON in the zte_oem module, driven as zmeshd drives it (host API,
 * pollfd hooks, zmesh.mod.call): config gating, slave registration over
 * TCP, zmesh node bridging, the exec_action table and the call tickets.
 *   make -f Makefile.standalone ZMESH_ZTE_ROOMPON=1 test
 * Needs 127.0.0.2 on lo (any Linux). All MAC/SN values are fake.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "zmesh_mod_abi.h"
#include "zte_roompon.h"

static int fails, passes;

static char resp[65536];

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s (last answer %.300s)\n", \
	__FILE__, __LINE__, #c, resp); fails++; } else passes++; } while (0)

#define PORT 33103	/* not 23003: runs beside other tests */

static char run_dir[128];
static struct zmesh_mod_host_api host;
static struct zmesh_node_ir nodes[8];
static size_t n_nodes;
static bool admit = true;
static int n_clients, n_reports, n_drops, n_prunes;

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}

static struct zmesh_node_ir *h_find(void *ctx, const uint8_t al[6])
{
	size_t i;

	(void)ctx;
	for (i = 0; i < n_nodes; i++)
		if (!memcmp(nodes[i].al_mac, al, 6))
			return &nodes[i];
	return NULL;
}

static struct zmesh_node_ir *h_add(void *ctx, const uint8_t al[6], const char *proto)
{
	struct zmesh_node_ir *n = h_find(ctx, al);

	if (n || n_nodes >= 8)
		return n;
	n = &nodes[n_nodes++];
	memset(n, 0, sizeof(*n));
	memcpy(n->al_mac, al, 6);
	snprintf(n->proto_id, sizeof(n->proto_id), "%s", proto);
	return n;
}

static bool h_admitted(void *ctx, const uint8_t mac[6])
{
	(void)ctx; (void)mac;
	return admit;
}

static void h_client(void *ctx, const uint8_t al[6], const struct zmesh_client_ir *c)
{
	(void)ctx; (void)al;
	n_reports++;
	if (c->source_bit == ZMESH_CLI_SRC_OEM_WIFI && c->signal_dbm == -55)
		n_clients++;
}

static void h_drop(void *ctx, const uint8_t al[6], const uint8_t sta[6], uint8_t mask)
{
	(void)ctx; (void)al;
	if ((mask & ZMESH_CLI_SRC_OEM_WIFI) && sta[0] == 0xa1)
		n_drops++;
}

static void h_prune(void *ctx, const uint8_t al[6], uint8_t mask, uint64_t min_seen)
{
	(void)ctx; (void)al;
	if ((mask & ZMESH_CLI_SRC_OEM_WIFI) && min_seen == UINT64_MAX)
		n_prunes++;
}

/* one zmeshd loop round: module fds polled, then dispatched */
static void pump(int ms)
{
	uint64_t end = now_ms() + (uint64_t)ms;

	do {
		struct pollfd p[64];
		int tmo = 50;
		size_t n = zte_roompon_fill_pollfds(p, 64, &tmo);

		if (tmo > 50 || tmo < 0)
			tmo = 50;
		if (poll(p, n, tmo) <= 0)
			for (size_t i = 0; i < n; i++)
				p[i].revents = 0;
		host.now_ms = now_ms();
		zte_roompon_on_pollfds(&host, p, n);
	} while (now_ms() < end);
}

static void write_conf(const char *js)
{
	char path[200];
	FILE *f;

	snprintf(path, sizeof(path), "%s/roompon-conf.json", run_dir);
	f = fopen(path, "w");
	if (f) {
		fputs(js, f);
		fclose(f);
	}
	host.conf_gen++;
}

static int call(const char *params)
{
	char req[4096];

	snprintf(req, sizeof(req),
		 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.mod.call\","
		 "\"module\":\"zte_oem\",\"params\":%s}", params);
	return zte_roompon_ipc(&host, req, strlen(req), resp, sizeof(resp));
}

/* the number after "key": in resp, -1 when absent */
static long num(const char *key)
{
	char k[64];
	const char *p;

	snprintf(k, sizeof(k), "\"%s\":", key);
	p = strstr(resp, k);
	return p ? strtol(p + strlen(k), NULL, 10) : -1;
}

/* A JSON Post as the G1615 sends it (type 1), answer read while pumping. */
static int post(const char *js)
{
	struct sockaddr_in src = { .sin_family = AF_INET }, dst = { .sin_family = AF_INET };
	uint8_t hdr[5];
	char ans[1024];
	size_t len = strlen(js), got = 0;
	uint64_t end;
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	inet_pton(AF_INET, "127.0.0.2", &src.sin_addr);
	inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
	dst.sin_port = htons(PORT);
	if (fd < 0 || bind(fd, (struct sockaddr *)&src, sizeof(src)) ||
	    connect(fd, (struct sockaddr *)&dst, sizeof(dst))) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	hdr[0] = (uint8_t)((len + 1) >> 24);
	hdr[1] = (uint8_t)((len + 1) >> 16);
	hdr[2] = (uint8_t)((len + 1) >> 8);
	hdr[3] = (uint8_t)(len + 1);
	hdr[4] = 1;
	if (write(fd, hdr, 5) != 5 || write(fd, js, len) != (ssize_t)len) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	end = now_ms() + 3000;
	while (now_ms() < end && got < 5) {
		ssize_t n;

		pump(20);
		n = read(fd, ans + got, sizeof(ans) - got);
		if (n > 0)
			got += (size_t)n;
	}
	close(fd);
	return got >= 5 ? 0 : -1;
}

static const char CAP[] =
	"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":\"ROOMPON_SLAVE_REPORT_CAP\","
	"\"MAC\":\"00:11:22:33:44:aa\",\"SlaveApiCapInStr\":[\"ID_FTTR_WANLEDSTATUS_MASTER_TO_SLAVE\","
	"\"ID_FTTR_MF_CMDREQ_M_TO_S\"],\"BinaryCmptlist\":[]}}";
static const char BR0[] =
	"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":\"ROOMPON_SLAVE_REPORT_BR0_ADDRESS\","
	"\"SN\":\"ZTEGFAKE0001\",\"BR0_Address\":\"127.0.0.2\",\"MAC\":\"0011223344AA\","
	"\"DeviceType\":\"G1615\",\"Manufacturer\":\"ZTE\",\"SoftwareVersion\":\"V3.0.6P2N3\"}}";
static const char STA[] =
	"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":\"ROOMPON_SLAVE_REPORT_STA_INFO\","
	"\"MAC\":\"a1a2a3a4a5a6\",\"Ifoffline\":\"false\",\"ParentMac\":\"0011223344aa\","
	"\"Interface\":\"wlan0\",\"PowerLevel\":\"-55\"}}";

static const char STA_OFF[] =
	"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":\"ROOMPON_SLAVE_REPORT_STA_INFO\","
	"\"MAC\":\"a1a2a3a4a5a6\",\"Ifoffline\":\"true\",\"ParentMac\":\"0011223344aa\"}}";

static const uint8_t SLAVE[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0xaa };

#define CONF(extra) "{\"enabled\":\"1\",\"listen_device\":\"\",\"listen_port\":\"33103\"," \
	"\"slave_port\":\"33102\",\"poll_interval\":\"0\",\"upgrade_port\":\"33180\"," \
	"\"mf_timeout\":\"2\"" extra "}"

static void t_gating(void)
{
	/* no file: off */
	host.fttr_master = true;
	pump(50);
	call("{\"op\":\"status\"}");
	CHECK(strstr(resp, "\"running\":false") && num("status") == 0);
	call("{\"op\":\"list\"}");
	CHECK(num("status") == 4);
	/* a config that does not say enabled: off */
	write_conf("{\"listen_device\":\"\",\"listen_port\":\"33103\"}");
	pump(50);
	call("{\"op\":\"status\"}");
	CHECK(strstr(resp, "\"running\":false") != NULL);
	/* on, but this unit is no FTTR master */
	host.fttr_master = false;
	write_conf(CONF(""));
	pump(50);
	call("{\"op\":\"status\"}");
	CHECK(strstr(resp, "\"running\":false") != NULL);
	/* require_fttr 0 */
	write_conf(CONF(",\"require_fttr\":\"0\""));
	pump(50);
	call("{\"op\":\"status\"}");
	CHECK(strstr(resp, "\"running\":true") && strstr(resp, "\"listening\":true"));
	host.fttr_master = true;
	write_conf(CONF(""));
	pump(50);
	call("{\"op\":\"status\"}");
	CHECK(strstr(resp, "\"running\":true") && num("port") == PORT);
	call("{\"op\":\"nosuch\"}");
	CHECK(num("status") == 3);
	call("{\"nop\":1}");
	CHECK(num("status") == 2);
}

/* one zmeshd loop round, nothing more */
static void round_once(void)
{
	struct pollfd p[64];
	int tmo = 50;
	size_t n = zte_roompon_fill_pollfds(p, 64, &tmo);

	if (poll(p, n, 50) <= 0)
		for (size_t i = 0; i < n; i++)
			p[i].revents = 0;
	host.now_ms = now_ms();
	zte_roompon_on_pollfds(&host, p, n);
}

/*
 * A LAN peer that keeps sending on 23003 gets a bounded share of each
 * zmeshd loop round; what it sent is still read in the rounds after.
 */
static void t_flood(void)
{
	struct sockaddr_in dst = { .sin_family = AF_INET };
	static char frame[1005];
	long before, after1, after;
	size_t flen = sizeof(frame) - 5, sent = 0;
	int fd = socket(AF_INET, SOCK_STREAM, 0), extra_rounds = 0;

	/* {"rpcMethod":"Get","pad":"xx..."}: a frame with nothing to answer */
	frame[0] = 0;
	frame[1] = 0;
	frame[2] = (char)((flen + 1) >> 8);
	frame[3] = (char)((flen + 1) & 0xff);
	frame[4] = 1;
	memset(frame + 5, 'x', flen);
	memcpy(frame + 5, "{\"rpcMethod\":\"Get\",\"pad\":\"", 26);
	memcpy(frame + 5 + flen - 2, "\"}", 2);
	inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
	dst.sin_port = htons(PORT);
	CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&dst, sizeof(dst)));
	if (fd < 0)
		return;
	pump(50);	/* accepted */
	call("{\"op\":\"status\"}");
	before = num("frames_in");
	fcntl(fd, F_SETFL, O_NONBLOCK);
	while (sent < 300) {
		ssize_t n = write(fd, frame, sizeof(frame));

		if (n != (ssize_t)sizeof(frame)) {
			/* a part went out: finish it once the module reads */
			size_t off = n > 0 ? (size_t)n : 0;

			if (n < 0 && errno != EAGAIN)
				break;
			while (off < sizeof(frame)) {
				round_once();
				extra_rounds++;
				n = write(fd, frame + off, sizeof(frame) - off);
				if (n > 0)
					off += (size_t)n;
			}
			sent++;
			break;
		}
		sent++;
	}
	round_once();
	call("{\"op\":\"status\"}");
	after1 = num("frames_in");
	pump(500);
	call("{\"op\":\"status\"}");
	after = num("frames_in");
	if (sent * sizeof(frame) > 80U * 1024U && !extra_rounds)
		CHECK(after1 - before < (long)sent);
	else
		printf("note: %zu frames queued, %d extra rounds: per-round bound not checked\n",
		       sent, extra_rounds);
	CHECK(after - before == (long)sent);
	close(fd);
	pump(50);
}

static void t_register_and_nodes(void)
{
	struct zmesh_action_ir act;
	struct zmesh_node_ir other;
	struct zmesh_node_ir *nd;

	CHECK(post(CAP) == 0);
	CHECK(post(BR0) == 0);
	CHECK(post(STA) == 0);
	call("{\"op\":\"list\"}");
	CHECK(num("status") == 0 && strstr(resp, "00:11:22:33:44:aa") &&
	      strstr(resp, "\"registered\":true"));

	/* management only: no node is made */
	host.mgmt_only = true;
	host.is_controller = false;
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 0);
	/* controller, MAC not admitted: no node either */
	host.mgmt_only = false;
	host.is_controller = true;
	admit = false;
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 0);
	/* not admitted: an existing zte_oem node of that MAC stays as it is */
	h_add(NULL, SLAVE, "zte_oem");
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 1 && nodes[0].serial_number[0] == 0 && !nodes[0].online);
	admit = true;
	/* a node of another module with the slave's MAC or address: untouched */
	snprintf(nodes[0].proto_id, sizeof(nodes[0].proto_id), "easymesh");
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 1 && nodes[0].serial_number[0] == 0 && !nodes[0].caps_mask &&
	      !nodes[0].online);
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_UNBIND;
	CHECK(zte_roompon_exec_action(&host, &nodes[0], &act) == ZMESH_ERR_UNSUPPORTED);
	memcpy(nodes[0].al_mac, "\x02\x00\x00\x00\x00\x02", 6);
	snprintf(nodes[0].mgmt_ip, sizeof(nodes[0].mgmt_ip), "127.0.0.2");
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 1 && nodes[0].serial_number[0] == 0 && !nodes[0].online);
	n_nodes = 0;
	n_clients = 0;
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 1);
	nd = h_find(NULL, SLAVE);
	CHECK(nd && !strcmp(nd->proto_id, "zte_oem") && !strcmp(nd->serial_number, "ZTEGFAKE0001") &&
	      !strcmp(nd->model, "G1615") && !strcmp(nd->mgmt_ip, "127.0.0.2") &&
	      !(nd->caps_mask & (ZMESH_CAP_REBOOT | ZMESH_CAP_UPGRADE |
				 ZMESH_CAP_RADIO_OVERRIDE)) && nd->online);
	CHECK(n_clients == 1);
	if (!nd)
		return;

	/* exec_action table */
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_REBOOT;
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_AUTH);
	act.kind = ZMESH_ACT_LED_ON;
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_UNSUPPORTED);
	act.kind = ZMESH_ACT_WIRELESS_SYNC;
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_UNSUPPORTED);
	act.kind = ZMESH_ACT_STEER;
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_UNSUPPORTED);
	act.kind = ZMESH_ACT_RADIO_CFG;
	act.band = 1;
	act.channel = 36;
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_UNSUPPORTED);
	memset(&other, 0, sizeof(other));
	memcpy(other.al_mac, "\x02\x00\x00\x00\x00\x01", 6);
	act.kind = ZMESH_ACT_REBOOT;
	CHECK(zte_roompon_exec_action(&host, &other, &act) == ZMESH_ERR_UNSUPPORTED);

	/* allow_mf_set: RADIO_CFG becomes an MF set, caps show it */
	write_conf(CONF(",\"allow_mf_set\":\"1\""));
	pump(50);
	CHECK(post(CAP) == 0 && post(BR0) == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	nd = h_find(NULL, SLAVE);
	CHECK(nd && (nd->caps_mask & ZMESH_CAP_RADIO_OVERRIDE));
	if (!nd)
		return;
	act.kind = ZMESH_ACT_RADIO_CFG;
	snprintf(act.htmode, sizeof(act.htmode), "HE80");
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_OK);
	snprintf(act.htmode, sizeof(act.htmode), "HE33");
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_INVAL);
	act.kind = ZMESH_ACT_TXPOWER;
	act.htmode[0] = 0;
	snprintf(act.power_level, sizeof(act.power_level), "middle");
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_OK);
	pump(200);
}

/*
 * A station is reported to its node once per STA_INFO, not every tick: a
 * repeated report takes it from the AP it moved to (zmeshd deauthenticates
 * it there). It is dropped when it leaves or the slave goes silent.
 */
static void t_station_edges(void)
{
	int i;

	admit = true;
	n_clients = n_drops = n_prunes = 0;
	CHECK(post(STA) == 0);
	for (i = 0; i < 5; i++)
		zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_clients == 1 && n_drops == 0);
	CHECK(post(STA) == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_clients == 2);
	CHECK(post(STA_OFF) == 0);
	for (i = 0; i < 3; i++)
		zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_clients == 2 && n_drops == 1);
	/* the node is new to zmeshd: its stations are reported again, once */
	CHECK(post(STA) == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	n_nodes = 0;
	n_clients = 0;
	for (i = 0; i < 3; i++)
		zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_nodes == 1 && n_clients == 1);

	/* silent slave: its clients go, and do not come back by themselves */
	write_conf(CONF(",\"offline_timeout\":\"10\""));
	pump(50);
	CHECK(post(STA) == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	pump(11500);	/* 10 s is the shortest it takes */
	n_clients = n_prunes = 0;
	for (i = 0; i < 3; i++)
		zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_prunes == 1 && n_clients == 0);
	call("{\"op\":\"list\"}");
	CHECK(num("clients") == 0);
	write_conf(CONF(""));
	pump(50);
	CHECK(post(CAP) == 0 && post(BR0) == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_clients == 0);
}

/* Event 15 takes the place of STA_INFO after our link info (event 14) */
static int post_sta_event(const char *js)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT) }, b = a;
	size_t len = strlen(js);
	uint8_t f[2048];
	uint32_t v = htonl((uint32_t)(len + 11));
	int fd = socket(AF_INET, SOCK_STREAM, 0), ok;

	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	inet_pton(AF_INET, "127.0.0.2", &b.sin_addr);
	b.sin_port = 0;
	memcpy(f, &v, 4);
	f[4] = 2;
	memcpy(f + 5, SLAVE, 6);
	v = htonl(15);
	memcpy(f + 11, &v, 4);
	memcpy(f + 15, js, len);
	ok = fd >= 0 && !bind(fd, (struct sockaddr *)&b, sizeof(b)) &&
	     !connect(fd, (struct sockaddr *)&a, sizeof(a)) &&
	     write(fd, f, len + 15) == (ssize_t)(len + 15);
	pump(200);
	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

static void t_station_event(void)
{
	n_reports = n_drops = 0;
	/* the list after event 14: a wired and a Wi-Fi station, both long there */
	CHECK(post_sta_event("{\"StaList\":[{\"Mac\":\"a1:a2:a3:a4:a5:c1\",\"UpNegRate\":\"1000\","
			     "\"DownNegRate\":\"1000\",\"DT\":\"900\",\"IF\":\"eth1\",\"Active\":\"1\"},"
			     "{\"Mac\":\"a1:a2:a3:a4:a5:c2\",\"DT\":\"900\",\"IF\":\"wlan4\","
			     "\"Active\":\"1\"}],\"PMac\":\"00:11:22:33:44:aa\",\"Ver\":\"1\"}") == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	call("{\"op\":\"list\"}");
	CHECK(num("clients") == 2);
	CHECK(n_reports == 1 && n_drops == 0);
	/* a join, then a leave */
	CHECK(post_sta_event("{\"StaList\":[{\"Mac\":\"a1:a2:a3:a4:a5:c3\",\"DT\":\"0\","
			     "\"IF\":\"wlan4\",\"Active\":\"1\"}],\"PMac\":\"00:11:22:33:44:aa\","
			     "\"Ver\":\"1\"}") == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_reports == 2 && n_drops == 0);
	CHECK(post_sta_event("{\"StaList\":[{\"Mac\":\"a1:a2:a3:a4:a5:c3\",\"IF\":\"\","
			     "\"Active\":\"0\"}],\"PMac\":\"00:11:22:33:44:aa\",\"Ver\":\"1\"}") == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	CHECK(n_reports == 2 && n_drops == 1);
	call("{\"op\":\"list\"}");
	CHECK(num("clients") == 2);
	/* malformed ones change nothing */
	CHECK(post_sta_event("{\"StaList\":[1,{\"Mac\":5},{\"Mac\":\"x\",\"Active\":\"1\"}]}") == 0);
	CHECK(post_sta_event("{\"StaList\":{}}") == 0);
	call("{\"op\":\"list\"}");
	CHECK(num("clients") == 2);
	/* leave no station behind for the next tests */
	CHECK(post_sta_event("{\"StaList\":[{\"Mac\":\"a1:a2:a3:a4:a5:c1\",\"Active\":\"0\"},"
			     "{\"Mac\":\"a1:a2:a3:a4:a5:c2\",\"Active\":\"0\"}]}") == 0);
	zte_roompon_tick(&host, nodes, n_nodes);
	call("{\"op\":\"list\"}");
	CHECK(num("clients") == 0 && n_drops == 3);
}

/* No image is streamed to a slave that does not tell its model */
static void t_upgrade_model(void)
{
	static const char up[] = "{\"op\":\"upgrade\",\"mac\":\"00:11:22:33:44:aa\","
				 "\"path\":\"/nonexistent\",\"confirm\":\"upgrade\"}";

	CHECK(post("{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":"
		   "\"ROOMPON_SLAVE_REPORT_BR0_ADDRESS\",\"SN\":\"ZTEGFAKE0001\","
		   "\"BR0_Address\":\"127.0.0.2\",\"MAC\":\"0011223344AA\"}}") == 0);
	call(up);
	CHECK(num("status") != 0 && strstr(resp, "did not tell its model"));
	CHECK(post(BR0) == 0);
	call(up);
	CHECK(num("status") != 0 && !strstr(resp, "did not tell its model"));
}

/* 23003 has no authentication: reports far past the stock size are not kept */
static void t_oversized(void)
{
	char *js = malloc(200000), *p = js;
	int i;

	if (!js)
		return;
	p += sprintf(p, "{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":"
		     "\"ROOMPON_SLAVE_REPORT_STA_INFO\",\"MAC\":\"a1a2a3a4a5b0\","
		     "\"ParentMac\":\"0011223344aa\",\"x\":[");
	for (i = 0; i < 40; i++)
		p += sprintf(p, "[],");
	sprintf(p, "[]]}}");
	CHECK(post(js) == 0);
	call("{\"op\":\"list\"}");
	CHECK(num("clients") == 0);
	p = js + sprintf(js, "{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":"
			 "\"ROOMPON_SLAVE_REPORT_BR0_ADDRESS\",\"MAC\":\"001122334499\",\"x\":[");
	for (i = 0; i < 2000; i++)
		p += sprintf(p, "{},");
	sprintf(p, "{}]}}");
	(void)post(js);
	call("{\"op\":\"list\"}");
	CHECK(num("status") == 0 && !strstr(resp, "00:11:22:33:44:99"));
	free(js);
}

static void t_tickets(void)
{
	long tk[20];
	int i, done = 0;
	uint64_t end;

	/* a call that waits for the slave returns a ticket at once */
	call("{\"op\":\"sfu_info\",\"mac\":\"00:11:22:33:44:aa\"}");
	tk[0] = num("ticket");
	CHECK(num("status") == 0 && tk[0] > 0);
	call("{\"op\":\"result\",\"ticket\":0}");
	CHECK(num("status") == 4);
	/* the mock slave port takes the frame and never answers: MF times out */
	end = now_ms() + 20000;
	while (now_ms() < end) {
		char p[64];

		pump(100);
		snprintf(p, sizeof(p), "{\"op\":\"result\",\"ticket\":%ld}", tk[0]);
		call(p);
		if (!strstr(resp, "\"pending\":true")) {
			done = 1;
			break;
		}
	}
	CHECK(done && num("status") == 0 && strstr(resp, "\"data\":{") &&
	      strstr(resp, "\"ok\":false"));
	{
		char p[64];

		snprintf(p, sizeof(p), "{\"op\":\"result\",\"ticket\":%ld}", tk[0]);
		call(p);
		CHECK(num("status") == 4);	/* fetched once */
	}
	/* at most 16 calls wait at once */
	for (i = 0; i < 17; i++) {
		call("{\"op\":\"sfu_info\",\"mac\":\"00:11:22:33:44:aa\"}");
		tk[i] = num("ticket");
	}
	CHECK(tk[15] > 0 && tk[16] == -1 && num("status") == 9);
	/* reboot needs its confirm */
	call("{\"op\":\"reboot\",\"mac\":\"00:11:22:33:44:aa\"}");
	CHECK(num("status") != 0 && num("ticket") == -1);
	/* stopping answers the waiting calls */
	write_conf("{\"enabled\":\"0\"}");
	pump(50);
	{
		char p[64];

		snprintf(p, sizeof(p), "{\"op\":\"result\",\"ticket\":%ld}", tk[3]);
		call(p);
		CHECK(num("status") == 0 && strstr(resp, "\"ok\":false"));
	}
	call("{\"op\":\"status\"}");
	CHECK(strstr(resp, "\"running\":false") && strstr(resp, "\"listening\":false"));
}

static void t_unbind(void)
{
	struct zmesh_action_ir act;
	struct zmesh_node_ir *nd;

	write_conf(CONF(""));
	pump(50);
	nd = h_find(NULL, SLAVE);
	zte_roompon_tick(&host, nodes, n_nodes);
	call("{\"op\":\"list\"}");
	CHECK(nd && strstr(resp, "00:11:22:33:44:aa"));	/* state file kept it */
	if (!nd)
		return;
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_UNBIND;
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_OK);
	call("{\"op\":\"list\"}");
	CHECK(!strstr(resp, "00:11:22:33:44:aa"));
	CHECK(zte_roompon_exec_action(&host, nd, &act) == ZMESH_ERR_UNSUPPORTED);
}

static void t_state_mode(void)
{
	char path[200];
	struct stat sb;

	snprintf(path, sizeof(path), "%s/roompon.json", run_dir);
	CHECK(!stat(path, &sb) && (sb.st_mode & 0777) == 0600);
}

/*
 * Reads what the module sends to the slave's 23002 for up to ms (0 = only
 * what waits there) and counts the Mesh settings (event 11); *last is the
 * last one. Stops 7 s (more than a health round) after the first.
 */
static int mesh_rx(int sfd, int ms, int *last)
{
	uint64_t end = now_ms() + (uint64_t)ms;
	int got = 0;

	fcntl(sfd, F_SETFL, O_NONBLOCK);
	for (;;) {
		static uint8_t f[4096];
		uint64_t stop = now_ms() + 2000;
		size_t len = 0;
		int fd = accept(sfd, NULL, NULL);

		if (fd < 0) {
			if (now_ms() >= end)
				return got;
			pump(20);
			continue;
		}
		fcntl(fd, F_SETFL, O_NONBLOCK);
		while (now_ms() < stop && len < sizeof(f)) {
			ssize_t n = read(fd, f + len, sizeof(f) - len);

			if (n > 0)
				len += (size_t)n;
			else if (!n || errno != EAGAIN)
				break;
			if (len >= 5 && len >= 4U + (((size_t)f[2] << 8) | f[3]))
				break;
			if (n < 0)
				pump(10);
		}
		close(fd);
		/* 5 B frame header, 4 B event, 672 B body: name@28, enable@124 */
		if (len == 5 + 4 + 672 + 2 && f[8] == 11 && !memcmp(f + 9 + 28, "OBJ_MESHCFG_ID", 15)) {
			*last = f[9 + 124];
			if (!got++ && now_ms() + 7000 < end)
				end = now_ms() + 7000;
		}
	}
}

/* zmeshd restarts with Mesh on or off */
static void restart_mesh(int sfd, bool on)
{
	int v;

	zte_roompon_shutdown();
	(void)mesh_rx(sfd, 0, &v);
	host.mesh_enabled = on;
	host.mgmt_only = !on;
	pump(50);
}

/* "mesh_given" in the state file, -1 = none; drop: rewrite it without */
static int state_mesh(bool drop)
{
	static char js[8192];
	char path[200], *p;
	int v = -1;
	size_t n;
	FILE *f;

	snprintf(path, sizeof(path), "%s/roompon.json", run_dir);
	f = fopen(path, "r");
	if (!f)
		return -2;
	n = fread(js, 1, sizeof(js) - 1, f);
	fclose(f);
	js[n] = '\0';
	p = strstr(js, "\"mesh_given\":");
	if (!p)
		return -1;
	v = atoi(p + 13);
	if (drop) {
		memmove(p, p + 15, strlen(p + 15) + 1);	/* with value and comma */
		f = fopen(path, "w");
		if (f) {
			fputs(js, f);
			fclose(f);
		}
	}
	return v;
}

static int slave_port(void);

/*
 * The Mesh switch restarts zmeshd and the slave does not register again: it
 * is sent the changed setting once, on as well as off, and nothing when it
 * already has it.
 */
static void t_mesh_switch(int *sfd)
{
	static const char cap[] =
		"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":\"ROOMPON_SLAVE_REPORT_CAP\","
		"\"MAC\":\"00:11:22:33:44:aa\",\"SlaveApiCapInStr\":["
		"\"ID_FTTR_WEB_MASTER_SYNCHRONIZE_SLAVE\"],\"BinaryCmptlist\":[]}}";
	int v = -1;

	restart_mesh(*sfd, false);
	/* not registered (REPORT_CAP only): nothing */
	CHECK(post(cap) == 0);
	CHECK(mesh_rx(*sfd, 16000, &v) == 0);
	/* registration with Mesh off */
	CHECK(post(BR0) == 0);
	CHECK(mesh_rx(*sfd, 8000, &v) == 1 && v == 0);
	CHECK(state_mesh(false) == 0);
	/* on: sent once, not in the first seconds */
	restart_mesh(*sfd, true);
	CHECK(mesh_rx(*sfd, 7000, &v) == 0);
	CHECK(mesh_rx(*sfd, 12000, &v) == 1 && v == 1);
	CHECK(state_mesh(false) == 1);
	/* a restart that changes nothing */
	restart_mesh(*sfd, true);
	CHECK(mesh_rx(*sfd, 16000, &v) == 0);
	/* state file of an older version: unknown, sent once */
	zte_roompon_shutdown();
	CHECK(state_mesh(true) == 1 && state_mesh(false) == -1);
	restart_mesh(*sfd, true);
	CHECK(mesh_rx(*sfd, 18000, &v) == 1 && v == 1);
	CHECK(state_mesh(false) == 1);
	/* off while the slave is away: not taken as given, sent when it talks */
	close(*sfd);
	zte_roompon_shutdown();
	host.mesh_enabled = false;
	host.mgmt_only = true;
	pump(17000);
	CHECK(state_mesh(false) == 1);
	*sfd = slave_port();
	CHECK(*sfd >= 0);
	CHECK(mesh_rx(*sfd, 7000, &v) == 0);
	CHECK(post(STA) == 0);
	CHECK(mesh_rx(*sfd, 12000, &v) == 1 && v == 0);
	CHECK(state_mesh(false) == 0);
	/* on while it is away, back without a word (poll off): within a minute */
	close(*sfd);
	zte_roompon_shutdown();
	host.mesh_enabled = true;
	host.mgmt_only = false;
	pump(17000);
	CHECK(state_mesh(false) == 0);
	*sfd = slave_port();
	CHECK(*sfd >= 0);
	CHECK(mesh_rx(*sfd, 75000, &v) == 1 && v == 1);
	CHECK(state_mesh(false) == 1);
	/* the slave does not take Mesh settings: not sent, not remembered */
	CHECK(post(CAP) == 0 && post(BR0) == 0);
	restart_mesh(*sfd, true);
	CHECK(mesh_rx(*sfd, 16000, &v) == 0);
	CHECK(state_mesh(false) == -1);
}

/* the slave's 23002: the kernel completes the connections, nobody reads */
static int slave_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(33102) };
	int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);

	inet_pton(AF_INET, "127.0.0.2", &a.sin_addr);
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 128))
		return -1;
	return fd;
}

int main(void)
{
	char tmpl[] = "/tmp/rp-mod-XXXXXX";
	int sfd = slave_port();

	if (sfd < 0 || !mkdtemp(tmpl))
		return 1;
	snprintf(run_dir, sizeof(run_dir), "%s", tmpl);
	host.run_dir = run_dir;
	host.find_node = h_find;
	host.find_or_add_node = h_add;
	host.peer_admitted = h_admitted;
	host.report_client = h_client;
	host.drop_client = h_drop;
	host.prune_node_clients = h_prune;
	host.mgmt_only = true;
	host.now_ms = now_ms();

	t_gating();
	t_flood();
	t_register_and_nodes();
	t_state_mode();
	t_station_edges();
	t_station_event();
	t_upgrade_model();
	t_oversized();
	t_tickets();
	t_unbind();
	t_mesh_switch(&sfd);
	zte_roompon_shutdown();
	printf("test_zte_roompon_mod: %d passed, %d failed\n", passes, fails);
	if (!fails)
		printf("PASS test_zte_roompon_mod\n");
	return fails ? 1 : 0;
}
