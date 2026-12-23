// SPDX-License-Identifier: GPL-2.0-only
#include "sqm_ctl_internal.h"

/* --- Policy / OAF / nftables Pipe Engine --- */
static size_t collect_dnsmasq_confdirs(char dirs[][256], size_t cap)
{
	size_t n = 0;
	char tmp_rel[384];

	/* 1. Scan active /tmp/dnsmasq*.d directories created by OpenWrt dnsmasq.init */
	DIR *dp = opendir(zc_rel_path("/tmp", tmp_rel, sizeof(tmp_rel)));
	if (dp) {
		struct dirent *de;
		while ((de = readdir(dp)) != NULL && n < cap) {
			const char *nm = de->d_name;
			size_t len = strlen(nm);
			if (len < 9U || strncmp(nm, "dnsmasq", 7U) != 0 ||
			    strcmp(nm + len - 2U, ".d") != 0)
				continue;
			char full[256], full_rel[384];
			int fn = snprintf(full, sizeof(full), "/tmp/%s", nm);
			if (fn <= 0 || (size_t)fn >= sizeof(full))
				continue;
			struct stat st;
			if (stat(zc_rel_path(full, full_rel, sizeof(full_rel)), &st) != 0 ||
			    !S_ISDIR(st.st_mode))
				continue;
			bool dup = false;
			for (size_t i = 0; i < n; i++) {
				if (strcmp(dirs[i], full) == 0) {
					dup = true;
					break;
				}
			}
			if (!dup)
				snprintf(dirs[n++], 256, "%s", full);
		}
		closedir(dp);
	}

	/* 2. Also include any explicit confdir from /etc/config/dhcp dnsmasq sections */
	struct zc_uci_doc ddoc;
	if (zc_uci_load(DHCP_UCI_PATH, &ddoc) == 0) {
		for (const struct zc_uci_sec *s = ddoc.secs; s && n < cap; s = s->next) {
			if (strcmp(s->type, "dnsmasq") != 0)
				continue;
			const char *cd = zc_uci_get(s, "confdir", "");
			if (!cd || cd[0] != '/' || strstr(cd, "..") != NULL)
				continue;
			char clean[256];
			const char *comma = strchr(cd, ',');
			size_t clen = comma ? (size_t)(comma - cd) : strlen(cd);
			while (clen > 1U && cd[clen - 1U] == '/')
				clen--;
			if (clen == 0U || clen >= sizeof(clean))
				continue;
			memcpy(clean, cd, clen);
			clean[clen] = '\0';
			bool dup = false;
			for (size_t i = 0; i < n; i++) {
				if (strcmp(dirs[i], clean) == 0) {
					dup = true;
					break;
				}
			}
			if (!dup)
				snprintf(dirs[n++], 256, "%s", clean);
		}
		zc_uci_free(&ddoc);
	}

	if (n == 0 && cap > 0)
		snprintf(dirs[n++], 256, "/tmp/dnsmasq.d");
	return n;
}

/* Set by the init script's shutdown hook; an old mark is not a shutdown. */
static bool system_is_shutting_down(void)
{
	char rel[384];
	struct stat st;

	if (stat(zc_rel_path(SQM_SHUTDOWN_PATH, rel, sizeof(rel)), &st) != 0)
		return false;
	time_t age = time(NULL) - st.st_mtime;
	return age > -SQM_SHUTDOWN_MAX_S && age < SQM_SHUTDOWN_MAX_S;
}

/*
 * Wait for the command for a limited time only: the caller holds the SQM lock.
 * The child gets none of our descriptors, because the procd lock of the init
 * script (fd 1000) would stay held for as long as the command hangs. A late
 * command is left running: killing a restart would leave the service stopped.
 */
static int run_detached_wait(char *const argv[], unsigned int timeout_s)
{
	pid_t pid = fork();

	if (pid < 0)
		return -errno;
	if (pid == 0) {
		long maxfd = sysconf(_SC_OPEN_MAX);
		int nullfd = open("/dev/null", O_RDWR);

		(void)setsid();
		if (nullfd >= 0) {
			(void)dup2(nullfd, STDIN_FILENO);
			(void)dup2(nullfd, STDOUT_FILENO);
			(void)dup2(nullfd, STDERR_FILENO);
		}
		if (maxfd < 1024 || maxfd > 65536)
			maxfd = 65536;
		for (int fd = 3; fd < maxfd; fd++)
			(void)close(fd);
		execvp(argv[0], argv);
		_exit(127);
	}

	for (unsigned int i = 0; ; i++) {
		const struct timespec ts = { .tv_nsec = 100000000L };
		int st = 0;
		pid_t wr = waitpid(pid, &st, WNOHANG);

		if (wr == pid)
			return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -EIO;
		if (wr < 0 && errno != EINTR)
			return -errno;
		if (i >= timeout_s * 10U)
			return -ETIMEDOUT;
		(void)nanosleep(&ts, NULL);
	}
}

static void restart_dnsmasq_if_live(void)
{
	if (!zc_root_prefix()[0] && access("/etc/init.d/dnsmasq", X_OK) == 0) {
		/*
		 * dnsmasq SIGHUP (init reload) does NOT re-parse --conf-dir
		 * nftset= rules; a restart is required only when files changed.
		 */
		char *av[] = { "/etc/init.d/dnsmasq", "restart", NULL };

		if (system_is_shutting_down())
			return;
		if (run_detached_wait(av, DNSMASQ_RESTART_WAIT_S) == -ETIMEDOUT)
			fprintf(stderr, "sqm-npu-ctl: dnsmasq restart still running after %u s, not waiting\n",
				DNSMASQ_RESTART_WAIT_S);
	}
}

static bool write_dnsmasq_set_file(const char *dir, const struct zc_buf *dnsmasq_rules)
{
	char abs_p[320], rel[384], dir_rel[384];
	int pn = snprintf(abs_p, sizeof(abs_p), "%s/%s", dir, DNSMASQ_SET_FILE);
	if (pn <= 0 || (size_t)pn >= sizeof(abs_p))
		return false;

	const char *target = zc_rel_path(abs_p, rel, sizeof(rel));
	(void)mkdir(zc_rel_path(dir, dir_rel, sizeof(dir_rel)), 0755);

	FILE *ef = fopen(target, "rb");
	if (ef) {
		fseek(ef, 0, SEEK_END);
		long sz = ftell(ef);
		if (sz == (long)dnsmasq_rules->len) {
			fseek(ef, 0, SEEK_SET);
			char *old = malloc((size_t)sz + 1U);
			if (old && fread(old, 1, (size_t)sz, ef) == (size_t)sz &&
			    memcmp(old, dnsmasq_rules->data, (size_t)sz) == 0) {
				free(old);
				fclose(ef);
				return false;
			}
			free(old);
		}
		fclose(ef);
	}

	char tmp_p[432];
	int tn = snprintf(tmp_p, sizeof(tmp_p), "%s.tmp.%d", target, (int)getpid());
	if (tn <= 0 || (size_t)tn >= sizeof(tmp_p))
		return false;
	FILE *wf = fopen(tmp_p, "wb");
	if (!wf)
		return false;
	size_t nw = dnsmasq_rules->len > 0 ?
		    fwrite(dnsmasq_rules->data, 1, dnsmasq_rules->len, wf) : 0U;
	if (fclose(wf) != 0 || nw != dnsmasq_rules->len || rename(tmp_p, target) != 0) {
		(void)unlink(tmp_p);
		return false;
	}
	return true;
}

static void sync_dnsmasq_sets(bool enable_dns, const struct zc_buf *dnsmasq_rules)
{
	char dirs[8][256];
	size_t ndirs = collect_dnsmasq_confdirs(dirs, 8);
	bool changed = false;

	if (!enable_dns || !dnsmasq_rules || dnsmasq_rules->len == 0) {
		char rel[384], abs_p[320];
		for (size_t i = 0; i < ndirs; i++) {
			int pn = snprintf(abs_p, sizeof(abs_p), "%s/%s",
					  dirs[i], DNSMASQ_SET_FILE);
			if (pn > 0 && (size_t)pn < sizeof(abs_p) &&
			    unlink(zc_rel_path(abs_p, rel, sizeof(rel))) == 0)
				changed = true;
		}
		if (unlink(zc_rel_path(DNSMASQ_SET_PATH, rel, sizeof(rel))) == 0)
			changed = true;
		if (changed)
			restart_dnsmasq_if_live();
		return;
	}

	if (!zc_root_prefix()[0] && access("/usr/sbin/dnsmasq", X_OK) == 0) {
		char *vav[] = { "/usr/sbin/dnsmasq", "-v", NULL };
		struct zc_buf vb;
		zc_buf_init(&vb, 512);
		(void)zc_exec_capture(vav, &vb);
		bool has_nftset = (vb.data && strstr(vb.data, " nftset") != NULL);
		zc_buf_free(&vb);
		if (!has_nftset) {
			char rel[384], abs_p[320];
			for (size_t i = 0; i < ndirs; i++) {
				int pn = snprintf(abs_p, sizeof(abs_p), "%s/%s",
						  dirs[i], DNSMASQ_SET_FILE);
				if (pn > 0 && (size_t)pn < sizeof(abs_p))
					(void)unlink(zc_rel_path(abs_p, rel, sizeof(rel)));
			}
			(void)unlink(zc_rel_path(DNSMASQ_SET_PATH, rel, sizeof(rel)));
			return;
		}
	}

	for (size_t i = 0; i < ndirs; i++) {
		if (write_dnsmasq_set_file(dirs[i], dnsmasq_rules))
			changed = true;
	}

	if (changed)
		restart_dnsmasq_if_live();
}

void sqm_resolve_oaf_mode(const struct zc_uci_sec *wan,
				 bool *en_oaf_db, bool *en_custom)
{
	/*
	 * Zero-builtin architecture: /etc/sqm-npu/oaf.db is strictly user-uploaded,
	 * so retired legacy oaf_mode='custom_only'/'builtin_only' must never mask
	 * explicit enable_oaf_db / enable_custom_oaf switches across sysupgrade.
	 */
	if (wan && zc_uci_get(wan, "enable_oaf_db", NULL) != NULL)
		*en_oaf_db = zc_uci_get_bool(wan, "enable_oaf_db", true);
	else
		*en_oaf_db = zc_uci_get_bool(wan, "enable_oaf_sigs", true);
	*en_custom = zc_uci_get_bool(wan, "enable_custom_oaf", true);
}

static int cmd_apply_policy(bool write_stamp, bool allow_dedup);

static void sqm_refresh_tmpfs_catalog_quiet(const struct zc_uci_sec *wan)
{
	bool en_oaf = true, en_cust = true;
	struct zc_buf dummy_cmd;
	struct zc_oaf_catalog cat;

	sqm_resolve_oaf_mode(wan, &en_oaf, &en_cust);
	memset(&cat, 0, sizeof(cat));
	zc_buf_init(&dummy_cmd, 2048);
	if (zc_oaf_build_sqm_cmds(NULL, en_oaf, NULL, en_cust,
				  &dummy_cmd, NULL, NULL, &cat) == 0)
		zc_oaf_catalog_save_tmpfs(&cat);
	if (dummy_cmd.data)
		zc_secure_zero(dummy_cmd.data, dummy_cmd.len);
	zc_buf_free(&dummy_cmd);
	zc_oaf_catalog_free(&cat);
}

static int cmd_oaf_reload(void)
{
	struct zc_uci_doc doc;
	bool sq_enabled = false;

	int uci_rc = zc_uci_load(SQM_UCI_PATH, &doc);
	if (uci_rc < 0) {
		fprintf(stderr, "sqm-npu-ctl: failed to load %s: %s\n",
			SQM_UCI_PATH, strerror(-uci_rc));
		return 1;
	}
	const struct zc_uci_sec *wan = zc_uci_find_named(&doc, "wan", "wan");
	bool en_oaf = true, en_cust = true;
	if (wan)
		sq_enabled = zc_uci_get_bool(wan, "enabled", false);
	sqm_resolve_oaf_mode(wan, &en_oaf, &en_cust);
	sqm_sync_oaf_icons(en_oaf);

	char stamp_rel[384];
	(void)unlink(zc_rel_path(SQM_APPLY_STAMP_PATH, stamp_rel, sizeof(stamp_rel)));

	if (!sq_enabled) {
		sqm_refresh_tmpfs_catalog_quiet(wan);
		zc_uci_free(&doc);
		(void)zc_npu_sqm_cmd("domain clear\nsig clear\n", 23U);
		sync_dnsmasq_sets(false, NULL);
		return 0;
	}
	zc_uci_free(&doc);

	/*
	 * Re-evaluate full policy atomically so 0 <-> >0 OAF rule transitions
	 * seamlessly toggle ZTE_NPU_QOS_F_QUEUE_SPLIT, WAN/LAN schedulers,
	 * Q0 safety cap, nft classify chain, dnsmasq sets, and autorate args.
	 */
	return cmd_apply_policy(true, false);
}

static int cmd_oaf_install(const char *src_path)
{
	char src_rel[384], dir_rel[384], tmp_rel[416], dst_rel[384];
	struct zc_oaf_db_info dbi;
	int rc;

	if (!src_path || strncmp(src_path, "/tmp/", 5) != 0 ||
	    strstr(src_path, "..") != NULL) {
		fprintf(stderr, "sqm-npu-ctl: invalid staging path\n");
		return 1;
	}

	rc = zc_oaf_inspect_db(src_path, &dbi);
	if (rc < 0 || !dbi.valid) {
		(void)unlink(zc_rel_path(src_path, src_rel, sizeof(src_rel)));
		if (rc == -EBADMSG)
			fprintf(stderr, "无效的 oaf.db：CRC32 校验失败（文件已损坏）\n");
		else if (rc == -E2BIG)
			fprintf(stderr, "无效的 oaf.db：体积超过 512 KiB 或记录数超过 16384 上限\n");
		else
			fprintf(stderr,
				"无效的 oaf.db：需为 ZOAF v1/v2/v3 编译格式（请勿直接上传原始 feature3.0 .bin 或 .cfg 文本）\n");
		return 1;
	}

	(void)mkdir(zc_rel_path("/etc/sqm-npu", dir_rel, sizeof(dir_rel)), 0755);
	snprintf(tmp_rel, sizeof(tmp_rel), "%s/.oaf.db.tmp.%d", dir_rel, (int)getpid());
	const char *srel = zc_rel_path(src_path, src_rel, sizeof(src_rel));
	const char *drel = zc_rel_path(ZTE_OAF_DB_DEFAULT_PATH, dst_rel, sizeof(dst_rel));

	int in_fd = open(srel, O_RDONLY);
	if (in_fd < 0) {
		fprintf(stderr, "sqm-npu-ctl: cannot open %s: %s\n", src_path, strerror(errno));
		return 1;
	}
	int out_fd = open(tmp_rel, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out_fd < 0) {
		fprintf(stderr, "sqm-npu-ctl: cannot create %s: %s\n", tmp_rel, strerror(errno));
		close(in_fd);
		(void)unlink(srel);
		return 1;
	}

	uint8_t buf[8192];
	ssize_t n;
	int copy_err = 0;
	while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
		ssize_t off = 0;
		while (off < n) {
			ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
			if (w < 0) {
				if (errno == EINTR)
					continue;
				copy_err = errno;
				break;
			}
			off += w;
		}
		if (copy_err)
			break;
	}
	if (n < 0)
		copy_err = errno;
	close(in_fd);
	(void)unlink(srel);

	if (copy_err == 0 && fsync(out_fd) != 0)
		copy_err = errno;
	if (close(out_fd) != 0 && copy_err == 0)
		copy_err = errno;
	if (copy_err != 0 || rename(tmp_rel, drel) != 0) {
		int e = copy_err ? copy_err : errno;
		(void)unlink(tmp_rel);
		fprintf(stderr, "sqm-npu-ctl: failed to install %s: %s\n",
			ZTE_OAF_DB_DEFAULT_PATH, strerror(e));
		return 1;
	}

	return cmd_oaf_reload();
}

static bool append_nft_port_match(struct zc_buf *nb, const char *proto,
				  const char *dir_kw, const char *expr)
{
	char norm[160];
	bool neg = false, multi = false;

	if (!proto || !*proto || !expr || !*expr)
		return false;
	if (!zc_format_port_spec(expr, norm, sizeof(norm), &neg, &multi))
		return false;
	if (multi)
		zc_buf_printf(nb, " %s %s %s{ %s }", proto, dir_kw,
			      neg ? "!= " : "", norm);
	else
		zc_buf_printf(nb, " %s %s %s%s", proto, dir_kw,
			      neg ? "!= " : "", norm);
	return true;
}

static void append_nft_addr_match(struct zc_buf *nb, bool is_v6,
				  const char *dir_kw, const char *val)
{
	if (!val || !*val)
		return;
	if (!zc_valid_nft_addr_expr(val, is_v6))
		return;
	const char *ip_kw = is_v6 ? "ip6" : "ip";
	if (val[0] == '@') {
		size_t n = strlen(val);
		if (val[n - 1] == '4' || val[n - 1] == '6') {
			bool set_v6 = (val[n - 1] == '6');
			if (set_v6 != is_v6)
				return;
			zc_buf_printf(nb, " %s %s %s", ip_kw, dir_kw, val);
		} else {
			zc_buf_printf(nb, " %s %s %s%c", ip_kw, dir_kw,
				      val, is_v6 ? '6' : '4');
		}
		return;
	}
	if (is_v6 && strncmp(val, "::", 2) == 0 && strstr(val, "/::") != NULL) {
		const char *sl = strchr(val, '/');
		zc_buf_printf(nb, " ip6 %s & %s == %.*s",
			      dir_kw, sl + 1, (int)(sl - val), val);
		return;
	}
	zc_buf_printf(nb, " %s %s %s", ip_kw, dir_kw, val);
}

static uint32_t rule_target_ctmark(const char *tgt)
{
	if (!tgt || !*tgt)
		return 0x535100d1U;
	if (!strcasecmp(tgt, "exempt"))
		return 0x53510088U;
	if (!strcasecmp(tgt, "game"))
		return 0x535128d1U;
	if (!strcasecmp(tgt, "bt"))
		return 0x535138e7U;
	if (!strcasecmp(tgt, "bulk"))
		return 0x53513ce6U;
	if ((tgt[0] == 'q' || tgt[0] == 'Q') && tgt[1] >= '0' &&
	    tgt[1] <= '7' && tgt[2] == '\0') {
		uint32_t q = (uint32_t)(tgt[1] - '0');
		uint32_t meta = (q == 6U) ? 0x0400U : 0U;
		return 0x535100d0U | meta | q;
	}
	return 0x535100d1U;
}

static void build_nft_table(const struct zc_uci_doc *doc,
			    const struct zc_uci_sec *wan_sec,
			    bool is_smart,
			    const struct eff_mac_pol *eff, size_t neff,
			    const struct arp_entry *arps, size_t narp,
			    const struct lease_entry *leases, size_t nlease,
			    const struct arp_entry *neigh6, size_t nneigh6,
			    struct zc_buf *nb)
{
	static const char * const stems[] = {
		"zte_q0", "zte_q1", "zte_q2", "zte_q3", "zte_q4", "zte_q5",
		"zte_game", "zte_bulk", "zte_bt"
	};
	static const uint32_t stem_marks[] = {
		0x535118d0U, 0x535118d1U, 0x535118d2U,
		0x535118d3U, 0x535118d4U, 0x535118d5U,
		0x535118d1U, 0x53511cd6U, 0x535118f7U
	};
	(void)wan_sec;

	zc_buf_puts(nb, "table inet zte_sqm\ndelete table inet zte_sqm\n");
	zc_buf_puts(nb, "table inet zte_sqm {\n");

	zc_buf_puts(nb,
		    "\tset zte_mac_block { type ether_addr; }\n"
		    "\tset zte_mac_noquic { type ether_addr; }\n"
		    "\tset zte_mac_nodoh { type ether_addr; }\n"
		    "\tset zte_block_ip4 { type ipv4_addr; }\n"
		    "\tset zte_block_ip6 { type ipv6_addr; }\n");
	if (is_smart) {
		zc_buf_puts(nb, "\tset zte_mac_vip { type ether_addr; }\n");
		for (unsigned int q = 0U; q < 8U; q++)
			zc_buf_printf(nb, "\tset zte_mac_q%u { type ether_addr; }\n", q);
		for (size_t i = 0; i < sizeof(stems) / sizeof(stems[0]); i++) {
			zc_buf_printf(nb,
				      "\tset %s4 { type ipv4_addr; flags interval,timeout; timeout 2h; }\n"
				      "\tset %s6 { type ipv6_addr; flags interval,timeout; timeout 2h; }\n",
				      stems[i], stems[i]);
		}
	}

	zc_buf_puts(nb,
		    "\tchain mac_guard {\n"
		    "\t\ttype filter hook forward priority filter - 10; policy accept;\n"
		    "\t\tct mark 0x5351fffe meta l4proto tcp counter reject with tcp reset comment \"SQM_RULE:L7_App_Policy_Drop\"\n"
		    "\t\tct mark 0x5351fffe counter drop comment \"SQM_RULE:L7_App_Policy_Drop\"\n"
		    "\t\tether saddr @zte_mac_block counter drop comment \"SQM_RULE:MAC_Time_Block\"\n"
		    "\t\tip saddr @zte_block_ip4 counter drop comment \"SQM_RULE:MAC_Time_Block\"\n"
		    "\t\tip daddr @zte_block_ip4 counter drop comment \"SQM_RULE:MAC_Time_Block\"\n"
		    "\t\tip6 saddr @zte_block_ip6 counter drop comment \"SQM_RULE:MAC_Time_Block\"\n"
		    "\t\tip6 daddr @zte_block_ip6 counter drop comment \"SQM_RULE:MAC_Time_Block\"\n"
		    "\t\tether saddr @zte_mac_noquic udp dport 443 counter reject comment \"SQM_RULE:QUIC_Fallback_SNI\"\n"
		    "\t\tether saddr @zte_mac_nodoh meta l4proto { tcp, udp } th dport 853 counter drop comment \"SQM_RULE:DoT_Guard_Block\"\n"
		    "\t}\n");

	if (!is_smart) {
		zc_buf_puts(nb, "}\n");
		append_mac_nft_set_elements(nb, eff, neff, arps, narp,
					    leases, nlease, neigh6, nneigh6, false);
		return;
	}

	zc_buf_puts(nb, "\tchain classify {\n"
			"\t\ttype filter hook forward priority mangle - 5; policy accept;\n"
			"\t\tether saddr @zte_mac_vip counter ct mark set 0x535138d9 comment \"SQM_RULE:MAC_VIP_Priority\"\n");
	for (unsigned int q = 0U; q < 8U; q++) {
		uint32_t qmark = 0x535100d0U | ((q == 6U) ? 0x0400U : 0U) | q;
		zc_buf_printf(nb,
			      "\t\tether saddr @zte_mac_q%u counter ct mark set 0x%08x comment \"SQM_RULE:MAC_Queue_Q%u\"\n",
			      q, (unsigned int)qmark, q);
	}


	for (const struct zc_uci_sec *r = doc ? doc->secs : NULL; r; r = r->next) {
		if (strcmp(r->type, "rule") != 0)
			continue;
		if (!zc_uci_get_bool(r, "enabled", true))
			continue;

		const char *rname = zc_uci_get(r, "name", "Rule");
		const char *fam = zc_uci_get(r, "family", "any");
		const char *proto = zc_uci_get(r, "proto", "any");
		const char *sip = zc_uci_get(r, "src_ip", "");
		const char *dip = zc_uci_get(r, "dst_ip", "");
		const char *sp = zc_uci_get(r, "src_port", "");
		const char *dp = zc_uci_get(r, "dst_port", "");
		const char *dscp = zc_uci_get(r, "dscp", "");
		const char *tgt = zc_uci_get(r, "target", "q1");
		uint32_t mark = rule_target_ctmark(tgt);

		char safe_name[48];
		size_t sw = 0;
		for (size_t k = 0; rname[k] && sw + 1U < sizeof(safe_name); k++) {
			unsigned char c = (unsigned char)rname[k];
			if (c != '"' && c != '\\' && c >= 0x20U && c <= 0x7eU)
				safe_name[sw++] = (char)c;
		}
		safe_name[sw] = '\0';

		char norm_dscp[24] = "";
		if ((*sp && !zc_valid_port_spec(sp)) ||
		    (*dp && !zc_valid_port_spec(dp)) ||
		    (*dscp && (!zc_valid_dscp(dscp) ||
			       !zc_format_dscp(dscp, norm_dscp, sizeof(norm_dscp)))) ||
		    (*sip && !zc_valid_nft_addr_expr(sip, false) && !zc_valid_nft_addr_expr(sip, true)) ||
		    (*dip && !zc_valid_nft_addr_expr(dip, false) && !zc_valid_nft_addr_expr(dip, true))) {
			fprintf(stderr, "sqm-npu-ctl: skipping malformed UCI rule '%s'\n",
				safe_name[0] ? safe_name : "Rule");
			continue;
		}

		for (int fv = 0; fv < 2; fv++) {
			bool is_v6 = (fv == 1);
			if (!strcasecmp(fam, "ipv4") && is_v6)
				continue;
			if (!strcasecmp(fam, "ipv6") && !is_v6)
				continue;
			if (*sip && !zc_valid_nft_addr_expr(sip, is_v6))
				continue;
			if (*dip && !zc_valid_nft_addr_expr(dip, is_v6))
				continue;
			if (*sip && sip[0] == '@') {
				size_t sn = strlen(sip);
				if ((sip[sn - 1] == '4' && is_v6) || (sip[sn - 1] == '6' && !is_v6))
					continue;
			}
			if (*dip && dip[0] == '@') {
				size_t dn = strlen(dip);
				if ((dip[dn - 1] == '4' && is_v6) || (dip[dn - 1] == '6' && !is_v6))
					continue;
			}
			if (!*sip && !*dip && !*norm_dscp && !strcasecmp(fam, "any") && is_v6)
				continue;

			const char *protos[2] = { NULL, NULL };
			int npr = 1;
			if (!strcasecmp(proto, "tcp"))
				protos[0] = "tcp";
			else if (!strcasecmp(proto, "udp"))
				protos[0] = "udp";
			else if (!strcasecmp(proto, "tcp_udp") || (*sp || *dp)) {
				protos[0] = "tcp";
				protos[1] = "udp";
				npr = 2;
			}

			for (int pi = 0; pi < npr; pi++) {
				zc_buf_puts(nb, "\t\t");
				if (!*sip && !*dip && !*norm_dscp && strcasecmp(fam, "any") != 0)
					zc_buf_printf(nb, "meta nfproto %s", is_v6 ? "ipv6" : "ipv4");
				append_nft_addr_match(nb, is_v6, "saddr", sip);
				append_nft_addr_match(nb, is_v6, "daddr", dip);
				if (*norm_dscp)
					zc_buf_printf(nb, " %s dscp %s", is_v6 ? "ip6" : "ip", norm_dscp);
				if (protos[pi]) {
					bool has_sp = append_nft_port_match(nb, protos[pi], "sport", sp);
					bool has_dp = append_nft_port_match(nb, protos[pi], "dport", dp);
					if (!has_sp && !has_dp)
						zc_buf_printf(nb, " meta l4proto %s", protos[pi]);
				}
				zc_buf_printf(nb,
					      " counter ct mark set 0x%08x comment \"SQM_RULE:%s\"\n",
					      mark, safe_name[0] ? safe_name : "Rule");
			}
		}
	}

	if (zc_uci_get_bool(wan_sec, "enable_dns_sets", true)) {
		for (size_t i = 0; i < sizeof(stems) / sizeof(stems[0]); i++) {
			zc_buf_printf(nb,
				      "\t\tct mark == 0 ip daddr @%s4 ct mark set 0x%08x\n"
				      "\t\tct mark == 0 ip6 daddr @%s6 ct mark set 0x%08x\n",
				      stems[i], stem_marks[i], stems[i], stem_marks[i]);
		}
	}

	zc_buf_puts(nb, "\t}\n}\n");
	/* Populate MAC block/IP/VIP sets inside the SAME atomic `nft -f -` transaction */
	append_mac_nft_set_elements(nb, eff, neff, arps, narp,
				    leases, nlease, neigh6, nneigh6, true);
}

static bool sqm_is_companion_conduit(const char *ifname)
{
	char rel[384], label[32] = "eth0";
	struct stat sb;
	FILE *fp;

	if (!ifname || !*ifname)
		return false;
	if (stat(zc_rel_path("/proc/device-tree/soc/ethernet@19000000/zte,companion-lan",
			     rel, sizeof(rel)), &sb) != 0)
		return false;
	fp = fopen(zc_rel_path("/proc/device-tree/soc/ethernet@19000000/label",
			       rel, sizeof(rel)), "rb");
	if (fp) {
		size_t n = fread(label, 1, sizeof(label) - 1U, fp);

		fclose(fp);
		if (n > 0)
			label[n] = '\0';
		else
			snprintf(label, sizeof(label), "eth0");
	}
	return strcmp(ifname, label) == 0;
}

static bool sqm_is_direct_eth_port(const char *ifname)
{
	char pbuf[320], rel[384], lbuf[256];
	ssize_t n;

	if (!ifname || !*ifname || strlen(ifname) >= 16U ||
	    ifname[0] == '.' || strchr(ifname, '.') != NULL ||
	    strcmp(ifname, "mini-olt") == 0 ||
	    strcmp(ifname, "fttr0") == 0 ||
	    sqm_is_companion_conduit(ifname))
		return false;
	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%.15s/device/driver", ifname);
	n = readlink(zc_rel_path(pbuf, rel, sizeof(rel)), lbuf, sizeof(lbuf) - 1);
	if (n > 0) {
		lbuf[n] = '\0';
		const char *base = strrchr(lbuf, '/');
		const char *drv = base ? (base + 1) : lbuf;
		return strcmp(drv, "zx279133-eth") == 0 ||
		       strcmp(drv, "zx279133-ge") == 0 ||
		       strcmp(drv, "zx279133-sg351-ge") == 0;
	}
	return strncmp(ifname, "lan", 3) == 0 &&
	       isdigit((unsigned char)ifname[3]);
}

static bool sqm_port_in_wan_req(const char *ifname,
				const struct zte_npu_wan_ports_req *wreq)
{
	if (!wreq || !ifname || !*ifname)
		return false;
	for (uint32_t i = 0; i < wreq->count && i < ZTE_NPU_WAN_MAX_PORTS; i++) {
		if (strcmp(ifname, wreq->ifnames[i]) == 0)
			return true;
	}
	for (uint32_t i = 0; i < wreq->active_count && i < ZTE_NPU_WAN_MAX_PORTS; i++) {
		if (strcmp(ifname, wreq->active_ifnames[i]) == 0)
			return true;
	}
	return false;
}

static void collect_lan_shaper_ports(const char *wan_phys,
				     const struct zte_npu_wan_ports_req *wreq,
				     char out_ports[8][16], size_t *out_cnt)
{
	char rel[384];
	DIR *dir = opendir(zc_rel_path("/sys/class/net", rel, sizeof(rel)));
	bool has_lan_cpu0 = false;

	*out_cnt = 0;
	if (!dir)
		return;

	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, "lan-cpu0") == 0) {
			has_lan_cpu0 = true;
			break;
		}
	}
	rewinddir(dir);

	if (has_lan_cpu0) {
		if (!wan_phys || strcmp(wan_phys, "lan-cpu0") != 0) {
			snprintf(out_ports[0], 16, "lan-cpu0");
			*out_cnt = 1;
		}
		closedir(dir);
		return;
	}

	while ((de = readdir(dir)) != NULL && *out_cnt < 8U) {
		if (!sqm_is_direct_eth_port(de->d_name))
			continue;
		if ((wan_phys && strcmp(de->d_name, wan_phys) == 0) ||
		    sqm_port_in_wan_req(de->d_name, wreq))
			continue;
		snprintf(out_ports[*out_cnt], 16, "%.15s", de->d_name);
		(*out_cnt)++;
	}
	closedir(dir);
}

static void reapply_saved_host_limits(const struct zc_uci_doc *doc)
{
	if (!doc)
		return;
	bool any = false;
	for (const struct zc_uci_sec *s = doc->secs; s; s = s->next) {
		if (strcmp(s->type, "host_limit") != 0)
			continue;
		uint8_t mac[6];
		if (!parse_mac_str(zc_uci_get(s, "mac", ""), mac))
			continue;
		uint32_t up_k = zc_uci_get_u32(s, "up_kbps", 0);
		uint32_t dn_k = zc_uci_get_u32(s, "down_kbps", 0);
		if (up_k == 0 && dn_k == 0)
			continue;

		if (!any) {
			struct zte_npu_qos_op_req fl = {
				.version = ZTE_NPU_CTL_VERSION,
				.op = ZTE_NPU_QOS_OP_SET_FLAGS,
				.flags_mask = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED,
				.flags_val = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED,
			};
			int frc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
			if (frc < 0)
				fprintf(stderr,
					"sqm-npu-ctl: enable mac_limit flag failed: %s\n",
					strerror(-frc));
			any = true;
		}
		struct zte_npu_client_req creq;
		memset(&creq, 0, sizeof(creq));
		memcpy(creq.mac, mac, 6);
		creq.upload_bps = (uint64_t)up_k * 125ULL;
		creq.download_bps = (uint64_t)dn_k * 125ULL;
		int crc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SET_CLIENT, &creq, true);
		if (crc < 0 && crc != -ENOENT) {
			char ms[20];
			format_mac_str(mac, ms);
			fprintf(stderr,
				"sqm-npu-ctl: reapply host_limit %s failed: %s\n",
				ms, strerror(-crc));
		}
	}
}

static uint32_t file_crc32_and_len(const char *abs_path, uint64_t *len_out)
{
	char rel[384];
	FILE *fp = fopen(zc_rel_path(abs_path, rel, sizeof(rel)), "rb");
	uint32_t h = 0x811c9dc5U;
	uint64_t total = 0ULL;
	uint8_t buf[2048];

	if (!fp) {
		if (len_out)
			*len_out = 0ULL;
		return 0U;
	}
	for (;;) {
		size_t nr = fread(buf, 1, sizeof(buf), fp);
		if (nr == 0U)
			break;
		uint32_t chunk_crc = zc_crc32_ieee(buf, nr);
		h = (h ^ chunk_crc) * 16777619U;
		total += (uint64_t)nr;
	}
	fclose(fp);
	if (len_out)
		*len_out = total;
	return h;
}

static void compute_apply_fingerprint(char *out, size_t out_sz)
{
	uint64_t uci_len = 0ULL, oaf_len = 0ULL, db_len = 0ULL;
	uint32_t uci_crc = file_crc32_and_len(SQM_UCI_PATH, &uci_len);
	uint32_t oaf_crc = file_crc32_and_len(ZTE_CUSTOM_OAF_DEFAULT_PATH, &oaf_len);
	uint32_t db_crc = file_crc32_and_len(ZTE_OAF_DB_DEFAULT_PATH, &db_len);
	int tz_min = local_tz_offset_minutes(NULL);
	struct zte_npu_wan_ports_req wreq;
	memset(&wreq, 0, sizeof(wreq));
	zc_collect_wan_phys_ports(&wreq);
	uint32_t wan_crc = zc_crc32_ieee((const uint8_t *)&wreq, sizeof(wreq));

	snprintf(out, out_sz, "%08x:%llu:%08x:%llu:%08x:%llu:%d:%08x",
		 (unsigned int)uci_crc, (unsigned long long)uci_len,
		 (unsigned int)oaf_crc, (unsigned long long)oaf_len,
		 (unsigned int)db_crc, (unsigned long long)db_len,
		 tz_min, (unsigned int)wan_crc);
}

static void write_apply_stamp(const char *fp_str)
{
	char rel[384], dir_rel[384], tmp[432];
	const char *path = zc_rel_path(SQM_APPLY_STAMP_PATH, rel, sizeof(rel));
	uint64_t now_ns = zc_mono_ns();

	(void)mkdir(zc_rel_path("/var/run", dir_rel, sizeof(dir_rel)), 0755);
	int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
	if (tn <= 0 || (size_t)tn >= sizeof(tmp))
		return;
	FILE *wf = fopen(tmp, "wb");
	if (!wf)
		return;
	fprintf(wf, "%llu %s\n", (unsigned long long)now_ns, fp_str);
	if (fclose(wf) == 0)
		(void)rename(tmp, path);
	else
		(void)unlink(tmp);
}

static bool check_apply_stamp_dedup(const char *fp_str)
{
	char rel[384], line[256];
	FILE *rf = fopen(zc_rel_path(SQM_APPLY_STAMP_PATH, rel, sizeof(rel)), "rb");
	if (!rf)
		return false;
	bool matched = false;
	if (fgets(line, sizeof(line), rf)) {
		char *sp = strchr(line, ' ');
		if (sp) {
			*sp = '\0';
			char *fp = sp + 1;
			size_t fl = strlen(fp);
			while (fl > 0 && (fp[fl - 1] == '\n' || fp[fl - 1] == '\r'))
				fp[--fl] = '\0';
			char *end = NULL;
			unsigned long long stamp_ns = strtoull(line, &end, 10);
			uint64_t now_ns = zc_mono_ns();
			if (end && *end == '\0' && now_ns >= (uint64_t)stamp_ns &&
			    (now_ns - (uint64_t)stamp_ns) < 3500000000ULL &&
			    strcmp(fp, fp_str) == 0) {
				matched = true;
			}
		}
	}
	fclose(rf);
	return matched;
}

static void notify_procd_sqm_reload(void)
{
	if (!zc_root_prefix()[0] && access("/etc/init.d/sqm-npu", X_OK) == 0) {
		char *av[] = { "/etc/init.d/sqm-npu", "reload", NULL };
		struct zc_buf dummy;
		zc_buf_init(&dummy, 64);
		setenv("SQM_NPU_SKIP_APPLY", "1", 1);
		(void)zc_exec_capture(av, &dummy);
		unsetenv("SQM_NPU_SKIP_APPLY");
		zc_buf_free(&dummy);
	}
}

static uint8_t parse_u8_mask_str(const char *s, uint8_t fallback)
{
	char *end = NULL;
	unsigned long v;

	if (!s || !*s)
		return fallback;
	while (*s == ' ' || *s == '\t')
		s++;
	if (!*s)
		return fallback;
	errno = 0;
	v = strtoul(s, &end, 0);
	if (errno != 0 || !end || end == s)
		return fallback;
	while (*end == ' ' || *end == '\t')
		end++;
	if (*end != '\0' || v > 255UL)
		return fallback;
	return (uint8_t)v;
}

static uint8_t resolve_strict_mask_uci(const struct zc_uci_sec *wan, bool is_smart)
{
	const char *sm;
	uint8_t mask;

	if (!is_smart || !wan)
		return 0U;
	sm = zc_uci_get(wan, "strict_mask", NULL);
	if (sm && *sm) {
		mask = parse_u8_mask_str(sm, 0U);
		if (mask != 0U)
			return mask;
	}
	return zc_uci_get_bool(wan, "strict_q0", false) ? 0x01U : 0U;
}

static void parse_q_caps_pct_uci(const struct zc_uci_sec *wan, uint32_t out_pct[8])
{
	const char *raw;
	uint32_t q0;

	memset(out_pct, 0, sizeof(uint32_t) * 8U);
	if (!wan)
		return;
	q0 = zc_uci_get_u32(wan, "q0_cap_percent", 25U);
	if (q0 > 100U)
		q0 = 100U;
	out_pct[0] = q0;

	raw = zc_uci_get(wan, "wan_q_caps_pct", "");
	if (raw && *raw) {
		char buf[128], *save = NULL;
		int idx = 0;

		snprintf(buf, sizeof(buf), "%s", raw);
		for (char *t = strtok_r(buf, " \t,;", &save);
		     t && idx < 8;
		     t = strtok_r(NULL, " \t,;", &save), idx++) {
			uint32_t pv = 0U;

			if (zc_parse_u32_strict(t, 0U, 100U, &pv))
				out_pct[idx] = pv;
		}
	}
}

static void parse_pon_wrr_weights_uci(const char *s, uint8_t sp_mask, uint32_t out_w[8])
{
	static const uint32_t def_w[8] = { 64, 64, 64, 32, 16, 16, 8, 4 };
	char buf[128], *save = NULL;
	int idx = 0;

	for (int q = 0; q < 8; q++)
		out_w[q] = (sp_mask & (1U << q)) ? 0U : def_w[q];
	if (s && *s) {
		snprintf(buf, sizeof(buf), "%s", s);
		for (char *t = strtok_r(buf, " \t,;", &save);
		     t && idx < 8;
		     t = strtok_r(NULL, " \t,;", &save), idx++) {
			uint32_t wv = 0U;

			if (zc_parse_u32_strict(t, 0U, 127U, &wv))
				out_w[idx] = wv;
		}
	}
	/* FG-SQM6-25: enforce disjoint SP/WRR covering all 8 T-CONT queues */
	for (int q = 0; q < 8; q++) {
		if (sp_mask & (1U << q))
			out_w[q] = 0U;
		else if (out_w[q] == 0U)
			out_w[q] = 1U;
		else if (out_w[q] > 127U)
			out_w[q] = 127U;
	}
}

static void clear_wan_dl_pipe_quiet(void)
{
	struct zte_npu_qos_op_req op;

	memset(&op, 0, sizeof(op));
	op.version = ZTE_NPU_CTL_VERSION;
	op.op = ZTE_NPU_QOS_OP_WAN_DL_PIPE_SET;
	op.queue = ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE;
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
}

static void encode_pon_secsch_op(uint8_t sp_qmask, const uint32_t q_w[8],
				 struct zte_npu_qos_op_req *op)
{
	uint32_t m[4] = { 0U, 0U, 0U, 0U };

	op->weights[0] = 0x100U;
	op->weights[1] = 0x100U;
	op->weights[2] = 0x100U;
	op->weights[3] = 0x100U;

	if (sp_qmask == 0xffU) {
		op->cap_raw = 0x000000ffU;
		op->strict_mask = 0x01U;
		return;
	}
	if (sp_qmask == 0x00U) {
		op->cap_raw = 0xc0300c03U;
		op->strict_mask = 0x00U;
		for (int s = 0; s < 4; s++) {
			uint32_t wsum = q_w[s * 2] + q_w[s * 2 + 1];
			op->weights[s] = wsum ? wsum : 1U;
		}
		return;
	}

	/* Mount SP queues on stage-2 secsch 0 and partition WRR queues across secsch 1..3 */
	m[0] = sp_qmask;
	op->strict_mask = 0x01U;

	int wrr_q[8];
	int k = 0;
	for (int q = 0; q < 8; q++) {
		if (!(sp_qmask & (1U << q)))
			wrr_q[k++] = q;
	}
	int n_grp = (k < 3) ? k : 3;
	for (int g = 0; g < n_grp; g++) {
		int start = (g * k) / n_grp;
		int end = ((g + 1) * k) / n_grp;
		uint32_t wsum = 0U;

		for (int i = start; i < end; i++) {
			m[1 + g] |= (1U << wrr_q[i]);
			wsum += q_w[wrr_q[i]];
		}
		op->weights[1 + g] = wsum ? wsum : 1U;
	}
	op->cap_raw = m[0] | (m[1] << 8) | (m[2] << 16) | (m[3] << 24);
}

static void reset_pon_secsch_quiet(const char *ifn)
{
	struct zte_npu_qos_op_req op;

	memset(&op, 0, sizeof(op));
	op.version = ZTE_NPU_CTL_VERSION;
	op.op = ZTE_NPU_QOS_OP_SECSCH_SET;
	op.cap_raw = 0x000000ffU;
	op.strict_mask = 0U;
	op.weights[0] = 0x100U;
	op.weights[1] = 0x100U;
	op.weights[2] = 0x100U;
	op.weights[3] = 0x100U;
	snprintf(op.ifname, sizeof(op.ifname), "%.15s", (ifn && *ifn) ? ifn : "pon");
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
}

static int cmd_stop_policy(void)
{
	char rel_args[384], rel_st[384], rel_gf[384], rel_gs[384], rel_hf[384], rel_sp[384];

	/* Hold hist lock across final flush + flag unlink to eliminate stop race */
	int hlock = sqm_hist_lock_acquire();
	(void)cmd_hist_flush(true, false, false);
	(void)unlink(zc_rel_path(SQM_HIST_FLAG_PATH, rel_hf, sizeof(rel_hf)));
	sqm_hist_lock_release(hlock);

	(void)unlink(zc_rel_path(AUTORATE_ARGS_PATH, rel_args, sizeof(rel_args)));
	(void)unlink(zc_rel_path(AUTORATE_STATE_PATH, rel_st, sizeof(rel_st)));
	(void)unlink(zc_rel_path(MAC_GUARD_FLAG_PATH, rel_gf, sizeof(rel_gf)));
	(void)unlink(zc_rel_path(MAC_GUARD_STATE_PATH, rel_gs, sizeof(rel_gs)));
	(void)unlink(zc_rel_path(SQM_APPLY_STAMP_PATH, rel_sp, sizeof(rel_sp)));
	sync_dnsmasq_sets(false, NULL);

	if (zc_root_prefix()[0] || access("/usr/sbin/nft", X_OK) == 0) {
		const char *del_nft = "table inet zte_sqm\ndelete table inet zte_sqm\n";
		char *nav[] = { "/usr/sbin/nft", "-f", "-", NULL };
		(void)zc_exec_pipe_stdin(nav, del_nft, strlen(del_nft));
	}

	{
		static const char stop_cmd[] =
			"mac-policy clear\nflow-cap clear\ndomain clear\nsig clear\nenable 0\n";
		(void)zc_npu_sqm_cmd(stop_cmd, sizeof(stop_cmd) - 1U);
	}

	clear_wan_dl_pipe_quiet();
	reset_pon_secsch_quiet("pon");

	struct zte_npu_qos_status *qst = calloc(1, sizeof(*qst));
	if (qst) {
		qst->version = ZTE_NPU_CTL_VERSION;
		if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qst, false) == 0 &&
		    (qst->flags & (ZTE_NPU_QOS_F_SQM_ENABLED | ZTE_NPU_QOS_F_QUEUE_SPLIT))) {
			for (uint32_t i = 0; i < qst->shaper_count && i < ZTE_NPU_QOS_MAX_SHAPERS; i++) {
				if (qst->shapers[i].queue == ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE)
					continue;
				struct zte_npu_qos_op_req op = {
					.version = ZTE_NPU_CTL_VERSION,
					.op = ZTE_NPU_QOS_OP_CLEAR_SHAPER,
					.queue = qst->shapers[i].queue,
				};
				snprintf(op.ifname, sizeof(op.ifname), "%s", qst->shapers[i].ifname);
				(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
			}
			for (uint32_t i = 0; i < qst->sched_count && i < ZTE_NPU_QOS_MAX_SCHEDS; i++) {
				struct zte_npu_qos_op_req op = {
					.version = ZTE_NPU_CTL_VERSION,
					.op = ZTE_NPU_QOS_OP_CLEAR_SCHED,
				};
				snprintf(op.ifname, sizeof(op.ifname), "%s", qst->scheds[i].ifname);
				(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
			}
		}
		free(qst);
	}

	struct zte_npu_qos_op_req fl = {
		.version = ZTE_NPU_CTL_VERSION,
		.op = ZTE_NPU_QOS_OP_SET_FLAGS,
		.flags_mask = ZTE_NPU_QOS_F_SQM_ENABLED | ZTE_NPU_QOS_F_POLICE_ENABLED |
			      ZTE_NPU_QOS_F_QUEUE_SPLIT,
		.flags_val = 0U,
	};
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);

	struct zc_uci_doc doc;
	bool have_doc = (zc_uci_load(SQM_UCI_PATH, &doc) == 0);
	(void)reconcile_orphan_mac_policers(have_doc ? &doc : NULL, NULL, 0);
	if (have_doc)
		zc_uci_free(&doc);
	return 0;
}

/*
 * The kernel refuses a scheduler whose registers no longer hold what it wrote
 * (-ESTALE), and every later write to it (-EUCLEAN) until it is cleared.
 */
static int set_sched_retry(const struct zte_npu_qos_op_req *req)
{
	struct zte_npu_qos_op_req op = *req;
	int rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);

	if (rc != -ESTALE && rc != -EUCLEAN)
		return rc;
	fprintf(stderr, "sqm-npu-ctl: sched %s: %s, clearing it and trying again\n",
		req->ifname, strerror(-rc));
	memset(&op, 0, sizeof(op));
	op.version = ZTE_NPU_CTL_VERSION;
	op.op = ZTE_NPU_QOS_OP_CLEAR_SCHED;
	memcpy(op.ifname, req->ifname, sizeof(op.ifname));
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
	op = *req;
	return zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
}

/*
 * cmd_stop_policy() leaves the shapers alone while the SQM flags are off. An
 * apply that fails before it sets the flags has to take back what it staged.
 */
static void clear_staged_qos(const char *ifn, uint32_t first_queue)
{
	struct zte_npu_qos_op_req op;

	for (uint32_t q = first_queue; q <= 9U; q++) {
		memset(&op, 0, sizeof(op));
		op.version = ZTE_NPU_CTL_VERSION;
		op.op = (q <= 8U) ? ZTE_NPU_QOS_OP_CLEAR_SHAPER :
				    ZTE_NPU_QOS_OP_CLEAR_SCHED;
		op.queue = (q <= 8U) ? (uint8_t)q : 0U;
		snprintf(op.ifname, sizeof(op.ifname), "%.15s", ifn);
		(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
	}
}

static int cmd_apply_policy(bool write_stamp, bool allow_dedup)
{
	struct zc_uci_doc doc;
	int err = 0;
	char fp_str[128] = "";

	if (write_stamp || allow_dedup)
		compute_apply_fingerprint(fp_str, sizeof(fp_str));
	if (allow_dedup && fp_str[0] && check_apply_stamp_dedup(fp_str))
		return 0;

	if (zc_uci_load(SQM_UCI_PATH, &doc) < 0)
		return cmd_stop_policy();

	const struct zc_uci_sec *wan = zc_uci_find_named(&doc, "wan", "wan");
	bool en_oaf = true, en_cust = true;
	sqm_resolve_oaf_mode(wan, &en_oaf, &en_cust);
	sqm_sync_oaf_icons(en_oaf);
	if (!wan || !zc_uci_get_bool(wan, "enabled", false)) {
		(void)cmd_stop_policy();
		reapply_saved_host_limits(&doc);
		zc_uci_free(&doc);
		if (write_stamp && fp_str[0])
			write_apply_stamp(fp_str);
		return 0;
	}

	struct zte_npu_wan_ports_req wreq;
	zc_collect_wan_phys_ports(&wreq);
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS, &wreq, true);

	const char *cfg_wan = zc_uci_get(wan, "wan_ifname", "");
	char wan_l3[16] = "", wan_phys[16] = "";
	if (cfg_wan && *cfg_wan && strcmp(cfg_wan, "auto") != 0) {
		if (!zc_valid_ifname(cfg_wan)) {
			fprintf(stderr, "sqm-npu-ctl: invalid wan_ifname '%s', falling back to auto\n",
				cfg_wan);
			cfg_wan = "auto";
		}
	}
	if (cfg_wan && *cfg_wan && strcmp(cfg_wan, "auto") != 0) {
		snprintf(wan_l3, sizeof(wan_l3), "%.15s", cfg_wan);
		snprintf(wan_phys, sizeof(wan_phys), "%.15s", cfg_wan);
		char *dot = strchr(wan_phys, '.');
		if (dot)
			*dot = '\0';
		if (strncmp(wan_phys, "pppoe-", 6) == 0 && wreq.count > 0 &&
		    zc_valid_ifname(wreq.ifnames[0]))
			snprintf(wan_phys, sizeof(wan_phys), "%.15s", wreq.ifnames[0]);
	} else if (wreq.count > 0 && zc_valid_ifname(wreq.ifnames[0])) {
		snprintf(wan_phys, sizeof(wan_phys), "%.15s", wreq.ifnames[0]);
		snprintf(wan_l3, sizeof(wan_l3), "%.15s", wreq.ifnames[0]);
	} else {
		snprintf(wan_phys, sizeof(wan_phys), "wan");
		snprintf(wan_l3, sizeof(wan_l3), "auto");
	}

	uint32_t upload = zc_uci_get_u32(wan, "upload", 0);
	uint32_t download = zc_uci_get_u32(wan, "download", 0);
	uint32_t weights[8];
	(void)parse_weights_str(zc_uci_get(wan, "wan_weights", NULL), weights);

	/* Build OAF rule bundle first to evaluate strict dual gating (enabled && profile!=balanced && total_oaf_rules > 0) */
	bool profile_balanced = sqm_uci_profile_is_balanced(wan);

	struct zc_buf oaf_cmd, dns_buf;
	struct zc_oaf_load_stats oaf_st;
	struct zc_oaf_catalog oaf_cat;
	memset(&oaf_st, 0, sizeof(oaf_st));
	memset(&oaf_cat, 0, sizeof(oaf_cat));
	zc_buf_init(&oaf_cmd, 4096);
	zc_buf_init(&dns_buf, 4096);
	if (profile_balanced) {
		zc_buf_puts(&oaf_cmd, "oaf begin\noaf commit\n");
	} else {
		int oaf_rc = zc_oaf_build_sqm_cmds(NULL, en_oaf, NULL, en_cust,
						   &oaf_cmd, &dns_buf, &oaf_st, &oaf_cat);
		if (oaf_rc < 0) {
			fprintf(stderr,
				"sqm-npu-ctl: OAF rule build failed (%s)\n",
				strerror(-oaf_rc));
			if (oaf_cmd.data)
				zc_secure_zero(oaf_cmd.data, oaf_cmd.len);
			zc_buf_free(&oaf_cmd);
			zc_buf_free(&dns_buf);
			zc_oaf_catalog_free(&oaf_cat);
			zc_uci_free(&doc);
			return 1;
		}
	}

	uint32_t total_oaf_rules = oaf_st.db_domains + oaf_st.db_sigs +
				   oaf_st.custom_domains + oaf_st.custom_sigs;
	bool is_smart = (!profile_balanced && total_oaf_rules > 0U);
	uint8_t strict_mask = resolve_strict_mask_uci(wan, is_smart);
	bool en_dns = is_smart && zc_uci_get_bool(wan, "enable_dns_sets", true);
	const char *dl_pipe_cfg = zc_uci_get(wan, "dl_pipe_mode", "plcr");
	bool dl_use_plcr = (!dl_pipe_cfg || strcmp(dl_pipe_cfg, "ssch") != 0);
	bool ecn_ce_mark = zc_uci_get_bool(wan, "ecn_ce_mark", true);
	uint32_t ecn_cir_pct = zc_uci_get_u32(wan, "ecn_cir_pct", 85U);
	if (ecn_cir_pct < 50U)
		ecn_cir_pct = 50U;
	if (ecn_cir_pct > 100U)
		ecn_cir_pct = 100U;
	uint32_t pcq_up_cir = zc_uci_get_u32(wan, "pcq_up_cir_kbps", 0U);
	uint32_t pcq_up_pir = zc_uci_get_u32(wan, "pcq_up_pir_kbps", 0U);
	uint32_t pcq_dn_cir = zc_uci_get_u32(wan, "pcq_down_cir_kbps", 0U);
	uint32_t pcq_dn_pir = zc_uci_get_u32(wan, "pcq_down_pir_kbps", 0U);
	uint32_t q_caps_pct[8];
	parse_q_caps_pct_uci(wan, q_caps_pct);

	uint32_t ds_bt_mode_cfg = parse_ds_bt_mode_str(zc_uci_get(wan, "ds_bt_mode", "auto"));
	uint32_t ds_bt_mode = is_smart ? ds_bt_mode_cfg : 0U;
	uint32_t ds_bt_pct = zc_uci_get_u32(wan, "ds_bt_percent", 65U);
	uint32_t ds_bulk_pct = zc_uci_get_u32(wan, "ds_bulk_percent", 85U);
	if (ds_bt_pct < 10U)
		ds_bt_pct = 10U;
	if (ds_bt_pct > 95U)
		ds_bt_pct = 95U;
	if (ds_bulk_pct < 20U)
		ds_bulk_pct = 20U;
	if (ds_bulk_pct > 98U)
		ds_bulk_pct = 98U;

	uint32_t ds_bt_kbps = 0U, ds_bulk_kbps = 0U;
	if (is_smart && download > 0U && (ds_bt_mode == 1U || ds_bt_mode == 3U)) {
		ds_bt_kbps = (uint32_t)(((uint64_t)download * ds_bt_pct) / 100ULL);
		if (ds_bt_kbps > 0U && ds_bt_kbps < 64U)
			ds_bt_kbps = 64U;
		ds_bulk_kbps = (uint32_t)(((uint64_t)download * ds_bulk_pct) / 100ULL);
		if (ds_bulk_kbps > 0U && ds_bulk_kbps < 64U)
			ds_bulk_kbps = 64U;
	}

	uint32_t trust_dscp = is_smart ? zc_uci_get_u32(wan, "trust_dscp", 0U) : 0U;
	if (trust_dscp > 2U)
		trust_dscp = 2U;
	uint32_t wash_dscp_up = zc_uci_get_bool(wan, "wash_dscp_up", false) ? 1U : 0U;
	uint32_t wash_dscp_down = zc_uci_get_bool(wan, "wash_dscp_down", false) ? 1U : 0U;

	int rc = 0;

	char lan_ports[8][16];
	size_t n_lan = 0;
	collect_lan_shaper_ports(wan_phys, &wreq, lan_ports, &n_lan);

	/*
	 * Reconcile stale SQM shapers & schedulers on ports no longer serving as
	 * primary WAN or LAN (e.g. across PON <-> USB WAN failover/failback),
	 * and clear all schedulers when queue-splitting is inactive.
	 */
	{
		struct zte_npu_qos_status *qst_prev = calloc(1, sizeof(*qst_prev));
		if (qst_prev) {
			qst_prev->version = ZTE_NPU_CTL_VERSION;
			if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qst_prev, false) == 0) {
				bool prev_sqm = (qst_prev->flags &
					(ZTE_NPU_QOS_F_SQM_ENABLED | ZTE_NPU_QOS_F_QUEUE_SPLIT)) != 0U;
				if (prev_sqm) {
					for (uint32_t i = 0; i < qst_prev->shaper_count && i < ZTE_NPU_QOS_MAX_SHAPERS; i++) {
						const char *ifn = qst_prev->shapers[i].ifname;
						bool is_wan = wan_phys[0] && strcmp(ifn, wan_phys) == 0;
						bool is_lan = false;

						if (!ifn[0] || strcmp(ifn, "detached") == 0 ||
						    qst_prev->shapers[i].queue == ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE)
							continue;
						for (size_t j = 0; j < n_lan; j++) {
							if (strcmp(ifn, lan_ports[j]) == 0) {
								is_lan = true;
								break;
							}
						}
						if (is_wan || (!dl_use_plcr && is_lan && qst_prev->shapers[i].queue == 8U))
							continue;
						struct zte_npu_qos_op_req cop;
						memset(&cop, 0, sizeof(cop));
						cop.version = ZTE_NPU_CTL_VERSION;
						cop.op = ZTE_NPU_QOS_OP_CLEAR_SHAPER;
						cop.queue = qst_prev->shapers[i].queue;
						snprintf(cop.ifname, sizeof(cop.ifname), "%s", ifn);
						(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &cop, true);
					}
				}
				for (uint32_t i = 0; i < qst_prev->sched_count && i < ZTE_NPU_QOS_MAX_SCHEDS; i++) {
					const char *ifn = qst_prev->scheds[i].ifname;
					bool keep = false;

					if (!ifn[0] || strcmp(ifn, "detached") == 0)
						continue;
					if (is_smart) {
						if (wan_phys[0] && strcmp(ifn, wan_phys) == 0)
							keep = true;
						for (size_t j = 0; !keep && j < n_lan; j++) {
							if (strcmp(ifn, lan_ports[j]) == 0)
								keep = true;
						}
					}
					if (keep || (!prev_sqm && is_smart))
						continue;
					struct zte_npu_qos_op_req cop;
					memset(&cop, 0, sizeof(cop));
					cop.version = ZTE_NPU_CTL_VERSION;
					cop.op = ZTE_NPU_QOS_OP_CLEAR_SCHED;
					snprintf(cop.ifname, sizeof(cop.ifname), "%s", ifn);
					(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &cop, true);
				}
			}
			free(qst_prev);
		}
	}

	/* 1. Stage/configure WAN upload shaper, Q0..Q7 per-queue caps, USCH scheduler & PON SECSCH */
	if (wan_phys[0]) {
		struct zte_npu_qos_op_req op;

		memset(&op, 0, sizeof(op));
		op.version = ZTE_NPU_CTL_VERSION;
		snprintf(op.ifname, sizeof(op.ifname), "%s", wan_phys);
		op.queue = 8U;
		if (upload > 0) {
			op.op = ZTE_NPU_QOS_OP_SET_SHAPER;
			op.rate_kbps = upload;
			rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
			if (rc < 0) {
				fprintf(stderr, "sqm-npu-ctl: wan shaper %s (%u kbps) failed: %s\n",
					wan_phys, upload, strerror(-rc));
				err = 1;
			}

			for (uint32_t q = 0; err == 0 && q < 8U; q++) {
				uint32_t q_kbps = (uint32_t)(((uint64_t)upload *
							      (uint64_t)q_caps_pct[q]) / 100ULL);
				if (is_smart && q_caps_pct[q] > 0U && q_kbps >= 64U) {
					op.op = ZTE_NPU_QOS_OP_SET_SHAPER;
					op.queue = (uint8_t)q;
					op.rate_kbps = q_kbps;
					rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
					if (rc < 0) {
						fprintf(stderr, "sqm-npu-ctl: wan q%u cap %s (%u kbps) failed: %s\n",
							q, wan_phys, q_kbps, strerror(-rc));
						err = 1;
					}
				} else {
					op.op = ZTE_NPU_QOS_OP_CLEAR_SHAPER;
					op.queue = (uint8_t)q;
					op.rate_kbps = 0U;
					(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
				}
			}
		} else {
			op.op = ZTE_NPU_QOS_OP_CLEAR_SHAPER;
			(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
			for (uint32_t q = 0; q < 8U; q++) {
				op.queue = (uint8_t)q;
				(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
			}
		}

		if (err == 0) {
			memset(&op, 0, sizeof(op));
			op.version = ZTE_NPU_CTL_VERSION;
			snprintf(op.ifname, sizeof(op.ifname), "%s", wan_phys);
			if (is_smart) {
				op.op = ZTE_NPU_QOS_OP_SET_SCHED;
				op.strict_queue = (strict_mask & 1U) ? 0U : 8U;
				op.strict_mask = strict_mask;
				op.pipe_flags = ZTE_NPU_QOS_PIPE_F_USE_STRICT_MASK;
				for (int q = 0; q < 8; q++)
					op.weights[q] = weights[q];
				rc = set_sched_retry(&op);
				if (rc < 0) {
					fprintf(stderr, "sqm-npu-ctl: wan sched %s failed: %s\n",
						wan_phys, strerror(-rc));
					err = 1;
				}
			} else {
				op.op = ZTE_NPU_QOS_OP_CLEAR_SCHED;
				(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
			}
		}

		if (err == 0) {
			if (is_smart && strcmp(wan_phys, "pon") == 0 &&
			    zc_uci_get_bool(wan, "pon_secsch_enable", false)) {
				uint8_t sp_m = parse_u8_mask_str(
					zc_uci_get(wan, "pon_sp_qmask", "0x03"), 0x03U);
				uint32_t q_w[8];

				parse_pon_wrr_weights_uci(
					zc_uci_get(wan, "pon_wrr_weights", NULL),
					sp_m, q_w);
				memset(&op, 0, sizeof(op));
				op.version = ZTE_NPU_CTL_VERSION;
				op.op = ZTE_NPU_QOS_OP_SECSCH_SET;
				snprintf(op.ifname, sizeof(op.ifname), "%s", wan_phys);
				encode_pon_secsch_op(sp_m, q_w, &op);
				/* Ignore -EOPNOTSUPP gracefully when PON USCH is absent/unprepared */
				rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
				if (rc < 0 && rc != -EOPNOTSUPP) {
					fprintf(stderr, "sqm-npu-ctl: pon secsch %s failed: %s\n",
						wan_phys, strerror(-rc));
					err = 1;
				}
			} else {
				reset_pon_secsch_quiet("pon");
			}
		}
	}

	/* 2. Configure LAN schedulers (WAN-DL PLCR 4095 / legacy LAN SSCH applied right after SQM enable) */
	for (size_t i = 0; err == 0 && i < n_lan; i++) {
		struct zte_npu_qos_op_req op;
		memset(&op, 0, sizeof(op));
		op.version = ZTE_NPU_CTL_VERSION;
		snprintf(op.ifname, sizeof(op.ifname), "%.15s", lan_ports[i]);
		if (is_smart) {
			op.op = ZTE_NPU_QOS_OP_SET_SCHED;
			op.strict_queue = (strict_mask & 1U) ? 0U : 8U;
			op.strict_mask = strict_mask;
			op.pipe_flags = ZTE_NPU_QOS_PIPE_F_USE_STRICT_MASK;
			for (int q = 0; q < 8; q++)
				op.weights[q] = weights[q];
			rc = set_sched_retry(&op);
			if (rc < 0) {
				fprintf(stderr, "sqm-npu-ctl: lan sched %s failed: %s\n",
					lan_ports[i], strerror(-rc));
				err = 1;
				break;
			}
		} else {
			op.op = ZTE_NPU_QOS_OP_CLEAR_SCHED;
			(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &op, true);
		}
	}

	/* 3. Stage OAF rules, whitelist & MAC time-window rules into kernel BEFORE enabling nf_sqm */
	struct tm lt;
	int tz_min = local_tz_offset_minutes(&lt);
	struct parsed_mac_pol pols[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	size_t npol = collect_uci_mac_policies(&doc, lt.tm_wday,
					       lt.tm_hour * 60 + lt.tm_min,
					       pols, ZTE_NPU_SQM_MAX_MPOL_BATCH);
	struct eff_mac_pol eff[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	bool has_block = false;
	size_t neff = dedup_effective_mac_policies(pols, npol, eff, &has_block);

	struct zc_buf kcmd;
	zc_buf_init(&kcmd, 8192);

	if (err == 0) {
		const char *safe_wan_l3 = (wan_l3[0] && (strcmp(wan_l3, "auto") == 0 ||
					   zc_valid_ifname(wan_l3))) ? wan_l3 : "auto";
		zc_buf_printf(&kcmd,
			      "config wan_dev=%s enabled=0 bw_up_kbps=%u bw_down_kbps=%u tz_offset_min=%d "
			      "ds_bt_mode=%u ds_bt_rate_kbps=%u ds_bulk_rate_kbps=%u "
			      "trust_dscp=%u wash_dscp_up=%u wash_dscp_down=%u "
			      "pcq_up_cir_kbps=%u pcq_up_pir_kbps=%u "
			      "pcq_down_cir_kbps=%u pcq_down_pir_kbps=%u\n"
			      "whitelist clear\nmac-policy clear\n",
			      safe_wan_l3, upload, download, tz_min,
			      ds_bt_mode, ds_bt_kbps, ds_bulk_kbps,
			      trust_dscp, wash_dscp_up, wash_dscp_down,
			      pcq_up_cir, pcq_up_pir, pcq_dn_cir, pcq_dn_pir);

		for (const struct zc_uci_opt *o = wan->opts; o; o = o->next) {
			if (!strcmp(o->key, "whitelist_ip") && o->val && *o->val) {
				if (!zc_valid_ip_or_cidr(o->val, true)) {
					fprintf(stderr,
						"sqm-npu-ctl: skipping invalid whitelist_ip '%s'\n",
						o->val);
					continue;
				}
				zc_buf_printf(&kcmd, "whitelist add %s\n", o->val);
			}
		}

		for (size_t i = 0; i < npol; i++)
			emit_kernel_mac_policy_line(&kcmd, &pols[i]);
		if (is_smart)
			emit_kernel_app_limits(&doc, &kcmd);
		else
			zc_buf_puts(&kcmd, "flow-cap clear-l7\n");

		if (oaf_cmd.len > 0)
			zc_buf_putn(&kcmd, oaf_cmd.data, oaf_cmd.len);

		if (kcmd.oom) {
			fprintf(stderr, "sqm-npu-ctl: kernel sqm command buffer OOM\n");
			err = 1;
		} else {
			rc = zc_npu_sqm_cmd(kcmd.data, kcmd.len);
			if (rc < 0) {
				(void)zc_npu_sqm_cmd("oaf abort\n", 10U);
				fprintf(stderr, "sqm-npu-ctl: kernel sqm config failed: %s\n",
					strerror(-rc));
				err = 1;
			} else {
				if (!profile_balanced)
					zc_oaf_catalog_save_tmpfs(&oaf_cat);
				else
					sqm_refresh_tmpfs_catalog_quiet(wan);
			}
		}
	}
	if (oaf_cmd.data)
		zc_secure_zero(oaf_cmd.data, oaf_cmd.len);
	zc_buf_free(&oaf_cmd);
	zc_oaf_catalog_free(&oaf_cat);
	if (kcmd.data)
		zc_secure_zero(kcmd.data, kcmd.len);
	zc_buf_free(&kcmd);

	/* 4. Single-transaction atomic `nft -f -` (table + MAC/IP sets in ONE netlink batch) */
	char rel_gf[384], rel_hf[384], rel_dir[384];
	const char *gf_path = zc_rel_path(MAC_GUARD_FLAG_PATH, rel_gf, sizeof(rel_gf));
	const char *hf_path = zc_rel_path(SQM_HIST_FLAG_PATH, rel_hf, sizeof(rel_hf));
	(void)mkdir(zc_rel_path("/var/run", rel_dir, sizeof(rel_dir)), 0755);

	bool hist_enabled = true;
	uint32_t hist_flush_min = 360U, hist_retain_days = 30U;
	sqm_hist_load_uci_cfg(&doc, &hist_enabled, &hist_flush_min, &hist_retain_days);

	if (err == 0 && (is_smart || has_block || npol > 0U)) {
		struct arp_entry *arps = has_block ? calloc(128, sizeof(*arps)) : NULL;
		size_t narp = arps ? load_arp_table(arps, 128) : 0U;
		struct lease_entry *leases = has_block ? calloc(128, sizeof(*leases)) : NULL;
		size_t nlease = leases ? load_dhcp_leases(leases, 128) : 0U;
		struct arp_entry *neigh6 = has_block ? calloc(128, sizeof(*neigh6)) : NULL;
		size_t nneigh6 = neigh6 ? load_ipv6_neigh(neigh6, 128) : 0U;
		uint64_t nh_sum = 0ULL, nh_xor = 0ULL;
		if (has_block)
			compute_blocked_neigh_sig(eff, neff, arps, narp, leases, nlease,
						  neigh6, nneigh6, &nh_sum, &nh_xor);

		struct zc_buf nb;
		zc_buf_init(&nb, 4096);
		build_nft_table(&doc, wan, is_smart, eff, neff,
				arps, narp, leases, nlease, neigh6, nneigh6, &nb);
		if (nb.oom) {
			fprintf(stderr, "sqm-npu-ctl: nft buffer OOM\n");
			err = 1;
		} else if (zc_root_prefix()[0] || access("/usr/sbin/nft", X_OK) == 0) {
			char *nav[] = { "/usr/sbin/nft", "-f", "-", NULL };
			rc = zc_exec_pipe_stdin(nav, nb.data, nb.len);
			if (rc < 0) {
				fprintf(stderr, "sqm-npu-ctl: nft apply failed: %s\n",
					strerror(-rc));
				err = 1;
			}
		}
		zc_buf_free(&nb);

		if (err == 0) {
			struct zc_buf sig_buf;
			zc_buf_init(&sig_buf, 512);
			build_mac_guard_sig(&sig_buf, true, is_smart, tz_min,
					    nh_sum, nh_xor, eff, neff, pols, npol);
			save_mac_guard_sig_file(&sig_buf);
			zc_buf_free(&sig_buf);
		}

		free(arps);
		free(leases);
		free(neigh6);
	} else if (err == 0) {
		(void)unlink(gf_path);
		if (zc_root_prefix()[0] || access("/usr/sbin/nft", X_OK) == 0) {
			const char *del_nft = "table inet zte_sqm\ndelete table inet zte_sqm\n";
			char *nav[] = { "/usr/sbin/nft", "-f", "-", NULL };
			(void)zc_exec_pipe_stdin(nav, del_nft, strlen(del_nft));
		}
	}

	/* 5. Activate NPU hardware SQM + PLCR-4K + conditional QUEUE_SPLIT and nf_sqm enabled=1 */
	if (err == 0) {
		struct zte_npu_qos_op_req fl = {
			.version = ZTE_NPU_CTL_VERSION,
			.op = ZTE_NPU_QOS_OP_SET_FLAGS,
			.flags_mask = ZTE_NPU_QOS_F_SQM_ENABLED | ZTE_NPU_QOS_F_POLICE_ENABLED |
				      ZTE_NPU_QOS_F_QUEUE_SPLIT,
			.flags_val = ZTE_NPU_QOS_F_SQM_ENABLED | ZTE_NPU_QOS_F_POLICE_ENABLED |
				     (is_smart ? ZTE_NPU_QOS_F_QUEUE_SPLIT : 0U),
		};
		rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
		if (rc < 0) {
			fprintf(stderr, "sqm-npu-ctl: enable qos flags failed: %s\n", strerror(-rc));
			err = 1;
		} else {
			/* 5b. Configure WAN-DL L4S PLCR 4095 pipe (or legacy LAN SSCH fallback) once SQM is active */
			if (dl_use_plcr && download > 0U) {
				struct zte_npu_qos_op_req pop;
				uint32_t cir_k = ecn_ce_mark ?
					(uint32_t)(((uint64_t)download * (uint64_t)ecn_cir_pct) / 100ULL) :
					download;
				if (cir_k < 64U)
					cir_k = download < 64U ? download : 64U;
				memset(&pop, 0, sizeof(pop));
				pop.version = ZTE_NPU_CTL_VERSION;
				pop.op = ZTE_NPU_QOS_OP_WAN_DL_PIPE_SET;
				pop.queue = ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE;
				pop.rate_kbps = download;
				pop.cir_kbps = cir_k;
				pop.pipe_flags = ecn_ce_mark ? ZTE_NPU_QOS_PIPE_F_ECN_MARK : 0U;
				rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &pop, true);
				if (rc == -EINVAL || rc == -EOPNOTSUPP) {
					/* Graceful fallback to legacy LAN SSCH on older kernels */
					dl_use_plcr = false;
				} else if (rc < 0) {
					fprintf(stderr, "sqm-npu-ctl: wan_dl_pipe (%u/%u kbps) failed: %s\n",
						cir_k, download, strerror(-rc));
					err = 1;
				}
			} else {
				clear_wan_dl_pipe_quiet();
			}

			for (size_t i = 0; err == 0 && i < n_lan; i++) {
				struct zte_npu_qos_op_req lop;
				memset(&lop, 0, sizeof(lop));
				lop.version = ZTE_NPU_CTL_VERSION;
				snprintf(lop.ifname, sizeof(lop.ifname), "%.15s", lan_ports[i]);
				lop.queue = 8U;
				if (!dl_use_plcr && download > 0) {
					lop.op = ZTE_NPU_QOS_OP_SET_SHAPER;
					lop.rate_kbps = download;
					rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &lop, true);
					if (rc < 0) {
						fprintf(stderr, "sqm-npu-ctl: lan shaper %s (%u kbps) failed: %s\n",
							lan_ports[i], download, strerror(-rc));
						err = 1;
						break;
					}
				} else {
					lop.op = ZTE_NPU_QOS_OP_CLEAR_SHAPER;
					(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &lop, true);
				}
			}

			if (err == 0) {
				rc = zc_npu_sqm_cmd("enable 1\n", 9U);
				if (rc < 0) {
					fprintf(stderr, "sqm-npu-ctl: enable nf_sqm failed: %s\n", strerror(-rc));
					err = 1;
					fl.flags_val = 0U;
					(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
				}
			}
		}
	}

	/* 6. Re-apply persistent MAC host limits & MAC policers AFTER SQM activation */
	if (err == 0) {
		reapply_saved_host_limits(&doc);
		if (npol > 0U)
			(void)sync_mac_policy_collect_and_apply_policers(&doc, eff, neff);
		else
			(void)reconcile_orphan_mac_policers(&doc, NULL, 0);
	}

	if (err != 0) {
		/* Roll back cleanly into pass-through whenever apply fails midway */
		(void)cmd_stop_policy();
		if (wan_phys[0])
			clear_staged_qos(wan_phys, 0U);
		for (size_t i = 0; i < n_lan; i++)
			clear_staged_qos(lan_ports[i], 8U);
		reapply_saved_host_limits(&doc);
		zc_buf_free(&dns_buf);
		zc_uci_free(&doc);
		return err;
	}

	/* Decoupled dnsmasq nftset sync & runtime flags after atomic nft + SQM activation */
	sync_dnsmasq_sets(is_smart && en_dns, is_smart ? &dns_buf : NULL);
	if (npol > 0U) {
		FILE *gf = fopen(gf_path, "w");
		if (gf) {
			fprintf(gf, "%zu\n", npol);
			fclose(gf);
		}
	} else {
		(void)unlink(gf_path);
	}
	if (hist_enabled) {
		FILE *hf = fopen(hf_path, "w");
		if (hf) {
			fprintf(hf, "%u %u\n",
				(unsigned int)hist_flush_min,
				(unsigned int)hist_retain_days);
			fclose(hf);
		}
	} else {
		(void)unlink(hf_path);
	}
	zc_buf_free(&dns_buf);

	/* 7. Write autorate supervisor parameters if autorate is enabled */
	char rel_ar[384];
	const char *ar_path = zc_rel_path(AUTORATE_ARGS_PATH, rel_ar, sizeof(rel_ar));
	if (zc_uci_get_bool(wan, "autorate", false) && (upload > 0 || download > 0)) {
		char lan_csv[160] = "";
		for (size_t i = 0; i < n_lan; i++) {
			if (!zc_valid_ifname(lan_ports[i]))
				continue;
			if (lan_csv[0])
				strncat(lan_csv, ",", sizeof(lan_csv) - strlen(lan_csv) - 1U);
			strncat(lan_csv, lan_ports[i], sizeof(lan_csv) - strlen(lan_csv) - 1U);
		}
		const char *raw_refl = zc_uci_get(wan, "autorate_reflectors",
						  "223.5.5.5 119.29.29.29 114.114.114.114");
		char refl_work[256], refl_clean[256] = "";
		snprintf(refl_work, sizeof(refl_work), "%s", raw_refl ? raw_refl : "");
		char *rsave = NULL;
		size_t rcnt = 0U, rlen = 0U;
		for (char *rt = strtok_r(refl_work, " \t\r\n,;", &rsave);
		     rt && rcnt < 8U;
		     rt = strtok_r(NULL, " \t\r\n,;", &rsave)) {
			if (!zc_valid_ip_or_cidr(rt, false))
				continue;
			size_t tl = strlen(rt);
			if (rlen + (rcnt > 0U ? 1U : 0U) + tl + 1U >= sizeof(refl_clean))
				break;
			if (rcnt > 0U)
				refl_clean[rlen++] = ' ';
			memcpy(refl_clean + rlen, rt, tl);
			rlen += tl;
			refl_clean[rlen] = '\0';
			rcnt++;
		}
		if (rcnt == 0U)
			snprintf(refl_clean, sizeof(refl_clean),
				 "223.5.5.5 119.29.29.29 114.114.114.114");

		uint32_t min_pct = zc_uci_get_u32(wan, "autorate_min_pct", 35U);
		uint32_t max_pct = zc_uci_get_u32(wan, "autorate_max_pct", 105U);
		if (min_pct < 10U)
			min_pct = 10U;
		if (min_pct > 100U)
			min_pct = 100U;
		if (max_pct < 10U)
			max_pct = 10U;
		if (max_pct > 120U)
			max_pct = 120U;
		if (min_pct > max_pct)
			min_pct = max_pct;

		const char *safe_wan_phys = (wan_phys[0] &&
					     zc_valid_ifname(wan_phys)) ?
					    wan_phys : "none";
		uint32_t ar_q0_pct = is_smart ? q_caps_pct[0] : 0U;
		if (ar_q0_pct > 100U)
			ar_q0_pct = 100U;
		char ar_caps_csv[64] = "";
		size_t ar_caps_len = 0U;
		for (uint32_t q = 0; q < 8U; q++) {
			uint32_t pct = is_smart ? q_caps_pct[q] : 0U;
			if (pct > 100U)
				pct = 100U;
			int n = snprintf(ar_caps_csv + ar_caps_len,
					 sizeof(ar_caps_csv) - ar_caps_len,
					 "%s%u", q ? "," : "", pct);
			if (n < 0 || (size_t)n >= sizeof(ar_caps_csv) - ar_caps_len)
				break;
			ar_caps_len += (size_t)n;
		}
		/*
		 * Clear any stale state snapshot when (re)starting from no-args so
		 * status cannot expose old rates before the new daemon writes.
		 */
		if (access(ar_path, F_OK) != 0) {
			char rel_ar_st[384];

			(void)unlink(zc_rel_path(AUTORATE_STATE_PATH, rel_ar_st,
						 sizeof(rel_ar_st)));
		}
		FILE *af = fopen(ar_path, "w");
		if (af) {
			fprintf(af, "%s\n%s\n%u\n%u\n%s\n%u\n%u\n%u\n%u\n%u\n%u\n%u\n%u\n%u\n%u\n%u\n%s\n",
				safe_wan_phys,
				(download > 0 && lan_csv[0]) ? lan_csv : "none",
				upload, download,
				refl_clean,
				zc_uci_get_u32(wan, "autorate_inc_ms", 5U),
				zc_uci_get_u32(wan, "autorate_dec_ms", 12U),
				min_pct,
				max_pct,
				ds_bt_mode,
				ds_bt_pct,
				ds_bulk_pct,
				ar_q0_pct,
				dl_use_plcr ? 1U : 0U,
				ecn_ce_mark ? 1U : 0U,
				ecn_cir_pct,
				ar_caps_csv);
			fclose(af);
		}
	} else {
		char rel_ar_st[384];

		(void)unlink(ar_path);
		(void)unlink(zc_rel_path(AUTORATE_STATE_PATH, rel_ar_st,
					 sizeof(rel_ar_st)));
	}

	zc_uci_free(&doc);

	if (err == 0 && write_stamp && fp_str[0])
		write_apply_stamp(fp_str);
	return err;
}

static int cmd_set_weights(int argc, char **argv)
{
	uint32_t w[8];
	uint8_t strict_mask = 0U;
	bool has_strict = (argc == 11);
	bool have_uci_strict = false;

	if (argc < 10 || argc > 11) {
		fprintf(stderr, "Usage: sqm-npu-ctl set-weights W0..W7 [0..255|0x00..0xff]\n");
		return 2;
	}
	for (int i = 0; i < 8; i++) {
		if (!zc_parse_u32_strict(argv[2 + i], 1U, 262143U, &w[i])) {
			fprintf(stderr, "sqm-npu-ctl: invalid weight '%s'\n", argv[2 + i]);
			return 2;
		}
	}
	if (has_strict) {
		char *end = NULL;
		unsigned long v;

		if (!argv[10][0] || argv[10][0] == '-' || argv[10][0] == '+' ||
		    isspace((unsigned char)argv[10][0])) {
			fprintf(stderr, "sqm-npu-ctl: invalid strict mask '%s'\n", argv[10]);
			return 2;
		}
		errno = 0;
		v = strtoul(argv[10], &end, 0);
		if (errno != 0 || end == argv[10] || *end != '\0' || v > 255UL) {
			fprintf(stderr, "sqm-npu-ctl: invalid strict mask '%s'\n", argv[10]);
			return 2;
		}
		strict_mask = (uint8_t)v;
	} else {
		struct zc_uci_doc doc;
		if (zc_uci_load(SQM_UCI_PATH, &doc) == 0) {
			const struct zc_uci_sec *wan = zc_uci_find_named(&doc, "wan", "wan");
			if (wan && (zc_uci_get(wan, "strict_mask", NULL) != NULL ||
				    zc_uci_get(wan, "strict_q0", NULL) != NULL)) {
				strict_mask = resolve_strict_mask_uci(wan, true);
				have_uci_strict = true;
			}
			zc_uci_free(&doc);
		}
	}

	{
		char stamp_rel[384];
		(void)unlink(zc_rel_path(SQM_APPLY_STAMP_PATH, stamp_rel, sizeof(stamp_rel)));
	}

	if (!zc_root_prefix()[0] && access("/sbin/uci", X_OK) == 0) {
		char w_cmd[160], m_cmd[64];
		int nw = snprintf(w_cmd, sizeof(w_cmd),
				  "set sqm-npu.wan.wan_weights='%u %u %u %u %u %u %u %u'",
				  w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
		if (nw < 0 || (size_t)nw >= sizeof(w_cmd))
			return 1;
		if (has_strict) {
			int nm = snprintf(m_cmd, sizeof(m_cmd),
					  "set sqm-npu.wan.strict_mask='%u'",
					  (unsigned int)strict_mask);
			if (nm < 0 || (size_t)nm >= sizeof(m_cmd))
				return 1;
			const char *cmds[] = { w_cmd, m_cmd,
					       "delete sqm-npu.wan.strict_q0",
					       "commit sqm-npu" };
			(void)zc_uci_run_batch(cmds, 4);
		} else {
			const char *cmds[] = { w_cmd, "commit sqm-npu" };
			(void)zc_uci_run_batch(cmds, 2);
		}
	}

	struct zte_npu_qos_status *qst = calloc(1, sizeof(*qst));
	if (!qst)
		return 1;
	qst->version = ZTE_NPU_CTL_VERSION;
	if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qst, false) == 0) {
		for (uint32_t i = 0; i < qst->sched_count && i < ZTE_NPU_QOS_MAX_SCHEDS; i++) {
			struct zte_npu_qos_op_req op;
			memset(&op, 0, sizeof(op));
			op.version = ZTE_NPU_CTL_VERSION;
			op.op = ZTE_NPU_QOS_OP_SET_SCHED;
			int ni = snprintf(op.ifname, sizeof(op.ifname), "%s", qst->scheds[i].ifname);
			if (ni <= 0 || (size_t)ni >= sizeof(op.ifname))
				continue;
			if (has_strict || have_uci_strict) {
				op.strict_queue = (strict_mask == 0U) ? 8U :
					((strict_mask & (strict_mask - 1U)) == 0U ?
					 (uint8_t)__builtin_ctz(strict_mask) : 0xffU);
				op.strict_mask = strict_mask;
				op.pipe_flags = ZTE_NPU_QOS_PIPE_F_USE_STRICT_MASK;
			} else {
				op.strict_queue = qst->scheds[i].strict_queue;
				op.strict_mask = qst->scheds[i].strict_mask;
				op.pipe_flags = ZTE_NPU_QOS_PIPE_F_USE_STRICT_MASK;
			}
			memcpy(op.weights, w, sizeof(w));
			(void)set_sched_retry(&op);
		}
	}
	free(qst);
	return 0;
}

static int cmd_flow_limit(int argc, char **argv)
{
	char cmd[320];
	int n = 0;

	if (argc < 3)
		return 2;
	if (!strcmp(argv[2], "clear")) {
		struct zte_npu_sqm_snap_req *snap = calloc(1, sizeof(*snap));
		struct zte_npu_sqm_flow_cap_entry *fcaps = calloc(512U, sizeof(*fcaps));
		if (!snap || !fcaps) {
			free(snap);
			free(fcaps);
			return 1;
		}
		snap->version = ZTE_NPU_CTL_VERSION;
		snap->max_flow_caps = 512U;
		snap->flow_caps_ptr = (uint64_t)(uintptr_t)fcaps;
		int src = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SQM_SNAP, snap, false);
		if (src < 0) {
			free(snap);
			free(fcaps);
			return 1;
		}
		struct zc_buf delb;
		zc_buf_init(&delb, 256);
		uint32_t cnt = snap->out_flow_caps <= 512U ? snap->out_flow_caps : 512U;
		for (uint32_t i = 0; i < cnt; i++) {
			/* Preserve L7 app_limit / cat buckets; clear only pure L4 flow/group caps */
			if (fcaps[i].cat_id == 0U && fcaps[i].app_id == 0U && fcaps[i].id > 0U)
				zc_buf_printf(&delb, "flow-cap del %u\n", (unsigned int)fcaps[i].id);
		}
		int rc = 0;
		if (delb.oom)
			rc = -ENOMEM;
		else if (delb.len > 0U)
			rc = zc_npu_sqm_cmd(delb.data, delb.len);
		zc_buf_free(&delb);
		free(snap);
		free(fcaps);
		return rc == 0 ? 0 : 1;
	} else if (!strcmp(argv[2], "del") && argc >= 4) {
		uint32_t id = 0U;
		if (!zc_parse_u32_strict(argv[3], 1U, ZTE_NPU_SQM_MAX_FCAP_BATCH, &id)) {
			fprintf(stderr, "sqm-npu-ctl: invalid flow-limit id '%s'\n", argv[3]);
			return 1;
		}
		n = snprintf(cmd, sizeof(cmd), "flow-cap del %u\n", id);
	} else if (!strcmp(argv[2], "set") && argc >= 11) {
		const char *scope_s = argv[3];
		const char *proto_s = argv[4];
		const char *lip_s = argv[5];
		const char *lp_s = argv[6];
		const char *pip_s = argv[7];
		const char *pp_s = argv[8];
		const char *up_s = argv[9];
		const char *dn_s = argv[10];
		const char *ttl_s = (argc >= 12) ? argv[11] : "1800";
		int l_af = 0, p_af = 0;
		uint32_t lp = 0U, pp = 0U, up_k = 0U, dn_k = 0U, ttl_v = 0U;

		if (strcmp(scope_s, "flow") != 0 && strcmp(scope_s, "group") != 0)
			return 1;
		if (strcmp(proto_s, "tcp") != 0 && strcmp(proto_s, "udp") != 0 &&
		    strcmp(proto_s, "any") != 0)
			return 1;
		if (!zc_valid_ip_or_cidr_ex(lip_s, true, true, &l_af))
			return 1;
		if (strcmp(lp_s, "any") != 0 && strcmp(lp_s, "-") != 0 &&
		    !zc_parse_u32_strict(lp_s, 0U, 65535U, &lp))
			return 1;
		if (strcmp(pip_s, "any") != 0 && strcmp(pip_s, "-") != 0 &&
		    strcmp(pip_s, "0") != 0) {
			if (!zc_valid_ip_or_cidr_ex(pip_s, true, true, &p_af) ||
			    p_af != l_af)
				return 1;
		}
		if (strcmp(pp_s, "any") != 0 && strcmp(pp_s, "-") != 0 &&
		    !zc_parse_u32_strict(pp_s, 0U, 65535U, &pp))
			return 1;
		if (!zc_parse_u32_strict(up_s, 0U, 2500000U, &up_k) ||
		    !zc_parse_u32_strict(dn_s, 0U, 2500000U, &dn_k) ||
		    !zc_parse_u32_strict(ttl_s, 0U, 86400U, &ttl_v))
			return 1;

		n = snprintf(cmd, sizeof(cmd),
			     "flow-cap set %s %s %s %s %s %s %u %u %u\n",
			     scope_s, proto_s, lip_s, lp_s, pip_s, pp_s,
			     up_k, dn_k, ttl_v);
	} else {
		fprintf(stderr, "Usage: sqm-npu-ctl flow-limit <set|del|clear> ...\n");
		return 2;
	}

	if (n < 0 || (size_t)n >= sizeof(cmd))
		return 1;
	int rc = zc_npu_sqm_cmd(cmd, (size_t)n);
	if (rc < 0) {
		fprintf(stderr, "sqm-npu-ctl: flow-limit failed: %s\n", strerror(-rc));
		return 1;
	}
	return 0;
}

static void uci_persist_host_limit(const uint8_t mac[6], const char *ip,
				   uint32_t up_k, uint32_t dn_k)
{
	if (zc_root_prefix()[0] || access("/sbin/uci", X_OK) != 0)
		return;
	char sec_id[24], mac_s[20];
	format_mac_str(mac, mac_s);
	int n0 = snprintf(sec_id, sizeof(sec_id), "hl_%02x%02x%02x%02x%02x%02x",
			  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	if (n0 < 0 || (size_t)n0 >= sizeof(sec_id))
		return;

	if (up_k == 0 && dn_k == 0) {
		char del_c[64];
		int nd = snprintf(del_c, sizeof(del_c), "delete sqm-npu.%s", sec_id);
		if (nd < 0 || (size_t)nd >= sizeof(del_c))
			return;
		const char *cmds[] = { del_c, "commit sqm-npu" };
		(void)zc_uci_run_batch(cmds, 2);
		return;
	}

	const char *safe_ip = (ip && *ip && zc_valid_ip_or_cidr(ip, false)) ? ip : "";
	char c1[80], c2[80], c3[112], c4[80], c5[80];
	int n1 = snprintf(c1, sizeof(c1), "set sqm-npu.%s=host_limit", sec_id);
	int n2 = snprintf(c2, sizeof(c2), "set sqm-npu.%s.mac='%s'", sec_id, mac_s);
	int n3 = snprintf(c3, sizeof(c3), "set sqm-npu.%s.ip='%s'", sec_id, safe_ip);
	int n4 = snprintf(c4, sizeof(c4), "set sqm-npu.%s.up_kbps='%u'", sec_id, up_k);
	int n5 = snprintf(c5, sizeof(c5), "set sqm-npu.%s.down_kbps='%u'", sec_id, dn_k);
	if (n1 < 0 || (size_t)n1 >= sizeof(c1) ||
	    n2 < 0 || (size_t)n2 >= sizeof(c2) ||
	    n3 < 0 || (size_t)n3 >= sizeof(c3) ||
	    n4 < 0 || (size_t)n4 >= sizeof(c4) ||
	    n5 < 0 || (size_t)n5 >= sizeof(c5))
		return;
	const char *cmds[] = { c1, c2, c3, c4, c5, "commit sqm-npu" };
	(void)zc_uci_run_batch(cmds, 6);
}

static int cmd_host_limit(int argc, char **argv)
{
	if (argc < 3)
		return 2;

	if (!strcmp(argv[2], "clear")) {
		char del_bufs[96][64];
		const char *batch_cmds[98];
		size_t nbatch = 0;
		struct zc_uci_doc doc;
		bool have_doc = (zc_uci_load(SQM_UCI_PATH, &doc) == 0);
		struct eff_mac_pol eff[ZTE_NPU_SQM_MAX_MPOL_BATCH];
		size_t neff = 0U;
		bool wan_en = false;

		if (have_doc) {
			for (const struct zc_uci_sec *s = doc.secs; s && nbatch < 96U; s = s->next) {
				if (strcmp(s->type, "host_limit") != 0 || !s->name || !*s->name)
					continue;
				if (!zc_valid_token_no_ctrl(s->name, 32U))
					continue;
				int nd = snprintf(del_bufs[nbatch], sizeof(del_bufs[0]),
						  "delete sqm-npu.%s", s->name);
				if (nd > 0 && (size_t)nd < sizeof(del_bufs[0])) {
					batch_cmds[nbatch] = del_bufs[nbatch];
					nbatch++;
				}
			}
			const struct zc_uci_sec *wan = zc_uci_find_named(&doc, "wan", "wan");
			wan_en = wan && zc_uci_get_bool(wan, "enabled", false);
			if (wan_en) {
				struct tm lt;
				(void)local_tz_offset_minutes(&lt);
				struct parsed_mac_pol pols[ZTE_NPU_SQM_MAX_MPOL_BATCH];
				size_t npol = collect_uci_mac_policies(&doc, lt.tm_wday,
								       lt.tm_hour * 60 + lt.tm_min,
								       pols, ZTE_NPU_SQM_MAX_MPOL_BATCH);
				neff = dedup_effective_mac_policies(pols, npol, eff, NULL);
			}
			zc_uci_free(&doc);
		}
		if (nbatch > 0U && !zc_root_prefix()[0] && access("/sbin/uci", X_OK) == 0) {
			batch_cmds[nbatch++] = "commit sqm-npu";
			(void)zc_uci_run_batch(batch_cmds, nbatch);
		}
		/*
		 * Pass doc=NULL so host_limit entries are treated as cleared while
		 * preserving active mac_policy (low) policers and /etc/config/client_limits.
		 */
		return sync_mac_policy_collect_and_apply_policers(NULL, eff, wan_en ? neff : 0U) == 0 ? 0 : 1;
	}

	if (!strcmp(argv[2], "del") && argc >= 4) {
		uint8_t mac[6];
		char ip_s[64];
		if (!resolve_mac_or_ip(argv[3], mac, ip_s)) {
			fprintf(stderr, "sqm-npu-ctl: cannot resolve MAC for '%s'\n", argv[3]);
			return 1;
		}
		uci_persist_host_limit(mac, ip_s, 0, 0);

		/* Restore active mac_policy (low) or /etc/config/client_limits fallback for this MAC */
		uint64_t want_up = 0ULL, want_dn = 0ULL;
		uint32_t want_burst = 0U;
		struct zc_uci_doc doc;
		if (zc_uci_load(SQM_UCI_PATH, &doc) == 0) {
			const struct zc_uci_sec *wan = zc_uci_find_named(&doc, "wan", "wan");
			if (wan && zc_uci_get_bool(wan, "enabled", false)) {
				struct tm lt;
				(void)local_tz_offset_minutes(&lt);
				struct parsed_mac_pol pols[ZTE_NPU_SQM_MAX_MPOL_BATCH];
				struct eff_mac_pol eff[ZTE_NPU_SQM_MAX_MPOL_BATCH];
				size_t npol = collect_uci_mac_policies(&doc, lt.tm_wday,
								       lt.tm_hour * 60 + lt.tm_min,
								       pols, ZTE_NPU_SQM_MAX_MPOL_BATCH);
				size_t neff = dedup_effective_mac_policies(pols, npol, eff, NULL);
				for (size_t i = 0; i < neff; i++) {
					if (memcmp(eff[i].mac, mac, 6) == 0 && eff[i].act == 2U) {
						want_up = (uint64_t)eff[i].up_k * 125ULL;
						want_dn = (uint64_t)eff[i].dn_k * 125ULL;
						break;
					}
				}
			}
			zc_uci_free(&doc);
		}
		if (want_up == 0ULL && want_dn == 0ULL) {
			struct zc_uci_doc cl_doc;
			if (zc_uci_load("/etc/config/client_limits", &cl_doc) == 0) {
				find_client_limit_entry(&cl_doc, mac, &want_up, &want_dn, &want_burst);
				zc_uci_free(&cl_doc);
			}
		}
		struct zte_npu_client_req req;
		memset(&req, 0, sizeof(req));
		memcpy(req.mac, mac, 6);
		req.upload_bps = want_up;
		req.download_bps = want_dn;
		req.burst_bytes = (want_up > 0ULL || want_dn > 0ULL) ? want_burst : 0U;
		int rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SET_CLIENT, &req, true);
		return (rc == 0 || rc == -ENOENT) ? 0 : 1;
	}

	if (!strcmp(argv[2], "set") && argc >= 6) {
		uint32_t up_k = 0U, dn_k = 0U;
		if (!zc_parse_u32_strict(argv[4], 0U, 10000000U, &up_k) ||
		    !zc_parse_u32_strict(argv[5], 0U, 10000000U, &dn_k)) {
			fprintf(stderr, "sqm-npu-ctl: invalid host-limit rate '%s' '%s'\n",
				argv[4], argv[5]);
			return 1;
		}
		uint8_t mac[6];
		char ip_s[64];
		if (!zc_valid_token_no_ctrl(argv[3], 64U) ||
		    !resolve_mac_or_ip(argv[3], mac, ip_s)) {
			fprintf(stderr, "sqm-npu-ctl: cannot resolve MAC for '%s' in ARP table\n",
				argv[3]);
			return 1;
		}

		if (up_k > 0U || dn_k > 0U) {
			struct zte_npu_qos_op_req fl = {
				.version = ZTE_NPU_CTL_VERSION,
				.op = ZTE_NPU_QOS_OP_SET_FLAGS,
				.flags_mask = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED,
				.flags_val = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED,
			};
			(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
		}

		struct zte_npu_client_req req;
		memset(&req, 0, sizeof(req));
		memcpy(req.mac, mac, 6);
		req.upload_bps = (uint64_t)up_k * 125ULL;
		req.download_bps = (uint64_t)dn_k * 125ULL;
		int rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SET_CLIENT, &req, true);
		if (rc < 0 && rc != -ENOENT) {
			fprintf(stderr, "sqm-npu-ctl: host-limit set failed: %s\n",
				strerror(-rc));
			return 1;
		}
		uci_persist_host_limit(mac, ip_s, up_k, dn_k);
		return 0;
	}

	fprintf(stderr, "Usage: sqm-npu-ctl host-limit <set|del|clear> ...\n");
	return 2;
}

static bool parse_l7_target_arg(const char *s, uint16_t *app_out, uint8_t *cat_out)
{
	uint32_t v = 0U;

	*app_out = 0U;
	*cat_out = 0U;
	if (!s || !*s)
		return false;
	if (!strncmp(s, "app:", 4)) {
		if (!zc_parse_u32_strict(s + 4, 1U, 65535U, &v))
			return false;
		*app_out = (uint16_t)v;
		return true;
	}
	if (!strncmp(s, "cat:", 4)) {
		if (!zc_parse_u32_strict(s + 4, 1U, 12U, &v))
			return false;
		*cat_out = (uint8_t)v;
		return true;
	}
	if (zc_parse_u32_strict(s, 1U, 65535U, &v)) {
		*app_out = (uint16_t)v;
		return true;
	}
	return false;
}

static void make_app_limit_sec_id(bool has_mac, const uint8_t mac[6],
				  uint16_t app_id, uint8_t cat_id,
				  char out[40])
{
	if (has_mac) {
		if (app_id > 0U)
			snprintf(out, 40U, "al_%02x%02x%02x%02x%02x%02x_a%u",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
				 (unsigned int)app_id);
		else
			snprintf(out, 40U, "al_%02x%02x%02x%02x%02x%02x_c%u",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
				 (unsigned int)cat_id);
	} else {
		if (app_id > 0U)
			snprintf(out, 40U, "al_all_a%u", (unsigned int)app_id);
		else
			snprintf(out, 40U, "al_all_c%u", (unsigned int)cat_id);
	}
}

static void uci_persist_app_limit(bool has_mac, const uint8_t mac[6],
				  uint16_t app_id, uint8_t cat_id,
				  uint32_t up_k, uint32_t dn_k,
				  const char *opt_name)
{
	if (zc_root_prefix()[0] || access("/sbin/uci", X_OK) != 0)
		return;
	char sec_id[40], mac_s[20] = "";
	make_app_limit_sec_id(has_mac, mac, app_id, cat_id, sec_id);
	if (has_mac)
		format_mac_str(mac, mac_s);

	if (up_k == 0U && dn_k == 0U) {
		char del_c[80];
		int nd = snprintf(del_c, sizeof(del_c), "delete sqm-npu.%s", sec_id);
		if (nd > 0 && (size_t)nd < sizeof(del_c)) {
			const char *cmds[] = { del_c, "commit sqm-npu" };
			(void)zc_uci_run_batch(cmds, 2);
		}
		return;
	}

	char safe_nm[48] = "";
	if (opt_name && *opt_name) {
		size_t j = 0;
		for (size_t i = 0; opt_name[i] && j + 1U < sizeof(safe_nm); i++) {
			unsigned char ch = (unsigned char)opt_name[i];
			if (ch < 0x20U || ch == '\'' || ch == '"' || ch == '\\' || ch == '`')
				continue;
			safe_nm[j++] = (char)ch;
		}
		safe_nm[j] = '\0';
	}

	char c1[96], c2[96], c3[96], c4[96], c5[96], c6[96], c7[96], c8[128];
	const char *cmds[9];
	size_t nc = 0;

	snprintf(c1, sizeof(c1), "set sqm-npu.%s=app_limit", sec_id);
	snprintf(c2, sizeof(c2), "set sqm-npu.%s.enabled='1'", sec_id);
	snprintf(c3, sizeof(c3), "set sqm-npu.%s.app_id='%u'", sec_id, (unsigned int)app_id);
	snprintf(c4, sizeof(c4), "set sqm-npu.%s.cat_id='%u'", sec_id, (unsigned int)cat_id);
	snprintf(c5, sizeof(c5), "set sqm-npu.%s.mac='%s'", sec_id, mac_s);
	snprintf(c6, sizeof(c6), "set sqm-npu.%s.up_kbps='%u'", sec_id, up_k);
	snprintf(c7, sizeof(c7), "set sqm-npu.%s.down_kbps='%u'", sec_id, dn_k);
	cmds[nc++] = c1; cmds[nc++] = c2; cmds[nc++] = c3; cmds[nc++] = c4;
	cmds[nc++] = c5; cmds[nc++] = c6; cmds[nc++] = c7;
	if (safe_nm[0]) {
		snprintf(c8, sizeof(c8), "set sqm-npu.%s.name='%s'", sec_id, safe_nm);
		cmds[nc++] = c8;
	}
	cmds[nc++] = "commit sqm-npu";
	(void)zc_uci_run_batch(cmds, nc);
}

static int cmd_app_limit(int argc, char **argv)
{
	if (argc < 3)
		return 2;

	if (!strcmp(argv[2], "list")) {
		struct zc_oaf_catalog app_cat;
		struct zte_npu_sqm_snap_req *snap = calloc(1, sizeof(*snap));
		struct zte_npu_sqm_flow_cap_entry *fcaps = calloc(512U, sizeof(*fcaps));
		struct zc_buf jb;

		(void)zc_oaf_catalog_load_tmpfs(&app_cat);
		if (snap && fcaps) {
			snap->version = ZTE_NPU_CTL_VERSION;
			snap->max_flow_caps = 512U;
			snap->flow_caps_ptr = (uint64_t)(uintptr_t)fcaps;
			(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SQM_SNAP, snap, false);
		}
		zc_buf_init(&jb, 2048);
		uint32_t out_fcaps = (snap && snap->out_flow_caps <= 512U) ?
				     snap->out_flow_caps : (snap ? 512U : 0U);
		append_app_limits_json(&jb, &app_cat, NULL, fcaps, out_fcaps);
		zc_buf_puts(&jb, "\n");
		if (!jb.oom && jb.data)
			fputs(jb.data, stdout);
		zc_buf_free(&jb);
		zc_oaf_catalog_free(&app_cat);
		free(snap);
		free(fcaps);
		return 0;
	}

	if (!strcmp(argv[2], "clear")) {
		(void)zc_npu_sqm_cmd("flow-cap clear-l7\n", 18U);
		if (!zc_root_prefix()[0] && access("/sbin/uci", X_OK) == 0) {
			struct zc_uci_doc doc;
			char del_bufs[128][64];
			const char *batch_cmds[130];
			size_t nbatch = 0;

			if (zc_uci_load(SQM_UCI_PATH, &doc) == 0) {
				for (const struct zc_uci_sec *s = doc.secs;
				     s && nbatch < 128U; s = s->next) {
					if (strcmp(s->type, "app_limit") != 0 ||
					    !s->name || !*s->name ||
					    !zc_valid_token_no_ctrl(s->name, 38U))
						continue;
					snprintf(del_bufs[nbatch], sizeof(del_bufs[0]),
						 "delete sqm-npu.%s", s->name);
					batch_cmds[nbatch] = del_bufs[nbatch];
					nbatch++;
				}
				zc_uci_free(&doc);
			}
			if (nbatch > 0U) {
				batch_cmds[nbatch++] = "commit sqm-npu";
				(void)zc_uci_run_batch(batch_cmds, nbatch);
			}
		}
		return 0;
	}

	if (!strcmp(argv[2], "del") && argc >= 4) {
		uint16_t app_id = 0U;
		uint8_t cat_id = 0U, mac[6] = { 0 };
		bool has_mac = false;

		if (!parse_l7_target_arg(argv[3], &app_id, &cat_id))
			return 1;
		if (argc >= 5 && argv[4][0] && strcasecmp(argv[4], "any") != 0 &&
		    strcmp(argv[4], "*") != 0 && strcmp(argv[4], "-") != 0) {
			char ip_tmp[64];
			if (!resolve_mac_or_ip(argv[4], mac, ip_tmp))
				return 1;
			has_mac = true;
		}
		char lip[28], tag[24], cmd[160];
		if (has_mac) {
			char ms[20];
			format_mac_str(mac, ms);
			snprintf(lip, sizeof(lip), "mac:%s", ms);
		} else {
			snprintf(lip, sizeof(lip), "any");
		}
		if (app_id > 0U)
			snprintf(tag, sizeof(tag), "app:%u", (unsigned int)app_id);
		else
			snprintf(tag, sizeof(tag), "cat:%u", (unsigned int)cat_id);
		int n = snprintf(cmd, sizeof(cmd),
				 "flow-cap set group any %s any any any 0 0 0 %s\n",
				 lip, tag);
		if (n > 0 && (size_t)n < sizeof(cmd))
			(void)zc_npu_sqm_cmd(cmd, (size_t)n);
		uci_persist_app_limit(has_mac, mac, app_id, cat_id, 0U, 0U, NULL);
		return 0;
	}

	if (!strcmp(argv[2], "set") && argc >= 7) {
		uint16_t app_id = 0U;
		uint8_t cat_id = 0U, mac[6] = { 0 };
		bool has_mac = false;
		uint32_t up_k = 0U, dn_k = 0U;

		if (!parse_l7_target_arg(argv[3], &app_id, &cat_id))
			return 1;
		if (strcasecmp(argv[4], "any") != 0 && strcmp(argv[4], "*") != 0 &&
		    strcmp(argv[4], "-") != 0) {
			char ip_tmp[64];
			if (!resolve_mac_or_ip(argv[4], mac, ip_tmp)) {
				fprintf(stderr, "sqm-npu-ctl: invalid MAC/IP '%s'\n", argv[4]);
				return 1;
			}
			has_mac = true;
		}
		if (!zc_parse_u32_strict(argv[5], 0U, 2500000U, &up_k) ||
		    !zc_parse_u32_strict(argv[6], 0U, 2500000U, &dn_k))
			return 1;

		char lip[28], tag[24], cmd[160];
		if (has_mac) {
			char ms[20];
			format_mac_str(mac, ms);
			snprintf(lip, sizeof(lip), "mac:%s", ms);
		} else {
			snprintf(lip, sizeof(lip), "any");
		}
		if (app_id > 0U)
			snprintf(tag, sizeof(tag), "app:%u", (unsigned int)app_id);
		else
			snprintf(tag, sizeof(tag), "cat:%u", (unsigned int)cat_id);

		int n = snprintf(cmd, sizeof(cmd),
				 "flow-cap set group any %s any any any %u %u 0 %s\n",
				 lip, up_k, dn_k, tag);
		if (n < 0 || (size_t)n >= sizeof(cmd))
			return 1;

		/*
		 * Never silently flip experimental_sqm=Y when SQM is disabled.
		 * Only enable POLICE_ENABLED if SQM is already active, and roll back
		 * if flow-cap programming fails.
		 */
		bool armed_police = false;
		if (up_k > 0U || dn_k > 0U) {
			struct zte_npu_qos_status *qst = calloc(1, sizeof(*qst));
			uint32_t prev_flags = 0U;
			if (qst) {
				qst->version = ZTE_NPU_CTL_VERSION;
				if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qst, false) == 0)
					prev_flags = qst->flags;
				free(qst);
			}
			if ((prev_flags & ZTE_NPU_QOS_F_SQM_ENABLED) &&
			    !(prev_flags & ZTE_NPU_QOS_F_POLICE_ENABLED)) {
				struct zte_npu_qos_op_req fl = {
					.version = ZTE_NPU_CTL_VERSION,
					.op = ZTE_NPU_QOS_OP_SET_FLAGS,
					.flags_mask = ZTE_NPU_QOS_F_POLICE_ENABLED,
					.flags_val = ZTE_NPU_QOS_F_POLICE_ENABLED,
				};
				int frc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
				if (frc < 0) {
					fprintf(stderr, "sqm-npu-ctl: enable police flag failed: %s\n",
						strerror(-frc));
					return 1;
				}
				armed_police = true;
			}
		}

		int rc = zc_npu_sqm_cmd(cmd, (size_t)n);
		if (rc < 0) {
			if (armed_police) {
				struct zte_npu_qos_op_req fl = {
					.version = ZTE_NPU_CTL_VERSION,
					.op = ZTE_NPU_QOS_OP_SET_FLAGS,
					.flags_mask = ZTE_NPU_QOS_F_POLICE_ENABLED,
					.flags_val = 0U,
				};
				(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
			}
			fprintf(stderr, "sqm-npu-ctl: app-limit set failed: %s\n",
				strerror(-rc));
			return 1;
		}
		uci_persist_app_limit(has_mac, mac, app_id, cat_id, up_k, dn_k,
				      (argc >= 8) ? argv[7] : NULL);
		return 0;
	}

	fprintf(stderr, "Usage: sqm-npu-ctl app-limit <set|del|clear|list> ...\n");
	return 2;
}

static int sqm_ctl_lock_acquire(void)
{
	char dir_rel[384], lock_rel[384];

	(void)mkdir(zc_rel_path("/var/run", dir_rel, sizeof(dir_rel)), 0755);
	int fd = open(zc_rel_path(SQM_CTL_LOCK_PATH, lock_rel, sizeof(lock_rel)),
		      O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	while (flock(fd, LOCK_EX) != 0) {
		if (errno != EINTR) {
			int err = -errno;
			close(fd);
			return err;
		}
	}
	return fd;
}

static void sqm_ctl_lock_release(int fd)
{
	if (fd >= 0) {
		(void)flock(fd, LOCK_UN);
		close(fd);
	}
}

static bool sqm_ctl_cmd_is_mutating(const char *sub, int argc, char **argv)
{
	if (!strcmp(sub, "status") || !strcmp(sub, "mac-snap") ||
	    !strcmp(sub, "connections"))
		return false;
	if (!strcmp(sub, "app-limit") && argc >= 3 && !strcmp(argv[2], "list"))
		return false;
	return !strcmp(sub, "mac-clear") || !strcmp(sub, "hist-flush") ||
	       !strcmp(sub, "hist-clear") || !strcmp(sub, "sync-mac-policy") ||
	       !strcmp(sub, "apply") || !strcmp(sub, "start") ||
	       !strcmp(sub, "reload") || !strcmp(sub, "stop") ||
	       !strcmp(sub, "oaf-reload") || !strcmp(sub, "oaf-install") ||
	       !strcmp(sub, "set-weights") ||
	       !strcmp(sub, "flow-limit") || !strcmp(sub, "app-limit") ||
	       !strcmp(sub, "host-limit") || !strcmp(sub, "unlearn") ||
	       !strcmp(sub, "whitelist-add") || !strcmp(sub, "whitelist-del") ||
	       !strcmp(sub, "reset-stats");
}

int sqm_npu_ctl_main(int argc, char **argv)
{
	const char *sub = (argc >= 2) ? argv[1] : "status";
	int lock_fd = -1;
	int rc = 2;
	bool need_procd_notify = false;
	const char *from_init_env = getenv("SQM_NPU_FROM_INIT");
	bool from_init = (from_init_env && !strcmp(from_init_env, "1"));

	if (sqm_ctl_cmd_is_mutating(sub, argc, argv)) {
		lock_fd = sqm_ctl_lock_acquire();
		if (lock_fd < 0) {
			fprintf(stderr, "sqm-npu-ctl: failed to lock %s: %s\n",
				SQM_CTL_LOCK_PATH, strerror(-lock_fd));
			return 1;
		}
	}

	if (!strcmp(sub, "status")) {
		rc = cmd_status_json();
	} else if (!strcmp(sub, "mac-snap")) {
		rc = cmd_mac_snap_json(argc, argv);
	} else if (!strcmp(sub, "mac-clear")) {
		rc = cmd_mac_clear(argc, argv);
	} else if (!strcmp(sub, "hist-flush")) {
		bool force = false, quiet = false, if_active = false;
		for (int i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--force"))
				force = true;
			else if (!strcmp(argv[i], "--quiet"))
				quiet = true;
			else if (!strcmp(argv[i], "--if-active"))
				if_active = true;
		}
		rc = cmd_hist_flush(force, !quiet, if_active);
	} else if (!strcmp(sub, "hist-clear")) {
		rc = cmd_hist_clear(argc, argv);
	} else if (!strcmp(sub, "sync-mac-policy")) {
		rc = sync_mac_policy_runtime(NULL, argc >= 3 && !strcmp(argv[2], "--force"));
	} else if (!strcmp(sub, "connections")) {
		rc = cmd_connections_json();
	} else if (!strcmp(sub, "apply")) {
		rc = cmd_apply_policy(true, false);
		need_procd_notify = !from_init;
	} else if (!strcmp(sub, "start")) {
		rc = cmd_apply_policy(true, true);
		need_procd_notify = !from_init;
	} else if (!strcmp(sub, "reload")) {
		rc = cmd_apply_policy(false, false);
		need_procd_notify = !from_init;
	} else if (!strcmp(sub, "stop")) {
		rc = cmd_stop_policy();
		need_procd_notify = !from_init;
	} else if (!strcmp(sub, "oaf-reload")) {
		rc = cmd_oaf_reload();
		need_procd_notify = (rc == 0);
	} else if (!strcmp(sub, "oaf-install") && argc >= 3) {
		rc = cmd_oaf_install(argv[2]);
		need_procd_notify = (rc == 0);
	} else if (!strcmp(sub, "set-weights")) {
		rc = cmd_set_weights(argc, argv);
	} else if (!strcmp(sub, "flow-limit")) {
		rc = cmd_flow_limit(argc, argv);
	} else if (!strcmp(sub, "app-limit")) {
		rc = cmd_app_limit(argc, argv);
	} else if (!strcmp(sub, "host-limit")) {
		rc = cmd_host_limit(argc, argv);
	} else if (!strcmp(sub, "unlearn")) {
		const char *target = (argc >= 3) ? argv[2] : "all";
		if (strcmp(target, "all") != 0 && !zc_valid_ip_or_cidr(target, false)) {
			fprintf(stderr, "sqm-npu-ctl: invalid unlearn target '%s'\n", target);
			rc = 1;
		} else {
			char cmd[128];
			int n = snprintf(cmd, sizeof(cmd), "unlearn %s\n", target);
			if (n < 0 || (size_t)n >= sizeof(cmd))
				rc = 1;
			else
				rc = zc_npu_sqm_cmd(cmd, (size_t)n) == 0 ? 0 : 1;
		}
	} else if (!strcmp(sub, "whitelist-add") && argc >= 3) {
		char cmd[128];
		if (!zc_valid_ip_or_cidr(argv[2], true)) {
			fprintf(stderr, "sqm-npu-ctl: invalid whitelist entry '%s'\n", argv[2]);
			rc = 1;
		} else {
			int n = snprintf(cmd, sizeof(cmd), "whitelist add %s\n", argv[2]);
			if (n < 0 || (size_t)n >= sizeof(cmd) ||
			    zc_npu_sqm_cmd(cmd, (size_t)n) != 0) {
				rc = 1;
			} else {
				if (!zc_root_prefix()[0] && access("/sbin/uci", X_OK) == 0) {
					char uc1[128], uc2[128];
					int u1 = snprintf(uc1, sizeof(uc1),
							  "del_list sqm-npu.wan.whitelist_ip='%s'", argv[2]);
					int u2 = snprintf(uc2, sizeof(uc2),
							  "add_list sqm-npu.wan.whitelist_ip='%s'", argv[2]);
					if (u1 > 0 && (size_t)u1 < sizeof(uc1) &&
					    u2 > 0 && (size_t)u2 < sizeof(uc2)) {
						const char *cmds[] = { uc1, uc2, "commit sqm-npu" };
						(void)zc_uci_run_batch(cmds, 3);
					}
				}
				rc = 0;
			}
		}
	} else if (!strcmp(sub, "whitelist-del") && argc >= 3) {
		char cmd[128];
		if (!zc_valid_ip_or_cidr(argv[2], true)) {
			fprintf(stderr, "sqm-npu-ctl: invalid whitelist entry '%s'\n", argv[2]);
			rc = 1;
		} else {
			int n = snprintf(cmd, sizeof(cmd), "whitelist del %s\n", argv[2]);
			if (n < 0 || (size_t)n >= sizeof(cmd) ||
			    zc_npu_sqm_cmd(cmd, (size_t)n) != 0) {
				rc = 1;
			} else {
				if (!zc_root_prefix()[0] && access("/sbin/uci", X_OK) == 0) {
					char uc1[128];
					int u1 = snprintf(uc1, sizeof(uc1),
							  "del_list sqm-npu.wan.whitelist_ip='%s'", argv[2]);
					if (u1 > 0 && (size_t)u1 < sizeof(uc1)) {
						const char *cmds[] = { uc1, "commit sqm-npu" };
						(void)zc_uci_run_batch(cmds, 2);
					}
				}
				rc = 0;
			}
		}
	} else if (!strcmp(sub, "reset-stats")) {
		rc = zc_npu_sqm_cmd("reset-stats\n", 12U) == 0 ? 0 : 1;
	} else {
		fprintf(stderr,
			"Usage: sqm-npu-ctl <status|mac-snap [start end]|mac-clear [mac|all]|"
			"hist-flush [--force]|hist-clear <all|before date|start [end]>|"
			"sync-mac-policy|connections|apply|start|stop|oaf-reload|set-weights|"
			"flow-limit|app-limit|host-limit|unlearn|whitelist-add|whitelist-del|reset-stats>\n");
		rc = 2;
	}

	sqm_ctl_lock_release(lock_fd);
	/* Notify procd AFTER releasing global lock so SIGTERM->hist-flush cannot deadlock */
	if (need_procd_notify)
		notify_procd_sqm_reload();
	return rc;
}

#ifndef ZTE_CORE_UNIT_TEST
int main(int argc, char **argv)
{
	return sqm_npu_ctl_main(argc, argv);
}
#endif
