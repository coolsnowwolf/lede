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

/* OMCI frame exchanged with the ZX279201 over the inner port, same layout as the
 * factory driver (fpp_convertDrvPkt2CpuPkt / fpp_convertCpuPkt2DrvPkt):
 * [0..5] DA | [6..11] SA | [12..13] 0x0701 | [14..15] gemport | [16..17] type |
 * [18..63] zero | [64..107] OMCI without its CRC
 *
 * The chip strips a fixed 64-byte header. A frame with the OMCI right after the
 * type field is dropped without any error counter moving. It also appends the
 * OMCI CRC downstream and checks it upstream (rsmcon_0 omci_crc_en0).
 */
struct zx201_omci_frame {
	uint8_t da[6];
	uint8_t sa[6];
	uint16_t tpid_be;
	uint16_t gem_be;
	uint16_t etype_be;
	uint8_t pad[46];
	uint16_t tc_id_be;
	uint8_t msg_type;
	uint8_t dev_id;
	uint16_t me_class_be;
	uint16_t me_inst_be;
	uint8_t content[32];
	uint32_t trailer_len_be;
} __attribute__((packed));

_Static_assert(sizeof(struct zx201_omci_frame) == 108, "OMCI frame layout");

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

	return send(ctx->omci_sock, &f, sizeof(f), 0) < 0 ? -errno : 0;
}

/* Baseline OMCI is stop-and-wait: one request per ONU is in flight and a lost
 * one is repeated with the same transaction ID. Sending the whole set blindly
 * works only with an ONU that answers within a few milliseconds.
 */
#define OMCI_ACT_CREATE		0x44U
#define OMCI_ACT_SET		0x48U
#define OMCI_ACT_MIB_UPLOAD	0x4dU
#define OMCI_ACT_MIB_UPLOAD_NEXT 0x4eU
#define OMCI_ACT_MIB_RESET	0x4fU
#define OMCI_TIMEOUT_MS		1000
#define OMCI_TIMEOUT_SLOW_MS	3000	/* MIB reset, and the upload snapshot */
#define OMCI_RESENDS		3U
#define OMCI_MAX_UPLOAD		4096U

#define OMCI_BRIDGE		1U	/* ME 45 */
#define OMCI_DEF_TCONT		0x8001U
#define OMCI_BP_ANI		0x0101U	/* ME 47 instances, freely chosen by the OLT */
#define OMCI_BP_UNI		0x2101U
#define OMCI_BP_VEIP		0xa101U

enum omci_prov_phase {
	OMCI_PROV_IDLE = 0,
	OMCI_PROV_RESET,
	OMCI_PROV_UPLOAD,
	OMCI_PROV_UPLOAD_NEXT,
	OMCI_PROV_CONFIG,
};

struct omci_req {
	uint8_t type;
	uint16_t me_class;
	uint16_t me_inst;
	uint8_t c[32];
	bool must;	/* the slave carries no traffic without it */
};

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

/* MAC bridge port (ME 47) with the factory OLT's defaults */
static void omci_bridge_port(struct omci_req *r, uint16_t inst, uint8_t port,
			     uint8_t tp_type, uint16_t tp_ptr)
{
	r->me_class = 47U;
	r->me_inst = inst;
	put16(&r->c[0], OMCI_BRIDGE);
	r->c[2] = port;
	r->c[3] = tp_type;
	put16(&r->c[4], tp_ptr);
	put16(&r->c[8], 1U);	/* path cost */
	r->c[10] = 1U;		/* spanning tree */
	r->c[11] = 1U;		/* LLC encapsulation */
}

/* Request number "step" of the service model the factory master builds for its
 * slaves: one transparent MAC bridge that joins every LAN port, the VEIP and
 * the GEM ports. There is no VLAN filter, so tagged frames pass as they are.
 * Returns false past the last step.
 */
static bool omci_cfg_step(const struct fttr_onu *onu, unsigned int step,
			  struct omci_req *r)
{
	/* Downstream-only GEMs shared by all ONUs, as used by fttr0 in the kernel:
	 * 0x0ffe carries broadcast and unknown unicast, 0x0ffd multicast.
	 */
	static const uint16_t shared_gem[] = { 0x0ffeU, 0x0ffdU };
	unsigned int n = 0;

	memset(r, 0, sizeof(*r));
	r->type = OMCI_ACT_CREATE;

	/* OLT-G: the equipment ID lets a ZWRT slave recognise a ZWRT master. The
	 * vendor stays the one a factory slave expects.
	 */
	if (step == n++) {
		r->type = OMCI_ACT_SET;
		r->me_class = 131U;
		r->c[0] = 0xc0U; /* vendor ID, equipment ID */
		memcpy(&r->c[2], "ZTEG", 4);
		memset(&r->c[6], ' ', 20);
		memcpy(&r->c[6], FTTR_OLT_EQUIPMENT_ID, sizeof(FTTR_OLT_EQUIPMENT_ID) - 1U);
		return true;
	}

	/* MAC bridge service profile. Unknown MACs must be flooded, not dropped */
	if (step == n++) {
		r->me_class = 45U;
		r->me_inst = OMCI_BRIDGE;
		r->c[0] = 1U; /* spanning tree */
		r->c[1] = 1U; /* learning */
		r->c[2] = 1U; /* LAN port to LAN port */
		put16(&r->c[3], 0xffffU); /* priority: never the root */
		put16(&r->c[5], 15U * 256U); /* max age, 1/256 s */
		put16(&r->c[7], 5U * 256U);  /* hello */
		put16(&r->c[9], 15U * 256U); /* forward delay */
		put16(&r->c[15], 300U); /* ageing, low half of 4 bytes */
		return true;
	}

	for (uint8_t i = 0; i < onu->omci_uni_cnt; i++) {
		if (step == n++) {
			omci_bridge_port(r, (uint16_t)(OMCI_BP_UNI + i), (uint8_t)(i + 1U),
					 1U, onu->omci_uni[i]);
			return true;
		}
		if (step == n++) {
			r->type = OMCI_ACT_SET; /* PPTP Ethernet UNI: unlock */
			r->me_class = 11U;
			r->me_inst = onu->omci_uni[i];
			r->c[0] = 0x08U;
			return true;
		}
	}
	if (onu->omci_has_veip) {
		if (step == n++) {
			omci_bridge_port(r, OMCI_BP_VEIP, 0x20U, 11U, onu->omci_veip);
			return true;
		}
		if (step == n++) {
			r->type = OMCI_ACT_SET; /* VEIP: unlock */
			r->me_class = 329U;
			r->me_inst = onu->omci_veip;
			r->c[0] = 0x80U;
			return true;
		}
	}

	/* T-CONT: Alloc-ID = 0x100 + onu_id */
	if (step == n++) {
		r->type = OMCI_ACT_SET;
		r->me_class = 262U;
		r->me_inst = onu->omci_tcont;
		r->c[0] = 0x80U;
		put16(&r->c[2], onu->alloc_id);
		r->must = true;
		return true;
	}

	/* GAL Ethernet profile: 1600-byte payload, the factory value */
	if (step == n++) {
		r->me_class = 272U;
		r->me_inst = OMCI_BRIDGE;
		put16(&r->c[0], 1600U);
		return true;
	}

	/* Unicast service: GEM port CTP -> interworking TP -> bridge port */
	if (step == n++) {
		r->me_class = 268U;
		r->me_inst = onu->data_gem;
		put16(&r->c[0], onu->data_gem);
		put16(&r->c[2], onu->omci_tcont);
		r->c[4] = 3U; /* bidirectional */
		put16(&r->c[5], onu->omci_us_queue);
		put16(&r->c[9], onu->omci_ds_queue);
		r->must = true;
		return true;
	}
	if (step == n++) {
		r->me_class = 266U;
		r->me_inst = onu->data_gem;
		put16(&r->c[0], onu->data_gem);
		r->c[2] = 1U; /* MAC-bridged LAN */
		put16(&r->c[3], OMCI_BRIDGE);
		put16(&r->c[7], OMCI_BRIDGE);
		r->must = true;
		return true;
	}
	if (step == n++) {
		omci_bridge_port(r, OMCI_BP_ANI, 0x40U, 5U, onu->data_gem);
		return true;
	}

	/* Shared GEMs with their multicast interworking TPs. Without them the
	 * slave drops every ARP, DHCP and IPv6 ND frame the master broadcasts.
	 */
	for (unsigned int i = 0; i < sizeof(shared_gem) / sizeof(shared_gem[0]); i++) {
		if (step == n++) {
			r->me_class = 268U;
			r->me_inst = shared_gem[i];
			put16(&r->c[0], shared_gem[i]);
			r->c[4] = 2U; /* ANI-to-UNI, no T-CONT */
			put16(&r->c[9], onu->omci_ds_queue);
			r->must = true;
			return true;
		}
		if (step == n++) {
			r->me_class = 281U;
			r->me_inst = shared_gem[i];
			put16(&r->c[0], shared_gem[i]);
			r->c[2] = 1U;
			put16(&r->c[3], OMCI_BRIDGE);
			put16(&r->c[7], OMCI_BRIDGE);
			r->must = true;
			return true;
		}
		if (step == n++) {
			omci_bridge_port(r, (uint16_t)(OMCI_BP_ANI + 1U + i),
					 (uint8_t)(0x41U + i), 6U, shared_gem[i]);
			return true;
		}
	}
	return false;
}

/* Request for the current phase; false when provisioning is complete */
static bool omci_prov_req(const struct fttr_onu *onu, struct omci_req *r)
{
	memset(r, 0, sizeof(*r));
	r->me_class = 2U; /* ONU data */
	switch (onu->prov_phase) {
	case OMCI_PROV_RESET:
		r->type = OMCI_ACT_MIB_RESET;
		return true;
	case OMCI_PROV_UPLOAD:
		r->type = OMCI_ACT_MIB_UPLOAD;
		return true;
	case OMCI_PROV_UPLOAD_NEXT:
		r->type = OMCI_ACT_MIB_UPLOAD_NEXT;
		put16(&r->c[0], onu->prov_step);
		return true;
	case OMCI_PROV_CONFIG:
		return omci_cfg_step(onu, onu->prov_step, r);
	default:
		return false;
	}
}

static void omci_prov_send(struct fttr_ctx *ctx, struct fttr_onu *onu, bool resend)
{
	struct omci_req r;
	uint16_t seq = ctx->omci_tid_seq;

	if (!omci_prov_req(onu, &r)) {
		bool ok = onu->prov_phase == OMCI_PROV_CONFIG && !onu->prov_failed;

		onu->prov_phase = OMCI_PROV_IDLE;
		if (ok && onu->state == ONU_STATE_O5_OPERATION) {
			onu->state = ONU_STATE_OMCI_SYNCED;
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s provisioned over OMCI (uni=%u veip=%d tcont=0x%x)\n",
				onu->onu_id, onu->sn, onu->omci_uni_cnt,
				onu->omci_has_veip, onu->omci_tcont);
		}
		return;
	}

	if (resend) {
		/* Same transaction ID, so a slow ONU cannot answer twice */
		ctx->omci_tid_seq = (uint16_t)(onu->prov_tid - 1U);
		(void)omci_send_pdu(ctx, onu->omci_gem, r.type, r.me_class, r.me_inst, r.c);
		ctx->omci_tid_seq = seq;
	} else {
		(void)omci_send_pdu(ctx, onu->omci_gem, r.type, r.me_class, r.me_inst, r.c);
		onu->prov_tid = (uint16_t)(ctx->omci_tid_seq | 0x8000U);
		onu->prov_resends = 0U;
	}
	onu->prov_sent_ms = fttr_mono_ms();
	onu->provision_mono = fttr_mono_sec();
}

static void omci_prov_enter(struct fttr_ctx *ctx, struct fttr_onu *onu, uint8_t phase)
{
	onu->prov_phase = phase;
	onu->prov_step = 0U;
	omci_prov_send(ctx, onu, false);
}

int omci_olt_provision_onu(struct fttr_ctx *ctx, struct fttr_onu *onu)
{
	if (onu->prov_tries < 255U)
		onu->prov_tries++;
	onu->prov_failed = false;
	onu->mib_counts = false;
	onu->telemetry_turn = 0U;
	onu->omci_uni_cnt = 0U;
	onu->omci_has_veip = false;
	onu->omci_tcont = OMCI_DEF_TCONT;
	onu->omci_tcont_seen = false;
	onu->omci_us_queue = 0U;
	onu->omci_ds_queue = 0U;

	onu->uni_count = 0U;
	memset(onu->unis, 0, sizeof(onu->unis));
	omci_prov_enter(ctx, onu, OMCI_PROV_RESET);
	return 0;
}

static void omci_init_unis_from_mib(struct fttr_ctx *ctx, struct fttr_onu *onu)
{
	uint8_t cnt = onu->omci_uni_cnt;

	if (cnt > FTTR_MAX_UNIS)
		cnt = FTTR_MAX_UNIS;
	if (cnt == 0U)
		cnt = 2U; /* conservative 2x1G fallback when MIB upload yielded no ME 11 */
	onu->uni_count = cnt;
	for (uint8_t p = 0U; p < cnt; p++) {
		onu->unis[p].link_up = false;
		onu->unis[p].speed_mbps = 0U;
		onu->unis[p].max_speed_mbps = 1000U;
		onu->unis[p].vlan_id = (p == 3U && ctx->cfg.iptv_vlan > 0) ?
				       ctx->cfg.iptv_vlan : 0U;
	}
}

/* Note what the slave consists of. Instances come from its own MIB because
 * they differ between products.
 */
static void omci_prov_learn(struct fttr_onu *onu, const uint8_t c[32])
{
	uint16_t me_class = get16(&c[0]);
	uint16_t inst = get16(&c[2]);
	uint16_t mask = get16(&c[4]);

	switch (me_class) {
	case 11U: /* PPTP Ethernet UNI */
		for (uint8_t i = 0; i < onu->omci_uni_cnt; i++)
			if (onu->omci_uni[i] == inst)
				return;
		if (onu->omci_uni_cnt < FTTR_OMCI_MAX_UNIS)
			onu->omci_uni[onu->omci_uni_cnt++] = inst;
		break;
	case 329U: /* VEIP */
		if (!onu->omci_has_veip || inst < onu->omci_veip)
			onu->omci_veip = inst;
		onu->omci_has_veip = true;
		break;
	case 262U: /* T-CONT */
		if (!onu->omci_tcont_seen || inst < onu->omci_tcont)
			onu->omci_tcont = inst;
		onu->omci_tcont_seen = true;
		break;
	case 277U: { /* priority queue: attributes 1-5 precede the related port */
		static const uint8_t len[5] = { 1U, 2U, 2U, 2U, 2U };
		size_t off = 6U;

		if (!(inst & 0x8000U)) {
			if (!onu->omci_ds_queue)
				onu->omci_ds_queue = inst;
			break;
		}
		if (!(mask & 0x0400U))
			break;
		for (unsigned int a = 0; a < 5U; a++)
			if (mask & (0x8000U >> a))
				off += len[a];
		/* Queue of the lowest T-CONT, whatever order the slave uploads in */
		if (!onu->omci_us_queue || get16(&c[off]) < onu->omci_usq_tcont) {
			onu->omci_us_queue = inst;
			onu->omci_usq_tcont = get16(&c[off]);
		}
		break;
	}
	default:
		break;
	}
}

static void omci_prov_reply(struct fttr_ctx *ctx, struct fttr_onu *onu,
			    const struct zx201_omci_frame *f)
{
	struct omci_req r;

	if (onu->prov_phase == OMCI_PROV_IDLE || ntohs(f->tc_id_be) != onu->prov_tid ||
	    !omci_prov_req(onu, &r) || ((f->msg_type ^ r.type) & 0x1fU) != 0U ||
	    ntohs(f->me_class_be) != r.me_class || ntohs(f->me_inst_be) != r.me_inst)
		return;

	switch (onu->prov_phase) {
	case OMCI_PROV_RESET:
		if (f->content[0] != 0U)
			fprintf(stderr, "zte-fttrd: onu=%u MIB reset result %u\n",
				onu->onu_id, f->content[0]);
		omci_prov_enter(ctx, onu, OMCI_PROV_UPLOAD);
		return;
	case OMCI_PROV_UPLOAD:
		onu->prov_total = get16(&f->content[0]);
		if (onu->prov_total > OMCI_MAX_UPLOAD)
			onu->prov_total = OMCI_MAX_UPLOAD;
		if (!onu->prov_total)
			omci_init_unis_from_mib(ctx, onu);
		omci_prov_enter(ctx, onu, onu->prov_total ? OMCI_PROV_UPLOAD_NEXT :
							    OMCI_PROV_CONFIG);
		return;
	case OMCI_PROV_UPLOAD_NEXT:
		omci_prov_learn(onu, f->content);
		if (onu->prov_step + 1U >= onu->prov_total) {
			omci_init_unis_from_mib(ctx, onu);
			omci_prov_enter(ctx, onu, OMCI_PROV_CONFIG);
			return;
		}
		break;
	default:
		/* 7 = the ME already existed */
		if (f->content[0] != 0U && f->content[0] != 7U) {
			fprintf(stderr, "zte-fttrd: onu=%u rejected ME %u inst 0x%x: result %u%s\n",
				onu->onu_id, r.me_class, r.me_inst, f->content[0],
				r.must ? "" : " (optional)");
			if (r.must)
				onu->prov_failed = true;
		}
		break;
	}
	onu->prov_step++;
	omci_prov_send(ctx, onu, false);
}

bool omci_olt_provision_tick(struct fttr_ctx *ctx)
{
	int64_t now = fttr_mono_ms();
	bool pending = false;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		bool slow = o->prov_phase == OMCI_PROV_RESET ||
			    o->prov_phase == OMCI_PROV_UPLOAD;

		if (o->prov_phase == OMCI_PROV_IDLE)
			continue;
		if (!o->present || !o->online) {
			o->prov_phase = OMCI_PROV_IDLE;
			continue;
		}
		if (now - o->prov_sent_ms < (slow ? OMCI_TIMEOUT_SLOW_MS : OMCI_TIMEOUT_MS)) {
			pending = true;
			continue;
		}
		if (o->prov_resends < OMCI_RESENDS) {
			uint8_t sent = o->prov_resends;

			omci_prov_send(ctx, o, true);
			o->prov_resends = (uint8_t)(sent + 1U);
			pending = true;
			continue;
		}
		/* The upload only refines the model; go on with the defaults */
		if (o->prov_phase == OMCI_PROV_UPLOAD || o->prov_phase == OMCI_PROV_UPLOAD_NEXT) {
			fprintf(stderr, "zte-fttrd: onu=%u MIB upload stopped at %u/%u\n",
				o->onu_id, o->prov_step, o->prov_total);
			omci_init_unis_from_mib(ctx, o);
			omci_prov_enter(ctx, o, OMCI_PROV_CONFIG);
			pending = true;
			continue;
		}
		fprintf(stderr, "zte-fttrd: onu=%u SN=%s OMCI timeout in phase %u step %u\n",
			o->onu_id, o->sn, o->prov_phase, o->prov_step);
		o->prov_phase = OMCI_PROV_IDLE;
	}
	return pending;
}

int omci_olt_poll_onu_telemetry(struct fttr_ctx *ctx, struct fttr_onu *onu)
{
	uint8_t c[32] = {0};
	uint8_t turn;

	if (onu->prov_phase != OMCI_PROV_IDLE)
		return -EAGAIN;

	/* One request at a time. ONU data (ME 2) reports the MIB data sync */
	turn = onu->telemetry_turn++;
	if (turn & 1U) {
		c[0] = 0x80U;
		return omci_send_pdu(ctx, onu->omci_gem, 0x49U, 2U, 0U, c);
	}
	uint8_t even_idx = (uint8_t)(turn >> 1);
	bool need_model = (!onu->model[0] || strcmp(onu->model, "ZTE-FTTR-ONU") == 0);
	if ((even_idx % 16U) == 0U || (need_model && (even_idx % 4U) == 0U)) {
		/* ONT2-G Equipment ID (ME 257, Attr 1 = mask 0x8000, 20 bytes ASCII) */
		c[0] = 0x80U;
		return omci_send_pdu(ctx, onu->omci_gem, 0x49U, 257U, 0U, c);
	}
	if (onu->omci_uni_cnt > 0U && (even_idx & 1U)) {
		/* PPTP Ethernet UNI (ME 11): Sensed Type (0x4000) | Oper State (0x0400) | Config Ind (0x0200) */
		uint8_t ucnt = (onu->omci_uni_cnt > FTTR_MAX_UNIS) ? FTTR_MAX_UNIS : onu->omci_uni_cnt;
		uint8_t uidx = (uint8_t)((even_idx >> 1) % ucnt);
		c[0] = 0x46U;
		c[1] = 0x00U;
		return omci_send_pdu(ctx, onu->omci_gem, 0x49U, 11U, onu->omci_uni[uidx], c);
	}
	/* ANI-G optical signal level and transmit optical level: attributes 10
	 * and 14 of ME 263, mask 0x0044
	 */
	c[0] = 0x00U;
	c[1] = 0x44U;
	return omci_send_pdu(ctx, onu->omci_gem, 0x49U, 263U, 0x8001U, c);
}

/* The sync counter is 0 only in a MIB that nobody has configured: the ONU lost
 * its service model, for example because its OMCI stack restarted, while the
 * PLOAM state stayed O5.
 */
static void omci_audit(struct fttr_ctx *ctx, struct fttr_onu *onu, uint8_t sync)
{
	if (onu->prov_phase != OMCI_PROV_IDLE || onu->state != ONU_STATE_OMCI_SYNCED)
		return;
	if (sync) {
		onu->mib_counts = true;
		return;
	}
	if (onu->mib_counts)
		onu->prov_tries = 0U;
	else if (onu->prov_tries >= FTTR_OMCI_MAX_TRIES)
		return; /* an ONU that never counts */
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s lost its MIB, provisioning again\n",
		onu->onu_id, onu->sn);
	onu->state = ONU_STATE_O5_OPERATION;
	(void)omci_olt_provision_onu(ctx, onu);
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
		/* The chip fills in DA, SA and type itself, so do not match them.
		 * AR or a clear AK would be our own request, not a response.
		 */
		if (ntohs(f.tpid_be) != 0x0701U || f.dev_id != 0x0aU ||
		    ntohl(f.trailer_len_be) != 0x00000028U ||
		    (f.msg_type & 0x60U) != 0x20U)
			continue;

		uint16_t gem = ntohs(f.gem_be);
		if (gem >= FTTR_MAX_ONUS || !ctx->onus[gem].present)
			continue;

		struct fttr_onu *o = &ctx->onus[gem];
		o->last_seen_mono = mono_now;
		ctx->idle_ticks = 0;
		uint16_t me_class = ntohs(f.me_class_be);
		uint8_t action = f.msg_type & 0x1fU;

		if (action == 9U && me_class == 257U && f.content[0] == 0 &&
		    f.content[1] == 0x80U && f.content[2] == 0x00U) {
			/* Parse clean ASCII EquipmentID (Attr 1, 20 bytes, trim spaces) */
			char eq[21] = {0};
			int len = 0;
			for (int i = 0; i < 20; i++) {
				uint8_t ch = f.content[3 + i];
				if (ch == '\0')
					break;
				if (ch >= 0x20 && ch <= 0x7e)
					eq[len++] = (char)ch;
			}
			while (len > 0 && eq[len - 1] == ' ')
				eq[--len] = '\0';
			const char *p = eq;
			while (*p == ' ')
				p++;
			if (*p)
				snprintf(o->model, sizeof(o->model), "%s", p);
		} else if (action == 9U && me_class == 11U && f.content[0] == 0 &&
			   f.content[1] == 0x46U && f.content[2] == 0x00U) {
			/* PPTP Ethernet UNI (G.988 9.5.1): Sensed Type, Oper State, Config Ind */
			uint16_t inst = ntohs(f.me_inst_be);
			uint8_t ucnt = (o->omci_uni_cnt > FTTR_MAX_UNIS) ? FTTR_MAX_UNIS : o->omci_uni_cnt;
			for (uint8_t p = 0U; p < ucnt; p++) {
				if (o->omci_uni[p] != inst)
					continue;
				uint8_t sensed = f.content[3];
				uint8_t oper = f.content[4];
				uint8_t cfg = f.content[5];
				uint32_t link_spd = 0U;
				uint32_t max_spd = 1000U;
				switch (cfg) {
				case 0x01U: case 0x11U: link_spd = 10U; break;
				case 0x02U: case 0x12U: link_spd = 100U; break;
				case 0x03U: case 0x13U: link_spd = 1000U; break;
				case 0x04U: link_spd = 10000U; break;
				case 0x05U: link_spd = 2500U; break;
				case 0x06U: link_spd = 5000U; break;
				default: link_spd = 0U; break;
				}
				switch (sensed) {
				case 0x18U: max_spd = 100U; break;
				case 0x2fU: max_spd = 1000U; break;
				case 0x31U: max_spd = 10000U; break;
				case 0x32U: max_spd = 2500U; break;
				case 0x33U: max_spd = 5000U; break;
				case 0x35U: max_spd = (link_spd > 2500U) ? link_spd : 2500U; break;
				default: max_spd = 1000U; break;
				}
				if (link_spd > max_spd)
					max_spd = link_spd;
				o->unis[p].link_up = (oper == 0U);
				o->unis[p].speed_mbps = (oper == 0U) ? link_spd : 0U;
				o->unis[p].max_speed_mbps = max_spd;
				if ((uint8_t)(p + 1U) > o->uni_count)
					o->uni_count = (uint8_t)(p + 1U);
				break;
			}
		} else if (action == 9U && me_class == 263U && f.content[0] == 0 &&
			   f.content[1] == 0x00U && f.content[2] == 0x44U) {
			/* ITU-T G.988 9.2.1 ANI-G: 2s complement in 0.002 dB units,
			 * referenced to 1 mW. Kept as sent; omci_olt_optical_apply()
			 * corrects the vendors that reference 1 uW.
			 */
			int16_t rx_raw = (int16_t)(((uint16_t)f.content[3] << 8) | f.content[4]);
			int16_t tx_raw = (int16_t)(((uint16_t)f.content[5] << 8) | f.content[6]);

			o->onu_rx_raw_dbm = (double)rx_raw * 0.002;
			o->onu_tx_raw_dbm = (double)tx_raw * 0.002;
			omci_olt_optical_apply(ctx, o);
		}

		omci_prov_reply(ctx, o, &f);
		if (action == 9U && me_class == 2U && f.content[0] == 0)
			omci_audit(ctx, o, f.content[3]);
	}
}

/* GPON SN vendor IDs whose ANI-G optical signal level and transmit optical
 * level are referenced to 1 uW instead of 1 mW, so both read 30 dB high (a
 * YHTC ONU sent rx 13.616 / tx 32.718 while its own page showed -16.38 dBm).
 */
static const char omci_olt_dbuw_vendors[][4] = {
	{ 'Y', 'H', 'T', 'C' },
};

static bool omci_olt_dbuw_vendor(const struct fttr_onu *onu)
{
	for (size_t i = 0; i < sizeof(omci_olt_dbuw_vendors) / sizeof(omci_olt_dbuw_vendors[0]); i++) {
		if (!memcmp(onu->raw_sn, omci_olt_dbuw_vendors[i], 4))
			return true;
	}
	return false;
}

/* onu_rx/tx_dbm from the levels last received, under the current
 * onu_optical_fix: called on every ANI-G reply and on reload, so switching
 * it shows at once. Only listed vendors, and only with a level no GPON ONU
 * can have in dBm: none transmits above +7 dBm, and receivers overload
 * above -8 dBm, so tx past +15 or rx past +10 can only be dBuW. Other
 * ONUs are shown as they report, however odd.
 */
void omci_olt_optical_apply(const struct fttr_ctx *ctx, struct fttr_onu *onu)
{
	double rx = onu->onu_rx_raw_dbm;
	double tx = onu->onu_tx_raw_dbm;

	onu->onu_optical_fixed = ctx->cfg.onu_optical_fix && omci_olt_dbuw_vendor(onu) &&
				 (tx > 15.0 || rx > 10.0);
	if (onu->onu_optical_fixed) {
		rx -= 30.0;
		tx -= 30.0;
	}
	onu->onu_rx_dbm = rx;
	onu->onu_tx_dbm = tx;
}

void omci_olt_close(struct fttr_ctx *ctx)
{
	if (ctx->omci_sock >= 0) {
		close(ctx->omci_sock);
		ctx->omci_sock = -1;
	}
}
