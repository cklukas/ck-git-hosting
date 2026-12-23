#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT

# Two devices share hosted projects and get into every situation in which work
# could be lost, hidden, or blocked: uncommitted files, stashes, a detached
# HEAD, linked working trees, an unfinished rebase, diverged and rewritten
# branches, moved tags, files in the way, and an interrupted transfer. Each
# time the state before is compared with the state after.
set -eu
. "$(dirname "$0")/stop_process.sh"
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo 'Approved temporary volume is unavailable' >&2; exit 1; }
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/cks.XXXXXX")
server_pid=''
cleanup() {
  stop_process "$server_pid" || true
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM
mkdir "$test_root/tmp" "$test_root/repos" "$test_root/state" "$test_root/hooks" "$test_root/bin" \
  "$test_root/one" "$test_root/two" "$test_root/one/w" "$test_root/two/w" "$test_root/home"
chmod 0700 "$test_root/state"
TMPDIR="$test_root/tmp"
HOME="$test_root/home"
GIT_CONFIG_GLOBAL="$test_root/home/.gitconfig"
GIT_CONFIG_NOSYSTEM=1
GIT_TERMINAL_PROMPT=0
TEST_ROOT="$test_root"
CKGIT_TEST_CLIENT_ID=device-one
export TMPDIR HOME GIT_CONFIG_GLOBAL GIT_CONFIG_NOSYSTEM GIT_TERMINAL_PROMPT TEST_ROOT CKGIT_TEST_CLIENT_ID
unset GIT_SSH GIT_SSH_COMMAND
printf '[user]\n\tname = Safety Tests\n\temail = tests@example.test\n[init]\n\tdefaultBranch = main\n[commit]\n\tgpgSign = false\n[protocol "file"]\n\tallow = always\n' \
  >"$GIT_CONFIG_GLOBAL"

fail() {
  echo "client safety: $*" >&2
  [ ! -s "$test_root/server.log" ] || { echo 'the end of the server log:' >&2; tail -n 20 "$test_root/server.log" >&2; }
  exit 1
}
contains() { case "$1" in *"$2"*) ;; *) fail "expected '$2' in: $1" ;; esac; }
lacks() { case "$1" in *"$2"*) fail "did not expect '$2' in: $1" ;; esac; }
capture() {
  set +e
  "$@" >"$test_root/command.out" 2>"$test_root/command.err"
  command_status=$?
  set -e
  command_output=$(cat "$test_root/command.out" "$test_root/command.err")
}
expect() { # EXIT COMMAND...
  wanted=$1
  shift
  capture "$@"
  [ "$command_status" -eq "$wanted" ] || fail "'$*' returned $command_status instead of $wanted: $command_output"
}
ref() { git -C "$1" rev-parse --verify --quiet "$2" || echo none; }
all_refs() { git -C "$1" for-each-ref --format='%(refname) %(objectname)'; }
commit() { # REPOSITORY FILE TEXT
  printf '%s\n' "$3" >"$1/$2"
  git -C "$1" add -- "$2"
  git -C "$1" commit -q -m "$3"
}
one() { CKGIT_TEST_CLIENT_ID=device-one "$CKGIT" "$@" --config "$test_root/one/client.ini"; }
two() { CKGIT_TEST_CLIENT_ID=device-two "$CKGIT" "$@" --config "$test_root/two/client.ini"; }
for device in one two; do
  printf '%s\n' schema_version=1 "client_id=device-$device" "display_name=Device $device" server=ckgit@fixture \
    remote_name=ckgit public_path_mode=full "scan_root=$test_root/$device/w" >"$test_root/$device/client.ini"
done
cp "$CKGIT_POST_RECEIVE" "$test_root/hooks/post-receive"
chmod 0755 "$test_root/hooks/post-receive"
"$CKGIT_HOSTINGD" --repo-root "$test_root/repos" --control-socket "$test_root/s" --state-root "$test_root/state" \
  --hook-directory "$test_root/hooks" --http-port 0 >"$test_root/server.log" 2>&1 &
server_pid=$!
attempt=0
while [ ! -S "$test_root/s" ]; do
  kill -0 "$server_pid" 2>/dev/null || { cat "$test_root/server.log" >&2; fail 'the fixture server exited'; }
  attempt=$((attempt + 1))
  [ "$attempt" -lt 600 ] || fail 'the fixture server did not become ready'
  sleep .1
done
# Marker files make the connection fail (at once, from the first transfer on, or
# from the first question about one project on), stall, or behave like an old
# server.
cat >"$test_root/bin/ssh" <<'SH_FIXTURE'
#!/bin/sh
for argument do request=$argument; done
printf '%s\n' "$request" >>"$TEST_ROOT/ssh-calls"
# With this marker, one connection can carry others, as OpenSSH does it.
if [ -f "$TEST_ROOT/multiplex" ]; then
  case " $* " in
    *' -O exit '*)
      echo closed >>"$TEST_ROOT/connections"
      kill "$(cat "$TEST_ROOT/master.pid")"
      exit 0 ;;
    *' ControlMaster=yes '*)
      echo opened >>"$TEST_ROOT/connections"
      for argument do case "$argument" in ControlPath=*) socket=${argument#ControlPath=} ;; esac; done
      nc -lU "$socket" </dev/null >/dev/null 2>&1 &
      echo $! >"$TEST_ROOT/master.pid"
      while [ ! -S "$socket" ]; do sleep .05; done ;;
    *' ControlMaster=no '*) echo shared >>"$TEST_ROOT/connections" ;;
    *) echo direct >>"$TEST_ROOT/connections" ;;
  esac
fi
if [ -f "$TEST_ROOT/lose-server" ]; then
  case "$request" in
    git-upload-pack*|git-receive-pack*) : >"$TEST_ROOT/offline" ;;
  esac
fi
if [ -f "$TEST_ROOT/lose-refs" ]; then
  case "$request" in 'ckgit-rpc 1 refs '*) : >"$TEST_ROOT/offline" ;; esac
fi
if [ -f "$TEST_ROOT/offline" ]; then
  echo 'ssh: connect to host fixture port 22: Connection refused' >&2
  exit 255
fi
if [ -f "$TEST_ROOT/old-server" ]; then
  case "$request" in
    'ckgit-rpc 1 checkout-refs'*|'ckgit-rpc 1 report-checkout'*)
      echo 'denied: command is not an allowed ckgit-rpc operation' >&2
      exit 126 ;;
  esac
fi
if [ -f "$TEST_ROOT/stall" ]; then
  case "$request" in
    git-upload-pack*|git-receive-pack*) : >"$TEST_ROOT/stalled"; exec sleep 60 ;;
  esac
fi
if [ -f "$TEST_ROOT/newer-server" ] && [ "$request" = 'ckgit-rpc 1 checkout-refs' ]; then
  SSH_ORIGINAL_COMMAND="$request" "$CK_GIT_SHELL" --client-id "$CKGIT_TEST_CLIENT_ID" \
    --repo-root "$TEST_ROOT/repos" --control-socket "$TEST_ROOT/s" --state-root "$TEST_ROOT/state" |
    sed '1s/^ok \([0-9]*\) [^ ]*/ok \1 999.0.0/'
  exit
fi
if [ -f "$TEST_ROOT/newer-server" ] && [ "$request" = 'ckgit-rpc 1 versions' ]; then
  printf 'ok versions\nck-git-hostingd 999.0.0 running 1\n'
  exit
fi
SSH_ORIGINAL_COMMAND="$request" exec "$CK_GIT_SHELL" --client-id "$CKGIT_TEST_CLIENT_ID" \
  --repo-root "$TEST_ROOT/repos" --control-socket "$TEST_ROOT/s" --state-root "$TEST_ROOT/state"
SH_FIXTURE
chmod 0755 "$test_root/bin/ssh"
PATH="$test_root/bin:$PATH"
export PATH
calls() { grep -c "$1" "$test_root/ssh-calls" || true; }
hosted="$test_root/repos/alpha.git"
a="$test_root/one/w/alpha"
b="$test_root/two/w/alpha"

git init -q "$a"
commit "$a" file.txt first
git -C "$a" branch side
git -C "$a" branch quiet
git -C "$a" tag v1
expect 0 one publish --yes "$a"
expect 0 two clone alpha "$b"

# --- status says what exists only here ----------------------------------------

# Branches that merely exist on the server are normal after a clone.
expect 0 two status
contains "$command_output" 'in sync'
expect 0 two status --json
contains "$command_output" '"attention":false'
contains "$command_output" '"state":"in-sync"'
contains "$command_output" '"server_only":2'

printf 'changed\n' >"$b/file.txt"
printf 'untracked\n' >"$b/untracked.txt"
expect 3 two status
contains "$command_output" '! uncommitted'
contains "$command_output" '1 changed, 1 untracked'
expect 3 two status --json
contains "$command_output" '"attention":true'
contains "$command_output" '"changed":1'
contains "$command_output" '"untracked":1'
git -C "$b" stash push -q --include-untracked
expect 3 two status
contains "$command_output" '1 stash'
git -C "$b" stash pop -q
git -C "$b" checkout -q -- file.txt
rm "$b/untracked.txt"

git -C "$b" checkout -q --detach
expect 0 two status
commit "$b" detached.txt 'on no branch'
detached=$(ref "$b" HEAD)
expect 3 two status
contains "$command_output" '1 commit on no branch'
git -C "$b" branch rescued "$detached"
git -C "$b" checkout -q main

# A commit that sync will upload is no fault, and it is counted.
expect 0 two status
contains "$command_output" 'unpublished'
contains "$command_output" '1 branch only here'
git -C "$b" branch -q -D rescued
commit "$b" work.txt 'two: work'
expect 0 two status --repo "$b"
contains "$command_output" 'branch main: 1 ahead'
expect 0 two branches --repo "$b"
contains "$command_output" '1 ahead'

# --- one blocked branch or tag does not hold back the others ------------------

commit "$a" work.txt 'one: work'
git -C "$a" checkout -q side
commit "$a" side.txt 'one: side'
git -C "$a" checkout -q main
expect 0 one sync
hosted_main=$(ref "$hosted" refs/heads/main)
[ "$hosted_main" = "$(ref "$a" main)" ] || fail 'the first device could not upload'

# Not downloaded yet: the server is known to be newer, and nothing is guessed.
expect 3 two status --repo "$b"
contains "$command_output" 'branch main: server has newer commits, 1 only here'
[ "$(git -C "$b" cat-file -t "$hosted_main" 2>/dev/null || echo absent)" = absent ] || fail 'status downloaded commits'
expect 0 two fetch
expect 3 two status --repo "$b"
contains "$command_output" 'branch main: diverged (1 here, 1 on the server)'

git -C "$b" branch topic "$(ref "$b" main)"
git -C "$b" tag v2
git -C "$b" tag -f v1 >/dev/null
git -C "$b" branch side "$(ref "$b" v1~1)"
git -C "$b" branch quiet refs/remotes/ckgit/quiet
before=$(all_refs "$hosted" | grep -v -e refs/heads/topic -e refs/tags/v2)
expect 3 two sync --dry-run --json
contains "$command_output" '"push":["refs/heads/topic","refs/tags/v2"]'
contains "$command_output" '"held_back":["refs/heads/main","refs/tags/v1"]'
contains "$command_output" '"preflight":"ok"'
contains "$command_output" '"ready":false'
expect 3 two sync --dry-run
contains "$command_output" 'new on server: 2 (refs/heads/topic, refs/tags/v2)'
contains "$command_output" 'Git preflight: ref updates permitted'
[ "$(ref "$hosted" refs/heads/topic)" = none ] || fail 'a preview uploaded'
expect 3 two sync
contains "$command_output" 'uploaded 1 branch and 1 tag'
contains "$command_output" 'branch main was not uploaded: diverged'
contains "$command_output" 'merge or rebase main onto ckgit/main'
contains "$command_output" 'tag v1 was not uploaded: tag differs'
[ "$(ref "$hosted" refs/heads/topic)" = "$(ref "$b" topic)" ] || fail 'the independent branch was held back'
[ "$(ref "$hosted" refs/tags/v2)" = "$(ref "$b" v2)" ] || fail 'the independent tag was held back'
[ "$(all_refs "$hosted" | grep -v -e refs/heads/topic -e refs/tags/v2)" = "$before" ] || fail 'sync changed another hosted ref'

# The server learned what stays behind, as numbers only.
CKGIT_TEST_CLIENT_ID=device-two ssh fixture 'ckgit-rpc 1 checkout-refs' >"$test_root/report"
contains "$(sed -n 2p "$test_root/report")" ' c0.u0.s0.l2.d0.o0 '

# --- update moves what can move, and nothing else -----------------------------

git -C "$b" tag -d v1 >/dev/null
git -C "$b" branch -q -f topic refs/remotes/ckgit/quiet
printf 'precious\n' >"$b/file.txt"
main_before=$(ref "$b" main)
expect 3 two update
[ "$(ref "$b" main)" = "$main_before" ] || fail 'update moved a branch of a dirty tree'
[ "$(cat "$b/file.txt")" = precious ] || fail 'update touched an uncommitted file'
contains "$command_output" 'file.txt'
[ "$(ref "$b" side)" = "$(ref "$hosted" refs/heads/side)" ] || fail 'a branch that is only behind was not updated'
[ "$(ref "$b" topic)" = "$(ref "$hosted" refs/heads/topic)" ] || fail 'a second branch that is only behind was not updated'
[ "$(ref "$b" v1)" = "$(ref "$hosted" refs/tags/v1)" ] || fail 'the missing tag was not downloaded'
git -C "$b" checkout -q -- file.txt
expect 3 two update
contains "$command_output" 'have diverged (1 here, 1 on the server)'
[ "$(ref "$b" main)" = "$main_before" ] || fail 'update moved a diverged branch'
git -C "$b" rebase -q refs/remotes/ckgit/main main 2>/dev/null && fail 'the fixture needs a conflict' || :

# In the middle of a rebase, neither command may touch it or its branch.
expect 3 two status
contains "$command_output" 'a rebase in progress'
rebase_head=$(ref "$b" HEAD)
expect 3 two update
contains "$command_output" 'a rebase is in progress'
expect 3 two sync
[ "$(ref "$b" HEAD)" = "$rebase_head" ] && [ "$(ref "$b" main)" = "$main_before" ] || fail 'the rebase was disturbed'
[ -d "$b/.git/rebase-merge" ] || fail 'the rebase was ended'
git -C "$b" rebase --abort
git -C "$b" reset -q --hard refs/remotes/ckgit/main

# A moved tag is named and left alone; everything else is still downloaded.
commit "$a" file.txt second
expect 0 one sync
git -C "$b" tag -f v2 side >/dev/null
moved=$(ref "$b" v2)
expect 3 two update
contains "$command_output" 'tag v2 differs'
[ "$(ref "$b" v2)" = "$moved" ] || fail 'update replaced a tag'
[ "$(ref "$b" main)" = "$(ref "$hosted" refs/heads/main)" ] || fail 'a moved tag held back a branch'
expect 0 two update --no-tags
git -C "$b" tag -d v2 >/dev/null

# A branch checked out in a linked working tree is that tree's business.
commit "$a" file.txt third
git -C "$a" checkout -q side
commit "$a" side.txt 'side again'
git -C "$a" checkout -q main
expect 0 one sync
git -C "$b" worktree add -q "$test_root/two/linked" side
printf 'unsaved\n' >"$test_root/two/linked/side.txt"
side_before=$(ref "$b" side)
expect 3 two update
contains "$command_output" 'side was not updated: it is checked out in'
[ "$(ref "$b" side)" = "$side_before" ] || fail 'update moved a branch under a linked working tree'
[ "$(cat "$test_root/two/linked/side.txt")" = unsaved ] || fail 'update touched a linked working tree'
[ "$(ref "$b" main)" = "$(ref "$hosted" refs/heads/main)" ] || fail 'a linked working tree held back another branch'
git -C "$b" worktree remove --force "$test_root/two/linked"

# A file in the way is named, whether Git ignores it or not.
printf 'theirs\n' >"$a/generated.txt"
git -C "$a" add generated.txt
git -C "$a" commit -q -m 'a file others may have'
expect 0 one sync
printf 'generated.txt\n' >>"$b/.git/info/exclude"
printf 'mine\n' >"$b/generated.txt"
main_before=$(ref "$b" main)
expect 3 two update
contains "$command_output" 'generated.txt'
contains "$command_output" 'would be overwritten by merge'
[ "$(cat "$b/generated.txt")" = mine ] || fail 'an ignored file was overwritten'
[ "$(ref "$b" main)" = "$main_before" ] || fail 'main moved without its files'
mv "$b/generated.txt" "$test_root/mine"
expect 0 two update

# --- an interrupted transfer loses nothing and blocks nothing -----------------

commit "$a" file.txt fourth
expect 0 one sync
before=$(all_refs "$b")
: >"$test_root/stall"
CKGIT_TEST_CLIENT_ID=device-two "$CKGIT" update --config "$test_root/two/client.ini" >/dev/null 2>&1 &
interrupted=$!
attempt=0
while [ ! -f "$test_root/stalled" ]; do
  attempt=$((attempt + 1))
  [ "$attempt" -lt 600 ] || fail 'the transfer did not start'
  sleep .1
done
kill -TERM "$interrupted"
wait "$interrupted" 2>/dev/null && fail 'an interrupted update reported success' || :
rm "$test_root/stall" "$test_root/stalled"
[ "$(all_refs "$b")" = "$before" ] || fail 'an interrupted update changed refs'
[ -z "$(git -C "$b" status --porcelain)" ] || fail 'an interrupted update changed files'
expect 0 two update
[ "$(ref "$b" main)" = "$(ref "$hosted" refs/heads/main)" ] || fail 'the update after an interruption failed'

# An interrupted upload is not reported to the server as done.
commit "$b" upload.txt 'interrupted upload'
: >"$test_root/stall"
CKGIT_TEST_CLIENT_ID=device-two "$CKGIT" sync --config "$test_root/two/client.ini" >/dev/null 2>&1 &
interrupted=$!
attempt=0
while [ ! -f "$test_root/stalled" ]; do
  attempt=$((attempt + 1))
  [ "$attempt" -lt 600 ] || fail 'the upload did not start'
  sleep .1
done
kill -INT "$interrupted" 2>/dev/null || :
kill -TERM "$interrupted" 2>/dev/null || :
wait "$interrupted" 2>/dev/null && fail 'an interrupted sync reported success' || :
rm "$test_root/stall" "$test_root/stalled"
CKGIT_TEST_CLIENT_ID=device-two ssh fixture 'ckgit-rpc 1 checkout-refs' >"$test_root/report"
contains "$(sed -n 2p "$test_root/report")" ' c0.u0.s0.l1.d0.o0 '
expect 0 two sync
[ "$(ref "$b" main)" = "$(ref "$hosted" refs/heads/main)" ] || fail 'the sync after an interruption failed'
CKGIT_TEST_CLIENT_ID=device-two ssh fixture 'ckgit-rpc 1 checkout-refs' >"$test_root/report"
contains "$(sed -n 2p "$test_root/report")" ' c0.u0.s0.l0.d0.o0 '
expect 0 one update

# --- a branch rewritten on the server -----------------------------------------

old=$(ref "$hosted" refs/heads/quiet)
rewritten=$(git -C "$hosted" -c user.name=Admin -c user.email=admin@example.test commit-tree "$old^{tree}" -m 'rewritten')
git -C "$hosted" update-ref refs/heads/quiet "$rewritten"
local_quiet=$(ref "$b" quiet)
expect 0 two fetch
contains "$command_output" 'quiet was rewritten on the server'
[ "$(ref "$b" refs/remotes/ckgit/quiet)" = "$rewritten" ] || fail 'the remote-tracking branch did not follow the server'
[ "$(ref "$b" "refs/ckgit/replaced/quiet/$(printf %.12s "$old")")" = "$old" ] || fail 'the replaced commit has no name'
[ "$(ref "$b" quiet)" = "$local_quiet" ] || fail 'fetch moved a local branch'
expect 3 two update
contains "$command_output" 'the server rewrote it and none of the commits here are your own'
[ "$(ref "$b" quiet)" = "$local_quiet" ] || fail 'update moved a rewritten branch by itself'
git -C "$b" branch -q --force quiet refs/remotes/ckgit/quiet

# --- few connections, and one attempt at an unreachable server ----------------

for name in beta gamma; do
  git init -q "$test_root/two/w/$name"
  commit "$test_root/two/w/$name" file.txt "$name"
  expect 0 two publish --yes "$test_root/two/w/$name"
done
expect 0 two sync  # brings the server's record of alpha up to date
for command in status sync fetch update; do
  : >"$test_root/ssh-calls"
  expect 0 two "$command"
  [ "$(calls .)" -eq 1 ] || fail "$command used $(calls .) connections for three projects with nothing to do"
done
: >"$test_root/ssh-calls"
expect 0 two update --project beta
[ "$(calls .)" -eq 1 ] || fail 'update --project asked more than once'
lacks "$command_output" gamma
# Where several connections are needed, one of them carries the others.
if command -v nc >/dev/null 2>&1; then
  : >"$test_root/multiplex"
  for name in alpha beta gamma; do commit "$test_root/two/w/$name" shared.txt "$name again"; done
  expect 0 two sync
  [ "$(sort "$test_root/connections" | uniq -c | tr -s ' \n' ' ')" = ' 1 closed 1 direct 1 opened 9 shared ' ] ||
    fail "three uploads did not share a connection: $(cat "$test_root/connections")"
  [ "$(tail -n 1 "$test_root/connections")" = closed ] || fail 'the shared connection was not closed'
  [ -z "$(find "$test_root/two" -name '.ssh-*')" ] || fail 'the shared connection left its socket behind'
  rm "$test_root/multiplex"
fi

: >"$test_root/offline"
for command in status sync fetch update; do
  : >"$test_root/ssh-calls"
  expect 3 two "$command"
  contains "$command_output" 'Connection refused'
  [ "$(calls .)" -eq 1 ] || fail "$command tried an unreachable server $(calls .) times"
  [ "$(printf '%s\n' "$command_output" | grep -c 'Connection refused')" -eq 1 ] ||
    fail "$command repeated the same failure: $command_output"
done
rm "$test_root/offline"

# A server that goes away in the middle is not tried again for every project
# after that, whichever way the transfers go.
advance() { # HOSTED-PROJECT
  advanced=$(git -C "$1" -c user.name=Admin -c user.email=admin@example.test commit-tree 'main^{tree}' -p main -m 'newer')
  git -C "$1" update-ref refs/heads/main "$advanced"
}
lost() { # COMMAND... that starts its first transfer when the server goes away
  : >"$test_root/lose-server"
  : >"$test_root/ssh-calls"
  expect 3 "$@"
  rm "$test_root/lose-server" "$test_root/offline"
  [ "$(calls '^git-')" -eq 1 ] || fail "'$*' started $(calls '^git-') transfers with a lost server"
  [ "$(sed '1,/^git-/d' "$test_root/ssh-calls" | grep -c .)" -eq 1 ] ||
    fail "'$*' went on asking a lost server: $(cat "$test_root/ssh-calls")"
}
for name in alpha beta gamma; do advance "$test_root/repos/$name.git"; done
lost two update
[ "$(printf '%s\n' "$command_output" | grep -c 'fetch failed.*Connection refused')" -eq 3 ] ||
  fail "update did not say what became of each project: $command_output"
expect 0 two update
for name in alpha beta gamma; do commit "$test_root/two/w/$name" lost.txt "$name again"; done
lost two sync --dry-run
lost two sync
expect 0 two sync
contains "$command_output" 'Synced 3 of 3'
lost one clone --yes --project beta --project gamma --into "$test_root/one"
contains "$command_output" '0 cloned, 0 skipped, 2 failed'
expect 0 one fetch
git -C "$a" branch -q --force quiet refs/remotes/ckgit/quiet
expect 0 one update

# A server without the combined request keeps working through the older ones.
: >"$test_root/old-server"
expect 0 two status
contains "$command_output" '3 in sync'
commit "$b" older.txt 'to an older server'
expect 0 two sync
expect 0 two update
[ "$(ref "$hosted" refs/heads/main)" = "$(ref "$b" main)" ] || fail 'sync with an older server failed'
rm "$test_root/old-server"

# --- pairing a clone that came from elsewhere ---------------------------------

git clone -q "$a" "$test_root/two/w/foreign"
commit "$test_root/two/w/foreign" own.txt 'work done elsewhere'
expect 1 two publish --yes --name alpha "$test_root/two/w/foreign"
contains "$command_output" 'ckgit link alpha'
lacks "$command_output" 'internal control operation failed'
expect 1 two create alpha
contains "$command_output" 'already exists'
git init -q "$test_root/two/w/stranger"
commit "$test_root/two/w/stranger" file.txt 'nothing in common'
before=$(all_refs "$test_root/two/w/stranger")
expect 1 two link alpha "$test_root/two/w/stranger"
contains "$command_output" 'no commit in common'
[ -z "$(git -C "$test_root/two/w/stranger" remote)" ] || fail 'an unrelated repository was given a remote'
[ "$(all_refs "$test_root/two/w/stranger")" = "$before" ] || fail 'a refused link left refs behind'
expect 1 two link nowhere "$test_root/two/w/stranger"
contains "$command_output" 'there is no project nowhere'
foreign_head=$(ref "$test_root/two/w/foreign" HEAD)
expect 0 two link alpha "$test_root/two/w/foreign" --dry-run
[ "$(git -C "$test_root/two/w/foreign" remote)" = origin ] || fail 'a link preview added a remote'
expect 0 two link alpha "$test_root/two/w/foreign"
contains "$command_output" 'secondary copy'
[ "$(git -C "$test_root/two/w/foreign" remote get-url ckgit)" = ckgit@fixture:alpha.git ] || fail 'link added no remote'
[ "$(git -C "$test_root/two/w/foreign" remote get-url origin)" = "$a" ] || fail 'link changed another remote'
[ "$(ref "$test_root/two/w/foreign" HEAD)" = "$foreign_head" ] || fail 'link moved HEAD'
[ -z "$(git -C "$test_root/two/w/foreign" for-each-ref refs/ckgit)" ] || fail 'link left private refs behind'
expect 0 two link alpha "$test_root/two/w/foreign" --replace-checkout
contains "$command_output" 'Registered as the main checkout'
expect 0 two link alpha "$b" --replace-checkout

# A name that stands for a local branch is not written, neither under the
# remote nor where the server's branches are kept for the comparison.
advance "$hosted"
pointed="$test_root/two/w/pointed"
git init -q "$pointed"  # with the first commit only, so that nothing the server names is here
git -C "$pointed" fetch -q --no-tags "$a" refs/tags/v1
git -C "$pointed" reset -q --hard FETCH_HEAD
commit "$pointed" own.txt 'work done elsewhere as well'
git -C "$pointed" branch keep
git -C "$pointed" symbolic-ref refs/remotes/ckgit/main refs/heads/main
git -C "$pointed" symbolic-ref refs/ckgit/link/main refs/heads/keep
printf 'precious\n' >"$pointed/own.txt"
before=$(git -C "$pointed" for-each-ref --format='%(refname) %(objectname)' refs/heads)
expect 1 two link alpha "$pointed"
contains "$command_output" 'refs/ckgit/link/main is a symbolic reference'
[ "$(git -C "$pointed" for-each-ref --format='%(refname) %(objectname)' refs/heads)" = "$before" ] ||
  fail 'a refused link changed a local branch'
expect 3 two link alpha "$pointed"
contains "$command_output" 'refs/remotes/ckgit/main is a symbolic reference'
[ "$(git -C "$pointed" for-each-ref --format='%(refname) %(objectname)' refs/heads)" = "$before" ] ||
  fail 'link changed a local branch'
[ "$(git -C "$pointed" status --porcelain)" = ' M own.txt' ] || fail 'link changed the working tree'
[ "$(ref "$pointed" refs/remotes/ckgit/side)" = "$(ref "$hosted" refs/heads/side)" ] || fail 'one name held back the others'
rm -rf "$pointed"
expect 0 two update
expect 0 one update

# --- an upload goes to this server or nowhere ----------------------------------

elsewhere="$test_root/elsewhere/beta.git"
git init -q --bare "$elsewhere"
beta="$test_root/two/w/beta"
git -C "$beta" config remote.ckgit.pushurl "$elsewhere"
expect 0 two sync  # nothing to upload, so nothing can go astray
expect 0 two update
commit "$beta" file.txt 'for this server'
beta_before=$(ref "$test_root/repos/beta.git" main)
expect 3 two sync
contains "$command_output" "send uploads for ckgit to $elsewhere instead of beta on ckgit@fixture"
contains "$command_output" 'Synced 2 of 3'
expect 3 two sync --dry-run --json
contains "$command_output" "$elsewhere"
expect 1 two publish --yes "$beta"
contains "$command_output" 'nothing was uploaded'
expect 3 two status
contains "$command_output" 'uploads go to another address'
expect 3 two status --repo "$beta"
contains "$command_output" 'upload blocked: Git is configured to send'
git -C "$beta" config --unset remote.ckgit.pushurl
git config --global "url.$test_root/elsewhere/.pushInsteadOf" ckgit@fixture:
expect 3 two sync --repo "$beta"
contains "$command_output" 'pushInsteadOf'
expect 0 two fetch --repo "$beta"
delta="$test_root/two/w/delta"
git init -q "$delta"
commit "$delta" file.txt 'a new project'
expect 1 two publish --yes "$delta"
contains "$command_output" 'nothing was created'
mkdir "$test_root/two/several"
cp -R "$delta" "$test_root/two/several/delta"
expect 3 two publish --yes "$test_root/two/several"
contains "$command_output" 'skipping'
git config --global --unset "url.$test_root/elsewhere/.pushInsteadOf"
rm -rf "$delta" "$test_root/two/several"
[ ! -e "$test_root/repos/delta.git" ] || fail 'a project was created that nothing could be uploaded to'
[ -z "$(all_refs "$elsewhere")" ] || fail 'an upload went to another address'
[ "$(ref "$test_root/repos/beta.git" main)" = "$beta_before" ] || fail 'a refused upload changed the server'
expect 0 two sync
[ "$(ref "$test_root/repos/beta.git" main)" = "$(ref "$beta" main)" ] || fail 'the upload was not made up for'

# --- what cannot be complete is said before anything is created ---------------

git clone -q --depth 1 "file://$a" "$test_root/two/w/shallow"
expect 1 two publish --yes "$test_root/two/w/shallow"
contains "$command_output" 'git fetch --unshallow'
[ ! -e "$test_root/repos/shallow.git" ] || fail 'a refused publish created a project'
library="$test_root/two/w/library"
git init -q "$library"
commit "$library" file.txt 'a library'
git init -q "$test_root/two/w/super"
git -C "$test_root/two/w/super" -c protocol.file.allow=always submodule --quiet add "$library" lib
git -C "$test_root/two/w/super" config -f .gitmodules submodule.lib.url ../library.git
git -C "$test_root/two/w/super" add .gitmodules
git -C "$test_root/two/w/super" commit -q -m 'with a submodule'
expect 0 two publish --yes "$test_root/two/w/super"
contains "$command_output" 'project library is not hosted'
expect 0 two publish --yes "$library"
commit "$test_root/two/w/super/lib" more.txt 'only in the submodule'
git -C "$test_root/two/w/super" commit -q -a -m 'point at it'
expect 0 two sync --repo "$test_root/two/w/super"
contains "$command_output" 'submodule lib at'
contains "$command_output" 'not known to be on ckgit@fixture'
git -C "$test_root/two/w/super/lib" push -q "$library" HEAD:refs/heads/more
expect 0 two sync --repo "$library"
commit "$test_root/two/w/super" note.txt 'nothing missing now'
expect 0 two sync --repo "$test_root/two/w/super"
lacks "$command_output" 'submodule lib at'

# Whatever is wrong with a submodule is a hint, and stops neither its project
# nor the ones after it.
super="$test_root/two/w/super"
commit "$super/lib" broken.txt 'recorded, then unreadable'
git -C "$super" commit -q -a -m 'point at a commit that cannot be looked up'
git -C "$super" tag -a -m 'comes last' v-super
commit "$library" file.txt 'a later project'
git -C "$super" config submodule.lib.ignore all  # Git itself then never looks into the folder
cp "$super/lib/.git" "$test_root/gitfile"
printf 'gitdir: %s\n' "$test_root/removed" >"$super/lib/.git"
expect 0 two sync --dry-run
contains "$command_output" 'has this commit could not be checked'
expect 0 two publish --dry-run "$super"
contains "$command_output" 'has this commit could not be checked'
expect 0 two sync
contains "$command_output" 'has this commit could not be checked'
[ "$(ref "$test_root/repos/super.git" main)" = "$(ref "$super" main)" ] || fail 'the project with a broken submodule was not uploaded'
cp "$test_root/gitfile" "$super/lib/.git"
git -C "$super" config --unset submodule.lib.ignore
commit "$super" note.txt 'the server goes away after the upload'
: >"$test_root/lose-refs"
expect 0 two sync --repo "$super"
contains "$command_output" 'has this commit could not be checked: could not reach ckgit@fixture'
rm "$test_root/lose-refs" "$test_root/offline"
[ "$(ref "$test_root/repos/super.git" main)" = "$(ref "$super" main)" ] || fail 'an upload was lost with the hint about its submodule'
commit "$super" note.txt 'this project only'

# An upload sends this project only, whatever Git is told about submodules.
git init -q --bare "$test_root/elsewhere/lib.git"
git -C "$super/lib" remote add ckgit "$test_root/elsewhere/lib.git"
git -C "$super" config submodule.recurse true
expect 0 two sync --repo "$super"
contains "$command_output" 'not known to be on ckgit@fixture'
[ -z "$(all_refs "$test_root/elsewhere/lib.git")" ] || fail 'the upload of a project pushed its submodule'
git -C "$super" config --unset submodule.recurse
git -C "$super/lib" remote remove ckgit

# An update moves what is recorded, and the submodule follows by a command of
# its own. Committing the old commit again would undo that.
git -C "$super/lib" push -q "$library" HEAD:refs/heads/more
expect 0 two sync --repo "$library"
other="$test_root/one/w/super"
expect 0 one clone super "$other"
git -C "$other" submodule --quiet update --init
commit "$super/lib" next.txt 'the next one'
git -C "$super/lib" push -q "$library" HEAD:refs/heads/more
git -C "$super" commit -q -a -m 'point at the next one'
expect 0 two sync
expect 0 one update --repo "$other"
contains "$command_output" 'submodule lib is at an older commit'
commit "$super" note.txt 'one more'
expect 0 two sync --repo "$super"
expect 3 one update --repo "$other"
contains "$command_output" 'submodule lib is still at an older commit'
contains "$command_output" 'run git submodule update'
lacks "$command_output" 'commit or stash'
git -C "$other" submodule --quiet update
expect 0 one update --repo "$other"
lacks "$command_output" 'submodule'
commit "$other/lib" own.txt 'made here'
commit "$super" note.txt 'and another'
expect 0 two sync --repo "$super"
expect 3 one update --repo "$other"
contains "$command_output" 'submodule lib is at a commit that is not recorded here'
printf 'edited\n' >"$other/lib/own.txt"
expect 3 one update --repo "$other"
contains "$command_output" 'commit or stash'

# --- more refs than a command line should carry -------------------------------

count=0
tip=$(ref "$a" main)
while [ "$count" -lt 600 ]; do
  count=$((count + 1))
  printf 'create refs/heads/many/%s %s\ncreate refs/tags/many-%s %s\n' "$count" "$tip" "$count" "$tip"
done | git -C "$a" update-ref --stdin
expect 0 one sync
[ "$(git -C "$hosted" for-each-ref refs/heads/many | wc -l)" -eq 600 ] || fail 'not all branches were uploaded'
expect 0 two fetch --project alpha
[ "$(git -C "$b" for-each-ref refs/remotes/ckgit/many | wc -l)" -eq 600 ] || fail 'not all branches were downloaded'
[ "$(git -C "$b" tag -l 'many-*' | wc -l)" -eq 600 ] || fail 'not all tags were downloaded'
for left in "$test_root"/one/transfer-refs* "$test_root"/two/transfer-refs*; do
  [ ! -e "$left" ] || fail 'a list of refs was left behind'
done

# --- questions and notices on a terminal --------------------------------------

CKGIT_TEST_CLIENT_ID=device-two
terminal() { # ANSWER COMMAND...; the output goes to $test_root/terminal.log
  answer=$1
  shift
  if [ "$(uname -s)" = Darwin ]; then
    { sleep .5; printf '%s\n' "$answer"; sleep 2; } | script -q "$test_root/typescript" "$@" >"$test_root/terminal.log" 2>&1
  else
    line=''
    for argument do
      line="$line '$(printf '%s' "$argument" | sed "s/'/'\\\\''/g")'"
    done
    { sleep .5; printf '%s\n' "$answer"; sleep 2; } | script -q -e -c "$line" "$test_root/typescript" >"$test_root/terminal.log" 2>&1
  fi
}
git init -q "$test_root/two/w/asked"
commit "$test_root/two/w/asked" file.txt asked
terminal n "$CKGIT" publish --config "$test_root/two/client.ini" "$test_root/two/w/asked"
contains "$(cat "$test_root/terminal.log")" 'Publish asked?'
contains "$(cat "$test_root/terminal.log")" 'Cancelled; nothing was published.'
[ ! -e "$test_root/repos/asked.git" ] || fail 'a declined publish created a project'
terminal y "$CKGIT" publish --config "$test_root/two/client.ini" "$test_root/two/w/asked"
[ -d "$test_root/repos/asked.git" ] || fail 'a confirmed publish created nothing'
expect 0 two publish "$test_root/two/w/asked"
contains "$command_output" 'Run again with --yes'

rm -f "$test_root/two/version-check"
: >"$test_root/newer-server"
expect 0 two update --project beta
lacks "$command_output" 'older than the server'
terminal '' "$CKGIT" update --project beta --config "$test_root/two/client.ini"
contains "$(cat "$test_root/terminal.log")" 'is older than the server (999.0.0)'
terminal '' "$CKGIT" update --project beta --config "$test_root/two/client.ini"
lacks "$(cat "$test_root/terminal.log")" 'is older than the server'
expect 0 two version
contains "$command_output" 'is older than the server (999.0.0)'
rm "$test_root/newer-server"

expect 2 "$CKGIT_ADMIN" bakup
contains "$command_output" "did you mean 'ckgit-admin backup'?"
expect 2 "$CKGIT_ADMIN" ci logs
contains "$command_output" "did you mean 'ckgit-admin ci log'?"

# --- shell completion ---------------------------------------------------------

[ "$("$CKGIT" __complete --prefix=ga --config "$test_root/two/client.ini" clone)" = gamma ] || fail 'projects are not completed'
: >"$test_root/offline"
[ "$("$CKGIT" __complete --prefix=ga --config "$test_root/two/client.ini" clone)" = gamma ] || fail 'known projects are forgotten offline'
rm -r "$test_root/two/completion"
[ -z "$("$CKGIT" __complete --prefix=ga --config "$test_root/two/client.ini" clone 2>&1)" ] || fail 'completion is not silent offline'
rm "$test_root/offline"
(cd "$b" && [ "$("$CKGIT" __complete --prefix=si --config "$test_root/two/client.ini" fetch --branch)" = side ]) ||
  fail 'branches are not completed'

printf 'client safety tests passed\n'
