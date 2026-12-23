'use strict';
'require view';
'require dom';
'require poll';
'require rpc';
'require uci';
'require ui';
'require zte-pon.api as api';

var callNetIfaces = rpc.declare({
	object: 'network.interface',
	method: 'dump',
	expect: { 'interface': [] }
});

function renderKvRow(label, value) {
	return E('div', { 'class': 'zpon-kv-row' }, [
		E('span', { 'class': 'zpon-kv-k' }, label),
		E('span', { 'class': 'zpon-kv-v' }, (value !== null && value !== undefined && value !== '') ? String(value) : '-')
	]);
}

/* pon_mgmt is created by zte-pond (zte-pon-mgmt) when the OLT provisions a management VLAN */
function formatMgmtVlan(ifaces) {
	var ifc = null;
	(ifaces || []).forEach(function(i) {
		if (i && i.interface === 'pon_mgmt')
			ifc = i;
	});
	if (!ifc)
		return (uci.get('pon', 'main', 'mgmt_vlan') === 'off') ? _('Disabled') : _('Not provisioned');

	var m = String(ifc.l3_device || ifc.device || '').match(/\.(\d+)$/);
	var addrs = Array.isArray(ifc['ipv4-address']) ? ifc['ipv4-address'] : [];
	var addr = addrs.length && addrs[0].address
		? addrs[0].address + '/' + addrs[0].mask
		: (ifc.up ? _('No address') : _('Down'));
	return (m ? m[1] : '-') + ' · ' + addr;
}

function renderSignalCell(label, ok, okText, badText, warnWhenBad) {
	var tone = ok ? 'ok' : (warnWhenBad ? 'warn' : 'err');
	return E('div', { 'class': 'zpon-signal-cell' }, [
		E('span', {}, label),
		api.pill(tone, ok ? okText : badText)
	]);
}

function renderMutedSignalCell(label, text) {
	return E('div', { 'class': 'zpon-signal-cell' }, [
		E('span', {}, label),
		api.pill('muted', text)
	]);
}

function formatAuthStatus(drv, pond) {
	var code = (pond && pond.authentication_status !== null && pond.authentication_status !== undefined)
		? Number(pond.authentication_status)
		: (drv && drv.loid_auth_status !== '' && drv.loid_auth_status !== undefined ? Number(drv.loid_auth_status) : NaN);

	var map = {
		0: _('Initial'),
		1: _('Success'),
		2: _('LOID Not Found'),
		3: _('Password Mismatch'),
		4: _('Duplicate LOID')
	};
	if (isFinite(code) && map[code])
		return map[code];
	if (pond && pond.authentication_meaning && pond.authentication_meaning !== 'unreported')
		return pond.authentication_meaning;
	return _('Unreported');
}

function formatEnhSecurity(pond) {
	if (!pond)
		return '-';
	if (!pond.enhanced_security)
		return _('Disabled');
	var st = Number(pond.enhanced_security_state || 0);
	var mode = pond.enhanced_security_mode ? String(pond.enhanced_security_mode).toUpperCase() : 'AUTO';
	var msk = pond.msk_active ? ' · MSK' : '';
	return _('State %s').format(st) + ' (' + mode + msk + ')';
}

function formatPbitMask(mask) {
	var m = Number(mask);
	if (!isFinite(m) || m <= 0)
		return '-';
	if ((m & 0xff) === 0xff)
		return _('Any');
	var bits = [];
	for (var i = 0; i < 8; i++) {
		if (m & (1 << i))
			bits.push(i);
	}
	return 'P' + bits.join(',');
}

function formatVid(v) {
	var n = Number(v);
	if (!isFinite(n) || n === 0 || n === 4096 || n === 65535)
		return _('Any');
	if (n === 65534)
		return 'Untagged';
	return String(n);
}

function pillWithTitle(tone, text, title) {
	var attrs = { 'class': 'zpon-pill zpon-pill-' + tone };
	if (title)
		attrs.title = title;
	return E('span', attrs, text);
}

/*
 * PON optical master switch. Prefer what zte-ponctl reports (same rule as
 * zte-pond.init: only an explicit 0/false/no/off/disabled is off, unset or
 * empty means on); fall back to the cached UCI value with the same rule.
 */
function masterSwitchOn(st) {
	var ms = st && st.master_switch;
	if (ms && typeof ms.enabled === 'boolean')
		return ms.enabled;
	var v = uci.get('pon', 'main', 'enabled');
	if (v == null)
		return true;
	return !/^(0|false|no|off|disabled)$/i.test(String(v).trim());
}

function masterSwitchRaw(st) {
	var ms = st && st.master_switch;
	if (ms && typeof ms.raw === 'string')
		return ms.set ? ms.raw : _('unset');
	var v = uci.get('pon', 'main', 'enabled');
	return (v == null) ? _('unset') : String(v);
}

function snSourceLabel(src) {
	switch (src) {
	case 'uci': return _('UCI');
	case 'factory': return _('factory');
	case 'mac-derived': return _('derived from MAC');
	case 'vendor-only': return _('vendor ID only, no MAC');
	default: return src || '';
	}
}

/* Reasons the PON laser is dark or the ONU cannot pass O3 (raw values). */
function noLightReasons(st, masterOn) {
	var drv = st.driver || {};
	/* EPON registers by MAC and LOID, the SN plays no part there */
	var isEpon = String(drv.mode || '').indexOf('epon') !== -1;
	var sni = isEpon ? null : (st.sn_info || null);
	var out = [];

	if (!masterOn) {
		if (api.flagOn(drv.tx_enabled))
			out.push(_('PON optical master switch is set off (pon.main.enabled=%s) but not applied yet; the TX laser is still on.').format(masterSwitchRaw(st)));
		else
			out.push(_('PON optical master switch is off (pon.main.enabled=%s): the TX laser is kept dark and zte-pond is not started. Turn it on under PON Access → Parameters and click Save & Apply.').format(masterSwitchRaw(st)));
		return out;
	}
	if (!drv.present) {
		out.push(_('PON driver is not loaded (/dev/zte-pon missing); there is no optical link.'));
		return out;
	}
	if (sni && sni.invalid) {
		out.push(_('The %s SN "%s" is not a valid PON SN (4 letters/digits + 8 hex, or 16 hex). The driver does not accept it and keeps SN "%s"; OMCI uses SN "%s" (%s). The OLT may not recognise this ONU (stuck at O3).').format(
			snSourceLabel(sni.rejected_from), sni.rejected, sni.driver || '-',
			sni.omci || '-', snSourceLabel(sni.source)));
	} else if (sni && sni.driver && sni.omci &&
		   String(sni.driver).toUpperCase() !== String(sni.omci).toUpperCase()) {
		out.push(_('Driver SN "%s" differs from OMCI SN "%s" (%s); the last PON config may have been rejected by the driver (see the system log). The OLT may not recognise this ONU.').format(
			sni.driver, sni.omci, snSourceLabel(sni.source)));
	}
	if (drv.init_stage === 'disabled')
		out.push(_('PON SerDes is disabled in the driver (Stop Laser, or the last apply failed). Use Apply or Re-init to bring it up.'));
	else if (!api.flagOn(drv.tx_enabled))
		out.push(_('Master switch is on but the TX laser is off (init_stage=%s). Use Apply or Re-init to bring it up.').format(drv.init_stage || '-'));
	return out;
}

function isValidVidNum(v) {
	var n = Number(v);
	return isFinite(n) && Math.floor(n) === n && n >= 1 && n <= 4094;
}

function resolveFlowSpec(flow, baseDev) {
	var base = baseDev || 'pon';
	var act = String((flow && flow.vlan_act_str) || 'PASS').toUpperCase();
	var rawUni = (flow && flow.uni_vid !== undefined) ? Number(flow.uni_vid) : Number(flow && flow.vlan_id);
	var rawAni = (flow && flow.ani_vid !== undefined) ? Number(flow.ani_vid) : Number(flow && flow.vlan_id);
	var uniOk = isValidVidNum(rawUni);
	var aniOk = isValidVidNum(rawAni);

	if (act === 'PUSH_ANI' && aniOk) {
		return {
			vid: rawAni,
			dev: base + '.' + rawAni,
			barePon: false,
			isTranslate: false,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: _('PUSH_ANI → ANI VID %d').format(rawAni),
			hint: _('UNI is Untagged and ANI is %d (PUSH_ANI): binds %s.%d directly on the 420 driver fastpath.').format(rawAni, base, rawAni)
		};
	}

	if (aniOk && uniOk && rawUni !== rawAni) {
		return {
			vid: rawAni,
			dev: base + '.' + rawAni,
			barePon: false,
			isTranslate: true,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: _('TRANSLATE (UNI %d ↔ ANI %d)').format(rawUni, rawAni),
			hint: _('OLT VLAN translation detected (UNI %d ↔ ANI %d): defaults to ANI VID %s.%d for zero-rewrite hardware offload.').format(rawUni, rawAni, base, rawAni)
		};
	}

	if (aniOk) {
		return {
			vid: rawAni,
			dev: base + '.' + rawAni,
			barePon: false,
			isTranslate: false,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: 'PASS → ' + base + '.' + rawAni,
			hint: _('Standard 802.1Q subinterface %s.%d with automatic NPU hardware offload.').format(base, rawAni)
		};
	}

	if (uniOk) {
		return {
			vid: rawUni,
			dev: base + '.' + rawUni,
			barePon: false,
			isTranslate: false,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: 'UNI → ' + base + '.' + rawUni,
			hint: _('Binds 802.1Q subinterface %s.%d based on UNI VID.').format(base, rawUni)
		};
	}

	return {
		vid: null,
		dev: base,
		barePon: true,
		isTranslate: false,
		uniVid: rawUni,
		aniVid: rawAni,
		ruleTag: _('Untagged → %s').format(base),
		hint: _('Both UNI and ANI are Untagged: WAN binds directly to the bare %s netdev without an 802.1Q tag.').format(base)
	};
}

function isDsaReserved(vid, ctx) {
	if (vid === null || vid === undefined || !ctx || !Array.isArray(ctx.dsa_reserved_vids))
		return false;
	return ctx.dsa_reserved_vids.indexOf(Number(vid)) !== -1;
}

function findManagedBridgesForVid(vid, isMc, ctx) {
	if (vid === null || vid === undefined || !ctx || !Array.isArray(ctx.managed_bridges))
		return [];
	var num = Number(vid);
	return ctx.managed_bridges.filter(function(b) {
		if (Number(b.vid) === num)
			return true;
		if (isMc && Number(b.mcast_vid) === num)
			return true;
		return false;
	});
}

function matchPonIptvVid(vid, role, isMc, ponDev, ctx) {
	if (vid === null || vid === undefined || !ctx || !ctx.iptv || !ctx.iptv.installed)
		return false;
	var iptv = ctx.iptv;
	var base = ponDev || ctx.pon_dev || 'pon';
	var devName = base + '.' + vid;
	var wanDev = String(iptv.wan_dev || '');
	var wanOnPon = (wanDev === base || wanDev.indexOf(base + '.') === 0);
	var activeDevs = Array.isArray(iptv.active_pon_devs) ? iptv.active_pon_devs : [];
	var inActive = activeDevs.indexOf(devName) !== -1;

	if (!wanOnPon && !inActive)
		return false;

	if (role === 'unicast') {
		if (!isMc && String(iptv.vlan_id || '') === String(vid))
			return true;
		return !isMc && inActive && String(iptv.mcast_vlan || '') !== String(vid);
	}
	if (role === 'multicast') {
		if (String(iptv.mcast_vlan || '') === String(vid))
			return true;
		return !!isMc && inActive && String(iptv.vlan_id || '') !== String(vid);
	}
	return false;
}

function isPonDevice(dev, ponDev) {
	var d = String(dev || '');
	var base = String(ponDev || 'pon');
	return d === base || d.indexOf(base + '.') === 0;
}

function getWanIpv6Suffix(wan) {
	if (!wan)
		return '';
	if (wan.wan6_bound)
		return '+wan6';
	var v6 = String(wan.ipv6 || '').trim();
	if (wan.proto === 'pppoe' && (!v6 || v6 === 'auto'))
		return '+wan_6';
	return '';
}

function getWanFirewallIssue(ctx, ponDev) {
	if (!ctx || !ctx.ok || !ctx.wan)
		return null;
	var wan = ctx.wan;
	if (!wan.exists || !wan.auto || !isPonDevice(wan.device, ponDev))
		return null;
	var missingWan = !wan.in_firewall_wan;
	var missingWan6 = !!(wan.wan6_bound && !wan.wan6_in_firewall_wan);
	if (!missingWan && !missingWan6)
		return null;
	var ifaces = [];
	if (missingWan)
		ifaces.push('wan');
	if (missingWan6)
		ifaces.push('wan6');
	return {
		missingWan: missingWan,
		missingWan6: missingWan6,
		noWanZone: !ctx.firewall_wan_zone_exists,
		ifaces: ifaces,
		device: wan.device
	};
}

function findCustomL3ForDev(dev, ctx) {
	if (!dev || !ctx || !Array.isArray(ctx.custom_l3_ifaces))
		return [];
	return ctx.custom_l3_ifaces.filter(function(c) {
		return c && c.device === dev;
	});
}

function findUnzonedCustomL3(ctx) {
	if (!ctx || !ctx.ok || !Array.isArray(ctx.custom_l3_ifaces))
		return [];
	return ctx.custom_l3_ifaces.filter(function(c) {
		return c && c.name && !c.firewall_zone;
	});
}

function formatCustomL3List(list) {
	return (list || []).map(function(c) {
		return c.name + ' (' + String(c.proto || 'l3').toUpperCase() + ')';
	}).join(', ');
}

function resolveWanTargetForModal(wanDev, baseDev, flows) {
	var devStr = String(wanDev || baseDev || 'pon');
	var list = Array.isArray(flows) ? flows : [];
	for (var i = 0; i < list.length; i++) {
		if (api.flagOn(list[i].multicast))
			continue;
		var sp = resolveFlowSpec(list[i], baseDev);
		if (sp.dev === devStr)
			return { flow: list[i], spec: sp };
	}
	var vid = null;
	if (devStr.indexOf(baseDev + '.') === 0) {
		var tail = Number(devStr.slice(baseDev.length + 1));
		if (isValidVidNum(tail))
			vid = tail;
	}
	return {
		flow: { gem_id: '-', multicast: 0 },
		spec: {
			vid: vid,
			dev: devStr,
			barePon: devStr === baseDev,
			isTranslate: false,
			uniVid: vid,
			aniVid: vid,
			ruleTag: vid !== null ? ('WAN → ' + devStr) : (_('Untagged → %s').format(baseDev)),
			hint: _('Existing network.wan device (%s). Re-saving will attach wan / wan6 to the firewall "wan" zone.').format(devStr)
		}
	};
}

return view.extend({
	statusData: null,
	wanIfaces: null,
	bindContext: null,
	loadError: null,
	autoPoll: true,
	busy: false,
	refreshSeq: 0,
	rootEl: null,

	fetchAll: function(includeBindCtx) {
		var wantBind = (includeBindCtx !== false);
		return Promise.all([
			api.execMgrJson('status-json').then(function(st) {
				return { data: st || {}, error: null };
			}).catch(function(err) {
				return {
					data: null,
					error: err && err.message ? err.message : String(err)
				};
			}),
			L.resolveDefault(callNetIfaces(), null),
			wantBind ? api.fetchBindContext().catch(function() {
				return null;
			}) : Promise.resolve(null)
		]);
	},

	load: function() {
		var seq = ++this.refreshSeq;
		api.ensureCss();
		return Promise.all([
			this.fetchAll(true),
			uci.load('pon').catch(function() { return null; })
		]).then(function(res) {
			res.seq = seq;
			return res;
		});
	},

	runAction: function(cmd, label, confirmText) {
		var self = this;
		if (this.busy)
			return Promise.resolve();

		var execute = function() {
			if (self.busy)
				return Promise.resolve();
			self.busy = true;
			self.refreshSeq++;
			return api.execMgr(cmd).then(function() {
				self.busy = false;
				api.notify('info', _('%s completed successfully.').format(label));
				return self.refreshView();
			}, function(err) {
				self.busy = false;
				api.notify('error', _('%s failed: %s').format(label, err && err.message ? err.message : String(err)));
			});
		};

		if (!confirmText)
			return execute();

		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn',
			'click': ui.hideModal
		}, _('Cancel'));
		var confirmBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn zpon-btn-danger',
			'click': function() {
				cancelBtn.disabled = true;
				confirmBtn.disabled = true;
				confirmBtn.classList.add('spinning');
				execute().then(function() {
					ui.hideModal();
				}, function() {
					ui.hideModal();
				});
			}
		}, label);

		ui.showModal(_('Confirm Action'), [
			E('p', {}, confirmText),
			E('div', { 'class': 'button-row' }, [
				cancelBtn,
				confirmBtn
			])
		], 'cbi-modal', 'zpon-modal');
	},

	refreshView: function(includeBindCtx) {
		var self = this;
		if (!this.rootEl || this.busy)
			return Promise.resolve();
		var wantBind = (includeBindCtx !== false);
		var seq = ++this.refreshSeq;
		return this.fetchAll(wantBind).then(function(pair) {
			if (seq !== self.refreshSeq || !self.rootEl || self.busy)
				return;
			var stRes = pair[0] || { data: null, error: null };
			self.loadError = stRes.error || null;
			self.statusData = stRes.data || self.statusData || {};
			self.wanIfaces = Array.isArray(pair[1]) ? pair[1] : (self.wanIfaces || []);
			if (wantBind)
				self.bindContext = pair[2] || self.bindContext || api.defaultBindContext();
			dom.content(self.rootEl, self.buildDashboard());
		});
	},

	buildHeroCard: function(st) {
		var self = this;
		var drv = st.driver || {};
		var fac = st.factory || {};
		var pond = st.pond || null;

		var ponEnabled = masterSwitchOn(st);
		var txOn = api.flagOn(drv.tx_enabled);
		var drvInit = api.flagOn(drv.initialized);
		var serdesInactive = !drv.present || !drvInit || drv.init_stage === 'disabled';
		var masterOff = !ponEnabled && !txOn;
		var sni = st.sn_info || null;
		var reasons = noLightReasons(st, ponEnabled);
		var snText;
		if (sni) {
			var srcLbl = snSourceLabel(sni.source);
			if (sni.driver && sni.omci && String(sni.driver).toUpperCase() !== String(sni.omci).toUpperCase())
				snText = 'SN: ' + sni.driver + ' · OMCI: ' + sni.omci + (srcLbl ? ' (' + srcLbl + ')' : '');
			else if (sni.driver || sni.omci)
				snText = 'SN: ' + (sni.driver || sni.omci) + (srcLbl ? ' (' + srcLbl + ')' : '');
			else
				snText = (drv.sn || fac.sn) ? 'SN: ' + (drv.sn || fac.sn) : '';
		} else {
			snText = (drv.sn || fac.sn) ? 'SN: ' + (drv.sn || fac.sn) : '';
		}
		var tone = (masterOff || (drv.present && serdesInactive)) ? 'muted' : api.stateTone(drv);
		var headline = !drv.present
			? _('Driver Unavailable')
			: ((masterOff || drv.init_stage === 'disabled') ? _('PON Disabled') : (drv.onu_state || _('Stopped')));
		var modeText = api.modeLabel(drv.mode || uci.get('pon', 'main', 'mode') || 'xgpon');
		var srvReady = api.flagOn(drv.service_ready) || (pond && pond.backend_state === 'ready');
		var rxLos = !drv.present || api.flagOn(drv.rx_los);

		var oltParts = pond
			? [pond.olt_vendor_id, pond.olt_equipment_id, pond.olt_version].filter(function(x) { return !!x; })
			: [];
		var oltLabel = oltParts.length ? oltParts.join(' / ') : '-';

		var allocGem = (pond && (pond.active_alloc_id !== null || pond.active_gem_id !== null))
			? ((pond.active_alloc_id !== null ? pond.active_alloc_id : '-') + ' / ' +
			   (pond.active_gem_id !== null ? pond.active_gem_id : '-'))
			: '-';

		var loidLabel = (drv.loid ? (drv.loid + ' · ') : '') + formatAuthStatus(drv, pond);
		var ctrlStateMap = {
			ready: _('Ready'),
			idle: _('Idle'),
			starting: _('Starting'),
			waiting_link: _('Waiting for link'),
			waiting_o5: _('Waiting for O5'),
			provisioning: _('Provisioning'),
			auth_failed: _('Auth Failed'),
			disabled: _('Disabled'),
			oam_auth: _('OAM Auth'),
			oam_discovery: _('OAM Discovery')
		};
		var ctrlState = pond ? (pond.backend_state || 'idle') : '';
		var ctrlPlane = pond
			? ((pond.protocol || 'omci').toUpperCase() + ' · ' + (ctrlStateMap[ctrlState] || ctrlState))
			: _('Stopped');

		var modelBadge = (fac.model || '') + (fac.hw_ver ? ' (' + fac.hw_ver + ')' : '');

		return E('section', { 'class': 'zpon-hero' }, [
			this.loadError ? E('div', { 'class': 'zpon-pill zpon-pill-err' }, this.loadError) : '',
			E('div', { 'class': 'zpon-hero-top' }, [
				E('div', { 'class': 'zpon-hero-state' }, [
					E('span', { 'class': 'zpon-beacon is-' + tone }),
					E('div', {}, [
						E('div', { 'class': 'zpon-hero-headline' }, headline),
						E('div', { 'class': 'zpon-hero-meta' }, [
							api.pill('info', modeText),
							masterOff
								? api.pill('muted', _('Master Switch OFF'))
								: (serdesInactive
									? api.pill('muted', drv.init_stage === 'disabled' ? _('SerDes Disabled') : _('Initializing'))
									: api.pill(srvReady ? 'ok' : 'warn', srvReady ? _('Datapath Ready') : _('Provisioning'))),
							(masterOff || serdesInactive)
								? ''
								: api.pill(rxLos ? 'err' : 'ok', rxLos ? _('Optical LOS') : _('Signal Present')),
							api.pill(txOn ? 'ok' : 'muted', txOn ? _('TX Laser ON') : _('TX Laser OFF')),
							modelBadge ? api.pill('muted', modelBadge) : '',
							snText ? E('span', { 'class': 'zpon-mono' }, [ snText ]) : '',
							(sni && sni.invalid) ? pillWithTitle(
								String(drv.mode || '').indexOf('epon') !== -1 ? 'warn' : 'err', _('SN Invalid'), sni.rejected) : ''
						]),
						reasons.length ? E('div', { 'class': 'zpon-card-sub', 'style': 'margin-top:6px;color:var(--zpon-warn);' },
							reasons.map(function(r) { return E('div', {}, [ r ]); })) : ''
					])
				]),
				E('div', { 'class': 'zpon-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-primary',
						'click': function() { self.runAction('apply', _('Apply Settings')); }
					}, _('Apply')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function() { self.runAction('register', _('Re-register ONU')); }
					}, _('Re-register')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function() { self.runAction('calibrate', _('BOSA Calibration')); }
					}, _('Calibrate BOSA')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function() {
							self.runAction('reinit', _('Re-init PON'),
								_('Re-initializing the PON MAC & SerDes will temporarily drop the optical link and PPPoE sessions. Continue?'));
						}
					}, _('Re-init')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-danger',
						'click': function() {
							self.runAction('stop', _('Stop Laser'),
								_('This will shut down the PON daemon and disable the TX optical laser until re-applied. Continue?'));
						}
					}, _('Stop Laser')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function(ev) {
							self.autoPoll = !self.autoPoll;
							ev.currentTarget.textContent = self.autoPoll ? _('Auto: 5s') : _('Auto: Paused');
						}
					}, this.autoPoll ? _('Auto: 5s') : _('Auto: Paused')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function() { self.refreshView(); }
					}, _('Refresh'))
				])
			]),
			E('div', { 'class': 'zpon-hero-stats' }, [
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('OLT Vendor / Ver')),
					E('div', { 'class': 'zpon-stat-val' }, [ String(oltLabel) ])
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('ONU-ID')),
					E('div', { 'class': 'zpon-stat-val' }, [ String(drv.onu_id || '-') ])
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('EqD')),
					E('div', { 'class': 'zpon-stat-val' }, [ drv.eqd !== undefined ? String(drv.eqd) : '-' ])
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Alloc / GEM')),
					E('div', { 'class': 'zpon-stat-val' }, [ String(allocGem) ])
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('LOID / Auth')),
					E('div', { 'class': 'zpon-stat-val' }, [ String(loidLabel) ])
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Control Plane')),
					E('div', { 'class': 'zpon-stat-val' }, ctrlPlane)
				])
			])
		]);
	},

	buildOpticalCard: function(st) {
		var drv = st.driver || {};
		var opt = st.optical || {};
		var ponEnabled = masterSwitchOn(st);
		var drvInit = api.flagOn(drv.initialized);
		var txOn = api.flagOn(drv.tx_enabled);
		var serdesInactive = !drv.present || !drvInit || drv.init_stage === 'disabled';
		var ponOff = (!ponEnabled && !txOn) || serdesInactive;
		var calibOk = (typeof opt.calibrated === 'boolean')
			? opt.calibrated
			: (opt.calib_status === 'applied' || opt.calib_status === 'already_calibrated');
		var ddmValid = !ponOff && calibOk && !opt.calib_busy &&
			(opt.ddm_valid !== false) && (opt.a2_status === 'raw');
		var calibStatus = opt.calib_busy ? 'busy' : (opt.calib_status || _('unknown'));
		var calibTone = calibOk
			? 'ok'
			: (opt.calib_busy
				? 'warn'
				: (ponOff && opt.calib_status === 'partition_present'
					? 'muted'
					: (opt.calib_status === 'partition_present' ? 'warn' : 'err')));
		var calibSrc = (opt.calib_source && opt.calib_source !== 'none') ? opt.calib_source : '';
		var calibFallback = !!opt.calib_mode_fallback;

		var bosaItems = [
			E('span', {}, [_('Chip: '), E('strong', {}, opt.chip || _('unknown'))]),
			E('span', {}, [_('I2C Bus: '), E('strong', {}, opt.i2c_bus !== undefined ? String(opt.i2c_bus) : '-')]),
			E('span', {}, [_('Partition: '), E('strong', {}, opt.calib_partition || '-')]),
			E('span', {}, [_('Calib Bytes: '), E('strong', {}, opt.calib_bytes !== undefined ? String(opt.calib_bytes) : '-')]),
			E('span', {}, [_('A2 Status: '), E('strong', {}, (opt.a2_status || '-') + (opt.a2_page ? ' (' + opt.a2_page + ')' : ''))]),
			E('span', {}, [_('APD LUT: '), E('strong', {}, opt.apd_lut_head || '-')])
		];
		if (calibSrc) {
			bosaItems.push(E('span', {}, [
				_('Calib File: '),
				E('strong', {}, calibSrc + (calibFallback ? ' (' + _('cross-mode fallback') + ')' : ''))
			]));
		}
		var rxOff = Number(opt.ddm_rx_offset || 0);
		var txOff = Number(opt.ddm_tx_offset || 0);
		if (Math.abs(rxOff) >= 0.005 || Math.abs(txOff) >= 0.005) {
			var offStr = 'RX ' + (rxOff >= 0 ? '+' : '') + rxOff.toFixed(2) +
				' / TX ' + (txOff >= 0 ? '+' : '') + txOff.toFixed(2) + ' dB';
			if (ddmValid && typeof opt.rx_power_raw_dbm === 'number' && typeof opt.tx_power_raw_dbm === 'number') {
				offStr += ' (' + _('raw') + ' ' + opt.rx_power_raw_dbm.toFixed(2) +
					' / ' + opt.tx_power_raw_dbm.toFixed(2) + ' dBm)';
			}
			bosaItems.push(E('span', {}, [
				_('DDM Offset: '),
				E('strong', {}, offStr)
			]));
		}

		var cardSub;
		if (ddmValid)
			cardSub = _('Real-time BOSA optical power, bias, temperature, and calibration status');
		else if (opt.calib_busy)
			cardSub = _('BOSA calibration is in progress; optical DDM telemetry is temporarily unavailable (N/A).');
		else if (ponOff && !calibOk)
			cardSub = _('PON is disabled and BOSA is not calibrated; no valid optical power data (N/A).');
		else if (ponOff)
			cardSub = _('PON is disabled; optical DDM monitoring is paused (N/A).');
		else if (!calibOk)
			cardSub = _('BOSA is not calibrated; raw A2h registers are withheld until calibration succeeds (N/A).');
		else
			cardSub = _('Optical DDM telemetry is currently unavailable (N/A).');

		var headerRight = ddmValid
			? api.pill(calibTone, _('Calibration: %s').format(calibStatus))
			: E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center;' }, [
				api.pill('muted', _('DDM: N/A')),
				api.pill(calibTone, _('Calibration: %s').format(calibStatus))
			]);

		var cardChildren = [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Optical Transceiver Telemetry (SFF-8472 DDM)')),
					E('div', { 'class': 'zpon-card-sub' }, cardSub)
				]),
				headerRight
			]),
			E('div', { 'class': 'zpon-ddm-grid' }, [
				api.renderDdmGauge('rx', ddmValid ? opt.rx_power_dbm : null),
				api.renderDdmGauge('tx', ddmValid ? opt.tx_power_dbm : null),
				api.renderDdmGauge('bias', ddmValid ? opt.tx_bias_ma : null),
				api.renderDdmGauge('temp', ddmValid ? opt.temp_c : null),
				api.renderDdmGauge('vcc', ddmValid ? opt.vcc_v : null)
			]),
			E('div', { 'class': 'zpon-bosa-strip' }, bosaItems)
		];
		if (calibFallback && calibSrc) {
			cardChildren.push(E('div', { 'class': 'zpon-card-sub', 'style': 'margin-top:8px;' },
				_('Single-mode XG-PON BOSA detected: using factory %s for shared 1270 nm / 1577 nm optics (expected; do not replace with another unit\'s epon.bin).').format(calibSrc)));
		}

		return E('section', { 'class': 'zpon-card' }, cardChildren);
	},

	buildTelemetryGrid: function(st) {
		var drv = st.driver || {};
		var pond = st.pond || null;

		var drvInit = api.flagOn(drv.initialized);
		var serdesInactive = !drv.present || !drvInit || drv.init_stage === 'disabled';
		var rxLos = api.flagOn(drv.rx_los);
		var hasOpsd = drv.bosa_opsd !== undefined && drv.bosa_opsd !== null && drv.bosa_opsd !== '';
		var opsd = hasOpsd && api.flagOn(drv.bosa_opsd);
		var txOn = api.flagOn(drv.tx_enabled);
		var pll = api.flagOn(drv.pll_locked);
		var cdr = api.flagOn(drv.cdr_locked);
		var dsSync = api.flagOn(drv.ds_synced);
		var micOk = api.flagOn(drv.omci_mic_verified);
		var keysOk = api.flagOn(drv.keys_derived);

		var omccHex = (pond && isFinite(Number(pond.omcc_version)))
			? ('0x' + Number(pond.omcc_version).toString(16))
			: '-';

		var isEpon = !!(drv.epon || (pond && pond.protocol === 'oam'));
		var epon = drv.epon || {};

		var signalCells;
		if (serdesInactive) {
			var inactiveLabel = !drv.present
				? _('N/A')
				: (drv.init_stage === 'disabled' ? _('DISABLED') : _('UNKNOWN'));
			signalCells = [
				renderMutedSignalCell('LOS', inactiveLabel),
				renderMutedSignalCell('OPSD', inactiveLabel),
				txOn ? renderSignalCell('TX', true, _('ON'), _('OFF'), true)
				     : renderMutedSignalCell('TX', _('OFF')),
				renderMutedSignalCell('PLL', inactiveLabel),
				renderMutedSignalCell('CDR', inactiveLabel),
				renderMutedSignalCell('SYNC', inactiveLabel)
			];
			if (!isEpon) {
				signalCells.push(renderMutedSignalCell('KEYS', inactiveLabel));
				signalCells.push(renderMutedSignalCell('MIC', inactiveLabel));
			}
		} else {
			signalCells = [
				renderSignalCell('LOS', !rxLos, _('OK'), _('ALARM'), false),
				hasOpsd ? renderSignalCell('OPSD', opsd, _('ON'), _('OFF'), true)
				        : renderMutedSignalCell('OPSD', _('N/A')),
				renderSignalCell('TX', txOn, _('ON'), _('OFF'), true),
				renderSignalCell('PLL', pll, _('LOCKED'), _('UNLOCKED'), false),
				renderSignalCell('CDR', cdr, _('LOCKED'), _('UNLOCKED'), true),
				renderSignalCell('SYNC', dsSync, _('LOCKED'), _('UNLOCKED'), true)
			];
			if (!isEpon) {
				signalCells.push(renderSignalCell('KEYS', keysOk, _('OK'), _('PENDING'), true));
				signalCells.push(renderSignalCell('MIC', micOk, _('VERIFIED'), _('PENDING'), true));
			}
		}

		var physRows = [
			renderKvRow(_('SerDes Sequence'), drv.serdes_sequence),
			renderKvRow(_('Init Stage'), drv.init_stage)
		];
		if (isEpon) {
			if (epon.uopc_pre_gap !== undefined) {
				physRows.push(renderKvRow(_('UOPC Gap / Sel0'),
					(epon.uopc_pre_gap || '-') + ' / ' + (epon.uopc_fifo_sel0 || '-')));
			}
			if (epon.red_fec_en !== undefined) {
				physRows.push(renderKvRow(_('NPPT RED US FEC'),
					epon.red_fec_en ? _('Enabled') : _('Disabled')));
			}
		} else {
			physRows.push(renderKvRow(_('PON Tag'), drv.pon_tag));
			physRows.push(renderKvRow(_('Enhanced Security'), formatEnhSecurity(pond)));
			physRows.push(renderKvRow(_('OMCI TX / IK Mode'),
				(drv.omci_tx_mode !== undefined ? drv.omci_tx_mode : '-') + ' / ' +
				(drv.omci_ik_mode !== undefined ? drv.omci_ik_mode : '-')));
			physRows.push(renderKvRow(_('OMCC Version'), omccHex));
			physRows.push(renderKvRow(_('Management VLAN'), formatMgmtVlan(this.wanIfaces)));
		}

		var physCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('h3', { 'class': 'zpon-card-title' }, _('Physical Layer & Security'))
			]),
			E('div', { 'class': 'zpon-signal-grid' }, signalCells),
			E('div', { 'class': 'zpon-kv' }, physRows)
		]);

		var tcontGemVlan = pond
			? [pond.tcont_count || 0, pond.gem_port_count || 0, pond.vlan_rule_count || 0].join(' / ')
			: '-';

		var protoRows;
		if (isEpon) {
			var llidStr = epon.registered && epon.assigned_llid !== undefined && epon.assigned_llid !== 65535
				? epon.assigned_llid + ' (0x' + Number(epon.assigned_llid).toString(16) + ')'
				: '-';
			var ctcStr = pond
				? ((pond.oam_discovery_complete ? _('Complete') : _('Pending')) + ' · ' +
				   (pond.oam_ctc_supported ? ('CTC ' + (pond.oam_ctc_version || '')) : (pond.oam_profile || 'ctc')))
				: '-';
			var churnStr = epon.churning_active
				? (_('Active') + ' (idx=' + (epon.churning_key_idx || 0) + ', keys=' + api.fmtNum(epon.churning_keys_set) + ')')
				: _('Inactive');
			var fecStr = (epon.fec_rx_en ? 'RX:ON' : 'RX:OFF') + ' / ' + (epon.fec_tx_en ? 'TX:ON' : 'TX:OFF') +
				' (' + _('corr') + '=' + api.fmtNum(epon.fec_corr_cwds) +
				', ' + _('uncorr') + '=' + api.fmtNum(epon.fec_uncorr_blks) + ')';
			protoRows = [
				renderKvRow(_('Assigned LLID'), llidStr),
				renderKvRow(_('MPCP GATE (Disc / Norm)'), api.fmtNum(epon.mpcp_rx_disgate) + ' / ' + api.fmtNum(epon.mpcp_rx_norgate)),
				renderKvRow(_('MPCP Reg / Req / Ack / Rpt'),
					[api.fmtNum(epon.mpcp_rx_register), api.fmtNum(epon.mpcp_tx_reg_req),
					 api.fmtNum(epon.mpcp_tx_reg_ack), api.fmtNum(epon.mpcp_tx_report)].join(' / ')),
				renderKvRow(_('OAM Discovery'), ctcStr),
				renderKvRow(_('OAM RX / TX'), api.fmtNum(epon.rx_oam_cnt !== undefined ? epon.rx_oam_cnt : drv.omci_rx_cnt) + ' / ' +
					api.fmtNum(epon.tx_oam_cnt !== undefined ? epon.tx_oam_cnt : drv.omci_tx_cnt)),
				renderKvRow(_('Triple Churning'), churnStr),
				renderKvRow(_('FEC / Codewords'), fecStr),
				renderKvRow(_('DS Sync / LLID Ctrl'), (epon.dn_sync_reg || '-') + ' / ' + (epon.reg_state_reg || '-')),
				renderKvRow(_('Hardware IRQs'), api.fmtNum(drv.irq_cnt)),
				renderKvRow(_('EMAC EOP ERR / L1 / L2 Recov'),
					[api.fmtNum(epon.eop_err_cnt), api.fmtNum(epon.l1_recov_cnt), api.fmtNum(epon.l2_recov_cnt)].join(' / ')),
				renderKvRow(_('MPCP NACK / Dereg / CRC32'),
					[api.fmtNum(epon.mpcp_nack_cnt), api.fmtNum(epon.mpcp_dereg_cnt), api.fmtNum(epon.rx_crc32_errs)].join(' / '))
			];
		} else {
			protoRows = [
				renderKvRow(_('PLOAM RX / TX'), api.fmtNum(drv.ploam_rx_cnt) + ' / ' + api.fmtNum(drv.ploam_tx_cnt)),
				renderKvRow(_('Last PLOAM ID'), drv.last_ploam_id),
				renderKvRow(_('OMCI RX / TX'), api.fmtNum(drv.omci_rx_cnt) + ' / ' + api.fmtNum(drv.omci_tx_cnt)),
				renderKvRow(_('UGEM OMCC TX'), api.fmtNum(drv.ugem_omcc_tx_pkts)),
				renderKvRow(_('Hardware IRQs'), api.fmtNum(drv.irq_cnt)),
				renderKvRow(_('Key Ctrl / Reports'), api.fmtNum(drv.key_ctrl_rx) + ' / ' + api.fmtNum(drv.key_report_tx)),
				renderKvRow(_('Deactivate / Disable-SN'), api.fmtNum(drv.deactivate_cnt) + ' / ' + api.fmtNum(drv.disable_sn_cnt)),
				renderKvRow(_('FIFO / O5 Recoveries'), api.fmtNum(drv.fifo_recoveries) + ' / ' + api.fmtNum(drv.o5_stall_recoveries)),
				renderKvRow(_('T-CONT / GEM / VLAN Rules'), tcontGemVlan),
				renderKvRow(_('OMCI Parse Errors'), pond ? api.fmtNum(pond.parse_errors) : '0')
			];
		}

		var protoCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('h3', { 'class': 'zpon-card-title' }, _('Protocol & Reliability Counters'))
			]),
			E('div', { 'class': 'zpon-kv' }, protoRows)
		]);

		return E('div', { 'class': 'zpon-grid-2' }, [physCard, protoCard]);
	},

	buildFirewallDiagBanners: function(st, flows) {
		var self = this;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(st);
		var banners = [];
		var wanFwIssue = getWanFirewallIssue(ctx, baseDev);

		if (wanFwIssue) {
			var actions = [];
			if (!wanFwIssue.noWanZone) {
				actions.push(E('button', {
					'class': 'zpon-btn zpon-btn-xs zpon-btn-primary',
					'type': 'button',
					'click': function() {
						var target = resolveWanTargetForModal(wanFwIssue.device, baseDev, flows);
						self.openWanBindModal(target.flow, target.spec, flows || []);
					}
				}, _('Fix via Quick Bind WAN')));
			}
			actions.push(E('a', {
				'class': 'zpon-btn zpon-btn-xs',
				'href': L.url('admin/network/firewall')
			}, _('Open Firewall Settings')));

			banners.push(E('div', { 'class': 'zpon-modal-banner is-warn zpon-card-banner' }, [
				E('strong', {}, _('Missing Firewall WAN Zone')),
				E('span', {}, wanFwIssue.noWanZone
					? _('No firewall "wan" zone was found for %s (%s). Configure a firewall wan zone to enable NAT/masquerade and inbound protection.').format(
						wanFwIssue.ifaces.join(', '), wanFwIssue.device)
					: _('Interface %s (%s) is not assigned to the firewall "wan" zone. LAN clients may lose Internet access (no NAT) or expose router ports.').format(
						wanFwIssue.ifaces.join(', '), wanFwIssue.device)),
				E('div', { 'class': 'zpon-banner-actions' }, actions)
			]));
		}

		var unzonedCustom = findUnzonedCustomL3(ctx);
		if (unzonedCustom.length) {
			banners.push(E('div', { 'class': 'zpon-modal-banner is-warn zpon-card-banner' }, [
				E('strong', {}, _('Custom L3 Interface Without Firewall Zone')),
				E('span', {}, _('Detected custom PON L3 interface(s) with no firewall zone: %s. Assign them to the appropriate firewall zone (e.g. wan) to ensure NAT and firewall protection.').format(
					unzonedCustom.map(function(c) {
						return c.name + ' (' + c.device + ' · ' + String(c.proto || 'l3').toUpperCase() + ')';
					}).join(', '))),
				E('div', { 'class': 'zpon-banner-actions' }, [
					E('a', {
						'class': 'zpon-btn zpon-btn-xs',
						'href': L.url('admin/network/firewall')
					}, _('Open Firewall Settings')),
					E('a', {
						'class': 'zpon-btn zpon-btn-xs',
						'href': L.url('admin/network/network')
					}, _('Open Network Interfaces'))
				])
			]));
		}

		return banners;
	},

	buildNetdevsCard: function(st) {
		var nets = st.netdevs || {};
		var ponDev = this.getPonBaseDev(st);
		var baseName = (nets.pon && nets.pon.name) || ponDev;
		var rows = [];

		if (nets.pon && nets.pon.present)
			rows.push({ role: _('PON Base'), data: nets.pon });
		if (Array.isArray(nets.vlans)) {
			nets.vlans.forEach(function(v) {
				rows.push({ role: _('VLAN Subif'), data: v });
			});
		}

		var ctx = this.bindContext || {};
		var roleMap = {};
		var warnMap = {};
		var customL3Names = {};
		function pushRole(dev, desc) {
			if (!dev || !desc)
				return;
			if (!roleMap[dev])
				roleMap[dev] = [];
			if (roleMap[dev].indexOf(desc) === -1)
				roleMap[dev].push(desc);
		}
		function pushWarn(dev, msg) {
			if (!dev || !msg)
				return;
			if (!warnMap[dev])
				warnMap[dev] = [];
			if (warnMap[dev].indexOf(msg) === -1)
				warnMap[dev].push(msg);
		}

		(ctx.custom_l3_ifaces || []).forEach(function(c) {
			if (c && c.name)
				customL3Names[c.name] = true;
		});

		(this.wanIfaces || []).forEach(function(ifc) {
			if (!ifc || !ifc.interface || customL3Names[ifc.interface])
				return;
			pushRole(String(ifc.device || ''), ifc.interface);
			pushRole(String(ifc.l3_device || ''), ifc.interface);
		});
		if (ctx.wan && ctx.wan.exists && ctx.wan.auto && ctx.wan.device) {
			pushRole(ctx.wan.device, 'wan' + getWanIpv6Suffix(ctx.wan));
		}
		var wanFwIssue = getWanFirewallIssue(ctx, ponDev);
		if (wanFwIssue)
			pushWarn(wanFwIssue.device, _('Missing Firewall WAN Zone'));

		(ctx.custom_l3_ifaces || []).forEach(function(c) {
			if (!c || !c.name || !c.device)
				return;
			pushRole(c.device, _('Custom L3 (%s · %s)').format(c.name, String(c.proto || 'l3').toUpperCase()));
			if (ctx.ok && !c.firewall_zone)
				pushWarn(c.device, _('No Firewall Zone'));
		});

		if (ctx.iptv && ctx.iptv.installed) {
			var iptvWan = String(ctx.iptv.wan_dev || '');
			var iptvOnPon = (iptvWan === ponDev || iptvWan.indexOf(ponDev + '.') === 0);
			var activeIptvDevs = Array.isArray(ctx.iptv.active_pon_devs) ? ctx.iptv.active_pon_devs : [];
			var ucDev = ctx.iptv.vlan_id ? (ponDev + '.' + ctx.iptv.vlan_id) : '';
			var mcDevCfg = ctx.iptv.mcast_vlan ? (ponDev + '.' + ctx.iptv.mcast_vlan) : '';
			if (ucDev && (iptvOnPon || activeIptvDevs.indexOf(ucDev) !== -1))
				pushRole(ucDev, 'zte_iptv.vlan_id');
			if (mcDevCfg && (iptvOnPon || activeIptvDevs.indexOf(mcDevCfg) !== -1))
				pushRole(mcDevCfg, 'zte_iptv.mcast_vlan');
			activeIptvDevs.forEach(function(adev) {
				if (adev && adev !== ucDev && adev !== mcDevCfg)
					pushRole(adev, 'zte_iptv');
			});
		}
		(ctx.managed_bridges || []).forEach(function(b) {
			if (b.pon_dev)
				pushRole(b.pon_dev, b.bridge);
			if (b.mcast_dev)
				pushRole(b.mcast_dev, b.bridge + ' (mcast)');
		});

		var flows = (st.datapath && Array.isArray(st.datapath.candidates)) ? st.datapath.candidates : [];
		var diagBanners = this.buildFirewallDiagBanners(st, flows);

		var tableNode = rows.length ? E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Interface')),
						E('th', {}, _('Role')),
						E('th', {}, _('Link State')),
						E('th', {}, _('Carrier')),
						E('th', {}, _('RX Packets / Bytes')),
						E('th', {}, _('TX Packets / Bytes'))
					])
				]),
				E('tbody', {}, rows.map(function(item) {
					var nd = item.data;
					var up = nd.operstate === 'up' || nd.carrier === 1;
					var extraRoles = roleMap[nd.name] || [];
					var roleLabel = item.role + (extraRoles.length ? ' (' + extraRoles.join(' · ') + ')' : '');
					var devWarns = warnMap[nd.name] || [];
					var roleCell = devWarns.length
						? E('div', { 'class': 'zpon-occ-badges' }, [
							E('span', {}, roleLabel)
						].concat(devWarns.map(function(w) { return api.pill('warn', w); })))
						: roleLabel;
					return E('tr', {}, [
						E('td', { 'class': 'zpon-mono' }, E('strong', {}, nd.name)),
						E('td', {}, roleCell),
						E('td', {}, api.pill(up ? 'ok' : 'muted', String(nd.operstate || 'down').toUpperCase())),
						E('td', {}, api.pill(nd.carrier === 1 ? 'ok' : 'warn', nd.carrier === 1 ? _('UP') : _('NO CARRIER'))),
						E('td', { 'class': 'zpon-mono' }, api.fmtNum(nd.rx_packets) + ' / ' + api.fmtBytes(nd.rx_bytes)),
						E('td', { 'class': 'zpon-mono' }, api.fmtNum(nd.tx_packets) + ' / ' + api.fmtBytes(nd.tx_bytes))
					]);
				}))
			])
		]) : E('div', { 'class': 'zpon-empty' }, _('No active PON network interfaces detected.'));

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('PON Network Interfaces & VLAN Offload')),
					E('div', { 'class': 'zpon-card-sub' }, _('Hardware NPU WAN offload automatically attaches to any %s.<VID> interface').format(baseName))
				])
			])
		].concat(diagBanners, [
			tableNode,
			E('div', { 'class': 'zpon-hint' },
				_('Tip: In Network → Interfaces, you can bind WAN (PPPoE/DHCP) to %s.<VLAN_ID> with any VLAN ID (1–4094), or swap WAN/LAN freely across Ethernet and PON ports with hardware flow offloading enabled.').format(baseName))
		]));
	},

	getPonBaseDev: function(st) {
		var ctx = this.bindContext || {};
		var nets = (st && st.netdevs) || {};
		return ctx.pon_dev || (nets.pon && nets.pon.name) || uci.get('pon', 'main', 'device') || 'pon';
	},

	getFlowOccupancies: function(flow, spec, st) {
		var ctx = this.bindContext || {};
		var ponDev = this.getPonBaseDev(st);
		var isMc = api.flagOn(flow.multicast);
		var badges = [];
		var wan = ctx.wan || {};

		if (!isMc && wan.exists && wan.auto && wan.device === spec.dev) {
			var protoText = String(wan.proto || 'dhcp').toUpperCase();
			badges.push({
				tone: 'ok',
				text: _('Bound WAN (%s)').format(protoText + getWanIpv6Suffix(wan))
			});
			var wanFwIssue = getWanFirewallIssue(ctx, ponDev);
			if (wanFwIssue) {
				badges.push({
					tone: 'warn',
					text: _('Missing Firewall WAN Zone')
				});
			}
		}

		findCustomL3ForDev(spec.dev, ctx).forEach(function(c) {
			badges.push({
				tone: 'info',
				text: _('Custom L3 (%s · %s)').format(c.name, String(c.proto || 'l3').toUpperCase())
			});
			if (ctx.ok && !c.firewall_zone) {
				badges.push({
					tone: 'warn',
					text: _('No Firewall Zone')
				});
			}
		});

		if (spec.vid !== null) {
			if (matchPonIptvVid(spec.vid, 'unicast', isMc, ponDev, ctx)) {
				badges.push({
					tone: 'accent',
					text: _('IPTV Service VLAN')
				});
			}
			if (matchPonIptvVid(spec.vid, 'multicast', isMc, ponDev, ctx)) {
				badges.push({
					tone: 'purple',
					text: _('IPTV Multicast VLAN')
				});
			}

			var mbrs = findManagedBridgesForVid(spec.vid, isMc, ctx);
			var seenBridges = {};
			mbrs.forEach(function(b) {
				seenBridges[b.bridge] = true;
				var modeShort = b.mode === 'tagged' ? 'Trunk' : _('Untagged');
				var portText = Array.isArray(b.lan_ports) && b.lan_ports.length ? b.lan_ports.join(',') : b.bridge;
				badges.push({
					tone: 'warn',
					text: _('D-13 Bridge (%s %s)').format(portText, modeShort)
				});
			});

			var l2Slots = (st && st.l2br && Array.isArray(st.l2br.slots)) ? st.l2br.slots : [];
			l2Slots.forEach(function(s) {
				if (seenBridges[s.bridge])
					return;
				if (s.pon_ifname === spec.dev || (isMc && s.mcast_ifname === spec.dev)) {
					seenBridges[s.bridge] = true;
					badges.push({
						tone: 'warn',
						text: _('D-13 Bridge (%s)').format(s.bridge || '-')
					});
				}
			});
		}

		return badges;
	},

	buildFlowsCard: function(st) {
		var self = this;
		var dp = st.datapath || {};
		var pond = st.pond || null;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(st);
		var iptvInstalled = !!(ctx.iptv ? ctx.iptv.installed : ctx.iptv_installed);
		var flows = Array.isArray(dp.candidates) ? dp.candidates : [];

		var derivedVids = [];
		flows.forEach(function(f) {
			var sp = resolveFlowSpec(f, baseDev);
			if (sp.vid !== null && derivedVids.indexOf(sp.vid) === -1)
				derivedVids.push(sp.vid);
		});
		var oltVlans = (pond && Array.isArray(pond.vlan_ids) && pond.vlan_ids.length)
			? pond.vlan_ids.join(', ')
			: (derivedVids.length ? derivedVids.join(', ') : '');

		var bodyNode = flows.length ? E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Type')),
						E('th', {}, _('Alloc-ID')),
						E('th', {}, _('GEM-ID')),
						E('th', {}, _('UNI VID')),
						E('th', {}, _('ANI VID')),
						E('th', {}, _('Action')),
						E('th', {}, _('P-Bit Mask')),
						E('th', {}, _('Encryption')),
						E('th', {}, _('Current Binding')),
						E('th', {}, _('Quick Bind / Actions'))
					])
				]),
				E('tbody', {}, flows.map(function(f) {
					var isMc = api.flagOn(f.multicast);
					var held = api.flagOn(f.held);
					var actStr = f.vlan_act_str ? String(f.vlan_act_str).toUpperCase() : 'PASS';
					var spec = resolveFlowSpec(f, baseDev);
					var dsaBlocked = isDsaReserved(spec.vid, ctx);
					var occ = self.getFlowOccupancies(f, spec, st);

					var actCell;
					if (actStr === 'TRANSLATE')
						actCell = pillWithTitle('warn', 'TRANSLATE', spec.hint);
					else if (actStr === 'PUSH_ANI')
						actCell = pillWithTitle('info', 'PUSH_ANI', spec.hint);
					else
						actCell = E('span', { 'class': 'zpon-mono' }, actStr);

					var occNode = occ.length
						? E('div', { 'class': 'zpon-occ-badges' }, occ.map(function(o) { return api.pill(o.tone, o.text); }))
						: E('span', { 'style': 'color:var(--zpon-text-muted);font-size:11.5px;' }, _('Unbound'));

					var btns = [];
					if (!isMc) {
						var wanBound = !!(ctx.wan && ctx.wan.exists && ctx.wan.auto && ctx.wan.device === spec.dev);
						btns.push(E('button', {
							'type': 'button',
							'class': 'zpon-btn zpon-btn-xs ' + (wanBound ? 'zpon-btn-soft-ok' : 'zpon-btn-primary'),
							'disabled': dsaBlocked ? 'disabled' : null,
							'title': dsaBlocked
								? _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
								: spec.hint,
							'click': function() { self.openWanBindModal(f, spec, flows); }
						}, wanBound ? _('Modify WAN') : _('Bind WAN')));

						if (!iptvInstalled) {
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': _('Package luci-app-zte-iptv is not installed.')
							}, _('Bind IPTV')));
						} else if (spec.barePon || dsaBlocked) {
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': spec.barePon
									? _('IPTV binding requires a tagged 802.1Q VLAN ID (1–4094); untagged bare PON cannot be used as an IPTV VLAN.')
									: _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
							}, _('Bind IPTV')));
						} else {
							var isIptvUc = matchPonIptvVid(spec.vid, 'unicast', false, baseDev, ctx);
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs ' + (isIptvUc ? 'zpon-btn-soft-blue' : ''),
								'click': function() { self.openIptvBindModal(f, spec, 'unicast', flows); }
							}, isIptvUc ? _('IPTV Service ✓') : _('Bind IPTV')));
						}

						if (spec.barePon || dsaBlocked) {
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': spec.barePon
									? _('D-13 optical L2 bridge requires a numerical VLAN ID (1–4094) to build %s.<VID>.').format(baseDev)
									: _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
							}, _('Bridge to LAN')));
						} else {
							var inBr = findManagedBridgesForVid(spec.vid, false, ctx).length > 0;
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs ' + (inBr ? 'zpon-btn-soft-ok' : ''),
								'click': function() { self.openBridgeBindModal(f, spec, flows); }
							}, inBr ? _('Configure Bridge') : _('Bridge to LAN')));
						}
					} else {
						if (!iptvInstalled) {
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': _('Package luci-app-zte-iptv is not installed.')
							}, _('Bind IPTV Multicast')));
						} else if (spec.vid === null || dsaBlocked) {
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': spec.vid === null
									? _('Multicast flow has no valid numerical ANI/UNI VLAN ID (1–4094).')
									: _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
							}, _('Bind IPTV Multicast')));
						} else {
							var isIptvMc = matchPonIptvVid(spec.vid, 'multicast', true, baseDev, ctx);
							btns.push(E('button', {
								'type': 'button',
								'class': 'zpon-btn zpon-btn-xs zpon-btn-soft-purple',
								'click': function() { self.openIptvBindModal(f, spec, 'multicast', flows); }
							}, isIptvMc ? _('Multicast VLAN %d ✓').format(spec.vid) : _('Bind IPTV Multicast')));
						}
					}

					var typePill = api.pill(isMc ? 'info' : 'ok', isMc ? _('Multicast') : _('Unicast'));
					var heldTitle = String((pond && pond.mcast_gem) || 'auto') === 'off'
						? _('Not handed to the kernel: Multicast GEM Ports is set to Off in the PON configuration. Binding an interface here does not admit it; set the option to Auto or On instead.')
						: _('Not handed to the kernel: no host interface receives this multicast flow. Bind it here, or set Multicast GEM Ports to On in the PON configuration.');

					return E('tr', {}, [
						E('td', {}, held ? E('div', { 'class': 'zpon-occ-badges' }, [
							typePill,
							pillWithTitle('warn', _('Held'), heldTitle)
						]) : typePill),
						E('td', { 'class': 'zpon-mono' }, isMc ? '-' : String(f.alloc_id)),
						E('td', { 'class': 'zpon-mono' }, String(f.gem_id) + ' (0x' + Number(f.gem_id || 0).toString(16) + ')'),
						E('td', { 'class': 'zpon-mono' }, formatVid(f.uni_vid !== undefined ? f.uni_vid : f.vlan_id)),
						E('td', { 'class': 'zpon-mono' }, E('strong', {}, formatVid(f.ani_vid !== undefined ? f.ani_vid : f.vlan_id))),
						E('td', {}, actCell),
						E('td', { 'class': 'zpon-mono' }, formatPbitMask(f.pbit_mask)),
						E('td', {}, api.pill(api.flagOn(f.aes_enable) ? 'ok' : 'muted', api.flagOn(f.aes_enable) ? _('AES-128') : _('Plain'))),
						E('td', {}, occNode),
						E('td', {}, E('div', { 'class': 'zpon-bind-cell' }, btns))
					]);
				}))
			])
		]) : E('div', { 'class': 'zpon-empty' }, _('Waiting for OLT OMCI/OAM provisioning to push GEM/VLAN flows...'));

		var diagBanners = this.buildFirewallDiagBanners(st, flows);

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Provisioned XGEM / T-CONT / VLAN Flows')),
					E('div', { 'class': 'zpon-card-sub' }, _('Active OLT-pushed datapath mappings (%d entries) · One-click WAN, IPTV & D-13 bridge binding').format(flows.length))
				]),
				oltVlans ? api.pill('info', _('OLT VLANs: %s').format(oltVlans)) : ''
			])
		].concat(diagBanners, [
			bodyNode,
			flows.length ? E('div', { 'class': 'zpon-hint' },
				_('VID Derivation Rule (420 Driver): PASS uses %s.<VID>; PUSH_ANI (e.g. multicast UNI=Untagged, ANI=1) uses %s.<ANI_VID>; TRANSLATE defaults to %s.<ANI_VID> for zero-rewrite hardware offload; dual-side Untagged binds bare %s for WAN.').format(baseDev, baseDev, baseDev, baseDev)
			) : ''
		]));
	},

	buildL2BridgeCard: function(st) {
		var self = this;
		var l2 = st.l2br || {};
		var ctx = this.bindContext || {};
		var managed = Array.isArray(ctx.managed_bridges) ? ctx.managed_bridges : [];
		var slots = Array.isArray(l2.slots) ? l2.slots : [];
		var armed = api.flagOn(l2.ppu_armed);

		if (!managed.length && !slots.length && !armed)
			return '';

		var slotMap = {};
		slots.forEach(function(s) {
			if (s && s.bridge)
				slotMap[s.bridge] = s;
		});

		var mergedRows = [];
		var seen = {};
		managed.forEach(function(m) {
			seen[m.bridge] = true;
			mergedRows.push({ managed: m, slot: slotMap[m.bridge] || null });
		});
		slots.forEach(function(s) {
			if (s && s.bridge && !seen[s.bridge]) {
				seen[s.bridge] = true;
				mergedRows.push({ managed: null, slot: s });
			}
		});

		var fdbBadge = _('HW FDB: %d / %d').format(
			Number(l2.fdb_hw_programmed || 0),
			Number(l2.fdb_cache_used || 0)
		);
		var brLanList = Array.isArray(ctx.br_lan_ports) && ctx.br_lan_ports.length
			? ctx.br_lan_ports.join(', ')
			: '-';

		var bodyNode = mergedRows.length ? E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Bridge')),
						E('th', {}, _('PON Port')),
						E('th', {}, _('LAN Trunk / Ports')),
						E('th', {}, _('UNI → ANI VLAN')),
						E('th', {}, _('GEM / USCH QID')),
						E('th', {}, _('HW FDB')),
						E('th', {}, _('HW GEM RX / TX')),
						E('th', {}, _('Actions'))
					])
				]),
				E('tbody', {}, mergedRows.map(function(row) {
					var m = row.managed;
					var s = row.slot;
					var brName = (m && m.bridge) || (s && s.bridge) || '-';

					var ponLabel = (s && s.pon_ifname) || (m && m.pon_dev) || '-';
					var mcDev = (s && s.mcast_ifname) || (m && m.mcast_dev) || '';
					if (mcDev)
						ponLabel += ' + ' + mcDev;

					var lanLabel = '-';
					if (m && Array.isArray(m.lan_ifnames) && m.lan_ifnames.length) {
						lanLabel = m.lan_ifnames.join(', ') + (m.mode === 'tagged' ? ' (Trunk)' : ' (' + _('Untagged') + ')');
					} else if (s && s.lan_ports) {
						lanLabel = s.lan_ports;
					}

					var vlanLabel;
					if (s) {
						var uniStr = s.uni_vid ? String(s.uni_vid) : 'Untagged';
						var actUpper = String(s.vlan_act || 'pass').toUpperCase();
						vlanLabel = uniStr + ' → ' + String(s.wire_vid || '-') +
							' (' + actUpper + ', P' + Number(s.pon_pcp || 0) + ')';
					} else if (m) {
						vlanLabel = (m.mode === 'tagged' ? ('VID ' + m.lan_vid) : 'Untagged') + ' → ' + String(m.vid);
					} else {
						vlanLabel = '-';
					}

					var gemLabel = s ? (String(s.gem_id || 0) + ' / Q' + String(s.usch_qid || 0)) : _('Pending O5 / Traffic');
					var fdbCell = s ? (String(s.fdb_hw_active || 0) + ' / ' + String(s.fdb_learned || 0)) : '0 / 0';
					var hwCnt = s
						? ((Number(s.tx_mon_slot) >= 0 || Number(s.rx_mon_slot) >= 0)
							? (api.fmtNum(s.drsmt_rx_pkts) + ' (' + api.fmtBytes(s.drsmt_rx_bytes) + ') / ' +
							   api.fmtNum(s.ugem_tx_pkts) + ' (' + api.fmtBytes(s.ugem_tx_bytes) + ')')
							: (api.fmtNum(l2.pon_sta_rx_pkts) + ' / ' + api.fmtNum(l2.pon_sta_tx_pkts)))
						: '-';

					var fallbackVid = (!m && /^br-pon-[1-9]\d*$/.test(brName))
						? Number(brName.replace(/^br-pon-/, ''))
						: NaN;
					var canUnbind = !!(m ? isValidVidNum(m.vid) : isValidVidNum(fallbackVid));
					var actBtn = canUnbind ? E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-xs zpon-btn-danger',
						'click': function() { self.openUnbindBridgeModal(m || { bridge: brName, vid: fallbackVid }); }
					}, _('Unbind & Restore')) : E('span', { 'style': 'color:var(--zpon-text-muted);font-size:11.5px;' }, _('External'));

					return E('tr', {}, [
						E('td', { 'class': 'zpon-mono' }, E('strong', {}, brName)),
						E('td', { 'class': 'zpon-mono' }, ponLabel),
						E('td', { 'class': 'zpon-mono' }, lanLabel),
						E('td', { 'class': 'zpon-mono' }, vlanLabel),
						E('td', { 'class': 'zpon-mono' }, gemLabel),
						E('td', { 'class': 'zpon-mono' }, fdbCell),
						E('td', { 'class': 'zpon-mono' }, hwCnt),
						E('td', {}, actBtn)
					]);
				}))
			])
		]) : E('div', { 'class': 'zpon-empty' }, _('No pure-L2 optical bridge active.'));

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Optical L2 Bridge Hardware Offload (D-13)')),
					E('div', { 'class': 'zpon-card-sub' }, _('Zero-CPU PPU wire-speed bridging for PPPoE, IPv4, IPv6, IPTV & VLAN trunks · br-lan management ports: %s').format(brLanList))
				]),
				E('div', { 'class': 'zpon-hero-meta' }, [
					api.pill(armed ? 'ok' : 'warn', armed ? _('PPU Armed') : _('Standby')),
					api.pill('info', fdbBadge)
				])
			]),
			bodyNode
		]);
	},

	detectMulticastVids: function(flows, baseDev, ctx) {
		var list = [];
		(flows || []).forEach(function(c) {
			if (!api.flagOn(c.multicast))
				return;
			var sp = resolveFlowSpec(c, baseDev);
			if (sp.vid !== null && isValidVidNum(sp.vid) && !isDsaReserved(sp.vid, ctx)) {
				var v = Number(sp.vid);
				if (list.indexOf(v) === -1)
					list.push(v);
			}
		});
		return list;
	},

	detectMulticastVid: function(flows, baseDev, ctx, excludeVid) {
		var list = this.detectMulticastVids(flows, baseDev, ctx);
		for (var i = 0; i < list.length; i++) {
			if (excludeVid === undefined || excludeVid === null || Number(list[i]) !== Number(excludeVid))
				return list[i];
		}
		return null;
	},

	openWanBindModal: function(flow, spec, flows) {
		var self = this;
		if (self.busy)
			return;
		var submitting = false;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(this.statusData || {});
		var wan = ctx.wan || {};
		var iptv = ctx.iptv || {};
		var dsaBlocked = isDsaReserved(spec.vid, ctx);

		var conflictBridges = [];
		(ctx.managed_bridges || []).forEach(function(b) {
			if ((spec.vid !== null && Number(b.vid) === Number(spec.vid)) ||
			    (Array.isArray(b.ports) && b.ports.indexOf(spec.dev) !== -1)) {
				conflictBridges.push(b.bridge);
			}
		});
		var activeIptvDevs = Array.isArray(iptv.active_pon_devs) ? iptv.active_pon_devs : [];
		var iptvWan = String(iptv.wan_dev || '');
		var iptvWanOnPon = (!iptvWan || iptvWan === baseDev || iptvWan.indexOf(baseDev + '.') === 0);
		var conflictIptv = (activeIptvDevs.indexOf(spec.dev) !== -1) ||
			!!(spec.vid !== null && iptv.enabled && iptvWanOnPon &&
				(String(iptv.vlan_id || '') === String(spec.vid) || String(iptv.mcast_vlan || '') === String(spec.vid)));
		var hasConflict = conflictBridges.length > 0 || conflictIptv;
		var customL3Conflicts = findCustomL3ForDev(spec.dev, ctx);
		var hasCustomL3Conflict = customL3Conflicts.length > 0;

		var wanIpv6 = String(wan.ipv6 || '').trim();
		var isDynamicWan6 = !!(wan.exists && wan.proto === 'pppoe' && !wan.wan6_bound && (!wanIpv6 || wanIpv6 === 'auto'));
		var initPppoeIpv6 = isDynamicWan6
			? 'auto'
			: ((wan.wan6_bound || !wan.exists || (wan.proto === 'pppoe' && wanIpv6 === '1')) ? 'wan6' : 'off');
		var initDhcpWan6 = wan.exists ? (!!wan.wan6_bound || isDynamicWan6) : true;

		var draft = {
			proto: (wan.proto === 'dhcp' || wan.proto === 'pppoe') ? wan.proto : 'pppoe',
			username: wan.username || '',
			password: '',
			pppoeIpv6Mode: initPppoeIpv6,
			bindWan6Dhcp: initDhcpWan6,
			detachConflict: false
		};

		function getBindWan6Param() {
			if (draft.proto === 'pppoe') {
				if (draft.pppoeIpv6Mode === 'auto')
					return 'auto';
				return draft.pppoeIpv6Mode === 'wan6' ? '1' : '0';
			}
			return draft.bindWan6Dhcp ? '1' : '0';
		}

		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var cliBox = E('pre', { 'class': 'zpon-cli-preview' });
		var detachChk = null;
		var userInp = E('input', {
			'class': 'zpon-form-input',
			'type': 'text',
			'placeholder': _('e.g. 0755xxxxxxxx@163.gd'),
			'value': draft.username,
			'input': function(ev) {
				if (submitting)
					return;
				draft.username = ev.target.value.trim();
				evaluateState();
			}
		});
		var passInp = E('input', {
			'class': 'zpon-form-input',
			'type': 'password',
			'placeholder': wan.has_password
				? _('Leave blank to keep existing password')
				: _('Enter PPPoE password'),
			'input': function(ev) {
				if (submitting)
					return;
				draft.password = ev.target.value;
				evaluateState();
			}
		});
		var pppoeGroup = E('div', {
			'class': 'zpon-form-grid',
			'style': draft.proto === 'pppoe' ? '' : 'display:none;'
		}, [
			E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('PPPoE Username')),
				E('div', { 'class': 'zpon-form-field' }, [userInp])
			]),
			E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('PPPoE Password')),
				E('div', { 'class': 'zpon-form-field' }, [
					passInp,
					wan.has_password ? E('div', { 'class': 'zpon-form-help' },
						_('An existing PPPoE password is saved in network.wan; leave blank to preserve it.')) : ''
				])
			])
		]);

		var protoSel = E('select', {
			'class': 'zpon-form-select',
			'change': function(ev) {
				if (submitting)
					return;
				draft.proto = ev.target.value;
				evaluateState();
			}
		}, [
			E('option', { 'value': 'pppoe', 'selected': draft.proto === 'pppoe' ? 'selected' : null },
				_('PPPoE Dial-up (Hardware Offloaded Router Mode)')),
			E('option', { 'value': 'dhcp', 'selected': draft.proto === 'dhcp' ? 'selected' : null },
				_('DHCP / IPoE Automatic Address'))
		]);

		var pppoeIpv6Sel = E('select', {
			'class': 'zpon-form-select',
			'change': function(ev) {
				if (submitting)
					return;
				draft.pppoeIpv6Mode = ev.target.value;
				evaluateState();
			}
		}, [
			E('option', { 'value': 'wan6', 'selected': draft.pppoeIpv6Mode === 'wan6' ? 'selected' : null },
				_('Bind static wan6 (wan.ipv6=1)')),
			E('option', { 'value': 'auto', 'selected': draft.pppoeIpv6Mode === 'auto' ? 'selected' : null },
				_('PPPoE automatic IPv6 (dynamic wan_6)')),
			E('option', { 'value': 'off', 'selected': draft.pppoeIpv6Mode === 'off' ? 'selected' : null },
				_('Disable IPv6 (wan.ipv6=0)'))
		]);

		var wan6Chk = E('input', {
			'type': 'checkbox',
			'checked': draft.bindWan6Dhcp ? 'checked' : null,
			'change': function(ev) {
				if (submitting)
					return;
				draft.bindWan6Dhcp = !!ev.target.checked;
				evaluateState();
			}
		});
		var dhcpWan6Wrap = E('label', { 'class': 'zpon-check-label' }, [
			wan6Chk,
			E('span', {}, _('Bind wan6 (DHCPv6 client on @wan)'))
		]);
		var ipv6HelpNode = E('div', { 'class': 'zpon-form-help' });

		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn',
			'click': function() {
				if (submitting)
					return;
				ui.hideModal();
			}
		}, _('Cancel'));

		var submitBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn zpon-btn-primary',
			'disabled': (dsaBlocked || hasCustomL3Conflict) ? 'disabled' : null,
			'click': function() {
				if (submitting || self.busy || hasCustomL3Conflict)
					return;
				errBox.style.display = 'none';
				if (hasConflict && !draft.detachConflict) {
					errBox.textContent = _('Conflict protection: %s is currently occupied. Check automatic unbind above before saving.').format(spec.dev);
					errBox.style.display = '';
					return;
				}
				if (draft.proto === 'pppoe' && !draft.username) {
					errBox.textContent = _('Please enter the PPPoE username.');
					errBox.style.display = '';
					return;
				}
				if (draft.proto === 'pppoe' && !draft.password && !wan.has_password) {
					errBox.textContent = _('Please enter the PPPoE password.');
					errBox.style.display = '';
					return;
				}

				submitting = true;
				self.busy = true;
				self.refreshSeq++;
				submitBtn.textContent = _('Applying...');
				evaluateState();

				api.bindWan({
					dev: spec.dev,
					vid: spec.vid !== null ? spec.vid : 0,
					proto: draft.proto,
					username: draft.proto === 'pppoe' ? draft.username : '',
					password: draft.proto === 'pppoe' ? draft.password : '',
					bind_wan6: getBindWan6Param(),
					detach_conflict: draft.detachConflict ? 1 : 0
				}).then(function(res) {
					submitting = false;
					self.busy = false;
					ui.hideModal();
					var msg = _('WAN (%s) bound to %s and reloaded.').format(draft.proto.toUpperCase(), spec.dev);
					if (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
						msg += ' ' + _('Restored ports to br-lan: %s.').format(res.restored_ports.join(', '));
					api.notify('info', msg);
					return self.refreshView();
				}).catch(function(err) {
					submitting = false;
					self.busy = false;
					submitBtn.textContent = _('Save & Reload WAN');
					evaluateState();
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Save & Reload WAN'));

		var conflictBanner = '';
		if (dsaBlocked) {
			conflictBanner = E('div', { 'class': 'zpon-modal-banner is-err' }, [
				E('strong', {}, _('Hardware Reserved S-VLAN Blocked:')),
				E('span', {}, _('VLAN %d belongs to internal switch reserved channels (%s) and cannot be bound as WAN.').format(
					spec.vid, (ctx.dsa_reserved_vids || []).join(', ')))
			]);
		} else if (hasConflict) {
			var parts = [];
			if (conflictBridges.length)
				parts.push(_('L2 Bridge (%s)').format(conflictBridges.join(', ')));
			if (conflictIptv)
				parts.push(_('IPTV Service'));
			detachChk = E('input', {
				'type': 'checkbox',
				'change': function(ev) {
					if (submitting)
						return;
					draft.detachConflict = !!ev.target.checked;
					evaluateState();
				}
			});
			conflictBanner = E('div', { 'class': 'zpon-modal-banner is-warn' }, [
				E('strong', {}, _('L2 / IPTV Binding Conflict Detected:')),
				E('span', {}, _('Interface %s is currently occupied by %s. L2 bridges and L3 WAN cannot share the same VLAN subinterface.').format(
					spec.dev, parts.join(' + '))),
				E('label', { 'class': 'zpon-check-label', 'style': 'margin-top:4px;font-weight:600;' }, [
					detachChk,
					E('span', {}, _('Automatically unbind conflicting bridge / disable conflicting IPTV before binding WAN'))
				])
			]);
		}

		var customL3Banner = hasCustomL3Conflict ? E('div', { 'class': 'zpon-modal-banner is-err' }, [
			E('strong', {}, _('Custom L3 Interface Conflict:')),
			E('span', {}, _('Interface %s is currently occupied by custom L3 interface(s): %s. Remove or reassign them in Network → Interfaces before binding WAN.').format(
				spec.dev, formatCustomL3List(customL3Conflicts))),
			E('div', { 'class': 'zpon-banner-actions' }, [
				E('a', {
					'class': 'zpon-btn zpon-btn-xs',
					'href': L.url('admin/network/network')
				}, _('Open Network Interfaces'))
			])
		]) : '';

		var translateBanner = spec.isTranslate ? E('div', { 'class': 'zpon-modal-banner is-warn' }, [
			E('strong', {}, _('OLT VLAN Translation: UNI %d ↔ ANI %d').format(spec.uniVid, spec.aniVid)),
			E('span', {}, _('Defaults to ANI VID (%s) so packets hit the 420 driver zero-rewrite hardware offload path.').format(spec.dev))
		]) : '';

		function updatePreview() {
			var lines = [
				'zte-pon-mgr bind-wan',
				'  dev=' + spec.dev + ' proto=' + draft.proto + ' bind_wan6=' + getBindWan6Param()
			];
			if (draft.proto === 'pppoe') {
				var pwDisp = draft.password ? '********' : (wan.has_password ? _('<keep existing>') : _('<required>'));
				lines.push('  username=' + (draft.username || _('<required>')) + ' password=' + pwDisp);
			}
			if (hasConflict)
				lines.push('  detach_conflict=' + (draft.detachConflict ? 1 : 0));
			cliBox.textContent = lines.join(' \\\n');
		}

		function evaluateState() {
			var isPppoe = draft.proto === 'pppoe';
			pppoeGroup.style.display = isPppoe ? '' : 'none';
			pppoeIpv6Sel.style.display = isPppoe ? '' : 'none';
			dhcpWan6Wrap.style.display = isPppoe ? 'none' : '';
			if (isPppoe) {
				if (draft.pppoeIpv6Mode === 'wan6') {
					ipv6HelpNode.textContent = _('Binding static wan6 under PPPoE sets network.wan.ipv6=\'1\' to negotiate IPv6CP without spawning a duplicate dynamic wan_6 (odhcp6c) client, while preserving custom firewall rules, mwan3, Prism, and NPU-SQM.');
				} else if (draft.pppoeIpv6Mode === 'auto') {
					ipv6HelpNode.textContent = _('Sets network.wan.ipv6=\'auto\' and disables static wan6 (if bound to WAN) so netifd manages IPv6 solely via dynamic wan_6 without duplicate DHCPv6 clients.');
				} else {
					ipv6HelpNode.textContent = _('Sets network.wan.ipv6=\'0\' and disables static wan6 (if bound to WAN) to run WAN as IPv4-only.');
				}
			} else {
				ipv6HelpNode.textContent = _('Lossless update: removes stale network.wan.ipv6 and updates network.wan / wan6 while preserving custom firewall rules, mwan3, Prism, and NPU-SQM.');
			}
			updatePreview();
			protoSel.disabled = submitting;
			userInp.disabled = submitting;
			passInp.disabled = submitting;
			pppoeIpv6Sel.disabled = submitting;
			wan6Chk.disabled = submitting;
			if (detachChk)
				detachChk.disabled = submitting;
			cancelBtn.disabled = submitting;
			submitBtn.disabled = submitting || dsaBlocked || hasCustomL3Conflict;
		}
		evaluateState();

		ui.showModal(_('Quick Bind WAN Interface'), [
			E('div', { 'class': 'zpon-modal-body' }, [
				E('div', { 'class': 'zpon-modal-sub' },
					_('Based on OLT flow GEM %s · Background 5s polling will not interrupt this dialog').format(String(flow.gem_id))),
				E('div', { 'class': 'zpon-modal-banner is-info' }, [
					E('div', {}, [
						E('strong', {}, _('Derived Device: %s').format(spec.dev)),
						' ',
						api.pill('info', spec.ruleTag)
					]),
					E('span', {}, spec.hint)
				]),
				translateBanner,
				customL3Banner,
				conflictBanner,
				errBox,
				E('div', { 'class': 'zpon-form-grid' }, [
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('Target PON Device')),
						E('div', { 'class': 'zpon-form-field' }, [
							E('input', { 'class': 'zpon-form-input', 'type': 'text', 'readonly': 'readonly', 'value': spec.dev })
						])
					]),
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('Protocol (proto)')),
						E('div', { 'class': 'zpon-form-field' }, [protoSel])
					]),
					pppoeGroup,
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('IPv6 Companion')),
						E('div', { 'class': 'zpon-form-field' }, [
							pppoeIpv6Sel,
							dhcpWan6Wrap,
							ipv6HelpNode
						])
					])
				]),
				E('div', {}, [
					E('div', { 'class': 'zpon-form-help', 'style': 'margin-bottom:4px;font-weight:600;' },
						_('Controlled Backend Action Preview:')),
					cliBox
				]),
				E('div', { 'class': 'zpon-modal-foot' }, [
					E('span', { 'class': 'zpon-form-help' }, _('Executes ubus call network reload after commit')),
					E('div', { 'class': 'zpon-modal-foot-right button-row right' }, [
						cancelBtn,
						submitBtn
					])
				])
			])
		], 'cbi-modal', 'zpon-modal');
	},

	openIptvBindModal: function(flow, spec, role, flows) {
		var self = this;
		if (self.busy)
			return;
		var submitting = false;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(this.statusData || {});
		var iptv = ctx.iptv || {};
		var wan = ctx.wan || {};
		var dsaBlocked = isDsaReserved(spec.vid, ctx);
		var curUcastStr = (iptv.vlan_id !== null && iptv.vlan_id !== undefined) ? String(iptv.vlan_id).trim() : '';
		var curMcastStr = (iptv.mcast_vlan !== null && iptv.mcast_vlan !== undefined) ? String(iptv.mcast_vlan).trim() : '';
		var detectedMcVid = (role === 'unicast') ? this.detectMulticastVid(flows, baseDev, ctx, spec.vid) : null;

		var draftMcast = '';
		if (role === 'unicast') {
			if (curMcastStr !== '')
				draftMcast = curMcastStr;
			else if (detectedMcVid !== null)
				draftMcast = String(detectedMcVid);
		}

		var conflictWan = !!(wan.exists && wan.auto && wan.device === spec.dev);
		var conflictBr = findManagedBridgesForVid(spec.vid, true, ctx);

		var valBanner = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var customL3Banner = E('div', { 'class': 'zpon-modal-banner is-warn', 'style': 'display:none;' });
		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var cliBox = E('pre', { 'class': 'zpon-cli-preview' });
		var targetInp = E('input', { 'class': 'zpon-form-input', 'type': 'text', 'readonly': 'readonly' });
		var mcastInp = null;
		var useDetectedBtn = null;
		var clearMcastBtn = null;

		if (role === 'unicast') {
			mcastInp = E('input', {
				'class': 'zpon-form-input',
				'type': 'number',
				'min': '1',
				'max': '4094',
				'style': 'max-width:180px;',
				'placeholder': _('Optional multicast VLAN ID (leave blank to clear)'),
				'value': draftMcast,
				'input': function(ev) {
					if (submitting)
						return;
					draftMcast = ev.target.value.trim();
					evaluateState();
				}
			});
			if (detectedMcVid !== null) {
				useDetectedBtn = E('button', {
					'class': 'zpon-btn zpon-btn-xs',
					'type': 'button',
					'click': function() {
						if (submitting)
							return;
						draftMcast = String(detectedMcVid);
						mcastInp.value = draftMcast;
						evaluateState();
					}
				}, _('Use OLT Multicast (%d)').format(detectedMcVid));
			}
			clearMcastBtn = E('button', {
				'class': 'zpon-btn zpon-btn-xs',
				'type': 'button',
				'click': function() {
					if (submitting)
						return;
					draftMcast = '';
					mcastInp.value = '';
					evaluateState();
				}
			}, _('Clear'));
		}

		function computeValidation() {
			if (!isValidVidNum(spec.vid))
				return _('IPTV binding requires a valid VLAN ID between 1 and 4094.');
			if (dsaBlocked)
				return _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(
					spec.vid, (ctx.dsa_reserved_vids || []).join(', '));
			if (role === 'multicast') {
				if (curUcastStr !== '' && Number(curUcastStr) === Number(spec.vid)) {
					return _('Multicast VLAN (%d) cannot be the same as the current IPTV service VLAN (%s). Please bind IPTV Service VLAN to another VLAN first.').format(
						spec.vid, curUcastStr);
				}
				return '';
			}
			if (draftMcast !== '') {
				if (!/^[1-9]\d*$/.test(draftMcast) || !isValidVidNum(Number(draftMcast)))
					return _('Companion multicast VLAN ID must be an integer between 1 and 4094, or left blank to clear.');
				var mcNum = Number(draftMcast);
				if (isDsaReserved(mcNum, ctx))
					return _('Multicast VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(
						mcNum, (ctx.dsa_reserved_vids || []).join(', '));
				if (mcNum === Number(spec.vid))
					return _('Multicast VLAN (%d) cannot be the same as the IPTV service VLAN (%d).').format(
						mcNum, spec.vid);
			}
			return '';
		}

		var formContainer = E('div', { 'class': 'zpon-form-grid' }, [
			E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('Target UCI Fields')),
				E('div', { 'class': 'zpon-form-field' }, [targetInp])
			]),
			(role === 'unicast') ? E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('Companion Multicast')),
				E('div', { 'class': 'zpon-form-field' }, [
					E('div', { 'style': 'display:flex;gap:6px;align-items:center;flex-wrap:wrap;' }, [
						mcastInp,
						useDetectedBtn || '',
						clearMcastBtn
					]),
					E('div', { 'class': 'zpon-form-help' },
						detectedMcVid !== null
							? _('Optional 802.1Q multicast VLAN (mcast_vlan, 1–4094; detected OLT multicast VLAN %d). Leave blank to clear.').format(detectedMcVid)
							: _('Optional 802.1Q multicast VLAN (mcast_vlan, 1–4094). Leave blank to clear or disable.'))
				])
			]) : '',
			E('div', {}, [
				E('div', { 'class': 'zpon-form-help', 'style': 'margin-bottom:4px;font-weight:600;' },
					_('Controlled Backend Action Preview:')),
				cliBox
			])
		]);

		var successContainer = E('div', { 'style': 'display:none;flex-direction:column;gap:12px;' });
		var footContainer = E('div', { 'class': 'zpon-modal-foot' });

		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn',
			'click': function() {
				if (submitting)
					return;
				ui.hideModal();
			}
		}, _('Cancel'));

		function getCustomL3Conflicts() {
			var devs = [spec.dev];
			if (role === 'unicast' && draftMcast !== '' && /^[1-9]\d*$/.test(draftMcast) && isValidVidNum(Number(draftMcast))) {
				var mcDev = baseDev + '.' + Number(draftMcast);
				if (devs.indexOf(mcDev) === -1)
					devs.push(mcDev);
			}
			var out = [];
			devs.forEach(function(d) {
				var found = findCustomL3ForDev(d, ctx);
				if (found.length)
					out.push({ dev: d, ifaces: found });
			});
			return out;
		}

		var submitBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn zpon-btn-primary',
			'click': function() {
				if (submitting || self.busy)
					return;
				var valErr = computeValidation();
				var c3 = getCustomL3Conflicts();
				errBox.style.display = 'none';
				if (valErr) {
					errBox.textContent = valErr;
					errBox.style.display = '';
					return;
				}
				if (iptv.enabled && c3.length) {
					errBox.textContent = _('IPTV Service is currently enabled and cannot use %s while occupied by custom L3 interface(s): %s.').format(
						c3[0].dev, formatCustomL3List(c3[0].ifaces));
					errBox.style.display = '';
					return;
				}

				submitting = true;
				self.busy = true;
				self.refreshSeq++;
				submitBtn.textContent = _('Saving...');
				evaluateState();

				var payload = {
					role: role,
					wan_dev: baseDev,
					vid: spec.vid
				};
				if (role === 'multicast') {
					payload.mcast_vid = spec.vid;
				} else {
					payload.set_mcast = '1';
					payload.mcast_vid = draftMcast !== '' ? Number(draftMcast) : '';
				}

				api.bindIptv(payload).then(function(res) {
					submitting = false;
					self.busy = false;
					self.refreshView();

					formContainer.style.display = 'none';
					valBanner.style.display = 'none';
					customL3Banner.style.display = 'none';
					successContainer.style.display = 'flex';
					var summaryParts = ["wan_dev='" + (res.wan_dev || baseDev) + "'"];
					if (res.vlan_id)
						summaryParts.push("vlan_id='" + res.vlan_id + "'");
					if (res.mcast_vlan)
						summaryParts.push("mcast_vlan='" + res.mcast_vlan + "'");

					dom.content(successContainer, [
						E('div', { 'class': 'zpon-modal-banner is-ok' }, [
							E('strong', {}, _('Parameters written to /etc/config/zte_iptv')),
							E('span', {}, _('Current prefilled config: %s').format(summaryParts.join(', ')))
						]),
						E('div', { 'class': 'zpon-form-help' },
							_('Next step: open Network → ZTE IPTV to choose the topology mode, configure Option 60 / DHCP authentication if required, and click Save & Apply.'))
					]);

					dom.content(footContainer, [
						E('span', { 'class': 'zpon-form-help' }, L.url('admin/network/zte-iptv')),
						E('div', { 'class': 'zpon-modal-foot-right button-row right' }, [
							E('button', { 'type': 'button', 'class': 'btn zpon-btn', 'click': ui.hideModal }, _('Stay on Current Page')),
							E('button', {
								'type': 'button',
								'class': 'btn zpon-btn zpon-btn-primary',
								'click': function() {
									ui.hideModal();
									window.location.href = L.url('admin/network/zte-iptv');
								}
							}, _('Open ZTE IPTV Settings →'))
						])
					]);
				}).catch(function(err) {
					submitting = false;
					self.busy = false;
					submitBtn.textContent = _('Write IPTV Config');
					evaluateState();
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Write IPTV Config'));

		function evaluateState() {
			var valErr = computeValidation();
			var c3 = getCustomL3Conflicts();
			var hardC3Block = !!(iptv.enabled && c3.length);
			if (valErr) {
				valBanner.textContent = valErr;
				valBanner.style.display = '';
			} else {
				valBanner.style.display = 'none';
			}

			if (c3.length) {
				var c3Summary = c3.map(function(item) {
					return item.dev + ' → ' + formatCustomL3List(item.ifaces);
				}).join('; ');
				customL3Banner.className = 'zpon-modal-banner ' + (hardC3Block ? 'is-err' : 'is-warn');
				dom.content(customL3Banner, [
					E('strong', {}, _('Custom L3 Interface Conflict:')),
					E('span', {}, hardC3Block
						? _('IPTV Service is currently enabled and %s is occupied by custom L3 interface(s). Remove or reassign them in Network → Interfaces before saving.').format(c3Summary)
						: _('Subinterface(s) %s are currently occupied by custom L3 interface(s). Pre-filling UCI parameters will not drop traffic now, but resolve conflicts in Network → Interfaces before enabling IPTV.').format(c3Summary)),
					E('div', { 'class': 'zpon-banner-actions' }, [
						E('a', {
							'class': 'zpon-btn zpon-btn-xs',
							'href': L.url('admin/network/network')
						}, _('Open Network Interfaces'))
					])
				]);
				customL3Banner.style.display = '';
			} else {
				customL3Banner.style.display = 'none';
			}

			if (role === 'multicast') {
				targetInp.value = "zte_iptv.main.wan_dev='" + baseDev + "' + mcast_vlan='" + spec.vid + "'";
				cliBox.textContent = 'zte-pon-mgr bind-iptv \\\n  role=multicast wan_dev=' + baseDev + ' mcast_vid=' + spec.vid;
			} else {
				targetInp.value = "zte_iptv.main.wan_dev='" + baseDev + "' + vlan_id='" + spec.vid + "'" +
					(draftMcast !== '' ? (" + mcast_vlan='" + draftMcast + "'") : " + mcast_vlan=''");
				cliBox.textContent = 'zte-pon-mgr bind-iptv \\\n  role=unicast wan_dev=' + baseDev + ' vid=' + spec.vid +
					' set_mcast=1' + (draftMcast !== '' ? (' mcast_vid=' + draftMcast) : ' mcast_vid=""');
			}

			if (mcastInp)
				mcastInp.disabled = submitting;
			if (useDetectedBtn)
				useDetectedBtn.disabled = submitting || draftMcast === String(detectedMcVid);
			if (clearMcastBtn)
				clearMcastBtn.disabled = submitting || draftMcast === '';
			cancelBtn.disabled = submitting;
			submitBtn.disabled = submitting || !!valErr || hardC3Block;
		}

		dom.content(footContainer, [
			E('span', { 'class': 'zpon-form-help' }, _('Pre-fills UCI parameters without disrupting active links')),
			E('div', { 'class': 'zpon-modal-foot-right button-row right' }, [
				cancelBtn,
				submitBtn
			])
		]);
		evaluateState();

		var warnBanner = '';
		if (conflictWan || conflictBr.length) {
			var holder = conflictWan ? _('primary WAN') : conflictBr.map(function(b) { return b.bridge; }).join(', ');
			warnBanner = E('div', { 'class': 'zpon-modal-banner is-warn' }, [
				E('strong', {}, _('Occupancy Notice:')),
				E('span', {}, _('%s is currently used by %s. Pre-filling UCI parameters will not drop traffic now, but please resolve conflicts before enabling IPTV.').format(spec.dev, holder))
			]);
		}

		var translateBanner = spec.isTranslate ? E('div', { 'class': 'zpon-modal-banner is-warn' }, [
			E('strong', {}, _('OLT VLAN Translation: UNI %d ↔ ANI %d').format(spec.uniVid, spec.aniVid)),
			E('span', {}, _('Uses ANI VID %d so zte-iptv-ctl binds %s.%d on the zero-rewrite path.').format(spec.vid, baseDev, spec.vid))
		]) : '';

		ui.showModal(
			role === 'multicast' ? _('Bind IPTV Multicast VLAN') : _('Bind IPTV Service VLAN'),
			[
				E('div', { 'class': 'zpon-modal-body' }, [
					E('div', { 'class': 'zpon-modal-sub' },
						_('One-click parameter handoff to luci-app-zte-iptv without duplicating DHCP Option 60 forms')),
					E('div', { 'class': 'zpon-modal-banner is-info' }, [
						E('div', {}, [
							E('strong', {}, _('Extracted Numerical VID: %d').format(spec.vid)),
							' ',
							api.pill('purple', spec.ruleTag)
						]),
						E('span', {}, spec.hint)
					]),
					translateBanner,
					warnBanner,
					customL3Banner,
					valBanner,
					errBox,
					formContainer,
					successContainer,
					footContainer
				])
			],
			'cbi-modal', 'zpon-modal'
		);
	},

	openBridgeBindModal: function(flow, spec, flows) {
		var self = this;
		if (self.busy)
			return;
		var submitting = false;
		var ctx = this.bindContext || {};
		var stData = this.statusData || {};
		var baseDev = this.getPonBaseDev(stData);
		var maxBridges = Number(ctx.max_l2_bridges || 4);
		var primaryVidOk = isValidVidNum(spec.vid);
		var dsaBlocked = isDsaReserved(spec.vid, ctx);
		var targetBrName = 'br-pon-' + spec.vid;
		var managedList = Array.isArray(ctx.managed_bridges) ? ctx.managed_bridges : [];
		var l2Slots = (stData.l2br && Array.isArray(stData.l2br.slots)) ? stData.l2br.slots : [];
		var managedNames = {};
		var existingBr = null;
		managedList.forEach(function(b) {
			if (b && b.bridge)
				managedNames[b.bridge] = true;
			if (Number(b.vid) === Number(spec.vid))
				existingBr = b;
		});

		var unmanagedBridges = [];
		l2Slots.forEach(function(s) {
			if (!s || !s.bridge || managedNames[s.bridge] || s.bridge === targetBrName)
				return;
			if (unmanagedBridges.indexOf(s.bridge) === -1)
				unmanagedBridges.push(s.bridge);
		});
		if (ctx.iptv && ctx.iptv.mode === 'ipoe_bridge' &&
		    Array.isArray(ctx.iptv.active_pon_devs) && ctx.iptv.active_pon_devs.length > 0 &&
		    !managedNames['br-iptv'] && unmanagedBridges.indexOf('br-iptv') === -1) {
			unmanagedBridges.push('br-iptv');
		}

		function findBridgeUsingPonVid(targetVid, allowSelfPrimary) {
			if (!isValidVidNum(targetVid))
				return null;
			var num = Number(targetVid);
			var devName = baseDev + '.' + num;
			for (var i = 0; i < managedList.length; i++) {
				var b = managedList[i];
				var isSelf = Number(b.vid) === Number(spec.vid);
				if (isSelf && allowSelfPrimary)
					continue;
				if (Number(b.vid) === num || Number(b.mcast_vid) === num ||
				    (Array.isArray(b.ports) && b.ports.indexOf(devName) !== -1)) {
					return b.bridge;
				}
			}
			for (var j = 0; j < l2Slots.length; j++) {
				var s = l2Slots[j];
				if (!s || !s.bridge || managedNames[s.bridge] || (allowSelfPrimary && s.bridge === targetBrName))
					continue;
				if (s.pon_ifname === devName || s.mcast_ifname === devName)
					return s.bridge;
			}
			return null;
		}

		var mcCandidates = this.detectMulticastVids(flows, baseDev, ctx).filter(function(v) {
			return Number(v) !== Number(spec.vid);
		});
		if (existingBr && isValidVidNum(Number(existingBr.mcast_vid)) &&
		    Number(existingBr.mcast_vid) !== Number(spec.vid) &&
		    !isDsaReserved(existingBr.mcast_vid, ctx) &&
		    mcCandidates.indexOf(Number(existingBr.mcast_vid)) === -1) {
			mcCandidates.unshift(Number(existingBr.mcast_vid));
		}

		var initialMcastVid = null;
		if (existingBr && isValidVidNum(Number(existingBr.mcast_vid)) && Number(existingBr.mcast_vid) !== Number(spec.vid)) {
			initialMcastVid = Number(existingBr.mcast_vid);
		} else if (mcCandidates.length) {
			for (var mi = 0; mi < mcCandidates.length; mi++) {
				if (!findBridgeUsingPonVid(mcCandidates[mi], true)) {
					initialMcastVid = mcCandidates[mi];
					break;
				}
			}
			if (initialMcastVid === null)
				initialMcastVid = mcCandidates[0];
		}

		var otherUnicast = [];
		var seenExtra = {};
		(flows || []).forEach(function(c) {
			if (api.flagOn(c.multicast))
				return;
			var sp = resolveFlowSpec(c, baseDev);
			if (sp.vid === null || !isValidVidNum(sp.vid) || Number(sp.vid) === Number(spec.vid) || isDsaReserved(sp.vid, ctx))
				return;
			if (seenExtra[sp.vid])
				return;
			seenExtra[sp.vid] = true;
			otherUnicast.push({
				vid: Number(sp.vid),
				dev: sp.dev,
				gemId: c.gem_id
			});
		});

		var lanPool = Array.isArray(ctx.lan_pool) ? ctx.lan_pool : [];
		var poolByName = {};
		lanPool.forEach(function(p) { poolByName[p.name] = p; });
		var brLanPorts = Array.isArray(ctx.br_lan_ports) ? ctx.br_lan_ports.slice() : [];
		var returnedModeAPorts = [];
		if (existingBr && existingBr.mode === 'untagged' && Array.isArray(existingBr.lan_ports)) {
			existingBr.lan_ports.forEach(function(pName) {
				var po = poolByName[pName];
				if (po && (po.in_br_iptv || po.other_bridge || po.is_wan))
					return;
				if (returnedModeAPorts.indexOf(pName) === -1)
					returnedModeAPorts.push(pName);
			});
		}
		var availManagementPool = brLanPorts.slice();
		returnedModeAPorts.forEach(function(pName) {
			if (availManagementPool.indexOf(pName) === -1)
				availManagementPool.push(pName);
		});

		var defaultPorts = [];
		if (existingBr && Array.isArray(existingBr.lan_ports) && existingBr.lan_ports.length) {
			defaultPorts = existingBr.lan_ports.slice();
		} else {
			var candidatesInBrLan = lanPool.filter(function(p) {
				var otherTags = (p.tagged_bridges || []).filter(function(tb) {
					return Number(tb.vid) !== Number(spec.vid);
				});
				return p.in_br_lan && !p.in_br_iptv && !p.other_bridge && !p.is_wan && !p.in_managed_bridge && !otherTags.length;
			});
			if (candidatesInBrLan.length >= 1 && availManagementPool.length > 1)
				defaultPorts = [candidatesInBrLan[candidatesInBrLan.length - 1].name];
		}

		var extraLanMap = {};
		otherUnicast.forEach(function(u) {
			var savedLv = '';
			managedList.forEach(function(b) {
				if (Number(b.vid) === Number(u.vid) && b.mode === 'tagged' && isValidVidNum(Number(b.lan_vid)))
					savedLv = String(b.lan_vid);
			});
			extraLanMap[u.vid] = savedLv || String(u.vid);
		});

		var draft = {
			mode: existingBr ? (existingBr.mode === 'tagged' ? 'tagged' : 'untagged') : 'untagged',
			lanVid: String((existingBr && existingBr.lan_vid) ? existingBr.lan_vid : spec.vid),
			selectedPorts: defaultPorts,
			extraSelected: {},
			extraLanVids: extraLanMap,
			includeMcast: existingBr ? (Number(existingBr.mcast_vid) > 0 && initialMcastVid !== null) : false,
			mcastVid: initialMcastVid,
			detachWan: false
		};

		function getMcUsedByOther() {
			if (draft.mcastVid === null || draft.mcastVid === undefined)
				return null;
			return findBridgeUsingPonVid(draft.mcastVid, true);
		}

		var bannerZone = E('div', { 'style': 'display:flex;flex-direction:column;gap:8px;' });
		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var portsWrap = E('div', { 'class': 'zpon-form-field' });
		var cliBox = E('pre', { 'class': 'zpon-cli-preview' });
		var extraControls = [];
		var detachWanChk = null;
		var mcastChk = null;
		var mcastSel = null;
		var mcastLabelSpan = null;
		var mcastWarnNode = null;

		var lanVidInp = E('input', {
			'class': 'zpon-form-input',
			'type': 'number',
			'min': '1',
			'max': '4094',
			'value': draft.lanVid,
			'input': function(ev) {
				if (submitting)
					return;
				draft.lanVid = ev.target.value.trim();
				evaluateState(false);
			}
		});

		var lanVidRow = E('div', { 'class': 'zpon-form-row' }, [
			E('label', { 'class': 'zpon-form-label' }, _('LAN Trunk VID')),
			E('div', { 'class': 'zpon-form-field' }, [
				lanVidInp,
				E('div', { 'class': 'zpon-form-help' },
					_('802.1Q VLAN tag emitted on selected LAN port(s) (<port>.<LAN_VID>); defaults to %d while keeping untagged br-lan intact.').format(spec.vid))
			])
		]);

		var extraRow = otherUnicast.length ? E('div', { 'class': 'zpon-form-row' }, [
			E('label', { 'class': 'zpon-form-label' }, _('Batch Trunk VLANs')),
			E('div', { 'class': 'zpon-form-field' }, [
				E('div', { 'class': 'zpon-extra-vlan-list' }, otherUnicast.map(function(item) {
					var chk = E('input', {
						'type': 'checkbox',
						'checked': draft.extraSelected[item.vid] ? 'checked' : null,
						'change': function(ev) {
							if (submitting)
								return;
							draft.extraSelected[item.vid] = !!ev.target.checked;
							evaluateState(true);
						}
					});
					var evInp = E('input', {
						'class': 'zpon-form-input',
						'type': 'number',
						'min': '1',
						'max': '4094',
						'style': 'width:92px;padding:4px 8px;font-size:12px;',
						'value': draft.extraLanVids[item.vid],
						'input': function(ev) {
							if (submitting)
								return;
							draft.extraLanVids[item.vid] = ev.target.value.trim();
							evaluateState(false);
						}
					});
					extraControls.push({ vid: item.vid, chk: chk, inp: evInp });
					return E('div', { 'class': 'zpon-extra-vlan-row' }, [
						E('label', { 'class': 'zpon-check-label', 'style': 'font-weight:600;' }, [
							chk,
							E('span', { 'class': 'zpon-mono' }, item.dev + ' (GEM ' + item.gemId + ')')
						]),
						E('span', { 'style': 'color:var(--zpon-text-muted);' }, _('→ LAN VID:')),
						evInp
					]);
				})),
				E('div', { 'class': 'zpon-form-help' },
					_('Creates an independent hardware-offloaded br-pon-<VID> per checked VLAN on the same Trunk cable (single-wire multi-service #15).'))
			])
		]) : '';

		var modeSel = E('select', {
			'class': 'zpon-form-select',
			'change': function(ev) {
				if (submitting)
					return;
				draft.mode = ev.target.value;
				evaluateState(true);
			}
		}, [
			E('option', { 'value': 'untagged', 'selected': draft.mode === 'untagged' ? 'selected' : null },
				_('Mode A: Untagged Direct — Standard Optical Bridge (Downstream router dials PPPoE without VLAN)')),
			E('option', { 'value': 'tagged', 'selected': draft.mode === 'tagged' ? 'selected' : null },
				_('Mode B: Tagged Trunk — Single-Wire Multi-Service (Downstream router tags VLANs; keeps br-lan)'))
		]);

		var mcastRow = '';
		if (draft.mcastVid !== null && draft.mcastVid !== undefined) {
			mcastChk = E('input', {
				'type': 'checkbox',
				'checked': draft.includeMcast ? 'checked' : null,
				'change': function(ev) {
					if (submitting)
						return;
					draft.includeMcast = !!ev.target.checked;
					evaluateState(false);
				}
			});
			mcastLabelSpan = E('span', {});
			mcastWarnNode = E('div', { 'class': 'zpon-form-help', 'style': 'color:var(--zpon-warn);display:none;' });
			if (mcCandidates.length > 1) {
				mcastSel = E('select', {
					'class': 'zpon-form-select',
					'style': 'max-width:180px;margin-top:4px;',
					'change': function(ev) {
						if (submitting)
							return;
						draft.mcastVid = Number(ev.target.value);
						evaluateState(false);
					}
				}, mcCandidates.map(function(v) {
					return E('option', {
						'value': String(v),
						'selected': Number(draft.mcastVid) === Number(v) ? 'selected' : null
					}, baseDev + '.' + v);
				}));
			}
			mcastRow = E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('Multicast Stream')),
				E('div', { 'class': 'zpon-form-field' }, [
					E('label', { 'class': 'zpon-check-label' }, [mcastChk, mcastLabelSpan]),
					mcastSel || '',
					mcastWarnNode
				])
			]);
		}

		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn',
			'click': function() {
				if (submitting)
					return;
				ui.hideModal();
			}
		}, _('Cancel'));

		var submitBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn zpon-btn-primary',
			'click': function() {
				if (submitting || self.busy)
					return;
				var stCheck = computeValidation();
				errBox.style.display = 'none';
				if (!stCheck.canSubmit) {
					errBox.textContent = stCheck.blockReason || _('Please resolve the configuration errors above before submitting.');
					errBox.style.display = '';
					return;
				}

				submitting = true;
				self.busy = true;
				self.refreshSeq++;
				submitBtn.textContent = _('Creating...');
				evaluateState(true);

				var payload = {
					mode: draft.mode,
					vid: spec.vid,
					ports: draft.selectedPorts.join(' '),
					detach_wan: draft.detachWan ? 1 : 0
				};
				if (draft.mode === 'tagged') {
					payload.lan_vid = Number(draft.lanVid);
					if (stCheck.extraPairs.length)
						payload.extra_vids = stCheck.extraPairs.join(',');
				}
				if (draft.includeMcast && draft.mcastVid)
					payload.mcast_vid = draft.mcastVid;

				api.bindBridge(payload).then(function(res) {
					submitting = false;
					self.busy = false;
					ui.hideModal();
					var brs = (res && Array.isArray(res.bridges) && res.bridges.length) ? res.bridges.join(', ') : targetBrName;
					var msg = _('Created D-13 optical L2 bridge: %s.').format(brs);
					if (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
						msg += ' ' + _('Restored ports to br-lan: %s.').format(res.restored_ports.join(', '));
					api.notify('info', msg);
					return self.refreshView();
				}).catch(function(err) {
					submitting = false;
					self.busy = false;
					submitBtn.textContent = _('Apply D-13 Bridge');
					evaluateState(true);
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Apply D-13 Bridge'));

		function getBatchPonVids() {
			var list = [Number(spec.vid)];
			if (draft.mode === 'tagged') {
				otherUnicast.forEach(function(item) {
					if (draft.extraSelected[item.vid])
						list.push(Number(item.vid));
				});
			}
			return list;
		}

		function getPortDisableReason(p, batchVids) {
			if (p.in_br_iptv)
				return _('Occupied by br-iptv');
			if (p.other_bridge)
				return _('Occupied by %s').format(p.other_bridge);
			if (p.is_wan)
				return _('Used as Ethernet WAN');
			if (draft.mode === 'untagged') {
				if (p.in_managed_bridge && p.in_managed_bridge !== targetBrName)
					return _('Occupied by %s').format(p.in_managed_bridge);
				var otherTags = (p.tagged_bridges || []).filter(function(tb) {
					return Number(tb.vid) !== Number(spec.vid);
				});
				if (otherTags.length)
					return _('Has Trunk %s').format(otherTags[0].ifname);
			} else {
				if (p.in_managed_bridge && batchVids.indexOf(Number(String(p.in_managed_bridge).replace(/^br-pon-/, ''))) === -1)
					return _('Untagged in %s').format(p.in_managed_bridge);
			}
			return '';
		}

		function computeRemainingBrLan(selectedList) {
			if (draft.mode === 'untagged') {
				return availManagementPool.filter(function(pName) {
					return selectedList.indexOf(pName) === -1;
				});
			}
			return availManagementPool.slice();
		}

		function computeValidation() {
			var batchPonVids = [Number(spec.vid)];
			var batchLanVids = [];
			var extraPairs = [];
			var vidError = '';

			var primaryUsedBy = primaryVidOk ? findBridgeUsingPonVid(spec.vid, true) : null;
			if (!primaryVidOk) {
				vidError = _('Invalid managed bridge VLAN ID (expected 1–4094).');
			} else if (primaryUsedBy) {
				vidError = _('Subinterface %s is already attached to %s.').format(spec.dev, primaryUsedBy);
			}

			if (draft.mode === 'tagged') {
				var mainLv = (/^[1-9]\d*$/.test(String(draft.lanVid || ''))) ? Number(draft.lanVid) : NaN;
				if (!vidError) {
					if (!isValidVidNum(mainLv))
						vidError = _('LAN Trunk VID must be an integer between 1 and 4094.');
					else if (isDsaReserved(mainLv, ctx))
						vidError = _('LAN Trunk VID %d conflicts with reserved internal switch S-VLANs (%s).').format(
							mainLv, (ctx.dsa_reserved_vids || []).join(', '));
				}
				if (isValidVidNum(mainLv))
					batchLanVids.push(mainLv);

				otherUnicast.forEach(function(item) {
					if (!draft.extraSelected[item.vid])
						return;
					batchPonVids.push(Number(item.vid));
					var rawElv = String(draft.extraLanVids[item.vid] || '');
					var elv = (/^[1-9]\d*$/.test(rawElv)) ? Number(rawElv) : NaN;
					var extraUsedBy = findBridgeUsingPonVid(item.vid, false);
					if (extraUsedBy && existingBr && extraUsedBy === targetBrName)
						extraUsedBy = null;
					if (!vidError) {
						if (extraUsedBy)
							vidError = _('Subinterface %s is already attached to %s.').format(item.dev, extraUsedBy);
						else if (!isValidVidNum(elv))
							vidError = _('Extra VLAN %d has an invalid LAN Trunk VID (1–4094).').format(item.vid);
						else if (isDsaReserved(elv, ctx))
							vidError = _('Extra LAN Trunk VID %d conflicts with reserved switch S-VLANs.').format(elv);
						else if (batchLanVids.indexOf(elv) !== -1)
							vidError = _('Duplicate LAN Trunk VID (%d) across bridged flows; each VLAN needs a distinct LAN VID.').format(elv);
					}
					if (isValidVidNum(elv))
						batchLanVids.push(elv);
					extraPairs.push(item.vid + ':' + elv);
				});
			}

			var mcUsedByOther = getMcUsedByOther();
			if (draft.includeMcast && draft.mcastVid !== null && draft.mcastVid !== undefined && !vidError) {
				var mcNum = Number(draft.mcastVid);
				if (!isValidVidNum(mcNum) || isDsaReserved(mcNum, ctx)) {
					vidError = _('Multicast flow has no valid numerical ANI/UNI VLAN ID (1–4094).');
				} else if (batchPonVids.indexOf(mcNum) !== -1) {
					vidError = _('Multicast VLAN %d conflicts with a selected unicast bridge VLAN; cannot bridge and multicast the same VLAN simultaneously.').format(mcNum);
				} else if (mcUsedByOther) {
					vidError = _('Subinterface %s is already attached to %s.').format(baseDev + '.' + mcNum, mcUsedByOther);
				}
			}

			var unionVids = batchPonVids.slice();
			managedList.forEach(function(b) {
				var bv = Number(b.vid);
				if (unionVids.indexOf(bv) === -1)
					unionVids.push(bv);
			});
			var unmanagedCount = Math.max(
				unmanagedBridges.length,
				typeof ctx.unmanaged_pon_bridge_count === 'number' ? ctx.unmanaged_pon_bridge_count : 0
			);
			var totalBridges = unionVids.length + unmanagedCount;
			var overMaxBridges = totalBridges > maxBridges;

			var remainingBrLan = computeRemainingBrLan(draft.selectedPorts);
			var lockTriggered = (draft.mode === 'untagged') && remainingBrLan.length < 1;

			var portConflictErr = '';
			if (draft.mode === 'tagged' && !vidError) {
				draft.selectedPorts.forEach(function(pName) {
					var pObj = poolByName[pName];
					if (!pObj || !Array.isArray(pObj.tagged_bridges))
						return;
					pObj.tagged_bridges.forEach(function(tb) {
						if (batchPonVids.indexOf(Number(tb.vid)) !== -1)
							return;
						if (batchLanVids.indexOf(Number(tb.lan_vid)) !== -1 && !portConflictErr) {
							portConflictErr = _('Subinterface %s.%d is already occupied by %s.').format(
								pName, tb.lan_vid, tb.bridge);
						}
					});
				});
			}

			var checkVids = batchPonVids.slice();
			if (draft.includeMcast && draft.mcastVid)
				checkVids.push(Number(draft.mcastVid));

			var activeIptvDevs = (ctx.iptv && Array.isArray(ctx.iptv.active_pon_devs)) ? ctx.iptv.active_pon_devs : [];
			if (!vidError && !portConflictErr && activeIptvDevs.length) {
				checkVids.forEach(function(v) {
					if (!portConflictErr && activeIptvDevs.indexOf(baseDev + '.' + v) !== -1)
						portConflictErr = _('Subinterface %s.%d is currently occupied by IPTV Service.').format(baseDev, v);
				});
			}

			var customL3Conflicts = [];
			checkVids.forEach(function(v) {
				var devName = baseDev + '.' + v;
				var found = findCustomL3ForDev(devName, ctx);
				if (found.length)
					customL3Conflicts.push({ dev: devName, ifaces: found });
			});

			var wan = ctx.wan || {};
			var wanConflictDev = '';
			if (wan.exists && wan.auto && wan.device) {
				checkVids.forEach(function(v) {
					if (wan.device === (baseDev + '.' + v))
						wanConflictDev = wan.device;
				});
			}

			var blockReason = '';
			if (dsaBlocked)
				blockReason = _('VLAN %d conflicts with reserved switch S-VLANs.').format(spec.vid);
			else if (overMaxBridges)
				blockReason = _('Exceeds the hardware limit of %d concurrent D-13 optical bridges (%d requested).').format(maxBridges, totalBridges);
			else if (vidError)
				blockReason = vidError;
			else if (!draft.selectedPorts.length)
				blockReason = _('Please select at least 1 physical LAN port.');
			else if (lockTriggered)
				blockReason = _('Anti-lockout guard: br-lan must retain at least 1 physical management port.');
			else if (portConflictErr)
				blockReason = portConflictErr;
			else if (customL3Conflicts.length)
				blockReason = _('Subinterface %s is occupied by custom L3 interface(s): %s.').format(
					customL3Conflicts[0].dev, formatCustomL3List(customL3Conflicts[0].ifaces));
			else if (wanConflictDev && !draft.detachWan)
				blockReason = _('%s is currently active on network.wan; check disable WAN above to switch to L2 bridge.').format(wanConflictDev);

			return {
				batchPonVids: batchPonVids,
				extraPairs: extraPairs,
				mcUsedByOther: mcUsedByOther,
				overMaxBridges: overMaxBridges,
				totalBridges: totalBridges,
				remainingBrLan: remainingBrLan,
				lockTriggered: lockTriggered,
				vidError: vidError,
				portConflictErr: portConflictErr,
				customL3Conflicts: customL3Conflicts,
				wanConflictDev: wanConflictDev,
				canSubmit: !blockReason,
				blockReason: blockReason
			};
		}

		function renderPortsGrid() {
			var batchVids = getBatchPonVids();
			var filteredSelected = [];
			var chipNodes = lanPool.map(function(p) {
				var disReason = getPortDisableReason(p, batchVids);
				var isSel = !disReason && draft.selectedPorts.indexOf(p.name) !== -1;
				if (isSel)
					filteredSelected.push(p.name);

				var roleDesc = disReason;
				if (!roleDesc) {
					if (p.in_br_lan || (draft.mode === 'tagged' && returnedModeAPorts.indexOf(p.name) !== -1))
						roleDesc = _('In br-lan');
					else if (p.in_managed_bridge)
						roleDesc = _('In %s').format(p.in_managed_bridge);
					else
						roleDesc = _('Idle');
				}
				var speedLabel = p.carrier && p.speed > 0 ? (p.speed + 'M') : _('Down');
				var chipDisabled = !!disReason || submitting;

				return E('div', {
					'class': 'zpon-port-chip' + (isSel ? ' is-selected' : '') + (chipDisabled ? ' is-disabled' : ''),
					'click': disReason ? null : function() {
						if (submitting)
							return;
						var idx = draft.selectedPorts.indexOf(p.name);
						if (idx === -1)
							draft.selectedPorts.push(p.name);
						else
							draft.selectedPorts.splice(idx, 1);
						evaluateState(true);
					}
				}, [
					E('div', { 'class': 'zpon-port-chip-top' }, [
						E('span', {}, p.name),
						E('span', {
							'style': 'font-size:10.5px;color:' + (p.carrier ? 'var(--zpon-ok)' : 'var(--zpon-text-muted)') + ';'
						}, speedLabel)
					]),
					E('div', { 'class': 'zpon-port-chip-role' }, roleDesc)
				]);
			});
			draft.selectedPorts = filteredSelected;
			var dynRemBrLan = computeRemainingBrLan(filteredSelected);

			var helpNode = draft.mode === 'untagged'
				? E('div', { 'class': 'zpon-form-help' }, [
					_('Selected port(s) are pulled from br-lan; remaining br-lan management ports: '),
					E('strong', {}, dynRemBrLan.length
						? dynRemBrLan.join(', ')
						: _('0 (blocked by anti-lockout guard!)'))
				])
				: E('div', { 'class': 'zpon-form-help' },
					_('Tagged Trunk mode keeps physical port(s) inside br-lan for management while creating explicit <port>.<LAN_VID> 802.1Q devices.'));

			dom.content(portsWrap, [
				E('div', { 'class': 'zpon-port-grid' }, chipNodes),
				helpNode
			]);
		}

		function evaluateState(rebuildPorts) {
			lanVidRow.style.display = draft.mode === 'tagged' ? '' : 'none';
			if (extraRow)
				extraRow.style.display = draft.mode === 'tagged' ? '' : 'none';

			if (rebuildPorts)
				renderPortsGrid();
			var stCheck = computeValidation();

			if (mcastChk && mcastLabelSpan) {
				mcastLabelSpan.textContent = _('Join multicast %s.%d into %s (sets learning=0 & unicast_flood=0)').format(
					baseDev, draft.mcastVid, targetBrName);
				mcastChk.checked = !!draft.includeMcast;
				mcastChk.disabled = submitting || (!!stCheck.mcUsedByOther && !draft.includeMcast);
				if (mcastSel)
					mcastSel.disabled = submitting;
				if (mcastWarnNode) {
					if (stCheck.mcUsedByOther) {
						mcastWarnNode.textContent = _('Multicast %s.%d is already attached to %s.').format(
							baseDev, draft.mcastVid, stCheck.mcUsedByOther);
						mcastWarnNode.style.display = '';
					} else {
						mcastWarnNode.style.display = 'none';
					}
				}
			}

			extraControls.forEach(function(ctrl) {
				ctrl.chk.checked = !!draft.extraSelected[ctrl.vid];
				ctrl.chk.disabled = submitting;
				if (ctrl.inp.value !== draft.extraLanVids[ctrl.vid])
					ctrl.inp.value = draft.extraLanVids[ctrl.vid];
				ctrl.inp.disabled = submitting;
			});

			var banners = [];
			if (dsaBlocked) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Hardware Reserved S-VLAN Blocked:')),
					E('span', {}, _('VLAN %d conflicts with reserved internal switch channels (%s).').format(
						spec.vid, (ctx.dsa_reserved_vids || []).join(', ')))
				]));
			}
			if (stCheck.overMaxBridges) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Bridge Instance Limit Reached:')),
					E('span', {}, _('Up to %d concurrent D-13 hardware bridges are supported (%d requested). Unbind an unused bridge first.').format(
						maxBridges, stCheck.totalBridges))
				]));
			}
			if (stCheck.lockTriggered) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Anti-Lockout Protection Triggered:')),
					E('span', {}, _('Cannot pull the last physical management port out of br-lan! Leave at least 1 LAN port unselected.'))
				]));
			}
			if (stCheck.vidError || stCheck.portConflictErr) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('VLAN / Trunk Conflict:')),
					E('span', {}, stCheck.vidError || stCheck.portConflictErr)
				]));
			}
			if (stCheck.customL3Conflicts.length) {
				var c3Summary = stCheck.customL3Conflicts.map(function(item) {
					return item.dev + ' → ' + formatCustomL3List(item.ifaces);
				}).join('; ');
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Custom L3 Interface Conflict:')),
					E('span', {}, _('Cannot bridge PON subinterface(s) currently occupied by custom L3 interface(s): %s. Remove or reassign them in Network → Interfaces first.').format(c3Summary)),
					E('div', { 'class': 'zpon-banner-actions' }, [
						E('a', {
							'class': 'zpon-btn zpon-btn-xs',
							'href': L.url('admin/network/network')
						}, _('Open Network Interfaces'))
					])
				]));
			}
			detachWanChk = null;
			if (stCheck.wanConflictDev) {
				detachWanChk = E('input', {
					'type': 'checkbox',
					'checked': draft.detachWan ? 'checked' : null,
					'disabled': submitting ? 'disabled' : null,
					'change': function(ev) {
						if (submitting)
							return;
						draft.detachWan = !!ev.target.checked;
						evaluateState(false);
					}
				});
				banners.push(E('div', { 'class': 'zpon-modal-banner is-warn' }, [
					E('strong', {}, _('L3 WAN Mutual Exclusion:')),
					E('span', {}, _('%s is currently active on this device\'s network.wan. Disable local WAN to hand PPPoE over to a downstream router.').format(
						stCheck.wanConflictDev)),
					E('label', { 'class': 'zpon-check-label', 'style': 'margin-top:4px;font-weight:600;' }, [
						detachWanChk,
						E('span', {}, _('Disable local network.wan (auto=0) before activating pure-L2 bridge'))
					])
				]));
			}
			dom.content(bannerZone, banners);

			var cliLines = [
				'zte-pon-mgr bind-bridge',
				'  mode=' + draft.mode + ' vid=' + spec.vid +
				(draft.mode === 'tagged' ? (' lan_vid=' + (draft.lanVid || '?')) : ''),
				'  ports="' + (draft.selectedPorts.join(' ') || _('<none>')) + '"'
			];
			if (draft.mode === 'tagged' && stCheck.extraPairs.length)
				cliLines.push('  extra_vids="' + stCheck.extraPairs.join(',') + '"');
			if (draft.includeMcast && draft.mcastVid)
				cliLines.push('  mcast_vid=' + draft.mcastVid);
			if (stCheck.wanConflictDev)
				cliLines.push('  detach_wan=' + (draft.detachWan ? 1 : 0));
			cliBox.textContent = cliLines.join(' \\\n');

			modeSel.disabled = submitting;
			lanVidInp.disabled = submitting;
			cancelBtn.disabled = submitting;
			submitBtn.disabled = submitting || !stCheck.canSubmit;
		}

		evaluateState(true);

		var translateBanner = spec.isTranslate ? E('div', { 'class': 'zpon-modal-banner is-warn' }, [
			E('strong', {}, _('OLT VLAN Translation: UNI %d ↔ ANI %d').format(spec.uniVid, spec.aniVid)),
			E('span', {}, _('Bridges ANI subinterface %s for D-13 PPU PC 607 wire-speed forwarding.').format(spec.dev))
		]) : '';

		ui.showModal(_('Configure D-13 Optical L2 Bridge / Trunk'), [
			E('div', { 'class': 'zpon-modal-body' }, [
				E('div', { 'class': 'zpon-modal-sub' },
					_('PPU PC 607 zero-CPU wire-speed bridge for PPPoE, IPv4, IPv6 & single-wire VLAN Trunk (max %d bridges)').format(maxBridges)),
				E('div', { 'class': 'zpon-modal-banner is-info' }, [
					E('div', {}, [
						E('strong', {}, _('Primary Flow: %s → %s').format(spec.dev, targetBrName)),
						' ',
						api.pill('ok', _('SPA_ONU_MAC Excluded · Downstream MAC Clone Ready'))
					]),
					E('span', {}, spec.hint)
				]),
				translateBanner,
				bannerZone,
				errBox,
				E('div', { 'class': 'zpon-form-grid' }, [
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('LAN Encapsulation')),
						E('div', { 'class': 'zpon-form-field' }, [modeSel])
					]),
					lanVidRow,
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('Physical LAN Ports')),
						portsWrap
					]),
					extraRow,
					mcastRow
				]),
				E('div', {}, [
					E('div', { 'class': 'zpon-form-help', 'style': 'margin-bottom:4px;font-weight:600;' },
						_('Controlled Backend Action Preview:')),
					cliBox
				]),
				E('div', { 'class': 'zpon-modal-foot' }, [
					E('span', { 'class': 'zpon-form-help' }, _('Active bridges appear immediately in the D-13 card below')),
					E('div', { 'class': 'zpon-modal-foot-right button-row right' }, [
						cancelBtn,
						submitBtn
					])
				])
			])
		], 'cbi-modal', 'zpon-modal');
	},

	openUnbindBridgeModal: function(brInfo) {
		var self = this;
		if (self.busy)
			return;
		var submitting = false;
		var brName = (brInfo && brInfo.bridge) || ('br-pon-' + (brInfo && brInfo.vid));
		var rawVid = (brInfo && brInfo.vid !== undefined && brInfo.vid !== null && brInfo.vid !== '')
			? Number(brInfo.vid)
			: (/^br-pon-[1-9]\d*$/.test(String(brName)) ? Number(String(brName).replace(/^br-pon-/, '')) : NaN);
		var validVid = isValidVidNum(rawVid);
		var vid = validVid ? rawVid : 0;
		var isTagged = brInfo && brInfo.mode === 'tagged';
		var lanDesc = (brInfo && Array.isArray(brInfo.lan_ifnames) && brInfo.lan_ifnames.length)
			? brInfo.lan_ifnames.join(', ')
			: ((brInfo && Array.isArray(brInfo.lan_ports) && brInfo.lan_ports.length) ? brInfo.lan_ports.join(', ') : '-');

		var errBox = E('div', {
			'class': 'zpon-modal-banner is-err',
			'style': validVid ? 'display:none;' : ''
		}, validVid ? '' : _('Invalid managed bridge VLAN ID (expected 1–4094).'));

		var cancelBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn',
			'click': function() {
				if (submitting)
					return;
				ui.hideModal();
			}
		}, _('Cancel'));

		var confirmBtn = E('button', {
			'type': 'button',
			'class': 'btn zpon-btn zpon-btn-danger',
			'disabled': validVid ? null : 'disabled',
			'click': function() {
				if (submitting || self.busy || !validVid)
					return;
				errBox.style.display = 'none';
				submitting = true;
				self.busy = true;
				self.refreshSeq++;
				cancelBtn.disabled = true;
				confirmBtn.disabled = true;
				confirmBtn.textContent = _('Unbinding...');

				api.unbindBridge({ vid: vid, bridge: brName }).then(function(res) {
					submitting = false;
					self.busy = false;
					ui.hideModal();
					var msg = _('Unbound optical L2 bridge %s.').format(brName);
					if (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
						msg += ' ' + _('Restored ports to br-lan: %s.').format(res.restored_ports.join(', '));
					api.notify('info', msg);
					return self.refreshView();
				}).catch(function(err) {
					submitting = false;
					self.busy = false;
					cancelBtn.disabled = false;
					confirmBtn.disabled = !validVid;
					confirmBtn.textContent = _('Unbind & Restore');
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Unbind & Restore'));

		ui.showModal(_('Unbind D-13 Optical Bridge'), [
			E('div', { 'class': 'zpon-modal-body' }, [
				E('div', { 'class': 'zpon-modal-sub' },
					_('Remove pure-L2 transparent bridge %s and reconcile physical LAN port assignments').format(brName)),
				E('div', { 'class': 'zpon-modal-banner is-warn' }, [
					E('strong', {}, _('Target Bridge: %s (VLAN %d)').format(brName, vid)),
					E('span', {}, isTagged
						? _('Tagged Trunk subinterface(s) (%s) will be removed cleanly while physical LAN ports remain attached to br-lan.').format(lanDesc)
						: _('Pulled physical LAN port(s) (%s) will be losslessly restored back to br-lan with original VLAN port suffixes preserved.').format(lanDesc))
				]),
				errBox,
				E('div', { 'class': 'zpon-modal-foot' }, [
					E('span', { 'class': 'zpon-form-help' }, _('Executes ubus call network reload after cleanup')),
					E('div', { 'class': 'zpon-modal-foot-right button-row right' }, [
						cancelBtn,
						confirmBtn
					])
				])
			])
		], 'cbi-modal', 'zpon-modal');
	},

	buildDashboard: function() {
		var st = this.statusData || {};
		return [
			this.buildHeroCard(st),
			this.buildOpticalCard(st),
			this.buildTelemetryGrid(st),
			this.buildFlowsCard(st),
			this.buildL2BridgeCard(st),
			this.buildNetdevsCard(st)
		];
	},

	render: function(res) {
		var self = this;
		var pair = (res && res[0]) || [null, null, null];
		if (!res || res.seq === undefined || res.seq === this.refreshSeq) {
			var stRes = pair[0] || { data: null, error: null };
			this.loadError = stRes.error || null;
			this.statusData = stRes.data || this.statusData || {};
			this.wanIfaces = Array.isArray(pair[1]) ? pair[1] : (this.wanIfaces || []);
			this.bindContext = pair[2] || this.bindContext || api.defaultBindContext();
		} else if (!this.bindContext) {
			this.bindContext = api.defaultBindContext();
		}

		this.rootEl = E('div', { 'class': 'zpon-root' }, this.buildDashboard());

		poll.add(function() {
			if (!self.autoPoll)
				return Promise.resolve();
			return self.refreshView(false);
		}, 5);

		return this.rootEl;
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
