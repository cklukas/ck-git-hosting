#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Exercises the packaging scripts in staging mode, the configuration-driven
# daemon start, and the authorized-key generator without touching the host.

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

# Unix-domain sockets have a short path limit; keep the fixture shallow.
test_root=$(mktemp -d "$test_root_parent/ckp.XXXXXX")
server_pid=''

cleanup() {
  stop_process "$server_pid" || true
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM

fail() {
  echo "$1" >&2
  exit 1
}

has_mode() {  # has_mode PATH OCTAL
  find "$1" -maxdepth 0 -perm "$2" | grep -q .
}

packaging=$(cd "$(dirname "$0")/../../packaging" && pwd)
staging="$test_root/root"

# A dry run lists every change and creates nothing.
sh "$packaging/install.sh" --build-dir "$CKGIT_BUILD_DIR" --staging "$staging" --dry-run >"$test_root/plan.out"
[ ! -e "$staging" ] || fail "dry run created files"
grep -q 'Dry run: nothing was changed' "$test_root/plan.out"
grep -q '+ install .*/usr/bin/ck-git-hostingd (root:root 0755)' "$test_root/plan.out"
grep -q '+ write .*/etc/ssh/sshd_config.d/ck-git-hosting.conf' "$test_root/plan.out"

# Without a terminal and without --yes the installer refuses to apply.
if sh "$packaging/install.sh" --build-dir "$CKGIT_BUILD_DIR" --staging "$staging" </dev/null >/dev/null 2>&1; then
  fail "installer applied changes without confirmation"
fi
[ ! -e "$staging" ] || fail "refused installation still created files"

sh "$packaging/install.sh" --build-dir "$CKGIT_BUILD_DIR" --staging "$staging" --yes --http-port 8420 \
  >"$test_root/apply.out"
grep -q 'Installation complete' "$test_root/apply.out"
for executable in usr/bin/ck-git-hostingd usr/bin/ck-git-shell usr/bin/ckgit-admin \
  usr/bin/ck-ci-runnerd usr/bin/ck-pagesd usr/bin/ck-outboxd usr/lib/ck-git-hosting/hooks/post-receive; do
  [ -x "$staging/$executable" ] || fail "missing executable $executable"
done
server_ini="$staging/etc/ck-git-hosting/server.ini"
authorized_keys="$staging/etc/ck-git-hosting/authorized_keys"
unit="$staging/etc/systemd/system/ck-git-hosting.service"
runner_unit="$staging/etc/systemd/system/ck-ci-runner.service"
pages_unit="$staging/etc/systemd/system/ck-pages.service"
outbox_unit="$staging/etc/systemd/system/ck-outbox.service"
dropin="$staging/etc/ssh/sshd_config.d/ck-git-hosting.conf"
[ -f "$server_ini" ] || fail "server.ini was not written"
[ -f "$authorized_keys" ] || fail "authorized_keys was not created"
[ ! -s "$authorized_keys" ] || fail "authorized_keys must start empty"
grep -q '^http_port=8420$' "$server_ini"
grep -q '^hook_directory=/usr/lib/ck-git-hosting/hooks$' "$server_ini"
grep -q '^ci_build_root=/var/lib/ck-git-hosting/ci-build$' "$server_ini"
grep -q '^ci_cache_root=/var/lib/ck-git-hosting/ci-cache$' "$server_ini"
grep -q '^pages_root=/var/lib/ck-git-hosting/pages$' "$server_ini"
grep -q '^ExecStart=/usr/bin/ck-git-hostingd --config /etc/ck-git-hosting/server.ini$' "$unit"
grep -q '^User=ckgit$' "$unit"
grep -q '^ProtectSystem=strict$' "$unit"
grep -q '^ReadWritePaths=/var/lib/ck-git-hosting /srv/ck-git-hosting/repos$' "$unit"
grep -q '^ExecStart=/usr/bin/ck-ci-runnerd serve --config /etc/ck-git-hosting/server.ini$' "$runner_unit"
grep -q '^User=ckgit$' "$runner_unit"
grep -q '^RestrictNamespaces=user mnt net pid ipc$' "$runner_unit"
# It writes what a build produces, not the rest of the service's home, where
# other programs find what they execute or read as configuration.
[ "$(grep '^ReadWritePaths=' "$runner_unit")" = 'ReadWritePaths=/var/lib/ck-git-hosting/state /var/lib/ck-git-hosting/ci-build
ReadWritePaths=/var/lib/ck-git-hosting/ci-cache /var/lib/ck-git-hosting/pages' ] || fail "the CI runner unit may write elsewhere"
# A stop must reach only the runner, which hands its job back to the queue;
# the default control-group kill would fail the running step instead.
grep -q '^KillMode=mixed$' "$runner_unit" || fail "the CI runner unit does not let the runner hand its job back"
grep -q '^ExecCondition=/usr/bin/ck-pagesd check --config /etc/ck-git-hosting/server.ini$' "$pages_unit"
grep -q '^ExecStart=/usr/bin/ck-pagesd serve --config /etc/ck-git-hosting/server.ini$' "$pages_unit"
grep -q '^User=ckgit$' "$pages_unit"
# The one server process that may reach other machines writes only its queues,
# and the dashboard daemon stays confined to this machine.
grep -q '^ExecCondition=/usr/bin/ck-outboxd check --config /etc/ck-git-hosting/server.ini$' "$outbox_unit"
grep -q '^ExecStart=/usr/bin/ck-outboxd serve --config /etc/ck-git-hosting/server.ini$' "$outbox_unit"
grep -q '^User=ckgit$' "$outbox_unit"
grep -q '^ReadWritePaths=/var/lib/ck-git-hosting/state/outbox /var/lib/ck-git-hosting/state/runtime$' "$outbox_unit"
grep -q '^ReadWritePaths=/var/lib/ck-git-hosting/state/projects /var/lib/ck-git-hosting/state/events$' "$outbox_unit"
grep -q '^IPAddressDeny=any$' "$unit" || fail "the dashboard daemon may reach other machines"

# WP10: the deploy timer is staged, disabled by default -- never in the
# installer's own enable step -- with the explicit opt-in named for the
# administrator. A structural check of the source itself, not just this
# staging run's output, since staging mode skips the whole enable step for
# every unit and so cannot show the difference on its own.
deploy_unit="$staging/etc/systemd/system/ck-git-hosting-deploy.service"
deploy_timer="$staging/etc/systemd/system/ck-git-hosting-deploy.timer"
[ -f "$deploy_unit" ] || fail "deploy service was not staged"
[ -f "$deploy_timer" ] || fail "deploy timer was not staged"
grep -q '^Type=oneshot$' "$deploy_unit"
grep -q '^ExecStart=/usr/bin/ck-git-hosting-deploy --if-new --wait 600 --config /etc/ck-git-hosting/server.ini$' "$deploy_unit"
grep -q '^OnBootSec=5min$' "$deploy_timer"
grep -q '^OnUnitActiveSec=10min$' "$deploy_timer"
grep -q '^Persistent=false$' "$deploy_timer"
grep -q '^WantedBy=timers.target$' "$deploy_timer"
# The backup and the check of the repositories. Without a place for backups the
# backup would fail every night, so its timer is left for the administrator.
maintenance_units='ck-git-hosting-backup.service ck-git-hosting-backup.timer ck-git-hosting-check.service ck-git-hosting-check.timer'
for name in $maintenance_units; do
  [ -f "$staging/etc/systemd/system/$name" ] || fail "$name was not staged"
done
grep -q '^ExecStart=/usr/bin/ckgit-admin backup --config /etc/ck-git-hosting/server.ini$' "$staging/etc/systemd/system/ck-git-hosting-backup.service"
grep -q '^ExecStart=/usr/bin/ckgit-admin check-repositories --config /etc/ck-git-hosting/server.ini --minutes 90$' "$staging/etc/systemd/system/ck-git-hosting-check.service"
for unit_with_data in ck-git-hosting ck-ci-runner ck-pages ck-outbox ck-git-hosting-backup ck-git-hosting-check; do
  grep -q '^RequiresMountsFor=/var/lib/ck-git-hosting' "$staging/etc/systemd/system/$unit_with_data.service" ||
    fail "$unit_with_data.service may start before the disk with its data is mounted"
done
grep -q '^#backup_root=' "$staging/etc/ck-git-hosting/server.ini" || fail "the new server.ini does not mention the backup"
# Everything both the installer and the package enable is in their one list of
# services: neither the deploy timer nor the backup, which has no place yet.
for enabling in "$packaging/install.sh" "$packaging/debian/ck-git-hosting.postinst"; do
  grep -q "^services='ck-git-hosting.service ck-ci-runner.service ck-pages.service ck-outbox.service ck-git-hosting-check.timer'$" "$enabling" ||
    fail "$enabling: the list of enabled services has changed; review it for an accidental addition"
done
grep -q 'ck-git-hosting-deploy.timer' "$packaging/install.sh" ||
  fail "install.sh's final message should name the explicit opt-in"
grep -q '^Match User ckgit$' "$dropin"
grep -q '^    AuthorizedKeysFile /etc/ck-git-hosting/authorized_keys$' "$dropin"
grep -q '^    PermitTTY no$' "$dropin"
has_mode "$staging/var/lib/ck-git-hosting/state" 0700 || fail "state root must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/ci-build" 0700 || fail "CI build root must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/ci-cache" 0700 || fail "CI cache root must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/state/runtime" 0700 || fail "runtime status dir must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/state/outbox" 0700 || fail "outbox must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/state/secrets" 0700 || fail "secrets directory must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/state/projects" 0700 || fail "project records must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/state/events" 0700 || fail "event log directory must be mode 0700"
has_mode "$staging/var/lib/ck-git-hosting/pages" 0700 || fail "pages root must be mode 0700"
has_mode "$staging/srv/ck-git-hosting/repos" 0750 || fail "repository root must be mode 0750"
has_mode "$server_ini" 0640 || fail "server.ini must be mode 0640"
has_mode "$authorized_keys" 0644 || fail "authorized_keys must be mode 0644"

# The daemon parses the staged configuration without opening any path.
check_output=$("$CKGIT_HOSTINGD" --config "$server_ini" --check)
[ "$check_output" = 'schema_version=1
repo_root=/srv/ck-git-hosting/repos
control_socket=/run/ck-git-hosting/control.sock
state_root=/var/lib/ck-git-hosting/state
hook_directory=/usr/lib/ck-git-hosting/hooks
http_port=8420
pages_root=/var/lib/ck-git-hosting/pages' ] || fail "unexpected --check output: $check_output"

# Reinstalling preserves administrator-owned files.
printf '# customized by the administrator\n' >>"$server_ini"
printf 'ssh-ed25519 AAAAexample placeholder\n' >"$authorized_keys"
sh "$packaging/install.sh" --build-dir "$CKGIT_BUILD_DIR" --staging "$staging" --yes >"$test_root/reinstall.out"
grep -q '= keep existing .*server.ini' "$test_root/reinstall.out"
grep -q '# customized by the administrator' "$server_ini"
grep -q 'placeholder' "$authorized_keys"

# An update that cannot be completed leaves the installed files as they are.
# Root ignores the permission that makes it fail here; as root,
# tests/packages/installer_cycle.sh covers this and the services.
if [ "$(id -u)" -ne 0 ]; then
  mkdir "$test_root/newer" "$test_root/newer/bin" "$test_root/newer/hooks"
  for program in ck-git-hostingd ck-git-shell ckgit-admin ck-ci-runnerd ck-pagesd ck-outboxd; do
    printf 'newer\n' >"$test_root/newer/bin/$program"
  done
  printf 'newer\n' >"$test_root/newer/hooks/post-receive"
  chmod 0000 "$test_root/newer/hooks/post-receive"
  if sh "$packaging/install.sh" --build-dir "$test_root/newer" --staging "$staging" --yes >"$test_root/failed.out" 2>&1; then
    fail "an update that cannot read one of its files succeeded"
  fi
  grep -q 'before any installed file was replaced' "$test_root/failed.out" || fail "the failed update does not say what it left"
  cmp "$CKGIT_BUILD_DIR/bin/ck-git-hostingd" "$staging/usr/bin/ck-git-hostingd" || fail "a failed update replaced a program"
  leftovers=$(find "$staging" -name '*.ck-new' -o -name '*.ck-old')
  [ -z "$leftovers" ] || fail "a failed update left temporary files behind: $leftovers"
fi

# Configuration file and explicit path options are mutually exclusive.
set +e
"$CKGIT_HOSTINGD" --config "$server_ini" --repo-root "$test_root" --check >/dev/null 2>&1
mixed_status=$?
set -e
[ "$mixed_status" -eq 2 ] || fail "mixed configuration sources were not rejected as usage"
printf 'schema_version=1\nrepo_root=relative/path\ncontrol_socket=/tmp/x.sock\n' >"$test_root/bad.ini"
set +e
"$CKGIT_HOSTINGD" --config "$test_root/bad.ini" --check >/dev/null 2>&1
bad_status=$?
set -e
[ "$bad_status" -eq 1 ] || fail "relative repo_root was not rejected"
printf 'schema_version=1\nrepo_root=/srv/x\ncontrol_socket=/run/x.sock\nlisten=0.0.0.0\n' >"$test_root/unknown.ini"
if "$CKGIT_HOSTINGD" --config "$test_root/unknown.ini" --check >/dev/null 2>&1; then
  fail "unknown server configuration field was accepted"
fi

# A real daemon starts from a configuration file alone.
mkdir "$test_root/repos" "$test_root/state" "$test_root/hooks"
chmod 0700 "$test_root/state"
cp "$staging/usr/lib/ck-git-hosting/hooks/post-receive" "$test_root/hooks/post-receive"
chmod 0755 "$test_root/hooks/post-receive"
printf '%s\n' 'schema_version=1' "repo_root=$test_root/repos" "control_socket=$test_root/control.sock" \
  "state_root=$test_root/state" "hook_directory=$test_root/hooks" >"$test_root/server.ini"
"$CKGIT_HOSTINGD" --config "$test_root/server.ini" >"$test_root/server.log" 2>&1 &
server_pid=$!
attempt=0
while [ ! -S "$test_root/control.sock" ]; do
  if ! kill -0 "$server_pid" 2>/dev/null; then
    sed -n '1,40p' "$test_root/server.log" >&2
    fail "daemon exited before its control socket was ready"
  fi
  attempt=$((attempt + 1))
  [ "$attempt" -lt 20 ] || fail "control socket did not become ready"
  sleep 1
done
created=$(SSH_ORIGINAL_COMMAND='ckgit-rpc 1 create delta main' "$CK_GIT_SHELL" \
  --client-id mac-studio --repo-root "$test_root/repos" --control-socket "$test_root/control.sock")
[ "$created" = 'ok created' ] || fail "configuration-driven daemon did not create a project"
[ "$(git --git-dir "$test_root/repos/delta.git" config --get core.hooksPath)" = "$test_root/hooks" ]
kill -TERM "$server_pid"
wait "$server_pid"
server_pid=''

# Pairing prints one restricted authorized_keys line and rejects unsafe input.
key_data='AAAAC3NzaC1lZDI1NTE5AAAAIGb6Gz7pRt8bC1pT3VbwBgV6h4v2HkQx1y7z8Q0m8ZrA'
printf 'ssh-ed25519 %s user@example.test\n' "$key_data" >"$test_root/device.pub"
line=$("$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/device.pub")
expected="restrict,command=\"/usr/bin/ck-git-shell --client-id mac-studio --repo-root /srv/ck-git-hosting/repos --control-socket /run/ck-git-hosting/control.sock --state-root /var/lib/ck-git-hosting/state\" ssh-ed25519 $key_data mac-studio"
[ "$line" = "$expected" ] || fail "unexpected authorized_keys line: $line"
printf 'ssh-dss %s legacy\n' "$key_data" >"$test_root/legacy.pub"
if "$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/legacy.pub" >/dev/null 2>&1; then
  fail "unsupported key type was accepted"
fi
printf 'command="/bin/sh" ssh-ed25519 %s injected\n' "$key_data" >"$test_root/options.pub"
if "$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/options.pub" >/dev/null 2>&1; then
  fail "key line with options prefix was accepted"
fi
if "$CKGIT_ADMIN" authorized-key --client-id '-bad' --public-key "$test_root/device.pub" >/dev/null 2>&1; then
  fail "option-like client ID was accepted"
fi
if "$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/device.pub" \
  --repo-root '/srv/ck git' >/dev/null 2>&1; then
  fail "path with whitespace was embedded in a forced command"
fi

# --install puts the line where the installed sshd drop-in says sshd looks, with
# the paths of the server's own configuration, and never twice.
"$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/device.pub" --install \
  --config "$server_ini" --authorized-keys "$authorized_keys" >"$test_root/paired.out"
grep -q "Device 'mac-studio' is now registered on line 2 of $authorized_keys" "$test_root/paired.out" ||
  fail "unexpected answer: $(cat "$test_root/paired.out")"
[ "$(sed -n 2p "$authorized_keys")" = "$expected" ] || fail "the installed line differs from the printed one"
[ "$staging$(sed -n 's/^ *AuthorizedKeysFile //p' "$dropin")" = "$authorized_keys" ] || fail "the key is not where sshd looks"
"$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/device.pub" --install \
  --config "$server_ini" --authorized-keys "$authorized_keys" | grep -q 'was already registered' || fail "repeating is not harmless"
if "$CKGIT_ADMIN" authorized-key --client-id other --public-key "$test_root/device.pub" --install \
  --config "$server_ini" --authorized-keys "$authorized_keys" 2>"$test_root/refused.out"; then
  fail "one key was registered for two devices"
fi
grep -q 'already registered on line 2' "$test_root/refused.out" || fail "unexpected refusal: $(cat "$test_root/refused.out")"
[ "$(grep -c ck-git-shell "$authorized_keys")" -eq 1 ] || fail "a refused registration changed the file"
"$CKGIT_ADMIN" keys audit --authorized-keys "$authorized_keys" --config "$server_ini" >"$test_root/audit.out" 2>&1 || true
grep -q mac-studio "$test_root/audit.out" || fail "the audit does not list the installed key"
# --config serves the printed line too; explicit paths win over it.
printf 'schema_version=1\nrepo_root=/data/repos\ncontrol_socket=/run/other.sock\nstate_root=/data/state\n' >"$test_root/other.ini"
"$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/device.pub" --config "$test_root/other.ini" \
  --state-root /data/state2 | grep -q -- '--repo-root /data/repos --control-socket /run/other.sock --state-root /data/state2"' ||
  fail "authorized-key ignores its --config"
printf 'schema_version=1\nrepo_root=/data/repos\ncontrol_socket=/run/other.sock\n' >"$test_root/other.ini"
if "$CKGIT_ADMIN" authorized-key --client-id mac-studio --public-key "$test_root/device.pub" --config "$test_root/other.ini" >/dev/null 2>&1; then
  fail "a line without a state root was made up from a configuration that has none"
fi

# Package staging mirrors the script installation with the two documented
# differences, and the release archive is a valid --build-dir.
sh "$packaging/build-deb.sh" --build-dir "$CKGIT_BUILD_DIR" --output "$test_root/deb" --arch arm64 --stage-only >/dev/null
for product in ck-git-hosting ckgit ckdocs ck-git-runner; do
  for notice in COPYING SOURCE-NOTICES.txt; do
    cmp "$packaging/../third_party/libarchive/$notice" "$test_root/deb/$product/usr/share/doc/$product/libarchive/$notice" ||
      fail "$product package lacks the original libarchive notice $notice"
  done
done
[ -x "$test_root/deb/ck-git-hosting/usr/bin/ck-git-hostingd" ] || fail "staged server package lacks the daemon"
[ -x "$test_root/deb/ck-git-hosting/usr/bin/ck-ci-runnerd" ] || fail "staged server package lacks the CI runner"
[ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/ck-git-hosting.service" ] || fail "packaged unit is not under /usr/lib/systemd/system"
[ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/ck-ci-runner.service" ] || fail "packaged CI runner unit is not under /usr/lib/systemd/system"
[ -x "$test_root/deb/ck-git-hosting/usr/bin/ck-pagesd" ] || fail "staged server package lacks the pages server"
[ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/ck-pages.service" ] || fail "packaged pages unit is not under /usr/lib/systemd/system"
[ -x "$test_root/deb/ck-git-hosting/usr/bin/ck-outboxd" ] || fail "staged server package lacks the outbox service"
[ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/ck-outbox.service" ] || fail "packaged outbox unit is not under /usr/lib/systemd/system"
[ -x "$test_root/deb/ck-git-hosting/usr/bin/ck-git-hosting-deploy" ] || fail "staged server package lacks ck-git-hosting-deploy"
[ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/ck-git-hosting-deploy.service" ] || fail "packaged deploy unit is not under /usr/lib/systemd/system"
[ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/ck-git-hosting-deploy.timer" ] || fail "packaged deploy timer is not under /usr/lib/systemd/system"
for name in $maintenance_units; do
  [ -f "$test_root/deb/ck-git-hosting/usr/lib/systemd/system/$name" ] || fail "packaged $name is not under /usr/lib/systemd/system"
done
# The remote runner package: its own binary path (no file shared with the
# server package), its own unit, never a server.ini or the server's units.
runner_pkg="$test_root/deb/ck-git-runner"
[ -x "$runner_pkg/usr/lib/ck-git-runner/ck-ci-runnerd" ] || fail "the runner package lacks its runner binary"
[ -L "$runner_pkg/usr/bin/ck-git-runner" ] || fail "the runner package lacks the ck-git-runner command"
[ -f "$runner_pkg/usr/lib/systemd/system/ck-git-runner.service" ] || fail "the runner package lacks its unit"
grep -q '^User=ckgit-runner$' "$runner_pkg/usr/lib/systemd/system/ck-git-runner.service" ||
  fail "the runner unit does not run as the runner account"
grep -q 'serve --remote --config /etc/ck-git-hosting/runner.ini$' "$runner_pkg/usr/lib/systemd/system/ck-git-runner.service" ||
  fail "the runner unit does not start the remote runner"
grep -q '^KillMode=mixed$' "$runner_pkg/usr/lib/systemd/system/ck-git-runner.service" ||
  fail "the remote runner unit does not let the runner hand its job back"
[ ! -e "$runner_pkg/usr/bin/ck-ci-runnerd" ] && [ ! -e "$runner_pkg/etc/ck-git-hosting/server.ini" ] ||
  fail "the runner package overlaps the server package"
grep -q 'useradd --system --user-group --home-dir /var/lib/ck-git-runner' "$runner_pkg/DEBIAN/postinst" ||
  fail "the runner package does not create its account"
grep -q 'disable --now ck-git-hosting-deploy.timer' "$test_root/deb/ck-git-hosting/DEBIAN/prerm" ||
  fail "prerm must disable the deploy timer on removal"
grep -q 'disable --now ck-git-hosting-deploy.timer ck-git-hosting-backup.timer' "$test_root/deb/ck-git-hosting/DEBIAN/prerm" ||
  fail "prerm must disable the backup and check timers on removal"
[ ! -e "$test_root/deb/ck-git-hosting/etc/systemd" ] || fail "package must not ship the unit under /etc"
[ ! -e "$test_root/deb/ck-git-hosting/etc/ck-git-hosting/authorized_keys" ] || fail "package must not ship authorized_keys"
grep -q '^Package: ck-git-hosting$' "$test_root/deb/ck-git-hosting/DEBIAN/control"
grep -q '^Version: ' "$test_root/deb/ck-git-hosting/DEBIAN/control"
# WP6/D7: a snapshot build's default version uses '~', which dpkg orders
# below the plain release of the same VERSION -- so a real release package
# always outranks any earlier development build, never the reverse.
staged_version=$(sed -n 's/^Version: //p' "$test_root/deb/ck-git-hosting/DEBIAN/control")
case "$staged_version" in
  *~*) ;;
  *) fail "a snapshot build's default version does not use '~': $staged_version" ;;
esac
if command -v dpkg >/dev/null 2>&1; then
  dpkg --compare-versions "$staged_version" lt "${staged_version%%~*}" ||
    fail "a snapshot version does not sort below the plain release: $staged_version"
fi
grep -q '^Architecture: arm64$' "$test_root/deb/ck-git-hosting/DEBIAN/control"
grep -q '^/etc/ck-git-hosting/server.ini$' "$test_root/deb/ck-git-hosting/DEBIAN/conffiles"
# Every file below /etc is the administrator's to change, so all are conffiles.
(cd "$test_root/deb/ck-git-hosting" && find etc -type f | sed 's|^|/|' | LC_ALL=C sort) >"$test_root/etc-files"
LC_ALL=C sort "$test_root/deb/ck-git-hosting/DEBIAN/conffiles" | cmp - "$test_root/etc-files" ||
  fail "the package's conffiles are not exactly its files below /etc"
for package_name in ck-git-hosting ck-git-runner; do
  for script in postinst prerm postrm; do
    [ -x "$test_root/deb/$package_name/DEBIAN/$script" ] || fail "$package_name: $script must be executable"
    sh -n "$test_root/deb/$package_name/DEBIAN/$script"
  done
done
# An empty line would end the control paragraph and lose the fields after it.
for control in "$test_root"/deb/*/DEBIAN/control; do
  if grep -q '^$' "$control"; then fail "$control has an empty line"; fi
  grep -q '^Description: ' "$control" || fail "$control has no description"
done
[ -x "$test_root/deb/ckgit/usr/bin/ckgit" ] || fail "staged client package lacks ckgit"
grep -q '^Package: ckgit$' "$test_root/deb/ckgit/DEBIAN/control"
[ -f "$test_root/deb/ckgit/usr/share/doc/ckgit/copyright" ] || fail "client package lacks a copyright file"
[ -x "$test_root/deb/ckdocs/usr/bin/ckdocs" ] || fail "staged ckdocs package lacks ckdocs"
grep -q '^Package: ckdocs$' "$test_root/deb/ckdocs/DEBIAN/control"
grep -q '^Section: doc$' "$test_root/deb/ckdocs/DEBIAN/control"
[ -f "$test_root/deb/ckdocs/usr/share/doc/ckdocs/copyright" ] || fail "ckdocs package lacks a copyright file"
grep -q '^Recommends: ckgit, ckdocs$' "$test_root/deb/ck-git-hosting/DEBIAN/control" ||
  fail "server package should recommend both ckgit and ckdocs"
sh "$packaging/build-tarball.sh" --build-dir "$CKGIT_BUILD_DIR" --output "$test_root/tar" --platform test-server >/dev/null
sh "$packaging/build-tarball.sh" --build-dir "$CKGIT_BUILD_DIR" --output "$test_root/tar" --platform test-client --client-only >/dev/null
version=$(tr -d '[:space:]' <"$packaging/../VERSION")
for archive_name in "ck-git-hosting-$version-test-server" "ckgit-$version-test-client"; do
  for notice in COPYING SOURCE-NOTICES.txt; do
    tar -xOf "$test_root/tar/$archive_name.tar.gz" "$archive_name/third_party/libarchive/$notice" >"$test_root/notice"
    cmp "$packaging/../third_party/libarchive/$notice" "$test_root/notice" || fail "binary tarball lacks original libarchive notices"
  done
done
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/packaging/install.sh$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/hooks/post-receive$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/bin/ck-ci-runnerd$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/packaging/systemd/ck-ci-runner.service$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/bin/ck-pagesd$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/packaging/systemd/ck-pages.service$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/packaging/systemd/ck-git-hosting-deploy.service$"
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/packaging/systemd/ck-git-hosting-deploy.timer$"
for name in $maintenance_units; do
  tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/packaging/systemd/$name$"
done
tar -tzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" | grep -q "^ck-git-hosting-$version-test-server/bin/ckdocs$" ||
  fail "server archive should also carry ckdocs, for manual use on the server"
tar -tzf "$test_root/tar/ckgit-$version-test-client.tar.gz" | grep -q "^ckgit-$version-test-client/bin/ckgit$"
tar -tzf "$test_root/tar/ckgit-$version-test-client.tar.gz" | grep -q "^ckgit-$version-test-client/bin/ckdocs$" ||
  fail "client archive should carry ckdocs alongside ckgit"
if tar -tzf "$test_root/tar/ckgit-$version-test-client.tar.gz" | grep -q 'ck-git-hostingd'; then
  fail "client archive must not contain server binaries"
fi
if tar -tzf "$test_root/tar/ckgit-$version-test-client.tar.gz" | grep -q 'ck-ci-runnerd'; then
  fail "client archive must not contain the CI runner"
fi
if tar -tzf "$test_root/tar/ckgit-$version-test-client.tar.gz" | grep -q 'ck-pagesd'; then
  fail "client archive must not contain the pages server"
fi
mkdir "$test_root/unpacked"
tar -xzf "$test_root/tar/ck-git-hosting-$version-test-server.tar.gz" -C "$test_root/unpacked"
sh "$test_root/unpacked/ck-git-hosting-$version-test-server/packaging/install.sh" \
  --build-dir "$test_root/unpacked/ck-git-hosting-$version-test-server" --staging "$test_root/from-archive" --yes >/dev/null
[ -x "$test_root/from-archive/usr/bin/ck-git-shell" ] || fail "archive is not a usable --build-dir"

# Removal keeps repositories, configuration, and state unless asked otherwise.
sh "$packaging/uninstall.sh" --staging "$staging" --yes >"$test_root/uninstall.out"
for notice in COPYING SOURCE-NOTICES.txt; do
  [ ! -e "$staging/usr/share/doc/ck-git-hosting/libarchive/$notice" ] || fail "libarchive notice was not removed"
done
grep -q 'Removal complete' "$test_root/uninstall.out"
[ ! -e "$staging/usr/bin/ck-git-hostingd" ] || fail "daemon binary was not removed"
[ ! -e "$staging/usr/bin/ck-ci-runnerd" ] || fail "CI runner binary was not removed"
[ ! -e "$staging/usr/bin/ck-pagesd" ] || fail "pages server binary was not removed"
[ ! -e "$staging/usr/bin/ck-outboxd" ] || fail "outbox service binary was not removed"
[ ! -e "$staging/usr/lib/ck-git-hosting" ] || fail "hook directory was not removed"
[ ! -e "$unit" ] || fail "unit file was not removed"
[ ! -e "$runner_unit" ] || fail "CI runner unit was not removed"
[ ! -e "$pages_unit" ] || fail "pages unit was not removed"
[ ! -e "$outbox_unit" ] || fail "outbox unit was not removed"
[ ! -e "$deploy_unit" ] || fail "deploy service was not removed"
[ ! -e "$deploy_timer" ] || fail "deploy timer was not removed"
for name in $maintenance_units; do
  [ ! -e "$staging/etc/systemd/system/$name" ] || fail "$name was not removed"
done
[ ! -e "$dropin" ] || fail "sshd drop-in was not removed"
[ -f "$server_ini" ] || fail "server.ini was removed without --remove-state"
[ -f "$authorized_keys" ] || fail "authorized_keys was removed without --remove-state"
[ -d "$staging/srv/ck-git-hosting/repos" ] || fail "repositories were removed without --remove-repositories"
[ -d "$staging/var/lib/ck-git-hosting/state" ] || fail "state was removed without --remove-state"
sh "$packaging/uninstall.sh" --staging "$staging" --yes --remove-state --remove-repositories >/dev/null
[ ! -e "$staging/etc/ck-git-hosting" ] || fail "configuration survived --remove-state"
[ ! -e "$staging/var/lib/ck-git-hosting" ] || fail "state survived --remove-state"
[ ! -e "$staging/srv/ck-git-hosting" ] || fail "repositories survived --remove-repositories"

echo "install integration test passed"
