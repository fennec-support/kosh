unset KOSH_FLAGS
BIN=$(CDPATH= cd -- "$(dirname -- "$BIN")" && pwd)/$(basename -- "$BIN")
# An open of a FIFO blocks until its peer arrives. An untrapped interrupt
# ends the open, and the shell reports the interrupt against the redirection
# that owns it. An ignored interrupt leaves the open blocked, and the file is
# still opened once the peer arrives.
directory=$(mktemp -d)
trap '[ -n "$directory" ] && "$BIN_DIR/invoke-koshkit" rm -rf "$directory"' EXIT
mkfifo "$directory/read" "$directory/write" "$directory/exec" "$directory/kept" \
  "$directory/wc" "$directory/cksum" "$directory/grep" "$directory/diff"
printf 'first\n' > "$directory/first"

echo "== an untrapped interrupt ends a blocking read open:"
"$BIN" --no-traces --mood bash -c 'fifo=$1
( /bin/sleep 1; kill -INT $$ ) &
read -r line < "$fifo"
echo "unreached=[$line]"
wait' shell "$directory/read" 2>&1
echo "rc=$?"

echo "== an untrapped interrupt ends a blocking write open:"
"$BIN" --no-traces --mood bash -c 'fifo=$1
( /bin/sleep 1; kill -INT $$ ) &
echo payload > "$fifo"
echo unreached
wait' shell "$directory/write" 2>&1
echo "rc=$?"

echo "== an exec redirection reports the interrupt once:"
"$BIN" --no-traces --mood bash -c 'fifo=$1
( /bin/sleep 1; kill -INT $$ ) &
exec 9< "$fifo"
echo unreached
wait' shell "$directory/exec" 2>&1
echo "rc=$?"

echo "== wc buffers completed rows before an interrupted source:"
"$BIN" --no-traces --mood bash -c 'directory=$1
fifo=$2
cd "$directory"
( exec 9> "$fifo"; /bin/sleep 2 ) &
( /bin/sleep 1; kill -INT $$ ) &
koshkit wc -c first "$fifo"
echo "wc-status=$?"
wait' shell "$directory" "$directory/wc" 2>&1
echo "rc=$?"

echo "== cksum prints completed rows before an interrupted source:"
"$BIN" --no-traces --mood bash -c 'directory=$1
fifo=$2
cd "$directory"
( exec 9> "$fifo"; /bin/sleep 2 ) &
( /bin/sleep 1; kill -INT $$ ) &
koshkit cksum first "$fifo"
echo "cksum-status=$?"
wait' shell "$directory" "$directory/cksum" 2>&1
echo "rc=$?"

echo "== grep opens an earlier regular file before opening a later pipe:"
"$BIN" -c 'koshkit seq 40000' > "$directory/grep-first"
(cd "$directory" && exec "$BIN" --no-traces --mood bash -c \
  'koshkit grep . grep-first grep') > "$directory/grep-output" 2>/dev/null &
grep_pid=$!
grep_output_is_ready=no
grep_poll_count=0
while [ "$grep_poll_count" -lt 500 ]; do
  if [ -s "$directory/grep-output" ]; then
    grep_output_is_ready=yes
    break
  fi
  if ! kill -0 "$grep_pid" 2>/dev/null; then break; fi
  /bin/sleep 0.01
  grep_poll_count=$((grep_poll_count + 1))
done
kill -TERM "$grep_pid" 2>/dev/null || :
wait "$grep_pid" 2>/dev/null
grep_status=$?
echo "grep-status=$grep_status"
if [ "$grep_output_is_ready" = yes ]; then
  echo "grep-first=printed"
else
  echo "grep-first=missing"
fi
python3 "$(dirname "$0")/grep_interrupted_output.py" \
  "$BIN" "$directory" "$directory/grep"

echo "== grep -m 0 finishes without a FIFO writer:"
"$BIN_DIR/invoke-koshkit" timeout 5 "$BIN" --no-traces -c 'cd "$1" || exit 1
koshkit grep -c -m 0 x first grep
echo "count=$?"
koshkit grep -cl -m 0 x grep
echo "list=$?"
koshkit grep -cL -m 0 x grep
echo "without-match=$?"
koshkit grep -qL -m 0 x grep
echo "quiet=$?"
koshkit grep -sc -m 0 x missing grep
echo "missing=$?"
koshkit grep -q -m 0 x grep missing 2>grep-error
echo "quiet-missing=$?"' shell "$directory"
if grep -q "Cannot read 'missing'" "$directory/grep-error"; then
  echo "missing diagnostic"
fi

echo "== diff stops after a first error before opening a later pipe:"
"$BIN" --no-traces -c 'directory=$1
cd "$directory" || exit 1
koshkit diff missing diff
echo "diff-status=$?"' shell "$directory" 2>&1 &
diff_pid=$!
diff_did_timeout=no
diff_poll_count=0
while [ "$diff_poll_count" -lt 500 ]; do
  if ! kill -0 "$diff_pid" 2>/dev/null; then break; fi
  /bin/sleep 0.01
  diff_poll_count=$((diff_poll_count + 1))
done
if kill -0 "$diff_pid" 2>/dev/null; then
  diff_did_timeout=yes
  kill -TERM "$diff_pid" 2>/dev/null || :
fi
wait "$diff_pid" 2>/dev/null
echo "rc=$?"
echo "timeout=$diff_did_timeout"

echo "== an ignored interrupt leaves the open blocked until its peer arrives:"
"$BIN" --no-traces --mood bash -c 'fifo=$1
trap "" INT
( /bin/sleep 1; kill -INT $$ ) &
( /bin/sleep 2; echo payload > "$fifo" ) &
read -r line < "$fifo"
echo "kept=[$line] status=$?"
wait' shell "$directory/kept" 2>&1
echo "rc=$?"
