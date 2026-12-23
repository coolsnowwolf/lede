// SPDX-License-Identifier: GPL-2.0-only
'use strict';
'require view';
'require dom';
'require poll';
'require ui';
'require zmesh.api as api';

return view.extend({
	busy: false,
	refreshSeq: 0,
	pairRemainLocal: 0,
	clientFilter: 'all',
	topoScrollTop: 0,
	topoScrollLeft: 0,
	topoCustomHeight: '',
	topoExpanded: false,
	roamTraceExpanded: false,
	topoLastResizeAt: 0,
	topoResizeObserver: null,

	formatFtReason: function(reason) {
		var r = String(reason || 'none');
		if (r === 'none' || r === 'forced_on')
			return _('Homogeneous white-box cluster (FT-SAE active)');
		if (r === 'disabled_by_config')
			return _('Disabled by user configuration');
		if (r === 'boot_grace_hetero')
			return _('60s boot convergence hold (awaiting heterogeneous child nodes)');
		if (r === 'mtwifi_sae_unsupported')
			return _('Auto-avoided: closed-source mtwifi lacks FT-SAE key-holder sync');
		if (r === 'encryption_open')
			return _('Open Wi-Fi requires no 802.11r FT key exchange');
		if (r.indexOf('forced_on_with_hetero:') === 0)
			return _('Forced ON while heterogeneous node present') + ' (' + r.slice(22) + ')';
		if (r.indexOf('hetero_proto:') === 0)
			return _('Auto-avoided for heterogeneous node') + ' (' + r.slice(13) + ')';
		return r;
	},

	renderRoamingEngineCard: function(d, container) {
		var self = this;
		var re = (d && d.roam_engine) || {};
		var dp = re.datapath || {};
		var st = re.steering || {};
		var cands = Array.isArray(re.nr_candidates) ? re.nr_candidates : [];
		var evs = Array.isArray(re.recent_events) ? re.recent_events : [];
		var eff11r = !!re.effective_11r;
		var mode11r = String(re.roam_11r_mode || 'auto');
		var mdid = String(re.mdid || '5a4d').toUpperCase();
		var npuFlushes = Number(dp.npu_roam_flushes || 0);
		var npuFdb = Number(dp.npu_flushed_fdb || (d.roam_stats && d.roam_stats.flushed_fdb) || 0);
		var npuFlows = Number(dp.npu_flushed_flows || (d.roam_stats && d.roam_stats.flushed_flows) || 0);
		var fdbFlushes = Number(dp.fdb_flushes || 0);
		var rarpSent = Number(dp.rarp_sent || 0);
		var softBtm = Number(st.soft_btm_sent || 0);
		var hardBtm = Number(st.hard_btm_sent || 0);
		var btmOk = Number(st.btm_accepted || 0);
		var btmRej = Number(st.btm_rejected || 0);

		var ftPill = eff11r ?
			api.pill('ok', _('802.11r FT Active') + ' · MDID ' + mdid) :
			api.pill(mode11r === 'auto' ? 'cyan' : 'muted',
				mode11r === 'auto' ? _('802.11r Auto-Avoidance (11k/v Seamless)') : _('802.11r Disabled'));
		var kvPill = (re.roam_11k !== false && re.roam_11v !== false) ?
			api.pill('accent', _('802.11k/v Active') + ' · ' + cands.length + ' ' + _('BSSIDs')) :
			api.pill('muted', _('802.11k/v Partial'));

		var toggleBtn = E('button', {
			'type': 'button',
			'class': 'zmesh-btn zmesh-btn-sm',
			'click': function() {
				self.roamTraceExpanded = !self.roamTraceExpanded;
				self.mountContent(container, d);
			}
		}, (self.roamTraceExpanded ? _('Hide Roam Trace') : _('Show Roam Trace')) + ' (' + evs.length + ')');

		var traceBlock = '';
		if (self.roamTraceExpanded) {
			traceBlock = evs.length ? E('div', { 'class': 'zmesh-table-wrap', 'style': 'margin-top:10px;' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Event')),
						E('th', {}, _('Client MAC')),
						E('th', {}, _('Source BSSID')),
						E('th', {}, _('Target BSSID')),
						E('th', {}, _('Signal'))
					])),
					E('tbody', {}, evs.map(function(ev) {
						var act = String(ev.action || 'roam');
						var tone = (act === 'btm_reject') ? 'warn' : ((act === 'hard_btm') ? 'accent' : 'ok');
						var rssiTxt = (ev.rssi_dbm !== undefined && Number(ev.rssi_dbm) > -120) ? (String(ev.rssi_dbm) + ' dBm') : '-';
						return E('tr', {}, [
							E('td', {}, api.pill(tone, act)),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, ev.sta_mac || '-'),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, ev.src_bssid || '-'),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, ev.dst_bssid || '-'),
							E('td', { 'style': 'font-family:var(--zmesh-mono);' }, rssiTxt)
						]);
					}))
				])
			]) : E('div', { 'class': 'zmesh-sub', 'style': 'margin-top:10px;' }, _('No recent roaming or BTM steering events recorded yet.'));
		}

		return E('div', { 'class': 'zmesh-card' }, [
			E('div', { 'class': 'zmesh-head' }, [
				E('div', {}, [
					E('h3', { 'class': 'zmesh-title' }, _('Seamless Roaming Engine')),
					E('div', { 'class': 'zmesh-sub' }, self.formatFtReason(re.ft_block_reason))
				]),
				E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
					kvPill,
					ftPill,
					toggleBtn
				])
			]),
			E('div', { 'class': 'zmesh-roam-kpis' }, [
				E('div', { 'class': 'zmesh-roam-kpi' }, [
					E('div', { 'class': 'zmesh-roam-kpi-label' }, _('802.11k/v Neighbor Pool')),
					E('div', { 'class': 'zmesh-roam-kpi-val' }, String(cands.length) + ' ' + _('VAPs')),
					E('div', { 'class': 'zmesh-roam-kpi-note' }, _('Hysteresis') + ' ' + String(re.roam_hysteresis || 8) + ' dB · ' + (re.roam_auto_steer !== false ? _('Auto-Steer ON') : _('Auto-Steer OFF')))
				]),
				E('div', { 'class': 'zmesh-roam-kpi' }, [
					E('div', { 'class': 'zmesh-roam-kpi-label' }, _('L0 <1ms Zero-Blackhole Flush')),
					E('div', { 'class': 'zmesh-roam-kpi-val' }, 'NPU ' + npuFlushes + ' / FDB ' + fdbFlushes),
					E('div', { 'class': 'zmesh-roam-kpi-note' }, 'SDT ' + npuFdb + ' · Flow ' + npuFlows + ' · RARP ' + rarpSent)
				]),
				E('div', { 'class': 'zmesh-roam-kpi' }, [
					E('div', { 'class': 'zmesh-roam-kpi-label' }, _('L2 Two-Phase BTM Steering')),
					E('div', { 'class': 'zmesh-roam-kpi-val' }, _('Soft') + ' ' + softBtm + ' / ' + _('Hard') + ' ' + hardBtm),
					E('div', { 'class': 'zmesh-roam-kpi-note' }, _('Accepted') + ' ' + btmOk + ' · ' + _('Backoff') + ' ' + btmRej)
				])
			]),
			traceBlock
		]);
	},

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
				toggleBtn.textContent = _('Default Height');
				toggleBtn.style.display = '';
			} else if (overflows) {
				toggleBtn.textContent = this.topoExpanded ? _('Collapse Height') : _('Expand View');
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
						toggleBtn.textContent = _('Default Height');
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
		return api.ensureI18n().then(function() {
			return api.getDashboard();
		});
	},

	showNodeDetailModal: function(node, container, allNodes) {
		var self = this;
		var aliasInput = E('input', {
			'type': 'text',
			'class': 'zmesh-input zmesh-input-sm',
			'maxlength': '32',
			'value': node.custom_alias || '',
			'placeholder': (_('Default:') + ' ') + (node.alias || node.hostname || node.node_id) + _('(leave empty to restore default)'),
			'style': 'flex:1;min-width:160px;'
		});
		var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
		var saveAliasBtn = E('button', {
			'type': 'button',
			'class': 'btn zmesh-btn zmesh-btn-primary'
		}, _('Save Alias'));
		var doSaveAlias = function() {
			if (saveAliasBtn.disabled)
				return;
			errEl.style.display = 'none';
			saveAliasBtn.disabled = true;
			saveAliasBtn.textContent = _('Saving...');
			api.saveNodeOverride({
				node_id: node.node_id,
				alias: aliasInput.value.trim(),
				alias_only: true
			}).then(function(res) {
				saveAliasBtn.disabled = false;
				saveAliasBtn.textContent = _('Save Alias');
				if (res && res.ok === false) {
					errEl.textContent = res.error || _('Failed to save node alias');
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
				ui.addTimeLimitedNotification(null, E('p', {}, _('Node alias updated and synced to node settings and overview')), 3000, 'notice');
				if (container)
					self.refresh(container);
			}).catch(function(err) {
				saveAliasBtn.disabled = false;
				saveAliasBtn.textContent = _('Save Alias');
				errEl.textContent = (_('Save failed:') + ' ') + (err && err.message ? err.message : String(err));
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
		var canLed = !!nodeCaps.led && node.online !== false;
		var ledPills = [];
		if (node.light_state === 1)
			ledPills.push(api.pill('ok', _('Device LED: On')));
		else if (node.light_state === 0)
			ledPills.push(api.pill('muted', _('Device LED: Off (Night)')));
		var utilVal = (node.chan_util_pct !== null && node.chan_util_pct !== undefined) ? Number(node.chan_util_pct) : 0;
		if (!(utilVal > 0) && Array.isArray(node.radios)) {
			node.radios.forEach(function(r) {
				var rv = Number(r && r.chan_util_pct ? r.chan_util_pct : 0);
				if (rv > utilVal)
					utilVal = rv;
			});
		}
		if (utilVal > 0)
			ledPills.push(api.pill(utilVal >= 75 ? 'warn' : 'cyan', (_('Airtime') + ' ') + utilVal + '%'));

		var quickCtrlRow = [
			E('span', { 'style': 'font-size:12.5px;font-weight:600;white-space:nowrap;' }, _('Custom Alias')),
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
							errEl.textContent = r.error || _('Failed to toggle LED');
							errEl.style.display = '';
							return;
						}
						node.light_state = nextLedOn ? 1 : 0;
						ui.hideModal();
						ui.addTimeLimitedNotification(null, E('p', {}, [ _('Dispatched to [') + (node.alias || node.hostname || node.node_id) + (_(']') + ' ') + (nextLedOn ? _('LED On') : _('Night LED Off')) + (' ' + _('command')) ]), 3000, 'notice');
						if (container)
							self.refresh(container);
					}).catch(function(err) {
						ledBtn.disabled = false;
						errEl.textContent = (err && err.message) ? err.message : String(err);
						errEl.style.display = '';
					});
				}
			}, (node.light_state === 1) ? _('Night LED Off') : ((node.light_state === 0) ? _('Restore LED On') : _('Toggle LED')));
			quickCtrlRow.push(ledBtn);
		}

		var blocks = [
			errEl,
			E('div', { 'style': 'display:flex;align-items:center;gap:6px;flex-wrap:wrap;margin-bottom:6px;' }, [
				E('span', { 'class': 'zmesh-sub' }, [
					(_('Vendor Model:') + ' ') + (node.oem_name || node.model || '-') +
					(' ' + _('| Protocol:') + ' ') + api.protoTag(node) +
					(node.fw_ver ? ((' ' + _('| Firmware:') + ' ') + node.fw_ver) : '') +
					(' ' + _('| Management IP:') + ' ') + (node.ip || '-') ])
			].concat(ledPills)),
			(Array.isArray(node.ports) && node.ports.length) ? E('div', { 'style': 'margin:8px 0 10px;' }, [
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:5px;font-weight:600;' }, _('Physical Port Status & Link Rate')),
				api.renderPortStrip(node.ports)
			]) : '',
			E('div', { 'style': 'display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin:10px 0 14px;padding:10px 12px;background:var(--zmesh-surface-alt);border:1px solid var(--zmesh-border);border-radius:var(--zmesh-radius-sm);' }, quickCtrlRow)
		];

		var clients = Array.isArray(node.clients) ? node.clients : [];
			var rows = clients.map(function(c) {
				var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
				var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
				var upM = Number(c.rx_mbps || 0) || Number(c.tx_mbps || 0);
				var downM = Number(c.tx_mbps || 0) || Number(c.rx_mbps || 0);
				var wifiRate = (upM || downM) ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') : _('IEEE 1905.1 Report');
				var rate = (c.conn_type === 'wired') ?
					(spd ? ((_('Wired Direct') + ' ') + spd) : _('Wired Access')) :
					((c.conn_type === 'lan') ?
						_('Shared Port (rate/medium unknown)') : wifiRate);
				var hostCell = E('span', { 'style': 'display:inline-flex;align-items:center;gap:4px;' }, [
					E('span', {}, [ String(c.alias || c.hostname || c.ip || c.mac || '-') ])
				]);
				api.decorateOUI(hostCell, c.mac, false);
				return E('tr', {}, [
					E('td', {}, hostCell),
					E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
						E('div', {}, [ String(c.ip || '-') ]),
						E('div', { 'style': 'color:var(--zmesh-muted);' }, [ String(c.mac || '-') ])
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
					}, _('Manage')) : '')
				]);
			});

			blocks.push(E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Client Name')),
						E('th', {}, 'IP / MAC'),
						E('th', {}, _('Band / Ethernet Port')),
						E('th', {}, _('Signal Strength')),
						E('th', {}, _('Link Rate')),
						E('th', {}, _('Action'))
					])),
					E('tbody', {}, rows.length ? rows : [
						E('tr', {}, E('td', { 'colspan': 6, 'style': 'text-align:center;padding:16px;' }, _('No clients currently associated with this node')))
					])
				])
			]));

		var isOemStock = api.isOemStockProto(node.proto);
		var isTpStockRe = (node.role === 'agent' && node.proto === 'tplink-easymesh');
		var isRemovable = (node.role === 'agent');
		var nodeUrl = (node.role === 'agent' && !isTpStockRe) ? api.formatHostUrl(node.ip, isOemStock ? '/' : '/cgi-bin/luci/') : '';
		var delBtn = isRemovable ? E('button', {
			'type': 'button',
			'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-danger',
			'click': function() {
				var disp = node.alias || node.hostname || node.node_id;
				var isOn = (node.online !== false);
				var tip = isOn ?
					(_('Confirm removing node [') + disp + _('] and its pairing whitelist/alias records? Note: Removing it will clear its button-free renewal entry and disconnect its wireless backhaul.')) :
					(_('Confirm removing offline node [') + disp + _('] and its pairing whitelist/alias records?'));
				api.confirmModal(
					_('Confirm Node Removal'),
					tip,
					_('Delete Node'),
					function() {
						return api.meshAction({
							cmd: 'remove_node',
							node_id: node.node_id
						}).then(function(r) {
							if (r && r.ok === false)
								return r;
							ui.addTimeLimitedNotification(null, E('p', {}, [ (_('Removed node:') + ' ') + disp ]), 3000, 'notice');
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
		}, _('Delete Node')) : '';
		var footerRow = E('div', { 'class': 'button-row', 'style': 'margin-top:14px;display:flex;justify-content:flex-end;align-items:center;gap:8px;flex-wrap:wrap;' }, [
			E('button', { 'type': 'button', 'class': 'btn cbi-button cbi-button-neutral zmesh-btn', 'click': ui.hideModal }, _('Off')),
			isTpStockRe ? E('span', { 'class': 'zmesh-pill muted', 'title': _('Stock firmware on this model disables its standalone Web UI once joined; settings are managed by the controller') }, _('Standalone Web UI Unavailable')) : '',
			nodeUrl ? E('a', { 'class': 'btn zmesh-btn', 'href': nodeUrl, 'target': '_blank', 'rel': 'noopener' }, [ _('Open Node Web UI (') + node.ip + ')' ]) : '',
			delBtn
		]);

		ui.showModal([ (_('Node Details —') + ' ') + (node.alias || node.hostname || node.node_id) ], [
			E('div', { 'class': 'zmesh-modal' }, [
				E('div', { 'class': 'zmesh-node-detail-scroll' }, blocks),
				footerRow
			])
		], 'cbi-modal', 'zmesh-node-detail-modal');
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
				ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || _('Unable to open pairing window')) ]), 4000, 'danger');
				return;
			}
			var isSub = (r && r.pair_mode === 'agent_onboard') || pref === 'agent';
			var msg = isSub ?
				_('Agent pairing window opened (120s). Press the WPS / Mesh button on the controller, or start pairing from the controller Web UI.') :
				_('Pairing window opened (120s): press the Mesh or WPS button on the agent node, or connect it directly to a LAN port via Ethernet.');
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
					E('strong', {}, _('Searching for upstream controller (')),
					E('strong', { 'id': 'zmesh-wps-rem', 'style': 'font-family:var(--zmesh-mono);' }, String(pairRem)),
					E('strong', {}, _('s remaining)')),
					E('div', { 'style': 'margin-top:3px;opacity:0.9;' },
						_('Searching for a controller on the LAN. Once paired, this device will switch to DHCP client mode (automatically reverts if unreachable within 60s).'))
				]),
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn',
					'click': function() {
						api.meshAction({ cmd: 'stop_pair' }).then(function() { self.refresh(container); });
					}
				}, _('Close Pairing Window Early'))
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
						_('Device pairing window active ('),
						E('span', { 'id': 'zmesh-wps-rem', 'style': 'font-family:var(--zmesh-mono);' }, String(pairRem)),
						_('s remaining)')
					]),
					api.pill('ok', 'EasyMesh / WPS'),
					api.pill('cyan', _('Neighbor Discovery Ready'))
				]),
				E('button', {
					'type': 'button',
					'class': 'zmesh-btn zmesh-btn-sm',
					'click': function() {
						api.meshAction({ cmd: 'stop_pair' }).then(function() { self.refresh(container); });
					}
				}, _('Close Pairing Window'))
			]),
			E('div', { 'class': 'zmesh-stepper' }, [
				E('div', { 'class': stepCls(1) }, _('1. Discover Candidate Node')),
				E('div', { 'class': stepCls(2) }, _('2. Dispatch Wireless & Backhaul Config')),
				E('div', { 'class': stepCls(3) }, _('3. Agent Online & Topology Synced'))
			]),
			E('div', { 'class': 'zmesh-guide-grid' }, [
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('TP-Link Mesh+ Node')),
					E('div', { 'class': 'zmesh-sub' }, _('Briefly press the Mesh button on the device, or reset it and connect via Ethernet to a controller LAN port.'))
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('Third-party Wired AP / Router')),
					E('div', { 'class': 'zmesh-sub' }, _('Set the device to Wired AP mode with the same Wi-Fi SSID and passphrase, then click “Adopt to Topology” in the discovered list below.'))
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('ZTE Mesh Node')),
					E('div', { 'class': 'zmesh-sub' }, _('Power on and connect via Ethernet to a LAN port, or hold the Mesh / WPS button for ~2s to pair.'))
				]),
				E('div', { 'class': 'zmesh-guide-item' }, [
					E('strong', {}, _('ZMesh / OpenWrt Node')),
					E('div', { 'class': 'zmesh-sub' }, _('Connect to a controller LAN port via Ethernet for automatic onboarding, or hold the WPS button for ~2s to pair wirelessly.'))
				])
			]),
			recentLogs.length ? E('div', { 'class': 'zmesh-progress-log' },
				recentLogs.map(function(ev) {
					var tone = ev.step >= 3 ? 'ok' : (ev.step < 0 ? 'warn' : 'accent');
					return E('div', { 'style': 'display:flex;align-items:center;gap:7px;flex-wrap:wrap;' }, [
						api.pill(tone, ev.brand || 'Mesh'),
						E('span', {}, [ String(ev.msg || ev.stage || '-') ]),
						ev.mac ? E('span', { 'style': 'font-family:var(--zmesh-mono);color:var(--zmesh-muted);' }, [ '(' + ev.mac + ')' ]) : ''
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
			{ id: 'all', label: _('All (') + allItems.length + ')' },
			{ id: '5g', label: '5G · MLO (' + cnt5g + ')' },
			{ id: '2g', label: '2.4G (' + cnt2g + ')' },
			{ id: 'wired', label: _('Wired / LAN (') + cntWired + ')' },
			{ id: 'guest_iot', label: _('Guest · IoT (') + cntGuestIot + ')' }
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
				E('span', {}, [ String(c.alias || c.hostname || c.ip || c.mac || '-') ])
			]);
			api.decorateOUI(hostCell, c.mac, false);
			var sig = (c.signal !== null && c.signal !== undefined) ? (c.signal + ' dBm') : '-';
			var spd = api.formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
			var upM = Number(c.rx_mbps || 0) || Number(c.tx_mbps || 0);
			var downM = Number(c.tx_mbps || 0) || Number(c.rx_mbps || 0);
			var wifiRateTxt = (upM || downM) ? ('↑ ' + upM + ' / ↓ ' + downM + ' Mbps') : '-';
			var rateTxt = (c.conn_type === 'wired') ?
				(spd ? ((_('Wired Direct') + ' ') + spd) : _('Wired Direct')) :
				((c.conn_type === 'lan') ?
					_('Shared Port Access') : wifiRateTxt);
			return E('tr', {}, [
				E('td', {}, hostCell),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, [ String(c.ip || '-') ]),
					E('div', { 'style': 'color:var(--zmesh-muted);' }, [ String(c.mac || '-') ])
				]),
				E('td', {}, E('a', {
					'href': '#',
					'style': 'color:var(--zmesh-accent);text-decoration:none;font-weight:600;',
					'click': function(ev) {
						ev.preventDefault();
						self.showNodeDetailModal(n, container, nodes);
					}
				}, [ String(n.alias || n.hostname || n.node_id) ])),
				E('td', {}, E('div', { 'style': 'display:flex;gap:4px;flex-wrap:wrap;' }, api.renderClientBandPills(c))),
				E('td', { 'style': 'font-family:var(--zmesh-mono);font-size:12px;' }, [
					E('div', {}, sig !== '-' ? ((_('Signal') + ' ') + sig) : rateTxt),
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
				}, _('Manage')) : '')
			]);
		});

		return E('div', { 'class': 'zmesh-card' }, [
			E('div', { 'class': 'zmesh-head' }, [
				E('div', {}, [
					E('h3', { 'class': 'zmesh-title' }, _('Mesh-wide online clients and real-time 2.4G / 5G / Wired distribution')),
					E('div', { 'class': 'zmesh-sub' }, _('Three-layer attribution using controller/agent wireless association tables, TP-Link Mesh+ / ZTE 1905 reports, and non-uplink port FDB; supports custom aliases, 802.11v roaming steering, and mesh-wide blocking'))
				]),
				tabBar
			]),
			E('div', { 'class': 'zmesh-table-wrap' }, [
				E('table', { 'class': 'zmesh-table' }, [
					E('thead', {}, E('tr', {}, [
						E('th', {}, _('Client Name')),
						E('th', {}, 'IP / MAC'),
						E('th', {}, _('Attached Node')),
						E('th', {}, _('Band / Physical Port')),
						E('th', {}, _('Signal / Link Rate')),
						E('th', {}, _('Action'))
					])),
					E('tbody', {}, rows.length ? rows : [
						E('tr', {}, E('td', { 'colspan': 6, 'style': 'text-align:center;padding:18px;color:var(--zmesh-muted);' },
							allItems.length ? _('No clients match the current filter') : _('No online clients across the mesh')))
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
		var isFttrSlave = !!d.fttr_slave;
		var isFttrDisabled = !!d.fttr_user_disabled;
		var isAgent = (isEnabled && d.role === 'agent');
		var isUncfg = false;
		var pairRem = isEnabled ? Number(d.pair_remaining || 0) : 0;
		self.pairRemainLocal = pairRem;

		function unbindClick() {
			api.confirmModal(
				_('Unbind & Restore Standalone Router'),
				_('Confirm unbinding from the current Mesh cluster and restoring the standalone 192.168.1.1 router and DHCP configuration?'),
				_('Confirm Unbind'),
				function() {
					self.busy = true;
					return api.meshAction({ cmd: 'unbind' }).then(function(r) {
						self.busy = false;
						if (r && r.ok === false)
							return r;
						ui.addTimeLimitedNotification(null, E('p', {}, _('Unbind initiated; device is reverting to standalone router IP (default 192.168.1.1)')), 4000, 'notice');
						self.refresh(container);
						return r;
					}).catch(function(err) {
						self.busy = false;
						throw err;
					});
				}
			);
		}

		function rejoinClick() {
			self.busy = true;
			api.rejoin().then(function(r) {
				self.busy = false;
				if (r && r.ok === false) {
					ui.addTimeLimitedNotification(null, E('p', {}, [ String(r.error || '') ]), 4000, 'danger');
					return;
				}
				ui.addTimeLimitedNotification(null, E('p', {}, _('FTTR automatic adoption re-enabled; zmesh-agent will re-probe the upstream OLT')), 4000, 'notice');
				self.refresh(container);
			}).catch(function() {
				self.busy = false;
			});
		}

		var ctrlUrl = isAgent ? api.formatControllerUrl(d.controller_ip) : '';
		var nodes = Array.isArray(d.nodes) ? d.nodes : [];
		var neighbors = Array.isArray(d.discovered_neighbors) ? d.discovered_neighbors : [];
		var rogueAlerts = Array.isArray(d.rogue_dhcp_alerts) ? d.rogue_dhcp_alerts : [];
		var hasAnyLedCap = nodes.some(function(n) {
			return n.online !== false && n.capabilities && n.capabilities.led;
		});
		var csum = d.client_summary || {};
		var sum5gMlo = Number(csum.wifi_5g || 0) + Number(csum.wifi_mlo || 0);
		var sum2g = Number(csum.wifi_2g || 0);
		var sumWired = Number(csum.wired || 0);

		return E('div', { 'class': 'zmesh-root' }, [
			isFttrSlave ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, _('This device is adopted as an FTTR Sub-ONT Mesh Agent (zmeshd controller stopped to yield to the upstream Master OLT). Click the button on the right to unbind and restore standalone router mode.')),
				E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-danger', 'click': unbindClick }, _('Unbind & Restore Standalone Router'))
			]) : '',

			(!isFttrSlave && isFttrDisabled) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('FTTR automatic adoption is paused after a manual unbind or after Mesh was switched off here. Re-enable it to allow this device to rejoin an upstream ZWRT FTTR Master.')),
				E('button', { 'type': 'button', 'class': 'zmesh-btn zmesh-btn-primary', 'click': rejoinClick }, _('Re-enable FTTR Auto-Adoption'))
			]) : '',

			(!isEnabled && !isFttrSlave) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('Mesh is currently disabled (background daemon stopped, using no system resources). To enable Mesh networking and wireless sync, go to Quick Setup, check “Enable Mesh”, and save.')),
				E('a', { 'class': 'zmesh-btn zmesh-btn-primary', 'href': L.url('admin/network/zmesh/quick') }, _('Go to Enable Mesh'))
			]) : '',

			pairRem > 0 ? self.renderPairPanel(d, pairRem, container) : '',

			rogueAlerts.length ? E('div', { 'class': 'zmesh-banner zmesh-banner-err' }, [
				E('div', { 'style': 'display:flex;flex-direction:column;gap:4px;' }, rogueAlerts.map(function(ra) {
					return E('span', {}, [ _('Conflicting Gateway / Miswired LAN Port Alert [') + (ra.port || 'br-lan') + ' · ' + (ra.vendor || 'OEM') + ' ' + (ra.mac || '') + ']: ' + (ra.hint || ((_('Conflicting gateway detected:') + ' ') + (ra.rogue_ip || ''))) ]);
				}))
			]) : '',

			d.pair_conflict_mac ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, [ _('Multi-controller conflict alert: Another controller (') + d.pair_conflict_mac + _(') also has pairing active. This device is locked as controller and will not demote; to adopt the other device as an agent, unbind or reset it first.') ])
			]) : '',

			(d.sched_mute_all || d.sched_mute_guest || d.sched_mute_led || d.guest_remaining_sec > 0) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {},
					d.sched_mute_all ?
						_('Scheduled Quiet Hours active: fronthaul Wi-Fi across the mesh is sleeping on schedule (802.11s/WDS/wired backhaul remains online and will auto-resume).') :
						(d.sched_mute_guest ?
							_('Guest Wi-Fi Quiet Hours active: Guest Wi-Fi broadcasting is paused.') :
							(d.sched_mute_led ?
								_('Scheduled Night LED Off active: LEDs on all capable mesh nodes are turned off on schedule.') :
								(_('Guest Wi-Fi timer active; auto-off in ~') + Math.ceil(d.guest_remaining_sec / 60) + (' ' + _('min.'))))))
			]) : '',

			(isAgent || isUncfg) ? E('div', { 'class': 'zmesh-banner' }, [
				E('span', {}, [
					isAgent ?
						(_('This device is in Managed Agent mode; Wi-Fi and roaming policies are synced by controller (') + (d.controller_ip || 'L2-1905') + _('). Hold the physical WPS button for ≥8s or click the button on the right to unbind and restore 192.168.1.1.')) :
						_('Mesh is not yet active on this device (silent by default to prevent accidental binding). For a primary gateway without a physical WPS button, click “Start as Controller & Pair”, then press the Mesh / WPS button on the vendor agent; to join as an agent, click “Join Controller as Agent”.')
				]),
				E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
					isUncfg ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-primary',
						'click': function() { self.triggerWpsPair(container, 'controller'); }
					}, _('Start as Controller & Pair (120s)')) : '',
					E('button', {
						'type': 'button',
						'class': isUncfg ? 'zmesh-btn' : 'zmesh-btn zmesh-btn-primary',
						'click': function() { self.triggerWpsPair(container, 'agent'); }
					}, _('Join Controller as Agent (120s)')),
					(isAgent && d.enabled) ? E('button', {
						'type': 'button',
						'class': 'zmesh-btn zmesh-btn-danger',
						'click': unbindClick
					}, _('Unbind & Restore Standalone Router')) : '',
					ctrlUrl ? E('a', { 'class': 'zmesh-btn', 'href': ctrlUrl }, _('Open Controller Web UI')) : ''
				])
			]) : '',

			(caps.present && (!caps.mesh || !caps.sae)) ? E('div', { 'class': 'zmesh-banner zmesh-banner-warn' }, [
				E('span', {}, _('Note: Current wpad lacks full 802.11s/SAE support; wired, WDS, or EasyMesh backhaul will be preferred.'))
			]) : '',

			E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Mesh Network Overview')),
						E('div', { 'class': 'zmesh-sub' }, (_('Topology Mode:') + ' ') + api.archLabel(d.arch_mode) + (' ' + _('· Supports wired/wireless backhaul and button pairing for compatible nodes')))
					]),
					(isEnabled && !isAgent && !isUncfg) ? E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;' }, [
						hasAnyLedCap ? E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								var turnOff = (d.led_enabled !== false);
								api.meshAction({ cmd: turnOff ? 'all_leds_off' : 'all_leds_on' }).then(function() {
									ui.addTimeLimitedNotification(null, E('p', {}, turnOff ? _('Turned off LEDs on capable nodes') : _('Turned on LEDs on capable nodes')), 3000, 'notice');
									self.refresh(container);
								});
							}
						}, (d.led_enabled === false) ? _('All LEDs On') : _('All LEDs Off')) : '',
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								api.openAgentlessAdoptModal({}, function() {
									self.refresh(container);
								});
							}
						}, _('Adopt Zero-Inject Node')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn',
							'click': function() {
								api.meshAction({ cmd: 'sync_all' }).then(function() {
									ui.addTimeLimitedNotification(null, E('p', {}, _('Configuration sync dispatched to online agents')), 3000, 'notice');
								});
							}
						}, _('Sync Config')),
						E('button', {
							'type': 'button',
							'class': 'zmesh-btn zmesh-btn-primary',
							'click': function() { self.triggerWpsPair(container, 'controller'); }
						}, _('Start Pairing (120s)'))
					]) : ''
				]),
				E('div', { 'class': 'zmesh-stats' }, [
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Status / Role')),
						E('div', { 'class': 'zmesh-stat-v' }, isEnabled ? ((d.service_running ? _('Running') : _('Starting')) + ' · ' + api.roleLabel(d.role)) : _('Disabled'))
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Primary Wi-Fi (SSID)')),
						E('div', { 'class': 'zmesh-stat-v' }, [
							(d.smart_connect === false && d.ssid_5g && d.ssid_5g !== d.ssid) ?
							((d.ssid || '-') + ' / ' + d.ssid_5g + (d.ssid_5gh ? (' / ' + d.ssid_5gh) : '')) :
							((d.ssid || '-') + (d.mlo_enable ? ' · MLO' : '') + (d.iot_enabled ? ' + IoT' : '')) ])
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Online Nodes')),
						E('div', { 'class': 'zmesh-stat-v' }, String(isEnabled ? (d.online_nodes || (d.service_running ? 1 : 0)) : 0) + (' ' + _('units')))
					]),
					E('div', { 'class': 'zmesh-stat' }, [
						E('div', { 'class': 'zmesh-stat-k' }, _('Online Clients')),
						E('div', { 'class': 'zmesh-stat-v' }, String(isEnabled ? (d.total_clients || 0) : 0) + (' ' + _('units'))),
						(isEnabled && d.total_clients > 0) ? E('div', { 'class': 'zmesh-sub', 'style': 'font-size:11.5px;margin-top:2px;' },
							'5G/MLO ' + sum5gMlo + ' · 2.4G ' + sum2g + (' ' + _('· Wired') + ' ') + sumWired) : ''
					])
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
				}, _('Expand View'));
				self.syncTopoWrapUi(topoWrap, topoSvg, topoToggleBtn, container ? container.clientWidth : 0);
				return E('div', { 'class': 'zmesh-card' }, [
					E('div', { 'class': 'zmesh-head' }, [
						E('div', {}, [
							E('h3', { 'class': 'zmesh-title' }, _('Network Topology')),
							E('div', { 'class': 'zmesh-sub' }, _('Shows each node link type and rate; click any node to inspect ports, LEDs, and connected clients'))
						]),
						E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
							d.l2_ready ? api.pill('accent', _('IEEE 1905.1 Ready')) : '',
							d.lldp_ready ? api.pill('cyan', _('LLDP Neighbor Discovery')) : '',
							topoToggleBtn
						])
					]),
					topoWrap
				]);
			})() : '',

			isEnabled ? self.renderRoamingEngineCard(d, container) : '',
			isEnabled ? self.renderGlobalClientsCard(d, container) : '',

			(isEnabled && neighbors.length) ? E('div', { 'class': 'zmesh-card' }, [
				E('div', { 'class': 'zmesh-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zmesh-title' }, _('Discovered Unpaired Devices')),
						E('div', { 'class': 'zmesh-sub' }, _('Routers or wired APs detected on the LAN not yet in the Mesh; pair compatible devices by button, or click “Adopt to Topology” to display as a wired AP'))
					])
				]),
				E('div', { 'class': 'zmesh-table-wrap' }, [
					E('table', { 'class': 'zmesh-table' }, [
						E('thead', {}, E('tr', {}, [
							E('th', {}, _('Vendor')),
							E('th', {}, _('Discovery / Port')),
							E('th', {}, _('Device Model')),
							E('th', {}, _('MAC Address')),
							E('th', {}, _('Management IP')),
							E('th', {}, _('Action'))
						])),
						E('tbody', {}, neighbors.map(function(nb) {
							var pLabel = (nb.proto === 'lldp') ? 'LLDP' :
								     (nb.proto === 'rogue-lan' ? _('LAN Port Wiring Conflict') :
								     ((nb.proto === 'l2-generic' || nb.proto === 'wired-dhcp') ? _('Wired Discovery') : 'IEEE 1905.1'));
							var pTone = (nb.proto === 'rogue-lan') ? 'err' :
								    ((nb.proto === 'lldp' || nb.proto === 'l2-generic') ? 'cyan' : 'accent');
							var portInfo = (nb.rx_ifname && nb.rx_ifname !== 'br-lan') ? (' · ' + nb.rx_ifname) : '';
							var canAdopt = (nb.proto !== 'rogue-lan' && nb.al_mac && nb.al_mac.indexOf(':') !== -1);
							return E('tr', {}, [
								E('td', {}, api.pill('muted', nb.vendor || 'IEEE-1905')),
								E('td', {}, api.pill(pTone, pLabel + portInfo)),
								E('td', { 'style': 'white-space:normal;min-width:200px;max-width:360px;' }, [
									E('div', { 'style': 'font-weight:600;' }, [ String(nb.model || '-') ]),
									nb.hint ? E('div', { 'style': 'font-size:11px;opacity:.78;margin-top:2px;white-space:normal;word-break:break-word;line-height:1.45;' }, [ String(nb.hint) ]) : ''
								]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' }, [ String(nb.al_mac || '-') ]),
								E('td', { 'style': 'font-family:var(--zmesh-mono);' },
									(function(rawIp) {
										var safeUrl = api.formatHostUrl(rawIp, '/');
										return safeUrl ?
											E('a', { 'href': safeUrl, 'target': '_blank', 'rel': 'noopener' }, [ String(rawIp) ]) :
											[ String(rawIp || '-') ];
									})(nb.ip)),
								E('td', {}, canAdopt ? E('button', {
									'type': 'button',
									'class': 'zmesh-btn zmesh-btn-primary',
									'style': 'padding:4px 10px;font-size:12px;',
									'click': function() {
										api.openAgentlessAdoptModal({
											mac: nb.al_mac,
											ip: nb.ip || '',
											vendor: nb.vendor || '',
											model: nb.model || ''
										}, function() {
											self.refresh(container);
										});
									}
								}, _('Adopt to Topology')) : api.pill('err', _('Rewire or Switch to AP Mode')))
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
