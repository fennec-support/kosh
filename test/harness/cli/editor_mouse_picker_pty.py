#!/usr/bin/env python3
#
#    This file is a part of the Koshka shell, (c) toiletbril, 2026
#    See the top-level LICENSE file for the licensing information.
#
# BIN=/path/to/kosh python3 test/harness/cli/editor_mouse_picker_pty.py

import os
import shlex
import tempfile

from editor_ghost_menu_pty import DOWN, Session, is_line
from editor_kill_yank_pty import ALT_X, CTRL_X_CTRL_F, has_minibuffer, has_picker_row
from editor_mouse_prompt_pty import MouseScreen, check, report_mouse


def selected(path):
    return lambda screen: has_picker_row(screen, path, True, is_shell=True,
                                         query='./row-')


def point_at(session, path, button, tap=False):
    screen = session.screen
    lines = screen.get_lines()
    row = next(i for i in range(screen.row + 1, len(lines))
               if lines[i].strip() == path)
    column = lines[row].index(path)
    report_mouse(session, row, column, button)
    if tap:
        report_mouse(session, row, column, button, release=True)


def probe(binary, directory, rcfile, paths, nested):
    session = Session(binary, directory, os.defpath, rcfile=rcfile)
    screen = session.screen = MouseScreen(session.send, True)
    try:
        check(session, 'idle prompt', is_line(''))
        assert not screen.modes
        if not nested:
            session.send(ALT_X)
            check(session, 'ordinary minibuffer', has_minibuffer('pressed M-x'))
            assert not screen.modes and not screen.queries
            session.send(b'\x03')
            check(session, 'minibuffer closed', lambda s: is_line('')(s)
                  and not has_minibuffer('pressed M-x')(s))
        if nested:
            session.send(b'pointercmd \t')
            menu = lambda s: s.get_menu() is not None and '1003' in s.modes
            check(session, 'native completion menu', menu)
            session.send(CTRL_X_CTRL_F + b'row-')
            check(session, 'picker opened from completion', selected(paths[0]))
            session.send(b'\x1b')
            check(session, 'cancel resumes completion and tracking', menu)
            command = 'pointercmd '
        else:
            command = 'echo '
            session.send(command.encode())

        session.send(CTRL_X_CTRL_F + b'row-')
        check(session, 'picker geometry', lambda s: s.queries and
              {'1003', '1006'} <= s.modes and selected(paths[0])(s))
        mark = len(session.raw)
        # The initial selection is not armed. One tap, including its release,
        # must leave the picker open so a hover can move its highlight.
        point_at(session, paths[0], 0, tap=True)
        point_at(session, paths[1], 35)
        check(session, 'hover highlights without accepting', selected(paths[1]))
        point_at(session, paths[1], 65)
        check(session, 'wheel moves highlight', lambda s: not selected(paths[1])(s)
              and any(selected(path)(s) for path in paths[2:16]))

        # Scroll beyond the first sixteen entries; a click is relative to the
        # visible window, not the beginning of the search results.
        wheel_index = next(i for i in range(2, 16) if selected(paths[i])(screen))
        session.send(DOWN * (17 - wheel_index))
        check(session, 'picker scrolls to the next window', selected(paths[17]))
        point_at(session, paths[16], 0, tap=True)
        check(session, 'first tap highlights scrolled row', selected(paths[16]))
        point_at(session, paths[16], 0, tap=True)
        draft = command + shlex.quote(paths[16])
        check(session, 'second tap inserts quoted path and restores prompt',
              lambda s: is_line(draft)(s) and not s.modes)
        assert b'\x1b]133;C' not in session.raw[mark:], 'picker submitted draft'
    finally:
        session.close()


def main():
    binary = os.path.abspath(os.environ['BIN'])
    paths = ['./row-%02d file' % i for i in range(32)]
    with tempfile.TemporaryDirectory() as directory:
        for path in paths:
            open(os.path.join(directory, path), 'w').close()
        rcfile = os.path.join(directory, 'rc')
        with open(rcfile, 'w') as rc:
            rc.write("complete -W 'alpha beta' pointercmd\n")
        for nested in (False, True):
            probe(binary, directory, rcfile, paths, nested)
    print('shell picker hover, wheel, tap, and nested menu return PASS')


if __name__ == '__main__':
    main()
