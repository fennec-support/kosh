unset KOSH_FLAGS
# suspend stops the shell with SIGSTOP and resumes on SIGCONT. The login-shell
# guard is bypassed with -f. The marker file shows that no command after suspend
# runs before SIGCONT and that the next command runs after it.
d=$(mktemp -d) || exit 1
trap '[ -n "$d" ] && "$BIN_DIR/invoke-koshkit" rm -rf "$d"' EXIT
"$BIN" -c 'echo before > "$1"; suspend -f; echo after >> "$1"' shell "$d/marker" &
SUSP_PID=$!
i=0
while [ "$i" -lt 500 ]; do
  if [ -r "/proc/$SUSP_PID/status" ]; then
    state=$(awk '$1 == "State:" { print $2; exit }' "/proc/$SUSP_PID/status") || break
  else
    state=$(ps -o stat= -p "$SUSP_PID") || break
  fi
  case $state in *T*|*Z*) break ;; esac
  sleep 0.01
  i=$((i + 1))
done
case $state in
  *T*) ;;
  *)
    kill -KILL "$SUSP_PID" 2>/dev/null
    wait "$SUSP_PID" 2>/dev/null
    echo 'shell did not stop' >&2
    exit 1 ;;
esac
echo "== while stopped:"
cat "$d/marker"
kill -CONT "$SUSP_PID" 2>/dev/null
wait "$SUSP_PID"
echo "rc=$?"
echo "== after SIGCONT:"
cat "$d/marker"
