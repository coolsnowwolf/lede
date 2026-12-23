// SPDX-License-Identifier: GPL-2.0-only
/*
 * The image stream children of the RoomPON module next to zmeshd, which
 * reaps every child with waitpid(-1): a stream zmeshd reaped first gives its
 * slot back, a running one keeps it, and the module leaves other children
 * (roam.d hooks) alone. Includes roompon.c for its static functions.
 */
#include "../src/modules/zte_roompon/roompon.c"

#undef NDEBUG
#include <assert.h>

/* A child that ends when *w is closed. */
static pid_t child(int *w)
{
	int p[2];
	pid_t pid;
	char c;

	assert(pipe2(p, O_CLOEXEC) == 0);
	pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		close(p[1]);
		/* the write ends of children started before are not ours */
		close_other_fds(p[0], -1);
		_exit(read(p[0], &c, 1) == 0 ? 0 : 1);
	}
	close(p[0]);
	*w = p[1];
	return pid;
}

/* End a child and wait until it is a zombie, without reaping it. */
static void end_child(pid_t pid, int w)
{
	siginfo_t si;

	close(w);
	assert(waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0);
}

/* reap_roam_hooks() of zmeshd: how many it reaped */
static int host_reap(void)
{
	int n = 0;

	while (waitpid(-1, NULL, WNOHANG) > 0)
		n++;
	return n;
}

int main(void)
{
	int wa, wb, wh, st;
	pid_t a, b, hook;

	assert(upg_kid_slot() == 0);
	upg.kids[0] = a = child(&wa);
	assert(upg_kid_slot() == 1);
	upg.kids[1] = b = child(&wb);
	assert(upg_kid_slot() == -1);

	/* zmeshd reaps the first stream: its slot is free, the other stays */
	end_child(a, wa);
	assert(host_reap() == 1);
	assert(upg_kid_slot() == 0);
	assert(upg.kids[0] == 0 && upg.kids[1] == b);

	/* both slots taken again, zmeshd reaps the second one */
	upg.kids[0] = a = child(&wa);
	assert(upg_kid_slot() == -1);
	end_child(b, wb);
	assert(host_reap() == 1);
	upg_reap();
	assert(upg.kids[0] == a && upg.kids[1] == 0);

	/* the module comes first: it takes its own child, not the hook */
	hook = child(&wh);
	end_child(hook, wh);
	end_child(a, wa);
	upg_reap();
	assert(upg.kids[0] == 0 && upg.kids[1] == 0);
	assert(waitpid(hook, &st, WNOHANG) == hook && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	assert(host_reap() == 0 && errno == ECHILD);
	assert(upg_kid_slot() == 0);

	printf("test_zte_roompon_reap: PASS\n");
	return 0;
}
