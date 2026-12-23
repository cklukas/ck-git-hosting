#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The Makefile and CMakeLists.txt must run the same tests: a file only one of
# them knows is a test nobody runs in the other.

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
test_root=$(mktemp -d "$test_root_parent/ckbf.XXXXXX")
trap 'rm -rf "$test_root"' EXIT
trap 'exit 1' HUP INT TERM
fail() {
  echo "$1" >&2
  exit 1
}
source_root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$source_root"
# This may itself run below make, whose settings are not for this one.
unset MAKEFLAGS MFLAGS MAKELEVEL MAKEOVERRIDES 2>/dev/null || true

make -s BUILD_ROOT="$test_root" BUILD_DIR="$test_root/build" list-tests | LC_ALL=C sort >"$test_root/make"
cmake -P tests/test_files.cmake | LC_ALL=C sort >"$test_root/cmake"
diff "$test_root/make" "$test_root/cmake" >"$test_root/difference" ||
  fail "the Makefile (<) and tests/test_files.cmake (>) do not name the same tests:
$(cat "$test_root/difference")"

# Neither may leave out a file that looks like a test.
for file in tests/unit/*.cpp tests/mermaid/*.cpp tests/fuzz/*_fuzz.cpp tests/platform/*_tests.cpp tests/integration/*.sh; do
  case "$file" in
    tests/integration/stop_process.sh) continue ;;  # what the others share
    tests/integration/macos_*)
      # Takes arguments: named where it is run, or run by hand as root or with
      # a virtual machine.
      case "$file" in */macos_native.sh|*/macos_vm_remote_e2e.sh) continue ;; esac
      grep -q "/${file##*/}" CMakeLists.txt || fail "$file is not run by CMakeLists.txt"
      continue
      ;;
  esac
  grep -qx "$file" "$test_root/make" || fail "$file is not run"
done

# Each fuzz target needs inputs, and each directory of inputs a target.
for target in tests/fuzz/*_fuzz.cpp; do
  name=$(basename "$target" _fuzz.cpp)
  [ -n "$(ls "tests/fuzz/corpus/$name" 2>/dev/null)" ] || fail "tests/fuzz/corpus/$name has no inputs for $target"
done
for directory in tests/fuzz/corpus/*/; do
  name=$(basename "$directory")
  [ -f "tests/fuzz/${name}_fuzz.cpp" ] || fail "$directory belongs to no fuzz target"
done

echo "build files integration test passed ($(wc -l <"$test_root/make" | tr -d ' ') files)"
