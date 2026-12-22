// SPDX-License-Identifier: GPL-2.0-only
/*
 * pon_calib_jffs2.c - Read-only CRC32-verified JFFS2 extractor & split-MTD
 *                     calibration staging helper for zte-pon-calibrate.
 *
 * Linked ONLY into zte-pon-calibrate so zte-pond and zte-ponctl remain 100%
 * free of libz (-lz) runtime dependencies.
 *
 * Handles Syzygy prod-single-104 on ZX279132 G7615 CT where OEM 4 MiB
 * mtd3_parameter_tags (0x500000..0x900000) is split into 2 MiB "parameter tags"
 * + 2 MiB "wlan":
 *  - Returns 0 immediately (zero flash/RAM overhead and zero cross-FS inode
 *    collision) when either partition is missing, all-0xFF (normal CT vid=91/
 *    vid=141), raw MT7916 EEPROM, or when both partitions are independent
 *    self-contained JFFS2 filesystems (CU / F7005MV3 where 100% of dirents
 *    and inodes resolve within their own partition).
 *  - Only concatenates part_a + part_b in RAM when unresolved split-JFFS2
 *    dirents/inodes exist across the 2 MiB boundary, staging BOSA calibration
 *    files (<= 64 KiB, skipping large Wi-Fi caldata) into stage_dir.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "zte_pond.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef __linux__
#include <mtd/mtd-user.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#endif
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

#define JFFS2_MAGIC_BITMASK		0x1985U
#define JFFS2_NODETYPE_DIRENT		0xe001U
#define JFFS2_NODETYPE_INODE		0xe002U

#define JFFS2_COMPR_NONE		0x00U
#define JFFS2_COMPR_ZERO		0x01U
#define JFFS2_COMPR_RTIME		0x02U
#define JFFS2_COMPR_ZLIB		0x06U

#define MAX_JFFS2_PART_BYTES		(4U * 1024U * 1024U)
#define MAX_JFFS2_STAGE_PART_BYTES	(16U * 1024U * 1024U)
#define MAX_JFFS2_EXTRACT_BYTES		(256U * 1024U)
#define MAX_CALIB_STAGE_FILE_BYTES	(64U * 1024U)
#define MAX_JFFS2_DIRENTS		256U

struct jffs2_unknown_node {
	uint16_t magic;
	uint16_t nodetype;
	uint32_t totlen;
	uint32_t hdr_crc;
} __attribute__((packed));

struct jffs2_raw_dirent {
	uint16_t magic;
	uint16_t nodetype;
	uint32_t totlen;
	uint32_t hdr_crc;
	uint32_t pino;
	uint32_t version;
	uint32_t ino;
	uint32_t mctime;
	uint8_t  nsize;
	uint8_t  type;
	uint8_t  unused[2];
	uint32_t node_crc;
	uint32_t name_crc;
} __attribute__((packed));

struct jffs2_raw_inode {
	uint16_t magic;
	uint16_t nodetype;
	uint32_t totlen;
	uint32_t hdr_crc;
	uint32_t ino;
	uint32_t version;
	uint32_t mode;
	uint16_t uid;
	uint16_t gid;
	uint32_t isize;
	uint32_t atime;
	uint32_t mtime;
	uint32_t ctime;
	uint32_t offset;
	uint32_t csize;
	uint32_t dsize;
	uint8_t  compr;
	uint8_t  usercompr;
	uint16_t flags;
	uint32_t data_crc;
	uint32_t node_crc;
} __attribute__((packed));

struct jffs2_frag {
	uint32_t version;
	uint32_t isize;
	uint32_t offset;
	uint32_t csize;
	uint32_t dsize;
	uint8_t  compr;
	const uint8_t *data;
};

struct jffs2_dirent_rec {
	uint32_t pino;
	uint32_t ino;
	uint32_t version;
	uint8_t  type;
	char     name[64];
};

static uint32_t g_jffs2_crc_tbl[256];
static bool g_jffs2_crc_ready;

static void jffs2_crc_init(void)
{
	if (g_jffs2_crc_ready)
		return;
	for (uint32_t i = 0; i < 256U; i++) {
		uint32_t c = i;
		for (uint32_t j = 0; j < 8U; j++)
			c = (c & 1U) ? (0xedb88320U ^ (c >> 1)) : (c >> 1);
		g_jffs2_crc_tbl[i] = c;
	}
	g_jffs2_crc_ready = true;
}

static uint32_t jffs2_crc32_calc(const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	uint32_t crc = 0U;

	jffs2_crc_init();
	for (size_t i = 0; i < len; i++)
		crc = g_jffs2_crc_tbl[(crc ^ p[i]) & 0xffU] ^ (crc >> 8);
	return crc;
}

static int jffs2_rtime_decomp(const uint8_t *in, uint8_t *out,
			      uint32_t srclen, uint32_t dstlen)
{
	uint16_t positions[256];
	uint32_t outpos = 0U, pos = 0U;

	memset(positions, 0, sizeof(positions));
	while (outpos < dstlen) {
		uint8_t val, rep;
		uint32_t back;

		if (pos >= srclen)
			return -1;
		val = in[pos++];
		out[outpos++] = val;
		if (pos >= srclen)
			return -1;
		rep = in[pos++];
		back = positions[val];
		positions[val] = (uint16_t)outpos;
		if (rep) {
			if (outpos + rep > dstlen || back >= outpos)
				return -1;
			while (rep--)
				out[outpos++] = out[back++];
		}
	}
	return 0;
}

static int cmp_jffs2_frag(const void *a, const void *b)
{
	const struct jffs2_frag *fa = (const struct jffs2_frag *)a;
	const struct jffs2_frag *fb = (const struct jffs2_frag *)b;

	if (fa->version != fb->version)
		return (fa->version < fb->version) ? -1 : 1;
	if (fa->offset != fb->offset)
		return (fa->offset < fb->offset) ? -1 : 1;
	return 0;
}

static bool is_safe_dirent_name(const char *nm, size_t nlen)
{
	if (!nm || nlen == 0U || nlen >= 64U)
		return false;
	if ((nlen == 1U && nm[0] == '.') ||
	    (nlen == 2U && nm[0] == '.' && nm[1] == '.'))
		return false;
	for (size_t i = 0; i < nlen; i++) {
		unsigned char c = (unsigned char)nm[i];
		if (c == '\0' || c == '/' || c < 0x20U)
			return false;
	}
	return true;
}

static size_t collect_active_dirents(const uint8_t *buf, size_t len,
				     struct jffs2_dirent_rec recs[MAX_JFFS2_DIRENTS])
{
	size_t cnt = 0U, pos = 0U;

	while (pos + sizeof(struct jffs2_unknown_node) <= len) {
		const struct jffs2_unknown_node *un =
			(const struct jffs2_unknown_node *)(buf + pos);
		uint32_t step;

		if (un->magic != JFFS2_MAGIC_BITMASK ||
		    un->totlen < sizeof(*un) ||
		    pos + un->totlen > len ||
		    jffs2_crc32_calc(un, 8U) != un->hdr_crc) {
			pos += 4U;
			continue;
		}

		if (un->nodetype == JFFS2_NODETYPE_DIRENT &&
		    un->totlen >= sizeof(struct jffs2_raw_dirent)) {
			const struct jffs2_raw_dirent *rd =
				(const struct jffs2_raw_dirent *)(buf + pos);
			const char *nm = (const char *)(rd + 1);

			if (sizeof(*rd) + rd->nsize <= un->totlen &&
			    is_safe_dirent_name(nm, rd->nsize) &&
			    jffs2_crc32_calc(rd, sizeof(*rd) - 8U) == rd->node_crc &&
			    jffs2_crc32_calc(nm, rd->nsize) == rd->name_crc) {
				ssize_t found = -1;

				for (size_t i = 0; i < cnt; i++) {
					if (recs[i].pino == rd->pino &&
					    strlen(recs[i].name) == rd->nsize &&
					    memcmp(recs[i].name, nm, rd->nsize) == 0) {
						found = (ssize_t)i;
						break;
					}
				}
				if (found >= 0) {
					if (rd->version >= recs[found].version) {
						recs[found].version = rd->version;
						recs[found].ino = rd->ino;
						recs[found].type = rd->type;
					}
				} else if (cnt < MAX_JFFS2_DIRENTS) {
					recs[cnt].pino = rd->pino;
					recs[cnt].ino = rd->ino;
					recs[cnt].version = rd->version;
					recs[cnt].type = rd->type;
					memcpy(recs[cnt].name, nm, rd->nsize);
					recs[cnt].name[rd->nsize] = '\0';
					cnt++;
				}
			}
		}

		step = (un->totlen + 3U) & ~3U;
		pos += step ? step : 4U;
	}
	return cnt;
}

static uint8_t *extract_ino_from_jffs2(const uint8_t *buf, size_t len,
				       uint32_t target_ino, size_t max_bytes,
				       size_t *out_size)
{
	struct jffs2_frag *frags = NULL;
	size_t frag_cnt = 0U, frag_cap = 0U, pos = 0U;
	uint32_t file_size = 0U;
	uint8_t *out = NULL;

	if (out_size)
		*out_size = 0U;
	if (!buf || target_ino == 0U)
		return NULL;

	while (pos + sizeof(struct jffs2_unknown_node) <= len) {
		const struct jffs2_unknown_node *un =
			(const struct jffs2_unknown_node *)(buf + pos);
		uint32_t step;

		if (un->magic != JFFS2_MAGIC_BITMASK ||
		    un->totlen < sizeof(*un) ||
		    pos + un->totlen > len ||
		    jffs2_crc32_calc(un, 8U) != un->hdr_crc) {
			pos += 4U;
			continue;
		}

		if (un->nodetype == JFFS2_NODETYPE_INODE &&
		    un->totlen >= sizeof(struct jffs2_raw_inode)) {
			const struct jffs2_raw_inode *ri =
				(const struct jffs2_raw_inode *)(buf + pos);
			const uint8_t *payload = (const uint8_t *)(ri + 1);

			if (ri->ino == target_ino &&
			    un->totlen >= sizeof(*ri) &&
			    ri->csize <= un->totlen - sizeof(*ri) &&
			    jffs2_crc32_calc(ri, sizeof(*ri) - 8U) == ri->node_crc &&
			    (ri->csize == 0U ||
			     jffs2_crc32_calc(payload, ri->csize) == ri->data_crc)) {
				if (ri->isize > max_bytes ||
				    ri->offset > max_bytes ||
				    ri->dsize > max_bytes - ri->offset) {
					free(frags);
					return NULL;
				}
				if (frag_cnt == frag_cap) {
					size_t nc = frag_cap ? frag_cap * 2U : 32U;
					struct jffs2_frag *nf =
						realloc(frags, nc * sizeof(*frags));
					if (!nf) {
						free(frags);
						return NULL;
					}
					frags = nf;
					frag_cap = nc;
				}
				frags[frag_cnt].version = ri->version;
				frags[frag_cnt].isize = ri->isize;
				frags[frag_cnt].offset = ri->offset;
				frags[frag_cnt].csize = ri->csize;
				frags[frag_cnt].dsize = ri->dsize;
				frags[frag_cnt].compr = ri->compr;
				frags[frag_cnt].data = payload;
				frag_cnt++;
			}
		}

		step = (un->totlen + 3U) & ~3U;
		pos += step ? step : 4U;
	}

	if (frag_cnt == 0U) {
		free(frags);
		return NULL;
	}

	qsort(frags, frag_cnt, sizeof(*frags), cmp_jffs2_frag);
	size_t start_idx = 0U;
	for (size_t i = 0; i < frag_cnt; i++) {
		if (frags[i].isize == 0U && frags[i].dsize == 0U)
			start_idx = i + 1U;
	}
	if (start_idx >= frag_cnt) {
		free(frags);
		return NULL;
	}

	file_size = frags[frag_cnt - 1U].isize;
	for (size_t i = start_idx; i < frag_cnt; i++) {
		if (frags[i].offset + frags[i].dsize > file_size &&
		    frags[i].isize > file_size &&
		    frags[i].version == frags[frag_cnt - 1U].version)
			file_size = frags[i].isize;
	}

	if (file_size == 0U || file_size > max_bytes) {
		free(frags);
		return NULL;
	}

	out = calloc(1U, file_size);
	if (!out) {
		free(frags);
		return NULL;
	}

	for (size_t i = start_idx; i < frag_cnt; i++) {
		const struct jffs2_frag *f = &frags[i];
		uint32_t dlen = f->dsize;

		if (dlen == 0U || f->offset >= file_size)
			continue;
		if (dlen > file_size - f->offset)
			dlen = file_size - f->offset;

		switch (f->compr) {
		case JFFS2_COMPR_NONE:
			if (f->csize < dlen)
				goto err_out;
			memcpy(out + f->offset, f->data, dlen);
			break;
		case JFFS2_COMPR_ZERO:
			memset(out + f->offset, 0, dlen);
			break;
		case JFFS2_COMPR_RTIME: {
			uint8_t *tmp = malloc(f->dsize);
			if (!tmp)
				goto err_out;
			if (jffs2_rtime_decomp(f->data, tmp,
					       f->csize, f->dsize) != 0) {
				free(tmp);
				goto err_out;
			}
			memcpy(out + f->offset, tmp, dlen);
			free(tmp);
			break;
		}
		case JFFS2_COMPR_ZLIB: {
			uLongf dest_len = f->dsize;
			uint8_t *tmp = malloc(f->dsize);
			if (!tmp)
				goto err_out;
			if (uncompress(tmp, &dest_len, f->data, f->csize) != Z_OK ||
			    dest_len < dlen) {
				free(tmp);
				goto err_out;
			}
			memcpy(out + f->offset, tmp, dlen);
			free(tmp);
			break;
		}
		default:
			goto err_out;
		}
	}

	free(frags);
	if (out_size)
		*out_size = file_size;
	return out;

err_out:
	free(out);
	free(frags);
	return NULL;
}

uint8_t *zte_extract_jffs2_buf(const uint8_t *buf, size_t len,
			       const char *target_name, size_t *out_size)
{
	struct jffs2_dirent_rec recs[MAX_JFFS2_DIRENTS];
	size_t nrecs;
	const char *slash;
	uint32_t pino = 1U, target_ino = 0U;

	if (out_size)
		*out_size = 0U;
	if (!buf || len < sizeof(struct jffs2_unknown_node) ||
	    !target_name || !*target_name)
		return NULL;

	while (*target_name == '/')
		target_name++;
	if (!*target_name)
		return NULL;

	nrecs = collect_active_dirents(buf, len, recs);
	if (nrecs == 0U)
		return NULL;

	slash = strchr(target_name, '/');
	if (slash) {
		size_t dlen = (size_t)(slash - target_name);
		uint32_t dir_ino = 0U;

		for (size_t i = 0; i < nrecs; i++) {
			if (recs[i].pino == 1U && recs[i].ino != 0U &&
			    strlen(recs[i].name) == dlen &&
			    memcmp(recs[i].name, target_name, dlen) == 0) {
				dir_ino = recs[i].ino;
				break;
			}
		}
		if (dir_ino == 0U)
			return NULL;
		pino = dir_ino;
		target_name = slash + 1;
		while (*target_name == '/')
			target_name++;
	}

	for (size_t i = 0; i < nrecs; i++) {
		if (recs[i].pino == pino && recs[i].ino != 0U &&
		    strcmp(recs[i].name, target_name) == 0) {
			target_ino = recs[i].ino;
			break;
		}
	}
	if (target_ino == 0U)
		return NULL;

	return extract_ino_from_jffs2(buf, len, target_ino,
				      MAX_JFFS2_EXTRACT_BYTES, out_size);
}

static bool buf_all_ff(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != 0xffU)
			return false;
	}
	return true;
}

static bool is_raw_mtk_eeprom(const uint8_t *buf, size_t len)
{
	return len >= 4U && buf[1] == 0x79U &&
	       (buf[0] == 0x16U || buf[0] == 0x15U ||
		buf[0] == 0x81U || buf[0] == 0x86U);
}

/*
 * Check whether a JFFS2 partition buffer has unresolved dirents (active
 * regular-file dirent whose ino has zero inode nodes in this half) or orphan
 * inodes (valid inode whose ino has zero dirent nodes in this half).
 * Two independent self-contained JFFS2 partitions (e.g. G7615 CU or F7005MV3)
 * return false on both halves, preventing cross-filesystem inode collisions.
 */
static bool jffs2_half_has_split_orphans(const uint8_t *buf, size_t len)
{
	struct jffs2_dirent_rec recs[MAX_JFFS2_DIRENTS];
	uint32_t seen_dirent_inos[MAX_JFFS2_DIRENTS];
	uint32_t seen_inode_inos[MAX_JFFS2_DIRENTS];
	size_t nrecs, ndir_inos = 0U, ninode_inos = 0U, pos = 0U;

	nrecs = collect_active_dirents(buf, len, recs);
	for (size_t i = 0; i < nrecs; i++) {
		if (recs[i].ino != 0U && ndir_inos < MAX_JFFS2_DIRENTS)
			seen_dirent_inos[ndir_inos++] = recs[i].ino;
	}

	while (pos + sizeof(struct jffs2_unknown_node) <= len) {
		const struct jffs2_unknown_node *un =
			(const struct jffs2_unknown_node *)(buf + pos);
		uint32_t step;

		if (un->magic != JFFS2_MAGIC_BITMASK ||
		    un->totlen < sizeof(*un) ||
		    pos + un->totlen > len ||
		    jffs2_crc32_calc(un, 8U) != un->hdr_crc) {
			pos += 4U;
			continue;
		}

		if (un->nodetype == JFFS2_NODETYPE_DIRENT &&
		    un->totlen >= sizeof(struct jffs2_raw_dirent)) {
			const struct jffs2_raw_dirent *rd =
				(const struct jffs2_raw_dirent *)(buf + pos);
			if (rd->ino != 0U &&
			    jffs2_crc32_calc(rd, sizeof(*rd) - 8U) == rd->node_crc) {
				bool dup = false;
				for (size_t i = 0; i < ndir_inos; i++) {
					if (seen_dirent_inos[i] == rd->ino) {
						dup = true;
						break;
					}
				}
				if (!dup && ndir_inos < MAX_JFFS2_DIRENTS)
					seen_dirent_inos[ndir_inos++] = rd->ino;
			}
		} else if (un->nodetype == JFFS2_NODETYPE_INODE &&
			   un->totlen >= sizeof(struct jffs2_raw_inode)) {
			const struct jffs2_raw_inode *ri =
				(const struct jffs2_raw_inode *)(buf + pos);
			if (ri->ino > 1U &&
			    jffs2_crc32_calc(ri, sizeof(*ri) - 8U) == ri->node_crc) {
				bool dup = false;
				for (size_t i = 0; i < ninode_inos; i++) {
					if (seen_inode_inos[i] == ri->ino) {
						dup = true;
						break;
					}
				}
				if (!dup && ninode_inos < MAX_JFFS2_DIRENTS)
					seen_inode_inos[ninode_inos++] = ri->ino;
			}
		}

		step = (un->totlen + 3U) & ~3U;
		pos += step ? step : 4U;
	}

	/* Active non-directory dirent missing its inode in this half? */
	for (size_t i = 0; i < nrecs; i++) {
		bool have_ino = false;

		if (recs[i].ino == 0U || recs[i].type == 4U /* DT_DIR */)
			continue;
		for (size_t j = 0; j < ninode_inos; j++) {
			if (seen_inode_inos[j] == recs[i].ino) {
				have_ino = true;
				break;
			}
		}
		if (!have_ino)
			return true;
	}

	/* Valid inode missing any dirent in this half? */
	for (size_t i = 0; i < ninode_inos; i++) {
		bool have_dir = false;

		for (size_t j = 0; j < ndir_inos; j++) {
			if (seen_dirent_inos[j] == seen_inode_inos[i]) {
				have_dir = true;
				break;
			}
		}
		if (!have_dir)
			return true;
	}

	return false;
}

static uint8_t *slurp_mtd_part_ro(const char *part_name, size_t max_bytes,
				 size_t *out_len)
{
	char dev_path[64], idx_name[32];
	uint8_t *buf = NULL;
	size_t cap = 256U * 1024U, total = 0U;
	int fd = -1;

	if (out_len)
		*out_len = 0U;
	if (!part_name ||
	    zte_find_mtd_dev(part_name, dev_path, sizeof(dev_path),
			     idx_name, sizeof(idx_name)) != 0)
		return NULL;

	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
#ifdef __linux__
	if (fd < 0 && strncmp(idx_name, "mtd", 3) == 0) {
		char sys_dev[96], line[32], tmp_node[96];
		unsigned int maj = 0U, min = 0U;
		FILE *fp;

		snprintf(sys_dev, sizeof(sys_dev), "/sys/class/mtd/%s/dev", idx_name);
		fp = fopen(sys_dev, "r");
		if (fp) {
			if (fgets(line, sizeof(line), fp) &&
			    sscanf(line, "%u:%u", &maj, &min) == 2 && maj > 0U) {
				snprintf(tmp_node, sizeof(tmp_node),
					 "/tmp/.zte-cal-%s.%d", idx_name, (int)getpid());
				(void)unlink(tmp_node);
				if (mknod(tmp_node, S_IFCHR | 0600,
					  makedev(maj, min)) == 0) {
					fd = open(tmp_node, O_RDONLY | O_CLOEXEC);
					(void)unlink(tmp_node);
				}
			}
			fclose(fp);
		}
	}
#endif
	if (fd < 0)
		return NULL;

	if (max_bytes < cap)
		cap = max_bytes;
	buf = malloc(cap);
	if (!buf) {
		close(fd);
		return NULL;
	}

	for (;;) {
		if (total == cap) {
			uint8_t *nb;

			if (cap >= max_bytes)
				break;
			cap *= 2U;
			if (cap > max_bytes)
				cap = max_bytes;
			nb = realloc(buf, cap);
			if (!nb) {
				free(buf);
				close(fd);
				return NULL;
			}
			buf = nb;
		}
		ssize_t r = read(fd, buf + total, cap - total);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (r == 0)
			break;
		total += (size_t)r;
	}
	close(fd);
	if (total == 0U) {
		free(buf);
		return NULL;
	}
	if (out_len)
		*out_len = total;
	return buf;
}

static bool write_staged_file(const char *path, const uint8_t *data, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	size_t done = 0U;

	if (fd < 0)
		return false;
	while (done < len) {
		ssize_t w = write(fd, data + done, len - done);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			(void)unlink(path);
			return false;
		}
		done += (size_t)w;
	}
	if (close(fd) != 0) {
		(void)unlink(path);
		return false;
	}
	return true;
}

static bool should_skip_calib_name(const char *name)
{
	return !strcasecmp(name, "caldata") ||
	       !strcasecmp(name, "MT7916_EEPROM.bin") ||
	       !strcasecmp(name, "paramtag");
}

int zte_stage_concat_jffs2_calib(const char *part_a, const char *part_b,
				 const char *stage_dir)
{
	size_t len_a = 0U, len_b = 0U, nrecs;
	uint8_t *buf_a = NULL, *buf_b = NULL, *cat = NULL;
	struct jffs2_dirent_rec recs[MAX_JFFS2_DIRENTS];
	int staged_cnt = 0;

	if (!part_a || !part_b || !stage_dir ||
	    strncmp(stage_dir, "/tmp/.zte-pon-calib-mnt-", 24) != 0)
		return 0;

	buf_a = slurp_mtd_part_ro(part_a, MAX_JFFS2_PART_BYTES, &len_a);
	if (!buf_a || buf_all_ff(buf_a, len_a) || is_raw_mtk_eeprom(buf_a, len_a)) {
		free(buf_a);
		return 0;
	}

	buf_b = slurp_mtd_part_ro(part_b, MAX_JFFS2_PART_BYTES, &len_b);
	if (!buf_b || buf_all_ff(buf_b, len_b) || is_raw_mtk_eeprom(buf_b, len_b)) {
		free(buf_a);
		free(buf_b);
		return 0;
	}

	/*
	 * Only concatenate when at least one half has split JFFS2 orphans across
	 * the partition boundary; never merge two independent self-contained
	 * JFFS2 partitions whose inode numbers start independently at ino=2.
	 */
	if (!jffs2_half_has_split_orphans(buf_a, len_a) &&
	    !jffs2_half_has_split_orphans(buf_b, len_b)) {
		free(buf_a);
		free(buf_b);
		return 0;
	}

	cat = malloc(len_a + len_b);
	if (!cat) {
		free(buf_a);
		free(buf_b);
		return 0;
	}
	memcpy(cat, buf_a, len_a);
	memcpy(cat + len_a, buf_b, len_b);
	free(buf_a);
	free(buf_b);

	nrecs = collect_active_dirents(cat, len_a + len_b, recs);
	if (nrecs == 0U) {
		free(cat);
		return 0;
	}

	if (mkdir(stage_dir, 0700) != 0 && errno != EEXIST) {
		free(cat);
		return 0;
	}

	for (size_t i = 0; i < nrecs; i++) {
		char rel_dir[80] = "";
		char out_path[384];
		uint8_t *fdata;
		size_t flen = 0U;

		if (recs[i].ino == 0U || recs[i].type == 4U /* DT_DIR */ ||
		    should_skip_calib_name(recs[i].name))
			continue;

		if (recs[i].pino != 1U) {
			bool found_parent = false;

			for (size_t j = 0; j < nrecs; j++) {
				if (recs[j].pino == 1U &&
				    recs[j].ino == recs[i].pino &&
				    recs[j].type == 4U) {
					snprintf(rel_dir, sizeof(rel_dir), "%s",
						 recs[j].name);
					found_parent = true;
					break;
				}
			}
			if (!found_parent)
				continue;
		}

		fdata = extract_ino_from_jffs2(cat, len_a + len_b, recs[i].ino,
					       MAX_CALIB_STAGE_FILE_BYTES, &flen);
		if (!fdata || flen == 0U) {
			free(fdata);
			continue;
		}

		if (rel_dir[0]) {
			char sub_path[320];

			if (snprintf(sub_path, sizeof(sub_path), "%s/%s",
				     stage_dir, rel_dir) >= (int)sizeof(sub_path)) {
				free(fdata);
				continue;
			}
			(void)mkdir(sub_path, 0700);
			if (snprintf(out_path, sizeof(out_path), "%s/%s/%s",
				     stage_dir, rel_dir, recs[i].name) >=
			    (int)sizeof(out_path)) {
				free(fdata);
				continue;
			}
		} else {
			if (snprintf(out_path, sizeof(out_path), "%s/%s",
				     stage_dir, recs[i].name) >=
			    (int)sizeof(out_path)) {
				free(fdata);
				continue;
			}
		}

		if (write_staged_file(out_path, fdata, flen))
			staged_cnt++;
		free(fdata);
	}

	free(cat);
	if (staged_cnt == 0)
		zte_cleanup_staged_dir(stage_dir);
	return staged_cnt;
}

void zte_cleanup_staged_dir(const char *stage_dir)
{
	DIR *d;
	struct dirent *de;

	if (!stage_dir ||
	    strncmp(stage_dir, "/tmp/.zte-pon-calib-mnt-", 24) != 0)
		return;

	d = opendir(stage_dir);
	if (!d)
		return;

	while ((de = readdir(d)) != NULL) {
		char child[384];
		struct stat st;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (snprintf(child, sizeof(child), "%s/%s",
			     stage_dir, de->d_name) >= (int)sizeof(child))
			continue;
		if (lstat(child, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			DIR *sd = opendir(child);
			if (sd) {
				struct dirent *sde;
				while ((sde = readdir(sd)) != NULL) {
					char gchild[448];
					if (!strcmp(sde->d_name, ".") ||
					    !strcmp(sde->d_name, ".."))
						continue;
					if (snprintf(gchild, sizeof(gchild),
						     "%s/%s", child, sde->d_name) <
					    (int)sizeof(gchild))
						(void)unlink(gchild);
				}
				closedir(sd);
			}
			(void)rmdir(child);
		} else {
			(void)unlink(child);
		}
	}
	closedir(d);
	(void)rmdir(stage_dir);
}

static bool jffs2_name_is_calib_hint(const char *nm)
{
	static const char * const keys[] = {
		"bob", "gn25", "gn28", "un25", "ux33", "zx279511",
		"config.txt", "a2_", "table_", "calib", "eeprom",
	};
	char low[64];
	size_t i, k;

	if (!nm || !*nm)
		return false;
	for (i = 0; nm[i] && i + 1U < sizeof(low); i++)
		low[i] = (char)tolower((unsigned char)nm[i]);
	low[i] = '\0';
	for (k = 0; k < sizeof(keys) / sizeof(keys[0]); k++)
		if (strstr(low, keys[k]))
			return true;
	return false;
}

/*
 * Read-only check: does the first node of every non-erased erase block start
 * with a valid JFFS2 header?  Such a partition can be kernel-mounted without
 * the jffs2 scan warning about blocks that hold non-JFFS2 data (the OEM
 * "usercfg" partition keeps old vendor blobs after its JFFS2 area, which made
 * the kernel flood dmesg with "Magic bitmask 0x1985 not found").
 */
bool zte_mtd_jffs2_is_clean(const char *part_name)
{
	char dev_path[64], idx_name[32];
	uint64_t part_size = 0U, eb;
	uint32_t erasesize = 128U * 1024U;
	int fd;
	bool clean = true;

	if (!part_name || !*part_name)
		return false;
	if (zte_find_mtd_dev(part_name, dev_path, sizeof(dev_path),
			     idx_name, sizeof(idx_name)) != 0)
		return false;
	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
#ifdef __linux__
	{
		struct mtd_info_user mi;

		memset(&mi, 0, sizeof(mi));
		if (ioctl(fd, MEMGETINFO, &mi) == 0 &&
		    mi.size > 0U && mi.erasesize >= 4096U) {
			part_size = (uint64_t)mi.size;
			erasesize = (uint32_t)mi.erasesize;
		}
	}
#endif
	if (part_size == 0U) {
		struct stat st;

		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
			part_size = (uint64_t)st.st_size;
	}
	if (part_size < 12U || erasesize < 4096U ||
	    erasesize > 4U * 1024U * 1024U) {
		close(fd);
		return false;
	}

	for (eb = 0U; eb + 12ULL <= part_size; eb += erasesize) {
		uint8_t hdr[12];
		uint16_t magic;
		uint32_t totlen, hcrc;

#ifdef __linux__
		{
			long long offs = (long long)eb;

			if (ioctl(fd, MEMGETBADBLOCK, &offs) > 0)
				continue;
		}
#endif
		if (pread(fd, hdr, sizeof(hdr), (off_t)eb) !=
		    (ssize_t)sizeof(hdr)) {
			clean = false;
			break;
		}
		if (hdr[0] == 0xffU && buf_all_ff(hdr, sizeof(hdr)))
			continue;
		magic = (uint16_t)(hdr[0] | ((uint16_t)hdr[1] << 8));
		totlen = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
			 ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
		hcrc = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
		       ((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);
		if (magic == JFFS2_MAGIC_BITMASK && totlen >= 12U &&
		    totlen <= erasesize && jffs2_crc32_calc(hdr, 8U) == hcrc)
			continue;
		clean = false;
		break;
	}
	close(fd);
	return clean;
}

/*
 * Userspace fallback for dirty JFFS2 partitions: extract BOSA calibration
 * files (by dirent name hint) into stage_dir so they stay available to the
 * calibration lookup without kernel-mounting the whole partition.
 */
int zte_stage_jffs2_calib(const char *part_name, const char *stage_dir)
{
	size_t len = 0U, nrecs;
	uint8_t *buf;
	struct jffs2_dirent_rec recs[MAX_JFFS2_DIRENTS];
	int staged_cnt = 0;

	if (!part_name || !stage_dir ||
	    strncmp(stage_dir, "/tmp/.zte-pon-calib-mnt-", 24) != 0)
		return 0;
	buf = slurp_mtd_part_ro(part_name, MAX_JFFS2_STAGE_PART_BYTES, &len);
	if (!buf || buf_all_ff(buf, len) || is_raw_mtk_eeprom(buf, len)) {
		free(buf);
		return 0;
	}
	nrecs = collect_active_dirents(buf, len, recs);
	if (nrecs == 0U) {
		free(buf);
		return 0;
	}
	if (mkdir(stage_dir, 0700) != 0 && errno != EEXIST) {
		free(buf);
		return 0;
	}

	for (size_t i = 0; i < nrecs; i++) {
		char rel_dir[256] = "";
		char out_path[384];
		uint8_t *fdata;
		size_t flen = 0U;

		if (recs[i].ino == 0U || recs[i].type == 4U /* DT_DIR */ ||
		    should_skip_calib_name(recs[i].name) ||
		    !jffs2_name_is_calib_hint(recs[i].name))
			continue;

		if (recs[i].pino != 1U) {
			const char *parts[4];
			size_t depth = 0U;
			uint32_t cur_pino = recs[i].pino;
			bool ok = false;

			while (cur_pino != 1U && depth < 4U) {
				bool found = false;

				for (size_t j = 0; j < nrecs; j++) {
					if (recs[j].ino == cur_pino &&
					    recs[j].type == 4U &&
					    recs[j].pino != cur_pino) {
						parts[depth++] = recs[j].name;
						cur_pino = recs[j].pino;
						found = true;
						break;
					}
				}
				if (!found)
					break;
			}
			if (cur_pino == 1U && depth > 0U) {
				size_t off = 0U;
				ok = true;
				for (size_t d = depth; d > 0U; d--) {
					int w = snprintf(rel_dir + off,
							 sizeof(rel_dir) - off,
							 "%s%s",
							 off ? "/" : "",
							 parts[d - 1U]);
					if (w < 0 || (size_t)w >= sizeof(rel_dir) - off) {
						ok = false;
						break;
					}
					off += (size_t)w;
				}
			}
			if (!ok)
				continue;
		}

		fdata = extract_ino_from_jffs2(buf, len, recs[i].ino,
					       MAX_CALIB_STAGE_FILE_BYTES, &flen);
		if (!fdata || flen == 0U) {
			free(fdata);
			continue;
		}

		if (rel_dir[0]) {
			char sub_path[320];
			char *slash;

			if (snprintf(sub_path, sizeof(sub_path), "%s/%s",
				     stage_dir, rel_dir) >= (int)sizeof(sub_path)) {
				free(fdata);
				continue;
			}
			for (slash = sub_path + strlen(stage_dir) + 1;
			     (slash = strchr(slash, '/')) != NULL; slash++) {
				*slash = '\0';
				(void)mkdir(sub_path, 0700);
				*slash = '/';
			}
			(void)mkdir(sub_path, 0700);
			if (snprintf(out_path, sizeof(out_path), "%s/%s/%s",
				     stage_dir, rel_dir, recs[i].name) >=
			    (int)sizeof(out_path)) {
				free(fdata);
				continue;
			}
		} else {
			if (snprintf(out_path, sizeof(out_path), "%s/%s",
				     stage_dir, recs[i].name) >=
			    (int)sizeof(out_path)) {
				free(fdata);
				continue;
			}
		}

		if (write_staged_file(out_path, fdata, flen))
			staged_cnt++;
		free(fdata);
	}

	free(buf);
	if (staged_cnt == 0)
		zte_cleanup_staged_dir(stage_dir);
	return staged_cnt;
}
