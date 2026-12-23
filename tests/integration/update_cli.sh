#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# packaging/update-cli.sh against a small stand-in for a release: the client is
# replaced only by one that runs, in one step, also in a directory whose name
# has a space.

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
test_root=$(mktemp -d "$test_root_parent/ckuc.XXXXXX")
trap 'rm -rf "$test_root"' EXIT
trap 'exit 1' HUP INT TERM
fail() {
  echo "$1" >&2
  exit 1
}
packaging=$(cd "$(dirname "$0")/../../packaging" && pwd)

# A release whose source builds two scripts that answer --version.
mkdir -p "$test_root/release" "$test_root/src" "$test_root/path"
cat >"$test_root/src/Makefile" <<'MAKE'
client:
	mkdir -p $(BUILD_DIR)/bin
	sed 's/VERSION/$(CKGIT_BUILD_VERSION)/' program.in >$(BUILD_DIR)/bin/ckgit
	cp $(BUILD_DIR)/bin/ckgit $(BUILD_DIR)/bin/ckdocs
	chmod 0755 $(BUILD_DIR)/bin/ckgit $(BUILD_DIR)/bin/ckdocs
MAKE
printf '#!/bin/sh\necho "program VERSION"\n' >"$test_root/src/program.in"
pack() {
  rm -rf "$test_root/dist"
  mkdir "$test_root/dist"
  (cd "$test_root/src" && tar -czf "$test_root/dist/ck-git-hosting-src.tar.gz" Makefile program.in)
  printf '%s\n' "$1" >"$test_root/dist/build-version"
  (cd "$test_root" && tar -cf release/packages.tar dist)
}
cat >"$test_root/path/ckgit" <<CKGIT
#!/bin/sh
while [ \$# -gt 0 ]; do
  case "\$1" in --into) cp "$test_root/release/packages.tar" "\$2/packages.tar"; shift ;; esac
  shift
done
echo downloaded
CKGIT
# Asking for sudo here would mean that a writable directory was not recognized.
printf '#!/bin/sh\necho "sudo was called" >&2\nexit 1\n' >"$test_root/path/sudo"
chmod 0755 "$test_root/path/ckgit" "$test_root/path/sudo"

mkdir "$test_root/tmp"
update() {
  PATH="$test_root/path:$PATH" TMPDIR="$test_root/tmp" sh "$packaging/update-cli.sh" --prefix "$test_root/my programs/bin" >"$test_root/out" 2>&1
}
bin="$test_root/my programs/bin"
pack 1.2.3+gabc
update || fail "the update failed: $(cat "$test_root/out")"
[ "$("$bin/ckgit" --version)" = 'program 1.2.3+gabc' ] || fail "ckgit was not installed with the release's version"
[ -x "$bin/ckdocs" ] || fail "ckdocs was not installed"

# A client that does not run is never installed.
printf '#!/bin/sh\nexit 1\n' >"$test_root/src/program.in"
pack 1.2.4+gdef
if update; then fail "a client that does not run was installed"; fi
grep -q 'nothing was installed' "$test_root/out" || fail "the failure does not say what it left: $(cat "$test_root/out")"
[ "$("$bin/ckgit" --version)" = 'program 1.2.3+gabc' ] || fail "a failed update replaced the working client"
[ "$(ls -A "$bin" | wc -l)" -eq 2 ] || fail "temporary files were left in the installation directory"
[ -z "$(ls -A "$test_root/tmp")" ] || fail "temporary files were left behind"

echo "client update integration test passed"
