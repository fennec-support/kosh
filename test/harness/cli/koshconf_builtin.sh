unset KOSH_FLAGS KOSHCONF
export MSYS2_ENV_CONV_EXCL=KOSH_HISTORY_FILE
# koshconf lists the option registry, writes presets whose values match a fresh
# session, changes one option for the session or also in the file, suggests a
# close name for an unknown one, and loads an encoded form while skipping an
# unknown id.
config=$(mktemp -d)
trap '[ -n "$config" ] && "$BIN_DIR/invoke-koshkit" rm -rf -- "$config"' EXIT
export XDG_CONFIG_HOME="$config/user"
conf="$XDG_CONFIG_HOME/kosh/kosh.conf"

do_compare_preset() {
  local mood=$1
  local name value actual
  # A preset line is active or commented out, and a line without a value is
  # skipped.
  grep -E '^(# )?[a-z0-9_.]+=.' "$conf" | sed 's/^# //' |
  while IFS='=' read -r name value
  do
    actual=$(XDG_CONFIG_HOME="$config/empty" "$BIN" --mood "$mood" \
      -c "koshconf get $name")
    [ "$actual" = "$value" ] || echo "mismatch in $mood: $name=$value, got $actual"
  done
}

echo "== list prints every option as name=value:"
KOSH_HISTORY_FILE=/history "$BIN" -c 'koshconf list' >"$config/list.txt"
grep -vc '^[a-z0-9_.]*=' "$config/list.txt"
grep '^mood=kosh$' "$config/list.txt"
grep '^editor.history.file_path=/history$' "$config/list.txt"
echo "== the kosh preset matches a fresh kosh session:"
"$BIN" -c 'koshconf create kosh'
echo "rc=$?"
grep -v -e '^#' -e '^$' "$conf" | grep -vc '^[a-z0-9_.]*='
grep -c '^mood=kosh$' "$conf"
do_compare_preset kosh
echo "== create writes the default rc script with a kosh shebang:"
script="$XDG_CONFIG_HOME/kosh/scripts/rc.kosh"
[ -s "$script" ] && echo written
head -n 1 "$script"
echo "== create refuses an existing file without --force:"
"$BIN" -c 'koshconf create bash' 2>&1 | sed "s|$config|CONFIG|; s|\\\\|/|g"
echo "rc=${PIPESTATUS[0]}"
printf 'echo mine\n' >"$script"
"$BIN" -c 'koshconf create --force bash'
echo "rc=$?"
grep '^mood=' "$conf"
echo "== create --force keeps an existing rc script:"
cat "$script"
echo "== the bash preset matches a fresh bash session:"
do_compare_preset bash
echo "== the bash preset leaves the alias default to the session:"
grep -c '^# bash.interpreter.aliases_expand=$' "$conf"
"$BIN" -c 'shopt -p expand_aliases'
echo "== the sh preset matches a fresh sh session:"
"$BIN" -c 'koshconf create --force sh'
do_compare_preset sh
echo "== create writes a file option with its help and Bash name:"
grep -q '^# bash.interpreter.glob_includes_dotfiles=off$' "$conf" && echo option
grep -q '(shopt dotglob)' "$conf" && echo spelling
grep -q '^# editor.history.file_path=$' "$conf" && echo placeholder
grep -c '^bash.interpreter.privileged_mode=' "$conf"
echo "== a Bash spelling stays on one comment line:"
grep -c -E '\((set -o|shopt) [a-z_]*$' "$conf"
grep -c -E '^# [a-z_]+\)$' "$conf"
grep -q '(set -o keyword)' "$conf" && echo one-line
grep -q '^# bash.interpreter.assignments_anywhere_in_command=off$' "$conf" &&
  echo option

echo "== set changes the session, and --persist rewrites one line:"
"$BIN" -c 'koshconf set editor.auto_close_brackets_and_quotes true; koshconf get editor.auto_close_brackets_and_quotes'
line_count=$(grep -c . "$conf")
"$BIN" -c 'koshconf set editor.auto_close_brackets_and_quotes 1 --persist'
grep '^editor.auto_close_brackets_and_quotes=' "$conf"
[ "$(grep -c . "$conf")" = "$line_count" ] && echo "same line count"
echo "== --persist appends a missing option and quotes a padded value:"
printf '# kept\nmood=bash\nmood=sh\n' >"$conf"
"$BIN" -c "koshconf set editor.history.file_path ' padded ' --persist"
"$BIN" -c 'koshconf set mood kosh --persist'
cat "$conf"
echo "== --persist rewrites a line spelled with an alias:"
printf '# bash.interpreter.glob_extended_patterns=off\nbash.legacy.extglob=on\n' >"$conf"
"$BIN" -c 'koshconf set bash.interpreter.glob_extended_patterns off --persist'
cat "$conf"
echo "== --persist creates the file and its directory:"
"$BIN_DIR/invoke-koshkit" rm -rf -- "$XDG_CONFIG_HOME"
"$BIN" -c 'koshconf set completion.add_space_after_completed_word on --persist'
cat "$conf"
echo "== --persist writes an option that changes evaluation:"
"$BIN" -c 'koshconf set bash.interpreter.glob_includes_dotfiles on --persist'
echo "rc=$?"
grep '^bash.interpreter.glob_includes_dotfiles=' "$conf"
echo "== --persist rejects an option fixed by how the shell started:"
"$BIN" -c 'koshconf set bash.interpreter.privileged_mode off --persist'
echo "rc=$?"
echo "== a value the file cannot hold changes neither the session nor the file:"
KOSH_HISTORY_FILE=/history "$BIN" -c 'koshconf set editor.history.file_path $'"'"'a\nb'"'"' --persist
echo "rc=$?"
koshconf get editor.history.file_path'
grep -c '^editor.history.file_path=' "$conf"
echo "== a failed write is a soft error that || can catch:"
mkdir -p "$config/blocked/kosh/kosh.conf"
native_config=$config
if command -v cygpath >/dev/null 2>&1; then
  native_config=$(cygpath -w "$config" | sed 's/[\\.]/\\&/g')
fi
XDG_CONFIG_HOME="$config/blocked" "$BIN" -c 'koshconf set editor.hints.show_command_synopsis off --persist || echo "rc=$?"
koshconf get editor.hints.show_command_synopsis
koshconf create --force kosh || echo "rc=$?"' 2>&1 |
  sed -e "s|$config|CONFIG|" -e "s|$native_config|CONFIG|" \
    -e '/CONFIG/s|\\|/|g' -e 's/: Access is denied\./: Is a directory./'
echo "== string values are validated:"
"$BIN" -c 'koshconf set editor.history.max_entries 12x
echo "rc=$?"
koshconf set editor.history.max_entries -- -1
echo "rc=$?"
koshconf set editor.history.max_entries 99999999999999999999
echo "rc=$?"
koshconf set editor.history.max_entries 2147483648
echo "rc=$?"
koshconf set editor.history.max_entries 2147483647
echo "rc=$?"
koshconf set editor.history.file_path $'"'"'a\xffb'"'"'
echo "rc=$?"
koshconf set editor.history.max_entries 0
koshconf get editor.history.max_entries
koshconf set editor.wrap_width 12x
echo "rc=$?"
koshconf set editor.wrap_width 65536
echo "rc=$?"
koshconf get editor.wrap_width
koshconf set editor.wrap_width 72
koshconf get editor.wrap_width
(koshconf get editor.wrap_width) & wait "$!"'
echo "== list escapes a value the file cannot hold:"
KOSH_HISTORY_FILE=$'a\nb\x01"\'' "$BIN" -c 'koshconf list |
  grep "^editor.history.file_path="
echo "rc=$?"'

echo "== enumerations and booleans:"
"$BIN" -c 'koshconf set completion.menu_style plain
koshconf get completion.menu_style
koshconf set optimizer.warning_level 2
echo "$-"
koshconf set posix.interpreter.exit_on_command_failure on
set -o | grep errexit
koshconf set editor.base_mode vi
koshconf get editor.base_mode
set -o | grep -E "^(emacs|vi) "
koshconf set editor.base_mode emacs
koshconf get editor.base_mode
set -o | grep -E "^(emacs|vi) "'

echo "== malformed forms and unknown options:"
"$BIN" -c 'koshconf'
echo "rc=$?"
"$BIN" -c 'koshconf bogus'
echo "rc=$?"
"$BIN" -c 'koshconf get nope'
echo "rc=$?"
"$BIN" -c 'koshconf set mood weird'
echo "rc=$?"
"$BIN" -c 'koshconf get mood --force'
echo "rc=$?"
"$BIN" -c 'koshconf create fish'
echo "rc=$?"
echo "== an unknown name or form suggests a close one:"
"$BIN" -c 'koshconf sett mood bash'
echo "rc=$?"
"$BIN" -c 'koshconf get editor.history.max_entry'
echo "rc=$?"
"$BIN" -c 'koshconf get max_entries'
echo "rc=$?"
echo "== a negative value is a value, not a flag:"
"$BIN" -c 'koshconf set editor.history.max_entries -5'
echo "rc=$?"

echo "== load applies an encoded form and skips an unknown id:"
"$BIN" -c 'koshconf load BQEByAEBAQ==; koshconf get editor.auto_close_brackets_and_quotes'
echo "rc=$?"
"$BIN" -c 'koshconf load "not base64"'
echo "rc=$?"
"$BIN" -c 'koshconf load BQ=='
echo "rc=$?"
echo "== load rejects a non-canonical encoding as a whole:"
for blob in hQABAQ== BYEAAQ== BQEBBQEA BgEABQEB BQEBBg; do
  "$BIN" -c "koshconf load $blob 2>/dev/null; echo \"$blob rc=\$?\"
koshconf get editor.auto_close_brackets_and_quotes"
done
echo "== load skips an invalid string value and keeps the rest:"
"$BIN" -c 'koshconf load BQEBCgF4; koshconf get editor.auto_close_brackets_and_quotes
koshconf get editor.history.max_entries'

echo "== KOSHCONF carries the mood and interactive options to another shell:"
encoded=$("$BIN" -c 'koshconf set mood bash
koshconf set completion.menu_style external
koshconf set editor.history.max_entries 77
koshconf set editor.wrap_width 64
printf %s "$KOSHCONF"')
printf '%s\n' "$encoded"
KOSHCONF=$encoded "$BIN" -c 'koshconf get mood
koshconf get completion.menu_style
koshconf get editor.history.max_entries
koshconf get editor.wrap_width'
"$BIN" -c "koshconf load '$encoded'; koshconf get completion.menu_style"
echo "== KOSHCONF is never exported and a subshell sees the same value:"
"$BIN" -c 'env | grep -c "^KOSHCONF="
[ "$KOSHCONF" = "$( (printf %s "$KOSHCONF") & wait)" ] && echo same
KOSHCONF=ignored
[ "$KOSHCONF" != ignored ] && echo discarded'
echo "== an exported KOSHCONF carries the settings current at each child:"
"$BIN" -c 'export KOSHCONF
koshconf set mood bash
"$BIN" -c "koshconf get mood"
koshconf set editor.auto_close_brackets_and_quotes on
"$BIN" -c "koshconf get editor.auto_close_brackets_and_quotes" &
wait "$!"
[ "$(printenv KOSHCONF)" = "$KOSHCONF" ] && echo current'

export XDG_CONFIG_HOME="$config/prompt"
prompt_blob=$("$BIN" -c 'koshconf set prompt_in_koshconf_env on; PS1=left; RPS1=right; printf %s "$KOSHCONF"') || exit 1
plain_blob=$("$BIN" -c 'PS1=left; RPS1=right; printf %s "$KOSHCONF"') || exit 1
check_prompts='[[ $PS1 == "$1" && $RPS1 == "$2" ]]'
PS1=local RPS1=local KOSHCONF=$prompt_blob "$BIN" -c "$check_prompts" shell local local || exit 1
mkdir -p "$XDG_CONFIG_HOME/kosh" || exit 1
printf '%s\n' prompt_in_koshconf_env=on > "$XDG_CONFIG_HOME/kosh/kosh.conf" || exit 1
PS1=local RPS1=local KOSHCONF=$plain_blob "$BIN" -c "$check_prompts" shell local local || exit 1
PS1=local RPS1=local KOSHCONF=$prompt_blob "$BIN" -c "$check_prompts" shell left right || exit 1
"$BIN" -c 'PS1=local; RPS1=local; koshconf set prompt_in_koshconf_env off; koshconf load "$1"; [[ $PS1 == local && $RPS1 == local ]]' shell "$prompt_blob" || exit 1
