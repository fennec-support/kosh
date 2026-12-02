#!/bin/bash
# If a trap action ends with an external command, the shell still runs the
# command after the kill that triggered the trap.

trap '/bin/echo in-usr1-action' USR1
kill -USR1 $$
echo after-usr1
