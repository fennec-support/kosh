#!/bin/sh

unset KOSH_FLAGS

echo '== an unset name near a set name suggests it:'
"$BIN" -WWW -c 'output_file=out; echo "$output_fil"' 2>&1

echo '== a transposed pair suggests the set name:'
"$BIN" -WWW -c 'destination_path=/tmp; echo "$destination_paht"' 2>&1

echo '== a name far from every set name keeps the plain note:'
"$BIN" -WWW -c 'destination_path=/tmp; echo "$zzzzzzzzzzzzzz"' 2>&1

echo '== nounset gives the set name in its fatal note:'
"$BIN" -c '# shellcheck disable=SC2153
set -u; configuration_root=/etc; echo "$configuration_rot"' 2>&1
echo "rc=$?"

echo '== an exported name is a candidate:'
DEMO_TEST_EXPORTED=1 "$BIN" -WWW -c 'echo "$DEMO_TEST_EXPORTE"' 2>&1

echo '== a plain unset reference is fatal in the default mood:'
"$BIN" -c '# shellcheck disable=SC2154
echo "$never_set_name"; echo after' 2>&1
echo "rc=$?"
