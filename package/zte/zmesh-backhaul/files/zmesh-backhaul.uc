#!/usr/bin/env ucode
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The 802.11s backhaul interface mesh0, for zmesh-agent and zmeshd.
 *
 *   up <file> [bridge]
 *                 make mesh0, or check it; call again until it returns 0
 *                 (2: wait). In the bridge it is a locked port that passes
 *                 nothing until zmesh-agent opens it
 *   down          remove mesh0, 5 GHz back to its own channel
 *   watch         controller: keep mesh0 up and in the bridge, settings from
 *                 /etc/config/zmesh
 *   status        what there is, as JSON
 *
 * 802.11s and not a 4-address station: mt76 and the NPU driver leave mesh
 * frames to the CPU, nothing of them is offloaded, and the access points of
 * the radio keep running while no peer is there.
 *
 * A radio has one channel. The networks of the radio are moved to the one of
 * the backhaul by a channel switch announcement, so clients follow. One that is
 * there already is left alone, whatever its width: with 160 MHz on channel 36
 * the radar check was done when the radio started. No radar check (CAC) is ever
 * started here, it would take the networks off the air for one to ten minutes.
 */
'use strict';

import { readfile, writefile, open, unlink, chown, glob, access } from 'fs';
import * as nl80211 from 'nl80211';
import { connect } from 'ubus';
import { cursor } from 'uci';

const IFNAME = 'mesh0';
const CONF = '/var/run/wpa_supplicant-mesh0.conf';	/* has the key */
const STATE = '/var/run/zmesh-backhaul.json';
/* 4 is 80+80: only the first part is of use. 5 GHz has no room for 320 */
const WIDTHS = { '0': 20, '1': 20, '2': 40, '3': 80, '4': 80, '5': 160 };
const DFS_UNAVAILABLE = 1, DFS_AVAILABLE = 2;	/* enum nl80211_dfs_state */
/* The slaves get new settings through the old mesh first */
const SETTLE = 90;
const PERIOD = 10;
const GONE = 20;	/* the access points do not come back by themselves */
const START = 30;	/* for all radios to be there */
const STEADY = 120;	/* with mesh0, before the radio may be started again */
const MOVE = 15;	/* for a channel switch, before it is tried again */
const JOIN = 15;	/* for mesh0 to come up at 160 MHz */

const ubus = connect();

function log(msg) {
	warn(`zmesh-backhaul: ${msg}\n`);
}

/* The same thing only once in a row */
function say(st, msg) {
	if (st.said != msg)
		log(msg);
	st.said = msg;
}

function uptime() {
	return clock(true)[0];
}

function load_state() {
	try {
		return json(readfile(STATE)) || {};
	} catch (e) {
		return {};
	}
}

function save_state(st) {
	if (length(st))
		writefile(STATE, sprintf('%J', st));
	else
		unlink(STATE);
}

function chan_freq(ch) {
	return 5000 + ch * 5;
}

/* No radar channels, see zmesh_bh_channel_ok() */
function valid(c) {
	return (c.channel in [ 36, 40, 44, 48, 149, 153, 157, 161, 165 ]) &&
	       length(c.mesh_id) >= 1 && length(c.mesh_id) <= 32 &&
	       length(c.mesh_key) >= 8 && length(c.mesh_key) <= 63 &&
	       !match(c.mesh_id + c.mesh_key, /[[:cntrl:]"\\]/);
}

function read_conf(path) {
	const c = {};
	for (let line in split(readfile(path) || '', '\n')) {
		const m = match(line, /^([a-z_]+)=(.*)$/);
		if (m)
			c[m[1]] = m[2];
	}
	return { channel: +(c.channel || 0), mesh_id: c.mesh_id || '', mesh_key: c.mesh_key || '' };
}

function dump_ifaces() {
	return nl80211.request(nl80211.const.NL80211_CMD_GET_INTERFACE,
			       nl80211.const.NLM_F_DUMP, {}) || [];
}

function dump_phys() {
	return nl80211.request(nl80211.const.NL80211_CMD_GET_WIPHY,
			       nl80211.const.NLM_F_DUMP, { split_wiphy_dump: true }) || [];
}

function phy_by_index(idx) {
	for (let p in glob('/sys/class/ieee80211/*/index'))
		if (+trim(readfile(p)) == idx)
			return split(p, '/')[4];
	return null;
}

/* The 5 GHz channels of a radio, by frequency */
function radio_freqs(phys, wiphy, radio) {
	const ret = {};

	for (let p in phys) {
		if (p?.wiphy != wiphy)
			continue;
		const own = radio == null ? null :
			filter(p.radios || [], (r) => r?.index == radio)[0]?.freq_ranges;
		for (let b in p.wiphy_bands)
			for (let f in b?.freqs)
				if (f?.freq >= 5150 && f.freq <= 5895 && !f.disabled &&
				    (!length(own) || length(filter(own, (r) =>
					f.freq * 1000 > r.start && f.freq * 1000 < r.end))))
					ret[f.freq] = f;
	}
	return ret;
}

/*
 * The 5 GHz radios with a network, by phy and radio number. A network whose
 * radar check is running is among them, one that could not start is not.
 */
function list_aps(ifaces, phys) {
	const ret = {};

	for (let w in ifaces) {
		if (w.iftype != nl80211.const.NL80211_IFTYPE_AP ||
		    !(w.wiphy_freq >= 5150 && w.wiphy_freq <= 5895))
			continue;
		const m = match(w.ifname, /^phy[0-9]+\.([0-9]+)-/);
		let radio = m ? +m[1] : null;
		for (let i = 0; radio == null && i < 4; i++)
			if (w.vif_radio_mask == (1 << i))
				radio = i;
		const phy = phy_by_index(w.wiphy);
		ret[sprintf('%04d.%d', w.wiphy, radio ?? 0)] ??= {
			ifname: w.ifname, phy, radio,
			name: radio == null ? phy : `${phy}.${radio}`,
			freq: w.wiphy_freq, width: WIDTHS['' + w.channel_width] ?? 20,
			center: w.center_freq1, freqs: radio_freqs(phys, w.wiphy, radio)
		};
	}
	return map(sort(keys(ret)), (k) => ret[k]);
}

/*
 * The radio of the backhaul: the channel of the controller must be one of its
 * channels, which leaves one radio where they share the band. Else the one
 * used before, one that is on the channel, the first one, in this order.
 */
function pick_ap(aps, freq, used) {
	const l = filter(aps, (a) => a.freqs[freq]);

	return filter(l, (a) => a.name == used)[0] ??
	       filter(l, (a) => a.freq == freq)[0] ?? l[0];
}

function find_mesh(ifaces) {
	for (let w in ifaces)
		if (w.ifname == IFNAME)
			return w;
	return null;
}

/* +1, -1: where the second 20 MHz are */
function secondary(freq, width) {
	const ch = (freq - 5000) / 5;
	return width <= 20 ? 0 : (((ch - (ch >= 149 ? 149 : 36)) / 4) % 2 ? -1 : 1);
}

function chandef(ch, width) {
	const freq = chan_freq(ch);
	const base = ch >= 149 ? 149 : (ch >= 100 ? 100 : 36);
	const block = width / 5;	/* channel numbers it covers */

	return {
		freq, width,
		center: width <= 40 ? freq + 10 * secondary(freq, width) :
			chan_freq(base + block * int((ch - base) / block) + block / 2 - 2)
	};
}

/* The channels that c covers; null: not known to the radio */
function covered(freqs, c) {
	const ret = [];

	for (let f = c.center - c.width / 2 + 10; f < c.center + c.width / 2; f += 20)
		push(ret, freqs[f]);
	return ret;
}

/* A radar channel is only possible while its CAC is valid */
function usable(freqs, c) {
	const p = freqs[c.freq];

	if (!p || (c.width >= 40 && (secondary(c.freq, c.width) > 0 ? p.no_ht40_plus : p.no_ht40_minus)))
		return false;
	return !length(filter(covered(freqs, c), (f) => !f ||
		(c.width == 160 && f.no_160mhz) || (c.width == 80 && f.no_80mhz) ||
		(f.radar && f.dfs_state != DFS_AVAILABLE)));
}

function same_chan(a, b) {
	return a.freq == b.freq && a.width == b.width && (a.width == 20 || a.center == b.center);
}

/*
 * Seconds until the network of ap may send, -1 if the time is over. hostapd
 * has no object for a network before its first beacon, so mostly only the
 * kernel can tell: it has the channel, but the CAC of it is not done.
 */
function cac_left(ap, st) {
	const now = uptime();
	let time = 0, radar = false;

	for (let f in covered(ap.freqs, ap)) {
		if (!f?.radar || f.dfs_state == DFS_AVAILABLE)
			continue;
		time = max(time, (f.dfs_cac_time || 60000) / 1000);
		if (f.dfs_state == DFS_UNAVAILABLE)
			radar = true;
	}
	if (!time) {
		delete st.cac;
		return 0;
	}

	const s = ubus.call(`hostapd.${ap.ifname}`, 'get_status', {});
	if (s?.dfs?.cac_active || (s?.status == 'ENABLED' && !radar)) {
		delete st.cac;
		return s.dfs?.cac_active ? max(s.dfs.cac_seconds_left, 1) : 0;
	}
	/* Radar: hostapd is about to leave */
	if (st.cac?.freq != ap.freq || st.cac.width != ap.width || st.cac.radar != radar)
		st.cac = { freq: ap.freq, width: ap.width, radar,
			   end: now + (radar ? GONE : int(time) + 10) };
	return st.cac.end > now ? st.cac.end - now : -1;
}

/* The wifi-device of a network */
function wifi_dev(ifname) {
	const st = ubus.call('network.wireless', 'status', {}) || {};
	let ret;

	for (let name, r in st)
		if (length(filter(r.interfaces || [], (i) => i.ifname == ifname)))
			return { name, ...r };
	for (let name, r in st)
		if (r.config?.band == '5g')
			ret ??= { name, ...r };
	return ret;
}

/* With several 5 GHz radios, do not take one because it was up first */
function radios_starting() {
	const st = ubus.call('network.wireless', 'status', {}) || {};
	const l = filter(values(st), (r) => r.autostart && !r.disabled && r.config?.band == '5g');

	return length(l) > 1 && length(filter(l, (r) => r.pending || !r.up)) > 0;
}

function dev_width(dev) {
	const m = match(dev?.config?.htmode || '', /^(HT|VHT|HE|EHT)(20|40|80|160)$/);

	return m ? +m[2] : 0;
}

/*
 * The channel the user has set for the radio of the access point, maybe since
 * the backhaul took it over. null: automatic, or not known.
 */
function user_chan(ap) {
	const dev = wifi_dev(ap.ifname);
	const ch = +(dev?.config?.channel || 0), width = dev_width(dev);

	return width && ch >= 36 && ch <= 177 ? chandef(ch, width) : null;
}

function switch_channel(ap, c) {
	ubus.call(`hostapd.${ap.ifname}`, 'switch_chan', {
		bcn_count: 10,
		sec_channel_offset: secondary(c.freq, c.width),
		bandwidth: c.width,
		freq: c.freq,
		center_freq1: c.center
	});
	return !ubus.error();
}

function remove_mesh() {
	ubus.call('wpa_supplicant', 'config_remove', { iface: IFNAME });
	nl80211.request(nl80211.const.NL80211_CMD_DEL_INTERFACE, 0, { dev: IFNAME });
	unlink(CONF);
}

/* Start the radio of the backhaul, if it is meant to run: not after "wifi down" */
function start_radio(st) {
	const all = ubus.call('network.wireless', 'status', {}) || {};
	let radio;

	for (let name, r in all)
		if (r.autostart && !r.disabled &&
		    (st.dev ? name == st.dev : r.config?.band == '5g'))
			radio ??= name;
	if (!radio)
		return;
	log(`starts ${radio} again`);
	system([ 'wifi', 'up', radio ]);
}

/* The longest radar check there is, and some time to start */
function longest_cac(phys) {
	let ms = 60000;

	for (let p in phys)
		for (let b in p?.wiphy_bands)
			for (let f in b?.freqs)
				ms = max(ms, f?.dfs_cac_time || 0);
	return int(ms / 1000) + 60;
}

/* Radar was found on a channel that mesh0 covers */
function radar_hit(phys, mesh) {
	const freqs = radio_freqs(phys, mesh.wiphy, null);
	const c = { width: WIDTHS['' + mesh.channel_width] ?? 20, center: mesh.center_freq1 };

	return mesh.wiphy_freq && c.center &&
	       length(filter(covered(freqs, c), (f) => f?.dfs_state == DFS_UNAVAILABLE)) > 0;
}

/*
 * No access point of the radio has a channel, so no CAC is running either.
 * After a Wi-Fi restart, or when radar was found, they may want another channel
 * than mesh0 is on, and cannot start: mesh0 makes room, after radar at once,
 * and the radio is started again, but never twice within the time a CAC may
 * take, unless it has run with mesh0 in between.
 */
function ap_gone(st, phys, mesh) {
	const now = uptime(), rest = longest_cac(phys);

	st.gone ??= now;
	if (mesh && (now - st.gone >= GONE || radar_hit(phys, mesh))) {
		log('no 5 GHz network is running, mesh0 removed');
		remove_mesh();
		mesh = null;
		st.start = true;
	}
	if (st.start && now - st.gone >= GONE && (st.started == null || now - st.started >= rest)) {
		delete st.start;
		st.started = now;
		start_radio(st);
	}
	/* Switched off by the user: another radio may do it */
	if (!mesh && !st.start && now - st.gone >= rest)
		for (let k in [ 'radio', 'dev', 'orig', 'gone' ])
			delete st[k];
	return 1;
}

/* A setting of the access points in the file for hostapd */
function hostapd_conf(ap, key) {
	return match(readfile('/var/run/hostapd-' + ap.name + '.conf') || '',
		     regexp('(^|\n)' + key + '=([^\n]*)'))?.[2];
}

/*
 * As wide as the access points: the kernel lets both use one channel context
 * only if one fits into the other. In a block with radar channels
 * wpa_supplicant needs the country, or it takes no channel of them.
 */
function mesh_chan(ap, ch, st) {
	for (let width in [ 160, 80, 40, 20 ]) {
		const c = chandef(ch, width);
		if (width > ap.width || width > (st.mesh_max || 160) || !usable(ap.freqs, c))
			continue;
		if (length(filter(covered(ap.freqs, c), (f) => f.radar))) {
			c.country = match(hostapd_conf(ap, 'country_code') || '', /^[A-Z][A-Z]$/)?.[0];
			if (!c.country)
				continue;
		}
		return c;
	}
	return chandef(ch, 20);
}

function supplicant_conf(c, ch, bi) {
	const rssi = int(c.rssi || 0);
	let s = ch.country ? `country=${ch.country}\n` : '';

	s += `network={\n\tssid=${hexenc(c.mesh_id)}\n\tmode=5\n`;
	s += `\tfrequency=${ch.freq}\n\tfixed_freq=1\n\tnoscan=1\n`;
	s += ch.width > 20 ? '\tht40=1\n' : '\tdisable_ht40=1\n';
	s += `\tmax_oper_chwidth=${ch.width == 160 ? 2 : (ch.width == 80 ? 1 : 0)}\n`;
	s += `\tkey_mgmt=SAE\n\tsae_password="${c.mesh_key}"\n\tmesh_fwding=1\n`;
	/*
	 * The driver refuses a mesh whose beacon interval is not that of the
	 * access points (-EBUSY); wpa_supplicant alone would take 1000.
	 */
	s += `\tbeacon_int=${bi}\n`;
	if (rssi < 0)
		s += `\tmesh_rssi_threshold=${rssi}\n`;
	return s + '}\n';
}

function port_flag(name) {
	return trim(readfile(`/sys/class/net/${IFNAME}/brport/${name}`) || '');
}

/*
 * Before mesh0 is up, so that not one frame is forwarded without the flags.
 * isolated: never from or to a wired port that zmesh-agent has closed.
 * locked, no learning, no flooding: nothing at all is forwarded.
 */
function enslave(bridge, locked) {
	const on = locked ? 'off' : 'on';

	if (hex(trim(readfile(`/sys/class/net/${IFNAME}/flags`) || '1')) & 1)	/* IFF_UP */
		return false;
	return system([ 'ip', 'link', 'set', IFNAME, 'master', bridge ]) == 0 &&
	       system([ 'bridge', 'link', 'set', 'dev', IFNAME, 'isolated', 'on',
			'learning', on, 'flood', on, 'mcast_flood', on, 'bcast_flood', on,
			'locked', locked ? 'on' : 'off' ]) == 0 &&
	       port_flag('isolated') == '1' && port_flag('learning') == (locked ? '0' : '1');
}

/* wpa_supplicant sets mesh0 up, that comes last */
function create_mesh(ap, text, bridge, locked) {
	const req = {
		wiphy: int(readfile(`/sys/class/ieee80211/${ap.phy}/index`)),
		ifname: IFNAME,
		iftype: nl80211.const.NL80211_IFTYPE_MESH_POINT
	};
	let f;

	if (ap.radio != null)
		req.vif_radio_mask = 1 << ap.radio;
	/* mac80211 assigns a free address from the wiphy's address pool. */
	nl80211.error();
	nl80211.request(nl80211.const.NL80211_CMD_NEW_INTERFACE, 0, req);
	if (nl80211.error())
		return false;
	if (!access(`/sys/class/net/${IFNAME}`) || (bridge && !enslave(bridge, locked)))
		return false;
	unlink(CONF);
	f = open(CONF, 'wx', 0600);
	if (!f)
		return false;
	f.write(text);
	f.close();
	/* wpa_supplicant runs as this user */
	chown(CONF, 'network', 'network');
	ubus.call('wpa_supplicant', 'config_add', {
		driver: 'nl80211', iface: IFNAME, config: CONF, ctrl: '/var/run/wpa_supplicant'
	});
	return !ubus.error();
}

/* The channel of the user again, or the one before the backhaul */
function restore_channel(ap, st) {
	if (!st.orig)
		return;

	/* A radar channel may need a new CAC: narrower then, or the other one */
	for (let back in [ user_chan(ap) || st.orig, st.orig ]) {
		for (let width in [ 160, 80, 40, 20 ]) {
			const c = width == back.width ? back : chandef((back.freq - 5000) / 5, width);
			if (width > back.width)
				continue;
			if (same_chan(ap, c))
				return;
			if (!usable(ap.freqs, c) || !switch_channel(ap, c))
				continue;
			log(`wireless backhaul is off: ${ap.ifname} goes back to ${c.freq} MHz, ${width} MHz wide`);
			return;
		}
	}
	log(`${ap.ifname} stays on ${ap.freq} MHz until Wi-Fi is restarted`);
}

/* The widest channel there that needs no new CAC */
function move_ap(ap, ch, st) {
	const now = uptime(), freq = chan_freq(ch);

	if (st.moved?.freq == freq && now - st.moved.at < MOVE)
		return 2;

	const dev = wifi_dev(ap.ifname);
	st.dev = dev?.name;
	st.orig ??= { freq: ap.freq, width: ap.width, center: ap.center };
	const full = max(ap.width, st.orig.width, dev_width(dev));
	for (let width in [ 160, 80, 40, 20 ]) {
		const c = chandef(ch, width);
		if (width > full || !usable(ap.freqs, c) || !switch_channel(ap, c))
			continue;
		st.moved = { freq, at: now };
		delete st.said;
		log(`wireless backhaul takes over the 5 GHz channel: ${ap.ifname} changes from ${ap.freq} to ${freq} MHz, ${width} MHz wide`);
		if (width < full)
			log(`${full} MHz would need a radar check there; to have it, set the radio itself to channel ${ch}`);
		return 2;
	}
	say(st, `${ap.ifname} does not change to ${freq} MHz`);
	return 1;
}

function step(c, st, bridge, locked) {
	const ifaces = dump_ifaces(), phys = dump_phys();
	const mesh = find_mesh(ifaces);
	const aps = list_aps(ifaces, phys);
	const freq = chan_freq(c.channel);
	const used = filter(aps, (a) => a.name == st.radio)[0];
	const ap = st.radio && !used ? null : pick_ap(aps, freq, st.radio);

	if (!ap) {
		if (st.radio && !used || !length(aps))
			return ap_gone(st, phys, mesh);
		say(st, `no 5 GHz radio that is on has channel ${c.channel}`);
		if (mesh)
			remove_mesh();
		return 1;
	}

	const wait = cac_left(ap, st);
	if (wait < 0)
		return ap_gone(st, phys, mesh);
	delete st.gone;
	if (wait) {
		/*
		 * mesh0 must not keep hostapd from leaving after radar. If both
		 * check the new channel already, the kernel ends the CAC of both
		 * with mesh0 and hostapd waits for ever: st.start stays set until
		 * the access point runs, so ap_gone() starts the radio again.
		 */
		if (mesh && (ap.freq != freq || st.cac?.radar)) {
			remove_mesh();
			st.start = true;
		}
		say(st, `${ap.ifname} waits for the radar check of its channel`);
		return 2;
	}
	delete st.start;

	if (!st.radio) {
		st.first ??= uptime();
		if (uptime() - st.first < START && radios_starting())
			return 2;
	}
	if (used && used != ap) {
		remove_mesh();
		restore_channel(used, st);
		for (let k in [ 'orig', 'dev', 'moved', 'mesh_max' ])
			delete st[k];
	}
	st.radio = ap.name;
	delete st.first;

	if (ap.freq != freq) {
		if (mesh)
			remove_mesh();
		return move_ap(ap, c.channel, st);
	}

	const want = mesh_chan(ap, c.channel, st);
	const text = supplicant_conf(c, want, +hostapd_conf(ap, 'beacon_int') || 100);
	if (mesh && readfile(CONF) == text &&
	    (!bridge || access(`/sys/class/net/${bridge}/brif/${IFNAME}`))) {
		if (mesh.wiphy_freq == freq) {
			if (st.made != null)
				log(`mesh0 is up, ${WIDTHS['' + mesh.channel_width] ?? 20} MHz wide`);
			delete st.made;
			if (st.started != null && uptime() - st.started >= STEADY)
				delete st.started;
			return 0;
		}
		if (!mesh.wiphy_freq) {
			st.made ??= uptime();
			if (want.width > 80 && uptime() - st.made >= JOIN) {
				log(`mesh0 does not come up ${want.width} MHz wide, now with 80`);
				st.mesh_max = 80;
				remove_mesh();
			}
			return 2;
		}
	}
	if (mesh)
		remove_mesh();
	st.dev ??= wifi_dev(ap.ifname)?.name;
	if (!create_mesh(ap, text, bridge, locked)) {
		say(st, 'mesh0 not created');
		remove_mesh();
		return 1;
	}
	delete st.said;
	st.made = uptime();
	log(`mesh0 on ${freq} MHz`);
	return 2;
}

function up(c, bridge, locked) {
	if (!valid(c)) {
		log('settings not usable');
		return 1;
	}

	const st = load_state(), before = sprintf('%J', st);
	const rc = step(c, st, bridge, locked);
	if (sprintf('%J', st) != before)
		save_state(st);
	return rc;
}

function down() {
	const st = load_state();
	const ap = filter(list_aps(dump_ifaces(), dump_phys()), (a) => a.name == st.radio)[0];
	const had = access(`/sys/class/net/${IFNAME}`);

	if (had)
		remove_mesh();
	unlink(CONF);
	if (ap && cac_left(ap, st) == 0)
		restore_channel(ap, st);
	else if (!ap && (st.start || (had && st.gone)))
		start_radio(st);
	save_state({});
	return 0;
}

function peers() {
	let n = 0;
	for (let s in (nl80211.request(nl80211.const.NL80211_CMD_GET_STATION,
				       nl80211.const.NLM_F_DUMP, { dev: IFNAME }) || []))
		if (s.sta_info?.plink_state == 4)	/* NL80211_PLINK_ESTAB */
			n++;
	return n;
}

function uci_conf() {
	const g = cursor().get_all('zmesh', 'global') || {};
	return {
		bridge: match(g.bridge || '', /^[A-Za-z0-9._-]{1,15}$/) ? g.bridge : 'br-lan',
		mode: g.backhaul_policy || 'wired',
		channel: +(g.backhaul_channel || 36),
		mesh_id: g.mesh_id || 'ZMesh-11S-BACKHAUL',
		mesh_key: g.mesh_key || '',
		rssi: +(g.mesh_rssi_threshold || 0)
	};
}

function watch() {
	let used, changed;

	while (true) {
		const want = uci_conf();
		const now = clock(true)[0];

		if (sprintf('%J', want) == sprintf('%J', used)) {
			changed = null;
		} else {
			changed ??= now;
			if (!used || now - changed >= SETTLE || !peers()) {
				used = want;
				changed = null;
			}
		}
		if (used.mode in [ 'auto', 'wireless' ])
			up(used, used.bridge, false);
		sleep(PERIOD * 1000);
	}
}

function status() {
	const ifaces = dump_ifaces();
	const mesh = find_mesh(ifaces);
	const aps = list_aps(ifaces, dump_phys());
	const st = load_state();
	const br = access(`/sys/class/net/${IFNAME}/brport`);

	printf('%.J\n', {
		up: !!mesh,
		freq: mesh?.wiphy_freq,
		peers: mesh ? peers() : 0,
		bridged: !!br,
		isolated: br ? port_flag('isolated') == '1' : false,
		width: mesh?.wiphy_freq ? WIDTHS['' + mesh.channel_width] : null,
		radio: st.radio,
		networks: map(aps, (a) => ({
			ifname: a.ifname, radio: a.name, freq: a.freq, width: a.width, center: a.center
		})),
		original: st.orig
	});
	return 0;
}

switch (ARGV[0]) {
case 'up':
	exit(ARGV[1] ? up(read_conf(ARGV[1]), ARGV[2], true) : 1);
case 'down':
	exit(down());
case 'watch':
	watch();
	break;
case 'status':
	exit(status());
default:
	warn('Usage: zmesh-backhaul up <file> [bridge] | down | watch | status\n');
	exit(1);
}
