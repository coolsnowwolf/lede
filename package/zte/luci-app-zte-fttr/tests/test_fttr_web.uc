'use strict';
/*
 * Host harness for the slave web address in luci.zte_fttr.
 * Run by tests/test_fttr_web.sh (stub with fixture paths, fake bus_call and
 * the helpers exported in global.__t).
 *
 *   ucode tests/test_fttr_web.uc <stub luci.zte_fttr> <fixture dir> <writable config dir>
 */
import { cursor } from 'uci';
import { readfile } from 'fs';

const dir = ARGV[1];
const fttr = json(readfile(`${dir}/fttr_status.json`));
global.__confdir = `${dir}/config`;
global.__fake_bus = function(obj, method) {
	return (obj == 'zte.fttr' && method == 'status') ? fttr : null;
};
global.system = function() { return 0; };

loadfile(ARGV[0])();
const t = global.__t;
let fails = 0;
function check(name, got, want) {
	if (got == want)
		print(`ok   ${name}\n`);
	else {
		print(`FAIL ${name}: got ${got} want ${want}\n`);
		fails++;
	}
}

check('la_add', t.mac_la_add('00:00:5e:00:53:10', 8), '02:00:5e:00:53:18');
check('la_add carry', t.mac_la_add('00:00:5e:ff:ff:fc', 8), '02:00:5e:00:00:04');

const uci = cursor(global.__confdir);
uci.load('zte_fttr');
let mgmt = t.mgmt_config(uci);
let so = t.slaves_of(uci, mgmt, fttr.onus);
const s = {};
for (let x in so.slaves)
	s[x.sn] = x;

check('arp-only lan', s.TSTA00000001?.lan_address, '192.0.2.47');
check('arp-only web', s.TSTA00000001?.web?.ip, '192.0.2.47');
check('arp-only path', s.TSTA00000001?.web?.path, '/cgi-bin/luci/');
check('arp-only mgmt kept', s.TSTA00000001?.mgmt_state, 'provisioned');
check('duid lan', s.TSTA00000002?.lan_address, '192.0.2.66');
check('duid source', s.TSTA00000002?.web?.source, 'lan-duid');
check('duid mgmt address', s.TSTA00000002?.address, '198.51.100.20');
check('mgmt web', s.TSTA00000003?.web?.ip, '198.51.100.30');
check('mgmt source', s.TSTA00000003?.web?.source, 'mgmt');
check('stock web', s.TSTB00000004?.web?.ip, '192.0.2.34');
check('stock path', s.TSTB00000004?.web?.path, '/');
check('hostile web', s.TSTA00000005?.web?.ip, '');
check('no-fdb web', s.TSTA00000006?.web?.ip, '192.0.2.78');

/* LAN access to the management VLAN off: no management link */
mgmt = { ...mgmt, lan_access: false };
so = t.slaves_of(uci, mgmt, fttr.onus);
for (let x in so.slaves)
	if (x.sn == 'TSTA00000003')
		check('mgmt unreachable', x.web.ip, '');

/* get_dashboard: every live ONU row carries web */
const d = t.methods.get_dashboard.call({ args: {} });
const o = {};
for (let x in d.onus)
	o[x.sn] = x;
check('dash arp-only', o.TSTA00000001?.web?.ip, '192.0.2.47');
check('dash stock', o.TSTB00000004?.web?.ip, '192.0.2.34');
check('dash stock path', o.TSTB00000004?.web?.path, '/');
check('dash mgmt', o.TSTA00000003?.web?.ip, '198.51.100.30');

/* Upstream path: what zte-fttrd reports; a config without the option is on */
check('up config default', d.config.hw_upstream, true);
check('up active', d.olt.hw_upstream_active, false);
check('up error', d.olt.hw_upstream_error, 'held');

/* get_mgmt_leases still lists the management leases */
const ml = t.methods.get_mgmt_leases.call({ args: {} });
check('mgmt leases', join(',', map(ml.leases, (l) => l.ip)), '198.51.100.20,198.51.100.30');
check('mgmt slaves', length(ml.slaves), 6);

print(fails ? `FAILED ${fails}\n` : 'ALL OK\n');
exit(fails ? 1 : 0);
