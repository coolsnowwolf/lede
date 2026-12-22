/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zwrt_ft_sae.c — Sandbox-safe M5-R1 & M5-R2 ZWRT Backend FT-SAE & SubType 0x0B Test
 *
 * Verifies:
 *  1. ZMesh-Ext SubType 0x02 (INTENT_DELTA) + SubType 0x0B (FT_CONFIG) on backend_zwrt:
 *     sae-mixed writes ieee80211r='1', mobility_domain='5a4d', ft_over_ds='0',
 *     ft_psk_generate_local='0', and comma-separated (0 spaces) list r0kh / list r1kh.
 *  2. Standalone SubType 0x0B (enable=0) toggles ieee80211r='0', deletes r0kh/r1kh
 *     (FG-ZRM-32, FG-ZRM-45), and immediately disarms 2PC deadman file (FG-ZRM-46).
 *  3. Pure psk2 writes ft_psk_generate_local='1' and omits r0kh/r1kh.
 */
#include "zmesh_1905.h"
#include "zmesh_agent.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern void zmesh_zwrt_set_work_dir(const char *work_dir);
extern void zmesh_zwrt_set_options(bool dry_run, uint16_t deadman_sec_override, const char *bridge);
extern void zmesh_zwrt_set_root_prefix(const char *root_prefix);

static void mkdir_p(const char *path)
{
	char tmp[256];
	char *p;

	(void)snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + 1; *p; ++p) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static bool file_contains(const char *path, const char *needle)
{
	FILE *fp = fopen(path, "rb");
	char buf[8192];
	size_t n;

	if (!fp)
		return false;
	n = fread(buf, 1U, sizeof(buf) - 1U, fp);
	fclose(fp);
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

int main(void)
{
	const char *root = "/tmp/zmesh-zwrt-ft-sae-root";
	const char *wdir = "/tmp/zmesh-zwrt-ft-sae-work";
	const uint8_t ctrl_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	char etc_cfg[256], wpath[256], pend_path[256], kh[33], r0_line[80], r1_line[96];
	FILE *fp;
	struct zmesh_agent_ctx *ag;
	struct zmesh_intent_ir intent;
	struct zmesh_ext_2pc_msg tpc;
	struct zmesh_ext_ft_config_msg ftm;
	struct zmesh_cmdu_writer w;
	uint8_t cmdu[512], reply[256];
	size_t clen = 0U, rlen = 0U;

	(void)snprintf(etc_cfg, sizeof(etc_cfg), "%s/etc/config", root);
	mkdir_p(etc_cfg);
	mkdir_p(wdir);
	(void)snprintf(wpath, sizeof(wpath), "%s/wireless", etc_cfg);
	fp = fopen(wpath, "wb");
	assert(fp != NULL);
	fputs("config wifi-device 'radio0'\n"
	      "\toption type 'mac80211'\n"
	      "\toption band '2g'\n"
	      "\toption channel '6'\n"
	      "\toption htmode 'HE40'\n\n"
	      "config wifi-iface 'default_radio0'\n"
	      "\toption device 'radio0'\n"
	      "\toption network 'lan'\n"
	      "\toption mode 'ap'\n"
	      "\toption ssid 'Init2G'\n"
	      "\toption encryption 'psk2'\n"
	      "\toption key '12345678'\n\n"
	      "config wifi-device 'radio1'\n"
	      "\toption type 'mac80211'\n"
	      "\toption band '5g'\n"
	      "\toption channel '36'\n"
	      "\toption htmode 'HE160'\n\n"
	      "config wifi-iface 'default_radio1'\n"
	      "\toption device 'radio1'\n"
	      "\toption network 'lan'\n"
	      "\toption mode 'ap'\n"
	      "\toption ssid 'Init5G'\n"
	      "\toption encryption 'psk2'\n"
	      "\toption key '12345678'\n", fp);
	fclose(fp);

	zmesh_zwrt_set_root_prefix(root);
	zmesh_zwrt_set_work_dir(wdir);
	zmesh_zwrt_set_options(false, 2U, "br-lan");

	ag = (struct zmesh_agent_ctx *)calloc(1U, sizeof(*ag));
	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", wdir);
	zmesh_agent_register_builtins(ag);
	assert(zmesh_agent_select_backend(ag, "zwrt") == ZMESH_OK);

	/* 1. Send 0x02 INTENT_DELTA (sae-mixed, roam_11r=1) + 0x0B FT_CONFIG (mdid=0xa1b2) + 0x03 2PC */
	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 101U;
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-ZWRT-FT");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "ZwrtPass#2026");
	intent.akm_mask = ZMESH_AKM_PSK2_SAE;
	intent.roam_11k = true;
	intent.roam_11v = true;
	intent.roam_11r = true;
	intent.mdid     = 0xA1B2U;

	memset(&ftm, 0, sizeof(ftm));
	ftm.enable = true;
	ftm.mdid   = 0xA1B2U;

	memset(&tpc, 0, sizeof(tpc));
	tpc.tx_id        = 101U;
	tpc.phase        = ZMESH_2PC_PREPARE;
	tpc.deadline_sec = 2U;

	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC, 1U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_intent(&w, &intent, ZMESH_EXT_FLAG_ACK_REQ) == ZMESH_OK);
	assert(zmesh_ext_put_ft_config(&w, &ftm, 0U) == ZMESH_OK);
	assert(zmesh_ext_put_2pc(&w, &tpc, ZMESH_EXT_FLAG_ACK_REQ) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl_mac, cmdu, clen, reply, sizeof(reply), &rlen) == ZMESH_OK);

	tpc.phase = ZMESH_2PC_COMMIT;
	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC, 2U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_2pc(&w, &tpc, 0U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl_mac, cmdu, clen, reply, sizeof(reply), &rlen) == ZMESH_OK);

	assert(zmesh_derive_ft_kh_key("ZwrtPass#2026", 0xA1B2U, "ZMesh-ZWRT-FT", kh));
	(void)snprintf(r0_line, sizeof(r0_line), "list r0kh 'ff:ff:ff:ff:ff:ff,*,%s'", kh);
	(void)snprintf(r1_line, sizeof(r1_line), "list r1kh '00:00:00:00:00:00,00:00:00:00:00:00,%s'", kh);
	assert(file_contains(wpath, "option encryption 'sae-mixed'"));
	assert(file_contains(wpath, "option ieee80211r '1'"));
	assert(file_contains(wpath, "option mobility_domain 'a1b2'"));
	assert(file_contains(wpath, "option ft_over_ds '0'"));
	assert(file_contains(wpath, "option ft_psk_generate_local '0'"));
	assert(file_contains(wpath, r0_line));
	assert(file_contains(wpath, r1_line));

	/* 2. Standalone SubType 0x0B (enable=0): must clear ieee80211r='0', purge r0kh/r1kh & disarm 2PC! */
	ftm.enable = false;
	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC, 3U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_ft_config(&w, &ftm, 0U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl_mac, cmdu, clen, reply, sizeof(reply), &rlen) == ZMESH_OK);

	assert(file_contains(wpath, "option ieee80211r '0'"));
	assert(!file_contains(wpath, "list r0kh"));
	assert(!file_contains(wpath, "list r1kh"));
	(void)snprintf(pend_path, sizeof(pend_path), "%s/zwrt-tx-pending.%u",
		       wdir, (unsigned)ag->current_intent.tx_id);
	assert(access(pend_path, F_OK) != 0); /* FG-ZRM-46: 2PC deadman immediately disarmed! */

	/* 3. Pure psk2 + 11r=1 -> ft_psk_generate_local='1' and zero r0kh/r1kh */
	intent.tx_id = 105U;
	intent.akm_mask = ZMESH_AKM_PSK2;
	intent.roam_11r = true;
	assert(zmesh_agent_apply_intent(ag, &intent, NULL, 0U) == ZMESH_OK);
	assert(zmesh_agent_confirm_2pc(ag, 105U, NULL, 0U) == ZMESH_OK);
	assert(file_contains(wpath, "option encryption 'psk2+ccmp'"));
	assert(file_contains(wpath, "option ieee80211r '1'"));
	assert(file_contains(wpath, "option ft_psk_generate_local '1'"));
	assert(!file_contains(wpath, "list r0kh"));

	free(ag);
	printf("[PASS] M5-R2: backend_zwrt FT-SAE comma r0kh/r1kh + 0x0B 11r->0 cleanup + FG-ZRM-45/46\n");
	return 0;
}
