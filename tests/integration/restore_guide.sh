#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Restores a server exactly as docs/operations/03-backup-and-recovery.md says:
# the commands are taken from its section "Restore a server" and run one after
# the other, on a machine whose services have really been running. Only what a
# test may not do is replaced: sudo, systemctl, ssh, and the owner of a file.

set -eu
. "$(dirname "$0")/stop_process.sh"
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo 'Approved temporary volume unavailable' >&2; exit 1; }
case "${TMPDIR:-}" in "$test_root_parent"/*) ;; *) echo 'Explicit approved TMPDIR required' >&2; exit 1 ;; esac
: "${CKGIT_ADMIN:?}" "${CKGIT_HOSTINGD:?}" "${CK_CI_RUNNER:?}" "${CK_PAGES:?}" "${CK_OUTBOX:?}" "${CKGIT_POST_RECEIVE:?}"
guide=$(cd "$(dirname "$0")/../.." && pwd)/docs/operations/03-backup-and-recovery.md
services='ck-git-hosting ck-ci-runner ck-pages ck-outbox'

root=$(mktemp -d "$test_root_parent/ckg.XXXXXX")
cleanup() {
  for file in "$root"/run/*.pid; do [ ! -f "$file" ] || stop_process "$(cat "$file")" || true; done
  rm -rf "$root"
}
trap cleanup EXIT HUP INT TERM
fail() {
  echo "restore guide: $*" >&2
  for log in "$root"/run/*.log; do [ ! -f "$log" ] || sed "s|^|$(basename "$log"): |" "$log" >&2; done
  exit 1
}
contains() { case "$1" in *"$2"*) ;; *) fail "expected '$2' in: $1" ;; esac; }

mkdir "$root/bin" "$root/run" "$root/tmp" "$root/hooks" "$root/disk"
mkdir -m 0700 "$root/nas"
TMPDIR="$root/tmp"
GIT_CONFIG_GLOBAL=/dev/null
GIT_CONFIG_NOSYSTEM=1
GIT_AUTHOR_NAME='Restore Tests'
GIT_AUTHOR_EMAIL=tests@example.test
GIT_COMMITTER_NAME='Restore Tests'
GIT_COMMITTER_EMAIL=tests@example.test
RESTORE_ROOT=$root
STOP_PROCESS=$(cd "$(dirname "$0")" && pwd)/stop_process.sh
export TMPDIR GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL \
  RESTORE_ROOT STOP_PROCESS CKGIT_ADMIN CKGIT_HOSTINGD CK_CI_RUNNER CK_PAGES CK_OUTBOX

cp "$CKGIT_POST_RECEIVE" "$root/hooks/post-receive"
chmod 0755 "$root/hooks/post-receive"
cat >"$root/bin/sudo" <<'SH'
#!/bin/sh
[ "$1" != -u ] || shift 2
exec "$@"
SH
cat >"$root/bin/ckgit-admin" <<'SH'
#!/bin/sh
exec "$CKGIT_ADMIN" "$@"
SH
# The remote machine is this one.
cat >"$root/bin/ssh" <<'SH'
#!/bin/sh
[ "$1" = backup@nas.example ] || exit 255
exec sh -c "$2"
SH
cat >"$root/bin/install" <<'SH'
#!/bin/sh
for argument; do
  shift
  case "$argument" in -o | -g) skip=1 ;; *) [ -n "${skip:-}" ] || set -- "$@" "$argument"; skip='' ;; esac
done
PATH=/usr/bin:/bin exec install "$@"
SH
# Starts the programs of the units with their command lines, and returns when
# they are at work.
cat >"$root/bin/systemctl" <<'SH'
#!/bin/sh
set -eu
. "$STOP_PROCESS"
config=$RESTORE_ROOT/etc/server.ini
state=$(sed -n 's/^state_root=//p' "$config")
socket=$(sed -n 's/^control_socket=//p' "$config")
verb=$1
shift
units=$*
for unit in $units; do
  pid=$RESTORE_ROOT/run/$unit.pid log=$RESTORE_ROOT/run/$unit.log
  if [ "$verb" = stop ]; then
    stop_process "$(cat "$pid")"
    rm "$pid"
    continue
  fi
  [ "$verb" = start ] || { echo "systemctl $verb is not expected" >&2; exit 1; }
  umask 0077
  touch "$RESTORE_ROOT/run/started"
  sleep 1
  case "$unit" in
    ck-git-hosting) set -- "$CKGIT_HOSTINGD" --config "$config" ;;
    ck-ci-runner) set -- "$CK_CI_RUNNER" serve --config "$config" ;;
    ck-pages) set -- "$CK_PAGES" serve --config "$config" ;;
    ck-outbox) set -- "$CK_OUTBOX" serve --config "$config" ;;
    *) echo "unknown unit $unit" >&2; exit 1 ;;
  esac
  "$@" >"$log" 2>&1 &
  echo "$!" >"$pid"
  attempt=0
  until case "$unit" in
      ck-git-hosting) [ -S "$socket" ] ;;
      # It has asked for work, looked at the schedules, and reported itself.
      ck-ci-runner) [ -s "$state/ci/runners/primary.seen" ] && [ -s "$state/ci/schedule.ini" ] &&
        [ -n "$(find "$state/runtime" -name 'ck-ci-runnerd*' -newer "$RESTORE_ROOT/run/started")" ] ;;
      ck-pages) grep -q '^ck-pagesd: pages ready on ' "$log" ;;
      ck-outbox) grep -q '^ck-outboxd: ready$' "$log" ;;
    esac; do
    process_running "$(cat "$pid")" || { echo "$unit ended" >&2; cat "$log" >&2; exit 1; }
    attempt=$((attempt + 1))
    [ "$attempt" -lt 600 ] || { echo "$unit did not become ready" >&2; exit 1; }
    sleep .1
  done
done
SH
cat >"$root/bin/tell" <<'SH'
#!/bin/sh
exec cat >/dev/null
SH
chmod 0755 "$root/bin/"*
PATH="$root/bin:$PATH"

# server NAME: an installation with its own directories, in the usual place.
server() {
  mkdir "$root/$1" "$root/$1/repos" "$root/$1/build"
  mkdir -m 0700 "$root/$1/state" "$root/$1/pages"
  mkdir -p "$root/etc"
  cat >"$root/etc/server.ini" <<INI
schema_version=1
repo_root=$root/$1/repos
state_root=$root/$1/state
control_socket=$root/$1/s
hook_directory=$root/hooks
pages_root=$root/$1/pages
pages_http_port=0
ci_build_root=$root/$1/build
ci_allow_degraded=true
INI
  # Without a target for messages, ck-outbox has nothing to do and ends.
  mkdir -m 0700 "$root/$1/state/secrets"
  printf 'schema_version=1\n[target owner]\ntype=command\ncommand=%s\n' "$root/bin/tell" >"$root/$1/state/secrets/notify.ini"
  chmod 0600 "$root/$1/state/secrets/notify.ini"
}
push() {  # push PROJECT REFSPEC...
  project=$1
  shift
  CKGIT_STATE_ROOT="$root/old/state" CKGIT_CLIENT_ID=laptop CKGIT_PROJECT_NAME=$project CKGIT_REPOSITORY_ROOT="$root/old/repos" \
    git -C "$root/work" push -q "$root/old/repos/$project.git" "$@"
}

# The old server at work, with a second copy of its backups elsewhere.
server old
printf 'restrict ssh-ed25519 AAAA laptop\n' >"$root/etc/authorized_keys"
systemctl start $services
git init -q --initial-branch=main "$root/work"
for project in alpha beta; do
  ckgit-admin create "$project" --config "$root/etc/server.ini" >/dev/null
  echo "$project" >"$root/work/file"
  git -C "$root/work" add file
  git -C "$root/work" commit -q -m "$project"
  push "$project" main main:refs/tags/v1
done
ckgit-admin ci enable alpha --config "$root/etc/server.ini" >/dev/null
mkdir -m 0700 "$root/old/backups"
printf 'backup_root=%s\nbackup_copy_to=%s\n' "$root/old/backups" "$root/nas" >>"$root/etc/server.ini"
ckgit-admin backup --config "$root/etc/server.ini" >"$root/run/backup.log" 2>&1 || fail 'the old server could not be backed up'
set_name=$(ls "$root/nas" | grep 'Z$')
for project in alpha beta; do git -C "$root/old/repos/$project.git" for-each-ref >"$root/run/$project.refs"; done
events=$(cat "$root/old/state/events/events.log")
systemctl stop $services
# It burns down; what is left is the second copy.
rm -rf "$root/old" "$root/etc"

# "Install ck-git-hosting on the new machine": its services start at once.
server new
systemctl start $services
[ -n "$(find "$root/new/state" -type f ! -path '*/runtime/*' ! -path '*/outbox/*' ! -path '*/secrets/*')" ] || fail 'the services left nothing behind; this test proves nothing'

# The numbered commands of the guide.
awk -v out="$root/run/step" '
  /^## / { inside = ($0 == "## Restore a server") }
  inside && /^ *```sh$/ { reading = 1; ++count; next }
  /^ *```$/ { reading = 0 }
  reading { sub(/^   /, ""); print >(out count ".sh") }
' "$guide"
steps=0
for step in "$root"/run/step*.sh; do
  steps=$((steps + 1))
  sed -e "s#/etc/ck-git-hosting#$root/etc#g; s#/mnt/backup#$root/disk#g; s#/volume1/ckgit-backup#$root/nas#g; s#20260105T013000Z#$set_name#g" \
    "$step" >"$step.run"
  # The scratch directory itself may be below one of these, as in a CI job.
  if sed "s#$root/##g" "$step.run" | grep -q '/etc/ck\|/mnt/\|/volume1/\|/var/lib'; then fail "a path of the guide was not replaced: $(cat "$step.run")"; fi
  # The doctor ends with 1 or higher when it finds anything, and this machine
  # is no complete installation; what it says is looked at below.
  sed 's/^\(sudo .*ckgit-admin doctor .*\)$/\1 || true/' "$step.run" >"$step.checked"
  sh -eu "$step.checked" >"$root/run/output" 2>&1 || fail "step $steps of the guide failed: $(cat "$step.run"; cat "$root/run/output")"
done
[ "$steps" -eq 4 ] || fail "the guide has $steps blocks of commands instead of 4; look at this test"

for project in alpha beta; do
  git -C "$root/new/repos/$project.git" for-each-ref | cmp - "$root/run/$project.refs" || fail "the refs of $project differ"
done
contains "$(cat "$root/new/state/events/events.log")" "$events"
contains "$(ckgit-admin ci status alpha --config "$root/etc/server.ini")" 'enabled'
cmp "$root/disk/fetched/$set_name/server/authorized_keys" "$root/etc/authorized_keys" || fail 'the devices were not let in again'
for unit in $services; do process_running "$(cat "$root/run/$unit.pid")" || fail "$unit does not run after the restore"; done
report=$(ckgit-admin doctor --json --config "$root/etc/server.ini" 2>&1 || true)
for id in repo_root state_root metadata.consistency metadata.events daemon; do
  contains "$report" "\"id\":\"$id\",\"severity\":\"ok\""
done
# Everything works on: the restored server is backed up in its turn.
mkdir -m 0700 "$root/new/backups"
printf 'backup_root=%s\n' "$root/new/backups" >>"$root/etc/server.ini"
ckgit-admin backup --config "$root/etc/server.ini" >"$root/run/backup.log" 2>&1 || fail 'the restored server could not be backed up'

# A server with records is never overwritten, and the message names the first.
if output=$(ckgit-admin restore-backup "$root/disk/fetched/$set_name" --config "$root/etc/server.ini" --yes 2>&1); then
  fail 'a second restore went over the first'
fi
contains "$output" "$root/new/state/"
[ -f "$root/new/state/secrets/notify.ini" ] || fail 'the restore took the settings for messages away'
systemctl stop $services

echo 'restore guide: all checks passed'
