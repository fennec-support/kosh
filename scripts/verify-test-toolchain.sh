#!/bin/sh

#
#    This file is a part of the Koshka shell, (c) toiletbril, 2026
#    See the top-level LICENSE file for the licensing information.
#
# Linux and macOS CI use this script to check their common POSIX test tools.

set -eu

for tool in make clang++ python3 perl script expect mkfifo strings; do
    command -v "$tool"
done
test -x /bin/stty
"${BASHP:-bash}" --version
"${DASH:-dash}" -c 'echo dash available'
make --version
clang++ --version
python3 --version
