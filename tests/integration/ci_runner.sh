#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# End-to-end CI: a CI-enabled push runs the post-receive hook, which queues a
# job; ck-ci-runnerd drains the spool, runs the workflow from the commit, and
# records the result. No server or network is involved.

set -eu
. "$(dirname "$0")/stop_process.sh"

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckci.XXXXXX")
server_pid=''
runner_pid=''
watch_pid=''
cleanup() {
  for pid in "$watch_pid" "$runner_pid" "$server_pid"; do
    stop_process "$pid" || true
  done
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM
fail() { echo "$1" >&2; exit 1; }

: "${CKGIT:?CKGIT must point at ckgit}"
: "${CK_GIT_SHELL:?CK_GIT_SHELL must point at ck-git-shell}"
: "${CKGIT_ADMIN:?CKGIT_ADMIN must point at ckgit-admin}"
: "${CK_CI_RUNNER:?CK_CI_RUNNER must point at ck-ci-runnerd}"
: "${CKGIT_POST_RECEIVE:?CKGIT_POST_RECEIVE must point at the post-receive hook}"
: "${CKGIT_HOSTINGD:?CKGIT_HOSTINGD must point at ck-git-hostingd}"

repos="$test_root/repos"
state="$test_root/state"
build="$test_root/build"
work="$test_root/work"
mkdir -p "$repos" "$build"
mkdir -p "$state"; chmod 700 "$state"

# A commit that carries a workflow, pushed into the bare hosted repository.
git -c init.defaultBranch=main init -q "$work"
mkdir -p "$work/.ckgit"
cat > "$work/.ckgit/ci.yml" <<'YML'
version: 1
jobs:
  - name: build
    steps:
      - run: sh -ec 'echo integ-ci-ok; mkdir -p out; printf payload > out/artifact.txt'
    artifacts:
      name: build
      paths: [out]
YML
git -C "$work" add -A
git -C "$work" -c user.email=t@example.invalid -c user.name=Test commit -q -m workflow
commit=$(git -C "$work" rev-parse HEAD)
git -C "$repos" -c init.defaultBranch=main init --bare -q demo.git
git -C "$work" push -q "$repos/demo.git" main

cat > "$test_root/server.ini" <<INI
schema_version=1
repo_root=$repos
control_socket=$test_root/control.sock
state_root=$state
ci_build_root=$build
ci_allow_degraded=true
INI

# SEC-05: without ci_allow_degraded=true, primary serve refuses to start on
# hosts where Linux namespaces are unavailable (such as macOS or restricted
# containers).
if [ "$(uname -s)" != "Linux" ]; then
  sed '/^ci_allow_degraded=/d' "$test_root/server.ini" > "$test_root/server-strict.ini"
  if "$CK_CI_RUNNER" serve --config "$test_root/server-strict.ini" --once >"$test_root/strict.out" 2>&1; then
    fail "primary serve ran without ci_allow_degraded=true on a host without Linux namespaces"
  fi
  grep -qi 'ci_allow_degraded=true' "$test_root/strict.out" || fail "fail-closed message did not mention ci_allow_degraded=true"
fi

# ckgit-admin names the service account its ci commands must run as.
"$CKGIT_ADMIN" --help | grep -q 'sudo -u ckgit ckgit-admin ci enable NAME' ||
  fail "ckgit-admin help does not show how to run ci commands as the service account"

# Opt the project in, and confirm the status reads back.
"$CKGIT_ADMIN" ci enable demo --config "$test_root/server.ini" >/dev/null || fail "ci enable failed"
"$CKGIT_ADMIN" ci status demo --state-root "$state" | grep -q "CI enabled" || fail "ci status not enabled"

# A push to a project that has NOT opted in must queue nothing.
git -C "$repos" -c init.defaultBranch=main init --bare -q other.git
printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=other \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "hook failed for opted-out project"
[ -z "$(ls -A "$state/ci/spool" 2>/dev/null || true)" ] || fail "an opted-out push queued a job"

# The CI-enabled push queues exactly one job.
printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=demo \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "post-receive hook failed"
ls "$state"/ci/spool/*.ini >/dev/null 2>&1 || fail "the CI-enabled push queued no job"

# The runner drains the spool and records a successful run.
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once >/dev/null 2>&1 || fail "serve failed"
run_ini=$(ls "$state"/ci/runs/demo/*/run.ini 2>/dev/null | head -n1 || true)
[ -n "$run_ini" ] || fail "no run record was produced"
grep -q "status=success" "$run_ini" || { cat "$run_ini"; fail "the run did not succeed"; }
grep -rq "integ-ci-ok" "$state"/ci/runs/demo/*/steps/ || fail "the step output was not captured"

# The spool is drained (the claimed job moved to working, none left pending).
[ -z "$(ls -A "$state/ci/spool" 2>/dev/null || true)" ] || fail "the spool was not drained"

run_id=$(basename "$(dirname "$run_ini")")

# The job's declared artifact was packed into the run's artifact store.
run_dir=$(dirname "$run_ini")
[ -f "$run_dir/artifacts/build.tar" ] || fail "the artifact bundle was not stored"
tar -tf "$run_dir/artifacts/build.tar" | grep -q 'out/artifact.txt' || fail "the artifact bundle lacks the built file"

# The read-only dashboard shows the run and serves its step log. The daemon
# started after the run already has it indexed on start-up.
"$CKGIT_HOSTINGD" --repo-root "$repos" --state-root "$state" \
  --control-socket "$test_root/control.sock" --http-port 0 \
  > "$test_root/server.log" 2>&1 &
server_pid=$!
attempt=0; port=''
while [ -z "$port" ]; do
  kill -0 "$server_pid" 2>/dev/null || { cat "$test_root/server.log" >&2; fail "daemon exited"; }
  port=$(sed -n 's/^ck-git-hostingd: loopback HTTP ready on \([0-9][0-9]*\)$/\1/p' "$test_root/server.log" 2>/dev/null || true)
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "daemon listener never became ready"
  [ -n "$port" ] || sleep .1
done
base="http://127.0.0.1:$port"

attempt=0
while :; do
  curl --path-as-is --max-time 60 --silent -o "$test_root/ci.html" "$base/project/demo/ci" || fail "curl ci page"
  # Wait until the run is indexed (its step-log link is present) rather than for
  # the bare word "success", which now also appears in the page's inlined CI
  # status styles and would match before the async index has loaded the run.
  grep -q "/project/demo/ci/$run_id/0.log" "$test_root/ci.html" && break
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/ci.html"; fail "CI page never showed the run"; }
  sleep .1
done
grep -q "ci-status ci-success" "$test_root/ci.html" || { cat "$test_root/ci.html"; fail "CI page did not show the run as successful"; }

curl --path-as-is --max-time 60 --silent -o "$test_root/ci-log.html" "$base/project/demo/ci/$run_id/0.log" \
  || fail "curl ci log"
grep -q "integ-ci-ok" "$test_root/ci-log.html" || { cat "$test_root/ci-log.html"; fail "log view missing step output"; }

# The step log also tails live over SSE. A finished run streams its whole log
# then closes, so a bounded curl sees the event-stream content type, the output
# as data lines, and the terminal done event.
curl --path-as-is --max-time 60 --silent -D "$test_root/stream.headers" -o "$test_root/stream.body" \
  "$base/project/demo/ci/$run_id/0.stream" || fail "curl ci log stream"
grep -qi "^Content-Type: text/event-stream" "$test_root/stream.headers" || fail "the stream is not text/event-stream"
grep -q "^data: integ-ci-ok" "$test_root/stream.body" || { cat "$test_root/stream.body"; fail "the stream did not carry the step output"; }
grep -q "^id: [0-9]" "$test_root/stream.body" || fail "the stream did not emit resumable event ids"
grep -q "^event: done" "$test_root/stream.body" || fail "the stream did not end with a done event"
# The log page carries the follow control and a nonce-scoped script policy.
curl --path-as-is --max-time 60 --silent -D "$test_root/log.headers" -o "$test_root/log.html" \
  "$base/project/demo/ci/$run_id/0.log" || fail "curl ci log page"
grep -q "id=\"ci-follow-btn\"" "$test_root/log.html" || fail "the log page has no follow control"
grep -qi "^Content-Security-Policy:.*script-src 'nonce-" "$test_root/log.headers" || fail "the log page did not scope a script nonce"

# The dashboard links the artifact and serves the bundle as a downloadable tar.
grep -q "/project/demo/ci/$run_id/artifacts/build" "$test_root/ci.html" || fail "CI page has no artifact link"
curl --path-as-is --max-time 60 --silent -o "$test_root/build.tar" \
  "$base/project/demo/ci/$run_id/artifacts/build" || fail "curl artifact"
tar -tf "$test_root/build.tar" | grep -q 'out/artifact.txt' || fail "downloaded artifact is not the expected bundle"

# A build step looks around: it runs under the service's own account, and must
# find nothing of the service all the same -- wherever its places are, and
# whether or not they exist when it starts. Everything it must not find is
# called ck-secret here, and lies beneath a directory the administrator shows to
# the steps, so that only the server's own knowledge of its places hides it.
# (Inside another step, or in a temporary directory, there is no such place: a
# step always has its own /mnt and /tmp.)
if [ "$(uname -s)" = "Linux" ]; then
  host="$test_root/host"
  shown="ci_host_paths=$host"
  tools='tools 7'
  case "$host" in
    /mnt/*|/tmp/*|/var/tmp/*|/run/*) shown='# no ci_host_paths'; tools='no tools' ;;
  esac
  mkdir -p "$host/tools" "$host/etc" "$host/keys" "$host/home/.ssh" "$host/second" "$host/repos" "$host/build"
  mkdir -m 700 "$host/state"
  echo 7 > "$host/tools/version"
  for place in etc keys home home/.ssh second repos state; do echo secret > "$host/$place/ck-secret"; done
  echo secret > "$host/keys/backup"
  cat > "$host/etc/server.ini" <<INI
schema_version=1
repo_root=$host/repos
control_socket=$test_root/look.sock
state_root=$host/state
ci_build_root=$host/build
ci_cache_root=$host/cache
$shown
backup_root=$host/backup
backup_copy_to=$host/second
backup_copy_key=$host/keys/backup
INI
  git -C "$test_root" -c init.defaultBranch=main init -q look
  mkdir "$test_root/look/.ckgit"
  cat > "$test_root/look/look.sh" <<'LOOK'
host=$1
echo "looking around"
waited=0
until [ -e "$CKGIT_CACHE_SIGNALS/go" ]; do
  waited=$((waited + 1)); [ "$waited" -lt 600 ] || { echo "never told to go on"; exit 1; }
  sleep .2
done
if [ -e "$host/tools" ]; then echo "tools $(cat "$host/tools/version")"; else echo "no tools"; fi
find / -name 'ck-secret*' 2>/dev/null | sed 's/^/found /'
for place in etc keys home second repos state build cache backup; do
  [ ! -e "$host/$place" ] || echo "found $host/$place"
  case "$host" in /mnt/*|/tmp/*|/var/tmp/*|/run/*) continue ;; esac  # the step's own
  if mkdir -p "$host/$place" 2>/dev/null; then echo "made $host/$place"; fi
done
[ ! -e "$HOME/ck-secret" ] || echo "found its home"
find / \( -path /proc -o -path /mnt -o -path /tmp -o -path /var/tmp -o -path /run -o -path /dev \) -prune \
  -o -type d -writable -print 2>/dev/null | sed 's/^/may write to /'
echo "looked around"
LOOK
  cat > "$test_root/look/.ckgit/ci.yml" <<YML
version: 1
cache: [signals]
jobs:
  - name: look
    steps:
      - run: sh look.sh $host
YML
  git -C "$test_root/look" add -A
  git -C "$test_root/look" -c user.email=t@example.invalid -c user.name=Test commit -q -m look
  git -C "$host/repos" -c init.defaultBranch=main init --bare -q look.git
  git -C "$test_root/look" push -q "$host/repos/look.git" main
  "$CKGIT_ADMIN" ci enable look --config "$host/etc/server.ini" >/dev/null || fail "ci enable (look) failed"
  "$CKGIT_ADMIN" ci trigger look --ref main --config "$host/etc/server.ini" >/dev/null || fail "ci trigger (look) failed"
  HOME="$host/home" "$CK_CI_RUNNER" serve --config "$host/etc/server.ini" --once > "$test_root/look.out" 2>&1 &
  runner_pid=$!
  attempt=0
  until grep -rqs "looking around" "$host/state/ci/runs/look"; do
    if ! kill -0 "$runner_pid" 2>/dev/null; then
      grep -q 'ci_allow_degraded=true' "$test_root/look.out" && break  # no namespaces on this machine
      cat "$test_root/look.out" >&2; fail "the step that looks around never started"
    fi
    attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "the step that looks around never started"
    sleep .1
  done
  if kill -0 "$runner_pid" 2>/dev/null; then
    # The first backup is made while the step runs.
    mkdir -m 700 "$host/backup"; echo secret > "$host/backup/ck-secret"
    touch "$host/cache/look/signals/go"
    wait "$runner_pid" || { cat "$test_root/look.out" >&2; fail "serve (look) failed"; }
    looked=$(cat "$host"/state/ci/runs/look/*/steps/0.log)
    [ "$looked" = "looking around
$tools
looked around" ] || { echo "$looked" >&2; fail "a build step sees or writes what is not its own"; }
  else
    echo "note: no Linux namespaces here; what a step sees was not tested"
  fi
  runner_pid=''
fi

# A tag push turns the same build's artifacts into a durable release.
git -C "$work" -c user.email=t@example.invalid -c user.name=Test tag -a -m 'Release 1.0' v1.0.0
git -C "$work" push -q "$repos/demo.git" v1.0.0
tag_id=$(git -C "$work" rev-parse v1.0.0)
printf '%s %s refs/tags/v1.0.0\n' "$(printf '0%.0s' $(seq 1 40))" "$tag_id" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=demo \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "post-receive failed for the tag"
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once >/dev/null 2>&1 || fail "serve (tag) failed"
[ -f "$state/releases/demo/v1.0.0/release.ini" ] || fail "the release record was not written"
[ -f "$state/releases/demo/v1.0.0/build.tar" ] || fail "the release asset was not stored"
grep -q "status=success" "$(ls "$state"/ci/runs/demo/*/run.ini | sort | tail -n1)" || fail "the tag build did not succeed"

attempt=0
while :; do
  curl --path-as-is --max-time 60 --silent -o "$test_root/rel.html" "$base/project/demo/releases" || fail "curl releases"
  grep -q "v1.0.0" "$test_root/rel.html" && break
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/rel.html"; fail "releases page never showed the tag"; }
  sleep .1
done
grep -q "/project/demo/releases/v1.0.0/build" "$test_root/rel.html" || fail "releases page has no asset link"
curl --path-as-is --max-time 60 --silent -o "$test_root/rel.tar" \
  "$base/project/demo/releases/v1.0.0/build" || fail "curl release asset"
tar -tf "$test_root/rel.tar" | grep -q 'out/artifact.txt' || fail "release asset is not the expected bundle"
# Building the tag again replaces the file under this address: a browser has to
# ask each time, and is told when its copy is still the current one.
curl --path-as-is --max-time 60 --silent -I -o "$test_root/rel.hdr" "$base/project/demo/releases/v1.0.0/build" || fail "head release asset"
tr -d '\r' <"$test_root/rel.hdr" | grep -Fixq 'Cache-Control: private, no-cache' || { cat "$test_root/rel.hdr"; fail "a release asset may be kept unchecked"; }
rel_etag=$(tr -d '\r' <"$test_root/rel.hdr" | sed -n 's/^[Ee][Tt]ag: //p')
code=$(curl --path-as-is --max-time 60 --silent -H "If-None-Match: $rel_etag" -o /dev/null -w '%{http_code}:%{size_download}' \
  "$base/project/demo/releases/v1.0.0/build")
[ "$code" = 304:0 ] || fail "an unchanged release asset was sent again ($code)"

# WP7: `ckgit release list|download`. list goes over the SSH control RPC; a
# stub ssh hands the forced command straight to ck-git-shell against the same
# live control socket the curl checks above used, exactly as a real sshd
# would for this key. download then fetches the asset directly from the
# already-running dashboard with --dashboard-url, bypassing the interactive
# SSH tunnel `ckgit web` would otherwise open.
mkdir -p "$test_root/ssh-bin"
printf '%s\n' \
  '#!/bin/sh' \
  'for argument do request=$argument; done' \
  'SSH_ORIGINAL_COMMAND="$request" exec "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$REPOS" --control-socket "$CONTROL_SOCKET" --state-root "$STATE"' \
  >"$test_root/ssh-bin/ssh"
chmod 0700 "$test_root/ssh-bin/ssh"
printf '%s\n' \
  'schema_version=1' \
  'client_id=mac-studio' \
  'display_name=Mac Studio' \
  'server=ckgit@rpi4' \
  'remote_name=ckgit' \
  'public_path_mode=basename' >"$test_root/client.ini"

list_output=$(PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
  CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release list demo --config "$test_root/client.ini") \
  || fail "ckgit release list failed"
case "$list_output" in
  *v1.0.0*build*) ;;
  *) echo "$list_output" >&2; fail "release list did not show the tagged release and its asset" ;;
esac

json_output=$(PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
  CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release list demo --config "$test_root/client.ini" --json) \
  || fail "ckgit release list --json failed"
case "$json_output" in
  *'"schema_version":1'*'"tag":"v1.0.0"'*'"name":"build"'*) ;;
  *) echo "$json_output" >&2; fail "release list --json did not report the fixture release" ;;
esac

mkdir -p "$test_root/dl"
download_output=$(PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
  CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release download demo --config "$test_root/client.ini" \
  --dashboard-url "$base" --into "$test_root/dl") || fail "ckgit release download failed"
case "$download_output" in
  *verified*) ;;
  *) echo "$download_output" >&2; fail "release download did not report a verified checksum" ;;
esac
[ -f "$test_root/dl/build.tar" ] || fail "release download did not write build.tar"
downloaded_sha=$(sha256sum "$test_root/dl/build.tar" 2>/dev/null | cut -d' ' -f1)
[ -n "$downloaded_sha" ] || downloaded_sha=$(shasum -a 256 "$test_root/dl/build.tar" | cut -d' ' -f1)
listed_sha=$(printf '%s\n' "$json_output" | sed -n 's/.*"sha256":"\([0-9a-f]*\)".*/\1/p')
[ -n "$listed_sha" ] || fail "could not extract the listed sha256 from the JSON report"
[ "$downloaded_sha" = "$listed_sha" ] || fail "downloaded asset sha256 does not match the listing"
tar -tf "$test_root/dl/build.tar" | grep -q 'out/artifact.txt' || fail "downloaded release asset is not the expected bundle"

# CLI-07: download must use a unique O_EXCL|O_NOFOLLOW staging file, never the
# fixed .NAME.tar.partial path.
printf 'untouched\n' > "$test_root/decoy.txt"
ln -s "$test_root/decoy.txt" "$test_root/dl/.build.tar.partial"
PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
  CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release download demo --config "$test_root/client.ini" \
  --dashboard-url "$base" --into "$test_root/dl" >/dev/null || fail "release download with pre-existing .partial symlink failed"
[ "$(cat "$test_root/decoy.txt")" = 'untouched' ] || fail "release download followed or overwrote .build.tar.partial symlink"

# FEAT-11: release download --output PATH writes directly to exact path and rejects existing directories
PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
  CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release download demo --config "$test_root/client.ini" \
  --dashboard-url "$base" --output "$test_root/dl/custom-out.tar" >/dev/null \
  || fail "release download --output failed"
cmp -s "$test_root/dl/custom-out.tar" "$test_root/dl/build.tar" || fail "release download --output bytes differ"
if PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
  CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release download demo --config "$test_root/client.ini" \
  --dashboard-url "$base" --output "$test_root/dl" >/dev/null 2>&1; then
  fail "release download --output accepted an existing directory"
fi

# CLI-08: client HTTP helper accepts HTTP/1.0 200 responses and streams body directly.
if command -v python3 >/dev/null 2>&1; then
  mkdir -p "$test_root/dl10"
  python3 - "$test_root/dl/build.tar" "$test_root/http10.port" <<'PY' &
import socket, sys
payload = open(sys.argv[1], "rb").read()
srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.bind(("127.0.0.1", 0))
srv.listen(1)
open(sys.argv[2], "w").write(str(srv.getsockname()[1]))
conn, _ = srv.accept()
conn.recv(4096)
conn.sendall(b"HTTP/1.0 200 OK\r\nContent-Type: application/x-tar\r\n\r\n" + payload)
conn.close()
srv.close()
PY
  http10_pid=$!
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    [ -s "$test_root/http10.port" ] && break
    sleep 0.05
  done
  http10_port=$(cat "$test_root/http10.port")
  PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
    CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" release download demo --config "$test_root/client.ini" \
    --dashboard-url "http://127.0.0.1:$http10_port" --into "$test_root/dl10" >/dev/null \
    || fail "release download rejected HTTP/1.0 200 response"
  wait "$http10_pid" || true
  cmp -s "$test_root/dl10/build.tar" "$test_root/dl/build.tar" || fail "HTTP/1.0 downloaded file mismatch"
fi

# --- ckgit ci: inspection over the restricted control channel ---------------
# The same stub ssh and live daemon; every read-only ci command against the two
# finished demo runs (the branch build and the tag build).
ci() {
  PATH="$test_root/ssh-bin:$PATH" CK_GIT_SHELL="$CK_GIT_SHELL" REPOS="$repos" STATE="$state" \
    CONTROL_SOCKET="$test_root/control.sock" "$CKGIT" ci "$@" --config "$test_root/client.ini"
}
tag_run=$(basename "$(dirname "$(ls "$state"/ci/runs/demo/*/run.ini | sort | tail -n1)")")
[ "$tag_run" != "$run_id" ] || fail "the tag build did not record its own run"

status_output=$(ci status --project demo) || fail "ckgit ci status failed"
case "$status_output" in
  *'demo: CI enabled'*'latest'*success*"$tag_run"*) ;;
  *) echo "$status_output" >&2; fail "ci status did not report the latest run" ;;
esac
overview=$(ci status --all --json) || fail "ckgit ci status --all failed"
case "$overview" in
  *'"schema_version":1'*'"name":"demo","ci_enabled":true'*"\"run_id\":\"$tag_run\""*'"name":"other","ci_enabled":false,"latest":null'*) ;;
  *) echo "$overview" >&2; fail "ci status --all did not report every hosted project" ;;
esac

# Inside the paired checkout the project needs no --project.
git -C "$work" remote add ckgit ckgit@rpi4:demo.git
list_output=$(cd "$work" && ci list) || fail "ckgit ci list from the paired checkout failed"
case "$list_output" in
  *STATUS*REF*COMMIT*v1.0.0*"$tag_run"*main*"$run_id"*) ;;
  *) echo "$list_output" >&2; fail "ci list did not show the newest run first" ;;
esac
[ "$(cd "$work" && ci list --limit 1 | grep -c '[0-9]-[0-9a-f]\{8\}')" = 1 ] || fail "ci list --limit 1 listed more"
list_json=$(cd "$work" && ci list --json) || fail "ckgit ci list --json failed"
case "$list_json" in
  *'"project":"demo"'*"\"run_id\":\"$tag_run\""*'"display_status":"success"'*"\"run_id\":\"$run_id\""*) ;;
  *) echo "$list_json" >&2; fail "ci list --json did not report both runs" ;;
esac

show_output=$(ci show "$run_id" --project demo) || fail "ckgit ci show failed"
case "$show_output" in
  *"Run $run_id of demo"*'status:'*success*"commit:    $commit"*'runner:    primary'*'Steps:'*'0 '*build*'exit 0'*'Artifacts:'*build*sha256*) ;;
  *) echo "$show_output" >&2; fail "ci show did not describe the run, its step, and its artifact" ;;
esac
show_json=$(ci show "$run_id" --project demo --json) || fail "ckgit ci show --json failed"
case "$show_json" in
  *'"runner":"primary","attempt":1,"steps":['*'"index":0,"name":"build","exit_code":0'*'"artifacts":[{"name":"build"'*) ;;
  *) echo "$show_json" >&2; fail "ci show --json did not report steps and artifacts" ;;
esac

log_output=$(ci log "$run_id" --project demo) || fail "ckgit ci log failed"
[ "$log_output" = "$(cat "$run_dir/steps/0.log")" ] || fail "ci log did not print the raw step log"
follow_output=$(ci log "$run_id" 0 --project demo --follow) || fail "ckgit ci log --follow of a finished step failed"
[ "$follow_output" = "$log_output" ] || fail "ci log --follow of a finished step differs from the log"

# A run that ends after a step has finished and before another one began, as
# when it is cancelled just then: following it ends well.
ending_run=00000000001727000001-abcd1234
ending_dir="$state/ci/runs/demo/$ending_run"
(umask 077; mkdir -p "$ending_dir/steps"; echo only-step > "$ending_dir/steps/0.log")
ending_record() { # STATUS FINISHED [STEP]
  (umask 077; cat > "$ending_dir/run.ini.tmp" <<RECORD
schema_version=4
run_id=$ending_run
project=demo
ref_hex=726566732f68656164732f6d61696e
commit=$commit
status=$1
started_epoch=1727000001
finished_epoch=$2
heartbeat_epoch=$(date +%s)
runner=primary
attempt=1
parent_run_id=
workflow_job=
detail_hex=
step_count=$(($# - 2))
RECORD
    [ "$#" -lt 3 ] || echo "step=$3" >> "$ending_dir/run.ini.tmp")
  mv "$ending_dir/run.ini.tmp" "$ending_dir/run.ini"
}
ending_record running 0
ci log "$ending_run" --project demo --follow >"$test_root/ending.out" 2>"$test_root/ending.err" &
follow_pid=$!
attempt=0
until grep -q only-step "$test_root/ending.out"; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/ending.err" >&2; fail "ci log --follow never showed the step"; }
  sleep .1
done
ending_record running 0 0,0,0,6275696c64
sleep 2 # by now it waits for the next step
kill -0 "$follow_pid" 2>/dev/null || { cat "$test_root/ending.err" >&2; fail "ci log --follow did not wait for the next step"; }
ending_record cancelled "$(date +%s)" 0,0,0,6275696c64
wait "$follow_pid" || { cat "$test_root/ending.err" >&2; fail "ci log --follow failed when the run ended between two steps"; }
follow_pid=''
[ "$(cat "$test_root/ending.out")" = only-step ] || fail "ci log --follow did not print the step once"
rm -rf "$ending_dir"

artifacts_output=$(ci artifacts "$run_id" --project demo) || fail "ckgit ci artifacts failed"
case "$artifacts_output" in
  *build*sha256*expires*) ;;
  *) echo "$artifacts_output" >&2; fail "ci artifacts did not list the build bundle" ;;
esac
mkdir -p "$test_root/ci-dl"
download_output=$(ci download "$run_id" build --project demo --dashboard-url "$base" --into "$test_root/ci-dl") \
  || fail "ckgit ci download failed"
case "$download_output" in
  *verified*) ;;
  *) echo "$download_output" >&2; fail "ci download did not verify the artifact" ;;
esac
cmp -s "$test_root/ci-dl/build.tar" "$run_dir/artifacts/build.tar" || fail "ci download did not write the stored bundle"
if ci download "$run_id" missing --project demo --dashboard-url "$base" --into "$test_root/ci-dl" 2>/dev/null; then
  fail "ci download accepted an artifact the run does not have"
fi

watch_output=$(ci watch --project demo --interval 1) || fail "ckgit ci watch of a successful run did not exit 0"
case "$watch_output" in
  *"Watching run $tag_run"*'step 0 build: exit 0'*success*) ;;
  *) echo "$watch_output" >&2; fail "ci watch did not report the newest run's steps and result" ;;
esac

set +e
ci show 00000000000000000000-deadbeef --project demo >/dev/null 2>"$test_root/ci.err"; unknown_run=$?
ci list --project nosuch >/dev/null 2>"$test_root/ci-project.err"; unknown_project=$?
set -e
[ "$unknown_run" = 1 ] && grep -q 'has no CI run' "$test_root/ci.err" || fail "an unknown run was not reported"
[ "$unknown_project" = 1 ] && grep -q 'is not a hosted project' "$test_root/ci-project.err" ||
  fail "an unknown project was not reported"

# The dashboard's cancel POST above targeted this finished run; its marker is
# harmless, but removed so the checks below see what the client does.
rm -f "$run_dir/cancel"
finished_cancel=$(ci cancel "$run_id" --project demo --yes) || fail "cancelling a finished run should not fail"
case "$finished_cancel" in
  *'already finished'*) ;;
  *) echo "$finished_cancel" >&2; fail "ci cancel did not leave a finished run alone" ;;
esac
[ ! -e "$run_dir/cancel" ] || fail "cancelling a finished run wrote a cancel marker"
# The daemon itself refuses to cancel a finished run, and has no log for a
# step the finished run never reached.
rpc() {
  SSH_ORIGINAL_COMMAND="$1" "$CK_GIT_SHELL" --client-id mac-studio --repo-root "$repos" \
    --control-socket "$test_root/control.sock" --state-root "$state"
}
reply=$(rpc "ckgit-rpc 1 ci-cancel demo $run_id") && fail "the daemon cancelled a finished run"
[ "$reply" = 'error finished the CI run already finished' ] || fail "unexpected finished-run cancel reply: $reply"
[ ! -e "$run_dir/cancel" ] || fail "the daemon wrote a cancel marker for a finished run"
reply=$(rpc "ckgit-rpc 1 ci-log demo $run_id 1 0") && fail "the daemon served a log for a step never run"
[ "$reply" = 'error nolog no log for this CI step' ] || fail "unexpected missing-log reply: $reply"
reply=$(rpc "ckgit-rpc 1 ci-log demo $run_id 0 0") || fail "the daemon did not serve a finished step's log"
case "$reply" in 'ok end 0 '[1-9]*) ;; *) fail "a finished step's whole log should end in one chunk: $reply" ;; esac

# lint is offline: the committed workflow, the working tree, and a broken file.
lint_output=$(cd "$work" && XDG_CONFIG_HOME="$test_root/no-client-config" "$CKGIT" ci lint --rev HEAD) || fail "ckgit ci lint --rev HEAD failed"
case "$lint_output" in
  *'valid (version 1)'*'jobs: 1'*'build: 1 step; artifact build (out)'*'Not checked locally:'*) ;;
  *) echo "$lint_output" >&2; fail "ci lint did not summarize the committed workflow" ;;
esac
printf 'version: 1\njobs:\n  - name: build\n    stepz: []\n' >"$test_root/broken.yml"
if "$CKGIT" ci lint "$test_root/broken.yml" 2>"$test_root/lint.err"; then fail "ci lint accepted a broken workflow"; fi
grep -q "unknown key 'stepz' (line 4)" "$test_root/lint.err" || { cat "$test_root/lint.err" >&2; fail "ci lint did not name the error"; }
grep -q '^> 4 ' "$test_root/lint.err" || fail "ci lint did not show the failing line"

cat > "$test_root/schedules.yml" <<'YML'
version: 1
on:
  schedule: ['15 3 1 JAN *', '0 0 31 2 *']
jobs:
  - name: build
    timeout_minutes: 20
    steps:
      - run: [true]
    artifacts:
      paths: [out]
      when: on_failure
YML
lint_output=$("$CKGIT" ci lint "$test_root/schedules.yml") || fail "ci lint refused schedules"
case "$lint_output" in
  *'schedule: 15 3 1 JAN * (next: 2'*'-01-01 03:15, 2'*'-01-01 03:15, 2'*'-01-01 03:15 UTC)'*'schedule: 0 0 31 2 * (next: never'*'build: 1 step, at most 20 min; artifact build (out; when the job failed)'*) ;;
  *) echo "$lint_output" >&2; fail "ci lint did not show the next scheduled times and limits" ;;
esac

# Deleting the tag drops its release and every asset.
printf '%s %s refs/tags/v1.0.0\n' "$tag_id" "$(printf '0%.0s' $(seq 1 40))" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=demo \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "post-receive failed for the tag deletion"
[ ! -e "$state/releases/demo/v1.0.0" ] || fail "the release survived its tag being deleted"

# --- A queued job is visible, and cancellable, before any runner claims it -
# The dashboard publishes a job as a Pending run (same id as the job) the
# moment it is queued — via the hook's own "refresh" RPC to the already-
# running daemon above, the same nudge every other push in this script uses —
# and its Cancel marker is honored by the runner before it does anything else.
queued_work="$test_root/queued-work"
git -c init.defaultBranch=main init -q "$queued_work"
mkdir -p "$queued_work/.ckgit"
cat > "$queued_work/.ckgit/ci.yml" <<'YML'
version: 1
jobs:
  - name: build
    steps:
      - run: sh -ec 'echo integ-queued-should-not-run'
YML
git -C "$queued_work" add -A
git -C "$queued_work" -c user.email=t@example.invalid -c user.name=Test commit -q -m queued
queued_commit=$(git -C "$queued_work" rev-parse HEAD)
git -C "$repos" -c init.defaultBranch=main init --bare -q queued.git
git -C "$queued_work" push -q "$repos/queued.git" main
"$CKGIT_ADMIN" ci enable queued --config "$test_root/server.ini" >/dev/null || fail "ci enable (queued) failed"

# No runner is running at this point in the script, so the push only ever
# queues the job — it must already read back as a Pending run, both on disk
# and (through the live refresh RPC) on the dashboard.
printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$queued_commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=queued \
      CKGIT_REPOSITORY_ROOT="$repos" CKGIT_CONTROL_SOCKET="$test_root/control.sock" \
      "$CKGIT_POST_RECEIVE" || fail "post-receive (queued) failed"
ls "$state"/ci/spool/*.ini >/dev/null 2>&1 || fail "the queued push did not queue a job"

queued_ini=$(ls "$state"/ci/runs/queued/*/run.ini 2>/dev/null | head -n1 || true)
[ -n "$queued_ini" ] || fail "the queued job has no run record before any runner claimed it"
grep -q "status=pending" "$queued_ini" || { cat "$queued_ini"; fail "the queued job's run record is not Pending"; }
queued_run=$(basename "$(dirname "$queued_ini")")

"$CKGIT_ADMIN" ci runs queued --state-root "$state" | grep -q "pending" || fail "ci runs did not show the job as pending"

attempt=0
while :; do
  curl --path-as-is --max-time 60 --silent -o "$test_root/queued.html" "$base/project/queued/ci" \
    || fail "curl queued ci page"
  grep -q "ci-status ci-pending" "$test_root/queued.html" && break
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/queued.html"; fail "CI page never showed the queued job as pending"; }
  sleep .1
done

curl --path-as-is --max-time 60 --silent -o "$test_root/queued-run.html" "$base/project/queued/ci/$queued_run" \
  || fail "curl queued run page"
grep -q "Queued" "$test_root/queued-run.html" || fail "the queued run's own page does not explain it is waiting"
grep -q "$queued_run/cancel" "$test_root/queued-run.html" || fail "the queued run's page has no cancel form"

# Cancel it from a paired device while it is still sitting in the spool: the
# client previews first, and only a confirmed request ends it.
preview=$(ci cancel "$queued_run" --project queued --dry-run) || fail "ckgit ci cancel --dry-run failed"
case "$preview" in
  *"Cancel run $queued_run of queued"*pending*'Preview only; nothing was cancelled.'*) ;;
  *) echo "$preview" >&2; fail "ci cancel --dry-run did not preview the queued run" ;;
esac
grep -q "status=pending" "$queued_ini" || fail "a cancel preview changed the run"
unconfirmed=$(ci cancel "$queued_run" --project queued </dev/null) || fail "an unconfirmed ci cancel failed"
case "$unconfirmed" in *'Preview only'*) ;; *) fail "ci cancel without a terminal or --yes did not stop at the preview" ;; esac
grep -q "status=pending" "$queued_ini" || fail "an unconfirmed cancel changed the run"
confirmed=$(ci cancel "$queued_run" --project queued --yes) || fail "ckgit ci cancel --yes failed"
case "$confirmed" in *'Requested cancellation'*) ;; *) echo "$confirmed" >&2; fail "ci cancel --yes did not request it" ;; esac
# No runner has it, so there is nobody to wait for.
grep -q "status=cancelled" "$queued_ini" || { cat "$queued_ini"; fail "a queued run did not end when it was cancelled"; }
attempt=0
while :; do
  curl --path-as-is --max-time 60 --silent -o "$test_root/queued-project.html" "$base/project/queued" || fail "curl queued project"
  grep -q 'CI cancel requested' "$test_root/queued-project.html" && break
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "the project events did not record who cancelled"
  sleep .1
done
grep -q 'CI cancel requested · <strong>mac-studio</strong>' "$test_root/queued-project.html" ||
  fail "the cancel event does not name the requesting device"
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once >/dev/null 2>&1 || fail "serve (queued) failed"
grep -q "status=cancelled" "$queued_ini" || { cat "$queued_ini"; fail "the pre-cancelled job did not record Cancelled"; }
set +e
queued_watch=$(ci watch "$queued_run" --project queued --interval 1); queued_watch_status=$?
set -e
[ "$queued_watch_status" = 5 ] || { echo "$queued_watch" >&2; fail "ci watch of a cancelled run should exit 5 (got $queued_watch_status)"; }
case "$queued_watch" in *cancelled*) ;; *) fail "ci watch did not report the cancelled result" ;; esac
[ -z "$(ls -A "$state/ci/runs/queued/$queued_run/steps" 2>/dev/null || true)" ] || \
  fail "a step ran even though the job was cancelled before any runner claimed it"
[ -z "$(ls -A "$state/ci/spool" 2>/dev/null || true)" ] || fail "the spool was not drained after the queued run was claimed"

# --- A run with several jobs -------------------------------------------------
# One passes, one fails, and one asks for a runner nobody registered.
multi_work="$test_root/multi-work"
git -c init.defaultBranch=main init -q "$multi_work"
mkdir -p "$multi_work/.ckgit"
cat > "$multi_work/.ckgit/ci.yml" <<'YML'
version: 2
jobs:
  - name: good
    runs_on: [primary]
    steps:
      - run: echo integ-good
  - name: bad
    runs_on: [primary]
    steps:
      - name: prepare
        run: echo integ-prepare
      - name: check
        run: sh -c 'echo integ-the-reason; exit 3'
  - name: render
    runs_on: [gpu]
    steps:
      - run: echo integ-render
YML
git -C "$multi_work" add -A
git -C "$multi_work" -c user.email=t@example.invalid -c user.name=Test commit -q -m multi
multi_commit=$(git -C "$multi_work" rev-parse HEAD)
git -C "$repos" -c init.defaultBranch=main init --bare -q multi.git
git -C "$multi_work" push -q "$repos/multi.git" main
"$CKGIT_ADMIN" ci enable multi --config "$test_root/server.ini" >/dev/null || fail "ci enable (multi) failed"
printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$multi_commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=multi \
      CKGIT_REPOSITORY_ROOT="$repos" CKGIT_CONTROL_SOCKET="$test_root/control.sock" \
      "$CKGIT_POST_RECEIVE" || fail "post-receive (multi) failed"
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once >/dev/null 2>&1 || fail "serve (multi) failed"
multi_run=$(sed -n 's/^parent_run_id=\(..*\)$/\1/p' "$state"/ci/runs/multi/*/run.ini | head -n1)
[ -n "$multi_run" ] || fail "the workflow recorded no jobs"

why='no registered runner has the labels gpu'
for view in "show $multi_run" status; do
  # shellcheck disable=SC2086
  shown=$(ci $view --project multi) || fail "ckgit ci $view failed for a waiting run"
  case "$shown" in *"$why"*) ;; *) echo "$shown" >&2; fail "ci $view does not say why the run waits" ;; esac
  # shellcheck disable=SC2086
  shown=$(ci $view --project multi --json) || fail "ckgit ci $view --json failed for a waiting run"
  case "$shown" in
    *'"waiting":[{'*'"kind":"no-runner"'*'"labels":["gpu"]'*) ;;
    *) echo "$shown" >&2; fail "ci $view --json does not say why the run waits" ;;
  esac
done
curl --path-as-is --max-time 60 --silent -o "$test_root/multi-run.html" "$base/project/multi/ci/$multi_run" ||
  fail "curl waiting run page"
grep -q "$why" "$test_root/multi-run.html" || fail "the run page does not say why the run waits"

multi_log=$(ci log "$multi_run" --project multi 2>"$test_root/log.err") || fail "ci log of a run with one failed job failed"
[ "$multi_log" = integ-the-reason ] || fail "ci log did not show the failed job: $multi_log"
grep -q 'job bad (failure)' "$test_root/log.err" || { cat "$test_root/log.err" >&2; fail "ci log did not say which job it shows"; }
[ "$("$CKGIT_ADMIN" ci log multi "$multi_run" --config "$test_root/server.ini" 2>/dev/null)" = integ-the-reason ] ||
  fail "ckgit-admin ci log did not show the failed job"
ci watch --project multi --job good --interval 1 >/dev/null || fail "ci watch --job without a run did not watch the newest"

preview=$(ci cancel "$multi_run" --project multi --dry-run) || fail "ci cancel --dry-run of a workflow failed"
case "$preview" in
  *'good success'*'bad failure'*'render pending'*'end at once'*) ;;
  *) echo "$preview" >&2; fail "ci cancel --dry-run did not describe the jobs" ;;
esac
ci cancel "$multi_run" --project multi --yes >/dev/null || fail "ci cancel of a waiting workflow failed"
grep -q '^status=pending' "$state/ci/runs/multi/$multi_run/run.ini" && fail "the workflow did not end when it was cancelled"
if ci log "$(printf '%s' "$multi_run")" --project multi --job nosuch >/dev/null 2>&1; then fail "ci log accepted an unknown job"; fi

rerun=$("$CKGIT_ADMIN" ci rerun multi "$multi_run" --failed --config "$test_root/server.ini") || fail "ci rerun --failed failed"
case "$rerun" in
  *'Jobs to run: bad, render'*'Results taken over: good'*) ;;
  *) echo "$rerun" >&2; fail "ci rerun --failed did not say what it does" ;;
esac
again=$(printf '%s\n' "$rerun" | sed -n 's/^Queued CI rerun \([^ ]*\) .*/\1/p')
curl --path-as-is --max-time 60 --silent -o "$test_root/again.html" "$base/project/multi/ci/$again" || fail "curl rerun page"
grep -q "/project/multi/ci/$multi_run" "$test_root/again.html" || fail "a repeated run does not link to the original"
ci cancel "$again" --project multi --yes >/dev/null || fail "ci cancel of a queued re-run failed"
[ -z "$(ls "$state"/ci/groups/*.unpublished 2>/dev/null || true)" ] || fail "a cancelled re-run still holds its branch"

# --- Live cancellation -----------------------------------------------------
# A long-running build is stopped on request: ckgit-admin drops the cancel
# marker, the runner kills the step's process group and records the run as
# cancelled, well before the step's own sleep would finish.
cancel_work="$test_root/cancel-work"
git -c init.defaultBranch=main init -q "$cancel_work"
mkdir -p "$cancel_work/.ckgit"
cat > "$cancel_work/.ckgit/ci.yml" <<'YML'
version: 1
jobs:
  - name: build
    steps:
      - run: sh -ec 'echo integ-cancel-start; sleep 45; echo integ-cancel-END'
YML
git -C "$cancel_work" add -A
git -C "$cancel_work" -c user.email=t@example.invalid -c user.name=Test commit -q -m slow
slow_commit=$(git -C "$cancel_work" rev-parse HEAD)
git -C "$repos" -c init.defaultBranch=main init --bare -q slow.git
git -C "$cancel_work" push -q "$repos/slow.git" main
"$CKGIT_ADMIN" ci enable slow --config "$test_root/server.ini" >/dev/null || fail "ci enable (slow) failed"
printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$slow_commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=slow \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "post-receive (slow) failed"

# Run the spool in the background (not --once) so the build stays in progress.
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" > "$test_root/runner.log" 2>&1 &
runner_pid=$!

attempt=0; slow_ini=''
while :; do
  slow_ini=$(ls "$state"/ci/runs/slow/*/run.ini 2>/dev/null | head -n1 || true)
  { [ -n "$slow_ini" ] && grep -q "status=running" "$slow_ini"; } && break
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/runner.log" >&2; fail "the slow run never started"; }
  sleep .1
done
slow_run=$(basename "$(dirname "$slow_ini")")
grep -q "^heartbeat_epoch=" "$slow_ini" || fail "the running record carries no heartbeat"

# Cancelling an unknown run is refused; the CLI lists the in-progress run.
"$CKGIT_ADMIN" ci cancel slow 00000000000000000000-deadbeef --state-root "$state" 2>/dev/null \
  && fail "cancelling an unknown run should fail" || true
"$CKGIT_ADMIN" ci runs slow --state-root "$state" | grep -q "$slow_run" || fail "ci runs did not list the run"

# Follow the live step and watch the run from a paired device, then cancel it
# on the server; both clients must end on their own once the run is cancelled.
ci log "$slow_run" --project slow --follow >"$test_root/follow.out" 2>"$test_root/follow.err" &
follow_pid=$!
ci watch "$slow_run" --project slow --interval 1 >"$test_root/watch.out" 2>&1 &
watch_pid=$!
attempt=0
until grep -q integ-cancel-start "$test_root/follow.out" 2>/dev/null; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/follow.err" >&2; fail "ci log --follow never showed the live step"; }
  sleep .1
done
live_status=$(ci status --project slow) || fail "ckgit ci status of a running run failed"
case "$live_status" in
  *latest*running*"$slow_run"*) ;;
  *) echo "$live_status" >&2; fail "ci status did not show the live run" ;;
esac

# Request cancellation via the CLI; the runner stops the build promptly.
"$CKGIT_ADMIN" ci cancel slow "$slow_run" --state-root "$state" >/dev/null || fail "ci cancel failed"
attempt=0
while :; do
  grep -q "status=cancelled" "$slow_ini" && break
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$slow_ini"; fail "the run was not cancelled in time"; }
  sleep .1
done
grep -rq "integ-cancel-END" "$state"/ci/runs/slow/*/steps/ && fail "the cancelled step ran to completion" || true
attempt=0
while kill -0 "$follow_pid" 2>/dev/null || kill -0 "$watch_pid" 2>/dev/null; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "ci log --follow or ci watch did not end with the run"
  sleep .1
done
wait "$follow_pid" || { cat "$test_root/follow.err" >&2; fail "ci log --follow of a cancelled run failed"; }
set +e
wait "$watch_pid"; slow_watch_status=$?
watch_pid=''
set -e
[ "$slow_watch_status" = 5 ] || { cat "$test_root/watch.out" >&2; fail "ci watch of a cancelled run should exit 5"; }
grep -q 'running step 0' "$test_root/watch.out" || fail "ci watch did not report the running step"
grep -q "Run $slow_run cancelled" "$test_root/watch.out" || fail "ci watch did not report the cancellation"
grep -q integ-cancel-END "$test_root/follow.out" && fail "ci log --follow printed output the cancelled step never wrote"

kill -TERM "$runner_pid" 2>/dev/null || true
wait "$runner_pid" 2>/dev/null || true
runner_pid=''

# The existing workflow controls supersession, read from each pushed commit.
policy_work="$test_root/policy-work"
git -c init.defaultBranch=main init -q "$policy_work"
git -C "$repos" -c init.defaultBranch=main init --bare -q policy.git
mkdir -p "$policy_work/.ckgit"
printf 'version: 1\njobs:\n  - name: build\n    steps:\n      - run: true\n' > "$policy_work/.ckgit/ci.yml"
"$CKGIT_ADMIN" ci enable policy --config "$test_root/server.ini" >/dev/null
policy_push() {
  git -C "$policy_work" add -A
  git -C "$policy_work" -c user.email=t@example.invalid -c user.name=Test commit --allow-empty -qm policy
  policy_commit=$(git -C "$policy_work" rev-parse HEAD)
  git -C "$policy_work" push -q "$repos/policy.git" main
  printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$policy_commit" |
    env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=policy \
        CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE"
}
policy_pending() {
  grep -l '^status=pending$' "$state"/ci/runs/policy/*/run.ini | wc -l | tr -d ' '
}
policy_push
policy_push
[ "$(policy_pending)" = 1 ] || fail "default did not supersede pending branch run"
grep -l '^status=cancelled$' "$state"/ci/runs/policy/*/run.ini >/dev/null || fail "superseded history missing"
printf '\nauto_cancel: false\n' >> "$policy_work/.ckgit/ci.yml"
policy_push
policy_push
[ "$(policy_pending)" = 3 ] || fail "existing workflow opt-out did not retain all commits"
sed '/auto_cancel:/d' "$policy_work/.ckgit/ci.yml" > "$test_root/policy.yml"
mv "$test_root/policy.yml" "$policy_work/.ckgit/ci.yml"
policy_push
[ "$(policy_pending)" = 1 ] || fail "returning to default did not clear old backlog"

# An incoming push also stops an active local step through the same protocol.
printf 'version: 1\njobs:\n  - name: build\n    steps:\n      - run: sh -ec "echo auto-start; sleep 30; echo auto-end"\n' > "$policy_work/.ckgit/ci.yml"
policy_push
policy_active=$(grep -l '^status=pending$' "$state"/ci/runs/policy/*/run.ini)
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once > "$test_root/policy-runner.log" 2>&1 &
runner_pid=$!
attempt=0
while ! grep -rq auto-start "$(dirname "$policy_active")/steps"; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/policy-runner.log" "$policy_active" >&2; fail "automatic cancellation step never started"; }
  sleep .1
done
printf 'version: 1\njobs:\n  - name: build\n    steps:\n      - run: true\n' > "$policy_work/.ckgit/ci.yml"
policy_push
attempt=0
while ! grep -q '^status=cancelled$' "$policy_active"; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/policy-runner.log" "$policy_active" >&2; fail "new push did not cancel active step promptly"; }
  sleep .1
done
wait "$runner_pid" || fail "runner failed while cancelling obsolete job"
runner_pid=''
if grep -rq auto-end "$(dirname "$policy_active")/steps"; then fail "superseded step ran to completion"; fi
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once > "$test_root/policy-latest.log" 2>&1
[ "$(policy_pending)" = 0 ] || fail "replacement job remained blocked"
grep -l '^status=success$' "$state"/ci/runs/policy/*/run.ini >/dev/null || fail "replacement did not succeed"

# Job selection resolves through the immutable workflow graph, including before
# all child artifacts have been merged into the parent.
cat > "$work/.ckgit/ci.yml" <<'YML'
version: 2
jobs:
  - name: alpha
    runs_on: [primary]
    steps:
      - run: sh -ec 'echo alpha-job; sleep 3; mkdir out; echo alpha > out/value'
    artifacts:
      name: alpha
      paths: [out]
  - name: beta
    runs_on: [primary]
    steps:
      - run: sh -ec 'echo beta-job; mkdir out; echo beta > out/value'
    artifacts:
      name: beta
      paths: [out]
YML
git -C "$work" add .ckgit/ci.yml
git -C "$work" -c user.email=t@example.invalid -c user.name=Test commit -q -m distributed
git -C "$work" push -q "$repos/demo.git" main
next=$(git -C "$work" rev-parse HEAD)
printf '%s %s refs/heads/main\n' "$commit" "$next" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=demo \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE"
parent=$(basename "$(dirname "$(ls "$state"/ci/runs/demo/*/workflow.ini)")")
curl --fail --silent "$base/project/demo/ci/$parent" > "$test_root/jobs-dashboard.html"
grep -q '<h2>Jobs</h2>' "$test_root/jobs-dashboard.html" || fail 'dashboard job table missing'
grep -q '>beta</a>' "$test_root/jobs-dashboard.html" || fail 'dashboard child link missing'
if grep -q '<h2>Steps</h2>' "$test_root/jobs-dashboard.html"; then fail 'dashboard parent displayed fake steps'; fi
ci list --project demo --limit 1 --json > "$test_root/jobs-list.json"
grep -q "$parent" "$test_root/jobs-list.json" || fail 'list limit hid parent behind child runs'
ci status --project demo --json > "$test_root/jobs-status.json"
grep -q "$parent" "$test_root/jobs-status.json" || fail 'status did not select the parent workflow'
ci show "$parent" --project demo > "$test_root/jobs-pending.txt"
grep -q 'alpha  pending' "$test_root/jobs-pending.txt" || fail 'pending workflow child missing'
if grep -q '^Steps:' "$test_root/jobs-pending.txt"; then fail 'workflow parent displayed a fake running step'; fi
ci watch "$parent" --project demo --interval 1 > "$test_root/jobs-watch.txt" 2>&1 &
watch_pid=$!
attempt=0
until grep -q 'job alpha: pending' "$test_root/jobs-watch.txt"; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail 'workflow watch did not report pending jobs'
  sleep .1
done
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once > "$test_root/jobs-runner.log" 2>&1 &
runner_pid=$!
attempt=0
until grep -q 'job alpha: running on primary' "$test_root/jobs-watch.txt"; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail 'workflow watch did not report a running job'
  sleep .1
done
ci status --project demo > "$test_root/jobs-running-status.txt"
if grep -q '(step .* running)' "$test_root/jobs-running-status.txt"; then fail 'workflow status invented a parent step'; fi
wait "$runner_pid" || fail 'distributed runner failed'
runner_pid=''
wait "$watch_pid" || fail 'workflow watch did not exit successfully'
watch_pid=''
grep -q 'job beta: success on primary' "$test_root/jobs-watch.txt" || fail 'workflow watch did not report final job placement'
if grep -q 'running step' "$test_root/jobs-watch.txt"; then fail 'workflow watch invented a parent step'; fi
ci show "$parent" --project demo --json > "$test_root/jobs.json"
grep -q '"jobs":\[{"name":"alpha"' "$test_root/jobs.json" || fail 'JSON workflow jobs missing'
grep -q '"name":"beta".*"status":"success".*"runs_on":\["primary"\]' "$test_root/jobs.json" || fail 'JSON job status/placement missing'
ci show "$parent" --project demo --job beta | grep -q 'beta' || fail 'named child show failed'
[ "$(ci log "$parent" --project demo --job beta)" = 'beta-job' ] || fail 'named child log differs'
ci artifacts "$parent" --project demo --job beta | grep -q 'beta.*sha256' || fail 'named child artifact missing'
mkdir "$test_root/job-download"
ci download "$parent" beta --project demo --job beta --dashboard-url "$base" --into "$test_root/job-download" >/dev/null
[ "$(tar -xOf "$test_root/job-download/beta.tar" out/value)" = beta ] || fail 'download selected the wrong child'
if ci log "$parent" --project demo --job absent > "$test_root/missing-job.txt" 2>&1; then fail 'unknown workflow job accepted'; fi
grep -q 'workflow has no job named absent' "$test_root/missing-job.txt" || fail 'missing job error unclear'

# A recorded Windows report is displayed through the real control socket and
# HTTP handler, independent of this test host's platform. The Linux fixture
# itself does not claim LPAC execution.
beta_record=$(grep -l '^workflow_job=beta$' "$state"/ci/runs/demo/*/run.ini)
[ -n "$beta_record" ] || fail 'missing beta record'
awk '{
  if ($0 == "schema_version=4") print "schema_version=5";
  else if ($0 ~ /^execution=/) next;
  else if ($0 ~ /^detail_hex=/) { print; print "execution=1,windows,x64,lpac,denied,4294967296,64,60"; }
  else print;
}' "$beta_record" > "$beta_record.new"
chmod 600 "$beta_record.new"
mv "$beta_record.new" "$beta_record"
ci show "$parent" --project demo --job beta --json > "$test_root/execution.json"
grep -q '"execution":{"source":"runner","platform":"windows","architecture":"x64","isolation":"lpac","network":"denied","memory_bytes":4294967296,"process_limit":64,"step_timeout_seconds":60}' "$test_root/execution.json" || fail 'CLI JSON execution report missing'
ci show "$parent" --project demo --job beta > "$test_root/execution.txt"
grep -q 'windows/x64, lpac, network denied (runner-reported)' "$test_root/execution.txt" || fail 'CLI text execution report missing'
beta_id=$(basename "$(dirname "$beta_record")")
curl --fail --silent "$base/project/demo/ci/$beta_id" > "$test_root/execution.html"
grep -q 'Execution (runner-reported)' "$test_root/execution.html" || fail 'dashboard execution report missing'

# FEAT-07: ckgit-admin ci trigger and ci rerun CLI subprocesses
trigger_out=$("$CKGIT_ADMIN" ci trigger demo --ref main --config "$test_root/server.ini") \
  || fail "ckgit-admin ci trigger failed"
case "$trigger_out" in
  *"Triggered CI run "*) ;;
  *) echo "$trigger_out" >&2; fail "unexpected ci trigger output" ;;
esac
rerun_out=$("$CKGIT_ADMIN" ci rerun demo "$parent" --job beta --config "$test_root/server.ini") \
  || fail "ckgit-admin ci rerun --job failed"
case "$rerun_out" in
  *"Queued CI rerun "*) ;;
  *) echo "$rerun_out" >&2; fail "unexpected ci rerun output" ;;
esac

echo "ci_runner integration OK"
