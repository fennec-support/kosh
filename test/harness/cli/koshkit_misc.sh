# The remaining utilities, sleep with a zero duration, env applying an
# assignment and running a command, and the pkill error paths. The error paths
# use a name that matches nothing. The session case signals only a sleep
# started under a unique command name.
unset KOSH_FLAGS

echo "--- sleep zero ---"
"$BIN" -c 'koshkit sleep 0'
echo "rc=$?"

echo "--- asynchronous builtin ---"
"$BIN" -c 'koshkit sleep 0.2 & child=$!; if [ -n "$child" ]; then echo background=set; job_output=$(jobs); case $job_output in *"koshkit sleep 0.2"*) echo job-command=set;; *) echo job-command=empty;; esac; wait "$child"; else echo background=empty; fi'
echo "rc=$?"

echo "--- sleep accepts representable subnormal values ---"
"$BIN" -c 'koshkit sleep 4.9406564584124654e-324'
echo "minimum=$?"
"$BIN" -c 'koshkit sleep 1e-323'
echo "subnormal=$?"
"$BIN" -c 'koshkit sleep 1e-4000' 2>&1
echo "underflow=$?"

echo "--- env runs the command ---"
"$BIN" -c 'koshkit env X=1 koshkit seq 1'
echo "rc=$?"

echo "--- env applies the assignment ---"
"$BIN" -c 'koshkit env KOSHKIT_TESTVAR=present | koshkit grep KOSHKIT_TESTVAR'
bare_pipeline_output=$("$BIN" --mood sh --enable-koshkit -c \
    'PATH=; seq 1 100000 | head -n 1') || exit 1
[ "$bare_pipeline_output" = 1 ] || exit 1
"$BIN" -c \
    "pipeline_value='\$pipeline'; koshkit env \"PIPELINE_LITERAL=\$pipeline_value\" | koshkit grep 'PIPELINE_LITERAL=\$pipeline'" \
    > "${TEST_NULL_DEVICE:-/dev/null}" || exit 1
large_pipeline_file=$TEST_TEMP_DIRECTORY/large-pipeline
large_pipeline_count=$(
    "$BIN" -c 'koshkit seq 1 100000 > "$1"; koshkit cat "$1" | koshkit wc -c' \
        pipeline-test "$large_pipeline_file"
) || exit 1
[ "$large_pipeline_count" -gt 100000 ] || exit 1
large_builtin_count=$(
    "$BIN" -c "printf '%100000s' x | koshkit wc -c"
) || exit 1
[ "$large_builtin_count" -eq 100000 ] || exit 1

echo "--- pkill with no pattern ---"
"$BIN" -c 'koshkit pkill' 2>&1
echo "rc=$?"

echo "--- pkill with no match ---"
"$BIN" -c 'koshkit pkill no_such_process_xyz_123'
echo "rc=$?"

echo "--- pkill -s 0 selects the own session and -KILL selects the signal ---"
probe_dir=$TEST_MKTEMP_DIRECTORY/pkill-probe
mkdir -p "$probe_dir" || exit 1
probe_name="kpk$$"
# the probe is a copy of the shell under test under another file name: a
# multicall sleep refuses an unknown name, and macOS names a process run
# through a symlink after its target.
cp "$BIN" "$probe_dir/$probe_name"
"$BIN" -c '"$1" -c "koshkit sleep 30" & probe=$!
koshkit pkill -s 2147483646 -KILL "$2"
echo "other-session=$?"
koshkit pkill -s 0 -KILL "$2"
echo "own-session=$?"
wait "$probe"
echo "probe=$?"' _ "$probe_dir/$probe_name" "$probe_name" 2>&1 | grep -v '^\['
echo "--- pkill rejects an empty session id ---"
"$BIN" -c 'koshkit pkill -s 1,,2 x' 2>&1 | grep -c "Invalid session id ''"
"$BIN" -c 'koshkit pkill -s -1 kosh_no_such_process_4aef' 2>&1 | grep -c "Invalid session id '-1'"

echo "--- kill is a builtin, not a koshkit utility ---"
"$BIN" -c 'koshkit kill' 2>&1
echo "rc=$?"

echo "--- list prints sorted unique utility entries ---"
"$BIN" -c 'koshkit --list | koshkit sort -cu; echo "sorted-unique=$?"'
"$BIN" -c 'koshkit --list | koshkit grep -vc "^[a-z0-9_-]*$"'
echo "invalid-entries-status=$?"

echo "--- watch runs the command at once with an interval past the uptime ---"
"$BIN_DIR/invoke-koshkit" timeout 3 "$BIN" -c \
  'koshkit watch -n 100000000 -t echo first-run' </dev/null 2>&1 |
  "$BIN_DIR/invoke-koshkit" head -1

echo "--- watch -e keeps a failing status when -g sees a change ---"
watch_script=$TEST_TEMP_DIRECTORY/watch-error.sh
printf 'if [ -e "$1" ]; then exit 3; fi\n: > "$1"\necho changed\n' \
  > "$watch_script"
"$BIN_DIR/invoke-koshkit" timeout 10 "$BIN" -c \
  'koshkit watch -e -g -n 0.1 sh "$1" "$1.flag" >/dev/null; echo "status=$?"' \
  _ "$watch_script" </dev/null
