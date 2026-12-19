'use strict';
'require view';
'require dom';
'require ui';
'require zte-mesh.api as api';

return view.extend({
	load: function() {
		api.ensureCss();
		return Promise.all([ api.getConfig(), api.getDashboard() ]);
	},

	render: function(res) {
		var cfg = res[0] || {};
		var dash = res[1] || {};
		var isAgent = (cfg.role === 'agent') || (cfg.role === 'auto' && (dash.role === 'agent' || cfg.onboard_state === 'bound'));
		var showTriband5gh = !!(dash.has_triband_5gh || (cfg.ssid_5gh && cfg.ssid_5gh.length > 0));

		var enInput = E('input', { 'type': 'checkbox', 'checked': cfg.enabled ? 'checked' : null });
		var archSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'zwrt_hybrid', 'selected': cfg.arch_mode === 'zwrt_hybrid' || !cfg.arch_mode ? 'selected' : null }, '混合模式（默认，同时支持本机节点、EasyMesh、中兴及 TP-Link 易展）'),
			E('option', { 'value': 'zte_oem_1905', 'selected': cfg.arch_mode === 'zte_oem_1905' ? 'selected' : null }, '中兴 Mesh 兼容模式'),
			E('option', { 'value': 'easymesh_std', 'selected': cfg.arch_mode === 'easymesh_std' ? 'selected' : null }, '标准 EasyMesh 模式'),
			E('option', { 'value': 'openwrt_batman', 'selected': cfg.arch_mode === 'openwrt_batman' ? 'selected' : null }, 'B.A.T.M.A.N. Advanced (bat0)'),
			E('option', { 'value': 'openwrt_roam', 'selected': cfg.arch_mode === 'openwrt_roam' ? 'selected' : null }, 'usteer / DAWN 协同模式')
		]);

		var roleSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'auto', 'selected': cfg.role === 'auto' ? 'selected' : null }, '自动识别'),
			E('option', { 'value': 'controller', 'selected': cfg.role === 'controller' ? 'selected' : null }, '主路由（含本机无线）'),
			E('option', { 'value': 'master', 'selected': cfg.role === 'master' ? 'selected' : null }, '有线主路由（仅管理子节点，不修改本机无线）'),
			E('option', { 'value': 'agent', 'selected': cfg.role === 'agent' ? 'selected' : null }, '子节点 (Agent)')
		]);

		var oemDirectChk = E('input', { 'type': 'checkbox', 'checked': cfg.oem_direct_pair !== false ? 'checked' : null });
		var blindWanChk = E('input', { 'type': 'checkbox', 'checked': cfg.blind_plug_wan !== false ? 'checked' : null });
		var disabledHint = E('div', { 'class': 'zmesh-banner zmesh-banner-warn', 'style': cfg.enabled ? 'display:none;' : '' }, [
			E('span', {}, 'Mesh 总开关当前未启用：保存后将停止全部 Mesh 后台服务进程（zte-meshd / zte-mesh-transport），不占用系统资源且不干预原生 Wi-Fi 与 WPS。勾选「启用 Mesh」并保存即可启动服务。')
		]);
		var masterHint = E('div', { 'class': 'zmesh-banner zmesh-banner-warn', 'style': (cfg.enabled && cfg.role === 'master') ? '' : 'display:none;' }, [
			E('span', {}, '当前已选择有线主路由模式：本机仅负责向子节点下发 Mesh 配置，不会修改本机自身的无线接口。新增子节点时请通过网线接入 LAN 口完成配对。')
		]);
		var agentHint = E('div', { 'class': 'zmesh-banner', 'style': (isAgent && cfg.enabled) ? '' : 'display:none;' }, [
			E('span', {}, '当前处于子节点模式：无线名称与密码由主路由配对后自动统一下发，无需手动设置。保存后接入主路由有线/光纤网络或在概览页开启配对即可同步；如需切换为主路由，请修改“节点角色”后保存。')
		]);

		var scInput = E('input', { 'type': 'checkbox', 'checked': cfg.smart_connect !== false ? 'checked' : null });
		var ssidLabel = E('label', {}, (cfg.smart_connect !== false) ? '主 Wi-Fi 名称 (SSID)' : '2.4G Wi-Fi 名称 (SSID)');
		var keyLabel = E('label', {}, (cfg.smart_connect !== false) ? '主 Wi-Fi 密码' : '2.4G Wi-Fi 密码');
		var encLabel = E('label', {}, (cfg.smart_connect !== false) ? '安全加密方式' : '2.4G 安全加密方式');
		var ssidInput = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': cfg.ssid || 'ZWRT' });
		var keyInput = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.key || '', 'placeholder': '8~63 位无线密码（开放模式可留空）' });
		var showPwd = E('input', { 'type': 'checkbox', 'change': function() { keyInput.type = this.checked ? 'text' : 'password'; } });
		var encSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'sae-mixed', 'selected': cfg.encryption === 'sae-mixed' ? 'selected' : null }, 'WPA2-PSK / WPA3-SAE 混合加密（推荐，兼顾新手机与智能家居）'),
			E('option', { 'value': 'sae', 'selected': cfg.encryption === 'sae' ? 'selected' : null }, '纯 WPA3-SAE 个人级加密'),
			E('option', { 'value': 'psk2', 'selected': cfg.encryption === 'psk2' ? 'selected' : null }, 'WPA2-PSK (AES) 兼容模式（兼容旧款原厂子路由）'),
			E('option', { 'value': 'none', 'selected': cfg.encryption === 'none' ? 'selected' : null }, '开放不加密 (Open)')
		]);

		var default5gSsid = cfg.ssid_5g || ((cfg.ssid || 'ZWRT') + (cfg.essid_suffix || '-5G')).slice(0, 32);
		var default5gKey = (cfg.key_5g !== undefined && cfg.key_5g !== null) ? cfg.key_5g : (cfg.key || '');
		var default5gEnc = cfg.encryption_5g || cfg.encryption || 'sae-mixed';
		var ssid5gInput = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': default5gSsid, 'placeholder': '自定义 5G Wi-Fi 名称 (1~32 字节)' });
		var key5gInput = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': default5gKey, 'placeholder': '8~63 位 5G 无线密码（开放模式可留空）' });
		var showPwd5g = E('input', { 'type': 'checkbox', 'change': function() { key5gInput.type = this.checked ? 'text' : 'password'; } });
		var enc5gSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'sae-mixed', 'selected': default5gEnc === 'sae-mixed' ? 'selected' : null }, 'WPA2-PSK / WPA3-SAE 混合加密（推荐）'),
			E('option', { 'value': 'sae', 'selected': default5gEnc === 'sae' ? 'selected' : null }, '纯 WPA3-SAE 个人级加密'),
			E('option', { 'value': 'psk2', 'selected': default5gEnc === 'psk2' ? 'selected' : null }, 'WPA2-PSK (AES) 兼容模式'),
			E('option', { 'value': 'none', 'selected': default5gEnc === 'none' ? 'selected' : null }, '开放不加密 (Open)')
		]);

		var default5ghSsid = cfg.ssid_5gh || '';
		var default5ghKey = (cfg.key_5gh !== undefined && cfg.key_5gh !== null) ? cfg.key_5gh : default5gKey;
		var default5ghEnc = cfg.encryption_5gh || default5gEnc;
		var ssid5ghInput = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': default5ghSsid, 'placeholder': '可选：三频机型独立 5G-High (149~165) 名称，留空跟随 5G' });
		var key5ghInput = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': default5ghKey, 'placeholder': '8~63 位 5G-High 无线密码' });
		var showPwd5gh = E('input', { 'type': 'checkbox', 'change': function() { key5ghInput.type = this.checked ? 'text' : 'password'; } });
		var enc5ghSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'sae-mixed', 'selected': default5ghEnc === 'sae-mixed' ? 'selected' : null }, 'WPA2-PSK / WPA3-SAE 混合加密（推荐）'),
			E('option', { 'value': 'sae', 'selected': default5ghEnc === 'sae' ? 'selected' : null }, '纯 WPA3-SAE 个人级加密'),
			E('option', { 'value': 'psk2', 'selected': default5ghEnc === 'psk2' ? 'selected' : null }, 'WPA2-PSK (AES) 兼容模式'),
			E('option', { 'value': 'none', 'selected': default5ghEnc === 'none' ? 'selected' : null }, '开放不加密 (Open)')
		]);

		var band5ghBox = E('div', {
			'style': 'display:' + ((cfg.smart_connect === false && showTriband5gh) ? 'flex' : 'none') + ';flex-direction:column;gap:12px;padding-top:10px;border-top:1px dashed var(--zmesh-border,#d8e0ea);'
		}, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '5G-High 高频 Wi-Fi 名称'), ssid5ghInput ]),
			E('div', { 'class': 'zmesh-row' }, [
				E('label', {}, '5G-High 高频 Wi-Fi 密码'),
				E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, [
					key5ghInput,
					E('label', { 'style': 'font-size:12px;color:var(--zmesh-muted);display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [ showPwd5gh, '显示明文密码' ])
				])
			]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '5G-High 安全加密方式'), enc5ghSel ])
		]);

		var band5gBox = E('div', {
			'style': 'display:' + ((cfg.smart_connect !== false) ? 'none' : 'flex') + ';flex-direction:column;gap:12px;padding-top:10px;border-top:1px dashed var(--zmesh-border,#d8e0ea);'
		}, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '5G Wi-Fi 名称 (SSID)'), ssid5gInput ]),
			E('div', { 'class': 'zmesh-row' }, [
				E('label', {}, '5G Wi-Fi 密码'),
				E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, [
					key5gInput,
					E('label', { 'style': 'font-size:12px;color:var(--zmesh-muted);display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [ showPwd5g, '显示明文密码' ])
				])
			]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '5G 安全加密方式'), enc5gSel ]),
			band5ghBox
		]);

		function syncSmartConnectUi() {
			var unified = scInput.checked;
			ssidLabel.textContent = unified ? '主 Wi-Fi 名称 (SSID)' : '2.4G Wi-Fi 名称 (SSID)';
			keyLabel.textContent = unified ? '主 Wi-Fi 密码' : '2.4G Wi-Fi 密码';
			encLabel.textContent = unified ? '安全加密方式' : '2.4G 安全加密方式';
			band5gBox.style.display = unified ? 'none' : 'flex';
			band5ghBox.style.display = (!unified && showTriband5gh) ? 'flex' : 'none';
			if (!unified) {
				var cur2g = ssidInput.value.trim();
				var cur5g = ssid5gInput.value.trim();
				var sfx = cfg.essid_suffix || '-5G';
				if (!cur5g || (cur2g && cur5g === cur2g))
					ssid5gInput.value = ((cur2g || 'ZWRT') + sfx).slice(0, 32);
				if (!key5gInput.value && keyInput.value)
					key5gInput.value = keyInput.value;
				if (!key5ghInput.value && key5gInput.value)
					key5ghInput.value = key5gInput.value;
			}
		}
		scInput.addEventListener('change', syncSmartConnectUi);

		var hiddenChk = E('input', { 'type': 'checkbox', 'checked': cfg.hidden ? 'checked' : null });

		var mloChk = E('input', { 'type': 'checkbox', 'checked': cfg.mlo_enable !== false ? 'checked' : null });
		var wifi5CompatChk = E('input', { 'type': 'checkbox', 'checked': cfg.wifi5_compat ? 'checked' : null });

		var iotEn = E('input', { 'type': 'checkbox', 'checked': cfg.iot_enabled ? 'checked' : null });
		var iotSsid = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': cfg.iot_ssid || ((cfg.ssid || 'ZWRT') + '-IoT').slice(0, 32) });
		var iotKey = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.iot_key || '', 'placeholder': '8~63 位 WPA2-PSK 密码（留空为开放网络）' });
		var iotBox = E('div', { 'style': 'display:' + (cfg.iot_enabled ? 'flex' : 'none') + ';flex-direction:column;gap:12px;' }, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '2.4G IoT 专网名称 (SSID)'), iotSsid ]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '2.4G IoT 专网密码'), iotKey ])
		]);
		iotEn.addEventListener('change', function() {
			iotBox.style.display = iotEn.checked ? 'flex' : 'none';
		});

		var guestEn = E('input', { 'type': 'checkbox', 'checked': cfg.guest_enabled ? 'checked' : null });
		var guestSsid = E('input', { 'class': 'zmesh-input', 'type': 'text', 'value': cfg.guest_ssid || 'ZWRT-Guest' });
		var guestKey = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.guest_key || '', 'placeholder': '留空为开放访客网络，或填 8~63 位密码' });
		var guestDurSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': '0', 'selected': Number(cfg.guest_duration_hours || 0) === 0 ? 'selected' : null }, '长期开启（不自动关闭）'),
			E('option', { 'value': '2', 'selected': Number(cfg.guest_duration_hours) === 2 ? 'selected' : null }, '限时 2 小时后自动关闭'),
			E('option', { 'value': '4', 'selected': Number(cfg.guest_duration_hours) === 4 ? 'selected' : null }, '限时 4 小时后自动关闭'),
			E('option', { 'value': '8', 'selected': Number(cfg.guest_duration_hours) === 8 ? 'selected' : null }, '限时 8 小时后自动关闭'),
			E('option', { 'value': '24', 'selected': Number(cfg.guest_duration_hours) === 24 ? 'selected' : null }, '限时 24 小时后自动关闭')
		]);
		var guestBox = E('div', { 'style': 'display:' + (cfg.guest_enabled ? 'flex' : 'none') + ';flex-direction:column;gap:12px;' }, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '访客 Wi-Fi 名称'), guestSsid ]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '访客 Wi-Fi 密码'), guestKey ]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '访客限时自动关闭'), guestDurSel ])
		]);
		guestEn.addEventListener('change', function() {
			guestBox.style.display = guestEn.checked ? 'flex' : 'none';
		});

		var extraBssState = (Array.isArray(cfg.extra_bss) ? cfg.extra_bss : []).map(function(b) {
			return {
				enabled: b.enabled !== false,
				band: b.band || 'both',
				ssid: b.ssid || '',
				key: b.key || '',
				encryption: b.encryption || 'psk2',
				hidden: !!b.hidden,
				isolate: !!b.isolate
			};
		});

		var bssTableHost = E('div');
		function isAgentMode() {
			return (roleSel.value === 'agent') || (roleSel.value === 'auto' && (dash.role === 'agent' || cfg.onboard_state === 'bound'));
		}
		function isFormLocked() {
			return (!enInput.checked) || isAgentMode();
		}

		var addBssBtn = E('button', {
			'class': 'zmesh-btn zmesh-btn-sm',
			'type': 'button',
			'click': function() {
				if (isFormLocked())
					return;
				if (extraBssState.length >= 4) {
					ui.addTimeLimitedNotification(null, E('p', {}, '扩展多 SSID 槽位最多支持 4 个'), 3500, 'warning');
					return;
				}
				extraBssState.push({
					enabled: true,
					band: '2g',
					ssid: (ssidInput.value || cfg.ssid || 'ZWRT') + '-IoT',
					key: keyInput.value || cfg.key || '',
					encryption: 'psk2',
					hidden: false,
					isolate: false
				});
				renderBssSlots();
			}
		}, '+ 新增 SSID 槽位');

		function renderBssSlots() {
			var locked = isFormLocked();
			var dis = locked ? 'disabled' : null;
			if (!extraBssState.length) {
				dom.content(bssTableHost, E('div', { 'class': 'zmesh-sub' },
					'暂未添加额外无线网络。如需独立 2.4G 智能家居网络或其他辅助 SSID，请点击右上角新增。'));
				return;
			}
			var rows = extraBssState.map(function(item, idx) {
				var enChk = E('input', { 'type': 'checkbox', 'checked': item.enabled ? 'checked' : null, 'disabled': dis, 'change': function() { item.enabled = this.checked; } });
				var bandSel = E('select', { 'class': 'zmesh-select zmesh-select-sm', 'disabled': dis, 'change': function() { item.band = this.value; } }, [
					E('option', { 'value': 'both', 'selected': item.band === 'both' ? 'selected' : null }, '双频'),
					E('option', { 'value': '2g', 'selected': item.band === '2g' ? 'selected' : null }, '仅 2.4G'),
					E('option', { 'value': '5g', 'selected': item.band === '5g' ? 'selected' : null }, '仅 5G')
				]);
				var sIn = E('input', { 'class': 'zmesh-input zmesh-input-sm', 'value': item.ssid, 'disabled': dis, 'placeholder': 'SSID 名称', 'input': function() { item.ssid = this.value; } });
				var eSel = E('select', { 'class': 'zmesh-select zmesh-select-sm', 'disabled': dis, 'change': function() { item.encryption = this.value; } }, [
					E('option', { 'value': 'psk2', 'selected': item.encryption === 'psk2' ? 'selected' : null }, 'WPA2-PSK'),
					E('option', { 'value': 'sae-mixed', 'selected': item.encryption === 'sae-mixed' ? 'selected' : null }, 'WPA2/WPA3'),
					E('option', { 'value': 'none', 'selected': item.encryption === 'none' ? 'selected' : null }, '不加密')
				]);
				var kIn = E('input', { 'class': 'zmesh-input zmesh-input-sm', 'type': 'password', 'value': item.key, 'disabled': dis, 'placeholder': '8~63 位密码', 'focus': function() { this.type = 'text'; }, 'blur': function() { this.type = 'password'; }, 'input': function() { item.key = this.value; } });
				var isoChk = E('input', { 'type': 'checkbox', 'checked': item.isolate ? 'checked' : null, 'disabled': dis, 'change': function() { item.isolate = this.checked; } });
				var delBtn = E('button', { 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger', 'type': 'button', 'disabled': dis, 'click': function() { extraBssState.splice(idx, 1); renderBssSlots(); } }, '删除');
				return E('tr', {}, [
					E('td', {}, enChk),
					E('td', {}, bandSel),
					E('td', {}, sIn),
					E('td', {}, eSel),
					E('td', {}, kIn),
					E('td', {}, isoChk),
					E('td', {}, delBtn)
				]);
			});
			dom.content(bssTableHost, E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, '启用'),
						E('th', {}, '频段'),
						E('th', {}, 'SSID 名称'),
						E('th', {}, '加密'),
						E('th', {}, '无线密码'),
						E('th', {}, '隔离'),
						E('th', {}, '操作')
					])),
					E('tbody', {}, rows)
				])
			]));
		}

		function applyLockState() {
			var meshOn = !!enInput.checked;
			var agentMode = isAgentMode();
			var lock = isFormLocked();
			disabledHint.style.display = meshOn ? 'none' : '';
			masterHint.style.display = (meshOn && roleSel.value === 'master') ? '' : 'none';
			agentHint.style.display = (meshOn && agentMode) ? '' : 'none';
			[ roleSel, blindWanChk ].forEach(function(el) {
				if (!meshOn)
					el.setAttribute('disabled', 'disabled');
				else
					el.removeAttribute('disabled');
			});
			[
				archSel, oemDirectChk, ssidInput, keyInput, showPwd, encSel, scInput,
				ssid5gInput, key5gInput, showPwd5g, enc5gSel,
				ssid5ghInput, key5ghInput, showPwd5gh, enc5ghSel,
				hiddenChk, mloChk, wifi5CompatChk, iotEn, iotSsid, iotKey,
				guestEn, guestSsid, guestKey, guestDurSel, addBssBtn
			].forEach(function(el) {
				if (lock)
					el.setAttribute('disabled', 'disabled');
				else
					el.removeAttribute('disabled');
			});
			if (saveBtn)
				saveBtn.textContent = !meshOn ? '保存（关闭 Mesh 服务）' : (agentMode ? '保存子节点设置' : '保存并全网同步');
			renderBssSlots();
		}

		var saveBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-primary',
			'click': function() {
				var wantOn = !!enInput.checked;
				saveBtn.setAttribute('disabled', 'disabled');
				api.saveQuick({
					enabled: wantOn,
					arch_mode: archSel.value,
					role: roleSel.value,
					oem_direct_pair: oemDirectChk.checked,
					blind_plug_wan: blindWanChk.checked,
					ssid: ssidInput.value,
					key: keyInput.value,
					encryption: encSel.value,
					ssid_5g: ssid5gInput.value,
					key_5g: key5gInput.value,
					encryption_5g: enc5gSel.value,
					ssid_5gh: ssid5ghInput.value,
					key_5gh: key5ghInput.value,
					encryption_5gh: enc5ghSel.value,
					hidden: hiddenChk.checked,
					smart_connect: scInput.checked,
					mlo_enable: mloChk.checked,
					wifi5_compat: wifi5CompatChk.checked,
					iot_enabled: iotEn.checked,
					iot_ssid: iotSsid.value,
					iot_key: iotKey.value,
					guest_enabled: guestEn.checked,
					guest_ssid: guestSsid.value,
					guest_key: guestKey.value,
					guest_duration_hours: Number(guestDurSel.value),
					extra_bss: extraBssState
				}).then(function(r) {
					saveBtn.removeAttribute('disabled');
					if (r && r.ok === false)
						ui.addTimeLimitedNotification(null, E('p', {}, r.error), 4000, 'danger');
					else if (!wantOn)
						ui.addTimeLimitedNotification(null, E('p', {}, 'Mesh 服务已关闭，后台进程已停止'), 3000, 'notice');
					else if (isAgentMode())
						ui.addTimeLimitedNotification(null, E('p', {}, 'Mesh 子节点模式已启用，接入主路由后将自动同步无线配置'), 3500, 'notice');
					else
						ui.addTimeLimitedNotification(null, E('p', {}, 'Mesh 服务已启动，Wi-Fi 与组网设置已保存并同步下发至全网在线节点'), 3000, 'notice');
				}).catch(function(err) {
					saveBtn.removeAttribute('disabled');
					ui.addTimeLimitedNotification(null, E('p', {}, '保存失败：' + ((err && err.message) ? err.message : '通信超时或服务异常')), 4000, 'danger');
				});
			}
		}, cfg.enabled ? '保存并全网同步' : '保存（关闭 Mesh 服务）');

		enInput.addEventListener('change', applyLockState);
		roleSel.addEventListener('change', applyLockState);
		applyLockState();

		return E('div', { 'class': 'zmesh-root' }, [
			disabledHint,
			agentHint,
			masterHint,
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '基本设置'),
						E('div', { 'class': 'zmesh-sub' }, '配置 Mesh 开关、协议模式与节点角色')
					])
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '启用 Mesh'), enInput ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '组网模式'), archSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '节点角色'), roleSel ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '无线回程配对支持'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							oemDirectChk,
							' 启用隐藏无线回程接口，支持 EasyMesh、TP-Link 易展及中兴子节点按键配对接入'
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '子节点 WAN 口盲插'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							blindWanChk,
							' 作为子节点接入时，若上联网线插在 WAN 口则自动并入局域网网桥'
						])
					])
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '无线网络设置'),
						E('div', { 'class': 'zmesh-sub' }, '配置主 Wi-Fi、IoT 与访客网络，保存后同步至已接入的子节点')
					])
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '双频合一'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							scInput,
							' 关闭后可分别为 2.4G 和 5G' + (showTriband5gh ? ' / 5G-High' : '') + ' 设置独立的 Wi-Fi 名称与密码'
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ ssidLabel, ssidInput ]),
					E('div', { 'class': 'zmesh-row' }, [
						keyLabel,
						E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, [
							keyInput,
							E('label', { 'style': 'font-size:12px;color:var(--zmesh-muted);display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [ showPwd, '显示密码' ])
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ encLabel, encSel ]),
					band5gBox,
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '隐藏主 Wi-Fi SSID'), hiddenChk ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, 'Wi-Fi 7 MLO'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							mloChk,
							' 对支持 Wi-Fi 7 的本机射频及兼容子节点启用多链路聚合 (MLO)'
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, 'Wi-Fi 5 兼容模式'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							wifi5CompatChk,
							' 提升老旧打印机、摄像头与旧款网卡的兼容性，关闭 Wi-Fi 6/7 扩展特性及强制 PMF'
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, '2.4G IoT 专用网络'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							iotEn,
							' 启用独立的 2.4G WPA2-PSK 网络，适配仅支持 2.4G 的智能家居设备'
						])
					]),
					iotBox,
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, '访客 Wi-Fi'), guestEn ]),
					guestBox
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, '额外无线网络 (多 SSID)'),
						E('div', { 'class': 'zmesh-sub' }, '最多可添加 4 个附加无线网络，保存后同步至兼容的 Mesh 子节点')
					]),
					addBssBtn
				]),
				bssTableHost,
				E('div', { 'style': 'margin-top:16px;' }, [ saveBtn ])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
