# Tab offers phony make goals. It skips := assignments and omits targets that
# denote build products, exist on disk, repeat a makefile name, or contain a
# slash. The bundled make parser also expands $(VAR) in a target name.


dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkdir -p "$dir/src"
cat > "$dir/Makefile" <<'MK'
PROG := myapp
all: $(PROG)
	true
$(PROG): src/main.o
	true
install: all
	true
clean:
	true
config.status: configure
	true
GNUmakefile: Makefile
	true
src/main.o: src/main.c
	true
MK
touch "$dir/config.status" "$dir/configure" "$dir/src/main.c"
cd "$dir"
echo "== phony goals only, artifacts and assignments dropped:"
PATH=/nonexistent "$BIN" --debug-complete-at 'make ' </dev/null
