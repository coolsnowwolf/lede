// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require ui';
'require zmesh.api as api';

return view.extend({
	load: function() {
		api.ensureCss();
		return api.ensureI18n().then(function() {
			return Promise.all([ api.getConfig(), api.getDashboard() ]);
		});
	},

	render: function(res) {
		var cfg = res[0] || {};
		var dash = res[1] || {};
		var isAgent = (dash.role === 'agent' && (cfg.role === 'agent' || cfg.role === 'auto'));
		var showTriband5gh = !!(dash.has_triband_5gh || (cfg.ssid_5gh && cfg.ssid_5gh.length > 0));

		var enInput = E('input', { 'type': 'checkbox', 'checked': cfg.enabled ? 'checked' : null });
		var archSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'zmesh_hybrid', 'selected': cfg.arch_mode === 'zmesh_hybrid' || cfg.arch_mode === 'zwrt_hybrid' || !cfg.arch_mode ? 'selected' : null }, _('Hybrid Mode (Default; supports local nodes, EasyMesh, ZTE, and TP-Link Mesh+)')),
			E('option', { 'value': 'zte_oem_1905', 'selected': cfg.arch_mode === 'zte_oem_1905' ? 'selected' : null }, _('ZTE Mesh Compatibility Mode')),
			E('option', { 'value': 'easymesh_std', 'selected': cfg.arch_mode === 'easymesh_std' ? 'selected' : null }, _('Standard EasyMesh Mode')),
			E('option', { 'value': 'openwrt_batman', 'selected': cfg.arch_mode === 'openwrt_batman' ? 'selected' : null }, 'B.A.T.M.A.N. Advanced (bat0)'),
			E('option', { 'value': 'openwrt_roam', 'selected': cfg.arch_mode === 'openwrt_roam' ? 'selected' : null }, _('usteer / DAWN Coordinated Mode'))
		]);

		var roleSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'auto', 'selected': cfg.role === 'auto' ? 'selected' : null }, _('Auto Detect')),
			E('option', { 'value': 'controller', 'selected': cfg.role === 'controller' ? 'selected' : null }, _('Controller (with local Wi-Fi)')),
			E('option', { 'value': 'master', 'selected': cfg.role === 'master' ? 'selected' : null }, _('Wired Controller (manage agents only; keep local Wi-Fi unchanged)')),
			E('option', { 'value': 'agent', 'selected': cfg.role === 'agent' ? 'selected' : null }, _('Agent Node'))
		]);

		var oemDirectChk = E('input', { 'type': 'checkbox', 'checked': cfg.oem_direct_pair !== false ? 'checked' : null });
		var blindWanChk = E('input', { 'type': 'checkbox', 'checked': cfg.blind_plug_wan !== false ? 'checked' : null });
		var fttrCascadeChk = E('input', { 'type': 'checkbox', 'checked': cfg.fttr_cascade === true ? 'checked' : null });
		var disabledHint = E('div', { 'class': 'zmesh-banner zmesh-banner-warn', 'style': cfg.enabled ? 'display:none;' : '' }, [
			E('span', {}, _('Mesh is currently disabled: saving will stop all Mesh daemon processes (zmeshd), using no resources and leaving native Wi-Fi/WPS untouched. Check “Enable Mesh” and save to start.'))
		]);
		var masterHint = E('div', { 'class': 'zmesh-banner zmesh-banner-warn', 'style': (cfg.enabled && cfg.role === 'master') ? '' : 'display:none;' }, [
			E('span', {}, _('Wired Controller mode selected: this device only dispatches Mesh config to agents without altering its own wireless interfaces. Connect new agents to a LAN port via Ethernet to pair.'))
		]);

		var scInput = E('input', { 'type': 'checkbox', 'checked': cfg.smart_connect !== false ? 'checked' : null });
		var ssidLabel = E('label', {}, (cfg.smart_connect !== false) ? _('Main Wi-Fi SSID') : _('2.4G Wi-Fi SSID'));
		var keyLabel = E('label', {}, (cfg.smart_connect !== false) ? _('Main Wi-Fi Passphrase') : _('2.4G Wi-Fi Passphrase'));
		var encLabel = E('label', {}, (cfg.smart_connect !== false) ? _('Security Encryption') : _('2.4G Security Encryption'));
		var ssidInput = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': cfg.ssid || 'ZMesh' });
		var keyInput = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.key || '', 'placeholder': _('8-63 character passphrase (leave empty for Open)') });
		var showPwd = E('input', { 'type': 'checkbox', 'change': function() { keyInput.type = this.checked ? 'text' : 'password'; } });
		var encSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'sae-mixed', 'selected': cfg.encryption === 'sae-mixed' ? 'selected' : null }, _('WPA2-PSK / WPA3-SAE Mixed (Recommended for modern phones & smart home)')),
			E('option', { 'value': 'sae', 'selected': cfg.encryption === 'sae' ? 'selected' : null }, _('WPA3-SAE Personal Only')),
			E('option', { 'value': 'psk2', 'selected': cfg.encryption === 'psk2' ? 'selected' : null }, _('WPA2-PSK (AES) Compatibility Mode (for legacy vendor agents)')),
			E('option', { 'value': 'none', 'selected': cfg.encryption === 'none' ? 'selected' : null }, _('Open (No Encryption)'))
		]);

		var default5gSsid = cfg.ssid_5g || ((cfg.ssid || 'ZMesh') + (cfg.essid_suffix || '-5G')).slice(0, 32);
		var default5gKey = (cfg.key_5g !== undefined && cfg.key_5g !== null) ? cfg.key_5g : (cfg.key || '');
		var default5gEnc = cfg.encryption_5g || cfg.encryption || 'sae-mixed';
		var ssid5gInput = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': default5gSsid, 'placeholder': _('Custom 5G Wi-Fi SSID (1~32 bytes)') });
		var key5gInput = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': default5gKey, 'placeholder': _('8-63 character 5G passphrase (leave empty for Open)') });
		var showPwd5g = E('input', { 'type': 'checkbox', 'change': function() { key5gInput.type = this.checked ? 'text' : 'password'; } });
		var enc5gSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'sae-mixed', 'selected': default5gEnc === 'sae-mixed' ? 'selected' : null }, _('WPA2-PSK / WPA3-SAE Mixed (Recommended)')),
			E('option', { 'value': 'sae', 'selected': default5gEnc === 'sae' ? 'selected' : null }, _('WPA3-SAE Personal Only')),
			E('option', { 'value': 'psk2', 'selected': default5gEnc === 'psk2' ? 'selected' : null }, _('WPA2-PSK (AES) Compatible')),
			E('option', { 'value': 'none', 'selected': default5gEnc === 'none' ? 'selected' : null }, _('Open (No Encryption)'))
		]);

		var default5ghSsid = cfg.ssid_5gh || '';
		var default5ghKey = (cfg.key_5gh !== undefined && cfg.key_5gh !== null) ? cfg.key_5gh : default5gKey;
		var default5ghEnc = cfg.encryption_5gh || default5gEnc;
		var ssid5ghInput = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': default5ghSsid, 'placeholder': _('Optional: Dedicated 5G-High (Ch 149~165) SSID for tri-band models; leave empty to follow 5G') });
		var key5ghInput = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': default5ghKey, 'placeholder': _('8-63 character 5G-High passphrase') });
		var showPwd5gh = E('input', { 'type': 'checkbox', 'change': function() { key5ghInput.type = this.checked ? 'text' : 'password'; } });
		var enc5ghSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': 'sae-mixed', 'selected': default5ghEnc === 'sae-mixed' ? 'selected' : null }, _('WPA2-PSK / WPA3-SAE Mixed (Recommended)')),
			E('option', { 'value': 'sae', 'selected': default5ghEnc === 'sae' ? 'selected' : null }, _('WPA3-SAE Personal Only')),
			E('option', { 'value': 'psk2', 'selected': default5ghEnc === 'psk2' ? 'selected' : null }, _('WPA2-PSK (AES) Compatible')),
			E('option', { 'value': 'none', 'selected': default5ghEnc === 'none' ? 'selected' : null }, _('Open (No Encryption)'))
		]);

		var band5ghBox = E('div', {
			'style': 'display:' + ((cfg.smart_connect === false && showTriband5gh) ? 'flex' : 'none') + ';flex-direction:column;gap:12px;padding-top:10px;border-top:1px dashed var(--zmesh-border,#d8e0ea);'
		}, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('5G-High Wi-Fi SSID')), ssid5ghInput ]),
			E('div', { 'class': 'zmesh-row' }, [
				E('label', {}, _('5G-High Wi-Fi Passphrase')),
				E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, [
					key5ghInput,
					E('label', { 'style': 'font-size:12px;color:var(--zmesh-muted);display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [ showPwd5gh, _('Show passphrase') ])
				])
			]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('5G-High Security Encryption')), enc5ghSel ])
		]);

		var band5gBox = E('div', {
			'style': 'display:' + ((cfg.smart_connect !== false) ? 'none' : 'flex') + ';flex-direction:column;gap:12px;padding-top:10px;border-top:1px dashed var(--zmesh-border,#d8e0ea);'
		}, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('5G Wi-Fi SSID')), ssid5gInput ]),
			E('div', { 'class': 'zmesh-row' }, [
				E('label', {}, _('5G Wi-Fi Passphrase')),
				E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, [
					key5gInput,
					E('label', { 'style': 'font-size:12px;color:var(--zmesh-muted);display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [ showPwd5g, _('Show passphrase') ])
				])
			]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('5G Security Encryption')), enc5gSel ]),
			band5ghBox
		]);

		function syncSmartConnectUi() {
			var unified = scInput.checked;
			ssidLabel.textContent = unified ? _('Main Wi-Fi SSID') : _('2.4G Wi-Fi SSID');
			keyLabel.textContent = unified ? _('Main Wi-Fi Passphrase') : _('2.4G Wi-Fi Passphrase');
			encLabel.textContent = unified ? _('Security Encryption') : _('2.4G Security Encryption');
			band5gBox.style.display = unified ? 'none' : 'flex';
			band5ghBox.style.display = (!unified && showTriband5gh) ? 'flex' : 'none';
			if (!unified) {
				var cur2g = ssidInput.value.trim();
				var cur5g = ssid5gInput.value.trim();
				var sfx = cfg.essid_suffix || '-5G';
				if (!cur5g || (cur2g && cur5g === cur2g))
					ssid5gInput.value = ((cur2g || 'ZMesh') + sfx).slice(0, 32);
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
		var iotSsid = E('input', { 'class': 'zmesh-input', 'type': 'text', 'maxlength': '32', 'value': cfg.iot_ssid || ((cfg.ssid || 'ZMesh') + '-IoT') });
		var iotKey = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.iot_key || '', 'placeholder': _('8-63 character WPA2-PSK passphrase (empty for Open)') });
		var iotBox = E('div', { 'style': 'display:' + (cfg.iot_enabled ? 'flex' : 'none') + ';flex-direction:column;gap:12px;' }, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('2.4G IoT SSID')), iotSsid ]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('2.4G IoT Passphrase')), iotKey ])
		]);
		iotEn.addEventListener('change', function() {
			iotBox.style.display = iotEn.checked ? 'flex' : 'none';
		});

		var guestEn = E('input', { 'type': 'checkbox', 'checked': cfg.guest_enabled ? 'checked' : null });
		var guestSsid = E('input', { 'class': 'zmesh-input', 'type': 'text', 'value': cfg.guest_ssid || 'ZMesh-Guest' });
		var guestKey = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.guest_key || '', 'placeholder': _('Leave empty for Open Guest Wi-Fi, or enter an 8~63 char passphrase') });
		var guestDurSel = E('select', { 'class': 'zmesh-select' }, [
			E('option', { 'value': '0', 'selected': Number(cfg.guest_duration_hours || 0) === 0 ? 'selected' : null }, _('Always On (No Auto-Off)')),
			E('option', { 'value': '2', 'selected': Number(cfg.guest_duration_hours) === 2 ? 'selected' : null }, _('Auto-off after 2 hours')),
			E('option', { 'value': '4', 'selected': Number(cfg.guest_duration_hours) === 4 ? 'selected' : null }, _('Auto-off after 4 hours')),
			E('option', { 'value': '8', 'selected': Number(cfg.guest_duration_hours) === 8 ? 'selected' : null }, _('Auto-off after 8 hours')),
			E('option', { 'value': '24', 'selected': Number(cfg.guest_duration_hours) === 24 ? 'selected' : null }, _('Auto-off after 24 hours'))
		]);
		var guestBox = E('div', { 'style': 'display:' + (cfg.guest_enabled ? 'flex' : 'none') + ';flex-direction:column;gap:12px;' }, [
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Guest Wi-Fi SSID')), guestSsid ]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Guest Wi-Fi Passphrase')), guestKey ]),
			E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Guest Auto-Off Timer')), guestDurSel ])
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
		function isFormLocked() {
			return (!enInput.checked) || (roleSel.value === 'agent') || (roleSel.value === 'auto' && dash.role === 'agent');
		}

		var addBssBtn = E('button', {
			'class': 'zmesh-btn zmesh-btn-sm',
			'type': 'button',
			'click': function() {
				if (isFormLocked())
					return;
				if (extraBssState.length >= 4) {
					ui.addTimeLimitedNotification(null, E('p', {}, _('Up to 4 extra multi-SSID slots supported')), 3500, 'warning');
					return;
				}
				extraBssState.push({
					enabled: true,
					band: '2g',
					ssid: (ssidInput.value || cfg.ssid || 'ZMesh') + '-IoT',
					key: keyInput.value || cfg.key || '',
					encryption: 'psk2',
					hidden: false,
					isolate: false
				});
				renderBssSlots();
			}
		}, _('+ Add SSID Slot'));

		function renderBssSlots() {
			var locked = isFormLocked();
			var dis = locked ? 'disabled' : null;
			if (!extraBssState.length) {
				dom.content(bssTableHost, E('div', { 'class': 'zmesh-sub' },
					_('No additional wireless networks configured. Click the button at top right to add a dedicated 2.4G smart-home or auxiliary SSID.')));
				return;
			}
			var rows = extraBssState.map(function(item, idx) {
				var enChk = E('input', { 'type': 'checkbox', 'checked': item.enabled ? 'checked' : null, 'disabled': dis, 'change': function() { item.enabled = this.checked; } });
				var bandSel = E('select', { 'class': 'zmesh-select zmesh-select-sm', 'disabled': dis, 'change': function() { item.band = this.value; } }, [
					E('option', { 'value': 'both', 'selected': item.band === 'both' ? 'selected' : null }, _('Dual-Band')),
					E('option', { 'value': '2g', 'selected': item.band === '2g' ? 'selected' : null }, _('2.4G Only')),
					E('option', { 'value': '5g', 'selected': item.band === '5g' ? 'selected' : null }, _('5G Only'))
				]);
				var sIn = E('input', { 'class': 'zmesh-input zmesh-input-sm', 'value': item.ssid, 'disabled': dis, 'placeholder': _('SSID'), 'input': function() { item.ssid = this.value; } });
				var eSel = E('select', { 'class': 'zmesh-select zmesh-select-sm', 'disabled': dis, 'change': function() { item.encryption = this.value; } }, [
					E('option', { 'value': 'psk2', 'selected': item.encryption === 'psk2' ? 'selected' : null }, 'WPA2-PSK'),
					E('option', { 'value': 'sae-mixed', 'selected': item.encryption === 'sae-mixed' ? 'selected' : null }, 'WPA2/WPA3'),
					E('option', { 'value': 'none', 'selected': item.encryption === 'none' ? 'selected' : null }, _('Open'))
				]);
				var kIn = E('input', { 'class': 'zmesh-input zmesh-input-sm', 'type': 'password', 'value': item.key, 'disabled': dis, 'placeholder': _('8-63 chars'), 'focus': function() { this.type = 'text'; }, 'blur': function() { this.type = 'password'; }, 'input': function() { item.key = this.value; } });
				var isoChk = E('input', { 'type': 'checkbox', 'checked': item.isolate ? 'checked' : null, 'disabled': dis, 'change': function() { item.isolate = this.checked; } });
				var delBtn = E('button', { 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger', 'type': 'button', 'disabled': dis, 'click': function() { extraBssState.splice(idx, 1); renderBssSlots(); } }, _('Remove'));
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
						E('th', {}, _('Enable')),
						E('th', {}, _('Band')),
						E('th', {}, _('SSID')),
						E('th', {}, _('Encryption')),
						E('th', {}, _('Passphrase')),
						E('th', {}, _('Isolate')),
						E('th', {}, _('Action'))
					])),
					E('tbody', {}, rows)
				])
			]));
		}

		function applyLockState() {
			var meshOn = !!enInput.checked;
			var lock = isFormLocked();
			disabledHint.style.display = meshOn ? 'none' : '';
			masterHint.style.display = (meshOn && roleSel.value === 'master') ? '' : 'none';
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
				saveBtn.textContent = meshOn ? _('Save & Sync Mesh') : _('Save (Stop Mesh Service)');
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
					fttr_cascade: fttrCascadeChk.checked,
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
						ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || '') ]), 4000, 'danger');
					else if (!wantOn)
						ui.addTimeLimitedNotification(null, E('p', {}, _('Mesh service disabled; background daemon stopped')), 3000, 'notice');
					else
						ui.addTimeLimitedNotification(null, E('p', {}, _('Mesh service started; Wi-Fi and topology settings saved and synced to online nodes')), 3000, 'notice');
				}).catch(function() {
					saveBtn.removeAttribute('disabled');
				});
			}
		}, cfg.enabled ? _('Save & Sync Mesh') : _('Save (Stop Mesh Service)'));

		enInput.addEventListener('change', applyLockState);
		roleSel.addEventListener('change', applyLockState);
		applyLockState();

		return E('div', { 'class': 'zmesh-root' }, [
			disabledHint,
			(isAgent && cfg.enabled) ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, _('Currently in Agent mode; wireless settings are synced by the controller. To switch to Controller, change “Node Role” and save.'))
			]) : '',
			masterHint,
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('General Settings')),
						E('div', { 'class': 'zmesh-sub' }, _('Configure Mesh toggle, protocol mode, and node role'))
					])
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Enable Mesh')), enInput ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Mesh Architecture')), archSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Node Role')), roleSel ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Wireless Backhaul Pairing Support')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							oemDirectChk,
							(' ' + _('Enable hidden wireless backhaul interface for button-pairing EasyMesh, TP-Link Mesh+, and ZTE agent nodes'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Agent WAN Port Auto-Bridge')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							blindWanChk,
							(' ' + _('When joining as an agent, automatically bridge the WAN port into br-lan if the uplink cable is plugged into WAN'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('FTTR Optical Cascade (Daisy-Chain)')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							fttrCascadeChk,
							(' ' + _('Allow this FTTR node to join an upstream ZWRT FTTR Master while serving downstream sub-ONTs (enables bridge STP loop protection)'))
						])
					])
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Wireless Network Settings')),
						E('div', { 'class': 'zmesh-sub' }, _('Configure Main Wi-Fi, IoT, and Guest networks; synced to joined agents upon saving'))
					])
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Smart Connect (Dual-Band Merge)')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							scInput,
							(' ' + _('When disabled, you can configure 2.4G and 5G')) + (showTriband5gh ? ' / 5G-High' : '') + (' ' + _('with separate Wi-Fi SSIDs and passphrases'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ ssidLabel, ssidInput ]),
					E('div', { 'class': 'zmesh-row' }, [
						keyLabel,
						E('div', { 'style': 'display:flex;flex-direction:column;gap:6px;' }, [
							keyInput,
							E('label', { 'style': 'font-size:12px;color:var(--zmesh-muted);display:inline-flex;align-items:center;gap:6px;cursor:pointer;' }, [ showPwd, _('Show Passphrase') ])
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ encLabel, encSel ]),
					band5gBox,
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Hide Main Wi-Fi SSID')), hiddenChk ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, 'Wi-Fi 7 MLO'),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							mloChk,
							(' ' + _('Enable Multi-Link Operation (MLO) for local Wi-Fi 7 radios and compatible agents'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Wi-Fi 5 Compatibility Mode')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							wifi5CompatChk,
							(' ' + _('Improve compatibility with legacy printers, cameras, and older NICs by disabling Wi-Fi 6/7 extensions and mandatory PMF'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('2.4G IoT Network')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							iotEn,
							(' ' + _('Enable an isolated 2.4G WPA2-PSK network for 2.4G-only smart home devices'))
						])
					]),
					iotBox,
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Guest Wi-Fi')), guestEn ]),
					guestBox
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Additional Wireless Networks (Multi-SSID)')),
						E('div', { 'class': 'zmesh-sub' }, _('Add up to 4 additional wireless networks, synced to compatible Mesh agents on save'))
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
