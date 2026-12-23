#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The way of an administrator from a server without a backup to a restore on a
# new machine, and the commands that look after a server in between.

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo 'Approved temporary volume unavailable' >&2; exit 1; }
case "${TMPDIR:-}" in "$test_root_parent"/*) ;; *) echo 'Explicit approved TMPDIR required' >&2; exit 1 ;; esac
test_root=$(mktemp -d "$test_root_parent/ckb.XXXXXX")
trap 'rm -rf "$test_root"' EXIT HUP INT TERM
mkdir "$test_root/tmp" "$test_root/repos" "$test_root/hooks" "$test_root/etc" "$test_root/new-repos"
mkdir -m 0700 "$test_root/state" "$test_root/backups" "$test_root/second" "$test_root/new-state"
TMPDIR="$test_root/tmp"
GIT_CONFIG_GLOBAL=/dev/null
GIT_CONFIG_NOSYSTEM=1
GIT_AUTHOR_NAME='Backup Tests'
GIT_AUTHOR_EMAIL=tests@example.test
GIT_COMMITTER_NAME='Backup Tests'
GIT_COMMITTER_EMAIL=tests@example.test
export TMPDIR GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL

fail() { echo "backup integration: $*" >&2; exit 1; }
contains() { case "$1" in *"$2"*) ;; *) fail "expected '$2' in: $1" ;; esac; }
lacks() { case "$1" in *"$2"*) fail "did not expect '$2' in: $1" ;; esac; }
# admin EXPECTED-STATUS ARGUMENTS...: the output is in $output
admin() {
  expected=$1
  shift
  set +e
  output=$("$CKGIT_ADMIN" "$@" --config "$config" 2>&1 </dev/null)
  result=$?
  set -e
  [ "$result" -eq "$expected" ] || fail "ckgit-admin $* ended with $result instead of $expected: $output"
}
push() {  # push REFSPEC...
  CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=laptop CKGIT_PROJECT_NAME=alpha \
    CKGIT_REPOSITORY_ROOT="$test_root/repos" git -C "$test_root/work" push -q "$test_root/repos/alpha.git" "$@"
}
commit() {
  date +%s%N >>"$test_root/work/file"
  git -C "$test_root/work" add file
  git -C "$test_root/work" commit -q -m "$1"
}

cp "$CKGIT_POST_RECEIVE" "$test_root/hooks/post-receive"
chmod 0755 "$test_root/hooks/post-receive"
config="$test_root/etc/server.ini"
printf 'schema_version=1\nrepo_root=%s\nstate_root=%s\ncontrol_socket=%s\nhook_directory=%s\n' \
  "$test_root/repos" "$test_root/state" "$test_root/no-daemon.sock" "$test_root/hooks" >"$config"
printf 'restrict ssh-ed25519 AAAA laptop\n' >"$test_root/etc/authorized_keys"
printf -- '-----BEGIN OPENSSH PRIVATE KEY-----\nx\n-----END OPENSSH PRIVATE KEY-----\n' >"$test_root/etc/backup_key"
chmod 0600 "$test_root/etc/backup_key"
admin 0 create alpha
# What the daemon does when it starts.
admin 0 adopt-repo-root --yes
contains "$output" 'Every project this server knows is there'
git init -q --initial-branch=main "$test_root/work"
commit one
push main

# A push is on the disk before the client hears of its success: the objects,
# the ref, and the directories in which their names are.
if command -v strace >/dev/null 2>&1; then
  printf '#!/bin/sh\nexec strace -f -y -e trace=fsync,fdatasync -o "%s" git-receive-pack "$@"\n' "$test_root/trace" >"$test_root/receive-pack"
  chmod 0755 "$test_root/receive-pack"
  commit traced
  CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=laptop CKGIT_PROJECT_NAME=alpha CKGIT_REPOSITORY_ROOT="$test_root/repos" \
    git -C "$test_root/work" push -q --receive-pack="$test_root/receive-pack" "$test_root/repos/alpha.git" HEAD:refs/heads/topic/traced
  trace=$(cat "$test_root/trace")
  object=$(git -C "$test_root/work" rev-parse HEAD | cut -c1-2)
  contains "$trace" '/tmp_obj_'
  for path in refs/heads/topic/traced.lock refs/heads/topic refs/heads "objects/$object" objects; do
    contains "$trace" "$path>)"
  done
else
  echo 'backup integration: strace is not installed; the order of a push on the disk was not looked at'
fi

# Without a place for backups the doctor says so, and nothing pretends to work.
admin 1 backup
contains "$output" 'backup_root is not set'
admin 3 doctor
contains "$output" 'No backup is configured'
contains "$output" 'does not answer'
admin 0 backup status
contains "$output" 'No scheduled backup'

printf 'backup_root=%s\nbackup_copy_to=%s\n' "$test_root/backups" "$test_root/second" >>"$config"
admin 0 backup
contains "$output" 'is complete: 1 project(s)'
contains "$output" 'the second copy of'
first=$(ls "$test_root/backups" | grep Z)
admin 0 backup status
contains "$output" "$first"
admin 0 backup status --json
contains "$output" '"failing":false'
contains "$output" "\"backups\":[\"$first\"]"
admin 3 doctor --json
contains "$output" '"id":"backup","severity":"ok"'
contains "$output" '"id":"backup.copy","severity":"ok"'

# The configuration of the server is in the backup, a private key never is.
cmp "$config" "$test_root/backups/$first/server/server.ini" || fail 'server.ini is not in the backup'
cmp "$test_root/etc/authorized_keys" "$test_root/backups/$first/server/authorized_keys" || fail 'authorized_keys is not in the backup'
[ ! -e "$test_root/backups/$first/server/backup_key" ] || fail 'a private key went into the backup'
[ -z "$(find "$test_root/backups/$first" "$test_root/second/$first" -perm -0040 -o -perm -0004)" ] || fail 'others can read the backup'

# A day of work, with a release and a deleted branch.
commit two
push main 'HEAD:refs/heads/old-idea' 'HEAD:refs/tags/v1'
tip=$(git -C "$test_root/work" rev-parse HEAD)
mkdir -p "$test_root/state/releases/alpha/v1"
chmod 0700 "$test_root/state/releases" "$test_root/state/releases/alpha" "$test_root/state/releases/alpha/v1"
printf 'asset\n' >"$test_root/state/releases/alpha/v1/asset"
chmod 0600 "$test_root/state/releases/alpha/v1/asset"
admin 2 delete-ref alpha
admin 2 delete-ref alpha --branch old-idea --tag v1
admin 1 delete-ref alpha --branch main --yes
contains "$output" 'default branch'
admin 1 delete-ref alpha --branch nothing --yes
admin 0 delete-ref alpha --branch old-idea
contains "$output" 'Preview only'
git -C "$test_root/repos/alpha.git" rev-parse -q --verify refs/heads/old-idea >/dev/null || fail 'a preview deleted the branch'
admin 0 delete-ref alpha --branch old-idea --yes
git -C "$test_root/repos/alpha.git" rev-parse -q --verify refs/heads/old-idea >/dev/null && fail 'the branch is still there'
lacks "$(git ls-remote "$test_root/repos/alpha.git")" 'refs/ckgit'
admin 0 deleted-refs alpha
contains "$output" "$tip  old-idea"
admin 0 deleted-refs alpha --json
contains "$output" '"ref":"refs/heads/old-idea"'
admin 0 restore-ref alpha --branch old-idea --as revived
[ "$(git -C "$test_root/repos/alpha.git" rev-parse refs/heads/revived)" = "$tip" ] || fail 'the branch did not come back'
admin 0 delete-ref alpha --tag v1 --dry-run --yes
contains "$output" 'release of this tag'
[ -e "$test_root/state/releases/alpha/v1/asset" ] || fail 'a preview deleted the release'
admin 0 delete-ref alpha --tag v1 --yes
[ ! -e "$test_root/state/releases/alpha/v1" ] || fail 'the release of a deleted tag stayed'
for kind in branch-deleted branch-restored tag-deleted; do
  contains "$(cat "$test_root/state/events/events.log")" "$kind"
done

admin 0 backup
second=$(ls "$test_root/backups" | grep Z)
"$CKGIT_ADMIN" verify-backup "$test_root/second/$second" >/dev/null || fail 'the second copy is not a backup'
admin 0 backup --verify
contains "$output" 'reading back'
admin 0 backup --trust-clock
admin 0 backup status --json
contains "$output" '"clock_doubt":"","missing_projects":[]'

# A repository disappears although nobody removed the project: it is named
# everywhere, stays in the backups, and comes back from there.
admin 0 create lost
CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=laptop CKGIT_PROJECT_NAME=lost CKGIT_REPOSITORY_ROOT="$test_root/repos" \
  git -C "$test_root/work" push -q "$test_root/repos/lost.git" main
admin 0 backup
rm -rf "$test_root/repos/lost.git"
admin 1 backup
contains "$output" 'lost: its repository is gone'
admin 1 backup status
contains "$output" '  lost'
admin 1 backup status --json
contains "$output" '"missing_projects":["lost"]'
admin 3 doctor
contains "$output" 'remove-project: lost.'
newest=$(ls "$test_root/backups" | grep Z | tail -n 1)
[ -d "$test_root/backups/$newest/repositories/lost.git" ] || fail 'the last copy of a lost project is not in the newest backup'
admin 2 restore-project lost --from "$test_root/backups/$newest" --name other
admin 0 restore-project lost --from "$test_root/backups/$newest"
contains "$output" 'Preview only'
[ ! -e "$test_root/repos/lost.git" ] || fail 'a preview restored the project'
admin 0 restore-project lost --from "$test_root/backups/$newest" --yes
[ "$(git -C "$test_root/repos/lost.git" rev-parse main)" = "$(git -C "$test_root/work" rev-parse main)" ] || fail 'the lost project did not come back'
admin 0 backup
rm -rf "$test_root/repos/lost.git"
admin 0 remove-project lost --dry-run
contains "$output" 'is gone already'
admin 0 remove-project lost --yes
contains "$output" 'Removed the metadata of lost'
admin 0 backup
admin 1 remove-project lost --yes

# Integrity of the repositories themselves.
admin 0 check-repositories
contains "$output" 'alpha: intact'
admin 1 check-repositories nothing
admin 2 check-repositories --minutes 0
git -C "$test_root/repos/alpha.git" repack -a -d -q
pack=$(ls "$test_root/repos/alpha.git/objects/pack/"*.pack)
cp "$pack" "$test_root/pack"
chmod 0600 "$pack"
printf 'XXXX' | dd of="$pack" bs=1 seek=40 conv=notrunc 2>/dev/null
admin 1 check-repositories alpha
contains "$output" 'alpha: damaged'
admin 3 doctor
contains "$output" 'integrity'
# A damaged repository does not cost its last good copy, and the failure shows.
admin 0 backup status
commit three
cp "$test_root/pack" "$pack"
push main
admin 0 check-repositories alpha

# The disk with the repositories is not mounted: nothing is backed up or
# deleted, and the doctor knows why.
mv "$test_root/repos" "$test_root/repos-away"
mkdir "$test_root/repos"
admin 1 backup
contains "$output" 'is missing'
admin 3 doctor
contains "$output" 'adopt-repo-root'
admin 0 adopt-repo-root
contains "$output" '  alpha'
contains "$output" 'Preview only'
rmdir "$test_root/repos"
mv "$test_root/repos-away" "$test_root/repos"
admin 0 adopt-repo-root
contains "$output" 'already known'
mkdir -m 0700 "$test_root/state/secrets"
printf 'password\n' >"$test_root/state/secrets/notify.ini"
printf 'password\n' >"$test_root/state/secrets/mirror-alpha.key"
chmod 0600 "$test_root/state/secrets/notify.ini" "$test_root/state/secrets/mirror-alpha.key"
admin 0 backup

# Everything burned down except for the second copy.
newest=$(ls "$test_root/second" | grep Z | tail -n 1)
refs_before=$(git -C "$test_root/repos/alpha.git" for-each-ref)
sed -e "s#$test_root/repos#$test_root/new-repos#; s#$test_root/state#$test_root/new-state#" "$config" >"$test_root/new.ini"
rm -rf "$test_root/repos" "$test_root/state" "$test_root/backups"
mkdir -m 0700 "$test_root/new-state/runtime" "$test_root/new-state/ci" "$test_root/new-state/ci/spool" \
  "$test_root/new-state/outbox" "$test_root/new-state/secrets"
printf 'targets\n' >"$test_root/new-state/secrets/notify.ini"
chmod 0600 "$test_root/new-state/secrets/notify.ini"
config="$test_root/new.ini"
admin 0 restore-backup "$test_root/second/$newest" --dry-run
[ ! -e "$test_root/new-repos/alpha.git" ] || fail 'a preview restored something'
if grep -rq password "$test_root/second"; then fail 'a credential is in the backup'; fi
admin 0 restore-backup "$test_root/second/$newest" --yes
contains "$output" "$test_root/second/$newest/server"
contains "$output" 'set them up again'
contains "$output" '  mirror-alpha.key'
case "$output" in *'  notify.ini'*) fail 'a credential that is there again was called missing' ;; esac
[ "$(git -C "$test_root/new-repos/alpha.git" for-each-ref)" = "$refs_before" ] || fail 'the restored refs differ'
[ -e "$test_root/new-state/events/events.log" ] || fail 'the restored server has no events'
contains "$(git -C "$test_root/new-repos/alpha.git" config --list --local)" 'transfer.hiderefs=refs/ckgit'
admin 1 restore-backup "$test_root/second/$newest" --yes
contains "$output" "$test_root/new-state/"

echo 'backup integration: all checks passed'
