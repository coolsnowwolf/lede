'use strict';
'require view';
'require dom';
'require ui';
'require zte-fttr.api as api';

return view.extend({
	load: function() {
		api.ensureCss();
		return api.getDashboard();
	},

	reloadView: function(container) {
		var self = this;
		return api.getDashboard().then(function(d) {
			dom.content(container, self.renderBody(d, container));
		});
	},

	renderBody: function(data, container) {
		var self = this;
		var cfg = (data && data.config) || {};
		var onus = (data && data.onus) || [];

		var enInput = E('input', { 'type': 'checkbox', 'checked': cfg.enabled === true ? 'checked' : null });
		var brInput = E('input', { 'type': 'checkbox', 'checked': cfg.auto_bridge !== false ? 'checked' : null });
		var hpInput = E('input', { 'type': 'checkbox', 'checked': cfg.hairpin !== false ? 'checked' : null });
		var rgInput = E('input', { 'type': 'checkbox', 'checked': cfg.rogue_detect !== false ? 'checked' : null });
		var ofInput = E('input', { 'type': 'checkbox', 'checked': cfg.onu_optical_fix !== false ? 'checked' : null });
		var authSel = E('select', { 'class': 'zfttr-select' }, [
			E('option', { 'value': 'auto', 'selected': cfg.auth_mode !== 'whitelist' ? 'selected' : null }, '自动准入（即插即用自动测距上线）'),
			E('option', { 'value': 'whitelist', 'selected': cfg.auth_mode === 'whitelist' ? 'selected' : null }, '严格 SN 白名单准入')
		]);
		var gMbps = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '10', 'max': '2488', 'value': String(cfg.guaranteed_mbps || 100) });
		var mMbps = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '50', 'max': '2488', 'value': String(cfg.max_mbps || 2400) });
		var iptvVid = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '0', 'max': '4094', 'value': String(cfg.iptv_vlan || 0) });

		var newSn = E('input', { 'class': 'zfttr-input', 'placeholder': '例如 ZTEG1A2B3C4D' });
		var newAlias = E('input', { 'class': 'zfttr-input', 'placeholder': '例如 主卧从光猫' });

		var wlRows = onus.map(function(o) {
			return E('tr', {}, [
				E('td', { 'style': 'font-family:var(--zfttr-mono);' }, [ o.sn || '' ]),
				E('td', {}, [ o.display_name || o.alias || '-' ]),
				E('td', {}, o.whitelisted ? api.pill('ok', '已授权') : api.pill('warn', '未授权')),
				E('td', {}, E('button', {
					'type': 'button',
					'class': 'zfttr-btn zfttr-btn-danger',
					'click': function() {
						api.confirmModal('移除白名单记录', '确认移除从光猫 [' + (o.display_name || o.alias || o.sn) + '] 的登记与白名单记录？', '确认移除', function() {
							return api.deleteOnu({ sn: o.sn }).then(function(res) {
								if (!res || res.ok !== false) {
									ui.addTimeLimitedNotification(null, E('p', {}, '已移除白名单记录'), 3000, 'notice');
									self.reloadView(container);
								}
								return res;
							});
						});
					}
				}, '移除记录'))
			]);
		});

		return E('div', { 'class': 'zfttr-root' }, [
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zfttr-title' }, 'FTTR 下行全局业务与上联 GPON 协同配置'),
						E('div', { 'class': 'zfttr-sub' }, '配置下行 OLT 准入策略、TDBA 动态带宽分配、从光猫间二层互访与单线复用 IPTV VLAN 下发')
					])
				]),
				E('div', { 'class': 'zfttr-form' }, [
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '启用 FTTR 下行光口'), enInput ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '自动桥接 fttr0 至 br-lan'), brInput ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '允许不同从光猫间二层互访'), hpInput ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '流氓常发光光猫自动隔离'), rgInput ]),
					E('div', { 'class': 'zfttr-row' }, [
						E('label', {}, '自动纠正第三方光猫光功率'),
						E('label', { 'style': 'display:flex;align-items:center;gap:8px;font-size:12.5px;color:var(--zfttr-muted);' }, [
							ofInput,
							' 部分第三方光猫（YHTC）上报的收发光功率偏高 30 dB，检测到读数异常时自动纠正，并在光功率旁标注“已纠偏”'
						])
					]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '从光猫准入认证模式'), authSel ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '单节点保证上行带宽 (Mbps)'), gMbps ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '共享峰值带宽上限 (Mbps)'), mMbps ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '透传 IPTV 组播 VLAN (0=关闭)'), iptvVid ]),
					E('div', { 'class': 'zfttr-actions' }, [
						E('button', {
							'type': 'button',
							'class': 'zfttr-btn zfttr-btn-primary',
							'click': function(ev) {
								var btn = ev.currentTarget;
								if (btn) btn.disabled = true;
								api.setGlobal({
									enabled: enInput.checked,
									auto_bridge: brInput.checked,
									hairpin: hpInput.checked,
									rogue_detect: rgInput.checked,
									onu_optical_fix: ofInput.checked,
									auth_mode: authSel.value,
									guaranteed_mbps: Number(gMbps.value),
									max_mbps: Number(mMbps.value),
									iptv_vlan: Number(iptvVid.value)
								}).then(function(res) {
									if (btn) btn.disabled = false;
									if (res && res.ok === false)
										ui.addTimeLimitedNotification(null, E('p', {}, res.error || '配置保存失败'), 4500, 'danger');
									else {
										ui.addTimeLimitedNotification(null, E('p', {}, 'FTTR 全局业务配置已生效'), 3000, 'notice');
										self.reloadView(container);
									}
								}).catch(function(err) {
									if (btn) btn.disabled = false;
									ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
								});
							}
						}, '保存并应用')
					])
				])
			]),
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [ E('h3', { 'class': 'zfttr-title' }, '预设从光猫白名单与房间别名') ]),
				E('div', { 'class': 'zfttr-actions', 'style': 'margin-bottom:12px;' }, [
					E('div', { 'style': 'flex:1;min-width:180px;' }, newSn),
					E('div', { 'style': 'flex:1;min-width:160px;' }, newAlias),
					E('button', {
						'type': 'button',
						'class': 'zfttr-btn zfttr-btn-primary',
						'click': function(ev) {
							var btn = ev.currentTarget;
							if (btn) btn.disabled = true;
							api.saveOnu({ sn: newSn.value, alias: newAlias.value, whitelisted: true }).then(function(res) {
								if (btn) btn.disabled = false;
								if (res && res.ok === false) {
									ui.addTimeLimitedNotification(null, E('p', {}, res.error || '添加白名单失败'), 4500, 'danger');
								} else {
									newSn.value = '';
									newAlias.value = '';
									ui.addTimeLimitedNotification(null, E('p', {}, '已添加白名单节点'), 3000, 'notice');
									self.reloadView(container);
								}
							}).catch(function(err) {
								if (btn) btn.disabled = false;
								ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
							});
						}
					}, '添加白名单节点')
				]),
				E('div', { 'class': 'zfttr-table-wrap' }, [
					E('table', { 'class': 'zfttr-table' }, [
						E('thead', {}, E('tr', {}, [ E('th', {}, '序列号 (SN)'), E('th', {}, '房间别名'), E('th', {}, '白名单状态'), E('th', {}, '操作') ])),
						E('tbody', {}, wlRows.length ? wlRows : [
							E('tr', {}, E('td', { 'colspan': 4, 'style': 'text-align:center;color:var(--zfttr-muted);padding:16px;' }, '暂无白名单登记记录'))
						])
					])
				])
			])
		]);
	},

	render: function(data) {
		var container = E('div');
		dom.content(container, this.renderBody(data, container));
		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
