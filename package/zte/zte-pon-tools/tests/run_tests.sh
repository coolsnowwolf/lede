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
