#!/bin/sh
SIDE=$1
shift
status=0
koshkit flock --transaction-held-lock "$@" || status=$?
if [ "$status" -ne 0 ]; then
  koshkit rm -f "$2" || exit 1
  if [ ! -e "$1" ] && [ ! -L "$1" ]; then
    printf "assimilate: Cannot install into %s: '%s' does not exist on the %s host\n" "$1" "$1" "$SIDE" >&2
    exit 3
  fi
fi
exit "$status"
