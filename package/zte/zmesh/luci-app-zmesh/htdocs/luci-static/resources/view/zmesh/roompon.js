'use strict';
'require view';
'require dom';
'require form';
'require poll';
'require rpc';
'require uci';
'require ui';

/*
 * Stock ZTE FTTR slaves (G1615 family) registered over RoomPON
 * (zte_oem module of zmeshd). The fibre link of the same unit is in the FTTR overview;
 * both are joined here by serial number.
 *
 * The module routes each query: MF (the slave's mf_mqtt) first, ZSCP
 * (the slave's fttr) for what MF lacks and, per call, when MF fails. Each
 * answer says which channel answered ("via").
 */

/*
 * RoomPON runs in zmeshd (zte_oem module); luci.zmesh passes the calls on
 * (zmesh.mod.call). A call that waits for the slave gets a ticket at once
 * and the answer is fetched until it is in (rpPoll), so neither rpcd nor
 * zmeshd waits: MF (mf_timeout, 6 s) plus the ZSCP fallback (zscp_timeout,
 * 10 s) and the slave's queue fit in RP_WAIT.
 */
var callRpQuery = rpc.declare({ object: 'luci.zmesh', method: 'roompon_query',
	params: [ 'op', 'args' ], expect: { '': {} } });
var callRpCall = rpc.declare({ object: 'luci.zmesh', method: 'roompon_call',
	params: [ 'op', 'args' ], expect: { '': {} }, nobatch: true });
var callRpResult = rpc.declare({ object: 'luci.zmesh', method: 'roompon_result',
	params: [ 'ticket' ], expect: { '': {} }, nobatch: true });
var callRpApply = rpc.declare({ object: 'luci.zmesh', method: 'roompon_apply', expect: { '': {} } });
var callFttr = rpc.declare({ object: 'zte.fttr', method: 'status', expect: { '': {} } });

var RP_WAIT = 40000;

/* status numbers: the ubus status codes */
var RP_ERRORS = {
	1: 'Invalid command', 2: 'Invalid argument', 3: 'Method not found',
	4: 'Not found', 5: 'No data', 6: 'Permission denied', 7: 'Request timed out',
	8: 'Operation not supported', 9: 'Unspecified error'
};

function rpAnswer(res) {
	if (!res || res.status == null)
		throw new Error('zmeshd 无应答');
	if (res.status !== 0) {
		var e = new Error(String((res.data && res.data.error) || res.error ||
			RP_ERRORS[res.status] || ('status ' + res.status)));
		e.status = res.status;
		throw e;
	}
	return res.data || {};
}

function rpPoll(ticket, deadline) {
	return new Promise(function(resolve, reject) {
		function step() {
			callRpResult(ticket).then(function(r) {
				if (r && r.pending) {
					if (Date.now() > deadline)
						return reject(new Error(RP_ERRORS[7]));
					return window.setTimeout(step, 300);
				}
				try {
					resolve(rpAnswer(r));
				}
				catch (e) {
					reject(e);
				}
			}, reject);
		}
		step();
	});
}

function rpCall(op, args) {
	return callRpCall(op, args || {}).then(function(r) {
		if (r && r.ticket)
			return rpPoll(r.ticket, Date.now() + RP_WAIT);
		return rpAnswer(r);
	});
}

function callStatus() {
	return callRpQuery('status', {}).then(rpAnswer);
}

function callList() {
	return callRpQuery('list', {}).then(rpAnswer).then(function(d) {
		return Array.isArray(d.slaves) ? d.slaves : [];
	});
}

function callInfo(mac) {
	return callRpQuery('info', { mac: mac }).then(rpAnswer);
}

function slaveCall(method, params) {
	return function() {
		var a = {};
		for (var i = 0; i < params.length; i++)
			if (arguments[i] !== undefined)
				a[params[i]] = arguments[i];
		return rpCall(method, a);
	};
}

function query(method) {
	return slaveCall(method, [ 'mac' ]);
}

var callSfuInfo = query('sfu_info');
var callPonInfo = query('pon_info');
var callClients = query('clients');
var callExtClients = query('ext_clients');
var callLanInfo = query('lan_info');
var callWifi = query('wifi');
var callResync = query('resync');
var callForget = query('forget');
var callRadio = slaveCall('radio', [ 'mac', 'radio' ]);
var callNeighbor = slaveCall('neighbor', [ 'mac', 'radio' ]);
var callPerf = slaveCall('perf', [ 'mac', 'field' ]);
var callReboot = slaveCall('reboot', [ 'mac', 'confirm' ]);
var callSetRadio = slaveCall('set_radio', [ 'mac', 'params', 'confirm' ]);
var callUpgrade = slaveCall('upgrade', [ 'mac', 'path', 'autoreboot', 'confirm' ]);
var callWanled = slaveCall('wanled', [ 'mac', 'state' ]);

/* SET_FU_RADIO_INFO FrequencyWidth values (G1615 mf_mqtt handler 0x24120) */
var WIDTHS_24 = [ '20M', '40M', 'Auto20M40M' ];
var WIDTHS_5 = WIDTHS_24.concat([ '80M', 'Auto20M40M80M', '160M', 'Auto20M40M80M160M' ]);

/* Find the first value under one of keys, depth first. */
function findKey(o, keys, depth) {
	if (!o || typeof(o) !== 'object' || (depth || 0) > 6)
		return null;
	for (var i = 0; i < keys.length; i++)
		if (o[keys[i]] != null)
			return o[keys[i]];
	for (var k in o) {
		var r = findKey(o[k], keys, (depth || 0) + 1);
		if (r != null)
			return r;
	}
	return null;
}

var FW_PATH = '/tmp/zmesh_roompon_fw.bin';

/*
 * Text from a slave or its answers. E() with a string third argument sets
 * innerHTML; strings inside an array become text nodes. Every value that
 * came over RoomPON (unauthenticated TCP 23003) goes through this.
 */
function txt(v) {
	return [ String(v) ];
}

function fmtAge(s) {
	s = +s || 0;
	if (s < 60) return s + ' 秒';
	if (s < 3600) return Math.floor(s / 60) + ' 分';
	if (s < 86400) return Math.floor(s / 3600) + ' 小时 ' + Math.floor((s % 3600) / 60) + ' 分';
	return Math.floor(s / 86400) + ' 天 ' + Math.floor((s % 86400) / 3600) + ' 小时';
}

function fmtTime(t) {
	return t ? new Date(t * 1000).toLocaleString() : '-';
}

function badge(state, yes, no, unknown) {
	var bg = state === true ? '#2e7d32' : state === false ? '#9e9e9e' : '#f9a825';
	return E('span', {
		'style': 'display:inline-block;padding:0 .5em;border-radius:3px;color:#fff;background:' + bg
	}, state === true ? yes : state === false ? no : unknown);
}

var UPLINK_REASONS = { TRANSMIT_OPTICAL_POWER: '发光功率', RECEIVE_OPTICAL_POWER: '收光功率' };

/* One event-30 AP_UPLINK_PON_EXCEPTION entry: { reason, power, threshold, time, count }. */
function uplinkRow(u) {
	u = u || {};
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td left', 'style': 'width:30%' },
			txt(UPLINK_REASONS[u.reason] || u.reason || '-')),
		E('td', { 'class': 'td left' }, txt((u.power ? u.power + ' dBm' : '-') +
			' · 告警范围 ' + (u.threshold || '-') + ' dBm · ' + fmtTime(u.time) +
			(u.count > 1 ? ' · 共 ' + u.count + ' 次' : '')))
	]);
}

/* the long messages of the module (perf) are translated in zmesh.po */
function errText(err) {
	if (err && err.message)
		return _(err.message);
	return String(err);
}

function preJson(obj) {
	return E('pre', { 'style': 'max-height:28em;overflow:auto;white-space:pre-wrap;font-size:90%' },
		txt(JSON.stringify(obj, null, 2)));
}

function viaText(via) {
	return via === 'mf' ? 'MF' : via === 'zscp' ? 'ZSCP' : via || '-';
}

/* Channels the slave lists in its REPORT_CAP. */
function channels(s) {
	var c = [];
	if (s.mf) c.push('MF');
	if (s.zscp) c.push('ZSCP');
	return c.length ? c.join(' + ') : '无';
}

function closeBtn() {
	return E('div', { 'class': 'right' }, [
		E('button', { 'class': 'btn', 'click': ui.hideModal }, '关闭')
	]);
}

return view.extend({
	load: function() {
		return Promise.all([ this.loadLive(), uci.load('zmesh') ]).then(function(res) {
			/* a config from before RoomPON has no section for the form */
			if (!uci.get('zmesh', 'roompon'))
				uci.add('zmesh', 'roompon', 'roompon');
			return res[0];
		});
	},

	loadLive: function() {
		return Promise.all([
			L.resolveDefault(callStatus(), {}),
			L.resolveDefault(callList(), []),
			L.resolveDefault(callFttr(), {})
		]);
	},

	onuBySn: function(fttr, sn) {
		var onus = (fttr && fttr.onus) || [];
		if (!sn)
			return null;
		sn = String(sn).toUpperCase();
		for (var i = 0; i < onus.length; i++)
			if (String(onus[i].sn || '').toUpperCase() === sn)
				return onus[i];
		return null;
	},

	resultBody: function(res) {
		var parts = [];
		if (res && res.via)
			parts.push(E('p', {}, txt('应答通道：' + viaText(res.via) +
				(res.mf ? '（MF 失败：' + (res.mf.error || '') + '，已改用 ZSCP）' : ''))));
		if (res && res.ok === false && res.response)
			parts.push(E('p', {}, txt('从光猫返回失败：' + (res.error || ''))));
		else if (res && res.ok === false)
			parts.push(E('p', {}, txt('从光猫未应答：' + (res.error ? _(res.error) : '未知错误') +
				(res.maybe_done ? '（指令可能已执行）' : ''))));
		if (res && res.partial)
			parts.push(E('p', {}, '注意：MF 只返回了部分终端列表。'));
		if (res && res.mf_partial)
			parts.push(E('p', {}, txt('注意：MF 只返回了部分终端列表（' +
				(Array.isArray(res.mf_partial_list) ? res.mf_partial_list.length + ' 个' : '数量未知') +
				'），已改用 ZSCP 查询。')));
		if (res && res.response)
			parts.push(preJson(res.response));
		else if (!res || res.ok !== false)
			parts.push(preJson(res));
		if (res && res.mf_partial_list)
			parts.push(E('details', {}, [ E('summary', {}, 'MF 返回的部分终端列表'),
				preJson(res.mf_partial_list) ]));
		if (res && res.mf)
			parts.push(E('details', {}, [ E('summary', {}, 'MF 的应答'), preJson(res.mf) ]));
		return parts;
	},

	confirmModal: function(title, msg) {
		return new Promise(function(resolve) {
			var settled = false;
			var finish = function(ok) {
				if (settled)
					return;
				settled = true;
				ui.hideModal();
				resolve(ok);
			};
			ui.showModal([ txt(title) ], [
				E('p', {}, txt(msg)),
				E('div', { 'class': 'right' }, [
					E('button', { 'class': 'btn', 'click': function() { finish(false); } }, '取消'), ' ',
					E('button', { 'class': 'btn cbi-button-action', 'click': function() { finish(true); } }, '确认')
				])
			], 'cbi-modal');
		});
	},

	showResult: function(title, promise) {
		var self = this;
		ui.showModal([ txt(title) ], [ E('p', { 'class': 'spinning' }, '正在向从光猫查询…') ]);
		return promise.then(function(res) {
			var body = Array.isArray(res) ?
				res.reduce(function(a, r) { return a.concat(self.resultBody(r)); }, []) :
				self.resultBody(res);
			ui.showModal([ txt(title) ], body.concat([ closeBtn() ]));
		}).catch(function(err) {
			ui.showModal([ txt(title) ], [ E('p', {}, txt('调用失败：' + errText(err))), closeBtn() ]);
		});
	},

	openDetails: function(s, st) {
		var self = this;
		var mac = s.mac;
		ui.showModal([ txt('从光猫 ' + mac) ], [ E('p', { 'class': 'spinning' }, '正在读取…') ]);
		callInfo(mac).then(function(info) {
			var report = info.report || {};
			var rows = [
				[ '型号', report.DeviceType || '-' ],
				[ '厂商', report.Manufacturer || '-' ],
				[ '序列号', report.SN || '-' ],
				[ '硬件版本', report.HardwareVersion || '-' ],
				[ '软件版本', report.SoftwareVersion || '-' ],
				[ '上行类型', report.UpLinkType || '-' ],
				[ '端口', report.SupportedUniPorts || '-' ],
				[ 'LAN 地址', info.ip || '-' ],
				[ '区域码', info.region_code != null ? String(info.region_code) : '-' ],
				[ '管理通道', channels(info) + '（MF 优先，失败时改用 ZSCP）' ]
			];
			var sfu = info.sfu_info || null;
			if (sfu) {
				rows.push([ 'CPU', (sfu.CpuPercent || '-') + ' %' ]);
				rows.push([ '内存', (sfu.MemPercent || '-') + ' %' ]);
			}
			var stations = info.stations || {};
			var staRows = Object.keys(stations).map(function(k) {
				var sta = stations[k];
				return E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td' }, txt(k)),
					E('td', { 'class': 'td' }, txt(sta.Interface || '-')),
					E('td', { 'class': 'td' }, txt(sta.PowerLevel ? sta.PowerLevel + ' dBm' : '-')),
					E('td', { 'class': 'td' }, txt((sta.downLinkNegotiationRate || '-') + ' / ' +
						(sta.upLinkNegotiationRate || '-')))
				]);
			});
			var active = info.alarms_active || [];
			var uplinkPon = info.uplink_pon || {};
			var uplinkKeys = Object.keys(uplinkPon);
			var history = (info.alarms || []).slice(-10).reverse();
			var perf = info.perf || {};
			var perfKeys = Object.keys(perf);
			var upg = info.upgrade || null;
			var UPG_STATES = { started: '已下发，等待结果', done: '完成', failed: '失败',
				'no result': '未收到结果', report: '从光猫上报' };

			var btn = function(label, fn, disabled, title) {
				return E('button', { 'class': 'btn cbi-button', 'click': fn,
					'disabled': disabled ? 'disabled' : null, 'title': title || null }, label);
			};
			var any = info.registered && (info.mf || info.zscp);
			var noZscp = !info.zscp ? '该从光猫未声明 ZSCP（event 17）' : null;
			var perfField = E('input', { 'class': 'cbi-input-text', 'type': 'number', 'min': 1,
				'max': 255, 'style': 'width:5em', 'value': '19' });

			ui.showModal([ txt('从光猫 ' + mac) ], [
				E('table', { 'class': 'table' }, rows.map(function(r) {
					return E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'style': 'width:30%' }, r[0]),
						E('td', { 'class': 'td left' }, txt(r[1]))
					]);
				})),
				E('h4', {}, '已上报的终端（' + staRows.length + '）'),
				staRows.length ? E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr table-titles' }, [
						E('th', { 'class': 'th' }, 'MAC'),
						E('th', { 'class': 'th' }, '接口'),
						E('th', { 'class': 'th' }, '信号'),
						E('th', { 'class': 'th' }, '协商速率 下/上 (Mbps)')
					])
				].concat(staRows)) : E('p', {}, '无'),
				E('h4', {}, '当前告警（ZSCP，' + active.length + '）'),
				active.length ? E('table', { 'class': 'table' }, active.map(function(a) {
					return E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'style': 'width:30%' }, txt(a.eventName || '-')),
						E('td', { 'class': 'td left' }, txt(JSON.stringify(a.parameters || {})))
					]);
				})) : E('p', {}, '无'),
				uplinkKeys.length ? E('h4', {}, '上行光口异常（最近一次）') : '',
				uplinkKeys.length ? E('p', {}, [
					'原厂从光猫只上报、不发恢复，这里仅供参考；阈值是告警阈值范围。 ',
					btn('查询当前光功率', function() { self.showResult('上行光路', callPonInfo(mac)); },
						!any, null)
				]) : '',
				uplinkKeys.length ? E('table', { 'class': 'table' }, uplinkKeys.map(function(k) {
					return uplinkRow(uplinkPon[k]);
				})) : '',
				history.length ? E('details', {}, [
					E('summary', {}, '告警记录（MF 与 ZSCP，最近 ' + history.length + ' 条）'),
					E('table', { 'class': 'table' }, history.map(function(a) {
						return E('tr', { 'class': 'tr' }, [
							E('td', { 'class': 'td left', 'style': 'width:30%' }, fmtTime(a.time) +
								' · ' + (a.event === 12 ? 'ZSCP' : 'MF')),
							E('td', { 'class': 'td left' }, txt(a.eventName || '')),
							E('td', { 'class': 'td left' }, preJson(a))
						]);
					}))
				]) : '',
				upg ? E('h4', {}, '升级记录') : '',
				upg ? E('table', { 'class': 'table' }, [
					[ '状态', UPG_STATES[upg.state] || upg.state || '-' ],
					[ '时间', fmtTime(upg.time) ],
					[ '结果', upg.result != null || upg.status != null ?
						'Result ' + (upg.result != null ? upg.result : '-') +
						' · Status ' + (upg.status != null ? upg.status : '-') : '-' ],
					[ '信息', upg.message || upg.error || '-' ]
				].map(function(r) {
					return E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'style': 'width:30%' }, r[0]),
						E('td', { 'class': 'td left' }, txt(r[1]))
					]);
				})) : '',
				E('h4', {}, '性能数据（ZSCP event 44）'),
				perfKeys.length ? E('table', { 'class': 'table' }, perfKeys.map(function(k) {
					var p = perf[k];
					return E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'style': 'width:30%' }, txt('字段 ' + k + ' · ' + fmtTime(p.time))),
						E('td', { 'class': 'td left', 'style': 'word-break:break-all' },
							txt((p.len || 0) + ' 字节（protobuf，未解码）：' + (p.gpb_hex || '')))
					]);
				})) : E('p', {}, '尚未收到。'),
				E('div', {}, [
					'字段 ', perfField, ' ',
					btn('读取', function() {
						self.showResult('性能数据', callPerf(mac, +perfField.value));
					}, !info.registered, null)
				]),
				E('p', {}, '调试用。G1615 只应答字段 6、7、9、18、19、20、23、24、33。' +
					'默认不可用：需在 zmesh.roompon 的 master_cap 列表中写全默认事件并加上 44，再让从光猫重新登记（重启从光猫）。'),
				E('h4', {}, '实时查询'),
				E('div', {}, any ? [
					btn('设备信息', function() { self.showResult('设备信息', callSfuInfo(mac)); }), ' ',
					btn('上行光路', function() { self.showResult('上行光路', callPonInfo(mac)); }), ' ',
					btn('终端列表', function() { self.showResult('终端列表', callClients(mac)); }), ' ',
					btn('终端详情', function() { self.showResult('终端详情（ZSCP）', callExtClients(mac)); },
						!info.zscp, noZscp), ' ',
					btn('LAN 口', function() { self.showResult('LAN 口（ZSCP）', callLanInfo(mac)); },
						!info.zscp, noZscp), ' ',
					btn('Wi-Fi', function() { self.showResult('Wi-Fi', callWifi(mac)); }), ' ',
					btn('射频', function() { self.showResult('射频', callRadio(mac, 'ALL')); }), ' ',
					btn('周边 Wi-Fi', function() { self.showResult('周边 Wi-Fi', callNeighbor(mac, 'ALL')); },
						!info.mf, !info.mf ? '全部频段只能通过 MF 查询' : null), ' ',
					btn('射频设置…', function() { self.editRadio(s); }, !st.allow_mf_set,
						!st.allow_mf_set ? '需先在设置中允许修改从光猫设置' : null)
				] : E('p', {}, '该从光猫未声明支持 MF 或 ZSCP 指令。')),
				E('h4', {}, 'WAN 指示灯'),
				E('p', {}, '从光猫与主光猫连通时（注册、重新加入）自动点亮，与主光猫的 WAN 状态无关；从光猫断开上联时自己熄灭。这里可手动下发一次。'),
				E('div', {}, [
					btn('点亮', function() { self.doWanled(s, true); }), ' ',
					btn('熄灭', function() { self.doWanled(s, false); })
				]),
				closeBtn()
			]);
		}).catch(function(err) {
			ui.addNotification(null, [ E('p', {}, txt('读取失败：' + errText(err))) ], 'danger');
			ui.hideModal();
		});
	},

	editRadio: function(s) {
		var self = this;
		var mac = s.mac;
		ui.showModal([ txt('射频设置 ' + mac) ], [ E('p', { 'class': 'spinning' }, '正在向从光猫读取射频参数…') ]);
		callRadio(mac, 'ALL').then(function(res) {
			/* MF: radioInfo, ZSCP: FSUList.radioinfo */
			var radios = findKey(res && res.response, [ 'radioInfo', 'radioinfo', 'RadioInfo' ]);
			if (res && res.ok === false)
				throw new Error(res.error || '从光猫未应答');
			if (!Array.isArray(radios) || !radios.length)
				throw new Error('应答中没有射频列表');

			var rows = radios.map(function(r) {
				var cur = {
					Enable: String(r.Enable != null ? r.Enable : ''),
					Channel: String(r.Channel != null ? r.Channel : ''),
					FrequencyWidth: String(r.FrequencyWidth || ''),
					TransmitPower: String(r.TransmitPower != null ? r.TransmitPower : '')
				};
				var en = E('select', { 'class': 'cbi-input-select' }, [
					E('option', { 'value': '1', 'selected': cur.Enable === '1' ? '' : null }, '开'),
					E('option', { 'value': '0', 'selected': cur.Enable === '0' ? '' : null }, '关')
				]);
				var ch = E('input', { 'class': 'cbi-input-text', 'type': 'text', 'size': 5, 'value': cur.Channel });
				var widths = String(r.RadioType || '').charAt(0) === '2' ? WIDTHS_24 : WIDTHS_5;
				var bw = E('select', { 'class': 'cbi-input-select' }, widths.concat(
					widths.indexOf(cur.FrequencyWidth) < 0 && cur.FrequencyWidth ? [ cur.FrequencyWidth ] : []
				).map(function(w) {
					return E('option', { 'value': w, 'selected': w === cur.FrequencyWidth ? '' : null }, txt(w));
				}));
				var tp = E('select', { 'class': 'cbi-input-select' }, [ '100', '80', '60', '40', '20' ].concat(
					[ '100', '80', '60', '40', '20' ].indexOf(cur.TransmitPower) < 0 && cur.TransmitPower ?
						[ cur.TransmitPower ] : []
				).map(function(p) {
					return E('option', { 'value': p, 'selected': p === cur.TransmitPower ? '' : null }, txt(p + ' %'));
				}));
				return {
					type: String(r.RadioType || ''),
					cur: cur,
					inputs: { Enable: en, Channel: ch, FrequencyWidth: bw, TransmitPower: tp },
					row: E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td' }, [ E('strong', {}, txt(r.RadioType || '-')), E('br'),
							(r.Standard || '') + (String(r.AutoChannelEnable) === '1' ||
								String(r.AutoChannelEnable) === 'true' ? ' · 自动信道' : '') ]),
						E('td', { 'class': 'td' }, en),
						E('td', { 'class': 'td' }, ch),
						E('td', { 'class': 'td' }, bw),
						E('td', { 'class': 'td' }, tp)
					])
				};
			});

			var apply = function() {
				var jobs = [];
				rows.forEach(function(r) {
					var params = { RadioType: r.type }, n = 0;
					Object.keys(r.inputs).forEach(function(k) {
						var v = String(r.inputs[k].value).trim();
						if (v !== '' && v !== r.cur[k]) {
							params[k] = v;
							n++;
						}
					});
					if (n && r.type) {
						var band = r.type;
						/* one band failing must not hide the other band's answer */
						jobs.push(callSetRadio(mac, params, 'set').catch(function(err) {
							return { ok: false, error: band + '：' + errText(err) };
						}));
					}
				});
				if (!jobs.length) {
					ui.hideModal();
					return;
				}
				self.confirmModal('射频设置 ' + mac,
					'把改动的射频参数下发给从光猫 ' + mac + '？从光猫会保存到闪存。'
				).then(function(ok) {
					if (ok)
						self.showResult('射频设置', Promise.all(jobs));
				});
			};

			ui.showModal([ txt('射频设置 ' + mac) ], [
				E('p', {}, txt('读取通道：' + viaText(res.via) + '。只下发改动过的项（MF SET_FU_RADIO_INFO，' +
					'MF 失败时单频段的改动改用 ZSCP SET_FSU_WLAN_RADIO_INFO）。信道 0 表示自动。')),
				E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr table-titles' }, [
						E('th', { 'class': 'th' }, '频段'),
						E('th', { 'class': 'th' }, '开关'),
						E('th', { 'class': 'th' }, '信道'),
						E('th', { 'class': 'th' }, '频宽'),
						E('th', { 'class': 'th' }, '发射功率')
					])
				].concat(rows.map(function(r) { return r.row; }))),
				E('div', { 'class': 'right' }, [
					E('button', { 'class': 'btn', 'click': ui.hideModal }, '取消'), ' ',
					E('button', { 'class': 'btn cbi-button-action', 'click': apply }, '应用')
				])
			]);
		}).catch(function(err) {
			ui.showModal([ txt('射频设置 ' + mac) ], [ E('p', {}, txt('读取失败：' + errText(err))), closeBtn() ]);
		});
	},

	doReboot: function(s) {
		var self = this;
		self.confirmModal('重启从光猫', '重启从光猫 ' + s.mac + '？').then(function(ok) {
			if (ok)
				self.showResult('重启', callReboot(s.mac, 'reboot'));
		});
	},

	doUpgrade: function(s) {
		var self = this;
		ui.uploadFile(FW_PATH).then(function() {
			return self.confirmModal('升级从光猫',
				'把上传的原厂固件推送给从光猫 ' + s.mac + ' 并在升级后自动重启？\n' +
				'只接受与该型号匹配的 ZTE 原厂升级包。'
			).then(function(ok) {
				if (!ok)
					return;
				self.showResult('升级', callUpgrade(s.mac, FW_PATH, true, 'upgrade').then(function(res) {
					if (res && res.state === 'started')
						res.note = '从光猫正在下载固件；结果在“详情”里的升级记录（event 33）中。';
					return res;
				}));
			});
		}).catch(function(err) {
			if (err && err.message !== 'Upload has been cancelled')
				ui.addNotification(null, [ E('p', {}, txt('上传失败：' + errText(err))) ], 'danger');
		});
	},

	doWanled: function(s, on) {
		callWanled(s.mac, on).then(function() {
			ui.addNotification(null, [ E('p', {}, '已发送 WAN 灯状态。') ], 'info');
		}).catch(function(err) {
			ui.addNotification(null, [ E('p', {}, txt('发送失败：' + errText(err))) ], 'danger');
		});
	},

	doResync: function(s) {
		callResync(s.mac).then(function() {
			ui.addNotification(null, [ E('p', {}, '已重新下发注册信息（Mesh 开关、WAN 灯、主光猫 OUI/SN、链路信息）。') ], 'info');
		});
	},

	doForget: function(s, container) {
		var self = this;
		self.confirmModal('移除从光猫', '从列表中移除 ' + s.mac + '？从光猫下次上报时会重新出现。').then(function(ok) {
			if (ok)
				return callForget(s.mac).then(function() { return self.refresh(container); });
		});
	},

	renderStatus: function(st) {
		return E('div', { 'class': 'cbi-section' }, [
			E('h3', {}, '状态'),
			E('table', { 'class': 'table' }, [
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left', 'style': 'width:30%' }, 'RoomPON 服务'),
					E('td', { 'class': 'td left' }, st.listening ?
						[ badge(true, '运行中', ''), ' ', (st.device || '*') + ':' + (st.port || 23003) ] :
						badge(false, '', '未运行（默认关闭，需在 FTTR 主光猫上启用）'))
				]),
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, '从光猫 / 会话'),
					E('td', { 'class': 'td left' }, (st.slaves || 0) + ' / ' + (st.sessions || 0))
				]),
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, '从光猫 WAN 灯'),
					E('td', { 'class': 'td left' }, badge(st.push_wanled === true ? true :
						st.push_wanled === false ? false : null,
						'连通即点亮', '不自动下发', '未知'))
				]),
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, 'Mesh 开关（下发给从光猫）'),
					E('td', { 'class': 'td left' }, badge(!!st.mesh_enable, '开', '关'))
				]),
				st.force_channel && st.force_channel !== 'off' ? E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, '调试：固定管理通道'),
					E('td', { 'class': 'td left' }, viaText(st.force_channel))
				]) : ''
			])
		]);
	},

	renderTable: function(slaves, fttr, st, container) {
		var self = this;
		if (!slaves.length)
			return E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, '原厂从光猫'),
				E('p', {}, '尚无原厂从光猫注册。原厂 ZTE 从光猫（如 G1615）在光纤注册并通过 DHCP 取得 LAN 地址后，' +
					'会自动连接网关的 23003 端口。')
			]);

		var rows = slaves.map(function(s) {
			var onu = self.onuBySn(fttr, s.SN);
			var noMf = !s.mf ? '该从光猫未声明 MF（event 31），ZSCP 没有此操作' : null;
			var acts = [
				E('button', { 'class': 'btn cbi-button', 'click': function() { self.openDetails(s, st); } }, '详情'), ' ',
				E('button', { 'class': 'btn cbi-button', 'click': function() { self.doReboot(s); },
					'title': noMf, 'disabled': (!s.registered || !s.mf) ? 'disabled' : null }, '重启'), ' ',
				E('button', { 'class': 'btn cbi-button', 'click': function() { self.doUpgrade(s); },
					'title': noMf, 'disabled': (!s.registered || !s.mf) ? 'disabled' : null }, '升级'), ' ',
				E('button', { 'class': 'btn cbi-button', 'click': function() { self.doResync(s); } }, '重新同步'), ' ',
				E('button', { 'class': 'btn cbi-button cbi-button-remove',
					'click': function() { self.doForget(s, container); } }, '移除')
			];
			return E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td' }, [ E('strong', {}, txt(s.DeviceType || '原厂从光猫')), E('br'), s.mac ]),
				E('td', { 'class': 'td' }, txt(s.SN || '-')),
				E('td', { 'class': 'td' }, txt(s.SoftwareVersion || '-')),
				E('td', { 'class': 'td' }, txt(s.ip || '-')),
				E('td', { 'class': 'td' }, txt(onu ?
					('ONU ' + onu.onu_id + ' · ' + (onu.state || '') +
					 (onu.distance_m ? ' · ' + Math.round(onu.distance_m) + ' m' : '')) : '-')),
				E('td', { 'class': 'td' }, [
					s.rebooting ? badge(null, '', '', '重启中') : badge(!!s.online, '在线', '离线'),
					s.alarms_active ? [ ' ', badge(null, '', '', s.alarms_active + ' 告警') ] : '',
					s.uplink_pon ? [ ' ', E('span', { 'title': '最近一次：' + fmtTime(s.uplink_pon_time) },
						badge(null, '', '', '曾报上行光口异常')) ] : '',
					E('br'),
					s.registered ? '注册 ' + fmtAge(s.since) : '未注册', E('br'),
					s.last_seen != null ? '上次通信 ' + fmtAge(s.last_seen) + '前' : '', E('br'),
					'通道：' + channels(s)
				]),
				E('td', { 'class': 'td' }, String(s.clients || 0)),
				E('td', { 'class': 'td' }, acts)
			]);
		});

		return E('div', { 'class': 'cbi-section' }, [
			E('h3', {}, '原厂从光猫'),
			E('table', { 'class': 'table' }, [
				E('tr', { 'class': 'tr table-titles' }, [
					E('th', { 'class': 'th' }, '设备'),
					E('th', { 'class': 'th' }, '序列号'),
					E('th', { 'class': 'th' }, '软件版本'),
					E('th', { 'class': 'th' }, 'LAN 地址'),
					E('th', { 'class': 'th' }, '光链路'),
					E('th', { 'class': 'th' }, '状态'),
					E('th', { 'class': 'th' }, '终端'),
					E('th', { 'class': 'th' }, '操作')
				])
			].concat(rows))
		]);
	},

	refresh: function(container) {
		var self = this;
		return this.loadLive().then(function(res) {
			dom.content(container, [
				self.renderStatus(res[0] || {}),
				self.renderTable(res[1] || [], res[2] || {}, res[0] || {}, container)
			]);
		});
	},

	render: function(res) {
		var self = this;
		var live = E('div', {});
		dom.content(live, [
			this.renderStatus(res[0] || {}),
			this.renderTable(res[1] || [], res[2] || {}, res[0] || {}, live)
		]);

		var m = new form.Map('zmesh', '原厂从光猫（RoomPON）',
			'让原厂固件的 ZTE FTTR 从光猫（G1615 等）像接在原厂主光猫下一样注册和管理：' +
			'主光猫在 LAN 网桥的 TCP 23003 端口接收从光猫的上报，并向从光猫的 23002 端口下发指令。' +
			'指令优先走 MF（从光猫的 mf_mqtt），MF 没有的或失败时改走 ZSCP（从光猫的 fttr）。' +
			'Wi-Fi 名称和密码按原厂方式通过 EasyMesh（Mesh 组网）同步。' +
			'RoomPON 没有认证，这里也不核对对方是否在光纤侧：局域网里的任何设备都能登记成从光猫。');
		var s = m.section(form.NamedSection, 'roompon', 'roompon', '设置');
		var o;

		o = s.option(form.Flag, 'enabled', '启用');
		o.default = '0';
		o.rmempty = false;

		o = s.option(form.Flag, 'require_fttr', '仅在 FTTR 主光猫模式下运行');
		o.default = '1';
		o.rmempty = false;

		o = s.option(form.Value, 'poll_interval', '状态刷新间隔（秒）', '0 表示不定期查询从光猫的设备信息。');
		o.datatype = 'range(0,3600)';
		o.placeholder = '60';

		o = s.option(form.Value, 'offline_timeout', '离线判定（秒）',
			'这么久没收到从光猫的任何报文就显示离线；留空按刷新间隔计算（3 × 刷新间隔 + 应答超时），0 表示不判定。');
		o.datatype = 'range(0,86400)';
		o.placeholder = '自动';

		o = s.option(form.ListValue, 'mesh_enable', '下发的 Mesh 开关');
		o.value('auto', '跟随本机 Mesh 组网设置');
		o.value('1', '开');
		o.value('0', '关');
		o.default = 'auto';

		o = s.option(form.Flag, 'allow_mf_set', '允许修改从光猫设置',
			'射频设置等（原厂 MF SET_FU_RADIO_INFO 等 SET_* 指令），从光猫会保存到闪存；也放行会改变从光猫状态的 START_SEGMENT_SPEED 和 TRIGGER_WHOLE_NET_WIFI_CHANNEL_AUTO_SELECT。');
		o.default = '0';

		o = s.option(form.ListValue, 'debug', '日志');
		o.value('0', '关闭');
		o.value('1', '记录报文（原样，含密钥和密码）');
		o.value('2', '记录报文和十六进制内容（原样）');
		o.default = '0';

		o = s.option(form.ListValue, 'force_channel', '调试：固定管理通道',
			'只用于排查。两种通道都有的指令固定走所选通道，不再回退。');
		o.value('off', '关闭（MF 优先，失败改用 ZSCP）');
		o.value('mf', '只用 MF');
		o.value('zscp', '只用 ZSCP');
		o.default = 'off';

		/* with Mesh off zmeshd may not be running: start it for RoomPON */
		document.addEventListener('uci-applied', function() { callRpApply(); });

		poll.add(function() { return self.refresh(live); }, 10);

		return m.render().then(function(mapEl) {
			return E('div', {}, [ mapEl, live ]);
		});
	}
});
