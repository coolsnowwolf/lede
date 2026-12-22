/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_upgrade_main.c - Streaming ZMesh Node Firmware Upgrade Helper (zmesh-upgrade)
 *
 * Modes:
 *   1. tp       <node_id> <ip> <fw_path> <state_json> [pass_file]
 *      Streams a firmware image directly to a TP-Link EasyMesh RE over HTTP/80:
 *      login (or set_password on -40405) -> DS firmware_upgrade URL ->
 *      streaming multipart/form-data upload -> parse error_code & wait_time.
 *   2. tp-check <node_id> <ip> <state_json> [pass_file]
 *      Non-destructive dry-run: verifies reachability, auth (stok), and
 *      firmware_upgrade upload URL negotiation without flashing.
 *   3. serve    <bind_ip> <port> <token> <fw_path> <timeout_sec>
 *      Ephemeral one-shot HTTP/1.1 file server for ZMesh Agent sysupgrade pull.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define TP_DEFAULT_ENC_PWD "0wL8r6hc9TefbwK"
#define TP_ORG_KEY         "RDpbLfCPsJZ7fiv"
#define TP_ORG_DICT \
	"yLwVl0zKqws7LgKPRQ84Mdt708T1qQ3Ha7xv3H7NyU84p21BriUWBU43odz3iP4r" \
	"BL3cD02KZciXTysVXiV8ngg6vL48rPJyAUw0HurW20xqxv9aYb4M9wK1Ae0wlro5" \
	"10qXeU07kV57fQMc8L6aLgMLwygtc0F10a0Dg70TOoouyFhdysuRMO51yY5ZlOZZ" \
	"LEal1h0t9YQW0Ko7oBwmCAHoic4HYbUyVeU3sfQ1xtXcPcf1aT303wAQhv66qzW"

#define UPGRADE_BOUNDARY   "---------------------------7e01a52b3c4d59"
#define IO_CHUNK_SZ        32768

static void json_escape(const char *src, char *dst, size_t dst_sz)
{
	size_t o = 0;
	if (!dst || dst_sz == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	for (size_t i = 0; src[i] != '\0' && o + 2 < dst_sz; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c == '"' || c == '\\') {
			if (o + 3 >= dst_sz)
				break;
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c >= 0x20U && c != 0x7FU) {
			dst[o++] = (char)c;
		} else {
			dst[o++] = ' ';
		}
	}
	dst[o] = '\0';
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void write_state(const char *state_path, const char *node_id, const char *proto,
			const char *stage, bool active, bool ok, int progress,
			uint64_t sent_bytes, uint64_t total_bytes, int wait_time,
			const char *msg, const char *err)
{
	char tmp_path[256];
	char j_nid[64], j_proto[32], j_stage[32], j_msg[256], j_err[192];
	FILE *fp;

	if (!state_path || !state_path[0])
		return;
	snprintf(tmp_path, sizeof(tmp_path), "%.230s.tmp.%d", state_path, (int)getpid());
	fp = fopen(tmp_path, "wb");
	if (!fp)
		return;

	json_escape(node_id, j_nid, sizeof(j_nid));
	json_escape(proto, j_proto, sizeof(j_proto));
	json_escape(stage, j_stage, sizeof(j_stage));
	json_escape(msg, j_msg, sizeof(j_msg));
	json_escape(err, j_err, sizeof(j_err));

	fprintf(fp,
		"{\"node_id\":\"%s\",\"proto\":\"%s\",\"stage\":\"%s\","
		"\"active\":%s,\"ok\":%s,\"progress\":%d,"
		"\"sent_bytes\":%llu,\"total_bytes\":%llu,\"wait_time\":%d,"
		"\"message\":\"%s\",\"error\":\"%s\",\"ts\":%lld}\n",
		j_nid, j_proto, j_stage,
		active ? "true" : "false",
		ok ? "true" : "false",
		progress,
		(unsigned long long)sent_bytes,
		(unsigned long long)total_bytes,
		wait_time,
		j_msg, j_err,
		(long long)time(NULL));
	fclose(fp);
	(void)rename(tmp_path, state_path);
}

static void tp_org_auth_pwd(const char *plain, char *out, size_t out_sz)
{
	const char *b = TP_ORG_KEY;
	const char *dict = TP_ORG_DICT;
	size_t la = strlen(plain);
	size_t lb = strlen(b);
	size_t ld = strlen(dict);
	size_t n = (la > lb) ? la : lb;

	if (n >= out_sz)
		n = out_sz - 1;
	for (size_t i = 0; i < n; i++) {
		unsigned int k = (i < la) ? (unsigned char)plain[i] : 187U;
		unsigned int l = (i < lb) ? (unsigned char)b[i] : 187U;
		out[i] = dict[(k ^ l) % ld];
	}
	out[n] = '\0';
}

static int tcp_connect_timeout(const char *ip, uint16_t port, int timeout_sec)
{
	struct sockaddr_in sa;
	int fd, flags, rc;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1)
		return -EINVAL;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;

	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
	if (rc < 0 && errno != EINPROGRESS) {
		int err = -errno;
		close(fd);
		return err;
	}
	if (rc < 0) {
		fd_set wfds;
		struct timeval tv;
		int soerr = 0;
		socklen_t slen = sizeof(soerr);

		FD_ZERO(&wfds);
		FD_SET(fd, &wfds);
		tv.tv_sec = timeout_sec;
		tv.tv_usec = 0;
		rc = select(fd + 1, NULL, &wfds, NULL, &tv);
		if (rc <= 0) {
			close(fd);
			return (rc == 0) ? -ETIMEDOUT : -errno;
		}
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) < 0 || soerr != 0) {
			close(fd);
			return soerr ? -soerr : -ECONNREFUSED;
		}
	}

	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

	struct timeval io_tv;
	io_tv.tv_sec = timeout_sec;
	io_tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv));
	return fd;
}

static int send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;
	while (off < len) {
		ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -EPIPE;
		off += (size_t)n;
	}
	return 0;
}

static int recv_http_response(int fd, char *out, size_t out_sz, int *http_status)
{
	size_t total = 0;
	char *hdr_end = NULL;
	long content_len = -1;

	if (http_status)
		*http_status = 0;
	if (!out || out_sz < 2)
		return -EINVAL;

	while (total + 1 < out_sz) {
		ssize_t n = recv(fd, out + total, out_sz - 1 - total, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (total > 0 && hdr_end != NULL)
				break;
			return -errno;
		}
		if (n == 0)
			break;
		total += (size_t)n;
		out[total] = '\0';

		if (!hdr_end) {
			hdr_end = strstr(out, "\r\n\r\n");
			if (hdr_end) {
				if (http_status)
					(void)sscanf(out, "HTTP/%*d.%*d %d", http_status);
				const char *cl = strcasestr(out, "\r\nContent-Length:");
				if (cl && cl < hdr_end)
					content_len = strtol(cl + 17, NULL, 10);
			}
		}
		if (hdr_end && content_len >= 0) {
			size_t body_got = total - (size_t)((hdr_end + 4) - out);
			if (body_got >= (size_t)content_len)
				break;
		}
	}
	out[total] = '\0';
	return (int)total;
}

static const char *http_body_ptr(const char *resp)
{
	const char *p = strstr(resp, "\r\n\r\n");
	return p ? (p + 4) : resp;
}

static bool json_get_int(const char *js, const char *key, int *val_out)
{
	char pat[64];
	const char *p;
	char *endp = NULL;
	long v;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(js, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (*p == '"')
		p++;
	errno = 0;
	v = strtol(p, &endp, 10);
	if (endp == p || errno != 0)
		return false;
	*val_out = (int)v;
	return true;
}

static bool json_get_str(const char *js, const char *key, char *dst, size_t dst_sz)
{
	char pat[64];
	const char *p;
	size_t o = 0;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(js, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (*p != '"')
		return false;
	p++;
	while (*p && *p != '"' && o + 1 < dst_sz) {
		if (*p == '\\' && p[1] != '\0') {
			p++;
			if (*p == '/' || *p == '"' || *p == '\\')
				dst[o++] = *p;
		} else {
			dst[o++] = *p;
		}
		p++;
	}
	dst[o] = '\0';
	return o > 0;
}

static int tp_http_post_json(const char *ip, const char *path, const char *body,
			     char *resp, size_t resp_sz, int *http_status)
{
	char hdr[512];
	int fd, rc;
	size_t blen = strlen(body);

	fd = tcp_connect_timeout(ip, 80, 10);
	if (fd < 0)
		return fd;

	int hlen = snprintf(hdr, sizeof(hdr),
		"POST %s HTTP/1.1\r\n"
		"Host: %s\r\n"
		"Content-Type: application/json; charset=UTF-8\r\n"
		"Content-Length: %zu\r\n"
		"Connection: close\r\n\r\n",
		path, ip, blen);
	if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
		close(fd);
		return -ENOSPC;
	}

	rc = send_all(fd, hdr, (size_t)hlen);
	if (rc == 0)
		rc = send_all(fd, body, blen);
	if (rc == 0)
		rc = recv_http_response(fd, resp, resp_sz, http_status);
	close(fd);
	return rc;
}

static const char *tp_upgrade_err_desc(int code)
{
	switch (code) {
	case 0:
		return "固件校验通过，节点正在刷写并重启";
	case -40202:
	case -40203:
	case -40210:
		return "固件文件格式无效或参数错误";
	case -50101:
	case -50102:
	case -50103:
	case -50104:
	case -50105:
		return "固件校验失败（机型不匹配、文件损坏或非官方固件）";
	case -40401:
		return "节点登录会话失效，请重试";
	default:
		return "节点拒绝该固件包（请核对固件型号与硬件版本）";
	}
}

static void read_and_unlink_pass(const char *pass_file, char *plain, size_t plain_sz)
{
	plain[0] = '\0';
	if (!pass_file || !pass_file[0])
		return;
	FILE *fp = fopen(pass_file, "rb");
	if (fp) {
		size_t n = fread(plain, 1, plain_sz - 1, fp);
		fclose(fp);
		plain[n] = '\0';
		while (n > 0 && (plain[n - 1] == '\n' || plain[n - 1] == '\r'))
			plain[--n] = '\0';
	}
	(void)unlink(pass_file);
}

struct tp_upg_scratch {
	char plain_pwd[128];
	char enc_pwd[160];
	char req_body[320];
	char resp[8192];
	char stok[128];
	char upg_url[256];
	char ds_path[256];
	char msg_buf[384];
	char part_hdr[256];
	char part_ftr[128];
	char http_hdr[768];
};

static int run_tp_upgrade(const char *node_id, const char *ip, const char *fw_path,
			  const char *state_path, const char *pass_file, bool dry_run)
{
	struct tp_upg_scratch *sc;
	int http_status = 0;
	int err_code = -1, sub_code = 0;
	int ret = 1;
	uint64_t total_bytes = 0;
	struct stat st;

	sc = (struct tp_upg_scratch *)calloc(1U, sizeof(*sc));
	if (!sc) {
		if (!dry_run && fw_path)
			(void)unlink(fw_path);
		return 1;
	}

	read_and_unlink_pass(pass_file, sc->plain_pwd, sizeof(sc->plain_pwd));

	if (!dry_run) {
		if (!fw_path || stat(fw_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 65536) {
			write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
				    0, 0, 0, 0, "", "上传的固件文件不存在或体积过小");
			if (fw_path)
				(void)unlink(fw_path);
			goto out;
		}
		total_bytes = (uint64_t)st.st_size;
	}

	write_state(state_path, node_id, "tplink-easymesh", "auth", true, false,
		    5, 0, total_bytes, 0, "正在连接节点并认证升级通道...", "");

	if (sc->plain_pwd[0] != '\0')
		tp_org_auth_pwd(sc->plain_pwd, sc->enc_pwd, sizeof(sc->enc_pwd));
	else
		snprintf(sc->enc_pwd, sizeof(sc->enc_pwd), "%s", TP_DEFAULT_ENC_PWD);

	snprintf(sc->req_body, sizeof(sc->req_body),
		 "{\"method\":\"do\",\"login\":{\"password\":\"%s\"}}", sc->enc_pwd);
	if (tp_http_post_json(ip, "/", sc->req_body, sc->resp, sizeof(sc->resp), &http_status) < 0) {
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", "无法连接 TP-Link 节点 HTTP(80) 接口，请检查节点是否在线");
		if (!dry_run && fw_path)
			(void)unlink(fw_path);
		goto out;
	}

	const char *body = http_body_ptr(sc->resp);
	if (!json_get_str(body, "stok", sc->stok, sizeof(sc->stok))) {
		bool has_code = json_get_int(body, "code", &sub_code);
		if (has_code && sub_code == -40405 && sc->plain_pwd[0] == '\0') {
			/* Factory-unset password on EasyMesh RE: initialize per TP-Link mapWifisonUpgradeStart */
			snprintf(sc->req_body, sizeof(sc->req_body),
				 "{\"method\":\"do\",\"set_password\":{\"password\":\"%s\"}}",
				 TP_DEFAULT_ENC_PWD);
			if (tp_http_post_json(ip, "/", sc->req_body, sc->resp, sizeof(sc->resp), &http_status) >= 0) {
				body = http_body_ptr(sc->resp);
				(void)json_get_str(body, "stok", sc->stok, sizeof(sc->stok));
			}
		}
	}

	if (sc->stok[0] == '\0') {
		if (sc->plain_pwd[0] != '\0')
			snprintf(sc->msg_buf, sizeof(sc->msg_buf),
				 "TP-Link 节点管理密码认证失败（HTTP %d），请核对密码", http_status);
		else
			snprintf(sc->msg_buf, sizeof(sc->msg_buf),
				 "节点已设置独立管理密码（HTTP %d），请在弹窗中填写管理密码后重试", http_status);
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", sc->msg_buf);
		if (!dry_run && fw_path)
			(void)unlink(fw_path);
		goto out;
	}

	write_state(state_path, node_id, "tplink-easymesh", "request_url", true, false,
		    12, 0, total_bytes, 0, "认证通过，正在申请节点固件上传通道...", "");

	snprintf(sc->ds_path, sizeof(sc->ds_path), "/stok=%s/ds", sc->stok);
	if (tp_http_post_json(ip, sc->ds_path,
			      "{\"system\":{\"firmware_upgrade\":{\"type\":\"0\"}},\"method\":\"do\"}",
			      sc->resp, sizeof(sc->resp), &http_status) < 0) {
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", "申请节点固件上传通道失败（连接中断）");
		if (!dry_run && fw_path)
			(void)unlink(fw_path);
		goto out;
	}

	body = http_body_ptr(sc->resp);
	err_code = -1;
	(void)json_get_int(body, "error_code", &err_code);
	if (err_code != 0 || !json_get_str(body, "url", sc->upg_url, sizeof(sc->upg_url)) ||
	    sc->upg_url[0] != '/') {
		snprintf(sc->msg_buf, sizeof(sc->msg_buf),
			 "节点拒绝开启固件上传通道 (error_code=%d)", err_code);
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", sc->msg_buf);
		if (!dry_run && fw_path)
			(void)unlink(fw_path);
		goto out;
	}

	if (dry_run) {
		snprintf(sc->msg_buf, sizeof(sc->msg_buf),
			 "探针校验通过：已获取上传通道 %s（未刷写）", sc->upg_url);
		write_state(state_path, node_id, "tplink-easymesh", "done", false, true,
			    100, 0, 0, 0, sc->msg_buf, "");
		ret = 0;
		goto out;
	}

	/* Step 3: Stream multipart/form-data upload to /stok=<stok><upg_url> */
	int ph_len = snprintf(sc->part_hdr, sizeof(sc->part_hdr),
		"--%s\r\n"
		"Content-Disposition: form-data; name=\"fileName\"; filename=\"firmware.bin\"\r\n"
		"Content-Type: application/octet-stream\r\n\r\n",
		UPGRADE_BOUNDARY);
	int pf_len = snprintf(sc->part_ftr, sizeof(sc->part_ftr), "\r\n--%s--\r\n", UPGRADE_BOUNDARY);
	uint64_t content_len = (uint64_t)ph_len + total_bytes + (uint64_t)pf_len;

	int hh_len = snprintf(sc->http_hdr, sizeof(sc->http_hdr),
		"POST /stok=%s%s HTTP/1.1\r\n"
		"Host: %s\r\n"
		"Content-Type: multipart/form-data; boundary=%s\r\n"
		"Content-Length: %llu\r\n"
		"Connection: close\r\n\r\n",
		sc->stok, sc->upg_url, ip, UPGRADE_BOUNDARY,
		(unsigned long long)content_len);
	if (ph_len <= 0 || pf_len <= 0 || hh_len <= 0 || (size_t)hh_len >= sizeof(sc->http_hdr)) {
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", "构造上传请求头失败");
		(void)unlink(fw_path);
		goto out;
	}

	int fd = tcp_connect_timeout(ip, 80, 15);
	if (fd < 0) {
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", "建立固件上传连接失败");
		(void)unlink(fw_path);
		goto out;
	}

	/* Allow longer send/recv window during firmware upload and MD5 validation */
	struct timeval long_tv;
	long_tv.tv_sec = 90;
	long_tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &long_tv, sizeof(long_tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &long_tv, sizeof(long_tv));

	FILE *fp = fopen(fw_path, "rb");
	if (!fp) {
		close(fd);
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    0, 0, total_bytes, 0, "", "打开暂存固件文件失败");
		(void)unlink(fw_path);
		goto out;
	}

	write_state(state_path, node_id, "tplink-easymesh", "uploading", true, false,
		    15, 0, total_bytes, 0, "正在向节点传输固件...", "");

	int rc = send_all(fd, sc->http_hdr, (size_t)hh_len);
	if (rc == 0)
		rc = send_all(fd, sc->part_hdr, (size_t)ph_len);

	uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SZ);
	if (!buf)
		rc = -ENOMEM;

	uint64_t sent = 0;
	int last_pct = 15;
	while (rc == 0 && sent < total_bytes) {
		size_t want = IO_CHUNK_SZ;
		if (total_bytes - sent < want)
			want = (size_t)(total_bytes - sent);
		size_t nr = fread(buf, 1, want, fp);
		if (nr == 0) {
			rc = ferror(fp) ? -EIO : 0;
			break;
		}
		rc = send_all(fd, buf, nr);
		if (rc != 0)
			break;
		sent += nr;
		int pct = 15 + (int)((sent * 75ULL) / (total_bytes ? total_bytes : 1ULL));
		if (pct > 90)
			pct = 90;
		if (pct >= last_pct + 2 || sent == total_bytes) {
			last_pct = pct;
			write_state(state_path, node_id, "tplink-easymesh", "uploading", true, false,
				    pct, sent, total_bytes, 0, "正在向节点传输固件...", "");
		}
	}

	free(buf);
	fclose(fp);
	(void)unlink(fw_path);

	if (rc == 0)
		rc = send_all(fd, sc->part_ftr, (size_t)pf_len);
	if (rc != 0) {
		close(fd);
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    last_pct, sent, total_bytes, 0, "", "向节点传输固件中断，请重试");
		goto out;
	}

	write_state(state_path, node_id, "tplink-easymesh", "verifying", true, false,
		    94, total_bytes, total_bytes, 0, "固件已传完，等待节点校验包头与签名...", "");

	rc = recv_http_response(fd, sc->resp, sizeof(sc->resp), &http_status);
	close(fd);
	if (rc <= 0) {
		write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
			    94, total_bytes, total_bytes, 0, "", "等待节点校验响应超时");
		goto out;
	}

	body = http_body_ptr(sc->resp);
	err_code = -1;
	int wait_time = 120;
	bool has_err = json_get_int(body, "error_code", &err_code);
	(void)json_get_int(body, "wait_time", &wait_time);
	if (wait_time < 30 || wait_time > 600)
		wait_time = 120;

	if (has_err && err_code == 0) {
		snprintf(sc->msg_buf, sizeof(sc->msg_buf),
			 "节点已校验通过并开始写入固件，预计约 %d 秒后重启上线，请勿断电", wait_time);
		write_state(state_path, node_id, "tplink-easymesh", "flashing", false, true,
			    100, total_bytes, total_bytes, wait_time, sc->msg_buf, "");
		ret = 0;
		goto out;
	}

	if (has_err)
		snprintf(sc->msg_buf, sizeof(sc->msg_buf), "%s (error_code=%d)",
			 tp_upgrade_err_desc(err_code), err_code);
	else
		snprintf(sc->msg_buf, sizeof(sc->msg_buf), "节点返回未知响应 (HTTP %d)", http_status);
	write_state(state_path, node_id, "tplink-easymesh", "error", false, false,
		    94, total_bytes, total_bytes, 0, "", sc->msg_buf);

out:
	memset(sc, 0, sizeof(*sc));
	free(sc);
	return ret;
}

struct serve_scratch {
	char expect_req[160];
	char req[1024];
	char hdr[256];
};

/* Ephemeral one-shot HTTP/1.1 file server for ZMesh Agent sysupgrade pull */
static int run_serve_once(const char *bind_ip, int port, const char *token,
			  const char *fw_path, int timeout_sec)
{
	struct stat st;
	struct serve_scratch *sc;
	if (stat(fw_path, &st) != 0 || !S_ISREG(st.st_mode))
		return 1;

	sc = (struct serve_scratch *)calloc(1U, sizeof(*sc));
	if (!sc)
		return 1;

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		free(sc);
		return 1;
	}

	int one = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (!bind_ip || !bind_ip[0] || strcmp(bind_ip, "0.0.0.0") == 0)
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
	else if (inet_pton(AF_INET, bind_ip, &sa.sin_addr) != 1)
		sa.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 2) < 0) {
		close(lfd);
		free(sc);
		return 1;
	}

	snprintf(sc->expect_req, sizeof(sc->expect_req), "GET /fw/%s ", token);

	time_t deadline = time(NULL) + ((timeout_sec > 5 && timeout_sec <= 300) ? timeout_sec : 90);
	bool served = false;
	while (!served) {
		time_t now = time(NULL);
		if (now >= deadline)
			break;
		fd_set rfds;
		struct timeval tv;
		FD_ZERO(&rfds);
		FD_SET(lfd, &rfds);
		tv.tv_sec = deadline - now;
		tv.tv_usec = 0;
		int sr = select(lfd + 1, &rfds, NULL, NULL, &tv);
		if (sr <= 0)
			break;

		int cfd = accept(lfd, NULL, NULL);
		if (cfd < 0)
			continue;

		struct timeval ctv = { .tv_sec = 30, .tv_usec = 0 };
		(void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &ctv, sizeof(ctv));
		(void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &ctv, sizeof(ctv));

		ssize_t nr = recv(cfd, sc->req, sizeof(sc->req) - 1, 0);
		if (nr > 0) {
			sc->req[nr] = '\0';
			if (strncmp(sc->req, sc->expect_req, strlen(sc->expect_req)) == 0) {
				FILE *fp = fopen(fw_path, "rb");
				if (fp) {
					int hl = snprintf(sc->hdr, sizeof(sc->hdr),
						"HTTP/1.1 200 OK\r\n"
						"Content-Type: application/octet-stream\r\n"
						"Content-Length: %llu\r\n"
						"Connection: close\r\n\r\n",
						(unsigned long long)st.st_size);
					if (hl > 0 && send_all(cfd, sc->hdr, (size_t)hl) == 0) {
						uint8_t *buf = (uint8_t *)malloc(IO_CHUNK_SZ);
						if (buf) {
							size_t r;
							while ((r = fread(buf, 1, IO_CHUNK_SZ, fp)) > 0) {
								if (send_all(cfd, buf, r) != 0)
									break;
							}
							free(buf);
							served = true;
						}
					}
					fclose(fp);
				}
			} else {
				static const char forbidden[] =
					"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
				(void)send_all(cfd, forbidden, sizeof(forbidden) - 1);
			}
		}
		close(cfd);
	}

	close(lfd);
	free(sc);
	(void)unlink(fw_path);
	return served ? 0 : 1;
}

static void print_usage(FILE *fp)
{
	fprintf(fp,
		"Usage:\n"
		"  zmesh-upgrade tp       <node_id> <ip> <fw_path> <state_json> [pass_file]\n"
		"  zmesh-upgrade tp-check <node_id> <ip> <state_json> [pass_file]\n"
		"  zmesh-upgrade serve    <bind_ip> <port> <token> <fw_path> <timeout_sec>\n");
}

int main(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	if (argc < 2) {
		print_usage(stderr);
		return 2;
	}
	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		print_usage(stdout);
		return 0;
	}

	if (strcmp(argv[1], "tp") == 0 && argc >= 6) {
		const char *pass_file = (argc >= 7) ? argv[6] : NULL;
		return run_tp_upgrade(argv[2], argv[3], argv[4], argv[5], pass_file, false);
	}
	if (strcmp(argv[1], "tp-check") == 0 && argc >= 5) {
		const char *pass_file = (argc >= 6) ? argv[5] : NULL;
		return run_tp_upgrade(argv[2], argv[3], NULL, argv[4], pass_file, true);
	}
	if (strcmp(argv[1], "serve") == 0 && argc >= 7) {
		return run_serve_once(argv[2], atoi(argv[3]), argv[4], argv[5], atoi(argv[6]));
	}
	print_usage(stderr);
	return 2;
}
