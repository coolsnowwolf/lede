// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, access, basename, realpath } from 'fs';
import { cursor } from 'uci';

function detect_ath11k_nss() {
	for (let p in [
		'/sys/module/ath11k/parameters/nss_offload',
		'/proc/sys/dev/nss/general/redirect'
	]) {
		if (!access(p))
			continue;
		const v = trim(readfile(p) || '');
		return {
			supported: true,
			active: (v == 'Y' || v == '1')
		};
	}
	return { supported: false, active: false };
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
	name: 'ath11k',

	match: function(phy_path) {
		const drv = basename(realpath(`${phy_path}/device/driver`) || '');
		return drv == 'ath11k' || drv == 'ath11k_pci' || drv == 'ath11k_ahb';
	},

	probe_radios: function() {
		const uci = cursor();
		const radios = [];
		const fm = trim(readfile('/sys/module/ath11k/parameters/frame_mode') || '1');
		const nss = detect_ath11k_nss();

		uci.load('wireless');
		uci.foreach('wireless', 'wifi-device', (s) => {
			const band = infer_band(s);
			const max_ht = (band == '6g') ?
				[ 'HE80', 'HE160', 'HE40' ] :
				(band == '5g' ?
					[ 'HE80', 'HE160', 'HE40', 'HE20', 'VHT80' ] :
					[ 'HE20', 'HE40', 'HT20', 'HT40' ]);
			const chans = (band == '6g') ?
				[ 'auto', '5', '21', '37', '53', '69', '85', '101', '117', '133', '149', '165', '181', '197', '213' ] :
				(band == '5g' ?
					[ 'auto', '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ] :
					[ 'auto', '1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13' ]);

			push(radios, {
				section: s['.name'],
				driver: 'ath11k',
				band: band,
				subband: band,
				channel: s.channel || 'auto',
				htmode: s.htmode || (band == '5g' ? 'HE80' : (band == '6g' ? 'HE160' : 'HE40')),
				txpower: +(s.txpower || 20),
				disabled: s.disabled == '1',
				supported_htmodes: max_ht,
				supported_channels: chans,
				supports_80211s: (fm == '0'),
				supports_wds: true,
				prefer_wds_backhaul: (fm != '0'),
				woe: nss
			});
		});
		return annotate_triband_5g(radios);
	},

	cap_htmode: function(band, requested) {
		const req = '' + (requested ?? '');
		if (!length(req))
			return (band == '6g') ? 'HE160' : (band == '5g' ? 'HE80' : 'HE40');
		if (band == '2g') {
			const allowed_2g = [ 'HE20', 'HE40', 'HT20', 'HT40' ];
			return (req in allowed_2g) ? req : 'HE40';
		}
		if (index(req, 'EHT') == 0)
			return (index(req, '160') >= 0 || index(req, '320') >= 0) ? 'HE160' : 'HE80';
		const allowed_5g = [ 'HE20', 'HE40', 'HE80', 'HE160', 'VHT80', 'VHT160', 'HT40' ];
		return (req in allowed_5g) ? req : (band == '6g' ? 'HE160' : 'HE80');
	},

	set_woe: function(enable) {}
};
