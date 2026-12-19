'use strict';
'require view';
'require dom';
'require ui';
'require zte-mesh.api as api';

var WEEK_LABELS = [
	{ d: '1', t: '一' },
	{ d: '2', t: '二' },
	{ d: '3', t: '三' },
	{ d: '4', t: '四' },
	{ d: '5', t: '五' },
	{ d: '6', t: '六' },
	{ d: '0', t: '日' }
];

return view.extend({
	load: function() {
		api.ensureCss();
		return Promise.all([ api.getConfig(), api.getDashboard() ]);
	},

	render: function(res) {
		var cfg = res[0] || {};
		var dash = res[1] || {};
		var nodes = dash.nodes || [];
		var protos = dash.protocols || {};
		var fttr = dash.fttr || null;
		var isEnabled = !!cfg.enabled;
		var isAgent = (isEnabled && dash.role === 'agent');
		var disAttr = isAgent ? 'disabled' : null;

		var r11 = E('input', { 'type': 'checkbox', 'checked': cfg.ieee80211r !== false ? 'checked' : null, 'disabled': disAttr });
		var mdIn = E('input', { 'class': 'zmesh-input', 'value': cfg.mobility_domain || '4f57', 'maxlength': '4', 'disabled': disAttr });
		var ftDsSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr }, [
			E('option', { 'value': '0', 'selected': !cfg.ft_over_ds ? 'selected' : null }, 'FT-over-Air（默认）'),
			E('option', { 'value': '1', 'selected': cfg.ft_over_ds ? 'selected' : null }, 'FT-over-DS')
		]);
		var k11 = E('input', { 'type': 'checkbox', 'checked': cfg.ieee80211k !== false ? 'checked' : null, 'disabled': disAttr });
		var v11 = E('input', { 'type': 'checkbox', 'checked': cfg.ieee80211v !== false ? 'checked' : null, 'disabled': disAttr });
		var bandSteerChk = E('input', { 'type': 'checkbox', 'checked': cfg.band_steer !== false ? 'checked' : null, 'disabled': disAttr });
		var rssi2gIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '-95', 'max': '-40', 'value': String(cfg.roam_rssi_2g || -78), 'disabled': disAttr });
		var rssi5gIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '-95', 'max': '-40', 'value': String(cfg.roam_rssi_5g || cfg.rssi_steer_threshold || -74), 'disabled': disAttr });
		var roamForceChk = E('input', { 'type': 'checkbox', 'checked': cfg.roam_force ? 'checked' : null, 'disabled': disAttr });
		var beaconIntIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '40', 'max': '1000', 'value': String(cfg.beacon_interval || 100), 'disabled': disAttr });

		var bhModeSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr }, [
			E('option', { 'value': 'auto', 'selected': cfg.backhaul_mode !== 'wired' && cfg.backhaul_mode !== 'wireless' ? 'selected' : null }, '有线 / 光纤优先，断开后自动切换无线回程'),
			E('option', { 'value': 'wired', 'selected': cfg.backhaul_mode === 'wired' ? 'selected' : null }, '仅使用有线 / 光纤回程'),
			E('option', { 'value': 'wireless', 'selected': cfg.backhaul_mode === 'wireless' ? 'selected' : null }, '仅使用无线回程 (802.11s / WDS)')
		]);
		var bhChSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr },
			[ '36', '40', '44', '48', '52', '56', '60', '64', '100', '104', '108', '112', '116', '120', '124', '128', '132', '136', '140', '144', '149', '153', '157', '161', '165' ].map(function(c) {
				var n = Number(c);
				var isDfs = (n >= 52 && n <= 144);
				return E('option', { 'value': c, 'selected': String(cfg.backhaul_channel || '36') === c ? 'selected' : null },
					'5G 信道 ' + c + (isDfs ? ' (DFS)' : ''));
			}));
		var meshIdIn = E('input', { 'class': 'zmesh-input', 'value': cfg.mesh_id || 'ZWRT-11S-BACKHAUL', 'disabled': disAttr });
		var meshKeyIn = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.mesh_key || '', 'placeholder': '8~63 位密钥，留空保持当前配置', 'disabled': disAttr });
		var meshRssiIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '-95', 'max': '-40', 'value': String(cfg.mesh_rssi_threshold || -78), 'disabled': disAttr });
		var woeChk = E('input', { 'type': 'checkbox', 'checked': cfg.woe_offload !== false ? 'checked' : null, 'disabled': disAttr });
		var marketSignIn = E('input', { 'class': 'zmesh-input', 'value': cfg.market_sign || '8000', 'maxlength': '16', 'disabled': disAttr });
		var meshV2Chk = E('input', { 'type': 'checkbox', 'checked': cfg.mesh_v2 ? 'checked' : null, 'disabled': disAttr });
		var wpsGateChk = E('input', { 'type': 'checkbox', 'checked': cfg.wps_gate_1905 !== false ? 'checked' : null, 'disabled': disAttr });

		var timerState = (Array.isArray(cfg.timers) ? cfg.timers : []).map(function(t) {
			var sc = ([ 'all', 'guest', 'led', 'reboot' ].indexOf(t.scope) >= 0) ? t.scope : 'all';
			return {
				enabled: t.enabled !== false,
				scope: sc,
				start: t.start || '23:30',
				end: t.end || '06:30',
				days: t.days || '0,1,2,3,4,5,6'
			};
		});
		var timerHost = E('div');
		var addTimerBtn = E('button', {
			'class': 'zmesh-btn zmesh-btn-sm',
			'type': 'button',
			'disabled': disAttr,
			'click': function() {
				if (timerState.length >= 8) {
					ui.addTimeLimitedNotification(null, E('p', {}, '定时规则最多支持 8 条'), 3500, 'warning');
					return;
				}
				timerState.push({ enabled: true, scope: 'led', start: '23:00', end: '07:00', days: '0,1,2,3,4,5,6' });
				renderTimers();
			}
		}, '+ 添加定时规则');

		function renderTimers() {
			if (!timerState.length) {
				dom.content(timerHost, E('div', { 'class': 'zmesh-sub' },
					'暂未配置定时规则（支持全网指示灯夜间熄灭、前传/访客 Wi-Fi 定时静音及凌晨定时重启维护，未完成 NTP 校时前绝不误触发）。'));
				return;
			}
			var rows = timerState.map(function(tr, idx) {
				var daySet = {};
				String(tr.days || '').split(',').forEach(function(x) {
					if (x !== '')
						daySet[x.trim()] = true;
				});
				var dayBoxes = WEEK_LABELS.map(function(wl) {
					var chk = E('input', {
						'type': 'checkbox',
						'checked': daySet[wl.d] ? 'checked' : null,
						'disabled': disAttr,
						'change': function() {
							if (this.checked)
								daySet[wl.d] = true;
							else
								delete daySet[wl.d];
							tr.days = Object.keys(daySet).join(',');
						}
					});
					return E('label', { 'class': 'zmesh-day' }, [ chk, wl.t ]);
				});
				var endInput = E('input', {
					'class': 'zmesh-input zmesh-input-sm',
					'type': 'time',
					'value': tr.end,
					'disabled': (disAttr || tr.scope === 'reboot') ? 'disabled' : null,
					'change': function() { tr.end = this.value; }
				});
				return E('tr', {}, [
					E('td', {}, E('input', { 'type': 'checkbox', 'checked': tr.enabled ? 'checked' : null, 'disabled': disAttr, 'change': function() { tr.enabled = this.checked; } })),
					E('td', {}, E('select', {
						'class': 'zmesh-select zmesh-select-sm',
						'disabled': disAttr,
						'change': function() {
							tr.scope = this.value;
							if (this.value === 'reboot')
								endInput.setAttribute('disabled', 'disabled');
							else if (!disAttr)
								endInput.removeAttribute('disabled');
						}
					}, [
						E('option', { 'value': 'led', 'selected': tr.scope === 'led' ? 'selected' : null }, '全网面板指示灯夜间关闭'),
						E('option', { 'value': 'all', 'selected': tr.scope === 'all' ? 'selected' : null }, '全网前传 Wi-Fi 静音'),
						E('option', { 'value': 'guest', 'selected': tr.scope === 'guest' ? 'selected' : null }, '仅访客 Wi-Fi 静音'),
						E('option', { 'value': 'reboot', 'selected': tr.scope === 'reboot' ? 'selected' : null }, '定时重启维护 (仅按开始时间)')
					])),
					E('td', {}, E('input', { 'class': 'zmesh-input zmesh-input-sm', 'type': 'time', 'value': tr.start, 'disabled': disAttr, 'change': function() { tr.start = this.value; } })),
					E('td', {}, endInput),
					E('td', {}, E('div', { 'class': 'zmesh-days' }, dayBoxes)),
					E('td', {}, !isAgent ? E('button', { 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger', 'type': 'button', 'click': function() { timerState.splice(idx, 1); renderTimers(); } }, '删除') : '-')
				]);
			});
			dom.content(timerHost, E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, '启用'),
						E('th', {}, '计划类型'),
						E('th', {}, '开始 / 触发时间'),
						E('th', {}, '恢复时间'),
						E('th', {}, '重复星期'),
						E('th', {}, '操作')
					])),
					E('tbody', {}, rows)
				])
			]));
		}
		renderTimers();

		var aclModeSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr }, [
			E('option', { 'value': 'disabled', 'selected': cfg.acl_mode !== 'deny' && cfg.acl_mode !== 'allow' ? 'selected' : null }, '关闭 MAC 访问控制'),
			E('option', { 'value': 'deny', 'selected': cfg.acl_mode === 'deny' ? 'selected' : null }, '黑名单模式（禁止列表内终端连入全网任一节点并立即踢下线）'),
			E('option', { 'value': 'allow', 'selected': cfg.acl_mode === 'allow' ? 'selected' : null }, '白名单模式（仅允许列表内终端接入 Wi-Fi）')
		]);
		var aclMacs = Array.isArray(cfg.acl_macs) ? cfg.acl_macs.slice() : [];
		var aclTagsHost = E('div');
		var macManualIn = E('input', { 'class': 'zmesh-input', 'placeholder': '输入终端 MAC，如 AA:BB:CC:DD:EE:FF', 'disabled': disAttr });

		var onlineClientOpts = [ E('option', { 'value': '' }, '从当前在线无线终端快速选取...') ];
		var seenCli = {};
		nodes.forEach(function(n) {
			(n.clients || []).forEach(function(c) {
				if (c.conn_type === 'wired' || c.conn_type === 'lan')
					return;
				var m = String(c.mac || '').toLowerCase();
				if (m && !seenCli[m]) {
					seenCli[m] = true;
					onlineClientOpts.push(E('option', { 'value': m }, m + ' (' + (n.alias || n.hostname || n.node_id) + ')'));
				}
			});
		});
		var onlinePicker = E('select', {
			'class': 'zmesh-select',
			'disabled': disAttr,
			'change': function() {
				if (this.value) {
					addAclMac(this.value);
					this.value = '';
				}
			}
		}, onlineClientOpts);

		function addAclMac(raw) {
			var m = String(raw || '').trim().toLowerCase();
			if (!/^[0-9a-f]{2}(:[0-9a-f]{2}){5}$/.test(m)) {
				ui.addTimeLimitedNotification(null, E('p', {}, '请输入合法的 6 字节十六进制 MAC 地址（如 aa:bb:cc:dd:ee:ff）'), 3500, 'warning');
				return;
			}
			if ((parseInt(m.slice(0, 2), 16) & 1) !== 0 || m === '00:00:00:00:00:00') {
				ui.addTimeLimitedNotification(null, E('p', {}, '不可添加组播、广播或全零 MAC 地址'), 3500, 'warning');
				return;
			}
			if (aclMacs.indexOf(m) >= 0)
				return;
			if (aclMacs.length >= 32) {
				ui.addTimeLimitedNotification(null, E('p', {}, 'MAC 访问控制列表最多支持 32 个终端'), 3500, 'warning');
				return;
			}
			aclMacs.push(m);
			renderAclTags();
		}

		function renderAclTags() {
			if (!aclMacs.length) {
				dom.content(aclTagsHost, E('div', { 'class': 'zmesh-sub' },
					'当前列表为空。添加后将同步至主路由与所有兼容的 Mesh 子节点。'));
				return;
			}
			dom.content(aclTagsHost, E('div', { 'class': 'zmesh-mac-tags' }, aclMacs.map(function(m, idx) {
				return E('span', { 'class': 'zmesh-mac-tag' }, [
					E('span', {}, m),
					!isAgent ? E('button', {
						'class': 'zmesh-btn zmesh-btn-sm',
						'type': 'button',
						'style': 'padding:0 5px;border:none;background:transparent;color:var(--zmesh-err);',
						'click': function() { aclMacs.splice(idx, 1); renderAclTags(); }
					}, '×') : ''
				]);
			})));
		}
		renderAclTags();

		var vendorRows = (protos.vendor_matrix || []).map(function(v) {
			var tone = v.status === 'native' ? 'ok' : (v.status === 'interop' ? 'accent' : (v.status === 'plugin' ? 'purple' : 'muted'));
			var stText = v.status === 'native' ? '原生支持' : (v.status === 'interop' ? '标准互通' : (v.status === 'plugin' ? '扩展支持' : '基础识别'));
			return E('tr', {}, [
				E('td', { 'style': 'font-weight:600;' }, v.vendor),
				E('td', { 'style': 'font-family:var(--zmesh-mono);' }, v.oui),
				E('td', {}, api.pill(tone, stText)),
				E('td', {}, v.note)
			]);
		});

		var halRows = nodes.map(function(n) {
			var r0 = (n.radios && n.radios[0]) || {};
			var drv = String(n.driver || r0.driver || '');
			var accelName = (drv === 'mtwifi') ? 'MTK WED 硬件转发' : ((drv === 'ath11k' || drv === 'ath12k') ? 'QCA 硬件转发' : '硬件无线转发 (WOE)');
			var accel = n.is_fttr_onu ?
				('FTTR 硬件转发' + (fttr && fttr.hairpin_active ? ' (Hairpin 已启用)' : '')) :
				((r0.woe && r0.woe.supported) ?
					(r0.woe.active ? (accelName + ' 已启用') : (accelName + ' 未启用')) :
					(n.proto === 'zte-1905' ? '中兴标准转发' :
						(n.proto === 'tplink-easymesh' ? 'TP-Link 易展标准转发' :
							(n.proto === 'ext-ap' ? '有线 AP 转发' : '标准转发'))));
			var bhCap = (n.is_fttr_onu || n.backhaul_type === 'fttr') ?
				'FTTR 光回程 (GPON 2.5G/1.25G)' :
				(n.proto === 'tplink-easymesh' ? 'EasyMesh / 有线回程' :
					(n.proto === 'ext-ap' ? '有线接入' :
						(r0.supports_80211s ? '有线 / 802.11s / WDS' :
							(drv === 'mtwifi' ? '有线 / MWDS' :
								(r0.supports_wds ? '有线 / WDS' : 'EasyMesh / 有线')))));
			return E('tr', {}, [
				E('td', {}, n.alias || n.hostname || n.node_id),
				E('td', {}, api.pill('accent', api.protoTag(n))),
				E('td', {}, bhCap),
				E('td', {}, accel)
			]);
		});

		var saveAdvBtn = !isAgent ? E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-primary',
			'click': function() {
				saveAdvBtn.setAttribute('disabled', 'disabled');
				api.saveAdvanced({
					ieee80211r: r11.checked,
					mobility_domain: mdIn.value,
					ft_over_ds: ftDsSel.value === '1',
					ieee80211k: k11.checked,
					ieee80211v: v11.checked,
					band_steer: bandSteerChk.checked,
					roam_rssi_2g: Number(rssi2gIn.value),
					roam_rssi_5g: Number(rssi5gIn.value),
					rssi_steer_threshold: Number(rssi5gIn.value),
					roam_force: roamForceChk.checked,
					beacon_interval: Number(beaconIntIn.value),
					backhaul_mode: bhModeSel.value,
					backhaul_channel: bhChSel.value,
					mesh_id: meshIdIn.value,
					mesh_key: meshKeyIn.value,
					mesh_rssi_threshold: Number(meshRssiIn.value),
					woe_offload: woeChk.checked,
					market_sign: marketSignIn.value,
					mesh_v2: meshV2Chk.checked,
					wps_gate_1905: wpsGateChk.checked,
					acl_mode: aclModeSel.value,
					acl_macs: aclMacs,
					timers: timerState
				}).then(function(r) {
					saveAdvBtn.removeAttribute('disabled');
					if (r && r.ok === false)
						ui.addTimeLimitedNotification(null, E('p', {}, r.error), 4000, 'danger');
					else if (r && r.enabled === false)
						ui.addTimeLimitedNotification(null, E('p', {}, '高级配置已保存（Mesh 总开关未启用，开启后自动生效）'), 3000, 'notice');
					else
						ui.addTimeLimitedNotification(null, E('p', {}, '漫游参数、原厂安全门控、定时计划与 MAC 访问控制已保存并同步'), 3000, 'notice');
				}).catch(function() {
					saveAdvBtn.removeAttribute('disabled');
				});
			}
		}, '保存设置') : '';

		/* Mesh Protocol Diagnostic Card */
		var diagHost = E('div', { 'class': 'zmesh-sub' }, isEnabled ? '正在加载诊断信息...' : 'Mesh 插件当前已关闭，协议诊断服务未运行。');
		var sniffBtn = (!isAgent && isEnabled) ? E('button', {
			'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
			'type': 'button',
			'click': function() {
				sniffBtn.setAttribute('disabled', 'disabled');
				api.meshAction({ cmd: 'oem_sniff', seconds: 30 }).then(function(r) {
					sniffBtn.removeAttribute('disabled');
					if (r && r.ok === false) {
						ui.addTimeLimitedNotification(null, E('p', {}, r.error || '开启诊断捕获失败'), 4000, 'danger');
						return;
					}
					ui.addTimeLimitedNotification(null, E('p', {}, '已开启 30 秒协议握手与无线信标捕获'), 3000, 'notice');
					window.setTimeout(loadDiagPanel, 800);
				}).catch(function() {
					sniffBtn.removeAttribute('disabled');
				});
			}
		}, '开始 30s 诊断捕获') : '';

		var refreshDiagBtn = E('button', {
			'class': 'zmesh-btn zmesh-btn-sm',
			'type': 'button',
			'click': function() { loadDiagPanel(); }
		}, '刷新');

		function renderDiagPanel(d) {
			var info = d || {};
			var entries = Array.isArray(info.entries) ? info.entries : [];
			var airList = Array.isArray(info.air_candidates) ? info.air_candidates : [];
			var statusPills = [
				info.active ?
					api.pill('accent', '捕获中 · 剩余 ' + (info.remaining_sec || 0) + ' 秒') :
					api.pill('muted', '空闲（仅记录协议事件摘要，不包含密码和密钥）')
			];
			if ((info.tp_dec_ok || 0) > 0 || (info.tp_dec_fail || 0) > 0) {
				statusPills.push(api.pill((info.tp_dec_fail || 0) > 0 ? 'warn' : 'ok',
					'加密通道报文: 成功 ' + (info.tp_dec_ok || 0) + ' / 分片 ' + (info.tp_dec_frag_ok || 0) + ' / 失败 ' + (info.tp_dec_fail || 0)));
			}
			if ((info.btm_report_ok || 0) > 0 || (info.btm_report_reject || 0) > 0) {
				statusPills.push(api.pill('cyan',
					'802.11v 漫游响应: 接受 ' + (info.btm_report_ok || 0) + ' / 拒绝 ' + (info.btm_report_reject || 0)));
			}

			var frameBlock = entries.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-top:10px;' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, '时间 / 接口'),
						E('th', {}, '设备 MAC'),
						E('th', {}, '事件'),
						E('th', {}, '详情')
					])),
					E('tbody', {}, entries.map(function(e) {
						var ageDesc = (e.age_sec != null ? ('-' + e.age_sec + 's') : (e.ts_mono != null ? (e.ts_mono + 's') : '-')) +
							(e.ifname ? (' · ' + e.ifname) : '');
						var stageDesc = String(e.stage || e.proto || e.ethertype || '-');
						var noteDesc = String(e.detail || e.note || e.summary || '-');
						return E('tr', {}, [
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, ageDesc),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, String(e.src_mac || e.peer_mac || '-')),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, stageDesc),
							E('td', {}, noteDesc)
						]);
					}))
				])
			]) : E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' }, '暂无近期协议事件记录（点击“开始 30s 诊断捕获”可在配对或排障时查看交互日志）。');

			var airBlock = airList.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-top:12px;' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, 'BSSID'),
						E('th', {}, '厂商'),
						E('th', {}, 'SSID'),
						E('th', {}, '信道 / 信号'),
						E('th', {}, '类型')
					])),
					E('tbody', {}, airList.map(function(a) {
						var feat = [ a.candidate_type || a.vendor || '', a.wps_pbc ? 'WPS' : '' ].filter(Boolean).join(' · ') || '802.11 Beacon';
						return E('tr', {}, [
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, String(a.bssid || '-')),
							E('td', {}, api.pill('purple', String(a.vendor || '未知'))),
							E('td', {}, String(a.ssid || '(隐藏 SSID)')),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, 'CH ' + String(a.channel || a.freq || '-') + (a.signal != null ? (' · ' + a.signal + 'dBm') : '')),
							E('td', {}, feat)
						]);
					}))
				])
			]) : E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' }, '未扫描到处于配对广播状态的周边 Mesh 设备信标。');

			dom.content(diagHost, E('div', {}, [
				E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;' }, statusPills),
				frameBlock,
				airBlock
			]));
		}

		function loadDiagPanel() {
			if (!isEnabled) {
				dom.content(diagHost, E('div', { 'class': 'zmesh-sub' }, 'Mesh 插件当前已关闭，协议诊断服务未运行。'));
				return Promise.resolve();
			}
			return api.getDiag().then(function(d) {
				if (!d || d.ok === false) {
					dom.content(diagHost, E('div', { 'class': 'zmesh-sub' },
						(d && d.enabled === false) ?
							'Mesh 插件当前已关闭，协议诊断服务未运行。' :
							'无法获取诊断摘要（请确认 zte-meshd 服务正在运行）。'));
					return;
				}
				renderDiagPanel(d);
			}).catch(function() {
				dom.content(diagHost, E('div', { 'class': 'zmesh-sub' }, '无法获取诊断摘要（请确认 zte-meshd 服务正在运行）。'));
			});
		}
		loadDiagPanel();

		return E('div', { 'class': 'zmesh-root' }, [
			!isEnabled ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, 'Mesh 插件当前处于关闭状态（后台进程已停止）。以下高级参数可预配置，但仅在「无线与组网」勾选「启用 Mesh」总开关后生效。'),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zte-mesh/quick') }, '前往开启 Mesh')
			]) : '',
			isAgent ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, '当前处于子节点模式，漫游、定时计划与访问控制策略由主路由统一下发。')
			]) : '',
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '漫游与回程策略'),
						E('div', { 'class': 'zmesh-sub' }, '配置 802.11k/v/r 无线漫游、回程切换方式以及新设备配对安全限制')
					])
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11r 快速漫游 (FT)'), r11 ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '移动域 (Mobility Domain)'), mdIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11r 切换模式'), ftDsSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11k 邻居报告'), k11 ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11v 弱信号引导'), v11 ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '5G 频段优先 (Band Steering)'), bandSteerChk ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '2.4G 漫游阈值 (dBm)'), rssi2gIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '5G 漫游阈值 (dBm)'), rssi5gIn ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '弱信号强制剔除'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							roamForceChk,
							' 当终端信号持续低于阈值 8 dB 且存在其他在线节点时，触发断开重连以辅助漫游'
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, 'Beacon 间隔 (40~1000 ms)'), beaconIntIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '回程链路策略'), bhModeSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '无线回程信道'), bhChSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11s 回程 Mesh ID'), meshIdIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11s 回程密钥'), meshKeyIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '802.11s 接入最低 RSSI'), meshRssiIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '无线硬件转发 (WOE)'), woeChk ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '新设备配对窗口门控'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							wpsGateChk,
							' 仅在开启配对窗口期间向新设备下发无线凭据；已配对子节点可自动同步配置变更（建议开启）'
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '中兴市场码 (MarketSign)'), marketSignIn ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '严格市场码校验'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							meshV2Chk,
							' 默认关闭，以兼容零售版及运营商版中兴设备'
						])
					])
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '定时计划'),
						E('div', { 'class': 'zmesh-sub' }, '配置指示灯定时关闭、Wi-Fi 定时开关与定时重启维护（支持跨午夜时段）')
					]),
					addTimerBtn
				]),
				timerHost
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, 'MAC 地址访问控制'),
						E('div', { 'class': 'zmesh-sub' }, '配置黑白名单并同步至各 Mesh 节点，避免被限制终端在节点间漫游绕过')
					])
				]),
				E('div', { 'class': 'zmesh-form', 'style': 'margin-bottom:12px;' }, [
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '控制模式'), aclModeSel ]),
					!isAgent ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '从在线终端选择'), onlinePicker ]) : '',
					!isAgent ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '手动添加 MAC'),
						E('div', { 'style': 'display:flex;gap:8px;' }, [
							macManualIn,
							E('button', { 'class': 'zmesh-btn', 'type': 'button', 'click': function() { addAclMac(macManualIn.value); macManualIn.value = ''; } }, '添加')
						])
					]) : ''
				]),
				aclTagsHost,
				!isAgent ? E('div', { 'style': 'margin-top:16px;' }, [ saveAdvBtn ]) : ''
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '协议与驱动支持'),
						E('div', { 'class': 'zmesh-sub' }, '查看当前系统支持的无线驱动类型、节点回程方式与 Mesh 协议兼容状态')
					]),
					dash.roam_stats ? api.pill('ok', '漫游表项刷新: ' + (dash.roam_stats.events || 0) + ' 次 (FDB ' + (dash.roam_stats.flushed_fdb || 0) + ' / Flow ' + (dash.roam_stats.flushed_flows || 0) + ')') : ''
				]),
				vendorRows.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-bottom:14px;' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, '设备 / 协议类型'),
							E('th', {}, '标识 / 接口'),
							E('th', {}, '支持状态'),
							E('th', {}, '说明')
						])),
						E('tbody', {}, vendorRows)
					])
				]) : '',
				E('div', { 'class': 'zmesh-table-wrap' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, '在线节点'),
							E('th', {}, '接入协议'),
							E('th', {}, '回程方式'),
							E('th', {}, '转发方式')
						])),
						E('tbody', {}, halRows.length ? halRows : [
							E('tr', {}, E('td', { 'colspan': 4, 'style': 'text-align:center;padding:14px;color:var(--zmesh-muted);' },
								isEnabled ? '暂无在线节点' : 'Mesh 服务未启动'))
						])
					])
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '协议诊断'),
						E('div', { 'class': 'zmesh-sub' }, '查看近期配网握手事件与周边 Mesh 无线信标，用于排查节点配对或漫游问题')
					]),
					E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [ sniffBtn, refreshDiagBtn ])
				]),
				diagHost
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
