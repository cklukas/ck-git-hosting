#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT

set -eu
. "$(dirname "$0")/stop_process.sh"

# The Makefile exports the approved build root (this Mac's local.mk pins it to
# /Volumes/PRO-BLADE/tmp; the portable default otherwise is TMPDIR, or /tmp);
# run standalone, this falls back the same way the Makefile itself does.
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *)
    echo "TMPDIR must be beneath $test_root_parent" >&2
    exit 1
    ;;
esac

# Unix-domain sockets have a short platform-specific path limit.  Keep this
# fixture directly under the approved temporary root instead of nesting it
# below the build directory.
test_root=$(mktemp -d "$test_root_parent/ckg.XXXXXX")
server_pid=''

cleanup() {
  test_exit=$?
  stop_process "$server_pid" || true
  if [ "$test_exit" -ne 0 ] && [ -f "$test_root/server.log" ]; then
    echo "control_socket integration failed (exit $test_exit); daemon diagnostics:" >&2
    tail -80 "$test_root/server.log" >&2
  fi
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM

"$CKGIT_ADMIN" create alpha --repo-root "$test_root" >/dev/null
"$CKGIT_ADMIN" create beta --repo-root "$test_root" >/dev/null
mkdir "$test_root/state"
chmod 0700 "$test_root/state"
mkdir "$test_root/hooks"
cp "$CKGIT_POST_RECEIVE" "$test_root/hooks/post-receive"
chmod 0755 "$test_root/hooks/post-receive"
git init --initial-branch=main -q "$test_root/work"
git -C "$test_root/work" config user.email 'tests@example.test'
git -C "$test_root/work" config user.name 'Tests'
git -C "$test_root/work" commit -q --allow-empty -m initial
git -C "$test_root/work" remote add local "$test_root/alpha.git"
git -C "$test_root/work" push -q local HEAD:refs/heads/main
git -C "$test_root/work" remote add ckgit 'ckgit@rpi4:alpha.git'
printf '%s\n' \
  'schema_version=1' \
  'client_id=mac-studio' \
  'display_name=Mac Studio' \
  'server=ckgit@rpi4' \
  'remote_name=ckgit' \
  "scan_root=$test_root" \
  'exclude=*/alpha*' \
  'public_path_mode=basename' >"$test_root/client.ini"
config_output=$("$CKGIT" config show --config "$test_root/client.ini")
case "$config_output" in
  *'client_id=mac-studio'*'scan_root='*) ;;
  *)
    echo "client configuration was not rendered" >&2
    exit 1
    ;;
esac
scan_output=$("$CKGIT" scan --config "$test_root/client.ini")
case "$scan_output" in
  *'Scanned 1 repository.') ;;
  *)
    echo "configured scan did not find the expected worktree" >&2
    exit 1
    ;;
esac
"$CKGIT_HOSTINGD" --repo-root "$test_root" --control-socket "$test_root/control.sock" \
  --state-root "$test_root/state" --hook-directory "$test_root/hooks" --http-port 0 \
  >"$test_root/server.log" 2>&1 &
server_pid=$!

attempt=0
while [ ! -S "$test_root/control.sock" ]; do
  if ! kill -0 "$server_pid" 2>/dev/null; then
    sed -n '1,80p' "$test_root/server.log" >&2
    exit 1
  fi
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 20 ]; then
    echo "control socket did not become ready" >&2
    exit 1
  fi
  sleep 1
done

attempt=0
while :; do
  http_port=$(sed -n 's/^ck-git-hostingd: loopback HTTP ready on \([0-9][0-9]*\)$/\1/p' "$test_root/server.log" 2>/dev/null || true)
  if [ -n "$http_port" ]; then break; fi
  if ! kill -0 "$server_pid" 2>/dev/null; then
    sed -n '1,80p' "$test_root/server.log" >&2
    exit 1
  fi
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 20 ]; then
    echo "loopback HTTP port did not become ready" >&2
    exit 1
  fi
  sleep 1
done
curl --max-time 60 --silent --show-error -D "$test_root/http.headers" -o "$test_root/http.body" \
  "http://127.0.0.1:$http_port/"
grep -q '^HTTP/1.1 200 OK' "$test_root/http.headers"
grep -q "Content-Security-Policy: default-src 'none'" "$test_root/http.headers"
grep -q '<h1>Projects</h1>' "$test_root/http.body"
grep -q 'href="/project/alpha">alpha</a>' "$test_root/http.body"
curl --max-time 60 --silent --show-error -o "$test_root/project.body" \
  "http://127.0.0.1:$http_port/project/alpha"
grep -q '<h1>alpha</h1>' "$test_root/project.body"
head_headers=$(curl --max-time 60 --silent --show-error --head "http://127.0.0.1:$http_port/project/alpha")
case "$head_headers" in
  *'HTTP/1.1 200 OK'*'Content-Length:'*) ;;
  *)
    echo "HTTP HEAD response was not valid" >&2
    exit 1
    ;;
esac
if printf 'not-a-git-update\n' | CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=mac-studio \
  CKGIT_PROJECT_NAME=alpha "$CKGIT_POST_RECEIVE" >/dev/null 2>&1; then
  echo "post-receive hook accepted malformed ref input" >&2
  exit 1
fi
bad_request=$(printf 'GET / HTTP/1.1\r\nHost: one\r\nHost: two\r\n\r\n' | \
  nc -w 3 127.0.0.1 "$http_port" || true)
case "$bad_request" in
  'HTTP/1.1 400 Bad Request'*) ;;
  *)
    echo "daemon accepted an ambiguous HTTP request" >&2
    exit 1
    ;;
esac

mkdir "$test_root/test-bin"
printf '%s\n' \
  '#!/bin/sh' \
  'for argument do request=$argument; done' \
  'SSH_ORIGINAL_COMMAND="$request" exec "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$TEST_ROOT" --control-socket "$TEST_ROOT/control.sock" --state-root "$TEST_ROOT/state"' \
  >"$test_root/test-bin/ssh"
chmod 0700 "$test_root/test-bin/ssh"
status_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" status \
  --config "$test_root/client.ini" --repo "$test_root/work")
case "$status_output" in
  *'project: alpha'*'1 equal, 0 local-only, 0 server-only, 0 mismatched'*) ;;
  *)
    echo "client status did not report equal paired refs" >&2
    exit 1
    ;;
esac
registration_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" register \
  --config "$test_root/client.ini" --repo "$test_root/work")
case "$registration_output" in
  *'Registered alpha from work'*) ;;
  *)
    echo "client did not register its paired checkout" >&2
    exit 1
    ;;
esac
curl --max-time 60 --silent --show-error -o "$test_root/registered-project.body" \
  "http://127.0.0.1:$http_port/project/alpha"
grep -q '<strong>mac-studio</strong> · <code>work</code>' "$test_root/registered-project.body"
clone_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" clone \
  --config "$test_root/client.ini" alpha "$test_root/clone")
[ "$(git -C "$test_root/clone" remote)" = 'ckgit' ]
[ "$(git -C "$test_root/clone" rev-parse --abbrev-ref HEAD)" = 'main' ]
case "$clone_output" in
  *"secondary copy"*"$test_root/work"*"checkout set-canonical"*) ;;
  *) echo "clone did not explain the protected existing main checkout: $clone_output" >&2; exit 1 ;;
esac
grep -Fq "alpha=$test_root/work" "$test_root/canonical.ini"
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" create \
  --config "$test_root/client.ini" gamma --default-branch main >/dev/null
[ "$(git --git-dir "$test_root/gamma.git" config --get receive.denyDeletes)" = 'true' ]
git init --initial-branch=main -q "$test_root/publish-work"
git -C "$test_root/publish-work" config user.email 'tests@example.test'
git -C "$test_root/publish-work" config user.name 'Tests'
git -C "$test_root/publish-work" commit -q --allow-empty -m initial
preview=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name published "$test_root/publish-work")
case "$preview" in
  *'Would create and push to ckgit@rpi4:published.git'*'default branch: main (new project)'*'new on server: 1 (refs/heads/main)'*'uncommitted content excluded: 0'*'main checkout on this device: manage '*'Run again with --yes to continue.'*) ;;
  *)
    echo "publish did not present the expected preview" >&2
    exit 1
    ;;
esac
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name published --yes "$test_root/publish-work" >/dev/null
[ "$(git -C "$test_root/publish-work" remote)" = 'ckgit' ]
[ "$(git --git-dir "$test_root/published.git" config --get core.hooksPath)" = "$test_root/hooks" ]
[ "$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)" = \
  "$(git -C "$test_root/publish-work" rev-parse HEAD)" ]
# Push notifications rebuild the in-memory snapshot asynchronously.
index_attempt=0
while :; do
  curl --max-time 60 --silent --show-error -o "$test_root/published-project.body" \
    "http://127.0.0.1:$http_port/project/published"
  if grep -q '<dt>Last commit across published refs</dt><dd>20' "$test_root/published-project.body"; then break; fi
  index_attempt=$((index_attempt + 1))
  [ "$index_attempt" -lt 30 ] || { echo "Published project was not indexed" >&2; exit 1; }
  sleep 0.1
done
grep -q '<strong>mac-studio</strong> · <code>publish-work</code>' "$test_root/published-project.body"
grep -q 'Project created · <strong>mac-studio</strong>' "$test_root/published-project.body"
grep -q 'Checkout registered · <strong>mac-studio</strong>' "$test_root/published-project.body"
grep -q 'Git push · <strong>mac-studio</strong>' "$test_root/published-project.body"
grep -q '<th>Last commit</th>' "$test_root/published-project.body" || \
  grep -q '<dt>Last commit across published refs</dt>' "$test_root/published-project.body"
grep -q '<dt>Last commit across published refs</dt><dd>20' "$test_root/published-project.body"
curl --max-time 60 --silent --show-error -o "$test_root/table.body" "http://127.0.0.1:$http_port/"
grep -q '>Last commit</th>' "$test_root/table.body"

# The server hands this host back its own registrations.
checkouts=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 checkouts' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
case "$checkouts" in
  "ok 2
alpha 776f726b
published "*) ;;
  *)
    echo "checkout listing did not return this host's registrations: $checkouts" >&2
    exit 1
    ;;
esac
other_host=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 checkouts' "$CK_GIT_SHELL" \
  --client-id laptop --repo-root "$test_root" --control-socket "$test_root/control.sock")
[ "$other_host" = 'ok 0' ]

# One main checkout per project and host: a second folder is refused until overridden.
git clone -q "$test_root/published.git" "$test_root/second-copy"
git -C "$test_root/second-copy" remote rename origin ckgit
git -C "$test_root/second-copy" remote set-url ckgit 'ckgit@rpi4:published.git'
set +e
second_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name published --yes "$test_root/second-copy" 2>&1)
second_status=$?
set -e
[ "$second_status" -eq 1 ]
case "$second_output" in
  *"published already has a main checkout on this device: $test_root/publish-work"*"--replace-checkout"*) ;;
  *)
    echo "second checkout was not refused with guidance: $second_output" >&2
    exit 1
    ;;
esac
set +e
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/client.ini" --repo "$test_root/second-copy" >/dev/null 2>"$test_root/second-sync.err"
second_sync_status=$?
set -e
[ "$second_sync_status" -eq 1 ]
grep -Fq "already has a main checkout on this device: $test_root/publish-work" "$test_root/second-sync.err"
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/client.ini" --repo "$test_root/second-copy" --replace-checkout >/dev/null
grep -Fq "published=$test_root/second-copy" "$test_root/canonical.ini"
curl --max-time 60 --silent --show-error -o "$test_root/replaced-project.body" \
  "http://127.0.0.1:$http_port/project/published"
grep -q '<strong>mac-studio</strong> · <code>second-copy</code>' "$test_root/replaced-project.body"
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/client.ini" --repo "$test_root/publish-work" --replace-checkout >/dev/null
grep -Fq "published=$test_root/publish-work" "$test_root/canonical.ini"

# The private inventory resolves both managed folders without scan roots, even
# while public reports expose only basenames. Configurations in this directory
# belong to the same device/server and use the same private selection file.
printf '%s\n' \
  'schema_version=1' \
  'client_id=mac-studio' \
  'display_name=Mac Studio' \
  'server=ckgit@rpi4' \
  'remote_name=ckgit' \
  'public_path_mode=basename' >"$test_root/rootless.ini"
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" register \
  --config "$test_root/rootless.ini" --repo "$test_root/publish-work" --replace-checkout >/dev/null
git -C "$test_root/publish-work" commit -q --allow-empty -m registered-sync
registered_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/rootless.ini" 2>&1)
[ "$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)" = \
  "$(git -C "$test_root/publish-work" rev-parse HEAD)" ]
case "$registered_output" in
  *"Scope: 2 managed project(s)"*"Synced $test_root/work"*"Synced $test_root/publish-work"*) ;;
  *)
    echo "rootless sync did not use both private managed paths: $registered_output" >&2
    exit 1
    ;;
esac
case "$registered_output" in
  *"unavailable:"*)
    echo "basename privacy made a managed checkout unavailable: $registered_output" >&2
    exit 1
    ;;
esac

# Managed status is one table row per project and a summary line. What a sync
# uploads is unpublished and normal; a row marked ! needs attention (exit 3).
# --verbose keeps the detailed blocks.
managed_status() {
  PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" status --config "$test_root/rootless.ini" "$@"
}
table_output=$(managed_status) || { echo "status of two synced projects needed attention" >&2; exit 1; }
case "$table_output" in
  *"Scope: 2 managed project(s)"*PROJECT*STATE*DETAILS*CHECKOUT*"✓ in sync"*"✓ in sync"*"2 checkout(s): 2 in sync, 0 need attention") ;;
  *) echo "managed status did not print the table: $table_output" >&2; exit 1 ;;
esac
git -C "$test_root/work" tag status-local-only
git -C "$test_root/publish-work" commit -q --allow-empty -m status-ahead
table_output=$(managed_status) || { echo "commits a sync uploads needed attention" >&2; exit 1; }
printf '%s\n' "$table_output" | grep -q "↑ unpublished .*1 tag only here.*$test_root/work\$" ||
  { echo "a local-only tag was not shown as unpublished: $table_output" >&2; exit 1; }
printf '%s\n' "$table_output" | grep -q "↑ unpublished .*main 1 ahead.*$test_root/publish-work\$" ||
  { echo "a branch that is ahead was not shown as unpublished: $table_output" >&2; exit 1; }
case "$table_output" in
  *"2 checkout(s): 0 in sync, 2 unpublished, 0 need attention"*) ;;
  *) echo "managed status summary is wrong: $table_output" >&2; exit 1 ;;
esac
printf 'not committed\n' >"$test_root/publish-work/uncommitted.txt"
set +e
table_output=$(managed_status); table_status=$?
verbose_output=$(managed_status --verbose)
set -e
rm "$test_root/publish-work/uncommitted.txt"
[ "$table_status" -eq 3 ] || { echo "uncommitted work did not return exit 3: $table_status" >&2; exit 1; }
case "$table_output" in
  *"! uncommitted"*"1 untracked, main 1 ahead"*"2 checkout(s): 0 in sync, 1 unpublished, 1 need attention (!)"*) ;;
  *) echo "uncommitted work was not marked: $table_output" >&2; exit 1 ;;
esac
case "$verbose_output" in
  *"Main checkout on this device:"*"paired remote:"*"1 mismatched"*"working tree: 1 untracked"*"branch main: 1 ahead"*) ;;
  *) echo "status --verbose did not print the detailed blocks: $verbose_output" >&2; exit 1 ;;
esac
git -C "$test_root/work" tag -d status-local-only >/dev/null
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync --config "$test_root/rootless.ini" >/dev/null

# Publish scope flags: a limited push leaves other branches and tags out.
git init -q --initial-branch=main "$test_root/scoped"
git -C "$test_root/scoped" config user.email 'tests@example.test'
git -C "$test_root/scoped" config user.name 'Tests'
git -C "$test_root/scoped" commit -q --allow-empty -m initial
git -C "$test_root/scoped" branch experiment
git -C "$test_root/scoped" tag v1
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped --branch main --no-tags --yes "$test_root/scoped" >/dev/null
[ "$(git --git-dir "$test_root/scoped.git" for-each-ref --format='%(refname)' | tr '\n' ' ')" = 'refs/heads/main ' ]
if PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped --branch missing --yes "$test_root/scoped" >/dev/null 2>&1; then
  echo "publish accepted a branch limit that does not exist" >&2
  exit 1
fi
scoped_preview=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped "$test_root/scoped")
case "$scoped_preview" in
  *'new on server: 2 (refs/heads/experiment, refs/tags/v1)'*'to update: 0'*'already up to date: 1'*) ;;
  *)
    echo "publish preview did not list the unpublished branch and tag: $scoped_preview" >&2
    exit 1
    ;;
esac
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped --yes "$test_root/scoped" >/dev/null
[ "$(git --git-dir "$test_root/scoped.git" for-each-ref --format='%(refname)' | sort | tr '\n' ' ')" = \
  'refs/heads/experiment refs/heads/main refs/tags/v1 ' ]
git -C "$test_root/scoped" commit -q --allow-empty -m newer
update_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped --yes "$test_root/scoped")
case "$update_output" in
  *'to update: 1 (refs/heads/main)'*'Git preflight: ref updates permitted without force'*'Published scoped'*) ;;
  *)
    echo "publish did not update the branch that moved: $update_output" >&2
    exit 1
    ;;
esac
[ "$(git --git-dir "$test_root/scoped.git" rev-parse refs/heads/main)" = "$(git -C "$test_root/scoped" rev-parse HEAD)" ]
idle_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped --yes "$test_root/scoped")
case "$idle_output" in
  *'Everything in scope is already published'*) ;;
  *)
    echo "publish did not recognize an up-to-date project: $idle_output" >&2
    exit 1
    ;;
esac
# A limited first publish makes a pushed branch the default, never the unpushed current one.
git clone -q "$test_root/scoped" "$test_root/scoped-copy"
git -C "$test_root/scoped-copy" remote remove origin
git -C "$test_root/scoped-copy" branch experiment
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" publish \
  --config "$test_root/client.ini" --name scoped-default --branch experiment --no-tags --yes "$test_root/scoped-copy" >/dev/null
[ "$(git --git-dir "$test_root/scoped-default.git" symbolic-ref --short HEAD)" = 'experiment' ]
[ "$(git --git-dir "$test_root/scoped-default.git" for-each-ref --format='%(refname)' | tr '\n' ' ')" = 'refs/heads/experiment ' ]
if PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/client.ini" --replace-checkout >/dev/null 2>&1; then
  echo "sync accepted --replace-checkout without --repo" >&2
  exit 1
fi

git -C "$test_root/publish-work" commit -q --allow-empty -m follow-up
before_sync=$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/client.ini" --repo "$test_root/publish-work" --dry-run >/dev/null
[ "$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)" = "$before_sync" ]
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/client.ini" --repo "$test_root/publish-work" >/dev/null
[ "$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)" = \
  "$(git -C "$test_root/publish-work" rev-parse HEAD)" ]
blocked_registration_tip=$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)
git -C "$test_root/publish-work" commit -q --allow-empty -m blocked-registration
# A chmod-based write-protection probe: relies on chmod actually denying this
# process write access. Inside our own CI sandbox (CKGIT_CI=1, set by every
# ck-ci-runnerd step) that does not hold -- an unprivileged user namespace's
# CAP_DAC_OVERRIDE, granted to the mapped fake-root uid, bypasses DAC checks
# on files owned by that same real uid (see user_namespaces(7)), so a step
# genuinely cannot be denied write access to its own files by chmod alone.
# That is a structural property of the sandbox, not something ckgit or this
# test can work around, so the probe is skipped there; it still runs, and
# still matters, on every other CI (GitHub Actions, a developer's machine).
# Skipping it leaves published.git's ref exactly where the assertions below
# expect it (unmoved), since the sync is then never attempted either way.
if [ -z "${CKGIT_CI:-}" ]; then
  chmod 0500 "$test_root/state/checkouts/published"
  set +e
  PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
    --config "$test_root/client.ini" --repo "$test_root/publish-work" >/dev/null 2>&1
  blocked_registration_status=$?
  set -e
  chmod 0700 "$test_root/state/checkouts/published"
  [ "$blocked_registration_status" -eq 3 ]
fi
[ "$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)" = "$blocked_registration_tip" ]
printf '%s\n' \
  'schema_version=1' \
  'client_id=mac-studio' \
  'display_name=Mac Studio' \
  'server=ckgit@rpi4' \
  'remote_name=ckgit' \
  "scan_root=$test_root/publish-work" >"$test_root/sync-all.ini"
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/sync-all.ini" --scan --dry-run >/dev/null

# Legacy basename registrations need an explicit main selection when discovery
# finds duplicate checkouts. Listing additional copies is an explicit --scan.
git clone -q "$test_root/published.git" "$test_root/publish-work.Ab12Cd"
git -C "$test_root/publish-work.Ab12Cd" remote rename origin ckgit
git -C "$test_root/publish-work.Ab12Cd" remote set-url ckgit 'ckgit@rpi4:published.git'
mkdir "$test_root/dup"
printf '%s\n' \
  'schema_version=1' \
  'client_id=mac-studio' \
  'display_name=Mac Studio' \
  'server=ckgit@rpi4' \
  'remote_name=ckgit' \
  "scan_root=$test_root/publish-work" \
  "scan_root=$test_root/publish-work.Ab12Cd" >"$test_root/dup/client.ini"
set +e
duplicate_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/dup/client.ini" --scan --dry-run 2>&1)
duplicate_status=$?
set -e
[ "$duplicate_status" -eq 3 ]
case "$duplicate_output" in
  *"published: duplicate checkouts; automatic sync skipped"*"(proposed: $test_root/publish-work)"*) ;;
  *)
    echo "duplicate checkouts were not skipped with a proposal: $duplicate_output" >&2
    exit 1
    ;;
esac
set +e
list_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" checkout list \
  --config "$test_root/dup/client.ini" --scan published 2>/dev/null)
list_status=$?
set -e
[ "$list_status" -eq 3 ]
case "$list_output" in
  *"published
  main checkout on this device: publish-work
  unavailable: legacy registration publish-work needs a local path"*"checkout migrate"*"Additional discovery"*"$test_root/publish-work"*"[additional copy; not selected for ordinary sync]"*"$test_root/publish-work.Ab12Cd [ephemeral name]"*) ;;
  *)
    echo "checkout list did not describe the duplicate checkouts: $list_output" >&2
    exit 1
    ;;
esac
if PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" checkout set-canonical \
  --config "$test_root/dup/client.ini" alpha "$test_root/publish-work" >/dev/null 2>&1; then
  echo "set-canonical accepted a checkout that is not paired with the named project" >&2
  exit 1
fi
[ ! -e "$test_root/dup/canonical.ini" ]
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" checkout set-canonical \
  --config "$test_root/dup/client.ini" published "$test_root/publish-work" >/dev/null
grep -q "^published=$test_root/publish-work\$" "$test_root/dup/canonical.ini"
git -C "$test_root/publish-work" commit -q --allow-empty -m canonical-sync
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/dup/client.ini" --scan >/dev/null
[ "$(git --git-dir "$test_root/published.git" rev-parse refs/heads/main)" = \
  "$(git -C "$test_root/publish-work" rev-parse HEAD)" ]
list_output=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" checkout list \
  --config "$test_root/dup/client.ini" --scan published)
case "$list_output" in
  *"published
  main       $test_root/publish-work [private local inventory]"*"reported to server: publish-work"*"$test_root/publish-work.Ab12Cd [ephemeral name] [additional copy; not selected for ordinary sync]"*) ;;
  *)
    echo "checkout list did not show the selected canonical checkout: $list_output" >&2
    exit 1
    ;;
esac
default_list=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" checkout list \
  --config "$test_root/dup/client.ini" published)
case "$default_list" in
  *"$test_root/publish-work.Ab12Cd"*)
    echo "default checkout list unexpectedly included an unmanaged discovered copy: $default_list" >&2
    exit 1
    ;;
esac

# Per-client lock: a second mutating sync for the same configuration fails fast.
# Read-only previews deliberately do not create or acquire this lock. The first
# connection of the stub below is slow, and the lock is held by then.
mkdir "$test_root/slow-bin"
printf '%s\n' \
  '#!/bin/sh' \
  'for argument do request=$argument; done' \
  'if [ ! -e "$TEST_ROOT/lock-marker" ]; then echo "$$" >"$TEST_ROOT/slow-ssh.pid"; : >"$TEST_ROOT/lock-marker"; sleep "${SLOW_SSH_SECONDS:-3}"; fi' \
  'SSH_ORIGINAL_COMMAND="$request" exec "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$TEST_ROOT" --control-socket "$TEST_ROOT/control.sock" --state-root "$TEST_ROOT/state"' \
  >"$test_root/slow-bin/ssh"
chmod 0700 "$test_root/slow-bin/ssh"
PATH="$test_root/slow-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/dup/client.ini" --repo "$test_root/publish-work" >/dev/null 2>&1 &
slow_sync_pid=$!
attempt=0
while [ ! -e "$test_root/lock-marker" ]; do
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 20 ]; then
    echo "background sync never contacted the server" >&2
    exit 1
  fi
  sleep 1
done
set +e
PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" sync \
  --config "$test_root/dup/client.ini" --repo "$test_root/publish-work" \
  >/dev/null 2>"$test_root/busy.err"
busy_status=$?
wait "$slow_sync_pid"
slow_sync_status=$?
set -e
[ "$busy_status" -eq 4 ]
grep -q 'another ckgit operation for this configuration is running' "$test_root/busy.err"
[ "$slow_sync_status" -eq 0 ]
[ -f "$test_root/dup/sync.lock" ]

# Interrupting the client must also end the child tree it is waiting on. The
# stub sleeps far longer than the deadline below, so only the client's signal
# forwarding (not the stub finishing on its own) can make its tree disappear.
rm -f "$test_root/lock-marker" "$test_root/slow-ssh.pid"
PATH="$test_root/slow-bin:$PATH" TEST_ROOT="$test_root" SLOW_SSH_SECONDS=60 "$CKGIT" sync \
  --config "$test_root/dup/client.ini" --repo "$test_root/publish-work" >/dev/null 2>&1 &
interrupted_pid=$!
attempt=0
while [ ! -e "$test_root/lock-marker" ]; do
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 20 ]; then
    echo "interrupt fixture never contacted the server" >&2
    exit 1
  fi
  sleep 1
done
kill -INT "$interrupted_pid"
set +e
wait "$interrupted_pid"
interrupted_status=$?
set -e
[ "$interrupted_status" -ne 0 ]
# The stub recorded its own PID; ckgit starts every child in a session of its
# own, so that PID is also the process group of the whole child tree (the
# stub and its `sleep`). Track that group by PID rather than with
# `pgrep -f`: inside a CI step's PID namespace whose /proc still lists the
# host's processes (as the runner left it before it mounted a /proc of the
# step's own), pgrep's own PID there is not getpid(), so `pgrep -f PATTERN`
# matched its own command line and always reported a survivor. Poll with a
# bounded deadline instead of one fixed second, for slow hosts.
slow_ssh_group=$(cat "$test_root/slow-ssh.pid")
attempt=0
# A member that has exited but was never reaped stays in the process table as a
# zombie: in a container without an init process nothing reaps the orphaned
# stub, so only members that are not zombies count as survivors.
slow_group_running() {
  kill -0 -"$1" 2>/dev/null || return 1
  command -v ps >/dev/null 2>&1 || return 0
  ps -A -o pgid= -o stat= 2>/dev/null |
    awk -v group="$1" '$1 == group && $2 !~ /^Z/ { found = 1 } END { exit !found }'
}
while slow_group_running "$slow_ssh_group"; do
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 600 ]; then
    echo "child tree survived the client's interruption (process group $slow_ssh_group):" >&2
    ps -A -o pid= -o ppid= -o pgid= -o stat= -o args= 2>/dev/null |
      awk -v group="$slow_ssh_group" '$3 == group' >&2 || true
    kill -KILL -"$slow_ssh_group" 2>/dev/null || true
    exit 1
  fi
  sleep 0.2
done

# ckgit web: the tunnel is a shell-free ssh child; here a stub "ssh" answers the
# forwarded local port with a second daemon so the readiness probe, URL, and
# Ctrl+C handling are exercised without a network.
mkdir "$test_root/web-bin"
printf '%s\n' \
  '#!/bin/sh' \
  'lport=""' \
  'for argument do case "$argument" in 127.0.0.1:*:127.0.0.1:*) lport=${argument#127.0.0.1:}; lport=${lport%%:*} ;; esac; done' \
  '[ -n "$lport" ] || exit 1' \
  'exec "$CKGIT_HOSTINGD" --repo-root "$TEST_ROOT" --control-socket "$TEST_ROOT/web.sock" --http-port "$lport"' \
  >"$test_root/web-bin/ssh"
chmod 0700 "$test_root/web-bin/ssh"
PATH="$test_root/web-bin:$PATH" TEST_ROOT="$test_root" CKGIT_HOSTINGD="$CKGIT_HOSTINGD" "$CKGIT" web \
  --config "$test_root/client.ini" --no-open --port 18420 >"$test_root/web.out" 2>&1 &
web_pid=$!
attempt=0
while ! grep -q 'Dashboard: http://127.0.0.1:18420/' "$test_root/web.out" 2>/dev/null; do
  if ! kill -0 "$web_pid" 2>/dev/null; then
    cat "$test_root/web.out" >&2
    echo "ckgit web exited before announcing the dashboard URL" >&2
    exit 1
  fi
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 20 ]; then
    cat "$test_root/web.out" >&2
    echo "ckgit web did not announce the dashboard URL" >&2
    exit 1
  fi
  sleep 1
done
curl --max-time 60 --silent --show-error http://127.0.0.1:18420/ | grep -q '<h1>Projects</h1>'
kill -INT "$web_pid"
set +e
wait "$web_pid"
web_status=$?
set -e
[ "$web_status" -eq 0 ]
grep -q 'Tunnel closed' "$test_root/web.out"
sleep 1
if curl --max-time 2 --silent http://127.0.0.1:18420/ >/dev/null 2>&1; then
  echo "tunnel child kept running after Ctrl+C" >&2
  exit 1
fi
if PATH="$test_root/web-bin:$PATH" TEST_ROOT="$test_root" CKGIT_HOSTINGD="$CKGIT_HOSTINGD" "$CKGIT" web \
  --config "$test_root/client.ini" --no-open --port 18420 --remote-port 1 'bad host' >/dev/null 2>&1; then
  echo "ckgit web accepted an unsafe SSH target" >&2
  exit 1
fi

# ckgit open: the paired checkout's own pages through the same tunnel.
open_url() {  # open_url ARGS...: start ckgit open, print the announced URL, stop it
  # Truncate synchronously: the background shell may not have opened its
  # redirection before the readiness loop starts reading the previous call.
  : >"$test_root/open.out"
  (cd "$test_root/work" && PATH="$test_root/web-bin:$PATH" TEST_ROOT="$test_root" CKGIT_HOSTINGD="$CKGIT_HOSTINGD" \
    exec "$CKGIT" open --config "$test_root/client.ini" --no-open --port 18421 "$@") >"$test_root/open.out" 2>&1 &
  open_pid=$!
  attempt=0
  while :; do
    # `grep`/`sed` can observe the prefix before the writer has finished the
    # URL. `read` succeeds only after the complete newline-terminated line.
    opened=''
    if [ -f "$test_root/open.out" ]; then
      while IFS= read -r line; do
        case "$line" in 'Dashboard: '*) opened=${line#Dashboard: } ;; esac
      done <"$test_root/open.out"
    fi
    [ -n "$opened" ] && break
    kill -0 "$open_pid" 2>/dev/null || { cat "$test_root/open.out" >&2; echo "ckgit open exited early" >&2; exit 1; }
    attempt=$((attempt + 1))
    [ "$attempt" -lt 20 ] || { cat "$test_root/open.out" >&2; echo "ckgit open announced no URL" >&2; exit 1; }
    sleep 1
  done
  attempt=0
  while ! opened_status=$(curl --max-time 60 --silent -o /dev/null -w '%{http_code}' "$opened"); do
    kill -0 "$open_pid" 2>/dev/null || { cat "$test_root/open.out" >&2; echo "ckgit open exited before the tunnel became ready" >&2; exit 1; }
    attempt=$((attempt + 1))
    [ "$attempt" -lt 20 ] || { echo "ckgit open tunnel did not become ready" >&2; exit 1; }
    sleep 1
  done
  kill -INT "$open_pid"
  wait "$open_pid" 2>/dev/null || true
  sleep 1
}
open_url
[ "$opened" = 'http://127.0.0.1:18421/project/alpha' ] && [ "$opened_status" = 200 ] ||
  { echo "ckgit open did not open the project overview: $opened ($opened_status)" >&2; exit 1; }
open_url .
[ "$opened" = 'http://127.0.0.1:18421/project/alpha/tree/main:' ] && [ "$opened_status" = 200 ] ||
  { echo "ckgit open . did not open the checkout's tree: $opened ($opened_status)" >&2; exit 1; }
open_head=$(git -C "$test_root/work" rev-parse HEAD)
open_url --commit HEAD
[ "$opened" = "http://127.0.0.1:18421/project/alpha/commit/$open_head" ] ||
  { echo "ckgit open --commit did not resolve HEAD: $opened" >&2; exit 1; }
open_url --ci
[ "$opened" = 'http://127.0.0.1:18421/project/alpha/ci' ] || { echo "ckgit open --ci: $opened" >&2; exit 1; }
set +e
(cd "$test_root/work" && "$CKGIT" open --config "$test_root/client.ini" --no-open --ci --commit HEAD) >/dev/null 2>&1
[ $? -eq 2 ] || { echo "ckgit open accepted two targets" >&2; exit 1; }
(cd "$test_root/work" && "$CKGIT" open --config "$test_root/client.ini" --no-open --commit no-such-rev) \
  >/dev/null 2>"$test_root/open.err"
[ $? -eq 1 ] && grep -q 'names no commit' "$test_root/open.err" || { echo "ckgit open accepted an unknown commit" >&2; exit 1; }
(cd "$test_root" && "$CKGIT" open --config "$test_root/client.ini" --no-open /etc) >/dev/null 2>"$test_root/open.err"
[ $? -eq 1 ] || { echo "ckgit open outside a repository should fail" >&2; exit 1; }
set -e

ping=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 ping' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
[ "$ping" = 'ok' ]

# versions: the host reports its own running build (recorded under the state
# root at startup) plus every service that has recorded a runtime version. A
# live pid reads as running; a dead one as stopped, catching a service left on
# an older build by an install that did not restart it.
mkdir -p "$test_root/state/runtime"
printf 'version=9.9.9-runner\npid=%s\nstarted=1700000000\n' "$$" \
  >"$test_root/state/runtime/ck-ci-runnerd.txt"
printf 'version=9.9.9-pages\npid=2147483646\nstarted=1700000000\n' \
  >"$test_root/state/runtime/ck-pagesd.txt"
versions=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 versions' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
printf '%s\n' "$versions" | head -1 | grep -q '^ok versions$' ||
  { echo "versions header missing: $versions" >&2; exit 1; }
printf '%s\n' "$versions" | grep -q '^ck-git-hostingd .* running [0-9]' ||
  { echo "host running version missing: $versions" >&2; exit 1; }
printf '%s\n' "$versions" | grep -q '^ck-ci-runnerd 9.9.9-runner running ' ||
  { echo "runner running version missing: $versions" >&2; exit 1; }
printf '%s\n' "$versions" | grep -q '^ck-pagesd 9.9.9-pages stopped ' ||
  { echo "pages stopped version missing: $versions" >&2; exit 1; }
# The client `version` command prints its own build and, over the transport, the
# server's four running components.
client_versions=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" version \
  --config "$test_root/client.ini")
case "$client_versions" in
  *"(local CLI)"*"ck-git-hostingd"*"ck-ci-runnerd"*"9.9.9-runner"*"ck-pagesd"*"9.9.9-pages"*"(stopped)"*) ;;
  *) echo "client version did not report all components: $client_versions" >&2; exit 1 ;;
esac
rm -f "$test_root/state/runtime/ck-ci-runnerd.txt" "$test_root/state/runtime/ck-pagesd.txt"

projects=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 list-projects' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
[ "$projects" = "ok 6
alpha
beta
gamma
published
scoped
scoped-default" ]

# A repository with hundreds of tags must still list and compare its refs.
tag_index=0
while [ "$tag_index" -lt 300 ]; do
  git -C "$test_root/work" tag "v0.$tag_index" >/dev/null
  tag_index=$((tag_index + 1))
done
git -C "$test_root/work" push -q local --tags
many_refs=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 refs alpha' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
[ "$(printf '%s\n' "$many_refs" | head -1)" = 'ok 301' ]
many_status=$(PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" status \
  --config "$test_root/client.ini" --repo "$test_root/work")
case "$many_status" in
  *'301 equal, 0 local-only, 0 server-only, 0 mismatched'*) ;;
  *)
    echo "client status did not compare hundreds of refs: $many_status" >&2
    exit 1
    ;;
esac
git -C "$test_root/work" tag -d $(git -C "$test_root/work" tag -l 'v0.*') >/dev/null
git --git-dir "$test_root/alpha.git" tag -d $(git --git-dir "$test_root/alpha.git" tag -l 'v0.*') >/dev/null

refs=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 refs alpha' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
case "$refs" in
  "ok 1
refs/heads/main "*) ;;
  *)
    echo "control ref response did not contain the pushed branch" >&2
    exit 1
    ;;
esac

# releases: the WP7 listing RPC behind `ckgit release list|download`. The
# fixture is written directly under the private state root (the same shape
# ckgit-ci-runnerd's package step would produce) rather than through a real
# tag build, which tests/integration/ci_runner.sh already covers end to end.
mkdir -p "$test_root/state/releases/alpha/v1.0.0"
chmod 0700 "$test_root/state/releases" "$test_root/state/releases/alpha" \
  "$test_root/state/releases/alpha/v1.0.0"
release_commit='cccccccccccccccccccccccccccccccccccccccc'
asset_sha='dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd'
printf 'schema_version=1\ntag=v1.0.0\ncommit=%s\ncreated_epoch=1700000100\nnotes_hex=\n' "$release_commit" \
  >"$test_root/state/releases/alpha/v1.0.0/release.ini"
printf 'schema_version=1\nname=packages\nbytes=4\nsha256=%s\ncreated_epoch=1700000100\nexpires_epoch=0\nnote_hex=\n' \
  "$asset_sha" >"$test_root/state/releases/alpha/v1.0.0/packages.ini"
chmod 0600 "$test_root/state/releases/alpha/v1.0.0/release.ini" \
  "$test_root/state/releases/alpha/v1.0.0/packages.ini"

releases=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 releases alpha' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
[ "$releases" = "ok 1
release v1.0.0 $release_commit 1700000100
asset v1.0.0 packages 4 $asset_sha" ] ||
  { echo "control releases response did not match the fixture release: $releases" >&2; exit 1; }

# A project with no releases yet lists cleanly rather than erroring, so a
# fresh project (or an unknown one -- the same validated-name argument shape)
# never breaks `ckgit release list`.
no_releases=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 releases beta' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock")
[ "$no_releases" = 'ok 0' ] ||
  { echo "a project with no releases should list cleanly, not error: $no_releases" >&2; exit 1; }

if SSH_ORIGINAL_COMMAND='ckgit-rpc 1 releases alpha extra' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock" \
  --dry-run >/dev/null 2>&1; then
  echo "dispatcher accepted a releases request with an extra argument" >&2
  exit 1
fi

# CI operations behind `ckgit ci`: the daemon's replies for a project without
# runs and for unknown projects and runs, then the exact argument grammar at
# the SSH dispatcher (tests/integration/ci_runner.sh covers real runs).
rpc() {
  SSH_ORIGINAL_COMMAND="$1" "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$test_root" \
    --control-socket "$test_root/control.sock"
}
ci_run_id='00000000001727000000-abcd1234'
ci_status=$(rpc 'ckgit-rpc 1 ci-status alpha')
case "$ci_status" in
  'ok '[1-9]*' 1
project alpha disabled 0') ;;
  *) echo "ci-status did not report a project without runs: $ci_status" >&2; exit 1 ;;
esac
ci_status_info=$(rpc 'ckgit-rpc 1 ci-status-info alpha')
case "$ci_status_info" in
  'ok '[1-9]*' 0') ;;
  *) echo "ci-status-info did not report a project without runs: $ci_status_info" >&2; exit 1 ;;
esac
ci_overview=$(rpc 'ckgit-rpc 1 ci-overview')
printf '%s\n' "$ci_overview" | grep -qx 'project alpha disabled 0' &&
  printf '%s\n' "$ci_overview" | grep -qx 'project beta disabled 0' ||
  { echo "ci-overview did not list every hosted project: $ci_overview" >&2; exit 1; }
for request in "ci-status nosuch" "ci-run nosuch $ci_run_id" "ci-placement nosuch $ci_run_id" \
               "ci-status-info nosuch" "ci-run-info nosuch $ci_run_id" \
               "ci-log nosuch $ci_run_id 0 0" "ci-cancel nosuch $ci_run_id"; do
  if reply=$(rpc "ckgit-rpc 1 $request"); then
    echo "an unknown project was accepted: $request" >&2; exit 1
  fi
  [ "$reply" = 'error noproject no such project' ] || { echo "unexpected reply to $request: $reply" >&2; exit 1; }
done
for request in "ci-run alpha $ci_run_id" "ci-placement alpha $ci_run_id" "ci-log alpha $ci_run_id 0 0" \
               "ci-cancel alpha $ci_run_id" "ci-run-info alpha $ci_run_id"; do
  if reply=$(rpc "ckgit-rpc 1 $request"); then
    echo "an unknown run was accepted: $request" >&2; exit 1
  fi
  [ "$reply" = 'error norun no such CI run' ] || { echo "unexpected reply to $request: $reply" >&2; exit 1; }
done
[ ! -e "$test_root/state/ci/runs/alpha" ] || { echo "a CI query created run state" >&2; exit 1; }
dry_log=$(SSH_ORIGINAL_COMMAND="ckgit-rpc 1 ci-log alpha $ci_run_id 4096 18446744073709551615" "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock" --dry-run)
[ "$dry_log" = "rpc ci-log alpha $ci_run_id 4096 18446744073709551615 for mac-studio" ] ||
  { echo "dispatcher did not forward the four ci-log arguments: $dry_log" >&2; exit 1; }
for request in "ci-overview alpha" "ci-status" "ci-status alpha extra" "ci-run alpha" \
               "ci-run alpha $ci_run_id extra" "ci-placement alpha" "ci-placement alpha $ci_run_id extra" \
               "ci-log alpha $ci_run_id 0" "ci-log alpha $ci_run_id 0 0 extra" \
               "ci-log alpha $ci_run_id 01 0" "ci-log alpha $ci_run_id 4097 0" \
               "ci-log alpha $ci_run_id 0 18446744073709551616" "ci-cancel alpha bad.id" \
               "ci-status-info" "ci-status-info alpha extra" "ci-run-info alpha" "ci-run-info alpha $ci_run_id extra" \
               "cancel alpha $ci_run_id" "ci-enable alpha"; do
  if SSH_ORIGINAL_COMMAND="ckgit-rpc 1 $request" "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$test_root" \
    --control-socket "$test_root/control.sock" --dry-run >/dev/null 2>&1; then
    echo "dispatcher accepted a malformed CI request: $request" >&2; exit 1
  fi
done

# default-branch / set-default-branch behind `ckgit default-branch`, and the
# shared core behind `ckgit-admin default-branch`: HEAD only ever moves to a
# branch that exists, and the change reaches the index and the event log.
[ "$(rpc 'ckgit-rpc 1 default-branch alpha')" = 'ok main present' ] ||
  { echo "default-branch did not report alpha's default branch" >&2; exit 1; }
[ "$(rpc 'ckgit-rpc 1 default-branch beta')" = 'ok main unborn' ] ||
  { echo "default-branch did not report an empty project's unborn branch" >&2; exit 1; }
for request in "default-branch nosuch" "set-default-branch nosuch main"; do
  if reply=$(rpc "ckgit-rpc 1 $request"); then
    echo "an unknown project was accepted: $request" >&2; exit 1
  fi
  [ "$reply" = 'error noproject no such project' ] || { echo "unexpected reply to $request: $reply" >&2; exit 1; }
done
if reply=$(rpc 'ckgit-rpc 1 set-default-branch alpha nosuch'); then
  echo "a missing branch became the default branch" >&2; exit 1
fi
[ "$reply" = 'error nobranch no such branch on the server' ] ||
  { echo "unexpected reply to a missing branch: $reply" >&2; exit 1; }
for request in "set-default-branch alpha" "set-default-branch alpha ../main" "set-default-branch alpha main extra" \
               "default-branch" "default-branch alpha main"; do
  if SSH_ORIGINAL_COMMAND="ckgit-rpc 1 $request" "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$test_root" \
    --control-socket "$test_root/control.sock" --dry-run >/dev/null 2>&1; then
    echo "dispatcher accepted a malformed default-branch request: $request" >&2; exit 1
  fi
done
git -C "$test_root/work" push -q local HEAD:refs/heads/develop
client_default() {
  PATH="$test_root/test-bin:$PATH" TEST_ROOT="$test_root" "$CKGIT" default-branch --config "$test_root/client.ini" "$@"
}
[ "$(client_default --project alpha)" = 'main' ] || { echo "ckgit default-branch did not show main" >&2; exit 1; }
[ "$(cd "$test_root/work" && client_default)" = 'main' ] ||
  { echo "ckgit default-branch did not select the paired project" >&2; exit 1; }
[ "$(client_default --project beta)" = 'main (no commits yet)' ] ||
  { echo "ckgit default-branch did not explain an unborn default branch" >&2; exit 1; }
preview=$(client_default --project alpha develop --dry-run)
case "$preview" in
  *'current: main'*'new:     develop ('*'Preview only; nothing changed.'*) ;;
  *) echo "default-branch dry run did not preview the change: $preview" >&2; exit 1 ;;
esac
unconfirmed=$(client_default --project alpha develop </dev/null)
case "$unconfirmed" in
  *'Preview only. Run in a terminal to confirm, or pass --yes.'*) ;;
  *) echo "default-branch changed without confirmation: $unconfirmed" >&2; exit 1 ;;
esac
[ "$(git --git-dir "$test_root/alpha.git" symbolic-ref HEAD)" = 'refs/heads/main' ] ||
  { echo "a preview changed the default branch" >&2; exit 1; }
if missing=$(client_default --project alpha nosuch 2>&1); then
  echo "ckgit default-branch accepted a missing branch" >&2; exit 1
fi
case "$missing" in
  *'has no branch nosuch; push it first'*) ;;
  *) echo "missing branch was not explained: $missing" >&2; exit 1 ;;
esac
if client_default --project alpha 'bad..branch' >/dev/null 2>&1; then
  echo "ckgit default-branch accepted an invalid branch name" >&2; exit 1
fi
if unknown=$(client_default --project nosuch 2>&1); then
  echo "ckgit default-branch accepted an unknown project" >&2; exit 1
fi
case "$unknown" in
  *'nosuch is not a hosted project'*) ;;
  *) echo "unknown project was not explained: $unknown" >&2; exit 1 ;;
esac
changed=$(cd "$test_root/work" && client_default develop --yes)
case "$changed" in
  *'Changed the default branch of alpha to develop.') ;;
  *) echo "ckgit default-branch did not report the change: $changed" >&2; exit 1 ;;
esac
[ "$(git --git-dir "$test_root/alpha.git" symbolic-ref HEAD)" = 'refs/heads/develop' ] ||
  { echo "ckgit default-branch did not move HEAD" >&2; exit 1; }
[ "$(client_default --project alpha develop --yes)" = 'develop is already the default branch of alpha; nothing to change.' ] ||
  { echo "repeating the change was not a no-op" >&2; exit 1; }
[ "$(rpc 'ckgit-rpc 1 set-default-branch alpha develop')" = 'ok unchanged' ] ||
  { echo "set-default-branch did not report an unchanged default branch" >&2; exit 1; }
index_attempt=0
while :; do
  curl --max-time 60 --silent --show-error -o "$test_root/default-branch.body" "http://127.0.0.1:$http_port/project/alpha"
  if grep -q '<dt>Default branch</dt><dd class="ok">develop</dd>' "$test_root/default-branch.body"; then break; fi
  index_attempt=$((index_attempt + 1))
  [ "$index_attempt" -lt 30 ] || { echo "the index did not pick up the new default branch" >&2; exit 1; }
  sleep 0.1
done
grep -q 'Default branch changed · <strong>mac-studio</strong>' "$test_root/default-branch.body" ||
  { echo "the default branch change was not recorded as an event" >&2; exit 1; }
[ "$("$CKGIT_ADMIN" default-branch alpha --repo-root "$test_root")" = 'develop' ] ||
  { echo "ckgit-admin default-branch did not show the default branch" >&2; exit 1; }
if "$CKGIT_ADMIN" default-branch alpha nosuch --repo-root "$test_root" >/dev/null 2>&1; then
  echo "ckgit-admin default-branch accepted a missing branch" >&2; exit 1
fi
[ "$("$CKGIT_ADMIN" default-branch alpha main --repo-root "$test_root" --dry-run)" = \
  'Would change the default branch of alpha from develop to main' ] ||
  { echo "ckgit-admin default-branch dry run did not preview the change" >&2; exit 1; }
[ "$(git --git-dir "$test_root/alpha.git" symbolic-ref HEAD)" = 'refs/heads/develop' ] ||
  { echo "an administrator dry run changed the default branch" >&2; exit 1; }
[ "$("$CKGIT_ADMIN" default-branch alpha main --repo-root "$test_root" --state-root "$test_root/state" \
  --control-socket "$test_root/control.sock")" = 'Changed the default branch of alpha from develop to main' ] ||
  { echo "ckgit-admin default-branch did not change the default branch" >&2; exit 1; }
[ "$(rpc 'ckgit-rpc 1 default-branch alpha')" = 'ok main present' ] ||
  { echo "the administrator change was not visible over the control channel" >&2; exit 1; }

if SSH_ORIGINAL_COMMAND="git-upload-pack '../alpha.git'" "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock" \
  --dry-run >/dev/null 2>&1; then
  echo "dispatcher accepted a traversal repository argument" >&2
  exit 1
fi

# CLI-01: slash-bearing branches work over ckgit-rpc create and default-branch.
[ "$(rpc 'ckgit-rpc 1 create slashproj feature/init')" = 'ok created' ] ||
  { echo "create RPC rejected slash-bearing branch feature/init" >&2; exit 1; }
[ "$(git --git-dir "$test_root/slashproj.git" symbolic-ref HEAD)" = 'refs/heads/feature/init' ] ||
  { echo "slashproj HEAD did not point at refs/heads/feature/init" >&2; exit 1; }
git -C "$test_root/work" push -q local HEAD:refs/heads/feature/sub
[ "$(client_default --project alpha feature/sub --yes)" != '' ] ||
  { echo "ckgit default-branch failed on slash-bearing branch feature/sub" >&2; exit 1; }
[ "$(git --git-dir "$test_root/alpha.git" symbolic-ref HEAD)" = 'refs/heads/feature/sub' ] ||
  { echo "ckgit default-branch did not move HEAD to feature/sub" >&2; exit 1; }
client_default --project alpha main --yes >/dev/null

# CLI-03: --git-exec-path resolution and TMPDIR validation in ck-git-shell.
mkdir -p "$test_root/fake-git-exec"
cat > "$test_root/fake-git-exec/git-upload-pack" <<'EOF'
#!/bin/sh
printf 'ENV_TMPDIR=%s\nENV_PATH=%s\n' "${TMPDIR-UNSET}" "$PATH"
EOF
chmod +x "$test_root/fake-git-exec/git-upload-pack"
shell_env=$(TMPDIR="../unsafe" SSH_ORIGINAL_COMMAND="git-upload-pack 'alpha.git'" "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock" \
  --git-exec-path "$test_root/fake-git-exec")
case "$shell_env" in
  *'ENV_TMPDIR=UNSET'*'ENV_PATH='"$test_root/fake-git-exec:"*) ;;
  *) echo "ck-git-shell --git-exec-path or TMPDIR filtering failed: $shell_env" >&2; exit 1 ;;
esac
if SSH_ORIGINAL_COMMAND="git-upload-pack 'alpha.git'" "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root" --control-socket "$test_root/control.sock" \
  --git-exec-path "$test_root/no-such-exec-dir" --dry-run >/dev/null 2>&1; then
  echo "ck-git-shell accepted a nonexistent --git-exec-path" >&2
  exit 1
fi

# CLI-04: receive-hook accepts refs/notes/* and UTF-8 refs, rejects uppercase OIDs,
# and removes releases on tag deletion even when CI is disabled.
zero_oid='0000000000000000000000000000000000000000'
head_oid=$(git --git-dir "$test_root/alpha.git" rev-parse HEAD)
upper_oid=$(printf '%s' "$head_oid" | tr 'a-f' 'A-F')
hook_bin="$CKGIT_POST_RECEIVE"
if printf '%s %s refs/heads/main\n' "$zero_oid" "$upper_oid" | \
  CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=alpha \
  CKGIT_REPOSITORY_ROOT="$test_root" "$hook_bin" >/dev/null 2>&1; then
  echo "receive-hook accepted uppercase hex object id" >&2
  exit 1
fi
printf '%s %s refs/notes/commits\n%s %s refs/heads/café\n' "$zero_oid" "$head_oid" "$zero_oid" "$head_oid" | \
  CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=alpha \
  CKGIT_REPOSITORY_ROOT="$test_root" "$hook_bin" ||
  { echo "receive-hook rejected refs/notes/* or UTF-8 branch ref" >&2; exit 1; }
mkdir -p "$test_root/state/releases/alpha/v9.0"
printf 'version = 1\ntag = v9.0\n' > "$test_root/state/releases/alpha/v9.0/release.ini"
printf '%s %s refs/tags/v9.0\n' "$head_oid" "$zero_oid" | \
  CKGIT_STATE_ROOT="$test_root/state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=alpha \
  CKGIT_REPOSITORY_ROOT="$test_root" "$hook_bin" ||
  { echo "receive-hook failed on tag deletion with CI disabled" >&2; exit 1; }
[ ! -e "$test_root/state/releases/alpha/v9.0" ] ||
  { echo "receive-hook did not clean up release on tag deletion when CI is disabled" >&2; exit 1; }

kill -TERM "$server_pid"
wait "$server_pid"
server_pid=''

echo "control socket integration test passed"
