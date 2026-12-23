// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host unit test for the RoomPON wire helpers (rp_proto.c). Build:
 *   make -f Makefile.standalone test_zte_roompon_proto
 * Expected bytes follow the stock layouts cited in rp_proto.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "rp_proto.h"

static int fails;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", \
	__FILE__, __LINE__, #c); fails++; } } while (0)

static void t_names(void)
{
	CHECK(!strcmp(rp_event_name(5), "ID_FTTR_WANLEDSTATUS_MASTER_TO_SLAVE"));
	CHECK(!strcmp(rp_event_name(31), "ID_FTTR_MF_CMDREQ_M_TO_S"));
	CHECK(rp_event_name(24) == NULL);
	CHECK(rp_event_name(99) == NULL);
	CHECK(rp_event_by_name("32/ID_FTTR_MF_CMDRESP_S_TO_M") == 32);
	CHECK(rp_event_by_name("ID_FTTR_SEND_ROOMPON_MASTEROUI_ANDSN") == 13);
	/* AV5 P3N3 numbers this 38; the name decides, not the number. */
	CHECK(rp_event_by_name("38/ID_FTTR_SLAVE_UPLINKTYPE_MASTER_TO_SLAVE") == 38);
	CHECK(rp_event_by_name("44/ID_FTTR_ZSCP_PERF_DATA_SLAVE_AND_MASTER") == 44);
	CHECK(rp_event_by_name("46/ID_FTTR_CUSTOMIZE_END") == 46);
	CHECK(rp_event_name(37) == NULL && rp_event_name(40) == NULL);
	CHECK(rp_binary_cmpt_default_len == 31);
}

static void t_frame(void)
{
	static const char js[] = "{\"a\":1}";
	uint8_t buf[64];
	struct rp_frame f;

	rp_frame_header(buf, RP_TYPE_JSON, strlen(js));
	memcpy(buf + 5, js, strlen(js));
	/* u32 BE length counts the type byte (AV5 lm_Post_resp 0x186ec). */
	CHECK(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 8);
	CHECK(buf[4] == 1);
	CHECK(rp_frame_parse(buf, 4, RP_MAX_FRAME, &f) == 0);
	CHECK(rp_frame_parse(buf, 11, RP_MAX_FRAME, &f) == 0);
	CHECK(rp_frame_parse(buf, 12, RP_MAX_FRAME, &f) == 12);
	CHECK(f.type == 1 && f.flags == 0 && f.len == 7 && !memcmp(f.payload, js, 7));
	buf[0] = 0x7f;
	CHECK(rp_frame_parse(buf, 12, RP_MAX_FRAME, &f) == -1);
	memset(buf, 0, 5);
	CHECK(rp_frame_parse(buf, 5, RP_MAX_FRAME, &f) == -1);
}

static void t_stock_zlib_frame(void)
{
	/*
	 * Stock PA_JSON_Sender_to_PlugC(compress=1) + fttr_fill_compressed_json_buf
	 * (verified on live CMCC G1615 V3.0.6P2T2 and AV5 V3.0.6P3N3):
	 *   be32(2 + zlen) | 0x01 | 0x00 | zlib(json + NUL) | NUL pad to strlen(json)+5
	 */
	static const char js[] =
		"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":"
		"\"ROOMPON_SLAVE_REPORT_CAP\",\"MAC\":\"00:11:22:12:34:56\","
		"\"SlaveApiCapInStr\":[\"ID_FTTR_WANLEDSTATUS_MASTER_TO_SLAVE\","
		"\"ID_FTTR_MF_CMDREQ_M_TO_S\",\"ID_FTTR_MF_CMDRESP_S_TO_M\"],"
		"\"BinaryCmptlist\":[\"ID_FTTR_REPORT_SLAVE_BR0_ADDRESS\","
		"\"ID_FTTR_MF_CMDREQ_M_TO_S\",\"ID_FTTR_MF_CMDRESP_S_TO_M\"]}}";
	uint8_t wire[1024], z[512];
	uLongf zl = sizeof(z);
	size_t jlen = strlen(js), total = jlen + 5, ol, pad;
	struct rp_frame f;
	char *out;
	int used;

	CHECK(compress2(z, &zl, (const Bytef *)js, jlen + 1, 9) == Z_OK);
	CHECK(total <= sizeof(wire) && 6 + zl < total);
	memset(wire, 0, total);
	rp_frame_header(wire, RP_TYPE_JSON, 1 + zl);
	wire[5] = 0x00;
	memcpy(wire + 6, z, zl);

	used = rp_frame_parse(wire, total, RP_MAX_FRAME, &f);
	CHECK(used == (int)(6 + zl));
	CHECK(f.type == RP_TYPE_ZLIB && (f.flags & RP_FRAME_F_STOCK_ZLIB));
	CHECK(f.len == zl && f.payload == wire + 6);
	out = rp_inflate(f.payload, f.len, RP_MAX_INFLATE, &ol);
	CHECK(out && ol == jlen && !strcmp(out, js));
	free(out);
	pad = rp_stock_zlib_pad_len(ol, (size_t)used);
	CHECK(pad == total - (size_t)used);

	/* Legacy type 0 + zlib still parses cleanly without the stock flag. */
	rp_frame_header(wire, RP_TYPE_ZLIB, zl);
	memcpy(wire + 5, z, zl);
	used = rp_frame_parse(wire, 5 + zl, RP_MAX_FRAME, &f);
	CHECK(used == (int)(5 + zl) && f.type == RP_TYPE_ZLIB && f.flags == 0);
	out = rp_inflate(f.payload, f.len, RP_MAX_INFLATE, &ol);
	CHECK(out && ol == jlen && !strcmp(out, js));
	free(out);

	/* Empty type 1 + 0x00 frame fails inflate rather than passing empty JSON. */
	rp_frame_header(wire, RP_TYPE_JSON, 1);
	wire[5] = 0x00;
	used = rp_frame_parse(wire, 6, RP_MAX_FRAME, &f);
	CHECK(used == 6 && f.type == RP_TYPE_ZLIB && f.len == 0);
	CHECK(rp_inflate(f.payload, f.len, RP_MAX_INFLATE, &ol) == NULL);
}

static void t_zlib(void)
{
	static const char js[] =
		"{\"rpcMethod\":\"Post\",\"parameter\":{\"CmdType\":"
		"\"ROOMPON_SLAVE_REPORT_CAP\",\"MAC\":\"001122334455\"}}";
	uint8_t z[512];
	uLongf zl = sizeof(z);
	size_t ol;
	char *out;
	uint8_t *d;
	size_t dl;

	/* Stock: compress2(level 9) of strlen + 1 (fttr_fill_compressed_json_buf). */
	CHECK(compress2(z, &zl, (const Bytef *)js, sizeof(js), 9) == Z_OK);
	out = rp_inflate(z, zl, RP_MAX_INFLATE, &ol);
	CHECK(out && ol == strlen(js) && !strcmp(out, js));
	free(out);
	CHECK(rp_inflate(z, zl, 16, &ol) == NULL);	/* over the cap */
	CHECK(rp_inflate(z, zl / 2, RP_MAX_INFLATE, &ol) == NULL); /* truncated */
	d = rp_deflate(js, &dl);
	CHECK(d != NULL);
	out = rp_inflate(d, dl, RP_MAX_INFLATE, &ol);
	CHECK(out && !strcmp(out, js));
	free(out);
	free(d);
}

static void t_bomb(void)
{
	size_t n = 4 * 1024 * 1024, ol;
	char *big = malloc(n + 1);
	uint8_t *d;
	size_t dl;

	memset(big, 'a', n);
	big[n] = '\0';
	d = rp_deflate(big, &dl);
	CHECK(d && dl < 64 * 1024);
	CHECK(rp_inflate(d, dl, RP_MAX_INFLATE, &ol) == NULL);
	free(d);
	free(big);
}

static void t_events(void)
{
	static const uint8_t sev[] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x00, 0x00, 0x00, 0x20, '{', '}',
	};
	struct rp_sevent ev;
	uint8_t led[4], *m;
	size_t ml, bl;
	uint32_t e;
	const uint8_t *b;
	uint16_t seq;

	CHECK(rp_sevent_parse(sev, sizeof(sev), &ev) == 0);
	CHECK(ev.mac[5] == 0x55 && ev.event == 32 && ev.len == 2);
	CHECK(rp_sevent_parse(sev, 9, &ev) == -1);

	rp_build_wanled(led, 1);
	m = rp_mevent_build(5, led, 4, 0x0102, &ml);
	/* u32 BE event + body + u16 BE seq (AV5 FTTR_Binary_Msg_Send). */
	{
		static const uint8_t want[] = {
			0, 0, 0, 5, 1, 0, 0, 0, 0x01, 0x02,
		};
		CHECK(ml == sizeof(want) && !memcmp(m, want, ml));
	}
	CHECK(rp_mevent_parse(m, ml, &e, &b, &bl, &seq) == 0);
	CHECK(e == 5 && bl == 4 && b[0] == 1 && seq == 0x0102);
	free(m);
}

static void t_pushes(void)
{
	uint8_t mesh[RP_MESHCFG_LEN], ouisn[RP_OUISN_LEN], li[RP_LINKINFO_LEN];

	rp_build_meshcfg(mesh, 1);
	CHECK(mesh[2] == 1 && mesh[0] == 0 && mesh[1] == 0 && mesh[3] == 0);
	CHECK(!memcmp(mesh + 28, "OBJ_MESHCFG_ID", 14) && mesh[42] == 0);
	CHECK(mesh[124] == 1);
	rp_build_meshcfg(mesh, 0);
	CHECK(mesh[124] == 0);

	rp_build_ouisn(ouisn, "AABBCC", "SN0123456789");
	CHECK(!strcmp((char *)ouisn, "AABBCC"));
	CHECK(!strcmp((char *)ouisn + 9, "SN0123456789"));
	rp_build_ouisn(ouisn, "123456789ABC", NULL);
	CHECK(ouisn[8] == 0 && ouisn[9] == 0);

	rp_build_linkinfo(li);
	CHECK(!memcmp(li, "1;\0", 3) && li[31] == 0);
}

static void t_mac_hex(void)
{
	uint8_t mac[6], *h;
	char s12[13], s17[18];
	size_t hl;

	CHECK(rp_mac_parse("a0B1c2D3e4F5", mac) == 0);
	rp_mac_fmt12(mac, s12);
	rp_mac_fmt17(mac, s17);
	CHECK(!strcmp(s12, "A0B1C2D3E4F5") && !strcmp(s17, "a0:b1:c2:d3:e4:f5"));
	CHECK(rp_mac_parse("a0:b1:c2:d3:e4:f5", mac) == 0);
	CHECK(rp_mac_parse("a0-b1-c2-d3-e4", mac) == -1);
	CHECK(rp_mac_parse("a0b1c2d3e4f5aa", mac) == -1);
	CHECK(rp_mac_parse("zz0000000000", mac) == -1);
	h = rp_hex_decode("01 02:ff", &hl);
	CHECK(h && hl == 3 && h[2] == 0xff);
	free(h);
	CHECK(rp_hex_decode("0", &hl) == NULL);
}

static void t_image(void)
{
	uint8_t h[0x240];

	memset(h, 0, sizeof(h));
	memcpy(h, "\x99\x99\x99\x99\x44\x44\x44\x44\x55\x55\x55\x55", 12);
	strcpy((char *)h + 0x180, "ZXHN G1615 UNI V3.0.6P4N2");
	CHECK(rp_check_stock_image(h, sizeof(h), "G1615") == 0);
	CHECK(rp_check_stock_image(h, sizeof(h), "G7615") == -2);
	CHECK(rp_check_stock_image(h, 0x100, "G1615") == -1);
	h[0] = 0;
	CHECK(rp_check_stock_image(h, sizeof(h), "G1615") == -1);
}

static void t_zscp_req(void)
{
	static const char *const kv[] = {
		"MAC", "A0B1C2D3E4F5",
		"SSID", "a\"b\\c\x01",
	};
	char *js;

	/* lowercase "parameter", string id, string values (G1615 sub_284FC/sub_2844C) */
	js = rp_zscp_req_build("zwrt7", "GET_FSU_INFO", "7", kv, 1);
	CHECK(js && !strcmp(js, "{\"id\":\"zwrt7\",\"jsonrpc\":\"2.0\",\"parameter\":"
			  "{\"CmdType\":\"GET_FSU_INFO\",\"SequenceId\":\"7\","
			  "\"MAC\":\"A0B1C2D3E4F5\"}}"));
	free(js);
	js = rp_zscp_req_build("i", "GET_EX_STA_INFO", "8", NULL, 0);
	CHECK(js && !strcmp(js, "{\"id\":\"i\",\"jsonrpc\":\"2.0\",\"parameter\":"
			  "{\"CmdType\":\"GET_EX_STA_INFO\",\"SequenceId\":\"8\"}}"));
	free(js);
	/* escaping: quote, backslash, control character */
	js = rp_zscp_req_build("i", "SET_FSU_WLAN_SSID_INFO", "9", kv + 2, 1);
	CHECK(js && strstr(js, "\"SSID\":\"a\\\"b\\\\c\\u0001\"}}") != NULL);
	free(js);
	CHECK(rp_zscp_req_build(NULL, "X", "1", NULL, 0) == NULL);
}

static void t_zscp_body(void)
{
	static const char js[] = "{\n\t\"errCode\":\t\"0\",\n\t\"result\":\t{}\n}";
	uint8_t wire[512], z[512];
	uLongf zl = sizeof(z);
	size_t ol;
	char *out;

	/* plain: cJSON_Print text, no NUL (G1615 sub_29D60) */
	out = rp_zscp_body_text((const uint8_t *)js, strlen(js), RP_MAX_INFLATE, &ol);
	CHECK(out && ol == strlen(js) && !strcmp(out, js));
	free(out);
	/* a trailing NUL is tolerated, an embedded one is not */
	memcpy(wire, js, sizeof(js));
	out = rp_zscp_body_text(wire, sizeof(js), RP_MAX_INFLATE, &ol);
	CHECK(out && ol == strlen(js));
	free(out);
	wire[3] = 0;
	CHECK(rp_zscp_body_text(wire, sizeof(js), RP_MAX_INFLATE, &ol) == NULL);
	/* compressed: 0x00 + compress2(level 9) of the text without NUL */
	CHECK(compress2(z, &zl, (const Bytef *)js, strlen(js), 9) == Z_OK);
	wire[0] = 0;
	memcpy(wire + 1, z, zl);
	out = rp_zscp_body_text(wire, zl + 1, RP_MAX_INFLATE, &ol);
	CHECK(out && ol == strlen(js) && !strcmp(out, js));
	free(out);
	CHECK(rp_zscp_body_text(wire, zl / 2, RP_MAX_INFLATE, &ol) == NULL);
	CHECK(rp_zscp_body_text(wire, 1, RP_MAX_INFLATE, &ol) == NULL);
	CHECK(rp_zscp_body_text(wire, 0, RP_MAX_INFLATE, &ol) == NULL);
	CHECK(rp_zscp_body_text((const uint8_t *)js, strlen(js), 8, &ol) == NULL);
}

static void t_zscp_ssid_check(void)
{
	const char *err = NULL;
#define KV(...) ((const char *const[]){ __VA_ARGS__ })
#define NKV(...) (sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *) / 2)
#define OK(...) CHECK(rp_zscp_check_ssid_set(KV(__VA_ARGS__), NKV(__VA_ARGS__), &err) == 0)
#define BAD(...) CHECK(rp_zscp_check_ssid_set(KV(__VA_ARGS__), NKV(__VA_ARGS__), &err) == -1)

	OK("SSIDIndex", "1", "SSID", "home");
	OK("SSIDIndex", "5", "ENCRYPT", "3", "PWD", "12345678");
	OK("SSIDIndex", "2", "Enable", "0", "SSIDAdvertisementEnabled", "false");
	BAD("SSID", "home");					/* no SSIDIndex */
	BAD("SSIDIndex", "0", "SSID", "home");
	BAD("SSIDIndex", "x", "SSID", "home");
	BAD("SSIDIndex", "1");					/* nothing to set */
	BAD("SSIDIndex", "1", "SSID", "");
	BAD("SSIDIndex", "1", "SSID", "123456789012345678901234567890123");
	BAD("SSIDIndex", "1", "ENCRYPT", "5");			/* WEP, not in 0x6AEB8 */
	BAD("SSIDIndex", "1", "ENCRYPT", "6");
	BAD("SSIDIndex", "1", "ENCRYPT", "14");
	BAD("SSIDIndex", "1", "PWD", "12345678");		/* ignored without ENCRYPT */
	BAD("SSIDIndex", "1", "ENCRYPT", "0", "PWD", "12345678");
	BAD("SSIDIndex", "1", "ENCRYPT", "3", "PWD", "1234567");
	BAD("SSIDIndex", "1", "Enable", "true");
	BAD("SSIDIndex", "1", "SSIDAdvertisementEnabled", "1");
	BAD("SSIDIndex", "1", "CmdList", "x");			/* not allowed */
	BAD("SSIDIndex", "1", "ENCRYPT", "00");		/* slave compares "0" */
	BAD("SSIDIndex", "1", "ENCRYPT", "01", "PWD", "12345678");
	BAD("SSIDIndex", "01", "SSID", "home");
	CHECK(err != NULL);
#undef KV
#undef NKV
#undef OK
#undef BAD
}

#define KV(...) ((const char *const[]){ __VA_ARGS__ })
#define NKV(...) (sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *) / 2)

static void t_zscp_radio_check(void)
{
	const char *err = NULL;
#define OK(...) CHECK(rp_zscp_check_radio_set(KV(__VA_ARGS__), NKV(__VA_ARGS__), &err) == 0)
#define BAD(...) CHECK(rp_zscp_check_radio_set(KV(__VA_ARGS__), NKV(__VA_ARGS__), &err) == -1)
	OK("RadioType", "2.4G", "Enable", "1");
	OK("RadioType", "5G", "TransmitPower", "60");
	OK("RadioType", "5G", "Channel", "36", "FrequencyWidth", "80M");
	OK("RadioType", "5G", "Channel", "165", "FrequencyWidth", "20M");
	OK("RadioType", "2.4G", "Channel", "0");
	BAD("RadioType", "ALL", "Enable", "1");
	BAD("RadioType", "2.4G");				/* nothing to set */
	BAD("RadioType", "2.4G", "Channel", "14");
	BAD("RadioType", "2.4G", "FrequencyWidth", "80M");
	BAD("RadioType", "5G", "Channel", "100");
	BAD("RadioType", "5G", "Channel", "165", "FrequencyWidth", "40M");
	BAD("RadioType", "5G", "Channel", "149", "FrequencyWidth", "160M");
	BAD("RadioType", "5G", "TransmitPower", "50");
	BAD("RadioType", "5G", "Enable", "true");
	BAD("RadioType", "5G", "Channel", "036");
	CHECK(err != NULL);
#undef OK
#undef BAD
}

static void t_mf_check(void)
{
	const char *err = NULL;
#define OK(cmd, ...) CHECK(rp_mf_check(cmd, KV(__VA_ARGS__), NKV(__VA_ARGS__), 8, &err) == 0)
#define BAD(cmd, ...) CHECK(rp_mf_check(cmd, KV(__VA_ARGS__), NKV(__VA_ARGS__), 8, &err) == -1)
	CHECK(!strcmp(rp_radio_type_norm("all"), "ALL"));
	CHECK(!strcmp(rp_radio_type_norm("2.4g"), "2.4G"));
	CHECK(rp_radio_type_norm("2G") == NULL && rp_radio_type_norm(NULL) == NULL);
	OK("GET_FU_RADIO_INFO", "RadioType", "ALL");
	BAD("GET_FU_RADIO_INFO", "Enable", "1");		/* RadioType required */
	BAD("GET_WIFI_NEIGHBOR", "RadioType", "6G");
	OK("SET_FU_WIFI_INFO", "SSIDIndex", "1", "SSID", "home", "ENCRYPT", "4",
	   "PWD", "12345678");
	OK("SET_FU_WIFI_INFO", "SSIDIndex", "5", "Standard", "11ac");
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "1", "Standard", "11ac");
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "9", "SSID", "home");
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "1", "ENCRYPT", "0");	/* MF 1 = open */
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "1", "ENCRYPT", "6");
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "1", "Enable", "true");
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "1", "SSIDAdvertisementEnabled", "1");
	BAD("SET_FU_WIFI_INFO", "SSIDIndex", "1", "Foo", "1");
	OK("SET_FU_RADIO_INFO", "RadioType", "ALL", "Enable", "1");
	BAD("SET_FU_RADIO_INFO", "RadioType", "ALL", "Channel", "6");
	BAD("SET_FU_RADIO_INFO", "Enable", "1");
	OK("SET_FU_RADIO_INFO", "RadioType", "5G", "Standard", "11be", "FrequencyWidth", "160M");
	OK("SET_FU_RADIO_INFO", "RadioType", "2.4G", "Standard", "11be", "FrequencyWidth", "40M");
	BAD("SET_FU_RADIO_INFO", "RadioType", "2.4G", "FrequencyWidth", "80M");
	BAD("SET_FU_RADIO_INFO", "RadioType", "2.4G", "FrequencyWidth", "160M");
	OK("SET_FU_WIFI_TIMER", "StartTime", "8:00", "EndTime", "24:00", "Enable", "1",
	   "ControlCycle", "Day");
	BAD("SET_FU_WIFI_TIMER", "StartTime", "25:00", "EndTime", "8:00", "Enable", "1");
	BAD("SET_FU_WIFI_TIMER", "StartTime", "8:00", "EndTime", "9:00");
	OK("SET_FU_LOCKNET_INFO", "LockStatus", "1", "LockReason", "0");
	BAD("SET_FU_LOCKNET_INFO", "LockStatus", "1");
	BAD("SET_FU_LOCKNET_INFO", "LockStatus", "01", "LockReason", "0");
	OK("SET_FU_GUEST_SSID", "RadioType", "2.4G", "Duration", "60", "Enable", "1");
	BAD("SET_FU_GUEST_SSID", "RadioType", "2.4G", "Duration", "2000");
	OK("GET_SFU_INFO", "RadioType", "5G");
	BAD("GET_SFU_INFO", "RadioType", "x");
	CHECK(err != NULL);
#undef OK
#undef BAD
}

static void t_perf(void)
{
	static const uint8_t b[] = { 1, 2, 3, 4, 5, 6, 0, 0, 0, 19, 0x0a, 0x01, 0x41 };
	const uint8_t *msg;
	size_t mlen;
	uint32_t field;

	CHECK(rp_perf_parse(b, sizeof(b), &field, &msg, &mlen) == 0);
	CHECK(field == 19 && mlen == 3 && msg == b + 10);
	CHECK(rp_perf_parse(b, 9, &field, &msg, &mlen) == -1);
	CHECK(rp_perf_parse(b, 10, &field, &msg, &mlen) == 0 && mlen == 0);
}

int main(void)
{
	t_names();
	t_frame();
	t_stock_zlib_frame();
	t_zlib();
	t_bomb();
	t_events();
	t_pushes();
	t_mac_hex();
	t_image();
	t_zscp_req();
	t_zscp_body();
	t_zscp_ssid_check();
	t_zscp_radio_check();
	t_mf_check();
	t_perf();
	if (fails) {
		fprintf(stderr, "%d failure(s)\n", fails);
		return 1;
	}
	printf("test_proto: all passed\n");
	return 0;
}
