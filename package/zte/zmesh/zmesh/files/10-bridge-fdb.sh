#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Generic hardware-agnostic Linux bridge FDB roam flush hook.
# Platform-specific hardware acceleration packages (NPU/PPE/flow-offload)
# may drop additional scripts into /usr/libexec/zmesh/hooks.d/roam.d/.

OLD_IF="${ZMESH_OLD_IFNAME:-$ZMESH_IFNAME}"
[ -n "$ZMESH_STA_MAC" ] || exit 0
[ -n "$OLD_IF" ] || exit 0

if command -v bridge >/dev/null 2>&1; then
	bridge fdb del "$ZMESH_STA_MAC" dev "$OLD_IF" master 2>/dev/null || true
	bridge fdb del "$ZMESH_STA_MAC" dev "$OLD_IF" self 2>/dev/null || true
fi
exit 0
