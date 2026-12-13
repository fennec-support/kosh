#!/bin/sh

# Koshka shell installer.
#
# Copyright 2026 toiletbril
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are met:
#
# 1. Redistributions of source code must retain the above copyright notice,
# this list of conditions and the following disclaimer.
#
# 2. Redistributions in binary form must reproduce the above copyright notice,
# this list of conditions and the following disclaimer in the documentation
# and/or other materials provided with the distribution.
#
# 3. Neither the name of the copyright holder nor the names of its contributors
# may be used to endorse or promote products derived from this software without
# specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
# ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
# LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
# CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
# SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
# INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
# CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
# ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
# POSSIBILITY OF SUCH DAMAGE.

# Run:
#     curl -fsSL "https://fennec.support/kosh/install" | sh

{
  set -eu
  RELEASES=https://github.com/fennec-support/kosh/releases
  BIN_DIR=${KOSH_INSTALL_PATH:-}
  IS_DRY_RUN=${KOSH_INSTALL_DRY_RUN:+1}
  IS_FORCE=${KOSH_INSTALL_FORCE:+1}
  IS_YES=
  IS_UNINSTALL=
  LINK_MOODS=
  IS_COLOR=
  IS_ERROR_COLOR=

  if [ -z "${NO_COLOR:-}" ]
  then
    if [ -t 1 ]
    then
      IS_COLOR=1
    fi

    if [ -t 2 ]
    then
      IS_ERROR_COLOR=1
    fi
  fi

  paint ()
  {
    if [ -n "$1" ]
    then
      printf '\033[%sm%s\033[0m' "$2" "$3"
    else
      printf '%s' "$3"
    fi
  }

  mark ()
  {
    printf '%s ' "$(paint "$1" '1;95' ':3c') "
  }

  label ()
  {
    printf '%s%s%s' "$(mark "$IS_COLOR")" "$(paint "$IS_COLOR" 1 "$1")" \
      "${2:+ $2}"
  }

  say ()
  {
    label "$@"
    printf '\n'
  }

  step ()
  {
    label "$@"
    printf ' '
  }

  line ()
  {
    printf '%s%s\n' "$(mark "$IS_COLOR")" "$1"
  }

  fail ()
  {
    printf 'kosh installer: %s %s.\n' \
      "$(paint "$IS_ERROR_COLOR" '1;91' error:)" "$1" >&2
    exit 1
  }

  ask ()
  {
    if [ -n "$IS_YES" ]; then return 0; fi
    # shellcheck disable=SC2217
    if ! true 2>/dev/null </dev/tty
    then
      return 0
    fi

    printf '%s%s [y/n] ' "$(mark "$IS_ERROR_COLOR")" "$1" >&2
    case $(head -n 1 </dev/tty || :) in
      [Nn]*)
        return 1
      ;;
      *)
        return 0
      ;;
    esac
  }

  # Removal is confirmed only by an explicit yes, and without a terminal it
  # needs --yes.
  ask_strict ()
  {
    if [ -n "$IS_YES" ]; then return 0; fi
    # shellcheck disable=SC2217
    if ! true 2>/dev/null </dev/tty
    then
      return 1
    fi

    printf '%s%s [y/N] ' "$(mark "$IS_ERROR_COLOR")" "$1" >&2
    case $(head -n 1 </dev/tty || :) in
      [Yy] | [Yy][Ee][Ss])
        return 0
      ;;
      *)
        return 1
      ;;
    esac
  }

  fetch ()
  {
    curl --proto '=https' --tlsv1.2 --retry 3 -fsSL "$@"
  }

  progress ()
  {
    if [ -f "$1" ] && [ "$2" -gt 0 ]
    then
      set -- "$(($(wc -c <"$1") * 100 / $2))"
    else
      set -- 0
    fi

    if [ "$1" -gt 99 ]
    then
      set -- 99
    fi

    printf '%3d%%\b\b\b\b' "$1"
  }

  content_length ()
  {
    fetch -I "$1" | tr -d '\r' | sed -n 's/^[Cc]ontent-[Ll]ength: *//p' |
    tail -n 1
  }

  installed_kosh ()
  {
    if [ -x "$BIN_DIR/kosh$EXT" ]
    then
      printf '%s' "$BIN_DIR/kosh$EXT"
    fi
  }

  elevator_for ()
  {
    DIR=$1

    while [ ! -d "$DIR" ]
    do
      DIR=${DIR%/*}
      DIR=${DIR:-/}
    done

    if [ -w "$DIR" ]
    then
      return 0
    fi

    for ELEVATOR in sudo doas
    do
      if command -v "$ELEVATOR" >/dev/null
      then
        printf '%s' "$ELEVATOR"
        return 0
      fi
    done

    if [ -n "$IS_DRY_RUN" ]
    then
      printf '%s' 'elevated privileges'
      return 0
    fi

    fail "cannot write to $1, and neither sudo nor doas is installed. Rerun as its owner or pass --install-path"
  }

  greet_elevator ()
  {
    if [ -n "$1" ]
    then
      line "Writing to $2 needs $1, which may ask for your password."
    fi
  }

  add_link_moods ()
  {
    [ -n "$1" ] || fail "--link-mood needs bash, dash, sh, or kosh"
    case $1 in
      ,* | *, | *,,*)
        fail "--link-mood needs bash, dash, sh, or kosh, not '$1'"
      ;;
      *)
      ;;
    esac

    REMAINING=$1

    while [ -n "$REMAINING" ]
    do
      MOOD=${REMAINING%%,*}

      case $REMAINING in
        *,*)
          REMAINING=${REMAINING#*,}
        ;;
        *)
          REMAINING=
        ;;
      esac

      case $MOOD in
        bash | dash | sh)
          LINK_MOODS="$LINK_MOODS $MOOD"
        ;;
        kosh)
        ;;
        *)
          fail "--link-mood needs bash, dash, sh, or kosh, not '$MOOD'"
        ;;
      esac
    done
  }

  is_free_for_link ()
  {
    if [ ! -e "$1" ] && [ ! -L "$1" ]
    then
      return 0
    fi

    [ -L "$1" ] || return 1
    case $(readlink "$1" || :) in
      kosh | "$BIN_DIR/kosh")
        return 0
      ;;
    esac

    return 1
  }

  installed_version ()
  {
    "$1" --version 2>/dev/null | sed -n '1s/^Koshka Shell //p'
  }

  is_at_least ()
  {
    awk -v HAVE="$1" -v WANT="$2" 'BEGIN {
      split(HAVE, H, /[^0-9]+/)
      split(WANT, W, /[^0-9]+/)
      for (I = 1; I <= 3; I++) {
        if (H[I] + 0 != W[I] + 0) {
          exit !(H[I] + 0 > W[I] + 0)
        }
      }
      exit (HAVE ~ /-/ && WANT !~ /-/)
    }'
  }

  while [ "$#" -gt 0 ]
  do
    case $1 in
      --dry-run)
        IS_DRY_RUN=1
      ;;
      --force)
        IS_FORCE=1
      ;;
      --yes)
        IS_YES=1
      ;;
      --uninstall)
        IS_UNINSTALL=1
      ;;
      --link-mood=*)
        add_link_moods "${1#*=}"
      ;;
      --link-mood)
        [ "$#" -ge 2 ] || fail "--link-mood needs bash, dash, sh, or kosh"
        add_link_moods "$2"

        shift
      ;;
      --install-path=*)
        BIN_DIR=${1#*=}
        [ -n "$BIN_DIR" ] || fail "--install-path needs a path"
      ;;
      --install-path)
        [ "$#" -ge 2 ] || fail "--install-path needs a path"
        case $2 in
          '' | -*)
            fail "--install-path needs a path, not '$2'"
          ;;
          *)
          ;;
        esac

        BIN_DIR=$2

        shift
      ;;
      -x)
        set -x
      ;;
      -h | --help)
        line "This is the Koshka shell installer. See its source at"
        line "<github.com/fennec-support/kosh>."
        line ""
        line "Usage: install.sh [-options]"
        line ""
        line "Options:"
        line "  --dry-run             See what the script does, install nothing."
        line "  --force               Reinstall even when kosh is up to date."
        line "  --yes                 Accept all prompts."
        line "  --uninstall           Uninstall the detected version."
        line "  --install-path <DIR>  Change directory for the binary. Install to"
        line "                        <DIR>, extras to <DIR>/../share."
        line "  --link-mood <MOODS>   Link bash, dash, or sh to kosh in <DIR>."
        line "                        Commas are accepted, existing files stay."
        line "  -x                    Trace every installer command."
        line "  --help                Print this help."
        line ""
        line "Environment:"
        line "  KOSH_INSTALL_PATH, KOSH_INSTALL_VERSION, KOSH_INSTALL_DRY_RUN,"
        line "  KOSH_INSTALL_FORCE, NO_COLOR"
        exit 0
      ;;
      *)
        fail "unknown option $1"
      ;;
    esac

    shift
  done

  say "Hi! This is Koshka Shell installer."
  say \
    "You can view the repository and this script at <github.com/fennec-support/kosh>"
  line "Pipe this script into $(paint "$IS_COLOR" 32 '`sh -s -- --help`') to view help and all of the useful options."
  if [ -z "$BIN_DIR" ]
  then
    EXISTING=$(command -v kosh 2>/dev/null || :)
    case $EXISTING in
      /*) BIN_DIR=${EXISTING%/*} ;;
      *)
        BIN_DIR=$HOME/.local/bin
        if [ "$(id -u)" -eq 0 ]; then BIN_DIR=/usr/local/bin; fi
      ;;
    esac
  fi
  case $BIN_DIR in
    /*) ;;
    *) BIN_DIR=$PWD/$BIN_DIR ;;
  esac
  BIN_DIR=${BIN_DIR%/}
  SHARE_DIR=${BIN_DIR%/*}/share
  EXT=
  case $(uname -s) in MINGW* | MSYS* | CYGWIN*) EXT=.exe ;; esac

  if [ -n "$IS_UNINSTALL" ]
  then
    if [ -z "$IS_DRY_RUN" ] &&
      ! ask_strict "Do you want to remove Kosh from $BIN_DIR?"
    then
      line "Removal was cancelled. Pass --yes to remove without a terminal."
      exit 0
    fi

    set --
    for NAME in koshkit bash dash sh
    do
      if [ -L "$BIN_DIR/$NAME" ] && is_free_for_link "$BIN_DIR/$NAME"
      then
        set -- "$@" "$NAME"
      fi
    done

    if [ -e "$BIN_DIR/kosh$EXT" ] || [ -L "$BIN_DIR/kosh$EXT" ]
    then
      set -- "$@" "kosh$EXT"
    fi

    if [ "$#" -eq 0 ]
    then
      line "No Kosh binary was found in $BIN_DIR."
      exit 0
    fi

    if [ -n "$IS_DRY_RUN" ]
    then
      for NAME in "$@"
      do
        line "Would remove $BIN_DIR/$NAME"
      done
    else
      BIN_SUDO=$(elevator_for "$BIN_DIR") || exit 1
      greet_elevator "$BIN_SUDO" "$BIN_DIR"
      (cd "$BIN_DIR" && ${BIN_SUDO:+"$BIN_SUDO"} rm -f -- "$@") ||
      fail "cannot remove Kosh from $BIN_DIR"
      line "Removed Kosh from $BIN_DIR"
    fi

    line "Configuration, history, completions, and manuals were kept."
    exit 0
  fi

  if command -v sha256sum >/dev/null; then
    CHECK="sha256sum -c"
  elif command -v shasum >/dev/null; then
    CHECK="shasum -a 256 -c"
  else
    fail "sha256sum or shasum is required to verify downloads"
  fi
  command -v curl >/dev/null || fail "curl is required"

  case $(uname -s) in
    Linux)
      SYSTEM=linux SYSTEM_NAME=Linux
    ;;
    Darwin)
      SYSTEM=darwin SYSTEM_NAME=macOS
    ;;
    MINGW* | MSYS* | CYGWIN*)
      SYSTEM=win32 SYSTEM_NAME=Windows
    ;;
    *)
      fail "unsupported system $(uname -s)"
    ;;
  esac

  case $(uname -m) in
    x86_64 | amd64)
      ARCH=amd64 ARCH_NAME=AMD64
    ;;
    aarch64 | arm64)
      ARCH=aarch64 ARCH_NAME=ARM64
    ;;
    *)
      fail "unsupported processor $(uname -m)"
    ;;
  esac

  if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || :)" = 1 ]
  then
    ARCH=aarch64 ARCH_NAME=ARM64
  fi

  say "Detecting the system.." "$SYSTEM_NAME on $ARCH_NAME"
  VERSION=${KOSH_INSTALL_VERSION:-}

  if [ -z "$VERSION" ]
  then
    VERSION=$(fetch -o /dev/null -w '%{url_effective}' "$RELEASES/latest")
    VERSION=${VERSION##*/}
  fi

  case $VERSION in
    '' | latest | releases | *[!A-Za-z0-9._-]*)
      fail "invalid release version '$VERSION'"
    ;;
    *)
    ;;
  esac

  say "Looking up the latest release.." "$VERSION"
  BINARY=kosh-$SYSTEM-$ARCH-$VERSION$EXT
  FILES="$BINARY kosh.bash"
  INSTALLED=$(installed_kosh)

  if [ -n "$INSTALLED" ] && [ -z "$IS_FORCE" ]
  then
    INSTALLED_VERSION=$(installed_version "$INSTALLED")

    if [ -n "$INSTALLED_VERSION" ]
    then
      if [ -n "${KOSH_INSTALL_VERSION:-}" ]
      then
        if [ "$INSTALLED_VERSION" = "$VERSION" ]
        then
          IS_CURRENT=1
        fi
      elif is_at_least "$INSTALLED_VERSION" "${VERSION#v}"
      then
        IS_CURRENT=1
      fi
    fi

    if [ -n "${IS_CURRENT:-}" ]
    then
      say "Kosh $INSTALLED_VERSION is already installed:" "$INSTALLED"
      line "*pats you gently* You are up to date with $VERSION. Nothing to do."
      line "Pass --force to install it again."
      exit 0
    fi
  fi

  if [ -z "$IS_DRY_RUN" ]
  then
    QUESTION="Do you want to install Kosh $VERSION to $BIN_DIR?"
    if [ -n "$INSTALLED" ] && [ -n "$IS_FORCE" ]
    then
      QUESTION="Koshka is detected at '$INSTALLED'. Reinstall it there?"
    elif [ -n "$INSTALLED" ]
    then
      QUESTION="Koshka is detected at '$INSTALLED'. Replace it with $VERSION?"
    fi

    if ! ask "$QUESTION"
    then
      say "Okay, nothing was installed. Pass --install-path to choose another directory :c"
      exit 0
    fi

    if ! ask "Do you want to install completions and manpages to $SHARE_DIR?"
    then
      FILES=$BINARY
    fi
  fi

  WORK=$(mktemp -d)

  DOWNLOAD_PID=
  trap 'if [ -n "$DOWNLOAD_PID" ]; then kill "$DOWNLOAD_PID" 2>/dev/null || :; fi; rm -rf "$WORK"' EXIT
  trap 'exit 130' INT TERM
  cd "$WORK" || fail "cannot enter $WORK"
  URL=$RELEASES/download/$VERSION

  fetch -o SHA256SUMS "$URL/SHA256SUMS" ||
  fail "release $VERSION has no SHA256SUMS file"

  find_sum ()
  {
    awk -v name="$1" 'NF == 2 && ($2 == name || $2 == "*" name) {
      print; found = 1
    } END { exit !found }' SHA256SUMS
  }

  PAGES=
  if [ "$FILES" != "$BINARY" ] && command -v zstd >/dev/null
  then
    PAGES="kosh.1 kosh.5"
    if find_sum kosh-switching.5.zst >/dev/null
    then
      PAGES="$PAGES kosh-switching.5"
    fi
    for PAGE in $PAGES
    do
      FILES="$FILES $PAGE.zst"
    done
  fi

  for FILE in $FILES
  do
    if ! find_sum "$FILE" >>expected
    then
      if [ "$FILE" = "$BINARY" ]
      then
        fail "release $VERSION has no build for $SYSTEM on $ARCH"
      fi
      fail "release $VERSION has no checksum for $FILE"
    fi
  done

  BIN_SUDO=$(elevator_for "$BIN_DIR") || exit 1
  SHARE_SUDO=
  if [ "$FILES" != "$BINARY" ]
  then
    SHARE_SUDO=$(elevator_for "$SHARE_DIR") || exit 1
  fi

  if [ -n "$IS_DRY_RUN" ]
  then
    for FILE in $FILES
    do
      line "Would download $URL/$FILE and verify it against SHA256SUMS"
    done

    if [ -n "$BIN_SUDO$SHARE_SUDO" ]
    then
      line "Would use ${BIN_SUDO:-$SHARE_SUDO} to write the files"
    fi
    line "Would install $BIN_DIR/kosh$EXT"
    if [ -z "$EXT" ]
    then
      for NAME in koshkit $LINK_MOODS
      do
        if is_free_for_link "$BIN_DIR/$NAME"
        then
          line "Would link $BIN_DIR/$NAME to kosh"
        else
          line "Would keep $BIN_DIR/$NAME, which is not a link to kosh"
        fi
      done
    elif [ -n "$LINK_MOODS" ]
    then
      line "Would skip the mood links, which install.ps1 creates on Windows"
    fi
    line "Would install completions and manpages to $SHARE_DIR"
    line "Dry run: nothing was installed."
    exit 0
  fi

  for FILE in $FILES
  do
    step Downloading "$(paint "$IS_COLOR" '1;34' "$FILE").."
    if [ -t 1 ]
    then
      SIZE=$(content_length "$URL/$FILE")

      fetch -o "$FILE" "$URL/$FILE" &
      DOWNLOAD_PID=$!

      while kill -0 "$DOWNLOAD_PID" 2>/dev/null
      do
        progress "$FILE" "${SIZE:-0}"
        sleep 0.1
      done

      DOWNLOAD_STATUS=0
      wait "$DOWNLOAD_PID" || DOWNLOAD_STATUS=$?
      DOWNLOAD_PID=
      [ "$DOWNLOAD_STATUS" -eq 0 ] || fail "unable to download $FILE"
    else
      fetch -o "$FILE" "$URL/$FILE" || fail "unable to download $FILE"
    fi

    printf '100%%\n'
  done

  step "Verifying the binaries.."
  if ! $CHECK expected >/dev/null 2>&1
  then
    printf 'not ok\n'
    fail "checksum mismatch"
  fi

  printf 'ok\n'
  set --
  if [ -z "$EXT" ]
  then
    for NAME in koshkit $LINK_MOODS
    do
      if is_free_for_link "$BIN_DIR/$NAME"
      then
        set -- "$@" "$NAME"
      else
        line "Kept $BIN_DIR/$NAME, which is not a link to kosh"
      fi
    done
  elif [ -n "$LINK_MOODS" ]
  then
    line "Skipped the mood links, which install.ps1 creates on Windows"
  fi

  greet_elevator "$BIN_SUDO" "$BIN_DIR"
  if [ "$SHARE_SUDO" != "$BIN_SUDO" ]
  then
    greet_elevator "$SHARE_SUDO" "$SHARE_DIR"
  fi

  # The new binary is renamed over the old one, so a running kosh keeps its
  # image and the path never holds a partial file.
  # shellcheck disable=SC2016
  ${BIN_SUDO:+"$BIN_SUDO"} sh -c '
    set -e
    BIN_DIR=$1 BINARY=$2 KOSH=$3 STAGED=$1/.$3.$$
    shift 3
    mkdir -p "$BIN_DIR"
    install -m 755 "$BINARY" "$STAGED"
    mv -f "$STAGED" "$BIN_DIR/$KOSH" || { rm -f "$STAGED"; exit 1; }
    for NAME
    do
      ln -sf kosh "$BIN_DIR/$NAME"
    done
  ' sh "$BIN_DIR" "$BINARY" "kosh$EXT" "$@" ||
  fail "cannot install Kosh into $BIN_DIR"

  if [ "$FILES" != "$BINARY" ]
  then
    set --
    for PAGE in $PAGES
    do
      zstd -dq "$PAGE.zst"
      set -- "$@" "$PAGE"
    done

    # shellcheck disable=SC2016
    ${SHARE_SUDO:+"$SHARE_SUDO"} sh -c '
      set -e
      SHARE_DIR=$1
      shift
      mkdir -p "$SHARE_DIR/bash-completion/completions"
      install -m 644 kosh.bash "$SHARE_DIR/bash-completion/completions/kosh"
      for PAGE
      do
        MAN_DIR=$SHARE_DIR/man/man${PAGE##*.}
        mkdir -p "$MAN_DIR"
        install -m 644 "$PAGE" "$MAN_DIR"
      done
    ' sh "$SHARE_DIR" "$@" ||
    fail "cannot install completions and manpages into $SHARE_DIR"
  fi

  say "Success! Meow meow meow. Your binary is here:" "$BIN_DIR/kosh$EXT"
  case ":$PATH:" in
    *":$BIN_DIR:"*)
      line "Use $(paint "$IS_COLOR" '1;34' kosh) to launch the shell."
    ;;
    *)
      line "The install directory is not in the PATH. Use $(paint "$IS_COLOR" '1;34' "$BIN_DIR/kosh$EXT") to launch the shell."
    ;;
  esac
}
