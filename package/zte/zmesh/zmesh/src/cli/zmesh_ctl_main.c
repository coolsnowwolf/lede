/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_ctl_main.c — Cross-Platform ZMesh CLI (Unix Domain Socket JSON-RPC)
 */
#include "zmesh_common.h"
#include "zmeshd_ipc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int send_rpc(const char *sock_path, const char *payload)
{
	int fd;
	struct sockaddr_un addr;
	char *buf;
	ssize_t n;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		fprintf(stderr, "zmesh-ctl: socket error: %s\n", strerror(errno));
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	{
		size_t slen = strlen(sock_path);
		if (slen >= sizeof(addr.sun_path)) {
			(void)close(fd);
			return 1;
		}
		memcpy(addr.sun_path, sock_path, slen + 1U);
	}

	if (connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
		fprintf(stderr, "zmesh-ctl: connect %s failed: %s\n",
			sock_path, strerror(errno));
		(void)close(fd);
		return 2;
	}

	{
		size_t plen = strlen(payload), woff = 0U;
		while (woff < plen) {
			ssize_t w = write(fd, payload + woff, plen - woff);
			if (w < 0) {
				if (errno == EINTR)
					continue;
				(void)close(fd);
				return 3;
			}
			if (w == 0)
				break;
			woff += (size_t)w;
		}
	}

	buf = (char *)malloc(ZMESH_IPC_MAX_RESP);
	if (!buf) {
		(void)close(fd);
		return 4;
	}
	{
		size_t total = 0U;
		bool done = false;

		while (!done) {
			if (total >= ZMESH_IPC_MAX_RESP - 1U) {
				buf[total] = '\0';
				fputs(buf, stdout);
				total = 0U;
			}
			n = read(fd, buf + total, ZMESH_IPC_MAX_RESP - 1U - total);
			if (n < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (n == 0)
				break;
			if (memchr(buf + total, '\n', (size_t)n) != NULL)
				done = true;
			total += (size_t)n;
		}
		if (total > 0U) {
			buf[total] = '\0';
			fputs(buf, stdout);
		}
	}
	free(buf);
	(void)close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	const char *sock = ZMESH_DEFAULT_SOCK_PATH;
	int argi = 1;
	static char req[4096];

	if (argi + 1 < argc && strcmp(argv[argi], "--sock") == 0) {
		sock = argv[argi + 1];
		argi += 2;
	}
	if (argi >= argc || strcmp(argv[argi], "--help") == 0) {
		printf("Usage: zmesh-ctl [--sock PATH] "
		       "<status|dashboard|roam-status|modules|reload-modules|nodes|sync [SSID]|pair [start|stop]|node-action AL_MAC ACTION [EXTRA_JSON]|adopt HOST [--proto PROTO] [--user USER] [--pass PASS] [--port PORT] [--mac AL_MAC] [PROFILE]|roam STA_MAC [DST_BSSID]|mod-call MODULE PARAMS_JSON|--version>\n");
		return 0;
	}
	if (strcmp(argv[argi], "--version") == 0) {
		printf("zmesh-ctl %s\n", ZMESH_VERSION_STR);
		return 0;
	}
	if (strcmp(argv[argi], "status") == 0) {
		return send_rpc(sock, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.status\"}\n");
	}
	if (strcmp(argv[argi], "dashboard") == 0) {
		return send_rpc(sock, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.dashboard\"}\n");
	}
	if (strcmp(argv[argi], "modules") == 0) {
		return send_rpc(sock, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.modules.list\"}\n");
	}
	if (strcmp(argv[argi], "reload-modules") == 0) {
		return send_rpc(sock, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.modules.reload\"}\n");
	}
	if (strcmp(argv[argi], "nodes") == 0) {
		return send_rpc(sock, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.nodes.list\"}\n");
	}
	if (strcmp(argv[argi], "sync") == 0) {
		const char *ssid = (argi + 1 < argc) ? argv[argi + 1] : "";
		char essid[96];
		zmesh_json_escape(essid, sizeof(essid), ssid);
		(void)snprintf(req, sizeof(req),
			       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.sync\","
			       "\"params\":{\"ssid\":\"%s\"}}\n", essid);
		return send_rpc(sock, req);
	}
	if (strcmp(argv[argi], "adopt") == 0 && argi + 1 < argc) {
		const char *host = argv[argi + 1];
		const char *prof = "";
		const char *proto = "";
		const char *user = "";
		const char *pass = "";
		const char *al_mac = "";
		int port = 0;
		int k;
		char ehost[256], eprof[96], eproto[64], euser[64], epass[160], emac[48];

		for (k = argi + 2; k < argc; ++k) {
			if (strcmp(argv[k], "--proto") == 0 && k + 1 < argc)
				proto = argv[++k];
			else if (strcmp(argv[k], "--user") == 0 && k + 1 < argc)
				user = argv[++k];
			else if (strcmp(argv[k], "--pass") == 0 && k + 1 < argc)
				pass = argv[++k];
			else if (strcmp(argv[k], "--mac") == 0 && k + 1 < argc)
				al_mac = argv[++k];
			else if (strcmp(argv[k], "--port") == 0 && k + 1 < argc)
				port = atoi(argv[++k]);
			else if (!prof[0])
				prof = argv[k];
		}
		zmesh_json_escape(ehost, sizeof(ehost), host);
		zmesh_json_escape(eprof, sizeof(eprof), prof);
		zmesh_json_escape(eproto, sizeof(eproto), proto);
		zmesh_json_escape(euser, sizeof(euser), user);
		zmesh_json_escape(epass, sizeof(epass), pass);
		zmesh_json_escape(emac, sizeof(emac), al_mac);
		(void)snprintf(req, sizeof(req),
			       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.nodes.adopt\","
			       "\"params\":{\"host\":\"%s\",\"profile\":\"%s\",\"proto\":\"%s\","
			       "\"username\":\"%s\",\"password\":\"%s\",\"al_mac\":\"%s\","
			       "\"port\":%d}}\n",
			       ehost, eprof, eproto, euser, epass, emac, port);
		return send_rpc(sock, req);
	}
	if (strcmp(argv[argi], "pair") == 0) {
		const char *act = (argi + 1 < argc) ? argv[argi + 1] : "start";
		(void)snprintf(req, sizeof(req),
			       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.pair\","
			       "\"params\":{\"action\":\"%s\"}}\n", act);
		return send_rpc(sock, req);
	}
	if (strcmp(argv[argi], "node-action") == 0 && argi + 2 < argc) {
		if (argi + 3 < argc && argv[argi + 3][0]) {
			const char *p = argv[argi + 3];
			size_t len = strlen(p);
			while (len > 0U && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
				p++;
				len--;
			}
			while (len > 0U && (p[len - 1U] == ' ' || p[len - 1U] == '\t' ||
					    p[len - 1U] == '\r' || p[len - 1U] == '\n')) {
				len--;
			}
			if (len >= 2U && p[0] == '{' && p[len - 1U] == '}') {
				p++;
				len -= 2U;
				while (len > 0U && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
					p++;
					len--;
				}
				while (len > 0U && (p[len - 1U] == ' ' || p[len - 1U] == '\t' ||
						    p[len - 1U] == '\r' || p[len - 1U] == '\n')) {
					len--;
				}
			}
			if (len > 0U) {
				(void)snprintf(req, sizeof(req),
					       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.node.action\","
					       "\"params\":{\"al_mac\":\"%s\",\"action\":\"%s\",%.*s}}\n",
					       argv[argi + 1], argv[argi + 2], (int)len, p);
				return send_rpc(sock, req);
			}
		}
		(void)snprintf(req, sizeof(req),
			       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.node.action\","
			       "\"params\":{\"al_mac\":\"%s\",\"action\":\"%s\"}}\n",
			       argv[argi + 1], argv[argi + 2]);
		return send_rpc(sock, req);
	}
	/* Module RPC: PARAMS_JSON is passed on as the request's "params" object. */
	if (strcmp(argv[argi], "mod-call") == 0 && argi + 2 < argc) {
		const char *mod = argv[argi + 1], *p = argv[argi + 2], *c;
		size_t plen = strlen(p);
		char *big;
		int rc;

		for (c = mod; *c; ++c)
			if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_'))
				break;
		while (plen > 0U && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
			p++;
			plen--;
		}
		if (*c || !mod[0] || strlen(mod) > 40U || plen < 2U || p[0] != '{' ||
		    memchr(p, '\n', plen) != NULL) {
			fprintf(stderr, "zmesh-ctl: mod-call MODULE '{...}' (one-line JSON object)\n");
			return 1;
		}
		big = (char *)malloc(ZMESH_IPC_MAX_REQ);
		if (!big)
			return 4;
		if ((size_t)snprintf(big, ZMESH_IPC_MAX_REQ,
				     "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.mod.call\","
				     "\"module\":\"%s\",\"params\":%s}\n", mod, p) >= ZMESH_IPC_MAX_REQ) {
			fprintf(stderr, "zmesh-ctl: request longer than %u bytes\n",
				(unsigned)ZMESH_IPC_MAX_REQ - 1U);
			free(big);
			return 1;
		}
		rc = send_rpc(sock, big);
		free(big);
		return rc;
	}
	if (strcmp(argv[argi], "roam-status") == 0) {
		return send_rpc(sock, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.roam.status\"}\n");
	}
	if (strcmp(argv[argi], "roam") == 0 && argi + 1 < argc) {
		const char *sta = argv[argi + 1];
		const char *bssid = (argi + 2 < argc) ? argv[argi + 2] : "";
		(void)snprintf(req, sizeof(req),
			       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.roam.trigger\","
			       "\"params\":{\"sta_mac\":\"%s\",\"dst_bssid\":\"%s\"}}\n",
			       sta, bssid);
		return send_rpc(sock, req);
	}

	fprintf(stderr, "zmesh-ctl: unknown command '%s'\n", argv[argi]);
	return 1;
}
