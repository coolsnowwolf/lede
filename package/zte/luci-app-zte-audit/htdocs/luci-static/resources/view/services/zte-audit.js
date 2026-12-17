'use strict';
'require view';
'require dom';
'require poll';
'require rpc';
'require uci';
'require fs';
'require ui';

var callAuditStatus = rpc.declare({
	object: 'zte.audit',
	method: 'status',
	expect: { }
});

var callAuditList = rpc.declare({
	object: 'zte.audit',
	method: 'list',
	params: [ 'limit', 'offset', 'mac', 'proto', 'action', 'q' ],
	expect: { }
});

var callAuditClients = rpc.declare({
	object: 'zte.audit',
	method: 'clients',
	expect: { }
});

var callAuditDomains = rpc.declare({
	object: 'zte.audit',
	method: 'domains',
	expect: { }
});

var callAuditClear = rpc.declare({
	object: 'zte.audit',
	method: 'clear',
	expect: { }
});

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ]
});

var SQM_CAT_NAMES = {
	1: '游戏对战',
	2: '实时通话',
	3: '直播互动',
	4: '影音流媒',
	5: '社交通讯',
	6: '网页资讯',
	7: '办公协作',
	8: '云盘同步',
	9: '高速下载',
	10: '代理隧道',
	11: 'P2P传输',
	12: '系统控制'
};

function fmtTime(ts) {
	if (!ts)
		return '-';
	var d = new Date(Number(ts) * 1000);
	var pad = function(n) { return n < 10 ? '0' + n : '' + n; };
	return pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' +
	       pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
}

function fmtNum(n) {
	return Number(n || 0).toLocaleString();
}

function clampInt(val, min, max, def) {
	var n = Number(val);
	if (!Number.isFinite(n) || String(val).trim() === '')
		return def;
	n = Math.round(n);
	if (n < min) return min;
	if (n > max) return max;
	return n;
}

function protoBadgeClass(proto) {
	if (!proto)
		return 'zaudit-badge zaudit-b-l4';
	if (proto.indexOf('QUIC') === 0)
		return 'zaudit-badge zaudit-b-quic';
	if (proto === 'TLS')
		return 'zaudit-badge zaudit-b-tls';
	if (proto === 'HTTP')
		return 'zaudit-badge zaudit-b-http';
	if (proto === 'DNS')
		return 'zaudit-badge zaudit-b-dns';
	return 'zaudit-badge zaudit-b-l4';
}

function dnsQtypeLabel(qtype) {
	var m = { 1: 'A', 28: 'AAAA', 65: 'HTTPS', 64: 'SVCB', 5: 'CNAME', 15: 'MX', 16: 'TXT', 33: 'SRV' };
	return m[qtype] || (qtype ? 'TYPE' + qtype : '');
}

function resolveAuditSection(createIfMissing) {
	if (uci.get('zte_audit', 'global'))
		return 'global';
	var secs = uci.sections('zte_audit', 'audit');
	if (secs && secs.length && secs[0]['.name'])
		return secs[0]['.name'];
	if (createIfMissing) {
		uci.add('zte_audit', 'audit', 'global');
		return 'global';
	}
	return 'global';
}

return view.extend({
	activeTab: 'stream',
	filterMac: '',
	filterProto: '',
	filterAction: '',
	filterQuery: '',
	autoRefresh: true,
	lastData: null,
	appMap: null,
	_reqGen: 0,
	_inFlight: false,
	_saving: false,

	parseSqmApps: function(raw) {
		var map = {};
		if (!raw || typeof raw !== 'object')
			return map;
		var list = Array.isArray(raw.apps) ? raw.apps : (Array.isArray(raw) ? raw : null);
		if (list) {
			list.forEach(function(it) {
				if (it && it.id && it.name)
					map[Number(it.id)] = String(it.name);
			});
		} else {
			Object.keys(raw).forEach(function(k) {
				var id = Number(k);
				if (id > 0 && typeof raw[k] === 'string')
					map[id] = raw[k];
				else if (id > 0 && raw[k] && raw[k].name)
					map[id] = String(raw[k].name);
			});
		}
		return map;
	},

	lookupAppBadge: function(appId, catId) {
		var aid = Number(appId || 0);
		var cid = Number(catId || 0);
		if (aid > 0 && this.appMap && this.appMap[aid])
			return this.appMap[aid];
		if (cid > 0 && SQM_CAT_NAMES[cid])
			return SQM_CAT_NAMES[cid];
		return '';
	},

	load: function() {
		if (!document.getElementById('zaudit-css')) {
			var link = document.createElement('link');
			link.id = 'zaudit-css';
			link.rel = 'stylesheet';
			link.href = L.resource('zte-audit/zte-audit.css') + '?v=1.0.0-r4';
			document.head.appendChild(link);
		}
		return Promise.all([
			uci.load('zte_audit'),
			L.resolveDefault(callAuditStatus(), { running: 0, enabled: 0 }),
			L.resolveDefault(fs.read_direct('/tmp/run/sqm-npu-apps.json', 'json'), null)
		]).then(L.bind(function(res) {
			var st = res[1] || { running: 0, enabled: 0 };
			this.appMap = this.parseSqmApps(res[2]);
			if (!st.running) {
				return {
					status: st,
					list: { records: [], total_matched: 0 },
					clients: { clients: [] },
					domains: { domains: [] }
				};
			}
			return Promise.all([
				L.resolveDefault(callAuditList(150, 0, this.filterMac, this.filterProto, this.filterAction, this.filterQuery), { records: [] }),
				L.resolveDefault(callAuditClients(), { clients: [] }),
				L.resolveDefault(callAuditDomains(), { domains: [] })
			]).then(function(sub) {
				return {
					status: st,
					list: sub[0] || { records: [] },
					clients: sub[1] || { clients: [] },
					domains: sub[2] || { domains: [] }
				};
			});
		}, this));
	},

	fetchLive: function() {
		return L.resolveDefault(callAuditStatus(), { running: 0, enabled: 0 }).then(L.bind(function(st) {
			if (!st || !st.running) {
				return {
					status: st || { running: 0, enabled: 0 },
					list: { records: [], total_matched: 0 },
					clients: { clients: [] },
					domains: { domains: [] }
				};
			}
			return Promise.all([
				L.resolveDefault(callAuditList(150, 0, this.filterMac, this.filterProto, this.filterAction, this.filterQuery), { records: [] }),
				L.resolveDefault(callAuditClients(), { clients: [] }),
				L.resolveDefault(callAuditDomains(), { domains: [] })
			]).then(function(sub) {
				return {
					status: st,
					list: sub[0] || { records: [] },
					clients: sub[1] || { clients: [] },
					domains: sub[2] || { domains: [] }
				};
			});
		}, this));
	},

	waitAuditState: function(wantEnabled, triesLeft) {
		var self = this;
		return L.resolveDefault(callAuditStatus(), { running: 0, enabled: 0 }).then(function(st) {
			var isUp = !!(st && st.running && st.enabled);
			if (isUp === wantEnabled || triesLeft <= 0)
				return;
			return new Promise(function(resolve) {
				window.setTimeout(resolve, 150);
			}).then(function() {
				return self.waitAuditState(wantEnabled, triesLeft - 1);
			});
		});
	},

	saveSettings: function(formValues) {
		var self = this;
		var sid = resolveAuditSection(true);
		var wantEn = !!formValues.enabled;
		var qpps = clampInt(formValues.quic_budget_pps, 100, 20000, 2000);
		var dedup = clampInt(formValues.dedup_window_sec, 0, 120, 10);
		var maxr = clampInt(formValues.max_records, 128, 4096, 2048);

		this._saving = true;
		uci.set('zte_audit', sid, 'enabled', wantEn ? '1' : '0');
		uci.set('zte_audit', sid, 'quic_decrypt', formValues.quic_decrypt ? '1' : '0');
		uci.set('zte_audit', sid, 'log_dns', formValues.log_dns ? '1' : '0');
		uci.set('zte_audit', sid, 'log_l4', formValues.log_l4 ? '1' : '0');
		uci.set('zte_audit', sid, 'persist', formValues.persist ? '1' : '0');
		uci.set('zte_audit', sid, 'quic_budget_pps', String(qpps));
		uci.set('zte_audit', sid, 'dedup_window_sec', String(dedup));
		uci.set('zte_audit', sid, 'max_records', String(maxr));

		return uci.save()
			.then(function() {
				/* Direct commit avoids uci.apply() 90s rollback race (Issues #14/#40) */
				return callUciCommit('zte_audit');
			})
			.then(function() {
				uci.unload('zte_audit');
				return uci.load('zte_audit');
			})
			.then(function() {
				return fs.exec('/etc/init.d/zte-audit', [ 'reload' ]);
			})
			.then(function() {
				return self.waitAuditState(wantEn, 6);
			})
			.then(function() {
				self._saving = false;
				ui.addTimeLimitedNotification(null, E('p', 'NPU 行为审计配置已生效。'), 3000, 'notice');
				return self.refreshView(true);
			})
			.catch(function(err) {
				self._saving = false;
				ui.addNotification(null, E('p', '保存配置失败: ' + (err && err.message ? err.message : err)), 'danger');
			});
	},

	exportCsv: function() {
		var self = this;
		var recs = (this.lastData && this.lastData.list && this.lastData.list.records) || [];
		if (!recs.length) {
			ui.addTimeLimitedNotification(null, E('p', '当前无审计记录可导出。'), 2500, 'notice');
			return;
		}
		var lines = [ 'Time,Hits,ClientName,MAC,LAN_IP,LAN_Port,Proto,Action,AppOrCategory,Host,Extra,Peer_IP,Peer_Port,Flags' ];
		recs.forEach(function(r) {
			var flags = [];
			if (r.ech) flags.push('ECH');
			if (r.quic_v2) flags.push('QUICv2');
			if (r.pq_2pkt) flags.push('PQ-2PKT');
			if (r.hw_hash) flags.push('NPU-HASH');
			var esc = function(s) {
				var v = String(s == null ? '' : s);
				if (/^[=+\-@]/.test(v))
					v = '\'' + v;
				return '"' + v.replace(/"/g, '""') + '"';
			};
			lines.push([
				esc(fmtTime(r.ts)),
				r.hits || 1,
				esc(r.hostname || ''),
				esc(r.mac && r.mac !== '-' ? r.mac : ''),
				esc(r.lan_ip || ''),
				r.lan_port || 0,
				esc(r.proto || ''),
				esc(r.action || ''),
				esc(self.lookupAppBadge(r.app_id, r.cat_id)),
				esc(r.host || ''),
				esc(r.extra || ''),
				esc(r.peer_ip || ''),
				r.peer_port || 0,
				esc(flags.join('|'))
			].join(','));
		});
		var blob = new Blob([ '\ufeff' + lines.join('\r\n') ], { type: 'text/csv;charset=utf-8' });
		var objUrl = URL.createObjectURL(blob);
		var a = document.createElement('a');
		a.href = objUrl;
		a.download = 'zte-npu-audit-' + Math.floor(Date.now() / 1000) + '.csv';
		document.body.appendChild(a);
		a.click();
		document.body.removeChild(a);
		window.setTimeout(function() { URL.revokeObjectURL(objUrl); }, 1000);
	},

	renderStreamTab: function(data) {
		var self = this;
		var recs = (data.list && data.list.records) || [];
		var clients = (data.clients && data.clients.clients) || [];

		var macSelect = E('select', {
			change: function(ev) {
				self.filterMac = ev.target.value;
				self.refreshView(true);
			}
		}, [ E('option', { value: '' }, '全部终端 (' + clients.length + ')') ].concat(
			clients.map(function(c) {
				var label = (c.hostname ? c.hostname + ' (' + c.last_ip + ')' : c.last_ip + ' [' + c.mac + ']');
				return E('option', {
					value: c.mac,
					selected: self.filterMac === c.mac ? 'selected' : null
				}, label);
			})
		));

		var protoSelect = E('select', {
			change: function(ev) {
				self.filterProto = ev.target.value;
				self.refreshView(true);
			}
		}, [
			[ '', '全部协议' ],
			[ 'QUIC', 'QUIC v1/v2 (HTTP/3)' ],
			[ 'TLS', 'TLS 1.2/1.3 (HTTPS)' ],
			[ 'HTTP', 'HTTP 明文' ],
			[ 'DNS', 'DNS 域名查询' ],
			[ 'L4', '其他 L4 连接' ]
		].map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterProto === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var actSelect = E('select', {
			change: function(ev) {
				self.filterAction = ev.target.value;
				self.refreshView(true);
			}
		}, [
			[ '', '全部动作' ],
			[ 'ALLOW', '已放行 (NPU 卸载)' ],
			[ 'SQM_BLOCK', 'SQM 策略阻断' ]
		].map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterAction === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var searchInput = E('input', {
			type: 'text',
			placeholder: '搜索域名 / IP / 终端名 / MAC...',
			value: this.filterQuery,
			keydown: function(ev) {
				if (ev.key === 'Enter') {
					self.filterQuery = ev.target.value.trim();
					self.refreshView(true);
				}
			}
		});

		var toolbar = E('div', { 'class': 'zaudit-toolbar' }, [
			macSelect,
			protoSelect,
			actSelect,
			searchInput,
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-action',
				click: function() {
					self.filterQuery = searchInput.value.trim();
					self.refreshView(true);
				}
			}, '筛选'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button',
				click: function() {
					self.filterMac = '';
					self.filterProto = '';
					self.filterAction = '';
					self.filterQuery = '';
					self.refreshView(true);
				}
			}, '重置'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button',
				click: L.bind(this.exportCsv, this)
			}, '导出 CSV'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-remove',
				click: function() {
					ui.showModal('确认清空行为审计记录', [
						E('p', {}, '确认清空当前内存与快照中的全部 NPU 行为审计记录吗？此操作不可撤销。'),
						E('div', { 'class': 'button-row' }, [
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-neutral',
								'click': ui.hideModal
							}, '取消'),
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-negative',
								'click': function() {
									ui.hideModal();
									L.resolveDefault(callAuditClear(), null).then(function() {
										ui.addTimeLimitedNotification(null, E('p', '审计记录已清空。'), 2500, 'notice');
										self.refreshView(true);
									});
								}
							}, '确认清空')
						])
					], 'cbi-modal');
				}
			}, '清空记录')
		]);

		var rows = recs.length ? recs.map(function(r) {
			var tags = [ E('span', { 'class': protoBadgeClass(r.proto) }, r.proto || r.l4) ];
			var appBadge = self.lookupAppBadge(r.app_id, r.cat_id);
			if (r.action === 'SQM_BLOCK')
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-blk' }, 'SQM 阻断'));
			if (appBadge)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, appBadge));
			if (r.ech)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, 'ECH'));
			if (r.pq_2pkt)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, 'PQ-2包'));
			if (r.proto === 'DNS' && r.aux)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-l4' }, dnsQtypeLabel(r.aux)));

			var targetText = r.host || (r.peer_ip + ':' + r.peer_port);
			var extraText = r.extra ? (' (' + r.extra + ')') : '';
			var clientLabel = r.hostname ? (r.hostname + ' · ' + r.lan_ip) : r.lan_ip;

			return E('tr', {}, [
				E('td', {}, fmtTime(r.ts)),
				E('td', {}, [
					E('div', {
						'class': r.mac && r.mac !== '-' ? 'zaudit-link' : '',
						click: function() {
							if (r.mac && r.mac !== '-') {
								self.filterMac = r.mac;
								self.refreshView(true);
							}
						}
					}, clientLabel),
					E('div', { style: 'font-size:11px;opacity:0.65;' }, r.mac || '-')
				]),
				E('td', {}, E('div', { 'class': 'zaudit-badges' }, tags)),
				E('td', { 'class': 'host-col' }, targetText + extraText),
				E('td', {}, r.peer_ip + ':' + r.peer_port),
				E('td', { 'class': 'num-col' }, r.hits > 1 ? ('×' + r.hits) : '1')
			]);
		}) : [
			E('tr', {}, [
				E('td', { colspan: 6, 'class': 'zaudit-empty' },
				  data.status.running ? '暂无匹配的连接行为记录（新连接建立首包时实时捕获）。' : 'NPU 行为审计当前处于关闭待机状态。')
			])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			toolbar,
			E('div', { style: 'margin-top:10px;' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', {}, '最近时间'),
							E('th', {}, '局域网终端'),
							E('th', {}, '协议 / 特征'),
							E('th', {}, '访问域名 / SNI / URI'),
							E('th', {}, '远端地址'),
							E('th', { 'class': 'num-col' }, '聚合次数')
						])
					]),
					E('tbody', {}, rows)
				])
			])
		]);
	},

	renderClientsTab: function(data) {
		var self = this;
		var list = (data.clients && data.clients.clients) || [];
		var rows = list.length ? list.map(function(c) {
			return E('tr', {}, [
				E('td', {}, [
					E('span', {
						'class': 'zaudit-link',
						click: function() {
							self.filterMac = c.mac;
							self.activeTab = 'stream';
							self.refreshView(true);
						}
					}, c.hostname || c.last_ip),
					E('div', { style: 'font-size:11px;opacity:0.68;' }, c.mac + ' · ' + c.last_ip)
				]),
				E('td', { 'class': 'num-col' }, fmtNum(c.total_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.quic_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.web_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.dns_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.block_hits)),
				E('td', { 'class': 'host-col' }, c.top_host || '-'),
				E('td', {}, fmtTime(c.last_ts))
			]);
		}) : [
			E('tr', {}, [ E('td', { colspan: 8, 'class': 'zaudit-empty' }, '暂无活跃终端审计画像。') ])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			E('table', { 'class': 'zaudit-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, '终端 (点击查看明细)'),
						E('th', { 'class': 'num-col' }, '总行为数'),
						E('th', { 'class': 'num-col' }, 'QUIC (HTTP/3)'),
						E('th', { 'class': 'num-col' }, 'TLS / HTTP'),
						E('th', { 'class': 'num-col' }, 'DNS 查询'),
						E('th', { 'class': 'num-col' }, 'SQM 阻断'),
						E('th', {}, '最近访问域名'),
						E('th', {}, '最后活跃')
					])
				]),
				E('tbody', {}, rows)
			])
		]);
	},

	renderDomainsTab: function(data) {
		var self = this;
		var list = (data.domains && data.domains.domains) || [];
		var rows = list.length ? list.map(function(d, idx) {
			return E('tr', {}, [
				E('td', { 'class': 'num-col' }, String(idx + 1)),
				E('td', { 'class': 'host-col' }, [
					E('span', {
						'class': 'zaudit-link',
						click: function() {
							self.filterQuery = d.host;
							self.activeTab = 'stream';
							self.refreshView(true);
						}
					}, d.host)
				]),
				E('td', { 'class': 'num-col' }, fmtNum(d.hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.quic_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.tls_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.dns_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.block_hits)),
				E('td', {}, fmtTime(d.last_ts))
			]);
		}) : [
			E('tr', {}, [ E('td', { colspan: 8, 'class': 'zaudit-empty' }, '暂无域名统计数据。') ])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			E('table', { 'class': 'zaudit-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', { 'class': 'num-col' }, '#'),
						E('th', {}, '域名 / SNI'),
						E('th', { 'class': 'num-col' }, '总命中'),
						E('th', { 'class': 'num-col' }, 'QUIC v1/v2'),
						E('th', { 'class': 'num-col' }, 'TLS / HTTP'),
						E('th', { 'class': 'num-col' }, 'DNS'),
						E('th', { 'class': 'num-col' }, '阻断'),
						E('th', {}, '最近访问')
					])
				]),
				E('tbody', {}, rows)
			])
		]);
	},

	renderSettingsTab: function() {
		var self = this;
		var sid = resolveAuditSection(false);
		var en = uci.get('zte_audit', sid, 'enabled') === '1';
		var qdec = uci.get('zte_audit', sid, 'quic_decrypt') !== '0';
		var ldns = uci.get('zte_audit', sid, 'log_dns') !== '0';
		var ll4 = uci.get('zte_audit', sid, 'log_l4') === '1';
		var pers = uci.get('zte_audit', sid, 'persist') === '1';
		var qpps = uci.get('zte_audit', sid, 'quic_budget_pps') || '2000';
		var dedupRaw = uci.get('zte_audit', sid, 'dedup_window_sec');
		var dedup = (dedupRaw != null && dedupRaw !== '') ? dedupRaw : '10';
		var maxr = uci.get('zte_audit', sid, 'max_records') || '2048';

		var cbEn = E('input', { type: 'checkbox', checked: en ? 'checked' : null });
		var cbQuic = E('input', { type: 'checkbox', checked: qdec ? 'checked' : null });
		var cbDns = E('input', { type: 'checkbox', checked: ldns ? 'checked' : null });
		var cbL4 = E('input', { type: 'checkbox', checked: ll4 ? 'checked' : null });
		var cbPers = E('input', { type: 'checkbox', checked: pers ? 'checked' : null });
		var inQpps = E('input', { type: 'number', min: '100', max: '20000', value: qpps, style: 'width:100px;' });
		var inDedup = E('input', { type: 'number', min: '0', max: '120', value: dedup, style: 'width:90px;' });
		var inMaxr = E('input', { type: 'number', min: '128', max: '4096', value: maxr, style: 'width:100px;' });

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-form-grid' }, [
				E('label', { 'class': 'zaudit-field' }, [
					E('span', {}, '启用 NPU 协同行为审计 (关闭态 0 内存 / NOP)'),
					cbEn
				]),
				E('label', { 'class': 'zaudit-field' }, [
					E('span', {}, 'ARMv8-CE QUIC v1/v2 首包 SNI 解密并反哺 SQM'),
					cbQuic
				]),
				E('label', { 'class': 'zaudit-field' }, [
					E('span', {}, '记录局域网、透明劫持与转发 DNS 域名查询'),
					cbDns
				]),
				E('label', { 'class': 'zaudit-field' }, [
					E('span', {}, '记录无域名纯 L4 连接 (游戏 / P2P 等)'),
					cbL4
				]),
				E('label', { 'class': 'zaudit-field' }, [
					E('span', {}, '断电安全持久化快照 (UBIFS <= 96 KiB)'),
					cbPers
				]),
				E('div', { 'class': 'zaudit-field' }, [
					E('span', {}, 'QUIC 解密速率预算 (包/秒)'),
					inQpps
				]),
				E('div', { 'class': 'zaudit-field' }, [
					E('span', {}, '并发连接聚合时间窗 (秒, 0 为不合并)'),
					inDedup
				]),
				E('div', { 'class': 'zaudit-field' }, [
					E('span', {}, '内存保留聚合记录上限'),
					inMaxr
				])
			]),
			E('div', { style: 'margin-top:14px;display:flex;justify-content:flex-end;gap:10px;' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-apply',
					click: function() {
						self.saveSettings({
							enabled: cbEn.checked,
							quic_decrypt: cbQuic.checked,
							log_dns: cbDns.checked,
							log_l4: cbL4.checked,
							persist: cbPers.checked,
							quic_budget_pps: clampInt(inQpps.value, 100, 20000, 2000),
							dedup_window_sec: clampInt(inDedup.value, 0, 120, 10),
							max_records: clampInt(inMaxr.value, 128, 4096, 2048)
						});
					}
				}, '保存并应用')
			])
		]);
	},

	buildDom: function(data) {
		var self = this;
		this.lastData = data;
		var st = data.status || {};
		var running = !!st.running && !!st.enabled;
		var sid = resolveAuditSection(false);
		var uciEnabled = uci.get('zte_audit', sid, 'enabled') === '1';
		var dedupRaw = uci.get('zte_audit', sid, 'dedup_window_sec');

		var banner = E('div', { 'class': 'zaudit-banner' + (running ? '' : ' is-off') }, [
			E('div', {}, [
				E('div', { 'class': 'zaudit-title-row' }, [
					E('span', { 'class': 'zaudit-dot' + (running ? '' : ' off') }),
					E('span', {}, running
						? 'NPU 协同零轮询行为审计运行中 (首包提取 + ZCAM/SE-HASH 硬卸载)'
						: 'NPU 行为审计待机中 (内核 Static Key = NOP · 0 KiB 动态内存)')
				]),
				E('div', { 'class': 'zaudit-sub' }, running
					? ('NPU 硬卸载流表: ZCAM ' + fmtNum(st.hw_zcam_flows) + ' 条 / SE-HASH ' + fmtNum(st.hw_ddr_flows) +
					   ' 条 · RFC 9001/9369 ARMv8-CE 双自检: ' + (st.selftest_ok ? '通过' : '未就绪') +
					   ' · 会话聚合合并: ' + fmtNum(st.dedup_merged) + ' 次')
					: '默认不注册任何 Netfilter 钩子，对吞吐量与现有功能零开销零干扰；点击右侧按钮可一键启用。')
			]),
			E('div', { 'class': 'zaudit-banner-actions' }, [
				E('label', { 'class': 'zaudit-auto-toggle' }, [
					E('input', {
						type: 'checkbox',
						checked: this.autoRefresh ? 'checked' : null,
						change: function(ev) { self.autoRefresh = ev.target.checked; }
					}),
					E('span', {}, '自动刷新')
				]),
				E('button', {
					'type': 'button',
					'class': running ? 'cbi-button cbi-button-reset' : 'cbi-button cbi-button-apply',
					click: function() {
						var nextEn = !(running || uciEnabled);
						self.saveSettings({
							enabled: nextEn,
							quic_decrypt: uci.get('zte_audit', sid, 'quic_decrypt') !== '0',
							log_dns: uci.get('zte_audit', sid, 'log_dns') !== '0',
							log_l4: uci.get('zte_audit', sid, 'log_l4') === '1',
							persist: uci.get('zte_audit', sid, 'persist') === '1',
							quic_budget_pps: clampInt(uci.get('zte_audit', sid, 'quic_budget_pps'), 100, 20000, 2000),
							dedup_window_sec: clampInt((dedupRaw != null && dedupRaw !== '') ? dedupRaw : 10, 0, 120, 10),
							max_records: clampInt(uci.get('zte_audit', sid, 'max_records'), 128, 4096, 2048)
						});
					}
				}, running ? '停用审计 (释放内存)' : '一键启用 NPU 审计')
			])
		]);

		var kpis = E('div', { 'class': 'zaudit-kpis' }, [
			E('div', { 'class': 'zaudit-kpi' }, [
				E('div', { 'class': 'zaudit-kpi-label' }, '捕获连接 / 聚合存档'),
				E('div', { 'class': 'zaudit-kpi-val' }, fmtNum(st.total_events)),
				E('div', { 'class': 'zaudit-kpi-foot' }, '内存保留 ' + fmtNum(st.stored_records) + ' 条')
			]),
			E('div', { 'class': 'zaudit-kpi' }, [
				E('div', { 'class': 'zaudit-kpi-label' }, 'QUIC v1/v2 (HTTP/3)'),
				E('div', { 'class': 'zaudit-kpi-val' }, fmtNum(st.quic_hits)),
				E('div', { 'class': 'zaudit-kpi-foot' }, '后量子 2包拼接 ' + fmtNum(st.pq_2pkt_hits) + ' 次')
			]),
			E('div', { 'class': 'zaudit-kpi' }, [
				E('div', { 'class': 'zaudit-kpi-label' }, 'TLS / HTTP 网站流'),
				E('div', { 'class': 'zaudit-kpi-val' }, fmtNum((st.tls_hits || 0) + (st.http_hits || 0))),
				E('div', { 'class': 'zaudit-kpi-foot' }, 'ECH 加密扩展 ' + fmtNum(st.ech_hits) + ' 次')
			]),
			E('div', { 'class': 'zaudit-kpi' }, [
				E('div', { 'class': 'zaudit-kpi-label' }, 'DNS 查询 / 唯一域名'),
				E('div', { 'class': 'zaudit-kpi-val' }, fmtNum(st.dns_hits)),
				E('div', { 'class': 'zaudit-kpi-foot' }, '识别域名 ' + fmtNum(st.unique_domains) + ' 个')
			]),
			E('div', { 'class': 'zaudit-kpi' }, [
				E('div', { 'class': 'zaudit-kpi-label' }, '活跃终端 / SQM 阻断'),
				E('div', { 'class': 'zaudit-kpi-val' }, fmtNum(st.active_clients) + ' / ' + fmtNum(st.sqm_block_hits)),
				E('div', { 'class': 'zaudit-kpi-foot' }, '环形溢出丢弃 ' + fmtNum(st.dropped_ring))
			])
		]);

		var tabs = E('div', { 'class': 'zaudit-tabs' }, [
			[ 'stream', '实时行为流' ],
			[ 'clients', '终端行为画像' ],
			[ 'domains', '热门域名排行' ],
			[ 'settings', '引擎与 NPU 协同设置' ]
		].map(function(t) {
			return E('button', {
				'type': 'button',
				'class': 'zaudit-tab' + (self.activeTab === t[0] ? ' active' : ''),
				click: function() {
					self.activeTab = t[0];
					self.refreshDomOnly();
				}
			}, t[1]);
		}));

		var body;
		if (this.activeTab === 'clients')
			body = this.renderClientsTab(data);
		else if (this.activeTab === 'domains')
			body = this.renderDomainsTab(data);
		else if (this.activeTab === 'settings')
			body = this.renderSettingsTab();
		else
			body = this.renderStreamTab(data);

		return E('div', { 'class': 'zaudit-root' }, [ banner, kpis, tabs, body ]);
	},

	refreshDomOnly: function() {
		if (!this.rootEl || !this.lastData)
			return;
		dom.content(this.rootEl, Array.from(this.buildDom(this.lastData).childNodes));
	},

	refreshView: function(force) {
		var self = this;
		if (this._inFlight && !force)
			return Promise.resolve();
		var gen = ++this._reqGen;
		this._inFlight = true;
		return this.fetchLive().then(function(data) {
			self._inFlight = false;
			if (gen !== self._reqGen)
				return;
			self.lastData = data;
			if (self.rootEl)
				dom.content(self.rootEl, Array.from(self.buildDom(data).childNodes));
		}).catch(function() {
			self._inFlight = false;
		});
	},

	render: function(data) {
		var self = this;
		this.rootEl = this.buildDom(data);

		poll.add(function() {
			if (!self.autoRefresh || self._saving || self.activeTab === 'settings')
				return Promise.resolve();
			var ae = document.activeElement;
			if (ae && (ae.tagName === 'INPUT' || ae.tagName === 'SELECT'))
				return Promise.resolve();
			return self.refreshView(false);
		}, 5);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, '网络行为审计'),
			this.rootEl
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
