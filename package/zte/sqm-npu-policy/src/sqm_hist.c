// SPDX-License-Identifier: GPL-2.0-only
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif

#include "sqm_ctl_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/timex.h>
#endif
#include <time.h>
#include <unistd.h>

#define ZBH_MAGIC0	'Z'
#define ZBH_MAGIC1	'B'
#define ZBH_MAGIC2	'H'
#define ZBH_MAGIC3	'1'
#define ZBH_VERSION_V1	1U
#define ZBH_VERSION_V2	2U
#define ZBH_VERSION_V3	3U
/* 0..3 magic, 4..5 ver, 6..7 flags, 8..11 date_ymd, 12..13 mac_cnt, 14..15 rsv, 16..23 ts, 24..27 crc32 */
#define ZBH_HDR_LEN	28U
#define ZBH_CRC_OFF	24U
/* 6 mac + 1 app_cnt + 1 slot_cnt + 4 ipv4 + 24 hostname + 32 counters = 68 B */
#define ZBH_MAC_FIX_LEN	68U
#define ZBH_SLOT_LEN	9U
#define ZBH_APP_LEN	16U
#define ZBH_APP_LEN_V3	20U
#define ZBH_MAX_FILE	(512U * 1024U)
#define SQM_UCI_PATH	"/etc/config/sqm-npu"

static uint32_t zbh_crc32_step(uint32_t crc, const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
	}
	return crc;
}

static uint32_t zbh_crc32(const uint8_t *buf, size_t len)
{
	return ~zbh_crc32_step(0xffffffffU, buf, len);
}

static uint32_t zbh_crc32_v2(const uint8_t *buf, size_t total_sz)
{
	uint32_t crc = zbh_crc32_step(0xffffffffU, buf, ZBH_CRC_OFF);

	if (total_sz > ZBH_HDR_LEN)
		crc = zbh_crc32_step(crc, buf + ZBH_HDR_LEN, total_sz - ZBH_HDR_LEN);
	return ~crc;
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
	p[2] = (uint8_t)((v >> 16) & 0xffU);
	p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)(v & 0xffffffffU));
	put_le32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p)
{
	return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static uint32_t sat_add_u32(uint32_t a, uint32_t b)
{
	return (UINT32_MAX - a < b) ? UINT32_MAX : (a + b);
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b)
{
	return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
}

static uint32_t days_in_month(uint32_t y, uint32_t m)
{
	static const uint8_t mdays[12] = {
		31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
	};

	if (m < 1U || m > 12U)
		return 0U;
	if (m == 2U) {
		bool leap = ((y % 4U) == 0U && (y % 100U) != 0U) ||
			    ((y % 400U) == 0U);
		return leap ? 29U : 28U;
	}
	return mdays[m - 1U];
}

static bool is_valid_ymd(uint32_t ymd)
{
	uint32_t y = ymd / 10000U;
	uint32_t m = (ymd / 100U) % 100U;
	uint32_t d = ymd % 100U;
	uint32_t dim;

	if (y < 2000U || y > 2099U || m < 1U || m > 12U || d < 1U)
		return false;
	dim = days_in_month(y, m);
	return d <= dim;
}

uint32_t sqm_hist_prev_ymd(uint32_t ymd)
{
	if (!is_valid_ymd(ymd) || ymd <= 20000101U)
		return 0U;
	uint32_t y = ymd / 10000U;
	uint32_t m = (ymd / 100U) % 100U;
	uint32_t d = ymd % 100U;
	if (d > 1U)
		return y * 10000U + m * 100U + (d - 1U);
	if (m > 1U) {
		uint32_t pm = m - 1U;
		return y * 10000U + pm * 100U + days_in_month(y, pm);
	}
	return (y - 1U) * 10000U + 1231U;
}

bool sqm_hist_parse_ymd(const char *s, uint32_t *ymd_out)
{
	if (!s || strlen(s) != 10U || s[4] != '-' || s[7] != '-')
		return false;
	for (int i = 0; i < 10; i++) {
		if (i == 4 || i == 7)
			continue;
		if (!isdigit((unsigned char)s[i]))
			return false;
	}
	uint32_t y = (uint32_t)strtoul(s, NULL, 10);
	uint32_t m = (uint32_t)strtoul(s + 5, NULL, 10);
	uint32_t d = (uint32_t)strtoul(s + 8, NULL, 10);
	uint32_t ymd = y * 10000U + m * 100U + d;
	if (!is_valid_ymd(ymd))
		return false;
	if (ymd_out)
		*ymd_out = ymd;
	return true;
}

void sqm_hist_format_ymd(uint32_t ymd, char out[16])
{
	snprintf(out, 16, "%04u-%02u-%02u",
		 (unsigned int)(ymd / 10000U),
		 (unsigned int)((ymd / 100U) % 100U),
		 (unsigned int)(ymd % 100U));
}

#ifdef __linux__
/*
 * Trust marker (SQM_HIST_NTP_MARKER, defined in sqm_ctl_internal.h) is written
 * by /etc/hotplug.d/ntp/30-sqm-npu-time-synced once busybox sysntpd has
 * stepped/validated the wall clock.  Lives in tmpfs, so it naturally expires
 * on every reboot.
 */

static bool hist_epoch_plausible(time_t now)
{
	/* 2024-01-01 .. 2100-01-01: same sanity window used by hist_wall_ymd */
	return now >= (time_t)1704067200LL && now < (time_t)4102444800LL;
}
#endif

bool sqm_hist_clock_synced(void)
{
#ifdef ZTE_CORE_UNIT_TEST
	const char *mock_ntp = getenv("ZTE_HIST_MOCK_NTP");
	if (mock_ntp && *mock_ntp)
		return strcmp(mock_ntp, "0") != 0;
#endif
#ifdef __linux__
	struct timex tx;
	time_t now = time(NULL);

	memset(&tx, 0, sizeof(tx));
	if (adjtimex(&tx) == 0 && (tx.status & STA_UNSYNC) == 0)
		return true;

	/*
	 * RTC-less boards booted via sysfixtime: busybox sysntpd steps the wall
	 * clock with settimeofday() but the kernel keeps STA_UNSYNC set forever,
	 * so the NTP status bit above never becomes trustworthy.  Fall back to
	 * the hotplug marker recorded when ntpd actually ran its step/stratum
	 * hotplug action.  Without NTP the marker is absent and history stays
	 * disabled (protects prune_expired() from bogus pre-NTP dates).
	 */
	if (!hist_epoch_plausible(now))
		return false;
	if (access(SQM_HIST_NTP_MARKER, F_OK) == 0)
		return true;
	return false;
#else
	return true;
#endif
}

static uint32_t hist_wall_ymd_from_epoch(int64_t epoch)
{
	time_t t = (time_t)epoch;
	struct tm lt;

	if (!localtime_r(&t, &lt))
		return 0U;
	int year = lt.tm_year + 1900;
	if (year < 2024 || year > 2099)
		return 0U;
	uint32_t ymd = (uint32_t)year * 10000U +
		       (uint32_t)(lt.tm_mon + 1) * 100U +
		       (uint32_t)lt.tm_mday;
	if (!is_valid_ymd(ymd) || ymd < 20240101U || ymd > 20991231U)
		return 0U;
	return ymd;
}

uint32_t sqm_hist_today_ymd(int64_t *epoch_out)
{
	time_t now = time(NULL);
#ifdef ZTE_CORE_UNIT_TEST
	const char *ov = getenv("ZTE_HIST_NOW_EPOCH");
	if (ov && *ov) {
		long long v = strtoll(ov, NULL, 10);
		if (v > 0)
			now = (time_t)v;
	}
#endif
	if (epoch_out)
		*epoch_out = (int64_t)now;

	if (!sqm_hist_clock_synced())
		return 0U;

	return hist_wall_ymd_from_epoch((int64_t)now);
}

static int64_t ymd_to_days(uint32_t ymd)
{
	int64_t y = (int64_t)(ymd / 10000U);
	int64_t m = (int64_t)((ymd / 100U) % 100U);
	int64_t d = (int64_t)(ymd % 100U);

	y -= (m <= 2) ? 1 : 0;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

void sqm_hist_load_uci_cfg(const struct zc_uci_doc *doc, bool *enabled_out,
			   uint32_t *flush_min_out, uint32_t *retain_days_out)
{
	struct zc_uci_doc local_doc;
	bool loaded = false;

	if (!doc) {
		if (zc_uci_load(SQM_UCI_PATH, &local_doc) == 0) {
			doc = &local_doc;
			loaded = true;
		}
	}

	const struct zc_uci_sec *wan = doc ? zc_uci_find_named(doc, "wan", "wan") : NULL;
	bool en = wan ? zc_uci_get_bool(wan, "history_enabled", true) : true;
	uint32_t fmin = wan ? zc_uci_get_u32(wan, "history_flush_min", 360U) : 360U;
	uint32_t rdays = wan ? zc_uci_get_u32(wan, "history_retain_days", 30U) : 30U;

	if (fmin > 1440U)
		fmin = 1440U;
	if (rdays < 1U)
		rdays = 1U;
	if (rdays > 365U)
		rdays = 365U;

	if (enabled_out)
		*enabled_out = en;
	if (flush_min_out)
		*flush_min_out = fmin;
	if (retain_days_out)
		*retain_days_out = rdays;

	if (loaded)
		zc_uci_free(&local_doc);
}

static void ensure_dir_parents(const char *abs_dir)
{
	char rel[384], tmp[384];
	const char *p = zc_rel_path(abs_dir, rel, sizeof(rel));

	snprintf(tmp, sizeof(tmp), "%s", p);
	for (char *s = tmp + 1; *s; s++) {
		if (*s == '/') {
			*s = '\0';
			(void)mkdir(tmp, 0755);
			*s = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static int g_hist_lock_fd = -1;
static pid_t g_hist_lock_pid = -1;
static unsigned int g_hist_lock_depth = 0U;
static bool g_hist_lock_exclusive = false;

static int hist_lock_acquire_mode(bool exclusive)
{
	pid_t me = getpid();

	if (g_hist_lock_fd >= 0 && g_hist_lock_pid != me) {
		close(g_hist_lock_fd);
		g_hist_lock_fd = -1;
		g_hist_lock_depth = 0U;
		g_hist_lock_exclusive = false;
	}
	if (g_hist_lock_fd >= 0 && g_hist_lock_depth > 0U) {
		if (exclusive && !g_hist_lock_exclusive) {
			while (flock(g_hist_lock_fd, LOCK_EX) != 0) {
				if (errno != EINTR)
					return -errno;
			}
			g_hist_lock_exclusive = true;
		}
		g_hist_lock_depth++;
		return 1;
	}

	ensure_dir_parents("/var/run");
	char rel[384];
	const char *lp = zc_rel_path(SQM_HIST_LOCK_PATH, rel, sizeof(rel));
	int fd = open(lp, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;

	int op = exclusive ? LOCK_EX : LOCK_SH;
	while (flock(fd, op) != 0) {
		if (errno != EINTR) {
			int err = -errno;
			close(fd);
			return err;
		}
	}
	g_hist_lock_fd = fd;
	g_hist_lock_pid = me;
	g_hist_lock_depth = 1U;
	g_hist_lock_exclusive = exclusive;
	return 1;
}

int sqm_hist_lock_acquire(void)
{
	return hist_lock_acquire_mode(true);
}

int sqm_hist_lock_acquire_shared(void)
{
	return hist_lock_acquire_mode(false);
}

void sqm_hist_lock_release(int tok)
{
	if (tok <= 0 || g_hist_lock_fd < 0 || g_hist_lock_pid != getpid())
		return;
	if (g_hist_lock_depth > 1U) {
		g_hist_lock_depth--;
		return;
	}
	g_hist_lock_depth = 0U;
	g_hist_lock_exclusive = false;
	(void)flock(g_hist_lock_fd, LOCK_UN);
	close(g_hist_lock_fd);
	g_hist_lock_fd = -1;
	g_hist_lock_pid = -1;
}

static void zbh_fsync_parent_dir(const char *file_path)
{
	char dir_buf[416];
	const char *slash = strrchr(file_path, '/');

	if (!slash) {
		snprintf(dir_buf, sizeof(dir_buf), ".");
	} else if (slash == file_path) {
		snprintf(dir_buf, sizeof(dir_buf), "/");
	} else {
		size_t dl = (size_t)(slash - file_path);
		if (dl >= sizeof(dir_buf))
			return;
		memcpy(dir_buf, file_path, dl);
		dir_buf[dl] = '\0';
	}
#ifdef O_DIRECTORY
	int dfd = open(dir_buf, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#else
	int dfd = open(dir_buf, O_RDONLY | O_CLOEXEC);
#endif
	if (dfd >= 0) {
		(void)fsync(dfd);
		close(dfd);
	}
}

static void zbh_cleanup_stale_tmps(const char *abs_dir, const char *needle)
{
	char rel[384];
	const char *dp = zc_rel_path(abs_dir, rel, sizeof(rel));
	DIR *dir = opendir(dp);

	if (!dir)
		return;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (strstr(de->d_name, needle) != NULL) {
			char fp[512];
			int fn = snprintf(fp, sizeof(fp), "%s/%s", dp, de->d_name);
			if (fn > 0 && (size_t)fn < sizeof(fp))
				(void)unlink(fp);
		}
	}
	closedir(dir);
}

static void format_day_path(uint32_t ymd, char *out, size_t out_sz)
{
	char ds[16], abs_p[256];

	sqm_hist_format_ymd(ymd, ds);
	snprintf(abs_p, sizeof(abs_p), "%s/%s.zbh", SQM_HIST_DIR_PATH, ds);
	const char *rp = zc_rel_path(abs_p, out, out_sz);
	if (rp != out)
		snprintf(out, out_sz, "%s", rp);
}

static int cmp_hist_mac_desc(const void *a, const void *b)
{
	const struct sqm_hist_mac *ma = (const struct sqm_hist_mac *)a;
	const struct sqm_hist_mac *mb = (const struct sqm_hist_mac *)b;
	uint64_t ta = sat_add_u64(ma->rx_bytes, ma->tx_bytes);
	uint64_t tb = sat_add_u64(mb->rx_bytes, mb->tx_bytes);

	if (ta != tb)
		return (ta < tb) ? 1 : -1;
	return memcmp(ma->mac, mb->mac, 6);
}

static int cmp_u32_asc(const void *a, const void *b)
{
	uint32_t ua = *(const uint32_t *)a;
	uint32_t ub = *(const uint32_t *)b;

	return (ua < ub) ? -1 : (ua > ub ? 1 : 0);
}

static int zbh_load_file(const char *path, struct sqm_hist_table *tbl)
{
	memset(tbl, 0, sizeof(*tbl));
	FILE *fp = fopen(path, "rb");
	if (!fp)
		return (errno == ENOENT) ? -ENOENT : -EIO;

	struct stat sb;
	if (fstat(fileno(fp), &sb) != 0 || !S_ISREG(sb.st_mode)) {
		fclose(fp);
		return -EIO;
	}
	if (sb.st_size < (off_t)ZBH_HDR_LEN || (uint64_t)sb.st_size > ZBH_MAX_FILE) {
		fclose(fp);
		return -EBADMSG;
	}
	size_t fsz = (size_t)sb.st_size;
	uint8_t *buf = malloc(fsz);
	if (!buf) {
		fclose(fp);
		return -ENOMEM;
	}
	if (fread(buf, 1, fsz, fp) != fsz) {
		free(buf);
		fclose(fp);
		return -EIO;
	}
	fclose(fp);

	if (buf[0] != ZBH_MAGIC0 || buf[1] != ZBH_MAGIC1 ||
	    buf[2] != ZBH_MAGIC2 || buf[3] != ZBH_MAGIC3) {
		free(buf);
		return -EBADMSG;
	}
	uint16_t ver = get_le16(buf + 4);
	uint32_t stored_crc = get_le32(buf + ZBH_CRC_OFF);
	if (ver == ZBH_VERSION_V1) {
		if (zbh_crc32(buf + ZBH_HDR_LEN, fsz - ZBH_HDR_LEN) != stored_crc) {
			free(buf);
			return -EBADMSG;
		}
	} else if (ver == ZBH_VERSION_V2 || ver == ZBH_VERSION_V3) {
		if (zbh_crc32_v2(buf, fsz) != stored_crc) {
			free(buf);
			return -EBADMSG;
		}
	} else {
		free(buf);
		return -EBADMSG;
	}

	uint32_t date_ymd = get_le32(buf + 8);
	uint16_t mac_cnt = get_le16(buf + 12);
	if (!is_valid_ymd(date_ymd) || mac_cnt > SQM_HIST_MAX_MACS) {
		free(buf);
		return -EBADMSG;
	}
	tbl->date_ymd = date_ymd;
	tbl->updated_ts = get_le64(buf + 16);

	size_t off = ZBH_HDR_LEN;
	for (uint16_t i = 0; i < mac_cnt; i++) {
		if (off + ZBH_MAC_FIX_LEN > fsz) {
			free(buf);
			memset(tbl, 0, sizeof(*tbl));
			return -EBADMSG;
		}
		const uint8_t *p = buf + off;
		off += ZBH_MAC_FIX_LEN;

		uint8_t app_cnt = p[6];
		uint8_t slot_cnt = p[7];
		size_t app_rec_len = (ver >= ZBH_VERSION_V3) ? ZBH_APP_LEN_V3 : ZBH_APP_LEN;
		if (slot_cnt > ZTE_NPU_SQM_MAC_SLOTS_48 ||
		    app_cnt > ZTE_NPU_SQM_MAC_TOP_APPS ||
		    off + (size_t)slot_cnt * ZBH_SLOT_LEN + (size_t)app_cnt * app_rec_len > fsz) {
			free(buf);
			memset(tbl, 0, sizeof(*tbl));
			return -EBADMSG;
		}

		struct sqm_hist_mac tmp;
		memset(&tmp, 0, sizeof(tmp));
		memcpy(tmp.mac, p, 6);
		tmp.ipv4_be = get_le32(p + 8);
		memcpy(tmp.hostname, p + 12, 23);
		tmp.hostname[23] = '\0';
		tmp.rx_bytes = get_le64(p + 36);
		tmp.tx_bytes = get_le64(p + 44);
		tmp.rx_pkts = get_le64(p + 52);
		tmp.tx_pkts = get_le64(p + 60);

		for (uint8_t s = 0; s < slot_cnt; s++) {
			uint8_t idx = buf[off];
			uint64_t val = get_le64(buf + off + 1);
			off += ZBH_SLOT_LEN;
			if (idx < ZTE_NPU_SQM_MAC_SLOTS_48)
				tmp.slot_bytes[idx] = val;
		}
		for (uint8_t a = 0; a < app_cnt; a++) {
			tmp.apps[a].cat_id = buf[off];
			tmp.apps[a].queue = buf[off + 1];
			tmp.apps[a].app_id = get_le16(buf + off + 2);
			tmp.apps[a].hits = get_le32(buf + off + 4);
			tmp.apps[a].bytes = get_le64(buf + off + 8);
			tmp.apps[a].active_sec = (ver >= ZBH_VERSION_V3) ?
						 get_le32(buf + off + 16) : 0U;
			off += app_rec_len;
		}
		if (tbl->count < SQM_HIST_MAX_MACS)
			tbl->entries[tbl->count++] = tmp;
	}
	if (off != fsz) {
		free(buf);
		memset(tbl, 0, sizeof(*tbl));
		return -EBADMSG;
	}
	free(buf);
	return 0;
}

static int zbh_save_file(const char *path, const struct sqm_hist_table *tbl)
{
	/* Compute compact sparse binary payload size */
	size_t payload_sz = 0;
	uint16_t active_cnt = 0;

	for (uint32_t i = 0; i < tbl->count && i < SQM_HIST_MAX_MACS; i++) {
		const struct sqm_hist_mac *m = &tbl->entries[i];
		if (m->rx_bytes == 0ULL && m->tx_bytes == 0ULL)
			continue;
		active_cnt++;
		uint8_t sc = 0, ac = 0;
		for (unsigned int s = 0; s < ZTE_NPU_SQM_MAC_SLOTS_48; s++)
			if (m->slot_bytes[s] > 0ULL)
				sc++;
		for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++)
			if (m->apps[a].bytes > 0ULL || m->apps[a].hits > 0U)
				ac++;
		payload_sz += ZBH_MAC_FIX_LEN +
			      (size_t)sc * ZBH_SLOT_LEN +
			      (size_t)ac * ZBH_APP_LEN_V3;
	}

	size_t total_sz = ZBH_HDR_LEN + payload_sz;
	uint8_t *buf = calloc(1, total_sz);
	if (!buf)
		return -ENOMEM;

	size_t off = ZBH_HDR_LEN;
	for (uint32_t i = 0; i < tbl->count && i < SQM_HIST_MAX_MACS; i++) {
		const struct sqm_hist_mac *m = &tbl->entries[i];
		if (m->rx_bytes == 0ULL && m->tx_bytes == 0ULL)
			continue;
		uint8_t sc = 0, ac = 0;
		for (unsigned int s = 0; s < ZTE_NPU_SQM_MAC_SLOTS_48; s++)
			if (m->slot_bytes[s] > 0ULL)
				sc++;
		for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++)
			if (m->apps[a].bytes > 0ULL || m->apps[a].hits > 0U)
				ac++;

		uint8_t *p = buf + off;
		memcpy(p, m->mac, 6);
		p[6] = ac;
		p[7] = sc;
		put_le32(p + 8, m->ipv4_be);
		memcpy(p + 12, m->hostname, 23);
		p[35] = '\0';
		put_le64(p + 36, m->rx_bytes);
		put_le64(p + 44, m->tx_bytes);
		put_le64(p + 52, m->rx_pkts);
		put_le64(p + 60, m->tx_pkts);
		off += ZBH_MAC_FIX_LEN;

		for (unsigned int s = 0; s < ZTE_NPU_SQM_MAC_SLOTS_48; s++) {
			if (m->slot_bytes[s] > 0ULL) {
				buf[off] = (uint8_t)s;
				put_le64(buf + off + 1, m->slot_bytes[s]);
				off += ZBH_SLOT_LEN;
			}
		}
		for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++) {
			if (m->apps[a].bytes > 0ULL || m->apps[a].hits > 0U) {
				buf[off] = m->apps[a].cat_id;
				buf[off + 1] = m->apps[a].queue;
				put_le16(buf + off + 2, m->apps[a].app_id);
				put_le32(buf + off + 4, m->apps[a].hits);
				put_le64(buf + off + 8, m->apps[a].bytes);
				put_le32(buf + off + 16, m->apps[a].active_sec);
				off += ZBH_APP_LEN_V3;
			}
		}
	}

	buf[0] = ZBH_MAGIC0;
	buf[1] = ZBH_MAGIC1;
	buf[2] = ZBH_MAGIC2;
	buf[3] = ZBH_MAGIC3;
	put_le16(buf + 4, ZBH_VERSION_V3);
	put_le16(buf + 6, 0U);
	put_le32(buf + 8, tbl->date_ymd);
	put_le16(buf + 12, active_cnt);
	put_le16(buf + 14, 0U);
	put_le64(buf + 16, tbl->updated_ts);
	put_le32(buf + ZBH_CRC_OFF, zbh_crc32_v2(buf, total_sz));

	char tmp_p[432];
	int tn = snprintf(tmp_p, sizeof(tmp_p), "%s.tmp.%d", path, (int)getpid());
	if (tn <= 0 || (size_t)tn >= sizeof(tmp_p)) {
		free(buf);
		return -ENAMETOOLONG;
	}
	FILE *fp = fopen(tmp_p, "wb");
	if (!fp) {
		int err = -errno;
		free(buf);
		return err;
	}
	bool wr_ok = (fwrite(buf, 1, total_sz, fp) == total_sz) &&
		     (fflush(fp) == 0) &&
		     (fsync(fileno(fp)) == 0);
	if (fclose(fp) != 0)
		wr_ok = false;
	free(buf);
	if (!wr_ok) {
		(void)unlink(tmp_p);
		return -EIO;
	}
	if (rename(tmp_p, path) != 0) {
		int err = -errno;
		(void)unlink(tmp_p);
		return err;
	}
	zbh_fsync_parent_dir(path);
	return 0;
}

static struct sqm_hist_mac *hist_find_or_add_mac(struct sqm_hist_table *tbl,
						 const uint8_t mac[6],
						 uint64_t incoming_bytes)
{
	for (uint32_t i = 0; i < tbl->count && i < SQM_HIST_MAX_MACS; i++) {
		if (memcmp(tbl->entries[i].mac, mac, 6) == 0)
			return &tbl->entries[i];
	}
	if (tbl->count < SQM_HIST_MAX_MACS) {
		struct sqm_hist_mac *m = &tbl->entries[tbl->count++];
		memset(m, 0, sizeof(*m));
		memcpy(m->mac, mac, 6);
		return m;
	}
	/* Evict lowest-byte entry only if incoming MAC exceeds its traffic */
	uint32_t vic = 0;
	uint64_t min_b = UINT64_MAX;
	for (uint32_t i = 0; i < SQM_HIST_MAX_MACS; i++) {
		uint64_t b = sat_add_u64(tbl->entries[i].rx_bytes,
					 tbl->entries[i].tx_bytes);
		if (b < min_b) {
			min_b = b;
			vic = i;
		}
	}
	if (incoming_bytes <= min_b)
		return NULL;
	struct sqm_hist_mac *m = &tbl->entries[vic];
	memset(m, 0, sizeof(*m));
	memcpy(m->mac, mac, 6);
	return m;
}

static void hist_merge_app(struct sqm_hist_mac *dst,
			   const struct zte_npu_sqm_mac_app *src)
{
	if (src->bytes == 0ULL && src->hits == 0U)
		return;

	int free_idx = -1;
	int min_idx = 0;
	uint64_t min_b = UINT64_MAX;

	for (int i = 0; i < (int)ZTE_NPU_SQM_MAC_TOP_APPS; i++) {
		struct zte_npu_sqm_mac_app *a = &dst->apps[i];
		if (a->bytes == 0ULL && a->hits == 0U) {
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if (a->cat_id == src->cat_id && a->app_id == src->app_id) {
			a->bytes = sat_add_u64(a->bytes, src->bytes);
			a->hits = sat_add_u32(a->hits, src->hits);
			a->active_sec = sat_add_u32(a->active_sec, src->active_sec);
			a->queue = src->queue;
			return;
		}
		if (a->bytes < min_b) {
			min_b = a->bytes;
			min_idx = i;
		}
	}

	if (free_idx >= 0) {
		dst->apps[free_idx] = *src;
	} else if (src->bytes > min_b) {
		dst->apps[min_idx] = *src;
	}
}

static void hist_merge_mac_entry(struct sqm_hist_table *dst,
				 const struct sqm_hist_mac *src)
{
	if (src->rx_bytes == 0ULL && src->tx_bytes == 0ULL &&
	    src->rx_pkts == 0ULL && src->tx_pkts == 0ULL)
		return;

	struct sqm_hist_mac *m = hist_find_or_add_mac(dst, src->mac,
						      sat_add_u64(src->rx_bytes,
								  src->tx_bytes));
	if (!m)
		return;
	if (src->ipv4_be != 0U)
		m->ipv4_be = src->ipv4_be;
	if (src->hostname[0])
		snprintf(m->hostname, sizeof(m->hostname), "%.23s", src->hostname);
	m->rx_bytes = sat_add_u64(m->rx_bytes, src->rx_bytes);
	m->tx_bytes = sat_add_u64(m->tx_bytes, src->tx_bytes);
	m->rx_pkts = sat_add_u64(m->rx_pkts, src->rx_pkts);
	m->tx_pkts = sat_add_u64(m->tx_pkts, src->tx_pkts);
	for (unsigned int s = 0; s < ZTE_NPU_SQM_MAC_SLOTS_48; s++)
		m->slot_bytes[s] = sat_add_u64(m->slot_bytes[s], src->slot_bytes[s]);
	for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++)
		hist_merge_app(m, &src->apps[a]);
}

/*
 * Compute monotonic delta = live - base.
 * If a MAC is absent from base or kernel counters dropped (reboot / mac-clear),
 * delta equals full live counters. If rx_bytes+tx_bytes delta is 0, slot/app
 * deltas are strictly 0 so idle yesterday slots never leak across midnight.
 */
static void hist_compute_live_delta(const struct zte_npu_sqm_mac_rec *live,
				    uint32_t live_cnt,
				    const struct sqm_hist_table *base,
				    uint32_t today_ymd,
				    sqm_hist_host_lookup_fn lookup_fn,
				    void *lookup_ctx,
				    struct sqm_hist_table *delta_out,
				    uint64_t *total_delta_bytes_out)
{
	uint64_t tot = 0ULL;
	bool same_day = (base && base->date_ymd == today_ymd);

	memset(delta_out, 0, sizeof(*delta_out));
	delta_out->date_ymd = today_ymd;

	for (uint32_t i = 0; i < live_cnt && i < SQM_HIST_MAX_MACS; i++) {
		const struct zte_npu_sqm_mac_rec *lr = &live[i];
		const struct sqm_hist_mac *bm = NULL;

		if (base) {
			for (uint32_t j = 0; j < base->count && j < SQM_HIST_MAX_MACS; j++) {
				if (memcmp(base->entries[j].mac, lr->mac, 6) == 0) {
					bm = &base->entries[j];
					break;
				}
			}
		}

		struct sqm_hist_mac dm;
		memset(&dm, 0, sizeof(dm));
		memcpy(dm.mac, lr->mac, 6);
		dm.policy_state = lr->policy_state;
		dm.is_p2p = lr->is_p2p;
		dm.ipv4_be = lr->ipv4_be;
		dm.idle_sec = lr->idle_sec;
		if (lookup_fn)
			lookup_fn(lr->mac, dm.hostname, sizeof(dm.hostname), lookup_ctx);
		if (!dm.hostname[0] && bm && bm->hostname[0])
			snprintf(dm.hostname, sizeof(dm.hostname), "%.23s", bm->hostname);

		bool monotonic = bm &&
				 lr->rx_bytes >= bm->rx_bytes &&
				 lr->tx_bytes >= bm->tx_bytes;

		if (monotonic) {
			dm.rx_bytes = lr->rx_bytes - bm->rx_bytes;
			dm.tx_bytes = lr->tx_bytes - bm->tx_bytes;
			dm.rx_pkts = (lr->rx_pkts >= bm->rx_pkts) ?
				     (lr->rx_pkts - bm->rx_pkts) : lr->rx_pkts;
			dm.tx_pkts = (lr->tx_pkts >= bm->tx_pkts) ?
				     (lr->tx_pkts - bm->tx_pkts) : lr->tx_pkts;

			if (dm.rx_bytes == 0ULL && dm.tx_bytes == 0ULL)
				continue;

			uint64_t slot_sum = 0ULL;
			uint64_t dm_tot = sat_add_u64(dm.rx_bytes, dm.tx_bytes);
			if (!same_day) {
				for (unsigned int s = 0; s < ZTE_NPU_SQM_MAC_SLOTS_48; s++)
					slot_sum = sat_add_u64(slot_sum, lr->slot_bytes[s]);
			}
			for (unsigned int s = 0; s < ZTE_NPU_SQM_MAC_SLOTS_48; s++) {
				if (same_day) {
					dm.slot_bytes[s] = (lr->slot_bytes[s] >= bm->slot_bytes[s]) ?
							   (lr->slot_bytes[s] - bm->slot_bytes[s]) :
							   lr->slot_bytes[s];
				} else if (slot_sum <= dm_tot) {
					/* Kernel already reset slot_bytes on first post-midnight packet */
					dm.slot_bytes[s] = lr->slot_bytes[s];
				} else {
					/* No post-midnight packet yet: subtract yesterday base slots */
					dm.slot_bytes[s] = (lr->slot_bytes[s] >= bm->slot_bytes[s]) ?
							   (lr->slot_bytes[s] - bm->slot_bytes[s]) : 0ULL;
				}
			}
			for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++) {
				const struct zte_npu_sqm_mac_app *la = &lr->apps[a];
				if (la->bytes == 0ULL && la->hits == 0U)
					continue;
				const struct zte_npu_sqm_mac_app *ba = NULL;
				for (unsigned int k = 0; k < ZTE_NPU_SQM_MAC_TOP_APPS; k++) {
					if (bm->apps[k].cat_id == la->cat_id &&
					    bm->apps[k].app_id == la->app_id &&
					    (bm->apps[k].bytes > 0ULL || bm->apps[k].hits > 0U)) {
						ba = &bm->apps[k];
						break;
					}
				}
				struct zte_npu_sqm_mac_app da = *la;
				if (ba) {
					da.bytes = (la->bytes >= ba->bytes) ?
						   (la->bytes - ba->bytes) : la->bytes;
					da.hits = (la->hits >= ba->hits) ?
						  (la->hits - ba->hits) : la->hits;
					da.active_sec = (la->active_sec >= ba->active_sec) ?
							(la->active_sec - ba->active_sec) :
							la->active_sec;
				}
				if (da.bytes > 0ULL || da.hits > 0U)
					hist_merge_app(&dm, &da);
			}
		} else {
			dm.rx_bytes = lr->rx_bytes;
			dm.tx_bytes = lr->tx_bytes;
			dm.rx_pkts = lr->rx_pkts;
			dm.tx_pkts = lr->tx_pkts;
			if (dm.rx_bytes == 0ULL && dm.tx_bytes == 0ULL)
				continue;
			memcpy(dm.slot_bytes, lr->slot_bytes, sizeof(dm.slot_bytes));
			memcpy(dm.apps, lr->apps, sizeof(dm.apps));
		}

		tot = sat_add_u64(tot, sat_add_u64(dm.rx_bytes, dm.tx_bytes));
		if (delta_out->count < SQM_HIST_MAX_MACS)
			delta_out->entries[delta_out->count++] = dm;
	}

	if (total_delta_bytes_out)
		*total_delta_bytes_out = tot;
}

static void hist_build_base_from_live(const struct zte_npu_sqm_mac_rec *live,
				      uint32_t live_cnt, uint32_t today_ymd,
				      uint64_t now_ts,
				      sqm_hist_host_lookup_fn lookup_fn,
				      void *lookup_ctx,
				      struct sqm_hist_table *out)
{
	memset(out, 0, sizeof(*out));
	out->date_ymd = today_ymd;
	out->updated_ts = now_ts;
	for (uint32_t i = 0; i < live_cnt && out->count < SQM_HIST_MAX_MACS; i++) {
		const struct zte_npu_sqm_mac_rec *lr = &live[i];
		if (lr->rx_bytes == 0ULL && lr->tx_bytes == 0ULL)
			continue;
		struct sqm_hist_mac *m = &out->entries[out->count++];
		memset(m, 0, sizeof(*m));
		memcpy(m->mac, lr->mac, 6);
		m->ipv4_be = lr->ipv4_be;
		if (lookup_fn)
			lookup_fn(lr->mac, m->hostname, sizeof(m->hostname), lookup_ctx);
		m->rx_bytes = lr->rx_bytes;
		m->tx_bytes = lr->tx_bytes;
		m->rx_pkts = lr->rx_pkts;
		m->tx_pkts = lr->tx_pkts;
		memcpy(m->slot_bytes, lr->slot_bytes, sizeof(m->slot_bytes));
		memcpy(m->apps, lr->apps, sizeof(m->apps));
	}
}

static void hist_prune_expired(uint32_t today_ymd, uint32_t retain_days)
{
	/*
	 * Strict real-NTP guard: on RTC-less routers booted via sysfixtime,
	 * kernel clock has STA_UNSYNC set; NEVER delete historical .zbh files.
	 */
	if (!sqm_hist_clock_synced() || !is_valid_ymd(today_ymd) ||
	    today_ymd < 20240101U || today_ymd > 20991231U || retain_days == 0U)
		return;

	char dir_rel[384];
	const char *hist_dir = zc_rel_path(SQM_HIST_DIR_PATH, dir_rel, sizeof(dir_rel));
	DIR *dir = opendir(hist_dir);
	if (!dir)
		return;

	size_t cap = 384U, cnt = 0U;
	uint32_t *rem = malloc(cap * sizeof(*rem));
	int64_t today_d = ymd_to_days(today_ymd);
	bool unlinked_any = false;
	struct dirent *de;

	while ((de = readdir(dir)) != NULL) {
		size_t nl = strlen(de->d_name);
		if (nl != 14U || strcmp(de->d_name + 10, ".zbh") != 0)
			continue;
		char ds[11];
		memcpy(ds, de->d_name, 10);
		ds[10] = '\0';
		uint32_t ymd = 0;
		if (!sqm_hist_parse_ymd(ds, &ymd))
			continue;
		int64_t age = today_d - ymd_to_days(ymd);
		if (age >= (int64_t)retain_days) {
			char fp[416];
			format_day_path(ymd, fp, sizeof(fp));
			if (unlink(fp) == 0)
				unlinked_any = true;
			continue;
		}
		if (rem) {
			if (cnt == cap) {
				size_t ncap = cap * 2U;
				uint32_t *nr = realloc(rem, ncap * sizeof(*rem));
				if (nr) {
					rem = nr;
					cap = ncap;
				}
			}
			if (cnt < cap)
				rem[cnt++] = ymd;
		}
	}
	closedir(dir);

	if (rem && cnt > SQM_HIST_MAX_DAYS) {
		qsort(rem, cnt, sizeof(rem[0]), cmp_u32_asc);
		size_t drop = cnt - SQM_HIST_MAX_DAYS;
		for (size_t i = 0; i < drop; i++) {
			char fp[416];
			format_day_path(rem[i], fp, sizeof(fp));
			if (unlink(fp) == 0)
				unlinked_any = true;
		}
	}
	free(rem);

	if (unlinked_any) {
		char dummy[416];
		snprintf(dummy, sizeof(dummy), "%s/.sync", hist_dir);
		zbh_fsync_parent_dir(dummy);
	}
}

int sqm_hist_flush_live(const struct zte_npu_sqm_mac_rec *live,
			uint32_t live_cnt, const struct zc_uci_doc *opt_doc,
			sqm_hist_host_lookup_fn lookup_fn, void *lookup_ctx,
			bool force, bool *wrote_out)
{
	bool enabled = true;
	uint32_t flush_min = 360U, retain_days = 30U;

	if (wrote_out)
		*wrote_out = false;

	sqm_hist_load_uci_cfg(opt_doc, &enabled, &flush_min, &retain_days);
	(void)flush_min;
	if (!enabled)
		return 0;

	int64_t now_epoch = 0;
	uint32_t today_ymd = sqm_hist_today_ymd(&now_epoch);
	/* Guard against pre-NTP / STA_UNSYNC fake wall clock on RTC-less routers */
	if (!sqm_hist_clock_synced() || today_ymd < 20240101U || today_ymd > 20991231U)
		return 0;

	int ltok = sqm_hist_lock_acquire();
	if (ltok < 0)
		return ltok;

	struct sqm_hist_table *base = calloc(1, sizeof(*base));
	struct sqm_hist_table *delta = calloc(1, sizeof(*delta));
	struct sqm_hist_table *day_tbl = calloc(1, sizeof(*day_tbl));
	struct sqm_hist_table *prev_day = calloc(1, sizeof(*prev_day));
	if (!base || !delta || !day_tbl || !prev_day) {
		free(base);
		free(delta);
		free(day_tbl);
		free(prev_day);
		sqm_hist_lock_release(ltok);
		return -ENOMEM;
	}

	zbh_cleanup_stale_tmps(SQM_HIST_DIR_PATH, ".zbh.tmp.");
	zbh_cleanup_stale_tmps("/var/run", "sqm-npu-hist.base.tmp.");

	char base_rel[384];
	const char *base_path = zc_rel_path(SQM_HIST_BASE_PATH, base_rel, sizeof(base_rel));
	int b_load = zbh_load_file(base_path, base);
	if (b_load != 0 && b_load != -ENOENT && b_load != -EBADMSG) {
		int err = b_load;
		free(base);
		free(delta);
		free(day_tbl);
		free(prev_day);
		sqm_hist_lock_release(ltok);
		return err;
	}
	bool have_base = (b_load == 0);

	/*
	 * Cross-midnight 0..59s skew alignment: if flushing within 00:00:00..59
	 * right after midnight while base still anchors to yesterday late
	 * flush (<= 120s old), attribute the pre-midnight tail delta to
	 * base->date_ymd, then roll base over to today_ymd.
	 */
	uint32_t target_ymd = today_ymd;
	bool rollover_tail = false;
	if (have_base && is_valid_ymd(base->date_ymd) && base->date_ymd < today_ymd &&
	    (ymd_to_days(today_ymd) - ymd_to_days(base->date_ymd)) == 1) {
		time_t ne = (time_t)now_epoch;
		struct tm lt;
		if (localtime_r(&ne, &lt) && lt.tm_hour == 0 && lt.tm_min == 0) {
			if (base->updated_ts == 0ULL ||
			    ((uint64_t)now_epoch >= base->updated_ts &&
			     ((uint64_t)now_epoch - base->updated_ts) <= 120ULL)) {
				target_ymd = base->date_ymd;
				rollover_tail = true;
			}
		}
	}

	uint64_t delta_bytes = 0ULL;
	hist_compute_live_delta(live, live_cnt, have_base ? base : NULL,
				target_ymd, lookup_fn, lookup_ctx,
				delta, &delta_bytes);

	int rc = 0;
	uint64_t now_ts = (uint64_t)(now_epoch > 0 ? now_epoch : 0);
	bool should_write = (delta_bytes > 0ULL) &&
			    (force || rollover_tail ||
			     delta_bytes >= SQM_HIST_MIN_DIRTY_BYTES);

	if (should_write) {
		ensure_dir_parents(SQM_HIST_DIR_PATH);
		char day_path[416];
		format_day_path(target_ymd, day_path, sizeof(day_path));

		int d_load = zbh_load_file(day_path, day_tbl);
		if (d_load != 0 && d_load != -ENOENT && d_load != -EBADMSG) {
			rc = d_load;
			goto out_unlock;
		}
		bool had_prev_day = (d_load == 0);
		if (had_prev_day)
			*prev_day = *day_tbl;
		else
			memset(day_tbl, 0, sizeof(*day_tbl));

		day_tbl->date_ymd = target_ymd;
		day_tbl->updated_ts = now_ts;

		for (uint32_t i = 0; i < delta->count && i < SQM_HIST_MAX_MACS; i++)
			hist_merge_mac_entry(day_tbl, &delta->entries[i]);

		if (day_tbl->count > 1U)
			qsort(day_tbl->entries, day_tbl->count,
			      sizeof(day_tbl->entries[0]), cmp_hist_mac_desc);

		rc = zbh_save_file(day_path, day_tbl);
		if (rc == 0) {
			ensure_dir_parents("/var/run");
			hist_build_base_from_live(live, live_cnt, today_ymd,
						  now_ts,
						  lookup_fn, lookup_ctx, base);
			rc = zbh_save_file(base_path, base);
			if (rc == 0) {
				if (wrote_out)
					*wrote_out = true;
			} else {
				/* Roll back day_path so base/day never desync or double-count */
				if (had_prev_day)
					(void)zbh_save_file(day_path, prev_day);
				else
					(void)unlink(day_path);
			}
		}
	} else if (have_base && base->date_ymd != today_ymd && delta_bytes == 0ULL) {
		/* Re-anchor tmpfs base to today_ymd across idle midnight rollover */
		ensure_dir_parents("/var/run");
		hist_build_base_from_live(live, live_cnt, today_ymd, now_ts,
					  lookup_fn, lookup_ctx, base);
		(void)zbh_save_file(base_path, base);
	}

	hist_prune_expired(today_ymd, retain_days);

out_unlock:
	free(base);
	free(delta);
	free(day_tbl);
	free(prev_day);
	sqm_hist_lock_release(ltok);
	return rc;
}

static uint32_t hist_resolve_today_with_base(uint32_t today_ymd,
					     int64_t now_epoch,
					     const struct sqm_hist_table *base_tbl)
{
	if (today_ymd >= 20240101U && today_ymd <= 20991231U)
		return today_ymd;
	if (!base_tbl || !is_valid_ymd(base_tbl->date_ymd) ||
	    base_tbl->date_ymd < 20240101U || base_tbl->date_ymd > 20991231U)
		return 0U;
	/*
	 * Tmpfs base proves NTP synced during this boot; recover wall date if
	 * adjtimex temporarily reports STA_UNSYNC so persisted today.zbh is
	 * never hidden while base is still subtracted from live counters.
	 */
	uint32_t wall_ymd = hist_wall_ymd_from_epoch(now_epoch);
	return (wall_ymd >= base_tbl->date_ymd) ? wall_ymd : base_tbl->date_ymd;
}

int sqm_hist_query_range(const struct zte_npu_sqm_mac_rec *live,
			 uint32_t live_cnt, const struct zc_uci_doc *opt_doc,
			 uint32_t start_ymd, uint32_t end_ymd,
			 struct sqm_hist_table *out_tbl,
			 struct sqm_hist_meta *out_meta)
{
	int rc = 0;
	uint32_t *all_dates = NULL;
	struct sqm_hist_table *tmp = NULL;
	struct sqm_hist_table *base_tbl = NULL;
	bool have_base = false;

	memset(out_tbl, 0, sizeof(*out_tbl));
	memset(out_meta, 0, sizeof(*out_meta));

	sqm_hist_load_uci_cfg(opt_doc, &out_meta->enabled,
			      &out_meta->flush_min, &out_meta->retain_days);

	int ltok = sqm_hist_lock_acquire_shared();
	if (ltok < 0)
		return ltok;

	base_tbl = calloc(1, sizeof(*base_tbl));
	if (!base_tbl) {
		rc = -ENOMEM;
		goto out_unlock;
	}
	{
		char base_rel[384];
		have_base = (zbh_load_file(zc_rel_path(SQM_HIST_BASE_PATH,
						       base_rel,
						       sizeof(base_rel)),
					   base_tbl) == 0);
	}

	int64_t now_epoch = 0;
	uint32_t today_ymd = sqm_hist_today_ymd(&now_epoch);
	if (today_ymd == 0U && have_base)
		today_ymd = hist_resolve_today_with_base(today_ymd, now_epoch, base_tbl);
	out_meta->today_ymd = today_ymd;

	bool default_today_query = (start_ymd == 0U && end_ymd == 0U);
	if (default_today_query) {
		start_ymd = today_ymd;
		end_ymd = today_ymd;
	} else if (start_ymd > 0U && end_ymd == 0U) {
		end_ymd = start_ymd;
	} else if (start_ymd == 0U && end_ymd > 0U) {
		start_ymd = end_ymd;
	}
	if (start_ymd > end_ymd) {
		uint32_t t = start_ymd;
		start_ymd = end_ymd;
		end_ymd = t;
	}
	out_meta->range_start_ymd = start_ymd;
	out_meta->range_end_ymd = end_ymd;

	/*
	 * Collect ALL valid .zbh dates first, sort ascending by date, and only
	 * then truncate oldest entries if > SQM_HIST_MAX_DAYS (366).
	 */
	size_t all_cap = 384U, all_cnt = 0U;
	all_dates = malloc(all_cap * sizeof(*all_dates));
	if (!all_dates) {
		rc = -ENOMEM;
		goto out_unlock;
	}

	char dir_rel[384];
	DIR *dir = opendir(zc_rel_path(SQM_HIST_DIR_PATH, dir_rel, sizeof(dir_rel)));
	if (dir) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL) {
			size_t nl = strlen(de->d_name);
			if (nl != 14U || strcmp(de->d_name + 10, ".zbh") != 0)
				continue;
			char ds[11];
			memcpy(ds, de->d_name, 10);
			ds[10] = '\0';
			uint32_t ymd = 0;
			if (!sqm_hist_parse_ymd(ds, &ymd))
				continue;
			char fp[416];
			format_day_path(ymd, fp, sizeof(fp));
			struct stat sb;
			if (stat(fp, &sb) == 0 && S_ISREG(sb.st_mode)) {
				out_meta->storage_bytes = sat_add_u64(out_meta->storage_bytes,
								      (uint64_t)sb.st_size);
				if ((uint64_t)sb.st_mtime > out_meta->last_flush_ts)
					out_meta->last_flush_ts = (uint64_t)sb.st_mtime;
				if (all_cnt == all_cap) {
					size_t ncap = all_cap * 2U;
					uint32_t *nd = realloc(all_dates, ncap * sizeof(*all_dates));
					if (!nd) {
						closedir(dir);
						rc = -ENOMEM;
						goto out_unlock;
					}
					all_dates = nd;
					all_cap = ncap;
				}
				all_dates[all_cnt++] = ymd;
			}
		}
		closedir(dir);
	}
	if (all_cnt > 1U)
		qsort(all_dates, all_cnt, sizeof(all_dates[0]), cmp_u32_asc);

	size_t keep_off = (all_cnt > SQM_HIST_MAX_DAYS) ?
			  (all_cnt - SQM_HIST_MAX_DAYS) : 0U;
	out_meta->days_count = (uint32_t)(all_cnt - keep_off);
	for (uint32_t i = 0; i < out_meta->days_count; i++)
		out_meta->dates[i] = all_dates[keep_off + i];

	/* Stream matching day files one at a time (bounded single-day heap) */
	tmp = calloc(1, sizeof(*tmp));
	if (!tmp) {
		rc = -ENOMEM;
		goto out_unlock;
	}

	for (size_t i = keep_off; i < all_cnt; i++) {
		uint32_t ymd = all_dates[i];
		if (ymd < start_ymd || ymd > end_ymd)
			continue;
		char fp[416];
		format_day_path(ymd, fp, sizeof(fp));
		if (zbh_load_file(fp, tmp) != 0)
			continue;
		if (tmp->updated_ts > out_meta->last_flush_ts)
			out_meta->last_flush_ts = tmp->updated_ts;

		uint64_t drx = 0ULL, dtx = 0ULL;
		for (uint32_t m = 0; m < tmp->count && m < SQM_HIST_MAX_MACS; m++) {
			drx = sat_add_u64(drx, tmp->entries[m].rx_bytes);
			dtx = sat_add_u64(dtx, tmp->entries[m].tx_bytes);
			hist_merge_mac_entry(out_tbl, &tmp->entries[m]);
		}
		if (out_meta->daily_count < SQM_HIST_MAX_DAYS) {
			out_meta->daily[out_meta->daily_count].date_ymd = ymd;
			out_meta->daily[out_meta->daily_count].rx_bytes = drx;
			out_meta->daily[out_meta->daily_count].tx_bytes = dtx;
			out_meta->daily_count++;
		}
	}
	free(all_dates);
	all_dates = NULL;

	/*
	 * Merge live kernel delta ONLY for default live/today queries or when
	 * a valid synced today_ymd falls inside [start_ymd, end_ymd].
	 * Always consult SQM_HIST_BASE_PATH even if history_enabled was toggled
	 * to 0 intraday so already-flushed today.zbh bytes are never double-counted.
	 */
	bool incl_today = default_today_query ?
			  true :
			  (today_ymd >= 20240101U && today_ymd <= 20991231U &&
			   start_ymd <= today_ymd && today_ymd <= end_ymd);
	if (incl_today && live && live_cnt > 0U) {
		struct sqm_hist_table *delta = calloc(1, sizeof(*delta));
		if (delta) {
			hist_compute_live_delta(live, live_cnt,
						have_base ? base_tbl : NULL,
						today_ymd, NULL, NULL,
						delta, NULL);

			uint64_t lrx = 0ULL, ltx = 0ULL;
			for (uint32_t i = 0; i < delta->count && i < SQM_HIST_MAX_MACS; i++) {
				lrx = sat_add_u64(lrx, delta->entries[i].rx_bytes);
				ltx = sat_add_u64(ltx, delta->entries[i].tx_bytes);
				hist_merge_mac_entry(out_tbl, &delta->entries[i]);
			}

			/* Overlay live policy_state / is_p2p / idle_sec / live IPv4 */
			for (uint32_t i = 0; i < live_cnt && i < SQM_HIST_MAX_MACS; i++) {
				for (uint32_t j = 0; j < out_tbl->count; j++) {
					if (memcmp(out_tbl->entries[j].mac, live[i].mac, 6) == 0) {
						out_tbl->entries[j].policy_state = live[i].policy_state;
						out_tbl->entries[j].is_p2p = live[i].is_p2p;
						out_tbl->entries[j].idle_sec = live[i].idle_sec;
						if (live[i].ipv4_be != 0U)
							out_tbl->entries[j].ipv4_be = live[i].ipv4_be;
						break;
					}
				}
			}

			if (today_ymd >= 20240101U && today_ymd <= 20991231U &&
			    (lrx > 0ULL || ltx > 0ULL)) {
				bool found_day = false;
				for (uint32_t d = 0; d < out_meta->daily_count; d++) {
					if (out_meta->daily[d].date_ymd == today_ymd) {
						out_meta->daily[d].rx_bytes =
							sat_add_u64(out_meta->daily[d].rx_bytes, lrx);
						out_meta->daily[d].tx_bytes =
							sat_add_u64(out_meta->daily[d].tx_bytes, ltx);
						found_day = true;
						break;
					}
				}
				if (!found_day && out_meta->daily_count < SQM_HIST_MAX_DAYS) {
					out_meta->daily[out_meta->daily_count].date_ymd = today_ymd;
					out_meta->daily[out_meta->daily_count].rx_bytes = lrx;
					out_meta->daily[out_meta->daily_count].tx_bytes = ltx;
					out_meta->daily_count++;
				}
			}
			free(delta);
		}
	}

	if (out_tbl->count > 1U)
		qsort(out_tbl->entries, out_tbl->count,
		      sizeof(out_tbl->entries[0]), cmp_hist_mac_desc);

out_unlock:
	free(all_dates);
	free(tmp);
	free(base_tbl);
	sqm_hist_lock_release(ltok);
	return rc;
}

int sqm_hist_clear_range(uint32_t start_ymd, uint32_t end_ymd,
			 uint32_t *deleted_files_out,
			 uint64_t *freed_bytes_out,
			 bool *includes_today_out)
{
	int ltok = sqm_hist_lock_acquire();
	if (ltok < 0)
		return ltok;

	uint32_t del_cnt = 0U;
	uint64_t freed = 0ULL;
	int64_t now_epoch = 0;
	uint32_t today_ymd = sqm_hist_today_ymd(&now_epoch);
	if (today_ymd == 0U) {
		struct sqm_hist_table *bt = calloc(1, sizeof(*bt));
		if (bt) {
			char brel[384];
			if (zbh_load_file(zc_rel_path(SQM_HIST_BASE_PATH,
						      brel, sizeof(brel)),
					  bt) == 0)
				today_ymd = hist_resolve_today_with_base(0U, now_epoch, bt);
			free(bt);
		}
	}

	if (start_ymd > end_ymd) {
		uint32_t t = start_ymd;
		start_ymd = end_ymd;
		end_ymd = t;
	}

	bool clear_all = (start_ymd <= 20000101U && end_ymd >= 20991231U);
	bool incl_today = clear_all ||
			  (today_ymd >= 20240101U && today_ymd <= 20991231U &&
			   start_ymd <= today_ymd && today_ymd <= end_ymd);

	char dir_rel[384];
	const char *hist_dir = zc_rel_path(SQM_HIST_DIR_PATH, dir_rel, sizeof(dir_rel));
	DIR *dir = opendir(hist_dir);
	if (dir) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL) {
			size_t nl = strlen(de->d_name);
			if (nl != 14U || strcmp(de->d_name + 10, ".zbh") != 0)
				continue;
			char ds[11];
			memcpy(ds, de->d_name, 10);
			ds[10] = '\0';
			uint32_t ymd = 0;
			if (!sqm_hist_parse_ymd(ds, &ymd))
				continue;
			if (ymd < start_ymd || ymd > end_ymd)
				continue;
			char fp[416];
			format_day_path(ymd, fp, sizeof(fp));
			struct stat sb;
			uint64_t sz = (stat(fp, &sb) == 0 && S_ISREG(sb.st_mode)) ?
				      (uint64_t)sb.st_size : 0ULL;
			if (unlink(fp) == 0) {
				del_cnt++;
				freed = sat_add_u64(freed, sz);
			}
		}
		closedir(dir);
		if (del_cnt > 0U) {
			char dummy[416];
			snprintf(dummy, sizeof(dummy), "%s/.sync", hist_dir);
			zbh_fsync_parent_dir(dummy);
		}
	}

	if (incl_today) {
		char base_rel[384];
		(void)unlink(zc_rel_path(SQM_HIST_BASE_PATH, base_rel, sizeof(base_rel)));
	}

	if (deleted_files_out)
		*deleted_files_out = del_cnt;
	if (freed_bytes_out)
		*freed_bytes_out = freed;
	if (includes_today_out)
		*includes_today_out = incl_today;
	sqm_hist_lock_release(ltok);
	return 0;
}

static bool remove_mac_from_file(const char *path, const uint8_t mac[6])
{
	struct sqm_hist_table *tbl = calloc(1, sizeof(*tbl));
	if (!tbl)
		return false;

	if (zbh_load_file(path, tbl) != 0) {
		free(tbl);
		return false;
	}

	bool found = false;
	for (uint32_t i = 0; i < tbl->count; i++) {
		if (memcmp(tbl->entries[i].mac, mac, 6) == 0) {
			if (i + 1U < tbl->count)
				memmove(&tbl->entries[i], &tbl->entries[i + 1U],
					(tbl->count - i - 1U) * sizeof(tbl->entries[0]));
			tbl->count--;
			found = true;
			break;
		}
	}
	if (found) {
		if (tbl->count == 0U) {
			(void)unlink(path);
			zbh_fsync_parent_dir(path);
		} else {
			(void)zbh_save_file(path, tbl);
		}
	}
	free(tbl);
	return found;
}

int sqm_hist_clear_today_mac(const uint8_t mac[6])
{
	int ltok = sqm_hist_lock_acquire();
	if (ltok < 0)
		return ltok;

	int64_t now_epoch = 0;
	uint32_t today_ymd = sqm_hist_today_ymd(&now_epoch);
	char base_rel[384];
	const char *base_path = zc_rel_path(SQM_HIST_BASE_PATH, base_rel, sizeof(base_rel));
	if (today_ymd == 0U) {
		struct sqm_hist_table *bt = calloc(1, sizeof(*bt));
		if (bt) {
			if (zbh_load_file(base_path, bt) == 0)
				today_ymd = hist_resolve_today_with_base(0U, now_epoch, bt);
			free(bt);
		}
	}
	(void)remove_mac_from_file(base_path, mac);

	if (today_ymd >= 20240101U) {
		char day_path[416];
		format_day_path(today_ymd, day_path, sizeof(day_path));
		(void)remove_mac_from_file(day_path, mac);
	}
	sqm_hist_lock_release(ltok);
	return 0;
}
