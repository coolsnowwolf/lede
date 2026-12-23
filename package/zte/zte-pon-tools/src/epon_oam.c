/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * IEEE 802.3ah / CTC 2.0-3.0 EPON & 10G-EPON OAM engine for zte-pond.
 *
 * Transport:
 *  - Primary RX/TX via /dev/zte-pon (ctx->pon_fd): kernel delivers NPU-trapped
 *    Slow Protocol 0x8809 frames (IDM RX word1 BIT(15)) to /dev/zte-pon read()
 *    and transmits replies via IDM Ring 0 dedicated OAM queue Q8 (works even
 *    before the pon netdev carrier or user data queues are enabled).
 *  - Secondary RX fallback via AF_PACKET ETH_P_SLOW on pon netdev.
 *
 * Protocol coverage (aligned with OEM oamkernel.ko + exoam_knl_v1):
 *  - Passive IEEE 802.3ah discovery (OAM Config 0x14) + CTC 3.0/2.1/2.0 Ext
 *    OAM version negotiation (0xfe TLV offer & confirm ACK) + 1:1 keepalive
 *    with constant steady-state Local Revision;
 *  - CTC Triple Churning (ExtOpcode 0x09): 9-byte key (10G-EPON Sym/Asym) or
 *    3-byte key (1G-EPON), programmed into HW MAC via ZTE_PON_IOC_SET_EPON_CHURNING
 *    before transmitting the New_Churning_Key reply;
 *  - CTC LOID Authentication (ExtOpcode 0x05): Request(0x01) -> Response(0x02)
 *    or NAK(0x02, type=0x02, desire=0x01), Success(0x03, Len=0 or 1) -> ready,
 *    Failure(0x04) -> 60s HW silence;
 *  - CTC Extended Variable Get (0x01->0x02) & Set (0x03->0x04): ONU-SN (38B
 *    CTC 2.x / 54B CTC 3.0 with 16B Extended_Model), FW, ChipsetID,
 *    Capabilities-1/2/3, DDM, IEEE FEC (07/0139..013a), Port VLAN (c7/0021)
 *    with proper branch+leaf+width framing and 0x36/0x37 context echo.
 */
#include "zte_pond.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifdef __linux__
#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#endif

static const uint8_t g_slow_proto_mac[6] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02 };

static inline uint16_t oam_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t oam_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void oam_put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffU);
}

static inline void oam_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xffU);
	p[1] = (uint8_t)((v >> 16) & 0xffU);
	p[2] = (uint8_t)((v >> 8) & 0xffU);
	p[3] = (uint8_t)(v & 0xffU);
}

static bool oam_profile_is_ieee_only(const struct zte_pond_ctx *ctx)
{
	if (!ctx || !ctx->cfg.oam_profile[0])
		return false;
	return strcasecmp(ctx->cfg.oam_profile, "ieee") == 0 ||
	       strcasecmp(ctx->cfg.oam_profile, "standard") == 0;
}

static void oam_fill_random(uint8_t *buf, size_t len)
{
	int fd = open("/dev/urandom", O_RDONLY);
	size_t got = 0;

	if (fd >= 0) {
		while (got < len) {
			ssize_t n = read(fd, buf + got, len - got);

			if (n <= 0)
				break;
			got += (size_t)n;
		}
		close(fd);
	}
	while (got < len) {
		uint64_t t = zte_mono_ms() ^ ((uint64_t)getpid() << 16) ^
			     ((uint64_t)got * 0x9e3779b9U);
		buf[got++] = (uint8_t)((t ^ (t >> 8) ^ (t >> 16)) & 0xffU);
	}
}

static void oam_ctc_reset(struct zte_pond_ctx *ctx)
{
	size_t i;

	memset(&ctx->oam_ctc, 0, sizeof(ctx->oam_ctc));
	ctx->oam_ctc.initialized = true;
	ctx->oam_ctc.holdover_state = 1U;
	ctx->oam_ctc.mcast_switch = 0x00U; /* IGMP Snooping */
	ctx->oam_ctc.fast_leave_admin_state = 1U;
	for (i = 0; i < ZTE_OAM_MAX_PORTS; i++) {
		ctx->oam_ctc.ports[i].port_loop_detect = 1U;
		ctx->oam_ctc.ports[i].phy_admin_state = 2U;
		ctx->oam_ctc.ports[i].autoneg_admin_state = 2U;
		ctx->oam_ctc.ports[i].mcast_tag_oper[0] = 0x00U; /* Keep */
		ctx->oam_ctc.ports[i].mcast_tag_oper_len = 1U;
		ctx->oam_ctc.ports[i].group_num_max = 64U;
	}
}

void zte_oam_reset_state(struct zte_pond_ctx *ctx)
{
	ctx->oam_remote_seen = false;
	ctx->oam_remote_stable = false;
	ctx->oam_discovery_complete = false;
	ctx->oam_ctc_supported = false;
	ctx->oam_ctc_version = 0;
	memset(ctx->oam_olt_mac, 0, sizeof(ctx->oam_olt_mac));
	memset(ctx->oam_peer_local, 0, sizeof(ctx->oam_peer_local));
	ctx->oam_peer_local_valid = false;
	ctx->oam_local_rev = 4U;
	ctx->oam_churning_valid = false;
	ctx->oam_churning_last_req_idx = 0xffU;
	ctx->oam_churning_key_idx = 0;
	memset(ctx->oam_churning_key, 0, sizeof(ctx->oam_churning_key));
	ctx->oam_disc_done_ms = 0;
	ctx->oam_remote_stable_ms = 0;
	ctx->oam_last_rx_ms = 0;
	ctx->next_oam_keepalive_ms = 0;
	ctx->vlan_rule_count = 0;
	ctx->unicast_vid_cnt = 0;
	ctx->mcast_vid_cnt = 0;
	/* A ResetONU belongs to the session which is over now */
	ctx->olt_reboot_due_ms = 0;
	oam_ctc_reset(ctx);
}

static void oam_ctc_ensure_init(struct zte_pond_ctx *ctx)
{
	if (!ctx->oam_ctc.initialized)
		oam_ctc_reset(ctx);
}

static void oam_vid_list_add(uint16_t *arr, uint8_t *cnt, size_t cap,
			     uint16_t vid)
{
	size_t i;

	if (vid < 1U || vid > 4094U)
		return;
	for (i = 0; i < *cnt && i < cap; i++) {
		if (arr[i] == vid)
			return;
	}
	if (*cnt < cap)
		arr[(*cnt)++] = vid;
}

static void oam_vid_list_del(uint16_t *arr, uint8_t *cnt, size_t cap,
			     uint16_t vid)
{
	size_t i;

	for (i = 0; i < *cnt && i < cap; i++) {
		if (arr[i] == vid) {
			if (i + 1U < *cnt)
				memmove(&arr[i], &arr[i + 1U],
					(*cnt - i - 1U) * sizeof(arr[0]));
			(*cnt)--;
			return;
		}
	}
}

static void oam_sync_global_mcast_vids(struct zte_pond_ctx *ctx)
{
	size_t pi, vi;

	ctx->mcast_vid_cnt = 0;
	for (pi = 0; pi < ZTE_OAM_MAX_PORTS; pi++) {
		const struct zte_oam_ctc_port *port = &ctx->oam_ctc.ports[pi];

		for (vi = 0; vi < port->mcast_vid_cnt && vi < 16U; vi++)
			oam_vid_list_add(ctx->mcast_vids, &ctx->mcast_vid_cnt,
					 16U, port->mcast_vids[vi]);

		if ((port->mcast_ctrl_type == 0x00U ||
		     port->mcast_ctrl_type == 0x01U) &&
		    port->mcast_ctrl_rec_len == 10U &&
		    port->mcast_ctrl_len ==
			    (size_t)port->mcast_ctrl_count * 10U) {
			for (vi = 0; vi < port->mcast_ctrl_count; vi++) {
				uint16_t vid =
					oam_be16(&port->mcast_ctrl_entries
							 [vi * 10U + 8U]) &
					0x0fffU;
				oam_vid_list_add(ctx->mcast_vids,
						 &ctx->mcast_vid_cnt, 16U, vid);
			}
		}
	}
}

static uint16_t oam_scale_optical_uw10(uint16_t raw, double offset_db)
{
	double scaled;

	if (raw <= 1U || offset_db == 0.0)
		return raw;
	scaled = (double)raw * pow(10.0, offset_db / 10.0);
	if (scaled <= 0.0)
		return 0U;
	if (scaled >= 65535.0)
		return 65535U;
	return (uint16_t)llround(scaled);
}

static void oam_fill_optical_ddm(const struct zte_pond_ctx *ctx, uint8_t out[10])
{
	uint8_t a2[10] = { 0 };

	if (zte_read_bosa_ddm_raw(ctx->cfg.i2c_bus, a2, NULL) &&
	    (a2[0] | a2[1] | a2[2] | a2[3] | a2[4] |
	     a2[5] | a2[6] | a2[7] | a2[8] | a2[9]) != 0U) {
		uint16_t tx_raw = oam_scale_optical_uw10(
			oam_be16(&a2[6]), ctx->cfg.ddm_tx_offset_db);
		uint16_t rx_raw = oam_scale_optical_uw10(
			oam_be16(&a2[8]), ctx->cfg.ddm_rx_offset_db);

		memcpy(out, a2, 6U);
		oam_put_be16(&out[6], tx_raw);
		oam_put_be16(&out[8], rx_raw);
		return;
	}

	/* Safe nominal fallback when optical I2C DDM is unavailable */
	oam_put_be16(&out[0], 45U * 256U); /* 45.0 C */
	oam_put_be16(&out[2], 33000U);     /* 3.30 V */
	oam_put_be16(&out[4], 6000U);      /* 12.0 mA */
	oam_put_be16(&out[6], 15000U);     /* ~+1.76 dBm */
	oam_put_be16(&out[8], 100U);       /* -20.0 dBm */
}

#ifdef __linux__
static bool netdev_is_iff_up(const char *ifname)
{
	char path[96], buf[32];
	unsigned long flags;
	char *endp = NULL;
	ssize_t n;
	int fd;

	if (!ifname || !ifname[0])
		return false;
	if ((size_t)snprintf(path, sizeof(path), "/sys/class/net/%s/flags",
			     ifname) >= sizeof(path))
		return false;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, buf, sizeof(buf) - 1U);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	flags = strtoul(buf, &endp, 0);
	if (endp == buf)
		return false;
	return (flags & (unsigned long)IFF_UP) != 0UL;
}

static bool mac_is_valid_unicast(const uint8_t mac[6])
{
	if ((mac[0] & 0x01U) != 0U)
		return false;
	return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0U;
}
#endif

int zte_oam_open_socket(struct zte_pond_ctx *ctx)
{
#ifdef __linux__
	struct ifreq ifr;
	struct sockaddr_ll sll;
	struct packet_mreq mreq;
	socklen_t slen;
	int fd, fl, so_err = 0;
	int sock_type = SOCK_RAW;

	if (!ctx || !ctx->cfg.netdev[0])
		return -EINVAL;
	if (ctx->oam_fd >= 0)
		return 0;

	/*
	 * Fast sysfs pre-check avoids allocating an AF_PACKET socket (and any
	 * sklist_lock / RCU teardown work) while the PON netdev is DOWN or
	 * not yet registered.
	 */
	if (!netdev_is_iff_up(ctx->cfg.netdev))
		return -ENETDOWN;

#ifdef SOCK_NONBLOCK
	sock_type |= SOCK_NONBLOCK;
#endif
#ifdef SOCK_CLOEXEC
	sock_type |= SOCK_CLOEXEC;
#endif
	/*
	 * Pass protocol=0 on socket() and bind ETH_P_SLOW atomically in bind():
	 * passing htons(ETH_P_SLOW) to socket() would register an all-netdev
	 * wildcard hook first (capturing 0x8809 frames from LAN ports and
	 * forcing __unregister_prot_hook -> synchronize_net() on bind/close).
	 */
	fd = socket(AF_PACKET, sock_type, 0);
	if (fd < 0)
		return -errno;

	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0 && !(fl & O_NONBLOCK))
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->cfg.netdev);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	if (!(ifr.ifr_flags & IFF_UP)) {
		close(fd);
		return -ENETDOWN;
	}

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->cfg.netdev);
	if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	ctx->oam_ifindex = ifr.ifr_ifindex;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->cfg.netdev);
	if (ioctl(fd, SIOCGIFHWADDR, &ifr) == 0) {
		uint8_t hw_mac[6];

		memcpy(hw_mac, ifr.ifr_hwaddr.sa_data, 6U);
		if (mac_is_valid_unicast(hw_mac))
			memcpy(ctx->local_mac, hw_mac, 6U);
	}

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_ifindex = ctx->oam_ifindex;
	sll.sll_protocol = htons(ETH_P_SLOW);
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		int err = -errno;

		close(fd);
		return err;
	}

	/*
	 * Guard the narrow SMP window where the interface transitions DOWN
	 * between SIOCGIFFLAGS and packet_do_bind(), which returns 0 from
	 * bind() while latching sk->sk_err = ENETDOWN.
	 */
	slen = (socklen_t)sizeof(so_err);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 &&
	    so_err != 0) {
		close(fd);
		return -so_err;
	}

	memset(&mreq, 0, sizeof(mreq));
	mreq.mr_ifindex = ctx->oam_ifindex;
	mreq.mr_type = PACKET_MR_MULTICAST;
	mreq.mr_alen = 6;
	memcpy(mreq.mr_address, g_slow_proto_mac, 6);
	(void)setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

	ctx->oam_fd = fd;
	return 0;
#else
	(void)ctx;
	return -ENOSYS;
#endif
}

void zte_oam_close_socket(struct zte_pond_ctx *ctx)
{
	if (!ctx)
		return;
	if (ctx->oam_fd >= 0) {
		close(ctx->oam_fd);
		ctx->oam_fd = -1;
	}
	ctx->oam_ifindex = 0;
}

static int oam_send_frame(struct zte_pond_ctx *ctx, uint16_t flags,
			  uint8_t code, const uint8_t *payload,
			  size_t payload_len)
{
	uint8_t frame[1518];
	size_t len = 18U + payload_len;

	if (!ctx || len > sizeof(frame))
		return -EINVAL;

	memset(frame, 0, len < 64U ? 64U : len);
	memcpy(&frame[0], g_slow_proto_mac, 6);
	memcpy(&frame[6], ctx->local_mac, 6);
	frame[12] = 0x88U;
	frame[13] = 0x09U; /* ETH_P_SLOW */
	frame[14] = 0x03U; /* OAM Subtype */
	oam_put_be16(&frame[15], flags);
	frame[17] = code;

	if (payload && payload_len > 0)
		memcpy(&frame[18], payload, payload_len);
	if (len < 64U)
		len = 64U;

	/* Primary path: /dev/zte-pon -> kernel Ring 0 Q8 zx279133_idm_epon_oam_xmit */
	if (ctx->pon_fd >= 0) {
		ssize_t n = write(ctx->pon_fd, frame, len);

		if (n > 0) {
			ctx->tx_messages++;
			return 0;
		}
		if (n < 0 && errno != EOPNOTSUPP && errno != EINVAL)
			return -errno;
	}

#ifdef __linux__
	if (ctx->oam_fd >= 0 && ctx->oam_ifindex > 0) {
		struct sockaddr_ll sll;
		ssize_t n;

		memset(&sll, 0, sizeof(sll));
		sll.sll_family = AF_PACKET;
		sll.sll_protocol = htons(ETH_P_SLOW);
		sll.sll_ifindex = ctx->oam_ifindex;
		sll.sll_halen = 6;
		memcpy(sll.sll_addr, g_slow_proto_mac, 6);

		n = sendto(ctx->oam_fd, frame, len, MSG_DONTWAIT,
			   (struct sockaddr *)&sll, sizeof(sll));
		if (n > 0) {
			ctx->tx_messages++;
			return 0;
		}
		if (n < 0) {
			int err = errno;

			if (err == ENETDOWN || err == ENXIO || err == ENODEV) {
				zte_oam_close_socket(ctx);
				ctx->next_oam_open_ms = zte_mono_ms() + 1000ULL;
			}
			return -err;
		}
		return 0;
	}
#endif
	return -ENETDOWN;
}

/*
 * Send IEEE 802.3ah Information OAMPDU (Code 0x00).
 *  ext_mode:
 *   0 = standard Local (+ Remote) Info TLV only (IEEE discovery / keepalive)
 *   1 = append CTC Extended OAM Offer list (0x30 / 0x21 / 0x20)
 *   2 = append CTC Extended OAM Confirm ACK (7-byte TLV with selected ext_ver)
 */
static void oam_send_info_pdu(struct zte_pond_ctx *ctx, uint16_t flags,
			      const uint8_t *remote_tlv, int ext_mode,
			      uint8_t ext_ver)
{
	uint8_t body[128];
	size_t off = 0;

	memset(body, 0, sizeof(body));

	/* Local Information TLV (16 bytes, matches OEM oamkernel.ko) */
	body[off + 0] = 0x01U;
	body[off + 1] = 16U;
	body[off + 2] = 0x01U; /* OAM Version 1 */
	oam_put_be16(&body[off + 3], ctx->oam_local_rev);
	body[off + 5] = (flags & 0x0010U) ? 0x00U : 0x06U;
	body[off + 6] = 0x14U; /* Passive + LinkEvents + VarRetrieval */
	oam_put_be16(&body[off + 7], 1518U);
	memcpy(&body[off + 9], ctx->cfg.ctc_oui, 3);
	body[off + 12] = 0x4fU; /* 'O' */
	body[off + 13] = 0x50U; /* 'P' */
	body[off + 14] = 0x4cU; /* 'L' */
	body[off + 15] = 0x00U;
	off += 16U;

	if (remote_tlv) {
		body[off + 0] = 0x02U;
		body[off + 1] = 16U;
		memcpy(&body[off + 2], remote_tlv + 2U, 14U);
		off += 16U;
	}

	if (!oam_profile_is_ieee_only(ctx)) {
		if (ext_mode == 1) {
			/* CTC Extended OAM Discovery Offer (3.0 / 2.1 / 2.0) */
			body[off + 0] = 0xfeU;
			body[off + 1] = 19U;
			memcpy(&body[off + 2], ctx->cfg.ctc_oui, 3);
			body[off + 5] = 0x01U; /* Ext_Support = 1 */
			body[off + 6] = 0x00U; /* Version = 0 during offer */
			memcpy(&body[off + 7], ctx->cfg.ctc_oui, 3);
			body[off + 10] = 0x30U; /* CTC 3.0 */
			memcpy(&body[off + 11], ctx->cfg.ctc_oui, 3);
			body[off + 14] = 0x21U; /* CTC 2.1 */
			memcpy(&body[off + 15], ctx->cfg.ctc_oui, 3);
			body[off + 18] = 0x20U; /* CTC 2.0 */
			off += 19U;
		} else if (ext_mode == 2 && ext_ver != 0) {
			/* CTC Extended OAM Discovery Final ACK */
			body[off + 0] = 0xfeU;
			body[off + 1] = 7U;
			memcpy(&body[off + 2], ctx->cfg.ctc_oui, 3);
			body[off + 5] = 0x01U;
			body[off + 6] = ext_ver;
			off += 7U;
		}
	}

	body[off++] = 0x00U; /* End-of-TLV marker */
	(void)oam_send_frame(ctx, flags, 0x00U, body, off);
}

static void pad_fixed_ascii(uint8_t *dst, size_t len, const char *src)
{
	size_t n;

	memset(dst, 0, len);
	if (!src)
		return;
	n = strlen(src);
	if (n > len)
		n = len;
	memcpy(dst, src, n);
}

static void oam_add_flow(struct zte_pond_ctx *ctx, uint16_t u_vid,
			 uint16_t a_vid, uint8_t vlan_act)
{
	size_t i;

	for (i = 0; i < ctx->flow_count; i++) {
		if (ctx->flows[i].uni_vid == u_vid &&
		    ctx->flows[i].ani_vid == a_vid &&
		    ctx->flows[i].vlan_act == vlan_act)
			return;
	}
	if (ctx->flow_count >= ZTE_PON_MAX_FLOWS)
		return;
	ctx->flows[ctx->flow_count++] = (struct zte_pon_flow){
		.alloc_id = 0,
		.gem_id = 0,
		.uni_vid = u_vid,
		.ani_vid = a_vid,
		.pbit_mask = 0xffU,
		.vlan_act = vlan_act,
	};
	ctx->vlan_rule_count++;
}

static bool epon_auth_is_mac_only(const struct zte_pond_ctx *ctx)
{
	return ctx && strcmp(ctx->cfg.epon_auth_mode, "mac") == 0;
}

static bool epon_auth_skip_loid(const struct zte_pond_ctx *ctx)
{
	if (!ctx)
		return false;
	if (strcmp(ctx->cfg.epon_auth_mode, "mac") == 0)
		return true;
	if (strcmp(ctx->cfg.epon_auth_mode, "loid") == 0)
		return false;
	/* "auto": decline LOID request when no LOID is configured (MAC-only line) */
	return ctx->cfg.loid[0] == '\0';
}

static void epon_maybe_mark_service_ready(struct zte_pond_ctx *ctx,
					  const char *reason)
{
	if (!ctx || ctx->service_ready || !ctx->oam_discovery_complete ||
	    ctx->auth_status == 0 ||
	    (ctx->auth_status >= 2 && !epon_auth_is_mac_only(ctx)))
		return;
	ctx->service_ready = true;
	ctx->datapath_dirty = true;
	ctx->datapath_due_ms = zte_mono_ms();
	snprintf(ctx->backend_state, sizeof(ctx->backend_state), "ready");
	zte_pond_log_event_prio(ctx, LOG_NOTICE, "oam",
				"EPON service ready (%s)",
				reason ? reason : "oam");
}

static void handle_ctc_churning(struct zte_pond_ctx *ctx,
				const uint8_t *p, size_t len)
{
	uint8_t ch_code, in_idx, out_idx;
	uint8_t key_len;
	uint8_t resp[32];

	if (len < 6U)
		return;
	ch_code = p[4];
	if (ch_code != 0x00U) /* New_Key_Request */
		return;

	in_idx = p[5] & 1U;
	out_idx = in_idx ^ 1U;
	key_len = (ctx->cfg.pon_mode == ZTE_PON_MODE_EPON) ? 3U : 9U;

	if (!ctx->oam_churning_valid ||
	    ctx->oam_churning_last_req_idx != in_idx) {
		oam_fill_random(ctx->oam_churning_key, key_len);
		ctx->oam_churning_last_req_idx = in_idx;
		ctx->oam_churning_key_idx = out_idx;
		ctx->oam_churning_valid = true;
	}

#ifdef __linux__
	/* Program hardware MAC key BEFORE replying to OLT (OEM oamkernel.ko) */
	if (ctx->pon_fd >= 0) {
		struct zte_pon_epon_churning ch;

		memset(&ch, 0, sizeof(ch));
		ch.llid_idx = 0;
		ch.key_idx = out_idx;
		ch.key_len = key_len;
		ch.mode = 0; /* Triple Churning */
		memcpy(ch.key, ctx->oam_churning_key, key_len);
		if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_EPON_CHURNING, &ch) < 0) {
			zte_pond_log_event_prio(ctx, LOG_ERR, "oam",
						"EPON churning ioctl failed: %s",
						strerror(errno));
		}
		zte_secure_zero(&ch, sizeof(ch));
	}
#endif

	memset(resp, 0, sizeof(resp));
	memcpy(&resp[0], p, 3U);
	resp[3] = 0x09U; /* CTC Churning */
	resp[4] = 0x01U; /* New_Churning_Key */
	resp[5] = out_idx;
	memcpy(&resp[6], ctx->oam_churning_key, key_len);
	(void)oam_send_frame(ctx, 0x0050U, 0xfeU, resp, 6U + key_len);
	zte_secure_zero(resp, sizeof(resp));

	ctx->oam_churning_cnt++;
	zte_pond_log_event(ctx, "oam",
			   "CTC Triple Churning key_idx=%u (%uB, total=%u)",
			   (unsigned int)out_idx, (unsigned int)key_len,
			   (unsigned int)ctx->oam_churning_cnt);
	epon_maybe_mark_service_ready(ctx, "ctc_churning");
}

static void handle_ctc_auth(struct zte_pond_ctx *ctx,
			    const uint8_t *p, size_t len)
{
	uint8_t auth_code;

	if (len < 7U)
		return;
	auth_code = p[4];

	if (auth_code == 0x01U && len >= 8U) {
		/* OLT Authentication Request */
		uint8_t req_type = p[7];
		uint8_t resp[64];

		memset(resp, 0, sizeof(resp));
		memcpy(&resp[0], p, 3U);
		resp[3] = 0x05U; /* CTC ONU Authentication */
		if (req_type == 0x01U) {
			if (epon_auth_skip_loid(ctx)) {
				/*
				 * MAC-only line (explicit epon_auth_mode=mac or
				 * auto with empty LOID): decline CTC LOID auth
				 * with NAK (Desired_Auth_Type=0x00) instead of
				 * sending 36 zero bytes that provoke loid_not_found.
				 */
				resp[4] = 0x02U; /* Auth Response */
				oam_put_be16(&resp[5], 2U);
				resp[7] = 0x02U; /* Auth_Type: NAK */
				resp[8] = 0x00U; /* Desired_Auth_Type: none/MAC */
				(void)oam_send_frame(ctx, 0x0050U, 0xfeU, resp, 9U);
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "oam",
					"CTC LOID auth declined (%s): sent NAK desire=0x00 for MAC auth",
					epon_auth_is_mac_only(ctx) ?
					"epon_auth_mode=mac" : "empty LOID in auto mode");
			} else {
				resp[4] = 0x02U; /* Auth Response */
				oam_put_be16(&resp[5], 37U);
				resp[7] = 0x01U; /* LOID + Password */
				pad_fixed_ascii(&resp[8], 24U, ctx->cfg.loid);
				pad_fixed_ascii(&resp[32], 12U, ctx->cfg.loid_passwd);
				(void)oam_send_frame(ctx, 0x0050U, 0xfeU, resp, 44U);
				zte_secure_zero(resp, sizeof(resp));
				zte_pond_log_event(ctx, "oam",
						   "CTC LOID auth response sent (loid=%s)",
						   ctx->cfg.loid[0] ? ctx->cfg.loid : "-");
			}
		} else {
			/*
			 * Reject unsupported auth type via CTC 2.1/3.0 Auth
			 * Response NAK (Auth_Code=0x02, Len=2, Type=0x02 NAK,
			 * Desired_Auth_Type=0x01 LOID; matches OEM exoam_knl_v1).
			 */
			resp[4] = 0x02U; /* Auth Response */
			oam_put_be16(&resp[5], 2U);
			resp[7] = 0x02U; /* Auth_Type: NAK */
			resp[8] = 0x01U; /* Desired_Auth_Type: LOID */
			(void)oam_send_frame(ctx, 0x0050U, 0xfeU, resp, 9U);
			zte_pond_log_event(ctx, "oam",
					   "CTC auth NAK sent (req_type=0x%02x -> desire=0x01)",
					   (unsigned int)req_type);
		}
	} else if (auth_code == 0x03U) {
		/* CTC Auth Success (standard Length=0x0000 -> 7B, or 8B with 0x00) */
		uint16_t alen = oam_be16(&p[5]);
		bool ok = (alen == 0U) || (len >= 8U && p[7] == 0x00U);

		if (ok) {
			ctx->auth_status = 1;
			ctx->auth_status_dirty = true;
			ctx->service_ready = true;
			ctx->datapath_dirty = true;
			ctx->datapath_due_ms = zte_mono_ms();
			snprintf(ctx->backend_state,
				 sizeof(ctx->backend_state), "ready");
#ifdef __linux__
			if (ctx->pon_fd >= 0) {
				struct zte_pon_epon_ctrl ctrl;

				memset(&ctrl, 0, sizeof(ctrl));
				ctrl.flags = ZTE_PON_EPON_CTRL_F_WAN_EN;
				ctrl.wan_en = 1;
				(void)ioctl(ctx->pon_fd,
					    ZTE_PON_IOC_SET_EPON_CTRL, &ctrl);
			}
#endif
			zte_pond_log_event_prio(ctx, LOG_NOTICE, "oam",
						"CTC LOID auth SUCCESS");
		} else {
			uint8_t fail = (len >= 8U) ? p[7] : 0xffU;

			ctx->auth_status = (fail == 1U) ? 2 :
					   (fail == 2U) ? 3 : 4;
			ctx->auth_status_dirty = true;
			snprintf(ctx->backend_state,
				 sizeof(ctx->backend_state), "auth_failed");
			zte_pond_log_event_prio(ctx, LOG_WARNING, "oam",
						"CTC LOID auth failed code=0x03 fail=%u",
						(unsigned int)fail);
		}
	} else if (auth_code == 0x04U) {
		/* CTC Auth Failure (Length=1, p[7]: 1=no LOID, 2=bad pwd, 3=conflict) */
		uint8_t fail = (len >= 8U) ? p[7] : 0x01U;

		if (fail == 0x01U)
			ctx->auth_status = 2;
		else if (fail == 0x02U)
			ctx->auth_status = 3;
		else
			ctx->auth_status = 4;
		ctx->auth_status_dirty = true;
		if (epon_auth_is_mac_only(ctx)) {
			/*
			 * Explicit MAC-only mode: do not self-silence for 60s
			 * on a non-fatal OLT LOID probe failure; allow MAC-auth
			 * datapath progression unless the OLT sends MPCP DEREG.
			 */
			zte_pond_log_event_prio(
				ctx, LOG_WARNING, "oam",
				"CTC LOID auth failure ignored in MAC-only mode (reason=%u: %s), keeping link active",
				(unsigned int)fail,
				zte_auth_meaning_str(ctx->auth_status));
			return;
		}
		ctx->service_ready = false;
		snprintf(ctx->backend_state, sizeof(ctx->backend_state),
			 "auth_failed");
#ifdef __linux__
		/* OEM exoam_knl_v1: 60-second quiet period on LOID auth failure */
		if (ctx->pon_fd >= 0) {
			struct zte_pon_epon_ctrl ctrl;

			memset(&ctrl, 0, sizeof(ctrl));
			ctrl.flags = ZTE_PON_EPON_CTRL_F_SILENCE |
				     ZTE_PON_EPON_CTRL_F_WAN_EN;
			ctrl.wan_en = 0;
			ctrl.silence_sec = 60U;
			(void)ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_EPON_CTRL, &ctrl);
		}
#endif
		zte_pond_log_event_prio(ctx, LOG_WARNING, "oam",
					"CTC LOID auth FAILURE (reason=%u: %s), silencing 60s (auto EMAC soft-reset after expiry)",
					(unsigned int)fail,
					zte_auth_meaning_str(ctx->auth_status));
	}
}

struct oam_port_sel {
	uint8_t first;
	uint8_t count;
	bool valid;
};

static bool oam_is_obj_context(uint8_t branch)
{
	return branch == 0x36U || branch == 0x37U;
}

static void oam_parse_obj_context(uint16_t leaf, const uint8_t *val, uint8_t w,
				  struct oam_port_sel *sel)
{
	uint16_t pnum = 0;

	if (leaf != 0x0001U) {
		sel->first = 0U;
		sel->count = 1U;
		sel->valid = true;
		return;
	}

	if (w == 1U) {
		pnum = val[0];
		if (pnum == 0xffU) {
			sel->first = 0U;
			sel->count = ZTE_OAM_MAX_PORTS;
			sel->valid = true;
			return;
		}
	} else if (w == 2U) {
		pnum = oam_be16(val);
		if (pnum == 0xffffU || pnum == 0x00ffU) {
			sel->first = 0U;
			sel->count = ZTE_OAM_MAX_PORTS;
			sel->valid = true;
			return;
		}
	} else if (w == 4U) {
		/* CTC 2.1/3.0 0x37/0x0001: [PortType:1][Frame/Slot:1][PortNo:2] */
		if (val[0] != 0x00U && val[0] != 0x01U && val[0] != 0xffU) {
			sel->first = 0U;
			sel->count = 0U;
			sel->valid = false;
			return;
		}
		pnum = oam_be16(&val[2]);
		if (pnum == 0xffffU || pnum == 0x00ffU) {
			sel->first = 0U;
			sel->count = ZTE_OAM_MAX_PORTS;
			sel->valid = true;
			return;
		}
	} else {
		sel->first = 0U;
		sel->count = 0U;
		sel->valid = false;
		return;
	}

	if (pnum == 0U) {
		sel->first = 0U;
		sel->count = 1U;
		sel->valid = true;
	} else if (pnum <= ZTE_OAM_MAX_PORTS) {
		sel->first = (uint8_t)(pnum - 1U);
		sel->count = 1U;
		sel->valid = true;
	} else {
		sel->first = 0U;
		sel->count = 0U;
		sel->valid = false;
	}
}

static uint8_t oam_mcast_ctrl_add_port(struct zte_oam_ctc_port *port,
				       uint8_t ctype, uint8_t cnt,
				       const uint8_t *entries, size_t rec_len,
				       bool commit)
{
	uint8_t merged[ZTE_OAM_MCAST_CTRL_MAX];
	size_t mcnt = 0U, mlen = 0U, i, j;

	if (port->mcast_ctrl_count > 0U &&
	    port->mcast_ctrl_type == ctype &&
	    port->mcast_ctrl_rec_len == rec_len &&
	    port->mcast_ctrl_len == (size_t)port->mcast_ctrl_count * rec_len &&
	    port->mcast_ctrl_len <= sizeof(merged)) {
		mcnt = port->mcast_ctrl_count;
		mlen = port->mcast_ctrl_len;
		memcpy(merged, port->mcast_ctrl_entries, mlen);
	}

	for (i = 0; i < cnt; i++) {
		const uint8_t *rec = entries + i * rec_len;
		bool dup = false;

		for (j = 0; j < mcnt; j++) {
			if (memcmp(&merged[j * rec_len], rec, rec_len) == 0) {
				dup = true;
				break;
			}
		}
		if (dup)
			continue;
		if (mcnt >= 255U || mlen + rec_len > sizeof(merged))
			return 0x87U; /* No Resources */
		memcpy(&merged[mlen], rec, rec_len);
		mlen += rec_len;
		mcnt++;
	}

	if (commit) {
		port->mcast_ctrl_type = ctype;
		port->mcast_ctrl_rec_len = (uint8_t)rec_len;
		port->mcast_ctrl_count = (uint8_t)mcnt;
		port->mcast_ctrl_len = (uint8_t)mlen;
		if (mlen > 0U)
			memcpy(port->mcast_ctrl_entries, merged, mlen);
	}
	return 0x80U;
}

static void oam_mcast_ctrl_del_port(struct zte_oam_ctc_port *port,
				    uint8_t ctype, uint8_t cnt,
				    const uint8_t *entries, size_t rec_len)
{
	size_t i, j;

	if (port->mcast_ctrl_count == 0U ||
	    port->mcast_ctrl_type != ctype ||
	    port->mcast_ctrl_rec_len != rec_len ||
	    port->mcast_ctrl_len != (size_t)port->mcast_ctrl_count * rec_len)
		return;

	for (i = 0; i < cnt; i++) {
		const uint8_t *del_rec = entries + i * rec_len;

		for (j = 0; j < port->mcast_ctrl_count; j++) {
			if (memcmp(&port->mcast_ctrl_entries[j * rec_len],
				   del_rec, rec_len) == 0) {
				if (j + 1U < port->mcast_ctrl_count)
					memmove(&port->mcast_ctrl_entries
							[j * rec_len],
						&port->mcast_ctrl_entries
							[(j + 1U) * rec_len],
						(port->mcast_ctrl_count - j - 1U) *
							rec_len);
				port->mcast_ctrl_count--;
				port->mcast_ctrl_len =
					(uint8_t)(port->mcast_ctrl_count * rec_len);
				break;
			}
		}
	}
	if (port->mcast_ctrl_count == 0U)
		port->mcast_ctrl_rec_len = 0U;
}

static void handle_ctc_get(struct zte_pond_ctx *ctx,
			   const uint8_t *p, size_t len)
{
	uint8_t resp[1024];
	size_t roff = 4U, pos = 4U;
	uint8_t ge_ports = ctx->cfg.ge_ports ? ctx->cfg.ge_ports : 4U;
	struct oam_port_sel sel = { .first = 0U, .count = 1U, .valid = true };

	oam_ctc_ensure_init(ctx);
	memset(resp, 0, sizeof(resp));
	memcpy(&resp[0], p, 3U);
	resp[3] = 0x02U; /* Extended Variable Response */

	while (pos + 3U <= len && roff + 136U < sizeof(resp)) {
		uint8_t branch = p[pos];
		uint16_t leaf;

		if (branch == 0x00U)
			break;
		leaf = oam_be16(&p[pos + 1]);
		pos += 3U;

		if (oam_is_obj_context(branch)) {
			if (pos < len) {
				uint8_t w = p[pos];

				if (w < 0x80U && pos + 1U + w <= len &&
				    roff + 4U + w < sizeof(resp)) {
					oam_parse_obj_context(leaf,
							      &p[pos + 1], w,
							      &sel);
					resp[roff++] = branch;
					oam_put_be16(&resp[roff], leaf);
					roff += 2U;
					resp[roff++] = w;
					memcpy(&resp[roff], &p[pos + 1], w);
					roff += w;
					pos += 1U + w;
					continue;
				}
			}
			break;
		}

		resp[roff++] = branch;
		oam_put_be16(&resp[roff], leaf);
		roff += 2U;

		if (branch == 0xc7U && leaf == 0x0001U) {
			/*
			 * ONU-SN: 38 bytes (CTC 2.0/2.1) or 54 bytes (CTC 3.0,
			 * adding 16-byte Extended_Model; matches OEM exoam_knl_v1).
			 * 4-byte short ONU_Model prefers explicit pon.main.onu_model
			 * and falls back to the first 4 bytes of equipment_id.
			 */
			const char *short_model = ctx->cfg.onu_model[0] ?
						  ctx->cfg.onu_model :
						  ctx->cfg.equipment_id;
			uint8_t sn_len = (ctx->oam_ctc_version >= 0x30U) ? 54U : 38U;

			resp[roff++] = sn_len;
			pad_fixed_ascii(&resp[roff], 4U, ctx->cfg.vendor_id);
			pad_fixed_ascii(&resp[roff + 4], 4U, short_model);
			memcpy(&resp[roff + 8], ctx->local_mac, 6U);
			pad_fixed_ascii(&resp[roff + 14], 8U, ctx->cfg.hw_ver);
			pad_fixed_ascii(&resp[roff + 22], 16U, ctx->cfg.sw_ver_a);
			if (sn_len == 54U)
				pad_fixed_ascii(&resp[roff + 38], 16U,
						ctx->cfg.equipment_id);
			roff += sn_len;
		} else if (branch == 0xc7U && leaf == 0x0002U) {
			/* FirmwareVersion (16 bytes) */
			resp[roff++] = 16U;
			pad_fixed_ascii(&resp[roff], 16U, ctx->cfg.sw_ver_a);
			roff += 16U;
		} else if (branch == 0xc7U && leaf == 0x0003U) {
			/* ChipsetID (8 bytes) */
			resp[roff++] = 8U;
			resp[roff + 0] = 'Z';
			resp[roff + 1] = 'T';
			resp[roff + 2] = 0x27U;
			resp[roff + 3] = 0x91U;
			resp[roff + 4] = 0x33U;
			resp[roff + 5] = 0x01U;
			resp[roff + 6] = 0x20U;
			resp[roff + 7] = 0x26U;
			roff += 8U;
		} else if (branch == 0xc7U && leaf == 0x0004U) {
			/* ONU Capabilities-1 (26 bytes, OEM exoam_knl_v1 exact) */
			uint8_t ge_mask = (ge_ports >= 8U) ? 0xffU :
					  (uint8_t)((1U << ge_ports) - 1U);

			resp[roff++] = 26U;
			memset(&resp[roff], 0, 26U);
			resp[roff + 0] = 0x01U; /* ServiceSupported: GE */
			resp[roff + 1] = ge_ports;
			resp[roff + 9] = ge_mask; /* BitmapGE LSB */
			resp[roff + 21] = 8U; /* NumUSQ */
			resp[roff + 22] = 8U; /* QMaxUS */
			resp[roff + 23] = 8U; /* NumDSQ */
			resp[roff + 24] = 8U; /* QMaxDS */
			resp[roff + 25] = 0U; /* BatteryBackup */
			roff += 26U;
		} else if (branch == 0xc7U && leaf == 0x0005U) {
			/* OpticalTransceiverDiagnosis (10B SFF-8472 live DDM) */
			resp[roff++] = 10U;
			oam_fill_optical_ddm(ctx, &resp[roff]);
			roff += 10U;
		} else if (branch == 0xc7U && leaf == 0x0006U) {
			/* ServiceSLA */
			if (ctx->oam_ctc.service_sla_len > 0U &&
			    ctx->oam_ctc.service_sla_len <= sizeof(ctx->oam_ctc.service_sla)) {
				resp[roff++] = ctx->oam_ctc.service_sla_len;
				memcpy(&resp[roff], ctx->oam_ctc.service_sla,
				       ctx->oam_ctc.service_sla_len);
				roff += ctx->oam_ctc.service_sla_len;
			} else {
				resp[roff++] = 1U;
				resp[roff++] = 0x00U; /* SLA deactivated */
			}
		} else if (branch == 0xc7U && leaf == 0x0007U) {
			/* ONU Capabilities-2 (16 bytes: HGU, Single-LLID, GE ports) */
			resp[roff++] = 16U;
			oam_put_be32(&resp[roff + 0], 1U); /* OnuType: 1=HGU */
			resp[roff + 4] = 1U;               /* MultiLLID: Single */
			resp[roff + 5] = 0U;               /* ProtectionType */
			resp[roff + 6] = 1U;               /* NumPONIf */
			resp[roff + 7] = 0U;               /* NumSlot */
			resp[roff + 8] = 1U;               /* NumIfType */
			oam_put_be32(&resp[roff + 9], 0U); /* IfType: 0=GE */
			oam_put_be16(&resp[roff + 13], ge_ports);
			resp[roff + 15] = 0U;              /* BatteryBackup */
			roff += 16U;
		} else if (branch == 0xc7U && leaf == 0x0008U) {
			/* HoldoverConfig (8B: state BE32 + time_ms BE32) */
			resp[roff++] = 8U;
			oam_put_be32(&resp[roff + 0], ctx->oam_ctc.holdover_state);
			oam_put_be32(&resp[roff + 4], ctx->oam_ctc.holdover_time_ms);
			roff += 8U;
		} else if (branch == 0xc7U && leaf == 0x000bU) {
			/* ActivePONIF (1B) */
			resp[roff++] = 1U;
			resp[roff++] = ctx->oam_ctc.active_pon_if;
		} else if (branch == 0xc7U && leaf == 0x000cU) {
			/* ONU Capabilities-3 (3 bytes, CTC 3.0) */
			resp[roff++] = 3U;
			resp[roff + 0] = 1U; /* IPv6Supported */
			resp[roff + 1] = 0U; /* PowerSupplyControl */
			resp[roff + 2] = 1U; /* ServiceSLASupported */
			roff += 3U;
		} else if (branch == 0xc7U && leaf == 0x000dU) {
			/* PowerSavingCapabilities (2B: sleep_mode=0, early_wakeup=0) */
			resp[roff++] = 2U;
			resp[roff + 0] = 0U;
			resp[roff + 1] = 0U;
			roff += 2U;
		} else if (branch == 0xc7U && leaf == 0x000eU) {
			/* PowerSavingConfig (7B: early_wakeup + max_sleep_duration) */
			resp[roff++] = 7U;
			memset(&resp[roff], 0, 7U);
			roff += 7U;
		} else if (branch == 0xc7U && leaf == 0x000fU) {
			/* OnuProtectionParameters (4B: t_los_opt + t_los_mac) */
			resp[roff++] = 4U;
			memset(&resp[roff], 0, 4U);
			roff += 4U;
		} else if (branch == 0xc7U && leaf == 0x0011U) {
			/* EthPortLinkState (1B: 0x01=Up) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 1U;
				resp[roff++] = 0x01U;
			}
		} else if (branch == 0xc7U && leaf == 0x0012U) {
			/* EthPortPause (1B: 0x00=disabled, 0x01=enabled) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 1U;
				resp[roff++] = ctx->oam_ctc.ports[sel.first].eth_port_pause;
			}
		} else if (branch == 0xc7U && leaf == 0x0013U) {
			/* EthPortPolicing (1B: 0x00=disabled) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 1U;
				resp[roff++] = 0x00U;
			}
		} else if (branch == 0xc7U && leaf == 0x0016U) {
			/* EthPortDSRateLimiting (1B: 0x00=disabled) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 1U;
				resp[roff++] = 0x00U;
			}
		} else if (branch == 0xc7U && leaf == 0x0017U) {
			/* PortLoopDetect (4B BE32: 1=deactivated, 2=activated) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 4U;
				oam_put_be32(&resp[roff],
					     ctx->oam_ctc.ports[sel.first].port_loop_detect);
				roff += 4U;
			}
		} else if (branch == 0xc7U && leaf == 0x0021U) {
			/* Port VLAN Get */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				const struct zte_oam_ctc_port *port =
					&ctx->oam_ctc.ports[sel.first];

				if (port->vlan_raw_len > 0U &&
				    port->vlan_raw_len <= sizeof(port->vlan_raw)) {
					resp[roff++] = port->vlan_raw_len;
					memcpy(&resp[roff], port->vlan_raw,
					       port->vlan_raw_len);
					roff += port->vlan_raw_len;
				} else {
					resp[roff++] = 1U;
					resp[roff++] = 0x00U; /* Transparent */
				}
			}
		} else if (branch == 0xc7U && leaf == 0x0041U) {
			/* Multicast VLAN Get: [op=0x03 List][BE16 vid...] */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				const struct zte_oam_ctc_port *port =
					&ctx->oam_ctc.ports[sel.first];
				uint8_t cnt = port->mcast_vid_cnt < 16U ?
					      port->mcast_vid_cnt : 16U;
				uint8_t vi;

				resp[roff++] = (uint8_t)(1U + cnt * 2U);
				resp[roff++] = 0x03U; /* List */
				for (vi = 0; vi < cnt; vi++) {
					oam_put_be16(&resp[roff],
						     port->mcast_vids[vi] & 0x0fffU);
					roff += 2U;
				}
			}
		} else if (branch == 0xc7U && leaf == 0x0042U) {
			/* Multicast Tag Oper */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				const struct zte_oam_ctc_port *port =
					&ctx->oam_ctc.ports[sel.first];
				uint8_t n = port->mcast_tag_oper_len;

				if (n == 0U || n > sizeof(port->mcast_tag_oper)) {
					resp[roff++] = 1U;
					resp[roff++] = 0x00U;
				} else {
					resp[roff++] = n;
					memcpy(&resp[roff], port->mcast_tag_oper, n);
					roff += n;
				}
			}
		} else if (branch == 0xc7U && leaf == 0x0043U) {
			/* MulticastSwitch (1B: 0x00=IGMP Snooping, 0x01=CTC) */
			resp[roff++] = 1U;
			resp[roff++] = ctx->oam_ctc.mcast_switch;
		} else if (branch == 0xc7U && leaf == 0x0044U) {
			/* MulticastControl: [op=0x03 List][type][count][entries] */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				const struct zte_oam_ctc_port *port =
					&ctx->oam_ctc.ports[sel.first];
				uint8_t elen = port->mcast_ctrl_len;

				if (elen > sizeof(port->mcast_ctrl_entries))
					elen = sizeof(port->mcast_ctrl_entries);
				resp[roff++] = (uint8_t)(3U + elen);
				resp[roff + 0] = 0x03U; /* List */
				resp[roff + 1] = port->mcast_ctrl_type;
				resp[roff + 2] = port->mcast_ctrl_count;
				roff += 3U;
				if (elen > 0U) {
					memcpy(&resp[roff],
					       port->mcast_ctrl_entries, elen);
					roff += elen;
				}
			}
		} else if (branch == 0xc7U && leaf == 0x0045U) {
			/* GroupNumMax (1B) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 1U;
				resp[roff++] = ctx->oam_ctc.ports[sel.first].group_num_max;
			}
		} else if (branch == 0xc7U && leaf == 0x0046U) {
			/* aFastLeaveAbility (4B count + 4B * N mode enums) */
			static const uint32_t modes_ctc30[6] = {
				0x00000000U, 0x00000001U, 0x00000002U,
				0x00000010U, 0x00000011U, 0x00000012U,
			};
			static const uint32_t modes_ctc21[4] = {
				0x00000000U, 0x00000001U,
				0x00000010U, 0x00000011U,
			};
			const uint32_t *modes =
				(ctx->oam_ctc_version == 0U ||
				 ctx->oam_ctc_version >= 0x30U) ?
				modes_ctc30 : modes_ctc21;
			size_t nmodes =
				(ctx->oam_ctc_version == 0U ||
				 ctx->oam_ctc_version >= 0x30U) ? 6U : 4U;
			size_t mi;

			resp[roff++] = (uint8_t)(4U + nmodes * 4U);
			oam_put_be32(&resp[roff], (uint32_t)nmodes);
			roff += 4U;
			for (mi = 0; mi < nmodes; mi++) {
				oam_put_be32(&resp[roff], modes[mi]);
				roff += 4U;
			}
		} else if (branch == 0xc7U && leaf == 0x0047U) {
			/* aFastLeaveAdminState (4B BE32: 1=deactivated, 2=activated) */
			resp[roff++] = 4U;
			oam_put_be32(&resp[roff],
				     ctx->oam_ctc.fast_leave_admin_state);
			roff += 4U;
		} else if (branch == 0x07U && leaf == 0x0025U) {
			/* IEEE aPhyAdminState (4B BE32: 1=disabled, 2=enabled) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 4U;
				oam_put_be32(&resp[roff],
					     ctx->oam_ctc.ports[sel.first].phy_admin_state);
				roff += 4U;
			}
		} else if (branch == 0x07U && leaf == 0x004fU) {
			/* IEEE aAutoNegAdminState (4B BE32) */
			if (!sel.valid) {
				resp[roff++] = 0x86U;
			} else {
				resp[roff++] = 4U;
				oam_put_be32(&resp[roff],
					     ctx->oam_ctc.ports[sel.first].autoneg_admin_state);
				roff += 4U;
			}
		} else if (branch == 0x07U && leaf == 0x0139U) {
			/* IEEE aFECAbility: 2 = Supported */
			resp[roff++] = 4U;
			oam_put_be32(&resp[roff], 2U);
			roff += 4U;
		} else if (branch == 0x07U && leaf == 0x013aU) {
			/* IEEE aFECmode: 2 = Enabled, 3 = Disabled */
			uint32_t fec_val = 2U;
#ifdef __linux__
			if (ctx->pon_fd >= 0) {
				struct zte_pon_epon_info ei;

				if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_EPON_INFO,
					  &ei) == 0 && !ei.fec_tx_en)
					fec_val = 3U;
			}
#endif
			resp[roff++] = 4U;
			oam_put_be32(&resp[roff], fec_val);
			roff += 4U;
		} else {
			resp[roff++] = 0x86U; /* Attribute unsupported */
		}
	}
	resp[roff++] = 0x00U;
	(void)oam_send_frame(ctx, 0x0050U, 0xfeU, resp, roff);
}

static void handle_ctc_set(struct zte_pond_ctx *ctx,
			   const uint8_t *p, size_t len)
{
	uint8_t resp[512];
	size_t roff = 4U, pos = 4U;
	struct oam_port_sel sel = { .first = 0U, .count = 1U, .valid = true };

	oam_ctc_ensure_init(ctx);
	memset(resp, 0, sizeof(resp));
	memcpy(&resp[0], p, 3U);
	resp[3] = 0x04U; /* Extended Variable Set Response */

	while (pos + 4U <= len && roff + 16U < sizeof(resp)) {
		uint8_t branch = p[pos];
		uint16_t leaf = oam_be16(&p[pos + 1]);
		uint8_t w = p[pos + 3];
		uint8_t status = 0x80U; /* Set_OK */
		const uint8_t *val;

		if (branch == 0x00U)
			break;
		if (oam_is_obj_context(branch)) {
			if (w < 0x80U && pos + 4U + w <= len &&
			    roff + 4U + w < sizeof(resp)) {
				oam_parse_obj_context(leaf, &p[pos + 4U], w,
						      &sel);
				memcpy(&resp[roff], &p[pos], 4U + w);
				roff += 4U + w;
				pos += 4U + w;
				continue;
			}
			break;
		}
		if (w >= 0x80U) {
			/* Parameterless actions carry 0x80 indication with 0 payload bytes */
			if (w == 0x80U &&
			    ((branch == 0xc9U && leaf == 0x0001U) ||
			     (branch == 0x09U && leaf == 0x000bU))) {
				uint8_t act_status =
					(branch == 0x09U && !sel.valid) ?
					0x86U : 0x80U;

				if (act_status == 0x80U)
					zte_pond_log_event(
						ctx, "oam", "%s acknowledged",
						(branch == 0xc9U) ?
						"CTC ResetONU action" :
						"IEEE acAutoNegRestartAutoConfig");
				/*
				 * The stock eponoam restarts the unit here
				 * (CmDevRestart). The OLT only needs a new
				 * registration, see run_olt_reboot().
				 */
				if (branch == 0xc9U)
					zte_olt_reboot_request(ctx);
				resp[roff + 0] = branch;
				oam_put_be16(&resp[roff + 1], leaf);
				resp[roff + 3] = act_status;
				roff += 4U;
			}
			pos += 4U;
			continue;
		}
		if (pos + 4U + w > len)
			break;

		val = &p[pos + 4U];

		if (branch == 0x07U && leaf == 0x013aU) {
			/* IEEE aFECmode SET: 2=Enable, 3=Disable */
			if (w != 4U) {
				status = 0x86U;
			} else {
				uint32_t v = oam_be32(val);

				if (v != 2U && v != 3U) {
					status = 0x86U;
				} else {
					bool en = (v == 2U);
#ifdef __linux__
					/* 10G-EPON Sym RS-FEC is mandatory ON per 802.3av */
					if (ctx->pon_fd >= 0 &&
					    ctx->cfg.pon_mode != ZTE_PON_MODE_10GEPON_SYM) {
						struct zte_pon_epon_ctrl ctrl;

						memset(&ctrl, 0, sizeof(ctrl));
						ctrl.flags = ZTE_PON_EPON_CTRL_F_FEC_TX;
						ctrl.fec_tx = en ? 1U : 0U;
						(void)ioctl(ctx->pon_fd,
							    ZTE_PON_IOC_SET_EPON_CTRL,
							    &ctrl);
					}
#endif
					zte_pond_log_event(ctx, "oam",
							   "CTC FEC mode set -> %s",
							   en ? "enable" : "disable");
				}
			}
		} else if (branch == 0x09U && leaf == 0x0005U) {
			/* IEEE acPhyAdminControl */
			if (!sel.valid || w != 4U) {
				status = 0x86U;
			} else {
				uint32_t v = oam_be32(val);

				if (v == 1U || v == 2U) {
					uint8_t pi;

					for (pi = sel.first;
					     pi < sel.first + sel.count; pi++)
						ctx->oam_ctc.ports[pi].phy_admin_state = v;
				} else {
					status = 0x86U;
				}
			}
		} else if (branch == 0x09U && leaf == 0x000cU) {
			/* IEEE acAutoNegAdminControl */
			if (!sel.valid || w != 4U) {
				status = 0x86U;
			} else {
				uint32_t v = oam_be32(val);

				if (v == 1U || v == 2U) {
					uint8_t pi;

					for (pi = sel.first;
					     pi < sel.first + sel.count; pi++)
						ctx->oam_ctc.ports[pi].autoneg_admin_state = v;
				} else {
					status = 0x86U;
				}
			}
		} else if (branch == 0xc7U && leaf == 0x0006U) {
			/* ServiceSLA */
			if (w == 0U) {
				status = 0x86U;
			} else if (w > sizeof(ctx->oam_ctc.service_sla)) {
				status = 0x87U;
			} else {
				memcpy(ctx->oam_ctc.service_sla, val, w);
				ctx->oam_ctc.service_sla_len = w;
			}
		} else if (branch == 0xc7U && leaf == 0x0008U) {
			/* HoldoverConfig */
			if (w == 8U) {
				uint32_t st = oam_be32(&val[0]);
				uint32_t ms = oam_be32(&val[4]);

				if (st == 1U || st == 2U) {
					ctx->oam_ctc.holdover_state = st;
					ctx->oam_ctc.holdover_time_ms = ms;
				} else {
					status = 0x86U;
				}
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc7U && leaf == 0x000bU) {
			if (w == 1U)
				ctx->oam_ctc.active_pon_if = val[0];
			else
				status = 0x86U;
		} else if (branch == 0xc7U && leaf == 0x0012U) {
			if (sel.valid && w == 1U && val[0] <= 1U) {
				uint8_t pi;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++)
					ctx->oam_ctc.ports[pi].eth_port_pause =
						val[0];
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc7U && leaf == 0x0017U) {
			if (!sel.valid || w != 4U) {
				status = 0x86U;
			} else {
				uint32_t v = oam_be32(val);

				if (v == 1U || v == 2U) {
					uint8_t pi;

					for (pi = sel.first;
					     pi < sel.first + sel.count; pi++)
						ctx->oam_ctc.ports[pi].port_loop_detect = v;
				} else {
					status = 0x86U;
				}
			}
		} else if (branch == 0xc7U && leaf == 0x0021U) {
			/* CTC Port VLAN configuration */
			if (!sel.valid || w < 1U) {
				status = 0x86U;
			} else if (w > sizeof(ctx->oam_ctc.ports[0].vlan_raw)) {
				status = 0x87U;
			} else {
				uint8_t vmode = val[0];
				uint8_t pi;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++) {
					memcpy(ctx->oam_ctc.ports[pi].vlan_raw,
					       val, w);
					ctx->oam_ctc.ports[pi].vlan_raw_len = w;
				}
				if (vmode == 1U && w >= 5U) {
					/* Tag mode: [mode=1][tpid:2][tci:2] */
					uint16_t vid = oam_be16(&val[3]) & 0x0fffU;

					if (vid >= 1U && vid <= 4094U) {
						oam_vid_list_add(
							ctx->unicast_vids,
							&ctx->unicast_vid_cnt,
							16U, vid);
						oam_add_flow(ctx, vid, vid,
							     ZTE_PON_VLAN_PASS);
					}
				} else if (vmode == 2U && w >= 9U) {
					/* Translation: [mode=2][def:4][old:4,new:4]... */
					size_t p_off = 5U;

					while (p_off + 8U <= w) {
						uint16_t u_vid = oam_be16(&val[p_off + 2U]) & 0x0fffU;
						uint16_t a_vid = oam_be16(&val[p_off + 6U]) & 0x0fffU;

						if (u_vid >= 1U && u_vid <= 4094U &&
						    a_vid >= 1U && a_vid <= 4094U) {
							oam_add_flow(ctx, u_vid, a_vid,
								     (u_vid == a_vid) ?
								     ZTE_PON_VLAN_PASS :
								     ZTE_PON_VLAN_TRANSLATE);
						}
						p_off += 8U;
					}
				} else if (vmode == 4U && w >= 5U) {
					/* Trunk: [mode=4][def:4][tag:4]... */
					size_t p_off = 5U;

					while (p_off + 4U <= w) {
						uint16_t vid = oam_be16(&val[p_off + 2U]) & 0x0fffU;

						if (vid >= 1U && vid <= 4094U)
							oam_add_flow(ctx, vid, vid,
								     ZTE_PON_VLAN_PASS);
						p_off += 4U;
					}
				}
				if (!ctx->cfg.loid[0] || ctx->auth_status == -1)
					epon_maybe_mark_service_ready(ctx, "ctc_vlan");
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = zte_mono_ms() + 100ULL;
			}
		} else if (branch == 0xc7U && leaf == 0x0041U) {
			/* Multicast VLAN Add(0x01)/Del(0x00)/Clear(0x02) */
			if (!sel.valid || w < 1U) {
				status = 0x86U;
			} else if (val[0] == 0x02U) {
				uint8_t pi;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++)
					ctx->oam_ctc.ports[pi].mcast_vid_cnt = 0;
				oam_sync_global_mcast_vids(ctx);
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = zte_mono_ms() + 100ULL;
			} else if ((val[0] == 0x00U || val[0] == 0x01U) &&
				   w >= 3U && ((w - 1U) % 2U) == 0U) {
				uint8_t pi;
				size_t off;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++) {
					struct zte_oam_ctc_port *port =
						&ctx->oam_ctc.ports[pi];

					for (off = 1U; off + 2U <= w; off += 2U) {
						uint16_t vid =
							oam_be16(&val[off]) & 0x0fffU;

						if (val[0] == 0x01U)
							oam_vid_list_add(
								port->mcast_vids,
								&port->mcast_vid_cnt,
								16U, vid);
						else
							oam_vid_list_del(
								port->mcast_vids,
								&port->mcast_vid_cnt,
								16U, vid);
					}
				}
				oam_sync_global_mcast_vids(ctx);
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = zte_mono_ms() + 100ULL;
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc7U && leaf == 0x0042U) {
			/* Multicast Tag Oper: 0=Keep, 1=Strip, 2=Translate(1+4N or 2+4N) */
			if (sel.valid && w >= 1U &&
			    w <= sizeof(ctx->oam_ctc.ports[0].mcast_tag_oper) &&
			    ((val[0] <= 1U && w == 1U) ||
			     (val[0] == 2U &&
			      ((w >= 5U && ((w - 1U) % 4U) == 0U) ||
			       (w >= 6U && w == 2U + 4U * (size_t)val[1]))))) {
				uint8_t pi;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++) {
					memcpy(ctx->oam_ctc.ports[pi].mcast_tag_oper,
					       val, w);
					ctx->oam_ctc.ports[pi].mcast_tag_oper_len = w;
				}
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc7U && leaf == 0x0043U) {
			/* MulticastSwitch: 0=IGMP Snooping, 1=CTC Controllable */
			if (w == 1U && val[0] <= 1U)
				ctx->oam_ctc.mcast_switch = val[0];
			else
				status = 0x86U;
		} else if (branch == 0xc7U && leaf == 0x0044U) {
			/* MulticastControl: 0=Del, 1=Add, 2=Clear */
			if (!sel.valid || w < 1U) {
				status = 0x86U;
			} else if (val[0] == 0x02U) {
				uint8_t pi;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++) {
					ctx->oam_ctc.ports[pi].mcast_ctrl_count = 0;
					ctx->oam_ctc.ports[pi].mcast_ctrl_len = 0;
					ctx->oam_ctc.ports[pi].mcast_ctrl_rec_len = 0;
				}
				oam_sync_global_mcast_vids(ctx);
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = zte_mono_ms() + 100ULL;
			} else if (w >= 3U && (val[0] == 0x00U || val[0] == 0x01U) &&
				   val[1] <= 0x05U) {
				uint8_t op = val[0];
				uint8_t ctype = val[1];
				uint8_t cnt = val[2];
				size_t blen = (size_t)w - 3U;

				if (cnt == 0U) {
					if (blen != 0U) {
						status = 0x86U;
					} else if (op == 0x00U) {
						uint8_t pi;

						for (pi = sel.first;
						     pi < sel.first + sel.count;
						     pi++) {
							ctx->oam_ctc.ports[pi].mcast_ctrl_count = 0;
							ctx->oam_ctc.ports[pi].mcast_ctrl_len = 0;
							ctx->oam_ctc.ports[pi].mcast_ctrl_rec_len = 0;
						}
						oam_sync_global_mcast_vids(ctx);
						ctx->datapath_dirty = true;
						ctx->datapath_due_ms =
							zte_mono_ms() + 100ULL;
					} else {
						uint8_t pi;

						for (pi = sel.first;
						     pi < sel.first + sel.count;
						     pi++) {
							if (ctx->oam_ctc.ports[pi].mcast_ctrl_count == 0U)
								ctx->oam_ctc.ports[pi].mcast_ctrl_type = ctype;
						}
					}
				} else if (blen == 0U || (blen % cnt) != 0U) {
					status = 0x86U;
				} else {
					size_t rec_len = blen / cnt;
					uint8_t pi;

					if (op == 0x01U) {
						/* Validate capacity on all target ports first */
						for (pi = sel.first;
						     pi < sel.first + sel.count;
						     pi++) {
							status = oam_mcast_ctrl_add_port(
								&ctx->oam_ctc.ports[pi],
								ctype, cnt, &val[3],
								rec_len, false);
							if (status != 0x80U)
								break;
						}
						if (status == 0x80U) {
							for (pi = sel.first;
							     pi < sel.first + sel.count;
							     pi++)
								(void)oam_mcast_ctrl_add_port(
									&ctx->oam_ctc.ports[pi],
									ctype, cnt,
									&val[3],
									rec_len,
									true);
							oam_sync_global_mcast_vids(ctx);
							ctx->datapath_dirty = true;
							ctx->datapath_due_ms =
								zte_mono_ms() + 100ULL;
						}
					} else {
						for (pi = sel.first;
						     pi < sel.first + sel.count;
						     pi++)
							oam_mcast_ctrl_del_port(
								&ctx->oam_ctc.ports[pi],
								ctype, cnt,
								&val[3], rec_len);
						oam_sync_global_mcast_vids(ctx);
						ctx->datapath_dirty = true;
						ctx->datapath_due_ms =
							zte_mono_ms() + 100ULL;
					}
				}
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc7U && leaf == 0x0045U) {
			if (sel.valid && w == 1U) {
				uint8_t pi;

				for (pi = sel.first;
				     pi < sel.first + sel.count; pi++)
					ctx->oam_ctc.ports[pi].group_num_max =
						val[0];
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc7U &&
			   (leaf == 0x0046U || leaf == 0x0047U)) {
			/* Read-only per CTC 3.0; OLT uses 0xC9/0x0048 */
			status = 0x86U;
		} else if (branch == 0xc9U && leaf == 0x0048U) {
			/* acFastLeaveAdminControl (4B BE32: 1=deact, 2=act) */
			if (w == 4U) {
				uint32_t v = oam_be32(val);

				if (v == 1U || v == 2U) {
					ctx->oam_ctc.fast_leave_admin_state = v;
					zte_pond_log_event(
						ctx, "oam",
						"CTC FastLeaveAdminControl -> %s",
						v == 2U ? "activated" : "deactivated");
				} else {
					status = 0x86U;
				}
			} else {
				status = 0x86U;
			}
		} else if (branch == 0xc9U && leaf == 0x0001U) {
			zte_pond_log_event(ctx, "oam",
					   "CTC ResetONU action acknowledged");
			zte_olt_reboot_request(ctx);
		} else if (branch == 0xc9U && leaf == 0x0002U) {
			zte_pond_log_event(ctx, "oam",
					   "CTC SleepControl action acknowledged");
		}

		resp[roff + 0] = branch;
		oam_put_be16(&resp[roff + 1], leaf);
		resp[roff + 3] = status;
		roff += 4U;
		pos += 4U + w;
	}
	resp[roff++] = 0x00U;
	(void)oam_send_frame(ctx, 0x0050U, 0xfeU, resp, roff);
}

static void handle_ctc_ext_oam(struct zte_pond_ctx *ctx,
			       const uint8_t *p, size_t len)
{
	uint8_t opcode;

	if (len < 4U)
		return;
	opcode = p[3];

	switch (opcode) {
	case 0x09U:
		handle_ctc_churning(ctx, p, len);
		break;
	case 0x05U:
		handle_ctc_auth(ctx, p, len);
		break;
	case 0x01U:
		handle_ctc_get(ctx, p, len);
		break;
	case 0x03U:
		handle_ctc_set(ctx, p, len);
		break;
	default:
		break;
	}
}

void zte_oam_process_frame(struct zte_pond_ctx *ctx, const uint8_t *buf, size_t len)
{
	uint16_t rx_flags;
	uint8_t code;

	if (!ctx || !buf || len < 18U)
		return;
	if (buf[12] != 0x88U || buf[13] != 0x09U || buf[14] != 0x03U)
		return;
	if (memcmp(&buf[6], ctx->local_mac, 6) == 0)
		return;

	ctx->rx_messages++;
	memcpy(ctx->oam_olt_mac, &buf[6], 6);
	ctx->oam_last_rx_ms = zte_mono_ms();
	rx_flags = oam_be16(&buf[15]);
	code = buf[17];

	if (code == 0x00U) {
		const uint8_t *p = &buf[18];
		size_t rem = len - 18U;
		const uint8_t *peer_local = NULL;
		const uint8_t *peer_ext = NULL;
		uint8_t peer_ext_len = 0;

		while (rem >= 2U && p[0] != 0x00U) {
			uint8_t t = p[0], l = p[1];

			if (l < 2U || l > rem)
				break;
			if (t == 0x01U && l >= 16U)
				peer_local = p;
			else if (t == 0xfeU && l >= 7U &&
				 memcmp(p + 2, ctx->cfg.ctc_oui, 3) == 0) {
				peer_ext = p;
				peer_ext_len = l;
			}
			p += l;
			rem -= l;
		}
		if (!peer_local)
			return;

		ctx->oam_remote_seen = true;
		memcpy(ctx->oam_peer_local, peer_local, 16U);
		ctx->oam_peer_local_valid = true;

		/*
		 * Step 1-2: OLT in Local Evaluating (Flags BIT(4)=0, e.g. 0x0008).
		 * Per IEEE 802.3ah Clause 57.3.2.1 (Passive OAM) & OEM oamkernel.ko
		 * (Discovery_init @ 0x1d50, oam_pdu_process @ 0x1f74..0x1f90 &
		 *  0x2140..0x21d4, oam_state_machine @ 0x182c..0x18f0):
		 *  - Mirror OLT Local Evaluating (BIT(3)) into Remote Evaluating (BIT(5));
		 *  - On OLT ACTIVE_SEND_LOCAL (rx_flags=0x0008, Remote bits=0), reply
		 *    0x0028 (Local Evaluating + Remote Evaluating, State=0x06) matching
		 *    OEM oamkernel.ko so the OLT advances to SEND_LOCAL_REMOTE_OK
		 *    (0x0030) -> SEND_ANY (0x0050);
		 *  - If an OLT explicitly pauses in SEND_LOCAL_REMOTE (rx_flags=0x0028,
		 *    Remote Evaluating set) waiting for ONU Local Stable, advance to
		 *    0x0030 (Local Stable + Remote Evaluating, State=0x00);
		 *  - Increment Local Info Revision on every discovery reply (matching
		 *    OEM oam_local_info_tlv @ 0xb3c..0xb44).
		 */
		if (!(rx_flags & 0x0010U)) {
			uint16_t remote_bits = (rx_flags & 0x0008U) ? 0x0020U : 0U;
			uint16_t local_bits = (rx_flags & 0x0060U) ? 0x0010U : 0x0008U;
			uint16_t tx_flags = local_bits | remote_bits;

			if (ctx->oam_remote_stable || ctx->oam_discovery_complete ||
			    ctx->service_ready || ctx->flow_count > 0U) {
				ctx->oam_remote_stable = false;
				ctx->oam_discovery_complete = false;
				ctx->oam_ctc_supported = false;
				ctx->oam_ctc_version = 0;
				ctx->channel_available = false;
				ctx->service_ready = false;
				ctx->flow_count = 0;
				ctx->vlan_rule_count = 0;
				ctx->unicast_vid_cnt = 0;
				ctx->mcast_vid_cnt = 0;
				oam_ctc_reset(ctx);
				ctx->oam_churning_valid = false;
				ctx->oam_churning_last_req_idx = 0xffU;
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				ctx->oam_disc_done_ms = 0;
				ctx->oam_remote_stable_ms = 0;
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = zte_mono_ms();
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "oam",
					"OLT restarted OAM discovery (rx_flags=0x%04x), replying 0x%04x",
					(unsigned int)rx_flags,
					(unsigned int)tx_flags);
			} else {
				if (ctx->oam_ctc.initialized)
					oam_ctc_reset(ctx);
				if (!ctx->backend_state[0] ||
				    strcmp(ctx->backend_state, "starting") == 0 ||
				    strcmp(ctx->backend_state, "waiting_link") == 0) {
					snprintf(ctx->backend_state,
						 sizeof(ctx->backend_state),
						 "oam_discovery");
				}
			}
#ifdef __linux__
			/*
			 * Re-snapshot MPCP reg_ack/dereg baseline immediately so a
			 * delayed kernel POLLPRI from a fast re-registration cannot
			 * race ahead and wipe out this newly started OAM session.
			 */
			if (ctx->pon_fd >= 0) {
				struct zte_pon_epon_info ei;

				memset(&ei, 0, sizeof(ei));
				if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_EPON_INFO, &ei) == 0) {
					ctx->last_epon_reg_ack = ei.mpcp_tx_reg_ack;
					ctx->last_epon_dereg_cnt = ei.mpcp_dereg_cnt;
					ctx->last_epon_cnt_valid = true;
				}
			}
#endif
			ctx->oam_local_rev++;
			oam_send_info_pdu(ctx, tx_flags, peer_local, 0, 0);
			ctx->next_oam_keepalive_ms = zte_mono_ms() + 1000ULL;
			return;
		}

		/* Step 3-4: OLT Local Stable -> IEEE 802.3ah stable */
		if (!ctx->oam_remote_stable) {
			ctx->oam_remote_stable = true;
			ctx->oam_remote_stable_ms = zte_mono_ms();
			ctx->channel_available = true;
			ctx->oam_local_rev++;
		}

		/* Step 5-8: CTC Extended OAM Discovery Offer / Confirm */
		if (peer_ext && !oam_profile_is_ieee_only(ctx)) {
			uint8_t ext_sup = peer_ext[5];
			uint8_t ext_ver = peer_ext[6];

			if (peer_ext_len > 7U || ext_ver == 0x00U) {
				/* OLT CTC Ext Offer -> reply with supported list */
				ctx->oam_local_rev++;
				oam_send_info_pdu(ctx, 0x0050U, peer_local, 1, 0);
			} else if (ext_sup == 0x01U && ext_ver != 0x00U) {
				/* OLT CTC Ext Confirm -> record version & Final ACK */
				bool first = !ctx->oam_discovery_complete ||
					     ctx->oam_ctc_version != ext_ver;

				ctx->oam_ctc_supported = true;
				ctx->oam_ctc_version = ext_ver;
				ctx->oam_discovery_complete = true;
				if (first) {
					ctx->oam_disc_done_ms = zte_mono_ms();
					ctx->oam_local_rev++;
					if (ctx->auth_status == 1)
						snprintf(ctx->backend_state,
							 sizeof(ctx->backend_state),
							 "ready");
					else
						snprintf(ctx->backend_state,
							 sizeof(ctx->backend_state),
							 "oam_auth");
					zte_pond_log_event_prio(
						ctx, LOG_NOTICE, "oam",
						"CTC Ext OAM discovery complete (ver=0x%02x)",
						(unsigned int)ext_ver);
				}
				oam_send_info_pdu(ctx, 0x0050U, peer_local, 2,
						  ext_ver);
			} else {
				oam_send_info_pdu(ctx, 0x0050U, peer_local, 0, 0);
			}
		} else {
			/* Standard IEEE 802.3ah completion / steady-state keepalive */
			if (oam_profile_is_ieee_only(ctx) &&
			    !ctx->oam_discovery_complete) {
				ctx->oam_discovery_complete = true;
				ctx->service_ready = true;
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = zte_mono_ms();
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state), "ready");
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "oam",
					"IEEE 802.3ah OAM discovery complete");
			}
			/* 1:1 immediate keepalive reply with unchanged Revision */
			oam_send_info_pdu(ctx, 0x0050U, peer_local, 0, 0);
		}
		ctx->next_oam_keepalive_ms = zte_mono_ms() + 1000ULL;
	} else if (code == 0xfeU && len >= 22U) {
		handle_ctc_ext_oam(ctx, &buf[18], len - 18U);
	}
}

int zte_oam_handle_rx(struct zte_pond_ctx *ctx)
{
	uint8_t buf[1600];

	if (!ctx || ctx->oam_fd < 0)
		return 0;

	for (;;) {
		ssize_t n = recv(ctx->oam_fd, buf, sizeof(buf), 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return 0;
			return -errno;
		}
		if (n == 0)
			return 0;
		zte_oam_process_frame(ctx, buf, (size_t)n);
	}
}

void zte_oam_periodic(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	if (!ctx)
		return;

	/* IEEE 802.3ah Clause 57.3.2.1 lost_link_timer (5 seconds silence) */
	if (ctx->oam_remote_seen && ctx->oam_last_rx_ms &&
	    now_ms >= ctx->oam_last_rx_ms + 5000ULL) {
		ctx->channel_available = false;
		ctx->service_ready = false;
		ctx->flow_count = 0;
		ctx->auth_status = -1;
		ctx->auth_status_dirty = false;
		zte_oam_reset_state(ctx);
		ctx->datapath_dirty = true;
		ctx->datapath_due_ms = now_ms;
		snprintf(ctx->backend_state, sizeof(ctx->backend_state),
			 "oam_discovery");
		zte_pond_log_event_prio(ctx, LOG_WARNING, "oam",
					"IEEE 802.3ah OAM lost_link_timer expired (5s silence), resetting OAM");
		return;
	}

	/*
	 * Zombie-O5 guard: if MPCP reports O5 for >= 15s without receiving a
	 * single OLT OAM frame (e.g. stale LLID after OLT eviction), trigger a
	 * rate-limited lossless EMAC soft-reset re-registration automatically.
	 */
	if (ctx->last_onu_state >= 5U && !ctx->oam_remote_seen &&
	    !ctx->service_ready && ctx->epon_o5_since_ms &&
	    now_ms >= ctx->epon_o5_since_ms + 15000ULL &&
	    now_ms >= ctx->next_epon_rereg_ms) {
#ifdef __linux__
		if (ctx->pon_fd >= 0) {
			struct zte_pon_config rcfg;

			memset(&rcfg, 0, sizeof(rcfg));
			rcfg.flags = ZTE_PON_CFG_F_REREGISTER;
			if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &rcfg) == 0) {
				ctx->epon_o5_since_ms = now_ms;
				ctx->next_epon_rereg_ms = now_ms + 30000ULL;
				zte_pond_log_event_prio(
					ctx, LOG_WARNING, "oam",
					"EPON O5 with 0 OLT OAM frames for 15s (stale LLID), triggered EMAC soft-reset re-registration");
				return;
			}
		}
#endif
		ctx->next_epon_rereg_ms = now_ms + 30000ULL;
	}

	if (!ctx->channel_available)
		return;

	/*
	 * Pure IEEE 802.3ah OLT under default "ctc" profile: if OLT stayed in
	 * 0x0050 steady state for >= 3s without offering CTC 0xfe TLV, complete
	 * discovery and bring service ready instead of stalling indefinitely.
	 */
	if (ctx->oam_remote_stable && !ctx->oam_discovery_complete &&
	    !ctx->oam_ctc_supported && ctx->oam_remote_stable_ms &&
	    now_ms >= ctx->oam_remote_stable_ms + 3000ULL) {
		ctx->oam_discovery_complete = true;
		ctx->oam_disc_done_ms = now_ms;
		epon_maybe_mark_service_ready(ctx, "ieee_fallback");
	}

	if (!ctx->oam_discovery_complete)
		return;

	/*
	 * MAC-auth / no-0x05 OLT fallback: allow 2s in explicit MAC-only mode,
	 * 3s when LOID is unset, or 5s when LOID is configured for CTC 0x05
	 * Auth Request to arrive before marking service ready.
	 */
	if (!ctx->service_ready &&
	    (ctx->auth_status == -1 || epon_auth_is_mac_only(ctx)) &&
	    ctx->oam_disc_done_ms) {
		uint64_t wait_ms = epon_auth_is_mac_only(ctx) ? 2000ULL :
				   (ctx->cfg.loid[0] ? 5000ULL : 3000ULL);

		if (now_ms >= ctx->oam_disc_done_ms + wait_ms)
			epon_maybe_mark_service_ready(
				ctx,
				epon_auth_is_mac_only(ctx) ? "mac_auth_mode" :
				(ctx->cfg.loid[0] ? "mac_auth_fallback" : "mac_auth"));
	}

	/* True 1-second IEEE 802.3ah safety keepalive when OLT is quiet */
	if (ctx->next_oam_keepalive_ms && now_ms >= ctx->next_oam_keepalive_ms) {
		oam_send_info_pdu(ctx, 0x0050U,
				  ctx->oam_peer_local_valid ? ctx->oam_peer_local : NULL,
				  0, 0);
		ctx->next_oam_keepalive_ms = now_ms + 1000ULL;
	}
}
