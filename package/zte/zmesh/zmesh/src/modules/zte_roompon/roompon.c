// SPDX-License-Identifier: GPL-2.0-only
/*
 * RoomPON in the zte_oem zmeshd-ir module: master side of RoomPON, the ZTE
 * FTTR master/slave protocol over IP, so that stock ZTE FTTR slaves (G1615
 * and family) behind a ZWRT FTTR master register and can be managed as
 * behind a stock ZTE master.
 *
 * The protocol has no authentication, and a registration is not checked
 * against the fibre side: any host on listen_device can register as a
 * slave, as on a stock master. A slave becomes a zmesh node only when the
 * host admits its MAC (node_of).
 *
 * Stock-derived (addresses: G7615AV5 V3.0.6P3N3 master, G1615 V3.0.6P3N4
 * slave, unless noted):
 *  - TCP listener 23003 bound to the LAN bridge (AV5 lmCreateSocketListen,
 *    fttr_lm_mgr.c:202, SO_BINDTODEVICE "br0"); up to 18 sessions, the
 *    oldest closed first (LmTcpAcceptSession 0x189f8).
 *  - JSON Post handling and answers for ROOMPON_SLAVE_REPORT_CAP (0x142bc),
 *    ROOMPON_SLAVE_REPORT_BR0_ADDRESS (0x21dc0), ROOMPON_SLAVE_REPORT_STA_INFO
 *    (0x1a1c0).
 *  - Registration pushes after BR0_ADDRESS (FTTR_reg_event_deal_with 0x15d44):
 *    11 mesh config, 5 WAN LED, 13 master OUI+SN, 14 link info.
 *  - A changed Mesh switch goes out as event 11 alone, once, to the slaves
 *    that are registered (FTTR_Proccmd_webinfo_Master_Push 0x15798).
 *  - Master -> slave: one TCP connection to <BR0_Address>:23002 per message
 *    (fttr_connect_server 0x1df74, FTTR_Binary_Msg_Send 0x1f458).
 *  - Management: MF JSON in event 31, answers in event 32, upgrade result in
 *    event 33, alarms in event 30 (mf_mqtt RoomPon_Mqtt_Msg_Action_OneSlave
 *    0x55878, G1615 mf_slave_exec_cmd_req 0x29224).
 *  - Management, second channel: ZSCP JSON in event 17, answers in event 16
 *    (G1615 /bin/fttr zscp_slave_recv_cmd_req sub_29D60, op table off_6AE58;
 *    AV5 mqttd zscp_mqtt_msgrecv 0x64034 / zscp_exec_manage_oper_resp
 *    0x645c8), handled inside the slave's fttr. ZSCP alarms come in event
 *    12 (G1615 zscp_notify_slave_event), ZSCP performance data in event 44
 *    on request (G1615 zxscp_gpb_Pd_Msg_Proc).
 * Own design (marked where used): the zmesh.mod.call API, the periodic
 * GET_SFU_INFO poll, the one-shot HTTP server for SET_SFU_UPGRADE images,
 * the image header guard, the per-command routing: MF first, ZSCP for what
 * MF lacks and as the fallback when an MF call fails.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <strings.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <json-c/json.h>

#include "zmesh_mod_abi.h"
#include "rp_bb.h"
#include "rp_ev.h"
#include "rp_list.h"
#include "rp_proto.h"
#include "zte_roompon.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#define RP_MAX_CONN		18	/* stock "fttr max socket links" */
#define RP_MAX_SLAVES		32
#define RP_CONN_IDLE_MS		15000
#define RP_MAX_ALARMS		32	/* alarm history per slave */
#define RP_MAX_UPLINK_PON	4	/* uplink_pon reasons per slave */
#define RP_MAX_PERF		40	/* perf samples per slave (field ids) */
#define RP_MAX_RAW_EVENT	4096
/*
 * After an accepted reboot (own design): the G1615 still answers for some
 * 7 s and registers again after 77 to 85 s.
 */
#define RP_REBOOT_GRACE_S	15	/* frames in this time do not mean it is back */
#define RP_REBOOT_MAX_S		120	/* not back by then: ask it once */
#define RP_MAX_PUSHES		16
/* Caps against a peer that floods or never reads (own design) */
#define RP_MAX_STA		256	/* STA_INFO entries per slave */
#define RP_MAX_STA_EV		(2 * RP_MAX_STA)	/* station changes not bridged yet */
#define RP_MAX_OUTQ		64	/* queued sends per slave */
/*
 * What is kept of a report, as json_weight() counts it. 23003 has no
 * authentication and a frame inflates to 256 KB, of which json-c makes many
 * times that (own design). The stock reports are far below.
 */
#define RP_KEEP_REPORT		(32U * 1024U)	/* BR0_ADDRESS, capability lists */
#define RP_KEEP_STA		(6U * 1024U)
#define RP_KEEP_ALARM		(8U * 1024U)
#define RP_KEEP_ANSWER		(64U * 1024U)	/* device info, upgrade answer */
#define RP_MAX_WBUF		65536	/* unsent answer bytes per connection */
/*
 * Sends to slaves under way at once (one per slave, at most this many in
 * all): with the listener, 18 sessions and the image server it keeps the
 * module inside the poll entries zmeshd gives it (own design).
 */
#define RP_MAX_OUT_ACTIVE	16
/*
 * Work per poll round on 23003 (own design): bytes read from one session
 * and sessions accepted, so a LAN peer cannot hold the zmeshd loop.
 */
#define RP_CONN_READ_BUDGET	(64U * 1024U)
#define RP_ACCEPT_BUDGET	8

/*
 * Call status, numbered as the ubus status codes (UBUS_STATUS_*).
 */
enum {
	RP_ST_OK = 0,
	RP_ST_INVALID_COMMAND = 1,
	RP_ST_INVALID_ARGUMENT = 2,
	RP_ST_METHOD_NOT_FOUND = 3,
	RP_ST_NOT_FOUND = 4,
	RP_ST_NO_DATA = 5,
	RP_ST_PERMISSION_DENIED = 6,
	RP_ST_TIMEOUT = 7,
	RP_ST_NOT_SUPPORTED = 8,
	RP_ST_UNKNOWN_ERROR = 9,
};

/*
 * One zmesh.mod.call. Calls that wait for the slave get a ticket at once;
 * the answer is fetched with op "result" (zmeshd IPC is synchronous).
 */
struct rp_call {
	char *reply;		/* immediate answer (JSON text), NULL = none */
	unsigned int ticket;	/* deferred: the answer comes under this ticket */
};

static int rp_reply(struct rp_call *ctx, json_object *head);

/* ------------------------------------------------------------------ */
/* configuration                                                       */

struct rp_push {
	uint32_t event;
	uint8_t *body;
	size_t len;
};

static struct rp_cfg {
	bool enabled;
	bool require_fttr;	/* run only on an FTTR master */
	char listen_device[IFNAMSIZ];
	int listen_port;
	int slave_port;
	int debug;
	int mesh_enable;	/* -1 = follow the zmesh controller (on or off) */
	bool push_meshcfg;
	bool push_wanled;
	bool push_ouisn;
	bool push_linkinfo;
	char oui[16];
	char sn[65];
	int poll_interval;	/* s, 0 = off (own design) */
	int offline_timeout;	/* s without any frame from a slave, 0 = off */
	int mf_timeout;		/* s */
	int force_channel;	/* debug: FORCE_OFF, FORCE_MF or FORCE_ZSCP */
	int zscp_timeout;	/* s; stock master gives up after > 7 s */
	int out_read_ms;
	bool allow_wifi_set;
	bool allow_mf_set;
	bool allow_reset;
	int upgrade_port;
	char upgrade_model[32];
	uint8_t master_cap[RP_EV_MAX];
	size_t n_master_cap;
	uint8_t binary_cmpt[RP_EV_MAX];
	size_t n_binary_cmpt;
	struct rp_push extra[RP_MAX_PUSHES];
	size_t n_extra;
} cfg;

/* Slave table kept across zmeshd restarts (own design, see state_save). */
static char state_path[200];

/* ------------------------------------------------------------------ */
/* state                                                               */

struct rp_slave;

/* Channel of a management request. */
enum { CH_MF = 1, CH_ZSCP, CH_PERF };
/* Debug override of the per-command routing (own design). */
enum { FORCE_OFF, FORCE_MF, FORCE_ZSCP };
/* What a pending request waits for. */
enum { K_CALL, K_UPGRADE };

struct rp_out {
	struct list_head list;
	struct rp_slave *s;
	uint32_t event;
	unsigned int tag;	/* pending request it carries, 0 = none */
	int mesh;		/* Mesh setting it carries (event 11), -1 = none */
	uint8_t *buf;
	size_t len, off;
	struct rp_fd fd;
	struct rp_tmo tmo;
	uint8_t *rbuf;
	size_t rlen;
	int state;		/* 0 queued, 1 connecting/sending, 2 reading */
};

struct rp_slave {
	struct list_head list;
	uint8_t mac[6];
	char mac_str[24];	/* as reported, used in MF "MAC" */
	struct in_addr ip;	/* BR0_Address */
	struct in_addr peer;	/* last TCP peer */
	struct in_addr local;	/* our address towards it */
	/*
	 * BR0_ADDRESS for this MAC from another address while the slave is
	 * still up at s->peer: taken over only once a send to s->ip fails
	 * (own design, see slave_held)
	 */
	struct in_addr pending_ip;
	json_object *pending_br0;
	json_object *cap_slave;
	json_object *cap_bin;
	json_object *br0;
	json_object *sta;	/* station MAC -> last report */
	json_object *sta_ev;	/* station MAC -> joined (true) or left, for the node */
	bool sta_lost;		/* the station list is void: drop its clients */
	json_object *sfu_info;	/* FSUList of MF GET_SFU_INFO or ZSCP GET_FSU_INFO */
	json_object *alarms;	/* history: event 30 and 12 bodies, newest last */
	json_object *alarms_active; /* ZSCP alarm name -> raised entry */
	json_object *uplink_pon; /* event 30 AP_UPLINK_PON_EXCEPTION: reason -> last */
	json_object *perf;	/* event 44: field id -> last sample */
	json_object *upgrade;
	json_object *events;	/* id -> last raw body */
	time_t first_seen, reg_time, last_out_ok, last_push;
	time_t last_rx;		/* monotonic s of the last frame from it, 0 = none */
	time_t reg_mono;	/* monotonic s of the registration, 0 = unknown */
	bool registered;
	bool online;
	time_t reboot_at;	/* monotonic s of an accepted reboot, 0 = none or back */
	bool rejoin;		/* REPORT_CAP came: the next BR0 report registers anew */
	int out_fail;
	int mesh_given;		/* Mesh setting it was last given, -1 = unknown */
	struct list_head outq;
	struct rp_out *active;
	bool in_next;		/* out_next is running for this slave */
	struct rp_tmo reg_timer;
	/* zmesh node it annotates, refreshed every tick (own design) */
	uint8_t node_al[6];
	bool has_node;
};

struct rp_conn {
	struct list_head list;
	struct rp_fd fd;
	struct rp_tmo idle;
	struct in_addr peer, local;
	uint8_t *buf;
	size_t len, cap;
	uint8_t *wbuf;
	size_t wlen, woff;
	size_t pad_expect;	/* trailing NULs from stock PA_JSON_Sender_to_PlugC */
	bool pad_active;
	time_t start;
};

/*
 * A management request waiting for its answer. An MF call that has a ZSCP
 * form carries it (zcmd/zkv); when MF fails it goes out again over ZSCP
 * for the same caller (own design).
 */
struct rp_mf {
	struct list_head list;
	unsigned int ticket;	/* the caller's ticket when deferred */
	struct rp_tmo tmo;
	uint8_t mac[6];
	int proto;		/* CH_MF, CH_ZSCP or CH_PERF */
	int kind;		/* K_CALL or K_UPGRADE */
	bool deferred;		/* a caller waits on a ticket (else internal) */
	bool sent;		/* the request reached the slave's 23002 */
	bool send_failed;	/* it could not be delivered */
	bool is_set;		/* changes the slave: no retry after a timeout */
	bool maybe_done;	/* a timeout does not prove it failed (reboot) */
	unsigned int tag;
	char id[16];		/* ZSCP top-level "id" */
	char seq[12];
	char cmd[48];
	json_object *mfp;	/* MF fields (object of strings) */
	char zcmd[48];		/* ZSCP fallback CmdType, "" = none */
	json_object *zkv;	/* ZSCP fields (object of strings) */
	json_object *mf_try;	/* the failed MF attempt, once it fell back */
	bool mf_partial;	/* that MF attempt answered a partial STA list */
};

static LIST_HEAD(slaves);
static LIST_HEAD(conns);
static LIST_HEAD(mf_pending);
static int n_conns, n_slaves;
static struct rp_fd listen_fd = { .fd = -1 };
static struct rp_bb bb;
static uint16_t bin_seq;
static unsigned int mf_seq, zscp_seq, pend_tag;
static struct rp_tmo wanled_timer, poll_timer, health_timer;
static bool rp_running;		/* listener open, timers set (own design) */
static int n_out_active;
static unsigned long stat_frames_in, stat_frames_bad, stat_out_ok, stat_out_fail;

/* upgrade server (own design) */
static struct {
	struct rp_fd lfd;
	int img;		/* the image as checked by upg_start, -1 = none */
	char path[256];
	char token[33];
	struct in_addr allow;
	time_t expires;		/* monotonic s */
	off_t size;
	pid_t kids[2];		/* image streams at once (own design) */
} upg = { .lfd = { .fd = -1 }, .img = -1 };

static void rp_log(int prio, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

/*
 * syslog with its levels; prefixed, since the lines come from zmeshd.
 * ZMESH_LOG_STDERR=1 copies them to stderr.
 */
static void rp_log(int prio, const char *fmt, ...)
{
	char line[1024];
	va_list ap;

	if (prio == LOG_DEBUG && !cfg.debug)
		return;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	syslog(prio, "roompon: %s", line);
}

/* Frames are logged as they are, keys and passwords included. */
static void rp_log_json(const char *what, const char *mac, const char *js)
{
	if (!cfg.debug || !js)
		return;
	syslog(LOG_DEBUG, "roompon: %s %s: %.900s", what, mac ? mac : "-", js);
}

static void rp_log_hex(const char *what, const uint8_t *p, size_t len)
{
	char line[3 * 32 + 1];
	size_t i, o;

	if (cfg.debug < 2)
		return;
	for (o = 0; o < len && o < 512; o += 32) {
		size_t n = 0;

		for (i = o; i < len && i < o + 32; i++)
			n += snprintf(line + n, sizeof(line) - n, "%02x ", p[i]);
		syslog(LOG_DEBUG, "roompon: %s +%04zx: %s", what, o, line);
	}
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */

/* Monotonic seconds: timeouts must not follow wall clock jumps (NTP). */
static time_t mono(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + 1;
}

static int set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL);

	return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static const char *jstr(json_object *o, const char *key)
{
	json_object *v;

	if (!o || !json_object_object_get_ex(o, key, &v))
		return NULL;
	if (!json_object_is_type(v, json_type_string))
		return NULL;
	return json_object_get_string(v);
}

static void jset(json_object **slot, json_object *val)
{
	if (*slot)
		json_object_put(*slot);
	*slot = val;
}

/*
 * Roughly the memory a parsed value takes, counted up to max (an empty
 * array is two bytes of text and some 350 in json-c).
 */
static size_t json_weight(json_object *o, size_t max)
{
	size_t w = 80, i, n;

	switch (json_object_get_type(o)) {
	case json_type_string:
		return w + (size_t)json_object_get_string_len(o);
	case json_type_array:
		w += 320;
		n = json_object_array_length(o);
		for (i = 0; i < n && w <= max; i++)
			w += 8 + json_weight(json_object_array_get_idx(o, i), max - w);
		return w;
	case json_type_object:
		w += 800;
		json_object_object_foreach(o, k, v) {
			w += 64 + strlen(k);
			if (w > max)
				break;
			w += json_weight(v, max - w);
			if (w > max)
				break;
		}
		return w;
	default:
		return w;
	}
}

static bool json_fits(json_object *o, size_t max)
{
	return json_weight(o, max) <= max;
}

static bool cap_has(json_object *arr, unsigned int id)
{
	const char *name = rp_event_name(id);
	size_t i, n;

	if (!arr || !name || !json_object_is_type(arr, json_type_array))
		return false;
	n = json_object_array_length(arr);
	for (i = 0; i < n; i++) {
		const char *s = json_object_get_string(json_object_array_get_idx(arr, i));

		if (s && rp_event_by_name(s) == (int)id)
			return true;
	}
	return false;
}

/* The slave sends MF answers only when it supports them; unknown caps = try. */
static bool slave_supports(struct rp_slave *s, unsigned int id)
{
	if (!s->cap_slave)
		return true;
	return cap_has(s->cap_slave, id);
}

/* BR0 report CpeRegionCode (a JSON string on the G1615), -1 if absent. */
static int slave_region(const struct rp_slave *s)
{
	json_object *v;
	const char *str;

	if (!s->br0 || !json_object_object_get_ex(s->br0, "CpeRegionCode", &v))
		return -1;
	if (json_object_is_type(v, json_type_int))
		return json_object_get_int(v);
	if (!json_object_is_type(v, json_type_string))
		return -1;
	str = json_object_get_string(v);
	while (*str == ' ')
		str++;
	if (*str < '0' || *str > '9')
		return -1;
	return atoi(str);
}

static void read_mac_str(const char *mac_in, char *out, size_t outlen)
{
	snprintf(out, outlen, "%s", mac_in ? mac_in : "");
}

static int local_ipv4(const char *ifname, struct in_addr *out)
{
	struct ifaddrs *ifa, *i;
	int ret = -1;

	if (getifaddrs(&ifa))
		return -1;
	for (i = ifa; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
			continue;
		if (ifname && *ifname && strcmp(i->ifa_name, ifname))
			continue;
		*out = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
		ret = 0;
		break;
	}
	freeifaddrs(ifa);
	return ret;
}

static void master_mac(uint8_t mac[6])
{
	char path[96], buf[32];
	FILE *f;

	memset(mac, 0, 6);
	snprintf(path, sizeof(path), "/sys/class/net/%s/address",
		 cfg.listen_device[0] ? cfg.listen_device : "br-lan");
	f = fopen(path, "r");
	if (!f)
		return;
	if (fgets(buf, sizeof(buf), f)) {
		buf[strcspn(buf, "\r\n")] = '\0';
		rp_mac_parse(buf, mac);
	}
	fclose(f);
}

/* ------------------------------------------------------------------ */
/* slaves                                                              */

static struct rp_slave *slave_find(const uint8_t mac[6])
{
	struct rp_slave *s;

	list_for_each_entry(s, &slaves, list)
		if (!memcmp(s->mac, mac, 6))
			return s;
	return NULL;
}

/*
 * STA_INFO names the station in MAC and the slave in ParentMac. The
 * G1615 fills ParentMac from its own MAC, but the format is unverified:
 * fall back to the slave that owns the TCP peer address.
 */
static struct rp_slave *slave_find_ip(struct in_addr ip)
{
	struct rp_slave *s;

	if (!ip.s_addr)
		return NULL;
	list_for_each_entry(s, &slaves, list)
		if (s->ip.s_addr == ip.s_addr || s->peer.s_addr == ip.s_addr)
			return s;
	return NULL;
}

static void slave_reg_cb(struct rp_tmo *t);
static void slave_free(struct rp_slave *s);
static bool slave_silent(const struct rp_slave *s);
static void state_save(void);

/*
 * Free a slot for a new MAC when the table is full (own design): the
 * oldest slot that never registered (REPORT_CAP only), else the oldest
 * registered one that is offline. Online slaves are never dropped, nor a
 * slave with a send under way (its reply may be what is being parsed).
 */
static bool slave_evict(void)
{
	struct rp_slave *s, *v = NULL;

	list_for_each_entry(s, &slaves, list)
		if (!s->registered && !s->active &&
		    (!v || s->first_seen < v->first_seen))
			v = s;
	if (!v)
		list_for_each_entry(s, &slaves, list)
			if ((!s->online || slave_silent(s)) && !s->active &&
			    (!v || s->first_seen < v->first_seen))
				v = s;
	if (!v)
		return false;
	rp_log(LOG_NOTICE, "slave table full, dropping %s slave %s",
	       v->registered ? "offline" : "unregistered", v->mac_str);
	slave_free(v);
	return true;
}

static struct rp_slave *slave_get(const char *mac_str)
{
	struct rp_slave *s;
	uint8_t mac[6];

	if (rp_mac_parse(mac_str, mac))
		return NULL;
	s = slave_find(mac);
	if (s)
		return s;
	if (n_slaves >= RP_MAX_SLAVES && !slave_evict()) {
		rp_log(LOG_WARNING, "slave table full, ignoring %s", mac_str);
		return NULL;
	}
	s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	memcpy(s->mac, mac, 6);
	read_mac_str(mac_str, s->mac_str, sizeof(s->mac_str));
	INIT_LIST_HEAD(&s->outq);
	s->sta = json_object_new_object();
	s->sta_ev = json_object_new_object();
	s->sta_lost = true;	/* the node may have clients of an earlier run */
	s->alarms = json_object_new_array();
	s->alarms_active = json_object_new_object();
	s->uplink_pon = json_object_new_object();
	s->perf = json_object_new_object();
	s->events = json_object_new_object();
	s->mesh_given = -1;
	s->first_seen = time(NULL);
	s->reg_timer.cb = slave_reg_cb;
	list_add_tail(&s->list, &slaves);
	n_slaves++;
	rp_log(LOG_NOTICE, "new stock slave %s", s->mac_str);
	return s;
}

/* State changes of a slave: debug log lines. */
static void slave_notify(struct rp_slave *s, const char *type, json_object *data)
{
	char mac[18];

	rp_mac_fmt17(s->mac, mac);
	if (data)
		rp_log_json(type, mac, json_object_to_json_string_ext(data, JSON_C_TO_STRING_PLAIN));
	else
		rp_log(LOG_DEBUG, "%s %s", type, mac);
}

/* ------------------------------------------------------------------ */
/* outgoing messages to <slave>:23002                                  */

static void out_next(struct rp_slave *s);
static void out_kick(void);
static void handle_frame(struct rp_frame *f, struct in_addr peer,
			 struct in_addr local, struct rp_conn *c);

static void out_free(struct rp_out *o)
{
	if (o->fd.fd >= 0) {
		rp_fd_delete(&o->fd);
		close(o->fd.fd);
		o->fd.fd = -1;
	}
	rp_tmo_cancel(&o->tmo);
	free(o->buf);
	free(o->rbuf);
	free(o);
}

/* Nothing received from the slave for longer than offline_timeout. */
static bool slave_silent(const struct rp_slave *s)
{
	return cfg.offline_timeout > 0 &&
	       (!s->last_rx || mono() - s->last_rx > cfg.offline_timeout);
}

/*
 * The registration listener has no authentication (as stock), so a
 * frame naming a slave's MAC from another address must not take over a
 * slave that is still up (own design). A slave that comes back on a new
 * address is taken over when a send to the old one fails (out_done).
 */
static bool slave_held(const struct rp_slave *s, struct in_addr peer)
{
	return s->registered && s->peer.s_addr && peer.s_addr &&
	       s->peer.s_addr != peer.s_addr && s->ip.s_addr != peer.s_addr &&
	       s->online && !slave_silent(s);
}

static void out_done(struct rp_out *o, bool ok)
{
	struct rp_slave *s = o->s;
	struct rp_mf *m;
	char mac[18];

	rp_mac_fmt17(s->mac, mac);
	if (o->tag)
		list_for_each_entry(m, &mf_pending, list) {
			if (m->tag != o->tag)
				continue;
			if (ok) {
				m->sent = true;
			} else {
				/* Fail it now (from its timer: the caller may still hold it). */
				m->send_failed = true;
				rp_tmo_set(&m->tmo, 1);
			}
		}
	if (ok) {
		stat_out_ok++;
		if (s->pending_ip.s_addr) {
			/* The slave answers at its address: the other claim was not it. */
			rp_log(LOG_NOTICE, "slave %s still at its address, other claim dropped", mac);
			s->pending_ip.s_addr = 0;
			jset(&s->pending_br0, NULL);
		}
		if (s->out_fail)
			rp_log(LOG_INFO, "sending to %s works again after %d failed sends", mac,
			       s->out_fail);
		s->out_fail = 0;
		s->last_out_ok = time(NULL);
		if (o->mesh >= 0 && o->mesh != s->mesh_given) {
			s->mesh_given = o->mesh;
			if (s->registered)
				state_save();
		}
		/*
		 * A slave that answers nothing is not brought back online by a
		 * TCP connect alone (the stock 23002 listener accepts even while
		 * the slave is busy); with offline_timeout off, it is. Nor one
		 * that is going down for a reboot.
		 */
		if (!s->online && !s->reboot_at && !slave_silent(s)) {
			s->online = true;
			slave_notify(s, "slave.online", NULL);
		}
	} else {
		stat_out_fail++;
		/* Logged once per run of failures (the slave is usually off the fibre). */
		rp_log(s->out_fail ? LOG_DEBUG : LOG_INFO, "send event %u to %s failed", o->event,
		       mac);
		if (s->pending_ip.s_addr) {
			char ipbuf[INET_ADDRSTRLEN];

			/* The old address is gone: the slave moved (see slave_held). */
			s->ip = s->peer = s->pending_ip;
			s->pending_ip.s_addr = 0;
			if (s->pending_br0) {
				jset(&s->br0, s->pending_br0);
				s->pending_br0 = NULL;
			}
			s->out_fail = 0;
			rp_log(LOG_NOTICE, "slave %s moved to %s", mac,
			       inet_ntop(AF_INET, &s->ip, ipbuf, sizeof(ipbuf)));
			state_save();
			rp_tmo_set(&s->reg_timer, 300);
		}
		if (++s->out_fail >= 3 && s->online) {
			s->online = false;
			rp_log(LOG_NOTICE, "slave %s offline: %d sends failed", mac, s->out_fail);
			slave_notify(s, "slave.offline", NULL);
		}
	}
	s->active = NULL;
	n_out_active--;
	out_free(o);
	out_next(s);
	out_kick();
}

static void out_parse_reply(struct rp_out *o)
{
	size_t off = 0;
	struct rp_frame f;
	int n;

	rp_log_hex("reply on 23002", o->rbuf, o->rlen);
	while (off < o->rlen) {
		n = rp_frame_parse(o->rbuf + off, o->rlen - off, RP_MAX_FRAME, &f);
		if (n <= 0)
			break;
		handle_frame(&f, o->s->ip, o->s->local, NULL);
		off += (size_t)n;
	}
}

static void out_tmo_cb(struct rp_tmo *t)
{
	struct rp_out *o = container_of(t, struct rp_out, tmo);

	if (o->state == 2) {
		/* Reply window over: the message itself went out. */
		out_parse_reply(o);
		out_done(o, true);
		return;
	}
	out_done(o, false);
}

static void out_fd_cb(struct rp_fd *u, unsigned int events)
{
	struct rp_out *o = container_of(u, struct rp_out, fd);
	ssize_t n;
	int err = 0;
	socklen_t el = sizeof(err);

	if (o->state == 1) {
		if (getsockopt(u->fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) {
			out_done(o, false);
			return;
		}
		if (!(events & RP_EV_WRITE))
			return;
		while (o->off < o->len) {
			n = send(u->fd, o->buf + o->off, o->len - o->off, MSG_NOSIGNAL);
			if (n < 0) {
				if (errno == EAGAIN || errno == EINTR)
					return;
				out_done(o, false);
				return;
			}
			o->off += (size_t)n;
		}
		/* Sent; wait for an optional binary/JSON answer (stock 0x1e700). */
		o->state = 2;
		rp_fd_add(u, RP_EV_READ);
		rp_tmo_set(&o->tmo, cfg.out_read_ms);
		return;
	}

	if (events & RP_EV_READ) {
		/* single threaded: one buffer for all sessions, off the zmeshd stack */
		static uint8_t tmp[2048];
		uint8_t *nb;

		for (;;) {
			n = recv(u->fd, tmp, sizeof(tmp), 0);
			if (n > 0) {
				if (o->rlen + (size_t)n > RP_MAX_FRAME + 5) {
					out_parse_reply(o);
					out_done(o, true);
					return;
				}
				nb = realloc(o->rbuf, o->rlen + (size_t)n);
				if (!nb) {
					out_done(o, true);
					return;
				}
				o->rbuf = nb;
				memcpy(o->rbuf + o->rlen, tmp, (size_t)n);
				o->rlen += (size_t)n;
				continue;
			}
			if (n < 0 && (errno == EAGAIN || errno == EINTR))
				return;
			/* EOF or error: the slave closed the session. */
			out_parse_reply(o);
			out_done(o, true);
			return;
		}
	}
}

static void out_start(struct rp_out *o)
{
	struct rp_slave *s = o->s;
	struct sockaddr_in sa;
	int fd, one = 1;

	if (!s->ip.s_addr) {
		out_done(o, false);
		return;
	}
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		out_done(o, false);
		return;
	}
	set_nonblock(fd);
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	/* Slaves sit on the listener's bridge: send nowhere else (own design). */
	if (cfg.listen_device[0] &&
	    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, cfg.listen_device,
		       (socklen_t)strlen(cfg.listen_device) + 1)) {
		close(fd);
		out_done(o, false);
		return;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)cfg.slave_port);
	sa.sin_addr = s->ip;
	o->fd.fd = fd;
	o->fd.cb = out_fd_cb;
	o->tmo.cb = out_tmo_cb;
	o->state = 1;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) && errno != EINPROGRESS) {
		out_done(o, false);
		return;
	}
	rp_fd_add(&o->fd, RP_EV_WRITE);
	rp_tmo_set(&o->tmo, 3000);
}

/*
 * A loop, not recursion: out_start can fail at once and call out_done,
 * which calls out_next again (returns at once here, the loop goes on).
 */
static void out_next(struct rp_slave *s)
{
	struct rp_out *o;

	if (s->in_next)
		return;
	s->in_next = true;
	while (!s->active && !list_empty(&s->outq) && n_out_active < RP_MAX_OUT_ACTIVE) {
		o = list_first_entry(&s->outq, struct rp_out, list);
		list_del(&o->list);
		s->active = o;
		n_out_active++;
		out_start(o);
	}
	s->in_next = false;
}

/* A send slot came free: slaves waiting for one go on. */
static void out_kick(void)
{
	struct rp_slave *s;

	list_for_each_entry(s, &slaves, list) {
		if (n_out_active >= RP_MAX_OUT_ACTIVE)
			break;
		if (!s->active && !s->in_next && !list_empty(&s->outq))
			out_next(s);
	}
}

static uint16_t next_bin_seq(void)
{
	/* Stock wraps after 10000 (0x1e79c). */
	if (bin_seq > 10000)
		bin_seq = 0;
	return ++bin_seq;
}

/* Queue a binary event master -> slave, tagged with a pending request. */
static int send_event_tag(struct rp_slave *s, uint32_t event, const void *body,
			  size_t blen, unsigned int tag)
{
	struct rp_out *o;
	uint8_t *payload;
	size_t plen, n = 0;
	char mac[18];

	list_for_each_entry(o, &s->outq, list)
		n++;
	if (n >= RP_MAX_OUTQ) {
		rp_log(LOG_WARNING, "send queue of %s full, dropping event %u", s->mac_str, event);
		return -1;
	}
	payload = rp_mevent_build(event, body, blen, next_bin_seq(), &plen);
	if (!payload)
		return -1;
	o = calloc(1, sizeof(*o));
	if (!o) {
		free(payload);
		return -1;
	}
	o->buf = malloc(plen + 5);
	if (!o->buf) {
		free(payload);
		free(o);
		return -1;
	}
	rp_frame_header(o->buf, RP_TYPE_BINARY, plen);
	memcpy(o->buf + 5, payload, plen);
	free(payload);
	o->len = plen + 5;
	o->s = s;
	o->event = event;
	o->tag = tag;
	o->mesh = event == RP_EV_WEB_MASTER_SYNCHRONIZE_SLAVE && blen == RP_MESHCFG_LEN ?
		  ((const uint8_t *)body)[RP_MESHCFG_ENABLE_OFF] != 0 : -1;
	o->fd.fd = -1;
	o->tmo.cb = out_tmo_cb;
	rp_mac_fmt17(s->mac, mac);
	rp_log(LOG_DEBUG, "queue event %u (%s) to %s, %zu bytes", event,
	       rp_event_name(event) ? rp_event_name(event) : "?", mac, blen);
	rp_log_hex("tx", o->buf, o->len);
	list_add_tail(&o->list, &s->outq);
	out_next(s);
	return 0;
}

static int send_event(struct rp_slave *s, uint32_t event, const void *body,
		      size_t blen)
{
	return send_event_tag(s, event, body, blen, 0);
}

/* ------------------------------------------------------------------ */
/* registration pushes (stock FTTR_reg_event_deal_with)                */

/* zmeshd's own state (host API), refreshed on every tick or poll round */
static bool host_mesh_enabled;

/* auto: whether the zmesh controller is on (management-only mode: off) */
static int mesh_enabled(void)
{
	if (cfg.mesh_enable >= 0)
		return cfg.mesh_enable;
	return host_mesh_enabled;
}

static bool wants_meshcfg(struct rp_slave *s)
{
	return cfg.push_meshcfg && slave_supports(s, RP_EV_WEB_MASTER_SYNCHRONIZE_SLAVE);
}

static void push_meshcfg(struct rp_slave *s)
{
	uint8_t mesh[RP_MESHCFG_LEN];

	rp_build_meshcfg(mesh, mesh_enabled());
	send_event(s, RP_EV_WEB_MASTER_SYNCHRONIZE_SLAVE, mesh, sizeof(mesh));
}

/*
 * The Mesh switch changed since the slave was given it: send event 11
 * alone, as the stock master does. The switch restarts zmeshd, and the
 * slave does not register again for that, so without this it would keep
 * the old setting until its next registration. Not while a registration is
 * due (that sends it), and at most once per 10 s. An offline slave a send
 * failed to is tried once a minute: with the poll off it may never talk by
 * itself, however long it is back.
 */
static void mesh_sync(struct rp_slave *s)
{
	time_t el = time(NULL) - s->last_push;
	bool away = !s->online && s->out_fail;
	int on = mesh_enabled() != 0;

	if (!s->registered || s->rejoin || s->reboot_at || s->reg_timer.pending ||
	    s->mesh_given == on || !wants_meshcfg(s) ||
	    (el >= 0 && el < (away ? 60 : 10)))
		return;
	s->last_push = time(NULL);
	rp_log(away ? LOG_DEBUG : LOG_NOTICE, "telling slave %s that Mesh is %s", s->mac_str,
	       on ? "on" : "off");
	push_meshcfg(s);
}

static void push_registration(struct rp_slave *s)
{
	uint8_t ouisn[RP_OUISN_LEN], link[RP_LINKINFO_LEN];
	uint8_t led[4], mac[6];
	char oui[16], sn[65];
	size_t i;

	s->last_push = time(NULL);
	if (wants_meshcfg(s))
		push_meshcfg(s);
	/*
	 * WAN LED on (own design): lit whenever the slave can reach the
	 * master, whatever the master's WAN state; never switched off from
	 * here. The G1615 cspd clears it itself once both its 0x9A06 (route_mgr
	 * doKernelRTEntry: route removed) and 0x9A0C (sender not read) flags
	 * are down; it reports BR0_ADDRESS again when its LAN route is back.
	 */
	if (cfg.push_wanled && slave_supports(s, RP_EV_WANLEDSTATUS)) {
		rp_build_wanled(led, 1);
		send_event(s, RP_EV_WANLEDSTATUS, led, sizeof(led));
	}
	if (cfg.push_ouisn && slave_supports(s, RP_EV_MASTEROUI_ANDSN)) {
		/*
		 * Stock sends its DevInfo ManufacturerOUI and SerialNumber.
		 * Own design default: OUI = LAN MAC OUI, SN = LAN MAC (stable).
		 */
		master_mac(mac);
		if (cfg.oui[0])
			snprintf(oui, sizeof(oui), "%s", cfg.oui);
		else
			snprintf(oui, sizeof(oui), "%02X%02X%02X", mac[0], mac[1], mac[2]);
		if (cfg.sn[0]) {
			snprintf(sn, sizeof(sn), "%s", cfg.sn);
		} else {
			char m12[13];

			rp_mac_fmt12(mac, m12);
			snprintf(sn, sizeof(sn), "%s", m12);
		}
		rp_build_ouisn(ouisn, oui, sn);
		send_event(s, RP_EV_MASTEROUI_ANDSN, ouisn, sizeof(ouisn));
	}
	if (cfg.push_linkinfo && slave_supports(s, RP_EV_LINKINFO)) {
		rp_build_linkinfo(link);
		send_event(s, RP_EV_LINKINFO, link, sizeof(link));
	}
	for (i = 0; i < cfg.n_extra; i++)
		send_event(s, cfg.extra[i].event, cfg.extra[i].body, cfg.extra[i].len);
}

static void slave_reg_cb(struct rp_tmo *t)
{
	struct rp_slave *s = container_of(t, struct rp_slave, reg_timer);

	push_registration(s);
}

/* ------------------------------------------------------------------ */
/* management requests: MF (event 31 / 32 / 33), ZSCP (17 / 16), perf (44) */

static int req_send(struct rp_slave *s, struct rp_mf *m);
static void upg_stop(void);

/* Device info for list/info: the FSUList of GET_SFU_INFO or GET_FSU_INFO. */
static void slave_store_sfu(struct rp_slave *s, json_object *res)
{
	json_object *v;

	if (json_object_object_get_ex(res, "FSUList", &v)) {
		if (json_object_is_type(v, json_type_array) && json_object_array_length(v))
			v = json_object_array_get_idx(v, 0);
		if (json_object_is_type(v, json_type_object))
			res = v;
	}
	if (json_fits(res, RP_KEEP_ANSWER))
		jset(&s->sfu_info, json_object_get(res));
}

static const char *ch_name(int ch)
{
	return ch == CH_MF ? "mf" : "zscp";
}

/* Object of strings to kv pairs (pointers into o); returns the count. */
static size_t obj_kv(json_object *o, const char **kv, size_t max)
{
	size_t n = 0;

	if (!o)
		return 0;
	json_object_object_foreach(o, k, v) {
		if (n >= max)
			break;
		kv[2 * n] = k;
		kv[2 * n + 1] = json_object_get_string(v);
		n++;
	}
	return n;
}

static const char *jany(json_object *o, const char *key, char *buf, size_t len)
{
	json_object *v;

	if (!o || !json_object_object_get_ex(o, key, &v))
		return NULL;
	if (json_object_is_type(v, json_type_string))
		return json_object_get_string(v);
	if (json_object_is_type(v, json_type_int)) {
		snprintf(buf, len, "%" PRId64, json_object_get_int64(v));
		return buf;
	}
	return NULL;
}

/*
 * Outcome of an MF answer (as mf_mqtt writes it): Result or errCode
 * at the top, Status in return_Parameter or result. ok only when neither
 * says otherwise than "0".
 */
static bool mf_status(json_object *root, const char **result, const char **status,
		      char *rbuf, char *sbuf, size_t blen)
{
	static const char *const inner[] = { "return_Parameter", "result" };
	json_object *v;
	size_t i;

	*result = jany(root, "Result", rbuf, blen);
	if (!*result)
		*result = jany(root, "errCode", rbuf, blen);
	*status = NULL;
	for (i = 0; i < ARRAY_SIZE(inner) && !*status; i++)
		if (json_object_object_get_ex(root, inner[i], &v) &&
		    json_object_is_type(v, json_type_object))
			*status = jany(v, "Status", sbuf, blen);
	if (!*status)
		*status = jany(root, "Status", sbuf, blen);
	return (!*result || !strcmp(*result, "0")) && (!*status || !strcmp(*status, "0"));
}

/* ZSCP: ok only on result.Status "0" (errCode "0" also comes with failures). */
static bool zscp_status(json_object *root, const char **result, const char **status,
			char *rbuf, char *sbuf, size_t blen)
{
	json_object *res = NULL;

	*result = jany(root, "errCode", rbuf, blen);
	if (json_object_object_get_ex(root, "result", &res) &&
	    json_object_is_type(res, json_type_object))
		*status = jany(res, "Status", sbuf, blen);
	else
		*status = NULL;
	return *status && !strcmp(*status, "0");
}

/* GET_STA_INFO answers its list even when Status is not 0. */
static json_object *sta_list_get(json_object *root)
{
	static const char *const inner[] = { "return_Parameter", "result" };
	json_object *v, *l;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(inner); i++)
		if (json_object_object_get_ex(root, inner[i], &v) &&
		    json_object_is_type(v, json_type_object) &&
		    json_object_object_get_ex(v, "STAInfoList", &l))
			return l;
	return NULL;
}

static bool sta_list_present(json_object *root)
{
	return sta_list_get(root) != NULL;
}

/*
 * Drop the frames of this request still waiting in the slave's queue (not
 * the one being sent: it may already be on the wire). Returns how many
 * were dropped: those never reached the slave.
 */
static int req_unqueue(struct rp_mf *m)
{
	struct rp_slave *s = slave_find(m->mac);
	struct rp_out *o, *tmp;
	int n = 0;

	if (!s || !m->tag)
		return 0;
	list_for_each_entry_safe(o, tmp, &s->outq, list) {
		if (o->tag != m->tag)
			continue;
		list_del(&o->list);
		out_free(o);
		n++;
	}
	return n;
}

static void req_free(struct rp_mf *m)
{
	req_unqueue(m);
	rp_tmo_cancel(&m->tmo);
	list_del(&m->list);
	if (m->mfp)
		json_object_put(m->mfp);
	if (m->zkv)
		json_object_put(m->zkv);
	if (m->mf_try)
		json_object_put(m->mf_try);
	free(m);
}

/*
 * Answers of deferred calls (own design: zmeshd IPC is synchronous, so a
 * call that waits for the slave returns a ticket and the caller asks for
 * the answer with op "result"). Kept RP_TICKET_TTL_MS after it is in.
 */
#define RP_MAX_TICKETS		16
#define RP_TICKET_TTL_MS	120000ULL
#define RP_TICKET_STALE_MS	3600000ULL

static struct rp_ticket {
	unsigned int id;	/* 0 = free slot */
	bool done;
	int status;
	char *reply;		/* JSON text */
	uint64_t ts;		/* when created, then when done */
} tickets[RP_MAX_TICKETS];
static unsigned int ticket_seq;

static void ticket_clear(struct rp_ticket *t)
{
	free(t->reply);
	memset(t, 0, sizeof(*t));
}

static void tickets_expire(void)
{
	uint64_t now = rp_now_ms();
	size_t i;

	for (i = 0; i < RP_MAX_TICKETS; i++) {
		struct rp_ticket *t = &tickets[i];

		if (t->id && now - t->ts > (t->done ? RP_TICKET_TTL_MS : RP_TICKET_STALE_MS))
			ticket_clear(t);
	}
}

/* A new ticket, 0 when RP_MAX_TICKETS calls are still waiting. */
static unsigned int ticket_new(void)
{
	struct rp_ticket *t = NULL;
	size_t i;

	tickets_expire();
	for (i = 0; i < RP_MAX_TICKETS && !t; i++)
		if (!tickets[i].id)
			t = &tickets[i];
	/* else the oldest answer nobody fetched */
	for (i = 0; i < RP_MAX_TICKETS && !t; i++)
		if (tickets[i].done)
			t = &tickets[i];
	for (i = 0; t && i < RP_MAX_TICKETS; i++)
		if (tickets[i].done && tickets[i].ts < t->ts)
			t = &tickets[i];
	if (!t)
		return 0;
	ticket_clear(t);
	if (!++ticket_seq)
		++ticket_seq;
	t->id = ticket_seq;
	t->ts = rp_now_ms();
	return t->id;
}

static struct rp_ticket *ticket_find(unsigned int id)
{
	size_t i;

	for (i = 0; id && i < RP_MAX_TICKETS; i++)
		if (tickets[i].id == id)
			return &tickets[i];
	return NULL;
}

static void ticket_done(unsigned int id, int status, json_object *reply)
{
	struct rp_ticket *t = ticket_find(id);
	const char *js;

	if (!t || t->done)
		return;
	js = reply ? json_object_to_json_string_ext(reply, JSON_C_TO_STRING_PLAIN) : NULL;
	t->reply = js ? strdup(js) : NULL;
	t->status = status;
	t->done = true;
	t->ts = rp_now_ms();
}

static void req_reply(struct rp_mf *m, json_object *resp, const char *err, bool ok,
		      const char *result, const char *status, bool partial)
{
	if (!m->deferred)
		return;
	rp_bb_init(&bb);
	rp_bb_add_bool(&bb, "ok", ok);
	rp_bb_add_string(&bb, "cmd", m->cmd);
	rp_bb_add_string(&bb, "via", ch_name(m->proto));
	if (result)
		rp_bb_add_string(&bb, "result", result);
	if (status)
		rp_bb_add_u32(&bb, "status", (uint32_t)atoi(status));
	if (err)
		rp_bb_add_string(&bb, "error", err);
	if (partial)
		rp_bb_add_bool(&bb, "partial", 1);
	if (m->maybe_done && err && !resp)
		rp_bb_add_bool(&bb, "maybe_done", 1);
	/* MF gave part of the STA list, then ZSCP was asked (own design). */
	if (m->mf_partial) {
		json_object *mr, *l;

		rp_bb_add_bool(&bb, "mf_partial", 1);
		if (m->mf_try && json_object_object_get_ex(m->mf_try, "response", &mr) &&
		    (l = sta_list_get(mr)))
			rp_bb_add_json(&bb, "mf_partial_list", l);
	}
	if (resp)
		rp_bb_add_json(&bb, "response", resp);
	if (m->mf_try)
		rp_bb_add_json(&bb, "mf", m->mf_try);
	ticket_done(m->ticket, RP_ST_OK, bb.head);
}

/*
 * MF failed for a call that ZSCP can also answer: send it again over ZSCP
 * for the same caller (own design). A change already delivered over MF
 * whose answer timed out is not sent again: it may have been applied.
 */
static bool req_fallback(struct rp_slave *s, struct rp_mf *m, json_object *resp,
			 const char *err, const char *result, const char *status)
{
	json_object *t;

	if (m->proto != CH_MF || !m->zcmd[0] || cfg.force_channel == FORCE_MF || !s ||
	    !slave_supports(s, RP_EV_ZSCP_OPEREQ))
		return false;
	if (m->is_set && !resp && !m->send_failed)
		return false;
	t = json_object_new_object();
	json_object_object_add(t, "cmd", json_object_new_string(m->cmd));
	json_object_object_add(t, "error", json_object_new_string(err));
	if (result)
		json_object_object_add(t, "result", json_object_new_string(result));
	if (status)
		json_object_object_add(t, "status", json_object_new_int(atoi(status)));
	if (resp)
		json_object_object_add(t, "response", json_object_get(resp));
	jset(&m->mf_try, t);
	/* Quiet for a slave that is offline (the poll keeps trying it). */
	rp_log(s->online ? LOG_INFO : LOG_DEBUG, "MF %s to %s failed (%s), trying ZSCP %s",
	       m->cmd, s->mac_str, err, m->zcmd);
	m->proto = CH_ZSCP;
	snprintf(m->cmd, sizeof(m->cmd), "%s", m->zcmd);
	m->zcmd[0] = '\0';
	/* The MF frame may still be queued behind others: it must not go out too. */
	req_unqueue(m);
	m->sent = m->send_failed = false;
	if (!++pend_tag)
		++pend_tag;
	m->tag = pend_tag;
	if (req_send(s, m)) {
		req_reply(m, NULL, "ZSCP send failed", false, NULL, NULL, false);
		req_free(m);
		return true;
	}
	rp_tmo_set(&m->tmo, m->send_failed ? 1 : cfg.zscp_timeout * 1000);
	return true;
}

static void sta_note(struct rp_slave *s, const char *key, bool joined);
static void poll_clients(struct rp_slave *s);

/* A station on a LAN port, by the interface name of its report */
static bool sta_wired(json_object *e)
{
	const char *v = jstr(e, "Interface");

	return v && (!strncasecmp(v, "eth", 3) || !strncasecmp(v, "lan", 3));
}

/*
 * GET_STA_INFO lists every station, STA_INFO reports only joins and leaves:
 * one that joined before this master ran, or whose report got lost, is known
 * from the list alone. A new Wi-Fi station is counted but not reported to the
 * node: the list may still hold one that has just roamed to another AP, and
 * the report would take it from there (see sta_note).
 */
static void sta_list_store(struct rp_slave *s, json_object *root)
{
	json_object *l = sta_list_get(root), *now;
	size_t i;

	if (!l || !json_object_is_type(l, json_type_array))
		return;
	now = json_object_new_object();
	for (i = 0; i < json_object_array_length(l); i++) {
		json_object *in = json_object_array_get_idx(l, i), *e;
		const char *mac, *ifn;
		uint8_t sm[6];
		char key[18];

		if (!json_object_is_type(in, json_type_object) || !json_fits(in, RP_KEEP_STA))
			continue;
		mac = jstr(in, "MAC");
		if (!mac || rp_mac_parse(mac, sm))
			continue;
		if (json_object_object_length(now) >= RP_MAX_STA)
			break;
		rp_mac_fmt17(sm, key);
		e = json_object_new_object();
		json_object_object_foreach(in, k, val)
			json_object_object_add(e, k, json_object_get(val));
		/* STA_INFO calls it Interface */
		ifn = jstr(in, "ConnectInterface");
		if (ifn)
			json_object_object_add(e, "Interface", json_object_new_string(ifn));
		json_object_object_add(e, "time", json_object_new_int64((int64_t)time(NULL)));
		json_object_object_add(now, key, e);
		if (sta_wired(e) && !json_object_object_get_ex(s->sta, key, NULL))
			sta_note(s, key, true);
	}
	json_object_object_foreach(s->sta, key, old) {
		(void)old;
		if (!json_object_object_get_ex(now, key, NULL))
			sta_note(s, key, false);
	}
	jset(&s->sta, now);
}

/* An answer (resp) or a failure (err, resp NULL) for a pending request. */
static void req_finish(struct rp_mf *m, json_object *resp, const char *err)
{
	struct rp_slave *s = slave_find(m->mac);
	const char *result = NULL, *status = NULL;
	char rbuf[24], sbuf[24], ebuf[96];
	bool ok = false, partial = false, polled;

	if (resp) {
		if (m->proto == CH_MF)
			ok = mf_status(resp, &result, &status, rbuf, sbuf, sizeof(rbuf));
		else if (m->proto == CH_ZSCP)
			ok = zscp_status(resp, &result, &status, rbuf, sbuf, sizeof(rbuf));
		else
			ok = true;
		if (!ok) {
			snprintf(ebuf, sizeof(ebuf), "slave answered Result %s Status %s",
				 result ? result : "-", status ? status : "-");
			err = ebuf;
			partial = m->proto == CH_MF && !strcmp(m->cmd, "GET_STA_INFO") &&
				  sta_list_present(resp);
		}
	}
	/*
	 * A partial GET_STA_INFO list stays in the reply under "mf" and as
	 * "mf_partial_list", flagged "mf_partial", when ZSCP is asked too
	 * (set first: req_fallback may already answer and free m).
	 */
	if (partial)
		m->mf_partial = true;
	if (!ok && req_fallback(s, m, resp, err, result, status))
		return;
	if (partial)
		m->mf_partial = false;
	/* Going down: offline until it registers or talks again (touch_slave). */
	if (ok && s && !strcmp(m->cmd, "SET_SFU_REBOOT")) {
		s->reboot_at = mono();
		s->online = false;
		rp_log(LOG_NOTICE, "slave %s reboots", s->mac_str);
		slave_notify(s, "slave.offline", NULL);
	}
	req_reply(m, resp, ok ? NULL : err, ok, result, status, partial);
	/* complete list only: a partial one says nothing about who left */
	if (ok && s && !strcmp(m->cmd, "GET_STA_INFO"))
		sta_list_store(s, resp);
	polled = ok && s && !m->deferred && (!strcmp(m->cmd, "GET_SFU_INFO") ||
					     !strcmp(m->cmd, "GET_FSU_INFO"));
	req_free(m);
	if (polled)
		poll_clients(s);
}

static void upgrade_record(struct rp_slave *s, const char *state, const char *seq,
			   json_object *resp, const char *err)
{
	json_object *u = json_object_new_object();
	const char *result = NULL, *status = NULL;
	char rbuf[24], sbuf[24];

	json_object_object_add(u, "state", json_object_new_string(state));
	if (seq)
		json_object_object_add(u, "seq", json_object_new_string(seq));
	if (resp) {
		json_object *v;

		mf_status(resp, &result, &status, rbuf, sbuf, sizeof(rbuf));
		if (result)
			json_object_object_add(u, "result", json_object_new_string(result));
		if (status)
			json_object_object_add(u, "status", json_object_new_int(atoi(status)));
		if (json_object_object_get_ex(resp, "return_Parameter", &v) &&
		    json_object_is_type(v, json_type_object) && jstr(v, "Message"))
			json_object_object_add(u, "message",
					       json_object_new_string(jstr(v, "Message")));
		if (json_fits(resp, RP_KEEP_ANSWER))
			json_object_object_add(u, "response", json_object_get(resp));
	}
	if (err)
		json_object_object_add(u, "error", json_object_new_string(err));
	json_object_object_add(u, "time", json_object_new_int64((int64_t)time(NULL)));
	jset(&s->upgrade, u);
}

/* zmesh.po has the translation: change it there too */
#define PERF_TIMEOUT \
	"timeout: a G1615 answers only the fields 6 7 9 18 19 20 23 24 33, " \
	"and only if it registered again after 44 was added to master_cap"

static void req_tmo_cb(struct rp_tmo *t)
{
	struct rp_mf *m = container_of(t, struct rp_mf, tmo);
	struct rp_slave *s = slave_find(m->mac);

	/*
	 * Still queued behind other frames: it never reached the slave, so it
	 * is dropped and counts as not delivered (a SET may then fall back).
	 */
	if (!m->sent && !m->send_failed && req_unqueue(m)) {
		m->send_failed = true;
		m->maybe_done = false;
		rp_log(LOG_INFO, "%s to %s not sent in time: dropped from the queue", m->cmd,
		       s ? s->mac_str : "?");
	}
	if (m->kind == K_UPGRADE) {
		/* No event 33: the slave may not have started (empty UpgURL...). */
		if (s) {
			upgrade_record(s, m->send_failed ? "failed" : "no result", m->seq, NULL,
				       m->send_failed ? "send failed" : "no event 33 in time");
			slave_notify(s, "slave.report", s->upgrade);
		}
		if (m->send_failed)
			upg_stop();
		req_free(m);
		return;
	}
	req_finish(m, NULL, m->send_failed ? "send failed" :
		   m->proto == CH_PERF ? PERF_TIMEOUT : "timeout");
}

static json_object *mf_find_seq(json_object *root, const char **seq)
{
	static const char *const keys[] = { "return_Parameter", "result", "Result",
					    "Parameter", "parameter" };
	json_object *v;
	size_t i;

	*seq = jstr(root, "SequenceId");
	if (*seq)
		return root;
	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		if (json_object_object_get_ex(root, keys[i], &v) &&
		    json_object_is_type(v, json_type_object)) {
			*seq = jstr(v, "SequenceId");
			if (*seq)
				return v;
		}
	}
	return NULL;
}

static void mf_handle_resp(struct rp_slave *s, json_object *root)
{
	struct rp_mf *m, *tmp;
	const char *seq, *cmd, *r, *st;
	char rb[24], sb[24];
	json_object *inner = mf_find_seq(root, &seq);

	if (!inner)
		return;
	cmd = jstr(inner, "CmdType");
	if (cmd && !strcmp(cmd, "GET_SFU_INFO") && mf_status(root, &r, &st, rb, sb, sizeof(rb)))
		slave_store_sfu(s, inner);
	list_for_each_entry_safe(m, tmp, &mf_pending, list) {
		if (m->proto != CH_MF || m->kind != K_CALL || memcmp(m->mac, s->mac, 6) ||
		    strcmp(m->seq, seq))
			continue;
		req_finish(m, root, NULL);
		return;
	}
}

/* SET_SFU_UPGRADE result (event 33), matched by SequenceId (stock mf_mqtt). */
static void mf_handle_report(struct rp_slave *s, json_object *root)
{
	struct rp_mf *m, *tmp;
	const char *seq = NULL, *r, *st;
	char rb[24], sb[24];

	mf_find_seq(root, &seq);
	list_for_each_entry_safe(m, tmp, &mf_pending, list) {
		if (m->kind != K_UPGRADE || memcmp(m->mac, s->mac, 6) || !seq ||
		    strcmp(m->seq, seq))
			continue;
		upgrade_record(s, mf_status(root, &r, &st, rb, sb, sizeof(rb)) ? "done" : "failed",
			       seq, root, NULL);
		req_free(m);
		/* Result in: close the image port (a transfer under way goes on). */
		upg_stop();
		return;
	}
	upgrade_record(s, "report", seq, root, NULL);
}

/*
 * Build and queue an MF request: {"Parameter":{CmdType,SequenceId,MAC,..}}
 * with the capital P that SET_SFU_UPGRADE needs (stock mf_mqtt) and
 * string values only (fields: an object of strings, see norm_params).
 */
static int mf_send(struct rp_slave *s, const char *cmd, json_object *fields,
		   char *seq_out, size_t seq_len, unsigned int tag)
{
	json_object *root, *p;
	const char *js;
	char seq[12], mac12[13];
	int ret;

	if (!cmd || !*cmd)
		return -1;
	if (++mf_seq > 99999)
		mf_seq = 1;
	snprintf(seq, sizeof(seq), "%u", mf_seq);
	rp_mac_fmt12(s->mac, mac12);
	root = json_object_new_object();
	p = json_object_new_object();
	json_object_object_add(p, "CmdType", json_object_new_string(cmd));
	json_object_object_add(p, "SequenceId", json_object_new_string(seq));
	/* The slave's IGD.LD1 MAC, 12 hex upper (SET_FU_LOCKNET_INFO compares it). */
	json_object_object_add(p, "MAC", json_object_new_string(mac12));
	if (fields) {
		json_object_object_foreach(fields, k, v) {
			if (!strcmp(k, "CmdType") || !strcmp(k, "SequenceId") ||
			    !strcmp(k, "MAC"))
				continue;
			json_object_object_add(p, k, json_object_get(v));
		}
	}
	json_object_object_add(root, "Parameter", p);
	js = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
	rp_log_json("mf tx", s->mac_str, js);
	/* Stock sends strlen() bytes, no NUL (mf_mqtt 0x55064). */
	ret = send_event_tag(s, RP_EV_MF_CMDREQ, js, strlen(js), tag);
	json_object_put(root);
	if (seq_out)
		snprintf(seq_out, seq_len, "%s", seq);
	return ret;
}

/*
 * Build and queue a ZSCP request (layout: rp_proto.h). The id and
 * SequenceId go into m; the stock master sends the text without NUL.
 */
static int zscp_send(struct rp_slave *s, struct rp_mf *m)
{
	const char *kv[2 * 16];
	size_t n = obj_kv(m->zkv, kv, 16);
	char *js;
	int ret;

	if (++zscp_seq > 99999)
		zscp_seq = 1;
	snprintf(m->seq, sizeof(m->seq), "%u", zscp_seq);
	snprintf(m->id, sizeof(m->id), "zwrt%u", zscp_seq);
	js = rp_zscp_req_build(m->id, m->cmd, m->seq, kv, n);
	if (!js)
		return -1;
	rp_log_json("zscp tx", s->mac_str, js);
	ret = send_event_tag(s, RP_EV_ZSCP_OPEREQ, js, strlen(js), m->tag);
	free(js);
	return ret;
}

static void zscp_handle_resp(struct rp_slave *s, json_object *root)
{
	struct rp_mf *m, *tmp;
	json_object *res, *v;
	const char *cmd, *seq, *st, *id;
	char idbuf[24];

	rp_log_json("zscp rx", s->mac_str,
		    json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN));
	if (!json_object_object_get_ex(root, "result", &res) ||
	    !json_object_is_type(res, json_type_object))
		return;
	cmd = jstr(res, "CmdType");
	seq = jstr(res, "SequenceId");
	st = jstr(res, "Status");
	id = jstr(root, "id");
	if (!id && json_object_object_get_ex(root, "id", &v) &&
	    json_object_is_type(v, json_type_int)) {
		snprintf(idbuf, sizeof(idbuf), "%" PRId64, json_object_get_int64(v));
		id = idbuf;
	}
	if (st && !strcmp(st, "0") && cmd && !strcmp(cmd, "GET_FSU_INFO"))
		slave_store_sfu(s, res);
	if (!seq)
		return;
	list_for_each_entry_safe(m, tmp, &mf_pending, list) {
		if (m->proto != CH_ZSCP || memcmp(m->mac, s->mac, 6) || strcmp(m->seq, seq))
			continue;
		if ((id && strcmp(m->id, id)) || (cmd && strcmp(m->cmd, cmd)))
			continue;
		req_finish(m, root, NULL);
		return;
	}
}

static int req_send(struct rp_slave *s, struct rp_mf *m)
{
	uint8_t body[4];
	uint32_t field;

	switch (m->proto) {
	case CH_MF:
		return mf_send(s, m->cmd, m->mfp, m->seq, sizeof(m->seq), m->tag);
	case CH_ZSCP:
		return zscp_send(s, m);
	case CH_PERF:
		/* u32 BE field id (mf_mqtt gpb_pd_get_slave_onu_perf_data: bswap32). */
		field = (uint32_t)strtoul(m->seq, NULL, 10);
		body[0] = field >> 24;
		body[1] = field >> 16;
		body[2] = field >> 8;
		body[3] = field;
		rp_log(LOG_DEBUG, "perf request field %u to %s", field, s->mac_str);
		return send_event_tag(s, RP_EV_ZSCP_PERF_DATA, body, sizeof(body), m->tag);
	}
	return -1;
}

static struct rp_mf *req_new(struct rp_slave *s, int proto, const char *cmd)
{
	struct rp_mf *m = calloc(1, sizeof(*m));

	if (!m)
		return NULL;
	memcpy(m->mac, s->mac, 6);
	m->proto = proto;
	m->kind = K_CALL;
	snprintf(m->cmd, sizeof(m->cmd), "%s", cmd);
	m->tmo.cb = req_tmo_cb;
	return m;
}

/*
 * Send a request and keep it pending until its answer or the timeout.
 * ctx == NULL: internal request (poll, upgrade), no deferred reply; else
 * the caller gets a ticket for the answer. Takes m in all cases.
 */
static int req_start(struct rp_call *ctx, struct rp_slave *s, struct rp_mf *m, int tmo_s)
{
	unsigned int tk = 0;

	if (ctx && !(tk = ticket_new())) {
		rp_log(LOG_INFO, "%s for %s refused: %d calls still wait for their answer",
		       m->cmd, s->mac_str, RP_MAX_TICKETS);
		list_add_tail(&m->list, &mf_pending);
		req_free(m);
		return RP_ST_UNKNOWN_ERROR;
	}
	if (!++pend_tag)
		++pend_tag;
	m->tag = pend_tag;
	/* In the list before sending: out_done marks it delivered. */
	list_add_tail(&m->list, &mf_pending);
	if (req_send(s, m)) {
		struct rp_ticket *t = ticket_find(tk);

		if (t)
			ticket_clear(t);
		req_free(m);
		return RP_ST_UNKNOWN_ERROR;
	}
	if (ctx) {
		m->deferred = true;
		m->ticket = tk;
		ctx->ticket = tk;
	}
	if (tmo_s <= 0)
		tmo_s = m->proto == CH_MF ? cfg.mf_timeout : cfg.zscp_timeout;
	/* out_done may already have flagged a failed send. */
	rp_tmo_set(&m->tmo, m->send_failed ? 1 : tmo_s * 1000);
	return 0;
}

/* An internal (poll) request for this slave is still open. */
static bool poll_pending(const struct rp_slave *s)
{
	struct rp_mf *m;

	list_for_each_entry(m, &mf_pending, list)
		if (!m->deferred && m->kind == K_CALL && !memcmp(m->mac, s->mac, 6))
			return true;
	return false;
}

/* ------------------------------------------------------------------ */
/* inbound JSON                                                        */

static void conn_reply(struct rp_conn *c, json_object *resp);

/*
 * Any frame received from the slave: it is online. Not so in the first
 * seconds of a reboot, when it still answers; a registration clears
 * reboot_at before it comes here.
 */
static void touch_slave(struct rp_slave *s, struct in_addr peer, struct in_addr local)
{
	s->last_rx = mono();
	if (peer.s_addr)
		s->peer = peer;
	if (local.s_addr)
		s->local = local;
	if (s->reboot_at && mono() - s->reboot_at < RP_REBOOT_GRACE_S)
		return;
	s->reboot_at = 0;
	if (!s->online) {
		s->online = true;
		s->out_fail = 0;
		rp_log(LOG_NOTICE, "slave %s online", s->mac_str);
		slave_notify(s, "slave.online", NULL);
	}
}

/*
 * The G1615 reports BR0_ADDRESS only when its LAN route comes up
 * (Roompon_Slave_Handle_UpMsg, fttr sub_2F388), so a restarted daemon
 * would not know its slaves until they reboot. Keep the registration
 * (MAC, addresses, capabilities, the report as received) in a tmpfs file.
 * The report holds the slave's secrets as sent (VrDat...): mode 0600.
 * Own design: the stock master never restarts its daemon on a save.
 */
static void state_save(void)
{
	json_object *arr = json_object_new_array();
	struct rp_slave *s;
	char tmp[256], ip[INET_ADDRSTRLEN];
	int fd;

	list_for_each_entry(s, &slaves, list) {
		json_object *e;

		if (!s->registered)
			continue;
		e = json_object_new_object();
		json_object_object_add(e, "mac", json_object_new_string(s->mac_str));
		json_object_object_add(e, "ip", json_object_new_string(
			inet_ntop(AF_INET, &s->ip, ip, sizeof(ip)) ? ip : ""));
		json_object_object_add(e, "local", json_object_new_string(
			inet_ntop(AF_INET, &s->local, ip, sizeof(ip)) ? ip : ""));
		json_object_object_add(e, "reg_time", json_object_new_int64((int64_t)s->reg_time));
		/* same boot (tmpfs file): the monotonic clock carries on */
		json_object_object_add(e, "reg_mono", json_object_new_int64((int64_t)s->reg_mono));
		if (s->mesh_given >= 0)
			json_object_object_add(e, "mesh_given", json_object_new_int(s->mesh_given));
		if (s->cap_slave)
			json_object_object_add(e, "cap_slave", json_object_get(s->cap_slave));
		if (s->cap_bin)
			json_object_object_add(e, "cap_bin", json_object_get(s->cap_bin));
		if (s->br0)
			json_object_object_add(e, "br0", json_object_get(s->br0));
		json_object_array_add(arr, e);
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", state_path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0) {
		bool ok = !fchmod(fd, 0600) &&
			  json_object_to_fd(fd, arr, JSON_C_TO_STRING_PLAIN) == 0;

		/* closed once, whatever close() returns */
		if (close(fd))
			ok = false;
		if (ok && !rename(tmp, state_path))
			tmp[0] = '\0';
	}
	if (tmp[0])
		unlink(tmp);
	json_object_put(arr);
}

static void state_load(void)
{
	json_object *arr = json_object_from_file(state_path);
	size_t i, n;

	/* Older versions wrote it 0644; it holds the reports as received. */
	(void)chmod(state_path, 0600);
	if (!arr)
		return;
	if (!json_object_is_type(arr, json_type_array)) {
		json_object_put(arr);
		return;
	}
	n = json_object_array_length(arr);
	for (i = 0; i < n; i++) {
		json_object *e = json_object_array_get_idx(arr, i), *v;
		const char *mac = jstr(e, "mac"), *ip = jstr(e, "ip"), *lo = jstr(e, "local");
		struct rp_slave *s;

		if (!mac || !ip || !(s = slave_get(mac)))
			continue;
		if (inet_pton(AF_INET, ip, &s->ip) != 1)
			continue;
		s->peer = s->ip;
		if (lo)
			(void)inet_pton(AF_INET, lo, &s->local);
		if (json_object_object_get_ex(e, "reg_time", &v)) {
			time_t age;

			s->reg_time = (time_t)json_object_get_int64(v);
			/* the age on the monotonic clock, if the wall clock looks sane */
			age = time(NULL) - s->reg_time;
			if (s->reg_time > 0 && age >= 0 && age < mono())
				s->reg_mono = mono() - age;
		}
		if (json_object_object_get_ex(e, "reg_mono", &v) &&
		    json_object_get_int64(v) > 0 && json_object_get_int64(v) <= (int64_t)mono())
			s->reg_mono = (time_t)json_object_get_int64(v);
		/* absent in files of older versions: unknown, it is sent once */
		if (json_object_object_get_ex(e, "mesh_given", &v))
			s->mesh_given = json_object_get_int(v) != 0;
		if (json_object_object_get_ex(e, "cap_slave", &v))
			jset(&s->cap_slave, json_object_get(v));
		if (json_object_object_get_ex(e, "cap_bin", &v))
			jset(&s->cap_bin, json_object_get(v));
		if (json_object_object_get_ex(e, "br0", &v) &&
		    json_object_is_type(v, json_type_object))
			jset(&s->br0, json_object_get(v));
		/* registered, offline until the slave talks or answers again */
		s->registered = true;
		s->last_push = time(NULL);
		rp_log(LOG_NOTICE, "restored stock slave %s at %s", s->mac_str, ip);
	}
	json_object_put(arr);
}

static json_object *build_cap_reply(void)
{
	json_object *root = json_object_new_object();
	json_object *p = json_object_new_object();
	json_object *mc = json_object_new_array();
	json_object *bc = json_object_new_array();
	char tmp[96];
	size_t i;

	for (i = 0; i < cfg.n_master_cap; i++) {
		const char *n = rp_event_name(cfg.master_cap[i]);

		if (!n)
			continue;
		snprintf(tmp, sizeof(tmp), "%u/%s", cfg.master_cap[i], n);
		json_object_array_add(mc, json_object_new_string(tmp));
	}
	for (i = 0; i < cfg.n_binary_cmpt; i++) {
		const char *n = rp_event_name(cfg.binary_cmpt[i]);

		if (n)
			json_object_array_add(bc, json_object_new_string(n));
	}
	json_object_object_add(root, "rpcMethod", json_object_new_string("Response"));
	json_object_object_add(p, "CmdType", json_object_new_string("ROOMPON_SLAVE_REPORT_CAP"));
	json_object_object_add(p, "Status", json_object_new_string("0"));
	json_object_object_add(p, "MasterCapInStr", mc);
	json_object_object_add(p, "BinaryCmptlist", bc);
	json_object_object_add(root, "parameter", p);
	return root;
}

/*
 * A station joined or left the slave, for its zmesh node at the next tick.
 * Joins are reported once: repeating them claims the station back for the
 * slave, and zmeshd deauthenticates it from the AP it moved to.
 */
static void sta_note(struct rp_slave *s, const char *key, bool joined)
{
	if (!json_object_object_get_ex(s->sta_ev, key, NULL) &&
	    json_object_object_length(s->sta_ev) >= RP_MAX_STA_EV)
		return;
	json_object_object_add(s->sta_ev, key, json_object_new_boolean(joined));
}

static void handle_json(const char *js, struct in_addr peer, struct in_addr local,
			struct rp_conn *c)
{
	json_object *root, *p, *resp = NULL, *v;
	const char *method, *cmd, *mac;
	struct rp_slave *s = NULL;
	char ipbuf[INET_ADDRSTRLEN];

	root = json_tokener_parse(js);
	if (!root || !json_object_is_type(root, json_type_object)) {
		stat_frames_bad++;
		rp_log(LOG_INFO, "bad JSON from %s", inet_ntop(AF_INET, &peer, ipbuf, sizeof(ipbuf)));
		if (root)
			json_object_put(root);
		return;
	}
	method = jstr(root, "rpcMethod");
	if (!json_object_object_get_ex(root, "parameter", &p) ||
	    !json_object_is_type(p, json_type_object)) {
		rp_log_json("rx unhandled", NULL, js);
		json_object_put(root);
		return;
	}
	cmd = jstr(p, "CmdType");
	mac = jstr(p, "MAC");
	rp_log_json("rx", mac, js);
	if (!cmd || (method && strcmp(method, "Post"))) {
		json_object_put(root);
		return;
	}
	if (!json_fits(p, RP_KEEP_REPORT)) {
		stat_frames_bad++;
		rp_log(LOG_INFO, "oversized %.40s from %s ignored", cmd,
		       inet_ntop(AF_INET, &peer, ipbuf, sizeof(ipbuf)));
		json_object_put(root);
		return;
	}

	if (!strcmp(cmd, "ROOMPON_SLAVE_REPORT_CAP")) {
		s = slave_get(mac);
		if (s && slave_held(s, peer)) {
			rp_log(LOG_WARNING, "REPORT_CAP for %s from %s ignored: slave is up at another address",
			       s->mac_str, inet_ntop(AF_INET, &peer, ipbuf, sizeof(ipbuf)));
			s = NULL;
		}
		if (s) {
			/* The slave (re)joins: REPORT_CAP, then BR0_ADDRESS. */
			s->rejoin = true;
			s->reboot_at = 0;
			touch_slave(s, peer, local);
			if (json_object_object_get_ex(p, "SlaveApiCapInStr", &v))
				jset(&s->cap_slave, json_object_get(v));
			if (json_object_object_get_ex(p, "BinaryCmptlist", &v))
				jset(&s->cap_bin, json_object_get(v));
			if (s->registered)
				state_save();
		}
		resp = build_cap_reply();
	} else if (!strcmp(cmd, "ROOMPON_SLAVE_REPORT_BR0_ADDRESS")) {
		const char *br0 = jstr(p, "BR0_Address");
		json_object *copy, *pp;

		s = slave_get(mac);
		if (s && slave_held(s, peer)) {
			/* Kept for the takeover in out_done (see slave_held). */
			rp_log(LOG_WARNING, "BR0_ADDRESS for %s from %s held: slave is up at another address",
			       s->mac_str, inet_ntop(AF_INET, &peer, ipbuf, sizeof(ipbuf)));
			s->pending_ip = peer;
			copy = json_object_new_object();
			json_object_object_foreach(p, k0, val0)
				json_object_object_add(copy, k0, json_object_get(val0));
			jset(&s->pending_br0, copy);
			/*
			 * Settle the claim soon: the next send to the current
			 * address keeps it (success) or moves it (failure). The
			 * registration push, rate-limited as below.
			 */
			if (!s->reg_timer.pending) {
				time_t el = time(NULL) - s->last_push;

				rp_tmo_set(&s->reg_timer, (el < 0 || el >= 10) ? 300 :
						  (int)(10 - el) * 1000 + 300);
			}
			s = NULL;
		}
		if (s) {
			/*
			 * The G1615 sends REPORT_CAP and BR0_ADDRESS when it joins
			 * (boot, fibre back), not periodically: with a real one the
			 * master got no frame in 30 min besides the poll answers.
			 * After a CAP, or from a slave that was offline or silent
			 * past offline_timeout, it is a new registration.
			 */
			bool fresh = !s->registered || !s->online || slave_silent(s) || s->rejoin;

			/*
			 * REPORT_CAP sends colon-separated lowercase MAC while
			 * BR0_ADDRESS sends the 12-char uppercase MAC used in
			 * MF Parameter.MAC; prefer the BR0_ADDRESS spelling.
			 */
			if (mac && *mac)
				read_mac_str(mac, s->mac_str, sizeof(s->mac_str));
			s->reboot_at = 0;
			touch_slave(s, peer, local);
			/*
			 * Talk back to the address the report came from: the stock
			 * slave connects from its br0 address and listens on
			 * 0.0.0.0:23002, so BR0_Address is only checked (an
			 * unauthenticated peer must not point the master's sends
			 * elsewhere; own design).
			 */
			{
				struct in_addr b;

				if (br0 && (inet_pton(AF_INET, br0, &b) != 1 ||
					    b.s_addr != peer.s_addr) && peer.s_addr)
					rp_log(LOG_WARNING, "slave %s reports BR0_Address %s, using its source address",
					       s->mac_str, br0);
			}
			if (peer.s_addr)
				s->ip = peer;
			else if (br0)
				(void)inet_pton(AF_INET, br0, &s->ip);
			s->pending_ip.s_addr = 0;
			jset(&s->pending_br0, NULL);
			copy = json_object_new_object();
			json_object_object_foreach(p, k, val)
				json_object_object_add(copy, k, json_object_get(val));
			jset(&s->br0, copy);
			s->rejoin = false;
			if (fresh) {
				rp_log(LOG_NOTICE, "stock slave %s %s at %s", s->mac_str,
				       s->registered ? "registered again" : "registered",
				       inet_ntop(AF_INET, &s->ip, ipbuf, sizeof(ipbuf)));
				s->registered = true;
				s->mesh_given = -1;	/* until the push below reaches it */
				s->reg_time = time(NULL);
				s->reg_mono = mono();
				slave_notify(s, "slave.registered", NULL);
				if (!s->online) {
					s->online = true;
					slave_notify(s, "slave.online", NULL);
				}
			}
			state_save();
			/*
			 * Stock runs the pushes per report; rate-limit to 10 s.
			 * A report inside the window is pushed when it ends, not
			 * dropped: the G1615 reports again once its LAN route is
			 * back, and its WAN LED stays off until it is pushed.
			 */
			{
				time_t el = time(NULL) - s->last_push;

				if (fresh || el < 0 || el >= 10)
					rp_tmo_set(&s->reg_timer, 300);
				else if (!s->reg_timer.pending)
					rp_tmo_set(&s->reg_timer,
							  (int)(10 - el) * 1000 + 300);
			}
		}
		/* Stock answer has no rpcMethod (AV5 0x21dc0). */
		resp = json_object_new_object();
		pp = json_object_new_object();
		json_object_object_add(pp, "CmdType",
				       json_object_new_string("ROOMPON_SLAVE_REPORT_BR0_ADDRESS"));
		json_object_object_add(pp, "Status", json_object_new_string("0"));
		json_object_object_add(resp, "parameter", pp);
	} else if (!strcmp(cmd, "ROOMPON_SLAVE_REPORT_STA_INFO")) {
		const char *parent = jstr(p, "ParentMac");
		const char *off = jstr(p, "Ifoffline");
		uint8_t pm[6], sm[6];
		char key[18];

		if (parent && !rp_mac_parse(parent, pm))
			s = slave_find(pm);
		if (!s)
			s = slave_find_ip(peer);
		if (s && slave_held(s, peer))
			s = NULL;
		if (s && mac && !rp_mac_parse(mac, sm)) {
			touch_slave(s, peer, local);
			rp_mac_fmt17(sm, key);
			if (off && !strcmp(off, "true")) {
				if (json_object_object_get_ex(s->sta, key, NULL))
					sta_note(s, key, false);
				json_object_object_del(s->sta, key);
			} else if (!json_fits(p, RP_KEEP_STA)) {
				rp_log(LOG_INFO, "oversized station report from %s ignored",
				       s->mac_str);
			} else if (!json_object_object_get_ex(s->sta, key, NULL) &&
				   json_object_object_length(s->sta) >= RP_MAX_STA) {
				rp_log(LOG_INFO, "station table of %s full, ignoring %s",
				       s->mac_str, key);
			} else {
				json_object *e = json_object_new_object();

				json_object_object_foreach(p, k, val)
					if (strcmp(k, "CmdType"))
						json_object_object_add(e, k, json_object_get(val));
				json_object_object_add(e, "time",
						       json_object_new_int64((int64_t)time(NULL)));
				json_object_object_add(s->sta, key, e);
				sta_note(s, key, true);
			}
		}
		/* Stock answer: {"Status":"0"} only (AV5 0x1a1c0). */
		resp = json_object_new_object();
		json_object_object_add(resp, "Status", json_object_new_string("0"));
	} else {
		rp_log(LOG_INFO, "unknown CmdType %s", cmd);
	}

	if (resp) {
		if (c)
			conn_reply(c, resp);
		json_object_put(resp);
	}
	json_object_put(root);
}

/* ------------------------------------------------------------------ */
/* inbound binary events                                               */

static void store_raw_event(struct rp_slave *s, uint32_t ev, const uint8_t *b, size_t len)
{
	static const char hx[] = "0123456789abcdef";
	json_object *e = json_object_new_object();
	char key[12];
	size_t n = len > RP_MAX_RAW_EVENT ? RP_MAX_RAW_EVENT : len, i;
	char *hex;

	/* event numbers past the table are not kept: the list stays bounded */
	if (ev >= RP_EV_MAX) {
		json_object_put(e);
		return;
	}
	hex = malloc(n * 2 + 1);
	if (hex) {
		for (i = 0; i < n; i++) {
			hex[i * 2] = hx[b[i] >> 4];
			hex[i * 2 + 1] = hx[b[i] & 15];
		}
		hex[n * 2] = '\0';
		json_object_object_add(e, "hex", json_object_new_string(hex));
		free(hex);
	}
	json_object_object_add(e, "len", json_object_new_int((int)len));
	json_object_object_add(e, "time", json_object_new_int64((int64_t)time(NULL)));
	snprintf(key, sizeof(key), "%u", ev);
	json_object_object_add(s->events, key, e);
}

static json_object *parse_body_json(const uint8_t *b, size_t len)
{
	char *txt;
	json_object *o;
	size_t n = len;

	while (n && b[n - 1] == '\0')
		n--;
	if (!n || memchr(b, '\0', n))
		return NULL;
	txt = malloc(n + 1);
	if (!txt)
		return NULL;
	memcpy(txt, b, n);
	txt[n] = '\0';
	o = json_tokener_parse(txt);
	free(txt);
	if (o && !json_object_is_type(o, json_type_object)) {
		json_object_put(o);
		o = NULL;
	}
	return o;
}

/*
 * ZSCP alarm (event 12), G1615 zscp_notify_slave_event / Zscp_Alarm_Proc:
 * cJSON_Print text {"eventName":<name>,"eventType":"ALARM"|"EVENT",
 * "timeInterval","parameters":{..},"sn"}, names from table 0x6A3C0
 * (FSU_UPLINK_PON_EXCEPTION, FSU_WIFI_NAME_CONFLICT, FSU_WIFI_BSSID_CONFLICT,
 * STA_WLAN_DEV_REFUSED, FSU_TEMP_ABNORMAL...); "<name>_CLEAR" clears
 * <name>. ALARMs are kept as active until cleared; all go to the history.
 *
 * Active alarms are keyed by name + instance field. Stock builds the raise
 * and its _CLEAR from the same record, so the field is the same in both:
 * cspd sends FSU_UPLINK_PON_EXCEPTION[_CLEAR] with parameters.reason
 * TRANSMIT_OPTICAL_POWER or RECEIVE_OPTICAL_POWER (two instances). For the
 * WiFi conflicts BSSID is inferred, not traced to the FSU sender: the AV5
 * FMU twin zscp_deal_wifi_{name,bssid}_conflict(rec, raise) fills SSID and
 * BSSID from one record for raise and clear, and the fttr builders have the
 * same layout. SSID_NAME is not used: a name conflict is fixed by renaming.
 * Other names have one instance. A _CLEAR without the field (or with an
 * all-zero BSSID) clears every instance of the name.
 */
static const char *zscp_alarm_inst(const char *name, json_object *o)
{
	json_object *p;
	const char *f = NULL, *v;

	if (strstr(name, "PON_EXCEPTION"))
		f = "reason";
	else if (strstr(name, "_WIFI_NAME_CONFLICT") ||
		 strstr(name, "_WIFI_BSSID_CONFLICT"))
		f = "BSSID";
	if (!f || !json_object_object_get_ex(o, "parameters", &p))
		return "";
	v = jstr(p, f);
	if (!v || !strcmp(v, "00:00:00:00:00:00"))
		return "";
	return v;
}

static void zscp_alarm(struct rp_slave *s, json_object *o)
{
	const char *name = jstr(o, "eventName"), *type = jstr(o, "eventType");
	const char *inst;
	size_t nl;
	/* off the zmeshd stack (single threaded) */
	static char del[RP_MAX_ALARMS][160];
	char base[96], key[160];
	int nd = 0, i;

	if (!name || !*name)
		return;
	nl = strlen(name);
	if (nl >= sizeof(base))	/* stock names fit in 64 bytes */
		return;
	if (nl > 6 && !strcmp(name + nl - 6, "_CLEAR")) {
		snprintf(base, sizeof(base), "%.*s", (int)(nl - 6), name);
		inst = zscp_alarm_inst(base, o);
		json_object_object_foreach(s->alarms_active, k, v) {
			const char *vn = jstr(v, "eventName"), *vi;

			if (nd >= RP_MAX_ALARMS || !vn || strcmp(vn, base))
				continue;
			vi = zscp_alarm_inst(base, v);
			if (*inst && *vi && strcasecmp(inst, vi))
				continue;
			snprintf(del[nd++], sizeof(del[0]), "%s", k);
		}
		for (i = 0; i < nd; i++) {
			json_object_object_del(s->alarms_active, del[i]);
			rp_log(LOG_NOTICE, "slave %s alarm %s cleared", s->mac_str, del[i]);
		}
		if (!nd)
			rp_log(LOG_DEBUG, "slave %s alarm %s [%s] clear: not active",
			       s->mac_str, base, inst);
		return;
	}
	if (type && strcmp(type, "ALARM"))
		return;
	inst = zscp_alarm_inst(name, o);
	if (*inst) {
		snprintf(key, sizeof(key), "%s|%s", name, inst);
		for (char *c = key + strlen(name) + 1; *c; c++)
			if (*c >= 'a' && *c <= 'z')
				*c -= 'a' - 'A';
	} else {
		snprintf(key, sizeof(key), "%s", name);
	}
	if (!json_fits(o, RP_KEEP_ALARM) ||
	    (!json_object_object_get_ex(s->alarms_active, key, NULL) &&
	     json_object_object_length(s->alarms_active) >= RP_MAX_ALARMS))
		return;
	rp_log(LOG_NOTICE, "slave %s alarm %s raised", s->mac_str, key);
	json_object_object_add(s->alarms_active, key, json_object_get(o));
}

/*
 * MF alarm (event 30, ID_FTTR_MF_ALARM_S_TO_M). The stock G1615 sends one
 * name on it: AP_UPLINK_PON_EXCEPTION from cspd's optical power monitor
 * (OpticalTx/RxpwerControl in sub_2B948), through fttr_trans_mf_alarm and
 * mf_agent's fttr_alarm_json_create_optical. cJSON_Print text
 * {"eventName","eventType":"ALARM","timeInterval":"0","parameters":
 * {"reason":"TRANSMIT_OPTICAL_POWER"|"RECEIVE_OPTICAL_POWER","power":"%.2f",
 * "threshold":"<low alarm>-<high alarm>"},"sn"}, all values strings, each
 * from a 64-byte field of cspd's record. One raise per excursion from the
 * normal state, at most one per hour per slave (cspd's MF window).
 *
 * There is no AP_UPLINK_PON_EXCEPTION_CLEAR anywhere in the stock slave, so
 * this is kept as "last exception seen" per reason, not in alarms_active
 * (it would never go away). Active and clear stay with the FSU twin that
 * cspd sends at the same time on event 12 (zscp_alarm). Stock limit: cspd
 * lets one ZSCP alarm through per 24 h, raise and _CLEAR sharing the same
 * timestamp, so a FSU _CLEAR within 24 h of the raise is dropped on the
 * slave and the FSU active entry normally stays.
 * No clear from polled power either: threshold is always the alarm pair
 * while a warn threshold may have fired, and resume has hysteresis.
 * The stock AV5 master only forwards it to the cloud and sends no ack;
 * neither do we.
 */
static void mf_alarm(struct rp_slave *s, json_object *o)
{
	const char *name = jstr(o, "eventName"), *v;
	json_object *p, *e, *old, *c;
	char reason[64], power[64], thr[64], key[64];
	int count = 1;
	char *k;

	if (!name || strcmp(name, "AP_UPLINK_PON_EXCEPTION"))
		return;
	if (!json_object_object_get_ex(o, "parameters", &p) ||
	    !json_object_is_type(p, json_type_object))
		return;
	v = jstr(p, "reason");
	if (!v || !*v)
		return;
	snprintf(reason, sizeof(reason), "%s", v);
	v = jstr(p, "power");
	snprintf(power, sizeof(power), "%s", v ? v : "");
	v = jstr(p, "threshold");
	snprintf(thr, sizeof(thr), "%s", v ? v : "");
	snprintf(key, sizeof(key), "%s", reason);
	for (k = key; *k; k++)
		if (*k >= 'a' && *k <= 'z')
			*k -= 'a' - 'A';
	rp_log(LOG_WARNING, "slave %s uplink PON exception: %s power %s dBm (threshold %s)",
	       s->mac_str, reason, power, thr);
	if (json_object_object_get_ex(s->uplink_pon, key, &old)) {
		if (json_object_object_get_ex(old, "count", &c))
			count = json_object_get_int(c) + 1;
	} else if (json_object_object_length(s->uplink_pon) >= RP_MAX_UPLINK_PON) {
		rp_log(LOG_DEBUG, "slave %s uplink PON reason %s not kept: table full",
		       s->mac_str, key);
		return;
	}
	e = json_object_new_object();
	json_object_object_add(e, "reason", json_object_new_string(reason));
	json_object_object_add(e, "power", json_object_new_string(power));
	json_object_object_add(e, "threshold", json_object_new_string(thr));
	json_object_object_add(e, "time", json_object_new_int64((int64_t)time(NULL)));
	json_object_object_add(e, "count", json_object_new_int(count));
	json_object_object_add(s->uplink_pon, key, e);
}

/* ZSCP performance data answer (event 44): kept per field id, raw. */
static void zscp_perf(struct rp_slave *s, const uint8_t *b, size_t len)
{
	static const char hx[] = "0123456789abcdef";
	const uint8_t *msg;
	size_t mlen, i;
	uint32_t field;
	json_object *e;
	struct rp_mf *m, *tmp;
	char key[12], *hex;

	if (rp_perf_parse(b, len, &field, &msg, &mlen)) {
		stat_frames_bad++;
		return;
	}
	snprintf(key, sizeof(key), "%u", field);
	if (mlen > RP_MAX_RAW_EVENT)
		mlen = RP_MAX_RAW_EVENT;
	hex = malloc(mlen * 2 + 1);
	if (!hex)
		return;
	for (i = 0; i < mlen; i++) {
		hex[i * 2] = hx[msg[i] >> 4];
		hex[i * 2 + 1] = hx[msg[i] & 15];
	}
	hex[mlen * 2] = '\0';
	e = json_object_new_object();
	json_object_object_add(e, "field", json_object_new_int64(field));
	json_object_object_add(e, "len", json_object_new_int((int)(len - 10)));
	/* packed protobuf-c message; the schema is not known here */
	json_object_object_add(e, "gpb_hex", json_object_new_string(hex));
	json_object_object_add(e, "time", json_object_new_int64((int64_t)time(NULL)));
	free(hex);
	/* The caller gets its answer even when the store is full. */
	list_for_each_entry_safe(m, tmp, &mf_pending, list) {
		if (m->proto != CH_PERF || memcmp(m->mac, s->mac, 6) || strcmp(m->seq, key))
			continue;
		req_finish(m, e, NULL);
		break;
	}
	if (json_object_object_get_ex(s->perf, key, NULL) ||
	    json_object_object_length(s->perf) < RP_MAX_PERF)
		json_object_object_add(s->perf, key, e);
	else
		json_object_put(e);
}

/*
 * Event 15: what a stock slave sends in place of the JSON STA_INFO once it
 * got our link info "1;" (event 14, G1615 cspd 0xe5cac, G2715V6 0xee8b4):
 * {"StaList":[{"Mac","IF","Active":"1"|"0","DT",["UpNegRate","DownNegRate"]}],
 *  "PMac","Ver":"1"}, DT = seconds since the station came. One entry per join
 * or leave, and the whole list once after event 14. An entry with a high DT is
 * from that list: such a Wi-Fi station is counted but not reported to the
 * node, as in sta_list_store. The stock master compares DT for the same reason
 * (AV5 fttr 0x14b4c).
 */
#define RP_STA_FRESH	30

static void sta_event(struct rp_slave *s, json_object *root)
{
	static const char *const keys[][2] = {
		{ "IF", "Interface" },
		{ "UpNegRate", "upLinkNegotiationRate" },
		{ "DownNegRate", "downLinkNegotiationRate" },
	};
	json_object *l;
	size_t i, k;

	if (!json_object_object_get_ex(root, "StaList", &l) ||
	    !json_object_is_type(l, json_type_array)) {
		stat_frames_bad++;
		return;
	}
	for (i = 0; i < json_object_array_length(l); i++) {
		json_object *in = json_object_array_get_idx(l, i), *e, *old = NULL;
		const char *mac, *act, *dt, *v;
		uint8_t sm[6];
		char key[18];
		bool fresh;

		if (!json_object_is_type(in, json_type_object) || !json_fits(in, RP_KEEP_STA))
			continue;
		mac = jstr(in, "Mac");
		act = jstr(in, "Active");
		if (!mac || !act || rp_mac_parse(mac, sm))
			continue;
		rp_mac_fmt17(sm, key);
		json_object_object_get_ex(s->sta, key, &old);
		if (!strcmp(act, "0")) {
			if (old) {
				sta_note(s, key, false);
				json_object_object_del(s->sta, key);
			}
			continue;
		}
		if (strcmp(act, "1"))
			continue;
		if (!old && json_object_object_length(s->sta) >= RP_MAX_STA) {
			rp_log(LOG_INFO, "station table of %s full, ignoring %s", s->mac_str, key);
			continue;
		}
		dt = jstr(in, "DT");
		fresh = dt && strtol(dt, NULL, 10) <= RP_STA_FRESH;
		e = json_object_new_object();
		json_object_object_add(e, "MAC", json_object_new_string(mac));
		/* no signal level in this report: keep the one of the last list */
		if (old && !fresh) {
			json_object_object_foreach(old, ok, ov)
				json_object_object_add(e, ok, json_object_get(ov));
		}
		for (k = 0; k < ARRAY_SIZE(keys); k++)
			if ((v = jstr(in, keys[k][0])))
				json_object_object_add(e, keys[k][1], json_object_new_string(v));
		json_object_object_add(e, "time", json_object_new_int64((int64_t)time(NULL)));
		json_object_object_add(s->sta, key, e);
		if (fresh || (!old && sta_wired(e)))
			sta_note(s, key, true);
	}
}

static void handle_binary(const uint8_t *p, size_t len, struct in_addr peer,
			  struct in_addr local)
{
	struct rp_sevent ev;
	struct rp_slave *s;
	json_object *o;
	char mac[18], *txt;
	size_t tlen;

	if (rp_sevent_parse(p, len, &ev)) {
		stat_frames_bad++;
		return;
	}
	s = slave_find(ev.mac);
	rp_mac_fmt17(ev.mac, mac);
	if (!s) {
		/* Events only follow a registration; keep the first sighting. */
		rp_log(LOG_INFO, "event %u from unknown slave %s", ev.event, mac);
		return;
	}
	if (slave_held(s, peer)) {
		rp_log(LOG_INFO, "event %u for %s from another address ignored", ev.event, mac);
		return;
	}
	touch_slave(s, peer, local);
	rp_log(LOG_DEBUG, "rx event %u (%s) from %s, %zu bytes", ev.event,
	       rp_event_name(ev.event) ? rp_event_name(ev.event) : "?", mac, ev.len);
	store_raw_event(s, ev.event, ev.body, ev.len);

	switch (ev.event) {
	case RP_EV_REPORT_STA_INFO_S_TO_M:
		o = parse_body_json(ev.body, ev.len);
		if (o) {
			sta_event(s, o);
			json_object_put(o);
		}
		break;
	case RP_EV_ZSCP_OPERESP:
		txt = rp_zscp_body_text(ev.body, ev.len, RP_MAX_INFLATE, &tlen);
		o = txt ? json_tokener_parse(txt) : NULL;
		free(txt);
		if (o && json_object_is_type(o, json_type_object)) {
			zscp_handle_resp(s, o);
		} else {
			stat_frames_bad++;
			rp_log(LOG_INFO, "bad ZSCP answer from %s (%zu bytes)", mac, ev.len);
		}
		if (o)
			json_object_put(o);
		break;
	case RP_EV_MF_CMDRESP:
		o = parse_body_json(ev.body, ev.len);
		if (o) {
			rp_log_json("mf rx", s->mac_str,
				    json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
			mf_handle_resp(s, o);
			json_object_put(o);
		}
		break;
	case RP_EV_MF_REPORT:
		o = parse_body_json(ev.body, ev.len);
		if (o) {
			rp_log_json("mf report", s->mac_str,
				    json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
			mf_handle_report(s, o);
			slave_notify(s, "slave.report", s->upgrade);
			json_object_put(o);
		}
		break;
	case RP_EV_ZSCP_PERF_DATA:
		zscp_perf(s, ev.body, ev.len);
		break;
	case RP_EV_MF_ALARM:
	case RP_EV_ZSCP_ALARM:
		o = parse_body_json(ev.body, ev.len);
		if (o) {
			rp_log_json("alarm", s->mac_str,
				    json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
			if (ev.event == RP_EV_ZSCP_ALARM)
				zscp_alarm(s, o);
			else
				mf_alarm(s, o);
			json_object_object_add(o, "event", json_object_new_int((int)ev.event));
			json_object_object_add(o, "time", json_object_new_int64((int64_t)time(NULL)));
			slave_notify(s, "slave.alarm", o);
			if (json_fits(o, RP_KEEP_ALARM))
				json_object_array_add(s->alarms, o);
			else
				json_object_put(o);
			while (json_object_array_length(s->alarms) > RP_MAX_ALARMS)
				json_object_array_del_idx(s->alarms, 0, 1);
		}
		break;
	default:
		break;
	}
}

static void handle_frame(struct rp_frame *f, struct in_addr peer,
			 struct in_addr local, struct rp_conn *c)
{
	char *txt;
	size_t tlen;

	stat_frames_in++;
	switch (f->type) {
	case RP_TYPE_JSON:
		txt = malloc(f->len + 1);
		if (!txt)
			return;
		memcpy(txt, f->payload, f->len);
		txt[f->len] = '\0';
		handle_json(txt, peer, local, c);
		free(txt);
		break;
	case RP_TYPE_ZLIB:
		txt = rp_inflate(f->payload, f->len, RP_MAX_INFLATE, &tlen);
		if (!txt) {
			stat_frames_bad++;
			rp_log(LOG_INFO, "zlib frame failed to inflate");
			return;
		}
		if (c && (f->flags & RP_FRAME_F_STOCK_ZLIB)) {
			c->pad_expect = rp_stock_zlib_pad_len(tlen, f->len + 6);
			c->pad_active = false;
		}
		handle_json(txt, peer, local, c);
		free(txt);
		break;
	case RP_TYPE_BINARY:
		handle_binary(f->payload, f->len, peer, local);
		break;
	default:
		stat_frames_bad++;
		break;
	}
}

/* ------------------------------------------------------------------ */
/* inbound connections on 23003                                        */

static void conn_close(struct rp_conn *c)
{
	rp_fd_delete(&c->fd);
	close(c->fd.fd);
	rp_tmo_cancel(&c->idle);
	list_del(&c->list);
	n_conns--;
	free(c->buf);
	free(c->wbuf);
	free(c);
}

static void conn_flush(struct rp_conn *c)
{
	ssize_t n;

	while (c->woff < c->wlen) {
		n = send(c->fd.fd, c->wbuf + c->woff, c->wlen - c->woff, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR) {
				rp_fd_add(&c->fd, RP_EV_READ | RP_EV_WRITE);
				return;
			}
			free(c->wbuf);
			c->wbuf = NULL;
			c->woff = c->wlen = 0;
			return;
		}
		c->woff += (size_t)n;
	}
	free(c->wbuf);
	c->wbuf = NULL;
	c->wlen = c->woff = 0;
	rp_fd_add(&c->fd, RP_EV_READ);
}

static void conn_reply(struct rp_conn *c, json_object *resp)
{
	const char *js = json_object_to_json_string_ext(resp, JSON_C_TO_STRING_PLAIN);
	size_t jl = strlen(js);
	uint8_t *nb;

	rp_log_json("tx", NULL, js);
	/*
	 * A peer that sends but does not read gets no more answers. wbuf is
	 * freed only once fully sent, so count all of it.
	 */
	if (c->wlen + jl + 5 > RP_MAX_WBUF) {
		rp_log(LOG_INFO, "peer does not read its answers, dropping one");
		return;
	}
	/* Stock answers type 1, uncompressed (PA_JSON_Sender_to_PlugC a3=0). */
	nb = realloc(c->wbuf, c->wlen + jl + 5);
	if (!nb)
		return;
	c->wbuf = nb;
	rp_frame_header(c->wbuf + c->wlen, RP_TYPE_JSON, jl);
	memcpy(c->wbuf + c->wlen + 5, js, jl);
	c->wlen += jl + 5;
	conn_flush(c);
}

static void conn_idle_cb(struct rp_tmo *t)
{
	conn_close(container_of(t, struct rp_conn, idle));
}

static void conn_drain_pad(struct rp_conn *c)
{
	size_t n = 0;

	if (!c->pad_expect || !c->len)
		return;
	if (!c->pad_active) {
		/*
		 * Stock PA_JSON_Sender_to_PlugC(compress=1) sends strlen(json)+5
		 * bytes despite framing only 4 + 2 + zlen bytes, padding the tail
		 * with NULs. Wait for four NULs (flen==0 is never valid) so an
		 * unpadded pipelined frame starting with 00 00 hi lo is not eaten.
		 */
		if (c->len < 4 || c->pad_expect < 4)
			return;
		if (c->buf[0] || c->buf[1] || c->buf[2] || c->buf[3]) {
			c->pad_expect = 0;
			return;
		}
		c->pad_active = true;
	}
	while (n < c->len && n < c->pad_expect && c->buf[n] == 0)
		n++;
	if (n) {
		memmove(c->buf, c->buf + n, c->len - n);
		c->len -= n;
		c->pad_expect -= n;
	}
	if (!c->pad_expect || (c->len && c->buf[0] != 0)) {
		c->pad_expect = 0;
		c->pad_active = false;
	}
}

static void conn_fd_cb(struct rp_fd *u, unsigned int events)
{
	struct rp_conn *c = container_of(u, struct rp_conn, fd);
	struct rp_frame f;
	size_t got = 0;
	ssize_t n;
	int used;

	if (events & RP_EV_WRITE)
		conn_flush(c);
	if (!(events & RP_EV_READ))
		return;
	for (;;) {
		/*
		 * Bounded per poll round: this runs in the zmeshd loop, so a LAN
		 * peer that keeps sending must not hold 1905 and IPC up. The rest
		 * is read on the next round (poll is level-triggered).
		 */
		if (got >= RP_CONN_READ_BUDGET)
			break;
		if (c->len == c->cap) {
			size_t ncap = c->cap ? c->cap * 2 : 4096;
			uint8_t *nb;

			if (ncap > RP_MAX_FRAME + 8) {
				stat_frames_bad++;
				conn_close(c);
				return;
			}
			nb = realloc(c->buf, ncap);
			if (!nb) {
				conn_close(c);
				return;
			}
			c->buf = nb;
			c->cap = ncap;
		}
		n = recv(u->fd, c->buf + c->len, c->cap - c->len, 0);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			break;
		if (n <= 0) {
			conn_close(c);
			return;
		}
		c->len += (size_t)n;
		got += (size_t)n;
		for (;;) {
			conn_drain_pad(c);
			used = rp_frame_parse(c->buf, c->len, RP_MAX_FRAME, &f);
			if (used == 0)
				break;
			if (used < 0) {
				stat_frames_bad++;
				rp_log(LOG_INFO, "bad frame length, closing");
				conn_close(c);
				return;
			}
			c->pad_expect = 0;
			c->pad_active = false;
			rp_log_hex("rx", c->buf, (size_t)used);
			handle_frame(&f, c->peer, c->local, c);
			memmove(c->buf, c->buf + used, c->len - (size_t)used);
			c->len -= (size_t)used;
		}
	}
	rp_tmo_set(&c->idle, RP_CONN_IDLE_MS);
}

static void listen_cb(struct rp_fd *u, unsigned int events)
{
	struct sockaddr_in sa, la;
	socklen_t sl, ll;
	struct rp_conn *c;
	int fd, i;

	(void)events;
	/* the rest of the backlog on the next poll round */
	for (i = 0; i < RP_ACCEPT_BUDGET; i++) {
		sl = sizeof(sa);
		fd = accept4(u->fd, (struct sockaddr *)&sa, &sl, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0)
			return;
		if (n_conns >= RP_MAX_CONN) {
			/* Stock closes the oldest session (LmTcpAcceptSession). */
			struct rp_conn *old = list_first_entry(&conns, struct rp_conn, list);

			conn_close(old);
		}
		c = calloc(1, sizeof(*c));
		if (!c) {
			close(fd);
			continue;
		}
		ll = sizeof(la);
		if (!getsockname(fd, (struct sockaddr *)&la, &ll))
			c->local = la.sin_addr;
		c->peer = sa.sin_addr;
		c->start = time(NULL);
		c->fd.fd = fd;
		c->fd.cb = conn_fd_cb;
		c->idle.cb = conn_idle_cb;
		list_add_tail(&c->list, &conns);
		n_conns++;
		rp_fd_add(&c->fd, RP_EV_READ);
		rp_tmo_set(&c->idle, RP_CONN_IDLE_MS);
	}
}

static int open_listener(void)
{
	struct sockaddr_in sa;
	int fd, one = 1;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (cfg.listen_device[0] &&
	    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, cfg.listen_device,
		       (socklen_t)strlen(cfg.listen_device) + 1)) {
		rp_log(LOG_ERR, "bind to %s: %s", cfg.listen_device, strerror(errno));
		close(fd);
		return -1;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)cfg.listen_port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, 16)) {
		rp_log(LOG_ERR, "listen on %d: %s", cfg.listen_port, strerror(errno));
		close(fd);
		return -1;
	}
	set_nonblock(fd);
	listen_fd.fd = fd;
	listen_fd.cb = listen_cb;
	rp_fd_add(&listen_fd, RP_EV_READ);
	rp_log(LOG_NOTICE, "listening on %s:%d", cfg.listen_device[0] ? cfg.listen_device : "*",
	       cfg.listen_port);
	return 0;
}

/* ------------------------------------------------------------------ */
/* upgrade image server (own design: stock gets UpgURL from the app)   */

static void upg_stop(void)
{
	if (upg.lfd.fd >= 0) {
		rp_fd_delete(&upg.lfd);
		close(upg.lfd.fd);
		upg.lfd.fd = -1;
	}
	if (upg.img >= 0) {
		close(upg.img);
		upg.img = -1;
	}
	upg.path[0] = '\0';
}

/* Runs in the forked child only: its buffers can be static. */
static void upg_serve(int fd, struct in_addr peer)
{
	static char req[1024], buf[16384];
	char hdr[256], want[64];
	ssize_t n;
	size_t got = 0;
	off_t pos = 0;
	struct timeval tv = { .tv_sec = 5 };

	/*
	 * Blocking with timeouts in a child keeps the main loop free while a
	 * 30 MB image goes out.
	 */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	tv.tv_sec = 60;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	while (got < sizeof(req) - 1) {
		n = recv(fd, req + got, sizeof(req) - 1 - got, 0);
		if (n <= 0)
			goto out;
		got += (size_t)n;
		req[got] = '\0';
		if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n"))
			break;
	}
	snprintf(want, sizeof(want), "GET /fw/%s.bin ", upg.token);
	if (upg.allow.s_addr && peer.s_addr != upg.allow.s_addr)
		goto deny;
	if (strncmp(req, want, strlen(want)) || mono() > upg.expires)
		goto deny;
	/* The file upg_start checked, not whatever the path names now. */
	if (upg.img < 0)
		goto deny;
	n = snprintf(hdr, sizeof(hdr),
		     "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n"
		     "Content-Length: %lld\r\nConnection: close\r\n\r\n",
		     (long long)upg.size);
	if (send(fd, hdr, (size_t)n, MSG_NOSIGNAL) != n)
		goto out;
	/* Not past the announced length, should the file have grown since. */
	while (pos < upg.size) {
		size_t len = upg.size - pos < (off_t)sizeof(buf) ?
			     (size_t)(upg.size - pos) : sizeof(buf);
		/* pread: two streams share the file offset of upg.img */
		ssize_t r = pread(upg.img, buf, len, pos), w, o = 0;

		if (r <= 0)
			break;
		pos += r;
		while (o < r) {
			w = send(fd, buf + o, (size_t)(r - o), MSG_NOSIGNAL);
			if (w <= 0)
				goto out;
			o += w;
		}
	}
	goto out;
deny:
	n = snprintf(hdr, sizeof(hdr), "HTTP/1.0 404 Not Found\r\nConnection: close\r\n\r\n");
	if (send(fd, hdr, (size_t)n, MSG_NOSIGNAL) < 0)
		goto out;
out:
	close(fd);
}

/* In a forked child: close all descriptors but keep_a and keep_b. */
static void close_other_fds(int keep_a, int keep_b)
{
	long max = sysconf(_SC_OPEN_MAX);
	int fd;

	if (max <= 0 || max > 65536)
		max = 65536;
	for (fd = 3; fd < (int)max; fd++)
		if (fd != keep_a && fd != keep_b)
			(void)close(fd);
}

/*
 * Free the slots of image streams that ended. zmeshd reaps every child
 * in its loop too (waitpid(-1)) and may come first: a pid that is gone
 * already (ECHILD) is a stream that ended. Only our own pids are waited
 * for here, never -1: the roam.d hooks are zmeshd's.
 */
static void upg_reap(void)
{
	size_t i;
	pid_t r;

	for (i = 0; i < ARRAY_SIZE(upg.kids); i++) {
		if (upg.kids[i] <= 0)
			continue;
		r = waitpid(upg.kids[i], NULL, WNOHANG);
		if (r == upg.kids[i] || (r < 0 && errno == ECHILD))
			upg.kids[i] = 0;
	}
}

/* A free slot in upg.kids, -1 when ARRAY_SIZE(upg.kids) streams run. */
static int upg_kid_slot(void)
{
	size_t i;

	upg_reap();
	for (i = 0; i < ARRAY_SIZE(upg.kids); i++)
		if (upg.kids[i] <= 0)
			return (int)i;
	return -1;
}

static void upg_accept_cb(struct rp_fd *u, unsigned int events)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	pid_t pid;
	int fd, slot;

	(void)events;
	fd = accept4(u->fd, (struct sockaddr *)&sa, &sl, SOCK_CLOEXEC);
	if (fd < 0)
		return;
	if (mono() > upg.expires) {
		close(fd);
		upg_stop();
		return;
	}
	/*
	 * Only the slave being upgraded is served, and by at most two
	 * children: close anyone else's connection before forking (no answer:
	 * the request may not have arrived yet, and closing on it would reset
	 * the connection anyway), so LAN hosts cannot make the daemon fork
	 * once per connection.
	 */
	if (upg.allow.s_addr && sa.sin_addr.s_addr != upg.allow.s_addr) {
		rp_log(LOG_DEBUG, "upgrade server: refusing %s", inet_ntoa(sa.sin_addr));
		close(fd);
		return;
	}
	slot = upg_kid_slot();
	if (slot < 0) {
		rp_log(LOG_INFO, "upgrade server busy, closing a connection from %s",
		       inet_ntoa(sa.sin_addr));
		close(fd);
		return;
	}
	pid = fork();
	if (pid == 0) {
		/*
		 * The child only streams the file: drop every other descriptor
		 * it got from zmeshd (IPC listener, 1905 and hostapd sockets,
		 * our sessions), keep the connection and the checked image.
		 */
		(void)signal(SIGINT, SIG_DFL);
		(void)signal(SIGTERM, SIG_DFL);
		(void)signal(SIGHUP, SIG_DFL);
		close_other_fds(fd, upg.img);
		upg_serve(fd, sa.sin_addr);
		_exit(0);
	}
	close(fd);
	if (pid > 0) {
		upg.kids[slot] = pid;
		rp_log(LOG_NOTICE, "serving upgrade image to %s", inet_ntoa(sa.sin_addr));
	}
}

/*
 * Model token the image must name: the slave's own DeviceType (IGD
 * ModelName, G1615 fttr sub_1BAD8), e.g. "G1615" out of "ZXHN G1615" or
 * "G2715V6" out of "CMCC_G2715V6", else the configured upgrade_model, else
 * empty: the caller refuses then. The header cannot tell a CMCC image from a
 * UNI one; matching the variant is left to the user.
 */
static void slave_model(const struct rp_slave *s, char *out, size_t cap)
{
	const char *dt = s ? jstr(s->br0, "DeviceType") : NULL;
	const char *tok = NULL, *p;

	snprintf(out, cap, "%s", cfg.upgrade_model);
	if (!dt || !*dt)
		return;
	for (p = dt; *p; ) {
		const char *e = p;
		bool digit = false;

		while (*e && *e != ' ' && *e != '_') {
			if (*e >= '0' && *e <= '9')
				digit = true;
			e++;
		}
		if (digit && e - p >= 3 && !tok)
			tok = p;
		p = *e ? e + 1 : e;
	}
	if (tok) {
		size_t n = strcspn(tok, " _");

		if (n >= cap)
			n = cap - 1;
		memcpy(out, tok, n);
		out[n] = '\0';
	}
}

static int upg_start(const char *path, struct in_addr allow, const char *model)
{
	struct sockaddr_in sa;
	struct stat st;
	uint8_t hdr[0x240];
	unsigned char rnd[16];
	int fd, img, one = 1, i;
	FILE *f;

	/*
	 * Keep the descriptor that was checked and serve from it: a path
	 * opened again later may name another file by then. Only a regular
	 * file owned by root (LuCI uploads as root), never through a link.
	 */
	img = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (img < 0)
		return -ENOENT;
	if (fstat(img, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0) {
		close(img);
		return -ENOENT;
	}
	i = (int)pread(img, hdr, sizeof(hdr), 0);
	if (i != (int)sizeof(hdr) || rp_check_stock_image(hdr, sizeof(hdr), model)) {
		close(img);
		return -EINVAL;
	}

	upg_stop();
	f = fopen("/dev/urandom", "r");
	if (!f || fread(rnd, 1, sizeof(rnd), f) != sizeof(rnd)) {
		if (f)
			fclose(f);
		close(img);
		return -EIO;
	}
	fclose(f);
	for (i = 0; i < 16; i++)
		snprintf(upg.token + i * 2, 3, "%02x", rnd[i]);

	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		close(img);
		return -EIO;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	/* Not bound to the LAN bridge it would listen on the WAN side too. */
	if (cfg.listen_device[0] &&
	    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, cfg.listen_device,
		       (socklen_t)strlen(cfg.listen_device) + 1)) {
		rp_log(LOG_ERR, "upgrade server: bind to %s: %s", cfg.listen_device,
		       strerror(errno));
		close(fd);
		close(img);
		return -EIO;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)cfg.upgrade_port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, 4)) {
		close(fd);
		close(img);
		return -EADDRINUSE;
	}
	set_nonblock(fd);
	upg.img = img;
	upg.lfd.fd = fd;
	upg.lfd.cb = upg_accept_cb;
	rp_fd_add(&upg.lfd, RP_EV_READ);
	snprintf(upg.path, sizeof(upg.path), "%s", path);
	upg.allow = allow;
	upg.size = st.st_size;
	upg.expires = mono() + 1800;
	return 0;
}

/* ------------------------------------------------------------------ */
/* WAN LED after a restart, poll, offline check (own design)           */

/*
 * Slaves restored from the state file do not register again while their
 * link stays up: send them the WAN LED on once at start (a build that
 * followed the WAN state may have left it off).
 */
static void wanled_timer_cb(struct rp_tmo *t)
{
	struct rp_slave *s;
	uint8_t led[4];

	(void)t;
	if (!cfg.push_wanled)
		return;
	rp_build_wanled(led, 1);
	list_for_each_entry(s, &slaves, list)
		if (s->registered && slave_supports(s, RP_EV_WANLEDSTATUS))
			send_event(s, RP_EV_WANLEDSTATUS, led, sizeof(led));
}

static void poll_slave(struct rp_slave *s);

/*
 * Offline when nothing came from the slave for offline_timeout s. A slave
 * that took a reboot and did not come back is asked once, so that one that
 * did not reboot gets online again with the poll off, too. The Mesh switch
 * is followed here as well (mesh_sync).
 */
static void health_timer_cb(struct rp_tmo *t)
{
	struct rp_slave *s;

	rp_tmo_set(t, 5000);
	list_for_each_entry(s, &slaves, list) {
		if (s->reboot_at && mono() - s->reboot_at >= RP_REBOOT_MAX_S) {
			s->reboot_at = 0;
			poll_slave(s);
		}
		mesh_sync(s);
		if (!s->online || !slave_silent(s))
			continue;
		s->online = false;
		rp_log(LOG_NOTICE, "slave %s offline: nothing received for %d s", s->mac_str,
		       cfg.offline_timeout);
		slave_notify(s, "slave.offline", NULL);
	}
}

/*
 * Route of a query (own design): MF first; ZSCP when MF is
 * missing on the slave, forced off by force_channel, or as the fallback
 * for one call when MF fails.
 */
struct route {
	const char *method;
	const char *mf;		/* MF CmdType, NULL = ZSCP only */
	const char *zscp;	/* ZSCP CmdType, NULL = MF only */
};

static bool use_mf(struct rp_slave *s, const struct route *r)
{
	if (!r->mf || !slave_supports(s, RP_EV_MF_CMDREQ))
		return false;
	return !(r->zscp && cfg.force_channel == FORCE_ZSCP);
}

/* Ask one slave for its device info (own design). */
static void poll_slave(struct rp_slave *s)
{
	static const struct route r = { "poll", "GET_SFU_INFO", "GET_FSU_INFO" };
	struct rp_mf *m;
	char mac12[13];

	if (!s->registered || poll_pending(s))
		return;
	rp_mac_fmt12(s->mac, mac12);
	if (use_mf(s, &r)) {
		m = req_new(s, CH_MF, r.mf);
		if (!m)
			return;
		if (slave_supports(s, RP_EV_ZSCP_OPEREQ)) {
			snprintf(m->zcmd, sizeof(m->zcmd), "%s", r.zscp);
			m->zkv = json_object_new_object();
			json_object_object_add(m->zkv, "MAC", json_object_new_string(mac12));
		}
	} else if (slave_supports(s, RP_EV_ZSCP_OPEREQ)) {
		/* MAC only sets FSUList.Num (G1615 sub_2B7D4). */
		m = req_new(s, CH_ZSCP, r.zscp);
		if (!m)
			return;
		m->zkv = json_object_new_object();
		json_object_object_add(m->zkv, "MAC", json_object_new_string(mac12));
	} else {
		return;
	}
	req_start(NULL, s, m, 0);
}

/*
 * After a poll answer: ask for the station list too (own design). MF only,
 * the ZSCP list does not name the port.
 */
static void poll_clients(struct rp_slave *s)
{
	static const struct route r = { "poll", "GET_STA_INFO", NULL };
	struct rp_mf *m;

	if (cfg.force_channel == FORCE_ZSCP || !use_mf(s, &r) || poll_pending(s))
		return;
	m = req_new(s, CH_MF, r.mf);
	if (m)
		req_start(NULL, s, m, 0);
}

static void poll_timer_cb(struct rp_tmo *t)
{
	struct rp_slave *s;

	if (cfg.poll_interval <= 0)
		return;
	rp_tmo_set(t, cfg.poll_interval * 1000);
	list_for_each_entry(s, &slaves, list)
		poll_slave(s);
}

/* ------------------------------------------------------------------ */
/* management calls                                                    */

/* counts: list only; info carries alarms_active and uplink_pon in full. */
static void add_slave_summary(struct rp_slave *s, bool counts)
{
	char mac[18], ip[INET_ADDRSTRLEN];
	time_t now = time(NULL);
	const char *keys[] = { "SN", "DeviceType", "Manufacturer", "HardwareVersion",
			       "SoftwareVersion", "UpLinkType", "DhcpName", "SupportedUniPorts" };
	size_t i;

	rp_mac_fmt17(s->mac, mac);
	rp_bb_add_string(&bb, "mac", mac);
	rp_bb_add_string(&bb, "ip", inet_ntop(AF_INET, &s->ip, ip, sizeof(ip)));
	rp_bb_add_bool(&bb, "online", s->online);
	/* took a reboot and is not back yet (online is false) */
	rp_bb_add_bool(&bb, "rebooting", s->reboot_at != 0);
	rp_bb_add_bool(&bb, "registered", s->registered);
	/* s since the last frame from it (none yet: absent) */
	if (s->last_rx)
		rp_bb_add_u32(&bb, "last_seen", (uint32_t)(mono() - s->last_rx));
	/* registration age in s (monotonic: an NTP step does not change it) */
	if (s->reg_mono)
		rp_bb_add_u32(&bb, "since", (uint32_t)(mono() - s->reg_mono));
	else
		rp_bb_add_u32(&bb, "since", s->reg_time && now > s->reg_time ?
				(uint32_t)(now - s->reg_time) : 0);
	rp_bb_add_u32(&bb, "clients", (uint32_t)json_object_object_length(s->sta));
	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		const char *v = jstr(s->br0, keys[i]);

		if (v)
			rp_bb_add_string(&bb, keys[i], v);
	}
	rp_bb_add_bool(&bb, "mf", slave_supports(s, RP_EV_MF_CMDREQ));
	rp_bb_add_bool(&bb, "zscp", slave_supports(s, RP_EV_ZSCP_OPEREQ));
	if (!counts)
		return;
	rp_bb_add_u32(&bb, "alarms_active", (uint32_t)json_object_object_length(s->alarms_active));
	rp_bb_add_u32(&bb, "uplink_pon", (uint32_t)json_object_object_length(s->uplink_pon));
	/* uplink_pon is the last exception seen per reason, never cleared */
	{
		int64_t last = 0;

		json_object_object_foreach(s->uplink_pon, k, v) {
			json_object *t;

			(void)k;
			if (json_object_object_get_ex(v, "time", &t) &&
			    json_object_get_int64(t) > last)
				last = json_object_get_int64(t);
		}
		if (last > 0)
			rp_bb_add_u64(&bb, "uplink_pon_time", (uint64_t)last);
	}
}

enum { A_MAC, A_CMD, A_PARAMS, A_PATH, A_AUTOREBOOT, A_EVENT, A_HEX, A_STATE,
       A_CONFIRM, A_RADIO, A_FIELD, A_FORCE, __A_MAX };
static const struct rp_policy arg_pol[__A_MAX] = {
	[A_MAC] = { "mac", RP_T_STRING },
	[A_CMD] = { "cmd", RP_T_STRING },
	[A_PARAMS] = { "params", RP_T_TABLE },
	[A_PATH] = { "path", RP_T_STRING },
	[A_AUTOREBOOT] = { "autoreboot", RP_T_BOOL },
	[A_EVENT] = { "event", RP_T_INT },
	[A_HEX] = { "hex", RP_T_STRING },
	[A_STATE] = { "state", RP_T_BOOL },
	[A_CONFIRM] = { "confirm", RP_T_STRING },
	[A_RADIO] = { "radio", RP_T_STRING },
	[A_FIELD] = { "field", RP_T_INT },
	[A_FORCE] = { "force", RP_T_BOOL },
};

static struct rp_slave *arg_slave(json_object **tb)
{
	uint8_t mac[6];

	if (!tb[A_MAC] || rp_mac_parse(rp_arg_string(tb[A_MAC]), mac))
		return NULL;
	return slave_find(mac);
}

static bool arg_confirm(json_object **tb, const char *word)
{
	return tb[A_CONFIRM] && !strcmp(rp_arg_string(tb[A_CONFIRM]), word);
}

static const char *force_name(int f)
{
	return f == FORCE_MF ? "mf" : f == FORCE_ZSCP ? "zscp" : "off";
}

static int u_status(struct rp_call *ctx, const char *method, json_object *msg)
{
	(void)ctx; (void)method; (void)msg;
	rp_bb_init(&bb);
	rp_bb_add_bool(&bb, "enabled", cfg.enabled);
	rp_bb_add_bool(&bb, "running", rp_running);
	rp_bb_add_bool(&bb, "listening", listen_fd.fd >= 0);
	rp_bb_add_string(&bb, "device", cfg.listen_device);
	rp_bb_add_u32(&bb, "port", (uint32_t)cfg.listen_port);
	rp_bb_add_u32(&bb, "slaves", (uint32_t)n_slaves);
	rp_bb_add_u32(&bb, "sessions", (uint32_t)n_conns);
	rp_bb_add_u32(&bb, "frames_in", (uint32_t)stat_frames_in);
	rp_bb_add_u32(&bb, "frames_bad", (uint32_t)stat_frames_bad);
	rp_bb_add_u32(&bb, "out_ok", (uint32_t)stat_out_ok);
	rp_bb_add_u32(&bb, "out_fail", (uint32_t)stat_out_fail);
	rp_bb_add_bool(&bb, "push_wanled", cfg.push_wanled);
	rp_bb_add_bool(&bb, "mesh_enable", mesh_enabled());
	rp_bb_add_bool(&bb, "allow_wifi_set", cfg.allow_wifi_set);
	rp_bb_add_bool(&bb, "allow_mf_set", cfg.allow_mf_set);
	rp_bb_add_bool(&bb, "allow_reset", cfg.allow_reset);
	rp_bb_add_u32(&bb, "offline_timeout", (uint32_t)cfg.offline_timeout);
	rp_bb_add_u32(&bb, "mf_timeout", (uint32_t)cfg.mf_timeout);
	rp_bb_add_u32(&bb, "zscp_timeout", (uint32_t)cfg.zscp_timeout);
	rp_bb_add_string(&bb, "force_channel", force_name(cfg.force_channel));
	rp_bb_add_bool(&bb, "upgrade_serving", upg.lfd.fd >= 0);
	return rp_reply(ctx, bb.head);
}

static int u_list(struct rp_call *ctx, const char *method, json_object *msg)
{
	struct rp_slave *s;
	void *a, *t;

	(void)ctx; (void)method; (void)msg;
	rp_bb_init(&bb);
	a = rp_bb_open_array(&bb, "slaves");
	list_for_each_entry(s, &slaves, list) {
		t = rp_bb_open_table(&bb, NULL);
		add_slave_summary(s, true);
		rp_bb_close(&bb, t);
	}
	rp_bb_close(&bb, a);
	return rp_reply(ctx, bb.head);
}

static int u_info(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	json_object *act;

	(void)method;
	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	rp_bb_init(&bb);
	add_slave_summary(s, false);
	if (slave_region(s) >= 0)
		rp_bb_add_u32(&bb, "region_code", (uint32_t)slave_region(s));
	if (s->br0)
		rp_bb_add_json(&bb, "report", s->br0);
	if (s->cap_slave)
		rp_bb_add_json(&bb, "slave_cap", s->cap_slave);
	if (s->cap_bin)
		rp_bb_add_json(&bb, "binary_cmpt", s->cap_bin);
	rp_bb_add_json(&bb, "stations", s->sta);
	if (s->sfu_info)
		rp_bb_add_json(&bb, "sfu_info", s->sfu_info);
	rp_bb_add_json(&bb, "alarms", s->alarms);
	act = json_object_new_array();
	json_object_object_foreach(s->alarms_active, k, v) {
		(void)k;
		json_object_array_add(act, json_object_get(v));
	}
	rp_bb_add_json(&bb, "alarms_active", act);
	json_object_put(act);
	rp_bb_add_json(&bb, "uplink_pon", s->uplink_pon);
	rp_bb_add_json(&bb, "perf", s->perf);
	if (s->upgrade)
		rp_bb_add_json(&bb, "upgrade", s->upgrade);
	rp_bb_add_json(&bb, "events", s->events);
	return rp_reply(ctx, bb.head);
}

/* Explain a refusal to the caller, then the status. */
static int mgmt_refuse(struct rp_call *ctx, struct rp_slave *s, const char *method, const char *err,
		       int status)
{
	rp_bb_init(&bb);
	rp_bb_add_bool(&bb, "ok", 0);
	rp_bb_add_string(&bb, "cmd", method);
	rp_bb_add_string(&bb, "error", err);
	rp_reply(ctx, bb.head);
	rp_log(LOG_INFO, "%s for %s refused: %s", method, s ? s->mac_str : "-", err);
	return status;
}

/* The caller's params table (a new reference), NULL when absent. */
static json_object *params_from(json_object *a)
{
	return a ? json_object_get(a) : NULL;
}

/* Field names in the spelling the checks use (mf_mqtt cJSON keys ignore case). */
static const char *const known_keys[] = {
	"SSIDIndex", "SSID", "ENCRYPT", "PWD", "Enable", "SSIDAdvertisementEnabled",
	"Standard", "RadioType", "TransmitPower", "FrequencyWidth", "Channel",
	"StartTime", "EndTime", "ControlCycle", "LockStatus", "LockReason",
	"Duration", "MAC", "PortIndex", "ScanType", "Type", "AutoChannelEnable",
};

/*
 * Caller params to an object of JSON strings, as mf_mqtt wants them: numbers
 * as decimal text, Enable true/false as "1"/"0", the two *Enable(d) flags
 * as "true"/"false", null dropped; objects, arrays and other booleans are
 * refused. Known keys get their canonical spelling.
 */
static json_object *norm_params(json_object *in, const char **err)
{
	json_object *out = json_object_new_object();
	char num[32];

	*err = NULL;
	if (!in)
		return out;
	if (!json_object_is_type(in, json_type_object)) {
		*err = "params must be a table";
		goto fail;
	}
	json_object_object_foreach(in, k, v) {
		const char *key = k, *val = NULL;
		size_t i;

		for (i = 0; i < ARRAY_SIZE(known_keys); i++)
			if (!strcasecmp(k, known_keys[i]))
				key = known_keys[i];
		if (!strcasecmp(k, "CmdType") || !strcasecmp(k, "SequenceId")) {
			*err = "CmdType and SequenceId are set by the master";
			goto fail;
		}
		switch (json_object_get_type(v)) {
		case json_type_null:
			continue;
		case json_type_string:
			val = json_object_get_string(v);
			break;
		case json_type_int:
			snprintf(num, sizeof(num), "%" PRId64, json_object_get_int64(v));
			val = num;
			break;
		case json_type_double:
			snprintf(num, sizeof(num), "%.15g", json_object_get_double(v));
			val = num;
			break;
		case json_type_boolean:
			if (!strcmp(key, "Enable"))
				val = json_object_get_boolean(v) ? "1" : "0";
			else if (!strcmp(key, "SSIDAdvertisementEnabled") ||
				 !strcmp(key, "AutoChannelEnable"))
				val = json_object_get_boolean(v) ? "true" : "false";
			else {
				*err = "a true/false value is only taken for Enable, SSIDAdvertisementEnabled and AutoChannelEnable";
				goto fail;
			}
			break;
		default:
			*err = "values must be strings, numbers or true/false";
			goto fail;
		}
		if (json_object_object_get_ex(out, key, NULL)) {
			*err = "a field is given twice";
			goto fail;
		}
		/* obj_kv passes 16 fields on; one is left for RadioType or MAC */
		if (json_object_object_length(out) >= 15) {
			*err = "at most 15 fields";
			goto fail;
		}
		json_object_object_add(out, key, json_object_new_string(val));
	}
	return out;
fail:
	json_object_put(out);
	return NULL;
}

static const char *pstr(json_object *o, const char *key)
{
	return jstr(o, key);
}

static void pset(json_object *o, const char *key, const char *val)
{
	json_object_object_add(o, key, json_object_new_string(val));
}

/* Highest SSIDIndex: 4 per WLAN band (WiFiBandsCapability), 8 by default. */
static int slave_ssid_max(struct rp_slave *s)
{
	const char *n = jstr(s->sfu_info, "WiFiBandsCapability");
	int b = n ? atoi(n) : 0;

	return b >= 1 && b <= 4 ? 4 * b : 8;
}

/*
 * Start a query or setting along its route. mfp: MF fields (taken), zkv:
 * ZSCP fields (taken, NULL = the call has no ZSCP form for these fields).
 * zwhy: why there is no ZSCP form, for a refusal on slaves without MF.
 */
static int route_call(struct rp_call *ctx, struct rp_slave *s, const struct route *r, json_object *mfp,
		      json_object *zkv, bool is_set, const char *zwhy)
{
	bool zscp_ok = r->zscp && zkv && slave_supports(s, RP_EV_ZSCP_OPEREQ);
	struct rp_mf *m;

	if (!s->registered) {
		if (mfp)
			json_object_put(mfp);
		if (zkv)
			json_object_put(zkv);
		return RP_ST_NO_DATA;
	}
	if (use_mf(s, r) && !(zscp_ok && cfg.force_channel == FORCE_ZSCP)) {
		m = req_new(s, CH_MF, r->mf);
		if (m && zscp_ok && cfg.force_channel != FORCE_MF) {
			snprintf(m->zcmd, sizeof(m->zcmd), "%s", r->zscp);
			m->zkv = zkv;
			zkv = NULL;
		}
		if (m)
			m->mfp = mfp;
		else if (mfp)
			json_object_put(mfp);
	} else if (zscp_ok) {
		if (mfp)
			json_object_put(mfp);
		m = req_new(s, CH_ZSCP, r->zscp);
		if (m)
			m->zkv = zkv;
		else
			json_object_put(zkv);
		zkv = NULL;
	} else {
		bool forced = cfg.force_channel == FORCE_ZSCP && r->zscp && !zkv &&
			      r->mf && slave_supports(s, RP_EV_MF_CMDREQ);

		if (mfp)
			json_object_put(mfp);
		if (zkv)
			json_object_put(zkv);
		if (forced)
			return mgmt_refuse(ctx, s, r->method, zwhy ? zwhy :
					   "force_channel zscp, and ZSCP has no form of this call",
					   RP_ST_NOT_SUPPORTED);
		if (!r->mf || !slave_supports(s, RP_EV_MF_CMDREQ))
			return mgmt_refuse(ctx, s, r->method, r->zscp && zwhy ? zwhy :
					   r->zscp ? "the slave lists neither MF (event 31) nor ZSCP (event 17)" :
					   "the slave does not list MF (event 31), and ZSCP has no such operation",
					   RP_ST_NOT_SUPPORTED);
		return mgmt_refuse(ctx, s, r->method,
				   "the slave does not list ZSCP (event 17)",
				   RP_ST_NOT_SUPPORTED);
	}
	if (zkv)
		json_object_put(zkv);
	if (!m)
		return RP_ST_UNKNOWN_ERROR;
	m->is_set = is_set;
	return req_start(ctx, s, m, 0);
}

/* Read-only queries with an MF and/or a ZSCP form. */
static const struct route r_sfu = { "sfu_info", "GET_SFU_INFO", "GET_FSU_INFO" };
static const struct route r_pon = { "pon_info", "GET_SFU_UPPON_INFO", "GET_FSU_UPPON_INFO" };
static const struct route r_clients = { "clients", "GET_STA_INFO", "GET_EX_STA_INFO" };
static const struct route r_wifi = { "wifi", "GET_SFU_WIFI_INFO_ALL", "GET_FSU_WLAN_SSID_INFO" };
static const struct route r_radio = { "radio", "GET_FU_RADIO_INFO", "GET_FSU_WLAN_RADIO_INFO" };
static const struct route r_neighbor = { "neighbor", "GET_WIFI_NEIGHBOR", "GET_WIFI_NEIGHBOR" };
static const struct route r_lan = { "lan_info", NULL, "GET_FSU_LAN_INFO" };
static const struct route r_ext = { "ext_clients", NULL, "GET_EX_STA_INFO" };
static const struct route r_set_wifi = { "set_wifi", "SET_FU_WIFI_INFO", "SET_FSU_WLAN_SSID_INFO" };
static const struct route r_set_radio = { "set_radio", "SET_FU_RADIO_INFO", "SET_FSU_WLAN_RADIO_INFO" };
static const struct route r_reboot = { "reboot", "SET_SFU_REBOOT", NULL };
static const struct route r_reset = { "reset", "SET_SFU_RECOVERY", NULL };

static int u_query(struct rp_call *ctx, json_object *msg, const struct route *r)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	json_object *zkv = r->zscp ? json_object_new_object() : NULL;
	char mac12[13];

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s) {
		if (zkv)
			json_object_put(zkv);
		return RP_ST_NOT_FOUND;
	}
	/*
	 * GET_FSU_INFO: MAC = the slave, only sets FSUList.Num. GET_EX_STA_INFO
	 * takes no MAC for the full list (there it filters one station).
	 */
	if (r == &r_sfu) {
		rp_mac_fmt12(s->mac, mac12);
		pset(zkv, "MAC", mac12);
	}
	return route_call(ctx, s, r, NULL, zkv, false, NULL);
}

#define U_QUERY(fn, route)							\
static int fn(struct rp_call *ctx, const char *method, json_object *msg)	\
{										\
	(void)method;								\
	return u_query(ctx, msg, &route);					\
}

U_QUERY(u_sfu_info, r_sfu)
U_QUERY(u_pon_info, r_pon)
U_QUERY(u_clients, r_clients)
U_QUERY(u_wifi, r_wifi)
U_QUERY(u_lan_info, r_lan)

/* Optional params.MAC: one station (12 hex), else all (G1615 0x2a528). */
static int u_ext_clients(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	json_object *in, *p, *zkv;
	const char *err, *sta;
	uint8_t mac[6];
	char mac12[13];

	(void)method;
	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	in = params_from(tb[A_PARAMS]);
	p = norm_params(in, &err);
	if (in)
		json_object_put(in);
	if (!p)
		return mgmt_refuse(ctx, s, method, err, RP_ST_INVALID_ARGUMENT);
	zkv = json_object_new_object();
	sta = pstr(p, "MAC");
	if (sta) {
		if (rp_mac_parse(sta, mac)) {
			json_object_put(p);
			json_object_put(zkv);
			return mgmt_refuse(ctx, s, method, "MAC must be a station MAC",
					   RP_ST_INVALID_ARGUMENT);
		}
		rp_mac_fmt12(mac, mac12);
		pset(zkv, "MAC", mac12);
	}
	json_object_put(p);
	return route_call(ctx, s, &r_ext, NULL, zkv, false, NULL);
}

/*
 * radio (GET_FU_RADIO_INFO) and neighbor (GET_WIFI_NEIGHBOR): MF needs
 * MAC and RadioType ALL, 2.4G or 5G, else -3 (handlers 0x251d4/0x25c0c).
 * "radio" arg or params.RadioType, default ALL. The MF neighbour list is
 * the cached one; ZSCP GET_WIFI_NEIGHBOR takes one band (and ScanType,
 * passed only when given) and may start a scan.
 */
static int radio_query(struct rp_call *ctx, const char *method, json_object *msg, const struct route *r)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	json_object *in, *p, *mfp, *zkv = NULL;
	const char *err, *rt = "ALL", *scan;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	in = params_from(tb[A_PARAMS]);
	p = norm_params(in, &err);
	if (in)
		json_object_put(in);
	if (!p)
		return mgmt_refuse(ctx, s, method, err, RP_ST_INVALID_ARGUMENT);
	if (tb[A_RADIO])
		rt = rp_arg_string(tb[A_RADIO]);
	else if (pstr(p, "RadioType"))
		rt = pstr(p, "RadioType");
	rt = rp_radio_type_norm(rt);
	scan = pstr(p, "ScanType");
	if (!rt || (scan && strcmp(scan, "0") && strcmp(scan, "1") && strcmp(scan, "2"))) {
		json_object_put(p);
		return mgmt_refuse(ctx, s, method,
				   !rt ? "RadioType must be ALL, 2.4G or 5G" : "ScanType must be 0, 1 or 2",
				   RP_ST_INVALID_ARGUMENT);
	}
	mfp = json_object_new_object();
	pset(mfp, "RadioType", rt);
	if (r == &r_radio || strcmp(rt, "ALL")) {
		zkv = json_object_new_object();
		pset(zkv, "RadioType", rt);
		if (r == &r_neighbor && scan)
			pset(zkv, "ScanType", scan);
	}
	json_object_put(p);
	return route_call(ctx, s, r, mfp, zkv, false,
			  "ZSCP GET_WIFI_NEIGHBOR takes one band: give radio 2.4G or 5G");
}

static int u_radio(struct rp_call *ctx, const char *method, json_object *msg)
{
	return radio_query(ctx, method, msg, &r_radio);
}

static int u_neighbor(struct rp_call *ctx, const char *method, json_object *msg)
{
	return radio_query(ctx, method, msg, &r_neighbor);
}

/*
 * MF commands a caller may send through "mf" (G1615 mf_mqtt dispatch table
 * g_slaveMfCmdMap @0x68a00, 23 entries). SET_SFU_REBOOT, SET_SFU_RECOVERY
 * and SET_SFU_UPGRADE have their own methods; SET_SFU_IPTV_PORT is left
 * out (on the slave it rebinds its own IPTV WAN, not what the stock master
 * means by it). TRIGGER_WHOLE_NET_WIFI_CHANNEL_AUTO_SELECT (0x247ec) calls
 * CmWLANTriggerAutoChannel, START_SEGMENT_SPEED (0x22180) replaces the
 * slave's segment list and starts a speed test (ASEND 0x2401 per segment):
 * both are gated like SET_* (allow_mf_set and confirm "set").
 */
static const char *const mf_allowed[] = {
	"GET_SFU_UPPON_INFO", "GET_SFU_LAN_PORT_LIST_INFO", "GET_SFU_INFO",
	"GET_SFU_IPTV_PORT_INFO", "GET_SFU_WIFI_INFO_ALL", "GET_FU_RADIO_INFO",
	"GET_WIFI_NEIGHBOR", "GET_STA_INFO", "GET_FU_LOCKNET_INFO",
	"GET_SEGMENT_SPEED_RESULT", "START_SEGMENT_SPEED",
	"TRIGGER_WHOLE_NET_WIFI_CHANNEL_AUTO_SELECT", "SET_FU_RADIO_INFO",
	"SET_FU_WIFI_TIMER", "SET_FU_LOCKNET_INFO", "SET_FU_GUEST_SSID",
};

/* Commands that change the slave or start traffic on it. */
static bool mf_changes(const char *cmd)
{
	return !strncmp(cmd, "SET_", 4) || !strcmp(cmd, "START_SEGMENT_SPEED") ||
	       !strcmp(cmd, "TRIGGER_WHOLE_NET_WIFI_CHANNEL_AUTO_SELECT");
}

static int u_mf(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	const char *cmd, *err, *kv[2 * 16];
	json_object *in, *p;
	struct rp_mf *m;
	size_t i, n;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!tb[A_CMD])
		return RP_ST_INVALID_ARGUMENT;
	cmd = rp_arg_string(tb[A_CMD]);
	for (i = 0; i < ARRAY_SIZE(mf_allowed); i++)
		if (!strcmp(cmd, mf_allowed[i]))
			break;
	if (i == ARRAY_SIZE(mf_allowed))
		return RP_ST_PERMISSION_DENIED;
	if (mf_changes(cmd)) {
		bool guest = !strcmp(cmd, "SET_FU_GUEST_SSID");

		if (guest ? !cfg.allow_wifi_set : !cfg.allow_mf_set)
			return mgmt_refuse(ctx, s, method, guest ?
					   "allow_wifi_set is off" : "allow_mf_set is off",
					   RP_ST_PERMISSION_DENIED);
		if (!arg_confirm(tb, "set"))
			return mgmt_refuse(ctx, s, method, "needs confirm \"set\"",
					   RP_ST_INVALID_ARGUMENT);
	}
	if (!s->registered)
		return RP_ST_NO_DATA;
	if (!slave_supports(s, RP_EV_MF_CMDREQ))
		return mgmt_refuse(ctx, s, method, "the slave does not list MF (event 31)",
				   RP_ST_NOT_SUPPORTED);
	in = params_from(tb[A_PARAMS]);
	p = norm_params(in, &err);
	if (in)
		json_object_put(in);
	if (!p)
		return mgmt_refuse(ctx, s, method, err, RP_ST_INVALID_ARGUMENT);
	json_object_object_del(p, "MAC");	/* set by the master */
	if ((!strcmp(cmd, "GET_FU_RADIO_INFO") || !strcmp(cmd, "GET_WIFI_NEIGHBOR")) &&
	    !pstr(p, "RadioType"))
		pset(p, "RadioType", "ALL");
	if (pstr(p, "RadioType") && rp_radio_type_norm(pstr(p, "RadioType")))
		pset(p, "RadioType", rp_radio_type_norm(pstr(p, "RadioType")));
	n = obj_kv(p, kv, 16);
	if (rp_mf_check(cmd, kv, n, slave_ssid_max(s), &err)) {
		json_object_put(p);
		return mgmt_refuse(ctx, s, method, err, RP_ST_INVALID_ARGUMENT);
	}
	m = req_new(s, CH_MF, cmd);
	if (!m) {
		json_object_put(p);
		return RP_ST_UNKNOWN_ERROR;
	}
	m->mfp = p;
	m->is_set = mf_changes(cmd);
	return req_start(ctx, s, m, 0);
}

/*
 * reboot (SET_SFU_REBOOT, MF only: ZSCP has no reboot). A timeout does not
 * tell whether the slave went down.
 */
static int u_reboot(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	struct rp_mf *m;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!arg_confirm(tb, "reboot"))
		return mgmt_refuse(ctx, s, method, "needs confirm \"reboot\"",
				   RP_ST_INVALID_ARGUMENT);
	if (!s->registered)
		return RP_ST_NO_DATA;
	if (!slave_supports(s, RP_EV_MF_CMDREQ))
		return mgmt_refuse(ctx, s, method,
				   "the slave does not list MF (event 31); ZSCP has no reboot",
				   RP_ST_NOT_SUPPORTED);
	m = req_new(s, CH_MF, r_reboot.mf);
	if (!m)
		return RP_ST_UNKNOWN_ERROR;
	m->is_set = m->maybe_done = true;
	return req_start(ctx, s, m, 0);
}

/* reset: SET_SFU_RECOVERY without Type, MF only. */
static int u_reset(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	struct rp_mf *m;

	if (!cfg.allow_reset)
		return RP_ST_PERMISSION_DENIED;
	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	if (!arg_confirm(tb, "factory-reset"))
		return RP_ST_INVALID_ARGUMENT;
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!s->registered)
		return RP_ST_NO_DATA;
	if (!slave_supports(s, RP_EV_MF_CMDREQ))
		return mgmt_refuse(ctx, s, method,
				   "the slave does not list MF (event 31); ZSCP has no factory reset",
				   RP_ST_NOT_SUPPORTED);
	m = req_new(s, CH_MF, r_reset.mf);
	if (!m)
		return RP_ST_UNKNOWN_ERROR;
	m->is_set = m->maybe_done = true;
	return req_start(ctx, s, m, 0);
}

/* Common part of set_wifi / set_radio: gate, confirm, normalised params. */
static json_object *set_args(struct rp_call *ctx, const char *method, json_object *msg, bool allowed,
			     const char *gate, struct rp_slave **sp, int *ret)
{
	json_object *tb[__A_MAX];
	json_object *in, *p;
	const char *err;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	*sp = arg_slave(tb);
	if (!*sp) {
		*ret = RP_ST_NOT_FOUND;
		return NULL;
	}
	if (!allowed) {
		*ret = mgmt_refuse(ctx, *sp, method, gate, RP_ST_PERMISSION_DENIED);
		return NULL;
	}
	if (!arg_confirm(tb, "set")) {
		*ret = mgmt_refuse(ctx, *sp, method, "needs confirm \"set\"",
				   RP_ST_INVALID_ARGUMENT);
		return NULL;
	}
	if (!(*sp)->registered) {
		*ret = RP_ST_NO_DATA;
		return NULL;
	}
	in = params_from(tb[A_PARAMS]);
	if (!in) {
		*ret = RP_ST_INVALID_ARGUMENT;
		return NULL;
	}
	p = norm_params(in, &err);
	json_object_put(in);
	if (!p) {
		*ret = mgmt_refuse(ctx, *sp, method, err, RP_ST_INVALID_ARGUMENT);
		return NULL;
	}
	json_object_object_del(p, "MAC");
	return p;
}

/*
 * set_wifi: MF SET_FU_WIFI_INFO (fields SSIDIndex SSID ENCRYPT Enable
 * SSIDAdvertisementEnabled Standard PWD). ZSCP
 * SET_FSU_WLAN_SSID_INFO takes the call when MF is missing or fails, but
 * only for SSID, Enable and SSIDAdvertisementEnabled: its ENCRYPT numbers
 * differ from MF's (MF 1 = open, ZSCP 0 = open), it has no Standard, and
 * it ignores PWD without ENCRYPT. The slave saves to flash on success.
 * Stock syncs Wi-Fi over EasyMesh; this path stays behind allow_wifi_set.
 */
static int u_set_wifi(struct rp_call *ctx, const char *method, json_object *msg)
{
	static const char *const zkeys[] = {
		"SSIDIndex", "SSID", "Enable", "SSIDAdvertisementEnabled",
	};
	struct rp_slave *s;
	json_object *p, *zkv = NULL;
	const char *kv[2 * 16], *err;
	size_t n, i;
	int ret = 0;
	bool zok = true;

	p = set_args(ctx, method, msg, cfg.allow_wifi_set, "allow_wifi_set is off",
		     &s, &ret);
	if (!p)
		return ret;
	n = obj_kv(p, kv, 16);
	if (rp_mf_check("SET_FU_WIFI_INFO", kv, n, slave_ssid_max(s), &err)) {
		json_object_put(p);
		return mgmt_refuse(ctx, s, method, err, RP_ST_INVALID_ARGUMENT);
	}
	json_object_object_foreach(p, k, v) {
		(void)v;
		for (i = 0; i < ARRAY_SIZE(zkeys); i++)
			if (!strcmp(k, zkeys[i]))
				break;
		if (i == ARRAY_SIZE(zkeys))
			zok = false;
	}
	if (zok) {
		zkv = json_object_get(p);
		n = obj_kv(zkv, kv, 16);
		if (rp_zscp_check_ssid_set(kv, n, &err)) {
			json_object_put(zkv);
			zkv = NULL;
		}
	}
	rp_log(LOG_NOTICE, "set_wifi to %s (the slave saves to flash)", s->mac_str);
	return route_call(ctx, s, &r_set_wifi, p, zkv, true,
			  "over ZSCP only SSIDIndex, SSID, Enable and SSIDAdvertisementEnabled can be set");
}

/*
 * set_radio: MF SET_FU_RADIO_INFO (RadioType ALL takes only
 * Enable and TransmitPower). ZSCP SET_FSU_WLAN_RADIO_INFO takes one band
 * and spells Standard differently (b/g/n): the fallback carries
 * RadioType 2.4G/5G with Enable, TransmitPower, Channel and FrequencyWidth
 * when the slave's ZSCP checks would accept them. Behind allow_mf_set.
 */
static int u_set_radio(struct rp_call *ctx, const char *method, json_object *msg)
{
	struct rp_slave *s;
	json_object *p, *zkv = NULL;
	const char *kv[2 * 16], *err, *rt;
	size_t n;
	int ret = 0;

	p = set_args(ctx, method, msg, cfg.allow_mf_set, "allow_mf_set is off", &s, &ret);
	if (!p)
		return ret;
	rt = rp_radio_type_norm(pstr(p, "RadioType"));
	if (rt)
		pset(p, "RadioType", rt);
	n = obj_kv(p, kv, 16);
	if (rp_mf_check("SET_FU_RADIO_INFO", kv, n, 8, &err)) {
		json_object_put(p);
		return mgmt_refuse(ctx, s, method, err, RP_ST_INVALID_ARGUMENT);
	}
	if (!pstr(p, "Standard")) {
		zkv = json_object_get(p);
		n = obj_kv(zkv, kv, 16);
		if (rp_zscp_check_radio_set(kv, n, &err)) {
			json_object_put(zkv);
			zkv = NULL;
		}
	}
	rp_log(LOG_NOTICE, "set_radio to %s (the slave saves to flash)", s->mac_str);
	return route_call(ctx, s, &r_set_radio, p, zkv, true,
			  "over ZSCP only one band (2.4G or 5G), without Standard, can be set");
}

/* Drop the waiting upgrades (one at most), recorded as state with err. */
static void upgrade_drop_pending(struct rp_slave *by, const char *state, const char *err)
{
	struct rp_mf *m, *n;

	list_for_each_entry_safe(m, n, &mf_pending, list) {
		struct rp_slave *o;

		if (m->kind != K_UPGRADE)
			continue;
		o = slave_find(m->mac);
		rp_log(LOG_NOTICE, "upgrade of %s (seq %s) %s: %s (forced upgrade of %s)",
		       o ? o->mac_str : "?", m->seq, state, err, by->mac_str);
		if (o) {
			upgrade_record(o, state, m->seq, NULL, err);
			slave_notify(o, "slave.report", o->upgrade);
		}
		req_free(m);
	}
}

/*
 * upgrade: MF SET_SFU_UPGRADE ("Parameter" with capital P, UpgURL,
 * AutoReboot). The slave never answers it with event 32 (stock mf_mqtt): the
 * call returns once the request is queued, the result comes in event 33
 * matched by SequenceId (info.upgrade). Only one upgrade waits at a time;
 * "force": true drops the waiting one.
 */
static int u_upgrade(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	struct rp_mf *m;
	char url[300], ip[INET_ADDRSTRLEN], model[32];
	struct in_addr local;
	bool force, serving;
	int ret;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!tb[A_PATH])
		return RP_ST_INVALID_ARGUMENT;
	if (!arg_confirm(tb, "upgrade"))
		return mgmt_refuse(ctx, s, method, "needs confirm \"upgrade\"",
				   RP_ST_INVALID_ARGUMENT);
	if (!s->registered)
		return RP_ST_NO_DATA;
	if (!slave_supports(s, RP_EV_MF_CMDREQ))
		return mgmt_refuse(ctx, s, method,
				   "the slave does not list MF (event 31); ZSCP has no upgrade",
				   RP_ST_NOT_SUPPORTED);
	/*
	 * One image server: a second upgrade would end the first one's. force
	 * drops the waiting one (its slave's info.upgrade says "superseded").
	 */
	force = tb[A_FORCE] && rp_arg_bool(tb[A_FORCE]);
	list_for_each_entry(m, &mf_pending, list)
		if (m->kind == K_UPGRADE && !force)
			return mgmt_refuse(ctx, s, method,
					   "an upgrade is still waiting for its result (force overrides)",
					   RP_ST_UNKNOWN_ERROR);
	/* Before upg_start: a failure here leaves a waiting upgrade's server up. */
	local = s->local;
	if (!local.s_addr && local_ipv4(cfg.listen_device, &local))
		return RP_ST_UNKNOWN_ERROR;
	slave_model(s, model, sizeof(model));
	if (!model[0])
		return mgmt_refuse(ctx, s, method,
				   "the slave did not tell its model (set upgrade_model)",
				   RP_ST_INVALID_ARGUMENT);
	serving = upg.lfd.fd >= 0;
	ret = upg_start(rp_arg_string(tb[A_PATH]), s->ip, model);
	/*
	 * upg_start stops the old server before it opens the new one: when
	 * that fails (urandom, socket, bind), a waiting upgrade has lost its
	 * image server. Fail it now rather than at its 1800 s timeout.
	 */
	if (ret && serving && upg.lfd.fd < 0)
		upgrade_drop_pending(s, "failed", "image server replaced");
	if (ret == -EINVAL)
		return RP_ST_INVALID_ARGUMENT;
	if (ret == -ENOENT)
		return RP_ST_UNKNOWN_ERROR;
	if (ret)
		return mgmt_refuse(ctx, s, method, "the image server could not start",
				   RP_ST_UNKNOWN_ERROR);
	upgrade_drop_pending(s, "superseded", "replaced by a forced upgrade");
	/* Stock slave takes http or ftp with a host:port (fttr_get_slave_json_ipv4). */
	snprintf(url, sizeof(url), "http://%s:%d/fw/%s.bin",
		 inet_ntop(AF_INET, &local, ip, sizeof(ip)), cfg.upgrade_port, upg.token);
	m = req_new(s, CH_MF, "SET_SFU_UPGRADE");
	if (!m) {
		upg_stop();
		return RP_ST_UNKNOWN_ERROR;
	}
	m->kind = K_UPGRADE;
	m->is_set = true;
	m->mfp = json_object_new_object();
	pset(m->mfp, "UpgURL", url);
	pset(m->mfp, "AutoReboot", tb[A_AUTOREBOOT] && !rp_arg_bool(tb[A_AUTOREBOOT]) ?
	     "0" : "1");
	/* Same window as the image server. */
	if (req_start(NULL, s, m, 1800)) {
		upg_stop();
		return RP_ST_UNKNOWN_ERROR;
	}
	upgrade_record(s, "started", m->seq, NULL, NULL);
	rp_bb_init(&bb);
	rp_bb_add_bool(&bb, "ok", 1);
	rp_bb_add_string(&bb, "cmd", "SET_SFU_UPGRADE");
	rp_bb_add_string(&bb, "via", "mf");
	rp_bb_add_string(&bb, "state", "started");
	rp_bb_add_string(&bb, "seq", m->seq);
	rp_bb_add_string(&bb, "url", url);
	return rp_reply(ctx, bb.head);
}

/*
 * perf: one ZSCP performance data field (event 44, u32 BE field id) from
 * the slave; the answer is a packed protobuf-c message, returned and kept
 * as hex. Read-only on the slave (zxscp_gpb_Pd_Msg_Proc only collects).
 */
static int u_perf(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	struct rp_mf *m;
	uint32_t field;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!tb[A_FIELD] || (field = rp_arg_u32(tb[A_FIELD])) < 1 || field > 255)
		return RP_ST_INVALID_ARGUMENT;
	if (!s->registered)
		return RP_ST_NO_DATA;
	if (!slave_supports(s, RP_EV_ZSCP_PERF_DATA))
		return mgmt_refuse(ctx, s, method,
				   "the slave does not list ZSCP performance data (event 44)",
				   RP_ST_NOT_SUPPORTED);
	/* The slave would drop its answer. zmesh.po has the translation. */
	if (!memchr(cfg.master_cap, RP_EV_ZSCP_PERF_DATA, cfg.n_master_cap))
		return mgmt_refuse(ctx, s, method,
				   "event 44 is not in the list zmesh.roompon.master_cap, so the "
				   "slave would drop its answer. Set the list to the default events "
				   "(0-23, 30-36, 46, one entry each) plus 44, then let the slave "
				   "register again (reboot it)",
				   RP_ST_NOT_SUPPORTED);
	m = req_new(s, CH_PERF, "ZSCP_PERF_DATA");
	if (!m)
		return RP_ST_UNKNOWN_ERROR;
	snprintf(m->seq, sizeof(m->seq), "%u", field);
	return req_start(ctx, s, m, cfg.zscp_timeout);
}

static int u_wanled(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	uint8_t led[4];

	(void)ctx; (void)method;
	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!tb[A_STATE])
		return RP_ST_INVALID_ARGUMENT;
	rp_build_wanled(led, rp_arg_bool(tb[A_STATE]));
	return send_event(s, RP_EV_WANLEDSTATUS, led, sizeof(led)) ?
		RP_ST_UNKNOWN_ERROR : 0;
}

static int u_resync(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;

	(void)ctx; (void)method;
	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	push_registration(s);
	return 0;
}

/*
 * Debug: raw binary event (hex body). It bypasses every other gate (a raw
 * event 31 or 17 can carry any SET), so it needs confirm "raw".
 */
static int u_push(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;
	uint8_t *body = NULL;
	size_t blen = 0;
	uint32_t ev;
	int ret;

	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	if (!arg_confirm(tb, "raw"))
		return mgmt_refuse(ctx, s, method, "needs confirm \"raw\"",
				   RP_ST_INVALID_ARGUMENT);
	if (!tb[A_EVENT])
		return RP_ST_INVALID_ARGUMENT;
	ev = rp_arg_u32(tb[A_EVENT]);
	if (tb[A_HEX]) {
		body = rp_hex_decode(rp_arg_string(tb[A_HEX]), &blen);
		if (!body || blen > RP_MAX_FRAME - 16) {
			free(body);
			return RP_ST_INVALID_ARGUMENT;
		}
	}
	ret = send_event(s, ev, body, blen);
	free(body);
	return ret ? RP_ST_UNKNOWN_ERROR : 0;
}

static void slave_free(struct rp_slave *s)
{
	struct rp_out *o, *tmp;
	struct rp_mf *m, *mt;

	list_for_each_entry_safe(m, mt, &mf_pending, list)
		if (!memcmp(m->mac, s->mac, 6)) {
			m->zcmd[0] = '\0';
			req_reply(m, NULL, "forgotten", false, NULL, NULL, false);
			req_free(m);
		}
	list_for_each_entry_safe(o, tmp, &s->outq, list) {
		list_del(&o->list);
		out_free(o);
	}
	if (s->active) {
		out_free(s->active);
		s->active = NULL;
		n_out_active--;
	}
	rp_tmo_cancel(&s->reg_timer);
	jset(&s->cap_slave, NULL);
	jset(&s->cap_bin, NULL);
	jset(&s->br0, NULL);
	jset(&s->pending_br0, NULL);
	jset(&s->sta, NULL);
	jset(&s->sta_ev, NULL);
	jset(&s->sfu_info, NULL);
	jset(&s->alarms, NULL);
	jset(&s->alarms_active, NULL);
	jset(&s->uplink_pon, NULL);
	jset(&s->perf, NULL);
	jset(&s->upgrade, NULL);
	jset(&s->events, NULL);
	list_del(&s->list);
	n_slaves--;
	free(s);
}

static int u_forget(struct rp_call *ctx, const char *method, json_object *msg)
{
	json_object *tb[__A_MAX];
	struct rp_slave *s;

	(void)ctx; (void)method;
	rp_args_parse(arg_pol, __A_MAX, tb, msg);
	s = arg_slave(tb);
	if (!s)
		return RP_ST_NOT_FOUND;
	slave_free(s);
	state_save();
	return 0;
}

/* ------------------------------------------------------------------ */
/* config: <run_dir>/roompon-conf.json, written by zmeshd.init from     */
/* zmesh.roompon (same option names)                                   */

/* Option as text (strings as given, numbers and booleans spelt out). */
static const char *copt(json_object *c, const char *name, const char *def)
{
	static char num[4][32];
	static unsigned int slot;
	json_object *v;

	if (!c || !json_object_object_get_ex(c, name, &v) || !v)
		return def;
	if (json_object_is_type(v, json_type_string))
		return json_object_get_string(v);
	if (json_object_is_type(v, json_type_int)) {
		char *b = num[slot++ & 3];

		snprintf(b, sizeof(num[0]), "%" PRId64, json_object_get_int64(v));
		return b;
	}
	if (json_object_is_type(v, json_type_boolean))
		return json_object_get_boolean(v) ? "1" : "0";
	return def;
}

static int uint_opt(json_object *c, const char *name, int def)
{
	const char *v = copt(c, name, NULL);

	return v ? atoi(v) : def;
}

/* list option: an array (or one value) of names or numbers */
static void id_list(json_object *c, const char *name, uint8_t *out,
		    size_t *n, const uint8_t *def, size_t ndef)
{
	json_object *o = NULL;
	size_t i, cnt;

	*n = 0;
	if (!c || !json_object_object_get_ex(c, name, &o) || !o ||
	    !json_object_is_type(o, json_type_array)) {
		memcpy(out, def, ndef);
		*n = ndef;
		return;
	}
	cnt = json_object_array_length(o);
	for (i = 0; i < cnt; i++) {
		const char *e = json_object_get_string(json_object_array_get_idx(o, i));
		int id;

		if (!e)
			continue;
		id = atoi(e);
		if (id < 0 || id >= RP_EV_MAX || !rp_event_name((unsigned int)id))
			id = rp_event_by_name(e);
		if (id >= 0 && *n < RP_EV_MAX)
			out[(*n)++] = (uint8_t)id;
	}
}

static void load_config(json_object *sec)
{
	/*
	 * Stock master: all ids of its table that exist, by name
	 * (fttr_get_current_cap_list). Here: those the module handles and
	 * the end marker; 38..43 and 45 (uplink type, restart, net lock,
	 * RSSI, PON distance) are not sent. 44 (ZSCP performance data, for
	 * debugging) is handled but not sent by default. A G1615 drops its
	 * answer to a master that does not list 44, so the perf call is
	 * refused until list master_cap (zmesh.roompon, replaces this whole
	 * table) names it; the slave must register again after that.
	 */
	static const uint8_t def_cap[] = {
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
		19, 20, 21, 22, 23, 30, 31, 32, 33, 34, 35, 36, 46,
	};
	json_object *o;
	const char *v;
	size_t i;

	for (i = 0; i < cfg.n_extra; i++)
		free(cfg.extra[i].body);
	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = uint_opt(sec, "enabled", 0);
	cfg.require_fttr = uint_opt(sec, "require_fttr", 1);
	snprintf(cfg.listen_device, sizeof(cfg.listen_device), "%s",
		 copt(sec, "listen_device", "br-lan"));
	cfg.listen_port = uint_opt(sec, "listen_port", RP_PORT_MASTER);
	cfg.slave_port = uint_opt(sec, "slave_port", RP_PORT_SLAVE);
	cfg.debug = uint_opt(sec, "debug", 0);
	v = copt(sec, "mesh_enable", "auto");
	cfg.mesh_enable = !strcmp(v, "auto") ? -1 : (atoi(v) ? 1 : 0);
	cfg.push_meshcfg = uint_opt(sec, "push_meshcfg", 1);
	cfg.push_wanled = uint_opt(sec, "push_wanled", 1);
	cfg.push_ouisn = uint_opt(sec, "push_ouisn", 1);
	cfg.push_linkinfo = uint_opt(sec, "push_linkinfo", 1);
	snprintf(cfg.oui, sizeof(cfg.oui), "%s", copt(sec, "oui", ""));
	snprintf(cfg.sn, sizeof(cfg.sn), "%s", copt(sec, "sn", ""));
	cfg.poll_interval = uint_opt(sec, "poll_interval", 60);
	if (cfg.poll_interval < 0)
		cfg.poll_interval = 0;
	/* 6 s: MF then the ZSCP fallback stay well inside LuCI's 30 s wait */
	cfg.mf_timeout = uint_opt(sec, "mf_timeout", 6);
	if (cfg.mf_timeout < 2 || cfg.mf_timeout > 120)
		cfg.mf_timeout = 6;
	/* debug only: "mf" or "zscp" pins the calls both channels can take */
	v = copt(sec, "force_channel", "off");
	cfg.force_channel = !strcmp(v, "mf") ? FORCE_MF :
			    !strcmp(v, "zscp") ? FORCE_ZSCP : FORCE_OFF;
	/* Stock master: ZSCP answer timeout > 7 s (mqttd zscp_resp_timeout_proc). */
	cfg.zscp_timeout = uint_opt(sec, "zscp_timeout", 10);
	if (cfg.zscp_timeout < 8 || cfg.zscp_timeout > 120)
		cfg.zscp_timeout = 10;
	/*
	 * Default: three poll rounds without any frame, plus the time a poll
	 * may take (MF, then ZSCP). Off without the poll: an idle slave sends
	 * nothing on its own.
	 */
	v = copt(sec, "offline_timeout", NULL);
	cfg.offline_timeout = v ? atoi(v) : cfg.poll_interval > 0 ?
		3 * cfg.poll_interval + cfg.mf_timeout + cfg.zscp_timeout : 0;
	if (cfg.offline_timeout < 0)
		cfg.offline_timeout = 0;
	if (cfg.offline_timeout > 0 && cfg.offline_timeout < 10)
		cfg.offline_timeout = 10;
	cfg.out_read_ms = uint_opt(sec, "out_read_ms", 1500);
	if (cfg.out_read_ms < 100 || cfg.out_read_ms > 10000)
		cfg.out_read_ms = 1500;
	cfg.allow_wifi_set = uint_opt(sec, "allow_wifi_set", 0);
	cfg.allow_mf_set = uint_opt(sec, "allow_mf_set", 0);
	cfg.allow_reset = uint_opt(sec, "allow_reset", 0);
	cfg.upgrade_port = uint_opt(sec, "upgrade_port", 23080);
	snprintf(cfg.upgrade_model, sizeof(cfg.upgrade_model), "%s",
		 copt(sec, "upgrade_model", ""));
	id_list(sec, "master_cap", cfg.master_cap, &cfg.n_master_cap, def_cap, sizeof(def_cap));
	id_list(sec, "binary_cmpt", cfg.binary_cmpt, &cfg.n_binary_cmpt,
		rp_binary_cmpt_default, rp_binary_cmpt_default_len);

	if (sec && json_object_object_get_ex(sec, "extra_push", &o) &&
	    json_object_is_type(o, json_type_array)) {
		size_t cnt = json_object_array_length(o);

		for (i = 0; i < cnt; i++) {
			const char *e = json_object_get_string(json_object_array_get_idx(o, i));
			const char *colon = e ? strchr(e, ':') : NULL;
			struct rp_push *p;

			if (!colon || cfg.n_extra >= RP_MAX_PUSHES)
				continue;
			p = &cfg.extra[cfg.n_extra];
			p->event = (uint32_t)atoi(e);
			p->body = rp_hex_decode(colon + 1, &p->len);
			if (p->body)
				cfg.n_extra++;
		}
	}
}

/* ------------------------------------------------------------------ */
/* module life cycle (own design)                                      */

static char run_dir[160];
static char *conf_text;		/* config file as last loaded, "" = none */
static uint32_t conf_gen_seen;
static bool conf_loaded;
static uint64_t listen_retry_ms;	/* next try after the listener failed */

/* Read the config file again; true when it changed (or on the first read). */
static bool config_refresh(void)
{
	char path[200];
	json_object *sec;
	char *txt = NULL;
	long len;
	FILE *f;

	snprintf(path, sizeof(path), "%s/roompon-conf.json", run_dir);
	f = fopen(path, "re");
	if (f) {
		if (!fseek(f, 0, SEEK_END) && (len = ftell(f)) >= 0 && len < 65536 &&
		    !fseek(f, 0, SEEK_SET)) {
			txt = calloc(1, (size_t)len + 1);
			if (txt && fread(txt, 1, (size_t)len, f) != (size_t)len) {
				free(txt);
				txt = NULL;
			}
		}
		fclose(f);
	}
	if (!txt)
		txt = strdup("");
	if (!txt)
		return false;
	if (conf_loaded && conf_text && !strcmp(conf_text, txt)) {
		free(txt);
		return false;
	}
	free(conf_text);
	conf_text = txt;
	conf_loaded = true;
	sec = *txt ? json_tokener_parse(txt) : NULL;
	if (sec && !json_object_is_type(sec, json_type_object)) {
		json_object_put(sec);
		sec = NULL;
	}
	if (*txt && !sec)
		rp_log(LOG_ERR, "%s: not a JSON object, using the defaults", path);
	load_config(sec);
	/* zmeshd.init writes the file only when RoomPON is on */
	if (!sec)
		cfg.enabled = false;
	else
		json_object_put(sec);
	return true;
}

static void rp_stop(void)
{
	size_t i;

	if (!rp_running)
		return;
	rp_running = false;
	upg_stop();
	rp_tmo_cancel(&wanled_timer);
	rp_tmo_cancel(&poll_timer);
	rp_tmo_cancel(&health_timer);
	while (!list_empty(&slaves))
		slave_free(list_first_entry(&slaves, struct rp_slave, list));
	while (!list_empty(&conns))
		conn_close(list_first_entry(&conns, struct rp_conn, list));
	if (listen_fd.fd >= 0) {
		rp_fd_delete(&listen_fd);
		close(listen_fd.fd);
		listen_fd.fd = -1;
	}
	/* calls still waiting get their answer now */
	for (i = 0; i < RP_MAX_TICKETS; i++) {
		if (tickets[i].id && !tickets[i].done) {
			rp_bb_init(&bb);
			rp_bb_add_bool(&bb, "ok", 0);
			rp_bb_add_string(&bb, "error", "RoomPON stopped");
			ticket_done(tickets[i].id, RP_ST_OK, bb.head);
		}
	}
	n_out_active = 0;
	rp_log(LOG_NOTICE, "stopped");
}

static bool syslog_opened;

static void rp_start(void)
{
	if (rp_running)
		return;
	if (!syslog_opened) {
		openlog("zmeshd", LOG_PID | (getenv("ZMESH_LOG_STDERR") ? LOG_PERROR : 0),
			LOG_DAEMON);
		syslog_opened = true;
	}
	if (open_listener()) {
		listen_retry_ms = rp_now_ms() + 5000;
		return;
	}
	rp_running = true;
	state_load();
	wanled_timer.cb = wanled_timer_cb;
	rp_tmo_set(&wanled_timer, 1000);
	poll_timer.cb = poll_timer_cb;
	/* First poll soon: restored slaves show offline until they answer. */
	if (cfg.poll_interval > 0)
		rp_tmo_set(&poll_timer, 5000);
	health_timer.cb = health_timer_cb;
	rp_tmo_set(&health_timer, 5000);
}

/* Whether RoomPON runs: enabled, on an FTTR master, zmeshd controller or mgmt-only. */
static bool rp_wanted(const struct zmesh_mod_host_api *host)
{
	return cfg.enabled && (!cfg.require_fttr || host->fttr_master) &&
	       (host->is_controller || host->mgmt_only);
}

static void rp_maint(const struct zmesh_mod_host_api *host)
{
	bool changed = false;

	if (!run_dir[0]) {
		snprintf(run_dir, sizeof(run_dir), "%s",
			 host->run_dir && host->run_dir[0] ? host->run_dir : "/var/run/zmesh");
		snprintf(state_path, sizeof(state_path), "%s/roompon.json", run_dir);
	}
	host_mesh_enabled = host->mesh_enabled;
	upg_reap();
	if (!conf_loaded || host->conf_gen != conf_gen_seen) {
		conf_gen_seen = host->conf_gen;
		changed = config_refresh();
	}
	/* a changed config restarts RoomPON (not zmeshd) */
	if (rp_running && (changed || !rp_wanted(host)))
		rp_stop();
	if (!rp_running && rp_wanted(host) && rp_now_ms() >= listen_retry_ms)
		rp_start();
}

/* ------------------------------------------------------------------ */
/* zmesh nodes (own design): a registered slave the host admits becomes */
/* (or annotates) a zte_oem node; its 1905 frames land on the same one. */

static bool mac_plus(const uint8_t a[6], const uint8_t b[6], int d)
{
	uint8_t t[6];
	int i, c = d;

	memcpy(t, b, 6);
	for (i = 5; i >= 0 && c; i--) {
		int v = t[i] + c;

		t[i] = (uint8_t)v;
		c = v >> 8;
	}
	return !memcmp(a, t, 6);
}

/* Only zte_oem nodes (or ones no module claimed yet) take RoomPON data. */
static bool node_ours(const struct zmesh_node_ir *nd)
{
	return nd && (!nd->proto_id[0] || !strcmp(nd->proto_id, "zte_oem"));
}

/*
 * The zmesh node of a slave: its MAC, a radio BSSID of it (MAC or MAC+1)
 * or its address, else a new zte_oem node. 23003 has no authentication:
 * nothing is touched unless the host admits the MAC (trusted port such as
 * fttr0, enrolled, pairing window), and nodes of other modules never.
 */
static struct zmesh_node_ir *node_of(const struct zmesh_mod_host_api *host,
				     struct rp_slave *s, struct zmesh_node_ir *nodes,
				     size_t n, bool add, bool *created)
{
	char ip[INET_ADDRSTRLEN];
	struct zmesh_node_ir *nd;
	size_t i;
	uint8_t r;

	if (host->mgmt_only || !host->is_controller)
		return NULL;
	if (host->peer_admitted && !host->peer_admitted(host->host_ctx, s->mac))
		return NULL;
	nd = host->find_node ? host->find_node(host->host_ctx, s->mac) : NULL;
	if (nd)
		return node_ours(nd) ? nd : NULL;
	inet_ntop(AF_INET, &s->ip, ip, sizeof(ip));
	for (i = 0; nodes && i < n; i++) {
		bool hit = s->ip.s_addr && !strcmp(nodes[i].mgmt_ip, ip);

		for (r = 0; !hit && r < nodes[i].radio_count && r < ZMESH_MAX_RADIOS; r++)
			hit = mac_plus(nodes[i].radios[r].bssid, s->mac, 0) ||
			      mac_plus(nodes[i].radios[r].bssid, s->mac, 1);
		if (hit)
			return node_ours(&nodes[i]) ? &nodes[i] : NULL;
	}
	if (!add || !host->find_or_add_node)
		return NULL;
	if (host->is_node_unbound && host->is_node_unbound(host->host_ctx, s->mac) &&
	    !host->pairing_open)
		return NULL;
	nd = host->find_or_add_node(host->host_ctx, s->mac, "zte_oem");
	if (created)
		*created = nd != NULL;
	return node_ours(nd) ? nd : NULL;
}

static void node_annotate(const struct zmesh_mod_host_api *host, struct rp_slave *s,
			  struct zmesh_node_ir *nd)
{
	char ip[INET_ADDRSTRLEN];
	const char *v;

	memcpy(s->node_al, nd->al_mac, 6);
	s->has_node = true;
	if ((v = jstr(s->br0, "SN")) && *v)
		snprintf(nd->serial_number, sizeof(nd->serial_number), "%s", v);
	if ((v = jstr(s->br0, "DeviceType")) && *v)
		snprintf(nd->model, sizeof(nd->model), "%s", v);
	if ((v = jstr(s->br0, "Manufacturer")) && *v)
		snprintf(nd->vendor, sizeof(nd->vendor), "%s", v);
	else if (!nd->vendor[0])
		snprintf(nd->vendor, sizeof(nd->vendor), "ZTE");
	if ((v = jstr(s->br0, "SoftwareVersion")) && *v)
		snprintf(nd->fw_ver, sizeof(nd->fw_ver), "%s", v);
	if ((v = jstr(s->br0, "HardwareVersion")) && *v)
		snprintf(nd->hw_ver, sizeof(nd->hw_ver), "%s", v);
	if (s->ip.s_addr && inet_ntop(AF_INET, &s->ip, ip, sizeof(ip)))
		snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%s", ip);
	/*
	 * Reboot and upgrade of a stock slave go through the RoomPON page (with
	 * its confirm and image checks), not the node actions: only the radio
	 * override is offered here, and only with allow_mf_set.
	 */
	if (slave_supports(s, RP_EV_MF_CMDREQ) && cfg.allow_mf_set)
		nd->caps_mask |= ZMESH_CAP_RADIO_OVERRIDE;
	else
		nd->caps_mask &= (uint16_t)~ZMESH_CAP_RADIO_OVERRIDE;
	/*
	 * Managed and talking: keep it from zmeshd's 60 s ageing (RoomPON polls
	 * every 60 s and has its own offline_timeout).
	 */
	if (s->online && !slave_silent(s)) {
		nd->online = true;
		nd->last_seen_ms = host->now_ms;
	} else if (s->registered && !s->online) {
		nd->online = false;
	}
}

/*
 * A station the slave reported (STA_INFO: MAC, Interface, PowerLevel,
 * up/downLinkNegotiationRate), as a client of its node. No band, IP or
 * host name in that report.
 */
static void node_client(const struct zmesh_mod_host_api *host, const uint8_t al[6],
			const char *key, json_object *e)
{
	struct zmesh_client_ir cli;
	const char *v;
	int n;

	memset(&cli, 0, sizeof(cli));
	if (!host->report_client || rp_mac_parse(key, cli.mac))
		return;
	if (sta_wired(e)) {
		snprintf(cli.conn_type, sizeof(cli.conn_type), "wired");
		snprintf(cli.band, sizeof(cli.band), "LAN");
		cli.source_bit = ZMESH_CLI_SRC_OEM_WIRED;
	} else {
		snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
		cli.source_bit = ZMESH_CLI_SRC_OEM_WIFI;
		if ((v = jstr(e, "PowerLevel")) && (n = atoi(v)) <= -10 && n >= -100)
			cli.signal_dbm = (int8_t)n;
	}
	if ((v = jstr(e, "upLinkNegotiationRate")) && (n = atoi(v)) > 0 && n < 65536)
		cli.rx_mbps = (uint16_t)n;
	if ((v = jstr(e, "downLinkNegotiationRate")) && (n = atoi(v)) > 0 && n < 65536)
		cli.tx_mbps = (uint16_t)n;
	host->report_client(host->host_ctx, al, &cli);
}

/* What changed since the last tick, or every station for a new node (all). */
static void node_clients(const struct zmesh_mod_host_api *host, struct rp_slave *s,
			 const uint8_t al[6], bool all)
{
	const uint8_t oem = ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED;

	if (s->sta_lost && host->prune_node_clients)
		host->prune_node_clients(host->host_ctx, al, oem, UINT64_MAX);
	s->sta_lost = false;
	if (all) {
		json_object_object_foreach(s->sta, k, e)
			node_client(host, al, k, e);
	} else {
		json_object_object_foreach(s->sta_ev, k, joined) {
			json_object *e;
			uint8_t m[6];

			if (!json_object_get_boolean(joined)) {
				if (host->drop_client && !rp_mac_parse(k, m))
					host->drop_client(host->host_ctx, al, m, oem);
			} else if (json_object_object_get_ex(s->sta, k, &e)) {
				node_client(host, al, k, e);
			}
		}
	}
	if (json_object_object_length(s->sta_ev))
		jset(&s->sta_ev, json_object_new_object());
}

static void rp_nodes_sync(const struct zmesh_mod_host_api *host,
			  struct zmesh_node_ir *nodes, size_t n)
{
	struct rp_slave *s;

	list_for_each_entry(s, &slaves, list) {
		struct zmesh_node_ir *nd;
		bool created = false, moved;

		s->has_node = false;
		if (!s->registered)
			continue;
		/*
		 * The slave says when a station leaves; one that is gone cannot,
		 * and after a restart its list starts empty.
		 */
		if ((!s->online || slave_silent(s)) && json_object_object_length(s->sta)) {
			jset(&s->sta, json_object_new_object());
			jset(&s->sta_ev, json_object_new_object());
			s->sta_lost = true;
		}
		/* looked up anew each time: unbinding moves the table */
		nd = node_of(host, s, nodes, n, true, &created);
		if (!nd)
			continue;
		moved = created || memcmp(s->node_al, nd->al_mac, 6);
		node_annotate(host, s, nd);
		node_clients(host, s, nd->al_mac, moved);
	}
}

/* The slave behind a zmesh node (the node its last bridging annotated). */
static struct rp_slave *slave_of_node(const struct zmesh_node_ir *nd)
{
	struct rp_slave *s;

	/* only a node the last tick bridged (admitted, zte_oem) */
	list_for_each_entry(s, &slaves, list)
		if (s->has_node && !memcmp(s->node_al, nd->al_mac, 6))
			return s;
	return NULL;
}

/*
 * RADIO_CFG / TXPOWER from the node page into MF SET_FU_RADIO_INFO, only
 * with allow_mf_set (as the set_radio call). Field values follow the MF
 * checks (rp_mf_check); their effect on the slave is not verified.
 */
static zmesh_err_t radio_action(struct rp_slave *s, const struct zmesh_action_ir *act)
{
	static const struct { const char *in, *out; } bw[] = {
		{ "20", "20M" }, { "40", "40M" }, { "80", "80M" }, { "160", "160M" },
	};
	const char *rt, *kv[2 * 16], *err;
	json_object *p;
	struct rp_mf *m;
	size_t n, i;

	if (!cfg.allow_mf_set || !s->registered || !slave_supports(s, RP_EV_MF_CMDREQ))
		return ZMESH_ERR_UNSUPPORTED;
	if (act->band == 0)
		rt = "2.4G";
	else if (act->band == 1)
		rt = "5G";
	else
		return ZMESH_ERR_INVAL;
	p = json_object_new_object();
	pset(p, "RadioType", rt);
	if (act->kind == ZMESH_ACT_RADIO_CFG) {
		char ch[8];

		pset(p, "Enable", act->disabled ? "0" : "1");
		snprintf(ch, sizeof(ch), "%u", act->channel);
		pset(p, "Channel", ch);	/* 0 = auto */
		if (act->htmode[0] && strcasecmp(act->htmode, "auto")) {
			const char *w = NULL;

			for (i = 0; i < ARRAY_SIZE(bw); i++)
				if (strstr(act->htmode, bw[i].in))
					w = bw[i].out;
			if (!w) {
				json_object_put(p);
				return ZMESH_ERR_INVAL;
			}
			pset(p, "FrequencyWidth", w);
		} else if (act->htmode[0]) {
			pset(p, "FrequencyWidth", act->band ? "Auto20M40M80M" : "Auto20M40M");
		}
	}
	if (act->power_level[0]) {
		const char *pw = !strcmp(act->power_level, "high") ? "100" :
				 !strcmp(act->power_level, "middle") ? "60" :
				 !strcmp(act->power_level, "low") ? "20" : act->power_level;

		pset(p, "TransmitPower", pw);
	} else if (act->kind == ZMESH_ACT_TXPOWER) {
		/* MF takes a percentage only, not dBm */
		json_object_put(p);
		return ZMESH_ERR_INVAL;
	}
	n = obj_kv(p, kv, 16);
	if (rp_mf_check("SET_FU_RADIO_INFO", kv, n, 8, &err)) {
		rp_log(LOG_INFO, "radio setting for %s refused: %s", s->mac_str, err);
		json_object_put(p);
		return ZMESH_ERR_INVAL;
	}
	m = req_new(s, CH_MF, "SET_FU_RADIO_INFO");
	if (!m) {
		json_object_put(p);
		return ZMESH_ERR_NOMEM;
	}
	m->mfp = p;
	m->is_set = true;
	rp_log(LOG_NOTICE, "radio setting to %s from the node page (the slave saves to flash)",
	       s->mac_str);
	return req_start(NULL, s, m, 0) ? ZMESH_ERR_IO : ZMESH_OK;
}

zmesh_err_t zte_roompon_exec_action(const struct zmesh_mod_host_api *host,
				    struct zmesh_node_ir *target,
				    const struct zmesh_action_ir *act)
{
	struct rp_slave *s;

	(void)host;
	if (!rp_running || !target || !act)
		return ZMESH_ERR_UNSUPPORTED;
	s = slave_of_node(target);
	if (!s || !s->registered)
		return ZMESH_ERR_UNSUPPORTED;
	switch (act->kind) {
	case ZMESH_ACT_REBOOT:
		/* needs the confirm of zmesh.mod.call op "reboot" */
		return ZMESH_ERR_AUTH;
	case ZMESH_ACT_RADIO_CFG:
	case ZMESH_ACT_TXPOWER:
		return radio_action(s, act);
	case ZMESH_ACT_UNBIND:
		/* stock RoomPON has no leave message: forget the record */
		slave_free(s);
		state_save();
		return ZMESH_OK;
	default:
		/*
		 * WIRELESS_SYNC stays unsupported: zmesh.sync sends it to every
		 * node, and set_wifi writes the slave's flash; Wi-Fi goes over
		 * EasyMesh M2. STEER falls back to 1905 (lower_roam).
		 */
		return ZMESH_ERR_UNSUPPORTED;
	}
}

/* ------------------------------------------------------------------ */
/* zmesh.mod.call ops                                                  */

typedef int (*rp_op_fn)(struct rp_call *ctx, const char *method, json_object *msg);

static const struct {
	const char *name;
	rp_op_fn fn;
} rp_ops[] = {
	{ "status", u_status },
	{ "list", u_list },
	{ "info", u_info },
	{ "mf", u_mf },
	{ "sfu_info", u_sfu_info },
	{ "pon_info", u_pon_info },
	{ "clients", u_clients },
	{ "ext_clients", u_ext_clients },
	{ "lan_info", u_lan_info },
	{ "wifi", u_wifi },
	{ "radio", u_radio },
	{ "neighbor", u_neighbor },
	{ "perf", u_perf },
	{ "reboot", u_reboot },
	{ "reset", u_reset },
	{ "set_wifi", u_set_wifi },
	{ "set_radio", u_set_radio },
	{ "upgrade", u_upgrade },
	{ "wanled", u_wanled },
	{ "resync", u_resync },
	{ "push", u_push },
	{ "forget", u_forget },
};

/* Bigger answers go to a file under <run_dir>/rp (mode 0600). */
#define RP_INLINE_MAX	(48U * 1024U)
#define RP_MAX_FILES	16

static char *answer_file(const char *js)
{
	static unsigned int seq;
	static char names[RP_MAX_FILES][208];
	char dir[180], *path;
	size_t len = strlen(js);
	int fd;

	snprintf(dir, sizeof(dir), "%s/rp", run_dir);
	if (mkdir(dir, 0700) && errno != EEXIST)
		return NULL;
	path = names[seq % RP_MAX_FILES];
	if (path[0])
		unlink(path);	/* the answer RP_MAX_FILES calls back */
	snprintf(path, sizeof(names[0]), "%s/%u.json", dir, ++seq);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return NULL;
	if (write(fd, js, len) != (ssize_t)len) {
		close(fd);
		unlink(path);
		return NULL;
	}
	close(fd);
	return path;
}

/* {"status":N[,"data":{..}|"file":path]} into resp */
static int put_answer(char *resp, size_t resp_sz, int status, const char *js)
{
	int n;

	if (!js) {
		n = snprintf(resp, resp_sz, "{\"status\":%d}", status);
	} else if (strlen(js) <= RP_INLINE_MAX && strlen(js) + 64 < resp_sz) {
		n = snprintf(resp, resp_sz, "{\"status\":%d,\"data\":%s}", status, js);
	} else {
		const char *path = answer_file(js);
		json_object *ps;

		if (!path)
			return snprintf(resp, resp_sz,
					"{\"status\":%d,\"error\":\"answer too big and not written\"}",
					RP_ST_UNKNOWN_ERROR);
		ps = json_object_new_string(path);
		n = snprintf(resp, resp_sz, "{\"status\":%d,\"file\":%s}", status,
			     json_object_to_json_string(ps));
		json_object_put(ps);
	}
	return n < 0 ? 0 : n;
}

int zte_roompon_ipc(const struct zmesh_mod_host_api *host, const char *req,
		    size_t req_len, char *resp, size_t resp_sz)
{
	json_object *root, *params = NULL, *v;
	struct rp_call call = { 0 };
	const char *op;
	size_t i;
	int st, n;

	(void)req_len;
	rp_maint(host);
	tickets_expire();
	root = json_tokener_parse(req);
	if (!root || !json_object_object_get_ex(root, "params", &params) ||
	    !json_object_is_type(params, json_type_object) ||
	    !(op = jstr(params, "op"))) {
		if (root)
			json_object_put(root);
		return snprintf(resp, resp_sz, "{\"status\":%d,\"error\":\"params.op missing\"}",
				RP_ST_INVALID_ARGUMENT);
	}
	if (!strcmp(op, "result")) {
		struct rp_ticket *t = NULL;

		if (json_object_object_get_ex(params, "ticket", &v))
			t = ticket_find((unsigned int)json_object_get_int64(v));
		if (!t)
			n = snprintf(resp, resp_sz, "{\"status\":%d,\"error\":\"no such ticket\"}",
				     RP_ST_NOT_FOUND);
		else if (!t->done)
			n = snprintf(resp, resp_sz, "{\"status\":0,\"pending\":true}");
		else {
			n = put_answer(resp, resp_sz, t->status, t->reply);
			ticket_clear(t);
		}
		json_object_put(root);
		return n;
	}
	for (i = 0; i < ARRAY_SIZE(rp_ops); i++)
		if (!strcmp(op, rp_ops[i].name))
			break;
	if (i == ARRAY_SIZE(rp_ops)) {
		json_object_put(root);
		return snprintf(resp, resp_sz, "{\"status\":%d,\"error\":\"unknown op\"}",
				RP_ST_METHOD_NOT_FOUND);
	}
	if (!rp_running && strcmp(op, "status")) {
		json_object_put(root);
		return snprintf(resp, resp_sz, "{\"status\":%d,\"error\":\"RoomPON is not running\"}",
				RP_ST_NOT_FOUND);
	}
	st = rp_ops[i].fn(&call, op, params);
	if (call.ticket)
		n = snprintf(resp, resp_sz, "{\"status\":0,\"ticket\":%u}", call.ticket);
	else
		n = put_answer(resp, resp_sz, st, call.reply);
	free(call.reply);
	json_object_put(root);
	return n;
}

static int rp_reply(struct rp_call *ctx, json_object *head)
{
	const char *js;

	if (!ctx)
		return 0;
	js = json_object_to_json_string_ext(head, JSON_C_TO_STRING_PLAIN);
	free(ctx->reply);
	ctx->reply = js ? strdup(js) : NULL;
	return 0;
}

/* ------------------------------------------------------------------ */
/* zmeshd hooks                                                         */

void zte_roompon_tick(const struct zmesh_mod_host_api *host,
		      struct zmesh_node_ir *nodes, size_t node_count)
{
	rp_maint(host);
	tickets_expire();
	if (rp_running)
		rp_nodes_sync(host, nodes, node_count);
}

size_t zte_roompon_fill_pollfds(struct pollfd *pfds, size_t max, int *timeout_ms)
{
	return rp_ev_fill(pfds, max, timeout_ms);
}

void zte_roompon_on_pollfds(const struct zmesh_mod_host_api *host,
			    const struct pollfd *pfds, size_t n)
{
	rp_ev_dispatch(pfds, n);
	rp_maint(host);
}

void zte_roompon_shutdown(void)
{
	rp_stop();
	free(conf_text);
	conf_text = NULL;
	conf_loaded = false;
	rp_bb_free(&bb);
	for (size_t i = 0; i < cfg.n_extra; i++)
		free(cfg.extra[i].body);
	cfg.n_extra = 0;
}
