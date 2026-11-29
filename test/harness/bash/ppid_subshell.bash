#!/bin/bash
# PPID holds the parent of the original shell in every substitution, subshell,
# and pipeline stage, while BASHPID differs in each of them.
parent=$PPID
[ "$parent" -gt 0 ] && echo "ppid positive"
a=$(echo "$PPID")
b=`echo "$PPID"`
c=$( (echo "$PPID") )
d=$(echo x | { cat > /dev/null; echo "$PPID"; })
[ "$a" = "$parent" ] && echo "substitution matches"
[ "$b" = "$parent" ] && echo "backticks match"
[ "$c" = "$parent" ] && echo "nested subshell matches"
[ "$d" = "$parent" ] && echo "pipeline stage matches"
( [ "$PPID" = "$parent" ] && echo "subshell matches" )
echo x | { cat > /dev/null; [ "$PPID" = "$parent" ] && echo "pipe stage matches"; }
f() { echo "$PPID"; }
g=$(f)
[ "$g" = "$parent" ] && echo "function substitution matches"
[ "$(echo "$BASHPID")" != "$BASHPID" ] && echo "bashpid differs in substitution"

# BASHPID is the process of the stage that expands it, not the shell.
first=$(stage_parent=$BASHPID; echo "$stage_parent $BASHPID" | cat)
[ "${first%% *}" != "${first#* }" ] && echo "bashpid differs in a builtin stage"
second=$(stage_parent=$BASHPID; echo x | echo "$stage_parent $BASHPID")
[ "${second%% *}" != "${second#* }" ] && echo "bashpid differs in a trailing builtin stage"
third=$(echo "$$ $BASHPID" | cat)
[ "${third%% *}" = "$$" ] && echo "dollar dollar keeps the shell"
f() { echo "$stage_parent $BASHPID"; }
fourth=$(stage_parent=$BASHPID; f | cat)
[ "${fourth%% *}" != "${fourth#* }" ] && echo "bashpid differs in a function stage"
