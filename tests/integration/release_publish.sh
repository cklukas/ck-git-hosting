#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The scripts of the GitHub release workflow, against a stand-in for `gh` that
# keeps a release in a directory: a release is published only when it is
# complete, every step can be repeated after a failure, and a published file
# never changes.

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
test_root=$(mktemp -d "$test_root_parent/ckrp.XXXXXX")
trap 'rm -rf "$test_root"' EXIT
trap 'exit 1' HUP INT TERM
fail() {
  echo "$1" >&2
  [ ! -s "$test_root/out" ] || tail -n 20 "$test_root/out" >&2
  exit 1
}
source_root=$(cd "$(dirname "$0")/../.." && pwd)
scripts="$source_root/.github/scripts"

mkdir "$test_root/bin" "$test_root/tmp" "$test_root/github"
FAKE_GITHUB="$test_root/github"
TMPDIR="$test_root/tmp"
PATH="$test_root/bin:$PATH"
export FAKE_GITHUB TMPDIR PATH
command -v sha256sum >/dev/null || {
  printf '#!/bin/sh\nexec shasum -a 256 "$@"\n' >"$test_root/bin/sha256sum"
  chmod 0755 "$test_root/bin/sha256sum"
}
cat >"$test_root/bin/gh" <<'GH'
#!/bin/sh
# $FAKE_GITHUB/TAG/{draft,body,assets/NAME,broken/NAME}.  Files in
# $FAKE_GITHUB: offline makes every request fail, uploads-left counts down to
# an upload that breaks off.
set -eu
echo "gh $*" >>"$FAKE_GITHUB/calls"
[ "$1" = release ] || exit 1
action=$2
tag=$3
shift 3
release="$FAKE_GITHUB/$tag"
[ ! -e "$FAKE_GITHUB/offline" ] || { echo 'error connecting to api.github.com' >&2; exit 1; }
[ "$action" = create ] || [ -d "$release" ] || { echo 'release not found' >&2; exit 1; }
jq='' files='' pattern='*' dir=. clobber=0 draft='' notes=''
while [ $# -gt 0 ]; do
  case "$1" in
    --jq) jq=$2; shift ;;
    --json|--title) shift ;;
    --pattern) pattern=$2; shift ;;
    --dir) dir=$2; shift ;;
    --notes-file) notes=$2; shift ;;
    --clobber) clobber=1 ;;
    --draft) draft=1 ;;
    --draft=false) draft=0 ;;
    --verify-tag|--yes) ;;
    -*) echo "unknown flag: $1" >&2; exit 1 ;;
    *) files=$1 ;;
  esac
  shift
done
case "$action" in
  view)
    case "$jq" in
      '') echo '{}' ;;
      .isDraft) if [ -e "$release/draft" ]; then echo true; else echo false; fi ;;
      .body) cat "$release/body" ;;
      '.assets[] | .state + " " + .name')
        for file in "$release"/assets/*; do [ ! -e "$file" ] || echo "uploaded ${file##*/}"; done
        for file in "$release"/broken/*; do [ ! -e "$file" ] || echo "starter ${file##*/}"; done ;;
      *) echo "unknown query: $jq" >&2; exit 1 ;;
    esac ;;
  create)
    [ ! -d "$release" ] || { echo 'a release with the same tag name already exists' >&2; exit 1; }
    mkdir -p "$release/assets" "$release/broken"
    [ "$draft" != 1 ] || : >"$release/draft"
    cp "$notes" "$release/body" ;;
  upload)
    name=${files##*/}
    if [ -e "$FAKE_GITHUB/uploads-left" ]; then
      left=$(cat "$FAKE_GITHUB/uploads-left")
      if [ "$left" -eq 0 ]; then : >"$release/broken/$name"; echo 'connection reset' >&2; exit 1; fi
      echo $((left - 1)) >"$FAKE_GITHUB/uploads-left"
    fi
    if [ -e "$release/assets/$name" ] || [ -e "$release/broken/$name" ]; then
      [ "$clobber" -eq 1 ] || { echo "asset under the same name already exists: [$name]" >&2; exit 1; }
    fi
    cp "$files" "$release/assets/$name" ;;
  download)
    for file in "$release"/assets/*; do
      # shellcheck disable=SC2254  # a pattern
      case "${file##*/}" in $pattern) cp "$file" "$dir/" ;; esac
    done ;;
  delete-asset) rm -f "$release/assets/$files" "$release/broken/$files" ;;
  edit) [ "$draft" != 0 ] || rm -f "$release/draft" ;;
  *) exit 1 ;;
esac
GH
chmod 0755 "$test_root/bin/gh"

version=9.8.7
commit=0123456789abcdef0123456789abcdef01234567
published="$FAKE_GITHUB/v$version"
printf '# Notes\n' >"$test_root/notes"
build() {  # build DIRECTORY CONTENT: what the build jobs hand over
  rm -rf "$1"
  mkdir "$1"
  for arch in amd64 arm64; do
    for package in ck-git-hosting ckgit ckdocs ck-git-runner; do echo "$2" >"$1/${package}_${version}_$arch.deb"; done
    echo "$2" >"$1/ck-git-hosting-$version-linux-$arch.tar.gz"
  done
  for name in "ckgit-$version-macos-x86-64.tar.gz" "ck-git-hosting-$version-source.tar.gz" "ckgit-$version-windows-x64.zip" \
    "ckgit-$version-windows-x64-setup.exe" "ckdocs-$version-windows-x64-setup.exe" "ck-git-runner-$version-windows-x64-setup.exe"; do
    echo "$2 $name" >"$1/$name"
  done
}
release() { sh "$scripts/release.sh" "$@" >"$test_root/out" 2>&1; }
state() { sh "$scripts/release.sh" state "$version"; }
checksums_hold() {
  (cd "$published/assets" && sha256sum -c SHA256SUMS >/dev/null) || fail "SHA256SUMS does not fit the published files"
  [ "$(wc -l <"$published/assets/SHA256SUMS")" -eq "$(($(ls "$published/assets" | wc -l) - 1))" ] || fail "SHA256SUMS does not name every file"
}

# Something missing or unknown among the built files: nothing happens on GitHub.
build "$test_root/first" first
[ "$(state)" = none ] || fail "a release that does not exist has a state"
rm "$test_root/first/ckgit_${version}_arm64.deb"
if release publish "$version" "$commit" "$test_root/notes" "$test_root/first"; then fail "an incomplete build was published"; fi
grep -q "ckgit_${version}_arm64.deb" "$test_root/out" || fail "the missing file is not named"
[ ! -e "$published" ] || fail "an incomplete build made a release"
build "$test_root/first" first

# An upload that breaks off leaves a draft, which nobody sees; the same job
# again completes it.
echo 5 >"$FAKE_GITHUB/uploads-left"
if release publish "$version" "$commit" "$test_root/notes" "$test_root/first"; then fail "a broken upload was not noticed"; fi
[ "$(state)" = draft ] || fail "a half-uploaded release is visible"
rm "$FAKE_GITHUB/uploads-left"
release publish "$version" "$commit" "$test_root/notes" "$test_root/first" || fail "the interrupted release was not completed"
[ "$(state)" = incomplete ] || fail "the release without its Apple silicon client counts as $(state)"
[ -z "$(ls "$published/broken")" ] || fail "an unfinished upload was left"
checksums_hold

# No connection is not the same as no release.
: >"$FAKE_GITHUB/offline"
if state >"$test_root/out" 2>&1; then fail "a failed request was taken for an answer"; fi
rm "$FAKE_GITHUB/offline"

# The Apple silicon client arrives later, with its checksum; adding it again,
# built again, changes nothing.
mkdir "$test_root/late"
echo late >"$test_root/late/ckgit-$version-macos-arm64.tar.gz"
release add "$version" "$test_root/late" || fail "the late file was not added"
[ "$(state)" = complete ] || fail "the release with all its files counts as $(state)"
checksums_hold
cp -R "$published/assets" "$test_root/before"
echo rebuilt >"$test_root/late/ckgit-$version-macos-arm64.tar.gz"
release add "$version" "$test_root/late" || fail "adding the late file again failed"
# So does the whole release built again: the late file and its checksum stay.
build "$test_root/second" second
release publish "$version" "$commit" "$test_root/notes" "$test_root/second" || fail "publishing again failed"
diff -r "$test_root/before" "$published/assets" >"$test_root/out" || fail "a published file was replaced"
[ "$(state)" = complete ] || fail "publishing again lost something"

# A checksum list that got lost between two requests is made again.
rm "$published/assets/SHA256SUMS"
[ "$(state)" = incomplete ] || fail "a missing checksum list was not noticed"
release add "$version" "$test_root/late" || fail "the checksum list was not repaired"
diff -r "$test_root/before" "$published/assets" >"$test_root/out" || fail "the repair changed a file"

# A tag that was moved must not mix two sources.
if release publish "$version" "$(printf '%s' "$commit" | tr 0 1)" "$test_root/notes" "$test_root/second"; then
  fail "files of another commit were accepted"
fi
grep -q 'needs a new number' "$test_root/out" || fail "the refusal does not say what to do"

# ---- Homebrew -------------------------------------------------------------
git init -q --bare "$test_root/origin.git"
git init -q "$test_root/seed"
mkdir -p "$test_root/seed/packaging/homebrew" "$test_root/seed/Formula" "$test_root/seed/.github/scripts"
cp "$source_root/packaging/homebrew/update-formula.sh" "$test_root/seed/packaging/homebrew/"
cp "$scripts/update-homebrew.sh" "$test_root/seed/.github/scripts/"
cp "$source_root/Formula/ckgit.rb" "$test_root/seed/Formula/"
identity() { git -C "$1" config user.name Test && git -C "$1" config user.email test@example.test; }
identity "$test_root/seed"
git -C "$test_root/seed" checkout -q -b trunk
git -C "$test_root/seed" add .
git -C "$test_root/seed" commit -qm start
git -C "$test_root/seed" remote add origin "$test_root/origin.git"
git -C "$test_root/seed" push -q origin trunk
git clone -q -b trunk "$test_root/origin.git" "$test_root/tap"
identity "$test_root/tap"
homebrew() {
  CKGIT_RETRY_SECONDS=0 sh "$test_root/tap/.github/scripts/update-homebrew.sh" "$1" example/ck-git-hosting trunk >"$test_root/out" 2>&1
}
formula() { git -C "$test_root/origin.git" show trunk:Formula/ckgit.rb; }
# Somebody else pushes after the first fetch.
cat >"$test_root/origin.git/hooks/pre-receive" <<HOOK
#!/bin/sh
[ -e "$test_root/raced" ] && exit 0
: >"$test_root/raced"
exit 1
HOOK
chmod 0755 "$test_root/origin.git/hooks/pre-receive"
homebrew "$version" || fail "the formula was not updated"
[ -e "$test_root/raced" ] || fail "the first push was not refused; the retry was not tested"
source_sum=$(sha256sum "$published/assets/ck-git-hosting-$version-source.tar.gz" | cut -d' ' -f1)
formula | grep -q "^  sha256 \"$source_sum\"$" || fail "the formula does not name the published archive"
formula | grep -q "^  url \"https://github.com/example/ck-git-hosting/releases/download/v$version/ck-git-hosting-$version-source.tar.gz\"$" ||
  fail "the formula names another file"
commits=$(git -C "$test_root/origin.git" rev-list --count trunk)
homebrew "$version" || fail "repeating the update failed"
[ "$(git -C "$test_root/origin.git" rev-list --count trunk)" -eq "$commits" ] || fail "repeating the update made another commit"
# An old release that is repeated does not take the formula back.
mkdir -p "$FAKE_GITHUB/v9.8.6/assets" "$FAKE_GITHUB/v9.8.6/broken"
echo old >"$FAKE_GITHUB/v9.8.6/assets/ck-git-hosting-9.8.6-source.tar.gz"
homebrew 9.8.6 || fail "repeating an old release failed"
[ "$(git -C "$test_root/origin.git" rev-list --count trunk)" -eq "$commits" ] || fail "an old release took the formula back"
# Versions are numbers: 9.8.10 is later than 9.8.7.
mkdir -p "$FAKE_GITHUB/v9.8.10/assets" "$FAKE_GITHUB/v9.8.10/broken"
echo new >"$FAKE_GITHUB/v9.8.10/assets/ck-git-hosting-9.8.10-source.tar.gz"
homebrew 9.8.10 || fail "the next release failed"
formula | grep -q '/v9\.8\.10/' || fail "9.8.10 does not count as later than 9.8.7"

# ---- which jobs a push needs ----------------------------------------------
repository="$test_root/changes"
git init -q "$repository"
identity "$repository"
change() {  # change FILE: commits a change to it
  mkdir -p "$repository/$(dirname "$1")"
  echo "$1 $(git -C "$repository" rev-list --all --count)" >>"$repository/$1"
  git -C "$repository" add .
  git -C "$repository" commit -qm "$1"
  git -C "$repository" rev-parse HEAD
}
needs() { (cd "$repository" && sh "$scripts/changed-code.sh" "$1" "$2" 2>/dev/null); }
start=$(change src/a.cpp)
docs=$(change docs/a.md)
readme=$(change README.md)
code=$(change src/a.cpp)
[ "$(needs "$start" "$readme")" = code=false ] || fail "a documentation change runs everything"
[ "$(needs "$docs" "$code")" = code=true ] || fail "a change of the source runs only the documentation tests"
[ "$(needs "$start" "$code")" = code=true ] || fail "a source change hidden between documentation changes is missed"
[ "$(needs 0000000000000000000000000000000000000000 "$readme")" = code=true ] || fail "a new branch is not tested"
[ "$(needs "$code" "$readme")" = code=true ] || fail "a rewritten history is not tested"
[ "$(needs 1111111111111111111111111111111111111111 "$readme")" = code=true ] || fail "an unknown base is not tested"

echo "release publishing integration test passed"
