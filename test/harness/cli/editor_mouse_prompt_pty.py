#!/usr/bin/env python3
#
#    This file is a part of the Koshka shell, (c) toiletbril, 2026
#    See the top-level LICENSE file for the licensing information.
#
# BIN=/path/to/kosh python3 test/harness/cli/editor_mouse_prompt_pty.py

import os
import tempfile
import termios

from editor_ghost_menu_pty import ROWS, Screen, Session, did_exit_cleanly


class MouseScreen(Screen):
    def __init__(self, send, reply):
        super().__init__(ROWS)
        self.send = send
        self.reply = reply
        self.queries = 0
        self.modes = set()

    def apply_csi(self, params, final):
        if final == 'n' and params == '6':
            self.queries += 1
            if self.reply:
                self.send(('\x1b[%d;%dR' % (self.row - self.get_top_row() + 1,
                                             self.column + 1)).encode())
        elif params.startswith('?') and final in ('h', 'l'):
            for mode in params[1:].split(';'):
                if mode in ('1000', '1002', '1003', '1006'):
                    if final == 'h':
                        self.modes.add(mode)
                    else:
                        self.modes.discard(mode)
        super().apply_csi(params, final)


def check(session, name, predicate):
    if not session.wait_until(predicate):
        raise AssertionError('%s: %r; modes=%s, queries=%d' % (
            name, session.screen.get_lines()[-6:], session.screen.modes,
            session.screen.queries))


def report_mouse(session, row, column, button=0, release=False):
    # Screen cells count from zero, including the emulator's scrollback.
    session.send(('\x1b[<%d;%d;%d%s' % (button, column + 1,
                 row - session.screen.get_top_row() + 1,
                 'm' if release else 'M')).encode())


def click_word(session, word, button=0):
    lines = session.screen.get_lines()
    row = next(r for r in range(len(lines) - 1, -1, -1) if word in lines[r])
    report_mouse(session, row, lines[row].index(word), button)


def has_line(text):
    return lambda screen: (screen.row < len(screen.rows)
                           and screen.get_lines()[screen.row] == text)


def probe(binary, home, rcfile, reply):
    session = Session(binary, home, os.defpath, columns=36, rcfile=rcfile)
    session.screen = MouseScreen(session.send, reply)
    screen = session.screen
    try:
        check(session, 'default prompt', has_line('P>'))
        assert not screen.modes and not screen.queries, 'default stole mouse'
        session.send(b'koshconf set editor.capture_mouse on\r')
        check(session, 'opt-in', lambda s: '1002' in s.modes and s.queries > 0)
        session.send(b'echo alpha beta')
        check(session, 'typed', has_line('P> echo alpha beta'))
        click_word(session, 'beta')
        session.send(b'X')
        if not reply:
            check(session, 'unanswered CPR must ignore click, not eat next key',
                  has_line('P> echo alpha betaX'))
        else:
            check(session, 'click places caret', has_line('P> echo alpha Xbeta'))
            click_word(session, 'alpha')
            click_word(session, ' Xbeta', button=32)
            row = screen.row
            report_mouse(session, row, screen.get_lines()[row].index(' Xbeta'),
                         release=True)
            session.send(b'Y')
            check(session, 'drag opens a replaceable emacs region',
                  has_line('P> echo Y Xbeta'))

            # Reports below the input, including a parked wheel, cannot move it.
            report_mouse(session, screen.row + 1, 0)
            report_mouse(session, screen.row, 0, button=65)
            session.send(b'Z')
            check(session, 'non-input row and wheel ignored',
                  has_line('P> echo YZ Xbeta'))
            session.send(b'\x03')
            check(session, 'fresh prompt', has_line('P>'))
            session.send(b'echo ' + b'a' * 32 + b'BCDEFG')
            check(session, 'wrapped text', lambda s: s.get_lines()[s.row].endswith('BCDEFG'))
            click_word(session, 'CDEFG')
            session.send(b'z')
            check(session, 'wrapped caret', lambda s: 'BzCDEFG' in s.get_lines()[s.row])
            click_word(session, 'echo')
            session.send(b'X')
            check(session, 'first visual row above wrapped caret',
                  lambda s: s.get_lines()[s.row].startswith('P> Xecho'))

            session.send(b'\x03')
            check(session, 'fresh prompt before vi mode', has_line('P>'))
            previous_row = screen.row
            session.send(b'koshconf set editor.base_mode vi\r')
            check(session, 'next vi prompt',
                  lambda s: s.row > previous_row and has_line('P>')(s))
            session.send(b'echo abcdef')
            check(session, 'vi insert text', has_line('P> echo abcdef'))
            click_word(session, 'bcdef')
            click_word(session, 'def', button=32)
            session.send(b'd')
            check(session, 'vi visual deletion includes both endpoints',
                  has_line('P> echo aef'))

        session.send(b'\x03')
        check(session, 'cancel before handoff', has_line('P>'))
        session.send(b"/bin/sh -c 'echo child-ready; read x; echo got:$x'\r")
        check(session, 'foreground child', lambda s: 'child-ready' in s.get_lines())
        assert not screen.modes, 'child inherited prompt tracking'
        assert termios.tcgetattr(session.fd)[3] & termios.ICANON, 'child inherited raw mode'
        session.send(b'handed-off\n')
        check(session, 'prompt regained tracking',
              lambda s: 'got:handed-off' in s.get_lines() and
              '1002' in s.modes and has_line('P>')(s))
        session.send(b'koshconf set editor.capture_mouse off\r')
        check(session, 'opt-out prompt', lambda s: not s.modes and has_line('P>')(s))
        session.send(b'exit\r')
        assert did_exit_cleanly(session) and not screen.modes
    finally:
        session.close()


def main():
    binary = os.path.abspath(os.environ['BIN'])
    with tempfile.TemporaryDirectory() as home:
        rcfile = os.path.join(home, 'rc')
        with open(rcfile, 'w') as rc:
            rc.write("PS1='P> '; RPS1=''; koshconf set completion.menu_style plain\n"
                     'koshconf set editor.highlight_syntax_and_show_ghost_text off\n'
                     'koshconf set editor.hints.show_command_synopsis off\n'
                     'koshconf set editor.hints.show_live_diagnostics off\n')
        for reply in (True, False):
            probe(binary, home, rcfile, reply)
    print('prompt mouse editing, missing CPR, and child handoff PASS')


if __name__ == '__main__':
    main()
