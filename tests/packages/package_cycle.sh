#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The life of the Debian packages on a real system: installation, the
# quickstart's own commands word for word with a real sshd, update, removal,
# purge.  It installs packages, creates accounts, and starts sshd on port 22,
# so it runs only as root in a throwaway container or namespace that has said
# so with CKGIT_THROWAWAY_SYSTEM=1:
#
#   CKGIT_THROWAWAY_SYSTEM=1 sh tests/packages/package_cycle.sh DIRECTORY-WITH-THE-FOUR-DEBS
#
# The packages must be installable: apt fetches missing dependencies unless
# CKGIT_INSTALL_WITH=dpkg says they are all there already.

set -eu

[ "${CKGIT_THROWAWAY_SYSTEM:-}" = 1 ] && [ "$(id -u)" -eq 0 ] || {
  echo "package_cycle.sh changes the system it runs on; see its header" >&2
  exit 2
}
debs=$(cd "$1" && pwd)
source_root=$(cd "$(dirname "$0")/../.." && pwd)
quickstart="$source_root/docs/guides/quickstart.md"
work=$(mktemp -d)
sshd_pid=''
daemon_pid=''

failure=''
cleanup() {
  status=$?
  [ -z "$daemon_pid" ] || kill "$daemon_pid" 2>/dev/null || true
  [ -z "$sshd_pid" ] || kill "$sshd_pid" 2>/dev/null || true
  if [ "$status" -ne 0 ]; then
    for log in "$work"/*.log; do
      [ -f "$log" ] && { echo "--- $log" >&2; tail -n 40 "$log" >&2; }
    done
  fi
  rm -rf "$work"
  [ -z "$failure" ] || echo "package_cycle.sh: $failure" >&2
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

install_packages() {  # install_packages FILE...
  if [ "${CKGIT_INSTALL_WITH:-apt}" = dpkg ]; then
    DEBIAN_FRONTEND=noninteractive dpkg -i "$@"
  else
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends --reinstall --allow-downgrades "$@"
  fi
}

owner_and_mode() {
  stat -c '%U:%G %a' "$1"
}

step "a package that names no libraries would install where it cannot run"
for product in ck-git-hosting ckgit ckdocs ck-git-runner; do
  set -- "$debs/$product"_*.deb
  [ $# -eq 1 ] && [ -f "$1" ] || fail "expected one $product package in $debs"
  dpkg-deb -f "$1" Pre-Depends | grep -q 'libc6 (>= ' || fail "$product does not say which libc6 it needs"
  dpkg-deb -f "$1" Pre-Depends | grep -q 'libstdc++6 (>= ' || fail "$product does not say which libstdc++6 it needs"
done

step "install"
install_packages "$debs"/ck-git-hosting_*.deb "$debs"/ckgit_*.deb "$debs"/ckdocs_*.deb "$debs"/ck-git-runner_*.deb \
  >"$work/install.log" 2>&1 || fail "installation failed"
grep -q 'authorized-key .*--install' "$work/install.log" || fail "the installation does not say how to pair a device"
for program in ckgit ckgit-admin ck-git-hostingd ck-ci-runnerd ck-pagesd ck-outboxd ckdocs ck-git-runner; do
  "$program" --version >/dev/null || fail "$program does not start"
done
test -x /usr/bin/ck-git-shell
test -x /usr/bin/ck-git-hosting-deploy
test -x /usr/lib/ck-git-hosting/hooks/post-receive
[ "$(owner_and_mode /etc/ck-git-hosting/server.ini)" = 'root:ckgit 640' ] || fail "server.ini has the wrong owner or mode"
[ "$(owner_and_mode /etc/ck-git-hosting/authorized_keys)" = 'root:root 644' ] || fail "authorized_keys has the wrong owner or mode"
[ "$(owner_and_mode /srv/ck-git-hosting/repos)" = 'ckgit:ckgit 750' ] || fail "the repository root has the wrong owner or mode"
for directory in state state/runtime state/outbox state/secrets state/projects state/events ci-build ci-cache pages; do
  [ "$(owner_and_mode "/var/lib/ck-git-hosting/$directory")" = 'ckgit:ckgit 700' ] || fail "$directory has the wrong owner or mode"
done
[ "$(owner_and_mode /var/lib/ck-git-runner/ci-build)" = 'ckgit-runner:ckgit-runner 700' ] || fail "the runner's build root has the wrong owner or mode"
wants=/etc/systemd/system/multi-user.target.wants
for unit in ck-git-hosting ck-ci-runner ck-pages ck-outbox; do
  test -f "/usr/lib/systemd/system/$unit.service"
  [ -L "$wants/$unit.service" ] || fail "$unit.service is not enabled by the first installation"
done
# Both are an explicit opt-in.
[ ! -e /etc/systemd/system/timers.target.wants/ck-git-hosting-deploy.timer ] || fail "the deploy timer is enabled"
[ -e /etc/systemd/system/timers.target.wants/ck-git-hosting-check.timer ] || fail "the check of the repositories is not enabled"
[ ! -e /etc/systemd/system/timers.target.wants/ck-git-hosting-backup.timer ] || fail "the backup timer is enabled without a place for backups"
[ ! -e "$wants/ck-git-runner.service" ] || fail "the runner is enabled before it is registered"
if ck-pagesd check --config /etc/ck-git-hosting/server.ini; then
  fail "ck-pagesd check succeeds without pages_http_port, so the unit would start"
fi
if ck-outboxd check --config /etc/ck-git-hosting/server.ini; then
  fail "ck-outboxd check succeeds with nothing configured to send, so the unit would start"
fi
[ -e /etc/ssh/sshd_config.d/ck-git-hosting.conf ] || fail "the sshd drop-in was taken away on a system without /run/sshd"

# ---- the quickstart, word for word ----------------------------------------
# One machine plays both parts: admin is the owner's login on the server, and
# worker the account on the workstation.
step "quickstart"
ssh-keygen -A >/dev/null
install -d -m 0755 /run/sshd
useradd --create-home --shell /bin/sh admin
useradd --create-home --shell /bin/sh worker
# An account without any password counts as locked for sshd in some setups.
echo "admin:$(head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n')" | chpasswd
mkdir "$work/bin"
cat >"$work/bin/sudo" <<'SUDO'
#!/bin/sh
# What `sudo` does in the guide, for a system without it.
case "$1" in
  -u) user=$2; shift 2; exec runuser -u "$user" -- "$@" ;;
  *) exec "$@" ;;
esac
SUDO
cat >"$work/bin/systemctl" <<'SYSTEMCTL'
#!/bin/sh
echo "(no systemd here) systemctl $*"
SYSTEMCTL
chmod 0755 "$work" "$work/bin" "$work/bin/sudo" "$work/bin/systemctl"

/usr/sbin/sshd -D -e >"$work/sshd.log" 2>&1 &
sshd_pid=$!

start_daemon() {
  if [ -n "$daemon_pid" ]; then
    kill "$daemon_pid"
    wait "$daemon_pid" 2>/dev/null || true
  fi
  # What RuntimeDirectory= and User= of the unit do.
  install -d -m 0750 -o ckgit -g ckgit /run/ck-git-hosting
  rm -f /run/ck-git-hosting/control.sock
  setpriv --reuid ckgit --regid ckgit --clear-groups env HOME=/var/lib/ck-git-hosting LANG=C \
    /usr/bin/ck-git-hostingd --config /etc/ck-git-hosting/server.ini >"$work/daemon.log" 2>&1 &
  daemon_pid=$!
  attempt=0
  while [ ! -S /run/ck-git-hosting/control.sock ]; do
    kill -0 "$daemon_pid" 2>/dev/null || fail "the daemon does not start"
    attempt=$((attempt + 1))
    [ "$attempt" -lt 600 ] || fail "the daemon has no control socket"
    sleep 0.1
  done
}

# The settings the guide says to change are in the installed file, commented.
awk '/^```ini$/ { on = 1; next } /^```/ { on = 0 } on' "$quickstart" >"$work/settings"
[ -s "$work/settings" ] || fail "the quickstart shows no settings"
while IFS= read -r setting; do
  key=${setting%%=*}
  grep -q "^#$key=" /etc/ck-git-hosting/server.ini || fail "server.ini has no commented $key"
  sed -i "s|^#$key=.*|$setting|" /etc/ck-git-hosting/server.ini
done <"$work/settings"
grep -q '^http_port=' /etc/ck-git-hosting/server.ini || fail "the quickstart does not turn on the dashboard"

# The workstation has a project, and a password-free login as admin.
runuser -u worker -- sh -eu <<'WORKER'
cd
mkdir -p .ssh code/my-project
chmod 0700 .ssh
ssh-keygen -q -t ed25519 -N '' -f .ssh/id_ed25519
ssh-keyscan 127.0.0.1 2>/dev/null >.ssh/known_hosts
git config --global user.name Worker
git config --global user.email worker@example.test
cd code/my-project
git init -q -b main
echo hello >README.md
git add README.md
git commit -q -m first
WORKER
install -d -m 0700 -o admin -g admin /home/admin/.ssh
install -m 0600 -o admin -g admin /home/worker/.ssh/id_ed25519.pub /home/admin/.ssh/authorized_keys
awk '/^```sshconfig$/ { on = 1; next } /^```/ { on = 0 } on' "$quickstart" | sed 's/192\.168\.1\.50/127.0.0.1/' >/home/worker/.ssh/config
grep -q '^Host git-server$' /home/worker/.ssh/config || fail "the quickstart shows no SSH host entry"
chown worker:worker /home/worker/.ssh/config

awk -f "$source_root/tests/packages/doc_commands.awk" "$quickstart" | sed 's/192\.168\.1\.50/127.0.0.1/' >"$work/commands"
if grep -q '^#@ unknown' "$work/commands"; then fail "the quickstart has commands without saying where to run them"; fi
blocks=0
run_block() {  # run_block PLACE FILE
  [ -s "$2" ] || return 0
  blocks=$((blocks + 1))
  sed "s/^/  $1\$ /" "$2"
  if [ "$1" = server ]; then
    # Each line for itself, as typed; in admin's home directory, with sudo.
    while IFS= read -r command; do
      case "$command" in
        'sudo apt install '*) continue ;;  # done above, with the real file names
        *'systemctl restart ck-git-hosting.service') start_daemon; continue ;;
      esac
      (cd /home/admin && PATH="$work/bin:$PATH" sh -eu -c "$command") </dev/null || fail "failed on the server: $command"
    done <"$2"
  elif grep -q '^ckgit web$' "$2"; then
    # Runs until Ctrl+C; answering a request is what shows that it works.
    (cd /home/worker && exec setpriv --reuid worker --regid worker --clear-groups env HOME=/home/worker \
      ckgit web --no-open --port 18420) >"$work/web.log" 2>&1 &
    web_pid=$!
    attempt=0
    until curl -fsS --max-time 5 http://127.0.0.1:18420/ 2>/dev/null | grep -q my-project; do
      attempt=$((attempt + 1))
      [ "$attempt" -lt 40 ] || fail "ckgit web does not show the published project"
      sleep 0.5
    done
    kill -INT "$web_pid"
    wait "$web_pid" || true
  else
    (cd /home/worker && runuser -u worker -- env HOME=/home/worker sh -eu "$2") </dev/null || fail "failed on the workstation: $(cat "$2")"
  fi
}
place=''
: >"$work/block"
chmod 0644 "$work/block"
while IFS= read -r line; do
  case "$line" in
    '#@ '*)
      run_block "$place" "$work/block" 3<&-
      place=${line#'#@ '}
      : >"$work/block"
      ;;
    *) printf '%s\n' "$line" >>"$work/block" ;;
  esac
done <"$work/commands"
run_block "$place" "$work/block"
[ "$blocks" -ge 8 ] || fail "only $blocks command blocks were found in the quickstart"

grep -q -- '--client-id laptop .*ssh-ed25519 .* laptop$' /etc/ck-git-hosting/authorized_keys || fail "the device key is not registered"
[ "$(git --git-dir /srv/ck-git-hosting/repos/my-project.git log --format=%s main)" = first ] || fail "the project did not arrive"
runuser -u worker -- env HOME=/home/worker sh -euc \
  'mkdir -p ~/second; cd ~/second; ckgit version; ckgit clone my-project; test -f my-project/README.md' ||
  fail "a second clone failed"
# The key opens Git and ckgit, and nothing else.
if runuser -u worker -- env HOME=/home/worker ssh -o BatchMode=yes git-server 'cat /etc/passwd' >"$work/shell.out" 2>&1; then
  fail "a device key runs arbitrary commands"
fi
if grep -q '^root:' "$work/shell.out"; then fail "a device key reads files"; fi

# ---- update ---------------------------------------------------------------
step "update"
printf '# kept by the administrator\n' >>/etc/ck-git-hosting/server.ini
rm "$wants/ck-ci-runner.service"  # systemctl disable
cp /etc/ck-git-hosting/authorized_keys "$work/keys"
install_packages "$debs"/ck-git-hosting_*.deb >"$work/update.log" 2>&1 || fail "the update failed"
grep -q '^# kept by the administrator$' /etc/ck-git-hosting/server.ini || fail "the update replaced server.ini"
cmp -s "$work/keys" /etc/ck-git-hosting/authorized_keys || fail "the update changed the device keys"
[ ! -e "$wants/ck-ci-runner.service" ] || fail "the update enabled a service the administrator had disabled"
[ -L "$wants/ck-git-hosting.service" ] || fail "the update disabled the daemon"
[ -e /etc/ssh/sshd_config.d/ck-git-hosting.conf ] || fail "the update took the sshd drop-in away"

step "an sshd configuration that is broken elsewhere is not blamed on the drop-in"
echo 'NoSuchOption yes' >/etc/ssh/sshd_config.d/zz-broken.conf
install_packages "$debs"/ck-git-hosting_*.deb >"$work/broken.log" 2>&1 || fail "the update failed with a broken sshd configuration"
[ -e /etc/ssh/sshd_config.d/ck-git-hosting.conf ] || fail "the drop-in was disabled for somebody else's mistake"
grep -q 'with or without' "$work/broken.log" || fail "the broken sshd configuration is not reported"
rm /etc/ssh/sshd_config.d/zz-broken.conf

step "an sshd that does not read the drop-in is reported"
mv /etc/ssh/sshd_config "$work/sshd_config"
grep -v '^Include' "$work/sshd_config" >/etc/ssh/sshd_config
install_packages "$debs"/ck-git-hosting_*.deb >"$work/include.log" 2>&1 || fail "the update failed without the Include line"
grep -q 'sshd does not read /etc/ck-git-hosting/authorized_keys' "$work/include.log" || fail "a missing Include line is not reported"
mv "$work/sshd_config" /etc/ssh/sshd_config

step "an update from 1.1.6, which recorded no choice, keeps the present one"
rm -rf /var/lib/systemd/deb-systemd-helper-enabled/ck-* /var/lib/systemd/deb-systemd-helper-enabled/*/ck-*
mv /etc/ssh/sshd_config.d/ck-git-hosting.conf /etc/ssh/sshd_config.d/ck-git-hosting.conf.disabled
DPKG_MAINTSCRIPT_PACKAGE=ck-git-hosting DPKG_MAINTSCRIPT_NAME=postinst \
  sh /var/lib/dpkg/info/ck-git-hosting.postinst configure 1.1.6 >"$work/old.log" 2>&1 || fail "the update from 1.1.6 failed"
[ ! -e "$wants/ck-ci-runner.service" ] || fail "the first update from 1.1.6 enabled a disabled service"
[ -L "$wants/ck-git-hosting.service" ] || fail "the first update from 1.1.6 disabled the daemon"
[ -e /etc/ssh/sshd_config.d/ck-git-hosting.conf ] || fail "a drop-in disabled by mistake is not brought back"

step "a service that is new since 1.1.6 is enabled by that update"
printf '[Service]\nExecStart=/bin/true\n[Install]\nWantedBy=multi-user.target\n' >/usr/lib/systemd/system/ck-new.service
sed "s/^services='/&ck-new.service /" /var/lib/dpkg/info/ck-git-hosting.postinst >"$work/postinst"
DPKG_MAINTSCRIPT_PACKAGE=ck-git-hosting DPKG_MAINTSCRIPT_NAME=postinst \
  sh "$work/postinst" configure 1.1.6 >"$work/new.log" 2>&1 || fail "the update with a new service failed"
[ -L "$wants/ck-new.service" ] || fail "a new service was taken for one the administrator had disabled"
rm -f "$wants/ck-new.service" /usr/lib/systemd/system/ck-new.service \
  /var/lib/systemd/deb-systemd-helper-enabled/ck-new.service.dsh-also \
  /var/lib/systemd/deb-systemd-helper-enabled/multi-user.target.wants/ck-new.service

step "the installer refuses to overwrite the package's files"
if sh "$source_root/packaging/uninstall.sh" --yes >"$work/refused.log" 2>&1; then
  fail "uninstall.sh removed the package's files behind dpkg's back"
fi
grep -q 'Debian package is installed' "$work/refused.log" || fail "uninstall.sh does not say why it refuses"

# ---- removal --------------------------------------------------------------
step "remove"
kill "$daemon_pid"
wait "$daemon_pid" 2>/dev/null || true
daemon_pid=''
echo 'schema_version=1' >/etc/ck-git-hosting/runner.ini
dpkg --remove ck-git-hosting ckgit ckdocs >"$work/remove.log" 2>&1 || fail "the removal failed"
[ ! -e /usr/bin/ck-git-hostingd ] && [ ! -e /usr/bin/ckgit ] || fail "programs survived the removal"
[ -f /etc/ck-git-hosting/server.ini ] && [ -s /etc/ck-git-hosting/authorized_keys ] || fail "the removal deleted the configuration"
[ -d /srv/ck-git-hosting/repos/my-project.git ] || fail "the removal deleted a repository"

step "purge"
dpkg --purge ck-git-hosting >"$work/purge.log" 2>&1 || fail "the purge failed"
[ -d /srv/ck-git-hosting/repos/my-project.git ] || fail "the purge deleted a repository"
[ ! -e /var/lib/ck-git-hosting ] || fail "the purge left the state behind"
[ -f /etc/ck-git-hosting/runner.ini ] || fail "the purge deleted the remote runner's configuration"
[ "$(ls -A /etc/ck-git-hosting)" = runner.ini ] || fail "the purge left configuration behind: $(ls -A /etc/ck-git-hosting)"
left=$(find /etc/systemd/system /var/lib/systemd/deb-systemd-helper-enabled -name 'ck-git-hosting*' -o -name 'ck-pages*' -o -name 'ck-ci-runner*' -o -name 'ck-outbox*')
[ -z "$left" ] || fail "the purge left systemd links behind: $left"
dpkg --purge ck-git-runner >"$work/purge-runner.log" 2>&1 || fail "purging the runner failed"
[ ! -e /etc/ck-git-hosting ] && [ ! -e /var/lib/ck-git-runner ] || fail "purging the runner left files behind"

echo "package cycle passed"
