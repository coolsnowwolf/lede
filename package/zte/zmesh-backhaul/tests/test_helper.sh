#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# zmesh-backhaul.uc against a simulated hostapd, wpa_supplicant, nl80211, clock
# and bridge. Usage: test_helper.sh <ucode> <directory with fs.so>
set -e
UCODE=$1 LIB=$2
SRC=$(cd "$(dirname "$0")/../files" && pwd)/zmesh-backhaul.uc
T=$(mktemp -d)
trap 'rm -rf "${T:?}"' EXIT
fail() { echo "FAIL: $*"; cat "$T/calls" "$T/err"; exit 1; }

mkdir -p "$T/run" "$T/bin" "$T/sys/class/ieee80211/phy0" "$T/sys/class/ieee80211/phy1" \
	"$T/sys/class/net/br-lan/brif"
echo 0 > "$T/sys/class/ieee80211/phy0/index"
echo 1 > "$T/sys/class/ieee80211/phy1/index"
# glob() results are cut at /sys, so keep the depth of the real path
sed "s#'/var/run/#'$T/run/#; s#/sys/class/ieee80211/\*/index#$T&#; s#\`/sys/#\`$T/sys/#g;
     s#split(p, '/')\[4\]#split(substr(p, length('$T')), '/')[4]#;
     s#clock(true)\[0\]#+readfile('$T/now')#" \
	"$SRC" > "$T/helper.uc"

# The bridge. A port that is up before it is isolated is the loop to avoid
cat > "$T/bin/ip" <<EOT
#!/bin/sh
echo "ip \$*" >> $T/calls
[ ! -e $T/no_bridge ] || exit 1
[ "\$(cat $T/sys/class/net/mesh0/flags)" = 0x1002 ] || echo "PORT WHILE UP" >> $T/calls
mkdir -p $T/sys/class/net/mesh0/brport $T/sys/class/net/br-lan/brif/mesh0
echo 0 > $T/sys/class/net/mesh0/brport/isolated
echo 1 > $T/sys/class/net/mesh0/brport/learning
EOT
cat > "$T/bin/bridge" <<EOT
#!/bin/sh
echo "bridge \$*" >> $T/calls
[ ! -e $T/no_isolation ] || exit 0
while [ \$# -gt 1 ]; do
	case "\$1 \$2" in
	"isolated on"|"learning on") echo 1 > $T/sys/class/net/mesh0/brport/\$1 ;;
	"isolated off"|"learning off") echo 0 > $T/sys/class/net/mesh0/brport/\$1 ;;
	esac
	shift
done
EOT
cat > "$T/bin/wifi" <<EOT
#!/bin/sh
echo "wifi \$*" >> $T/calls
EOT
chmod +x "$T/bin/ip" "$T/bin/bridge" "$T/bin/wifi"
PATH=$T/bin:$PATH

# phy0 is a multi-radio phy, 5 GHz is its radio 1; phy1 has the upper half of
# 5 GHz only. A channel in the file "avail" had its CAC, one in "nop" had radar
cat > "$T/nl80211.uc" <<EOT
import { readfile } from 'fs';
import { phy_open, wdev_remove } from '$T/common.uc';
export function error() { return null; }
const c = { NL80211_CMD_NEW_INTERFACE: 7, NL80211_CMD_DEL_INTERFACE: 8, NL80211_IFTYPE_MESH_POINT: 7,
	    NL80211_CMD_GET_WIPHY: 1, NL80211_CMD_GET_INTERFACE: 5, NLM_F_DUMP: 768,
	    NL80211_IFTYPE_AP: 3, NL80211_CMD_GET_STATION: 17 };
function phy(n, from, to, avail, nop) {
	const freqs = [ { freq: 2437 } ];
	for (let ch = 36; ch <= 177; ch += (ch == 64 ? 36 : (ch == 144 ? 5 : 4))) {
		const f = { freq: 5000 + 5 * ch };
		if (ch < from || ch > to)
			f.disabled = true;
		if (ch >= 52 && ch <= 144) {
			f.radar = true;
			f.dfs_state = index(nop, '' + ch) >= 0 ? 1 : (index(avail, '' + ch) >= 0 ? 2 : 0);
			f.dfs_cac_time = ch >= 120 && ch <= 128 ? 600000 : 60000;
		}
		push(freqs, f);
	}
	return { wiphy: n, wiphy_bands: [ null, { freqs } ],
		 radios: n ? null : [ { index: 0, freq_ranges: [ { start: 2401000, end: 2495000 } ] },
				      { index: 1, freq_ranges: [ { start: 5150000, end: 5895000 } ] } ] };
}
function request(cmd, flags, req) {
	if (cmd == 8)
		return wdev_remove(req.dev);
	if (cmd == 7 && req.iftype == 7 && (req.wiphy || req.vif_radio_mask == 2 || req.vif_radio_mask == null))
		return phy_open('phy' + req.wiphy).wdev_add(req.ifname, { mode: 'mesh' });
	const avail = split(trim(readfile('$T/avail') || ''), ' '), nop = split(trim(readfile('$T/nop') || ''), ' ');
	if (cmd == 1)
		return [ phy(0, 36, +(readfile('$T/top') || 177), avail, nop), phy(1, 100, 177, avail, nop) ];
	return cmd == 5 ? json(readfile('$T/ifaces')) : [ { sta_info: { plink_state: 4 } }, { sta_info: { plink_state: 1 } } ];
}
export { c as 'const', request };
EOT
cat > "$T/uci.uc" <<EOT
import { readfile } from 'fs';
export function cursor() { return { get_all: () => json(readfile('$T/uci') || '{}') }; };
EOT
cat > "$T/common.uc" <<EOT
import { readfile, writefile, mkdir, rmdir, unlink } from 'fs';
function wdev_remove(n) {
	const d = '$T/sys/class/net/' + n;
	writefile('$T/ifaces', sprintf('%J', filter(json(readfile('$T/ifaces')), (w) => w.ifname != n)));
	for (let f in [ '/flags', '/brport/isolated', '/brport/learning' ])
		unlink(d + f);
	for (let f in [ d + '/brport', d, '$T/sys/class/net/br-lan/brif/' + n ])
		rmdir(f);
}
function phy_open(phy, radio) {
	return {
		macaddr_init: () => null, macaddr_next: () => '02:00:00:00:00:10',
		wdev_add: (n, d) => {
			const l = json(readfile('$T/ifaces'));
			push(l, { ifname: n, iftype: 7, wiphy: phy == 'phy1' ? 1 : 0, mode: d.mode });
			writefile('$T/ifaces', sprintf('%J', l));
			mkdir('$T/sys/class/net/' + n);
			writefile('$T/sys/class/net/' + n + '/flags', '0x1002\n');
			system('echo create ' + n + ' ' + phy + ' >> $T/calls');
		}
	};
}
export { phy_open, wdev_remove };
EOT
cat > "$T/ubus.uc" <<EOT
import { readfile, writefile, open } from 'fs';
let err;
function call(o, m, a) {
	const f = open('$T/calls', 'a');
	f.write(sprintf('%s %s %J\n', o, m, a));
	f.close();
	err = null;
	if (m == 'status')
		return json(readfile('$T/wireless') || 'null') ||
		       { radio0: { autostart: true, up: true, config: { band: '2g', channel: 1, htmode: 'HE40' } },
			 radio1: { autostart: !readfile('$T/wifi_down'), up: true,
				   config: { band: '5g', ...json(readfile('$T/user') || '{}') } } };
	if (m == 'get_status') {
		const s = json(readfile('$T/hostapd') || 'null');
		if (!s)
			err = 'Not found';
		return s;
	}
	const l = json(readfile('$T/ifaces'));
	if (m == 'config_add') {
		const width = +match(readfile(a.config), /max_oper_chwidth=(.)/)[1];
		writefile('$T/sys/class/net/' + a.iface + '/flags', '0x1003\n');
		for (let w in l)
			if (w.ifname == a.iface && !(width == 2 && readfile('$T/no_160'))) {
				w.wiphy_freq = +match(readfile(a.config), /frequency=([0-9]+)/)[1];
				w.channel_width = width == 2 ? 5 : (width ? 3 : 1);
				w.center_freq1 = w.wiphy_freq + (width == 2 ? 70 : (width ? 30 : 0));
			}
	}
	if (m == 'switch_chan') {
		if (a.freq == +readfile('$T/refused')) {
			err = 'Not found';
			return null;
		}
		for (let w in (readfile('$T/stuck') ? [] : l))
			if (w.iftype == 3 && w.wiphy_freq > 5000 && o == 'hostapd.' + w.ifname) {
				w.wiphy_freq = a.freq;
				w.center_freq1 = a.center_freq1;
				w.channel_width = a.bandwidth == 160 ? 5 : (a.bandwidth == 80 ? 3 : (a.bandwidth == 40 ? 2 : 1));
			}
	}
	writefile('$T/ifaces', sprintf('%J', l));
	return {};
}
export function connect() { return { call, error: () => err }; };
EOT

NOW=1000 LIMIT=
wait_s() { NOW=$((NOW + $1)); echo $NOW > "$T/now"; }
run() {
	rc=0
	: > "$T/calls"
	$LIMIT "$UCODE" -L "$T/*.uc" -L "$LIB/*.so" "$T/helper.uc" "$@" 2> "$T/err" || rc=$?
}
up() { run up "$T/conf" br-lan; }
# Like zmesh-agent, every 3 s, for $1 seconds; the calls of all are in "all"
up_for() {
	: > "$T/all"
	end=$((NOW + $1))
	while [ $NOW -lt $end ]; do
		up
		cat "$T/calls" >> "$T/all"
		wait_s 3
	done
}
has() { grep -q -- "$1" "$T/calls"; }
did() { grep -q -- "$1" "$T/all"; }
file() { [ -e "$T/$1" ]; }
del() { for f in "$@"; do rm -f "${T:?}/$f"; done; }
wlan() { # name phy freq width-enum center
	echo "{\"ifname\":\"$1\",\"iftype\":3,\"wiphy\":$2,\"wiphy_freq\":$3,\"channel_width\":$4,\"center_freq1\":$5}"
}
fresh() {
	del run/wpa_supplicant-mesh0.conf run/zmesh-backhaul.json run/hostapd-phy0.1.conf \
		avail nop hostapd top wireless
	if file sys/class/net/mesh0; then
		del sys/class/net/mesh0/flags sys/class/net/mesh0/brport/isolated sys/class/net/mesh0/brport/learning
		rmdir "$T/sys/class/net/mesh0/brport" "$T/sys/class/net/mesh0" "$T/sys/class/net/br-lan/brif/mesh0"
	fi
	wait_s 1000
}
ap() { # freq width-enum center [ifname]
	echo "[$(wlan phy0-ap1 0 2437 1 2437),$(wlan "${4:-phy0.1-ap0}" 0 "$1" "$2" "$3")]" > "$T/ifaces"
	fresh
}
# The access point alone, mesh0 stays: off, or on another channel
ap_off() { sed -i 's/\("ifname": *"phy0.1-ap0"[^}]*\)"wiphy_freq": *[0-9]*,/\1/' "$T/ifaces"; }
ap_moves() {
	ap_off
	sed -i "s/\"ifname\": *\"phy0.1-ap0\"\([^}]*\)\"channel_width\": *[0-9]*\([^}]*\)\"center_freq1\": *[0-9]*/\"ifname\":\"phy0.1-ap0\",\"wiphy_freq\":$1\1\"channel_width\":$2\2\"center_freq1\":$3/" "$T/ifaces"
}
hostapd_conf() { printf 'interface=x\ncountry_code=DE\nbeacon_int=%s\n' "${1:-100}" > "$T/run/hostapd-phy0.1.conf"; }
conf() {
	printf 'mode=auto\nchannel=%s\ncontroller=02:00:00:00:00:01\nmesh_id=a b=c\nmesh_key=%s\n' "$1" "$2" > "$T/conf"
}
calls() { grep -c . "$T/calls" || true; }
C="$T/run/wpa_supplicant-mesh0.conf"
TOUCHED='wifi\|switch_chan\|create'

# From 149 to 36, then mesh0, then nothing more to do. 80 MHz: the upper half
# of 160 has radar channels without a CAC
ap 5745 3 5775
conf 36 'k"ey 0123'
up; [ "$rc" = 1 ] && ! has "$TOUCHED" || fail "quoted key"
conf 36 'key 0123'
up; [ $rc = 2 ] || fail "switch rc $rc"
has '"sec_channel_offset": 1, "bandwidth": 80, "freq": 5180, "center_freq1": 5210' || fail "CSA"
hostapd_conf 200
up; [ $rc = 2 ] || fail "create rc $rc"
# Isolated before it can send or get a frame, and nothing goes through it yet
printf '%s\n' 'create mesh0 phy0' 'ip link set mesh0 master br-lan' \
	'bridge link set dev mesh0 isolated on learning off flood off mcast_flood off bcast_flood off locked on' \
	'wpa_supplicant config_add' > "$T/want"
grep -o '^create.*\|^ip.*\|^bridge.*\|^PORT.*\|^wpa_supplicant config_add' "$T/calls" | cmp - "$T/want" || fail "order"
[ "$(stat -c %a "$C")" = 600 ] || fail "mode of the file with the key"
grep -q 'sae_password="key 0123"' "$C" && grep -q 'ssid=6120623d63$' "$C" &&
	grep -q 'frequency=5180' "$C" && grep -q 'max_oper_chwidth=1' "$C" &&
	grep -q 'beacon_int=200' "$C" || fail "supplicant conf"
grep -q 'country' "$C" && fail "country without radar channels"
grep -q 'key' "$T/calls" "$T/err" && fail "key logged"
up; [ $rc = 0 ] || fail "not up"
up; [ $rc = 0 ] && [ "$(calls)" = 0 ] || fail "not idempotent"
run status > "$T/status"; [ $rc = 0 ] && grep -q "\"peers\": 1" "$T/status" &&
	grep -q '"isolated": true' "$T/status" || fail "status"
# Put out of the bridge by a network reload: made again, not put in while up
rmdir "$T/sys/class/net/br-lan/brif/mesh0"
up; has config_remove && has 'isolated on' || fail "not made again"
has 'PORT WHILE UP' && fail "enslaved while up"

# New key: made again. New channel: moved again, the first channel is kept
conf 36 'another key'
up; [ $rc = 2 ] && has config_remove && has config_add || fail "new key"
conf 161 'another key'
up; [ $rc = 2 ] || fail "new channel"
has '"sec_channel_offset": -1, "bandwidth": 80, "freq": 5805, "center_freq1": 5775' || fail "161"
up; up; [ $rc = 0 ] || fail "161 mesh"
run down; [ $rc = 0 ] || fail "down"
has '"bandwidth": 80, "freq": 5745, "center_freq1": 5775' || fail "back"
del run/hostapd-phy0.1.conf
! file sys/class/net/mesh0 && [ -z "$(ls "$T/run")" ] || fail "left over"

# The controller: the port is open, but isolated before it is up just as well
ap 5180 3 5210
echo '{"backhaul_policy":"auto","backhaul_channel":"36","mesh_key":"another key","bridge":"br-lan"}' > "$T/uci"
LIMIT="timeout 2"
run watch
LIMIT=
printf '%s\n' 'create mesh0 phy0' 'ip link set mesh0 master br-lan' \
	'bridge link set dev mesh0 isolated on learning on flood on mcast_flood on bcast_flood on locked off' \
	'wpa_supplicant config_add' > "$T/want"
grep -o '^create.*\|^ip.*\|^bridge.*\|^PORT.*\|^wpa_supplicant config_add' "$T/calls" | cmp - "$T/want" || fail "controller"
echo '{"backhaul_policy":"wired","mesh_key":"another key"}' > "$T/uci"
ap 5180 3 5210
LIMIT="timeout 2"
run watch
LIMIT=
[ "$(calls)" = 0 ] || fail "controller: wired"

# No isolation, no mesh0
conf 36 'another key'
for i in no_isolation no_bridge; do
	ap 5180 3 5210
	echo 1 > "$T/$i"
	up; [ $rc = 1 ] && ! file sys/class/net/mesh0 && ! has config_add || fail "mesh0 with $i"
	del $i
done

# Right channel with 160 MHz: the access point keeps it, mesh0 has it too
wide() {
	ap 5180 5 5250
	echo 52 56 60 64 > "$T/avail"
}
wide
hostapd_conf
conf 36 'another key'
up; [ $rc = 2 ] || fail "160"
has switch_chan && fail "needless switch"
grep -q 'max_oper_chwidth=2' "$C" && grep -q '^country=DE$' "$C" || fail "mesh0 not 160"
up; [ $rc = 0 ] || fail "160 up"
run down; has switch_chan && fail "down moves what up did not"
# mesh0 does not come up like that: 80, and the access point still keeps 160
wide
hostapd_conf
echo 1 > "$T/no_160"
up_for 12; grep -q 'max_oper_chwidth=2' "$C" || fail "160 given up early"
up_for 12; grep -q 'max_oper_chwidth=1' "$C" || fail "no 80 after 160"
up_for 60; [ $rc = 0 ] && ! did 'config_add\|switch_chan' || fail "80 beside 160"
del no_160
# Without a country wpa_supplicant takes no radar channel
wide
up; grep -q 'max_oper_chwidth=1' "$C" || fail "160 without country"
# Moved with 160 MHz where that needs no CAC any more
ap 5745 5 5815
echo 52 56 60 64 > "$T/avail"
up; has '"bandwidth": 160, "freq": 5180, "center_freq1": 5250' || fail "160 kept"
ap 5745 5 5815
up; has '"bandwidth": 80, "freq": 5180, "center_freq1": 5210' || fail "160 without a CAC"
wide
conf 149 'another key'
up; has '"bandwidth": 160, "freq": 5745, "center_freq1": 5815' || fail "160 at 149"
# Channel 165 is the last one of the country: 80 MHz
wide
echo 165 > "$T/top"
up; has '"bandwidth": 80, "freq": 5745, "center_freq1": 5775' || fail "80 at 149"

# Two 5 GHz radios, whichever is first in the list
two() { # freq center (phy0) freq center (phy1) [order]
	ap 5180 3 5210
	a=$(wlan phy0.1-ap0 0 "$1" 3 "$2") b=$(wlan phy1-ap0 1 "$3" 3 "$4")
	if [ -z "$5" ]; then echo "[$a,$b]"; else echo "[$b,$a]"; fi > "$T/ifaces"
	echo 100 104 108 112 > "$T/avail"
}
for order in "" 1; do
	conf 36 'another key'
	two 5745 5775 5500 5530 $order
	up; has 'hostapd.phy0.*"freq": 5180' || fail "36 is on phy0"
	up; has 'create mesh0 phy0' || fail "mesh0 on phy0"
	conf 149 'another key'
	two 5180 5210 5745 5775 $order
	up; has 'create mesh0 phy1' && ! has switch_chan || fail "149 is on phy1 already"
	# The new channel is one of the other radio only
	conf 36 'another key'
	up; has config_remove && has 'create mesh0 phy0' && ! has switch_chan || fail "not over to phy0"
	conf 149 'another key'
	two 5180 5210 5805 5775 $order
	up; has 'hostapd.phy0.*"freq": 5745' || fail "149: the first one"
done
# Only one is up yet, the right one is still starting
a=$(wlan phy0.1-ap0 0 5180 3 5210) b=$(wlan phy1-ap0 1 5745 3 5775)
starting() {
	fresh
	echo "[$a]" > "$T/ifaces"
	echo "{\"radio0\":{\"autostart\":true,\"up\":true,\"config\":{\"band\":\"5g\"}},
		\"radio1\":{\"autostart\":true,\"up\":false,\"pending\":$1,\"config\":{\"band\":\"5g\"}}}" > "$T/wireless"
}
starting true
up; [ $rc = 2 ] && ! has "$TOUCHED" || fail "first one up taken"
echo "[$a,$b]" > "$T/ifaces"
up; wait_s 30; up; has 'create mesh0 phy1' || file sys/class/net/mesh0 || fail "right one not taken"
starting false
up_for 40; did switch_chan || fail "waits for ever for a radio"

# A radar check runs, 60 s or 600 s: no "wifi up", no switch, no mesh0. hostapd
# has no object for the network yet
cac() { # freq center seconds
	ap "$1" 3 "$2"
	conf 36 'another key'
	up_for "$3"
	[ $rc = 2 ] && ! did "$TOUCHED" || fail "CAC of $3 s disturbed"
}
cac 5500 5530 60
echo 100 104 108 112 > "$T/avail"
up; has '"freq": 5180' || fail "not moved after the CAC"
cac 5600 5610 600
echo 116 120 124 128 > "$T/avail"
up; has '"freq": 5180' || fail "not moved after the long CAC"
# 160 MHz on 36 itself
ap 5180 5 5250
hostapd_conf
up_for 60; ! did "$TOUCHED" || fail "CAC on 36"
echo 52 56 60 64 > "$T/avail"
up; ! has switch_chan && has 'create mesh0' && grep -q 'max_oper_chwidth=2' "$C" || fail "36 after the CAC"
# hostapd knows more: a CAC longer than expected; a driver with its own CAC
ap 5500 3 5530
echo '{"status":"DFS","dfs":{"cac_active":true,"cac_seconds_left":5}}' > "$T/hostapd"
up_for 200; [ $rc = 2 ] && ! did "$TOUCHED" || fail "cac_active"
echo '{"status":"ENABLED","dfs":{"cac_active":false}}' > "$T/hostapd"
up; has '"freq": 5180' || fail "ENABLED"
# "down" does not touch it either
ap 5500 3 5530
echo '{"radio":"phy0.1","orig":{"freq":5745,"width":80,"center":5775}}' > "$T/run/zmesh-backhaul.json"
run down; ! has "$TOUCHED" || fail "down in a CAC"

# The networks are gone after a Wi-Fi restart: mesh0 makes room, the radio is
# started once, and not again while a CAC could run
ap 5180 3 5210
conf 36 'another key'
up; up; [ $rc = 0 ] && ! has switch_chan || fail "same channel"
ap_off
up_for 18; file sys/class/net/mesh0 && ! did wifi || fail "gone too early"
up_for 6; ! file sys/class/net/mesh0 || fail "mesh0 does not make room"
did 'wifi up radio1' || fail "wifi up"
up_for 60; did wifi && fail "wifi up again"
# It comes and goes: started again only after the time of the longest CAC
ap_moves 5180 3 5210
up_for 9; file sys/class/net/mesh0 || fail "mesh0 after wifi up"
ap_off
up_for 540; ! file sys/class/net/mesh0 && ! did wifi || fail "wifi up in a loop"
up_for 120; [ "$(grep -c wifi "$T/all")" = 1 ] || fail "no second wifi up"
# After it has run with mesh0 for a while a new restart gets its start again
ap_moves 5180 3 5210
up_for 150; [ $rc = 0 ] && ! did wifi || fail "mesh0 after the second wifi up"
ap_off
up_for 30; [ "$(grep -c wifi "$T/all")" = 1 ] || fail "no wifi up after a quiet time"
# "wifi down" stays down
ap 5180 3 5210
up; up; [ $rc = 0 ] || fail "mesh again"
echo 1 > "$T/wifi_down"
ap_off
up_for 60
! file sys/class/net/mesh0 || fail "mesh0 after wifi down"
did wifi && fail "wifi up after wifi down"
del wifi_down

# Radar in 52-64: hostapd stops, checks 100, starts there; mesh0 makes room, then
# the access point is back on 36 with one switch, as wide as is possible now
wide
hostapd_conf
up; up; [ $rc = 0 ] || fail "160 before radar"
del avail; echo 52 56 60 64 > "$T/nop"
up; [ $rc = 2 ] && ! file sys/class/net/mesh0 || fail "mesh0 in the way after radar"
ap_off
up_for 9
ap_moves 5500 3 5530
up_for 60; ! did "$TOUCHED" || fail "CAC after radar"
echo 100 104 108 112 > "$T/avail"
up_for 600
[ "$(grep -c switch_chan "$T/all")" = 1 ] && [ "$(grep -c 'create mesh0' "$T/all")" = 1 ] || fail "not back once"
did '"bandwidth": 80, "freq": 5180, "center_freq1": 5210' || fail "not back on 36"
did wifi && fail "reload after radar"
[ $rc = 0 ] || fail "mesh0 after radar"
# The access point is gone already: mesh0 leaves the radar channels at once, and
# the radio has its time to come back by itself
for i in 0 20; do
	wide
	hostapd_conf
	up; up; [ $rc = 0 ] || fail "160 before radar, $i"
	ap_off
	del avail; echo 52 56 60 64 > "$T/nop"
	up; ! file sys/class/net/mesh0 && ! has wifi || fail "mesh0 on a radar channel"
	wait_s 3
	up_for 15; ! did wifi || fail "wifi up too early after radar"
	[ $i = 0 ] || { up_for 60; [ "$(grep -c wifi "$T/all")" = 1 ] || fail "no wifi up after radar"; }
	ap_moves 5745 3 5775
	up_for 30; [ $rc = 0 ] && ! did wifi || fail "not back after radar, $i"
done
# mesh0 went to the new channel with it: its removal ends the CAC of the access
# point too, and nobody but the helper can start the radio again
wide
hostapd_conf
up; up; [ $rc = 0 ] || fail "160 before radar, both"
del avail; echo 52 56 60 64 > "$T/nop"
ap_moves 5500 3 5530
up; [ $rc = 2 ] && ! file sys/class/net/mesh0 && ! has wifi || fail "mesh0 in the CAC after radar"
ap_off
up_for 15; ! did wifi || fail "wifi up too early, both"
up_for 12; did 'wifi up radio1' || fail "no wifi up after the CAC was cut off"
ap_moves 5500 3 5530
up_for 60; ! did "$TOUCHED" || fail "CAC after wifi up"
echo 100 104 108 112 > "$T/avail"
up_for 30; [ $rc = 0 ] && ! did wifi || fail "not back after radar, both"
echo 100 104 108 112 > "$T/avail"
# hostapd does not want to: still no reload
echo 5180 > "$T/refused"
ap_moves 5500 3 5530
up_for 60; did switch_chan && ! did wifi || fail "reload when refused"
del refused
echo 1 > "$T/stuck"
up_for 60; [ "$(grep -c switch_chan "$T/all")" -le 4 ] || fail "switch every time"
del stuck

# 40 and 20 MHz, radio unknown to hostapd, radar channel, bad key
ap 5745 2 5755 phy0-ap0
conf 40 'another key'
up; [ $rc = 2 ] || fail "40"
has '"sec_channel_offset": -1, "bandwidth": 40, "freq": 5200, "center_freq1": 5190' || fail "40 args"
ap 5745 1 5745
conf 44 'another key'
up; [ $rc = 2 ] || fail "20 MHz"
for i in "52 longenough" "36 short"; do
	# shellcheck disable=SC2086
	conf $i
	up; [ $rc = 1 ] && [ "$(calls)" = 0 ] || fail "$i accepted"
done

# The user has set another channel meanwhile: that one, not the one before
back() { # channel htmode channels-with-a-valid-CAC expected-call
	echo "{\"channel\":\"$1\",\"htmode\":\"$2\"}" > "$T/user"
	ap 5745 5 5815
	conf 36 'another key'
	up; [ $rc = 2 ] || fail "up before $1"
	echo "$3" > "$T/avail"
	run down; [ $rc = 0 ] || fail "down to $1"
	if [ -n "$4" ]; then
		has "$4" || fail "back to $1 $2"
	else
		has switch_chan && fail "$1 is right already"
	fi
	del user
}
back 44 HE160 "52 56 60 64" '"sec_channel_offset": 1, "bandwidth": 160, "freq": 5220, "center_freq1": 5250'
back 44 HE160 "" '"sec_channel_offset": 1, "bandwidth": 80, "freq": 5220, "center_freq1": 5210'
back 157 EHT80 "" '"bandwidth": 80, "freq": 5785, "center_freq1": 5775'
back 104 VHT40 "100 104" '"sec_channel_offset": -1, "bandwidth": 40, "freq": 5520, "center_freq1": 5510'
back 132 HE80 "132 136 140 144" '"freq": 5660, "center_freq1": 5690'
back auto HE80 "" '"bandwidth": 160, "freq": 5745, "center_freq1": 5815'
back 36 HE80 "" ''
# No CAC for it, or refused: the one before the backhaul
back 104 HE40 "" '"bandwidth": 160, "freq": 5745, "center_freq1": 5815'
echo 5520 > "$T/refused"
back 104 HE40 "100 104" '"bandwidth": 160, "freq": 5745, "center_freq1": 5815'
del refused
echo "test_helper: OK"
