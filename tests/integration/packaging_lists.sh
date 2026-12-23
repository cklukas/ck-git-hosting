#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Installing, removing and packaging each name the programs and services of the
# server. One that only some of them know is installed and never removed, or
# built and never installed.

set -eu
source_root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$source_root/packaging"
status=0
needs() {  # needs FILE NAME REASON
  grep -v '^[[:space:]]*#' "$1" | grep -qE "(^|[^A-Za-z0-9_-])$2([^A-Za-z0-9_-]|\$)" && return 0
  echo "packaging/$1 does not name $2, which $3" >&2
  status=1
}

units=0
for path in systemd/*; do
  unit=${path##*/}
  # The remote runner has a package of its own.
  [ "$unit" = ck-git-runner.service ] && continue
  units=$((units + 1))
  needs install.sh "$unit" "is a unit of the server"
  needs uninstall.sh "$unit" "is a unit of the server"
  grep -q '^\[Install\]' "$path" || continue
  needs debian/ck-git-hosting.prerm "$unit" "can be enabled and has to stop before its program goes"
  case "$unit" in
    # Enabled by the administrator, never by the package.
    ck-git-hosting-deploy.timer|ck-git-hosting-backup.timer) ;;
    *)
      needs debian/ck-git-hosting.postinst "$unit" "is enabled by the installer"
      needs debian/ck-git-hosting.postrm "$unit" "leaves its enabled state behind"
      ;;
  esac
done
[ "$units" -ge 5 ] || { echo "found only $units units in packaging/systemd" >&2; exit 1; }

programs=$(sed -n '/^  install(TARGETS ckgit ckgit-admin /,/)/p' ../CMakeLists.txt | tr -s ' ()' '\n' | grep -E '^ck' || true)
[ -n "$programs" ] || { echo "found no installed programs in CMakeLists.txt" >&2; exit 1; }
for program in $programs; do
  needs build-tarball.sh "$program" "is a program of this project"
  [ "$program" = ckgit ] && continue  # The client has a package of its own.
  for file in install.sh uninstall.sh; do
    needs "$file" "$program" "is a program of the server"
  done
done
[ "$status" -eq 0 ] || exit 1
echo "packaging lists integration test passed ($units units, $(printf '%s\n' $programs | wc -l | tr -d ' ') programs)"
