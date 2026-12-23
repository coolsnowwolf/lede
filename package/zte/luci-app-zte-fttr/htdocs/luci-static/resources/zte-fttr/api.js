'use strict';
'require baseclass';
'require rpc';
'require ui';

var SVG_NS = 'http://www.w3.org/2000/svg';
var CSS_ID = 'zfttr-css-v1';

var callGetDashboard = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'get_dashboard',
	expect: { '': {} }
});

var callZmeshDashboard = rpc.declare({
	object: 'luci.zmesh',
	method: 'get_dashboard',
	expect: { '': {} }
});

function isGenericOnuName(val) {
	var s = String(val || '').trim();
	if (!s)
		return true;
	return /^(FTTR-ONU-\d+|ZTE[- ]FTTR[- ](Sub-)?ONU|Mesh Agent|ONU|已登记.*|-)$/i.test(s);
}

/* Dotted-quad IPv4 only */
function validIPv4(ip) {
	var s = String(ip == null ? '' : ip);
	return /^(0|[1-9]\d{0,2})(\.(0|[1-9]\d{0,2})){3}$/.test(s) &&
		s.split('.').every(function(o) { return Number(o) <= 255; });
}

/* Web UI of a slave: LuCI on ZWRT, / on stock firmware; '' when unknown */
function onuWebUrl(o) {
	var w = (o && o.web) || {};
	if (!validIPv4(w.ip))
		return '';
	return 'http://' + w.ip + (w.path === '/cgi-bin/luci/' ? '/cgi-bin/luci/' : '/');
}

function enrichDashboardWithZmesh(data, zmeshData) {
	if (!data || !Array.isArray(data.onus) || data.onus.length === 0)
		return data;

	var zNodes = (zmeshData && Array.isArray(zmeshData.nodes)) ? zmeshData.nodes : [];
	var remoteNodes = zNodes.filter(function(n) {
		return n && n.role !== 'controller' && n.role !== 'master';
	});
	var fttrNodes = remoteNodes.filter(function(n) {
		return n.backhaul_type === 'fttr' || n.fttr_merged === true;
	});
	var onlineOnus = data.onus.filter(function(o) { return o && o.online; });

	var bySn = {};
	var byOnuId = {};
	remoteNodes.forEach(function(n) {
		var sn = String(n.fttr_sn || n.gpon_sn || n.serial_number || '').trim().toUpperCase();
		if (sn)
			bySn[sn] = n;
		if (n.fttr_onu_id !== undefined && n.fttr_onu_id !== null && n.fttr_onu_id !== '')
			byOnuId[String(n.fttr_onu_id)] = n;
	});

	data.onus.forEach(function(o) {
		if (!o)
			return;
		var snUp = String(o.sn || '').trim().toUpperCase();
		var mn = (snUp && bySn[snUp]) ? bySn[snUp] :
			((o.onu_id >= 0 && byOnuId[String(o.onu_id)]) ? byOnuId[String(o.onu_id)] : null);
		if (!mn && o.online && onlineOnus.length === 1 && fttrNodes.length === 1)
			mn = fttrNodes[0];

		/* Address the Mesh agent reported (or zmesh resolved) wins */
		if (mn && validIPv4(mn.ip)) {
			var wPath = (o.web && o.web.path) || '/';
			if (mn.fttr_zwrt === true || mn.proto === 'zmesh-ext' || mn.proto === 'owrt-ubus')
				wPath = '/cgi-bin/luci/';
			o.web = { ip: String(mn.ip), path: wPath, source: 'mesh' };
		}

		var rawModel = String(o.model || '').trim();
		var zModel = mn ? String(mn.model || mn.product_name || '').trim() : '';
		var zCustomAlias = mn ? String(mn.custom_alias || '').trim() : '';
		var zFallbackName = mn ? String(mn.alias || mn.hostname || mn.name || '').trim() : '';

		if (!isGenericOnuName(zModel)) {
			if (isGenericOnuName(rawModel) ||
				(zModel.toUpperCase().indexOf(rawModel.toUpperCase()) >= 0 && zModel.length > rawModel.length)) {
				o.model = zModel;
			}
		} else if (isGenericOnuName(rawModel) && !isGenericOnuName(zFallbackName)) {
			o.model = zFallbackName;
		}

		var rawAlias = String(o.alias || '').trim();
		var hasCustomAlias = rawAlias && !isGenericOnuName(rawAlias) && rawAlias.toUpperCase() !== snUp;
		var realModel = !isGenericOnuName(o.model) ? String(o.model).trim() : '';

		if (hasCustomAlias) {
			o.display_name = rawAlias;
		} else if (zCustomAlias && !isGenericOnuName(zCustomAlias)) {
			o.display_name = zCustomAlias;
		} else if (realModel) {
			o.display_name = realModel;
		} else if (!isGenericOnuName(zFallbackName)) {
			o.display_name = zFallbackName;
		} else {
			o.display_name = rawAlias || o.sn || 'ONU';
		}
	});

	return data;
}

function getDashboard() {
	return Promise.all([
		callGetDashboard(),
		L.resolveDefault(callZmeshDashboard(), null)
	]).then(function(res) {
		return enrichDashboardWithZmesh(res[0], res[1]);
	});
}

var callSetGlobal = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_global',
	params: ['payload'],
	expect: { '': {} }
});

var callSetLoid = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_loid',
	params: ['payload'],
	expect: { '': {} }
});

var callGetMgmtLeases = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'get_mgmt_leases',
	expect: { '': {} }
});

var callSetMgmt = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_mgmt',
	params: ['payload'],
	expect: { '': {} }
});

var callSaveOnu = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'save_onu',
	params: ['payload'],
	expect: { '': {} }
});

var callDeleteOnu = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'delete_onu',
	params: ['payload'],
	expect: { '': {} }
});

var callOltAction = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'olt_action',
	params: ['payload'],
	expect: { '': {} }
});

function ensureCss() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = L.resource('zte-fttr/zte-fttr.css') + '?v=1.0.1';
	document.head.appendChild(link);
}

function svgEl(tag, attrs, children) {
	var el = document.createElementNS(SVG_NS, tag);
	if (attrs) {
		Object.keys(attrs).forEach(function(k) {
			if (attrs[k] !== null && attrs[k] !== undefined)
				el.setAttribute(k, String(attrs[k]));
		});
	}
	(children || []).forEach(function(c) {
		if (typeof c === 'string')
			el.appendChild(document.createTextNode(c));
		else if (c)
			el.appendChild(c);
	});
	return el;
}

function fmtDbm(v) {
	var n = (v === null || v === undefined || v === '') ? NaN : Number(v);
	return (isFinite(n) && n > -39.5) ? (n.toFixed(2) + ' dBm') : '--';
}

function fmtBytes(n) {
	var v = Number(n);
	if (!isFinite(v) || v <= 0) return '0 B';
	var u = ['B', 'KiB', 'MiB', 'GiB', 'TiB'], i = 0;
	while (v >= 1024 && i < u.length - 1) { v /= 1024; i++; }
	return (i === 0 ? v.toFixed(0) : v.toFixed(2)) + ' ' + u[i];
}

function opticalStroke(dbm, online, blocked) {
	if (!online || blocked) return 'var(--zfttr-err)';
	var n = Number(dbm);
	if (!isFinite(n)) return 'var(--zfttr-accent)';
	if (n >= -25.0) return 'var(--zfttr-ok)';
	if (n >= -28.0) return 'var(--zfttr-warn)';
	return 'var(--zfttr-err)';
}

/* Which path upstream from the slaves takes now, not which one was asked for */
var upstreamErrors = {
	'unsupported': '当前 RX hash 布局不支持',
	'fttr0_down': 'fttr0 未启用或未 UP',
	'client_isolate': '客户端隔离已开启',
	'no_driver': '驱动不支持',
	'inactive': '驱动已停用'
};

function upstreamPath(data) {
	var cfg = (data && data.config) || {};
	var olt = (data && data.olt) || {};

	if (olt.hw_upstream_active == null)
		return { tone: 'muted', text: '未知（服务未运行）' };
	if (olt.hw_upstream_active)
		return { tone: 'ok', text: 'NPU 硬件转发' };
	if (cfg.hw_upstream === true)
		return {
			tone: 'warn',
			text: '已开启但未生效，仍走 CPU（' +
				(upstreamErrors[olt.hw_upstream_error] || olt.hw_upstream_error || '原因未知') + '）'
		};
	return { tone: 'muted', text: 'CPU 转发' };
}

function pill(tone, text) {
	return E('span', { 'class': 'zfttr-pill zfttr-pill-' + tone }, [ String(text == null ? '' : text) ]);
}

/* Marker for levels zte-fttrd corrected from dBuW (30 dB high); raw levels in the tooltip */
function opticalFixMark(o) {
	if (!o || !o.onu_optical_fixed)
		return '';
	return E('span', {
		'class': 'zfttr-pill zfttr-pill-warn',
		'style': 'margin-left:5px;cursor:help;',
		'title': '该光猫按 1 µW 基准上报光功率（偏高 30 dB），已自动纠正。原始上报：收光 ' +
			fmtDbm(o.onu_rx_raw_dbm) + ' / 发光 ' + fmtDbm(o.onu_tx_raw_dbm)
	}, '已纠偏');
}

function upstreamWavelength(mode) {
	var m = String(mode || 'gpon').toLowerCase();
	if (m === 'xgpon' || m === 'xgspon' || m === '10gepon_sym')
		return '1270/1577nm';
	if (m === '10gepon_asym')
		return '1310/1577nm';
	return '1310/1490nm';
}

/* End-to-End SVG Topology: [运营商 OLT] ==上行 PON==> [G7615AV5 主网关] ==下行 FTTR==> [分光器] ==> [从光猫 #0..#15] */
function renderTopologySvg(data, selectedSn, onSelectOnu) {
	var up = data.upstream_pon || {};
	var olt = data.olt || {};
	var onus = Array.isArray(data.onus) ? data.onus : [];
	var rows = Math.max(1, onus.length);
	var height = Math.max(250, rows * 76 + 60);
	var midY = Math.round(height / 2);

	var svg = svgEl('svg', {
		'class': 'zfttr-topo-svg',
		'viewBox': '0 0 980 ' + height
	});

	/* 1. Upstream ISP OLT -> Master G7615AV5 */
	var upColor = up.online ? 'var(--zfttr-ok)' : 'var(--zfttr-warn)';
	svg.appendChild(svgEl('line', {
		x1: 165, y1: midY, x2: 270, y2: midY,
		stroke: upColor, 'stroke-width': 3,
		'stroke-dasharray': up.online ? null : '6,4'
	}));
	svg.appendChild(svgEl('text', {
		x: 217, y: midY - 10, 'text-anchor': 'middle',
		fill: 'var(--zfttr-muted)', 'font-size': 11
	}, [ (up.mode || 'gpon').toUpperCase() + ' ' + (up.online ? 'O5' : up.state || '离线') ]));
	svg.appendChild(svgEl('text', {
		x: 217, y: midY + 16, 'text-anchor': 'middle',
		fill: 'var(--zfttr-text)', 'font-size': 10.5
	}, [ 'RX ' + fmtDbm(up.rx_dbm) ]));

	/* ISP OLT Box */
	var upWaveTxt = upstreamWavelength(up.mode) + (up.chip ? (' · ' + up.chip) : '');
	svg.appendChild(svgEl('g', {}, [
		svgEl('rect', {
			x: 20, y: midY - 34, width: 145, height: 68, rx: 10,
			fill: 'var(--zfttr-surface)', stroke: upColor, 'stroke-width': 1.8
		}),
		svgEl('text', { x: 92, y: midY - 10, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 12.5, 'font-weight': 700 }, [ '运营商局端 OLT' ]),
		svgEl('text', { x: 92, y: midY + 8, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 11 }, [ up.wan_up ? ('WAN: ' + (up.wan_ip || '已拨通')) : '上联光纤接入' ]),
		svgEl('text', { x: 92, y: midY + 24, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 10.5 }, [ upWaveTxt ])
	]));

	/* 2. Master G7615AV5 Box */
	var oltColor = olt.laser_on ? 'var(--zfttr-accent)' : 'var(--zfttr-muted)';
	svg.appendChild(svgEl('g', {}, [
		svgEl('rect', {
			x: 270, y: midY - 44, width: 205, height: 88, rx: 12,
			fill: 'var(--zfttr-surface)', stroke: oltColor, 'stroke-width': 2.2
		}),
		svgEl('text', { x: 372, y: midY - 20, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 13, 'font-weight': 700 }, [ data.board_model || 'G7615AV5 主网关' ]),
		svgEl('text', { x: 372, y: midY - 2, 'text-anchor': 'middle', fill: 'var(--zfttr-accent)', 'font-size': 11, 'font-weight': 600 }, [ 'ZX279201 OLT + UX3326 (fttr0)' ]),
		svgEl('text', { x: 372, y: midY + 15, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 11 }, [ '1490nm TX: ' + fmtDbm(olt.tx_dbm) ]),
		svgEl('text', { x: 372, y: midY + 31, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 10.5 }, [ '0-CPU ZFP+0x0c | 在线 ' + (olt.online_count || 0) + ' 台' ])
	]));

	/* Trunk Fiber Master -> 1:N Optical Splitter */
	svg.appendChild(svgEl('line', {
		x1: 475, y1: midY, x2: 565, y2: midY,
		stroke: oltColor, 'stroke-width': 3,
		'stroke-dasharray': olt.laser_on ? null : '5,4'
	}));
	svg.appendChild(svgEl('g', {}, [
		svgEl('circle', { cx: 595, cy: midY, r: 28, fill: 'var(--zfttr-surface)', stroke: oltColor, 'stroke-width': 1.8 }),
		svgEl('text', { x: 595, y: midY + 4, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 11, 'font-weight': 700 }, [ '分光器' ])
	]));

	/* 3. Sub-ONU Nodes */
	if (onus.length === 0) {
		svg.appendChild(svgEl('line', {
			x1: 623, y1: midY, x2: 730, y2: midY,
			stroke: 'var(--zfttr-border-strong)', 'stroke-width': 2, 'stroke-dasharray': '5,5'
		}));
		svg.appendChild(svgEl('rect', {
			x: 730, y: midY - 30, width: 225, height: 60, rx: 10,
			fill: 'var(--zfttr-surface)', stroke: 'var(--zfttr-border-strong)', 'stroke-dasharray': '5,5'
		}));
		svg.appendChild(svgEl('text', {
			x: 842, y: midY + 4, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 12
		}, [ olt.laser_on ? '等待 FTTR 从光猫接入测距...' : '下行激光器已关闭' ]));
		return svg;
	}

	onus.forEach(function(o, idx) {
		var cy = Math.round(46 + idx * ((height - 92) / Math.max(1, onus.length - 1)));
		if (onus.length === 1) cy = midY;
		var stroke = opticalStroke(o.onu_rx_dbm !== null ? o.onu_rx_dbm : o.olt_rx_dbm, o.online, o.blocked);
		var isSel = selectedSn && selectedSn === o.sn;

		var pathD = 'M 623 ' + midY + ' C 675 ' + midY + ', 675 ' + cy + ', 725 ' + cy;
		svg.appendChild(svgEl('path', {
			d: pathD, fill: 'none', stroke: stroke, 'stroke-width': isSel ? 3 : 2,
			'stroke-dasharray': o.online ? null : '5,4'
		}));

		var distTxt = (o.online && o.distance_m > 0) ? (o.distance_m.toFixed(1) + 'm | ') : '';
		var pwrTxt = o.online ? (distTxt + fmtDbm(o.onu_rx_dbm !== null ? o.onu_rx_dbm : o.olt_rx_dbm)) : (o.blocked ? '已隔离' : '离线');
		var titleName = o.display_name || o.alias || o.sn || 'ONU';
		var subLabel = (o.model && o.model !== titleName) ? o.model : (o.sn || 'ONU');
		var g = svgEl('g', { 'class': 'zfttr-node-box' }, [
			svgEl('rect', {
				x: 725, y: cy - 28, width: 235, height: 56, rx: 9,
				fill: 'var(--zfttr-surface)', stroke: stroke,
				'stroke-width': isSel ? 2.8 : 1.8
			}),
			svgEl('text', { x: 738, y: cy - 7, fill: 'var(--zfttr-text)', 'font-size': 12.5, 'font-weight': 700 },
				[ (o.onu_id >= 0 ? ('#' + o.onu_id + ' ') : '') + titleName ]),
			svgEl('text', { x: 738, y: cy + 12, fill: 'var(--zfttr-muted)', 'font-size': 11 },
				[ subLabel + ' · ' + pwrTxt ])
		]);
		if (typeof onSelectOnu === 'function') {
			g.addEventListener('click', function() { onSelectOnu(o); });
		}
		svg.appendChild(g);
	});

	return svg;
}

function confirmModal(title, message, confirmLabel, onConfirm, onCancel) {
	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
	var cancelBtn = E('button', {
		'type': 'button',
		'class': 'btn zfttr-btn',
		'click': function() {
			if (typeof onCancel === 'function')
				onCancel();
			else
				ui.hideModal();
		}
	}, '取消');
	var okBtn = E('button', {
		'type': 'button',
		'class': 'btn zfttr-btn zfttr-btn-danger',
		'click': function() {
			errEl.style.display = 'none';
			okBtn.disabled = true;
			cancelBtn.disabled = true;
			var ret;
			try {
				ret = (typeof onConfirm === 'function') ? onConfirm() : null;
			} catch (e) {
				okBtn.disabled = false;
				cancelBtn.disabled = false;
				errEl.textContent = (e && e.message) ? e.message : String(e);
				errEl.style.display = '';
				return;
			}
			Promise.resolve(ret).then(function(res) {
				if (res && res.ok === false) {
					okBtn.disabled = false;
					cancelBtn.disabled = false;
					errEl.textContent = res.error || '操作失败';
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
			}).catch(function(err) {
				okBtn.disabled = false;
				cancelBtn.disabled = false;
				errEl.textContent = (err && err.message) ? err.message : String(err);
				errEl.style.display = '';
			});
		}
	}, confirmLabel || '确认');

	ui.showModal([ title || '操作确认' ], [
		E('div', { 'class': 'zfttr-modal' }, [
			errEl,
			E('p', { 'style': 'margin:0 0 14px;white-space:pre-line;line-height:1.55;' }, [ message || '' ]),
			E('div', { 'class': 'zfttr-actions button-row', 'style': 'justify-content:flex-end;margin-top:14px;' }, [
				cancelBtn,
				okBtn
			])
		])
	], 'cbi-modal');
}

return baseclass.extend({
	ensureCss: ensureCss,
	getDashboard: getDashboard,
	validIPv4: validIPv4,
	onuWebUrl: onuWebUrl,
	setGlobal: callSetGlobal,
	setLoid: callSetLoid,
	getMgmtLeases: callGetMgmtLeases,
	setMgmt: callSetMgmt,
	saveOnu: callSaveOnu,
	deleteOnu: callDeleteOnu,
	oltAction: callOltAction,
	fmtDbm: fmtDbm,
	fmtBytes: fmtBytes,
	pill: pill,
	upstreamPath: upstreamPath,
	opticalFixMark: opticalFixMark,
	confirmModal: confirmModal,
	renderTopologySvg: renderTopologySvg
});
