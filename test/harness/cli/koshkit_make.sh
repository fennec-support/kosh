# The barebones make parses a Makefile, expands its variables, and runs each
# recipe through the shell. The recipe lines echo before they run, and a @ prefix
# silences that echo.
unset KOSH_FLAGS MAKEFLAGS MFLAGS MAKELEVEL MODE
BIN=$(CDPATH= cd -- "$(dirname -- "$BIN")" && pwd)/$(basename -- "$BIN")
d=$(mktemp -d) || exit 1
cd "$d" || exit 1

cat > Makefile <<'EOF'
spaced:
# A comment and blank line do not end this rule.

	@echo done > spaced
lint-only:
# The analyzer must retain the recipe, too.

	@missing_make_spaced_recipe
EOF
"$BIN" -c 'koshkit make spaced' || exit 1
[ "$(cat spaced)" = done ] || exit 1
"$BIN" --lint --no-traces Makefile 2>&1 |
  grep -F "The command 'missing_make_spaced_recipe' was not found" >/dev/null || exit 1

cat > flags-once.mk <<'EOF'
MAKEFLAGS = $(warning flags-once) -s
all:
	echo silent-output
EOF
"$BIN" -c 'koshkit make -f flags-once.mk' > flags.out 2> flags.err || exit 1
[ "$(grep -cF 'warning: flags-once' flags.err)" -eq 1 ] || exit 1
[ "$(cat flags.out)" = silent-output ] || exit 1

cat > Makefile <<'EOF'
CC = echo
GREETING = hello

all: greet done_marker

greet:
	$(CC) $(GREETING) from make

done_marker:
	@$(CC) finished
EOF

echo "--- default goal ---"
"$BIN" -c 'koshkit make'
echo "--- explicit target ---"
"$BIN" -c 'koshkit make greet'
echo "--- missing target ---"
"$BIN" -c 'koshkit make nope' 2>&1
echo "rc=$?"
"$BIN" -c 'koshkit make -C KOSH_MISSING_DIRECTORY' 2>&1
echo "missing-directory=$?"
"$BIN" -c 'koshkit make -f KOSH_MISSING_MAKEFILE' 2>&1
echo "missing-makefile=$?"

echo "--- makefile selection and macro precedence ---"
cat > Makefile <<'EOF'
VALUE = makefile

all:
	@echo "value=$(VALUE)"
EOF
"$BIN" -c 'koshkit make VALUE=command'
VALUE=environment "$BIN" -c 'koshkit make'
VALUE=environment "$BIN" -c 'koshkit make -e'
cat > first.mk <<'EOF'
VALUE = first

first:
	@echo "first=$(VALUE)"
EOF
cat > second.mk <<'EOF'
VALUE = second

all: first
	@case "$(MAKEFLAGS)" in (*B*s*|*s*B*) echo makeflags=yes;; (*) echo makeflags=no;; esac
EOF
"$BIN" -c 'koshkit make -B -s -f first.mk -f second.mk all'
cat > grouped.mk <<'EOF'
all:
	@echo grouped-file
EOF
"$BIN" -c 'koshkit make -sf grouped.mk'
echo "--- options after operands ---"
"$BIN" -c 'koshkit make -f grouped.mk all -s'

# The := immediate expansion breaks the MAKE := $(MAKE) self-reference, the
# $(wildcard) function lists files, a $(VAR:a=b) substitution reference maps
# them, an ifeq conditional selects a value, a backslash continuation joins a
# multi-line value, a prerequisite builds first, and each recipe line runs in its
# own subshell so a forking command does not abandon the line after it.
: > a.c
: > b.c
cat > Makefile <<'EOF'
MODE ?= dbg
MAKE := $(MAKE) -j4
SRC := $(wildcard *.c)
OBJ := $(SRC:%.c=%.o)
FLAGS := \
	one \
	two
ifeq ($(MODE), dbg)
TAG := debug
else
TAG := other
endif

all: dirs
	@echo "make=[$(MAKE)]"
	@echo "src=[$(SRC)]"
	@echo "obj=[$(OBJ)]"
	@echo "flags=[$(FLAGS)]"
	@echo "tag=[$(TAG)]"

dirs:
	@mkdir -p deep
	@echo "second recipe line ran after a forking command"
EOF
echo "--- advanced features ---"
"$BIN" -c 'koshkit make' 2>&1

echo "--- common make functions ---"
mkdir -p existing/sub
: > existing/sub/item.c
cat > functions.mk <<'EOF'
recursive = $(simple)
simple := value
items = src/main.c lib/test.c README src/main.c
call_body = [$0][$1][$2]
nested_call = $(call call_body,inner-$1,$2)-outer-$1
call_all = [$1][$2][$3][$4][$5]
call_level1 = $(call call_all,$1,$2,$3,$4,$5)
call_level2 = $(call call_level1,$1,$2,$3)
item = parent
empty :=
space := $(empty) $(empty)

.DEFAULT_GOAL := functions

functions:
	@echo "subst=$(subst a,A,banana)"
	@echo "patsubst=$(patsubst %.c,%.o,$(items))"
	@echo "patsubst-exact=$(patsubst README,readme,$(items))"
	@echo "subst-empty=$(subst ,X,abc)"
	@echo "strip=[$(strip   one   two  )]"
	@echo "findstring=$(findstring main,$(items))"
	@echo "filter=$(filter %.c src/%,$(items))"
	@echo "filter-out=$(filter-out %.c,$(items))"
	@echo "filter-escaped=$(filter \%.c,%.c x.c)"
	@echo 'filter-escaped-many=$(filter foo\%\%\\\%\%bar,foo%%\%%bar fooX\Ybar)'
	@echo 'filter-escaped-pair=$(filter foo\\\%bar,foo\%bar foo\Xbar)'
	@echo "filter-literals=$(filter README src/main.c,$(items))"
	@echo "sort=$(sort beta alpha beta gamma)"
	@echo "word=$(word 2,zero one two)"
	@echo "word-missing=[$(word 9,zero one two)]"
	@echo "wordlist=$(wordlist 2,3,zero one two three)"
	@echo "words=$(words zero one two)"
	@echo "firstword=$(firstword zero one two)"
	@echo "lastword=$(lastword zero one two)"
	@echo "dir=$(dir src/main.c README)"
	@echo "notdir=$(notdir src/main.c README)"
	@echo "notdir-empty=[$(notdir src/)]"
	@echo "suffix=$(suffix src/main.c archive.tar.gz README .profile)"
	@echo "basename=$(basename src/main.c archive.tar.gz README)"
	@echo "addprefix=$(addprefix o/,one two)"
	@echo "addsuffix=$(addsuffix .o,one two)"
	@echo "join=$(join a b c,.x .y)"
	@echo "if=$(if $(filter %.c,$(items)),yes,$(error rejected branch expanded))"
	@echo "if-space=$(if $(space),yes,no)"
	@echo "if-raw-space=$(if   ,yes,no)"
	@echo "or=$(or ,,$(findstring main,$(items)),$(error rejected branch expanded))"
	@printf 'or-space=[%s]\n' '$(or $(space),fallback)'
	@echo "or-raw-space=$(or   ,fallback)"
	@echo "and=$(and yes,$(findstring main,$(items)))"
	@echo "and-space=$(and $(space),yes)"
	@printf 'and-raw-space=[%s]\n' '$(and   ,yes)'
	@echo "foreach=$(foreach item,one two,[$(item)])"
	@echo "foreach-restored=$(item)"
	@echo "call=$(call call_body,left,right)"
	@echo "nested-call=$(call nested_call,left,right)"
	@echo "call-eclipsed=$(call call_level2,one,two,three,four,five)"
	@echo "call-builtin=$(call strip,$(warning call-expanded-once) value)"
	@printf 'value=%s\n' '$(value recursive)'
	@echo "origin=$(origin recursive) flavor=$(flavor recursive) simple-flavor=$(flavor simple)"
	@echo "origins=$(origin COMMAND_ORIGIN) $(origin ENV_ORIGIN) $(origin missing)"
	@echo "missing-flavor=$(flavor missing)"
	@echo "abspath=$(notdir $(abspath missing/item.c))"
	@echo "realpath=$(notdir $(realpath existing/sub/item.c))"
	@echo "realpath-missing=[$(realpath missing/item.c)]"
	@echo "ds=$(addprefix o/,$(addsuffix .o,common hashtable try list vec string))"
	@echo "curdir=$(if $(CURDIR),set,unset)"
	@echo "words-empty=$(words )"
EOF
ENV_ORIGIN=present \
  "$BIN" -c 'koshkit make -f functions.mk COMMAND_ORIGIN=present'
cat > definitions.mk <<'EOF'
define bracket
[$(1)]
endef
define multiline_words
one
two
three
endef
removed = stale
undefine removed

all:
	@echo "define=$(call bracket,value) undefined=[$(removed)]"
	@echo "define-words=$(words $(multiline_words))"
EOF
"$BIN" -c 'koshkit make -f definitions.mk'
cat > eval.mk <<'EOF'
define evaluated_rule
evaluated:
	@echo "eval=$(EVAL_ONE) $(EVAL_TWO)"
endef

$(eval EVAL_ONE := one)
$(foreach item,two,$(eval EVAL_TWO := $(item)))
$(eval $(value evaluated_rule))

all: evaluated
EOF
"$BIN" -c 'koshkit make -f eval.mk'
cat > eval-recipe.mk <<'EOF'
define evaluated_recipe_rule
evaluated-recipe-target:
	@:
endef

all:
	@$(eval $(value evaluated_recipe_rule)) echo eval-recipe-first
	@echo eval-recipe-second
EOF
"$BIN" -c 'koshkit make -f eval-recipe.mk'
cat > include-one.mk <<'EOF'
included = one
EOF
cat > include-two.mk <<'EOF'
included += two
EOF
cat > includes.mk <<'EOF'
include
include include-one.mk include-two.mk

all:
	@echo "includes=$(included)"
EOF
"$BIN" -c 'koshkit make -f includes.mk'

echo "--- makefile parse error locations ---"
printf 'define\n' > malformed-main.mk
"$BIN" -c 'koshkit make -f malformed-main.mk' 2>&1
printf 'define\n' > malformed-included.mk
printf 'include malformed-included.mk\n' > include-error.mk
"$BIN" -c 'koshkit make -f include-error.mk' 2>&1
printf 'define \\\n  \n' > malformed-continued.mk
"$BIN" -c 'koshkit make -f malformed-continued.mk' 2>&1
printf 'BROKEN := $(unterminated\n' > malformed-expansion.mk
"$BIN" -c 'koshkit make -f malformed-expansion.mk' 2>&1
printf 'BROKEN := $(error included expansion failed)\n' > malformed-function.mk
printf 'include malformed-function.mk\n' > include-function-error.mk
"$BIN" -c 'koshkit make -f include-function-error.mk' 2>&1
printf '$(eval define)\n' > malformed-eval.mk
"$BIN" -c 'koshkit make -f malformed-eval.mk' 2>&1

cat > automatic-functions.mk <<'EOF'
.DEFAULT_GOAL := auto.c
automatic_command = echo "automatic-indirect=$@ first=$< target-file=$(@F)"

auto.c: auto.in
	@echo "automatic=$(@F:.c=.o)"
	@$(automatic_command)
EOF
: > auto.in
"$BIN" -c 'koshkit make -f automatic-functions.mk'
cat > invalid-functions.mk <<'EOF'
zero:
	@echo "$(word 0,one two)"

invalid:
	@echo "$(word nope,one two)"

arguments:
	@echo "$(filter %.c)"
EOF
"$BIN" -c 'koshkit make -f invalid-functions.mk zero' 2> /dev/null
echo "word-zero=$?"
"$BIN" -c 'koshkit make -f invalid-functions.mk invalid' 2> /dev/null
echo "word-invalid=$?"
"$BIN" -c 'koshkit make -f invalid-functions.mk arguments' 2> /dev/null
echo "function-arguments=$?"
cat > warning-function.mk <<'EOF'
all:
	@echo "warning=[$(warning warning-text)]"
EOF
"$BIN" -c 'koshkit make -f warning-function.mk' 2>&1
cat > warning-parse.mk <<'EOF'
VALUE := $(warning parse-warning-text)
all:
	@echo "value=[$(VALUE)]"
EOF
"$BIN" -c 'koshkit make -f warning-parse.mk' 2>&1
cat > expansion-depth.mk <<'EOF'
deep1 = $(deep2)
deep2 = $(deep3)
deep3 = $(deep4)
deep4 = $(deep5)
deep5 = $(deep6)
deep6 = $(deep7)
deep7 = $(deep8)
deep8 = $(deep9)
deep9 = $(deep10)
deep10 = $(deep11)
deep11 = $(deep12)
deep12 = $(deep13)
deep13 = $(deep14)
deep14 = $(deep15)
deep15 = $(deep16)
deep16 = $(deep17)
deep17 = $(deep18)
deep18 = valid

all:
	@echo "deep-expansion=$(deep1)"
EOF
"$BIN" -c 'koshkit make -f expansion-depth.mk'
cat > invalid-expansion.mk <<'EOF'
unterminated:
	@echo '$(missing'

recursive = $(recursive)
overflow:
	@echo '$(recursive)'
EOF
"$BIN" -c 'koshkit make -f invalid-expansion.mk unterminated' 2> /dev/null
echo "unterminated-expansion=$?"
"$BIN" -c 'koshkit make -f invalid-expansion.mk overflow' 2> /dev/null
echo "recursive-expansion=$?"

mkdir -p 'C:'
: > 'C:/src.c'
cat > windows-drive.mk <<'EOF'
C:/obj.o: C:/src.c
	@echo windows-drive-rule
EOF
"$BIN" -c 'koshkit make -f windows-drive.mk C:/obj.o'

mkdir -p ds-fixture/src
for module in common hashtable try list vec string; do
  : > "ds-fixture/src/$module.c"
done
cat > ds-fixture/Makefile <<'EOF'
.PHONY: ds

MAKEFLAGS += -s

ds:
	$(MAKE) -C src ds
EOF
cat > ds-fixture/src/Makefile <<'EOF'
.PHONY: ds

MODULES := common hashtable try list vec string
OBJS := $(addprefix o/, $(addsuffix .o, $(MODULES)))
LIB := ../ds.a

o/%.o: %.c
	@: > $@

$(LIB): $(OBJS)
	@: > $@

o/:
	mkdir o

ds: o/ $(LIB)
EOF
: > ds-fixture/ds
"$BIN" -c 'koshkit make -C ds-fixture ds'
ds_object_count=0
for module in common hashtable try list vec string; do
  if [ -e "ds-fixture/src/o/$module.o" ]; then
    ds_object_count=$((ds_object_count + 1))
  fi
done
echo "ds-objects=$ds_object_count"
[ -e ds-fixture/ds.a ] && echo ds-library=yes || echo ds-library=no

echo "--- freshness and query modes ---"
cat > Makefile <<'EOF'
target: prerequisite
	@echo rebuilt
EOF
: > prerequisite
: > target
touch -t 202001010000 prerequisite
touch -t 202101010000 target
"$BIN" -c 'koshkit make target'
echo "fresh=$?"
"$BIN" -c 'koshkit make -q target'
echo "fresh-query=$?"
"$BIN" -c 'koshkit make -B target'
echo "forced=$?"
touch -t 202201010000 prerequisite
"$BIN" -c 'koshkit make -q target'
echo "stale-query=$?"
"$BIN" -c 'koshkit make target'
echo "stale=$?"

echo "--- execution modes ---"
cat > Makefile <<'EOF'
dry:
	@echo dry > dry-marker

silent:
	echo visible

touched:
	@echo recipe-must-not-run
EOF
"$BIN" -c 'koshkit make -n dry'
[ -e dry-marker ] && echo dry-created=yes || echo dry-created=no
"$BIN" -c 'koshkit make -s silent'
"$BIN" -c 'koshkit make -t touched'
[ -e touched ] && echo touched=yes || echo touched=no

echo "--- failing recipe aborts ---"
cat > Makefile <<'EOF'
broken:
	@false
	@echo "this line must not run"

independent:
	@echo independent

compound-continues:
	@false; echo compound-continued

compound-final-failure:
	@echo compound-before-failure; false

compound-ignored:
	-@false; echo compound-ignored
EOF
"$BIN" -c 'koshkit make broken' 2>&1
echo "rc=$?"
"$BIN" -c 'koshkit make -i broken'
echo "ignore=$?"
"$BIN" -c 'koshkit make -k broken independent' 2> /dev/null
echo "keep-going=$?"
"$BIN" -c 'koshkit make -k -S broken independent' 2> /dev/null
echo "stop=$?"
"$BIN" -c 'koshkit make -S -k broken independent' 2> /dev/null
echo "keep-last=$?"
"$BIN" -c 'koshkit make compound-continues' 2> /dev/null
echo "compound-continues=$?"
"$BIN" -c 'koshkit make compound-final-failure' 2> /dev/null
echo "compound-final-failure=$?"
"$BIN" -c 'koshkit make compound-ignored'
echo "compound-ignored=$?"
cat > Makefile <<'EOF'
interrupted:
	@: > interrupted
	@kill -INT $$$$
untouched:
	@kill -INT $$$$
modified:
	@echo replacement > modified
	@kill -INT $$$$
EOF
if [ "${OS-}" != Windows_NT ]; then
  "$BIN" -c 'koshkit make interrupted' 2> /dev/null
  interrupt_status=$?
  [ "$interrupt_status" -eq 130 ] || echo "interrupt=$interrupt_status"
  [ -e interrupted ] && echo interrupt-cleanup=no
  echo sentinel > untouched
  "$BIN" -c 'koshkit make -B untouched' 2> /dev/null
  [ "$?" -eq 130 ] && [ "$(cat untouched)" = sentinel ] || exit 1
  echo previous > modified
  "$BIN" -c 'koshkit make -B modified' 2> /dev/null
  [ "$?" -eq 130 ] && [ ! -e modified ] || exit 1
fi

echo "--- special targets and suffix inference ---"
cat > Makefile <<'EOF'
.SILENT:
.IGNORE:
.DEFAULT:
	echo "default-$@ first=$<"

all: generated
	echo finished

generated:
	false
	echo after-error
EOF
"$BIN" -c 'koshkit make all'
"$BIN" -c 'koshkit make fallback'
cat > Makefile <<'EOF'
.SUFFIXES: .src .out

.src.out:
	echo "suffix $< $@"

all: item.out
EOF
: > item.src
"$BIN" -c 'koshkit make all'
cat > Makefile <<'EOF'
CC = echo compile
CFLAGS = -O9
EOF
: > builtin.c
"$BIN" -c 'koshkit make builtin.o'
"$BIN" -c 'koshkit make -r builtin.o' 2> /dev/null
echo "no-builtins=$?"
printf '#!/bin/sh\necho copied-shell\n' > builtin-script.sh
"$BIN" -c 'koshkit make -s builtin-script'
[ -x builtin-script ] && echo shell-rule=yes || echo shell-rule=no
mv Makefile configured.mk
: > standalone.c
"$BIN" -c 'koshkit make CC=echo standalone.o'
mv configured.mk Makefile

echo "--- parsing automatic variables and cleanup ---"
cat > Makefile <<'EOF'
HASH = value\#tail

one two: shared
	@echo "target=$@ hash=$(HASH)"

shared:
	@:

joined: first
	@echo "joined=$^ newer=$?"
joined: second

inline: ; @echo inline

posix:
	@echo {one,two}

failed:
	@: > failed
	@false

.PRECIOUS: precious
precious:
	@: > precious
	@false
EOF
: > shared
: > first
: > second
: > joined
touch -t 202001010000 first joined
touch -t 202201010000 second
"$BIN" -c 'koshkit make -B one two'
"$BIN" -c 'koshkit make joined'
"$BIN" -c 'koshkit make inline'
"$BIN" -c 'koshkit make posix'
"$BIN" -c 'koshkit make failed' 2> /dev/null
[ -e failed ] && echo failed-kept=yes || echo failed-kept=no
"$BIN" -c 'koshkit make precious' 2> /dev/null
[ -e precious ] && echo precious-kept=yes || echo precious-kept=no

echo "--- POSIX database stdin and target attributes ---"
cat > Makefile <<'EOF'
VALUE = printed

print:
	@echo built
	@echo "print-flags=[$(MAKEFLAGS)]"

.IGNORE: ignored
.SILENT: quiet

ignored:
	false
	@echo ignored-continued

quiet:
	echo quiet-result

loud:
	echo loud-result

broken:
	false
EOF
"$BIN" -c 'koshkit make -p print' > database.out
grep -c '^VALUE = printed$' database.out
grep -c '^print:$' database.out
grep -c '^print-flags=\[p\]$' database.out
: > empty.mk
"$BIN" -c 'koshkit make -p -f empty.mk' > empty-database.out 2> /dev/null
echo "empty-database=$?"
"$BIN" -c 'koshkit make ignored'
"$BIN" -c 'koshkit make quiet'
"$BIN" -c 'koshkit make loud'
"$BIN" -c 'koshkit make broken' 2> /dev/null
echo "target-ignore=$?"
printf 'stdin-target: ; @echo stdin-makefile\n' |
  "$BIN" -c 'koshkit make -f - stdin-target'

echo "--- inherited flags and forced dry-run recipes ---"
cat > Makefile <<'EOF'
inherited:
	@echo inherited-ran > inherited-marker

forced:
	+@echo forced-ran > forced-marker

ordinary:
	@echo ordinary-ran > ordinary-marker
EOF
MAKEFLAGS=n "$BIN" -c 'koshkit make inherited'
[ -e inherited-marker ] && echo inherited-dry=no || echo inherited-dry=yes
"$BIN" -c 'koshkit make -n forced ordinary'
[ -e forced-marker ] && echo forced-ran=yes || echo forced-ran=no
[ -e ordinary-marker ] && echo ordinary-ran=yes || echo ordinary-ran=no
cat > recursive.mk <<'EOF'
all:
	@$(MAKE) -f recursive-child.mk show

dry:
	@$(MAKE) -f recursive-child.mk dry
EOF
cat > recursive-child.mk <<'EOF'
show:
	@echo "recursive-value=[$(VALUE)]"

dry:
	@echo recursive-child-dry
EOF
"$BIN" -c 'koshkit make -f recursive.mk "VALUE=one two"'
"$BIN" -c 'koshkit make -n -f recursive.mk dry'
cat > inherited-assignment.mk <<'EOF'
show:
	@echo "inherited-macro=$(HIDDEN) inherited-environment=$${HIDDEN-unset}"
EOF
unset HIDDEN
MAKEFLAGS=HIDDEN=fromflags \
  "$BIN" -c 'koshkit make -f inherited-assignment.mk show'

echo "--- forced query and touch recipes ---"
cat > Makefile <<'EOF'
forced-query:
	+@echo query-ran > query-marker

forced-touch:
	+@echo touch-ran > touch-marker

ordinary-touch:
	@echo ordinary-touch-ran > ordinary-touch-marker
EOF
"$BIN" -c 'koshkit make -q forced-query'
echo "query-status=$?"
[ -e query-marker ] && echo query-ran=yes || echo query-ran=no
"$BIN" -c 'koshkit make -t forced-touch ordinary-touch'
[ -e touch-marker ] && echo touch-ran=yes || echo touch-ran=no
[ -e ordinary-touch-marker ] && echo ordinary-touch-ran=yes || echo ordinary-touch-ran=no
[ -e forced-touch ] && echo forced-touched=yes || echo forced-touched=no
[ -e ordinary-touch ] && echo ordinary-touched=yes || echo ordinary-touched=no

echo "--- POSIX automatic macro forms ---"
mkdir -p dir pkg obj
: > dir/input.c
: > newer.h
cat > Makefile <<'EOF'
.SUFFIXES: .c .o

dir/output.o: dir/input.c newer.h
	@echo "target=$@ dir=$(@D) file=$(@F)"
	@echo "first=$< dir=$(<D) file=$(<F)"
	@echo "newer=$? dirs=$(?D) files=$(?F) stem=$*"

pkg/lib.a(obj/member.o):
	@echo "archive=$@ member=$% archive-dir=$(@D) archive-file=$(@F)"
	@echo "member-dir=$(%D) member-file=$(%F)"
EOF
"$BIN" -c 'koshkit make dir/output.o'
"$BIN" -c 'koshkit make "pkg/lib.a(obj/member.o)"'

echo "--- POSIX recipe environment and shell macro ---"
cat > Makefile <<'EOF'
INHERITED = fromfile
LOCAL = fromfile

all:
	@echo "command=$${COMMAND} inherited=$${INHERITED} local=$${LOCAL}"
EOF
INHERITED=fromenvironment \
  "$BIN" -c 'koshkit make COMMAND=fromcommand'
cat > export.mk <<'EOF'
EXPORTED = frommake
UNEXPORTED = frommake
export EXPORTED
export ASSIGNED := assigned-value
export SIMPLE_LITERAL := $$HOME
export RECURSIVE_LITERAL = $(SIMPLE_LITERAL)
export UNEXPORTED
unexport UNEXPORTED

all:
	@echo "exported=$$EXPORTED assigned=$$ASSIGNED unexported=$${UNEXPORTED-unset}"
	@printf '%s\n' "$$SIMPLE_LITERAL" "$$RECURSIVE_LITERAL" > export-values
EOF
UNEXPORTED=fromenvironment "$BIN" -c 'koshkit make -f export.mk'
printf '%s\n' '$HOME' '$HOME' > expected-export-values
cmp expected-export-values export-values || exit 1
cat > default-shell.mk <<'EOF'
all:
	@shell_value=$$(printf '%s' '$(SHELL)' | koshkit tr '\\' '/'); bin_value=$$(printf '%s' '$(BIN)' | koshkit tr '\\' '/'); if [ "$$shell_value" = "$$bin_value" ]; then echo default-shell=self; else echo default-shell=other; fi
EOF
"$BIN" -c 'koshkit make -f default-shell.mk'
cat > shell.mk <<'EOF'
SHELL = $(BIN)

all:
	@(( shell_selected = 1 )); echo shell-selected
EOF
shell_result=$("$BIN" -c 'koshkit make -f shell.mk')
case "$shell_result" in
  (shell-selected) echo shell-selected=yes ;;
  (*) echo "shell-selected=no [$shell_result]" ;;
esac
cat > shell-env.mk <<'EOF'
SHELL = $(BIN)

all:
	@shell_value=$$(printf '%s' "$$SHELL" | koshkit tr "\\\\" '/'); expected_shell=$$(printf '%s' "$$EXPECTED_SHELL" | koshkit tr "\\\\" '/'); case "$$shell_value" in "$$expected_shell"|"$$expected_shell.exe") echo shell-env=inherited-value;; *) echo "shell-env=$$SHELL";; esac
EOF
SHELL="$BIN_DIR/invoke-koshkit" EXPECTED_SHELL="$BIN_DIR/invoke-koshkit" \
  "$BIN" -c 'koshkit make -f shell-env.mk'
cat > shell-function.mk <<'EOF'
SHELL = false
suppressed := $(shell echo should-not-run)
SHELL = $(BIN)
folded := $(shell printf 'one\ntwo\n')

all:
	@printf 'shell-function=[%s] folded=[%s]\n' '$(suppressed)' '$(folded)'
EOF
"$BIN" -c 'koshkit make -f shell-function.mk'
cat > shell-export.mk <<'EOF'
SHELL = $(BIN)
export SHELL

all:
	@if [ "$$SHELL" = "$$BIN" ]; then echo shell-exported=yes; else echo shell-exported=no; fi
EOF
"$BIN" -c 'koshkit make -f shell-export.mk'

echo "--- POSIX graph and inference edge cases ---"
cat > Makefile <<'EOF'
all: failed-prerequisite independent-prerequisite

failed-prerequisite:
	@false

independent-prerequisite:
	@echo nested-independent
EOF
"$BIN" -c 'koshkit make -k all' 2> /dev/null
echo "nested-keep=$?"
cat > Makefile <<'EOF'
.SUFFIXES:
.SUFFIXES: .src
.SUFFIXES: .out

.src:
	@echo "single-source=$< single-target=$@"

.src.out:
	@echo "double-source=$< double-target=$@ prerequisites=$^"

tool:

item.out: extra
EOF
: > tool.src
: > item.src
: > extra
"$BIN" -c 'koshkit make tool'
"$BIN" -c 'koshkit make item.out'
cat > Makefile <<'EOF'
%.mid: %.src
	@: > $@

%.out: %.missing %.src
	@echo unusable-pattern

%.out: %.mid
	@: > $@

%.bundle: %.left %.right
	@: > $@

%.right: %.seed
	@: > $@

literal\%target:
	@echo literal-percent=yes

escaped\%%.out: escaped\%%.in
	@echo escaped-percent-pattern=yes

%.specific: %.generic
	@echo broad-pattern

exact%.specific: exact%.source
	@echo specific-pattern=yes

%.cancel: %.old
	@echo canceled-pattern

%.cancel: %.old

%.cancel: %.new
	@echo replacement-pattern=yes

%.pair: %.shared %.second
	@echo shared-prerequisite=yes

%.shared: %.seed
	@: > $@

%.second: %.shared
	@: > $@

%.combined: %.seed
	@echo "combined-first=$< combined-all=$^"

%.winner: %.discarded
	@echo discarded-pattern

exact%.winner: exact%.chosen
	@echo "winning-pattern=$^"

explicit.combined: explicit.extra
EOF
: > chained.src
: > pair.left
: > pair.seed
: > 'escaped%name.in'
: > exactname.generic
: > exactname.source
: > item.old
: > item.new
: > repeat.seed
: > explicit.seed
: > explicit.extra
: > exactname.discarded
: > exactname.chosen
"$BIN" -c 'koshkit make chained.out pair.bundle literal%target escaped%name.out exactname.specific item.cancel repeat.pair explicit.combined exactname.winner'
[ -e chained.mid ] && [ -e chained.out ] && echo chained-pattern=yes || echo chained-pattern=no
[ -e pair.right ] && [ -e pair.bundle ] && echo multiple-pattern-prerequisites=yes || echo multiple-pattern-prerequisites=no

cat > ordered-pattern.mk <<'EOF'
%.final: %.intermediate
	@echo final > $@
%.intermediate: %.source | stamp
	@echo "$|" >> $@
stamp:
	@: > $@
EOF
: > ordered.source
"$BIN" -c 'koshkit make -f ordered-pattern.mk ordered.final' || exit 1
[ -f stamp ] && [ -f ordered.final ] &&
  [ "$(cat ordered.intermediate)" = stamp ] || exit 1
touch -t 202001010000 ordered.source ordered.intermediate
touch -t 202101010000 stamp
"$BIN" -c 'koshkit make -f ordered-pattern.mk ordered.intermediate' || exit 1
[ "$(cat ordered.intermediate)" = stamp ] || exit 1

cat > scoped-pattern.mk <<'EOF'
MODE = global
%.scoped: %.base
	@echo $(MODE) > $@
scoped.scoped: MODE = local
scoped.base:
	@echo $(MODE) > $@
other-goal:
	@echo $(MODE) > $@
EOF
"$BIN" -c 'koshkit make -f scoped-pattern.mk scoped.scoped other-goal' || exit 1
[ "$(cat scoped.scoped)" = local ] && [ "$(cat scoped.base)" = local ] &&
  [ "$(cat other-goal)" = global ] || exit 1

echo "--- POSIX macro and built-in database ---"
cat > Makefile <<'EOF'
A = first
NAME = A
$(NAME) = expanded-name

all: duplicate
	@shell_value=$$(printf '%s' '$(SHELL)' | koshkit tr '\\' '/'); bin_value=$$(printf '%s' '$(BIN)' | koshkit tr '\\' '/'); if [ "$$shell_value" = "$$bin_value" ]; then shell=self; else shell=other; fi; echo "paren=$(A) brace=${A} short=$A shell=$$shell"

duplicate: first second first
	@echo "caret=$^"
	@echo "plus=$+"

first second:
	@:
EOF
"$BIN" -c 'koshkit make'
cat > makeflags.mk <<'EOF'
all:
	@case "$(MAKEFLAGS)" in (*'NAME=value'*) echo command-flags=yes;; (*) echo command-flags=no;; esac
EOF
"$BIN" -c 'koshkit make -s -f makeflags.mk NAME=value'
cat > jobs.mk <<'EOF'
all:
	@echo "jobs=[$(MAKEFLAGS)]"
EOF
"$BIN" -c 'koshkit make -j4 -j -f jobs.mk all'
"$BIN" -c 'koshkit make -j -j4 -f jobs.mk all'
"$BIN" -c 'koshkit make --jobs -f jobs.mk all'
"$BIN" -c 'koshkit make --jobs=4 -f jobs.mk all'
"$BIN" -c 'koshkit make --jobs 4 -f jobs.mk all'
"$BIN" -c 'koshkit make --jobs= -f jobs.mk all'
"$BIN" -c 'koshkit make -j4 -f jobs.mk all; koshkit make -f jobs.mk all'
MAKEFLAGS=j4 "$BIN" -c 'koshkit make -f jobs.mk all'
MAKEFLAGS=kS "$BIN" -c 'koshkit make -f jobs.mk all'
MAKEFLAGS=Sk "$BIN" -c 'koshkit make -f jobs.mk all'
MAKEFLAGS=k "$BIN" -c 'koshkit make -S -f jobs.mk all'
MAKEFLAGS=S "$BIN" -c 'koshkit make -k -f jobs.mk all'
MAKEFLAGS='w --no-print-directory --jobserver-auth=3,4' \
  "$BIN" -c 'koshkit make -f jobs.mk all'
echo "gnu-only-inherited-status=$?"
MAKEFLAGS='k -C' "$BIN" -c 'koshkit make -f jobs.mk all'
echo "valueless-inherited-status=$?"
MAKEFLAGS='kw -- HIDDEN=afterend' \
  "$BIN" -c 'koshkit make -f inherited-assignment.mk show'
cat > recursive-print.mk <<'EOF'
all:
	@$(MAKE) -f recursive-print-child.mk show
EOF
cat > recursive-print-child.mk <<'EOF'
show:
	@case "$(MAKEFLAGS)" in (*p*) echo recursive-print=yes;; (*) echo recursive-print=no;; esac
EOF
"$BIN" -c 'koshkit make -p -f recursive-print.mk' > recursive-print.out
grep '^recursive-print=' recursive-print.out
"$BIN" -c 'koshkit make -p -f Makefile all' > builtins.out
grep '^\.SUFFIXES:' builtins.out
grep '^CC = c99$' builtins.out
grep '^CFLAGS = -O 1$' builtins.out
grep '^\.c\.a:$' builtins.out
grep '^\.sh:$' builtins.out
grep '^\.y\.o:$' builtins.out
grep '^\.l\.o:$' builtins.out
grep '^\.y\.c:$' builtins.out
grep '^\.l\.c:$' builtins.out
grep -c '^\.f:$' builtins.out
grep -c '^\.f\.o:$' builtins.out
grep -c '^\.f\.a:$' builtins.out
grep -c '^0 =' builtins.out
"$BIN" -c 'koshkit make -r -p -f Makefile all' > no-builtins.out
grep '^\.SUFFIXES:$' no-builtins.out
cat > Makefile <<'EOF'
.POSIX:
CC = echo
CFLAGS =
LDFLAGS =
EOF
: > program.c
"$BIN" -c 'koshkit make program'

echo "--- POSIX includes and recipe continuation ---"
cat > nested.mk <<'EOF'
NESTED = nested
EOF
cat > included.mk <<'EOF'
include nested.mk
INCLUDED = included

included-target:
	@echo "include=$(INCLUDED) $(NESTED)"
EOF
cat > Makefile <<'EOF'
INCLUDE_FILE = included.mk
include $(INCLUDE_FILE)

all: included-target continued

continued:
	@printf '<%s>\n' 'left\
	right'
EOF
"$BIN" -c 'koshkit make all'

echo "--- POSIX archive inference ---"
cat > Makefile <<'EOF'
.SUFFIXES:
.SUFFIXES: .o .src .a

.src.a:
	@echo "archive=$@ member=$% source=$< stem=$*"
EOF
: > member.src
"$BIN" -c 'koshkit make "library.a(member.o)"'
printf '!<arch>\n%-16s%-12s%-6s%-6s%-8s%-10s`\n' \
  'member.o/' '1577836800' '0' '0' '100644' '0' > timed.a
: > timed.src
touch -t 202101010000 timed.src
touch -t 202201010000 timed.a
cat > Makefile <<'EOF'
timed.a(member.o): timed.src
	@echo archive-member-stale
EOF
"$BIN" -c 'koshkit make "timed.a(member.o)"'
cat > Makefile <<'EOF'
failed.a(member.o):
	@: > failed.a
	@false
timed.a(missing.o):
	@false
EOF
"$BIN" -c 'koshkit make "failed.a(member.o)"' 2> /dev/null
[ -e failed.a ] && echo archive-cleanup=no || echo archive-cleanup=yes
cp timed.a original.a || exit 1
"$BIN" -c 'koshkit make "timed.a(missing.o)"' 2> /dev/null && exit 1
cmp original.a timed.a || exit 1

echo "--- POSIX suffix precedence ---"
cat > Makefile <<'EOF'
.SUFFIXES:
.SUFFIXES: .sh .c

.c:
	@echo via-c

.sh:
	@echo via-sh
EOF
: > ordered.c
: > ordered.sh
"$BIN" -c 'koshkit make ordered'
cat > Makefile <<'EOF'
.SUFFIXES:
.SUFFIXES: .src .out

.src.out:
	@echo first-inference

.src.out:
	@echo second-inference
EOF
: > replaced.src
"$BIN" -c 'koshkit make replaced.out'
cat > Makefile <<'EOF'
.config:
	@echo dot-target

ordinary:
	@echo ordinary-default
EOF
"$BIN" -c 'koshkit make'

# The barebones make resolves a pattern rule when no explicit rule targets the
# goal, deriving the stem from the % and filling the automatic variables $@, $<,
# and $^ in the recipe.
unset KOSH_FLAGS
BIN=$(CDPATH= cd -- "$(dirname -- "$BIN")" && pwd)/$(basename -- "$BIN")
d=$(mktemp -d) || exit 1
cd "$d" || exit 1

printf 'x\n' > foo.c
printf 'y\n' > bar.c

cat > Makefile <<'EOF'
CC = echo cc

all: foo.o bar.o

%.o: %.c
	$(CC) $< -o $@
EOF

echo "--- default goal builds both through the pattern ---"
"$BIN" -c 'koshkit make'
echo "--- explicit object target ---"
"$BIN" -c 'koshkit make foo.o'
echo "--- all prerequisites variable ---"
cat > Makefile <<'EOF'
report: a b c
	echo all are $^ and first is $<
EOF
: > a
: > b
: > c
"$BIN" -c 'koshkit make'
echo "--- wildcard and prerequisite globs expand directory components ---"
mkdir -p globbed/one globbed/two
: > globbed/one/x.c
: > globbed/one/.hidden.c
: > globbed/two/y.c
cat > Makefile <<'EOF'
DIRS := $(wildcard globbed/*/.)
report: globbed/*/*.c
	echo dirs are $(DIRS) and sources are $^
EOF
"$BIN" -c 'shopt -s dotglob; koshkit make'
echo "--- a missing prerequisite cites the rule line that needs it ---"
: > present-input
cat > Makefile <<'EOF'
all: needs

needs: present-input
needs: missing-input
	echo never
EOF
"$BIN" -c 'koshkit make' 2>&1
echo "status=$?"
echo "--- an append whose value runs \$(eval) keeps every appended word ---"
{
  echo 'A := 1'
  for i in $(seq 1 70); do echo "A += \$(eval V$i=1)x"; done
  echo 'all:'
  printf '\t@echo $(words $(A))\n'
} > Makefile
"$BIN" -c 'koshkit make'
echo "--- an assignment whose value undefines the variable stores the value ---"
printf 'A := 1\nA := $(eval undefine A)x\nB := 1\nB += $(eval undefine B)y\nall:\n\t@echo [$(A)] [$(B)]\n' > Makefile
"$BIN" -c 'koshkit make'

unset KOSH_FLAGS
dir=$TEST_MKTEMP_DIRECTORY/koshkit-make-error
"$BIN_DIR/invoke-koshkit" mkdir -p "$dir"
printf 'V := $(shell nonexistent_prog_zzz)\nall:\n\techo $(V)\n' > "$dir/Makefile"
echo "== the \$(shell) error cites the make source (count):"
result=$("$BIN" -c "cd '$dir'; koshkit make" 2>&1)
result_status=$?
test -n "$dir" && "$BIN_DIR/invoke-koshkit" rm -rf "$dir"
[ "$result_status" -eq 0 ] || exit 1
printf '%s\n' "$result" |
  grep -cF "Makefile:1:1: error: The command 'nonexistent_prog_zzz' was not found."
