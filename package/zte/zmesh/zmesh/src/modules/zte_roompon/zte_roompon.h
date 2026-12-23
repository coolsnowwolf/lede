/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RoomPON master for stock ZTE FTTR slaves, inside the zte_oem module
 * (built with ZMESH_ZTE_ROOMPON). Hooks called from proto_zte_oem.c.
 */
#ifndef ZTE_ROOMPON_H
#define ZTE_ROOMPON_H

#include <poll.h>
#include <stddef.h>

#include "zmesh_mod_abi.h"

void zte_roompon_tick(const struct zmesh_mod_host_api *host,
		      struct zmesh_node_ir *nodes, size_t node_count);
zmesh_err_t zte_roompon_exec_action(const struct zmesh_mod_host_api *host,
				    struct zmesh_node_ir *target,
				    const struct zmesh_action_ir *act);
int zte_roompon_ipc(const struct zmesh_mod_host_api *host, const char *req,
		    size_t req_len, char *resp, size_t resp_sz);
size_t zte_roompon_fill_pollfds(struct pollfd *pfds, size_t max, int *timeout_ms);
void zte_roompon_on_pollfds(const struct zmesh_mod_host_api *host,
			    const struct pollfd *pfds, size_t n);
/* Stop RoomPON and free its state (tests; zmeshd exits without it). */
void zte_roompon_shutdown(void);

#endif /* ZTE_ROOMPON_H */
