# SPDX-License-Identifier: GPL-2.0-only
# Invoked by /etc/init.d/network init_switch() on start/restart/reload so CLI
# `/etc/init.d/network reload` converges PPPoE/Static/DHCP hardware WAN port
# roles right after netifd detaches the port from br-lan without blocking boot.
setup_switch() {
	[ -x /usr/libexec/zx279133-wan-ports ] || return 0
	(
		/usr/libexec/zx279133-wan-ports >/dev/null 2>&1 || true
		sleep 1
		/usr/libexec/zx279133-wan-ports >/dev/null 2>&1 || true
	) >/dev/null 2>&1 &
	return 0
}
