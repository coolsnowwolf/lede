'use strict';
'require baseclass';
'require fs';
'require rpc';
'require ui';

var CSS_ID = 'zpon-stylesheet-v3-r12';
var CSS_HREF = L.resource('zte-pon/zte-pon.css') + '?v=3.0.0-12';

var MGR_RPC_METHODS = {
	'status-json': 'status_json',
	'bind-context': 'bind_context',
	'l2br-json': 'l2br_json',
	'l2br': 'l2br',
	'status': 'status',
	'events': 'events',
	'hw-regs': 'hw_regs',
	'capture-omci': 'capture_omci',
	'capture-omci-json': 'capture_omci_json',
	'peers-json': 'peers_json',
	'clear-peers': 'clear_peers',
	'apply': 'apply',
	'reinit': 'reinit',
	'register': 'register',
	'stop': 'stop',
	'calibrate': 'calibrate',
	'sync-factory': 'sync_factory',
	'backup-param': 'backup_param',
	'backup-calib': 'backup_calib',
	'collect-debug': 'collect_debug'
};

var BIND_RPC_METHODS = {
	'bind-wan': 'bind_wan',
	'bind-iptv': 'bind_iptv',
	'bind-bridge': 'bind_bridge',
	'unbind-bridge': 'unbind_bridge'
};

var READONLY_MGR_CMDS = {
	'status-json': true,
	'bind-context': true,
	'l2br-json': true,
	'l2br': true,
	'status': true,
	'events': true,
	'hw-regs': true,
	'peers-json': true
};

var rpcCache = {};

function getMgrRpc(methodName, params) {
	if (!rpcCache[methodName]) {
		rpcCache[methodName] = rpc.declare({
			object: 'luci.zte-pon',
			method: methodName,
			params: params || [],
			expect: { '': {} },
			raise: true
		});
	}
	return rpcCache[methodName];
}

function delayMs(ms) {
	return new Promise(function(resolve) {
		window.setTimeout(resolve, ms);
	});
}

var callCleanupDownload = rpc.declare({
	object: 'luci.zte-pon',
	method: 'cleanup_download',
	params: ['path'],
	expect: { '': {} }
});

function ensureCss() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = CSS_HREF;
	document.head.appendChild(link);
}

function parseJsonSafe(raw, fallback) {
	if (typeof raw !== 'string')
		return fallback;
	var text = raw.trim();
	if (!text)
		return fallback;
	try {
		return JSON.parse(text);
	} catch (e) {
		return fallback;
	}
}

function unwrapMgrResp(cmd, res) {
	if (!res || typeof res !== 'object' || typeof res.code !== 'number')
		throw new Error(_('Invalid JSON response from zte-pon-mgr %s').format(cmd));

	var code = res.code;
	var stdout = (typeof res.stdout === 'string') ? res.stdout : '';
	var stderr = (typeof res.stderr === 'string') ? res.stderr.trim() : '';

	if (code !== 0) {
		var msg = stderr || stdout.trim() || ('zte-pon-mgr ' + cmd + ' exited with code ' + code);
		throw new Error(msg);
	}
	return stdout;
}

function execMgrOnce(cmd) {
	var method = MGR_RPC_METHODS[cmd];
	if (!method)
		return Promise.reject(new Error('Unsupported zte-pon-mgr command: ' + cmd));
	return getMgrRpc(method)().then(function(res) {
		return unwrapMgrResp(cmd, res);
	});
}

function execMgr(cmd) {
	return execMgrOnce(cmd).catch(function(err) {
		if (!READONLY_MGR_CMDS[cmd])
			throw err;
		return delayMs(250).then(function() {
			return execMgrOnce(cmd);
		});
	});
}

function execMgrJson(cmd, fallback) {
	var hasFallback = arguments.length >= 2;
	var run = function() {
		return execMgrOnce(cmd).then(function(out) {
			var parsed = parseJsonSafe(out, null);
			if (parsed === null)
				throw new Error(_('Invalid JSON response from zte-pon-mgr %s').format(cmd));
			return parsed;
		});
	};
	return run().catch(function(err) {
		if (!READONLY_MGR_CMDS[cmd])
			throw err;
		return delayMs(250).then(run);
	}).catch(function(err) {
		if (hasFallback)
			return fallback;
		throw err;
	});
}

function serializeBindReq(params) {
	var src = (params && typeof params === 'object') ? params : {};
	var lines = [];
	Object.keys(src).forEach(function(key) {
		if (!/^[a-z0-9_]+$/.test(key))
			return;
		var raw = src[key];
		if (raw === null || raw === undefined)
			return;
		var val;
		if (typeof raw === 'boolean')
			val = raw ? '1' : '0';
		else if (Array.isArray(raw))
			val = raw.join(' ');
		else
			val = String(raw);
		val = val.replace(/[\r\n]+/g, '');
		lines.push(key + '=' + val);
	});
	return lines.join('\n') + '\n';
}

function defaultBindContext() {
	return {
		ok: false,
		pon_dev: 'pon',
		iptv_installed: false,
		dsa_reserved_vids: [59, 60, 61, 62],
		max_l2_bridges: 4,
		unmanaged_pon_bridge_count: 0,
		firewall_wan_zone_exists: false,
		br_lan_section: '',
		br_lan_name: 'br-lan',
		br_lan_vlan_filtering: false,
		br_lan_ports: [],
		pulled_ports: [],
		managed_bridges: [],
		lan_pool: [],
		custom_l3_ifaces: [],
		wan: {
			exists: false,
			auto: true,
			device: '',
			proto: '',
			username: '',
			has_password: false,
			ipv6: '',
			wan6_exists: false,
			wan6_bound: false,
			firewall_zone: '',
			in_firewall_wan: false,
			wan6_in_firewall_wan: false
		},
		iptv: {
			installed: false,
			enabled: false,
			mode: '',
			wan_dev: '',
			vlan_id: '',
			mcast_vlan: '',
			br_iptv_ports: [],
			active_pon_devs: []
		}
	};
}

function fetchBindContext(fallback) {
	if (arguments.length >= 1)
		return execMgrJson('bind-context', fallback);
	return execMgrJson('bind-context').then(function(res) {
		if (!res || !res.ok)
			throw new Error((res && res.error) || _('Failed to load PON binding context'));
		return res;
	});
}

function execBindAction(subcmd, params) {
	var method = BIND_RPC_METHODS[subcmd];
	if (!method)
		return Promise.reject(new Error('Unsupported zte-pon-mgr bind command: ' + subcmd));
	var payload = serializeBindReq(params);
	return getMgrRpc(method, ['payload'])(payload).then(function(res) {
		var out = unwrapMgrResp(subcmd, res);
		var parsed = parseJsonSafe(out, null);
		if (parsed === null)
			throw new Error(_('Invalid JSON response from zte-pon-mgr %s').format(subcmd));
		return parsed;
	});
}

function bindWan(params) {
	return execBindAction('bind-wan', params);
}

function bindIptv(params) {
	return execBindAction('bind-iptv', params);
}

function bindBridge(params) {
	return execBindAction('bind-bridge', params);
}

function unbindBridge(params) {
	return execBindAction('unbind-bridge', params);
}

function downloadTmpFile(tmpPath, filename) {
	return fs.read_direct(tmpPath, 'blob').then(function(blob) {
		var url = window.URL.createObjectURL(blob);
		var a = document.createElement('a');
		a.style.display = 'none';
		a.href = url;
		a.download = filename;
		document.body.appendChild(a);
		a.click();
		window.setTimeout(function() {
			document.body.removeChild(a);
			window.URL.revokeObjectURL(url);
		}, 1500);
		return callCleanupDownload(tmpPath).catch(function() {});
	});
}

function notify(type, message) {
	var t = type || 'info';
	var textNode = E('p', {}, [ String(message == null ? '' : message) ]);
	if (t === 'info' || t === 'notice' || t === 'success')
		ui.addTimeLimitedNotification(null, textNode, 3500, 'notice');
	else
		ui.addNotification(null, textNode, t);
}

function flagOn(v) {
	return v === true || v === 1 || v === '1' || v === 'true';
}

function fmtBytes(n) {
	var num = Number(n);
	if (!isFinite(num) || num < 0)
		return '0 B';
	var units = ['B', 'KiB', 'MiB', 'GiB', 'TiB'];
	var idx = 0;
	while (num >= 1024 && idx < units.length - 1) {
		num /= 1024;
		idx++;
	}
	return (idx === 0 ? num.toFixed(0) : num.toFixed(2)) + ' ' + units[idx];
}

function fmtNum(n) {
	var num = Number(n);
	if (!isFinite(num))
		return '-';
	return num.toLocaleString();
}

function modeLabel(mode) {
	var key = mode ? String(mode).toLowerCase() : '';
	var map = {
		xgpon: 'XG-PON (10G / 2.5G)',
		gpon: 'GPON (2.5G / 1.25G)',
		xgspon: 'XGS-PON (10G / 10G)',
		epon: '1G-EPON (1.25G)',
		'10gepon': '10G-EPON Asym (10G / 1G)',
		'10gepon_asym': '10G-EPON Asym (10G / 1G)',
		'10gepon_sym': '10G-EPON Sym (10G / 10G)'
	};
	return map[key] || (mode ? String(mode).toUpperCase() : '-');
}

function stateTone(drv) {
	if (!drv || !drv.present)
		return 'err';
	if (drv.init_stage === 'disabled' || (!flagOn(drv.initialized) && !flagOn(drv.tx_enabled)))
		return 'muted';
	var s = String(drv.onu_state || '');
	if (flagOn(drv.rx_los))
		return 'err';
	if (/^O5\b/i.test(s) || /EPON_LINK_UP|REGISTERED|OPERATION/i.test(s))
		return flagOn(drv.service_ready) ? 'ok' : 'info';
	if (/^O[2346]\b/i.test(s) || /WAIT_LINK|RANGING|STANDBY|SERIAL|DISCOVERY/i.test(s))
		return 'warn';
	return 'err';
}

function clamp(v, lo, hi) {
	return Math.max(lo, Math.min(hi, v));
}

function ddmSpec(kind) {
	var specs = {
		rx: {
			title: _('RX Optical Power'),
			unit: 'dBm',
			digits: 2,
			min: -35,
			max: -2,
			safeMin: -28,
			safeMax: -8,
			warnMin: -30,
			warnMax: -6
		},
		tx: {
			title: _('TX Optical Power'),
			unit: 'dBm',
			digits: 2,
			min: -4,
			max: 8,
			safeMin: 0.5,
			safeMax: 5.5,
			warnMin: -1,
			warnMax: 6.5
		},
		bias: {
			title: _('TX Bias Current'),
			unit: 'mA',
			digits: 2,
			min: 0,
			max: 90,
			safeMin: 5,
			safeMax: 70,
			warnMin: 2,
			warnMax: 80
		},
		temp: {
			title: _('Module Temperature'),
			unit: '°C',
			digits: 1,
			min: -10,
			max: 90,
			safeMin: 0,
			safeMax: 70,
			warnMin: -5,
			warnMax: 80
		},
		vcc: {
			title: _('Supply Voltage'),
			unit: 'V',
			digits: 3,
			min: 2.9,
			max: 3.7,
			safeMin: 3.13,
			safeMax: 3.47,
			warnMin: 3.05,
			warnMax: 3.55
		}
	};
	return specs[kind];
}

function renderDdmGauge(kind, rawVal) {
	var spec = ddmSpec(kind);
	var num = (rawVal === null || rawVal === undefined || rawVal === '') ? NaN : Number(rawVal);
	var hasVal = isFinite(num);
	var span = spec.max - spec.min;
	var safeLeft = ((spec.safeMin - spec.min) / span) * 100;
	var safeWidth = ((spec.safeMax - spec.safeMin) / span) * 100;
	var pct = hasVal ? clamp(((num - spec.min) / span) * 100, 0, 100) : 0;

	var tone = 'muted';
	var badge = _('N/A');
	if (hasVal) {
		if (num >= spec.safeMin && num <= spec.safeMax) {
			tone = 'ok';
			badge = _('Optimal');
		} else if (num >= spec.warnMin && num <= spec.warnMax) {
			tone = 'warn';
			badge = _('Marginal');
		} else {
			tone = (kind === 'tx' && num <= -35) ? 'muted' : 'err';
			badge = (kind === 'rx' && num <= -35) ? _('No Signal') : ((kind === 'tx' && num <= -35) ? _('OFF') : _('Alert'));
		}
	}

	return E('div', { 'class': 'zpon-gauge' }, [
		E('div', { 'class': 'zpon-gauge-head' }, [
			E('span', { 'class': 'zpon-gauge-name' }, spec.title),
			E('span', { 'class': 'zpon-pill zpon-pill-' + tone }, badge)
		]),
		E('div', { 'class': 'zpon-gauge-value' }, [
			hasVal ? num.toFixed(spec.digits) : '--',
			E('span', { 'class': 'zpon-gauge-unit' }, spec.unit)
		]),
		E('div', { 'class': 'zpon-gauge-track' }, [
			E('div', {
				'class': 'zpon-gauge-safe',
				'style': 'left:' + safeLeft.toFixed(1) + '%;width:' + safeWidth.toFixed(1) + '%;'
			}),
			hasVal ? E('div', {
				'class': 'zpon-gauge-fill is-' + tone,
				'style': 'width:' + pct.toFixed(1) + '%;'
			}) : '',
			hasVal ? E('div', {
				'class': 'zpon-gauge-marker is-' + tone,
				'style': 'left:' + pct.toFixed(1) + '%;'
			}) : ''
		]),
		E('div', { 'class': 'zpon-gauge-range' }, [
			E('span', {}, String(spec.min) + ' ' + spec.unit),
			E('span', {}, _('Safe: %s..%s').format(spec.safeMin, spec.safeMax)),
			E('span', {}, String(spec.max) + ' ' + spec.unit)
		])
	]);
}

function pill(tone, text) {
	return E('span', { 'class': 'zpon-pill zpon-pill-' + tone }, [ String(text == null ? '' : text) ]);
}

return baseclass.extend({
	ensureCss: ensureCss,
	parseJsonSafe: parseJsonSafe,
	execMgr: execMgr,
	execMgrJson: execMgrJson,
	defaultBindContext: defaultBindContext,
	fetchBindContext: fetchBindContext,
	execBindAction: execBindAction,
	bindWan: bindWan,
	bindIptv: bindIptv,
	bindBridge: bindBridge,
	unbindBridge: unbindBridge,
	downloadTmpFile: downloadTmpFile,
	notify: notify,
	flagOn: flagOn,
	fmtBytes: fmtBytes,
	fmtNum: fmtNum,
	modeLabel: modeLabel,
	stateTone: stateTone,
	renderDdmGauge: renderDdmGauge,
	pill: pill
});
