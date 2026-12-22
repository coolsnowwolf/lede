// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host test of src/fttr_event.c (zte-pond FTTR link events).
 * Built by run_tests.sh with ZTE_PON_FTTR_STATE_PATH / ZTE_HOTPLUG_CALL
 * pointing into a scratch directory; the fake hotplug-call appends its
 * argument and environment to hotplug.log.
 */
#include "fttr_event.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef TEST_DIR
#error TEST_DIR must be defined
#endif

#define LOG_PATH	TEST_DIR "/hotplug.log"
#define LEAK_FD		77

static char g_buf[4096];

static const char *slurp(const char *path)
{
	FILE *fp = fopen(path, "r");
	size_t n;

	g_buf[0] = '\0';
	if (!fp)
		return NULL;
	n = fread(g_buf, 1U, sizeof(g_buf) - 1U, fp);
	fclose(fp);
	g_buf[n] = '\0';
	return g_buf;
}

static int count_lines(const char *path, const char *needle)
{
	const char *s = slurp(path), *p;
	int n = 0;

	if (!s)
		return 0;
	for (p = s; (p = strstr(p, needle)) != NULL; p += strlen(needle))
		n++;
	return n;
}

/* The scripts run detached: wait until the log holds @want runs */
static void wait_runs(int want)
{
	struct timespec ts = { 0, 20 * 1000 * 1000 };
	int i;

	for (i = 0; i < 150; i++) {
		if (count_lines(LOG_PATH, "END\n") >= want)
			break;
		nanosleep(&ts, NULL);
	}
	/* and no further run shows up */
	nanosleep(&ts, NULL);
	assert(count_lines(LOG_PATH, "END\n") == want);
}

static void expect_state(const char *body)
{
	const char *s = slurp(ZTE_PON_FTTR_STATE_PATH);

	assert(s != NULL);
	if (strcmp(s, body) != 0) {
		fprintf(stderr, "state file:\n%s\nexpected:\n%s\n", s, body);
		assert(0);
	}
}

/* Last run of the fake hotplug-call */
static const char *last_run(void)
{
	const char *s = slurp(LOG_PATH), *p, *last = s;

	assert(s != NULL);
	for (p = s; (p = strstr(p, "RUN ")) != NULL; p += 4)
		last = p;
	return last;
}

int main(void)
{
	struct zte_fttr_event_state st;
	char tok[32];
	int runs = 0;
	struct stat sb;

	(void)unlink(ZTE_PON_FTTR_STATE_PATH);
	(void)unlink(LOG_PATH);

	/* An fd the daemon holds without CLOEXEC must not reach the scripts */
	assert(dup2(open("/dev/null", O_RDONLY), LEAK_FD) == LEAK_FD);

	/* Sanitiser */
	zte_fttr_sanitize_token("ZWRT-FTTR';rm -rf /;'$(x)", tok, sizeof(tok), 20U);
	assert(strcmp(tok, "ZWRT-FTTRrm-rfx") == 0);
	zte_fttr_sanitize_token("ABCDEFGHIJKLMNOPQRSTUVWXYZ", tok, sizeof(tok), 20U);
	assert(strcmp(tok, "ABCDEFGHIJKLMNOPQRST") == 0);
	zte_fttr_sanitize_token(NULL, tok, sizeof(tok), 20U);
	assert(tok[0] == '\0');
	zte_fttr_sanitize_token("a.b_c:d-e f\n", tok, 4U, 20U);
	assert(strcmp(tok, "a.b") == 0);

	/* Start without a state file: nothing */
	assert(zte_fttr_event_start(&st, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(access(ZTE_PON_FTTR_STATE_PATH, F_OK) != 0);

	/* Not in service, or no OLT-G identity yet: nothing */
	assert(zte_fttr_event_sync(&st, false, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(zte_fttr_event_sync(&st, true, "", -1, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(zte_fttr_event_sync(&st, true, " '\"", -1, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(access(ZTE_PON_FTTR_STATE_PATH, F_OK) != 0);
	wait_runs(runs);

	/* In service behind an OLT that never reported authentication */
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", -1, "pon", "gpon") == ZTE_FTTR_EV_READY);
	expect_state("ACTION=fttr_ready\nIFNAME=pon\nPON_MODE=gpon\n"
		     "OLT_EQUIPMENT_ID=ZWRT-FTTR\nAUTH_STATUS=1\n");
	assert(stat(ZTE_PON_FTTR_STATE_PATH, &sb) == 0 && (sb.st_mode & 0777) == 0644);
	wait_runs(++runs);
	assert(strstr(last_run(), "RUN zte-pon\nACTION=fttr_ready\nIFNAME=pon\nPON_MODE=gpon\n"
				  "OLT_EQUIPMENT_ID=ZWRT-FTTR\nAUTH_STATUS=1\n") != NULL);
	assert(strstr(last_run(), "LEAK=no\n") != NULL);

	/* Unchanged: no new event, also with auth 1 (same result as unreported) */
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", -1, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	wait_runs(runs);

	/* Authentication failed (LOID error): fttr_ready again with AUTH_STATUS=0 */
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 2, "pon", "gpon") == ZTE_FTTR_EV_READY);
	expect_state("ACTION=fttr_ready\nIFNAME=pon\nPON_MODE=gpon\n"
		     "OLT_EQUIPMENT_ID=ZWRT-FTTR\nAUTH_STATUS=0\n");
	wait_runs(++runs);
	assert(strstr(last_run(), "AUTH_STATUS=0\n") != NULL);
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 0, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_READY);
	wait_runs(++runs);

	/* Another OLT identity; hostile bytes and length are cut */
	assert(zte_fttr_event_sync(&st, true, "C600';reboot;'ABCDEFGHIJKLMNOP", 1,
				   "pon;x", "x\ny") == ZTE_FTTR_EV_READY);
	expect_state("ACTION=fttr_ready\nIFNAME=ponx\nPON_MODE=xy\n"
		     "OLT_EQUIPMENT_ID=C600rebootABCDEFGHIJ\nAUTH_STATUS=1\n");
	wait_runs(++runs);

	/* Link lost: fttr_down names the OLT that went away, AUTH_STATUS=0 */
	assert(zte_fttr_event_sync(&st, false, "C600rebootABCDEFGHIJ", 1, "", "") == ZTE_FTTR_EV_DOWN);
	expect_state("ACTION=fttr_down\nIFNAME=pon\nPON_MODE=gpon\n"
		     "OLT_EQUIPMENT_ID=C600rebootABCDEFGHIJ\nAUTH_STATUS=0\n");
	wait_runs(++runs);
	assert(strstr(last_run(), "ACTION=fttr_down\n") != NULL);
	assert(zte_fttr_event_sync(&st, false, "", -1, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	/* MIB reset clears the identity while still in service: down too */
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_READY);
	assert(zte_fttr_event_sync(&st, true, "", -1, "pon", "gpon") == ZTE_FTTR_EV_DOWN);
	runs += 2;
	wait_runs(runs);

	/* Stop: fttr_down only after fttr_ready */
	assert(zte_fttr_event_stop(&st, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_READY);
	assert(zte_fttr_event_stop(&st, "pon", "gpon") == ZTE_FTTR_EV_DOWN);
	runs += 2;
	wait_runs(runs);

	/* Restart after a crash that left fttr_ready behind */
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_READY);
	wait_runs(++runs);
	assert(zte_fttr_event_start(&st, "pon", "gpon") == ZTE_FTTR_EV_DOWN);
	assert(!st.ready && st.olt_id[0] == '\0');
	expect_state("ACTION=fttr_down\nIFNAME=pon\nPON_MODE=gpon\n"
		     "OLT_EQUIPMENT_ID=ZWRT-FTTR\nAUTH_STATUS=0\n");
	wait_runs(++runs);
	/* ... a clean fttr_down left behind is not repeated */
	assert(zte_fttr_event_start(&st, "pon", "gpon") == ZTE_FTTR_EV_NONE);
	wait_runs(runs);

	/* Without /sbin/hotplug-call the state file is still kept */
	assert(chmod(ZTE_HOTPLUG_CALL, 0644) == 0);
	assert(zte_fttr_event_sync(&st, true, "ZWRT-FTTR", 1, "pon", "gpon") == ZTE_FTTR_EV_READY);
	expect_state("ACTION=fttr_ready\nIFNAME=pon\nPON_MODE=gpon\n"
		     "OLT_EQUIPMENT_ID=ZWRT-FTTR\nAUTH_STATUS=1\n");
	wait_runs(runs);
	assert(chmod(ZTE_HOTPLUG_CALL, 0755) == 0);

	/* No /etc/hotplug.d/zte-pon: state file only, no fork */
	assert(rmdir(ZTE_HOTPLUG_DIR) == 0);
	assert(zte_fttr_event_sync(&st, false, "", -1, "pon", "gpon") == ZTE_FTTR_EV_DOWN);
	expect_state("ACTION=fttr_down\nIFNAME=pon\nPON_MODE=gpon\n"
		     "OLT_EQUIPMENT_ID=ZWRT-FTTR\nAUTH_STATUS=0\n");
	wait_runs(runs);
	assert(mkdir(ZTE_HOTPLUG_DIR, 0755) == 0);

	printf("[PASS] fttr_event: state file + zte-pon hotplug (%d runs)\n", runs);
	return 0;
}
