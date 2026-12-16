// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, access, basename, realpath } from 'fs';
import { cursor } from 'uci';

function detect_ath12k_woe() {
	const p = '/sys/module/ath12k/parameters/woe_enable';
	if (!access(p))
		return { supported: false, active: false };
	const v = trim(readfile(p) || '');
	const dt_sup = access('/proc/device-tree/soc/ethernet@19000000') ||
		       access('/sys/kernel/debug/zx279133-flows-19000000.ethernet');
	return {
		supported: dt_sup || (v == 'Y' || v == '1'),
		active: (v == 'Y' || v == '1')
	};
}

function infer_band(s) {
	const b = lc('' + (s?.band || ''));
	if (b == '6g' || b == '6ghz')
		return '6g';
	if (b == '2g' || b == '2.4g' || b == '2ghz')
		return '2g';
	if (b == '5g' || b == '5ghz')
		return '5g';
	const hw = lc('' + (s?.hwmode || ''));
	if (hw == '11g' || hw == '11b' || hw == '11ng' || (+(s?.channel || 0) >= 1 && +(s?.channel || 0) <= 14))
		return '2g';
	return '5g';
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
	name: 'ath12k',

	match: function(phy_path) {
		const drv = basename(realpath(`${phy_path}/device/driver`) || '');
		return drv == 'ath12k_pci' || drv == 'ath12k';
	},

	probe_radios: function() {
		const uci = cursor();
		const radios = [];
		const fm = trim(readfile('/sys/module/ath12k/parameters/frame_mode') || '1');
		const woe = detect_ath12k_woe();

		uci.load('wireless');
		uci.foreach('wireless', 'wifi-device', (s) => {
			const band = infer_band(s);
			const max_ht = (band == '6g') ?
				[ 'EHT80', 'EHT160', 'EHT320', 'HE160' ] :
				(band == '5g' ?
					[ 'EHT80', 'EHT160', 'HE80', 'HE160' ] :
					[ 'EHT20', 'EHT40', 'HE20', 'HE40' ]);
			const chans = (band == '6g') ?
				[ 'auto', '5', '21', '37', '53', '69', '85', '101', '117', '133', '149', '165', '181', '197', '213' ] :
				(band == '5g' ?
					[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ] :
					[ 'auto', '1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13' ]);

			push(radios, {
				section: s['.name'],
				driver: 'ath12k',
				band: band,
				subband: band,
				channel: s.channel || 'auto',
				htmode: s.htmode || max_ht[0],
				txpower: +(s.txpower || 20),
				disabled: s.disabled == '1',
				supported_htmodes: max_ht,
				supported_channels: chans,
				supports_80211s: (fm == '0'),
				supports_wds: true,
				supports_mld: true,
				prefer_wds_backhaul: (fm != '0'),
				woe: woe
			});
		});
		return annotate_triband_5g(radios);
	},

	cap_htmode: function(band, requested) {
		const req = '' + (requested ?? '');
		if (band == '2g') {
			const allowed_2g = [ 'EHT20', 'EHT40', 'HE20', 'HE40', 'HT20', 'HT40' ];
			return (req in allowed_2g) ? req : 'EHT40';
		}
		if (band == '5g') {
			/* 5 GHz max channel width is 160 MHz; EHT320 is 6 GHz only (R2-049) */
			if (req == 'EHT320')
				return 'EHT160';
			const allowed_5g = [ 'EHT20', 'EHT40', 'EHT80', 'EHT160', 'HE20', 'HE40', 'HE80', 'HE160', 'VHT80', 'VHT160', 'HT40' ];
			return (req in allowed_5g) ? req : 'EHT160';
		}
		const allowed_6g = [ 'EHT80', 'EHT160', 'EHT320', 'HE80', 'HE160' ];
		return (req in allowed_6g) ? req : 'EHT320';
	},

	set_woe: function(enable) {}
};
