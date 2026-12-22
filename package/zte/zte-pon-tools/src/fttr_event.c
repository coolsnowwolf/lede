// SPDX-License-Identifier: GPL-2.0-only
/*
 * FTTR link events of zte-pond: state file + "zte-pon" hotplug subsystem.
 * See fttr_event.h for the contract.
 */
#include "fttr_event.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define FTTR_TOK_MAX	23U

void zte_fttr_sanitize_token(const char *src, char *dst, size_t dst_sz,
			     size_t max_len)
{
	size_t i = 0U;

	if (!dst || dst_sz == 0U)
		return;
	if (max_len >= dst_sz)
		max_len = dst_sz - 1U;
	if (src) {
		for (; *src && i < max_len; src++) {
			unsigned char c = (unsigned char)*src;

			if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
			    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
			    c == ':' || c == '-')
				dst[i++] = (char)c;
		}
	}
	dst[i] = '\0';
}

static void write_state_file(const char *action, const char *ifname,
			     const char *mode, const char *olt_id, bool auth_ok)
{
	char tmpl[] = ZTE_PON_FTTR_STATE_PATH ".XXXXXX";
	char buf[192];
	int fd, len;
	ssize_t wr;

	len = snprintf(buf, sizeof(buf),
		       "ACTION=%s\nIFNAME=%s\nPON_MODE=%s\nOLT_EQUIPMENT_ID=%s\nAUTH_STATUS=%s\n",
		       action, ifname, mode, olt_id, auth_ok ? "1" : "0");
	if (len <= 0 || (size_t)len >= sizeof(buf))
		return;
	fd = mkstemp(tmpl);
	if (fd < 0)
		return;
	(void)fchmod(fd, 0644);
	wr = write(fd, buf, (size_t)len);
	if (close(fd) != 0 || wr != (ssize_t)len) {
		(void)unlink(tmpl);
		return;
	}
	if (rename(tmpl, ZTE_PON_FTTR_STATE_PATH) != 0)
		(void)unlink(tmpl);
}

/*
 * Run the hotplug scripts without waiting for them: the intermediate child
 * exits at once, so the realtime OMCI loop only waits for one fork.
 */
static void run_hotplug(const char *action, const char *ifname,
			const char *mode, const char *olt_id, bool auth_ok)
{
	pid_t pid;

	if (access(ZTE_HOTPLUG_DIR, F_OK) != 0 ||
	    access(ZTE_HOTPLUG_CALL, X_OK) != 0)
		return;
	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		sigset_t none;
		long fd, max_fd;

		if (fork() != 0)
			_exit(0);
		/* Nothing of the daemon leaks into the scripts */
		max_fd = sysconf(_SC_OPEN_MAX);
		if (max_fd < 0 || max_fd > 1024)
			max_fd = 1024;
		for (fd = 3; fd < max_fd; fd++)
			(void)close((int)fd);
		fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			(void)dup2((int)fd, STDIN_FILENO);
			(void)dup2((int)fd, STDOUT_FILENO);
			(void)dup2((int)fd, STDERR_FILENO);
			if (fd > STDERR_FILENO)
				(void)close((int)fd);
		}
		(void)signal(SIGPIPE, SIG_DFL);
		(void)sigemptyset(&none);
		(void)sigprocmask(SIG_SETMASK, &none, NULL);
		(void)setenv("ACTION", action, 1);
		(void)setenv("IFNAME", ifname, 1);
		(void)setenv("PON_MODE", mode, 1);
		(void)setenv("OLT_EQUIPMENT_ID", olt_id, 1);
		(void)setenv("AUTH_STATUS", auth_ok ? "1" : "0", 1);
		execl(ZTE_HOTPLUG_CALL, "hotplug-call", "zte-pon", (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
}

static void emit(const char *action, const char *ifname_raw,
		 const char *mode_raw, const char *olt_id, bool auth_ok)
{
	char ifname[FTTR_TOK_MAX + 1U], mode[FTTR_TOK_MAX + 1U];

	zte_fttr_sanitize_token(ifname_raw, ifname, sizeof(ifname), FTTR_TOK_MAX);
	if (!ifname[0])
		(void)snprintf(ifname, sizeof(ifname), "pon");
	zte_fttr_sanitize_token(mode_raw, mode, sizeof(mode), FTTR_TOK_MAX);
	if (!mode[0])
		(void)snprintf(mode, sizeof(mode), "gpon");

	write_state_file(action, ifname, mode, olt_id, auth_ok);
	run_hotplug(action, ifname, mode, olt_id, auth_ok);
}

enum zte_fttr_event zte_fttr_event_sync(struct zte_fttr_event_state *st,
					bool in_service, const char *olt_id_raw,
					int auth_status, const char *ifname,
					const char *mode)
{
	char olt_id[ZTE_FTTR_OLT_ID_MAX + 1U];
	bool auth_ok;

	if (!st)
		return ZTE_FTTR_EV_NONE;
	zte_fttr_sanitize_token(olt_id_raw, olt_id, sizeof(olt_id),
				ZTE_FTTR_OLT_ID_MAX);
	/* 1 = passed, negative = never reported by the OLT */
	auth_ok = (auth_status == 1 || auth_status < 0);

	if (in_service && olt_id[0]) {
		if (st->ready && st->auth_ok == auth_ok &&
		    strcmp(st->olt_id, olt_id) == 0)
			return ZTE_FTTR_EV_NONE;
		st->ready = true;
		st->auth_ok = auth_ok;
		(void)snprintf(st->olt_id, sizeof(st->olt_id), "%s", olt_id);
		emit("fttr_ready", ifname, mode, st->olt_id, auth_ok);
		return ZTE_FTTR_EV_READY;
	}
	if (!st->ready)
		return ZTE_FTTR_EV_NONE;
	/* fttr_down names the OLT that went away */
	emit("fttr_down", ifname, mode, st->olt_id, false);
	st->ready = false;
	st->auth_ok = false;
	st->olt_id[0] = '\0';
	return ZTE_FTTR_EV_DOWN;
}

enum zte_fttr_event zte_fttr_event_start(struct zte_fttr_event_state *st,
					 const char *ifname, const char *mode)
{
	char line[96], olt_id[ZTE_FTTR_OLT_ID_MAX + 1U];
	bool was_ready = false;
	FILE *fp;

	if (!st)
		return ZTE_FTTR_EV_NONE;
	memset(st, 0, sizeof(*st));
	olt_id[0] = '\0';
	fp = fopen(ZTE_PON_FTTR_STATE_PATH, "r");
	if (!fp)
		return ZTE_FTTR_EV_NONE;
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strcmp(line, "ACTION=fttr_ready") == 0)
			was_ready = true;
		else if (strncmp(line, "OLT_EQUIPMENT_ID=", 17U) == 0)
			zte_fttr_sanitize_token(line + 17, olt_id, sizeof(olt_id),
						ZTE_FTTR_OLT_ID_MAX);
	}
	(void)fclose(fp);
	if (!was_ready)
		return ZTE_FTTR_EV_NONE;
	emit("fttr_down", ifname, mode, olt_id, false);
	return ZTE_FTTR_EV_DOWN;
}

enum zte_fttr_event zte_fttr_event_stop(struct zte_fttr_event_state *st,
					const char *ifname, const char *mode)
{
	return zte_fttr_event_sync(st, false, NULL, -1, ifname, mode);
}
