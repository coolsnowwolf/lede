'use strict';
'require view';
'require dom';
'require poll';
'require rpc';
'require uci';
'require fs';
'require ui';
'require zte-audit.console as zconsole';

var _rawE = function() {
	return dom.create.apply(dom, arguments);
};

function rawSvg(tag, attr, html) {
	var el = _rawE(tag, attr || {});
	el.innerHTML = html || '';
	return el;
}

function E(tag, attr, children) {
	if (arguments.length === 2 && (typeof attr === 'string' || typeof attr === 'number'))
		return _rawE(tag, {}, [ String(attr) ]);
	if (arguments.length >= 3 && children !== null && children !== undefined &&
	    !Array.isArray(children) && typeof children !== 'function' && !dom.elem(children) &&
	    !(typeof NodeList !== 'undefined' && children instanceof NodeList) &&
	    !(typeof HTMLCollection !== 'undefined' && children instanceof HTMLCollection))
		return _rawE(tag, attr, [ String(children) ]);
	return _rawE.apply(null, arguments);
}

var callAuditStatus = rpc.declare({
	object: 'zte.audit',
	method: 'status',
	expect: { }
});

var callAuditList = rpc.declare({
	object: 'zte.audit',
	method: 'list',
	params: [ 'limit', 'offset', 'mac', 'proto', 'action', 'q', 'since', 'until', 'sort' ],
	expect: { }
});

var callAuditSummary = rpc.declare({
	object: 'zte.audit',
	method: 'summary',
	params: [ 'window' ],
	expect: { }
});

var callAuditClients = rpc.declare({
	object: 'zte.audit',
	method: 'clients',
	expect: { }
});

var callAuditDomains = rpc.declare({
	object: 'zte.audit',
	method: 'domains',
	expect: { }
});

var callAuditRules = rpc.declare({
	object: 'zte.audit',
	method: 'rules',
	expect: { }
});

var callAuditLogs = rpc.declare({
	object: 'zte.audit',
	method: 'logs',
	params: [ 'limit', 'scope' ],
	expect: { }
});

var callAuditExport = rpc.declare({
	object: 'zte.audit',
	method: 'export',
	params: [ 'format', 'kind', 'limit', 'since', 'until' ],
	expect: { }
});

var callAuditMetrics = rpc.declare({
	object: 'zte.audit',
	method: 'metrics',
	expect: { }
});

var callAuditReport = rpc.declare({
	object: 'zte.audit',
	method: 'report',
	params: [ 'window', 'dim', 'limit' ],
	expect: { }
});

var callAuditAdmission = rpc.declare({
	object: 'zte.audit',
	method: 'admission',
	expect: { }
});

var callAuditInventory = rpc.declare({
	object: 'zte.audit',
	method: 'inventory',
	expect: { }
});

var callAuditClear = rpc.declare({
	object: 'zte.audit',
	method: 'clear',
	expect: { }
});

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: [ 'config' ]
});

var SQM_CAT_NAMES = {
	1: '游戏对战',
	2: '实时通话',
	3: '直播互动',
	4: '影音流媒',
	5: '社交通讯',
	6: '网页资讯',
	7: '办公协作',
	8: '云盘同步',
	9: '高速下载',
	10: '代理隧道',
	11: 'P2P传输',
	12: '系统控制'
};

var PAGE_SIZES = [ 50, 100, 200 ];
var MAX_RULES = 24;

var FILTER_WINDOWS = [
	[ 0, '全部时间' ],
	[ 900, '最近 15 分钟' ],
	[ 3600, '最近 1 小时' ],
	[ 21600, '最近 6 小时' ],
	[ 86400, '最近 24 小时' ]
];

var OVERVIEW_WINDOWS = [
	[ 900, '15 分钟' ],
	[ 3600, '1 小时' ],
	[ 21600, '6 小时' ],
	[ 86400, '24 小时' ],
	[ 0, '全部' ]
];

var SORT_OPTIONS = [
	[ 'time_desc', '最新优先' ],
	[ 'hits_desc', '命中最高' ],
	[ 'time_asc', '最早优先' ],
	[ 'hits_asc', '命中最低' ]
];

var CHART_SERIES = [
	{ key: 'dns', label: 'DNS', cls: 'zaudit-series-dns' },
	{ key: 'http', label: 'HTTP', cls: 'zaudit-series-http' },
	{ key: 'tls', label: 'TLS', cls: 'zaudit-series-tls' },
	{ key: 'quic', label: 'QUIC', cls: 'zaudit-series-quic' },
	{ key: 'l4', label: 'L4', cls: 'zaudit-series-l4' }
];

var DEFAULT_SETTINGS = {
	enabled: false,
	quic_decrypt: true,
	log_dns: true,
	log_l4: false,
	persist: false,
	quic_budget_pps: 2000,
	dedup_window_sec: 10,
	max_records: 2048,
	persist_interval_sec: 300,
	syslog_enable: false,
	syslog_json: true,
	webhook_enable: false,
	alert_min_severity: 'warn',
	alert_silence_sec: 300,
	export_max_lines: 256,
	syslog_port: 514,
	device_id: '',
	site_id: '',
	syslog_host: '',
	webhook_url: '',
	webhook_token: ''
};

var SETTING_FIELDS = {
	quic_budget_pps: { label: 'QUIC 解密速率预算 (包/秒)', min: 100, max: 20000, hint: '100–20000，达到预算后暂停 QUIC 首包解密并计入预算跳过。' },
	dedup_window_sec: { label: '并发连接聚合时间窗 (秒)', min: 0, max: 120, hint: '0 表示不合并；大于 0 时把时间窗内同终端同目标的记录合并计数。' },
	max_records: { label: '内存保留聚合记录上限', min: 128, max: 4096, hint: '128–4096，环形缓冲上限，降低可减少内存占用。' },
	persist_interval_sec: { label: '持久化快照写入间隔 (秒)', min: 60, max: 86400, hint: '60–86400，仅在开启持久化时按周期写入 ≤96 KiB 快照。' },
	alert_silence_sec: { label: '告警静默窗口 (秒)', min: 30, max: 3600, hint: '30–3600；同一规则在此窗口内只向 Syslog/Webhook 外发一次，防止告警风暴。' },
	export_max_lines: { label: '单次导出最大行数', min: 1, max: 512, hint: '1–512，限制 JSONL 导出 RPC 的单次返回规模，避免大包阻塞 ubus。' },
	syslog_port: { label: 'Syslog UDP 端口', min: 1, max: 65535, hint: '默认 514；服务端需为数字 IP（IPv4/IPv6），不需要域名解析。' }
};

var ENTERPRISE_TEXT_FIELDS = {
	device_id: { label: '设备标识 (device_id)', hint: '写入 JSONL / Prometheus 标签，留空时守护进程使用主机名。', placeholder: '例如 sg350h-01' },
	site_id: { label: '站点 / 分组标识 (site_id)', hint: '集中管理时区分分支/园区/客户，作为导出标签。', placeholder: '例如 branch-a' },
	syslog_host: { label: 'Syslog 服务器地址', hint: 'IPv4 或 IPv6 数字地址（IPv6 请勿加方括号）；开启 Syslog 外发时必填。', placeholder: '192.168.1.100' },
	webhook_url: { label: 'Webhook URL (http://)', hint: '仅支持明文 http:// 数字地址（IPv4 或 [IPv6]）+ 可选端口 + 路径，无 TLS 依赖；开启 Webhook 时必填。', placeholder: 'http://192.168.1.100:8080/audit' },
	webhook_token: { label: 'Webhook Token (可选)', hint: '作为 X-Audit-Token 请求头发送，供接收端鉴权。', placeholder: '可选' }
};

var ALERT_SEVERITIES = [
	[ 'info', '信息及以上' ],
	[ 'warn', '警告及以上' ],
	[ 'alert', '仅严重告警' ]
];

var RULE_FIELDS = [
	[ 'host', '域名 / SNI' ],
	[ 'extra', '扩展信息 (ALPN 等)' ],
	[ 'ip', 'IP 地址' ],
	[ 'mac', 'MAC 地址' ],
	[ 'proto', 'L7 协议' ],
	[ 'l4', 'L4 协议' ],
	[ 'action', '审计动作' ],
	[ 'port', '端口 / 端口范围' ],
	[ 'client', '终端主机名' ]
];

var RULE_MATCHES = [
	[ 'contains', '包含' ],
	[ 'exact', '精确' ],
	[ 'suffix', '后缀' ],
	[ 'prefix', '前缀' ],
	[ 'glob', '通配 (* / ?)' ],
	[ 'cidr', 'CIDR 网段 (仅 IP)' ],
	[ 'range', '端口范围 (仅端口)' ]
];

var RULE_SEVERITIES = [
	[ 'info', '信息' ],
	[ 'warn', '警告' ],
	[ 'alert', '告警' ]
];

var REPORT_DIMS = [
	[ 'proto', '协议分布' ],
	[ 'client', '终端分布' ],
	[ 'domain', '域名分布' ],
	[ 'action', '动作 / 阻断' ],
	[ 'port', '端口分布' ],
	[ 'hour', '小时趋势' ],
	[ 'admission', '准入状态' ],
	[ 'rule', '规则命中' ],
	[ 'app', '应用分类' ]
];

var ADMISSION_STATES = {
	authorized: [ '已授权', 'zaudit-b-tag' ],
	unknown: [ '未登记', 'zaudit-b-warn' ],
	denied: [ '拒绝名单', 'zaudit-b-alert' ]
};

var REPORT_DIM_META = {
	proto: { label: '协议分布', desc: '按 L7 协议统计记录、命中与阻断占比，识别主要流量构成' },
	client: { label: '终端分布', desc: '按终端主机名与 MAC 聚合活动，定位活跃或异常终端' },
	domain: { label: '域名分布', desc: '按访问域名 / SNI 聚合，发现热点访问与可疑目标' },
	action: { label: '动作 / 阻断', desc: '对比放行审计与 SQM 阻断动作，评估策略命中情况' },
	port: { label: '端口分布', desc: '按远端端口聚合，识别常见服务与非标准端口' },
	hour: { label: '小时趋势', desc: '按小时时间桶展示活动走势，建议配合较短时间范围查看' },
	admission: { label: '准入状态', desc: '按已授权 / 未登记 / 拒绝名单聚合终端接入，联动准入台账' },
	rule: { label: '规则命中', desc: '按命中的审计规则聚合，聚焦重点关注流量与告警' },
	app: { label: '应用分类', desc: '按 SQM 应用分类 / 应用 ID 聚合，展示业务流量构成' }
};

var REPORT_METRICS = [
	[ 'hits', '命中' ],
	[ 'records', '记录' ],
	[ 'blocks', '阻断' ]
];

var REPORT_METRIC_NAMES = {
	hits: '命中次数',
	records: '聚合记录',
	blocks: '阻断次数'
};

var REPORT_CHART_TOP = 12;

var REPORT_PORT_HINTS = {
	'21': 'FTP', '22': 'SSH', '25': 'SMTP', '53': 'DNS', '80': 'HTTP',
	'110': 'POP3', '123': 'NTP', '143': 'IMAP', '443': 'HTTPS', '445': 'SMB',
	'465': 'SMTPS', '587': 'SMTP', '853': 'DoT', '993': 'IMAPS', '995': 'POP3S',
	'1883': 'MQTT', '3306': 'MySQL', '3478': 'STUN/TURN', '5222': 'XMPP',
	'5353': 'mDNS', '6379': 'Redis', '8080': 'HTTP 代理', '8443': 'HTTPS 备选',
	'8883': 'MQTT/TLS'
};

var REPORT_KPI_ICONS = {
	scan: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false"><ellipse cx="12" cy="5" rx="7" ry="3"/><path d="M5 5v6c0 1.7 3.1 3 7 3s7-1.3 7-3V5"/><path d="M5 11v6c0 1.7 3.1 3 7 3s7-1.3 7-3v-6"/></svg>',
	dimension: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false"><path d="M12 3 3 8l9 5 9-5-9-5Z"/><path d="m3 12 9 5 9-5"/><path d="m3 16 9 5 9-5"/></svg>',
	hits: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false"><path d="M3 12h4l2.6-7 4.8 14L17 12h4"/></svg>',
	blocks: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false"><path d="M12 3 5 6v6c0 4.2 2.9 7.6 7 9 4.1-1.4 7-4.8 7-9V6l-7-3Z"/><path d="m9.2 9.2 5.6 5.6M14.8 9.2l-5.6 5.6"/></svg>',
	integrity: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false"><circle cx="12" cy="12" r="9"/><path d="m8.5 12.2 2.4 2.4 4.6-5"/></svg>'
};

var RULE_MAIN_TABS = [];

function fmtTime(ts, withDate) {
	var n = Number(ts);
	if (!ts || !Number.isFinite(n) || n <= 0)
		return '-';
	var d = new Date(n * 1000);
	if (!Number.isFinite(d.getTime()))
		return '-';
	var pad = function(v) { return v < 10 ? '0' + v : '' + v; };
	var t = pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
	if (withDate === false)
		return t;
	return (d.getFullYear() !== new Date().getFullYear() ? d.getFullYear() + '-' : '') +
	       pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + t;
}

function fmtNum(n) {
	return Number(n || 0).toLocaleString();
}

function fmtClock(ts, withSeconds) {
	var n = Number(ts);
	if (!ts || !Number.isFinite(n) || n <= 0)
		return '-';
	var d = new Date(n * 1000);
	if (!Number.isFinite(d.getTime()))
		return '-';
	var pad = function(v) { return v < 10 ? '0' + v : '' + v; };
	var s = pad(d.getHours()) + ':' + pad(d.getMinutes());
	if (withSeconds)
		s += ':' + pad(d.getSeconds());
	return s;
}

function windowLabel(win) {
	for (var i = 0; i < FILTER_WINDOWS.length; i++)
		if (FILTER_WINDOWS[i][0] === Number(win))
			return FILTER_WINDOWS[i][1];
	return '全部时间';
}

function overviewWindowLabel(win) {
	for (var i = 0; i < OVERVIEW_WINDOWS.length; i++)
		if (OVERVIEW_WINDOWS[i][0] === Number(win))
			return OVERVIEW_WINDOWS[i][1];
	return '1 小时';
}

function clampInt(val, min, max, def) {
	var n = Number(val);
	if (!Number.isFinite(n) || String(val).trim() === '')
		return def;
	n = Math.round(n);
	if (n < min) return min;
	if (n > max) return max;
	return n;
}

function parseLooseInt(val) {
	var s = String(val == null ? '' : val).trim();
	if (!/^-?\d+$/.test(s))
		return NaN;
	return parseInt(s, 10);
}

function sanitizeRuleId(id) {
	return String(id || '').replace(/[^a-zA-Z0-9_]/g, '');
}

function protoBadgeClass(proto) {
	if (!proto)
		return 'zaudit-badge zaudit-b-l4';
	if (proto.indexOf('QUIC') === 0)
		return 'zaudit-badge zaudit-b-quic';
	if (proto === 'TLS')
		return 'zaudit-badge zaudit-b-tls';
	if (proto === 'HTTP')
		return 'zaudit-badge zaudit-b-http';
	if (proto === 'DNS')
		return 'zaudit-badge zaudit-b-dns';
	return 'zaudit-badge zaudit-b-l4';
}

function dnsQtypeLabel(qtype) {
	var m = { 1: 'A', 28: 'AAAA', 65: 'HTTPS', 64: 'SVCB', 5: 'CNAME', 15: 'MX', 16: 'TXT', 33: 'SRV' };
	return m[qtype] || (qtype ? 'TYPE' + qtype : '');
}

function auxLabel(proto, aux) {
	var n = Number(aux || 0);
	if (!n)
		return '';
	if (proto === 'DNS')
		return dnsQtypeLabel(n);
	if (n === 0x0303)
		return 'TLS 1.2';
	if (n === 0x0304)
		return 'TLS 1.3';
	return '0x' + n.toString(16).toUpperCase();
}

function ruleFieldLabel(field) {
	for (var i = 0; i < RULE_FIELDS.length; i++)
		if (RULE_FIELDS[i][0] === field)
			return RULE_FIELDS[i][1];
	return field || '-';
}

function ruleSeverityLabel(sev) {
	for (var i = 0; i < RULE_SEVERITIES.length; i++)
		if (RULE_SEVERITIES[i][0] === sev)
			return RULE_SEVERITIES[i][1];
	return sev || '-';
}

function ruleSeverityClass(sev) {
	if (sev === 'alert')
		return 'zaudit-badge zaudit-b-alert';
	if (sev === 'warn')
		return 'zaudit-badge zaudit-b-warn';
	return 'zaudit-badge zaudit-b-tag';
}

function ruleMatchLabel(match) {
	for (var i = 0; i < RULE_MATCHES.length; i++)
		if (RULE_MATCHES[i][0] === match)
			return RULE_MATCHES[i][1];
	return match || '-';
}

function nonNull(arr) {
	return arr.filter(function(x) {
		return x !== null && x !== undefined && x !== false;
	});
}

function emptySummary() {
	return {
		now: 0, window_sec: 3600, since: 0, bucket_sec: 60, all_time: false,
		records: 0, total_hits: 0, dns_hits: 0, http_hits: 0, tls_hits: 0,
		quic_hits: 0, l4_hits: 0, block_hits: 0, unique_domains: 0,
		unique_clients: 0, rules_enabled: 0, rule_hits: 0,
		buckets: [], top_domains: [], top_clients: [], top_rules: []
	};
}

function emptyData(status) {
	return {
		status: status || { running: 0, enabled: 0 },
		list: { records: [], total_matched: 0 },
		clients: { clients: [] },
		domains: { domains: [] },
		rules: { rules: [], total: 0, enabled: 0, invalid: 0, total_hits: 0 },
		logs: { logs: [], stored: 0, total: 0 },
		summary: emptySummary(),
		report: null,
		reports: {},
		admission: null,
		inventory: null
	};
}

function resolveAuditSection(createIfMissing) {
	if (uci.get('zte_audit', 'global'))
		return 'global';
	var secs = uci.sections('zte_audit', 'audit');
	if (secs && secs.length && secs[0]['.name'])
		return secs[0]['.name'];
	if (createIfMissing) {
		uci.add('zte_audit', 'audit', 'global');
		return 'global';
	}
	return 'global';
}

function isNumericIPv4(s) {
	var parts = String(s || '').split('.');

	if (parts.length !== 4)
		return false;
	for (var i = 0; i < 4; i++) {
		if (!/^\d{1,3}$/.test(parts[i]) || Number(parts[i]) > 255)
			return false;
	}
	return true;
}

function isNumericHost(s) {
	s = String(s || '').trim();
	if (!s || /[\s\/\[\]]/.test(s))
		return false;
	if (isNumericIPv4(s))
		return true;
	if (s.indexOf(':') >= 0 && /^[0-9a-fA-F:.]+$/.test(s)) {
		if ((s.match(/::/g) || []).length > 1)
			return false;
		return true;
	}
	return false;
}

function isValidWebhookUrl(v) {
	var s = String(v || '').trim();

	if (!/^http:\/\//.test(s) || /[\s\x00-\x1f\x7f]/.test(s))
		return false;
	var rest = s.slice(7), m, host, port = '';

	if (rest.charAt(0) === '[') {
		m = /^\[([0-9a-fA-F:.]+)\](?::(\d{1,5}))?(\/.*)?$/.exec(rest);
		if (!m)
			return false;
		host = m[1];
		port = m[2] || '';
		if (host.indexOf(':') < 0 || !isNumericHost(host))
			return false;
	} else {
		m = /^([^:\/]+)(?::(\d{1,5}))?(\/.*)?$/.exec(rest);
		if (!m)
			return false;
		host = m[1];
		port = m[2] || '';
		if (!isNumericIPv4(host))
			return false;
	}
	if (port) {
		var p = Number(port);

		if (p < 1 || p > 65535)
			return false;
	}
	return true;
}

function validateRuleEntry(r) {
	var errs = {};
	var value = String(r.value == null ? '' : r.value).trim();
	if (!value) {
		errs.value = '匹配值不能为空';
		return errs;
	}
	if (value.length >= 128)
		errs.value = '匹配值长度不能超过 127 个字符';
	if (r.time_window && !/^([01]\d|2[0-3]):[0-5]\d-([01]\d|2[0-3]):[0-5]\d$/.test(String(r.time_window).trim()))
		errs.time_window = '时间窗需为 HH:MM-HH:MM';
	if (r.field === 'port') {
		var pm = /^(\d{1,5})(?:-(\d{1,5}))?$/.exec(value);
		if (!pm || Number(pm[1]) < 1 || Number(pm[1]) > 65535 ||
		    (pm[2] !== undefined && (Number(pm[2]) < Number(pm[1]) || Number(pm[2]) > 65535)))
			errs.value = '端口需为 1–65535 或 起-止 范围';
	} else if (r.field === 'ip' && (r.match === 'cidr' || value.indexOf('/') >= 0)) {
		if (!/^(\d{1,3}\.){3}\d{1,3}\/(?:[0-9]|[12]\d|3[0-2])$/.test(value) &&
		    !/^[0-9a-fA-F:]+\/(?:[0-9]|[1-9]\d|1[01]\d|12[0-8])$/.test(value))
			errs.value = 'CIDR 需为 A.B.C.D/N (0–32) 或 IPv6/N (0–128)';
	} else if (r.match === 'cidr' || r.match === 'range') {
		errs.value = r.match === 'cidr' ? 'CIDR 仅支持 IP 地址字段' : '范围匹配仅支持端口字段';
	} else if (r.match === 'glob' && value.indexOf('*') < 0 && value.indexOf('?') < 0) {
		errs.value = '通配匹配值需包含 * 或 ?';
	} else if (r.field === 'mac' && r.match === 'exact') {
		if (!/^([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}$/.test(value))
			errs.value = 'MAC 精确匹配格式应为 AA:BB:CC:DD:EE:FF';
	} else if (r.field === 'ip' && r.match === 'exact') {
		if (!/^(\d{1,3}\.){3}\d{1,3}$/.test(value) && value.indexOf(':') < 0)
			errs.value = 'IP 精确匹配需填写合法的 IPv4 或 IPv6 地址';
	} else if (r.field === 'proto') {
		var protos = [ 'DNS', 'HTTP', 'TLS', 'QUIC', 'QUICV2', 'L4' ];
		if (protos.indexOf(value.toUpperCase()) < 0)
			errs.value = '协议需为 DNS / HTTP / TLS / QUIC / QUICv2 / L4';
	} else if (r.field === 'action') {
		var acts = [ 'ALLOW', 'SQM_BLOCK', 'BLOCK' ];
		if (acts.indexOf(value.toUpperCase()) < 0)
			errs.value = '动作需为 ALLOW 或 SQM_BLOCK';
	} else if (r.field === 'l4') {
		var l4s = [ 'TCP', 'UDP', 'IP' ];
		if (l4s.indexOf(value.toUpperCase()) < 0)
			errs.value = 'L4 协议需为 TCP / UDP / IP';
	}
	if (!String(r.name || '').trim())
		errs.name = '规则名称不能为空';
	return errs;
}

function downloadTextFile(name, text, mime) {
	var blob = new Blob([ text || '' ], { type: mime || 'text/plain;charset=utf-8' });
	var url = URL.createObjectURL(blob);
	var a = document.createElement('a');
	a.href = url;
	a.download = name;
	document.body.appendChild(a);
	a.click();
	document.body.removeChild(a);
	setTimeout(function() { URL.revokeObjectURL(url); }, 1000);
}

function copyToClipboard(text) {
	var val = String(text == null ? '' : text);

	if (!val)
		return Promise.reject(new Error('empty content'));
	if (navigator.clipboard && window.isSecureContext)
		return navigator.clipboard.writeText(val);
	return new Promise(function(resolve, reject) {
		var ta = document.createElement('textarea');

		ta.value = val;
		ta.setAttribute('readonly', '');
		ta.style.position = 'fixed';
		ta.style.left = '-9999px';
		ta.style.top = '0';
		document.body.appendChild(ta);
		ta.select();
		ta.setSelectionRange(0, val.length);
		var ok = false;

		try {
			ok = document.execCommand('copy');
		} catch (e) {
			ok = false;
		}
		document.body.removeChild(ta);
		if (ok)
			resolve();
		else
			reject(new Error('clipboard unavailable'));
	});
}

function escHtml(s) {
	return String(s == null ? '' : s).replace(/[&<>"']/g, function(c) {
		return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c];
	});
}

function fmtCompact(n) {
	var v = Number(n || 0);
	if (v >= 1000000)
		return (v / 1000000).toFixed(1) + 'M';
	if (v >= 10000)
		return (v / 1000).toFixed(1) + 'k';
	return fmtNum(v);
}

function niceCeil(v) {
	if (!(v > 0))
		return 1;
	var steps = [ 1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10 ];
	var exp = Math.pow(10, Math.floor(Math.log10(v)));
	var frac = v / exp;

	for (var i = 0; i < steps.length; i++)
		if (frac <= steps[i] + 1e-9)
			return steps[i] * exp;
	return 10 * exp;
}

function fmtAxis(v) {
	var n = Number(v || 0);
	if (Math.abs(n - Math.round(n)) < 1e-6)
		return fmtNum(Math.round(n));
	return n.toFixed(1);
}

function chartSmoothPath(points, closeFrom) {
	var d = '';

	if (!points.length)
		return d;
	if (points.length === 1)
		return 'M' + points[0][0].toFixed(1) + ' ' + points[0][1].toFixed(1);
	d = 'M' + points[0][0].toFixed(1) + ' ' + points[0][1].toFixed(1);
	for (var i = 0; i < points.length - 1; i++) {
		var p0 = points[Math.max(0, i - 1)];
		var p1 = points[i];
		var p2 = points[i + 1];
		var p3 = points[Math.min(points.length - 1, i + 2)];
		var c1x = p1[0] + (p2[0] - p0[0]) / 6;
		var c1y = p1[1] + (p2[1] - p0[1]) / 6;
		var c2x = p2[0] - (p3[0] - p1[0]) / 6;
		var c2y = p2[1] - (p3[1] - p1[1]) / 6;

		d += ' C' + c1x.toFixed(1) + ' ' + c1y.toFixed(1) +
		     ' ' + c2x.toFixed(1) + ' ' + c2y.toFixed(1) +
		     ' ' + p2[0].toFixed(1) + ' ' + p2[1].toFixed(1);
	}
	if (closeFrom && closeFrom.length) {
		for (var j = closeFrom.length - 1; j >= 0; j--) {
			var q0 = closeFrom[Math.min(closeFrom.length - 1, j + 1)];
			var q1 = closeFrom[j];
			var q2 = closeFrom[Math.max(0, j - 1)];
			var q3 = closeFrom[Math.max(0, j - 2)];
			var e1x = q1[0] + (q2[0] - q0[0]) / 6;
			var e1y = q1[1] + (q2[1] - q0[1]) / 6;
			var e2x = q2[0] - (q3[0] - q1[0]) / 6;
			var e2y = q2[1] - (q3[1] - q1[1]) / 6;

			d += ' L' + q1[0].toFixed(1) + ' ' + q1[1].toFixed(1);
			if (j > 0)
				d += ' C' + e1x.toFixed(1) + ' ' + e1y.toFixed(1) +
				     ' ' + e2x.toFixed(1) + ' ' + e2y.toFixed(1);
		}
		d += ' Z';
	}
	return d;
}

function buildTrendSvg(s, mode) {
	var buckets = (s && s.buckets) || [];
	var bucketSec = Number((s && s.bucket_sec) || 60);
	var W = 660, H = 224, L = 46, R = 652, T = 20, B = 178, PH = B - T;
	var maxTotal = 0;
	var seriesVals = [];

	if (!buckets.length)
		return '';
	buckets.forEach(function(b) {
		var vals = {
			dns: Number(b.dns || 0), http: Number(b.http || 0),
			tls: Number(b.tls || 0), quic: Number(b.quic || 0),
			l4: Number(b.l4 || 0)
		};
		var total = vals.dns + vals.http + vals.tls + vals.quic + vals.l4;

		seriesVals.push(vals);
		if (total > maxTotal)
			maxTotal = total;
	});
	if (maxTotal < 1)
		maxTotal = 1;
	var scaleMax = niceCeil(maxTotal);
	var slot = (R - L) / buckets.length;
	var defs = [ '<defs>' ];
	CHART_SERIES.forEach(function(series) {
		defs.push('<linearGradient id="zg-' + series.key +
			'" x1="0" y1="0" x2="0" y2="1">' +
			'<stop offset="0%" class="zg-stop-hi zg-' + series.key + '"/>' +
			'<stop offset="100%" class="zg-stop-lo zg-' + series.key + '"/>' +
			'</linearGradient>');
	});
	defs.push('</defs>');

	var parts = [
		'<svg class="zaudit-chart-svg" viewBox="0 0 ' + W + ' ' + H +
		'" role="img" aria-label="协议活动趋势图" xmlns="http://www.w3.org/2000/svg">',
		'<title>协议活动趋势</title>',
		'<desc>按时间桶统计 DNS、HTTP、TLS、QUIC 与 L4 命中次数以及 SQM 阻断标记；悬停查看分项。</desc>',
		defs.join('')
	];

	[ 0, 0.25, 0.5, 0.75, 1 ].forEach(function(frac) {
		var y = B - PH * frac;

		parts.push('<line class="zaudit-grid-line' + (frac === 0 ? ' is-axis' : '') +
			   '" x1="' + L + '" y1="' + y + '" x2="' + R + '" y2="' + y + '"/>');
		parts.push('<text class="zaudit-axis-text" x="' + (L - 6) + '" y="' +
			   (y + 4) + '" text-anchor="end">' +
			   escHtml(fmtAxis(scaleMax * frac)) + '</text>');
	});

	if (mode === 'area' && buckets.length > 1) {
		var cumul = buckets.map(function() { return 0; });
		CHART_SERIES.forEach(function(series) {
			var top = [], bottom = [];
			seriesVals.forEach(function(vals, i) {
				var lo = cumul[i];

				cumul[i] += vals[series.key];
				bottom.push([ L + i * slot + slot / 2,
					      B - Math.max(0, (lo / scaleMax) * PH) ]);
				top.push([ L + i * slot + slot / 2,
					   B - Math.max(0, (cumul[i] / scaleMax) * PH) ]);
			});
			parts.push('<g class="zaudit-series-group zaudit-sg-' + series.key + '">' +
				   '<path class="zaudit-area zaudit-area-' + series.key +
				   '" d="' + chartSmoothPath(top, bottom) + '"/>' +
				   '<path class="zaudit-line zaudit-line-' + series.key +
				   '" d="' + chartSmoothPath(top, null) + '"/>' +
				   '</g>');
		});
	} else {
		var bw = Math.max(4, slot * 0.64);
		buckets.forEach(function(b, idx) {
			var vals = seriesVals[idx];
			var total = vals.dns + vals.http + vals.tls + vals.quic + vals.l4;
			var x = L + idx * slot + (slot - bw) / 2;
			var bottom = B;

			parts.push('<g class="zaudit-trend-bar">');
			if (total > 0) {
				CHART_SERIES.forEach(function(series) {
					var v = vals[series.key];

					if (!v)
						return;
					var h = Math.max(0.7, (v / scaleMax) * PH);

					bottom -= h;
					parts.push('<rect class="' + series.cls +
						   '" x="' + x.toFixed(1) + '" y="' + bottom.toFixed(1) +
						   '" width="' + bw.toFixed(1) + '" height="' +
						   h.toFixed(1) + '" rx="1"/>');
				});
			}
			parts.push('</g>');
		});
	}

	buckets.forEach(function(b, idx) {
		if (Number(b.block || 0) <= 0)
			return;
		var vals = seriesVals[idx];
		var total = vals.dns + vals.http + vals.tls + vals.quic + vals.l4;
		var x = L + idx * slot + slot / 2;
		var topY = B - Math.max(1, (total / scaleMax) * PH) - 5;

		parts.push('<circle class="zaudit-bar-block" cx="' + x.toFixed(1) +
			   '" cy="' + Math.max(T - 1, topY).toFixed(1) +
			   '" r="2.8"><title>阻断 ' + escHtml(fmtNum(b.block)) +
			   ' 次</title></circle>');
	});

	var step = Math.max(1, Math.ceil(buckets.length / 6));
	for (var i = 0; i < buckets.length; i += step) {
		var cx = L + i * slot + slot / 2;

		parts.push('<text class="zaudit-axis-text" x="' + cx.toFixed(1) +
			   '" y="' + (B + 18) + '" text-anchor="middle">' +
			   escHtml(fmtClock(buckets[i].ts, bucketSec < 60)) + '</text>');
	}
	parts.push('<line class="zaudit-hover-line" x1="0" y1="' + T + '" x2="0" y2="' + B + '"/>');
	parts.push('<rect class="zaudit-hover-catch" x="' + L + '" y="' + T +
		   '" width="' + (R - L) + '" height="' + PH + '"/>');
	parts.push('</svg>');
	return parts.join('');
}

function trendBucketTip(s, idx) {
	var buckets = (s && s.buckets) || [];
	var b = buckets[idx];
	var bucketSec = Number((s && s.bucket_sec) || 60);
	var out;

	if (!b)
		return '';
	out = '<div class="zaudit-tip-title">' + escHtml(fmtClock(b.ts, bucketSec < 60)) + '</div>';
	CHART_SERIES.forEach(function(series) {
		var v = Number(b[series.key] || 0);

		out += '<div class="zaudit-tip-row">' +
		       '<span class="zaudit-tip-dot zaudit-bg-' + series.key + '"></span>' +
		       '<span class="zaudit-tip-name">' + escHtml(series.label) + '</span>' +
		       '<span class="zaudit-tip-val">' + escHtml(fmtNum(v)) + '</span></div>';
	});
	out += '<div class="zaudit-tip-row is-total"><span class="zaudit-tip-name">合计</span>' +
	       '<span class="zaudit-tip-val">' + escHtml(fmtNum(
			Number(b.dns || 0) + Number(b.http || 0) + Number(b.tls || 0) +
			Number(b.quic || 0) + Number(b.l4 || 0))) + '</span></div>';
	if (Number(b.block || 0) > 0)
		out += '<div class="zaudit-tip-block">SQM 阻断 ' + escHtml(fmtNum(b.block)) + ' 次</div>';
	return out;
}

function attachChartInteractions(chartEl, s) {
	if (!chartEl || !s || !(s.buckets || []).length)
		return;
	var svg = chartEl.querySelector('svg');
	var line = chartEl.querySelector('.zaudit-hover-line');
	var catchEl = chartEl.querySelector('.zaudit-hover-catch');
	var tip = chartEl.querySelector('.zaudit-tooltip');
	var buckets = s.buckets || [];

	if (!tip) {
		tip = document.createElement('div');
		tip.className = 'zaudit-tooltip';
		chartEl.appendChild(tip);
	}
	if (!catchEl)
		return;
	catchEl.addEventListener('mousemove', function(ev) {
		var rect = catchEl.getBoundingClientRect();
		var rel = (ev.clientX - rect.left) / Math.max(1, rect.width);
		var idx = Math.max(0, Math.min(buckets.length - 1,
			Math.floor(rel * buckets.length)));

		tip.innerHTML = trendBucketTip(s, idx);
		tip.classList.add('is-visible');
		var tw = tip.offsetWidth, th = tip.offsetHeight;
		var left = ev.clientX - chartEl.getBoundingClientRect().left + 12;
		if (left + tw > chartEl.clientWidth - 4)
			left = Math.max(4, ev.clientX - chartEl.getBoundingClientRect().left - tw - 12);
		tip.style.left = left + 'px';
		tip.style.top = Math.max(4, ev.clientY - chartEl.getBoundingClientRect().top - th - 8) + 'px';
		if (line && svg) {
			var L = 46, R = 652, slot = (R - L) / buckets.length;
			var x = L + idx * slot + slot / 2;

			line.setAttribute('x1', x.toFixed(1));
			line.setAttribute('x2', x.toFixed(1));
			line.classList.add('is-visible');
		}
	});
	catchEl.addEventListener('mouseleave', function() {
		tip.classList.remove('is-visible');
		if (line)
			line.classList.remove('is-visible');
	});
}

function buildDonutSvg(s) {
	var values = [
		{ key: 'dns_hits', label: 'DNS', cls: 'zaudit-donut-dns', grad: 'dg-dns' },
		{ key: 'http_hits', label: 'HTTP', cls: 'zaudit-donut-http', grad: 'dg-http' },
		{ key: 'tls_hits', label: 'TLS', cls: 'zaudit-donut-tls', grad: 'dg-tls' },
		{ key: 'quic_hits', label: 'QUIC', cls: 'zaudit-donut-quic', grad: 'dg-quic' },
		{ key: 'l4_hits', label: 'L4', cls: 'zaudit-donut-l4', grad: 'dg-l4' }
	];
	var total = 0, offset = 0, r = 62, circ = 2 * Math.PI * r;
	var defs = [ '<defs>' ];

	values.forEach(function(v) {
		total += Number(s && s[v.key] ? s[v.key] : 0);
	});
	[ 'dns', 'http', 'tls', 'quic', 'l4' ].forEach(function(key) {
		defs.push('<linearGradient id="' + ('dg-' + key) +
			'" x1="0" y1="0" x2="1" y2="1">' +
			'<stop offset="0%" class="zg-stop-hi zg-' + key + '"/>' +
			'<stop offset="100%" class="zg-stop-mid zg-' + key + '"/>' +
			'</linearGradient>');
	});
	defs.push('</defs>');

	var parts = [
		'<svg class="zaudit-donut-svg" viewBox="0 0 180 180" role="img" aria-label="协议分布环形图" xmlns="http://www.w3.org/2000/svg">',
		'<title>协议分布</title>',
		'<desc>按命中次数统计各协议占比。</desc>',
		defs.join(''),
		'<circle class="zaudit-donut-track" cx="90" cy="90" r="' + r +
		'" fill="none" stroke-width="22"/>'
	];

	if (total <= 0) {
		parts.push('<text class="zaudit-donut-center-val" x="90" y="90" text-anchor="middle">0</text>');
		parts.push('<text class="zaudit-donut-center-label" x="90" y="109" text-anchor="middle">命中</text>');
		parts.push('</svg>');
		return parts.join('');
	}
	values.forEach(function(v, idx) {
		var val = Number(s && s[v.key] ? s[v.key] : 0);

		if (!val)
			return;
		var len = (val / total) * circ;

		parts.push('<circle class="zaudit-donut-seg ' + v.cls +
			   '" data-donut-idx="' + idx + '" cx="90" cy="90" r="' + r +
			   '" fill="none" stroke-width="22" stroke-dasharray="' +
			   len.toFixed(2) + ' ' + (circ - len).toFixed(2) +
			   '" stroke-dashoffset="' + (-offset).toFixed(2) +
			   '" transform="rotate(-90 90 90)"><title>' +
			   escHtml(v.label + ': ' + fmtNum(val) + ' (' +
				    (val * 100 / total).toFixed(1) + '%)') + '</title></circle>');
		offset += len;
	});
	parts.push('<text class="zaudit-donut-center-val" x="90" y="86" text-anchor="middle">' +
		   escHtml(fmtCompact(total)) + '</text>');
	parts.push('<text class="zaudit-donut-center-label" x="90" y="106" text-anchor="middle">命中</text>');
	parts.push('<text class="zaudit-donut-center-sub" x="90" y="122" text-anchor="middle"></text>');
	parts.push('</svg>');
	return parts.join('');
}

function attachDonutInteractions(wrap, s, legendRows) {
	if (!wrap || !s)
		return;
	var segs = wrap.querySelectorAll('.zaudit-donut-seg');
	var centerVal = wrap.querySelector('.zaudit-donut-center-val');
	var centerSub = wrap.querySelector('.zaudit-donut-center-sub');
	var total = 0;
	var series = [
		{ key: 'dns_hits', label: 'DNS' }, { key: 'http_hits', label: 'HTTP' },
		{ key: 'tls_hits', label: 'TLS' }, { key: 'quic_hits', label: 'QUIC' },
		{ key: 'l4_hits', label: 'L4' }
	];

	series.forEach(function(v) { total += Number(s[v.key] || 0); });
	segs.forEach(function(seg) {
		var idx = Number(seg.getAttribute('data-donut-idx'));
		var v = series[idx];
		var val = Number(s[v.key] || 0);

		seg.addEventListener('mouseenter', function() {
			seg.classList.add('is-hover');
			if (centerVal)
				centerVal.textContent = fmtCompact(val);
			if (centerSub)
				centerSub.textContent = v.label + ' ' +
					(total > 0 ? (val * 100 / total).toFixed(1) + '%' : '');
			(legendRows || []).forEach(function(r, i) {
				r.classList.toggle('is-active', i === idx);
			});
		});
		seg.addEventListener('mouseleave', function() {
			seg.classList.remove('is-hover');
			if (centerVal)
				centerVal.textContent = fmtCompact(total);
			if (centerSub)
				centerSub.textContent = '';
			(legendRows || []).forEach(function(r) {
				r.classList.remove('is-active');
			});
		});
	});
}

function reportKeyLabel(dim, key) {
	var k = String(key == null ? '' : key);

	if (!k)
		return '-';
	if (dim === 'admission') {
		var st = ADMISSION_STATES[k];

		return st ? st[0] : k;
	}
	if (dim === 'action') {
		if (k === 'SQM_BLOCK')
			return 'SQM 阻断';
		if (k === 'ALLOW')
			return '放行（审计）';
	}
	if (dim === 'port') {
		var hint = REPORT_PORT_HINTS[k];

		return hint ? k + ' · ' + hint : k;
	}
	if (dim === 'app')
		return appCategoryLabel(k);
	return k;
}

/*
 * Application dimension keys are emitted by the daemon in a structured
 * form ("cat:<id>/app:<id>") so that the web console can resolve the
 * human readable label from the SQM application library.
 */
var AUDIT_APP_MAP = {};

function appCategoryLabel(key) {
	var m = /^cat:(\d+)\/app:(\d+)$/.exec(String(key || ''));

	if (!m)
		return String(key || '-');
	var cid = Number(m[1]), aid = Number(m[2]);

	if (!cid && !aid)
		return '未识别分类';
	var catName = SQM_CAT_NAMES[cid] || '';
	var appName = (aid > 0 && AUDIT_APP_MAP[aid]) ? String(AUDIT_APP_MAP[aid]) : '';

	return [ appName, catName ].filter(function(s) { return !!s; }).join(' · ') ||
		('分类 ' + cid);
}

function reportKeyBadgeClass(dim, key) {
	var k = String(key || '');

	if (dim === 'proto') {
		if (k.indexOf('QUIC') === 0)
			return 'zaudit-badge zaudit-b-quic';
		if (k === 'TLS')
			return 'zaudit-badge zaudit-b-tls';
		if (k === 'HTTP')
			return 'zaudit-badge zaudit-b-http';
		if (k === 'DNS')
			return 'zaudit-badge zaudit-b-dns';
		return 'zaudit-badge zaudit-b-l4';
	}
	if (dim === 'action')
		return 'zaudit-badge ' + (k === 'SQM_BLOCK' ? 'zaudit-b-blk' : 'zaudit-b-tag');
	if (dim === 'admission') {
		var st = ADMISSION_STATES[k];

		return 'zaudit-badge ' + (st ? st[1] : 'zaudit-b-l4');
	}
	if (dim === 'rule')
		return 'zaudit-badge ' + ((k === '(未命中规则)' || k === '(白名单例外)') ? 'zaudit-b-l4' : 'zaudit-b-warn');
	if (dim === 'app')
		return 'zaudit-badge ' + (k.indexOf('cat:0/app:0') === 0 ? 'zaudit-b-l4' : 'zaudit-b-tag');
	return '';
}

function reportToneClass(dim, key, metric) {
	var k = String(key || '');

	if (metric === 'blocks')
		return 'zaudit-rfill-block';
	if (dim === 'proto') {
		if (k.indexOf('QUIC') === 0)
			return 'zaudit-rfill-quic';
		if (k === 'TLS')
			return 'zaudit-rfill-tls';
		if (k === 'HTTP')
			return 'zaudit-rfill-http';
		if (k === 'DNS')
			return 'zaudit-rfill-dns';
		return 'zaudit-rfill-l4';
	}
	if (dim === 'action')
		return k === 'SQM_BLOCK' ? 'zaudit-rfill-block' : 'zaudit-rfill-accent';
	if (dim === 'admission') {
		if (k === 'authorized')
			return 'zaudit-rfill-ok';
		if (k === 'denied')
			return 'zaudit-rfill-block';
		return 'zaudit-rfill-warn';
	}
	if (dim === 'rule')
		return (k === '(未命中规则)' || k === '(白名单例外)') ? 'zaudit-rfill-l4' : 'zaudit-rfill-rule';
	if (dim === 'app')
		return k.indexOf('cat:0/app:0') === 0 ? 'zaudit-rfill-l4' : 'zaudit-rfill-accent';
	return 'zaudit-rfill-accent';
}

function reportHourSortValue(key, refTs) {
	var m = /^(\d{2})-(\d{2}) (\d{2}):00$/.exec(String(key || ''));

	if (!m)
		return null;
	var ref = new Date(Number(refTs || 0) ? Number(refTs) * 1000 : Date.now());
	var year = ref.getFullYear();
	var mo = Number(m[1]) - 1, day = Number(m[2]), hr = Number(m[3]);
	var t = new Date(year, mo, day, hr, 0, 0, 0).getTime();

	/* 跨年时间窗：明显晚于报表截止时间的月日归入上一年度 */
	if (t > ref.getTime() + 86400000)
		t = new Date(year - 1, mo, day, hr, 0, 0, 0).getTime();
	return t;
}

function prepareReportRows(rep) {
	var rows = (rep && rep.table ? rep.table : []).slice();

	if (!rows.length)
		return rows;
	if (rep.dimension === 'hour') {
		rows.sort(function(a, b) {
			var ta = reportHourSortValue(a.key, rep.until);
			var tb = reportHourSortValue(b.key, rep.until);

			if (ta !== null && tb !== null && ta !== tb)
				return ta - tb;
			return String(a.key || '').localeCompare(String(b.key || ''));
		});
	} else {
		rows.sort(function(a, b) {
			return (Number(b.hits || 0) - Number(a.hits || 0)) ||
			       (Number(b.records || 0) - Number(a.records || 0)) ||
			       String(a.key || '').localeCompare(String(b.key || ''));
		});
	}
	return rows;
}

function reportSummaryStats(rep, rows) {
	var s = {
		rowRecords: 0, rowHits: 0, rowBlocks: 0,
		totalHits: Number(rep && rep.total_hits || 0),
		topHits: null, topBlocks: null, topRecords: null,
		blockRate: 0
	};

	(rows || []).forEach(function(r) {
		var rec = Number(r.records || 0), h = Number(r.hits || 0), b = Number(r.blocks || 0);

		s.rowRecords += rec;
		s.rowHits += h;
		s.rowBlocks += b;
		if (h > 0 && (!s.topHits || h > Number(s.topHits.hits || 0)))
			s.topHits = r;
		if (!s.topRecords || rec > Number(s.topRecords.records || 0))
			s.topRecords = r;
		if (b > 0 && (!s.topBlocks || b > Number(s.topBlocks.blocks || 0)))
			s.topBlocks = r;
	});
	if (!s.totalHits)
		s.totalHits = s.rowHits;
	s.blockRate = s.rowRecords > 0 ? (s.rowBlocks * 100 / s.rowRecords) : 0;
	return s;
}

function reportChartData(rows, dim, metric) {
	var out = [];

	(rows || []).forEach(function(r, idx) {
		var v = Number(r[metric] || 0);

		if (dim === 'hour' || v > 0)
			out.push({ row: r, idx: idx, val: v });
	});
	if (dim !== 'hour')
		out = out.slice(0, REPORT_CHART_TOP);
	return out;
}

function truncateReportLabel(s, max) {
	s = String(s == null ? '' : s);
	if (s.length <= max)
		return s;
	return s.slice(0, max - 1) + '…';
}

function reportCrcHex(v) {
	if (v == null || v === '')
		return '';
	return (Number(v) >>> 0).toString(16).padStart(8, '0').toUpperCase();
}

function reportNiceAxis(maxVal) {
	maxVal = Math.max(1, Number(maxVal) || 0);
	var step, axisMax, raw, exp, bases, i;

	if (maxVal <= 10) {
		step = Math.max(1, Math.ceil(maxVal / 4));
	} else {
		raw = maxVal / 4;
		exp = Math.pow(10, Math.floor(Math.log10(raw)));
		bases = [ 1, 2, 2.5, 5, 10 ];
		step = 10 * exp;
		for (i = 0; i < bases.length; i++) {
			if (bases[i] * exp * 4 >= maxVal) {
				step = bases[i] * exp;
				break;
			}
		}
	}
	axisMax = Math.ceil(maxVal / step) * step;
	return { max: axisMax, step: step };
}

function buildReportBarChart(rows, dim, metric) {
	var list = reportChartData(rows, dim, metric);
	var rawMax = 1, total = 0;
	var W = 720, barX = 188, barW = 360, valueX = 556, pctX = 708;
	var barH = 26, gap = 8, axisH = 26, padB = 4;

	if (!list.length)
		return '';
	list.forEach(function(it) {
		if (it.val > rawMax)
			rawMax = it.val;
		total += it.val;
	});
	var axis = reportNiceAxis(rawMax);
	var scaleMax = axis.max;
	var H = axisH + list.length * (barH + gap) - gap + padB;
	var dimLabel = REPORT_DIM_META[dim] ? REPORT_DIM_META[dim].label : dim;
	var parts = [
		'<svg class="zaudit-report-svg zaudit-report-barsvg" viewBox="0 0 ' + W + ' ' + H +
		'" role="img" aria-label="' + escHtml(dimLabel + '分布条形图，共 ' + list.length + ' 项') +
		'" xmlns="http://www.w3.org/2000/svg">',
		'<desc>' + escHtml('按' + (REPORT_METRIC_NAMES[metric] || metric) + '排序的' + dimLabel + '分布，可点击条形下钻。') + '</desc>',
		'<text class="zaudit-report-axis-head" x="0" y="11">维度取值</text>',
		'<text class="zaudit-report-axis-head" x="' + pctX + '" y="11" text-anchor="end">占比</text>'
	];

	for (var tickVal = 0; tickVal <= scaleMax + axis.step / 1000; tickVal += axis.step) {
		var frac = tickVal / scaleMax;
		var tx = barX + barW * frac;
		var anchor = frac <= 0.001 ? 'start' : (frac >= 0.999 ? 'end' : 'middle');

		parts.push('<line class="zaudit-report-vgrid" x1="' + tx.toFixed(1) + '" y1="16" x2="' +
			   tx.toFixed(1) + '" y2="' + (H - 2) + '"/>');
		parts.push('<text class="zaudit-report-axis-tick" x="' + tx.toFixed(1) + '" y="11" text-anchor="' +
			   anchor + '">' + escHtml(fmtCompact(tickVal)) + '</text>');
	}
	list.forEach(function(it, di) {
		var r = it.row, v = it.val;
		var y = axisH + di * (barH + gap);
		var w = Math.max(3, Math.min(barW, (v / scaleMax) * barW));
		var pct = total > 0 ? (v * 100 / total) : 0;
		var fullLabel = reportKeyLabel(dim, r.key);
		var label = truncateReportLabel(fullLabel, 20);
		var tone = reportToneClass(dim, r.key, metric);
		var blocks = Number(r.blocks || 0), recs = Number(r.records || 0);
		var blockCap = '';

		if (metric !== 'blocks' && blocks > 0 && recs > 0) {
			var ratio = Math.min(1, blocks / recs);
			var capW = Math.max(3, w * ratio);

			blockCap = '<rect class="zaudit-report-bar-blockcap" x="' + barX + '" y="' + y +
				  '" width="' + capW.toFixed(1) + '" height="' + barH + '" rx="7"/>';
		}
		parts.push(
			'<g class="zaudit-report-bar" data-report-idx="' + it.idx +
			'" tabindex="0" role="button" aria-label="' +
			escHtml(fullLabel + '，' + (REPORT_METRIC_NAMES[metric] || metric) + ' ' + fmtNum(v) + '，占比 ' + pct.toFixed(1) + '%') + '">' +
			'<title>' + escHtml(fullLabel + ' · ' + fmtNum(v) + ' · ' + pct.toFixed(1) + '%') + '</title>' +
			'<rect class="zaudit-report-rowbg" x="0" y="' + (y - gap / 2) +
			'" width="' + W + '" height="' + (barH + gap) + '" rx="7"/>' +
			'<text class="zaudit-report-rank" x="0" y="' + (y + barH / 2 + 4).toFixed(1) + '">' +
			(di < 9 ? '0' : '') + (di + 1) + '</text>' +
			'<text class="zaudit-report-bar-label" x="24" y="' + (y + barH / 2 + 4).toFixed(1) + '">' +
			escHtml(label) + '</text>' +
			'<rect class="zaudit-report-bar-track" x="' + barX + '" y="' + y +
			'" width="' + barW + '" height="' + barH + '" rx="7"/>' +
			'<rect class="zaudit-report-bar-fill ' + tone + '" x="' + barX + '" y="' + y +
			'" width="' + w.toFixed(1) + '" height="' + barH + '" rx="7"/>' +
			blockCap +
			'<text class="zaudit-report-bar-val" x="' + valueX + '" y="' + (y + barH / 2 + 4).toFixed(1) + '">' +
			escHtml(fmtNum(v)) + '</text>' +
			'<text class="zaudit-report-bar-pct" x="' + pctX + '" y="' + (y + barH / 2 + 4).toFixed(1) +
			'" text-anchor="end">' + pct.toFixed(1) + '%</text>' +
			'<rect class="zaudit-report-hitrow" x="0" y="' + (y - gap / 2) + '" width="' + W +
			'" height="' + (barH + gap) + '"/>' +
			'</g>'
		);
	});
	parts.push('</svg>');
	return parts.join('');
}

function buildReportHourChart(rows, dim, metric) {
	var list = (rows || []).map(function(r, idx) {
		return { row: r, idx: idx, val: Number(r[metric] || 0) };
	});
	var maxVal = 1;
	var W = 720, H = 286, L = 58, R = 696, T = 30, B = 216, PH = B - T;
	var n = list.length;

	if (!n)
		return '';
	list.forEach(function(it) {
		if (it.val > maxVal)
			maxVal = it.val;
	});
	var axis = reportNiceAxis(maxVal);
	var scaleMax = axis.max;
	var slotW = (R - L) / n;
	var points = list.map(function(it, i) {
		return [ L + (i + 0.5) * slotW, B - (it.val / scaleMax) * PH ];
	});
	var baseline = points.map(function(p) { return [ p[0], B ]; });
	var peak = 0;

	list.forEach(function(it, i) {
		if (it.val > list[peak].val)
			peak = i;
	});
	var parts = [
		'<svg class="zaudit-report-svg zaudit-report-hoursvg" viewBox="0 0 ' + W + ' ' + H +
		'" role="img" aria-label="小时趋势折线图，共 ' + n + ' 个时间点" xmlns="http://www.w3.org/2000/svg">',
		'<desc>' + escHtml('按小时聚合的' + (REPORT_METRIC_NAMES[metric] || metric) + '趋势，悬停查看明细。') + '</desc>',
		'<defs><linearGradient id="zreport-area-grad" x1="0" y1="0" x2="0" y2="1">' +
		'<stop offset="0%" class="zaudit-report-grad-hi"/>' +
		'<stop offset="100%" class="zaudit-report-grad-lo"/>' +
		'</linearGradient></defs>'
	];
	for (var tickVal = 0; tickVal <= scaleMax + axis.step / 1000; tickVal += axis.step) {
		var ty = B - PH * (tickVal / scaleMax);

		parts.push('<line class="zaudit-report-grid-line' + (tickVal === 0 ? ' is-axis' : '') +
			   '" x1="' + L + '" y1="' + ty.toFixed(1) + '" x2="' + R + '" y2="' + ty.toFixed(1) + '"/>');
		parts.push('<text class="zaudit-report-axis-text" x="' + (L - 8) + '" y="' +
			   (ty + 4).toFixed(1) + '" text-anchor="end">' +
			   escHtml(fmtAxis(tickVal)) + '</text>');
	}
	if (n === 1) {
		var sx = points[0][0], sy = points[0][1];
		var barTop = Math.min(sy, B - 2);
		var barH = Math.max(0, B - barTop);

		if (barH > 0)
			parts.push('<rect class="zaudit-report-single-bar" x="' + (sx - 20).toFixed(1) +
				   '" y="' + barTop.toFixed(1) + '" width="40" height="' + barH.toFixed(1) +
				   '" rx="8"/>');
	} else {
		parts.push('<path class="zaudit-report-area" d="' + chartSmoothPath(points, baseline) + '"/>');
		parts.push('<path class="zaudit-report-line" d="' + chartSmoothPath(points, null) + '"/>');
	}
	if (maxVal > 0) {
		var px = points[peak][0], py = points[peak][1];

		parts.push('<text class="zaudit-report-peak" x="' + px.toFixed(1) + '" y="' +
			   Math.max(T + 12, py - 11).toFixed(1) + '" text-anchor="middle">' +
			   escHtml(fmtCompact(list[peak].val)) + '</text>');
	}

	var labelStep = Math.max(1, Math.ceil(n / 6));

	list.forEach(function(it, i) {
		var x = points[i][0], y = points[i][1];
		var fullLabel = reportKeyLabel(dim, it.row.key);
		var val = Number(it.row[metric] || 0);

		parts.push('<g class="zaudit-report-band" data-report-idx="' + it.idx +
			   '" tabindex="0" role="button" aria-label="' +
			   escHtml(fullLabel + '，' + (REPORT_METRIC_NAMES[metric] || metric) + ' ' + fmtNum(val)) + '">' +
			   '<title>' + escHtml(fullLabel + ' · ' + fmtNum(val)) + '</title>' +
			   '<line class="zaudit-report-guide" x1="' + x.toFixed(1) + '" y1="' + T +
			   '" x2="' + x.toFixed(1) + '" y2="' + B + '"/>' +
			   '<circle class="zaudit-report-point-dot" cx="' + x.toFixed(1) + '" cy="' +
			   y.toFixed(1) + '" r="' + (n === 1 ? '4.4' : '3.2') + '"/>' +
			   '<rect class="zaudit-report-hit" x="' + (L + i * slotW).toFixed(1) + '" y="' + T +
			   '" width="' + slotW.toFixed(1) + '" height="' + PH + '"/>' +
			   '</g>');
		if (i % labelStep === 0 || i === n - 1) {
			var tick = n > 8 ? fullLabel.slice(-5) : fullLabel;

			parts.push('<text class="zaudit-report-axis-text" x="' + x.toFixed(1) + '" y="' +
				   (B + 18) + '" text-anchor="middle">' + escHtml(tick) + '</text>');
		}
	});
	parts.push('</svg>');
	return parts.join('');
}

function buildReportChart(rows, dim, metric) {
	if (!rows || !rows.length)
		return '';
	if (dim === 'hour')
		return buildReportHourChart(rows, dim, metric);
	return buildReportBarChart(rows, dim, metric);
}

function reportChartTipHtml(dim, row, metric, sharePct, drillable) {
	var label = reportKeyLabel(dim, row.key);
	var raw = String(row.key == null ? '' : row.key);
	var blocks = Number(row.blocks || 0);
	var html = '<div class="zaudit-tip-title zaudit-tip-key">' + escHtml(label) + '</div>';

	if (label !== raw)
		html += '<div class="zaudit-tip-sub">' + escHtml(raw) + '</div>';
	html += '<div class="zaudit-tip-row"><span class="zaudit-tip-name">聚合记录</span>' +
		'<span class="zaudit-tip-val">' + escHtml(fmtNum(row.records)) + '</span></div>' +
		'<div class="zaudit-tip-row"><span class="zaudit-tip-name">命中次数</span>' +
		'<span class="zaudit-tip-val">' + escHtml(fmtNum(row.hits)) + '</span></div>' +
		'<div class="zaudit-tip-row"><span class="zaudit-tip-name">阻断次数</span>' +
		'<span class="zaudit-tip-val' + (blocks > 0 ? ' is-danger' : '') + '">' +
		escHtml(fmtNum(blocks)) + '</span></div>' +
		'<div class="zaudit-tip-row is-total"><span class="zaudit-tip-name">' +
		escHtml(REPORT_METRIC_NAMES[metric] || metric) + '占比</span>' +
		'<span class="zaudit-tip-val">' + Number(sharePct || 0).toFixed(1) + '%</span></div>';
	if (drillable)
		html += '<div class="zaudit-tip-hint">点击下钻查看明细</div>';
	return html;
}

function attachReportChartInteractions(wrap, self) {
	if (!wrap || wrap.getAttribute('data-report-bound') === '1')
		return;
	wrap.setAttribute('data-report-bound', '1');

	var tip = wrap.querySelector('.zaudit-report-tooltip');

	if (!tip) {
		tip = document.createElement('div');
		tip.className = 'zaudit-tooltip zaudit-report-tooltip';
		wrap.appendChild(tip);
	}
	var closest = function(el) {
		return (el && el.closest) ? el.closest('[data-report-idx]') : null;
	};
	var hide = function() {
		tip.classList.remove('is-visible');
		wrap.querySelectorAll('[data-report-idx].is-active').forEach(function(n) {
			n.classList.remove('is-active');
		});
	};
	var show = function(t, clientX, clientY) {
		var rep = self.lastData && self.lastData.report;
		var rows = self._reportRows || [];
		var idx = Number(t.getAttribute('data-report-idx'));
		var row = rows[idx];

		if (!rep || !row)
			return;
		var dim = rep.dimension || self.reportDim || 'proto';
		var metric = self.reportMetric || 'hits';
		var list = reportChartData(rows, dim, metric);
		var total = 0;

		list.forEach(function(it) { total += it.val; });
		var val = Number(row[metric] || 0);
		var pct = total > 0 ? val * 100 / total : 0;
		var drillable = !!dimDrillKey(dim, row.key) || dim === 'rule' || dim === 'admission';

		wrap.querySelectorAll('[data-report-idx].is-active').forEach(function(n) {
			if (n !== t)
				n.classList.remove('is-active');
		});
		t.classList.add('is-active');
		tip.innerHTML = reportChartTipHtml(dim, row, metric, pct, drillable);
		tip.classList.add('is-visible');

		var rect = wrap.getBoundingClientRect();
		var tw = tip.offsetWidth, th = tip.offsetHeight;
		var x = clientX - rect.left + 14;
		var y = clientY - rect.top - th - 12;

		if (x + tw > rect.width - 6)
			x = Math.max(6, clientX - rect.left - tw - 14);
		if (y < 6)
			y = Math.min(rect.height - th - 6, clientY - rect.top + 16);
		if (y < 6)
			y = 6;
		tip.style.left = x + 'px';
		tip.style.top = y + 'px';
	};

	wrap.addEventListener('mousemove', function(ev) {
		var t = closest(ev.target);

		if (!t) {
			hide();
			return;
		}
		show(t, ev.clientX, ev.clientY);
	});
	wrap.addEventListener('mouseleave', hide);
	wrap.addEventListener('focusin', function(ev) {
		var t = closest(ev.target);

		if (!t)
			return;
		var rect = t.getBoundingClientRect();

		show(t, rect.left + rect.width / 2, rect.top + 8);
	});
	wrap.addEventListener('focusout', function(ev) {
		if (!wrap.contains(ev.relatedTarget))
			hide();
	});
	var activate = function(ev) {
		var t = closest(ev.target);

		if (!t)
			return;
		var rows = self._reportRows || [];
		var row = rows[Number(t.getAttribute('data-report-idx'))];
		var rep = self.lastData && self.lastData.report;

		if (row && rep)
			self.drillReportRow(rep, row);
	};

	wrap.addEventListener('click', activate);
	wrap.addEventListener('keydown', function(ev) {
		if (ev.key !== 'Enter' && ev.key !== ' ')
			return;
		var t = closest(ev.target);

		if (!t)
			return;
		ev.preventDefault();
		activate(ev);
	});
}

function dimDrillKey(dim, key) {
	if (dim === 'client') {
		var m = /\(([0-9A-Fa-f:]{17})\)\s*$/.exec(key || '');

		return m ? { mac: m[1] } : null;
	}
	if (dim === 'domain')
		return { q: key === '(无域名)' ? '' : key };
	if (dim === 'proto')
		return { proto: key };
	if (dim === 'action')
		return { action: key };
	return null;
}

/* ------------------------------------------------------------------ */
/* Persisted UI preferences and view-local runtime hooks               */
/* ------------------------------------------------------------------ */

var PREF_AUTO_REFRESH = 'zaudit.autoRefresh';
var PREF_TREND_MODE = 'zaudit.trendMode';

function readPref(key, def) {
	try {
		var v = window.localStorage.getItem(key);
		return v == null ? def : v;
	} catch (e) {
		return def;
	}
}

function writePref(key, value) {
	try {
		window.localStorage.setItem(key, String(value));
	} catch (e) { /* private mode / storage disabled */ }
}

/*
 * Keep focus and scroll anchors across DOM refreshes. The console redraws
 * its content tree from scratch after each poll; without this the page
 * jumps to the top and loses keyboard focus every five seconds.
 */
function captureUiState(rootEl) {
	if (!rootEl)
		return null;
	var active = document.activeElement;
	var path = null;
	if (active && active !== rootEl && rootEl.contains(active)) {
		var cur = active;
		var parts = [];
		while (cur && cur !== rootEl) {
			var parent = cur.parentElement;
			if (!parent)
				break;
			parts.unshift(Array.prototype.indexOf.call(parent.children, cur));
			cur = parent;
		}
		if (cur === rootEl)
			path = parts;
	}
	var scrolls = [];
	var nodes = rootEl.querySelectorAll('.zac-table-wrap, .zaudit-table-wrap, .zac-nav, .zaudit-tabs, .zac-workspace');
	for (var i = 0; i < nodes.length; i++) {
		var n = nodes[i];
		if (n.scrollTop || n.scrollLeft) {
			scrolls.push({
				cls: n.className,
				idx: i,
				top: n.scrollTop,
				left: n.scrollLeft
			});
		}
	}
	return {
		path: path,
		tag: active && active.tagName ? active.tagName : '',
		id: active && active.id ? active.id : '',
		scrolls: scrolls,
		winX: window.scrollX || 0,
		winY: window.scrollY || 0
	};
}

function restoreUiState(rootEl, state) {
	if (!rootEl || !state)
		return;
	try {
		window.scrollTo(state.winX || 0, state.winY || 0);
	} catch (e) { /* non-scrollable viewport */ }
	var nodes = rootEl.querySelectorAll('.zac-table-wrap, .zaudit-table-wrap, .zac-nav, .zaudit-tabs, .zac-workspace');
	for (var i = 0; i < state.scrolls.length; i++) {
		var sc = state.scrolls[i];
		var n = nodes[sc.idx];
		if (n && n.className === sc.cls) {
			n.scrollTop = sc.top;
			n.scrollLeft = sc.left;
		}
	}
	if (!state.path)
		return;
	var active = document.activeElement;
	if (active && active !== document.body && rootEl.contains(active))
		return;
	var cur = rootEl;
	for (var j = 0; j < state.path.length; j++) {
		cur = cur && cur.children ? cur.children[state.path[j]] : null;
		if (!cur)
			break;
	}
	if (cur && cur.focus) {
		try { cur.focus({ preventScroll: true }); } catch (e) { try { cur.focus(); } catch (e2) {} }
	} else if (state.id) {
		var byId = document.getElementById(state.id);
		if (byId && rootEl.contains(byId) && byId.focus) {
			try { byId.focus({ preventScroll: true }); } catch (e3) {
				try { byId.focus(); } catch (e4) {}
			}
		}
	}
}

var activeAuditView = null;
var clockTimer = null;
var globalHandlersBound = false;

/* LuCI keeps an empty hidden #modal_overlay > .modal node in the DOM (and some
 * themes such as openwrt-2020 hide it off-screen rather than display:none);
 * check body.modal-overlay-active first so polling works across all themes. */
function hasOpenAuditModal() {
	if (document.body && document.body.classList &&
	    document.body.classList.contains('modal-overlay-active'))
		return true;
	var modals = document.querySelectorAll('.cbi-modal');
	for (var i = 0; i < modals.length; i++) {
		if (modals[i].closest && modals[i].closest('#modal_overlay'))
			continue;
		var cs = window.getComputedStyle(modals[i]);
		if (cs.display !== 'none' && cs.visibility !== 'hidden')
			return true;
	}
	return false;
}

function bindGlobalAuditHandlers() {
	if (globalHandlersBound)
		return;
	globalHandlersBound = true;
	document.addEventListener('visibilitychange', function() {
		if (document.hidden)
			return;
		var v = activeAuditView;
		if (v && v.rootEl && document.body.contains(v.rootEl))
			v.onVisibilityResume();
	});
	document.addEventListener('keydown', function(ev) {
		if (ev.defaultPrevented || ev.ctrlKey || ev.metaKey || ev.altKey)
			return;
		var v = activeAuditView;
		if (!v || !v.rootEl || !document.body.contains(v.rootEl))
			return;
		var t = ev.target;
		var tag = t && t.tagName ? t.tagName : '';
		var typing = /^(INPUT|TEXTAREA|SELECT)$/.test(tag) || (t && t.isContentEditable);
		if (ev.key === '/' && !typing) {
			var q = v.rootEl.querySelector('.zac-filter-input:not(.is-mac)');
			if (q) {
				ev.preventDefault();
				q.focus();
				if (q.select)
					q.select();
			}
		} else if (ev.key === 'Escape' && typing && t.classList &&
			   t.classList.contains('zac-filter-input')) {
			ev.preventDefault();
			if (t.value) {
				t.value = '';
				if (t.classList.contains('is-mac'))
					v.applyFilter({ mac: '' });
				else
					v.applyFilter({ q: '' });
			} else {
				t.blur();
			}
		}
	});
}

return view.extend({
	consoleModule: 'dashboard',
	rankDim: 'client',
	rankShown: 60,
	activeTab: 'stream',
	logScope: 'all',
	reportDim: 'proto',
	reportWindow: 3600,
	reportMetric: 'hits',
	reportFilter: '',
	trendMode: readPref(PREF_TREND_MODE, 'area') === 'bar' ? 'bar' : 'area',
	filterMac: '',
	filterProto: '',
	filterAction: '',
	filterQuery: '',
	filterWindow: 0,
	filterSort: 'time_desc',
	overviewWindow: 3600,
	page: 1,
	pageSize: 100,
	autoRefresh: readPref(PREF_AUTO_REFRESH, '1') !== '0',
	uciEnabled: false,
	exportMaxLines: 256,
	lastData: null,
	lastUpdated: null,
	appMap: null,
	_reqGen: 0,
	_inFlight: false,
	_saving: false,
	_loading: false,
	_lastError: null,
	_sig: '',
	_exporting: null,
	_draft: null,
	_rulesDraft: null,
	_rulesRemoved: [],
	_newRuleSeq: 0,
	_reportRows: null,
	_reportCache: null,
	_reportPending: {},
	_barObserver: null,

	parseSqmApps: function(raw) {
		var map = {};

		if (!raw || typeof raw !== 'object')
			return map;
		var list = Array.isArray(raw.apps) ? raw.apps : (Array.isArray(raw) ? raw : null);

		if (list) {
			list.forEach(function(it) {
				if (it && it.id && it.name)
					map[Number(it.id)] = String(it.name);
			});
		} else {
			Object.keys(raw).forEach(function(k) {
				var id = Number(k);
				if (id > 0 && typeof raw[k] === 'string')
					map[id] = raw[k];
				else if (id > 0 && raw[k] && raw[k].name)
					map[id] = String(raw[k].name);
			});
		}
		AUDIT_APP_MAP = map;
		return map;
	},

	lookupAppBadge: function(appId, catId) {
		var aid = Number(appId || 0);
		var cid = Number(catId || 0);
		if (aid > 0 && this.appMap && this.appMap[aid])
			return this.appMap[aid];
		if (cid > 0 && SQM_CAT_NAMES[cid])
			return SQM_CAT_NAMES[cid];
		return '';
	},

	readUciSettings: function() {
		var sid = resolveAuditSection(false);
		var num = function(key, def) {
			var raw = uci.get('zte_audit', sid, key);
			return clampInt(raw == null || raw === '' ? def : raw,
				SETTING_FIELDS[key] ? SETTING_FIELDS[key].min : 0,
				SETTING_FIELDS[key] ? SETTING_FIELDS[key].max : 999999,
				def);
		};
		return {
			enabled: uci.get('zte_audit', sid, 'enabled') === '1',
			quic_decrypt: uci.get('zte_audit', sid, 'quic_decrypt') !== '0',
			log_dns: uci.get('zte_audit', sid, 'log_dns') !== '0',
			log_l4: uci.get('zte_audit', sid, 'log_l4') === '1',
			persist: uci.get('zte_audit', sid, 'persist') === '1',
			quic_budget_pps: num('quic_budget_pps', 2000),
			dedup_window_sec: num('dedup_window_sec', 10),
			max_records: num('max_records', 2048),
			persist_interval_sec: num('persist_interval_sec', 300),
			syslog_enable: uci.get('zte_audit', sid, 'syslog_enable') === '1',
			syslog_json: uci.get('zte_audit', sid, 'syslog_json') !== '0',
			webhook_enable: uci.get('zte_audit', sid, 'webhook_enable') === '1',
			alert_min_severity: String(uci.get('zte_audit', sid, 'alert_min_severity') || 'warn'),
			alert_silence_sec: num('alert_silence_sec', 300),
			export_max_lines: num('export_max_lines', 256),
			syslog_port: num('syslog_port', 514),
			device_id: String(uci.get('zte_audit', sid, 'device_id') || ''),
			site_id: String(uci.get('zte_audit', sid, 'site_id') || ''),
			syslog_host: String(uci.get('zte_audit', sid, 'syslog_host') || ''),
			webhook_url: String(uci.get('zte_audit', sid, 'webhook_url') || ''),
			webhook_token: String(uci.get('zte_audit', sid, 'webhook_token') || '')
		};
	},

	settingsToDraft: function(s) {
		return {
			enabled: !!s.enabled,
			quic_decrypt: !!s.quic_decrypt,
			log_dns: !!s.log_dns,
			log_l4: !!s.log_l4,
			persist: !!s.persist,
			quic_budget_pps: String(s.quic_budget_pps),
			dedup_window_sec: String(s.dedup_window_sec),
			max_records: String(s.max_records),
			persist_interval_sec: String(s.persist_interval_sec),
			syslog_enable: !!s.syslog_enable,
			syslog_json: !!s.syslog_json,
			webhook_enable: !!s.webhook_enable,
			alert_min_severity: String(s.alert_min_severity || 'warn'),
			alert_silence_sec: String(s.alert_silence_sec),
			export_max_lines: String(s.export_max_lines),
			syslog_port: String(s.syslog_port),
			device_id: String(s.device_id || ''),
			site_id: String(s.site_id || ''),
			syslog_host: String(s.syslog_host || ''),
			webhook_url: String(s.webhook_url || ''),
			webhook_token: String(s.webhook_token || '')
		};
	},

	ensureDraft: function() {
		if (!this._draft)
			this._draft = this.settingsToDraft(this.readUciSettings());
		return this._draft;
	},

	draftDirty: function() {
		if (!this._draft)
			return false;
		var base = this.settingsToDraft(this.readUciSettings());
		return JSON.stringify(base) !== JSON.stringify(this._draft);
	},

	validateSettingsDraft: function() {
		var draft = this.ensureDraft();
		var errors = {};
		Object.keys(SETTING_FIELDS).forEach(function(key) {
			var spec = SETTING_FIELDS[key];
			var raw = String(draft[key] == null ? '' : draft[key]).trim();
			var v = parseLooseInt(raw);
			if (raw === '' || Number.isNaN(v))
				errors[key] = '请输入 ' + spec.min + '–' + spec.max + ' 的整数';
			else if (v < spec.min || v > spec.max)
				errors[key] = '取值范围 ' + spec.min + '–' + spec.max;
		});
		return errors;
	},

	settingsFromDraft: function() {
		var draft = this.ensureDraft();
		return {
			enabled: !!draft.enabled,
			quic_decrypt: !!draft.quic_decrypt,
			log_dns: !!draft.log_dns,
			log_l4: !!draft.log_l4,
			persist: !!draft.persist,
			quic_budget_pps: parseLooseInt(draft.quic_budget_pps),
			dedup_window_sec: parseLooseInt(draft.dedup_window_sec),
			max_records: parseLooseInt(draft.max_records),
			persist_interval_sec: parseLooseInt(draft.persist_interval_sec),
			syslog_enable: !!draft.syslog_enable,
			syslog_json: !!draft.syslog_json,
			webhook_enable: !!draft.webhook_enable,
			alert_min_severity: String(draft.alert_min_severity || 'warn'),
			alert_silence_sec: parseLooseInt(draft.alert_silence_sec),
			export_max_lines: parseLooseInt(draft.export_max_lines),
			syslog_port: parseLooseInt(draft.syslog_port),
			device_id: String(draft.device_id || ''),
			site_id: String(draft.site_id || ''),
			syslog_host: String(draft.syslog_host || ''),
			webhook_url: String(draft.webhook_url || ''),
			webhook_token: String(draft.webhook_token || '')
		};
	},

	load: function() {
		if (!document.getElementById('zaudit-css')) {
			var link = document.createElement('link');
			link.id = 'zaudit-css';
			link.rel = 'stylesheet';
			link.href = L.resource('zte-audit/zte-audit.css') + '?v=1.0.0-r10';
			document.head.appendChild(link);
		}
		if (!document.getElementById('zaudit-console-css')) {
			var clink = document.createElement('link');
			clink.id = 'zaudit-console-css';
			clink.rel = 'stylesheet';
			clink.href = L.resource('zte-audit/console.css') + '?v=1.0.0-r2';
			document.head.appendChild(clink);
		}
		return Promise.all([
			L.resolveDefault(uci.load('zte_audit'), null),
			L.resolveDefault(callAuditStatus(), { running: 0, enabled: 0 }),
			L.resolveDefault(fs.read_direct('/tmp/run/sqm-npu-apps.json', 'json'), null)
		]).then(L.bind(function(res) {
			var st = res[1] || { running: 0, enabled: 0 };
			this.appMap = this.parseSqmApps(res[2]);
			if (!st.running)
				return emptyData(st);
			/* Only pull the payloads the initial module really needs. */
			return this.fetchLive(st);
		}, this));
	},

	fetchLive: function(statusOverride) {
		var self = this;
		var statusPromise = statusOverride ? Promise.resolve(statusOverride) :
			L.resolveDefault(callAuditStatus(), { running: 0, enabled: 0 });
		return statusPromise.then(L.bind(function(st) {
			st = st || { running: 0, enabled: 0 };
			var data = emptyData(st);
			if (!st.running)
				return data;
			if (this.lastData) {
				data.list = this.lastData.list || data.list;
				data.clients = this.lastData.clients || data.clients;
				data.domains = this.lastData.domains || data.domains;
				data.rules = this.lastData.rules || data.rules;
				data.logs = this.lastData.logs || data.logs;
				data.summary = this.lastData.summary || data.summary;
				data.report = this.lastData.report || data.report;
				data.reports = this.lastData.reports || data.reports;
				data.admission = this.lastData.admission || data.admission;
				data.inventory = this.lastData.inventory || data.inventory;
			}
			var need = this.consoleNeeds();
			var jobs = {};
			var keys = [];

			var push = function(key, promise) {
				jobs[key] = promise;
				keys.push(key);
			};

			if (need.summary)
				push('summary', L.resolveDefault(callAuditSummary(this.overviewWindow), null));
			if (need.rules)
				push('rules', L.resolveDefault(callAuditRules(), null));
			if (need.logs)
				push('logs', L.resolveDefault(callAuditLogs(64,
					this.logScope === 'all' ? '' : this.logScope), null));
			if (need.inventory)
				push('inventory', L.resolveDefault(callAuditInventory(), null));
			if (need.admission)
				push('admission', L.resolveDefault(callAuditAdmission(), null));
			if (need.list)
				push('list', callAuditList(this.pageSize, (this.page - 1) * this.pageSize,
					this.filterMac, this.filterProto, this.filterAction, this.filterQuery,
					self.listSince(), 0, this.filterSort));
			if (need.clients)
				push('clients', L.resolveDefault(callAuditClients(), null));
			if (need.domains)
				push('domains', L.resolveDefault(callAuditDomains(), null));

			var extras = [];

			if (need.report) {
				extras.push(this.fetchReport(this.reportDim, this.reportWindow)
					.then(function(rep) { data.report = rep; }));
			}
			if (need.rankReport) {
				var dim = this.rankDim;

				extras.push(this.fetchReport(dim, this.overviewWindow)
					.then(function(rep) {
						data.reports = data.reports || {};
						data.reports[dim] = rep;
					}).catch(function() { /* keep the previous snapshot */ }));
			}

			return Promise.all(keys.map(function(k) { return jobs[k]; })
				.concat(extras)).then(function(res) {
				var m = {};

				keys.forEach(function(k, i) { m[k] = res[i]; });
				if (m.list) data.list = m.list;
				if (m.clients) data.clients = m.clients;
				if (m.domains) data.domains = m.domains;
				if (m.summary) data.summary = m.summary;
				if (m.rules) data.rules = m.rules;
				if (m.logs) data.logs = m.logs;
				if (m.inventory) data.inventory = m.inventory;
				if (m.admission) data.admission = m.admission;
				return data;
			});
		}, this));
	},

	/*
	 * The console only pulls the RPC payloads the visible module really
	 * needs. The detail workbench keeps its historical behaviour.
	 */
	consoleNeeds: function() {
		var need = {
			summary: false, rules: false, logs: false, inventory: false,
			admission: false, list: false, clients: false, domains: false,
			report: false, rankReport: false
		};
		var m = this.consoleModule;

		if (m === 'workspace') {
			switch (this.activeTab) {
			case 'clients':
				need.clients = true;
				need.list = true;
				break;
			case 'domains':
				need.domains = true;
				need.list = true;
				break;
			case 'report':
				need.report = true;
				need.list = true;
				break;
			case 'admission':
				need.admission = true;
				need.list = true;
				break;
			case 'rules':
				need.rules = true;
				need.logs = true;
				need.list = true;
				break;
			case 'settings':
				break;
			default:
				need.list = true;
				need.clients = true;
				need.domains = true;
				break;
			}
			return need;
		}

		switch (m) {
		case 'dashboard':
			need.summary = true;
			need.rules = true;
			break;
		case 'traffic':
			need.summary = true;
			need.list = true;
			break;
		case 'ranking':
			if (this.rankDim === 'client')
				need.clients = true;
			else if (this.rankDim === 'domain')
				need.domains = true;
			else
				need.rankReport = true;
			break;
		case 'events':
			need.rules = true;
			need.list = true;
			need.admission = true;
			break;
		case 'policy':
			need.rules = true;
			need.logs = true;
			break;
		case 'device':
			need.inventory = true;
			break;
		}
		return need;
	},

	fetchReport: function(dim, windowSec) {
		var self = this;
		var key = String(dim || 'proto') + ':' + Number(windowSec || 0);
		var cached = this._reportCache && this._reportCache[key];

		if (cached && Date.now() - cached.ts < 15000)
			return Promise.resolve(cached.report);
		if (!this._reportPending)
			this._reportPending = {};
		if (this._reportPending[key])
			return this._reportPending[key];
		var pending = callAuditReport(windowSec, dim, 48)
			.then(function(rep) {
				if (!rep || !rep.dimension)
					throw new Error('报表返回为空');
				if (!self._reportCache)
					self._reportCache = {};
				self._reportCache[key] = { ts: Date.now(), report: rep };
				return rep;
			})
			.catch(function(err) {
				if (self.lastData && self.lastData.report &&
				    (self.lastData.report.dimension !== dim ||
				     Number(self.lastData.report.window_sec || 0) !== Number(windowSec || 0)))
					self.lastData.report = null;
				throw err;
			})
			.then(function(rep) {
				delete self._reportPending[key];
				return rep;
			}, function(err) {
				delete self._reportPending[key];
				throw err;
			});
		this._reportPending[key] = pending;
		return pending;
	},

	exportText: function(kind, name) {
		var self = this;
		if (this._exporting)
			return Promise.resolve();
		var win = this.filterWindow;
		var since = Number(win) > 0 ?
			Math.max(0, Math.floor(Date.now() / 1000) - Number(win)) : 0;
		this.setExportUi(kind);
		return callAuditExport('jsonl', kind, 0, since, 0).then(function(res) {
			if (!res || !res.text)
				throw new Error('导出返回为空');
			downloadTextFile(name, res.text, res.content_type || 'application/x-ndjson');
			ui.addTimeLimitedNotification(null, E('p', '已导出 ' + fmtNum(res.lines) + ' 行' +
				(res.truncated ? '（已按上限截断）' : '') + ' → ' + name), 3500, 'notice');
		}).catch(function(err) {
			ui.addNotification(null, E('p', '导出失败: ' +
				((err && err.message) ? err.message : String(err))), 'danger');
		}).then(function() {
			self.setExportUi(null);
		});
	},

	exportMetrics: function() {
		var self = this;
		if (this._exporting)
			return Promise.resolve();
		this.setExportUi('metrics');
		return callAuditMetrics().then(function(res) {
			if (!res || !res.text)
				throw new Error('指标返回为空');
			downloadTextFile('zte-audit-metrics.txt', res.text,
				res.content_type || 'text/plain;charset=utf-8');
			ui.addTimeLimitedNotification(null, E('p', 'Prometheus 指标已导出。'), 3000, 'notice');
		}).catch(function(err) {
			ui.addNotification(null, E('p', '指标导出失败: ' +
				((err && err.message) ? err.message : String(err))), 'danger');
		}).then(function() {
			self.setExportUi(null);
		});
	},

	setExportUi: function(kind) {
		this._exporting = kind || null;
		if (!this.rootEl)
			return;
		var nodes = this.rootEl.querySelectorAll('[data-export-kind]');
		for (var i = 0; i < nodes.length; i++) {
			var btn = nodes[i];
			var bkind = btn.getAttribute('data-export-kind');
			var lbl = btn.querySelector('[data-role="btn-label"]');
			if (!btn.getAttribute('data-base-label'))
				btn.setAttribute('data-base-label', lbl ? lbl.textContent : btn.textContent.trim());
			var base = btn.getAttribute('data-base-label');
			var busy = !!(kind && bkind === kind);
			btn.disabled = !!kind;
			btn.classList.toggle('is-busy', busy);
			btn.setAttribute('aria-busy', busy ? 'true' : 'false');
			if (lbl)
				lbl.textContent = busy ? '导出中…' : base;
			else
				btn.textContent = busy ? '导出中…' : base;
		}
	},

	setLoadingUi: function(loading) {
		if (this.rootEl) {
			this.rootEl.classList.toggle('is-loading', !!loading);
			this.rootEl.setAttribute('aria-busy', loading ? 'true' : 'false');
		}
		var btn = this.rootEl && this.rootEl.querySelector('[data-role="refresh-btn"]');
		if (!btn)
			return;
		btn.disabled = !!loading;
		btn.setAttribute('aria-busy', loading ? 'true' : 'false');
		var lbl = btn.querySelector('[data-role="btn-label"]');
		if (lbl)
			lbl.textContent = loading ? '刷新中…' : '刷新';
	},

	updateClock: function() {
		if (!this.rootEl)
			return;
		var el = this.rootEl.querySelector('[data-role="updated"]');
		if (!el)
			return;
		var now = Math.floor(Date.now() / 1000);
		el.textContent = fmtClock(now, true);
		var last = this.lastUpdated ? fmtTime(Math.floor(this.lastUpdated / 1000)) : '-';
		el.setAttribute('datetime', new Date(now * 1000).toISOString());
		el.setAttribute('title', '当前时间 · 上次刷新 ' + last +
			(this.autoRefresh ? ' · 每 5 秒自动刷新' : ' · 自动刷新已暂停'));
	},

	startClock: function() {
		if (clockTimer)
			window.clearInterval(clockTimer);
		clockTimer = window.setInterval(function() {
			var v = activeAuditView;
			if (!v || !v.rootEl || !document.body.contains(v.rootEl)) {
				window.clearInterval(clockTimer);
				clockTimer = null;
				return;
			}
			if (!document.hidden)
				v.updateClock();
		}, 1000);
		this.updateClock();
	},

	setRankDim: function(dim) {
		if (!dim || dim === this.rankDim)
			return;
		this.rankDim = dim;
		this.rankShown = 60;
		this.refreshView(true);
	},

	setRankShown: function(limit) {
		this.rankShown = Math.max(20, Number(limit) || 60);
		this.refreshDomOnly();
	},

	setTrendMode: function(mode) {
		mode = mode === 'bar' ? 'bar' : 'area';
		if (mode === this.trendMode)
			return;
		this.trendMode = mode;
		writePref(PREF_TREND_MODE, mode);
		this.refreshDomOnly();
	},

	setAutoRefresh: function(enabled) {
		this.autoRefresh = !!enabled;
		writePref(PREF_AUTO_REFRESH, this.autoRefresh ? '1' : '0');
		this.updateClock();
		if (this.autoRefresh)
			this.refreshView(true);
	},

	onVisibilityResume: function() {
		if (!this.rootEl || document.hidden || !this.autoRefresh || this._saving || this._loading)
			return;
		if (hasOpenAuditModal())
			return;
		if (Date.now() - (this.lastUpdated || 0) < 4500)
			return;
		var ae = document.activeElement;
		if (ae && (/^(INPUT|SELECT|TEXTAREA)$/.test(ae.tagName) || ae.isContentEditable))
			return;
		this.refreshView(false);
	},

	waitAuditState: function(wantEnabled, triesLeft) {
		var self = this;
		var isUp = function(st) {
			return !!(st && st.running && st.enabled);
		};
		var probe = Promise.resolve(callAuditStatus()).catch(function() {
			return { running: 0, enabled: 0 };
		});
		return probe.then(function(st) {
			if (isUp(st) === wantEnabled || triesLeft <= 0)
				return isUp(st) === wantEnabled;
			return new Promise(function(resolve) {
				window.setTimeout(resolve, 200);
			}).then(function() {
				return self.waitAuditState(wantEnabled, triesLeft - 1);
			});
		});
	},

	saveSettings: function(settings) {
		var self = this;
		var sid = resolveAuditSection(true);
		var qpps = clampInt(settings.quic_budget_pps, 100, 20000, 2000);
		var dedup = clampInt(settings.dedup_window_sec, 0, 120, 10);
		var maxr = clampInt(settings.max_records, 128, 4096, 2048);
		var pinter = clampInt(settings.persist_interval_sec, 60, 86400, 300);
		var alSilence = clampInt(settings.alert_silence_sec, 30, 3600, 300);
		var expLines = clampInt(settings.export_max_lines, 1, 512, 256);
		var sysPort = clampInt(settings.syslog_port, 1, 65535, 514);
		var sev = String(settings.alert_min_severity || 'warn');
		if (ALERT_SEVERITIES.map(function(o) { return o[0]; }).indexOf(sev) < 0)
			sev = 'warn';
		var txt = function(v, max) { return String(v == null ? '' : v).trim().slice(0, max); };
		var wantEn = !!settings.enabled;
		if (settings.syslog_enable && !txt(settings.syslog_host, 63)) {
			ui.addNotification(null, E('p', '开启 Syslog 外发前请填写 Syslog 服务器地址。'), 'danger');
			return Promise.resolve();
		}
		if (settings.syslog_enable && !isNumericHost(txt(settings.syslog_host, 63))) {
			ui.addNotification(null, E('p', 'Syslog 服务器地址需为数字 IPv4 或 IPv6 地址（IPv6 不要加方括号）。'), 'danger');
			return Promise.resolve();
		}
		if (settings.webhook_enable && !isValidWebhookUrl(txt(settings.webhook_url, 191))) {
			ui.addNotification(null, E('p',
				'Webhook URL 需为 http://IPv4 或 http://[IPv6] 数字地址，可带 1–65535 端口与路径。'), 'danger');
			return Promise.resolve();
		}

		if (this._saving)
			return Promise.resolve();
		this._saving = true;
		this.refreshDomOnly();

		uci.set('zte_audit', sid, 'enabled', wantEn ? '1' : '0');
		uci.set('zte_audit', sid, 'quic_decrypt', settings.quic_decrypt ? '1' : '0');
		uci.set('zte_audit', sid, 'log_dns', settings.log_dns ? '1' : '0');
		uci.set('zte_audit', sid, 'log_l4', settings.log_l4 ? '1' : '0');
		uci.set('zte_audit', sid, 'persist', settings.persist ? '1' : '0');
		uci.set('zte_audit', sid, 'quic_budget_pps', String(qpps));
		uci.set('zte_audit', sid, 'dedup_window_sec', String(dedup));
		uci.set('zte_audit', sid, 'max_records', String(maxr));
		uci.set('zte_audit', sid, 'persist_interval_sec', String(pinter));
		uci.set('zte_audit', sid, 'syslog_enable', settings.syslog_enable ? '1' : '0');
		uci.set('zte_audit', sid, 'syslog_json', settings.syslog_json ? '1' : '0');
		uci.set('zte_audit', sid, 'webhook_enable', settings.webhook_enable ? '1' : '0');
		uci.set('zte_audit', sid, 'alert_min_severity', sev);
		uci.set('zte_audit', sid, 'alert_silence_sec', String(alSilence));
		uci.set('zte_audit', sid, 'export_max_lines', String(expLines));
		uci.set('zte_audit', sid, 'syslog_port', String(sysPort));
		uci.set('zte_audit', sid, 'device_id', txt(settings.device_id, 47));
		uci.set('zte_audit', sid, 'site_id', txt(settings.site_id, 47));
		uci.set('zte_audit', sid, 'syslog_host', txt(settings.syslog_host, 63));
		uci.set('zte_audit', sid, 'webhook_url', txt(settings.webhook_url, 191));
		uci.set('zte_audit', sid, 'webhook_token', txt(settings.webhook_token, 63));

		return uci.save()
			.then(function() {
				/* Direct commit avoids uci.apply() 90s rollback race (Issues #14/#40) */
				return callUciCommit('zte_audit');
			})
			.then(function() {
				uci.unload('zte_audit');
				return uci.load('zte_audit');
			})
			.then(function() {
				return fs.exec('/etc/init.d/zte-audit', [ 'reload' ]);
			})
			.then(function(res) {
				if (res && typeof res.code === 'number' && res.code !== 0) {
					var msg = (res.stderr && res.stderr.trim()) || ('reload 退出码 ' + res.code);
					throw new Error(msg);
				}
				return self.waitAuditState(wantEn, 30);
			})
			.then(function(reached) {
				self._saving = false;
				self._draft = self.settingsToDraft(self.readUciSettings());
				if (!reached) {
					ui.addNotification(null, E('p',
						wantEn ? '配置已保存，但审计守护进程尚未就绪；请稍后刷新或检查运行日志。'
						      : '配置已保存，但审计守护进程未在预期时间内停止；请检查运行日志。'),
						'warning');
				} else {
					ui.addTimeLimitedNotification(null, E('p', 'NPU 行为审计配置已生效。'), 3000, 'notice');
				}
				self._reportCache = null;
				return self.refreshView(true);
			})
			.catch(function(err) {
				self._saving = false;
				uci.unload('zte_audit');
				return L.resolveDefault(uci.load('zte_audit'), null).then(function() {
					var msg = (err && err.message) ? err.message : String(err);
					ui.addNotification(null, E('p', '保存配置失败: ' + msg), 'danger');
					self.refreshDomOnly();
				});
			});
	},

	resetDraftFromUci: function() {
		this._draft = this.settingsToDraft(this.readUciSettings());
	},

	ensureRulesDraft: function() {
		if (this._rulesDraft)
			return this._rulesDraft;
		var secs = uci.sections('zte_audit', 'rule') || [];
		this._rulesDraft = secs.map(function(sec) {
			return {
				_key: sec['.name'],
				id: sec['.name'],
				name: sec.name || sec['.name'] || '',
				enabled: sec.enabled !== '0',
				field: sec.field || 'host',
				match: sec.match || 'contains',
				value: sec.value || '',
				severity: sec.severity || 'warn',
				whitelist: sec.whitelist === '1',
				time_window: sec.time_window || '',
				_new: false
			};
		});
		this._rulesRemoved = [];
		return this._rulesDraft;
	},

	rulesDirty: function() {
		if (!this._rulesDraft)
			return false;
		if (this._rulesRemoved.length)
			return true;
		var saved = (uci.sections('zte_audit', 'rule') || []).map(function(sec) {
			return {
				id: sec['.name'],
				name: sec.name || sec['.name'] || '',
				enabled: sec.enabled !== '0',
				field: sec.field || 'host',
				match: sec.match || 'contains',
				value: sec.value || '',
				severity: sec.severity || 'warn',
				whitelist: sec.whitelist === '1',
				time_window: sec.time_window || ''
			};
		});
		var cur = this._rulesDraft.map(function(r) {
			return {
				id: r.id || null,
				name: r.name || '',
				enabled: !!r.enabled,
				field: r.field || 'host',
				match: r.match || 'contains',
				value: r.value || '',
				severity: r.severity || 'warn',
				whitelist: !!r.whitelist,
				time_window: r.time_window || ''
			};
		});
		return JSON.stringify(saved) !== JSON.stringify(cur);
	},

	addRule: function() {
		var list = this.ensureRulesDraft();
		if (list.length >= MAX_RULES) {
			ui.addTimeLimitedNotification(null, E('p', '规则数量已达上限 ' + MAX_RULES + ' 条。'), 2500, 'notice');
			return;
		}
		list.push({
			_key: 'new_' + (++this._newRuleSeq),
			id: null,
			name: '新规则',
			enabled: true,
			field: 'host',
			match: 'contains',
			value: '',
			severity: 'warn',
			whitelist: false,
			time_window: '',
			_new: true
		});
		this.refreshDomOnly();
	},

	removeRule: function(idx) {
		var list = this.ensureRulesDraft();
		var r = list[idx];
		if (!r)
			return;
		if (r.id)
			this._rulesRemoved.push(r.id);
		list.splice(idx, 1);
		this.refreshDomOnly();
	},

	saveRules: function() {
		var self = this;
		var list = this.ensureRulesDraft();
		var bad = [];
		list.forEach(function(r, idx) {
			var errs = validateRuleEntry(r);
			if (Object.keys(errs).length)
				bad.push({ idx: idx, name: r.name || ('#' + (idx + 1)), errs: errs });
		});
		if (bad.length) {
			ui.addNotification(null, E('p', '规则校验失败：' + bad.map(function(b) {
				return b.name + '（' + Object.keys(b.errs).map(function(k) { return b.errs[k]; }).join('；') + '）';
			}).join('，')), 'danger');
			this.refreshDomOnly();
			return;
		}
		if (this._saving)
			return;
		this._saving = true;
		this.refreshDomOnly();

		this._rulesRemoved.forEach(function(id) {
			uci.remove('zte_audit', id);
		});
		list.forEach(function(r, idx) {
			var sid = r.id;
			if (!sid) {
				var seq = 0;
				do {
					sid = 'rule_' + Date.now().toString(36) + '_' + idx + (seq ? '_' + seq : '');
					seq++;
				} while (uci.get('zte_audit', sid));
				uci.add('zte_audit', 'rule', sid);
			}
			var value = String(r.value || '').trim();
			if (r.field === 'proto') {
				var up = value.toUpperCase();
				value = up === 'QUICV2' ? 'QUICv2' : up;
			} else if (r.field === 'action' || r.field === 'l4') {
				value = value.toUpperCase();
			}
			uci.set('zte_audit', sid, 'name', String(r.name || '').trim());
			uci.set('zte_audit', sid, 'enabled', r.enabled ? '1' : '0');
			uci.set('zte_audit', sid, 'field', r.field);
			var matchVal = r.match || 'contains';
			if (r.field === 'port')
				matchVal = value.indexOf('-') >= 0 ? 'range' : 'exact';
			else if (r.field === 'ip' && value.indexOf('/') >= 0)
				matchVal = 'cidr';
			uci.set('zte_audit', sid, 'match', matchVal);
			uci.set('zte_audit', sid, 'value', value);
			uci.set('zte_audit', sid, 'severity', r.severity || 'warn');
			uci.set('zte_audit', sid, 'whitelist', r.whitelist ? '1' : '0');
			uci.set('zte_audit', sid, 'time_window', String(r.time_window || '').trim());
		});

		return uci.save()
			.then(function() {
				return callUciCommit('zte_audit');
			})
			.then(function() {
				uci.unload('zte_audit');
				return uci.load('zte_audit');
			})
			.then(function() {
				return fs.exec('/etc/init.d/zte-audit', [ 'reload' ]);
			})
			.then(function(res) {
				if (res && typeof res.code === 'number' && res.code !== 0)
					throw new Error((res.stderr && res.stderr.trim()) || ('reload 退出码 ' + res.code));
				self._saving = false;
				self._rulesDraft = null;
				self._rulesRemoved = [];
				self._reportCache = null;
				ui.addTimeLimitedNotification(null, E('p', '审计规则已保存并下发。'), 3000, 'notice');
				return self.refreshView(true);
			})
			.catch(function(err) {
				self._saving = false;
				uci.unload('zte_audit');
				return L.resolveDefault(uci.load('zte_audit'), null).then(function() {
					ui.addNotification(null, E('p', '保存规则失败: ' + ((err && err.message) ? err.message : String(err))), 'danger');
					self.refreshDomOnly();
				});
			});
	},

	buildCsvLines: function(recs) {
		var self = this;
		var lines = [ 'Time,Hits,ClientName,MAC,LAN_IP,LAN_Port,Proto,Action,AppOrCategory,Host,Extra,Peer_IP,Peer_Port,Flags' ];
		recs.forEach(function(r) {
			var flags = [];
			if (r.ech) flags.push('ECH');
			if (r.quic_v2) flags.push('QUICv2');
			if (r.pq_2pkt) flags.push('PQ-2PKT');
			if (r.hw_hash) flags.push('NPU-HASH');
			if (r.local_dns) flags.push('LOCAL-DNS');
			var esc = function(s) {
				var v = String(s == null ? '' : s);
				if (/^[\t\r\n=+\-@]|^\s+[=+\-@]/.test(v))
					v = '\'' + v;
				return '"' + v.replace(/"/g, '""') + '"';
			};
			lines.push([
				esc(fmtTime(r.ts)),
				r.hits || 1,
				esc(r.hostname || ''),
				esc(r.mac && r.mac !== '-' ? r.mac : ''),
				esc(r.lan_ip || ''),
				r.lan_port || 0,
				esc(r.proto || ''),
				esc(r.action || ''),
				esc(self.lookupAppBadge(r.app_id, r.cat_id)),
				esc(r.host || ''),
				esc(r.extra || ''),
				esc(r.peer_ip || ''),
				r.peer_port || 0,
				esc(flags.join('|'))
			].join(','));
		});
		return lines;
	},

	downloadCsv: function(recs) {
		var blob = new Blob([ '\ufeff' + this.buildCsvLines(recs).join('\r\n') ], { type: 'text/csv;charset=utf-8' });
		var objUrl = URL.createObjectURL(blob);
		var a = document.createElement('a');
		a.href = objUrl;
		a.download = 'zte-npu-audit-' + Math.floor(Date.now() / 1000) + '.csv';
		document.body.appendChild(a);
		a.click();
		document.body.removeChild(a);
		window.setTimeout(function() { URL.revokeObjectURL(objUrl); }, 1000);
	},

	exportCsv: function(btn) {
		var self = this;
		if (this._exporting)
			return;
		var current = (this.lastData && this.lastData.list && this.lastData.list.records) || [];
		if (!current.length && !(this.lastData && this.lastData.list && this.lastData.list.total_matched)) {
			ui.addTimeLimitedNotification(null, E('p', '当前无审计记录可导出。'), 2500, 'notice');
			return;
		}
		this._exporting = true;
		var originalText = btn ? btn.textContent : '';
		if (btn) {
			btn.disabled = true;
			btn.textContent = '导出中…';
		}
		var restore = function() {
			self._exporting = false;
			if (btn) {
				btn.disabled = false;
				btn.textContent = originalText;
			}
		};
		var all = [], limit = 200, cap = 4096;
		var snapMac = self.filterMac, snapProto = self.filterProto;
		var snapAction = self.filterAction, snapQuery = self.filterQuery;
		var snapSince = self.listSince(), snapSort = self.filterSort;

		var next = function(offset) {
			return callAuditList(limit, offset, snapMac, snapProto, snapAction, snapQuery, snapSince, 0, snapSort)
				.then(function(res) {
					var recs = (res && res.records) || [];
					var total = (res && res.total_matched) || 0;
					all = all.concat(recs);
					offset += recs.length;
					if (!recs.length || recs.length < limit || offset >= total || all.length >= cap)
						return all;
					return next(offset);
				})
				.catch(function() {
					return all.length ? all : current;
				});
		};
		next(0).then(function(recs) {
			if (!recs.length) {
				ui.addTimeLimitedNotification(null, E('p', '没有可导出的审计记录。'), 2500, 'notice');
				return;
			}
			self.downloadCsv(recs);
			if (recs.length >= cap)
				ui.addTimeLimitedNotification(null, E('p', '已导出前 ' + recs.length + ' 条匹配记录（单次上限 ' + cap + ' 条）。'), 3500, 'notice');
			else
				ui.addTimeLimitedNotification(null, E('p', '已导出 ' + recs.length + ' 条审计记录。'), 2500, 'notice');
		}).then(restore, restore);
	},

	openRecordDetail: function(r) {
		var self = this;
		var flags = [];
		if (r.ech) flags.push('ECH');
		if (r.quic_v2) flags.push('QUICv2');
		if (r.pq_2pkt) flags.push('PQ-2PKT');
		if (r.hw_hash) flags.push('NPU-HASH');
		if (r.local_dns) flags.push('LOCAL-DNS');
		var appName = (Number(r.app_id) > 0 && this.appMap && this.appMap[Number(r.app_id)]) ?
			String(this.appMap[Number(r.app_id)]) : '';
		var catName = (Number(r.cat_id) > 0 && SQM_CAT_NAMES[Number(r.cat_id)]) ?
			SQM_CAT_NAMES[Number(r.cat_id)] : '';
		var appText = [ appName, catName ].filter(function(s) { return !!s; }).join(' · ') || '-';
		var auxText = auxLabel(r.proto, r.aux);
		var rows = [
			[ '最近时间', fmtTime(r.ts) + (r.first_ts && r.first_ts !== r.ts ? '（首次 ' + fmtTime(r.first_ts) + '）' : '') ],
			[ '聚合次数', '×' + fmtNum(r.hits || 1) ],
			[ '局域网终端', (r.hostname ? r.hostname + ' · ' : '') + (r.lan_ip || '-') ],
			[ '终端 MAC', r.mac || '-' ],
			[ '本地端口', r.lan_port || 0 ],
			[ '协议 / 动作', (r.proto || '-') + ' / ' + (r.action || '-') + (r.l4 ? ' / ' + r.l4 : '') ],
			[ '扩展解码', auxText || '-', true ],
			[ '应用 / 分类', appText, true ],
			[ '访问目标', (r.host || '-') + (r.extra ? '  (' + r.extra + ')' : ''), true ],
			[ '远端地址', (r.peer_ip || '-') + ':' + (r.peer_port || 0), true ],
			[ '特征标记', flags.length ? flags.join(' · ') : '-', true ]
		];
		ui.showModal('审计记录详情', [
			E('div', { 'class': 'zaudit-detail-grid' }, rows.map(function(item) {
				return E('div', { 'class': 'zaudit-detail-item' }, [
					E('span', { 'class': 'zaudit-detail-label' }, item[0]),
					E('span', { 'class': 'zaudit-detail-val' + (item[2] ? ' is-mono' : '') }, item[1])
				]);
			})),
			E('div', { 'class': 'button-row', 'style': 'margin-top:14px; display:flex; gap:8px; flex-wrap:wrap;' }, [
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action',
					click: function() {
						copyToClipboard(JSON.stringify(r, null, 2)).then(function() {
							ui.addTimeLimitedNotification(null, E('p', '已复制记录 JSON'), 1800, 'notice');
						}).catch(function() {
							ui.addNotification(null, E('p', '复制失败，请手动选择文本'), 'danger');
						});
					}
				}, '复制 JSON'),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-neutral',
					click: ui.hideModal
				}, '关闭')
			])
		], 'cbi-modal');
	},

	listSince: function() {
		return this.filterWindow > 0 ?
			Math.max(0, Math.floor(Date.now() / 1000) - Number(this.filterWindow)) : 0;
	},

	applyFilter: function(patch) {
		if (patch.mac !== undefined) this.filterMac = patch.mac;
		if (patch.proto !== undefined) this.filterProto = patch.proto;
		if (patch.action !== undefined) this.filterAction = patch.action;
		if (patch.q !== undefined) this.filterQuery = patch.q;
		if (patch.window !== undefined) this.filterWindow = patch.window;
		if (patch.sort !== undefined) this.filterSort = patch.sort;
		this.page = 1;
		this.refreshView(true);
	},

	switchTab: function(tab) {
		if (this.activeTab === tab && this.consoleModule === 'workspace')
			return;
		var hadTabFocus = !!(document.activeElement &&
			document.activeElement.getAttribute &&
			document.activeElement.getAttribute('role') === 'tab');
		this.consoleModule = 'workspace';
		this.activeTab = tab;
		if (tab === 'rules')
			this.ensureRulesDraft();
		this.refreshDomOnly();
		if (hadTabFocus && this.rootEl) {
			var nt = this.rootEl.querySelector('#zaudit-tab-' + tab);
			if (nt)
				nt.focus();
		}
		this.refreshView(true);
	},

	setPage: function(page) {
		page = Math.max(1, Math.round(Number(page) || 1));
		if (page === this.page)
			return;
		this.page = page;
		this.refreshView(true);
	},

	computeAlerts: function(data) {
		var st = data.status || {};
		var sid = resolveAuditSection(false);
		var uciEnabled = uci.get('zte_audit', sid, 'enabled') === '1';
		var alerts = [];
		if (this._lastError) {
			alerts.push({
				level: 'error',
				title: '数据刷新失败',
				detail: String(this._lastError),
				actionLabel: '重试',
				action: L.bind(function() { this.refreshView(true); }, this)
			});
		}
		if (uciEnabled && !st.running) {
			alerts.push({
				level: 'warn',
				title: '配置已启用但审计守护进程未运行',
				detail: 'UCI 已开启审计，但 zte.audit 服务当前不可达；请点击右上角启用/停用按钮重新应用，或查看运行日志。',
				actionLabel: '查看日志',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (!st.running)
			return alerts;
		if (!st.selftest_ok) {
			alerts.push({
				level: 'warn',
				title: 'QUIC RFC 9001 / 9369 双自检未就绪',
				detail: 'ARMv8-CE QUIC Initial 解密自检未通过，QUIC SNI 识别可能回退为 L4 记录。'
			});
		}
		if (Number(st.dropped_ring || 0) > 0) {
			alerts.push({
				level: 'warn',
				title: '内核审计环出现溢出丢弃',
				detail: '已丢弃 ' + fmtNum(st.dropped_ring) + ' 条记录，可适当提高记录上限或缩短聚合时间窗。'
			});
		}
		if (Number(st.quic_budget_skips || 0) > 0) {
			alerts.push({
				level: 'info',
				title: 'QUIC 解密达到速率预算',
				detail: '累计跳过 ' + fmtNum(st.quic_budget_skips) + ' 次 QUIC 首包解密，当前预算 ' + fmtNum(st.quic_budget_pps) + ' pps。'
			});
		}
		if (Number(st.drain_errors || 0) > 0) {
			alerts.push({
				level: 'error',
				title: '内核审计读取发生错误',
				detail: '累计 ' + fmtNum(st.drain_errors) + ' 次 ioctl 读取失败，详情见运行日志。',
				actionLabel: '查看日志',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (Number(st.persist_errors || 0) > 0) {
			alerts.push({
				level: 'error',
				title: '持久化快照写入失败',
				detail: '累计失败 ' + fmtNum(st.persist_errors) + ' 次，请检查 /etc/zte-audit 存储空间与权限。',
				actionLabel: '查看日志',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (Number(st.rule_alerts || 0) > 0) {
			alerts.push({
				level: 'warn',
				title: '审计规则已命中',
				detail: '规则累计命中 ' + fmtNum(st.rule_alerts) + ' 次，可前往规则与告警查看命中详情。',
				actionLabel: '查看规则',
				action: L.bind(function() { this.switchTab('rules'); }, this)
			});
		}
		if (Number(st.sqm_block_hits || 0) > 0) {
			alerts.push({
				level: 'info',
				title: '存在 SQM 策略阻断事件',
				detail: '累计 ' + fmtNum(st.sqm_block_hits) + ' 次 SQM 阻断命中，可在实时行为流中按动作筛选。',
			actionLabel: '筛选阻断',
			action: L.bind(function() { this.drillAction('SQM_BLOCK'); }, this)
			});
		}
		return alerts;
	},

	renderStreamTab: function(data) {
		var self = this;
		var recs = (data.list && data.list.records) || [];
		var total = Number((data.list && data.list.total_matched) || 0);
		var clients = (data.clients && data.clients.clients) || [];
		var running = !!(data.status && data.status.running && data.status.enabled);
		var maxPage = Math.max(1, Math.ceil(total / this.pageSize));
		if (this.page > maxPage && total > 0)
			this.page = maxPage;
		var offset = (this.page - 1) * this.pageSize;

		var macSelect = E('select', {
			'aria-label': '按终端筛选',
			change: function(ev) {
				self.applyFilter({ mac: ev.target.value });
			}
		}, [ E('option', { value: '' }, '全部终端 (' + clients.length + ')') ].concat(
			clients.map(function(c) {
				var label = (c.hostname ? c.hostname + ' (' + c.last_ip + ')' : c.last_ip + ' [' + c.mac + ']');
				return E('option', {
					value: c.mac,
					selected: self.filterMac === c.mac ? 'selected' : null
				}, label);
			})
		));

		var protoSelect = E('select', {
			'aria-label': '按协议筛选',
			change: function(ev) {
				self.applyFilter({ proto: ev.target.value });
			}
		}, [
			[ '', '全部协议' ],
			[ 'QUIC', 'QUIC v1/v2 (HTTP/3)' ],
			[ 'TLS', 'TLS 1.2/1.3 (HTTPS)' ],
			[ 'HTTP', 'HTTP 明文' ],
			[ 'DNS', 'DNS 域名查询' ],
			[ 'L4', '其他 L4 连接' ]
		].map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterProto === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var actSelect = E('select', {
			'aria-label': '按动作筛选',
			change: function(ev) {
				self.applyFilter({ action: ev.target.value });
			}
		}, [
			[ '', '全部动作' ],
			[ 'ALLOW', '已放行 (NPU 卸载)' ],
			[ 'SQM_BLOCK', 'SQM 策略阻断' ]
		].map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterAction === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var windowSelect = E('select', {
			'aria-label': '按时间范围筛选',
			change: function(ev) {
				self.applyFilter({ window: Number(ev.target.value) || 0 });
			}
		}, FILTER_WINDOWS.map(function(opt) {
			return E('option', {
				value: String(opt[0]),
				selected: Number(self.filterWindow) === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var sortSelect = E('select', {
			'aria-label': '排序方式',
			change: function(ev) {
				self.applyFilter({ sort: ev.target.value });
			}
		}, SORT_OPTIONS.map(function(opt) {
			return E('option', {
				value: opt[0],
				selected: self.filterSort === opt[0] ? 'selected' : null
			}, opt[1]);
		}));

		var searchInput = E('input', {
			type: 'text',
			'aria-label': '搜索域名、IP、终端名或 MAC',
			placeholder: '搜索域名 / IP / 终端名 / MAC...',
			value: this.filterQuery,
			keydown: function(ev) {
				if (ev.key === 'Enter') {
					self.applyFilter({ q: ev.target.value.trim() });
				}
			}
		});

		var pageSizeSelect = E('select', {
			'aria-label': '每页条数',
			change: function(ev) {
				self.pageSize = Number(ev.target.value) || 100;
				self.page = 1;
				self.refreshView(true);
			}
		}, PAGE_SIZES.map(function(n) {
			return E('option', {
				value: String(n),
				selected: self.pageSize === n ? 'selected' : null
			}, '每页 ' + n + ' 条');
		}));

		var activeFilters = [];
		if (this.filterMac) activeFilters.push('终端 ' + this.filterMac);
		if (this.filterProto) activeFilters.push('协议 ' + this.filterProto);
		if (this.filterAction) activeFilters.push('动作 ' + this.filterAction);
		if (this.filterQuery) activeFilters.push('关键词 “' + this.filterQuery + '”');
		if (Number(this.filterWindow) > 0) activeFilters.push('时间 ' + windowLabel(this.filterWindow));
		if (this.filterSort && this.filterSort !== 'time_desc') {
			var sortLabel = this.filterSort;
			SORT_OPTIONS.forEach(function(o) {
				if (o[0] === self.filterSort)
					sortLabel = o[1];
			});
			activeFilters.push('排序 ' + sortLabel);
		}

		var toolbar = E('div', { 'class': 'zaudit-toolbar' }, [
			macSelect,
			protoSelect,
			actSelect,
			windowSelect,
			sortSelect,
			searchInput,
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-action',
				click: function() {
					self.applyFilter({ q: searchInput.value.trim() });
				}
			}, '筛选'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button zaudit-btn-ghost',
				click: function() {
					self.filterMac = '';
					self.filterProto = '';
					self.filterAction = '';
					self.filterQuery = '';
					self.filterWindow = 0;
					self.filterSort = 'time_desc';
					self.page = 1;
					self.refreshView(true);
				}
			}, '重置'),
			pageSizeSelect,
			E('button', {
				'type': 'button',
				'class': 'cbi-button zaudit-btn-ghost',
				click: function(ev) {
					self.exportCsv(ev.currentTarget);
				}
			}, '导出 CSV'),
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-remove',
				click: function() {
					ui.showModal('确认清空行为审计记录', [
						E('p', {}, '确认清空当前内存、内核环与持久化快照中的全部 NPU 行为审计记录及规则命中统计吗？此操作不可撤销。'),
						E('div', { 'class': 'button-row' }, [
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-neutral',
								'click': ui.hideModal
							}, '取消'),
							E('button', {
								'type': 'button',
								'class': 'btn cbi-button cbi-button-negative',
								'click': function() {
									ui.hideModal();
									callAuditClear().then(function(res) {
										if (res && res.ok === false)
											throw new Error(res.error || '守护进程返回失败');
										ui.addTimeLimitedNotification(null, E('p', '审计记录已清空。'), 2500, 'notice');
										self.page = 1;
										self._reportCache = null;
										self.refreshView(true);
									}).catch(function(err) {
										ui.addNotification(null, E('p', '清空失败: ' + ((err && err.message) ? err.message : String(err))), 'danger');
									});
								}
							}, '确认清空')
						])
					], 'cbi-modal');
				}
			}, '清空记录')
		]);

		var rows = recs.length ? recs.map(function(r) {
			var tags = [ E('span', { 'class': protoBadgeClass(r.proto) }, r.proto || r.l4) ];
			var appBadge = self.lookupAppBadge(r.app_id, r.cat_id);
			if (r.action === 'SQM_BLOCK')
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-blk' }, 'SQM 阻断'));
			if (appBadge)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, appBadge));
			if (r.ech)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, 'ECH'));
			if (r.pq_2pkt)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-tag' }, 'PQ-2包'));
			var auxText = auxLabel(r.proto, r.aux);
			if (auxText)
				tags.push(E('span', { 'class': 'zaudit-badge zaudit-b-l4' }, auxText));

			var targetText = r.host || (r.peer_ip + ':' + r.peer_port);
			var extraText = r.extra ? (' (' + r.extra + ')') : '';
			var clientLabel = r.hostname ? (r.hostname + ' · ' + r.lan_ip) : r.lan_ip;

			return E('tr', {
				'class': 'zaudit-row-click',
				tabindex: '0',
				click: function(ev) {
					if (ev.target.closest && ev.target.closest('button'))
						return;
					self.openRecordDetail(r);
				},
				keydown: function(ev) {
					if (ev.key === 'Enter' || ev.key === ' ') {
						ev.preventDefault();
						self.openRecordDetail(r);
					}
				}
			}, [
				E('td', {}, fmtTime(r.ts)),
				E('td', {}, [
					E('button', {
						'type': 'button',
						'class': r.mac && r.mac !== '-' ? 'zaudit-linkbtn' : '',
						click: function(ev) {
							ev.stopPropagation();
							if (r.mac && r.mac !== '-')
								self.applyFilter({ mac: r.mac });
						}
					}, clientLabel),
					E('div', { 'class': 'zaudit-cell-sub' }, r.mac || '-')
				]),
				E('td', {}, E('div', { 'class': 'zaudit-badges' }, tags)),
				E('td', { 'class': 'host-col' }, nonNull([
					E('button', {
						'type': 'button',
						'class': 'zaudit-linkbtn zaudit-hostbtn',
						click: function(ev) {
							ev.stopPropagation();
							if (r.host)
								self.applyFilter({ q: r.host });
						}
					}, targetText),
					extraText ? E('span', { 'class': 'zaudit-cell-extra' }, extraText) : null
				])),
				E('td', { 'class': 'zaudit-mono' }, (r.peer_ip || '-') + ':' + (r.peer_port || 0)),
				E('td', { 'class': 'num-col' }, r.hits > 1 ? ('×' + fmtNum(r.hits)) : '1'),
				E('td', { 'class': 'zaudit-actions-col' }, [
					E('button', {
						'type': 'button',
						'class': 'zaudit-mini-btn',
						click: function(ev) {
							ev.stopPropagation();
							self.openRecordDetail(r);
						}
					}, '详情')
				])
			]);
		}) : [
			E('tr', {}, [
				E('td', { colspan: 7, 'class': 'zaudit-empty' },
				  !running ? 'NPU 行为审计当前处于关闭待机状态，开启后新建连接的首包会被实时捕获。'
				  : (activeFilters.length ? '没有符合当前筛选条件的连接行为记录。' : '暂无连接行为记录（新连接建立首包时实时捕获）。'))
			])
		];

		var pager = total > 0 ? E('div', { 'class': 'zaudit-pager' }, [
			E('div', { 'class': 'zaudit-pager-info' },
				'匹配 ' + fmtNum(total) + ' 条 · 第 ' + (offset + 1) + '–' + (offset + recs.length) + ' 条 · 第 ' + this.page + ' / ' + maxPage + ' 页'),
			E('div', { 'class': 'zaudit-pager-btns' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-btn-ghost',
					disabled: this.page <= 1 ? 'disabled' : null,
					click: function() { self.setPage(self.page - 1); }
				}, '上一页'),
				E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-btn-ghost',
					disabled: this.page >= maxPage ? 'disabled' : null,
					click: function() { self.setPage(self.page + 1); }
				}, '下一页')
			])
		]) : null;

		return E('div', { 'class': 'zaudit-card' }, nonNull([
			toolbar,
			activeFilters.length ? E('div', { 'class': 'zaudit-filter-chips' }, [
				E('span', { 'class': 'zaudit-chips-label' }, '当前筛选'),
				E('span', { 'class': 'zaudit-chip' }, activeFilters.join(' · '))
			]) : null,
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '最近时间'),
							E('th', { scope: 'col' }, '局域网终端'),
							E('th', { scope: 'col' }, '协议 / 特征'),
							E('th', { scope: 'col' }, '访问域名 / SNI / URI'),
							E('th', { scope: 'col' }, '远端地址'),
							E('th', { scope: 'col', 'class': 'num-col' }, '聚合次数'),
							E('th', { scope: 'col', 'class': 'zaudit-actions-col' }, '操作')
						])
					]),
					E('tbody', {}, rows)
				])
			]),
			pager,
			E('div', { 'class': 'zaudit-hint' }, '点击任意行查看完整字段；点击终端、域名或“详情”可快速筛选或展开。')
		]));
	},

	renderClientsTab: function(data) {
		var self = this;
		var list = (data.clients && data.clients.clients) || [];
		var rows = list.length ? list.map(function(c) {
			return E('tr', {}, [
				E('td', {}, [
					E('button', {
						'type': 'button',
						'class': 'zaudit-linkbtn',
						click: function() {
							self.activeTab = 'stream';
							self.filterMac = c.mac;
							self.page = 1;
							self.refreshView(true);
						}
					}, c.hostname || c.last_ip),
					E('div', { 'class': 'zaudit-cell-sub' }, c.mac + ' · ' + c.last_ip)
				]),
				E('td', { 'class': 'num-col zaudit-strong' }, fmtNum(c.total_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.quic_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.web_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.dns_hits)),
				E('td', { 'class': 'num-col' + (Number(c.block_hits || 0) > 0 ? ' zaudit-bad-text' : '') }, fmtNum(c.block_hits)),
				E('td', { 'class': 'host-col' }, c.top_host || '-'),
				E('td', {}, fmtTime(c.last_ts))
			]);
		}) : [
			E('tr', {}, [ E('td', { colspan: 8, 'class': 'zaudit-empty' }, '暂无活跃终端审计画像（需先有流量进入审计引擎）。') ])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '活跃终端画像'),
				E('span', { 'class': 'zaudit-card-sub' }, '共 ' + fmtNum(list.length) + ' 个终端 · 点击终端查看该终端行为明细')
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '终端 (点击查看明细)'),
							E('th', { scope: 'col', 'class': 'num-col' }, '总行为数'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'QUIC (HTTP/3)'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'TLS / HTTP'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'DNS 查询'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'SQM 阻断'),
							E('th', { scope: 'col' }, '最近访问域名'),
							E('th', { scope: 'col' }, '最后活跃')
						])
					]),
					E('tbody', {}, rows)
				])
			])
		]);
	},

	renderDomainsTab: function(data) {
		var self = this;
		var list = (data.domains && data.domains.domains) || [];
		var rows = list.length ? list.map(function(d, idx) {
			return E('tr', {}, [
				E('td', { 'class': 'num-col' }, String(idx + 1)),
				E('td', { 'class': 'host-col' }, [
					E('button', {
						'type': 'button',
						'class': 'zaudit-linkbtn zaudit-hostbtn',
						click: function() {
							self.activeTab = 'stream';
							self.filterQuery = d.host;
							self.page = 1;
							self.refreshView(true);
						}
					}, d.host)
				]),
				E('td', { 'class': 'num-col zaudit-strong' }, fmtNum(d.hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.quic_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.tls_hits)),
				E('td', { 'class': 'num-col' }, fmtNum(d.dns_hits)),
				E('td', { 'class': 'num-col' + (Number(d.block_hits || 0) > 0 ? ' zaudit-bad-text' : '') }, fmtNum(d.block_hits)),
				E('td', {}, fmtTime(d.last_ts))
			]);
		}) : [
			E('tr', {}, [ E('td', { colspan: 8, 'class': 'zaudit-empty' }, '暂无域名统计数据。') ])
		];

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '热门域名 / SNI 排行'),
				E('span', { 'class': 'zaudit-card-sub' }, 'Top ' + fmtNum(list.length) + '（最多 64 条）· 点击域名查看行为明细')
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col', 'class': 'num-col' }, '#'),
							E('th', { scope: 'col' }, '域名 / SNI'),
							E('th', { scope: 'col', 'class': 'num-col' }, '总命中'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'QUIC v1/v2'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'TLS / HTTP'),
							E('th', { scope: 'col', 'class': 'num-col' }, 'DNS'),
							E('th', { scope: 'col', 'class': 'num-col' }, '阻断'),
							E('th', { scope: 'col' }, '最近访问')
						])
					]),
					E('tbody', {}, rows)
				])
			])
		]);
	},

	renderRulesStats: function(st, rulesData, draft) {
		var self = this;
		var byId = {};
		((rulesData && rulesData.rules) || []).forEach(function(r) {
			if (r.id)
				byId[r.id] = r;
		});
		var statsRows = [];
		((rulesData && rulesData.rules) || []).forEach(function(r) {
			var macBtn = r.last_mac && r.last_mac !== '-' ? r.last_mac : '';
			statsRows.push(E('tr', {}, [
				E('td', {}, [
					E('span', { 'class': 'zaudit-rule-name' }, r.name || r.id || '-'),
					E('span', { 'class': ruleSeverityClass(r.severity) }, ruleSeverityLabel(r.severity))
				]),
				E('td', { 'class': 'zaudit-mono' }, ruleFieldLabel(r.field) + ' / ' +
					(r.field === 'port' ? '精确' : ruleMatchLabel(r.match)) + ' / ' + (r.value || '')),
				E('td', { 'class': 'num-col' }, fmtNum(r.hits)),
				E('td', { 'class': !r.valid ? 'zaudit-bad-text' : '' }, r.last_target || r.error || '-'),
				E('td', { 'class': 'zaudit-mono' }, macBtn || '-'),
				E('td', {}, fmtTime(r.last_ts))
			]));
		});
		if (!statsRows.length)
			statsRows.push(E('tr', {}, [ E('td', { colspan: 6, 'class': 'zaudit-empty' }, '暂无规则命中统计（规则命中后会在此展示最近命中详情）。') ]));

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '规则命中与异常追踪'),
				E('span', { 'class': 'zaudit-card-sub' },
					'引擎加载 ' + fmtNum((rulesData && rulesData.total) || 0) + ' 条 · 启用 ' +
					fmtNum((rulesData && rulesData.enabled) || 0) + ' 条 · 无效 ' +
					fmtNum((rulesData && rulesData.invalid) || 0) + ' 条 · 累计命中 ' +
					fmtNum((rulesData && rulesData.total_hits) || 0) + ' 次')
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '规则'),
							E('th', { scope: 'col' }, '匹配条件'),
							E('th', { scope: 'col', 'class': 'num-col' }, '命中'),
							E('th', { scope: 'col' }, '最近命中 / 错误'),
							E('th', { scope: 'col' }, '最近终端'),
							E('th', { scope: 'col' }, '最近命中时间')
						])
					]),
					E('tbody', {}, statsRows)
				])
			]),
			E('div', { 'class': 'zaudit-hint' }, '规则在守护进程启动或重载时编译；无效规则会保留在配置中并在上方标出错误，不参与命中统计。开启持久化时，命中统计写入 /etc/zte-audit/rules.zba，重启后按规则 ID 恢复。')
		]);
	},

	renderRulesEditor: function() {
		var self = this;
		var list = this.ensureRulesDraft();
		var rulesData = (this.lastData && this.lastData.rules) || { rules: [], total: 0, enabled: 0, invalid: 0, total_hits: 0 };
		var statsById = {};
		(rulesData.rules || []).forEach(function(r) { if (r.id) statsById[r.id] = r; });

		var errorEls = {};
		var dirtyBadge = E('span', { 'class': 'zaudit-dirty-badge' }, '');
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			click: function() { self.saveRules(); }
		}, '保存并下发规则');
		var addBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() { self.addRule(); }
		}, '添加规则');
		var resetBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() {
				self._rulesDraft = null;
				self._rulesRemoved = [];
				self.refreshDomOnly();
			}
		}, '还原已保存');

		var syncChrome = function() {
			var dirty = self.rulesDirty();
			var invalidCount = 0;
			list.forEach(function(r) {
				if (Object.keys(validateRuleEntry(r)).length)
					invalidCount++;
			});
			dirtyBadge.textContent = self._saving ? '正在保存…' : (dirty ? '有未保存更改' : '已与配置同步');
			dirtyBadge.className = 'zaudit-dirty-badge' + (dirty ? ' is-dirty' : '');
			saveBtn.disabled = !!self._saving || !dirty || invalidCount > 0;
			resetBtn.disabled = !!self._saving || !dirty;
			addBtn.disabled = !!self._saving || list.length >= MAX_RULES;
			if (self._saving) {
				saveBtn.textContent = '保存中…';
				saveBtn.disabled = true;
			} else {
				saveBtn.textContent = '保存并下发规则';
			}
		};

		var rowCards = list.map(function(r, idx) {
			var errEl = E('div', { 'class': 'zaudit-field-error', 'data-rule-error': String(idx) }, '');
			errorEls[r._key] = errEl;
			var stats = r.id ? statsById[r.id] : null;

			var enabledCb = E('input', {
				type: 'checkbox',
				checked: r.enabled ? 'checked' : null,
				change: function(ev) {
					r.enabled = ev.target.checked;
					syncChrome();
				}
			});
			var nameIn = E('input', {
				type: 'text',
				value: r.name || '',
				placeholder: '规则名称',
				maxlength: '31',
				input: function(ev) {
					r.name = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			});
			var fieldSel = E('select', {
				change: function(ev) {
					r.field = ev.target.value;
					r.match = (r.field === 'port') ? 'exact' : r.match;
					self.refreshDomOnly();
				}
			}, RULE_FIELDS.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: r.field === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			var matchSel = E('select', {
				disabled: r.field === 'port' ? 'disabled' : null,
				change: function(ev) {
					r.match = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			}, RULE_MATCHES.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: (r.field === 'port' ? 'exact' : r.match) === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			var valueIn = E('input', {
				type: 'text',
				value: r.value || '',
				placeholder: r.field === 'port' ? '1–65535' : (r.field === 'mac' ? 'AA:BB:CC:DD:EE:FF' : '匹配值'),
				maxlength: '127',
				input: function(ev) {
					r.value = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			});
			var sevSel = E('select', {
				change: function(ev) {
					r.severity = ev.target.value;
					syncChrome();
				}
			}, RULE_SEVERITIES.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: (r.severity || 'warn') === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			var whitelistCb = E('input', {
				type: 'checkbox',
				checked: r.whitelist ? 'checked' : null,
				change: function(ev) { r.whitelist = ev.target.checked; syncChrome(); }
			});
			var timeWinIn = E('input', {
				type: 'text',
				value: r.time_window || '',
				placeholder: 'HH:MM-HH:MM（留空不限）',
				maxlength: '11',
				input: function(ev) {
					r.time_window = ev.target.value;
					syncRuleError(r, idx);
					syncChrome();
				}
			});
			var statChip = stats ? E('div', { 'class': 'zaudit-rule-stat' }, nonNull([
				E('span', { 'class': 'zaudit-badge ' + (Number(stats.hits) > 0 ? 'zaudit-b-tag' : 'zaudit-b-l4') }, '命中 ' + fmtNum(stats.hits)),
				stats.last_ts ? E('span', { 'class': 'zaudit-rule-stat-text' }, '最近 ' + fmtTime(stats.last_ts) + (stats.last_target ? ' · ' + stats.last_target : '')) : null,
				stats.last_mac && stats.last_mac !== '-' ? E('span', { 'class': 'zaudit-mono zaudit-rule-stat-text' }, stats.last_mac) : null
			])) : null;
			if (stats && !stats.valid && stats.error)
				errEl.textContent = stats.error;

			return E('div', { 'class': 'zaudit-rule-card' }, nonNull([
				E('div', { 'class': 'zaudit-rule-top' }, [
					E('label', { 'class': 'zaudit-rule-enable' }, [
						enabledCb,
						E('span', {}, '启用')
					]),
					E('span', { 'class': 'zaudit-rule-idx' }, '#' + (idx + 1)),
					E('label', { 'class': 'zaudit-rule-enable zaudit-rule-wl' }, [
						whitelistCb,
						E('span', {}, '白名单例外')
					]),
					nameIn,
					E('button', {
						'type': 'button',
						'class': 'zaudit-mini-btn zaudit-mini-danger',
						click: function() { self.removeRule(idx); }
					}, '删除')
				]),
				E('div', { 'class': 'zaudit-rule-grid' }, [
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '匹配字段'), fieldSel ]),
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '匹配方式'), matchSel ]),
					E('label', { 'class': 'zaudit-rule-field zaudit-rule-value' }, [ E('span', {}, '匹配值'), valueIn ]),
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '级别'), sevSel ]),
					E('label', { 'class': 'zaudit-rule-field' }, [ E('span', {}, '生效时间窗'), timeWinIn ])
				]),
				errEl,
				statChip
			]));
		});

		var syncRuleError = function(r, idx) {
			var errs = validateRuleEntry(r);
			var el = errorEls[r._key];
			if (el) {
				var msgs = Object.keys(errs).map(function(k) { return errs[k]; });
				if (!msgs.length && r.id && statsById[r.id] && !statsById[r.id].valid && statsById[r.id].error)
					msgs.push(statsById[r.id].error);
				el.textContent = msgs.join('；');
				el.classList.toggle('is-visible', msgs.length > 0);
			}
			return errs;
		};
		/* first render validation errors */
		list.forEach(function(r, idx) { syncRuleError(r, idx); });
		syncChrome();

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '规则配置（被动匹配，不修改或阻断流量）'),
				dirtyBadge
			]),
			E('div', { 'class': 'zaudit-hint' },
				'最多 ' + MAX_RULES + ' 条规则；支持包含/精确/前缀/后缀/通配(glob)、IP CIDR 网段、端口范围、终端主机名、生效时间窗与白名单例外。白名单命中的记录不再触发其他规则；匹配命中后计入规则告警、按级别外发并按 60 秒节流写入追踪日志。'),
			rowCards.length ? E('div', { 'class': 'zaudit-rule-list' }, rowCards) :
				E('div', { 'class': 'zaudit-empty-inline' }, '尚未配置规则。点击“添加规则”创建关注域名、阻断动作或特定终端告警。'),
			E('div', { 'class': 'zaudit-form-actions' }, [
				E('div', { 'class': 'zaudit-form-actions-left' }, [
					addBtn,
					resetBtn
				]),
				saveBtn
			])
		]);
	},

	renderLogsSection: function(data) {
		var self = this;
		var logs = (data.logs && data.logs.logs) || [];
		var rendered = logs.map(function(le) {
			var lv = le.level || 'info';
			return E('tr', {}, [
				E('td', { 'class': 'zaudit-mono' }, fmtTime(le.ts)),
				E('td', {}, E('span', { 'class': 'zaudit-log-level is-' + lv }, lv.toUpperCase())),
				E('td', {}, E('span', { 'class': 'zaudit-badge ' +
					(le.scope === 'audit' ? 'zaudit-b-warn' : 'zaudit-b-tag') },
					le.scope === 'audit' ? '操作审计' : '运行追踪')),
				E('td', { 'class': 'zaudit-log-msg' }, le.msg || '')
			]);
		});
		if (!rendered.length)
			rendered.push(E('tr', {}, [ E('td', { colspan: 4, 'class': 'zaudit-empty' }, '暂无运行追踪日志。') ]));
		var scopeSel = E('select', {
			'aria-label': '日志范围',
			change: function(ev) { self.logScope = ev.target.value; self.refreshView(true); }
		}, [ [ 'all', '全部日志' ], [ 'trace', '仅运行追踪' ], [ 'audit', '仅操作审计' ] ].map(function(opt) {
			return E('option', { value: opt[0], selected: self.logScope === opt[0] ? 'selected' : null }, opt[1]);
		}));

		return E('div', { 'class': 'zaudit-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '运行日志与追踪'),
				E('span', { 'class': 'zaudit-card-sub' },
					'最近 ' + fmtNum(logs.length) + ' 条 / 保留上限 64 条' +
					((data.logs && data.logs.total) ? ' · 启动以来共 ' + fmtNum(data.logs.total) + ' 条' : '')),
				scopeSel
			]),
			E('div', { 'class': 'zaudit-table-wrap' }, [
				E('table', { 'class': 'zaudit-table zaudit-log-table' }, [
					E('thead', {}, [
						E('tr', {}, [
							E('th', { scope: 'col' }, '时间'),
							E('th', { scope: 'col' }, '级别'),
							E('th', { scope: 'col' }, '类型'),
							E('th', { scope: 'col' }, '事件')
						])
					]),
					E('tbody', {}, rendered)
				])
			]),
			E('div', { 'class': 'zaudit-hint' }, '同时输出到系统日志（logread | grep zte-auditd）；包含启动、配置重载、持久化、读取错误与规则命中等低频追踪事件。操作审计记录清空、重载、导出等管理动作，便于集中管理侧追溯。')
		]);
	},

	renderRulesTab: function(data) {
		return E('div', { 'class': 'zaudit-stack' }, [
			this.renderRulesStats(data.status, data.rules || {}, null),
			this.renderRulesEditor(),
			this.renderLogsSection(data)
		]);
	},

	refreshReport: function(bustCache) {
		if (bustCache)
			this._reportCache = null;
		return this.refreshView(true);
	},

	setReportDimension: function(dim) {
		if (!dim || this.reportDim === dim)
			return;
		this.reportDim = dim;
		this.reportFilter = '';
		this.reportMetric = 'hits';
		this.refreshReport(false);
	},

	setReportWindow: function(win) {
		win = Number(win) || 0;
		if (this.reportWindow === win)
			return;
		this.reportWindow = win;
		this.reportFilter = '';
		this.refreshReport(false);
	},

	setReportMetric: function(metric) {
		if (!metric || this.reportMetric === metric)
			return;
		this.reportMetric = metric;
		var rep = this.lastData && this.lastData.report;
		var rows = this._reportRows || [];

		if (!rep || !this.rootEl)
			return;
		var dim = rep.dimension || this.reportDim || 'proto';
		var canvas = this.rootEl.querySelector('[data-role="report-chart-canvas"]');
		var tip = this.rootEl.querySelector('.zaudit-report-tooltip');

		if (tip)
			tip.classList.remove('is-visible');
		this.rootEl.querySelectorAll('.zaudit-report-bar.is-active, .zaudit-report-band.is-active').forEach(function(n) {
			n.classList.remove('is-active');
		});
		if (canvas) {
			var blocksTotal = 0;

			rows.forEach(function(r) { blocksTotal += Number(r.blocks || 0); });
			if (metric === 'blocks' && blocksTotal === 0)
				canvas.innerHTML = '<div class="zaudit-chart-empty">所选维度在当前时间范围内没有阻断事件，可切换“命中 / 记录”查看分布。</div>';
			else
				canvas.innerHTML = buildReportChart(rows, dim, metric, rep) ||
					'<div class="zaudit-chart-empty">当前指标暂无数据，可切换其他指标查看。</div>';
		}
		this.rootEl.querySelectorAll('[data-report-metric]').forEach(function(btn) {
			var active = btn.getAttribute('data-report-metric') === metric;

			btn.classList.toggle('is-active', active);
			btn.setAttribute('aria-pressed', active ? 'true' : 'false');
		});
		var legend = this.rootEl.querySelector('[data-role="report-chart-legend"]');

		if (legend)
			legend.classList.toggle('is-hidden', metric === 'blocks');
		var legendMain = this.rootEl.querySelector('[data-role="legend-main"]');

		if (legendMain) {
			var multiColor = dim === 'proto' || dim === 'action' || dim === 'admission' || dim === 'rule';

			legendMain.textContent = multiColor ? '颜色区分维度取值' :
				'条形长度表示' + (REPORT_METRIC_NAMES[metric] || '指标');
		}
	},

	applyReportFilter: function() {
		if (!this.rootEl)
			return;
		var q = String(this.reportFilter || '').trim().toLowerCase();
		var rows = this.rootEl.querySelectorAll('.zaudit-report-row');
		var shown = 0;

		rows.forEach(function(tr) {
			var hay = ((tr.getAttribute('data-report-label') || '') + ' ' +
				   (tr.getAttribute('data-report-key') || '')).toLowerCase();
			var match = !q || hay.indexOf(q) >= 0;

			tr.classList.toggle('is-hidden', !match);
			if (match)
				shown++;
		});
		var countEl = this.rootEl.querySelector('[data-role="report-filter-count"]');

		if (countEl)
			countEl.textContent = q ? ('匹配 ' + fmtNum(shown) + ' / ' + fmtNum(rows.length)) :
						   ('共 ' + fmtNum(rows.length) + ' 项');
		var noMatch = this.rootEl.querySelector('.zaudit-report-no-match');

		if (noMatch)
			noMatch.classList.toggle('is-hidden', !(q && shown === 0));
	},

	drillReportRow: function(rep, row) {
		if (!rep || !row)
			return;
		var dim = rep.dimension || 'proto';
		var drill = dimDrillKey(dim, row.key);

		if (drill) {
			this.activeTab = 'stream';
			this.filterMac = '';
			this.filterProto = '';
			this.filterAction = '';
			this.filterQuery = '';
			this.filterSort = 'time_desc';
			this.filterWindow = Number(rep.window_sec || this.reportWindow || 0);
			this.applyFilter(drill);
			return;
		}
		if (dim === 'rule') {
			this.switchTab('rules');
			return;
		}
		if (dim === 'admission') {
			this.switchTab('admission');
			return;
		}
		ui.addTimeLimitedNotification(null, E('p',
			dim === 'hour' ? '小时趋势维度不支持下钻，可切换到协议 / 终端 / 域名等维度查看明细。' :
			'当前维度暂不支持下钻到行为流，可使用报表导出或切换其他维度。'), 3000, 'notice');
	},

	exportReportCsv: function(rep) {
		rep = rep || (this.lastData && this.lastData.report);
		if (!rep || !rep.csv) {
			ui.addTimeLimitedNotification(null, E('p', '暂无可导出的报表 CSV。'), 2500, 'notice');
			return;
		}
		downloadTextFile('zte-audit-report-' + (rep.report_id || (rep.dimension || 'proto')) + '.csv',
			rep.csv, 'text/csv;charset=utf-8');
		ui.addTimeLimitedNotification(null, E('p',
			'合规报表 CSV 已导出（' + fmtNum(rep.rows) + ' 行，含设备 / 站点与 CRC32 校验字段）。'), 3000, 'notice');
	},

	exportReportJson: function(rep) {
		rep = rep || (this.lastData && this.lastData.report);
		if (!rep) {
			ui.addTimeLimitedNotification(null, E('p', '暂无可导出的报表摘要。'), 2500, 'notice');
			return;
		}
		var dim = rep.dimension || 'proto';
		var rows = (this._reportRows || prepareReportRows(rep)).map(function(r, idx) {
			return {
				rank: idx + 1,
				key: r.key,
				label: reportKeyLabel(dim, r.key),
				records: Number(r.records || 0),
				hits: Number(r.hits || 0),
				blocks: Number(r.blocks || 0)
			};
		});
		var stats = reportSummaryStats(rep, rows);
		var payload = {
			schema: 'zte-audit.report.v1',
			generated_by: 'luci-app-zte-audit',
			report_id: rep.report_id || null,
			generated_ts: Number(rep.generated_ts || 0),
			generated_time: rep.generated_ts ? fmtTime(rep.generated_ts) : null,
			dimension: dim,
			dimension_label: REPORT_DIM_META[dim] ? REPORT_DIM_META[dim].label : dim,
			window_sec: Number(rep.window_sec || 0),
			since: Number(rep.since || 0),
			until: Number(rep.until || 0),
			device_id: rep.device_id || '',
			site_id: rep.site_id || '',
			records_scanned: Number(rep.records_scanned || 0),
			rows: Number(rep.rows || rows.length),
			total_hits: stats.totalHits,
			displayed_records: stats.rowRecords,
			displayed_hits: stats.rowHits,
			displayed_blocks: stats.rowBlocks,
			block_rate_pct: Number(stats.blockRate.toFixed(2)),
			crc32: reportCrcHex(rep.crc32) ? ('0x' + reportCrcHex(rep.crc32)) : null,
			truncated: !!rep.truncated,
			table: rows
		};
		downloadTextFile('zte-audit-report-' + (rep.report_id || dim) + '.json',
			JSON.stringify(payload, null, 2), 'application/json;charset=utf-8');
		ui.addTimeLimitedNotification(null, E('p',
			'报表追溯摘要 JSON 已导出（' + fmtNum(rows.length) + ' 项）。'), 3000, 'notice');
	},

	copyReportField: function(label, text) {
		var val = String(text == null ? '' : text);

		if (!val) {
			ui.addTimeLimitedNotification(null, E('p', label + ' 为空，无可复制内容。'), 2500, 'notice');
			return;
		}
		copyToClipboard(val).then(function() {
			ui.addTimeLimitedNotification(null, E('p', label + ' 已复制到剪贴板。'), 2200, 'notice');
		}).catch(function() {
			ui.addTimeLimitedNotification(null, E('p',
				'浏览器限制了剪贴板访问，请手动复制 ' + label + '：' + val), 3500, 'notice');
		});
	},

	viewReportAuditLogs: function() {
		this.logScope = 'audit';
		this.switchTab('rules');
	},

	renderReportTab: function(data) {
		var self = this;
		var rep = data.report || null;
		var running = !!(data.status && data.status.running);
		var dim = (rep && rep.dimension) || this.reportDim || 'proto';
		var meta = REPORT_DIM_META[dim] || REPORT_DIM_META.proto;
		var metric = this.reportMetric || 'hits';
		var rows = rep ? prepareReportRows(rep) : [];

		this._reportRows = rows;

		var dimChips = REPORT_DIMS.map(function(opt) {
			var active = dim === opt[0];
			var m = REPORT_DIM_META[opt[0]] || { desc: opt[1] };

			return E('button', {
				'type': 'button',
				'class': 'zaudit-dim-chip' + (active ? ' is-active' : ''),
				'aria-pressed': active ? 'true' : 'false',
				title: m.desc,
				click: function() { self.setReportDimension(opt[0]); }
			}, [
				E('span', { 'class': 'zaudit-chip-dot', 'aria-hidden': 'true' }),
				opt[1]
			]);
		});
		var winSel = E('select', {
			'aria-label': '报表时间范围',
			change: function(ev) { self.setReportWindow(Number(ev.target.value) || 0); }
		}, OVERVIEW_WINDOWS.map(function(opt) {
			return E('option', {
				value: String(opt[0]),
				selected: Number(self.reportWindow) === Number(opt[0]) ? 'selected' : null
			}, opt[0] === 0 ? '全部记录' : '最近 ' + opt[1]);
		}));
		var refreshBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			title: '重新生成当前维度报表',
			click: function() { self.refreshReport(true); }
		}, '刷新报表');
		var csvBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-accent',
			disabled: rep && rep.csv ? null : 'disabled',
			click: function() { self.exportReportCsv(rep); }
		}, '导出 CSV');

		var hero = E('div', { 'class': 'zaudit-card zaudit-report-hero' }, [
			E('div', { 'class': 'zaudit-report-hero-head' }, [
				E('div', { 'class': 'zaudit-report-hero-main' }, [
					E('div', { 'class': 'zaudit-report-title' }, [
						E('span', { 'class': 'zaudit-report-title-mark', 'aria-hidden': 'true' }),
						'多维度统计报表',
						E('span', { 'class': 'zaudit-report-mode-pill' }, [
							E('span', { 'class': 'zaudit-report-mode-dot', 'aria-hidden': 'true' }),
							'只读观测 · 不阻断'
						])
					]),
					E('div', { 'class': 'zaudit-report-desc' },
						'按维度聚合内存审计记录，提供可校验、可归档的安全合规追溯视图；报表按需生成，不随自动刷新轮询。')
				]),
				E('div', { 'class': 'zaudit-report-actions' }, [ refreshBtn, csvBtn ])
			]),
			E('div', { 'class': 'zaudit-dim-chips', role: 'group', 'aria-label': '统计维度' }, dimChips),
			E('div', { 'class': 'zaudit-report-controls' }, [
				E('label', {}, [ E('span', {}, '时间范围'), winSel ]),
				E('span', { 'class': 'zaudit-report-controls-note' },
					rep && rep.generated_ts ?
						('最近生成 ' + fmtTime(rep.generated_ts) + ' · ' + (meta.label || dim)) :
						'选择统计维度与时间范围后生成报表')
			])
		]);

		if (!running) {
			return E('div', { 'class': 'zaudit-stack' }, [
				hero,
				E('div', { 'class': 'zaudit-card' }, [
					E('div', { 'class': 'zaudit-empty-state' }, [
						E('div', { 'class': 'zaudit-empty-title' }, '审计守护进程未运行'),
						E('p', { 'class': 'zaudit-empty-desc' },
							'请先在“引擎与 NPU 协同设置”中启用审计服务，再生成多维度统计报表。'),
						E('div', { 'style': 'margin-top:12px;' }, [
							E('button', {
								'type': 'button',
								'class': 'cbi-button zaudit-btn-ghost',
								click: function() { self.switchTab('settings'); }
							}, '前往设置')
						])
					])
				])
			]);
		}
		if (!rep) {
			var errMsg = this._lastError;

			return E('div', { 'class': 'zaudit-stack' }, [
				hero,
				E('div', { 'class': 'zaudit-card' + (errMsg ? '' : ' zaudit-report-skeleton') }, [
					E('div', { 'class': 'zaudit-empty-state' }, nonNull([
						E('div', { 'class': 'zaudit-empty-title' },
							errMsg ? '报表生成失败' : '正在生成多维度统计报表…'),
						E('p', { 'class': 'zaudit-empty-desc' },
							errMsg ? String(errMsg) : '按所选维度聚合内存审计记录并计算完整性校验，请稍候。'),
						errMsg ? E('div', { 'style': 'margin-top:12px;' }, [
							E('button', {
								'type': 'button',
								'class': 'cbi-button zaudit-btn-ghost',
								click: function() { self.refreshReport(true); }
							}, '重试')
						]) : null
					]))
				])
			]);
		}

		var stats = reportSummaryStats(rep, rows);
		var hasRows = rows.length > 0;
		var truncated = !!rep.truncated;
		var crcHex = reportCrcHex(rep.crc32);
		var filterQ = String(this.reportFilter || '').trim().toLowerCase();
		var shownCount = 0;

		var kpiDefs = [
			{
				label: '扫描记录',
				icon: 'scan',
				val: fmtNum(rep.records_scanned),
				foot: '时间范围：' + (rep.window_sec ? '最近 ' + overviewWindowLabel(rep.window_sec) : '全部记录'),
				tone: ''
			},
			{
				label: '维度取值',
				icon: 'dimension',
				val: fmtNum(rep.rows),
				foot: truncated ? '已达 48 项上限，仅保留命中前 ' + fmtNum(rows.length) + ' 项' : '当前维度共 ' + fmtNum(rows.length) + ' 个取值',
				tone: truncated ? 'is-warn' : ''
			},
			{
				label: '累计命中',
				icon: 'hits',
				val: fmtNum(rep.total_hits),
				foot: stats.rowHits < stats.totalHits ?
					'展示行合计 ' + fmtNum(stats.rowHits) + ' 次，其余未入表' :
					'当前维度命中已全部归入报表行',
				tone: ''
			},
			{
				label: '阻断记录',
				icon: 'blocks',
				val: fmtNum(stats.rowBlocks),
				foot: '占展示行记录 ' + stats.blockRate.toFixed(1) + '%',
				tone: stats.rowBlocks > 0 ? 'is-danger' : 'is-ok'
			},
			{
				label: '完整性校验',
				icon: 'integrity',
				val: crcHex ? crcHex.slice(0, 4) + ' ' + crcHex.slice(4) : '—',
				foot: truncated ? '行数已截断 · CRC 仍可校验' : '完整 · CRC32 指纹可复核',
				tone: truncated ? 'is-warn' : 'is-ok',
				mono: true
			}
		];
		var kpis = E('div', { 'class': 'zaudit-report-kpis' }, kpiDefs.map(function(k) {
			return E('div', { 'class': 'zaudit-report-kpi ' + k.tone }, [
				E('div', { 'class': 'zaudit-report-kpi-head' }, [
					E('div', { 'class': 'zaudit-report-kpi-label' }, k.label),
					rawSvg('span', { 'class': 'zaudit-report-kpi-icon', 'aria-hidden': 'true' },
						REPORT_KPI_ICONS[k.icon] || '')
				]),
				E('div', { 'class': 'zaudit-report-kpi-val' + (k.mono ? ' is-mono' : '') }, k.val),
				E('div', { 'class': 'zaudit-report-kpi-foot' }, k.foot)
			]);
		}));

		var metricBtns = REPORT_METRICS.map(function(m) {
			var active = metric === m[0];

			return E('button', {
				'type': 'button',
				'class': 'zaudit-seg-btn' + (active ? ' is-active' : ''),
				'data-report-metric': m[0],
				'aria-pressed': active ? 'true' : 'false',
				click: function() { self.setReportMetric(m[0]); }
			}, m[1]);
		});

		var chartSub = meta.desc;
		if (dim !== 'hour' && rows.length > REPORT_CHART_TOP)
			chartSub += ' · 图表展示前 ' + REPORT_CHART_TOP + ' 项，' +
				(truncated ? '命中前 ' : '完整 ') + rows.length + ' 项见下表';
		if (dim === 'hour' && rows.length === 1)
			chartSub += ' · 当前仅 1 个活动小时，多个小时后将展示连续走势';

		var chartBody;
		if (!hasRows) {
			chartBody = E('div', { 'class': 'zaudit-chart-empty' },
				'当前时间范围内没有可统计的审计记录，可尝试扩大时间范围或等待审计数据产生。');
		} else {
			var canvasEl = E('div', {
				'class': 'zaudit-report-chart-canvas',
				'data-role': 'report-chart-canvas'
			});

			if (metric === 'blocks' && stats.rowBlocks === 0)
				canvasEl.innerHTML = '<div class="zaudit-chart-empty">所选维度在当前时间范围内没有阻断事件，可切换“命中 / 记录”查看分布。</div>';
			else
				canvasEl.innerHTML = buildReportChart(rows, dim, metric, rep) ||
					'<div class="zaudit-chart-empty">当前指标暂无数据，可切换其他指标查看。</div>';
			chartBody = E('div', {
				'class': 'zaudit-report-chart',
				'data-role': 'report-chart'
			}, [
				canvasEl,
				E('div', { 'class': 'zaudit-tooltip zaudit-report-tooltip' })
			]);
		}

		var insights = [];
		if (hasRows) {
			if (stats.topHits) {
				var topShare = stats.rowHits > 0 ? Number(stats.topHits.hits || 0) * 100 / stats.rowHits : 0;

				insights.push(E('span', { 'class': 'zaudit-insight' }, [
					E('span', { 'class': 'zaudit-insight-dot', 'aria-hidden': 'true' }),
					E('span', {}, '命中最高 '),
					E('b', {}, reportKeyLabel(dim, stats.topHits.key)),
					E('span', {}, ' · ' + fmtNum(stats.topHits.hits) + ' 次（' + topShare.toFixed(1) + '%）')
				]));
			}
			if (stats.topBlocks && Number(stats.topBlocks.blocks || 0) > 0)
				insights.push(E('span', { 'class': 'zaudit-insight is-danger' }, [
					E('span', { 'class': 'zaudit-insight-dot', 'aria-hidden': 'true' }),
					E('span', {}, '阻断最多 '),
					E('b', {}, reportKeyLabel(dim, stats.topBlocks.key)),
					E('span', {}, ' · ' + fmtNum(stats.topBlocks.blocks) + ' 次')
				]));
			if (truncated)
				insights.push(E('span', { 'class': 'zaudit-insight is-warn' }, [
					E('span', { 'class': 'zaudit-insight-dot', 'aria-hidden': 'true' }),
					E('span', {}, '维度取值超过上限，明细仅保留命中前 ' + fmtNum(rows.length) + ' 项')
				]));
		}
		var insightRow = insights.length ? E('div', { 'class': 'zaudit-report-insights' }, insights) : null;
		var multiColor = dim === 'proto' || dim === 'action' || dim === 'admission' || dim === 'rule';
		var legendItems = [
			E('span', { 'class': 'zaudit-report-legend-item' }, [
				E('span', { 'class': 'zaudit-legend-dot' + (multiColor ? ' is-cat' : ''), 'aria-hidden': 'true' }),
				E('span', { 'data-role': 'legend-main' }, multiColor ? '颜色区分维度取值' :
					'条形长度表示' + (REPORT_METRIC_NAMES[metric] || '指标'))
			])
		];

		if (stats.rowBlocks > 0) {
			legendItems.push(E('span', { 'class': 'zaudit-report-legend-item' }, [
				E('span', { 'class': 'zaudit-legend-dot is-danger', 'aria-hidden': 'true' }),
				'红色段示意阻断记录占比'
			]));
		}
		var chartLegend = (hasRows && dim !== 'hour') ?
			E('div', {
				'class': 'zaudit-report-chart-legend' + (metric === 'blocks' ? ' is-hidden' : ''),
				'data-role': 'report-chart-legend'
			}, legendItems) : null;

		var chartCard = E('div', { 'class': 'zaudit-card zaudit-report-chart-card' }, nonNull([
			E('div', { 'class': 'zaudit-card-head' }, [
				E('div', { 'class': 'zaudit-report-chart-head' }, [
					E('span', {}, '分布可视化 · ' + (meta.label || dim)),
					E('span', { 'class': 'zaudit-card-sub' }, chartSub)
				]),
				E('div', { 'class': 'zaudit-report-chart-tools' }, [
					E('span', { 'class': 'zaudit-report-tools-label' }, '指标'),
					E('div', { 'class': 'zaudit-seg', role: 'group', 'aria-label': '可视化指标' }, metricBtns)
				])
			]),
			chartBody,
			hasRows ? E('span', { 'class': 'zaudit-report-swipe-hint' }, '左右滑动查看完整图表') : null,
			chartLegend,
			insightRow
		]));

		var traceItems = [
			[ '报表编号', rep.report_id || '-', true, rep.report_id || '' ],
			[ '生成时间', rep.generated_ts ? fmtTime(rep.generated_ts) : '-', false, '' ],
			[ '统计维度', (meta.label || dim) + '（' + dim + '）', false, '' ],
			[ '时间范围', rep.window_sec ? '最近 ' + overviewWindowLabel(rep.window_sec) : '全部记录', false, '' ],
			[ '统计区间', (rep.since ? fmtTime(rep.since) : '最早记录') + ' ~ ' +
				(rep.until ? fmtTime(rep.until) : '-'), false, '' ],
			[ '设备 / 站点', (rep.device_id || '未设置') + ' / ' + (rep.site_id || '未设置'), false, '' ],
			[ '扫描记录', fmtNum(rep.records_scanned) + ' 条', false, '' ],
			[ '报表行数', fmtNum(rep.rows) + ' 行' + (truncated ? '（已达上限）' : ''), false, '' ],
			[ '累计命中', fmtNum(rep.total_hits) + ' 次', false, '' ],
			[ '阻断记录', fmtNum(stats.rowBlocks) + ' 条（' + stats.blockRate.toFixed(1) + '%）', false, '' ]
		].map(function(it) {
			var val = [ E('span', {}, it[1]) ];

			if (it[3])
				val.push(E('button', {
					'type': 'button',
					'class': 'zaudit-copy-btn',
					title: '复制' + it[0],
					click: function() { self.copyReportField(it[0], it[3]); }
				}, '复制'));
			return E('div', { 'class': 'zaudit-trace-item' }, [
				E('span', { 'class': 'zaudit-trace-key' }, it[0]),
				E('span', { 'class': 'zaudit-trace-val' + (it[2] ? ' is-mono' : '') }, val)
			]);
		});

		var traceSteps = [
			[ '01', '内核 / NPU 采集', '零轮询读取审计事件，聚合记录保存在内存环形缓冲' ],
			[ '02', '多维聚合校验', '按“' + (meta.label || dim) + '”聚合记录、命中与阻断并生成 CRC32 指纹' ],
			[ '03', '操作审计留痕', '生成报表动作写入操作审计日志，可按时间与范围回查' ],
			[ '04', '归档与外发', 'CSV / JSON 摘要 / JSONL / Prometheus 对接 SIEM 与内审归档' ]
		].map(function(s) {
			return E('div', { 'class': 'zaudit-trace-step' }, [
				E('span', { 'class': 'zaudit-trace-idx' }, s[0]),
				E('div', { 'class': 'zaudit-trace-step-body' }, [
					E('div', { 'class': 'zaudit-trace-step-title' }, s[1]),
					E('div', { 'class': 'zaudit-trace-step-desc' }, s[2])
				])
			]);
		});

		var traceCard = E('div', { 'class': 'zaudit-card zaudit-trace-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('span', {}, '安全合规追溯'),
				E('span', { 'class': 'zaudit-card-sub' }, '报表要素、完整性指纹与操作审计链路')
			]),
			E('div', { 'class': 'zaudit-trace-flow', 'aria-label': '合规追溯链路' }, traceSteps),
			E('div', { 'class': 'zaudit-trace-grid' }, [
				E('div', { 'class': 'zaudit-trace-panel' }, [
					E('div', { 'class': 'zaudit-trace-panel-title' }, [
						E('span', {}, '追溯要素'),
						E('span', { 'class': 'zaudit-trace-panel-sub' }, '与 CSV 字段保持一致')
					]),
					E('div', { 'class': 'zaudit-trace-list' }, traceItems)
				]),
				E('div', { 'class': 'zaudit-trace-panel' }, [
					E('div', { 'class': 'zaudit-trace-panel-title' }, [
						E('span', {}, '完整性校验与归档'),
						E('span', { 'class': 'zaudit-status-pill ' + (truncated ? 'is-warn' : 'is-ok') },
							truncated ? '已截断' : '数据完整')
					]),
					E('div', { 'class': 'zaudit-crc-box' }, [
						E('div', { 'class': 'zaudit-crc-main' }, [
							E('span', { 'class': 'zaudit-crc-label' }, 'CRC32'),
							E('span', { 'class': 'zaudit-crc-val' }, crcHex || '—')
						]),
						E('button', {
							'type': 'button',
							'class': 'zaudit-copy-btn',
							disabled: crcHex ? null : 'disabled',
							click: function() { self.copyReportField('CRC32', crcHex); }
						}, '复制')
					]),
					E('div', { 'class': 'zaudit-trace-note' },
						'CRC32 覆盖完整 CSV 文本，可与归档 CSV 重新核对；报表生成与导出动作均写入操作审计日志，便于集中管理侧追溯。'),
					E('div', { 'class': 'zaudit-trace-actions' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button zaudit-btn-ghost',
							click: function() { self.exportReportJson(rep); }
						}, '导出摘要 JSON'),
						E('button', {
							'type': 'button',
							'class': 'cbi-button zaudit-btn-ghost',
							click: function() { self.viewReportAuditLogs(); }
						}, '查看操作审计'),
						E('button', {
							'type': 'button',
							'class': 'cbi-button zaudit-btn-ghost',
							disabled: crcHex ? null : 'disabled',
							click: function() {
								self.copyReportField('报表校验摘要',
									'report_id=' + (rep.report_id || '-') +
									' dimension=' + dim +
									' window=' + Number(rep.window_sec || 0) +
									' crc32=' + (crcHex || '-'));
							}
						}, '复制校验摘要')
					])
				])
			]),
			E('div', { 'class': 'zaudit-extension-note' }, [
				E('strong', {}, '安全能力联动（预留扩展）：'),
				'当前报表保持被动审计与观察模式，不修改或阻断流量；已预留终端准入（admission）维度、准入台账数据以及 Syslog / Webhook / JSONL / Prometheus 外发接口。后续可在同一数据面联动 SQM 主机限速、防火墙准入策略与认证 / Portal 流程，强化内网准入与终端接入规范。'
			])
		]);

		var filterInput = E('input', {
			'type': 'search',
			'placeholder': '筛选维度取值或原始键…',
			'aria-label': '筛选维度取值',
			value: String(this.reportFilter || ''),
			input: function(ev) {
				self.reportFilter = ev.target.value;
				self.applyReportFilter();
			}
		});
		var filterWrap = E('div', { 'class': 'zaudit-report-filter' }, [
			E('span', {}, '筛选'),
			filterInput,
			E('span', {
				'class': 'zaudit-report-filter-count',
				'data-role': 'report-filter-count',
				'aria-live': 'polite'
			}, filterQ ? ('匹配 ' + fmtNum(shownCount) + ' / ' + fmtNum(rows.length)) : ('共 ' + fmtNum(rows.length) + ' 项'))
		]);

		var bodyRows = rows.map(function(r, idx) {
			var label = reportKeyLabel(dim, r.key);
			var raw = String(r.key == null ? '' : r.key);
			var badgeCls = reportKeyBadgeClass(dim, r.key);
			var drill = !!dimDrillKey(dim, r.key) || dim === 'rule' || dim === 'admission';
			var matched = !filterQ || ((label + ' ' + raw).toLowerCase().indexOf(filterQ) >= 0);
			var share = stats.rowHits > 0 ? Number(r.hits || 0) * 100 / stats.rowHits : 0;
			var blocks = Number(r.blocks || 0), recs = Number(r.records || 0);
			var keyText = badgeCls ? E('span', { 'class': badgeCls }, label) :
						 E('span', { 'class': 'zaudit-report-key-label' }, label);

			if (matched)
				shownCount++;
			var keyMain = drill ? E('button', {
				'type': 'button',
				'class': 'zaudit-report-keybtn',
				title: '点击下钻查看明细',
				click: function(ev) {
					if (ev && ev.stopPropagation)
						ev.stopPropagation();
					self.drillReportRow(rep, r);
				}
			}, keyText) : keyText;
			var keyParts = [ keyMain ];
			if (label !== raw && dim !== 'port')
				keyParts.push(E('span', { 'class': 'zaudit-report-key-raw' }, raw));
			var rowAttrs = {
				'class': 'zaudit-report-row' + (drill ? ' zaudit-row-click' : '') +
					   (matched ? '' : ' is-hidden'),
				'data-report-label': label,
				'data-report-key': raw
			};
			if (drill)
				rowAttrs.click = function() { self.drillReportRow(rep, r); };
			var miniW = share > 0 ? Math.max(2, Math.min(100, share)) : 0;

			return E('tr', rowAttrs, [
				E('td', { 'class': 'num-col zaudit-mono' }, String(idx + 1)),
				E('td', {}, E('div', { 'class': 'zaudit-report-key' }, keyParts)),
				E('td', { 'class': 'num-col' }, fmtNum(r.records)),
				E('td', { 'class': 'num-col' }, fmtNum(r.hits)),
				E('td', { 'class': 'num-col' }, blocks > 0 ?
					E('span', { 'class': 'zaudit-badge zaudit-b-blk' }, fmtNum(blocks)) :
					E('span', { 'class': 'zaudit-report-zero' }, '0')),
				E('td', { 'class': 'zaudit-report-share-cell' }, [
					E('div', { 'class': 'zaudit-report-share-num' }, share.toFixed(1) + '%'),
					E('div', { 'class': 'zaudit-report-mini-track' }, [
						E('span', {
							'class': 'zaudit-report-mini-fill' +
								(blocks > 0 && recs > 0 && blocks >= recs ? ' is-danger' : ''),
							style: 'width:' + miniW.toFixed(1) + '%;'
						})
					])
				])
			]);
		});
		var noMatchRow = E('tr', {
			'class': 'zaudit-report-no-match' + (filterQ && shownCount === 0 ? '' : ' is-hidden')
		}, [
			E('td', { 'colspan': 6, 'class': 'zaudit-empty' }, '没有匹配的维度取值，请调整筛选关键字。')
		]);
		var tableBody = hasRows ? bodyRows.concat([ noMatchRow ]) : [
			E('tr', {}, [
				E('td', { 'colspan': 6, 'class': 'zaudit-empty' },
					'当前时间范围内没有可统计的审计记录。')
			])
		];
		var tableFooter = hasRows ? E('tfoot', { 'class': 'zaudit-report-tfoot' }, [
			E('tr', {}, [
				E('td', { colspan: 2 }, '合计 · ' + fmtNum(rows.length) + ' 项'),
				E('td', { 'class': 'num-col' }, fmtNum(stats.rowRecords)),
				E('td', { 'class': 'num-col' }, fmtNum(stats.rowHits)),
				E('td', { 'class': 'num-col' }, fmtNum(stats.rowBlocks)),
				E('td', { 'class': 'zaudit-report-share-cell' }, '100.0%')
			])
		]) : null;

		var tableCard = E('div', { 'class': 'zaudit-card zaudit-report-table-card' }, [
			E('div', { 'class': 'zaudit-card-head' }, [
				E('div', { 'class': 'zaudit-report-chart-head' }, [
					E('span', {}, '维度明细'),
					E('span', { 'class': 'zaudit-card-sub' },
						dim === 'hour' ? '按时间升序展示 · ' + fmtNum(rows.length) + ' 项' :
						'按命中次数降序 · ' + fmtNum(rows.length) + ' 项' +
						(truncated ? '（已达 48 项上限）' : ''))
				]),
				filterWrap
			]),
			E('div', { 'class': 'zaudit-report-table-wrap' }, [
				E('table', { 'class': 'zaudit-table' }, nonNull([
					E('thead', {}, [ E('tr', {}, [
						E('th', { scope: 'col', 'class': 'num-col' }, '#'),
						E('th', { scope: 'col' }, '维度取值'),
						E('th', { scope: 'col', 'class': 'num-col' }, '聚合记录'),
						E('th', { scope: 'col', 'class': 'num-col' }, '命中次数'),
						E('th', { scope: 'col', 'class': 'num-col' }, '阻断次数'),
						E('th', { scope: 'col' }, '命中占比')
					]) ]),
					E('tbody', {}, tableBody),
					tableFooter
				]))
			]),
			E('div', { 'class': 'zaudit-hint' },
				'点击带下划线的维度取值或条形可下钻查看行为流；小时 / 端口维度支持下钻时以页面提示为准。筛选仅作用于当前表格，不触发新的报表生成，也不会写入操作审计日志。')
		]);

		return E('div', { 'class': 'zaudit-stack zaudit-report-page' }, nonNull([
			hero,
			kpis,
			chartCard,
			traceCard,
			tableCard
		]));
	},

	renderAdmissionTab: function(data) {
		var self = this;
		var adm = data.admission || {};
		var clients = adm.clients || [];
		var byState = function(state) { return clients.filter(function(c) { return c.state === state; }).length; };

		var rows = clients.map(function(c) {
			var st = ADMISSION_STATES[c.state] || [ c.state || '未知', 'zaudit-b-l4' ];
			return E('tr', {}, [
				E('td', {}, E('span', { 'class': 'zaudit-badge ' + st[1] }, st[0])),
				E('td', {}, c.hostname || '-'),
				E('td', { 'class': 'zaudit-mono' }, c.mac || '-'),
				E('td', { 'class': 'zaudit-mono' }, c.ip || '-'),
				E('td', { 'class': 'zaudit-mono' }, c.first_ts ? fmtTime(c.first_ts) : '-'),
				E('td', { 'class': 'zaudit-mono' }, c.last_ts ? fmtTime(c.last_ts) : '-'),
				E('td', { 'class': 'num-col' }, fmtNum(c.hits)),
				E('td', { 'class': 'num-col' }, fmtNum(c.block_hits)),
				E('td', {}, c.top_host || '-')
			]);
		});
		if (!rows.length)
			rows.push(E('tr', {}, [ E('td', { colspan: 9, 'class': 'zaudit-empty' }, '暂无终端活动记录。') ]));

		var kpis = [
			[ '已授权终端', byState('authorized'), 'zaudit-b-tag' ],
			[ '未登记终端', byState('unknown'), 'zaudit-b-warn' ],
			[ '拒绝名单终端', byState('denied'), 'zaudit-b-alert' ],
			[ '准入策略条目', Number(adm.policy_entries || 0), 'zaudit-b-l4' ],
			[ '准入告警事件', Number(adm.admission_events || 0), 'zaudit-b-warn' ]
		].map(function(k) {
			return E('div', { 'class': 'zaudit-kpi' }, [
				E('div', { 'class': 'zaudit-kpi-label' }, k[0]),
				E('div', { 'class': 'zaudit-kpi-val' }, fmtNum(k[1]))
			]);
		});

		return E('div', { 'class': 'zaudit-stack' }, [
			E('div', { 'class': 'zaudit-kpis' }, kpis),
			E('div', { 'class': 'zaudit-card' }, [
				E('div', { 'class': 'zaudit-card-head' }, [
					E('span', {}, '内网准入台账 / 终端接入规范'),
					E('span', { 'class': 'zaudit-card-sub' },
						'观察模式 · 策略条目 ' + fmtNum(adm.authorized_entries) + ' 条授权 · 不主动阻断流量')
				]),
				E('div', { 'class': 'zaudit-table-wrap' }, [
					E('table', { 'class': 'zaudit-table' }, [
						E('thead', {}, [ E('tr', {}, [
							E('th', { scope: 'col' }, '准入状态'),
							E('th', { scope: 'col' }, '终端名'),
							E('th', { scope: 'col' }, 'MAC'),
							E('th', { scope: 'col' }, 'IP'),
							E('th', { scope: 'col' }, '首次出现'),
							E('th', { scope: 'col' }, '最近活动'),
							E('th', { scope: 'col', 'class': 'num-col' }, '命中'),
							E('th', { scope: 'col', 'class': 'num-col' }, '阻断'),
							E('th', { scope: 'col' }, '主要域名')
						]) ]),
						E('tbody', {}, rows)
					])
				]),
				E('div', { 'class': 'zaudit-form-actions' }, [
					E('div', { 'class': 'zaudit-form-actions-left' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button zaudit-btn-ghost',
							click: function() { self.exportText('logs', 'zte-audit-logs.jsonl'); }
						}, '导出审计日志 JSONL')
					])
				]),
				E('div', { 'class': 'zaudit-hint' },
					'在 UCI 中通过 config admission 段落登记 MAC / label / authorized；未登记或被列入拒绝名单的终端会产生准入告警并按 Syslog / Webhook / JSONL 外发。当前保持被动审计与观察模式，不修改或阻断流量；已预留准入维度、台账数据与外发接口，后续可联动 SQM 主机限速、防火墙准入策略与认证 / Portal 流程，强化内网准入与终端接入规范。')
			])
		]);
	},

	renderSettingsTab: function() {
		var self = this;
		var draft = this.ensureDraft();

		var fieldRefs = {};
		var errorEls = {};
		var dirtyBadge = E('span', { 'class': 'zaudit-dirty-badge' }, '');
		var saveBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			click: function() {
				var errors = self.validateSettingsDraft();
				if (Object.keys(errors).length) {
					sync();
					ui.addNotification(null, E('p', '设置校验失败，请修正标红字段后再保存。'), 'danger');
					return;
				}
				self.saveSettings(self.settingsFromDraft());
			}
		}, '保存并应用');
		var resetBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() {
				self.resetDraftFromUci();
				draft = self._draft;
				renderDraftValues();
				sync();
			}
		}, '还原已保存');
		var defaultsBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button zaudit-btn-ghost',
			click: function() {
				var curEnabled = !!self._draft.enabled;
				self._draft = self.settingsToDraft(DEFAULT_SETTINGS);
				self._draft.enabled = curEnabled;
				draft = self._draft;
				renderDraftValues();
				sync();
			}
		}, '恢复默认参数');

		var renderDraftValues = function() {
			Object.keys(fieldRefs).forEach(function(key) {
				var el = fieldRefs[key];
				if (el.type === 'checkbox')
					el.checked = !!draft[key];
				else
					el.value = String(draft[key] == null ? '' : draft[key]);
			});
		};

		var buildField = function(key) {
			var spec = SETTING_FIELDS[key];
			var errEl = E('span', { 'class': 'zaudit-field-error' }, '');
			errorEls[key] = errEl;
			var input = E('input', {
				type: 'number',
				min: String(spec.min),
				max: String(spec.max),
				step: '1',
				value: String(draft[key] == null ? '' : draft[key]),
				input: function(ev) {
					draft[key] = ev.target.value;
					sync();
				},
				change: function(ev) {
					draft[key] = ev.target.value;
					sync();
				}
			});
			fieldRefs[key] = input;
			return E('label', { 'class': 'zaudit-setting' }, [
				E('span', { 'class': 'zaudit-setting-label' }, spec.label),
				E('span', { 'class': 'zaudit-setting-control' }, input),
				E('span', { 'class': 'zaudit-setting-hint' }, spec.hint),
				errEl
			]);
		};

		var toggleField = function(key, label, desc) {
			var cb = E('input', {
				type: 'checkbox',
				checked: draft[key] ? 'checked' : null,
				change: function(ev) {
					draft[key] = ev.target.checked;
					sync();
				}
			});
			fieldRefs[key] = cb;
			return E('label', { 'class': 'zaudit-toggle' }, [
				cb,
				E('span', { 'class': 'zaudit-toggle-text' }, nonNull([
					E('span', { 'class': 'zaudit-toggle-label' }, label),
					desc ? E('span', { 'class': 'zaudit-toggle-desc' }, desc) : null
				]))
			]);
		};

		var textField = function(key) {
			var spec = ENTERPRISE_TEXT_FIELDS[key];
			var input = E('input', {
				type: 'text',
				maxlength: '191',
				placeholder: spec.placeholder || '',
				value: String(draft[key] == null ? '' : draft[key]),
				input: function(ev) { draft[key] = ev.target.value; sync(); },
				change: function(ev) { draft[key] = ev.target.value; sync(); }
			});
			fieldRefs[key] = input;
			return E('label', { 'class': 'zaudit-setting zaudit-setting-text' }, [
				E('span', { 'class': 'zaudit-setting-label' }, spec.label),
				E('span', { 'class': 'zaudit-setting-control' }, input),
				E('span', { 'class': 'zaudit-setting-hint' }, spec.hint)
			]);
		};

		var selectField = function(key, label, options, hint) {
			var sel = E('select', {
				change: function(ev) { draft[key] = ev.target.value; sync(); }
			}, options.map(function(opt) {
				return E('option', {
					value: opt[0],
					selected: String(draft[key]) === opt[0] ? 'selected' : null
				}, opt[1]);
			}));
			fieldRefs[key] = sel;
			return E('label', { 'class': 'zaudit-setting zaudit-setting-text' }, [
				E('span', { 'class': 'zaudit-setting-label' }, label),
				E('span', { 'class': 'zaudit-setting-control' }, sel),
				E('span', { 'class': 'zaudit-setting-hint' }, hint)
			]);
		};

		var intervalWrap = E('div', { 'class': 'zaudit-setting-wrap' }, [
			buildField('persist_interval_sec')
		]);

		var sync = function() {
			var errors = self.validateSettingsDraft();
			Object.keys(SETTING_FIELDS).forEach(function(key) {
				var el = errorEls[key];
				if (!el)
					return;
				if (errors[key]) {
					el.textContent = errors[key];
					el.classList.add('is-visible');
				} else {
					el.textContent = '';
					el.classList.remove('is-visible');
				}
			});
			var dirty = self.draftDirty();
			var hasErr = Object.keys(errors).length > 0;
			dirtyBadge.textContent = self._saving ? '正在保存并重载…' : (dirty ? '有未保存更改' : '已与配置同步');
			dirtyBadge.className = 'zaudit-dirty-badge' + (dirty ? ' is-dirty' : '');
			saveBtn.disabled = !!self._saving || !dirty || hasErr;
			saveBtn.textContent = self._saving ? '保存中…' : '保存并应用';
			resetBtn.disabled = !!self._saving || !dirty;
			defaultsBtn.disabled = !!self._saving;
			Object.keys(fieldRefs).forEach(function(key) {
				if (key !== 'enabled')
					fieldRefs[key].disabled = !!self._saving;
			});
			if (intervalWrap) {
				var on = !!draft.persist;
				intervalWrap.classList.toggle('is-dim', !on);
			}
		};

		renderDraftValues();
		sync();

		return E('div', { 'class': 'zaudit-stack' }, [
			E('div', { 'class': 'zaudit-card' }, [
				E('div', { 'class': 'zaudit-card-head' }, [
					E('span', {}, '引擎与 NPU 协同设置'),
					dirtyBadge
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '采集开关'),
					toggleField('enabled', '启用 NPU 协同行为审计', '关闭态 0 内存 / 内核静态键 NOP；开启后由 NPU/Netfilter 首包提取并回传 ubus。'),
					toggleField('quic_decrypt', 'ARMv8-CE QUIC v1/v2 首包 SNI 解密并反哺 SQM', '受下方速率预算保护，达到预算后跳过解密。'),
					toggleField('log_dns', '记录 DNS 域名查询', '包含局域网、透明劫持与转发 DNS。'),
					toggleField('log_l4', '记录无域名纯 L4 连接', '用于游戏 / P2P 等无法提取域名的连接画像。')
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '性能参数'),
					buildField('quic_budget_pps'),
					buildField('dedup_window_sec'),
					buildField('max_records')
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '断电安全持久化'),
					toggleField('persist', '开启 UBIFS 持久化快照', '重启后恢复最近聚合记录与去重计数；快照硬上限 96 KiB。'),
					intervalWrap
				]),
				E('div', { 'class': 'zaudit-setting-group' }, [
					E('div', { 'class': 'zaudit-setting-group-title' }, '企业对接 / 集中管理'),
					textField('device_id'),
					textField('site_id'),
					toggleField('syslog_enable', 'Syslog UDP 告警外发', '规则命中达到级别阈值时向采集端推送 RFC3164 或结构化 JSONL 消息。'),
					toggleField('syslog_json', 'Syslog 使用 JSONL 结构化格式', '关闭时使用可读文本；JSONL 便于 SIEM 直接解析。'),
					textField('syslog_host'),
					buildField('syslog_port'),
					toggleField('webhook_enable', 'HTTP Webhook 告警推送', '非阻塞连接（300ms 上限），POST application/json，无 TLS/新增依赖。'),
					textField('webhook_url'),
					textField('webhook_token'),
					selectField('alert_min_severity', '外发告警最低级别', ALERT_SEVERITIES,
						'仅达到该级别及以上的规则命中才触发 Syslog / Webhook 外发。'),
					buildField('alert_silence_sec'),
					buildField('export_max_lines')
				]),
				E('div', { 'class': 'zaudit-form-actions' }, [
					E('div', { 'class': 'zaudit-form-actions-left' }, [
						resetBtn,
						defaultsBtn
					]),
					saveBtn
				])
			]),
			E('div', { 'class': 'zaudit-hint' }, '“恢复默认参数”仅重置参数项，不改变当前启用状态；修改后需点击“保存并应用”才会写入 UCI 并重载守护进程。企业对接的 Syslog/Webhook 仅在告警达到级别阈值时外发，采集端需为数字 IP。')
		]);
	},

	workspaceDef: function(tab) {
		var map = {
			stream: { label: '实时行为流', desc: '按命令条筛选条件实时呈现的审计记录明细，可下钻到单条记录' },
			clients: { label: '终端行为画像', desc: '按终端聚合的域名画像、协议构成与风险统计' },
			domains: { label: '热门域名排行', desc: '按域名聚合的访问热度、协议分布与阻断情况' },
			report: { label: '合规报表', desc: '多维度统计报表、图表下钻与合规导出' },
			admission: { label: '终端准入', desc: '终端准入授权台账与状态流转' },
			rules: { label: '规则与告警', desc: '审计规则配置、命中统计与运行日志' },
			settings: { label: '引擎与 NPU 协同设置', desc: '采集引擎参数、持久化与企业对接设置' }
		};

		return map[tab] || { label: '明细工作台', desc: '' };
	},

	buildWorkspacePanel: function(data) {
		if (this.activeTab === 'clients')
			return this.renderClientsTab(data);
		if (this.activeTab === 'domains')
			return this.renderDomainsTab(data);
		if (this.activeTab === 'report')
			return this.renderReportTab(data);
		if (this.activeTab === 'admission')
			return this.renderAdmissionTab(data);
		if (this.activeTab === 'rules')
			return this.renderRulesTab(data);
		if (this.activeTab === 'settings')
			return this.renderSettingsTab();
		return this.renderStreamTab(data);
	},

	buildWorkspaceTabs: function(data) {
		var self = this;
		var st = data.status || {};
		var tabsDef = [
			[ 'stream', '实时行为流', null ],
			[ 'clients', '终端行为画像', data.status && data.status.running ? Number(st.active_clients || 0) : null ],
			[ 'domains', '热门域名排行', null ],
			[ 'report', '合规报表', null ],
			[ 'admission', '终端准入', Number(st.admission_unknown || 0) > 0 ? fmtNum(st.admission_unknown) : null ],
			[ 'rules', '规则与告警', Number(st.rule_alerts || 0) > 0 ? fmtNum(st.rule_alerts) : (Number(st.rules_invalid || 0) > 0 ? '!' : null) ],
			[ 'settings', '引擎与 NPU 协同设置', null ]
		];
		var tabButtons = tabsDef.map(function(t) {
			var active = self.activeTab === t[0];

			return E('button', {
				'type': 'button',
				role: 'tab',
				id: 'zaudit-tab-' + t[0],
				'aria-selected': active ? 'true' : 'false',
				'aria-controls': 'zaudit-panel-' + t[0],
				tabindex: active ? '0' : '-1',
				'class': 'zaudit-tab' + (active ? ' active' : '') + (t[0] === 'rules' && t[2] === '!' ? ' has-warn' : ''),
				click: function() { self.openWorkspace(t[0]); },
				keydown: function(ev) {
					var keys = [ 'stream', 'clients', 'domains', 'report', 'admission', 'rules', 'settings' ];
					var pos = keys.indexOf(self.activeTab);
					var next = -1;

					if (ev.key === 'ArrowRight') next = (pos + 1) % keys.length;
					else if (ev.key === 'ArrowLeft') next = (pos + keys.length - 1) % keys.length;
					else if (ev.key === 'Home') next = 0;
					else if (ev.key === 'End') next = keys.length - 1;
					if (next >= 0) {
						ev.preventDefault();
						self.openWorkspace(keys[next]);
						var nb = self.rootEl && self.rootEl.querySelector('#zaudit-tab-' + keys[next]);

						if (nb)
							nb.focus();
					}
				}
			}, nonNull([
				t[1],
				t[2] != null ? E('span', { 'class': 'zaudit-tab-badge' + (t[2] === '!' ? ' is-warn' : '') }, String(t[2])) : null
			]));
		});

		return E('div', { 'class': 'zaudit-tabs', role: 'tablist', 'aria-label': '明细视图切换' }, tabButtons);
	},

	consoleCtx: function() {
		return {
			host: this,
			fmtNum: fmtNum,
			fmtTime: fmtTime,
			fmtClock: fmtClock,
			fmtCompact: fmtCompact,
			fmtAxis: fmtAxis,
			fmtUptime: fmtUptime,
			buildTrendSvg: buildTrendSvg,
			buildDonutSvg: buildDonutSvg,
			catNames: SQM_CAT_NAMES,
			portHints: REPORT_PORT_HINTS
		};
	},

	/* Publish the measured command bar height so the module rail can
	 * stay anchored right below it while scrolling. */
	syncConsoleMetrics: function() {
		if (!this.rootEl)
			return;
		var bar = this.rootEl.querySelector('.zac-cmdbar');

		if (!bar)
			return;
		var h = Math.round(bar.getBoundingClientRect().height);

		if (h > 0)
			this.rootEl.style.setProperty('--zac-cmdbar-h', h + 'px');
	},

	openModule: function(key) {
		if (!key || this.consoleModule === key)
			return;
		this.consoleModule = key;
		this._sig = '';
		this.refreshDomOnly();
		this.refreshView(true);
	},

	openWorkspace: function(tab) {
		var prevMod = this.consoleModule;
		this.consoleModule = 'workspace';
		if (prevMod === 'workspace' && this.activeTab === tab) {
			this.refreshDomOnly();
			return;
		}
		this.activeTab = tab;
		if (tab === 'rules')
			this.ensureRulesDraft();
		this._sig = '';
		this.refreshDomOnly();
		this.refreshView(true);
	},

	drillToStream: function(patch) {
		this.consoleModule = 'workspace';
		this.activeTab = 'stream';
		this.applyFilter(patch);
	},

	drillProto: function(proto) {
		this.drillToStream({ proto: proto });
	},

	drillDomain: function(host) {
		this.drillToStream({ q: host });
	},

	drillClient: function(mac) {
		this.drillToStream({ mac: mac });
	},

	drillAction: function(action) {
		this.drillToStream({ action: action });
	},

	drillPort: function(port) {
		this.drillToStream({ q: String(port || '') });
	},

	workspaceBadge: function(tab, st) {
		switch (tab) {
		case 'clients':
			return st && st.running ? Number(st.active_clients || 0) : null;
		case 'rules':
			return Number(st.rule_alerts || 0) > 0 ? fmtNum(st.rule_alerts)
				: (Number(st.rules_invalid || 0) > 0 ? '!' : null);
		case 'admission':
			return Number(st.admission_unknown || 0) > 0 ? fmtNum(st.admission_unknown) : null;
		default:
			return null;
		}
	},

	notifyDraftPending: function() {
		ui.addTimeLimitedNotification(null,
			E('p', '引擎设置页有未保存的更改，请先保存或还原后再切换审计总开关。'), 3000, 'notice');
	},

	buildDom: function(data) {
		if (!data)
			data = emptyData({ running: 0, enabled: 0 });
		this.lastData = data;
		var st = data.status || {};
		var sid = resolveAuditSection(false);
		var uciEnabled = uci.get('zte_audit', sid, 'enabled') === '1';

		this.uciEnabled = uciEnabled;
		this.exportMaxLines = Number(st.export_max_lines || 256);

		var alerts = this.computeAlerts(data);
		var ctx = this.consoleCtx();

		var alertEl = alerts.length ? E('div', { 'class': 'zaudit-alerts', 'aria-live': 'polite' }, alerts.map(function(a) {
			return E('div', { 'class': 'zaudit-alert is-' + a.level }, nonNull([
				E('span', { 'class': 'zaudit-alert-mark', 'aria-hidden': 'true' }),
				E('div', { 'class': 'zaudit-alert-body' }, [
					E('div', { 'class': 'zaudit-alert-title' }, a.title),
					E('div', { 'class': 'zaudit-alert-detail' }, a.detail)
				]),
				a.action ? E('button', {
					'type': 'button',
					'class': 'cbi-button zaudit-alert-action',
					click: a.action
				}, a.actionLabel || '处理') : null
			]));
		})) : null;

		var modTitle, modDesc, content;

		if (this.consoleModule === 'workspace') {
			var ws = this.workspaceDef(this.activeTab);

			modTitle = ws.label;
			modDesc = ws.desc;
			content = E('div', { 'class': 'zac-workspace' }, [
				this.buildWorkspaceTabs(data),
				E('div', {
					'class': 'zaudit-panel',
					role: 'tabpanel',
					id: 'zaudit-panel-' + this.activeTab,
					'aria-labelledby': 'zaudit-tab-' + this.activeTab
				}, [ this.buildWorkspacePanel(data) ])
			]);
		} else {
			var info = zconsole.moduleInfo(this.consoleModule) ||
				{ label: '控制台', desc: '' };

			modTitle = info.label;
			modDesc = info.desc;
			content = zconsole.renderModule(ctx, data);
		}

		var modhead = E('div', { 'class': 'zac-modhead' }, [
			E('div', { 'class': 'zac-modhead-main' }, [
				E('h2', { 'class': 'zac-modhead-title' }, modTitle),
				E('div', { 'class': 'zac-modhead-desc' }, modDesc)
			])
		]);

		return E('div', { 'class': 'zaudit-root zac-root' + (this._loading ? ' is-loading' : '') }, [
			E('div', { 'class': 'zac-shell' }, nonNull([
				zconsole.renderCommandBar(ctx, data),
				alertEl,
				E('div', { 'class': 'zac-body' }, [
					zconsole.renderNav(ctx, data),
					E('div', { 'class': 'zac-stage' }, [ modhead, content ])
				])
			]))
		]);
	},

	applyRootDom: function(nextRoot) {
		if (!this.rootEl || !nextRoot)
			return;
		var state = captureUiState(this.rootEl);
		dom.content(this.rootEl, Array.from(nextRoot.childNodes));
		this.rootEl.classList.toggle('is-loading', !!this._loading);
		restoreUiState(this.rootEl, state);
		this.attachInteractions();
	},

	refreshDomOnly: function() {
		if (!this.rootEl)
			return;
		var data = this.lastData || emptyData({ running: 0, enabled: 0 });
		this.applyRootDom(this.buildDom(data));
	},

	dataSignature: function(data) {
		return JSON.stringify({
			state: [ this.consoleModule, this.rankDim, this.activeTab, this.page, this.pageSize,
				 this.filterMac, this.filterProto, this.filterAction, this.filterQuery,
				 this.filterWindow, this.filterSort, this.overviewWindow, this.trendMode,
				 this.logScope, this.reportDim, this.reportWindow,
				 this._lastError, this._saving, this._loading ],
			data: data
		});
	},

	attachInteractions: function() {
		if (!this.rootEl || !this.lastData)
			return;
		this.syncConsoleMetrics();
		if (typeof ResizeObserver !== 'undefined') {
			if (this._barObserver) {
				try { this._barObserver.disconnect(); } catch (e) {}
				this._barObserver = null;
			}
			var bar = this.rootEl.querySelector('.zac-cmdbar');
			if (bar) {
				var self = this;
				this._barObserver = new ResizeObserver(function() {
					self.syncConsoleMetrics();
				});
				this._barObserver.observe(bar);
			}
		}
		if (this.consoleModule === 'workspace') {
			if (this.activeTab === 'report') {
				var reportChart = this.rootEl.querySelector('[data-role="report-chart"]');

				if (reportChart)
					attachReportChartInteractions(reportChart, this);
				this.applyReportFilter();
			}
			return;
		}
		if (this.consoleModule === 'dashboard' || this.consoleModule === 'traffic') {
			var chart = this.rootEl.querySelector('.zac-chart');
			var summary = this.lastData.summary;

			if (chart && summary)
				attachChartInteractions(chart, summary);
			var donut = this.rootEl.querySelector('[data-role="donut"]');

			if (donut && summary)
				attachDonutInteractions(donut, summary, this._donutLegendRows || []);
		}
	},

	refreshView: function(force) {
		var self = this;
		if (this._inFlight && !force)
			return Promise.resolve();
		var gen = ++this._reqGen;
		this._inFlight = true;
		this._loading = true;
		this.setLoadingUi(true);
		return this.fetchLive().then(function(data) {
			if (gen !== self._reqGen)
				return;
			self._inFlight = false;
			self._loading = false;
			self._lastError = null;
			self.lastUpdated = Date.now();
			var sig = self.dataSignature(data);
			if (sig === self._sig && self.rootEl) {
				self.lastData = data;
				self.setLoadingUi(false);
				self.updateClock();
				return;
			}
			self._sig = sig;
			self.lastData = data;
			if (self.rootEl) {
				self.applyRootDom(self.buildDom(data));
				self.setLoadingUi(false);
				self.updateClock();
			}
		}).catch(function(err) {
			if (gen !== self._reqGen)
				return;
			self._inFlight = false;
			self._loading = false;
			self._lastError = (err && err.message) ? err.message : String(err);
			self.lastUpdated = Date.now();
			self._sig = '';
			if (self.rootEl) {
				self.setLoadingUi(false);
				self.refreshDomOnly();
			}
		});
	},

	render: function(data) {
		var self = this;
		this.lastData = data;
		this.lastUpdated = Date.now();
		this.rootEl = this.buildDom(data);
		activeAuditView = this;
		bindGlobalAuditHandlers();
		this.startClock();
		this.attachInteractions();

		poll.add(function() {
			if (!self.rootEl || !document.body.contains(self.rootEl))
				return Promise.resolve();
			if (!self.autoRefresh || self._saving || document.hidden)
				return Promise.resolve();
			if (hasOpenAuditModal())
				return Promise.resolve();
			if (self.consoleModule === 'workspace') {
				if (self.activeTab === 'settings' || self.activeTab === 'report')
					return Promise.resolve();
				if (self.activeTab === 'rules' && self.rulesDirty())
					return Promise.resolve();
			}
			/* Do not redraw under a hovered chart; the tooltip would flicker. */
			if (self.rootEl.querySelector('.zac-chart:hover, [data-role="report-chart"]:hover'))
				return Promise.resolve();
			var ae = document.activeElement;
			if (ae && (/^(INPUT|SELECT|TEXTAREA)$/.test(ae.tagName) || ae.isContentEditable))
				return Promise.resolve();
			return self.refreshView(false);
		}, 5);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, '网络行为审计控制台'),
			this.rootEl
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});

function fmtUptime(sec) {
	var s = Number(sec || 0);
	if (s < 60)
		return s + ' 秒';
	if (s < 3600)
		return Math.floor(s / 60) + ' 分 ' + (s % 60) + ' 秒';
	var h = Math.floor(s / 3600);
	var m = Math.floor((s % 3600) / 60);
	if (h < 24)
		return h + ' 小时 ' + m + ' 分';
	return Math.floor(h / 24) + ' 天 ' + (h % 24) + ' 小时';
}
