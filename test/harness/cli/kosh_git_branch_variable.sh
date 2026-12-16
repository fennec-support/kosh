unset KOSH_FLAGS
# KOSH_GIT_BRANCH gets the branch the \G prompt segment renders, from
# .git/HEAD without forking git. The probe builds the repository layouts by
# hand, the attached ref, the detached hash, the worktree gitdir pointer,
# and the walk up from a subdirectory, so no git binary is needed.
root=../../kosh-git-branch-${PPID-0}-$$
trap 'test -n "$root" && rm -rf "$root"' EXIT
mkdir -p "$root/repo/.git" "$root/repo/sub/dir"
printf 'ref: refs/heads/probe-branch\n' > "$root/repo/.git/HEAD"
mkdir -p "$root/repo-two/.git"
printf 'ref: refs/heads/second-branch\n' > "$root/repo-two/.git/HEAD"
"$BIN" -c "cd '$root/repo' && echo \"attached=\$KOSH_GIT_BRANCH\""
"$BIN" -c "cd '$root/repo' || exit; echo \"first=\$KOSH_GIT_BRANCH\"; cd ../repo-two || exit; echo \"second=\$KOSH_GIT_BRANCH\""
"$BIN" -c "cd '$root/repo/sub/dir' && echo \"walked=\$KOSH_GIT_BRANCH\""
printf '0123456789abcdef\n' > "$root/repo/.git/HEAD"
"$BIN" -c "cd '$root/repo' && echo \"detached=\$KOSH_GIT_BRANCH\""
mkdir -p "$root/real/gitdir" "$root/tree"
if ! real_gitdir=$(cd "$root/real/gitdir" && pwd -W 2>/dev/null); then
    real_gitdir=$(cd "$root/real/gitdir" && pwd -P)
fi
printf 'gitdir: %s\n' "$real_gitdir" > "$root/tree/.git"
printf 'ref: refs/heads/linked-tree\n' > "$root/real/gitdir/HEAD"
"$BIN" -c "cd '$root/tree' && echo \"worktree=\$KOSH_GIT_BRANCH\""
if ! ceiling=$(cd "$root/.." && pwd -W 2>/dev/null); then
    ceiling=$(cd "$root/.." && pwd -P)
fi
GIT_CEILING_DIRECTORIES=$ceiling "$BIN" -c "cd '$root' && echo \"outside=[\$KOSH_GIT_BRANCH]\""
"$BIN" -c "cd '$root/repo/sub/dir' && GIT_CEILING_DIRECTORIES='$ceiling' && echo \"below-ceiling=\$KOSH_GIT_BRANCH\""
"$BIN" -c "cd '$root/repo' && KOSH_GIT_BRANCH=stored && echo \"stored=\$KOSH_GIT_BRANCH\""
mkdir -p "$root/gone"
GIT_CEILING_DIRECTORIES=$ceiling timeout 10 "$BIN" -c "cd '$root/gone' && rmdir \"\$PWD\" 2>/dev/null; echo \"gone=[\$KOSH_GIT_BRANCH]\""
echo "gone-status=$?"
for git_variable in KOSH_GIT_BRANCH KOSH_GIT_AHEAD KOSH_GIT_BEHIND; do
    output=$(timeout 10 "$BIN" -M bash -c '
        declare -n GIT_CEILING_DIRECTORIES="$1" || exit
        printf "%s\n" "${!1}"
    ' kosh "$git_variable" 2>&1)
    status=$?
    case "$status:$output" in
        1:*'GIT_CEILING_DIRECTORIES depends on a Git status variable that reads it'*)
            printf '%s rejects a circular ceiling\n' "$git_variable" ;;
        *) printf '%s status=%s output=%s\n' "$git_variable" "$status" "$output" ;;
    esac
done
# KOSH_GIT_AHEAD starts git only from a trusted absolute directory, so a git
# planted in the repository and reached through an empty PATH entry never runs.
upstream=$root/upstream
mkdir -p "$upstream/.git/refs/heads" "$upstream/.git/refs/remotes/origin"
printf 'ref: refs/heads/main\n' > "$upstream/.git/HEAD"
printf '1111111111111111111111111111111111111111\n' \
    > "$upstream/.git/refs/heads/main"
printf '2222222222222222222222222222222222222222\n' \
    > "$upstream/.git/refs/remotes/origin/main"
printf '[branch "main"]\n\tremote = origin\n\tmerge = refs/heads/main\n' \
    > "$upstream/.git/config"
printf '#!/bin/sh\n: > planted-ran\necho "3 4"\n' > "$upstream/git"
chmod 755 "$upstream" "$upstream/git"
(cd "$upstream" &&
    PATH=":/nonexistent" "$BIN" -c 'echo "ahead=[${KOSH_GIT_AHEAD-}]"')
if [ -f "$upstream/planted-ran" ]; then echo "planted-git=ran"; else echo "planted-git=not-run"; fi
if command -v git >/dev/null 2>&1; then
    history=$root/history
    GIT_DEFAULT_REF_FORMAT=files git -c init.defaultRefFormat=files \
        -c init.defaultBranch=main init -q "$history" || exit 1
    git -C "$history" symbolic-ref HEAD refs/heads/main || exit 1
    for commit in first second third; do
        git -C "$history" -c user.name=Test -c user.email=test@example.invalid \
            -c commit.gpgsign=false commit -q --allow-empty -m "$commit" || exit 1
    done
    git -C "$history" branch upstream HEAD~2 || exit 1
    git -C "$history" branch --set-upstream-to=upstream >/dev/null || exit 1
    tip=$(git -C "$history" rev-parse HEAD) || exit 1
    counts=$(cd "$history" && "$BIN" -c '
        echo "full=$KOSH_GIT_AHEAD/${KOSH_GIT_BEHIND:-0}"
        printf "%s\n" "$1" > .git/shallow || exit
        echo "shallow=$KOSH_GIT_AHEAD/$KOSH_GIT_BEHIND"
    ' kosh "$tip") || exit 1
    test "$counts" = 'full=2/0
shallow=1/1' || { printf '%s\n' "$counts"; exit 1; }
fi
rm -rf "$root"
echo "rc=$?"
