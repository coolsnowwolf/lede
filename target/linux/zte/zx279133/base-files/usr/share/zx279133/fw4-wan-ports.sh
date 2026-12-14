# SPDX-License-Identifier: GPL-2.0-only
# Sourced by firewall4 (ACTION=includes) to resync NP WAN port roles on
# direct `fw4 reload` / `/etc/init.d/firewall reload`.
if [ -x /usr/libexec/zx279133-wan-ports ]; then
	/usr/libexec/zx279133-wan-ports || true
fi
:
