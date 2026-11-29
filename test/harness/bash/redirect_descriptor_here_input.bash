#!/bin/bash
# A numbered or {name} descriptor takes a here-string or a here-document the
# way bash does, on exec, a command, a function, a group, and a subshell, and
# a {name} allocation binds the name it gives. A here-document on standard
# input keeps its body when a later redirection takes descriptor 3, and a
# later redirection of standard input replaces it.
echo "== numbered here-string on exec =="
exec 7<<< "seven"
/bin/cat <&7
exec 7<&-

echo "== numbered here-string on a command =="
/bin/cat 3<<< "three" <&3
echo "rc=$?"

echo "== numbered here-document on a command =="
/bin/cat 3<<EOF <&3
body
EOF

echo "== numbered here-string on a function and a group =="
f() { /bin/cat <&5; }
f 5<<< "five"
{ /bin/cat <&6; } 6<<< "six"
( /bin/cat <&4 ) 4<<< "four"

echo "== allocated here-string =="
exec {hs}<<< "allocated string"
if [ "$hs" -ge 10 ]; then echo "hs=high"; else echo "hs=$hs"; fi
/bin/cat <&"$hs"
exec {hs}<&-
echo "closed=$?"

echo "== allocated here-document =="
exec {hd}<<EOF
allocated $((1 + 1)) document
EOF
if [ "$hd" -ge 10 ]; then echo "hd=high"; else echo "hd=$hd"; fi
/bin/cat <&"$hd"
exec {hd}<&-

echo "== allocated here-document into an array element =="
declare -a slots
exec {slots[2]}<<'EOF'
literal $x
EOF
/bin/cat <&"${slots[2]}"
exec {slots[2]}<&-

echo "== numbered here-document on exec =="
exec 8<<EOF
eight
EOF
/bin/cat <&8
exec 8<&-

echo "== standard input keeps its here-document beside numbered ones =="
/bin/cat <<A 3<<B
body-a
A
body-b
B
/bin/cat <<A 4<<B 3<<C
first
A
second
B
third
C
/bin/cat <<A 3>&1
dup-case
A
/bin/cat <<A 3<&-
close-case
A
input_file=$(mktemp) || exit 1
printf 'from-file\n' > "$input_file"
/bin/cat <<A 0<"$input_file"
replaced-by-file
A
/bin/cat 0<"$input_file" <<A
heredoc-last
A
rm -f "$input_file"

echo done
