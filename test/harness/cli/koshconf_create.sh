unset KOSH_FLAGS KOSHCONF
# MODE=dbg supplies the system path override. Using a regular file as the
# parent prevents installation even with root privileges and leaves /etc alone.
config=$(mktemp -d)
trap '[ -n "$config" ] && "$BIN_DIR/invoke-koshkit" rm -rf -- "$config"' EXIT
export XDG_CONFIG_HOME="$config/user"
export KOSH_DEBUG_SYSTEM_KOSHCONF="$config/not-a-directory/kosh.conf"
: >"$config/not-a-directory"
conf="$XDG_CONFIG_HOME/kosh/kosh.conf"
script="$XDG_CONFIG_HOME/kosh/scripts/rc.kosh"

for mood in kosh bash sh; do
  "$BIN" -c "koshconf create --force $mood" 2>"$config/warnings" || exit 1
  echo "== $mood preset:"
  # Check the attempted path and the nonempty reason in each warning. Normalize
  # Windows separators without assuming that the system messages use English.
  for name in kosh.conf rc.kosh; do
    tr '\\' / <"$config/warnings" |
      grep -E "warning: .*Unable to create system template '.*not-a-directory/$name': [^.]" >/dev/null || exit 1
  done
  grep -Fx "mood=$mood" "$conf" || exit 1
  grep -Fx 'editor.prompt_in_koshconf_env=off' "$conf" || exit 1
  grep -Fx 'editor.history.max_entries=4096' "$conf" || exit 1
  grep -Fq 'koshconf list' "$conf" || exit 1
  grep -Eq '^(# [a-z0-9_.]+=|init_moods=|editor.history.file_path=|bash.interpreter.privileged_mode=)' "$conf" && exit 1
  if [ "$mood" = bash ]; then
    grep -q '^bash.interpreter.aliases_expand=' "$conf" && exit 1
  fi
  # Compare the full registries. The preset deliberately omits settings whose
  # values depend on the session, but those settings must also match.
  KOSH_DEBUG_SYSTEM_KOSHCONF="$config/absent/kosh.conf" XDG_CONFIG_HOME="$config/empty" \
    "$BIN" --mood "$mood" -c 'koshconf list' >"$config/defaults" || exit 1
  KOSH_DEBUG_SYSTEM_KOSHCONF="$config/absent/kosh.conf" \
    "$BIN" -c 'koshconf list' >"$config/loaded" || exit 1
  diff -u "$config/defaults" "$config/loaded" || exit 1
  if [ "$mood" = kosh ]; then
    # When the mood implies nounset, a test can use an unset operand. Writing
    # nounset explicitly would cause an expansion error here.
    "$BIN" -WWW -c 'unset x; [ -z "$x" ]' || exit 1
    head -1 "$script"
    printf 'echo mine\n' >"$script"
  fi
done

cp "$conf" "$config/original"
"$BIN" -c 'koshconf create bash' 2>"$config/refused" && exit 1
grep -q 'already exists' "$config/refused" || exit 1
cmp "$config/original" "$conf" || exit 1
cat "$script"

mkdir -p "$config/blocked/kosh/kosh.conf"
XDG_CONFIG_HOME="$config/blocked" "$BIN" -c 'koshconf create --force kosh' \
  2>"$config/blocked-warning" && exit 1
grep -q 'before replacing it:' "$config/blocked-warning" || exit 1

# Creating a user preset through a symlink updates its target and keeps a backup.
if [ "$TARGET" != Windows_NT ]; then
  mv "$conf" "$config/link-target"
  ln -s "$config/link-target" "$conf" || exit 1
  chmod 640 "$config/link-target"
  "$BIN" -c 'koshconf create --force kosh' 2>"$config/warnings" || exit 1
  [ -L "$conf" ] && grep -Fxq 'mood=kosh' "$config/link-target" &&
    cmp "$config/original" "$config/link-target.bak" || exit 1
  [ "$("$BIN_DIR/invoke-koshkit" stat -c %a "$config/link-target")" = 640 ] || exit 1
  XDG_CONFIG_HOME="$config/private"; export XDG_CONFIG_HOME
  (umask 077; "$BIN" -c 'koshconf create kosh' 2>"$config/warnings") || exit 1
  [ "$("$BIN_DIR/invoke-koshkit" stat -c %a "$XDG_CONFIG_HOME/kosh/kosh.conf")" = 600 ] || exit 1
fi
