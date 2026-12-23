#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Host test: web address of each slave in luci.zte_fttr (get_dashboard
# onus[].web and get_mgmt_leases slaves[]).
#
#   UCODE=/path/to/ucode [UCODE_LIB=/path/to/lib] sh tests/test_fttr_web.sh
#
# Needs a host ucode with the uci and fs modules. bus_call() answers only
# zte.fttr status, from the fixture; the ubus import is dropped.

set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
RPC="${RPC:-$HERE/../root/usr/share/rpcd/ucode/luci.zte_fttr}"
UCODE="${UCODE:-ucode}"
UCODE_LIB="${UCODE_LIB:-}"
FX="$HERE/fttr_web"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT

sed -e "s|^import { connect } from 'ubus';|const connect = function() { return null; };|" \
    -e "s|cursor()|cursor(global.__confdir)|g" \
    -e "s|'/tmp/dhcp.leases'|'$FX/dhcp.leases'|g" \
    -e "s|'/proc/net/arp'|'$FX/arp'|g" \
    -e "s|^const FTTR_FDB_PATH = .*|const FTTR_FDB_PATH = '$FX/fdb';|" \
    -e "s|^function bus_call(obj, method, args) {|function bus_call(obj, method, args) {\n\tif (global.__fake_bus) return global.__fake_bus(obj, method, args);|" \
    -e "s|^return { 'luci.zte_fttr': methods };|global.__t = { mac_la_add, zwrt_lan_lookup, slaves_of, mgmt_config, methods };\n&|" \
    "$RPC" > "$T/luci.zte_fttr"

grep -q "global.__t" "$T/luci.zte_fttr" || { echo "FAIL stub: export not inserted"; exit 1; }
grep -q "__fake_bus" "$T/luci.zte_fttr" || { echo "FAIL stub: bus_call not stubbed"; exit 1; }

cd "$T"
mkdir "$T/config"
cp "$FX/config/zte_fttr" "$T/config/"
LD_LIBRARY_PATH="$UCODE_LIB" "$UCODE" "$HERE/test_fttr_web.uc" "$T/luci.zte_fttr" "$FX" "$T/config"
