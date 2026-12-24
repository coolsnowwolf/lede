'use strict';
'require baseclass';

/*
 * Enterprise console layer for the zte-audit LuCI view.
 *
 * The module renders an enterprise-class security appliance operations
 * console:
 *
 *   command bar  -> global filters, engine state, live clock
 *   module rail  -> six monitoring modules + the original detail tabs
 *   main stage   -> one of the six console modules or the detail workbench
 *
 * It is a pure presentation layer: every number shown here comes from the
 * existing `zte.audit` ubus methods (status / summary / list / clients /
 * domains / rules / logs / admission / report / inventory) and no RPC
 * semantics or aggregation rule is changed by this file.
 */

/* ------------------------------------------------------------------ */
/* Minimal DOM helpers (self contained so the module stays standalone) */
/* ------------------------------------------------------------------ */

/* Event names accepted as bare attribute keys, mirroring LuCI dom.create() */
var DOM_EVENTS = {
	click: true, dblclick: true, change: true, input: true, submit: true,
	blur: true, focus: true, focusin: true, focusout: true, reset: true,
	keydown: true, keyup: true, keypress: true,
	mousedown: true, mouseup: true, mouseenter: true, mouseleave: true,
	mouseover: true, mouseout: true, mousemove: true, contextmenu: true,
	scroll: true, load: true, error: true, dragstart: true, dragover: true,
	drop: true, dragend: true, touchstart: true, touchend: true, resize: true
};

function E(tag, attr, children) {
	var el = document.createElement(tag);

	if (attr) {
		Object.keys(attr).forEach(function(k) {
			var v = attr[k];

			if (v === null || v === undefined || v === false)
				return;
			if (k === 'class')
				el.className = v;
			else if (k === 'text')
				el.textContent = v;
			else if (k === 'html')
				el.innerHTML = v;
			else if (k === 'style' && typeof v === 'object')
				Object.keys(v).forEach(function(p) { el.style[p] = v[p]; });
			else if (k === 'dataset' && typeof v === 'object')
				Object.keys(v).forEach(function(p) { el.dataset[p] = v[p]; });
			else if (typeof v === 'function' &&
			    (DOM_EVENTS[k] || k.slice(0, 2) === 'on'))
				el.addEventListener(k.slice(0, 2) === 'on'
					? k.slice(2).toLowerCase() : k.toLowerCase(), v);
			else if (v === true)
				el.setAttribute(k, '');
			else
				el.setAttribute(k, v);
		});
	}

	if (children !== null && children !== undefined) {
		var list = Array.isArray(children) ? children : [ children ];

		list.forEach(function(c) {
			if (c === null || c === undefined || c === false)
				return;
			if (typeof c === 'object' && c.nodeType)
				el.appendChild(c);
			else
				el.appendChild(document.createTextNode(String(c)));
		});
	}

	return el;
}

function rawSvg(tag, attr, html) {
	var el = E(tag, attr || {});

	el.innerHTML = html || '';
	return el;
}

function nonNull(arr) {
	return (arr || []).filter(function(x) {
		return x !== null && x !== undefined && x !== false;
	});
}

function icon(paths, cls) {
	return rawSvg('span', { 'class': 'zac-ico' + (cls ? ' ' + cls : ''), 'aria-hidden': 'true' },
		'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" ' +
		'stroke-linecap="round" stroke-linejoin="round">' + paths + '</svg>');
}

/* ------------------------------------------------------------------ */
/* Icons                                                                */
/* ------------------------------------------------------------------ */

var ICONS = {
	gauge: '<path d="M12 14.5a2.5 2.5 0 1 0 0-5 2.5 2.5 0 0 0 0 5Z"/><path d="m13.6 10.9 4.2-4.2"/><path d="M3.6 18A9 9 0 1 1 20.4 18"/>',
	trend: '<path d="M3 17.5 9.2 11l3.6 3.6L21 6.5"/><path d="M15 6.5h6v6"/>',
	rank: '<path d="M3 20.5h18"/><path d="M6.5 20.5v-5.5"/><path d="M11.5 20.5V8.5"/><path d="M16.5 20.5v-8"/><path d="M21 20.5v-3"/>',
	shield: '<path d="M12 3 5 6v6c0 4.2 2.9 7.6 7 9 4.1-1.4 7-4.8 7-9V6l-7-3Z"/><path d="M12 8.5v4"/><path d="M12 15.8h.01"/>',
	policy: '<path d="M14 3v4a1 1 0 0 0 1 1h4"/><path d="M17 21H7a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h7l5 5v11a2 2 0 0 1-2 2Z"/><path d="m9.2 14 2.1 2.1L15.4 12"/>',
	chip: '<rect x="7" y="7" width="10" height="10" rx="2"/><path d="M9.5 2.5v3M14.5 2.5v3M9.5 18.5v3M14.5 18.5v3M2.5 9.5h3M2.5 14.5h3M18.5 9.5h3M18.5 14.5h3"/>',
	flow: '<path d="M3 6h13"/><path d="M3 12h8"/><path d="M3 18h6"/><circle cx="18.5" cy="6" r="2.2"/><circle cx="13.5" cy="12" r="2.2"/><circle cx="11.5" cy="18" r="2.2"/>',
	users: '<path d="M15.5 20.5v-1.8a3.6 3.6 0 0 0-3.6-3.6H6.6A3.6 3.6 0 0 0 3 18.7v1.8"/><circle cx="9.2" cy="7.2" r="3.6"/><path d="M21 20.5v-1.8a3.6 3.6 0 0 0-2.7-3.5"/><path d="M15.6 3.7a3.6 3.6 0 0 1 0 7"/>',
	globe: '<circle cx="12" cy="12" r="9"/><path d="M3 12h18"/><path d="M12 3a15 15 0 0 1 0 18 15 15 0 0 1 0-18Z"/>',
	chart: '<path d="M3 3.5v17h17"/><path d="M7.5 16.5v-3.5"/><path d="M12 16.5v-7"/><path d="M16.5 16.5v-10"/>',
	key: '<circle cx="7.5" cy="15.5" r="4"/><path d="m10.4 12.6 8.3-8.3 2.6 2.6-1.8 1.8-2.6-2.6-1.9 1.9 2.6 2.6-2.4 2.4-2.6-2.6-1.9 1.9Z"/>',
	rules: '<path d="M3.5 6h17"/><path d="M3.5 12h9"/><path d="M3.5 18h12"/><circle cx="18" cy="12" r="2.2"/>',
	settings: '<circle cx="12" cy="12" r="3"/><path d="M19.1 14.6a1.6 1.6 0 0 0 .3 1.8l.1.1a1.9 1.9 0 1 1-2.7 2.7l-.1-.1a1.6 1.6 0 0 0-2.7 1.1v.3a1.9 1.9 0 1 1-3.8 0v-.2a1.6 1.6 0 0 0-2.8-1.1l-.1.1a1.9 1.9 0 1 1-2.7-2.7l.1-.1a1.6 1.6 0 0 0-1.1-2.7h-.3a1.9 1.9 0 1 1 0-3.8h.2a1.6 1.6 0 0 0 1.1-2.8l-.1-.1a1.9 1.9 0 1 1 2.7-2.7l.1.1a1.6 1.6 0 0 0 2.7-1.1v-.3a1.9 1.9 0 1 1 3.8 0v.2a1.6 1.6 0 0 0 2.8 1.1l.1-.1a1.9 1.9 0 1 1 2.7 2.7l-.1.1a1.6 1.6 0 0 0 1.1 2.7h.3a1.9 1.9 0 1 1 0 3.8h-.2a1.6 1.6 0 0 0-1.5 1.1Z"/>',
	search: '<circle cx="11" cy="11" r="7"/><path d="m20 20-3.5-3.5"/>',
	refresh: '<path d="M20 11.5A8 8 0 1 0 18.4 17"/><path d="M20.5 5v6h-6"/>',
	download: '<path d="M12 3.5v11"/><path d="m7.5 10 4.5 4.5 4.5-4.5"/><path d="M4 19.5h16"/>',
	clock: '<circle cx="12" cy="12" r="9"/><path d="M12 7v5.3l3.4 2"/>',
	filter: '<path d="M3.5 5.5h17l-6.5 7.6V19l-4 2v-7.9L3.5 5.5Z"/>',
	up: '<path d="m6 14 6-6 6 6"/>',
	down: '<path d="m6 10 6 6 6-6"/>',
	alert: '<path d="M12 3.5 2.8 19.5h18.4L12 3.5Z"/><path d="M12 10v4"/><path d="M12 17.2h.01"/>',
	activity: '<path d="M3 12h4l2.5-6 4.5 12 2.5-6h4"/>',
	block: '<circle cx="12" cy="12" r="8.5"/><path d="m6 6 12 12"/>',
	db: '<ellipse cx="12" cy="6" rx="8" ry="3"/><path d="M4 6v12c0 1.7 3.6 3 8 3s8-1.3 8-3V6"/><path d="M4 12c0 1.7 3.6 3 8 3s8-1.3 8-3"/>',
	net: '<circle cx="12" cy="12" r="9"/><path d="M3.2 9h17.6M3.2 15h17.6"/><circle cx="12" cy="12" r="2.6"/>',
	bell: '<path d="M18 9a6 6 0 1 0-12 0c0 5-2 6.5-2 6.5h16S18 14 18 9Z"/><path d="M13.7 19.5a2 2 0 0 1-3.4 0"/>',
	link: '<path d="M10 13.5a4 4 0 0 0 5.7.3l3-3a4 4 0 0 0-5.7-5.7l-1.7 1.7"/><path d="M14 10.5a4 4 0 0 0-5.7-.3l-3 3a4 4 0 0 0 5.7 5.7l1.7-1.7"/>'
};

/* ------------------------------------------------------------------ */
/* Module catalogue                                                     */
/* ------------------------------------------------------------------ */

var CONSOLE_MODULES = [
	{ key: 'dashboard', label: '总览仪表盘', group: 'monitor', icon: 'gauge',
	  desc: '全局运行态势、关键指标与引擎健康一屏总览' },
	{ key: 'traffic', label: '流量与趋势', group: 'monitor', icon: 'trend',
	  desc: '协议活动时间序列、分桶明细与实时行为流' },
	{ key: 'ranking', label: '排行分析', group: 'monitor', icon: 'rank',
	  desc: '终端 / 域名资产 / 应用分类 / 端口 / 协议多维排行' },
	{ key: 'events', label: '事件与告警', group: 'security', icon: 'shield',
	  desc: '按风险等级区分的阻断、规则命中与准入异常事件' },
	{ key: 'policy', label: '策略与审计', group: 'security', icon: 'policy',
	  desc: '审计规则命中矩阵、运行追踪与操作审计日志' },
	{ key: 'device', label: '设备状态', group: 'ops', icon: 'chip',
	  desc: '采集引擎健康、NPU 硬卸载流表、存储与外发链路' }
];

var MODULE_GROUPS = [
	{ key: 'monitor', label: '监控' },
	{ key: 'security', label: '安全' },
	{ key: 'ops', label: '运维' },
	{ key: 'workspace', label: '明细工作台' }
];

var WORKSPACE_TABS = [
	{ key: 'stream', label: '实时行为流', icon: 'flow' },
	{ key: 'clients', label: '终端行为画像', icon: 'users' },
	{ key: 'domains', label: '热门域名排行', icon: 'globe' },
	{ key: 'report', label: '合规报表', icon: 'chart' },
	{ key: 'admission', label: '终端准入', icon: 'key' },
	{ key: 'rules', label: '规则与告警', icon: 'rules' },
	{ key: 'settings', label: '引擎设置', icon: 'settings' }
];

var PROTOS = [ 'DNS', 'HTTP', 'TLS', 'QUIC', 'L4' ];
var ACTIONS = [ 'ALLOW', 'SQM_BLOCK' ];

/* ------------------------------------------------------------------ */
/* Formatting helpers                                                   */
/* ------------------------------------------------------------------ */

function pctText(part, total) {
	var p = Number(part || 0), t = Number(total || 0);

	if (!(t > 0))
		return '0.0%';
	return (p * 100 / t).toFixed(1) + '%';
}

function ratioPct(part, total) {
	var p = Number(part || 0), t = Number(total || 0);

	if (!(t > 0))
		return 0;
	return Math.max(0, Math.min(100, Math.round(p * 100 / t)));
}

function barCell(pct, cls) {
	return E('div', { 'class': 'zac-bar' }, [
		E('span', { 'class': 'zac-bar-fill' + (cls ? ' ' + cls : ''), style: 'width:' + pct + '%' })
	]);
}

function led(state) {
	return E('span', { 'class': 'zac-led is-' + state, 'aria-hidden': 'true' });
}

function kv(label, value, opts) {
	var o = opts || {};

	return E('div', { 'class': 'zac-kv' + (o.wide ? ' is-wide' : '') }, [
		E('span', { 'class': 'zac-kv-label' }, label),
		E('span', { 'class': 'zac-kv-value' + (o.mono ? ' is-mono' : '') }, value)
	]);
}

/* ------------------------------------------------------------------ */
/* Risk classification                                                   */
/*                                                                     */
/* Derived strictly from fields that already exist in the audit stream: */
/*   - action == SQM_BLOCK            -> critical                       */
/*   - rule severity alert / warn / info-> high / medium / low          */
/*   - plain ALLOW record             -> info                           */
/* ------------------------------------------------------------------ */

var RISK = {
	critical: { label: '严重', cls: 'is-critical' },
	high: { label: '高', cls: 'is-high' },
	medium: { label: '中', cls: 'is-medium' },
	low: { label: '低', cls: 'is-low' },
	info: { label: '提示', cls: 'is-info' }
};

function severityRisk(sev) {
	if (sev === 'alert')
		return 'critical';
	if (sev === 'warn')
		return 'high';
	if (sev === 'info')
		return 'low';
	return 'info';
}

function recordRisk(rec) {
	if (String(rec && rec.action || '') === 'SQM_BLOCK')
		return 'critical';
	return 'info';
}

function riskBadge(key) {
	var r = RISK[key] || RISK.info;

	return E('span', { 'class': 'zac-risk ' + r.cls }, r.label);
}

function severityBadge(sev) {
	var key = severityRisk(sev);

	return E('span', { 'class': 'zac-risk ' + (RISK[key] || RISK.info).cls },
		sev === 'alert' ? '严重' : (sev === 'warn' ? '警告' : (sev === 'info' ? '提示' : String(sev || '-'))));
}

/* ------------------------------------------------------------------ */
/* Small shared card builders                                           */
/* ------------------------------------------------------------------ */

function card(title, opts, children) {
	var o = opts || {};

	/*
	 * NOTE: plain <div> wrappers are used on purpose. Several LuCI themes
	 * (e.g. luci-theme-design) apply `header { position: fixed }` to the
	 * bare element, which would tear the console layout apart.
	 */
	return E('div', { 'class': 'zac-card' + (o.cls ? ' ' + o.cls : '') }, [
		E('div', { 'class': 'zac-card-head' }, [
			E('div', { 'class': 'zac-card-head-main' }, [
				o.icon ? icon(ICONS[o.icon], 'zac-card-ico') : null,
				E('div', {}, [
					E('h3', { 'class': 'zac-card-title' }, title),
					o.sub ? E('div', { 'class': 'zac-card-sub' }, o.sub) : null
				])
			]),
			o.actions ? E('div', { 'class': 'zac-card-actions' }, o.actions) : null
		]),
		E('div', { 'class': 'zac-card-body' }, children)
	]);
}

function table(cols, rows, opts) {
	var o = opts || {};

	return E('div', { 'class': 'zac-table-wrap' + (o.scroll ? ' is-scroll' : '') }, [
		E('table', { 'class': 'zac-table' + (o.dense ? ' is-dense' : '') }, [
			E('thead', {}, [
				E('tr', {}, cols.map(function(c) {
					return E('th', { scope: 'col', 'class': c.num ? 'is-num' : '' }, c.label);
				}))
			]),
			E('tbody', {}, rows.length ? rows : [
				E('tr', { 'class': 'zac-table-empty-row' }, [
					E('td', { colspan: String(cols.length) }, o.empty || '暂无数据')
				])
			])
		])
	]);
}

/* ------------------------------------------------------------------ */
/* Command bar                                                          */
/* ------------------------------------------------------------------ */

function renderCommandBar(ctx, data) {
	var host = ctx.host;
	var st = data.status || {};
	var running = !!(st.running && st.enabled);
	var uciEnabled = host.uciEnabled;

	function filterSelect(label, options, value, onChange) {
		var sel = E('select', {
			'class': 'zac-filter-select',
			'aria-label': label,
			'title': label,
			change: function(ev) { onChange(ev.target.value); }
		}, options.map(function(o) {
			return E('option', {
				value: String(o[0]),
				selected: String(o[0]) === String(value) ? 'selected' : null
			}, o[1]);
		}));

		return E('label', { 'class': 'zac-filter' }, [
			E('span', { 'class': 'zac-filter-label' }, label),
			sel
		]);
	}

	var winOptions = [
		[ '900', '15 分钟' ], [ '3600', '1 小时' ], [ '21600', '6 小时' ],
		[ '86400', '24 小时' ], [ '0', '全部' ]
	];
	var protoOptions = [[ '', '全部协议' ]].concat(PROTOS.map(function(p) { return [ p, p ]; }));
	var actionOptions = [
		[ '', '全部动作' ], [ 'ALLOW', 'ALLOW 放行' ], [ 'SQM_BLOCK', 'SQM_BLOCK 阻断' ]
	];
	var rangeOptions = [
		[ '0', '全部时间' ], [ '900', '15 分钟' ], [ '3600', '1 小时' ],
		[ '21600', '6 小时' ], [ '86400', '24 小时' ]
	];

	var queryInput = E('input', {
		type: 'text',
		'class': 'zac-filter-input',
		'placeholder': '域名 / SNI / IP / 扩展信息',
		'value': host.filterQuery || '',
		'aria-label': '行为关键字过滤',
		'title': '按 / 聚焦关键字输入，Esc 清除',
		'autocomplete': 'off',
		'spellcheck': 'false',
		'enterkeyhint': 'search'
	});

	var macInput = E('input', {
		type: 'text',
		'class': 'zac-filter-input is-mac',
		'placeholder': '终端 MAC',
		'value': host.filterMac || '',
		'aria-label': '终端 MAC 过滤',
		'title': '按终端 MAC 过滤（支持 AA:BB:.. 前缀）',
		'autocomplete': 'off',
		'spellcheck': 'false',
		'enterkeyhint': 'search'
	});

	var applyFilters = function() {
		host.applyFilter({
			q: queryInput.value.trim(),
			mac: macInput.value.trim()
		});
	};

	queryInput.addEventListener('keydown', function(ev) {
		if (ev.key === 'Enter') {
			ev.preventDefault();
			applyFilters();
		}
	});
	macInput.addEventListener('keydown', function(ev) {
		if (ev.key === 'Enter') {
			ev.preventDefault();
			applyFilters();
		}
	});

	var activeFilters = 0;
	if (host.filterProto) activeFilters++;
	if (host.filterAction) activeFilters++;
	if (host.filterQuery) activeFilters++;
	if (host.filterMac) activeFilters++;
	if (Number(host.filterWindow || 0) > 0) activeFilters++;

	var filterBar = E('div', {
		'class': 'zac-cmdbar-filters',
		'role': 'search',
		'aria-label': '审计记录与统计筛选'
	}, nonNull([
		filterSelect('统计窗口', winOptions, host.overviewWindow, function(v) {
			host.overviewWindow = Number(v) || 0;
			host.refreshView(true);
		}),
		filterSelect('记录范围', rangeOptions, host.filterWindow, function(v) {
			host.applyFilter({ window: Number(v) || 0 });
		}),
		filterSelect('协议', protoOptions, host.filterProto, function(v) {
			host.applyFilter({ proto: v });
		}),
		filterSelect('动作', actionOptions, host.filterAction, function(v) {
			host.applyFilter({ action: v });
		}),
		E('label', { 'class': 'zac-filter is-grow' }, [
			E('span', { 'class': 'zac-filter-label' }, '关键字'),
			queryInput
		]),
		E('label', { 'class': 'zac-filter' }, [
			E('span', { 'class': 'zac-filter-label' }, '终端'),
			macInput
		]),
		E('div', { 'class': 'zac-filter-actions' }, [
			E('span', {
				'class': 'zac-filter-state' + (activeFilters ? ' is-active' : ''),
				'role': 'status',
				'aria-live': 'polite',
				'data-role': 'filter-state'
			}, activeFilters ? ('已筛选 ' + activeFilters + ' 项') : '未筛选'),
			E('button', {
				type: 'button',
				'class': 'zac-btn is-primary',
				title: '应用关键字与终端过滤',
				click: applyFilters
			}, [ icon(ICONS.search), E('span', {}, '查询') ]),
			E('button', {
				type: 'button',
				'class': 'zac-btn',
				title: '清除全部过滤条件',
				click: function() {
					host.filterMac = '';
					host.filterProto = '';
					host.filterAction = '';
					host.filterQuery = '';
					host.filterWindow = 0;
					host.filterSort = 'time_desc';
					host.page = 1;
					host.refreshView(true);
				}
			}, [ icon(ICONS.refresh), E('span', {}, '重置') ])
		])
	]));

	var nowSec = Math.floor(Date.now() / 1000);
	var brand = E('div', { 'class': 'zac-cmdbar-brand' }, [
		E('div', { 'class': 'zac-cmdbar-brand-main' }, [
			led(running ? 'ok' : (uciEnabled ? 'warn' : 'off')),
			E('div', {}, [
				E('div', { 'class': 'zac-cmdbar-title' }, 'NPU 行为审计控制台'),
				E('div', { 'class': 'zac-cmdbar-sub' }, running
					? ('ZCAM ' + ctx.fmtNum(st.hw_zcam_flows) + ' / SE-HASH ' + ctx.fmtNum(st.hw_ddr_flows) +
					   ' · 自检 ' + (st.selftest_ok ? '通过' : '未就绪') +
					   (st.uptime_sec ? ' · 运行 ' + ctx.fmtUptime(st.uptime_sec) : ''))
					: (uciEnabled ? '审计已启用但守护进程未响应' : '审计待机中（内核 Static Key = NOP · 0 KiB 动态内存）'))
			])
		]),
		E('div', { 'class': 'zac-cmdbar-meta' }, nonNull([
			st.device_id ? kv('设备', st.device_id, { mono: true }) : null,
			st.site_id ? kv('站点', st.site_id, { mono: true }) : null,
			kv('内存记录', ctx.fmtNum(st.stored_records) + ' / ' + ctx.fmtNum(st.max_records || 0)),
			kv('唯一域名', ctx.fmtNum(st.unique_domains))
		]))
	]);

	var actions = E('div', { 'class': 'zac-cmdbar-actions' }, [
		E('time', {
			'class': 'zac-clock',
			'data-role': 'updated',
			'datetime': new Date(nowSec * 1000).toISOString(),
			'title': '当前时间 · 上次刷新 ' + (host.lastUpdated ?
				ctx.fmtTime(Math.floor(host.lastUpdated / 1000)) : '-')
		}, ctx.fmtClock(nowSec, true)),
		E('label', {
			'class': 'zac-auto',
			'title': '每 5 秒刷新页面数据；页面隐藏时自动暂停'
		}, [
			E('input', {
				type: 'checkbox',
				'aria-label': '自动刷新',
				checked: host.autoRefresh ? 'checked' : null,
				change: function(ev) { host.setAutoRefresh(ev.target.checked); }
			}),
			E('span', {}, '自动刷新')
		]),
		E('button', {
			type: 'button',
			'class': 'zac-btn',
			'data-role': 'refresh-btn',
			'title': '立即刷新状态与记录',
			'aria-label': host._loading ? '正在刷新' : '立即刷新',
			'disabled': host._loading ? 'disabled' : null,
			click: function() { if (!host._loading) host.refreshView(true); }
		}, [ icon(ICONS.refresh), E('span', { 'data-role': 'btn-label' },
			host._loading ? '刷新中…' : '刷新') ]),
		E('button', {
			type: 'button',
			'class': 'zac-btn',
			'data-export-kind': 'records',
			'data-base-label': '导出',
			'title': '导出当前筛选的审计记录 (JSONL)',
			'disabled': host._exporting ? 'disabled' : null,
			click: function() { host.exportText('records', 'zte-audit-records.jsonl'); }
		}, [ icon(ICONS.download), E('span', { 'data-role': 'btn-label' },
			host._exporting === 'records' ? '导出中…' : '导出') ]),
		E('button', {
			type: 'button',
			'class': 'zac-btn ' + (running ? 'is-danger' : 'is-primary'),
			title: running ? '停用审计采集' : '启用审计采集',
			disabled: host._saving ? 'disabled' : null,
			click: function() {
				if (host._saving)
					return;
				if (host.activeTab === 'settings' && host._draft && host.draftDirty()) {
					host.notifyDraftPending();
					return;
				}
				var s = host.readUciSettings();

				s.enabled = !(running || uciEnabled);
				host.saveSettings(s);
			}
		}, host._saving ? '处理中…' : (running ? '停用审计' : '启用审计'))
	]);

	return E('div', { 'class': 'zac-cmdbar' }, [
		E('div', { 'class': 'zac-cmdbar-row is-top' }, [ brand, actions ]),
		E('div', { 'class': 'zac-cmdbar-row is-filters' }, [ filterBar ])
	]);
}

/* ------------------------------------------------------------------ */
/* Navigation rail                                                      */
/* ------------------------------------------------------------------ */

function renderNav(ctx, data) {
	var host = ctx.host;
	var st = data.status || {};
	var active = host.consoleModule;
	var items = [];

	MODULE_GROUPS.forEach(function(group) {
		var list = [];

		if (group.key === 'workspace') {
			WORKSPACE_TABS.forEach(function(t) {
				var def = host.workspaceDef ? host.workspaceDef(t.key) : null;
				list.push({
					key: 'tab:' + t.key,
					label: t.label,
					icon: t.icon,
					desc: def && def.desc ? def.desc : t.label,
					badge: host.workspaceBadge(t.key, st),
					active: active === 'workspace' && host.activeTab === t.key,
					click: function() { host.openWorkspace(t.key); }
				});
			});
		} else {
			CONSOLE_MODULES.filter(function(m) { return m.group === group.key; })
				.forEach(function(m) {
					list.push({
						key: m.key,
						label: m.label,
						icon: m.icon,
						desc: m.desc || m.label,
						badge: null,
						active: active === m.key,
						click: function() { host.openModule(m.key); }
					});
				});
		}

		if (!list.length)
			return;

		items.push(E('div', { 'class': 'zac-nav-group' }, [
			E('div', { 'class': 'zac-nav-group-title' }, group.label),
			E('ul', { 'class': 'zac-nav-list' }, list.map(function(it) {
				return E('li', {}, [
					E('button', {
						type: 'button',
						'class': 'zac-nav-item' + (it.active ? ' is-active' : ''),
						'aria-current': it.active ? 'page' : null,
						'data-module': it.key,
						'title': it.desc,
						click: it.click
					}, [
						icon(ICONS[it.icon] || ICONS.gauge, 'zac-nav-ico'),
						E('span', { 'class': 'zac-nav-label' }, it.label),
						it.badge ? E('span', {
							'class': 'zac-nav-badge',
							'aria-label': String(it.badge) + ' 条待关注'
						}, String(it.badge)) : null
					])
				]);
			}))
		]));
	});

	return E('nav', { 'class': 'zac-nav', 'aria-label': '控制台模块导航' }, items);
}

/* ------------------------------------------------------------------ */
/* Module 1 - dashboard                                                  */
/* ------------------------------------------------------------------ */

function renderDashboard(ctx, data) {
	var host = ctx.host;
	var st = data.status || {};
	var sum = data.summary || {};
	var running = !!(st.running && st.enabled);

	if (!running) {
		return E('div', { 'class': 'zac-empty' }, [
			icon(ICONS.shield, 'zac-empty-ico'),
			E('div', { 'class': 'zac-empty-title' }, 'NPU 行为审计当前未启用'),
			E('p', { 'class': 'zac-empty-desc' }, '点击右上角“启用审计”后，本页将实时展示协议活动趋势、终端与域名排行、风险事件分布以及采集引擎健康状态。')
		]);
	}

	var totalHits = Number(sum.total_hits || 0);
	var protoTotal = Number(sum.dns_hits || 0) + Number(sum.http_hits || 0) +
		Number(sum.tls_hits || 0) + Number(sum.quic_hits || 0) + Number(sum.l4_hits || 0);
	var blockHits = Number(sum.block_hits || 0);

	var ruleHitShare = ratioPct(sum.rule_hits || st.rule_alerts, totalHits);
	var kpiDefs = [
		{ label: '捕获连接', value: st.total_events, unit: '条',
		  foot: '内存保留 ' + ctx.fmtNum(st.stored_records) + ' / ' + ctx.fmtNum(st.max_records || 0),
		  bar: ratioPct(st.stored_records, st.max_records), barCls: 'is-accent',
		  barTitle: '内存记录占用率',
		  icon: 'activity', drill: function() { host.openWorkspace('stream'); } },
		{ label: '窗口命中', value: totalHits, unit: '次',
		  foot: '聚合记录 ' + ctx.fmtNum(sum.records) + ' 条 · 窗口 ' + ctx.fmtNum(sum.window_sec || 0) + 's',
		  bar: 0, icon: 'trend', drill: function() { host.openModule('traffic'); } },
		{ label: 'DNS 查询', value: st.dns_hits, unit: '次',
		  foot: '唯一域名 ' + ctx.fmtNum(st.unique_domains) + ' 个',
		  bar: ratioPct(sum.dns_hits, protoTotal), barCls: 'is-dns',
		  barTitle: '窗口内协议占比',
		  icon: 'globe', drill: function() { host.drillProto('DNS'); } },
		{ label: 'TLS / HTTP', value: Number(st.tls_hits || 0) + Number(st.http_hits || 0), unit: '次',
		  foot: 'ECH 加密扩展 ' + ctx.fmtNum(st.ech_hits) + ' 次',
		  bar: ratioPct(Number(sum.tls_hits || 0) + Number(sum.http_hits || 0), protoTotal), barCls: 'is-tls',
		  barTitle: '窗口内协议占比',
		  icon: 'link', drill: function() { host.drillProto('TLS'); } },
		{ label: 'QUIC v1/v2', value: st.quic_hits, unit: '次',
		  foot: '后量子 2 包 ' + ctx.fmtNum(st.pq_2pkt_hits) + ' 次',
		  bar: ratioPct(sum.quic_hits, protoTotal), barCls: 'is-quic',
		  barTitle: '窗口内协议占比',
		  icon: 'shield', drill: function() { host.drillProto('QUIC'); } },
		{ label: '活跃终端', value: st.active_clients, unit: '台',
		  foot: '准入未登记 ' + ctx.fmtNum(st.admission_unknown) + ' 台',
		  bar: 0, icon: 'users', drill: function() { host.openWorkspace('clients'); } },
		{ label: 'SQM 阻断', value: st.sqm_block_hits, unit: '次',
		  foot: '占窗口命中 ' + pctText(blockHits, totalHits),
		  bar: ratioPct(blockHits, totalHits), barCls: 'is-danger',
		  barTitle: '阻断占窗口命中比例',
		  icon: 'block', drill: function() { host.openModule('events'); } },
		{ label: '规则命中', value: st.rule_alerts, unit: '次',
		  foot: '占窗口命中 ' + pctText(sum.rule_hits || 0, totalHits) +
			' · 启用 ' + ctx.fmtNum(st.rules_enabled || 0) + ' / ' + ctx.fmtNum(st.rules_total || 0) + ' 条',
		  bar: ruleHitShare, barCls: 'is-warn', barTitle: '规则命中占窗口命中比例',
		  icon: 'rules', drill: function() { host.openWorkspace('rules'); } }
	];

	var kpiBand = E('div', { 'class': 'zac-kpi-band' }, kpiDefs.map(function(k) {
		var hasBar = Number(k.bar) > 0;
		return E('button', {
			type: 'button',
			'class': 'zac-kpi',
			title: k.label + ' · 点击下钻',
			click: k.drill
		}, [
			E('div', { 'class': 'zac-kpi-top' }, [
				icon(ICONS[k.icon], 'zac-kpi-ico'),
				E('span', { 'class': 'zac-kpi-label' }, k.label),
				E('span', { 'class': 'zac-kpi-unit' }, k.unit)
			]),
			E('div', { 'class': 'zac-kpi-value' }, ctx.fmtNum(k.value)),
			E('div', { 'class': 'zac-kpi-foot' }, k.foot),
			E('div', {
				'class': 'zac-kpi-bar' + (hasBar ? '' : ' is-zero'),
				'title': k.barTitle || null,
				'aria-hidden': 'true'
			}, [
				E('span', {
					'class': 'zac-bar-fill ' + (k.barCls || 'is-accent'),
					style: 'width:' + (hasBar ? k.bar : 0) + '%'
				})
			])
		]);
	}));

	/* --- risk distribution ---------------------------------------- */

	var alerts = host.computeAlerts(data);
	var rules = (data.rules && data.rules.rules) || [];
	var ruleSev = { critical: 0, high: 0, medium: 0, low: 0 };
	var blockedRecords = (data.list && data.list.records || []).filter(function(r) {
		return recordRisk(r) === 'critical';
	});

	rules.forEach(function(r) {
		if (!r.enabled)
			return;
		var key = severityRisk(r.severity);

		ruleSev[key] = (ruleSev[key] || 0) + Number(r.hits || 0);
	});

	var riskBuckets = [
		{ key: 'critical', label: '严重 · 策略阻断', count: Number(st.sqm_block_hits || 0),
		  hint: 'SQM 阻断动作累计次数' },
		{ key: 'high', label: '高 · 严重规则命中', count: ruleSev.critical || 0,
		  hint: 'severity=alert 规则累计命中' },
		{ key: 'medium', label: '中 · 警告规则命中', count: ruleSev.high || 0,
		  hint: 'severity=warn 规则累计命中' },
		{ key: 'low', label: '低 · 提示规则命中', count: ruleSev.medium || 0,
		  hint: 'severity=info 规则累计命中' },
		{ key: 'info', label: '提示 · 引擎告警', count: alerts.length,
		  hint: '引擎与采集链路告警条数' }
	];
	var riskTotal = riskBuckets.reduce(function(a, b) { return a + b.count; }, 0) || 1;

	var riskCard = card('风险等级分布', {
		icon: 'shield',
		sub: '按严重度分层的策略阻断与规则命中',
		cls: 'zac-span-2'
	}, [
		E('div', { 'class': 'zac-risk-stack' }, [
			E('div', { 'class': 'zac-risk-stack-bar' }, riskBuckets.map(function(b) {
				if (!b.count)
					return null;
				return E('span', {
					'class': 'zac-risk-stack-seg ' + (RISK[b.key] || RISK.info).cls,
					style: 'width:' + (b.count * 100 / riskTotal) + '%',
					title: b.label + ' ' + ctx.fmtNum(b.count)
				});
			})),
			E('div', { 'class': 'zac-risk-legend' }, riskBuckets.map(function(b) {
				return E('div', { 'class': 'zac-risk-legend-item' }, [
					E('span', { 'class': 'zac-risk-dot ' + (RISK[b.key] || RISK.info).cls }),
					E('span', { 'class': 'zac-risk-legend-label' }, b.label),
					E('span', { 'class': 'zac-risk-legend-count' }, ctx.fmtNum(b.count)),
					E('span', { 'class': 'zac-risk-legend-pct' }, pctText(b.count, riskTotal))
				]);
			}))
		])
	]);

	/* --- engine health -------------------------------------------- */

	var healthItems = [
		{ label: '守护进程', ok: running, value: running ? '运行中' : '未运行' },
		{ label: 'NPU 自检', ok: !!st.selftest_ok, value: st.selftest_ok ? '通过' : '未就绪' },
		{ label: '环形丢弃', ok: Number(st.dropped_ring || 0) === 0,
		  value: ctx.fmtNum(st.dropped_ring) + ' 条' },
		{ label: '持久化错误', ok: Number(st.persist_errors || 0) === 0,
		  value: ctx.fmtNum(st.persist_errors) + ' 次' },
		{ label: 'Drain 错误', ok: Number(st.drain_errors || 0) === 0,
		  value: ctx.fmtNum(st.drain_errors) + ' 次' },
		{ label: 'QUIC 预算跳过', ok: Number(st.quic_budget_skips || 0) === 0,
		  value: ctx.fmtNum(st.quic_budget_skips) + ' 次' }
	];

	var healthCard = card('采集引擎健康', {
		icon: 'chip',
		sub: '守护进程与 NPU 采集链路',
		actions: [
			E('button', {
				type: 'button', 'class': 'zac-btn is-ghost',
				click: function() { host.openModule('device'); }
			}, '设备详情')
		]
	}, [
		E('div', { 'class': 'zac-health-list' }, healthItems.map(function(h) {
			return E('div', { 'class': 'zac-health-row' }, [
				led(h.ok ? 'ok' : 'bad'),
				E('span', { 'class': 'zac-health-label' }, h.label),
				E('span', { 'class': 'zac-health-value' }, h.value)
			]);
		}))
	]);

	/* --- trend + donut -------------------------------------------- */

	var modeBtns = [ [ 'area', '面积' ], [ 'bar', '柱状' ] ].map(function(m) {
		return E('button', {
			type: 'button',
			'class': 'zac-seg-btn' + (host.trendMode === m[0] ? ' is-active' : ''),
			'aria-pressed': host.trendMode === m[0] ? 'true' : 'false',
			click: function() {
				host.setTrendMode(m[0]);
			}
		}, m[1]);
	});

	var trendCard = card('协议活动趋势', {
		icon: 'trend',
		sub: '每桶 ' + ctx.fmtNum(Math.round(Number(sum.bucket_sec || 60))) + ' 秒 · 悬停查看分项',
		cls: 'zac-span-2',
		actions: [ E('div', { 'class': 'zac-seg' }, modeBtns) ]
	}, [
		Number(totalHits) > 0
			? rawSvg('div', { 'class': 'zac-chart' }, ctx.buildTrendSvg(sum, host.trendMode))
			: E('div', { 'class': 'zac-chart is-empty' }, '当前统计窗口内暂无协议活动记录'),
		E('div', { 'class': 'zac-legend' }, [
			[ 'dns', 'DNS' ], [ 'http', 'HTTP' ], [ 'tls', 'TLS' ],
			[ 'quic', 'QUIC' ], [ 'l4', 'L4' ]
		].map(function(s) {
			return E('span', { 'class': 'zac-legend-item' }, [
				E('span', { 'class': 'zac-legend-swatch zac-bg-' + s[0] }),
				E('span', {}, s[1])
			]);
		}))
	]);

	var protoRows = [
		[ 'DNS', sum.dns_hits ], [ 'HTTP', sum.http_hits ], [ 'TLS', sum.tls_hits ],
		[ 'QUIC', sum.quic_hits ], [ 'L4', sum.l4_hits ]
	];
	var donutLegendRows = protoRows.map(function(r) {
		return E('div', { 'class': 'zac-legend-row zaudit-legend-row' }, [
			E('span', { 'class': 'zac-legend-swatch zac-bg-' + r[0].toLowerCase() }),
			E('span', { 'class': 'zac-legend-name' }, r[0]),
			E('span', { 'class': 'zac-legend-val' }, ctx.fmtNum(r[1])),
			E('span', { 'class': 'zac-legend-pct' }, pctText(r[1], protoTotal))
		]);
	});

	var donutCard = card('协议构成', {
		icon: 'net',
		sub: '按窗口命中次数占比'
	}, [
		E('div', { 'class': 'zac-donut-wrap' }, [
			rawSvg('div', { 'class': 'zac-donut-chart', 'data-role': 'donut' }, ctx.buildDonutSvg(sum)),
			E('div', { 'class': 'zac-donut-legend' }, donutLegendRows)
		])
	]);
	host._donutLegendRows = donutLegendRows;

	/* --- top lists ------------------------------------------------- */

	function topList(items, kind) {
		if (!items.length)
			return E('div', { 'class': 'zac-empty-inline' }, '当前窗口暂无数据。');

		var max = 1;

		items.forEach(function(it) {
			if (Number(it.hits || 0) > max)
				max = Number(it.hits);
		});

		return E('div', { 'class': 'zac-rank-list' }, items.map(function(it, idx) {
			var pct = Math.max(3, Math.round(Number(it.hits || 0) * 100 / max));
			var label = kind === 'domain' ? it.host : (it.hostname || it.mac || '-');

			return E('div', { 'class': 'zac-rank-row' }, [
				E('span', { 'class': 'zac-rank-idx' }, String(idx + 1)),
				E('div', { 'class': 'zac-rank-main' }, [
					E('div', { 'class': 'zac-rank-top' }, [
						E('button', {
							type: 'button',
							'class': 'zac-link zac-rank-label',
							click: function() {
								if (kind === 'domain')
									host.drillDomain(it.host);
								else
									host.drillClient(it.mac);
							}
						}, label),
						Number(it.block || 0) > 0
							? E('span', { 'class': 'zac-risk is-critical' }, '阻断 ' + ctx.fmtNum(it.block))
							: null,
						E('span', { 'class': 'zac-rank-val' }, ctx.fmtNum(it.hits))
					]),
					E('div', { 'class': 'zac-bar-track' }, [
						E('span', { 'class': 'zac-bar-fill is-accent', style: 'width:' + pct + '%' })
					])
				])
			]);
		}));
	}

	var topDomainCard = card('热门域名 / SNI', {
		icon: 'globe',
		sub: 'Top ' + (sum.top_domains || []).length + ' · 点击下钻行为流'
	}, [ topList(sum.top_domains || [], 'domain') ]);

	var topClientCard = card('活跃终端', {
		icon: 'users',
		sub: 'Top ' + (sum.top_clients || []).length + ' · 点击下钻行为流'
	}, [ topList(sum.top_clients || [], 'client') ]);

	var ruleCard = card('规则命中态势', {
		icon: 'rules',
		sub: '启用 ' + ctx.fmtNum(sum.rules_enabled || 0) + ' 条 · 累计命中 ' + ctx.fmtNum(sum.rule_hits || 0) + ' 次',
		actions: [
			E('button', {
				type: 'button', 'class': 'zac-btn is-ghost',
				click: function() { host.openModule('policy'); }
			}, '策略详情')
		]
	}, (sum.top_rules || []).length ? E('div', { 'class': 'zac-rank-list' }, (sum.top_rules || []).map(function(r, idx) {
		return E('div', { 'class': 'zac-rank-row' }, [
			E('span', { 'class': 'zac-rank-idx' }, String(idx + 1)),
			E('div', { 'class': 'zac-rank-main' }, [
				E('div', { 'class': 'zac-rank-top' }, [
					E('button', {
						type: 'button', 'class': 'zac-link zac-rank-label',
						click: function() { host.openWorkspace('rules'); }
					}, r.name || r.id || '-'),
					severityBadge(r.severity),
					E('span', { 'class': 'zac-rank-val' }, '命中 ' + ctx.fmtNum(r.hits))
				]),
				E('div', { 'class': 'zac-rank-sub' },
					(r.last_target ? '最近目标 ' + r.last_target + ' · ' : '') + (r.last_ts ? ctx.fmtTime(r.last_ts) : ''))
			])
		]);
	})) : E('div', { 'class': 'zac-empty-inline' }, '当前暂无规则命中（可在“规则与告警”中配置关注规则）。'));

	return E('div', { 'class': 'zac-grid' }, [
		kpiBand,
		trendCard,
		donutCard,
		healthCard,
		riskCard,
		topDomainCard,
		topClientCard,
		ruleCard
	]);
}

/* ------------------------------------------------------------------ */
/* Module 2 - traffic & trends                                          */
/* ------------------------------------------------------------------ */

function renderTraffic(ctx, data) {
	var host = ctx.host;
	var sum = data.summary || {};
	var buckets = sum.buckets || [];
	var recs = (data.list && data.list.records) || [];

	var modeBtns = [ [ 'area', '面积趋势' ], [ 'bar', '柱状对比' ] ].map(function(m) {
		return E('button', {
			type: 'button',
			'class': 'zac-seg-btn' + (host.trendMode === m[0] ? ' is-active' : ''),
			'aria-pressed': host.trendMode === m[0] ? 'true' : 'false',
			click: function() {
				host.setTrendMode(m[0]);
			}
		}, m[1]);
	});

	var trendCard = card('协议活动时间序列', {
		icon: 'trend',
		sub: '窗口 ' + ctx.fmtNum(sum.window_sec || 0) + ' 秒 · 每桶 ' + ctx.fmtNum(Number(sum.bucket_sec || 60)) + ' 秒 · 共 ' + buckets.length + ' 桶',
		cls: 'zac-span-2',
		actions: [ E('div', { 'class': 'zac-seg' }, modeBtns) ]
	}, [
		Number(sum.total_hits || 0) > 0
			? rawSvg('div', { 'class': 'zac-chart is-tall' }, ctx.buildTrendSvg(sum, host.trendMode))
			: E('div', { 'class': 'zac-chart is-empty' }, '当前统计窗口内暂无协议活动记录')
	]);

	/* per-protocol totals */
	var protoTotal = Number(sum.dns_hits || 0) + Number(sum.http_hits || 0) +
		Number(sum.tls_hits || 0) + Number(sum.quic_hits || 0) + Number(sum.l4_hits || 0);
	var protoCard = card('协议构成', { icon: 'net', sub: '窗口内命中占比' }, [
		E('div', { 'class': 'zac-stack-rows' }, [
			[ 'DNS', sum.dns_hits ], [ 'HTTP', sum.http_hits ], [ 'TLS', sum.tls_hits ],
			[ 'QUIC', sum.quic_hits ], [ 'L4', sum.l4_hits ]
		].map(function(p) {
			return E('div', { 'class': 'zac-stack-row' }, [
				E('span', { 'class': 'zac-stack-label' }, p[0]),
				barCell(ratioPct(p[1], protoTotal), 'zac-bg-' + p[0].toLowerCase()),
				E('span', { 'class': 'zac-stack-val' }, ctx.fmtNum(p[1])),
				E('span', { 'class': 'zac-stack-pct' }, pctText(p[1], protoTotal))
			]);
		}))
	]);

	/* action split */
	var blockHits = Number(sum.block_hits || 0);
	var allowHits = Math.max(0, Number(sum.total_hits || 0) - blockHits);
	var actionTotal = allowHits + blockHits || 1;
	var listAllow = 0, listBlock = 0;

	recs.forEach(function(r) {
		if (String(r.action || '') === 'SQM_BLOCK')
			listBlock++;
		else
			listAllow++;
	});

	var actionCard = card('动作与阻断', {
		icon: 'block',
		sub: '窗口内放行与 SQM 策略阻断对比'
	}, [
		E('div', { 'class': 'zac-action-bar' }, [
			E('span', { 'class': 'zac-action-seg is-allow',
				style: 'width:' + ratioPct(allowHits, actionTotal) + '%' }),
			E('span', { 'class': 'zac-action-seg is-block',
				style: 'width:' + ratioPct(blockHits, actionTotal) + '%' })
		]),
		E('div', { 'class': 'zac-legend' }, [
			E('span', { 'class': 'zac-legend-item' }, [
				E('span', { 'class': 'zac-legend-swatch is-allow' }),
				E('span', {}, '放行（审计）')
			]),
			E('span', { 'class': 'zac-legend-item' }, [
				E('span', { 'class': 'zac-legend-swatch is-block' }),
				E('span', {}, 'SQM 阻断')
			])
		]),
		E('div', { 'class': 'zac-stat-row' }, [
			kv('放行命中', ctx.fmtNum(allowHits), { wide: true }),
			kv('SQM 阻断', ctx.fmtNum(blockHits), { wide: true }),
			kv('阻断占比', pctText(blockHits, actionTotal), { wide: true }),
			kv('规则命中', ctx.fmtNum(sum.rule_hits || 0), { wide: true })
		]),
		E('div', { 'class': 'zac-hint' }, '当前筛选命中记录：放行 ' + ctx.fmtNum(listAllow) +
			' 条 · 阻断 ' + ctx.fmtNum(listBlock) + ' 条')
	]);

	/* bucket breakdown table */
	var bucketRows = buckets.map(function(b, idx) {
		var tot = Number(b.dns || 0) + Number(b.http || 0) + Number(b.tls || 0) +
			Number(b.quic || 0) + Number(b.l4 || 0);

		return E('tr', { 'class': 'zac-row-idx-' + (buckets.length - idx) }, [
			E('td', { 'class': 'is-mono' }, ctx.fmtClock(b.ts)),
			E('td', { 'class': 'is-num' }, ctx.fmtNum(b.dns)),
			E('td', { 'class': 'is-num' }, ctx.fmtNum(b.http)),
			E('td', { 'class': 'is-num' }, ctx.fmtNum(b.tls)),
			E('td', { 'class': 'is-num' }, ctx.fmtNum(b.quic)),
			E('td', { 'class': 'is-num' }, ctx.fmtNum(b.l4)),
			E('td', { 'class': 'is-num' + (Number(b.block || 0) > 0 ? ' is-danger' : '') }, ctx.fmtNum(b.block)),
			E('td', { 'class': 'is-num is-strong' }, ctx.fmtNum(tot)),
			E('td', {}, barCell(ratioPct(tot, protoTotal)))
		]);
	});

	var bucketCard = card('时间桶明细', {
		icon: 'chart',
		sub: '各协议命中与阻断逐桶统计',
		cls: 'zac-span-2'
	}, [
		table([
			{ label: '时间' }, { label: 'DNS', num: true }, { label: 'HTTP', num: true },
			{ label: 'TLS', num: true }, { label: 'QUIC', num: true }, { label: 'L4', num: true },
			{ label: '阻断', num: true }, { label: '合计', num: true }, { label: '占比' }
		], bucketRows, { dense: true, scroll: true, empty: '当前统计窗口内暂无时间桶数据' })
	]);

	/* live event stream */
	var streamRows = recs.slice(0, 40).map(function(r) {
		var risk = recordRisk(r);
		var flags = [];

		if (r.ech) flags.push('ECH');
		if (r.quic_v2) flags.push('QUICv2');
		if (r.pq_2pkt) flags.push('PQ-2PKT');
		if (r.hw_hash) flags.push('NPU-HASH');

		return E('tr', { 'class': 'zac-row-risk-' + risk }, [
			E('td', { 'class': 'is-mono is-dim' }, ctx.fmtTime(r.ts, false)),
			E('td', {}, riskBadge(risk)),
			E('td', {}, E('span', { 'class': 'zac-proto zac-proto-' + String(r.proto || 'l4').toLowerCase() }, r.proto || 'L4')),
			E('td', { 'class': 'is-dim' }, r.l4 || '-'),
			E('td', {}, r.hostname || r.mac || '-'),
			E('td', { 'class': 'is-mono' }, r.host || '-'),
			E('td', { 'class': 'is-mono is-dim' }, (r.peer_ip || '-') + ':' + (r.peer_port || 0)),
			E('td', { 'class': 'is-num' }, '×' + ctx.fmtNum(r.hits || 1)),
			E('td', { 'class': 'is-dim' }, flags.join(' ')),
			E('td', {}, E('button', {
				type: 'button', 'class': 'zac-link',
				click: function() { host.openRecordDetail(r); }
			}, '详情'))
		]);
	});

	var streamCard = card('实时行为流', {
		icon: 'flow',
		sub: '当前筛选命中 ' + ctx.fmtNum((data.list && data.list.total_matched) || 0) + ' 条，展示最新 ' + Math.min(40, recs.length) + ' 条',
		cls: 'zac-span-2',
		actions: [
			E('button', {
				type: 'button', 'class': 'zac-btn is-ghost',
				click: function() { host.openWorkspace('stream'); }
			}, '完整行为流')
		]
	}, [
		table([
			{ label: '时间' }, { label: '风险' }, { label: '协议' }, { label: 'L4' },
			{ label: '终端' }, { label: '目标' }, { label: '对端' }, { label: '次数', num: true },
			{ label: '特征' }, { label: '' }
		], streamRows, { dense: true, scroll: true, empty: '当前筛选条件下暂无行为记录' })
	]);

	return E('div', { 'class': 'zac-grid' }, [
		trendCard,
		protoCard,
		actionCard,
		bucketCard,
		streamCard
	]);
}

/* ------------------------------------------------------------------ */
/* Module 3 - ranking                                                   */
/* ------------------------------------------------------------------ */

var RANK_DIMS = [
	{ key: 'client', label: '终端', icon: 'users', scope: '累计',
	  desc: '按终端累计命中排序，定位活跃或异常终端' },
	{ key: 'domain', label: '域名资产', icon: 'globe', scope: '累计',
	  desc: '按访问域名 / SNI 累计命中排序，发现热点与可疑目标' },
	{ key: 'app', label: '应用分类', icon: 'rules', scope: '窗口',
	  desc: '按 SQM 应用分类 / 应用 ID 聚合，展示业务流量构成' },
	{ key: 'port', label: '端口', icon: 'net', scope: '窗口',
	  desc: '按远端端口聚合，识别常见服务与非标准端口' },
	{ key: 'proto', label: '协议', icon: 'activity', scope: '窗口',
	  desc: '按 L7 协议聚合命中与阻断占比' }
];

function appKeyLabel(ctx, key) {
	var m = /^cat:(\d+)\/app:(\d+)$/.exec(String(key || ''));

	if (!m)
		return String(key || '-');
	var cid = Number(m[1]), aid = Number(m[2]);

	if (!cid && !aid)
		return '未识别分类';
	var catName = ctx.catNames[cid] || '';
	var appName = (aid && ctx.host.appMap && ctx.host.appMap[aid]) ? ctx.host.appMap[aid] : '';

	return [ appName, catName ].filter(function(s) { return !!s; }).join(' · ') || ('分类 ' + cid);
}

function renderRanking(ctx, data) {
	var host = ctx.host;
	var dim = host.rankDim;
	var meta = null;

	RANK_DIMS.forEach(function(d) {
		if (d.key === dim)
			meta = d;
	});
	if (!meta)
		meta = RANK_DIMS[0];

	var rows = [];
	var maxHits = 1;

	if (dim === 'client') {
		rows = ((data.clients && data.clients.clients) || []).map(function(c) {
			return {
				key: c.mac,
				name: c.hostname || c.mac || '-',
				sub: (c.last_ip ? c.last_ip + ' · ' : '') + (c.mac || ''),
				hits: Number(c.total_hits || 0),
				blocks: Number(c.block_hits || 0),
				extra: [ 'DNS ' + ctx.fmtNum(c.dns_hits), 'WEB ' + ctx.fmtNum(c.web_hits), 'QUIC ' + ctx.fmtNum(c.quic_hits) ],
				last: c.last_ts,
				drill: function() { host.drillClient(c.mac); }
			};
		});
	} else if (dim === 'domain') {
		rows = ((data.domains && data.domains.domains) || []).map(function(d) {
			return {
				key: d.host,
				name: d.host || '-',
				sub: '最近终端 ' + (d.last_mac || '-'),
				hits: Number(d.hits || 0),
				blocks: Number(d.block_hits || 0),
				extra: [ 'DNS ' + ctx.fmtNum(d.dns_hits), 'TLS ' + ctx.fmtNum(d.tls_hits), 'QUIC ' + ctx.fmtNum(d.quic_hits) ],
				last: d.last_ts,
				drill: function() { host.drillDomain(d.host); }
			};
		});
	} else {
		var rep = (data.reports && data.reports[dim]) || null;
		var repRows = (rep && Array.isArray(rep.table)) ? rep.table : [];

		repRows = repRows.slice().sort(function(a, b) {
			return (Number(b.hits || 0) - Number(a.hits || 0)) ||
				(Number(b.records || 0) - Number(a.records || 0)) ||
				String(a.key || '').localeCompare(String(b.key || ''));
		});

		rows = repRows.map(function(r) {
			var key = r.key;

			if (dim === 'app')
				key = appKeyLabel(ctx, r.key);
			else if (dim === 'port')
				key = r.key + (ctx.portHints[r.key] ? ' · ' + ctx.portHints[r.key] : '');
			return {
				key: r.key,
				name: key,
				sub: dim === 'proto' ? 'L7 协议' : (dim === 'port' ? '远端端口' : '应用 / 分类'),
				hits: Number(r.hits || 0),
				blocks: Number(r.blocks || 0),
				extra: [ '记录 ' + ctx.fmtNum(r.records) ],
				last: 0,
				drill: function() {
					if (dim === 'proto')
						host.drillProto(r.key);
					else if (dim === 'port')
						host.drillPort(r.key);
				}
			};
		});
	}

	rows.sort(function(a, b) { return b.hits - a.hits; });
	rows.forEach(function(r) {
		if (r.hits > maxHits)
			maxHits = r.hits;
	});

	var totalHits = rows.reduce(function(a, r) { return a + r.hits; }, 0);
	var totalBlocks = rows.reduce(function(a, r) { return a + r.blocks; }, 0);

	var segBtns = RANK_DIMS.map(function(d) {
		return E('button', {
			type: 'button',
			'class': 'zac-seg-btn' + (dim === d.key ? ' is-active' : ''),
			'aria-pressed': dim === d.key ? 'true' : 'false',
			click: function() {
				if (host.rankDim === d.key)
					return;
				host.setRankDim(d.key);
			}
		}, d.label);
	});

	var rankLimit = Math.max(20, Number(host.rankShown) || 60);
	var shownRows = rows.slice(0, rankLimit);
	var truncatedRank = shownRows.length < rows.length;
	var toggleRankBtn = rows.length > 60 ? E('button', {
		type: 'button',
		'class': 'zac-btn is-ghost',
		click: function() {
			host.setRankShown(truncatedRank ? rows.length : 60);
		}
	}, truncatedRank ? ('显示全部 ' + rows.length + ' 项') : '收起列表') : null;

	var tableRows = shownRows.map(function(r, idx) {
		return E('tr', {}, [
			E('td', { 'class': 'is-rank' }, E('span', { 'class': 'zac-rank-badge' + (idx < 3 ? ' is-top' : '') }, String(idx + 1))),
			E('td', {}, [
				E('div', { 'class': 'zac-cell-name' }, r.name),
				E('div', { 'class': 'zac-cell-sub' }, r.sub)
			]),
			E('td', { 'class': 'is-num is-strong' }, ctx.fmtNum(r.hits)),
			E('td', { 'class': 'is-num' }, ctx.fmtNum(r.blocks)),
			E('td', { 'class': 'is-num' }, pctText(r.hits, totalHits)),
			E('td', {}, barCell(ratioPct(r.hits, maxHits), r.blocks > 0 ? 'is-danger' : 'is-accent')),
			E('td', { 'class': 'is-dim' }, r.extra.join(' · ')),
			E('td', { 'class': 'is-mono is-dim' }, r.last ? ctx.fmtTime(r.last) : '-'),
			E('td', {}, r.drill ? E('button', {
				type: 'button', 'class': 'zac-link',
				click: r.drill
			}, '下钻') : '-')
		]);
	});

	var summaryCard = card('排行口径', {
		icon: 'rank',
		sub: meta.desc,
		actions: [ E('div', { 'class': 'zac-seg' }, segBtns) ]
	}, [
		E('div', { 'class': 'zac-stat-row' }, [
			kv('统计条目', ctx.fmtNum(rows.length), { wide: true }),
			kv('命中合计', ctx.fmtNum(totalHits), { wide: true }),
			kv('阻断合计', ctx.fmtNum(totalBlocks), { wide: true }),
			kv('阻断占比', pctText(totalBlocks, totalHits), { wide: true }),
			kv('统计口径', meta.scope === '累计' ? '守护进程累计聚合表' : ('统计窗口 ' + ctx.fmtNum(ctx.host.overviewWindow) + ' 秒'), { wide: true })
		])
	]);

	var rankCard = card(meta.label + '排行', {
		icon: meta.icon,
		sub: '共 ' + ctx.fmtNum(rows.length) + ' 项 · 命中合计 ' + ctx.fmtNum(totalHits) + ' 次 · ' + meta.scope + '口径',
		actions: toggleRankBtn ? [ toggleRankBtn ] : null
	}, [
		table([
			{ label: '#' }, { label: meta.label }, { label: '命中', num: true },
			{ label: '阻断', num: true }, { label: '占比', num: true }, { label: '' },
			{ label: '分项' }, { label: '最近活动' }, { label: '' }
		], tableRows, { dense: true, scroll: true, empty: '当前维度暂无统计数据' }),
		truncatedRank ? E('div', { 'class': 'zac-hint' },
			'为控制渲染开销，当前展示前 ' + shownRows.length + ' 项（共 ' + rows.length +
			' 项，按命中降序）；可点击“显示全部”查看完整排行。') : null
	]);

	return E('div', { 'class': 'zac-grid' }, [
		E('div', { 'class': 'zac-span-2' }, [ summaryCard ]),
		E('div', { 'class': 'zac-span-2' }, [ rankCard ])
	]);
}

/* ------------------------------------------------------------------ */
/* Module 4 - events & alerts                                           */
/* ------------------------------------------------------------------ */

function renderEvents(ctx, data) {
	var host = ctx.host;
	var st = data.status || {};
	var alerts = host.computeAlerts(data);
	var recs = (data.list && data.list.records) || [];
	var rules = (data.rules && data.rules.rules) || [];
	var admission = data.admission;

	var blocked = recs.filter(function(r) { return recordRisk(r) === 'critical'; });
	var ruleHits = rules.filter(function(r) { return Number(r.hits || 0) > 0; });
	var unknownClients = 0;

	if (admission) {
		var list = admission.clients || admission.entries || admission.records || [];

		unknownClients = list.filter(function(c) { return String(c.state) === 'unknown'; }).length;
	}

	var levelCards = [
		{ key: 'critical', label: '严重', count: blocked.length, hint: '当前筛选内的 SQM 策略阻断记录' },
		{ key: 'high', label: '高危', count: ruleHits.filter(function(r) { return r.severity === 'alert'; }).length,
		  hint: 'severity=alert 的命中规则' },
		{ key: 'medium', label: '中危', count: ruleHits.filter(function(r) { return r.severity === 'warn'; }).length,
		  hint: 'severity=warn 的命中规则' },
		{ key: 'low', label: '低危', count: ruleHits.filter(function(r) { return r.severity === 'info'; }).length,
		  hint: 'severity=info 的命中规则' },
		{ key: 'info', label: '引擎告警', count: alerts.length, hint: '守护进程与采集链路健康告警' }
	];

	var levelBand = E('div', { 'class': 'zac-level-band' }, levelCards.map(function(l) {
		return E('button', {
			type: 'button',
			'class': 'zac-level-card ' + (RISK[l.key] || RISK.info).cls,
			title: l.hint,
			'aria-label': l.label + '：' + l.count + ' 条 · ' + l.hint,
			click: function() {
				if (l.key === 'critical')
					host.drillAction('SQM_BLOCK');
				else if (l.key === 'info')
					host.openModule('device');
				else
					host.openWorkspace('rules');
			}
		}, [
			E('div', { 'class': 'zac-level-top' }, [
				E('span', { 'class': 'zac-level-label' }, l.label),
				E('span', { 'class': 'zac-level-dot ' + (RISK[l.key] || RISK.info).cls })
			]),
			E('div', { 'class': 'zac-level-count' }, ctx.fmtNum(l.count)),
			E('div', { 'class': 'zac-level-hint' }, l.hint)
		]);
	}));

	var alertRows = alerts.map(function(a) {
		return E('tr', { 'class': 'zac-row-risk-' + (a.level === 'error' ? 'critical' : (a.level === 'warn' ? 'high' : 'info')) }, [
			E('td', {}, riskBadge(a.level === 'error' ? 'critical' : (a.level === 'warn' ? 'high' : 'info'))),
			E('td', { 'class': 'is-strong' }, a.title),
			E('td', { 'class': 'is-dim' }, a.detail),
			E('td', {}, a.action ? E('button', {
				type: 'button', 'class': 'zac-link',
				click: a.action
			}, a.actionLabel || '处理') : '-')
		]);
	});

	var alertCard = card('引擎告警', {
		icon: 'bell',
		sub: '守护进程、持久化、采集预算与规则校验异常'
	}, [
		table([
			{ label: '等级' }, { label: '告警' }, { label: '详情' }, { label: '操作' }
		], alertRows, { dense: true, empty: '当前没有引擎级告警，采集链路运行正常' })
	]);

	var ruleRows = ruleHits.map(function(r) {
		return E('tr', { 'class': 'zac-row-risk-' + severityRisk(r.severity) }, [
			E('td', {}, severityBadge(r.severity)),
			E('td', { 'class': 'is-strong' }, r.name || r.id || '-'),
			E('td', { 'class': 'is-dim' }, (r.field || '-') + ' ' + (r.match || '') + ' ' + (r.value || '-')),
			E('td', { 'class': 'is-num is-strong' }, ctx.fmtNum(r.hits)),
			E('td', { 'class': 'is-mono' }, r.last_target || '-'),
			E('td', { 'class': 'is-mono is-dim' }, r.last_ts ? ctx.fmtTime(r.last_ts) : '-'),
			E('td', {}, E('button', {
				type: 'button', 'class': 'zac-link',
				click: function() { host.openWorkspace('rules'); }
			}, '规则'))
		]);
	});

	var ruleEventCard = card('规则命中事件', {
		icon: 'rules',
		sub: '共 ' + ctx.fmtNum(ruleHits.length) + ' 条规则产生命中 · 累计 ' + ctx.fmtNum(st.rule_alerts || 0) + ' 次',
		cls: 'zac-span-2'
	}, [
		table([
			{ label: '等级' }, { label: '规则' }, { label: '匹配条件' }, { label: '命中', num: true },
			{ label: '最近目标' }, { label: '最近时间' }, { label: '' }
		], ruleRows, { dense: true, scroll: true, empty: '当前没有规则命中记录' })
	]);

	var blockRows = blocked.slice(0, 30).map(function(r) {
		return E('tr', { 'class': 'zac-row-risk-critical' }, [
			E('td', { 'class': 'is-mono is-dim' }, ctx.fmtTime(r.ts, false)),
			E('td', {}, E('span', { 'class': 'zac-proto zac-proto-' + String(r.proto || 'l4').toLowerCase() }, r.proto || 'L4')),
			E('td', {}, r.hostname || r.mac || '-'),
			E('td', { 'class': 'is-mono' }, r.host || '-'),
			E('td', { 'class': 'is-mono is-dim' }, (r.peer_ip || '-') + ':' + (r.peer_port || 0)),
			E('td', { 'class': 'is-num' }, '×' + ctx.fmtNum(r.hits || 1)),
			E('td', {}, E('button', {
				type: 'button', 'class': 'zac-link',
				click: function() { host.openRecordDetail(r); }
			}, '详情'))
		]);
	});

	var blockCard = card('策略阻断明细', {
		icon: 'block',
		sub: '当前筛选内 ' + ctx.fmtNum(blocked.length) + ' 条 SQM_BLOCK 记录',
		cls: 'zac-span-2'
	}, [
		table([
			{ label: '时间' }, { label: '协议' }, { label: '终端' }, { label: '目标' },
			{ label: '对端' }, { label: '次数', num: true }, { label: '' }
		], blockRows, { dense: true, scroll: true, empty: '当前筛选范围内没有策略阻断记录' })
	]);

	var admissionCard = card('准入与资产状态', {
		icon: 'key',
		sub: '未登记终端 ' + ctx.fmtNum(unknownClients) + ' 台 · 准入事件 ' + ctx.fmtNum(st.admission_events || 0) + ' 次'
	}, [
		E('div', { 'class': 'zac-stat-row' }, [
			kv('准入事件', ctx.fmtNum(st.admission_events || 0), { wide: true }),
			kv('未登记终端', ctx.fmtNum(st.admission_unknown || 0), { wide: true }),
			kv('准入台账', ctx.fmtNum(st.admission_entries || 0), { wide: true }),
			kv('活跃终端', ctx.fmtNum(st.active_clients || 0), { wide: true })
		]),
		E('button', {
			type: 'button', 'class': 'zac-btn is-ghost',
			click: function() { host.openWorkspace('admission'); }
		}, '打开终端准入台账')
	]);

	return E('div', { 'class': 'zac-grid' }, [
		E('div', { 'class': 'zac-span-2' }, [ levelBand ]),
		alertCard,
		admissionCard,
		ruleEventCard,
		blockCard
	]);
}

/* ------------------------------------------------------------------ */
/* Module 5 - policy & audit trail                                      */
/* ------------------------------------------------------------------ */

function renderPolicy(ctx, data) {
	var host = ctx.host;
	var rules = (data.rules && data.rules.rules) || [];
	var logs = (data.logs && data.logs.logs) || [];
	var scope = host.logScope || 'all';

	var ruleRows = rules.map(function(r) {
		return E('tr', { 'class': r.enabled ? '' : 'is-muted' }, [
			E('td', {}, led(r.enabled ? 'ok' : 'off')),
			E('td', { 'class': 'is-strong' }, r.name || r.id || '-'),
			E('td', {}, severityBadge(r.severity)),
			E('td', { 'class': 'is-dim' }, r.field || '-'),
			E('td', { 'class': 'is-dim' }, r.match || '-'),
			E('td', { 'class': 'is-mono' }, r.value || '-'),
			E('td', { 'class': 'is-num is-strong' }, ctx.fmtNum(r.hits || 0)),
			E('td', { 'class': 'is-mono' }, r.last_target || '-'),
			E('td', { 'class': 'is-mono is-dim' }, r.last_ts ? ctx.fmtTime(r.last_ts) : '-'),
			E('td', {}, r.error ? E('span', { 'class': 'zac-risk is-critical' }, '无效') : '-')
		]);
	});

	var policyCard = card('审计策略命中矩阵', {
		icon: 'policy',
		sub: '共 ' + ctx.fmtNum(rules.length) + ' 条规则 · 启用 ' +
			ctx.fmtNum((data.rules && data.rules.enabled) || 0) + ' 条 · 无效 ' +
			ctx.fmtNum((data.rules && data.rules.invalid) || 0) + ' 条',
		cls: 'zac-span-2',
		actions: [
			E('button', {
				type: 'button', 'class': 'zac-btn is-ghost',
				click: function() { host.openWorkspace('rules'); }
			}, '编辑规则')
		]
	}, [
		table([
			{ label: '状态' }, { label: '规则' }, { label: '等级' }, { label: '字段' },
			{ label: '方式' }, { label: '值' }, { label: '命中', num: true },
			{ label: '最近目标' }, { label: '最近时间' }, { label: '校验' }
		], ruleRows, { dense: true, scroll: true, empty: '尚未配置审计规则' })
	]);

	var scopes = [ [ 'all', '全部' ], [ 'runtime', '运行追踪' ], [ 'admin', '操作审计' ] ];
	var scopeBtns = scopes.map(function(s) {
		return E('button', {
			type: 'button',
			'class': 'zac-seg-btn' + (scope === s[0] ? ' is-active' : ''),
			'aria-pressed': scope === s[0] ? 'true' : 'false',
			click: function() {
				if (host.logScope === s[0])
					return;
				host.logScope = s[0];
				host.refreshView(true);
			}
		}, s[1]);
	});

	var filteredLogs = scope === 'all' ? logs : logs.filter(function(l) {
		return String(l.scope || '') === scope;
	});

	var logRows = filteredLogs.map(function(l) {
		var lvl = String(l.level || 'info');

		return E('tr', { 'class': 'zac-row-risk-' + (lvl === 'error' ? 'critical' : (lvl === 'warn' ? 'high' : 'info')) }, [
			E('td', { 'class': 'is-mono is-dim' }, ctx.fmtTime(l.ts)),
			E('td', {}, E('span', { 'class': 'zac-level-tag is-' + lvl }, lvl)),
			E('td', { 'class': 'is-dim' }, l.scope || '-'),
			E('td', { 'class': 'is-num is-dim' }, '#' + ctx.fmtNum(l.seq || 0)),
			E('td', { 'class': 'zac-log-msg' }, l.msg || '-')
		]);
	});

	var logCard = card('审计日志', {
		icon: 'db',
		sub: '缓存 ' + ctx.fmtNum((data.logs && data.logs.stored) || 0) + ' 条 · 累计 ' +
			ctx.fmtNum((data.logs && data.logs.total) || 0) + ' 条',
		cls: 'zac-span-2',
		actions: [ E('div', { 'class': 'zac-seg' }, scopeBtns) ]
	}, [
		table([
			{ label: '时间' }, { label: '级别' }, { label: '范围' }, { label: '序号' }, { label: '内容' }
		], logRows, { dense: true, scroll: true, empty: '当前范围内暂无审计日志' })
	]);

	var sevCount = { alert: 0, warn: 0, info: 0 };

	rules.forEach(function(r) {
		if (r.enabled && sevCount[r.severity] !== undefined)
			sevCount[r.severity]++;
	});

	var statCard = card('策略统计', {
		icon: 'rules',
		sub: '规则启用状态与严重度分布'
	}, [
		E('div', { 'class': 'zac-stat-row' }, [
			kv('规则总数', ctx.fmtNum(rules.length), { wide: true }),
			kv('已启用', ctx.fmtNum((data.rules && data.rules.enabled) || 0), { wide: true }),
			kv('校验无效', ctx.fmtNum((data.rules && data.rules.invalid) || 0), { wide: true }),
			kv('累计命中', ctx.fmtNum((data.rules && data.rules.total_hits) || 0), { wide: true }),
			kv('严重规则', ctx.fmtNum(sevCount.alert), { wide: true }),
			kv('警告规则', ctx.fmtNum(sevCount.warn), { wide: true }),
			kv('提示规则', ctx.fmtNum(sevCount.info), { wide: true }),
			kv('日志条数', ctx.fmtNum((data.logs && data.logs.total) || 0), { wide: true })
		])
	]);

	var exportCard = card('证据导出', {
		icon: 'download',
		sub: '导出当前口径的审计记录、日志与指标'
	}, [
		E('div', { 'class': 'zac-btn-row' }, [
			E('button', {
				type: 'button', 'class': 'zac-btn',
				'data-export-kind': 'records',
				'data-base-label': '审计记录 JSONL',
				disabled: host._exporting ? 'disabled' : null,
				click: function() { host.exportText('records', 'zte-audit-records.jsonl'); }
			}, [ E('span', { 'data-role': 'btn-label' },
				host._exporting === 'records' ? '导出中…' : '审计记录 JSONL') ]),
			E('button', {
				type: 'button', 'class': 'zac-btn',
				'data-export-kind': 'logs',
				'data-base-label': '审计日志 JSONL',
				disabled: host._exporting ? 'disabled' : null,
				click: function() { host.exportText('logs', 'zte-audit-logs.jsonl'); }
			}, [ E('span', { 'data-role': 'btn-label' },
				host._exporting === 'logs' ? '导出中…' : '审计日志 JSONL') ]),
			E('button', {
				type: 'button', 'class': 'zac-btn',
				'data-export-kind': 'metrics',
				'data-base-label': 'Prometheus 指标',
				disabled: host._exporting ? 'disabled' : null,
				click: function() { host.exportMetrics(); }
			}, [ E('span', { 'data-role': 'btn-label' },
				host._exporting === 'metrics' ? '导出中…' : 'Prometheus 指标') ])
		]),
		E('div', { 'class': 'zac-hint' }, '导出范围遵循当前命令条的筛选条件（终端 / 协议 / 动作 / 关键字 / 记录范围），单次导出上限 ' +
			ctx.fmtNum(st_export_limit(ctx)) + ' 条。')
	]);

	return E('div', { 'class': 'zac-grid' }, [
		policyCard,
		statCard,
		exportCard,
		logCard
	]);
}

function st_export_limit(ctx) {
	return ctx.host.exportMaxLines || 256;
}

/* ------------------------------------------------------------------ */
/* Module 6 - device status                                             */
/* ------------------------------------------------------------------ */

function renderDevice(ctx, data) {
	var host = ctx.host;
	var st = data.status || {};
	var inv = data.inventory || {};
	var running = !!(st.running && st.enabled);

	function metric(label, value, sub, state) {
		return E('div', { 'class': 'zac-metric' + (state ? ' is-' + state : '') }, [
			E('div', { 'class': 'zac-metric-label' }, label),
			E('div', { 'class': 'zac-metric-value' }, value),
			sub ? E('div', { 'class': 'zac-metric-sub' }, sub) : null
		]);
	}

	var engineCard = card('采集引擎', {
		icon: 'chip',
		sub: '守护进程与自检状态'
	}, [
		E('div', { 'class': 'zac-metric-grid' }, [
			metric('运行状态', running ? '运行中' : '未运行', '已运行 ' + ctx.fmtUptime(st.uptime_sec || 0),
				running ? 'ok' : 'bad'),
			metric('NPU 自检', st.selftest_ok ? '通过' : '未就绪',
				'RFC 9001/9369 双自检', st.selftest_ok ? 'ok' : 'bad'),
			metric('持久化快照', st.persist_loaded ? '已恢复' : (st.persist ? '已启用' : '未启用'),
				'最近保存 ' + (st.persist_saved_ts ? ctx.fmtTime(st.persist_saved_ts) : '-'),
				st.persist_loaded || st.persist ? 'ok' : 'muted'),
			metric('去重合并', ctx.fmtNum(st.dedup_merged || 0) + ' 次',
				'聚合窗口 ' + ctx.fmtNum(st.dedup_window_sec || 0) + ' 秒')
		])
	]);

	var capacityPct = ratioPct(st.stored_records, st.max_records || 0);

	var capacityCard = card('存储与缓冲', {
		icon: 'db',
		sub: '内存环形缓冲与持久化状态'
	}, [
		E('div', { 'class': 'zac-metric-grid' }, [
			metric('内存记录', ctx.fmtNum(st.stored_records || 0) + ' / ' + ctx.fmtNum(st.max_records || 0),
				'占用 ' + pctText(st.stored_records, st.max_records), capacityPct > 90 ? 'warn' : 'ok'),
			metric('环形容量', ctx.fmtNum(st.ring_capacity || 0) + ' 条', '内核侧容量'),
			metric('溢出丢弃', ctx.fmtNum(st.dropped_ring || 0) + ' 条',
				'环形写满时丢弃', Number(st.dropped_ring || 0) > 0 ? 'bad' : 'ok'),
			metric('持久化错误', ctx.fmtNum(st.persist_errors || 0) + ' 次',
				'最近排空 ' + (st.last_drain_ts ? ctx.fmtTime(st.last_drain_ts) : '-'),
				Number(st.persist_errors || 0) > 0 ? 'bad' : 'ok')
		]),
		E('div', { 'class': 'zac-progress' }, [
			E('div', { 'class': 'zac-progress-head' }, [
				E('span', {}, '环形缓冲占用'),
				E('span', { 'class': 'is-mono' }, pctText(st.stored_records, st.max_records))
			]),
			E('div', { 'class': 'zac-bar-track is-tall' }, [
				E('span', { 'class': 'zac-bar-fill is-accent', style: 'width:' + Math.max(1, capacityPct) + '%' })
			])
		])
	]);

	var npuCard = card('NPU 硬卸载', {
		icon: 'activity',
		sub: 'ZCAM 流表与 SE-HASH 卸载计数'
	}, [
		E('div', { 'class': 'zac-metric-grid' }, [
			metric('ZCAM 流表', ctx.fmtNum(st.hw_zcam_flows || 0) + ' 条', '硬件会话卸载'),
			metric('SE-HASH 表', ctx.fmtNum(st.hw_ddr_flows || 0) + ' 条', '硬件哈希卸载'),
			metric('ECH 扩展', ctx.fmtNum(st.ech_hits || 0) + ' 次', '加密客户端标识'),
			metric('PQ 2-PKT', ctx.fmtNum(st.pq_2pkt_hits || 0) + ' 次', '后量子握手拼接'),
			metric('QUIC 预算跳过', ctx.fmtNum(st.quic_budget_skips || 0) + ' 次',
				'预算 ' + ctx.fmtNum(st.quic_budget_pps || 0) + ' pps',
				Number(st.quic_budget_skips || 0) > 0 ? 'warn' : 'ok'),
			metric('Drain 错误', ctx.fmtNum(st.drain_errors || 0) + ' 次', '持久化排空失败',
				Number(st.drain_errors || 0) > 0 ? 'bad' : 'ok')
		])
	]);

	var linkCard = card('外发与对接链路', {
		icon: 'link',
		sub: 'Syslog / Webhook 告警外发与抑制统计'
	}, [
		E('div', { 'class': 'zac-metric-grid' }, [
			metric('Syslog', st.syslog_enable ? '已启用' : '未启用',
				'成功 ' + ctx.fmtNum(st.syslog_ok || 0) + ' / 失败 ' + ctx.fmtNum(st.syslog_errors || 0),
				st.syslog_enable ? (Number(st.syslog_errors || 0) > 0 ? 'warn' : 'ok') : 'muted'),
			metric('Webhook', st.webhook_enable ? '已启用' : '未启用',
				'成功 ' + ctx.fmtNum(st.webhook_ok || 0) + ' / 失败 ' + ctx.fmtNum(st.webhook_errors || 0),
				st.webhook_enable ? (Number(st.webhook_errors || 0) > 0 ? 'warn' : 'ok') : 'muted'),
			metric('告警外发', ctx.fmtNum(st.alerts_emitted || 0) + ' 次',
				'静默抑制 ' + ctx.fmtNum(st.alerts_suppressed || 0) + ' 次'),
			metric('导出调用', ctx.fmtNum(st.export_calls || 0) + ' 次',
				'报表调用 ' + ctx.fmtNum(st.report_calls || 0) + ' 次')
		])
	]);

	var caps = inv.capabilities || [];
	var capCard = card('设备标识与能力', {
		icon: 'settings',
		sub: '集中管理对接参数',
		actions: [
			E('button', {
				type: 'button', 'class': 'zac-btn is-ghost',
				click: function() { host.openWorkspace('settings'); }
			}, '引擎设置')
		]
	}, [
		E('div', { 'class': 'zac-stat-row' }, [
			kv('设备标识', inv.device_id || st.device_id || '-', { mono: true, wide: true }),
			kv('站点标识', inv.site_id || st.site_id || '-', { mono: true, wide: true }),
			kv('告警阈值', ctx.fmtNum(st.alert_min_severity || 0), { wide: true }),
			kv('静默窗口', ctx.fmtNum(st.alert_silence_sec || 0) + ' 秒', { wide: true })
		]),
		E('div', { 'class': 'zac-caps' }, caps.length ? caps.map(function(c) {
			return E('span', { 'class': 'zac-cap' }, c);
		}) : [ E('span', { 'class': 'zac-hint' }, '设备能力清单暂不可用') ])
	]);

	return E('div', { 'class': 'zac-grid' }, [
		engineCard,
		capacityCard,
		npuCard,
		linkCard,
		E('div', { 'class': 'zac-span-2' }, [ capCard ])
	]);
}

/* ------------------------------------------------------------------ */
/* Dispatcher                                                           */
/* ------------------------------------------------------------------ */

var MODULE_RENDERERS = {
	dashboard: renderDashboard,
	traffic: renderTraffic,
	ranking: renderRanking,
	events: renderEvents,
	policy: renderPolicy,
	device: renderDevice
};

function moduleInfo(key) {
	var found = null;

	CONSOLE_MODULES.forEach(function(m) {
		if (m.key === key)
			found = m;
	});
	return found;
}

function renderModule(ctx, data) {
	var key = ctx.host.consoleModule || 'dashboard';
	var fn = MODULE_RENDERERS[key] || renderDashboard;

	return fn(ctx, data);
}

/* ------------------------------------------------------------------ */
/* Exports                                                              */
/*                                                                     */
/* LuCI resource modules must yield a class, so the public helpers    */
/* are published as prototype members of a baseclass subclass.         */
/* ------------------------------------------------------------------ */

return baseclass.extend({
	__name__: 'zte-audit-console',

	CONSOLE_MODULES: CONSOLE_MODULES,
	WORKSPACE_TABS: WORKSPACE_TABS,
	MODULE_GROUPS: MODULE_GROUPS,
	ICONS: ICONS,
	RISK: RISK,
	RANK_DIMS: RANK_DIMS,

	renderCommandBar: renderCommandBar,
	renderNav: renderNav,
	renderModule: renderModule,
	moduleInfo: moduleInfo,

	card: card,
	table: table,
	kv: kv,
	led: led,
	riskBadge: riskBadge,
	severityBadge: severityBadge,
	pctText: pctText,
	ratioPct: ratioPct,
	barCell: barCell,
	recordRisk: recordRisk,
	severityRisk: severityRisk,
	appKeyLabel: appKeyLabel,

	E: E,
	rawSvg: rawSvg,
	nonNull: nonNull
});
