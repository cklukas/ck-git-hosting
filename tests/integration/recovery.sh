#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo 'Approved temporary volume unavailable' >&2; exit 1; }
case "${TMPDIR:-}" in "$test_root_parent"/*) ;; *) echo 'Explicit approved TMPDIR required' >&2; exit 1 ;; esac
test_root=$(mktemp -d "$test_root_parent/ckr.XXXXXX")
trap 'rm -rf "$test_root"' EXIT HUP INT TERM
mkdir "$test_root/tmp" "$test_root/repos" "$test_root/state" "$test_root/hooks" \
  "$test_root/restore-repos" "$test_root/restore-state" "$test_root/template"
chmod 0700 "$test_root/state" "$test_root/restore-state"
TMPDIR="$test_root/tmp"
GIT_CONFIG_GLOBAL=/dev/null
GIT_CONFIG_NOSYSTEM=1
GIT_TEMPLATE_DIR="$test_root/template"
GIT_AUTHOR_NAME='Recovery Tests'
GIT_AUTHOR_EMAIL=tests@example.test
GIT_COMMITTER_NAME='Recovery Tests'
GIT_COMMITTER_EMAIL=tests@example.test
export TMPDIR GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM GIT_TEMPLATE_DIR \
  GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL

fail() { echo "recovery integration: $*" >&2; exit 1; }
contains() { case "$1" in *"$2"*) ;; *) fail "expected '$2' in: $1" ;; esac; }
capture() {
  set +e
  "$@" >"$test_root/out" 2>"$test_root/err"
  command_status=$?
  set -e
  command_output=$(cat "$test_root/out" "$test_root/err")
}
succeeded() { [ "$command_status" -eq 0 ] || fail "command failed: $command_output"; }
rejected() { [ "$command_status" -ne 0 ] || fail "unsafe recovery unexpectedly succeeded: $command_output"; }
admin() { "$CKGIT_ADMIN" "$@" --repo-root "$test_root/repos" --state-root "$test_root/state"; }
target() { "$CKGIT_ADMIN" "$@" --config "$test_root/target.ini"; }
refs() { git -C "$1" for-each-ref --format='%(refname) %(objectname)' | sort; }
printf '#!/bin/sh\nexit 0\n' >"$test_root/hooks/post-receive"
chmod 0700 "$test_root/hooks/post-receive"
printf 'schema_version=1\nrepo_root=%s\nstate_root=%s\ncontrol_socket=%s\nhook_directory=%s\n' \
  "$test_root/restore-repos" "$test_root/restore-state" "$test_root/no-daemon.sock" "$test_root/hooks" >"$test_root/target.ini"

for verb in backup verify-backup restore-backup trash restore-project; do
  capture "$CKGIT_ADMIN" "$verb" --help
  succeeded
  contains "$command_output" "$verb"
  contains "$command_output" --dry-run
done
"$CKGIT_ADMIN" create alpha --repo-root "$test_root/repos" >/dev/null
"$CKGIT_ADMIN" create empty --repo-root "$test_root/repos" --default-branch future >/dev/null
git init -q --initial-branch=main "$test_root/seed"
printf 'initial\n' >"$test_root/seed/README.md"
git -C "$test_root/seed" add README.md
git -C "$test_root/seed" -c commit.gpgSign=false commit -q -m initial
first=$(git -C "$test_root/seed" rev-parse HEAD)
git -C "$test_root/seed" tag -a release/v1 -m release
git -C "$test_root/seed" branch feature/one
git -C "$test_root/seed" update-ref refs/archive/retained "$first"
git -C "$test_root/seed" push -q --mirror "$test_root/repos/alpha.git"
git -C "$test_root/repos/alpha.git" symbolic-ref refs/heads/current refs/heads/main
original_refs=$(refs "$test_root/repos/alpha.git")

# Reachability from detached HEAD is part of the backup contract even when no
# branch or tag points at that extra commit.
"$CKGIT_ADMIN" create detached --repo-root "$test_root/repos" >/dev/null
git -C "$test_root/seed" push -q "$test_root/repos/detached.git" main
detached=$(git -C "$test_root/repos/detached.git" commit-tree "$first^{tree}" -p "$first" -m 'Detached hosted HEAD')
printf '%s\n' "$detached" >"$test_root/repos/detached.git/HEAD"

# BKP-01: live server runtime status (even at 0755) and v2 CI groups/dependencies
# must not break backup; ephemeral runtime/ is excluded from the backup.
mkdir -p "$test_root/state/runtime" "$test_root/state/ci/groups" "$test_root/state/ci/dependencies/alpha"
chmod 0755 "$test_root/state/runtime"
printf 'version=0.11.0\npid=1\nstarted=1\n' >"$test_root/state/runtime/ck-git-hostingd.txt"
chmod 0644 "$test_root/state/runtime/ck-git-hostingd.txt"
# Neither must queued work for other machines or the credentials for it.
mkdir -m 0700 "$test_root/state/outbox" "$test_root/state/outbox/messages" "$test_root/state/secrets"
printf 'token=must-stay-here\n' >"$test_root/state/secrets/notify.ini"
chmod 0600 "$test_root/state/secrets/notify.ini"
chmod 0700 "$test_root/state/ci" "$test_root/state/ci/groups" "$test_root/state/ci/dependencies" "$test_root/state/ci/dependencies/alpha"
printf 'schema_version=1\n' >"$test_root/state/ci/groups/00000000000000000001-abcdabcd.ini"
chmod 0600 "$test_root/state/ci/groups/00000000000000000001-abcdabcd.ini"

# Read-only previews validate before asking to write. Piped invocation without
# --yes remains a preview, and --dry-run always wins over --yes.
capture admin backup --output "$test_root/backup" --dry-run --yes
succeeded
contains "$command_output" 'Would back up 3 project(s)'
[ ! -e "$test_root/backup" ] || fail 'dry run created backup'
capture admin backup --output "$test_root/backup"
succeeded
contains "$command_output" 'use --yes'
[ ! -e "$test_root/backup" ] || fail 'redirected input authorized backup'
capture admin backup --output "$test_root/backup" --yes
succeeded
contains "$command_output" 'verified and saved'
[ ! -e "$test_root/backup/state/outbox" ] && [ ! -e "$test_root/backup/state/secrets" ] ||
  fail 'credentials or queued outgoing work went into the backup'
# Remove the synthetic backup-only group fixture before live remove-project tests
# so removeProjectCi parses only real CI state (we test CI cleanup error surfacing below).
rm -f "$test_root/state/ci/groups/00000000000000000001-abcdabcd.ini"
capture "$CKGIT_ADMIN" verify-backup "$test_root/backup"
succeeded
contains "$command_output" '3 project(s)'
[ "$(refs "$test_root/backup/repositories/alpha.git")" = "$original_refs" ] || fail 'backup lost branches/tags/custom refs'
[ "$(git -C "$test_root/backup/repositories/alpha.git" symbolic-ref refs/heads/current)" = refs/heads/main ] || fail 'backup lost symbolic ref identity'
[ "$(git -C "$test_root/backup/repositories/detached.git" rev-parse HEAD)" = "$detached" ] || fail 'backup lost detached HEAD'
[ "$(git -C "$test_root/backup/repositories/empty.git" symbolic-ref HEAD)" = refs/heads/future ] || fail 'backup lost unborn HEAD'
cmp "$test_root/repos/alpha.git/config" "$test_root/backup/configs/alpha.config" || fail 'original config not preserved'
capture admin backup --output "$test_root/backup" --yes
rejected
contains "$command_output" 'already exists'

capture target restore-backup "$test_root/backup" --dry-run --yes
succeeded
[ ! -e "$test_root/restore-repos/alpha.git" ] || fail 'restore preview wrote repository'
capture target restore-backup "$test_root/backup" --yes
succeeded
[ "$(refs "$test_root/restore-repos/alpha.git")" = "$original_refs" ] || fail 'restore lost refs'
[ "$(git -C "$test_root/restore-repos/alpha.git" symbolic-ref refs/heads/current)" = refs/heads/main ] || fail 'restore lost symbolic ref identity'
[ "$(git -C "$test_root/restore-repos/detached.git" rev-parse HEAD)" = "$detached" ] || fail 'restore lost detached HEAD'
[ "$(git -C "$test_root/restore-repos/alpha.git" config core.hooksPath)" = "$test_root/hooks" ] || fail 'target hooks not installed'
[ "$(git -C "$test_root/restore-repos/alpha.git" config receive.denyNonFastForwards)" = true ] || fail 'receive safety not reinstated'
[ -z "$(git -C "$test_root/restore-repos/alpha.git" remote)" ] || fail 'restored repository has source mirror remote'
capture target restore-backup "$test_root/backup" --yes
rejected
[ "$(refs "$test_root/restore-repos/alpha.git")" = "$original_refs" ] || fail 'collision overwrote repository'

# Verification refuses tampering and missing objects, without reaching a
# restore destination. The source backup remains usable after each fixture.
cp -R "$test_root/backup" "$test_root/tampered"
printf 'tampered\n' >>"$test_root/tampered/configs/alpha.config"
capture "$CKGIT_ADMIN" verify-backup "$test_root/tampered"
rejected
contains "$command_output" 'manifest'
cp -R "$test_root/backup" "$test_root/missing-objects"
rm -rf "$test_root/missing-objects/repositories/alpha.git/objects"
capture "$CKGIT_ADMIN" verify-backup "$test_root/missing-objects"
rejected
ln -s "$test_root/backup" "$test_root/backup-link"
capture "$CKGIT_ADMIN" verify-backup "$test_root/backup-link"
rejected
capture admin backup --output "$test_root/repos/nested-backup" --yes
rejected
[ ! -e "$test_root/repos/nested-backup" ] || fail 'backup wrote inside source root'

# Trash remains a Git-only recovery copy. Its basename is accepted through
# '--' even when a valid project name resembles an option.
capture admin remove-project alpha
succeeded
contains "$command_output" 'Preview only; use --yes'
[ -d "$test_root/repos/alpha.git" ] || fail 'preview without --yes removed the repository'
capture admin remove-project alpha --yes
succeeded
entry=$(basename "$(find "$test_root/repos/.trash" -mindepth 1 -maxdepth 1 -type d -name 'alpha.git.*')")
capture admin trash list
succeeded
contains "$command_output" "$entry"
capture admin restore-project "$entry" --dry-run
succeeded
contains "$command_output" 'retained trash copy'
[ ! -e "$test_root/repos/alpha.git" ] || fail 'trash preview recreated repository'
capture admin restore-project "$entry" --yes --hook-directory "$test_root/hooks"
succeeded
contains "$command_output" 'no metadata recreated'
[ "$(refs "$test_root/repos/alpha.git")" = "$original_refs" ] || fail 'trash recovery lost refs'
[ -d "$test_root/repos/.trash/$entry" ] || fail 'trash recovery discarded retained copy'
[ ! -e "$test_root/state/checkouts/alpha" ] || fail 'trash recovery recreated checkout metadata'
capture admin restore-project "$entry" --yes
rejected

"$CKGIT_ADMIN" create --config --repo-root "$test_root/repos" >/dev/null
capture admin remove-project --config --yes
succeeded
dash_entry=$(basename "$(find "$test_root/repos/.trash" -mindepth 1 -maxdepth 1 -type d -name '--config.git.*')")
capture "$CKGIT_ADMIN" restore-project --repo-root "$test_root/repos" --state-root "$test_root/state" --yes -- "$dash_entry"
succeeded
[ -d "$test_root/repos/--config.git" ] || fail 'option-like project could not be restored'
capture "$CKGIT_ADMIN" verify-backup "$test_root/backup"
succeeded
[ ! -e "$test_root/backup/state/runtime" ] || fail 'ephemeral runtime directory was copied into backup'
[ -f "$test_root/backup/state/ci/groups/00000000000000000001-abcdabcd.ini" ] || fail 'ci/groups missing from backup'
capture "$CKGIT_ADMIN" verify-backup "$test_root/backup" --allow-legacy-fsck
succeeded
contains "$command_output" 'warning: --allow-legacy-fsck enabled'

# CLI-06 & CLI-09: admin strictness, -- handling, nonexistent checks, --pages-root,
# O_NOFOLLOW public keys, and --help/--version scoping.
capture admin remove-project nosuch
rejected
case "$command_output" in
  *'Preview only'*) fail 'remove-project prompted/previewed before checking project existence' ;;
esac
mkdir -p "$test_root/pages/-dashproj"
printf 'hi\n' > "$test_root/pages/-dashproj/index.html"
"$CKGIT_ADMIN" create --repo-root "$test_root/repos" -- -dashproj >/dev/null
"$CKGIT_ADMIN" ci enable --repo-root "$test_root/repos" --state-root "$test_root/state" -- -dashproj >/dev/null
capture "$CKGIT_ADMIN" ci enable --repo-root "$test_root/repos" --state-root "$test_root/state" nosuch
rejected
capture "$CKGIT_ADMIN" ci enable --state-root "$test_root/state" alpha extra
rejected
capture "$CKGIT_ADMIN" ci log alpha 00000000000000000001-abcd1234 1abc --state-root "$test_root/state"
rejected
capture "$CKGIT_ADMIN" runner enable nosuch --state-root "$test_root/state"
rejected
[ ! -e "$test_root/state/ci/runners/nosuch.ini" ] || fail 'runner enable created nonexistent runner record'
capture "$CKGIT_ADMIN" runner list extra --state-root "$test_root/state"
rejected
capture "$CKGIT_ADMIN" runner list --shell /bin/sh --state-root "$test_root/state"
rejected
ln -s /etc/hosts "$test_root/symlink.pub"
capture "$CKGIT_ADMIN" authorized-key --client-id dev --public-key "$test_root/symlink.pub"
rejected
capture "$CKGIT_ADMIN" create --repo-root "$test_root/repos" -- --help
succeeded
[ -d "$test_root/repos/--help.git" ] || fail 'create -- --help was hijacked by global --help'
"$CKGIT_ADMIN" remove-project --repo-root "$test_root/repos" --state-root "$test_root/state" --yes -- --help >/dev/null
"$CKGIT_ADMIN" remove-project --repo-root "$test_root/repos" --state-root "$test_root/state" --pages-root "$test_root/pages" --yes -- -dashproj >/dev/null
[ ! -e "$test_root/repos/-dashproj.git" ] || fail 'remove-project -- -dashproj did not remove repo'
[ ! -e "$test_root/pages/-dashproj" ] || fail 'remove-project --pages-root did not remove pages site'

# CLI-05: ci log --follow drains step 0 tail bytes and does not reprint step 1 on finish,
# and non-follow on an active run shows the currently running step.
follow_run='00000000001727000001-abcd1234'
run_dir="$test_root/state/ci/runs/alpha/$follow_run"
mkdir -p "$run_dir/steps"
chmod 0700 "$test_root/state/ci" "$test_root/state/ci/runs" "$test_root/state/ci/runs/alpha" "$run_dir" "$run_dir/steps"
cat > "$run_dir/run.ini" <<EOF
schema_version=4
run_id=$follow_run
project=alpha
ref_hex=726566732f68656164732f6d61696e
commit=1111111111111111111111111111111111111111
status=running
started_epoch=1727000001
finished_epoch=0
heartbeat_epoch=1727000001
runner=primary
attempt=1
parent_run_id=
workflow_job=
detail_hex=
step_count=0
EOF
chmod 0600 "$run_dir/run.ini"
printf 'step0-head\n' > "$run_dir/steps/0.log"
chmod 0600 "$run_dir/steps/0.log"
"$CKGIT_ADMIN" ci log alpha "$follow_run" --follow --state-root "$test_root/state" > "$test_root/follow.out" &
follow_pid=$!
sleep 0.5
printf 'step0-tail\n' >> "$run_dir/steps/0.log"
printf 'step1-body\n' > "$run_dir/steps/1.log"
chmod 0600 "$run_dir/steps/1.log"
cat > "$run_dir/run.ini.tmp" <<EOF
schema_version=4
run_id=$follow_run
project=alpha
ref_hex=726566732f68656164732f6d61696e
commit=1111111111111111111111111111111111111111
status=running
started_epoch=1727000001
finished_epoch=0
heartbeat_epoch=1727000002
runner=primary
attempt=1
parent_run_id=
workflow_job=
detail_hex=
step_count=1
step=0,0,0,6275696c64
EOF
chmod 0600 "$run_dir/run.ini.tmp"
mv "$run_dir/run.ini.tmp" "$run_dir/run.ini"
# Non-follow on an active run with 1 completed step reads running step 1.
active_log=$("$CKGIT_ADMIN" ci log alpha "$follow_run" --state-root "$test_root/state")
contains "$active_log" 'step1-body'
sleep 0.5
cat > "$run_dir/run.ini.tmp" <<EOF
schema_version=4
run_id=$follow_run
project=alpha
ref_hex=726566732f68656164732f6d61696e
commit=1111111111111111111111111111111111111111
status=success
started_epoch=1727000001
finished_epoch=1727000003
heartbeat_epoch=1727000003
runner=primary
attempt=1
parent_run_id=
workflow_job=
detail_hex=
step_count=2
step=0,0,0,6275696c64
step=0,0,0,74657374
EOF
chmod 0600 "$run_dir/run.ini.tmp"
mv "$run_dir/run.ini.tmp" "$run_dir/run.ini"
wait "$follow_pid" || fail 'ci log --follow failed'
grep -q 'step0-head' "$test_root/follow.out" || fail 'ci log --follow missed step0-head'
grep -q 'step0-tail' "$test_root/follow.out" || fail 'ci log --follow dropped step0-tail on step transition'
[ "$(grep -c 'step1-body' "$test_root/follow.out")" -eq 1 ] || fail 'ci log --follow reprinted final step on finish'
printf 'recovery command journeys passed\n'
