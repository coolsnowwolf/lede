/* SPDX-License-Identifier: GPL-2.0-only */
#include "zte_pond.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

/* OMCI Actions (ITU-T G.988 Table 11.2.2-1) */
#define OMCI_ACT_CREATE			4U
#define OMCI_ACT_DELETE			6U
#define OMCI_ACT_SET			8U
#define OMCI_ACT_GET			9U
#define OMCI_ACT_GET_ALL_ALARMS		11U
#define OMCI_ACT_GET_ALL_ALARMS_NEXT	12U
#define OMCI_ACT_MIB_UPLOAD		13U
#define OMCI_ACT_MIB_UPLOAD_NEXT	14U
#define OMCI_ACT_MIB_RESET		15U
#define OMCI_ACT_AVC			17U
#define OMCI_ACT_TEST			18U
#define OMCI_ACT_SYNC_TIME		24U
#define OMCI_ACT_REBOOT			25U
#define OMCI_ACT_GET_NEXT		26U
#define OMCI_ACT_TEST_RESULT		27U
#define OMCI_ACT_GET_CURRENT_DATA	28U
#define OMCI_ACT_SET_TABLE		29U

/* OMCI Result Codes */
#define OMCI_RES_SUCCESS		0x00U
#define OMCI_RES_PROC_ERROR		0x01U
#define OMCI_RES_NOT_SUPPORTED		0x02U
#define OMCI_RES_PARAM_ERROR		0x03U
#define OMCI_RES_UNKNOWN_ME		0x04U
#define OMCI_RES_UNKNOWN_INST		0x05U
#define OMCI_RES_INST_EXISTS		0x07U
#define OMCI_RES_ATTR_FAILED		0x09U

enum me_origin {
	ORIGIN_ONU = 0,
	ORIGIN_OLT = 1,
};

enum create_src {
	CREATE_NONE = 0,
	CREATE_REQ  = 1,
	CREATE_OPT  = 2,
};

struct attr_spec {
	uint8_t index;
	uint8_t length;
	bool writable;
	bool is_table;
	bool upload;
	enum create_src create;
	uint8_t create_offset;
	uint8_t def_val[4];
	uint8_t def_len;
};

struct me_spec {
	uint16_t class_id;
	enum me_origin origin;
	uint32_t actions;
	struct attr_spec attrs[ZTE_MAX_ATTRS + 1];
};

#define ACT_BIT(a)	(1U << (a))
#define ACTS_GET	ACT_BIT(OMCI_ACT_GET)
#define ACTS_ONU_RW	(ACT_BIT(OMCI_ACT_GET) | ACT_BIT(OMCI_ACT_SET))
#define ACTS_OLT_RW	(ACT_BIT(OMCI_ACT_CREATE) | ACT_BIT(OMCI_ACT_DELETE) | \
			 ACT_BIT(OMCI_ACT_GET) | ACT_BIT(OMCI_ACT_SET))
#define ACTS_OLT_TBL	(ACTS_OLT_RW | ACT_BIT(OMCI_ACT_GET_NEXT) | ACT_BIT(OMCI_ACT_SET_TABLE))
#define ACTS_PM		(ACTS_OLT_RW | ACT_BIT(OMCI_ACT_GET_CURRENT_DATA))

#define A_RO(i, l)		{ (i), (l), false, false, true,  CREATE_NONE, 0, {0}, 0 }
#define A_RW(i, l)		{ (i), (l), true,  false, true,  CREATE_NONE, 0, {0}, 0 }
#define A_RW_REQ(i, l, off)	{ (i), (l), true,  false, true,  CREATE_REQ, (off), {0}, 0 }
#define A_RO_REQ(i, l, off)	{ (i), (l), false, false, true,  CREATE_REQ, (off), {0}, 0 }
#define A_RW_OPT(i, l, off)	{ (i), (l), true,  false, true,  CREATE_OPT, (off), {0}, 0 }
#define A_RO_DEF2(i, b0, b1)	{ (i), 2,   false, false, true,  CREATE_NONE, 0, {(b0),(b1),0,0}, 2 }
#define A_RW_DEF2(i, b0, b1)	{ (i), 2,   true,  false, true,  CREATE_NONE, 0, {(b0),(b1),0,0}, 2 }
#define A_RO_DEF1(i, b0)	{ (i), 1,   false, false, true,  CREATE_NONE, 0, {(b0),0,0,0}, 1 }
#define A_RW_DEF1(i, b0)	{ (i), 1,   true,  false, true,  CREATE_NONE, 0, {(b0),0,0,0}, 1 }
#define A_RO_RT(i, l)		{ (i), (l), false, false, false, CREATE_NONE, 0, {0}, 0 }
#define A_TBL_RO(i, rlen)	{ (i), (rlen), false, true, false, CREATE_NONE, 0, {0}, 0 }
#define A_TBL_RW(i, rlen)	{ (i), (rlen), true,  true, false, CREATE_NONE, 0, {0}, 0 }
#define A_END			{ 0, 0, false, false, false, CREATE_NONE, 0, {0}, 0 }

static const struct me_spec g_me_specs[] = {
	{ 2, ORIGIN_ONU,
	  ACTS_ONU_RW | ACT_BIT(OMCI_ACT_MIB_UPLOAD) | ACT_BIT(OMCI_ACT_MIB_UPLOAD_NEXT) |
	  ACT_BIT(OMCI_ACT_MIB_RESET) | ACT_BIT(OMCI_ACT_GET_ALL_ALARMS) |
	  ACT_BIT(OMCI_ACT_GET_ALL_ALARMS_NEXT),
	  { A_RW(1, 1), A_END } },
	{ 5, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RO(1,1), A_RW(2,1), A_RW(3,1), A_RW(4,20), A_RO(5,20),
	    A_RW(6,1), A_RW(7,1), A_RW(8,1), A_RW(9,1), A_END } },
	{ 6, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RO(1,1), A_RO(2,1), A_RO(3,8), A_RO(4,14), A_RO(5,4), A_RW(6,1),
	    A_RO(7,1), A_RO(8,1), A_RO(9,20), A_RW(10,1), A_RO(11,1), A_RO(12,1),
	    A_RO(13,1), A_RW(14,4), A_END } },
	{ 7, ORIGIN_ONU, ACTS_GET | ACT_BIT(OMCI_ACT_REBOOT),
	  { A_RO(1,14), A_RO(2,1), A_RO(3,1), A_RO(4,1), A_END } },
	{ 11, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,1), A_RO(2,1), A_RW(3,1), A_RW(4,1), A_RW(5,1), A_RO(6,1),
	    A_RO(7,1), A_RW_DEF2(8,0x05,0xee), A_RW(9,1), A_RW(10,2), A_RW(11,1),
	    A_RW(12,1), A_RW(13,1), A_RW(14,1), A_RW(15,1), A_END } },
	{ 24, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4),
	    A_RO_RT(11,4), A_RO_RT(12,4), A_RO_RT(13,4), A_RO_RT(14,4),
	    A_RO_RT(15,4), A_RO_RT(16,4), A_END } },
	{ 45, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,1,0), A_RW_REQ(2,1,1), A_RW_REQ(3,1,2), A_RW_REQ(4,2,3),
	    A_RW_REQ(5,2,5), A_RW_REQ(6,2,7), A_RW_REQ(7,2,9), A_RW_REQ(8,1,11),
	    A_RW_REQ(9,1,12), A_RW_OPT(10,4,13), A_END } },
	{ 46, ORIGIN_ONU, ACTS_GET,
	  { A_RO_RT(1,6), A_RO_RT(2,2), A_RO_RT(3,8), A_RO_RT(4,4),
	    A_RO_RT(5,1), A_RO_RT(6,2), A_RO_RT(7,2), A_RO_RT(8,2), A_END } },
	{ 47, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,2,0), A_RW_REQ(2,1,2), A_RW_REQ(3,1,3), A_RW_REQ(4,2,4),
	    A_RW_REQ(5,2,6), A_RW_REQ(6,2,8), A_RW_REQ(7,1,10), A_RW_REQ(8,1,11),
	    A_RW_REQ(9,1,12), A_RO(10,6), A_RW_DEF2(11,0xff,0xff),
	    A_RW_DEF2(12,0xff,0xff), A_RW_OPT(13,1,13), A_RW_DEF1(14,0), A_END } },
	{ 48, ORIGIN_ONU, ACTS_GET,
	  { A_RO_RT(1,24), A_RO_DEF1(2,4), A_END } },
	{ 49, ORIGIN_ONU, ACTS_ONU_RW | ACT_BIT(OMCI_ACT_GET_NEXT) | ACT_BIT(OMCI_ACT_SET_TABLE),
	  { A_TBL_RW(1,8), A_END } },
	{ 50, ORIGIN_ONU, ACTS_GET | ACT_BIT(OMCI_ACT_GET_NEXT),
	  { A_TBL_RO(1,8), A_END } },
	{ 51, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_END } },
	{ 52, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4),
	    A_RO_RT(5,4), A_RO_RT(6,4), A_RO_RT(7,4), A_END } },
	{ 79, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,1), A_RW(2,1), A_RW(3,1), A_RW(4,1), A_RW(5,1),
	    A_RW(6,1), A_RW(7,1), A_RW(8,1), A_RW(9,1), A_RW(10,1), A_END } },
	{ 84, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,24,0), A_RW_REQ(2,1,24), A_RW_REQ(3,1,25), A_END } },
	{ 89, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_END } },
	{ 130, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,2,0), A_RW_REQ(2,2,2), A_RW_REQ(3,2,4), A_RW_REQ(4,2,6),
	    A_RW_REQ(5,2,8), A_RW_REQ(6,2,10), A_RW_REQ(7,2,12), A_RW_REQ(8,2,14),
	    A_RW_REQ(9,2,16), A_RW_REQ(10,1,18), A_RW(11,24), A_RW_REQ(12,1,19),
	    A_RW_OPT(13,1,20), A_END } },
	{ 131, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,4), A_RW(2,20), A_RW(3,14), A_RW(4,14), A_END } },
	{ 133, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,2), A_RW(2,2), A_RW(4,2), A_RW(5,2), A_RW(6,2), A_RW(7,2),
	    A_RW(8,2), A_RW(9,2), A_RW(10,2), A_RW(11,2), A_RO(12,1), A_END } },
	{ 134, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,1), A_RO(2,6), A_RW(3,25), A_RW(4,4), A_RW(5,4), A_RW(6,4),
	    A_RW(7,4), A_RW(8,4), A_RO(9,4), A_RO(10,4), A_RO(11,4), A_RO(12,4),
	    A_RO(13,4), A_END } },
	{ 171, ORIGIN_OLT, ACTS_OLT_TBL,
	  { A_RW_REQ(1,1,0), A_RO_DEF2(2,0x00,0x40), A_RW_DEF2(3,0x81,0x00),
	    A_RW_DEF2(4,0x81,0x00), A_RW(5,1), A_TBL_RW(6,16), A_RW_REQ(7,2,1),
	    A_RW(8,24), A_END } },
	{ 247, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_OPT(1,2,0), A_RW_OPT(2,2,2), A_END } },
	{ 256, ORIGIN_ONU,
	  ACTS_ONU_RW | ACT_BIT(OMCI_ACT_SYNC_TIME) | ACT_BIT(OMCI_ACT_REBOOT) | ACT_BIT(OMCI_ACT_TEST),
	  { A_RO(1,4), A_RO(2,14), A_RO(3,8), A_RO(4,1), A_RO(5,1), A_RW(6,1),
	    A_RW(7,1), A_RO(8,1), A_RO(9,1), A_RO(10,24), A_RO(11,12),
	    A_RW(12,1), A_RO(13,2), A_END } },
	{ 257, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RO(1,20), A_RO(2,1), A_RO(3,2), A_RO(4,1), A_RW(5,1), A_RO(6,2),
	    A_RO(7,1), A_RO(8,1), A_RO(9,2), A_RO(10,4), A_RO(11,2), A_RW(12,1),
	    A_RO(13,2), A_RW(14,2), A_END } },
	{ 262, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW_DEF2(1,0xff,0xff), A_RO_DEF1(2,1), A_RW(3,1), A_END } },
	{ 263, ORIGIN_ONU, ACTS_ONU_RW | ACT_BIT(OMCI_ACT_TEST),
	  { A_RO(1,1), A_RO(2,2), A_RW(3,2), A_RO(4,1), A_RO(5,1), A_RW(6,1),
	    A_RW(7,1), A_RW(8,1), A_RW(9,1), A_RO(10,2), A_RW(11,1), A_RW(12,1),
	    A_RO(13,2), A_RO(14,2), A_RW(15,1), A_RW(16,1), A_END } },
	{ 264, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RO(1,2), A_RW(2,1), A_RW(3,1), A_RW(4,2), A_RW(5,2), A_END } },
	{ 266, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,2,0), A_RW_REQ(2,1,2), A_RW_REQ(3,2,3), A_RW_REQ(4,2,5),
	    A_RO(5,1), A_RO(6,1), A_RW_REQ(7,2,7), A_RW(8,1), A_END } },
	{ 267, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,8),
	    A_RO_RT(6,8), A_RO_RT(7,8), A_RO_RT(8,4), A_RO_RT(9,8), A_END } },
	{ 268, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,2,0), A_RW_REQ(2,2,2), A_RW_REQ(3,1,4), A_RW_REQ(4,2,5),
	    A_RW_REQ(5,2,7), A_RO(6,1), A_RW_REQ(7,2,9), A_RO(8,1),
	    A_RW_OPT(9,2,11), A_RW_OPT(10,1,13), A_END } },
	{ 272, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,2,0), A_END } },
	{ 273, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,4,0), A_RW_REQ(2,4,4), A_RW_REQ(3,4,8), A_RW_REQ(4,4,12),
	    A_RW_REQ(5,4,16), A_RW_REQ(6,4,20), A_RW_REQ(7,4,24), A_END } },
	{ 274, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,4,0), A_RW_REQ(2,4,4), A_RW_REQ(3,4,8), A_RW_REQ(4,4,12),
	    A_RW_REQ(5,4,16), A_RW_REQ(6,4,20), A_RW_REQ(7,4,24), A_END } },
	{ 276, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_END } },
	{ 277, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RO(1,1), A_RO_DEF2(2,0xff,0xff), A_RW_DEF2(3,0x00,0x04),
	    A_RW(6,4), A_RW(7,2), A_RW_DEF1(8,1), A_RW(9,2), A_RW(10,4),
	    A_RW_DEF2(11,0xff,0xff), A_RW(12,2), A_END } },
	{ 278, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,2), A_RO(2,2), A_RW_DEF1(3,1), A_RW(4,1), A_END } },
	{ 280, ORIGIN_OLT, ACTS_OLT_RW,
	  { A_RW_REQ(1,4,0), A_RW_REQ(2,4,4), A_RW_REQ(3,4,8), A_RW_REQ(4,4,12),
	    A_RW_REQ(5,1,16), A_RW_REQ(6,1,17), A_RW_REQ(7,1,18), A_RO_REQ(8,1,19), A_END } },
	{ 281, ORIGIN_OLT, ACTS_OLT_TBL,
	  { A_RW_REQ(1,2,0), A_RW_REQ(2,1,2), A_RW_REQ(3,2,3), A_RW_REQ(4,2,5),
	    A_RO(5,1), A_RO(6,1), A_RW_REQ(7,2,7), A_RW_OPT(8,1,9),
	    A_TBL_RW(9,12), A_TBL_RW(10,24), A_END } },
	{ 287, ORIGIN_ONU, ACTS_GET | ACT_BIT(OMCI_ACT_GET_NEXT),
	  { A_TBL_RO(1,2), A_TBL_RO(2,1), A_END } },
	{ 290, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,1), A_RO(2,1), A_RW(3,1), A_RW(4,1), A_RW(5,2),
	    A_RW(6,2), A_RW(7,2), A_END } },
	{ 296, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4), A_END } },
	{ 309, ORIGIN_OLT, ACTS_OLT_TBL,
	  { A_RW_REQ(1,1,0), A_RW_REQ(2,1,1), A_RW_REQ(3,1,2), A_RW_REQ(4,2,3),
	    A_RW_REQ(5,1,5), A_RW_REQ(6,4,6), A_TBL_RW(7,24), A_TBL_RW(8,24),
	    A_TBL_RO(9,10), A_RW_OPT(10,1,10), A_RW_OPT(11,4,11), A_RW_OPT(12,4,15),
	    A_RW_OPT(13,4,19), A_RW(14,4), A_RW(15,1), A_RW_OPT(16,3,23), A_END } },
	{ 310, ORIGIN_OLT, ACTS_OLT_TBL,
	  { A_RW_REQ(1,1,0), A_RW_REQ(2,2,1), A_RW_OPT(3,2,3),
	    A_RW_OPT(4,4,5), A_RW_OPT(5,1,9), A_TBL_RW(6,20),
	    A_TBL_RW(7,22), A_END } },
	{ 311, ORIGIN_OLT, ACTS_OLT_RW | ACT_BIT(OMCI_ACT_GET_NEXT),
	  { A_RW_REQ(1,1,0), A_RO(2,4), A_RO(3,4), A_RO(4,4),
	    A_TBL_RO(5,24), A_TBL_RO(6,58), A_END } },
	{ 312, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4),
	    A_RO_RT(5,4), A_RO_RT(6,4), A_RO_RT(7,2), A_END } },
	{ 321, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4),
	    A_RO_RT(11,4), A_RO_RT(12,4), A_RO_RT(13,4), A_RO_RT(14,4), A_END } },
	{ 322, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4),
	    A_RO_RT(11,4), A_RO_RT(12,4), A_RO_RT(13,4), A_RO_RT(14,4), A_END } },
	{ 329, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,1), A_RO(2,1), A_RW(3,25), A_RW_DEF2(4,0xff,0xff), A_RO(5,2), A_END } },
	{ 332, ORIGIN_ONU, ACTS_ONU_RW | ACT_BIT(OMCI_ACT_GET_NEXT),
	  { A_RW(1,16), A_TBL_RW(2,17), A_RW(3,1), A_RO_DEF1(4,1),
	    A_TBL_RO(5,16), A_TBL_RO(6,16), A_TBL_RW(7,17), A_RW(8,1),
	    A_RO(9,1), A_RO(10,16), A_TBL_RW(11,18), A_RO_DEF2(12,0x00,0x80), A_END } },
	{ 334, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,16,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4),
	    A_RO_RT(11,4), A_RO_RT(12,4), A_RO_RT(13,4), A_RO_RT(14,4),
	    A_RO_RT(15,4), A_RO_RT(16,4), A_END } },
	{ 341, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4),
	    A_RO_RT(5,8), A_RO_RT(6,8), A_RO_RT(7,4), A_END } },
	{ 344, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4),
	    A_RO_RT(11,4), A_RO_RT(12,4), A_END } },
	{ 345, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4), A_RO_RT(5,4),
	    A_RO_RT(6,4), A_RO_RT(7,4), A_RO_RT(8,4), A_RO_RT(9,4), A_RO_RT(10,4),
	    A_RO_RT(11,4), A_RO_RT(12,4), A_RO_RT(13,4), A_RO_RT(14,4), A_END } },
	{ 346, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,4), A_RO_RT(4,4),
	    A_RO_RT(5,4), A_RO_RT(6,4), A_RO_RT(7,4), A_END } },
	{ 351, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_END } },
	{ 426, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,16,0), A_RO_RT(3,8), A_RO_RT(4,8), A_RO_RT(5,8),
	    A_RO_RT(6,8), A_RO_RT(7,8), A_RO_RT(8,8), A_RO_RT(9,8), A_RO_RT(10,8),
	    A_RO_RT(11,8), A_RO_RT(12,8), A_RO_RT(13,8), A_RO_RT(14,8),
	    A_RO_RT(15,8), A_RO_RT(16,8), A_END } },
	/* ME 453: Enhanced FEC performance monitoring history data (ITU-T G.988 §9.2.22) */
	{ 453, ORIGIN_OLT, ACTS_PM,
	  { A_RO(1,1), A_RW_REQ(2,2,0), A_RO_RT(3,8), A_RO_RT(4,8),
	    A_RO_RT(5,8), A_RO_RT(6,8), A_RO_RT(7,2), A_END } },
	{ 65529, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RW(1,4), A_RW(2,24), A_RW(3,16), A_RW(4,1), A_END } },
	{ 65530, ORIGIN_ONU, ACTS_ONU_RW,
	  { A_RO(1,4), A_RO(2,24), A_RO(3,12), A_RW(4,1), A_END } },
};

static inline uint16_t get_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffU);
}

static inline void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffU);
	p[2] = (uint8_t)((v >> 8) & 0xffU);
	p[3] = (uint8_t)(v & 0xffU);
}

static inline uint16_t attr_bit(uint8_t idx)
{
	if (idx < 1U || idx > 16U)
		return 0U;
	return (uint16_t)(0x8000U >> (idx - 1U));
}

static const struct me_spec *find_me_spec(uint16_t class_id)
{
	size_t i;

	for (i = 0; i < sizeof(g_me_specs) / sizeof(g_me_specs[0]); i++) {
		if (g_me_specs[i].class_id == class_id)
			return &g_me_specs[i];
	}
	return NULL;
}

static int16_t alloc_table_slot(struct zte_pond_ctx *ctx)
{
	size_t i;

	for (i = 0; i < ZTE_MAX_TABLE_SLOTS; i++) {
		if (!ctx->tables[i].used) {
			memset(&ctx->tables[i], 0, sizeof(ctx->tables[i]));
			ctx->tables[i].used = true;
			return (int16_t)i;
		}
	}
	zte_pond_log_event_prio(ctx, LOG_WARNING, "omci",
				"WARNING: table pool full (%u slots)",
				(unsigned int)ZTE_MAX_TABLE_SLOTS);
	return -1;
}

static struct zte_omci_table *ensure_attr_table(struct zte_pond_ctx *ctx,
						struct zte_omci_attr *a)
{
	if (!a || !a->is_table)
		return NULL;
	if (a->tbl_idx < 0)
		a->tbl_idx = alloc_table_slot(ctx);
	if (a->tbl_idx < 0 || (size_t)a->tbl_idx >= ZTE_MAX_TABLE_SLOTS)
		return NULL;
	return &ctx->tables[a->tbl_idx];
}

const struct zte_omci_table *zte_omci_get_table(const struct zte_pond_ctx *ctx,
						const struct zte_omci_me *me,
						uint8_t attr_idx)
{
	int16_t tidx;

	if (!ctx || !me || attr_idx < 1U || attr_idx > ZTE_MAX_ATTRS)
		return NULL;
	if (!me->attrs[attr_idx].present || !me->attrs[attr_idx].is_table)
		return NULL;
	tidx = me->attrs[attr_idx].tbl_idx;
	if (tidx < 0 || (size_t)tidx >= ZTE_MAX_TABLE_SLOTS)
		return NULL;
	return &ctx->tables[tidx];
}

static void tbl_insert_sorted(struct zte_omci_table *t, const uint8_t *key,
			      uint8_t key_len, const uint8_t *data,
			      uint8_t data_len)
{
	size_t i, pos;

	if (!t || !key || !data || key_len == 0U || key_len > 8U ||
	    data_len > ZTE_MAX_ROW_LEN)
		return;

	for (i = 0; i < t->row_count; i++) {
		if (t->rows[i].key_len == key_len &&
		    memcmp(t->rows[i].key, key, key_len) == 0) {
			memset(t->rows[i].data, 0, sizeof(t->rows[i].data));
			memcpy(t->rows[i].data, data, data_len);
			t->rows[i].data_len = data_len;
			return;
		}
	}
	if (t->row_count >= ZTE_MAX_TABLE_ROWS)
		return;

	pos = t->row_count;
	for (i = 0; i < t->row_count; i++) {
		uint8_t mk = t->rows[i].key_len < key_len ? t->rows[i].key_len : key_len;
		int cmp = memcmp(key, t->rows[i].key, mk);

		if (cmp < 0 || (cmp == 0 && key_len < t->rows[i].key_len)) {
			pos = i;
			break;
		}
	}
	if (pos < t->row_count)
		memmove(&t->rows[pos + 1], &t->rows[pos],
			(t->row_count - pos) * sizeof(t->rows[0]));

	memset(&t->rows[pos], 0, sizeof(t->rows[0]));
	memcpy(t->rows[pos].key, key, key_len);
	t->rows[pos].key_len = key_len;
	memcpy(t->rows[pos].data, data, data_len);
	t->rows[pos].data_len = data_len;
	t->row_count++;
}

static void tbl_remove_key(struct zte_omci_table *t, const uint8_t *key,
			   uint8_t key_len)
{
	size_t i;

	if (!t || !key)
		return;
	for (i = 0; i < t->row_count; i++) {
		if (t->rows[i].key_len == key_len &&
		    memcmp(t->rows[i].key, key, key_len) == 0) {
			if (i + 1U < t->row_count)
				memmove(&t->rows[i], &t->rows[i + 1U],
					(t->row_count - i - 1U) * sizeof(t->rows[0]));
			t->row_count--;
			memset(&t->rows[t->row_count], 0, sizeof(t->rows[0]));
			return;
		}
	}
}

static struct zte_omci_me *mib_find(struct zte_pond_ctx *ctx,
				    uint16_t class_id, uint16_t entity_id)
{
	size_t i;

	for (i = 0; i < ctx->mib_count; i++) {
		if (ctx->mibs[i].used &&
		    ctx->mibs[i].class_id == class_id &&
		    ctx->mibs[i].entity_id == entity_id)
			return &ctx->mibs[i];
	}
	return NULL;
}

const struct zte_omci_me *zte_omci_find_me_const(const struct zte_pond_ctx *ctx,
						 uint16_t class_id,
						 uint16_t entity_id)
{
	size_t i;

	for (i = 0; i < ctx->mib_count; i++) {
		if (ctx->mibs[i].used &&
		    ctx->mibs[i].class_id == class_id &&
		    ctx->mibs[i].entity_id == entity_id)
			return &ctx->mibs[i];
	}
	return NULL;
}

static struct zte_omci_me *mib_find_aliased(struct zte_pond_ctx *ctx,
					    uint16_t class_id,
					    uint16_t entity_id)
{
	struct zte_omci_me *e = mib_find(ctx, class_id, entity_id);

	if (e)
		return e;
	/* Seamless VEIP / UNI-G alias across ZTE (0x0101 / 0x0a01) & Huawei (0x0001) OLTs */
	if (class_id == 329 && (entity_id == 0x0001U || entity_id == 0x0a01U))
		return mib_find(ctx, 329, 0x0101U);
	if (class_id == 264 && entity_id == 0x0001U)
		return mib_find(ctx, 264, 0x0101U);
	return NULL;
}

static struct zte_omci_me *mib_instantiate(struct zte_pond_ctx *ctx,
					   const struct me_spec *spec,
					   uint16_t entity_id,
					   bool olt_created)
{
	struct zte_omci_me *e = NULL;
	size_t i;

	e = mib_find(ctx, spec->class_id, entity_id);
	if (e)
		return e;

	for (i = 0; i < ctx->mib_count; i++) {
		if (!ctx->mibs[i].used) {
			e = &ctx->mibs[i];
			break;
		}
	}
	if (!e) {
		if (ctx->mib_count >= ZTE_MAX_MIBS) {
			zte_pond_log_event_prio(ctx, LOG_WARNING, "omci",
						"WARNING: MIB pool full (%u), failed ME %u.%u",
						(unsigned int)ZTE_MAX_MIBS,
						(unsigned int)spec->class_id,
						(unsigned int)entity_id);
			return NULL;
		}
		e = &ctx->mibs[ctx->mib_count++];
	}

	memset(e, 0, sizeof(*e));
	e->used = true;
	e->olt_created = olt_created;
	e->class_id = spec->class_id;
	e->entity_id = entity_id;

	for (i = 0; i <= ZTE_MAX_ATTRS; i++)
		e->attrs[i].tbl_idx = -1;

	for (i = 0; spec->attrs[i].index != 0; i++) {
		const struct attr_spec *as = &spec->attrs[i];
		struct zte_omci_attr *a;

		if (as->index > ZTE_MAX_ATTRS)
			continue;
		a = &e->attrs[as->index];
		a->present = true;
		a->writable = as->writable;
		a->is_table = as->is_table;
		a->upload = as->upload;
		a->len = as->length;
		a->tbl_idx = -1;
		if (as->def_len > 0 && as->def_len <= ZTE_MAX_SCALAR_LEN)
			memcpy(a->val, as->def_val, as->def_len);
	}
	return e;
}

static void set_u8(struct zte_omci_me *e, uint8_t idx, uint8_t v)
{
	if (e && idx <= ZTE_MAX_ATTRS && e->attrs[idx].present)
		e->attrs[idx].val[0] = v;
}

static void set_u16(struct zte_omci_me *e, uint8_t idx, uint16_t v)
{
	if (e && idx <= ZTE_MAX_ATTRS && e->attrs[idx].present && e->attrs[idx].len >= 2)
		put_be16(e->attrs[idx].val, v);
}

static void set_u32(struct zte_omci_me *e, uint8_t idx, uint32_t v)
{
	if (e && idx <= ZTE_MAX_ATTRS && e->attrs[idx].present && e->attrs[idx].len >= 4)
		put_be32(e->attrs[idx].val, v);
}

static void set_ascii(struct zte_omci_me *e, uint8_t idx, const char *s)
{
	size_t n;

	if (!e || idx > ZTE_MAX_ATTRS || !e->attrs[idx].present)
		return;
	memset(e->attrs[idx].val, 0, e->attrs[idx].len);
	if (!s)
		return;
	n = strlen(s);
	if (n > e->attrs[idx].len)
		n = e->attrs[idx].len;
	memcpy(e->attrs[idx].val, s, n);
}

/*
 * LOID and password to report. Behind a ZWRT FTTR master (it said so in OLT-G
 * this session) the FTTR LOID is reported, but only when this ONU was made an
 * FTTR slave locally (pon.main.fttr_slave '1', default '0'): any OLT can send
 * that equipment ID, and the carrier LOID must never be swapped on its word
 * alone. A master that checks the LOID sends OLT-G before it asks, so with
 * fttr_slave on it never sees the carrier LOID. One in the default legacy mode
 * sends OLT-G only after the first MIB upload of a session: that upload still
 * carries the configured carrier LOID, which the master ignores.
 */
static bool use_fttr_loid(const struct zte_pond_ctx *ctx)
{
	return ctx->cfg.fttr_slave && ctx->olt_is_zwrt_fttr;
}

static const char *report_loid(const struct zte_pond_ctx *ctx)
{
	return use_fttr_loid(ctx) ? ctx->cfg.fttr_loid : ctx->cfg.loid;
}

static const char *report_loid_passwd(const struct zte_pond_ctx *ctx)
{
	return use_fttr_loid(ctx) ? ctx->cfg.fttr_loid_passwd : ctx->cfg.loid_passwd;
}

/* ONU-G 10/11, ME 65529 2/3 and ME 65530 2/3 */
static void refresh_loid_attrs(struct zte_pond_ctx *ctx)
{
	struct zte_omci_me *e;

	e = mib_find(ctx, 256, 0);
	if (e) {
		set_ascii(e, 10, report_loid(ctx));
		set_ascii(e, 11, report_loid_passwd(ctx));
	}
	e = mib_find(ctx, 65529, 0U);
	if (e) {
		set_ascii(e, 2, report_loid(ctx));
		set_ascii(e, 3, report_loid_passwd(ctx));
	}
	e = mib_find(ctx, 65530, 0U);
	if (e) {
		set_ascii(e, 2, report_loid(ctx));
		set_ascii(e, 3, report_loid_passwd(ctx));
	}
}

static void encode_operator_id(uint8_t dst[4], const char *src)
{
	size_t len;

	memset(dst, 0, 4);
	if (!src || !*src) {
		dst[1] = 'C';
		dst[2] = 'T';
		dst[3] = 'C';
		return;
	}
	if (zte_hex_to_bytes(src, dst, 4))
		return;
	len = strlen(src);
	if (len == 3U) {
		dst[0] = 0x00U;
		memcpy(&dst[1], src, 3U);
	} else {
		if (len > 4U)
			len = 4U;
		memcpy(dst, src, len);
	}
}

static void mib_inc_sync(struct zte_pond_ctx *ctx)
{
	struct zte_omci_me *onu_data;

	ctx->mib_data_sync++;
	if (ctx->mib_data_sync == 0U)
		ctx->mib_data_sync = 1U;
	onu_data = mib_find(ctx, 2, 0);
	if (onu_data)
		set_u8(onu_data, 1, ctx->mib_data_sync);
}

static void mib_queue_avc(struct zte_pond_ctx *ctx, uint16_t class_id,
			  uint16_t entity_id, uint16_t mask,
			  const uint8_t *val, uint8_t val_len)
{
	struct zte_omci_avc *slot;
	size_t idx;

	if (!val || val_len > sizeof(slot->val))
		return;
	if (ctx->avc_count >= ZTE_MAX_AVC_QUEUE) {
		ctx->avc_head = (ctx->avc_head + 1U) % ZTE_MAX_AVC_QUEUE;
		ctx->avc_count--;
	}
	idx = (ctx->avc_head + ctx->avc_count) % ZTE_MAX_AVC_QUEUE;
	slot = &ctx->avcs[idx];
	memset(slot, 0, sizeof(*slot));
	slot->class_id = class_id;
	slot->entity_id = entity_id;
	slot->mask = mask;
	memcpy(slot->val, val, val_len);
	slot->val_len = val_len;
	ctx->avc_count++;
}

size_t zte_omci_pop_avc_pdu(struct zte_pond_ctx *ctx, uint8_t dev_id,
			    uint8_t *tx, size_t tx_cap)
{
	const struct zte_omci_avc *avc;
	uint16_t tci;
	size_t pdu_len;

	if (!ctx || !tx || ctx->avc_count == 0U)
		return 0;

	avc = &ctx->avcs[ctx->avc_head];
	ctx->avc_head = (ctx->avc_head + 1U) % ZTE_MAX_AVC_QUEUE;
	ctx->avc_count--;

	ctx->avc_seq = (uint16_t)((ctx->avc_seq + 1U) & 0x7fffU);
	if (ctx->avc_seq == 0U)
		ctx->avc_seq = 1U;
	tci = ctx->avc_seq; /* Priority=0, TCID=1..32767 */

	if (dev_id == 0x0bU) {
		uint16_t clen = (uint16_t)(2U + avc->val_len);

		pdu_len = 10U + clen;
		if (tx_cap < pdu_len)
			return 0;
		memset(tx, 0, pdu_len);
		put_be16(&tx[0], tci);
		tx[2] = OMCI_ACT_AVC; /* db=0, ar=0, ak=0, mt=17 */
		tx[3] = 0x0bU;
		put_be16(&tx[4], avc->class_id);
		put_be16(&tx[6], avc->entity_id);
		put_be16(&tx[8], clen);
		put_be16(&tx[10], avc->mask);
		memcpy(&tx[12], avc->val, avc->val_len);
		return pdu_len;
	}

	if (tx_cap < 44U)
		return 0;
	memset(tx, 0, 44U);
	put_be16(&tx[0], tci);
	tx[2] = OMCI_ACT_AVC;
	tx[3] = 0x0aU;
	put_be16(&tx[4], avc->class_id);
	put_be16(&tx[6], avc->entity_id);
	put_be16(&tx[8], avc->mask);
	if (avc->val_len <= 30U)
		memcpy(&tx[10], avc->val, avc->val_len);
	tx[43] = 0x28U;
	return 44U;
}

static void mib_queue_test_result(struct zte_pond_ctx *ctx, uint16_t tci,
				  uint8_t dev_id, uint16_t class_id,
				  uint16_t entity_id, const uint8_t *body,
				  uint8_t body_len)
{
	struct zte_omci_test_res *slot;
	size_t idx;

	if (!ctx || !body || body_len == 0U || body_len > sizeof(slot->body))
		return;
	if (ctx->test_res_count >= ZTE_MAX_TEST_RES_QUEUE) {
		ctx->test_res_head = (ctx->test_res_head + 1U) % ZTE_MAX_TEST_RES_QUEUE;
		ctx->test_res_count--;
	}
	idx = (ctx->test_res_head + ctx->test_res_count) % ZTE_MAX_TEST_RES_QUEUE;
	slot = &ctx->test_results[idx];
	memset(slot, 0, sizeof(*slot));
	slot->tci = tci;
	slot->dev_id = (dev_id == 0x0bU) ? 0x0bU : 0x0aU;
	slot->class_id = class_id;
	slot->entity_id = entity_id;
	memcpy(slot->body, body, body_len);
	slot->body_len = body_len;
	ctx->test_res_count++;
}

size_t zte_omci_pop_test_result_pdu(struct zte_pond_ctx *ctx,
				    uint8_t *tx, size_t tx_cap)
{
	const struct zte_omci_test_res *tr;
	size_t pdu_len;

	if (!ctx || !tx || ctx->test_res_count == 0U)
		return 0;

	tr = &ctx->test_results[ctx->test_res_head];
	ctx->test_res_head = (ctx->test_res_head + 1U) % ZTE_MAX_TEST_RES_QUEUE;
	ctx->test_res_count--;

	if (tr->dev_id == 0x0bU) {
		pdu_len = 10U + (size_t)tr->body_len;
		if (tx_cap < pdu_len)
			return 0;
		memset(tx, 0, pdu_len);
		put_be16(&tx[0], tr->tci);
		tx[2] = OMCI_ACT_TEST_RESULT; /* db=0, ar=0, ak=0, mt=27 */
		tx[3] = 0x0bU;
		put_be16(&tx[4], tr->class_id);
		put_be16(&tx[6], tr->entity_id);
		put_be16(&tx[8], (uint16_t)tr->body_len);
		memcpy(&tx[10], tr->body, tr->body_len);
		return pdu_len;
	}

	if (tx_cap < 44U)
		return 0;
	memset(tx, 0, 44U);
	put_be16(&tx[0], tr->tci);
	tx[2] = OMCI_ACT_TEST_RESULT; /* db=0, ar=0, ak=0, mt=27 */
	tx[3] = 0x0aU;
	put_be16(&tx[4], tr->class_id);
	put_be16(&tx[6], tr->entity_id);
	memcpy(&tx[8], tr->body, tr->body_len > 32U ? 32U : tr->body_len);
	tx[43] = 0x28U;
	return 44U;
}

static int16_t clamp_i16(long v)
{
	if (v > 32767L)
		return 32767;
	if (v < -32768L)
		return -32768;
	return (int16_t)v;
}

/*
 * Read live SFF-8472 A2 0x60..0x69 DDM telemetry and convert to ITU-T G.988
 * §9.2.1 ANI-G units:
 *  - Attr 10 (optical signal level) and 14 (transmit optical level): 2's
 *    complement referred to 1 mW (dBm), 0.002 dB granularity
 *  - Test Result (0x07 Optical line supervision, 15B = 5 x 3B TLVs):
 *      0x01 Power feed voltage      : 2's complement, 20 mV resolution
 *      0x03 Received optical power  : 2's complement dBuW (dBm + 30), 0.002 dB
 *      0x05 Mean optical launch pwr : 2's complement dBuW (dBm + 30), 0.002 dB
 *      0x09 Laser bias current      : unsigned 16-bit, 2 uA resolution
 *      0x0c Temperature             : 2's complement, 1/256 degC resolution
 */
static bool anig_read_and_encode_ddm(struct zte_pond_ctx *ctx,
				     struct zte_omci_me *anig,
				     uint8_t tlv15[15])
{
	uint8_t a2[10] = { 0 };
	int16_t temp_256 = 11520; /* 45.0 C fallback */
	int16_t vcc_20mv = 165;   /* 3.30 V fallback */
	uint16_t bias_2ua = 7500; /* 15.0 mA fallback */
	double rx_dbm = -18.0;
	double tx_dbm = 2.5;
	int16_t rx_002dbm, tx_002dbm, rx_002dbu, tx_002dbu;
	bool live;

	live = zte_read_bosa_ddm_raw(ctx->cfg.i2c_bus, a2, NULL);
	if (live) {
		uint16_t vcc_raw = get_be16(&a2[2]);
		uint16_t bias_raw = get_be16(&a2[4]);
		uint16_t tx_raw = get_be16(&a2[6]);
		uint16_t rx_raw = get_be16(&a2[8]);
		double tx_mw = (double)tx_raw * 0.0001;
		double rx_mw = (double)rx_raw * 0.0001;

		temp_256 = (int16_t)get_be16(&a2[0]);
		vcc_20mv = clamp_i16((long)((vcc_raw + 100U) / 200U));
		bias_2ua = bias_raw;
		tx_dbm = (tx_mw > 0.0001)
			? (10.0 * log10(tx_mw) + ctx->cfg.ddm_tx_offset_db)
			: -40.0;
		rx_dbm = (rx_mw > 0.0001)
			? (10.0 * log10(rx_mw) + ctx->cfg.ddm_rx_offset_db)
			: -40.0;
	}

	rx_002dbm = clamp_i16(lround(rx_dbm * 500.0));
	tx_002dbm = clamp_i16(lround(tx_dbm * 500.0));
	rx_002dbu = clamp_i16(lround((rx_dbm + 30.0) * 500.0));
	tx_002dbu = clamp_i16(lround((tx_dbm + 30.0) * 500.0));

	if (anig) {
		set_u16(anig, 10, (uint16_t)rx_002dbm);
		set_u16(anig, 14, (uint16_t)tx_002dbm);
	}
	if (tlv15) {
		tlv15[0] = 0x01U;
		put_be16(&tlv15[1], (uint16_t)vcc_20mv);
		tlv15[3] = 0x03U;
		put_be16(&tlv15[4], (uint16_t)rx_002dbu);
		tlv15[6] = 0x05U;
		put_be16(&tlv15[7], (uint16_t)tx_002dbu);
		tlv15[9] = 0x09U;
		put_be16(&tlv15[10], bias_2ua);
		tlv15[12] = 0x0cU;
		put_be16(&tlv15[13], (uint16_t)temp_256);
	}
	return live;
}

static int fill_random_bytes(uint8_t *buf, size_t len)
{
	int fd = open("/dev/urandom", O_RDONLY);
	size_t done = 0;

	if (fd < 0)
		return -errno;
	while (done < len) {
		ssize_t r = read(fd, buf + done, len - done);

		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			close(fd);
			return -EIO;
		}
		done += (size_t)r;
	}
	close(fd);
	return 0;
}

static void derive_active_psk(const struct zte_uci_cfg *cfg, uint8_t psk[16])
{
	if (cfg->enh_psk_src == ZTE_PSK_ZERO) {
		memset(psk, 0, 16);
	} else if (cfg->enh_psk_src == ZTE_PSK_CUSTOM) {
		memcpy(psk, cfg->enh_custom_psk, 16);
	} else {
		memcpy(&psk[0], cfg->sn_bytes, 8);
		memcpy(&psk[8], cfg->sn_bytes, 8);
	}
}

static const uint8_t g_msk_name_peer_id[16] = {
	0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93,
	0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93,
};

static bool me332_compute_auth_result(const uint8_t psk[16],
				      const struct zte_omci_table *olt_tbl,
				      const struct zte_omci_table *onu_tbl,
				      enum zte_enh_row_mode mode,
				      enum zte_esc_crypto crypto,
				      const uint8_t trailer8[8],
				      bool olt_first,
				      uint8_t out_mac[32],
				      size_t *out_len)
{
	uint8_t msg[1 + ZTE_MAX_TABLE_ROWS * 17 + ZTE_MAX_TABLE_ROWS * 16 + 8];
	size_t off = 0, i;

	if (!olt_tbl || !onu_tbl ||
	    olt_tbl->row_count == 0U || onu_tbl->row_count == 0U ||
	    olt_tbl->row_count > ZTE_MAX_TABLE_ROWS ||
	    onu_tbl->row_count > ZTE_MAX_TABLE_ROWS)
		return false;

	msg[off++] = (crypto == ZTE_ESC_CRYPTO_HMAC_SHA256) ? 0x02U : 0x01U;
	if (olt_first) {
		for (i = 0; i < olt_tbl->row_count; i++) {
			if (olt_tbl->rows[i].data_len != 17U)
				return false;
			if (mode == ZTE_ENH_ROW_ZTE17) {
				memcpy(msg + off, olt_tbl->rows[i].data, 17U);
				off += 17U;
			} else {
				memcpy(msg + off, olt_tbl->rows[i].data + 1U, 16U);
				off += 16U;
			}
		}
		for (i = 0; i < onu_tbl->row_count; i++) {
			if (onu_tbl->rows[i].data_len != 16U)
				return false;
			memcpy(msg + off, onu_tbl->rows[i].data, 16U);
			off += 16U;
		}
	} else {
		for (i = 0; i < onu_tbl->row_count; i++) {
			if (onu_tbl->rows[i].data_len != 16U)
				return false;
			memcpy(msg + off, onu_tbl->rows[i].data, 16U);
			off += 16U;
		}
		for (i = 0; i < olt_tbl->row_count; i++) {
			if (olt_tbl->rows[i].data_len != 17U)
				return false;
			if (mode == ZTE_ENH_ROW_ZTE17) {
				memcpy(msg + off, olt_tbl->rows[i].data, 17U);
				off += 17U;
			} else {
				memcpy(msg + off, olt_tbl->rows[i].data + 1U, 16U);
				off += 16U;
			}
		}
	}

	memcpy(msg + off, trailer8, 8U);
	off += 8U;
	if (crypto == ZTE_ESC_CRYPTO_HMAC_SHA256) {
		zte_hmac_sha256(psk, 16U, msg, off, out_mac);
		if (out_len)
			*out_len = 32U;
	} else {
		zte_aes128_cmac(psk, msg, off, out_mac);
		memset(out_mac + 16U, 0, 16U);
		if (out_len)
			*out_len = 16U;
	}
	zte_secure_zero(msg, off);
	return true;
}

static bool me332_compute_msk_and_name(const uint8_t psk[16],
				       const struct zte_omci_table *olt_tbl,
				       const struct zte_omci_table *onu_tbl,
				       enum zte_enh_row_mode mode,
				       enum zte_esc_crypto crypto,
				       uint8_t out_msk[16],
				       uint8_t out_name[16])
{
	uint8_t msg[ZTE_MAX_TABLE_ROWS * 17 + ZTE_MAX_TABLE_ROWS * 16 + 16];
	uint8_t digest32[32];
	size_t off = 0, i;

	if (!olt_tbl || !onu_tbl ||
	    olt_tbl->row_count == 0U || onu_tbl->row_count == 0U ||
	    olt_tbl->row_count > ZTE_MAX_TABLE_ROWS ||
	    onu_tbl->row_count > ZTE_MAX_TABLE_ROWS)
		return false;

	/* ITU-T G.987.3 §15.3.2 / G.988 §9.13.11: MSK = PRF(PSK, OLT_chal || ONU_chal)[0..15] */
	for (i = 0; i < olt_tbl->row_count; i++) {
		if (olt_tbl->rows[i].data_len != 17U)
			return false;
		if (mode == ZTE_ENH_ROW_ZTE17) {
			memcpy(msg + off, olt_tbl->rows[i].data, 17U);
			off += 17U;
		} else {
			memcpy(msg + off, olt_tbl->rows[i].data + 1U, 16U);
			off += 16U;
		}
	}
	for (i = 0; i < onu_tbl->row_count; i++) {
		if (onu_tbl->rows[i].data_len != 16U)
			return false;
		memcpy(msg + off, onu_tbl->rows[i].data, 16U);
		off += 16U;
	}
	if (crypto == ZTE_ESC_CRYPTO_HMAC_SHA256) {
		zte_hmac_sha256(psk, 16U, msg, off, digest32);
		memcpy(out_msk, digest32, 16U);
	} else {
		zte_aes128_cmac(psk, msg, off, out_msk);
	}

	/*
	 * ITU-T G.988 §9.13.11 & OEM gpon_omci (0x3e5a0):
	 * MasterSessionKeyName = PRF(PSK, ONU_chal || OLT_chal || 0x31415926...)[0..15]
	 */
	off = 0;
	for (i = 0; i < onu_tbl->row_count; i++) {
		memcpy(msg + off, onu_tbl->rows[i].data, 16U);
		off += 16U;
	}
	for (i = 0; i < olt_tbl->row_count; i++) {
		if (mode == ZTE_ENH_ROW_ZTE17) {
			memcpy(msg + off, olt_tbl->rows[i].data, 17U);
			off += 17U;
		} else {
			memcpy(msg + off, olt_tbl->rows[i].data + 1U, 16U);
			off += 16U;
		}
	}
	memcpy(msg + off, g_msk_name_peer_id, 16U);
	off += 16U;
	if (crypto == ZTE_ESC_CRYPTO_HMAC_SHA256) {
		zte_hmac_sha256(psk, 16U, msg, off, digest32);
		memcpy(out_name, digest32, 16U);
		zte_secure_zero(digest32, sizeof(digest32));
	} else {
		zte_aes128_cmac(psk, msg, off, out_name);
	}
	zte_secure_zero(msg, off);
	return true;
}

static uint8_t me332_olt_crypto_caps(const struct zte_omci_me *esc)
{
	uint8_t cap, b0;

	if (!esc || !esc->attrs[1].present)
		return 0U;
	/*
	 * ITU-T G.988 §9.13.11 & OEM gpon_omci (0x3ec1c):
	 * 16-byte big-endian capability bitmap in val[15]:
	 *   bit 1 (0x01) = AES-CMAC-128
	 *   bit 2 (0x02) = HMAC-SHA-256
	 *   bit 3 (0x04) = HMAC-SHA-512
	 */
	cap = esc->attrs[1].val[15];
	if (cap != 0U)
		return cap;
	b0 = esc->attrs[1].val[0];
	if ((b0 & 0x07U) != 0U)
		return b0 & 0x07U;
	if ((b0 & 0xe0U) != 0U) {
		if (b0 & 0x80U)
			cap |= 0x01U;
		if (b0 & 0x40U)
			cap |= 0x02U;
		if (b0 & 0x20U)
			cap |= 0x04U;
	}
	return cap;
}

static void me332_resolve_mode_and_crypto(const struct zte_pond_ctx *ctx,
					  const struct zte_omci_me *esc,
					  enum zte_enh_row_mode *out_mode,
					  enum zte_esc_crypto *out_crypto)
{
	uint8_t cap = me332_olt_crypto_caps(esc);

	if (ctx->cfg.enh_row_mode == ZTE_ENH_ROW_ITU_HMAC_SHA256) {
		*out_mode = ZTE_ENH_ROW_ITU_HMAC_SHA256;
		*out_crypto = ZTE_ESC_CRYPTO_HMAC_SHA256;
		return;
	}
	if (ctx->cfg.enh_row_mode == ZTE_ENH_ROW_ITU16) {
		*out_mode = ZTE_ENH_ROW_ITU16;
		*out_crypto = ZTE_ESC_CRYPTO_AES_CMAC_128;
		return;
	}
	if (ctx->cfg.enh_row_mode == ZTE_ENH_ROW_ZTE17) {
		*out_mode = ZTE_ENH_ROW_ZTE17;
		*out_crypto = ZTE_ESC_CRYPTO_AES_CMAC_128;
		return;
	}

	/*
	 * AUTO negotiation:
	 *  - Huawei MA5800 (HWTC) advertising HMAC-SHA-256 (0x02), or any OLT
	 *    advertising HMAC-SHA-256 without AES-CMAC-128 -> ITU-HMAC-SHA256
	 *  - ZTE OLT (ZTEG) -> 17B row prefix + AES-CMAC-128
	 *  - Standard ITU-T OLT -> 16B row + AES-CMAC-128
	 */
	if ((cap & 0x02U) != 0U &&
	    ((cap & 0x01U) == 0U || strncasecmp(ctx->olt_vendor_id, "HWTC", 4) == 0)) {
		*out_mode = ZTE_ENH_ROW_ITU_HMAC_SHA256;
		*out_crypto = ZTE_ESC_CRYPTO_HMAC_SHA256;
		return;
	}
	if (strncasecmp(ctx->olt_vendor_id, "ZTEG", 4) == 0) {
		*out_mode = ZTE_ENH_ROW_ZTE17;
		*out_crypto = ZTE_ESC_CRYPTO_AES_CMAC_128;
		return;
	}
	*out_mode = ZTE_ENH_ROW_ITU16;
	*out_crypto = ZTE_ESC_CRYPTO_AES_CMAC_128;
}

static bool me332_run_step1(struct zte_pond_ctx *ctx, struct zte_omci_me *esc)
{
	const struct zte_omci_table *olt_tbl = zte_omci_get_table(ctx, esc, 2);
	struct zte_omci_table *onu_tbl = ensure_attr_table(ctx, &esc->attrs[5]);
	struct zte_omci_table *res_tbl = ensure_attr_table(ctx, &esc->attrs[6]);
	struct zte_omci_table *olt_res = ensure_attr_table(ctx, &esc->attrs[7]);
	uint8_t psk[16], zero8[8] = { 0 }, auth_res[32], avc_len_be[4];
	uint8_t state_val, key1;
	size_t i, n, res_len = 16U;
	bool ok;

	if (!olt_tbl || !onu_tbl || !res_tbl || olt_tbl->row_count == 0U) {
		state_val = 5U;
		set_u8(esc, 9, state_val);
		ctx->esc_auth_state = state_val;
		mib_queue_avc(ctx, 332, 0, attr_bit(9), &state_val, 1U);
		return false;
	}
	if (olt_res)
		olt_res->row_count = 0;

	n = olt_tbl->row_count;
	for (i = 0; i < n; i++) {
		if (olt_tbl->rows[i].data_len != 17U ||
		    olt_tbl->rows[i].data[0] != (uint8_t)(i + 1U)) {
			state_val = 5U;
			set_u8(esc, 9, state_val);
			ctx->esc_auth_state = state_val;
			mib_queue_avc(ctx, 332, 0, attr_bit(9), &state_val, 1U);
			return false;
		}
	}

	onu_tbl->row_count = 0;
	for (i = 0; i < n; i++) {
		uint8_t rnd[16], onu_chal[16];
		size_t b;

		if (fill_random_bytes(rnd, sizeof(rnd)) != 0)
			return false;
		for (b = 0; b < 16U; b++) {
			uint8_t sum = (uint8_t)(olt_tbl->rows[i].data[1U + b] + rnd[b]);

			onu_chal[b] = (sum == 0U) ? 1U : sum;
		}
		zte_secure_zero(rnd, sizeof(rnd));
		key1 = (uint8_t)(i + 1U);
		tbl_insert_sorted(onu_tbl, &key1, 1U, onu_chal, 16U);
		zte_secure_zero(onu_chal, sizeof(onu_chal));
	}

	derive_active_psk(&ctx->cfg, psk);
	me332_resolve_mode_and_crypto(ctx, esc, &ctx->esc_active_mode,
				      &ctx->esc_active_crypto);
	ok = me332_compute_auth_result(psk, olt_tbl, onu_tbl,
				       ctx->esc_active_mode,
				       ctx->esc_active_crypto,
				       zero8, true, auth_res, &res_len);
	zte_secure_zero(psk, sizeof(psk));
	if (!ok)
		return false;

	res_tbl->row_count = 0;
	key1 = 1U;
	tbl_insert_sorted(res_tbl, &key1, 1U, &auth_res[0], 16U);
	if (res_len == 32U) {
		key1 = 2U;
		tbl_insert_sorted(res_tbl, &key1, 1U, &auth_res[16], 16U);
	}
	zte_secure_zero(auth_res, sizeof(auth_res));

	set_u8(esc, 4, (uint8_t)ctx->esc_active_crypto);
	state_val = 2U;
	set_u8(esc, 9, state_val);
	ctx->esc_auth_state = state_val;

	put_be32(avc_len_be, (uint32_t)(n * 16U));
	mib_queue_avc(ctx, 332, 0, attr_bit(5), avc_len_be, 4U);
	put_be32(avc_len_be, (uint32_t)res_len);
	mib_queue_avc(ctx, 332, 0, attr_bit(6), avc_len_be, 4U);
	mib_queue_avc(ctx, 332, 0, attr_bit(9), &state_val, 1U);
	if (ctx->esc_active_crypto == ZTE_ESC_CRYPTO_HMAC_SHA256)
		zte_pond_log_event(ctx, "me332",
				   "Step1 challenge response ready(ITU-HMAC) (%u row(s), olt=%s)",
				   (unsigned int)n,
				   ctx->olt_vendor_id[0] ? ctx->olt_vendor_id : "unknown");
	else
		zte_pond_log_event(ctx, "me332",
				   "Step 1 challenge response ready (%u row(s), mode=%s, olt=%s)",
				   (unsigned int)n,
				   ctx->esc_active_mode == ZTE_ENH_ROW_ITU16 ? "itu16" : "zte17",
				   ctx->olt_vendor_id[0] ? ctx->olt_vendor_id : "unknown");
	return true;
}

static bool me332_run_step2(struct zte_pond_ctx *ctx, struct zte_omci_me *esc)
{
	struct esc_cand {
		enum zte_enh_row_mode mode;
		enum zte_esc_crypto crypto;
		size_t cmp_len;
	} cands[4];
	const struct zte_omci_table *olt_tbl = zte_omci_get_table(ctx, esc, 2);
	const struct zte_omci_table *onu_tbl = zte_omci_get_table(ctx, esc, 5);
	const struct zte_omci_table *olt_res = zte_omci_get_table(ctx, esc, 7);
	uint8_t psk_cfg[16], psk_zero[16] = { 0 };
	uint8_t rx_mac[32] = { 0 }, exp_mac[32] = { 0 };
	uint8_t msk[16], msk_name[16], matched_psk[16] = { 0 };
	const uint8_t *psks[2];
	enum zte_enh_row_mode matched_mode = ctx->esc_active_mode;
	enum zte_esc_crypto matched_crypto = ctx->esc_active_crypto;
	size_t ncand = 0, rx_len, r, ci, pi, npsk;
	bool matched = false, ok;
	uint8_t st;

	if (!olt_tbl || !onu_tbl || !olt_res || olt_res->row_count == 0U) {
		st = 4U;
		set_u8(esc, 9, st);
		ctx->esc_auth_state = st;
		mib_queue_avc(ctx, 332, 0, attr_bit(9), &st, 1U);
		return true;
	}
	for (r = 0; r < olt_res->row_count; r++) {
		if (olt_res->rows[r].data_len != 17U ||
		    olt_res->rows[r].data[0] != (uint8_t)(r + 1U)) {
			st = 4U;
			set_u8(esc, 9, st);
			ctx->esc_auth_state = st;
			mib_queue_avc(ctx, 332, 0, attr_bit(9), &st, 1U);
			return true;
		}
	}

	if (olt_res->row_count >= 2U) {
		memcpy(&rx_mac[0], &olt_res->rows[0].data[1], 16U);
		memcpy(&rx_mac[16], &olt_res->rows[1].data[1], 16U);
		rx_len = 32U;
		cands[ncand++] = (struct esc_cand){
			ZTE_ENH_ROW_ITU_HMAC_SHA256, ZTE_ESC_CRYPTO_HMAC_SHA256, 32U
		};
		cands[ncand++] = (struct esc_cand){
			ZTE_ENH_ROW_ZTE17, ZTE_ESC_CRYPTO_HMAC_SHA256, 32U
		};
	} else {
		enum zte_enh_row_mode pri_cmac =
			(ctx->esc_active_mode == ZTE_ENH_ROW_ZTE17) ?
			ZTE_ENH_ROW_ZTE17 : ZTE_ENH_ROW_ITU16;
		enum zte_enh_row_mode alt_cmac =
			(pri_cmac == ZTE_ENH_ROW_ZTE17) ?
			ZTE_ENH_ROW_ITU16 : ZTE_ENH_ROW_ZTE17;

		memcpy(&rx_mac[0], &olt_res->rows[0].data[1], 16U);
		rx_len = 16U;
		if (ctx->esc_active_crypto == ZTE_ESC_CRYPTO_HMAC_SHA256) {
			cands[ncand++] = (struct esc_cand){
				ZTE_ENH_ROW_ITU_HMAC_SHA256, ZTE_ESC_CRYPTO_HMAC_SHA256, 16U
			};
			cands[ncand++] = (struct esc_cand){
				pri_cmac, ZTE_ESC_CRYPTO_AES_CMAC_128, 16U
			};
			cands[ncand++] = (struct esc_cand){
				alt_cmac, ZTE_ESC_CRYPTO_AES_CMAC_128, 16U
			};
		} else {
			cands[ncand++] = (struct esc_cand){
				pri_cmac, ZTE_ESC_CRYPTO_AES_CMAC_128, 16U
			};
			cands[ncand++] = (struct esc_cand){
				alt_cmac, ZTE_ESC_CRYPTO_AES_CMAC_128, 16U
			};
			cands[ncand++] = (struct esc_cand){
				ZTE_ENH_ROW_ITU_HMAC_SHA256, ZTE_ESC_CRYPTO_HMAC_SHA256, 16U
			};
		}
	}

	derive_active_psk(&ctx->cfg, psk_cfg);
	psks[0] = psk_cfg;
	psks[1] = psk_zero;
	/*
	 * The stock ONU checks the OLT result against its one configured PSK
	 * and goes to state 4 on a mismatch. The all-zero retry is kept only
	 * for the SN-derived default, which is no secret anyway: with a custom
	 * PSK it would let an OLT that does not know the PSK pass. "zero"
	 * already is psks[0].
	 */
	npsk = ctx->cfg.enh_psk_src == ZTE_PSK_SN_SN ? 2U : 1U;

	for (pi = 0; pi < npsk && !matched; pi++) {
		for (ci = 0; ci < ncand && !matched; ci++) {
			if (me332_compute_auth_result(psks[pi], olt_tbl, onu_tbl,
						      cands[ci].mode, cands[ci].crypto,
						      ctx->cfg.sn_bytes, false,
						      exp_mac, NULL) &&
			    memcmp(rx_mac, exp_mac, cands[ci].cmp_len) == 0) {
				matched = true;
				matched_mode = cands[ci].mode;
				matched_crypto = cands[ci].crypto;
				memcpy(matched_psk, psks[pi], 16U);
			}
		}
	}

	zte_secure_zero(psk_cfg, sizeof(psk_cfg));
	zte_secure_zero(rx_mac, rx_len);
	zte_secure_zero(exp_mac, sizeof(exp_mac));

	if (!matched) {
		st = 4U;
		set_u8(esc, 9, st);
		ctx->esc_auth_state = st;
		mib_queue_avc(ctx, 332, 0, attr_bit(9), &st, 1U);
		zte_pond_log_event_prio(ctx, LOG_WARNING, "me332",
					"Step 2 OLT mutual auth mismatch (state=4)");
		return true;
	}

	ok = me332_compute_msk_and_name(matched_psk, olt_tbl, onu_tbl,
					matched_mode, matched_crypto,
					msk, msk_name);
	zte_secure_zero(matched_psk, sizeof(matched_psk));
	if (!ok)
		return false;

	memcpy(esc->attrs[10].val, msk_name, 16U);
	memcpy(ctx->esc_msk_name, msk_name, 16U);
	memcpy(ctx->esc_pending_msk, msk, 16U);
	ctx->esc_pending_msk_push = true;
	ctx->esc_msk_active = true;
	ctx->esc_active_mode = matched_mode;
	ctx->esc_active_crypto = matched_crypto;
	set_u8(esc, 4, (uint8_t)matched_crypto);

	st = 3U;
	set_u8(esc, 9, st);
	ctx->esc_auth_state = st;

	mib_queue_avc(ctx, 332, 0, attr_bit(10), msk_name, 16U);
	mib_queue_avc(ctx, 332, 0, attr_bit(9), &st, 1U);
	zte_pond_log_event_prio(ctx, LOG_NOTICE, "me332",
				"Step2 mutual auth OK, MSK derived (%s)",
				matched_crypto == ZTE_ESC_CRYPTO_HMAC_SHA256 ? "ITU-HMAC-SHA256" :
				(matched_mode == ZTE_ENH_ROW_ZTE17 ? "ZTE-17B" : "ITU-16B"));

	zte_secure_zero(msk, sizeof(msk));
	zte_secure_zero(msk_name, sizeof(msk_name));
	return true;
}

static inline bool omci_enh_sec_active(const struct zte_pond_ctx *ctx)
{
	return ctx && ctx->cfg.enh_sec_enable &&
	       ctx->cfg.pon_mode != ZTE_PON_MODE_GPON;
}

void zte_omci_mib_reset(struct zte_pond_ctx *ctx)
{
	struct zte_omci_me *e;
	uint8_t op_id[4];
	unsigned int i, tc;

	memset(ctx->mibs, 0, sizeof(ctx->mibs));
	memset(ctx->tables, 0, sizeof(ctx->tables));
	ctx->mib_count = 0;
	ctx->mib_data_sync = 0;
	ctx->upload_count = 0;
	ctx->has_table_snap = false;
	ctx->snap_len = 0;
	/* Most OLTs never set these: do not report those of the previous one */
	ctx->olt_equipment_id[0] = '\0';
	ctx->olt_version[0] = '\0';
	ctx->avc_head = 0;
	ctx->avc_count = 0;
	ctx->test_res_head = 0;
	ctx->test_res_count = 0;
	ctx->esc_active_mode = ctx->cfg.enh_row_mode;
	ctx->esc_active_crypto =
		(ctx->cfg.enh_row_mode == ZTE_ENH_ROW_ITU_HMAC_SHA256) ?
		ZTE_ESC_CRYPTO_HMAC_SHA256 : ZTE_ESC_CRYPTO_AES_CMAC_128;
	ctx->esc_auth_state = 1U;
	ctx->esc_msk_active = false;
	ctx->esc_pending_msk_push = false;
	zte_secure_zero(ctx->esc_pending_msk, sizeof(ctx->esc_pending_msk));
	memset(ctx->esc_msk_name, 0xff, sizeof(ctx->esc_msk_name));

	encode_operator_id(op_id, ctx->cfg.operator_id);

	/* ME 2: ONU Data */
	e = mib_instantiate(ctx, find_me_spec(2), 0, false);
	set_u8(e, 1, 0);

	/* ME 256: ONU-G */
	e = mib_instantiate(ctx, find_me_spec(256), 0, false);
	if (e) {
		set_ascii(e, 1, ctx->cfg.vendor_id);
		set_ascii(e, 2, ctx->cfg.hw_ver);
		memcpy(e->attrs[3].val, ctx->cfg.sn_bytes, 8);
		set_u8(e, 4, 2); /* Priority + rate controlled */
		set_ascii(e, 10, report_loid(ctx));
		set_ascii(e, 11, report_loid_passwd(ctx));
		set_u8(e, 12, ctx->auth_status >= 0 ? (uint8_t)ctx->auth_status : 0U);
		set_u16(e, 13, 0x0003U);
	}

	/* ME 257: ONU2-G */
	e = mib_instantiate(ctx, find_me_spec(257), 0, false);
	set_ascii(e, 1, ctx->cfg.equipment_id);
	set_u8(e, 2, ctx->cfg.omcc_ver);
	set_u16(e, 3, 1U);
	set_u8(e, 4, 1U); /* AES-128 */
	set_u8(e, 5, 1U);
	set_u16(e, 6, 64U);
	set_u8(e, 7, 8U);
	set_u8(e, 8, 1U);
	set_u16(e, 9, 256U);
	set_u16(e, 11, 0x007fU);
	set_u8(e, 12, 5U);
	set_u16(e, 13, 0x0033U);
	set_u16(e, 14, 1U);

	/* ME 7: Software Image 0 (active/committed) & 1 (standby) */
	e = mib_instantiate(ctx, find_me_spec(7), 0, false);
	set_ascii(e, 1, ctx->cfg.sw_ver_a);
	set_u8(e, 2, 1U);
	set_u8(e, 3, 1U);
	set_u8(e, 4, 1U);

	e = mib_instantiate(ctx, find_me_spec(7), 1, false);
	set_ascii(e, 1, ctx->cfg.sw_ver_b);
	set_u8(e, 2, 0U);
	set_u8(e, 3, 0U);
	set_u8(e, 4, 1U);

	/* ME 5 & ME 6: Cardholder & Circuit Pack (Slot 1 VEIP/GE) */
	e = mib_instantiate(ctx, find_me_spec(5), 0x0101U, false);
	set_u8(e, 1, 47U);
	set_u8(e, 2, 47U);
	set_ascii(e, 4, ctx->cfg.equipment_id);
	set_ascii(e, 5, ctx->cfg.equipment_id);

	e = mib_instantiate(ctx, find_me_spec(6), 0x0101U, false);
	if (e) {
		set_u8(e, 1, 47U);
		set_u8(e, 2, ctx->cfg.ge_ports ? ctx->cfg.ge_ports : 4U);
		memcpy(e->attrs[3].val, ctx->cfg.sn_bytes, 8);
		set_ascii(e, 4, ctx->cfg.hw_ver);
		set_ascii(e, 5, ctx->cfg.vendor_id);
	}

	/* ME 329 & ME 264: VEIP (0x0101) for HGU L3 routing */
	e = mib_instantiate(ctx, find_me_spec(329), 0x0101U, false);
	set_u8(e, 1, 0U);
	set_u8(e, 2, 0U);

	e = mib_instantiate(ctx, find_me_spec(264), 0x0101U, false);
	set_u8(e, 3, 1U); /* Non-OMCI management (VEIP HGU) */

	/* ME 11: PPTP Ethernet UNI (0x0101..0x0104) */
	for (i = 1; i <= (unsigned int)(ctx->cfg.ge_ports ? ctx->cfg.ge_ports : 4U); i++) {
		uint16_t inst = (uint16_t)(0x0100U | i);

		e = mib_instantiate(ctx, find_me_spec(11), inst, false);
		set_u8(e, 1, 47U);
		set_u8(e, 2, 47U);
		set_u8(e, 7, 0x03U);
		set_u16(e, 8, 2000U);
	}

	/* ME 263: ANI-G (0x8001) */
	e = mib_instantiate(ctx, find_me_spec(263), 0x8001U, false);
	set_u8(e, 1, 1U);
	set_u16(e, 2, 8U);
	set_u16(e, 3, 48U);
	set_u8(e, 6, 5U);
	set_u8(e, 7, 9U);
	set_u8(e, 11, 0xffU);
	set_u8(e, 12, 0xffU);
	set_u16(e, 10, (uint16_t)(int16_t)(-9000)); /* -18.0 dBm default */
	set_u16(e, 14, 1250U);                      /* +2.5 dBm default */
	set_u8(e, 15, 0x81U);
	set_u8(e, 16, 0x81U);

	/* ME 262 (T-CONT 0x8001..0x8008), ME 278 (Scheduler), ME 277 (Priority Queues) */
	for (tc = 1; tc <= 8; tc++) {
		uint16_t tcont_id = (uint16_t)(0x8000U | tc);

		e = mib_instantiate(ctx, find_me_spec(262), tcont_id, false);
		set_u16(e, 1, (ctx->cfg.pon_mode == ZTE_PON_MODE_GPON) ?
			      0x00ffU : 0xffffU);
		set_u8(e, 2, 1U);
		set_u8(e, 3, 1U);

		e = mib_instantiate(ctx, find_me_spec(278), tcont_id, false);
		set_u16(e, 1, tcont_id);
		set_u8(e, 3, 1U);

		for (i = 0; i < 8; i++) {
			uint16_t up_q = (uint16_t)(0x8000U | ((tc - 1U) * 8U + i));

			e = mib_instantiate(ctx, find_me_spec(277), up_q, false);
			set_u32(e, 6, ((uint32_t)tcont_id << 16) | (uint16_t)(7U - i));
			set_u16(e, 7, tcont_id);
		}
	}
	for (i = 0; i < 8; i++) {
		uint16_t dn_q = (uint16_t)i;

		e = mib_instantiate(ctx, find_me_spec(277), dn_q, false);
		set_u32(e, 6, (0x0101UL << 16) | (uint16_t)(7U - i));
	}

	/* ME 134: IP Host Config Data */
	e = mib_instantiate(ctx, find_me_spec(134), 1U, false);
	if (e)
		memcpy(e->attrs[2].val, ctx->local_mac, 6);

	/* ME 131: OLT-G */
	mib_instantiate(ctx, find_me_spec(131), 0U, false);

	/* ME 287: OMCI capability list */
	e = mib_instantiate(ctx, find_me_spec(287), 0U, false);
	if (e) {
		struct zte_omci_table *mt = ensure_attr_table(ctx, &e->attrs[1]);

		if (mt) {
			uint16_t row_seq = 0;

			for (i = 0; i < sizeof(g_me_specs) / sizeof(g_me_specs[0]) &&
				    mt->row_count < ZTE_MAX_TABLE_ROWS; i++) {
				uint8_t row[2], key[2];

				if (g_me_specs[i].class_id == 332U &&
				    !omci_enh_sec_active(ctx))
					continue;
				put_be16(row, g_me_specs[i].class_id);
				put_be16(key, row_seq++);
				tbl_insert_sorted(mt, key, 2U, row, 2U);
			}
		}
	}

	/* ME 332: Enhanced Security Control (ITU-T G.987.3 / G.9807.1 10G PON only) */
	if (omci_enh_sec_active(ctx)) {
		e = mib_instantiate(ctx, find_me_spec(332), 0U, false);
		if (e) {
			set_u8(e, 4, (uint8_t)ctx->esc_active_crypto);
			set_u8(e, 9, 1U);
			memset(e->attrs[10].val, 0xff, 16U);
			ensure_attr_table(ctx, &e->attrs[2]);
			ensure_attr_table(ctx, &e->attrs[5]);
			ensure_attr_table(ctx, &e->attrs[6]);
			ensure_attr_table(ctx, &e->attrs[7]);
		}
	}

	/* ME 65529 & ME 65530: CTC Extended ONU Info & LOID Auth */
	e = mib_instantiate(ctx, find_me_spec(65529), 0U, false);
	if (e) {
		memcpy(e->attrs[1].val, op_id, 4);
		set_ascii(e, 2, report_loid(ctx));
		set_ascii(e, 3, report_loid_passwd(ctx));
	}

	e = mib_instantiate(ctx, find_me_spec(65530), 0U, false);
	if (e) {
		memcpy(e->attrs[1].val, op_id, 4);
		set_ascii(e, 2, report_loid(ctx));
		set_ascii(e, 3, report_loid_passwd(ctx));
		set_u8(e, 4, ctx->auth_status >= 0 ? (uint8_t)ctx->auth_status : 0U);
	}
}

void zte_omci_refresh_identity(struct zte_pond_ctx *ctx)
{
	struct zte_omci_me *e;
	uint8_t op_id[4];
	size_t i;

	encode_operator_id(op_id, ctx->cfg.operator_id);

	e = mib_find(ctx, 256, 0);
	if (e) {
		set_ascii(e, 1, ctx->cfg.vendor_id);
		set_ascii(e, 2, ctx->cfg.hw_ver);
		memcpy(e->attrs[3].val, ctx->cfg.sn_bytes, 8);
	}
	refresh_loid_attrs(ctx);

	e = mib_find(ctx, 257, 0);
	if (e) {
		set_ascii(e, 1, ctx->cfg.equipment_id);
		set_u8(e, 2, ctx->cfg.omcc_ver);
	}

	e = mib_find(ctx, 7, 0);
	if (e)
		set_ascii(e, 1, ctx->cfg.sw_ver_a);
	e = mib_find(ctx, 7, 1);
	if (e)
		set_ascii(e, 1, ctx->cfg.sw_ver_b);

	e = mib_find(ctx, 5, 0x0101U);
	if (e) {
		set_ascii(e, 4, ctx->cfg.equipment_id);
		set_ascii(e, 5, ctx->cfg.equipment_id);
	}

	e = mib_find(ctx, 6, 0x0101U);
	if (e) {
		memcpy(e->attrs[3].val, ctx->cfg.sn_bytes, 8);
		set_ascii(e, 4, ctx->cfg.hw_ver);
		set_ascii(e, 5, ctx->cfg.vendor_id);
	}

	e = mib_find(ctx, 65529, 0U);
	if (e)
		memcpy(e->attrs[1].val, op_id, 4);
	e = mib_find(ctx, 65530, 0U);
	if (e)
		memcpy(e->attrs[1].val, op_id, 4);

	e = mib_find(ctx, 134, 1U);
	if (e)
		memcpy(e->attrs[2].val, ctx->local_mac, 6U);

	for (i = 0; i < ZTE_MAX_MIBS; i++) {
		if (!ctx->mibs[i].used)
			continue;
		if (ctx->mibs[i].class_id == 46U)
			memcpy(ctx->mibs[i].attrs[1].val, ctx->local_mac, 6U);
		else if (ctx->mibs[i].class_id == 47U)
			memcpy(ctx->mibs[i].attrs[10].val, ctx->local_mac, 6U);
	}

	if (ctx->esc_auth_state <= 1U) {
		ctx->esc_active_mode = ctx->cfg.enh_row_mode;
		ctx->esc_active_crypto =
			(ctx->cfg.enh_row_mode == ZTE_ENH_ROW_ITU_HMAC_SHA256) ?
			ZTE_ESC_CRYPTO_HMAC_SHA256 : ZTE_ESC_CRYPTO_AES_CMAC_128;
	}
	e = mib_find(ctx, 332, 0U);
	if (omci_enh_sec_active(ctx) && !e) {
		e = mib_instantiate(ctx, find_me_spec(332), 0U, false);
		if (e) {
			set_u8(e, 4, (uint8_t)ctx->esc_active_crypto);
			set_u8(e, 9, 1U);
			memset(e->attrs[10].val, 0xff, 16U);
			ensure_attr_table(ctx, &e->attrs[2]);
			ensure_attr_table(ctx, &e->attrs[5]);
			ensure_attr_table(ctx, &e->attrs[6]);
			ensure_attr_table(ctx, &e->attrs[7]);
		}
	} else if (omci_enh_sec_active(ctx) && e && ctx->esc_auth_state <= 1U) {
		set_u8(e, 4, (uint8_t)ctx->esc_active_crypto);
	} else if (!omci_enh_sec_active(ctx) && e) {
		e->used = false;
	}
}

/*
 * ME 134 attrs 9..11 (current address, mask, gateway) of the management host,
 * so the OLT can read them with a Get. ONU-side values: no MIB data sync bump.
 */
void zte_omci_set_iphost_current(struct zte_pond_ctx *ctx, uint16_t eid,
				 const uint8_t ip[4], const uint8_t mask[4],
				 const uint8_t gw[4])
{
	struct zte_omci_me *e = mib_find(ctx, 134U, eid);

	if (!e)
		return;
	memcpy(e->attrs[9].val, ip, 4U);
	memcpy(e->attrs[10].val, mask, 4U);
	memcpy(e->attrs[11].val, gw, 4U);
}

static bool is_datapath_me(uint16_t class_id)
{
	switch (class_id) {
	case 45:
	case 47:
	case 84:
	case 130:
	case 171:
	case 262:
	case 266:
	case 268:
	case 281:
	case 309:
	case 310:
		return true;
	default:
		return false;
	}
}

static void mark_datapath_dirty(struct zte_pond_ctx *ctx)
{
	uint64_t now = zte_mono_ms();

	if (!ctx->datapath_dirty) {
		ctx->datapath_dirty = true;
		ctx->datapath_first_dirty_ms = now;
	}
	ctx->datapath_due_ms = now + 150ULL;
	if (ctx->datapath_due_ms > ctx->datapath_first_dirty_ms + 400ULL)
		ctx->datapath_due_ms = ctx->datapath_first_dirty_ms + 400ULL;
}

static void copy_trimmed_ascii(const uint8_t *src, size_t len, char *dst,
			       size_t dst_sz)
{
	size_t i, o = 0;

	if (!dst || dst_sz == 0)
		return;
	for (i = 0; i < len && o + 1 < dst_sz; i++) {
		if (src[i] == 0)
			break;
		if (src[i] >= 32 && src[i] <= 126)
			dst[o++] = (char)src[i];
	}
	while (o > 0 && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

static void build_mib_upload_snapshot(struct zte_pond_ctx *ctx)
{
	size_t i;
	bool logged_oversize = false, logged_trunc = false;

	ctx->upload_count = 0;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		uint16_t cur_mask = 0;
		uint8_t cur_vals[26];
		uint8_t cur_len = 0;
		uint8_t aidx;

		if (!e->used)
			continue;
		/* Hide ME 332 from MIB Upload when enhanced security is inactive */
		if (e->class_id == 332 && !omci_enh_sec_active(ctx))
			continue;

		for (aidx = 1; aidx <= ZTE_MAX_ATTRS; aidx++) {
			const struct zte_omci_attr *a = &e->attrs[aidx];

			if (!a->present || !a->upload || a->is_table ||
			    a->len == 0)
				continue;
			if (a->len > 26U) {
				if (!logged_oversize) {
					logged_oversize = true;
					zte_pond_log_event_prio(
						ctx, LOG_WARNING, "omci",
						"MIB upload skipped >26B scalar attr (ME %u.%u attr %u len=%u)",
						(unsigned int)e->class_id,
						(unsigned int)e->entity_id,
						(unsigned int)aidx,
						(unsigned int)a->len);
				}
				continue;
			}

			if (cur_len + a->len > 26U && cur_mask != 0) {
				if (ctx->upload_count < ZTE_MAX_UPLOAD_RECS) {
					struct zte_omci_upload_rec *r =
						&ctx->upload_recs[ctx->upload_count++];
					r->class_id = e->class_id;
					r->entity_id = e->entity_id;
					r->mask = cur_mask;
					memcpy(r->vals, cur_vals, cur_len);
					r->val_len = cur_len;
				} else if (!logged_trunc) {
					logged_trunc = true;
					zte_pond_log_event_prio(
						ctx, LOG_WARNING, "omci",
						"MIB upload snapshot reached %u records; remaining attributes truncated",
						(unsigned int)ZTE_MAX_UPLOAD_RECS);
				}
				cur_mask = 0;
				cur_len = 0;
			}

			memcpy(cur_vals + cur_len, a->val, a->len);
			cur_len = (uint8_t)(cur_len + a->len);
			cur_mask |= attr_bit(aidx);
		}

		if (cur_mask != 0) {
			if (ctx->upload_count < ZTE_MAX_UPLOAD_RECS) {
				struct zte_omci_upload_rec *r =
					&ctx->upload_recs[ctx->upload_count++];
				r->class_id = e->class_id;
				r->entity_id = e->entity_id;
				r->mask = cur_mask;
				memcpy(r->vals, cur_vals, cur_len);
				r->val_len = cur_len;
			} else if (!logged_trunc) {
				logged_trunc = true;
				zte_pond_log_event_prio(
					ctx, LOG_WARNING, "omci",
					"MIB upload snapshot reached %u records; remaining attributes truncated",
					(unsigned int)ZTE_MAX_UPLOAD_RECS);
			}
		}
	}
}

static void apply_table_row_write(struct zte_pond_ctx *ctx,
				  struct zte_omci_me *e, uint8_t idx,
				  const uint8_t *v)
{
	struct zte_omci_attr *a = &e->attrs[idx];
	struct zte_omci_table *t = ensure_attr_table(ctx, a);

	if (!t)
		return;

	if (e->class_id == 332) {
		if (idx == 2U || idx == 7U) {
			if (v[0] == 0U) {
				t->row_count = 0;
			} else {
				if ((idx == 2U || idx == 7U) && v[0] == 1U)
					t->row_count = 0;
				tbl_insert_sorted(t, &v[0], 1U, v, a->len);
			}
			set_u8(e, idx == 2U ? 3U : 8U, 0U);
		} else if (idx == 11U) {
			uint8_t ctrl = v[0] & 0x03U;

			if (ctrl == 0U)
				tbl_insert_sorted(t, &v[1], 1U, v, a->len);
			else if (ctrl == 1U)
				tbl_remove_key(t, &v[1], 1U);
			else if (ctrl == 2U)
				t->row_count = 0;
		}
		return;
	}

	if (e->class_id == 171 && idx == 6U && a->len == 16U) {
		bool del = true;
		unsigned int b;

		for (b = 8U; b < 16U; b++) {
			if (v[b] != 0xffU) {
				del = false;
				break;
			}
		}
		if (del)
			tbl_remove_key(t, v, 8U);
		else
			tbl_insert_sorted(t, v, 8U, v, 16U);
		return;
	}

	if (e->class_id == 281 && ((idx == 9U && a->len == 12U) || (idx == 10U && a->len == 24U))) {
		bool all_zero = true;
		unsigned int b;

		for (b = 4U; b < a->len; b++) {
			if (v[b] != 0U) {
				all_zero = false;
				break;
			}
		}
		if (all_zero)
			tbl_remove_key(t, v, 4U);
		else
			tbl_insert_sorted(t, v, 4U, v, a->len);
		return;
	}

	if (e->class_id == 309 && (idx == 7U || idx == 8U) && a->len == 24U) {
		uint8_t ctrl = (v[0] >> 6) & 0x03U;
		uint8_t rkey[2] = { (uint8_t)(v[0] & 0x3fU), v[1] };

		if (ctrl == 1U)
			tbl_insert_sorted(t, rkey, 2U, v, 24U);
		else if (ctrl == 2U)
			tbl_remove_key(t, rkey, 2U);
		else if (ctrl == 3U)
			t->row_count = 0;
		return;
	}

	if (e->class_id == 310 && ((idx == 6U && a->len == 20U) || (idx == 7U && a->len == 22U))) {
		uint8_t ctrl = (v[0] >> 6) & 0x03U;
		uint8_t rkey[2] = { (uint8_t)(v[0] & 0x3fU), v[1] };

		if (ctrl == 1U)
			tbl_insert_sorted(t, rkey, 2U, v, a->len);
		else if (ctrl == 2U)
			tbl_remove_key(t, rkey, 2U);
		else if (ctrl == 3U)
			t->row_count = 0;
		return;
	}

	tbl_insert_sorted(t, v, a->len >= 8U ? 8U : 2U, v, a->len);
}

static size_t format_omci_resp(uint16_t tci, uint8_t action, uint8_t dev_id,
			       uint16_t class_id, uint16_t entity_id,
			       const uint8_t *body, size_t body_len,
			       uint8_t *tx, size_t tx_cap)
{
	uint8_t mt = (uint8_t)((action & 0x1fU) | 0x20U); /* AK = 1 */

	if (dev_id == 0x0bU) {
		size_t total = 10U + body_len;

		if (body_len > (ZTE_PON_OMCI_MAX_PDU - 10U) || tx_cap < total)
			return 0;
		memset(tx, 0, total);
		put_be16(&tx[0], tci);
		tx[2] = mt;
		tx[3] = 0x0bU;
		put_be16(&tx[4], class_id);
		put_be16(&tx[6], entity_id);
		put_be16(&tx[8], (uint16_t)body_len);
		if (body && body_len > 0)
			memcpy(&tx[10], body, body_len);
		return total;
	}

	if (tx_cap < 44U)
		return 0;
	memset(tx, 0, 44U);
	put_be16(&tx[0], tci);
	tx[2] = mt;
	tx[3] = 0x0aU;
	put_be16(&tx[4], class_id);
	put_be16(&tx[6], entity_id);
	if (body && body_len > 0)
		memcpy(&tx[8], body, body_len > 32U ? 32U : body_len);
	tx[43] = 0x28U;
	return 44U;
}

static size_t resp_result_only(struct zte_pond_ctx *ctx, uint16_t tci,
			       uint8_t action, uint8_t dev_id,
			       uint16_t class_id, uint16_t entity_id,
			       uint8_t res, uint8_t *tx, size_t tx_cap)
{
	ctx->last_tx.valid = true;
	ctx->last_tx.tci = tci;
	ctx->last_tx.class_id = class_id;
	ctx->last_tx.entity_id = entity_id;
	ctx->last_tx.action = action;
	ctx->last_tx.result = res;
	return format_omci_resp(tci, action, dev_id, class_id, entity_id,
				&res, 1U, tx, tx_cap);
}

/*
 * ZWRT FTTR slave marker, vendor-specific ME 65450 instance 0, read-only.
 * Answered to Get only when the OLT is a ZWRT FTTR master. It is not in the
 * MIB: the MIB upload never shows it, and every other action, or a Get from
 * another OLT, gets the answer of any unknown ME.
 *   attr 1: "ZWRT"
 *   attr 2: capability bits, bit 0 = the management VLAN host is wanted
 *   attr 3: MAC of the PON netdev (pon.<vid> inherits it), zero if unknown
 */
#define ZWRT_MARKER_CLASS	65450U
#define ZWRT_MARKER_MASK	0xE000U
#define ZWRT_CAP_MGMT_VLAN	0x0001U

static size_t zwrt_marker_get(struct zte_pond_ctx *ctx, uint16_t tci,
			      uint8_t action, uint8_t dev_id,
			      uint16_t class_id, uint16_t entity_id,
			      uint16_t req_mask, uint8_t *tx, size_t tx_cap)
{
	static const uint8_t zero6[6];
	uint16_t mask = req_mask & ZWRT_MARKER_MASK;
	uint8_t body[32];
	size_t vlen = 0;

	memset(body, 0, sizeof(body));
	body[0] = OMCI_RES_SUCCESS;
	put_be16(&body[1], mask);
	if (mask & attr_bit(1)) {
		memcpy(&body[3U + vlen], "ZWRT", 4U);
		vlen += 4U;
	}
	if (mask & attr_bit(2)) {
		bool want = ctx->cfg.mgmt_vlan == ZTE_MGMT_VLAN_ANY ||
			    (ctx->cfg.mgmt_vlan == ZTE_MGMT_VLAN_AUTO &&
			     ctx->cfg.fttr_slave);

		put_be16(&body[3U + vlen], want ? ZWRT_CAP_MGMT_VLAN : 0U);
		vlen += 2U;
	}
	if (mask & attr_bit(3)) {
		memcpy(&body[3U + vlen],
		       ctx->local_mac_live ? ctx->local_mac : zero6, 6U);
		vlen += 6U;
	}
	ctx->last_tx = (struct zte_pond_last_tx){
		true, tci, class_id, entity_id, action, OMCI_RES_SUCCESS
	};
	if (dev_id == 0x0bU) {
		/* Extended: empty optional/execution masks before the values */
		memmove(&body[7], &body[3], vlen);
		put_be16(&body[3], 0U);
		put_be16(&body[5], 0U);
		return format_omci_resp(tci, action, dev_id, class_id, entity_id,
					body, 7U + vlen, tx, tx_cap);
	}
	return format_omci_resp(tci, action, dev_id, class_id, entity_id,
				body, 32U, tx, tx_cap);
}

/* The OLT sends whole seconds, so a smaller difference says nothing */
#define OLT_TIME_MIN_STEP_S	2

/*
 * ONU-G Synchronize Time: year (2 bytes), month, day, hour, minute, second.
 * ITU-T G.988 §11.2.9.2 leaves local vs UTC unspecified; default to local time
 * matching carrier OLTs unless olt_time_utc is configured.
 */
#define OLT_TIME_MAX_BACKWARD_S	(24LL * 3600LL)
#define OLT_TIME_MAX_FORWARD_S	(5LL * 365LL * 24LL * 3600LL)

/* The caller answers the OLT, main.c takes the link down a bit later */
void zte_olt_reboot_request(struct zte_pond_ctx *ctx)
{
	if (ctx->olt_reboot_due_ms == 0U)
		ctx->olt_reboot_due_ms = zte_mono_ms() +
					 ZTE_OLT_REBOOT_DELAY_MS;
}

/* true when this Reboot may take the link down; counts the allowed ones */
bool zte_olt_reboot_allowed(struct zte_olt_reboot_guard *g, uint64_t now_ms)
{
	if (g->count == 0U || now_ms - g->since_ms >= ZTE_OLT_REBOOT_WINDOW_MS) {
		g->since_ms = now_ms;
		g->count = 0U;
	}
	if (g->count >= ZTE_OLT_REBOOT_MAX)
		return false;
	g->count++;
	return true;
}

static bool olt_time_parse(const uint8_t *p, size_t len, bool utc, time_t *out)
{
	struct tm tm = { 0 }, want;
	uint16_t year;

	if (len < 7U)
		return false;
	year = get_be16(p);
	if (year < 2026U || year > 2037U ||
	    p[2] < 1U || p[2] > 12U || p[3] < 1U || p[3] > 31U ||
	    p[4] > 23U || p[5] > 59U || p[6] > 59U)
		return false;
	tm.tm_year = (int)year - 1900;
	tm.tm_mon = (int)p[2] - 1;
	tm.tm_mday = p[3];
	tm.tm_hour = p[4];
	tm.tm_min = p[5];
	tm.tm_sec = p[6];
	tm.tm_isdst = utc ? 0 : -1;
	want = tm;
	*out = utc ? timegm(&tm) : mktime(&tm);
	/* mktime()/timegm() normalize 30 February into 2 March instead of failing */
	return *out != (time_t)-1 && tm.tm_year == want.tm_year &&
	       tm.tm_mon == want.tm_mon && tm.tm_mday == want.tm_mday &&
	       tm.tm_hour == want.tm_hour && tm.tm_min == want.tm_min &&
	       tm.tm_sec == want.tm_sec;
}

/* There is no RTC, and a bridging ONU may have no route to an NTP server */
static void olt_time_apply(struct zte_pond_ctx *ctx, const uint8_t *p, size_t len)
{
	struct timex tx = { 0 };
	struct timespec ts = { 0 };
	time_t olt, now = time(NULL);
	long long off;

	if (!ctx->cfg.olt_time || !olt_time_parse(p, len, ctx->cfg.olt_time_utc, &olt))
		return;
	off = (long long)olt - (long long)now;
	if (off > -OLT_TIME_MIN_STEP_S && off < OLT_TIME_MIN_STEP_S)
		return;
	/*
	 * Never roll the clock far backward past sysfixtime (breaks TLS/WG/cron)
	 * nor jump far forward on a misconfigured/rogue OLT.
	 */
	if (off < -OLT_TIME_MAX_BACKWARD_S || off > OLT_TIME_MAX_FORWARD_S) {
		zte_pond_log_event(ctx, "omci",
				   "Ignoring out-of-range OLT time offset (%lld s)",
				   off);
		return;
	}
	/* NTP is more precise, and right even when the clock of the OLT is not */
	if (adjtimex(&tx) >= 0 && !(tx.status & STA_UNSYNC))
		return;
	ts.tv_sec = olt;
	if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
		zte_pond_log_event(ctx, "omci", "Setting the clock from the OLT failed: %s",
				   strerror(errno));
		return;
	}
	zte_pond_log_event(ctx, "omci", "Clock set from the OLT, was off by %lld s",
			   -off);
}

int zte_omci_handle_pdu(struct zte_pond_ctx *ctx, const uint8_t *rx,
			size_t rx_len, uint8_t *tx, size_t tx_cap,
			size_t *tx_len_out)
{
	uint16_t tci, class_id, entity_id;
	uint8_t msg_type, action, dev_id;
	bool ar, ak;
	const uint8_t *payload;
	size_t payload_len;

	if (tx_len_out)
		*tx_len_out = 0;
	if (!ctx || !rx || !tx || !tx_len_out)
		return -EINVAL;

	ctx->rx_messages++;

	if (rx_len < 10U) {
		ctx->parse_errors++;
		return -EBADMSG;
	}

	tci = get_be16(&rx[0]);
	msg_type = rx[2];
	ar = (msg_type & 0x40U) != 0;
	ak = (msg_type & 0x20U) != 0;
	action = msg_type & 0x1fU;
	dev_id = rx[3];
	class_id = get_be16(&rx[4]);
	entity_id = get_be16(&rx[6]);

	if (dev_id == 0x0aU) {
		if (rx_len < 40U) {
			ctx->parse_errors++;
			return -EBADMSG;
		}
		payload = &rx[8];
		payload_len = 32U;
	} else if (dev_id == 0x0bU) {
		uint16_t clen = get_be16(&rx[8]);

		if (rx_len < 10U + (size_t)clen) {
			ctx->parse_errors++;
			return -EBADMSG;
		}
		payload = &rx[10];
		payload_len = clen;
	} else {
		ctx->parse_errors++;
		return -EBADMSG;
	}

	/* Ignore upstream echoes or non-AR frames */
	if (ak || !ar)
		return 0;

	if (class_id == 332 && !omci_enh_sec_active(ctx)) {
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_UNKNOWN_ME, tx, tx_cap);
		return 0;
	}

	switch (action) {
	case OMCI_ACT_MIB_RESET:
		zte_omci_mib_reset(ctx);
		mark_datapath_dirty(ctx);
		zte_pond_log_event(ctx, "omci",
				   "MIB Reset completed (TCI=%#06x)",
				   (unsigned int)tci);
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;

	case OMCI_ACT_MIB_UPLOAD: {
		uint8_t body[2];

		build_mib_upload_snapshot(ctx);
		put_be16(body, (uint16_t)ctx->upload_count);
		ctx->last_tx = (struct zte_pond_last_tx){
			true, tci, class_id, entity_id, action, OMCI_RES_SUCCESS
		};
		*tx_len_out = format_omci_resp(tci, action, dev_id, class_id,
					       entity_id, body, 2U, tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_MIB_UPLOAD_NEXT: {
		uint16_t seq;
		uint8_t body[40];
		size_t hdr;

		if (payload_len < 2U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}
		seq = get_be16(payload);
		memset(body, 0, sizeof(body));
		/*
		 * The extended form prefixes the attributes with their length;
		 * the baseline form starts straight at the class.  Both start
		 * with the same class/instance/mask triple after that.
		 */
		hdr = (dev_id == 0x0bU) ? 2U : 0U;
		if (seq < ctx->upload_count) {
			const struct zte_omci_upload_rec *r = &ctx->upload_recs[seq];
			size_t blen = hdr + 6U + r->val_len;

			if (hdr)
				put_be16(&body[0], (uint16_t)r->val_len);
			put_be16(&body[hdr + 0U], r->class_id);
			put_be16(&body[hdr + 2U], r->entity_id);
			put_be16(&body[hdr + 4U], r->mask);
			memcpy(&body[hdr + 6U], r->vals, r->val_len);
			ctx->last_tx = (struct zte_pond_last_tx){
				true, tci, class_id, entity_id, action, OMCI_RES_SUCCESS
			};
			*tx_len_out = format_omci_resp(tci, action, dev_id,
						       class_id, entity_id, body,
						       dev_id == 0x0bU ? blen : 32U,
						       tx, tx_cap);
		} else {
			/* End of MIB: an empty extended content, zero padding for
			 * the fixed-size baseline message. */
			*tx_len_out = format_omci_resp(tci, action, dev_id,
						       class_id, entity_id, body,
						       dev_id == 0x0bU ? 0U : 32U,
						       tx, tx_cap);
		}
		return 0;
	}

	case OMCI_ACT_GET_ALL_ALARMS: {
		uint8_t body[2] = { 0, 0 };

		ctx->last_tx = (struct zte_pond_last_tx){
			true, tci, class_id, entity_id, action, OMCI_RES_SUCCESS
		};
		*tx_len_out = format_omci_resp(tci, action, dev_id, class_id,
					       entity_id, body, 2U, tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_GET_ALL_ALARMS_NEXT: {
		uint8_t body[32] = { 0 };

		*tx_len_out = format_omci_resp(tci, action, dev_id, class_id,
					       entity_id, body,
					       dev_id == 0x0bU ? 5U : 32U,
					       tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_CREATE: {
		const struct me_spec *spec = find_me_spec(class_id);
		struct zte_omci_me *e;
		size_t i;

		if (!spec) {
			/* Tolerate unknown vendor OLT-created MEs gracefully */
			mib_inc_sync(ctx);
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_SUCCESS, tx, tx_cap);
			return 0;
		}
		if (mib_find(ctx, class_id, entity_id)) {
			/* Idempotent re-create: update SBC attributes and succeed */
			e = mib_find(ctx, class_id, entity_id);
		} else {
			e = mib_instantiate(ctx, spec, entity_id, true);
			if (!e) {
				*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
							       class_id, entity_id,
							       OMCI_RES_PROC_ERROR, tx, tx_cap);
				return 0;
			}
		}

		for (i = 0; spec->attrs[i].index != 0; i++) {
			const struct attr_spec *as = &spec->attrs[i];

			if (as->create == CREATE_NONE || as->is_table)
				continue;
			if ((size_t)as->create_offset + as->length <= payload_len)
				memcpy(e->attrs[as->index].val,
				       payload + as->create_offset, as->length);
		}

		/* Populate ONU MAC in bridge MEs (ME 46 companion of ME 45, ME 47 attr 10) */
		if (class_id == 45U) {
			struct zte_omci_me *br = mib_find(ctx, 46U, entity_id);

			if (!br)
				br = mib_instantiate(ctx, find_me_spec(46U), entity_id, true);
			if (br)
				memcpy(br->attrs[1].val, ctx->local_mac, 6U);
		} else if (class_id == 47U) {
			memcpy(e->attrs[10].val, ctx->local_mac, 6U);
		}

		mib_inc_sync(ctx);
		if (is_datapath_me(class_id))
			mark_datapath_dirty(ctx);
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_DELETE: {
		struct zte_omci_me *e = mib_find(ctx, class_id, entity_id);
		size_t i;

		if (e && e->olt_created) {
			for (i = 1; i <= ZTE_MAX_ATTRS; i++) {
				int16_t tidx = e->attrs[i].tbl_idx;

				if (tidx >= 0 && (size_t)tidx < ZTE_MAX_TABLE_SLOTS)
					memset(&ctx->tables[tidx], 0,
					       sizeof(ctx->tables[tidx]));
			}
			memset(e, 0, sizeof(*e));
		}
		if (class_id == 45U) {
			struct zte_omci_me *br = mib_find(ctx, 46U, entity_id);

			if (br && br->olt_created)
				memset(br, 0, sizeof(*br));
		}
		mib_inc_sync(ctx);
		if (is_datapath_me(class_id))
			mark_datapath_dirty(ctx);
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_SET: {
		struct zte_omci_me *e = mib_find_aliased(ctx, class_id, entity_id);
		uint16_t mask;
		const uint8_t *content;
		size_t content_len, off = 0;
		bool run_esc_s1 = false, run_esc_s2 = false;
		uint8_t idx;

		if (payload_len < 2U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}
		mask = get_be16(payload);
		content = payload + 2U;
		content_len = payload_len - 2U;

		if (!e) {
			const struct me_spec *spec = find_me_spec(class_id);

			if (spec) {
				e = mib_instantiate(ctx, spec, entity_id, true);
			} else {
				mib_inc_sync(ctx);
				*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
							       class_id, entity_id,
							       OMCI_RES_SUCCESS, tx, tx_cap);
				return 0;
			}
		}
		if (!e) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_UNKNOWN_INST, tx, tx_cap);
			return 0;
		}

		/* Pass 1: validate attribute bounds */
		for (idx = 1U; idx <= ZTE_MAX_ATTRS; idx++) {
			struct zte_omci_attr *a;

			if (!(mask & attr_bit(idx)))
				continue;
			a = &e->attrs[idx];
			if (!a->present || off + a->len > content_len) {
				*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
							       class_id, entity_id,
							       OMCI_RES_PARAM_ERROR, tx, tx_cap);
				return 0;
			}
			if (class_id == 332 && (idx == 3U || idx == 8U) &&
			    content[off] > 1U) {
				*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
							       class_id, entity_id,
							       OMCI_RES_PARAM_ERROR, tx, tx_cap);
				return 0;
			}
			off += a->len;
		}

		/* Pass 2: commit mutations */
		off = 0;
		for (idx = 1U; idx <= ZTE_MAX_ATTRS; idx++) {
			struct zte_omci_attr *a;
			const uint8_t *v;

			if (!(mask & attr_bit(idx)))
				continue;
			a = &e->attrs[idx];
			v = content + off;
			off += a->len;

			if (a->is_table || (class_id == 332 && (idx == 2U || idx == 7U || idx == 11U))) {
				apply_table_row_write(ctx, e, idx, v);
			} else {
				memcpy(a->val, v, a->len);
				if (class_id == 332 && idx == 3U && v[0] == 1U)
					run_esc_s1 = true;
				if (class_id == 332 && idx == 8U && v[0] == 1U)
					run_esc_s2 = true;
				if (class_id == 131) {
					if (idx == 1U)
						copy_trimmed_ascii(v, 4U, ctx->olt_vendor_id,
								   sizeof(ctx->olt_vendor_id));
					else if (idx == 2U) {
						bool was = use_fttr_loid(ctx);
						bool claimed = ctx->olt_is_zwrt_fttr;

						copy_trimmed_ascii(v, 20U, ctx->olt_equipment_id,
								   sizeof(ctx->olt_equipment_id));
						/* Before the master reads the LOID */
						ctx->olt_is_zwrt_fttr =
							strcmp(ctx->olt_equipment_id, "ZWRT-FTTR") == 0;
						if (ctx->olt_is_zwrt_fttr && !claimed &&
						    !ctx->cfg.fttr_slave)
							zte_pond_log_event(ctx, "auth",
									   "OLT says it is a ZWRT FTTR master, but fttr_slave is off: keeping the carrier LOID");
						if (use_fttr_loid(ctx) != was) {
							refresh_loid_attrs(ctx);
							zte_pond_log_event(ctx, "auth",
									   "OLT is %sa ZWRT FTTR master: reporting the %s LOID",
									   use_fttr_loid(ctx) ? "" : "not ",
									   use_fttr_loid(ctx) ? "FTTR" : "carrier");
						}
					}
					else if (idx == 3U)
						copy_trimmed_ascii(v, 14U, ctx->olt_version,
								   sizeof(ctx->olt_version));
				}
				if ((class_id == 256 && idx == 12U) ||
				    (class_id == 65530 && idx == 4U) ||
				    (class_id == 65529 && idx == 4U)) {
					ctx->auth_status = (int)v[0];
					ctx->auth_status_dirty = true;
					zte_pond_log_event_prio(
						ctx,
						v[0] >= 2U ? LOG_WARNING :
						(v[0] == 1U ? LOG_NOTICE : LOG_INFO),
						"auth",
						"OLT set auth status=%u (%s) via ME %u",
						(unsigned int)v[0],
						zte_auth_meaning_str((int)v[0]),
						(unsigned int)class_id);
				}
			}
		}

		if (run_esc_s1 && !me332_run_step1(ctx, e)) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PROC_ERROR, tx, tx_cap);
			return 0;
		}
		if (run_esc_s2 && !me332_run_step2(ctx, e)) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PROC_ERROR, tx, tx_cap);
			return 0;
		}

		mib_inc_sync(ctx);
		if (is_datapath_me(class_id))
			mark_datapath_dirty(ctx);
		/* IP options / static address of the management host */
		if (class_id == 134U)
			ctx->mgmt_dirty = true;
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_SET_TABLE: {
		struct zte_omci_me *e = mib_find_aliased(ctx, class_id, entity_id);
		uint16_t mask;
		uint8_t idx, target_idx = 0;
		unsigned int bits = 0;
		struct zte_omci_attr *a;
		size_t off;

		if (!e || payload_len < 2U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_UNKNOWN_INST, tx, tx_cap);
			return 0;
		}
		mask = get_be16(payload);
		for (idx = 1U; idx <= ZTE_MAX_ATTRS; idx++) {
			if (mask & attr_bit(idx)) {
				bits++;
				target_idx = idx;
			}
		}
		if (bits != 1U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}
		a = &e->attrs[target_idx];
		if (!a->present || !a->is_table || a->len == 0U ||
		    (payload_len - 2U) == 0U || ((payload_len - 2U) % a->len) != 0U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}
		for (off = 2U; off < payload_len; off += a->len)
			apply_table_row_write(ctx, e, target_idx, payload + off);

		mib_inc_sync(ctx);
		if (is_datapath_me(class_id))
			mark_datapath_dirty(ctx);
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_GET:
	case OMCI_ACT_GET_CURRENT_DATA: {
		struct zte_omci_me *e = mib_find_aliased(ctx, class_id, entity_id);
		uint16_t req_mask, ret_mask = 0, unexec_mask = 0, opt_mask = 0;
		uint8_t body[ZTE_PON_OMCI_MAX_PDU];
		size_t max_vals, vlen = 0;
		uint8_t idx, res;

		if (payload_len < 2U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}
		if (action == OMCI_ACT_GET && class_id == ZWRT_MARKER_CLASS &&
		    entity_id == 0U && ctx->olt_is_zwrt_fttr) {
			*tx_len_out = zwrt_marker_get(ctx, tci, action, dev_id,
						      class_id, entity_id,
						      get_be16(payload), tx, tx_cap);
			return 0;
		}
		if (!e) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						        find_me_spec(class_id) ?
						       OMCI_RES_UNKNOWN_INST : OMCI_RES_UNKNOWN_ME,
						       tx, tx_cap);
			return 0;
		}

		/* Refresh dynamic ONU2-G SysUpTime (10ms ticks) */
		if (e->class_id == 257)
			set_u32(e, 10, (uint32_t)(zte_mono_ms() / 10ULL));

		req_mask = get_be16(payload);
		/* Refresh live ANI-G optical RX/TX power (attr 10/14) when polled */
		if (e->class_id == 263 && (req_mask & (attr_bit(10) | attr_bit(14))))
			(void)anig_read_and_encode_ddm(ctx, e, NULL);
		max_vals = (dev_id == 0x0bU) ? (ZTE_PON_OMCI_MAX_PDU - 20U) : 25U;
		memset(body, 0, dev_id == 0x0bU ? 16U : 32U);

		for (idx = 1U; idx <= ZTE_MAX_ATTRS; idx++) {
			uint16_t bit = attr_bit(idx);
			const struct zte_omci_attr *a;

			if (!(req_mask & bit))
				continue;
			a = &e->attrs[idx];
			if (!a->present) {
				opt_mask |= bit;
				continue;
			}
			if (a->is_table) {
				const struct zte_omci_table *t = zte_omci_get_table(ctx, e, idx);
				size_t r, snap_off = 0;

				if (vlen + 4U > max_vals) {
					unexec_mask |= bit;
					continue;
				}
				if (t) {
					for (r = 0; r < t->row_count; r++) {
						if (snap_off + t->rows[r].data_len <= sizeof(ctx->snap_bytes)) {
							memcpy(ctx->snap_bytes + snap_off,
							       t->rows[r].data,
							       t->rows[r].data_len);
							snap_off += t->rows[r].data_len;
						}
					}
				}
				ctx->has_table_snap = true;
				ctx->snap_class_id = class_id;
				ctx->snap_entity_id = entity_id;
				ctx->snap_mask = bit;
				ctx->snap_len = snap_off;
				put_be32(&body[3U + vlen], (uint32_t)snap_off);
				vlen += 4U;
				ret_mask |= bit;
			} else {
				if (vlen + a->len > max_vals) {
					unexec_mask |= bit;
					continue;
				}
				memcpy(&body[3U + vlen], a->val, a->len);
				vlen += a->len;
				ret_mask |= bit;
			}
		}

		res = (opt_mask || unexec_mask) ? OMCI_RES_ATTR_FAILED : OMCI_RES_SUCCESS;
		body[0] = res;
		put_be16(&body[1], ret_mask);

		ctx->last_tx = (struct zte_pond_last_tx){
			true, tci, class_id, entity_id, action, res
		};

		if (dev_id == 0x0bU) {
			/*
			 * Extended Get response layout is
			 *   result(1) | attribute mask(2) | optional-attribute
			 *   mask(2) | execution mask(2) | values
			 * i.e. the two extra masks sit BEFORE the values. The
			 * baseline format instead pins them to fixed trailing
			 * offsets, which is why this branch had them appended
			 * after the values: an OLT that parses the extended form
			 * then reads our first four value bytes as the masks and
			 * every attribute is shifted by four.
			 */
			if (vlen > 0U)
				memmove(&body[7], &body[3], vlen);
			put_be16(&body[3], opt_mask);
			put_be16(&body[5], unexec_mask);
			*tx_len_out = format_omci_resp(tci, action, dev_id,
						       class_id, entity_id,
						       body, 7U + vlen, tx, tx_cap);
		} else {
			if (res == OMCI_RES_ATTR_FAILED) {
				put_be16(&body[28], opt_mask);
				put_be16(&body[30], unexec_mask);
			}
			*tx_len_out = format_omci_resp(tci, action, dev_id,
						       class_id, entity_id,
						       body, 32U, tx, tx_cap);
		}
		return 0;
	}

	case OMCI_ACT_GET_NEXT: {
		uint16_t req_mask, seq;
		size_t chunk_max, off, rem, copy_n;
		uint8_t body[ZTE_PON_OMCI_MAX_PDU];

		if (payload_len < 4U) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}
		req_mask = get_be16(&payload[0]);
		seq = get_be16(&payload[2]);

		if (!ctx->has_table_snap || ctx->snap_class_id != class_id ||
		    ctx->snap_entity_id != entity_id || ctx->snap_mask != req_mask) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}

		chunk_max = (dev_id == 0x0bU) ? (ZTE_PON_OMCI_MAX_PDU - 16U) : 29U;
		off = (size_t)seq * chunk_max;
		if (off >= ctx->snap_len && !(seq == 0U && ctx->snap_len == 0U)) {
			*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
						       class_id, entity_id,
						       OMCI_RES_PARAM_ERROR, tx, tx_cap);
			return 0;
		}

		rem = (off < ctx->snap_len) ? (ctx->snap_len - off) : 0U;
		copy_n = rem > chunk_max ? chunk_max : rem;

		memset(body, 0, dev_id == 0x0bU ? (3U + copy_n) : 32U);
		body[0] = OMCI_RES_SUCCESS;
		put_be16(&body[1], req_mask);
		if (copy_n > 0U)
			memcpy(&body[3], ctx->snap_bytes + off, copy_n);

		ctx->last_tx = (struct zte_pond_last_tx){
			true, tci, class_id, entity_id, action, OMCI_RES_SUCCESS
		};
		*tx_len_out = format_omci_resp(tci, action, dev_id, class_id,
					       entity_id, body,
					       dev_id == 0x0bU ? (3U + copy_n) : 32U,
					       tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_TEST: {
		uint8_t test_type = (payload_len >= 1U) ? payload[0] : 0x07U;

		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		if (class_id == 263U && test_type == 0x07U) {
			uint8_t tlv[15];
			struct zte_omci_me *anig = mib_find_aliased(ctx, 263U, entity_id);
			bool live = anig_read_and_encode_ddm(ctx, anig, tlv);

			mib_queue_test_result(ctx, tci, dev_id, class_id,
					      entity_id, tlv, sizeof(tlv));
			zte_pond_log_event(ctx, "omci",
					   "ANI-G Test(0x07) -> queued TestResult (TCI=%#06x, ddm=%s)",
					   (unsigned int)tci, live ? "live" : "default");
		} else if (class_id == 256U && test_type == 0x07U) {
			static const uint8_t ok_res[1] = { 0x55U };

			mib_queue_test_result(ctx, tci, dev_id, class_id,
					      entity_id, ok_res, sizeof(ok_res));
		}
		return 0;
	}

	case OMCI_ACT_SYNC_TIME: {
		/* ITU-T G.988 §11.2.9.2: Result (1B) + Success_results (1B = 0x00) */
		static const uint8_t sync_body[2] = { OMCI_RES_SUCCESS, 0x00U };

		if (class_id == 256U && entity_id == 0U)
			olt_time_apply(ctx, payload, payload_len);
		ctx->last_tx = (struct zte_pond_last_tx){
			true, tci, class_id, entity_id, action, OMCI_RES_SUCCESS
		};
		*tx_len_out = format_omci_resp(tci, action, dev_id, class_id,
					       entity_id, sync_body, sizeof(sync_body),
					       tx, tx_cap);
		return 0;
	}

	case OMCI_ACT_REBOOT:
		/*
		 * Huawei OLTs send this right after O5 when the last session
		 * did not end cleanly, then wait about 70 s for the ONU to go
		 * away before they deactivate it. Answer now, main.c registers
		 * the ONU again once the response is out.
		 */
		if (class_id == 256U && entity_id == 0U)
			zte_olt_reboot_request(ctx);
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;

	default:
		/* Benign Software Image acks */
		*tx_len_out = resp_result_only(ctx, tci, action, dev_id,
					       class_id, entity_id,
					       OMCI_RES_SUCCESS, tx, tx_cap);
		return 0;
	}
}
