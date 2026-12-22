#!/usr/bin/env ucode
'use strict';
/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Sync /etc/config/zmesh controller wireless settings to local /etc/config/wireless.
 * Idempotent: only commits and reloads Wi-Fi when at least one UCI option changes.
 *
 * M5-T2 / FG-ZRM-19, 32, 35:
 *  - Deterministic Zero-Wire-Key FT-SAE wildcard R0KH/R1KH derivation:
 *      kh_key = LowerHex32(Trunc128(HMAC-SHA256(passphrase, "ZMESH-FT-KH-v1:" + mdid + ":" + vap_ssid)))
 *  - OpenWrt 25.12 ap.uc / hostapd.sh contract:
 *      ft_over_ds = '0'
 *      pure psk2: ft_psk_generate_local = '1', delete r0kh / r1kh
 *      sae / sae-mixed: ft_psk_generate_local = '0', comma-separated list:
 *        r0kh = [ 'ff:ff:ff:ff:ff:ff,*,' + kh_key ]
 *        r1kh = [ '00:00:00:00:00:00,00:00:00:00:00:00,' + kh_key ]
 *      effective_11r == 0: ieee80211r = '0', delete r0kh / r1kh / ft_psk_generate_local
 */
import { cursor } from 'uci';
import { readfile } from 'fs';

const SHA256_K = [
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
];

function str_to_bytes(s) {
	const out = [];
	const n = length(s);
	for (let i = 0; i < n; i++)
		push(out, ord(s, i) & 0xff);
	return out;
}

function rotr32(x, n) {
	const u = x & 0xffffffff;
	return ((u >> n) | ((u << (32 - n)) & 0xffffffff)) & 0xffffffff;
}

function sha256_bytes(msg_bytes) {
	const blk = [];
	const mlen = length(msg_bytes);
	for (let i = 0; i < mlen; i++)
		push(blk, msg_bytes[i] & 0xff);
	push(blk, 0x80);
	while ((length(blk) % 64) != 56)
		push(blk, 0x00);
	const bit_hi = int((mlen * 8) / 4294967296) & 0xffffffff;
	const bit_lo = (mlen * 8) & 0xffffffff;
	push(blk, (bit_hi >> 24) & 0xff, (bit_hi >> 16) & 0xff, (bit_hi >> 8) & 0xff, bit_hi & 0xff);
	push(blk, (bit_lo >> 24) & 0xff, (bit_lo >> 16) & 0xff, (bit_lo >> 8) & 0xff, bit_lo & 0xff);

	let h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
	let h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
	const w = [];
	for (let i = 0; i < 64; i++)
		push(w, 0);

	const total = length(blk);
	for (let off = 0; off < total; off += 64) {
		for (let i = 0; i < 16; i++) {
			const j = off + i * 4;
			w[i] = (((blk[j] << 24) | (blk[j + 1] << 16) | (blk[j + 2] << 8) | blk[j + 3]) & 0xffffffff);
		}
		for (let i = 16; i < 64; i++) {
			const s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ ((w[i - 15] & 0xffffffff) >> 3);
			const s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ ((w[i - 2] & 0xffffffff) >> 10);
			w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xffffffff;
		}
		let a = h0, b = h1, c = h2, d = h3, e = h4, f = h5, g = h6, h = h7;
		for (let i = 0; i < 64; i++) {
			const S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
			const ch = ((e & f) ^ ((~e & 0xffffffff) & g)) & 0xffffffff;
			const t1 = (h + S1 + ch + SHA256_K[i] + w[i]) & 0xffffffff;
			const S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
			const maj = ((a & b) ^ (a & c) ^ (b & c)) & 0xffffffff;
			const t2 = (S0 + maj) & 0xffffffff;
			h = g; g = f; f = e;
			e = (d + t1) & 0xffffffff;
			d = c; c = b; b = a;
			a = (t1 + t2) & 0xffffffff;
		}
		h0 = (h0 + a) & 0xffffffff; h1 = (h1 + b) & 0xffffffff;
		h2 = (h2 + c) & 0xffffffff; h3 = (h3 + d) & 0xffffffff;
		h4 = (h4 + e) & 0xffffffff; h5 = (h5 + f) & 0xffffffff;
		h6 = (h6 + g) & 0xffffffff; h7 = (h7 + h) & 0xffffffff;
	}

	const hs = [ h0, h1, h2, h3, h4, h5, h6, h7 ];
	const out = [];
	for (let i = 0; i < 8; i++) {
		const v = hs[i];
		push(out, (v >> 24) & 0xff, (v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff);
	}
	return out;
}

function hmac_sha256_trunc128_hex(key_str, msg_str) {
	let kb = str_to_bytes(key_str);
	const mb = str_to_bytes(msg_str);
	if (length(kb) > 64)
		kb = sha256_bytes(kb);
	while (length(kb) < 64)
		push(kb, 0x00);

	const inner_in = [];
	const outer_in = [];
	for (let i = 0; i < 64; i++) {
		push(inner_in, (kb[i] ^ 0x36) & 0xff);
		push(outer_in, (kb[i] ^ 0x5c) & 0xff);
	}
	for (let i = 0; i < length(mb); i++)
		push(inner_in, mb[i]);
	const inner_h = sha256_bytes(inner_in);
	for (let i = 0; i < 32; i++)
		push(outer_in, inner_h[i]);
	const tag = sha256_bytes(outer_in);

	let hex = '';
	for (let i = 0; i < 16; i++)
		hex += sprintf('%02x', tag[i]);
	return hex;
}

function normalize_mdid_hex4(raw_mdid) {
	let m = lc(trim('' + (raw_mdid || '5a4d')));
	if (!match(m, /^[0-9a-f]{4}$/) || m == '0000')
		m = '5a4d';
	return m;
}

function derive_ft_kh_key(passphrase, raw_mdid, vap_ssid) {
	if (!passphrase || length(passphrase) == 0 || !vap_ssid || length(vap_ssid) == 0)
		return '';
	const mdom = normalize_mdid_hex4(raw_mdid);
	return hmac_sha256_trunc128_hex(passphrase, `ZMESH-FT-KH-v1:${mdom}:${vap_ssid}`);
}

/* Built-in test-vector mode for M5-R1 C11 <-> ucode exact equivalence audit */
if (length(ARGV) >= 4 && ARGV[0] == '--derive-kh') {
	print(derive_ft_kh_key(ARGV[1], ARGV[2], ARGV[3]) + '\n');
	exit(0);
}

const force = ('--force' in ARGV);
const do_restore = ('--restore' in ARGV);
const no_reload = ('--no-reload' in ARGV);
const confdir = getenv('ZMESH_UCI_CONFDIR');
const dry_run = (getenv('ZMESH_DRY_RUN') == '1');
const uci = confdir ? cursor(confdir) : cursor();

if (do_restore) {
	let rchanged = false;
	uci.load('wireless');
	const del_secs = [];
	const restore_jobs = [];
	uci.foreach('wireless', 'wifi-iface', (s) => {
		const sn = s['.name'] || '';
		if (index(sn, 'zmesh_guest_') == 0 || index(sn, 'zmesh_iot_') == 0) {
			push(del_secs, sn);
			return;
		}
		if (index(sn, 'zmesh_') == 0)
			return;
		for (let k in keys(s)) {
			if (index(k, 'zmesh_orig_') == 0 && length(k) > 11)
				push(restore_jobs, { sec: sn, orig_key: k, opt: substr(k, 11), val: s[k] });
		}
	});
	uci.foreach('wireless', 'wifi-device', (s) => {
		const sn = s['.name'] || '';
		for (let k in keys(s)) {
			if (index(k, 'zmesh_orig_') == 0 && length(k) > 11)
				push(restore_jobs, { sec: sn, orig_key: k, opt: substr(k, 11), val: s[k] });
		}
	});
	for (let sn in del_secs) {
		uci.delete('wireless', sn);
		rchanged = true;
	}
	for (let j in restore_jobs) {
		if (j.val == '__unset__')
			uci.delete('wireless', j.sec, j.opt);
		else
			uci.set('wireless', j.sec, j.opt, j.val);
		uci.delete('wireless', j.sec, j.orig_key);
		rchanged = true;
	}
	if (rchanged) {
		uci.commit('wireless');
		if (!dry_run && !no_reload)
			system('ubus call network reload >/dev/null 2>&1 || (/sbin/wifi reload >/dev/null 2>&1 &)');
	}
	exit(0);
}

uci.load('zmesh');
const g = uci.get_all('zmesh', 'global') || {};

if (g.enabled != '1' || g.role == 'agent' || g.fttr_slave == '1')
	exit(0);

const ssid = trim('' + (g.ssid || ''));
if (length(ssid) == 0)
	exit(0);

const key = trim('' + (g.passphrase || g.key || ''));
const enc_raw = trim('' + (g.encryption || 'sae-mixed'));

/* Protect factory-default Wi-Fi until user configures ZMesh or forces sync */
if (!force && ssid == 'ZMesh' && length(key) == 0 && g.onboard_state != 'configured')
	exit(0);

uci.load('wireless');
const radios = [];
let seen_5g = false;
uci.foreach('wireless', 'wifi-device', (s) => {
	const name = s['.name'];
	if (!name)
		return;
	let band = lc('' + (s.band || ''));
	if (band != '2g' && band != '5g' && band != '6g') {
		const hw = lc('' + (s.hwmode || ''));
		const ch = +(s.channel || 0);
		if (hw == '11a' || ch >= 36)
			band = '5g';
		else
			band = '2g';
	}
	if (band == '5g') {
		if (seen_5g)
			band = '5gh';
		else
			seen_5g = true;
	}
	push(radios, { name, band, sec: s });
});

if (length(radios) == 0)
	exit(0);

/* Locate optional local node override matching bridge MAC */
const bridge = trim('' + (g.bridge || 'br-lan'));
const local_mac = lc(trim('' + (readfile(`/sys/class/net/${bridge}/address`) || '')));
let local_ov = null;
if (length(local_mac) >= 12) {
	uci.foreach('zmesh', 'node', (s) => {
		if (lc(trim('' + (s.node_id || s.al_mac || ''))) == local_mac)
			local_ov = s;
	});
}

let changed = false;

function save_orig(sec, opt) {
	if (!sec || index(sec, 'zmesh_') == 0 || index(opt, 'zmesh_orig_') == 0)
		return;
	const okey = `zmesh_orig_${opt}`;
	if (uci.get('wireless', sec, okey) != null)
		return;
	const cur = uci.get('wireless', sec, opt);
	uci.set('wireless', sec, okey, (cur == null) ? '__unset__' : cur);
}

function set_if_diff(sec, opt, val) {
	const cur = uci.get('wireless', sec, opt);
	if (('' + (cur ?? '')) !== ('' + val)) {
		save_orig(sec, opt);
		uci.set('wireless', sec, opt, '' + val);
		changed = true;
	}
}

function del_if_set(sec, opt) {
	const cur = uci.get('wireless', sec, opt);
	if (cur != null) {
		save_orig(sec, opt);
		uci.delete('wireless', sec, opt);
		changed = true;
	}
}

function list_eq(a, b) {
	const aa = (type(a) == 'array') ? a : (a ? [ a ] : []);
	const bb = (type(b) == 'array') ? b : (b ? [ b ] : []);
	if (length(aa) != length(bb))
		return false;
	for (let i = 0; i < length(aa); i++) {
		if ('' + aa[i] !== '' + bb[i])
			return false;
	}
	return true;
}

function set_list_if_diff(sec, opt, arr) {
	const cur = uci.get('wireless', sec, opt);
	if (!list_eq(cur, arr)) {
		save_orig(sec, opt);
		uci.set('wireless', sec, opt, arr);
		changed = true;
	}
}

function normalize_sec(req_enc, req_key, band) {
	let e = trim('' + (req_enc || 'sae-mixed'));
	let k = trim('' + (req_key || ''));
	if (e == 'none' || length(k) < 8)
		return { enc: 'none', key: '' };
	if (!(e in [ 'sae-mixed', 'sae', 'psk2', 'psk-mixed', 'psk2+ccmp' ]))
		e = 'sae-mixed';
	if (band == '6g' && e != 'sae')
		e = 'sae';
	return { enc: e, key: k };
}

/*
 * M5-T1: Resolve tri-state roam_11r ('auto' | '0' | '1') via live zmeshd
 * ft_runtime.json, falling back to persisted roam_cluster_state.json at boot.
 */
function resolve_effective_11r(raw_mode) {
	const m = lc(trim('' + (raw_mode ?? 'auto')));
	if (m == '0' || m == 'false' || m == 'off')
		return false;
	if (m == '1' || m == 'true' || m == 'on')
		return true;

	const rt_path = getenv('ZMESH_FT_RUNTIME_JSON') || '/var/run/zmesh/ft_runtime.json';
	const rt_txt = readfile(rt_path);
	if (rt_txt) {
		try {
			const rt = json(rt_txt);
			if (type(rt) == 'object' && ('effective_11r' in rt))
				return !!rt.effective_11r;
		} catch (e) {}
	}

	const st_path = getenv('ZMESH_CLUSTER_STATE_JSON') || '/etc/zmesh/roam_cluster_state.json';
	const st_txt = readfile(st_path);
	if (st_txt) {
		try {
			const st = json(st_txt);
			if (type(st) == 'object') {
				if (st.had_hetero_nodes === true || st.last_effective_11r === false)
					return false;
			}
		} catch (e) {}
	}
	return true;
}

const smart_connect = (g.smart_connect != '0');
const sfx = g.essid_suffix || '-5G';
const hidden = (g.hidden == '1') ? '1' : '0';
const r11k = (g.roam_11k != '0') ? '1' : '0';
const r11v = (g.roam_11v != '0') ? '1' : '0';
const r11r = resolve_effective_11r(g.roam_11r);
const mdom = normalize_mdid_hex4(g.mobility_domain);
const acl_mode = trim('' + (g.acl_mode || 'disabled'));
const raw_acl = g.acl_mac;
const acl_list = (type(raw_acl) == 'array') ? raw_acl : (raw_acl ? [ raw_acl ] : []);

const guest_en = (g.guest_enabled == '1' && length(trim('' + (g.guest_ssid || ''))) > 0);
const guest_ssid = trim('' + (g.guest_ssid || 'ZMesh-Guest'));
const guest_key = trim('' + (g.guest_key || g.guest_passphrase || ''));
const iot_en = (g.iot_enabled == '1' && length(trim('' + (g.iot_ssid || ''))) > 0);
const iot_ssid = trim('' + (g.iot_ssid || 'ZMesh-IoT'));
const iot_key = trim('' + (g.iot_key || g.iot_passphrase || ''));

const all_ifaces = [];
uci.foreach('wireless', 'wifi-iface', (s) => {
	push(all_ifaces, s);
});

const keep_guest = {};
const keep_iot = {};

for (let r in radios) {
	const dev = r.name;
	const band = r.band;

	/* Optional local radio overrides from zmesh node section */
	if (local_ov) {
		const rk = `band_${band}`;
		const ch = trim('' + (local_ov[`${rk}_channel`] || ''));
		const ht = trim('' + (local_ov[`${rk}_htmode`] || ''));
		const txp = trim('' + (local_ov[`${rk}_txpower`] || ''));
		const dis = local_ov[`${rk}_disabled`];
		if (length(ch) > 0)
			set_if_diff(dev, 'channel', ch);
		if (length(ht) > 0 && ht != 'auto')
			set_if_diff(dev, 'htmode', ht);
		if (length(txp) > 0 && txp != 'auto' && +txp > 0)
			set_if_diff(dev, 'txpower', '' + int(+txp));
		else if (txp == 'auto')
			del_if_set(dev, 'txpower');
		if (dis != null)
			set_if_diff(dev, 'disabled', dis == '1' ? '1' : '0');
	}

	/* Find primary LAN AP wifi-iface for this radio */
	let primary = null;
	for (let s in all_ifaces) {
		if (s.device != dev || s.mode != 'ap')
			continue;
		const sn = s['.name'] || '';
		if (index(sn, 'zmesh_guest_') == 0 || index(sn, 'zmesh_iot_') == 0 ||
		    index(sn, 'zmesh_extra_') == 0 || index(sn, 'zmesh_bh_') == 0)
			continue;
		if (s.network && s.network != 'lan')
			continue;
		if (!primary || sn == `default_${dev}`)
			primary = s;
	}

	if (primary) {
		const psec = primary['.name'];
		let t_ssid = ssid;
		let t_enc = enc_raw;
		let t_key = key;
		if (!smart_connect && band == '5g') {
			t_ssid = length(trim('' + (g.ssid_5g || ''))) > 0 ? trim('' + g.ssid_5g) : (ssid + sfx);
			t_enc = length(trim('' + (g.encryption_5g || ''))) > 0 ? trim('' + g.encryption_5g) : enc_raw;
			t_key = (g.key_5g != null && length(trim('' + g.key_5g)) > 0) ? trim('' + g.key_5g) : key;
		} else if (!smart_connect && (band == '5gh' || band == '6g')) {
			const fb5 = length(trim('' + (g.ssid_5g || ''))) > 0 ? trim('' + g.ssid_5g) : (ssid + (band == '6g' ? '-6G' : '-5G2'));
			t_ssid = length(trim('' + (g.ssid_5gh || ''))) > 0 ? trim('' + g.ssid_5gh) : fb5;
			t_enc = length(trim('' + (g.encryption_5gh || ''))) > 0 ? trim('' + g.encryption_5gh) : (g.encryption_5g || enc_raw);
			t_key = (g.key_5gh != null && length(trim('' + g.key_5gh)) > 0) ? trim('' + g.key_5gh) : ((g.key_5g != null && length(trim('' + g.key_5g)) > 0) ? trim('' + g.key_5g) : key);
		}
		const ov_ssid = local_ov ? trim('' + (local_ov.ssid_override || '')) : '';
		if (length(ov_ssid) > 0)
			t_ssid = ov_ssid;
		const sec_cfg = normalize_sec(t_enc, t_key, band);

		set_if_diff(psec, 'ssid', t_ssid);
		set_if_diff(psec, 'encryption', sec_cfg.enc);
		if (sec_cfg.enc == 'none')
			del_if_set(psec, 'key');
		else
			set_if_diff(psec, 'key', sec_cfg.key);
		set_if_diff(psec, 'hidden', hidden);
		set_if_diff(psec, 'ieee80211k', r11k);
		set_if_diff(psec, 'bss_transition', r11v);
		set_if_diff(psec, 'wnm_sleep_mode', r11v);

		if (r11r && sec_cfg.enc != 'none' && length(sec_cfg.key) >= 8) {
			const is_sae = (sec_cfg.enc == 'sae' || sec_cfg.enc == 'sae-mixed');
			set_if_diff(psec, 'ieee80211r', '1');
			set_if_diff(psec, 'mobility_domain', mdom);
			set_if_diff(psec, 'ft_over_ds', '0');
			if (is_sae) {
				const kh_key = derive_ft_kh_key(sec_cfg.key, mdom, t_ssid);
				set_if_diff(psec, 'ft_psk_generate_local', '0');
				set_list_if_diff(psec, 'r0kh', [ `ff:ff:ff:ff:ff:ff,*,${kh_key}` ]);
				set_list_if_diff(psec, 'r1kh', [ `00:00:00:00:00:00,00:00:00:00:00:00,${kh_key}` ]);
			} else {
				set_if_diff(psec, 'ft_psk_generate_local', '1');
				del_if_set(psec, 'r0kh');
				del_if_set(psec, 'r1kh');
			}
		} else {
			set_if_diff(psec, 'ieee80211r', '0');
			del_if_set(psec, 'ft_psk_generate_local');
			del_if_set(psec, 'r0kh');
			del_if_set(psec, 'r1kh');
		}

		if ((acl_mode == 'allow' || acl_mode == 'deny') && length(acl_list) > 0) {
			set_if_diff(psec, 'macfilter', acl_mode);
			set_list_if_diff(psec, 'maclist', acl_list);
		} else {
			del_if_set(psec, 'macfilter');
			del_if_set(psec, 'maclist');
		}
	}

	if (guest_en && (band == '2g' || band == '5g')) {
		const gsec = `zmesh_guest_${dev}`;
		keep_guest[gsec] = true;
		if (!uci.get('wireless', gsec)) {
			uci.set('wireless', gsec, 'wifi-iface');
			changed = true;
		}
		const gcfg = normalize_sec(length(guest_key) >= 8 ? 'psk2' : 'none', guest_key, band);
		set_if_diff(gsec, 'device', dev);
		set_if_diff(gsec, 'network', 'lan');
		set_if_diff(gsec, 'mode', 'ap');
		set_if_diff(gsec, 'ssid', guest_ssid);
		set_if_diff(gsec, 'encryption', gcfg.enc);
		if (gcfg.enc == 'none')
			del_if_set(gsec, 'key');
		else
			set_if_diff(gsec, 'key', gcfg.key);
		set_if_diff(gsec, 'isolate', '1');
		set_if_diff(gsec, 'disabled', '0');
	}

	if (iot_en && band == '2g') {
		const isec = `zmesh_iot_${dev}`;
		keep_iot[isec] = true;
		if (!uci.get('wireless', isec)) {
			uci.set('wireless', isec, 'wifi-iface');
			changed = true;
		}
		const icfg = normalize_sec(length(iot_key) >= 8 ? 'psk2' : 'none', iot_key, band);
		set_if_diff(isec, 'device', dev);
		set_if_diff(isec, 'network', 'lan');
		set_if_diff(isec, 'mode', 'ap');
		set_if_diff(isec, 'ssid', iot_ssid);
		set_if_diff(isec, 'encryption', icfg.enc);
		if (icfg.enc == 'none')
			del_if_set(isec, 'key');
		else
			set_if_diff(isec, 'key', icfg.key);
		set_if_diff(isec, 'disabled', '0');
	}
}

for (let s in all_ifaces) {
	const sn = s['.name'] || '';
	if (index(sn, 'zmesh_guest_') == 0 && !keep_guest[sn]) {
		uci.delete('wireless', sn);
		changed = true;
	}
	if (index(sn, 'zmesh_iot_') == 0 && !keep_iot[sn]) {
		uci.delete('wireless', sn);
		changed = true;
	}
}

if (changed) {
	uci.commit('wireless');
	if (!dry_run && !no_reload)
		system('ubus call network reload >/dev/null 2>&1 || (/sbin/wifi reload >/dev/null 2>&1 &)');
}
exit(0);
