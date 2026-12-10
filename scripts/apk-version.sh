#!/usr/bin/env sh
# Convert legacy package metadata without changing source archive names.
exec sed -E \
	-e 's/^v([0-9])/\1/' \
	-e 's/([0-9]{4})-([0-9]{2})-([0-9]{2})/\1.\2.\3/g' \
	-e 's/-([0-9]+)$/-r\1/' \
	-e 's/([0-9])[._+-]?(alpha|beta|pre|rc|git|svn|cvs|hg|p)\.?([0-9]*)([^a-zA-Z0-9]|$)/\1_\2\3\4/g' \
	-e 's/[+-]([0-9a-f]{7,})(-r[0-9]+)?$/~\1\2/' \
	-e 's/([0-9])[+-]([0-9])/\1.\2/g'
