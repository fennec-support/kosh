#!/usr/bin/env python3
# This file is a part of the Koshka shell, (c) toiletbril, 2026
# See the top-level LICENSE file for the licensing information.

import os
import tempfile

from editor_ghost_menu_pty import Session, get_state, is_line
from editor_mouse_prompt_pty import MouseScreen, check, report_mouse


def candidate_row(screen, name):
    return next((i for i in range(screen.get_prompt_row() + 1, len(screen.rows))
                 if screen.get_lines()[i].strip() == name), None)


def selected(name):
    def matches(screen):
        row = candidate_row(screen, name)
        return row is not None and any(c[4] is not None for c in screen.rows[row])
    return matches


def point(session, name, button):
    screen = session.screen
    row = candidate_row(screen, name)
    assert row is not None, screen.get_lines()
    col = screen.get_lines()[row].index(name)
    report_mouse(session, row, col, button)
    if button == 0:
        report_mouse(session, row, col, release=True)


def probe(binary, home, rcfile, reply):
    session = Session(binary, home, os.defpath, columns=56, rcfile=rcfile)
    s = session.screen = MouseScreen(session.send, reply)
    try:
        check(session, 'prompt', is_line(''))
        assert not s.modes and not s.queries
        session.send(b'pointercmd \t')
        check(session, 'completion tracking', lambda s: selected('apple')(s) and
              {'1000', '1002', '1003', '1006'} <= s.modes and s.queries)
        # Tap the initial selection once, just like a Termux ACTION_UP. A
        # following wheel down/up must still navigate the same draft/menu.
        point(session, 'apple', 0)
        point(session, 'apple', 65)
        check(session, 'scroll down', selected('banana'))
        point(session, 'banana', 64)
        check(session, 'scroll up', selected('apple'))
        if reply:
            point(session, 'cherry', 35)
            check(session, 'hover', selected('cherry'))
            assert get_state(s)[0] == 'pointercmd'
            point(session, 'banana', 0)
            check(session, 'first tap', selected('banana'))
            assert get_state(s)[0] == 'pointercmd'
            point(session, 'banana', 0)
            check(session, 'second tap accepts like Tab',
                  lambda s: get_state(s) and get_state(s)[0] == 'pointercmd banana')
        else:
            # Coordinates are untrusted without CPR. Even repeated clicks
            # cannot change the draft; normal Tab acceptance remains live.
            point(session, 'cherry', 0)
            point(session, 'cherry', 0)
            session.send(b'\t')
            check(session, 'keyboard without CPR',
                  lambda s: get_state(s) and get_state(s)[0] == 'pointercmd apple')
        session.send(b'\x1b')
        check(session, 'menu dismissed', lambda s: not s.modes and not s.get_menu())
        assert not os.path.exists(os.path.join(home, 'executed'))
        if not reply:
            session.send(b'\x1b[3;4R')  # late answer from the dismissed menu
        session.send(b'Q')
        check(session, 'late CPR is not a key',
              lambda s: get_state(s) and get_state(s)[0].endswith('Q'))
    finally:
        session.close()


def main():
    binary = os.path.abspath(os.environ['BIN'])
    with tempfile.TemporaryDirectory() as home:
        rcfile = os.path.join(home, 'rc')
        with open(rcfile, 'w') as rc:
            rc.write("pointercmd() { echo ran > executed; }\n"
                     "complete -W 'apple banana cherry' pointercmd\n")
        for reply in (True, False):
            probe(binary, home, rcfile, reply)
    print('native completion wheel, hover, tap, and late CPR PASS')


if __name__ == '__main__':
    main()
