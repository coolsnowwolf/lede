// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, writefile, access, glob, basename, rename, popen } from 'fs';

/*
 * Generic L2 Vendor Identification, Config Digest & Multi-AP Air Beacon Survey
 * - IEEE OUI vendor classification for L2/LLDP/ARP/FDB neighbor recognition
 * - Standard Wi-Fi Alliance EasyMesh / TP-Link / ZTE & generic L2 beacon discovery
 * - Extensible third-party vendor protocol slots are registered via registry.uc
 */

const SURVEY_OUT_TMP  = '/tmp/zte-mesh-survey.json.tmp';
const SURVEY_OUT_PATH = '/tmp/zte-mesh-survey.json';

function is_safe_ifname(ifn) {
	return match('' + (ifn ?? ''), /^[0-9A-Za-z_.-]{1,16}$/) != null;
}

/* Non-reversible 32-bit FNV-1a digest (8 hex chars) to detect Wi-Fi template changes without storing secrets */
function calc_wifi_cfg_hash(cfg) {
	const sfx = cfg?.essid_suffix || '-5G';
	const ssid_2g = '' + (cfg?.ssid || 'ZWRT');
	const key_2g = (cfg?.encryption == 'none') ? '' : ('' + (cfg?.key || ''));
	const enc_2g = '' + (cfg?.encryption || 'sae-mixed');
	const ssid_5g = cfg?.smart_connect ? ssid_2g :
			(length(cfg?.ssid_5g || '') ? cfg.ssid_5g : (ssid_2g + sfx));
	const enc_5g = cfg?.smart_connect ? enc_2g : ('' + (cfg?.encryption_5g || enc_2g));
	const key_5g = (enc_5g == 'none') ? '' :
		       (cfg?.smart_connect ? key_2g : ('' + ((cfg?.key_5g != null) ? cfg.key_5g : key_2g)));
	const ssid_5gh = '' + (cfg?.ssid_5gh || ssid_5g);
	const key_5gh = '' + ((cfg?.key_5gh != null) ? cfg.key_5gh : key_5g);
	const iot_s = cfg?.iot_enabled ? ('' + (cfg?.iot_ssid || '')) : '';
	const iot_k = cfg?.iot_enabled ? ('' + (cfg?.iot_key || '')) : '';
	const raw = sprintf('%s|%s|%s|%s|%s|%s|%s|%s|%d|%d|%s|%s',
		ssid_2g, key_2g, enc_2g, ssid_5g, key_5g, enc_5g,
		ssid_5gh, key_5gh, cfg?.mlo_enable ? 1 : 0,
		cfg?.wifi5_compat ? 1 : 0, iot_s, iot_k);

	let h = 0x811c9dc5;
	for (let i = 0; i < length(raw); i++) {
		h = (h ^ (ord(raw, i) & 0xff)) & 0xffffffff;
		h = ((h * 0x01000193) & 0xffffffff);
	}
	if (h < 0)
		h = (h + 0x100000000) & 0xffffffff;
	return sprintf('%08x', h);
}

function classify_oui(bssid) {
	const p = split(lc('' + (bssid || '')), ':');
	if (length(p) != 6)
		return 'Unknown';
	const b0 = hex(p[0]);
	const b1 = hex(p[1]);
	const b2 = hex(p[2]);
	if (b0 == null || b1 == null || b2 == null)
		return 'Unknown';

	const check_one = (o0) => {
		const oui = sprintf('%02x:%02x:%02x', o0 & 0xff, b1 & 0xff, b2 & 0xff);
		if (oui in [ '00:1d:0f', '14:eb:b6', '1c:3b:f3', '24:69:68', '30:b5:c2',
			     '34:60:f9', '40:ed:00', '50:c7:bf', '54:af:97', '5c:62:8b',
			     '5c:a6:e6', '60:a4:b7', '6c:5a:b0', '74:da:88', '78:8c:b5',
			     '80:ea:07', '98:da:c4', '9c:47:82', 'a8:57:4e', 'b0:95:75',
			     'c0:06:c3', 'c0:c9:e3', 'd8:0d:17', 'e8:48:b8', 'ec:08:6b',
			     'f4:f2:6d' ])
			return 'TP-Link';
		if (oui in [ '00:19:c6', '00:1e:73', '00:22:93', '38:d8:2f', '74:a7:8e',
			     '8c:79:f5', 'c4:92:d9', 'c8:64:c7', 'd4:76:ea', 'd4:b7:09',
			     'e4:77:26', 'f8:df:15' ])
			return 'ZTE';
		if (oui in [ '04:cf:8c', '18:59:36', '28:6c:07', '28:d1:27', '34:ce:00',
			     '4c:49:e3', '50:64:2b', '50:ec:50', '58:44:98', '64:09:80',
			     '64:90:c1', '64:cc:2e', '78:11:dc', '88:c3:97', '8c:be:be',
			     '9c:9d:7e', 'a4:39:b3', 'c4:0b:cb', 'd4:61:9d', 'd4:97:0b',
			     'ec:41:18', 'f0:b4:29', 'f4:8b:32' ])
			return 'Xiaomi';
		if (oui in [ '00:25:9e', '00:e0:fc', '24:09:95', '48:46:fb', '48:8e:ef',
			     '70:72:3c', '70:7b:e8', '88:cf:98', '88:f8:72', 'c8:d1:5e',
			     'e0:24:7f' ])
			return 'Huawei';
		if (oui in [ '04:92:26', '04:d4:c4', '1c:87:2c', '2c:fd:a1', '50:46:5d',
			     'b0:6e:bf', 'f0:2f:74' ])
			return 'ASUS';
		if (oui in [ '38:91:d5', '70:f9:6d' ])
			return 'H3C';
		if (oui in [ '00:0c:43', '00:0c:e7' ])
			return 'MediaTek';
		if (oui in [ '00:03:7f', '8c:85:80' ])
			return 'Qualcomm';
		if (oui in [ '00:10:18', '00:90:4c' ])
			return 'Broadcom';
		if (oui in [ '00:e0:4c' ])
			return 'Realtek';
		if (oui in [ '00:14:6c', '28:c6:8e', 'a0:40:a0' ])
			return 'Netgear';
		if (oui in [ '00:14:bf', 'c0:56:27' ])
			return 'Linksys';
		if (oui in [ '00:05:5d', '28:10:7b', 'a0:ab:1b' ])
			return 'D-Link';
		if (oui in [ '00:19:3a', '68:54:fd' ])
			return 'Nokia';
		return '';
	};

	let v = check_one(b0);
	if (length(v)) return v;
	if (b0 & 0x02) {
		v = check_one(b0 & ~0x02);
		if (length(v)) return v;
		v = check_one((b0 & 0xf0) | 0x08);
		if (length(v)) return v;
	}
	return 'Unknown';
}

function is_laa_or_mcast_mac(mac) {
	const p = split(lc('' + (mac || '')), ':');
	if (length(p) != 6)
		return true;
	const b0 = hex(p[0]);
	if (b0 == null)
		return true;
	return ((b0 & 0x03) != 0);
}

function classify_wired_router_hostname(hname) {
	const s = trim('' + (hname || ''));
	if (!length(s))
		return '';
	/* Explicitly reject consumer phones, tablets, laptops, wearables, IoT & USB NICs */
	if (match(s, /(iPhone|iPad|MacBook|Android|Phone|Watch|Band|Buds|Pad|Book|Laptop|Desktop|Printer|Camera|PlayStation|Xbox|Switch)/i) != null)
		return '';
	if (match(s, /^(Redmi|Xiaomi|HUAWEI|HONOR|ZTE)[-_](K[0-9]|Note|Turbo|Mate|Pura|Nova|Magic|Play|Civi|Mix|Ultra|Axon|Nubia|P[0-9]|S[0-9]|V[0-9]|X[0-9]{2}|[0-9]{1,2}([A-Za-z_-]|$))/i) != null)
		return '';
	if (match(s, /^TL-(WN|WDN|UE)[0-9A-Za-z_-]*/i) != null)
		return '';
	/* Strict wired router / AP model patterns (POSIX ERE compatible) */
	if (match(s, /^(XiaoQiang|MiWiFi-[0-9A-Za-z_-]+|MiRouter[0-9A-Za-z_-]*|(Redmi|Xiaomi)[-_](AX|BE|AC|WR|CR|RA|RB|RD|RM|R[0-9]|Mesh|Router)[0-9A-Za-z_-]*)$/i) != null)
		return 'Xiaomi';
	if (match(s, /^(TL-[0-9A-Za-z_-]+|Archer[0-9A-Za-z_-]*|Deco[0-9A-Za-z_-]*|(XDR|7DR|XAP|WDR)[0-9]{3,4}[0-9A-Za-z_-]*)$/i) != null)
		return 'TP-Link';
	if (match(s, /^(HUAWEI|HONOR)[-_](AX|BE|WS|TC|Q[0-9]|H[0-9]|XD|CD|Router|Mesh)[0-9A-Za-z_-]*$/i) != null)
		return 'Huawei';
	if (match(s, /^(RT-[0-9A-Za-z_-]+|ZenWiFi[0-9A-Za-z_-]*|(GT|TUF)-(AX|BE|AC)[0-9A-Za-z_-]*|ROG-Rapture[0-9A-Za-z_-]*)$/i) != null)
		return 'ASUS';
	if (match(s, /^H3C[-_](NX|BX|TX|Magic|GR|ER|WA|MSG|Mini)[0-9A-Za-z_-]*$/i) != null)
		return 'H3C';
	if (match(s, /^(ZXHN[0-9A-Za-z_-]*|ZTE[-_](AX|BE|E[0-9]|F[0-9]|G[0-9]|SR|SG|Router)[0-9A-Za-z_-]*)$/i) != null)
		return 'ZTE';
	if (match(s, /^(Ruijie|Reyee)[-_](RG|EW|EG|E[0-9]|X[0-9]|M[0-9]|Router)[0-9A-Za-z_-]*$/i) != null)
		return 'Ruijie';
	return '';
}

function freq_to_channel(freq) {
	const f = +(freq || 0);
	if (f == 2484) return 14;
	if (f >= 2412 && f <= 2472) return int((f - 2407) / 5);
	if (f >= 5000 && f < 5925) return int((f - 5000) / 5);
	if (f >= 5955) return int((f - 5950) / 5);
	return 0;
}

function parse_iw_scan_output(raw, scan_ifname, bss_sink) {
	const results = [];
	if (!raw || !length(raw))
		return results;

	let cur = null;
	const flush_cur = () => {
		if (!cur)
			return;
		const ch = freq_to_channel(cur.freq);
		const band_s = (cur.freq >= 5925) ? '6g' : ((cur.freq >= 4900) ? '5g' : '2g');
		if (type(bss_sink) == 'array' && length(bss_sink) < 96 &&
		    (length(cur.ssid || '') > 0 || cur.vendor != 'Unknown')) {
			push(bss_sink, {
				bssid: cur.bssid,
				ssid: cur.ssid || '',
				freq: cur.freq || 0,
				channel: ch,
				band: band_s,
				signal: cur.signal ?? -75,
				vendor: cur.vendor
			});
		}
		let candidate_type = '';
		if ((cur.has_tplink_oui || cur.vendor == 'TP-Link') && (cur.wps_pbc || cur.has_wfa_map)) {
			candidate_type = 'tplink_easymesh';
			cur.vendor = 'TP-Link';
		} else if (cur.vendor == 'ZTE' && (cur.wps_pbc || cur.has_wfa_map)) {
			candidate_type = 'zte_easymesh';
		} else if (cur.has_wfa_map || (cur.wps_pbc && cur.vendor != 'Unknown')) {
			candidate_type = cur.has_wfa_map ? 'easymesh_std' : 'l2_generic';
		}

		if (length(candidate_type) > 0) {
			push(results, {
				bssid: cur.bssid,
				ssid: cur.ssid || '',
				freq: cur.freq || 0,
				channel: ch,
				band: band_s,
				signal: cur.signal ?? -75,
				vendor: cur.vendor,
				candidate_type: candidate_type,
				wps_pbc: !!cur.wps_pbc,
				scan_ifname: scan_ifname || ''
			});
		}
		cur = null;
	};

	for (let line in split('' + raw, '\n')) {
		const m_bss = match(line, /^BSS ([0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5})/);
		if (m_bss) {
			flush_cur();
			const bssid = lc(m_bss[1]);
			cur = {
				bssid: bssid,
				vendor: classify_oui(bssid),
				freq: 0,
				signal: -80,
				ssid: '',
				wps_pbc: false,
				has_tplink_oui: false,
				has_wfa_map: false
			};
			continue;
		}
		if (!cur)
			continue;

		const t = trim(line);
		const m_freq = match(t, /^freq:\s*([0-9]+)/);
		if (m_freq) {
			cur.freq = +m_freq[1];
			continue;
		}
		const m_sig = match(t, /^signal:\s*(-?[0-9.]+)\s*dBm/);
		if (m_sig) {
			cur.signal = int(+m_sig[1]);
			continue;
		}
		const m_ssid = match(t, /^SSID:\s*(.*)$/);
		if (m_ssid) {
			cur.ssid = trim(m_ssid[1]);
			continue;
		}
		if (index(t, 'Selected Registrar: 0x1') >= 0 ||
		    index(t, 'Device Password ID: 0x0004') >= 0 ||
		    index(t, 'PushButton') >= 0) {
			cur.wps_pbc = true;
			continue;
		}
		const m_vs = match(t, /^Vendor specific:\s*OUI\s*([0-9a-fA-F]{2}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}),\s*data:\s*(.*)$/);
		if (m_vs) {
			const oui = lc(m_vs[1]);
			if (oui in [ '00:0a:eb', '00:1d:0f', '50:c7:bf', 'a8:57:4e' ])
				cur.has_tplink_oui = true;
			else if (oui == '50:6f:9a')
				cur.has_wfa_map = true;
		}
	}
	flush_cur();
	return results;
}

function discover_scan_ifaces() {
	const ifs = [];
	for (let p in glob('/sys/class/net/*')) {
		const ifn = basename(p);
		if (!is_safe_ifname(ifn))
			continue;
		if (!access(`${p}/phy80211`))
			continue;
		if (trim(readfile(`${p}/operstate`) || '') == 'down' && ifn != 'zmesh_bh_ap')
			continue;
		if (index(ifn, 'zmesh_ap_') == 0 || ifn == 'zmesh_bh_ap' ||
		    index(ifn, 'phy') == 0 || index(ifn, 'wlan') == 0)
			push(ifs, ifn);
	}
	return slice(ifs, 0, 2);
}

function run_air_survey() {
	const candidates = [];
	const bsss = [];
	const seen = {};
	const seen_bss = {};
	const up = readfile('/proc/uptime');
	const ts = up ? int(split(up, /[ .]/)[0]) : time();

	if (access('/usr/sbin/iw')) {
		for (let ifn in discover_scan_ifaces()) {
			const fp = popen(`/usr/sbin/iw dev ${ifn} scan ap-force 2>/dev/null`, 'r');
			if (!fp)
				continue;
			const out = fp.read('all') || '';
			fp.close();
			const raw_bsss = [];
			for (let c in parse_iw_scan_output(out, ifn, raw_bsss)) {
				const k = `${c.bssid}|${c.candidate_type}`;
				if (!seen[k]) {
					seen[k] = true;
					push(candidates, c);
				}
			}
			for (let b in raw_bsss) {
				if (!seen_bss[b.bssid] && length(bsss) < 64) {
					seen_bss[b.bssid] = true;
					push(bsss, b);
				}
			}
		}
	}

	const payload = {
		ts_mono: ts,
		count: length(candidates),
		candidates: candidates,
		bsss: bsss
	};
	writefile(SURVEY_OUT_TMP, sprintf('%J\n', payload));
	rename(SURVEY_OUT_TMP, SURVEY_OUT_PATH);
	return payload;
}

export default {
	SURVEY_OUT_PATH,
	calc_wifi_cfg_hash,
	classify_oui,
	is_laa_or_mcast_mac,
	classify_wired_router_hostname,
	parse_iw_scan_output,
	run_air_survey
};
