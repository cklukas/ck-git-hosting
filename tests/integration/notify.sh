#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# End-to-end messages: a push whose CI run fails reaches a program and a web
# address on this machine through ck-outboxd, the repair is told too, and
# neither a restart nor a broken target repeats or loses anything.

set -eu
. "$(dirname "$0")/stop_process.sh"

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/cknotify.XXXXXX")
outbox_pid=''
web_pid=''
cleanup() {
  stop_process "$outbox_pid" || true
  stop_process "$web_pid" || true
  chmod -R u+w "$test_root" 2>/dev/null || true
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM
fail() {
  echo "$1" >&2
  "$CKGIT_ADMIN" notify status --json --config "$config" >"$test_root/end.log" 2>&1 || true
  for log in "$test_root"/*.log; do [ ! -f "$log" ] || sed "s|^|$(basename "$log"): |" "$log" >&2; done
  exit 1
}

: "${CKGIT_ADMIN:?CKGIT_ADMIN must point at ckgit-admin}"
: "${CK_CI_RUNNER:?CK_CI_RUNNER must point at ck-ci-runnerd}"
: "${CK_OUTBOX:?CK_OUTBOX must point at ck-outboxd}"
: "${CKGIT_POST_RECEIVE:?CKGIT_POST_RECEIVE must point at the post-receive hook}"

repos="$test_root/repos"; state="$test_root/state"; build="$test_root/build"; work="$test_root/work"
config="$test_root/server.ini"; inbox="$test_root/inbox"
mkdir -p "$repos" "$build" "$inbox"
mkdir -m 0700 "$state" "$state/secrets"
cat >"$config" <<INI
schema_version=1
repo_root=$repos
control_socket=$test_root/control.sock
state_root=$state
ci_build_root=$build
ci_allow_degraded=true
INI

# One file per message, in the order they came.
cat >"$test_root/tell.sh" <<'SH'
#!/bin/sh
set -eu
inbox=$1
number=$(ls "$inbox" | wc -l | tr -d ' ')
cat >"$inbox/.new"
mv "$inbox/.new" "$inbox/$(printf '%03d' "$number").json"
SH
chmod 0755 "$test_root/tell.sh"

messages() { ls "$inbox" | wc -l | tr -d ' '; }
wait_for_messages() {  # wait_for_messages COUNT WHAT
  attempt=0
  while [ "$(messages)" -lt "$1" ]; do
    attempt=$((attempt + 1))
    [ "$attempt" -lt 300 ] || fail "no message: $2"
    sleep .1
  done
}
last() { cat "$inbox/$(ls "$inbox" | tail -n 1)"; }
start_service() {
  "$CK_OUTBOX" serve --config "$config" >"$test_root/outbox.log" 2>&1 &
  outbox_pid=$!
  attempt=0
  until grep -q '^ck-outboxd: ready$' "$test_root/outbox.log" 2>/dev/null; do
    kill -0 "$outbox_pid" 2>/dev/null || fail "ck-outboxd ended"
    attempt=$((attempt + 1)); [ "$attempt" -lt 100 ] || fail "ck-outboxd never became ready"
    sleep .1
  done
}
stop_service() {
  kill -TERM "$outbox_pid"
  wait "$outbox_pid" || fail "ck-outboxd did not end cleanly"
  outbox_pid=''
}

# Messages are off until they are configured.
if "$CK_OUTBOX" check --config "$config" 2>"$test_root/check.log"; then fail "the service would start without anything to do"; fi
grep -q 'nothing is configured' "$test_root/check.log" || fail "check does not say why the service stays off"
"$CKGIT_ADMIN" notify status --config "$config" | grep -q '^Messages are off' || fail "status does not say that messages are off"
[ ! -e "$state/outbox" ] || fail "a look at the status changed the state"

# A web address on this machine, where python3 can play one.
web=''
if command -v python3 >/dev/null 2>&1; then
  python3 - "$test_root" <<'PY' >"$test_root/web.log" 2>&1 &
import http.server, os, sys
root = sys.argv[1]
class Handler(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        with open(os.path.join(root, "web.request"), "ab") as out:
            out.write(self.path.encode() + b"\n" + str(self.headers).encode() + b"\n" + body + b"\n")
        self.send_response(503 if os.path.exists(os.path.join(root, "web.broken")) else 200)
        self.send_header("Content-Length", "0")
        self.end_headers()
    def log_message(self, *args):
        pass
server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
with open(os.path.join(root, "web.port.new"), "w") as out:
    out.write(str(server.server_port))
os.rename(os.path.join(root, "web.port.new"), os.path.join(root, "web.port"))
server.serve_forever()
PY
  web_pid=$!
  attempt=0
  until [ -f "$test_root/web.port" ]; do
    attempt=$((attempt + 1)); [ "$attempt" -lt 100 ] || fail "the test web server never became ready"
    sleep .1
  done
  web="[target phone]
type=ntfy
url=http://127.0.0.1:$(cat "$test_root/web.port")/secret-topic
token=tk_very_secret"
fi

ignored=
secrets="$state/secrets/notify.ini"
write_settings() {  # write_settings [PROGRAM]
  cat >"$secrets.new" <<INI
schema_version=1
[messages]
dashboard_url=https://git.example.invalid/
ignore=$ignored
[target desk]
type=command
command=${1:-$test_root/tell.sh}
argument=$inbox
$web
INI
  chmod 0600 "$secrets.new"
  mv "$secrets.new" "$secrets"
}
write_settings

# The file is a secret: open to others it is refused, and no error shows it.
chmod 0644 "$secrets"
"$CKGIT_ADMIN" notify status --config "$config" >"$test_root/open.log"
grep -q 'chmod 0600' "$test_root/open.log" || fail "an open notify.ini is not refused"
"$CKGIT_ADMIN" doctor --config "$config" >>"$test_root/open.log" 2>&1 || true
grep -q 'Messages are off' "$test_root/open.log" || fail "the doctor does not report an open notify.ini"
if grep -q 'secret-topic\|tk_very' "$test_root/open.log"; then fail "an error shows the secret"; fi
chmod 0600 "$secrets"
if "$CKGIT_ADMIN" notify test --config "$config" >"$test_root/test.log" 2>&1; then fail "a test succeeded without the service"; fi
grep -q 'ck-outboxd is not running' "$test_root/test.log" || fail "the test does not say that the service is missing"

# A project whose run fails, before the service ever ran.
git -c init.defaultBranch=main init -q "$work"
mkdir -p "$work/.ckgit"
git -C "$repos" -c init.defaultBranch=main init --bare -q demo.git
git -C "$work" remote add origin "$repos/demo.git"
"$CKGIT_ADMIN" ci enable demo --config "$config" >/dev/null || fail "ci enable failed"
push_and_run() {  # push_and_run COMMAND
  cat >"$work/.ckgit/ci.yml" <<YML
version: 1
jobs:
  - name: build
    steps:
      - name: prepare
        run: "true"
      - name: unit tests
        run: echo confidential-output; $1
YML
  git -C "$work" add -A
  git -C "$work" -c user.email=someone@example.invalid -c user.name=Test commit -q --allow-empty -m 'confidential-subject'
  old=$(git -C "$repos/demo.git" rev-parse -q --verify refs/heads/main || printf '%040d' 0)
  git -C "$work" push -q origin HEAD:refs/heads/main
  printf '%s %s refs/heads/main\n' "$old" "$(git -C "$work" rev-parse HEAD)" |
    env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=laptop CKGIT_PROJECT_NAME=demo CKGIT_REPOSITORY_ROOT="$repos" \
      "$CKGIT_POST_RECEIVE" >/dev/null 2>&1 || fail "the hook failed"
  "$CK_CI_RUNNER" serve --config "$config" --once >"$test_root/runner.log" 2>&1 || fail "the runner failed"
}
push_and_run 'exit 3'

# This server is a stage, not a server: its own problems are not the subject.
ignored=$("$CKGIT_ADMIN" doctor --config "$config" --json 2>/dev/null | tr '{' '\n' |
  sed -n 's/.*"id": *"\([^"]*\)".*/\1/p' | grep -v '^messages$' | sort -u | tr '\n' ',') || true
write_settings

# The unit lets the service write nothing but these two directories, so it has
# to manage with a state it can only read.
[ -d "$state/outbox" ] || mkdir -m 0700 "$state/outbox"
[ -d "$state/runtime" ] || mkdir -m 0700 "$state/runtime"
read_only() {  # read_only u-w|u+w
  find "$state" \( -path "$state/outbox" -o -path "$state/runtime" \) -prune -o -exec chmod "$1" {} +
}
read_only u-w
start_service
wait_for_messages 1 'the failure that existed'
"$CKGIT_ADMIN" doctor --config "$config" >"$test_root/doctor.log" 2>&1 || true
read_only u+w
if grep -v -e ': ready$' -e ': done$' "$test_root/outbox.log"; then fail "the service has trouble with a read-only state"; fi
if grep 'could not be made' "$test_root/doctor.log"; then fail "the doctor needs more than to read the state"; fi
last >"$test_root/first.log"
for part in '"change":"existing"' '"kind":"ci-failed"' '"project":"demo"' '"branch":"main"' '"step":"unit tests"' \
    '"title":"CI failed for demo on main"' '"link":"https://git.example.invalid/project/demo/ci/'; do
  grep -qF "$part" "$test_root/first.log" || fail "the message lacks $part"
done
if grep -q 'confidential\|someone@\|laptop\|\.ckgit\|exit' "$test_root/first.log"; then fail "the message says more than it may"; fi

push_and_run 'true'
wait_for_messages 2 'CI works again'
last | grep -qF '"change":"over"' || fail "the repair was not told"
last | grep -qF '"title":"CI works again for demo on main"' || fail "the repair has no clear title"

"$CKGIT_ADMIN" notify test --target desk --config "$config" >"$test_root/test.log" 2>&1 || fail "the test message failed"
grep -q '^desk: delivered$' "$test_root/test.log" || fail "the test does not say what happened"
[ "$(messages)" -eq 3 ] || fail "the test message did not arrive"
if [ -n "$web" ]; then
  "$CKGIT_ADMIN" notify test --config "$config" >"$test_root/test.log" 2>&1 || fail "the test message to the web address failed"
  grep -q '^phone: delivered$' "$test_root/test.log" || fail "the web address got nothing"
  grep -q '^Title: CI works again for demo on main' "$test_root/web.request" || fail "the web address did not hear of the repair"
  grep -q '^Authorization: Bearer tk_very_secret' "$test_root/web.request" || fail "the token was not sent"
fi
stop_service

# A failure while the service is off, and a target that is broken when it
# comes back: told once the target works, once.
push_and_run 'exit 4'
inbox="$test_root/inbox-later"
mkdir "$inbox"
write_settings "$test_root/missing.sh"
[ -z "$web" ] || : >"$test_root/web.broken"
start_service
attempt=0
until "$CKGIT_ADMIN" notify status --config "$config" | grep -q 'failing since .* its command does not exist'; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 300 ] || fail "the status does not show the failing target"
  sleep .1
done
"$CKGIT_ADMIN" notify status --json --config "$config" >"$test_root/status.log"
grep -qF '"waiting":1' "$test_root/status.log" || fail "the message does not wait"
grep -qF '"title":"CI failed for demo on main"' "$test_root/status.log" || fail "the open problem is not listed"
stop_service
start_service
rm -f "$test_root/web.broken"
write_settings
wait_for_messages 1 'after the target was repaired'
last | grep -qF '"change":"started"' || fail "the new failure was not told as one"
sleep 1
[ "$(messages)" -eq 1 ] || fail "a message was repeated"
"$CKGIT_ADMIN" notify status --config "$config" >"$test_root/status.log"
stop_service
if [ -n "$web" ] && grep -q 'secret-topic\|tk_very' "$test_root"/*.log; then fail "a log shows the secret"; fi

echo "message integration OK"
