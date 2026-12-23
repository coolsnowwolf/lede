#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host tests of zte-pon-tools: sh tests/run_tests.sh [CC]
set -eu

here="$(cd "$(dirname "$0")" && pwd)"
src="$here/../src"
CC="${1:-${CC:-cc}}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT INT TERM

cat > "$tmp/hotplug-call" <<'EOF'
#!/bin/sh
leak=no
[ -e "/proc/$$/fd/77" ] && leak=yes
printf 'RUN %s\nACTION=%s\nIFNAME=%s\nPON_MODE=%s\nOLT_EQUIPMENT_ID=%s\nAUTH_STATUS=%s\nLEAK=%s\nEND\n' \
	"$1" "$ACTION" "$IFNAME" "$PON_MODE" "$OLT_EQUIPMENT_ID" "$AUTH_STATUS" "$leak" \
	>> "$(dirname "$0")/hotplug.log"
EOF
chmod 0755 "$tmp/hotplug-call"
mkdir "$tmp/hotplug.d"

"$CC" -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-DTEST_DIR="\"$tmp\"" \
	-DZTE_PON_FTTR_STATE_PATH="\"$tmp/zte-pon-fttr.state\"" \
	-DZTE_HOTPLUG_CALL="\"$tmp/hotplug-call\"" \
	-DZTE_HOTPLUG_DIR="\"$tmp/hotplug.d\"" \
	-I"$src" -o "$tmp/test_fttr_event" \
	"$here/test_fttr_event.c" "$src/fttr_event.c"
"$tmp/test_fttr_event"

# linux/zte_pon.h only exists as a kernel patch: take it from there
mkdir -p "$tmp/include/linux"
awk '/^--- / { on = 0 }
	on && /^\+/ { print substr($0, 2) }
	/^\+\+\+ b\/include\/uapi\/linux\/zte_pon\.h/ { on = 1 }' \
	"$here"/../../../../target/linux/zte/patches-*/420-net-zx279133-pon.patch \
	> "$tmp/include/linux/zte_pon.h"

"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-I"$tmp/include" -I"$src" -o "$tmp/test_olt_reboot" \
	"$here/test_olt_reboot.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
	"$src/omci_flow.c" -lm
"$tmp/test_olt_reboot"

"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-I"$tmp/include" -I"$src" -o "$tmp/test_mgmt_vlan" \
	"$here/test_mgmt_vlan.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
	"$src/omci_flow.c" -lm
"$tmp/test_mgmt_vlan"

"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-Wl,--wrap=ioctl \
	-DZTE_PON_FTTR_STATE_PATH="\"$tmp/zte-pon-fttr.state\"" \
	-DZTE_HOTPLUG_DIR="\"$tmp/hotplug.d\"" \
	-I"$tmp/include" -I"$src" -o "$tmp/test_epon_reset" \
	"$here/test_epon_reset.c" "$src/uci_cfg.c" "$src/omci_mib.c" \
	"$src/omci_flow.c" "$src/epon_oam.c" "$src/pon_peers.c" \
	"$src/fttr_event.c" -lm
"$tmp/test_epon_reset"

"$CC" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-I"$tmp/include" -I"$src" -o "$tmp/test_omci_redact" \
	"$here/test_omci_redact.c" "$src/uci_cfg.c" "$src/pon_peers.c" -lm
"$tmp/test_omci_redact"
