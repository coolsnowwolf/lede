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

function valid_dbm(v) {
	if (v == null)
		return null;
	const n = +v;
	if (n <= -39.5)
		return null;
	return n;
}

function optical_health(rx_dbm, blocked, state_str) {
	if (blocked || state_str == 'ROGUE_ISOLATED')
		return { level: 'err', label: '长发光隔离' };
	if (rx_dbm == null || rx_dbm <= -38.0)
		return { level: 'err', label: '无光 / LOS' };
	if (rx_dbm > -6.0)
		return { level: 'err', label: sprintf('光功率过载 (%.1fdBm)', rx_dbm) };
	if (rx_dbm > -8.0)
		return { level: 'warn', label: sprintf('光功率偏高 (%.1fdBm)', rx_dbm) };
	if (rx_dbm < -28.0)
		return { level: 'err', label: sprintf('严重弱光 (%.1fdBm)', rx_dbm) };
	if (rx_dbm < -25.0)
		return { level: 'warn', label: sprintf('弱光预警 (%.1fdBm)', rx_dbm) };
	return { level: 'ok', label: sprintf('光路健康 (%.1fdBm)', rx_dbm) };
}

/* Return a set of lowercase hex MACs learned on fttr0 in br-lan FDB (D-073) */
function probe_fttr0_fdb_macs() {
	const mac_set = {};
	if (!access('/sys/class/net/br-lan/brif/fttr0/port_no'))
		return mac_set;
	const raw_pno = trim(readfile('/sys/class/net/br-lan/brif/fttr0/port_no') || '0');
	const fttr_pno = (index(lc(raw_pno), '0x') == 0) ? hex(raw_pno) : int(raw_pno);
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
		const hex_mac = sprintf('%02x%02x%02x%02x%02x%02x',
					ord(raw, off), ord(raw, off + 1), ord(raw, off + 2),
					ord(raw, off + 3), ord(raw, off + 4), ord(raw, off + 5));
		mac_set[hex_mac] = true;
	}
	return mac_set;
}

export default {
	name: 'fttr-omci',

	probe_summary: function(ubus_conn) {
		const st = ubus_conn.call('zte.fttr', 'status');
		if (type(st) != 'object' || !st.hw_ready)
			return { present: false, hw_ready: false, fdb_macs: {}, onus: [] };
		const hp = trim(readfile('/sys/class/net/fttr0/brport/hairpin_mode') || '0') == '1';
		const rogue = !!st.rogue_alarm;
		return {
			present: true,
			hw_ready: !!st.hw_ready,
			laser_on: !!st.laser_on,
			calibrated: !!st.calibrated,
			olt_tx_dbm: valid_dbm(st.olt_tx_dbm),
			olt_temp_c: st.olt_temp_c,
			rogue_alarm: rogue,
			rogue_slot: rogue ? (st.rogue_slot ?? -1) : -1,
			hw_upstream: st.hw_upstream || '',
			bip_errors: +(st.bip_errors || 0),
			relocks: +(st.relocks || 0),
			hairpin_active: hp,
			online_count: +(st.online_count || 0),
			fdb_macs: probe_fttr0_fdb_macs(),
			onus: (type(st.onus) == 'array') ? st.onus : []
		};
	},

	/*
	 * Merge FTTR Sub-ONU optical telemetry into matching Mesh nodes (across both the
	 * root OLT and daisy-chained relay OLTs) so each physical device appears once with
	 * accurate multi-hop parent_node_id, and synthesize standalone fttr-<sn> nodes only
	 * for unmatched OEM / Mesh-disabled FTTR ONUs.
	 */
	correlate_and_synthesize: function(ubus_conn, root_id, mesh_nodes, overrides) {
		const sum = this.probe_summary(ubus_conn);
		const pid = root_id || 'master';
		const domains = [];

		if (sum.present) {
			push(domains, {
				owner_id: pid,
				is_local: true,
				onus: sum.onus
			});
		}

		for (let mn in (mesh_nodes || [])) {
			if (!mn || mn.node_id == pid || mn.is_fttr_onu || mn.online === false)
				continue;
			if (type(mn.fttr_onus) == 'array' && length(mn.fttr_onus) > 0) {
				push(domains, {
					owner_id: mn.node_id,
					is_local: false,
					onus: mn.fttr_onus
				});
			}
		}

		if (!sum.present && length(domains) == 0)
			return { fttr_info: null, nodes: [] };

		const mesh_by_sn = {};
		const mesh_by_ov_sn = {};
		const mesh_by_mac = {};
		const merged_mesh_ids = {};

		for (let mn in (mesh_nodes || [])) {
			if (!mn || mn.node_id == pid || mn.is_fttr_onu)
				continue;
			const gsn = lc(sanitize_sn(mn.gpon_sn || ''));
			if (length(gsn))
				mesh_by_sn[gsn] = mn;
			const ov = overrides?.[lc('' + mn.node_id)];
			const ov_sn = lc(sanitize_sn(ov?.fttr_sn || ''));
			if (length(ov_sn))
				mesh_by_ov_sn[ov_sn] = mn;
			const mh = sanitize_hex(mn.br_mac || mn.al_mac || mn.node_id || '');
			if (length(mh) == 12)
				mesh_by_mac[mh] = mn;
		}

		const fttr_nodes = [];
		const standalone_by_sn = {};
		const standalone_by_mac = {};
		const local_standalone_online = [];

		for (let dom in domains) {
			const owner_id = dom.owner_id;
			const online_in_dom = [];
			for (let o in dom.onus) {
				if (o && o.online && !o.blocked)
					push(online_in_dom, o);
			}

			for (let o in dom.onus) {
				const sn_clean = sanitize_sn(o.sn);
				if (!length(sn_clean))
					continue;
				const sn_lc = lc(sn_clean);
				const is_on = !!o.online && !o.blocked;
				const onu_rx = valid_dbm(o.onu_rx_dbm);
				const onu_tx = valid_dbm(o.onu_tx_dbm);
				const olt_rx = valid_dbm(o.olt_rx_dbm);
				const health = optical_health(onu_rx, o.blocked, o.state);
				const raw_unis = (type(o.unis) == 'array') ? o.unis : [];

				/* Try to match an existing Mesh agent for this physical FTTR ONU */
				let matched_mn = mesh_by_sn[sn_lc] || mesh_by_ov_sn[sn_lc] || null;
				if (!matched_mn && o.mac && length(sanitize_hex(o.mac)) == 12)
					matched_mn = mesh_by_mac[sanitize_hex(o.mac)] || null;
				if (!matched_mn && type(o.uni_macs) == 'array') {
					for (let um in o.uni_macs) {
						const hm = sanitize_hex(um);
						if (length(hm) == 12 && mesh_by_mac[hm]) {
							matched_mn = mesh_by_mac[hm];
							break;
						}
					}
				}
				/* Require explicit SN or MAC/UNI-MAC correlation; avoid guessing via fttr0 FDB
				 * which would falsely absorb a non-PON Mesh router seated behind an OEM ONU. */
				if (matched_mn && matched_mn.node_id != owner_id && !merged_mesh_ids[matched_mn.node_id]) {
					merged_mesh_ids[matched_mn.node_id] = true;
					matched_mn.fttr_merged = true;
					matched_mn.fttr_sn = sn_clean;
					matched_mn.fttr_onu_id = o.onu_id;
					matched_mn.fttr_olt_node_id = owner_id;
					matched_mn.fttr_state = o.state || (is_on ? 'ONLINE' : 'OFFLINE');
					matched_mn.blocked = !!o.blocked;
					matched_mn.onu_rx_dbm = onu_rx;
					matched_mn.onu_tx_dbm = onu_tx;
					matched_mn.olt_rx_dbm = olt_rx;
					matched_mn.distance_m = o.distance_m;
					matched_mn.data_gem = o.data_gem;
					matched_mn.fttr_uptime_s = +(o.uptime_s || 0);
					matched_mn.optical_health = health;
					matched_mn.fttr_unis = raw_unis;
					const cur_bh = matched_mn.backhaul_type || '';
					const fttr_active = (!length(cur_bh) || cur_bh == 'fttr' || cur_bh == 'unknown' ||
							     matched_mn.backhaul_port == 'pon' || matched_mn.backhaul_port == 'fttr0' ||
							     matched_mn.rx_ifname == 'fttr0');
					if (fttr_active) {
						matched_mn.backhaul_type = 'fttr';
						if (!length(matched_mn.backhaul_port || ''))
							matched_mn.backhaul_port = 'pon';
						matched_mn.parent_node_id = owner_id;
						matched_mn.link_rssi_dbm = null;
						matched_mn.link_tx_mbps = 2488;
						matched_mn.link_rx_mbps = 1244;
					}
					if (!length(matched_mn.custom_alias || '')) {
						const fttr_ov = overrides?.[`fttr-${sn_lc}`]?.alias || '';
						const onu_al = (o.alias && o.alias != sn_clean && !match(o.alias, /^FTTR-ONU-[0-9]+$/)) ? o.alias : '';
						if (length(fttr_ov)) {
							matched_mn.alias = fttr_ov;
							matched_mn.custom_alias = fttr_ov;
						} else if (length(onu_al)) {
							matched_mn.alias = onu_al;
						}
					}
					continue;
				}

				/* No matching Mesh node: emit a standalone FTTR ONU node */
				const nid = `fttr-${sn_lc}`;
				const entry = { node_id: nid, sn_clean: sn_clean, onu: o, onu_rx: onu_rx, olt_rx: olt_rx };
				standalone_by_sn[sn_lc] = entry;
				if (o.mac && length(sanitize_hex(o.mac)) == 12)
					standalone_by_mac[sanitize_hex(o.mac)] = entry;
				if (type(o.uni_macs) == 'array') {
					for (let um in o.uni_macs) {
						const hm = sanitize_hex(um);
						if (length(hm) == 12)
							standalone_by_mac[hm] = entry;
					}
				}
				if (dom.is_local && is_on)
					push(local_standalone_online, entry);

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
					const u_up = (u?.link === true || u?.link === 1 || u?.link == 'up' || u?.up === true);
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
					fttr_olt_node_id: owner_id,
					alias: o.alias || sn_clean,
					hostname: sn_clean,
					model: o.model || 'ZTE FTTR 从光猫',
					fw_ver: o.fw_ver || o.version || '',
					ip: 'L2-OMCI',
					driver: 'fttr-omci',
					backhaul_type: 'fttr',
					parent_node_id: owner_id,
					link_rssi_dbm: is_on ? onu_rx : null,
					olt_rx_dbm: olt_rx,
					onu_rx_dbm: onu_rx,
					onu_tx_dbm: onu_tx,
					distance_m: o.distance_m,
					data_gem: o.data_gem,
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
		}

		/* Cascade any remaining unmatched Mesh Wi-Fi AP sitting behind a standalone OEM FTTR ONU */
		for (let mn in (mesh_nodes || [])) {
			if (!mn || mn.node_id == pid || mn.is_fttr_onu || merged_mesh_ids[mn.node_id])
				continue;
			const mac_hex = sanitize_hex(mn.br_mac || mn.al_mac || mn.node_id || '');
			const ov = overrides?.[lc('' + mn.node_id)];
			const ov_sn = lc(sanitize_sn(ov?.fttr_sn || ''));
			const matched_onu = standalone_by_mac[mac_hex] ||
					    (length(ov_sn) ? standalone_by_sn[ov_sn] : null) ||
					    (length(local_standalone_online) == 1 ? local_standalone_online[0] : null);

			if (sum.fdb_macs[mac_hex] || mn.rx_ifname == 'fttr0' || standalone_by_mac[mac_hex]) {
				mn.backhaul_type = 'fttr';
				mn.link_tx_mbps = 2488;
				mn.link_rx_mbps = 1244;
				if (matched_onu) {
					mn.parent_node_id = matched_onu.node_id;
					mn.fttr_parent_sn = matched_onu.sn_clean;
					mn.onu_rx_dbm = matched_onu.onu_rx;
					mn.olt_rx_dbm = matched_onu.olt_rx;
					mn.distance_m = matched_onu.onu.distance_m;
					mn.optical_health = optical_health(
						matched_onu.onu_rx,
						matched_onu.onu.blocked,
						matched_onu.onu.state
					);
				}
			}
		}

		return {
			fttr_info: sum.present ? {
				hw_ready: sum.hw_ready,
				laser_on: sum.laser_on,
				olt_tx_dbm: sum.olt_tx_dbm,
				olt_temp_c: sum.olt_temp_c,
				rogue_alarm: sum.rogue_alarm,
				rogue_slot: sum.rogue_slot,
				hw_upstream: sum.hw_upstream,
				bip_errors: sum.bip_errors,
				relocks: sum.relocks,
				hairpin_active: sum.hairpin_active,
				online_count: sum.online_count
			} : null,
			nodes: fttr_nodes
		};
	}
};
