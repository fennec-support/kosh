# A deeply nested command substitution is capped with a located error rather than
# overflowing the native stack, so the shell reports the depth and stays alive.
# The depth here is past the substitution cap, while a shallow nesting still runs.
deep_open=$(printf '$(echo %.0s' $(seq 1 300))
deep_close=$(printf ')%.0s' $(seq 1 300))
deep="${deep_open}deep${deep_close}"

depth_output=$TEST_TEMP_DIRECTORY/depth.err
run_depth_case() {
  "$BIN" "$@" > "$depth_output" 2>&1
  status=$?
}

check_error_status() {
  if [ "$status" -gt 0 ] && [ "$status" -lt 128 ]; then
    echo ok
  else
    echo "unexpected status=$status"
  fi
}

echo "== deep nesting is guarded, not crashing:"
run_depth_case --mood bash -c "echo $deep"
if grep -q "nested too deeply" "$depth_output"; then
  echo ok
else
  echo broken
fi

echo "== exit status is a clean error, not a signal death:"
check_error_status

echo "== shallow nesting still works:"
"$BIN" --mood bash -c 'echo $(echo $(echo hi))'

# A deeply nested parameter expansion default is capped with a located error
# rather than overflowing the native stack, so the shell reports the depth and
# stays alive. The depth here is past the parameter-expansion cap, while a
# shallow nesting still expands.
deep_open=$(printf '${x:-%.0s' $(seq 1 600))
deep_close=$(printf '}%.0s' $(seq 1 600))
deep="${deep_open}z${deep_close}"

echo "== deep nesting is guarded, not crashing:"
run_depth_case --mood bash -c "echo $deep"
grep -c "nested too deeply" "$depth_output"

echo "== exit status is a clean error, not a signal death:"
check_error_status

echo "== shallow nesting still expands:"
"$BIN" --mood bash -c 'echo "${x:-${y:-hi}}"'

# A function body that fails to parse drops the here-document it registered,
# so the recovery collects no body into the freed body storage.
echo "== a failed function body with a here-document reports a syntax error:"
printf 'p(){ cat <<E; fi; }\nx\nE\n' > "$TEST_TEMP_DIRECTORY/deep-heredoc-body.sh"
"$BIN" -n "$TEST_TEMP_DIRECTORY/deep-heredoc-body.sh" > /dev/null 2>&1
echo "status=$?"

# A long right-associative '**' chain is capped with an error, and the shell
# survives it.
chain=$(printf '2**%.0s' $(seq 1 100000))
printf 'echo $(( %s1 ))\n' "$chain" > "$TEST_TEMP_DIRECTORY/deep-power-chain.sh"
echo "== a long power chain is guarded, not crashing:"
run_depth_case "$TEST_TEMP_DIRECTORY/deep-power-chain.sh"
grep -c "nested too deeply" "$depth_output"
check_error_status

# A conditional nested in its else branches recurses the same way.
chain=$(printf '1?1:%.0s' $(seq 1 10000))
printf 'echo $(( %s1 ))\n' "$chain" > "$TEST_TEMP_DIRECTORY/deep-conditional.sh"
echo "== a long conditional chain is guarded, not crashing:"
"$BIN" "$TEST_TEMP_DIRECTORY/deep-conditional.sh" 2>&1 | grep -c "nested too deeply"

# Command substitutions nested inside double quotes are scanned recursively,
# and the scan stops at the substitution cap.
quoted=$(printf '"$(%.0s' $(seq 1 20000))
printf 'echo %s\n' "$quoted" > "$TEST_TEMP_DIRECTORY/deep-quoted-substitution.sh"
echo "== deep quoted substitution nesting is a syntax error:"
run_depth_case -n "$TEST_TEMP_DIRECTORY/deep-quoted-substitution.sh"
grep -c "nested too deeply" "$depth_output"
echo "status=$status"

# Unbounded recursion through a function body ends with an error before the
# native stack overflows, and the shell survives it.
printf 'f() { [ "$1" -ge 0 ] && f $(( $1 + 1 )); }\nf 0\n' \
  > "$TEST_TEMP_DIRECTORY/deep-function-recursion.sh"
echo "== unbounded function recursion is guarded, not crashing:"
run_depth_case "$TEST_TEMP_DIRECTORY/deep-function-recursion.sh"
grep -c "nested too deeply" "$depth_output"
check_error_status

# Even in sanitized builds, parse-only mode must stop before nesting exhausts
# the native stack. Test complete and incomplete words, quote scans, and subshells.
do_check_parse_depth() {
  "$BIN" --mood bash -n -c "$2" > "$TEST_TEMP_DIRECTORY/depth.err" 2>&1
  status=$?
  if [ "$status" -eq 2 ] &&
    grep -q 'nested too deeply\|nested more than\|Unterminated' \
      "$TEST_TEMP_DIRECTORY/depth.err"; then
    echo "$1: guarded"
  else
    echo "$1: unexpected status=$status"
  fi
}

echo "== parse depth is bounded independently of evaluation:"
for depth in 400 5000; do
  deep_open=$(printf '$(echo %.0s' $(seq 1 "$depth"))
  deep_close=$(printf ')%.0s' $(seq 1 "$depth"))
  do_check_parse_depth "substitution $depth" "echo $deep_open:$deep_close"
done
do_check_parse_depth 'incomplete substitution' "echo $deep_open"
quoted_open=$(printf '"$(echo %.0s' $(seq 1 400))
quoted_close=$(printf ')"%.0s' $(seq 1 400))
do_check_parse_depth 'quoted substitution' \
  "echo $quoted_open:$quoted_close"
paren_open=$(printf '( %.0s' $(seq 1 5000))
paren_close=$(printf ') %.0s' $(seq 1 5000))
do_check_parse_depth 'subshell' "$paren_open:$paren_close"
paren_open=$(printf '( %.0s' $(seq 1 200))
paren_close=$(printf ') %.0s' $(seq 1 200))
"$BIN" --mood bash -n -c "$paren_open:$paren_close" >/dev/null 2>&1
echo "reasonable subshell depth: status=$?"

# Collecting heredocs clears older queue entries. Queue length alone cannot
# identify which entries belong to a function arena if error recovery discards it.
echo "== failed function heredocs do not outlive their arenas:"
for source in \
  'f() }' \
  'cat <<OUT; f() {
outer
OUT
cat <<INNER; )
inner
INNER
}' \
  'f() { g() { :; } <<INNER; )
inner
INNER
}'; do
  ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}quarantine_size_mb=0" \
    "$BIN" --mood bash -n -c "$source" \
      > "$TEST_TEMP_DIRECTORY/heredoc-lifetime.err" 2>&1
  status=$?
  if [ "$status" -eq 2 ] &&
     ! grep -q 'AddressSanitizer\|runtime error:' \
       "$TEST_TEMP_DIRECTORY/heredoc-lifetime.err"; then
    echo 'syntax error without a lifetime failure'
  else
    echo "unexpected status=$status"
  fi
done

# Direct and mutual calls share the function-call depth guard.
echo "== direct and mutual function recursion are guarded:"
for source in 'f() { f; }; f' 'f() { g; }; g() { f; }; f'; do
  "$BIN" --mood bash -c "$source" \
    > "$TEST_TEMP_DIRECTORY/function-recursion.err" 2>&1
  status=$?
  if [ "$status" -eq 1 ] &&
     grep -q 'nested too deeply' \
       "$TEST_TEMP_DIRECTORY/function-recursion.err"; then
    echo guarded
  else
    echo "unexpected status=$status"
  fi
done

# For every standard conversion, printf consumes exactly one precision operand
# but omits star precision if its value is negative, even at the minimum integer.
echo "== negative star precision is omitted without losing operands:"
"$BIN" --mood bash -c '
printf "[%.*s][%.*d][%.*f]\\n" -1 abc -1 42 -1 1.5
printf "[%*.*s][%.*s]\\n" -5 -9223372036854775808 abc 0 abc
printf "[%.*s]\\n" -1 abc -1 def
'
