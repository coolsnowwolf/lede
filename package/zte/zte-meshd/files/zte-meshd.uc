#!/usr/bin/ucode
// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, writefile, access, glob, rename, unlink, basename, mkdir, open, stat, chmod, popen } from 'fs';
import { cursor } from 'uci';
import { connect } from 'ubus';
import * as uloop from 'uloop';

import mt76_hal from '/usr/share/zte-mesh/backends/mt76.uc';
import ath11k_hal from '/usr/share/zte-mesh/backends/ath11k.uc';
import ath12k_hal from '/usr/share/zte-mesh/backends/ath12k.uc';
import mtwifi_hal from '/usr/share/zte-mesh/backends/mtwifi.uc';
import generic_hal from '/usr/share/zte-mesh/backends/mac80211-generic.uc';
import fttr_hal from '/usr/share/zte-mesh/backends/fttr-omci.uc';
import proto_reg from '/usr/share/zte-mesh/protocols/registry.uc';
import l2_gen from '/usr/share/zte-mesh/protocols/l2_generic.uc';

/* Association times come from the wireless driver; without the module there are none. */
let nl80211 = null;
try {
	nl80211 = require('nl80211');
} catch (e) {
	nl80211 = null;
}

const WIRELESS_BAK_PATH = '/etc/zte-mesh-wireless.bak';
const WIRELESS_PENDING_SENTINEL = '/etc/zte-mesh-pending';
const NET_BAK_DIR = '/etc/zte-mesh-net.bak';
const NET_PENDING_SENTINEL = '/etc/zte-mesh-net-pending';
const DNSMASQ_HOLD_CONF = '/tmp/dnsmasq.d/zmesh-hold.conf';
const LED_TRIG_CACHE = '/tmp/zte-mesh-led-triggers.json';
const LED_SNAP_CACHE = '/tmp/zte-mesh-led-snapshot.json';
const LED_MUTE_FLAG = '/var/run/zte-leds-muted';
const SR1010_NETLED_PID = '/var/run/sr1010-netled.pid';
const SURVEY_JSON_PATH = '/tmp/zte-mesh-survey.json';
const FW_UPLOAD_PATH = '/tmp/zte_mesh_fw_upload.bin';
const FW_STATE_PATH = '/tmp/zte_mesh_upgrade_state.json';
const FW_PASS_TMP = '/tmp/zte_mesh_fw_pass.tmp';
const FW_HELPER_BIN = '/usr/libexec/zte-mesh/zte-mesh-upgrade';

/* Monotonic seconds via /proc/uptime (immune to RTC-less NTP steps) */
function mono_time() {
	const up = readfile('/proc/uptime');
	if (up)
		return int(split(up, /[ .]/)[0]);
	return time();
}

function sanitize_hex_mac(mac) {
	return lc(replace('' + (mac ?? ''), /[^0-9A-Fa-f]/g, ''));
}

function sanitize_uci_sec(id) {
	return replace(lc('' + (id ?? '')), /[^0-9a-z_]/g, '_');
}

function format_colon_mac(hex12) {
	const h = sanitize_hex_mac(hex12);
	if (length(h) != 12)
		return '';
	return sprintf('%s:%s:%s:%s:%s:%s',
		substr(h, 0, 2), substr(h, 2, 2), substr(h, 4, 2),
		substr(h, 6, 2), substr(h, 8, 2), substr(h, 10, 2));
}

function is_valid_mac_colon(mac) {
	return match(lc('' + (mac ?? '')), /^[0-9a-f]{2}(:[0-9a-f]{2}){5}$/) != null;
}

/* Provision or clean up optional batman-adv (bat0 + batmesh0) UCI sections (R2-052) */
function ensure_batman_network(enable) {
	const has_proto = access('/sys/module/batman_adv') && access('/lib/netifd/proto/batadv.sh');
	const uci = cursor();
	if (!uci.load('network'))
		return false;

	if (enable && has_proto) {
		let dirty = false;
		if (uci.get('network', 'bat0', 'proto') != 'batadv') {
			uci.set('network', 'bat0', 'interface');
			uci.set('network', 'bat0', 'proto', 'batadv');
			uci.set('network', 'bat0', 'routing_algo', 'BATMAN_IV');
			uci.set('network', 'bat0', 'bridge_loop_avoidance', '1');
			uci.set('network', 'bat0', 'distributed_arp_table', '1');
			uci.set('network', 'bat0', 'zmesh_managed', '1');
			dirty = true;
		}
		if (uci.get('network', 'batmesh0', 'proto') != 'batadv_hardif') {
			uci.set('network', 'batmesh0', 'interface');
			uci.set('network', 'batmesh0', 'proto', 'batadv_hardif');
			uci.set('network', 'batmesh0', 'master', 'bat0');
			uci.set('network', 'batmesh0', 'zmesh_managed', '1');
			dirty = true;
		}
		uci.foreach('network', 'device', (d) => {
			if (d.name == 'br-lan') {
				const ports = (type(d.ports) == 'array') ? [ ...d.ports ] :
					      (d.ports ? [ d.ports ] : []);
				if (!('bat0' in ports)) {
					push(ports, 'bat0');
					uci.set('network', d['.name'], 'ports', ports);
					dirty = true;
				}
			}
		});
		if (dirty) {
			uci.commit('network');
			system('/etc/init.d/network reload >/dev/null 2>&1 &');
		}
		return true;
	}

	let cleaned = false;
	if (uci.get('network', 'batmesh0', 'zmesh_managed') == '1') {
		uci.delete('network', 'batmesh0');
		cleaned = true;
	}
	if (uci.get('network', 'bat0', 'zmesh_managed') == '1') {
		uci.delete('network', 'bat0');
		uci.foreach('network', 'device', (d) => {
			if (d.name == 'br-lan' && d.ports) {
				const raw_p = (type(d.ports) == 'array') ? d.ports : [ d.ports ];
				const next_p = [];
				for (let p in raw_p)
					if (p != 'bat0') push(next_p, p);
				if (length(next_p) != length(raw_p))
					uci.set('network', d['.name'], 'ports', next_p);
			}
		});
		cleaned = true;
	}
	if (cleaned) {
		uci.commit('network');
		system('/etc/init.d/network reload >/dev/null 2>&1 &');
	}
	return false;
}

/* Remove zmesh-managed VAPs / MLD sections and re-enable any suspended default VAPs */
function teardown_managed_wireless() {
	let changed = false;
	if (type(mtwifi_hal.teardown_wireless) == 'function') {
		if (mtwifi_hal.teardown_wireless())
			changed = true;
	}
	ensure_batman_network(false);

	const uci = cursor();
	if (uci.load('wireless')) {
		const stale = [];
		let uci_dirty = false;
		uci.foreach('wireless', 'wifi-iface', (s) => {
			if (s.zmesh_managed == '1') {
				push(stale, s['.name']);
				uci_dirty = true;
			} else if (s.zmesh_suspended == '1') {
				uci.set('wireless', s['.name'], 'disabled', '0');
				uci.delete('wireless', s['.name'], 'zmesh_suspended');
				uci_dirty = true;
			}
		});
		uci.foreach('wireless', 'wifi-mld', (m) => {
			if (m.zmesh_managed == '1') {
				push(stale, m['.name']);
				uci_dirty = true;
			}
		});
		for (let sec in stale)
			uci.delete('wireless', sec);

		if (uci_dirty) {
			uci.commit('wireless');
			system('/sbin/wifi reload >/dev/null 2>&1 &');
			changed = true;
		}
	}
	for (let bh_if in [ 'zmesh_bsta', 'mesh0', 'apclii0', 'apcli0', 'zmesh_bh_ap' ]) {
		if (access(`/sys/class/net/${bh_if}`)) {
			system(`ip link set dev ${bh_if} nomaster >/dev/null 2>&1`);
			system(`ip link set dev ${bh_if} down >/dev/null 2>&1`);
		}
	}
	return changed;
}

if ('--teardown' in ARGV) {
	teardown_managed_wireless();
	exit(0);
}

uloop.init();
let _ubus_conn = connect();

function bus_call(obj, method, args) {
	if (!_ubus_conn)
		_ubus_conn = connect();
	if (!_ubus_conn)
		return null;
	const res = args ? _ubus_conn.call(obj, method, args) : _ubus_conn.call(obj, method);
	if (res == null) {
		const err = _ubus_conn.error();
		if (err == 'Connection failed' || err == 'Disconnected') {
			_ubus_conn = connect();
			if (_ubus_conn)
				return args ? _ubus_conn.call(obj, method, args) : _ubus_conn.call(obj, method);
		}
	}
	return res;
}

function bus_list() {
	if (!_ubus_conn)
		_ubus_conn = connect();
	return (_ubus_conn && _ubus_conn.list()) || [];
}

const ubus_proxy = {
	call: bus_call,
	list: bus_list
};

const state = {
	node_id: '',
	br_mac: '',
	wan_eth_ifname: '',
	hostname: 'ZWRT',
	model: 'ZTE Gateway',
	fw_ver: '',
	ip: '',
	lan_static_ip: '',
	lan_proto: 'static',
	fallback_ll_ip: '',
	last_ll_check_mono: 0,
	role: 'controller',
	pair_mode: 'idle',
	pair_until: 0,
	pair_conflict_mac: '',
	pair_progress: [],
	auto_bootstrapped: false,
	pair_timer: null,
	wps_led_path: '',
	wps_led_timer: null,
	wps_led_on: false,
	wps_led_saved: null,
	locate_timer: null,
	has_local_leds: false,
	panel_led_enabled: true,
	panel_led_initialized: false,
	panel_led_muted: access(LED_MUTE_FLAG) ? true : false,
	remote_led_muted: false,
	saved_led_snapshot: {},
	onboard_inflight: false,
	net_rollback_timer: null,
	controller_id: '',
	controller_ip: '',
	last_ctrl_wired_ts: 0,
	boot_mono: mono_time(),
	last_ctrl_seen_ts: 0,
	ctrl_ever_seen: false,
	wired_bh_active: false,
	wired_bh_type: '',
	wired_bh_port: '',
	wired_bh_speed: 0,
	last_role_tier: -1,
	active_wireless_bh_proto: '80211s',
	mesh0_blocked: false,
	net_configured: false,
	rollback_timer: null,
	pending_cfg_ver: 0,
	acked_cfg_ver: 0,
	tx_status: 'synced',
	last_wireless_sig: '',
	sched_mute_all: false,
	sched_mute_guest: false,
	sched_mute_led: false,
	last_sched_reboot_key: '',
	guest_started_mono: 0,
	guest_expire_mono: 0,
	guest_last_dur_hours: 0,
	slave_m2_2g_ssid: '',
	slave_m2_5g_ssid: '',
	bsta_mac: '',
	bsta_band: 1,
	local_1905_radios: [],
	local_1905_bsss: [],
	local_1905_stas: [],
	rrm_neighbors: [],
	local_clients: {},
	local_assoc_since: {},
	local_client_vap: {},
	recent_wifi_stas: {},
	bh_ap_stas: {},
	fdb_last_port: {},
	client_owner: {},
	btm_cooldown: {},
	weak_strikes: {},
	roam_tx_gate: {},
	i1905_radio_pushed: {},
	i1905_prev_pwr_ov: {},
	i1905_prev_radio_ov: {},
	i1905_blocked_macs: {},
	tp_json_cache: {},
	port_max_spd: {},
	survey_bsss: [],
	last_survey_mono: -100,
	last_survey_seen_ts: -1,
	diag_until: 0,
	roam_stats: {
		events: 0,
		flushed_fdb: 0,
		flushed_flows: 0,
		last_mac: '',
		last_ts: 0,
		ignored_claims: 0,
		leftover_stas: 0
	},
	hal: generic_hal,
	peers: {},
	cfg: {}
};

function record_pair_progress(step, brand, mac, stage, msg) {
	const item = {
		ts: mono_time(),
		step: +step,
		brand: '' + (brand || 'Mesh'),
		mac: lc('' + (mac || '')),
		stage: '' + (stage || ''),
		msg: '' + (msg || '')
	};
	/* Deduplicate consecutive identical stage+mac updates within 3s */
	const n = length(state.pair_progress);
	if (n > 0) {
		const prev = state.pair_progress[n - 1];
		if (prev.stage == item.stage && prev.mac == item.mac && (item.ts - prev.ts) <= 3) {
			state.pair_progress[n - 1] = item;
			return;
		}
	}
	push(state.pair_progress, item);
	while (length(state.pair_progress) > 12)
		shift(state.pair_progress);
}

function utf8_truncate(str, max_bytes) {
	const s = '' + (str ?? '');
	if (length(s) <= max_bytes)
		return s;
	let cut = max_bytes;
	while (cut > 0 && (ord(s, cut) & 0xc0) == 0x80)
		cut--;
	return substr(s, 0, cut);
}

function derive_bh_ap_ssid(profile) {
	const p = profile || state.cfg || {};
	if (length(p.bh_ssid || '') > 0)
		return utf8_truncate(p.bh_ssid, 32);
	const tail = uc(substr(sanitize_hex_mac(state.node_id || state.br_mac || '5a5445000001'), 6, 6));
	return 'zmesh_bh_' + (length(tail) == 6 ? tail : '5A5445');
}

function derive_bh_ap_key(profile) {
	const p = profile || state.cfg || {};
	if (length(p.bh_key || '') >= 8)
		return '' + p.bh_key;
	const seed = lc(replace('' + (p.mesh_key || p.mesh_token || ''), /[^0-9a-fA-F]/g, ''));
	if (length(seed) >= 20)
		return substr(seed, 0, 24);
	return substr(seed + '5a575254424841504b4559303132', 0, 24);
}

function has_local_triband_5gh() {
	const radios = state.hal?.probe_radios ? state.hal.probe_radios() : [];
	for (let r in radios) {
		if (r.subband == '5gh')
			return true;
	}
	return false;
}

/* ---------------- WPS LED & Trigger-Safe Panel Indicator Control (R2-078, R2-079) ---------------- */

const LED_NETDEV_MODES = [
	'link', 'link_10', 'link_100', 'link_1000', 'link_2500', 'link_5000', 'link_10000',
	'tx', 'rx', 'half_duplex', 'full_duplex'
];

function is_led_exempt(lc_name) {
	/* Never mute optical LOS fault alarm LEDs */
	return index(lc_name, 'los') >= 0;
}

function resolve_wps_led() {
	for (let pat in [ '/sys/class/leds/*wps*', '/sys/class/leds/*mesh*' ]) {
		const m = glob(pat);
		if (length(m) > 0)
			return m[0];
	}
	return '';
}

function read_active_led_trigger(trig_path) {
	const raw = readfile(trig_path);
	if (!raw)
		return '';
	const m = match(raw, /\[([0-9A-Za-z_.-]+)\]/);
	return m ? m[1] : '';
}

function read_sysfs_trim(path) {
	const raw = readfile(path);
	return (raw != null) ? trim('' + raw) : '';
}

function capture_led_entry(lp) {
	const trig = access(`${lp}/trigger`) ? (read_active_led_trigger(`${lp}/trigger`) || 'none') : 'none';
	const snap = {
		trigger: trig,
		brightness: access(`${lp}/brightness`) ? (read_sysfs_trim(`${lp}/brightness`) || '0') : '0',
		max_brightness: access(`${lp}/max_brightness`) ? (read_sysfs_trim(`${lp}/max_brightness`) || '1') : '1'
	};
	if (access(`${lp}/multi_intensity`)) {
		const mi = read_sysfs_trim(`${lp}/multi_intensity`);
		if (length(mi) > 0)
			snap.multi_intensity = mi;
	}
	if (trig == 'netdev') {
		snap.device_name = read_sysfs_trim(`${lp}/device_name`);
		snap.interval = read_sysfs_trim(`${lp}/interval`);
		const modes = {};
		for (let m in LED_NETDEV_MODES) {
			if (access(`${lp}/${m}`) && read_sysfs_trim(`${lp}/${m}`) == '1')
				modes[m] = '1';
		}
		snap.modes = modes;
	} else if (trig == 'timer' || trig == 'oneshot') {
		snap.delay_on = read_sysfs_trim(`${lp}/delay_on`);
		snap.delay_off = read_sysfs_trim(`${lp}/delay_off`);
	} else if (trig == 'heartbeat') {
		snap.invert = read_sysfs_trim(`${lp}/invert`);
	} else if (trig == 'usbport') {
		const ports = {};
		for (let pp in (glob(`${lp}/ports/*`) || [])) {
			if (read_sysfs_trim(pp) == '1')
				ports[basename(pp)] = '1';
		}
		snap.ports = ports;
	} else if (trig == 'gpio') {
		snap.gpio = read_sysfs_trim(`${lp}/gpio`);
		snap.inverted = read_sysfs_trim(`${lp}/inverted`);
	} else if (trig == 'port_state') {
		snap.port_state = read_sysfs_trim(`${lp}/port_state`);
	}
	return snap;
}

function load_uci_led_sysfs_set() {
	const set = {};
	const uci = cursor();
	if (uci.load('system')) {
		uci.foreach('system', 'led', (s) => {
			if (length('' + (s.sysfs || '')) > 0)
				set['' + s.sysfs] = true;
		});
	}
	return set;
}

function load_led_snapshot_cache() {
	if (length(keys(state.saved_led_snapshot)) == 0 && access(LED_SNAP_CACHE)) {
		try {
			const cached = json(readfile(LED_SNAP_CACHE) || '{}');
			if (type(cached) == 'object')
				state.saved_led_snapshot = cached;
		} catch (e) {}
	}
}

function save_led_snapshot_cache() {
	const tmp = `${LED_SNAP_CACHE}.tmp`;
	if (writefile(tmp, sprintf('%J', state.saved_led_snapshot)))
		rename(tmp, LED_SNAP_CACHE);
}

function restore_led_entry(lp, snap) {
	if (type(snap) != 'object')
		return;
	if (snap.multi_intensity && access(`${lp}/multi_intensity`))
		writefile(`${lp}/multi_intensity`, `${snap.multi_intensity}\n`);

	const trig = '' + (snap.trigger || 'none');
	if (trig != 'none' && access(`${lp}/trigger`)) {
		writefile(`${lp}/trigger`, `${trig}\n`);
		if (trig == 'netdev') {
			if (length(snap.device_name || '') > 0 && access(`${lp}/device_name`))
				writefile(`${lp}/device_name`, `${snap.device_name}\n`);
			if (type(snap.modes) == 'object') {
				for (let m, v in snap.modes) {
					if (v == '1' && access(`${lp}/${m}`))
						writefile(`${lp}/${m}`, '1\n');
				}
			}
			if (length(snap.interval || '') > 0 && access(`${lp}/interval`))
				writefile(`${lp}/interval`, `${snap.interval}\n`);
		} else if (trig == 'timer' || trig == 'oneshot') {
			if (length(snap.delay_on || '') > 0 && access(`${lp}/delay_on`))
				writefile(`${lp}/delay_on`, `${snap.delay_on}\n`);
			if (length(snap.delay_off || '') > 0 && access(`${lp}/delay_off`))
				writefile(`${lp}/delay_off`, `${snap.delay_off}\n`);
		} else if (trig == 'heartbeat') {
			if (length(snap.invert || '') > 0 && access(`${lp}/invert`))
				writefile(`${lp}/invert`, `${snap.invert}\n`);
		} else if (trig == 'usbport') {
			if (type(snap.ports) == 'object') {
				for (let p, v in snap.ports) {
					if (v == '1' && access(`${lp}/ports/${p}`))
						writefile(`${lp}/ports/${p}`, '1\n');
				}
			}
		} else if (trig == 'gpio') {
			if (length(snap.gpio || '') > 0 && access(`${lp}/gpio`))
				writefile(`${lp}/gpio`, `${snap.gpio}\n`);
			if (length(snap.inverted || '') > 0 && access(`${lp}/inverted`))
				writefile(`${lp}/inverted`, `${snap.inverted}\n`);
		} else if (trig == 'port_state') {
			if (length(snap.port_state || '') > 0 && access(`${lp}/port_state`))
				writefile(`${lp}/port_state`, `${snap.port_state}\n`);
		}
		/* Never force brightness=1 after restoring a kernel trigger (usbport/phy0tpt/netdev/timer) */
		return;
	}

	if (access(`${lp}/trigger`))
		writefile(`${lp}/trigger`, 'none\n');
	if (access(`${lp}/brightness`) && snap.brightness != null)
		writefile(`${lp}/brightness`, `${snap.brightness}\n`);
}

function signal_sr1010_netled() {
	const pid_s = read_sysfs_trim(SR1010_NETLED_PID);
	if (match(pid_s, /^[0-9]+$/))
		system(`kill -USR1 ${pid_s} >/dev/null 2>&1`);
}

function restore_wps_led_state(p) {
	if (!p || !access(`${p}/brightness`))
		return;
	if (state.panel_led_muted || access(LED_MUTE_FLAG)) {
		if (access(`${p}/trigger`))
			writefile(`${p}/trigger`, 'none\n');
		writefile(`${p}/brightness`, '0\n');
		state.wps_led_saved = null;
		return;
	}
	if (type(state.wps_led_saved) == 'object') {
		restore_led_entry(p, state.wps_led_saved);
		state.wps_led_saved = null;
	} else {
		writefile(`${p}/brightness`, '0\n');
	}
}

function set_wps_led(mode) {
	if (!state.wps_led_path)
		state.wps_led_path = resolve_wps_led();
	if (state.wps_led_timer) {
		state.wps_led_timer.cancel();
		state.wps_led_timer = null;
	}
	const p = state.wps_led_path;
	if (!p || !access(`${p}/brightness`))
		return;

	if (mode == 'blink' || mode == 'solid5s') {
		if (!state.wps_led_saved && !state.panel_led_muted)
			state.wps_led_saved = capture_led_entry(p);
		if (access(`${p}/trigger`))
			writefile(`${p}/trigger`, 'none\n');
	}

	if (mode == 'blink') {
		const max_b = state.wps_led_saved?.max_brightness || '1';
		state.wps_led_on = true;
		writefile(`${p}/brightness`, `${max_b}\n`);
		let tick;
		tick = () => {
			if (mono_time() >= state.pair_until && !state.onboard_inflight) {
				state.wps_led_timer = null;
				restore_wps_led_state(p);
				return;
			}
			state.wps_led_on = !state.wps_led_on;
			writefile(`${p}/brightness`, state.wps_led_on ? `${max_b}\n` : '0\n');
			state.wps_led_timer = uloop.timer(220, tick);
		};
		state.wps_led_timer = uloop.timer(220, tick);
	} else if (mode == 'solid5s') {
		const max_b = state.wps_led_saved?.max_brightness || '1';
		writefile(`${p}/brightness`, `${max_b}\n`);
		state.wps_led_timer = uloop.timer(5000, () => {
			state.wps_led_timer = null;
			restore_wps_led_state(p);
		});
	} else {
		restore_wps_led_state(p);
	}
}

function has_panel_leds() {
	for (let lp in (glob('/sys/class/leds/*') || [])) {
		const nm = lc(basename(lp));
		if (!is_led_exempt(nm) && access(`${lp}/brightness`))
			return true;
	}
	return false;
}

function set_panel_leds(enable, persist_uci) {
	const want_on = !!enable;
	state.panel_led_enabled = want_on;
	state.panel_led_initialized = true;

	if (persist_uci) {
		const uci = cursor();
		if (uci.load('zte_mesh')) {
			uci.set('zte_mesh', 'global', 'led_enabled', want_on ? '1' : '0');
			uci.commit('zte_mesh');
		}
		state.cfg.led_enabled = want_on;
	}

	if (!state.has_local_leds) {
		if (state.net_configured)
			bus_call('zte.mesh.net', 'configure', { local_led_on: want_on });
		return;
	}

	if (state.locate_timer) {
		state.locate_timer.cancel();
		state.locate_timer = null;
	}

	if (!want_on) {
		/* Stop any active WPS blink timer so it cannot re-light LEDs while muted */
		if (state.wps_led_timer) {
			state.wps_led_timer.cancel();
			state.wps_led_timer = null;
		}
		/* Load any persisted pre-mute snapshot first so repeated led_off never overwrites originals with 0 */
		load_led_snapshot_cache();
		if (type(state.wps_led_saved) == 'object' && length(state.wps_led_path || '') > 0) {
			const wps_nm = basename(state.wps_led_path);
			if (!state.saved_led_snapshot[wps_nm])
				state.saved_led_snapshot[wps_nm] = state.wps_led_saved;
		}
		state.wps_led_saved = null;
		writefile(LED_MUTE_FLAG, '1\n');

		let snap_dirty = false;
		for (let lp in (glob('/sys/class/leds/*') || [])) {
			const raw_nm = basename(lp);
			const lc_nm = lc(raw_nm);
			if (is_led_exempt(lc_nm))
				continue;
			if (!state.saved_led_snapshot[raw_nm]) {
				state.saved_led_snapshot[raw_nm] = capture_led_entry(lp);
				snap_dirty = true;
			}
			if (access(`${lp}/trigger`))
				writefile(`${lp}/trigger`, 'none\n');
			if (access(`${lp}/brightness`))
				writefile(`${lp}/brightness`, '0\n');
		}
		state.panel_led_muted = true;
		if (snap_dirty || !access(LED_SNAP_CACHE))
			save_led_snapshot_cache();
		signal_sr1010_netled();
	} else {
		/*
		 * Zero-touch native LED invariant:
		 * Never write /sys/class/leds/* unless we previously muted/overrode them.
		 */
		const had_mute = state.panel_led_muted || access(LED_MUTE_FLAG) ||
				 access(LED_SNAP_CACHE) || length(keys(state.saved_led_snapshot)) > 0;
		if (had_mute) {
			load_led_snapshot_cache();
			if (access(LED_MUTE_FLAG))
				unlink(LED_MUTE_FLAG);

			const uci_leds = load_uci_led_sysfs_set();
			let need_init_led = false;
			for (let lp in (glob('/sys/class/leds/*') || [])) {
				const raw_nm = basename(lp);
				const lc_nm = lc(raw_nm);
				if (is_led_exempt(lc_nm))
					continue;
				if (uci_leds[raw_nm]) {
					need_init_led = true;
					continue;
				}
				const snap = state.saved_led_snapshot[raw_nm];
				if (snap)
					restore_led_entry(lp, snap);
			}
			if (need_init_led && access('/etc/init.d/led'))
				system('/etc/init.d/led start >/dev/null 2>&1');
			signal_sr1010_netled();

			state.saved_led_snapshot = {};
			state.panel_led_muted = false;
			if (access(LED_SNAP_CACHE))
				unlink(LED_SNAP_CACHE);
		}
		if (access(LED_TRIG_CACHE))
			unlink(LED_TRIG_CACHE);
	}

	if (state.net_configured)
		bus_call('zte.mesh.net', 'configure', { local_led_on: want_on });
}

function locate_panel_leds(cycles) {
	if (state.locate_timer) {
		state.locate_timer.cancel();
		state.locate_timer = null;
	}
	let step = 0;
	const total = (cycles || 5) * 2;
	const leds = [];
	for (let lp in (glob('/sys/class/leds/*') || [])) {
		const raw_nm = basename(lp);
		const lc_nm = lc(raw_nm);
		if (!is_led_exempt(lc_nm) && index(lc_nm, 'wps') < 0 && access(`${lp}/brightness`))
			push(leds, { path: lp, name: raw_nm });
	}
	if (!length(leds))
		return;

	/* Capture native state before hijacking triggers for blink; preserve pre-mute snapshot if already muted */
	load_led_snapshot_cache();
	let snap_dirty = false;
	if (!state.panel_led_muted) {
		for (let item in leds) {
			if (!state.saved_led_snapshot[item.name]) {
				state.saved_led_snapshot[item.name] = capture_led_entry(item.path);
				snap_dirty = true;
			}
		}
		writefile(LED_MUTE_FLAG, 'locate\n');
		state.panel_led_muted = true;
		snap_dirty = true;
	}
	if (snap_dirty)
		save_led_snapshot_cache();

	for (let item in leds) {
		if (access(`${item.path}/trigger`))
			writefile(`${item.path}/trigger`, 'none\n');
	}

	let blink_step;
	blink_step = () => {
		if (step >= total) {
			state.locate_timer = null;
			set_panel_leds(state.panel_led_enabled, false);
			return;
		}
		const on = ((step % 2) == 0);
		for (let item in leds) {
			const max_b = state.saved_led_snapshot[item.name]?.max_brightness || '1';
			writefile(`${item.path}/brightness`, on ? `${max_b}\n` : '0\n');
		}
		step++;
		state.locate_timer = uloop.timer(400, blink_step);
	};
	blink_step();
}

/* Temporary DHCP silence during 120s unconfigured Agent WPS window (D-007) */
function set_temp_dhcp_hold(hold) {
	if (hold) {
		mkdir('/tmp/dnsmasq.d');
		if (!access(DNSMASQ_HOLD_CONF)) {
			writefile(DNSMASQ_HOLD_CONF, 'no-dhcp-interface=br-lan\n');
			system('/etc/init.d/dnsmasq reload >/dev/null 2>&1 &');
		}
	} else if (access(DNSMASQ_HOLD_CONF)) {
		unlink(DNSMASQ_HOLD_CONF);
		if (state.role != 'agent' || !state.cfg.enabled)
			system('/etc/init.d/dnsmasq reload >/dev/null 2>&1 &');
	}
}

function npu_roam_flush(mac, ifname, all_bh) {
	const args = all_bh ? { all_backhaul: true } :
		     { mac: lc('' + (mac ?? '')), ifname: '' + (ifname || '') };
	const rc = bus_call('zte.mesh.net', 'roam_flush', args);
	if (rc?.ok) {
		state.roam_stats.events++;
		state.roam_stats.flushed_fdb += +(rc.flushed_fdb || 0);
		state.roam_stats.flushed_flows += +(rc.flushed_flows || 0);
		if (!all_bh && mac)
			state.roam_stats.last_mac = lc('' + mac);
		state.roam_stats.last_ts = mono_time();
	}
	return rc || { ok: false };
}

/*
 * How long after a station associates here a claim that does not say when it
 * associated elsewhere is taken to be about where the station was before.
 */
const ROAM_CLAIM_GRACE = 10;

/*
 * How long ago each station on ifname associated, in seconds and never less
 * than 1. A station the driver gives no time for is left out.
 */
function local_sta_ages(ifname) {
	const ages = {};
	if (!nl80211)
		return ages;
	const list = nl80211.request(nl80211.const.NL80211_CMD_GET_STATION,
				     nl80211.const.NLM_F_DUMP, { dev: ifname });
	if (type(list) != 'array')
		return ages;
	for (let s in list) {
		const m = lc('' + (s?.mac ?? ''));
		const t = s?.sta_info?.connected_time;
		if (is_valid_mac_colon(m) && t != null)
			ages[m] = (+t > 1) ? +t : 1;
	}
	return ages;
}

/*
 * Another node says a station is with it while the station is associated
 * here. It is in one place only: where it associated last. peer_age is how
 * long ago it associated there, 0 when the claim does not say; such a claim
 * loses only to an association that is new here, which is when word of the
 * previous place is still arriving.
 */
function peer_claim_outdated(mac, peer_age) {
	const since = state.local_assoc_since[mac];
	if (!state.local_clients[mac] || since == null)
		return false;
	const own_age = mono_time() - since;
	if (peer_age > 0 ? (own_age < 2 ? peer_age < own_age : peer_age <= own_age) : (own_age >= ROAM_CLAIM_GRACE))
		return false;
	state.roam_stats.ignored_claims++;
	return true;
}

/*
 * A station that associated with another node after it associated here is
 * still in the local table only because nothing has removed it yet.
 */
function local_sta_is_leftover(mac, age) {
	const own = state.client_owner[mac];
	if (!(age > 0) || !own || own.node_id == state.node_id || own.since == null)
		return false;
	return (mono_time() - age) < (own.since - 2);
}

function broadcast_roam_notify(mac, owner_id, ifname, assoc_age) {
	if (!state.cfg.enabled || !length(state.cfg.mesh_token || '') || !is_valid_mac_colon(mac))
		return;
	const now = mono_time();
	if ((now - (state.roam_tx_gate[mac] || -10)) < 2)
		return;
	state.roam_tx_gate[mac] = now;
	bus_call('zte.mesh.net', 'send', {
		dst_ip: '239.255.76.15',
		payload: sprintf('%J', {
			type: 'roam_notify',
			node_id: state.node_id,
			owner_id: owner_id,
			sta_mac: mac,
			ifname: '' + (ifname || ''),
			assoc_age: +(assoc_age || 0),
			ts: now
		})
	});
}

function prune_roam_caches() {
	const now = mono_time();
	for (let mac, ent in state.client_owner) {
		if (!state.local_clients[mac] && (now - (ent.ts || 0)) > 600)
			delete state.client_owner[mac];
	}
	for (let mac, ent in state.fdb_last_port) {
		if ((now - (ent.ts || 0)) > 600)
			delete state.fdb_last_port[mac];
	}
	for (let mac, ts in state.roam_tx_gate) {
		if ((now - ts) > 120)
			delete state.roam_tx_gate[mac];
	}
	for (let mac, ts in state.btm_cooldown) {
		if ((now - ts) > 120)
			delete state.btm_cooldown[mac];
	}
}

function derive_vap_bssid_hex(base_mac, band_idx) {
	const hex = sanitize_hex_mac(base_mac);
	if (length(hex) != 12)
		return sprintf('025a544500%02x', band_idx & 0xff);
	const b0 = (int(substr(hex, 0, 2), 16) | 0x02) & 0xff;
	const b5 = (int(substr(hex, 10, 2), 16) + band_idx) & 0xff;
	return sprintf('%02x%s%02x', b0, substr(hex, 2, 8), b5);
}

function derive_ft_kh_key(token) {
	const clean = lc(replace('' + (token || ''), /[^0-9a-fA-F]/g, ''));
	if (length(clean) >= 32)
		return substr(clean, 0, 32);
	return substr(clean + '5a5752544d45534846544b4559303132', 0, 32);
}

function select_hal() {
	if (mtwifi_hal.detect())
		return mtwifi_hal;
	/* Prefer ath12k on Wi-Fi 7 boards (e.g. G7715V5 QCN9224), then mt76, then ath11k */
	let has_mt76 = false, has_11k = false, has_12k = false;
	for (let p in glob('/sys/class/ieee80211/phy*')) {
		if (ath12k_hal.match(p)) has_12k = true;
		else if (mt76_hal.match(p)) has_mt76 = true;
		else if (ath11k_hal.match(p)) has_11k = true;
	}
	if (has_12k && !has_mt76)
		return ath12k_hal;
	if (has_mt76)
		return mt76_hal;
	if (has_12k)
		return ath12k_hal;
	if (has_11k)
		return ath11k_hal;
	return generic_hal;
}

/* ---------------- Crash-Safe Rollback & Unbind Engine (D-019..D-021, R2-030) ---------------- */

function restore_network_backup(force_default_fallback, is_explicit_unbind) {
	let restored = false;
	const uci_chk = cursor();
	const is_active_fttr_slave = !!(is_explicit_unbind &&
		(access('/sys/class/net/br-lan/brif/pon') ||
		 (uci_chk.load('network') && uci_chk.get('network', 'lan', 'fttr_slave') == '1')));

	if (is_active_fttr_slave) {
		if (state.net_rollback_timer) {
			state.net_rollback_timer.cancel();
			state.net_rollback_timer = null;
		}
		for (let f in [ 'network', 'dhcp', 'firewall', 'wireless', 'zte_mesh' ])
			unlink(`${NET_BAK_DIR}/${f}`);
		const uci = cursor();
		uci.load('zte_mesh');
		uci.set('zte_mesh', 'global', 'enabled', '0');
		uci.set('zte_mesh', 'global', 'user_disabled', '1');
		uci.set('zte_mesh', 'global', 'role', 'auto');
		uci.set('zte_mesh', 'global', 'onboard_state', 'unconfigured');
		uci.delete('zte_mesh', 'global', 'controller_id');
		const nsec_u = `node_${sanitize_uci_sec(state.node_id)}`;
		if (uci.get('zte_mesh', nsec_u))
			uci.delete('zte_mesh', nsec_u);
		uci.commit('zte_mesh');
		teardown_managed_wireless();
		system('/sbin/wifi reload >/dev/null 2>&1 &');
	} else {
		for (let f in [ 'network', 'dhcp', 'firewall', 'wireless', 'zte_mesh' ]) {
			const bp = `${NET_BAK_DIR}/${f}`;
			if (access(bp)) {
				const content = readfile(bp);
				if (content) {
					writefile(`/etc/config/${f}`, content);
					restored = true;
				}
				if (is_explicit_unbind)
					unlink(bp);
			}
		}

		if (is_explicit_unbind && restored) {
			const uci = cursor();
			uci.load('zte_mesh');
			uci.set('zte_mesh', 'global', 'enabled', '0');
			uci.set('zte_mesh', 'global', 'user_disabled', '1');
			uci.set('zte_mesh', 'global', 'role', 'auto');
			uci.set('zte_mesh', 'global', 'onboard_state', 'unconfigured');
			uci.delete('zte_mesh', 'global', 'controller_id');
			const nsec_u = `node_${sanitize_uci_sec(state.node_id)}`;
			if (uci.get('zte_mesh', nsec_u))
				uci.delete('zte_mesh', nsec_u);
			uci.commit('zte_mesh');
			teardown_managed_wireless();
		} else if (!restored && force_default_fallback) {
			const uci = cursor();
			uci.load('network');
			const keep_fttr_lan = (uci.get('network', 'lan', 'fttr_slave') == '1' ||
					       access('/sys/class/net/br-lan/brif/pon'));
			if (!keep_fttr_lan) {
				uci.set('network', 'lan', 'proto', 'static');
				uci.set('network', 'lan', 'ipaddr', '192.168.1.1');
				uci.set('network', 'lan', 'netmask', '255.255.255.0');
				uci.delete('network', 'lan', 'hostname');
				if (uci.get('network', 'wan'))
					uci.delete('network', 'wan', 'auto');
				if (uci.get('network', 'wan6'))
					uci.delete('network', 'wan6', 'auto');
				uci.commit('network');

				uci.load('dhcp');
				if (uci.get('dhcp', 'lan')) {
					uci.delete('dhcp', 'lan', 'ignore');
					uci.set('dhcp', 'lan', 'dhcpv4', 'server');
					uci.set('dhcp', 'lan', 'ra', 'server');
					uci.set('dhcp', 'lan', 'dhcpv6', 'server');
					uci.commit('dhcp');
				}
			}

			uci.load('zte_mesh');
			uci.set('zte_mesh', 'global', 'enabled', '0');
			if (is_explicit_unbind)
				uci.set('zte_mesh', 'global', 'user_disabled', '1');
			uci.set('zte_mesh', 'global', 'role', 'auto');
			uci.set('zte_mesh', 'global', 'onboard_state', 'unconfigured');
			uci.delete('zte_mesh', 'global', 'controller_id');
			const nsec_u = `node_${sanitize_uci_sec(state.node_id)}`;
			if (uci.get('zte_mesh', nsec_u))
				uci.delete('zte_mesh', nsec_u);
			uci.commit('zte_mesh');
			teardown_managed_wireless();
			restored = !keep_fttr_lan;
		}
	}

	unlink(NET_PENDING_SENTINEL);
	unlink(WIRELESS_PENDING_SENTINEL);
	set_temp_dhcp_hold(false);
	state.onboard_inflight = false;
	state.auto_bootstrapped = false;

	if (restored) {
		system('/etc/init.d/dnsmasq reload >/dev/null 2>&1');
		system('/etc/init.d/odhcpd reload >/dev/null 2>&1');
		system('(/etc/init.d/network reload; ifup lan; ifup wan; sleep 3; /etc/init.d/dropbear reload) >/dev/null 2>&1 &');
		system('/etc/init.d/firewall reload >/dev/null 2>&1 &');
		system('/sbin/wifi reload >/dev/null 2>&1 &');
	}
	return restored;
}

function recover_pending_rollback() {
	if (access(NET_PENDING_SENTINEL)) {
		restore_network_backup(true);
		state.tx_status = 'rolled_back';
		return;
	}
	if (access(WIRELESS_PENDING_SENTINEL) && access(WIRELESS_BAK_PATH)) {
		rename(WIRELESS_BAK_PATH, '/etc/config/wireless');
		unlink(WIRELESS_PENDING_SENTINEL);
		state.tx_status = 'rolled_back';
		system('/sbin/wifi reload >/dev/null 2>&1 &');
	}
}

function detect_wan_eth_candidate() {
	const uci = cursor();
	if (!uci.load('network'))
		return '';
	const wdev = trim('' + (uci.get('network', 'wan', 'device') || uci.get('network', 'wan', 'ifname') || ''));
	if (!length(wdev) || index(wdev, 'pon') == 0 || index(wdev, 'pppoe') == 0 || index(wdev, '@') == 0)
		return '';
	if (access(`/sys/class/net/br-lan/brif/${wdev}`))
		return '';
	return access(`/sys/class/net/${wdev}`) ? wdev : '';
}

function pin_br_lan_mac_if_unset(mac_raw, apply_live) {
	const mac_lc = lc(trim('' + (mac_raw || '')));
	if (!is_valid_mac_colon(mac_lc) || mac_lc == '02:00:5a:54:45:01')
		return false;
	const uci = cursor();
	let updated = false;
	if (uci.load('network')) {
		let br_sec = null;
		let cur_mac = '';
		uci.foreach('network', 'device', (d) => {
			if (d.name == 'br-lan' && !br_sec) {
				br_sec = d['.name'];
				cur_mac = lc(trim('' + (d.macaddr || '')));
			}
		});
		if (br_sec && !is_valid_mac_colon(cur_mac)) {
			uci.set('network', br_sec, 'macaddr', mac_lc);
			uci.commit('network');
			updated = true;
		}
	}
	if (apply_live) {
		const live_mac = lc(trim(readfile('/sys/class/net/br-lan/address') || ''));
		if (length(live_mac) == 17 && live_mac != mac_lc)
			system(`ip link set dev br-lan address ${mac_lc} >/dev/null 2>&1`);
	}
	return updated;
}

function detect_identity() {
	let cfg_br_mac = '';
	const uci = cursor();
	if (uci.load('network')) {
		uci.foreach('network', 'device', (d) => {
			if (d.name == 'br-lan' && is_valid_mac_colon(lc('' + (d.macaddr || ''))))
				cfg_br_mac = lc('' + d.macaddr);
		});
		state.lan_proto = uci.get('network', 'lan', 'proto') || 'static';
		const raw_ip = uci.get('network', 'lan', 'ipaddr');
		const ip_s = (type(raw_ip) == 'array') ? (raw_ip[0] || '') : ('' + (raw_ip || ''));
		state.lan_static_ip = split(ip_s, '/')[0] || '';
	}
	if (!length(cfg_br_mac)) {
		const zu = cursor();
		if (zu.load('zte_mesh')) {
			const saved_tp_al = lc(trim('' + (zu.get('zte_mesh', 'global', 'tp_al_mac') || '')));
			if (is_valid_mac_colon(saved_tp_al) && saved_tp_al != '02:00:5a:54:45:01') {
				cfg_br_mac = saved_tp_al;
				pin_br_lan_mac_if_unset(saved_tp_al, true);
			}
		}
	}
	state.br_mac = length(cfg_br_mac) ? cfg_br_mac :
		       lc(trim(readfile('/sys/class/net/br-lan/address') ||
			       readfile('/sys/class/net/eth0/address') || '02:00:5a:54:45:01'));
	state.node_id = sanitize_hex_mac(state.br_mac);
	state.model = trim(readfile('/tmp/sysinfo/model') || 'ZTE Mesh Node');
	state.has_local_leds = has_panel_leds();
	if (!length(state.fw_ver)) {
		const rel = readfile('/etc/openwrt_release') || '';
		const m_desc = match(rel, /DISTRIB_DESCRIPTION='([^']+)'/);
		const m_rev = match(rel, /DISTRIB_REVISION='([^']+)'/);
		state.fw_ver = m_desc ? m_desc[1] : (m_rev ? m_rev[1] : 'ZWRT');
	}
	state.hal = select_hal();
	state.wan_eth_ifname = detect_wan_eth_candidate();

	uci.load('system');
	uci.foreach('system', 'system', (s) => {
		if (s.hostname) state.hostname = s.hostname;
	});

	const lan_st = bus_call('network.interface.lan', 'status');
	state.ip = lan_st?.['ipv4-address']?.[0]?.address || '0.0.0.0';
}

function broadcast_cluster_led_state(enable, persist_peers, skip_local) {
	if (!skip_local)
		set_panel_leds(enable, false);
	if (state.role != 'controller' && state.role != 'master')
		return;
	const cmd = enable ? 'led_on' : 'led_off';
	const do_persist = !!persist_peers;
	for (let pid, peer in state.peers) {
		peer.light_state = enable ? 1 : 0;
		peer.led_state = enable ? 'on' : 'off';
		bus_call('zte.mesh.net', 'send', {
			dst_ip: (peer.ip && peer.ip != '0.0.0.0') ? peer.ip : '239.255.76.15',
			also_l2: true,
			payload: sprintf('%J', { type: 'node_cmd', target: pid, cmd: cmd, persist: do_persist })
		});
	}
	const p1905 = bus_call('zte.mesh.net', 'peers_1905');
	if (type(p1905?.peers) == 'array') {
		for (let p in p1905.peers) {
			const nid = lc('' + (p.node_id || ''));
			const enr = state.cfg.enrolled?.[nid];
			if (!p.is_enrolled && !p.wsc_provisioned && !enr)
				continue;
			if (p.is_tplink_ez || p.vendor == 'TP-Link' || enr?.vendor == 'TP-Link') {
				if (p.tp_pw_ready)
					bus_call('zte.mesh.net', 'i1905_action', { cmd: enable ? 'tp_light_on' : 'tp_light_off', dst_mac: p.al_mac });
			} else if (p.is_zte_oem || p.vendor == 'ZTE' || enr?.vendor == 'ZTE') {
				bus_call('zte.mesh.net', 'i1905_action', { cmd: enable ? 'zte_light_on' : 'zte_light_off', dst_mac: p.al_mac });
			}
		}
	}
}

/* ---------------- Time Window, Night LED & Guest Countdown Scheduler (D-050..D-052, R2-085, v2.3) ---------------- */

function evaluate_schedules() {
	const now_mono = mono_time();
	let mute_all = false;
	let mute_guest = false;
	let mute_led = false;
	let guest_expired_now = false;

	/* 1. Monotonic Guest Wi-Fi auto-off countdown (100% immune to RTC-less NTP steps) */
	if (state.cfg.guest_enabled && state.cfg.guest_duration_hours > 0) {
		if (state.guest_started_mono <= 0) {
			state.guest_started_mono = now_mono;
			state.guest_last_dur_hours = state.cfg.guest_duration_hours;
			state.guest_expire_mono = now_mono + state.cfg.guest_duration_hours * 3600;
		} else if (state.cfg.guest_duration_hours != state.guest_last_dur_hours) {
			state.guest_last_dur_hours = state.cfg.guest_duration_hours;
			state.guest_expire_mono = state.guest_started_mono + state.cfg.guest_duration_hours * 3600;
		}
		if (now_mono >= state.guest_expire_mono) {
			const uci = cursor();
			uci.load('zte_mesh');
			uci.set('zte_mesh', 'global', 'guest_enabled', '0');
			uci.commit('zte_mesh');
			state.cfg.guest_enabled = false;
			state.guest_started_mono = 0;
			state.guest_expire_mono = 0;
			state.guest_last_dur_hours = 0;
			guest_expired_now = true;
		}
	} else {
		state.guest_started_mono = 0;
		state.guest_expire_mono = 0;
		state.guest_last_dur_hours = 0;
	}

	/* 2. Wall-clock daily quiet & maintenance timers (gated on valid NTP year >= 2026) */
	const lt = localtime();
	if (lt && lt.year >= 2026 && length(state.cfg.timers || []) > 0) {
		const cur_min = lt.hour * 60 + lt.min;
		const today = '' + lt.wday;
		const yday = '' + ((lt.wday + 6) % 7);

		for (let tr in state.cfg.timers) {
			if (!tr.enabled)
				continue;
			const sp = split(tr.start || '', ':');
			if (length(sp) != 2)
				continue;
			const s_min = (+sp[0]) * 60 + (+sp[1]);
			const days = split(tr.days || '0,1,2,3,4,5,6', ',');

			if (tr.scope == 'reboot') {
				if ((today in days) && cur_min == s_min && now_mono >= 600) {
					const rkey = sprintf('%04d-%02d-%02d-%02d:%02d', lt.year, lt.mon, lt.mday, lt.hour, lt.min);
					if (state.last_sched_reboot_key != rkey) {
						state.last_sched_reboot_key = rkey;
						system('/sbin/reboot >/dev/null 2>&1 &');
					}
				}
				continue;
			}

			const ep = split(tr.end || '', ':');
			if (length(ep) != 2)
				continue;
			const e_min = (+ep[0]) * 60 + (+ep[1]);
			let hit = false;

			if (s_min < e_min) {
				hit = (today in days) && (cur_min >= s_min && cur_min < e_min);
			} else if (s_min > e_min) {
				hit = ((today in days) && cur_min >= s_min) ||
				      ((yday in days) && cur_min < e_min);
			}
			if (hit) {
				if (tr.scope == 'guest')
					mute_guest = true;
				else if (tr.scope == 'led')
					mute_led = true;
				else
					mute_all = true;
			}
		}
	}

	if (!state.cfg.enabled)
		mute_led = false;

	if (mute_led != state.sched_mute_led) {
		state.sched_mute_led = mute_led;
		if (mute_led)
			broadcast_cluster_led_state(false, false, false);
		else if (state.cfg.led_enabled !== false && !state.remote_led_muted)
			broadcast_cluster_led_state(true, false, false);
	}

	const changed = guest_expired_now ||
			(mute_all != state.sched_mute_all || mute_guest != state.sched_mute_guest);
	state.sched_mute_all = mute_all;
	state.sched_mute_guest = mute_guest;
	return changed;
}

/*
 * Build active BSS slots for IEEE 1905.1 WSC M2 (2-step) & M8 (8-step 0x100E)
 * Fronthaul slots ALWAYS come first (slot 0 = primary Wi-Fi); hidden 4-addr backhaul
 * slot (`is_backhaul: true`, Multi-AP `0x40`) is appended strictly at the tail (S2-PRE-03).
 */
function build_i1905_bss_slots() {
	if (!state.cfg.enabled || state.sched_mute_all)
		return [];
	const slots = [];
	const sfx = state.cfg.essid_suffix || '-5G';

	if (state.cfg.smart_connect) {
		push(slots, {
			enabled: true,
			band_mask: 0x03,
			is_backhaul: false,
			ssid: utf8_truncate(state.cfg.ssid, 32),
			key: (state.cfg.encryption == 'none') ? '' : (state.cfg.key || ''),
			encryption: state.cfg.encryption || 'sae-mixed',
			hidden: !!state.cfg.hidden
		});
	} else {
		const ssid5 = length(state.cfg.ssid_5g || '') ?
			      utf8_truncate(state.cfg.ssid_5g, 32) :
			      (utf8_truncate(state.cfg.ssid, 32 - length(sfx)) + sfx);
		const enc5 = state.cfg.encryption_5g || state.cfg.encryption || 'sae-mixed';
		const key5 = (enc5 == 'none') ? '' : ((state.cfg.key_5g != null) ? state.cfg.key_5g : (state.cfg.key || ''));
		push(slots, {
			enabled: true,
			band_mask: 0x01,
			is_backhaul: false,
			ssid: utf8_truncate(state.cfg.ssid, 32),
			key: (state.cfg.encryption == 'none') ? '' : (state.cfg.key || ''),
			encryption: state.cfg.encryption || 'sae-mixed',
			hidden: !!state.cfg.hidden
		});
		push(slots, {
			enabled: true,
			band_mask: 0x02,
			is_backhaul: false,
			ssid: ssid5,
			key: key5,
			encryption: enc5,
			hidden: !!state.cfg.hidden
		});
	}

	if (state.cfg.guest_enabled && !state.sched_mute_guest) {
		const gkey = state.cfg.guest_key || '';
		push(slots, {
			enabled: true,
			band_mask: 0x03,
			is_backhaul: false,
			ssid: utf8_truncate(state.cfg.guest_ssid, 32),
			key: gkey,
			encryption: length(gkey) >= 8 ? 'psk2' : 'none',
			hidden: false
		});
	}

	if (state.cfg.iot_enabled && length(state.cfg.iot_ssid || '') > 0 && length(slots) < 5) {
		const ikey = state.cfg.iot_key || '';
		push(slots, {
			enabled: true,
			band_mask: 0x01,
			is_backhaul: false,
			ssid: utf8_truncate(state.cfg.iot_ssid, 32),
			key: ikey,
			encryption: length(ikey) >= 8 ? 'psk2' : 'none',
			hidden: false
		});
	}

	for (let eb in (state.cfg.extra_bss || [])) {
		if (!eb.enabled || !length(eb.ssid || ''))
			continue;
		const bmask = (eb.band == '2g') ? 0x01 : (eb.band == '5g' ? 0x02 : 0x03);
		const eb_enc = eb.encryption || 'psk2';
		push(slots, {
			enabled: true,
			band_mask: bmask,
			is_backhaul: false,
			ssid: utf8_truncate(eb.ssid, 32),
			key: (eb_enc == 'none') ? '' : (eb.key || ''),
			encryption: eb_enc,
			hidden: !!eb.hidden
		});
		if (length(slots) >= 6)
			break;
	}

	const want_bh_slot = ((state.role == 'controller' && state.cfg.oem_direct_pair) ||
			      (state.role == 'agent' && length(state.cfg.bh_ssid || '') > 0 && length(state.cfg.bh_key || '') >= 8));
	if (want_bh_slot && state.cfg.backhaul_mode != 'wired' && length(slots) < 7) {
		push(slots, {
			enabled: true,
			band_mask: (state.cfg.backhaul_band == '2g') ? 0x01 : 0x02,
			is_backhaul: true,
			ssid: derive_bh_ap_ssid(state.cfg),
			key: derive_bh_ap_key(state.cfg),
			encryption: state.cfg.bh_enc || 'psk2',
			hidden: true
		});
	}
	return slots;
}

/* Compact onboard bundle without unrelated per-node override/enrolled bloat (R2-028) */
function build_onboard_bundle_json() {
	const slim_prof = {};
	for (let k, v in state.cfg) {
		if (k != 'overrides' && k != 'enrolled')
			slim_prof[k] = v;
	}
	return sprintf('%J', {
		token: state.cfg.mesh_token,
		controller_id: state.node_id,
		controller_ip: state.ip,
		ver: state.pending_cfg_ver || 1,
		profile: slim_prof
	});
}

function build_enrolled_mac_list() {
	const list = [];
	const seen = {};
	for (let id, e in (state.cfg.enrolled || {})) {
		const m = is_valid_mac_colon(e?.mac || '') ? lc(e.mac) : format_colon_mac(id);
		if (length(m) == 17 && !seen[m]) {
			seen[m] = true;
			push(list, m);
		}
	}
	return list;
}

function build_tp_enrolled_mac_list() {
	const list = [];
	const seen = {};
	for (let id, e in (state.cfg.enrolled || {})) {
		if (e?.proto != 'tplink-easymesh' && e?.vendor != 'TP-Link')
			continue;
		const m = is_valid_mac_colon(e?.mac || '') ? lc(e.mac) : format_colon_mac(id);
		if (length(m) == 17 && !seen[m]) {
			seen[m] = true;
			push(list, m);
		}
	}
	return list;
}

function build_tp_token_candidates() {
	const list = [];
	const seen = {};
	const add = (s) => {
		const v = '' + (s || '');
		if (!length(v) || seen[v] || length(list) >= 6)
			return;
		seen[v] = true;
		push(list, v);
	};
	add(state.cfg.tp_token_ssid);
	for (let id, e in (state.cfg.enrolled || {})) {
		if (e?.proto == 'tplink-easymesh' || e?.vendor == 'TP-Link')
			add(e?.token_ssid);
	}
	add(state.cfg.ssid);
	for (let hs in (state.cfg.tp_token_hist || []))
		add(hs);
	add('ZWRT');
	return list;
}

function ipv4_subnet24(ip) {
	const m = match('' + (ip || ''), /^([0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3})\.[0-9]{1,3}$/);
	return m ? m[1] : '';
}

/*
 * Check whether device genuinely serves as the upstream internet router (D-113, R2-074):
 * Filters out LAN/WAN same-subnet DHCP collisions (e.g. a freshly flashed 192.168.1.1
 * child router whose WAN port was blind-plugged into a 192.168.1.1 main router).
 */
function has_upstream_wan() {
	const lan_net = (state.lan_proto == 'static') ? ipv4_subnet24(state.lan_static_ip || state.ip) : '';

	for (let iface in [ 'network.interface.wan', 'network.interface.wan6' ]) {
		const st = bus_call(iface, 'status');
		if (!st?.up)
			continue;
		const proto = '' + (st.proto || '');
		const v4_list = (type(st['ipv4-address']) == 'array') ? st['ipv4-address'] : [];
		const v6_list = (type(st['ipv6-address']) == 'array') ? st['ipv6-address'] : [];
		const routes = (type(st.route) == 'array') ? st.route : [];

		/* PPPoE dial-up on WAN is an unambiguous primary ISP gateway */
		if (proto == 'pppoe' && (length(v4_list) > 0 || length(v6_list) > 0))
			return true;

		if (length(v4_list) > 0) {
			const wip = v4_list[0]?.address || '';
			if (length(lan_net) > 0 && ipv4_subnet24(wip) == lan_net)
				continue; /* WAN/LAN same-subnet blind-plug collision! */
			return true;
		}
		for (let a6 in v6_list) {
			const addr6 = lc('' + (a6?.address || ''));
			if (length(addr6) > 0 && index(addr6, 'fe80') != 0)
				return true;
		}
		for (let rt in routes) {
			if (rt?.target == '0.0.0.0' || rt?.target == '::') {
				if (length(lan_net) > 0 && ipv4_subnet24(rt?.nexthop || '') == lan_net)
					continue;
				return true;
			}
		}
	}
	return false;
}

const ZWRT_TIER_FACTORY_UNCFG   = 0;
const ZWRT_TIER_UNBOUND_AGENT   = 1;
const ZWRT_TIER_AUTO_STANDALONE = 2;
const ZWRT_TIER_AUTO_WAN_CTRL   = 3;
const ZWRT_TIER_EXPLICIT_CTRL   = 4;
const ZWRT_TIER_BOUND_AGENT     = 5;

function has_active_bound_peers() {
	const now = mono_time();
	for (let id, peer in state.peers) {
		if ((now - (peer.last_seen || 0)) <= 45)
			return true;
	}
	return false;
}

function is_bound_controller_alive(timeout_sec) {
	const now = mono_time();
	const lim = timeout_sec || 15;
	if (state.last_ctrl_seen_ts > 0 && (now - state.last_ctrl_seen_ts) < lim)
		return true;
	if (!state.ctrl_ever_seen && (now - (state.boot_mono || 0)) < 12)
		return true;
	return false;
}

function compute_role_tier() {
	const rc = state.cfg.role_cfg;
	const is_ctrl = (state.role == 'controller' || state.role == 'master');
	if (state.onboard_inflight)
		return ZWRT_TIER_BOUND_AGENT;
	if (state.role == 'agent') {
		const bound_ok = (state.cfg.onboard_state == 'bound' &&
				  state.lan_proto == 'dhcp' &&
				  length(state.cfg.controller_id || '') == 12);
		return bound_ok ? ZWRT_TIER_BOUND_AGENT : ZWRT_TIER_UNBOUND_AGENT;
	}
	if (is_ctrl && state.cfg.enabled) {
		if (rc == 'master' || rc == 'controller' || rc == 'main')
			return ZWRT_TIER_EXPLICIT_CTRL;
		if (!state.auto_bootstrapped && (has_upstream_wan() || has_active_bound_peers()))
			return ZWRT_TIER_AUTO_WAN_CTRL;
		return ZWRT_TIER_AUTO_STANDALONE;
	}
	if (rc == 'agent' || rc == 'slave')
		return ZWRT_TIER_UNBOUND_AGENT;
	return ZWRT_TIER_FACTORY_UNCFG;
}

function sync_transport_config(extra) {
	const is_ctrl = (state.role == 'controller' || state.role == 'master');
	const role_tier = compute_role_tier();
	const is_wired_ac = (length(state.hal?.probe_radios ? state.hal.probe_radios() : []) == 0);
	const is_est = is_ctrl && state.cfg.enabled && !state.auto_bootstrapped &&
		       (role_tier >= ZWRT_TIER_AUTO_WAN_CTRL);
	const manual_onb = (state.pair_mode == 'agent_onboard');
	const is_uncfg = !state.cfg.user_disabled &&
			 (role_tier == ZWRT_TIER_FACTORY_UNCFG || role_tier == ZWRT_TIER_UNBOUND_AGENT);
	const allow_blind = manual_onb || (!state.cfg.user_disabled &&
			    (is_uncfg || role_tier <= ZWRT_TIER_AUTO_STANDALONE || state.auto_bootstrapped));
	const listen_wan = allow_blind ? (state.wan_eth_ifname || '') : '';
	const args = {
		token: state.cfg.mesh_token || '',
		ifname: 'br-lan',
		wan_eth_ifname: listen_wan,
		al_mac: state.br_mac,
		hostname: state.hostname,
		model: state.model,
		market_sign: state.cfg.market_sign || '8000',
		proto_mode: proto_reg.transport_proto_for_arch(state.cfg.arch_mode),
		enabled: !!state.cfg.enabled,
		is_controller: is_ctrl,
		is_established_ctrl: is_est,
		is_unconfigured_agent: is_uncfg || manual_onb,
		role_tier: role_tier,
		is_wired_ac: is_wired_ac,
		mesh_v2: !!state.cfg.mesh_v2,
		mlo_enable: !!state.cfg.mlo_enable,
		wps_gate_1905: !!state.cfg.wps_gate_1905,
		ieee80211k: !!state.cfg.ieee80211k,
		ieee80211v: !!state.cfg.ieee80211v,
		smart_connect: !!state.cfg.smart_connect,
		tp_token_ssid: state.cfg.tp_token_ssid || '',
		tp_token_ssids: is_ctrl ? build_tp_token_candidates() : [],
		band_steer: !!state.cfg.band_steer,
		roam_force: !!state.cfg.roam_force,
		wifi5_compat: !!state.cfg.wifi5_compat,
		local_led_on: !!state.panel_led_enabled,
		acl_policy: (state.cfg.acl_mode == 'allow') ? 1 : ((state.cfg.acl_mode == 'deny') ? 2 : 0),
		enrolled_macs: is_ctrl ? build_enrolled_mac_list() : [],
		tp_enrolled_macs: is_ctrl ? build_tp_enrolled_mac_list() : [],
		beacon_int: +(state.cfg.beacon_interval || 100),
		roam_rssi_2g: +(state.cfg.roam_rssi_2g || -78),
		roam_rssi_5g: +(state.cfg.roam_rssi_5g || -74),
		primary_vid: +(state.cfg.primary_vid || 0),
		guest_vid: +(state.cfg.guest_vid || 0),
		bsta_mac: state.bsta_mac || '',
		bsta_band: +(state.bsta_band || 1),
		uplink_speed_mbps: +(state.wired_bh_speed || 1000),
		local_radios: state.local_1905_radios || [],
		local_bsss: state.local_1905_bsss || [],
		local_stas: state.local_1905_stas || [],
		bss_slots: (is_ctrl || state.role == 'agent') ? build_i1905_bss_slots() : []
	};
	if (is_ctrl && state.cfg.enabled) {
		args.onboard_bundle = build_onboard_bundle_json();
	}
	if (type(extra) == 'object') {
		for (let k, v in extra)
			args[k] = v;
	}
	const rc = bus_call('zte.mesh.net', 'configure', args);
	state.net_configured = (rc?.ok === true);
	state.last_role_tier = role_tier;
	return rc || { ok: false };
}

function persist_enrolled_peer(mac_raw, vendor, proto, model) {
	const mac_lc = is_valid_mac_colon(mac_raw) ? lc(mac_raw) : format_colon_mac(mac_raw);
	const nid = sanitize_hex_mac(mac_lc);
	if (length(nid) != 12 || nid == state.node_id)
		return false;

	const sec = `enr_${nid}`;
	const cur_hash = l2_gen.calc_wifi_cfg_hash(state.cfg);
	const v_str = '' + (vendor || 'EasyMesh');
	const p_str = '' + (proto || (v_str == 'TP-Link' ? 'tplink-easymesh' : (v_str == 'ZTE' ? 'zte-1905' : 'ext-ap')));
	const m_str = '' + (model || '');

	const uci = cursor();
	if (uci.load('zte_mesh')) {
		uci.set('zte_mesh', sec, 'enrolled');
		uci.set('zte_mesh', sec, 'node_id', nid);
		uci.set('zte_mesh', sec, 'mac', mac_lc);
		uci.set('zte_mesh', sec, 'vendor', v_str);
		uci.set('zte_mesh', sec, 'proto', p_str);
		if (length(m_str) && m_str != 'IEEE 1905.1 Device')
			uci.set('zte_mesh', sec, 'model', m_str);
		uci.set('zte_mesh', sec, 'cfg_hash', cur_hash);
		if (!uci.get('zte_mesh', sec, 'paired_at'))
			uci.set('zte_mesh', sec, 'paired_at', '' + time());
		if (p_str == 'tplink-easymesh' || v_str == 'TP-Link') {
			const eff_tok = uci.get('zte_mesh', 'global', 'tp_token_ssid') || state.cfg.ssid || '';
			if (!length(uci.get('zte_mesh', 'global', 'tp_token_ssid') || '') && length(eff_tok) > 0) {
				uci.set('zte_mesh', 'global', 'tp_token_ssid', eff_tok);
				state.cfg.tp_token_ssid = eff_tok;
			}
			if (!length(uci.get('zte_mesh', sec, 'token_ssid') || '') && length(eff_tok) > 0)
				uci.set('zte_mesh', sec, 'token_ssid', eff_tok);
			if (!is_valid_mac_colon(lc(trim('' + (uci.get('zte_mesh', 'global', 'tp_al_mac') || '')))) &&
			    is_valid_mac_colon(state.br_mac) && state.br_mac != '02:00:5a:54:45:01') {
				uci.set('zte_mesh', 'global', 'tp_al_mac', state.br_mac);
				state.cfg.tp_al_mac = state.br_mac;
			}
			pin_br_lan_mac_if_unset(state.cfg.tp_al_mac || state.br_mac, false);
		}
		uci.commit('zte_mesh');
	}

	if (!state.cfg.enrolled)
		state.cfg.enrolled = {};
	const prev_model = state.cfg.enrolled[nid]?.model || '';
	const prev_tok = state.cfg.enrolled[nid]?.token_ssid || '';
	state.cfg.enrolled[nid] = {
		node_id: nid,
		mac: mac_lc,
		vendor: v_str,
		proto: p_str,
		model: (length(m_str) && m_str != 'IEEE 1905.1 Device') ? m_str : prev_model,
		cfg_hash: cur_hash,
		token_ssid: length(prev_tok) ? prev_tok : ((p_str == 'tplink-easymesh' || v_str == 'TP-Link') ? (state.cfg.tp_token_ssid || state.cfg.ssid || '') : '')
	};

	sync_transport_config({
		enrolled_macs: build_enrolled_mac_list(),
		tp_enrolled_macs: build_tp_enrolled_mac_list(),
		tp_token_ssids: build_tp_token_candidates()
	});
	return true;
}

function load_config() {
	const uci = cursor();
	uci.load('zte_mesh');
	const g = uci.get_all('zte_mesh', 'global') || {};
	const legacy_steer = +(g.rssi_steer_threshold || -74);

	const acl_macs = [];
	const raw_acl = g.acl_mac;
	if (type(raw_acl) == 'array') {
		for (let m in raw_acl)
			if (is_valid_mac_colon(m)) push(acl_macs, lc(m));
	} else if (type(raw_acl) == 'string' && is_valid_mac_colon(raw_acl)) {
		push(acl_macs, lc(raw_acl));
	}

	const extra_bss = [];
	uci.foreach('zte_mesh', 'bss', (s) => {
		push(extra_bss, {
			id: s['.name'],
			enabled: s.enabled != '0',
			band: (s.band in [ '2g', '5g', 'both' ]) ? s.band : 'both',
			ssid: s.ssid || '',
			key: s.key || '',
			encryption: (s.encryption in [ 'sae-mixed', 'sae', 'psk2', 'none' ]) ? s.encryption : 'psk2',
			hidden: s.hidden == '1',
			isolate: s.isolate == '1'
		});
	});

	const timers = [];
	uci.foreach('zte_mesh', 'timer', (s) => {
		const sc = (s.scope in [ 'all', 'guest', 'led', 'reboot' ]) ? s.scope : 'all';
		push(timers, {
			id: s['.name'],
			enabled: s.enabled != '0',
			scope: sc,
			start: s.start || '23:30',
			end: s.end || '06:30',
			days: s.days || '0,1,2,3,4,5,6'
		});
	});

	const client_aliases = {};
	const client_pins = {};
	uci.foreach('zte_mesh', 'client_alias', (s) => {
		const m = lc(trim('' + (s.mac || '')));
		if (!is_valid_mac_colon(m))
			return;
		const al = trim('' + (s.alias || ''));
		if (length(al) > 0)
			client_aliases[m] = utf8_truncate(al, 48);
		const pn = lc(replace('' + (s.pinned_node || ''), /[^0-9a-zA-Z_-]/g, ''));
		const pb = lc(trim('' + (s.pinned_band || '')));
		const pb_ok = (pb in [ '2g', '5g' ]) ? pb : '';
		if (length(pn) > 0 || length(pb_ok) > 0)
			client_pins[m] = { node_id: pn, band: pb_ok };
	});

	const enrolled = {};
	uci.foreach('zte_mesh', 'enrolled', (s) => {
		const nid = sanitize_hex_mac(s.node_id || s.mac || s['.name']);
		if (length(nid) != 12)
			return;
		enrolled[nid] = {
			node_id: nid,
			mac: is_valid_mac_colon(s.mac || '') ? lc(s.mac) : format_colon_mac(nid),
			vendor: s.vendor || 'EasyMesh',
			proto: s.proto || 'easymesh',
			model: s.model || '',
			cfg_hash: s.cfg_hash || '',
			paired_at: +(s.paired_at || 0),
			token_ssid: s.token_ssid || ''
		};
	});

	function uci_bool(v, def_val) {
		if (v == null || v === '')
			return def_val;
		if (type(v) == 'bool')
			return v;
		const s = lc(trim('' + v));
		if (s == '1' || s == 'true' || s == 'yes' || s == 'on')
			return true;
		if (s == '0' || s == 'false' || s == 'no' || s == 'off')
			return false;
		return def_val;
	}

	state.cfg = {
		enabled: uci_bool(g.enabled, false),
		user_disabled: uci_bool(g.user_disabled, false),
		arch_mode: g.arch_mode || 'zwrt_hybrid',
		role_cfg: g.role || 'auto',
		onboard_state: g.onboard_state || (uci_bool(g.enabled, false) ? 'standalone' : 'unconfigured'),
		controller_id: sanitize_hex_mac(g.controller_id || ''),
		blind_plug_wan: uci_bool(g.blind_plug_wan, true),
		oem_direct_pair: uci_bool(g.oem_direct_pair, true),
		wps_gate_1905: uci_bool(g.wps_gate_1905, true),
		ssid: g.ssid || 'ZWRT',
		key: g.key || '',
		encryption: g.encryption || 'sae-mixed',
		ssid_5g: g.ssid_5g || '',
		key_5g: (g.key_5g != null) ? g.key_5g : null,
		encryption_5g: g.encryption_5g || g.encryption || 'sae-mixed',
		ssid_5gh: g.ssid_5gh || '',
		key_5gh: (g.key_5gh != null) ? g.key_5gh : null,
		encryption_5gh: g.encryption_5gh || g.encryption_5g || g.encryption || 'sae-mixed',
		hidden: uci_bool(g.hidden, false),
		smart_connect: uci_bool(g.smart_connect, true),
		tp_token_ssid: g.tp_token_ssid || '',
		tp_al_mac: is_valid_mac_colon(lc(trim('' + (g.tp_al_mac || '')))) ? lc(trim('' + g.tp_al_mac)) : '',
		tp_token_hist: (type(g.tp_token_hist) == 'array') ? g.tp_token_hist : (length(g.tp_token_hist || '') ? [ '' + g.tp_token_hist ] : []),
		essid_suffix: g.essid_suffix || '-5G',
		mlo_enable: uci_bool(g.mlo_enable, true),
		wifi5_compat: uci_bool(g.wifi5_compat, false),
		led_enabled: uci_bool(g.led_enabled, true),
		iot_enabled: uci_bool(g.iot_enabled, false),
		iot_ssid: g.iot_ssid || ((g.ssid || 'ZWRT') + '-IoT'),
		iot_key: g.iot_key || '',
		beacon_interval: +(g.beacon_interval || 100),
		guest_enabled: uci_bool(g.guest_enabled, false),
		guest_ssid: g.guest_ssid || 'ZWRT-Guest',
		guest_key: g.guest_key || '',
		guest_duration_hours: +(g.guest_duration_hours || 0),
		ieee80211r: uci_bool(g.ieee80211r, true),
		mobility_domain: g.mobility_domain || '4f57',
		ft_over_ds: uci_bool(g.ft_over_ds, false),
		ieee80211k: uci_bool(g.ieee80211k, true),
		ieee80211v: uci_bool(g.ieee80211v, true),
		band_steer: uci_bool(g.band_steer, true),
		roam_rssi_2g: +(g.roam_rssi_2g || -78),
		roam_rssi_5g: +(g.roam_rssi_5g || legacy_steer),
		rssi_steer_threshold: +(g.roam_rssi_5g || legacy_steer),
		roam_force: uci_bool(g.roam_force, false),
		backhaul_mode: g.backhaul_mode || 'auto',
		backhaul_band: g.backhaul_band || '5g',
		backhaul_channel: g.backhaul_channel || '36',
		bh_ssid: g.bh_ssid || '',
		bh_key: g.bh_key || '',
		bh_enc: g.bh_enc || 'psk2',
		bsta_ssid: g.bsta_ssid || '',
		bsta_key: g.bsta_key || '',
		bsta_enc: g.bsta_enc || 'psk2',
		primary_vid: +(g.primary_vid || 0),
		guest_vid: +(g.guest_vid || 0),
		mesh_id: g.mesh_id || 'ZWRT-11S-BACKHAUL',
		mesh_key: g.mesh_key || '',
		mesh_rssi_threshold: +(g.mesh_rssi_threshold || -78),
		woe_offload: uci_bool(g.woe_offload, true),
		market_sign: g.market_sign || '8000',
		mesh_v2: uci_bool(g.mesh_v2, false),
		acl_mode: (g.acl_mode in [ 'deny', 'allow' ]) ? g.acl_mode : 'disabled',
		acl_macs: acl_macs,
		client_aliases: client_aliases,
		client_pins: client_pins,
		extra_bss: extra_bss,
		timers: timers,
		mesh_token: g.mesh_token || '',
		enrolled: enrolled,
		overrides: {}
	};

	const effective_led_on = state.cfg.led_enabled && !state.sched_mute_led && !state.remote_led_muted;
	if (!effective_led_on) {
		if (!state.panel_led_initialized || state.panel_led_enabled ||
		    (state.has_local_leds && !state.panel_led_muted))
			set_panel_leds(false, false);
	} else {
		/* Default/ON state: zero-touch native router LEDs unless recovering from active mute */
		state.panel_led_enabled = true;
		state.panel_led_initialized = true;
		if (state.has_local_leds &&
		    (state.panel_led_muted || access(LED_MUTE_FLAG) || access(LED_SNAP_CACHE)))
			set_panel_leds(true, false);
		else if (access(LED_TRIG_CACHE))
			unlink(LED_TRIG_CACHE);
	}

	uci.foreach('zte_mesh', 'node', (n) => {
		const id = lc('' + (n.node_id || n['.name']));
		state.cfg.overrides[id] = n;
	});

	/* Unified role resolution without /sys/class/net/pon false-positive (D-004, D-038, R2-074) */
	const prev_role = state.role;
	const rc = state.cfg.role_cfg;
	if (rc == 'master') {
		state.role = 'master';
	} else if (rc == 'controller' || rc == 'main') {
		state.role = 'controller';
	} else if (rc == 'agent' || rc == 'slave') {
		state.role = 'agent';
	} else {
		if (state.cfg.onboard_state == 'bound') {
			state.role = 'agent';
		} else if (state.cfg.enabled || has_upstream_wan()) {
			const has_radios = length(state.hal?.probe_radios ? state.hal.probe_radios() : []) > 0;
			state.role = has_radios ? 'controller' : 'master';
		} else {
			state.role = (state.lan_proto == 'dhcp') ? 'agent' : 'unconfigured';
		}
	}

	/* Clean up stale Agent state if user switched node into Controller/Master (R2-090) */
	if ((state.role == 'controller' || state.role == 'master') && prev_role == 'agent') {
		state.controller_id = '';
		state.controller_ip = '';
		state.mesh0_blocked = false;
		if (state.rollback_timer) {
			state.rollback_timer.cancel();
			state.rollback_timer = null;
		}
		unlink(WIRELESS_PENDING_SENTINEL);
	}

	if (state.role == 'agent' && length(state.cfg.controller_id) == 12 && !length(state.controller_id))
		state.controller_id = state.cfg.controller_id;

	/* Lock TP-Link pairing identity (tp_token_ssid, tp_al_mac, br-lan macaddr & SSID history) across SSID renames and keep-settings sysupgrade */
	if (state.role == 'controller' || state.role == 'master') {
		let has_tp_enr = false;
		for (let _nid, _e in (state.cfg.enrolled || {})) {
			if (_e?.proto == 'tplink-easymesh' || _e?.vendor == 'TP-Link') {
				has_tp_enr = true;
				break;
			}
		}
		if (has_tp_enr) {
			let tp_dirty = false;
			const u2 = cursor();
			const u2_ok = u2.load('zte_mesh');
			if (!length(state.cfg.tp_token_ssid) && length(state.cfg.ssid || '') > 0) {
				state.cfg.tp_token_ssid = state.cfg.ssid;
				if (u2_ok) {
					u2.set('zte_mesh', 'global', 'tp_token_ssid', state.cfg.ssid);
					tp_dirty = true;
				}
			}
			if (!length(state.cfg.tp_al_mac) &&
			    is_valid_mac_colon(state.br_mac) && state.br_mac != '02:00:5a:54:45:01') {
				state.cfg.tp_al_mac = state.br_mac;
				if (u2_ok) {
					u2.set('zte_mesh', 'global', 'tp_al_mac', state.br_mac);
					tp_dirty = true;
				}
			}
			if (length(state.cfg.ssid || '') > 0 && state.cfg.ssid != state.cfg.tp_token_ssid &&
			    !(state.cfg.ssid in (state.cfg.tp_token_hist || []))) {
				const nh = [ state.cfg.ssid ];
				for (let hs in (state.cfg.tp_token_hist || [])) {
					if (length(nh) < 4 && length(hs || '') > 0 && !(hs in nh))
						push(nh, '' + hs);
				}
				state.cfg.tp_token_hist = nh;
				if (u2_ok) {
					u2.set('zte_mesh', 'global', 'tp_token_hist', nh);
					tp_dirty = true;
				}
			}
			if (tp_dirty)
				u2.commit('zte_mesh');
			pin_br_lan_mac_if_unset(state.cfg.tp_al_mac || state.br_mac, false);
		}
	}

	evaluate_schedules();
	sync_transport_config();
}

function enforce_local_acl_kicks(profile) {
	if (profile.acl_mode != 'deny' || !length(profile.acl_macs || []))
		return;
	if (state.hal.custom_telemetry && type(state.hal.kick_client) == 'function') {
		for (let m in profile.acl_macs)
			state.hal.kick_client(null, m);
		return;
	}
	for (let name in bus_list()) {
		if (index(name, 'hostapd.') != 0 || name == 'hostapd.zmesh_bh_ap')
			continue;
		for (let m in profile.acl_macs)
			bus_call(name, 'del_client', { addr: m, reason: 5, deauth: true, ban_time: 60000 });
	}
}

function power_level_to_dbm(lv) {
	const s = lc(trim('' + (lv ?? '')));
	if (s == 'high') return 23;
	if (s == 'middle' || s == 'mid' || s == 'medium') return 18;
	if (s == 'low') return 12;
	return 0;
}

function power_level_to_tp(lv) {
	const s = lc(trim('' + (lv ?? '')));
	if (s == 'high' || s == '0') return 0;
	if (s == 'middle' || s == 'mid' || s == 'medium' || s == '1') return 1;
	if (s == 'low' || s == '2') return 2;
	return -1;
}

function tp_power_level_key(val) {
	const s = lc(trim('' + (val ?? '')));
	if (s == '0' || s == 'high' || s == 'max') return 'high';
	if (s == '1' || s == 'middle' || s == 'mid' || s == 'medium') return 'middle';
	if (s == '2' || s == 'low' || s == 'min') return 'low';
	return '';
}

function tp_power_level_label(val) {
	const k = tp_power_level_key(val);
	if (k == 'high') return '高功率';
	if (k == 'middle') return '中功率';
	if (k == 'low') return '低功率';
	return '';
}

/* Compile & apply /etc/config/wireless with signature diffing & 45s Anti-Lockout Timer (R2-046..R2-052, R2-086) */
/* ucode does not hoist functions: keep these above apply_local_wireless() */
function is_wireless_bridge_port(ifname) {
	if (ifname == 'mesh0' || ifname == 'bat0' || index(ifname, '.sta') > 0)
		return true;
	for (let pfx in [ 'zmesh_', 'apcli', 'ra', 'phy', 'wlan', 'ath', 'mld', 'wds' ]) {
		if (index(ifname, pfx) == 0)
			return true;
	}
	return access(`/sys/class/net/${ifname}/phy80211`) ||
	       access(`/sys/class/net/${ifname}/wireless`);
}

function detect_controller_wired_port() {
	const ctrl_hex = sanitize_hex_mac(state.controller_id);
	if (length(ctrl_hex) != 12)
		return null;

	const raw = readfile('/sys/class/net/br-lan/brforward');
	if (!raw || length(raw) < 16)
		return null;

	const m0 = hex(substr(ctrl_hex, 0, 2));
	const m1 = hex(substr(ctrl_hex, 2, 2));
	const m2 = hex(substr(ctrl_hex, 4, 2));
	const m3 = hex(substr(ctrl_hex, 6, 2));
	const m4 = hex(substr(ctrl_hex, 8, 2));
	const m5 = hex(substr(ctrl_hex, 10, 2));

	let fdb_port = -1;
	let age_jiffies = 999999;
	for (let off = 0; off + 16 <= length(raw); off += 16) {
		if (ord(raw, off + 7) != 0)
			continue;
		if (ord(raw, off) == m0 && ord(raw, off + 1) == m1 &&
		    ord(raw, off + 2) == m2 && ord(raw, off + 3) == m3 &&
		    ord(raw, off + 4) == m4 && ord(raw, off + 5) == m5) {
			fdb_port = ord(raw, off + 6) | (ord(raw, off + 12) << 8);
			age_jiffies = ord(raw, off + 8) |
				      (ord(raw, off + 9) << 8) |
				      (ord(raw, off + 10) << 16) |
				      (ord(raw, off + 11) << 24);
			break;
		}
	}
	if (fdb_port <= 0 || age_jiffies > 850)
		return null;

	for (let bp in glob('/sys/class/net/br-lan/brif/*')) {
		const pno = hex(trim(readfile(`${bp}/port_no`) || '0'));
		if (pno != fdb_port)
			continue;
		const ifname = basename(bp);
		if (is_wireless_bridge_port(ifname))
			return null;
		if (trim(readfile(`/sys/class/net/${ifname}/carrier`) || '0') == '1')
			return ifname;
	}
	return null;
}

function apply_local_wireless(profile, node_ov, is_remote_push, skip_wifi_reload) {
	if (state.role == 'master')
		return;

	if (!profile.enabled) {
		state.last_wireless_sig = '';
		teardown_managed_wireless();
		return;
	}

	/* Root guard: an unconfigured agent without synced credentials or bSTA
	 * must never materialize an unencrypted default AP via any reload/loop path. */
	if (state.role == 'agent' && profile.onboard_state != 'bound' && !length(profile.bsta_ssid || '')) {
		state.last_wireless_sig = '';
		if (state.pair_mode != 'agent_onboard')
			teardown_managed_wireless();
		return;
	}

	/* Exclude mesh0_blocked, enrolled & unrelated node overrides so room-alias/pair edits NEVER reload Wi-Fi (S2-PRE-21) */
	const radios = state.hal.probe_radios();
	const radio_keys = [];
	for (let r in radios)
		push(radio_keys, `${r.section}:${r.subband || r.band}`);

	const core_prof = {};
	for (let k, v in profile) {
		if (k != 'overrides' && k != 'enrolled')
			core_prof[k] = v;
	}

	if (state.role == 'agent' && profile.backhaul_mode == 'auto' && !state.wired_bh_active) {
		const wired_now = detect_controller_wired_port();
		if (wired_now) {
			state.last_ctrl_wired_ts = mono_time();
			state.wired_bh_active = true;
			state.wired_bh_port = wired_now;
			state.wired_bh_type = (wired_now == 'fttr0' || wired_now == 'pon' || index(wired_now, 'pon.') == 0) ? 'fttr' : 'wired';
		}
	}
	const suppress_agent_wlbh = (state.role == 'agent' &&
				     profile.backhaul_mode == 'auto' &&
				     state.wired_bh_active);

	const sig = sprintf('%s|%s|%s|%J|%J|%d|%d|%d',
			    state.role, state.hal.name, join(',', radio_keys),
			    core_prof, node_ov || {},
			    state.sched_mute_all ? 1 : 0,
			    state.sched_mute_guest ? 1 : 0,
			    suppress_agent_wlbh ? 1 : 0);
	if (length(state.last_wireless_sig) > 0 && sig == state.last_wireless_sig) {
		if (is_remote_push && state.role == 'agent') {
			state.acked_cfg_ver = state.pending_cfg_ver;
			state.tx_status = 'synced';
			unlink(WIRELESS_PENDING_SENTINEL);
			if (state.rollback_timer)
				state.rollback_timer.cancel();
		}
		enforce_local_acl_kicks(profile);
		return;
	}

	if (is_remote_push && state.role == 'agent') {
		const cur = readfile('/etc/config/wireless');
		if (cur && !access(WIRELESS_PENDING_SENTINEL))
			writefile(WIRELESS_BAK_PATH, cur);
		writefile(WIRELESS_PENDING_SENTINEL, '' + mono_time());
	}

	const bh_ap_ssid = derive_bh_ap_ssid(profile);
	const bh_ap_key = derive_bh_ap_key(profile);
	const use_em_bsta = (state.role == 'agent' &&
			     (profile.arch_mode == 'easymesh_std' || length(profile.bsta_ssid || '') > 0));

	state.hal.set_woe(profile.woe_offload);
	if (state.hal.custom_wireless && type(state.hal.apply_wireless) == 'function') {
		ensure_batman_network(false);
		state.active_wireless_bh_proto = state.hal.backhaul_proto || 'mwds';
		state.hal.apply_wireless(profile, node_ov || {}, {
			role: state.role,
			sched_mute_all: state.sched_mute_all,
			sched_mute_guest: state.sched_mute_guest,
			mesh0_blocked: state.mesh0_blocked,
			bh_ap_ssid: bh_ap_ssid,
			bh_ap_key: bh_ap_key
		});
		state.last_wireless_sig = sig;
		enforce_local_acl_kicks(profile);
		if (is_remote_push && state.role == 'agent') {
			state.tx_status = 'applying';
			if (state.rollback_timer)
				state.rollback_timer.cancel();
			state.rollback_timer = uloop.timer(45000, () => {
				if (state.acked_cfg_ver < state.pending_cfg_ver && access(WIRELESS_BAK_PATH)) {
					rename(WIRELESS_BAK_PATH, '/etc/config/wireless');
					unlink(WIRELESS_PENDING_SENTINEL);
					state.last_wireless_sig = '';
					state.tx_status = 'rolled_back';
					system('/sbin/wifi reload >/dev/null 2>&1 &');
				}
			});
		}
		return;
	}

	const want_bat = (profile.arch_mode == 'openwrt_batman') &&
			 (profile.backhaul_mode != 'wired');
	const use_bat = ensure_batman_network(want_bat);

	const uci = cursor();
	uci.load('wireless');

	const stale = [];
	uci.foreach('wireless', 'wifi-iface', (s) => {
		if (s.zmesh_managed == '1') {
			push(stale, s['.name']);
		} else if (s.disabled != '1') {
			uci.set('wireless', s['.name'], 'disabled', '1');
			uci.set('wireless', s['.name'], 'zmesh_suspended', '1');
		}
	});
	uci.foreach('wireless', 'wifi-mld', (m) => {
		if (m.zmesh_managed == '1')
			push(stale, m['.name']);
	});
	for (let sec in stale)
		uci.delete('wireless', sec);

	const use_wifi7_mld = (state.hal.name == 'ath12k' && profile.mlo_enable &&
			       !profile.wifi5_compat &&
			       profile.smart_connect && !node_ov?.ssid_override &&
			       !state.sched_mute_all && length(radios) >= 2);
	if (use_wifi7_mld) {
		uci.set('wireless', 'zmesh_mld_main', 'wifi-mld');
		uci.set('wireless', 'zmesh_mld_main', 'zmesh_managed', '1');
		uci.set('wireless', 'zmesh_mld_main', 'ssid', utf8_truncate(profile.ssid, 32));
	}

	const ft_key = derive_ft_kh_key(profile.mesh_token);
	const sfx = profile.essid_suffix || '-5G';
	let band_idx = 0;
	let bh_created = false;
	let bh_ap_created = false;
	state.active_wireless_bh_proto = '80211s';

	for (let r in radios) {
		band_idx++;
		const sec_key = sanitize_uci_sec(r.section);
		const is_5gh = (r.subband == '5gh');
		const bkey = is_5gh ? 'band_5gh' : `band_${r.band}`;
		const fb_bkey = `band_${r.band}`;
		const dis = ((node_ov?.[`${bkey}_disabled`] ?? node_ov?.[`${fb_bkey}_disabled`]) == '1') ? '1' : '0';
		let chan = node_ov?.[`${bkey}_channel`] || node_ov?.[`${fb_bkey}_channel`] || r.channel || 'auto';
		if (!bh_created && !is_5gh && r.band == profile.backhaul_band &&
		    profile.backhaul_mode != 'wired' && !suppress_agent_wlbh &&
		    profile.arch_mode != 'zte_oem_1905' && !use_em_bsta)
			chan = profile.backhaul_channel || '36';

		const req_ht = node_ov?.[`${bkey}_htmode`] || node_ov?.[`${fb_bkey}_htmode`] || r.htmode;
		let safe_ht = state.hal.cap_htmode(r.band, req_ht);
		if (profile.wifi5_compat)
			safe_ht = (r.band == '5g') ? 'VHT80' : ((r.band == '2g') ? 'HT40' : safe_ht);
		const bint = +(node_ov?.[`${bkey}_beacon_int`] || node_ov?.[`${fb_bkey}_beacon_int`] || profile.beacon_interval || 100);

		uci.set('wireless', r.section, 'disabled', dis);
		uci.set('wireless', r.section, 'channel', chan);
		uci.set('wireless', r.section, 'htmode', safe_ht);
		if (bint >= 40 && bint <= 1000)
			uci.set('wireless', r.section, 'beacon_int', '' + bint);
		const txp_num = +(node_ov?.[`${bkey}_txpower`] || node_ov?.[`${fb_bkey}_txpower`] || 0);
		const txp_lv = power_level_to_dbm(node_ov?.[`${bkey}_power_level`] || node_ov?.[`${fb_bkey}_power_level`] || '');
		const txp_ov = (txp_num > 0) ? txp_num : txp_lv;
		if (txp_ov > 0)
			uci.set('wireless', r.section, 'txpower', '' + txp_ov);
		else
			uci.delete('wireless', r.section, 'txpower');

		/* 1. Front-haul AP VAP (collision-free per-radio section naming for dual/tri-band boards, R2-046) */
		if (!state.sched_mute_all) {
			const ap_sec = `zmesh_ap_${sec_key}`;
			const is_5g_band = (r.band == '5g');
			const raw_ssid = node_ov?.ssid_override || profile.ssid;
			let vap_ssid = utf8_truncate(raw_ssid, 32);
			let vap_key = profile.key || '';
			let vap_enc = profile.encryption || 'sae-mixed';
			if (!profile.smart_connect) {
				if (is_5gh && length(profile.ssid_5gh || '') && !node_ov?.ssid_override) {
					vap_ssid = utf8_truncate(profile.ssid_5gh, 32);
					vap_enc = profile.encryption_5gh || profile.encryption_5g || vap_enc;
					vap_key = (profile.key_5gh != null) ? profile.key_5gh :
						  ((profile.key_5g != null) ? profile.key_5g : vap_key);
				} else if (is_5g_band) {
					if (!node_ov?.ssid_override)
						vap_ssid = length(profile.ssid_5g || '') ?
							   utf8_truncate(profile.ssid_5g, 32) :
							   (utf8_truncate(raw_ssid, 32 - length(sfx)) + sfx + (is_5gh ? '-2' : ''));
					vap_enc = profile.encryption_5g || vap_enc;
					vap_key = (profile.key_5g != null) ? profile.key_5g : vap_key;
				} else if (r.band == '6g' && !node_ov?.ssid_override) {
					vap_ssid = utf8_truncate(raw_ssid, 29) + '-6G';
				}
			}
			const use_key = (vap_enc != 'none' && length(vap_key) >= 8);
			if (vap_enc != 'none' && !use_key) {
				warn(`zte-meshd: skip managed AP ${ap_sec}: encryption=${vap_enc} requires >=8-char passphrase\n`);
				continue;
			}
			const eff_enc = use_key ? vap_enc : 'none';
			const nas_hex = derive_vap_bssid_hex(state.br_mac, band_idx);

			uci.set('wireless', ap_sec, 'wifi-iface');
			uci.set('wireless', ap_sec, 'zmesh_managed', '1');
			uci.set('wireless', ap_sec, 'device', r.section);
			uci.set('wireless', ap_sec, 'network', 'lan');
			uci.set('wireless', ap_sec, 'mode', 'ap');
			if (use_wifi7_mld)
				uci.set('wireless', ap_sec, 'mld', 'zmesh_mld_main');
			const want_split_bh_ap = ((state.role == 'controller' && profile.oem_direct_pair) ||
						  (state.role == 'agent' && length(profile.bh_ssid || '') > 0 && length(profile.bh_key || '') >= 8)) &&
						 r.supports_wds && profile.backhaul_mode != 'wired' &&
						 length(bh_ap_ssid) > 0 && length(bh_ap_key) >= 9;
			if (r.supports_wds && profile.backhaul_mode != 'wired') {
				uci.set('wireless', ap_sec, 'wds', '1');
				uci.set('wireless', ap_sec, 'multi_ap', want_split_bh_ap ? '2' : '3');
				uci.set('wireless', ap_sec, 'multi_ap_profile', '2');
				if (want_split_bh_ap) {
					uci.set('wireless', ap_sec, 'multi_ap_backhaul_ssid', bh_ap_ssid);
					uci.set('wireless', ap_sec, 'multi_ap_backhaul_key', bh_ap_key);
				}
			}
			/* E6-102 Counter-Proof: Enable WPS PBC on visible 2.4G/5G fronthaul VAPs without wps_independent */
			if (!profile.hidden && r.band != '6g' && use_key)
				uci.set('wireless', ap_sec, 'wps_pushbutton', '1');
			uci.set('wireless', ap_sec, 'ssid', vap_ssid);
			uci.set('wireless', ap_sec, 'hidden', profile.hidden ? '1' : '0');
			uci.set('wireless', ap_sec, 'encryption', eff_enc);
			if (use_key) {
				uci.set('wireless', ap_sec, 'key', vap_key);
				if (eff_enc == 'sae' || eff_enc == 'sae-mixed')
					uci.set('wireless', ap_sec, 'sae_pwe', '2');
			}

			if (profile.acl_mode in [ 'deny', 'allow' ] && length(profile.acl_macs || []) > 0) {
				uci.set('wireless', ap_sec, 'macfilter', profile.acl_mode);
				uci.set('wireless', ap_sec, 'maclist', profile.acl_macs);
			}

			if (profile.ieee80211r && use_key) {
				uci.set('wireless', ap_sec, 'ieee80211r', '1');
				uci.set('wireless', ap_sec, 'mobility_domain', profile.mobility_domain);
				uci.set('wireless', ap_sec, 'ft_over_ds', profile.ft_over_ds ? '1' : '0');
				uci.set('wireless', ap_sec, 'nasid', nas_hex);
				uci.set('wireless', ap_sec, 'r1_key_holder', nas_hex);
				uci.set('wireless', ap_sec, 'ft_psk_generate_local',
					(eff_enc == 'psk2') ? '1' : '0');
				if (eff_enc != 'psk2') {
					uci.set('wireless', ap_sec, 'pmk_r1_push', '1');
					uci.set('wireless', ap_sec, 'r0kh', [ `ff:ff:ff:ff:ff:ff,*,${ft_key}` ]);
					uci.set('wireless', ap_sec, 'r1kh', [ `00:00:00:00:00:00,00:00:00:00:00:00,${ft_key}` ]);
				}
			}
			if (profile.ieee80211k) {
				uci.set('wireless', ap_sec, 'ieee80211k', '1');
				uci.set('wireless', ap_sec, 'rrm_neighbor_report', '1');
				uci.set('wireless', ap_sec, 'rrm_beacon_report', '1');
			}
			if (profile.ieee80211v) {
				uci.set('wireless', ap_sec, 'bss_transition', '1');
				uci.set('wireless', ap_sec, 'time_advertisement', '2');
			}
		}

		/* 2. Guest VAP */
		if (profile.guest_enabled && !state.sched_mute_all && !state.sched_mute_guest) {
			const g_sec = `zmesh_guest_${sec_key}`;
			uci.set('wireless', g_sec, 'wifi-iface');
			uci.set('wireless', g_sec, 'zmesh_managed', '1');
			uci.set('wireless', g_sec, 'device', r.section);
			uci.set('wireless', g_sec, 'network', 'lan');
			uci.set('wireless', g_sec, 'mode', 'ap');
			uci.set('wireless', g_sec, 'isolate', '1');
			uci.set('wireless', g_sec, 'ssid', utf8_truncate(profile.guest_ssid, 32));
			uci.set('wireless', g_sec, 'encryption', length(profile.guest_key) >= 8 ? 'psk2' : 'none');
			if (length(profile.guest_key) >= 8)
				uci.set('wireless', g_sec, 'key', profile.guest_key);
		}

		/* 2b. Dedicated 2.4GHz WPA2-PSK Smart-Home IoT VAP (v2.3) */
		if (profile.iot_enabled && r.band == '2g' && !state.sched_mute_all && length(profile.iot_ssid || '') > 0) {
			const iot_sec = `zmesh_iot_${sec_key}`;
			const has_ik = length(profile.iot_key || '') >= 8;
			uci.set('wireless', iot_sec, 'wifi-iface');
			uci.set('wireless', iot_sec, 'zmesh_managed', '1');
			uci.set('wireless', iot_sec, 'device', r.section);
			uci.set('wireless', iot_sec, 'network', 'lan');
			uci.set('wireless', iot_sec, 'mode', 'ap');
			uci.set('wireless', iot_sec, 'ssid', utf8_truncate(profile.iot_ssid, 32));
			uci.set('wireless', iot_sec, 'encryption', has_ik ? 'psk2' : 'none');
			if (has_ik)
				uci.set('wireless', iot_sec, 'key', profile.iot_key);
		}

		/* 3. Extra Multi-BSS Slots (IoT / Dedicated band slots, D-049) */
		if (!state.sched_mute_all) {
			let slot_idx = 0;
			for (let eb in (profile.extra_bss || [])) {
				slot_idx++;
				if (!eb.enabled || !length(eb.ssid || '') || slot_idx > 4)
					continue;
				if (eb.band != 'both' && eb.band != r.band)
					continue;
				const e_sec = `zmesh_ext${slot_idx}_${sec_key}`;
				const e_enc = (length(eb.key || '') >= 8 && eb.encryption != 'none') ?
					      (eb.encryption || 'psk2') : 'none';
				uci.set('wireless', e_sec, 'wifi-iface');
				uci.set('wireless', e_sec, 'zmesh_managed', '1');
				uci.set('wireless', e_sec, 'device', r.section);
				uci.set('wireless', e_sec, 'network', 'lan');
				uci.set('wireless', e_sec, 'mode', 'ap');
				uci.set('wireless', e_sec, 'ssid', utf8_truncate(eb.ssid, 32));
				uci.set('wireless', e_sec, 'hidden', eb.hidden ? '1' : '0');
				uci.set('wireless', e_sec, 'isolate', eb.isolate ? '1' : '0');
				uci.set('wireless', e_sec, 'encryption', e_enc);
				if (e_enc != 'none')
					uci.set('wireless', e_sec, 'key', eb.key);
			}
		}

		/*
		 * 4a. Persistent Hidden 4-Addr Multi-AP Backhaul VAP (`zmesh_bh_ap`, S2-PRE-01, E6-103):
		 * Serves 4-address 0x893A wireless backhaul for EasyMesh / OEM child nodes and daisy-chained Agents.
		 * WPS PBC is intentionally hosted on visible fronthaul VAPs (with multi_ap_backhaul_ssid/key)
		 * because OpenWrt 25.12 ap.uc & hostapd disable WPS on multi_ap=1 / hidden BSSs.
		 */
		const allow_bh_ap = ((state.role == 'controller' && profile.oem_direct_pair) ||
				     (state.role == 'agent' && length(profile.bh_ssid || '') > 0 && length(profile.bh_key || '') >= 8));
		if (!bh_ap_created && allow_bh_ap && !is_5gh &&
		    r.supports_wds && length(bh_ap_ssid) > 0 && length(bh_ap_key) >= 8 &&
		    r.band == profile.backhaul_band && profile.backhaul_mode != 'wired') {
			bh_ap_created = true;
			const bap = 'zmesh_bh_ap';
			uci.set('wireless', bap, 'wifi-iface');
			uci.set('wireless', bap, 'zmesh_managed', '1');
			uci.set('wireless', bap, 'device', r.section);
			uci.set('wireless', bap, 'ifname', 'zmesh_bh_ap');
			uci.set('wireless', bap, 'network', 'lan');
			uci.set('wireless', bap, 'disabled', '0');
			uci.set('wireless', bap, 'mode', 'ap');
			uci.set('wireless', bap, 'wds', '1');
			uci.set('wireless', bap, 'multi_ap', '1');
			uci.set('wireless', bap, 'multi_ap_profile', '2');
			uci.set('wireless', bap, 'hidden', '1');
			uci.set('wireless', bap, 'ssid', bh_ap_ssid);
			uci.set('wireless', bap, 'encryption', (profile.bh_enc == 'sae' || profile.bh_enc == 'sae-mixed') ? profile.bh_enc : 'psk2+ccmp');
			uci.set('wireless', bap, 'key', bh_ap_key);
		}

		/* 4b. Standard EasyMesh 4-Addr bSTA (`zmesh_bsta`), 802.11s SAE, or 4-Addr WDS Backhaul */
		if (!bh_created && !is_5gh && r.band == profile.backhaul_band &&
		    profile.backhaul_mode != 'wired' && !suppress_agent_wlbh &&
		    (profile.arch_mode != 'zte_oem_1905' || use_em_bsta)) {
			if (use_em_bsta && r.supports_wds) {
				bh_created = true;
				state.active_wireless_bh_proto = 'multi_ap_bsta';
				const m_sec = 'zmesh_bsta';
				const has_bsta_ssid = length(profile.bsta_ssid || '') > 0;
				const bsta_enc = profile.bsta_enc || 'psk2';
				const has_bsta_key = (bsta_enc != 'none' && length(profile.bsta_key || '') >= 8);
				uci.set('wireless', m_sec, 'wifi-iface');
				uci.set('wireless', m_sec, 'zmesh_managed', '1');
				uci.set('wireless', m_sec, 'device', r.section);
				uci.set('wireless', m_sec, 'ifname', 'zmesh_bsta');
				uci.set('wireless', m_sec, 'network', 'lan');
				uci.set('wireless', m_sec, 'disabled', '0');
				uci.set('wireless', m_sec, 'mode', 'sta');
				uci.set('wireless', m_sec, 'wds', '1');
				uci.set('wireless', m_sec, 'multi_ap', '1');
				uci.set('wireless', m_sec, 'multi_ap_profile', '2');
				uci.set('wireless', m_sec, 'wps_pushbutton', '1');
				if (has_bsta_ssid) {
					uci.set('wireless', m_sec, 'ssid', utf8_truncate(profile.bsta_ssid, 32));
					uci.set('wireless', m_sec, 'encryption', has_bsta_key ? bsta_enc : 'none');
					if (has_bsta_key) {
						uci.set('wireless', m_sec, 'key', profile.bsta_key);
						if (bsta_enc == 'sae' || bsta_enc == 'sae-mixed')
							uci.set('wireless', m_sec, 'sae_pwe', '2');
					}
				}
			} else if (r.supports_80211s && length(profile.mesh_key) >= 8) {
				bh_created = true;
				state.active_wireless_bh_proto = '80211s';
				const m_sec = 'zmesh_bh';
				uci.set('wireless', m_sec, 'wifi-iface');
				uci.set('wireless', m_sec, 'zmesh_managed', '1');
				uci.set('wireless', m_sec, 'device', r.section);
				uci.set('wireless', m_sec, 'ifname', 'mesh0');
				uci.set('wireless', m_sec, 'network', use_bat ? 'batmesh0' : 'lan');
				uci.set('wireless', m_sec, 'disabled', '0');
				uci.set('wireless', m_sec, 'mode', 'mesh');
				uci.set('wireless', m_sec, 'mesh_id', profile.mesh_id);
				uci.set('wireless', m_sec, 'encryption', 'sae');
				uci.set('wireless', m_sec, 'key', profile.mesh_key);
				uci.set('wireless', m_sec, 'mesh_fwding', use_bat ? '0' : '1');
				uci.set('wireless', m_sec, 'mesh_rssi_threshold', '' + profile.mesh_rssi_threshold);
			} else if (!r.supports_80211s && r.supports_wds && state.role == 'agent') {
				bh_created = true;
				state.active_wireless_bh_proto = 'wds';
				const bh_5g = (!profile.smart_connect && r.band == '5g');
				const bh_ssid = bh_5g ?
						(length(profile.ssid_5g || '') ?
						 utf8_truncate(profile.ssid_5g, 32) :
						 (utf8_truncate(profile.ssid, 32 - length(sfx)) + sfx)) :
						utf8_truncate(profile.ssid, 32);
				const bh_enc = bh_5g ? (profile.encryption_5g || profile.encryption || 'sae-mixed') : (profile.encryption || 'sae-mixed');
				const bh_key = bh_5g ? ((profile.key_5g != null) ? profile.key_5g : (profile.key || '')) : (profile.key || '');
				const m_sec = 'zmesh_bh';
				uci.set('wireless', m_sec, 'wifi-iface');
				uci.set('wireless', m_sec, 'zmesh_managed', '1');
				uci.set('wireless', m_sec, 'device', r.section);
				uci.set('wireless', m_sec, 'ifname', 'mesh0');
				uci.set('wireless', m_sec, 'network', 'lan');
				uci.set('wireless', m_sec, 'disabled', '0');
				uci.set('wireless', m_sec, 'mode', 'sta');
				uci.set('wireless', m_sec, 'wds', '1');
				uci.set('wireless', m_sec, 'ssid', bh_ssid);
				uci.set('wireless', m_sec, 'encryption', (bh_enc != 'none' && length(bh_key) >= 8) ? bh_enc : 'none');
				if (bh_enc != 'none' && length(bh_key) >= 8)
					uci.set('wireless', m_sec, 'key', bh_key);
			}
		}
	}

	uci.commit('wireless');
	state.last_wireless_sig = sig;
	if (!skip_wifi_reload)
		system('/sbin/wifi reload >/dev/null 2>&1 &');
	enforce_local_acl_kicks(profile);

	if (is_remote_push && state.role == 'agent') {
		state.tx_status = 'applying';
		if (state.rollback_timer)
			state.rollback_timer.cancel();
		state.rollback_timer = uloop.timer(45000, () => {
			if (state.acked_cfg_ver < state.pending_cfg_ver && access(WIRELESS_BAK_PATH)) {
				rename(WIRELESS_BAK_PATH, '/etc/config/wireless');
				unlink(WIRELESS_PENDING_SENTINEL);
				state.last_wireless_sig = '';
				state.tx_status = 'rolled_back';
				system('/sbin/wifi reload >/dev/null 2>&1 &');
			}
		});
	}
}

/* Persist synced Controller wireless profile, extra BSS slots, timers, ACL & own overrides onto Agent UCI (D-101, R2-087) */
function persist_agent_profile_uci(uci, prof, clear_missing_ov) {
	for (let k in [ 'arch_mode', 'ssid', 'key', 'encryption', 'ssid_5g', 'key_5g', 'encryption_5g',
			'ssid_5gh', 'key_5gh', 'encryption_5gh',
			'hidden', 'smart_connect', 'essid_suffix', 'mlo_enable', 'wifi5_compat',
			'iot_enabled', 'iot_ssid', 'iot_key', 'beacon_interval',
			'guest_enabled', 'guest_ssid', 'guest_key', 'guest_duration_hours', 'ieee80211r',
			'mobility_domain', 'ft_over_ds', 'ieee80211k', 'ieee80211v',
			'band_steer', 'roam_rssi_2g', 'roam_rssi_5g', 'roam_force',
			'backhaul_mode', 'backhaul_channel', 'bh_ssid', 'bh_key', 'bh_enc',
			'bsta_ssid', 'bsta_key', 'bsta_enc', 'primary_vid', 'guest_vid',
			'mesh_id', 'mesh_key',
			'mesh_rssi_threshold', 'woe_offload', 'acl_mode' ]) {
		if (prof[k] != null) {
			let v;
			if (type(prof[k]) == 'bool')
				v = prof[k] ? '1' : '0';
			else if (prof[k] === 'true' || prof[k] === 'false')
				v = (prof[k] === 'true') ? '1' : '0';
			else
				v = '' + prof[k];
			uci.set('zte_mesh', 'global', k, v);
		} else if (k in [ 'ssid_5g', 'key_5g', 'encryption_5g', 'ssid_5gh', 'key_5gh', 'encryption_5gh', 'bh_ssid', 'bh_key', 'bh_enc', 'bsta_ssid', 'bsta_key' ]) {
			uci.delete('zte_mesh', 'global', k);
		}
	}
	if (type(prof.acl_macs) == 'array' && length(prof.acl_macs) > 0)
		uci.set('zte_mesh', 'global', 'acl_mac', prof.acl_macs);
	else
		uci.delete('zte_mesh', 'global', 'acl_mac');

	if (type(prof.extra_bss) == 'array') {
		const old_bss = [];
		uci.foreach('zte_mesh', 'bss', (s) => push(old_bss, s['.name']));
		for (let s in old_bss)
			uci.delete('zte_mesh', s);
		let idx = 0;
		for (let eb in prof.extra_bss) {
			idx++;
			if (idx > 4 || !length('' + (eb?.ssid ?? '')))
				continue;
			const sn = `bss_${idx}`;
			uci.set('zte_mesh', sn, 'bss');
			uci.set('zte_mesh', sn, 'enabled', eb.enabled ? '1' : '0');
			uci.set('zte_mesh', sn, 'band', eb.band || 'both');
			uci.set('zte_mesh', sn, 'ssid', '' + eb.ssid);
			uci.set('zte_mesh', sn, 'key', '' + (eb.key || ''));
			uci.set('zte_mesh', sn, 'encryption', eb.encryption || 'psk2');
			uci.set('zte_mesh', sn, 'hidden', eb.hidden ? '1' : '0');
			uci.set('zte_mesh', sn, 'isolate', eb.isolate ? '1' : '0');
		}
	}

	if (type(prof.timers) == 'array') {
		const old_tm = [];
		uci.foreach('zte_mesh', 'timer', (s) => push(old_tm, s['.name']));
		for (let s in old_tm)
			uci.delete('zte_mesh', s);
		let tidx = 0;
		for (let tr in prof.timers) {
			tidx++;
			if (tidx > 8)
				continue;
			const sc = (tr.scope in [ 'all', 'guest', 'led', 'reboot' ]) ? tr.scope : 'all';
			const tn = `timer_${tidx}`;
			uci.set('zte_mesh', tn, 'timer');
			uci.set('zte_mesh', tn, 'enabled', tr.enabled ? '1' : '0');
			uci.set('zte_mesh', tn, 'scope', sc);
			uci.set('zte_mesh', tn, 'start', tr.start || '23:30');
			uci.set('zte_mesh', tn, 'end', tr.end || '06:30');
			uci.set('zte_mesh', tn, 'days', tr.days || '0,1,2,3,4,5,6');
		}
	}

	/* Persist this Agent's per-node override so channel/power/alias survive Agent reboot (R2-087).
	 * When controller omits this node (or on re-onboarding), delete stale node_<self> overrides. */
	const nsec_self = `node_${sanitize_uci_sec(state.node_id)}`;
	const my_ov = prof.overrides?.[state.node_id];
	if (type(my_ov) == 'object') {
		const nsec = nsec_self;
		uci.set('zte_mesh', nsec, 'node');
		uci.set('zte_mesh', nsec, 'node_id', state.node_id);
		for (let ok in [ 'alias', 'ssid_override',
				 'band_2g_disabled', 'band_2g_channel', 'band_2g_htmode', 'band_2g_txpower', 'band_2g_power_level', 'band_2g_beacon_int',
				 'band_5g_disabled', 'band_5g_channel', 'band_5g_htmode', 'band_5g_txpower', 'band_5g_power_level', 'band_5g_beacon_int',
				 'band_5gh_disabled', 'band_5gh_channel', 'band_5gh_htmode', 'band_5gh_txpower', 'band_5gh_power_level', 'band_5gh_beacon_int',
				 'band_6g_disabled', 'band_6g_channel', 'band_6g_htmode', 'band_6g_txpower', 'band_6g_power_level', 'band_6g_beacon_int' ]) {
			if (my_ov[ok] != null && '' + my_ov[ok] != '')
				uci.set('zte_mesh', nsec, ok, '' + my_ov[ok]);
			else
				uci.delete('zte_mesh', nsec, ok);
		}
	} else if ((clear_missing_ov || type(prof.overrides) == 'object') && uci.get('zte_mesh', nsec_self)) {
		uci.delete('zte_mesh', nsec_self);
	}
}

/*
 * Atomic Zero-Touch Agent Network Transition (D-013..D-021, R2-030)
 */
function apply_agent_network(bundle, ctrl_mac, rx_ifname) {
	if (state.onboard_inflight)
		return false;

	const tok = '' + (bundle?.token ?? '');
	const prof = bundle?.profile;
	if (length(tok) < 16 || type(prof) != 'object')
		return false;

	const uci = cursor();
	const ctrl_id = sanitize_hex_mac(bundle.controller_id || ctrl_mac);
	const prev_ctrl_id = state.controller_id || state.cfg.controller_id || '';
	const already_dhcp_rebind = (state.lan_proto == 'dhcp' &&
		(!rx_ifname || rx_ifname == 'br-lan' || access(`/sys/class/net/br-lan/brif/${rx_ifname}`)));
	if (already_dhcp_rebind) {
		state.auto_bootstrapped = false;
		state.pair_until = 0;
		state.pair_mode = 'idle';
		set_temp_dhcp_hold(false);
		uci.load('zte_mesh');
		if (!uci.get('zte_mesh', 'global'))
			uci.set('zte_mesh', 'global', 'mesh');
		uci.set('zte_mesh', 'global', 'enabled', '1');
		uci.delete('zte_mesh', 'global', 'user_disabled');
		uci.set('zte_mesh', 'global', 'role', 'agent');
		uci.set('zte_mesh', 'global', 'onboard_state', 'bound');
		uci.set('zte_mesh', 'global', 'controller_id', ctrl_id);
		uci.set('zte_mesh', 'global', 'mesh_token', tok);
		persist_agent_profile_uci(uci, prof, true);
		uci.commit('zte_mesh');
		if (state.rollback_timer) {
			state.rollback_timer.cancel();
			state.rollback_timer = null;
		}
		if (state.net_rollback_timer) {
			state.net_rollback_timer.cancel();
			state.net_rollback_timer = null;
		}
		unlink(WIRELESS_PENDING_SENTINEL);
		unlink(NET_PENDING_SENTINEL);
		state.controller_id = ctrl_id;
		state.controller_ip = bundle.controller_ip || '';
		state.last_ctrl_seen_ts = mono_time();
		state.ctrl_ever_seen = true;
		state.pending_cfg_ver = +(bundle.ver || 1);
		state.acked_cfg_ver = state.pending_cfg_ver;
		state.tx_status = 'synced';
		state.onboard_inflight = false;
		state.last_wireless_sig = '';
		const new_cip = state.controller_ip;
		if ((length(ctrl_id) == 12 && ctrl_id != prev_ctrl_id) ||
		    (length(new_cip) > 0 && (state.ip == new_cip || ipv4_subnet24(state.ip) != ipv4_subnet24(new_cip))))
			system('(ubus call network.interface.lan renew || killall -SIGUSR1 udhcpc) >/dev/null 2>&1 &');
		load_config();
		apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id] || {}, false, false);
		npu_roam_flush('', '', true);
		sync_transport_config({ pair_sec: 0, rebind: true });
		set_wps_led('solid5s');
		bus_call('zte.mesh.net', 'send', {
			dst_ip: state.controller_ip || '239.255.76.15',
			also_l2: true,
			payload: sprintf('%J', build_self_report())
		});
		return true;
	}
	state.onboard_inflight = true;
	state.auto_bootstrapped = false;
	state.pair_until = 0;
	state.pair_mode = 'onboarding';

	mkdir(NET_BAK_DIR);
	for (let f in [ 'network', 'dhcp', 'firewall', 'wireless', 'zte_mesh' ]) {
		const src = `/etc/config/${f}`;
		const dst = `${NET_BAK_DIR}/${f}`;
		if (access(src) && !access(dst)) {
			const raw = readfile(src);
			if (raw) writefile(dst, raw);
		}
	}
	writefile(NET_PENDING_SENTINEL, '' + mono_time());
	set_temp_dhcp_hold(false);

	/* Silence local LAN DHCPv4, DHCPv6, RA & NDP immediately (D-014) */
	if (uci.load('dhcp')) {
		if (!uci.get('dhcp', 'lan'))
			uci.set('dhcp', 'lan', 'dhcp');
		uci.set('dhcp', 'lan', 'ignore', '1');
		uci.set('dhcp', 'lan', 'dhcpv4', 'disabled');
		uci.set('dhcp', 'lan', 'ra', 'disabled');
		uci.set('dhcp', 'lan', 'dhcpv6', 'disabled');
		uci.set('dhcp', 'lan', 'ndp', 'disabled');
		uci.commit('dhcp');
	}

	/* Switch network.lan from static 192.168.1.1 -> DHCP Client + Blind-Plug WAN merge (D-013, D-015) */
	if (uci.load('network')) {
		const merge_port = (rx_ifname && rx_ifname != 'br-lan' && !access(`/sys/class/net/br-lan/brif/${rx_ifname}`)) ?
				   rx_ifname : (state.cfg.blind_plug_wan ? state.wan_eth_ifname : '');

		if (length(merge_port) > 0 && index(merge_port, 'pon') != 0) {
			if (uci.get('network', 'wan'))
				uci.set('network', 'wan', 'auto', '0');
			if (uci.get('network', 'wan6'))
				uci.set('network', 'wan6', 'auto', '0');

			uci.foreach('network', 'device', (d) => {
				if (d.name == 'br-lan') {
					const ports = (type(d.ports) == 'array') ? [ ...d.ports ] :
						      (d.ports ? [ d.ports ] : []);
					if (!(merge_port in ports)) {
						push(ports, merge_port);
						uci.set('network', d['.name'], 'ports', ports);
					}
				}
			});
		}

		uci.set('network', 'lan', 'proto', 'dhcp');
		uci.delete('network', 'lan', 'ipaddr');
		uci.delete('network', 'lan', 'netmask');
		uci.delete('network', 'lan', 'gateway');
		uci.delete('network', 'lan', 'ip6assign');
		uci.delete('network', 'lan', 'ip6hint');
		uci.set('network', 'lan', 'reqopts', '1 3 6 15 28 42');
		const cur_hn = (length(state.hostname || '') > 0 && !(state.hostname in [ 'ZWRT', 'OpenWrt', 'ImmortalWrt' ])) ?
			       state.hostname : ('ZWRT-' + uc(substr(state.node_id, 8, 4)));
		uci.set('network', 'lan', 'hostname', cur_hn);
		uci.commit('network');
	}

	uci.load('zte_mesh');
	if (!uci.get('zte_mesh', 'global'))
		uci.set('zte_mesh', 'global', 'mesh');
	uci.set('zte_mesh', 'global', 'enabled', '1');
	uci.delete('zte_mesh', 'global', 'user_disabled');
	uci.set('zte_mesh', 'global', 'role', 'agent');
	uci.set('zte_mesh', 'global', 'onboard_state', 'bound');
	uci.set('zte_mesh', 'global', 'controller_id', ctrl_id);
	uci.set('zte_mesh', 'global', 'mesh_token', tok);
	persist_agent_profile_uci(uci, prof, true);
	uci.commit('zte_mesh');

	state.controller_id = ctrl_id;
	state.last_ctrl_seen_ts = mono_time();
	state.ctrl_ever_seen = true;
	state.controller_ip = bundle.controller_ip || '';
	state.pending_cfg_ver = +(bundle.ver || 1);
	state.acked_cfg_ver = 0;

	load_config();
	apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id] || {}, false, true);
	system('/etc/init.d/dnsmasq reload >/dev/null 2>&1');
	system('/etc/init.d/odhcpd reload >/dev/null 2>&1');
	system('(/etc/init.d/network reload; ifup lan; sleep 3; /sbin/wifi reload; /etc/init.d/dropbear reload) >/dev/null 2>&1 &');
	system('/etc/init.d/firewall reload >/dev/null 2>&1 &');
	npu_roam_flush('', '', true);
	sync_transport_config({ pair_sec: 0, rebind: true });

	if (state.net_rollback_timer)
		state.net_rollback_timer.cancel();
	state.net_rollback_timer = uloop.timer(60000, () => {
		if (access(NET_PENDING_SENTINEL)) {
			restore_network_backup(true);
			load_config();
			set_wps_led('off');
			state.tx_status = 'rolled_back';
		}
	});
	return true;
}

function confirm_agent_onboarding() {
	if (!access(NET_PENDING_SENTINEL))
		return;
	if (!state.ip || state.ip == '0.0.0.0' ||
	    (length(state.controller_ip) > 0 && state.ip == state.controller_ip))
		return;
	unlink(NET_PENDING_SENTINEL);
	if (state.net_rollback_timer) {
		state.net_rollback_timer.cancel();
		state.net_rollback_timer = null;
	}
	state.onboard_inflight = false;
	state.pair_mode = 'idle';
	state.acked_cfg_ver = state.pending_cfg_ver;
	state.tx_status = 'synced';
	set_wps_led('solid5s');
}

/* ---------------- Backhaul Loop Guard & Roaming Telemetry (R2-047..R2-051, S2-PRE-02/09/10) ---------------- */

function resolve_wireless_bh_ifname() {
	if (access('/sys/class/net/zmesh_bsta'))
		return 'zmesh_bsta';
	const cand = state.hal.backhaul_ifname || 'mesh0';
	if (access(`/sys/class/net/${cand}`))
		return cand;
	for (let fn in [ 'mesh0', 'apclii0', 'apcli0' ])
		if (access(`/sys/class/net/${fn}`))
			return fn;
	return '';
}

function compute_agent_fallback_ll_ip(mac_str) {
	const parts = split(lc('' + (mac_str || '')), ':');
	if (length(parts) != 6)
		return '';
	const a = hex(parts[4]);
	const b = hex(parts[5]);
	if (a == null || b == null)
		return '';
	return sprintf('169.254.%d.%d', 1 + (a % 254), 1 + (b % 254));
}

function maintain_agent_rescue_and_fibre_prio() {
	const want_ll = (state.role == 'agent' && state.lan_proto == 'dhcp' &&
			 !access(NET_PENDING_SENTINEL));
	if (!want_ll) {
		if (length(state.fallback_ll_ip) > 0) {
			system(`ip addr del ${state.fallback_ll_ip}/16 dev br-lan >/dev/null 2>&1`);
			state.fallback_ll_ip = '';
			state.last_ll_check_mono = 0;
		}
		return;
	}

	/* Keep bridged PON fibre preferred over Ethernet if STP is active */
	if (access('/sys/class/net/pon/brport/priority')) {
		const cur_prio = trim(readfile('/sys/class/net/pon/brport/priority') || '');
		if (cur_prio != '16')
			writefile('/sys/class/net/pon/brport/priority', '16\n');
	}

	const now = mono_time();
	const addr = compute_agent_fallback_ll_ip(state.br_mac);
	if (!length(addr))
		return;
	if (length(state.fallback_ll_ip) > 0 && state.fallback_ll_ip != addr) {
		system(`ip addr del ${state.fallback_ll_ip}/16 dev br-lan >/dev/null 2>&1`);
		state.fallback_ll_ip = '';
		state.last_ll_check_mono = 0;
	}
	if (state.fallback_ll_ip == addr && (now - state.last_ll_check_mono) < 15)
		return;
	state.last_ll_check_mono = now;
	system(`ip -4 addr show dev br-lan 2>/dev/null | grep -q "inet ${addr}/" || ip addr add ${addr}/16 dev br-lan scope link 2>/dev/null`);
	state.fallback_ll_ip = addr;
}

function check_backhaul_loop_guard() {
	if (state.role != 'agent')
		return;

	const now = mono_time();
	const wired_if = detect_controller_wired_port();
	if (wired_if) {
		state.last_ctrl_wired_ts = now;
		state.wired_bh_port = wired_if;
		state.wired_bh_type = (wired_if == 'fttr0' || wired_if == 'pon' || index(wired_if, 'pon.') == 0) ? 'fttr' : 'wired';
		const raw_spd = trim(readfile(`/sys/class/net/${wired_if}/speed`) || '');
		if (length(raw_spd) && +raw_spd > 0)
			state.wired_bh_speed = +raw_spd;
		else if (state.wired_bh_type == 'fttr')
			state.wired_bh_speed = 2500;
	}

	const prev_wired = state.wired_bh_active;
	const should_block = (wired_if != null) ||
			     (state.wired_bh_active && (now - state.last_ctrl_wired_ts) <= 5);
	state.wired_bh_active = should_block;
	if (!should_block) {
		state.wired_bh_type = '';
		state.wired_bh_port = '';
		state.wired_bh_speed = 0;
	}

	const wired_changed = (should_block != prev_wired);
	if (wired_changed && state.cfg.backhaul_mode == 'auto') {
		state.mesh0_blocked = should_block;
		apply_local_wireless(state.cfg, false);
		npu_roam_flush('', '', true);
		if (access('/sys/class/net/fttr0/device/fttr_flush_onu'))
			writefile('/sys/class/net/fttr0/device/fttr_flush_onu', '255\n');
		return;
	}

	const bh_if = resolve_wireless_bh_ifname();
	if (!length(bh_if)) {
		state.mesh0_blocked = should_block;
		return;
	}
	if (state.cfg.arch_mode == 'openwrt_batman' && access('/sys/class/net/bat0'))
		return;

	const enslaved = access(`/sys/class/net/br-lan/brif/${bh_if}`);
	const state_changed = (should_block != state.mesh0_blocked);

	state.mesh0_blocked = should_block;
	if (should_block && enslaved) {
		system(`ip link set dev ${bh_if} nomaster >/dev/null 2>&1`);
	} else if (!should_block && !enslaved) {
		system(`ip link set dev ${bh_if} up >/dev/null 2>&1`);
		system(`ip link set dev ${bh_if} master br-lan >/dev/null 2>&1`);
	}

	if (state_changed) {
		npu_roam_flush('', '', true);
		if (access('/sys/class/net/fttr0/device/fttr_flush_onu'))
			writefile('/sys/class/net/fttr0/device/fttr_flush_onu', '255\n');
	}
}

function probe_local_eth_ports() {
	const cand_map = {};
	const conduit_set = {};
	const has_dsa_lan = access('/sys/class/net/lan1');
	const is_ctrl = (state.role == 'controller' || state.role == 'master');
	const wan_if = state.wan_eth_ifname || '';

	/* PH-07a: Identify DSA CPU conduit masters via sysfs lower_<conduit> / dsa links */
	for (let lw in (glob('/sys/class/net/*/lower_*') || [])) {
		const cn = substr(basename(lw), 6);
		const upper_dir = substr(lw, 0, length(lw) - length(basename(lw)) - 1);
		if (length(cn) && (access(`${upper_dir}/dsa`) || access(`/sys/class/net/${cn}/dsa`)))
			conduit_set[cn] = true;
	}

	const consider_if = (ifn) => {
		if (!ifn || cand_map[ifn])
			return;
		if (index(ifn, '.') >= 0 || index(ifn, '@') >= 0 || index(ifn, ':') >= 0)
			return;
		for (let skip in [ 'lo', 'br-', 'pon', 'pppoe', 'fttr', 'bat', 'ifb', 'tun', 'tap', 'wg', 'sit', 'gre', 'veth', 'docker', 'tailscale', 'mihomo', 'singtun' ]) {
			if (ifn == skip || index(ifn, skip) == 0)
				return;
		}
		if (is_wireless_bridge_port(ifn))
			return;
		if (!access(`/sys/class/net/${ifn}`))
			return;
		if ((conduit_set[ifn] || (has_dsa_lan && index(ifn, 'eth') == 0)) &&
		    ifn != wan_if && !access(`/sys/class/net/br-lan/brif/${ifn}`))
			return;
		if (match(ifn, /^(lan[0-9]*|wan[0-9]*|eth[0-9]+|ge[0-9]+|xge[0-9]+)$/) == null &&
		    !access(`/sys/class/net/br-lan/brif/${ifn}`) && ifn != wan_if)
			return;
		cand_map[ifn] = true;
	};

	if (length(wan_if))
		consider_if(wan_if);
	for (let bp in (glob('/sys/class/net/br-lan/brif/*') || []))
		consider_if(basename(bp));
	for (let np in (glob('/sys/class/net/*') || []))
		consider_if(basename(np));

	const port_sort_num = (s) => {
		const m = match(s, /([0-9]+)$/);
		return m ? +m[1] : 999;
	};
	const port_sort_pfx = (s) => replace(s, /[0-9]+$/, '');
	const if_list = sort(keys(cand_map), (a, b) => {
		const aw = (a == wan_if || index(a, 'wan') == 0) ? 0 : 1;
		const bw = (b == wan_if || index(b, 'wan') == 0) ? 0 : 1;
		if (aw != bw) return aw - bw;
		const pa = port_sort_pfx(a), pb = port_sort_pfx(b);
		if (pa != pb) return (pa < pb) ? -1 : 1;
		const na = port_sort_num(a), nb = port_sort_num(b);
		if (na != nb) return na - nb;
		return (a < b) ? -1 : ((a > b) ? 1 : 0);
	});

	const ports = [];
	let slot = 0;
	for (let ifn in if_list) {
		slot++;
		const car = trim(readfile(`/sys/class/net/${ifn}/carrier`) || '');
		const oper = trim(readfile(`/sys/class/net/${ifn}/operstate`) || '');
		const is_up = (car == '1') || (car == '' && oper == 'up');
		const spd_raw = trim(readfile(`/sys/class/net/${ifn}/speed`) || '');
		const spd = (is_up && length(spd_raw) && +spd_raw > 0 && +spd_raw <= 100000) ? +spd_raw : 0;
		if (spd > (state.port_max_spd[ifn] || 0))
			state.port_max_spd[ifn] = spd;
		const phy_drv = uc(trim(readfile(`/sys/class/net/${ifn}/phydev/drv_name`) || ''));
		const is_10g_phy = (spd >= 10000 || (state.port_max_spd[ifn] || 0) >= 10000 || index(ifn, 'xge') == 0 || index(phy_drv, '10G') >= 0 || index(phy_drv, 'AQR113') >= 0);
		const is_25g_phy = (!is_10g_phy && (spd >= 2500 || (state.port_max_spd[ifn] || 0) >= 2500 || index(ifn, '2.5') >= 0 || index(phy_drv, '8221') >= 0 || index(phy_drv, '8251') >= 0 || index(phy_drv, '8261') >= 0 || index(phy_drv, '2.5G') >= 0 || index(phy_drv, 'GPY21') >= 0));
		const max_spd = is_10g_phy ? 10000 : (is_25g_phy ? 2500 : 1000);
		const dup_raw = lc(trim(readfile(`/sys/class/net/${ifn}/duplex`) || ''));
		const dup = (dup_raw == 'half') ? 'half' : (is_up ? 'full' : 'unknown');
		let role = 'lan';
		if (is_ctrl && (ifn == wan_if || index(ifn, 'wan') == 0))
			role = 'wan';
		else if (!is_ctrl && length(state.wired_bh_port) && ifn == state.wired_bh_port)
			role = 'uplink';
		const lbl = (role == 'wan' && index(ifn, 'eth') == 0) ? 'WAN' : uc(ifn);
		push(ports, {
			slot: slot,
			ifname: ifn,
			label: lbl,
			role: role,
			up: is_up,
			speed_mbps: spd,
			max_speed_mbps: max_spd,
			duplex: dup
		});
	}
	return ports;
}

function read_bridge_fdb_info() {
	const port_by_no = {};
	const port_speed = {};
	const mac_to_port = {};
	const port_to_macs = {};

	for (let pdir in (glob('/sys/class/net/br-lan/brif/*') || [])) {
		const ifn = basename(pdir);
		const pno_s = trim(readfile(`${pdir}/port_no`) || '');
		const pno = length(pno_s) ? (hex(pno_s) || 0) : 0;
		const spd_s = trim(readfile(`/sys/class/net/${ifn}/speed`) || '');
		const spd = (length(spd_s) && +spd_s > 0) ? +spd_s : 0;
		const oper = trim(readfile(`/sys/class/net/${ifn}/operstate`) || '');
		port_speed[ifn] = { speed: spd, up: (oper == 'up') };
		if (pno > 0)
			port_by_no[pno] = ifn;
		port_to_macs[ifn] = [];
	}

	const fdb = readfile('/sys/class/net/br-lan/brforward');
	if (type(fdb) == 'string' && length(fdb) >= 16) {
		for (let i = 0; i + 16 <= length(fdb); i += 16) {
			const is_local = ord(fdb, i + 7);
			if (is_local)
				continue;
			const pno = ord(fdb, i + 6) | (ord(fdb, i + 12) << 8);
			const ifn = port_by_no[pno];
			if (!ifn)
				continue;
			const age = ord(fdb, i + 8) | (ord(fdb, i + 9) << 8) |
				    (ord(fdb, i + 10) << 16) | (ord(fdb, i + 11) << 24);
			if (age > 3000)
				continue;
			const mac = sprintf('%02x:%02x:%02x:%02x:%02x:%02x',
				ord(fdb, i), ord(fdb, i + 1), ord(fdb, i + 2),
				ord(fdb, i + 3), ord(fdb, i + 4), ord(fdb, i + 5));
			mac_to_port[mac] = ifn;
			push(port_to_macs[ifn], mac);
		}
	}
	return {
		port_speed: port_speed,
		mac_to_port: mac_to_port,
		port_to_macs: port_to_macs
	};
}

/*
 * Match sibling BSSID / LAN / WAN / 4-addr STA MACs derived from the same router chassis:
 * - Standard sequential BSSIDs (`pa[2..4] == pb[2..4]`, `d5 <= 7`)
 * - Realtek / TP-Link `TL-7DR6430` multi-VAP derivation (`A8:57:4E:FD:93:5E` ->
 *   `AA:57:4E:1D:93:5E`, `AA:57:4E:7D:93:5F..64`, `AE:57:4E:FD:93:5E`, S2-PRE-09)
 */
function is_same_device_mac(a, b) {
	if (!a || !b) return false;
	const la = lc('' + a), lb = lc('' + b);
	if (la == lb) return true;
	const pa = split(la, ':'), pb = split(lb, ':');
	if (length(pa) != 6 || length(pb) != 6) return false;

	const a0 = hex(pa[0]) ?? 0, b0 = hex(pb[0]) ?? 0;
	const a1 = hex(pa[1]) ?? 0, b1 = hex(pb[1]) ?? 0;
	const a3 = hex(pa[3]) ?? 0, b3 = hex(pb[3]) ?? 0;
	const a5 = hex(pa[5]) ?? 0, b5 = hex(pb[5]) ?? 0;
	const d1 = (a1 > b1) ? (a1 - b1) : (b1 - a1);
	const d5 = (a5 > b5) ? (a5 - b5) : (b5 - a5);

	if (pa[2] == pb[2] && pa[3] == pb[3] && pa[4] == pb[4]) {
		if ((a0 & 0xFC) == (b0 & 0xFC) && d1 <= 2 && d5 <= 7)
			return true;
	}
	if ((a0 & 0xF0) == (b0 & 0xF0) && pa[1] == pb[1] && pa[2] == pb[2] &&
	    (a3 & 0x0F) == (b3 & 0x0F) && pa[4] == pb[4] && d5 <= 15) {
		return true;
	}
	return false;
}

/* Collect wired clients strictly on non-uplink LAN ports of a ZWRT Agent (DEF-06) */
function collect_local_wired_clients() {
	if (state.role != 'agent')
		return [];
	const fdb_i = read_bridge_fdb_info();
	const ctrl_mac = format_colon_mac(state.controller_id);
	const out = [];
	const seen = {};

	for (let port, macs in fdb_i.port_to_macs) {
		if (is_wireless_bridge_port(port) || port == 'fttr0')
			continue;
		if (length(state.wired_bh_port) && port == state.wired_bh_port)
			continue;
		/* If wired_bh_port is not yet latched, skip any port where controller MAC lives */
		let has_ctrl = false;
		if (length(ctrl_mac) == 17) {
			for (let m in macs) {
				if (is_same_device_mac(m, ctrl_mac)) {
					has_ctrl = true;
					break;
				}
			}
		}
		if (has_ctrl)
			continue;
		const pspd = +(fdb_i.port_speed[port]?.speed || 0);
		const shared = length(macs) > 1;
		for (let m in macs) {
			const cm = lc('' + m);
			if (!is_valid_mac_colon(cm) || seen[cm] || state.local_clients[cm])
				continue;
			if (is_same_device_mac(cm, state.br_mac) ||
			    (length(ctrl_mac) == 17 && is_same_device_mac(cm, ctrl_mac)))
				continue;
			seen[cm] = true;
			push(out, {
				mac: cm,
				conn_type: 'wired',
				band: 'Wired',
				vap_role: 'lan',
				ifname: port,
				port_label: uc(port),
				shared_port: shared,
				port_speed_mbps: pspd,
				signal: null,
				tx_mbps: shared ? 0 : pspd,
				rx_mbps: shared ? 0 : pspd
			});
		}
	}
	return out;
}

function detect_hostapd_vap_info(ubus_obj, ifname) {
	const st = bus_call(ubus_obj, 'get_status') || {};
	const freq = +(st.freq || 0);
	let band = '5G';
	if (freq >= 5925) band = '6G';
	else if (freq >= 4900) band = '5G';
	else if (freq >= 2400) band = '2.4G';
	else if (index(ifname, '6g') >= 0) band = '6G';
	else if (index(ifname, '2g') >= 0) band = '2.4G';

	let ch = +(st.channel || 0);
	if (ch <= 0 && freq > 0) {
		if (freq == 2484) ch = 14;
		else if (freq >= 2412 && freq <= 2472) ch = int((freq - 2407) / 5);
		else if (freq >= 5000 && freq < 5925) ch = int((freq - 5000) / 5);
		else if (freq >= 5955) ch = int((freq - 5950) / 5);
	}
	const chw = +(st.ch_width || st.he_oper_chwidth || st.vht_oper_chwidth || 0);
	let bw = 0;
	if (chw >= 20) bw = chw;
	else if (chw == 2) bw = 160;
	else if (chw == 1) bw = 80;
	else if (+(st.secondary_channel || 0) != 0) bw = 40;
	else if (freq > 0) bw = 20;

	const ssid = '' + (st.ssid || '');
	const bssid = lc('' + (st.bssid || trim(readfile(`/sys/class/net/${ifname}/address`) || '')));
	let vap_role = 'main';
	if (index(ifname, 'guest') >= 0 || (state.cfg.guest_enabled && ssid == state.cfg.guest_ssid))
		vap_role = 'guest';
	else if (index(ifname, 'iot') >= 0 || (state.cfg.iot_enabled && ssid == state.cfg.iot_ssid))
		vap_role = 'iot';

	return {
		band: band,
		freq: freq,
		channel: ch,
		bw_mhz: bw,
		ssid: ssid,
		bssid: bssid,
		vap_role: vap_role
	};
}

function collect_local_wireless_telemetry() {
	const clients = [];
	const rrm_own = [];
	const cur_local = {};
	const cur_since = {};
	const cur_vap = {};
	const cur_bh_stas = {};
	const now = mono_time();
	let leftover = 0;

	if (state.hal.custom_telemetry && type(state.hal.collect_clients) == 'function') {
		const raw_list = state.hal.collect_clients() || [];
		for (let c in raw_list) {
			const m = lc('' + (c.mac || ''));
			if (!is_valid_mac_colon(m))
				continue;
			const age = +(c.online_sec || 0);
			if (local_sta_is_leftover(m, age)) {
				leftover++;
				continue;
			}
			cur_local[m] = c.ifname;
			if (age > 0)
				cur_since[m] = now - age;
			push(clients, c);
			const prev_if = state.local_clients[m];
			const prev_owner = state.client_owner[m];
			if (prev_if && prev_if != c.ifname) {
				npu_roam_flush(m, c.ifname, false);
			} else if (!prev_if) {
				if (prev_owner && prev_owner.node_id != state.node_id)
					npu_roam_flush(m, c.ifname, false);
				if ((prev_owner && prev_owner.node_id != state.node_id) || state.role == 'agent')
					broadcast_roam_notify(m, state.node_id, c.ifname, age);
			}
			state.client_owner[m] = { node_id: state.node_id, ifname: c.ifname, ts: now,
						  since: (age > 0) ? now - age : null };
		}
		state.local_clients = cur_local;
		state.local_assoc_since = cur_since;
		state.roam_stats.leftover_stas += leftover;
		state.local_client_vap = cur_vap;
		state.bh_ap_stas = cur_bh_stas;
		return { clients: clients, rrm_own: rrm_own };
	}

	const objs = bus_list();
	const ext_roamer = ('usteer' in objs) || ('dawn' in objs);
	const has_roam_candidates = (length(state.rrm_neighbors) >= 2);

	for (let name in objs) {
		if (index(name, 'hostapd.') != 0)
			continue;
		const ifname = substr(name, 8);

		/* Isolate hidden 4-addr wireless backhaul STAs from phone clients & BTM kicks (S2-PRE-02, D4-048) */
		if (ifname == 'zmesh_bh_ap') {
			const bh_res = bus_call(name, 'get_clients');
			if (type(bh_res?.clients) == 'object') {
				for (let bmac, binfo in bh_res.clients) {
					if (!binfo.authorized)
						continue;
					const bm = lc('' + bmac);
					if (!is_valid_mac_colon(bm))
						continue;
					const rx_r = +(binfo.rate?.rx || 0);
					const tx_r = +(binfo.rate?.tx || 0);
					cur_bh_stas[bm] = {
						mac: bm,
						ifname: ifname,
						signal: binfo.signal ?? -58,
						rx_mbps: rx_r > 0 ? int((rx_r + 50000) / 100000) : 1201,
						tx_mbps: tx_r > 0 ? int((tx_r + 50000) / 100000) : 1201
					};
				}
			}
			continue;
		}

		const vinfo = detect_hostapd_vap_info(name, ifname);
		const band_str = vinfo.band;
		const is_2g = (band_str == '2.4G');
		const steer_thr = is_2g ? state.cfg.roam_rssi_2g : state.cfg.roam_rssi_5g;

		const nr = bus_call(name, 'rrm_nr_get_own');
		if (type(nr?.value) == 'array' && length(nr.value) >= 3)
			push(rrm_own, nr.value);

		const res = bus_call(name, 'get_clients');
		if (type(res?.clients) != 'object')
			continue;
		const sta_ages = local_sta_ages(ifname);
		for (let mac, info in res.clients) {
			if (!info.authorized)
				continue;
			const m = lc('' + mac);
			if (!is_valid_mac_colon(m))
				continue;
			const age = +(sta_ages[m] || 0);
			if (local_sta_is_leftover(m, age)) {
				cur_vap[m] = name;
				leftover++;
				continue;
			}
			if (age > 0 && cur_since[m] == null)
				cur_since[m] = now - age;
			const sig = info.signal ?? -65;
			const rx_raw = +(info.rate?.rx || 0);
			const tx_raw = +(info.rate?.tx || 0);
			const is_mlo = !!(info.mld || info.eht_mld || index(ifname, 'mld') >= 0);
			let wgen = 0;
			if (info.eht || is_mlo) wgen = 7;
			else if (info.he) wgen = 6;
			else if (info.vht) wgen = 5;
			else if (info.ht) wgen = 4;
			const kv_k = !!(info.rrm && (+(info.rrm[0] || 0) != 0));
			const kv_v = !!(info.wnm || (type(info.extended_capabilities) == 'array' && (+(info.extended_capabilities[2] || 0) & 0x08)));
			const cur_rx_m = rx_raw > 0 ? int((rx_raw + 50000) / 100000) : 0;
			const cur_tx_m = tx_raw > 0 ? int((tx_raw + 50000) / 100000) : 0;
			let existing_cli = null;
			for (let ec in clients) {
				if (ec.mac == m) { existing_cli = ec; break; }
			}
			if (existing_cli) {
				/* PH-06: Fuse active multi-link Wi-Fi 7 MLO STA seen across 2.4G/5G/6G hostapd links */
				if (existing_cli.link_band != band_str) {
					existing_cli.band = 'MLO';
					existing_cli.is_mlo = true;
					existing_cli.wifi_gen = 7;
					existing_cli.rx_mbps += cur_rx_m;
					existing_cli.tx_mbps += cur_tx_m;
				}
				if (sig > existing_cli.signal)
					existing_cli.signal = sig;
				if (band_str != '2.4G') {
					existing_cli.bssid = vinfo.bssid;
					existing_cli.ifname = ifname;
					existing_cli.channel = vinfo.channel;
					existing_cli.bw_mhz = vinfo.bw_mhz;
					cur_local[m] = ifname;
					cur_vap[m] = name;
				}
			} else {
				cur_local[m] = ifname;
				cur_vap[m] = name;
				push(clients, {
					mac: m,
					bssid: vinfo.bssid,
					ssid: vinfo.ssid,
					vap_role: vinfo.vap_role,
					conn_type: 'wifi',
					ifname: ifname,
					band: is_mlo ? 'MLO' : band_str,
					link_band: band_str,
					is_mlo: is_mlo,
					wifi_gen: wgen,
					channel: vinfo.channel,
					bw_mhz: vinfo.bw_mhz,
					kv_11k: kv_k,
					kv_11v: kv_v,
					online_sec: age,
					signal: sig,
					rx_mbps: cur_rx_m,
					tx_mbps: cur_tx_m
				});
			}

			const prev_if = state.local_clients[m];
			const prev_owner = state.client_owner[m];
			if (prev_if && prev_if != ifname) {
				npu_roam_flush(m, ifname, false);
			} else if (!prev_if) {
				if (prev_owner && prev_owner.node_id != state.node_id)
					npu_roam_flush(m, ifname, false);
				if ((prev_owner && prev_owner.node_id != state.node_id) ||
				    state.role == 'agent')
					broadcast_roam_notify(m, state.node_id, ifname, age);
			}
			state.client_owner[m] = { node_id: state.node_id, ifname: ifname, ts: now,
						  since: (age > 0) ? now - age : null };

			const pin_loc = state.cfg.client_pins?.[m];
			const pin_exempt = !!(pin_loc && ((length(pin_loc.node_id) && pin_loc.node_id == state.node_id) || length(pin_loc.band)));
			if (!ext_roamer && !pin_exempt && has_roam_candidates && sig < steer_thr) {
				if (state.cfg.ieee80211v && (now - (state.btm_cooldown[m] || -60)) >= 30) {
					state.btm_cooldown[m] = now;
					bus_call(name, 'bss_transition_request', { addr: mac, abridged: true });
				}
				if (state.cfg.roam_force && sig < (steer_thr - 8)) {
					state.weak_strikes[m] = (state.weak_strikes[m] || 0) + 1;
					if (state.weak_strikes[m] >= 3) {
						state.weak_strikes[m] = 0;
						bus_call(name, 'del_client', { addr: mac, reason: 4, deauth: true, ban_time: 3000 });
					}
				} else {
					delete state.weak_strikes[m];
				}
			} else {
				delete state.weak_strikes[m];
			}
		}
	}
	state.local_clients = cur_local;
	state.local_assoc_since = cur_since;
	state.roam_stats.leftover_stas += leftover;
	state.local_client_vap = cur_vap;
	state.bh_ap_stas = cur_bh_stas;

	/* E6-106: Push real Radio RUIDs, BSSIDs, STAs & bSTA MAC into C11 1905 engine (0x0003/0x8002/0x800C + auto 0x0001 TLV 0x92) */
	const l_radios = [];
	const l_bsss = [];
	const l_stas = [];
	const radio_seen = {};
	const derive_opcls = (b_id, ch, bw) => {
		if (b_id == 0) return (bw >= 40) ? 83 : 81;
		if (b_id == 2) return (bw >= 160) ? 134 : ((bw >= 80) ? 133 : ((bw >= 40) ? 132 : 131));
		if (bw >= 160) return 129;
		if (bw >= 80) return 128;
		return (ch >= 149) ? 125 : 115;
	};
	for (let name in objs) {
		if (index(name, 'hostapd.') != 0)
			continue;
		const ifn = substr(name, 8);
		const is_bh = (ifn == 'zmesh_bh_ap');
		const vi = detect_hostapd_vap_info(name, ifn);
		if (!is_valid_mac_colon(vi.bssid))
			continue;
		const b_id = (vi.band == '2.4G') ? 0 : ((vi.band == '6G') ? 2 : 1);
		const phy_raw = trim(readfile(`/sys/class/net/${ifn}/phy80211/macaddress`) || '');
		const ruid = is_valid_mac_colon(lc(phy_raw)) ? lc(phy_raw) : vi.bssid;
		if (!radio_seen[ruid] && length(l_radios) < 4) {
			radio_seen[ruid] = true;
			push(l_radios, {
				ruid: ruid,
				band: b_id,
				channel: +(vi.channel || (b_id == 0 ? 6 : 36)),
				opclass: derive_opcls(b_id, +(vi.channel || 36), +(vi.bw_mhz || 80)),
				txpower: 23,
				wifi_gen: (state.hal?.name == 'ath12k') ? 7 : 6,
				chan_util_pct: 12,
				bw_mhz: +(vi.bw_mhz || (b_id == 0 ? 40 : 80))
			});
		}
		if (length(l_bsss) < 8) {
			push(l_bsss, {
				bssid: vi.bssid,
				ruid: ruid,
				band: b_id,
				is_backhaul: is_bh,
				chan_util_pct: 12,
				ssid: vi.ssid || ''
			});
		}
	}
	for (let c in clients) {
		if (c.conn_type != 'wifi' || !is_valid_mac_colon(c.mac) || !is_valid_mac_colon(c.bssid))
			continue;
		if (length(l_stas) >= 32)
			break;
		const kvf = (c.kv_11k ? 0x01 : 0) | (c.kv_11v ? 0x02 : 0) | (state.cfg.ieee80211r ? 0x04 : 0);
		push(l_stas, {
			mac: c.mac,
			bssid: c.bssid,
			age_sec: +(c.online_sec || 1),
			rssi: +(c.signal ?? -62),
			tx_mbps: +(c.tx_mbps || 144),
			rx_mbps: +(c.rx_mbps || 144),
			wifi_gen: +(c.wifi_gen || 6),
			kv_flags: kvf
		});
	}
	let bmac = '';
	let bband = (state.cfg.backhaul_band == '2g') ? 0 : 1;
	for (let bdev in [ 'zmesh_bsta', 'apclii0', 'apcli0' ]) {
		if (access(`/sys/class/net/${bdev}/address`)) {
			const cand_m = lc(trim(readfile(`/sys/class/net/${bdev}/address`) || ''));
			if (is_valid_mac_colon(cand_m)) {
				bmac = cand_m;
				break;
			}
		}
	}
	state.bsta_mac = bmac;
	state.bsta_band = bband;
	state.local_1905_radios = l_radios;
	state.local_1905_bsss = l_bsss;
	state.local_1905_stas = l_stas;
	if (state.cfg.enabled && state.net_configured) {
		bus_call('zte.mesh.net', 'configure', {
			bsta_mac: bmac,
			bsta_band: bband,
			uplink_speed_mbps: +(state.wired_bh_speed || 1000),
			local_radios: l_radios,
			local_bsss: l_bsss,
			local_stas: l_stas
		});
	}
	return { clients: clients, rrm_own: rrm_own };
}

function apply_rrm_neighbors(all_nr) {
	if (!state.cfg.ieee80211k || type(all_nr) != 'array' || !length(all_nr))
		return;
	state.rrm_neighbors = all_nr;
	for (let name in bus_list()) {
		if (index(name, 'hostapd.') != 0 || name == 'hostapd.zmesh_bh_ap')
			continue;
		const own = bus_call(name, 'rrm_nr_get_own');
		const own_bssid = lc('' + (own?.value?.[0] ?? ''));
		const peer_list = [];
		for (let item in all_nr) {
			if (type(item) == 'array' && length(item) >= 3 && lc('' + item[0]) != own_bssid)
				push(peer_list, item);
		}
		bus_call(name, 'rrm_nr_set', { list: peer_list });
	}
}

function probe_local_gpon_sn() {
	const now = mono_time();
	if (length(state.cached_gpon_sn || '') > 0 && (now - (state.cached_gpon_sn_ts || 0)) < 30)
		return state.cached_gpon_sn;

	let sn = '';
	if (!access('/sys/class/net/pon')) {
		state.cached_gpon_sn = '';
		state.cached_gpon_sn_ts = now;
		return '';
	}
	const ps = readfile('/sys/class/net/pon/device/pon_status') || '';
	const m = match(ps, /xgmac_sn_reg=0x([0-9a-fA-F]{16})/);
	if (m && m[1] != '0000000000000000') {
		const h = m[1];
		let pfx = '';
		let ascii_ok = true;
		for (let i = 0; i < 8; i += 2) {
			const b = hex(substr(h, i, 2));
			if (b >= 0x20 && b <= 0x7e)
				pfx += chr(b);
			else
				ascii_ok = false;
		}
		sn = ascii_ok ? (pfx + uc(substr(h, 8, 8))) : uc(h);
	}
	if (!length(sn)) {
		const uci = cursor();
		if (uci.load('pon')) {
			const pon_en = uci.get('pon', 'main', 'enabled');
			const pon_mode = lc(trim('' + (uci.get('pon', 'main', 'mode') || '')));
			if (pon_en != '0' && index(pon_mode, 'epon') < 0) {
				const raw = trim('' + (uci.get('pon', 'main', 'sn') || uci.get('pon', 'main', 'serial_number') || ''));
				const clean = uc(replace(raw, /[^0-9A-Za-z]/g, ''));
				if (length(clean) >= 8)
					sn = substr(clean, 0, 16);
			}
		}
	}
	state.cached_gpon_sn = sn;
	state.cached_gpon_sn_ts = now;
	return sn;
}

function probe_local_fttr_onus_compact() {
	const st = bus_call('zte.fttr', 'status');
	if (type(st) != 'object' || !st.hw_ready || type(st.onus) != 'array' || !length(st.onus))
		return [];
	const out = [];
	for (let o in st.onus) {
		if (!o || !length('' + (o.sn || '')))
			continue;
		if (length(out) >= 16)
			break;
		const item = {
			onu_id: o.onu_id,
			sn: o.sn,
			online: !!o.online,
			blocked: !!o.blocked,
			state: o.state || 'OFFLINE',
			onu_rx_dbm: o.onu_rx_dbm,
			onu_tx_dbm: o.onu_tx_dbm,
			olt_rx_dbm: o.olt_rx_dbm,
			distance_m: o.distance_m,
			data_gem: o.data_gem,
			uptime_s: +(o.uptime_s || 0)
		};
		if (length(o.alias || ''))
			item.alias = o.alias;
		if (length(o.model || ''))
			item.model = o.model;
		push(out, item);
	}
	return out;
}

function build_self_report() {
	const ov = state.cfg.overrides[state.node_id] || {};
	const tele = collect_local_wireless_telemetry();
	const local_ports = probe_local_eth_ports();
	const local_wired = collect_local_wired_clients();
	const is_ctrl = (state.role == 'controller' || state.role == 'master');
	const w_bh = state.active_wireless_bh_proto || (state.hal.backhaul_proto || '80211s');
	const wired_up = state.wired_bh_active || state.mesh0_blocked;
	let bh = is_ctrl ? 'root' :
		 (wired_up ? (state.wired_bh_type || 'wired') : w_bh);
	const wired_spd = (state.wired_bh_speed > 0) ? state.wired_bh_speed : ((bh == 'fttr') ? 2500 : 1000);
	const lstate = state.has_local_leds ? (state.panel_led_enabled ? 1 : 0) : -1;
	const led_str = state.has_local_leds ? (state.panel_led_enabled ? 'on' : 'off') : 'unknown';
	const local_gpon_sn = probe_local_gpon_sn();
	const local_fttr_onus = (state.role == 'agent') ? probe_local_fttr_onus_compact() : [];
	const tx_mbps = (bh == 'root') ? 0 : ((bh == 'fttr') ? 2488 : ((bh == 'wired') ? wired_spd : 1201));
	const rx_mbps = (bh == 'root') ? 0 : ((bh == 'fttr') ? 1244 : ((bh == 'wired') ? wired_spd : 1201));
	return {
		type: 'report',
		proto: 'zwrt',
		vendor: 'ZWRT',
		node_id: state.node_id,
		role: state.role,
		alias: ov.alias || state.hostname,
		custom_alias: ov.alias || '',
		hostname: state.hostname,
		model: state.model,
		oem_name: state.model,
		fw_ver: state.fw_ver || 'ZWRT',
		ip: state.ip,
		br_mac: state.br_mac,
		al_mac: state.br_mac,
		gpon_sn: local_gpon_sn,
		fttr_onus: local_fttr_onus,
		driver: (state.role == 'master') ? 'ac-wired' : state.hal.name,
		backhaul_type: bh,
		backhaul_port: wired_up ? (state.wired_bh_port || '') : '',
		parent_node_id: is_ctrl ? '' : (state.controller_id || 'master'),
		link_rssi_dbm: (bh != 'root' && bh != 'wired' && bh != 'fttr') ? -58 : null,
		link_tx_mbps: tx_mbps,
		link_rx_mbps: rx_mbps,
		light_state: lstate,
		led_state: led_str,
		ports: local_ports,
		wired_clients: local_wired,
		capabilities: {
			led: state.has_local_leds,
			locate: state.has_local_leds,
			reboot: true,
			radio_cfg: (state.role != 'master'),
			ports: length(local_ports) > 0,
			steer: (state.role != 'master'),
			kick: true,
			firmware_upgrade: true
		},
		tx_status: state.tx_status,
		cfg_ver: state.acked_cfg_ver,
		radios: (state.role == 'master') ? [] : state.hal.probe_radios(),
		clients: tele.clients,
		rrm_own: tele.rrm_own,
		ts: mono_time()
	};
}

function aggregate_cluster_rrm(self_rep) {
	const seen = {};
	const list = [];
	const now = mono_time();
	for (let entry in (self_rep?.rrm_own || [])) {
		const k = lc('' + entry[0]);
		if (!seen[k]) { seen[k] = true; push(list, entry); }
	}
	for (let id, peer in state.peers) {
		if ((now - (peer.last_seen || 0)) > 15 || type(peer.rrm_own) != 'array')
			continue;
		for (let entry in peer.rrm_own) {
			if (type(entry) != 'array' || length(entry) < 3)
				continue;
			const k = lc('' + entry[0]);
			if (!seen[k]) { seen[k] = true; push(list, entry); }
		}
	}
	return list;
}

function htmode_to_tp_bw(ht) {
	const s = trim('' + (ht || ''));
	if (!length(s))
		return -1;
	if (lc(s) == 'auto')
		return 0;
	if (match(s, /20$/))
		return 1;
	if (match(s, /40$/))
		return 2;
	if (match(s, /80$/))
		return 3;
	if (match(s, /160$/))
		return 5;
	return -1;
}

function htmode_to_mhz(ht) {
	const s = trim('' + (ht || ''));
	if (!length(s) || lc(s) == 'auto')
		return 0;
	if (match(s, /160$/))
		return 160;
	if (match(s, /80$/))
		return 80;
	if (match(s, /40$/))
		return 40;
	if (match(s, /20$/))
		return 20;
	return 0;
}

/* Push Policy, Channel/TxPower, MAC ACL & MLO to 1905 nodes */
function sync_i1905_child_overrides(force, only_nid) {
	if (state.role != 'controller' && state.role != 'master')
		return;
	const p1905 = bus_call('zte.mesh.net', 'peers_1905');
	if (type(p1905?.peers) != 'array')
		return;

	const want_deny = (state.cfg.acl_mode == 'deny') ? (state.cfg.acl_macs || []) : [];
	const target_nid = lc('' + (only_nid || ''));

	for (let p in p1905.peers) {
		if ((p.age_sec || 0) > 45 || (!force && (p.uptime_sec || 0) < 15))
			continue;
		const nid = lc('' + p.node_id);
		if (length(target_nid) && nid != target_nid)
			continue;
		if (state.peers[nid])
			continue;
		const enr = state.cfg.enrolled?.[nid];
		const is_enrolled_1905 = (p.wsc_provisioned || p.is_enrolled ||
			(enr != null && enr.proto != 'ext-ap' && enr.proto != 'xiaomi-mimesh'));
		if (!is_enrolled_1905)
			continue;

		const ov = state.cfg.overrides[nid] || {};
		const sig = sprintf('%s|%s|%s|%s|%s|%s|%s|%s|%d|%d|%d|%d|%d|%d|%d|%d|%s|%J',
			ov.band_2g_channel || '', ov.band_2g_htmode || '', ov.band_2g_txpower || '', ov.band_2g_power_level || '',
			ov.band_5g_channel || '', ov.band_5g_htmode || '', ov.band_5g_txpower || '', ov.band_5g_power_level || '',
			state.cfg.mlo_enable ? 1 : 0,
			state.cfg.ieee80211k ? 1 : 0, state.cfg.ieee80211v ? 1 : 0,
			state.cfg.band_steer ? 1 : 0,
			+(state.cfg.roam_rssi_2g || -78), +(state.cfg.roam_rssi_5g || -74),
			state.cfg.roam_force ? 1 : 0, state.cfg.mesh_v2 ? 1 : 0,
			state.cfg.acl_mode || 'disabled',
			want_deny);

		if (!force && state.i1905_radio_pushed[nid] == sig)
			continue;

		const is_tp_peer = !!(p.is_tplink_ez || p.vendor == 'TP-Link');
		if (!length(target_nid)) {
			bus_call('zte.mesh.net', 'i1905_action', {
				cmd: 'policy_cfg',
				dst_mac: p.al_mac
			});
		}

		if (!state.i1905_prev_pwr_ov[nid])
			state.i1905_prev_pwr_ov[nid] = {};
		if (!state.i1905_prev_radio_ov[nid])
			state.i1905_prev_radio_ov[nid] = {};
		for (let b_info in [ { idx: 0, k: 'band_2g' }, { idx: 1, k: 'band_5g' } ]) {
			const ch_raw = '' + (ov[`${b_info.k}_channel`] || '');
			const ch = (ch_raw != '' && ch_raw != 'auto') ? +ch_raw : 0;
			const ht_raw = trim('' + (ov[`${b_info.k}_htmode`] || ''));
			const pwr_num = +(ov[`${b_info.k}_txpower`] || 0);
			const pl = lc(trim('' + (ov[`${b_info.k}_power_level`] || '')));
			const had_prev_pwr = !!state.i1905_prev_pwr_ov[nid][b_info.k];

			if (is_tp_peer) {
				let tp_lv = power_level_to_tp(pl);
				if (tp_lv < 0 && pwr_num > 0)
					tp_lv = (pwr_num >= 21) ? 0 : ((pwr_num >= 15) ? 1 : 2);
				if (tp_lv >= 0) {
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'tp_txpower',
						dst_mac: p.al_mac,
						band: b_info.idx,
						txpower: tp_lv
					});
					state.i1905_prev_pwr_ov[nid][b_info.k] = (length(pl) ? pl : ('' + pwr_num));
				} else if (had_prev_pwr) {
					/* Restore TP-Link default high power when override is cleared */
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'tp_txpower',
						dst_mac: p.al_mac,
						band: b_info.idx,
						txpower: 0
					});
					delete state.i1905_prev_pwr_ov[nid][b_info.k];
				}
				const prev_r = state.i1905_prev_radio_ov[nid][b_info.k] || {};
				let tp_ch = -1;
				if (ch_raw == 'auto')
					tp_ch = 0;
				else if (ch > 0)
					tp_ch = ch;
				else if (prev_r.ch)
					tp_ch = 0;
				let tp_bw = htmode_to_tp_bw(ht_raw);
				if (tp_bw < 0 && prev_r.bw)
					tp_bw = 0;
				if (tp_ch >= 0 || tp_bw >= 0) {
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'tp_radio_cfg',
						dst_mac: p.al_mac,
						band: b_info.idx,
						channel: tp_ch,
						bandwidth: tp_bw
					});
					const next_r = {};
					if (ch > 0)
						next_r.ch = true;
					if (length(ht_raw) > 0 && lc(ht_raw) != 'auto')
						next_r.bw = true;
					if (next_r.ch || next_r.bw)
						state.i1905_prev_radio_ov[nid][b_info.k] = next_r;
					else
						delete state.i1905_prev_radio_ov[nid][b_info.k];
				}
				if (ch > 0) {
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'channel_sel',
						dst_mac: p.al_mac,
						band: b_info.idx,
						channel: ch,
						txpower: 0
					});
				}
			} else {
				const eff_pwr = (pwr_num > 0) ? pwr_num : power_level_to_dbm(pl);
				const prev_r = state.i1905_prev_radio_ov[nid][b_info.k] || {};
				const bw_mhz = htmode_to_mhz(ht_raw);
				const want_auto_ch = (ch_raw == 'auto' || (!length(ch_raw) && !!prev_r.ch));
				const restore_pwr = (eff_pwr <= 0 && had_prev_pwr);
				if (ch > 0 || want_auto_ch || eff_pwr > 0 || restore_pwr) {
					const args = {
						cmd: 'channel_sel',
						dst_mac: p.al_mac,
						band: b_info.idx,
						txpower: (eff_pwr > 0) ? eff_pwr : (restore_pwr ? 20 : 0)
					};
					if (ch > 0)
						args.channel = ch;
					else if (want_auto_ch)
						args.channel = 0;
					if (bw_mhz > 0)
						args.bandwidth = bw_mhz;
					bus_call('zte.mesh.net', 'i1905_action', args);
				}
				if (ch > 0 || bw_mhz > 0)
					state.i1905_prev_radio_ov[nid][b_info.k] = { ch: (ch > 0), bw: (bw_mhz > 0) };
				else
					delete state.i1905_prev_radio_ov[nid][b_info.k];
				if (eff_pwr > 0)
					state.i1905_prev_pwr_ov[nid][b_info.k] = (length(pl) ? pl : ('' + eff_pwr));
				else
					delete state.i1905_prev_pwr_ov[nid][b_info.k];
			}
		}
		if (!length(target_nid)) {
			if (p.is_zte_oem && state.cfg.arch_mode != 'easymesh_std') {
				bus_call('zte.mesh.net', 'i1905_action', {
					cmd: 'zte_mlo',
					dst_mac: p.al_mac,
					mlo: !!state.cfg.mlo_enable
				});
			}

			const prev_blocked = state.i1905_blocked_macs[nid] || {};
			const next_blocked = {};
			for (let sm in want_deny) {
				next_blocked[sm] = true;
				bus_call('zte.mesh.net', 'i1905_action', {
					cmd: 'acl_block',
					dst_mac: p.al_mac,
					sta_mac: sm
				});
			}
			for (let old_sm, _v in prev_blocked) {
				if (!next_blocked[old_sm]) {
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'acl_unblock',
						dst_mac: p.al_mac,
						sta_mac: old_sm
					});
				}
			}
			state.i1905_blocked_macs[nid] = next_blocked;
		}
		state.i1905_radio_pushed[nid] = sig;
	}
}

function ipv4_slash24_prefix(ip) {
	const m = match('' + (ip || ''), /^([0-9]+\.[0-9]+\.[0-9]+)\.[0-9]+$/);
	return m ? m[1] : '';
}

function clean_text_simple(v) {
	const s = trim('' + (v || ''));
	return replace(s, /[[:cntrl:]]/g, '');
}

function read_lan_host_meta(ctrl_ip) {
	const pfx = ipv4_slash24_prefix(ctrl_ip);
	const hosts = {};

	const uci = cursor();
	if (uci.load('dhcp')) {
		uci.foreach('dhcp', 'host', (s) => {
			const nm = clean_text_simple(s.name || '');
			const ip = trim('' + (s.ip || ''));
			const raw_macs = (type(s.mac) == 'array') ? s.mac : [ s.mac ];
			for (let rm in raw_macs) {
				const mac = lc(trim('' + (rm || '')));
				if (!match(mac, /^([0-9a-f]{2}:){5}[0-9a-f]{2}$/))
					continue;
				if (!hosts[mac]) hosts[mac] = {};
				if (length(nm)) hosts[mac].hostname = nm;
				if (length(ip) && (!length(pfx) || ipv4_slash24_prefix(ip) == pfx))
					hosts[mac].ip = ip;
			}
		});
	}

	const leases = readfile('/tmp/dhcp.leases') || '';
	for (let line in split(leases, '\n')) {
		const f = split(trim(line), /\s+/);
		if (length(f) < 4)
			continue;
		const mac = lc(f[1] || '');
		const ip = trim(f[2] || '');
		const hn = trim(f[3] || '');
		if (!match(mac, /^([0-9a-f]{2}:){5}[0-9a-f]{2}$/) || !match(ip, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/))
			continue;
		if (length(pfx) && ipv4_slash24_prefix(ip) != pfx)
			continue;
		if (!hosts[mac]) hosts[mac] = {};
		hosts[mac].ip = ip;
		hosts[mac].leased = true;
		if (length(hn) && hn != '*' && !hosts[mac].hostname)
			hosts[mac].hostname = hn;
	}

	const arp = readfile('/proc/net/arp') || '';
	for (let line in split(arp, '\n')) {
		const f = split(trim(line), /\s+/);
		if (length(f) < 6 || f[0] == 'IP')
			continue;
		const ip = trim(f[0] || '');
		const flags = trim(f[2] || '');
		const mac = lc(f[3] || '');
		const dev = trim(f[5] || '');
		if (flags == '0x0' || (dev != 'br-lan' && index(dev, 'lan') != 0))
			continue;
		if (!match(mac, /^([0-9a-f]{2}:){5}[0-9a-f]{2}$/) || mac == '00:00:00:00:00:00')
			continue;
		if (length(pfx) && ipv4_slash24_prefix(ip) != pfx)
			continue;
		if (!hosts[mac]) hosts[mac] = {};
		if (!hosts[mac].ip)
			hosts[mac].ip = ip;
		hosts[mac].arp_alive = true;
	}
	return hosts;
}

/*
 * Horizontal Cross-OEM NPU Hardware Fast-Path Roam Flush (S2-PRE-10, D4-082):
 * Detects when a client MAC migrates between any two br-lan slave ports (e.g. from
 * TP-Link child router on lan2/zmesh_bh_ap.sta1 to Xiaomi/ZTE child router on lan3)
 * and immediately flushes ZX279133 NPU FDB + hardware flows via ioctl 0x0b.
 */
function check_fdb_horizontal_roam(fdb_info, is_infra_fn) {
	const now = mono_time();
	const peer_ports = {};
	for (let mac, port in (fdb_info?.mac_to_port || {})) {
		if (is_infra_fn && is_infra_fn(mac))
			peer_ports[port] = true;
	}
	for (let mac, port in (fdb_info?.mac_to_port || {})) {
		if (is_infra_fn && is_infra_fn(mac))
			continue;
		const prev = state.fdb_last_port[mac];
		if (prev && prev.port != port) {
			npu_roam_flush(mac, port, false);
			/*
			 * Behind a port that leads to another mesh node the station
			 * is that node's to announce, not ours.
			 */
			if (!peer_ports[port]) {
				const since = state.local_assoc_since[mac];
				broadcast_roam_notify(mac, state.node_id, port,
						      (since != null && state.local_clients[mac] == port) ?
						      ((now - since > 1) ? now - since : 1) : 0);
			}
		}
		state.fdb_last_port[mac] = { port: port, ts: now };
	}
}

function find_matching_bh_sta(mac_lc) {
	if (state.bh_ap_stas[mac_lc])
		return state.bh_ap_stas[mac_lc];
	for (let sm, sinfo in state.bh_ap_stas) {
		if (is_same_device_mac(sm, mac_lc))
			return sinfo;
	}
	return null;
}

function ensure_controller_lan_dhcp() {
	const uci = cursor();
	uci.load('network');
	const lan_proto = trim('' + (uci.get('network', 'lan', 'proto') || ''));
	const lan_gw = trim('' + (uci.get('network', 'lan', 'gateway') || ''));
	if (lan_proto != 'static' || length(lan_gw) > 0)
		return;

	uci.load('dhcp');
	if (!uci.get('dhcp', 'lan'))
		return;
	if (uci.get('dhcp', 'lan', 'ignore') == '1')
		return;
	if (uci.get('dhcp', 'lan', 'dhcpv4') != 'disabled')
		return;

	uci.set('dhcp', 'lan', 'dhcpv4', 'server');
	if (!uci.get('dhcp', 'lan', 'start'))
		uci.set('dhcp', 'lan', 'start', '100');
	if (!uci.get('dhcp', 'lan', 'limit'))
		uci.set('dhcp', 'lan', 'limit', '150');
	if (!uci.get('dhcp', 'lan', 'leasetime'))
		uci.set('dhcp', 'lan', 'leasetime', '12h');
	uci.commit('dhcp');
	system('/etc/init.d/dnsmasq reload >/dev/null 2>&1');
}

function push_config_to_agents() {
	const is_ctrl = (state.role == 'controller' || state.role == 'master');
	sync_transport_config();

	if (!is_ctrl) {
		if (state.role == 'agent' && state.cfg.enabled) {
			if (state.cfg.onboard_state == 'bound' || length(state.cfg.bsta_ssid || '') > 0)
				apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
			else if (state.cfg.onboard_state == 'unconfigured' && state.pair_mode != 'agent_onboard')
				teardown_managed_wireless();
		} else if (!state.cfg.enabled) {
			teardown_managed_wireless();
		}
		return;
	}
	if (!state.cfg.enabled) {
		teardown_managed_wireless();
		return;
	}

	ensure_controller_lan_dhcp();

	state.pending_cfg_ver++;
	state.acked_cfg_ver = state.pending_cfg_ver;
	apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
	sync_transport_config();

	/* Update cfg_hash for 1905-capable enrolled nodes that auto-renew via 0x000A */
	const cur_hash = l2_gen.calc_wifi_cfg_hash(state.cfg);
	const uci = cursor();
	if (uci.load('zte_mesh')) {
		let enr_dirty = false;
		uci.foreach('zte_mesh', 'enrolled', (s) => {
			if (s.proto != 'ext-ap' && s.cfg_hash != cur_hash) {
				uci.set('zte_mesh', s['.name'], 'cfg_hash', cur_hash);
				const nid = sanitize_hex_mac(s.node_id || s.mac || '');
				if (state.cfg.enrolled?.[nid])
					state.cfg.enrolled[nid].cfg_hash = cur_hash;
				enr_dirty = true;
			}
		});
		if (enr_dirty)
			uci.commit('zte_mesh');
	}

	const slim_cfg = {};
	for (let k, v in state.cfg) {
		if (k != 'enrolled')
			slim_cfg[k] = v;
	}
	const msg = sprintf('%J', {
		type: 'cfg_push',
		controller_id: state.node_id,
		ver: state.pending_cfg_ver,
		profile: slim_cfg
	});
	bus_call('zte.mesh.net', 'send', { dst_ip: '239.255.76.15', payload: msg });

	bus_call('zte.mesh.net', 'i1905_action', { cmd: 'renew' });
	sync_i1905_child_overrides(true);
}

function normalize_any_mac_colon(raw) {
	const h = sanitize_hex_mac(raw);
	return (length(h) == 12) ? format_colon_mac(h) : '';
}

function parse_cached_tp_json(nid, slot_key, raw_str) {
	if (!raw_str || !length(raw_str))
		return null;
	if (!state.tp_json_cache[nid])
		state.tp_json_cache[nid] = {};
	const ent = state.tp_json_cache[nid][slot_key];
	if (ent && ent.raw == raw_str)
		return ent.obj;
	let obj = null;
	try { obj = json(raw_str); } catch (e) { obj = null; }
	state.tp_json_cache[nid][slot_key] = { raw: raw_str, obj: obj };
	return obj;
}

function tp_layout_code_to_mbps(code) {
	const c = +(code || 0);
	if (c == 5) return 10000;
	if (c == 4) return 2500;
	if (c == 3) return 1000;
	if (c == 2) return 100;
	if (c == 1) return 10;
	return (c >= 100) ? c : 1000;
}

function tp_nego_rate_to_mbps(val, max_mbps) {
	const s = trim('' + (val ?? ''));
	if (!length(s) || s == '0') return 0;
	const mg = match(s, /^([0-9]+(\.[0-9]+)?)[Gg]/);
	if (mg) return int((+mg[1]) * 1000 + 0.5);
	const mm = match(s, /^([0-9]+)[Mm]/);
	if (mm) return +mm[1];
	const v = +s;
	if (v <= 0) return 0;
	if (v >= 10) return v;
	if (v == 5) return 10000;
	if (v == 4) return 2500;
	if (v == 3) return 1000;
	if (v == 2) return 100;
	if (v == 1) return 10;
	return max_mbps || 1000;
}

function parse_tplink_tpds_peer(nid, p) {
	const out = {
		fw_ver: '',
		hw_ver: '',
		model: '',
		ip: '',
		light_state: null,
		ports: [],
		radio_power: {},
		radio_power_key: {},
		radio_gen: {},
		sta_map: {},
		host_map: {},
		wired_clients: []
	};
	const layout_max = [];
	const dev_obj = parse_cached_tp_json(nid, 'dev', p.tp_dev_json);
	if (type(dev_obj) == 'object') {
		const info = dev_obj?.device_info?.info || dev_obj?.data?.device_info?.info || dev_obj?.info || dev_obj;
		if (type(info) == 'object') {
			out.fw_ver = trim('' + (info.sw_version || info.sw_ver || info.firmware_version || info.soft_ver || info.softVer || ''));
			out.hw_ver = trim('' + (info.hw_version || info.hw_ver || info.hardware_version || info.hardVer || ''));
			out.model = trim('' + (info.device_model || info.model_name || info.modelName || info.device_name || info.product_name || ''));
			out.ip = trim('' + (info.ip || info.lan_ip || ''));
			const lay = trim('' + (info.etherPortLayout || info.ether_port_layout || ''));
			if (length(lay)) {
				for (let part in split(lay, '-'))
					push(layout_max, tp_layout_code_to_mbps(part));
			}
		}
	}

	const led_obj = parse_cached_tp_json(nid, 'led', p.tp_led_json);
	if (type(led_obj) == 'object') {
		const cfg = led_obj?.led?.config || led_obj?.data?.led?.config || led_obj?.config || led_obj;
		if (type(cfg) == 'object') {
			if (cfg.sys_led_enable != null) {
				const sv = lc('' + cfg.sys_led_enable);
				out.light_state = (sv == 'on' || sv == '1' || sv == 'true') ? 1 : 0;
			} else if (cfg.mesh_led_enable != null) {
				const mv = lc('' + cfg.mesh_led_enable);
				out.light_state = (mv == 'on' || mv == '1' || mv == 'true') ? 1 : 0;
			}
		}
	}

	const port_obj = parse_cached_tp_json(nid, 'port', p.tp_port_json);
	if (type(port_obj) == 'object') {
		const pm = port_obj?.port_manage || port_obj?.data?.port_manage || port_obj;
		let dlist = [];
		if (type(pm?.dev_info) == 'array') {
			dlist = pm.dev_info;
		} else if (type(pm?.dev_info) == 'object') {
			for (let _k, dv in pm.dev_info)
				if (type(dv) == 'object') push(dlist, dv);
		} else if (type(pm?.phy_info) == 'array') {
			dlist = [ pm ];
		}
		let phy_arr = null;
		if (length(dlist) > 0 && dlist[0]?.phy_info == null &&
		    (dlist[0]?.phy_port != null || dlist[0]?.nego_rate != null || dlist[0]?.status != null)) {
			/* PH-03b: Direct flat array of port entries in port_manage.dev_info */
			phy_arr = dlist;
		} else {
			let target_dev = null;
			const peer_mac = normalize_any_mac_colon(p.al_mac);
			for (let dv in dlist) {
				const dm = normalize_any_mac_colon(dv?.mac || dv?.dev_mac || dv?.al_mac || '');
				if (length(dm) && (dm == peer_mac || is_same_device_mac(dm, peer_mac))) {
					target_dev = dv;
					break;
				}
			}
			if (!target_dev && length(dlist) == 1)
				target_dev = dlist[0];
			if (type(target_dev?.phy_info) == 'array')
				phy_arr = target_dev.phy_info;
		}
		if (type(phy_arr) == 'array') {
			let idx = 0;
			let has_explicit_uplink = false;
			let up_cnt = 0;
			let only_up_i = -1;
			for (let phy in phy_arr) {
				if (type(phy) != 'object') continue;
				const p_idx = +(phy.phy ?? phy.phy_port ?? phy.index ?? phy.phy_idx ?? phy.port ?? idx);
				const speed_cap = tp_nego_rate_to_mbps(phy.speed, 0);
				const max_m = (speed_cap >= 100) ? speed_cap : (layout_max[idx] || layout_max[p_idx] || 1000);
				const st_s = lc('' + (phy.status ?? phy.link ?? 0));
				const is_up = (st_s == '1' || st_s == 'up' || st_s == 'true');
				const r_val = phy.role ?? phy.port_role ?? 0;
				const r_str = lc('' + r_val);
				const r_num = +r_val;
				const is_up_role = (r_str == 'wan' || r_str == 'uplink' || (r_num >= 6 && r_num <= 9));
				const spd_m = is_up ? tp_nego_rate_to_mbps(phy.nego_rate ?? phy.speed ?? phy.rate, max_m) : 0;
				if (is_up_role) has_explicit_uplink = true;
				if (is_up) {
					up_cnt++;
					only_up_i = length(out.ports);
				}
				idx++;
				push(out.ports, {
					slot: idx,
					ifname: sprintf('port%d', idx),
					label: (max_m >= 2500) ? sprintf('2.5G-%d', idx) : sprintf('LAN%d', idx),
					role: is_up_role ? 'uplink' : 'lan',
					up: is_up,
					speed_mbps: spd_m > 0 ? spd_m : (is_up ? max_m : 0),
					max_speed_mbps: max_m,
					duplex: is_up ? 'full' : 'unknown'
				});
			}
			if (!has_explicit_uplink && up_cnt == 1 && only_up_i >= 0)
				out.ports[only_up_i].role = 'uplink';
		}
	}

	const wlan_obj = parse_cached_tp_json(nid, 'wlan', p.tp_wlan_json);
	if (type(wlan_obj) == 'object') {
		const wl = wlan_obj?.wireless || wlan_obj;
		const h2 = wl?.wlan_host_2g;
		const h5 = wl?.wlan_host_5g;
		if (type(h2) == 'object') {
			const pk = tp_power_level_key(h2.power);
			const pl = tp_power_level_label(h2.power);
			if (length(pk)) out.radio_power_key['2g'] = pk;
			if (length(pl)) out.radio_power['2g'] = pl;
			if (+(h2.mode || 0) >= 9) out.radio_gen['2g'] = 6;
		}
		if (type(h5) == 'object') {
			const pk = tp_power_level_key(h5.power);
			const pl = tp_power_level_label(h5.power);
			if (length(pk)) out.radio_power_key['5g'] = pk;
			if (length(pl)) out.radio_power['5g'] = pl;
			if (+(h5.mode || 0) >= 12) out.radio_gen['5g'] = 7;
			else if (+(h5.mode || 0) >= 9) out.radio_gen['5g'] = 6;
		}
	}
	if (!length(out.ports) && length(layout_max) > 0) {
		for (let i = 0; i < length(layout_max); i++) {
			const mm = layout_max[i];
			push(out.ports, {
				slot: i + 1,
				ifname: sprintf('port%d', i + 1),
				label: (mm >= 2500) ? sprintf('2.5G-%d', i + 1) : sprintf('LAN%d', i + 1),
				role: 'lan',
				up: false,
				speed_mbps: 0,
				max_speed_mbps: mm,
				duplex: 'unknown'
			});
		}
	}

	const parse_tp_rssi_dbm = (obj) => {
		if (type(obj) != 'object')
			return null;
		const rssi_raw = obj.rssi ?? obj.sta_rssi ?? obj.rssi_dbm;
		if (rssi_raw != null && '' + rssi_raw != '') {
			const rv = +rssi_raw;
			if (rv < 0 && rv >= -105)
				return rv;
			if (rv >= 15 && rv <= 105)
				return -rv;
		}
		if (obj.signal != null && '' + obj.signal != '') {
			const sv = +obj.signal;
			if (sv < 0 && sv >= -105)
				return sv;
		}
		return null;
	};

	const sta_obj = parse_cached_tp_json(nid, 'sta', p.tp_sta_json);
	if (type(sta_obj) == 'object') {
		const md = sta_obj?.mapd || sta_obj;
		const ingest_list = (lst, band_s, vrole) => {
			let arr = [];
			if (type(lst) == 'array') arr = lst;
			else if (type(lst) == 'object') {
				for (let _k, sv in lst)
					if (type(sv) == 'object') push(arr, sv);
			}
			for (let s in arr) {
				const cm = normalize_any_mac_colon(s?.mac || s?.sta_mac || s?.addr || '');
				if (!length(cm)) continue;
				out.sta_map[cm] = {
					mac: cm,
					band: band_s,
					vap_role: vrole,
					rssi: parse_tp_rssi_dbm(s),
					tx_mbps: +(s?.tx_rate || s?.tx_mbps || s?.down_rate || 0),
					rx_mbps: +(s?.rx_rate || s?.rx_mbps || s?.up_rate || 0),
					hostname: trim('' + (s?.hostname || s?.name || ''))
				};
			}
		};
		ingest_list(md?.wlan_sta_list_2g, '2.4G', 'main');
		ingest_list(md?.wlan_sta_list_5g, '5G', 'main');
		ingest_list(md?.wlan_sta_list_5g2, '5G', 'main');
		ingest_list(md?.wlan_sta_list_guest, '2.4G', 'guest');
		ingest_list(md?.wlan_sta_list_guest_5g, '5G', 'guest');
	}

	let has_downlink_lan_up = false;
	for (let pt in out.ports) {
		if (pt.role != 'uplink' && pt.up) {
			has_downlink_lan_up = true;
			break;
		}
	}
	const allow_tp_wired_clients = (length(out.ports) == 0) || has_downlink_lan_up;

	const hosts_obj = parse_cached_tp_json(nid, 'hosts', p.tp_hosts_json);
	if (type(hosts_obj) == 'object') {
		const hi = hosts_obj?.hosts_info?.host_info || hosts_obj?.host_info || hosts_obj;
		let harr = [];
		const push_host_entry = (ev) => {
			if (type(ev) != 'object') return;
			if (ev.mac || ev.host_mac) {
				push(harr, ev);
				return;
			}
			for (let _k, sv in ev) {
				if (type(sv) == 'object' && (sv.mac || sv.host_mac))
					push(harr, sv);
			}
		};
		if (type(hi) == 'array') {
			for (let ev in hi) push_host_entry(ev);
		} else if (type(hi) == 'object') {
			for (let _k, hv in hi) push_host_entry(hv);
		}
		const peer_mac = normalize_any_mac_colon(p.al_mac);
		for (let h in harr) {
			const cm = normalize_any_mac_colon(h?.mac || h?.host_mac || '');
			if (!length(cm)) continue;
			if ('' + (h?.is_mesh ?? '0') == '1') continue;
			const hname = clean_text_simple(h?.hostname || h?.name || '');
			let hip = trim('' + (h?.ip || h?.ipaddr || ''));
			if (hip == '0.0.0.0' || hip == '::') hip = '';
			out.host_map[cm] = { hostname: hname, ip: hip };
			const pmac = normalize_any_mac_colon(h?.parent_mac || h?.cap_mac || h?.device_mac || '');
			if (length(pmac) && length(peer_mac) && pmac != peer_mac && !is_same_device_mac(pmac, peer_mac))
				continue;
			const wt = lc('' + (h?.type ?? h?.wire_type ?? h?.conn_type ?? ''));
			const is_wired_host = (wt == '0' || wt == 'wired' || wt == 'ether') && !out.sta_map[cm];
			if (is_wired_host && allow_tp_wired_clients) {
				push(out.wired_clients, {
					mac: cm,
					ip: hip,
					hostname: hname,
					has_parent_mac: length(pmac) > 0,
					conn_type: 'wired',
					band: 'Wired',
					vap_role: 'lan',
					ifname: 'LAN',
					signal: null,
					tx_mbps: 0,
					rx_mbps: 0
				});
			} else if (wt == '1' || wt == 'wireless' || wt == 'wifi') {
				const wm = '' + (h?.wifi_mode ?? '');
				const band_s = (wm == '0') ? '2.4G' : ((wm == '1' || wm == '2') ? '5G' : '');
				const rssi_v = parse_tp_rssi_dbm(h);
				const pm = +(h?.phy_mode || 0);
				const wgen = (pm >= 4 && pm <= 7) ? pm : 0;
				const tx_r = +(h?.tx_rate || h?.tx_mbps || 0);
				const rx_r = +(h?.rx_rate || h?.rx_mbps || 0);
				const prev_s = out.sta_map[cm] || {};
				out.sta_map[cm] = {
					...prev_s,
					mac: cm,
					band: length(band_s) ? band_s : (prev_s.band || ''),
					vap_role: prev_s.vap_role || 'main',
					hostname: length(hname) ? hname : (prev_s.hostname || ''),
					rssi: (rssi_v != null) ? rssi_v : (prev_s.rssi ?? null),
					wifi_gen: (wgen > (prev_s.wifi_gen || 0)) ? wgen : (prev_s.wifi_gen || 0),
					tx_mbps: tx_r > 0 ? tx_r : (prev_s.tx_mbps || 0),
					rx_mbps: rx_r > 0 ? rx_r : (prev_s.rx_mbps || 0)
				};
			}
		}
	}
	return out;
}

function build_1905_eth_ports(p, is_online) {
	const ports = [];
	const wired_if_macs = {};
	for (let ws in (p.wired_stas || [])) {
		if (ws?.local_if_mac)
			wired_if_macs[lc('' + ws.local_if_mac)] = true;
	}
	let idx = 0;
	for (let e in (p.eth_ifs || [])) {
		idx++;
		const em = lc('' + (e.mac || ''));
		const max_m = +(e.speed_mbps || 1000);
		const is_up = is_online && (!!e.is_uplink || !!e.has_1905_neigh || !!wired_if_macs[em]);
		push(ports, {
			slot: idx,
			ifname: sprintf('eth%d', idx - 1),
			label: (max_m >= 2500) ? sprintf('2.5G-%d', idx) : sprintf('LAN%d', idx),
			role: e.is_uplink ? 'uplink' : 'lan',
			up: is_up,
			speed_mbps: is_up ? max_m : 0,
			max_speed_mbps: max_m,
			duplex: is_up ? 'full' : 'unknown'
		});
	}
	return ports;
}

function resolve_acyclic_parents(nodes, root_id) {
	const by_id = {};
	const by_mac = {};
	for (let n in nodes) {
		by_id[n.node_id] = n;
		const m = lc('' + (n.al_mac || n.br_mac || ''));
		if (length(m) == 17)
			by_mac[m] = n;
	}
	/* Infer multi-hop parent from 1905 neighbor list when hops >= 2 */
	for (let n in nodes) {
		if (n.node_id == root_id || n.is_fttr_onu)
			continue;
		if (+(n.hops || 1) >= 2 && type(n.neigh1905) == 'array') {
			for (let nm in n.neigh1905) {
				const lm = lc('' + nm);
				let cand = by_mac[lm];
				if (!cand) {
					for (let pm, pn in by_mac) {
						if (is_same_device_mac(pm, lm)) { cand = pn; break; }
					}
				}
				if (cand && cand.node_id != n.node_id && cand.node_id != root_id &&
				    +(cand.hops || 1) < +(n.hops || 2)) {
					n.parent_node_id = cand.node_id;
					break;
				}
			}
		}
		if (!n.parent_node_id || !by_id[n.parent_node_id] || n.parent_node_id == n.node_id)
			n.parent_node_id = root_id;
	}
	/* Guarantee DAG acyclicity back to root_id */
	const max_depth = length(nodes) + 1;
	for (let n in nodes) {
		if (n.node_id == root_id) {
			n.parent_node_id = '';
			continue;
		}
		let cur = n;
		let steps = 0;
		let ok = false;
		while (cur && steps < max_depth) {
			if (cur.node_id == root_id) { ok = true; break; }
			cur = cur.parent_node_id ? by_id[cur.parent_node_id] : null;
			steps++;
		}
		if (!ok)
			n.parent_node_id = root_id;
	}
}

/* ---------------- Air Survey & 4-Brand Concurrent Pairing Orchestration ---------------- */

function trigger_air_survey() {
	if (!access('/usr/libexec/zte-mesh/zte-mesh-survey.uc') || !access('/usr/bin/ucode'))
		return false;
	state.last_survey_mono = mono_time();
	system('/usr/bin/ucode /usr/libexec/zte-mesh/zte-mesh-survey.uc --run >/dev/null 2>&1 &');
	return true;
}

function consume_air_survey() {
	if (!access(SURVEY_JSON_PATH))
		return [];
	let parsed = null;
	try { parsed = json(readfile(SURVEY_JSON_PATH) || '{}'); } catch (e) { parsed = null; }
	if (type(parsed) != 'object' || type(parsed.candidates) != 'array')
		return [];
	if (type(parsed.bsss) == 'array')
		state.survey_bsss = parsed.bsss;

	if (+(parsed.ts_mono || 0) != state.last_survey_seen_ts) {
		state.last_survey_seen_ts = +(parsed.ts_mono || 0);
		for (let c in parsed.candidates) {
			if (c.candidate_type == 'tplink_easymesh') {
				record_pair_progress(1, 'TP-Link', c.bssid, 'tp_air_wps',
					sprintf('发现 TP-Link 易展无线 WPS 信标 (%s, %ddBm)', c.ssid || c.bssid, +(c.signal || -65)));
			} else if (c.candidate_type == 'zte_easymesh' || c.candidate_type == 'easymesh_std') {
				record_pair_progress(1, c.vendor || 'EasyMesh', c.bssid, 'map_air_wps',
					sprintf('发现 %s EasyMesh 信标 (%s, %ddBm)', c.vendor || '标准', c.ssid || c.bssid, +(c.signal || -65)));
			}
		}
	}

	const sanitized = [];
	for (let c in parsed.candidates) {
		push(sanitized, {
			bssid: c.bssid || '',
			ssid: c.ssid || '',
			band: c.band || '5g',
			channel: +(c.channel || 0),
			freq: +(c.freq || 0),
			signal: +(c.signal || -75),
			vendor: c.vendor || 'Unknown',
			candidate_type: c.candidate_type || '',
			wps_pbc: !!c.wps_pbc
		});
	}
	return sanitized;
}

function assemble_topology_snapshot() {
	const nodes = [ build_self_report() ];
	const seen_ids = {};
	seen_ids[state.node_id] = true;
	const discovered_neighbors = [];
	const rogue_dhcp_alerts = [];
	const seen_disc_mac = {};
	const seen_disc_list = [];
	const is_seen_disc = (m) => {
		if (seen_disc_mac[m])
			return true;
		for (let sm in seen_disc_list) {
			if (is_same_device_mac(sm, m))
				return true;
		}
		return false;
	};
	const mark_seen_disc = (m) => {
		seen_disc_mac[m] = true;
		push(seen_disc_list, m);
	};
	const now = mono_time();

	for (let id, peer in state.peers) {
		const ov = state.cfg.overrides[lc('' + id)] || {};
		peer.online = (now - (peer.last_seen || 0)) <= 15;
		peer.proto = peer.proto || 'zwrt';
		peer.vendor = peer.vendor || 'ZWRT';
		peer.custom_alias = ov.alias || '';
		const def_name = (length(peer.hostname || '') && peer.hostname != 'ZWRT') ?
				 peer.hostname : (peer.model || peer.hostname || id);
		peer.alias = ov.alias || def_name;
		peer.oem_name = peer.oem_name || peer.model || '';
		if (peer.light_state == null) peer.light_state = -1;
		peer.led_state = (peer.light_state == 1) ? 'on' : ((peer.light_state == 0) ? 'off' : 'unknown');
		if (type(peer.ports) != 'array') peer.ports = [];
		peer.capabilities = peer.capabilities || {
			led: (peer.light_state >= 0),
			locate: (peer.light_state >= 0),
			reboot: true,
			radio_cfg: true,
			ports: length(peer.ports) > 0,
			steer: true,
			kick: true,
			firmware_upgrade: (peer.online !== false && length(peer.ip || '') > 0)
		};
		if (peer.capabilities.firmware_upgrade == null)
			peer.capabilities.firmware_upgrade = (peer.online !== false && length(peer.ip || '') > 0);
		/* Create a working shallow copy of peer wireless + non-uplink wired clients */
		const merged_clis = [];
		const p_seen = {};
		for (let wc in (peer.clients || [])) {
			if (wc?.conn_type == 'wired' && type(peer.wired_clients) == 'array')
				continue;
			const m = lc('' + (wc?.mac || ''));
			if (!length(m) || p_seen[m]) continue;
			p_seen[m] = true;
			push(merged_clis, { ...wc, mac: m, conn_type: wc.conn_type || 'wifi' });
		}
		for (let lc_item in (peer.wired_clients || [])) {
			const m = lc('' + (lc_item?.mac || ''));
			if (!length(m) || p_seen[m]) continue;
			p_seen[m] = true;
			push(merged_clis, { ...lc_item, mac: m, conn_type: 'wired', band: 'Wired' });
		}
		push(nodes, { ...peer, clients: peer.online ? merged_clis : [] });
		seen_ids[lc('' + id)] = true;
	}

	const ctrl_pfx = ipv4_slash24_prefix(state.controller_ip || state.ip);
	const lan_meta = read_lan_host_meta(state.controller_ip || state.ip);
	const fdb_info = read_bridge_fdb_info();
	const p1905 = bus_call('zte.mesh.net', 'peers_1905');
	const plldp = bus_call('zte.mesh.net', 'peers_lldp');
	const poem  = bus_call('zte.mesh.net', 'peers_oem') || {};
	const lldp_list = (type(plldp?.neighbors) == 'array') ? plldp.neighbors : [];
	if (!state.peer_port_cache)
		state.peer_port_cache = {};
	if (!length(state.survey_bsss) && access(SURVEY_JSON_PATH))
		consume_air_survey();

	const find_lldp_match = (mac_lc) => {
		for (let ln in lldp_list) {
			const cm = lc('' + (ln.chassis_mac || ''));
			if (cm == mac_lc || is_same_device_mac(cm, mac_lc))
				return ln;
		}
		return null;
	};

	const mesh_base_macs = [];
	const mesh_exact_macs = {};
	const add_mesh_mac = (m) => {
		const lm = lc(trim('' + (m || '')));
		if (match(lm, /^([0-9a-f]{2}:){5}[0-9a-f]{2}$/)) {
			mesh_exact_macs[lm] = true;
			push(mesh_base_macs, lm);
		}
	};
	add_mesh_mac(state.br_mac);
	for (let id, peer in state.peers)
		add_mesh_mac(peer.br_mac || peer.al_mac);
	for (let id, enr in (state.cfg.enrolled || {}))
		add_mesh_mac(enr.mac);
	for (let bm, _bi in state.bh_ap_stas)
		add_mesh_mac(bm);

	if (type(p1905?.peers) == 'array') {
		for (let p in p1905.peers) {
			/* Only treat enrolled or ZWRT 1905 peers as mesh infra; un-paired wired APs remain regular LAN / discovered neighbors */
			const nid_p = lc('' + (p.node_id || ''));
			const enr_p = state.cfg.enrolled?.[nid_p];
			if (!p.is_enrolled && !p.wsc_provisioned && !p.is_zwrt && !enr_p)
				continue;
			add_mesh_mac(p.al_mac);
			for (let bm in (p.bssids || []))
				mesh_exact_macs[lc('' + bm)] = true;
			for (let ei in (p.eth_ifs || []))
				if (ei?.mac) mesh_exact_macs[lc('' + ei.mac)] = true;
		}
	}

	const is_mesh_infra_mac = (m) => {
		const lm = lc('' + (m || ''));
		if (mesh_exact_macs[lm]) return true;
		for (let bm in mesh_base_macs) {
			if (is_same_device_mac(lm, bm))
				return true;
		}
		return false;
	};

	/* Strip any infra MACs that could have appeared on ZWRT agent FDB */
	for (let n in nodes) {
		if (n.node_id == state.node_id) continue;
		const clean_c = [];
		for (let c in (n.clients || [])) {
			if (!is_mesh_infra_mac(c.mac))
				push(clean_c, c);
		}
		n.clients = clean_c;
	}

	/* Check & trigger horizontal cross-OEM hardware NPU 0x0b roam-flush (S2-PRE-10) */
	if (state.cfg.enabled)
		check_fdb_horizontal_roam(fdb_info, is_mesh_infra_mac);

	const resolve_fdb_port_any = (mac_lc) => {
		if (fdb_info.mac_to_port[mac_lc])
			return fdb_info.mac_to_port[mac_lc];
		for (let fm, fp in fdb_info.mac_to_port) {
			if (is_same_device_mac(fm, mac_lc))
				return fp;
		}
		return '';
	};

	const wired_cli_conflicts_ctrl_fdb = (cm, bh_port, is_wds) => {
		const wfp = fdb_info.mac_to_port[cm] || '';
		if (!length(wfp))
			return false;
		if (is_wds)
			return !is_wireless_bridge_port(wfp);
		if (length(bh_port) && bh_port != 'br-lan')
			return wfp != bh_port;
		return false;
	};

	const resolve_wired_port_speed = (mac_lc, rx_ifname) => {
		let port = resolve_fdb_port_any(mac_lc);
		if (!length(port) && length(rx_ifname) && rx_ifname != 'br-lan' && fdb_info.port_speed[rx_ifname])
			port = rx_ifname;
		if (!length(port) && state.peer_port_cache[mac_lc]?.port)
			port = state.peer_port_cache[mac_lc].port;
		let spd = 0;
		if (length(port) && fdb_info.port_speed[port]?.speed > 0)
			spd = fdb_info.port_speed[port].speed;
		else if (length(port)) {
			const raw_s = trim(readfile(`/sys/class/net/${port}/speed`) || '');
			if (length(raw_s) && +raw_s > 0)
				spd = +raw_s;
		}
		if (spd <= 0 && state.peer_port_cache[mac_lc]?.speed > 0)
			spd = state.peer_port_cache[mac_lc].speed;
		if (length(port)) {
			state.peer_port_cache[mac_lc] = {
				port: port,
				speed: spd > 0 ? spd : (state.peer_port_cache[mac_lc]?.speed || 0)
			};
		}
		return { port: port, speed: spd > 0 ? spd : 1000 };
	};

	const resolve_lan_meta_any = (mac_lc) => {
		if (lan_meta[mac_lc])
			return lan_meta[mac_lc];
		for (let lm, linfo in lan_meta) {
			if (is_same_device_mac(lm, mac_lc))
				return linfo;
		}
		return null;
	};

	const port_node_count = {};
	for (let n in nodes) {
		let agent_bh_port = '';
		let agent_is_wds = false;
		if (n.role == 'agent') {
			const pmac = lc('' + (n.br_mac || n.al_mac || ''));
			const ps = resolve_wired_port_speed(pmac, n.rx_ifname || '');
			if (length(ps.port) && !is_wireless_bridge_port(ps.port)) {
				const peer_self_spd = +(n.link_tx_mbps || 0);
				if (ps.port == 'fttr0') {
					n.backhaul_type = 'fttr';
					n.backhaul_port = ps.port;
					n.host_port_mbps = 2500;
					n.link_rssi_dbm = null;
					n.link_tx_mbps = 2488;
					n.link_rx_mbps = 1244;
					n.peer_reported_wired_mbps = (peer_self_spd > 0) ? peer_self_spd : 2488;
				} else {
					n.backhaul_type = 'wired';
					n.backhaul_port = ps.port;
					n.host_port_mbps = ps.speed;
					n.link_rssi_dbm = null;
					n.link_tx_mbps = (peer_self_spd > 0 && peer_self_spd < ps.speed) ? peer_self_spd : ps.speed;
					n.link_rx_mbps = n.link_tx_mbps;
					n.peer_reported_wired_mbps = (peer_self_spd > 0) ? peer_self_spd : 0;
				}
				port_node_count[ps.port] = (port_node_count[ps.port] || 0) + 1;
			}
			agent_bh_port = n.backhaul_port || ps.port || '';
			agent_is_wds = (n.backhaul_type == 'wds') ||
				       (length(agent_bh_port) > 0 && is_wireless_bridge_port(agent_bh_port));
		}
		const kept_clis = [];
		for (let c in (n.clients || [])) {
			const cm = lc('' + (c.mac || ''));
			const hm = lan_meta[cm];
			if (hm?.ip && !c.ip) c.ip = hm.ip;
			if (hm?.hostname && !c.hostname) c.hostname = hm.hostname;
			if (!c.conn_type) c.conn_type = 'wifi';
			if (n.role == 'agent' && c.conn_type == 'wired' &&
			    wired_cli_conflicts_ctrl_fdb(cm, agent_bh_port, agent_is_wds))
				continue;
			push(kept_clis, c);
		}
		n.clients = kept_clis;
	}

	const objs = bus_list();
	const ext_roamer = ('usteer' in objs) || ('dawn' in objs);
	let root_steer_bssid = '';
	if (length(nodes[0]?.rrm_own || []) > 0)
		root_steer_bssid = '' + (nodes[0].rrm_own[0]?.[0] || '');

	if (type(p1905?.peers) == 'array') {
		for (let p in p1905.peers) {
			const nid = lc('' + (p.node_id || ''));
			if (!length(nid) || seen_ids[nid])
				continue;
			const ov = state.cfg.overrides[nid] || {};
			const enr = state.cfg.enrolled?.[nid];
			const mac_lc = lc('' + (p.al_mac || ''));
			const lldp_m = find_lldp_match(mac_lc);
			const hm_any = resolve_lan_meta_any(mac_lc);
			const fdb_p = resolve_fdb_port_any(mac_lc);
			const is_online = (+(p.age_sec ?? 9999) <= 45);
			const is_tplink = !!(p.is_tplink_ez || p.vendor == 'TP-Link' || enr?.vendor == 'TP-Link');
			const tp_info = is_tplink ? parse_tplink_tpds_peer(nid, p) : null;
			const lease_ip = hm_any?.ip || tp_info?.ip || lldp_m?.ip || '';
			const raw_ip = trim('' + (p.ip || ''));
			const raw_in_lan = length(ctrl_pfx) ? (ipv4_slash24_prefix(raw_ip) == ctrl_pfx) : length(raw_ip) > 0;
			const resolved_ip = raw_in_lan ? raw_ip : (length(lease_ip) ? lease_ip : (length(raw_ip) ? raw_ip : 'L2-1905'));

			const is_enrolled_1905 = (p.wsc_provisioned || p.is_enrolled ||
						  (enr != null && enr.proto != 'ext-ap' && enr.proto != 'xiaomi-mimesh'));
			if (!p.is_zwrt && is_enrolled_1905) {
				const eff_rx_if = (length(p.rx_ifname || '') && p.rx_ifname != 'br-lan') ?
						  p.rx_ifname : (lldp_m?.rx_ifname || p.rx_ifname || 'br-lan');
				const ps = resolve_wired_port_speed(mac_lc, eff_rx_if);
				const bh_sta = find_matching_bh_sta(mac_lc);
				const is_wds_bh = (bh_sta != null) ||
						  (length(ps.port) > 0 && is_wireless_bridge_port(ps.port)) ||
						  is_wireless_bridge_port(eff_rx_if);

				const bss_map = {};
				for (let bd in (p.bss_detail || [])) {
					if (bd?.bssid)
						bss_map[lc('' + bd.bssid)] = bd;
				}
				const sta_detail_map = {};
				for (let sd in (p.stas || [])) {
					if (sd?.mac)
						sta_detail_map[lc('' + sd.mac)] = sd;
				}
				const sta_m_map = {};
				for (let sm_ent in (p.sta_metrics || [])) {
					if (sm_ent?.mac)
						sta_m_map[lc('' + sm_ent.mac)] = sm_ent;
				}

				const raw_sta_macs = [ ...(p.clients || []) ];
				if (tp_info) {
					for (let tm, _tv in tp_info.sta_map)
						push(raw_sta_macs, tm);
				}

				const clis = [];
				const seen_cli = {};
				for (let sm in raw_sta_macs) {
					const cm = lc('' + sm);
					if (!length(cm) || seen_cli[cm] || is_mesh_infra_mac(cm))
						continue;
					seen_cli[cm] = true;
					const hm = lan_meta[cm] || {};
					const tp_h = tp_info?.host_map?.[cm] || {};
					const tp_s = tp_info?.sta_map?.[cm];
					const sdet = sta_detail_map[cm];
					const met = sta_m_map[cm];
					const bssid_s = lc('' + (sdet?.bssid || ''));
					const bdet = (length(bssid_s) && bssid_s != '00:00:00:00:00:00') ? bss_map[bssid_s] : null;

					let band_lbl = tp_s?.band || '';
					if (!length(band_lbl)) {
						const bcode = sdet?.band ?? bdet?.band ?? 255;
						if (bcode == 0) band_lbl = '2.4G';
						else if (bcode == 1) band_lbl = '5G';
						else if (bcode == 2) band_lbl = '6G';
					}
					const ssid_s = bdet?.ssid || '';
					let vrole = tp_s?.vap_role || 'main';
					if (vrole == 'main' && length(ssid_s)) {
						if (state.cfg.guest_enabled && ssid_s == state.cfg.guest_ssid) vrole = 'guest';
						else if (state.cfg.iot_enabled && ssid_s == state.cfg.iot_ssid) vrole = 'iot';
					}

					let sig_val = null;
					if (tp_s?.rssi != null && tp_s.rssi < 0 && tp_s.rssi >= -105)
						sig_val = +tp_s.rssi;
					else if (sdet && sdet.rssi != null && sdet.rssi != 0)
						sig_val = (sdet.rssi > 127) ? (sdet.rssi - 4294967296) : +sdet.rssi;
					else if (met && met.rssi != null && met.rssi != 0)
						sig_val = (met.rssi > 127) ? (met.rssi - 4294967296) : +met.rssi;

					const wgen_1905 = +(sdet?.wifi_gen || 0);
					const wgen_tp = +(tp_s?.wifi_gen || 0);
					const wgen = (wgen_tp >= 4 && wgen_tp <= 7 && wgen_tp > wgen_1905) ? wgen_tp : wgen_1905;
					const kvf = +(sdet?.kv_flags || 0);

					/* Trigger NPU flush if STA migrated from another Mesh node onto this 1905 peer */
					const prev_own = state.client_owner[cm];
					/* an age of 1 is also what a peer sends when it has none */
					const sta_age = (+(sdet?.age_sec || 0) > 1) ? +sdet.age_sec : 0;
					const sta_here = is_online && !peer_claim_outdated(cm, sta_age);
					if (sta_here && ((prev_own && prev_own.node_id != nid) || state.local_clients[cm])) {
						delete state.local_clients[cm];
						npu_roam_flush(cm, ps.port || 'br-lan', false);
					}
					if (sta_here)
						state.client_owner[cm] = { node_id: nid, ifname: ps.port || '1905', ts: now,
									   since: sta_age ? now - sta_age : null };

					/* Gentle 1905 Multi-AP Steering (0x8014, S2-PRE-15): exempt pinned clients */
					const pin_c = state.cfg.client_pins?.[cm];
					const pin_c_exempt = !!(pin_c && ((length(pin_c.node_id) && pin_c.node_id == nid) || length(pin_c.band)));
					if (is_online && !ext_roamer && !pin_c_exempt && state.cfg.ieee80211v && state.cfg.band_steer &&
					    sig_val != null && sig_val < (state.cfg.roam_rssi_5g - 4) &&
					    (now - (state.btm_cooldown[cm] || -90)) >= 45) {
						let tgt_bssid = is_valid_mac_colon(root_steer_bssid) ? root_steer_bssid : '';
						let tgt_ch = +(state.cfg.backhaul_channel || 36);
						if (!length(tgt_bssid) && band_lbl == '5G' && type(p.bss_detail) == 'array') {
							for (let bd in p.bss_detail) {
								const bdm = lc('' + (bd.bssid || ''));
								if (bd.band == 0 && length(bdm) && bdm != bssid_s &&
								    (!length(ssid_s) || bd.ssid == ssid_s)) {
									tgt_bssid = bdm;
									tgt_ch = 1;
									for (let pr_s in (p.radios || [])) {
										if (pr_s.band == 0 && +(pr_s.channel || 0) > 0) {
											tgt_ch = +pr_s.channel;
											break;
										}
									}
									break;
								}
							}
						}
						if (length(tgt_bssid) && tgt_bssid != bssid_s) {
							state.btm_cooldown[cm] = now;
							bus_call('zte.mesh.net', 'i1905_action', {
								cmd: 'steer',
								dst_mac: p.al_mac,
								cur_bssid: (bssid_s != '00:00:00:00:00:00') ? bssid_s : '',
								sta_mac: cm,
								target_bssid: tgt_bssid,
								channel: tgt_ch
							});
						}
					}

					push(clis, {
						mac: cm,
						ip: hm.ip || tp_h.ip || '',
						hostname: hm.hostname || tp_h.hostname || tp_s?.hostname || '',
						bssid: (bssid_s != '00:00:00:00:00:00') ? bssid_s : '',
						ssid: ssid_s,
						vap_role: vrole,
						conn_type: 'wifi',
						band: band_lbl,
						wifi_gen: (wgen >= 4 && wgen <= 7) ? wgen : 0,
						kv_11k: !!(kvf & 1),
						kv_11v: !!(kvf & 2),
						online_sec: +(sdet?.age_sec || 0),
						ifname: length(band_lbl) ? `Wi-Fi (${band_lbl})` : 'Wi-Fi',
						signal: sig_val,
						tx_mbps: +(sdet?.tx_mbps || met?.tx_mbps || tp_s?.tx_mbps || 0),
						rx_mbps: +(sdet?.rx_mbps || met?.rx_mbps || tp_s?.rx_mbps || 0)
					});
				}

				/* Verified non-uplink wired clients on child router (DEF-06: TPDS hosts_info or 1905 wired_stas) */
				if (tp_info && length(tp_info.wired_clients) > 0) {
					for (let wc in tp_info.wired_clients) {
						const cm = wc.mac;
						if (seen_cli[cm] || is_mesh_infra_mac(cm)) continue;
						/* Always cross-verify controller exact FDB port even when TPDS stamps parent_mac */
						if (wired_cli_conflicts_ctrl_fdb(cm, ps.port, is_wds_bh)) continue;
						seen_cli[cm] = true;
						const hm = lan_meta[cm] || {};
						push(clis, {
							...wc,
							ip: hm.ip || wc.ip || '',
							hostname: hm.hostname || wc.hostname || ''
						});
					}
				} else if (type(p.wired_stas) == 'array') {
					for (let ws in p.wired_stas) {
						const cm = lc('' + (ws?.mac || ''));
						if (!length(cm) || seen_cli[cm] || is_mesh_infra_mac(cm)) continue;
						if (wired_cli_conflicts_ctrl_fdb(cm, ps.port, is_wds_bh)) continue;
						seen_cli[cm] = true;
						const hm = lan_meta[cm] || {};
						push(clis, {
							mac: cm,
							ip: hm.ip || '',
							hostname: hm.hostname || '',
							conn_type: 'wired',
							band: 'Wired',
							vap_role: 'lan',
							ifname: 'LAN',
							signal: null,
							tx_mbps: 0,
							rx_mbps: 0
						});
					}
				}

				let lstate = (p.light_state == 2) ? 1 : (p.light_state == 1 ? 0 : -1);
				if (tp_info?.light_state != null)
					lstate = tp_info.light_state;
				const led_str = (lstate == 1) ? 'on' : ((lstate == 0) ? 'off' : 'unknown');
				const node_ports = [];
				for (let pt in ((tp_info && length(tp_info.ports) > 0) ? tp_info.ports : build_1905_eth_ports(p, is_online))) {
					push(node_ports, is_online ? pt : { ...pt, up: false, speed_mbps: 0, duplex: 'unknown' });
				}

				const live_ch = {};
				const live_pwr = {};
				const live_bw = {};
				const live_gen = {};
				for (let pr in (p.radios || [])) {
					const bk = (pr.band == 0) ? '2g' : ((pr.band == 2) ? '6g' : '5g');
					if (+(pr.channel || 0) > 0)
						live_ch[bk] = '' + pr.channel;
					if (+(pr.txpower || 0) > 0)
						live_pwr[bk] = +pr.txpower;
					const g1 = +(pr.wifi_gen || 0);
					const g2 = +(tp_info?.radio_gen?.[bk] || 0);
					const rgen = (g1 > g2) ? g1 : g2;
					if (rgen > 0)
						live_gen[bk] = rgen;
					if (+(pr.bw_mhz || 0) > 0) {
						const pfx = (rgen >= 7) ? 'EHT' : ((rgen == 6 || rgen == 0) ? 'HE' : ((rgen == 5) ? 'VHT' : 'HT'));
						live_bw[bk] = `${pfx}${pr.bw_mhz}`;
					}
				}
				const chan_util = {};
				let max_chan_util = 0;
				for (let bd in (p.bss_detail || [])) {
					const bk = (bd.band == 0) ? '2g' : ((bd.band == 2) ? '6g' : '5g');
					const cu = +(bd.chan_util_pct || 0);
					if (cu > 0) {
						chan_util[bk] = cu;
						if (cu > max_chan_util) max_chan_util = cu;
					}
				}

				const proto_tag = p.is_zte_oem ? 'zte-1905' : (is_tplink ? 'tplink-easymesh' : 'easymesh');
				const host_is_fwver = match(p.hostname || '', /^V[0-9]+\.[0-9]/);
				const pname = trim('' + (p.product_name || ''));
				let mname = trim('' + (tp_info?.model || p.model || ''));
				if ((!length(mname) || mname == 'IEEE 1905.1 Device') && length(lldp_m?.sys_name || ''))
					mname = lldp_m.sys_name;
				if ((!length(mname) || mname == 'IEEE 1905.1 Device') && length(enr?.model || ''))
					mname = enr.model;
				const fw_str = trim('' + (tp_info?.fw_ver || p.fw_ver || (host_is_fwver ? p.hostname : '')));

				const fallback_label = p.is_zte_oem ? 'ZTE 原厂 Mesh 子路由' :
						       (is_tplink ? 'TP-Link 易展子路由' : 'EasyMesh 子路由');
				const oem_name = (length(pname) && length(mname) && pname != mname) ? `${pname} (${mname})` :
						 (length(pname) ? pname : (length(mname) && mname != 'IEEE 1905.1 Device' ? mname : fallback_label));
				const def_alias = length(pname) ? pname :
						  ((length(mname) && mname != 'IEEE 1905.1 Device') ? mname :
						  ((!host_is_fwver && length(p.hostname || '')) ? p.hostname :
						  (hm_any?.hostname || fallback_label)));
				const bh_type = (eff_rx_if == 'fttr0' || ps.port == 'fttr0') ? 'fttr' :
						(is_wds_bh ? 'wds' : 'wired');
				const can_ctrl_tp = !!(is_tplink && p.tp_pw_ready);
				const can_ctrl_zte = !!p.is_zte_oem;
				const node_obj = {
					node_id: nid,
					al_mac: p.al_mac,
					br_mac: p.al_mac,
					proto: proto_tag,
					role: 'agent',
					online: is_online,
					hops: +(p.hops || 1),
					neigh1905: (type(p.neigh1905) == 'array') ? p.neigh1905 : [],
					alias: ov.alias || def_alias,
					custom_alias: ov.alias || '',
					hostname: p.hostname || lldp_m?.sys_name || hm_any?.hostname || p.al_mac,
					model: (length(mname) && mname != 'IEEE 1905.1 Device') ? mname : fallback_label,
					product_name: pname,
					oem_name: oem_name,
					fw_ver: fw_str,
					hw_ver: trim('' + (tp_info?.hw_ver || p.hw_ver || '')),
					vendor: is_tplink ? 'TP-Link' : p.vendor,
					ip: resolved_ip,
					rx_ifname: eff_rx_if,
					backhaul_port: is_wds_bh ? 'zmesh_bh_ap' : (ps.port || ''),
					driver: proto_tag,
					backhaul_type: bh_type,
					parent_node_id: state.node_id,
					host_port_mbps: (is_online && !is_wds_bh) ? ps.speed : 0,
					link_rssi_dbm: (is_online && is_wds_bh) ? (bh_sta?.signal ?? -58) : null,
					link_tx_mbps: is_online ? (is_wds_bh ? (bh_sta?.tx_mbps || 1201) : ps.speed) : 0,
					link_rx_mbps: is_online ? (is_wds_bh ? (bh_sta?.rx_mbps || 1201) : ps.speed) : 0,
					light_state: lstate,
					led_state: led_str,
					chan_util_pct: max_chan_util > 0 ? max_chan_util : null,
					ports: node_ports,
					bss_detail: (type(p.bss_detail) == 'array') ? p.bss_detail : [],
					capabilities: {
						led: can_ctrl_tp || can_ctrl_zte,
						locate: false,
						reboot: can_ctrl_tp || can_ctrl_zte,
						radio_cfg: true,
						ports: length(node_ports) > 0,
						steer: true,
						kick: true,
						firmware_upgrade: !!(is_tplink && is_online && length(resolved_ip) > 0)
					},
					wsc_stage: +(p.wsc_stage || 0),
					tx_status: !is_online ? 'offline' : ((p.wsc_provisioned || p.tp_pw_ready) ? 'synced' : 'discovered'),
					radios: (p.wsc_provisioned || p.tp_pw_ready || length(p.radios || []) > 0) ? [
						{
							section: 'radio2g', driver: proto_tag, band: '2g', subband: '2g',
							channel: live_ch['2g'] || ov.band_2g_channel || 'auto',
							htmode: live_bw['2g'] || 'HE40',
							txpower: live_pwr['2g'] || (p.is_tplink_ez ? 0 : +(ov.band_2g_txpower || 0)),
							power_level: tp_info?.radio_power_key?.['2g'] || ov.band_2g_power_level || '',
							txpower_label: (live_pwr['2g'] || (!p.is_tplink_ez && +(ov.band_2g_txpower || 0))) ? '' : (tp_info?.radio_power?.['2g'] || tp_power_level_label(ov.band_2g_power_level) || '自动功率'),
							chan_util_pct: chan_util['2g'] || 0, disabled: false,
							supported_channels: [ 'auto', '1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13' ],
							supported_htmodes: (p.is_tplink_ez || p.is_zte_oem) ?
								[ 'auto', 'HE40', 'HE20' ] :
								[ 'HE40', 'HT40', 'HE20', 'HT20' ]
						},
						{
							section: 'radio5g', driver: proto_tag, band: '5g', subband: '5g',
							channel: live_ch['5g'] || ov.band_5g_channel || 'auto',
							htmode: live_bw['5g'] || ((live_gen['5g'] || 0) >= 7 ? 'EHT160' : 'HE160'),
							txpower: live_pwr['5g'] || (p.is_tplink_ez ? 0 : +(ov.band_5g_txpower || 0)),
							power_level: tp_info?.radio_power_key?.['5g'] || ov.band_5g_power_level || '',
							txpower_label: (live_pwr['5g'] || (!p.is_tplink_ez && +(ov.band_5g_txpower || 0))) ? '' : (tp_info?.radio_power?.['5g'] || tp_power_level_label(ov.band_5g_power_level) || '自动功率'),
							chan_util_pct: chan_util['5g'] || 0, disabled: false,
							supported_channels: (p.is_tplink_ez || p.is_zte_oem) ?
								[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '149', '153', '157', '161', '165' ] :
								[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ],
							supported_htmodes: (p.is_tplink_ez || p.is_zte_oem) ?
								(((live_gen['5g'] || 0) >= 7) ? [ 'auto', 'EHT160', 'HE160', 'HE80', 'HE40', 'HE20' ] : [ 'auto', 'HE160', 'HE80', 'HE40', 'HE20' ]) :
								(((live_gen['5g'] || 0) >= 7) ? [ 'EHT160', 'HE160', 'HE80', 'HE40', 'HE20' ] : [ 'HE160', 'HE80', 'HE40', 'HE20' ])
						}
					] : [],
					clients: is_online ? clis : []
				};
				if (is_online && length(ps.port) && !is_wds_bh)
					port_node_count[ps.port] = (port_node_count[ps.port] || 0) + 1;
				push(nodes, node_obj);
				seen_ids[nid] = true;
			} else if (is_online && enr == null && !is_seen_disc(mac_lc)) {
				mark_seen_disc(mac_lc);
				const disc_port = resolve_fdb_port_any(mac_lc) ||
						  ((length(lldp_m?.rx_ifname || '') && lldp_m.rx_ifname != 'br-lan') ? lldp_m.rx_ifname : '') ||
						  p.rx_ifname || 'br-lan';
				const is_tp_disc = (p.vendor == 'TP-Link');
				const disc_hint = is_tp_disc ?
					'检测到未配对的 TP-Link 路由器 / 有线中继：可继续作为普通 AP 使用；如需识别其 Wi-Fi 终端与统一漫游，请重置后开启配对并按机身“易展”键直连，或点右侧“纳入拓扑”仅作 L2 节点展示' :
					(p.is_zte_oem ?
						'检测到未配对的中兴原厂 Mesh 路由器：可开启配对后按机身 Mesh/WPS 键直连，或点右侧“纳入拓扑”' :
						'检测到未配对的 IEEE 1905.1 路由器 / 有线中继：可开启配对后按 WPS/Mesh 键直连，或点右侧“纳入拓扑”');
				push(discovered_neighbors, {
					al_mac: p.al_mac,
					vendor: p.vendor,
					proto: '1905',
					rx_ifname: disc_port,
					model: (length(lldp_m?.sys_name || '') && (!length(p.model || '') || p.model == 'IEEE 1905.1 Device')) ? lldp_m.sys_name : p.model,
					ip: resolved_ip != 'L2-1905' ? resolved_ip : p.ip,
					age_sec: p.age_sec,
					hint: disc_hint
				});
			}
		}
	}

	/* Synthesize offline/reconnecting enrolled nodes (ext-ap, tplink-easymesh, zte-1905, easymesh) so they never vanish across sysupgrade */
	for (let nid, enr in (state.cfg.enrolled || {})) {
		if (seen_ids[nid])
			continue;
		const is_ext_l2 = (enr.proto in [ 'ext-ap', 'xiaomi-mimesh' ]);
		const mac_lc = lc('' + (enr.mac || format_colon_mac(nid)));
		const ov = state.cfg.overrides[nid] || {};
		const lldp_m = find_lldp_match(mac_lc);
		const hm = resolve_lan_meta_any(mac_lc);
		const bh_sta = find_matching_bh_sta(mac_lc);
		const fdb_port = resolve_fdb_port_any(mac_lc);
		const ps = resolve_wired_port_speed(mac_lc, lldp_m?.rx_ifname || '');
		const is_wds_bh = (bh_sta != null) || (length(fdb_port) > 0 && is_wireless_bridge_port(fdb_port));
		const is_online = is_ext_l2 ?
				  ((bh_sta != null) || (lldp_m != null && (lldp_m.age_sec || 0) <= 120) ||
				   (hm?.arp_alive === true) || (length(fdb_port) > 0)) : false;
		const vnd_str = enr.vendor || l2_gen.classify_oui(mac_lc) || 'OEM';
		const mname = (is_ext_l2 ? (lldp_m?.sys_name || enr.model || hm?.hostname) : (enr.model || lldp_m?.sys_name || hm?.hostname)) ||
			      (vnd_str + (is_ext_l2 ? ' 通用 L2 节点' : ' Mesh 节点'));
		const lldp_spd = +(lldp_m?.speed_mbps || 0);
		const eff_spd = lldp_spd > 0 ? lldp_spd : ps.speed;
		const ext_radios = [];
		if (is_ext_l2) {
			const seen_eb = {};
			for (let sb in (state.survey_bsss || [])) {
				if (is_same_device_mac(sb?.bssid || '', mac_lc) && !seen_eb[sb.band]) {
					seen_eb[sb.band] = true;
					push(ext_radios, {
						section: `radio_${sb.band}`,
						driver: 'ext-ap',
						band: sb.band,
						subband: sb.band,
						channel: sb.channel > 0 ? ('' + sb.channel) : 'auto',
						htmode: (sb.band == '5g') ? 'HE80' : 'HE40',
						txpower: 20,
						disabled: false
					});
				}
			}
		}
		const ext_ports = (is_ext_l2 && !is_wds_bh) ? [
			{
				slot: 1,
				ifname: lldp_m?.port_id || 'wan',
				label: lldp_m?.port_id || 'WAN/LAN',
				role: 'uplink',
				up: is_online,
				speed_mbps: is_online ? eff_spd : 0,
				max_speed_mbps: (eff_spd >= 2500) ? 2500 : 1000,
				duplex: (lldp_m?.duplex == 1) ? 'half' : (is_online ? 'full' : 'unknown')
			}
		] : [];
		const eff_proto = is_ext_l2 ? 'ext-ap' : (enr.proto || (vnd_str == 'TP-Link' ? 'tplink-easymesh' : 'easymesh'));
		const ext_node = {
			node_id: nid,
			al_mac: mac_lc,
			br_mac: mac_lc,
			proto: eff_proto,
			role: 'agent',
			online: is_online,
			need_re_pair: false,
			alias: ov.alias || mname,
			custom_alias: ov.alias || '',
			hostname: hm?.hostname || lldp_m?.sys_name || mac_lc,
			model: mname,
			oem_name: mname,
			fw_ver: lldp_m?.sys_desc ? utf8_truncate(lldp_m.sys_desc, 36) : '',
			vendor: vnd_str,
			ip: hm?.ip || lldp_m?.ip || (is_ext_l2 ? 'DHCP' : '离线'),
			rx_ifname: is_wds_bh ? 'zmesh_bh_ap' : (ps.port || 'br-lan'),
			backhaul_port: is_wds_bh ? 'zmesh_bh_ap' : (ps.port || ''),
			driver: eff_proto,
			backhaul_type: (ps.port == 'fttr0') ? 'fttr' : (is_wds_bh ? 'wds' : 'wired'),
			parent_node_id: state.node_id,
			host_port_mbps: (is_online && !is_wds_bh) ? ps.speed : 0,
			peer_reported_wired_mbps: is_online ? lldp_spd : 0,
			link_rssi_dbm: (is_online && is_wds_bh) ? (bh_sta?.signal ?? -58) : null,
			link_tx_mbps: is_online ? (is_wds_bh ? (bh_sta?.tx_mbps || 1201) : eff_spd) : 0,
			link_rx_mbps: is_online ? (is_wds_bh ? (bh_sta?.rx_mbps || 1201) : eff_spd) : 0,
			light_state: -1,
			led_state: 'unknown',
			ports: ext_ports,
			capabilities: {
				led: false,
				locate: false,
				reboot: false,
				radio_cfg: false,
				ports: length(ext_ports) > 0,
				steer: false,
				kick: false
			},
			tx_status: is_online ? 'synced' : 'offline',
			radios: ext_radios,
			clients: []
		};
		if (is_online && length(ps.port) && !is_wds_bh)
			port_node_count[ps.port] = (port_node_count[ps.port] || 0) + 1;
		push(nodes, ext_node);
		seen_ids[nid] = true;
	}

	/*
	 * Strict 3-Tier Global Client Deduplication (DEF-06):
	 * Tier 1 (Wi-Fi STA association) > Tier 2 (Child verified non-uplink wired) > Tier 3 (Root FDB).
	 * Built before L2 neighbor heuristics so known/recent Wi-Fi STAs behind wired child APs
	 * can never be misclassified as generic wired L2 routers.
	 */
	const best_tier = {};
	const known_wifi_macs = {};
	for (let lm in keys(state.local_clients || {})) {
		const cm = lc('' + lm);
		if (length(cm)) {
			known_wifi_macs[cm] = true;
			state.recent_wifi_stas[cm] = now;
		}
	}
	for (let n in nodes) {
		for (let c in (n.clients || [])) {
			const cm = lc('' + (c.mac || ''));
			if (!length(cm)) continue;
			const tier = (c.conn_type == 'wifi') ? 1 : 2;
			if (tier == 1) {
				known_wifi_macs[cm] = true;
				state.recent_wifi_stas[cm] = now;
			}
			const sig = (c.signal != null) ? +c.signal : -999;
			const prev = best_tier[cm];
			if (!prev || tier < prev.tier || (tier == prev.tier && sig > prev.sig))
				best_tier[cm] = { tier: tier, node_id: n.node_id, sig: sig };
		}
	}
	for (let wm, ts in (state.recent_wifi_stas || {})) {
		if ((now - (+ts || 0)) > 600)
			delete state.recent_wifi_stas[wm];
	}
	const global_seen_cli = {};
	for (let n in nodes) {
		const kept = [];
		for (let c in (n.clients || [])) {
			const cm = lc('' + (c.mac || ''));
			if (best_tier[cm]?.node_id == n.node_id && !global_seen_cli[cm]) {
				global_seen_cli[cm] = true;
				push(kept, c);
			}
		}
		n.clients = kept;
	}

	/* Include un-enrolled LLDP AP/Router neighbors in discovered_neighbors (S2-PRE-13) */
	for (let ln in lldp_list) {
		const cm = lc('' + (ln.chassis_mac || ''));
		if (!length(cm) || is_seen_disc(cm) || is_mesh_infra_mac(cm) || known_wifi_macs[cm])
			continue;
		if (!ln.is_ap && !ln.is_router && ln.vendor == 'Generic-1905')
			continue;
		mark_seen_disc(cm);
		const hm = resolve_lan_meta_any(cm);
		const vnd = (ln.vendor && ln.vendor != 'Generic-1905') ? ln.vendor : l2_gen.classify_oui(cm);
		push(discovered_neighbors, {
			al_mac: cm,
			vendor: (vnd && vnd != 'Unknown') ? vnd : (ln.vendor || 'LLDP'),
			proto: 'lldp',
			rx_ifname: ln.rx_ifname || 'br-lan',
			model: ln.sys_name || ln.sys_desc || 'LLDP AP/Router',
			ip: length(ln.ip || '') ? ln.ip : (hm?.ip || ''),
			speed_mbps: +(ln.speed_mbps || 0),
			age_sec: ln.age_sec || 0
		});
	}

	/* Include Rogue DHCP / Factory-Default LAN-port misplugged OEM routers */
	if (type(poem?.rogue_dhcp) == 'array') {
		for (let rd in poem.rogue_dhcp) {
			const cm = lc('' + (rd.mac || ''));
			if (!length(cm))
				continue;
			if (rd.kind != 'dhcp_offer' && state.cfg?.enrolled?.[sanitize_hex_mac(cm)])
				continue;
			const ps = resolve_wired_port_speed(cm, rd.ifname || '');
			const port_s = length(ps.port) ? ps.port : (rd.ifname || 'br-lan');
			const hm = resolve_lan_meta_any(cm);
			let vnd = (rd.vendor && rd.vendor != 'Generic-1905') ? rd.vendor : l2_gen.classify_oui(cm);
			if (!vnd || vnd == 'Unknown')
				vnd = (rd.rogue_ip == '192.168.0.1') ? 'TP-Link' : ((rd.rogue_ip == '192.168.31.1') ? 'Xiaomi' : 'OEM');
			const hint = (vnd == 'TP-Link' || rd.rogue_ip == '192.168.0.1') ?
				sprintf('网线疑似误插在 TP-Link 路由器的 LAN 口（正在广播冲突网关 %s），请改插其 WAN 口或按易展键配对', rd.rogue_ip || '192.168.0.1') :
				sprintf('端口 %s 检测到冲突网关 / DHCP 服务 (%s)，请先将其切换为有线 AP / 中继模式或检查是否误插至对方 LAN 口', port_s, rd.rogue_ip || '');
			push(rogue_dhcp_alerts, {
				mac: cm,
				vendor: vnd,
				rogue_ip: rd.rogue_ip || '',
				port: port_s,
				model: hm?.hostname || (vnd + ' 路由器'),
				age_sec: rd.age_sec || 0,
				hint: hint
			});
			if (!is_seen_disc(cm) && !is_mesh_infra_mac(cm)) {
				mark_seen_disc(cm);
				push(discovered_neighbors, {
					al_mac: cm,
					vendor: vnd,
					proto: 'rogue-lan',
					rx_ifname: port_s,
					model: (hm?.hostname ? (hm.hostname + ' (误插 LAN 口)') : (vnd + ' 路由器 (误插 LAN 口)')),
					ip: rd.rogue_ip || '',
					age_sec: rd.age_sec || 0,
					hint: hint
				});
			}
		}
	}

	/* Include generic wired L2/DHCP third-party router candidates with strict UAA MAC & router model guard */
	for (let port, macs in fdb_info.port_to_macs) {
		if (is_wireless_bridge_port(port))
			continue;
		for (let m in macs) {
			const cm = lc('' + m);
			if (!length(cm) || is_seen_disc(cm) || is_mesh_infra_mac(cm))
				continue;
			/* Never classify active or recently seen Wi-Fi STAs (incl. behind wired child APs) as wired routers */
			if (known_wifi_macs[cm] || state.recent_wifi_stas[cm])
				continue;
			/* Reject locally-administered (randomized mobile/client) and multicast MACs */
			if (l2_gen.is_laa_or_mcast_mac(cm))
				continue;
			const hm = lan_meta[cm];
			const hname = '' + (hm?.hostname || '');
			const name_vnd = l2_gen.classify_wired_router_hostname(hname);
			if (!length(name_vnd))
				continue;
			const oui_vnd = l2_gen.classify_oui(cm);
			const eff_vnd = (oui_vnd != 'Unknown') ? oui_vnd : name_vnd;
			mark_seen_disc(cm);
			push(discovered_neighbors, {
				al_mac: cm,
				vendor: eff_vnd,
				proto: 'l2-generic',
				rx_ifname: port,
				model: hname,
				ip: hm?.ip || '',
				age_sec: 0,
				hint: (eff_vnd == 'TP-Link') ?
					'检测到有线接入的 TP-Link 路由器：可开启配对后按机身“易展”键配网，或切换 AP 模式后点击“纳入拓扑”' :
					'检测到第三方有线路由器 / AP：设为有线 AP 模式并配置相同 Wi-Fi 名称和密码后，可点击“纳入拓扑”进行管理'
			});
		}
	}

	const count_distinct_macs = (mac_list) => {
		const uniq = [];
		for (let m in (mac_list || [])) {
			const cm = lc('' + m);
			if (!length(cm))
				continue;
			let dup = false;
			for (let u in uniq) {
				if (is_same_device_mac(u, cm)) {
					dup = true;
					break;
				}
			}
			if (!dup)
				push(uniq, cm);
		}
		return length(uniq);
	};

	/* Detect whether each wired child node shares its uplink port with foreign FDB MACs */
	for (let n in nodes) {
		if (n.role != 'agent' || n.backhaul_type != 'wired' || !length(n.backhaul_port || ''))
			continue;
		const bp = n.backhaul_port;
		const pmacs = fdb_info.port_to_macs[bp] || [];
		const nmac = lc('' + (n.br_mac || n.al_mac || ''));
		const own_cli = {};
		for (let c in (n.clients || []))
			own_cli[lc('' + (c.mac || ''))] = true;
		let has_foreign = ((port_node_count[bp] || 0) > 1);
		if (!has_foreign) {
			for (let m in pmacs) {
				const cm = lc('' + m);
				if (!length(cm) || own_cli[cm] || (length(nmac) && is_same_device_mac(cm, nmac)))
					continue;
				has_foreign = true;
				break;
			}
		}
		if (has_foreign) {
			n.link_port_shared = true;
			if (+(n.peer_reported_wired_mbps || 0) > 0) {
				n.link_tx_mbps = +n.peer_reported_wired_mbps;
				n.link_rx_mbps = +n.peer_reported_wired_mbps;
			} else {
				/* Check if child port_manage reported an uplink port speed */
				let up_spd = 0;
				for (let pt in (n.ports || [])) {
					if (pt.role == 'uplink' && pt.up && +(pt.speed_mbps || 0) > 0) {
						up_spd = +pt.speed_mbps;
						break;
					}
				}
				n.link_tx_mbps = up_spd;
				n.link_rx_mbps = up_spd;
			}
		} else {
			n.link_port_shared = false;
		}
	}

	const root_node = nodes[0];
	for (let port, macs in fdb_info.port_to_macs) {
		if (!root_node || is_wireless_bridge_port(port))
			continue;
		const pspd = fdb_info.port_speed[port]?.speed || 0;
		const distinct_cnt = count_distinct_macs(macs);
		const is_shared_port = (distinct_cnt > 1) || ((port_node_count[port] || 0) > 0);
		for (let m in macs) {
			const cm = lc('' + m);
			if (global_seen_cli[cm] || is_mesh_infra_mac(cm))
				continue;
			const hm = lan_meta[cm];
			if (!hm || (!hm.ip && !hm.hostname))
				continue;
			global_seen_cli[cm] = true;
			push(root_node.clients, {
				mac: cm,
				ip: hm.ip || '',
				hostname: hm.hostname || '',
				conn_type: is_shared_port ? 'lan' : 'wired',
				band: 'Wired',
				vap_role: 'lan',
				ifname: port,
				port_label: uc(port),
				shared_port: is_shared_port,
				port_speed_mbps: pspd,
				signal: null,
				tx_mbps: is_shared_port ? 0 : pspd,
				rx_mbps: is_shared_port ? 0 : pspd
			});
		}
	}

	const fttr_res = fttr_hal.correlate_and_synthesize(ubus_proxy, state.node_id, nodes, state.cfg.overrides);
	for (let fn in fttr_res.nodes) {
		const nid = lc('' + fn.node_id);
		if (!seen_ids[nid]) {
			const ov = state.cfg.overrides[nid];
			fn.custom_alias = ov?.alias || '';
			fn.oem_name = fn.oem_name || fn.model || '';
			if (ov?.alias)
				fn.alias = ov.alias;
			push(nodes, fn);
			seen_ids[nid] = true;
		}
	}

	resolve_acyclic_parents(nodes, state.node_id);

	/* Decorate every client with persisted user alias & ACL block state */
	const deny_set = {};
	if (state.cfg.acl_mode == 'deny') {
		for (let dm in (state.cfg.acl_macs || []))
			deny_set[lc('' + dm)] = true;
	}
	const node_name_map = {};
	const node_online_map = {};
	for (let n in nodes) {
		const nk = lc('' + (n.node_id || ''));
		node_name_map[nk] = n.alias || n.hostname || n.model || n.node_id;
		node_online_map[nk] = (n.online !== false);
	}
	for (let n in nodes) {
		for (let c in (n.clients || [])) {
			const cm = lc('' + (c.mac || ''));
			const pin = state.cfg.client_pins?.[cm];
			c.alias = state.cfg.client_aliases?.[cm] || '';
			c.blocked = !!deny_set[cm];
			c.owner_node_id = n.node_id;
			c.pinned_node = pin?.node_id || '';
			c.pinned_band = pin?.band || '';
			c.pinned_node_name = length(c.pinned_node) ? (node_name_map[c.pinned_node] || c.pinned_node) : '';
			/* Periodic AP-pinning enforcement when target AP is online */
			if (pin && length(pin.node_id) && node_online_map[pin.node_id] &&
			    lc('' + n.node_id) != pin.node_id &&
			    c.conn_type != 'wired' && c.conn_type != 'lan' &&
			    (now - (state.btm_cooldown[cm] || -90)) >= 45) {
				let tgt_bssid = '';
				let tgt_ch = 0;
				const want_b = (pin.band == '2g') ? 0 : ((pin.band == '5g') ? 1 : -1);
				for (let tn in nodes) {
					if (lc('' + tn.node_id) != pin.node_id) continue;
					for (let bd in (tn.bss_detail || [])) {
						const bdm = lc('' + (bd.bssid || ''));
						if (!is_valid_mac_colon(bdm)) continue;
						if (want_b < 0 || bd.band == want_b) {
							tgt_bssid = bdm;
							break;
						}
					}
					if (!length(tgt_bssid) && length(tn.rrm_own || []) > 0)
						tgt_bssid = lc('' + (tn.rrm_own[0]?.[0] || ''));
					for (let rr in (tn.radios || [])) {
						if ((want_b == 0 && rr.band == '2g') || (want_b != 0 && rr.band == '5g')) {
							if (+(rr.channel || 0) > 0) tgt_ch = +rr.channel;
						}
					}
					break;
				}
				if (length(tgt_bssid)) {
					state.btm_cooldown[cm] = now;
					const cur_al = format_colon_mac(n.node_id);
					if (length(cur_al) == 17 && n.proto != 'zwrt') {
						bus_call('zte.mesh.net', 'i1905_action', {
							cmd: 'acl_block', dst_mac: cur_al, sta_mac: cm, validity: 120
						});
						bus_call('zte.mesh.net', 'i1905_action', {
							cmd: 'steer', dst_mac: cur_al,
							cur_bssid: is_valid_mac_colon(c.bssid || '') ? lc(c.bssid) : '',
							sta_mac: cm, target_bssid: tgt_bssid, channel: tgt_ch || 36
						});
					}
				}
			}
		}
	}

	return {
		nodes: nodes,
		fttr_info: fttr_res.fttr_info,
		discovered_neighbors: discovered_neighbors,
		rogue_dhcp_alerts: rogue_dhcp_alerts
	};
}

function backup_agent_net_configs() {
	mkdir(NET_BAK_DIR);
	for (let f in [ 'network', 'dhcp', 'firewall', 'wireless', 'zte_mesh' ]) {
		const src = `/etc/config/${f}`;
		const dst = `${NET_BAK_DIR}/${f}`;
		if (access(src) && !access(dst)) {
			const raw = readfile(src);
			if (raw) writefile(dst, raw);
		}
	}
}

function cleanup_temp_easymesh_bsta() {
	if (!state.temp_bsta_created)
		return;
	state.temp_bsta_created = false;
	const radio_sec = state.temp_bsta_radio || '';
	const was_dis = !!state.temp_bsta_radio_was_disabled;
	state.temp_bsta_radio = '';
	state.temp_bsta_radio_was_disabled = false;
	if (state.cfg.enabled && length(state.cfg.bsta_ssid || '') > 0)
		return;
	const uci = cursor();
	if (uci.load('wireless') && uci.get('wireless', 'zmesh_bsta')) {
		uci.delete('wireless', 'zmesh_bsta');
		if (was_dis && length(radio_sec) > 0 && uci.get('wireless', radio_sec))
			uci.set('wireless', radio_sec, 'disabled', '1');
		uci.commit('wireless');
		system('/sbin/wifi reload >/dev/null 2>&1 &');
	}
}

function close_controller_pair_channels() {
	for (let name in bus_list()) {
		if (name == 'hostapd.zmesh_bh_ap' || index(name, 'hostapd.zmesh_ap_') == 0 ||
		    index(name, 'wpa_supplicant.') == 0)
			bus_call(name, 'wps_cancel', {});
	}
	cleanup_temp_easymesh_bsta();
}

function ensure_temp_easymesh_bsta_for_wps() {
	const objs = bus_list();
	for (let name in objs) {
		if (index(name, 'wpa_supplicant.') == 0)
			return true;
	}
	const radios = state.hal?.probe_radios ? state.hal.probe_radios() : [];
	let target_r = null;
	for (let r in radios) {
		if (r.supports_wds && r.band == (state.cfg.backhaul_band || '5g') && r.subband != '5gh') {
			target_r = r;
			break;
		}
	}
	if (!target_r) {
		for (let r in radios) {
			if (r.supports_wds) { target_r = r; break; }
		}
	}
	if (!target_r)
		return false;
	const uci = cursor();
	if (!uci.load('wireless'))
		return false;
	state.temp_bsta_created = true;
	state.temp_bsta_radio = target_r.section;
	state.temp_bsta_radio_was_disabled = (uci.get('wireless', target_r.section, 'disabled') == '1');
	uci.set('wireless', target_r.section, 'disabled', '0');
	uci.set('wireless', 'zmesh_bsta', 'wifi-iface');
	uci.set('wireless', 'zmesh_bsta', 'zmesh_managed', '1');
	uci.set('wireless', 'zmesh_bsta', 'device', target_r.section);
	uci.set('wireless', 'zmesh_bsta', 'ifname', 'zmesh_bsta');
	uci.set('wireless', 'zmesh_bsta', 'network', 'lan');
	uci.set('wireless', 'zmesh_bsta', 'disabled', '0');
	uci.set('wireless', 'zmesh_bsta', 'mode', 'sta');
	uci.set('wireless', 'zmesh_bsta', 'wds', '1');
	uci.set('wireless', 'zmesh_bsta', 'multi_ap', '1');
	uci.set('wireless', 'zmesh_bsta', 'multi_ap_profile', '2');
	uci.set('wireless', 'zmesh_bsta', 'wps_pushbutton', '1');
	uci.commit('wireless');
	system('/sbin/wifi reload >/dev/null 2>&1 &');
	return true;
}

/* ---------------- ubus Methods Published on zte.mesh ---------------- */

function gen_random_hex16() {
	const fp = open('/dev/urandom', 'r');
	if (fp) {
		const raw = fp.read(16);
		fp.close();
		if (raw && length(raw) >= 16) {
			let hex = '';
			for (let i = 0; i < 16; i++)
				hex += sprintf('%02x', ord(raw, i));
			return hex;
		}
	}
	return sprintf('%08x%08x%08x%08x', mono_time(), time(), 0x5a575254, 0x4d455348);
}

function bootstrap_local_controller(prefer_role, is_tentative_auto) {
	const radios = state.hal.probe_radios();
	const chosen_role = (prefer_role == 'master' || length(radios) == 0) ? 'master' : 'controller';
	const uci = cursor();
	uci.load('zte_mesh');
	if (!uci.get('zte_mesh', 'global'))
		uci.set('zte_mesh', 'global', 'mesh');

	const cur_ssid = uci.get('zte_mesh', 'global', 'ssid') || 'ZWRT';
	const cur_key = uci.get('zte_mesh', 'global', 'key') || '';
	if (cur_ssid == 'ZWRT' && !length(cur_key) && uci.load('wireless')) {
		let best = null;
		uci.foreach('wireless', 'wifi-iface', (s) => {
			if (s.mode != 'ap' || s.disabled == '1' || s.zmesh_managed == '1' || s.isolate == '1')
				return;
			if (s.network && s.network != 'lan')
				return;
			if (!length(s.ssid || ''))
				return;
			if (!best || (length(s.key || '') >= 8 && length(best.key || '') < 8))
				best = s;
		});
		if (best) {
			let base_ssid = '' + best.ssid;
			if (length(base_ssid) > 3 && (substr(base_ssid, length(base_ssid) - 3) == '-5G' || substr(base_ssid, length(base_ssid) - 3) == '_5G'))
				base_ssid = substr(base_ssid, 0, length(base_ssid) - 3);
			uci.set('zte_mesh', 'global', 'ssid', base_ssid);
			if (length(best.key || '') >= 8) {
				uci.set('zte_mesh', 'global', 'key', best.key);
				const enc = (best.encryption in [ 'sae-mixed', 'sae', 'psk2' ]) ? best.encryption : 'sae-mixed';
				uci.set('zte_mesh', 'global', 'encryption', enc);
			}
		}
	}

	if (length(uci.get('zte_mesh', 'global', 'mesh_token') || '') < 16)
		uci.set('zte_mesh', 'global', 'mesh_token', gen_random_hex16());
	if (length(uci.get('zte_mesh', 'global', 'mesh_key') || '') < 8)
		uci.set('zte_mesh', 'global', 'mesh_key', substr(gen_random_hex16(), 0, 24));

	uci.set('zte_mesh', 'global', 'enabled', '1');
	uci.set('zte_mesh', 'global', 'role', chosen_role);
	uci.set('zte_mesh', 'global', 'onboard_state', 'standalone');
	uci.commit('zte_mesh');

	state.auto_bootstrapped = !!is_tentative_auto;
	load_config();
	if (state.role == 'controller')
		apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
}

function start_wps_pairing(sec, source, prefer_role) {
	const duration = (sec > 0 && sec <= 600) ? sec : 120;
	const pref = '' + (prefer_role || 'auto');
	detect_identity();
	load_config();
	state.pair_conflict_mac = '';
	state.slave_m2_2g_ssid = '';
	state.slave_m2_2g_key = '';
	state.slave_m2_2g_enc = '';
	state.slave_m2_5g_ssid = '';
	state.slave_m2_5g_key = '';
	state.slave_m2_5g_enc = '';
	state.pair_progress = [];

	if (pref == 'controller' || pref == 'master') {
		state.auto_bootstrapped = false;
		if (!state.cfg.enabled || (state.role != 'controller' && state.role != 'master'))
			bootstrap_local_controller(pref, false);
		state.pair_mode = 'controller_pair';
	} else if (pref == 'agent') {
		if (state.cfg.enabled && (state.role == 'controller' || state.role == 'master')) {
			return {
				ok: false,
				error: '当前设备已是主路由，如需改为子节点请先在“无线与组网”页面切换角色'
			};
		}
		state.auto_bootstrapped = false;
		const need_onboard = (!state.cfg.enabled || state.cfg.onboard_state != 'bound' || state.lan_proto == 'static' || !is_bound_controller_alive(30));
		state.pair_mode = need_onboard ? 'agent_onboard' : 'agent_resync';
		if (state.pair_mode == 'agent_onboard')
			set_temp_dhcp_hold(true);
	} else {
		const is_ctrl = state.cfg.enabled && (state.role == 'controller' || state.role == 'master');
		if (is_ctrl) {
			state.auto_bootstrapped = false;
			state.pair_mode = 'controller_pair';
		} else if (state.cfg.onboard_state == 'bound' || state.cfg.role_cfg == 'agent' || state.cfg.role_cfg == 'slave') {
			state.auto_bootstrapped = false;
			const need_onboard = (!state.cfg.enabled || state.cfg.onboard_state != 'bound' || state.lan_proto == 'static' || !is_bound_controller_alive(30));
			state.pair_mode = need_onboard ? 'agent_onboard' : 'agent_resync';
			if (state.pair_mode == 'agent_onboard')
				set_temp_dhcp_hold(true);
		} else if (state.cfg.role_cfg == 'controller' || state.cfg.role_cfg == 'main' || state.cfg.role_cfg == 'master') {
			bootstrap_local_controller(state.cfg.role_cfg, false);
			state.pair_mode = 'controller_pair';
		} else if (has_upstream_wan()) {
			const wan_st = bus_call('network.interface.wan', 'status');
			const is_pppoe = (wan_st?.proto == 'pppoe');
			bootstrap_local_controller('auto', !is_pppoe);
			state.pair_mode = 'controller_pair';
		} else {
			state.auto_bootstrapped = false;
			state.pair_mode = 'agent_onboard';
			set_temp_dhcp_hold(true);
		}
	}

	state.pair_until = mono_time() + duration;
	set_wps_led('blink');
	const rc = sync_transport_config({ pair_sec: duration });

	if (state.pair_timer)
		state.pair_timer.cancel();
	state.pair_timer = uloop.timer(duration * 1000, () => {
		if (!state.onboard_inflight) {
			state.pair_until = 0;
			state.pair_mode = 'idle';
			state.pair_conflict_mac = '';
			state.auto_bootstrapped = false;
			set_temp_dhcp_hold(false);
			close_controller_pair_channels();
			set_wps_led('off');
			sync_transport_config({ pair_sec: 0 });
		}
	});

	if (state.pair_mode == 'controller_pair') {
		ensure_controller_lan_dhcp();

		bus_call('zte.mesh.net', 'i1905_action', { cmd: 'l2_announce' });
		const objs = bus_list();
		let started_fh = 0;
		for (let name in objs) {
			if (index(name, 'hostapd.zmesh_ap_') == 0) {
				bus_call(name, 'wps_start', {});
				started_fh++;
			}
		}
		if (!started_fh && ('hostapd.zmesh_bh_ap' in objs))
			bus_call('hostapd.zmesh_bh_ap', 'wps_start', {});
		if (state.cfg.oem_direct_pair)
			trigger_air_survey();

		record_pair_progress(1, 'ALL', '', 'window_open',
			'已开启设备配对窗口：请按下子路由机身“易展”或“Mesh / WPS”按键，或直接通过网线接入 LAN 口');
	} else if (state.pair_mode == 'agent_onboard') {
		bus_call('zte.mesh.net', 'i1905_action', { cmd: 'l2_onboard_req' });
		const start_em_search = () => {
			if (state.pair_mode != 'agent_onboard' || state.onboard_inflight ||
			    (state.cfg.onboard_state == 'bound' && state.cfg.arch_mode == 'zwrt_hybrid'))
				return;
			bus_call('zte.mesh.net', 'i1905_action', { cmd: 'slave_search', band: 0 });
			bus_call('zte.mesh.net', 'i1905_action', { cmd: 'slave_search', band: 1 });
		};
		if (state.cfg.arch_mode == 'zwrt_hybrid')
			uloop.timer(2500, start_em_search);
		else
			start_em_search();
		let sup_started = 0;
		for (let name in bus_list()) {
			if (index(name, 'wpa_supplicant.') == 0) {
				bus_call(name, 'wps_start', { multi_ap: true });
				sup_started++;
			}
		}
		if (!sup_started && ensure_temp_easymesh_bsta_for_wps()) {
			uloop.timer(3500, () => {
				if (state.pair_mode != 'agent_onboard')
					return;
				for (let name in bus_list()) {
					if (index(name, 'wpa_supplicant.') == 0)
						bus_call(name, 'wps_start', { multi_ap: true });
				}
			});
		}
		record_pair_progress(1, 'EasyMesh', state.br_mac, 'agent_search', '正在通过有线 1905.1 与空中 Multi-AP WPS 搜索上级主路由');
	} else if (state.role == 'agent') {
		bus_call('zte.mesh.net', 'i1905_action', { cmd: 'slave_search', band: 0 });
		bus_call('zte.mesh.net', 'i1905_action', { cmd: 'slave_search', band: 1 });
	}

	return {
		ok: true,
		source: source || 'luci',
		role: state.role,
		pair_mode: state.pair_mode,
		pair_remaining: duration,
		l2_ready: !!rc.l2_ready
	};
}

let _status_cache = null;
let _status_cache_ts = 0;
let _identity_ts = 0;
let _triband_cache = null;
let _triband_ts = 0;
let _proto_cache = null;
let _proto_ts = 0;

function invalidate_status_cache(full) {
	_status_cache = null;
	_status_cache_ts = 0;
	if (full) {
		_identity_ts = 0;
		_triband_cache = null;
		_triband_ts = 0;
		_proto_cache = null;
		_proto_ts = 0;
	}
}

const ubus_methods = {
	status: {
		call: function() {
			const now = mono_time();
			const pairing_active = (state.pair_until > now) || (state.diag_until > now);
			if (!pairing_active && _status_cache && (now - _status_cache_ts) >= 0 && (now - _status_cache_ts) < 3)
				return _status_cache;

			if (!state.node_id || (now - _identity_ts) < 0 || (now - _identity_ts) >= 15) {
				detect_identity();
				_identity_ts = now;
			}
			const snap = assemble_topology_snapshot();
			const net_st = bus_call('zte.mesh.net', 'status') || {};
			const rem = +(net_st.pair_remaining || ((state.pair_until > now) ? (state.pair_until - now) : 0));
			const guest_rem = (state.guest_expire_mono > now) ? (state.guest_expire_mono - now) : 0;

			if (_triband_cache == null || (now - _triband_ts) < 0 || (now - _triband_ts) >= 30) {
				_triband_cache = has_local_triband_5gh();
				_triband_ts = now;
			}
			if (!_proto_cache || (now - _proto_ts) < 0 || (now - _proto_ts) >= 30) {
				_proto_cache = proto_reg.probe_all(ubus_proxy);
				_proto_ts = now;
			}

			const res = {
				enabled: state.cfg.enabled,
				arch_mode: state.cfg.arch_mode,
				role: state.role,
				onboard_state: state.cfg.onboard_state,
				oem_direct_pair: !!state.cfg.oem_direct_pair,
				wps_gate_1905: !!state.cfg.wps_gate_1905,
				pair_mode: (rem > 0) ? state.pair_mode : 'idle',
				pair_remaining: rem,
				pair_conflict_mac: (rem > 0) ? state.pair_conflict_mac : '',
				pair_progress: state.pair_progress,
				l2_ready: !!net_st.l2_ready,
				lldp_ready: !!net_st.lldp_ready,
				lldp_count: +(net_st.lldp_count || 0),
				diag_remaining: +(net_st.diag_remaining || 0),
				sched_mute_all: state.sched_mute_all,
				sched_mute_guest: state.sched_mute_guest,
				sched_mute_led: state.sched_mute_led,
				led_enabled: state.panel_led_enabled,
				guest_remaining_sec: guest_rem,
				controller_ip: (state.role == 'agent') ? (state.controller_ip || '') : (state.ip || ''),
				local_node_id: state.node_id,
				has_triband_5gh: _triband_cache,
				roam_stats: state.roam_stats,
				fttr: snap.fttr_info,
				discovered_neighbors: snap.discovered_neighbors,
				rogue_dhcp_alerts: snap.rogue_dhcp_alerts,
				protocols: _proto_cache,
				nodes: snap.nodes
			};
			if (rem <= 0 && !pairing_active) {
				_status_cache = res;
				_status_cache_ts = now;
			}
			return res;
		}
	},

	wps_press: {
		args: { source: 'button', seconds: 120, prefer_role: 'auto' },
		call: function(req) {
			invalidate_status_cache(false);
			return start_wps_pairing(
				+(req.args?.seconds || 120),
				req.args?.source || 'button',
				req.args?.prefer_role || 'auto'
			);
		}
	},

	wps_long_press: {
		args: { source: 'button' },
		call: function() {
			invalidate_status_cache(true);
			if (state.role == 'agent' && state.cfg.onboard_state == 'bound') {
				restore_network_backup(true);
				load_config();
				set_wps_led('solid5s');
				return { ok: true, action: 'unbound_to_standalone' };
			}
			state.pair_until = 0;
			state.pair_mode = 'idle';
			state.pair_conflict_mac = '';
			state.auto_bootstrapped = false;
			set_temp_dhcp_hold(false);
			close_controller_pair_channels();
			set_wps_led('off');
			sync_transport_config({ pair_sec: 0 });
			return { ok: true, action: 'pair_window_closed' };
		}
	},

	stop_pair: {
		call: function() {
			invalidate_status_cache(false);
			state.pair_until = 0;
			state.pair_mode = 'idle';
			state.pair_conflict_mac = '';
			state.auto_bootstrapped = false;
			set_temp_dhcp_hold(false);
			close_controller_pair_channels();
			set_wps_led('off');
			return sync_transport_config({ pair_sec: 0 });
		}
	},

	oem_sniff: {
		args: { seconds: 30 },
		call: function(req) {
			let sec = +(req.args?.seconds || 30);
			if (sec < 5) sec = 5;
			if (sec > 300) sec = 300;
			state.diag_until = mono_time() + sec;
			const rc = sync_transport_config({ diag_sec: sec });
			trigger_air_survey();
			return {
				ok: !!rc.ok,
				diag_remaining: sec
			};
		}
	},

	diag_status: {
		call: function() {
			const dump = bus_call('zte.mesh.net', 'diag_dump') || {};
			const air = consume_air_survey();
			return {
				ok: true,
				active: !!dump.active,
				local_led_on: !!dump.local_led_on,
				remaining_sec: +(dump.remaining_sec || 0),
				tp_dec_ok: +(dump.tp_dec_ok || 0),
				tp_dec_frag_ok: +(dump.tp_dec_frag_ok || 0),
				tp_dec_fail: +(dump.tp_dec_fail || 0),
				btm_report_ok: +(dump.btm_report_ok || 0),
				btm_report_reject: +(dump.btm_report_reject || 0),
				policy_tx: +(dump.policy_tx || 0),
				policy_ack: +(dump.policy_ack || 0),
				steer_tx: +(dump.steer_tx || 0),
				steer_ack: +(dump.steer_ack || 0),
				entries: (type(dump.entries) == 'array') ? dump.entries : [],
				air_candidates: air,
				pair_progress: state.pair_progress
			};
		}
	},

	unbind: {
		call: function() {
			invalidate_status_cache(true);
			restore_network_backup(true, true);
			load_config();
			set_wps_led('off');
			if (!state.cfg.enabled)
				uloop.timer(250, () => { system('/etc/init.d/zte-meshd stop >/dev/null 2>&1 &'); });
			return { ok: true };
		}
	},

	on_l2_event: {
		args: { event: '', src_mac: '', rx_ifname: '', payload: '' },
		call: function(req) {
			const ev = req.args?.event || '';
			const smac = '' + (req.args?.src_mac || '');
			let pkt = {};
			try { pkt = json(req.args?.payload || '{}'); } catch (e) { pkt = {}; }

			if (ev == 'onboard_offer_verified') {
				record_pair_progress(2, 'ZWRT', smac, 'zml2_offer', '已收到主路由配网配置，正在切换为子节点模式');
				apply_agent_network(pkt, smac, req.args.rx_ifname);
			} else if (ev == 'onboard_offered') {
				record_pair_progress(2, 'ZWRT', smac, 'zml2_offered', sprintf('已向子节点 (%s) 下发配网配置', smac));
			} else if (ev == 'onboard_ack') {
				state.pair_until = 0;
				state.pair_mode = 'idle';
				state.auto_bootstrapped = false;
				close_controller_pair_channels();
				set_wps_led('solid5s');
				record_pair_progress(3, 'ZWRT', smac, 'zml2_ack', sprintf('子节点 (%s) 配网完成', smac));
			} else if (ev == 'wsc_pair_progress') {
				const vnd = pkt.vendor || '1905';
				record_pair_progress(1, vnd, smac, 'wsc_m1_rx',
					sprintf('收到 %s 子节点 (%s) 配网请求，正在协商密钥', vnd, pkt.model || smac));
			} else if (ev == 'wsc_m8_sent') {
				const vnd = pkt.vendor || 'TP-Link';
				persist_enrolled_peer(smac, vnd, vnd == 'TP-Link' ? 'tplink-easymesh' : 'easymesh', pkt.model || '');
				record_pair_progress(2, vnd, smac, 'wsc_m8_tx',
					sprintf('已向 %s (%s) 下发 %d 组无线配置凭据', vnd, pkt.model || smac, +(pkt.creds || 1)));
			} else if (ev == 'wsc_m8_done') {
				const vnd = pkt.vendor || 'TP-Link';
				persist_enrolled_peer(smac, vnd, vnd == 'TP-Link' ? 'tplink-easymesh' : 'easymesh', pkt.model || '');
				set_wps_led('solid5s');
				record_pair_progress(3, vnd, smac, 'wsc_done',
					sprintf('%s 子节点 (%s) 已应用配置，正在同步拓扑', vnd, pkt.model || smac));
			} else if (ev == 'wsc_peer_enrolled') {
				const vnd = pkt.vendor || 'ZTE';
				const proto = (vnd == 'TP-Link') ? 'tplink-easymesh' : (vnd == 'ZTE' ? 'zte-1905' : 'easymesh');
				persist_enrolled_peer(smac, vnd, proto, pkt.model || '');
				if (vnd != 'TP-Link') {
					set_wps_led('solid5s');
					record_pair_progress(3, vnd, smac, 'wsc_m2_enrolled',
						sprintf('%s 子节点 (%s) 已完成自动配网并加入管理列表', vnd, pkt.model || smac));
				}
			} else if (ev == 'tp_token_resolved' && length(pkt.token_ssid || '') > 0) {
				const rnid = sanitize_hex_mac(smac);
				if (length(rnid) == 12) {
					const rsec = `enr_${rnid}`;
					const u3 = cursor();
					if (u3.load('zte_mesh') && u3.get('zte_mesh', rsec)) {
						if (u3.get('zte_mesh', rsec, 'token_ssid') != pkt.token_ssid) {
							u3.set('zte_mesh', rsec, 'token_ssid', pkt.token_ssid);
							u3.commit('zte_mesh');
						}
					}
					if (state.cfg.enrolled?.[rnid])
						state.cfg.enrolled[rnid].token_ssid = pkt.token_ssid;
				}
			} else if (ev == 'wsc_m1_blocked') {
				record_pair_progress(-1, pkt.vendor || '1905', smac, 'wsc_blocked',
					sprintf('配对窗口未开启，已忽略未授权设备 (%s) 的配网请求', smac));
			} else if (ev == 'rogue_dhcp_detected') {
				if (pkt.kind != 'dhcp_offer' && state.cfg?.enrolled?.[sanitize_hex_mac(smac)]) {
					/* Paired EasyMesh RE stopped dhcps; ignore fallback-IP ARP probe replies */
				} else {
					const fdb_i = read_bridge_fdb_info();
					const rport = fdb_i.mac_to_port[lc(smac)] || req.args?.rx_ifname || 'br-lan';
					record_pair_progress(-1, pkt.vendor || 'OEM', smac, 'rogue_dhcp',
						sprintf('端口 %s 检测到 %s (%s) 广播冲突网关 %s，网线疑似误插在对方 LAN 口，请检查接线或切换 AP 模式',
							rport, pkt.vendor || '第三方路由', smac, pkt.rogue_ip || ''));
				}
			} else if (ev == 'established_ctrl_seen' &&
				   (state.auto_bootstrapped || (state.cfg.role_cfg == 'auto' && !has_upstream_wan())) &&
				   !has_active_bound_peers()) {
				const rem = state.pair_until - mono_time();
				const uci = cursor();
				uci.load('zte_mesh');
				uci.set('zte_mesh', 'global', 'enabled', '0');
				uci.set('zte_mesh', 'global', 'role', 'auto');
				uci.set('zte_mesh', 'global', 'onboard_state', 'unconfigured');
				uci.commit('zte_mesh');
				state.auto_bootstrapped = false;
				state.last_wireless_sig = '';
				close_controller_pair_channels();
				teardown_managed_wireless();
				state.role = 'unconfigured';
				state.cfg.enabled = false;
				state.cfg.onboard_state = 'unconfigured';
				state.pair_mode = pkt?.auto_wired ? 'idle' : 'agent_onboard';
				if (!pkt?.auto_wired)
					set_temp_dhcp_hold(true);
				sync_transport_config({ pair_sec: pkt?.auto_wired ? 0 : (rem > 15 ? rem : 90) });
				bus_call('zte.mesh.net', 'i1905_action', { cmd: 'l2_onboard_req' });
			} else if (ev == 'wired_ctrl_announce' && state.role == 'agent' && !state.onboard_inflight) {
				const new_ctrl = sanitize_hex_mac(smac);
				const now_m = mono_time();
				if (length(new_ctrl) == 12 && new_ctrl == state.controller_id) {
					state.last_ctrl_seen_ts = now_m;
					state.ctrl_ever_seen = true;
				} else if (length(new_ctrl) == 12 && new_ctrl != state.controller_id) {
					const manual_pair = (state.pair_mode == 'agent_onboard' || state.pair_mode == 'agent_resync');
					const ctrl_gone = manual_pair || (!is_bound_controller_alive(45) && detect_controller_wired_port() == null);
					if (ctrl_gone && (pkt?.auto_wired || manual_pair)) {
						const uci = cursor();
						uci.load('zte_mesh');
						uci.set('zte_mesh', 'global', 'onboard_state', 'unconfigured');
						uci.delete('zte_mesh', 'global', 'controller_id');
						const nsec = `node_${sanitize_uci_sec(state.node_id)}`;
						if (uci.get('zte_mesh', nsec))
							uci.delete('zte_mesh', nsec);
						uci.commit('zte_mesh');
						state.controller_id = '';
						state.controller_ip = '';
						state.cfg.onboard_state = 'unconfigured';
						state.cfg.controller_id = '';
						state.last_ctrl_seen_ts = 0;
						state.ctrl_ever_seen = false;
						state.last_wireless_sig = '';
						sync_transport_config({ pair_sec: 0, rebind: true });
						bus_call('zte.mesh.net', 'i1905_action', { cmd: 'l2_onboard_req' });
					}
				}
			} else if (ev == 'controller_conflict') {
				state.pair_conflict_mac = smac;
			} else if (ev == 'sta_roam_join' && type(pkt) == 'object') {
				const rmac = lc('' + (pkt.sta || ''));
				const peer_nid = sanitize_hex_mac(smac);
				if (is_valid_mac_colon(rmac) && length(peer_nid) == 12 && peer_nid != state.node_id) {
					const rage = int(pkt.assoc_age || 0);
					if (!peer_claim_outdated(rmac, rage)) {
						const fdb_i = read_bridge_fdb_info();
						const pport = fdb_i.mac_to_port[lc(smac)] || req.args?.rx_ifname || '';
						npu_roam_flush(rmac, pport, false);
						const old_vap = state.local_client_vap[rmac];
						if (old_vap) {
							bus_call(old_vap, 'del_client', { addr: rmac, reason: 1, deauth: false });
							delete state.local_clients[rmac];
							delete state.local_client_vap[rmac];
							delete state.local_assoc_since[rmac];
						}
						const now = mono_time();
						state.client_owner[rmac] = {
							node_id: peer_nid,
							ifname: pkt.bssid || pport,
							ts: now,
							since: rage > 0 ? now - rage : now
						};
					}
				}
			} else if (ev == 'wsc_m2_applied' && (state.role == 'agent' || state.pair_mode == 'agent_onboard') && type(pkt) == 'object') {
				if (state.cfg.onboard_state == 'bound' && state.cfg.arch_mode == 'zwrt_hybrid' &&
				    length(state.cfg.controller_id || '') == 12 && is_bound_controller_alive(45))
					return { ok: true };
				const uci = cursor();
				uci.load('zte_mesh');
				if (!uci.get('zte_mesh', 'global'))
					uci.set('zte_mesh', 'global', 'mesh');
				if (pkt.teardown) {
					if (pkt.band == '2g' || pkt.band == '5g' || pkt.band == '6g') {
						const nsec = `node_${sanitize_uci_sec(state.node_id)}`;
						uci.set('zte_mesh', nsec, 'node');
						uci.set('zte_mesh', nsec, 'node_id', state.node_id);
						uci.set('zte_mesh', nsec, `band_${pkt.band}_disabled`, '1');
						uci.commit('zte_mesh');
						load_config();
						apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
					}
					return { ok: true };
				}
				if (length(pkt.ssid || '') > 0) {
					const ctrl_id = sanitize_hex_mac(smac);
					const was_uncfg = (state.role != 'agent' || state.lan_proto != 'dhcp');
					const was_pairing = (state.pair_mode == 'agent_onboard' || was_uncfg);
					if (was_uncfg)
						backup_agent_net_configs();
					uci.set('zte_mesh', 'global', 'enabled', '1');
					uci.set('zte_mesh', 'global', 'role', 'agent');
					uci.set('zte_mesh', 'global', 'onboard_state', 'bound');
					if (state.cfg.arch_mode == 'zwrt_hybrid' && state.cfg.onboard_state != 'bound')
						uci.set('zte_mesh', 'global', 'arch_mode', 'easymesh_std');
					if (length(ctrl_id) == 12)
						uci.set('zte_mesh', 'global', 'controller_id', ctrl_id);

					const is_fh = (pkt.is_fronthaul !== false && (!pkt.is_backhaul || pkt.is_fronthaul === true));
					const is_bh = (pkt.is_backhaul === true);
					if (is_bh) {
						uci.set('zte_mesh', 'global', 'bh_ssid', pkt.ssid);
						uci.set('zte_mesh', 'global', 'bh_key', pkt.key || '');
						uci.set('zte_mesh', 'global', 'bh_enc', pkt.encryption || 'psk2');
						if (!length(state.cfg.bsta_ssid || '')) {
							uci.set('zte_mesh', 'global', 'bsta_ssid', pkt.ssid);
							uci.set('zte_mesh', 'global', 'bsta_key', pkt.key || '');
							uci.set('zte_mesh', 'global', 'bsta_enc', pkt.encryption || 'psk2');
							state.temp_bsta_created = false;
						}
					}
					if (is_fh) {
						const nsec = `node_${sanitize_uci_sec(state.node_id)}`;
						if (uci.get('zte_mesh', nsec))
							uci.delete('zte_mesh', nsec, `band_${pkt.band || '5g'}_disabled`);
						if (+(pkt.slot || 0) == 0 || !is_bh) {
							if (pkt.band == '2g') {
								state.slave_m2_2g_ssid = pkt.ssid;
								state.slave_m2_2g_key = pkt.key || '';
								state.slave_m2_2g_enc = pkt.encryption || 'psk2';
							} else if (pkt.band == '5g') {
								state.slave_m2_5g_ssid = pkt.ssid;
								state.slave_m2_5g_key = pkt.key || '';
								state.slave_m2_5g_enc = pkt.encryption || 'psk2';
							}

							if (length(state.slave_m2_2g_ssid) > 0 && length(state.slave_m2_5g_ssid) > 0 &&
							    state.slave_m2_2g_ssid != state.slave_m2_5g_ssid) {
								uci.set('zte_mesh', 'global', 'smart_connect', '0');
								uci.set('zte_mesh', 'global', 'ssid', state.slave_m2_2g_ssid);
								uci.set('zte_mesh', 'global', 'key', state.slave_m2_2g_key || '');
								uci.set('zte_mesh', 'global', 'encryption', state.slave_m2_2g_enc || 'psk2');
								uci.set('zte_mesh', 'global', 'ssid_5g', state.slave_m2_5g_ssid);
								uci.set('zte_mesh', 'global', 'key_5g', state.slave_m2_5g_key || '');
								uci.set('zte_mesh', 'global', 'encryption_5g', state.slave_m2_5g_enc || 'psk2');
							} else {
								uci.set('zte_mesh', 'global', 'smart_connect', '1');
								uci.set('zte_mesh', 'global', 'ssid', pkt.ssid);
								uci.set('zte_mesh', 'global', 'key', pkt.key || '');
								uci.set('zte_mesh', 'global', 'encryption', pkt.encryption || 'psk2');
								uci.delete('zte_mesh', 'global', 'ssid_5g');
								uci.delete('zte_mesh', 'global', 'key_5g');
								uci.delete('zte_mesh', 'global', 'encryption_5g');
							}
							const nsec = `node_${sanitize_uci_sec(state.node_id)}`;
							if (uci.get('zte_mesh', nsec))
								uci.delete('zte_mesh', nsec, 'ssid_override');
						}
					}
					uci.commit('zte_mesh');
					if (was_uncfg) {
						set_temp_dhcp_hold(false);
						const nu = cursor();
						if (nu.load('dhcp')) {
							if (!nu.get('dhcp', 'lan'))
								nu.set('dhcp', 'lan', 'dhcp');
							nu.set('dhcp', 'lan', 'ignore', '1');
							nu.set('dhcp', 'lan', 'dhcpv4', 'disabled');
							nu.set('dhcp', 'lan', 'ra', 'disabled');
							nu.set('dhcp', 'lan', 'dhcpv6', 'disabled');
							nu.set('dhcp', 'lan', 'ndp', 'disabled');
							nu.commit('dhcp');
							system('/etc/init.d/dnsmasq reload >/dev/null 2>&1 &');
						}
						if (nu.load('network') && nu.get('network', 'lan', 'proto') != 'dhcp') {
							nu.set('network', 'lan', 'proto', 'dhcp');
							nu.delete('network', 'lan', 'ipaddr');
							nu.delete('network', 'lan', 'netmask');
							nu.commit('network');
							system('(/etc/init.d/network reload; ifup lan) >/dev/null 2>&1 &');
						}
					}
					load_config();
					if (was_pairing) {
						state.pair_mode = 'idle';
						state.pair_until = 0;
						set_wps_led('solid5s');
						record_pair_progress(3, 'EasyMesh', smac, 'wsc_m2_applied',
							sprintf('已应用上级 EasyMesh 主路由 (%s) 下发的 %s 无线配置', smac, pkt.ssid));
						sync_transport_config({ pair_sec: 0 });
					}
					apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
				}
			} else if (ev == 'slave_radio_cfg' && state.role == 'agent' && type(pkt) == 'object') {
				const b = (pkt.band == '6g') ? 'band_6g' : ((pkt.band == '5g') ? 'band_5g' : 'band_2g');
				const sec = `node_${sanitize_uci_sec(state.node_id)}`;
				const uci = cursor();
				uci.load('zte_mesh');
				uci.set('zte_mesh', sec, 'node');
				uci.set('zte_mesh', sec, 'node_id', state.node_id);
				if (pkt.channel > 0)
					uci.set('zte_mesh', sec, `${b}_channel`, '' + pkt.channel);
				if (pkt.txpower > 0)
					uci.set('zte_mesh', sec, `${b}_txpower`, '' + pkt.txpower);
				uci.commit('zte_mesh');
				load_config();
				apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
				bus_call('zte.mesh.net', 'i1905_action', { cmd: 'oper_chan_report' });
			} else if (ev == 'slave_policy_cfg' && state.role == 'agent' && type(pkt) == 'object') {
				const uci = cursor();
				if (uci.load('zte_mesh')) {
					let dirty = false;
					if (pkt.roam_rssi_2g < -30 && pkt.roam_rssi_2g >= -95 && pkt.roam_rssi_2g != state.cfg.roam_rssi_2g) {
						uci.set('zte_mesh', 'global', 'roam_rssi_2g', '' + pkt.roam_rssi_2g);
						dirty = true;
					}
					if (pkt.roam_rssi_5g < -30 && pkt.roam_rssi_5g >= -95 && pkt.roam_rssi_5g != state.cfg.roam_rssi_5g) {
						uci.set('zte_mesh', 'global', 'roam_rssi_5g', '' + pkt.roam_rssi_5g);
						dirty = true;
					}
					if (+(pkt.primary_vid || 0) > 0 && +(pkt.primary_vid) != +(state.cfg.primary_vid || 0)) {
						uci.set('zte_mesh', 'global', 'primary_vid', '' + (+pkt.primary_vid));
						dirty = true;
					}
					if (dirty) {
						uci.commit('zte_mesh');
						load_config();
					}
				}
			} else if (ev == 'slave_steer_req' && state.role == 'agent' && type(pkt) == 'object') {
				const st_mac = lc('' + (pkt.sta || ''));
				const cur_b = lc('' + (pkt.bssid || ''));
				const tgt_b = lc('' + (pkt.target_bssid || ''));
				let vap_obj = state.local_client_vap[st_mac] || '';
				if (!length(vap_obj)) {
					for (let name in bus_list()) {
						if (index(name, 'hostapd.') != 0 || name == 'hostapd.zmesh_bh_ap')
							continue;
						const vi = detect_hostapd_vap_info(name, substr(name, 8));
						if (vi.bssid == cur_b) { vap_obj = name; break; }
					}
				}
				let btm_status = 1;
				if (length(vap_obj) && is_valid_mac_colon(st_mac)) {
					const req_args = {
						addr: st_mac,
						abridged: pkt.abridged !== false,
						disassociation_imminent: !!pkt.disassoc_imminent,
						disassociation_timer: +(pkt.disassoc_timer || (pkt.disassoc_imminent ? 100 : 0))
					};
					if (is_valid_mac_colon(tgt_b) && tgt_b != '00:00:00:00:00:00') {
						const nr_hex = sprintf('%s00000000%02x%02x07',
							sanitize_hex_mac(tgt_b),
							+(pkt.opclass || 115) & 0xff,
							+(pkt.channel || 36) & 0xff);
						req_args.neighbors = [ nr_hex ];
					}
					const brc = bus_call(vap_obj, 'bss_transition_request', req_args);
					btm_status = (brc != null) ? 0 : 1;
				}
				if (is_valid_mac_colon(cur_b) && is_valid_mac_colon(st_mac)) {
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'btm_report',
						cur_bssid: cur_b,
						sta_mac: st_mac,
						status: btm_status,
						target_bssid: is_valid_mac_colon(tgt_b) ? tgt_b : ''
					});
				}
			} else if (ev == 'slave_assoc_ctrl' && state.role == 'agent' && type(pkt) == 'object') {
				const st_mac = lc('' + (pkt.sta || ''));
				const tgt_bss = lc('' + (pkt.bssid || ''));
				const vsec = +(pkt.validity_sec || 30);
				if (is_valid_mac_colon(st_mac)) {
					/* E6-109 Counter-Proof: Short roam-mask blocks (<300s) set ban_time with deauth:false */
					const force_deauth = (vsec >= 300);
					for (let name in bus_list()) {
						if (index(name, 'hostapd.') != 0 || name == 'hostapd.zmesh_bh_ap')
							continue;
						if (is_valid_mac_colon(tgt_bss)) {
							const vi = detect_hostapd_vap_info(name, substr(name, 8));
							if (vi.bssid != tgt_bss)
								continue;
						}
						bus_call(name, 'del_client', {
							addr: st_mac,
							reason: 5,
							deauth: force_deauth,
							ban_time: pkt.block ? (vsec * 1000) : 0
						});
					}
				}
			} else if (ev == 'slave_bh_steer' && state.role == 'agent' && type(pkt) == 'object') {
				const tbss = lc('' + (pkt.target_bssid || ''));
				if (is_valid_mac_colon(tbss) && length(state.cfg.bsta_ssid || '') > 0) {
					const uci = cursor();
					if (uci.load('wireless') && uci.get('wireless', 'zmesh_bsta')) {
						uci.set('wireless', 'zmesh_bsta', 'bssid', tbss);
						uci.commit('wireless');
						system('/sbin/wifi reload >/dev/null 2>&1 &');
					}
				}
			} else if (ev == 'slave_cmd' && state.role == 'agent') {
				if (pkt.cmd == 'reboot')
					system('/sbin/reboot >/dev/null 2>&1 &');
				else if (pkt.cmd == 'led_on') {
					state.remote_led_muted = false;
					set_panel_leds(true, false);
				} else if (pkt.cmd == 'led_off') {
					state.remote_led_muted = true;
					set_panel_leds(false, false);
				}
			} else if (ev == 'port_link_change') {
				check_backhaul_loop_guard();
				if (state.role == 'agent' && state.cfg.enabled) {
					bus_call('zte.mesh.net', 'send', {
						dst_ip: state.controller_ip || '239.255.76.15',
						payload: sprintf('%J', build_self_report())
					});
				}
			}
			return { ok: true };
		}
	},

	on_frame: {
		args: { src_ip: '', src_mac: '', pair_mode: false, payload: '' },
		call: function(req) {
			let pkt;
			try { pkt = json(req.args.payload); } catch (e) { return { ok: false }; }
			if (type(pkt) != 'object' || pkt.node_id == state.node_id)
				return { ok: true };

			if (pkt.type == 'pair_req') {
				if ((state.role == 'controller' || state.role == 'master') && req.args.pair_mode) {
					bus_call('zte.mesh.net', 'send', {
						dst_ip: req.args.src_ip,
						payload: sprintf('%J', {
							type: 'pair_offer',
							node_id: state.node_id,
							token: state.cfg.mesh_token,
							profile: state.cfg
						})
					});
				}
				return { ok: true };
			}
			if (pkt.type == 'pair_offer') {
				if (state.role != 'controller' && state.role != 'master' && req.args.pair_mode) {
					apply_agent_network({
						token: pkt.token,
						controller_id: pkt.node_id,
						controller_ip: req.args.src_ip,
						ver: 1,
						profile: pkt.profile
					}, pkt.node_id, 'br-lan');
				}
				return { ok: true };
			}

			if (req.args.pair_mode)
				return { ok: false };

			const rx_ip = (req.args.src_ip && req.args.src_ip != '0.0.0.0') ? req.args.src_ip : '';

			if ((pkt.type == 'beacon' || pkt.type == 'report_ack') && state.role == 'agent') {
				state.controller_id = pkt.node_id;
				state.last_ctrl_seen_ts = mono_time();
				state.ctrl_ever_seen = true;
				if (length(rx_ip))
					state.controller_ip = rx_ip;
				confirm_agent_onboarding();
				check_backhaul_loop_guard();
				if (type(pkt.rrm_nr) == 'array')
					apply_rrm_neighbors(pkt.rrm_nr);
				if (state.pending_cfg_ver > state.acked_cfg_ver) {
					state.acked_cfg_ver = state.pending_cfg_ver;
					state.tx_status = 'synced';
					unlink(WIRELESS_PENDING_SENTINEL);
					if (state.rollback_timer)
						state.rollback_timer.cancel();
				}
			} else if (pkt.type == 'report' && (state.role == 'controller' || state.role == 'master')) {
				const now = mono_time();
				const pid = lc('' + pkt.node_id);
				const first_or_pending = (!state.peers[pid] || pkt.tx_status == 'applying');
				pkt.ip = length(rx_ip) ? rx_ip : (pkt.ip || state.peers[pid]?.ip || '');
				pkt.last_seen = now;
				pkt.online = true;
				for (let oid, opeer in state.peers) {
					if (oid == pid)
						continue;
					if ((length(pkt.ip) > 0 && pkt.ip != '0.0.0.0' && opeer.ip == pkt.ip) ||
					    is_same_device_mac(opeer.br_mac || '', pkt.br_mac || ''))
						delete state.peers[oid];
				}
				const ov = state.cfg.overrides[pid];
				if (ov?.alias) pkt.alias = ov.alias;
				if (type(pkt.clients) == 'array') {
					for (let c in pkt.clients) {
						const m = lc('' + (c?.mac ?? ''));
						if (!is_valid_mac_colon(m))
							continue;
						const prev = state.client_owner[m];
						const age = +(c?.online_sec || 0);
						if (peer_claim_outdated(m, age))
							continue;
						if ((prev && prev.node_id != pkt.node_id) || state.local_clients[m]) {
							delete state.local_clients[m];
							npu_roam_flush(m, 'br-lan', false);
							if (prev && prev.node_id != state.node_id && prev.node_id != pkt.node_id)
								broadcast_roam_notify(m, pkt.node_id, c?.ifname || '', age);
						}
						state.client_owner[m] = { node_id: pkt.node_id, ifname: '' + (c?.ifname || ''), ts: now,
									  since: (age > 0) ? now - age : null };
					}
				}
				state.peers[pid] = pkt;

				if (first_or_pending && length(rx_ip) > 0) {
					bus_call('zte.mesh.net', 'send', {
						dst_ip: rx_ip,
						payload: sprintf('%J', {
							type: 'report_ack',
							node_id: state.node_id,
							ts: now
						})
					});
				}
			} else if (pkt.type == 'roam_notify') {
				const m = lc('' + (pkt.sta_mac ?? ''));
				const owner = '' + (pkt.owner_id || pkt.node_id || '');
				if (is_valid_mac_colon(m) && length(owner) > 0 && owner != state.node_id) {
					const prev = state.client_owner[m];
					const age = +(pkt.assoc_age || 0);
					if ((!prev || prev.node_id != owner || state.local_clients[m]) &&
					    !peer_claim_outdated(m, age)) {
						const now = mono_time();
						delete state.local_clients[m];
						state.client_owner[m] = { node_id: owner, ifname: '' + (pkt.ifname || ''), ts: now,
									  since: (age > 0) ? now - age : null };
						npu_roam_flush(m, 'br-lan', false);
					}
				}
			} else if (pkt.type == 'cfg_push' && state.role == 'agent' && pkt.profile) {
				if (length(state.controller_id) == 12 && length(pkt.controller_id || '') == 12 &&
				    sanitize_hex_mac(pkt.controller_id) != state.controller_id)
					return { ok: false };
				state.last_ctrl_seen_ts = mono_time();
				state.ctrl_ever_seen = true;
				state.pending_cfg_ver = +pkt.ver;
				const uci = cursor();
				if (uci.load('zte_mesh')) {
					persist_agent_profile_uci(uci, pkt.profile, false);
					uci.commit('zte_mesh');
					load_config();
				}
				const my_ov = (type(pkt.profile.overrides) == 'object') ?
					      (pkt.profile.overrides[state.node_id] || {}) :
					      (state.cfg.overrides[state.node_id] || {});
				apply_local_wireless(state.cfg, my_ov, true);
			} else if (pkt.type == 'node_cmd' && pkt.target == state.node_id) {
				const do_persist = (pkt.persist !== false);
				if (pkt.cmd == 'reboot')
					system('/sbin/reboot >/dev/null 2>&1 &');
				else if (pkt.cmd == 'led_on') {
					state.remote_led_muted = false;
					if (do_persist || state.cfg.led_enabled)
						set_panel_leds(true, do_persist);
				} else if (pkt.cmd == 'led_off') {
					if (!do_persist)
						state.remote_led_muted = true;
					set_panel_leds(false, do_persist);
				} else if (pkt.cmd == 'locate') {
					locate_panel_leds(5);
				} else if (pkt.cmd in [ 'reboot_onu', 'isolate_onu', 'unisolate_onu' ]) {
					const oid = +(pkt.onu_id ?? -1);
					if (oid >= 0)
						bus_call('zte.fttr', 'action', { onu_id: oid, cmd: pkt.cmd });
				} else if (pkt.cmd == 'sysupgrade') {
					const u = trim('' + (pkt.url || ''));
					const s256 = lc(trim('' + (pkt.sha256 || '')));
					const keep = (pkt.keep_cfg !== false);
					if (match(u, /^http:\/\/[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+:17619\/fw\/[0-9a-f]{16,64}$/) &&
					    match(s256, /^[0-9a-f]{64}$/)) {
						const flag = keep ? '' : '-n';
						const sh = sprintf(
							"(rm -f /tmp/zte_mesh_agent_fw.bin && " +
							"(wget -q -T 60 -O /tmp/zte_mesh_agent_fw.bin '%s' || curl -fsS --max-time 60 -o /tmp/zte_mesh_agent_fw.bin '%s') && " +
							"got=$(sha256sum /tmp/zte_mesh_agent_fw.bin | awk '{print $1}') && " +
							"[ \"$got\" = '%s' ] && sysupgrade -T /tmp/zte_mesh_agent_fw.bin >/dev/null 2>&1 && " +
							"sleep 2 && sysupgrade %s /tmp/zte_mesh_agent_fw.bin; " +
							"rm -f /tmp/zte_mesh_agent_fw.bin) >/dev/null 2>&1 &",
							u, u, s256, flag);
						system(sh);
					}
				}
			} else if (pkt.type == 'client_cmd' && (!pkt.target || pkt.target == state.node_id)) {
				const cm = lc('' + (pkt.mac || ''));
				if (is_valid_mac_colon(cm)) {
					if (pkt.cmd == 'kick' || pkt.cmd == 'ban') {
						const bms = (pkt.cmd == 'ban') ? 60000 : 10000;
						if (state.hal.custom_telemetry && type(state.hal.kick_client) == 'function') {
							state.hal.kick_client(null, cm);
						} else {
							for (let name in bus_list()) {
								if (index(name, 'hostapd.') == 0 && name != 'hostapd.zmesh_bh_ap')
									bus_call(name, 'del_client', { addr: cm, reason: 5, deauth: true, ban_time: bms });
							}
						}
					} else if (pkt.cmd == 'steer') {
						const vap_obj = state.local_client_vap[cm];
						const btm_args = { addr: cm, abridged: true, disassoc_imminent: true, disassoc_timer: 100 };
						if (is_valid_mac_colon(pkt.target_bssid || '')) {
							const tb = lc(pkt.target_bssid);
							for (let nr in state.rrm_neighbors) {
								if (type(nr) == 'array' && lc('' + (nr[0] || '')) == tb && length('' + (nr[2] || '')) >= 24) {
									btm_args.neighbors = [ '' + nr[2] ];
									break;
								}
							}
						}
						if (vap_obj) {
							bus_call(vap_obj, 'bss_transition_request', btm_args);
						} else {
							for (let name in bus_list()) {
								if (index(name, 'hostapd.') == 0 && name != 'hostapd.zmesh_bh_ap')
									bus_call(name, 'bss_transition_request', btm_args);
							}
						}
					}
				}
			}
			return { ok: true };
		}
	},

	roam_flush: {
		args: { mac: '', ifname: '', all_backhaul: false },
		call: function(req) {
			const m = lc('' + (req.args?.mac ?? ''));
			const ifn = '' + (req.args?.ifname ?? '');
			const all_bh = !!req.args?.all_backhaul;
			const rc = npu_roam_flush(m, ifn, all_bh);
			if (!all_bh && is_valid_mac_colon(m))
				broadcast_roam_notify(m, state.node_id, ifn);
			return rc;
		}
	},

	sync_all: {
		call: function() {
			detect_identity();
			load_config();
			push_config_to_agents();
			return { ok: true };
		}
	},

	enroll_ext_ap: {
		args: { mac: '', vendor: '', model: '', proto: '' },
		call: function(req) {
			const mac_lc = lc(trim('' + (req.args?.mac ?? '')));
			if (!is_valid_mac_colon(mac_lc))
				return { ok: false, error: 'MAC 地址格式无效' };
			const vnd = trim('' + (req.args?.vendor ?? '')) || l2_gen.classify_oui(mac_lc);
			const mdl = trim('' + (req.args?.model ?? '')) || (vnd + ' 通用 L2 节点');
			const proto = 'ext-ap';
			const ok = persist_enrolled_peer(mac_lc, vnd == 'Unknown' ? 'OEM' : vnd, proto, mdl);
			if (ok) {
				record_pair_progress(3, vnd == 'Unknown' ? 'OEM' : vnd, mac_lc, 'ext_ap_enrolled',
					sprintf('已将第三方节点 (%s / %s) 纳入 Mesh 拓扑管理', mdl, mac_lc));
			}
			return { ok: ok, mac: mac_lc, proto: proto };
		}
	},

	node_action: {
		args: { target: '', cmd: '', onu_id: -1, olt_node_id: '' },
		call: function(req) {
			invalidate_status_cache(false);
			const t = lc('' + (req.args?.target ?? ''));
			const cmd = '' + (req.args?.cmd ?? '');

			if (cmd == 'remove_node') {
				if (!length(t) || t == state.node_id)
					return { ok: false, error: '无法删除本机主控节点' };

				/* 1. Delete any persisted per-node override AND enrolled whitelist entry in zte_mesh (S2-PRE-16) */
				const uci = cursor();
				if (uci.load('zte_mesh')) {
					const del_secs = [];
					const sec_direct = `node_${sanitize_uci_sec(t)}`;
					const enr_direct = `enr_${sanitize_uci_sec(t)}`;
					uci.foreach('zte_mesh', 'node', (s) => {
						const sid = lc('' + (s.node_id || s['.name'] || ''));
						if (s['.name'] == sec_direct || sid == t)
							push(del_secs, s['.name']);
					});
					uci.foreach('zte_mesh', 'enrolled', (s) => {
						const sid = sanitize_hex_mac(s.node_id || s.mac || s['.name'] || '');
						if (s['.name'] == enr_direct || sid == t)
							push(del_secs, s['.name']);
					});
					if (length(del_secs) > 0) {
						for (let sn in del_secs)
							uci.delete('zte_mesh', sn);
						uci.commit('zte_mesh');
					}
				}

				/* 2. FTTR slave ONU cleanup */
				if (index(t, 'fttr-') == 0) {
					const sn_uc = uc(substr(t, 5));
					const fuci = cursor();
					if (length(sn_uc) > 0 && fuci.load('zte_fttr')) {
						const fdel = [];
						fuci.foreach('zte_fttr', 'onu', (s) => {
							if (uc('' + (s.sn || '')) == sn_uc)
								push(fdel, s['.name']);
						});
						if (length(fdel) > 0) {
							for (let fn in fdel)
								fuci.delete('zte_fttr', fn);
							fuci.commit('zte_fttr');
						}
					}
					bus_call('zte.fttr', 'reload');
					load_config();
					return { ok: true };
				}

				/* 3. ZWRT L3 peer + 1905.1/LLDP peer table + zmesh_bh_ap STA kick + caches cleanup */
				const old_peer = state.peers[t];
				const old_enr = state.cfg.enrolled?.[t];
				const old_mac = lc('' + (old_peer?.br_mac || old_peer?.al_mac || old_enr?.mac || format_colon_mac(t) || ''));
				if (old_peer)
					delete state.peers[t];
				if (state.cfg.enrolled)
					delete state.cfg.enrolled[t];
				delete state.i1905_radio_pushed[t];
				delete state.i1905_prev_pwr_ov[t];
				delete state.i1905_prev_radio_ov[t];
				delete state.i1905_blocked_macs[t];
				delete state.tp_json_cache[t];
				if (state.peer_port_cache && length(old_mac))
					delete state.peer_port_cache[old_mac];
				for (let cm, owner in state.client_owner) {
					if (lc('' + (owner?.node_id || '')) == t)
						delete state.client_owner[cm];
				}
				const mac_colon = is_valid_mac_colon(old_mac) ? old_mac : format_colon_mac(t);
				if (length(mac_colon) == 17) {
					bus_call('zte.mesh.net', 'i1905_action', { cmd: 'forget_peer', dst_mac: mac_colon });
					const bh_sta = find_matching_bh_sta(mac_colon);
					if (bh_sta?.mac) {
						bus_call('hostapd.zmesh_bh_ap', 'del_client', {
							addr: bh_sta.mac,
							reason: 3,
							deauth: true,
							ban_time: 10000
						});
						delete state.bh_ap_stas[bh_sta.mac];
					}
				}

				load_config();
				return { ok: true };
			}

			if (index(t, 'fttr-') == 0 || cmd in [ 'reboot_onu', 'isolate_onu', 'unisolate_onu' ]) {
				const oid = +(req.args?.onu_id ?? -1);
				const fcmd = (cmd == 'reboot') ? 'reboot_onu' : cmd;
				const olt_id = lc('' + (req.args?.olt_node_id ?? ''));
				if (oid < 0)
					return { ok: false, error: '无效的 FTTR ONU ID' };
				if (length(olt_id) && olt_id != state.node_id) {
					const olt_peer = state.peers[olt_id];
					if (olt_peer) {
						return bus_call('zte.mesh.net', 'send', {
							dst_ip: (olt_peer.ip && olt_peer.ip != '0.0.0.0') ? olt_peer.ip : '239.255.76.15',
							also_l2: true,
							payload: sprintf('%J', { type: 'node_cmd', target: olt_id, cmd: fcmd, onu_id: oid, persist: true })
						}) || { ok: false };
					}
					return { ok: false, error: '目标上级 FTTR 中继节点离线' };
				}
				return bus_call('zte.fttr', 'action', { onu_id: oid, cmd: fcmd }) || { ok: false };
			}

			if (cmd == 'all_leds_on' || cmd == 'all_leds_off') {
				const en = (cmd == 'all_leds_on');
				if (en)
					state.remote_led_muted = false;
				set_panel_leds(en, true);
				broadcast_cluster_led_state(en, true, true);
				return { ok: true };
			}

			if (t == state.node_id) {
				if (cmd == 'locate')
					locate_panel_leds(5);
				else if (cmd == 'led_on') {
					state.remote_led_muted = false;
					set_panel_leds(true, true);
				} else if (cmd == 'led_off')
					set_panel_leds(false, true);
				else if (cmd == 'reboot')
					system('/sbin/reboot >/dev/null 2>&1 &');
				return { ok: true };
			}

			const peer = state.peers[t];
			if (peer) {
				if (cmd == 'led_on') { peer.light_state = 1; peer.led_state = 'on'; }
				else if (cmd == 'led_off') { peer.light_state = 0; peer.led_state = 'off'; }
				return bus_call('zte.mesh.net', 'send', {
					dst_ip: (peer.ip && peer.ip != '0.0.0.0') ? peer.ip : '239.255.76.15',
					also_l2: true,
					payload: sprintf('%J', { type: 'node_cmd', target: t, cmd: cmd, persist: true })
				}) || { ok: false };
			}

			const mac_colon = format_colon_mac(t);
			if (length(mac_colon) == 17) {
				const enr = state.cfg.enrolled?.[t];
				let is_tp = (enr?.vendor == 'TP-Link' || enr?.proto == 'tplink-easymesh');
				let is_zte = (enr?.vendor == 'ZTE' || enr?.proto == 'zte-1905');
				const p1905 = bus_call('zte.mesh.net', 'peers_1905');
				if (type(p1905?.peers) == 'array') {
					for (let p in p1905.peers) {
						if (lc('' + p.node_id) == t || lc('' + p.al_mac) == mac_colon) {
							if (p.is_tplink_ez || p.vendor == 'TP-Link') is_tp = true;
							if (p.is_zte_oem || p.vendor == 'ZTE') is_zte = true;
							break;
						}
					}
				}
				if (is_tp) {
					if (cmd == 'reboot')
						return bus_call('zte.mesh.net', 'i1905_action', { cmd: 'tp_reboot', dst_mac: mac_colon }) || { ok: false };
					if (cmd == 'led_on' || cmd == 'locate')
						return bus_call('zte.mesh.net', 'i1905_action', { cmd: 'tp_light_on', dst_mac: mac_colon }) || { ok: false };
					if (cmd == 'led_off')
						return bus_call('zte.mesh.net', 'i1905_action', { cmd: 'tp_light_off', dst_mac: mac_colon }) || { ok: false };
				}
				if (is_zte) {
					if (cmd == 'reboot')
						return bus_call('zte.mesh.net', 'i1905_action', { cmd: 'zte_reboot', dst_mac: mac_colon }) || { ok: false };
					if (cmd == 'led_on' || cmd == 'locate')
						return bus_call('zte.mesh.net', 'i1905_action', { cmd: 'zte_light_on', dst_mac: mac_colon }) || { ok: false };
					if (cmd == 'led_off')
						return bus_call('zte.mesh.net', 'i1905_action', { cmd: 'zte_light_off', dst_mac: mac_colon }) || { ok: false };
				}
				return { ok: false, error: '该子路由协议暂不支持远程灯光或重启控制' };
			}
			return { ok: false, error: '未找到目标节点' };
		}
	},

	upgrade_status: {
		args: {},
		call: function() {
			const raw = readfile(FW_STATE_PATH);
			if (!raw || !length(trim(raw)))
				return { ok: true, active: false, stage: 'idle', progress: 0 };
			let st = null;
			try { st = json(raw); } catch (e) { st = null; }
			if (type(st) != 'object')
				return { ok: true, active: false, stage: 'idle', progress: 0 };
			if (st.active && (time() - +(st.ts || 0)) > 180) {
				st.active = false;
				st.stage = 'error';
				st.error = '升级任务超时未响应';
			}
			return { ok: true, ...st };
		}
	},

	node_upgrade: {
		args: { target: '', keep_cfg: true, password: '', dry_run: false },
		call: function(req) {
			const t = lc(replace('' + (req.args?.target ?? ''), /[^0-9a-zA-Z_-]/g, ''));
			const keep_cfg = (req.args?.keep_cfg !== false);
			const pwd = '' + (req.args?.password ?? '');
			const dry_run = !!req.args?.dry_run;
			if (!length(t) || length(t) > 48)
				return { ok: false, error: '目标节点 ID 无效' };

			/* Guard against concurrent upgrades */
			const prev_raw = readfile(FW_STATE_PATH);
			if (prev_raw) {
				let prev = null;
				try { prev = json(prev_raw); } catch (e) { prev = null; }
				if (prev?.active && (time() - +(prev.ts || 0)) < 150)
					return { ok: false, error: '已有节点固件升级正在进行中，请等待完成' };
			}

			let fw_size = 0;
			if (!dry_run) {
				const fst = stat(FW_UPLOAD_PATH);
				if (!fst || fst.type != 'file')
					return { ok: false, error: '未检测到已上传的固件文件，请先上传固件' };
				fw_size = +(fst.size || 0);
				if (fw_size < 65536 || fw_size > 100663296) {
					unlink(FW_UPLOAD_PATH);
					return { ok: false, error: '固件文件大小异常（需在 64 KB ~ 96 MB 之间）' };
				}
			}

			/* Case 1: Local Master / Controller self-upgrade */
			if (t == state.node_id) {
				if (dry_run) {
					return { ok: true, stage: 'done', proto: 'zwrt', message: '本机 sysupgrade 升级接口就绪（未刷写）' };
				}
				const p = popen('sysupgrade -T ' + FW_UPLOAD_PATH + ' 2>&1', 'r');
				const out = p ? trim('' + (p.read('all') || '')) : '';
				const rc = p ? p.close() : 1;
				if (rc != 0) {
					unlink(FW_UPLOAD_PATH);
					return { ok: false, error: '固件校验失败: ' + (length(out) ? substr(out, 0, 180) : '非法的 OpenWrt/ZWRT 升级包') };
				}
				writefile(FW_STATE_PATH, sprintf('%J\n', {
					node_id: t, proto: 'zwrt', stage: 'flashing', active: false, ok: true,
					progress: 100, sent_bytes: fw_size, total_bytes: fw_size, wait_time: 120,
					message: '主路由固件校验通过，即将开始写入并重启（约 120 秒），请勿断电',
					error: '', ts: time()
				}));
				const flag = keep_cfg ? '' : '-n';
				system(sprintf('(sleep 2; sysupgrade %s %s) >/dev/null 2>&1 &', flag, FW_UPLOAD_PATH));
				return { ok: true, stage: 'flashing', wait_time: 120, message: '主路由固件校验通过，正在刷写并重启' };
			}

			/* Case 2: ZWRT Agent peer upgrade via ephemeral local HTTP pull */
			const peer = state.peers[t];
			if (peer) {
				if (peer.online === false || !length(peer.ip || '') || peer.ip == '0.0.0.0') {
					if (!dry_run) unlink(FW_UPLOAD_PATH);
					return { ok: false, error: '目标 ZWRT 子节点离线或缺少局域网 IP' };
				}
				if (dry_run)
					return { ok: true, stage: 'done', proto: 'zwrt', message: sprintf('ZWRT 子节点 %s (%s) 升级通道就绪（未刷写）', t, peer.ip) };
				if (!access(FW_HELPER_BIN)) {
					unlink(FW_UPLOAD_PATH);
					return { ok: false, error: '缺少升级辅助组件 zte-mesh-upgrade' };
				}
				const local_ip = trim('' + (state.controller_ip || state.ip || ''));
				if (!match(local_ip, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/)) {
					unlink(FW_UPLOAD_PATH);
					return { ok: false, error: '无法确定主路由局域网 IP，无法下发固件' };
				}
				const sp = popen('sha256sum ' + FW_UPLOAD_PATH + " | awk '{print $1}'", 'r');
				const sha256 = sp ? lc(trim('' + (sp.read('all') || ''))) : '';
				if (sp) sp.close();
				if (!match(sha256, /^[0-9a-f]{64}$/)) {
					unlink(FW_UPLOAD_PATH);
					return { ok: false, error: '计算固件 SHA256 失败' };
				}
				const tok = substr(sha256, 0, 24) + sprintf('%08x', time() & 0xffffffff);
				system(sprintf('%s serve %s 17619 %s %s 90 >/dev/null 2>&1 &',
					FW_HELPER_BIN, local_ip, tok, FW_UPLOAD_PATH));
				const url = sprintf('http://%s:17619/fw/%s', local_ip, tok);
				const send_res = bus_call('zte.mesh.net', 'send', {
					dst_ip: peer.ip,
					also_l2: false,
					payload: sprintf('%J', {
						type: 'node_cmd', target: t, cmd: 'sysupgrade',
						url: url, sha256: sha256, keep_cfg: keep_cfg
					})
				});
				if (!send_res?.ok) {
					return { ok: false, error: '向 ZWRT 子节点下发升级指令失败' };
				}
				writefile(FW_STATE_PATH, sprintf('%J\n', {
					node_id: t, proto: 'zwrt', stage: 'flashing', active: false, ok: true,
					progress: 100, sent_bytes: fw_size, total_bytes: fw_size, wait_time: 150,
					message: '已通知 ZWRT 子节点拉取并校验固件，预计约 150 秒后重启上线',
					error: '', ts: time()
				}));
				return { ok: true, stage: 'flashing', wait_time: 150, message: '已向 ZWRT 子节点下发升级任务' };
			}

			/* Case 3: TP-Link EasyMesh RE local HTTP/80 streaming upgrade */
			const snap = assemble_topology_snapshot();
			let target_node = null;
			for (let n in (snap?.nodes || [])) {
				if (lc('' + (n.node_id || '')) == t) {
					target_node = n;
					break;
				}
			}
			if (!target_node) {
				if (!dry_run) unlink(FW_UPLOAD_PATH);
				return { ok: false, error: '未找到目标节点' };
			}
			const is_tp = (target_node.proto == 'tplink-easymesh' || target_node.vendor == 'TP-Link');
			const target_ip = trim('' + (target_node.ip || ''));
			if (!is_tp) {
				if (!dry_run) unlink(FW_UPLOAD_PATH);
				return { ok: false, error: '该节点协议暂不支持统一固件升级' };
			}
			if (!match(target_ip, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/)) {
				if (!dry_run) unlink(FW_UPLOAD_PATH);
				return { ok: false, error: '未解析到 TP-Link 节点的局域网 IP 地址，请确认节点在线' };
			}
			if (!access(FW_HELPER_BIN)) {
				if (!dry_run) unlink(FW_UPLOAD_PATH);
				return { ok: false, error: '缺少升级辅助组件 zte-mesh-upgrade' };
			}

			let pass_arg = '';
			unlink(FW_PASS_TMP);
			if (length(pwd) > 0) {
				writefile(FW_PASS_TMP, pwd);
				chmod(FW_PASS_TMP, 0600);
				pass_arg = ' ' + FW_PASS_TMP;
			}

			if (dry_run) {
				const rc = system(sprintf('%s tp-check %s %s %s%s >/dev/null 2>&1',
					FW_HELPER_BIN, t, target_ip, FW_STATE_PATH, pass_arg));
				const st_raw = readfile(FW_STATE_PATH);
				let st = null;
				try { st = st_raw ? json(st_raw) : null; } catch (e) { st = null; }
				return (rc == 0 && st?.ok) ?
					{ ok: true, ...st } :
					{ ok: false, error: st?.error || 'TP-Link 节点升级通道探针失败', ...(st || {}) };
			}

			writefile(FW_STATE_PATH, sprintf('%J\n', {
				node_id: t, proto: 'tplink-easymesh', stage: 'auth', active: true, ok: false,
				progress: 2, sent_bytes: 0, total_bytes: fw_size, wait_time: 0,
				message: '正在启动 TP-Link 节点固件推送任务...', error: '', ts: time()
			}));
			system(sprintf('%s tp %s %s %s %s%s >/dev/null 2>&1 &',
				FW_HELPER_BIN, t, target_ip, FW_UPLOAD_PATH, FW_STATE_PATH, pass_arg));
			return { ok: true, active: true, stage: 'auth', message: '已开始向 TP-Link 节点推送固件' };
		}
	},

	client_action: {
		args: { mac: '', action: '', node_id: '', cur_bssid: '', target_bssid: '', target_node_id: '', pinned_band: '', channel: 0, ban_sec: 60, alias: '' },
		call: function(req) {
			invalidate_status_cache(false);
			const cm = lc(trim('' + (req.args?.mac ?? '')));
			const act = '' + (req.args?.action ?? '');
			if (!is_valid_mac_colon(cm))
				return { ok: false, error: '终端 MAC 地址格式无效' };

			if (act == 'set_alias') {
				const al = utf8_truncate(trim('' + (req.args?.alias ?? '')), 48);
				const sec = `alias_${sanitize_hex_mac(cm)}`;
				const uci = cursor();
				if (uci.load('zte_mesh')) {
					const has_pin = !!(state.cfg.client_pins?.[cm]);
					if (length(al) > 0) {
						uci.set('zte_mesh', sec, 'client_alias');
						uci.set('zte_mesh', sec, 'mac', cm);
						uci.set('zte_mesh', sec, 'alias', al);
						state.cfg.client_aliases[cm] = al;
					} else if (has_pin) {
						uci.delete('zte_mesh', sec, 'alias');
						delete state.cfg.client_aliases[cm];
					} else {
						uci.delete('zte_mesh', sec);
						delete state.cfg.client_aliases[cm];
					}
					uci.commit('zte_mesh');
				}
				return { ok: true, mac: cm, alias: al };
			}

			if (act == 'set_pin') {
				const pn = lc(replace('' + (req.args?.target_node_id ?? ''), /[^0-9a-zA-Z_-]/g, ''));
				const pb_raw = lc(trim('' + (req.args?.pinned_band ?? '')));
				const pb = (pb_raw in [ '2g', '5g' ]) ? pb_raw : '';
				const sec = `alias_${sanitize_hex_mac(cm)}`;
				const uci = cursor();
				if (uci.load('zte_mesh')) {
					if (length(pn) > 0 || length(pb) > 0) {
						uci.set('zte_mesh', sec, 'client_alias');
						uci.set('zte_mesh', sec, 'mac', cm);
						if (length(pn) > 0) uci.set('zte_mesh', sec, 'pinned_node', pn);
						else uci.delete('zte_mesh', sec, 'pinned_node');
						if (length(pb) > 0) uci.set('zte_mesh', sec, 'pinned_band', pb);
						else uci.delete('zte_mesh', sec, 'pinned_band');
						if (!state.cfg.client_pins) state.cfg.client_pins = {};
						state.cfg.client_pins[cm] = { node_id: pn, band: pb };
					} else {
						uci.delete('zte_mesh', sec, 'pinned_node');
						uci.delete('zte_mesh', sec, 'pinned_band');
						if (!length(state.cfg.client_aliases?.[cm] || ''))
							uci.delete('zte_mesh', sec);
						if (state.cfg.client_pins) delete state.cfg.client_pins[cm];
					}
					uci.commit('zte_mesh');
				}

				/* Immediately enforce node ACL block/unblock & steer if client is online */
				const snap = assemble_topology_snapshot();
				let tgt_node = null, cur_node = null, cur_cli = null;
				for (let n in (snap?.nodes || [])) {
					if (length(pn) > 0 && lc('' + n.node_id) == pn)
						tgt_node = n;
					for (let c in (n.clients || [])) {
						if (lc('' + c.mac) == cm) {
							cur_node = n;
							cur_cli = c;
						}
					}
				}
				const tgt_online = !!(tgt_node && tgt_node.online !== false);
				const p1905 = bus_call('zte.mesh.net', 'peers_1905');
				if (type(p1905?.peers) == 'array') {
					for (let p in p1905.peers) {
						const pid = lc('' + p.node_id);
						if (!p.wsc_provisioned && !p.is_enrolled && !state.cfg.enrolled?.[pid])
							continue;
						const should_block = (length(pn) > 0 && tgt_online && pid != pn);
						bus_call('zte.mesh.net', 'i1905_action', {
							cmd: should_block ? 'acl_block' : 'acl_unblock',
							dst_mac: p.al_mac,
							sta_mac: cm,
							validity: 120
						});
					}
				}
				/* Trigger immediate steer when target node or target band differs from current */
				const steer_node = tgt_node || cur_node;
				if (cur_node && cur_cli && steer_node && steer_node.online !== false) {
					const cur_b_lc = (cur_cli.band == '2.4G') ? '2g' : ((cur_cli.band == '5G') ? '5g' : '');
					const need_node_move = (length(pn) > 0 && lc('' + cur_node.node_id) != pn);
					const need_band_move = (length(pb) > 0 && cur_b_lc != pb);
					if (need_node_move || need_band_move) {
						let tbssid = '';
						let tch = 0;
						const want_b = (pb == '2g') ? 0 : ((pb == '5g') ? 1 : -1);
						for (let bd in (steer_node.bss_detail || [])) {
							const bdm = lc('' + (bd.bssid || ''));
							if (!is_valid_mac_colon(bdm)) continue;
							if (want_b < 0 || bd.band == want_b) {
								if (!length(cur_cli.ssid || '') || !length(bd.ssid || '') || bd.ssid == cur_cli.ssid) {
									tbssid = bdm;
									break;
								}
								if (!length(tbssid)) tbssid = bdm;
							}
						}
						if (!length(tbssid) && length(steer_node.rrm_own || []) > 0)
							tbssid = lc('' + (steer_node.rrm_own[0]?.[0] || ''));
						for (let rr in (steer_node.radios || [])) {
							if ((want_b == 0 && rr.band == '2g') || (want_b != 0 && rr.band == '5g')) {
								if (+(rr.channel || 0) > 0) tch = +rr.channel;
							}
						}
						if (length(tbssid) && tbssid != lc('' + (cur_cli.bssid || ''))) {
							const cur_al = format_colon_mac(cur_node.node_id);
							if (cur_node.node_id == state.node_id) {
								for (let hname in bus_list()) {
									if (index(hname, 'hostapd.') == 0 && hname != 'hostapd.zmesh_bh_ap')
										bus_call(hname, 'bss_transition_request', { addr: cm, abridged: true, disassociation_imminent: true, disassociation_timer: 100 });
								}
							} else if (state.peers[lc('' + cur_node.node_id)]) {
								const pr = state.peers[lc('' + cur_node.node_id)];
								bus_call('zte.mesh.net', 'send', {
									dst_ip: (pr.ip && pr.ip != '0.0.0.0') ? pr.ip : '239.255.76.15',
									also_l2: true,
									payload: sprintf('%J', { type: 'client_cmd', target: lc('' + cur_node.node_id), cmd: 'steer', mac: cm, target_bssid: tbssid, channel: tch || 36 })
								});
							} else if (length(cur_al) == 17) {
								bus_call('zte.mesh.net', 'i1905_action', {
									cmd: 'steer',
									dst_mac: cur_al,
									cur_bssid: is_valid_mac_colon(cur_cli.bssid || '') ? lc(cur_cli.bssid) : '',
									sta_mac: cm,
									target_bssid: tbssid,
									channel: tch || ((want_b == 0) ? 1 : 36)
								});
							}
						}
					}
				}
				return { ok: true, mac: cm, pinned_node: pn, pinned_band: pb };
			}

			if (act == 'ban' || act == 'unban') {
				/* PH-09c: Prevent corrupting an active MAC allowlist when user clicks quick-ban */
				if (state.cfg.acl_mode == 'allow') {
					return {
						ok: false,
						error: '当前处于 MAC 白名单准入模式，请前往“高级设置”管理允许接入列表'
					};
				}
				const is_ban = (act == 'ban');
				const uci = cursor();
				if (uci.load('zte_mesh')) {
					const next_list = [];
					for (let m in (state.cfg.acl_macs || [])) {
						if (lc('' + m) != cm) push(next_list, lc('' + m));
					}
					if (is_ban) {
						push(next_list, cm);
						uci.set('zte_mesh', 'global', 'acl_mode', 'deny');
					}
					if (length(next_list) > 0) {
						uci.set('zte_mesh', 'global', 'acl_mac', next_list);
					} else {
						uci.delete('zte_mesh', 'global', 'acl_mac');
						if (!is_ban && state.cfg.acl_mode == 'deny')
							uci.set('zte_mesh', 'global', 'acl_mode', 'disabled');
					}
					uci.commit('zte_mesh');
				}
				load_config();
				if (is_ban)
					enforce_local_acl_kicks(state.cfg);
				for (let pid, peer in state.peers) {
					bus_call('zte.mesh.net', 'send', {
						dst_ip: (peer.ip && peer.ip != '0.0.0.0') ? peer.ip : '239.255.76.15',
						also_l2: true,
						payload: sprintf('%J', { type: 'client_cmd', target: pid, cmd: act, mac: cm })
					});
				}
				const p1905 = bus_call('zte.mesh.net', 'peers_1905');
				if (type(p1905?.peers) == 'array') {
					for (let p in p1905.peers) {
						/* PH-09a: Never send unsolicited 0x8016 ACL frames to un-enrolled LAN neighbors */
						const nid_p = lc('' + (p.node_id || ''));
						if (p.is_zwrt || (!p.is_enrolled && !p.wsc_provisioned && !state.cfg.enrolled?.[nid_p]))
							continue;
						bus_call('zte.mesh.net', 'i1905_action', {
							cmd: is_ban ? 'acl_block' : 'acl_unblock',
							dst_mac: p.al_mac,
							sta_mac: cm,
							validity: 3600
						});
					}
				}
				if (state.cfg.enabled)
					push_config_to_agents();
				return { ok: true, mac: cm, action: act };
			}

			const owner_nid = lc('' + (req.args?.node_id || state.client_owner[cm]?.node_id || state.node_id));
			if (act == 'kick') {
				if (owner_nid == state.node_id) {
					if (state.hal.custom_telemetry && type(state.hal.kick_client) == 'function') {
						state.hal.kick_client(null, cm);
					} else {
						for (let name in bus_list()) {
							if (index(name, 'hostapd.') == 0 && name != 'hostapd.zmesh_bh_ap')
								bus_call(name, 'del_client', { addr: cm, reason: 5, deauth: true, ban_time: 10000 });
						}
					}
					return { ok: true };
				}
				const peer = state.peers[owner_nid];
				if (peer) {
					return bus_call('zte.mesh.net', 'send', {
						dst_ip: (peer.ip && peer.ip != '0.0.0.0') ? peer.ip : '239.255.76.15',
						also_l2: true,
						payload: sprintf('%J', { type: 'client_cmd', target: owner_nid, cmd: 'kick', mac: cm })
					}) || { ok: false };
				}
				const dmac = format_colon_mac(owner_nid);
				if (length(dmac) == 17) {
					bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'acl_block',
						dst_mac: dmac,
						sta_mac: cm,
						validity: +(req.args?.ban_sec || 30)
					});
					return bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'steer',
						dst_mac: dmac,
						cur_bssid: is_valid_mac_colon(req.args?.cur_bssid || '') ? lc(req.args.cur_bssid) : '',
						sta_mac: cm
					}) || { ok: true };
				}
				return { ok: false, error: '未找到终端所属节点' };
			}

			if (act == 'steer') {
				let tbssid = is_valid_mac_colon(req.args?.target_bssid || '') ? lc(req.args.target_bssid) : '';
				let tch = +(req.args?.channel || 0);
				const tnid = lc('' + (req.args?.target_node_id || ''));
				if (!length(tbssid) && length(tnid)) {
					if (tnid == state.node_id) {
						const sr = build_self_report();
						if (length(sr.rrm_own || []) > 0) {
							tbssid = lc('' + (sr.rrm_own[0]?.[0] || ''));
							if (tch <= 0) tch = +(state.cfg.backhaul_channel || 36);
						}
					} else if (state.peers[tnid]) {
						const pr = state.peers[tnid];
						if (length(pr.rrm_own || []) > 0)
							tbssid = lc('' + (pr.rrm_own[0]?.[0] || ''));
					} else {
						const p1905 = bus_call('zte.mesh.net', 'peers_1905');
						if (type(p1905?.peers) == 'array') {
							for (let p in p1905.peers) {
								if (lc('' + p.node_id) != tnid) continue;
								for (let bd in (p.bss_detail || [])) {
									if (bd?.band == 1 && is_valid_mac_colon(bd.bssid || '')) { tbssid = lc(bd.bssid); break; }
								}
								if (!length(tbssid) && length(p.bssids || []) > 0)
									tbssid = lc('' + p.bssids[0]);
								for (let r in (p.radios || [])) {
									if (r?.band == 1 && +(r.channel || 0) > 0) { tch = +r.channel; break; }
								}
								break;
							}
						}
					}
				}
				if (tch <= 0) tch = +(state.cfg.backhaul_channel || 36);

				if (owner_nid == state.node_id) {
					const vap_obj = state.local_client_vap[cm];
					const btm_args = { addr: cm, abridged: true, disassoc_imminent: true, disassoc_timer: 100 };
					if (length(tbssid) == 17) {
						for (let nr in state.rrm_neighbors) {
							if (type(nr) == 'array' && lc('' + (nr[0] || '')) == tbssid && length('' + (nr[2] || '')) >= 24) {
								btm_args.neighbors = [ '' + nr[2] ];
								break;
							}
						}
					}
					if (vap_obj) {
						bus_call(vap_obj, 'bss_transition_request', btm_args);
					} else {
						for (let name in bus_list()) {
							if (index(name, 'hostapd.') == 0 && name != 'hostapd.zmesh_bh_ap')
								bus_call(name, 'bss_transition_request', btm_args);
						}
					}
					return { ok: true, target_bssid: tbssid };
				}
				const peer = state.peers[owner_nid];
				if (peer) {
					return bus_call('zte.mesh.net', 'send', {
						dst_ip: (peer.ip && peer.ip != '0.0.0.0') ? peer.ip : '239.255.76.15',
						also_l2: true,
						payload: sprintf('%J', { type: 'client_cmd', target: owner_nid, cmd: 'steer', mac: cm, target_bssid: tbssid, channel: tch })
					}) || { ok: false };
				}
				const dmac = format_colon_mac(owner_nid);
				if (length(dmac) == 17) {
					return bus_call('zte.mesh.net', 'i1905_action', {
						cmd: 'steer',
						dst_mac: dmac,
						cur_bssid: is_valid_mac_colon(req.args?.cur_bssid || '') ? lc(req.args.cur_bssid) : '',
						sta_mac: cm,
						target_bssid: tbssid,
						channel: tch
					}) || { ok: false };
				}
				return { ok: false, error: '未找到终端所属节点' };
			}
			return { ok: false, error: '未知终端操作类型' };
		}
	},

	open_pair_window: {
		args: { seconds: 120 },
		call: function(req) {
			invalidate_status_cache(false);
			return start_wps_pairing(+(req.args?.seconds || 120), 'luci');
		}
	},

	reload: {
		args: { meta_only: false, radio_only: false, node_id: '' },
		call: function(req) {
			invalidate_status_cache(true);
			detect_identity();
			_identity_ts = mono_time();
			load_config();
			if (req?.args?.meta_only)
				return { ok: true };
			if (req?.args?.radio_only) {
				if (state.cfg.enabled) {
					const target_nid = lc('' + (req.args?.node_id || ''));
					if (!length(target_nid) || target_nid == state.node_id)
						apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
					if (!length(target_nid) || state.peers[target_nid]) {
						const slim_cfg = {};
						for (let k, v in state.cfg)
							if (k != 'enrolled') slim_cfg[k] = v;
						state.pending_cfg_ver++;
						state.acked_cfg_ver = state.pending_cfg_ver;
						const msg = sprintf('%J', {
							type: 'cfg_push',
							controller_id: state.node_id,
							ver: state.pending_cfg_ver,
							profile: slim_cfg
						});
						bus_call('zte.mesh.net', 'send', { dst_ip: '239.255.76.15', payload: msg });
					}
					sync_i1905_child_overrides(true, target_nid);
				}
				return { ok: true };
			}
			if (state.cfg.enabled)
				push_config_to_agents();
			else
				teardown_managed_wireless();
			return { ok: true };
		}
	}
};

detect_identity();
recover_pending_rollback();
load_config();
if (state.cfg.enabled && (state.role == 'controller' || state.role == 'master'))
	ensure_controller_lan_dhcp();
if (_ubus_conn) {
	_ubus_conn.publish('zte.mesh', ubus_methods);
	_ubus_conn.listener('wps_credentials', (ev, msg) => {
		if (type(msg) != 'object' || !length(msg.ssid || ''))
			return;
		if (state.role == 'controller' || state.role == 'master')
			return;
		if (state.pair_mode != 'agent_onboard')
			return;
		if (length(msg.ifname || '') > 0 && msg.ifname != 'zmesh_bsta')
			return;
		backup_agent_net_configs();
		const enc_raw = lc('' + (msg.encryption || 'psk2'));
		const enc = (index(enc_raw, 'sae') >= 0) ? 'sae-mixed' : ((enc_raw == 'none') ? 'none' : 'psk2');
		const uci = cursor();
		uci.load('zte_mesh');
		if (!uci.get('zte_mesh', 'global'))
			uci.set('zte_mesh', 'global', 'mesh');
		uci.set('zte_mesh', 'global', 'enabled', '1');
		uci.delete('zte_mesh', 'global', 'user_disabled');
		uci.set('zte_mesh', 'global', 'role', 'agent');
		if (state.cfg.onboard_state != 'bound')
			uci.set('zte_mesh', 'global', 'onboard_state', 'pairing');
		uci.set('zte_mesh', 'global', 'bsta_ssid', '' + msg.ssid);
		uci.set('zte_mesh', 'global', 'bsta_key', '' + (msg.key || ''));
		uci.set('zte_mesh', 'global', 'bsta_enc', enc);
		uci.commit('zte_mesh');
		state.temp_bsta_created = false;

		set_temp_dhcp_hold(false);
		const nu = cursor();
		if (nu.load('dhcp')) {
			if (!nu.get('dhcp', 'lan'))
				nu.set('dhcp', 'lan', 'dhcp');
			nu.set('dhcp', 'lan', 'ignore', '1');
			nu.set('dhcp', 'lan', 'dhcpv4', 'disabled');
			nu.set('dhcp', 'lan', 'ra', 'disabled');
			nu.set('dhcp', 'lan', 'dhcpv6', 'disabled');
			nu.set('dhcp', 'lan', 'ndp', 'disabled');
			nu.commit('dhcp');
			system('/etc/init.d/dnsmasq reload >/dev/null 2>&1 &');
		}
		if (nu.load('network') && nu.get('network', 'lan', 'proto') != 'dhcp') {
			nu.set('network', 'lan', 'proto', 'dhcp');
			nu.delete('network', 'lan', 'ipaddr');
			nu.delete('network', 'lan', 'netmask');
			nu.commit('network');
			system('(/etc/init.d/network reload; ifup lan) >/dev/null 2>&1 &');
		}

		load_config();
		apply_local_wireless(state.cfg, state.cfg.overrides[state.node_id], false);
		record_pair_progress(2, 'EasyMesh', state.br_mac, 'wps_bsta_creds',
			sprintf('已通过空中 Multi-AP WPS 获取回程凭据 (%s)，正在建立 4 地址无线回程并同步配置', msg.ssid));
		uloop.timer(4500, () => {
			if (state.onboard_inflight ||
			    (state.cfg.onboard_state == 'bound' && state.cfg.arch_mode == 'zwrt_hybrid'))
				return;
			sync_transport_config({ pair_sec: 90, rebind: true });
			const run_em_search = () => {
				if (state.onboard_inflight ||
				    (state.cfg.onboard_state == 'bound' && state.cfg.arch_mode == 'zwrt_hybrid'))
					return;
				bus_call('zte.mesh.net', 'i1905_action', { cmd: 'slave_search', band: 0 });
				bus_call('zte.mesh.net', 'i1905_action', { cmd: 'slave_search', band: 1 });
			};
			if (state.cfg.arch_mode == 'zwrt_hybrid') {
				bus_call('zte.mesh.net', 'i1905_action', { cmd: 'l2_onboard_req' });
				uloop.timer(2500, run_em_search);
			} else {
				run_em_search();
			}
		});
	});
}

function periodic_tick() {
	const now = mono_time();
	const prev_ip = state.ip;
	const prev_br_mac = state.br_mac;
	detect_identity();
	if ((state.ip != prev_ip && state.ip != '0.0.0.0') ||
	    (state.br_mac != prev_br_mac && is_valid_mac_colon(state.br_mac))) {
		sync_transport_config({ rebind: true });
		if (state.role == 'agent' && state.lan_proto == 'dhcp' && state.ip != prev_ip)
			system('/etc/init.d/dropbear reload >/dev/null 2>&1 &');
	}

	const net_st = bus_call('zte.mesh.net', 'status');
	const cur_tier = compute_role_tier();
	if (!state.net_configured || cur_tier != state.last_role_tier ||
	    (type(net_st) == 'object' && !net_st.has_token && length(state.cfg.mesh_token || '') > 0))
		sync_transport_config();

	/* Poll asynchronous air survey during active 120s pairing or diagnostic sniff window */
	if (state.pair_mode == 'controller_pair' && now < state.pair_until && state.cfg.oem_direct_pair) {
		consume_air_survey();
		if ((now - state.last_survey_mono) >= 20)
			trigger_air_survey();
	} else if (now < state.diag_until) {
		consume_air_survey();
	}

	if (evaluate_schedules() && state.cfg.enabled)
		push_config_to_agents();

	prune_roam_caches();
	check_backhaul_loop_guard();
	maintain_agent_rescue_and_fibre_prio();

	if (access(NET_PENDING_SENTINEL) && state.ip != '0.0.0.0') {
		bus_call('zte.mesh.net', 'send', {
			dst_ip: state.controller_ip || '239.255.76.15',
			payload: sprintf('%J', build_self_report())
		});
	}

	if (state.cfg.enabled) {
		if (state.role == 'controller' || state.role == 'master') {
			const self_rep = build_self_report();
			const cluster_nr = aggregate_cluster_rrm(self_rep);
			if (state.role == 'controller')
				apply_rrm_neighbors(cluster_nr);
			bus_call('zte.mesh.net', 'send', {
				dst_ip: '239.255.76.15',
				payload: sprintf('%J', {
					type: 'beacon',
					node_id: state.node_id,
					rrm_nr: cluster_nr,
					ts: now
				})
			});
			sync_i1905_child_overrides(false);
		} else if (state.role == 'agent') {
			if (length(state.controller_ip || '') > 0 && !is_bound_controller_alive(45))
				state.controller_ip = '';
			const allow_l2_auto = (state.cfg.arch_mode != 'easymesh_std' &&
					       state.cfg.arch_mode != 'zte_oem_1905' &&
					       state.cfg.backhaul_mode != 'wireless');
			if (allow_l2_auto && state.cfg.onboard_state != 'bound' && !state.onboard_inflight &&
			    (now - (state.last_auto_onboard_ts || 0)) >= 8) {
				state.last_auto_onboard_ts = now;
				bus_call('zte.mesh.net', 'i1905_action', { cmd: 'l2_onboard_req' });
			}
			bus_call('zte.mesh.net', 'send', {
				dst_ip: state.controller_ip || '239.255.76.15',
				payload: sprintf('%J', build_self_report())
			});
		}
	}
	uloop.timer(2500, periodic_tick);
}

uloop.timer(1000, periodic_tick);
uloop.run();
