#!/bin/bash
if [ "$#" -eq 0 ]; then
  "${BASHP:-bash}" "$0" cases || exit $?
  echo 'Bash candidates match'
  "$BIN" --mood bash "$0" cases || exit $?
  echo 'Kosh candidates match'
  exit
fi

. ../completions/kosh.bash || exit 1
d=$(mktemp -d) || exit 1
trap 'cd / && rm -rf "$d"' EXIT
cd "$d" || exit 1
: > alpha.sh

expect() {
  local expected=$1 actual= candidate
  shift
  COMP_WORDS=(kosh "$@")
  COMP_CWORD=$#
  COMP_LINE=${line:-"${COMP_WORDS[*]}"}
  _kosh_complete
  for candidate in "${COMPREPLY[@]}"; do actual+="[$candidate]"; done
  if [[ $actual != "$expected" ]]; then
    printf '%s: expected <%s>, got <%s>\n' "$COMP_LINE" "$expected" "$actual"
    exit 1
  fi
}

expect '' -c ''
expect '' -c -e al
expect '' -ec al
expect '' --command al
expect '[--no-exec]' -c --no-e
expect '[errexit]' -c -o erre
expect '[errexit]' -oc erre
expect '[nullglob]' -oOc errexit nullg
expect '' -oOc errexit nullglob al
expect '[kosh]' -cM ko
expect '' -cM kosh al
expect '[alpha.sh]' -Mbash -e al
expect '' -c 'echo hi' al
expect '[--command]' -c 'echo hi' --com
expect '' -c 'echo hi' -c al
expect '[alpha.sh]' -c 'echo hi' zero al
expect '[--command]' --command='echo hi' --com
expect '' -c -- --com
expect '' -c -- 'echo hi' --com
expect '[alpha.sh]' -c -- 'echo hi' -c al
expect '[alpha.sh]' -c - 'echo hi' zero al
expect '[--command]' -c=echo --com
expect '[alpha.sh]' -ec='echo oO' zero al
expect '[errexit]' -oc=echo erre
expect '[--command]' -oc=echo errexit --com
expect '[--command]' -c first -c=echo --com
expect '[alpha.sh]' -c first -ec=echo al
expect '' -c=one --command=two -c al
expect '[alpha.sh]' -c -c=echo zero al
line='kosh -ec=echo --com' expect '[--command]' -ec = echo --com
line='kosh -c= --com' expect '[--command]' -c = --com
expect '' -c = echo --com
line='kosh -c=--com' expect '' -c = --com
expect '[alpha.sh]' -e al
expect '' alpha.sh --no-e
expect '[alpha.sh]' -- al
expect '[kosh]' -M ko
