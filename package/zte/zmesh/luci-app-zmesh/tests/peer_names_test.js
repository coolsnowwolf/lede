// LuCI renders a string passed as an E() child or as a ui.showModal() title as
// HTML, and the entries of an array as text. Runs the zmesh and FTTR views
// with recorded calls and fails if a name sent by a client, node or slave ONU
// or the address of a node takes the HTML path.
// Run: node package/fxfall/zmesh/luci-app-zmesh/tests/peer_names_test.js
'use strict';
const fs = require('fs');
const path = require('path');
const pkg = path.join(__dirname, '..', '..', '..', '..');
const res = 'htdocs/luci-static/resources';
const NAME = 'PEERNAME';
const NODE_IP = '192.0.2.2';
const fromPeer = s => s.includes(NAME) || s.includes(NODE_IP);

String.prototype.format = function(...a) { return this.replace(/%[sd]/g, () => a.shift()); };

let seen, html;

// Accepts any property access or call, for the parts of LuCI not under test.
function stub() {
	return new Proxy(function() {}, {
		get: (t, k) => (k === 'then' || typeof k === 'symbol') ? undefined : stub(),
		set: () => true,
		apply: () => stub(),
		construct: () => stub()
	});
}

function check(where, child) {
	if (typeof child === 'function')
		return;
	if (Array.isArray(child))
		child.forEach(c => { if (typeof c === 'string' && fromPeer(c)) seen++; });
	else if (typeof child === 'string' && fromPeer(child))
		html.push(where + ': ' + child);
}

function E(tag, attrs, children) {
	if (arguments.length === 2 && (typeof attrs !== 'object' || Array.isArray(attrs) || attrs.isNode))
		[ attrs, children ] = [ {}, attrs ];
	check('<' + tag + '>', children);
	const node = { isNode: true, attrs: attrs || {}, style: {}, value: '', children,
		classList: { add() {}, remove() {}, toggle() {} },
		addEventListener() {}, appendChild(c) { return c; }, setAttribute() {}, getAttribute: () => '',
		querySelector: () => null, querySelectorAll: () => [] };
	return node;
}

const ui = {
	showModal(title, children) { check('modal title', title); check('modal body', children); },
	hideModal() {},
	createHandlerFn: (ctx, fn) => fn,
	addTimeLimitedNotification() {},
	addNotification() {}
};
const JSONMap = function() {
	return { section: () => ({ option: () => ({ value() {}, depends() {} }) }),
		render: () => Promise.resolve(E('div', {}, [])) };
};
const env = {
	E, ui, _: s => s, L: Object.assign(() => '', { bind: (f, t) => f.bind(t), resource: s => s, url: s => s,
		resolveDefault: p => Promise.resolve(p) }),
	view: { extend: o => o }, baseclass: { extend: o => o },
	rpc: { declare: () => () => Promise.resolve({ ok: true }) },
	form: { JSONMap }, dom: stub(), poll: stub(), uci: stub(), fs: stub(), request: stub(),
	document: { getElementById: () => ({}), createElement: () => E('x', {}), createTextNode: s => s,
		createElementNS: () => E('svg', {}), querySelector: () => null, body: stub(), head: stub() },
	window: { setTimeout() {}, clearTimeout() {}, location: {}, addEventListener() {} }
};

function load(file, api) {
	const src = fs.readFileSync(path.join(pkg, file), 'utf8');
	const e = Object.assign({}, env, { api });
	return new Function(...Object.keys(e), src)(...Object.values(e));
}

let failed = 0;
async function run(name, fn) {
	seen = 0;
	html = [];
	await fn();
	const ok = !html.length && seen > 0;
	if (!ok)
		failed++;
	console.log((ok ? 'PASS ' : 'FAIL ') + name + (seen ? '' : ' (name never rendered as text)'));
	html.forEach(h => console.log('     as HTML in ' + h));
}

(async () => {
	const zapi = load(`fxfall/zmesh/luci-app-zmesh/${res}/zmesh/api.js`);
	const nodes = load(`fxfall/zmesh/luci-app-zmesh/${res}/view/zmesh/nodes.js`, zapi);
	const over = load(`fxfall/zmesh/luci-app-zmesh/${res}/view/zmesh/overview.js`, zapi);
	const fapi = load(`zte/luci-app-zte-fttr/${res}/zte-fttr/api.js`);
	const fttr = load(`zte/luci-app-zte-fttr/${res}/view/zte-fttr/overview.js`, fapi);

	const client = { mac: '02:00:00:00:00:01', ip: '192.0.2.10', hostname: NAME, signal: -50 };
	const radio = { band: '5g', channel: NAME, htmode: NAME, txpower_label: NAME,
		supported_channels: [ NAME ], supported_htmodes: [ NAME ] };
	const node = { node_id: 'n1', ip: NODE_IP, hostname: NAME, model: NAME, vendor: NAME, fw_ver: NAME,
		role: 'agent', proto: 'owrt-ubus', online: true, radios: [ radio ], clients: [ client ], capabilities: {} };
	const onu = { onu_id: 1, sn: NAME, display_name: NAME, model: NAME, state: 'O5',
		online: true, distance_m: 1, unis: [] };

	await run('zmesh client dialog', () => zapi.openClientActionModal(client, node, [ node ]));
	await run('zmesh adopt dialog', () => zapi.openAgentlessAdoptModal({ title: NAME }));
	await run('zmesh confirm dialog', () => zapi.confirmModal(NAME, NAME));
	await run('zmesh node details', () => over.showNodeDetailModal(node, null, [ node ]));
	await run('zmesh signal tuning', () => nodes.openSignalPowerModal(node, {}, null));
	await run('zmesh node settings', () => nodes.openNodeEditor(node, {}, null));
	await run('zmesh node upgrade', () => nodes.openUpgradeModal(node, null));
	await run('zmesh node list', () => nodes.renderBody([ { nodes: [ node ] }, {} ], null));
	await run('zmesh node command', () => nodes.sendNodeCmd(node, 'locate', NAME, null));
	await run('zmesh overview', () => over.renderContent({ enabled: true, role: 'controller', nodes: [ node ],
		rogue_dhcp_alerts: [ { vendor: NAME, port: NAME, hint: NAME } ], pair_conflict_mac: NAME }, null));
	await run('fttr slave dialog', () => fttr.openOnuModal(onu, null));
	await run('fttr confirm dialog', () => fapi.confirmModal(NAME, NAME));
	await run('fttr slave list', () => fttr.renderBody({ supported: true, onus: [ onu ] }, null));

	process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
