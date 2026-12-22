/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_aimesh_twin.c — Stage Z4 QMesh / ASUS AiMesh Digital-Twin & Counter-Proof Suite
 * Verifies proto_aimesh.c (and coexistence with proto_owrt_ubus.c) over real kernel
 * AF_UNIX DGRAM (UDP 9999 / UDP 7788) and STREAM (TCP 7788) socketpairs under ASAN+UBSAN.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_1905.h"
#include "zmesh_crypto.h"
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

extern void zmesh_aimesh_attach_test_sockets(int udp9999_fd, int udp7788_fd);
extern int  zmesh_aimesh_accept_test_tcp(int stream_fd, const char *peer_ip);
extern int  zmesh_aimesh_parse_ibox_pkt(const struct zmesh_mod_host_api *host,
					const uint8_t *pkt, size_t pkt_len,
					const char *sender_ip);

static void sleep_ms(unsigned ms)
{
	struct timespec ts;
	ts.tv_sec = (time_t)(ms / 1000U);
	ts.tv_nsec = (long)((ms % 1000U) * 1000000UL);
	(void)nanosleep(&ts, NULL);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)((v >> 8) & 0xFFU);
	p[3] = (uint8_t)(v & 0xFFU);
}

static size_t tlv12_pack(uint8_t *out, uint32_t t, const void *v, size_t l)
{
	uint32_t crc = zmesh_crc32_raw0(0U, v, l);
	put_be32(out + 0U, t);
	put_be32(out + 4U, (uint32_t)l);
	put_be32(out + 8U, crc);
	if (l > 0U && v)
		memcpy(out + 12U, v, l);
	return 12U + l;
}

static int send_all_stream(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0U;
	while (off < len) {
		ssize_t w = send(fd, buf + off, len - off, 0);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (w == 0)
			return -1;
		off += (size_t)w;
	}
	return 0;
}

static int recv_exact_stream(int fd, uint8_t *buf, size_t len)
{
	size_t off = 0U;
	while (off < len) {
		ssize_t r = recv(fd, buf + off, len - off, 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			return -1;
		off += (size_t)r;
	}
	return 0;
}

static int recv_tlv12_stream(int fd, uint32_t *t_out, uint8_t *val_buf,
			     size_t val_cap, size_t *len_out)
{
	uint8_t hdr[12];
	uint32_t t, l, crc;

	if (recv_exact_stream(fd, hdr, 12U) != 0)
		return -1;
	t = get_be32(hdr + 0U);
	l = get_be32(hdr + 4U);
	crc = get_be32(hdr + 8U);
	if ((size_t)l > val_cap)
		return -1;
	if (l > 0U && recv_exact_stream(fd, val_buf, (size_t)l) != 0)
		return -1;
	assert(zmesh_crc32_raw0(0U, val_buf, (size_t)l) == crc);
	*t_out = t;
	*len_out = (size_t)l;
	return 0;
}

static size_t send_enc_tlv12(int fd, const uint8_t sk[32], uint32_t t, const char *json)
{
	uint8_t ct[2048], pkt[2064];
	size_t ct_len = 0U, plen;

	assert(zmesh_ecb256_seal_padded(sk, (const uint8_t *)json, strlen(json) + 1U,
					ct, sizeof(ct), &ct_len) == 0);
	plen = tlv12_pack(pkt, t, ct, ct_len);
	assert(send_all_stream(fd, pkt, plen) == 0);
	return plen;
}

struct qmesh_node_sim {
	int      fd;
	uint8_t  sk[32];
	char     rsp_join_json[1024];
	char     rsp_gkey_json[256];
	char     rsp_rpt_json[512];
	bool     expect_join_reject;
	bool     done;
};

static void *qmesh_node_thread(void *arg)
{
	struct qmesh_node_sim *sim = (struct qmesh_node_sim *)arg;
	uint8_t pkt[2048], body[2048], km[32], nc[32], ns[32], inner[128], rsa_ct[256];
	uint8_t pub_n[256], sk_in[96];
	uint32_t pub_e = 0U, t = 0U;
	size_t plen, blen = 0U, pt_len = 0U, l1, l2;
	char dec[1024];

	/* Step 1: Send REQ_KU (0x01), split into 2 stream writes to test partial framing */
	plen = tlv12_pack(pkt, 0x01U, NULL, 0U);
	assert(send_all_stream(sim->fd, pkt, 5U) == 0);
	sleep_ms(2U);
	assert(send_all_stream(sim->fd, pkt + 5U, plen - 5U) == 0);

	/* Step 2: Receive RES_KU (0x02) -> Inner(0x02, SPKI PEM) */
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x02U && blen > 400U);
	assert(get_be32(body + 0U) == 0x02U);
	{
		uint32_t pem_l = get_be32(body + 4U);
		uint32_t pem_crc = get_be32(body + 8U);
		assert(12U + (size_t)pem_l == blen);
		assert(zmesh_crc32_raw0(0U, body + 12U, pem_l) == pem_crc);
		assert(zmesh_rsa2048_import_spki_pem((const char *)(body + 12U), pem_l,
						     pub_n, &pub_e) == 0);
	}

	/* Step 3: Build REQ_NC (0x03) = RSA_PKCS1(Inner(0x01, KM[32]) || Inner(0x02, NC[32])) */
	zmesh_rng_bytes(km, 32U);
	zmesh_rng_bytes(nc, 32U);
	l1 = tlv12_pack(inner, 0x01U, km, 32U);
	l2 = tlv12_pack(inner + l1, 0x02U, nc, 32U);
	assert(l1 + l2 == 88U);
	assert(zmesh_rsa2048_pub_encrypt_pkcs1(pub_n, pub_e, inner, 88U, rsa_ct) == 0);
	plen = tlv12_pack(pkt, 0x03U, rsa_ct, 256U);
	assert(send_all_stream(sim->fd, pkt, plen) == 0);

	/* Step 4: Receive RES_NC (0x04) -> AES-256-ECB(KM) -> verify NC, extract NS -> derive SK */
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x04U && blen == 96U);
	assert(zmesh_ecb256_open_padded(km, body, blen, inner, sizeof(inner), &pt_len) == 0);
	assert(pt_len == 88U);
	assert(get_be32(inner + 0U) == 0x02U && get_be32(inner + 4U) == 32U);
	assert(memcmp(inner + 12U, nc, 32U) == 0);
	assert(get_be32(inner + 44U) == 0x03U && get_be32(inner + 48U) == 32U);
	memcpy(ns, inner + 56U, 32U);

	memcpy(sk_in + 0U, km, 32U);
	memcpy(sk_in + 32U, nc, 32U);
	memcpy(sk_in + 64U, ns, 32U);
	zmesh_hash256_oneshot(sk_in, 96U, sim->sk);

	/* Step 5: Send REP_OK (0x05) -> Receive ACK_OK (0x06) */
	plen = tlv12_pack(pkt, 0x05U, NULL, 0U);
	assert(send_all_stream(sim->fd, pkt, plen) == 0);
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x06U && blen == 0U);

	/* Step 6: Encrypted REQ_JOIN (0x0F) -> RSP_JOIN (0x10) -> ACK_JOIN (0x11) */
	(void)send_enc_tlv12(sim->fd, sim->sk, 0x0FU,
			     "{\"mac\":\"F8:32:E4:AA:BB:02\",\"model\":\"QWRT-AX1800\","
			     "\"fwver\":\"R26.12.20\",\"ip\":\"192.168.1.3\","
			     "\"ch2g\":11,\"ch5g\":149}");
	if (sim->expect_join_reject) {
		assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) != 0);
		sim->done = true;
		return NULL;
	}
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x10U);
	assert(zmesh_ecb256_open_padded(sim->sk, body, blen,
					(uint8_t *)sim->rsp_join_json,
					sizeof(sim->rsp_join_json) - 1U, &pt_len) == 0);
	sim->rsp_join_json[pt_len] = '\0';
	plen = tlv12_pack(pkt, 0x11U, NULL, 0U);
	assert(send_all_stream(sim->fd, pkt, plen) == 0);

	/* Step 7: Encrypted REQ_GKEY (0x14) -> RSP_GKEY (0x15) -> ACK_GKEY (0x16) */
	(void)send_enc_tlv12(sim->fd, sim->sk, 0x14U, "{\"mac\":\"F8:32:E4:AA:BB:02\"}");
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x15U);
	assert(zmesh_ecb256_open_padded(sim->sk, body, blen,
					(uint8_t *)sim->rsp_gkey_json,
					sizeof(sim->rsp_gkey_json) - 1U, &pt_len) == 0);
	sim->rsp_gkey_json[pt_len] = '\0';
	plen = tlv12_pack(pkt, 0x16U, NULL, 0U);
	assert(send_all_stream(sim->fd, pkt, plen) == 0);

	/* Step 8: Encrypted REQ_STALIST (0x1B) -> RSP_STALIST (0x1C) */
	(void)send_enc_tlv12(sim->fd, sim->sk, 0x1BU,
			     "{\"mac\":\"F8:32:E4:AA:BB:02\",\"sta_list\":["
			     "{\"sta\":\"CC:DD:EE:11:22:33\",\"band\":\"5G\","
			     "\"rssi\":-48,\"tx_rate\":2402,\"rx_rate\":1201,"
			     "\"ip\":\"192.168.1.88\",\"hostname\":\"iPhone16Pro\"}"
			     "]}");
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x1CU);
	assert(zmesh_ecb256_open_padded(sim->sk, body, blen,
					(uint8_t *)dec, sizeof(dec) - 1U, &pt_len) == 0);

	/* Step 9: Encrypted REQ_RPT (0x12) with synced cfg_ver -> RSP_RPT (0x13) */
	(void)send_enc_tlv12(sim->fd, sim->sk, 0x12U,
			     "{\"mac\":\"F8:32:E4:AA:BB:02\",\"cfg_ver\":2,\"rssi\":-58}");
	assert(recv_tlv12_stream(sim->fd, &t, body, sizeof(body), &blen) == 0);
	assert(t == 0x13U);
	assert(zmesh_ecb256_open_padded(sim->sk, body, blen,
					(uint8_t *)sim->rsp_rpt_json,
					sizeof(sim->rsp_rpt_json) - 1U, &pt_len) == 0);
	sim->rsp_rpt_json[pt_len] = '\0';

	sim->done = true;
	return NULL;
}

struct am_host_env {
	struct zmesh_node_ir   nodes[8];
	size_t                 node_count;
	unsigned               client_reports;
	struct zmesh_client_ir last_cli;
};

static struct zmesh_node_ir *am_find_node(void *ctx, const uint8_t al_mac[6])
{
	struct am_host_env *env = (struct am_host_env *)ctx;
	size_t i;
	for (i = 0U; i < env->node_count; ++i) {
		if (memcmp(env->nodes[i].al_mac, al_mac, 6U) == 0)
			return &env->nodes[i];
	}
	return NULL;
}

static struct zmesh_node_ir *am_find_or_add_node(void *ctx, const uint8_t al_mac[6],
						 const char *proto_id)
{
	struct am_host_env *env = (struct am_host_env *)ctx;
	struct zmesh_node_ir *nd = am_find_node(ctx, al_mac);
	if (nd) {
		if (proto_id && proto_id[0])
			snprintf(nd->proto_id, sizeof(nd->proto_id), "%s", proto_id);
		nd->online = true;
		return nd;
	}
	assert(env->node_count < 8U);
	nd = &env->nodes[env->node_count++];
	memset(nd, 0, sizeof(*nd));
	memcpy(nd->al_mac, al_mac, 6U);
	if (proto_id && proto_id[0])
		snprintf(nd->proto_id, sizeof(nd->proto_id), "%s", proto_id);
	nd->light_state = -1;
	nd->online = true;
	return nd;
}

static void am_report_client(void *ctx, const uint8_t node_al[6],
			     const struct zmesh_client_ir *cli)
{
	struct am_host_env *env = (struct am_host_env *)ctx;
	(void)node_al;
	env->client_reports++;
	env->last_cli = *cli;
}

static void build_valid_ibox(uint8_t pkt[512], const uint8_t mac[6],
			     const char *prod, uint8_t op_mode)
{
	memset(pkt, 0, 512U);
	pkt[0] = 0x0CU;
	pkt[1] = 0x16U; /* RES_GETINFO */
	pkt[2] = 0x1FU;
	snprintf((char *)(pkt + 0xA8U), 32U, "%s", prod);
	snprintf((char *)(pkt + 0xC8U), 32U, "ASUS_AiMesh");
	memcpy(pkt + 0xF9U, mac, 6U);
	pkt[0xFFU] = op_mode;
	pkt[0x110U] = 0x82U;
	pkt[0x111U] = 0x80U; /* 0x8082 LE16 */
	pkt[0x112U] = 0x08U;
	pkt[0x113U] = 0x00U;
}

int main(void)
{
	struct zmeshd_ir_ctx ir;
	struct am_host_env henv;
	struct zmesh_mod_host_api hapi;
	uint8_t lldp[512], ibox[512];
	size_t lldp_len = 0U;
	struct zmesh_rx_frame rx;
	struct zmesh_ir_event ev;
	const uint8_t re_mac[6] = { 0xF8, 0x32, 0xE4, 0xAA, 0xBB, 0x02 };
	const uint8_t mcast_mac[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x01 };
	const uint8_t ipv4[4] = { 192, 168, 1, 3 };
	const uint8_t asus_oui[3] = { 0xF8, 0x32, 0xE4 };
	int disc_sv[2], cm_udp_sv[2], tcp_sv[2];
	struct qmesh_node_sim sim;
	pthread_t tid;
	struct zmesh_node_ir *nd;
	struct zmesh_action_ir act;
	unsigned tick;

	/* Load BOTH owrt_ubus and aimesh to test coexistence priority (92 vs 75) */
	zmeshd_ir_init(&ir);
	zmeshd_ir_register_builtins(&ir);
	assert(zmeshd_ir_find_module(&ir, "owrt_ubus") != NULL);
	assert(zmeshd_ir_find_module(&ir, "aimesh") != NULL);

	/* 1. CP-Z4-01 (FG-ZIR-03): LLDP Coexistence Priority 92 (aimesh) > 75 (owrt_ubus) */
	assert(zmesh_lldp_build(lldp, sizeof(lldp), &lldp_len,
				re_mac, "eth0", 120U, "QWRT-Node",
				"QWRT 25.12.2 r26.12.20 @ QWRT", ipv4,
				asus_oui, 0x01U, (const uint8_t *)"RE", 2U) == ZMESH_OK);
	memset(&rx, 0, sizeof(rx));
	rx.ethertype = ZMESH_ETH_P_LLDP;
	memcpy(rx.src_mac, re_mac, 6U);
	rx.payload = lldp;
	rx.payload_len = lldp_len;
	assert(zmeshd_ir_translate_rx(&ir, &rx, &ev) == ZMESH_OK);
	assert(strcmp(ev.source_proto, "aimesh") == 0);
	assert(strcmp(ev.node.vendor, "QWRT (QMesh)") == 0);

	/* Without F8:32:E4 OUI, same QWRT router falls back cleanly to owrt_ubus */
	assert(zmesh_lldp_build(lldp, sizeof(lldp), &lldp_len,
				re_mac, "eth0", 120U, "QWRT-Legacy",
				"QWRT 25.12.2 r26.12.05 @ QWRT", ipv4,
				NULL, 0U, NULL, 0U) == ZMESH_OK);
	rx.payload_len = lldp_len;
	assert(zmeshd_ir_translate_rx(&ir, &rx, &ev) == ZMESH_OK);
	assert(strcmp(ev.source_proto, "owrt_ubus") == 0);
	printf("[PASS] Stage Z4 CP-Z4-01 (FG-ZIR-03): Dual-module LLDP priority 92 (aimesh) vs 75 (owrt_ubus)\n");

	/* 2. CP-Z4-02 (FG-ZIR-14): UDP 9999 512B IBOX_COMM_PKT positive + 5-invariant counter-proofs */
	memset(&henv, 0, sizeof(henv));
	memset(&hapi, 0, sizeof(hapi));
	hapi.local_al_mac[0] = 0x02U;
	hapi.local_al_mac[5] = 0x01U;
	snprintf(hapi.ssid, sizeof(hapi.ssid), "ZMesh-Pro");
	snprintf(hapi.passphrase, sizeof(hapi.passphrase), "MeshPass#2026");
	hapi.akm_mask = ZMESH_AKM_PSK2_SAE;
	hapi.now_ms = zmesh_mono_ms();
	hapi.host_ctx = &henv;
	hapi.find_or_add_node = am_find_or_add_node;
	hapi.find_node = am_find_node;
	hapi.report_client = am_report_client;

	build_valid_ibox(ibox, re_mac, "QWRT", 3U);
	/* Counter-proofs: short 511B, bad magic, multicast MAC, XSS ProductID, foreign CAP op_mode=4 */
	assert(zmesh_aimesh_parse_ibox_pkt(&hapi, ibox, 511U, "192.168.1.3") == -1);
	ibox[0x110U] = 0x00U;
	assert(zmesh_aimesh_parse_ibox_pkt(&hapi, ibox, 512U, "192.168.1.3") == -1);
	build_valid_ibox(ibox, mcast_mac, "QWRT", 3U);
	assert(zmesh_aimesh_parse_ibox_pkt(&hapi, ibox, 512U, "192.168.1.3") == -1);
	build_valid_ibox(ibox, re_mac, "<script>x</script>", 3U);
	assert(zmesh_aimesh_parse_ibox_pkt(&hapi, ibox, 512U, "192.168.1.3") == -1);
	build_valid_ibox(ibox, re_mac, "RT-AX88U", 4U);
	assert(zmesh_aimesh_parse_ibox_pkt(&hapi, ibox, 512U, "192.168.1.99") == 0);
	assert(henv.node_count == 0U);

	/* Attach real kernel DGRAM socketpairs for UDP 9999 & UDP 7788 */
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, disc_sv) == 0);
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, cm_udp_sv) == 0);
	zmesh_aimesh_attach_test_sockets(disc_sv[0], cm_udp_sv[0]);

	/* Send valid 512B IBOX discovery response over real DGRAM socketpair */
	build_valid_ibox(ibox, re_mac, "QWRT", 3U);
	assert(send(disc_sv[1], ibox, 512U, 0) == 512);
	hapi.now_ms = zmesh_mono_ms();
	zmeshd_ir_dispatch_tick(&ir, &hapi, henv.nodes, henv.node_count);

	/* Verify controller emitted 512B CMD_GETINFO probe AND discovered the RE node */
	{
		uint8_t probe[600];
		ssize_t pn = recv(disc_sv[1], probe, sizeof(probe), 0);
		assert(pn == 512);
		assert(probe[0] == 0x0CU && probe[1] == 0x15U && probe[2] == 0x1FU);
	}
	assert(henv.node_count == 1U);
	assert(strcmp(henv.nodes[0].proto_id, "aimesh") == 0);
	printf("[PASS] Stage Z4 CP-Z4-02 (FG-ZIR-14): UDP 9999 512B IBOX Discovery + 5-Invariant Guards\n");

	/* Isolate persisted AiMesh peer list in a temp directory */
	{
		char state_dir[128];
		(void)snprintf(state_dir, sizeof(state_dir), "/tmp/zmesh_am_test_%ld", (long)getpid());
		(void)setenv("ZMESH_STATE_DIR", state_dir, 1);
	}

	/* 3a. Verify unauthenticated JOIN is rejected when pairing_open == false */
	hapi.pairing_open = false;
	{
		int deny_sv[2];
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, deny_sv) == 0);
		assert(zmesh_aimesh_accept_test_tcp(deny_sv[0], "192.168.1.3") == 0);
		memset(&sim, 0, sizeof(sim));
		sim.fd = deny_sv[1];
		sim.expect_join_reject = true;
		assert(pthread_create(&tid, NULL, qmesh_node_thread, &sim) == 0);
		for (tick = 0U; tick < 60U && !sim.done; ++tick) {
			sleep_ms(5U);
			hapi.now_ms = zmesh_mono_ms();
			zmeshd_ir_dispatch_tick(&ir, &hapi, henv.nodes, henv.node_count);
		}
		assert(sim.done);
		(void)pthread_join(tid, NULL);
		(void)close(deny_sv[1]);
	}
	printf("[PASS] Stage Z4 Security Gate: Unpaired JOIN rejected when pairing_open=false\n");

	/* 3b. Open pairing window for legitimate AiMesh join */
	hapi.pairing_open = true;
	/* 3. Full TCP 7788 RSA-2048 + AES-256-ECB + SHA256 Handshake + Join + GKey + STAList + RPT */
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, tcp_sv) == 0);
	assert(zmesh_aimesh_accept_test_tcp(tcp_sv[0], "192.168.1.3") == 0);
	memset(&sim, 0, sizeof(sim));
	sim.fd = tcp_sv[1];
	assert(pthread_create(&tid, NULL, qmesh_node_thread, &sim) == 0);

	for (tick = 0U; tick < 60U && !sim.done; ++tick) {
		sleep_ms(5U);
		hapi.now_ms = zmesh_mono_ms();
		zmeshd_ir_dispatch_tick(&ir, &hapi, henv.nodes, henv.node_count);
	}
	assert(sim.done);
	(void)pthread_join(tid, NULL);
	(void)close(tcp_sv[1]);

	nd = am_find_node(&henv, re_mac);
	assert(nd != NULL && nd->encrypted_ready);
	assert(strcmp(nd->model, "QWRT-AX1800") == 0);
	assert(strcmp(nd->fw_ver, "R26.12.20") == 0);
	assert(nd->radio_count == 2U);
	assert(nd->link_rssi_dbm == -58);
	assert(strstr(sim.rsp_join_json, "\"ssid\":\"ZMesh-Pro\"") != NULL);
	assert(strstr(sim.rsp_join_json, "\"wpa_psk\":\"MeshPass#2026\"") != NULL);
	assert(strstr(sim.rsp_join_json, "\"auth_mode_x\":\"psk2sae\"") != NULL);
	assert(strstr(sim.rsp_gkey_json, "\"key\":\"") != NULL);
	assert(strstr(sim.rsp_rpt_json, "\"cfg_status\":\"0\"") != NULL);
	assert(henv.client_reports == 1U);
	assert(henv.last_cli.signal_dbm == -48);
	assert(henv.last_cli.tx_mbps == 2402U && henv.last_cli.rx_mbps == 1201U);
	assert(strcmp(henv.last_cli.hostname, "iPhone16Pro") == 0);
	printf("[PASS] Stage Z4 TCP 7788 RSA-2048/AES-256-ECB Handshake + RSP_JOIN/GKEY/STALIST/RPT\n");

	/* 3c. Verify reboot persistence: paired peer reconnects with pairing_open=false & encrypted_ready=false */
	hapi.pairing_open = false;
	nd->encrypted_ready = false;
	{
		int re_sv[2];
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, re_sv) == 0);
		assert(zmesh_aimesh_accept_test_tcp(re_sv[0], "192.168.1.3") == 0);
		memset(&sim, 0, sizeof(sim));
		sim.fd = re_sv[1];
		assert(pthread_create(&tid, NULL, qmesh_node_thread, &sim) == 0);
		for (tick = 0U; tick < 60U && !sim.done; ++tick) {
			sleep_ms(5U);
			hapi.now_ms = zmesh_mono_ms();
			zmeshd_ir_dispatch_tick(&ir, &hapi, henv.nodes, henv.node_count);
		}
		assert(sim.done);
		(void)pthread_join(tid, NULL);
		(void)close(re_sv[1]);
		assert(nd->encrypted_ready);
	}
	printf("[PASS] Stage Z4 Reboot Persistence: Authorized peer reconnects with pairing_open=false\n");

	/* 4. Active UDP 7788 REQ_NTF (0x0D): Wireless Sync, RAST Roam Steer, LED, Unbind Leave */
	{
		uint8_t dgram[2048];
		char ntf_json[1024];
		size_t pt_len = 0U;
		ssize_t dn;
		const uint8_t sta[6] = { 0xCC, 0xDD, 0xEE, 0x11, 0x22, 0x33 };
		const uint8_t tbss[6] = { 0xF8, 0x32, 0xE4, 0x00, 0x11, 0x55 };

		/* 4a. Wireless Sync */
		snprintf(hapi.ssid, sizeof(hapi.ssid), "ZMesh-Updated-6E");
		memset(&act, 0, sizeof(act));
		act.kind = ZMESH_ACT_WIRELESS_SYNC;
		assert(zmeshd_ir_exec_action(&ir, &hapi, nd, &act) == ZMESH_OK);
		dn = recv(cm_udp_sv[1], dgram, sizeof(dgram), 0);
		assert(dn > 12 && get_be32(dgram) == 0x0DU);
		assert(zmesh_crc32_raw0(0U, dgram + 12U, (size_t)dn - 12U) == get_be32(dgram + 8U));
		assert(zmesh_ecb256_open_padded(sim.sk, dgram + 12U, (size_t)dn - 12U,
						(uint8_t *)ntf_json, sizeof(ntf_json) - 1U, &pt_len) == 0);
		ntf_json[pt_len] = '\0';
		assert(strstr(ntf_json, "\"ssid\":\"ZMesh-Updated-6E\"") != NULL);

		/* 4b. RAST 802.11v Roam Steering */
		memset(&act, 0, sizeof(act));
		act.kind = ZMESH_ACT_STEER;
		memcpy(act.sta_mac, sta, 6U);
		memcpy(act.target_bssid, tbss, 6U);
		assert(zmeshd_ir_exec_action(&ir, &hapi, nd, &act) == ZMESH_OK);
		dn = recv(cm_udp_sv[1], dgram, sizeof(dgram), 0);
		assert(dn > 12 && get_be32(dgram) == 0x0DU);
		assert(zmesh_ecb256_open_padded(sim.sk, dgram + 12U, (size_t)dn - 12U,
						(uint8_t *)ntf_json, sizeof(ntf_json) - 1U, &pt_len) == 0);
		ntf_json[pt_len] = '\0';
		assert(strstr(ntf_json, "\"RAST\":{\"EID\":3,\"STA\":\"CC:DD:EE:11:22:33\","
					"\"TARGET_AP\":\"F8:32:E4:00:11:55\"") != NULL);

		/* 4c. LED Off */
		memset(&act, 0, sizeof(act));
		act.kind = ZMESH_ACT_LED_OFF;
		assert(zmeshd_ir_exec_action(&ir, &hapi, nd, &act) == ZMESH_OK);
		assert(nd->light_state == 0);
		dn = recv(cm_udp_sv[1], dgram, sizeof(dgram), 0);
		assert(dn > 12);

		/* 4d. Unbind -> Leave */
		memset(&act, 0, sizeof(act));
		act.kind = ZMESH_ACT_UNBIND;
		assert(zmeshd_ir_exec_action(&ir, &hapi, nd, &act) == ZMESH_OK);
		dn = recv(cm_udp_sv[1], dgram, sizeof(dgram), 0);
		assert(dn > 12 && get_be32(dgram) == 0x0DU);
		assert(zmesh_ecb256_open_padded(sim.sk, dgram + 12U, (size_t)dn - 12U,
						(uint8_t *)ntf_json, sizeof(ntf_json) - 1U, &pt_len) == 0);
		ntf_json[pt_len] = '\0';
		assert(strstr(ntf_json, "\"action_script\":\"leave\"") != NULL);
	}
	printf("[PASS] Stage Z4 UDP 7788 Encrypted REQ_NTF: Sync + RAST Steer + LED + Unbind Leave\n");

	/* 5. Counter-Proofs CP-Z4-03 (bad CRC32) & CP-Z4-04 (garbage RSA REQ_NC) */
	{
		int bad_sv[2];
		uint8_t bad_pkt[280], rx_probe[16];

		/* CP-Z4-03: TLV with wrong CRC (IEEE inverted CRC instead of raw0) -> drop & close */
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, bad_sv) == 0);
		assert(zmesh_aimesh_accept_test_tcp(bad_sv[0], "192.168.1.9") == 0);
		put_be32(bad_pkt + 0U, 0x01U);
		put_be32(bad_pkt + 4U, 4U);
		put_be32(bad_pkt + 8U, zmesh_crc32("ABCD", 4U)); /* Wrong CRC variant! */
		memcpy(bad_pkt + 12U, "ABCD", 4U);
		assert(send_all_stream(bad_sv[1], bad_pkt, 16U) == 0);
		hapi.now_ms = zmesh_mono_ms();
		zmeshd_ir_dispatch_tick(&ir, &hapi, henv.nodes, henv.node_count);
		assert(recv(bad_sv[1], rx_probe, sizeof(rx_probe), 0) == 0); /* Closed! */
		(void)close(bad_sv[1]);

		/* CP-Z4-04: REQ_NC (0x03) with valid crc32_raw0 over invalid RSA block -> drop & close */
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, bad_sv) == 0);
		assert(zmesh_aimesh_accept_test_tcp(bad_sv[0], "192.168.1.10") == 0);
		memset(bad_pkt + 12U, 0x41, 256U);
		bad_pkt[12U] = 0x01U; /* < N, but invalid PKCS#1 v1.5 plaintext after m^d mod N */
		(void)tlv12_pack(bad_pkt, 0x03U, bad_pkt + 12U, 256U);
		assert(send_all_stream(bad_sv[1], bad_pkt, 268U) == 0);
		hapi.now_ms = zmesh_mono_ms();
		zmeshd_ir_dispatch_tick(&ir, &hapi, henv.nodes, henv.node_count);
		assert(recv(bad_sv[1], rx_probe, sizeof(rx_probe), 0) == 0); /* Closed! */
		(void)close(bad_sv[1]);
	}
	printf("[PASS] Stage Z4 CP-Z4-03 & CP-Z4-04: Bad CRC32 & Malformed RSA PKCS#1 Immediately Closed\n");

	zmesh_aimesh_attach_test_sockets(-1, -1);
	(void)close(disc_sv[1]);
	(void)close(cm_udp_sv[1]);
	zmeshd_ir_destroy(&ir);
	printf("[PASS] All Stage Z4 (proto_aimesh) Digital-Twin & Counter-Proof Tests Passed!\n");
	return 0;
}
