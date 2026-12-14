// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { cursor } from 'uci';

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
			[ 'auto', '149', '157', '161', '165' ] :
			[ 'auto', '36', '40', '44', '48' ];
	}
	return radios;
}

export default {
	name: 'mac80211-generic',

	match: function(phy_path) {
		return true;
	},

	probe_radios: function() {
		const uci = cursor();
		const radios = [];
		uci.load('wireless');
		uci.foreach('wireless', 'wifi-device', (s) => {
			const band = infer_band(s);
			const max_ht = (band == '5g' || band == '6g') ?
				[ 'HE20', 'HE40', 'HE80', 'VHT80' ] :
				[ 'HE20', 'HE40', 'HT20', 'HT40' ];
			push(radios, {
				section: s['.name'],
				driver: 'mac80211-generic',
				band: band,
				subband: band,
				channel: s.channel || 'auto',
				htmode: s.htmode || ((band == '5g' || band == '6g') ? 'HE80' : 'HT40'),
				txpower: +(s.txpower || 20),
				disabled: s.disabled == '1',
				supported_htmodes: max_ht,
				supported_channels: (band == '5g' || band == '6g') ?
					[ 'auto', '36', '44', '149', '157' ] :
					[ 'auto', '1', '6', '11' ],
				supports_80211s: true,
				supports_wds: true,
				woe: { supported: false, active: false }
			});
		});
		return annotate_triband_5g(radios);
	},

	cap_htmode: function(band, requested) {
		const req = '' + (requested ?? '');
		if (band == '2g') {
			const allowed_2g = [ 'HE20', 'HE40', 'HT20', 'HT40' ];
			return (req in allowed_2g) ? req : 'HT40';
		}
		if (req == 'HE160' || index(req, 'EHT') == 0)
			return 'HE80';
		const allowed_5g = [ 'HE20', 'HE40', 'HE80', 'VHT40', 'VHT80', 'HT20', 'HT40' ];
		return (req in allowed_5g) ? req : 'HE80';
	},

	set_woe: function(enable) {}
};
