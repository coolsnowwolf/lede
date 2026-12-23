#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host test of the RoomPON part of zmeshd.init with a real uci binary on a
# temp config dir: off by default, when it runs, zmesh_mode,
# roompon-conf.json, and what start and reload do.
# Usage: test_zte_roompon_uci.sh <path to uci>   (python3 checks the JSON)
set -u
UCI_BIN=${1:-uci}
HERE=$(cd "$(dirname "$0")" && pwd)
INIT=$HERE/../files/zmeshd.init
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fails=0

mkdir "$T/bin" "$T/etc" "$T/save" "$T/run"
cat > "$T/bin/uci" <<EOS
#!/bin/sh
exec "$UCI_BIN" -c "$T/etc" -t "$T/save" "\$@"
EOS
chmod +x "$T/bin/uci"
PATH="$T/bin:$PATH"

ok() { echo "ok    $1"; }
bad() { echo "FAIL  $1"; fails=$((fails + 1)); }
is() {	# <name> <got> <want>
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1: '$2' (want '$3')"; fi
}
ucis() {	# <config> <uci set args...>
	c=$1; shift
	for a in "$@"; do uci set "$a"; done
	uci commit "$c"
}
# run code with the functions of zmeshd.init; procd and the parts that need
# a router are stubs, "zmeshd" in $T/up means the instance runs
init_eval() {
	(
		. "$INIT" 2>/dev/null
		RUN_DIR=$T/run
		CONF_JSON=$T/run/zmeshd.json
		MODE_FILE=$T/run/mode
		SOCK_PATH=$T/run/none.sock
		ROOMPON_CONF=$T/run/roompon-conf.json
		ROOMPON_MARK=$T/mark
		config_load() { :; }
		config_get() { eval "$1=\$(uci -q get zmesh.$2.$3 || echo \"\${4:-}\")"; }
		config_get_bool() { eval "$1=\$(uci_bool \"\$(uci -q get zmesh.$2.$3)\" \"\${4:-0}\")"; }
		config_list_foreach() { :; }
		config_foreach() { :; }
		seed_enroll_file() { :; }
		restore_local_wifi_if_disabled() { :; }
		procd_open_instance() { echo "instance $1"; }
		procd_set_param() { [ "$1" = command ] && case "$*" in *--mgmt-only*) echo "mgmt-only" ;; esac; }
		procd_append_param() { :; }
		procd_close_instance() { :; }
		procd_add_reload_trigger() { echo "trigger $1"; }
		procd_running() { [ -e "$T/up" ]; }
		procd_send_signal() { echo "signal $3"; }
		eval "$1"
	) | tr '\n' ' ' | sed 's/ $//'
}
RL='start() { echo start; }; stop() { echo stop; }; generate_json_config() { echo full-json; }; reload_service'
# the same with zmeshd running (the socket test needs a socket)
RLUP='SOCK_PATH=$T/run/up.sock; '$RL

python3 -c 'import socket,sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' "$T/run/up.sock"

# 1. shipped config: off
cp "$HERE/../files/zmesh.config" "$T/etc/zmesh"
printf "config global 'global'\n\toption enabled '1'\n" > "$T/etc/zte_fttr"
touch "$T/mark"
is "shipped config: section" "$(uci -q get zmesh.roompon)" roompon
is "shipped config: enabled 0" "$(uci -q get zmesh.roompon.enabled)" 0
is "shipped config: require_fttr 1" "$(uci -q get zmesh.roompon.require_fttr)" 1
is "shipped config: not wanted" "$(init_eval 'roompon_wanted || echo no')" no
ucis zmesh zmesh.global.enabled=0
is "shipped config, Mesh off: mode off" "$(init_eval zmesh_mode)" off
is "shipped config, Mesh off: start runs nothing" "$(init_eval start_service)" ""
is "shipped config, Mesh off: reload stops, as without RoomPON" "$(init_eval "$RL")" stop

# 2. a config from before RoomPON: no section, or a section without options
uci delete zmesh.roompon; uci commit zmesh
is "no section: mode off" "$(init_eval zmesh_mode)" off
ucis zmesh zmesh.roompon=roompon
is "no enabled option: mode off" "$(init_eval zmesh_mode)" off

# 3. on: needs the FTTR master unless require_fttr is 0
ucis zmesh zmesh.roompon.enabled=1
is "Mesh off, FTTR master: mode mgmt" "$(init_eval zmesh_mode)" mgmt
ucis zte_fttr zte_fttr.global.enabled=0
is "Mesh off, no FTTR master: mode off" "$(init_eval zmesh_mode)" off
is "no FTTR master: reload keeps the service registered" "$(init_eval "$RL")" start
ucis zmesh zmesh.roompon.require_fttr=0
is "require_fttr 0: mode mgmt" "$(init_eval zmesh_mode)" mgmt
rm -f "$T/mark"
is "not built in: mode off" "$(init_eval zmesh_mode)" off
is "not built in: reload stops" "$(init_eval "$RL")" stop
is "not built in: triggers" "$(init_eval service_triggers)" "trigger zmesh"
touch "$T/mark"
is "built in: triggers" "$(init_eval service_triggers)" "trigger zmesh trigger zte_fttr"
ucis zmesh zmesh.global.enabled=1
is "Mesh on: mode full" "$(init_eval zmesh_mode)" full
printf "config prplmesh 'config'\n\toption enabled '1'\n" > "$T/etc/prplmesh"
is "prplMesh on: mode mgmt" "$(init_eval zmesh_mode)" mgmt
rm -f "$T/etc/prplmesh"
ucis zmesh zmesh.global.fttr_slave=1
is "fttr_slave: mode off" "$(init_eval zmesh_mode)" off
uci delete zmesh.global.fttr_slave; uci commit zmesh

# 4. roompon-conf.json
uci set zmesh.roompon.sn='A"B\C'
uci add_list zmesh.roompon.master_cap=5
uci add_list zmesh.roompon.master_cap=46
uci set zmesh.roompon.unknown=1
uci commit zmesh
init_eval generate_roompon_conf
if python3 - "$T/run/roompon-conf.json" <<'EOP'
import json, sys
c = json.load(open(sys.argv[1]))
assert c["sn"] == 'A"B\\C', c
assert c["master_cap"] == ["5", "46"], c
assert c["enabled"] == "1" and c["require_fttr"] == "0", c
assert "unknown" not in c
EOP
then ok "roompon-conf.json: valid JSON, strings and lists"; else bad "roompon-conf.json"; fi
is "roompon-conf.json mode 600" "$(stat -c %a "$T/run/roompon-conf.json" 2>/dev/null)" 600
ucis zmesh zmesh.roompon.enabled=0
init_eval generate_roompon_conf
[ -e "$T/run/roompon-conf.json" ] && bad "off: file removed" || ok "off: file removed"
ucis zmesh zmesh.roompon.enabled=1

# 5. start and reload in the two modes
ucis zmesh zmesh.global.enabled=0
is "start, Mesh off: zmeshd --mgmt-only" "$(init_eval start_service)" "instance zmeshd mgmt-only"
is "start, Mesh off: mode file" "$(cat "$T/run/mode")" mgmt
python3 -c 'import json,sys; c=json.load(open(sys.argv[1])); assert c == {"mgmt_only": True, "fttr_master": False}' "$T/run/zmeshd.json" &&
	ok "zmeshd.json for --mgmt-only" || bad "zmeshd.json for --mgmt-only"
touch "$T/up"
is "reload mgmt -> mgmt: signal" "$(init_eval "$RLUP")" "signal HUP"
ucis zmesh zmesh.global.enabled=1
is "reload mgmt -> full: restart" "$(init_eval "$RLUP")" start
is "start, Mesh on: zmeshd" "$(init_eval 'generate_json_config() { :; }; start_service')" "instance zmeshd"
is "start, Mesh on: mode file" "$(cat "$T/run/mode")" full
is "reload full -> full: signal" "$(init_eval "$RLUP")" "full-json signal HUP"
ucis zmesh zmesh.global.enabled=0
is "reload full -> mgmt: restart" "$(init_eval "$RLUP")" start
ucis zmesh zmesh.roompon.enabled=0
is "reload, both off: stop" "$(init_eval "$RLUP")" stop

echo "$fails failure(s)"
[ "$fails" -eq 0 ]
