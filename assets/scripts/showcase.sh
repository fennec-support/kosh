#!/usr/bin/env bash

#
#    This file is a part of the Koshka shell, (c) toiletbril, 2026
#    See the top-level LICENSE file for the licensing information.
#
# Records and renders the all-in-one kosh showcase GIF into
# assets/showcase-demo.gif. Shows: live flag synopsis and inline shellcheck
# diagnostics, interactive Tab path completion with right-hand preview and
# Ctrl-Enter multi-file picking, Ctrl-X Ctrl-F fuzzy file search with glob
# filtering, multi-cursor editing (Ctrl-V) with undo/redo (Ctrl-Z /
# Ctrl-Shift-Z) and Emacs M-x replace-regexp, polyglot linting (Dockerfile and
# Ansible playbook), arbitrary-precision decimal arithmetic, and built-in
# bench / koshkit utilities. Post-processes the GIF with a blurred-terminal
# square-logo intro and live pressed-keycap overlays.
#
# Usage: showcase.sh [OUTPUT_GIF]
# Needs: asciinema, agg, tmux, python3 (with Pillow), and ffmpeg.

set -eu

SCRIPTS=$(cd -- "$(dirname -- "$0")" && pwd)
ASSETS=$(dirname -- "$SCRIPTS")
ROOT=$(dirname -- "$ASSETS")

OUTPUT_GIF=${1:-$ASSETS/showcase-demo.gif}
DEMO_DIRECTORY=${KOSH_DEMO_DIRECTORY:-/tmp/kosh-demo}
mkdir -p "$DEMO_DIRECTORY"
DEMO_DIRECTORY=$(cd -- "$DEMO_DIRECTORY" && pwd -P)
DEMO_HOME=$DEMO_DIRECTORY/home
DEMO_SOCKET=kosh-showcase-$$
DEMO_ASCIINEMA=${ASCIINEMA:-asciinema}
KOSH_BIN=${KOSH_BIN:-$ROOT/kosh}

if [ ! -x "$KOSH_BIN" ]; then
  KOSH_BIN=$(command -v kosh)
fi

mkdir -p "$DEMO_DIRECTORY/casts" "$DEMO_HOME/.config/kosh/scripts" \
  "$DEMO_HOME/Downloads" "$DEMO_HOME/Projects"

# Populate a clean standalone demo workspace when setup.sh has not been run yet.
if [ ! -d "$DEMO_HOME/Projects/kosh/examples" ]; then
  mkdir -p "$DEMO_HOME/Projects/kosh"
  cp -R "$ROOT/examples" "$DEMO_HOME/Projects/kosh/examples"
  if [ -d "$ROOT/docs" ]; then
    cp -R "$ROOT/docs" "$DEMO_HOME/Projects/kosh/docs"
  fi
fi

# Ensure a clean git repo inside the demo project so the git branch prompt works.
if [ ! -d "$DEMO_HOME/Projects/kosh/.git" ]; then
  (
    cd "$DEMO_HOME/Projects/kosh"
    git init -q -b main
    git config user.name "kosh"
    git config user.email "kosh@example.com"
    git add -A
    git commit -q -m "init"
  )
fi

cat > "$DEMO_DIRECTORY/tmux-showcase.conf" << 'EOF'
set -g status off
set -g escape-time 0
set -g default-terminal xterm-256color
set -g extended-keys always
set -g extended-keys-format csi-u
EOF

cat > "$DEMO_DIRECTORY/showcase-env.sh" << EOF
#!/usr/bin/env bash
exec env -i HOME='$DEMO_HOME' USER='kosh' LOGNAME='kosh' \\
  TERM=xterm-256color LANG=en_US.UTF-8 \\
  PATH='$(dirname -- "$KOSH_BIN"):/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin' \\
  KOSH_HISTORY_FILE='$DEMO_DIRECTORY/history-showcase' "\$@"
EOF
chmod +x "$DEMO_DIRECTORY/showcase-env.sh"

# Create a kosh.conf tailored for the showcase: kosh mood + space after
# completed non-directory words so Ctrl-Enter multi-file picking works seamlessly.
cat > "$DEMO_HOME/.config/kosh/kosh.conf" << 'EOF'
mood = kosh
completion.add_space_after_completed_word = on-excluding-trailing-slash
editor.auto_close_brackets_and_quotes = on
EOF

cat > "$DEMO_DIRECTORY/history-showcase" << 'EOF'
git status
kosh --lint examples/Dockerfile examples/playbook.yml
kosh --format examples/messy.bash
bench -n 5 -N /usr/bin/true
tar -xzvf release.tar.gz -C ~/Downloads --strip-components=1 --exclude='*.log'
docker build -t kosh .
EOF

T()
{
  tmux -L "$DEMO_SOCKET" "$@"
}

cleanup()
{
  T kill-server 2>/dev/null || :
}
trap cleanup EXIT

scale()
{
  awk -v seconds="$1" -v divisor="$2" 'BEGIN { printf "%.4f", seconds / divisor }'
}

# pause SECONDS: waits SECONDS divided by DEMO_PAUSE_DIVISOR (default 1.0).
pause()
{
  sleep "$(scale "$1" "${DEMO_PAUSE_DIVISOR:-1.0}")"
}

# pause_screen [SECONDS]: generous breathing pause on command outputs / between screens.
pause_screen()
{
  pause "${1:-4.2}"
}

# jittered_delay BASE CHAR: returns a human-like randomized keystroke delay
# scaled by DEMO_TYPE_DIVISOR, with subtle extra hesitation on spaces, flags,
# punctuation, and occasional natural rhythm pauses.
jittered_delay()
{
  local base=$1 ch=$2

  awk -v base="$base" \
      -v div="${DEMO_TYPE_DIVISOR:-1.0}" \
      -v r1="$RANDOM" \
      -v r2="$RANDOM" \
      -v ch="$ch" '
    BEGIN {
      u1 = r1 / 32767.0
      u2 = r2 / 32767.0
      # Human typing jitter in [0.55, 1.60] around base
      mult = 0.55 + u1 * 1.05
      if (ch == " " || ch == "-" || ch == "/" || ch == "." || ch == "=" || ch == "'"'"'" || ch == "\"") {
        mult *= 1.20 + u2 * 0.40
      } else if (u2 > 0.90) {
        # Occasional brief thinking pause
        mult += 0.75 + u1 * 0.55
      }
      d = (base * mult) / div
      if (d < 0.020) d = 0.020
      printf "%.4f", d
    }'
}

# type_text TEXT [BASE_DELAY]: types TEXT one character at a time with
# randomized human-like cadence.
type_text()
{
  local text=$1 base=${2:-0.068} index ch

  for ((index = 0; index < ${#text}; index++)); do
    ch=${text:index:1}
    T send-keys -l -- "$ch"
    sleep "$(jittered_delay "$base" "$ch")"
  done
}

key()
{
  T send-keys "$@"
}

# Send raw hex bytes (e.g. CSI-u for Ctrl-Enter or Ctrl-Shift-Z).
raw_hex()
{
  T send-keys -H "$@"
}

keys_slow()
{
  local delay=$1 name

  shift
  for name in "$@"; do
    T send-keys "$name"
    sleep "$(jittered_delay "$delay" " ")"
  done
}
wait_for()
{
  local text=$1 limit=${2:-20} step

  for ((step = 0; step < limit * 10; step++)); do
    T capture-pane -p 2>/dev/null | grep -qF -- "$text" && return 0
    sleep 0.1
  done
  echo "showcase.sh: timed out waiting for: $text" >&2
  T capture-pane -p >&2

  return 1
}

finish()
{
  local step

  for ((step = 0; step < 300; step++)); do
    T has-session 2>/dev/null || return 0
    sleep 0.1
  done
  echo "showcase.sh: the recorded session did not exit" >&2
  T kill-server 2>/dev/null || :

  return 1
}

CAST_RAW="$DEMO_DIRECTORY/casts/showcase.cast"
CAST_RENDER="$DEMO_DIRECTORY/casts/showcase-render.cast"
GIF_RAW="$DEMO_DIRECTORY/casts/showcase-raw.gif"
# Record with -I so asciinema captures exact timestamps of every pressed key.
# Use -i 6 so generous pauses on command outputs are preserved intact.
# Use 32 rows so bench --extended (28 lines) fits cleanly in full.
T -f "$DEMO_DIRECTORY/tmux-showcase.conf" new-session -d -x 112 -y 32 \
  -c "$DEMO_HOME/Projects/kosh" \
  "$DEMO_ASCIINEMA rec -q -I --overwrite -i 6 -c '$DEMO_DIRECTORY/showcase-env.sh kosh' '$CAST_RAW'"

wait_for '•' 10
pause 0.7

# 1. Live command synopsis (explainshell-style, short flags — no Tab menu so synopsis stays visible)
type_text "tar -xzvf release.tar.gz -C ~/Downloads" 0.065
wait_for "changes the directory" 10
pause_screen 3.8
key C-u
pause 0.8

# Show live shellcheck-style error before pressing Enter, then run to show pre-run block
key Tab
wait_for "selecting completions" 10
pause 0.35
type_text "rm" 0.08
pause 0.3
key Tab
pause 0.3
type_text "-rf" 0.08
pause 0.3
key Tab
pause 0.3
type_text '$LOG_DIR/*.log' 0.072
pause 0.4
key Escape
wait_for "SC2086" 10
pause 2.4
key Enter
wait_for "SC2115" 10
pause_screen 4.4

# 2. Interactive Tab completion with right-hand preview + Ctrl-Enter multi-file picking
key C-l
pause 0.8
key Tab
wait_for "selecting completions" 10
pause 0.35
type_text "kosh" 0.075
pause 0.35
key Tab
pause 0.35
type_text "--li" 0.085
wait_for "--lint" 10
pause 0.45
key Tab
wait_for "examples/" 10
pause 0.8
# Highlight examples/ so right-hand preview shows its contents, then descend with Right
type_text "ex" 0.095
pause 1.4
key Right
wait_for "Dockerfile" 10
pause 1.8
# Pick examples/Dockerfile with Ctrl-Enter (CSI 13;5u) and stay in the menu
raw_hex 1b 5b 31 33 3b 35 75
pause 1.2
keys_slow 0.32 Down Down
pause 1.2
# Accept examples/playbook.yml with Tab, then run
key Tab
pause 0.8
key Enter
wait_for "warnings generated" 10
pause_screen 4.6

# 3. Fuzzy file picker (Ctrl-X Ctrl-F) launched straight from an open Tab menu, with glob (*.bash)
key C-l
pause 0.8
key Tab
wait_for "selecting completions" 10
pause 0.35
type_text "kosh" 0.075
pause 0.3
key Tab
pause 0.35
type_text "--fo" 0.085
wait_for "--format" 10
pause 0.45
key Tab
pause 0.5
key C-x C-f
wait_for "fuzzy file search" 10
pause 1.2
type_text "*.bash" 0.095
wait_for "messy.bash" 10
pause 1.5
key Down
pause 0.6
key Up
pause 0.65
key Enter
pause 0.8
key Enter
wait_for "esac" 10
pause_screen 4.2

# 4. Multi-cursor editing (Ctrl-V) + undo/redo (Ctrl-Z / Ctrl-Shift-Z) + Emacs M-x replace-regexp
key C-l
pause 0.8
key Tab
wait_for "selecting completions" 10
pause 0.3
type_text "echo" 0.075
pause 0.25
key Tab
pause 0.25
type_text "hello" 0.068
pause 0.2
key Escape
pause 0.2
key M-Enter
pause 0.25
key Tab
wait_for "selecting completions" 10
pause 0.25
type_text "echo" 0.075
pause 0.25
key Tab
pause 0.25
type_text "world" 0.068
pause 0.2
key Escape
pause 0.2
key M-Enter
pause 0.25
key Tab
wait_for "selecting completions" 10
pause 0.25
type_text "echo" 0.075
pause 0.25
key Tab
pause 0.25
type_text "koshka" 0.068
pause 0.25
key Escape
pause 0.75
key C-Home
pause 0.5
key C-v
pause 0.85
keys_slow 0.34 Down Down
pause 0.8
key End
pause 0.5
type_text " :3" 0.095
pause 1.2
key Escape
pause 0.75
# Undo and Redo with Ctrl-Z and Ctrl-Shift-Z (CSI 122;6u)
key C-z
pause 1.2
raw_hex 1b 5b 31 32 32 3b 36 75
pause 1.2
# M-x replace-regexp across the multi-line buffer
key M-x
wait_for "M-x" 10
pause 0.75
type_text "replace-regexp" 0.065
pause 0.55
key Enter
pause 0.7
type_text "echo" 0.085
pause 0.5
key Enter
pause 0.7
type_text "echo '>>'" 0.072
pause 0.5
key Enter
wait_for "echo '>>'" 10
pause 1.6
key Enter
pause 0.55
key Enter
wait_for ">> koshka :3" 10
pause_screen 4.0

# 5. Arbitrary-precision decimal arithmetic + koshkit ls --tree
key C-l
pause 0.8
key Tab
wait_for "selecting completions" 10
pause 0.3
type_text "echo" 0.075
pause 0.25
key Tab
pause 0.25
type_text '"7.0/2 = $((7.0 / 2)),  2^100 = $((2 ** 100))"' 0.062
pause 0.65
key Enter
wait_for "1267650600228229401496703205376" 10
pause 3.2

key Tab
wait_for "selecting completions" 10
pause 0.35
type_text "koshk" 0.075
wait_for "koshkit" 10
pause 0.35
key Tab
pause 0.35
type_text "ls" 0.08
pause 0.3
key Tab
pause 0.35
type_text "--tr" 0.085
wait_for "--tree" 10
pause 0.4
key Tab
pause 0.35
type_text "-L 1 ex" 0.075
wait_for "examples/" 10
pause 0.8
key Tab
pause 0.45
key Enter
wait_for "playbook.yml" 10
pause_screen 3.8

# 6. Built-in bench --extended (own screen so all 28 metric rows fit cleanly)
key C-l
pause 0.8
key Tab
wait_for "selecting completions" 10
pause 0.35
type_text "bench" 0.075
pause 0.3
key Tab
pause 0.35
type_text "--ex" 0.085
wait_for "--extended" 10
pause 0.45
key Tab
pause 0.35
type_text "-n 5 -N /usr/bin/tru" 0.072
wait_for "/usr/bin/true" 10
pause 0.9
key Tab
pause 0.45
key Enter
wait_for "logical writes" 15
pause_screen 4.8

key C-d
finish

# Strip NBSP for agg (agg draws U+00A0 as a euro sign).
NO_BREAK_SPACE=$(printf '\302\240')
sed "s/$NO_BREAK_SPACE/ /g" "$CAST_RAW" > "$CAST_RENDER"

# Render base GIF with agg (matching -i 6 idle limit)
"${AGG:-agg}" --theme kanagawa-dragon --font-family "JetBrains Mono" \
  --font-size 16 --idle-time-limit 6 --last-frame-duration 2.8 \
  "$CAST_RENDER" "$GIF_RAW" > /dev/null 2>&1
# Composite blurred square-logo intro + live keycap overlays
python3 "$SCRIPTS/postprocess.py" "$GIF_RAW" "$CAST_RAW" \
  "$ASSETS/favicon.png" "$OUTPUT_GIF" 1.0

echo "Recorded $OUTPUT_GIF."
