/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_agent_main.c — Controlled Router Micro-Agent Daemon & Bench-Debug CLI
 *
 * Built strictly with -DZMESH_STATIC_ONLY (zero dlopen, zero external .so).
 * Provides both:
 *  1. Production non-blocking poll() daemon loop over Linux L2 AF_PACKET
 *     (0x893A + Classic BPF + 01:80:C2:00:00:13) and UDP 19051 ("ZM19").
 *  2. One-shot real-hardware SSH debugging commands (--probe, --dump-stas,
 *     --dry-run-intent, --apply-intent, --confirm, --rollback, --test-btm,
 *     --flush-sta, --setup-bsta, --reconcile-backhaul) for target verification.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_agent.h"
#include "zmesh_agent_net.h"
#include "zmesh_fttr_adopt.h"
#ifdef ZMESH_AGENT_MOD_QWRT
#include "zmesh_backend_qwrt.h"
#endif
#ifdef ZMESH_AGENT_MOD_ZWRT
#include "zmesh_backend_zwrt.h"
#include "zmesh_backhaul.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

/* Off-stack .bss buffers keep every stack frame strictly < 900 B */
static uint8_t g_rx_cmdu[1536];
static uint8_t g_tx_cmdu[1536];
static char    g_json_buf[4096];

struct agent_prev_sta {
	uint8_t mac[6];
	uint8_t bssid[6];
};
static struct agent_prev_sta g_prev_stas[ZMESH_MAX_AGENT_STAS];
static size_t g_prev_sta_count = 0U;
static bool   g_prev_sta_seeded = false;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint8_t parse_akm_arg(const char *s)
{
	if (!s || !s[0] || strcasecmp(s, "psk2-sae") == 0 ||
	    strcasecmp(s, "sae-mixed") == 0 || strcasecmp(s, "mixed") == 0)
		return ZMESH_AKM_PSK2_SAE;
	if (strcasecmp(s, "sae") == 0 || strcasecmp(s, "wpa3") == 0)
		return ZMESH_AKM_SAE;
	if (strcasecmp(s, "psk2") == 0 || strcasecmp(s, "wpa2") == 0)
		return ZMESH_AKM_PSK2;
	if (strcasecmp(s, "open") == 0 || strcasecmp(s, "none") == 0)
		return ZMESH_AKM_OPEN;
	if (strcasecmp(s, "owe") == 0)
		return ZMESH_AKM_OWE;
	return ZMESH_AKM_PSK2_SAE;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --bridge <if>          LAN bridge (default: br-lan)\n"
		"  --work-dir <dir>       Tmpfs dir (default: /tmp/zmesh-agent)\n"
		"  --backend <id>         Backend (qwrt; aliases: qwrt-qcom, qwrt-mtk)\n"
		"  --pair-psk <secret>    HMAC-SHA256 PSK for ZMesh-Ext v1\n"
		"  --udp-port <port>      UDP 'ZM19' port (default: 19051, 0=off)\n"
		"  --controller-ip <ip>   Controller IPv4 for L3 UDP unicast\n"
		"  --persist-uci          Opt-in /etc/config/wireless commit\n"
		"  --no-preempt           Skip freezing OEM/QMesh daemons\n"
		"  --detach | -v          Background daemon | verbose logs\n"
		"Bench Commands:\n"
		"  --list-backends | --probe | --dump-stas | --version\n"
		"  --dry-run-intent | --apply-intent --ssid <s> [--psk <p>] [--akm <m>]\n"
		"    [--ch2g <c>] [--ch5g <c>] [--deadman-sec <n> | --no-deadman]\n"
		"  --confirm [tx] | --rollback [tx]\n"
		"  --test-btm <sta> <dst_bssid> <ch> [if]\n"
		"  --flush-sta <sta> [if]\n"
		"  --setup-bsta <radio> <bsta_if> <ssid> [psk] [akm]\n"
		"  --reconcile-backhaul [ctrl_mac]\n"
		"  --fttr-adopt | --fttr-dry-run | --fttr-probe-once | --fttr-unbind\n",
		prog);
}

static int run_dump_stas(struct zmesh_agent_ctx *ag)
{
	size_t pos = 0U, i;
	int n;

	if (zmesh_agent_refresh_telemetry(ag) != ZMESH_OK) {
		printf("{\"ok\":false,\"error\":\"telemetry probe failed\"}\n");
		return 1;
	}
	n = snprintf(g_json_buf, sizeof(g_json_buf),
		     "{\"ok\":true,\"backend\":\"%s\",\"sta_count\":%zu,\"stas\":[",
		     ag->active_backend, ag->sta_count);
	if (n > 0)
		pos = (size_t)n;

	for (i = 0U; i < ag->sta_count; ++i) {
		const struct zmesh_sta_metric_ir *s = &ag->stas[i];
		char mac_s[18], bssid_s[18];

		zmesh_format_mac(s->mac, mac_s);
		zmesh_format_mac(s->bssid, bssid_s);
		n = snprintf(g_json_buf + pos, sizeof(g_json_buf) - pos,
			     "%s{\"mac\":\"%s\",\"ifname\":\"%s\",\"bssid\":\"%s\","
			     "\"band\":%u,\"tx_mbps\":%u,\"rx_mbps\":%u,"
			     "\"rssi_dbm\":%d,\"rcpi\":%u}",
			     (i > 0U) ? "," : "", mac_s, s->ifname, bssid_s,
			     (unsigned)s->band, (unsigned)s->tx_mbps,
			     (unsigned)s->rx_mbps, (int)s->rssi_dbm, (unsigned)s->rcpi);
		if (n < 0 || (size_t)n >= sizeof(g_json_buf) - pos - 8U)
			break;
		pos += (size_t)n;
	}
	(void)snprintf(g_json_buf + pos, sizeof(g_json_buf) - pos, "]}\n");
	fputs(g_json_buf, stdout);
	return 0;
}

static void broadcast_onboarding_burst(struct zmesh_agent_ctx *ag,
				       struct zmesh_agent_net *net,
				       bool include_search)
{
	size_t clen = 0U, i;
	uint8_t seen_bands = 0U;

	if (zmesh_agent_build_discovery(ag, g_tx_cmdu, sizeof(g_tx_cmdu), &clen) == ZMESH_OK) {
		(void)zmesh_agent_net_send_cmdu(net, ag->al_mac, ZMESH_1905_MCAST_MAC,
						g_tx_cmdu, clen, true);
	}
	if (!include_search || !zmesh_agent_needs_search(ag))
		return;

	for (i = 0U; i < ag->radio_count; ++i) {
		uint8_t b = ag->radios[i].band;
		uint8_t wire_band;

		if (ag->radios[i].aux_iot)
			continue;
		if ((seen_bands & (uint8_t)(1U << b)) != 0U)
			continue;
		seen_bands |= (uint8_t)(1U << b);
		wire_band = (b == 0U) ? ZMESH_1905_BAND_24G :
			    ((b == 2U) ? ZMESH_1905_BAND_6G : ZMESH_1905_BAND_5G);
		if (zmesh_agent_build_autocfg_search(ag, wire_band, g_tx_cmdu,
						     sizeof(g_tx_cmdu), &clen) == ZMESH_OK) {
			(void)zmesh_agent_net_send_cmdu(net, ag->al_mac, ZMESH_1905_MCAST_MAC,
							g_tx_cmdu, clen, true);
		}
	}

	if (seen_bands == 0U &&
	    zmesh_agent_build_autocfg_search(ag, ZMESH_1905_BAND_5G, g_tx_cmdu,
					     sizeof(g_tx_cmdu), &clen) == ZMESH_OK) {
		(void)zmesh_agent_net_send_cmdu(net, ag->al_mac, ZMESH_1905_MCAST_MAC,
						g_tx_cmdu, clen, true);
	}
}

static void sync_and_notify_sta_assoc(struct zmesh_agent_ctx *ag,
				      struct zmesh_agent_net *net,
				      bool emit_notifs)
{
	size_t i, j, clen = 0U;

	if (emit_notifs && g_prev_sta_seeded && (net->l2_active || net->udp_active)) {
		for (i = 0U; i < ag->sta_count && i < ZMESH_MAX_AGENT_STAS; ++i) {
			bool found_same = false;
			uint8_t bss[6];

			memcpy(bss, ag->stas[i].bssid, 6U);
			if (zmesh_mac_is_zero(bss) && ag->radio_count > 0U)
				memcpy(bss, ag->radios[0].bssid, 6U);

			for (j = 0U; j < g_prev_sta_count; ++j) {
				if (memcmp(g_prev_stas[j].mac, ag->stas[i].mac, 6U) == 0 &&
				    memcmp(g_prev_stas[j].bssid, bss, 6U) == 0) {
					found_same = true;
					break;
				}
			}
			if (!found_same) {
				ag->mid_seq++;
				if (zmesh_1905_build_topo_notif_assoc(g_tx_cmdu, sizeof(g_tx_cmdu),
								      &clen, ag->mid_seq,
								      ag->al_mac, ag->stas[i].mac,
								      bss, true) == ZMESH_OK) {
					(void)zmesh_agent_net_send_cmdu(net, ag->al_mac,
									ZMESH_1905_MCAST_MAC,
									g_tx_cmdu, clen, true);
				}
			}
		}
		for (j = 0U; j < g_prev_sta_count; ++j) {
			bool still_here = false;
			for (i = 0U; i < ag->sta_count && i < ZMESH_MAX_AGENT_STAS; ++i) {
				uint8_t bss[6];
				memcpy(bss, ag->stas[i].bssid, 6U);
				if (zmesh_mac_is_zero(bss) && ag->radio_count > 0U)
					memcpy(bss, ag->radios[0].bssid, 6U);
				if (memcmp(g_prev_stas[j].mac, ag->stas[i].mac, 6U) == 0 &&
				    memcmp(g_prev_stas[j].bssid, bss, 6U) == 0) {
					still_here = true;
					break;
				}
			}
			if (!still_here) {
				ag->mid_seq++;
				if (zmesh_1905_build_topo_notif_assoc(g_tx_cmdu, sizeof(g_tx_cmdu),
								      &clen, ag->mid_seq,
								      ag->al_mac, g_prev_stas[j].mac,
								      g_prev_stas[j].bssid,
								      false) == ZMESH_OK) {
					(void)zmesh_agent_net_send_cmdu(net, ag->al_mac,
									ZMESH_1905_MCAST_MAC,
									g_tx_cmdu, clen, true);
				}
			}
		}
	}

	g_prev_sta_count = 0U;
	for (i = 0U; i < ag->sta_count && i < ZMESH_MAX_AGENT_STAS; ++i) {
		memcpy(g_prev_stas[i].mac, ag->stas[i].mac, 6U);
		memcpy(g_prev_stas[i].bssid, ag->stas[i].bssid, 6U);
		if (zmesh_mac_is_zero(g_prev_stas[i].bssid) && ag->radio_count > 0U)
			memcpy(g_prev_stas[i].bssid, ag->radios[0].bssid, 6U);
		g_prev_sta_count++;
	}
	g_prev_sta_seeded = true;
}

#ifdef ZMESH_AGENT_MOD_ZWRT
struct bh_run {
	struct zmesh_backhaul bh;
	struct zmesh_bh_sys   sys;
};

static void bh_start(struct bh_run *b, struct zmesh_agent_ctx *ag, const char *bridge)
{
	struct zmesh_bh_cfg cfg;
	uint32_t nonce;

	ag->backhaul_capable = strcmp(ag->active_backend, "zwrt") == 0 &&
			       access(ZMESH_BH_HELPER, X_OK) == 0;
	zmesh_rng_bytes(&nonce, sizeof(nonce));
	zmesh_bh_sys_init(&b->sys, bridge, ag->work_dir);
	b->sys.detect = zmesh_agent_backend_zwrt_ops()->detect_backhaul;
	zmesh_bh_init(&b->bh, &zmesh_bh_sys_ops, &b->sys, ag->al_mac, nonce);
	b->bh.verbose = ag->verbose;
	if (ag->backhaul_capable)
		zmesh_bh_sys_recover(&b->sys);
	if (zmesh_bh_cfg_load(ZMESH_BH_CONF, &cfg)) {
		if (ag->backhaul_capable)
			zmesh_bh_set_cfg(&b->bh, &cfg, zmesh_mono_ms());
		else
			fprintf(stderr, "zmesh-agent: no wireless backhaul: "
				"the package zmesh-backhaul is not installed\n");
	}
	zmesh_wipe_secret(&cfg, sizeof(cfg));
}

static void bh_tick(struct bh_run *b, struct zmesh_agent_ctx *ag, uint64_t now_ms)
{
	if (!ag->backhaul_capable)
		return;
	if (ag->backhaul_new) {
		struct zmesh_bh_cfg cfg;

		memset(&cfg, 0, sizeof(cfg));
		if (ag->backhaul.present && ag->controller_pinned) {
			cfg.mode    = ag->backhaul.mode;
			cfg.channel = ag->backhaul.channel;
			memcpy(cfg.ctrl, ag->controller_mac, 6U);
			memcpy(cfg.mesh_id, ag->backhaul.mesh_id, sizeof(cfg.mesh_id));
			memcpy(cfg.key, ag->backhaul.key, sizeof(cfg.key));
		}
		if (!zmesh_bh_cfg_save(ZMESH_BH_CONF, &cfg))
			fprintf(stderr, "zmesh-agent: cannot write %s\n", ZMESH_BH_CONF);
		zmesh_bh_set_cfg(&b->bh, &cfg, now_ms);
		zmesh_wipe_secret(&cfg, sizeof(cfg));
		zmesh_wipe_secret(&ag->backhaul, sizeof(ag->backhaul));
		ag->backhaul_new = false;
	}
	zmesh_bh_sys_sockets(&b->sys, b->bh.state != ZMESH_BH_OFF,
			     zmesh_bh_need_tap(&b->bh, now_ms));
	zmesh_bh_sys_rx(&b->sys, &b->bh);
	zmesh_bh_tick(&b->bh, now_ms, ag->controller_seen_ms);
}

/* Not an agent any more */
static void bh_forget(struct bh_run *b, uint64_t now_ms)
{
	if (b->bh.state != ZMESH_BH_OFF)
		(void)unlink(ZMESH_BH_CONF);
	zmesh_bh_stop(&b->bh, now_ms);
	zmesh_bh_tick(&b->bh, now_ms, 0ULL);
	zmesh_bh_sys_sockets(&b->sys, false, false);
}
#endif

static int run_daemon_loop(struct zmesh_agent_ctx *ag,
			   const char *bridge,
			   uint16_t udp_port,
			   const char *controller_ip,
			   bool no_preempt,
			   bool detach_bg,
			   bool fttr_adopt,
			   bool fttr_dry_run)
{
	struct zmesh_agent_net *net;
	struct zmesh_fttr_adopt_ctx *fc;
	char log_buf[160];
	uint64_t last_disc_ms = 0ULL, last_search_ms = 0ULL, last_status_ms = 0ULL;
	uint64_t last_sta_poll_ms = 0ULL;
	uint64_t prev_mutations = 0ULL;
#ifdef ZMESH_AGENT_MOD_ZWRT
	static struct bh_run bh;
#endif

	net = calloc(1U, sizeof(*net));
	fc  = calloc(1U, sizeof(*fc));
	if (!net || !fc) {
		free(net);
		free(fc);
		return 1;
	}
	zmesh_fttr_adopt_init(fc, bridge, fttr_adopt, fttr_dry_run, ag->verbose);

	if (detach_bg) {
		pid_t pid = fork();
		if (pid < 0) {
			free(net);
			free(fc);
			return 1;
		}
		if (pid > 0) {
			free(net);
			free(fc);
			_exit(0);
		}
		(void)setsid();
	}

	if (!no_preempt) {
		log_buf[0] = '\0';
		(void)zmesh_agent_preempt(ag, false, log_buf, sizeof(log_buf));
		if (ag->verbose && log_buf[0])
			fprintf(stderr, "zmesh-agent: %s\n", log_buf);
	}

#ifdef ZMESH_AGENT_MOD_ZWRT
	bh_start(&bh, ag, bridge);
#endif
	(void)zmesh_agent_refresh_telemetry(ag);
	sync_and_notify_sta_assoc(ag, net, false);
	zmesh_agent_net_init(net, bridge, udp_port, controller_ip);
	if (!fttr_adopt || !zmesh_fttr_should_yield(fc, log_buf, sizeof(log_buf))) {
		if (fttr_adopt)
			zmesh_fttr_populate_sn(fc, ag);
		(void)zmesh_agent_net_open(net, ag);
	} else {
		fc->state = ZMESH_FTTR_ST_YIELDED;
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason), "%.95s", log_buf);
	}
	(void)zmesh_agent_write_status_file(ag, g_json_buf, sizeof(g_json_buf));

	if (ag->verbose) {
		char mac_s[18];
		zmesh_format_mac(ag->al_mac, mac_s);
		fprintf(stderr,
			"zmesh-agent: active al_mac=%s bridge=%s backend=%s l2=%s udp=%u radios=%zu fttr=%s(%s)\n",
			mac_s, bridge, ag->active_backend[0] ? ag->active_backend : "none",
			net->l2_active ? "on" : "off",
			(unsigned)(net->udp_active ? net->udp_port : 0U),
			ag->radio_count,
			fttr_adopt ? zmesh_fttr_state_name(fc->state) : "off",
			fc->last_reason);
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);
	/* Keep SIGCHLD default so synchronous waitpid()/pclose() never fail with ECHILD;
	 * detached background spawns use double-fork + immediate waitpid() instead. */
	signal(SIGCHLD, SIG_DFL);

	if (fc->state != ZMESH_FTTR_ST_YIELDED)
		broadcast_onboarding_burst(ag, net, true);
	last_disc_ms     = zmesh_mono_ms();
	last_search_ms   = last_disc_ms;
	last_status_ms   = last_disc_ms;
	last_sta_poll_ms = last_disc_ms;

	while (!g_stop) {
		struct pollfd pfds[5];
		nfds_t nfds = 0U;
		int l2_slot = -1, udp_slot = -1, probe_slot = -1;
		uint64_t now_ms, cur_mutations;
		uint64_t disc_period;
		bool need_reopen_l2 = false;

		if (net->l2_active && net->l2_fd >= 0) {
			l2_slot = (int)nfds;
			pfds[nfds].fd      = net->l2_fd;
			pfds[nfds].events  = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (net->udp_active && net->udp_fd >= 0) {
			udp_slot = (int)nfds;
			pfds[nfds].fd      = net->udp_fd;
			pfds[nfds].events  = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (fc->enabled && fc->probe_fd >= 0) {
			probe_slot = (int)nfds;
			pfds[nfds].fd      = fc->probe_fd;
			pfds[nfds].events  = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

#ifdef ZMESH_AGENT_MOD_ZWRT
		/* A negative fd is skipped; both are read in bh_tick() */
		pfds[nfds++] = (struct pollfd){ .fd = bh.sys.fd, .events = POLLIN };
		pfds[nfds++] = (struct pollfd){ .fd = bh.sys.nl_fd, .events = POLLIN };
#endif

		if (nfds > 0U)
			(void)poll(pfds, nfds, 250);
		else
			(void)poll(NULL, 0U, 250);

		bool sock_err_backoff = false;
		bool net_sock_err     = false;

		if (probe_slot >= 0) {
			short rev = pfds[probe_slot].revents;
			if ((rev & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
				int so_err = 0;
				socklen_t so_len = (socklen_t)sizeof(so_err);
				if (fc->probe_fd >= 0)
					(void)getsockopt(fc->probe_fd, SOL_SOCKET,
							 SO_ERROR, &so_err, &so_len);
				if ((rev & (POLLHUP | POLLNVAL)) != 0 ||
				    so_err == ENETDOWN || so_err == ENXIO ||
				    so_err == ENODEV) {
					if (fc->probe_fd >= 0) {
						close(fc->probe_fd);
						fc->probe_fd = -1;
					}
				}
				sock_err_backoff = true;
			} else if ((rev & POLLIN) != 0) {
				if (zmesh_fttr_handle_probe_rx(fc, ag)) {
					fc->last_eval_ms = 0ULL; /* Trigger immediate tick */
				}
			}
		}

		if (l2_slot >= 0 &&
		    (pfds[l2_slot].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
			int so_err = 0;
			socklen_t so_len = (socklen_t)sizeof(so_err);
			if (net->l2_fd >= 0)
				(void)getsockopt(net->l2_fd, SOL_SOCKET,
						 SO_ERROR, &so_err, &so_len);
			if ((pfds[l2_slot].revents & (POLLHUP | POLLNVAL)) != 0 ||
			    so_err == ENETDOWN || so_err == ENXIO ||
			    so_err == ENODEV) {
				net_sock_err = true;
			}
			sock_err_backoff = true;
		} else if (l2_slot >= 0 && (pfds[l2_slot].revents & POLLIN) != 0) {
			for (;;) {
				uint8_t src_mac[6];
				size_t rep_len = 0U;
				ssize_t clen = zmesh_agent_net_recv_l2(net, src_mac,
								       g_rx_cmdu,
								       sizeof(g_rx_cmdu));
				if (clen < 0)
					break;
				if (clen == 0)
					continue;
				if (zmesh_agent_handle_cmdu(ag, src_mac,
							    g_rx_cmdu, (size_t)clen,
							    g_tx_cmdu, sizeof(g_tx_cmdu),
							    &rep_len) == ZMESH_OK &&
				    rep_len >= ZMESH_1905_HDR_LEN) {
					(void)zmesh_agent_net_send_cmdu(net, ag->al_mac,
									src_mac, g_tx_cmdu,
									rep_len, false);
				}
			}
		}

		if (udp_slot >= 0 &&
		    (pfds[udp_slot].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
			int so_err = 0;
			socklen_t so_len = (socklen_t)sizeof(so_err);
			if (net->udp_fd >= 0)
				(void)getsockopt(net->udp_fd, SOL_SOCKET,
						 SO_ERROR, &so_err, &so_len);
			if ((pfds[udp_slot].revents & (POLLHUP | POLLNVAL)) != 0 ||
			    so_err == ENETDOWN || so_err == ENXIO ||
			    so_err == ENODEV) {
				net_sock_err = true;
			}
			sock_err_backoff = true;
		} else if (udp_slot >= 0 && (pfds[udp_slot].revents & POLLIN) != 0) {
			for (;;) {
				uint8_t src_mac[6];
				struct sockaddr_in peer;
				size_t rep_len = 0U;
				ssize_t clen = zmesh_agent_net_recv_udp(net, src_mac, &peer,
									g_rx_cmdu,
									sizeof(g_rx_cmdu));
				if (clen < 0)
					break;
				if (clen == 0)
					continue;
				if (zmesh_agent_handle_cmdu(ag, src_mac,
							    g_rx_cmdu, (size_t)clen,
							    g_tx_cmdu, sizeof(g_tx_cmdu),
							    &rep_len) == ZMESH_OK &&
				    rep_len >= ZMESH_1905_HDR_LEN) {
					(void)zmesh_agent_net_send_udp_to(net, ag->al_mac,
									  &peer, g_tx_cmdu,
									  rep_len);
				}
			}
		}

		if (sock_err_backoff)
			(void)poll(NULL, 0U, 100);
		if (net_sock_err)
			need_reopen_l2 = true;

		now_ms = zmesh_mono_ms();
		zmesh_agent_tick(ag, now_ms);

		if (fc->enabled) {
			zmesh_fttr_adopt_tick(fc, ag, now_ms, &need_reopen_l2);
			if (fc->state == ZMESH_FTTR_ST_YIELDED) {
				if (net->l2_active || net->udp_active)
					zmesh_agent_net_close(net);
				/* No longer an agent: do not hold on to the old controller */
				zmesh_agent_release_controller(ag);
#ifdef ZMESH_AGENT_MOD_ZWRT
				bh_forget(&bh, now_ms);
#endif
				continue;
			}
			if (need_reopen_l2 || (!net->l2_active && !net->udp_active)) {
				zmesh_agent_net_close(net);
				(void)zmesh_agent_net_open(net, ag);
				broadcast_onboarding_burst(ag, net, true);
				last_disc_ms   = now_ms;
				last_search_ms = now_ms;
			} else if (zmesh_agent_net_check_reopen_l2(net, ag)) {
				if (ag->verbose)
					fprintf(stderr,
						"zmesh-agent: %s ifindex changed -> reopened L2 (idx=%d)\n",
						bridge, net->ifindex);
				broadcast_onboarding_burst(ag, net, true);
				last_disc_ms   = now_ms;
				last_search_ms = now_ms;
			}
		} else if (need_reopen_l2) {
			zmesh_agent_net_close(net);
			(void)zmesh_agent_net_open(net, ag);
			broadcast_onboarding_burst(ag, net, true);
			last_disc_ms   = now_ms;
			last_search_ms = now_ms;
		} else if (zmesh_agent_net_check_reopen_l2(net, ag)) {
			broadcast_onboarding_burst(ag, net, true);
		}

#ifdef ZMESH_AGENT_MOD_ZWRT
		bh_tick(&bh, ag, now_ms);
#endif

		disc_period = ag->controller_pinned ? 20000ULL : 5000ULL;
		if (now_ms >= last_disc_ms + disc_period) {
			broadcast_onboarding_burst(ag, net, false);
			last_disc_ms = now_ms;
		}
		if (zmesh_agent_search_due(ag, now_ms) && now_ms >= last_search_ms + 8000ULL) {
			broadcast_onboarding_burst(ag, net, true);
			last_search_ms = now_ms;
		}

		if (now_ms >= last_sta_poll_ms + 1000ULL) {
			(void)zmesh_agent_refresh_telemetry(ag);
			sync_and_notify_sta_assoc(ag, net, true);
			last_sta_poll_ms = now_ms;
		}

		cur_mutations = ag->intents_applied + ag->btms_dispatched +
				ag->rollbacks_run + ag->commits_run;
		if (cur_mutations != prev_mutations || now_ms >= last_status_ms + 5000ULL) {
#ifdef ZMESH_AGENT_MOD_QWRT
			if (now_ms >= last_status_ms + 5000ULL &&
			    ag->controller_pinned &&
			    strcmp(ag->active_backend, "qwrt") == 0) {
				(void)zmesh_qwrt_reconcile_backhaul_loop(
					ag->controller_mac, NULL, 0U);
			}
#endif
			(void)zmesh_agent_write_status_file(ag, g_json_buf, sizeof(g_json_buf));
			prev_mutations = cur_mutations;
			last_status_ms = now_ms;
		}
	}

#ifdef ZMESH_AGENT_MOD_ZWRT
	zmesh_bh_stop(&bh.bh, zmesh_mono_ms());
	zmesh_bh_sys_exit(&bh.sys);
#endif
	zmesh_fttr_adopt_close(fc);
	zmesh_agent_net_close(net);
	if (!no_preempt) {
		log_buf[0] = '\0';
		(void)zmesh_agent_preempt(ag, true, log_buf, sizeof(log_buf));
		if (ag->verbose && log_buf[0])
			fprintf(stderr, "zmesh-agent: %s\n", log_buf);
	}
	free(fc);
	free(net);
	return 0;
}

int main(int argc, char **argv)
{
	struct zmesh_agent_ctx *ag;
	const char *bridge        = "br-lan";
	const char *work_dir      = "/tmp/zmesh-agent";
	const char *backend       = NULL;
	const char *pair_psk      = NULL;
	const char *ctrl_ip       = NULL;
	const char *opt_ssid      = NULL;
	const char *opt_psk       = "";
	const char *opt_akm       = "psk2-sae";
	const char *btm_sta       = NULL, *btm_dst = NULL, *btm_if = "";
	const char *flush_sta_s   = NULL, *flush_if = "";
	const char *bsta_wifi     = NULL, *bsta_if = NULL, *bsta_ssid = NULL;
	const char *bsta_psk      = "", *bsta_akm = "psk2-sae";
	const char *reconcile_mac = NULL;
	uint16_t udp_port         = ZMESH_UDP_FALLBACK_PORT;
	uint16_t deadman_override = 0U;
	uint8_t opt_ch2g          = 0U, opt_ch5g = 0U, btm_ch = 0U;
	uint32_t tx_arg           = 0U;
	bool list_only            = false;
	bool probe_only           = false;
	bool dump_stas_only       = false;
	bool dry_run_intent       = false;
	bool apply_intent_now     = false;
	bool confirm_now          = false;
	bool rollback_now         = false;
	bool reconcile_bh         = false;
	bool persist_uci          = false;
	bool no_preempt           = false;
	bool detach_bg            = false;
	bool verbose              = false;
	bool fttr_adopt           = false;
	bool fttr_dry_run         = false;
	bool fttr_probe_once      = false;
	bool fttr_unbind          = false;
	int i, rc = 0;

	ag = calloc(1U, sizeof(*ag));
	if (!ag)
		return 1;

	for (i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--bridge") == 0 && i + 1 < argc) {
			bridge = argv[++i];
		} else if ((strcmp(argv[i], "--work-dir") == 0 ||
			    strcmp(argv[i], "--workdir") == 0) && i + 1 < argc) {
			work_dir = argv[++i];
		} else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
			backend = argv[++i];
		} else if (strcmp(argv[i], "--pair-psk") == 0 && i + 1 < argc) {
			pair_psk = argv[++i];
		} else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc) {
			udp_port = (uint16_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--controller-ip") == 0 && i + 1 < argc) {
			ctrl_ip = argv[++i];
		} else if (strcmp(argv[i], "--persist-uci") == 0) {
			persist_uci = true;
		} else if (strcmp(argv[i], "--no-preempt") == 0) {
			no_preempt = true;
		} else if (strcmp(argv[i], "--detach") == 0) {
			detach_bg = true;
		} else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
			verbose = true;
		} else if (strcmp(argv[i], "--list-backends") == 0) {
			list_only = true;
		} else if (strcmp(argv[i], "--probe") == 0) {
			probe_only = true;
		} else if (strcmp(argv[i], "--dump-stas") == 0) {
			dump_stas_only = true;
		} else if (strcmp(argv[i], "--dry-run-intent") == 0) {
			dry_run_intent = true;
		} else if (strcmp(argv[i], "--apply-intent") == 0) {
			apply_intent_now = true;
		} else if (strcmp(argv[i], "--ssid") == 0 && i + 1 < argc) {
			opt_ssid = argv[++i];
		} else if (strcmp(argv[i], "--psk") == 0 && i + 1 < argc) {
			opt_psk = argv[++i];
		} else if (strcmp(argv[i], "--akm") == 0 && i + 1 < argc) {
			opt_akm = argv[++i];
		} else if (strcmp(argv[i], "--ch2g") == 0 && i + 1 < argc) {
			opt_ch2g = (uint8_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--ch5g") == 0 && i + 1 < argc) {
			opt_ch5g = (uint8_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--deadman-sec") == 0 && i + 1 < argc) {
			deadman_override = (uint16_t)atoi(argv[++i]);
		} else if (strcmp(argv[i], "--no-deadman") == 0) {
			deadman_override = 0xFFFFU;
		} else if (strcmp(argv[i], "--confirm") == 0) {
			confirm_now = true;
			if (i + 1 < argc && argv[i + 1][0] != '-')
				tx_arg = (uint32_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "--rollback") == 0) {
			rollback_now = true;
			if (i + 1 < argc && argv[i + 1][0] != '-')
				tx_arg = (uint32_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "--test-btm") == 0 && i + 3 < argc) {
			btm_sta = argv[++i];
			btm_dst = argv[++i];
			btm_ch  = (uint8_t)atoi(argv[++i]);
			if (i + 1 < argc && argv[i + 1][0] != '-')
				btm_if = argv[++i];
		} else if (strcmp(argv[i], "--flush-sta") == 0 && i + 1 < argc) {
			flush_sta_s = argv[++i];
			if (i + 1 < argc && argv[i + 1][0] != '-')
				flush_if = argv[++i];
		} else if (strcmp(argv[i], "--setup-bsta") == 0 && i + 3 < argc) {
			bsta_wifi = argv[++i];
			bsta_if   = argv[++i];
			bsta_ssid = argv[++i];
			if (i + 1 < argc && argv[i + 1][0] != '-')
				bsta_psk = argv[++i];
			if (i + 1 < argc && argv[i + 1][0] != '-')
				bsta_akm = argv[++i];
		} else if (strcmp(argv[i], "--reconcile-backhaul") == 0) {
			reconcile_bh = true;
			if (i + 1 < argc && argv[i + 1][0] != '-')
				reconcile_mac = argv[++i];
		} else if (strcmp(argv[i], "--fttr-adopt") == 0) {
			fttr_adopt = true;
		} else if (strcmp(argv[i], "--fttr-dry-run") == 0) {
			fttr_adopt = true;
			fttr_dry_run = true;
		} else if (strcmp(argv[i], "--fttr-probe-once") == 0) {
			fttr_probe_once = true;
		} else if (strcmp(argv[i], "--fttr-unbind") == 0) {
			fttr_unbind = true;
		} else if (strcmp(argv[i], "--version") == 0) {
			printf("zmesh-agent %s (static-only, wsc=%s, easymesh-r2+zmesh-ext-v1)\n",
			       ZMESH_VERSION_STR,
#ifdef ZMESH_NO_WSC
			       "disabled"
#else
			       "enabled"
#endif
			       );
			free(ag);
			return 0;
		} else {
			usage(argv[0]);
			free(ag);
			return (strcmp(argv[i], "-h") == 0 ||
				strcmp(argv[i], "--help") == 0) ? 0 : 2;
		}
	}

	zmesh_agent_init(ag, bridge, work_dir);
	ag->verbose = verbose;
	if (pair_psk && pair_psk[0])
		zmesh_agent_set_psk(ag, (const uint8_t *)pair_psk, strlen(pair_psk));
	zmesh_agent_register_builtins(ag);

	if (backend && zmesh_agent_select_backend(ag, backend) != ZMESH_OK) {
		fprintf(stderr, "zmesh-agent: backend '%s' not registered\n", backend);
		free(ag);
		return 1;
	}

#ifdef ZMESH_AGENT_MOD_QWRT
	zmesh_qwrt_set_work_dir(work_dir);
	zmesh_qwrt_set_options(dry_run_intent, persist_uci, deadman_override, bridge);
#else
	(void)persist_uci;
	(void)deadman_override;
#endif
#ifdef ZMESH_AGENT_MOD_ZWRT
	zmesh_zwrt_set_work_dir(work_dir);
	zmesh_zwrt_set_options(dry_run_intent, deadman_override, bridge);
#endif

	if (list_only) {
		(void)zmesh_agent_list_backends_json(ag, g_json_buf, sizeof(g_json_buf));
		printf("%s\n", g_json_buf);
		free(ag);
		return 0;
	}

	if (probe_only) {
#ifdef ZMESH_AGENT_MOD_QWRT
		if (strcmp(ag->active_backend, "qwrt") == 0) {
			(void)zmesh_qwrt_probe_json(g_json_buf, sizeof(g_json_buf));
			printf("%s\n", g_json_buf);
			rc = (strstr(g_json_buf, "\"ok\":true") != NULL) ? 0 : 1;
			free(ag);
			return rc;
		}
#endif
		{
			struct zmesh_radio_ir radio;
			memset(&radio, 0, sizeof(radio));
			if (zmesh_agent_probe_radio(ag, &radio) != ZMESH_OK) {
				printf("{\"ok\":false,\"error\":\"no device backend module registered\"}\n");
				free(ag);
				return 1;
			}
			printf("{\"ok\":true,\"backend\":\"%s\",\"dialect\":\"%s\","
			       "\"channel\":%u,\"ifname\":\"%s\"}\n",
			       ag->active_backend, zmesh_dialect_name(radio.dialect),
			       (unsigned)radio.channel, radio.ifname);
			free(ag);
			return 0;
		}
	}

	if (dump_stas_only) {
		rc = run_dump_stas(ag);
		free(ag);
		return rc;
	}

	if (dry_run_intent || apply_intent_now) {
		struct zmesh_intent_ir intent;
		char log_buf[160] = "";

		if (!opt_ssid || !opt_ssid[0]) {
			fprintf(stderr, "zmesh-agent: --ssid <name> is required\n");
			free(ag);
			return 2;
		}
		memset(&intent, 0, sizeof(intent));
		intent.tx_id      = (uint32_t)(zmesh_mono_ms() & 0x7FFFFFFFULL);
		intent.akm_mask   = parse_akm_arg(opt_akm);
		intent.channel_2g = opt_ch2g;
		intent.channel_5g = opt_ch5g;
		intent.roam_11k   = true;
		intent.roam_11v   = true;
		(void)snprintf(intent.ssid, sizeof(intent.ssid), "%s", opt_ssid);
		(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "%s", opt_psk);

		rc = (zmesh_agent_apply_intent(ag, &intent, log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"dry_run\":%s,\"tx_id\":%u,\"log\":\"%s\"}\n",
		       (rc == 0) ? "true" : "false",
		       dry_run_intent ? "true" : "false",
		       (unsigned)intent.tx_id, log_buf);
#ifdef ZMESH_AGENT_MOD_QWRT
		if (dry_run_intent || verbose) {
			const char *j = zmesh_qwrt_last_journal();
			if (j && j[0])
				fprintf(stderr, "%s", j);
		}
#endif
		free(ag);
		return rc;
	}

	if (confirm_now) {
		char log_buf[160] = "";
		rc = (zmesh_agent_confirm_2pc(ag, tx_arg, log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"log\":\"%s\"}\n", (rc == 0) ? "true" : "false", log_buf);
		free(ag);
		return rc;
	}

	if (rollback_now) {
		char log_buf[160] = "";
		rc = (zmesh_agent_rollback(ag, tx_arg, log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"log\":\"%s\"}\n", (rc == 0) ? "true" : "false", log_buf);
		free(ag);
		return rc;
	}

	if (btm_sta != NULL) {
		struct zmesh_roam_req_ir req;
		char log_buf[160] = "";

		memset(&req, 0, sizeof(req));
		if (!zmesh_parse_mac(btm_sta, req.sta_mac) ||
		    !zmesh_parse_mac(btm_dst, req.dst_bssid)) {
			fprintf(stderr, "zmesh-agent: invalid MAC in --test-btm\n");
			free(ag);
			return 2;
		}
		req.dst_channel    = btm_ch;
		req.disassoc_timer = 100U;
		(void)snprintf(req.ifname, sizeof(req.ifname), "%s", btm_if);
		rc = (zmesh_agent_dispatch_btm(ag, &req, log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"log\":\"%s\"}\n", (rc == 0) ? "true" : "false", log_buf);
		free(ag);
		return rc;
	}

	if (flush_sta_s != NULL) {
		uint8_t mac[6];
		char log_buf[160] = "";

		if (!zmesh_parse_mac(flush_sta_s, mac)) {
			fprintf(stderr, "zmesh-agent: invalid MAC in --flush-sta\n");
			free(ag);
			return 2;
		}
		rc = (zmesh_agent_flush_sta(ag, mac, flush_if, log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"log\":\"%s\"}\n", (rc == 0) ? "true" : "false", log_buf);
		free(ag);
		return rc;
	}

	if (bsta_wifi != NULL) {
#ifdef ZMESH_AGENT_MOD_QWRT
		char log_buf[160] = "";
		rc = (zmesh_qwrt_setup_bsta(bsta_wifi, bsta_if, bsta_ssid,
					    bsta_psk, parse_akm_arg(bsta_akm),
					    log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"log\":\"%s\"}\n", (rc == 0) ? "true" : "false", log_buf);
		free(ag);
		return rc;
#else
		(void)bsta_if; (void)bsta_ssid; (void)bsta_psk; (void)bsta_akm;
		fprintf(stderr, "zmesh-agent: --setup-bsta requires qwrt backend\n");
		free(ag);
		return 1;
#endif
	}

	if (reconcile_bh) {
#ifdef ZMESH_AGENT_MOD_QWRT
		uint8_t cmac[6] = { 0 };
		char log_buf[160] = "";
		const uint8_t *mptr = NULL;
		if (reconcile_mac && zmesh_parse_mac(reconcile_mac, cmac))
			mptr = cmac;
		rc = (zmesh_qwrt_reconcile_backhaul_loop(mptr, log_buf, sizeof(log_buf)) == ZMESH_OK) ? 0 : 1;
		printf("{\"ok\":%s,\"log\":\"%s\"}\n", (rc == 0) ? "true" : "false", log_buf);
		free(ag);
		return rc;
#else
		(void)reconcile_mac;
		fprintf(stderr, "zmesh-agent: --reconcile-backhaul requires qwrt backend\n");
		free(ag);
		return 1;
#endif
	}

	if (fttr_unbind) {
		struct zmesh_fttr_adopt_ctx *fc = calloc(1U, sizeof(*fc));
		bool ok;

		if (!fc) {
			free(ag);
			return 1;
		}
		zmesh_fttr_adopt_init(fc, bridge, true, fttr_dry_run, verbose);
		ok = zmesh_fttr_unbind(fc);
		printf("{\"ok\":%s,\"reason\":\"%s\"}\n",
		       ok ? "true" : "false", ok ? "unbound" : "unbind_failed");
		zmesh_fttr_adopt_close(fc);
		free(fc);
		free(ag);
		return ok ? 0 : 1;
	}

	if (fttr_probe_once) {
		struct zmesh_fttr_adopt_ctx *fc = calloc(1U, sizeof(*fc));
		struct zmesh_fttr_l1_info l1;
		char y_reason[96] = "", l2_reason[96] = "", ctrl_s[18] = "00:00:00:00:00:00";
		char y_esc[192], l2_esc[192], vend_esc[64], eq_esc[64];
		bool yielded, l1_ok, l2_ok, bridged, cascade, l3_ok = false;

		if (!fc) {
			free(ag);
			return 1;
		}
		(void)zmesh_agent_refresh_telemetry(ag);
		zmesh_fttr_adopt_init(fc, bridge, true, true, verbose);
		yielded = zmesh_fttr_should_yield(fc, y_reason, sizeof(y_reason));
		bridged = zmesh_fttr_is_pon_bridged(fc);
		cascade = zmesh_fttr_cascade_enabled(fc);
		l1_ok   = zmesh_fttr_check_l1(fc, &l1);
		l2_ok   = zmesh_fttr_check_l2(fc, l2_reason, sizeof(l2_reason));

		if (!yielded && !bridged && l1_ok && l2_ok) {
			uint64_t end_ms = zmesh_mono_ms() + 5000ULL;
			while (zmesh_mono_ms() < end_ms && !l3_ok) {
				bool reopen = false;
				zmesh_fttr_adopt_tick(fc, ag, zmesh_mono_ms(), &reopen);
				if (fc->probe_fd >= 0) {
					struct pollfd pfd = { .fd = fc->probe_fd, .events = POLLIN };
					int prc = poll(&pfd, 1U, 250);
					if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
						(void)poll(NULL, 0U, 100);
					} else if (prc > 0 && (pfd.revents & POLLIN)) {
						if (zmesh_fttr_handle_probe_rx(fc, ag)) {
							l3_ok = true;
							zmesh_format_mac(fc->ctrl_mac, ctrl_s);
						}
					}
				} else {
					break;
				}
			}
		}
		(void)zmesh_json_escape(y_esc, sizeof(y_esc), y_reason);
		(void)zmesh_json_escape(l2_esc, sizeof(l2_esc), l2_reason);
		(void)zmesh_json_escape(vend_esc, sizeof(vend_esc), l1.olt_vendor);
		(void)zmesh_json_escape(eq_esc, sizeof(eq_esc), l1.olt_equipment_id);
		printf("{\"yielded\":%s,\"yield_reason\":\"%s\",\"pon_bridged\":%s,"
		       "\"fttr_cascade\":%s,"
		       "\"l1_ok\":%s,\"pond\":%s,\"auth_ok\":%s,"
		       "\"olt_vendor\":\"%s\",\"olt_eq\":\"%s\","
		       "\"service_ready\":%s,\"pon_carrier\":%s,"
		       "\"l2_ok\":%s,\"l2_reason\":\"%s\","
		       "\"l3_ok\":%s,\"l3_tx\":%u,\"l3_ctrl_mac\":\"%s\"}\n",
		       yielded ? "true" : "false", y_esc,
		       bridged ? "true" : "false",
		       cascade ? "true" : "false",
		       l1_ok ? "true" : "false",
		       l1.pond_reachable ? "true" : "false",
		       l1.auth_ok ? "true" : "false",
		       vend_esc, eq_esc,
		       l1.service_ready ? "true" : "false",
		       l1.pon_carrier ? "true" : "false",
		       l2_ok ? "true" : "false", l2_esc,
		       l3_ok ? "true" : "false", (unsigned)fc->probe_tx_cnt, ctrl_s);
		zmesh_fttr_adopt_close(fc);
		free(fc);
		free(ag);
		return 0;
	}

	rc = run_daemon_loop(ag, bridge, udp_port, ctrl_ip, no_preempt, detach_bg,
			     fttr_adopt, fttr_dry_run);
	free(ag);
	return rc;
}
