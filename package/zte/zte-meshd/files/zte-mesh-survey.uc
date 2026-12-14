#!/usr/bin/ucode
// SPDX-License-Identifier: GPL-2.0-only
'use strict';

import l2_gen from '/usr/share/zte-mesh/protocols/l2_generic.uc';

if ('--run' in ARGV) {
	l2_gen.run_air_survey();
}
