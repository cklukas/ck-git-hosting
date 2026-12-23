#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Publishes the files of a release on GitHub so that every step can be
# repeated:
#
#   release.sh publish VERSION COMMIT NOTES DIRECTORY
#       makes a draft, uploads what is missing, and publishes it when it is
#       complete.  Nobody sees a release that lacks one of its files.
#   release.sh add VERSION DIRECTORY
#       adds the Apple silicon client to a published release.
#   release.sh state VERSION
#       prints complete, incomplete (the Apple silicon client or its checksum
#       is missing), draft, or none.
#
# A file that is there stays as it is, whatever a second build made of it:
# somebody may have downloaded and checked it, and the Homebrew formula names
# the checksum of the source archive.  SHA256SUMS is always computed from the
# published files.
#
# Needs gh with GH_TOKEN and GH_REPO, and sha256sum.

set -eu

fail() {
  echo "release.sh: $1" >&2
  exit 1
}

required_files() {  # required_files VERSION
  for arch in amd64 arm64; do
    for package in ck-git-hosting ckgit ckdocs ck-git-runner; do
      echo "${package}_$1_$arch.deb"
    done
    echo "ck-git-hosting-$1-linux-$arch.tar.gz"
  done
  echo "ckgit-$1-macos-x86-64.tar.gz"
  echo "ck-git-hosting-$1-source.tar.gz"
  echo "ckgit-$1-windows-x64.zip"
  for product in ckgit ckdocs ck-git-runner; do
    echo "$product-$1-windows-x64-setup.exe"
  done
}
late_file() {
  echo "ckgit-$1-macos-arm64.tar.gz"
}

[ $# -ge 2 ] || fail "see the usage in this file"
action=$1
version=$2
printf '%s\n' "$version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$' || fail "not a version: $version"
tag=v$version
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

# Sets state to none, draft or published, and lists the finished files in
# $work/names. gh fails in the same way for a release that does not exist and
# for a request that failed, so only its own words count as "none".
read_release() {
  if gh release view "$tag" --json isDraft,body,assets >"$work/release.json" 2>"$work/error"; then
    if [ "$(gh release view "$tag" --json isDraft --jq .isDraft)" = true ]; then state=draft; else state=published; fi
    gh release view "$tag" --json body --jq .body >"$work/body"
    gh release view "$tag" --json assets --jq '.assets[] | .state + " " + .name' >"$work/assets"
    sed -n 's/^uploaded //p' "$work/assets" | LC_ALL=C sort >"$work/names"
  elif grep -qi 'release not found' "$work/error"; then
    state=none
    : >"$work/assets"
    : >"$work/names"
  else
    cat "$work/error" >&2
    fail "cannot read the release $tag"
  fi
}

# An upload that broke off leaves a file GitHub does not serve.
remove_unfinished() {
  grep -v '^uploaded ' "$work/assets" | while IFS=' ' read -r _ name; do
    echo "removing the unfinished $name"
    gh release delete-asset "$tag" "$name" --yes
  done
}

upload_missing() {  # upload_missing DIRECTORY, for the names on standard input
  while IFS= read -r name; do
    if grep -qxF "$name" "$work/names"; then
      echo "keeping the published $name"
    else
      echo "uploading $name"
      gh release upload "$tag" "$1/$name" </dev/null
      # Compared with what GitHub has afterwards.
      printf '%s\n' "$name" >>"$work/uploaded"
    fi
  done
}

# Downloads every file and writes SHA256SUMS from it when it is not right.
write_checksums() {  # write_checksums [DIRECTORY]
  rm -rf "$work/published"
  mkdir "$work/published"
  gh release download "$tag" --dir "$work/published"
  if [ -s "$work/uploaded" ]; then
    while IFS= read -r name; do
      cmp -s "$1/$name" "$work/published/$name" || fail "$name did not arrive on GitHub as it was built"
    done <"$work/uploaded"
  fi
  (cd "$work/published" && for name in *; do
    [ "$name" = SHA256SUMS ] || sha256sum -- "$name"
  done) >"$work/SHA256SUMS"
  if [ -f "$work/published/SHA256SUMS" ] && cmp -s "$work/published/SHA256SUMS" "$work/SHA256SUMS"; then
    echo "SHA256SUMS is up to date"
  else
    gh release upload "$tag" "$work/SHA256SUMS" --clobber
  fi
  cat "$work/SHA256SUMS"
}

: >"$work/uploaded"
case "$action" in
  publish)
    [ $# -eq 5 ] || fail "publish needs VERSION COMMIT NOTES DIRECTORY"
    commit=$3
    notes=$4
    directory=$5
    printf '%s\n' "$commit" | grep -Eq '^[0-9a-f]{40}$' || fail "not a commit: $commit"
    required_files "$version" | LC_ALL=C sort >"$work/required"
    # Checked before anything happens on GitHub.
    find "$directory" -mindepth 1 -maxdepth 1 | sed 's|.*/||' | LC_ALL=C sort >"$work/built"
    diff "$work/required" "$work/built" >"$work/difference" ||
      fail "the built files (>) are not the files of a release (<):
$(cat "$work/difference")"
    built_from="Built from commit $commit."
    read_release
    if [ "$state" = none ]; then
      { cat "$notes"; printf '\n%s\n' "$built_from"; } >"$work/notes"
      gh release create "$tag" --draft --verify-tag --title "ck-git-hosting $version" --notes-file "$work/notes"
    else
      # Files of two different sources must not come together in one release.
      tr -d '\r' <"$work/body" | grep -qxF "$built_from" ||
        fail "$tag was already released from another commit; a changed version needs a new number"
      remove_unfinished
    fi
    upload_missing "$directory" <"$work/required"
    write_checksums "$directory"
    read_release
    while IFS= read -r name; do
      grep -qxF "$name" "$work/names" || fail "$name is still missing; the release stays a draft"
    done <"$work/required"
    if [ "$state" = draft ]; then gh release edit "$tag" --draft=false; fi
    echo "$tag is published"
    ;;
  add)
    [ $# -eq 3 ] || fail "add needs VERSION DIRECTORY"
    directory=$3
    name=$(late_file "$version")
    [ -f "$directory/$name" ] || fail "$directory has no $name"
    read_release
    [ "$state" = published ] || fail "$tag is not published"
    remove_unfinished
    printf '%s\n' "$name" | upload_missing "$directory"
    write_checksums "$directory"
    ;;
  state)
    read_release
    if [ "$state" = published ]; then
      state=incomplete
      name=$(late_file "$version")
      if grep -qxF "$name" "$work/names" && grep -qxF SHA256SUMS "$work/names"; then
        gh release download "$tag" --pattern SHA256SUMS --dir "$work"
        if grep -qF "  $name" "$work/SHA256SUMS"; then state=complete; fi
      fi
    fi
    echo "$state"
    ;;
  *) fail "unknown action: $action" ;;
esac
