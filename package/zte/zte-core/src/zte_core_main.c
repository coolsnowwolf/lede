// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal ~8 KiB zero-bloat execv compatibility shim for ZWRT Next v3.0.
 * All runtime daemons and control utilities now live in standalone single-
 * responsibility ELF binaries for optimal startup speed, RSS, and gdb/perf
 * debuggability.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct zc_ext_applet {
	const char *name;
	const char *path;
};

static const struct zc_ext_applet g_ext_applets[] = {
	{ "client-limits",      "/usr/sbin/zte-client-limits" },
	{ "zte-client-limits",  "/usr/sbin/zte-client-limits" },
	{ "zx279133-wan-ports", "/usr/libexec/zx279133-wan-ports" },
	{ "zte-wan-ports",      "/usr/libexec/zx279133-wan-ports" },
	{ "npu-qos",            "/usr/sbin/npu-qos" },
	{ "sqm-npu-ctl",        "/usr/sbin/sqm-npu-ctl" },
	{ "sqm-npu-autorate",   "/usr/sbin/sqm-npu-autorate" },
	{ "zte-pond",           "/usr/sbin/zte-pond" },
	{ "zte-pondctl",        "/usr/bin/zte-pondctl" },
	{ "pondctl",            "/usr/bin/pondctl" },
	{ "zte-ponctl",         "/usr/sbin/zte-ponctl" },
	{ "zte-pon-calibrate",  "/usr/sbin/zte-pon-calibrate" },
	{ "zte-fwslot",         "/usr/sbin/zte-fwslot" },
	{ "zwrt-ppu-selftest",  "/usr/sbin/zwrt-ppu-selftest" },
};

static const struct zc_ext_applet *find_ext_applet(const char *name)
{
	if (!name || !*name)
		return NULL;
	for (size_t i = 0; i < sizeof(g_ext_applets) / sizeof(g_ext_applets[0]); i++) {
		if (strcmp(g_ext_applets[i].name, name) == 0)
			return &g_ext_applets[i];
	}
	return NULL;
}

static void print_usage(void)
{
	fprintf(stderr, "Usage: zte-core <applet> [args...]\nAvailable decoupled binaries:");
	for (size_t i = 0; i < sizeof(g_ext_applets) / sizeof(g_ext_applets[0]); i++) {
		if (access(g_ext_applets[i].path, X_OK) == 0)
			fprintf(stderr, " %s", g_ext_applets[i].name);
	}
	fprintf(stderr, "\n");
}

int main(int argc, char **argv)
{
	const char *prog = (argc > 0 && argv[0]) ? strrchr(argv[0], '/') : NULL;
	const struct zc_ext_applet *ext;

	prog = prog ? (prog + 1) : ((argc > 0 && argv[0]) ? argv[0] : "zte-core");
	ext = find_ext_applet(prog);
	if (ext) {
		execv(ext->path, argv);
		fprintf(stderr, "zte-core: exec %s failed: %s\n",
			ext->path, strerror(errno));
		return (errno == ENOENT) ? 127 : 126;
	}

	if (strcmp(prog, "zte-core") == 0) {
		if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
		    strcmp(argv[1], "--help") == 0) {
			print_usage();
			return (argc >= 2) ? 0 : 2;
		}
		if (strcmp(argv[1], "--list") == 0) {
			for (size_t i = 0; i < sizeof(g_ext_applets) / sizeof(g_ext_applets[0]); i++) {
				if (access(g_ext_applets[i].path, X_OK) == 0)
					printf("%s\n", g_ext_applets[i].name);
			}
			return 0;
		}
		ext = find_ext_applet(argv[1]);
		if (ext) {
			execv(ext->path, argv + 1);
			fprintf(stderr, "zte-core: exec %s failed: %s\n",
				ext->path, strerror(errno));
			return (errno == ENOENT) ? 127 : 126;
		}
	}

	print_usage();
	return 2;
}
