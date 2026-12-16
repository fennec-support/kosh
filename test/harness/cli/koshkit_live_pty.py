#!/usr/bin/env python3
"""Bounded PTY and redirected probes for EvilIO, EvilNet, and EvilPS."""

import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unicodedata


FRAME_MARKER = b"  LIVE"
LINE_ERASE = b"\x1b[K"
SYNC_START = b"\x1b[?2026h"
SYNC_END = b"\x1b[?2026l"


def run_pty(binary, command, keys=()):
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(binary, [binary, "-Q", "-c", command])

    def resize(columns, rows):
        fcntl.ioctl(fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))

    resize(100, 30)
    output = bytearray()
    resized = False
    key_index = 0
    key_frame_count = 0
    key_marker = FRAME_MARKER
    key_marker_count = 0
    deadline = time.monotonic() + 12.0
    while time.monotonic() < deadline:
        ready, _, _ = select.select([fd], [], [], 0.05)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        output.extend(chunk)
        frame_count = output.count(SYNC_END)
        if not resized and frame_count > 0:
            resize(45, 10)
            resized = True
            key_frame_count = frame_count
            key_marker_count = output.count(FRAME_MARKER)
        if resized and not keys and frame_count > key_frame_count:
            break
        has_key_taken_effect = (
            frame_count > key_frame_count + 2
            if key_marker is None
            else bytes(output).count(key_marker) > key_marker_count)
        if (resized and key_index < len(keys) and has_key_taken_effect):
            os.write(fd, keys[key_index][0])
            key_marker = keys[key_index][1]
            key_marker_count = (0 if key_marker is None
                                else bytes(output).count(key_marker))
            key_index += 1
            key_frame_count = frame_count
            deadline = time.monotonic() + 12.0
        elif (resized and keys and keys[-1][0] != b"q"
              and key_index == len(keys) and has_key_taken_effect):
            break

    if resized:
        os.kill(pid, signal.SIGINT)
    else:
        os.kill(pid, signal.SIGKILL)
    drain_deadline = time.monotonic() + 12.0
    while time.monotonic() < drain_deadline:
        ready, _, _ = select.select([fd], [], [], 0.05)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        output.extend(chunk)
    else:
        os.kill(pid, signal.SIGKILL)

    _, status = os.waitpid(pid, 0)
    os.close(fd)
    # Each frame row starts with an erase to the end of the line.
    updates = bytes(output).replace(LINE_ERASE, b"").split(SYNC_START)[1:]
    frame_parts = [update.split(SYNC_END, 1)[0].split(FRAME_MARKER, 1)[1]
                   for update in updates if SYNC_END in update and FRAME_MARKER in update]
    narrow_detailed_rows = [
        row.decode("utf-8", errors="replace")
        for part in frame_parts[1:]
        for row in part.split(b"\r\n") if b"  PID " in row
    ]
    blank_counts = [part.count(b"\r\n\r\n") for part in frame_parts]
    tree_frames = [tree_rows(part) for part in frame_parts if tree_rows(part)]
    small_frames = [rows for rows in tree_frames if len(rows) <= 10]
    body_first_rows = [body_rows(part)[0] for part in frame_parts
                       if body_rows(part)]
    return {
        "status": os.waitstatus_to_exitcode(status),
        "resized": resized,
        "body_first_row_changed": len(body_first_rows) > 1
        and body_first_rows[0] != body_first_rows[-1],
        "has_scroll_room": bool(frame_parts)
        and len(body_rows(frame_parts[0])) > 12,
        "frames": bytes(output).count(FRAME_MARKER),
        "controls": FRAME_MARKER in output,
        "hints": b"q quit" in output,
        "ansi": b"\x1b[" in output,
        "alternate_enter": b"\x1b[?1049h" in output,
        "alternate_leave": b"\x1b[?1049l" in output,
        "cursor_hide": b"\x1b[?25l" in output,
        "cursor_show": b"\x1b[?25h" in output,
        "synchronized_frames": output.count(SYNC_START)
        == output.count(SYNC_END) == output.count(FRAME_MARKER)
        and b"\x1b[2J" not in output,
        "blank_separator": bool(frame_parts) and all(
            count == 1 for count in blank_counts
        ),
        "sort_cycle": all(marker in output for marker in (
            b"SORT tree", b"SORT name", b"SORT pid", b"SORT cpu",
            b"SORT memory")),
        "search_applied": b"SEARCH /999999999\r\n\x1b[J" in output,
        "search_cleared": bool(frame_parts) and bool(tree_rows(frame_parts[-1])),
        "detailed_rows_fit": bool(narrow_detailed_rows) and all(
            sum(2 if unicodedata.east_asian_width(char) in "WF" else 1
                for char in row if unicodedata.category(char) not in ("Mn", "Me", "Cf")) <= 45
            for row in narrow_detailed_rows
        ),
        "debug_trap": b"Encountered a debug trap" in output,
        "scroll_room": bool(tree_frames) and bool(small_frames)
        and len(tree_frames[0]) > len(small_frames[0])
        and tree_frames[0][:len(small_frames[0])]
        != tree_frames[0][1:len(small_frames[0]) + 1],
        "scroll_moved": len(small_frames) > 1
        and small_frames[0] != small_frames[-1],
        "steady_rows": len({len(rows) for rows in small_frames}) == 1,
        "tree_row_counts": [len(rows) for rows in tree_frames],
        "small_first_rows": [rows[0] for rows in small_frames if rows],
    }


def tree_rows(part):
    """The process rows of an evilps tree frame, after its SORT tree line."""
    marker = b"SORT tree\r\n"
    start = part.find(marker)
    if start < 0:
        return []
    body = part[start + len(marker):].split(b"\r\n\r\n")[0]
    return [row for row in body.split(b"\r\n") if row.strip()]


def body_rows(part):
    """The rows after the header blank line of a frame."""
    pieces = part.split(b"\r\n\r\n", 1)
    if len(pieces) < 2:
        return []
    return [row for row in pieces[1].split(b"\r\n") if row.strip()]


def run_redirected(binary, command):
    with tempfile.TemporaryFile() as output:
        process = subprocess.Popen([binary, "-Q", "-c", command],
                                   stdout=output, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 10.0
        fd = output.fileno()
        try:
            while time.monotonic() < deadline and process.poll() is None:
                if os.pread(fd, os.fstat(fd).st_size, 0).count(FRAME_MARKER) >= 2:
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError("fewer than two redirected frames: " + command)
            process.send_signal(signal.SIGINT)
            status = process.wait(timeout=3.0)
        finally:
            process.kill()
            process.wait()
        output.seek(0)
        data = output.read()
    return {
        "status": status,
        "ansi": b"\x1b[" in data,
        "controls": FRAME_MARKER in data,
        "hints": b"q quit" in data,
        "plain_header": b"\x1b" not in data.split(b"\n", 1)[0],
    }


def run_pager_pty(binary, command, steps):
    """Sends each key after the previous marker text appears on the PTY."""
    pid, fd = pty.fork()
    if pid == 0:
        fcntl.ioctl(1, termios.TIOCSWINSZ, struct.pack("HHHH", 8, 40, 0, 0))
        os.execv(binary, [binary, "-Q", "-c", command])
    output = bytearray()
    reached = []
    marker_start = 0
    step_index = 0
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline and step_index < len(steps):
        marker, key = steps[step_index]
        found = output.find(marker, marker_start)
        if found >= 0:
            reached.append(marker.decode())
            marker_start = found + len(marker)
            if key is not None:
                os.write(fd, key)
            step_index += 1
            continue
        ready, _, _ = select.select([fd], [], [], 0.05)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        output.extend(chunk)

    if step_index < len(steps):
        os.kill(pid, signal.SIGKILL)
    _, status = os.waitpid(pid, 0)
    os.close(fd)
    return {"status": os.waitstatus_to_exitcode(status), "reached": reached,
            "inverse_off": b"\x1b[7m" in output and b"\x1b[27m" in output,
            "header_styles": all(style in output for style in (
                b"\x1b[0;48;5;236;38;5;252m", b"\x1b[1;38;5;81m",
                b"\x1b[1;38;5;114m", b"\x1b[22;38;5;252m",
                b"\x1b[22;38;5;245m", b"\x1b[1;38;5;255m"))}


def check(name, result, requirements):
    failed = [key for key, expected in requirements.items()
              if result.get(key) != expected]
    if failed:
        print("%s FAIL %s result=%r" % (name, ",".join(failed), result))
        return False
    print("%s PASS" % name)
    return True


def main():
    if sys.platform != "linux":
        print("live PTY probes: skipped (requires Linux)")
        return 0
    binary = os.environ.get("BIN")
    if not binary:
        print("BIN is required", file=sys.stderr)
        return 2

    ok = True
    for name, command, keys in (
        ("evilio-pty", "koshkit --color never evilio --ps --live=0.05 "
         "--cumulative=0.1", ()),
        ("evilnet-pty", "koshkit --color never evilnet --traffic --live=0.05 "
         "--cumulative=0.1", ()),
        ("evilss-pty", "koshkit --color never evilss --live=0.05", ()),
        ("evilps-pty", "koshkit --color never evilps -a --live=0.05 "
         "--cumulative=0.1 -1",
         ((b"s", b"SORT name"), (b"s", b"SORT pid"), (b"s", b"SORT cpu"),
          (b"s", b"SORT memory"), (b"s", b"SORT tree\r\n"),
          (b"/999999999", b"SEARCH /999999999\r\n"),
          (b"\r", b"SEARCH /999999999\r\n\x1b[J"),
          (b"\x1b", b"SORT tree\r\n\x1b[K"))),
    ):
        result = run_pty(binary, command, keys)
        requirements = {"status": 130, "resized": True,
                        "controls": True, "hints": True,
                        "alternate_enter": True,
                        "alternate_leave": True,
                        "cursor_hide": True,
                        "cursor_show": True,
                        "synchronized_frames": True,
                        "blank_separator": True}
        if keys:
            requirements["sort_cycle"] = True
            requirements["search_applied"] = True
            requirements["search_cleared"] = True
            requirements["detailed_rows_fit"] = True
        ok &= check(name, result, requirements)
        if result["frames"] < 2:
            print("%s FAIL fewer than two live frames" % name)
            ok = False

    for name, command in (
        ("evilio-quit", "koshkit --color never evilio --ps --live=0.05 "
         "--cumulative=0.1"),
        ("evilnet-quit", "koshkit --color never evilnet --traffic "
         "--live=0.05 --cumulative=0.1"),
        ("evilss-quit", "koshkit --color never evilss --live=0.05"),
        ("evilps-quit", "koshkit --color never evilps --cpu --live=0.05 "
         "--cumulative=0.1 -1"),
    ):
        result = run_pty(binary, command, ((b"q", None),))
        ok &= check(name, result, {"status": 0, "resized": True,
                                   "alternate_enter": True,
                                   "alternate_leave": True,
                                   "cursor_hide": True,
                                   "cursor_show": True})

    result = run_pty(binary,
                     "koshkit --color never evilps --show-pids --live=0.5",
                     ((b"j", None), (b"j", None)))
    scroll_requirements = {"status": 130, "debug_trap": False}
    if result["scroll_room"]:
        scroll_requirements["scroll_moved"] = True
        scroll_requirements["steady_rows"] = True
    ok &= check("evilps-scroll", result, scroll_requirements)

    wheel_down = b"\x1b[<65;5;5M"
    result = run_pty(binary,
                     "koshkit --color never evilps --show-pids --live=0.5",
                     ((wheel_down, None), (wheel_down, None)))
    wheel_requirements = {"status": 130, "debug_trap": False}
    if result["scroll_room"]:
        wheel_requirements["scroll_moved"] = True
        wheel_requirements["steady_rows"] = True
    ok &= check("evilps-wheel", result, wheel_requirements)

    for name, command in (
        ("evilio-scroll", "koshkit --color never evilio --ps --live=0.5"),
        ("evilss-scroll", "koshkit --color never evilss --all --live=0.5"),
    ):
        result = run_pty(binary, command, ((b"j", None), (wheel_down, None)))
        scroll_requirements = {"status": 130, "debug_trap": False}
        if result["has_scroll_room"]:
            scroll_requirements["body_first_row_changed"] = True
        ok &= check(name, result, scroll_requirements)

    for name, command in (
        ("evilss-redirected", "koshkit --color never evilss --live=0.05"),
        ("evilio-redirected", "koshkit --color never evilio --ps --live=0.05 "
         "--cumulative=0.1"),
        ("evilnet-redirected", "koshkit --color never evilnet --traffic "
         "--live=0.05 --cumulative=0.1"),
        ("evilps-redirected", "koshkit --color never evilps --cpu --live=0.05 "
         "--cumulative=0.1 -1"),
    ):
        result = run_redirected(binary, command)
        ok &= check(name, result, {"status": 130, "ansi": False,
                                   "controls": True, "hints": False})

    result = run_redirected(binary, "koshkit --color always evilnet --traffic "
                            "--live=0.05 --cumulative=0.1")
    ok &= check("evilnet-forced-color-redirected", result,
                {"status": 130, "plain_header": True, "hints": False})

    result = run_pager_pty(binary, "koshkit --color always evilss --live=0.05; "
                           "echo after=$?", ((b"\x1b[1;38;5;114mLIVE", b"q"),
                                            (b"after=0", None)))
    ok &= check("live-header-style-bytes", result,
                {"status": 0, "header_styles": True})

    steps = ((b"\x1b[1;38;5;255m/\x1b[22;38;5;245m find", None),
             (b"\x1b[1;36mSORT", b"/"),
             (b"\x1b[1;33mSEARCH", b"\rq"), (b"after=0", None))
    result = run_pager_pty(binary, "koshkit --color always evilps --live=5; "
                           "echo after=$?", steps)
    ok &= check("evilps-narrow-styled-help", result,
                {"status": 0, "reached": [marker.decode() for marker, _ in steps]})

    # The PTY has 7 content rows above the status line.
    less_steps = ((b"lines 1-7", b" "), (b"lines 8-14", b"b"),
                  (b"lines 1-7", b"G"), (b"lines 24-30/30", b"/25\r"),
                  (b"lines 25-30/30", b"g"), (b"lines 1-7/30", b"q"),
                  (b"after=0", None))
    result = run_pager_pty(binary, "koshkit seq 1 30 | koshkit less; "
                           "echo after=$?", less_steps)
    ok &= check("less-keys", result, {
        "status": 0, "reached": [marker.decode() for marker, _ in less_steps]})
    ok &= check("pager-inverse-off-bytes", result, {"inverse_off": True})

    more_steps = ((b"--More--", b"\r"), (b"8\r\n", b" "),
                  (b"15\r\n", b"b"), (b"8\r\n", b"q"), (b"after=0", None))
    result = run_pager_pty(binary, "koshkit seq 1 30 | koshkit more; "
                           "echo after=$?", more_steps)
    ok &= check("more-keys", result, {
        "status": 0, "reached": [marker.decode() for marker, _ in more_steps]})

    for name, key in (("down", b"\x1b[B"), ("page-down", b"\x1b[6~"),
                      ("half-page", b"d"), ("ctrl-d", b"\x04")):
        steps = ((b"(END)", key), (b"after=0", None))
        result = run_pager_pty(binary, "echo one | koshkit more; echo after=$?", steps)
        ok &= check("more-eof-" + name, result,
                    {"status": 0, "reached": ["(END)", "after=0"]})

    interrupt_steps = ((b"lines 1-7", b"\x03"), (b"after=130", None))
    result = run_pager_pty(binary, "koshkit seq 1 30 | koshkit less; "
                           "echo after=$?", interrupt_steps)
    ok &= check("less-interrupt", result, {
        "status": 0,
        "reached": [marker.decode() for marker, _ in interrupt_steps]})
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
