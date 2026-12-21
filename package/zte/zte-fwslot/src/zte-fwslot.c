// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-fwslot - flash and select the ZTE ZX279133 firmware slots from OpenWrt.
 *
 * Dual-slot mode (`sr1010`):
 *   The SR1010 keeps two firmware slots in flash (`0x600000` and `0x2f00000`).
 *   The vendor bootloader starts the valid slot carrying the highest serial
 *   number. `flash` writes the inactive slot; `switch` verifies the other slot
 *   against its header CRCs and rewrites its header with a higher serial.
 *
 * Single-slot kernel mode (`sr1010-max` merged UBI layout):
 *   `check-kernel` validates a kernel-only SR1010 slot package (`H_FS_SIZE=0`).
 *   `flash-single <mtd_dev> <package.bin>` erases the dedicated `kernel` MTD
 *   partition at `0x600000`, writes stage-2 U-Boot + AES-128-ECB(FIT) skipping
 *   bad blocks, writes the 512-byte version header to the next good block, and
 *   read-back verifies the slot before UBI rootfs upgrade proceeds.
 *
 * Dual-slot mode (`sr7420`, ZXSLC BE7200 MAX):
 *   The SR7420 keeps two 80 MiB firmware slots (`0x800000` and `0x5800000`).
 *   Unlike the SR1010, cspboot reads the 512-byte version header from a *fixed*
 *   offset `slot + 0x43E0000`; it never scans for it.  A package carries the
 *   whole slot body (U-Boot + KERNEL_MAGIC + AES-128-ECB(FIT), padded with
 *   0xff up to 0x43E0000) exactly like the vendor `fw_flashing` package, so
 *   `flash`/`flash-current` only copies already-encrypted bytes and rewrites
 *   the four variable header fields (slot, serial, new flag, CRC2).
 *
 * Safety model for the fixed-header SR7420 layout:
 *   - validate the complete vendor package (outer magic, header CRCs, product,
 *     U-Boot CRC, kernel CRC, kernel magic, body layout) before touching flash;
 *   - refuse slots whose version header block or first U-Boot blocks are bad;
 *   - erase the version header block *first* (the slot is invalid from that
 *     point on, so a power cut boots the other slot), then the body, then the
 *     header is written last;
 *   - skip erased (all-0xff) filler blocks to keep sysupgrade fast;
 *   - invalidate the header again if the read-back verification fails;
 *   - refuse to write the running slot unless the other slot verifiably boots
 *     (override with -f for initial provisioning).
 *
 * Never touches bootloader (`mtd0`), tags, usercfg, or defcfg partitions.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mtd/mtd-user.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define FWSLOT_LOCK_PATH "/var/lock/zte-fwslot.lock"

#define VER_HDR_SIZE	0x200
#define UBOOT_SIZE	0x180000
#define OUTER_HDR_SIZE	0x14
#define MAX_ERASE_SIZE	0x40000

#define KERNEL_MAGIC_SIZE 32	/* in front of the kernel, behind the U-Boot */

#define H_VERSION	0x10
#define H_FW_SIZE	0x30
#define H_KERNEL_SIZE	0x34
#define H_KERNEL_FILEOFS 0x38
#define H_KERNEL_CRC	0x3c
#define H_FS_SIZE	0x40
#define H_FS_FILEOFS	0x44
#define H_FS_CRC	0x48
#define H_PRODUCT	0x6c
#define H_BODY_OFS	0x94
#define H_UBOOT_CRC	0x98
#define H_CRC		0xa4
#define H_BUILD		0xa8
#define H_INNER_MAGIC	0xf4
#define H_SLOT_START	0x1f0
#define H_SERIAL	0x1f4
#define H_NEW		0x1f8
#define H_CRC2		0x1fc

/*
 * SR7420 trial-boot marker ("A/B fallback").
 *
 * cspboot and U-Boot start the valid slot with the highest H_SERIAL (a tie
 * starts slot 0/A); neither of them can run userspace code when the kernel or
 * the root filesystem of a freshly written slot is broken.  A header field the
 * bootloaders do not look at carries a marker instead: a slot written by
 * zte-fwslot is "on trial" until our firmware confirms that it came up.  The
 * early preinit guard demotes the running slot's serial (so the next reset
 * starts the other, known-good slot) and the late boot script promotes it
 * again and clears the marker.  H_CRC2 covers the field and is recomputed on
 * every rewrite; H_CRC only covers [0:0xa4], so the vendor tools keep their
 * header CRC valid.
 */
#define H_TRIAL		0x120
#define TRIAL_MAGIC	0x4c495254u	/* "TRIL", little endian */

static const uint8_t outer_magic[16] = {
	0x99,0x99,0x99,0x99, 0x44,0x44,0x44,0x44,
	0x55,0x55,0x55,0x55, 0xaa,0xaa,0xaa,0xaa,
};
static const uint8_t inner_magic[16] = {
	0x33,0x33,0x33,0x33, 0x66,0x66,0x66,0x66,
	0x99,0x99,0x99,0x99, 0xcc,0xcc,0xcc,0xcc,
};
/* In flash in front of the encrypted kernel (not the header inner magic). */
static const uint8_t kernel_magic[KERNEL_MAGIC_SIZE] = {
	0x33,0x33,0x33,0x33, 0xcc,0xcc,0xcc,0xcc,
	0x88,0x88,0x88,0x88, 0xdd,0xdd,0xdd,0xdd,
	0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff,
	0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff,
};

/*
 * Board layout.  A zero @header_offset means the vendor bootloader scans the
 * slot for the version header (SR1010); a non-zero value makes it a fixed
 * offset (SR7420 cspboot reads slot + 0x43E0000 unconditionally).
 */
struct board_profile {
	const char *id;		/* -b argument */
	const char *compat;	/* device tree compatible */
	const char *product;	/* version header H_PRODUCT */
	uint32_t slot[2];	/* absolute flash offsets */
	uint32_t slot_size;
	uint32_t uboot_size;
	uint32_t body_max;	/* maximum package body length, 0 = no limit */
	uint32_t header_offset;	/* fixed version header offset, 0 = scan */
};

static const struct board_profile board_sr1010 = {
	.id = "sr1010",
	.compat = "zte,zx279133-sr1010",
	.product = "ZXSLC SR1010",
	.slot = { 0x600000, 0x2f00000 },
	.slot_size = 0x2900000,
	.uboot_size = UBOOT_SIZE,
	.body_max = 0,
	.header_offset = 0,
};

static const struct board_profile board_sr7420 = {
	.id = "sr7420",
	.compat = "zte,zx279133-sr7420",
	.product = "ZXSLC SR7420",
	.slot = { 0x800000, 0x5800000 },
	.slot_size = 0x5000000,
	.uboot_size = UBOOT_SIZE,
	.body_max = 0x43e0000,	/* the header block sits right behind it */
	.header_offset = 0x43e0000,
};

static const struct board_profile *const board_profiles[] = {
	&board_sr1010,
	&board_sr7420,
};

static const struct board_profile *board;	/* selected by -b/package/board */
static const char *opt_board_id;		/* -b/--board */
static long opt_slot = -1;			/* -s/--slot: force target slot */
static bool opt_force;				/* -f/--force: skip fallback check */
static bool opt_no_trial;			/* -T: do not arm the trial boot */

static uint32_t crc_table[256];

static void crc_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
		crc_table[i] = c;
	}
}

/* Running CRC: start from 0xffffffff and invert the result at the end. */
static uint32_t crc32_update(uint32_t c, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len--)
		c = crc_table[(c ^ *p++) & 0xff] ^ (c >> 8);
	return c;
}

static uint32_t crc32(const void *buf, size_t len)
{
	return crc32_update(0xffffffffu, buf, len) ^ 0xffffffffu;
}

static uint32_t rd32(const uint8_t *p, size_t ofs)
{
	return p[ofs] | ((uint32_t)p[ofs + 1] << 8) |
	       ((uint32_t)p[ofs + 2] << 16) | ((uint32_t)p[ofs + 3] << 24);
}

static void wr32(uint8_t *p, size_t ofs, uint32_t v)
{
	p[ofs] = v;
	p[ofs + 1] = v >> 8;
	p[ofs + 2] = v >> 16;
	p[ofs + 3] = v >> 24;
}

__attribute__((noreturn)) static void die(const char *msg)
{
	fprintf(stderr, "zte-fwslot: %s: %s\n", msg, strerror(errno));
	exit(1);
}

/* Like die(), but for a plain logic error without a meaningful errno. */
__attribute__((noreturn)) static void fail(const char *msg)
{
	fprintf(stderr, "zte-fwslot: %s\n", msg);
	exit(1);
}

/* Read a sysfs attribute of an MTD device as an unsigned value. */
static long mtd_sysfs_u(int index, const char *attr)
{
	char path[64], buf[32];
	int fd, n;

	snprintf(path, sizeof(path), "/sys/class/mtd/mtd%d/%s", index, attr);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	return strtol(buf, NULL, 0);
}

/* Find the MTD partition that starts at the given absolute flash offset. */
static int mtd_find_by_offset(uint32_t offset)
{
	DIR *d = opendir("/sys/class/mtd");
	struct dirent *e;
	int found = -1;

	if (!d)
		return -1;	/* no MTD subsystem: offline `check` still works */
	while ((e = readdir(d))) {
		int idx;

		if (sscanf(e->d_name, "mtd%d", &idx) != 1)
			continue;
		if (strchr(e->d_name, 'r'))	/* skip mtdNro aliases */
			continue;
		if (mtd_sysfs_u(idx, "offset") == (long)offset) {
			found = idx;
			break;
		}
	}
	closedir(d);
	return found;
}

/* Parse /dev/mtdN or mtdN into an MTD index, or -1 if non-standard path. */
static int mtd_parse_index(const char *dev)
{
	const char *p = strrchr(dev, '/');
	char *end = NULL;
	long idx;

	p = p ? p + 1 : dev;
	if (strncmp(p, "mtd", 3) != 0 || !isdigit((unsigned char)p[3]))
		return -1;
	idx = strtol(p + 3, &end, 10);
	if (!end || *end != '\0' || idx < 0 || idx > 255)
		return -1;
	return (int)idx;
}

static const struct board_profile *board_by_id(const char *id)
{
	for (size_t i = 0; i < sizeof(board_profiles) / sizeof(board_profiles[0]); i++)
		if (!strcmp(board_profiles[i]->id, id))
			return board_profiles[i];
	return NULL;
}

/* Which supported board does this package's H_PRODUCT string belong to? */
static const struct board_profile *board_by_product(const uint8_t *hdr)
{
	for (size_t i = 0; i < sizeof(board_profiles) / sizeof(board_profiles[0]); i++) {
		size_t len = strlen(board_profiles[i]->product);

		if (!strncmp((const char *)hdr + H_PRODUCT, board_profiles[i]->product, len))
			return board_profiles[i];
	}
	return NULL;
}

/* Does the file contain @needle? Used for trusted DT data. */
static bool file_contains(const char *path, const char *needle)
{
	char buf[4096];
	FILE *f = fopen(path, "rb");
	size_t n;

	if (!f)
		return false;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	return strstr(buf, needle) != NULL;
}

/*
 * Identify the board without a package: by the device tree compatible list,
 * then by which of the known slot partitions actually exists.  The last
 * fallback also covers the single-slot SR1010 Max layout, which only has the
 * `kernel` partition at 0x600000.
 */
static const struct board_profile *board_detect(void)
{
	if (file_contains("/proc/device-tree/compatible", "zte,zx279133-sr7420"))
		return &board_sr7420;
	if (file_contains("/proc/device-tree/compatible", "zte,zx279133-sr1010"))
		return &board_sr1010;

	for (size_t i = 0; i < sizeof(board_profiles) / sizeof(board_profiles[0]); i++) {
		const struct board_profile *p = board_profiles[i];

		if (mtd_find_by_offset(p->slot[0]) >= 0 &&
		    mtd_find_by_offset(p->slot[1]) >= 0)
			return p;
	}
	if (mtd_find_by_offset(board_sr1010.slot[0]) >= 0)
		return &board_sr1010;	/* SR1010 Max: only the first slot exists */
	return NULL;
}

/*
 * Select the board profile.  A package's product string is authoritative for
 * package commands (offline `check` must work on a build host), but it may not
 * contradict the board we are actually running on.  Without a package the
 * board must be detectable, or -b has to name it.
 */
static const struct board_profile *board_resolve(const uint8_t *hdr)
{
	const struct board_profile *detected = board_detect();
	const struct board_profile *p = NULL;

	if (opt_board_id) {
		p = board_by_id(opt_board_id);
		if (!p) {
			fprintf(stderr, "zte-fwslot: unknown board %s\n", opt_board_id);
			exit(1);
		}
	}
	if (hdr) {
		const struct board_profile *by_product = board_by_product(hdr);

		if (!by_product)
			fail("package is not for a supported product");
		if (p && p != by_product)
			fail("package product does not match the selected board");
		if (detected && detected != by_product) {
			fprintf(stderr,
				"zte-fwslot: package is for %s but this board is %s\n",
				by_product->product, detected->product);
			exit(1);
		}
		return by_product;
	}
	if (!p)
		p = detected;
	if (!p)
		fail("cannot identify the board (use -b sr1010|sr7420)");
	return p;
}

struct mtd {
	int fd;
	struct mtd_info_user info;
};

static void mtd_open_path(struct mtd *m, const char *path, bool writable)
{
	m->fd = open(path, writable ? O_RDWR : O_RDONLY);
	if (m->fd < 0)
		die(path);
	if (ioctl(m->fd, MEMGETINFO, &m->info) < 0)
		die("MEMGETINFO");
	if (m->info.erasesize < VER_HDR_SIZE ||
	    m->info.erasesize > MAX_ERASE_SIZE) {
		errno = EINVAL;
		die("unsupported MTD erasesize");
	}
}

static void mtd_open(struct mtd *m, int index, bool writable)
{
	char path[32];

	snprintf(path, sizeof(path), "/dev/mtd%d", index);
	mtd_open_path(m, path, writable);
}

static bool mtd_bad(struct mtd *m, uint64_t ofs)
{
	long long o = ofs;

	return ioctl(m->fd, MEMGETBADBLOCK, &o) > 0;
}

/*
 * Both the vendor U-Boot and the kernel locate the payload by skipping the
 * blocks the bad block table lists, so a block that cannot be written must be
 * listed there, or everything behind it would be read from the wrong place.
 */
static void mtd_mark_bad(struct mtd *m, uint64_t ofs)
{
	long long o = ofs;

	if (ioctl(m->fd, MEMSETBADBLOCK, &o) < 0)
		perror("  could not mark the block bad");
}

static int mtd_erase(struct mtd *m, uint64_t ofs)
{
	struct erase_info_user e = { .start = ofs, .length = m->info.erasesize };

	ioctl(m->fd, MEMUNLOCK, &e);
	return ioctl(m->fd, MEMERASE, &e);
}

static void mtd_read(struct mtd *m, uint64_t ofs, void *buf, size_t len)
{
	if (lseek(m->fd, ofs, SEEK_SET) < 0 || read(m->fd, buf, len) != (ssize_t)len)
		die("mtd read");
}

/* Non-fatal mtd read, for probing headers that may be unreadable. */
static bool mtd_try_read(struct mtd *m, uint64_t ofs, void *buf, size_t len)
{
	return lseek(m->fd, ofs, SEEK_SET) >= 0 &&
	       read(m->fd, buf, len) == (ssize_t)len;
}

/*
 * Locate a slot's version header.  The SR1010 bootloader scans for it, so every
 * good erase block is probed.  The SR7420 cspboot reads it from a fixed offset
 * (slot + 0x43E0000) and never scans, so only that block is considered.
 * Returns the offset within the slot, or -1, and fills *serial when found.
 */
static long slot_scan(struct mtd *m, uint32_t *serial)
{
	uint8_t hdr[VER_HDR_SIZE];
	uint32_t bs = m->info.erasesize;

	if (board->header_offset) {
		uint64_t ofs = board->header_offset;

		if (ofs + VER_HDR_SIZE > m->info.size || mtd_bad(m, ofs))
			return -1;
		if (!mtd_try_read(m, ofs, hdr, sizeof(hdr)))
			return -1;
		if (memcmp(hdr + H_INNER_MAGIC, inner_magic, 16))
			return -1;
		if (crc32(hdr, H_CRC) != rd32(hdr, H_CRC) ||
		    crc32(hdr, H_CRC2) != rd32(hdr, H_CRC2))
			return -1;
		if (serial)
			*serial = rd32(hdr, H_SERIAL);
		return (long)ofs;
	}

	for (uint64_t ofs = 0; ofs + VER_HDR_SIZE <= m->info.size; ofs += bs) {
		if (mtd_bad(m, ofs))
			continue;
		mtd_read(m, ofs, hdr, sizeof(hdr));
		if (memcmp(hdr + H_INNER_MAGIC, inner_magic, 16))
			continue;
		if (crc32(hdr, H_CRC) != rd32(hdr, H_CRC))
			continue;
		if (serial)
			*serial = rd32(hdr, H_SERIAL);
		return ofs;
	}
	return -1;
}

/* Highest serial across known slots, 0 if none has a valid header. */
static uint32_t max_serial(void)
{
	uint32_t best = 0;

	for (int s = 0; s < 2; s++) {
		int idx = mtd_find_by_offset(board->slot[s]);
		struct mtd m;
		uint32_t serial;

		if (idx < 0)
			continue;
		mtd_open(&m, idx, false);
		if (slot_scan(&m, &serial) >= 0 && serial > best)
			best = serial;
		close(m.fd);
	}
	return best;
}

/*
 * The vendor U-Boot passes its T_BOOT_PARA (1400 bytes) as /chosen/versioninfo.
 * The bootinfo driver decodes it into /sys/firmware/zx279133/slot_offset; that
 * attribute does not exist on boards the driver does not claim, so decode the
 * property here as a fallback.  Offsets come from the SR1010 driver, the record
 * format is the same one cspboot fills on this SoC family.  Returns the
 * absolute slot offset, or -1 when the property is absent or inconsistent with
 * the expected board layout.
 */
#define VERSIONINFO_SIZE	1400
#define VI_MAGIC0		0xcccccccc
#define VI_MAGIC1		0x55555555
#define VI_MAGIC2		0xaaaaaaaa
#define VI_MAGIC3		0x11111111
#define VI_SLOT_COUNT		0x38
#define VI_BOOT_SLOT		0x3c
#define VI_ROOTFS_SLOT		0x134
#define VI_SLOT_RECORD		0x13c
#define VI_SLOT_STRIDE		0x21c
#define VI_FW_HEADER		0x1c

static long versioninfo_slot_offset(void)
{
	uint8_t buf[VERSIONINFO_SIZE];
	FILE *f;
	size_t n;
	uint32_t count, slot;
	const uint8_t *rec, *vh;
	uint32_t so, ho;

	f = fopen("/proc/device-tree/chosen/versioninfo", "rb");
	if (!f)
		return -1;
	n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	if (n != sizeof(buf))
		return -1;
	if (rd32(buf, 0) != VI_MAGIC0 || rd32(buf, 4) != VI_MAGIC1 ||
	    rd32(buf, 8) != VI_MAGIC2 || rd32(buf, 12) != VI_MAGIC3)
		return -1;
	count = rd32(buf, VI_SLOT_COUNT);
	if (!count || count > 2)
		return -1;
	slot = rd32(buf, VI_BOOT_SLOT);
	if (slot >= count || rd32(buf, VI_ROOTFS_SLOT) != slot)
		return -1;
	rec = buf + VI_SLOT_RECORD + (size_t)slot * VI_SLOT_STRIDE;
	vh = rec + VI_FW_HEADER;
	/* The bootloader stores a verbatim copy of the slot's version header. */
	if (rd32(vh, H_INNER_MAGIC) != 0x33333333 ||
	    rd32(vh, H_INNER_MAGIC + 4) != 0x66666666 ||
	    rd32(vh, H_INNER_MAGIC + 8) != 0x99999999 ||
	    rd32(vh, H_INNER_MAGIC + 12) != 0xcccccccc)
		return -1;
	so = rd32(rec, 0x10);
	ho = rd32(rec, 0x8);
	if (!board || so != board->slot[slot])
		return -1;
	if (board->header_offset && ho != so + board->header_offset)
		return -1;
	return (long)so;
}

/* Offset of the slot the system booted from, -1 when the kernel does not say. */
static long running_slot_offset(void)
{
	char buf[32];
	FILE *f = fopen("/sys/firmware/zx279133/slot_offset", "r");

	if (f) {
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);

		fclose(f);
		buf[n] = 0;
		if (n) {
			char *end = NULL;
			long so;

			/* The attribute is "0x%08x"; accept plain decimal too. */
			so = strtol(buf, &end, 0);
			if (end != buf && so > 0)
				return so;
		}
	}
	return versioninfo_slot_offset();
}

static int slot_index(long offset)
{
	return offset == (long)board->slot[0] ? 0 :
	       offset == (long)board->slot[1] ? 1 : -1;
}

/* A part of the payload and the CRC its version header promises. */
struct region {
	const char *fail;
	uint64_t start, len;
	uint32_t want, crc;
};

static void region_feed(struct region *r, uint64_t pos, const uint8_t *buf,
			size_t n)
{
	uint64_t lo = pos > r->start ? pos : r->start;
	uint64_t end = r->start + r->len;
	uint64_t hi = pos + n < end ? pos + n : end;

	if (lo < hi)
		r->crc = crc32_update(r->crc, buf + (lo - pos), hi - lo);
}

/*
 * Serialize writers.  Two concurrent flash/switch invocations (LuCI and a
 * command line session) must not interleave header rewrites or serial
 * increments.  /var/lock may not exist yet in preinit, so fall back to /tmp.
 */
static int fwslot_lock_acquire(void)
{
	const char *path = getenv("ZTE_FWSLOT_LOCK");
	int fd;

	if (!path || !path[0])
		path = FWSLOT_LOCK_PATH;
	fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0 && strcmp(path, FWSLOT_LOCK_PATH) == 0 &&
	    (errno == ENOENT || errno == EACCES || errno == EROFS))
		fd = open("/tmp/zte-fwslot.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
		die("open fwslot lock");
	while (flock(fd, LOCK_EX) < 0) {
		if (errno == EINTR)
			continue;
		close(fd);
		die("lock fwslot");
	}
	return fd;
}

static bool parse_u32_strict(const char *s, uint32_t *out)
{
	char *end = NULL;
	unsigned long long v;

	if (!s || !isdigit((unsigned char)s[0]))
		return false;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || !end || *end != '\0' || v > UINT32_MAX)
		return false;
	*out = (uint32_t)v;
	return true;
}

/*
 * Check a slot against the version header the bootloader goes by: the header
 * itself, then the U-Boot, the kernel and (when requested and H_FS_SIZE > 0)
 * the root filesystem. Returns NULL for an intact slot, otherwise what is
 * wrong with it.
 *
 * @include_fs is false for the "would this slot still boot?" safety check: the
 * vendor jffs2 rootfs is modified at runtime, so H_FS_CRC no longer matches
 * even though cspboot/U-Boot boot the slot just fine.
 */
static const char *slot_verify_regions(struct mtd *m, const uint8_t *hdr,
				       bool include_fs)
{
	uint32_t bs = m->info.erasesize;
	uint64_t body_len = rd32(hdr, H_FW_SIZE);
	uint32_t koff = rd32(hdr, H_KERNEL_FILEOFS);
	uint32_t foff = rd32(hdr, H_FS_FILEOFS);
	uint32_t fsz = rd32(hdr, H_FS_SIZE);
	uint64_t kstart = UBOOT_SIZE + KERNEL_MAGIC_SIZE;
	uint64_t pos = 0, ofs = 0;
	const char *bad = NULL;
	struct region r[3];
	int nr = (include_fs && fsz) ? 3 : 2;
	uint8_t *buf;

	if (bs < VER_HDR_SIZE || bs > MAX_ERASE_SIZE || m->info.size < bs)
		return "invalid MTD geometry";
	if (crc32(hdr, H_CRC) != rd32(hdr, H_CRC) ||
	    crc32(hdr, H_CRC2) != rd32(hdr, H_CRC2))
		return "version header CRC mismatch";
	if (fsz && foff < koff)
		return "bad firmware layout";

	r[0] = (struct region){ "U-Boot CRC mismatch", 0, UBOOT_SIZE,
				rd32(hdr, H_UBOOT_CRC), 0xffffffffu };
	r[1] = (struct region){ "kernel CRC mismatch", kstart,
				rd32(hdr, H_KERNEL_SIZE),
				rd32(hdr, H_KERNEL_CRC), 0xffffffffu };
	r[2] = (struct region){ "root filesystem CRC mismatch",
				kstart + (foff - koff), fsz,
				rd32(hdr, H_FS_CRC), 0xffffffffu };
	if (body_len > m->info.size)
		return "bad firmware layout";
	for (int i = 0; i < nr; i++)
		if (r[i].start + r[i].len > body_len)
			return "bad firmware layout";

	buf = malloc(bs);
	if (!buf)
		return "out of memory";
	while (pos < body_len) {
		size_t n = body_len - pos < bs ? body_len - pos : bs;

		if (ofs + bs > m->info.size) {
			bad = "payload runs past the end of the slot";
			break;
		}
		if (mtd_bad(m, ofs)) {
			ofs += bs;
			continue;
		}
		if (pread(m->fd, buf, n, ofs) != (ssize_t)n) {
			bad = "read error";
			break;
		}
		for (int i = 0; i < nr; i++)
			region_feed(&r[i], pos, buf, n);
		pos += n;
		ofs += bs;
	}
	free(buf);
	if (bad)
		return bad;
	for (int i = 0; i < nr; i++)
		if ((r[i].crc ^ 0xffffffffu) != r[i].want)
			return r[i].fail;
	return NULL;
}

/* Full verification: header + payload + rootfs when the package has one. */
static const char *slot_verify(struct mtd *m, const uint8_t *hdr)
{
	return slot_verify_regions(m, hdr, true);
}

/* "Would cspboot/U-Boot still boot this slot?" (no rootfs CRC, see above). */
static const char *slot_verify_bootable(struct mtd *m, const uint8_t *hdr)
{
	return slot_verify_regions(m, hdr, false);
}

static void invalidate_header(struct mtd *m, uint64_t hofs);

/* Is the trial-boot marker set in this version header? */
static bool hdr_trial(const uint8_t *hdr)
{
	return rd32(hdr, H_TRIAL) == TRIAL_MAGIC;
}

/*
 * Open slot @slot and read its version header.  Returns -1 when the slot has no
 * MTD partition or no valid header; on success *m is open (the caller closes
 * it) and *hpos is the header offset inside the partition.
 */
static int slot_header_open(int slot, bool writable, struct mtd *m,
			    uint8_t *hdr, long *hpos)
{
	int idx = mtd_find_by_offset(board->slot[slot]);
	uint32_t serial;

	if (idx < 0)
		return -1;
	mtd_open(m, idx, writable);
	*hpos = slot_scan(m, &serial);
	if (*hpos < 0 || !mtd_try_read(m, *hpos, hdr, VER_HDR_SIZE)) {
		close(m->fd);
		return -1;
	}
	return 0;
}

/* Read the other slot's serial; 0 when it has no valid header. */
static uint32_t slot_other_serial(int slot)
{
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	long hpos;
	uint32_t serial = 0;

	if (slot_header_open(slot ^ 1, false, &m, hdr, &hpos) == 0) {
		serial = rd32(hdr, H_SERIAL);
		close(m.fd);
	}
	return serial;
}

/* Would the other slot still boot?  NULL when it would. */
static const char *slot_other_bootable(int slot)
{
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	long hpos;
	const char *why;

	if (slot_header_open(slot ^ 1, false, &m, hdr, &hpos) < 0)
		return "no valid version header";
	why = slot_verify_bootable(&m, hdr);
	close(m.fd);
	return why;
}

/*
 * Rewrite one version header block in place.  The block is erased first, so a
 * power cut in the window leaves the slot invalid and cspboot starts the other
 * slot; when the read-back verification fails the header is erased again
 * instead of leaving a half-written one behind.
 */
static void slot_header_write(struct mtd *m, uint64_t hofs, const uint8_t *hdr)
{
	uint32_t bs = m->info.erasesize;
	uint8_t rb[VER_HDR_SIZE];
	uint8_t *blk;

	if (mtd_bad(m, hofs)) {
		errno = EIO;
		die("version header block is bad; header left untouched");
	}
	blk = malloc(bs);
	if (!blk)
		die("out of memory");
	memset(blk, 0xff, bs);
	memcpy(blk, hdr, VER_HDR_SIZE);
	if (mtd_erase(m, hofs) < 0)
		die("erase the version header block");
	if (lseek(m->fd, hofs, SEEK_SET) < 0 ||
	    write(m->fd, blk, bs) != (ssize_t)bs)
		die("write the version header block");
	fsync(m->fd);
	free(blk);

	if (!mtd_try_read(m, hofs, rb, sizeof(rb)) ||
	    memcmp(rb + H_INNER_MAGIC, inner_magic, 16) ||
	    crc32(rb, H_CRC) != rd32(rb, H_CRC) ||
	    crc32(rb, H_CRC2) != rd32(rb, H_CRC2) ||
	    rd32(rb, H_SERIAL) != rd32(hdr, H_SERIAL)) {
		fprintf(stderr, "zte-fwslot: header verify failed after rewrite\n");
		invalidate_header(m, hofs);
		errno = EIO;
		die("version header left invalid after a failed rewrite");
	}
}

/* Track the package layout once the header has been validated. */
struct package {
	uint8_t *data;
	size_t size;
	const uint8_t *hdr;	/* version header */
	const uint8_t *body;
	uint32_t body_ofs;	/* file offset of the body */
	uint32_t body_len;
};

static void package_load(struct package *p, const char *path)
{
	FILE *f = fopen(path, "rb");
	long size = 0;
	uint64_t hdr_ofs, body_ofs;

	if (!f)
		die(path);
	if (fseek(f, 0, SEEK_END) < 0 || (size = ftell(f)) < 0 ||
	    fseek(f, 0, SEEK_SET) < 0) {
		fclose(f);
		die("stat package");
	}
	if (size < OUTER_HDR_SIZE + VER_HDR_SIZE) {
		fclose(f);
		errno = EINVAL;
		die("package too small");
	}
	p->data = malloc((size_t)size);
	if (!p->data || fread(p->data, 1, (size_t)size, f) != (size_t)size) {
		fclose(f);
		die("read package");
	}
	fclose(f);
	p->size = (size_t)size;

	if (memcmp(p->data, outer_magic, 16))
		errno = EINVAL, die("not a ZTE upgrade package");
	hdr_ofs = (uint64_t)OUTER_HDR_SIZE + (uint64_t)rd32(p->data, 0x10);
	if (hdr_ofs + VER_HDR_SIZE > (uint64_t)p->size) {
		errno = EINVAL;
		die("truncated header");
	}
	body_ofs = hdr_ofs + VER_HDR_SIZE;
	p->hdr = p->data + hdr_ofs;

	/*
	 * Unsigned packages put the body directly behind the version header
	 * (0x214).  A signed vendor package keeps a 0x100 byte signature gap and
	 * records 0x314 in H_BODY_OFS, so fall back to that when the size only
	 * matches then.
	 */
	if ((uint64_t)rd32(p->hdr, H_FW_SIZE) !=
	    (uint64_t)p->size - body_ofs) {
		uint64_t alt = body_ofs + 0x100;

		if (alt <= (uint64_t)p->size &&
		    (uint64_t)rd32(p->hdr, H_FW_SIZE) == (uint64_t)p->size - alt)
			body_ofs = alt;
		else {
			errno = EINVAL;
			die("body size mismatch");
		}
	}
	if (body_ofs > UINT32_MAX || (uint64_t)p->size - body_ofs > UINT32_MAX) {
		errno = EINVAL;
		die("package too large");
	}
	p->body_ofs = (uint32_t)body_ofs;
	p->body = p->data + body_ofs;
	p->body_len = (uint32_t)((uint64_t)p->size - body_ofs);

	if (memcmp(p->hdr + H_INNER_MAGIC, inner_magic, 16))
		errno = EINVAL, die("bad version header");
	if (crc32(p->hdr, H_CRC) != rd32(p->hdr, H_CRC) ||
	    crc32(p->hdr, H_CRC2) != rd32(p->hdr, H_CRC2))
		errno = EINVAL, die("header CRC mismatch");

	/* The product string selects the board layout for package commands. */
	board = board_resolve(p->hdr);

	if (rd32(p->hdr, H_FW_SIZE) != p->body_len ||
	    p->body_len < board->uboot_size + KERNEL_MAGIC_SIZE) {
		errno = EINVAL;
		die("body size mismatch");
	}

	uint32_t koff = rd32(p->hdr, H_KERNEL_FILEOFS);
	uint32_t ksz = rd32(p->hdr, H_KERNEL_SIZE);
	uint32_t foff = rd32(p->hdr, H_FS_FILEOFS);
	uint32_t fsz = rd32(p->hdr, H_FS_SIZE);

	if (!ksz || koff < p->body_ofs || (uint64_t)koff + ksz > p->size ||
	    (fsz && (foff < p->body_ofs || foff < koff)) ||
	    (uint64_t)foff + fsz > p->size) {
		errno = EINVAL;
		die("region outside package");
	}
	if (board->body_max && p->body_len > board->body_max) {
		errno = EINVAL;
		die("payload does not fit in front of the version header");
	}
	if (board->header_offset) {
		uint32_t body_ofs_field = rd32(p->hdr, H_BODY_OFS);

		if (body_ofs_field && body_ofs_field != p->body_ofs) {
			errno = EINVAL;
			die("H_BODY_OFS does not match the package layout");
		}
		/*
		 * cspboot finds the kernel by scanning for KERNEL_MAGIC and
		 * U-Boot decrypts it right behind the magic, so the mismatch
		 * would only show up as an unbootable slot.
		 */
		if (koff - p->body_ofs != board->uboot_size + KERNEL_MAGIC_SIZE ||
		    p->body_len < board->uboot_size + KERNEL_MAGIC_SIZE ||
		    memcmp(p->body + board->uboot_size, kernel_magic,
			   KERNEL_MAGIC_SIZE)) {
			errno = EINVAL;
			die("kernel is not where the bootloader expects it");
		}
		if (fsz) {
			uint64_t fend = (uint64_t)(foff - p->body_ofs) + fsz;

			if (fend > board->header_offset) {
				errno = EINVAL;
				die("root filesystem overlaps the version header");
			}
		}
	}

	if (crc32(p->body, board->uboot_size) != rd32(p->hdr, H_UBOOT_CRC))
		errno = EINVAL, die("U-Boot CRC mismatch");
	/*
	 * The CRC check above only proves that the U-Boot blob matches the
	 * header field inside this same package.  Also require the blob to be
	 * one of the known-good SR7420 U-Boot builds: a package built with a
	 * wrong/mistaken U-Boot would otherwise be self-consistent and be
	 * flashed (and accepted by cspboot).  U-Boot only changes for bug fixes
	 * -- keep this list, ALLOWED_UBOOT in target/linux/zte/mkfw/
	 * sr7420-mkfw.py and the U-Boot whitelist section of
	 * docs/ttl-flash-sr7420.md in sync.
	 */
	if (board->header_offset) {
		static const uint32_t uboot_ok[] = {
			0xd8af8fc0u,	/* patched7 */
			0x3c693052u,	/* patched8: bootfail fallback hook */
		};
		uint32_t ucrc = rd32(p->hdr, H_UBOOT_CRC);
		size_t i;

		for (i = 0; i < sizeof(uboot_ok) / sizeof(uboot_ok[0]); i++)
			if (uboot_ok[i] == ucrc)
				break;
		if (i == sizeof(uboot_ok) / sizeof(uboot_ok[0]) &&
		    !getenv("SR7420_ALLOW_UNKNOWN_UBOOT")) {
			char msg[160];

			snprintf(msg, sizeof(msg),
				 "U-Boot is not a known-good SR7420 build (crc %#08x); "
				 "see the U-Boot whitelist section in "
				 "docs/ttl-flash-sr7420.md", ucrc);
			errno = EINVAL;
			die(msg);
		}
	}
	if (crc32(p->data + koff, ksz) != rd32(p->hdr, H_KERNEL_CRC))
		errno = EINVAL, die("kernel CRC mismatch");
	if (fsz > 0) {
		if (crc32(p->data + foff, fsz) != rd32(p->hdr, H_FS_CRC))
			errno = EINVAL, die("rootfs CRC mismatch");
	} else if (rd32(p->hdr, H_FS_CRC) != 0) {
		errno = EINVAL;
		die("non-zero rootfs CRC on kernel-only package");
	}
}

/*
 * Write one full erase block at or after @ofs, skipping bad blocks, and return
 * the offset after it. The slot is erased beforehand and @buf must hold a full
 * erase block, padded with 0xff by the caller.
 */
static uint64_t write_block(struct mtd *m, uint64_t ofs, const uint8_t *buf)
{
	uint32_t bs = m->info.erasesize;

	while (ofs < m->info.size) {
		if (mtd_bad(m, ofs)) {
			fprintf(stderr, "  skip bad block at %#llx\n",
				(unsigned long long)ofs);
			ofs += bs;
			continue;
		}
		if (lseek(m->fd, ofs, SEEK_SET) < 0 ||
		    write(m->fd, buf, bs) != (ssize_t)bs) {
			fprintf(stderr, "  write failed at %#llx, marking the block bad\n",
				(unsigned long long)ofs);
			mtd_mark_bad(m, ofs);
			ofs += bs;
			continue;
		}
		return ofs + bs;
	}
	errno = ENOSPC;
	die("ran out of good blocks");
	return 0;
}

static uint32_t count_good_blocks_range(struct mtd *m, uint64_t start,
					uint64_t end)
{
	uint32_t bs = m->info.erasesize, good = 0;

	for (uint64_t ofs = start; ofs < end; ofs += bs) {
		if (!mtd_bad(m, ofs))
			good++;
	}
	return good;
}

static uint32_t count_good_blocks(struct mtd *m)
{
	return count_good_blocks_range(m, 0, m->info.size);
}

/*
 * Return the first good block at or after @ofs, before @limit.  The vendor
 * bootloader skips bad blocks when it reads a slot, so writing sequentially
 * over the good blocks keeps the logical payload stream intact.
 */
static uint64_t next_good_block(struct mtd *m, uint64_t ofs, uint64_t limit)
{
	uint32_t bs = m->info.erasesize;

	for (; ofs < limit; ofs += bs) {
		if (mtd_bad(m, ofs)) {
			fprintf(stderr, "  skip bad block at %#llx\n",
				(unsigned long long)ofs);
			continue;
		}
		return ofs;
	}
	errno = ENOSPC;
	die("ran out of good blocks before the version header");
	return 0;
}

static bool block_is_erased(const uint8_t *buf, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++)
		if (buf[i] != 0xff)
			return false;
	return true;
}

/*
 * End of the meaningful payload (U-Boot, kernel, rootfs) within the slot,
 * rounded up to an erase block.  The 0xff filler behind it is not written: an
 * erased block already reads back as 0xff, which saves tens of MiB of writes
 * during sysupgrade.
 */
static uint64_t package_payload_end(const struct package *p, uint32_t bs)
{
	uint64_t end = board->uboot_size;
	uint64_t kend = (uint64_t)rd32(p->hdr, H_KERNEL_FILEOFS) - p->body_ofs +
			rd32(p->hdr, H_KERNEL_SIZE);
	uint32_t fsz = rd32(p->hdr, H_FS_SIZE);

	if (kend > end)
		end = kend;
	if (fsz) {
		uint64_t fend = (uint64_t)rd32(p->hdr, H_FS_FILEOFS) -
				p->body_ofs + fsz;

		if (fend > end)
			end = fend;
	}
	return ((end + bs - 1) / bs) * bs;
}

static void invalidate_header(struct mtd *m, uint64_t hofs)
{
	if (mtd_erase(m, hofs) < 0)
		perror("zte-fwslot: could not invalidate the version header");
	else
		fprintf(stderr, "zte-fwslot: version header erased again; slot left invalid\n");
}

/*
 * SR7420 fixed-header slot write.
 *
 *   1. preflight: header block and U-Boot area must be good, and the body
 *      region must hold enough good blocks for the meaningful payload;
 *   2. erase the version header block first -> the slot is invalid from that
 *      moment on, so a power cut makes cspboot pick the other slot;
 *   3. erase the body region, write the payload over the good blocks and skip
 *      bad ones (the bootloader skips the same blocks), skipping all-0xff
 *      blocks of the filler;
 *   4. write the version header to its fixed offset last, with the target slot
 *      address, max serial + 1 and a recomputed CRC2;
 *   5. read back and verify the header and payload CRCs.  If verification
 *      fails the header is erased again so the slot cannot be selected.
 */
static void write_slot_fixed(struct mtd *m, const struct package *p,
			     uint32_t slot_ofs, uint32_t serial)
{
	uint32_t bs = m->info.erasesize;
	uint64_t hofs = board->header_offset;
	uint64_t end = package_payload_end(p, bs);
	uint8_t hdr[VER_HDR_SIZE], read_hdr[VER_HDR_SIZE];
	uint8_t *blk;
	uint32_t needed, good, read_serial = 0;
	uint64_t phys = 0, l;
	const char *why;

	if (hofs % bs || hofs + bs > m->info.size) {
		errno = ENOSPC;
		die("version header does not fit in the target slot");
	}
	if (end > hofs) {
		errno = ENOSPC;
		die("payload overlaps the version header");
	}
	if (mtd_bad(m, hofs)) {
		errno = EIO;
		die("version header block is bad; slot unusable");
	}
	for (uint64_t o = 0; o < board->uboot_size; o += bs) {
		if (!mtd_bad(m, o))
			continue;
		fprintf(stderr,
			"zte-fwslot: bad block at %#llx in the U-Boot area; flash untouched\n",
			(unsigned long long)o);
		errno = EIO;
		die("refusing to flash a slot whose U-Boot area is bad");
	}
	needed = (uint32_t)(end / bs);
	good = count_good_blocks_range(m, 0, hofs);
	if (good < needed) {
		fprintf(stderr,
			"zte-fwslot: need %u good eraseblocks, only %u available; flash untouched\n",
			needed, good);
		errno = ENOSPC;
		die("insufficient good blocks in the slot body");
	}

	memcpy(hdr, p->hdr, VER_HDR_SIZE);
	wr32(hdr, H_SLOT_START, slot_ofs);
	wr32(hdr, H_SERIAL, serial);
	wr32(hdr, H_NEW, 1);
	/*
	 * Arm the one-shot fallback: the first boot of this slot goes through
	 * the preinit guard and only a successful boot clears the marker again.
	 * A package header with the trial marker already set carries the same
	 * marker through the vendor fw_flashing path.
	 */
	wr32(hdr, H_TRIAL, opt_no_trial ? 0 : TRIAL_MAGIC);
	/* H_CRC covers [0:0xa4] and is unaffected; H_CRC2 covers the serial. */
	wr32(hdr, H_CRC2, crc32(hdr, H_CRC2));

	blk = malloc(bs);
	if (!blk)
		die("out of memory");
	memset(blk, 0xff, bs);

	/* 1. Invalidate the slot before touching its payload. */
	if (mtd_erase(m, hofs) < 0)
		die("erase the version header block");
	fsync(m->fd);

	/* 2. Erase the body so stale data cannot be mistaken for the new one. */
	for (uint64_t o = 0; o < hofs; o += bs) {
		if (mtd_bad(m, o))
			continue;
		if (mtd_erase(m, o) == 0)
			continue;
		if (o < board->uboot_size) {
			fprintf(stderr,
				"zte-fwslot: erase failed at %#llx in the U-Boot area\n",
				(unsigned long long)o);
			die("erase failed");
		}
		fprintf(stderr, "  erase failed at %#llx, marking the block bad\n",
			(unsigned long long)o);
		mtd_mark_bad(m, o);
	}
	good = count_good_blocks_range(m, 0, hofs);
	if (good < needed) {
		fprintf(stderr,
			"zte-fwslot: only %u good eraseblocks remain after erase (need %u)\n",
			good, needed);
		errno = ENOSPC;
		die("ran out of good blocks after erase");
	}

	/* 3. Write the meaningful payload over the good blocks. */
	for (l = 0; l < end; l += bs) {
		uint32_t avail = l < p->body_len ?
			(uint32_t)((p->body_len - l) < bs ? p->body_len - l : bs) : 0;

		memset(blk, 0xff, bs);
		if (avail)
			memcpy(blk, p->body + l, avail);
		if (block_is_erased(blk, bs)) {
			/* Already 0xff after the erase; only consume the slot. */
			phys = next_good_block(m, phys, hofs) + bs;
			continue;
		}
		for (;;) {
			phys = next_good_block(m, phys, hofs);
			if (lseek(m->fd, phys, SEEK_SET) >= 0 &&
			    write(m->fd, blk, bs) == (ssize_t)bs) {
				phys += bs;
				break;
			}
			if (l < board->uboot_size) {
				fprintf(stderr,
					"zte-fwslot: write failed at %#llx in the U-Boot area\n",
					(unsigned long long)phys);
				die("write failed");
			}
			fprintf(stderr, "  write failed at %#llx, marking the block bad\n",
				(unsigned long long)phys);
			mtd_mark_bad(m, phys);
			if (!mtd_bad(m, phys))
				die("cannot mark the failed block bad");
		}
	}
	fsync(m->fd);

	/* 4. The version header goes to its fixed offset, last. */
	memset(blk, 0xff, bs);
	memcpy(blk, hdr, VER_HDR_SIZE);
	if (lseek(m->fd, hofs, SEEK_SET) < 0 ||
	    write(m->fd, blk, bs) != (ssize_t)bs)
		die("write the version header");
	fsync(m->fd);

	/* 5. Read back: header first, then the CRCs cspboot/U-Boot check. */
	if (slot_scan(m, &read_serial) < 0 || read_serial != serial ||
	    !mtd_try_read(m, hofs, read_hdr, sizeof(read_hdr)) ||
	    memcmp(read_hdr + H_INNER_MAGIC, inner_magic, 16) ||
	    crc32(read_hdr, H_CRC) != rd32(read_hdr, H_CRC) ||
	    crc32(read_hdr, H_CRC2) != rd32(read_hdr, H_CRC2) ||
	    rd32(read_hdr, H_SLOT_START) != slot_ofs ||
	    rd32(read_hdr, H_SERIAL) != serial) {
		fprintf(stderr, "zte-fwslot: header verify failed after flash\n");
		invalidate_header(m, hofs);
		errno = EIO;
		die("slot invalidated after a failed write");
	}
	why = slot_verify(m, read_hdr);
	if (why) {
		fprintf(stderr, "zte-fwslot: verify after flash failed: %s\n", why);
		invalidate_header(m, hofs);
		free(blk);
		exit(1);
	}
	free(blk);
}

/*
 * Erase every good block of a scan-header slot, as the vendor flasher does. A
 * header left behind by an older firmware would otherwise still look valid to
 * the bootloader and take precedence over the new one. Any block that refuses
 * to erase is marked bad so subsequent writes and bootloader reads skip it.
 */
static void erase_slot(struct mtd *m)
{
	uint32_t bs = m->info.erasesize;

	for (uint64_t ofs = 0; ofs < m->info.size; ofs += bs) {
		if (mtd_bad(m, ofs))
			continue;
		if (mtd_erase(m, ofs) < 0) {
			fprintf(stderr, "  erase failed at %#llx, marking the block bad\n",
				(unsigned long long)ofs);
			mtd_mark_bad(m, ofs);
		}
	}
}

/* SR1010 scan-header slot write (unchanged behaviour). */
static void write_slot_scanning(struct mtd *m, const struct package *p,
				uint32_t slot_ofs, uint32_t serial)
{
	uint8_t hdr[VER_HDR_SIZE];
	uint8_t blk[MAX_ERASE_SIZE];
	uint32_t bs = m->info.erasesize, read_serial = 0;
	uint32_t needed_blocks, good_blocks;
	uint64_t ofs = 0, left = p->body_len;
	const uint8_t *src = p->body;
	const char *why;

	needed_blocks = (uint32_t)(((uint64_t)p->body_len + bs - 1) / bs) + 1;
	good_blocks = count_good_blocks(m);
	if (good_blocks < needed_blocks) {
		fprintf(stderr,
			"zte-fwslot: need %u good eraseblocks, only %u available; flash untouched\n",
			needed_blocks, good_blocks);
		errno = ENOSPC;
		die("insufficient good blocks in slot");
	}

	memcpy(hdr, p->hdr, VER_HDR_SIZE);
	wr32(hdr, H_SLOT_START, slot_ofs);
	wr32(hdr, H_SERIAL, serial);
	wr32(hdr, H_NEW, 1);
	/* H_CRC covers [0:0xa4] and is unaffected; H_CRC2 covers the serial. */
	wr32(hdr, H_CRC2, crc32(hdr, H_CRC2));

	erase_slot(m);

	good_blocks = count_good_blocks(m);
	if (good_blocks < needed_blocks) {
		fprintf(stderr,
			"zte-fwslot: only %u good eraseblocks remain after erase (need %u)\n",
			good_blocks, needed_blocks);
		errno = ENOSPC;
		die("ran out of good blocks after erase");
	}

	while (left) {
		const uint8_t *chunk = src;

		if (left < bs) {
			memset(blk, 0xff, bs);
			memcpy(blk, src, (size_t)left);
			chunk = blk;
		}
		ofs = write_block(m, ofs, chunk);
		if (left < bs)
			left = 0;
		else
			left -= bs;
		src += bs;
	}

	/* Version header goes in the next good block after the body. */
	memset(blk, 0xff, bs);
	memcpy(blk, hdr, VER_HDR_SIZE);
	write_block(m, ofs, blk);

	/* Verify both the header scan and payload CRCs read back intact. */
	if (slot_scan(m, &read_serial) < 0 || read_serial != serial)
		errno = EIO, die("header verify failed after flash");
	why = slot_verify(m, hdr);
	if (why) {
		fprintf(stderr, "zte-fwslot: verify after flash failed: %s\n", why);
		exit(1);
	}
}

static int cmd_check(const char *path)
{
	struct package p;

	package_load(&p, path);
	if (rd32(p.hdr, H_FS_SIZE) == 0) {
		free(p.data);
		errno = EINVAL;
		die("kernel-only package cannot be flashed as a standalone dual-slot firmware");
	}
	fprintf(stderr, "ok: valid %s vendor package\n", board->product);
	fprintf(stderr, "    version \"%.32s\" body %#x kernel %#x @ %#x\n",
		(const char *)p.hdr + H_VERSION, p.body_len,
		rd32(p.hdr, H_KERNEL_SIZE), rd32(p.hdr, H_KERNEL_FILEOFS));
	free(p.data);
	return 0;
}

static int cmd_check_kernel(const char *path)
{
	struct package p;

	package_load(&p, path);
	if (rd32(p.hdr, H_FS_SIZE) != 0) {
		free(p.data);
		errno = EINVAL;
		die("expected kernel-only slot package (H_FS_SIZE=0)");
	}
	free(p.data);
	fprintf(stderr, "ok: valid %s kernel-slot package\n", board->product);
	return 0;
}

/*
 * Refuse to overwrite a slot when the other slot would not boot afterwards.
 * The SR7420 writes the running slot in place, so the other slot is the only
 * way back if the write is interrupted or fails verification.  The vendor
 * jffs2 rootfs changes at runtime, hence the bootable (no rootfs CRC) check.
 */
static void require_bootable_fallback(int target)
{
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	uint32_t serial;
	long hpos;
	int idx;
	const char *why;

	if (!board->header_offset || opt_force)
		return;
	idx = mtd_find_by_offset(board->slot[target ^ 1]);
	if (idx < 0)
		fail("the other slot has no MTD partition; refusing to flash without a fallback (use -f to override)");
	mtd_open(&m, idx, false);
	hpos = slot_scan(&m, &serial);
	if (hpos < 0 || !mtd_try_read(&m, hpos, hdr, sizeof(hdr))) {
		close(m.fd);
		fail("the other slot has no valid version header; refusing to flash without a fallback (use -f to override)");
	}
	why = slot_verify_bootable(&m, hdr);
	close(m.fd);
	if (why) {
		fprintf(stderr, "zte-fwslot: slot %d (%s) is not bootable: %s\n",
			target ^ 1, board->product, why);
		fail("refusing to flash without a fallback slot (use -f to override)");
	}
	fprintf(stderr, "other slot %d verifies; write is recoverable\n", target ^ 1);
}

/*
 * @mode: "current" (the running slot), "other" (the other slot) or "auto"
 * (the legacy `flash` command: current slot on fixed-header boards so a
 * sysupgrade can never accidentally overwrite the vendor slot, the other slot
 * on the SR1010 to keep the established behaviour).
 */
static int cmd_flash_to(const char *path, const char *mode)
{
	struct package p;
	struct mtd m;
	int target_slot, idx, running, lock_fd;
	uint32_t bs, serial;

	package_load(&p, path);
	if (rd32(p.hdr, H_FS_SIZE) == 0) {
		free(p.data);
		errno = EINVAL;
		die("kernel-only package requires flash-single");
	}
	lock_fd = fwslot_lock_acquire();

	if (opt_slot >= 0) {
		if (opt_slot > 1)
			fail("--slot must be 0 or 1");
		target_slot = (int)opt_slot;
	} else if (!strcmp(mode, "other") ||
		   (!strcmp(mode, "auto") && !board->header_offset)) {
		running = slot_index(running_slot_offset());
		if (running < 0)
			fail("cannot tell which slot is running; use --slot 0|1");
		target_slot = running ^ 1;
	} else {
		/* current slot, or the safe default for the fixed-header boards */
		running = slot_index(running_slot_offset());
		if (running < 0)
			fail("cannot tell which slot is running; use --slot 0|1");
		target_slot = running;
	}

	idx = mtd_find_by_offset(board->slot[target_slot]);
	if (idx < 0)
		fail("target slot partition not found");
	mtd_open(&m, idx, true);
	bs = m.info.erasesize;
	if (m.info.size <= bs || p.body_len > m.info.size - bs)
		fail("package larger than slot");

	require_bootable_fallback(target_slot);

	serial = max_serial();
	if (serial == 0xffffffffu)
		fail("the slot serial counter is exhausted");
	serial++;
	fprintf(stderr, "flashing slot %d (mtd%d, start %#x), serial %u, body %#x%s\n",
		target_slot, idx, board->slot[target_slot], serial, p.body_len,
		board->header_offset ? ", fixed header" : "");

	if (board->header_offset)
		write_slot_fixed(&m, &p, board->slot[target_slot], serial);
	else
		write_slot_scanning(&m, &p, board->slot[target_slot], serial);

	close(m.fd);
	close(lock_fd);
	free(p.data);
	fprintf(stderr, "ok: slot %d now holds serial %u; reboot to run it%s\n",
		target_slot, serial,
		board->header_offset && !opt_no_trial ?
		" (trial boot: an image that does not come up falls back automatically)" : "");
	return 0;
}

static int cmd_flash(const char *path)
{
	return cmd_flash_to(path, "auto");
}

static int cmd_flash_current(const char *path)
{
	return cmd_flash_to(path, "current");
}

static int cmd_flash_other(const char *path)
{
	return cmd_flash_to(path, "other");
}

/*
 * Flash a kernel-only (`sr1010-max`, `H_FS_SIZE=0`) SR1010 slot package
 * directly into a named MTD device (typically `/dev/mtd4` `kernel` @ `0x600000`).
 */
static int cmd_flash_single(const char *dev, const char *path)
{
	struct package p;
	struct mtd m;
	char devpath[64];
	int idx, lock_fd;
	long sys_ofs = -1;
	uint32_t slot_ofs, cur_serial = 0, serial;

	package_load(&p, path);
	if (board->header_offset) {
		free(p.data);
		fail("flash-single is only available on the SR1010 single-slot layout");
	}
	if (rd32(p.hdr, H_FS_SIZE) != 0) {
		free(p.data);
		errno = EINVAL;
		die("flash-single only accepts kernel-only SR1010 Max packages (H_FS_SIZE=0)");
	}
	lock_fd = fwslot_lock_acquire();

	slot_ofs = board->slot[0];
	idx = mtd_parse_index(dev);
	if (idx >= 0 && strchr(dev, '/') == NULL)
		snprintf(devpath, sizeof(devpath), "/dev/mtd%d", idx);
	else
		snprintf(devpath, sizeof(devpath), "%s", dev);

	if (idx >= 0) {
		sys_ofs = mtd_sysfs_u(idx, "offset");
		if (sys_ofs >= 0)
			slot_ofs = (uint32_t)sys_ofs;
	}

	mtd_open_path(&m, devpath, true);
	if (m.info.size <= m.info.erasesize ||
	    p.body_len > m.info.size - m.info.erasesize)
		errno = ENOSPC, die("package larger than target MTD partition");

	serial = max_serial();
	if (slot_scan(&m, &cur_serial) >= 0 && cur_serial > serial)
		serial = cur_serial;
	if (serial == 0xffffffffu)
		fail("the slot serial counter is exhausted");
	serial++;

	fprintf(stderr, "flashing single slot %s (start %#x), serial %u, body %#x, fs %#x\n",
		devpath, slot_ofs, serial, p.body_len, rd32(p.hdr, H_FS_SIZE));

	write_slot_scanning(&m, &p, slot_ofs, serial);

	close(m.fd);
	close(lock_fd);
	free(p.data);
	fprintf(stderr, "ok: %s now holds serial %u\n", devpath, serial);
	return 0;
}

/* Print the running slot as "slot offset", exit non-zero if unknown. */
static int cmd_slot(void)
{
	long so;
	int slot;

	board = board_resolve(NULL);
	so = running_slot_offset();
	slot = slot_index(so);
	if (slot < 0)
		fail("cannot tell which slot is running");
	printf("%d %#lx\n", slot, so);
	return 0;
}

/*
 * Point the bootloader at slot @target (0 = A, 1 = B, -1 = the other slot)
 * without erasing anything but the target's version header block.
 *
 *   - cspboot and U-Boot start the valid slot carrying the highest header
 *     serial; a tie starts slot 0 (A), so the target only needs max+1;
 *   - the target is verified bootable first (header/CRCs, U-Boot, kernel; the
 *     runtime-modified vendor rootfs is excluded, see slot_verify_bootable);
 *   - the write is safe: when it is interrupted or fails verification the
 *     target header is invalid and the bootloader keeps starting the other
 *     (running) slot;
 *   - on the SR7420 the target is marked as a trial boot unless -T is given,
 *     so an image that does not come up falls back on the next reset.
 */
static int cmd_switch_to(int target, int expect_slot, bool has_expect_serial,
			 uint32_t expect_serial)
{
	int running, idx, lock_fd;
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	long hpos;
	uint32_t serial, max, cur_serial;
	const char *why;

	board = board_resolve(NULL);
	lock_fd = fwslot_lock_acquire();
	running = slot_index(running_slot_offset());
	if (running < 0)
		fail("cannot tell which slot is running");
	if (target < 0)
		target = running ^ 1;
	if (target > 1)
		fail("slot must be 0 or 1");
	if (target == running)
		fail("that is the running slot; nothing to switch");
	if (expect_slot >= 0 && expect_slot != target) {
		fprintf(stderr,
			"zte-fwslot: slot state changed (expected target slot %d, current inactive slot is %d); reload and retry\n",
			expect_slot, target);
		close(lock_fd);
		return 1;
	}

	if (slot_header_open(target, true, &m, hdr, &hpos) < 0) {
		fprintf(stderr, "zte-fwslot: slot %d holds no firmware\n", target);
		close(lock_fd);
		return 1;
	}
	cur_serial = rd32(hdr, H_SERIAL);
	if (has_expect_serial && cur_serial != expect_serial) {
		fprintf(stderr,
			"zte-fwslot: slot %d changed (expected serial %u, found %u); reload and retry\n",
			target, expect_serial, cur_serial);
		close(m.fd);
		close(lock_fd);
		return 1;
	}

	/*
	 * The bootloader does not fall back: never point it at a broken slot.
	 * The runtime-modified vendor rootfs is not part of this check.
	 */
	why = board->header_offset ? slot_verify_bootable(&m, hdr) :
				      slot_verify(&m, hdr);
	if (why) {
		fprintf(stderr, "zte-fwslot: slot %d is damaged (%s), not switching\n",
			target, why);
		close(m.fd);
		close(lock_fd);
		return 1;
	}

	max = max_serial();
	if (max == 0xffffffffu) {
		close(m.fd);
		close(lock_fd);
		fail("the slot serial counter is exhausted");
	}
	serial = max + 1;
	idx = mtd_find_by_offset(board->slot[target]);
	fprintf(stderr, "switching the next boot to slot %d (mtd%d, start %#x), serial %u%s\n",
		target, idx, board->slot[target], serial,
		board->header_offset && !opt_no_trial ? ", trial boot" : "");

	wr32(hdr, H_SLOT_START, board->slot[target]);
	wr32(hdr, H_SERIAL, serial);
	if (board->header_offset)
		wr32(hdr, H_TRIAL, opt_no_trial ? 0 : TRIAL_MAGIC);
	wr32(hdr, H_CRC2, crc32(hdr, H_CRC2));
	slot_header_write(&m, hpos, hdr);

	close(m.fd);
	close(lock_fd);
	fprintf(stderr, "ok: next boot selects slot %d (serial %u)\n",
		target, serial);
	return 0;
}

/* Keep the historical `switch` = "the other slot" behaviour. */
static int cmd_switch(int expect_slot, bool has_expect_serial,
		      uint32_t expect_serial)
{
	return cmd_switch_to(-1, expect_slot, has_expect_serial, expect_serial);
}

static int cmd_switch_a(void)
{
	return cmd_switch_to(0, -1, false, 0);
}

static int cmd_switch_b(void)
{
	return cmd_switch_to(1, -1, false, 0);
}

/*
 * Early-boot half of the trial fallback (called from /lib/preinit before
 * 80_mount_root).  A slot carrying the trial marker is demoted to the other
 * slot's serial, so cspboot/U-Boot pick the other slot after any reset from
 * now on.  The marker stays set: boot-ok promotes the slot again once the
 * system came up, otherwise the next reset already falls back.
 */
static int cmd_boot_guard(void)
{
	int running;
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	long hpos;
	uint32_t serial, other_serial, demoted;
	const char *why;

	board = board_resolve(NULL);
	if (!board->header_offset) {
		fprintf(stderr, "zte-fwslot: boot-guard: not a fixed-header board, nothing to do\n");
		return 0;
	}
	running = opt_slot >= 0 ? (int)opt_slot : slot_index(running_slot_offset());
	if (running < 0) {
		fprintf(stderr, "zte-fwslot: boot-guard: running slot unknown; the fallback is not armed\n");
		return 0;
	}
	if (opt_slot >= 0)
		fprintf(stderr, "zte-fwslot: boot-guard: running slot forced to %d by --slot\n", running);
	if (slot_header_open(running, true, &m, hdr, &hpos) < 0) {
		fprintf(stderr, "zte-fwslot: boot-guard: no readable version header in slot %d; nothing to do\n",
			running);
		return 0;
	}
	if (!hdr_trial(hdr)) {
		close(m.fd);
		return 0;
	}
	other_serial = slot_other_serial(running);
	serial = rd32(hdr, H_SERIAL);
	demoted = running == 1 ? other_serial :
		  (other_serial > 0 ? other_serial - 1 : serial);
	if (demoted == serial) {
		fprintf(stderr,
			"zte-fwslot: boot-guard: cannot demote slot %d below slot %d (serial %u); fallback not armed\n",
			running, running ^ 1, serial);
		close(m.fd);
		return 0;
	}
	why = slot_other_bootable(running);
	if (why) {
		fprintf(stderr,
			"zte-fwslot: boot-guard: slot %d is not bootable (%s); keeping slot %d selected\n",
			running ^ 1, why, running);
		close(m.fd);
		return 0;
	}

	fprintf(stderr,
		"trial boot of slot %d: serial %u -> %u; a reset before 'zte-fwslot boot-ok' starts slot %d\n",
		running, serial, demoted, running ^ 1);
	fprintf(stderr,
		"zte-fwslot: trial boot armed - do not reset the board; waiting for boot confirmation\n");
	wr32(hdr, H_SERIAL, demoted);
	wr32(hdr, H_CRC2, crc32(hdr, H_CRC2));
	slot_header_write(&m, hpos, hdr);
	close(m.fd);
	return 0;
}

/*
 * Late-boot half of the trial fallback: the system reached userspace, so make
 * the running slot sticky again (max+1) and clear the marker.  No-op unless the
 * running header carries the marker, so healthy boots write no flash at all.
 */
static int cmd_boot_ok(void)
{
	int running;
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	long hpos;
	uint32_t serial, other_serial, max;
	const char *why;

	board = board_resolve(NULL);
	if (!board->header_offset)
		return 0;
	running = opt_slot >= 0 ? (int)opt_slot : slot_index(running_slot_offset());
	if (running < 0) {
		fprintf(stderr, "zte-fwslot: boot-ok: running slot unknown; fallback not confirmed\n");
		return 0;
	}
	if (opt_slot >= 0)
		fprintf(stderr, "zte-fwslot: boot-ok: running slot forced to %d by --slot\n", running);
	if (slot_header_open(running, true, &m, hdr, &hpos) < 0) {
		fprintf(stderr, "zte-fwslot: boot-ok: no readable version header in slot %d\n",
			running);
		return 0;
	}
	if (!hdr_trial(hdr)) {
		close(m.fd);
		return 0;
	}
	why = slot_other_bootable(running);
	if (why) {
		fprintf(stderr,
			"zte-fwslot: boot-ok: slot %d is not bootable (%s); not touching the running header, fallback stays armed\n",
			running ^ 1, why);
		close(m.fd);
		return 1;
	}
	serial = rd32(hdr, H_SERIAL);
	other_serial = slot_other_serial(running);
	max = serial > other_serial ? serial : other_serial;
	if (max == 0xffffffffu) {
		fprintf(stderr, "zte-fwslot: boot-ok: serial counter exhausted; fallback stays armed\n");
		close(m.fd);
		return 1;
	}
	fprintf(stderr,
		"boot confirmed: slot %d serial %u -> %u, trial marker cleared (fallback disarmed)\n",
		running, serial, max + 1);
	wr32(hdr, H_SLOT_START, board->slot[running]);
	wr32(hdr, H_SERIAL, max + 1);
	wr32(hdr, H_TRIAL, 0);
	wr32(hdr, H_CRC2, crc32(hdr, H_CRC2));
	slot_header_write(&m, hpos, hdr);
	close(m.fd);
	return 0;
}

/*
 * Manually arm or clear the trial marker on the running slot (device test
 * helper: the next reset then exercises the automatic fallback once).
 */
static int cmd_trial(const char *arg)
{
	bool on = !arg || strcmp(arg, "off") != 0;
	int running, lock_fd;
	struct mtd m;
	uint8_t hdr[VER_HDR_SIZE];
	long hpos;
	const char *why;

	if (arg && strcmp(arg, "on") && strcmp(arg, "off"))
		fail("usage: zte-fwslot trial [on|off]");
	board = board_resolve(NULL);
	if (!board->header_offset)
		fail("the trial-boot fallback is only implemented for the SR7420");
	lock_fd = fwslot_lock_acquire();
	running = opt_slot >= 0 ? (int)opt_slot : slot_index(running_slot_offset());
	if (running < 0)
		fail("cannot tell which slot is running");
	if (slot_header_open(running, true, &m, hdr, &hpos) < 0)
		fail("the running slot has no valid version header");
	if (on && hdr_trial(hdr)) {
		fprintf(stderr, "ok: slot %d is already marked as a trial boot\n", running);
		close(m.fd);
		close(lock_fd);
		return 0;
	}
	if (!on && !hdr_trial(hdr)) {
		fprintf(stderr, "ok: slot %d is not marked as a trial boot\n", running);
		close(m.fd);
		close(lock_fd);
		return 0;
	}
	/*
	 * Any rewrite of the running header has a window where the slot is
	 * invalid; only do it when the other slot would still boot (or -f).
	 */
	why = slot_other_bootable(running);
	if (why && !opt_force) {
		fprintf(stderr,
			"zte-fwslot: slot %d is not bootable (%s); refusing to rewrite the running header (use -f to override)\n",
			running ^ 1, why);
		close(m.fd);
		close(lock_fd);
		return 1;
	}
	wr32(hdr, H_TRIAL, on ? TRIAL_MAGIC : 0);
	wr32(hdr, H_CRC2, crc32(hdr, H_CRC2));
	slot_header_write(&m, hpos, hdr);
	close(m.fd);
	close(lock_fd);
	fprintf(stderr, "ok: slot %d trial marker %s\n", running, on ? "armed" : "cleared");
	return 0;
}

struct slot_info {
	int mtd;		/* -1: no such partition */
	bool valid;		/* a version header was found */
	long hpos;
	uint8_t hdr[VER_HDR_SIZE];
};

static void slot_info_read(int s, struct slot_info *si)
{
	struct mtd m;
	uint32_t serial;

	memset(si, 0, sizeof(*si));
	si->mtd = mtd_find_by_offset(board->slot[s]);
	if (si->mtd < 0)
		return;
	mtd_open(&m, si->mtd, false);
	si->hpos = slot_scan(&m, &serial);
	if (si->hpos >= 0 && mtd_try_read(&m, si->hpos, si->hdr, sizeof(si->hdr)))
		si->valid = true;
	close(m.fd);
}

/* The slot the bootloader starts next: valid, with the highest serial. */
static int next_slot(const struct slot_info *si)
{
	int best = -1;

	for (int s = 0; s < 2; s++)
		if (si[s].valid && (best < 0 ||
		    rd32(si[s].hdr, H_SERIAL) > rd32(si[best].hdr, H_SERIAL)))
			best = s;
	return best;
}

/* Print a header string field as a JSON string. */
static void json_str(const uint8_t *s, size_t max)
{
	putchar('"');
	for (size_t i = 0; i < max && s[i]; i++) {
		if (s[i] == '"' || s[i] == '\\')
			printf("\\%c", s[i]);
		else if (s[i] < 0x20 || s[i] >= 0x7f)
			printf("\\u%04x", s[i]);
		else
			putchar(s[i]);
	}
	putchar('"');
}

static int cmd_info(bool json)
{
	int running, next;
	struct slot_info si[2];

	board = board_resolve(NULL);
	running = slot_index(running_slot_offset());

	for (int s = 0; s < 2; s++)
		slot_info_read(s, &si[s]);
	next = next_slot(si);

	if (json) {
		printf("{\"running\":%d,\"next\":%d,\"slots\":[", running, next);
		for (int s = 0; s < 2; s++) {
			printf("%s{\"slot\":%d,\"mtd\":%d,\"valid\":%s",
			       s ? "," : "", s, si[s].mtd, si[s].valid ? "true" : "false");
			if (si[s].valid) {
				printf(",\"serial\":%u,\"version\":", rd32(si[s].hdr, H_SERIAL));
				json_str(si[s].hdr + H_VERSION, 32);
				printf(",\"build\":");
				json_str(si[s].hdr + H_BUILD, 16);
				printf(",\"product\":");
				json_str(si[s].hdr + H_PRODUCT, 52);
				printf(",\"trial\":%s", hdr_trial(si[s].hdr) ? "true" : "false");
			}
			printf("}");
		}
		printf("]}\n");
		return 0;
	}

	printf("board: %s (product \"%s\")\n", board->id, board->product);
	printf("running slot: %d\n", running);
	for (int s = 0; s < 2; s++) {
		printf("slot %d: start %#x mtd%d", s, board->slot[s], si[s].mtd);
		if (si[s].mtd < 0)
			printf(" (missing)\n");
		else if (!si[s].valid)
			printf(" (no valid firmware)\n");
		else
			printf(" header@%#lx serial=%u version=\"%.32s\"%s%s%s\n",
			       si[s].hpos, rd32(si[s].hdr, H_SERIAL),
			       (const char *)si[s].hdr + H_VERSION,
			       hdr_trial(si[s].hdr) ? " [trial: fallback armed]" : "",
			       s == running ? " [running]" : "",
			       s == next ? " [next boot]" : "");
	}
	return 0;
}

#ifdef ZTE_CORE_MULTICALL
int zte_fwslot_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
	int i = 1;

	crc_init();

	/* Global options, before the command: -b <board> -s <slot> -f. */
	while (i < argc && argv[i][0] == '-') {
		if ((!strcmp(argv[i], "-b") || !strcmp(argv[i], "--board")) &&
		    i + 1 < argc) {
			opt_board_id = argv[i + 1];
			i += 2;
		} else if ((!strcmp(argv[i], "-s") || !strcmp(argv[i], "--slot")) &&
			   i + 1 < argc) {
			char *end = NULL;

			opt_slot = strtol(argv[i + 1], &end, 10);
			if (!end || *end || opt_slot < 0 || opt_slot > 1)
				fail("--slot must be 0 or 1");
			i += 2;
		} else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) {
			opt_force = true;
			i++;
		} else if (!strcmp(argv[i], "-T") || !strcmp(argv[i], "--no-trial")) {
			opt_no_trial = true;
			i++;
		} else {
			break;
		}
	}
	argc -= i;
	argv += i;

	/* Now argv[0] is the command and argv[1..] its arguments. */
	if (argc == 2 && !strcmp(argv[0], "flash"))
		return cmd_flash(argv[1]);
	if (argc == 2 && !strcmp(argv[0], "flash-current"))
		return cmd_flash_current(argv[1]);
	if (argc == 2 && !strcmp(argv[0], "flash-other"))
		return cmd_flash_other(argv[1]);
	if (argc == 3 && !strcmp(argv[0], "flash-single"))
		return cmd_flash_single(argv[1], argv[2]);
	if (argc == 2 && !strcmp(argv[0], "check"))
		return cmd_check(argv[1]);
	if (argc == 2 && !strcmp(argv[0], "check-kernel"))
		return cmd_check_kernel(argv[1]);
	if (argc >= 1 && !strcmp(argv[0], "switch")) {
		int expect_slot = -1;
		bool has_expect_serial = false;
		uint32_t expect_serial = 0;

		for (int j = 1; j < argc; j++) {
			uint32_t v = 0;

			if (!strcmp(argv[j], "--slot") && j + 1 < argc) {
				if (!parse_u32_strict(argv[++j], &v) || v > 1) {
					fprintf(stderr, "zte-fwslot: invalid --slot value\n");
					return 1;
				}
				expect_slot = (int)v;
			} else if (!strcmp(argv[j], "--serial") && j + 1 < argc) {
				if (!parse_u32_strict(argv[++j], &v)) {
					fprintf(stderr, "zte-fwslot: invalid --serial value\n");
					return 1;
				}
				has_expect_serial = true;
				expect_serial = v;
			} else {
				fprintf(stderr, "zte-fwslot: unknown switch argument: %s\n", argv[j]);
				return 1;
			}
		}
		return cmd_switch(expect_slot, has_expect_serial, expect_serial);
	}
	if (argc == 1 && !strcmp(argv[0], "switch-a"))
		return cmd_switch_a();
	if (argc == 1 && !strcmp(argv[0], "switch-b"))
		return cmd_switch_b();
	if (argc == 1 && !strcmp(argv[0], "boot-guard"))
		return cmd_boot_guard();
	if (argc == 1 && !strcmp(argv[0], "boot-ok"))
		return cmd_boot_ok();
	if ((argc == 1 || argc == 2) && !strcmp(argv[0], "trial"))
		return cmd_trial(argc == 2 ? argv[1] : NULL);
	if (argc == 1 && !strcmp(argv[0], "slot"))
		return cmd_slot();
	if (argc == 1 && !strcmp(argv[0], "info"))
		return cmd_info(false);
	if (argc == 2 && !strcmp(argv[0], "info") && !strcmp(argv[1], "-j"))
		return cmd_info(true);

	fprintf(stderr,
		"usage: zte-fwslot [-b sr1010|sr7420] [-s 0|1] [-f] [-T] <command> [args]\n"
		"       check <package.bin>               verify a vendor-format package\n"
		"       check-kernel <kernel-slot.bin>    verify a kernel-only slot package\n"
		"       flash <package.bin>               write to the current slot (SR7420)\n"
		"                                         or the inactive slot (SR1010)\n"
		"       flash-current <package.bin>       write to the running slot\n"
		"       flash-other <package.bin>         write to the other slot\n"
		"       flash-single <mtd> <package.bin>  write a kernel-only slot package\n"
		"       switch [--slot N] [--serial S]    check the other slot and select it\n"
		"       switch-a / switch-b               select slot A / B explicitly\n"
		"       boot-guard                        preinit: arm fallback for a trial boot\n"
		"       boot-ok                           late boot: confirm the slot, clear trial\n"
		"       trial [on|off]                    arm/clear the trial marker by hand\n"
		"       slot                              print the running slot\n"
		"       info [-j]                         show both slots, -j as JSON\n"
		"       -s/--slot overrides the target slot (or the running slot for\n"
		"       boot-guard/boot-ok/trial), -f/--force skips the fallback-slot\n"
		"       check, -T/--no-trial writes without a trial marker\n");
	return 1;
}
