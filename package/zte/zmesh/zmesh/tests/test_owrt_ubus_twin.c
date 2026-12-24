/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_owrt_ubus_twin.c — Stage Z3 Real-Socket Digital-Twin & Counter-Proof Suite
 * Verifies proto_owrt_ubus.c against a multi-threaded non-blocking uhttpd-mod-ubus
 * digital twin over real kernel AF_UNIX socketpair streams under ASAN+UBSAN.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_1905.h"
#include "zmeshd_ir.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

extern void zmesh_owrt_ubus_set_test_dialer(
	int (*fn)(const char *host, uint16_t port, void *ctx), void *ctx);

struct mock_ubus_srv {
	pthread_mutex_t lock;
	pthread_cond_t  cond;
	int             q_fds[64];
	size_t          q_head;
	size_t          q_tail;
	bool            stop;
	bool            expire_token_once;
	char            active_sid[36];
	unsigned        login_calls;
	unsigned        uci_set_calls;
	unsigned        uci_apply_calls;
	unsigned        uci_confirm_calls;
	unsigned        hostapd_ubus_calls;
	unsigned        hostapd_cli_calls;
	int             uci_mode;
	bool            saw_bogus_iwinfo;
	char            last_uci_set_json[1024];
	char            first_uci_set_json[1024];
	char            last_uci_set_2g[512];
	char            last_uci_set_5g[512];
	char            last_cli_json[512];
};

static void sleep_ms(unsigned ms)
{
	struct timespec ts;
	ts.tv_sec = (time_t)(ms / 1000U);
	ts.tv_nsec = (long)((ms % 1000U) * 1000000UL);
	(void)nanosleep(&ts, NULL);
}

static int twin_dial_ubus(const char *host, uint16_t port, void *ctx)
{
	struct mock_ubus_srv *srv = (struct mock_ubus_srv *)ctx;
	int sv[2];

	(void)host;
	(void)port;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return -1;

	pthread_mutex_lock(&srv->lock);
	srv->q_fds[srv->q_tail % 64U] = sv[1];
	srv->q_tail++;
	pthread_cond_signal(&srv->cond);
	pthread_mutex_unlock(&srv->lock);
	return sv[0];
}

static void send_fragmented_http(int cfd, const char *json_body)
{
	char hdr[256];
	size_t blen = strlen(json_body);
	int hlen = snprintf(hdr, sizeof(hdr),
			    "HTTP/1.1 200 OK\r\n"
			    "Content-Type: application/json\r\n"
			    "Content-Length: %zu\r\n\r\n", blen);
	size_t split = blen / 2U;

	/* Deliberately fragment response into 4 separate stream writes (CP-Z3-03) */
	(void)send(cfd, hdr, (size_t)(hlen / 2), 0);
	sleep_ms(1U);
	(void)send(cfd, hdr + (hlen / 2), (size_t)(hlen - (hlen / 2)), 0);
	if (split > 0U)
		(void)send(cfd, json_body, split, 0);
	sleep_ms(1U);
	(void)send(cfd, json_body + split, blen - split, 0);
}

static void *mock_ubus_thread(void *arg)
{
	struct mock_ubus_srv *srv = (struct mock_ubus_srv *)arg;

	for (;;) {
		int cfd = -1;
		char req[4096];
		ssize_t n;
		size_t total = 0U;
		const char *body;
		char resp[4096];

		pthread_mutex_lock(&srv->lock);
		while (!srv->stop && srv->q_head == srv->q_tail)
			pthread_cond_wait(&srv->cond, &srv->lock);
		if (srv->stop && srv->q_head == srv->q_tail) {
			pthread_mutex_unlock(&srv->lock);
			break;
		}
		cfd = srv->q_fds[srv->q_head % 64U];
		srv->q_head++;
		pthread_mutex_unlock(&srv->lock);

		while (total + 1U < sizeof(req)) {
			n = recv(cfd, req + total, sizeof(req) - 1U - total, 0);
			if (n <= 0)
				break;
			total += (size_t)n;
			req[total] = '\0';
			if (strstr(req, "\r\n\r\n") != NULL && strchr(req, '}') != NULL)
				break;
		}
		req[total] = '\0';
		body = strstr(req, "\r\n\r\n");
		body = body ? (body + 4) : req;

		pthread_mutex_lock(&srv->lock);
		if (strstr(body, "\"session\",\"login\"") != NULL) {
			srv->login_calls++;
			if (strstr(body, "\"password\":\"QwrtRoot#2026\"") != NULL) {
				snprintf(srv->active_sid, sizeof(srv->active_sid),
					 "a1b2c3d4e5f60718293a4b5c6d7e8f%02u",
					 srv->login_calls & 0xFFU);
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,"
					 "{\"ubus_rpc_session\":\"%s\",\"timeout\":300}]}",
					 srv->active_sid);
			} else {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[6]}");
			}
		} else if (!srv->active_sid[0] || strstr(body, srv->active_sid) == NULL ||
			   srv->expire_token_once) {
			srv->expire_token_once = false;
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,"
				 "\"error\":{\"code\":-32002,\"message\":\"Access denied\"}}");
		} else if (strstr(body, "\"system\",\"board\"") != NULL) {
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,"
				 "{\"hostname\":\"JDCloud-AX1800\","
				 "\"model\":\"JDCloud AX1800 Pro\","
				 "\"board_name\":\"jdcloud,ax1800-pro\","
				 "\"release\":{\"distribution\":\"QWRT\","
				 "\"description\":\"QWRT 25.12.2 r26.12.05 @ QWRT\"}}]}");
		} else if (strstr(body, "\"uci\",\"get\"") != NULL) {
			if (srv->uci_mode == 1) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"values\":{"
					 "\"wifi0\":{\".type\":\"wifi-device\",\"band\":\"2g\",\"channel\":\"6\",\"htmode\":\"HE40\"},"
					 "\"wifi1\":{\".type\":\"wifi-device\",\"band\":\"5g\",\"channel\":\"149\",\"htmode\":\"HE80\"},"
					 "\"ath0\":{\".type\":\"wifi-iface\",\"device\":\"wifi0\",\"mode\":\"ap\",\"ssid\":\"QWRT-2G\"},"
					 "\"ath1\":{\".type\":\"wifi-iface\",\"device\":\"wifi1\",\"mode\":\"ap\",\"ssid\":\"QWRT-5G\"}"
					 "}}]}");
			} else if (srv->uci_mode == 2) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"values\":{"
					 "\"radio0\":{\".type\":\"wifi-device\",\"band\":\"2g\",\"channel\":\"6\",\"htmode\":\"HE40\"},"
					 "\"radio1\":{\".type\":\"wifi-device\",\"band\":\"5g\",\"channel\":\"149\",\"htmode\":\"HE80\"},"
					 "\"default_radio0\":{\".type\":\"wifi-iface\",\"device\":\"radio0\",\"mode\":\"ap\",\"ssid\":\"OWRT-2G\"},"
					 "\"cfg033579\":{\".type\":\"wifi-iface\",\"device\":\"radio1\",\"mode\":\"ap\",\"ssid\":\"OWRT-5G\"}"
					 "}}]}");
			} else if (srv->uci_mode == 3) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"values\":{"
					 "\"wifi0\":{\".type\":\"wifi-device\",\"type\":\"qcawificfg80211\",\"hwmode\":\"11axa\",\"channel\":\"auto\",\"htmode\":\"HT160\"},"
					 "\"wifi1\":{\".type\":\"wifi-device\",\"type\":\"qcawificfg80211\",\"hwmode\":\"11axg\",\"channel\":\"auto\",\"htmode\":\"HT40\"},"
					 "\"ath0\":{\".type\":\"wifi-iface\",\"device\":\"wifi0\",\"mode\":\"ap\",\"ssid\":\"QWRT_5G\"},"
					 "\"ath1\":{\".type\":\"wifi-iface\",\"device\":\"wifi1\",\"mode\":\"ap\",\"ssid\":\"QWRT_2G\"}"
					 "}}]}");
			} else {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"values\":{"
					 "\"wifi0\":{\".type\":\"wifi-device\",\"band\":\"2g\",\"channel\":\"6\",\"htmode\":\"HE40\"},"
					 "\"wifi1\":{\".type\":\"wifi-device\",\"band\":\"5g\",\"channel\":\"149\",\"htmode\":\"HE80\"},"
					 "\"default_wifi0\":{\".type\":\"wifi-iface\",\"device\":\"wifi0\",\"mode\":\"ap\",\"ifname\":\"ath0\",\"ssid\":\"QWRT-2G\"},"
					 "\"default_wifi1\":{\".type\":\"wifi-iface\",\"device\":\"wifi1\",\"mode\":\"ap\",\"ifname\":\"ath1\",\"ssid\":\"QWRT-5G\"}"
					 "}}]}");
			}
		} else if (strstr(body, "\"network.wireless\",\"status\"") != NULL) {
			if (srv->uci_mode == 1) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{"
					 "\"wifi0\":{\"up\":true,\"config\":{\"band\":\"2g\",\"channel\":6,\"htmode\":\"HE40\"},"
					 "\"interfaces\":[{\"section\":\"ath0\",\"config\":{\"mode\":\"ap\",\"ssid\":\"QWRT-2G\"}}]},"
					 "\"wifi1\":{\"up\":true,\"config\":{\"band\":\"5g\",\"channel\":149,\"htmode\":\"HE80\"},"
					 "\"interfaces\":[{\"section\":\"ath1\",\"config\":{\"mode\":\"ap\",\"ssid\":\"QWRT-5G\"}}]}"
					 "}]}");
			} else if (srv->uci_mode == 2) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{"
					 "\"radio0\":{\"up\":true,\"config\":{\"band\":\"2g\",\"channel\":6,\"htmode\":\"HE40\"},"
					 "\"interfaces\":[{\"section\":\"default_radio0\",\"ifname\":\"phy0-ap0\",\"config\":{\"mode\":\"ap\",\"ssid\":\"OWRT-2G\"}}]},"
					 "\"radio1\":{\"up\":true,\"config\":{\"band\":\"5g\",\"channel\":149,\"htmode\":\"HE80\"},"
					 "\"interfaces\":[{\"section\":\"cfg033579\",\"ifname\":\"phy1-ap0\",\"config\":{\"mode\":\"ap\",\"ssid\":\"OWRT-5G\"}}]}"
					 "}]}");
			} else if (srv->uci_mode == 3) {
				/* Real QWRT qcawificfg80211 returns [0] (no payload) for network.wireless status */
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0]}");
			} else {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{"
					 "\"wifi0\":{\"up\":true,\"config\":{\"band\":\"2g\",\"channel\":6,\"htmode\":\"HE40\"},"
					 "\"interfaces\":[{\"section\":\"default_wifi0\",\"ifname\":\"ath0\",\"config\":{\"mode\":\"ap\",\"ssid\":\"QWRT-2G\"}}]},"
					 "\"wifi1\":{\"up\":true,\"config\":{\"band\":\"5g\",\"channel\":149,\"htmode\":\"HE80\"},"
					 "\"interfaces\":[{\"section\":\"default_wifi1\",\"ifname\":\"ath1\",\"config\":{\"mode\":\"ap\",\"ssid\":\"QWRT-5G\"}}]}"
					 "}]}");
			}
		} else if (strstr(body, "\"iwinfo\",\"info\"") != NULL) {
			if (strstr(body, "\"default_radio0\"") != NULL || strstr(body, "\"cfg033579\"") != NULL)
				srv->saw_bogus_iwinfo = true;
			if (strstr(body, "\"ath0\"") != NULL || strstr(body, "\"phy0-ap0\"") != NULL) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,"
					 "{\"bssid\":\"68:DB:54:AA:11:24\",\"ssid\":\"QWRT-2G\","
					 "\"channel\":6,\"txpower\":20,\"htmode\":\"HE40\"}]}");
			} else {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,"
					 "{\"bssid\":\"68:DB:54:AA:11:25\",\"ssid\":\"QWRT-5G\","
					 "\"channel\":149,\"txpower\":23,\"htmode\":\"HE80\"}]}");
			}
		} else if (strstr(body, "\"iwinfo\",\"assoclist\"") != NULL) {
			if (strstr(body, "\"ath1\"") != NULL) {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"results\":["
					 "{\"mac\":\"AA:BB:CC:00:11:22\",\"signal\":-51,"
					 "\"connected_time\":420,"
					 "\"tx\":{\"he\":true,\"rate\":1200900},\"rx\":{\"he\":true,\"rate\":866700}}"
					 "]}]}");
			} else {
				snprintf(resp, sizeof(resp),
					 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"results\":[]}]}");
			}
		} else if (strstr(body, "\"uci\",\"set\"") != NULL) {
			srv->uci_set_calls++;
			if (srv->uci_set_calls == 1U)
				snprintf(srv->first_uci_set_json,
					 sizeof(srv->first_uci_set_json), "%s", body);
			snprintf(srv->last_uci_set_json, sizeof(srv->last_uci_set_json), "%s", body);
			if (strstr(body, "\"ath0\"") != NULL)
				snprintf(srv->last_uci_set_2g, sizeof(srv->last_uci_set_2g), "%s", body);
			else if (strstr(body, "\"ath1\"") != NULL)
				snprintf(srv->last_uci_set_5g, sizeof(srv->last_uci_set_5g), "%s", body);
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0]}");
		} else if (strstr(body, "\"uci\",\"apply\"") != NULL) {
			assert(strstr(body, "\"rollback\":true") != NULL);
			srv->uci_apply_calls++;
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0]}");
		} else if (strstr(body, "\"uci\",\"confirm\"") != NULL) {
			srv->uci_confirm_calls++;
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0]}");
		} else if (strstr(body, "\"hostapd.ath1\",\"bss_transition_request\"") != NULL) {
			srv->hostapd_ubus_calls++;
			/* Simulate QWRT qca-hostapd without libubus.so (-32000 Object not found) */
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,"
				 "\"error\":{\"code\":-32000,\"message\":\"Object not found\"}}");
		} else if (strstr(body, "\"file\",\"exec\"") != NULL) {
			srv->hostapd_cli_calls++;
			snprintf(srv->last_cli_json, sizeof(srv->last_cli_json), "%s", body);
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{\"code\":0}]}");
		} else {
			snprintf(resp, sizeof(resp),
				 "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[0,{}]}");
		}
		pthread_mutex_unlock(&srv->lock);

		send_fragmented_http(cfd, resp);
		(void)close(cfd);
	}
	return NULL;
}

struct twin_host_env {
	struct zmesh_node_cred cred;
	bool                   unbound;
	unsigned               reported_clients;
	struct zmesh_client_ir last_cli;
};

static bool twin_get_cred(void *ctx, const uint8_t al_mac[6],
			  const char *mgmt_ip, struct zmesh_node_cred *out)
{
	struct twin_host_env *env = (struct twin_host_env *)ctx;
	(void)al_mac;
	(void)mgmt_ip;
	*out = env->cred;
	return true;
}

static bool twin_is_unbound(void *ctx, const uint8_t al_mac[6])
{
	struct twin_host_env *env = (struct twin_host_env *)ctx;
	(void)al_mac;
	return env->unbound;
}

static void twin_report_client(void *ctx, const uint8_t node_al[6],
			       const struct zmesh_client_ir *cli)
{
	struct twin_host_env *env = (struct twin_host_env *)ctx;
	(void)node_al;
	env->reported_clients++;
	env->last_cli = *cli;
}

int main(void)
{
	struct mock_ubus_srv srv;
	pthread_t tid;
	struct zmeshd_ir_ctx ir;
	struct twin_host_env henv;
	struct zmesh_mod_host_api hapi;
	struct zmesh_node_ir nd;
	struct zmesh_action_ir act;
	uint8_t lldp_buf[512];
	size_t lldp_len = 0U;
	struct zmesh_rx_frame rx;
	struct zmesh_ir_event ev;
	const uint8_t chassis_mac[6] = { 0x68, 0xDB, 0x54, 0xAA, 0x11, 0x22 };
	const uint8_t port_src_mac[6] = { 0x68, 0xDB, 0x54, 0xAA, 0x11, 0x23 };
	const uint8_t ipv4[4] = { 192, 168, 1, 2 };
	const uint8_t asus_oui[3] = { 0xF8, 0x32, 0xE4 };
	const uint8_t sta_mac[6] = { 0xAA, 0xBB, 0xCC, 0x00, 0x11, 0x22 };
	const uint8_t dst_bssid[6] = { 0x68, 0xDB, 0x54, 0xBB, 0x55, 0x66 };
	unsigned tick;

	zmeshd_ir_init(&ir);
	zmeshd_ir_register_builtins(&ir);
	assert(zmeshd_ir_find_module(&ir, "owrt_ubus") != NULL);
	assert(zmeshd_ir_has_capability(&ir, ZMESH_MOD_CAP_AGENTLESS_L3));

	/* 1. Positive LLDP discovery + FG-ZIR-02 canonical Chassis MAC */
	assert(zmesh_lldp_build(lldp_buf, sizeof(lldp_buf), &lldp_len,
				chassis_mac, "eth0", 120U, "JDCloud-AX1800",
				"QWRT 25.12.2 r26.12.05 @ QWRT", ipv4,
				NULL, 0U, NULL, 0U) == ZMESH_OK);
	memset(&rx, 0, sizeof(rx));
	rx.ethertype = ZMESH_ETH_P_LLDP;
	memcpy(rx.src_mac, port_src_mac, 6U);
	rx.payload = lldp_buf;
	rx.payload_len = lldp_len;
	assert(zmeshd_ir_translate_rx(&ir, &rx, &ev) == ZMESH_OK);
	assert(strcmp(ev.source_proto, "owrt_ubus") == 0);
	assert(memcmp(ev.node.al_mac, chassis_mac, 6U) == 0);
	assert(strcmp(ev.node.vendor, "QWRT") == 0);
	assert(strcmp(ev.node.mgmt_ip, "192.168.1.2") == 0);

	/* 2. Counter-Proof CP-Z3-01 (FG-ZIR-03): F8:32:E4 LLDP yield & non-OpenWrt switch reject */
	assert(zmesh_lldp_build(lldp_buf, sizeof(lldp_buf), &lldp_len,
				chassis_mac, "eth0", 120U, "QWRT-QMesh",
				"QWRT 25.12.2 r26.12.20 @ QWRT", ipv4,
				asus_oui, 0x01U, (const uint8_t *)"RE", 2U) == ZMESH_OK);
	rx.payload_len = lldp_len;
	assert(zmeshd_ir_translate_rx(&ir, &rx, &ev) == ZMESH_ERR_UNSUPPORTED);

	assert(zmesh_lldp_build(lldp_buf, sizeof(lldp_buf), &lldp_len,
				chassis_mac, "Gi0/1", 120U, "CoreSwitch",
				"Cisco IOS Software, C2960", ipv4,
				NULL, 0U, NULL, 0U) == ZMESH_OK);
	rx.payload_len = lldp_len;
	assert(zmeshd_ir_translate_rx(&ir, &rx, &ev) == ZMESH_ERR_UNSUPPORTED);
	printf("[PASS] Stage Z3 LLDP Discovery + FG-ZIR-02 Chassis MAC + FG-ZIR-03 F8:32:E4 Yield\n");

	/* Start real kernel AF_UNIX socketpair digital-twin uhttpd-mod-ubus server */
	memset(&srv, 0, sizeof(srv));
	pthread_mutex_init(&srv.lock, NULL);
	pthread_cond_init(&srv.cond, NULL);
	zmesh_owrt_ubus_set_test_dialer(twin_dial_ubus, &srv);
	assert(pthread_create(&tid, NULL, mock_ubus_thread, &srv) == 0);

	memset(&nd, 0, sizeof(nd));
	memcpy(nd.al_mac, chassis_mac, 6U);
	snprintf(nd.proto_id, sizeof(nd.proto_id), "owrt_ubus");

	memset(&henv, 0, sizeof(henv));
	snprintf(henv.cred.host, sizeof(henv.cred.host), "twin:192.168.1.2");
	snprintf(henv.cred.username, sizeof(henv.cred.username), "root");
	snprintf(henv.cred.password, sizeof(henv.cred.password), "WrongPassword!");
	henv.cred.has_explicit = true;

	memset(&hapi, 0, sizeof(hapi));
	snprintf(hapi.ssid, sizeof(hapi.ssid), "ZMesh\"Lab;$(reboot)");
	snprintf(hapi.passphrase, sizeof(hapi.passphrase), "Key'With$Special!2026");
	hapi.akm_mask = ZMESH_AKM_PSK2_SAE;
	hapi.host_ctx = &henv;
	hapi.get_node_cred = twin_get_cred;
	hapi.is_node_unbound = twin_is_unbound;
	hapi.report_client = twin_report_client;

	/* 3. Counter-Proof CP-Z3-02 (FG-ZIR-08): Wrong password must lock after 1 attempt */
	for (tick = 0U; tick < 10U; ++tick) {
		hapi.now_ms = zmesh_mono_ms() + (uint64_t)tick * 1000ULL;
		zmeshd_ir_dispatch_tick(&ir, &hapi, &nd, 1U);
		sleep_ms(4U);
	}
	pthread_mutex_lock(&srv.lock);
	assert(srv.login_calls == 1U);
	pthread_mutex_unlock(&srv.lock);
	assert(nd.need_re_pair && !nd.encrypted_ready);
	assert(strcmp(nd.tx_status, "auth_failed") == 0);
	printf("[PASS] Stage Z3 CP-Z3-02 (FG-ZIR-08): Single-attempt auth_failed lockout verified\n");

	/* 4. Update password -> Adopt -> Fragmented HTTP multi-step probe & STA telemetry */
	snprintf(henv.cred.password, sizeof(henv.cred.password), "QwrtRoot#2026");
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_ADOPT;
	hapi.now_ms = zmesh_mono_ms();
	assert(zmeshd_ir_exec_action(&ir, &hapi, &nd, &act) == ZMESH_OK);
	for (tick = 0U; tick < 30U && henv.reported_clients == 0U; ++tick) {
		sleep_ms(5U);
		hapi.now_ms = zmesh_mono_ms();
		zmeshd_ir_dispatch_tick(&ir, &hapi, &nd, 1U);
	}
	assert(nd.encrypted_ready && !nd.need_re_pair);
	assert(strcmp(nd.model, "JDCloud AX1800 Pro") == 0);
	assert(nd.radio_count == 2U);
	assert(henv.reported_clients >= 1U);
	assert(henv.last_cli.signal_dbm == -51);
	assert(henv.last_cli.tx_mbps == 1201U && henv.last_cli.rx_mbps == 867U);
	printf("[PASS] Stage Z3 Fragmented HTTP ubus Probe: 2 Radios + STA RSSI/Rate Telemetry\n");

	/*
	 * 5. Positive + CP-Z3-04 (FG-ZIR-09/10): Shell-safe uci.set + 2PC uci.apply -> uci.confirm.
	 * Dual-band unification off: the 5G section gets the 5G SSID/key/AKM.
	 */
	hapi.split_band = true;
	snprintf(hapi.ssid_5g, sizeof(hapi.ssid_5g), "ZMesh-5G\"Lab");
	snprintf(hapi.passphrase_5g, sizeof(hapi.passphrase_5g), "Key5G-Only-2026");
	hapi.akm_mask_5g = ZMESH_AKM_PSK2;
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_WIRELESS_SYNC;
	hapi.now_ms = zmesh_mono_ms();
	assert(zmeshd_ir_exec_action(&ir, &hapi, &nd, &act) == ZMESH_OK);
	for (tick = 0U; tick < 30U; ++tick) {
		unsigned ap_cnt;
		sleep_ms(5U);
		hapi.now_ms = zmesh_mono_ms();
		zmeshd_ir_dispatch_tick(&ir, &hapi, &nd, 1U);
		pthread_mutex_lock(&srv.lock);
		ap_cnt = srv.uci_apply_calls;
		pthread_mutex_unlock(&srv.lock);
		if (ap_cnt > 0U && strcmp(nd.tx_status, "2pc_applied") == 0)
			break;
	}
	pthread_mutex_lock(&srv.lock);
	assert(srv.uci_set_calls == 2U);
	assert(srv.uci_apply_calls == 1U);
	assert(strstr(srv.first_uci_set_json, "ZMesh\\\"Lab;$(reboot)") != NULL);
	assert(strstr(srv.first_uci_set_json, "\"encryption\":\"sae-mixed\"") != NULL);
	assert(strstr(srv.first_uci_set_json, "Key5G-Only-2026") == NULL);
	assert(strstr(srv.last_uci_set_json, "\"ssid\":\"ZMesh-5G\\\"Lab\"") != NULL);
	assert(strstr(srv.last_uci_set_json, "\"key\":\"Key5G-Only-2026\"") != NULL);
	assert(strstr(srv.last_uci_set_json, "\"encryption\":\"psk2+ccmp\"") != NULL);
	pthread_mutex_unlock(&srv.lock);

	/* Next tick executes uci.confirm({}) to seal 2PC */
	for (tick = 0U; tick < 20U; ++tick) {
		unsigned cf_cnt;
		sleep_ms(5U);
		hapi.now_ms = zmesh_mono_ms() + 6000ULL;
		zmeshd_ir_dispatch_tick(&ir, &hapi, &nd, 1U);
		pthread_mutex_lock(&srv.lock);
		cf_cnt = srv.uci_confirm_calls;
		pthread_mutex_unlock(&srv.lock);
		if (cf_cnt > 0U && strcmp(nd.tx_status, "synced") == 0)
			break;
	}
	assert(strcmp(nd.tx_status, "synced") == 0);
	printf("[PASS] Stage Z3 2PC Wireless Sync: Escaped SSID + uci.apply(rollback) + uci.confirm\n");

	/* 6. CP-Z3-05: Token expiry (-32002) auto-renewal + qca-hostapd (-32000) CLI BTM fallback */
	pthread_mutex_lock(&srv.lock);
	srv.expire_token_once = true;
	pthread_mutex_unlock(&srv.lock);
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_STEER;
	act.band = 1U;
	memcpy(act.sta_mac, sta_mac, 6U);
	memcpy(act.target_bssid, dst_bssid, 6U);
	act.disassoc_timer = 120U;
	hapi.now_ms = zmesh_mono_ms() + 12000ULL;
	assert(zmeshd_ir_exec_action(&ir, &hapi, &nd, &act) == ZMESH_OK);
	for (tick = 0U; tick < 30U; ++tick) {
		unsigned cli_cnt;
		sleep_ms(5U);
		hapi.now_ms = zmesh_mono_ms() + 12000ULL;
		zmeshd_ir_dispatch_tick(&ir, &hapi, &nd, 1U);
		pthread_mutex_lock(&srv.lock);
		cli_cnt = srv.hostapd_cli_calls;
		pthread_mutex_unlock(&srv.lock);
		if (cli_cnt > 0U && strcmp(nd.tx_status, "steered") == 0)
			break;
	}
	pthread_mutex_lock(&srv.lock);
	assert(srv.login_calls == 3U); /* 1 failed + 1 adopt + 1 auto-renew */
	assert(srv.hostapd_ubus_calls == 1U);
	assert(srv.hostapd_cli_calls == 1U);
	assert(strstr(srv.last_cli_json, "\"/usr/sbin/hostapd_cli\"") != NULL);
	assert(strstr(srv.last_cli_json, "\"bss_tm_req\"") != NULL);
	pthread_mutex_unlock(&srv.lock);
	assert(strcmp(nd.tx_status, "steered") == 0);
	printf("[PASS] Stage Z3 CP-Z3-05: -32002 Token Renewal + -32000 hostapd_cli BTM Fallback\n");

	/* 7. CP-Z3-06 (FG-ZIR-05): Unbind wipes peer state & blocks passive polling */
	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_UNBIND;
	assert(zmeshd_ir_exec_action(&ir, &hapi, &nd, &act) == ZMESH_OK);
	henv.unbound = true;
	{
		unsigned prev_logins;
		pthread_mutex_lock(&srv.lock);
		prev_logins = srv.login_calls;
		pthread_mutex_unlock(&srv.lock);
		hapi.now_ms = zmesh_mono_ms() + 60000ULL;
		zmeshd_ir_dispatch_tick(&ir, &hapi, &nd, 1U);
		sleep_ms(5U);
		pthread_mutex_lock(&srv.lock);
		assert(srv.login_calls == prev_logins);
		pthread_mutex_unlock(&srv.lock);
	}
	printf("[PASS] Stage Z3 CP-Z3-06 (FG-ZIR-05): Unbind session wipe & non-resurrection verified\n");

	/* 8. CP-Z3-07 (#391 + #386): QWRT node without UCI/status ifname (section=ath0/ath1)
	 *    + split-band 2.4G/5G WIRELESS_SYNC */
	{
		struct zmesh_node_ir qnd;
		const uint8_t qmac[6] = { 0x68, 0xDB, 0x54, 0xBB, 0x22, 0x01 };
		int k;

		memset(&qnd, 0, sizeof(qnd));
		memcpy(qnd.al_mac, qmac, 6U);
		snprintf(qnd.proto_id, sizeof(qnd.proto_id), "owrt_ubus");
		snprintf(qnd.mgmt_ip, sizeof(qnd.mgmt_ip), "192.168.1.89");
		qnd.online = true;
		henv.unbound = false;
		pthread_mutex_lock(&srv.lock);
		srv.uci_mode = 1;
		srv.saw_bogus_iwinfo = false;
		srv.last_uci_set_2g[0] = '\0';
		srv.last_uci_set_5g[0] = '\0';
		pthread_mutex_unlock(&srv.lock);
		for (k = 0; k < 40 && (qnd.radio_count < 2U || zmesh_mac_is_zero(qnd.radios[0].bssid) || zmesh_mac_is_zero(qnd.radios[1].bssid)); ++k) {
			sleep_ms(5U);
			hapi.now_ms = zmesh_mono_ms();
			zmeshd_ir_dispatch_tick(&ir, &hapi, &qnd, 1U);
		}
		assert(qnd.radio_count >= 2U);
		assert(strcmp(qnd.radios[0].ifname, "ath0") == 0);
		assert(strcmp(qnd.radios[1].ifname, "ath1") == 0);
		assert(!zmesh_mac_is_zero(qnd.radios[0].bssid));
		assert(!zmesh_mac_is_zero(qnd.radios[1].bssid));

		/* Split-band WIRELESS_SYNC writes Home-2G to ath0 and Home-5G to ath1 */
		hapi.split_band = true;
		snprintf(hapi.ssid, sizeof(hapi.ssid), "Home-2G");
		snprintf(hapi.ssid_5g, sizeof(hapi.ssid_5g), "Home-5G");
		snprintf(hapi.passphrase_5g, sizeof(hapi.passphrase_5g), "pass5g5g");
		memset(&act, 0, sizeof(act));
		act.kind = ZMESH_ACT_WIRELESS_SYNC;
		hapi.now_ms = zmesh_mono_ms();
		assert(zmeshd_ir_exec_action(&ir, &hapi, &qnd, &act) == ZMESH_OK);
		for (k = 0; k < 40 && strcmp(qnd.tx_status, "synced") != 0; ++k) {
			sleep_ms(5U);
			hapi.now_ms = zmesh_mono_ms();
			zmeshd_ir_dispatch_tick(&ir, &hapi, &qnd, 1U);
		}
		pthread_mutex_lock(&srv.lock);
		assert(strstr(srv.last_uci_set_2g, "\"Home-2G\"") != NULL);
		assert(strstr(srv.last_uci_set_5g, "\"Home-5G\"") != NULL);
		assert(strstr(srv.last_uci_set_5g, "\"pass5g5g\"") != NULL);
		pthread_mutex_unlock(&srv.lock);
		printf("[PASS] Stage Z3 CP-Z3-07 (#391/#386): QWRT section-name fallback (ath0/ath1) + split-band sync verified\n");
	}

	/* 9. CP-Z3-08 (#391 anti-regression): Standard OpenWrt default_radio0/cfg033579 never sent to iwinfo */
	{
		struct zmesh_node_ir ond;
		const uint8_t omac[6] = { 0x68, 0xDB, 0x54, 0xCC, 0x33, 0x01 };
		int k;

		memset(&ond, 0, sizeof(ond));
		memcpy(ond.al_mac, omac, 6U);
		snprintf(ond.proto_id, sizeof(ond.proto_id), "owrt_ubus");
		snprintf(ond.mgmt_ip, sizeof(ond.mgmt_ip), "192.168.1.90");
		ond.online = true;
		pthread_mutex_lock(&srv.lock);
		srv.uci_mode = 2;
		srv.saw_bogus_iwinfo = false;
		pthread_mutex_unlock(&srv.lock);
		for (k = 0; k < 40 && (ond.radio_count < 2U || zmesh_mac_is_zero(ond.radios[0].bssid) || zmesh_mac_is_zero(ond.radios[1].bssid)); ++k) {
			sleep_ms(5U);
			hapi.now_ms = zmesh_mono_ms();
			zmeshd_ir_dispatch_tick(&ir, &hapi, &ond, 1U);
		}
		pthread_mutex_lock(&srv.lock);
		assert(!srv.saw_bogus_iwinfo);
		pthread_mutex_unlock(&srv.lock);
		assert(ond.radio_count >= 2U);
		assert(strcmp(ond.radios[0].ifname, "phy0-ap0") == 0);
		assert(strcmp(ond.radios[1].ifname, "phy1-ap0") == 0);
		printf("[PASS] Stage Z3 CP-Z3-08 (#391): Standard OpenWrt default_radio0/cfg033579 isolation & phy0-ap0 verified\n");
	}

	/* 10. CP-Z3-09: QWRT qcawificfg80211 with wifi0=5G(11axa) / wifi1=2.4G(11axg),
	 *     channel=auto, empty network.wireless status ([0]), STA assoclist telemetry,
	 *     split-band SSID sync & no broken QCA 11r */
	{
		struct zmesh_node_ir q2;
		const uint8_t q2mac[6] = { 0xF8, 0x8E, 0xA1, 0xCF, 0x2A, 0x50 };
		unsigned prev_cli = henv.reported_clients;
		int k;

		memset(&q2, 0, sizeof(q2));
		memcpy(q2.al_mac, q2mac, 6U);
		snprintf(q2.proto_id, sizeof(q2.proto_id), "owrt_ubus");
		snprintf(q2.mgmt_ip, sizeof(q2.mgmt_ip), "192.168.0.2");
		q2.online = true;
		henv.unbound = false;
		pthread_mutex_lock(&srv.lock);
		srv.uci_mode = 3;
		srv.last_uci_set_2g[0] = '\0';
		srv.last_uci_set_5g[0] = '\0';
		pthread_mutex_unlock(&srv.lock);
		for (k = 0; k < 40 && (q2.radio_count < 2U || henv.reported_clients <= prev_cli ||
				       zmesh_mac_is_zero(q2.radios[0].bssid) || zmesh_mac_is_zero(q2.radios[1].bssid)); ++k) {
			sleep_ms(5U);
			hapi.now_ms = zmesh_mono_ms();
			zmeshd_ir_dispatch_tick(&ir, &hapi, &q2, 1U);
		}
		assert(q2.radio_count >= 2U);
		assert(q2.radios[0].band == 1U && strcmp(q2.radios[0].ifname, "ath0") == 0);
		assert(q2.radios[1].band == 0U && strcmp(q2.radios[1].ifname, "ath1") == 0);
		assert(henv.reported_clients > prev_cli);
		assert(strcmp(henv.last_cli.phy_mode, "11ax") == 0);
		assert((q2.caps_mask & ZMESH_CAP_11R_FT) == 0U);

		/* Enable FT action + split-band sync: ath0(5G) must get Home-5G, ath1(2.4G) Home-2G */
		{
			unsigned prev_confirm;
			pthread_mutex_lock(&srv.lock);
			prev_confirm = srv.uci_confirm_calls;
			srv.last_uci_set_2g[0] = '\0';
			srv.last_uci_set_5g[0] = '\0';
			pthread_mutex_unlock(&srv.lock);
			q2.tx_status[0] = '\0';
			hapi.split_band = true;
			hapi.akm_mask_5g = 0U;
			snprintf(hapi.ssid, sizeof(hapi.ssid), "Home-2G");
			snprintf(hapi.ssid_5g, sizeof(hapi.ssid_5g), "Home-5G");
			snprintf(hapi.passphrase_5g, sizeof(hapi.passphrase_5g), "pass5g5g");
			memset(&act, 0, sizeof(act));
			act.kind = ZMESH_ACT_SYNC_FT;
			act.ft_enable = true;
			act.mdid = 0x5A4DU;
			hapi.now_ms = zmesh_mono_ms();
			assert(zmeshd_ir_exec_action(&ir, &hapi, &q2, &act) == ZMESH_OK);
			for (k = 0; k < 40; ++k) {
				unsigned cur_confirm;
				pthread_mutex_lock(&srv.lock);
				cur_confirm = srv.uci_confirm_calls;
				pthread_mutex_unlock(&srv.lock);
				if (cur_confirm > prev_confirm && strcmp(q2.tx_status, "synced") == 0)
					break;
				sleep_ms(5U);
				hapi.now_ms = zmesh_mono_ms();
				zmeshd_ir_dispatch_tick(&ir, &hapi, &q2, 1U);
			}
			assert(strcmp(q2.tx_status, "synced") == 0);
			pthread_mutex_lock(&srv.lock);
			assert(srv.uci_confirm_calls > prev_confirm);
			/* In uci_mode 3, ath0 is 5G (wifi0 11axa) and ath1 is 2.4G (wifi1 11axg) */
			assert(strstr(srv.last_uci_set_2g, "\"Home-5G\"") != NULL);
			assert(strstr(srv.last_uci_set_5g, "\"Home-2G\"") != NULL);
			assert(strstr(srv.last_uci_set_2g, "\"ieee80211r\":\"1\"") == NULL);
			assert(strstr(srv.last_uci_set_5g, "\"ieee80211r\":\"1\"") == NULL);
			pthread_mutex_unlock(&srv.lock);
		}
		printf("[PASS] Stage Z3 CP-Z3-09: QWRT qcawificfg80211 hwmode band detection (wifi0=5G/wifi1=2.4G) + empty wifi status + safe FT verified\n");
	}

	pthread_mutex_lock(&srv.lock);
	srv.stop = true;
	pthread_cond_signal(&srv.cond);
	pthread_mutex_unlock(&srv.lock);
	(void)pthread_join(tid, NULL);
	pthread_mutex_destroy(&srv.lock);
	pthread_cond_destroy(&srv.cond);
	zmesh_owrt_ubus_set_test_dialer(NULL, NULL);
	zmeshd_ir_destroy(&ir);
	printf("[PASS] All Stage Z3 (proto_owrt_ubus) Digital-Twin & Counter-Proof Tests Passed!\n");
	return 0;
}
