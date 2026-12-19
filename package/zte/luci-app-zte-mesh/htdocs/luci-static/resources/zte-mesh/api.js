'use strict';
'require baseclass';
'require form';
'require rpc';
'require uci';
'require ui';

var SVG_NS = 'http://www.w3.org/2000/svg';
var XLINK_NS = 'http://www.w3.org/1999/xlink';
var CSS_ID = 'zmesh-css-v5';
var ouiPromise = null;

var FALLBACK_ROUTER_SVG = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
	'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#2563eb" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round">' +
	'<rect x="2.5" y="13" width="19" height="7" rx="2"/>' +
	'<path d="M6.5 16.5h.01M10 16.5h.01M14.5 16.5h3.5M6.5 13V7.5M17.5 13V7.5"/>' +
	'<path d="M9.5 6.8a4 4 0 0 1 5 0M7.5 4.5a7 7 0 0 1 9 0"/></svg>'
);
var FALLBACK_ZTE_SVG = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
	'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24">' +
	'<path fill="#0066cc" d="M1.4 7.6h6.8v1.7L3.6 15h4.7v1.7H1.3v-1.7L5.9 9.3H1.4V7.6zm7.7 0h7v1.7h-2.6v7.4h-1.8V9.3H9.1V7.6zm8 0h5.6v1.7h-3.8v1.9h3.4v1.6h-3.4v2.2h3.9v1.7h-5.7V7.6z"/></svg>'
);
var FALLBACK_CLIENT_SVG = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
	'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#64748b" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round">' +
	'<rect x="1.5" y="4" width="14" height="11" rx="1.5"/>' +
	'<path d="M8.5 15v4m-4 0h8M2 12h13"/>' +
	'<rect x="18" y="3" width="4.5" height="17" rx="1"/>' +
	'<path d="M19.7 6h1.1m-1.1 3h1.1m-.55 7.5h.01"/></svg>'
);

function ouiIconUrl(file) {
	return L.resource('oui', file);
}

function meshIconUrl(file) {
	return L.resource('zte-mesh', file);
}

function ensureOUI() {
	if (typeof window === 'undefined' || typeof document === 'undefined')
		return Promise.resolve(null);
	if (window.luciOUI && (typeof window.luciOUI.resolve === 'function' || typeof window.luciOUI.decorate === 'function'))
		return Promise.resolve(window.luciOUI);
	if (!ouiPromise) {
		ouiPromise = Promise.all([
			L.resolveDefault(uci.load('oui'), null),
			new Promise(function(resolve) {
				if (window.luciOUI) {
					resolve(window.luciOUI);
					return;
				}
				var script = document.createElement('script');
				script.src = L.resource('oui', 'oui.js') + '?v=11';
				script.onload = function() { resolve(window.luciOUI || null); };
				script.onerror = function() { resolve(null); };
				document.head.appendChild(script);
			})
		]).then(function(res) {
			var oui = res[1];
			if (oui && typeof oui.setDevices === 'function') {
				try {
					oui.setDevices(uci.sections('oui', 'device'));
				} catch (e) {}
			}
			return oui;
		});
	}
	return ouiPromise;
}

function setSvgImageHref(imgEl, src, fallbackSrc) {
	if (!imgEl || !src)
		return;
	if (fallbackSrc) {
		imgEl._zmeshFallback = fallbackSrc;
		if (!imgEl._zmeshErrBound) {
			imgEl._zmeshErrBound = true;
			imgEl.addEventListener('error', function() {
				var fb = imgEl._zmeshFallback;
				if (!fb || imgEl.getAttribute('href') === fb)
					return;
				imgEl.setAttribute('href', fb);
				try {
					imgEl.setAttributeNS(XLINK_NS, 'xlink:href', fb);
				} catch (e) {}
			});
		}
	}
	imgEl.setAttribute('href', src);
	try {
		imgEl.setAttributeNS(XLINK_NS, 'xlink:href', src);
	} catch (e) {}
}

function normalizeResolvedSvgSrc(src) {
	if (!src || typeof src !== 'string')
		return '';
	if (/\/zte\.svg(?:$|\?)/.test(src))
		return meshIconUrl('zte.svg');
	if (/\/router\.svg(?:$|\?)/.test(src))
		return meshIconUrl('router.svg');
	return src;
}

function resolveRouterInitialIcon(n, isZteNode) {
	if (isZteNode)
		return { src: meshIconUrl('zte.svg'), fallback: FALLBACK_ZTE_SVG };
	var hay = String((n.proto || '') + ' ' + (n.vendor || '') + ' ' + (n.oem_name || '') + ' ' + (n.model || '')).toLowerCase();
	var vendorMap = [
		[ /tp-?link|tplink|tl-|archer|deco/, 'tplink.svg' ],
		[ /xiaomi|miwifi|redmi/, 'xiaomi.svg' ],
		[ /huawei/, 'huawei.svg' ],
		[ /honor/, 'honor.svg' ],
		[ /asus|zenwifi/, 'asus.svg' ],
		[ /netgear/, 'netgear.svg' ],
		[ /linksys/, 'linksys.svg' ],
		[ /ubiquiti|unifi/, 'ubiquiti.svg' ],
		[ /nokia/, 'nokia.svg' ]
	];
	for (var i = 0; i < vendorMap.length; i++) {
		if (vendorMap[i][0].test(hay))
			return { src: ouiIconUrl(vendorMap[i][1]), fallback: FALLBACK_ROUTER_SVG };
	}
	return { src: meshIconUrl('router.svg'), fallback: FALLBACK_ROUTER_SVG };
}

function resolveSvgViaOUI(oui, entry) {
	if (!oui || !entry || !entry.mac)
		return;
	var isRouter = !!(entry.opts && entry.opts.isRouter);
	var fallback = entry.fallback || (isRouter ? FALLBACK_ROUTER_SVG : FALLBACK_CLIENT_SVG);

	if (typeof oui.resolve === 'function') {
		oui.resolve(entry.mac, entry.opts).then(function(res) {
			if (!res || !res.src)
				return;
			var src = normalizeResolvedSvgSrc(res.src);
			if (isRouter && !res.override && (/\/(?:router|computer)\.svg(?:$|\?)/.test(src)))
				return;
			setSvgImageHref(entry.el, src, fallback);
		});
		return;
	}

	if (typeof oui.decorate !== 'function' || typeof document === 'undefined')
		return;

	var probe = document.createElement('div');
	try {
		oui.decorate(probe, entry.mac, false);
	} catch (e) {
		return;
	}
	var pImg = probe.querySelector('img');
	if (!pImg)
		return;

	function applySrc() {
		var raw = pImg.getAttribute('src') || pImg.src || '';
		if (!raw)
			return false;
		var isGeneric = /\/computer\.svg(?:$|\?)/.test(raw);
		if (isRouter && isGeneric)
			return false;
		var src = normalizeResolvedSvgSrc(raw);
		setSvgImageHref(entry.el, src, fallback);
		return !isGeneric;
	}

	if (applySrc())
		return;

	if (typeof MutationObserver === 'function') {
		var obs = new MutationObserver(function() {
			if (applySrc()) {
				obs.disconnect();
				clearTimeout(timer);
			}
		});
		obs.observe(pImg, { attributes: true, attributeFilter: [ 'src' ] });
		var timer = setTimeout(function() {
			obs.disconnect();
		}, 5000);
	}
}

function decorateOUI(el, mac, opts) {
	if (!el)
		return;
	ensureOUI().then(function(oui) {
		if (oui && typeof oui.decorate === 'function')
			oui.decorate(el, mac, opts || false);
	});
}

var callGetDashboard = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'get_dashboard',
	expect: { '': {} }
});

var callGetConfig = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'get_config',
	expect: { '': {} }
});

var callGetDiag = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'get_diag',
	expect: { '': {} }
});

var callSaveQuick = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'save_quick',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callSaveNodeOverride = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'save_node_override',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callSaveAdvanced = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'save_advanced',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callMeshAction = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'mesh_action',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callClientAction = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'client_action',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callNodeUpgrade = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'node_upgrade',
	params: [ 'payload' ],
	expect: { '': {} }
});

var callUpgradeStatus = rpc.declare({
	object: 'luci.zte_mesh',
	method: 'upgrade_status',
	expect: { '': {} }
});

function ensureCss() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = L.resource('zte-mesh/zte-mesh.css') + '?v=3.0.0-r7';
	document.head.appendChild(link);
}

function svgEl(tag, attrs, children) {
	var el = document.createElementNS(SVG_NS, tag);
	Object.keys(attrs || {}).forEach(function(k) {
		if (attrs[k] !== null && attrs[k] !== undefined)
			el.setAttribute(k, String(attrs[k]));
	});
	(children || []).forEach(function(c) {
		if (typeof c === 'string')
			el.appendChild(document.createTextNode(c));
		else if (c)
			el.appendChild(c);
	});
	return el;
}

function pill(tone, text) {
	return E('span', { 'class': 'zmesh-pill zmesh-pill-' + tone }, text);
}

function formatHostUrl(ip, path) {
	var s = String(ip || '').trim();
	if (!s || s === '0.0.0.0' || s === '::' || s === 'DHCP' || s.indexOf('L2-') === 0)
		return '';
	var proto = (typeof window !== 'undefined' && window.location && window.location.protocol === 'https:') ? 'https://' : 'http://';
	var suffix = path || '/cgi-bin/luci/admin/network/zte-mesh';
	if (/^(?:[0-9]{1,3}\.){3}[0-9]{1,3}$/.test(s)) {
		var parts = s.split('.');
		for (var i = 0; i < 4; i++) {
			if (Number(parts[i]) > 255)
				return '';
		}
		return proto + s + suffix;
	}
	if (/^[0-9a-fA-F:]+$/.test(s) && s.indexOf(':') >= 0)
		return proto + '[' + s + ']' + suffix;
	return '';
}

function formatControllerUrl(ip) {
	return formatHostUrl(ip, '/cgi-bin/luci/admin/network/zte-mesh');
}

function roleLabel(role) {
	if (role === 'master')
		return '有线主路由';
	if (role === 'controller' || role === 'main')
		return '主路由';
	if (role === 'agent' || role === 'slave')
		return '子节点';
	if (role === 'unconfigured')
		return '未配置';
	return role || 'Controller';
}

function archLabel(arch) {
	var map = {
		'zwrt_hybrid': '混合模式',
		'zte_oem_1905': '中兴 Mesh 兼容',
		'easymesh_std': '标准 EasyMesh',
		'openwrt_batman': 'B.A.T.M.A.N. Advanced',
		'openwrt_roam': 'usteer / DAWN 协同'
	};
	return map[arch] || '混合模式';
}

function isOemStockProto(proto) {
	return (proto === 'zte-1905' || proto === 'tplink-easymesh' ||
		proto === 'ext-ap' || proto === 'easymesh');
}

function protoTag(node) {
	if (node.is_fttr_onu || node.proto === 'fttr-omci')
		return 'FTTR';
	if (node.proto === 'tplink-easymesh')
		return 'TP-Link 易展';
	if (node.proto === 'ext-ap')
		return '第三方有线 AP';
	if (node.proto === 'zte-1905')
		return '中兴 Mesh';
	if (node.proto === 'easymesh')
		return 'EasyMesh';
	return 'ZWRT · ' + String(node.driver || 'mt76').toUpperCase();
}

function backhaulLabel(bh) {
	if (bh === 'fttr')
		return 'FTTR 光回程';
	if (bh === 'wired')
		return '有线回程';
	if (bh === 'mwds')
		return 'MWDS 无线回程';
	if (bh === 'wds')
		return 'WDS 无线回程';
	return '802.11s 无线回程';
}

function backhaulStyle(node, online) {
	var bh = node.backhaul_type;
	if (node.blocked) {
		return {
			color: 'var(--zmesh-err)',
			dash: '4,4',
			label: '光路已隔离'
		};
	}
	if (online === false) {
		return {
			color: 'var(--zmesh-muted)',
			dash: '4,4',
			label: '节点离线'
		};
	}
	if (node.need_re_pair) {
		return {
			color: 'var(--zmesh-warn)',
			dash: '5,3',
			label: '待重同步新密码'
		};
	}
	if (bh === 'fttr') {
		var weak = (node.optical_health && node.optical_health.level === 'warn') ||
			   (node.onu_rx_dbm !== null && node.onu_rx_dbm !== undefined && Number(node.onu_rx_dbm) < -25.0);
		return {
			color: weak ? 'var(--zmesh-warn)' : 'var(--zmesh-cyan)',
			dash: null,
			label: weak ? 'FTTR 弱光预警' : 'FTTR 光回程'
		};
	}
	if (bh === 'wired') {
		return {
			color: 'var(--zmesh-ok)',
			dash: null,
			label: '有线回程'
		};
	}
	return {
		color: 'var(--zmesh-purple)',
		dash: '6,4',
		label: backhaulLabel(bh)
	};
}

function formatSpeedShort(mbps) {
	var v = Number(mbps || 0);
	if (!isFinite(v) || v <= 0)
		return '';
	if (v >= 9500) return '10G';
	if (v >= 4500) return '5G';
	if (v >= 2300) return '2.5G';
	if (v >= 950 && v <= 1050) return '1G';
	return Math.round(v) + 'M';
}

function formatWifiSpeedShort(mbps) {
	var v = Number(mbps || 0);
	if (!isFinite(v) || v <= 0)
		return '';
	return Math.round(v) + 'M';
}

function truncStr(str, maxChars) {
	var s = String(str || '');
	if (s.length <= maxChars)
		return s;
	return s.slice(0, Math.max(1, maxChars - 1)) + '…';
}

function approxTextPx(str, fontSize) {
	var s = String(str || '');
	var w = 0;
	for (var i = 0; i < s.length; i++)
		w += (s.charCodeAt(i) > 127) ? fontSize * 0.96 : fontSize * 0.58;
	return Math.ceil(w);
}

function truncPx(str, maxPx, fontSize) {
	var s = String(str || '');
	if (approxTextPx(s, fontSize) <= maxPx)
		return s;
	var ellPx = fontSize * 0.85;
	var w = 0;
	var out = '';
	for (var i = 0; i < s.length; i++) {
		var cw = (s.charCodeAt(i) > 127) ? fontSize * 0.96 : fontSize * 0.58;
		if (w + cw + ellPx > maxPx)
			break;
		w += cw;
		out += s.charAt(i);
	}
	return (out || s.slice(0, 1)) + '…';
}

function renderMeshTopologySvg(nodes, onSelectNode) {
	var list = Array.isArray(nodes) ? nodes : [];
	if (!list.length)
		return svgEl('svg', {
			'class': 'zmesh-topo-svg',
			'width': '720',
			'height': '180',
			'viewBox': '0 0 720 180',
			'preserveAspectRatio': 'xMidYMid meet',
			'data-natural-w': '720',
			'data-natural-h': '180',
			'style': '--zmesh-topo-w:720px;aspect-ratio:720/180;'
		});

	var NODE_W = 268, NODE_H = 100;
	var CLI_W = 214, CLI_H = 46;
	var ROUTER_GAP_X = 196;
	var CLI_GAP_X = 132;
	var ROW_GAP_ROUTER = 22;
	var ROW_GAP_CLI = 10;
	var PAD_X = 28, PAD_Y = 24;
	var MAX_VISIBLE_CLI = 6;

	var root = list.find(function(n) { return n.role === 'controller' || n.role === 'master'; }) || list[0];
	var byId = {};
	list.forEach(function(n) { byId[n.node_id] = n; });

	var childrenMap = {};
	list.forEach(function(n) { childrenMap[n.node_id] = []; });
	var attached = {};
	attached[root.node_id] = true;

	list.forEach(function(n) {
		if (n.node_id === root.node_id)
			return;
		var pid = n.parent_node_id;
		var p = (pid && byId[pid] && pid !== n.node_id) ? byId[pid] : root;
		childrenMap[p.node_id].push(n);
		attached[n.node_id] = true;
	});

	function buildTree(node, depth, seen) {
		seen[node.node_id] = true;
		var item = {
			kind: 'router',
			node: node,
			depth: depth,
			w: NODE_W,
			h: NODE_H,
			children: []
		};
		(childrenMap[node.node_id] || []).forEach(function(ch) {
			if (!seen[ch.node_id])
				item.children.push(buildTree(ch, depth + 1, seen));
		});
		var clis = Array.isArray(node.clients) ? node.clients : [];
		if (clis.length > 0 && (node.online !== false || node.node_id === root.node_id)) {
			var showList = (clis.length > MAX_VISIBLE_CLI) ? clis.slice(0, MAX_VISIBLE_CLI - 1) : clis;
			showList.forEach(function(c) {
				item.children.push({
					kind: 'client',
					client: c,
					parentNode: node,
					depth: depth + 1,
					w: CLI_W,
					h: CLI_H,
					children: []
				});
			});
			if (clis.length > MAX_VISIBLE_CLI) {
				item.children.push({
					kind: 'client_more',
					moreCount: clis.length - (MAX_VISIBLE_CLI - 1),
					totalCount: clis.length,
					parentNode: node,
					depth: depth + 1,
					w: CLI_W,
					h: 36,
					children: []
				});
			}
		}
		return item;
	}

	var treeRoot = buildTree(root, 0, {});

	function computeSubtreeH(item) {
		if (!item.children.length) {
			item.subH = item.h;
			return item.subH;
		}
		var sum = 0;
		item.children.forEach(function(ch, idx) {
			var h = computeSubtreeH(ch);
			sum += h;
			if (idx > 0) {
				var prevKind = item.children[idx - 1].kind;
				sum += (prevKind === 'router' || ch.kind === 'router') ? ROW_GAP_ROUTER : ROW_GAP_CLI;
			}
		});
		item.subH = Math.max(item.h, sum);
		return item.subH;
	}

	computeSubtreeH(treeRoot);

	var allItems = [];
	var edges = [];
	var maxRight = 0;

	function placeTree(item, xLeft, yTop, parentItem) {
		item.x = xLeft;
		item.cy = Math.round(yTop + item.subH / 2);
		item.y = Math.round(item.cy - item.h / 2);
		if (item.x + item.w > maxRight)
			maxRight = item.x + item.w;
		allItems.push(item);
		if (parentItem)
			edges.push({ parent: parentItem, child: item });

		if (!item.children.length)
			return;
		var totalChildrenH = 0;
		item.children.forEach(function(ch, idx) {
			totalChildrenH += ch.subH;
			if (idx > 0) {
				var prevKind = item.children[idx - 1].kind;
				totalChildrenH += (prevKind === 'router' || ch.kind === 'router') ? ROW_GAP_ROUTER : ROW_GAP_CLI;
			}
		});
		var curY = yTop + Math.round((item.subH - totalChildrenH) / 2);
		item.children.forEach(function(ch, idx) {
			if (idx > 0) {
				var prevKind = item.children[idx - 1].kind;
				curY += (prevKind === 'router' || ch.kind === 'router') ? ROW_GAP_ROUTER : ROW_GAP_CLI;
			}
			var gapX = (ch.kind === 'router') ? ROUTER_GAP_X : CLI_GAP_X;
			placeTree(ch, item.x + item.w + gapX, curY, item);
			curY += ch.subH;
		});
	}

	placeTree(treeRoot, PAD_X, PAD_Y, null);

	var width = Math.max(660, maxRight + PAD_X);
	var height = Math.max(196, treeRoot.subH + PAD_Y * 2);
	var svg = svgEl('svg', {
		'class': 'zmesh-topo-svg',
		'width': String(width),
		'height': String(height),
		'viewBox': '0 0 ' + width + ' ' + height,
		'preserveAspectRatio': 'xMidYMid meet',
		'data-natural-w': String(width),
		'data-natural-h': String(height),
		'style': '--zmesh-topo-w:' + width + 'px;aspect-ratio:' + width + '/' + height + ';'
	});

	edges.forEach(function(edge) {
		var p = edge.parent, c = edge.child;
		var x1 = p.x + p.w, y1 = p.cy;
		var x2 = c.x, y2 = c.cy;
		var mx = Math.round((x1 + x2) / 2);
		var my = Math.round((y1 + y2) / 2);

		if (c.kind === 'router') {
			var n = c.node;
			var isOnline = (n.online !== false) && !n.blocked;
			var st = backhaulStyle(n, isOnline);
			svg.appendChild(svgEl('path', {
				d: 'M ' + x1 + ' ' + y1 + ' C ' + mx + ' ' + y1 + ', ' + mx + ' ' + y2 + ', ' + x2 + ' ' + y2,
				fill: 'none',
				stroke: st.color,
				'stroke-width': (isOnline && n.backhaul_type === 'fttr') ? 3.0 : 2.2,
				'stroke-dasharray': st.dash
			}));

			var linkMeta = st.label;
			if (isOnline && !n.need_re_pair) {
				if (n.backhaul_type === 'fttr') {
					var rxOk = (n.onu_rx_dbm !== null && n.onu_rx_dbm !== undefined && isFinite(Number(n.onu_rx_dbm)) && Number(n.onu_rx_dbm) > -39.5);
					linkMeta = rxOk ? ('FTTR · 2.5G · ' + Number(n.onu_rx_dbm).toFixed(1) + 'dBm') : 'FTTR · 2.5G/1.25G';
				} else {
					var spd = (n.backhaul_type === 'wired') ?
						formatSpeedShort(n.link_tx_mbps || n.link_rx_mbps) :
						formatWifiSpeedShort(n.link_tx_mbps || n.link_rx_mbps);
					if (n.backhaul_type === 'wired') {
						var bpUp = n.backhaul_port ? String(n.backhaul_port).toUpperCase() : '';
						if (n.link_port_shared && !spd) {
							linkMeta = bpUp ? ('经 ' + bpUp + ' 有线') : '有线回程';
						} else {
							linkMeta = (bpUp ? (bpUp + ' 有线') : '有线回程') + (spd ? (' · ' + spd) : '');
						}
					} else {
						linkMeta = st.label + (spd ? (' · ' + spd) : '');
						if (n.link_rssi_dbm !== null && n.link_rssi_dbm !== undefined && isFinite(Number(n.link_rssi_dbm)))
							linkMeta += ' ' + Number(n.link_rssi_dbm).toFixed(0) + 'dBm';
					}
				}
			}

			var gapAvail = Math.max(80, x2 - x1 - 18);
			var linkMetaFit = truncPx(linkMeta, gapAvail - 16, 11);
			var pillW = Math.min(gapAvail, Math.max(76, approxTextPx(linkMetaFit, 11) + 20));
			svg.appendChild(svgEl('rect', {
				x: Math.round(mx - pillW / 2),
				y: my - 11,
				width: Math.round(pillW),
				height: 22,
				rx: 11,
				fill: 'var(--zmesh-surface)',
				stroke: st.color,
				'stroke-opacity': isOnline ? '0.45' : '0.3',
				'stroke-width': 1.2
			}));
			svg.appendChild(svgEl('text', {
				x: mx,
				y: my + 3.8,
				'text-anchor': 'middle',
				fill: isOnline ? 'var(--zmesh-text)' : 'var(--zmesh-muted)',
				'font-size': 11,
				'font-weight': 600
			}, [ linkMetaFit ]));
		} else {
			var isWiredCli = (c.kind === 'client' && c.client.conn_type === 'wired');
			var isLanCli = (c.kind === 'client' && c.client.conn_type === 'lan');
			var cliColor = isWiredCli ? 'var(--zmesh-ok)' : (isLanCli ? 'var(--zmesh-muted)' : 'var(--zmesh-accent)');
			svg.appendChild(svgEl('path', {
				d: 'M ' + x1 + ' ' + y1 + ' C ' + mx + ' ' + y1 + ', ' + mx + ' ' + y2 + ', ' + x2 + ' ' + y2,
				fill: 'none',
				stroke: cliColor,
				'stroke-opacity': isLanCli ? '0.45' : '0.55',
				'stroke-width': 1.5,
				'stroke-dasharray': (isWiredCli || isLanCli) ? null : '4,3'
			}));
			if (c.kind === 'client') {
				var cliSpd = isWiredCli ?
					formatSpeedShort(c.client.port_speed_mbps || c.client.tx_mbps || c.client.rx_mbps) :
					formatWifiSpeedShort(c.client.tx_mbps || c.client.rx_mbps);
				var genTag = (c.client.wifi_gen >= 4 && c.client.wifi_gen <= 7) ? ('W' + c.client.wifi_gen) : '';
				var bandTag = c.client.band ? (c.client.band + (genTag ? ('/' + genTag) : '')) : 'Wi-Fi';
				var cliLbl = isWiredCli ?
					((c.client.port_label || c.client.ifname || '有线') + (cliSpd ? (' · ' + cliSpd) : '')) :
					(isLanCli ?
						(c.client.ifname ? ('经 ' + c.client.ifname) : '局域网') :
						(bandTag + (c.client.signal !== null && c.client.signal !== undefined ? (' ' + c.client.signal + 'dBm') : (cliSpd ? (' · ' + cliSpd) : ''))));
				var cpW = Math.min(Math.max(60, x2 - x1 - 14), Math.max(54, approxTextPx(cliLbl, 10) + 14));
				svg.appendChild(svgEl('rect', {
					x: Math.round(mx - cpW / 2),
					y: my - 9,
					width: Math.round(cpW),
					height: 18,
					rx: 9,
					fill: 'var(--zmesh-surface)',
					stroke: 'var(--zmesh-border-strong)',
					'stroke-width': 1
				}));
				svg.appendChild(svgEl('text', {
					x: mx,
					y: my + 3.2,
					'text-anchor': 'middle',
					fill: 'var(--zmesh-muted)',
					'font-size': 10,
					'font-weight': 500
				}, [ cliLbl ]));
			}
		}
	});

	var pendingIcons = [];

	allItems.forEach(function(item) {
		if (item.kind === 'router') {
			var n = item.node;
			var isRoot = n.node_id === root.node_id;
			var isOnline = isRoot || ((n.online !== false) && !n.blocked);
			var stroke = isRoot ? 'var(--zmesh-accent)' : backhaulStyle(n, isOnline).color;
			var cliList = Array.isArray(n.clients) ? n.clients : [];
			var wifiCnt = cliList.filter(function(c) { return c.conn_type !== 'wired' && c.conn_type !== 'lan'; }).length;
			var lanCnt = cliList.filter(function(c) { return c.conn_type === 'lan'; }).length;
			var wiredCnt = cliList.length - wifiCnt - lanCnt;
			var isCtrlRoot = isRoot && (n.role === 'controller' || n.role === 'master');
			var titlePrefix = isCtrlRoot ? (n.role === 'master' ? '[有线主路由] ' : '[主路由] ') : (isOnline ? '' : '[离线] ');
			var titleStr = truncPx(titlePrefix + (n.alias || n.hostname || n.node_id), 182, 13);
			var oemRealName = (n.proto && isOemStockProto(n.proto)) ?
				(protoTag(n) + (n.oem_name && n.oem_name !== protoTag(n) ? (' · ' + n.oem_name) : '')) :
				(n.oem_name || n.model || protoTag(n));
			var oemStr = truncPx(oemRealName, 198, 10.8);
			var ipStr = n.is_fttr_onu ? ('SN: ' + (n.fttr_sn || 'OMCI')) : (n.ip || '-');
			var bottomText = '等待节点重连...';
			var bottomFill = isOnline ? 'var(--zmesh-accent)' : 'var(--zmesh-muted)';

			if (n.need_re_pair) {
				bottomText = '主Wi-Fi已改密 · 请按Mesh键重同步';
				bottomFill = 'var(--zmesh-warn)';
			} else if (isOnline) {
				if (n.is_fttr_onu) {
					var upUnis = (n.fttr_unis || []).filter(function(u) { return !!u.link; }).length;
					bottomText = (n.optical_health ? n.optical_health.label : '光路在线') + (upUnis > 0 ? (' · UNI在线: ' + upUnis) : '');
				} else if (n.fttr_merged && n.optical_health && n.optical_health.level !== 'ok') {
					bottomText = n.optical_health.label + ' · 终端 ' + cliList.length + ' 台';
					bottomFill = n.optical_health.level === 'err' ? 'var(--zmesh-err)' : 'var(--zmesh-warn)';
				} else if (n.role === 'master') {
					bottomText = cliList.length ? ('有线主路由 · 局域网终端 ' + cliList.length + ' 台') : '有线主路由模式 (本机无线独立)';
				} else if (wifiCnt > 0 && (wiredCnt + lanCnt) > 0) {
					bottomText = '无线 ' + wifiCnt + ' 台 · ' + (lanCnt > 0 ? '局域网 ' : '有线 ') + (wiredCnt + lanCnt) + ' 台';
				} else {
					bottomText = (n.fttr_merged ? 'FTTR 光回程 · ' : '') + '关联终端: ' + cliList.length + ' 台';
				}
			}

			var iconImg = svgEl('image', {
				x: item.x + 17,
				y: item.cy - 13,
				width: 26,
				height: 26,
				preserveAspectRatio: 'xMidYMid meet'
			});
			var isZteNode = (n.proto === 'zte-1905' || (n.vendor && /zte/i.test(n.vendor)) || (n.model && /zte|sr1010|sr7015|g7615|f7615|g7715|g100/i.test(n.model)));
			var initRouter = resolveRouterInitialIcon(n, isZteNode);
			setSvgImageHref(iconImg, initRouter.src, initRouter.fallback);
			pendingIcons.push({ el: iconImg, mac: n.al_mac || n.br_mac || '', opts: { isRouter: true }, isZte: isZteNode, fallback: initRouter.fallback });

			var txLeft = item.x + 58;
			var children = [
				svgEl('rect', {
					x: item.x,
					y: item.y,
					width: item.w,
					height: item.h,
					rx: 12,
					fill: isOnline ? 'var(--zmesh-surface)' : 'var(--zmesh-surface-alt)',
					stroke: stroke,
					'stroke-width': isRoot ? 2.4 : 1.9,
					'stroke-dasharray': isOnline ? null : '5,4'
				}),
				svgEl('rect', {
					x: item.x + 11,
					y: item.cy - 19,
					width: 38,
					height: 38,
					rx: 9,
					fill: isOnline ? '#ffffff' : 'var(--zmesh-surface)',
					stroke: 'var(--zmesh-border)',
					'stroke-width': 1
				}),
				iconImg,
				svgEl('text', {
					x: txLeft,
					y: item.y + 24,
					fill: isOnline ? 'var(--zmesh-text)' : 'var(--zmesh-muted)',
					'font-size': 13,
					'font-weight': 700
				}, [ titleStr ]),
				svgEl('text', {
					x: txLeft,
					y: item.y + 43,
					fill: 'var(--zmesh-muted)',
					'font-size': 10.8
				}, [ oemStr ]),
				svgEl('text', {
					x: txLeft,
					y: item.y + 62,
					fill: 'var(--zmesh-muted)',
					'font-size': 10.8,
					'font-family': 'var(--zmesh-mono)'
				}, [ truncPx(ipStr, 198, 10.8) ]),
				svgEl('text', {
					x: txLeft,
					y: item.y + 82,
					fill: bottomFill,
					'font-size': 10.8,
					'font-weight': 600
				}, [ truncPx(bottomText, 198, 10.8) ])
			];

			var dotFill = n.blocked ? 'var(--zmesh-err)' : (isOnline ? 'var(--zmesh-ok)' : 'var(--zmesh-muted)');
			var dotTip = n.blocked ? '光路已隔离' : (isOnline ? '在线' : '离线');
			children.push(svgEl('circle', {
				cx: item.x + item.w - 14,
				cy: item.y + 15,
				r: 4.5,
				fill: dotFill
			}, [ svgEl('title', {}, [ dotTip ]) ]));

			var gStyle = 'cursor:pointer;' + (isOnline ? '' : (n.blocked ? 'opacity:0.78;' : 'opacity:0.72;filter:grayscale(1);'));
			var g = svgEl('g', { 'style': gStyle }, children);
			if (typeof onSelectNode === 'function')
				g.addEventListener('click', function() { onSelectNode(n); });
			svg.appendChild(g);
		} else if (item.kind === 'client') {
			var cli = item.client;
			var pNode = item.parentNode;
			var dispCli = cli.alias || cli.hostname || cli.ip || cli.mac || '终端设备';
			var cName = truncStr(dispCli, 18);
			var cSub = truncStr((cli.ip && (cli.alias || cli.hostname) ? cli.ip : (cli.mac || '')).toUpperCase(), 21);

			var cliImg = svgEl('image', {
				x: item.x + 11,
				y: item.cy - 10,
				width: 20,
				height: 20,
				preserveAspectRatio: 'xMidYMid meet'
			});
			setSvgImageHref(cliImg, ouiIconUrl('computer.svg'), FALLBACK_CLIENT_SVG);
			pendingIcons.push({ el: cliImg, mac: cli.mac || '', opts: { isRouter: false }, fallback: FALLBACK_CLIENT_SVG });

			var cg = svgEl('g', { 'style': 'cursor:pointer;' }, [
				svgEl('rect', {
					x: item.x,
					y: item.y,
					width: item.w,
					height: item.h,
					rx: 9,
					fill: 'var(--zmesh-surface)',
					stroke: 'var(--zmesh-border-strong)',
					'stroke-width': 1.2
				}),
				svgEl('rect', {
					x: item.x + 7,
					y: item.cy - 14,
					width: 28,
					height: 28,
					rx: 7,
					fill: '#ffffff',
					stroke: 'var(--zmesh-border)',
					'stroke-width': 1
				}),
				cliImg,
				svgEl('text', {
					x: item.x + 42,
					y: item.y + 19,
					fill: 'var(--zmesh-text)',
					'font-size': 11.5,
					'font-weight': 600
				}, [ cName ]),
				svgEl('text', {
					x: item.x + 42,
					y: item.y + 35,
					fill: 'var(--zmesh-muted)',
					'font-size': 10,
					'font-family': 'var(--zmesh-mono)'
				}, [ cSub ])
			]);
			if (typeof onSelectNode === 'function')
				cg.addEventListener('click', function() { onSelectNode(pNode); });
			svg.appendChild(cg);
		} else if (item.kind === 'client_more') {
			var mpNode = item.parentNode;
			var mg = svgEl('g', { 'style': 'cursor:pointer;' }, [
				svgEl('rect', {
					x: item.x,
					y: item.y,
					width: item.w,
					height: item.h,
					rx: 9,
					fill: 'var(--zmesh-accent-soft)',
					stroke: 'var(--zmesh-accent)',
					'stroke-opacity': '0.4',
					'stroke-width': 1.2,
					'stroke-dasharray': '4,3'
				}),
				svgEl('text', {
					x: Math.round(item.x + item.w / 2),
					y: item.cy + 4,
					'text-anchor': 'middle',
					fill: 'var(--zmesh-accent)',
					'font-size': 11.5,
					'font-weight': 600
				}, [ '+ 还有 ' + item.moreCount + ' 台终端 (点击查看全部)' ])
			]);
			if (typeof onSelectNode === 'function')
				mg.addEventListener('click', function() { onSelectNode(mpNode); });
			svg.appendChild(mg);
		}
	});

	if (pendingIcons.length) {
		ensureOUI().then(function(oui) {
			if (!oui)
				return;
			pendingIcons.forEach(function(entry) {
				resolveSvgViaOUI(oui, entry);
			});
		});
	}

	return svg;
}

function renderPortStrip(ports) {
	var list = Array.isArray(ports) ? ports : [];
	if (!list.length)
		return '';
	return E('div', { 'class': 'zmesh-port-strip' }, list.map(function(p) {
		var isUp = !!p.up;
		var spdTxt = isUp ? (formatSpeedShort(p.speed_mbps) || (p.max_speed_mbps ? formatSpeedShort(p.max_speed_mbps) : '已连')) : '未插';
		var roleTxt = (p.role === 'wan') ? 'WAN' : ((p.role === 'uplink') ? '上联' : '');
		var titleTip = (p.label || p.ifname || '网口') +
			(roleTxt ? (' (' + roleTxt + ')') : '') + ' · ' +
			(isUp ? ('协商速率 ' + (p.speed_mbps || p.max_speed_mbps || 1000) + ' Mbps' + (p.duplex && p.duplex !== 'unknown' ? (' / ' + p.duplex) : '')) : '未插网线') +
			(p.max_speed_mbps ? (' · 物理上限 ' + formatSpeedShort(p.max_speed_mbps)) : '');
		return E('span', {
			'class': 'zmesh-port-chip ' + (isUp ? 'zmesh-port-chip-up' : 'zmesh-port-chip-down'),
			'title': titleTip
		}, [
			E('span', { 'class': 'zmesh-port-dot' }),
			E('strong', {}, p.label || p.ifname || ('LAN' + (p.slot || ''))),
			roleTxt ? E('span', { 'class': 'zmesh-port-role' }, roleTxt) : '',
			E('span', {}, spdTxt)
		]);
	}));
}

function renderClientBandPills(c) {
	var out = [];
	if (!c)
		return out;
	if (c.conn_type === 'wired') {
		var pLbl = c.port_label || c.ifname || 'LAN';
		var spd = formatSpeedShort(c.port_speed_mbps || c.tx_mbps || c.rx_mbps);
		out.push(pill('ok', '有线 · ' + pLbl + (spd ? (' ' + spd) : '')));
	} else if (c.conn_type === 'lan') {
		out.push(pill('muted', '局域网 · 经 ' + (c.ifname || 'br-lan')));
	} else {
		var b = c.band || '5G';
		var tone = (b === 'MLO' || b === '6G') ? 'purple' : ((b === '2.4G') ? 'cyan' : 'accent');
		var gen = (c.wifi_gen >= 4 && c.wifi_gen <= 7) ? (' · Wi-Fi ' + c.wifi_gen) : '';
		out.push(pill(tone, (b || 'Wi-Fi') + gen));
		if (c.vap_role === 'guest')
			out.push(pill('warn', '访客'));
		else if (c.vap_role === 'iot')
			out.push(pill('cyan', 'IoT'));
		if (c.kv_11k || c.kv_11v)
			out.push(pill('muted', (c.kv_11k && c.kv_11v) ? '11k/v' : (c.kv_11v ? '11v' : '11k')));
	}
	if (c.pinned_node)
		out.push(pill('cyan', '锁节点:' + (c.pinned_node_name || c.pinned_node)));
	if (c.pinned_band === '2g' || c.pinned_band === '5g')
		out.push(pill('purple', c.pinned_band === '2g' ? '锁2.4G' : '锁5G'));
	if (c.blocked)
		out.push(pill('err', '已封禁'));
	return out;
}

function openClientActionModal(client, currentNode, allNodes, onDone, onCancel) {
	var c = client || {};
	var curNode = currentNode || {};
	var nodes = Array.isArray(allNodes) ? allNodes : [];
	var isWifi = (c.conn_type !== 'wired' && c.conn_type !== 'lan');
	var canSteer = isWifi && !(curNode.capabilities && curNode.capabilities.steer === false);
	var canKick = isWifi && !(curNode.capabilities && curNode.capabilities.kick === false);
	var initTarget = '';
	var steerCandidates = nodes.filter(function(n) {
		return !n.is_fttr_onu && n.role !== 'master' && n.online !== false &&
		       n.proto !== 'ext-ap' && n.node_id !== curNode.node_id &&
		       Array.isArray(n.radios) && n.radios.length > 0;
	});
	if (steerCandidates.length > 0)
		initTarget = steerCandidates[0].node_id;

	var pinCandidates = nodes.filter(function(n) {
		return !n.is_fttr_onu && n.role !== 'master' &&
		       n.proto !== 'ext-ap' &&
		       Array.isArray(n.radios) && n.radios.length > 0;
	});
	var data = {
		client: {
			alias: c.alias || '',
			target_node: initTarget,
			pinned_node: c.pinned_node || '',
			pinned_band: c.pinned_band || ''
		}
	};
	var m = new form.JSONMap(data, null);
	var s = m.section(form.NamedSection, 'client', 'client');
	var o;

	o = s.option(form.Value, 'alias', '终端备注名称');
	o.placeholder = c.hostname || c.ip || c.mac || '例如：客厅电视 / 我的手机（留空恢复主机名）';
	o.rmempty = true;

	if (isWifi && pinCandidates.length > 0) {
		o = s.option(form.ListValue, 'pinned_node', '绑定接入点（锁定节点）');
		o.value('', '不绑定（允许自由漫游）');
		pinCandidates.forEach(function(pn) {
			o.value(pn.node_id, (pn.alias || pn.hostname || pn.node_id) + ' (' + protoTag(pn) + ')');
		});
		o = s.option(form.ListValue, 'pinned_band', '频段偏好');
		o.value('', '自动选择');
		o.value('5g', '优先 / 锁定 5G');
		o.value('2g', '优先 / 锁定 2.4G');
	}

	if (canSteer && steerCandidates.length > 0) {
		o = s.option(form.ListValue, 'target_node', '802.11v 漫游引导目标节点');
		steerCandidates.forEach(function(tn) {
			o.value(tn.node_id, (tn.alias || tn.hostname || tn.node_id) + ' (' + protoTag(tn) + ')');
		});
	}

	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });

	function execClientRpc(payload, okMsg) {
		errEl.style.display = 'none';
		return callClientAction(payload).then(function(res) {
			if (res && res.ok === false) {
				errEl.textContent = res.error || '操作执行失败';
				errEl.style.display = '';
				return;
			}
			ui.hideModal();
			ui.addTimeLimitedNotification(null, E('p', {}, okMsg), 3000, 'notice');
			if (typeof onDone === 'function')
				onDone();
		}).catch(function(err) {
			errEl.textContent = (err && err.message) ? err.message : String(err);
			errEl.style.display = '';
		});
	}

	return m.render().then(function(mapEl) {
		var actionGroup = [];
		if (canSteer && steerCandidates.length > 0) {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': ui.createHandlerFn(m, function() {
					errEl.style.display = 'none';
					return m.save(null, true).then(function() {
						return execClientRpc({
							mac: c.mac,
							action: 'steer',
							node_id: curNode.node_id || '',
							cur_bssid: c.bssid || '',
							target_node_id: data.client.target_node || ''
						}, '已向终端 ' + (c.alias || c.hostname || c.mac) + ' 发送 802.11v 漫游切换引导');
					}).catch(function(err) {
						errEl.textContent = (err && err.message) ? err.message : '请检查输入字段格式';
						errEl.style.display = '';
					});
				})
			}, '引导漫游至所选节点'));
		}
		if (isWifi && pinCandidates.length > 0) {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': ui.createHandlerFn(m, function() {
					errEl.style.display = 'none';
					return m.save(null, true).then(function() {
						var pn = data.client.pinned_node || '';
						var pb = data.client.pinned_band || '';
						return execClientRpc({
							mac: c.mac,
							action: 'set_pin',
							target_node_id: pn,
							pinned_band: pb
						}, (pn || pb) ? '终端接入点绑定策略已保存并下发' : '已解除终端接入点绑定');
					}).catch(function(err) {
						errEl.textContent = (err && err.message) ? err.message : '请检查输入字段格式';
						errEl.style.display = '';
					});
				})
			}, '应用接入点绑定'));
		}
		if (canKick) {
			actionGroup.push(E('button', {
				'type': 'button',
				'class': 'btn zmesh-btn',
				'click': ui.createHandlerFn(m, function() {
					return execClientRpc({
						mac: c.mac,
						action: 'kick',
						node_id: curNode.node_id || '',
						cur_bssid: c.bssid || '',
						ban_sec: 30
					}, '已触发终端 ' + (c.alias || c.hostname || c.mac) + ' 重新关联优选节点');
				})
			}, '踢下线重连'));
		}
		actionGroup.push(E('button', {
			'type': 'button',
			'class': 'btn ' + (c.blocked ? 'zmesh-btn' : 'cbi-button-negative zmesh-btn zmesh-btn-danger'),
			'click': ui.createHandlerFn(m, function() {
				var act = c.blocked ? 'unban' : 'ban';
				return execClientRpc({
					mac: c.mac,
					action: act,
					node_id: curNode.node_id || ''
				}, c.blocked ? ('已解除终端 ' + c.mac + ' 全网封禁') : ('已将终端 ' + c.mac + ' 加入全网黑名单并阻断接入'));
			})
		}, c.blocked ? '解除全网封禁' : '加入全网黑名单'));

		var saveBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button-positive zmesh-btn zmesh-btn-primary',
			'click': ui.createHandlerFn(m, function() {
				errEl.style.display = 'none';
				return m.save(null, true).then(function() {
					return execClientRpc({
						mac: c.mac,
						action: 'set_alias',
						alias: data.client.alias || ''
					}, '终端备注名称已保存');
				}).catch(function(err) {
					errEl.textContent = (err && err.message) ? err.message : '请检查输入字段格式';
					errEl.style.display = '';
				});
			})
		}, '保存备注');

		ui.showModal('终端连接详情与漫游管控 — ' + (c.alias || c.hostname || c.mac || ''), [
			E('div', { 'class': 'zmesh-modal' }, [
				errEl,
				E('div', { 'class': 'zmesh-sub', 'style': 'margin-bottom:10px;display:flex;align-items:center;gap:6px;flex-wrap:wrap;' }, [
					E('span', { 'style': 'font-family:var(--zmesh-mono);' }, 'MAC: ' + (c.mac || '-') + ' | IP: ' + (c.ip || '-')),
					E('span', {}, '| 当前节点: ' + (curNode.alias || curNode.hostname || curNode.node_id || '-'))
				].concat(renderClientBandPills(c))),
				mapEl,
				E('div', { 'class': 'button-row', 'style': 'display:flex;gap:8px;justify-content:flex-end;align-items:center;flex-wrap:wrap;margin-top:14px;' }, [
					E('button', {
						'type': 'button',
						'class': 'btn cbi-button cbi-button-neutral zmesh-btn',
						'click': function() {
							if (typeof onCancel === 'function')
								onCancel();
							else
								ui.hideModal();
						}
					}, '取消'),
					E('div', { 'style': 'display:inline-flex;gap:6px;flex-wrap:wrap;' }, actionGroup),
					saveBtn
				])
			])
		], 'cbi-modal', 'zmesh-modal-md');
	});
}

function confirmModal(title, message, confirmLabel, onConfirm, onCancel) {
	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
	var cancelBtn = E('button', {
		'type': 'button',
		'class': 'btn cbi-button-neutral zmesh-btn',
		'click': function() {
			if (typeof onCancel === 'function')
				onCancel();
			else
				ui.hideModal();
		}
	}, '取消');
	var okBtn = E('button', {
		'type': 'button',
		'class': 'btn cbi-button-negative zmesh-btn zmesh-btn-danger',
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
		E('div', { 'class': 'zmesh-modal' }, [
			errEl,
			E('p', { 'style': 'margin:0 0 14px;white-space:pre-line;line-height:1.55;' }, message || ''),
			E('div', { 'class': 'button-row', 'style': 'display:flex;gap:8px;justify-content:flex-end;margin-top:14px;' }, [
				cancelBtn,
				okBtn
			])
		])
	], 'cbi-modal', 'zmesh-modal-sm');
}

return baseclass.extend({
	ensureCss: ensureCss,
	ensureOUI: ensureOUI,
	decorateOUI: decorateOUI,
	formatSpeedShort: formatSpeedShort,
	formatWifiSpeedShort: formatWifiSpeedShort,
	getDashboard: callGetDashboard,
	getConfig: callGetConfig,
	getDiag: callGetDiag,
	saveQuick: callSaveQuick,
	saveNodeOverride: callSaveNodeOverride,
	saveAdvanced: callSaveAdvanced,
	meshAction: callMeshAction,
	clientAction: callClientAction,
	nodeUpgrade: callNodeUpgrade,
	upgradeStatus: callUpgradeStatus,
	pill: pill,
	roleLabel: roleLabel,
	archLabel: archLabel,
	isOemStockProto: isOemStockProto,
	protoTag: protoTag,
	backhaulLabel: backhaulLabel,
	formatHostUrl: formatHostUrl,
	formatControllerUrl: formatControllerUrl,
	confirmModal: confirmModal,
	renderPortStrip: renderPortStrip,
	renderClientBandPills: renderClientBandPills,
	openClientActionModal: openClientActionModal,
	renderMeshTopologySvg: renderMeshTopologySvg
});
