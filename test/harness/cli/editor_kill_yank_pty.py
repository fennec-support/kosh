#!/usr/bin/env python3
#
#    This file is a part of the Koshka shell, (c) toiletbril, 2026
#    See the top-level LICENSE file for the licensing information.
#
# This test checks readline editing keys against the screen of a real PTY.
# Ctrl-K and consecutive Ctrl-W kills fill the kill ring. The test checks
# Ctrl-Y and Alt-Y, Ctrl-T and Alt-T, and Backspace on a skin tone emoji.
# Backspace deletes the whole emoji. Alt-. walks through the last words of
# history entries. Ctrl-X Ctrl-E runs a VISUAL script that rewrites the line
# without executing it. If the script stops itself, the shell continues it
# and removes its temporary file. If a terminal read stops the script or it
# stops too many times, the shell ends it with its stop status. If it writes
# control bytes, the shell displays them in caret notation and omits them
# from the history file.
#
# An unescaped trailing backslash continues the line. The shell joins the
# lines only outside quotes, and history keeps both physical lines. A lone
# Ctrl-X lists its chords on the hint rows until the next key resolves it.
# An arrow still works after Ctrl-X. At the prompt Ctrl-Z undoes an edit
# without suspending the shell. Ctrl-Shift-Z redoes it in both kitty and
# xterm encodings. Alt-T preserves trailing blanks. In vi mode, :s with g
# replaces every match and :u undoes it. Alt-X opens the M-x minibuffer. Its
# hint lists the commands and Tab completes a command. After replace-string
# replaces every occurrence, Ctrl-X z repeats it and M-x undo undoes the
# repeat. Vi mode ignores Ctrl-X and uses :e to edit the line in VISUAL.
# Ctrl-X Ctrl-C ends the shell in Emacs mode.
#
# At the prompt, typing replaces a Shift-Left selection. Ctrl-V gives each
# new cursor a row with a copy of the selection. At the end of the line,
# Shift-Right accepts the ghost without selecting it. If Shift-Up recalls
# history, the stale ghost disappears. Alt-U, Alt-C, and Alt-L change the case
# of the next word, including when the terminal sends a kitty key report.
# Alt-\ deletes the spaces around the cursor. Ctrl-X s does nothing at the
# shell prompt.
#
# In Slurp, Enter starts a new line. Ctrl-X s saves and continues editing;
# :wq saves and quits, and :q! quits without saving. Slurp rewrites a file
# in place in a shared directory and removes its backup. If another file
# replaces the open file, Slurp refuses to overwrite it and continues editing.
# It refuses binary files. Saving preserves the file mode. If Slurp cannot
# write its replacement beside the file, the original stays unchanged.
# When a file exceeds the terminal height, the visible rows follow the caret.
# Up on the first line recalls no shell history, and saving keeps every line.
#
# The Slurp buffer has no completion, ghost text, or hint rows. In Emacs or
# Vi insert mode, Tab inserts a literal tab. In Vi normal mode it does nothing.
# Neither Shift-Tab nor Ctrl-Space triggers completion, regardless of file type
# or completion.on_tab. Tabs display as blank columns. The M-x, :set, and fuzzy
# picker minibuffers retain Tab completion and their hints. A colon command
# acts only on the selected lines if it starts from a vi visual selection.
# The keys o, j, J, and } edit file lines. When a file exceeds 64 KiB, Tab
# inserts a tab, Ctrl-G keeps the line, and Ctrl-X i shows no word hint. In a
# text file M-x get-option shows the option and M-x format-buffer leaves the
# file unchanged.
#
# Ctrl-R and Ctrl-S search backward and forward. Alt-< and Ctrl-End go to the
# start and end of the file. In vi mode, / searches and n repeats the search.
# Closing a ? search preserves the direction of n. By default gqq wraps a long
# line at 80 columns; editor.wrap_width can specify another width. The . key
# repeats a visual gq. In :set, the no prefix turns an option off, a question
# mark shows it, and Tab completes its name. M-x set-option lists matching
# options, completes a name with Tab, and sets the option. :format formats
# the row. If the source does not parse, M-x format reports the error and
# leaves the source alone. The shell runs a pasted script in full even when it
# exceeds 16 kilobytes.
#
# At the prompt the shell requests kitty and xterm extended keys. It withdraws
# the requests before command output and around the external editor. An option
# disables the requests. The table gives the expected line for every editing
# Ctrl and Alt key and for Ctrl-X Ctrl-U. Each must produce that line from its
# kitty, modifyOtherKeys, or legacy encoding. Terminals that ignore the request
# send legacy bytes; Ctrl-^ is the legacy redo key. PROMPT_COMMAND sees the
# usual terminal mode, and the shell requests extended keys after its output.
# Kitty-encoded Enter, Ctrl-C, Ctrl-X, and Escape act like their legacy bytes
# in the line, menu, chord, and vi mode. Bracketed paste still works. Ctrl-D
# on an empty line ends the shell after it withdraws its requests. If SIGABRT
# or SIGSEGV kills the shell at the prompt, it still withdraws the requests
# and restores terminal modes. The test uses the terminal model and session
# from the ghost and menu probe. Each check prints one stable PASS line for
# the golden output.

import os
import re
import shutil
import shlex
import signal
import sys
import tempfile
import termios
import time

from editor_ghost_menu_pty import (BACKSPACE, DOWN, LEFT, RIGHT, WAIT_SECONDS,
                                   Report, Screen, Session, clear_line, did_exit_cleanly,
                                   has_hint, get_state, is_line, settle, UP, ESCAPE)


CTRL_A = b"\x01"
CTRL_C = b"\x03"
CTRL_E = b"\x05"
CTRL_K = b"\x0b"
CTRL_T = b"\x14"
CTRL_W = b"\x17"
CTRL_X = b"\x18"
CTRL_X_CTRL_E = b"\x18\x05"
CTRL_X_CTRL_F = b"\x18\x06"
CTRL_Y = b"\x19"
CTRL_U = b"\x15"
CTRL_V = b"\x16"
CTRL_Z = b"\x1a"
SHIFT_HOME = b"\x1b[1;2H"
SHIFT_LEFT = b"\x1b[1;2D"
SHIFT_RIGHT = b"\x1b[1;2C"
SHIFT_UP = b"\x1b[1;2A"
CTRL_SHIFT_Z_KITTY = b"\x1b[122;6u"
CTRL_SHIFT_Z_XTERM = b"\x1b[27;6;90~"
ALT_DOT = b"\x1b."
ALT_T = b"\x1bt"
ALT_X = b"\x1bx"
ALT_Y = b"\x1by"
EXTENDED_KEYS_ON = b"\x1b[>4;1m\x1b[>5u"
EXTENDED_KEYS_OFF = b"\x1b[<u\x1b[>4m"
KITTY_ALT_B = b"\x1b[98;3u"
KITTY_CTRL_A = b"\x1b[97;5u"
KITTY_CTRL_C = b"\x1b[99;5u"
KITTY_CTRL_D = b"\x1b[100;5u"
KITTY_CTRL_U = b"\x1b[117;5u"
KITTY_CTRL_W = b"\x1b[119;5u"
KITTY_CTRL_X = b"\x1b[120;5u"
KITTY_CTRL_Z = b"\x1b[122;5u"
KITTY_ENTER = b"\x1b[13u"
KITTY_ESCAPE = b"\x1b[27u"
VI_COMMAND_CURSOR = b"\x1b[2 q"
BRACKETED_PASTE_OFF = b"\x1b[?2004l"
SHELL_PICKER_HELP = "fuzzy file search, tab or enter to insert, right to descend"
PICKER_HELP = "search to open another file"
PICKER_BLUE = ((5, 26), (2, 40, 102, 206))
PICKER_DIRECTORY = "./a-browser/"
PICKER_CHILD = "./a-browser/child.txt"
PICKER_NESTED = "./a-browser/deep space.txt"


def read_bytes(path):
    try:
        with open(path, "rb") as handle:
            return handle.read()
    except OSError:
        return b""


def read_text(path):
    return read_bytes(path).decode("utf-8", "replace")


def write_script(path, body):
    with open(path, "w") as handle:
        handle.write("#!/bin/sh\n" + body)
    os.chmod(path, 0o755)


def has_output(text, count):
    return lambda screen: (screen.count_lines(text) == count
                           and is_line("")(screen))


def has_message(text, typed):
    return lambda screen: (any(text in line for line in screen.get_lines())
                           and is_line(typed)(screen))


def submit(session, report, name, text, count=1):
    session.send(b"\r")
    report.record(name, session, has_output(text, count))


def get_raw_since(session, mark):
    return bytes(session.raw[mark:])


def is_withdrawn_around(session, mark, output):
    def do_check(screen):
        raw = get_raw_since(session, mark)
        withdrawn = raw.find(EXTENDED_KEYS_OFF)
        shown = raw.find(output)
        return (0 <= withdrawn < shown
                and raw.find(EXTENDED_KEYS_ON, shown) > shown)
    return do_check


def is_requested_after(session, mark, output):
    def do_check(screen):
        raw = get_raw_since(session, mark)
        shown = raw.find(output)
        return (shown >= 0
                and raw.rfind(EXTENDED_KEYS_ON, 0, shown)
                < raw.rfind(EXTENDED_KEYS_OFF, 0, shown)
                and raw.find(EXTENDED_KEYS_ON, shown) > shown)
    return do_check


def has_usual_modes(path):
    def do_check(screen):
        modes = read_text(path).split()
        return ("icanon" in modes and "isig" in modes
                and "-icanon" not in modes and "-isig" not in modes)
    return do_check


def is_zombie(pid):
    try:
        with open("/proc/%d/stat" % pid) as handle:
            return handle.read().rsplit(")", 1)[1].split()[0] == "Z"
    except OSError:
        return True


def has_exited(session):
    def do_check(screen):
        deadline = time.monotonic() + WAIT_SECONDS
        while not is_zombie(session.pid):
            if time.monotonic() >= deadline:
                return False
            time.sleep(0.01)
        return True
    return do_check


def kitty_key(code, modifier):
    return b"\x1b[%d;%du" % (code, modifier)


def xterm_key(code, modifier):
    return b"\x1b[27;%d;%d~" % (modifier, code)


CTRL = 5
ALT = 3
CTRL_SHIFT = 6


def same_code(name, prelude, legacy, code, modifier):
    return (name, prelude, legacy, kitty_key(code, modifier),
            xterm_key(code, modifier))


KEY_TABLE = (
    same_code("ctrl-a", b"", b"\x01", 97, CTRL),
    same_code("ctrl-b", b"", b"\x02", 98, CTRL),
    same_code("ctrl-d", b"", b"\x04", 100, CTRL),
    same_code("ctrl-e", b"", b"\x05", 101, CTRL),
    same_code("ctrl-f", b"", b"\x06", 102, CTRL),
    same_code("ctrl-h", b"", b"\x08", 104, CTRL),
    same_code("ctrl-k", b"", CTRL_K, 107, CTRL),
    same_code("ctrl-t", b"", CTRL_T, 116, CTRL),
    same_code("ctrl-u", b"", CTRL_U, 117, CTRL),
    same_code("ctrl-w", b"", CTRL_W, 119, CTRL),
    same_code("ctrl-y", CTRL_W, CTRL_Y, 121, CTRL),
    same_code("ctrl-z", CTRL_W, CTRL_Z, 122, CTRL),
    ("ctrl-underscore", CTRL_W, b"\x1f", kitty_key(45, CTRL_SHIFT),
     xterm_key(95, CTRL_SHIFT)),
    ("ctrl-shift-z", CTRL_W + CTRL_Z, b"\x1e", kitty_key(122, CTRL_SHIFT),
     xterm_key(90, CTRL_SHIFT)),
    ("ctrl-backspace", b"", b"\x08", kitty_key(127, CTRL),
     xterm_key(8, CTRL)),
    same_code("alt-b", b"", b"\x1bb", 98, ALT),
    same_code("alt-f", b"", b"\x1bf", 102, ALT),
    same_code("alt-d", b"", b"\x1bd", 100, ALT),
    same_code("alt-t", b"", ALT_T, 116, ALT),
    same_code("alt-y", CTRL_W + RIGHT + CTRL_K + CTRL_Y, ALT_Y, 121, ALT),
    same_code("alt-dot", b"", ALT_DOT, 46, ALT),
    ("alt-backspace", b"", b"\x1b\x7f", kitty_key(127, ALT),
     xterm_key(127, ALT)),
    ("ctrl-x-ctrl-u", CTRL_W, CTRL_X + CTRL_U,
     kitty_key(120, CTRL) + kitty_key(117, CTRL),
     xterm_key(120, CTRL) + xterm_key(117, CTRL)),
)

# The line after each key, from "echo one two three" with the caret between the
# t and the h of "three", the prelude, the key, and a typed X. Ctrl-F starts the
# incremental history search, which the typed X ends at the caret. Alt-B from
# inside a word stops after the previous word. Alt-. inserts the last word of
# the previous command.
KEY_RESULTS = {
    "ctrl-a": "Xecho one two three",
    "ctrl-b": "echo one two Xthree",
    "ctrl-d": "echo one two tXree",
    "ctrl-e": "echo one two threeX",
    "ctrl-f": "echo one two tXhree",
    "ctrl-h": "echo one two Xhree",
    "ctrl-k": "echo one two tX",
    "ctrl-t": "echo one two htXree",
    "ctrl-u": "Xhree",
    "ctrl-w": "echo one two Xhree",
    "ctrl-y": "echo one two tXhree",
    "ctrl-z": "echo one two tXhree",
    "ctrl-underscore": "echo one two tXhree",
    "ctrl-shift-z": "echo one two Xhree",
    "ctrl-backspace": "echo one two Xhree",
    "alt-b": "echo one two Xthree",
    "alt-f": "echo one two threeX",
    "alt-d": "echo one two tX",
    "alt-t": "echo one three twoX",
    "alt-y": "echo one two htX",
    "alt-dot": "echo one two tvi-ex-offXhree",
    "alt-backspace": "echo one two Xhree",
    "ctrl-x-ctrl-u": "echo one two tXhree",
}


class ChordHint:
    """Tracks the hint rows a pending chord adds to the rows already shown."""

    def __init__(self, session):
        settle(session, 0.3)
        self.plain_rows = session.screen.get_hint_rows()
        self.rows = None

    def is_shown(self, screen):
        rows = screen.get_hint_rows()
        if rows == self.plain_rows:
            return False
        self.rows = rows
        return True

    def is_gone(self, screen):
        return self.rows is not None and screen.get_hint_rows() != self.rows


def get_typed(screen):
    state = screen.get_typed_and_ghost()
    return None if state is None else state[0]


def run_key_table_checks(session, report):
    def do_apply(prelude, key):
        session.send(b"echo one two three" + LEFT * 4)
        session.wait_until(is_line("echo one two three"))
        session.send(prelude + key + b"X")
        session.wait_until(lambda screen: "X" in (get_typed(screen) or ""))
        session.pump(0.1)
        typed = get_typed(session.screen)
        clear_line(session)
        return typed

    for name, prelude, legacy, kitty, xterm in KEY_TABLE:
        if legacy == ALT_Y:
            do_apply(prelude, legacy)
        expected = do_apply(prelude, legacy)
        typed = [do_apply(prelude, kitty), do_apply(prelude, xterm)]
        if expected != KEY_RESULTS[name] or typed != [expected, expected]:
            sys.stderr.write("%s: want %r, legacy %r, kitty and xterm %r\n"
                             % (name, KEY_RESULTS[name], expected, typed))
        report.record("%s-acts-the-same-in-every-encoding" % name, session,
                      lambda screen: expected == KEY_RESULTS[name]
                      and typed == [expected, expected])


def run_extended_key_checks(session, report, directory):
    mark = len(session.raw)
    session.send(b"printf 'kitty-%s\\n' 42" + KITTY_ENTER)
    report.record("kitty-enter-runs-the-line", session,
                  has_output("kitty-42", 1))
    report.record("extended-keys-withdrawn-before-output", session,
                  is_withdrawn_around(session, mark, b"kitty-42\r\n"))

    session.send(b"echo doomed")
    session.wait_until(is_line("echo doomed"))
    session.send(KITTY_CTRL_C)
    report.record("kitty-ctrl-c-interrupts-the-line", session, is_line(""))

    session.send(b"echo ab")
    session.wait_until(is_line("echo ab"))
    session.send(KITTY_CTRL_W)
    session.wait_until(is_line("echo"))
    chord_hint = ChordHint(session)
    session.send(KITTY_CTRL_X)
    report.record("kitty-ctrl-x-shows-what-it-waits-for", session,
                  chord_hint.is_shown)
    session.send(KITTY_CTRL_U)
    report.record("kitty-ctrl-x-ctrl-u-undoes", session, is_line("echo ab"))
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))

    session.send(b"s\t")
    session.wait_until(lambda screen: screen.get_menu() is not None)
    session.send(KITTY_ESCAPE)
    report.record("kitty-escape-closes-the-menu", session,
                  lambda screen: screen.get_menu() is None
                  and is_line("s")(screen))
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))

    session.send(b"\x1b[200~echo pasted\x1b[201~")
    report.record("paste-arrives-under-extended-keys", session,
                  is_line("echo pasted"))
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))

    session.send(CTRL_V + b"\x1b[200~echo modal-paste\nsecond-paste-line\x1b[201~")
    report.record("multicursor-paste-stays-in-the-buffer", session,
                  lambda screen: is_line("echo modal-paste")(screen)
                  and screen.get_lines()[screen.get_prompt_row() + 1].strip()
                  == "second-paste-line")
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))

    session.send(b"set -o vi; echo vi-on\r")
    session.wait_until(has_output("vi-on", 1))
    session.send(b"echo abc")
    session.wait_until(is_line("echo abc"))
    mark = len(session.raw)
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: VI_COMMAND_CURSOR
                       in get_raw_since(session, mark))
    session.send(b"x")
    report.record("kitty-escape-enters-vi-command-mode", session,
                  is_line("echo ab"))
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))
    session.send(b"set -o emacs; echo emacs-on\r")
    session.wait_until(has_output("emacs-on", 1))

    session.send(b"koshconf set editor.request_extended_key_reports off; echo option-off\r")
    session.wait_until(has_output("option-off", 1))
    mark = bytes(session.raw).rfind(b"option-off\r\n")
    session.send(b"echo plain-keys\r")
    session.wait_until(has_output("plain-keys", 1))
    report.record("option-off-sends-no-request", session,
                  lambda screen: EXTENDED_KEYS_ON
                  not in get_raw_since(session, mark))
    session.send(b"koshconf set editor.request_extended_key_reports on; echo option-on\r")
    session.wait_until(has_output("option-on", 1))

    mark = len(session.raw)
    session.send(b"PROMPT_COMMAND='tty-modes > \"$HOME/tty-modes\"; "
                 b"echo prompt-command-$((40 + 2))'\r")
    report.record("prompt-command-sees-the-usual-terminal", session,
                  has_usual_modes(os.path.join(directory, "tty-modes")))
    report.record("extended-keys-requested-after-the-prompt-command",
                  session,
                  is_requested_after(session, mark, b"prompt-command-42\r\n"))
    session.send(b"unset PROMPT_COMMAND\r")
    session.wait_until(is_line(""))

    mark = len(session.raw)
    session.send(KITTY_CTRL_D)
    report.record("kitty-ctrl-d-ends-the-shell", session,
                  lambda screen: has_exited(session)(screen)
                  and EXTENDED_KEYS_OFF in get_raw_since(session, mark))


def run_vi_ex_checks(session, report):
    session.send(b"set -o vi; echo vi-ex-on\r")
    session.wait_until(has_output("vi-ex-on", 1))
    session.send(b"echo foo foo")
    session.wait_until(is_line("echo foo foo"))
    mark = len(session.raw)
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: VI_COMMAND_CURSOR
                       in get_raw_since(session, mark))
    session.send(b":")
    session.wait_until(has_minibuffer(":"))
    session.send(b"s/foo/bar/g\r")
    report.record("vi-ex-substitute-replaces-every-match", session,
                  is_line("echo bar bar"))
    session.send(b":")
    session.wait_until(has_minibuffer(":"))
    session.send(b"u\r")
    report.record("vi-ex-undo-restores-the-line", session,
                  is_line("echo foo foo"))
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))
    mark = len(session.raw)
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: VI_COMMAND_CURSOR
                       in get_raw_since(session, mark))
    session.send(b":")
    session.wait_until(has_minibuffer(":"))
    session.send(b"set noeditor.auto_close_brackets_and_quotes\r")
    report.record("vi-ex-set-turns-an-option-off", session,
                  has_minibuffer("editor.auto_close_brackets_and_quotes=off"))
    session.send(b":")
    session.wait_until(has_minibuffer(":"))
    session.send(b"set editor.auto_close_brackets_and_quotes?\r")
    report.record("vi-ex-set-query-shows-the-value", session,
                  has_minibuffer("editor.auto_close_brackets_and_quotes=off"))
    session.send(b":")
    session.wait_until(has_minibuffer(":"))
    session.send(b"set editor.auto_cl\t")
    report.record("vi-ex-set-completes-the-option", session,
                  has_minibuffer(":set editor.auto_close_brackets_and_quotes"))
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: not has_minibuffer(
        ":set editor.auto_close_brackets_and_quotes")(screen))
    session.send(b"i")
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))
    session.send(b"echo   formatted")
    session.wait_until(is_line("echo   formatted"))
    mark = len(session.raw)
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: VI_COMMAND_CURSOR
                       in get_raw_since(session, mark))
    session.send(b":")
    session.wait_until(has_minibuffer(":"))
    session.send(b"format\r")
    report.record("vi-ex-format-formats-the-row", session,
                  is_line("echo formatted"))
    session.send(b"i")
    session.send(KITTY_CTRL_C)
    session.wait_until(is_line(""))
    session.send(b"set -o emacs; echo vi-ex-off\r")
    session.wait_until(has_output("vi-ex-off", 1))


def has_minibuffer(text):
    return lambda screen: any(line.strip() == text
                              for line in screen.get_lines())


def run_minibuffer_checks(session, report):
    session.send(b"echo aa aa")
    session.wait_until(is_line("echo aa aa"))
    session.send(ALT_X)
    report.record("alt-x-hint-lists-commands", session,
                  lambda screen: has_minibuffer("pressed M-x")(screen)
                  and has_hint("replace-string")(screen))
    session.send(b"replace-s\t")
    report.record("alt-x-tab-completes-the-command", session,
                  has_minibuffer("M-x replace-string"))
    session.send(b"\r")
    session.wait_until(has_minibuffer("Replace string:"))
    session.send(b"aa\r")
    session.wait_until(has_minibuffer("Replace string aa with:"))
    session.send(b"b\r")
    report.record("alt-x-replace-string-replaces-every-match", session,
                  is_line("echo b b"))
    session.send(b" aa")
    session.wait_until(is_line("echo b b aa"))
    session.send(CTRL_X + b"z")
    report.record("ctrl-x-z-repeats-the-replacement", session,
                  is_line("echo b b b"))
    session.send(ALT_X + b"undo\r")
    report.record("alt-x-undo-undoes-the-repeat", session,
                  is_line("echo b b aa"))
    clear_line(session)
    session.send(ALT_X + b"set-option\r")
    session.wait_until(has_minibuffer("Set option:"))
    session.send(b"editor.auto_close_br")
    report.record("alt-x-set-option-lists-matching-options", session,
                  has_hint("editor.auto_close_brackets_and_quotes"))
    session.send(b"\t")
    report.record("alt-x-set-option-completes-the-option", session,
                  has_minibuffer(
                      "Set option: editor.auto_close_brackets_and_quotes"))
    session.send(b"\ron\r")
    report.record("alt-x-set-option-sets-the-value", session,
                  has_minibuffer("editor.auto_close_brackets_and_quotes=on"))
    session.send(b"echo (")
    session.wait_until(is_line("echo ("))
    session.send(ALT_X + b"format\r")
    report.record("alt-x-format-reports-a-parse-error", session,
                  lambda screen: has_minibuffer("M-x format")(screen)
                  and is_line("echo (")(screen))
    clear_line(session)


def run_checks(binary, directory, command_directory, report):
    session = Session(binary, directory, command_directory)
    try:
        if not report.record("startup-prompt", session, is_line("")):
            return
        report.record("extended-keys-requested-at-the-prompt", session,
                      lambda screen: EXTENDED_KEYS_ON in bytes(session.raw))

        session.send(b"alpha beta gamma")
        session.wait_until(is_line("alpha beta gamma"))
        session.send(CTRL_A + CTRL_K)
        report.record("ctrl-k-kills-the-line", session, is_line(""))
        session.send(b"echo ")
        session.wait_until(lambda screen: screen.get_typed_and_ghost() is not None
                           and screen.get_typed_and_ghost()[0] == "echo")
        session.send(CTRL_Y)
        report.record("ctrl-y-yanks-the-kill", session,
                      is_line("echo alpha beta gamma"))
        submit(session, report, "yanked-line-runs", "alpha beta gamma")

        session.send(b"echo x one two")
        session.wait_until(is_line("echo x one two"))
        session.send(CTRL_W + CTRL_W + CTRL_W)
        report.record("ctrl-w-kills-words", session, is_line("echo x"))
        session.send(CTRL_Y)
        report.record("ctrl-y-yanks-the-joined-kills", session,
                      is_line("echo x one two"))
        session.send(ALT_Y)
        report.record("alt-y-cycles-to-the-older-kill", session,
                      is_line("echo x alpha beta gamma"))
        session.send(ALT_Y)
        report.record("alt-y-wraps-to-the-newest-kill", session,
                      is_line("echo x one two"))
        submit(session, report, "cycled-line-runs", "x one two")

        session.send(b"echo ab")
        session.wait_until(is_line("echo ab"))
        session.send(CTRL_T)
        report.record("ctrl-t-transposes-characters", session,
                      is_line("echo ba"))
        clear_line(session)

        session.send("echo \U0001F44B\U0001F3FF end".encode())
        session.wait_until(is_line("echo \U0001F44B\U0001F3FF end"))
        session.send(LEFT * 4 + BACKSPACE + b"Q")
        report.record("backspace-erases-a-skin-tone-emoji-whole", session,
                      is_line("echo Q end"))
        clear_line(session)

        session.send(b"echo first second")
        session.wait_until(is_line("echo first second"))
        session.send(ALT_T)
        report.record("alt-t-transposes-words", session,
                      is_line("echo second first"))
        submit(session, report, "transposed-line-runs", "second first")

        session.send(b"echo ")
        session.wait_until(lambda screen: screen.get_typed_and_ghost() is not None
                           and screen.get_typed_and_ghost()[0] == "echo")
        session.send(ALT_DOT)
        report.record("alt-dot-inserts-the-last-word", session,
                      is_line("echo first"))
        session.send(ALT_DOT)
        report.record("alt-dot-walks-back", session, is_line("echo two"))
        session.send(ALT_DOT)
        report.record("alt-dot-walks-further-back", session,
                      is_line("echo gamma"))
        submit(session, report, "last-word-line-runs", "gamma")

        script = os.path.join(command_directory, "fake-visual")
        session.send(("VISUAL=%s\r" % script).encode())
        session.wait_until(is_line(""))
        session.send(b"echo draft")
        session.wait_until(is_line("echo draft"))
        mark = len(session.raw)
        session.send(CTRL_X_CTRL_E)
        report.record("ctrl-x-ctrl-e-replaces-the-line", session,
                      lambda screen: is_line("echo draft EDITED")(screen)
                      and screen.count_lines("draft EDITED") == 0)
        report.record("extended-keys-withdrawn-for-the-editor", session,
                      lambda screen: 0 <= get_raw_since(session, mark).find(
                          EXTENDED_KEYS_OFF)
                      < get_raw_since(session, mark).find(EXTENDED_KEYS_ON))
        submit(session, report, "edited-line-runs-on-enter", "draft EDITED")

        stopping_script = os.path.join(command_directory, "stopping-visual")
        session.send(("VISUAL=%s\r" % stopping_script).encode())
        session.wait_until(is_line(""))
        session.send(b"echo paused")
        session.wait_until(is_line("echo paused"))
        session.send(CTRL_X_CTRL_E)
        report.record("stopped-editor-is-continued", session,
                      is_line("echo paused RESUMED"))
        edited_path_file = os.path.join(directory, "edited-path")
        report.record("stopped-editor-temp-file-is-removed", session,
                      lambda screen: os.path.exists(edited_path_file)
                      and not os.path.exists(read_text(edited_path_file)))
        submit(session, report, "continued-edit-runs-on-enter",
               "paused RESUMED")

        control_script = os.path.join(command_directory, "control-visual")
        session.send(("VISUAL=%s\r" % control_script).encode())
        session.wait_until(is_line(""))
        session.send(b": draft")
        session.wait_until(is_line(": draft"))
        mark = len(session.raw)
        session.send(CTRL_X_CTRL_E)
        report.record("control-bytes-in-the-line-draw-visibly", session,
                      lambda screen: is_line(": a^[]0;PWN^Gb")(screen)
                      and b"PWN\x07" not in bytes(session.raw[mark:]))
        session.send(b"\r")
        session.wait_until(is_line(""))
        session.send(b"echo after-control\r")
        report.record("history-keeps-working-after-control-bytes", session,
                      has_output("after-control", 1))
        history_path = os.path.join(directory, "history")
        report.record("history-file-holds-no-control-bytes", session,
                      lambda screen: b"\x1b" not in read_bytes(history_path)
                      and b"echo after-control" in read_bytes(history_path))

        session.send(b"echo 'quoted\\\r")
        session.send(b"tail'\r")
        report.record("quoted-continuation-keeps-the-backslash", session,
                      has_output("quoted\\", 1))
        session.send(b"echo plain \\\r")
        session.send(b"joined\r")
        report.record("continuation-joins-in-the-shell", session,
                      has_output("plain joined", 1))
        session.send(b"echo escaped-end\\\\\r")
        report.record("escaped-trailing-backslash-submits", session,
                      has_output("escaped-end\\", 1))
        report.record("history-file-keeps-continuation-lines", session,
                      lambda screen: b"echo 'quoted\\\\\\ntail'"
                      in read_bytes(history_path)
                      and b"echo plain \\\\\\njoined"
                      in read_bytes(history_path))

        session.send(b"echo ab")
        session.wait_until(is_line("echo ab"))
        chord_hint = ChordHint(session)
        session.send(CTRL_X)
        report.record("ctrl-x-shows-what-it-waits-for", session,
                      lambda screen: is_line("echo ab")(screen)
                      and chord_hint.is_shown(screen))
        session.send(LEFT)
        session.send(b"Z")
        report.record("ctrl-x-hint-leaves-with-the-arrow", session,
                      lambda screen: is_line("echo aZb")(screen)
                      and chord_hint.is_gone(screen))
        clear_line(session)

        session.send(b"echo ab")
        session.wait_until(is_line("echo ab"))
        session.send(CTRL_W)
        session.wait_until(is_line("echo"))
        chord_hint = ChordHint(session)
        session.send(CTRL_X)
        session.wait_until(chord_hint.is_shown)
        session.send(CTRL_U)
        report.record("ctrl-x-ctrl-u-undoes-and-drops-the-hint", session,
                      lambda screen: is_line("echo ab")(screen)
                      and chord_hint.is_gone(screen))
        clear_line(session)

        session.send(b"echo ab")
        session.wait_until(is_line("echo ab"))
        session.send(CTRL_W)
        session.wait_until(is_line("echo"))
        session.send(CTRL_Z)
        report.record("ctrl-z-undoes-at-the-prompt", session,
                      is_line("echo ab"))
        session.send(CTRL_SHIFT_Z_KITTY)
        report.record("ctrl-shift-z-redoes", session, is_line("echo"))
        session.send(CTRL_Z + CTRL_SHIFT_Z_XTERM)
        report.record("ctrl-shift-z-redoes-from-modify-other-keys", session,
                      is_line("echo"))
        clear_line(session)
        session.send(b"echo still-here\r")
        report.record("ctrl-z-leaves-the-shell-running", session,
                      has_output("still-here", 1))

        session.send(b"echo ab")
        session.wait_until(is_line("echo ab"))
        session.send(CTRL_X + LEFT + LEFT + b"Z")
        report.record("ctrl-x-before-an-arrow-keeps-the-arrow", session,
                      is_line("echo Zab"))
        clear_line(session)

        session.send(b"echo one two ")
        session.wait_until(is_line("echo one two"))
        session.send(ALT_T)
        report.record("alt-t-keeps-trailing-blanks", session,
                      is_line("echo two one"))
        session.send(b"x")
        report.record("alt-t-leaves-the-caret-before-the-blank", session,
                      is_line("echo two onex"))
        clear_line(session)

        session.send(b"unset VISUAL; EDITOR=zz-missing-editor\r")
        session.wait_until(is_line(""))
        session.send(b"echo kept")
        session.wait_until(is_line("echo kept"))
        session.send(CTRL_X_CTRL_E)
        report.record("missing-editor-keeps-the-line", session,
                      has_message("zz-missing-editor", "echo kept"))
        clear_line(session)

        for name, script_name, status in (
                ("terminal-read-stop", "reading-visual", 149),
                ("repeated-stop", "restopping-visual", 147)):
            session.send(("VISUAL=%s\r" % os.path.join(command_directory,
                                                       script_name)).encode())
            session.wait_until(is_line(""))
            session.send(b"echo kept")
            session.wait_until(is_line("echo kept"))
            session.send(CTRL_X_CTRL_E)
            report.record("%s-editor-is-ended" % name, session,
                          has_message("exited with status %d" % status,
                                      "echo kept"))
            clear_line(session)

        mark = len(session.raw)
        expression = "echo $((2 + (3)))"
        session.send(expression.encode())

        def has_matched_brackets(screen):
            row = screen.get_prompt_row()
            if row is None or not is_line(expression)(screen):
                return False
            start = screen.get_lines()[row].index(expression)
            cells = screen.rows[row][start:start + len(expression)]
            matched = [i for i, cell in enumerate(cells)
                       if cell[2:] == (False, (30,), (100,))]
            return matched == [expression.index("(("), expression.index("((") + 1,
                               len(expression) - 2, len(expression) - 1]

        report.record("caret-brackets-use-dark-text-only-on-matched-pair",
                      session, has_matched_brackets)
        session.send(b"\r")
        report.record("arithmetic-brackets-highlight-cleanly", session,
                      lambda screen: has_output("5", 1)(screen)
                      and b"runtime error" not in bytes(session.raw[mark:]))

        run_vi_ex_checks(session, report)
        run_minibuffer_checks(session, report)

        script = "x=0\n" + "x=$((x + 1))\n" * 1500 + "echo total=$x"
        session.send(b"\x1b[200~" + script.encode() + b"\x1b[201~\r\r")
        report.record("pasted-long-script-runs-whole", session,
                      has_output("total=1500", 1))
        run_key_table_checks(session, report)
        run_extended_key_checks(session, report, directory)
    finally:
        session.close()


def is_restored_after_death(session, mark):
    def do_check(screen):
        raw = get_raw_since(session, mark)
        try:
            local_modes = termios.tcgetattr(session.fd)[3]
        except termios.error:
            return False
        return (has_exited(session)(screen)
                and EXTENDED_KEYS_OFF in raw and BRACKETED_PASTE_OFF in raw
                and (local_modes & termios.ICANON) != 0
                and (local_modes & termios.ECHO) != 0)
    return do_check


def run_selection_checks(binary, directory, command_directory, report):
    session = Session(binary, directory, command_directory)
    try:
        session.wait_until(is_line(""))
        session.send(b"echo keep drop")
        session.wait_until(is_line("echo keep drop"))
        session.send(SHIFT_LEFT * 4 + b"gone")
        report.record("shift-left-selects-and-typing-replaces", session,
                      is_line("echo keep gone"))
        clear_line(session)

        session.send(b"echo copied row")
        session.wait_until(is_line("echo copied row"))
        session.send(SHIFT_HOME + CTRL_V + DOWN + DOWN + b"\r\r")
        report.record("ctrl-v-copies-the-selection-to-each-new-cursor",
                      session, has_output("copied row", 3))

        session.send(b"echo cop")
        session.wait_until(is_line("echo cop"))
        settle(session, 0.3)
        session.send(SHIFT_RIGHT + b"X")
        report.record("shift-right-accepts-the-ghost-without-selecting",
                      session, is_line("echo copied rowX"))
        clear_line(session)

        session.send(b"echo cop")
        session.wait_until(is_line("echo cop"))
        settle(session, 0.3)
        session.send(SHIFT_UP)
        session.wait_until(is_line("echo copied row"))
        session.send(RIGHT)
        settle(session, 0.3)
        report.record("shift-up-recall-drops-the-stale-ghost", session,
                      is_line("echo copied row"))
    finally:
        session.close()


def run_ctrl_x_mode_checks(binary, directory, command_directory, report):
    session = Session(binary, directory, command_directory)
    try:
        session.wait_until(is_line(""))
        session.send(b"set -o vi; echo vi-chord-on\r")
        session.wait_until(has_output("vi-chord-on", 1))
        session.send(b"a")
        session.wait_until(is_line("a"))
        session.send(CTRL_X)
        settle(session, 0.3)
        session.send(b"b")
        report.record("vi-mode-ignores-ctrl-x", session,
                      lambda screen: get_state(screen) is not None
                      and get_state(screen)[0] == "ab"
                      and screen.get_hint_rows() == [])
        session.send(KITTY_CTRL_C)
        session.wait_until(is_line(""))
        session.send(("VISUAL=%s\r" % os.path.join(command_directory,
                                                   "fake-visual")).encode())
        session.wait_until(is_line(""))
        session.send(b"echo draft")
        session.wait_until(is_line("echo draft"))
        mark = len(session.raw)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: VI_COMMAND_CURSOR
                           in get_raw_since(session, mark))
        session.send(b":e\r")
        report.record("vi-ex-edit-replaces-the-line", session,
                      is_line("echo draft EDITED"))
        session.send(KITTY_CTRL_C)
        session.wait_until(is_line(""))
        session.send(b"set -o emacs; echo vi-chord-off\r")
        session.wait_until(has_output("vi-chord-off", 1))
        session.send(CTRL_X + b"s")
        settle(session, 0.3)
        session.send(b"echo still-here\r")
        report.record("ctrl-x-s-does-nothing-at-the-prompt", session,
                      has_output("still-here", 1))
        session.send(b"foo bar")
        session.wait_until(is_line("foo bar"))
        session.send(b"\x01\x1bu")
        report.record("alt-u-upcases-the-next-word", session,
                      is_line("FOO bar"))
        session.send(b"\x1bc")
        report.record("alt-c-capitalizes-the-next-word", session,
                      is_line("FOO Bar"))
        session.send(b"\x01" + kitty_key(ord("l"), 3))
        report.record("kitty-alt-l-downcases-the-next-word", session,
                      is_line("foo Bar"))
        session.send(b"\x05" + LEFT * 3 + b"   " + b"\x1b\\")
        report.record("alt-backslash-deletes-the-spaces-around-the-cursor",
                      session, is_line("fooBar"))
        session.send(KITTY_CTRL_C)
        session.wait_until(is_line(""))
        session.send(CTRL_X + b"\x03")
        report.record("ctrl-x-ctrl-c-ends-the-shell", session,
                      has_exited(session))
    finally:
        session.close()


def has_text(text):
    return lambda screen: any(text in line for line in screen.get_lines())


def has_row(text):
    return lambda screen: any(line.rstrip() == text
                              for line in screen.get_lines())


def has_selection(screen):
    return any(cell[2] for row in screen.rows for cell in row)


def has_slurp_picker(screen):
    return has_text(PICKER_HELP)(screen)


def find_row(session, text):
    """Waits for a row that holds text and gives its 1-based screen row."""
    found = []

    def do_check(screen):
        lines = [line.rstrip() for line in screen.get_lines()]
        if text in lines:
            found.append(lines.index(text) + 1)
            return True
        return False

    session.wait_until(do_check)
    return found[-1]


def mouse(button, column, row, is_release=False):
    return b"\x1b[<%d;%d;%d%s" % (button, column, row,
                                   b"m" if is_release else b"M")


def do_discard(session):
    session.send(CTRL_C)
    session.wait_until(has_text("ctrl-c again"))
    session.send(CTRL_C)
    session.wait_until(is_line(""))


def read_slurped(path):
    with open(path) as handle:
        return handle.read()


def get_picker_query(screen, query, help_text=None, *, caret=None):
    lines = screen.get_lines()
    row = screen.row
    column = screen.column - (len(query) if caret is None else caret)
    if help_text is None:
        help_text = SHELL_PICKER_HELP if row == screen.get_prompt_row() else PICKER_HELP
    if (column < 0 or row + 1 >= len(lines)
            or has_text("Fuzzy search:")(screen)
            or lines[row + 1] != " " * column + help_text):
        return None
    cells = screen.rows[row][column:column + len(query)]
    if ("".join(cell[0] for cell in cells) == query
            and not any(cell[1] for cell in cells)):
        return row, column
    return None


def has_picker_colors(screen, prefix, suffix):
    position = get_picker_query(screen, prefix + suffix)
    if position is None:
        return False
    row, column = position
    start = screen.get_prompt_width() if row == screen.get_prompt_row() else column
    cells = screen.rows[row]
    boundary = column + len(prefix)
    return (all(cell[3] != (92,) for cell in cells[start:boundary])
            and all(cell[3] == (92,) for cell in cells[boundary:boundary + len(suffix)]))


def has_picker_row(screen, text, is_selected, is_shell=False, query="./"):
    lines = screen.get_lines()
    if is_shell:
        position = get_picker_query(screen, query, SHELL_PICKER_HELP)
        if position is None:
            return False
        row, column = position
        if column == 0 or row != screen.get_prompt_row():
            return False
        first_entry = row + 2
    else:
        if PICKER_HELP not in lines:
            return False
        first_entry, column = lines.index(PICKER_HELP) + 2, 0
    margin = "\u00a0" if is_selected else " "
    for entry_row in range(first_entry, len(lines)):
        if lines[entry_row] != " " * column + margin + text:
            continue
        cells = screen.rows[entry_row]
        end = column + 1 + len(text)
        if is_selected:
            return (len(cells) > end and cells[end][0] == margin
                    and all(cell[4] in PICKER_BLUE for cell in cells[column:end + 1]))
        return all(cell[4] not in PICKER_BLUE and
                   (not text.endswith("/") or cell[3] in ((5, 110), (34,)))
                   for cell in cells[column + 1:end])
    return False


def picker_window(screen):
    lines = screen.get_lines()
    if PICKER_HELP in lines:
        body = [line.strip() for line in lines[lines.index(PICKER_HELP) + 2:]]
        return [line for line in body if line.startswith("./zzwindow-")], body
    position = get_picker_query(screen, "./zzwindow")
    if position is None:
        return [], []
    row, _ = position
    body = [line.strip() for line in lines[row + 1:]]
    return [line for line in body if line.startswith("./zzwindow-")], body


def has_picker_ghost(screen, query, ghost):
    position = (get_slurp_picker_query(screen, query)
                if PICKER_HELP in screen.get_lines()
                else get_picker_query(screen, query))
    if position is None:
        return False
    cells = screen.rows[screen.row][screen.column:screen.column + len(ghost)]
    return ("".join(cell[0] for cell in cells) == ghost
            and all(cell[1] and cell[3] == (90,) for cell in cells))


def get_slurp_picker_query(screen, query, caret=None):
    lines = screen.get_lines()
    row, column = screen.row, 0
    if (row == 0 or row >= len(lines) or lines[row - 1] != PICKER_HELP
            or screen.column != (len(query) if caret is None else caret)):
        return None
    cells = screen.rows[row][column:column + len(query)]
    if ("".join(cell[0] for cell in cells) == query
            and not any(cell[1] for cell in cells)):
        return row, column
    return None


def record_compact_picker_window(session, report, label, matches):
    is_slurp = label == "slurp"
    get_query = get_slurp_picker_query if is_slurp else get_picker_query
    query = "./zzwindow"
    candidate_offset = 1 if is_slurp else 2

    def has_compact_window(screen, suffix, body):
        current = get_query(screen, query + suffix)
        if current is None:
            return False
        first = current[0] + candidate_offset
        end = screen.get_top_row() + screen.height
        lines = [line.strip() for line in screen.get_lines()[first:end]]
        return (lines[:len(body)] == body
                and (first + len(body) == end if is_slurp
                     else not any(lines[len(body):])))

    session.send(b"-00")
    report.record(label + "-fuzzy-compacts-to-one-match", session,
                  lambda screen: has_compact_window(screen, "-00", matches[:1]))
    session.send(b"q")
    report.record(label + "-fuzzy-shows-no-matches-directly-under-the-query", session,
                  lambda screen: has_compact_window(screen, "-00q", ["no matches"]))
    session.send(BACKSPACE * 4)
    report.record(label + "-fuzzy-refills-the-candidate-window", session,
                  lambda screen: has_compact_window(
                      screen, "", matches[:16] + ["showing 1-16 of 20"]))


def run_slurp_fuzzy_checks(binary, directory, command_directory, report):
    for name, contents in (("start.txt", "starting buffer"),
                           ("picker data draft.txt", "draft buffer"),
                           ("picker data done.txt", "done buffer")):
        with open(os.path.join(directory, name), "w") as handle:
            handle.write(contents + "\n")
    browser = os.path.join(directory, "a-browser")
    os.mkdir(browser)
    with open(os.path.join(browser, "child.txt"), "w") as handle:
        handle.write("browser child\n")
    with open(os.path.join(browser, "deep space.txt"), "w") as handle:
        handle.write("nested picker buffer\n")

    def has_initial_rows(screen):
        return (has_picker_row(screen, PICKER_DIRECTORY, True)
                and has_picker_row(screen, PICKER_NESTED, False))

    colon_session = Session(binary, directory, command_directory,
                            rows=24, columns=180)
    try:
        colon_session.wait_until(is_line(""))
        colon_session.send(b"slurp -V start.txt\r")
        colon_session.wait_until(has_row("starting buffer"))
        colon_session.send(b":")
        colon_session.wait_until(lambda screen: has_text("fzf")(screen))
        report.record("slurp-colon-help-lists-fzf", colon_session,
                      lambda screen: has_text("fzf")(screen)
                      and not has_text("pressed ctrl-x")(screen))
        colon_session.send(KITTY_ESCAPE)
        colon_session.wait_until(is_line(""))
    finally:
        colon_session.close()

    session = Session(binary, directory, command_directory, rows=24, columns=180)
    try:
        session.wait_until(is_line(""))
        session.send(b"slurp start.txt\r")
        session.wait_until(has_row("starting buffer"))
        original_caret = (session.screen.row, session.screen.column)
        session.send(CTRL_X_CTRL_F)
        session.wait_until(has_slurp_picker)

        def has_picker_at_bottom(screen):
            lines = screen.get_lines()
            return (has_slurp_picker(screen)
                    and get_slurp_picker_query(screen, "./") is not None
                    and screen.row > original_caret[0]
                    and has_row("starting buffer")(screen)
                    and len(lines) == screen.height and bool(lines[-1].strip()))

        report.record("slurp-picker-sits-on-the-bottom-row", session,
                      has_picker_at_bottom)
        session.send(BACKSPACE)
        report.record("slurp-deleting-root-slash-keeps-the-dot", session,
                      lambda screen: get_slurp_picker_query(screen, ".") is not None)
        session.send(KITTY_ESCAPE)
        report.record("slurp-fuzzy-cancel-restores-file-caret", session,
                      lambda screen: not has_slurp_picker(screen)
                           and has_row("starting buffer")(screen)
                           and (screen.row, screen.column) == original_caret)
        session.send(CTRL_X_CTRL_F)
        session.wait_until(has_slurp_picker)
        session.send(b"a-browser/child")
        session.wait_until(lambda screen: get_slurp_picker_query(
            screen, "./a-browser/child") is not None)
        session.send(CTRL_W)
        report.record("slurp-fuzzy-ctrl-backspace-drops-a-word", session,
                      lambda screen: get_slurp_picker_query(screen, "./a-browser/")
                      is not None and has_slurp_picker(screen))
        session.send(b"child")
        session.wait_until(lambda screen: get_slurp_picker_query(
            screen, "./a-browser/child") is not None)
        session.send(LEFT * 2)
        moved = session.wait_until(lambda screen: get_slurp_picker_query(
            screen, "./a-browser/child", caret=len("./a-browser/chi")) is not None)
        session.send(CTRL_K)
        report.record("slurp-fuzzy-ctrl-k-kills-to-the-end", session,
                      lambda screen: moved and get_slurp_picker_query(
                          screen, "./a-browser/chi")
                      is not None and has_slurp_picker(screen))
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: has_row("starting buffer")(screen)
                           and not has_slurp_picker(screen))
        session.send(CTRL_X_CTRL_F)
        report.record("slurp-ctrl-x-ctrl-f-opens-the-fuzzy-picker", session,
                      has_initial_rows)
        session.send(DOWN)
        report.record("slurp-fuzzy-down-moves-highlight-and-colors-directory",
                      session,
                      lambda screen: has_picker_row(screen, PICKER_DIRECTORY, False)
                      and has_picker_row(screen, PICKER_CHILD, True))
        session.send(UP)
        session.wait_until(has_initial_rows)
        session.send(RIGHT)
        report.record("slurp-fuzzy-right-browses-the-selected-directory", session,
                      lambda screen: get_slurp_picker_query(screen, PICKER_DIRECTORY) is not None
                      and has_text("child.txt")(screen)
                      and not has_text("picker data done.txt")(screen))
        session.send(LEFT * 4 + CTRL_K)
        report.record("slurp-fuzzy-ctrl-k-preserves-complete-root-components", session,
                      lambda screen: get_slurp_picker_query(screen, "./a-brow")
                      is not None and has_picker_row(screen, PICKER_DIRECTORY, True))
        session.send(RIGHT)
        session.wait_until(lambda screen: get_slurp_picker_query(
            screen, PICKER_DIRECTORY) is not None and has_text(PICKER_CHILD)(screen))
        session.send(LEFT * len(PICKER_DIRECTORY) + BACKSPACE)
        report.record("slurp-fuzzy-clearing-root-refreshes-matches", session,
                      lambda screen: get_slurp_picker_query(
                          screen, PICKER_DIRECTORY[:-1], caret=0) is not None
                      and has_row("no matches")(screen)
                      and not has_text(PICKER_CHILD)(screen))
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: not has_slurp_picker(screen))
        session.send(CTRL_X_CTRL_F)
        session.wait_until(has_initial_rows)
        session.send(RIGHT)
        session.wait_until(lambda screen: get_slurp_picker_query(
            screen, PICKER_DIRECTORY) is not None and has_text(PICKER_CHILD)(screen))
        session.send(b"\x1b[1;5D")
        report.record("slurp-fuzzy-ctrl-left-moves-within-the-directory-query", session,
                      lambda screen: get_slurp_picker_query(
                          screen, PICKER_DIRECTORY, caret=2) is not None
                      and has_text(PICKER_CHILD)(screen))
        session.send(b"\x1b[1;5C")
        report.record("slurp-fuzzy-ctrl-right-moves-within-the-directory-query", session,
                      lambda screen: get_slurp_picker_query(
                          screen, PICKER_DIRECTORY, caret=len(PICKER_DIRECTORY) - 1)
                      is not None and has_text(PICKER_CHILD)(screen))
        session.send(b"\x05ch")
        rooted_query = PICKER_DIRECTORY + "ch"
        session.wait_until(lambda screen: get_slurp_picker_query(
            screen, rooted_query) is not None)
        session.send(CTRL_A)
        report.record("slurp-fuzzy-ctrl-a-moves-to-query-start", session,
                      lambda screen: get_slurp_picker_query(
                          screen, rooted_query, caret=len(PICKER_DIRECTORY))
                      is not None)
        session.send(b"\x05")
        report.record("slurp-fuzzy-ctrl-e-moves-to-query-end", session,
                      lambda screen: get_slurp_picker_query(screen, rooted_query)
                      is not None)
        session.send(BACKSPACE * 2 + b"\x1b[1;5D" + b"x")
        report.record("slurp-fuzzy-inserts-at-the-moved-query-caret", session,
                      lambda screen: get_slurp_picker_query(
                          screen, "./xa-browser/", caret=3) is not None)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: not has_slurp_picker(screen))
        session.send(CTRL_X_CTRL_F)
        session.wait_until(has_initial_rows)
        session.send(b"\r")
        report.record("slurp-fuzzy-enter-validates-directory-without-descending",
                      session, lambda screen: has_text("it is a directory")(screen)
                      and has_row("starting buffer")(screen)
                      and not has_slurp_picker(screen))
        session.send(CTRL_X_CTRL_F)
        session.wait_until(has_initial_rows)
        session.send(b"pddq")
        session.wait_until(has_text("pddq"))
        session.send(BACKSPACE)
        report.record("slurp-fuzzy-backspace-restores-matches", session,
                      lambda screen: has_text("picker data draft.txt")(screen)
                      and has_text("picker data done.txt")(screen))
        session.send(b"r")
        report.record("slurp-fuzzy-typing-narrows-to-a-spaced-path", session,
                      lambda screen: has_text("picker data draft.txt")(screen)
                      and not has_text("picker data done.txt")(screen))
        session.send(b"\r")
        report.record("slurp-fuzzy-enter-opens-the-selected-file", session,
                      lambda screen: has_row("draft buffer")(screen)
                      and not has_slurp_picker(screen))

        session.send(b"\x05!" + ALT_X + b"find-file\r")
        report.record("slurp-m-x-find-file-opens-the-fuzzy-picker", session,
                      has_initial_rows)
        session.send(b"pddon")
        report.record("slurp-m-x-find-file-filters-live-rows", session,
                      lambda screen: has_picker_row(screen, "./picker data done.txt",
                                                    True, query="./pddon")
                      and not has_minibuffer("./picker data draft.txt")(screen))
        session.send(KITTY_ESCAPE)
        draft = os.path.join(directory, "picker data draft.txt")
        report.record("slurp-fuzzy-escape-preserves-the-unsaved-buffer", session,
                      lambda screen: has_row("draft buffer!")(screen)
                      and not has_slurp_picker(screen)
                      and read_bytes(draft) == b"draft buffer\n")
        do_discard(session)

        session.send(b"koshkit vi start.txt\r")
        session.wait_until(has_text("emulating vi normal"))
        session.send(b"$")
        names = ["zzwindow-%02d" % index for index in range(20)]
        for name in names:
            open(os.path.join(directory, name), "w").close()
        matches = ["./" + name for name in names]
        session.send(b":fzf\rzzwindow")
        report.record("slurp-fuzzy-shows-sixteen-candidates", session,
                      lambda screen: picker_window(screen)[0] == matches[:16]
                      and has_picker_row(screen, matches[0], True,
                                         query="./zzwindow"))
        report.record("slurp-fuzzy-previews-the-selected-literal-suffix", session,
                      lambda screen: has_picker_ghost(screen, "./zzwindow", "-00"))
        record_compact_picker_window(session, report, "slurp", matches)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: not has_slurp_picker(screen))
        session.send(b"0:fzf\r")
        report.record("slurp-vi-fzf-opens-the-fuzzy-picker", session,
                      has_initial_rows)
        session.send(b"dpspc")
        session.wait_until(lambda screen: has_picker_row(
            screen, PICKER_NESTED, True, query="./dpspc"))
        session.send(b"\r")
        report.record("slurp-vi-fzf-opens-a-nested-file-from-root", session,
                      has_row("nested picker buffer"))
        session.send(b":q\r")
        session.wait_until(is_line(""))
        open(os.path.join(browser, "zSmartCase.JPG"), "w").close()
        run_shell_picker_checks(session, report)
        quoted_draft = 'printf \'<%s>\\n\' "old value"'
        session.send(quoted_draft.encode() + LEFT * len(' value"'))
        session.wait_until(lambda screen: is_line(quoted_draft)(screen)
                           and screen.column == screen.get_prompt_width() +
                           len(quoted_draft) - len(' value"'))
        mark = len(session.raw)
        session.send(CTRL_X_CTRL_F + b"child.txt")
        session.wait_until(lambda screen: has_picker_row(
            screen, PICKER_CHILD, True, is_shell=True, query="./child.txt"))
        session.send(b"\t" + KITTY_ESCAPE)
        report.record("shell-fuzzy-inserts-after-an-intact-quoted-word", session,
                      lambda screen: is_line(quoted_draft + " " + PICKER_CHILD)(screen)
                      and not has_text(SHELL_PICKER_HELP)(screen)
                      and b"\x1b]133;C" not in session.raw[mark:])
        clear_line(session)

        unfinished = 'echo "old value'
        session.send(b"\x1b[200~" + unfinished.encode() + b"\x1b[201~")
        session.wait_until(is_line(unfinished))
        mark = len(session.raw)
        session.send(CTRL_X_CTRL_F + b"child.txt")
        opened = session.wait_until(lambda screen: has_picker_row(
            screen, PICKER_CHILD, True, is_shell=True, query="./child.txt"))
        session.send(b"\t" + KITTY_ESCAPE)
        report.record("shell-fuzzy-leaves-an-unfinished-quote-unchanged", session,
                      lambda screen: opened and is_line(unfinished)(screen)
                      and not has_text(SHELL_PICKER_HELP)(screen)
                      and b"\x1b]133;C" not in session.raw[mark:])
        clear_line(session)

        open(os.path.join(directory, "child.txt"), "w").close()
        session.send(b"cat ./a-browser" + CTRL_X_CTRL_F)
        report.record("shell-fuzzy-seeds-existing-directory-without-a-slash", session,
                      lambda screen: has_picker_row(screen, PICKER_CHILD, True,
                          is_shell=True, query=PICKER_DIRECTORY)
                      and not has_minibuffer("./child.txt")(screen))
        session.send(KITTY_ESCAPE)
        report.record("shell-fuzzy-escape-restores-the-unaccepted-path", session,
                      is_line("cat ./a-browser"))
        clear_line(session)

        session.send(b"cat ./a-browser" + CTRL_X_CTRL_F + b"child")
        session.wait_until(lambda screen: has_picker_row(
            screen, PICKER_CHILD, True, is_shell=True, query=PICKER_DIRECTORY + "child"))
        mark = len(session.raw)
        session.send(b"\t")
        report.record("shell-fuzzy-tab-replaces-the-path-without-quoting", session,
                      lambda screen: is_line("cat " + PICKER_CHILD)(screen)
                      and not has_text(SHELL_PICKER_HELP)(screen)
                      and b"\x1b]133;C" not in session.raw[mark:])
        clear_line(session)

        for name, prefix, suffix in (
                ("nested-command-substitution", 'printf "%s" "$(cat ', ')"'),
                ("adjacent-redirection", "cat ", ">picker-output")):
            draft = prefix + "./a-browser" + suffix
            offset = len(draft) - len(suffix)
            session.send(draft.encode() + LEFT * len(suffix))
            session.wait_until(lambda screen: is_line(draft)(screen)
                               and screen.column == screen.get_prompt_width() + offset)
            mark = len(session.raw)
            session.send(CTRL_X_CTRL_F + b"child")
            session.wait_until(lambda screen: has_picker_row(
                screen, PICKER_CHILD, True, is_shell=True, query=PICKER_DIRECTORY + "child"))
            session.send(b"\t" + KITTY_ESCAPE)
            report.record("shell-fuzzy-preserves-" + name, session,
                          lambda screen: is_line(prefix + PICKER_CHILD + suffix)(screen)
                          and not has_text(SHELL_PICKER_HELP)(screen)
                          and b"\x1b]133;C" not in session.raw[mark:])
            clear_line(session)

        spaced_directory = "zz selected $directory"
        os.mkdir(os.path.join(directory, spaced_directory))
        directory_row = "./" + spaced_directory + "/"
        session.send(b"printf '<%s>\\n' " + CTRL_X_CTRL_F + b"zz selected")
        session.wait_until(lambda screen: has_picker_row(
            screen, directory_row, True, is_shell=True, query="./zz selected"))
        session.send(LEFT + LEFT + RIGHT)
        report.record("shell-fuzzy-right-moves-inside-the-query", session,
                      lambda screen: get_picker_query(screen, "./zz selected",
                                                      caret=len("./zz selecte")) is not None)
        session.send(RIGHT + RIGHT)
        report.record("shell-fuzzy-right-descends-into-selected-directory", session,
                      lambda screen: get_picker_query(screen, directory_row) is not None)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: not has_text(SHELL_PICKER_HELP)(screen))
        session.send(CTRL_X_CTRL_F + b"zz selected")
        session.wait_until(lambda screen: has_picker_row(
            screen, directory_row, True, is_shell=True, query="./zz selected"))
        mark = len(session.raw)
        session.send(b"\r")
        accepted = "printf '<%s>\\n' " + shlex.quote(directory_row)
        report.record("shell-fuzzy-enter-inserts-and-closes-without-running", session,
                      lambda screen: is_line(accepted)(screen)
                      and not has_text(SHELL_PICKER_HELP)(screen)
                      and b"\x1b]133;C" not in session.raw[mark:])
        session.send(b"\r")
        report.record("shell-fuzzy-accepted-path-runs-literally-on-next-enter", session,
                      lambda screen: is_line("")(screen)
                      and screen.count_lines("<" + directory_row + ">") == 1)

        for mode, file_space, directory_space in (
                ("on", 1, 1), ("off", 0, 0),
                ("on-excluding-trailing-slash", 1, 0)):
            session.send(("koshconf set completion.add_space_after_completed_word "
                          + mode + "\r").encode())
            session.wait_until(is_line(""))
            for kind, path, query, key, space in (
                    ("file", PICKER_CHILD, "./a-browser/child", b"\t", file_space),
                    ("directory", directory_row, "./zz selected", b"\r", directory_space)):
                session.send(b"cat " + CTRL_X_CTRL_F + query[2:].encode())
                opened = session.wait_until(lambda screen: has_picker_row(
                    screen, path, True, is_shell=True, query=query))
                mark = len(session.raw)
                session.send(key)
                draft = "cat " + shlex.quote(path)
                report.record("shell-fuzzy-spacing-" + mode + "-" + kind, session,
                              lambda screen: opened and is_line(draft)(screen)
                              and not has_text(SHELL_PICKER_HELP)(screen)
                              and screen.row == screen.get_prompt_row()
                              and screen.column == screen.get_prompt_width() + len(draft) + space
                              and b"\x1b]133;C" not in session.raw[mark:])
                clear_line(session)

        session.send(b"koshconf set completion.add_space_after_completed_word on\r")
        session.wait_until(is_line(""))

        session.send(CTRL_X_CTRL_F + b"zzwindow")
        report.record("shell-fuzzy-shows-sixteen-candidates", session,
                      lambda screen: picker_window(screen)[0] == matches[:16]
                      and has_picker_row(screen, matches[0], True,
                                         is_shell=True, query="./zzwindow"))
        report.record("shell-fuzzy-previews-the-selected-literal-suffix", session,
                      lambda screen: has_picker_ghost(screen, "./zzwindow", "-00"))
        record_compact_picker_window(session, report, "shell", matches)
        session.send(DOWN * 16)
        report.record("shell-fuzzy-scrolls-past-sixteen-candidates", session,
                      lambda screen: picker_window(screen)[0] == matches[1:17]
                      and has_picker_row(screen, matches[16], True,
                                         is_shell=True, query="./zzwindow"))
        report.record("shell-fuzzy-updates-ghost-after-scrolling", session,
                      lambda screen: has_picker_ghost(screen, "./zzwindow", "-16"))
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: not has_text(SHELL_PICKER_HELP)(screen))
        session.send(b"printf 'slurp-fuzzy-done\\n'; exit\r")
        report.record("slurp-fuzzy-session-returns-to-the-shell", session,
                      has_row("slurp-fuzzy-done"))
    finally:
        session.close()

    columns = 60
    long_name = "zzclipped-" + "x" * 64 + ".txt"
    open(os.path.join(directory, long_name), "w").close()
    rows = 8
    session = Session(binary, directory, command_directory, columns=columns,
                      rows=rows)
    try:
        session.wait_until(is_line(""))
        session.send(b"echo draft" + CTRL_X_CTRL_F + b"zzclipped")

        def has_clipped_picker_row(screen):
            help_width = columns - (screen.column - len("./zzclipped")) - 1
            clipped_help = SHELL_PICKER_HELP[:help_width - 3] + "..."
            position = get_picker_query(screen, "./zzclipped", clipped_help)
            if position is None:
                return False
            row, column = position
            prefix = " " * column + "\u00a0./"
            for entry_row, entry in enumerate(screen.get_lines()[row + 2:], row + 2):
                if entry.startswith(prefix):
                    cells = screen.rows[entry_row]
                    return (column > 0 and len(entry) + 1 < columns
                            and entry.endswith("...")
                            and cells[len(entry)][0] == "\u00a0"
                            and all(cell[4] in PICKER_BLUE
                                    for cell in cells[column:len(entry) + 1]))
            return False

        report.record("shell-fuzzy-clips-styled-rows-at-narrow-width",
                      session, has_clipped_picker_row)
        session.send(KITTY_ESCAPE)
        report.record("shell-fuzzy-narrow-escape-restores-the-draft", session,
                      lambda screen: is_line("echo draft")(screen)
                      and not has_text("fuzzy file")(screen))
    finally:
        session.close()

    session = Session(binary, directory, command_directory, rows=rows, columns=144)
    try:
        session.wait_until(is_line(""))
        session.send(b"echo draft")
        session.wait_until(is_line("echo draft"))
        session.send(CTRL_X_CTRL_F)
        session.wait_until(lambda screen: get_picker_query(screen, "./") is not None)
        session.send(b"zzwindow")

        def has_short_window(screen):
            visible = screen.get_lines()[screen.get_top_row():]
            entries, body = picker_window(screen)
            return (0 < len(entries) <= rows - 3
                    and entries == matches[:len(entries)]
                    and any(row.endswith("echo draft ./zzwindow-00") for row in visible)
                    and "showing 1-%d of 20" % len(entries) in body)

        report.record("shell-fuzzy-reduces-candidates-in-a-short-viewport",
                      session, has_short_window)
    finally:
        session.close()
    run_streamed_picker_checks(binary, directory, command_directory, report)



def run_streamed_picker_checks(binary, directory, command_directory, report):
    tree = os.path.join(directory, "picker-tree")
    project = os.path.join(tree, "Music", "Projects")
    os.makedirs(project)
    os.mkdir(os.path.join(project, "Revelator.logicx"))
    open(os.path.join(project, "REVELATOR"), "w").close()
    for index in range(20):
        open(os.path.join(tree, "revelator-take-%02d" % index), "w").close()
    rest = os.path.join(project, "unrelated")
    os.mkdir(rest)
    for index in range(8192):
        open(os.path.join(rest, "track-%04d" % index), "w").close()

    session = Session(binary, tree, command_directory, columns=120,
                      extra_environment={"RPS1": "192K"})
    try:
        session.wait_until(has_text("192K"))
        session.send(b"cat ./revelator" + CTRL_X_CTRL_F)
        def has_ranked_match(screen):
            lines = screen.get_lines()
            return (has_picker_row(screen, "./Music/Projects/REVELATOR", True,
                                   is_shell=True, query="./revelator")
                    and any(row.strip() == "searching..." for row in lines)
                    and sum(row.count("\u2022") for row in lines) == 1
                    and lines[screen.row].endswith("192K"))

        # A PTY read can contain both a promotion and the final frame.
        replay = Screen(session.screen.height)
        offset = 0
        frame_end = b"\x1b[?2026l"

        def saw_ranked_frame(_):
            nonlocal offset
            while (end := session.raw.find(frame_end, offset)) >= 0:
                end += len(frame_end)
                replay.feed(bytes(session.raw[offset:end]))
                offset = end
                if has_ranked_match(replay):
                    return True
            return False

        report.record("shell-picker-promotes-folded-basename-during-scan",
                      session, saw_ranked_frame)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: not has_text(SHELL_PICKER_HELP)(screen))
        mark = len(session.raw)
        session.send(b"-missing" + CTRL_X_CTRL_F)
        loaded = report.record("shell-picker-completes-empty-stream", session,
                               lambda screen: get_picker_query(
                                   screen, "./revelator-missing") is not None
                               and has_text("no matches")(screen))
        report.check("shell-picker-leaves-unchanged-loading-view-alone", session,
                     loaded and session.raw.count(b"searching...", mark) == 1)
    finally:
        session.close()


def run_shell_picker_checks(session, report):
    for name, keys in (("ctrl-x-ctrl-f", CTRL_X_CTRL_F),
                       ("m-x-find-file", ALT_X + b"find-file\r"),
                       ("vi-fzf", b":fzf\r")):
        if name == "vi-fzf":
            session.send(b"set -o vi; echo picker-vi-on\r")
            session.wait_until(has_output("picker-vi-on", 1))
        left_steps = len(" tail") - (name == "vi-fzf")
        session.send(b"cat  tail" + LEFT * left_steps)
        if name == "m-x-find-file":
            session.wait_until(lambda screen: screen.column == screen.get_prompt_width() + 4)
            original_column = session.screen.column
        session.wait_until(is_line("cat  tail"))
        if name == "vi-fzf":
            mark = len(session.raw)
            session.send(KITTY_ESCAPE)
            session.wait_until(lambda screen: VI_COMMAND_CURSOR
                               in get_raw_since(session, mark))
        mark = len(session.raw)
        has_picker_hint = True
        if name == "ctrl-x-ctrl-f":
            session.send(CTRL_X)
            has_picker_hint = session.wait_until(
                lambda screen: has_text("pressed ctrl-x")(screen)
                and has_text("ctrl-f to fuzzy file search")(screen))
            # Active Ctrl-T transposes on its own but has no Ctrl-X binding.
            session.send(b"\x1b[116::102;5u")
        else:
            session.send(keys)
        report.record("shell-" + name + "-shows-initial-picker-rows", session,
                      lambda screen: has_picker_hint
                      and has_picker_row(screen, PICKER_DIRECTORY, True,
                                                    is_shell=True)
                      and has_picker_row(screen, PICKER_NESTED, False,
                                         is_shell=True))
        if name == "ctrl-x-ctrl-f":
            session.send(DOWN)
            report.record("shell-fuzzy-down-moves-highlight-and-colors-directory",
                          session, lambda screen: has_picker_row(
                              screen, PICKER_DIRECTORY, False, is_shell=True)
                          and has_picker_row(screen, PICKER_CHILD, True,
                                             is_shell=True))
            for query, matches in ((b"zsc", True), (b"zsC", False),
                                   (b"zSC", True), (b"*.jpg", True),
                                   (b"*.jPG", False), (b"*.JPG", True),
                                   (b"z[[:upper:]]martcase.jpg", True),
                                   (b"z[0-_]martcase.jpg", True),
                                   (b"zsm[0-_]rtcase.jpg", True),
                                   (b"a-*/?smartcase.[j-l]pg", True)):
                session.send(query)
                typed = "./" + query.decode()
                if matches:
                    predicate = lambda screen: has_picker_row(
                        screen, "./a-browser/zSmartCase.JPG", True,
                        is_shell=True, query=typed)
                else:
                    predicate = lambda screen: (get_picker_query(screen, typed)
                                                is not None and
                                                has_text("no matches")(screen))
                report.record("shell-picker-smartcase-" + query.decode(),
                              session, predicate)
                session.send(BACKSPACE * len(query))
        session.send(b"dpspc")
        def has_filtered_picker(screen):
            return (has_picker_row(screen, PICKER_NESTED, True, is_shell=True,
                                   query="./dpspc")
                    and has_picker_colors(screen, "./", "dpspc")
                    and (name != "m-x-find-file" or
                         screen.get_lines()[screen.row].endswith("cat ./dpspc tail")))

        report.record("shell-" + name + "-filters-live-picker-rows", session,
                      has_filtered_picker)
        session.send(KITTY_ESCAPE if name == "m-x-find-file" else b"\t")

        def has_draft(screen):
            state = get_state(screen)
            if state is None or has_text(SHELL_PICKER_HELP)(screen):
                return False
            typed = state[0]
            if name == "m-x-find-file":
                matches = typed == "cat  tail" and screen.column == original_column
            else:
                try:
                    matches = (typed == "cat " + shlex.quote(PICKER_NESTED) + " tail"
                               and (name != "ctrl-x-ctrl-f" or
                                    screen.column == screen.get_prompt_width() +
                                    len("cat " + shlex.quote(PICKER_NESTED))))
                except ValueError:
                    return False
            return (matches and b"\x1b]133;A" not in session.raw[mark:]
                    and b"\x1b]133;C" not in session.raw[mark:])

        report.record("shell-" + name + "-keeps-the-prompt-without-running",
                      session, has_draft)
        clear_line(session)

    session.send(b"cat")
    session.wait_until(is_line("cat"))
    mark = len(session.raw)
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: VI_COMMAND_CURSOR in session.raw[mark:])
    session.send(b":fzf\rdpspc")
    session.wait_until(lambda screen: has_picker_row(
        screen, PICKER_NESTED, True, is_shell=True, query="./dpspc"))
    mark = len(session.raw)
    session.send(b"\t")
    report.record("shell-vi-fzf-inserts-a-separate-word-at-line-end", session,
                  lambda screen: is_line("cat " + shlex.quote(PICKER_NESTED))(screen)
                  and not has_text(SHELL_PICKER_HELP)(screen)
                  and b"\x1b]133;C" not in session.raw[mark:])
    clear_line(session)

    session.send(b"cat ./a-browser")
    session.wait_until(is_line("cat ./a-browser"))
    mark = len(session.raw)
    session.send(KITTY_ESCAPE)
    session.wait_until(lambda screen: VI_COMMAND_CURSOR in session.raw[mark:])
    session.send(b":fzf\rchild")
    seeded = session.wait_until(lambda screen: has_picker_row(
        screen, PICKER_CHILD, True, is_shell=True, query=PICKER_DIRECTORY + "child"))
    session.send(b"\t")
    report.record("shell-vi-fzf-seeds-and-replaces-the-path-at-line-end", session,
                  lambda screen: seeded and is_line("cat " + PICKER_CHILD)(screen)
                  and not has_text(SHELL_PICKER_HELP)(screen)
                  and b"\x1b]133;C" not in session.raw[mark:])
    clear_line(session)
    session.send(b"set -o emacs\r")
    session.wait_until(is_line(""))


DIRTY_PROMPT = "there are unsaved changes. save (s), discard (d), cancel (c):"


def has_green_minibuffer(prompt, typed):
    def do_check(screen):
        row = screen.row
        if row >= len(screen.rows):
            return False
        line = screen.get_lines()[row]
        if line.strip() != prompt + typed or screen.column != len(line):
            return False
        start = len(line) - len(typed)
        return all(cell[3] == (92,) for cell in screen.rows[row][start:len(line)])
    return do_check


def run_slurp_minibuffer_checks(session, directory, report):
    switched = os.path.join(directory, "slurp-switch.txt")
    completed = os.path.join(directory, "slurp-open space.txt")
    with open(switched, "w") as handle:
        handle.write("one\n  two\nthree\n")
    with open(completed, "w") as handle:
        handle.write("target\n")

    session.send(ALT_X + b"goto-line")
    report.record("shell-m-x-types-in-green", session,
                  has_green_minibuffer("M-x ", "goto-line"))
    session.send(CTRL_C)
    session.wait_until(lambda screen: is_line("")(screen)
                       and not has_minibuffer("M-x goto-line")(screen))

    session.send(b"slurp slurp-switch.txt\r")
    session.wait_until(has_row("three"))
    session.send(ALT_X + b"goto-li")
    report.record("slurp-m-x-types-in-green", session,
                  has_green_minibuffer("M-x ", "goto-li"))
    session.send(b"\t")
    session.wait_until(has_minibuffer("M-x goto-line"))
    report.record("slurp-m-x-tab-completes", session,
                  has_minibuffer("M-x goto-line"))
    session.send(b"\r")
    session.wait_until(has_minibuffer("Goto line:"))
    session.send(b"2")
    report.record("slurp-goto-line-types-in-green", session,
                  has_green_minibuffer("Goto line: ", "2"))
    session.send(b"\rX" + CTRL_X + b"s")
    report.record("slurp-goto-line-preserves-indentation", session,
                  lambda screen: read_bytes(switched) == b"one\nX  two\nthree\n")
    session.send(ALT_X + b"edit\r")
    session.wait_until(has_slurp_picker)
    session.send(b"slurp-open\t")
    report.record("slurp-find-file-completes-raw-spaced-path", session,
                  has_row("target"))

    def edit_target():
        session.send(b"\x1b[1;5H" + CTRL_E + b"!")
        session.wait_until(has_row("target!"))

    def switch_to_other_file():
        session.send(ALT_X + b"find-file\r")
        session.wait_until(has_slurp_picker)
        session.send(b"slurp-switch.txt\r")
        return session.wait_until(has_minibuffer(DIRTY_PROMPT))

    edit_target()
    opened = switch_to_other_file()
    session.send(b"c")
    report.record("slurp-unsaved-prompt-types-in-green", session,
                  lambda screen: opened
                  and has_green_minibuffer(DIRTY_PROMPT + " ", "c")(screen))
    session.send(b"\r")
    report.record("slurp-find-file-cancel-preserves-draft", session,
                  lambda screen: not has_text(DIRTY_PROMPT)(screen)
                  and has_row("target!")(screen)
                  and read_bytes(completed) == b"target\n")

    for reply in (b"d", b"discard"):
        opened = switch_to_other_file()
        session.send(reply + b"\r")
        report.record("slurp-find-file-%s-discards-draft" % reply.decode(),
                      session, lambda screen: opened
                      and has_row("X  two")(screen)
                      and read_bytes(completed) == b"target\n")
        session.send(ALT_X + b"find-file\r")
        session.wait_until(has_slurp_picker)
        session.send(b"slurp-open space.txt\r")
        session.wait_until(has_row("target"))
        edit_target()

    opened = switch_to_other_file()
    session.send(b"s\r")
    report.record("slurp-find-file-save-precedes-switch", session,
                  lambda screen: opened and has_row("X  two")(screen)
                  and read_bytes(completed) == b"target!\n")
    session.send(CTRL_X + CTRL_C)
    session.wait_until(is_line(""))


def run_slurp_filter_checks(binary, directory, command_directory, report):
    source = os.path.join(directory, "slurp-filter-source")
    output = os.path.join(directory, "slurp-filter-tee")
    with open(source, "wb") as handle:
        handle.write(b"filter input\n")

    session = Session(binary, directory, command_directory)
    try:
        if not report.record("slurp-filter-prompt-ready", session, is_line("")):
            return
        session.send(b"slurp; printf '<slurp-tty:%s>\\n' \"$?\"\r")
        if not report.record("slurp-with-tty-input-still-requires-an-operand",
                             session, has_output("<slurp-tty:2>", 1)):
            return
        session.send(b"slurp - <slurp-filter-source\r")
        if not report.record("slurp-filter-redirect-shows-initial-buffer", session,
                             has_row("filter input")):
            return
        session.send(b"!")
        if not report.record("slurp-filter-redirect-redraws-without-motion", session,
                             has_row("filter input!")):
            return
        session.send(CTRL_X + b"s")
        if not report.record("slurp-filter-redirect-shows-save-without-motion", session,
                             has_text("staged 14 bytes")):
            return
        session.send(CTRL_X + CTRL_C)
        if not session.wait_until(is_line("")):
            report.record("slurp-filter-redirect-returns-to-prompt", session, is_line(""))
            return

        pipeline = b" <slurp-filter-source | koshkit tee slurp-filter-tee >/dev/null"
        session.send(b"slurp" + pipeline + b"\r")
        if not report.record("slurp-filter-implicit-file-input", session,
                             has_row("filter input")):
            return
        session.send(b"?" + CTRL_X + b"s")
        if not report.record("slurp-filter-tee-receives-nothing-on-stage", session,
                             lambda screen: has_text("staged 14 bytes")(screen)
                             and read_bytes(output) == b""):
            return
        session.send(ALT_X + b"save-and-quit\r")
        if not report.record("slurp-filter-tee-receives-only-accepted-bytes", session,
                             lambda screen: is_line("")(screen)
                             and read_bytes(output) == b"filter input?\n"
                             and read_bytes(source) == b"filter input\n"):
            return

        session.send(b"printf 'pipe input\\n' | koshkit slurp >slurp-filter-tee; "
                     b"printf '<saved:%s>\\n' \"$?\"\r")
        if not report.record("slurp-filter-implicit-pipe-input", session,
                             has_row("pipe input")):
            return
        session.send(b"?" + CTRL_X + b"s" + b"!" + (CTRL_X + CTRL_C) * 2)
        if not report.record("slurp-filter-quit-emits-only-the-last-save", session,
                             lambda screen: has_output("<saved:0>", 1)(screen)
                             and read_bytes(output) == b"pipe input?\n"):
            return

        cancelled = os.path.join(directory, "slurp-filter-cancel")
        session.send(b"printf 'cancel input\\n' | koshkit slurp >slurp-filter-cancel; "
                     b"printf '<interrupt:%s>\\n' \"$?\"\r")
        if not report.record("slurp-filter-interrupt-shows-the-buffer", session,
                             has_row("cancel input")):
            return
        session.send(b"?" + CTRL_C + CTRL_C)
        if not report.record("slurp-filter-interrupt-emits-nothing", session,
                             lambda screen: has_output("<interrupt:130>", 1)(screen)
                             and read_bytes(cancelled) == b""):
            return

        for name, command, edit, quit_keys in (
                ("vi", b"koshkit vi", b"", b":q\r"),
                ("vi-normal", b"slurp -V", b"A!", b":q!\r"),
                ("vi-insert", b"slurp -v", b"!", b":q!\r"),
                ("emacs", b"koshkit emacs", b"!", (CTRL_X + CTRL_C) * 2)):
            marker = ("<%s-quit:%%s>" % name).encode()
            session.send(b"set -o pipefail; " + command + pipeline
                         + b"; printf '" + marker + b"\\n' \"$?\"\r")
            if not session.wait_until(has_row("filter input")):
                report.record("slurp-filter-" + name + "-shows-the-buffer",
                              session, has_row("filter input"))
                return
            if edit:
                session.send(edit)
                session.wait_until(has_row("filter input!"))
            if name in ("vi-normal", "vi-insert"):
                session.send(ESCAPE)
                session.wait_until(has_text("emulating vi normal"))
            session.send(quit_keys)
            if not report.record("slurp-filter-" + name + "-unsaved-quit-fails",
                                 session,
                                 lambda screen: has_output(
                                     (marker % b"1").decode(), 1)(screen)
                                 and read_bytes(output) == b""):
                return

        session.send(b"slurp -V" + pipeline + b"; printf '<write:%s>\\n' \"$?\"\r")
        session.wait_until(has_row("filter input"))
        session.send(b":write\r")
        if not report.record("slurp-filter-vi-write-stages-output", session,
                             lambda screen: has_text("staged 13 bytes")(screen)
                             and read_bytes(output) == b""):
            return
        session.send(b":q\r")
        if not report.record("slurp-filter-vi-quit-emits-written-text", session,
                             lambda screen: has_output("<write:0>", 1)(screen)
                             and read_bytes(output) == b"filter input\n"):
            return

        session.send(b"slurp -e </dev/null >slurp-filter-tee; "
                     b"printf '<empty-save:%s>\\n' \"$?\"\r")
        session.wait_until(has_text("emulating emacs"))
        session.send(ALT_X + b"save-and-quit\r")
        if not report.record("slurp-filter-empty-save-succeeds", session,
                             lambda screen: has_output("<empty-save:0>", 1)(screen)
                             and read_bytes(output) == b""):
            return
        session.send(b"printf '<slurp-filter-done>\\n'; exit\r")
        if (session.wait_until(has_row("<slurp-filter-done>"))
                and did_exit_cleanly(session)):
            print("slurp-filter-session-exits PASS")
        else:
            report.is_ok = False
            print("slurp-filter-session-exits FAIL")
    finally:
        if not session.is_closed:
            # Release the terminal first in case the child is draining output.
            os.close(session.fd)
            try:
                os.kill(session.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            deadline = time.monotonic() + WAIT_SECONDS
            while time.monotonic() < deadline:
                if os.waitpid(session.pid, os.WNOHANG)[0]:
                    break
                time.sleep(0.02)
            else:
                report.is_ok = False
                sys.stderr.write("slurp filter PTY child could not be reaped\n")


def run_slurp_checks(binary, directory, command_directory, report):
    script = os.path.join(directory, "slurp-script.sh")
    notes = os.path.join(directory, "slurp-notes.txt")
    binary_file = os.path.join(directory, "slurp-binary")
    with open(script, "w") as handle:
        handle.write("#!/bin/sh\necho one\necho two\n")
    with open(notes, "w") as handle:
        handle.write("first note\nsecond note\n")
    with open(binary_file, "wb") as handle:
        handle.write(b"a\0b")
    surrogate_file = os.path.join(directory, "slurp-surrogate")
    with open(surrogate_file, "wb") as handle:
        handle.write(b"keep\xed\xa0\x80me\n")
    locked_directory = os.path.join(directory, "slurp-locked")
    locked = os.path.join(locked_directory, "kept.txt")
    os.mkdir(locked_directory)
    with open(locked, "w") as handle:
        handle.write("original\n")
    os.chmod(locked_directory, 0o555)
    shared_directory = os.path.join(directory, "slurp-shared")
    shared = os.path.join(shared_directory, "doc.txt")
    os.mkdir(shared_directory)
    os.chmod(shared_directory, 0o777)
    with open(shared, "w") as handle:
        handle.write("doc\n")
    session = Session(binary, directory, command_directory)
    try:
        session.wait_until(is_line(""))
        run_slurp_minibuffer_checks(session, directory, report)
        filtered = os.path.join(directory, "slurp-filter.out")

        vi_completed = os.path.join(
            directory,
            "slurp-vi-open space with a long filename past sixty four bytes.txt")
        with open(vi_completed, "w") as handle:
            handle.write("vi target\n")
        session.send(b"koshkit vi slurp-switch.txt\r")
        session.wait_until(has_text("emulating vi normal"))
        session.send(b":edit " + os.path.basename(vi_completed).encode() + b"\r")
        report.record("slurp-vi-edit-opens-raw-spaced-path", session,
                      has_row("vi target"))
        session.send(b"A?")
        session.wait_until(lambda screen: has_row("vi target?")(screen)
                           and has_text("emulating vi insert")(screen))
        session.send(KITTY_ESCAPE)
        session.wait_until(has_text("emulating vi normal"))
        session.send(b":e slurp-switch.txt\r")
        session.wait_until(has_minibuffer(DIRTY_PROMPT))
        session.send(b"cancel\r")
        report.record("slurp-vi-edit-cancel-preserves-draft", session,
                      lambda screen: has_row("vi target?")(screen)
                      and read_bytes(vi_completed) == b"vi target\n")
        session.send(b":edit slurp-switch.txt\r")
        session.wait_until(has_minibuffer(DIRTY_PROMPT))
        session.send(b"save\r")
        report.record("slurp-vi-edit-save-precedes-switch", session,
                      lambda screen: has_row("X  two")(screen)
                      and read_bytes(vi_completed) == b"vi target?\n")
        session.send(b":q\r")
        session.wait_until(is_line(""))

        session.send(b"printf 'one\\n' | slurp - >slurp-filter.out\r")
        session.wait_until(has_row("one"))
        session.send(CTRL_A + CTRL_K + b"two" + CTRL_X + b"s")
        report.record("slurp-filter-save-stages-without-output", session,
                      lambda screen: has_text("staged 4 bytes")(screen)
                      and read_bytes(filtered) == b"")
        session.send(CTRL_X + b"s" + ALT_X + b"save-and-quit\r")
        report.record("slurp-filter-accept-emits-once-without-terminal-bytes", session,
                      lambda screen: is_line("")(screen)
                      and read_bytes(filtered) == b"two\n")
        session.send(b"printf 'kept\\n' | koshkit slurp - >slurp-filter.out\r")
        session.wait_until(has_row("kept"))
        session.send(b"!" + CTRL_X + b"s" + CTRL_X + CTRL_C)
        report.record("slurp-filter-staged-quit-emits-the-buffer", session,
                      lambda screen: is_line("")(screen)
                      and read_bytes(filtered) == b"kept!\n")
        for name, payload, expected in (
                ("empty", b"", b""), ("crlf", b"one\r\n", b"one\r\n"),
                ("no-final-newline", b"one", b"one"),
                ("single-newline", b"\n", b"\n")):
            source = os.path.join(directory, "slurp-filter-input")
            with open(source, "wb") as handle:
                handle.write(payload)
            session.send(("slurp - <slurp-filter-input >slurp-filter.out\r").encode())
            session.wait_until(has_text("emulating emacs"))
            session.send(ALT_X + b"save-and-quit\r")
            report.record("slurp-filter-keeps-" + name, session,
                          lambda screen: is_line("")(screen)
                          and read_bytes(filtered) == expected)
        source = os.path.join(directory, "slurp-filter-input")
        with open(source, "wb") as handle:
            handle.write(b"vi\n")
        session.send(b"koshkit vi - <slurp-filter-input >slurp-filter.out\r")
        session.wait_until(has_text("emulating vi normal"))
        session.send(b":wq\r")
        report.record("slurp-filter-vi-alias-accepts", session,
                      lambda screen: is_line("")(screen)
                      and read_bytes(filtered) == b"vi\n")
        session.send(b"printf 'switch\\n' | slurp - >slurp-filter.out\r")
        session.wait_until(has_row("switch"))
        session.send(b"\x1b[1;5H" + CTRL_E + b"!")
        session.wait_until(has_row("switch!"))
        session.send(ALT_X + b"find-file\r")
        session.wait_until(has_slurp_picker)
        session.send(b"slurp-open space.txt\r")
        session.wait_until(has_minibuffer(DIRTY_PROMPT))
        session.send(b"save\r")
        report.record("slurp-filter-save-on-switch-emits-once", session,
                      lambda screen: has_row("target!")(screen)
                      and read_bytes(filtered) == b"switch!\n")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))
        session.send(("'%s' -c \"printf 'standalone\\\\n' | slurp - >slurp-filter.out\"; "
                      "printf '<standalone-done>\\n'\r" % binary).encode())
        session.wait_until(has_row("standalone"))
        session.send(ALT_X + b"save-and-quit\r")
        report.record("slurp-filter-standalone-restores-terminal", session,
                      lambda screen: read_bytes(filtered) == b"standalone\n"
                      and b"<standalone-done>" in session.raw
                      and is_line("")(screen))
        session.send(("'%s' -c 'slurp slurp-switch.txt; slurp slurp-switch.txt'; "
                      "printf '<repeat-session-done:%%s>\\n' \"$?\"\r" % binary).encode())
        session.wait_until(has_row("X  two"))
        session.send(ALT_X + b"find-file\r")
        session.wait_until(has_slurp_picker)
        session.send(b"slurp-open space.txt\r")
        session.wait_until(has_row("target!"))
        session.send(CTRL_X + CTRL_C)
        session.wait_until(has_row("X  two"))
        session.send(CTRL_X + b"z\x1b[1;5H" + CTRL_E + b"!")
        edited = session.wait_until(has_row("one!"))
        session.send(b"\x7f" + ALT_X + b"save-and-quit\r")
        report.record("slurp-new-editor-does-not-repeat-freed-path", session,
                      lambda screen: edited and has_row("<repeat-session-done:0>")(screen))
        session.send(b"slurp slurp-script.sh\r")
        report.record("slurp-shows-the-script-without-line-numbers", session,
                      has_row("echo one"))
        session.send(b" # edited\r")
        report.record("slurp-enter-starts-a-new-line", session,
                      has_text("line 4 of 4"))
        session.send(CTRL_X + b"s")
        report.record("slurp-ctrl-x-s-saves-and-keeps-editing", session,
                      lambda screen: has_text("wrote 38 bytes")(screen)
                      and has_text("line 4 of 4")(screen)
                      and read_slurped(script)
                      == "#!/bin/sh\necho one\necho two # edited\n\n")
        session.send(b"\t")
        report.record("slurp-tab-on-a-blank-line-inserts-a-tab", session,
                      lambda screen: has_text("line 4 of 4, column 2")(screen)
                      and not has_text("selecting completions")(screen))
        session.send(b"echo")
        settle(session, 0.2)
        report.record("slurp-script-command-shows-no-ghost-or-hint", session,
                      lambda screen: has_text("line 4 of 4, column 6")(screen)
                      and not any(cell[1] for cell in screen.rows[screen.row])
                      and not has_text("selecting completions")(screen))
        session.send(b"\t")
        report.record("slurp-tab-past-the-line-start-inserts-a-tab", session,
                      lambda screen: has_text("line 4 of 4, column 7")(screen)
                      and not has_text("selecting completions")(screen))
        session.send(CTRL_X + b"s")
        report.record("slurp-tab-inserts-literal-tabs-in-a-script", session,
                      lambda screen: has_text("wrote 44 bytes")(screen)
                      and read_slurped(script).endswith(
                          "echo two # edited\n\techo\t\n"))
        session.send(CTRL_X + CTRL_C)
        report.record("slurp-leaves-a-saved-buffer-at-once", session,
                      is_line(""))

        os.chmod(script, 0o751)
        session.send(b"slurp -v slurp-script.sh\r")
        session.wait_until(has_row("echo two # edited"))
        session.send(b"!")
        settle(session, 0.2)
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b":wq\r")
        report.record("slurp-vi-write-quit-saves", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(script).endswith("\techo\t!\n"))
        report.record("slurp-save-keeps-the-file-mode", session,
                      lambda screen: os.stat(script).st_mode & 0o7777 == 0o751)

        session.send(b"slurp slurp-locked/kept.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "original"
                                              for line in screen.get_lines()))
        session.send(b" changed" + CTRL_X + b"s")
        report.record("slurp-failed-save-keeps-the-original", session,
                      lambda screen: has_text("unable to write the file")(screen)
                      and has_text("line 1 of 1")(screen)
                      and read_slurped(locked) == "original\n")
        do_discard(session)

        session.send(b"slurp -v slurp-notes.txt\r")
        report.record("slurp-shows-the-text-file", session,
                      has_row("second note"))
        session.send(b"?")
        settle(session, 0.2)
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b":q!\r")
        report.record("slurp-vi-quit-leaves-the-file", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(notes) == "first note\nsecond note\n")

        session.send(b"slurp slurp-notes.txt\r")
        session.wait_until(has_row("second note"))
        session.send(ALT_X + b"get-option\r")
        session.wait_until(has_text("Get option:"))
        session.send(b"mood\r")
        report.record("slurp-text-file-gets-an-option", session,
                      has_text("mood="))
        session.send(b";x")
        session.wait_until(has_row("second note;x"))
        session.send(ALT_X + b"format-buffer\r!")
        report.record("slurp-text-file-is-not-formatted", session,
                      has_row("second note;x!"))
        do_discard(session)

        session.send(b"slurp -v slurp-notes.txt\r")
        session.wait_until(has_row("second note"))
        session.send(KITTY_ESCAPE)
        session.wait_until(has_text("emulating vi normal"))
        session.send(b":set editor.auto_cl\t")
        report.record("slurp-vi-set-tab-completes-the-option", session,
                      has_minibuffer(
                          ":set editor.auto_close_brackets_and_quotes"))
        session.send(b"?\r")
        report.record("slurp-vi-set-enter-queries-the-option", session,
                      has_minibuffer(
                          "editor.auto_close_brackets_and_quotes=off"))
        session.send(KITTY_ESCAPE)
        session.wait_until(has_text("emulating vi normal"))
        session.send(b":q\r")
        session.wait_until(is_line(""))

        session.send(b"koshconf set completion.on_tab off\r")
        session.wait_until(is_line(""))
        session.send(b"slurp slurp-notes.txt\r")
        session.wait_until(has_row("second note"))
        session.send(b";x")
        session.wait_until(has_row("second note;x"))
        session.send(ALT_X + b"format-buffer\r!")
        report.record("slurp-text-file-without-completion-is-not-formatted",
                      session, has_row("second note;x!"))
        do_discard(session)
        session.send(b"koshconf set completion.on_tab on\r")
        session.wait_until(is_line(""))

        found = os.path.join(directory, "slurp-find.txt")
        with open(found, "w") as handle:
            handle.write("alpha beta\ngamma beta\n" + " ".join(
                "word%02d" % index for index in range(16)) + "\n")
        session.send(b"slurp slurp-find.txt\r")
        session.wait_until(has_text("line 3 of 3"))
        session.send(b"\x12alpha")
        session.wait_until(has_text("Find backward: alpha"))
        report.record("slurp-ctrl-r-shows-the-find-backward-label", session,
                      lambda screen: has_text("match 1 of 1")(screen)
                      and has_text("ctrl-s for the next match")(screen))
        session.send(b"\r")
        report.record("slurp-ctrl-r-finds-backward", session,
                      has_text("line 1 of 3, column 1,"))
        session.send(b"\x13beta")
        session.wait_until(has_text("match 1 of 2"))
        report.record("slurp-ctrl-s-shows-the-find-label-and-count", session,
                      lambda screen: has_text("Find: beta")(screen)
                      and has_text("enter to stay there")(screen))
        session.send(b"zzq")
        session.wait_until(has_text("no match"))
        report.record("slurp-ctrl-s-shows-no-match", session,
                      lambda screen: has_text(
                          "backspace to change the text")(screen))
        session.send(BACKSPACE * 3)
        session.wait_until(has_text("match 1 of 2"))
        session.send(b"\x13\r")
        report.record("slurp-ctrl-s-steps-to-the-next-match", session,
                      has_text("line 2 of 3, column 7,"))
        session.send(b"\x1b<")
        report.record("slurp-alt-less-goes-to-the-start", session,
                      has_text("line 1 of 3, column 1,"))
        session.send(b"\x1b[1;5F")
        report.record("slurp-ctrl-end-goes-to-the-end", session,
                      has_text("line 3 of 3, column 112,"))
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        session.send(b"slurp -v slurp-find.txt\r")
        session.wait_until(has_text("line 3 of 3"))
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b"gg/beta")
        session.wait_until(has_text("match 1 of 2"))
        report.record("slurp-vi-slash-shows-the-match-count", session,
                      lambda screen: has_text("/beta")(screen)
                      and has_text("enter to go to the match")(screen)
                      and not has_text(
                          "ctrl-s for the next match")(screen))
        session.send(b"\r")
        report.record("slurp-vi-slash-finds-forward", session,
                      has_text("line 1 of 3, column 7,"))
        session.send(b"n")
        report.record("slurp-vi-n-finds-again", session,
                      has_text("line 2 of 3, column 7,"))
        session.send(b"gg/a\rn?\x7fn")
        report.record("slurp-vi-closed-find-keeps-the-direction", session,
                      has_text("line 2 of 3, column 2,"))
        session.send(b"Ggqq")
        report.record("slurp-vi-gq-wraps-the-line", session,
                      lambda screen: has_row("word00 word01 word02 word03 "
                                             "word04 word05 word06 word07 "
                                             "word08 word09 word10")(screen)
                      and has_row("word11 word12 word13 word14 word15")(screen))
        session.send(b":q!\r")
        session.wait_until(is_line(""))

        session.send(b"koshconf set editor.wrap_width 20\r")
        session.wait_until(is_line(""))
        session.send(b"slurp -v slurp-find.txt\r")
        session.wait_until(has_text("line 3 of 3"))
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b"Ggqq")
        report.record("slurp-vi-gq-wraps-at-the-set-width", session,
                      lambda screen: has_row("word00 word01 word02")(screen)
                      and has_row("word15")(screen))
        session.send(b":q!\r")
        session.wait_until(is_line(""))

        wrapped = os.path.join(directory, "slurp-wrap.txt")
        with open(wrapped, "w") as handle:
            handle.write("aaaa bbbb cccc dddd eeee ffff\n\n"
                         "aaaa bbbb cccc dddd eeee ffff\n")
        session.send(b"slurp -v slurp-wrap.txt\r")
        session.wait_until(has_text("line 3 of 3"))
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b"ggVgqG.")
        report.record("slurp-vi-dot-repeats-a-visual-gq", session,
                      lambda screen: sum(line.rstrip() == "eeee ffff"
                                         for line in screen.get_lines()) == 2)
        session.send(b":q!\r")
        session.wait_until(is_line(""))
        session.send(b"koshconf set editor.wrap_width 80\r")
        session.wait_until(is_line(""))

        session.send(b"slurp slurp-notes.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "second note"
                                              for line in screen.get_lines()))
        session.send(b" saved")
        session.wait_until(lambda screen: any(
            line.rstrip() == "second note saved"
            for line in screen.get_lines()))
        session.send(CTRL_X + b"s")
        report.record("slurp-ctrl-x-s-saves", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_slurped(notes)
                      == "first note\nsecond note saved\n")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        session.send(b"slurp slurp-notes.txt\r")
        session.wait_until(lambda screen: any(
            line.rstrip() == "second note saved"
            for line in screen.get_lines()))
        session.send(b" lost")
        session.wait_until(lambda screen: any(
            line.rstrip() == "second note saved lost"
            for line in screen.get_lines()))
        session.send(CTRL_C)
        report.record("slurp-ctrl-c-asks-before-dropping-edits", session,
                      has_text("ctrl-c again to discard them"))
        session.send(CTRL_C)
        report.record("slurp-second-ctrl-c-drops-the-edits", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(notes)
                      == "first note\nsecond note saved\n")

        session.send(b"slurp -v slurp-notes.txt\r")
        session.wait_until(lambda screen: any(
            line.rstrip() == "second note saved"
            for line in screen.get_lines()))
        session.send(b"?")
        settle(session, 0.2)
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b":q\r")
        report.record("slurp-vi-quit-refuses-to-drop-edits", session,
                      has_text(":q! to discard them"))
        session.send(b":q!\r")
        session.wait_until(is_line(""))

        session.send(b"slurp slurp-notes.txt\r")
        session.wait_until(lambda screen: any(
            line.rstrip() == "second note saved"
            for line in screen.get_lines()))
        session.send(CTRL_X + CTRL_C)
        report.record("slurp-ctrl-x-ctrl-c-leaves-an-unedited-file", session,
                      is_line(""))

        backups = {name for name in os.listdir(directory)
                   if name.startswith(".kosh-slurp-backup")}
        session.send(b"slurp slurp-shared/doc.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "doc"
                                              for line in screen.get_lines()))
        session.send(b" kept" + CTRL_X + b"s")
        session.wait_until(has_text("wrote"))
        session.send(CTRL_X + CTRL_C)
        report.record("slurp-in-place-save-removes-its-backup", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(shared) == "doc kept\n"
                      and {name for name in os.listdir(directory)
                           if name.startswith(".kosh-slurp-backup")}
                      == backups)

        session.send(b"slurp slurp-shared/doc.txt\r")
        session.wait_until(has_row("doc kept"))
        swapped = os.path.join(shared_directory, "swapped.txt")
        with open(swapped, "w") as handle:
            handle.write("other\n")
        os.replace(swapped, shared)
        session.send(b" edit" + CTRL_X + b"s")
        report.record("slurp-refuses-a-file-swapped-while-open", session,
                      lambda screen: has_text("another file took its place")(
                          screen)
                      and read_slurped(shared) == "other\n")
        do_discard(session)

        private = os.path.join(directory, "slurp-private.txt")
        with open(private, "w") as handle:
            handle.write("mine\n")
        session.send(b"slurp slurp-private.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "mine"
                                              for line in screen.get_lines()))
        swapped = os.path.join(directory, "slurp-swapped.txt")
        with open(swapped, "w") as handle:
            handle.write("theirs\n")
        os.replace(swapped, private)
        session.send(b" edit" + CTRL_X + b"s")
        report.record("slurp-copy-save-refuses-a-swapped-file", session,
                      lambda screen: has_text("another file took its place")(
                          screen)
                      and read_slurped(private) == "theirs\n")
        do_discard(session)

        gone = os.path.join(directory, "slurp-gone.txt")
        with open(gone, "w") as handle:
            handle.write("kept\n")
        session.send(b"slurp slurp-gone.txt\r")
        session.wait_until(has_text("line 1 of 1"))
        os.unlink(gone)
        session.send(b" again" + CTRL_X + b"s")
        report.record("slurp-keeps-editing-after-a-refused-save", session,
                      lambda screen: has_text("unable to write the file")(screen)
                      and has_text("line 1 of 1, column 11")(screen)
                      and not os.path.exists(gone))
        do_discard(session)

        mixed = os.path.join(directory, "slurp-mixed.txt")
        with open(mixed, "wb") as handle:
            handle.write(b"one\r\ntwo\nthree\n")
        session.send(b"slurp slurp-mixed.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "three"
                                              for line in screen.get_lines()))
        session.send(CTRL_X + b"s")
        report.record("slurp-keeps-mixed-line-endings", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_bytes(mixed) == b"one\r\ntwo\nthree\n")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        crlf = os.path.join(directory, "slurp-crlf.txt")
        with open(crlf, "wb") as handle:
            handle.write(b"a\r\nb\r\n")
        session.send(b"slurp slurp-crlf.txt\r")
        session.wait_until(has_text("CRLF endings"))
        session.send(b"x" + CTRL_X + b"s")
        report.record("slurp-keeps-crlf-endings", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_bytes(crlf) == b"a\r\nbx\r\n")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        unterminated = os.path.join(directory, "slurp-unterminated.txt")
        with open(unterminated, "wb") as handle:
            handle.write(b"abc")
        session.send(b"slurp slurp-unterminated.txt\r")
        session.wait_until(has_text("line 1 of 1"))
        session.send(b"d" + CTRL_X + b"s")
        report.record("slurp-keeps-a-missing-final-newline", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_bytes(unterminated) == b"abcd")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        large = os.path.join(directory, "slurp-large.txt")
        large_contents = b"x" * 79 + b"\n"
        with open(large, "wb") as handle:
            handle.write(large_contents * 1300)
        session.send(b"slurp slurp-large.txt\r")
        session.wait_until(has_text("line 1 of 1300"))
        session.send(b"y" + CTRL_X + b"s")
        report.record("slurp-edits-a-file-over-64-kib", session,
                      lambda screen: has_text("wrote")(screen)
                      and len(read_bytes(large)) == 80 * 1300 + 1
                      and read_bytes(large).count(b"y") == 1)
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        first = os.path.join(directory, "slurp-first.txt")
        second = os.path.join(directory, "slurp-second.txt")
        with open(first, "wb") as handle:
            handle.write(b"one\ntwo\nthree\n")
        with open(second, "wb") as handle:
            handle.write(b"alpha\n")
        session.send(b"koshkit vi +2 slurp-first.txt slurp-second.txt\r")
        report.record("vi-opens-the-line-in-normal-mode", session,
                      lambda screen: has_text("line 2 of 3, column 1, byte 1")(
                          screen) and has_text("emulating vi normal")(screen))
        session.send(b"iZ")
        settle(session, 0.2)
        session.send(KITTY_ESCAPE)
        settle(session, 0.2)
        session.send(b":wq\r")
        report.record("vi-opens-the-next-file-after-a-save", session,
                      lambda screen: has_text("line 1 of 1, column 1")(screen)
                      and read_bytes(first) == b"one\nZtwo\nthree\n")
        session.send(b"$")
        session.send(b":3\r")
        report.record("vi-colon-line-clamps-to-the-last-line", session,
                      has_text("line 1 of 1, column 1"))
        session.send(b":q\r")
        session.wait_until(is_line(""))

        oversized = os.path.join(directory, "slurp-oversized.txt")
        with open(oversized, "wb") as handle:
            handle.write(b"a" * (16 * 1024 * 1024 + 1))
        session.send(b"slurp slurp-oversized.txt\r")
        report.record("slurp-refuses-a-file-over-the-limit", session,
                      lambda screen: any("is longer than" in line
                                         for line in screen.get_lines())
                      and is_line("")(screen))

        blank = os.path.join(directory, "slurp-blank.txt")
        with open(blank, "w") as handle:
            handle.write("\n")
        session.send(b"slurp slurp-blank.txt\r")
        session.wait_until(has_text("line 1 of 1"))
        session.send(CTRL_X + b"s")
        report.record("slurp-keeps-a-lone-newline", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_bytes(blank) == b"\n")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        tabbed = os.path.join(directory, "slurp-tabbed.txt")
        with open(tabbed, "w") as handle:
            handle.write("x\ny\n")
        session.send(b"slurp slurp-tabbed.txt\r")
        session.wait_until(has_text("line 2 of 2"))
        session.send(UP + b"\t")
        session.wait_until(has_text("line 1 of 2, column 3"))
        report.record("slurp-draws-a-tab-as-blank-columns", session,
                      lambda screen: has_row("x")(screen)
                      and not has_text("x>")(screen))
        session.send(CTRL_X + b"s")
        report.record("slurp-tab-inserts-a-tab-in-a-text-file", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_bytes(tabbed) == b"x\t\ny\n")
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        keyed = os.path.join(directory, "slurp-keyed.txt")
        with open(keyed, "w") as handle:
            handle.write("one\ntwo\n  three\n\nfour\n")
        session.send(b"slurp -v slurp-keyed.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "four"
                                              for line in screen.get_lines()))
        mark = len(session.raw)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: VI_COMMAND_CURSOR
                           in get_raw_since(session, mark))
        session.send(b"ggonew")
        session.wait_until(lambda screen: any(line.rstrip() == "new"
                                              for line in screen.get_lines()))
        mark = len(session.raw)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: VI_COMMAND_CURSOR
                           in get_raw_since(session, mark))
        session.send(b"jJ}iX")
        session.wait_until(lambda screen: any(line.rstrip() == "X"
                                              for line in screen.get_lines()))
        mark = len(session.raw)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: VI_COMMAND_CURSOR
                           in get_raw_since(session, mark))
        session.send(b":wq\r")
        report.record("vi-o-j-J-and-brace-keys-edit-the-file", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(keyed)
                      == "one\nnew\ntwo three\nX\nfour\n")

        ranged = os.path.join(directory, "slurp-ranged.txt")
        with open(ranged, "w") as handle:
            handle.write("x a\nx b\nx c\nx d\n")
        session.send(b"slurp -v slurp-ranged.txt\r")
        session.wait_until(lambda screen: any(line.rstrip() == "x d"
                                              for line in screen.get_lines()))
        mark = len(session.raw)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: VI_COMMAND_CURSOR
                           in get_raw_since(session, mark))
        session.send(b"ggjVj:")
        report.record("vi-visual-colon-opens-a-range-prompt", session,
                      lambda screen: any(line.strip() == ":'<,'>"
                                         for line in screen.get_lines()))
        session.send(b"s/x/y/\r")
        session.wait_until(lambda screen: any(line.rstrip() == "y c"
                                              for line in screen.get_lines()))
        session.send(b":wq\r")
        report.record("vi-visual-range-substitutes-only-its-lines", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(ranged) == "x a\ny b\ny c\nx d\n")

        stepped = os.path.join(directory, "slurp-stepped.txt")
        with open(stepped, "w") as handle:
            handle.write("abcdef\nxy\nlonger line\n")
        session.send(b"slurp -v slurp-stepped.txt\r")
        session.wait_until(has_text("line 3 of 3"))
        mark = len(session.raw)
        session.send(KITTY_ESCAPE)
        session.wait_until(lambda screen: VI_COMMAND_CURSOR
                           in get_raw_since(session, mark))
        session.send(b"gg$\r\r")
        report.record("vi-enter-steps-down-like-j", session,
                      lambda screen: has_text("line 3 of 3, column 6,")(screen)
                      and has_text("emulating vi normal")(screen))
        session.send(b":q\r")
        session.wait_until(is_line(""))

        selected = os.path.join(directory, "slurp-select.txt")
        with open(selected, "w") as handle:
            handle.write("alpha beta gamma\nsecond line\n")
        session.send(b"slurp slurp-select.txt\r")
        session.wait_until(has_row("second line"))
        session.send(b"\x1b[1;5H" + b"\x1b[1;2C" * 6)
        report.record("slurp-emacs-shift-right-selects", session,
                      has_selection)
        session.send(BACKSPACE)
        report.record("slurp-emacs-backspace-erases-the-selection", session,
                      lambda screen: has_row("beta gamma")(screen)
                      and not has_selection(screen))
        session.send(b"\x1b[1;6C")
        report.record("slurp-emacs-ctrl-shift-right-selects", session,
                      has_selection)
        session.send(b"\x07" + kitty_key(101, CTRL_SHIFT))
        report.record("slurp-emacs-ctrl-shift-e-selects-to-the-line-end",
                      session, has_selection)
        session.send(BACKSPACE)
        report.record("slurp-emacs-ctrl-shift-e-selection-erases", session,
                      lambda screen: not has_text("gamma")(screen)
                      and has_row("second line")(screen))
        session.send(b"\x1b[1;5H\x1b[1;5B")
        report.record("slurp-ctrl-down-moves-to-the-next-paragraph", session,
                      has_text("line 2 of 2"))
        row = find_row(session, "second line")
        session.send(mouse(0, 1, row) + mouse(32, 4, row) + mouse(32, 7, row)
                     + mouse(0, 7, row, True))
        report.record("slurp-emacs-drag-selects", session,
                      has_selection)
        session.send(b"\x17\x05\x19")
        report.record("slurp-emacs-ctrl-w-kills-the-selection", session,
                      has_row(" linesecond"))
        do_discard(session)

        session.send(b"slurp -v slurp-select.txt\r")
        row = find_row(session, "alpha beta gamma")
        session.send(mouse(0, 1, row) + mouse(32, 5, row)
                     + mouse(0, 5, row, True))
        report.record("slurp-vi-drag-enters-visual-mode", session,
                      has_text("emulating vi visual"))
        session.send(b"d")
        report.record("slurp-vi-drag-selection-deletes", session,
                      lambda screen: has_row(" beta gamma")(screen)
                      and has_text("emulating vi normal")(screen))
        session.send(b":q!\r")
        session.wait_until(is_line(""))

        session.send(b"slurp slurp-binary\r")
        report.record("slurp-refuses-a-binary-file", session,
                      lambda screen: any("is not a text file" in line
                                         for line in screen.get_lines())
                      and is_line("")(screen))

        # The editor holds no surrogate, so a file with one is refused
        # instead of opening empty.
        session.send(b"slurp slurp-surrogate\r")
        report.record("slurp-refuses-a-surrogate", session,
                      lambda screen: any(
                          "'slurp-surrogate' is not a text file" in line
                          for line in screen.get_lines())
                      and is_line("")(screen))

        # A special file can stream forever, so it is refused before reading.
        session.send(b"slurp /dev/zero\r")
        report.record("slurp-refuses-a-special-file", session,
                      lambda screen: any("is not a regular file" in line
                                         for line in screen.get_lines())
                      and is_line("")(screen))
    finally:
        session.close()
        os.chmod(locked_directory, 0o755)


def has_numbered_rows(first, last):
    def do_check(screen):
        numbers = []
        for line in screen.get_lines():
            match = re.match(r"echo line(\d+)", line)
            if line.rstrip() == "#!/bin/sh":
                numbers.append(1)
            elif match:
                numbers.append(int(match.group(1)))
        return numbers == list(range(first, last + 1))
    return do_check


def run_tall_slurp_checks(binary, directory, command_directory, report):
    script = os.path.join(directory, "slurp-tall.sh")
    with open(script, "w") as handle:
        handle.write("#!/bin/sh\n")
        for number in range(2, 61):
            handle.write("echo line%d\n" % number)
    session = Session(binary, directory, command_directory, rows=20)
    try:
        session.wait_until(is_line(""))
        session.send(b"slurp slurp-tall.sh\r")
        report.record("slurp-tall-file-shows-the-rows-around-the-caret",
                      session, has_numbered_rows(44, 60))
        session.send(UP * 30)
        report.record("slurp-tall-file-follows-the-caret-up", session,
                      has_numbered_rows(30, 46))
        session.send(b"X")
        session.send(UP * 40)
        report.record("slurp-up-on-the-first-line-recalls-no-history", session,
                      lambda screen: has_numbered_rows(1, 17)(screen)
                      and has_row("#!/bin/sh")(screen))
        session.send(CTRL_X + b"s")
        report.record("slurp-tall-file-saves-every-line", session,
                      lambda screen: has_text("wrote")(screen)
                      and read_slurped(script).count("\n") == 60
                      and "echo line30X\n" in read_slurped(script))
        session.send(CTRL_X + CTRL_C)
        session.wait_until(is_line(""))

        session.send(b"slurp slurp-tall.sh\r")
        session.wait_until(has_numbered_rows(46, 60))
        session.send(UP * 31 + b"\x05; read -")
        session.wait_until(lambda screen: any(line.endswith("; read -")
                                              for line in screen.get_lines()))
        session.send(b"\t")

        def do_find_caret_row(screen):
            lines = [line.rstrip() for line in screen.get_lines()]
            rows = [index for index, line in enumerate(lines)
                    if line.endswith("; read -")]
            return (lines, rows[0]) if rows else (lines, None)

        def is_tab_inserted_without_a_menu(screen):
            lines, row = do_find_caret_row(screen)
            return (row is not None
                    and "selecting completions" not in screen.get_lines()
                    and has_text("line 29 of 60, column 21,")(screen))

        report.record("slurp-tab-inserts-a-tab-without-a-menu", session,
                      is_tab_inserted_without_a_menu)

        def is_next_row_kept(screen):
            lines, row = do_find_caret_row(screen)
            return (row is not None and row + 1 < len(lines)
                    and lines[row + 1] == "echo line30X")

        report.record("slurp-tab-keeps-the-rows-under-the-caret", session,
                      is_next_row_kept)
        report.record("slurp-top-row-shows-the-command", session,
                      lambda screen: screen.get_lines()[0].endswith(
                          "slurp slurp-tall.sh"))
        report.record("slurp-status-rows-show-the-caret-line", session,
                      lambda screen: has_text("line 29 of 60, column 21,")(screen)
                      and has_text("emulating emacs")(screen))
        report.record("slurp-status-row-shows-key-coaching", session,
                      lambda screen: screen.get_lines()[-1].startswith(
                          "emulating emacs")
                      and screen.get_lines()[-1].endswith(
                          "emacs. ctrl-x to see the menu, alt-x to run a command"))
        session.send(CTRL_X + b"i")
        settle(session, 0.2)
        report.record("slurp-ctrl-x-i-shows-no-hint", session,
                      lambda screen: screen.get_lines()[1]
                      == "echo line29; read -"
                      and not has_text("synopsis")(screen)
                      and has_text("line 29 of 60")(screen))
        session.send(b"\x1bx")
        report.record("slurp-command-line-keeps-the-view", session,
                      lambda screen: screen.get_lines()[1]
                      == "echo line29; read -"
                      and any(line.strip() == "M-x"
                              for line in screen.get_lines()))
        session.send(ESCAPE)
        session.wait_until(has_text("line 29 of 60"))
        session.send(b"\x1b[<0;8;4M\x1b[<0;8;4m")
        report.record("slurp-mouse-press-moves-the-caret", session,
                      has_text("line 31 of 60, column 8,"))
        session.send(b"\x1b[<65;8;4M")
        report.record("slurp-wheel-scrolls-the-view", session,
                      lambda screen: has_numbered_rows(32, 48)(screen)
                      and has_text("line 32 of 60")(screen))
        session.send(KITTY_CTRL_C)
        session.wait_until(has_text("ctrl-c again"))
        session.send(KITTY_CTRL_C)
        session.wait_until(is_line(""))
    finally:
        session.close()


def run_long_slurp_checks(binary, directory, command_directory, report):
    script = os.path.join(directory, "slurp-long.sh")
    with open(script, "w") as handle:
        for number in range(1, 6001):
            handle.write("echo line%d\n" % number)
    session = Session(binary, directory, command_directory, rows=20)
    try:
        session.wait_until(is_line(""))
        session.send(b"slurp slurp-long.sh\r")
        session.wait_until(has_text("line 6000 of 6000"))
        session.send(b"\x05\rread -")
        session.wait_until(lambda screen: any(line.rstrip() == "read -"
                                              for line in screen.get_lines()))
        session.send(b"\t")
        report.record("slurp-long-file-tab-inserts-a-tab", session,
                      lambda screen: has_text("line 6001 of 6001, column 8,")(
                          screen)
                      and not has_text("selecting completions")(screen))
        session.send(b"zz")
        session.wait_until(lambda screen: any("read -" in line and "zz" in line
                                              for line in screen.get_lines()))
        session.send(b"\x07")
        report.record("slurp-long-file-ctrl-g-keeps-the-line", session,
                      lambda screen: any(line.startswith("read -")
                                         and line.endswith("zz")
                                         for line in screen.get_lines())
                      and has_text("line 6001 of 6001, column 10,")(screen)
                      and not has_text("selecting completions")(screen))
        session.send(CTRL_X + b"s")
        report.record("slurp-long-file-saves-the-tab-and-text-at-the-caret",
                      session,
                      lambda screen: has_text("wrote")(screen)
                      and read_slurped(script).endswith("read -\tzz\n"))
        session.send(KITTY_CTRL_C)
        session.wait_until(is_line(""))
    finally:
        session.close()


def run_vi_tab_checks(binary, directory, command_directory, report):
    script = os.path.join(directory, "slurp-vi-tab.sh")
    with open(script, "w") as handle:
        handle.write("echo hello\n")
    session = Session(binary, directory, command_directory, rows=20)
    try:
        session.wait_until(is_line(""))
        session.send(b"slurp -V slurp-vi-tab.sh\r")
        session.wait_until(has_text("emulating vi normal"))
        session.send(b"$")
        session.wait_until(has_text("line 1 of 1, column 10,"))
        session.send(b"\t")
        settle(session, 0.2)
        report.record("slurp-vi-normal-tab-does-nothing", session,
                      lambda screen: has_text("line 1 of 1, column 10,")(screen)
                      and has_row("echo hello")(screen)
                      and not has_text("selecting completions")(screen))
        session.send(b"A")
        session.wait_until(has_text("emulating vi insert"))
        session.send(b"\t")
        report.record("slurp-vi-insert-tab-inserts-a-tab", session,
                      lambda screen: has_text("line 1 of 1, column 12,")(screen)
                      and not has_text("selecting completions")(screen))
        session.send(b"\x1b[Z\x00")
        settle(session, 0.2)
        report.record("slurp-insert-shift-tab-and-ctrl-space-do-no-completion",
                      session,
                      lambda screen: not has_text("selecting completions")(screen)
                      and not has_text("synopsis")(screen))
        session.send(KITTY_ESCAPE)
        session.wait_until(has_text("emulating vi normal"))
        session.send(b":wq\r")
        report.record("slurp-vi-insert-tab-is-saved", session,
                      lambda screen: is_line("")(screen)
                      and read_slurped(script).startswith("echo hello\t"))
    finally:
        session.close()


def run_fatal_signal_checks(binary, directory, command_directory, report):
    for name, signal_number in (("abort", signal.SIGABRT),
                                ("segfault", signal.SIGSEGV)):
        session = Session(binary, directory, command_directory)
        try:
            if not session.wait_until(is_line("")):
                report.record("%s-startup-prompt" % name, session,
                              is_line(""))
                continue
            mark = len(session.raw)
            os.kill(session.pid, signal_number)
            report.record("%s-at-the-prompt-restores-the-terminal" % name,
                          session, is_restored_after_death(session, mark))
        finally:
            session.close()


def main():
    is_fuzzy_only = os.environ.get("KOSH_TEST_SLURP_FUZZY_ONLY") == "1"
    is_minibuffer_only = os.environ.get("KOSH_TEST_SLURP_MINIBUFFER_ONLY") == "1"
    is_filter_only = os.environ.get("KOSH_TEST_SLURP_FILTER_ONLY") == "1"
    if sys.platform != "linux" and not (is_fuzzy_only or is_minibuffer_only
                                        or (is_filter_only and sys.platform == "darwin")):
        print("editor kill and yank PTY probes: skipped (requires Linux)")
        return 0
    binary = os.environ.get("BIN")
    if not binary:
        print("BIN is required", file=sys.stderr)
        return 2
    binary = os.path.abspath(binary)

    directory = tempfile.mkdtemp(prefix="kosh-editor-keys-pty-")
    report = Report()
    try:
        command_directory = os.path.join(directory, "bin")
        os.makedirs(command_directory)
        if is_filter_only:
            run_slurp_filter_checks(binary, directory, command_directory, report)
            return 0 if report.is_ok else 1
        if is_fuzzy_only:
            run_slurp_fuzzy_checks(binary, directory, command_directory, report)
            return 0 if report.is_ok else 1
        if is_minibuffer_only:
            session = Session(binary, directory, command_directory)
            try:
                if session.wait_until(is_line("")):
                    run_slurp_minibuffer_checks(session, directory, report)
                    session.send(b"printf 'slurp-minibuffer-done\\n'; exit\r")
                report.record("slurp-minibuffer-session-exits", session,
                              has_row("slurp-minibuffer-done"))
            finally:
                session.close()
            return 0 if report.is_ok else 1
        write_script(os.path.join(command_directory, "fake-visual"),
                     "IFS= read -r line < \"$1\"\n"
                     "printf '%s EDITED\\n' \"$line\" > \"$1\"\n")
        write_script(os.path.join(command_directory, "stopping-visual"),
                     "printf '%s' \"$1\" > \"$HOME/edited-path\"\n"
                     "kill -STOP $$\n"
                     "IFS= read -r line < \"$1\"\n"
                     "printf '%s RESUMED\\n' \"$line\" > \"$1\"\n")
        write_script(os.path.join(command_directory, "control-visual"),
                     "printf ': a\\033]0;PWN\\007b\\n' > \"$1\"\n")
        write_script(os.path.join(command_directory, "tty-modes"),
                     "exec '%s' -a\n" % shutil.which("stty"))
        write_script(os.path.join(command_directory, "reading-visual"),
                     "while :; do kill -TTIN $$; done\n")
        write_script(os.path.join(command_directory, "restopping-visual"),
                     "while :; do kill -STOP $$; done\n")
        run_checks(binary, directory, command_directory, report)
        run_ctrl_x_mode_checks(binary, directory, command_directory, report)
        run_selection_checks(binary, directory, command_directory, report)
        run_slurp_checks(binary, directory, command_directory, report)
        run_slurp_filter_checks(binary, directory, command_directory, report)
        run_slurp_fuzzy_checks(binary, directory, command_directory, report)
        run_tall_slurp_checks(binary, directory, command_directory, report)
        run_long_slurp_checks(binary, directory, command_directory, report)
        run_vi_tab_checks(binary, directory, command_directory, report)
        run_fatal_signal_checks(binary, directory, command_directory, report)
    finally:
        shutil.rmtree(directory, ignore_errors=True)
    return 0 if report.is_ok else 1


if __name__ == "__main__":
    sys.exit(main())
