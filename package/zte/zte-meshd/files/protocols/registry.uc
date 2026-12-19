// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import { access } from 'fs';

/*
 * Multi-Architecture & Multi-Vendor Mesh Protocol Registry (D-061..D-068, D4-001..D4-115)
 * - Active native engines: zwrt_hybrid (ZWRT / ZTE / TP-Link EasyMesh + Generic L2), zte_oem_1905, easymesh_std
 * - OpenWrt ecosystem bridges: openwrt_batman, openwrt_roam
 * - Extensible third-party vendor descriptors & plugin hook slots (Xiaomi / Huawei / ASUS reserved)
 */

const custom_vendor_plugins = {};

export default {
	register_vendor_plugin: function(oui_prefix, descriptor) {
		if (oui_prefix && type(descriptor) == 'object')
			custom_vendor_plugins[uc('' + oui_prefix)] = descriptor;
	},

	probe_all: function(ubus_conn) {
		const ubus_objs = (ubus_conn && ubus_conn.list()) || [];
		const has_usteer = ('usteer' in ubus_objs);
		const has_dawn = ('dawn' in ubus_objs);
		const has_batadv = !!(access('/sys/module/batman_adv') || access('/usr/sbin/batctl'));
		const fttr_st = ubus_conn ? ubus_conn.call('zte.fttr', 'status') : null;
		const has_fttr = (type(fttr_st) == 'object' && !!fttr_st.hw_ready);

		return {
			usteer_active: has_usteer,
			dawn_active: has_dawn,
			batman_installed: has_batadv,
			fttr_ready: has_fttr,
			architectures: [
				{
					id: 'zwrt_hybrid',
					name: '混合模式（默认）',
					support_level: 'native',
					available: true,
					summary: '同时支持本机固件节点、EasyMesh（含 TP-Link 易展与中兴原厂设备）、FTTR 从光猫及第三方有线 AP 接入'
				},
				{
					id: 'zte_oem_1905',
					name: '中兴 Mesh 兼容模式',
					support_level: 'native',
					available: true,
					summary: '基于 IEEE 1905.1 与中兴扩展协议，支持中兴原厂路由器的自动配网、射频调整、指示灯与重启控制'
				},
				{
					id: 'easymesh_std',
					name: '标准 EasyMesh 模式',
					support_level: 'native',
					available: true,
					summary: '遵循 Wi-Fi Alliance EasyMesh R1–R3+ 规范，支持有线/无线双向配网（含空中 Multi-AP WPS PBC 与 4 地址 bSTA）、Profile-2/WPA3-SAE M1/M2、信道/功控/链路遥测及 802.11k/v 协同漫游'
				},
				{
					id: 'openwrt_batman',
					name: 'B.A.T.M.A.N. Advanced (bat0)',
					support_level: has_batadv ? 'native' : 'reserved',
					available: has_batadv,
					summary: has_batadv ?
						'已检测到 batman-adv 模块，可启用基于 802.11s 与 bat0 的二层网状回程' :
						'当前系统未安装 kmod-batman-adv，回退使用标准有线与 802.11s 回程'
				},
				{
					id: 'openwrt_roam',
					name: 'usteer / DAWN 协同',
					support_level: (has_usteer || has_dawn) ? 'native' : 'reserved',
					available: true,
					summary: (has_usteer || has_dawn) ?
						sprintf('检测到 %s 正在运行，漫游决策由其统一接管以避免策略冲突', has_usteer ? 'usteer' : 'DAWN') :
						'未检测到 usteer 或 DAWN，由内置漫游模块处理 802.11k/v 引导'
				}
			],
			vendor_matrix: [
				{ vendor: 'Wi-Fi Alliance EasyMesh (R1–R3+)', oui: 'IEEE 1905.1a / 50:6F:9A:1B', status: 'native', note: '支持主从双向标准 EasyMesh（有线与 4 地址无线回程、空中 Multi-AP WPS PBC、WPA3-SAE M1/M2、能力与链路度量、信道调节及 802.11k/v BTM 漫游）' },
				{ vendor: 'ZTE 中兴', oui: '00:19:C6 / D4:76:EA', status: 'native', note: '支持自动配网、多 SSID 下发、射频参数调整、指示灯与远程重启' },
				{ vendor: 'TP-Link 易展', oui: '00:0A:EB / 9C:47:82 / A8:57:4E', status: 'native', note: '支持按键配对、配置自动同步、信号强度调节、面板灯控制、远程重启与网口/终端状态查看' },
				{ vendor: 'OpenWrt / ZWRT 节点', oui: 'mac80211 / mtwifi', status: 'native', note: '支持有线与无线回程、多频段与 Wi-Fi 7 MLO 同步及节点独立参数设置' },
				{ vendor: '其他第三方有线 AP / 路由器', oui: 'LLDP / ARP / FDB', status: ('8C:BE:BE' in custom_vendor_plugins || '00:E0:FC' in custom_vendor_plugins || '04:D4:C4' in custom_vendor_plugins) ? 'plugin' : 'reserved', note: '支持有线 AP 拓扑识别与基本状态展示；需在设备原厂界面配置相同的 Wi-Fi 名称和密码' }
			]
		};
	},

	transport_proto_for_arch: function(arch_mode) {
		if (arch_mode == 'zte_oem_1905')
			return 'zte_oem_1905';
		if (arch_mode == 'easymesh_std')
			return 'easymesh_std';
		return 'zwrt_hybrid';
	}
};
