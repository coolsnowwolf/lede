// SPDX-License-Identifier: GPL-2.0-only
#include "sqm_ctl_internal.h"
#include <signal.h>

static bool parse_mask_str_strict(const char *s, uint8_t *out)
{
	char *end = NULL;
	unsigned long v;

	if (!s)
		return false;
	while (*s == ' ' || *s == '\t')
		s++;
	if (!*s)
		return false;
	errno = 0;
	v = strtoul(s, &end, 0);
	if (errno != 0 || !end || end == s)
		return false;
	while (*end == ' ' || *end == '\t')
		end++;
	if (*end != '\0' || v > 255UL)
		return false;
	*out = (uint8_t)v;
	return true;
}

static void read_proc_sqm_v6_ext(uint64_t *quic_sni_out,
				 uint64_t pcq_kbps_out[4])
{
	char rel[384], line[2048];
	FILE *fp;

	*quic_sni_out = 0ULL;
	memset(pcq_kbps_out, 0, sizeof(uint64_t) * 4U);
	fp = fopen(zc_rel_path("/proc/net/nf_sqm_learn", rel, sizeof(rel)), "r");
	if (!fp)
		return;
	for (int ln = 0; ln < 4 && fgets(line, sizeof(line), fp); ln++) {
		char *save = NULL;
		for (char *tok = strtok_r(line, " \t\r\n", &save);
		     tok;
		     tok = strtok_r(NULL, " \t\r\n", &save)) {
			char *eq = strchr(tok, '=');
			if (!eq)
				continue;
			*eq++ = '\0';
			if (!strcmp(tok, "dpi_quic_sni"))
				*quic_sni_out = strtoull(eq, NULL, 10);
			else if (!strcmp(tok, "pcq_up_cir_kbps"))
				pcq_kbps_out[0] = strtoull(eq, NULL, 10);
			else if (!strcmp(tok, "pcq_up_pir_kbps"))
				pcq_kbps_out[1] = strtoull(eq, NULL, 10);
			else if (!strcmp(tok, "pcq_down_cir_kbps"))
				pcq_kbps_out[2] = strtoull(eq, NULL, 10);
			else if (!strcmp(tok, "pcq_down_pir_kbps"))
				pcq_kbps_out[3] = strtoull(eq, NULL, 10);
		}
	}
	fclose(fp);
}

int cmd_status_json(void)
{
	const uint32_t wl_cap = 128U;
	const uint32_t fcap_cap = 512U;
	const uint32_t cli_cap = 128U;
	const uint32_t port_cap = 256U;
	struct zte_npu_qos_status *qst = calloc(1, sizeof(*qst));
	struct zte_npu_sqm_snap_req *snap = calloc(1, sizeof(*snap));
	struct zte_npu_clients_resp *cl_resp = calloc(1, sizeof(*cl_resp));
	struct zte_npu_sqm_wl_entry *wls = calloc(wl_cap, sizeof(*wls));
	struct zte_npu_sqm_app_hit *hits = calloc(ZTE_NPU_SQM_MAX_APPHIT_BATCH, sizeof(*hits));
	struct zte_npu_sqm_flow_cap_entry *fcaps = calloc(fcap_cap, sizeof(*fcaps));
	struct zte_npu_sqm_client_entry *cls = calloc(cli_cap, sizeof(*cls));
	struct zte_npu_sqm_port_entry *pts = calloc(port_cap, sizeof(*pts));

	if (!qst || !snap || !cl_resp || !wls || !hits || !fcaps || !cls || !pts) {
		free(qst); free(snap); free(cl_resp); free(wls);
		free(hits); free(fcaps); free(cls); free(pts);
		return 1;
	}

	int fd = zc_npu_ctl_open(false);
	bool avail = false;
	if (fd >= 0) {
		qst->version = ZTE_NPU_CTL_VERSION;
		if (zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qst) == 0)
			avail = true;

		snap->version = ZTE_NPU_CTL_VERSION;
		snap->max_whitelist = wl_cap;
		snap->whitelist_ptr = (uint64_t)(uintptr_t)wls;
		snap->max_app_hits = ZTE_NPU_SQM_MAX_APPHIT_BATCH;
		snap->app_hits_ptr = (uint64_t)(uintptr_t)hits;
		snap->max_flow_caps = fcap_cap;
		snap->flow_caps_ptr = (uint64_t)(uintptr_t)fcaps;
		snap->max_clients = cli_cap;
		snap->clients_ptr = (uint64_t)(uintptr_t)cls;
		snap->max_ports = port_cap;
		snap->ports_ptr = (uint64_t)(uintptr_t)pts;
		(void)zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SQM_SNAP, snap);

		cl_resp->version = ZTE_NPU_CTL_VERSION;
		(void)zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_GET_CLIENTS, cl_resp);
		zc_npu_ctl_close(fd);
	}

	struct zc_oaf_catalog app_cat;
	(void)zc_oaf_catalog_load_tmpfs(&app_cat);

	struct zc_uci_doc uci_doc;
	uint32_t weights[8], uci_weights[8];
	bool strict_q0 = false, ecn_ce_mark = true, pon_secsch_en = false;
	uint8_t strict_mask = 0U, hw_secsch_en = 0U;
	uint16_t hw_secsch_sp = 0U;
	uint32_t ecn_cir_pct = 85U;
	char dl_pipe_mode[16] = "plcr";
	uint64_t quic_sni_cnt = 0ULL, pcq_kbps[4] = { 0 };
	bool queue_split = (qst->flags & ZTE_NPU_QOS_F_QUEUE_SPLIT) != 0U;
	bool en_oaf_db = true, en_custom_oaf = true;
	bool profile_balanced = false;
	uint32_t uci_ds_bt_pct = 65U, uci_ds_bulk_pct = 85U;
	struct zc_oaf_db_info dbi;
	(void)zc_oaf_inspect_db(ZTE_OAF_DB_DEFAULT_PATH, &dbi);
	read_proc_sqm_v6_ext(&quic_sni_cnt, pcq_kbps);
	memcpy(weights, g_default_weights, sizeof(weights));
	bool have_uci = (zc_uci_load(SQM_UCI_PATH, &uci_doc) == 0);
	if (have_uci) {
		const struct zc_uci_sec *wan_sec = zc_uci_find_named(&uci_doc, "wan", "wan");
		if (wan_sec) {
			const char *dp = zc_uci_get(wan_sec, "dl_pipe_mode", "plcr");
			const char *sm = zc_uci_get(wan_sec, "strict_mask", NULL);
			uint8_t sm_val = 0U;
			(void)parse_weights_str(zc_uci_get(wan_sec, "wan_weights", NULL), weights);
			bool legacy_strict_q0 = zc_uci_get_bool(wan_sec, "strict_q0", false);
			strict_mask = (parse_mask_str_strict(sm, &sm_val) && sm_val != 0U) ?
				      sm_val : (legacy_strict_q0 ? 1U : 0U);
			strict_q0 = (strict_mask & 1U) != 0U;
			ecn_ce_mark = zc_uci_get_bool(wan_sec, "ecn_ce_mark", true);
			ecn_cir_pct = zc_uci_get_u32(wan_sec, "ecn_cir_pct", 85U);
			if (ecn_cir_pct < 50U)
				ecn_cir_pct = 50U;
			if (ecn_cir_pct > 100U)
				ecn_cir_pct = 100U;
			pon_secsch_en = zc_uci_get_bool(wan_sec, "pon_secsch_enable", false);
			if (dp && !strcmp(dp, "ssch"))
				snprintf(dl_pipe_mode, sizeof(dl_pipe_mode), "ssch");
			sqm_resolve_oaf_mode(wan_sec, &en_oaf_db, &en_custom_oaf);
			profile_balanced = sqm_uci_profile_is_balanced(wan_sec);
			uci_ds_bt_pct = zc_uci_get_u32(wan_sec, "ds_bt_percent", 65U);
			uci_ds_bulk_pct = zc_uci_get_u32(wan_sec, "ds_bulk_percent", 85U);
			if (uci_ds_bt_pct < 10U)
				uci_ds_bt_pct = 10U;
			if (uci_ds_bt_pct > 95U)
				uci_ds_bt_pct = 95U;
			if (uci_ds_bulk_pct < 20U)
				uci_ds_bulk_pct = 20U;
			if (uci_ds_bulk_pct > 98U)
				uci_ds_bulk_pct = 98U;
		}
	}
	sqm_ensure_oaf_icons_ready(en_oaf_db, &dbi);
	memcpy(uci_weights, weights, sizeof(uci_weights));

	char wan_phys[16] = "";
	if (snap->wan_dev[0] && strcmp(snap->wan_dev, "auto") != 0 &&
	    strncmp(snap->wan_dev, "pppoe-", 6) != 0) {
		snprintf(wan_phys, sizeof(wan_phys), "%.15s", snap->wan_dev);
		char *dot = strchr(wan_phys, '.');
		if (dot)
			*dot = '\0';
	}
	if (!wan_phys[0]) {
		struct zte_npu_wan_ports_req wreq;
		zc_collect_wan_phys_ports(&wreq);
		if (wreq.count > 0 && zc_valid_ifname(wreq.ifnames[0]))
			snprintf(wan_phys, sizeof(wan_phys), "%.15s", wreq.ifnames[0]);
	}
	if (!wan_phys[0]) {
		for (uint32_t i = 0; i < qst->shaper_count && i < ZTE_NPU_QOS_MAX_SHAPERS; i++) {
			if (qst->shapers[i].queue >= 8U &&
			    strncmp(qst->shapers[i].ifname, "lan", 3) != 0 &&
			    strcmp(qst->shapers[i].ifname, "detached") != 0 &&
			    qst->shapers[i].ifname[0]) {
				snprintf(wan_phys, sizeof(wan_phys), "%.15s", qst->shapers[i].ifname);
				break;
			}
		}
	}

	if (!queue_split) {
		for (int q = 0; q < 8; q++)
			weights[q] = 4096U;
		strict_q0 = false;
		strict_mask = 0U;
	} else if (qst->sched_count > 0) {
		const struct zte_npu_qos_sched_entry *sc = &qst->scheds[0];
		for (uint32_t i = 0; i < qst->sched_count && i < ZTE_NPU_QOS_MAX_SCHEDS; i++) {
			if ((wan_phys[0] && strcmp(qst->scheds[i].ifname, wan_phys) == 0) ||
			    (snap->wan_dev[0] && strncmp(qst->scheds[i].ifname, snap->wan_dev, 3) == 0)) {
				sc = &qst->scheds[i];
				break;
			}
		}
		for (int q = 0; q < 8; q++) {
			if (sc->weights[q] > 0)
				weights[q] = sc->weights[q];
		}
		strict_mask = sc->strict_mask ? sc->strict_mask :
			      ((sc->strict_queue == 0U) ? 1U : 0U);
		strict_q0 = (strict_mask & 1U) != 0U;
		hw_secsch_en = sc->secsch_en;
		hw_secsch_sp = sc->secsch_sp_mask;
	}

	uint32_t custom_lines = count_custom_oaf_lines(ZTE_CUSTOM_OAF_DEFAULT_PATH);

	bool ar_run = false, ar_seddr = false;
	bool ar_args_present = false;
	int ar_pid = 0;
	char ar_state[32] = "idle";
	uint32_t ar_load = 0, ar_ul_load = 0, ar_dl_load = 0;
	uint32_t ar_ach = 0, ar_ul = 0, ar_dl = 0, ar_uq = 0, ar_dq = 0;
	double ar_rtt = 0.0, ar_base = 0.0, ar_delta = 0.0;
	{
		char rel[384], aline[384];
		char rel_args[384];

		ar_args_present = (access(zc_rel_path(AUTORATE_ARGS_PATH, rel_args,
						      sizeof(rel_args)), F_OK) == 0);
		FILE *af = fopen(zc_rel_path(AUTORATE_STATE_PATH, rel, sizeof(rel)), "r");
		if (af) {
			if (fgets(aline, sizeof(aline), af)) {
				char *save = NULL;
				for (char *tok = strtok_r(aline, " \t\r\n", &save); tok;
				     tok = strtok_r(NULL, " \t\r\n", &save)) {
					char *eq = strchr(tok, '=');
					if (!eq)
						continue;
					*eq++ = '\0';
					if (!strcmp(tok, "running"))
						ar_run = (atoi(eq) != 0);
					else if (!strcmp(tok, "state"))
						snprintf(ar_state, sizeof(ar_state), "%s", eq);
					else if (!strcmp(tok, "load_pct"))
						ar_load = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "ul_load_pct"))
						ar_ul_load = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "dl_load_pct"))
						ar_dl_load = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "ach_kbps"))
						ar_ach = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "ul_kbps"))
						ar_ul = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "dl_kbps"))
						ar_dl = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "rtt_ms"))
						ar_rtt = parse_finite_double(eq, 0.0, true);
					else if (!strcmp(tok, "base_ms"))
						ar_base = parse_finite_double(eq, 0.0, true);
					else if (!strcmp(tok, "delta_ms"))
						ar_delta = parse_finite_double(eq, 0.0, false);
					else if (!strcmp(tok, "ul_qlen"))
						ar_uq = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "dl_qlen"))
						ar_dq = (uint32_t)strtoul(eq, NULL, 10);
					else if (!strcmp(tok, "seddr"))
						ar_seddr = (atoi(eq) != 0);
					else if (!strcmp(tok, "pid"))
						ar_pid = atoi(eq);
				}
			}
			fclose(af);
		}

		/*
		 * A killed/crashed supervisor can leave a stale state file with
		 * running=1 behind.  Only report a live autorate instance: args must
		 * still exist and, when the state carries a PID, that process must
		 * still be alive.  Otherwise clear all derived counters so status/UI
		 * never shows stale rates or an "Autorate running" pill.
		 */
		if (!ar_args_present ||
		    (ar_pid > 0 && kill((pid_t)ar_pid, 0) != 0 && errno == ESRCH)) {
			ar_run = false;
			snprintf(ar_state, sizeof(ar_state), "idle");
			ar_load = ar_ul_load = ar_dl_load = 0U;
			ar_ach = ar_ul = ar_dl = ar_uq = ar_dq = 0U;
			ar_rtt = ar_base = ar_delta = 0.0;
			ar_seddr = false;
		}
	}

	uint32_t cap_max = snap->cap_buckets_max ? snap->cap_buckets_max :
			   (qst->plcr_buckets ? qst->plcr_buckets : 2028U);

	struct zc_buf jb;
	zc_buf_init(&jb, 8192);
	zc_buf_printf(&jb, "{\"available\":%s,\"experimental_sqm\":\"%s\",\"config\":{",
		      avail ? "true" : "false",
		      (qst->flags & ZTE_NPU_QOS_F_SQM_ENABLED) ? "Y" : "N");
	zc_buf_printf(&jb,
		      "\"enabled\":%u,\"sensitivity\":%u,\"obs_pkts\":%u,"
		      "\"fanout_thresh\":%u,\"ds_bt_mode\":%u,\"ds_bt_active\":%u,"
		      "\"hi_prio_level\":%u,\"custom_rules\":%u,"
		      "\"ds_bt_rate_kbps\":%llu,\"ds_bulk_rate_kbps\":%llu,"
		      "\"elephant_mb\":%llu,\"port_ttl\":%u,\"p2p_ttl\":%u,"
		      "\"trust_dscp\":%u,\"wash_dscp_up\":%u,\"wash_dscp_down\":%u,"
		      "\"udp_game_max_pps\":%u,\"ack_demote_ratio\":%u,"
		      "\"domain_rules\":%u,\"sig_rules\":%u,\"custom_oaf_lines\":%u,"
		      "\"wan_dev\":",
		      (unsigned int)snap->enabled,
		      (unsigned int)snap->sensitivity,
		      (unsigned int)snap->obs_pkts,
		      (unsigned int)snap->fanout_thresh,
		      (unsigned int)snap->ds_bt_mode,
		      (unsigned int)snap->ds_bt_active,
		      (unsigned int)snap->hi_prio_level,
		      (unsigned int)snap->custom_rules,
		      (unsigned long long)snap->ds_bt_rate_kbps,
		      (unsigned long long)snap->ds_bulk_rate_kbps,
		      (unsigned long long)snap->elephant_mb,
		      (unsigned int)snap->port_ttl,
		      (unsigned int)snap->p2p_ttl,
		      (unsigned int)snap->trust_dscp,
		      (unsigned int)snap->wash_dscp_up,
		      (unsigned int)snap->wash_dscp_down,
		      (unsigned int)snap->udp_game_max_pps,
		      (unsigned int)snap->ack_demote_ratio,
		      (unsigned int)snap->domain_rules,
		      (unsigned int)snap->sig_rules,
		      (unsigned int)custom_lines);
	zc_buf_json_str(&jb, snap->wan_dev[0] ? snap->wan_dev : "auto");
	zc_buf_puts(&jb, ",\"wan_phys\":");
	zc_buf_json_str(&jb, wan_phys);
	zc_buf_printf(&jb, ",\"wan_is_usb\":%s",
		      zc_is_usb_wan_ifname(wan_phys) ? "true" : "false");
	zc_buf_printf(&jb,
		      ",\"active_probes\":%d,\"probes_max\":%u,"
		      "\"whitelist_count\":%u,\"learned_ports\":%u,"
		      "\"active_p2p_clients\":%u,\"policy_gen\":%u,"
		      "\"flow_caps\":%u,\"cap_buckets\":%u,\"cap_buckets_max\":%u,"
		      "\"seddr_mb\":%u,\"port_hw_hits\":%llu,\"strict_q0\":%s,"
		      "\"queue_split\":%s,\"profile\":\"%s\","
		      "\"ds_bt_percent\":%u,\"ds_bulk_percent\":%u,"
		      "\"oaf_db_present\":%s,\"oaf_db_valid\":%s,"
		      "\"oaf_db_ver\":%u,\"oaf_db_size\":%llu,\"oaf_db_crc\":%u,"
		      "\"oaf_db_icons\":%s,\"oaf_db_icon_bytes\":%u,"
		      "\"oaf_db_apps\":%u,\"oaf_db_domains\":%u,\"oaf_db_sigs\":%u,"
		      "\"oaf_db_enabled\":%s,\"custom_oaf_enabled\":%s,"
		      "\"strict_mask\":%u,\"dl_pipe_mode\":\"%s\","
		      "\"ecn_ce_mark\":%s,\"ecn_cir_pct\":%u,"
		      "\"pon_secsch_enable\":%s,\"hw_secsch_active\":%s,"
		      "\"hw_secsch_sp_mask\":%u,"
		      "\"pcq_up_cir_kbps\":%llu,\"pcq_up_pir_kbps\":%llu,"
		      "\"pcq_down_cir_kbps\":%llu,\"pcq_down_pir_kbps\":%llu,"
		      "\"uci_weights\":[%u,%u,%u,%u,%u,%u,%u,%u]},",
		      (int)snap->active_probes,
		      (unsigned int)(snap->probes_max ? snap->probes_max : 512U),
		      (unsigned int)snap->whitelist_count,
		      (unsigned int)snap->learned_ports,
		      (unsigned int)snap->active_p2p_clients,
		      (unsigned int)snap->policy_gen,
		      (unsigned int)snap->flow_caps,
		      (unsigned int)snap->cap_buckets,
		      (unsigned int)cap_max,
		      (unsigned int)(snap->seddr_mb ? snap->seddr_mb : qst->seddr_mb),
		      (unsigned long long)snap->port_hw_hits,
		      strict_q0 ? "true" : "false",
		      queue_split ? "true" : "false",
		      profile_balanced ? "balanced" : "smart",
		      (unsigned int)uci_ds_bt_pct,
		      (unsigned int)uci_ds_bulk_pct,
		      dbi.present ? "true" : "false",
		      dbi.valid ? "true" : "false",
		      (unsigned int)dbi.ver,
		      (unsigned long long)dbi.size,
		      (unsigned int)dbi.crc,
		      dbi.has_icons ? "true" : "false",
		      (unsigned int)dbi.icon_bytes,
		      (unsigned int)dbi.app_count,
		      (unsigned int)dbi.domains,
		      (unsigned int)dbi.sigs,
		      en_oaf_db ? "true" : "false",
		      en_custom_oaf ? "true" : "false",
		      (unsigned int)strict_mask,
		      dl_pipe_mode,
		      ecn_ce_mark ? "true" : "false",
		      (unsigned int)ecn_cir_pct,
		      pon_secsch_en ? "true" : "false",
		      hw_secsch_en ? "true" : "false",
		      (unsigned int)hw_secsch_sp,
		      (unsigned long long)pcq_kbps[0],
		      (unsigned long long)pcq_kbps[1],
		      (unsigned long long)pcq_kbps[2],
		      (unsigned long long)pcq_kbps[3],
		      (unsigned int)uci_weights[0], (unsigned int)uci_weights[1],
		      (unsigned int)uci_weights[2], (unsigned int)uci_weights[3],
		      (unsigned int)uci_weights[4], (unsigned int)uci_weights[5],
		      (unsigned int)uci_weights[6], (unsigned int)uci_weights[7]);

	zc_buf_puts(&jb, "\"counters\":{");
	for (int i = 0; i < 16; i++) {
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_printf(&jb, "\"%s\":%llu",
			      g_counter_keys[i],
			      (unsigned long long)snap->counters[i]);
	}
	zc_buf_printf(&jb, ",\"dpi_quic_sni\":%llu", (unsigned long long)quic_sni_cnt);
	zc_buf_puts(&jb, "},\"autorate\":{\"running\":");
	zc_buf_puts(&jb, ar_run ? "true" : "false");
	zc_buf_puts(&jb, ",\"state\":");
	zc_buf_json_str(&jb, ar_state);
	zc_buf_printf(&jb,
		      ",\"load_pct\":%u,\"ul_load_pct\":%u,\"dl_load_pct\":%u,"
		      "\"ach_kbps\":%u,\"ul_kbps\":%u,\"dl_kbps\":%u,"
		      "\"rtt_ms\":%.1f,\"base_ms\":%.1f,\"delta_ms\":%.1f,"
		      "\"ul_qlen\":%u,\"dl_qlen\":%u,\"seddr\":%s},",
		      ar_load, ar_ul_load, ar_dl_load,
		      ar_ach, ar_ul, ar_dl,
		      ar_rtt, ar_base, ar_delta,
		      ar_uq, ar_dq, ar_seddr ? "true" : "false");

	zc_buf_puts(&jb, "\"queues\":[");
	for (int q = 0; q < 8; q++) {
		if (q > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_printf(&jb,
			      "{\"id\":%d,\"weight\":%u,\"flows\":%d,"
			      "\"pkts\":%llu,\"bytes\":%llu}",
			      q, (unsigned int)weights[q],
			      (int)snap->queues[q].flows,
			      (unsigned long long)snap->queues[q].pkts,
			      (unsigned long long)snap->queues[q].bytes);
	}
	zc_buf_puts(&jb, "],\"shapers\":[");
	for (uint32_t i = 0; i < qst->shaper_count && i < ZTE_NPU_QOS_MAX_SHAPERS; i++) {
		const struct zte_npu_qos_shaper_entry *sh = &qst->shapers[i];
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"iface\":");
		zc_buf_json_str(&jb, sh->ifname);
		if (sh->queue == ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE)
			zc_buf_puts(&jb, ",\"queue\":\"wan_dl_pipe\"");
		else if (sh->queue >= 8U)
			zc_buf_puts(&jb, ",\"queue\":\"port\"");
		else
			zc_buf_printf(&jb, ",\"queue\":%u", (unsigned int)sh->queue);
		zc_buf_printf(&jb, ",\"rate_kbps\":%u,\"cap_raw\":%u}",
			      (unsigned int)sh->rate_kbps,
			      (unsigned int)sh->cap_raw);
	}
	zc_buf_puts(&jb, "],\"clients\":[");
	for (uint32_t i = 0; i < snap->out_clients && i < cli_cap; i++) {
		char ip_s[64];
		format_family_addr(cls[i].family, cls[i].addr, ip_s, sizeof(ip_s));
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"ip\":");
		zc_buf_json_str(&jb, ip_s);
		zc_buf_printf(&jb, ",\"active\":%s,\"reason\":",
			      cls[i].active ? "true" : "false");
		zc_buf_json_str(&jb, learn_reason_str(cls[i].reason));
		zc_buf_printf(&jb, ",\"fanout\":%u,\"bt_hits\":%u,\"ttl_s\":%u}",
			      (unsigned int)cls[i].fanout,
			      (unsigned int)cls[i].bt_hits,
			      (unsigned int)cls[i].ttl_s);
	}
	zc_buf_puts(&jb, "],\"ports\":[");
	for (uint32_t i = 0; i < snap->out_ports && i < port_cap; i++) {
		char ip_s[64];
		format_family_addr(pts[i].family, pts[i].addr, ip_s, sizeof(ip_s));
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"ip\":");
		zc_buf_json_str(&jb, ip_s);
		zc_buf_printf(&jb, ",\"port\":%u,\"source\":", (unsigned int)pts[i].port);
		zc_buf_json_str(&jb, learn_reason_str(pts[i].source));
		zc_buf_printf(&jb, ",\"hits\":%u,\"ttl_s\":%u}",
			      (unsigned int)pts[i].hits,
			      (unsigned int)pts[i].ttl_s);
	}
	zc_buf_puts(&jb, "],\"whitelist\":[");
	for (uint32_t i = 0; i < snap->out_whitelist && i < wl_cap; i++) {
		char ip_s[64], cidr_s[80];
		format_family_addr(wls[i].family, wls[i].addr, ip_s, sizeof(ip_s));
		snprintf(cidr_s, sizeof(cidr_s), "%s/%u", ip_s, (unsigned int)wls[i].prefixlen);
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_json_str(&jb, cidr_s);
	}
	zc_buf_puts(&jb, "],\"flow_caps\":");
	{
		uint32_t out_fcaps = snap->out_flow_caps <= fcap_cap ?
				     snap->out_flow_caps : fcap_cap;
		append_flow_caps_json(&jb, &app_cat, fcaps, out_fcaps);
		zc_buf_puts(&jb, ",\"app_limits\":");
		append_app_limits_json(&jb, &app_cat, have_uci ? &uci_doc : NULL, fcaps, out_fcaps);
	}
	zc_buf_puts(&jb, ",\"host_limits\":");
	append_host_limits_json(&jb, cl_resp);
	zc_buf_puts(&jb, ",\"app_hits\":[");
	for (uint32_t i = 0; i < snap->out_app_hits && i < ZTE_NPU_SQM_MAX_APPHIT_BATCH; i++) {
		uint8_t q_val = hits[i].queue & 0x07U;
		uint8_t cat_id = 0;
		bool cat_cust = false;
		char app_n[64], full_n[96];

		zc_oaf_resolve_label(&app_cat, hits[i].app_id, 0, hits[i].name,
				     &cat_id, &cat_cust,
				     app_n, sizeof(app_n),
				     full_n, sizeof(full_n));
		if (i > 0)
			zc_buf_puts(&jb, ",");
		const char *kstr = (hits[i].kind == 2U) ? "hw_dpi" :
				   (hits[i].kind == 1U) ? "sig" : "sni";
		zc_buf_printf(&jb, "{\"kind\":\"%s\",\"app_id\":%u,\"cat_id\":%u,\"custom\":%s,\"name\":",
			      kstr, (unsigned int)hits[i].app_id,
			      (unsigned int)cat_id,
			      (cat_cust || (hits[i].queue & 0x80U) != 0U) ? "true" : "false");
		zc_buf_json_str(&jb, full_n);
		zc_buf_printf(&jb, ",\"queue\":%u,\"hits\":%u}",
			      (unsigned int)q_val,
			      (unsigned int)hits[i].hits);
	}
	zc_buf_puts(&jb, "],\"rule_hits\":[]}\n");

	if (!jb.oom && jb.data)
		fputs(jb.data, stdout);

	if (have_uci)
		zc_uci_free(&uci_doc);
	zc_oaf_catalog_free(&app_cat);
	zc_buf_free(&jb);
	free(qst); free(snap); free(cl_resp); free(wls);
	free(hits); free(fcaps); free(cls); free(pts);
	return 0;
}

/* --- Per-MAC Client Behavior, Low-Wear Daily History & Time-Policy Snapshot (0x09) --- */
struct hist_host_ctx {
	const struct dhcp_static_host *dhosts;
	size_t ndhost;
	const struct lease_entry *leases;
	size_t nlease;
	const struct zc_uci_doc *doc;
};

static void hist_lookup_hostname(const uint8_t mac[6], char *out,
				 size_t out_sz, void *vctx)
{
	const struct hist_host_ctx *ctx = (const struct hist_host_ctx *)vctx;

	if (!out || out_sz == 0)
		return;
	out[0] = '\0';
	if (!ctx)
		return;

	resolve_client_hostname(mac, NULL, ctx->dhosts, ctx->ndhost,
				ctx->leases, ctx->nlease, ctx->doc, NULL,
				out, out_sz);
}

static const char *mac_pol_state_str(uint8_t s)
{
	switch (s) {
	case 1: return "block";
	case 2: return "low";
	case 3: return "vip";
	case 4: return "queue";
	default: return "none";
	}
}

static const char *audit_event_str(uint8_t ev)
{
	switch (ev) {
	case 1: return "app_block";
	case 2: return "app_limit";
	case 3: return "quota_hit";
	case 4: return "doh_guard";
	case 5: return "pcdn_alert";
	default: return "policy_hit";
	}
}

int cmd_hist_flush(bool force, bool emit_json, bool if_active)
{
	struct zte_npu_sqm_mac_snap_req mreq;
	struct zte_npu_sqm_mac_rec *macs = calloc(SQM_HIST_MAX_MACS, sizeof(*macs));
	struct lease_entry *leases = calloc(128, sizeof(*leases));
	struct dhcp_static_host *dhosts = calloc(256, sizeof(*dhosts));
	if (!macs || !leases || !dhosts) {
		free(macs);
		free(leases);
		free(dhosts);
		return 1;
	}

	struct zc_uci_doc doc;
	bool have_uci = (zc_uci_load(SQM_UCI_PATH, &doc) == 0);
	size_t nlease = load_dhcp_leases(leases, 128);
	size_t ndhost = load_dhcp_static_hosts(dhosts, 256);
	struct hist_host_ctx hctx = {
		.dhosts = dhosts,
		.ndhost = ndhost,
		.leases = leases,
		.nlease = nlease,
		.doc = have_uci ? &doc : NULL,
	};

	bool wrote = false;
	int rc = -EIO;
	int ltok = sqm_hist_lock_acquire();
	if (ltok < 0) {
		rc = ltok;
	} else {
		char rel_hf[384];
		if (if_active &&
		    access(zc_rel_path(SQM_HIST_FLAG_PATH, rel_hf, sizeof(rel_hf)), F_OK) != 0) {
			rc = 0;
		} else {
			memset(&mreq, 0, sizeof(mreq));
			mreq.version = ZTE_NPU_CTL_VERSION;
			mreq.max_macs = SQM_HIST_MAX_MACS;
			mreq.macs_ptr = (uint64_t)(uintptr_t)macs;

			uint32_t live_cnt = 0U;
			if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SQM_MAC_SNAP, &mreq, false) == 0) {
				live_cnt = mreq.out_macs <= SQM_HIST_MAX_MACS ?
					   mreq.out_macs : SQM_HIST_MAX_MACS;
			}
			rc = sqm_hist_flush_live(macs, live_cnt, have_uci ? &doc : NULL,
						 hist_lookup_hostname, &hctx, force, &wrote);
		}
		sqm_hist_lock_release(ltok);
	}
	if (emit_json)
		printf("{\"ok\":%s,\"flushed\":%s}\n",
		       rc == 0 ? "true" : "false",
		       wrote ? "true" : "false");

	if (have_uci)
		zc_uci_free(&doc);
	free(dhosts);
	free(leases);
	free(macs);
	return rc == 0 ? 0 : 1;
}

int cmd_hist_clear(int argc, char **argv)
{
	uint32_t start_ymd = 0U, end_ymd = 0U;

	if (argc < 3) {
		fprintf(stderr, "Usage: sqm-npu-ctl hist-clear <all|before YYYY-MM-DD|YYYY-MM-DD [YYYY-MM-DD]>\n");
		return 2;
	}
	if (!strcmp(argv[2], "all")) {
		start_ymd = 20000101U;
		end_ymd = 20991231U;
	} else if (!strcmp(argv[2], "before") && argc >= 4) {
		uint32_t cutoff_ymd = 0U;
		if (!sqm_hist_parse_ymd(argv[3], &cutoff_ymd)) {
			fprintf(stderr, "sqm-npu-ctl: invalid date '%s' (expected YYYY-MM-DD)\n", argv[3]);
			return 2;
		}
		end_ymd = sqm_hist_prev_ymd(cutoff_ymd);
		if (end_ymd < 20000101U) {
			printf("{\"deleted_files\":0,\"freed_bytes\":0,\"cleared_live\":false}\n");
			return 0;
		}
		start_ymd = 20000101U;
	} else {
		if (!sqm_hist_parse_ymd(argv[2], &start_ymd)) {
			fprintf(stderr, "sqm-npu-ctl: invalid start date '%s' (expected YYYY-MM-DD)\n", argv[2]);
			return 2;
		}
		if (argc >= 4) {
			if (!sqm_hist_parse_ymd(argv[3], &end_ymd)) {
				fprintf(stderr, "sqm-npu-ctl: invalid end date '%s' (expected YYYY-MM-DD)\n", argv[3]);
				return 2;
			}
		} else {
			end_ymd = start_ymd;
		}
	}

	uint32_t del_cnt = 0U;
	uint64_t freed = 0ULL;
	bool incl_today = false;
	int ltok = sqm_hist_lock_acquire();
	if (ltok < 0)
		return 1;
	(void)sqm_hist_clear_range(start_ymd, end_ymd, &del_cnt, &freed, &incl_today);
	if (incl_today)
		(void)zc_npu_sqm_cmd("mac-stats clear all\n", 20U);
	sqm_hist_lock_release(ltok);

	printf("{\"deleted_files\":%u,\"freed_bytes\":%llu,\"cleared_live\":%s}\n",
	       (unsigned int)del_cnt,
	       (unsigned long long)freed,
	       incl_today ? "true" : "false");
	return 0;
}

int cmd_mac_clear(int argc, char **argv)
{
	const char *target = (argc >= 3) ? argv[2] : "all";
	uint8_t mac[6];
	bool is_all = (strcmp(target, "all") == 0);
	char mac_norm[20];

	if (!is_all) {
		if (!zc_valid_token_no_ctrl(target, 24U) || !parse_mac_str(target, mac)) {
			fprintf(stderr, "sqm-npu-ctl: invalid mac-clear target '%s'\n", target);
			return 1;
		}
		format_mac_str(mac, mac_norm);
		target = mac_norm;
	}

	char cmd[96];
	int n = snprintf(cmd, sizeof(cmd), "mac-stats clear %s\n", target);
	if (n < 0 || (size_t)n >= sizeof(cmd))
		return 1;

	int ltok = sqm_hist_lock_acquire();
	if (ltok < 0)
		return 1;
	int rc = zc_npu_sqm_cmd(cmd, (size_t)n);
	if (rc < 0) {
		sqm_hist_lock_release(ltok);
		return 1;
	}

	if (is_all) {
		uint32_t today = sqm_hist_today_ymd(NULL);
		if (today >= 20240101U) {
			(void)sqm_hist_clear_range(today, today, NULL, NULL, NULL);
		} else {
			/* Fallback: clear base-anchored today if clock temporarily unsynced */
			char base_rel[384];
			(void)unlink(zc_rel_path(SQM_HIST_BASE_PATH, base_rel, sizeof(base_rel)));
		}
	} else {
		(void)sqm_hist_clear_today_mac(mac);
	}
	sqm_hist_lock_release(ltok);
	return 0;
}

void zc_sqm_append_mac_apps_cat_json(const struct zc_oaf_catalog *app_cat,
				     const struct sqm_hist_mac *mr,
				     struct zc_buf *jb)
{
	uint64_t cat_bytes[13] = { 0 };
	uint32_t cat_sec[13] = { 0 };
	uint32_t cat_apps[13] = { 0 };
	uint64_t accounted_app_bytes = 0;
	uint32_t app_emitted = 0;

	zc_buf_puts(jb, ",\"apps\":[");
	for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++) {
		const struct zte_npu_sqm_mac_app *ap = &mr->apps[a];
		if (ap->bytes == 0ULL && ap->hits == 0U)
			continue;

		uint8_t cid = 0;
		bool is_cust = false;
		char app_n[64], full_n[96];

		if (ap->app_id == 0U && ap->cat_id == 0U) {
			cid = 0U;
			snprintf(app_n, sizeof(app_n), "未归类流量");
			snprintf(full_n, sizeof(full_n), "%s · %s",
				 zc_oaf_cat_name(0U), app_n);
		} else {
			zc_oaf_resolve_label(app_cat, ap->app_id, ap->cat_id, NULL,
					     &cid, &is_cust,
					     app_n, sizeof(app_n),
					     full_n, sizeof(full_n));
			if (ap->cat_id == 0U && ap->app_id >= 50000U) {
				cid = 0U;
				snprintf(app_n, sizeof(app_n), "扩展应用#%u",
					 (unsigned int)ap->app_id);
				snprintf(full_n, sizeof(full_n), "%s · %s",
					 zc_oaf_cat_name(0U), app_n);
			}
		}
		uint32_t asec = ap->active_sec;
		if (asec == 0U && ap->bytes > 0ULL)
			asec = 1U;
		if (cid <= 12U) {
			cat_bytes[cid] += ap->bytes;
			cat_sec[cid] += asec;
			cat_apps[cid]++;
		}
		accounted_app_bytes += ap->bytes;

		if (app_emitted++)
			zc_buf_puts(jb, ",");
		zc_buf_printf(jb,
			      "{\"app_id\":%u,\"cat_id\":%u,\"cat_name\":",
			      (unsigned int)ap->app_id, (unsigned int)cid);
		zc_buf_json_str(jb, zc_oaf_cat_name(cid));
		zc_buf_puts(jb, ",\"app_name\":");
		zc_buf_json_str(jb, app_n);
		zc_buf_puts(jb, ",\"label\":");
		zc_buf_json_str(jb, full_n);
		zc_buf_printf(jb,
			      ",\"custom\":false,\"queue\":%u,\"hits\":%u,"
			      "\"active_sec\":%u,\"bytes\":%llu}",
			      (unsigned int)(ap->queue & 7U),
			      (unsigned int)ap->hits,
			      (unsigned int)asec,
			      (unsigned long long)ap->bytes);
	}

	uint64_t total_b = mr->rx_bytes + mr->tx_bytes;
	if (total_b > accounted_app_bytes) {
		uint64_t rem_b = total_b - accounted_app_bytes;
		cat_bytes[0] += rem_b;
		cat_apps[0]++;
		if (app_emitted++)
			zc_buf_puts(jb, ",");
		zc_buf_printf(jb,
			      "{\"app_id\":0,\"cat_id\":0,\"cat_name\":\"其他流量\","
			      "\"app_name\":\"未归类流量\",\"label\":\"其他流量 · 未归类流量\","
			      "\"custom\":false,\"queue\":4,\"hits\":1,\"active_sec\":0,\"bytes\":%llu}",
			      (unsigned long long)rem_b);
	}

	zc_buf_puts(jb, "],\"cat_summary\":[");
	uint32_t cat_emitted = 0;
	for (uint8_t c = 0U; c <= 12U; c++) {
		if (cat_bytes[c] == 0ULL)
			continue;
		if (cat_emitted++)
			zc_buf_puts(jb, ",");
		zc_buf_printf(jb, "{\"cat_id\":%u,\"name\":", (unsigned int)c);
		zc_buf_json_str(jb, zc_oaf_cat_name(c));
		zc_buf_printf(jb, ",\"active_sec\":%u,\"app_count\":%u,\"bytes\":%llu}",
			      (unsigned int)cat_sec[c],
			      (unsigned int)cat_apps[c],
			      (unsigned long long)cat_bytes[c]);
	}
	zc_buf_puts(jb, "]");
}

int cmd_mac_snap_json(int argc, char **argv)
{
	uint32_t start_ymd = 0U, end_ymd = 0U;
	if (argc >= 3 && argv[2][0]) {
		if (!sqm_hist_parse_ymd(argv[2], &start_ymd)) {
			fprintf(stderr, "sqm-npu-ctl: invalid start date '%s'\n", argv[2]);
			return 2;
		}
	}
	if (argc >= 4 && argv[3][0]) {
		if (!sqm_hist_parse_ymd(argv[3], &end_ymd)) {
			fprintf(stderr, "sqm-npu-ctl: invalid end date '%s'\n", argv[3]);
			return 2;
		}
	}

	struct zte_npu_sqm_mac_snap_req mreq;
	struct zte_npu_sqm_mac_rec *macs = calloc(SQM_HIST_MAX_MACS, sizeof(*macs));
	struct zte_npu_sqm_mac_rule_rec *rules = calloc(ZTE_NPU_SQM_MAX_MPOL_BATCH, sizeof(*rules));
	struct zte_npu_sqm_audit_rec *audits = calloc(ZTE_NPU_SQM_MAX_AUDIT_BATCH, sizeof(*audits));
	struct zte_npu_sqm_snap_req *fsnap = calloc(1, sizeof(*fsnap));
	struct zte_npu_sqm_flow_cap_entry *fcaps = calloc(512U, sizeof(*fcaps));
	struct sqm_hist_table *htbl = calloc(1, sizeof(*htbl));
	struct sqm_hist_meta *hmeta = calloc(1, sizeof(*hmeta));
	struct lease_entry *leases = calloc(128, sizeof(*leases));
	struct arp_entry *arps = calloc(128, sizeof(*arps));
	struct dhcp_static_host *dhosts = calloc(256, sizeof(*dhosts));

	if (!macs || !rules || !audits || !fsnap || !fcaps ||
	    !htbl || !hmeta || !leases || !arps || !dhosts) {
		free(macs); free(rules); free(audits); free(fsnap); free(fcaps);
		free(htbl); free(hmeta); free(leases); free(arps); free(dhosts);
		return 1;
	}

	memset(&mreq, 0, sizeof(mreq));
	mreq.version = ZTE_NPU_CTL_VERSION;
	mreq.max_macs = SQM_HIST_MAX_MACS;
	mreq.macs_ptr = (uint64_t)(uintptr_t)macs;
	mreq.max_rules = ZTE_NPU_SQM_MAX_MPOL_BATCH;
	mreq.rules_ptr = (uint64_t)(uintptr_t)rules;
	mreq.max_audits = ZTE_NPU_SQM_MAX_AUDIT_BATCH;
	mreq.audits_ptr = (uint64_t)(uintptr_t)audits;

	fsnap->version = ZTE_NPU_CTL_VERSION;
	fsnap->max_flow_caps = 512U;
	fsnap->flow_caps_ptr = (uint64_t)(uintptr_t)fcaps;
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SQM_SNAP, fsnap, false);

	struct zc_uci_doc doc;
	bool have_uci = (zc_uci_load(SQM_UCI_PATH, &doc) == 0);

	int hsh = sqm_hist_lock_acquire_shared();
	bool ok = (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SQM_MAC_SNAP, &mreq, false) == 0);
	if (!ok) {
		struct tm lt;
		mreq.tz_offset_min = local_tz_offset_minutes(&lt);
		mreq.cur_wday = (uint16_t)lt.tm_wday;
		mreq.cur_min_of_day = (uint32_t)(lt.tm_hour * 60 + lt.tm_min);
		mreq.cur_slot = (uint16_t)(mreq.cur_min_of_day / 30U);
	}
	uint32_t live_cnt = (ok && mreq.out_macs <= SQM_HIST_MAX_MACS) ?
			    mreq.out_macs : (ok ? SQM_HIST_MAX_MACS : 0U);

	(void)sqm_hist_query_range(macs, live_cnt, have_uci ? &doc : NULL,
				   start_ymd, end_ymd, htbl, hmeta);
	if (hsh > 0)
		sqm_hist_lock_release(hsh);

	struct zc_oaf_catalog app_cat;
	(void)zc_oaf_catalog_load_tmpfs(&app_cat);

	size_t nlease = load_dhcp_leases(leases, 128);
	size_t narp = load_arp_table(arps, 128);
	size_t ndhost = load_dhcp_static_hosts(dhosts, 256);

	struct zc_buf jb;
	zc_buf_init(&jb, 16384);
	zc_buf_printf(&jb,
		      "{\"available\":%s,\"tz_offset_min\":%d,\"cur_slot\":%u,"
		      "\"cur_wday\":%u,\"cur_min_of_day\":%u,\"categories\":[",
		      (ok || htbl->count > 0U) ? "true" : "false",
		      (int)mreq.tz_offset_min,
		      (unsigned int)mreq.cur_slot,
		      (unsigned int)mreq.cur_wday,
		      (unsigned int)mreq.cur_min_of_day);

	for (uint8_t c = 0U; c <= 12U; c++) {
		if (c > 0U)
			zc_buf_puts(&jb, ",");
		zc_buf_printf(&jb, "{\"id\":%u,\"name\":", (unsigned int)c);
		zc_buf_json_str(&jb, zc_oaf_cat_name(c));
		zc_buf_puts(&jb, "}");
	}

	zc_buf_puts(&jb, "],\"clients\":[");
	uint32_t mcnt = htbl->count <= SQM_HIST_MAX_MACS ? htbl->count : SQM_HIST_MAX_MACS;
	for (uint32_t i = 0; i < mcnt; i++) {
		const struct sqm_hist_mac *mr = &htbl->entries[i];
		char mac_s[20], ip_s[64] = "", host_s[64] = "";

		format_mac_str(mr->mac, mac_s);
		if (mr->ipv4_be != 0U)
			(void)inet_ntop(AF_INET, &mr->ipv4_be, ip_s, sizeof(ip_s));

		for (size_t l = 0; l < nlease; l++) {
			if (memcmp(leases[l].mac, mr->mac, 6) == 0) {
				if (!ip_s[0])
					snprintf(ip_s, sizeof(ip_s), "%s", leases[l].ip);
				break;
			}
		}
		if (!ip_s[0]) {
			for (size_t a = 0; a < narp; a++) {
				if (memcmp(arps[a].mac, mr->mac, 6) == 0) {
					snprintf(ip_s, sizeof(ip_s), "%s", arps[a].ip);
					break;
				}
			}
		}
		if (!ip_s[0]) {
			for (size_t d = 0; d < ndhost; d++) {
				if (dhosts[d].has_mac && memcmp(dhosts[d].mac, mr->mac, 6) == 0 &&
				    dhosts[d].ip[0]) {
					snprintf(ip_s, sizeof(ip_s), "%s", dhosts[d].ip);
					break;
				}
			}
		}
		resolve_client_hostname(mr->mac, ip_s, dhosts, ndhost,
					leases, nlease,
					have_uci ? &doc : NULL, mr->hostname,
					host_s, sizeof(host_s));

		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"mac\":");
		zc_buf_json_str(&jb, mac_s);
		zc_buf_puts(&jb, ",\"ip\":");
		zc_buf_json_str(&jb, ip_s);
		zc_buf_puts(&jb, ",\"hostname\":");
		zc_buf_json_str(&jb, host_s);
		zc_buf_puts(&jb, ",\"policy\":");
		zc_buf_json_str(&jb, mac_pol_state_str(mr->policy_state));
		zc_buf_printf(&jb,
			      ",\"is_p2p\":%s,\"is_pcdn\":%s,\"quota_hit\":%s,\"idle_sec\":%u,"
			      "\"rx_bytes\":%llu,\"tx_bytes\":%llu,"
			      "\"rx_pkts\":%llu,\"tx_pkts\":%llu,\"slots\":[",
			      (mr->is_p2p & 1U) ? "true" : "false",
			      (mr->is_p2p & 2U) ? "true" : "false",
			      (mr->is_p2p & 4U) ? "true" : "false",
			      (unsigned int)mr->idle_sec,
			      (unsigned long long)mr->rx_bytes,
			      (unsigned long long)mr->tx_bytes,
			      (unsigned long long)mr->rx_pkts,
			      (unsigned long long)mr->tx_pkts);

		for (unsigned int sl = 0; sl < ZTE_NPU_SQM_MAC_SLOTS_48; sl++) {
			if (sl > 0)
				zc_buf_puts(&jb, ",");
			zc_buf_printf(&jb, "%llu",
				      (unsigned long long)mr->slot_bytes[sl]);
		}
		zc_buf_puts(&jb, "]");
		zc_sqm_append_mac_apps_cat_json(&app_cat, mr, &jb);
		zc_buf_puts(&jb, "}");
	}

	zc_buf_puts(&jb, "],\"rules\":[");
	struct parsed_mac_pol uci_pols[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	size_t n_uci_pol = have_uci ? collect_uci_mac_policies(
		&doc, (int)mreq.cur_wday, (int)mreq.cur_min_of_day,
		uci_pols, ZTE_NPU_SQM_MAX_MPOL_BATCH) : 0U;
	uint32_t rcnt = mreq.out_rules <= ZTE_NPU_SQM_MAX_MPOL_BATCH ?
			mreq.out_rules : ZTE_NPU_SQM_MAX_MPOL_BATCH;
	for (uint32_t i = 0; i < rcnt; i++) {
		const struct zte_npu_sqm_mac_rule_rec *rr = &rules[i];
		char mac_s[20], st_s[8], en_s[8], rname[48] = "", rsec[40] = "";

		format_mac_str(rr->mac, mac_s);
		snprintf(st_s, sizeof(st_s), "%02u:%02u",
			 (unsigned int)(rr->start_min / 60U),
			 (unsigned int)(rr->start_min % 60U));
		snprintf(en_s, sizeof(en_s), "%02u:%02u",
			 (unsigned int)(rr->end_min / 60U),
			 (unsigned int)(rr->end_min % 60U));
		for (size_t u = 0; u < n_uci_pol; u++) {
			if (memcmp(uci_pols[u].mac, rr->mac, 6) == 0 &&
			    uci_pols[u].start_min == rr->start_min &&
			    uci_pols[u].end_min == rr->end_min &&
			    uci_pols[u].cat_mask == rr->cat_mask &&
			    uci_pols[u].app_ids[0] == rr->app_ids[0]) {
				snprintf(rname, sizeof(rname), "%s", uci_pols[u].name);
				snprintf(rsec, sizeof(rsec), "%s", uci_pols[u].sec_id);
				break;
			}
		}
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"mac\":");
		zc_buf_json_str(&jb, mac_s);
		zc_buf_puts(&jb, ",\"uci_id\":");
		zc_buf_json_str(&jb, rsec);
		zc_buf_puts(&jb, ",\"name\":");
		zc_buf_json_str(&jb, rname);
		zc_buf_puts(&jb, ",\"mode\":");
		zc_buf_json_str(&jb, mac_pol_state_str(rr->action));
		zc_buf_printf(&jb, ",\"target_queue\":%u,\"days_mask\":%u,\"start\":",
			      (unsigned int)(rr->flags & 0x07U),
			      (unsigned int)rr->days_mask);
		zc_buf_json_str(&jb, st_s);
		zc_buf_puts(&jb, ",\"end\":");
		zc_buf_json_str(&jb, en_s);
		zc_buf_printf(&jb,
			      ",\"active\":%s,\"up_kbps\":%llu,\"down_kbps\":%llu,"
			      "\"cat_mask\":%u,\"cats\":[",
			      rr->active_now ? "true" : "false",
			      (unsigned long long)rr->up_kbps,
			      (unsigned long long)rr->down_kbps,
			      (unsigned int)rr->cat_mask);
		unsigned int ce = 0U;
		for (uint8_t c = 1U; c <= 12U; c++) {
			if (!(rr->cat_mask & (1U << c)))
				continue;
			if (ce++)
				zc_buf_puts(&jb, ",");
			zc_buf_printf(&jb, "{\"id\":%u,\"name\":", (unsigned int)c);
			zc_buf_json_str(&jb, zc_oaf_cat_name(c));
			zc_buf_puts(&jb, "}");
		}
		zc_buf_puts(&jb, "],\"apps\":[");
		unsigned int ae = 0U;
		for (size_t a = 0; a < ZTE_NPU_SQM_RULE_APPS_MAX && rr->app_ids[a] != 0U; a++) {
			uint8_t acid = 0U;
			bool acust = false;
			char anm[64], afull[96];
			zc_oaf_resolve_label(&app_cat, rr->app_ids[a], 0U, NULL,
					     &acid, &acust, anm, sizeof(anm),
					     afull, sizeof(afull));
			if (ae++)
				zc_buf_puts(&jb, ",");
			zc_buf_printf(&jb, "{\"id\":%u,\"cat_id\":%u,\"name\":",
				      (unsigned int)rr->app_ids[a], (unsigned int)acid);
			zc_buf_json_str(&jb, anm);
			zc_buf_puts(&jb, "}");
		}
		zc_buf_printf(&jb,
			      "],\"quota_min\":%u,\"quota_mb\":%u,"
			      "\"used_sec\":%u,\"used_mb\":%u,"
			      "\"quota_hit\":%s,\"quic_fallback\":%s,\"block_doh\":%s}",
			      (unsigned int)rr->quota_min,
			      (unsigned int)rr->quota_mb,
			      (unsigned int)rr->used_sec,
			      (unsigned int)rr->used_mb,
			      (rr->flags & 0x20U) ? "true" : "false",
			      (rr->flags & 0x08U) ? "true" : "false",
			      (rr->flags & 0x10U) ? "true" : "false");
	}
	zc_buf_puts(&jb, "],\"app_limits\":");
	append_app_limits_json(&jb, &app_cat, have_uci ? &doc : NULL,
			       fcaps, fsnap->out_flow_caps <= 512U ? fsnap->out_flow_caps : 512U);
	zc_buf_puts(&jb, ",\"audit\":[");
	uint32_t acnt = mreq.out_audits <= ZTE_NPU_SQM_MAX_AUDIT_BATCH ?
			mreq.out_audits : ZTE_NPU_SQM_MAX_AUDIT_BATCH;
	for (uint32_t i = 0; i < acnt; i++) {
		const struct zte_npu_sqm_audit_rec *ar = &audits[i];
		char mac_s[20], host_s[64] = "", app_n[64] = "", full_n[96] = "";
		uint8_t acid = ar->cat_id;
		bool acust = false;

		format_mac_str(ar->mac, mac_s);
		resolve_client_hostname(ar->mac, NULL, dhosts, ndhost,
					leases, nlease,
					have_uci ? &doc : NULL, NULL,
					host_s, sizeof(host_s));
		if (ar->app_id > 0U)
			zc_oaf_resolve_label(&app_cat, ar->app_id, acid, NULL,
					     &acid, &acust, app_n, sizeof(app_n),
					     full_n, sizeof(full_n));
		else if (acid <= 12U)
			snprintf(app_n, sizeof(app_n), "%s", zc_oaf_cat_name(acid));
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_printf(&jb, "{\"age_sec\":%u,\"mac\":", (unsigned int)ar->age_sec);
		zc_buf_json_str(&jb, mac_s);
		zc_buf_puts(&jb, ",\"hostname\":");
		zc_buf_json_str(&jb, host_s);
		zc_buf_puts(&jb, ",\"event\":");
		zc_buf_json_str(&jb, audit_event_str(ar->event));
		zc_buf_printf(&jb, ",\"cat_id\":%u,\"cat_name\":", (unsigned int)acid);
		zc_buf_json_str(&jb, zc_oaf_cat_name(acid));
		zc_buf_printf(&jb, ",\"app_id\":%u,\"app_name\":", (unsigned int)ar->app_id);
		zc_buf_json_str(&jb, app_n);
		zc_buf_printf(&jb, ",\"action_val\":%u,\"value\":%llu}",
			      (unsigned int)ar->action_val,
			      (unsigned long long)ar->bytes_or_lim);
	}
	zc_buf_puts(&jb, "],\"history\":{");
	char today_s[16], rstart_s[16], rend_s[16];
	sqm_hist_format_ymd(hmeta->today_ymd, today_s);
	sqm_hist_format_ymd(hmeta->range_start_ymd, rstart_s);
	sqm_hist_format_ymd(hmeta->range_end_ymd, rend_s);
	zc_buf_printf(&jb,
		      "\"enabled\":%s,\"flush_min\":%u,\"retain_days\":%u,\"today\":",
		      hmeta->enabled ? "true" : "false",
		      (unsigned int)hmeta->flush_min,
		      (unsigned int)hmeta->retain_days);
	zc_buf_json_str(&jb, today_s);
	zc_buf_puts(&jb, ",\"range_start\":");
	zc_buf_json_str(&jb, rstart_s);
	zc_buf_puts(&jb, ",\"range_end\":");
	zc_buf_json_str(&jb, rend_s);
	zc_buf_printf(&jb,
		      ",\"days_count\":%u,\"storage_bytes\":%llu,\"last_flush_ts\":%llu,"
		      "\"dates\":[",
		      (unsigned int)hmeta->days_count,
		      (unsigned long long)hmeta->storage_bytes,
		      (unsigned long long)hmeta->last_flush_ts);
	uint32_t dcnt = hmeta->days_count <= SQM_HIST_MAX_DAYS ?
			hmeta->days_count : SQM_HIST_MAX_DAYS;
	for (uint32_t i = 0; i < dcnt; i++) {
		char ds[16];
		sqm_hist_format_ymd(hmeta->dates[i], ds);
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_json_str(&jb, ds);
	}
	zc_buf_puts(&jb, "],\"daily\":[");
	uint32_t dscnt = hmeta->daily_count <= SQM_HIST_MAX_DAYS ?
			 hmeta->daily_count : SQM_HIST_MAX_DAYS;
	for (uint32_t i = 0; i < dscnt; i++) {
		char ds[16];
		sqm_hist_format_ymd(hmeta->daily[i].date_ymd, ds);
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"date\":");
		zc_buf_json_str(&jb, ds);
		zc_buf_printf(&jb, ",\"rx_bytes\":%llu,\"tx_bytes\":%llu}",
			      (unsigned long long)hmeta->daily[i].rx_bytes,
			      (unsigned long long)hmeta->daily[i].tx_bytes);
	}
	zc_buf_puts(&jb, "]}}\n");

	if (!jb.oom && jb.data)
		fputs(jb.data, stdout);

	if (have_uci)
		zc_uci_free(&doc);
	zc_oaf_catalog_free(&app_cat);
	zc_buf_free(&jb);
	free(macs);
	free(rules);
	free(audits);
	free(fsnap);
	free(fcaps);
	free(htbl);
	free(hmeta);
	free(leases);
	free(arps);
	free(dhosts);
	return 0;
}
