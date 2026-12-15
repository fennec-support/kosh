#!/bin/sh
set -eu

installer=$(cd "$(dirname "$0")/../scripts" && pwd)/install.sh
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
mkdir tools release
export RELEASE_DIR="$PWD/release" KOSH_INSTALL_VERSION=test
unset KOSH_INSTALL_DRY_RUN
cat >tools/curl <<'EOF'
#!/bin/sh
while [ "$1" != -o ]; do shift; done
cp "$RELEASE_DIR/${3##*/}" "$2"
EOF
chmod +x tools/curl
export PATH="$PWD/tools:$PATH"

cd release
for system in linux darwin win32; do
  for arch in amd64 aarch64; do
    name=kosh-$system-$arch-test
    if [ "$system" = win32 ]; then name=$name.exe; fi
    printf '%s\n' "$name" >"$name"
  done
done
printf 'completion\n' >kosh.bash
for page in kosh.1 kosh.5 kosh-switching.5; do
  printf '%s\n' "$page" | zstd -q -o "$page.zst"
done
if command -v sha256sum >/dev/null; then hash=sha256sum; else hash='shasum -a 256'; fi
$hash kosh-*-test* kosh.bash kosh.1.zst kosh.5.zst >SHA256SUMS
cd ..

install_release() {
  sh "$installer" --force --yes --install-path "$PWD/$1/bin" >log || { cat log; return 1; }
}
install_release old
[ "$(cat old/share/man/man5/kosh.5)" = kosh.5 ]
IS_CURRENT=1 sh "$installer" --dry-run --yes --install-path "$PWD/old/bin" >log
grep -q 'Dry run: nothing was installed.' log
[ ! -e old/share/man/man5/kosh-switching.5 ]
(cd release && $hash kosh-switching.5.zst >>SHA256SUMS)
install_release current
[ "$(cat current/share/man/man5/kosh-switching.5)" = kosh-switching.5 ]
printf 'corrupt' >>release/kosh-switching.5.zst
if sh "$installer" --force --yes --install-path "$PWD/bad/bin" >log 2>&1; then exit 1; fi
grep -q 'checksum mismatch' log
[ ! -e bad/bin ]
