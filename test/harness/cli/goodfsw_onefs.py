#!/usr/bin/env python3

import os
import select
import shutil
import signal
import subprocess
import tempfile
import time


root = tempfile.mkdtemp(prefix="goodfsw-onefs-")
mountpoint = os.path.join(root, "mount")
os.mkdir(mountpoint)
mounted = subprocess.run(
    ["mount", "-t", "tmpfs", "-o", "size=1m", "goodfsw-test", mountpoint],
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
).returncode == 0
if not mounted:
    shutil.rmtree(root, ignore_errors=True)
    print("skipped")
    raise SystemExit(0)


def run_watch(one_file_system):
    flags = ["-r", "-m", "-l", "0.05"]
    if one_file_system:
        flags.append("-x")
    source = 'koshkit goodfsw ' + ' '.join(flags) + ' "$1"'
    process = subprocess.Popen(
        [os.environ["BIN"], "-c", source, "goodfsw", root],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    output = bytearray()

    def saw_event(path):
        suffix = b" " + os.fsencode(path)
        return any(line.endswith(suffix) for line in output.split(b"\n")[:-1])

    def await_event(path):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            # Keep changing the size so even a slow-starting watcher can see it.
            with open(path, "ab") as handle:
                handle.write(b"x")
            if select.select([process.stdout], [], [], 0.1)[0]:
                chunk = os.read(process.stdout.fileno(), 65536)
                if not chunk:
                    raise RuntimeError(f"watcher exited early: {process.wait()}")
                output.extend(chunk)
                if saw_event(path):
                    return
        raise RuntimeError(f"no watcher event for {path}")

    mounted_file = os.path.join(mountpoint, "mounted-file")
    try:
        await_event(os.path.join(root, "local-ready"))
        with open(mounted_file, "wb"):
            pass
        # Wait for a local event to confirm a scan after mounted_file was created.
        await_event(os.path.join(root, "local-barrier"))
        if not one_file_system and not saw_event(mounted_file):
            await_event(mounted_file)
        process.send_signal(signal.SIGINT)
        tail, _ = process.communicate(timeout=5)
        output.extend(tail)
        if process.returncode != 130:
            raise RuntimeError(f"unexpected watcher status: {process.returncode}")
        return saw_event(mounted_file)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


try:
    crossed = run_watch(True)
    os.unlink(os.path.join(mountpoint, "mounted-file"))
    traversed = run_watch(False)
    print(("crossed" if crossed else "isolated") + "/" +
          ("traversed" if traversed else "hidden"))
finally:
    is_unmounted = subprocess.run(
        ["umount", mountpoint], stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL).returncode == 0
    if is_unmounted:
        shutil.rmtree(root, ignore_errors=True)
