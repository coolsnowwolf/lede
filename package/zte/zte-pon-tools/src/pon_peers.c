/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Persistent, deduplicated list of the ONUs seen on this PON port.
 *
 * The kernel keeps one entry per serial number since it was loaded. This merges
 * that snapshot into a file which survives reboots.
 *
 * Merging is idempotent: the registrations of the running kernel table (epoch)
 * are kept apart from those of earlier ones, so the same snapshot can be merged
 * any number of times, by the daemon and by zte-ponctl.
 */
#include "zte_pond.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PEERS_MAGIC		"zte-pon-peers 2"
#define PEERS_MAX		512U
/* A clock step (NTP after boot) larger than this corrects the stored times */
#define PEERS_CLOCK_STEP_S	60
/* Counters and last-seen times alone are written at most this often */
#define PEERS_MINOR_SAVE_S	3600

struct peer_rec {
	uint8_t sn[8];		/* 4 ASCII characters (vendor), 4 bytes */
	uint8_t mode;		/* enum zte_pon_mode */
	uint16_t onu_id;
	uint32_t regs_prev;	/* registrations in earlier epochs */
	uint32_t regs_cur;	/* registrations in the current epoch */
	int64_t first;		/* wall clock, seconds */
	int64_t last;
	bool self;
	bool replaced;
};

struct peer_db {
	uint64_t epoch;
	size_t count;
	struct peer_rec recs[PEERS_MAX];
	bool dirty;		/* an ONU was added or got another ONU-ID */
	bool dirty_minor;	/* only counters or last-seen times changed */
};

/* The way it is printed on the label: ZTEG12345678 */
static void peer_sn_str(const uint8_t sn[8], char out[17])
{
	int i;

	for (i = 0; i < 4; i++) {
		if (!isalnum(sn[i])) {
			zte_bytes_to_hex(sn, 8, out, true);
			return;
		}
	}
	memcpy(out, sn, 4);
	zte_bytes_to_hex(&sn[4], 4, &out[4], true);
}

/* XG-PON and XGS-PON ONUs share one OLT channel and its ONU-IDs, GPON does not */
static bool peer_same_channel(uint8_t a, uint8_t b)
{
	return (a == ZTE_PON_MODE_GPON) == (b == ZTE_PON_MODE_GPON);
}

static struct peer_rec *peer_find(struct peer_db *db, const uint8_t sn[8])
{
	size_t i;

	for (i = 0; i < db->count; i++) {
		if (!memcmp(db->recs[i].sn, sn, sizeof(db->recs[i].sn)))
			return &db->recs[i];
	}
	return NULL;
}

static struct peer_rec *peer_add(struct peer_db *db, const uint8_t sn[8])
{
	struct peer_rec *r;
	size_t i;

	if (db->count < PEERS_MAX) {
		r = &db->recs[db->count++];
	} else {
		r = &db->recs[0];
		for (i = 1; i < db->count; i++) {
			if (db->recs[i].last < r->last)
				r = &db->recs[i];
		}
	}
	memset(r, 0, sizeof(*r));
	memcpy(r->sn, sn, sizeof(r->sn));
	db->dirty = true;
	return r;
}

static void peer_set_id(struct peer_db *db, struct peer_rec *r, uint8_t mode,
			uint16_t onu_id)
{
	if (r->onu_id != onu_id || !peer_same_channel(r->mode, mode))
		db->dirty = true;
	r->onu_id = onu_id;
	r->mode = mode;
}

static void peers_load(struct peer_db *db, const char *path)
{
	char line[160], sn[17];
	FILE *fp;

	memset(db, 0, sizeof(*db));
	fp = fopen(path, "re");
	if (!fp)
		return;
	if (!fgets(line, sizeof(line), fp) ||
	    strncmp(line, PEERS_MAGIC "\n", sizeof(PEERS_MAGIC)) != 0) {
		fclose(fp);
		return;
	}
	while (fgets(line, sizeof(line), fp)) {
		struct peer_rec r;
		unsigned int mode, onu_id;

		if (sscanf(line, "epoch %" SCNx64, &db->epoch) == 1)
			continue;
		memset(&r, 0, sizeof(r));
		if (sscanf(line, "onu %16s %u %u %" SCNu32 " %" SCNu32
			   " %" SCNd64 " %" SCNd64, sn, &mode, &onu_id,
			   &r.regs_prev, &r.regs_cur, &r.first, &r.last) != 7 ||
		    mode > 0xffU || onu_id > 0xffffU ||
		    !zte_parse_sn_8b(sn, r.sn))
			continue;
		r.mode = (uint8_t)mode;
		r.onu_id = (uint16_t)onu_id;
		if (db->count < PEERS_MAX && !peer_find(db, r.sn))
			db->recs[db->count++] = r;
	}
	fclose(fp);
}

static int peers_save(const struct peer_db *db, const char *path)
{
	char tmp[128], sn[17];
	FILE *fp;
	size_t i;
	int fd, err = 0;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	fp = fdopen(fd, "w");
	if (!fp) {
		err = -errno;
		close(fd);
		unlink(tmp);
		return err;
	}
	fprintf(fp, PEERS_MAGIC "\nepoch %016" PRIx64 "\n", db->epoch);
	for (i = 0; i < db->count; i++) {
		const struct peer_rec *r = &db->recs[i];

		peer_sn_str(r->sn, sn);
		fprintf(fp, "onu %s %u %u %" PRIu32 " %" PRIu32 " %" PRId64
			" %" PRId64 "\n", sn, r->mode, r->onu_id, r->regs_prev,
			r->regs_cur, r->first, r->last);
	}
	if (fflush(fp) != 0 || fsync(fd) != 0)
		err = -EIO;
	if (fclose(fp) != 0)
		err = -EIO;
	if (!err && rename(tmp, path) != 0)
		err = -errno;
	if (err)
		unlink(tmp);
	return err;
}

static void peers_merge(struct peer_db *db, const struct zte_pon_peers *k,
			const struct zte_pon_info *info, int64_t now)
{
	uint8_t self_sn[8];
	uint32_t i, n;
	size_t j;

	if (db->epoch != k->epoch) {
		for (j = 0; j < db->count; j++) {
			db->recs[j].regs_prev += db->recs[j].regs_cur;
			db->recs[j].regs_cur = 0;
		}
		db->epoch = k->epoch;
		db->dirty_minor = true;
	}

	n = k->count < ZTE_PON_MAX_PEERS ? k->count : ZTE_PON_MAX_PEERS;
	for (i = 0; i < n; i++) {
		const struct zte_pon_peer *p = &k->peers[i];
		struct peer_rec *r = peer_find(db, p->sn);
		int64_t first = now - (int64_t)((k->now_ns - p->first_ns) / 1000000000ULL);
		int64_t last = now - (int64_t)((k->now_ns - p->last_ns) / 1000000000ULL);

		if (!r) {
			r = peer_add(db, p->sn);
			r->first = first;
			r->mode = p->pon_mode;
		} else if (!r->regs_prev && r->regs_cur &&
			   llabs(r->first - first) > PEERS_CLOCK_STEP_S) {
			/* First seen in this epoch, before the clock was set */
			r->first = first;
			db->dirty_minor = true;
		}
		peer_set_id(db, r, p->pon_mode, p->onu_id);
		if (r->regs_cur != p->reg_cnt ||
		    llabs(r->last - last) > PEERS_CLOCK_STEP_S)
			db->dirty_minor = true;
		r->regs_cur = p->reg_cnt;
		r->last = last > r->first ? last : r->first;
	}

	/* Our own assignment may predate the table, e.g. after clearing it */
	if (!zte_mode_is_epon(info->pon_mode) &&
	    zte_parse_sn_8b(info->sn, self_sn)) {
		struct peer_rec *r = peer_find(db, self_sn);

		if (info->onu_state == 5U) {
			if (!r) {
				r = peer_add(db, self_sn);
				r->mode = info->pon_mode;
				r->first = now;
				r->last = now;
			}
			peer_set_id(db, r, info->pon_mode, info->onu_id);
		}
		if (r)
			r->self = true;
	}

	/*
	 * An ONU-ID belongs to one ONU at a time. Whoever got it last holds it,
	 * the previous holder was swapped for a new unit or moved away.
	 */
	for (j = 0; j < db->count; j++) {
		struct peer_rec *a = &db->recs[j];
		size_t m;

		a->replaced = false;
		if (a->self && info->onu_state == 5U)
			continue;
		for (m = 0; m < db->count && !a->replaced; m++) {
			const struct peer_rec *b = &db->recs[m];

			if (m == j || a->onu_id != b->onu_id ||
			    !peer_same_channel(a->mode, b->mode))
				continue;
			a->replaced = (b->self && info->onu_state == 5U) ||
				      b->last > a->last ||
				      (b->last == a->last && m > j);
		}
	}
}

static int peers_lock(bool wait)
{
	int fd = open(ZTE_PON_PEERS_LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600);

	if (fd < 0)
		return -errno;
	if (flock(fd, LOCK_EX | (wait ? 0 : LOCK_NB)) != 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	return fd;
}

static bool peers_save_due(const struct peer_db *db, const char *path,
			   int64_t now, bool flush)
{
	struct stat st;

	if (db->dirty)
		return true;
	if (!db->dirty_minor)
		return false;
	return flush || stat(path, &st) != 0 ||
	       llabs(now - (int64_t)st.st_mtime) >= PEERS_MINOR_SAVE_S;
}

/* Read the kernel table, merge it into the file. Caller frees *db_out. */
static int peers_update(int pon_fd, bool wait, bool flush,
			struct peer_db **db_out, struct zte_pon_peers **k_out,
			struct zte_pon_info *info)
{
	struct zte_pon_peers *k = calloc(1, sizeof(*k));
	struct peer_db *db = calloc(1, sizeof(*db));
	int64_t now;
	int lock, err = 0;

	*db_out = NULL;
	*k_out = NULL;
	if (!k || !db) {
		free(k);
		free(db);
		return -ENOMEM;
	}
	lock = peers_lock(wait);
	if (lock < 0) {
		err = lock;
		goto out;
	}
	if (ioctl(pon_fd, ZTE_PON_IOC_GET_INFO, info) < 0 ||
	    ioctl(pon_fd, ZTE_PON_IOC_GET_PEERS, k) < 0) {
		err = -errno;
		goto out_unlock;
	}
	now = (int64_t)time(NULL);
	peers_load(db, ZTE_PON_PEERS_FILE);
	peers_merge(db, k, info, now);
	if (peers_save_due(db, ZTE_PON_PEERS_FILE, now, flush))
		err = peers_save(db, ZTE_PON_PEERS_FILE);

out_unlock:
	close(lock);
out:
	if (err) {
		free(k);
		free(db);
		return err;
	}
	*db_out = db;
	*k_out = k;
	return 0;
}

int zte_peers_sync(int pon_fd, bool flush)
{
	struct zte_pon_info info = { 0 };
	struct zte_pon_peers *k;
	struct peer_db *db;
	int err;

	/* Never block the OMCI loop on zte-ponctl */
	err = peers_update(pon_fd, false, flush, &db, &k, &info);
	free(k);
	free(db);
	return err;
}

int zte_peers_clear(int pon_fd)
{
	int lock = peers_lock(true);
	int err = 0;

	if (lock < 0)
		return lock;
	if (ioctl(pon_fd, ZTE_PON_IOC_CLEAR_PEERS) < 0)
		err = -errno;
	else if (unlink(ZTE_PON_PEERS_FILE) != 0 && errno != ENOENT)
		err = -errno;
	close(lock);
	return err;
}

static int peer_cmp(const void *pa, const void *pb)
{
	const struct peer_rec *a = pa, *b = pb;

	if (a->replaced != b->replaced)
		return a->replaced ? 1 : -1;
	if (a->onu_id != b->onu_id)
		return a->onu_id < b->onu_id ? -1 : 1;
	return (a->last < b->last) - (a->last > b->last);
}

static void peers_format_json(struct peer_db *db, const struct zte_pon_peers *k,
			      const struct zte_pon_info *info,
			      struct zte_strbuf *sb)
{
	uint32_t active = 0, replaced = 0;
	int64_t since = 0;
	bool comma = false;
	size_t i;

	qsort(db->recs, db->count, sizeof(db->recs[0]), peer_cmp);
	for (i = 0; i < db->count; i++) {
		const struct peer_rec *r = &db->recs[i];

		if (!peer_same_channel(r->mode, info->pon_mode))
			continue;
		if (r->replaced)
			replaced++;
		else
			active++;
		if (!since || r->first < since)
			since = r->first;
	}

	sb_puts(sb, "{\"supported\":true,\"mode\":");
	sb_put_json_str(sb, zte_mode_to_str(info->pon_mode));
	sb_appendf(sb, ",\"count\":%u,\"replaced\":%u,\"since\":%" PRId64
		   ",\"assign_rx\":%u,\"assign_bad\":%u,\"foreign_rx\":%u"
		   ",\"unconfirmed\":%u,\"evicted\":%u,\"peers\":[",
		   active, replaced, since, k->assign_rx, k->assign_bad,
		   k->foreign_rx, k->unconfirmed, k->evicted);
	for (i = 0; i < db->count; i++) {
		const struct peer_rec *r = &db->recs[i];
		char sn[17];

		if (!peer_same_channel(r->mode, info->pon_mode))
			continue;
		peer_sn_str(r->sn, sn);
		sb_appendf(sb, "%s{\"sn\":\"%s\"", comma ? "," : "", sn);
		sb_appendf(sb, ",\"onu_id\":%u,\"regs\":%u,\"first\":%" PRId64
			   ",\"last\":%" PRId64 ",\"self\":%s,\"replaced\":%s}",
			   r->onu_id, r->regs_prev + r->regs_cur, r->first,
			   r->last, r->self ? "true" : "false",
			   r->replaced ? "true" : "false");
		comma = true;
	}
	sb_puts(sb, "]}");
}

static void peer_time_str(int64_t t, char *out, size_t sz)
{
	time_t tt = (time_t)t;
	struct tm tm;

	if (!localtime_r(&tt, &tm) || !strftime(out, sz, "%Y-%m-%d %H:%M", &tm))
		snprintf(out, sz, "-");
}

static void peers_print(struct peer_db *db, const struct zte_pon_peers *k,
			const struct zte_pon_info *info)
{
	uint32_t active = 0, replaced = 0;
	size_t i;

	qsort(db->recs, db->count, sizeof(db->recs[0]), peer_cmp);
	printf("%-7s %-17s %-5s %-17s %-17s %s\n", "ONU_ID", "SN", "REGS",
	       "FIRST_SEEN", "LAST_REGISTERED", "NOTE");
	for (i = 0; i < db->count; i++) {
		const struct peer_rec *r = &db->recs[i];
		char first[24], last[24], sn[17];

		if (!peer_same_channel(r->mode, info->pon_mode))
			continue;
		if (r->replaced)
			replaced++;
		else
			active++;
		peer_time_str(r->first, first, sizeof(first));
		peer_time_str(r->last, last, sizeof(last));
		peer_sn_str(r->sn, sn);
		printf("%-7u %-17s %-5u %-17s %-17s %s\n", r->onu_id, sn,
		       r->regs_prev + r->regs_cur, first, last,
		       r->self ? "this unit" : r->replaced ? "replaced" : "");
	}
	printf("\nONUs found on this %s port: %u (including this unit), %u replaced\n",
	       zte_mode_to_str(info->pon_mode), active, replaced);
	printf("Since load: %u assignments heard (%u bad), %u PLOAM to other ONUs, %u SN unconfirmed\n",
	       k->assign_rx, k->assign_bad, k->foreign_rx, k->unconfirmed);
}

int zte_peers_show(int pon_fd, bool as_json)
{
	struct zte_pon_info info = { 0 };
	struct zte_pon_peers *k;
	struct zte_strbuf sb;
	struct peer_db *db;
	int err;

	err = peers_update(pon_fd, true, false, &db, &k, &info);
	if (err)
		return err;
	if (zte_mode_is_epon(info.pon_mode)) {
		free(k);
		free(db);
		return -EOPNOTSUPP;
	}
	if (as_json) {
		sb_init(&sb, 4096);
		peers_format_json(db, k, &info, &sb);
		if (sb.oom || !sb.buf)
			err = -ENOMEM;
		else
			puts(sb.buf);
		sb_free(&sb);
	} else {
		peers_print(db, k, &info);
	}
	free(k);
	free(db);
	return err;
}
