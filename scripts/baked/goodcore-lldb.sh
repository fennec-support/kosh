#!/bin/sh
CDPATH='' cd -P -- "$(dirname -- "$0")" || exit 1
ROOT=$PWD
EXECUTABLE=$1
shift
exec lldb -O 'platform select host --sysroot ./root' \
  --core "$ROOT/dump/core" "$ROOT/root/$EXECUTABLE" "$@"
