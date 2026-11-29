#!/bin/sh

# shellcheck disable=function-call-without-arguments,function-arguments-never-passed
root=$(mktemp -d)
trap '[ -n "$root" ] && "$BIN_DIR/invoke-koshkit" rm -rf "$root"' EXIT
transport=$root/transport
remote=$root/remote
install=$remote/bin
binary=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
real_uname=$(command -v uname)
/bin/mkdir -p "$transport" "$install"

failure_runner=$root/failure-runner
cat > "$failure_runner" <<'SH'
#!/bin/sh
case $0 in
    *.upload|*.candidate) exec "$ASSIMILATE_RUNNER" "$@" ;;
    */kosh)
        install_directory=${0%/*}
        for lock in "$install_directory"/.kosh-assimilate-*.lock; do :; done
        /bin/ln -s . "$lock/committed"
        exec "$ASSIMILATE_RUNNER" "$@"
        ;;
    *) exec "$ASSIMILATE_RUNNER" "$@" ;;
esac
SH
chmod +x "$failure_runner"

cat > "$transport/scp" <<'SH'
#!/bin/sh
printf 'scp-run\n' >> "$ASSIMILATE_TRANSPORT_LOG"
if [ "${1-}" = scp-prefix ]; then
    printf 'scp-prefix\n' >> "$ASSIMILATE_TRANSPORT_LOG"
    shift
fi
[ "$1" = -p ] || exit 40
shift
[ "$1" = -- ] || exit 41
shift
[ "$#" -eq 2 ] || exit 42
destination=$2
source=$1
[ "${ASSIMILATE_FAILURE-}" != rollback ] || source=$ASSIMILATE_FAILURE_RUNNER
[ "${ASSIMILATE_FAIL_SCP-0}" -eq 0 ] || exit 23
case $destination in
    *']:'*) remote_name=${destination#*]:} ;;
    *) remote_name=${destination#*:} ;;
esac
/bin/cp -p "$source" "$ASSIMILATE_REMOTE/$remote_name"
[ "${ASSIMILATE_FAILURE-}" != identity ] || printf x >> "$ASSIMILATE_REMOTE/$remote_name"
SH
chmod +x "$transport/scp"

cat > "$transport/uname" <<'SH'
#!/bin/sh
case ${1-} in
    -s)
        if [ -n "${ASSIMILATE_REMOTE_SYSTEM-}" ]; then
            printf '%s\n' "$ASSIMILATE_REMOTE_SYSTEM"
            exit
        fi
        ;;
    -m)
        if [ -n "${ASSIMILATE_REMOTE_MACHINE-}" ]; then
            printf '%s\n' "$ASSIMILATE_REMOTE_MACHINE"
            exit
        fi
        ;;
esac
exec "$ASSIMILATE_REAL_UNAME" "$@"
SH
chmod +x "$transport/uname"

cat > "$transport/ssh" <<'SH'
#!/bin/sh
printf 'ssh-run\n' >> "$ASSIMILATE_TRANSPORT_LOG"
if [ "${1-}" = ssh-prefix ]; then
    printf 'ssh-prefix\n' >> "$ASSIMILATE_TRANSPORT_LOG"
    shift
fi
[ "$1" = -- ] || exit 40
shift
[ "$1" = 'user@[2001:db8::1]' ] || exit 41
shift
[ "$#" -eq 1 ] || exit 42
command=$1
case $command in
    "set -- "*"EXPECTED_SYSTEM="*)
        HOME=$ASSIMILATE_REMOTE_HOME \
            PATH="$ASSIMILATE_REMOTE_PATH:$ASSIMILATE_TRANSPORT" \
            /bin/sh -c "$command"
        exit
        ;;
    "exec ./.kosh-assimilate-"*.upload*) ;;
    "exec './.kosh-assimilate-"*.upload*) ;;
    *'/bin/'*) exit 43 ;;
    *) exit 44 ;;
esac
cd "$ASSIMILATE_REMOTE" || exit 1
umask 077
[ -z "${ASSIMILATE_REMOVE_INSTALL-}" ] || rmdir "$ASSIMILATE_REMOVE_INSTALL"
HOME=$ASSIMILATE_REMOTE_HOME PATH=$ASSIMILATE_REMOTE_PATH /bin/sh -c "$command"
SH
chmod +x "$transport/ssh"

leftovers()
{
    find "$remote" -name '.kosh-assimilate-*' | wc -l | tr -d ' '
}

file_mode()
{
    mode=$(stat -c %a "$1" 2>/dev/null)
    case "$mode" in
        ''|*[!0-9]*) mode=$(stat -f %Lp "$1" 2>/dev/null) ;;
    esac
    printf '%s\n' "$mode"
}

run_assimilate()
{
    PATH="$transport${TEST_PATH_SEPARATOR}$TEST_SYSTEM_PATH" \
        "$BIN" -c 'assimilate --yes "$@"' kosh \
        "$@" 'user@[2001:db8::1]' \
        >/dev/null 2>&1
}

export ASSIMILATE_REMOTE=$remote
export ASSIMILATE_REMOTE_PATH="$remote/missing:$install"
export ASSIMILATE_REMOTE_HOME=$remote/home
export ASSIMILATE_TRANSPORT_LOG=$root/transport.log
export ASSIMILATE_TRANSPORT=$transport
export ASSIMILATE_REAL_UNAME=$real_uname
export ASSIMILATE_FAILURE_RUNNER=$failure_runner
export ASSIMILATE_RUNNER=$binary
run_assimilate
assimilate_status=$?
if [ "$assimilate_status" -eq 0 ] && cmp "$BIN" "$install/kosh" >/dev/null &&
    [ -x "$install/kosh" ]; then
    success_status=0
else
    success_status=1
fi
printf 'success=%s leftovers=%s\n' "$success_status" "$(leftovers)"

printf 'architecture-old\n' > "$install/kosh"
: > "$ASSIMILATE_TRANSPORT_LOG"
export ASSIMILATE_REMOTE_SYSTEM="MismatchOS;:>$ASSIMILATE_REMOTE/injected"
export ASSIMILATE_REMOTE_MACHINE=mismatch-arch
architecture_output=$root/architecture.out
PATH="$transport${TEST_PATH_SEPARATOR}$TEST_SYSTEM_PATH" \
    "$BIN" -c 'assimilate --yes --trace "$@"' kosh \
    'user@[2001:db8::1]' >"$architecture_output" 2>&1
architecture_status=$?
if [ "$architecture_status" -ne 0 ] &&
    [ "$(cat "$install/kosh")" = architecture-old ] &&
    grep -q '^+ assimilate: preflight$' "$architecture_output" &&
    grep -Fq "on $ASSIMILATE_REMOTE_SYSTEM/mismatch-arch" \
        "$architecture_output" &&
    grep -q '^-c:1:1: error: .*Cannot install a ' "$architecture_output" &&
    [ ! -e "$ASSIMILATE_REMOTE/injected" ] &&
    ! grep -q '^scp-run$' "$ASSIMILATE_TRANSPORT_LOG"; then
    architecture_result=0
else
    architecture_result=1
fi
printf 'architecture-status=%s result=%s leftovers=%s\n' \
    "$architecture_status" "$architecture_result" "$(leftovers)"
unset ASSIMILATE_REMOTE_SYSTEM ASSIMILATE_REMOTE_MACHINE

stale_id=999999-1
stale_lock=$install/.kosh-assimilate-$stale_id.lock
physical_install=$(cd "$install" && pwd -P)
staging=$remote/previous-staging
/bin/mkdir "$staging" || exit 1
physical_staging=$(cd "$staging" && pwd -P) || exit 1
/bin/mkdir "$install/.kosh-assimilate-888888-1.lock"
/bin/mkdir "$stale_lock"
printf '999999:%s\n' "${stale_lock##*/}" > "$stale_lock/owner"
printf '%s/.kosh-assimilate-%s.upload\n' "$physical_staging" "$stale_id" > "$stale_lock/upload"
printf '%s/.kosh-assimilate-%s.candidate\n' "$physical_install" "$stale_id" \
    > "$stale_lock/candidate"
printf 'identity-old\n' > "$stale_lock/backup"
printf 'identity-rejected\n' > "$install/kosh"
: > "$stale_lock/had-target"
: > "$stale_lock/rollback"
: > "$staging/.kosh-assimilate-$stale_id.upload"
: > "$install/.kosh-assimilate-$stale_id.candidate"

legacy_id=999998-1
legacy_lock=$install/.kosh-assimilate-$legacy_id.lock
legacy_name=.kosh-assimilate-$legacy_id.upload
/bin/mkdir "$legacy_lock" || exit 1
printf '999998:%s\n' "${legacy_lock##*/}" > "$legacy_lock/owner"
printf '%s\n' "$legacy_name" > "$legacy_lock/upload"
: > "$legacy_lock/committed"
printf 'legacy staging data\n' > "$remote/$legacy_name"
export ASSIMILATE_FAILURE=identity
run_assimilate
identity_status=$?
if [ ! -e "$legacy_lock" ] && [ "$(cat "$remote/$legacy_name")" = 'legacy staging data' ]; then
    echo 'legacy-upload=preserved'
else
    echo 'legacy-upload=wrong'
fi
rm -f "$remote/$legacy_name" || exit 1
printf 'identity-status=%s old=%s leftovers=%s\n' "$identity_status" \
    "$(cat "$install/kosh")" "$(leftovers)"
unset ASSIMILATE_FAILURE

printf 'regular-old\n' > "$install/kosh"
chmod 751 "$install/kosh"
export ASSIMILATE_FAILURE=rollback
run_assimilate
rollback_status=$?
printf 'rollback-status=%s old=%s mode=%s leftovers=%s\n' "$rollback_status" \
    "$(cat "$install/kosh")" "$(file_mode "$install/kosh")" "$(leftovers)"
unset ASSIMILATE_FAILURE

printf 'transfer-old\n' > "$install/kosh"
export ASSIMILATE_FAIL_SCP=1
run_assimilate
transfer_status=$?
printf 'transfer-status=%s old=%s leftovers=%s\n' "$transfer_status" \
    "$(cat "$install/kosh")" "$(leftovers)"
unset ASSIMILATE_FAIL_SCP

/bin/mkdir -p "$ASSIMILATE_REMOTE_HOME/.local/bin" "$remote/sbin"
printf 'local-collision\n' > "$ASSIMILATE_REMOTE_HOME/.local/bin/bash"
export ASSIMILATE_REMOTE_PATH="$remote/sbin:$install:$ASSIMILATE_REMOTE_HOME/.local/bin"
: > "$ASSIMILATE_TRANSPORT_LOG"
trace_output=$root/trace.out
PATH="$transport${TEST_PATH_SEPARATOR}$TEST_SYSTEM_PATH" \
    "$BIN" -c 'assimilate "$@"' kosh \
    -y -x --ssh-command 'ssh ssh-prefix' --scp-command 'scp scp-prefix' \
    --link-mood bash,dash --link-mood sh 'user@[2001:db8::1]' \
    >"$trace_output" 2>&1
option_status=$?
if [ -L "$install/bash" ] && [ "$install/bash" -ef "$install/kosh" ] &&
    [ -L "$install/dash" ] && [ "$install/dash" -ef "$install/kosh" ] &&
    [ -L "$install/sh" ] && [ "$install/sh" -ef "$install/kosh" ]; then
    link_status=0
else
    link_status=1
fi
if grep -q '^scp-prefix$' "$ASSIMILATE_TRANSPORT_LOG" &&
    grep -q '^ssh-prefix$' "$ASSIMILATE_TRANSPORT_LOG"; then
    command_status=0
else
    command_status=1
fi
if grep -q '^+ assimilate: preflight$' "$trace_output" &&
    grep -q '^+ assimilate: upload$' "$trace_output" &&
    grep -q '^+ assimilate: install$' "$trace_output" &&
    grep -q '^+ umask 077$' "$trace_output"; then
    trace_status=0
else
    trace_status=1
fi
if [ ! -e "$remote/sbin/kosh" ]; then
    sbin_status=0
else
    sbin_status=1
fi
if [ "$(cat "$ASSIMILATE_REMOTE_HOME/.local/bin/bash")" = local-collision ]; then
    collision_status=0
else
    collision_status=1
fi
printf 'options=%s links=%s commands=%s trace=%s sbin=%s collision=%s leftovers=%s\n' \
    "$option_status" "$link_status" "$command_status" "$trace_status" \
    "$sbin_status" "$collision_status" "$(leftovers)"

printf 'declined-old\n' > "$install/kosh"
: > "$ASSIMILATE_TRANSPORT_LOG"
decline_output=$root/decline.out
printf 'n\n' | PATH="$transport${TEST_PATH_SEPARATOR}$TEST_SYSTEM_PATH" \
    "$BIN" -c 'assimilate "$@"' kosh 'user@[2001:db8::1]' \
    >"$decline_output" 2>&1
decline_status=$?
if grep -q '^kosh: Install kosh to user@\[2001:db8::1\]:/.*/kosh? \[Y/n\] ' \
        "$decline_output" &&
    ! grep -q '^scp-run$' "$ASSIMILATE_TRANSPORT_LOG" &&
    [ "$(cat "$install/kosh")" = declined-old ]; then
    decline_result=0
else
    decline_result=1
fi
printf 'decline-status=%s result=%s leftovers=%s\n' "$decline_status" \
    "$decline_result" "$(leftovers)"

chosen=$remote/chosen
/bin/mkdir -p "$chosen"
run_assimilate --install-directory "$chosen"
chosen_status=$?
if cmp "$BIN" "$chosen/kosh" >/dev/null && [ -x "$chosen/kosh" ]; then
    chosen_result=0
else
    chosen_result=1
fi
printf 'install-directory-status=%s result=%s leftovers=%s\n' "$chosen_status" \
    "$chosen_result" "$(leftovers)"

# A directory that disappears after the preflight chose it is reported as a
# located error.
lost=$remote/lost
/bin/mkdir -p "$lost"
lost_output=$root/lost.out
ASSIMILATE_REMOVE_INSTALL=$lost \
    PATH="$transport${TEST_PATH_SEPARATOR}$TEST_SYSTEM_PATH" \
    "$BIN" -c 'assimilate --yes --install-directory "$1" "$2"' kosh \
    "$lost" 'user@[2001:db8::1]' >"$lost_output" 2>&1
lost_status=$?
lost_located=$(grep -c '^-c:1:1: error: .*Cannot install into ' "$lost_output")
lost_reason=$(grep -c "'$lost' does not exist on the remote host" "$lost_output")
printf 'lost-directory-status=%s located=%s reason=%s leftovers=%s\n' \
    "$lost_status" "$lost_located" "$lost_reason" "$(leftovers)"

# A requested directory that does not exist is rejected with that reason.
missing=$remote/missing
missing_output=$root/missing.out
PATH="$transport${TEST_PATH_SEPARATOR}$TEST_SYSTEM_PATH" \
    "$BIN" -c 'assimilate --yes --install-directory "$1" "$2"' kosh \
    "$missing" 'user@[2001:db8::1]' >"$missing_output" 2>&1
missing_status=$?
missing_reason=$(grep -c "Cannot install into $missing: '$missing' does not exist on the remote host" "$missing_output")
printf 'missing-directory-status=%s reason=%s leftovers=%s\n' \
    "$missing_status" "$missing_reason" "$(leftovers)"

# assimilate without a target installs kosh into a local directory and links
# each utility whose name is free there and not provided on PATH. A symlinked
# invocation routes its own flags to the utility rather than the shell CLI.
dir=$root/local-install
provider=$root/local-provider
/bin/mkdir -p "$dir" "$provider" || exit 1
ln -sf "$real_uname" "$provider/uname"
PATH="$dir${TEST_PATH_SEPARATOR}$provider" \
    "$BIN" -c 'assimilate -y --install-directory "$1"' _ "$dir" \
    </dev/null >/dev/null 2>&1
echo "== the kosh binary was installed:"
[ -x "$dir/kosh" ] && [ ! -L "$dir/kosh" ] && echo kosh-installed
echo "== a utility that PATH already provides is not linked:"
[ -L "$dir/uname" ] && echo uname-shadowed || echo uname-kept
echo "== the egrep alias link runs grep -E:"
printf 'axb\nab\n' | "$dir/egrep" 'a(x|y)b'
echo "== a symlink was installed for head:"
[ -L "$dir/head" ] && echo head-linked || echo head-missing
echo "== a symlinked head routes its own -c flag to the utility:"
printf 'abcdefgh' > "$dir/sample"
"$dir/head" -c 3 "$dir/sample"
echo ""
echo "== a symlinked ls routes -A to ls (count of the dot file):"
: > "$dir/.dotfile"
"$dir/ls" -A -1 "$dir" | grep -c '^\.dotfile$'
