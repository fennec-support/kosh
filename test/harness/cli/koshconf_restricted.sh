unset KOSH_FLAGS KOSHCONF
export MSYS2_ENV_CONV_EXCL=KOSH_HISTORY_FILE
# A restricted shell refuses every koshconf form that changes a setting or
# writes a file, keeps get, list, and save without --persist, and ignores an
# inherited KOSHCONF blob.
config=$(mktemp -d)
trap '[ -n "$config" ] && "$BIN_DIR/invoke-koshkit" rm -rf -- "$config"' EXIT
export XDG_CONFIG_HOME="$config"

for form in 'koshconf create kosh' 'koshconf create --force bash' \
  'koshconf set editor.auto_close_brackets_and_quotes on --persist' \
  'koshconf set editor.auto_close_brackets_and_quotes on' 'koshconf set mood bash' \
  'koshconf load BQEB' 'koshconf save --persist'
do
  echo "== kosh -r: $form"
  "$BIN" -r -c "$form; echo \"next status=\$?\"
koshconf get editor.auto_close_brackets_and_quotes"
  echo "rc=$?"
done
echo "== set -r refuses a later change:"
"$BIN" -c 'set -r; koshconf set editor.auto_close_brackets_and_quotes on'
echo "rc=$?"
echo "== set refuses the mood and mimicry but keeps -o posix:"
for change in 'set -M kosh' 'set -I' 'set +I' 'set -uI'; do
  "$BIN" -r --mood bash -c "$change; echo \"$change status=\$?\"" 2>&1 |
    grep -v '^ '
done
"$BIN" -r --mood bash -c 'set -M; set -o posix; echo "posix status=$?"; set -M
set +o posix; set -M; koshconf get interpreter.mimic_shebang'
echo "== get, list, and save stay available:"
"$BIN" -r -c 'koshconf get mood' || exit 1
"$BIN" -r -c 'koshconf list' >"$config/list" || exit 1
grep -Fx 'mood=kosh' "$config/list" || exit 1
blob=$("$BIN" -r -c 'koshconf save') || exit 1
[ -n "$blob" ] && "$BIN" -c 'koshconf load "$1"' shell "$blob" || exit 1
echo 'saved blob loads'
echo "== no configuration file was written:"
[ -e "$config/kosh" ] && echo written || echo absent
echo "== an inherited KOSHCONF is ignored and removed:"
KOSHCONF=BQEB "$BIN" -r -c 'koshconf get editor.auto_close_brackets_and_quotes; env | grep -c "^KOSHCONF="'
echo "rc=$?"
echo "== -Q skips and removes KOSHCONF:"
KOSHCONF=BQEB "$BIN" -Q -c 'koshconf get editor.auto_close_brackets_and_quotes; env | grep -c "^KOSHCONF="'

echo "== a restricted shell keeps only harmless settings from the files:"
home=$config/home
mkdir -p "$home" "$config/kosh"
printf 'echo bashrc-ran\n' >"$home/.bashrc"
printf 'mood=bash\ninterpreter.resolve_koshkit_applets_as_commands=on\neditor.history.file_path=/elsewhere\neditor.auto_close_brackets_and_quotes=on\n' \
  >"$config/kosh/kosh.conf"
printf 'bash.interpreter.glob_includes_dotfiles=on\ninit_moods=bash\n' >>"$config/kosh/kosh.conf"
HOME="$home" KOSH_HISTORY_FILE=/history "$BIN" -r -c 'koshconf get mood
koshconf get interpreter.resolve_koshkit_applets_as_commands
koshconf get bash.interpreter.glob_includes_dotfiles
koshconf get editor.history.file_path
koshconf get editor.auto_close_brackets_and_quotes
koshconf get init_moods'
HOME="$home" "$BIN" -r -i </dev/null 2>/dev/null | grep -c bashrc-ran
HOME="$home" "$BIN" -i </dev/null 2>/dev/null | grep -c bashrc-ran
"$BIN_DIR/invoke-koshkit" rm -rf -- "$config/kosh"

echo "== a subshell of a restricted shell keeps the restrictions:"
KOSHCONF=BQEB "$BIN" -r -c '( cd / ) & wait "$!"; echo "cd rc=$?"
# shellcheck disable=SC2123
( PATH=x ) & wait "$!"; echo "PATH rc=$?"
( koshconf set editor.auto_close_brackets_and_quotes on ) & wait "$!"; echo "koshconf rc=$?"' 2>&1 |
  grep -v '^ '
