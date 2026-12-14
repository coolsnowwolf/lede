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

var callSetGlobal = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_global',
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

function pill(tone, text) {
	return E('span', { 'class': 'zfttr-pill zfttr-pill-' + tone }, text);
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
		svgEl('text', { x: 595, y: midY - 3, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 11, 'font-weight': 700 }, [ '1:' + Math.max(4, onus.length) ]),
		svgEl('text', { x: 595, y: midY + 12, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 10 }, [ '分光器' ])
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
		var g = svgEl('g', { 'class': 'zfttr-node-box' }, [
			svgEl('rect', {
				x: 725, y: cy - 28, width: 235, height: 56, rx: 9,
				fill: 'var(--zfttr-surface)', stroke: stroke,
				'stroke-width': isSel ? 2.8 : 1.8
			}),
			svgEl('text', { x: 738, y: cy - 7, fill: 'var(--zfttr-text)', 'font-size': 12.5, 'font-weight': 700 },
				[ (o.onu_id >= 0 ? ('#' + o.onu_id + ' ') : '') + (o.alias || o.sn) ]),
			svgEl('text', { x: 738, y: cy + 12, fill: 'var(--zfttr-muted)', 'font-size': 11 },
				[ (o.model || 'ONU') + ' · ' + pwrTxt ])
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

	ui.showModal(title || '操作确认', [
		E('div', { 'class': 'zfttr-modal' }, [
			errEl,
			E('p', { 'style': 'margin:0 0 14px;white-space:pre-line;line-height:1.55;' }, message || ''),
			E('div', { 'class': 'zfttr-actions button-row', 'style': 'justify-content:flex-end;margin-top:14px;' }, [
				cancelBtn,
				okBtn
			])
		])
	], 'cbi-modal');
}

return baseclass.extend({
	ensureCss: ensureCss,
	getDashboard: callGetDashboard,
	setGlobal: callSetGlobal,
	saveOnu: callSaveOnu,
	deleteOnu: callDeleteOnu,
	oltAction: callOltAction,
	fmtDbm: fmtDbm,
	fmtBytes: fmtBytes,
	pill: pill,
	confirmModal: confirmModal,
	renderTopologySvg: renderTopologySvg
});
