unset KOSH_FLAGS
# A compound pipeline stage carries its evaluation mode into the process that
# runs it. The mode decides whether the stage publishes one command boundary or
# the boundary of every command inside it. The POSIX fork of the stage keeps
# the mode, and the test does not run on Windows.
echo "== a compound stage publishes one boundary without functrace:"
"$BIN" --no-traces --mood bash -c 'trap "echo debug=[\$BASH_COMMAND]" DEBUG
{ echo one; echo two; } | "$TEST_SHELL" -c cat
for i in 1 2; do echo "i=$i"; done | "$TEST_SHELL" -c cat
( echo sub ) | "$TEST_SHELL" -c cat
echo tail'; echo "rc=$?"
echo "== a compound stage publishes every inner boundary under functrace:"
"$BIN" --no-traces --mood bash -c 'set -o functrace
trap "echo debug=[\$BASH_COMMAND]" DEBUG
{ echo one; echo two; } | "$TEST_SHELL" -c cat
for i in 1 2; do echo "i=$i"; done | "$TEST_SHELL" -c cat
( echo sub ) | "$TEST_SHELL" -c cat
echo tail'; echo "rc=$?"
echo "== a nested pipeline inside a stage carries the mode further:"
"$BIN" --no-traces --mood bash -c 'set -o functrace
trap "echo debug=[\$BASH_COMMAND]" DEBUG
{ echo deep | "$TEST_SHELL" -c cat; } | "$TEST_SHELL" -c cat
echo tail'; echo "rc=$?"
echo "== clearing functrace between two stages narrows the later one:"
"$BIN" --no-traces --mood bash -c 'set -o functrace
trap "echo debug=[\$BASH_COMMAND]" DEBUG
{ echo staged; } | "$TEST_SHELL" -c cat
set +o functrace
{ echo quiet; } | "$TEST_SHELL" -c cat
echo tail'; echo "rc=$?"
echo "== a failing command inside a stage publishes its own boundary:"
"$BIN" --no-traces --mood bash -c 'set -o functrace
trap "echo debug=[\$BASH_COMMAND]" DEBUG
{ echo before; false; } | "$TEST_SHELL" -c cat
echo "status=$?"'; echo "rc=$?"
"$BIN" --mood kosh -c ': | eval '\'': | :; exec "$TEST_SHELL" -c :'\''; echo enclosing-shell-survived'
