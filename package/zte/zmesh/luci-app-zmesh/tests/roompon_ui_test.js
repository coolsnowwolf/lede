// Loads view/zmesh/roompon.js with stubbed LuCI classes: the luci.zmesh
// RoomPON calls (tickets, errors), resultBody, and that no slave-supplied
// text reaches E() as HTML.
// Run: node package/fxfall/zmesh/luci-app-zmesh/tests/roompon_ui_test.js \
//        package/fxfall/zmesh/luci-app-zmesh/htdocs/luci-static/resources/view/zmesh/roompon.js
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
globalThis.window = globalThis;
let fails = 0;
const check = (c, w) => { console.log((c ? 'PASS ' : 'FAIL ') + w); if (!c) fails++; };
const seen = [];
const L = { env: {} };
let answers = {};	// method -> function(args) -> reply
const rpc = { declare(o) { return function(...a) {
	seen.push({ object: o.object, method: o.method, nobatch: o.nobatch, args: a });
	const f = answers[o.method];
	return Promise.resolve(f ? f(a) : {});
}; } };
const E = (tag, attr, kids) => ({ tag, attr, kids });
const view = { extend: o => o };
const ui = { hideModal() {} };
const uciSec = {};	// section name -> type
const uci = { load: () => Promise.resolve(), get: (c, s) => uciSec[s] || null,
	add(c, t, n) { uciSec[n] = t; } };
L.resolveDefault = (p, d) => Promise.resolve(p).catch(() => d);
const load = (rpcImpl, uiImpl, tr) => new Function('view', 'dom', 'form', 'poll', 'rpc', 'uci', 'ui', 'L', 'E', '_',
	src.replace(/return view\.extend\(/, 'globalThis.__x = { callClients, callStatus, callList, callInfo, callRadio, callUpgrade, uplinkRow }; return view.extend('))(
	view, {}, {}, {}, rpcImpl, uci, uiImpl, L, E, tr || (s => s));

(async () => {
	const mod = load(rpc, ui);
	const exp = globalThis.__x;

	answers = {
		roompon_query: a => a[0] === 'list' ? { status: 0, data: { slaves: [ { mac: 'm' } ] } } :
			{ status: 0, data: { listening: true } },
		roompon_call: a => ({ status: 0, ticket: 7 }),
	};
	let polls = 0;
	answers.roompon_result = a => (++polls < 3 ? { status: 0, pending: true } :
		{ status: 0, data: { ok: true, via: 'zscp', t: a[0] } });

	seen.length = 0;
	const st = await exp.callStatus();
	check(seen[0].object === 'luci.zmesh' && seen[0].method === 'roompon_query' &&
		seen[0].args[0] === 'status' && !seen[0].nobatch && st.listening === true,
		'status: roompon_query op status, batched, data returned');
	const lst = await exp.callList();
	check(Array.isArray(lst) && lst[0].mac === 'm', 'list: the slaves array');
	seen.length = 0;
	const r = await exp.callClients('aa:bb:cc:dd:ee:ff');
	check(seen[0].method === 'roompon_call' && seen[0].nobatch === true && seen[0].args[0] === 'clients' &&
		seen[0].args[1].mac === 'aa:bb:cc:dd:ee:ff', 'clients: roompon_call, nobatch, mac passed');
	check(polls === 3 && r.ok === true && r.t === 7 && seen.filter(s => s.method === 'roompon_result').length === 3,
		'ticket polled until the answer is in');
	seen.length = 0;
	answers.roompon_call = a => ({ status: 0, data: { ok: true } });
	await exp.callRadio('aa:bb:cc:dd:ee:ff', 'ALL');
	check(seen[0].args[1].radio === 'ALL' && seen.length === 1, 'radio: args passed, no ticket no poll');
	await exp.callUpgrade('m', '/tmp/x', true, 'upgrade');
	check(JSON.stringify(seen[1].args[1]) === JSON.stringify({ mac: 'm', path: '/tmp/x', autoreboot: true, confirm: 'upgrade' }),
		'upgrade: all four args');
	answers.roompon_call = a => ({ status: 6, data: { error: 'needs confirm "reboot"' } });
	let err = null;
	try { await exp.callUpgrade('m'); } catch (e) { err = e; }
	check(err && err.status === 6 && /confirm/.test(err.message), 'a refusal rejects with its reason');
	answers.roompon_call = a => ({ status: 4 });
	err = null;
	try { await exp.callClients('m'); } catch (e) { err = e; }
	check(err && err.message === 'Not found', 'a bare status rejects with the ubus status text');

	/* load() adds the section for a config from before RoomPON, once */
	await mod.load();
	check(uciSec.roompon === 'roompon', 'load: missing zmesh.roompon section added');
	uciSec.roompon = 'kept';
	await mod.load();
	check(uciSec.roompon === 'kept', 'load: an existing section is left alone');

	const flat = o => JSON.stringify(o);

	/* long module messages: the text in roompon.c, translated in zmesh.po */
	const path = require('path'), top = path.join(__dirname, '../..');
	const csrc = fs.readFileSync(path.join(top, 'zmesh/src/modules/zte_roompon/roompon.c'), 'utf8')
		.replace(/"\s*\\?\n\s*"/g, '');
	const po = fs.readFileSync(path.join(top, 'luci-app-zmesh/po/zh_Hans/zmesh.po'), 'utf8');
	const msgs = [ /"(event 44 is not in [^"]*)"/, /"(timeout: a G1615 [^"]*)"/ ].map(re => (csrc.match(re) || [])[1]);
	check(msgs.every(m => m && po.includes('msgid "' + m + '"\nmsgstr "') && !po.includes('msgid "' + m + '"\nmsgstr ""')),
		'perf messages of the module have a zh_Hans translation');
	const zh = load(rpc, { hideModal() {}, showModal(t, k) { zh.last = k; } }, s => s === msgs[0] || s === msgs[1] ? '译文' : s);
	await zh.showResult('t', Promise.reject(new Error(msgs[0])));
	check(flat(zh.last).includes('调用失败：译文'), 'perf refused: the translated reason is shown');
	check(flat(zh.resultBody({ ok: false, error: msgs[1] })).includes('从光猫未应答：译文'),
		'perf timeout: the translated reason is shown');
	const row = s => flat(mod.renderTable([ Object.assign({ mac: 'm', registered: true }, s) ], {}, {}, null));
	check(row({ online: false, rebooting: true }).includes('重启中') && !row({ online: false, rebooting: true }).includes('离线') &&
		row({ online: false, rebooting: false }).includes('离线') && row({ online: true }).includes('在线'),
		'state badge: rebooting, offline, online');
	const body = flat(mod.resultBody({ ok: true, via: 'zscp', cmd: 'GET_EX_STA_INFO', mf_partial: true,
		mf_partial_list: [{ MAC: 'A1' }], mf: { error: 'x' }, response: { result: {} } }));
	check(body.includes('MF 只返回了部分终端列表（1 个）') && body.includes('MF 返回的部分终端列表') &&
		body.includes('A1'), 'resultBody shows mf_partial and the MF partial list');
	const up = flat(exp.uplinkRow({ reason: 'RECEIVE_OPTICAL_POWER', power: '-23.10',
		threshold: '-22.00-0.00', time: 1, count: 2 }));
	check(up.includes('收光功率') && up.includes('-23.10 dBm') && up.includes('共 2 次'),
		'uplinkRow: RX reason, power, count');

	// Slave-supplied text must never reach E() as a scalar (LuCI sets
	// innerHTML for those).
	const X = '<img src=x onerror=alert(1)>';
	const leaks = [];
	const walk = (n, where) => {
		if (Array.isArray(n)) { n.forEach(c => walk(c, where)); return; }
		if (!n || typeof n !== 'object') return;
		if (typeof n.kids === 'string' && n.kids.includes(X)) leaks.push(where + ': <' + n.tag + '> ' + n.kids);
		walk(n.kids, where);
	};
	const modals = [];
	const ui2 = { hideModal() {}, showModal(t, kids) { modals.push(kids); }, addNotification(t, kids) { modals.push(kids); } };
	const hostileInfo = {
		ip: X, registered: true, mf: true, zscp: true, region_code: X,
		report: { DeviceType: X, Manufacturer: X, SN: X, HardwareVersion: X, SoftwareVersion: X,
			UpLinkType: X, SupportedUniPorts: X },
		sfu_info: { CpuPercent: X, MemPercent: X },
		stations: { [X]: { Interface: X, PowerLevel: X, downLinkNegotiationRate: X, upLinkNegotiationRate: X } },
		alarms_active: [ { eventName: X, parameters: { a: X } } ],
		uplink_pon: { r: { reason: X, power: X, threshold: X, time: 1, count: 2 } },
		alarms: [ { time: 1, event: 30, eventName: X, body: X } ],
		perf: { [X]: { time: 1, len: X, gpb_hex: X } },
		upgrade: { state: X, time: 1, result: X, status: X, message: X }
	};
	const hostileRes = { ok: false, via: X, error: X, mf: { error: X }, response: { r: X },
		mf_partial: true, mf_partial_list: [ X ] };
	const rpc2 = { declare(o) { return function(...a) {
		if (o.method === 'roompon_query')
			return Promise.resolve({ status: 0, data: a[0] === 'info' ? hostileInfo : {} });
		return Promise.resolve({ status: 0, data: hostileRes });
	}; } };
	const mod2 = load(rpc2, ui2);
	walk(mod2.renderTable([ { mac: 'aa:bb:cc:dd:ee:ff', DeviceType: X, SN: X, SoftwareVersion: X, ip: X,
		registered: true, online: true, mf: true, alarms_active: 1 } ],
		{ onus: [ { sn: X, onu_id: 1, state: X } ] }, {}, null), 'renderTable');
	walk(mod2.resultBody(hostileRes), 'resultBody');
	walk(mod2.resultBody({ ok: false, via: X, error: X, maybe_done: true }), 'resultBody (no answer)');
	walk(globalThis.__x.uplinkRow({ reason: X, power: X, threshold: X, time: 1, count: 2 }), 'uplinkRow');
	mod2.openDetails({ mac: 'aa:bb:cc:dd:ee:ff' }, { allow_mf_set: true });
	mod2.showResult('t', Promise.resolve(hostileRes));
	setTimeout(() => {
		modals.forEach((m, i) => walk(m, 'modal ' + i));
		check(modals.length >= 3, 'details and result dialogs rendered (' + modals.length + ')');
		check(leaks.length === 0, 'no slave-supplied text set as HTML' +
			(leaks.length ? ':\n  ' + leaks.join('\n  ') : ''));
		console.log(fails + ' failure(s)');
		process.exit(fails ? 1 : 0);
	}, 100);
})();
