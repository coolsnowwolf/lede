'use strict';
/*
 * Host harness for the luci.zmesh RoomPON methods (roompon_query,
 * roompon_call, roompon_result, roompon_apply) and of switching Mesh off with
 * RoomPON on, against a fake zmesh-ctl. Run by
 * tests/test_roompon_rpc.sh.
 *
 *   ucode tests/test_roompon_rpc.uc <luci.zmesh stub> <dir>
 */
import { readfile, unlink, writefile } from 'fs';

const m = loadfile(ARGV[0])()['luci.zmesh'];
const D = ARGV[1];
let fails = 0;

function check(c, what) {
	print((c ? 'ok    ' : 'FAIL  ') + what + '\n');
	if (!c) fails++;
}

function last_args() {
	return trim(readfile(D + '/ctl.args') || '');
}

/* the JSON zmesh-ctl got after "mod-call zte_oem" */
function last_params() {
	const a = last_args();
	const i = index(a, 'mod-call zte_oem ');
	return i < 0 ? null : json(substr(a, i + 17));
}

function reply(txt) {
	writefile(D + '/ctl.reply', txt);
}

reply('{"jsonrpc":"2.0","result":{"status":0,"data":{"listening":true}}}');
let r = m.roompon_query.call({ args: { op: 'status' } });
check(r.status == 0 && r.data.listening == true, 'query status: answer passed on');
check(last_params()?.op == 'status' && length(last_params()) == 1, 'query status: zmesh-ctl mod-call zte_oem {op}');

r = m.roompon_query.call({ args: { op: 'reboot', args: { mac: 'x', confirm: 'reboot' } } });
check(r.status == 3, 'query: a write op is refused (read ACL)');
r = m.roompon_call.call({ args: { op: 'status' } });
check(r.status == 3, 'call: only the slave ops');
r = m.roompon_call.call({ args: { op: 'nosuch' } });
check(r.status == 3, 'call: unknown op refused');
r = m.roompon_call.call({ args: { op: 'reset', args: { mac: 'x', confirm: 'reset' } } });
check(r.status == 3, 'call: reset (factory reset) not offered to LuCI');
r = m.roompon_call.call({ args: { op: 'push', args: { mac: 'x' } } });
check(r.status == 3, 'call: push (raw frames) not offered to LuCI');

reply('{"jsonrpc":"2.0","result":{"status":0,"ticket":5}}');
r = m.roompon_call.call({ args: { op: 'clients', args: { mac: 'aa:bb:cc:dd:ee:ff', op: 'reboot' } } });
check(r.ticket == 5, 'call clients: ticket passed on');
let a = last_params();
check(a.op == 'clients' && a.mac == 'aa:bb:cc:dd:ee:ff', 'call: args go along, op cannot be overridden');

reply('{"jsonrpc":"2.0","result":{"status":0,"pending":true}}');
r = m.roompon_result.call({ args: { ticket: 5 } });
check(r.pending == true && last_params()?.op == 'result' && last_params()?.ticket == 5, 'result: ticket asked for');
r = m.roompon_result.call({ args: {} });
check(r.status == 2, 'result without a ticket refused');

writefile(D + '/rp/1.json', '{"big":"x"}');
reply(sprintf('{"jsonrpc":"2.0","result":{"status":0,"file":"%s/rp/1.json"}}', D));
r = m.roompon_result.call({ args: { ticket: 6 } });
check(r.status == 0 && r.data.big == 'x' && readfile(D + '/rp/1.json') == null,
	'big answer read from its file, the file removed');
reply(sprintf('{"jsonrpc":"2.0","result":{"status":0,"file":"%s/rp/../ctl.reply"}}', D));
r = m.roompon_result.call({ args: { ticket: 6 } });
check(r.status == 9 && r.data == null, 'answer file outside the RoomPON dir refused');
reply('{"jsonrpc":"2.0","error":{"code":-32601,"message":"no such module"}}');
r = m.roompon_query.call({ args: { op: 'list' } });
check(r.status == 9 && r.error == 'no such module', 'zmeshd error passed on as status 9');
reply('{"jsonrpc":"2.0","error":{"code":-32002,"message":"management-only mode (Mesh off)"}}');
r = m.get_dashboard.call({ args: {} });
check(r.service_running == false, 'dashboard: a management-only zmeshd is not a running Mesh');

/* zmeshd service: run <call> with this RoomPON state, return the commands */
function service_calls(mark, section, sock, fn) {
	writefile(D + '/etc/zmesh', "config zmesh 'global'\n\toption enabled '1'\n\toption role 'controller'\n" +
		(section || ''));
	unlink(D + '/mark');
	if (mark)
		writefile(D + '/mark', '');
	unlink(D + '/sock');
	if (sock)
		writefile(D + '/sock', '');
	global.calls = [];
	const res = fn();
	return { res, cmds: join('\n', filter(global.calls, (c) => index(c, '/etc/init.d/zmeshd') >= 0)) };
}
const ON = "config roompon 'roompon'\n\toption enabled '1'\n";
const OFF = "config roompon 'roompon'\n\toption enabled '0'\n";
const NOOPT = "config roompon 'roompon'\n";
const mesh_off = () => m.save_quick.call({ args: { payload: { enabled: false, ssid: 'Mesh-Test' } } });
const apply = () => m.roompon_apply.call({ args: {} });

let s = service_calls(true, ON, true, mesh_off).cmds;
check(index(s, 'zmeshd enable ') >= 0 && index(s, 'zmeshd restart') >= 0 && index(s, 'disable') < 0,
	'Mesh off, RoomPON on: zmeshd stays enabled');
for (let c in [ [ true, OFF, 'off' ], [ true, NOOPT, 'without the option' ], [ true, null, 'not configured' ], [ false, ON, 'not built in' ] ]) {
	s = service_calls(c[0], c[1], true, mesh_off).cmds;
	check(index(s, 'zmeshd disable') >= 0 && index(s, 'zmeshd stop') >= 0 && index(s, 'restart') < 0,
		'Mesh off, RoomPON ' + c[2] + ': zmeshd disabled and stopped');
}
s = service_calls(true, ON, false, apply);
check(s.res.enabled == true && index(s.cmds, 'zmeshd enable ') >= 0 && index(s.cmds, 'zmeshd reload') >= 0,
	'apply: RoomPON on, zmeshd not running: enabled and started');
s = service_calls(true, ON, true, apply);
check(s.res.enabled == true && s.cmds == '', 'apply: a running zmeshd is left to its trigger');
s = service_calls(true, OFF, false, apply);
check(s.res.enabled == false && s.cmds == '', 'apply: RoomPON off: nothing started');

/* The wireless backhaul needs an optional package */
const policy = (mode) => m.save_advanced.call({ args: { payload: { backhaul_mode: mode } } });
const have = () => m.get_config.call({ args: {} });
service_calls(false, null, false, () => {
	check(have().backhaul_available === false, 'backhaul: package missing is shown');
	const r = policy('auto');
	check(r.ok === false && index(r.error, 'zmesh-backhaul') >= 0 && have().backhaul_mode == 'wired',
		'backhaul: auto refused without the package');
	check(policy('wired').ok !== false, 'backhaul: other settings can be saved');
	writefile(D + '/backhaul', '');
	check(have().backhaul_available === true && policy('auto').ok !== false && have().backhaul_mode == 'auto',
		'backhaul: auto with the package');
	unlink(D + '/backhaul');
	check(policy('auto').ok !== false, 'backhaul: package removed later, the rest can still be saved');
	return {};
});

print(fails + ' failure(s)\n');
exit(fails ? 1 : 0);
