/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_ipc.h — Platform-neutral Unix Domain Socket JSON-RPC 2.0 contract
 * Shared by OpenWrt 25.12 rpcd/ubus bridge, zmesh-ctl CLI, and future L2 WebUI.
 */
#ifndef ZMESHD_IPC_H
#define ZMESHD_IPC_H

#include <stddef.h>

#define ZMESH_DEFAULT_SOCK_PATH    "/var/run/zmesh/zmeshd.sock"
#define ZMESH_DEFAULT_CONF_PATH    "/etc/zmesh/zmesh.json"
#define ZMESH_DEFAULT_MOD_DIR      "/usr/lib/zmesh/modules"
#define ZMESH_DEFAULT_PROFILE_DIR  "/usr/share/zmesh/profiles"
#define ZMESH_DEFAULT_HOOK_DIR     "/usr/libexec/zmesh/hooks.d/roam.d"

#define ZMESH_IPC_MAX_REQ          8192U
#define ZMESH_IPC_MAX_RESP         65536U

#endif /* ZMESHD_IPC_H */
