/* SPDX-License-Identifier: GPL-2.0-only */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "zte_fttrd.h"

/* ZX279201 0x050005 hardware OMCI Ethernet frame layout:
 * [0..5] DA | [6..11] SA | [12..13] 0x0701 | [14..15] gemport | [16..17] 0x88b5 | [18..65] 48B Baseline OMCI
 */
struct zx201_omci_frame {
	uint8_t da[6];
	uint8_t sa[6];
	uint16_t tpid_be;
	uint16_t gem_be;
	uint16_t etype_be;
	uint16_t tc_id_be;
	uint8_t msg_type;
	uint8_t dev_id;
	uint16_t me_class_be;
	uint16_t me_inst_be;
	uint8_t content[32];
	uint32_t trailer_len_be;
	uint32_t crc32_be;
} __attribute__((packed));

static uint32_t omci_crc32_mpeg2(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffU;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i] << 24;
		for (int b = 0; b < 8; b++)
			crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04c11db7U) : (crc << 1);
	}
	return crc;
}

int omci_olt_open(struct fttr_ctx *ctx)
{
	struct ifreq ifr;

	omci_olt_close(ctx);
	ctx->omci_sock = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
				htons(ETH_P_ALL));
	if (ctx->omci_sock < 0)
		return -errno;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "mini-olt");
	if (ioctl(ctx->omci_sock, SIOCGIFINDEX, &ifr) < 0) {
		omci_olt_close(ctx);
		return -ENODEV;
	}
	ctx->omci_ifindex = ifr.ifr_ifindex;

	if (ioctl(ctx->omci_sock, SIOCGIFHWADDR, &ifr) == 0)
		memcpy(ctx->host_mac, ifr.ifr_hwaddr.sa_data, 6);
	else {
		const uint8_t def_mac[6] = { 0x02, 0x00, 0x5a, 0x54, 0x45, 0x00 };
		memcpy(ctx->host_mac, def_mac, 6);
	}

	/* Ensure mini-olt netdev is UP so 0x0701 packets arrive */
	if (ioctl(ctx->omci_sock, SIOCGIFFLAGS, &ifr) == 0 && !(ifr.ifr_flags & IFF_UP)) {
		ifr.ifr_flags |= IFF_UP;
		(void)ioctl(ctx->omci_sock, SIOCSIFFLAGS, &ifr);
	}

	struct sockaddr_ll sll = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(ETH_P_ALL),
		.sll_ifindex = ctx->omci_ifindex,
	};
	if (bind(ctx->omci_sock, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		int err = -errno;
		omci_olt_close(ctx);
		return err;
	}
	return 0;
}

static int omci_send_pdu(struct fttr_ctx *ctx, uint16_t gem, uint8_t msg_type,
			 uint16_t me_class, uint16_t me_inst,
			 const uint8_t content[32])
{
	struct zx201_omci_frame f;
	static const uint8_t peer_mac[6] = { 0x02, 0x00, 0x5a, 0x54, 0x45, 0x01 };

	if (ctx->omci_sock < 0)
		return -EBADF;

	memset(&f, 0, sizeof(f));
	memcpy(f.da, peer_mac, 6);
	memcpy(f.sa, ctx->host_mac, 6);
	f.tpid_be = htons(0x0701U);
	f.gem_be = htons(gem);
	f.etype_be = htons(0x88b5U);
	f.tc_id_be = htons(++ctx->omci_tid_seq | 0x8000U);
	f.msg_type = msg_type; /* AR=1 | action */
	f.dev_id = 0x0aU;      /* ITU-T G.988 Baseline OMCI */
	f.me_class_be = htons(me_class);
	f.me_inst_be = htons(me_inst);
	if (content)
		memcpy(f.content, content, 32);
	f.trailer_len_be = htonl(0x00000028U);
	f.crc32_be = htonl(omci_crc32_mpeg2((const uint8_t *)&f.tc_id_be, 44));

	return send(ctx->omci_sock, &f, sizeof(f), 0) < 0 ? -errno : 0;
}

int omci_olt_provision_onu(struct fttr_ctx *ctx, struct fttr_onu *onu)
{
	uint8_t c[32];

	/* 1. MIB Reset (ME 2, action 22 = 0x56 with AR=1) */
	memset(c, 0, sizeof(c));
	(void)omci_send_pdu(ctx, onu->omci_gem, 0x56U, 2U, 0U, c);

	/* 2. Bind T-CONT (ME 262, Set = 0x48) -> Alloc-ID = 0x100 + onu_id */
	memset(c, 0, sizeof(c));
	c[0] = 0xc0U; /* attr mask: Alloc-ID */
	c[2] = (uint8_t)(onu->alloc_id >> 8);
	c[3] = (uint8_t)onu->alloc_id;
	(void)omci_send_pdu(ctx, onu->omci_gem, 0x48U, 262U, 0x8001U, c);

	/* 3. Create GEM Port Network CTP (ME 268, Create = 0x44) -> data_gem */
	memset(c, 0, sizeof(c));
	c[0] = (uint8_t)(onu->data_gem >> 8);
	c[1] = (uint8_t)onu->data_gem;
	c[2] = 0x80U;
	c[3] = 0x01U; /* T-CONT ptr */
	c[4] = 0x03U; /* Bidirectional */
	(void)omci_send_pdu(ctx, onu->omci_gem, 0x44U, 268U, onu->data_gem, c);

	/* 4. Create MAC Bridge Service Profile (ME 45) & GEM Interworking TP (ME 266) */
	memset(c, 0, sizeof(c));
	(void)omci_send_pdu(ctx, onu->omci_gem, 0x44U, 45U, 1U, c);
	c[0] = (uint8_t)(onu->data_gem >> 8);
	c[1] = (uint8_t)onu->data_gem;
	(void)omci_send_pdu(ctx, onu->omci_gem, 0x44U, 266U, onu->data_gem, c);

	onu->uni_count = 4;
	for (int p = 0; p < FTTR_MAX_UNIS; p++) {
		onu->unis[p].link_up = (p == 0);
		onu->unis[p].speed_mbps = (p == 0) ? 2500U : 1000U;
		onu->unis[p].vlan_id = (p == 3 && ctx->cfg.iptv_vlan > 0) ?
				       ctx->cfg.iptv_vlan : 0U;
	}
	onu->state = ONU_STATE_OMCI_SYNCED;
	return 0;
}

int omci_olt_poll_onu_telemetry(struct fttr_ctx *ctx, struct fttr_onu *onu)
{
	uint8_t c[32] = {0};

	/* Get ONT2-G EquipmentID (ME 257, Get = 0x49, mask 0x4000) */
	c[0] = 0x40U;
	(void)omci_send_pdu(ctx, onu->omci_gem, 0x49U, 257U, 0U, c);

	/* Get ANI-G Optical Signal Level & Transmit Level (ME 263, mask 0x0280) */
	c[0] = 0x02U;
	c[1] = 0x80U;
	return omci_send_pdu(ctx, onu->omci_gem, 0x49U, 263U, 0x8001U, c);
}

void omci_olt_handle_rx(struct fttr_ctx *ctx)
{
	struct zx201_omci_frame f;
	int64_t mono_now = fttr_mono_sec();

	while (ctx->omci_sock >= 0) {
		ssize_t n = recv(ctx->omci_sock, &f, sizeof(f), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		/* Discard short non-OMCI frames (e.g. IPv6 RS/DAD on mini-olt)
		 * without prematurely breaking the socket drain loop.
		 */
		if ((size_t)n < sizeof(f))
			continue;
		if (ntohs(f.tpid_be) != 0x0701U || ntohs(f.etype_be) != 0x88b5U ||
		    f.dev_id != 0x0aU || ntohl(f.trailer_len_be) != 0x00000028U)
			continue;
		if (omci_crc32_mpeg2((const uint8_t *)&f.tc_id_be, 44) !=
		    ntohl(f.crc32_be))
			continue;

		uint16_t gem = ntohs(f.gem_be);
		if (gem >= FTTR_MAX_ONUS || !ctx->onus[gem].present)
			continue;

		struct fttr_onu *o = &ctx->onus[gem];
		o->last_seen_mono = mono_now;
		ctx->idle_ticks = 0;
		uint16_t me_class = ntohs(f.me_class_be);
		uint8_t action = f.msg_type & 0x1fU;

		if (action == 9U && me_class == 257U && f.content[0] == 0) {
			/* Parse clean ASCII EquipmentID (zero XSS / control chars) */
			char eq[21] = {0};
			for (int i = 0; i < 20; i++) {
				uint8_t ch = f.content[3 + i];
				eq[i] = (ch >= 0x20 && ch <= 0x7e) ? (char)ch : '\0';
			}
			if (eq[0])
				snprintf(o->model, sizeof(o->model), "%s", eq);
		} else if (action == 9U && me_class == 263U && f.content[0] == 0) {
			/* ITU-T G.988 9.2.1 ANI-G: 2s complement in 0.002 dBm units */
			int16_t rx_raw = (int16_t)(((uint16_t)f.content[3] << 8) | f.content[4]);
			int16_t tx_raw = (int16_t)(((uint16_t)f.content[5] << 8) | f.content[6]);
			o->onu_rx_dbm = (double)rx_raw * 0.002;
			o->onu_tx_dbm = (double)tx_raw * 0.002;
			o->state = ONU_STATE_OMCI_SYNCED;
		}
	}
}

void omci_olt_close(struct fttr_ctx *ctx)
{
	if (ctx->omci_sock >= 0) {
		close(ctx->omci_sock);
		ctx->omci_sock = -1;
	}
}
