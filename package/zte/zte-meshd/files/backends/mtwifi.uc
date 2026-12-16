// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, writefile, access, glob, basename, mkdir, unlink, popen } from 'fs';
import { cursor } from 'uci';

const DAT_BAK_DIR = '/etc/zte-mesh-mtwifi-dat.bak';

function is_safe_ifname(ifn) {
	return match('' + (ifn ?? ''), /^[0-9A-Za-z_.-]{1,16}$/) != null;
}

function is_valid_mac(mac) {
	return match(lc('' + (mac ?? '')), /^[0-9a-f]{2}(:[0-9a-f]{2}){5}$/) != null;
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

function detect_mtk_wed() {
	const active = access('/sys/module/warp') ||
		       access('/proc/mtketh/wed') ||
		       length(glob('/sys/kernel/debug/wed*')) > 0;
	return { supported: active, active: active };
}

function infer_mtwifi_band(sec_name, s) {
	const b = lc('' + (s?.band || ''));
	if (b == '5g' || b == '5ghz')
		return '5g';
	if (b == '2g' || b == '2.4g' || b == '2ghz')
		return '2g';
	const hw = lc('' + (s?.hwmode || ''));
	if (index(hw, 'a') >= 0 || +(s?.channel || 0) > 14 || index(lc(sec_name), '_2') > 0)
		return '5g';
	return '2g';
}

function annotate_triband_5g(radios) {
	const idx5 = [];
	for (let i = 0; i < length(radios); i++) {
		if (radios[i].band == '5g')
			push(idx5, i);
	}
	if (length(idx5) < 2)
		return radios;
	for (let k = 0; k < length(idx5); k++) {
		const r = radios[idx5[k]];
		const ch_num = +(r.channel || 0);
		const is_high = (ch_num >= 100) || (ch_num == 0 && k > 0);
		r.subband = is_high ? '5gh' : '5gl';
		r.supported_channels = is_high ?
			[ 'auto', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ] :
			[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64' ];
	}
	return radios;
}

function map_mtwifi_uci_enc(enc, key) {
	if (enc == 'none' || length('' + (key || '')) < 8)
		return 'none';
	if (enc == 'sae')
		return 'sae';
	if (enc == 'sae-mixed')
		return 'sae-mixed';
	return 'psk2+ccmp';
}

function update_dat_kv(raw, kv) {
	const lines = split('' + (raw || ''), '\n');
	const seen = {};
	const out = [];

	for (let line in lines) {
		const eq = index(line, '=');
		if (eq > 0 && substr(line, 0, 1) != '#') {
			const k = substr(line, 0, eq);
			if (k in kv) {
				push(out, `${k}=${kv[k]}`);
				seen[k] = true;
				continue;
			}
		}
		push(out, line);
	}
	for (let k, v in kv) {
		if (!seen[k])
			push(out, `${k}=${v}`);
	}
	return join('\n', out);
}

function apply_dat_fallback(profile, node_ov, ctx) {
	const dats = glob('/etc/wireless/mediatek/*.dat');
	if (!length(dats))
		return false;

	mkdir(DAT_BAK_DIR);
	const sfx = profile.essid_suffix || '-5G';
	const has_key = (length(profile.key || '') >= 8 && profile.encryption != 'none');
	const auth_mode = !has_key ? 'OPEN' :
			  (profile.encryption == 'sae' ? 'WPA3PSK' :
			  (profile.encryption == 'sae-mixed' ? 'WPA2PSK;WPA3PSK' : 'WPA2PSK'));
	const enc_type = has_key ? 'AES' : 'NONE';
	const acl_pol = (profile.acl_mode == 'allow') ? '1' : (profile.acl_mode == 'deny' ? '2' : '0');
	const acl_str = join(';', profile.acl_macs || []);

	for (let dp in dats) {
		const raw = readfile(dp);
		if (!raw)
			continue;
		const bn = basename(dp);
		if (!access(`${DAT_BAK_DIR}/${bn}`))
			writefile(`${DAT_BAK_DIR}/${bn}`, raw);

		const bn_lc = lc(bn);
		const is_5g = (index(bn_lc, '_2.') > 0 || index(bn_lc, '5g') >= 0 || index(raw, 'WirelessMode=17') >= 0);
		const bkey = is_5g ? 'band_5g' : 'band_2g';
		const base_ssid = node_ov?.ssid_override || profile.ssid;
		let vap_ssid = utf8_truncate(base_ssid, 32);
		let b_enc = profile.encryption || 'sae-mixed';
		let b_key = profile.key || '';
		if (!profile.smart_connect && is_5g) {
			if (!node_ov?.ssid_override)
				vap_ssid = length(profile.ssid_5g || '') ?
					   utf8_truncate(profile.ssid_5g, 32) :
					   (utf8_truncate(base_ssid, 32 - length(sfx)) + sfx);
			b_enc = profile.encryption_5g || b_enc;
			b_key = (profile.key_5g != null) ? profile.key_5g : b_key;
		}
		const b_has_key = (length(b_key) >= 8 && b_enc != 'none');
		const b_auth = !b_has_key ? 'OPEN' :
			       (b_enc == 'sae' ? 'WPA3PSK' :
			       (b_enc == 'sae-mixed' ? 'WPA2PSK;WPA3PSK' : 'WPA2PSK'));
		const b_enc_type = b_has_key ? 'AES' : 'NONE';

		const kv = {
			SSID1: ctx.sched_mute_all ? '' : vap_ssid,
			AuthMode: b_auth,
			EncrypType: b_enc_type,
			HideSSID: profile.hidden ? '1' : '0',
			FtSupport: profile.ieee80211r ? '1' : '0',
			FtMdId: substr(profile.mobility_domain || '4f57', 0, 2),
			FtOverDs: profile.ft_over_ds ? '1' : '0',
			RRMEnable: profile.ieee80211k ? '1' : '0',
			WNMEnable: profile.ieee80211v ? '1' : '0',
			EnableMWDS: '1',
			AccessPolicy0: acl_pol,
			ACLAddEntry0: acl_str
		};
		if (b_has_key)
			kv.WPAPSK1 = b_key;
		const ch_ov = node_ov?.[`${bkey}_channel`];
		if (ch_ov && ch_ov != 'auto') {
			kv.Channel = '' + ch_ov;
			kv.AutoChannelSelect = '0';
		}
		writefile(dp, update_dat_kv(raw, kv));
	}
	system('/sbin/wifi reload >/dev/null 2>&1 &');
	return true;
}

export default {
	name: 'mtwifi',
	custom_wireless: true,
	custom_telemetry: true,
	backhaul_ifname: 'apclii0',
	backhaul_proto: 'mwds',

	detect: function() {
		if (access('/sys/module/mt_wifi') || access('/etc/wireless/mediatek'))
			return true;
		const uci = cursor();
		if (uci.load('wireless')) {
			let hit = false;
			uci.foreach('wireless', 'wifi-device', (s) => {
				const t = lc('' + (s.type || s.vendor || ''));
				if (t == 'mtwifi' || t == 'mt_dbdc' || t == 'ralink' || t == 'mediatek')
					hit = true;
			});
			if (hit)
				return true;
		}
		return (access('/sys/class/net/ra0') || access('/sys/class/net/rax0')) &&
		       length(glob('/sys/class/ieee80211/phy*')) == 0;
	},

	match: function(phy_path) {
		return false;
	},

	probe_radios: function() {
		const uci = cursor();
		const radios = [];
		const wed = detect_mtk_wed();

		if (uci.load('wireless')) {
			uci.foreach('wireless', 'wifi-device', (s) => {
				const sec = s['.name'];
				const band = infer_mtwifi_band(sec, s);
				const max_ht = (band == '5g') ?
					[ 'HE20', 'HE40', 'HE80', 'HE160', 'VHT80' ] :
					[ 'HE20', 'HE40', 'HT20', 'HT40' ];
				const chans = (band == '5g') ?
					[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ] :
					[ 'auto', '1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13' ];
				push(radios, {
					section: sec,
					driver: 'mtwifi',
					band: band,
					subband: band,
					channel: s.channel || 'auto',
					htmode: s.htmode || (band == '5g' ? 'HE160' : 'HE40'),
					txpower: +(s.txpower || 20),
					disabled: s.disabled == '1',
					supported_htmodes: max_ht,
					supported_channels: chans,
					supports_80211s: false,
					supports_wds: true,
					prefer_wds_backhaul: true,
					woe: wed
				});
			});
		}

		if (!length(radios) && (length(glob('/etc/wireless/mediatek/*.dat')) > 0 || access('/sys/class/net/ra0'))) {
			push(radios, {
				section: 'mtwifi_2g',
				driver: 'mtwifi',
				band: '2g',
				subband: '2g',
				channel: 'auto',
				htmode: 'HE40',
				txpower: 20,
				disabled: false,
				supported_htmodes: [ 'HE20', 'HE40', 'HT40' ],
				supported_channels: [ 'auto', '1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13' ],
				supports_80211s: false,
				supports_wds: true,
				prefer_wds_backhaul: true,
				woe: wed
			});
			push(radios, {
				section: 'mtwifi_5g',
				driver: 'mtwifi',
				band: '5g',
				subband: '5g',
				channel: 'auto',
				htmode: 'HE160',
				txpower: 20,
				disabled: false,
				supported_htmodes: [ 'HE40', 'HE80', 'HE160' ],
				supported_channels: [ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ],
				supports_80211s: false,
				supports_wds: true,
				prefer_wds_backhaul: true,
				woe: wed
			});
		}

		return annotate_triband_5g(radios);
	},

	cap_htmode: function(band, requested) {
		const allowed = (band == '5g') ?
			[ 'HE20', 'HE40', 'HE80', 'HE160', 'VHT80', 'HT40' ] :
			[ 'HE20', 'HE40', 'HT20', 'HT40' ];
		return (requested in allowed) ? requested : (band == '5g' ? 'HE160' : 'HE40');
	},

	set_woe: function(enable) {},

	teardown_wireless: function() {
		let restored = false;
		for (let bp in glob(`${DAT_BAK_DIR}/*.dat`)) {
			const bn = basename(bp);
			const raw = readfile(bp);
			if (raw && access(`/etc/wireless/mediatek/${bn}`)) {
				writefile(`/etc/wireless/mediatek/${bn}`, raw);
				unlink(bp);
				restored = true;
			}
		}
		if (restored)
			system('/sbin/wifi reload >/dev/null 2>&1 &');
		return restored;
	},

	/* Compile closed-source mtwifi UCI (or .dat fallback) with warm-standby MWDS + ApCli backhaul */
	apply_wireless: function(profile, node_ov, ctx) {
		const uci = cursor();
		let dev_count = 0;
		const devs = [];

		if (uci.load('wireless')) {
			uci.foreach('wireless', 'wifi-device', (s) => {
				dev_count++;
				push(devs, { section: s['.name'], band: infer_mtwifi_band(s['.name'], s), raw: s });
			});
		}

		if (dev_count == 0)
			return apply_dat_fallback(profile, node_ov, ctx);

		let cnt5 = 0;
		for (let d in devs)
			if (d.band == '5g') cnt5++;
		let idx5 = 0;
		for (let d in devs) {
			if (d.band == '5g' && cnt5 >= 2) {
				const chn = +(d.raw.channel || 0);
				d.subband = ((chn >= 100) || (chn == 0 && idx5 > 0)) ? '5gh' : '5gl';
				idx5++;
			} else {
				d.subband = d.band;
			}
		}

		const stale = [];
		uci.foreach('wireless', 'wifi-iface', (s) => {
			if (s.zmesh_managed == '1') {
				push(stale, s['.name']);
			} else if (s.disabled != '1') {
				uci.set('wireless', s['.name'], 'disabled', '1');
				uci.set('wireless', s['.name'], 'zmesh_suspended', '1');
			}
		});
		for (let sec in stale)
			uci.delete('wireless', sec);

		const sfx = profile.essid_suffix || '-5G';
		const acl_pol = (profile.acl_mode == 'allow') ? '1' : (profile.acl_mode == 'deny' ? '2' : '0');
		let bh_created = false;
		let bh_ap_created = false;

		for (let d in devs) {
			const band = d.band;
			const is_5gh = (d.subband == '5gh');
			const sec_key = replace(d.section, /[^0-9A-Za-z_]/g, '_');
			const pfx = (band == '5g') ? 'rax' : 'ra';
			const apcli_if = (band == '5g') ? 'apclii0' : 'apcli0';
			const bkey = is_5gh ? 'band_5gh' : `band_${band}`;
			const fb_bkey = `band_${band}`;
			let vap_idx = 0;

			const dis = ((node_ov?.[`${bkey}_disabled`] ?? node_ov?.[`${fb_bkey}_disabled`]) == '1') ? '1' : '0';
			let chan = node_ov?.[`${bkey}_channel`] || node_ov?.[`${fb_bkey}_channel`] || d.raw.channel || 'auto';
			if (!is_5gh && band == profile.backhaul_band && profile.backhaul_mode != 'wired' &&
			    profile.arch_mode != 'zte_oem_1905')
				chan = profile.backhaul_channel || '36';
			let safe_ht = this.cap_htmode(band, node_ov?.[`${bkey}_htmode`] || node_ov?.[`${fb_bkey}_htmode`] || d.raw.htmode);
			if (profile.wifi5_compat)
				safe_ht = (band == '5g') ? 'VHT80' : 'HT40';

			uci.set('wireless', d.section, 'disabled', dis);
			uci.set('wireless', d.section, 'channel', chan);
			uci.set('wireless', d.section, 'htmode', safe_ht);
			const txp_ov = node_ov?.[`${bkey}_txpower`] || node_ov?.[`${fb_bkey}_txpower`];
			if (txp_ov)
				uci.set('wireless', d.section, 'txpower', '' + txp_ov);
			else
				uci.delete('wireless', d.section, 'txpower');

			/* 1. Main AP VAP (`ra0` / `rax0`) with MTK 4-addr MWDS enabled */
			if (!ctx.sched_mute_all) {
				const ap_sec = `zmesh_ap_${sec_key}`;
				const raw_ssid = node_ov?.ssid_override || profile.ssid;
				let vap_ssid = utf8_truncate(raw_ssid, 32);
				let vap_key = profile.key || '';
				let vap_enc_raw = profile.encryption || 'sae-mixed';
				if (!profile.smart_connect && band == '5g') {
					if (is_5gh && length(profile.ssid_5gh || '') && !node_ov?.ssid_override) {
						vap_ssid = utf8_truncate(profile.ssid_5gh, 32);
						vap_enc_raw = profile.encryption_5gh || profile.encryption_5g || vap_enc_raw;
						vap_key = (profile.key_5gh != null) ? profile.key_5gh : ((profile.key_5g != null) ? profile.key_5g : vap_key);
					} else {
						if (!node_ov?.ssid_override)
							vap_ssid = length(profile.ssid_5g || '') ?
								   utf8_truncate(profile.ssid_5g, 32) :
								   (utf8_truncate(raw_ssid, 32 - length(sfx)) + sfx);
						vap_enc_raw = profile.encryption_5g || vap_enc_raw;
						vap_key = (profile.key_5g != null) ? profile.key_5g : vap_key;
					}
				}
				const enc = map_mtwifi_uci_enc(vap_enc_raw, vap_key);

				const has_split_bh = ((ctx.role == 'controller' && profile.oem_direct_pair != false) ||
						      (ctx.role == 'agent' && length(profile.bh_ssid || '') > 0 && length(profile.bh_key || '') >= 8)) &&
						     profile.backhaul_mode != 'wired' &&
						     length(ctx.bh_ap_ssid || '') > 0 && length(ctx.bh_ap_key || '') >= 9;
				uci.set('wireless', ap_sec, 'wifi-iface');
				uci.set('wireless', ap_sec, 'zmesh_managed', '1');
				uci.set('wireless', ap_sec, 'device', d.section);
				uci.set('wireless', ap_sec, 'ifname', `${pfx}${vap_idx++}`);
				uci.set('wireless', ap_sec, 'network', 'lan');
				uci.set('wireless', ap_sec, 'mode', 'ap');
				uci.set('wireless', ap_sec, 'mwds', '1');
				uci.set('wireless', ap_sec, 'wds', '1');
				if (profile.backhaul_mode != 'wired') {
					uci.set('wireless', ap_sec, 'multi_ap', has_split_bh ? '2' : '3');
					uci.set('wireless', ap_sec, 'multi_ap_profile', '2');
					if (has_split_bh) {
						uci.set('wireless', ap_sec, 'multi_ap_backhaul_ssid', ctx.bh_ap_ssid);
						uci.set('wireless', ap_sec, 'multi_ap_backhaul_key', ctx.bh_ap_key);
					}
				}
				if (!profile.hidden && enc != 'none')
					uci.set('wireless', ap_sec, 'wps_pushbutton', '1');
				uci.set('wireless', ap_sec, 'ssid', vap_ssid);
				uci.set('wireless', ap_sec, 'hidden', profile.hidden ? '1' : '0');
				uci.set('wireless', ap_sec, 'encryption', enc);
				if (enc != 'none')
					uci.set('wireless', ap_sec, 'key', vap_key);

				if (profile.ieee80211r && enc != 'none') {
					uci.set('wireless', ap_sec, 'ieee80211r', '1');
					uci.set('wireless', ap_sec, 'ft_support', '1');
					uci.set('wireless', ap_sec, 'mobility_domain', profile.mobility_domain);
					uci.set('wireless', ap_sec, 'ft_over_ds', profile.ft_over_ds ? '1' : '0');
				}
				if (profile.ieee80211k)
					uci.set('wireless', ap_sec, 'ieee80211k', '1');
				if (profile.ieee80211v)
					uci.set('wireless', ap_sec, 'ieee80211v', '1');

				if (acl_pol != '0' && length(profile.acl_macs || []) > 0) {
					uci.set('wireless', ap_sec, 'macpolicy', acl_pol);
					uci.set('wireless', ap_sec, 'macfilter', profile.acl_mode);
					uci.set('wireless', ap_sec, 'maclist', profile.acl_macs);
				}
			}

			/* 2. Guest AP VAP (`ra1` / `rax1`) */
			if (profile.guest_enabled && !ctx.sched_mute_all && !ctx.sched_mute_guest) {
				const g_sec = `zmesh_guest_${sec_key}`;
				const g_enc = map_mtwifi_uci_enc('psk2', profile.guest_key);
				uci.set('wireless', g_sec, 'wifi-iface');
				uci.set('wireless', g_sec, 'zmesh_managed', '1');
				uci.set('wireless', g_sec, 'device', d.section);
				uci.set('wireless', g_sec, 'ifname', `${pfx}${vap_idx++}`);
				uci.set('wireless', g_sec, 'network', 'lan');
				uci.set('wireless', g_sec, 'mode', 'ap');
				uci.set('wireless', g_sec, 'isolate', '1');
				uci.set('wireless', g_sec, 'noforward', '1');
				uci.set('wireless', g_sec, 'ssid', utf8_truncate(profile.guest_ssid, 32));
				uci.set('wireless', g_sec, 'encryption', g_enc);
				if (g_enc != 'none')
					uci.set('wireless', g_sec, 'key', profile.guest_key);
			}

			/* 2b. Dedicated 2.4GHz WPA2-PSK IoT VAP */
			if (profile.iot_enabled && band == '2g' && !ctx.sched_mute_all && length(profile.iot_ssid || '') > 0) {
				const iot_sec = `zmesh_iot_${sec_key}`;
				const iot_enc = map_mtwifi_uci_enc('psk2', profile.iot_key);
				uci.set('wireless', iot_sec, 'wifi-iface');
				uci.set('wireless', iot_sec, 'zmesh_managed', '1');
				uci.set('wireless', iot_sec, 'device', d.section);
				uci.set('wireless', iot_sec, 'ifname', `${pfx}${vap_idx++}`);
				uci.set('wireless', iot_sec, 'network', 'lan');
				uci.set('wireless', iot_sec, 'mode', 'ap');
				uci.set('wireless', iot_sec, 'ssid', utf8_truncate(profile.iot_ssid, 32));
				uci.set('wireless', iot_sec, 'encryption', iot_enc);
				if (iot_enc != 'none')
					uci.set('wireless', iot_sec, 'key', profile.iot_key);
			}

			/* 3. Extra Multi-BSS Slots (`ra2..` / `rax2..`) */
			if (!ctx.sched_mute_all) {
				let slot_idx = 0;
				for (let eb in (profile.extra_bss || [])) {
					slot_idx++;
					if (!eb.enabled || !length(eb.ssid || '') || slot_idx > 4)
						continue;
					if (eb.band != 'both' && eb.band != band)
						continue;
					const e_sec = `zmesh_ext${slot_idx}_${sec_key}`;
					const e_enc = map_mtwifi_uci_enc(eb.encryption || 'psk2', eb.key);
					uci.set('wireless', e_sec, 'wifi-iface');
					uci.set('wireless', e_sec, 'zmesh_managed', '1');
					uci.set('wireless', e_sec, 'device', d.section);
					uci.set('wireless', e_sec, 'ifname', `${pfx}${vap_idx++}`);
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

			/* 4a. Hidden 4-addr backhaul AP for EasyMesh bSTA onboarding & Agent daisy-chaining */
			const want_mt_bh_ap = ((ctx.role == 'controller' && profile.oem_direct_pair != false) ||
					       (ctx.role == 'agent' && length(profile.bh_ssid || '') > 0 && length(profile.bh_key || '') >= 8));
			if (!bh_ap_created && want_mt_bh_ap &&
			    band == profile.backhaul_band && profile.backhaul_mode != 'wired' &&
			    length(ctx.bh_ap_ssid || '') > 0 && length(ctx.bh_ap_key || '') >= 8) {
				bh_ap_created = true;
				const bap = 'zmesh_bh_ap';
				uci.set('wireless', bap, 'wifi-iface');
				uci.set('wireless', bap, 'zmesh_managed', '1');
				uci.set('wireless', bap, 'device', d.section);
				uci.set('wireless', bap, 'ifname', 'zmesh_bh_ap');
				uci.set('wireless', bap, 'network', 'lan');
				uci.set('wireless', bap, 'mode', 'ap');
				uci.set('wireless', bap, 'mwds', '1');
				uci.set('wireless', bap, 'wds', '1');
				uci.set('wireless', bap, 'multi_ap', '1');
				uci.set('wireless', bap, 'multi_ap_profile', '2');
				uci.set('wireless', bap, 'hidden', '1');
				uci.set('wireless', bap, 'ssid', ctx.bh_ap_ssid);
				uci.set('wireless', bap, 'encryption', 'psk2+ccmp');
				uci.set('wireless', bap, 'key', ctx.bh_ap_key);
			}

			/*
			 * 4b. Agent 4-address MWDS / Multi-AP ApCli Wireless Backhaul (`apclii0` / `apcli0`)
			 */
			if (!bh_created && ctx.role == 'agent' && band == profile.backhaul_band &&
			    profile.backhaul_mode != 'wired' &&
			    (profile.arch_mode != 'zte_oem_1905' || length(profile.bsta_ssid || '') > 0)) {
				bh_created = true;
				const use_bsta = length(profile.bsta_ssid || '') > 0;
				const bh_5g = (!profile.smart_connect && band == '5g');
				const bh_ssid = use_bsta ? utf8_truncate(profile.bsta_ssid, 32) :
						(bh_5g ?
						 (length(profile.ssid_5g || '') ?
						  utf8_truncate(profile.ssid_5g, 32) :
						  (utf8_truncate(profile.ssid, 32 - length(sfx)) + sfx)) :
						 utf8_truncate(profile.ssid, 32));
				const bh_key = use_bsta ? (profile.bsta_key || '') :
					       (bh_5g ? ((profile.key_5g != null) ? profile.key_5g : (profile.key || '')) : (profile.key || ''));
				const bh_enc_raw = use_bsta ? (profile.bsta_enc || 'psk2') :
						   (bh_5g ? (profile.encryption_5g || profile.encryption || 'sae-mixed') : (profile.encryption || 'sae-mixed'));
				const bh_enc = map_mtwifi_uci_enc(bh_enc_raw, bh_key);
				const m_sec = 'zmesh_bh';
				uci.set('wireless', m_sec, 'wifi-iface');
				uci.set('wireless', m_sec, 'zmesh_managed', '1');
				uci.set('wireless', m_sec, 'device', d.section);
				uci.set('wireless', m_sec, 'ifname', apcli_if);
				uci.set('wireless', m_sec, 'network', 'lan');
				uci.set('wireless', m_sec, 'disabled', '0');
				uci.set('wireless', m_sec, 'mode', 'sta');
				uci.set('wireless', m_sec, 'mwds', '1');
				uci.set('wireless', m_sec, 'wds', '1');
				uci.set('wireless', m_sec, 'multi_ap', '1');
				uci.set('wireless', m_sec, 'multi_ap_profile', '2');
				uci.set('wireless', m_sec, 'ssid', bh_ssid);
				uci.set('wireless', m_sec, 'encryption', bh_enc);
				if (bh_enc != 'none')
					uci.set('wireless', m_sec, 'key', bh_key);
			}
		}

		uci.commit('wireless');
		system('/sbin/wifi reload >/dev/null 2>&1 &');
		return true;
	},

	collect_clients: function() {
		const clients = [];
		const net_devs = [ ...glob('/sys/class/net/ra*'), ...glob('/sys/class/net/rax*') ];
		const seen_if = {};
		const vap_meta = {};
		const uci = cursor();
		if (uci.load('wireless')) {
			uci.foreach('wireless', 'wifi-iface', (s) => {
				if (!s.ifname) return;
				const sn = '' + (s['.name'] || '');
				const vrole = (index(sn, 'zmesh_guest_') == 0) ? 'guest' :
					      ((index(sn, 'zmesh_iot_') == 0) ? 'iot' : 'main');
				vap_meta[s.ifname] = { ssid: s.ssid || '', vap_role: vrole };
			});
		}

		for (let p in net_devs) {
			const ifn = basename(p);
			if (seen_if[ifn] || !is_safe_ifname(ifn) || index(ifn, 'apcli') == 0 || ifn == 'zmesh_bh_ap')
				continue;
			seen_if[ifn] = true;
			if (trim(readfile(`${p}/operstate`) || '') == 'down')
				continue;

			const is_5g = (index(ifn, 'rax') == 0);
			const bmac = lc(trim(readfile(`${p}/address`) || ''));
			const vmeta = vap_meta[ifn] || { ssid: '', vap_role: 'main' };
			const fp = popen(`/usr/bin/iwinfo ${ifn} assoclist 2>/dev/null`, 'r');
			if (!fp)
				continue;
			const out = fp.read('all') || '';
			fp.close();

			let cur = null;
			for (let line in split(out, '\n')) {
				const m_sta = match(line, /^([0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5})\s+(-?[0-9]+)\s+dBm/);
				if (m_sta) {
					if (cur) push(clients, cur);
					cur = {
						mac: lc(m_sta[1]),
						bssid: bmac,
						ssid: vmeta.ssid,
						vap_role: vmeta.vap_role,
						conn_type: 'wifi',
						ifname: ifn,
						band: is_5g ? '5G' : '2.4G',
						wifi_gen: 0,
						signal: +m_sta[3],
						rx_mbps: 0,
						tx_mbps: 0
					};
					continue;
				}
				if (cur) {
					const m_rx = match(line, /RX:\s*([0-9.]+)\s*MBit/i);
					if (m_rx) cur.rx_mbps = int(+m_rx[1]);
					const m_tx = match(line, /TX:\s*([0-9.]+)\s*MBit/i);
					if (m_tx) cur.tx_mbps = int(+m_tx[1]);
					if (index(line, 'EHT') >= 0) cur.wifi_gen = 7;
					else if (index(line, 'HE') >= 0 && cur.wifi_gen < 6) cur.wifi_gen = 6;
					else if (index(line, 'VHT') >= 0 && cur.wifi_gen < 5) cur.wifi_gen = 5;
					else if (index(line, 'MCS') >= 0 && cur.wifi_gen < 4) cur.wifi_gen = 4;
				}
			}
			if (cur) push(clients, cur);
		}
		return clients;
	},

	kick_client: function(ifname, mac) {
		const m = lc('' + (mac ?? ''));
		if (!is_valid_mac(m))
			return;
		if (ifname && is_safe_ifname(ifname)) {
			system(`iwpriv ${ifname} set DisConnectSta=${m} >/dev/null 2>&1`);
			return;
		}
		for (let p in [ ...glob('/sys/class/net/ra*'), ...glob('/sys/class/net/rax*') ]) {
			const ifn = basename(p);
			if (is_safe_ifname(ifn) && index(ifn, 'apcli') != 0 && ifn != 'zmesh_bh_ap')
				system(`iwpriv ${ifn} set DisConnectSta=${m} >/dev/null 2>&1`);
		}
	}
};
