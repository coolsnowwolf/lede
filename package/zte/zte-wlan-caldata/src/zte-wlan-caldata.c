// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-wlan-caldata.c - Read-only MT7916/MT7915 factory calibration extractor
 *                      for ZTE ZX279133 / ZX279132 ONUs.
 *
 * Supports factory "wlan" / "wlan_ext" / "usercfg" MTD partition layouts across
 * both CU (caldata in "wlan") and CT / Syzygy prod-single-104 (caldata in
 * "wlan_ext" @ 0x900000, paramtag in "wlan" @ 0x700000) without mounting JFFS2
 * RW or touching flash state:
 *  1. Raw EEPROM binary at offset 0 (starting with little-endian 0x7916/0x7915).
 *  2. JFFS2 filesystem containing "/caldata" or "/MT7916_EEPROM.bin" (across
 *     COMPR_NONE / COMPR_ZERO / COMPR_RTIME / COMPR_ZLIB inode fragments),
 *     verified with JFFS2 CRC32 (init=0, no final XOR) so obsolete or corrupt
 *     flash nodes are skipped.
 *
 * Race-free character node access: resolves "/sys/class/mtd/mtdX/name", using
 * "/dev/mtdX" when present or creating an ephemeral read-only character node
 * in /tmp from "/sys/class/mtd/mtdX/dev" if /dev nodes are not populated yet.
 *
 * When the extracted EEPROM contains an unprogrammed or MediaTek SDK
 * placeholder MAC at 0x04..0x09 (MT_EE_MAC_ADDR, Band 0 2.4G) or 0x0a..0x0f
 * (MT_EE_MAC_ADDR2, Band 1 5G), patches ONLY the staged RAM buffer to
 * LA(factory_mac + 16) and LA(factory_mac + 32) derived from JFFS2 "/paramtag"
 * or raw TAGH0201 tag 0x0100 across "parameter tags" / "wlan" / "wlan_ext"
 * (including concatenated "parameter tags" + "wlan" split-JFFS2 fallback),
 * keeping flash 100% untouched.
 */

#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

#define JFFS2_MAGIC_BITMASK		0x1985
#define JFFS2_NODETYPE_DIRENT		0xe001
#define JFFS2_NODETYPE_INODE		0xe002

#define JFFS2_COMPR_NONE		0x00
#define JFFS2_COMPR_ZERO		0x01
#define JFFS2_COMPR_RTIME		0x02
#define JFFS2_COMPR_ZLIB		0x06

#define MAX_WLAN_PART_BYTES		(8U * 1024U * 1024U)
#define MAX_CALDATA_BYTES		(2U * 1024U * 1024U)
#define MT7916_STD_30K_SIZE		0x030000U
#define MT7916_STD_A0K_SIZE		0x0a0000U
#define MT_EE_MAC_ADDR			0x04U
#define MT_EE_MAC_ADDR2			0x0aU
#define ZTE_WIFI_2G_MAC_OFFSET		16ULL
#define ZTE_WIFI_5G_MAC_OFFSET		32ULL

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

struct inode_frag {
	uint32_t version;
	uint32_t isize;
	uint32_t offset;
	uint32_t csize;
	uint32_t dsize;
	uint8_t  compr;
	const uint8_t *data;
};

static uint32_t jffs2_crc_table[256];
static int jffs2_crc_ready;

static void jffs2_crc32_init(void)
{
	uint32_t i, j;

	if (jffs2_crc_ready)
		return;

	for (i = 0; i < 256; i++) {
		uint32_t c = i;

		for (j = 0; j < 8; j++)
			c = (c & 1U) ? (0xedb88320U ^ (c >> 1)) : (c >> 1);
		jffs2_crc_table[i] = c;
	}
	jffs2_crc_ready = 1;
}

/* Linux fs/jffs2 uses reflected CRC32 with seed 0 and NO final XOR. */
static uint32_t jffs2_crc32(const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	uint32_t crc = 0;
	size_t i;

	jffs2_crc32_init();
	for (i = 0; i < len; i++)
		crc = jffs2_crc_table[(crc ^ p[i]) & 0xffU] ^ (crc >> 8);
	return crc;
}

static int jffs2_rtime_decompress(const uint8_t *data_in, uint8_t *cpage_out,
				  uint32_t srclen, uint32_t destlen)
{
	uint16_t positions[256];
	uint32_t outpos = 0;
	uint32_t pos = 0;

	memset(positions, 0, sizeof(positions));

	while (outpos < destlen) {
		uint8_t value, repeat;
		uint32_t backoffs;

		if (pos >= srclen)
			return -1;
		value = data_in[pos++];
		cpage_out[outpos++] = value;

		if (pos >= srclen)
			return -1;
		repeat = data_in[pos++];
		backoffs = positions[value];
		positions[value] = (uint16_t)outpos;

		if (repeat) {
			if (outpos + repeat > destlen || backoffs >= outpos)
				return -1;
			if (backoffs + repeat >= outpos) {
				while (repeat--)
					cpage_out[outpos++] = cpage_out[backoffs++];
			} else {
				memcpy(&cpage_out[outpos], &cpage_out[backoffs],
				       repeat);
				outpos += repeat;
			}
		}
	}

	return 0;
}

static int is_mtk_eeprom_magic(const uint8_t *buf, size_t len)
{
	if (len < 4)
		return 0;
	/* MT7916 = 0x7916, MT7915 = 0x7915, MT7981/7986, MT7993 = 0x7993 */
	return (buf[1] == 0x79 &&
		(buf[0] == 0x16 || buf[0] == 0x15 ||
		 buf[0] == 0x81 || buf[0] == 0x86 ||
		 buf[0] == 0x93));
}

static size_t mtk_eeprom_export_len(const uint8_t *buf, size_t len)
{
	if (len >= 7680 && buf[1] == 0x79 && buf[0] == 0x93)
		return 7680;
	return 4096;
}

static uint8_t *slurp_fd_readonly(int fd, size_t *out_len)
{
	uint8_t *buf = NULL;
	size_t cap = 256 * 1024;
	size_t total = 0;

	buf = malloc(cap);
	if (!buf)
		return NULL;

	for (;;) {
		ssize_t r;

		if (total == cap) {
			uint8_t *nb;

			if (cap >= MAX_WLAN_PART_BYTES)
				break;
			cap *= 2;
			if (cap > MAX_WLAN_PART_BYTES)
				cap = MAX_WLAN_PART_BYTES;
			nb = realloc(buf, cap);
			if (!nb) {
				free(buf);
				return NULL;
			}
			buf = nb;
		}

		r = read(fd, buf + total, cap - total);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			return NULL;
		}
		if (r == 0)
			break;
		total += (size_t)r;
	}

	*out_len = total;
	return buf;
}

static uint8_t *slurp_readonly(const char *path, size_t *out_len)
{
	int fd;
	uint8_t *buf;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	buf = slurp_fd_readonly(fd, out_len);
	close(fd);
	return buf;
}

static uint8_t *slurp_mtd_by_name(const char *want_name, size_t *out_len,
				  char *desc_out, size_t desc_sz)
{
	DIR *dir;
	struct dirent *de;

	dir = opendir("/sys/class/mtd");
	if (!dir)
		return NULL;

	while ((de = readdir(dir)) != NULL) {
		char sys_path[320];
		char line[64];
		char dev_path[300];
		FILE *fp;
		size_t n;
		int fd = -1;
		uint8_t *buf;

		if (strncmp(de->d_name, "mtd", 3) != 0 ||
		    strchr(de->d_name, 'r') != NULL)
			continue;

		snprintf(sys_path, sizeof(sys_path),
			 "/sys/class/mtd/%s/name", de->d_name);
		fp = fopen(sys_path, "r");
		if (!fp)
			continue;
		if (!fgets(line, sizeof(line), fp)) {
			fclose(fp);
			continue;
		}
		fclose(fp);

		n = strlen(line);
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = '\0';
		if (strcmp(line, want_name) != 0)
			continue;

		snprintf(dev_path, sizeof(dev_path), "/dev/%s", de->d_name);
		if (desc_out && desc_sz > 0)
			snprintf(desc_out, desc_sz, "%.192s(%.64s)", dev_path, want_name);

		fd = open(dev_path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
#ifdef __linux__
			unsigned int maj = 0, min = 0;

			snprintf(sys_path, sizeof(sys_path),
				 "/sys/class/mtd/%s/dev", de->d_name);
			fp = fopen(sys_path, "r");
			if (fp) {
				if (fgets(line, sizeof(line), fp) &&
				    sscanf(line, "%u:%u", &maj, &min) == 2 &&
				    maj > 0) {
					char tmp_node[300];

					snprintf(tmp_node, sizeof(tmp_node),
						 "/tmp/.zte-%s.%d",
						 de->d_name, (int)getpid());
					unlink(tmp_node);
					if (mknod(tmp_node, S_IFCHR | 0600,
						  makedev(maj, min)) == 0) {
						fd = open(tmp_node,
							  O_RDONLY | O_CLOEXEC);
						unlink(tmp_node);
					}
				}
				fclose(fp);
			}
#endif
		}

		closedir(dir);
		if (fd < 0)
			return NULL;
		buf = slurp_fd_readonly(fd, out_len);
		close(fd);
		return buf;
	}

	closedir(dir);
	return NULL;
}

static int cmp_inode_frag(const void *a, const void *b)
{
	const struct inode_frag *fa = (const struct inode_frag *)a;
	const struct inode_frag *fb = (const struct inode_frag *)b;

	if (fa->version != fb->version)
		return (fa->version < fb->version) ? -1 : 1;
	if (fa->offset != fb->offset)
		return (fa->offset < fb->offset) ? -1 : 1;
	return 0;
}

static uint8_t *extract_jffs2_file(const uint8_t *buf, size_t len,
				   const char *target_name, size_t *out_size)
{
	size_t pos = 0;
	size_t name_len = strlen(target_name);
	uint32_t best_dirent_ver = 0;
	uint32_t target_ino = 0;
	struct inode_frag *frags = NULL;
	size_t frag_cnt = 0, frag_cap = 0;
	uint32_t file_size = 0;
	uint8_t *out = NULL;
	size_t i;

	/* Pass 1: locate active dirent with highest valid version */
	while (pos + sizeof(struct jffs2_unknown_node) <= len) {
		const struct jffs2_unknown_node *un =
			(const struct jffs2_unknown_node *)(buf + pos);
		uint32_t step;

		if (un->magic != JFFS2_MAGIC_BITMASK) {
			pos += 4;
			continue;
		}

		if (un->totlen < sizeof(*un) || pos + un->totlen > len ||
		    jffs2_crc32(un, 8) != un->hdr_crc) {
			pos += 4;
			continue;
		}

		if (un->nodetype == JFFS2_NODETYPE_DIRENT &&
		    un->totlen >= sizeof(struct jffs2_raw_dirent)) {
			const struct jffs2_raw_dirent *rd =
				(const struct jffs2_raw_dirent *)(buf + pos);
			const char *nm = (const char *)(rd + 1);

			if (sizeof(*rd) + rd->nsize <= un->totlen &&
			    jffs2_crc32(rd, sizeof(*rd) - 8) == rd->node_crc &&
			    jffs2_crc32(nm, rd->nsize) == rd->name_crc &&
			    rd->ino != 0 &&
			    rd->nsize == name_len &&
			    memcmp(nm, target_name, name_len) == 0 &&
			    rd->version >= best_dirent_ver) {
				best_dirent_ver = rd->version;
				target_ino = rd->ino;
			}
		}

		step = (un->totlen + 3U) & ~3U;
		pos += step ? step : 4;
	}

	if (target_ino == 0)
		return NULL;

	/* Pass 2: collect all CRC-verified active inode fragments for target_ino */
	pos = 0;
	while (pos + sizeof(struct jffs2_unknown_node) <= len) {
		const struct jffs2_unknown_node *un =
			(const struct jffs2_unknown_node *)(buf + pos);
		uint32_t step;

		if (un->magic != JFFS2_MAGIC_BITMASK) {
			pos += 4;
			continue;
		}

		if (un->totlen < sizeof(*un) || pos + un->totlen > len ||
		    jffs2_crc32(un, 8) != un->hdr_crc) {
			pos += 4;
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
			    jffs2_crc32(ri, sizeof(*ri) - 8) == ri->node_crc &&
			    (ri->csize == 0 ||
			     jffs2_crc32(payload, ri->csize) == ri->data_crc) &&
			    ri->isize <= MAX_CALDATA_BYTES &&
			    ri->offset <= MAX_CALDATA_BYTES &&
			    ri->dsize <= MAX_CALDATA_BYTES - ri->offset) {
				if (frag_cnt == frag_cap) {
					size_t nc = frag_cap ? frag_cap * 2 : 64;
					struct inode_frag *nf =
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
		pos += step ? step : 4;
	}

	if (frag_cnt == 0) {
		free(frags);
		return NULL;
	}

	qsort(frags, frag_cnt, sizeof(*frags), cmp_inode_frag);
	i = 0;
	{
		size_t k;

		for (k = 0; k < frag_cnt; k++) {
			if (frags[k].isize == 0 && frags[k].dsize == 0)
				i = k + 1;
		}
		if (i >= frag_cnt) {
			free(frags);
			return NULL;
		}
		file_size = frags[frag_cnt - 1].isize;
		for (k = i; k < frag_cnt; k++) {
			if (frags[k].offset + frags[k].dsize > file_size &&
			    frags[k].isize > file_size &&
			    frags[k].version == frags[frag_cnt - 1].version)
				file_size = frags[k].isize;
		}
	}

	if (file_size == 0 || file_size > MAX_CALDATA_BYTES) {
		free(frags);
		return NULL;
	}

	out = calloc(1, file_size);
	if (!out) {
		free(frags);
		return NULL;
	}

	for (; i < frag_cnt; i++) {
		const struct inode_frag *f = &frags[i];
		uint32_t dlen = f->dsize;

		if (dlen == 0 || f->offset >= file_size)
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
			if (jffs2_rtime_decompress(f->data, tmp,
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
	*out_size = file_size;
	return out;

err_out:
	free(out);
	free(frags);
	return NULL;
}

static int tagh_valid_hdr(const uint8_t *b, size_t pos, size_t n)
{
	uint16_t t, l, m;

	if (pos + 6 > n)
		return 0;
	t = (uint16_t)(b[pos] | ((uint16_t)b[pos + 1] << 8));
	l = (uint16_t)(b[pos + 2] | ((uint16_t)b[pos + 3] << 8));
	m = (uint16_t)(b[pos + 4] | ((uint16_t)b[pos + 5] << 8));
	return t > 0 && t < 65535U && l > 0 && l <= 256U &&
	       l == m && (pos + 6 + l <= n);
}

static int tagh_seek_hdr(const uint8_t *b, size_t *pos_io, size_t n)
{
	size_t p = *pos_io;

	if (tagh_valid_hdr(b, p, n))
		return 1;
	if (tagh_valid_hdr(b, p + 1U, n)) {
		*pos_io = p + 1U;
		return 1;
	}
	if (tagh_valid_hdr(b, p + 2U, n)) {
		*pos_io = p + 2U;
		return 1;
	}
	if (tagh_valid_hdr(b, p + 3U, n)) {
		*pos_io = p + 3U;
		return 1;
	}
	return 0;
}

static int parse_tagh0201_mac(const uint8_t *buf, size_t len, uint8_t mac_out[6])
{
	static const uint8_t magic[8] = { 'T', 'A', 'G', 'H', '0', '2', '0', '1' };
	size_t off, best_off = 0, best_end = 0;
	int best_cnt = 0;
	uint8_t alt_mac[6];
	int have_primary = 0, have_alt = 0;
	size_t cur;

	for (off = 0; off + 26U <= len; off++) {
		size_t p, end;
		int cnt = 0;

		if (memcmp(buf + off, magic, sizeof(magic)) != 0)
			continue;

		p = off + 20U;
		end = p;
		while (cnt < 256 && tagh_seek_hdr(buf, &p, len)) {
			uint16_t l = (uint16_t)(buf[p + 2] |
						((uint16_t)buf[p + 3] << 8));
			p += 6U + l;
			end = p;
			cnt++;
		}

		if (cnt > 0 && cnt >= best_cnt) {
			best_cnt = cnt;
			best_off = off;
			best_end = end;
		}
	}

	if (best_cnt == 0)
		return -1;

	cur = best_off + 20U;
	while (cur + 6 <= best_end) {
		uint16_t tag, vlen;
		const uint8_t *val;

		if (!tagh_seek_hdr(buf, &cur, best_end))
			break;

		tag = (uint16_t)(buf[cur] | ((uint16_t)buf[cur + 1] << 8));
		vlen = (uint16_t)(buf[cur + 2] | ((uint16_t)buf[cur + 3] << 8));
		val = buf + cur + 6;

		if (tag == 256U && vlen >= 6U &&
		    (val[0] & 0x01U) == 0U &&
		    (val[0] | val[1] | val[2] | val[3] | val[4] | val[5]) != 0U) {
			memcpy(mac_out, val, 6);
			have_primary = 1;
		} else if ((tag == 32769U || tag == 257U) && !have_alt && vlen >= 6U &&
			   (val[0] & 0x01U) == 0U &&
			   (val[0] | val[1] | val[2] | val[3] | val[4] | val[5]) != 0U) {
			memcpy(alt_mac, val, 6);
			have_alt = 1;
		}
		cur += 6U + vlen;
	}

	if (have_primary)
		return 0;
	if (have_alt) {
		memcpy(mac_out, alt_mac, 6);
		return 0;
	}
	return -1;
}

static int parse_mac_from_part_buf(const uint8_t *buf, size_t len,
				   uint8_t mac_out[6])
{
	size_t pt_len = 0;
	uint8_t *pt_buf;

	if (!buf || len < 26)
		return -1;

	/*
	 * Prefer JFFS2-extracted "/paramtag" first so ZLIB/RTIME-compressed
	 * JFFS2 inodes and superseded JFFS2 eraseblocks never mask the active
	 * factory TAGH0201 record, then fall back to raw TAGH0201 scanning.
	 */
	pt_buf = extract_jffs2_file(buf, len, "paramtag", &pt_len);
	if (pt_buf) {
		int rc = parse_tagh0201_mac(pt_buf, pt_len, mac_out);

		free(pt_buf);
		if (rc == 0)
			return 0;
	}

	return parse_tagh0201_mac(buf, len, mac_out);
}

static int jffs2_buf_is_all_ff(const uint8_t *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (buf[i] != 0xffU)
			return 0;
	}
	return 1;
}

static int jffs2_half_has_split_orphans(const uint8_t *buf, size_t len)
{
	struct {
		uint32_t pino;
		uint32_t ino;
		uint32_t ver;
		uint8_t type;
		char name[64];
	} recs[256];
	uint32_t dir_inos[256], ino_inos[256];
	size_t nrecs = 0, ndir = 0, nino = 0, pos = 0, i, j;

	if (!buf || len < sizeof(struct jffs2_unknown_node) ||
	    jffs2_buf_is_all_ff(buf, len) || is_mtk_eeprom_magic(buf, len))
		return 0;

	while (pos + sizeof(struct jffs2_unknown_node) <= len) {
		const struct jffs2_unknown_node *un =
			(const struct jffs2_unknown_node *)(buf + pos);
		uint32_t step;

		if (un->magic != JFFS2_MAGIC_BITMASK ||
		    un->totlen < sizeof(*un) ||
		    pos + un->totlen > len ||
		    jffs2_crc32(un, 8) != un->hdr_crc) {
			pos += 4;
			continue;
		}

		if (un->nodetype == JFFS2_NODETYPE_DIRENT &&
		    un->totlen >= sizeof(struct jffs2_raw_dirent)) {
			const struct jffs2_raw_dirent *rd =
				(const struct jffs2_raw_dirent *)(buf + pos);
			const char *nm = (const char *)(rd + 1);

			if (sizeof(*rd) + rd->nsize <= un->totlen &&
			    rd->nsize > 0 && rd->nsize < 64 &&
			    jffs2_crc32(rd, sizeof(*rd) - 8) == rd->node_crc &&
			    jffs2_crc32(nm, rd->nsize) == rd->name_crc) {
				int found = -1;

				for (i = 0; i < nrecs; i++) {
					if (recs[i].pino == rd->pino &&
					    strlen(recs[i].name) == rd->nsize &&
					    memcmp(recs[i].name, nm, rd->nsize) == 0) {
						found = (int)i;
						break;
					}
				}
				if (found >= 0) {
					if (rd->version >= recs[found].ver) {
						recs[found].ver = rd->version;
						recs[found].ino = rd->ino;
						recs[found].type = rd->type;
					}
				} else if (nrecs < 256) {
					recs[nrecs].pino = rd->pino;
					recs[nrecs].ino = rd->ino;
					recs[nrecs].ver = rd->version;
					recs[nrecs].type = rd->type;
					memcpy(recs[nrecs].name, nm, rd->nsize);
					recs[nrecs].name[rd->nsize] = '\0';
					nrecs++;
				}
				if (rd->ino != 0) {
					int dup = 0;

					for (i = 0; i < ndir; i++) {
						if (dir_inos[i] == rd->ino) {
							dup = 1;
							break;
						}
					}
					if (!dup && ndir < 256)
						dir_inos[ndir++] = rd->ino;
				}
			}
		} else if (un->nodetype == JFFS2_NODETYPE_INODE &&
			   un->totlen >= sizeof(struct jffs2_raw_inode)) {
			const struct jffs2_raw_inode *ri =
				(const struct jffs2_raw_inode *)(buf + pos);

			if (ri->ino > 1U &&
			    jffs2_crc32(ri, sizeof(*ri) - 8) == ri->node_crc) {
				int dup = 0;

				for (i = 0; i < nino; i++) {
					if (ino_inos[i] == ri->ino) {
						dup = 1;
						break;
					}
				}
				if (!dup && nino < 256)
					ino_inos[nino++] = ri->ino;
			}
		}

		step = (un->totlen + 3U) & ~3U;
		pos += step ? step : 4;
	}

	for (i = 0; i < nrecs; i++) {
		int have_ino = 0;

		if (recs[i].ino == 0 || recs[i].type == 4U)
			continue;
		for (j = 0; j < nino; j++) {
			if (ino_inos[j] == recs[i].ino) {
				have_ino = 1;
				break;
			}
		}
		if (!have_ino)
			return 1;
	}

	for (i = 0; i < nino; i++) {
		int have_dir = 0;

		for (j = 0; j < ndir; j++) {
			if (dir_inos[j] == ino_inos[i]) {
				have_dir = 1;
				break;
			}
		}
		if (!have_dir)
			return 1;
	}

	return 0;
}

static int read_sysfs_mac(const char *path, uint8_t mac_out[6])
{
	FILE *fp;
	unsigned int b[6];
	char line[64];
	int i;

	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);

	if (sscanf(line, "%02x:%02x:%02x:%02x:%02x:%02x",
		   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6)
		return -1;
	if ((b[0] & 0x01U) != 0U ||
	    (b[0] | b[1] | b[2] | b[3] | b[4] | b[5]) == 0U)
		return -1;

	for (i = 0; i < 6; i++)
		mac_out[i] = (uint8_t)b[i];
	return 0;
}

static int read_board_factory_mac(const char *param_override,
				  const uint8_t *cur_part_buf,
				  size_t cur_part_len,
				  uint8_t mac_out[6])
{
	static const char * const param_mtds[] = {
		"parameter tags",
		"parameter-tags",
		"parameter_tags",
		"tagparam",
		"wlan",
		"wlan_ext",
		"usercfg",
	};
	static const char * const netdev_fallbacks[] = {
		"/sys/class/net/pon/address",
		"/sys/class/net/eth0/address",
		"/sys/class/net/lan1/address",
		"/sys/class/net/br-lan/address",
	};
	size_t i;

	if (param_override && *param_override) {
		size_t plen = 0;
		uint8_t *pbuf = slurp_readonly(param_override, &plen);

		if (pbuf) {
			int rc = parse_mac_from_part_buf(pbuf, plen, mac_out);

			free(pbuf);
			if (rc == 0)
				return 0;
		}
	}

	for (i = 0; i < sizeof(param_mtds) / sizeof(param_mtds[0]); i++) {
		size_t plen = 0;
		uint8_t *pbuf = slurp_mtd_by_name(param_mtds[i], &plen, NULL, 0);

		if (pbuf) {
			int rc = parse_mac_from_part_buf(pbuf, plen, mac_out);

			free(pbuf);
			if (rc == 0)
				return 0;
		}
	}

	/*
	 * Split-JFFS2 defense-in-depth for Syzygy prod-single-104 where OEM
	 * 4 MiB mtd3 ("parameter tags" 0x500000..0x900000) is split into 2 MiB
	 * "parameter tags" + 2 MiB "wlan": concatenate ONLY when at least one
	 * half contains unresolved split JFFS2 orphans across the 2 MiB boundary
	 * (preventing cross-filesystem ino=2 collisions on independent partitions).
	 */
	{
		size_t len_a = 0, len_b = 0;
		uint8_t *buf_a = slurp_mtd_by_name("parameter tags", &len_a, NULL, 0);
		uint8_t *buf_b = slurp_mtd_by_name("wlan", &len_b, NULL, 0);

		if (buf_a && buf_b && len_a > 0 && len_b > 0 &&
		    len_a <= MAX_WLAN_PART_BYTES &&
		    len_b <= MAX_WLAN_PART_BYTES &&
		    !jffs2_buf_is_all_ff(buf_a, len_a) &&
		    !jffs2_buf_is_all_ff(buf_b, len_b) &&
		    !is_mtk_eeprom_magic(buf_a, len_a) &&
		    !is_mtk_eeprom_magic(buf_b, len_b) &&
		    (jffs2_half_has_split_orphans(buf_a, len_a) ||
		     jffs2_half_has_split_orphans(buf_b, len_b))) {
			uint8_t *cat = malloc(len_a + len_b);

			if (cat) {
				int rc;

				memcpy(cat, buf_a, len_a);
				memcpy(cat + len_a, buf_b, len_b);
				rc = parse_mac_from_part_buf(cat, len_a + len_b,
							     mac_out);
				free(cat);
				if (rc == 0) {
					free(buf_a);
					free(buf_b);
					return 0;
				}
			}
		}
		free(buf_a);
		free(buf_b);
	}

	/* Also inspect the active caldata partition buffer (e.g. CT wlan_ext) */
	if (cur_part_buf &&
	    parse_mac_from_part_buf(cur_part_buf, cur_part_len, mac_out) == 0)
		return 0;

	for (i = 0; i < sizeof(netdev_fallbacks) / sizeof(netdev_fallbacks[0]); i++) {
		if (read_sysfs_mac(netdev_fallbacks[i], mac_out) == 0)
			return 0;
	}

	return -1;
}

static int eeprom_mac_is_placeholder(const uint8_t *mac)
{
	/* Unprogrammed zero / multicast / all-0xff */
	if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0U)
		return 1;
	if ((mac[0] & 0x01U) != 0U)
		return 1;
	/* MediaTek / Ralink SDK reference EEPROM OUI (e.g. 00:0c:43:26:60:00) */
	if (mac[0] == 0x00U && mac[1] == 0x0cU && mac[2] == 0x43U)
		return 1;
	return 0;
}

static void derive_la_mac(const uint8_t base_mac[6], uint64_t add,
			  uint8_t out_mac[6])
{
	uint64_t val = 0;
	int i;

	for (i = 0; i < 6; i++)
		val = (val << 8) | base_mac[i];
	val = (val + add) & 0xffffffffffffULL;
	for (i = 5; i >= 0; i--) {
		out_mac[i] = (uint8_t)(val & 0xffULL);
		val >>= 8;
	}
	/* Set locally-administered bit (0x02) and clear multicast bit (0x01) */
	out_mac[0] = (uint8_t)((out_mac[0] | 0x02U) & 0xfeU);
}

static void maybe_patch_placeholder_mac(uint8_t *cal_buf, size_t cal_len,
					const char *param_override,
					const uint8_t *part_buf,
					size_t part_len)
{
	uint8_t base_mac[6], mac_2g[6], mac_5g[6];
	int need_2g, need_5g;

	if (!cal_buf || cal_len < MT_EE_MAC_ADDR2 + 6U)
		return;

	need_2g = eeprom_mac_is_placeholder(&cal_buf[MT_EE_MAC_ADDR]);
	need_5g = eeprom_mac_is_placeholder(&cal_buf[MT_EE_MAC_ADDR2]);
	if (!need_2g && !need_5g)
		return;
	if (read_board_factory_mac(param_override, part_buf, part_len,
				   base_mac) != 0)
		return;

	if (need_2g) {
		derive_la_mac(base_mac, ZTE_WIFI_2G_MAC_OFFSET, mac_2g);
		printf("zte-wlan-caldata: seeded Band0 MAC (0x04) "
		       "%02x:%02x:%02x:%02x:%02x:%02x -> %02x:%02x:%02x:%02x:%02x:%02x\n",
		       cal_buf[4], cal_buf[5], cal_buf[6],
		       cal_buf[7], cal_buf[8], cal_buf[9],
		       mac_2g[0], mac_2g[1], mac_2g[2],
		       mac_2g[3], mac_2g[4], mac_2g[5]);
		memcpy(&cal_buf[MT_EE_MAC_ADDR], mac_2g, 6);
	}

	if (need_5g) {
		derive_la_mac(base_mac, ZTE_WIFI_5G_MAC_OFFSET, mac_5g);
		printf("zte-wlan-caldata: seeded Band1 MAC (0x0a) "
		       "%02x:%02x:%02x:%02x:%02x:%02x -> %02x:%02x:%02x:%02x:%02x:%02x\n",
		       cal_buf[10], cal_buf[11], cal_buf[12],
		       cal_buf[13], cal_buf[14], cal_buf[15],
		       mac_5g[0], mac_5g[1], mac_5g[2],
		       mac_5g[3], mac_5g[4], mac_5g[5]);
		memcpy(&cal_buf[MT_EE_MAC_ADDR2], mac_5g, 6);
	}
}

static int write_atomic(const char *out_path, const uint8_t *data, size_t len)
{
	char tmp_path[512];
	int fd;
	size_t written = 0;

	if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d",
		     out_path, (int)getpid()) >= (int)sizeof(tmp_path))
		return -1;

	fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;

	while (written < len) {
		ssize_t w = write(fd, data + written, len - written);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			unlink(tmp_path);
			return -1;
		}
		written += (size_t)w;
	}

	if (close(fd) != 0) {
		unlink(tmp_path);
		return -1;
	}

	if (rename(tmp_path, out_path) != 0) {
		unlink(tmp_path);
		return -1;
	}

	return 0;
}

static int extract_from_part_buf(uint8_t *part_buf, size_t part_len,
				 const char *src_desc,
				 const char *jffs2_name,
				 const char *param_override,
				 const char *out_path,
				 const char *mt76_eeprom_path)
{
	uint8_t *cal_buf = NULL;
	size_t cal_len = 0;
	int ret = 0;

	if (!part_buf || part_len < 4096)
		return -1;

	/* Case 1: Raw MT7916/MT7915 EEPROM image at offset 0 */
	if (is_mtk_eeprom_magic(part_buf, part_len)) {
		size_t cap = part_len < MT7916_STD_A0K_SIZE ?
			     part_len : MT7916_STD_A0K_SIZE;
		size_t last_non_ff = 0, idx;

		for (idx = cap; idx > 0; idx--) {
			if (part_buf[idx - 1] != 0xff) {
				last_non_ff = idx;
				break;
			}
		}

		if (last_non_ff <= MT7916_STD_30K_SIZE &&
		    part_len >= MT7916_STD_30K_SIZE)
			cal_len = MT7916_STD_30K_SIZE;
		else
			cal_len = cap;

		maybe_patch_placeholder_mac(part_buf, cal_len, param_override,
					    part_buf, part_len);

		if (out_path) {
			if (write_atomic(out_path, part_buf, cal_len) == 0) {
				printf("zte-wlan-caldata: extracted raw EEPROM from %s (%zu bytes, id=0x%02x%02x) -> %s\n",
				       src_desc, cal_len, part_buf[1], part_buf[0], out_path);
			} else {
				ret = 1;
			}
		}
		if (ret == 0 && mt76_eeprom_path) {
			size_t exp_len = mtk_eeprom_export_len(part_buf, cal_len);

			if (write_atomic(mt76_eeprom_path, part_buf, exp_len) == 0) {
				printf("zte-wlan-caldata: extracted mt76 %zuB EEPROM from %s (id=0x%02x%02x) -> %s\n",
				       exp_len, src_desc, part_buf[1], part_buf[0], mt76_eeprom_path);
			} else {
				ret = 1;
			}
		}
		return ret;
	}

	/* Case 2: Read-only JFFS2 extraction with CRC32 validation */
	cal_buf = extract_jffs2_file(part_buf, part_len, jffs2_name, &cal_len);
	if (!cal_buf && strcmp(jffs2_name, "MT7916_EEPROM.bin") != 0)
		cal_buf = extract_jffs2_file(part_buf, part_len,
					     "MT7916_EEPROM.bin", &cal_len);
	if (!cal_buf && strcmp(jffs2_name, "MT7916_EEPROM_bak.bin") != 0)
		cal_buf = extract_jffs2_file(part_buf, part_len,
					     "MT7916_EEPROM_bak.bin", &cal_len);
	if (!cal_buf && strcmp(jffs2_name, "caldata") != 0)
		cal_buf = extract_jffs2_file(part_buf, part_len,
					     "caldata", &cal_len);

	if (!cal_buf || cal_len < 4096 || !is_mtk_eeprom_magic(cal_buf, cal_len)) {
		free(cal_buf);
		return -1;
	}

	maybe_patch_placeholder_mac(cal_buf, cal_len, param_override,
				    part_buf, part_len);

	if (out_path) {
		if (write_atomic(out_path, cal_buf, cal_len) == 0) {
			printf("zte-wlan-caldata: extracted JFFS2 %s from %s (%zu bytes, id=0x%02x%02x) -> %s\n",
			       jffs2_name, src_desc, cal_len, cal_buf[1], cal_buf[0], out_path);
		} else {
			ret = 1;
		}
	}
	if (ret == 0 && mt76_eeprom_path) {
		size_t exp_len = mtk_eeprom_export_len(cal_buf, cal_len);

		if (write_atomic(mt76_eeprom_path, cal_buf, exp_len) == 0) {
			printf("zte-wlan-caldata: extracted mt76 %zuB EEPROM from JFFS2 %s in %s (id=0x%02x%02x) -> %s\n",
			       exp_len, jffs2_name, src_desc, cal_buf[1], cal_buf[0], mt76_eeprom_path);
		} else {
			ret = 1;
		}
	}

	free(cal_buf);
	return ret;
}

int main(int argc, char **argv)
{
	static const char * const wlan_mtds[] = {
		"wlan",
		"wlan_ext",
		"usercfg",
		"caldata",
		"parameter tags",
	};
	const char *in_path = NULL;
	const char *param_path = NULL;
	const char *out_path = NULL;
	const char *mt76_eeprom_path = NULL;
	const char *jffs2_name = "caldata";
	int opt;
	size_t i;

	while ((opt = getopt(argc, argv, "i:p:o:e:n:")) != -1) {
		switch (opt) {
		case 'i':
			in_path = optarg;
			break;
		case 'p':
			param_path = optarg;
			break;
		case 'o':
			out_path = optarg;
			break;
		case 'e':
			mt76_eeprom_path = optarg;
			break;
		case 'n':
			jffs2_name = optarg;
			break;
		default:
			fprintf(stderr,
				"Usage: %s [-i mtd_or_file] [-p param_file] [-n jffs2_name] [-o full_caldata] [-e mt76_4k_eeprom]\n",
				argv[0]);
			return 2;
		}
	}

	if (!out_path && !mt76_eeprom_path) {
		fprintf(stderr,
			"zte-wlan-caldata: missing -o <full_caldata> or -e <mt76_4k_eeprom>\n");
		return 2;
	}

	if (in_path) {
		size_t part_len = 0;
		uint8_t *part_buf = slurp_readonly(in_path, &part_len);
		int rc;

		if (!part_buf || part_len < 4096) {
			fprintf(stderr, "zte-wlan-caldata: failed to read %s\n",
				in_path);
			free(part_buf);
			return 1;
		}
		rc = extract_from_part_buf(part_buf, part_len, in_path,
					   jffs2_name, param_path,
					   out_path, mt76_eeprom_path);
		free(part_buf);
		if (rc < 0) {
			fprintf(stderr,
				"zte-wlan-caldata: no valid MT7916 caldata found in %s\n",
				in_path);
			return 1;
		}
		return rc;
	}

	for (i = 0; i < sizeof(wlan_mtds) / sizeof(wlan_mtds[0]); i++) {
		char mtd_desc[300];
		size_t part_len = 0;
		uint8_t *part_buf;
		int rc;

		snprintf(mtd_desc, sizeof(mtd_desc), "mtd:%s", wlan_mtds[i]);
		part_buf = slurp_mtd_by_name(wlan_mtds[i], &part_len,
					     mtd_desc, sizeof(mtd_desc));
		if (!part_buf)
			continue;

		rc = extract_from_part_buf(part_buf, part_len, mtd_desc,
					   jffs2_name, param_path,
					   out_path, mt76_eeprom_path);
		free(part_buf);
		if (rc >= 0)
			return rc;
	}

	fprintf(stderr,
		"zte-wlan-caldata: no valid MT7916 caldata found in wlan/wlan_ext/usercfg\n");
	return 1;
}
