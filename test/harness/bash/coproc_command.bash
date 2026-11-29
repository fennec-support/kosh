#!/bin/bash

# The NAME form binds NAME[0], NAME[1], and NAME_PID. Raw descriptor numbers
# are never printed, because the numbers a shell picks are its own business.
echo "== NAME compound =="
coproc UPPER { while read -r line; do printf '%s\n' "${line}!"; done; }
upper_pid=$UPPER_PID
printf '%s\n' "elements:${#UPPER[@]}"
printf '%s\n' "pid set:${UPPER_PID:+yes}"
printf '%s\n' "bang matches:$([ "$!" = "$UPPER_PID" ] && echo yes || echo no)"
printf 'one\n' >&"${UPPER[1]}"
read -r reply <&"${UPPER[0]}"
printf '%s\n' "reply:$reply"
printf 'two\n' >&"${UPPER[1]}"
read -r reply <&"${UPPER[0]}"
printf '%s\n' "reply:$reply"

# The read loop ends at end of file. The write descriptor is closed to reach it,
# otherwise the wait below never returns. Each wait uses a saved copy of the
# process id, because a reaped coprocess unsets the variable that holds it.
eval "exec ${UPPER[1]}>&-"
wait "$upper_pid"
printf '%s\n' "NAME wait status:$?"
printf '%s\n' "COPROC unset:${COPROC+set}"

echo "== unnamed simple =="
coproc cat
unnamed_pid=$COPROC_PID
printf '%s\n' "elements:${#COPROC[@]}"
printf 'plain\n' >&"${COPROC[1]}"
read -r out <&"${COPROC[0]}"
printf '%s\n' "out:$out"
eval "exec ${COPROC[1]}>&-"
wait "$unnamed_pid"
printf '%s\n' "unnamed wait status:$?"

# A word labels the coprocess only when a compound command follows it. Here the
# word is the command, and the coprocess takes the default name.
echo "== word that is not a name =="
NOTANAME() {
  read -r ready
  printf 'ran:%s\n' "$*"
  read -r finished
}
coproc NOTANAME cat
word_pid=$COPROC_PID
printf '%s\n' "elements:${#COPROC[@]}"
word_read=${COPROC[0]}
word_write=${COPROC[1]}
printf 'ready\n' >&"$word_write"
read -r line <&"$word_read"
printf '%s\n' "line:$line"
printf 'finished\n' >&"$word_write"
eval "exec ${word_write}>&-"
wait "$word_pid"
printf '%s\n' "word wait status:$?"

# The launch reports its own status. The status of the body is reached by wait.
echo "== status of the coproc command =="
coproc LAST { read -r _; exit 7; }
printf '%s\n' "launch status:$?"
last_pid=$LAST_PID
printf 'release\n' >&"${LAST[1]}"
wait "$last_pid"
printf '%s\n' "body status:$?"

# A forked subshell loses both descriptors. The diagnostic of a failed
# redirection cites the script, so it is dropped here.
echo "== descriptors in a subshell =="
coproc HOLD { while read -r line; do printf '%s\n' "got:$line"; done; }
hold_pid=$HOLD_PID
( if printf 'x\n' 2>/dev/null >&"${HOLD[1]}"; then
    echo "subshell write:open"
  else
    echo "subshell write:closed"
  fi )
( if read -r probe 2>/dev/null <&"${HOLD[0]}"; then
    echo "subshell read:open value=$probe"
  else
    echo "subshell read:closed"
  fi )

# The array and the process id stay readable in the subshell. Only the
# descriptors behind them are gone.
( printf '%s\n' "elements in subshell:${#HOLD[@]}" )
( printf '%s\n' "pid in subshell:${HOLD_PID:+yes}" )

printf 'parent\n' >&"${HOLD[1]}"
read -r reply <&"${HOLD[0]}"
printf '%s\n' "parent reply:$reply"
eval "exec ${HOLD[1]}>&-"
wait "$hold_pid"
printf '%s\n' "subshell wait status:$?"

# An external program receives neither descriptor. The diagnostic of the failed
# redirection belongs to the child shell, so it is dropped here.
echo "== descriptors across an exec =="
coproc PASS { while read -r line; do printf '%s\n' "got:$line"; done; }
pass_pid=$PASS_PID
if /bin/sh -c "printf 'x\n' >&${PASS[1]}" 2>/dev/null; then
  echo "child write:open"
else
  echo "child write:closed"
fi
if /bin/sh -c "read -r probe <&${PASS[0]}" 2>/dev/null; then
  echo "child read:open"
else
  echo "child read:closed"
fi

eval "exec ${PASS[1]}>&-"
wait "$pass_pid"
printf '%s\n' "exec wait status:$?"

# The descriptor variable form takes an array element. Each coprocess descriptor
# is closed here without an eval around a numeric close. The body drains its
# input to the end so the coprocess stays alive across both closes. A reaped
# coprocess unsets the array and the process id variable.
echo "== element close =="
coproc ELEM { read -r line; printf '%s\n' "element got:$line"; while read -r _; do :; done; }
elem_pid=$ELEM_PID
printf 'direct\n' >&"${ELEM[1]}"
read -r element_reply <&"${ELEM[0]}"
exec {ELEM[0]}<&-
exec {ELEM[1]}>&-
printf '%s\n' "$element_reply"
wait "$elem_pid"
printf '%s\n' "element wait status:$?"

# A wait that reaps the coprocess closes both of its descriptors and unsets the
# array and the process id variable, so the next coprocess gets the same two
# numbers. A descriptor the script closed itself has the value -1 and is not
# closed again, so a later descriptor that took its number stays open.
echo "== release on reap =="
for round in 1 2 3; do
  coproc ROUND { read -r line; printf '%s\n' "round:$line"; read -r _; }
  round_pid=$ROUND_PID
  if [ "$round" = 1 ]; then
    first_descriptors=${ROUND[*]}
  elif [ "${ROUND[*]}" = "$first_descriptors" ]; then
    echo "descriptors reused"
  fi
  printf '%s\n' "$round" >&"${ROUND[1]}"
  read -r round_reply <&"${ROUND[0]}"
  printf 'done\n' >&"${ROUND[1]}"
  wait "$round_pid"
  printf '%s\n' "$round_reply array:${ROUND[*]-unset} pid:${ROUND_PID-unset}"
done
coproc KEEP { cat >/dev/null; }
keep_pid=$KEEP_PID
exec {KEEP[1]}>&-
printf '%s\n' "closed write element:${KEEP[1]}"
exec {kept}>/dev/null
wait "$keep_pid"
printf '%s\n' "kept array:${KEEP[*]-unset}"
if { printf 'x\n' >&"$kept"; } 2>/dev/null; then
  echo "kept:open"
else
  echo "kept:closed"
fi
exec {kept}>&-
