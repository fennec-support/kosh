#!/bin/sh

here=$(dirname "$0")
for probe in prompt menu picker; do
    BIN="$BIN" python3 "$here/editor_mouse_${probe}_pty.py" || exit 1
done
