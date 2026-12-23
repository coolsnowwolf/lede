#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host-side unit test runner. No toolchain, no ubus, no root and no extra
# packages required beyond a POSIX shell and a C11 compiler.
set -eu

CC=${CC:-cc}
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT=${TMPDIR:-/tmp}/zte-audit-test-$$
trap 'rm -f "$OUT"' EXIT

"$CC" -std=c11 -Wall -Wextra -Werror -O2 \
	-I"$DIR" "$DIR/test_audit_match.c" -o "$OUT"
if ! "$OUT"; then
	echo "zte-audit core unit tests FAILED" >&2
	exit 1
fi
