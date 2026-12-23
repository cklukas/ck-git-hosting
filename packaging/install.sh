#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Installs the ck-git-hosting server as a hardened systemd service on a Debian
# or similar Linux host.  Every change is listed before anything is applied;
# --dry-run stops after the list.  --staging DIR lays out the identical tree
# beneath DIR without touching accounts, systemd, or sshd, which is how the
# installer is exercised by the test suite on a workstation.
#
# Running it again updates the installation.  Every new file is first written
# beside the one it replaces; only when all are there and the new daemon accepts
# the existing server.ini are they renamed into place, and the services are
# restarted.  When anything fails, up to and including a service that does not
# come up again, the previous files are put back and the services restarted.

set -eu

usage() {
  cat <<'USAGE'
Usage: install.sh --build-dir DIR [--staging DIR] [--dry-run] [--yes]
                  [--http-port PORT] [--no-service] [--no-sshd]

  --build-dir DIR   build directory containing bin/ and hooks/ (make all)
  --staging DIR     install beneath DIR only; skips account, systemd, and sshd
  --dry-run         print the planned changes and exit
  --yes             apply without an interactive confirmation
  --http-port PORT  enable the loopback dashboard in a newly written server.ini
  --no-service      install the unit files but do not enable, start or restart them
  --no-sshd         do not write the sshd drop-in for the ckgit account
USAGE
}

build_dir=''
staging=''
dry_run=0
assume_yes=0
http_port=''
configure_service=1
configure_sshd=1

while [ $# -gt 0 ]; do
  case "$1" in
    --build-dir) [ $# -ge 2 ] || { usage >&2; exit 2; }; build_dir=$2; shift 2 ;;
    --staging) [ $# -ge 2 ] || { usage >&2; exit 2; }; staging=$2; shift 2 ;;
    --http-port) [ $# -ge 2 ] || { usage >&2; exit 2; }; http_port=$2; shift 2 ;;
    --dry-run) dry_run=1; shift ;;
    --yes) assume_yes=1; shift ;;
    --no-service) configure_service=0; shift ;;
    --no-sshd) configure_sshd=0; shift ;;
    --help|-h) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
done

fail() {
  printf 'install.sh: %s\n' "$1" >&2
  exit 1
}

[ -n "$build_dir" ] || { usage >&2; exit 2; }
for required in bin/ck-git-hostingd bin/ck-git-shell bin/ckgit-admin bin/ck-ci-runnerd bin/ck-pagesd bin/ck-outboxd hooks/post-receive; do
  [ -f "$build_dir/$required" ] || fail "missing build product: $build_dir/$required (run make all first)"
done
if [ -n "$http_port" ]; then
  case "$http_port" in
    ''|*[!0-9]*) fail "--http-port must be numeric" ;;
  esac
  [ "$http_port" -le 65535 ] || fail "--http-port must be 0 to 65535"
fi
if [ -n "$staging" ]; then
  case "$staging" in
    /*) ;;
    *) fail "--staging must be an absolute path" ;;
  esac
else
  [ "$(id -u)" -eq 0 ] || fail "a real installation must run as root; use --staging DIR to test"
  [ "$(uname -s)" = Linux ] || fail "the packaged service targets Linux with systemd"
  # Both would own the same files, and the next package upgrade would undo
  # this installation silently.
  if command -v dpkg-query >/dev/null 2>&1 &&
    [ "$(dpkg-query -W -f '${db:Status-Status}' ck-git-hosting 2>/dev/null)" = installed ]; then
    fail "the ck-git-hosting Debian package is installed; update that package, or remove it first (apt remove ck-git-hosting)"
  fi
fi
# Directories created on the way must not take over a private umask: the
# service account has to reach the hook directory.
umask 022

# The installed layout.  packaging/uninstall.sh and include/ckgit/install_layout.hpp
# describe the same paths.
bin_dir="$staging/usr/bin"
hook_dir="$staging/usr/lib/ck-git-hosting/hooks"
etc_dir="$staging/etc/ck-git-hosting"
srv_dir="$staging/srv/ck-git-hosting"
repo_root="$srv_dir/repos"
lib_dir="$staging/var/lib/ck-git-hosting"
state_root="$lib_dir/state"
ci_build_root="$lib_dir/ci-build"
ci_cache_root="$lib_dir/ci-cache"
pages_root="$lib_dir/pages"
unit_dir="$staging/etc/systemd/system"
sshd_dir="$staging/etc/ssh/sshd_config.d"
sshd_dropin="$sshd_dir/ck-git-hosting.conf"
server_ini="$etc_dir/server.ini"
authorized_keys="$etc_dir/authorized_keys"
script_dir=$(cd "$(dirname "$0")" && pwd)
archive_notices="$staging/usr/share/doc/ck-git-hosting/libarchive"
deploy_config_dir="$etc_dir/deploy.d"
binaries='ck-git-hostingd ck-git-shell ckgit-admin ck-ci-runnerd ck-pagesd ck-outboxd'
# A service is enabled when its unit is installed for the first time, which can
# be an update that brings a new one.  ck-pages.service's own
# ExecCondition (ck-pagesd check) keeps it cleanly inactive, not
# restart-looping, until pages_http_port is also set, so it starts on its own
# once that key is uncommented and the service is restarted.  The same holds for
# ck-outbox.service until something is configured that sends anything to another
# machine.  The check of the repositories only reads them.
services='ck-git-hosting.service ck-ci-runner.service ck-pages.service ck-outbox.service ck-git-hosting-check.timer'
# The deploy service and its timer are installed like every other unit, but
# never enabled here: running it means trusting whoever can push a tag to
# the deployed project with root on this machine (see its own header
# comment and docs/operations/05-releases-and-deploy.md). Opting in is a
# separate, explicit step an administrator takes deliberately.
# The backup needs a place first (backup_root in server.ini), so its timer is
# left to the administrator as well.
units="$services ck-git-hosting-check.service ck-git-hosting-backup.service ck-git-hosting-backup.timer \
ck-git-hosting-deploy.service ck-git-hosting-deploy.timer"

# Every file taken from the build or the source tree:
#   COMMAND MODE SOURCE DESTINATION
each_file() {  # each_file COMMAND
  for each_name in $binaries; do
    "$1" 0755 "$build_dir/bin/$each_name" "$bin_dir/$each_name"
  done
  "$1" 0755 "$script_dir/ck-git-hosting-deploy" "$bin_dir/ck-git-hosting-deploy"
  "$1" 0755 "$build_dir/hooks/post-receive" "$hook_dir/post-receive"
  for each_name in COPYING SOURCE-NOTICES.txt; do
    "$1" 0644 "$script_dir/../third_party/libarchive/$each_name" "$archive_notices/$each_name"
  done
  for each_name in $units; do
    "$1" 0644 "$script_dir/systemd/$each_name" "$unit_dir/$each_name"
  done
  # Private like its directory: ck-git-hosting-deploy --all refuses to read
  # anything in there that others can read -- see its --deploy-config-dir
  # help text.
  "$1" 0600 "$script_dir/deploy.d/ck-git-hosting.conf.example" "$deploy_config_dir/ck-git-hosting.conf.example"
}

require_source() {
  [ -f "$2" ] || fail "missing file: $2"
}
each_file require_source

as_root=0
[ -z "$staging" ] && [ "$(id -u)" -eq 0 ] && as_root=1
mode=plan

# act DESCRIPTION COMMAND...: list in plan mode, list and execute in apply mode.
act() {
  description=$1
  shift
  if [ "$mode" = plan ]; then
    printf '  + %s\n' "$description"
  else
    printf '  * %s\n' "$description"
    "$@"
  fi
}

install_dir() {  # install_dir MODE OWNER GROUP PATH
  if [ "$as_root" -eq 1 ]; then
    install -d -m "$1" -o "$2" -g "$3" "$4"
  else
    install -d -m "$1" "$4"
  fi
}

# The new files wait beside the ones they replace, and those beside the new
# ones, until the installation is known to work.
new=.ck-new
old=.ck-old
replaced=0

prepare_file() {  # prepare_file MODE SOURCE DESTINATION
  if [ "$as_root" -eq 1 ]; then
    install -m "$1" -o root -g root "$2" "$3$new"
  else
    install -m "$1" "$2" "$3$new"
  fi
  rm -f "$3$old"
  if [ -e "$3" ]; then cp -p "$3" "$3$old"; fi
}

prepare_files() {
  each_file prepare_file
  # A new daemon that cannot read the administrator's configuration would take
  # the server down; find out while the old one is still running.
  if [ -z "$staging" ] && [ -e "$server_ini" ]; then
    "$bin_dir/ck-git-hostingd$new" --config "$server_ini" --check >/dev/null ||
      fail "the new ck-git-hostingd does not accept $server_ini"
  fi
}

plan_file() {
  case "$1" in
    0755) printf '  + install %s (root:root 0755)\n' "$3" ;;
    *) printf '  + install %s (root:root %s)\n' "$3" "$1" ;;
  esac
}

replace_file() {
  mv "$3$new" "$3"
  printf '  * install %s (root:root %s)\n' "$3" "$1"
}

replace_files() {
  replaced=1
  each_file replace_file
}

restore_file() {
  rm -f "$3$new"
  [ "$replaced" -eq 1 ] || { rm -f "$3$old"; return 0; }
  if [ -e "$3$old" ]; then mv "$3$old" "$3"; else rm -f "$3"; fi
}

forget_old_file() {
  rm -f "$3$old"
}

# Runs on every exit that is not a complete installation.
roll_back() {
  status=$?
  trap - EXIT HUP INT TERM
  set +e
  # shellcheck disable=SC2086  # lists of unit names
  [ -z "$enabled" ] || systemctl disable --now $enabled
  each_file restore_file
  rm -f "$server_ini.new" "$authorized_keys.new" "$sshd_dropin$new"
  if [ "$replaced" -eq 1 ]; then
    if [ -z "$staging" ] && [ "$configure_service" -eq 1 ]; then
      systemctl daemon-reload
      # shellcheck disable=SC2086
      [ -z "$restarted" ] || { systemctl reset-failed $restarted; systemctl restart $restarted; }
    fi
    printf 'install.sh: the installation failed; the previous files are back in place\n' >&2
  else
    printf 'install.sh: the installation failed before any installed file was replaced\n' >&2
  fi
  [ "$status" -ne 0 ] || status=1
  exit "$status"
}

write_server_ini() {
  {
    printf '%s\n' \
      '# ck-git-hosting server configuration, schema 1.' \
      '# The daemon reads this file when it starts; restart the service after a change.' \
      'schema_version=1' \
      'repo_root=/srv/ck-git-hosting/repos' \
      'control_socket=/run/ck-git-hosting/control.sock' \
      'state_root=/var/lib/ck-git-hosting/state' \
      'hook_directory=/usr/lib/ck-git-hosting/hooks' \
      'ci_build_root=/var/lib/ck-git-hosting/ci-build' \
      'ci_cache_root=/var/lib/ck-git-hosting/ci-cache' \
      'pages_root=/var/lib/ck-git-hosting/pages'
    if [ -n "$http_port" ]; then
      printf 'http_port=%s\n' "$http_port"
    else
      printf '%s\n' '# Uncomment to serve the read-only dashboard on 127.0.0.1 only:' '#http_port=8420'
    fi
    printf '%s\n' '# Public names of the dashboard behind a reverse proxy, comma-separated (loopback' \
      '# names always work; requests for any other name are refused):' \
      '#http_hosts=git.example.org' \
      '# Let the CI buttons work through these names, too. The dashboard has no login:' \
      '# set this only when the proxy asks everybody for one.' \
      '#http_public_actions=true'
    printf '%s\n' '# Advertise the SSH destination used by visitors, not the loopback dashboard address:' \
      '#ssh_clone_target=ckgit@git-server'
    printf '%s\n' '# Uncomment and restart ck-pages.service to serve project sites on the LAN' \
      '# (the service is already enabled; it stays inactive until this is set):' \
      '#pages_http_port=8421' \
      '# Public names of the pages server besides the one in pages_public_url:' \
      '#pages_http_hosts=pages.example.org'
    printf '%s\n' '# Nothing is backed up until this names a directory, best on another disk; see' \
      '# docs/operations/03-backup-and-recovery.md for that and for a second copy:' \
      '#backup_root=/mnt/backup/ck-git-hosting'
  } >"$server_ini.new"
  mv "$server_ini.new" "$server_ini"
  chmod 0640 "$server_ini"
  [ "$as_root" -eq 1 ] && chown root:ckgit "$server_ini"
  return 0
}

write_authorized_keys() {
  : >"$authorized_keys.new"
  mv "$authorized_keys.new" "$authorized_keys"
  chmod 0644 "$authorized_keys"
  [ "$as_root" -eq 1 ] && chown root:root "$authorized_keys"
  return 0
}

write_sshd_dropin() {
  printf '%s\n' \
    '# Installed by ck-git-hosting.  Only the ckgit service account is affected.' \
    '# Device keys live in the root-owned /etc/ck-git-hosting/authorized_keys and' \
    '# each entry carries a restricted forced command; see docs/operations.' \
    'Match User ckgit' \
    '    AuthorizedKeysFile /etc/ck-git-hosting/authorized_keys' \
    '    PubkeyAuthentication yes' \
    '    PasswordAuthentication no' \
    '    KbdInteractiveAuthentication no' \
    '    AllowTcpForwarding no' \
    '    AllowAgentForwarding no' \
    '    AllowStreamLocalForwarding no' \
    '    X11Forwarding no' \
    '    PermitTTY no' \
    '    PermitTunnel no' \
    '    GatewayPorts no' \
    '    PermitUserRC no' >"$sshd_dropin$new"
  chmod 0644 "$sshd_dropin$new"
  if [ "$as_root" -eq 1 ]; then chown root:root "$sshd_dropin$new"; fi
  rm -f "$sshd_dropin$old"
  if [ -e "$sshd_dropin" ]; then cp -p "$sshd_dropin" "$sshd_dropin$old"; fi
  mv "$sshd_dropin$new" "$sshd_dropin"
}

# sshd -t also fails when its run-time directory is missing, which is normal
# where sshd is started by a socket.
sshd_accepts_configuration() {
  [ -d /run/sshd ] || install -d -m 0755 -o root -g root /run/sshd
  sshd -t
}

# A drop-in sshd rejects would lock everyone out at its next start, so it never
# stays; the installation itself is complete at this point.
validate_sshd() {
  if ! sshd_accepts_configuration; then
    if [ -e "$sshd_dropin$old" ]; then mv "$sshd_dropin$old" "$sshd_dropin"; else rm -f "$sshd_dropin"; fi
    if sshd_accepts_configuration 2>/dev/null; then
      sshd_problem="sshd rejected $sshd_dropin; it was taken back and sshd was not reloaded"
    else
      sshd_problem="sshd rejects its configuration even without $sshd_dropin; repair it, then run install.sh again"
    fi
    return 0
  fi
  rm -f "$sshd_dropin$old"
  systemctl reload ssh.service 2>/dev/null || systemctl reload sshd.service 2>/dev/null || true
  if ! sshd -T -C user=ckgit,host=localhost,addr=127.0.0.1 2>/dev/null |
    grep -qix "authorizedkeysfile $authorized_keys"; then
    sshd_problem="sshd does not read $authorized_keys for the ckgit account; check that /etc/ssh/sshd_config includes /etc/ssh/sshd_config.d/*.conf"
  fi
}

# A unit that was not there before: enable and start.  Otherwise restart what is
# enabled or running, and leave alone what the administrator switched off.
start_services() {
  systemctl daemon-reload
  for unit in $services; do
    if [ -e "$unit_dir/$unit$old" ]; then
      if ! systemctl is-enabled --quiet "$unit" && ! systemctl is-active --quiet "$unit"; then
        printf '  = %s is disabled and stays stopped (systemctl enable --now %s)\n' "$unit" "$unit"
        continue
      fi
      restarted="$restarted $unit"
      systemctl restart "$unit"
      printf '  * systemctl restart %s\n' "$unit"
    else
      enabled="$enabled $unit"
      systemctl enable --now "$unit"
      printf '  * systemctl enable --now %s\n' "$unit"
    fi
  done
  # A service of Type=simple counts as started as soon as its process exists.
  sleep 3
  for unit in $restarted $enabled; do
    if systemctl is-failed --quiet "$unit" || [ "$(systemctl show -p SubState --value "$unit")" = auto-restart ]; then
      systemctl --no-pager --lines=20 status "$unit" >&2 || true
      fail "$unit does not stay up"
    fi
  done
}

create_account() {
  useradd --system --user-group --home-dir /var/lib/ck-git-hosting --no-create-home \
    --shell /bin/sh --comment 'ck-git-hosting service' ckgit
}

steps() {
  if [ -z "$staging" ]; then
    if getent passwd ckgit >/dev/null 2>&1; then
      printf '  = keep existing account ckgit\n'
    else
      act 'create locked system account ckgit (home /var/lib/ck-git-hosting, shell /bin/sh, no password)' create_account
    fi
  fi
  act "create $etc_dir (root:root 0755)" install_dir 0755 root root "$etc_dir"
  act "create $srv_dir (root:root 0755)" install_dir 0755 root root "$srv_dir"
  act "create $repo_root (ckgit:ckgit 0750)" install_dir 0750 ckgit ckgit "$repo_root"
  act "create $lib_dir (ckgit:ckgit 0750)" install_dir 0750 ckgit ckgit "$lib_dir"
  act "create $state_root (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$state_root"
  act "create $state_root/runtime (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$state_root/runtime"
  # What ck-outboxd may write: its queues, the records of the mirrors and the
  # event log. secrets holds the credentials it uses, below the state root
  # because that is what CI builds cannot see.
  act "create $state_root/outbox (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$state_root/outbox"
  act "create $state_root/projects (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$state_root/projects"
  act "create $state_root/events (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$state_root/events"
  act "create $state_root/secrets (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$state_root/secrets"
  act "create $ci_build_root (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$ci_build_root"
  act "create $ci_cache_root (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$ci_cache_root"
  act "create $pages_root (ckgit:ckgit 0700)" install_dir 0700 ckgit ckgit "$pages_root"
  act "create $hook_dir (root:root 0755)" install_dir 0755 root root "$hook_dir"
  [ -n "$staging" ] && act "create $bin_dir" install_dir 0755 root root "$bin_dir"
  act "create $archive_notices" install_dir 0755 root root "$archive_notices"
  [ -n "$staging" ] && act "create $unit_dir" install_dir 0755 root root "$unit_dir"
  # 0700, root:root: ck-git-hosting-deploy --all refuses to read this
  # directory, or anything in it, unless it is exactly this private.
  act "create $deploy_config_dir (root:root 0700)" install_dir 0700 root root "$deploy_config_dir"
  if [ "$mode" = plan ]; then
    each_file plan_file
  else
    prepare_files
    replace_files
  fi
  if [ -e "$server_ini" ]; then
    printf '  = keep existing %s\n' "$server_ini"
  else
    act "write $server_ini (root:ckgit 0640)" write_server_ini
  fi
  if [ -e "$authorized_keys" ]; then
    printf '  = keep existing %s\n' "$authorized_keys"
  else
    act "create empty $authorized_keys (root:root 0644)" write_authorized_keys
  fi
  if [ -z "$staging" ] && [ "$configure_service" -eq 1 ]; then
    if [ "$mode" = plan ]; then
      printf '  + systemctl daemon-reload\n'
      for unit in $services; do
        if [ -e "$unit_dir/$unit" ]; then
          printf '  + systemctl restart %s, unless it is disabled\n' "$unit"
        else
          printf '  + systemctl enable --now %s\n' "$unit"
        fi
      done
    else
      start_services
    fi
  fi
  if [ "$configure_sshd" -eq 1 ]; then
    if [ -n "$staging" ]; then
      act "create $sshd_dir" install_dir 0755 root root "$sshd_dir"
      act "write $sshd_dropin (root:root 0644)" write_sshd_dropin
    elif [ -d /etc/ssh/sshd_config.d ] && grep -q 'sshd_config\.d' /etc/ssh/sshd_config 2>/dev/null; then
      act "write $sshd_dropin (Match User ckgit: root-owned AuthorizedKeysFile, no forwarding, no PTY)" write_sshd_dropin
      act 'validate the complete sshd configuration and reload sshd' validate_sshd
    else
      printf '  ! /etc/ssh/sshd_config does not include sshd_config.d; add the Match User ckgit block manually (see docs/operations)\n'
    fi
  fi
}

printf 'ck-git-hosting installation plan'
[ -n "$staging" ] && printf ' (staging beneath %s)' "$staging"
printf ':\n'
mode=plan
steps
if [ "$dry_run" -eq 1 ]; then
  printf 'Dry run: nothing was changed.\n'
  exit 0
fi
if [ "$assume_yes" -ne 1 ]; then
  if [ -t 0 ]; then
    printf 'Apply these changes? [y/N] '
    read -r answer
    case "$answer" in
      y|Y|yes|YES) ;;
      *) printf 'Aborted: nothing was changed.\n'; exit 1 ;;
    esac
  else
    fail "no terminal for confirmation; pass --yes to apply or --dry-run to review"
  fi
fi
printf 'Applying:\n'
restarted=''
enabled=''
sshd_problem=''
trap roll_back EXIT HUP INT TERM
mode=apply
steps
trap - EXIT HUP INT TERM
each_file forget_old_file
rm -f "$sshd_dropin$old"
[ -z "$sshd_problem" ] || fail "everything is installed, but no device can connect yet: $sshd_problem"
printf 'Installation complete.\n'
if [ -z "$staging" ]; then
  printf 'Pair a device: sudo ckgit-admin authorized-key --client-id ID --public-key KEY.pub --install\n'
  printf 'Automatic deployment is installed but disabled. Enable it only for a project\n'
  printf 'whose pushers you would already trust with root on this machine:\n'
  printf '  sudo systemctl enable --now ck-git-hosting-deploy.timer\n'
fi
