// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require ui';
'require zmesh.api as api';

var WEEK_LABELS = [
	{ d: '1', t: _('Mon') },
	{ d: '2', t: _('Tue') },
	{ d: '3', t: _('Wed') },
	{ d: '4', t: _('Thu') },
	{ d: '5', t: _('Fri') },
	{ d: '6', t: _('Sat') },
	{ d: '0', t: _('Sun') }
];

return view.extend({
	load: function() {
		api.ensureCss();
		return api.ensureI18n().then(function() {
			return Promise.all([ api.getConfig(), api.getDashboard(), api.getRoamStatus() ]);
		});
	},

	render: function(res) {
		var cfg = res[0] || {};
		var dash = res[1] || {};
		var roamSt = res[2] || dash.roam_engine || {};
		var nodes = dash.nodes || [];
		var protos = dash.protocols || {};
		var isEnabled = !!cfg.enabled;
		var isAgent = (isEnabled && dash.role === 'agent');
		var disAttr = isAgent ? 'disabled' : null;

		var cur11rMode = String(cfg.roam_11r_mode || cfg.roam_11r || (cfg.ieee80211r === false ? '0' : 'auto'));
		if (cur11rMode !== '0' && cur11rMode !== '1')
			cur11rMode = 'auto';
		var hasHeteroNodes = !!roamSt.has_hetero_nodes || nodes.some(function(n) {
			return !n.is_local && api.isOemStockProto(n.proto);
		});
		var ftWarnBanner = E('div', {
			'class': 'zmesh-banner zmesh-banner-warn',
			'style': (cur11rMode === '1' && hasHeteroNodes) ? 'margin-bottom:10px;' : 'display:none;margin-bottom:10px;'
		}, [
			E('span', {}, _('Heterogeneous OEM nodes detected in topology: forcing 802.11r ON without shared R0KH/R1KH keys may cause iOS/Android FT roaming authentication failures. “Smart Homogeneous Auto” is strongly recommended.'))
		]);
		var r11Sel = E('select', {
			'class': 'zmesh-select',
			'disabled': disAttr,
			'change': function() {
				ftWarnBanner.style.display = (this.value === '1' && hasHeteroNodes) ? '' : 'none';
			}
		}, [
			E('option', { 'value': 'auto', 'selected': cur11rMode === 'auto' ? 'selected' : null }, _('Smart Homogeneous Auto (Recommended)')),
			E('option', { 'value': '0', 'selected': cur11rMode === '0' ? 'selected' : null }, _('Disabled (802.11k/v Compatibility Mode)')),
			E('option', { 'value': '1', 'selected': cur11rMode === '1' ? 'selected' : null }, _('Force Enabled (Homogeneous White-Box Only)'))
		]);
		var mdIn = E('input', { 'class': 'zmesh-input', 'value': cfg.mobility_domain || '5a4d', 'maxlength': '4', 'disabled': disAttr });
		var ftDsSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr }, [
			E('option', { 'value': '0', 'selected': !cfg.ft_over_ds ? 'selected' : null }, _('FT-over-Air (Default)')),
			E('option', { 'value': '1', 'selected': cfg.ft_over_ds ? 'selected' : null }, 'FT-over-DS')
		]);
		var k11 = E('input', { 'type': 'checkbox', 'checked': cfg.ieee80211k !== false ? 'checked' : null, 'disabled': disAttr });
		var v11 = E('input', { 'type': 'checkbox', 'checked': cfg.ieee80211v !== false ? 'checked' : null, 'disabled': disAttr });
		var bandSteerChk = E('input', { 'type': 'checkbox', 'checked': cfg.band_steer !== false ? 'checked' : null, 'disabled': disAttr });
		var roamAutoChk = E('input', { 'type': 'checkbox', 'checked': cfg.roam_auto_steer !== false ? 'checked' : null, 'disabled': disAttr });
		var roamHystIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '2', 'max': '25', 'value': String(cfg.roam_hysteresis || 8), 'disabled': disAttr });
		var rssi2gIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '-95', 'max': '-40', 'value': String(cfg.roam_rssi_2g || -78), 'disabled': disAttr });
		var rssi5gIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '-95', 'max': '-40', 'value': String(cfg.roam_rssi_5g || cfg.rssi_steer_threshold || -74), 'disabled': disAttr });
		var roamForceChk = E('input', { 'type': 'checkbox', 'checked': cfg.roam_force ? 'checked' : null, 'disabled': disAttr });
		var beaconIntIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '40', 'max': '1000', 'value': String(cfg.beacon_interval || 100), 'disabled': disAttr });

		var bhModeSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr }, [
			E('option', { 'value': 'auto', 'selected': cfg.backhaul_mode === 'auto' ? 'selected' : null }, _('Wired first; auto-failover to wireless backhaul')),
			E('option', { 'value': 'wired', 'selected': cfg.backhaul_mode !== 'auto' && cfg.backhaul_mode !== 'wireless' ? 'selected' : null }, _('Wired Backhaul Only')),
			E('option', { 'value': 'wireless', 'selected': cfg.backhaul_mode === 'wireless' ? 'selected' : null }, _('Wireless Backhaul Only (802.11s)'))
		]);
		var bhChSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr },
			[ '36', '40', '44', '48', '149', '153', '157', '161', '165' ].map(function(c) {
				return E('option', { 'value': c, 'selected': String(cfg.backhaul_channel || '36') === c ? 'selected' : null },
					(_('5G Channel') + ' ') + c);
			}));
		var meshIdIn = E('input', { 'class': 'zmesh-input', 'value': cfg.mesh_id || 'ZMesh-11S-BACKHAUL', 'disabled': disAttr });
		var meshKeyIn = E('input', { 'class': 'zmesh-input', 'type': 'password', 'value': cfg.mesh_key || '', 'placeholder': _('8~63 character key; leave empty to keep current'), 'disabled': disAttr });
		var meshRssiIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '-95', 'max': '-40', 'value': String(cfg.mesh_rssi_threshold || -78), 'disabled': disAttr });
		var marketSignIn = E('input', { 'class': 'zmesh-input', 'value': cfg.market_sign || '8000', 'maxlength': '16', 'disabled': disAttr });
		var meshV2Chk = E('input', { 'type': 'checkbox', 'checked': cfg.mesh_v2 ? 'checked' : null, 'disabled': disAttr });
		var wpsGateChk = E('input', { 'type': 'checkbox', 'checked': cfg.wps_gate_1905 !== false ? 'checked' : null, 'disabled': disAttr });
		var woeInfo = (cfg.woe && typeof cfg.woe === 'object') ? cfg.woe : { supported: false };
		var woeChk = E('input', {
			'type': 'checkbox',
			'checked': woeInfo.configured !== false ? 'checked' : null,
			'disabled': (disAttr || !woeInfo.supported) ? 'disabled' : null
		});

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
					ui.addTimeLimitedNotification(null, E('p', {}, _('Up to 8 schedule rules supported')), 3500, 'warning');
					return;
				}
				timerState.push({ enabled: true, scope: 'led', start: '23:00', end: '07:00', days: '0,1,2,3,4,5,6' });
				renderTimers();
			}
		}, _('+ Add Schedule Rule'));

		function renderTimers() {
			if (!timerState.length) {
				dom.content(timerHost, E('div', { 'class': 'zmesh-sub' },
					_('No schedule rules configured (supports mesh-wide night LED off, fronthaul/guest Wi-Fi quiet hours, and scheduled reboot; never triggers before NTP sync).')));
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
						E('option', { 'value': 'led', 'selected': tr.scope === 'led' ? 'selected' : null }, _('Mesh-Wide Night LED Off')),
						E('option', { 'value': 'all', 'selected': tr.scope === 'all' ? 'selected' : null }, _('Mesh-Wide Fronthaul Wi-Fi Quiet')),
						E('option', { 'value': 'guest', 'selected': tr.scope === 'guest' ? 'selected' : null }, _('Guest Wi-Fi Quiet Only')),
						E('option', { 'value': 'reboot', 'selected': tr.scope === 'reboot' ? 'selected' : null }, _('Scheduled Reboot (Start Time Only)'))
					])),
					E('td', {}, E('input', { 'class': 'zmesh-input zmesh-input-sm', 'type': 'time', 'value': tr.start, 'disabled': disAttr, 'change': function() { tr.start = this.value; } })),
					E('td', {}, endInput),
					E('td', {}, E('div', { 'class': 'zmesh-days' }, dayBoxes)),
					E('td', {}, !isAgent ? E('button', { 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger', 'type': 'button', 'click': function() { timerState.splice(idx, 1); renderTimers(); } }, _('Remove')) : '-')
				]);
			});
			dom.content(timerHost, E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Enable')),
						E('th', {}, _('Schedule Type')),
						E('th', {}, _('Start / Trigger Time')),
						E('th', {}, _('Restore Time')),
						E('th', {}, _('Repeat Days')),
						E('th', {}, _('Action'))
					])),
					E('tbody', {}, rows)
				])
			]));
		}
		renderTimers();

		var aclModeSel = E('select', { 'class': 'zmesh-select', 'disabled': disAttr }, [
			E('option', { 'value': 'disabled', 'selected': cfg.acl_mode !== 'deny' && cfg.acl_mode !== 'allow' ? 'selected' : null }, _('Disable MAC Access Control')),
			E('option', { 'value': 'deny', 'selected': cfg.acl_mode === 'deny' ? 'selected' : null }, _('Blacklist (Block listed clients across all nodes and kick immediately)')),
			E('option', { 'value': 'allow', 'selected': cfg.acl_mode === 'allow' ? 'selected' : null }, _('Whitelist (Allow only listed clients to associate)'))
		]);
		var aclMacs = Array.isArray(cfg.acl_macs) ? cfg.acl_macs.slice() : [];
		var aclTagsHost = E('div');
		var macManualIn = E('input', { 'class': 'zmesh-input', 'placeholder': _('Enter client MAC, e.g. AA:BB:CC:DD:EE:FF'), 'disabled': disAttr });

		var onlineClientOpts = [ E('option', { 'value': '' }, _('Quick-pick from online wireless clients...')) ];
		var seenCli = {};
		nodes.forEach(function(n) {
			(n.clients || []).forEach(function(c) {
				var m = String(c.mac || '').toLowerCase();
				if (m && !seenCli[m]) {
					seenCli[m] = true;
					onlineClientOpts.push(E('option', { 'value': m }, [ m + ' (' + (n.alias || n.hostname || n.node_id) + ')' ]));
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
				ui.addTimeLimitedNotification(null, E('p', {}, _('Please enter a valid 6-byte hex MAC address (e.g. aa:bb:cc:dd:ee:ff)')), 3500, 'warning');
				return;
			}
			if ((parseInt(m.slice(0, 2), 16) & 1) !== 0 || m === '00:00:00:00:00:00') {
				ui.addTimeLimitedNotification(null, E('p', {}, _('Cannot add multicast, broadcast, or all-zero MAC addresses')), 3500, 'warning');
				return;
			}
			if (aclMacs.indexOf(m) >= 0)
				return;
			if (aclMacs.length >= 32) {
				ui.addTimeLimitedNotification(null, E('p', {}, _('MAC access control list supports up to 32 clients')), 3500, 'warning');
				return;
			}
			aclMacs.push(m);
			renderAclTags();
		}

		function renderAclTags() {
			if (!aclMacs.length) {
				dom.content(aclTagsHost, E('div', { 'class': 'zmesh-sub' },
					_('List is empty. Added entries will sync to the controller and all compatible Mesh agents.')));
				return;
			}
			dom.content(aclTagsHost, E('div', { 'class': 'zmesh-mac-tags' }, aclMacs.map(function(m, idx) {
				return E('span', { 'class': 'zmesh-mac-tag' }, [
					E('span', {}, [ String(m) ]),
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
			var tone = (v.status === 'native' || v.status === 'builtin') ? 'ok' :
				(v.status === 'interop' ? 'accent' :
					((v.status === 'plugin' || v.status === 'dynamic') ? 'purple' : 'muted'));
			var stText = v.status === 'native' ? _('Native Support') :
				(v.status === 'builtin' ? _('Built-in Loaded') :
					(v.status === 'interop' ? _('Standard Interop') :
						((v.status === 'plugin' || v.status === 'dynamic') ? _('Extended Support') :
							(v.status === 'unloaded' ? _('Not Loaded') :
								(v.status === 'not_installed' ? _('Not Installed') : _('Basic Detection'))))));
			return E('tr', {}, [
				E('td', { 'style': 'font-weight:600;' }, v.vendor ? _(v.vendor) : ''),
				E('td', { 'style': 'font-family:var(--zmesh-mono);' }, v.oui),
				E('td', {}, api.pill(tone, stText)),
				E('td', {}, v.note ? _(v.note) : '')
			]);
		});

		var halRows = nodes.map(function(n) {
			var r0 = (n.radios && n.radios[0]) || {};
			var drv = String(n.driver || r0.driver || '');
			var accelName = (drv === 'mtwifi') ? _('MTK WED Hardware Offload') : ((drv === 'ath11k' || drv === 'ath12k') ? _('QCA Hardware Offload') : _('Wireless Hardware Offload (WOE)'));
			var accel = (r0.woe && r0.woe.supported) ?
				(r0.woe.active ? (accelName + (' ' + _('Enabled'))) : (accelName + (' ' + _('Not Enabled')))) :
				(n.proto === 'zte-1905' ? _('ZTE Standard Forwarding') :
					(n.proto === 'tplink-easymesh' ? _('TP-Link Mesh+ Standard Forwarding') :
						(n.proto === 'ext-ap' ? _('Wired AP Forwarding') : _('Standard Forwarding'))));
			var bhCap = (n.proto === 'tplink-easymesh' ? _('EasyMesh / Wired Backhaul') :
				(n.proto === 'ext-ap' ? _('Wired Access') :
					(r0.supports_80211s ? _('Wired / 802.11s / WDS') :
						(drv === 'mtwifi' ? _('Wired / MWDS') :
							(r0.supports_wds ? _('Wired / WDS') : _('EasyMesh / Wired'))))));
			return E('tr', {}, [
				E('td', {}, [ String(n.alias || n.hostname || n.node_id) ]),
				E('td', {}, api.pill('accent', api.protoTag(n))),
				E('td', {}, [ String(bhCap) ]),
				E('td', {}, [ String(accel) ])
			]);
		});

		var saveAdvBtn = !isAgent ? E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-primary',
			'click': function() {
				saveAdvBtn.setAttribute('disabled', 'disabled');
				api.saveAdvanced({
					roam_11r_mode: r11Sel.value,
					roam_11r: r11Sel.value,
					ieee80211r: r11Sel.value !== '0',
					mobility_domain: mdIn.value,
					ft_over_ds: ftDsSel.value === '1',
					ieee80211k: k11.checked,
					ieee80211v: v11.checked,
					band_steer: bandSteerChk.checked,
					roam_auto_steer: roamAutoChk.checked,
					roam_hysteresis: Number(roamHystIn.value),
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
					woe_hw_offload: woeInfo.supported ? woeChk.checked : undefined,
					market_sign: marketSignIn.value,
					mesh_v2: meshV2Chk.checked,
					wps_gate_1905: wpsGateChk.checked,
					acl_mode: aclModeSel.value,
					acl_macs: aclMacs,
					timers: timerState
				}).then(function(r) {
					saveAdvBtn.removeAttribute('disabled');
					if (r && r.ok === false)
						ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || '') ]), 4000, 'danger');
					else if (r && r.woe_reboot_required)
						ui.addTimeLimitedNotification(null, E('p', {}, _('Settings saved. Reboot required for mt7915e WOE offload change to take effect.')), 5000, 'notice');
					else if (r && r.enabled === false)
						ui.addTimeLimitedNotification(null, E('p', {}, _('Advanced settings saved (Mesh is disabled; will take effect once enabled)')), 3000, 'notice');
					else
						ui.addTimeLimitedNotification(null, E('p', {}, _('Roaming parameters, security gating, schedules, and MAC access control saved and synced')), 3000, 'notice');
				}).catch(function() {
					saveAdvBtn.removeAttribute('disabled');
				});
			}
		}, _('Save Settings')) : '';

		/* Mesh Protocol Diagnostic Card */
		var diagHost = E('div', { 'class': 'zmesh-sub' }, isEnabled ? _('Loading diagnostics...') : _('Mesh is currently disabled; protocol diagnostics service is not running.'));
		var sniffBtn = (!isAgent && isEnabled) ? E('button', {
			'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
			'type': 'button',
			'click': function() {
				sniffBtn.setAttribute('disabled', 'disabled');
				api.meshAction({ cmd: 'oem_sniff', seconds: 30 }).then(function(r) {
					sniffBtn.removeAttribute('disabled');
					if (r && r.ok === false) {
						ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || _('Failed to start diagnostic capture')) ]), 4000, 'danger');
						return;
					}
					ui.addTimeLimitedNotification(null, E('p', {}, _('Started 30s protocol handshake and wireless beacon capture')), 3000, 'notice');
					window.setTimeout(loadDiagPanel, 800);
				}).catch(function() {
					sniffBtn.removeAttribute('disabled');
				});
			}
		}, _('Start 30s Diagnostic Capture')) : '';

		var refreshDiagBtn = E('button', {
			'class': 'zmesh-btn zmesh-btn-sm',
			'type': 'button',
			'click': function() { loadDiagPanel(); }
		}, _('Refresh'));

		function renderDiagPanel(d) {
			var info = d || {};
			var entries = Array.isArray(info.entries) ? info.entries : [];
			var airList = Array.isArray(info.air_candidates) ? info.air_candidates : [];
			var statusPills = [
				info.active ?
					api.pill('accent', (_('Capturing ·') + ' ') + (info.remaining_sec || 0) + (' ' + _('sec remaining'))) :
					api.pill('muted', _('Idle (logs protocol event summaries only; excludes passphrases and keys)'))
			];
			if ((info.tp_dec_ok || 0) > 0 || (info.tp_dec_fail || 0) > 0) {
				statusPills.push(api.pill((info.tp_dec_fail || 0) > 0 ? 'warn' : 'ok',
					(_('Encrypted tunnel packets: OK') + ' ') + (info.tp_dec_ok || 0) + (' ' + _('/ Fragmented') + ' ') + (info.tp_dec_frag_ok || 0) + (' ' + _('/ Failed') + ' ') + (info.tp_dec_fail || 0)));
			}
			if ((info.btm_report_ok || 0) > 0 || (info.btm_report_reject || 0) > 0) {
				statusPills.push(api.pill('cyan',
					(_('802.11v roaming responses: Accepted') + ' ') + (info.btm_report_ok || 0) + (' ' + _('/ Rejected') + ' ') + (info.btm_report_reject || 0)));
			}

			var frameBlock = entries.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-top:10px;' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Time / Interface')),
						E('th', {}, _('Device MAC')),
						E('th', {}, _('Event')),
						E('th', {}, _('Details'))
					])),
					E('tbody', {}, entries.map(function(e) {
						var ageDesc = (e.age_sec != null ? ('-' + e.age_sec + 's') : (e.ts_mono != null ? (e.ts_mono + 's') : '-')) +
							(e.ifname ? (' · ' + e.ifname) : '');
						var stageDesc = String(e.stage || e.proto || e.ethertype || '-');
						var noteDesc = String(e.detail || e.note || e.summary || '-');
						return E('tr', {}, [
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(ageDesc) ]),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(e.src_mac || e.peer_mac || '-') ]),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(stageDesc) ]),
							E('td', {}, [ String(noteDesc) ])
						]);
					}))
				])
			]) : E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' }, _('No recent protocol events (click “Start 30s Diagnostic Capture” to inspect logs during pairing or troubleshooting).'));

			var airBlock = airList.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-top:12px;' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, 'BSSID'),
						E('th', {}, _('Vendor')),
						E('th', {}, 'SSID'),
						E('th', {}, _('Channel / Signal')),
						E('th', {}, _('Type'))
					])),
					E('tbody', {}, airList.map(function(a) {
						var feat = [ a.candidate_type || a.vendor || '', a.wps_pbc ? 'WPS' : '' ].filter(Boolean).join(' · ') || '802.11 Beacon';
						return E('tr', {}, [
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(a.bssid || '-') ]),
							E('td', {}, api.pill('purple', String(a.vendor || _('Unknown')))),
							E('td', {}, [ String(a.ssid || _('(Hidden SSID)')) ]),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ 'CH ' + String(a.channel || a.freq || '-') + (a.signal != null ? (' · ' + a.signal + 'dBm') : '') ]),
							E('td', {}, [ String(feat) ])
						]);
					}))
				])
			]) : E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' }, _('No nearby Mesh device beacons in pairing mode detected.'));

			dom.content(diagHost, E('div', {}, [
				E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;' }, statusPills),
				frameBlock,
				airBlock
			]));
		}

		function loadDiagPanel() {
			if (!isEnabled) {
				dom.content(diagHost, E('div', { 'class': 'zmesh-sub' }, _('Mesh is currently disabled; protocol diagnostics service is not running.')));
				return Promise.resolve();
			}
			return api.getDiag().then(function(d) {
				if (!d || d.ok === false) {
					dom.content(diagHost, E('div', { 'class': 'zmesh-sub' },
						(d && d.enabled === false) ?
							_('Mesh is currently disabled; protocol diagnostics service is not running.') :
							_('Unable to fetch diagnostic summary (ensure zmeshd service is running).')));
					return;
				}
				renderDiagPanel(d);
			}).catch(function() {
				dom.content(diagHost, E('div', { 'class': 'zmesh-sub' }, _('Unable to fetch diagnostic summary (ensure zmeshd service is running).')));
			});
		}
		loadDiagPanel();

		return E('div', { 'class': 'zmesh-root' }, [
			!isEnabled ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('Mesh is currently disabled (background daemon stopped). Advanced settings below can be pre-configured and will apply once “Enable Mesh” is enabled in Quick Setup.')),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zmesh/quick') }, _('Go to Enable Mesh'))
			]) : '',
			isAgent ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, _('Currently in Agent mode; roaming, schedule, and access control policies are synced by the controller.'))
			]) : '',
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Roaming & Backhaul Policy')),
						E('div', { 'class': 'zmesh-sub' }, _('Configure 802.11k/v/r roaming, backhaul switching, and new device pairing security'))
					]),
					api.pill(roamSt.effective_11r ? 'ok' : 'cyan',
						roamSt.effective_11r ? _('Runtime 802.11r: Active') : _('Runtime 802.11r: 11k/v Safe Mode'))
				]),
				ftWarnBanner,
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11r Fast Transition (FT)')), r11Sel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Mobility Domain')), mdIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11r Transition Mode')), ftDsSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11k Neighbor Reports')), k11 ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11v Weak-Signal Steering')), v11 ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Active BTM Roam Arbitrator')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							roamAutoChk,
							(' ' + _('Enable proactive Soft/Hard BTM steering (disabling keeps L0 <1ms flush and L1 802.11k neighbor reports active)'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('5G Band Steering')), bandSteerChk ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Anti-Ping-Pong Hysteresis (dB)')), roamHystIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('2.4G Roaming Threshold (dBm)')), rssi2gIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('5G Roaming Threshold (dBm)')), rssi5gIn ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Weak-Signal Force Kick')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							roamForceChk,
							(' ' + _('Disconnect and steer client when signal stays 8 dB below threshold and another online node is available'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Beacon Interval (40~1000 ms)')), beaconIntIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Backhaul Link Policy')), bhModeSel ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Wireless Backhaul Channel')), bhChSel ]),
					cfg.backhaul_available === false ? E('p', { 'class': 'alert-message warning' }, _('The package zmesh-backhaul is not installed: there is no wireless backhaul, only the wired one is used.')) : '',
					E('p', { 'class': 'zmesh-sub' }, _('Wireless backhaul moves the 5G radio of the controller to this channel, and that of a node while it needs it. A move never starts a radar check, so 160 MHz may become 80 MHz; to keep 160 MHz, set the 5G radio itself to this channel. A node must have been connected by cable or fibre once to get the key.')),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11s Backhaul Mesh ID')), meshIdIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11s Backhaul Key')), meshKeyIn ]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('802.11s Min Join RSSI')), meshRssiIn ]),
					woeInfo.supported ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Wi-Fi Hardware WOE Offload (mt7915e)')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							woeChk,
							(' ' + (woeInfo.reboot_required ?
								_('NPU zero-CPU Wi-Fi offload (pending reboot to apply change)') :
								_('Enable mt7915e NPU zero-CPU Wi-Fi offload (changes take effect after reboot)')))
						])
					]) : '',
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('New Device Pairing Window Gate')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							wpsGateChk,
							(' ' + _('Only issue wireless credentials to new devices while the pairing window is open; paired agents auto-sync updates (recommended)'))
						])
					]),
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('ZTE MarketSign')), marketSignIn ]),
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Strict MarketSign Verification')),
						E('label', { 'style': 'font-size:12.5px;color:var(--zmesh-muted);display:flex;align-items:center;gap:6px;' }, [
							meshV2Chk,
							(' ' + _('Disabled by default for compatibility with both retail and carrier ZTE devices'))
						])
					])
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Schedule Rules')),
						E('div', { 'class': 'zmesh-sub' }, _('Configure scheduled LED off, Wi-Fi quiet hours, and maintenance reboots (supports overnight ranges)'))
					]),
					addTimerBtn
				]),
				timerHost
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('MAC Access Control')),
						E('div', { 'class': 'zmesh-sub' }, _('Configure whitelist/blacklist and sync across all Mesh nodes to prevent roaming bypass'))
					])
				]),
				E('div', { 'class': 'zmesh-form', 'style': 'margin-bottom:12px;' }, [
					E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Control Mode')), aclModeSel ]),
					!isAgent ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Select Online Client')), onlinePicker ]) : '',
					!isAgent ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Add MAC Manually')),
						E('div', { 'style': 'display:flex;gap:8px;' }, [
							macManualIn,
							E('button', { 'class': 'zmesh-btn', 'type': 'button', 'click': function() { addAclMac(macManualIn.value); macManualIn.value = ''; } }, _('Add'))
						])
					]) : ''
				]),
				aclTagsHost,
				!isAgent ? E('div', { 'style': 'margin-top:16px;' }, [ saveAdvBtn ]) : ''
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Protocol & Driver Support')),
						E('div', { 'class': 'zmesh-sub' }, _('Inspect supported wireless drivers, backhaul modes, and Mesh protocol compatibility'))
					]),
					dash.roam_stats ? api.pill('ok', (_('Roaming table refreshes:') + ' ') + (dash.roam_stats.events || 0) + (' ' + _('times (FDB') + ' ') + (dash.roam_stats.flushed_fdb || 0) + ' / Flow ' + (dash.roam_stats.flushed_flows || 0) + ')') : ''
				]),
				vendorRows.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-bottom:14px;' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, _('Device / Protocol Type')),
							E('th', {}, _('Identifier / Interface')),
							E('th', {}, _('Support Status')),
							E('th', {}, _('Description'))
						])),
						E('tbody', {}, vendorRows)
					])
				]) : '',
				E('div', { 'class': 'zmesh-table-wrap' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, _('Online Nodes')),
							E('th', {}, _('Access Protocol')),
							E('th', {}, _('Backhaul Mode')),
							E('th', {}, _('Forwarding Mode'))
						])),
						E('tbody', {}, halRows)
					])
				])
			]),
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Protocol Diagnostics')),
						E('div', { 'class': 'zmesh-sub' }, _('Inspect recent pairing handshake events and nearby Mesh beacons for troubleshooting'))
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
