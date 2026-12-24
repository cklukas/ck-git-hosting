#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Mirrors a project to a bare repository behind a private sshd on this machine:
# real keys, a real host key, the real receive hook and the real service. The
# rules for single refs are covered by the unit tests; this covers what only
# the whole chain shows. No other machine is contacted.

set -eu
sshd=${CKGIT_TEST_SSHD:-/usr/sbin/sshd}
if [ ! -x "$sshd" ]; then
  echo "mirror integration: skipped, there is no $sshd"
  exit 0
fi
# In a job of the CI runner this is user 0 of a namespace that has no other user.
# An sshd of user 0 changes to the user who logs in, which is impossible there,
# so the test goes on as an ordinary user of a namespace of its own.
if [ "$(id -u)" = 0 ] && [ -r /proc/self/uid_map ] && [ "$(awk '{ users += $3 } END { print users }' /proc/self/uid_map)" = 1 ]; then
  account=$(awk -F: '$3 > 0 && $7 ~ /\/(ba|da|z)?sh$/ { print $3; exit }' /etc/passwd)
  if [ -z "$account" ] || ! unshare --user --map-user="$account" --map-group="$account" true 2>/dev/null; then
    echo "mirror integration: skipped, no sshd can run as the only user of this namespace"
    exit 0
  fi
  exec unshare --user --map-user="$account" --map-group="$account" sh "$0" "$@"
fi
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo 'Approved temporary volume unavailable' >&2; exit 1; }
case "${TMPDIR:-}" in "$test_root_parent"/*) ;; *) echo 'Explicit approved TMPDIR required' >&2; exit 1 ;; esac
script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
. "$script_dir/stop_process.sh"

root=$(mktemp -d "$test_root_parent/ckmi.XXXXXX")
root=$(CDPATH='' cd -- "$root" && pwd -P)
sshd_pid='' service_pid='' server_pid=''
cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  stop_process "$service_pid" || true
  stop_process "$server_pid" || true
  stop_process "$sshd_pid" || true
  if [ "$status" -ne 0 ]; then
    for log in service.log sshd.log server.log calls; do
      [ -f "$root/$log" ] && { echo "--- $log"; tail -n 30 "$root/$log"; } >&2
    done
  fi
  rm -rf "$root"
  exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

fail() { echo "mirror integration: $*" >&2; exit 1; }
contains() { case "$1" in *"$2"*) ;; *) fail "expected '$2' in: $1" ;; esac; }
lacks() { case "$1" in *"$2"*) fail "did not expect '$2' in: $1" ;; *) ;; esac; }
# Runs a command and keeps its output and status.
capture() {
  set +e
  output=$("$@" 2>&1 </dev/null)
  status=$?
  set -e
}
expect_status() { [ "$status" -eq "$1" ] || fail "expected status $1, got $status: $output"; }
# eventually SECONDS COMMAND...: until it succeeds.
eventually() {
  limit=$(($1 * 5)); shift
  attempt=0
  until "$@"; do
    attempt=$((attempt + 1))
    [ "$attempt" -lt "$limit" ] || return 1
    sleep .2
  done
}

umask 077
mkdir "$root/tmp" "$root/home" "$root/repos" "$root/state" "$root/dest" "$root/ssh" "$root/hooks"
TMPDIR="$root/tmp" HOME="$root/home"
GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
GIT_AUTHOR_NAME='Mirror Tests' GIT_AUTHOR_EMAIL=author@example.test
GIT_COMMITTER_NAME='Mirror Tests' GIT_COMMITTER_EMAIL=committer@example.test
export TMPDIR HOME GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL
unset SSH_AUTH_SOCK || true
cp "$CKGIT_POST_RECEIVE" "$root/hooks/post-receive"
chmod 0700 "$root/hooks/post-receive"
cat >"$root/server.ini" <<END
schema_version=1
repo_root=$root/repos
state_root=$root/state
control_socket=$root/control.sock
hook_directory=$root/hooks
END

# --- The other server: a private sshd and bare repositories

ssh-keygen -q -t ed25519 -N '' -f "$root/ssh/host_a"
ssh-keygen -q -t ed25519 -N '' -f "$root/ssh/host_b"
fingerprint() { ssh-keygen -l -E sha256 -f "$root/ssh/$1.pub" | cut -d ' ' -f 2; }
: >"$root/ssh/authorized_keys"
# What every connection runs: it notes the command and can stand still in the
# middle of a push, as a slow line does.
cat >"$root/ssh/command" <<END
#!/bin/sh
echo "\$SSH_ORIGINAL_COMMAND" >>"$root/calls"
case "\$SSH_ORIGINAL_COMMAND" in
  git-receive-pack*) if [ -e "$root/stall" ]; then : >"$root/stalled"; sleep 60; fi ;;
esac
exec /bin/sh -c "\$SSH_ORIGINAL_COMMAND"
END
chmod 0700 "$root/ssh/command"
port=''
start_sshd() {
  host_key=$1
  attempt=0
  while :; do
    attempt=$((attempt + 1))
    [ "$attempt" -le 20 ] || fail "no port for the test sshd"
    [ -n "$port" ] || port=$((20000 + ($$ * 7 + attempt * 131) % 40000))
    cat >"$root/ssh/sshd_config" <<END
ListenAddress 127.0.0.1
Port $port
HostKey $root/ssh/$host_key
PidFile none
AuthorizedKeysFile $root/ssh/authorized_keys
StrictModes no
UsePAM no
PasswordAuthentication no
KbdInteractiveAuthentication no
MaxStartups 100
END
    # This test logs in with refused keys on purpose. Since OpenSSH 9.8 a few of
    # them close the door for some seconds for everybody from this address, so
    # the result would depend on how fast they follow each other.
    cp "$root/ssh/sshd_config" "$root/ssh/sshd_config.new"
    echo 'PerSourcePenalties no' >>"$root/ssh/sshd_config.new"
    if "$sshd" -t -f "$root/ssh/sshd_config.new" 2>/dev/null; then mv "$root/ssh/sshd_config.new" "$root/ssh/sshd_config"; fi
    "$sshd" -D -e -f "$root/ssh/sshd_config" >>"$root/sshd.log" 2>&1 &
    sshd_pid=$!
    if eventually 5 sh -c "ssh-keyscan -T 2 -t ed25519 -p $port 127.0.0.1 2>/dev/null | grep -q ed25519"; then return 0; fi
    stop_process "$sshd_pid" || true
    [ -z "${port_fixed:-}" ] || continue
    port=''
  done
}
start_sshd host_a
port_fixed=yes
for name in demo other; do git init -q --bare --initial-branch=main "$root/dest/$name.git"; done
# Ends every process below the test sshd, but not the listener itself. A
# connection has several, and each of them alone would keep it open.
break_connections() {
  parents=$sshd_pid connections=''
  while [ -n "$parents" ]; do
    parents=$(ps -axo pid=,ppid= | awk -v parents="$parents" '
      BEGIN { count = split(parents, list, " "); for (i = 1; i <= count; ++i) wanted[list[i]] = 1 }
      $2 in wanted { print $1 }' | tr '\n' ' ')
    connections="$connections $parents"
  done
  [ -n "$(echo $connections)" ] || fail "no connection to break"
  # Some may have ended by themselves since.
  kill -KILL $connections 2>/dev/null || true
}
address() { echo "ssh://$(id -un)@127.0.0.1:$port$root/dest/$1.git"; }
there() { git --git-dir "$root/dest/${2:-demo}.git" rev-parse --quiet --verify "$1" 2>/dev/null || echo none; }
authorize() {
  printf 'restrict,command="%s" %s\n' "$root/ssh/command" "$(cat "$root/state/projects/$1/mirror/key.pub")" >>"$root/ssh/authorized_keys"
}

# --- This server

mirror() { "$CKGIT_ADMIN" mirror "$@" --config "$root/server.ini"; }
# A push as ck-git-shell passes it on: with the hook's environment.
push() {
  project=$1; shift
  CKGIT_CLIENT_ID=device CKGIT_PROJECT_NAME=$project CKGIT_STATE_ROOT=$root/state CKGIT_REPOSITORY_ROOT=$root/repos \
    git -C "$root/work-$project" push -q "$root/repos/$project.git" "$@"
}
commit() { git -C "$root/work-$1" -c commit.gpgSign=false commit -q --allow-empty -m "$2"; git -C "$root/work-$1" rev-parse HEAD; }
start_service() {
  "$CK_OUTBOX" serve --config "$root/server.ini" >>"$root/service.log" 2>&1 &
  service_pid=$!
}
for name in demo other; do
  "$CKGIT_ADMIN" create "$name" --config "$root/server.ini" >/dev/null
  # These tests rewrite and delete on purpose.
  git --git-dir "$root/repos/$name.git" config receive.denyNonFastForwards false
  git --git-dir "$root/repos/$name.git" config receive.denyDeletes false
  git init -q --initial-branch=main "$root/work-$name"
done
first=$(commit demo 'first commit')
git -C "$root/work-demo" tag v1
git -C "$root/work-demo" checkout -q -b internal
secret=$(commit demo 'internal only')
git -C "$root/work-demo" tag internal-1
git -C "$root/work-demo" checkout -q main
push demo main internal v1 internal-1

# Nothing is mirrored by itself, and the service has nothing to do.
[ -z "$(ls "$root/state/outbox" 2>/dev/null)" ] || fail "a push without a mirror was queued"
capture "$CK_OUTBOX" check --config "$root/server.ini"; expect_status 1

# --- Adding: shown first, confirmed twice

capture mirror add demo "$(address demo)"; expect_status 0
contains "$output" 'Preview only'; contains "$output" 'first commit'; contains "$output" 'Commits:       1'
contains "$output" 'Held back:     internal-1'; contains "$output" 'cannot know whether the destination is public'
contains "$output" 'author@example.test'; lacks "$output" 'internal only'
[ ! -e "$root/state/projects/demo/mirror" ] || fail "a preview changed something"
capture mirror add demo "$(address demo)" --yes; expect_status 1
contains "$output" "$(fingerprint host_a)"; contains "$output" '--host-fingerprint'
[ ! -e "$root/state/projects/demo/mirror" ] || fail "a mirror without a confirmed host key"
capture mirror add demo "$(address demo)" --yes --host-fingerprint "$(fingerprint host_b)"; expect_status 1
contains "$output" 'does not offer'
for bad in 'https://example.test/x.git' '-oProxyCommand=id@h:x' 'ext::sh -c id' '/srv/x.git'; do
  capture mirror add demo --yes -- "$bad"; expect_status 2
done
capture mirror add demo "$(address demo)" --yes --host-fingerprint "$(fingerprint host_a)"; expect_status 0
contains "$output" 'ssh-ed25519 '; contains "$output" 'write access'; lacks "$output" 'PRIVATE'
capture mirror add other "$(address demo)" --yes --host-fingerprint "$(fingerprint host_a)"; expect_status 1
contains "$output" 'already mirrored'
key="$root/state/secrets/mirror-demo.key"
[ "$(ls -l "$key" | cut -c1-10)" = '-rw-------' ] || fail "the key is not private"
"$CK_OUTBOX" check --config "$root/server.ini" || fail "a mirror gives the service work"
push demo main
capture "$CK_OUTBOX" serve --once --config "$root/server.ini"; expect_status 0
[ ! -s "$root/calls" ] || fail "the destination was called before the first order"

# --- The first push; the key is unknown there at first

start_service
capture mirror push demo; expect_status 1
contains "$output" 'does not accept the key'; contains "$output" 'mirror key demo'
capture "$CKGIT_ADMIN" doctor --config "$root/server.ini"
contains "$output" 'mirror.demo'
authorize demo
# Without the service, which delivers by itself what it finds undelivered soon
# after its start: only the dry run could push now.
stop_process "$service_pid"; service_pid=''
capture mirror push demo --dry-run; expect_status 0
contains "$output" 'heads/main  new'; contains "$output" 'tags/v1  new'; contains "$output" 'internal-1'
[ "$(there refs/heads/main)" = none ] || fail "a dry run pushed something"
# The service gives itself the same work when it starts. When the order comes in
# between, the mirror is "waiting" for some seconds more, until it looked again.
in_sync() { mirror status "$1" 2>&1 | grep -q 'in-sync'; }
start_service
capture mirror push demo; expect_status 0
eventually 60 in_sync demo || fail "the mirror is not in sync after its first push: $(mirror status demo 2>&1)"
[ "$(there refs/heads/main)" = "$first" ] || fail "the branch did not arrive"
[ "$(there refs/tags/v1)" = "$first" ] || fail "the tag did not arrive"
[ "$(there refs/heads/internal)$(there refs/tags/internal-1)" = nonenone ] || fail "an unselected ref was published"
if git --git-dir "$root/dest/demo.git" cat-file -e "$secret" 2>/dev/null; then fail "an unselected commit was published"; fi

# --- After every push, by itself; many pushes are joined

: >"$root/calls"
for number in 1 2 3 4 5 6 7 8 9 10; do last=$(commit demo "quick $number"); push demo main; done
eventually 120 sh -c "[ \"\$(git --git-dir '$root/dest/demo.git' rev-parse refs/heads/main)\" = $last ]" || fail "a push was not mirrored by itself"
[ "$(grep -c receive-pack "$root/calls")" -le 3 ] || fail "ten pushes were not joined: $(cat "$root/calls")"
capture mirror push demo; expect_status 0

# --- Publishing more is shown and confirmed again

capture mirror change demo --add-branch internal; expect_status 0
contains "$output" 'Preview only'; contains "$output" 'Not selected before: 1 commit'; contains "$output" 'internal only'
capture mirror push demo; expect_status 0
[ "$(there refs/heads/internal)" = none ] || fail "an unconfirmed branch was published"
capture mirror change demo --add-branch internal --yes; expect_status 0
capture mirror push demo; expect_status 0
[ "$(there refs/heads/internal)" = "$secret" ] || fail "a confirmed branch was not published"
[ "$(there refs/tags/internal-1)" = "$secret" ] || fail "its tag was not published"

# --- Rewritten here: stops, until exactly that is confirmed

git -C "$root/work-demo" reset -q --hard HEAD~1
rewritten=$(commit demo 'rewritten')
push demo +main
capture mirror push demo; expect_status 1
contains "$output" 'was rewritten here'; contains "$output" 'mirror overwrite demo heads/main'
[ "$(there refs/heads/main)" = "$last" ] || fail "a branch was overwritten"
capture mirror overwrite demo main; expect_status 0
contains "$output" "$last"; contains "$output" 'Preview only'
capture mirror overwrite demo main --yes; expect_status 0
[ "$(there refs/heads/main)" = "$rewritten" ] || fail "a confirmed overwrite did not happen"

# --- A tag moved outside the mirror: an order does not publish its history

git -C "$root/work-demo" checkout -q -b hidden
hidden=$(commit demo 'hidden work')
git -C "$root/work-demo" tag -f v1 >/dev/null
git -C "$root/work-demo" checkout -q main
push demo hidden +refs/tags/v1
capture mirror push demo; expect_status 1
contains "$output" 'its commit is in no mirrored branch'; contains "$output" '--add-branch BRANCH'
capture mirror overwrite demo tags/v1 --yes; expect_status 1
contains "$output" 'is in no mirrored branch'; contains "$output" 'mirror change demo'
[ "$(there refs/tags/v1)" = "$first" ] || fail "a tag outside the mirror was overwritten"
if git --git-dir "$root/dest/demo.git" cat-file -e "$hidden" 2>/dev/null; then fail "an order published an unselected commit"; fi
git -C "$root/work-demo" tag -f v1 main >/dev/null
push demo +refs/tags/v1
capture mirror overwrite demo tags/v1 --yes; expect_status 0
[ "$(there refs/tags/v1)" = "$rewritten" ] || fail "a tag inside the mirror was not overwritten"

# --- A branch deleted here by the administrator, and a new one below its name

capture mirror change demo --add-branch 'topic*' --yes; expect_status 0
push demo main:refs/heads/topic
capture mirror push demo; expect_status 0
[ "$(there refs/heads/topic)" = "$rewritten" ] || fail "a branch that matches a pattern was not published"
"$CKGIT_ADMIN" delete-ref demo --branch topic --config "$root/server.ini" --yes >/dev/null
eventually 120 sh -c "'$CKGIT_ADMIN' mirror status demo --config '$root/server.ini' | grep -q 'was removed here'" || fail "the mirror was not told about a deleted branch"
push demo main:refs/heads/topic/one
capture mirror push demo; expect_status 1
contains "$output" 'the destination has heads/topic'; contains "$output" 'mirror delete demo heads/topic'
capture mirror delete demo heads/topic --yes; expect_status 0
[ "$(there refs/heads/topic/one)" = "$rewritten" ] || fail "the name was free, but its branch did not follow"

# --- The destination answers as if it had only lost a race

mkdir -p "$root/dest/demo.git/refs/heads"
: >"$root/dest/demo.git/refs/heads/main.lock"
raced=$(commit demo 'behind a lock')
push demo main
capture mirror push demo; expect_status 1
contains "$output" 'The first attempt failed: main: '; contains "$output" 'tries again by itself'
rm "$root/dest/demo.git/refs/heads/main.lock"
capture mirror push demo; expect_status 0
[ "$(there refs/heads/main)" = "$raced" ] || fail "the push after the lock did not arrive"

# --- The service is killed in the middle of a push, then runs again

: >"$root/stall"
interrupted=$(commit demo 'sent while the service is killed')
push demo main
eventually 120 test -e "$root/stalled" || fail "the push did not begin"
kill -KILL "$service_pid"; wait "$service_pid" 2>/dev/null || true
break_connections
rm "$root/stall" "$root/stalled"
[ "$(there refs/heads/main)" = "$raced" ] || fail "the stalled push arrived"
capture mirror status demo; expect_status 0
lacks "$output" 'Pushing now'
start_service
eventually 120 sh -c "[ \"\$(git --git-dir '$root/dest/demo.git' rev-parse refs/heads/main)\" = $interrupted ]" || fail "the push was lost with the service"

# --- The connection breaks in the middle

: >"$root/stall"
broken=$(commit demo 'sent while the line breaks')
push demo main
eventually 120 test -e "$root/stalled" || fail "the push did not begin"
rm "$root/stall"
break_connections
rm "$root/stalled"
eventually 120 sh -c "'$CKGIT_ADMIN' mirror status demo --json --config '$root/server.ini' | grep -q '\"state\":\"retrying\"'" || fail "a broken line is not shown"
capture mirror push demo; expect_status 0
[ "$(there refs/heads/main)" = "$broken" ] || fail "the push after the broken line did not arrive"

# --- Another host key: nothing is sent until it is confirmed

stop_process "$sshd_pid" || true
start_sshd host_b
unconfirmed=$(commit demo 'behind a new host key')
push demo main
capture mirror push demo; expect_status 1
contains "$output" 'another host key'; contains "$output" 'mirror host-key demo'
[ "$(there refs/heads/main)" = "$broken" ] || fail "something was sent past a changed host key"
capture mirror host-key demo --yes; expect_status 1
contains "$output" "$(fingerprint host_b)"
capture mirror host-key demo --host-fingerprint "$(fingerprint host_b)"; expect_status 0
capture mirror push demo; expect_status 0
[ "$(there refs/heads/main)" = "$unconfirmed" ] || fail "the push after confirming the host key did not arrive"

# --- Manual mode, a second mirror at the same time

theirs=$(commit other 'reviewed')
push other main
capture mirror add other "$(address other)" --mode manual --yes --host-fingerprint "$(fingerprint host_b)"; expect_status 0
authorize other
capture mirror push other; expect_status 0
[ "$(there refs/heads/main other)" = "$theirs" ] || fail "the second mirror did not arrive"
commit other 'not reviewed yet' >/dev/null
push other main
both=$(commit demo 'both at once')
push demo main
eventually 120 sh -c "[ \"\$(git --git-dir '$root/dest/demo.git' rev-parse refs/heads/main)\" = $both ]" || fail "the first mirror stopped"
eventually 120 sh -c "'$CKGIT_ADMIN' mirror status other --config '$root/server.ini' | grep -q 'waits for an order'" || fail "manual mode does not show what waits"
[ "$(there refs/heads/main other)" = "$theirs" ] || fail "manual mode published by itself"
capture mirror push other --dry-run; expect_status 0
contains "$output" "$(echo "$theirs" | cut -c1-10) -> "
capture mirror push other; expect_status 0
[ "$(there refs/heads/main other)" != "$theirs" ] || fail "an order did not publish"
for name in demo other; do eventually 60 in_sync "$name" || fail "$name is not in sync: $(mirror status "$name" 2>&1)"; done
capture mirror list; expect_status 0
contains "$output" 'demo  in-sync'; contains "$output" 'other  in-sync'

# --- What the dashboard shows

"$CKGIT_HOSTINGD" --repo-root "$root/repos" --state-root "$root/state" --control-socket "$root/control.sock" \
  --hook-directory "$root/hooks" --http-port 0 >"$root/server.log" 2>&1 &
server_pid=$!
http_port() { sed -n 's/^ck-git-hostingd: loopback HTTP ready on \([0-9][0-9]*\)$/\1/p' "$root/server.log"; }
eventually 120 sh -c "grep -q 'loopback HTTP ready' '$root/server.log'" || fail "the dashboard did not start"
page() { curl -s --max-time 10 "http://127.0.0.1:$(http_port)/project/demo"; }
page_shows() { page | grep -q "$1"; }
eventually 120 page_shows '<h2>Mirror</h2>' || fail "the project page has no mirror section"
shown=$(page)
contains "$shown" "$root/dest/demo.git"; contains "$shown" 'Pushed to the mirror'; contains "$shown" 'The destination has everything'
lacks "$shown" 'PRIVATE KEY'; lacks "$shown" 'mirror-demo.key'

# --- A backup has the configuration but not the key; restored, it is silent

"$CKGIT_ADMIN" backup --output "$root/backup" --config "$root/server.ini" --yes >/dev/null
[ -f "$root/backup/state/projects/demo/mirror/mirror.ini" ] || fail "the backup lacks the mirror"
if grep -rq 'PRIVATE KEY' "$root/backup"; then fail "the backup contains a private key"; fi
mkdir "$root/repos2" "$root/state2"
"$CKGIT_ADMIN" restore-backup "$root/backup" --repo-root "$root/repos2" --state-root "$root/state2" --yes >/dev/null
capture "$CKGIT_ADMIN" mirror push demo --dry-run --repo-root "$root/repos2" --state-root "$root/state2"; expect_status 1
contains "$output" 'not the one this mirror was confirmed for'
"$CKGIT_ADMIN" mirror key demo --new --yes --repo-root "$root/repos2" --state-root "$root/state2" >/dev/null
[ -f "$root/state2/secrets/mirror-demo.key" ] || fail "no new key after a restore"

# --- A removed project, and a new one of the same name

"$CKGIT_ADMIN" remove-project demo --config "$root/server.ini" --yes >/dev/null
[ ! -e "$key" ] || fail "the key outlived its project"
"$CKGIT_ADMIN" create demo --config "$root/server.ini" >/dev/null
commit demo 'of the new project' >/dev/null
push demo main
sleep 7
[ "$(there refs/heads/main)" = "$both" ] || fail "a new project inherited the mirror of an old one"
capture mirror status demo; expect_status 0
contains "$output" 'has no mirror'
# Somebody waits for an order while the mirror is removed.
commit other 'never published' >/dev/null
push other main
: >"$root/stall"
mirror push other >"$root/waiting.log" 2>&1 &
waiting_pid=$!
eventually 120 test -e "$root/stalled" || fail "the push did not begin"
capture mirror remove other --yes; expect_status 0
contains "$output" 'deploy key'
rm "$root/stall" "$root/stalled"
eventually 120 sh -c "! kill -0 $waiting_pid 2>/dev/null" || fail "a command waits for ever for a removed mirror"
wait "$waiting_pid" && fail "an order that was not carried out counts as done"
contains "$(cat "$root/waiting.log")" 'The mirror was removed'
[ ! -e "$root/state/secrets/mirror-other.key" ] || fail "the key outlived its mirror"
process_running "$service_pid" || fail "the service ended"
if grep -q 'PRIVATE KEY' "$root/service.log"; then fail "a key was logged"; fi
stop_process "$service_pid" || fail "the service did not stop when asked"
service_pid=''
echo 'mirror integration: ok'
