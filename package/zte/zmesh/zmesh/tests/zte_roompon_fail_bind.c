// SPDX-License-Identifier: GPL-2.0-only
/*
 * LD_PRELOAD shim for the native mock run: bind() to IPv4 port
 * $RP_FAIL_BIND_PORT fails with EADDRINUSE while the file $RP_FAIL_BIND
 * exists. A port in use cannot be staged from outside while the daemon's
 * own listener holds it. While $RP_FAIL_BIND.dev exists, SO_BINDTODEVICE
 * fails with ENODEV on listener sockets (those with SO_REUSEADDR set), not
 * on the daemon's outbound ones.
 *   cc -shared -fPIC -Wall -Wextra -Werror fail_bind.c -o fail_bind.so -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

int bind(int fd, const struct sockaddr *sa, socklen_t len)
{
	static int (*real)(int, const struct sockaddr *, socklen_t);
	const char *flag = getenv("RP_FAIL_BIND");
	const char *port = getenv("RP_FAIL_BIND_PORT");

	if (!real)
		real = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "bind");
	if (flag && port && sa && sa->sa_family == AF_INET &&
	    len >= (socklen_t)sizeof(struct sockaddr_in) &&
	    ntohs(((const struct sockaddr_in *)sa)->sin_port) == atoi(port) &&
	    !access(flag, F_OK)) {
		errno = EADDRINUSE;
		return -1;
	}
	return real(fd, sa, len);
}

int setsockopt(int fd, int level, int name, const void *val, socklen_t len)
{
	static int (*real)(int, int, int, const void *, socklen_t);
	const char *flag = getenv("RP_FAIL_BIND");
	char path[512];
	int reuse = 0;
	socklen_t rl = sizeof(reuse);

	if (!real)
		real = (int (*)(int, int, int, const void *, socklen_t))
			dlsym(RTLD_NEXT, "setsockopt");
	if (flag && level == SOL_SOCKET && name == SO_BINDTODEVICE &&
	    snprintf(path, sizeof(path), "%s.dev", flag) < (int)sizeof(path) &&
	    !access(path, F_OK) &&
	    !getsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, &rl) && reuse) {
		errno = ENODEV;
		return -1;
	}
	return real(fd, level, name, val, len);
}
