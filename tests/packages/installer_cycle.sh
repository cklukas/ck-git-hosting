#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# packaging/install.sh and uninstall.sh as root on a real system: first
# installation, update, an update that fails at every stage and must leave the
# old installation working, removal.  systemd is played by a small script that
# keeps the units' states in files.  Like package_cycle.sh it runs only in a
# throwaway container or namespace:
#
#   CKGIT_THROWAWAY_SYSTEM=1 sh tests/packages/installer_cycle.sh BUILD-DIR

set -eu

[ "${CKGIT_THROWAWAY_SYSTEM:-}" = 1 ] && [ "$(id -u)" -eq 0 ] || {
  echo "installer_cycle.sh changes the system it runs on; see its header" >&2
  exit 2
}
build_dir=$(cd "$1" && pwd)
source_root=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
failure=''
cleanup() {
  status=$?
  if [ "$status" -ne 0 ] && [ -f "$work/log" ]; then tail -n 60 "$work/log" >&2; fi
  rm -rf "$work"
  [ -z "$failure" ] || echo "installer_cycle.sh: $failure" >&2
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
fail() {
  failure=$1
  exit 1
}
step() {
  echo "== $1"
}

mkdir "$work/bin" "$work/units"
cat >"$work/bin/systemctl" <<SYSTEMCTL
#!/bin/sh
units=$work/units
SYSTEMCTL
cat >>"$work/bin/systemctl" <<'SYSTEMCTL'
echo "systemctl $*" >>"$units/calls"
now=0
while [ $# -gt 0 ]; do
  case "$1" in
    --now) now=1; shift ;;
    -*) shift ;;
    *) break ;;
  esac
done
action=$1
shift
for argument; do case "$argument" in --now) now=1 ;; esac; done
start() {
  [ -f "/etc/systemd/system/$1" ] || { echo "Unit $1 not found." >&2; exit 5; }
  [ ! -e "$units/refuses-to-start" ] || { echo "Job for $1 failed." >&2; exit 1; }
  if [ -e "$units/crashes" ]; then echo auto-restart >"$units/$1.state"; else echo running >"$units/$1.state"; fi
  # Which daemon this service runs from now on.
  cksum </usr/bin/ck-git-hostingd >"$units/$1.program"
}
for unit; do
  case "$unit" in -*|SubState) continue ;; esac
  case "$action" in
    enable) : >"$units/$unit.enabled"; [ "$now" -eq 0 ] || start "$unit" ;;
    disable) rm -f "$units/$unit.enabled"; [ "$now" -eq 0 ] || rm -f "$units/$unit.state" ;;
    start|restart) start "$unit" ;;
    stop) rm -f "$units/$unit.state" ;;
    is-enabled) [ -e "$units/$unit.enabled" ] || exit 1 ;;
    is-active) [ "$(cat "$units/$unit.state" 2>/dev/null)" = running ] || exit 3 ;;
    is-failed) exit 1 ;;
    show) cat "$units/$unit.state" 2>/dev/null || echo dead ;;
  esac
done
exit 0
SYSTEMCTL
chmod 0755 "$work/bin/systemctl"
PATH="$work/bin:$PATH"
export PATH
ssh-keygen -A >/dev/null

run_installer() {
  sh "$source_root/packaging/install.sh" --build-dir "$1" --yes >"$work/log" 2>&1
}
installed_files() {
  find /usr/bin/ck* /usr/lib/ck-git-hosting /usr/share/doc/ck-git-hosting /etc/ck-git-hosting /etc/systemd/system/ck-* \
    /etc/ssh/sshd_config.d/ck-git-hosting.conf -type f -exec cksum {} + | LC_ALL=C sort -k3
}
no_leftovers() {
  leftovers=$(find /usr/bin /usr/lib/ck-git-hosting /usr/share/doc/ck-git-hosting /etc/ck-git-hosting /etc/systemd /etc/ssh \
    -name '*.ck-new' -o -name '*.ck-old' -o -name 'server.ini.new')
  [ -z "$leftovers" ] || fail "$1 left temporary files behind: $leftovers"
}

step "first installation, with a private umask"
(umask 077 && run_installer "$build_dir") || fail "the installation failed"
no_leftovers "the installation"
[ "$(stat -c '%U:%G %a' /etc/ck-git-hosting/server.ini)" = 'root:ckgit 640' ] || fail "server.ini has the wrong owner or mode"
for directory in outbox secrets; do
  [ "$(stat -c '%U:%G %a' "/var/lib/ck-git-hosting/state/$directory")" = 'ckgit:ckgit 700' ] || fail "state/$directory has the wrong owner or mode"
done
for unit in ck-git-hosting ck-ci-runner ck-pages ck-outbox; do
  [ -e "$work/units/$unit.service.enabled" ] && [ -e "$work/units/$unit.service.state" ] || fail "$unit was not started"
done
[ -e "$work/units/ck-git-hosting-check.timer.enabled" ] && [ -e "$work/units/ck-git-hosting-check.timer.state" ] ||
  fail "the check of the repositories was not started"
for unit in ck-git-hosting-deploy.timer ck-git-hosting-backup.timer; do
  [ ! -e "$work/units/$unit.enabled" ] || fail "$unit was enabled"
done
setpriv --reuid ckgit --regid ckgit --clear-groups test -x /usr/lib/ck-git-hosting/hooks/post-receive ||
  fail "the service account cannot reach the hook"
[ -d /run/sshd ] || fail "sshd was not asked about the configuration"
grep -q 'authorized-key .*--install' "$work/log" || fail "the installer does not say how to pair a device"

# A build that differs in every program, as a new version does.
step "update"
mkdir -p "$work/new/bin" "$work/new/hooks"
for program in ck-git-hostingd ck-git-shell ckgit-admin ck-ci-runnerd ck-pagesd ck-outboxd; do
  cp "$build_dir/bin/$program" "$work/new/bin/$program"
  echo new >>"$work/new/bin/$program"
done
cp "$build_dir/hooks/post-receive" "$work/new/hooks/post-receive"
echo new >>"$work/new/hooks/post-receive"
echo '# kept' >>/etc/ck-git-hosting/server.ini
systemctl disable --now ck-pages.service
run_installer "$work/new" || fail "the update failed"
no_leftovers "the update"
cmp -s "$work/new/bin/ck-git-hostingd" /usr/bin/ck-git-hostingd || fail "the update did not replace the daemon"
[ "$(cksum </usr/bin/ck-git-hostingd)" = "$(cat "$work/units/ck-git-hosting.service.program")" ] ||
  fail "the old daemon still runs after the update"
[ ! -e "$work/units/ck-pages.service.state" ] || fail "the update started a disabled service"
grep -q '^# kept$' /etc/ck-git-hosting/server.ini || fail "the update replaced server.ini"
installed_files >"$work/before"

expect_unchanged() {  # expect_unchanged WHAT
  installed_files >"$work/after"
  cmp -s "$work/before" "$work/after" || { diff "$work/before" "$work/after" >&2 || true; fail "$1 changed the installation"; }
  no_leftovers "$1"
  [ "$(cksum </usr/bin/ck-git-hostingd)" = "$(cat "$work/units/ck-git-hosting.service.program")" ] ||
    fail "$1 left another daemon running than is installed"
}

step "a service that does not start: the previous version comes back"
: >"$work/units/crashes"
if run_installer "$build_dir"; then fail "a crashing service was not noticed"; fi
rm "$work/units/crashes"
systemctl restart ck-git-hosting.service
grep -q 'previous files are back' "$work/log" || fail "the installer does not say that it went back"
expect_unchanged "an update whose service crashes"
: >"$work/units/refuses-to-start"
if run_installer "$build_dir"; then fail "a service that refuses to start was not noticed"; fi
rm "$work/units/refuses-to-start"
systemctl restart ck-git-hosting.service
expect_unchanged "an update whose service does not start"

step "a configuration the new daemon rejects is noticed before anything is replaced"
cp -p /etc/ck-git-hosting/server.ini "$work/server.ini"
echo 'no_such_key=1' >>/etc/ck-git-hosting/server.ini
if run_installer "$build_dir"; then fail "an invalid server.ini was not noticed"; fi
grep -q 'before any installed file was replaced' "$work/log" || fail "the installer does not say that nothing was replaced"
cp -p "$work/server.ini" /etc/ck-git-hosting/server.ini
expect_unchanged "an update refused for server.ini"

step "a full disk"
mkdir "$work/small"
if mount -t tmpfs -o size=4m tmpfs /usr/share/doc/ck-git-hosting 2>/dev/null; then
  mkdir /usr/share/doc/ck-git-hosting/libarchive
  head -c 4000000 /dev/zero >/usr/share/doc/ck-git-hosting/filler
  if run_installer "$build_dir"; then fail "a full disk was not noticed"; fi
  umount /usr/share/doc/ck-git-hosting
  expect_unchanged "an update on a full disk"
fi

step "an sshd drop-in that sshd rejects is taken back"
cp /etc/ssh/sshd_config "$work/sshd_config"
cat >"$work/bin/sshd" <<'SSHD'
#!/bin/sh
# An sshd too old for one of the drop-in's keywords.
if grep -q PermitUserRC /etc/ssh/sshd_config.d/ck-git-hosting.conf 2>/dev/null; then
  echo 'Bad configuration option: PermitUserRC' >&2
  exit 255
fi
SSHD
chmod 0755 "$work/bin/sshd"
printf '# the previous drop-in\n' >/etc/ssh/sshd_config.d/ck-git-hosting.conf
if run_installer "$work/new"; then fail "a rejected drop-in was not reported"; fi
[ "$(cat /etc/ssh/sshd_config.d/ck-git-hosting.conf)" = '# the previous drop-in' ] || fail "the previous drop-in was not put back"
grep -q 'no device can connect yet' "$work/log" || fail "the rejected drop-in is not explained"
rm "$work/bin/sshd"
run_installer "$work/new" || fail "the installation cannot be repaired by running it again"
no_leftovers "the repaired installation"

step "removal keeps what the administrator owns"
echo 'schema_version=1' >/etc/ck-git-hosting/runner.ini
sh "$source_root/packaging/uninstall.sh" --yes >"$work/log" 2>&1 || fail "the removal failed"
[ ! -e /usr/bin/ck-git-hostingd ] && [ ! -e /etc/systemd/system/ck-git-hosting.service ] && [ ! -e /usr/share/doc/ck-git-hosting ] ||
  fail "the removal left files behind"
[ -f /etc/ck-git-hosting/server.ini ] && [ -d /srv/ck-git-hosting/repos ] || fail "the removal deleted configuration or repositories"
[ ! -e "$work/units/ck-git-hosting.service.state" ] || fail "the removal left the service running"
sh "$source_root/packaging/uninstall.sh" --yes --remove-state --remove-repositories --remove-account >"$work/log" 2>&1 || fail "the full removal failed"
[ "$(ls -A /etc/ck-git-hosting)" = runner.ini ] || fail "the removal did not leave exactly the remote runner's configuration"
[ ! -e /srv/ck-git-hosting ] && [ ! -e /var/lib/ck-git-hosting ] || fail "the full removal left data behind"
if getent passwd ckgit >/dev/null; then fail "the account survived --remove-account"; fi

echo "installer cycle passed"
