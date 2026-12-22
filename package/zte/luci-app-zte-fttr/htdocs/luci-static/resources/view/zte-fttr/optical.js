'use strict';
'require view';
'require dom';
'require poll';
'require zte-fttr.api as api';

return view.extend({
	busy: false,
	refreshSeq: 0,

	load: function() {
		api.ensureCss();
		return api.getDashboard();
	},

	renderContent: function(data, container) {
		var self = this;
		var olt = (data && data.olt) || {};
		var onus = (data && data.onus) || [];

		var budgetRows = onus.map(function(o) {
			var loss = (isFinite(Number(olt.tx_dbm)) && isFinite(Number(o.onu_rx_dbm))) ?
				((Number(olt.tx_dbm) - Number(o.onu_rx_dbm)).toFixed(2) + ' dB') : '--';
			return E('tr', {}, [
				E('td', {}, [ o.display_name || o.alias || o.sn ]),
				E('td', {}, o.online ? (o.distance_m.toFixed(1) + ' m') : '-'),
				E('td', {}, api.fmtDbm(olt.tx_dbm)),
				E('td', {}, [ E('span', {}, api.fmtDbm(o.onu_rx_dbm)), api.opticalFixMark(o) ]),
				E('td', {}, loss),
				E('td', {}, api.fmtDbm(o.olt_rx_dbm)),
				E('td', {}, o.onu_id >= 0 ? E('button', {
					'type': 'button',
					'class': 'zfttr-btn ' + (o.blocked ? '' : 'zfttr-btn-danger'),
					'click': function() {
						var doToggle = function() {
							self.busy = true;
							return api.oltAction({
								cmd: o.blocked ? 'unisolate_onu' : 'isolate_onu',
								onu_id: o.onu_id
							}).then(function(res) {
								if (res && res.ok === false) {
									self.busy = false;
									return res;
								}
								return api.getDashboard().then(function(d) {
									self.busy = false;
									dom.content(container, self.renderContent(d, container));
									return res;
								});
							}).catch(function(err) {
								self.busy = false;
								throw err;
							});
						};
						if (!o.blocked) {
							api.confirmModal('手工隔离从光猫', '确认手工隔离从光猫 [' + (o.display_name || o.alias || o.sn) + ']？该节点发光器将被 PLOAM 关断。', '确认隔离', doToggle);
							return;
						}
						doToggle();
					}
				}, o.blocked ? '解除隔离' : '手工隔离') : '-')
			]);
		});

		var bobChip = olt.bob_chip || 'UX3326';
		var calName = olt.cal_file || bobChip;
		var calPill = olt.calibrated ? api.pill('ok', calName + ' 校准已加载 (' + olt.cal_crc32 + ')') :
			(olt.hw_ready && olt.bob_id_ok === false) ? api.pill('warn', '未识别到 ' + bobChip + ' 芯片，下行激光保持关闭') :
			(olt.cal_loaded === false) ? api.pill('warn', '未找到可用的 ' + bobChip + ' 校准文件，下行激光保持关闭') :
			api.pill('warn', '未加载 ' + bobChip + ' 校准表');

		return E('div', { 'class': 'zfttr-root' }, [
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [
					E('h3', { 'class': 'zfttr-title' }, [ '主网关 ' + bobChip + ' OLT 光模块 DDM 实时遥测' ]),
					calPill
				]),
				E('div', { 'class': 'zfttr-stats' }, [
					E('div', { 'class': 'zfttr-stat' }, [ E('div', { 'class': 'zfttr-stat-k' }, '1490nm 连续发光功率'), E('div', { 'class': 'zfttr-stat-v' }, api.fmtDbm(olt.tx_dbm)) ]),
					E('div', { 'class': 'zfttr-stat' }, [ E('div', { 'class': 'zfttr-stat-k' }, '激光器偏置电流'), E('div', { 'class': 'zfttr-stat-v' }, isFinite(Number(olt.bias_ma)) ? (Number(olt.bias_ma).toFixed(2) + ' mA') : '--') ]),
					E('div', { 'class': 'zfttr-stat' }, [ E('div', { 'class': 'zfttr-stat-k' }, 'BOSA 模块温度'), E('div', { 'class': 'zfttr-stat-v' }, isFinite(Number(olt.temp_c)) ? (Number(olt.temp_c).toFixed(1) + ' °C') : '--') ]),
					E('div', { 'class': 'zfttr-stat' }, [ E('div', { 'class': 'zfttr-stat-k' }, '供电电压 Vcc'), E('div', { 'class': 'zfttr-stat-v' }, isFinite(Number(olt.vcc_v)) ? (Number(olt.vcc_v).toFixed(3) + ' V') : '--') ]),
					E('div', { 'class': 'zfttr-stat' }, [ E('div', { 'class': 'zfttr-stat-k' }, '流氓常发光光猫检测'), E('div', { 'class': 'zfttr-stat-v' }, olt.rogue_alarm ? ('告警 (ONU #' + olt.rogue_slot + ')') : '正常') ])
				])
			]),
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [ E('h3', { 'class': 'zfttr-title' }, '分光支路双向光链路衰减预算与隔离诊断') ]),
				E('div', { 'class': 'zfttr-table-wrap' }, [
					E('table', { 'class': 'zfttr-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, '从光猫节点'), E('th', {}, 'EqD 测距'), E('th', {}, '主光猫发光'),
							E('th', {}, '从光猫收光 (ME 263)'), E('th', {}, '下行全程光衰'), E('th', {}, 'OLT 突发收光 (0x03022d)'),
							E('th', {}, '故障隔离')
						])),
						E('tbody', {}, budgetRows.length ? budgetRows : [
							E('tr', {}, E('td', { 'colspan': 7, 'style': 'text-align:center;color:var(--zfttr-muted);padding:16px;' }, '暂无从光猫光链路遥测数据'))
						])
					])
				])
			])
		]);
	},

	render: function(data) {
		var container = E('div');
		var self = this;
		dom.content(container, this.renderContent(data, container));
		poll.add(function() {
			if (self.busy)
				return Promise.resolve();
			var seq = ++self.refreshSeq;
			return api.getDashboard().then(function(d) {
				if (seq === self.refreshSeq && !self.busy)
					dom.content(container, self.renderContent(d, container));
			});
		}, 5);
		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
