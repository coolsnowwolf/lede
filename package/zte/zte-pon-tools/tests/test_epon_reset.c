/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test of the CTC ResetONU handling, from the OAM frame to the
 * REREGISTER ioctl. The kernel is replaced by __wrap_ioctl().
 * Built by run_tests.sh.
 */
#include <assert.h>
#include <stdarg.h>

int zte_pond_main(int argc, char **argv);
#define main zte_pond_main
#include "../src/main.c"
#undef main

#define FULL	0x80U	/* "no parameter" width of a CTC action */

static struct zte_pon_info k_info;
static struct zte_pon_epon_info k_epon;
static unsigned int k_rereg;
static bool k_info_fails;

int __wrap_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	void *arg;

	(void)fd;
	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (req == ZTE_PON_IOC_GET_INFO) {
		if (k_info_fails) {
			errno = EIO;
			return -1;
		}
		memcpy(arg, &k_info, sizeof(k_info));
		return 0;
	}
	if (req == ZTE_PON_IOC_GET_EPON_INFO) {
		memcpy(arg, &k_epon, sizeof(k_epon));
		return 0;
	}
	if (req == ZTE_PON_IOC_SET_CONFIG) {
		const struct zte_pon_config *c = arg;

		assert(c->flags == ZTE_PON_CFG_F_REREGISTER);
		k_rereg++;
		k_info.onu_state = 1;
		k_info.state_seq++;
		return 0;
	}
	errno = EINVAL;
	return -1;
}

static int k_out;	/* what zte-pond writes to /dev/zte-pon */

static void olt_frame(struct zte_pond_ctx *ctx, uint16_t flags, uint8_t code,
		      const uint8_t *body, size_t len)
{
	uint8_t f[64] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02,
			  0x02, 0x00, 0x00, 0x00, 0x00, 0x01,
			  0x88, 0x09, 0x03 };

	assert(18U + len <= sizeof(f));
	f[15] = (uint8_t)(flags >> 8);
	f[16] = (uint8_t)flags;
	f[17] = code;
	memcpy(&f[18], body, len);
	zte_oam_process_frame(ctx, f, sizeof(f));
}

/* Send one CTC Set for @branch/@leaf, return the status in the response */
static uint8_t ctc_set(struct zte_pond_ctx *ctx, uint8_t branch, uint16_t leaf,
		       uint8_t width)
{
	uint8_t p[32] = { 0x11, 0x11, 0x11, 0x03, branch,
			  (uint8_t)(leaf >> 8), (uint8_t)leaf, width };
	uint8_t r[256];
	ssize_t n;

	olt_frame(ctx, 0x0050U, 0xfeU, p, sizeof(p));
	n = read(k_out, r, sizeof(r));
	assert(n >= 64);
	assert(r[17] == 0xfeU && r[21] == 0x04U);
	assert(r[22] == branch && r[23] == p[5] && r[24] == p[6]);
	return r[25];
}

static void link_up(struct zte_pond_ctx *ctx, uint8_t mode)
{
	memset(&k_info, 0, sizeof(k_info));
	k_info.pon_mode = mode;
	k_info.initialized = 1;
	k_info.ds_synced = 1;
	k_info.onu_state = 5;
	sync_kernel_state(ctx);
	assert(ctx->cfg.pon_mode == mode && ctx->last_onu_state == 5U);
	if (zte_mode_is_epon(mode)) {
		ctx->oam_remote_seen = true;
		ctx->oam_remote_stable = true;
		ctx->channel_available = true;
	}
}

int main(void)
{
	static const uint8_t modes[] = { ZTE_PON_MODE_EPON,
					 ZTE_PON_MODE_10GEPON_ASYM,
					 ZTE_PON_MODE_10GEPON_SYM };
	static const uint8_t local_info[16] = { 0x01, 0x10, 0x01 };
	struct zte_pond_ctx *ctx = calloc(1, sizeof(*ctx));
	uint64_t now = 1000000ULL, due;
	uint8_t junk[256];
	int fds[2];

	assert(ctx && pipe(fds) == 0);
	k_out = fds[0];
	ctx->pon_fd = fds[1];
	ctx->oam_fd = -1;
	ctx->auth_status = -1;

	/* Every EPON mode: answered with Set_OK, registered again once */
	for (unsigned int i = 0; i < 3; i++) {
		k_rereg = 0;
		link_up(ctx, modes[i]);
		assert(ctc_set(ctx, 0xc9U, 0x0001U, i ? FULL : 0U) == 0x80U);
		due = ctx->olt_reboot_due_ms;
		assert(due > zte_mono_ms() && k_rereg == 0U);
		/* A repeated request does not push the time out */
		assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
		assert(ctx->olt_reboot_due_ms == due);
		run_olt_reboot(ctx, now);
		assert(k_rereg == 1U && ctx->olt_reboot_due_ms == 0U);
		/* The old session is gone in zte-pond as well */
		assert(ctx->last_onu_state == 1U && !ctx->channel_available &&
		       !ctx->oam_remote_seen);
		/* Nothing left to do */
		run_olt_reboot(ctx, now);
		assert(k_rereg == 1U);
	}

	/* That were three: the next one is answered only, OMCI included */
	k_rereg = 0;
	link_up(ctx, ZTE_PON_MODE_EPON);
	assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
	run_olt_reboot(ctx, now + 1000U);
	assert(k_rereg == 0U && ctx->channel_available);
	link_up(ctx, ZTE_PON_MODE_XGPON);
	zte_olt_reboot_request(ctx);
	run_olt_reboot(ctx, now + 2000U);
	assert(k_rereg == 0U && ctx->olt_reboot_due_ms == 0U);
	now += ZTE_OLT_REBOOT_WINDOW_MS;
	zte_olt_reboot_request(ctx);
	run_olt_reboot(ctx, now);
	assert(k_rereg == 1U && !ctx->channel_available);

	/* OAM discovery restarted by the OLT: the request still stands */
	k_rereg = 0;
	link_up(ctx, ZTE_PON_MODE_EPON);
	assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
	olt_frame(ctx, 0x0008U, 0x00U, local_info, sizeof(local_info));
	assert(read(k_out, junk, sizeof(junk)) >= 64);
	assert(!ctx->channel_available && ctx->olt_reboot_due_ms);
	run_olt_reboot(ctx, now);
	assert(k_rereg == 1U);

	/* Link lost or laser off in the meantime: must not be undone */
	k_rereg = 0;
	for (unsigned int i = 0; i < 3; i++) {
		link_up(ctx, ZTE_PON_MODE_EPON);
		assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
		if (i == 0U)
			k_info.rx_los = 1;
		else if (i == 1U)
			k_info.initialized = 0;
		else
			k_info.onu_state = 1;
		run_olt_reboot(ctx, now);
		assert(k_rereg == 0U && ctx->olt_reboot_due_ms == 0U);
		k_info.onu_state = 1;
		sync_kernel_state(ctx);
	}

	/* Registered again by the OLT in the meantime: the session is over */
	link_up(ctx, ZTE_PON_MODE_EPON);
	assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
	k_epon.mpcp_dereg_cnt++;
	run_olt_reboot(ctx, now);
	assert(k_rereg == 0U && ctx->olt_reboot_due_ms == 0U);

	/* Kernel state unknown: fail closed, and not tried again later */
	link_up(ctx, ZTE_PON_MODE_EPON);
	assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
	k_info_fails = true;
	run_olt_reboot(ctx, now);
	k_info_fails = false;
	assert(k_rereg == 0U && ctx->olt_reboot_due_ms == 0U);
	run_olt_reboot(ctx, now);
	assert(k_rereg == 0U);

	/* PON mode changed: the request does not reach the new mode */
	assert(ctc_set(ctx, 0xc9U, 0x0001U, FULL) == 0x80U);
	assert(ctx->olt_reboot_due_ms);
	k_info.pon_mode = ZTE_PON_MODE_XGPON;
	run_olt_reboot(ctx, now);
	assert(ctx->cfg.pon_mode == ZTE_PON_MODE_XGPON &&
	       ctx->channel_available);
	assert(k_rereg == 0U && ctx->olt_reboot_due_ms == 0U);

	/* Device closed: dropped */
	link_up(ctx, ZTE_PON_MODE_EPON);
	zte_olt_reboot_request(ctx);
	ctx->pon_fd = -1;
	run_olt_reboot(ctx, now);
	ctx->pon_fd = fds[1];
	assert(k_rereg == 0U && ctx->olt_reboot_due_ms == 0U);

	/* Other actions do not touch the link */
	assert(ctc_set(ctx, 0xc9U, 0x0002U, 0U) == 0x80U);
	assert(ctc_set(ctx, 0x09U, 0x000bU, FULL) == 0x80U);
	assert(ctx->olt_reboot_due_ms == 0U);

	free(ctx);
	puts("epon reset: ok");
	return 0;
}
