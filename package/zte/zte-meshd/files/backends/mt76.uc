// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, writefile, access, basename, realpath } from 'fs';
import { cursor } from 'uci';

/* WOE offload exists only in the patched mt7915e; mt7996e (MT7993 on the
 * G100S/G100P-17N3) has no zte_woe_en, so only use the parameter if present. */
const WOE_PARAMS = [
	'/sys/module/mt7915e/parameters/zte_woe_en',
	'/sys/module/mt7996e/parameters/zte_woe_en'
];

function woe_param() {
	for (let p in WOE_PARAMS)
		if (access(p))
			return p;
	return null;
}

function detect_woe() {
	const p = woe_param();
	if (!p)
		return { supported: false, active: false };
	const v = trim(readfile(p) || '');
	return { supported: true, active: (v == 'Y' || v == '1') };
}

/* Wi-Fi 7 (mt7996e: MT7990/MT7992/MT7993/MT7996) radios take EHT modes. */
function has_eht() {
	return !!access('/sys/module/mt7996e');
}

function infer_band(s) {
	const b = lc('' + (s?.band || ''));
	if (b == '6g' || b == '6ghz')
		return '6g';
	if (b == '5g' || b == '5ghz')
		return '5g';
	if (b == '2g' || b == '2.4g' || b == '2ghz')
		return '2g';
	const hw = lc('' + (s?.hwmode || ''));
	if (index(hw, 'a') >= 0 || +(s?.channel || 0) > 14)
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

export default {
	name: 'mt76',

	match: function(phy_path) {
		const drv = basename(realpath(`${phy_path}/device/driver`) || '');
		return index(drv, 'mt79') == 0 || index(drv, 'mt76') == 0;
	},

	probe_radios: function() {
		const uci = cursor();
		const radios = [];
		const woe = detect_woe();
		const eht = has_eht();

		uci.load('wireless');
		uci.foreach('wireless', 'wifi-device', (s) => {
			const band = infer_band(s);
			let max_ht = (band == '6g') ?
				[ 'HE80', 'HE160', 'EHT160', 'EHT320' ] :
				(band == '5g' ?
					[ 'HE20', 'HE40', 'HE80', 'HE160' ] :
					[ 'HE20', 'HE40' ]);
			if (eht && band == '5g')
				max_ht = [ ...max_ht, 'EHT20', 'EHT40', 'EHT80', 'EHT160' ];
			else if (eht && band == '2g')
				max_ht = [ ...max_ht, 'EHT20', 'EHT40' ];
			const chans = (band == '6g') ?
				[ 'auto', '5', '21', '37', '53', '69', '85', '101', '117', '133', '149', '165', '181', '197', '213' ] :
				(band == '5g' ?
					[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ] :
					[ 'auto', '1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13' ]);

			push(radios, {
				section: s['.name'],
				driver: 'mt76',
				band: band,
				subband: band,
				channel: s.channel || 'auto',
				htmode: s.htmode || (band == '6g' ? 'HE160' : (band == '5g' ? 'HE80' : 'HE40')),
				txpower: +(s.txpower || 20),
				disabled: s.disabled == '1',
				supported_htmodes: max_ht,
				supported_channels: chans,
				supports_80211s: true,
				supports_wds: true,
				woe: woe
			});
		});
		return annotate_triband_5g(radios);
	},

	cap_htmode: function(band, requested) {
		const req = '' + (requested ?? '');
		if (band == '6g') {
			const allowed_6g = [ 'HE20', 'HE40', 'HE80', 'HE160', 'EHT80', 'EHT160', 'EHT320' ];
			return (req in allowed_6g) ? req : 'HE160';
		}
		if (has_eht()) {
			/* mt7996e radios: keep EHT; 5 GHz tops out at 160 MHz. */
			if (band == '5g') {
				if (req == 'EHT320')
					return 'EHT160';
				const eht_5g = [ 'EHT20', 'EHT40', 'EHT80', 'EHT160', 'HE20', 'HE40', 'HE80', 'HE160', 'VHT80', 'VHT160', 'HT40' ];
				return (req in eht_5g) ? req : 'EHT80';
			}
			if (band == '2g') {
				const eht_2g = [ 'EHT20', 'EHT40', 'HE20', 'HE40', 'HT20', 'HT40' ];
				return (req in eht_2g) ? req : 'EHT40';
			}
		}
		if (band == '5g') {
			if (req == 'EHT320' || req == 'EHT160')
				return 'HE160';
			const allowed_5g = [ 'HE20', 'HE40', 'HE80', 'HE160', 'EHT80', 'VHT80', 'VHT160', 'HT40' ];
			return (req in allowed_5g) ? req : 'HE80';
		}
		const allowed_2g = [ 'HE20', 'HE40', 'HT20', 'HT40' ];
		return (req in allowed_2g) ? req : 'HE40';
	},

	set_woe: function(enable) {
		const p = woe_param();
		if (p)
			writefile(p, enable ? 'Y\n' : 'N\n');
	}
};
