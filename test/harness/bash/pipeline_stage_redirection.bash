#!/bin/bash
# A pipeline stage owns its own status and its own end of every pipe. The
# claims measured here are the pipefail selection, the target a repeated output
# redirection binds to, the signal a producer receives once its consumer has
# left, and the descriptor swap through a spare descriptor.
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT

echo "== pipefail selection =="
set -o pipefail
( exit 3 ) | ( exit 5 ) | ( exit 0 )
echo "rightmost=$?"
( exit 3 ) | ( exit 0 ) | ( exit 0 )
echo "leftmost-only=$?"
( exit 0 ) | ( exit 0 ) | ( exit 0 )
echo "all-zero=$?"
set +o pipefail

echo "== repeated output target =="
{ echo one > "$dir/first" > "$dir/second"; } | cat
echo "first=[$(< "$dir/first")]"
echo "second=[$(< "$dir/second")]"

echo "== producer after the consumer leaves =="
yes | { head -1 > /dev/null; }
echo "group-consumer=${PIPESTATUS[0]}"
yes | ( head -1 > /dev/null )
echo "subshell-consumer=${PIPESTATUS[0]}"
{ yes; } | head -1 > /dev/null
echo "group-producer=${PIPESTATUS[0]}"

echo "== descriptor swap in a stage =="
echo swapped-out 3>&1 >&3 | cat
{ echo swapped-err >&2; } 3>&1 1>&2 2>&3 | cat

echo "== duplication before a standard redirection =="
eval 'echo builtin-out >&6' 6>&1 >/dev/null | cat
eval 'echo builtin-chain >&7' 6>&1 7>&6 >/dev/null | cat
eval 'echo builtin-err >&6' 6>&2 2>/dev/null 2>&1 | cat
command eval 'echo command-out >&6' 6>&1 >/dev/null | cat
/bin/sh -c 'echo external-out >&6' 6>&1 >/dev/null | cat
/bin/sh -c 'echo saved-out >&6; echo piped-err >&2' 6>&1 2>&1 >/dev/null | cat
/bin/sh -c 'echo direct-saved >&6' 10>/dev/null 6>&1 | cat
/bin/sh -c 'echo before-stderr >&6' 6>&1 1>&2 | tr a-z A-Z
(ulimit -S -n 10; /bin/sh -c 'echo still-piped >&6' 6>&1 2>&1 1>&2 | cat)
(ulimit -S -n 10; /bin/sh -c 'echo saved-after-close >&7' 6>&1 2>&1 1>&2 1>&- 7>&6 | cat)
(ulimit -S -n 10
 /bin/sh -c 'echo saved-after-alias-close >&7' 6>&1 2>&1 1>&2 1>&- 7>&6 6>&- | cat
 echo "producer=${PIPESTATUS[0]}")
(ulimit -n 64; /bin/sh -c 'echo saved-gap >&6' 6>&1 10>&1 63>&- 2>&1 >/dev/null | cat)
/bin/sh -c 'echo shared-saved >&6; echo shared-error >&2' 10>/dev/null 6>&1 2>&1 >/dev/null | cat
(exec 2>&-
 /bin/sh -c 'echo saved-with-closed-stderr >&6' 8<<<x 6>&1 2>&1 >/dev/null | cat
 echo "producer=${PIPESTATUS[0]}")
(ulimit -S -n 10; exec 2>&-
 eval 'echo builtin-saved-with-closed-stderr >&6' 8<<<x 6>&1 2>&1 >/dev/null | cat
 echo "producer=${PIPESTATUS[0]}")
/bin/sh -c 'echo external-err >&6' 6>&2 2>/dev/null 2>&1 | cat
eval 'echo after-out >&6' >/dev/null 6>&1 | cat
echo stage-input | eval 'read -r line <&6; echo "read=$line"' 6<&0 </dev/null
echo stage-input | /bin/sh -c 'read -r line <&6; echo "sh=$line"' 6<&0 \
  </dev/null
