// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require ui';
'require rpc';
'require request';
'require zmesh.api as api';

function normBandKey(r) {
	if (r && r.subband === '5gh')
		return '5gh';
	var raw = String((r && r.band) || '2g').toLowerCase();
	if (raw === '2.4g' || raw === '2g')
		return '2g';
	if (raw === '5g')
		return '5g';
	if (raw === '6g')
		return '6g';
	return raw;
}

return view.extend({
	load: function() {
		api.ensureCss();
		return api.ensureI18n().then(function() {
			return Promise.all([ api.getDashboard(), api.getConfig() ]);
		});
	},

	reloadView: function(container) {
		var self = this;
		return Promise.all([ api.getDashboard(), api.getConfig() ]).then(function(res) {
			dom.content(container, self.renderBody(res, container));
		});
	},

	openSignalPowerModal: function(node, ov, container) {
		var self = this;
		var curOv = ov || {};
		var isTp = (node.proto === 'tplink-easymesh');
		var radios = Array.isArray(node.radios) ? node.radios : [];
		if (!radios.length)
			return;

		var bandControls = {};
		var radioBlocks = radios.map(function(r) {
			var b = normBandKey(r);
			var k = 'band_' + b;
			var bandLabel = (b === '5gh') ? _('5G High') : ((r.subband === '5gl') ? _('5G Low') : (b === '2g' ? '2.4G' : b.toUpperCase()));
			var curLevel = curOv[k + '_power_level'] || (isTp ? (r.power_level || '') : '');
			var curDbm = (!isTp && curOv[k + '_txpower']) ? String(curOv[k + '_txpower']) : '';
			var livePwr = r.txpower_label ? r.txpower_label : ((r.txpower && Number(r.txpower) > 0) ? (r.txpower + ' dBm') : _('Auto'));

			var lvSel = E('select', { 'class': 'zmesh-select' }, [
				E('option', { 'value': '', 'selected': !curLevel ? 'selected' : null }, isTp ? _('Default (Device High TX Power)') : _('Default (Follow Auto)')),
				E('option', { 'value': 'high', 'selected': curLevel === 'high' ? 'selected' : null }, _('High (Max Coverage)')),
				E('option', { 'value': 'middle', 'selected': curLevel === 'middle' ? 'selected' : null }, _('Medium (Balanced)')),
				E('option', { 'value': 'low', 'selected': curLevel === 'low' ? 'selected' : null }, _('Low (Reduce Overlap for Roaming)'))
			]);

			var dbmIn = null;
			if (!isTp) {
				dbmIn = E('input', {
					'class': 'zmesh-input',
					'type': 'number',
					'min': '1',
					'max': '30',
					'value': curDbm,
					'placeholder': _('Optional; takes precedence if specified (1~30 dBm)')
				});
				lvSel.addEventListener('change', function() {
					if (lvSel.value && dbmIn.value)
						dbmIn.value = '';
				});
			}

			bandControls[k] = { lv: lvSel, dbm: dbmIn };
			return E('div', { 'class': 'zmesh-node-card', 'style': 'margin-top:8px;' }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;gap:8px;' }, [
					E('strong', {}, [ bandLabel + (' ' + _('Band')) ]),
					E('span', { 'class': 'zmesh-sub' }, [ (_('Current:') + ' ') + livePwr + (r.channel ? ((' ' + _('· Ch') + ' ') + r.channel) : '') ])
				]),
				E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('TX Power Level')), lvSel ]),
				dbmIn ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Custom TX Power (dBm)')), dbmIn ]) : ''
			]);
		});

		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var cancelBtn = E('button', { 'type': 'button', 'class': 'btn cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, _('Cancel'));
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary',
			'click': function() {
				errEl.style.display = 'none';
				var payload = {
					node_id: node.node_id,
					power_only: true
				};
				Object.keys(bandControls).forEach(function(k) {
					payload[k + '_power_level'] = bandControls[k].lv.value;
					payload[k + '_txpower'] = bandControls[k].dbm ? bandControls[k].dbm.value.trim() : '';
				});
				cancelBtn.setAttribute('disabled', 'disabled');
				saveBtn.setAttribute('disabled', 'disabled');
				saveBtn.classList.add('spinning');
				api.saveNodeOverride(payload).then(function(res) {
					cancelBtn.removeAttribute('disabled');
					saveBtn.removeAttribute('disabled');
					saveBtn.classList.remove('spinning');
					if (res && res.ok === false) {
						errEl.textContent = res.error || _('Failed to save TX power level');
						errEl.style.display = '';
						return;
					}
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, _('TX power settings dispatched')), 3000, 'notice');
					self.reloadView(container);
					window.setTimeout(function() {
						if (container && container.isConnected)
							self.reloadView(container);
					}, 2500);
				}).catch(function(err) {
					cancelBtn.removeAttribute('disabled');
					saveBtn.removeAttribute('disabled');
					saveBtn.classList.remove('spinning');
					errEl.textContent = (err && err.message) ? err.message : _('Failed to save TX power level');
					errEl.style.display = '';
				});
			}
		}, _('Apply Adjustment'));

		ui.showModal([ (_('Signal Tuning —') + ' ') + (node.alias || node.hostname || node.node_id) ], [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:6px;' },
					_('Adjust TX power per band for this node. Lowering power in overlapping areas can improve roaming handoff across cross-vendor nodes.')),
				E('div', {}, radioBlocks),
				E('div', { 'class': 'button-row' }, [
					cancelBtn,
					saveBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-sm');
	},

	openNodeEditor: function(node, ov, container) {
		var self = this;
		var curOv = ov || {};
		var is1905 = (node.proto === 'zte-1905' || node.proto === 'tplink-easymesh' || node.proto === 'easymesh');
		var isTp = (node.proto === 'tplink-easymesh');
		var isExtAp = (node.proto === 'ext-ap');
		var radios = Array.isArray(node.radios) ? node.radios : [];
		var aliasOnly = !!(isExtAp || !radios.length);

		var aliasIn = E('input', {
			'class': 'zmesh-input',
			'maxlength': '32',
			'value': curOv.alias || node.custom_alias || '',
			'placeholder': (_('Default:') + ' ') + (node.alias || node.hostname || node.node_id) + _('(leave empty to restore default)')
		});
		var ssidOvIn = E('input', { 'class': 'zmesh-input', 'value': curOv.ssid_override || '', 'placeholder': _('Leave empty to follow mesh-wide main SSID') });
		var bandControls = {};

		var radioBlocks = aliasOnly ? [] : radios.map(function(r) {
			var b = normBandKey(r);
			var k = 'band_' + b;
			var bandLabel = (b === '5gh') ? _('5G-HIGH (High Band)') : ((r.subband === '5gl') ? _('5G-LOW (Low Band)') : b.toUpperCase());
			var disChk = E('input', { 'type': 'checkbox', 'checked': (curOv[k + '_disabled'] === '1' || r.disabled) ? 'checked' : null });

			var curChOv = curOv[k + '_channel'] || '';
			var chOpts = [
				E('option', { 'value': '', 'selected': !curChOv ? 'selected' : null }, [ _('Follow Global / Keep Current (') + (r.channel || 'auto') + ')' ])
			];
			var seenCh = {};
			(r.supported_channels || [ 'auto' ]).forEach(function(ch) {
				var cs = String(ch);
				if (seenCh[cs])
					return;
				seenCh[cs] = true;
				chOpts.push(E('option', { 'value': cs, 'selected': String(curChOv) === cs ? 'selected' : null },
					[ cs === 'auto' ? _('Auto Optimal (Auto)') : ((_('Channel') + ' ') + cs) ]));
			});
			var chSel = E('select', { 'class': 'zmesh-select' }, chOpts);

			var curHtOv = curOv[k + '_htmode'] || '';
			var htOpts = [
				E('option', { 'value': '', 'selected': !curHtOv ? 'selected' : null }, [ _('Follow Global / Keep Current (') + (r.htmode || 'HE80') + ')' ])
			];
			(r.supported_htmodes || [ r.htmode ]).forEach(function(ht) {
				if (!ht)
					return;
				htOpts.push(E('option', { 'value': ht, 'selected': curHtOv === ht ? 'selected' : null },
					[ ht === 'auto' ? _('Auto Bandwidth (Auto)') : ht ]));
			});
			var htSel = E('select', { 'class': 'zmesh-select' }, htOpts);

			var pwrDefTxt = r.txpower_label ? r.txpower_label : ((r.txpower && Number(r.txpower) > 0) ? (r.txpower + ' dBm') : _('Auto Power'));
			var curLv = curOv[k + '_power_level'] || (isTp ? (r.power_level || '') : '');
			var pwrLvSel = isTp ? E('select', { 'class': 'zmesh-select' }, [
				E('option', { 'value': '', 'selected': !curLv ? 'selected' : null }, [ _('Default (') + pwrDefTxt + ')' ]),
				E('option', { 'value': 'high', 'selected': curLv === 'high' ? 'selected' : null }, _('High (Max Coverage)')),
				E('option', { 'value': 'middle', 'selected': curLv === 'middle' ? 'selected' : null }, _('Medium')),
				E('option', { 'value': 'low', 'selected': curLv === 'low' ? 'selected' : null }, _('Low (Reduce Overlap)'))
			]) : null;
			var pwrIn = !isTp ? E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '1', 'max': '30', 'value': curOv[k + '_txpower'] ? String(curOv[k + '_txpower']) : '', 'placeholder': _('Leave empty for default (') + pwrDefTxt + ')' }) : null;
			var biIn = E('input', { 'class': 'zmesh-input', 'type': 'number', 'min': '40', 'max': '1000', 'value': curOv[k + '_beacon_int'] ? String(curOv[k + '_beacon_int']) : '', 'placeholder': _('Leave empty to follow global (default 100 ms)') });

			bandControls[k] = { dis: disChk, ch: chSel, ht: htSel, pwr: pwrIn, lv: pwrLvSel, bi: biIn };
			return E('div', { 'class': 'zmesh-node-card', 'style': 'margin-top:8px;' }, [
				E('strong', {}, [ bandLabel + (' ' + _('Band')) ]),
				!is1905 ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Disable Radio Band')), disChk ]) : '',
				E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Channel')), chSel ]),
				(!is1905 || isTp || node.proto === 'zte-1905') ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Channel Width')), htSel ]) : '',
				isTp
					? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Signal Strength')), pwrLvSel ])
					: E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('TX Power (1~30 dBm)')), pwrIn ]),
				!is1905 ? E('div', { 'class': 'zmesh-row' }, [ E('label', {}, _('Beacon Interval (40~1000 ms)')), biIn ]) : ''
			]);
		});

		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var saveModalBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary',
			'click': function() {
				errEl.style.display = 'none';
				var payload = {
					node_id: node.node_id,
					alias: aliasIn.value,
					alias_only: aliasOnly
				};
				if (!aliasOnly) {
					payload.ssid_override = ssidOvIn.value;
					Object.keys(bandControls).forEach(function(k) {
						payload[k + '_disabled'] = bandControls[k].dis.checked;
						payload[k + '_channel'] = bandControls[k].ch.value;
						payload[k + '_htmode'] = bandControls[k].ht.value;
						if (bandControls[k].lv) {
							payload[k + '_power_level'] = bandControls[k].lv.value;
							payload[k + '_txpower'] = '';
						} else if (bandControls[k].pwr) {
							payload[k + '_txpower'] = bandControls[k].pwr.value.trim();
						}
						payload[k + '_beacon_int'] = bandControls[k].bi.value.trim();
					});
				}
				saveModalBtn.setAttribute('disabled', 'disabled');
				api.saveNodeOverride(payload).then(function(res) {
					saveModalBtn.removeAttribute('disabled');
					if (res && res.ok === false) {
						errEl.textContent = res.error || _('Failed to save node settings');
						errEl.style.display = '';
						return;
					}
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {}, aliasOnly ? _('Node room alias saved') : _('Node settings saved and synced')), 3000, 'notice');
					self.reloadView(container);
				}).catch(function(err) {
					saveModalBtn.removeAttribute('disabled');
					errEl.textContent = (err && err.message) ? err.message : _('Failed to save node settings');
					errEl.style.display = '';
				});
			}
		}, aliasOnly ? _('Save Alias') : _('Save & Dispatch'));

		var modalTitle = isExtAp ? (_('Edit Node Alias —') + ' ') : (_('Node Settings —') + ' ');

		ui.showModal([ modalTitle + (node.alias || node.hostname || node.node_id) ], [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Node Name / Location Alias')),
						aliasIn
					]),
					(!is1905 && !isExtAp) ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Per-Node SSID (leave empty for main SSID)')),
						ssidOvIn
					]) : ''
				]),
				isExtAp ? E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' },
					_('Note: This node is connected as a third-party wired AP. Configure the same Wi-Fi SSID and passphrase in its stock Web UI to enable roaming.')) : '',
				E('div', {}, radioBlocks),
				E('div', { 'class': 'button-row' }, [
					E('button', { 'type': 'button', 'class': 'btn cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, _('Cancel')),
					saveModalBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-md');
	},

	openUpgradeModal: function(node, container) {
		var self = this;
		var isTp = (node.proto === 'tplink-easymesh' || node.vendor === 'TP-Link');
		var isLocal = (node.role === 'master' || node.role === 'controller');
		var dispName = node.alias || node.hostname || node.node_id;
		var pollTimer = null;
		var busy = false;

		var stopPoll = function() {
			if (pollTimer) {
				window.clearInterval(pollTimer);
				pollTimer = null;
			}
		};

		var fileIn = E('input', {
			'type': 'file',
			'accept': '.bin,.itb,.img,.trx,.gz',
			'style': 'width:100%;'
		});
		var fileMetaEl = E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:4px;' },
			isTp ? _('Select stock TP-Link upgrade firmware (.bin) for this model') : _('Select ZMesh / OpenWrt sysupgrade image (.bin / .itb) for this device'));

		fileIn.addEventListener('change', function() {
			var f = fileIn.files && fileIn.files[0];
			if (!f) {
				fileMetaEl.textContent = _('No firmware file selected');
				return;
			}
			var mb = (f.size / (1024 * 1024)).toFixed(2);
			fileMetaEl.textContent = (_('Selected:') + ' ') + f.name + ' (' + mb + ' MB)';
		});

		var pwdIn = isTp ? E('input', {
			'class': 'zmesh-input',
			'type': 'password',
			'autocomplete': 'off',
			'placeholder': _('Leave empty for auto auth (enter if the node has a custom admin password)')
		}) : null;

		var keepChk = !isTp ? E('input', { 'type': 'checkbox', 'checked': 'checked' }) : null;

		var progWrap = E('div', { 'style': 'display:none;margin-top:10px;' });
		var progText = E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:5px;' }, _('Preparing...'));
		var progFill = E('div', {
			'style': 'height:8px;width:0%;border-radius:999px;background:var(--primary-color-high,#2563eb);transition:width .25s ease;'
		});
		var progBar = E('div', {
			'style': 'height:8px;width:100%;border-radius:999px;background:rgba(148,163,184,0.28);overflow:hidden;'
		}, [ progFill ]);
		progWrap.appendChild(progText);
		progWrap.appendChild(progBar);

		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-top:10px;' });
		var okEl = E('div', { 'class': 'alert-message notice', 'style': 'display:none;margin-top:10px;' });

		var closeBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn',
			'click': function() {
				stopPoll();
				ui.hideModal();
			}
		}, _('Close'));

		var startBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary'
		}, _('Upload & Upgrade'));

		var setBusy = function(flag) {
			busy = flag;
			fileIn.disabled = flag;
			if (pwdIn) pwdIn.disabled = flag;
			if (keepChk) keepChk.disabled = flag;
			startBtn.disabled = flag;
			startBtn.classList.toggle('spinning', flag);
		};

		var showErr = function(msg) {
			okEl.style.display = 'none';
			errEl.textContent = msg || _('Firmware upgrade failed');
			errEl.style.display = '';
		};

		var beginPollStatus = function() {
			stopPoll();
			pollTimer = window.setInterval(function() {
				api.upgradeStatus().then(function(st) {
					if (!st)
						return;
					if (st.node_id && String(st.node_id).toLowerCase() !== String(node.node_id).toLowerCase())
						return;
					var p = Math.max(0, Math.min(100, Number(st.progress || 0)));
					var uiPct = 50 + Math.round(p * 0.5);
					progFill.style.width = uiPct + '%';
					if (st.message)
						progText.textContent = st.message + ' (' + uiPct + '%)';
					if (!st.active) {
						stopPoll();
						setBusy(false);
						if (st.ok) {
							progFill.style.width = '100%';
							okEl.textContent = st.message || _('Firmware flashed. Node is rebooting; do not power off.');
							okEl.style.display = '';
							errEl.style.display = 'none';
							self.reloadView(container);
						} else {
							showErr(st.error || _('Node firmware upgrade failed'));
						}
					}
				}).catch(function() {});
			}, 1200);
		};

		startBtn.addEventListener('click', function() {
			if (busy)
				return;
			errEl.style.display = 'none';
			okEl.style.display = 'none';
			var file = fileIn.files && fileIn.files[0];
			if (!file) {
				showErr(_('Please select a firmware file to upload first'));
				return;
			}
			if (file.size < 65536 || file.size > 100663296) {
				showErr(_('Invalid firmware file size (expected 64 KB ~ 96 MB)'));
				return;
			}

			setBusy(true);
			progWrap.style.display = '';
			progFill.style.width = '2%';
			progText.textContent = _('Uploading firmware to controller... (0%)');

			var fd = new FormData();
			fd.append('sessionid', rpc.getSessionID());
			fd.append('filename', '/tmp/zmesh_fw_upload.bin');
			fd.append('filedata', file);

			request.post(L.env.cgi_base + '/cgi-upload', fd, {
				timeout: 0,
				progress: function(pev) {
					if (pev && pev.total > 0) {
						var upPct = Math.min(50, Math.round((pev.loaded / pev.total) * 50));
						progFill.style.width = upPct + '%';
						progText.textContent = _('Uploading firmware to controller... (') + upPct + '%)';
					}
				}
			}).then(function(res) {
				var reply = null;
				try { reply = res.json(); } catch (e) { reply = null; }
				if (!res || !res.ok || (reply && reply.failure)) {
					throw new Error((reply && reply.message) ? ((_('Upload failed:') + ' ') + reply.message) : _('Firmware upload request failed'));
				}
				progFill.style.width = '52%';
				progText.textContent = _('Upload complete; triggering node firmware verification and upgrade...');
				return api.nodeUpgrade({
					node_id: node.node_id,
					keep_cfg: keepChk ? !!keepChk.checked : true,
					password: pwdIn ? pwdIn.value : ''
				});
			}).then(function(r) {
				if (!r || r.ok === false) {
					setBusy(false);
					showErr((r && r.error) || _('Node rejected the firmware upgrade'));
					return;
				}
				if (r.active) {
					beginPollStatus();
				} else {
					setBusy(false);
					progFill.style.width = '100%';
					progText.textContent = r.message || _('Upgrade command dispatched (100%)');
					okEl.textContent = r.message || _('Firmware verified; node is flashing and rebooting. Do not power off.');
					okEl.style.display = '';
					self.reloadView(container);
				}
			}).catch(function(e) {
				stopPoll();
				setBusy(false);
				showErr((e && e.message) ? e.message : _('Firmware upload or upgrade communication failed'));
			});
		});

		ui.showModal([ (_('Node Firmware Upgrade —') + ' ') + dispName ], [
			E('div', { 'class': 'zmesh-modal' }, [
				E('div', { 'class': 'zmesh-node-card', 'style': 'margin-bottom:10px;' }, [
					E('div', { 'class': 'zmesh-sub' }, [ (_('Target Node:') + ' ') + dispName + ' (' + (node.oem_name || node.model || '-') + ')' ]),
					E('div', { 'class': 'zmesh-sub' }, [ _('Current Firmware:') + ' ' + (node.fw_ver || '-') + '  ·  ' + _('IP:') + ' ' + (node.ip || '-') ]),
					E('div', { 'class': 'zmesh-sub' }, [ (_('Upgrade Method:') + ' ') + (isTp ? _('TP-Link EasyMesh Local HTTP Flash Channel') : (isLocal ? _('Local ZMesh Sysupgrade') : _('Remote ZMesh Agent Sysupgrade'))) ])
				]),
				E('div', { 'class': 'zmesh-form' }, [
					E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Choose Firmware File')),
						fileIn
					]),
					fileMetaEl,
					isTp ? E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Node Admin Password')),
						pwdIn
					]) : E('div', { 'class': 'zmesh-row' }, [
						E('label', {}, _('Keep Current Settings')),
						keepChk
					])
				]),
				progWrap,
				errEl,
				okEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:8px;' }, _('Warning: Do not power off the node or controller during flashing. Rebooting takes about 1~3 minutes.')),
				E('div', { 'class': 'button-row' }, [
					closeBtn,
					startBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-sm');
	},

	sendNodeCmd: function(node, cmd, label, container) {
		var self = this;
		return api.meshAction({
			cmd: cmd,
			node_id: node ? node.node_id : ''
		}).then(function(r) {
			if (r && r.ok === false) {
				ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || _('%s failed').format(label)) ]), 4000, 'danger');
				return r;
			}
			ui.addTimeLimitedNotification(null, E('p', {}, [ (_('Executed:') + ' ') + label ]), 2500, 'notice');
			self.reloadView(container);
			return r;
		});
	},

	renderBody: function(res, container) {
		var self = this;
		var dash = res[0] || {};
		var cfg = res[1] || {};
		var overrides = cfg.overrides || {};
		var nodes = dash.nodes || [];

		var cards = nodes.map(function(n) {
			var isLocal = n.node_id === dash.local_node_id;
			var nidKey = String(n.node_id || '').toLowerCase();
			var dispName = (overrides[nidKey] && overrides[nidKey].alias) || n.alias || n.hostname || n.node_id;
			var isOem = api.isOemStockProto(n.proto);
			var isTpEasyMesh = (n.proto === 'tplink-easymesh' || n.proto === 'easymesh');
			var isExtAp = (n.proto === 'ext-ap');
			var nodeAdminUrl = !isLocal ? api.formatHostUrl(n.ip, isOem ? '/' : '/cgi-bin/luci/') : '';

			var isOnline = isLocal || (n.online !== false && !n.blocked);
			var isFttr = !!(n.fttr_merged || n.is_fttr_onu || n.backhaul_type === 'fttr');
			var bhTone = !isOnline ? 'muted' : (isFttr ? 'accent' : (n.backhaul_type === 'wired' ? 'ok' : 'purple'));
			var badges = [
				isLocal ? api.pill('accent', n.role === 'master' ? _('Wired Controller') : _('Controller')) : api.pill(bhTone, api.backhaulLabel(n.backhaul_type)),
				api.pill('muted', api.protoTag(n))
			];
			if (isFttr && n.onu_rx_dbm !== undefined && n.onu_rx_dbm !== null) {
				var optTone = (n.optical_health === 'weak') ? 'warn' : (isOnline ? 'ok' : 'muted');
				badges.push(api.pill(optTone, (n.optical_health === 'weak' ? _('Weak Optical') : _('Optical OK')) + ' (' + Number(n.onu_rx_dbm).toFixed(1) + 'dBm)'));
			}

			var isUbusUnreach = (n.proto === 'owrt-ubus' &&
				(n.tx_status === 'conn_refused' || n.tx_status === 'conn_failed' || n.tx_status === 'rpc_timeout'));
			var isUbusUnauth = (n.proto === 'owrt-ubus' && !n.encrypted_ready && !n.need_re_pair);
			if (n.need_re_pair) {
				badges.push(api.pill('warn', (n.tx_status === 'auth_failed') ? _('ubus Auth Required') : _('Re-pairing Sync Required')));
			} else if (isUbusUnreach) {
				badges.push(E('span', {
					'class': 'zmesh-pill warn',
					'title': _('Cannot reach node /ubus (HTTP 80): plug uplink into sub-router LAN port or allow HTTP/ubus on WAN')
				}, _('ubus Unreachable')));
			} else if (isUbusUnauth) {
				badges.push(api.pill('warn', _('ubus Auth Required')));
			} else {
				var txTone = n.blocked ? 'err' : (!isOnline ? 'muted' : (n.tx_status === 'rolled_back' ? 'warn' : 'ok'));
				var txText = n.blocked ? _('Isolated') : (!isOnline ? _('Offline') : (n.tx_status === 'rolled_back' ? _('Config Rolled Back') : (n.tx_status === 'applying' ? _('Syncing...') : _('Synced'))));
				badges.push(api.pill(txTone, txText));
			}

			var detailLine = '';
			if (n.role === 'master') {
				detailLine = _('Wired Controller Mode (local Wi-Fi excluded from Mesh)');
			} else if (isExtAp && (!n.radios || !n.radios.length)) {
				detailLine = _('Third-party Wired AP') +
					(n.backhaul_port ? (' (' + (n.link_port_shared ? _('via') : _('Uplink')) + ' ' + n.backhaul_port + (n.link_port_shared ? (' ' + _('Shared Port')) : '') + ')') : '');
			} else {
				detailLine = (n.radios || []).map(function(r) {
					var bKey = normBandKey(r);
					var bTag = (bKey === '5gh') ? '5G-H' : ((r.subband === '5gl') ? '5G-L' : (bKey === '2g' ? '2.4G' : bKey.toUpperCase()));
					var utilStr = (r.chan_util_pct && Number(r.chan_util_pct) > 0) ? (' · ' + _('Load') + ' ' + r.chan_util_pct + '%') : '';
					var pwrStr = r.txpower_label ? _(r.txpower_label) : ((r.txpower && Number(r.txpower) > 0) ? (r.txpower + 'dBm') : _('Auto Power'));
					return bTag + ': ' + (r.disabled ? _('Disabled') : ('CH ' + r.channel + ' · ' + r.htmode + ' · ' + pwrStr + utilStr));
				}).join('  |  ') || _('Waiting for wireless radio capability report...');
			}

			var caps = n.capabilities || {};
			var canLed = (caps.led !== undefined) ? !!caps.led : (!isExtAp && !isTpEasyMesh);
			var canLocate = (caps.locate !== undefined) ? !!caps.locate : (!isOem);
			var canReboot = (caps.reboot !== undefined) ? !!caps.reboot : (!isExtAp && n.proto !== 'easymesh');
			var ledStatus = (n.light_state === 1 || n.light_state === 0 || n.led_state === 'on' || n.led_state === 'off') ?
				((' ' + _('· LED:') + ' ') + ((n.light_state === 1 || n.led_state === 'on') ? _('Always On') : _('Turned Off'))) : '';
			var fwStatus = n.fw_ver ? ((' ' + _('· Firmware:') + ' ') + n.fw_ver) : '';
			var portStrip = api.renderPortStrip(n.ports);
			var fttrMetaLine = '';
			if (isFttr && n.fttr_sn) {
				var parts = [_('FTTR Optical'), 'SN: ' + n.fttr_sn];
				if (n.onu_rx_dbm !== undefined && n.onu_rx_dbm !== null) {
					var txS = (n.onu_tx_dbm !== undefined && n.onu_tx_dbm !== null) ?
						(' / TX ' + Number(n.onu_tx_dbm).toFixed(1) + ' dBm') : '';
					parts.push('RX ' + Number(n.onu_rx_dbm).toFixed(1) + ' dBm' + txS);
				}
				if (n.distance_m !== undefined && n.distance_m !== null)
					parts.push(Number(n.distance_m).toFixed(1) + ' m');
				fttrMetaLine = parts.join(' · ');
			}

			var actions = [];
			if (isExtAp) {
				actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary', 'click': function() { self.openNodeEditor(n, overrides[nidKey], container); } }, _('Edit Alias')));
				if (nodeAdminUrl)
					actions.push(E('a', { 'class': 'zmesh-btn zmesh-btn-sm', 'href': nodeAdminUrl, 'target': '_blank', 'rel': 'noopener' }, _('Open Web UI')));
				if (!isLocal) {
					if (isFttr) {
						actions.push(E('a', {
							'class': 'zmesh-btn zmesh-btn-sm',
							'href': L.url('admin/network/zte-fttr')
						}, _('Optical Details')));
					}
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							api.confirmModal(_('Remove Node'), _('Confirm removing third-party AP node [') + dispName + _(']? You can re-add it later from the Network Topology page.'), _('Delete Node'), function() {
								return self.sendNodeCmd(n, 'remove_node', (_('Delete Node') + ' ') + dispName, container);
							});
						}
					}, _('Delete Node')));
				}
			} else {
				if (n.tx_status === 'auth_failed' ||
				    (n.proto === 'owrt-ubus' && (n.need_re_pair || !n.encrypted_ready))) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
						'click': function() {
							api.openAgentlessAdoptModal({
								title: (_('Authenticate ubus —') + ' ') + dispName,
								proto: 'owrt_ubus',
								mac: n.al_mac || n.node_id,
								ip: n.ip || '',
								vendor: n.vendor || '',
								model: n.model || ''
							}, function() {
								self.reloadView(container);
							});
						}
					}, _('Authenticate ubus')));
				}
				actions.push(E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
					'click': function() { self.openNodeEditor(n, overrides[nidKey], container); }
				}, _('Node Settings')));
				if (n.role !== 'master' && Array.isArray(n.radios) && n.radios.length > 0) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() { self.openSignalPowerModal(n, overrides[nidKey], container); }
					}, _('Signal Tuning')));
				}
				if (canLed) {
					actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(n, 'led_on', _('Turn On Panel LED (') + dispName + ')', container); } }, _('LED On')));
					actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(n, 'led_off', _('Turn Off Panel LED (') + dispName + ')', container); } }, _('LED Off')));
				}
				if (canLocate)
					actions.push(E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(n, 'locate', _('Blink LED to Locate (') + dispName + ')', container); } }, _('Locate (Blink)')));
				if (isTpEasyMesh && n.vendor === 'TP-Link')
					actions.push(E('span', { 'class': 'zmesh-pill muted', 'title': _('Stock firmware on this model disables its standalone Web admin page once joined; settings are synced by the controller') }, _('Standalone Web UI Unavailable')));
				else if (nodeAdminUrl)
					actions.push(E('a', { 'class': 'zmesh-btn zmesh-btn-sm', 'href': nodeAdminUrl, 'target': '_blank', 'rel': 'noopener' }, _('Open Web UI')));
				if (caps.firmware_upgrade && n.online !== false) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm',
						'click': function() { self.openUpgradeModal(n, container); }
					}, _('Firmware Upgrade')));
				}
				if (!isLocal && canReboot) {
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							api.confirmModal(_('Reboot Node'), _('Confirm remotely rebooting node [') + dispName + _(']? Clients connected to this node will briefly disconnect during reboot.'), _('Reboot Node'), function() {
								return self.sendNodeCmd(n, 'reboot', (_('Reboot Node') + ' ') + dispName, container);
							});
						}
					}, _('Reboot Node')));
				}
				if (!isLocal) {
					if (isFttr) {
						actions.push(E('a', {
							'class': 'zmesh-btn zmesh-btn-sm',
							'href': L.url('admin/network/zte-fttr')
						}, _('Optical Details')));
					}
					actions.push(E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-danger',
						'click': function() {
							var isOn = (n.online !== false);
							var tip = isOn ?
								(_('Confirm removing node [') + dispName + _('] and its pairing and radio settings records?')) :
								(_('Confirm removing offline node [') + dispName + _('] configuration records?'));
							api.confirmModal(_('Delete Node'), tip, _('Delete Node'), function() {
								return self.sendNodeCmd(n, 'remove_node', (_('Delete Node') + ' ') + dispName, container);
							});
						}
					}, _('Delete Node')));
				}
			}

			var dotCls = 'zmesh-status-dot ' + (n.blocked ? 'is-err' : (isOnline ? 'is-online' : 'is-offline'));
			return E('div', { 'class': 'zmesh-node-card' + (isOnline ? '' : ' is-offline') }, [
				E('div', { 'style': 'display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap;' }, [
					E('div', { 'style': 'display:flex;align-items:center;gap:7px;min-width:0;' }, [
						E('span', { 'class': dotCls, 'title': n.blocked ? _('Isolated') : (isOnline ? _('Online') : _('Offline')) }),
						E('strong', { 'style': 'font-size:14.5px;' }, [ String(dispName) ])
					]),
					E('div', { 'style': 'display:flex;gap:5px;flex-wrap:wrap;' }, badges)
				]),
				E('div', { 'class': 'zmesh-sub' }, [
					(_('Model:') + ' ') + (n.oem_name || n.model || '-') +
					(' ' + _('· IP:') + ' ') + (n.ip || '-') +
					fwStatus +
					ledStatus ]),
				portStrip,
				fttrMetaLine ? E('div', { 'class': 'zmesh-sub', 'style': 'font-family:var(--zmesh-mono);' }, [ String(fttrMetaLine) ]) : '',
				E('div', { 'style': 'font-size:12.2px;font-family:var(--zmesh-mono);' }, [ String(detailLine) ]),
				E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;margin-top:4px;' }, actions)
			]);
		});

		var isEnabled = !!dash.enabled;
		var isAgentRole = (dash.role === 'agent');
		return E('div', { 'class': 'zmesh-root' }, [
			!isEnabled ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('Mesh is currently disabled (background daemon stopped). To manage nodes, go to Quick Setup, check “Enable Mesh”, and save.')),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zmesh/quick') }, _('Go to Enable Mesh'))
			]) : '',
			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Nodes')),
						E('div', { 'class': 'zmesh-sub' }, _('Manage the controller and joined Mesh agents: view port status, tune per-node TX power, control panel LEDs, and reboot remotely'))
					]),
					(isEnabled && !isAgentRole) ? E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;' }, [
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-sm zmesh-btn-primary',
							'click': function() {
								api.openAgentlessAdoptModal({}, function() {
									self.reloadView(container);
								});
							}
						}, _('Adopt Zero-Inject Node')),
						cards.length ? E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(null, 'all_leds_on', _('All Node LEDs On'), container); } }, _('All LEDs On')) : '',
						cards.length ? E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-sm', 'click': function() { self.sendNodeCmd(null, 'all_leds_off', _('All Node LEDs Off'), container); } }, _('All LEDs Off')) : ''
					]) : ''
				]),
				!isEnabled ? E('div', { 'class': 'zmesh-sub', 'style': 'padding:8px 0;' }, _('Mesh service is not running; no node info available.')) :
					(cards.length ? E('div', { 'class': 'zmesh-node-grid' }, cards) :
						E('div', { 'class': 'zmesh-sub', 'style': 'padding:8px 0;' }, _('Waiting for node status reports; please refresh shortly.')))
			])
		]);
	},

	render: function(res) {
		var container = E('div');
		dom.content(container, this.renderBody(res, container));
		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
