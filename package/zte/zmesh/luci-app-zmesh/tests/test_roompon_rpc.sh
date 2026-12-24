#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Host test: luci.zmesh RoomPON methods against a fake zmesh-ctl.
#
#   UCODE=/path/to/ucode [UCODE_LIB=/path/to/lib] sh tests/test_roompon_rpc.sh
#
# Needs a host ucode with the fs and uci modules; the ubus import is dropped,
# uci works on a scratch dir and system() is recorded, not run.

set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
RPC="${RPC:-$HERE/../root/usr/share/rpcd/ucode/luci.zmesh}"
UCODE="${UCODE:-ucode}"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/rp" "$T/etc" "$T/save"
: > "$T/sock"
cat > "$T/zmesh-ctl" <<EOS
#!/bin/sh
echo "\$*" > "$T/ctl.args"
cat "$T/ctl.reply"
EOS
chmod +x "$T/zmesh-ctl"
sed -e "s|^import { connect } from 'ubus';|const connect = null;|" \
    -e "s|^const CTL_BIN = .*|const CTL_BIN = '$T/zmesh-ctl';|" \
    -e "s|^const BACKHAUL_BIN = .*|const BACKHAUL_BIN = '$T/backhaul';|" \
    -e "s|^const SOCK_PATH = .*|const SOCK_PATH = '$T/sock';|" \
    -e "s|^const RP_DIR = .*|const RP_DIR = '$T/rp/';|" \
    -e "s|^const RP_MARK = .*|const RP_MARK = '$T/mark';|" \
    -e "s|\([^_a-z]\)cursor()|\1cursor('$T/etc', '$T/save')|g" \
    -e "s|^\([[:space:]]*\)system(|\1fake_system(|" \
    -e "s|^const CTL_BIN|function fake_system(c) { global.calls = [ ...(global.calls \|\| []), c ]; return 0; }\nconst CTL_BIN|" \
    "$RPC" > "$T/luci.zmesh"
LD_LIBRARY_PATH="${UCODE_LIB:-}" "$UCODE" "$HERE/test_roompon_rpc.uc" "$T/luci.zmesh" "$T"
