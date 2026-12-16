#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Run OpenWrt's standard packet-steering policy, then re-apply the ZX279133/
# ZX279132 Wi-Fi IRQ and mt76-tx kthread CPU affinity policy so that
# packet_steering=0 reloads (triggered by interface.*, network, or firewall
# events such as WAN reconnects) do not reset mt76-tx workers back to all CPUs.

if [ "$#" -gt 0 ]; then
	packet_steering="$1"
else
	packet_steering="$(uci -q get network.@globals[0].packet_steering)"
fi

steering_flows="$(uci -q get network.@globals[0].steering_flows)"
opts=""
case "$steering_flows" in
''|*[!0-9]*) ;;
*) [ "$steering_flows" -gt 0 ] && opts="-l $steering_flows" ;;
esac

if [ -x /usr/libexec/network/packet-steering.uc ]; then
	/usr/libexec/network/packet-steering.uc $opts "$packet_steering"
fi

if [ -r /usr/share/zx279133/wifi-affinity.sh ]; then
	. /usr/share/zx279133/wifi-affinity.sh
	zte_wifi_tune_irqs
fi
