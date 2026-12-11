#!/usr/bin/env bash
# Sourced by post-NN-*.sh. Run a scene with bash to replace its sibling GIF.
# Requires kosh, tmux, asciinema 3, agg, and Python 3 with Pillow.

POST=$(basename -- "$0" .sh)
KOSH_BIN=${KOSH_BIN:-$SCRIPTS/../../kosh}
KOSH_BIN=$(cd -- "$(dirname -- "$KOSH_BIN")" && pwd)/$(basename -- "$KOSH_BIN")
[ -x "$KOSH_BIN" ] || { echo "Missing executable: $KOSH_BIN" >&2; exit 1; }
KOSH_DEMO_DIRECTORY=$(mktemp -d "${TMPDIR:-/tmp}/kosh-post.XXXXXXXX")
. "$SCRIPTS/lib.sh"
trap 'T kill-server 2>/dev/null || :; rm -rf -- "$DEMO_DIRECTORY"' EXIT
DEMO_PAUSE_DIVISOR=1
DEMO_TYPE_DIVISOR=1.25
mkdir -p "$DEMO_HOME/.config/kosh" "$DEMO_DIRECTORY/bin" "$DEMO_DIRECTORY/work"
ln -s "$KOSH_BIN" "$DEMO_DIRECTORY/bin/kosh"
printf '%s\n' 'echo awoo' > "$DEMO_DIRECTORY/history"
cat > "$DEMO_HOME/.config/kosh/kosh.conf" <<'CONF'
mood = kosh
editor.hints.show_command_synopsis = off
editor.hints.show_live_diagnostics = off
editor.auto_close_brackets_and_quotes = off
CONF
# The editor prints its multiline confirmation in the hint area.
case $POST in
  post-01-*|post-02-*)
    printf '%s\n' 'editor.hints.show_command_synopsis = on' \
      >> "$DEMO_HOME/.config/kosh/kosh.conf" ;;
esac
cd -- "$DEMO_DIRECTORY/work"

start_post()
{
  POST_TITLE=$1
  # A clean home keeps user prompts, startup files and history out of the GIF.
  cat > "$DEMO_DIRECTORY/session" <<'SH'
#!/bin/sh
dot='\[\e[1;36m\]•\[\e[0m\] '
exec env -i PATH="$PATH" HOME="$POST_HOME" USER=kosh TERM=xterm-256color \
  LANG=en_US.UTF-8 PS1="$dot" RPS1=' ' KOSH_TRANSIENT_PS1="$dot" \
  KOSH_WELCOME="${POST_WELCOME-Welcome :3}" \
  KOSH_HISTORY_FILE="$POST_HISTORY" kosh --norc -i
SH
  chmod +x "$DEMO_DIRECTORY/session"
  export POST_HOME="$DEMO_HOME" POST_HISTORY="$DEMO_DIRECTORY/history"
  export PATH="$DEMO_DIRECTORY/bin:$PATH" POST_SESSION="$DEMO_DIRECTORY/session"
  export POST_CAST="$DEMO_DIRECTORY/casts/raw.cast" DEMO_ASCIINEMA
  printf '%s\n' 'set -g status off' 'set -g escape-time 0' \
    'set -g default-terminal xterm-256color' > "$DEMO_DIRECTORY/tmux.conf"
  T -f "$DEMO_DIRECTORY/tmux.conf" new-session -d -x "${POST_COLS:-44}" \
    -y "${POST_ROWS:-16}" -c "$PWD" \
    'exec "$DEMO_ASCIINEMA" rec -q -I -f asciicast-v2 -c '\''exec "$POST_SESSION"'\'' "$POST_CAST"'
  wait_for '•' 10
  pause 0.4
}

end_post()
{
  # The renderer cuts at this interrupt, before the cleanup keys are visible.
  key C-c
  pause 0.25
  key C-d
  finish
  python3 -B "$SCRIPTS/render-post.py" "$POST_CAST" "$SCRIPTS/$POST.gif" "$POST_TITLE"
}
