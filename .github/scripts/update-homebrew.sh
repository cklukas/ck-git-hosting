#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Points the Homebrew formula on the default branch at a published release and
# pushes it.  The checksum is that of the archive people download, not of one
# built again.  Does nothing when the formula is already there or further.
#
#   update-homebrew.sh VERSION OWNER/REPOSITORY BRANCH
#
# Runs in a checkout of that branch; needs gh with GH_TOKEN and GH_REPO.

set -eu
version=$1
repository=$2
branch=$3
source_root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$source_root"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
archive="ck-git-hosting-$version-source.tar.gz"
gh release download "v$version" --pattern "$archive" --dir "$work"
sha256=$(sha256sum "$work/$archive" | cut -d' ' -f1)

# The branch can move between fetching and pushing it. (In a function, so that
# the shell has read all of this before a checkout replaces the file.)
push_formula() {
  attempt=1
  while :; do
    git fetch --quiet origin "$branch"
    git checkout --quiet --detach FETCH_HEAD
    sh packaging/homebrew/update-formula.sh "$version" "$sha256" "$repository"
    if git diff --quiet -- Formula/ckgit.rb; then
      echo "Formula/ckgit.rb needs no change"
      return 0
    fi
    git add Formula/ckgit.rb
    git commit --quiet -m "Homebrew: point ckgit formula at v$version [skip ci]"
    if git push --quiet origin "HEAD:refs/heads/$branch"; then
      echo "Formula/ckgit.rb now names v$version"
      return 0
    fi
    [ "$attempt" -lt 5 ] || { echo "update-homebrew.sh: $branch could not be pushed" >&2; return 1; }
    attempt=$((attempt + 1))
    sleep "${CKGIT_RETRY_SECONDS:-5}"
  done
}
push_formula
exit
