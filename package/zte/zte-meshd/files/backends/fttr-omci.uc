// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { readfile, access } from 'fs';

function sanitize_sn(sn) {
	const clean = replace('' + (sn ?? ''), /[^0-9A-Za-z]/g, '');
	return substr(clean, 0, 16);
}

function sanitize_hex(mac) {
	return lc(replace('' + (mac ?? ''), /[^0-9A-Fa-f]/g, ''));
}

function optical_health(rx_dbm, blocked, state_str) {
	if (blocked || state_str == 'ROGUE_ISOLATED')
		return { level: 'err', label: '长发光隔离' };
	if (rx_dbm == null || rx_dbm <= -38)
		return { level: 'err', label: '无光 / LOS' };
	if (rx_dbm < -25.0)
		return { level: 'warn', label: sprintf('弱光预警 (%.1fdBm)', rx_dbm) };
	if (rx_dbm > -7.0)
		return { level: 'warn', label: sprintf('过载预警 (%.1fdBm)', rx_dbm) };
	return { level: 'ok', label: sprintf('光路健康 (%.1fdBm)', rx_dbm) };
}

/* Return a set of lowercase hex MACs learned on fttr0 in br-lan FDB (D-073) */
function probe_fttr0_fdb_macs() {
	const mac_set = {};
	if (!access('/sys/class/net/br-lan/brif/fttr0/port_no'))
		return mac_set;
	const fttr_pno = int(trim(readfile('/sys/class/net/br-lan/brif/fttr0/port_no') || '0'));
	if (fttr_pno <= 0)
		return mac_set;

	const raw = readfile('/sys/class/net/br-lan/brforward');
	if (!raw || length(raw) < 16)
		return mac_set;

	for (let off = 0; off + 16 <= length(raw); off += 16) {
		if (ord(raw, off + 7) != 0)
			continue;
		const pno = ord(raw, off + 6) | (ord(raw, off + 12) << 8);
		if (pno != fttr_pno)
			continue;
		const age = ord(raw, off + 8) | (ord(raw, off + 9) << 8) |
			    (ord(raw, off + 10) << 16) | (ord(raw, off + 11) << 24);
		if (age > 3000)
			continue;
		const hex = sprintf('%02x%02x%02x%02x%02x%02x',
				    ord(raw, off), ord(raw, off + 1), ord(raw, off + 2),
				    ord(raw, off + 3), ord(raw, off + 4), ord(raw, off + 5));
		mac_set[hex] = true;
	}
	return mac_set;
}

export default {
	name: 'fttr-omci',

	probe_summary: function(ubus_conn) {
		const st = ubus_conn.call('zte.fttr', 'status');
		if (type(st) != 'object' || !st.hw_ready)
			return { present: false, hw_ready: false, onus: [] };
		const hp = trim(readfile('/sys/class/net/fttr0/brport/hairpin_mode') || '0') == '1';
		return {
			present: true,
			hw_ready: !!st.hw_ready,
			laser_on: !!st.laser_on,
			calibrated: !!st.calibrated,
			olt_tx_dbm: st.olt_tx_dbm,
			olt_temp_c: st.olt_temp_c,
			rogue_alarm: !!st.rogue_alarm,
			rogue_slot: st.rogue_slot ?? -1,
			hairpin_active: hp,
			online_count: +(st.online_count || 0),
			fdb_macs: probe_fttr0_fdb_macs(),
			onus: (type(st.onus) == 'array') ? st.onus : []
		};
	},

	/*
	 * Synthesize FTTR Sub-ONU nodes AND cascade any Wi-Fi Mesh child nodes
	 * learned on fttr0 underneath their parent FTTR optical ONU (D-073..D-082, R2-050).
	 */
	correlate_and_synthesize: function(ubus_conn, root_id, mesh_nodes, overrides) {
		const sum = this.probe_summary(ubus_conn);
		if (!sum.present)
			return { fttr_info: null, nodes: [] };

		const pid = root_id || 'master';
		const fttr_nodes = [];
		const online_onu_ids = [];
		const onu_by_sn = {};
		const onu_by_mac = {};

		for (let o in sum.onus) {
			const sn_clean = sanitize_sn(o.sn);
			if (!length(sn_clean))
				continue;
			const sn_lc = lc(sn_clean);
			const nid = `fttr-${sn_lc}`;
			const is_on = !!o.online && !o.blocked;
			const health = optical_health(o.onu_rx_dbm, o.blocked, o.state);
			const entry = { node_id: nid, sn_clean: sn_clean, onu: o };

			onu_by_sn[sn_lc] = entry;
			if (o.mac && length(sanitize_hex(o.mac)) == 12)
				onu_by_mac[sanitize_hex(o.mac)] = entry;
			if (type(o.uni_macs) == 'array') {
				for (let um in o.uni_macs) {
					const hm = sanitize_hex(um);
					if (length(hm) == 12)
						onu_by_mac[hm] = entry;
				}
			}
			if (is_on)
				push(online_onu_ids, entry);

			const raw_unis = (type(o.unis) == 'array') ? o.unis : [];
			const fttr_ports = [
				{
					slot: 0,
					ifname: 'pon',
					label: 'PON',
					role: 'uplink',
					up: is_on,
					speed_mbps: is_on ? 2500 : 0,
					max_speed_mbps: 2500,
					duplex: 'full'
				}
			];
			let uidx = 0;
			for (let u in raw_unis) {
				uidx++;
				const u_up = !!(u?.up || u?.link == 'up' || +(u?.speed_mbps || u?.speed || 0) > 0);
				const u_spd = u_up ? +(u?.speed_mbps || u?.speed || 1000) : 0;
				const u_max = +(u?.max_speed_mbps || (u_spd >= 2500 ? 2500 : 1000));
				push(fttr_ports, {
					slot: uidx,
					ifname: u?.ifname || sprintf('uni%d', uidx),
					label: u?.name || u?.label || sprintf('LAN%d', uidx),
					role: 'lan',
					up: u_up,
					speed_mbps: u_spd,
					max_speed_mbps: u_max,
					duplex: u?.duplex || 'full'
				});
			}

			push(fttr_nodes, {
				node_id: nid,
				proto: 'fttr-omci',
				vendor: 'ZTE',
				is_fttr_onu: true,
				online: is_on,
				blocked: !!o.blocked,
				fttr_state: o.state || 'OFFLINE',
				fttr_sn: sn_clean,
				fttr_onu_id: o.onu_id,
				alias: o.alias || sn_clean,
				hostname: sn_clean,
				model: o.model || 'ZTE FTTR Sub-ONU',
				fw_ver: o.fw_ver || o.version || '',
				ip: 'L2-OMCI',
				driver: 'fttr-omci',
				backhaul_type: 'fttr',
				parent_node_id: pid,
				link_rssi_dbm: is_on ? o.onu_rx_dbm : null,
				olt_rx_dbm: o.olt_rx_dbm,
				onu_rx_dbm: o.onu_rx_dbm,
				onu_tx_dbm: o.onu_tx_dbm,
				distance_m: o.distance_m,
				optical_health: health,
				fttr_unis: raw_unis,
				ports: fttr_ports,
				light_state: -1,
				led_state: 'unknown',
				capabilities: {
					led: false,
					locate: false,
					reboot: true,
					radio_cfg: false,
					ports: true,
					steer: false,
					kick: false
				},
				uptime_s: +(o.uptime_s || 0),
				link_tx_mbps: 2488,
				link_rx_mbps: 1244,
				tx_status: is_on ? 'synced' : 'offline',
				radios: [],
				clients: []
			});
		}

		/* Correlate Mesh Wi-Fi nodes sitting behind fttr0 UNI 56 (1-to-1 and 1-to-N) */
		for (let mn in (mesh_nodes || [])) {
			if (mn.node_id == root_id || mn.is_fttr_onu)
				continue;
			const mac_hex = sanitize_hex(mn.br_mac || mn.al_mac || mn.node_id || '');
			const ov = overrides?.[lc('' + mn.node_id)];
			const ov_sn = lc(sanitize_sn(ov?.fttr_sn || ''));
			const matched_onu = onu_by_mac[mac_hex] ||
					    (length(ov_sn) ? onu_by_sn[ov_sn] : null) ||
					    (length(online_onu_ids) == 1 ? online_onu_ids[0] : null);

			if (sum.fdb_macs[mac_hex] || mn.rx_ifname == 'fttr0' || onu_by_mac[mac_hex]) {
				mn.backhaul_type = 'fttr';
				mn.link_tx_mbps = 2488;
				mn.link_rx_mbps = 1244;
				if (matched_onu) {
					mn.parent_node_id = matched_onu.node_id;
					mn.fttr_parent_sn = matched_onu.sn_clean;
					mn.onu_rx_dbm = matched_onu.onu.onu_rx_dbm;
					mn.olt_rx_dbm = matched_onu.onu.olt_rx_dbm;
					mn.distance_m = matched_onu.onu.distance_m;
					mn.optical_health = optical_health(
						matched_onu.onu.onu_rx_dbm,
						matched_onu.onu.blocked,
						matched_onu.onu.state
					);
				}
			}
		}

		return {
			fttr_info: {
				hw_ready: sum.hw_ready,
				laser_on: sum.laser_on,
				olt_tx_dbm: sum.olt_tx_dbm,
				olt_temp_c: sum.olt_temp_c,
				rogue_alarm: sum.rogue_alarm,
				rogue_slot: sum.rogue_slot,
				hairpin_active: sum.hairpin_active,
				online_count: sum.online_count
			},
			nodes: fttr_nodes
		};
	}
};
