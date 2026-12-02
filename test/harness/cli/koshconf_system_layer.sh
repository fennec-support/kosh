unset KOSH_FLAGS KOSHCONF KOSH_DEBUG_SYSTEM_KOSHCONF
# These tests create system files under a private /etc. A privileged installer
# creates no user files. An unprivileged user's preset overrides the system
# defaults, but that user cannot modify the system files.
unshare -rm /bin/sh -ec '
  mount -t tmpfs -o mode=755 tmpfs /etc
  export HOME=/etc/home XDG_CONFIG_HOME=/etc/user
  "$1" -c "koshconf create bash"
  echo "== root creates only the system templates:"
  grep -Fx mood=bash /etc/kosh/kosh.conf
  head -1 /etc/kosh/rc.kosh
  [ ! -e "$XDG_CONFIG_HOME" ]
  "$1" -c "koshconf get mood"
  cp /etc/kosh/kosh.conf /etc/original
  echo "# custom" > /etc/kosh/rc.kosh
  "$1" -c "koshconf create --force sh"
  cmp /etc/original /etc/kosh/kosh.conf
  grep -Fx "# custom" /etc/kosh/rc.kosh
  # The installer must not follow a dangling file symlink or a parent symlink.
  rm /etc/kosh/rc.kosh
  ln -s /etc/victim /etc/kosh/rc.kosh
  "$1" -c "koshconf create --force sh"
  [ -L /etc/kosh/rc.kosh ]
  [ ! -e /etc/victim ]
  mv /etc/kosh /etc/kept
  mkdir /etc/other
  ln -s /etc/other /etc/kosh
  "$1" -c "koshconf create kosh" 2>/etc/warnings && exit 1
  grep -q "warning: .*Unable to create system template.*\/etc\/kosh\/kosh.conf.*: ." /etc/warnings
  grep -q "warning: .*Unable to create system template.*\/etc\/kosh\/rc.kosh.*: ." /etc/warnings
  [ ! -e /etc/other/kosh.conf ] && [ ! -e /etc/other/rc.kosh ]
' sh "$BIN" || exit 1

unshare --map-root-user --map-auto -m /bin/sh -c '
  mount -t tmpfs -o mode=755 tmpfs /etc || exit 1
  mkdir /etc/kosh
  printf "%s\n" editor.auto_close_brackets_and_quotes=on completion.on_tab=off \
    >/etc/kosh/kosh.conf
  mount -t tmpfs -o mode=777 tmpfs /mnt || exit 1
  exec setpriv --reuid=1000 --regid=1000 --clear-groups /bin/sh -c "
    export HOME=/mnt XDG_CONFIG_HOME=/mnt/user
    conf=/mnt/user/kosh/kosh.conf
    echo \"== the explicit user preset overrides system defaults:\"
    \"\$0\" -c \"koshconf create kosh\" 2>/mnt/warnings || exit 1
    grep -q \"warning: .*Unable to create system template.*\/etc\/kosh\/rc.kosh.*: .\" /mnt/warnings || exit 1
    [ ! -e /etc/kosh/rc.kosh ] || exit 1
    grep -Fx mood=kosh \"\$conf\"
    \"\$0\" -c \"koshconf get completion.on_tab\"
    echo \"== save --persist writes the settings that differ from the system file:\"
    \"\$0\" -c \"koshconf set completion.on_tab on
      koshconf set editor.auto_close_brackets_and_quotes on
      koshconf set editor.hints.show_command_synopsis off
      koshconf save --persist\" 2>/dev/null
    grep -v \"^#\" \"\$conf\" | grep .
    \"\$0\" -c \"koshconf get completion.on_tab
      koshconf get editor.auto_close_brackets_and_quotes\"
  " "$1"
' sh "$BIN" 2>&1

# The system rc.kosh beside kosh.conf passes the same checks and runs before
# the user rc.kosh. The shell runs as the second user, since the superuser
# skips the user rc.kosh.
do_rc_case() {
  rc_mode=$1
  echo "== system rc.kosh $rc_mode:"
  unshare --map-root-user --map-auto -m /bin/sh -c '
    mount -t tmpfs -o mode=755 tmpfs /etc || exit 1
    mkdir /etc/kosh
    echo "echo system rc" >/etc/kosh/rc.kosh
    chmod "$1" /etc/kosh/rc.kosh
    mount -t tmpfs -o mode=777 tmpfs /mnt || exit 1
    exec setpriv --reuid=1000 --regid=1000 --clear-groups /bin/sh -c "
      export HOME=/mnt XDG_CONFIG_HOME=/mnt/user
      mkdir -p /mnt/user/kosh/scripts
      echo \"echo user rc\" >/mnt/user/kosh/scripts/rc.kosh
      \"\$0\" -l -c \"echo command\"
    " "$2"
  ' sh "$rc_mode" "$BIN" 2>&1
}

do_rc_case 644
do_rc_case 666
