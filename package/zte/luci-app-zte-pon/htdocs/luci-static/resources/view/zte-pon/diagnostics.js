'use strict';
'require view';
'require zte-pon.api as api';

function parseEvents(raw) {
	var parsed = api.parseJsonSafe(raw, null);
	if (Array.isArray(parsed))
		return parsed;
	if (parsed && Array.isArray(parsed.events))
		return parsed.events;
	var lines = String(raw || '').split(/\r?\n/).filter(function(l) { return l.trim().length > 0; });
	return lines.map(function(l, idx) {
		return { sequence: idx + 1, kind: 'log', message: l };
	});
}

function formatEventSeqTime(ev) {
	var seqNum = (ev.sequence !== undefined) ? ev.sequence : ev.seq;
	var tsMs = (ev.timestamp_ms !== undefined) ? Number(ev.timestamp_ms) : Number(ev.ts);
	var seqStr = (seqNum !== undefined && seqNum !== null) ? ('#' + seqNum) : '';
	var tsStr = '';

	if (isFinite(tsMs) && tsMs > 0) {
		if (tsMs >= 1e12) {
			var d = new Date(tsMs);
			var hh = String(d.getHours()).padStart(2, '0');
			var mm = String(d.getMinutes()).padStart(2, '0');
			var ss = String(d.getSeconds()).padStart(2, '0');
			tsStr = hh + ':' + mm + ':' + ss;
		} else {
			tsStr = (tsMs / 1000).toFixed(1) + 's';
		}
	}
	if (seqStr && tsStr)
		return seqStr + ' · ' + tsStr;
	return seqStr || tsStr || '-';
}

function copyTextFallback(text) {
	if (navigator.clipboard && navigator.clipboard.writeText) {
		return navigator.clipboard.writeText(text);
	}
	return new Promise(function(resolve, reject) {
		var ta = document.createElement('textarea');
		ta.value = text;
		ta.setAttribute('readonly', 'readonly');
		ta.style.position = 'fixed';
		ta.style.opacity = '0';
		document.body.appendChild(ta);
		ta.select();
		try {
			var ok = document.execCommand('copy');
			document.body.removeChild(ta);
			if (ok)
				resolve();
			else
				reject(new Error('execCommand copy failed'));
		} catch (e) {
			document.body.removeChild(ta);
			reject(e);
		}
	});
}

function fmtPeerTime(sec) {
	var d = new Date(Number(sec) * 1000);
	function two(n) { return String(n).padStart(2, '0'); }
	if (!(Number(sec) > 0))
		return '-';
	return d.getFullYear() + '-' + two(d.getMonth() + 1) + '-' + two(d.getDate()) +
		' ' + two(d.getHours()) + ':' + two(d.getMinutes());
}

function renderKvRow(label, value) {
	return E('div', { 'class': 'zpon-kv-row' }, [
		E('span', { 'class': 'zpon-kv-k' }, [ String(label == null ? '' : label) ]),
		E('span', { 'class': 'zpon-kv-v' }, [ (value !== null && value !== undefined && value !== '') ? String(value) : '-' ])
	]);
}

return view.extend({
	omciData: null,
	eventsData: null,
	regsText: null,
	loadError: null,
	omciDirFilter: 'ALL',
	omciQuery: '',
	omciWrap: null,
	eventsWrap: null,
	regsPre: null,
	peersData: null,
	peersWrap: null,

	load: function() {
		var self = this;
		api.ensureCss();
		return Promise.all([
			api.execMgrJson('status-json').then(function(st) {
				self.loadError = null;
				return st || {};
			}).catch(function(err) {
				self.loadError = err && err.message ? err.message : String(err);
				return {};
			}),
			api.execMgrJson('capture-omci-json', { total_captured: 0, count: 0, frames: [] }),
			api.execMgr('events').catch(function() { return '[]'; }),
			api.execMgrJson('peers-json', null)
		]);
	},

	renderOmciTable: function() {
		var data = this.omciData || { total_captured: 0, count: 0, frames: [] };
		var frames = Array.isArray(data.frames) ? data.frames : [];
		var dir = this.omciDirFilter;
		var q = this.omciQuery.trim().toLowerCase();

		var filtered = frames.filter(function(f) {
			if (dir !== 'ALL' && String(f.dir || '').toUpperCase() !== dir)
				return false;
			if (!q)
				return true;
			var hay = [
				f.protocol, f.me_name, f.class_id, f.entity_id,
				f.action_name, f.tci, f.oam_code_name, f.oam_code,
				f.ext_opcode_name, f.vendor, f.oui, f.flags,
				f.summary, f.hex, f.dir
			].join(' ').toLowerCase();
			return hay.indexOf(q) !== -1;
		});

		if (!filtered.length) {
			return E('div', { 'class': 'zpon-empty' },
				frames.length
					? _('No OMCI frames match the current filter.')
					: _('No OMCI frames captured in the kernel ring buffer yet.'));
		}

		return E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, '#'),
						E('th', {}, _('Time (s)')),
						E('th', {}, _('Dir')),
						E('th', {}, _('MIC')),
						E('th', {}, _('TCI')),
						E('th', {}, _('Action')),
						E('th', {}, _('Managed Entity')),
						E('th', {}, _('Payload (Hex)'))
					])
				]),
				E('tbody', {}, filtered.map(function(f, idx) {
					var isRx = String(f.dir || '').toUpperCase() === 'RX';
					var isEponOam = f.protocol === 'epon_oam';
					var ts = isFinite(Number(f.mono_ns)) ? (Number(f.mono_ns) / 1e9).toFixed(3) : '-';
					var tciHex = isFinite(Number(f.tci)) ? ('0x' + Number(f.tci).toString(16).padStart(4, '0')) : '-';
					var eidHex = isFinite(Number(f.entity_id)) ? ('0x' + Number(f.entity_id).toString(16).padStart(4, '0')) : '-';
					var actLabel = (f.action_name || String(f.action || '-')) + (f.ak ? ' Resp' : '');
					var micOrProto = isEponOam
						? api.pill('info', 'OAM')
						: api.pill(f.mic_ok ? 'ok' : 'warn', f.mic_ok ? 'OK' : 'N/A');
					var tciOrFlags = isEponOam
						? (f.flags || (isFinite(Number(f.flags_num)) ? ('0x' + Number(f.flags_num).toString(16).padStart(4, '0')) : '-'))
						: tciHex;
					var actionOrCode = isEponOam
						? (f.ext_opcode_name ? ((f.vendor ? f.vendor + ' ' : '') + f.ext_opcode_name) : (f.oam_code_name || String(f.oam_code || '-')))
						: actLabel;
					var entityOrSummary = isEponOam
						? (f.summary || (f.oam_code_name || 'EPON OAM 0x8809'))
						: ((f.me_name || 'ME') + '(' + f.class_id + '):' + eidHex);
					return E('tr', {}, [
						E('td', { 'class': 'zpon-mono' }, String(idx + 1)),
						E('td', { 'class': 'zpon-mono' }, ts),
						E('td', {}, api.pill(isRx ? 'info' : 'ok', isRx ? 'RX' : 'TX')),
						E('td', {}, micOrProto),
						E('td', { 'class': 'zpon-mono' }, tciOrFlags),
						E('td', {}, actionOrCode),
						E('td', { 'class': 'zpon-mono' }, entityOrSummary),
						E('td', { 'class': 'zpon-mono', 'style': 'font-size:11px;word-break:break-all;min-width:220px;' }, f.hex || '')
					]);
				}))
			])
		]);
	},

	refreshOmci: function(badgeEl) {
		var self = this;
		return api.execMgrJson('capture-omci-json').then(function(d) {
			self.omciData = d || { total_captured: 0, count: 0, frames: [] };
			if (badgeEl)
				badgeEl.textContent = _('Captured: %d · Showing: %d').format(self.omciData.total_captured || 0, self.omciData.count || 0);
			self.omciWrap.innerHTML = '';
			self.omciWrap.appendChild(self.renderOmciTable());
		}).catch(function(err) {
			api.notify('error', _('Failed to capture OMCI ring: %s').format(err && err.message ? err.message : String(err)));
		});
	},

	renderEventsTable: function() {
		var list = Array.isArray(this.eventsData) ? this.eventsData : [];
		if (!list.length)
			return E('div', { 'class': 'zpon-empty' }, _('No zte-pond daemon events recorded yet.'));

		var recent = list.slice(-50).reverse();
		return E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Seq / Time')),
						E('th', {}, _('Event')),
						E('th', {}, _('Details'))
					])
				]),
				E('tbody', {}, recent.map(function(ev) {
					var kind = ev.kind || ev.type || ev.event || ev.name || 'event';
					var detail = ev.message || ev.detail || ev.msg || '';
					var tone = kind === 'security' ? 'ok' : (kind === 'authentication' ? 'warn' : 'info');
					if (!detail) {
						var copy = Object.assign({}, ev);
						delete copy.sequence;
						delete copy.seq;
						delete copy.timestamp_ms;
						delete copy.ts;
						delete copy.kind;
						delete copy.type;
						delete copy.event;
						detail = JSON.stringify(copy);
					}
					return E('tr', {}, [
						E('td', { 'class': 'zpon-mono' }, [ String(formatEventSeqTime(ev)) ]),
						E('td', {}, api.pill(tone, String(kind))),
						E('td', { 'class': 'zpon-mono', 'style': 'font-size:11.5px;word-break:break-word;' }, [ String(detail) ])
					]);
				}))
			])
		]);
	},

	peersBadgeText: function() {
		var d = this.peersData;
		return (d && d.supported)
			? _('ONUs found: %d').format(d.count || 0)
			: _('N/A');
	},

	renderPeers: function() {
		var d = this.peersData;

		if (!d)
			return E('div', { 'class': 'zpon-empty' }, _('The ONU list could not be read.'));
		if (!d.supported)
			return E('div', { 'class': 'zpon-empty' },
				_('The ONU list is not available: %s').format(d.error || '-'));

		var peers = Array.isArray(d.peers) ? d.peers : [];
		var body = peers.length
			? E('div', { 'class': 'zpon-table-wrap' }, [
				E('table', { 'class': 'zpon-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', {}, _('ONU-ID')),
							E('th', {}, _('Serial Number')),
							E('th', {}, _('Registrations')),
							E('th', {}, _('First Seen')),
							E('th', {}, _('Last Registered')),
							E('th', {}, _('Note'))
						])
					]),
					E('tbody', {}, peers.map(function(p) {
						return E('tr', {}, [
							E('td', { 'class': 'zpon-mono' }, String(p.onu_id)),
							E('td', { 'class': 'zpon-mono' }, p.sn || '-'),
							E('td', { 'class': 'zpon-mono' }, String(p.regs || 0)),
							E('td', { 'class': 'zpon-mono' }, fmtPeerTime(p.first)),
							E('td', { 'class': 'zpon-mono' }, fmtPeerTime(p.last)),
							E('td', {}, p.self
								? api.pill('ok', _('This unit'))
								: (p.replaced ? api.pill('muted', _('Replaced')) : ''))
						]);
					}))
				])
			])
			: E('div', { 'class': 'zpon-empty' }, _('No ONU has been recorded yet.'));

		return E('div', {}, [
			body,
			E('div', { 'class': 'zpon-card-sub', 'style': 'margin-top:8px;' },
				_('Recording since %s · replaced: %d · registrations heard since the driver was loaded: %d')
					.format(fmtPeerTime(d.since), d.replaced || 0, d.assign_rx || 0))
		]);
	},

	refreshPeers: function(badgeEl) {
		var self = this;
		return api.execMgrJson('peers-json').then(function(d) {
			self.peersData = d;
			badgeEl.textContent = self.peersBadgeText();
			self.peersWrap.innerHTML = '';
			self.peersWrap.appendChild(self.renderPeers());
		}).catch(function(err) {
			api.notify('error', _('Failed to read the ONU list: %s').format(err && err.message ? err.message : String(err)));
		});
	},

	runBackupDownload: function(btn, cmd, filename, label) {
		btn.disabled = true;
		api.execMgrJson(cmd).then(function(res) {
			if (!res || !res.path)
				throw new Error(_('Backend did not return a file path'));
			var dlName = (res.filename && String(res.filename).trim()) ? String(res.filename).trim() : filename;
			return api.downloadTmpFile(res.path, dlName).then(function() {
				api.notify('info', _('%s ready for download.').format(label));
			});
		}).catch(function(err) {
			api.notify('error', _('%s failed: %s').format(label, err && err.message ? err.message : String(err)));
		}).then(function() {
			btn.disabled = false;
		});
	},

	render: function(res) {
		var self = this;
		var status = (res && res[0]) || {};
		var fac = status.factory || {};
		var opt = status.optical || {};
		this.omciData = (res && res[1]) || { total_captured: 0, count: 0, frames: [] };
		this.eventsData = parseEvents(res && res[2]);
		this.peersData = (res && res[3]) || null;

		/* 0. ONUs sharing this PON port */
		var peersBadge = api.pill('info', this.peersBadgeText());
		this.peersWrap = E('div', {}, [this.renderPeers()]);
		var peersCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('ONUs on This PON Port')),
					E('div', { 'class': 'zpon-card-sub' }, _('Every ONU is listed once, after it has registered with the OLT while this unit was listening. ONUs that stayed online all the time are not visible, so the number is a minimum that grows over time.'))
				]),
				E('div', { 'class': 'zpon-toolbar' }, [
					peersBadge,
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-primary',
						'click': function(ev) {
							var b = ev.currentTarget;
							b.disabled = true;
							self.refreshPeers(peersBadge).then(function() { b.disabled = false; });
						}
					}, _('Refresh')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-danger',
						'click': function(ev) {
							var b = ev.currentTarget;
							if (!confirm(_('Forget all recorded ONUs? This cannot be undone.')))
								return;
							b.disabled = true;
							api.execMgr('clear-peers').then(function() {
								return self.refreshPeers(peersBadge);
							}).catch(function(err) {
								api.notify('error', _('Error: %s').format(err && err.message ? err.message : String(err)));
							}).then(function() { b.disabled = false; });
						}
					}, _('Clear'))
				])
			]),
			this.peersWrap
		]);

		/* 1. OMCI Frame Inspector */
		var omciBadge = api.pill('info', _('Captured: %d · Showing: %d').format(
			this.omciData.total_captured || 0, this.omciData.count || 0));
		this.omciWrap = E('div', {}, [this.renderOmciTable()]);

		var dirSelect = E('select', {
			'class': 'zpon-select',
			'change': function(ev) {
				self.omciDirFilter = ev.target.value;
				self.omciWrap.innerHTML = '';
				self.omciWrap.appendChild(self.renderOmciTable());
			}
		}, [
			E('option', { 'value': 'ALL' }, _('All Directions')),
			E('option', { 'value': 'RX' }, _('RX (OLT -> ONU)')),
			E('option', { 'value': 'TX' }, _('TX (ONU -> OLT)'))
		]);

		var searchInput = E('input', {
			'class': 'zpon-input',
			'type': 'search',
			'placeholder': _('Filter ME / Action / TCI / Hex...'),
			'input': function(ev) {
				self.omciQuery = ev.target.value || '';
				self.omciWrap.innerHTML = '';
				self.omciWrap.appendChild(self.renderOmciTable());
			}
		});

		var omciCard = E('section', { 'class': 'zpon-card' }, [
			this.loadError ? E('div', { 'class': 'zpon-pill zpon-pill-err', 'style': 'margin-bottom:10px;' },
				_('Error: %s').format(this.loadError)) : '',
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Live OMCI Frame Capture Ring')),
					E('div', { 'class': 'zpon-card-sub' }, _('Last 32 decoded OMCI messages from /dev/zte-pon hardware ring buffer'))
				]),
				E('div', { 'class': 'zpon-toolbar' }, [
					omciBadge,
					dirSelect,
					searchInput,
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-primary',
						'click': function(ev) {
							var b = ev.currentTarget;
							b.disabled = true;
							self.refreshOmci(omciBadge).then(function() { b.disabled = false; });
						}
					}, _('Capture Snapshot'))
				])
			]),
			this.omciWrap
		]);

		/* 2. Daemon Events */
		this.eventsWrap = E('div', {}, [this.renderEventsTable()]);
		var eventsCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Control Plane Events (zte-pond)')),
					E('div', { 'class': 'zpon-card-sub' }, _('Recent OMCI / OAM provisioning and state transition events'))
				]),
				E('button', {
					'type': 'button',
					'class': 'zpon-btn',
					'click': function(ev) {
						var b = ev.currentTarget;
						b.disabled = true;
						api.execMgr('events').then(function(raw) {
							self.eventsData = parseEvents(raw);
							self.eventsWrap.innerHTML = '';
							self.eventsWrap.appendChild(self.renderEventsTable());
						}).catch(function(err) {
							api.notify('error', _('Failed to load events: %s').format(err && err.message ? err.message : String(err)));
						}).then(function() {
							b.disabled = false;
						});
					}
				}, _('Refresh Events'))
			]),
			this.eventsWrap
		]);

		/* 3. Factory Parameters & MTD Backup */
		var backupCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Factory Identity (TAGH0201) & Backup Center')),
					E('div', { 'class': 'zpon-card-sub' }, _('Read-only factory MTD metadata and one-click partition / diagnostic exports'))
				])
			]),
			E('div', { 'class': 'zpon-kv' }, [
				renderKvRow(_('Parameter Partition'), fac.param_partition),
				renderKvRow(_('Calibration Partition'), opt.calib_partition),
				renderKvRow(_('Model'), fac.model),
				renderKvRow(_('Hardware Version'), fac.hw_ver),
				renderKvRow(_('Factory SN'), fac.sn),
				renderKvRow(_('Vendor ID / VSSN'), (fac.vendor_id || '-') + ' / ' + (fac.vssn || '-')),
				renderKvRow(_('Factory MAC'), fac.mac),
				renderKvRow(_('Factory LOID Password'), fac.has_loid_password ? _('Present (Protected)') : _('Not Set'))
			]),
			E('div', { 'class': 'zpon-backup-grid' }, [
				E('div', { 'class': 'zpon-backup-tile' }, [
					E('div', {}, [
						E('div', { 'class': 'zpon-backup-title' }, _('Factory Parameter MTD')),
						E('div', { 'class': 'zpon-backup-desc' }, _('Dump raw parameter tags partition containing SN, MAC, and TAGH0201 factory fields.'))
					]),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function(ev) {
							self.runBackupDownload(ev.currentTarget, 'backup-param', 'zte-pon-mtd-param.bin', _('Factory parameter backup'));
						}
					}, _('Download Parameter MTD'))
				]),
				E('div', { 'class': 'zpon-backup-tile' }, [
					E('div', {}, [
						E('div', { 'class': 'zpon-backup-title' }, _('BOSA Calibration MTD')),
						E('div', { 'class': 'zpon-backup-desc' }, _('Dump raw optical calibration partition (SG350H GN25L95_datas or F7005MV3 usercfg/parameter tags).'))
					]),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function(ev) {
							self.runBackupDownload(ev.currentTarget, 'backup-calib', 'zte-pon-mtd-calib.bin', _('BOSA calibration backup'));
						}
					}, _('Download Calibration MTD'))
				]),
				E('div', { 'class': 'zpon-backup-tile' }, [
					E('div', {}, [
						E('div', { 'class': 'zpon-backup-title' }, _('Full Diagnostic Bundle')),
						E('div', { 'class': 'zpon-backup-desc' }, _('Collect PON telemetry, OMCI captures, NPU status, and redacted system logs (.tar.gz).'))
					]),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-primary',
						'click': function(ev) {
							self.runBackupDownload(ev.currentTarget, 'collect-debug', 'zte-pon-debug.tar.gz', _('Diagnostic bundle'));
						}
					}, _('Export Debug Archive'))
				])
			])
		]);

		/* 4. Hardware Register Inspector */
		this.regsPre = E('pre', { 'class': 'zpon-terminal' },
			_('Click "Load Registers" to inspect live PON status summary and hardware registers.'));

		var regsCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Hardware Register Inspector')),
					E('div', { 'class': 'zpon-card-sub' }, _('Live PON status summary & hardware register dump'))
				]),
				E('div', { 'class': 'zpon-toolbar' }, [
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-primary',
						'click': function(ev) {
							var b = ev.currentTarget;
							b.disabled = true;
							self.regsPre.textContent = _('Reading hardware registers...');
							api.execMgr('hw-regs').then(function(txt) {
								self.regsText = txt || _('(empty output)');
								self.regsPre.textContent = self.regsText;
							}).catch(function(err) {
								self.regsPre.textContent = _('Error: %s').format(err && err.message ? err.message : String(err));
							}).then(function() {
								b.disabled = false;
							});
						}
					}, _('Load Registers')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function() {
							if (!self.regsText)
								return;
							copyTextFallback(self.regsText).then(function() {
								api.notify('info', _('Hardware register dump copied to clipboard.'));
							}).catch(function(err) {
								api.notify('error', _('Error: %s').format(err && err.message ? err.message : String(err)));
							});
						}
					}, _('Copy'))
				])
			]),
			this.regsPre
		]);

		return E('div', { 'class': 'zpon-root' }, [
			peersCard,
			omciCard,
			eventsCard,
			backupCard,
			regsCard
		]);
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
