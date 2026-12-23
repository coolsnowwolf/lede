'use strict';
'require view';
'require form';
'require rpc';
'require uci';
'require ui';
'require zte-pon.api as api';

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ],
	reject: true
});

function commitPonAndNetUci() {
	return uci.changes().then(function(changes) {
		var pkgs = [];
		if (changes && Array.isArray(changes.network) && changes.network.length)
			pkgs.push('network');
		if (changes && Array.isArray(changes.pon) && changes.pon.length)
			pkgs.push('pon');
		return pkgs.reduce(function(p, pkg) {
			return p.then(function() { return callUciCommit(pkg); });
		}, Promise.resolve(null));
	});
}

function normalizeMacUpper(value) {
	if (!value)
		return '';
	var s = String(value).trim();
	if (!s)
		return '';
	var hex = s.replace(/[:-]/g, '').toUpperCase();
	if (!/^[0-9A-F]{12}$/.test(hex))
		return s.toUpperCase();
	return hex.match(/.{2}/g).join(':');
}

function findNetDeviceSections(ifname) {
	var out = [];
	var secs = uci.sections('network', 'device') || [];
	for (var i = 0; i < secs.length; i++) {
		if (secs[i] && secs[i].name === ifname)
			out.push(secs[i]);
	}
	return out;
}

function findActiveBareIfaceSections(ifname) {
	var out = [];
	var secs = uci.sections('network', 'interface') || [];
	for (var i = 0; i < secs.length; i++) {
		var s = secs[i];
		if (!s || !s.proto || s.proto === 'none')
			continue;
		if (s.disabled === '1' || s.disabled === 'true' || s.auto === '0' || s.auto === 'false')
			continue;
		var dev = s.device || (s.ifname ? String(s.ifname).trim().split(/\s+/)[0] : '');
		if (dev === ifname)
			out.push(s);
	}
	return out;
}

function validSn(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	if (/^[A-Za-z0-9]{4}[0-9A-Fa-f]{8}$/.test(s) || /^[0-9A-Fa-f]{16}$/.test(s))
		return true;
	return _('Enter a 12-character SN (e.g. STAR147BB740) or 16-character hex SN.');
}

function validDdmOffset(section_id, value) {
	if (value === null || value === undefined || value === '')
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	if (!/^[+-]?(?:\d+(?:\.\d{1,2})?|\.\d{1,2})$/.test(s))
		return _('Enter a numeric offset in dB between -20 and +20 (up to 2 decimal places).');
	var num = Number(s);
	if (!isFinite(num) || num < -20 || num > 20)
		return _('Offset must be between -20 and +20 dB.');
	return true;
}

function validMac(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	var hex = '';
	if (/^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$/.test(s) ||
	    /^([0-9A-Fa-f]{2}-){5}[0-9A-Fa-f]{2}$/.test(s)) {
		hex = s.replace(/[:-]/g, '');
	} else if (/^[0-9A-Fa-f]{12}$/.test(s)) {
		hex = s;
	} else {
		return _('Enter a valid unicast MAC address (e.g. AA:BB:CC:DD:EE:FF).');
	}
	if (/^0{12}$/.test(hex) || (parseInt(hex.slice(0, 2), 16) & 1) !== 0)
		return _('MAC address must be a non-zero unicast address.');
	return true;
}

function validIfname(section_id, value) {
	if (!value)
		return true;
	if (/^[a-zA-Z0-9_.-]{1,15}$/.test(value))
		return true;
	return _('Invalid Linux interface name (1–15 chars: letters, digits, _, ., -).');
}

function validHex6(section_id, value) {
	if (!value)
		return true;
	if (/^[0-9A-Fa-f]{6}$/.test(value))
		return true;
	return _('Enter exactly 6 hexadecimal digits (e.g. 111111).');
}

function validPsk(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	var lc = s.toLowerCase();
	if (lc === 'sn_sn' || lc === 'auto' || lc === 'zero' || lc === 'zeros')
		return true;
	if (/^[0-9A-Fa-f]{32}$/.test(s))
		return true;
	return _('Enter "sn_sn", "zero", or a 32-character hex key.');
}

function validOmcc(section_id, value) {
	if (!value)
		return true;
	var trimmed = String(value).trim();
	if (!trimmed)
		return true;
	var num = Number(trimmed);
	if (isFinite(num) && Math.floor(num) === num && num >= 0x80 && num <= 0xff)
		return true;
	return _('OMCC version must be between 0x80 and 0xff (e.g. 0xa0 or 0xb4).');
}

function validRegId(section_id, value) {
	if (!value)
		return true;
	if (value.length <= 36 || (/^[0-9A-Fa-f]{2,72}$/.test(value) && value.length % 2 === 0))
		return true;
	return _('Registration ID must be up to 36 ASCII characters or an even-length hex string (max 72 hex chars).');
}

function shortEquipId(model) {
	if (!model)
		return '';
	var parts = String(model).trim().split(/\s+/);
	var last = parts[parts.length - 1] || String(model);
	return last.slice(0, 20);
}

var PON_MODE_ORDER = [
	'xgpon',
	'gpon',
	'xgspon',
	'epon',
	'10gepon_asym',
	'10gepon_sym'
];

function ponModeChoiceLabel(mode) {
	var labels = {
		xgpon: _('XG-PON (10G Downstream / 2.5G Upstream)'),
		gpon: _('GPON (2.5G Downstream / 1.25G Upstream)'),
		xgspon: _('XGS-PON (10G Symmetric)'),
		epon: _('1G-EPON (1.25G Symmetric)'),
		'10gepon_asym': _('10G-EPON Asymmetric (10G / 1G)'),
		'10gepon_sym': _('10G-EPON Symmetric (10G / 10G)')
	};
	return labels[mode] || mode;
}

function normalizePonMode(value) {
	if (value === null || value === undefined)
		return '';
	var v = String(value).trim().toLowerCase();
	if (!v)
		return '';
	if (v === '0' || v === 'epon' || v === '1gepon' || v === 'epon-1g')
		return 'epon';
	if (v === '1' || v === '10gepon' || v === '10gepon_asym' || v === '10gepon-asym' || v === 'epon-10g' || v === 'xepon')
		return '10gepon_asym';
	if (v === '4' || v === '10gepon_sym' || v === '10gepon-sym')
		return '10gepon_sym';
	if (v === '6' || v === 'gpon' || v === '2.5g-gpon')
		return 'gpon';
	if (v === '7' || v === 'xgpon' || v === 'xg-pon' || v === '10gpon')
		return 'xgpon';
	if (v === '8' || v === 'xgspon' || v === 'xgs-pon')
		return 'xgspon';
	return v;
}

function resolveSupportedPonModes(data) {
	var caps = (data && data.capabilities) || {};
	var raw = Array.isArray(caps.supported_modes) ? caps.supported_modes : [];
	var allowed = {};
	for (var i = 0; i < raw.length; i++) {
		var norm = normalizePonMode(raw[i]);
		if (PON_MODE_ORDER.indexOf(norm) !== -1)
			allowed[norm] = true;
	}
	var ordered = [];
	for (var j = 0; j < PON_MODE_ORDER.length; j++) {
		var m = PON_MODE_ORDER[j];
		if (allowed[m])
			ordered.push(m);
	}
	if (ordered.length > 0)
		return ordered;
	return api.flagOn(caps.dual_bob)
		? [ 'xgpon', 'gpon', '10gepon_asym' ]
		: [ 'xgpon', '10gepon_asym' ];
}

function clampSupportedPonMode(mode, supportedModes) {
	var list = (Array.isArray(supportedModes) && supportedModes.length)
		? supportedModes
		: [ 'xgpon', '10gepon_asym' ];
	var norm = normalizePonMode(mode);
	if (norm && list.indexOf(norm) !== -1)
		return norm;
	var pref = (norm === 'epon' || norm === '10gepon_sym')
		? [ '10gepon_asym', 'epon', '10gepon_sym', 'xgpon', 'gpon', 'xgspon' ]
		: [ 'xgpon', 'gpon', 'xgspon', '10gepon_asym', 'epon', '10gepon_sym' ];
	for (var i = 0; i < pref.length; i++) {
		if (list.indexOf(pref[i]) !== -1)
			return pref[i];
	}
	return list[0];
}

return view.extend({
	statusData: null,
	loadError: null,
	supportedModes: null,
	modeWarnBanner: null,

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
			uci.load('pon'),
			uci.load('network')
		]).then(function(res) {
			if (!uci.get('pon', 'main'))
				uci.add('pon', 'pon', 'main');
			return res[0] || {};
		});
	},

	buildFactoryStrip: function(data) {
		var self = this;
		var fac = (data && data.factory) || {};
		var netdevs = (data && data.netdevs) || {};
		var ponName = (netdevs.pon && netdevs.pon.name) || 'pon';

		return E('section', { 'class': 'zpon-card' }, [
			this.loadError ? E('div', { 'class': 'zpon-pill zpon-pill-err', 'style': 'margin-bottom:10px;' },
				_('Error: %s').format(this.loadError)) : '',
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Hardware Identity & Quick Sync')),
					E('div', { 'class': 'zpon-card-sub' }, _('Leave any field blank to use the factory default or auto-detected value below'))
				]),
				E('div', { 'class': 'zpon-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'zpon-btn',
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							api.execMgrJson('sync-factory').then(function(res) {
								api.notify('info', _('Synced empty identity fields from factory MTD (SN: %s).').format((res && res.sn) || '-'));
								window.location.reload();
							}).catch(function(err) {
								btn.disabled = false;
								api.notify('error', _('Factory sync failed: %s').format(err && err.message ? err.message : String(err)));
							});
						}
					}, _('Fill Empty Fields from Factory')),
					E('button', {
						'type': 'button',
						'class': 'zpon-btn zpon-btn-primary',
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							/* Save and commit edited UCI fields before applying live. */
							Promise.resolve(self.handleSaveApply(ev)).then(function() {
								btn.disabled = false;
							}, function() {
								btn.disabled = false;
							});
						}
					}, _('Save & Apply'))
				])
			]),
			E('div', { 'class': 'zpon-hero-stats' }, [
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Factory Model')),
					E('div', { 'class': 'zpon-stat-val' }, fac.model || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Factory SN')),
					E('div', { 'class': 'zpon-stat-val' }, fac.sn || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Hardware Ver')),
					E('div', { 'class': 'zpon-stat-val' }, fac.hw_ver || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Vendor ID')),
					E('div', { 'class': 'zpon-stat-val' }, fac.vendor_id || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Factory MAC')),
					E('div', { 'class': 'zpon-stat-val' }, fac.mac || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Detected PON Netdev')),
					E('div', { 'class': 'zpon-stat-val' }, ponName)
				])
			])
		]);
	},

	render: function(data) {
		this.statusData = data || {};
		var fac = this.statusData.factory || {};
		var netdevs = this.statusData.netdevs || {};
		var caps = this.statusData.capabilities || {};
		var ponName = (netdevs.pon && netdevs.pon.name) || 'pon';
		var supportedModes = resolveSupportedPonModes(this.statusData);
		var dualBob = api.flagOn(caps.dual_bob);
		var defaultMode = clampSupportedPonMode(dualBob ? 'gpon' : 'xgpon', supportedModes);
		var rawSavedMode = uci.get('pon', 'main', 'mode');
		var normSavedMode = normalizePonMode(rawSavedMode);
		var hasUnsupportedSavedMode = !!(normSavedMode && supportedModes.indexOf(normSavedMode) === -1);
		var clampedSavedMode = hasUnsupportedSavedMode ? clampSupportedPonMode(normSavedMode, supportedModes) : '';
		var modeDesc;

		this.supportedModes = supportedModes;
		if (dualBob) {
			modeDesc = _('Select the optical line protocol matching your ISP OLT. Dual-module Combo optics detected (10G + 2.5G GPON).');
		} else if (supportedModes.length === 2 &&
		           supportedModes.indexOf('xgpon') !== -1 &&
		           supportedModes.indexOf('10gepon_asym') !== -1) {
			modeDesc = _('Select the optical line protocol matching your ISP OLT. Single-module 10G BOSA hardware (1577 nm / 1270 nm) supports XG-PON and 10G-EPON Asymmetric only.');
		} else {
			modeDesc = _('Select the optical line protocol matching your ISP OLT.');
		}

		var m = new form.Map('pon', _('PON Custom Parameters'),
			_('Configure optical mode, OLT credentials, ONU identity spoofing, and OMCI/OAM security options. Saving & Applying updates both the kernel driver and zte-pond live.'));

		var s = m.section(form.NamedSection, 'main', 'pon');
		s.anonymous = true;
		s.addremove = false;

		s.tab('general', _('Link & Hardware'));
		s.tab('auth', _('OLT Authentication'));
		s.tab('identity', _('ONU Identity'));
		s.tab('advanced', _('Security & Channel'));

		var o;

		/* Tab 1: Link & Hardware */
		o = s.taboption('general', form.Flag, 'enabled', _('PON Optical Master Switch'),
			_('Default on. When disabled, the optical TX laser stays off across reboots and zte-pond is not started. Toggle and click Save & Apply to apply changes.'));
		o.default = '1';
		o.rmempty = false;

		o = s.taboption('general', form.ListValue, 'mode', _('PON Operating Mode'), modeDesc);
		for (var mi = 0; mi < supportedModes.length; mi++) {
			var mKey = supportedModes[mi];
			o.value(mKey, ponModeChoiceLabel(mKey));
		}
		o.cfgvalue = function(section_id) {
			var v = form.ListValue.prototype.cfgvalue.apply(this, arguments);
			if (arguments.length >= 2)
				return v;
			if (v === null || v === undefined || v === '')
				return null;
			return normalizePonMode(v);
		};
		o.renderWidget = function(section_id, option_index, cfgvalue) {
			var displayVal = clampSupportedPonMode(cfgvalue || this.default, supportedModes);
			return form.ListValue.prototype.renderWidget.call(this, section_id, option_index, displayVal);
		};
		o.default = defaultMode;
		o.forcewrite = true;
		o.rmempty = false;

		o = s.taboption('general', form.Value, 'device', _('PON Network Interface'),
			_('Leave blank to auto-detect from Device Tree / sysfs (%s).').format(ponName));
		o.placeholder = ponName;
		o.validate = validIfname;
		o.rmempty = true;

		o = s.taboption('general', form.Flag, 'auto_calibrate', _('Auto-Apply BOSA Calibration'),
			_('Automatically program factory GN28L96/GN28L97 optical lookup tables over I2C on startup.'));
		o.default = '1';
		o.rmempty = false;

		o = s.taboption('general', form.Value, 'i2c_bus', _('Optical I2C Bus Override'),
			_('Optional I2C bus number (e.g. 0 or 1). Leave blank to auto-detect the DT i2c-pon bus.'));
		o.datatype = 'uinteger';
		o.placeholder = _('Auto-detect');
		o.rmempty = true;

		o = s.taboption('general', form.Value, 'ddm_rx_offset', _('RX Optical Power Offset (dB)'),
			_('Optional DDM display/OMCI compensation offset (-20 to +20 dB) to align raw SFF-8472 A2h readings with OEM or an optical power meter.'));
		o.placeholder = '0';
		o.default = '0';
		o.validate = validDdmOffset;
		o.rmempty = true;

		o = s.taboption('general', form.Value, 'ddm_tx_offset', _('TX Optical Power Offset (dB)'),
			_('Optional DDM display/OMCI compensation offset (-20 to +20 dB) to align raw SFF-8472 A2h readings with OEM or an optical power meter.'));
		o.placeholder = '0';
		o.default = '0';
		o.validate = validDdmOffset;
		o.rmempty = true;

		o = s.taboption('general', form.Value, 'ge_ports', _('Reported UNI GE Ports'),
			_('Number of PPTP Ethernet UNI ports advertised to the OLT over OMCI (1–8).'));
		o.datatype = 'range(1,8)';
		o.placeholder = '4';
		o.rmempty = true;

		/* Tab 2: OLT Authentication */
		o = s.taboption('auth', form.Value, 'serial_number', _('PON Serial Number (SN)'),
			_('12-character ASCII+Hex (e.g. STAR147BB740) or 16-digit Hex. Blank uses factory SN.'));
		o.placeholder = fac.sn || 'STAR147BB740';
		o.validate = validSn;
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'macaddr', _('PON MAC Address'),
			_('Custom ONU MAC address for ISP OLT / EPON / IPoE MAC authentication (e.g. AA:BB:CC:DD:EE:FF). Stored in /etc/config/network (device %s); blank uses factory MAC.').format(ponName));
		o.placeholder = fac.mac || 'AA:BB:CC:DD:EE:FF';
		o.validate = validMac;
		o.rmempty = true;
		o.resolvePonDev = function(section_id) {
			var devOpt = this.map ? this.map.lookupOption('device', section_id) : null;
			var uiDev = devOpt && devOpt[0] ? devOpt[0].formvalue(section_id) : null;
			var dev = (uiDev && String(uiDev).trim()) || uci.get('pon', section_id, 'device') || ponName || 'pon';
			return String(dev).trim() || 'pon';
		};
		o.cfgvalue = function(section_id) {
			var dev = String(uci.get('pon', section_id, 'device') || ponName || 'pon').trim() || 'pon';
			var devSecs = findNetDeviceSections(dev);
			for (var i = devSecs.length - 1; i >= 0; i--) {
				if (devSecs[i].macaddr)
					return devSecs[i].macaddr;
			}
			var ifSecs = findActiveBareIfaceSections(dev);
			for (var j = ifSecs.length - 1; j >= 0; j--) {
				if (ifSecs[j].macaddr)
					return ifSecs[j].macaddr;
			}
			return uci.get('pon', section_id, 'macaddr') || uci.get('pon', section_id, 'pon_mac') || '';
		};
		o.write = function(section_id, formvalue) {
			var dev = this.resolvePonDev(section_id);
			var mac = normalizeMacUpper(formvalue);
			var devSecs = findNetDeviceSections(dev);
			var sid;
			if (devSecs.length > 0) {
				for (var i = 0; i < devSecs.length - 1; i++)
					uci.unset('network', devSecs[i]['.name'], 'macaddr');
				sid = devSecs[devSecs.length - 1]['.name'];
			} else {
				sid = uci.add('network', 'device');
				uci.set('network', sid, 'name', dev);
			}
			uci.set('network', sid, 'macaddr', mac);
			var ifSecs = findActiveBareIfaceSections(dev);
			for (var j = 0; j < ifSecs.length; j++) {
				if (ifSecs[j].macaddr)
					uci.unset('network', ifSecs[j]['.name'], 'macaddr');
			}
			uci.unset('pon', section_id, 'macaddr');
			uci.unset('pon', section_id, 'pon_mac');
		};
		o.remove = function(section_id) {
			var dev = this.resolvePonDev(section_id);
			var oldDev = String(uci.get('pon', section_id, 'device') || ponName || 'pon').trim() || 'pon';
			var names = (dev === oldDev) ? [ dev ] : [ dev, oldDev ];
			for (var n = 0; n < names.length; n++) {
				var devSecs = findNetDeviceSections(names[n]);
				for (var i = 0; i < devSecs.length; i++)
					uci.unset('network', devSecs[i]['.name'], 'macaddr');
				var ifSecs = findActiveBareIfaceSections(names[n]);
				for (var j = 0; j < ifSecs.length; j++) {
					if (ifSecs[j].macaddr)
						uci.unset('network', ifSecs[j]['.name'], 'macaddr');
				}
			}
			uci.unset('pon', section_id, 'macaddr');
			uci.unset('pon', section_id, 'pon_mac');
		};

		o = s.taboption('auth', form.Value, 'loid', _('LOID (Logical ONU ID)'),
			_('ISP Logical ONU Identifier for OMCI ME 256 / CTC OAM authentication (max 24 chars).'));
		o.datatype = 'maxlength(24)';
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'loid_password', _('LOID Password'),
			_('Optional LOID password paired with the LOID above (max 12 chars).'));
		o.password = true;
		o.datatype = 'maxlength(12)';
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'registration_id', _('Registration ID / PLOAM Password'),
			_('XG-PON/XGS-PON Registration ID (up to 36 ASCII or 72 hex chars) or GPON 10-byte PLOAM password.'));
		o.password = true;
		o.validate = validRegId;
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'operator_id', _('Operator ID (OMCI ME 256)'),
			_('4-character operator code reported in OMCI ONU-2G / CTC attributes (e.g. CTC, CMCC, CUCC).'));
		o.datatype = 'maxlength(4)';
		o.placeholder = 'CTC';
		o.rmempty = true;

		/* Tab 3: ONU Identity & Spoofing */
		o = s.taboption('identity', form.Value, 'vendor_id', _('Vendor ID (4 ASCII chars)'),
			_('Reported in OMCI ME 256 Vendor ID. Blank derives from first 4 chars of SN or factory MTD.'));
		o.datatype = 'rangelength(4,4)';
		o.placeholder = fac.vendor_id || 'ZTEG';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'equipment_id', _('Equipment ID / Model'),
			_('Reported in OMCI ME 257 Equipment ID (max 20 chars).'));
		o.datatype = 'maxlength(20)';
		o.placeholder = shortEquipId(fac.model) || 'ZX279133-ONU';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'hardware_version', _('Hardware Version'),
			_('Reported in OMCI ME 256 Version attribute (max 14 chars).'));
		o.datatype = 'maxlength(14)';
		o.placeholder = fac.hw_ver || 'V1.1';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'software_version_a', _('Software Version (Bank A)'),
			_('Active Software Image ME 7 version string (max 14 chars).'));
		o.datatype = 'maxlength(14)';
		o.placeholder = 'V6.0.10P1N1';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'software_version_b', _('Software Version (Bank B)'),
			_('Standby Software Image ME 7 version string (max 14 chars).'));
		o.datatype = 'maxlength(14)';
		o.placeholder = 'V6.0.10P1N1';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'omcc_version', _('OMCC Protocol Version'),
			_('OMCI ME 257 OMCC version (GPON/XG-PON/XGS-PON only; unused in EPON. Blank = Auto: 0xa0 for GPON, 0xb4 for XG-PON/XGS-PON).'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.value('', _('Auto (Mode Default)'));
		o.value('0x86', '0x86 (ITU-T G.984/G.988 Baseline Only)');
		o.value('0xa0', '0xa0 (ITU-T G.988 Base / GPON)');
		o.value('0xb0', '0xb0 (G.988 Extended)');
		o.value('0xb4', '0xb4 (G.988 XG-PON / XGS-PON)');
		o.value('0xc0', '0xc0 (G.988 Extended v2)');
		o.validate = validOmcc;
		o.rmempty = true;

		o = s.taboption('identity', form.ListValue, 'oam_operator', _('EPON OAM Profile'),
			_('Extended OAM dialect used when operating in EPON / 10G-EPON mode.'));
		o.depends('mode', 'epon');
		o.depends('mode', '10gepon_asym');
		o.depends('mode', '10gepon_sym');
		o.value('ctc', _('China Telecom (CTC)'));
		o.value('cmcc', _('China Mobile (CMCC)'));
		o.value('cucc', _('China Unicom (CUCC)'));
		o.value('standard', _('IEEE 802.3ah Standard'));
		o.default = 'ctc';
		o.rmempty = true;

		o = s.taboption('identity', form.ListValue, 'epon_auth_mode', _('EPON Authentication Mode'),
			_('Controls CTC Extended OAM 0x05 authentication. Auto sends LOID when set or declines with NAK when empty; MAC-only keeps CTC Churning/VLAN active while skipping LOID auth and 60s silence.'));
		o.depends('mode', 'epon');
		o.depends('mode', '10gepon_asym');
		o.depends('mode', '10gepon_sym');
		o.value('auto', _('Auto (LOID if configured, else MAC NAK)'));
		o.value('loid', _('CTC LOID + Password'));
		o.value('mac', _('MAC-only (skip CTC LOID & 60s silence)'));
		o.default = 'auto';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'ctc_oui', _('EPON Extended OAM OUI'),
			_('3-byte Organizationally Unique Identifier in hex (e.g. 111111 for CTC).'));
		o.depends('mode', 'epon');
		o.depends('mode', '10gepon_asym');
		o.depends('mode', '10gepon_sym');
		o.placeholder = '111111';
		o.validate = validHex6;
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'onu_model', _('EPON Short Model (c7/0001)'),
			_('Optional 4-byte ONU_Model reported in CTC Extended OAM c7/0001 (e.g. 769E for TEWA-769E). Blank uses the first 4 bytes of Equipment ID; CTC 3.0 always reports full Equipment ID in Extended_Model.'));
		o.depends('mode', 'epon');
		o.depends('mode', '10gepon_asym');
		o.depends('mode', '10gepon_sym');
		o.datatype = 'maxlength(4)';
		o.placeholder = '769E';
		o.rmempty = true;

		/* Tab 4: Security & Channel */
		o = s.taboption('advanced', form.Flag, 'disable_enhanced_security', _('Disable Enhanced Security (ME 332)'),
			_('Only enable for legacy OLTs that fail OMCI Enhanced Security Control handshake.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.default = '0';
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'enh_sec_mode', _('Enhanced Security Handshake Mode'),
			_('Auto negotiates ITU-T G.988 AES-CMAC-128 (16-byte), Huawei MA5800 HMAC-SHA-256, and 17-byte ZTE OLT formats.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.value('auto', _('Auto (Recommended)'));
		o.value('itu-hmac-sha256', _('ITU-HMAC-SHA256 (Huawei MA5800 Compatible)'));
		o.value('itu', _('Standard ITU-T G.988 (16-byte)'));
		o.value('zte', _('ZTE OLT Compatibility (17-byte)'));
		o.default = 'auto';
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'enh_sec_psk', _('Enhanced Security PSK'),
			_('Pre-shared key source: "sn_sn" (default), "zero", or 32-char hex string.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.password = true;
		o.placeholder = 'sn_sn';
		o.validate = validPsk;
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'omci_tx_mode', _('Kernel OMCI TX Channel'),
			_('Low-level ZX279133 OMCI transmission path. Keep Dual Auto unless debugging OLT quirks.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.value('5', _('5 — Dual Auto (Recommended)'));
		o.value('0', _('0 — Native Hardware FIFO'));
		o.value('1', _('1 — UGEM DMA Ring'));
		o.value('2', _('2 — Hybrid Mirror'));
		o.default = '5';
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'omci_ik_mode', _('OMCI Integrity Key (IK) Activation'),
			_('Timing for enabling AES-CMAC OMCI integrity key after PLOAM Key_Report.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.value('1', _('1 — Activate After Next TX (Recommended)'));
		o.value('0', _('0 — Activate Immediately'));
		o.value('2', _('2 — Delayed Compatibility'));
		o.default = '1';
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'mcast_gem', _('Multicast GEM Ports'),
			_('How to admit the multicast GEM ports the OLT provisions. Auto admits a port when a dedicated VLAN sub-interface, the bare PON port, or an active IPTV IGMP group uses it; switch to On when IPTV shares a unicast VLAN without an OLT-provisioned MVLAN.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.value('auto', _('Auto (Admit While Received)'));
		o.value('on', _('On (Always Admit)'));
		o.value('off', _('Off (Never Admit)'));
		o.default = 'auto';
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'mgmt_vlan', _('FTTR Management VLAN'),
			_('Management VLAN provisioned by the FTTR master over OMCI. Auto accepts it only with pon.main.fttr_slave = 1. When accepted, interface pon_mgmt comes up on pon.VID for SSH and LuCI, separate from the user LAN. Any OLT also accepts an operator OLT\'s management VLAN and starts a DHCP client on it.'));
		o.depends('mode', 'gpon');
		o.depends('mode', 'xgpon');
		o.depends('mode', 'xgspon');
		o.value('auto', _('Auto (ZWRT FTTR Master and fttr_slave = 1)'));
		o.value('off', _('Off (Ignore)'));
		o.value('any', _('Any OLT'));
		o.default = 'auto';
		o.rmempty = true;

		var self = this;
		self.modeWarnBanner = hasUnsupportedSavedMode ? E('div', { 'class': 'zpon-modal-banner is-warn zpon-card-banner' }, [
			E('strong', {}, _('Unsupported PON Mode in Current Config')),
			E('span', {}, _('Saved mode "%s" is not supported by this device\'s optical transceiver and has been switched to "%s". Click "Save & Apply" to update the configuration.').format(
				ponModeChoiceLabel(normSavedMode),
				ponModeChoiceLabel(clampedSavedMode)
			))
		]) : null;

		return m.render().then(function(mapNode) {
			return E('div', { 'class': 'zpon-root' }, [
				self.buildFactoryStrip(self.statusData),
				E('div', { 'class': 'zpon-card' }, [
					self.modeWarnBanner || '',
					mapNode
				])
			]);
		});
	},

	handleSave: function(ev) {
		var self = this;
		return view.prototype.handleSave.apply(this, arguments).then(function(res) {
			if (self.modeWarnBanner && self.supportedModes) {
				var cur = normalizePonMode(uci.get('pon', 'main', 'mode'));
				if (!cur || self.supportedModes.indexOf(cur) !== -1)
					self.modeWarnBanner.style.display = 'none';
			}
			return res;
		});
	},

	handleSaveApply: function(ev, mode) {
		return this.handleSave(ev).then(function() {
			/*
			 * Commit changed 'network' (PON device MAC) and 'pon' packages via
			 * ubus uci.commit instead of uci.apply() to avoid rpcd's 90s rollback
			 * timer and duplicate ucitrack reload races.
			 */
			return commitPonAndNetUci();
		}).then(function() {
			return ui.changes.init();
		}).then(function() {
			return api.execMgr('apply');
		}).then(function() {
			api.notify('info', _('PON parameters saved and applied live.'));
		}).catch(function(err) {
			api.notify('error', _('Failed to apply PON parameters: %s').format(err && err.message ? err.message : String(err)));
		});
	}
});
