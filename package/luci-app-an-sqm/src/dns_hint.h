/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AN_SQM_DNS_HINT_H
#define AN_SQM_DNS_HINT_H

#include <stddef.h>
#include <stdint.h>

/* Single-owner cache for a daemon processing local UDP resolver replies.
 * Caller validates interface, direction, local source address and DNS port.
 * Both IPv4 arguments use ::ffff:a.b.c.d, IPv6 uses wire order. Use one
 * monotonic clock. A hit is weak evidence, never a verified application. */
void hint_clear(void);
void hint_learn(const unsigned char client[16], const unsigned char *dns,
                size_t len, uint64_t now_ms);
/* Copy a non-null result before calling hint_learn() or hint_clear(). */
const char *hint_lookup(const unsigned char client[16],
                        const unsigned char remote[16], uint64_t now_ms);

#endif
