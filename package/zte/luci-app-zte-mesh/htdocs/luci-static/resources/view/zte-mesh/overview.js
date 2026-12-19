'use strict';
'require view';
'require dom';
'require poll';
'require ui';
'require zte-mesh.api as api';

return view.extend({
	busy: false,
	refreshSeq: 0,
	pairRemainLocal: 0,
	clientFilter: 'all',
	topoScrollTop: 0,
	topoScrollLeft: 0,
	topoCustomHeight: '',
	topoExpanded: false,
	topoLastResizeAt: 0,
	topoResizeObserver: null,

	estimateTopoOverflow: function(svg, availW) {
		var natW = Number(svg && svg.getAttribute('data-natural-w')) || 720;
		var natH = Number(svg && svg.getAttribute('data-natural-h')) || 180;
		var innerW = (availW && availW > 24) ? (availW - 24) : natW;
		var effW = Math.min(natW, Math.max(1, innerW));
		var estH = Math.ceil(natH * (effW / natW)) + 26;
		var vh = (typeof window !== 'undefined' && window.innerHeight) ? window.innerHeight : 900;
		var capPx = Math.max(200, Math.floor(vh * 0.7));
		return estH > capPx;
	},

	syncTopoWrapUi: function(wrap, svg, toggleBtn, availW) {
		if (!wrap)
			return;
		var w = (availW && availW > 0) ? availW : (wrap.clientWidth || 0);
		var overflows = this.estimateTopoOverflow(svg, w);
		if (this.topoCustomHeight) {
			wrap.classList.remove('zmesh-topo-capped');
			wrap.style.height = this.topoCustomHeight;
			this.topoCustomHeight = wrap.style.height;
		} else if (this.topoExpanded || !overflows) {
			wrap.classList.remove('zmesh-topo-capped');
			wrap.style.height = '';
		} else {
			wrap.style.height = '';
			wrap.classList.add('zmesh-topo-capped');
		}
		if (toggleBtn) {
			if (this.topoCustomHeight) {
				toggleBtn.textContent = '默认高度';
				toggleBtn.style.display = '';
			} else if (overflows) {
				toggleBtn.textContent = this.topoExpanded ? '收起高度' : '展开全图';
				toggleBtn.style.display = '';
			} else {
				toggleBtn.style.display = 'none';
			}
		}
	},

	attachTopoWrap: function(container) {
		var self = this;
		var wrap = container ? container.querySelector('.zmesh-topo-wrap') : null;
		if (!wrap)
			return;
		var svg = wrap.querySelector('.zmesh-topo-svg');
		var toggleBtn = container.querySelector('.zmesh-btn-topo-toggle');
		if (wrap.clientWidth > 0) {
			this.syncTopoWrapUi(wrap, svg, toggleBtn, wrap.clientWidth);
		} else if (typeof window !== 'undefined' && typeof window.requestAnimationFrame === 'function') {
			window.requestAnimationFrame(function() {
				if (wrap.isConnected)
					self.syncTopoWrapUi(wrap, svg, toggleBtn, wrap.clientWidth);
			});
		}
		if (this.topoScrollTop > 0)
			wrap.scrollTop = this.topoScrollTop;
		if (this.topoScrollLeft > 0)
			wrap.scrollLeft = this.topoScrollLeft;
		if (typeof ResizeObserver === 'function') {
			this.topoResizeObserver = new ResizeObserver(function() {
				if (!wrap.isConnected)
					return;
				if (wrap.style.height && wrap.style.height !== self.topoCustomHeight) {
					self.topoCustomHeight = wrap.style.height;
					self.topoExpanded = false;
					self.topoLastResizeAt = Date.now();
					wrap.classList.remove('zmesh-topo-capped');
					if (toggleBtn) {
						toggleBtn.textContent = '默认高度';
						toggleBtn.style.display = '';
					}
				}
			});
			this.topoResizeObserver.observe(wrap);
		}
	},

	mountContent: function(container, d) {
		var prevWrap = container ? container.querySelector('.zmesh-topo-wrap') : null;
		if (prevWrap) {
			this.topoScrollTop = prevWrap.scrollTop || 0;
			this.topoScrollLeft = prevWrap.scrollLeft || 0;
			if (prevWrap.style.height)
				this.topoCustomHeight = prevWrap.style.height;
		}
		if (this.topoResizeObserver) {
			this.topoResizeObserver.disconnect();
			this.topoResizeObserver = null;
		}
		dom.content(container, this.renderContent(d, container));
		this.attachTopoWrap(container);
	},

	load: function() {
		api.ensureCss();
		return api.getDashboard();
	},

	showNodeDetailModal: function(node, container, allNodes) {
		var self = this;
		var aliasInput = E('input', {
			'type': 'text',
			'class': 'zmesh-input zmesh-input-sm',
			'maxlength': '32',
			'value': node.custom_alias || '',
			'placeholder': '默认: ' + (node.alias || node.hostname || node.node_id) + '（留空恢复默认）',
			'style': 'flex:1;min-width:160px;'
		});
		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var saveAliasBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary'
		}, '保存别名');
		var doSaveAlias = function() {
			if (saveAliasBtn.disabled)
				return;
			errEl.style.display = 'none';
			saveAliasBtn.disabled = true;
			saveAliasBtn.textContent = '保存中...';
			api.saveNodeOverride({
				node_id: node.node_id,
				alias: aliasInput.value.trim(),
				fttr_sn: node.fttr_sn || '',
				alias_only: true
			}).then(function(res) {
				saveAliasBtn.disabled = false;
				saveAliasBtn.textContent = '保存别名';
				if (res && res.ok === false) {
					errEl.textContent = res.error || '保存节点别名失败';
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
				ui.addTimeLimitedNotification(null, E('p', {}, '节点别名已更新并同步至节点配置与首页'), 3000, 'notice');
				if (container)
					self.refresh(container);
			}).catch(function(err) {
				saveAliasBtn.disabled = false;
				saveAliasBtn.textContent = '保存别名';
				errEl.textContent = '保存失败: ' + (err && err.message ? err.message : String(err));
				errEl.style.display = '';
			});
		};
		saveAliasBtn.addEventListener('click', doSaveAlias);
		aliasInput.addEventListener('keydown', function(ev) {
			if (ev.key === 'Enter') {
				ev.preventDefault();
				doSaveAlias();
			}
		});

		var nodeCaps = node.capabilities || {};
		var canLed = !!nodeCaps.led && node.online !== false && !node.is_fttr_onu;
		var ledPills = [];
		if (!node.is_fttr_onu) {
			if (node.light_state === 1)
				ledPills.push(api.pill('ok', '机身灯: 开启'));
			else if (node.light_state === 0)
				ledPills.push(api.pill('muted', '机身灯: 夜间已关'));
			var utilVal = (node.chan_util_pct !== null && node.chan_util_pct !== undefined) ? Number(node.chan_util_pct) : 0;
			if (!(utilVal > 0) && Array.isArray(node.radios)) {
				node.radios.forEach(function(r) {
					var rv = Number(r && r.chan_util_pct ? r.chan_util_pct : 0);
					if (rv > utilVal)
						utilVal = rv;
				});
			}
			if (utilVal > 0)
				ledPills.push(api.pill(utilVal >= 75 ? 'warn' : 'cyan', '空口占用 ' + utilVal + '%'));
		}

		var quickCtrlRow = [
			E('span', { 'style': 'font-size:12.5px;font-weight:600;white-space:nowrap;' }, '自定义别名'),
			aliasInput,
			saveAliasBtn
		];
		if (canLed) {
			var nextLedOn = (node.light_state === 0);
			var ledBtn = E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': function() {
					errEl.style.display = 'none';
					ledBtn.disabled = true;
					api.meshAction({
						cmd: nextLedOn ? 'led_on' : 'led_off',
						node_id: node.node_id
					}).then(function(r) {
						ledBtn.disabled = false;
						if (r && r.ok === false) {
							errEl.textContent = r.error || '指示灯切换失败';
							errEl.style.display = '';
							return;
						}
						node.light_state = nextLedOn ? 1 : 0;
						ui.hideModal();
						ui.addTimeLimitedNotification(null, E('p', {}, '已向 [' + (node.alias || node.hostname || node.node_id) + '] 下发' + (nextLedOn ? '开灯' : '夜间关灯') + '指令'), 3000, 'notice');
						if (container)
							self.refresh(container);
					}).catch(function(err) {
						ledBtn.disabled = false;
						errEl.textContent = (err && err.message) ? err.message : String(err);
						errEl.style.display = '';
					});
				}
			}, (node.light_state === 1) ? '夜间关灯' : ((node.light_state === 0) ? '恢复开灯' : '切换机身灯'));
			quickCtrlRow.push(ledBtn);
		}

		var blocks = [
			errEl,
			E('div', { 'style': 'display:flex;align-items:center;gap:6px;flex-wrap:wrap;margin-bottom:6px;' }, [
				E('span', { 'class': 'zmesh-sub' },
					'原厂型号: ' + (node.oem_name || node.model || '-') +
					' | 协议栈: ' + api.protoTag(node) +
					(node.fw_ver ? (' | 固件: ' + node.fw_ver) : '') +
					' | 管理地址: ' + (node.is_fttr_onu ? ('OMCI SN ' + (node.fttr_sn || '-')) : (node.ip || '-')))
			].concat(ledPills)),
			(!node.is_fttr_onu && Array.isArray(node.ports) && node.ports.length) ? E('div', { 'style': 'margin:8px 0 10px;' }, [
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:5px;font-weight:600;' }, '物理网口状态与协商速率'),
				api.renderPortStrip(node.ports)
			]) : '',
			E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin:10px 0 14px;padding:10px 12px;background:var(--zmesh-surface-alt);border:1px solid var(--zmesh-border);border-radius:var(--zmesh-radius-sm);' }, quickCtrlRow)
		];

		if (node.is_fttr_onu || node.fttr_merged || (node.onu_rx_dbm !== null && node.onu_rx_dbm !== undefined && Number(node.onu_rx_dbm) > -39.5)) {
			var unis = Array.isArray(node.fttr_unis) ? node.fttr_unis : [];
			var hasRx = (node.onu_rx_dbm !== null && node.onu_rx_dbm !== undefined && isFinite(Number(node.onu_rx_dbm)) && Number(node.onu_rx_dbm) > -39.5);
			var hasTx = (node.onu_tx_dbm !== null && node.onu_tx_dbm !== undefined && isFinite(Number(node.onu_tx_dbm)) && Number(node.onu_tx_dbm) > -39.5);
			var hasOltRx = (node.olt_rx_dbm !== null && node.olt_rx_dbm !== undefined && isFinite(Number(node.olt_rx_dbm)) && Number(node.olt_rx_dbm) > -39.5);
			var distStr = (node.distance_m !== null && node.distance_m !== undefined && isFinite(Number(node.distance_m))) ? (Number(node.distance_m).toFixed(1) + ' m') : '-';

			var fttrStats = [
				E('div', { 'class': 'zmesh-stat' }, [
					E('div', { 'class': 'zmesh-stat-k' }, '从光猫收光 (RX)'),
					E('div', { 'class': 'zmesh-stat-v' }, hasRx ? (Number(node.onu_rx_dbm).toFixed(2) + ' dBm') : '-')
				]),
				E('div', { 'class': 'zmesh-stat' }, [
					E('div', { 'class': 'zmesh-stat-k' }, hasTx ? '从光猫发光 (TX)' : '主光猫回光 (OLT RX)'),
					E('div', { 'class': 'zmesh-stat-v' }, hasTx ? (Number(node.onu_tx_dbm).toFixed(2) + ' dBm') : (hasOltRx ? (Number(node.olt_rx_dbm).toFixed(2) + ' dBm') : '-'))
				]),
				E('div', { 'class': 'zmesh-stat' }, [
					E('div', { 'class': 'zmesh-stat-k' }, '光纤测距' + (node.fttr_sn ? (' · ' + node.fttr_sn) : '')),
					E('div', { 'class': 'zmesh-stat-v' }, distStr)
				])
			];
			blocks.push(E('div', { 'class': 'zmesh-stats', 'style': 'margin:10px 0;' }, fttrStats));

			if (node.is_fttr_onu && unis.length) {
				var uniRows = unis.map(function(u) {
					return E('tr', {}, [
						E('td', {}, 'UNI ' + u.port),
						E('td', {}, u.link ? api.pill('ok', '已连接') : api.pill('muted', '未插线')),
						E('td', { 'style': 'font-family:var(--zmesh-mono);' }, u.link ? ((u.speed_mbps || 1000) + ' Mbps') : '-'),
						E('td', {}, u.vlan_id ? ('VLAN ' + u.vlan_id) : '透传 (Untagged)')
					]);
				});
				blocks.push(E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-bottom:12px;' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, '从光猫端口'),
							E('th', {}, '链路状态'),
							E('th', {}, '协商速率'),
							E('th', {}, 'VLAN 模式')
						])),
						E('tbody', {}, uniRows)
					])
				]));
			}
		}

		if (!node.is_fttr_onu) {
			var clients = Array.isArray(node.clients) ? node.clients : [];
			var rows = clients.map(function(c) {
				var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
				var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
				var upM = Number(c.rx_mbps || 0);
				var downM = Number(c.tx_mbps || 0);
				var wifiRate = (upM && downM) ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') :
					(downM ? ('↓ ' + downM + ' Mbps') : (upM ? ('↑ ' + upM + ' Mbps') : 'IEEE 1905.1 上报'));
				var rate = (c.conn_type === 'wired') ?
					(spd ? ('有线直连 ' + spd) : '有线接入') :
					((c.conn_type === 'lan') ?
						'共享口 (速率/介质未知)' : wifiRate);
				var hostCell = E('span', { 'style': 'display:inline-flex;align-items:center;gap:4px;' }, [
					E('span', {}, c.alias || c.hostname || c.ip || c.mac || '-')
				]);
				api.decorateOUI(hostCell, c.mac, false);
				return E('tr', {}, [
					E('td', {}, hostCell),
					E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
						E('div', {}, c.ip || '-'),
						E('div', { 'style': 'color:var(--zmesh-muted);' }, c.mac || '-')
					]),
					E('td', {}, E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, api.renderClientBandPills(c))),
					E('td', {}, sig),
					E('td', {}, rate),
					E('td', {}, c.mac ? E('button', {
						'type': 'button',
						'class': 'btn zmesh-btn zmesh-btn-sm',
						'click': function() {
							api.openClientActionModal(c, node, allNodes || [], function() {
								if (container)
									self.refresh(container);
							}, function() {
								self.showNodeDetailModal(node, container, allNodes);
							});
						}
					}, '管控') : '')
				]);
			});

			blocks.push(E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, '终端名称'),
						E('th', {}, 'IP / MAC'),
						E('th', {}, '频段 / 网口'),
						E('th', {}, '信号强度'),
						E('th', {}, '协商速率'),
						E('th', {}, '操作')
					])),
					E('tbody', {}, rows.length ? rows : [
						E('tr', {}, E('td', { 'colspan': 6, 'style': 'text-align:center;padding:16px;' }, '当前节点暂无关联终端'))
					])
				])
			]));
		}

		var isOemStock = api.isOemStockProto(node.proto);
		var isTpStockRe = (node.role === 'agent' && node.proto === 'tplink-easymesh');
		var isRemovable = (node.role === 'agent' || !!node.is_fttr_onu);
		var nodeUrl = (!node.is_fttr_onu && node.role === 'agent' && !isTpStockRe) ? api.formatHostUrl(node.ip, isOemStock ? '/' : '/cgi-bin/luci/') : '';
		var delBtn = isRemovable ? E('button', {
			'type': 'button',
			'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-danger',
			'click': function() {
				var disp = node.alias || node.hostname || node.node_id;
				var isOn = (node.online !== false);
				var tip = isOn ?
					('确认删除节点 [' + disp + '] 及其配对白名单/别名记录？\n提示：删除后将移出免按键续约名单并断开其无线回程关联。') :
					('确认删除离线节点 [' + disp + '] 及其配对白名单/别名记录？');
				api.confirmModal(
					'确认删除节点',
					tip,
					'删除节点',
					function() {
						return api.meshAction({
							cmd: 'remove_node',
							node_id: node.node_id,
							onu_id: (node.fttr_onu_id !== undefined) ? node.fttr_onu_id : -1
						}).then(function(r) {
							if (r && r.ok === false)
								return r;
							ui.addTimeLimitedNotification(null, E('p', {}, '已删除节点：' + disp), 3000, 'notice');
							if (container)
								self.refresh(container);
							return r;
						});
					},
					function() {
						self.showNodeDetailModal(node, container, allNodes);
					}
				);
			}
		}, '删除节点') : '';
		blocks.push(E('div', { 'class': 'button-row', 'style': 'margin-top:14px;display:flex;justify-content:flex-end;align-items:center;gap:8px;flex-wrap:wrap;' }, [
			E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, '关闭'),
			(node.is_fttr_onu || node.fttr_merged) ? E('a', { 'class': 'btn zmesh-btn', 'href': L.url('admin/network/zte-fttr') }, '前往 FTTR 全光组网详情') : '',
			isTpStockRe ? E('span', { 'class': 'zmesh-pill zmesh-pill-muted', 'title': '该型号入网后原厂固件默认关闭独立 Web 页面，参数由主路由统一管理' }, '独立后台不可访问') : '',
			nodeUrl ? E('a', { 'class': 'btn zmesh-btn', 'href': nodeUrl, 'target': '_blank', 'rel': 'noopener' }, '访问该节点后台 (' + node.ip + ')') : '',
			delBtn
		]));

		ui.showModal('节点详情 — ' + (node.alias || node.hostname || node.node_id), [
			E('div', { 'class': 'zmesh-modal' }, blocks)
		], 'cbi-modal');
	},

	triggerWpsPair: function(container, preferRole) {
		var self = this;
		var pref = preferRole || 'auto';
		if (self.busy)
			return;
		self.busy = true;
		api.meshAction({ cmd: 'wps_press', seconds: 120, prefer_role: pref }).then(function(r) {
			self.busy = false;
			if (r && r.ok === false) {
				ui.addTimeLimitedNotification(null, E('p', {}, r.error || '无法开启配对窗口'), 4000, 'danger');
				return;
			}
			var isSub = (r && r.pair_mode === 'agent_onboard') || pref === 'agent';
			var msg = isSub ?
				'已开启子节点配对窗口（120 秒）。请按下主路由的 WPS / Mesh 按键，或在主路由页面开启配对。' :
				'已开启配对窗口（120 秒）：请按下子节点机身的易展、Mesh 或 WPS 按键，或直接用网线接入 LAN 口。';
			ui.addTimeLimitedNotification(null, E('p', {}, msg), 4500, 'notice');
			self.refresh(container);
		}).catch(function() {
			self.busy = false;
		});
	},

	renderPairPanel: function(d, pairRem, container) {
		var self = this;
		if (d.pair_mode === 'agent_onboard') {
			return E('div', { 'class': 'zmesh-banner zmesh-banner-ok' }, [
				E('div', {}, [
					E('strong', {}, '正在搜索上级主路由（剩余 '),
					E('strong', { 'id': 'zmesh-wps-rem', 'style': 'font-family:var(--zmesh-mono);' }, String(pairRem)),
					E('strong', {}, ' 秒）'),
					E('div', { 'style': 'margin-top:3px;opacity:0.9;' },
						'正在搜索局域网内的主路由，配对完成后本机将自动切换为 DHCP 客户端接入主网（若 60 秒内未联通则自动恢复原配置）。')
				]),
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn',
					'click': function() {
						api.meshAction({ cmd: 'stop_pair' }).then(function() { self.refresh(container); });
					}
				}, '提前关闭配对窗口')
			]);
		}

		var prog = Array.isArray(d.pair_progress) ? d.pair_progress : [];
		var maxStep = 1;
		prog.forEach(function(item) {
			var st = Number(item.step || 0);
			if (st > maxStep)
				maxStep = st;
		});

		var stepCls = function(idx) {
			if (maxStep > idx || (idx === 3 && maxStep >= 3))
				return 'zmesh-step zmesh-step-done';
			if (maxStep === idx)
				return 'zmesh-step zmesh-step-active';
			return 'zmesh-step';
		};

		var recentLogs = prog.slice(-4).reverse();

		return E('div', { 'class': 'zmesh-pair-panel' }, [
			E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px;' }, [
				E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;' }, [
					E('strong', { 'style': 'font-size:14px;color:var(--zmesh-ok);' }, [
						'设备配对窗口已开启（剩余 ',
						E('span', { 'id': 'zmesh-wps-rem', 'style': 'font-family:var(--zmesh-mono);' }, String(pairRem)),
						' 秒）'
					]),
					api.pill('ok', 'EasyMesh / WPS'),
					api.pill('cyan', '邻居发现已就绪')
				]),
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.meshAction({ cmd: 'stop_pair' }).then(function() { self.refresh(container); });
					}
				}, '关闭配对窗口')
			]),
			E('div', { 'class': 'zmesh-stepper' }, [
				E('div', { 'class': stepCls(1) }, '1. 发现待配对节点'),
				E('div', { 'class': stepCls(2) }, '2. 下发无线与回程配置'),
				E('div', { 'class': stepCls(3) }, '3. 子节点上线并同步拓扑')
			]),
			E('div', { 'class': 'zmesh-guide-grid' }, [
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, 'TP-Link 易展节点'),
					E('div', { 'class': 'zmesh-sub' }, '短按机身“易展”按键，或重置设备后直接用网线接入主路由 LAN 口。')
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, '第三方有线 AP / 路由器'),
					E('div', { 'class': 'zmesh-sub' }, '将设备设为有线 AP 模式并配置相同 Wi-Fi 名称与密码，随后在下方已发现列表中点击“纳入拓扑”。')
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, '中兴 Mesh 节点'),
					E('div', { 'class': 'zmesh-sub' }, '通电后用网线接入 LAN 口，或长按机身 Mesh / WPS 键约 2 秒进行配对。')
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, 'ZWRT / OpenWrt 节点'),
					E('div', { 'class': 'zmesh-sub' }, '用网线连接主路由 LAN 口自动接入，或按住机身 WPS 键约 2 秒完成无线配对。')
				])
			]),
			recentLogs.length ? E('div', { 'class': 'zmesh-progress-log' },
				recentLogs.map(function(ev) {
					var tone = ev.step >= 3 ? 'ok' : (ev.step < 0 ? 'warn' : 'accent');
					return E('div', { 'style': 'display:flex;align-items:center;gap:7px;flex-wrap:wrap;' }, [
						api.pill(tone, ev.brand || 'Mesh'),
						E('span', {}, ev.msg || ev.stage || '-'),
						ev.mac ? E('span', { 'style': 'font-family:var(--zmesh-mono);color:var(--zmesh-muted);' }, '(' + ev.mac + ')') : ''
					]);
				})
			) : ''
		]);
	},

	renderGlobalClientsCard: function(d, container) {
		var self = this;
		var nodes = Array.isArray(d.nodes) ? d.nodes : [];
		var allItems = [];
		var cnt5g = 0, cnt2g = 0, cntWired = 0, cntGuestIot = 0;

		nodes.forEach(function(n) {
			if (n.is_fttr_onu)
				return;
			var clis = Array.isArray(n.clients) ? n.clients : [];
			clis.forEach(function(c) {
				var isWired = (c.conn_type === 'wired' || c.conn_type === 'lan');
				var isGuestIot = (c.vap_role === 'guest' || c.vap_role === 'iot');
				var is2g = (!isWired && c.band === '2.4G');
				var is5gMlo = (!isWired && !is2g);
				if (isWired)
					cntWired++;
				else if (is2g)
					cnt2g++;
				else
					cnt5g++;
				if (isGuestIot)
					cntGuestIot++;
				allItems.push({
					client: c,
					node: n,
					isWired: isWired,
					is2g: is2g,
					is5gMlo: is5gMlo,
					isGuestIot: isGuestIot
				});
			});
		});

		var curFilter = self.clientFilter || 'all';
		var filtered = allItems.filter(function(item) {
			if (curFilter === '5g')
				return item.is5gMlo;
			if (curFilter === '2g')
				return item.is2g;
			if (curFilter === 'wired')
				return item.isWired;
			if (curFilter === 'guest_iot')
				return item.isGuestIot;
			return true;
		});

		var tabs = [
			{ id: 'all', label: '全部 (' + allItems.length + ')' },
			{ id: '5g', label: '5G · MLO (' + cnt5g + ')' },
			{ id: '2g', label: '2.4G (' + cnt2g + ')' },
			{ id: 'wired', label: '有线 / 局域网 (' + cntWired + ')' },
			{ id: 'guest_iot', label: '访客 · IoT (' + cntGuestIot + ')' }
		];

		var tabBar = E('div', { 'class': 'zmesh-filter-tabs' }, tabs.map(function(t) {
			return E('button', {
				'type': 'button',
				'class': 'zmesh-filter-tab' + (curFilter === t.id ? ' is-active' : ''),
				'click': function() {
					self.clientFilter = t.id;
					self.mountContent(container, d);
				}
			}, t.label);
		}));

		var rows = filtered.map(function(item) {
			var c = item.client;
			var n = item.node;
			var hostCell = E('span', { 'style': 'display:inline-flex;align-items:center;gap:5px;font-weight:600;' }, [
				E('span', {}, c.alias || c.hostname || c.ip || c.mac || '-')
			]);
			api.decorateOUI(hostCell, c.mac, false);
			var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
			var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
			var upM = Number(c.rx_mbps || 0);
			var downM = Number(c.tx_mbps || 0);
			var wifiRateTxt = (upM && downM) ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') :
				(downM ? ('↓ ' + downM + ' Mbps') : (upM ? ('↑ ' + upM + ' Mbps') : '-'));
			var rateTxt = (c.conn_type === 'wired') ?
				(spd ? ('有线直连 ' + spd) : '有线直连') :
				((c.conn_type === 'lan') ?
					'共享口接入' : wifiRateTxt);
			return E('tr', {}, [
				E('td', {}, hostCell),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, c.ip || '-'),
					E('div', { 'style': 'color:var(--zmesh-muted);' }, c.mac || '-')
				]),
				E('td', {}, E('a', {
					'href': '#',
					'style': 'color:var(--zmesh-accent);text-decoration:none;font-weight:600;',
					'click': function(ev) {
						ev.preventDefault();
						self.showNodeDetailModal(n, container, nodes);
					}
				}, n.alias || n.hostname || n.node_id)),
				E('td', {}, E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, api.renderClientBandPills(c))),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, sig !== '-' ? ('信号 ' + sig) : rateTxt),
					sig !== '-' && rateTxt !== '-' ? E('div', { 'style': 'color:var(--zmesh-muted);' }, rateTxt) : ''
				]),
				E('td', {}, c.mac ? E('button', {
					'type': 'button',
					'class': 'btn zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.openClientActionModal(c, n, nodes, function() {
							self.refresh(container);
						});
					}
				}, '管控') : '')
			]);
		});

		return E('div', { 'class': 'zmesh-card' }, [
			E('div', { 'class': 'zmesh-head' }, [
				E('div', {}, [
					E('h3', { 'class': 'zmesh-title' }, '全网在线终端与 2.4G / 5G / 有线实时分布'),
					E('div', { 'class': 'zmesh-sub' }, '基于主从无线关联表、TP-Link 易展 / 中兴 1905 上报与非上联网口 FDB 三层精确归属；支持备注命名、802.11v 漫游引导与全网封禁')
				]),
				tabBar
			]),
			E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, '终端名称'),
						E('th', {}, 'IP / MAC'),
						E('th', {}, '所属节点'),
						E('th', {}, '接入频段 / 物理网口'),
						E('th', {}, '信号 / 协商速率'),
						E('th', {}, '操作')
					])),
					E('tbody', {}, rows.length ? rows : [
						E('tr', {}, E('td', { 'colspan': 6, 'style': 'text-align:center;padding:18px;color:var(--zmesh-muted);' },
							allItems.length ? '当前筛选分类下暂无终端' : '全网暂无在线关联终端'))
					])
				])
			])
		]);
	},

	renderContent: function(data, container) {
		var self = this;
		var d = data || {};
		var caps = d.wpad_caps || {};
		var isEnabled = !!d.enabled;
		var isAgent = (isEnabled && d.role === 'agent');
		var isUncfg = (isEnabled && d.onboard_state === 'unconfigured' && !isAgent);
		var pairRem = isEnabled ? Number(d.pair_remaining || 0) : 0;
		self.pairRemainLocal = pairRem;

		var ctrlUrl = isAgent ? api.formatControllerUrl(d.controller_ip) : '';
		var fttr = d.fttr;
		var nodes = Array.isArray(d.nodes) ? d.nodes : [];
		var neighbors = Array.isArray(d.discovered_neighbors) ? d.discovered_neighbors : [];
		var rogueAlerts = Array.isArray(d.rogue_dhcp_alerts) ? d.rogue_dhcp_alerts : [];
		var weakOnu = nodes.find(function(n) {
			return (n.is_fttr_onu || n.fttr_merged) && n.online && n.optical_health &&
				(n.optical_health.level === 'warn' || n.optical_health.level === 'err');
		});
		var hasAnyLedCap = nodes.some(function(n) {
			return !n.is_fttr_onu && n.online !== false && n.capabilities && n.capabilities.led;
		});
		var hasEhtRadio = nodes.some(function(n) {
			return Array.isArray(n.radios) && n.radios.some(function(r) {
				return /EHT/i.test(String(r.htmode || ''));
			});
		});
		var csum = d.client_summary || {};
		var sum5gMlo = Number(csum.wifi_5g || 0) + Number(csum.wifi_mlo || 0);
		var sum2g = Number(csum.wifi_2g || 0);
		var sumWired = Number(csum.wired || 0);

		return E('div', { 'class': 'zmesh-root' }, [
			!isEnabled ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, 'Mesh 插件当前处于关闭状态（后台进程已停止，不占用系统资源）。如需启用 Mesh 组网与无线同步，请前往「无线与组网」勾选「启用 Mesh」总开关并保存。'),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zte-mesh/quick') }, '前往开启 Mesh')
			]) : '',

			pairRem > 0 ? self.renderPairPanel(d, pairRem, container) : '',

			rogueAlerts.length ? E('div', { 'class': 'zmesh-banner zmesh-banner-err' }, [
				E('div', { 'style': 'display:flex;flex-direction:column;gap:4px;' }, rogueAlerts.map(function(ra) {
					return E('span', {}, '冲突网关 / LAN 口误插告警 [' + (ra.port || 'br-lan') + ' · ' + (ra.vendor || 'OEM') + ' ' + (ra.mac || '') + ']：' + (ra.hint || ('检测到冲突网关 ' + (ra.rogue_ip || ''))));
				}))
			]) : '',

			d.pair_conflict_mac ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, '多主防冲突提醒：检测到局域网内另一台主路由 (' + d.pair_conflict_mac + ') 也开启了配对。本机已锁定主路由身份不会降级；如需将对方纳管为子节点，请先在对方页面解绑或恢复独立路由。')
			]) : '',

			(fttr && fttr.rogue_alarm) ? E('div', { 'class': 'zmesh-banner zmesh-banner-err' }, [
				E('span', {}, '告警：检测到 FTTR 光路长发光流氓从光猫告警（槽位 #' + fttr.rogue_slot + ' 已自动硬件隔离），请检查光纤尾纤与从光猫状态。'),
				E('a', { 'class': 'zmesh-btn', 'href': L.url('admin/network/zte-fttr') }, '前往 FTTR 光路排障')
			]) : (weakOnu ? E('div', { 'class': 'zmesh-banner ' + (weakOnu.optical_health.level === 'err' ? 'zmesh-banner-err' : 'zmesh-banner-warn') }, [
				E('span', {}, '光路提醒：从光猫 [' + (weakOnu.alias || weakOnu.fttr_sn) + '] 当前收光 ' + Number(weakOnu.onu_rx_dbm).toFixed(1) + ' dBm，' + (Number(weakOnu.onu_rx_dbm) > -8 ? '光功率偏强，建议检查是否需要加装光衰减器或分光器。' : '光衰偏大，请检查隐形光纤是否有折弯挤压。')),
				E('a', { 'class': 'zmesh-btn', 'href': L.url('admin/network/zte-fttr') }, '查看光功率 DDM')
			]) : ''),

			(d.sched_mute_all || d.sched_mute_guest || d.sched_mute_led || d.guest_remaining_sec > 0) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {},
					d.sched_mute_all ?
						'当前处于【定时静音时段】，全网前传 Wi-Fi 已按计划休眠（802.11s/WDS/有线/FTTR 回程保持在线，到点自动恢复）。' :
						(d.sched_mute_guest ?
							'当前处于【访客网络定时静音时段】，访客 Wi-Fi 已暂停广播。' :
							(d.sched_mute_led ?
								'当前处于【指示灯定时夜间关闭时段】，全网支持灯光管控节点的机身指示灯已按计划熄灭。' :
								('访客 Wi-Fi 限时开启中，预计剩余 ' + Math.ceil(d.guest_remaining_sec / 60) + ' 分钟后自动关闭。'))))
			]) : '',

			(isAgent || isUncfg) ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {},
					isAgent ?
						('当前设备处于【受控子节点 Agent】模式，Wi-Fi 与漫游策略由主路由 (' + (d.controller_ip || 'L2-1905') + ') 统一同步；长按机身 WPS ≥8 秒或点击右侧按钮可解绑恢复 192.168.1.1。') :
						'当前设备尚未激活 Mesh（默认静默防误绑）：无物理 WPS 键的主路由可直接点“作为主路由开启并配对”，再去按原厂子节点的易展 / Mesh / WPS 键；若本机当子节点则点“作为子节点接入”。'),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
					isUncfg ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-primary',
						'click': function() { self.triggerWpsPair(container, 'controller'); }
					}, '作为主路由开启并配对 (120s)') : '',
					(isUncfg || (isAgent && !d.controller_ip)) ? E('button', {
						'type': 'button',
						'class': isUncfg ? 'zmesh-btn' : 'zmesh-btn zmesh-btn-primary',
						'click': function() { self.triggerWpsPair(container, 'agent'); }
					}, '作为子节点接入主路由 (120s)') : '',
					(isAgent && d.enabled) ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-danger',
						'click': function() {
							api.confirmModal(
								'解绑恢复独立路由',
								'确认解绑脱离当前 Mesh 集群，并还原绑定前的 192.168.1.1 独立路由与 DHCP 配置？',
								'确认解绑',
								function() {
									self.busy = true;
									return api.meshAction({ cmd: 'unbind' }).then(function(r) {
										self.busy = false;
										if (r && r.ok === false)
											return r;
										ui.addTimeLimitedNotification(null, E('p', {}, '已触发解绑还原，设备正切回独立路由 IP (默认 192.168.1.1)'), 4000, 'notice');
										self.refresh(container);
										return r;
									}).catch(function(err) {
										self.busy = false;
										throw err;
									});
								}
							);
						}
					}, '解绑恢复独立路由') : '',
					ctrlUrl ? E('a', { 'class': 'zmesh-btn', 'href': ctrlUrl }, '跳转主路由管理页') : ''
				])
			]) : '',

			(caps.present && (!caps.mesh || !caps.sae)) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, '提示：当前 wpad 未包含完整的 802.11s/SAE 支持，系统将优先使用有线、WDS 或 EasyMesh 回程。')
			]) : '',

			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, 'Mesh 网络概览'),
						E('div', { 'class': 'zmesh-sub' }, '组网模式：' + api.archLabel(d.arch_mode) + ' · 支持有线/无线回程及兼容节点按键配对')
					]),
					(isEnabled && !isAgent && !isUncfg) ? E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						hasAnyLedCap ? E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								var turnOff = (d.led_enabled !== false);
								api.meshAction({ cmd: turnOff ? 'all_leds_off' : 'all_leds_on' }).then(function(r) {
									if (r && r.ok === false) {
										ui.addTimeLimitedNotification(null, E('p', {}, r.error || '指示灯切换失败'), 4000, 'danger');
										return;
									}
									ui.addTimeLimitedNotification(null, E('p', {}, turnOff ? '已关闭支持控制的节点指示灯' : '已开启节点指示灯'), 3000, 'notice');
									self.refresh(container);
								});
							}
						}, (d.led_enabled === false) ? '全部开灯' : '全部关灯') : '',
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								api.meshAction({ cmd: 'sync_all' }).then(function(r) {
									if (r && r.ok === false) {
										ui.addTimeLimitedNotification(null, E('p', {}, r.error || '配置同步下发失败'), 4000, 'danger');
										return;
									}
									ui.addTimeLimitedNotification(null, E('p', {}, '已向在线子节点下发配置同步'), 3000, 'notice');
								});
							}
						}, '同步配置'),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-primary',
							'click': function() { self.triggerWpsPair(container, 'controller'); }
						}, '开启配对 (120s)')
					]) : ''
				]),
				E('div', { 'class': 'zmesh-stats' }, [
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, '状态 / 角色'),
						E('div', { 'class': 'zmesh-stat-v' }, isEnabled ? ((d.service_running ? '运行中' : '启动中') + ' · ' + api.roleLabel(d.role)) : '已关闭')
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, '主 Wi-Fi (SSID)'),
						E('div', { 'class': 'zmesh-stat-v' },
							((d.smart_connect === false && d.ssid_5g && d.ssid_5g !== d.ssid) ?
								((d.ssid || '-') + ' / ' + d.ssid_5g + (d.ssid_5gh ? (' / ' + d.ssid_5gh) : '')) :
								((d.ssid || '-') + ((d.mlo_enable && hasEhtRadio) ? ' · MLO' : ''))) +
							(d.iot_enabled ? ' + IoT' : ''))
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, '在线节点'),
						E('div', { 'class': 'zmesh-stat-v' }, String(isEnabled ? (d.online_nodes || (d.service_running ? 1 : 0)) : 0) + ' 台')
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, '在线终端'),
						E('div', { 'class': 'zmesh-stat-v' }, String(isEnabled ? (d.total_clients || 0) : 0) + ' 台'),
						(isEnabled && d.total_clients > 0) ? E('div', { 'class': 'zmesh-sub', 'style': 'font-size:11.5px;margin-top:2px;' },
							'5G/MLO ' + sum5gMlo + ' · 2.4G ' + sum2g + ' · 有线 ' + sumWired) : ''
					]),
					(fttr && fttr.hw_ready) ? E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, 'FTTR 光口'),
						E('div', { 'class': 'zmesh-stat-v' },
							fttr.laser_on ?
								((fttr.olt_tx_dbm !== null && fttr.olt_tx_dbm !== undefined ? Number(fttr.olt_tx_dbm).toFixed(1) + ' dBm' : '正常') + ' · ' + (fttr.online_count || 0) + ' ONU') :
								'已关闭')
					]) : ''
				])
			]),

			isEnabled ? (function() {
				var topoSvg = api.renderMeshTopologySvg(nodes, function(n) { self.showNodeDetailModal(n, container, nodes); });
				var topoWrap = E('div', { 'class': 'zmesh-topo-wrap' }, [ topoSvg ]);
				var topoToggleBtn = E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-topo-toggle',
					'style': 'display:none;',
					'click': function() {
						if (self.topoCustomHeight) {
							self.topoCustomHeight = '';
							self.topoExpanded = false;
						} else {
							self.topoExpanded = !self.topoExpanded;
						}
						self.syncTopoWrapUi(topoWrap, topoSvg, topoToggleBtn, topoWrap.clientWidth || (container ? container.clientWidth : 0));
					}
				}, '展开全图');
				self.syncTopoWrapUi(topoWrap, topoSvg, topoToggleBtn, container ? container.clientWidth : 0);
				return E('div', { 'class': 'zmesh-card' }, [
					E('div', { 'class': 'zmesh-head' }, [
						E('div', {}, [
							E('h3', { 'class': 'zmesh-title' }, '网络拓扑'),
							E('div', { 'class': 'zmesh-sub' }, '展示各节点连接方式与链路速率，点击任意节点可查看网口状态、指示灯与已连接终端')
						]),
						E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
							d.l2_ready ? api.pill('accent', 'IEEE 1905.1 已就绪') : '',
							d.lldp_ready ? api.pill('cyan', 'LLDP 邻居发现') : '',
							d.woe_offload ? api.pill('ok', '硬件加速已启用') : api.pill('warn', '软件转发'),
							topoToggleBtn
						])
					]),
					topoWrap
				]);
			})() : '',

			isEnabled ? self.renderGlobalClientsCard(d, container) : '',

			(isEnabled && neighbors.length) ? E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '已发现的未配对设备'),
						E('div', { 'class': 'zmesh-sub' }, '局域网内检测到但尚未加入 Mesh 的路由器或有线 AP；兼容设备可按键配对接入，或点击“纳入拓扑”作为有线 AP 展示')
					])
				]),
				E('div', { 'class': 'zmesh-table-wrap' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, '厂商'),
							E('th', {}, '发现方式 / 端口'),
							E('th', {}, '设备型号'),
							E('th', {}, 'MAC 地址'),
							E('th', {}, '管理 IP'),
							E('th', {}, '操作')
						])),
						E('tbody', {}, neighbors.map(function(nb) {
							var pLabel = (nb.proto === 'lldp') ? 'LLDP' :
								     (nb.proto === 'rogue-lan' ? 'LAN 口接线冲突' :
								     ((nb.proto === 'l2-generic' || nb.proto === 'wired-dhcp') ? '有线发现' : 'IEEE 1905.1'));
							var pTone = (nb.proto === 'rogue-lan') ? 'err' :
								    ((nb.proto === 'lldp' || nb.proto === 'l2-generic') ? 'cyan' : 'accent');
							var portInfo = (nb.rx_ifname && nb.rx_ifname !== 'br-lan') ? (' · ' + nb.rx_ifname) : '';
							var canAdopt = (nb.proto !== 'rogue-lan' && nb.al_mac && nb.al_mac.indexOf(':') !== -1);
							return E('tr', {}, [
								E('td', {}, api.pill('muted', nb.vendor || 'IEEE-1905')),
								E('td', {}, api.pill(pTone, pLabel + portInfo)),
								E('td', { 'style': 'white-space:normal;min-width:200px;max-width:360px;' }, [
									E('div', { 'style': 'font-weight:600;' }, nb.model || '-'),
									nb.hint ? E('div', { 'style': 'font-size:11px;opacity:.78;margin-top:2px;white-space:normal;word-break:break-word;line-height:1.45;' }, nb.hint) : ''
								]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' }, nb.al_mac || '-'),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' },
									(nb.ip && nb.ip.indexOf('.') !== -1) ?
										E('a', { 'href': 'http://' + nb.ip + '/', 'target': '_blank', 'rel': 'noopener' }, nb.ip) :
										(nb.ip || '-')),
								E('td', {}, canAdopt ? E('button', {
									'type': 'button',
									'class': 'zmesh-btn zmesh-btn-primary',
									'style': 'padding:4px 10px;font-size:12px;',
									'click': function() {
										self.busy = true;
										api.meshAction({
											cmd: 'enroll_ext_ap',
											mac: nb.al_mac,
											vendor: nb.vendor || '',
											model: nb.model || '',
											proto: 'ext-ap'
										}).then(function(res) {
											self.busy = false;
											if (res && res.ok)
												ui.addTimeLimitedNotification(null, E('p', {}, '已将 ' + (nb.model || nb.al_mac) + ' 纳入 ZWRT 跨品牌拓扑'), 3000, 'notice');
											else
												ui.addTimeLimitedNotification(null, E('p', {}, '纳入失败：' + (res && res.error ? res.error : '未知错误')), 4000, 'warning');
											self.refresh(container);
										}).catch(function() { self.busy = false; });
									}
								}, '纳入拓扑') : api.pill('err', '请先改插或切 AP 模式'))
							]);
						}))
					])
				])
			]) : ''
		]);
	},

	refresh: function(container) {
		if (this.busy || (Date.now() - this.topoLastResizeAt) < 1200)
			return Promise.resolve();
		var self = this;
		var seq = ++this.refreshSeq;
		return api.getDashboard().then(function(d) {
			if (seq === self.refreshSeq && !self.busy && (Date.now() - self.topoLastResizeAt) >= 1200)
				self.mountContent(container, d);
		});
	},

	render: function(data) {
		var container = E('div');
		var self = this;
		this.mountContent(container, data);
		poll.add(function() { return self.refresh(container); }, 5);

		if (typeof window !== 'undefined') {
			if (window.__zmeshWpsTick) {
				window.clearInterval(window.__zmeshWpsTick);
				window.__zmeshWpsTick = null;
			}
			window.__zmeshWpsTick = window.setInterval(function() {
				if (!document.body || !document.body.contains(container)) {
					window.clearInterval(window.__zmeshWpsTick);
					window.__zmeshWpsTick = null;
					if (self.topoResizeObserver) {
						self.topoResizeObserver.disconnect();
						self.topoResizeObserver = null;
					}
					return;
				}
				if (self.pairRemainLocal > 0) {
					self.pairRemainLocal--;
					var el = container.querySelector('#zmesh-wps-rem');
					if (el)
						el.textContent = String(self.pairRemainLocal);
				}
			}, 1000);
		}

		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
