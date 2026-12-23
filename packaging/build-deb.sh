#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Builds four Debian packages from a finished build directory:
#   ck-git-hosting_VERSION_ARCH.deb  server daemon, dispatcher, admin tool, hook,
#                                    systemd unit, sshd drop-in, server.ini
#   ckgit_VERSION_ARCH.deb           the client
#   ckdocs_VERSION_ARCH.deb          the documentation-site generator
#   ck-git-runner_VERSION_ARCH.deb   a remote CI runner for another machine
#                                    (its own runner binary path, account and
#                                    unit, so it never makes that machine a
#                                    second server, and installs beside the
#                                    server package without file conflicts)
# The server tree is produced by packaging/install.sh in staging mode so a
# package and a script installation lay out identical files.  Account
# creation, ownership, systemd, and sshd handling live in the maintainer
# scripts.  ckdocs is standalone like ckgit -- not part of the server
# package's own file list -- so it installs on a developer's machine or the
# server without any dpkg file-ownership conflict between the two packages;
# the sandboxed CI runner's own docs step compiles its own copy per run and
# never depends on this one being installed anywhere.  --stage-only prepares
# every package root without dpkg-deb, which lets the layout be tested on a
# workstation.

set -eu

usage() {
  cat <<'USAGE'
Usage: build-deb.sh --build-dir DIR --output DIR [--version V] [--arch ARCH] [--stage-only]

  --build-dir DIR  build directory containing bin/ and hooks/ (make all)
  --output DIR     where the .deb files (or staged roots) are written
  --version V      package version; defaults to the VERSION file plus a
                   +YYYYMMDD.HHMM.<commit> build stamp so every rebuild upgrades
  --arch ARCH      Debian architecture; defaults to dpkg --print-architecture
  --stage-only     write DIR/ck-git-hosting and DIR/ckgit package roots only
Environment: CKGIT_MAINTAINER overrides the Maintainer field.
USAGE
}

build_dir=''
output=''
version=''
arch=''
stage_only=0
while [ $# -gt 0 ]; do
  case "$1" in
    --build-dir) [ $# -ge 2 ] || { usage >&2; exit 2; }; build_dir=$2; shift 2 ;;
    --output) [ $# -ge 2 ] || { usage >&2; exit 2; }; output=$2; shift 2 ;;
    --version) [ $# -ge 2 ] || { usage >&2; exit 2; }; version=$2; shift 2 ;;
    --arch) [ $# -ge 2 ] || { usage >&2; exit 2; }; arch=$2; shift 2 ;;
    --stage-only) stage_only=1; shift ;;
    --help|-h) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
done

fail() {
  printf 'build-deb.sh: %s\n' "$1" >&2
  exit 1
}

[ -n "$build_dir" ] && [ -n "$output" ] || { usage >&2; exit 2; }
case "$output" in
  /*) ;;
  *) fail "--output must be an absolute path" ;;
esac
script_dir=$(cd "$(dirname "$0")" && pwd)
source_root=$(cd "$script_dir/.." && pwd)
if [ -z "$version" ]; then
  [ -f "$source_root/VERSION" ] || fail "missing VERSION file"
  version=$(tr -d '[:space:]' <"$source_root/VERSION")
  # A development build must still sort above any earlier development build
  # (otherwise dpkg treats a rebuilt package with unchanged sources as
  # already installed), but *below* the plain release of the same VERSION:
  # dpkg's version ordering treats '~' as sorting before anything, including
  # the empty string, so "0.1.0~20260917.1200.abc123" < "0.1.0" (WP6/D7). A
  # snapshot only outranks a release once VERSION itself is bumped past it,
  # which is the discipline this is meant to enforce: bump VERSION right
  # after tagging, not before. Releases pass --version with the clean tag.
  stamp=$(date -u +%Y%m%d.%H%M)
  commit=$(git -C "$source_root" rev-parse --short HEAD 2>/dev/null || echo nogit)
  version="$version~$stamp.$commit"
fi
case "$version" in
  [0-9]*.[0-9]*.[0-9]*) ;;
  *) fail "version must look like MAJOR.MINOR.PATCH: $version" ;;
esac
case "$version" in
  *[!A-Za-z0-9.+~]*) fail "version may contain only letters, digits, '.', '+', and '~': $version" ;;
esac
if [ -z "$arch" ]; then
  command -v dpkg >/dev/null 2>&1 || fail "--arch is required when dpkg is unavailable"
  arch=$(dpkg --print-architecture)
fi
if [ "$stage_only" -eq 0 ]; then
  command -v dpkg-deb >/dev/null 2>&1 || fail "dpkg-deb is required unless --stage-only is given"
fi
maintainer=${CKGIT_MAINTAINER:-'C. Klukas <christian.klukas@gmail.com>'}

mkdir -p "$output"
server_root="$output/ck-git-hosting"
client_root="$output/ckgit"
docs_root="$output/ckdocs"
runner_root="$output/ck-git-runner"
rm -rf "$server_root" "$client_root" "$docs_root" "$runner_root"

write_copyright() {  # write_copyright PACKAGE
  install -d -m 0755 "$1/usr/share/doc/$2"
  cat >"$1/usr/share/doc/$2/copyright" <<'COPYRIGHT'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: ck-git-hosting

Files: *
Copyright: 2026 C. Klukas
License: MIT
 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights
 to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:
 .
 The above copyright notice and this permission notice shall be included in
 all copies or substantial portions of the Software.
 .
 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 THE SOFTWARE.
COPYRIGHT
  chmod 0644 "$1/usr/share/doc/$2/copyright"
  install -d -m 0755 "$1/usr/share/doc/$2/libarchive"
  install -m 0644 "$script_dir/../third_party/libarchive/COPYING" "$script_dir/../third_party/libarchive/SOURCE-NOTICES.txt" "$1/usr/share/doc/$2/libarchive/"
}

# ---- server package -------------------------------------------------------
sh "$script_dir/install.sh" --build-dir "$build_dir" --staging "$server_root" --yes >/dev/null
# dpkg owns these differently from a script installation:
#  - authorized_keys is created by postinst, never shipped, so purge and
#    upgrade cannot touch device keys by accident;
#  - the units belong in the packaged systemd directory, not /etc.
rm -f "$server_root/etc/ck-git-hosting/authorized_keys"
install -d -m 0755 "$server_root/usr/lib/systemd/system"
mv "$server_root/etc/systemd/system/ck-git-hosting.service" "$server_root/usr/lib/systemd/system/ck-git-hosting.service"
mv "$server_root/etc/systemd/system/ck-ci-runner.service" "$server_root/usr/lib/systemd/system/ck-ci-runner.service"
mv "$server_root/etc/systemd/system/ck-pages.service" "$server_root/usr/lib/systemd/system/ck-pages.service"
mv "$server_root/etc/systemd/system/ck-outbox.service" "$server_root/usr/lib/systemd/system/ck-outbox.service"
mv "$server_root/etc/systemd/system/ck-git-hosting-deploy.service" "$server_root/usr/lib/systemd/system/ck-git-hosting-deploy.service"
mv "$server_root/etc/systemd/system/ck-git-hosting-deploy.timer" "$server_root/usr/lib/systemd/system/ck-git-hosting-deploy.timer"
rmdir "$server_root/etc/systemd/system" "$server_root/etc/systemd"
write_copyright "$server_root" ck-git-hosting
install -d -m 0755 "$server_root/DEBIAN"
cat >"$server_root/DEBIAN/control" <<CONTROL
Package: ck-git-hosting
Version: $version
Section: vcs
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Depends: git, openssh-server, systemd, curl
Recommends: ckgit, ckdocs
Description: private LAN Git control plane over OpenSSH
 ck-git-hosting keeps Git transport in Git and OpenSSH and adds a small,
 dependency-free control plane: a hardened daemon with a same-user control
 socket and loopback dashboard, a restricted SSH dispatcher used as a forced
 command for each device key, a compiled shared receive hook, and an
 administrative tool for project creation and device pairing.  An opt-in,
 sandboxed CI runner executes each project's .ckgit/ci.yml workflow on push
 and shows the results read-only in the dashboard. ck-git-hosting-deploy
 installs a release's server package by hand, with a health check and
 automatic rollback.
CONTROL
printf '%s\n' /etc/ck-git-hosting/server.ini /etc/ssh/sshd_config.d/ck-git-hosting.conf >"$server_root/DEBIAN/conffiles"
cat >"$server_root/DEBIAN/postinst" <<'POSTINST'
#!/bin/sh
set -e
case "$1" in
  configure)
    if ! getent passwd ckgit >/dev/null 2>&1; then
      useradd --system --user-group --home-dir /var/lib/ck-git-hosting --no-create-home \
        --shell /bin/sh --comment 'ck-git-hosting service' ckgit
    fi
    chown ckgit:ckgit /srv/ck-git-hosting/repos /var/lib/ck-git-hosting /var/lib/ck-git-hosting/state /var/lib/ck-git-hosting/ci-build /var/lib/ck-git-hosting/ci-cache /var/lib/ck-git-hosting/pages
    chmod 0750 /srv/ck-git-hosting/repos /var/lib/ck-git-hosting
    chmod 0700 /var/lib/ck-git-hosting/state /var/lib/ck-git-hosting/ci-build /var/lib/ck-git-hosting/ci-cache /var/lib/ck-git-hosting/pages
    # Each daemon records its running version here at startup. Pre-create it so
    # ck-pagesd, whose sandbox grants write to only this one directory, can too.
    install -d -m 0700 -o ckgit -g ckgit /var/lib/ck-git-hosting/state/runtime
    # What ck-outboxd may write: its queues, the records of the mirrors and the
    # event log. secrets holds the credentials it uses, below the state root
    # because that is what CI builds cannot see.
    install -d -m 0700 -o ckgit -g ckgit /var/lib/ck-git-hosting/state/outbox /var/lib/ck-git-hosting/state/secrets
    install -d -m 0700 -o ckgit -g ckgit /var/lib/ck-git-hosting/state/projects /var/lib/ck-git-hosting/state/events
    chown root:ckgit /etc/ck-git-hosting/server.ini
    chmod 0640 /etc/ck-git-hosting/server.ini
    if [ ! -e /etc/ck-git-hosting/authorized_keys ]; then
      : >/etc/ck-git-hosting/authorized_keys
      chown root:root /etc/ck-git-hosting/authorized_keys
      chmod 0644 /etc/ck-git-hosting/authorized_keys
    fi
    if [ -d /run/systemd/system ]; then
      systemctl daemon-reload || true
      for unit in ck-git-hosting.service ck-ci-runner.service ck-pages.service ck-outbox.service; do
        systemctl enable "$unit" >/dev/null 2>&1 || true
        if systemctl is-active --quiet "$unit"; then
          systemctl restart "$unit" || true
        else
          systemctl start "$unit" || true
        fi
      done
    fi
    if command -v sshd >/dev/null 2>&1 && [ -e /etc/ssh/sshd_config.d/ck-git-hosting.conf ]; then
      if sshd -t; then
        if [ -d /run/systemd/system ]; then
          systemctl reload ssh.service >/dev/null 2>&1 || systemctl reload sshd.service >/dev/null 2>&1 || true
        fi
      else
        mv /etc/ssh/sshd_config.d/ck-git-hosting.conf /etc/ssh/sshd_config.d/ck-git-hosting.conf.disabled
        echo "ck-git-hosting: sshd rejected the drop-in; it was renamed to .disabled and sshd was not reloaded" >&2
      fi
    fi
    echo "ck-git-hosting: pair a device with: ckgit-admin authorized-key --client-id ID --public-key KEY.pub >> /etc/ck-git-hosting/authorized_keys"
    echo "ck-git-hosting: automatic deployment is installed but disabled; enable it only for a project"
    echo "ck-git-hosting: whose pushers you would already trust with root: systemctl enable --now ck-git-hosting-deploy.timer"
    ;;
esac
exit 0
POSTINST
cat >"$server_root/DEBIAN/prerm" <<'PRERM'
#!/bin/sh
set -e
case "$1" in
  remove|deconfigure)
    if [ -d /run/systemd/system ]; then
      # The timer carries [Install]/WantedBy=; the oneshot service it runs is
      # never enabled directly, so disabling it here would be a no-op that
      # only masks a real failure from set -e -- disable-then-remove the
      # timer alone, whether or not an administrator ever enabled it.
      systemctl disable --now ck-git-hosting-deploy.timer >/dev/null 2>&1 || true
      systemctl disable --now ck-outbox.service >/dev/null 2>&1 || true
      systemctl disable --now ck-pages.service >/dev/null 2>&1 || true
      systemctl disable --now ck-ci-runner.service >/dev/null 2>&1 || true
      systemctl disable --now ck-git-hosting.service >/dev/null 2>&1 || true
    fi
    ;;
esac
exit 0
PRERM
cat >"$server_root/DEBIAN/postrm" <<'POSTRM'
#!/bin/sh
set -e
case "$1" in
  remove)
    if [ -d /run/systemd/system ]; then
      systemctl daemon-reload || true
    fi
    ;;
  purge)
    rm -rf /etc/ck-git-hosting /var/lib/ck-git-hosting
    rm -f /etc/ssh/sshd_config.d/ck-git-hosting.conf.disabled
    if [ -d /run/systemd/system ]; then
      systemctl daemon-reload || true
      if command -v sshd >/dev/null 2>&1 && sshd -t 2>/dev/null; then
        systemctl reload ssh.service >/dev/null 2>&1 || systemctl reload sshd.service >/dev/null 2>&1 || true
      fi
    fi
    echo "ck-git-hosting: bare repositories in /srv/ck-git-hosting/repos and the ckgit account were kept; remove them manually if wanted" >&2
    ;;
esac
exit 0
POSTRM
chmod 0755 "$server_root/DEBIAN/postinst" "$server_root/DEBIAN/prerm" "$server_root/DEBIAN/postrm"
chmod 0644 "$server_root/DEBIAN/control" "$server_root/DEBIAN/conffiles"

# ---- client package -------------------------------------------------------
install -d -m 0755 "$client_root/usr/bin"
install -m 0755 "$build_dir/bin/ckgit" "$client_root/usr/bin/ckgit"
write_copyright "$client_root" ckgit
install -d -m 0755 "$client_root/DEBIAN"
cat >"$client_root/DEBIAN/control" <<CONTROL
Package: ckgit
Version: $version
Section: vcs
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Depends: git, openssh-client
Description: client for a private ck-git-hosting Git server
 ckgit discovers local Git working trees without modifying them, compares
 refs against the paired server, publishes and clones projects, registers
 checkouts, and performs a safe non-force sync of committed branches and
 tags over the restricted SSH command.
CONTROL
chmod 0644 "$client_root/DEBIAN/control"

# ---- ckdocs package --------------------------------------------------------
install -d -m 0755 "$docs_root/usr/bin"
install -m 0755 "$build_dir/bin/ckdocs" "$docs_root/usr/bin/ckdocs"
write_copyright "$docs_root" ckdocs
install -d -m 0755 "$docs_root/DEBIAN"
cat >"$docs_root/DEBIAN/control" <<CONTROL
Package: ckdocs
Version: $version
Section: doc
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Description: documentation-site generator for Markdown
 ckdocs turns a repository's README and docs/ tree into a self-contained
 static documentation site: tabs, a sidebar, section outlines, previous/next
 navigation, relative links that work from file:// or under any URL prefix,
 and a pull model for referenced images and files. It has no dependencies
 beyond a standard C library and no JavaScript in its own output.
CONTROL
chmod 0644 "$docs_root/DEBIAN/control"

# ---- remote runner package ------------------------------------------------
install -d -m 0755 "$runner_root/usr/lib/ck-git-runner" "$runner_root/usr/bin" "$runner_root/usr/lib/systemd/system"
install -m 0755 "$build_dir/bin/ck-ci-runnerd" "$runner_root/usr/lib/ck-git-runner/ck-ci-runnerd"
ln -s ../lib/ck-git-runner/ck-ci-runnerd "$runner_root/usr/bin/ck-git-runner"
install -m 0644 "$script_dir/systemd/ck-git-runner.service" "$runner_root/usr/lib/systemd/system/ck-git-runner.service"
write_copyright "$runner_root" ck-git-runner
install -d -m 0755 "$runner_root/DEBIAN"
cat >"$runner_root/DEBIAN/control" <<CONTROL
Package: ck-git-runner
Version: $version
Section: vcs
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Depends: git, openssh-client, tar, systemd
Description: remote CI runner for a ck-git-hosting server
 ck-git-runner runs CI jobs for a main ck-git-hosting server it reaches over
 SSH with its own restricted runner key, so several machines share the
 server's CI load: it claims queued jobs, checks out the source as shallow Git
 clones, runs each step in the same unprivileged namespace sandbox, relays
 progress and logs live, uploads its results, and keeps nothing between jobs.
CONTROL
cat >"$runner_root/DEBIAN/postinst" <<'POSTINST'
#!/bin/sh
set -e
case "$1" in
  configure)
    if ! getent passwd ckgit-runner >/dev/null 2>&1; then
      useradd --system --user-group --home-dir /var/lib/ck-git-runner --no-create-home \
        --shell /usr/sbin/nologin --comment 'ck-git-hosting remote CI runner' ckgit-runner
    fi
    install -d -m 0700 -o ckgit-runner -g ckgit-runner /var/lib/ck-git-runner /var/lib/ck-git-runner/ci-build
    if [ -d /run/systemd/system ]; then
      systemctl daemon-reload || true
      if [ -e /etc/ck-git-hosting/runner.ini ] && systemctl is-enabled --quiet ck-git-runner.service; then
        systemctl restart ck-git-runner.service || true
      fi
    fi
    if [ ! -e /etc/ck-git-hosting/runner.ini ]; then
      echo "ck-git-runner: register with: ck-git-runner register --server ckgit@MAIN-HOST --name NAME"
    fi
    ;;
esac
exit 0
POSTINST
cat >"$runner_root/DEBIAN/prerm" <<'PRERM'
#!/bin/sh
set -e
case "$1" in
  remove|deconfigure)
    if [ -d /run/systemd/system ]; then
      systemctl disable --now ck-git-runner.service >/dev/null 2>&1 || true
    fi
    ;;
esac
exit 0
PRERM
cat >"$runner_root/DEBIAN/postrm" <<'POSTRM'
#!/bin/sh
set -e
case "$1" in
  remove)
    if [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi
    ;;
  purge)
    rm -rf /var/lib/ck-git-runner
    rm -f /etc/ck-git-hosting/runner.ini
    rmdir /etc/ck-git-hosting 2>/dev/null || true
    if [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi
    echo "ck-git-runner: the ckgit-runner account was kept; remove it manually if wanted" >&2
    ;;
esac
exit 0
POSTRM
chmod 0755 "$runner_root/DEBIAN/postinst" "$runner_root/DEBIAN/prerm" "$runner_root/DEBIAN/postrm"
chmod 0644 "$runner_root/DEBIAN/control"

if [ "$stage_only" -eq 1 ]; then
  printf 'Staged package roots: %s %s %s %s\n' "$server_root" "$client_root" "$docs_root" "$runner_root"
  exit 0
fi

write_md5sums() {
  (cd "$1" && find . -type f ! -path './DEBIAN/*' | sed 's|^\./||' | LC_ALL=C sort | xargs md5sum >DEBIAN/md5sums)
  chmod 0644 "$1/DEBIAN/md5sums"
}
write_md5sums "$server_root"
write_md5sums "$client_root"
write_md5sums "$docs_root"
write_md5sums "$runner_root"
dpkg-deb --root-owner-group --build "$server_root" "$output/ck-git-hosting_${version}_${arch}.deb" >/dev/null
dpkg-deb --root-owner-group --build "$client_root" "$output/ckgit_${version}_${arch}.deb" >/dev/null
dpkg-deb --root-owner-group --build "$docs_root" "$output/ckdocs_${version}_${arch}.deb" >/dev/null
dpkg-deb --root-owner-group --build "$runner_root" "$output/ck-git-runner_${version}_${arch}.deb" >/dev/null
rm -rf "$server_root" "$client_root" "$docs_root" "$runner_root"
printf 'Built %s, %s, %s, and %s\n' "$output/ck-git-hosting_${version}_${arch}.deb" "$output/ckgit_${version}_${arch}.deb" \
  "$output/ckdocs_${version}_${arch}.deb" "$output/ck-git-runner_${version}_${arch}.deb"
