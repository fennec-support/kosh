unset KOSH_FLAGS
# Slurp requires a file after +LINE and accepts at most one key set. It checks
# both before terminal setup. Editing a named file requires tty output.
for command in 'slurp +3' 'slurp a +3' 'slurp -e -v a' \
  'slurp --emacs --vi a' 'slurp -v -V a' 'slurp --mode vi a' 'slurp a b' \
  'koshkit vi -e a'
do
  echo "== $command:"
  "$BIN" -c "$command" 2>&1
  echo "rc=$?"
done
