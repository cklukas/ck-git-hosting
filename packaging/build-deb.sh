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
# scripts in packaging/debian.
#
# The shared libraries each package needs, with the versions its programs were
# linked against, are read from the programs by dpkg-shlibdeps.  A package
# therefore installs on the distribution it was built on and on newer ones:
# releases are built on the oldest supported one, Debian 12.
#
# ckdocs is standalone like ckgit -- not part of the server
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
                   ~YYYYMMDD.HHMM.<commit> build stamp, so every rebuild upgrades
                   an earlier one and the release of that version upgrades them all
  --arch ARCH      Debian architecture; defaults to dpkg --print-architecture
  --stage-only     write the four package roots beneath DIR only, without the
                   shared library dependencies where dpkg-shlibdeps is missing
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
  command -v dpkg-shlibdeps >/dev/null 2>&1 ||
    fail "dpkg-shlibdeps is required unless --stage-only is given (apt install dpkg-dev)"
fi
# A package is only as good as the architecture it names: dpkg installs it on
# the strength of this field alone.
if [ "$stage_only" -eq 0 ]; then
  case "$(od -An -tx1 -j18 -N2 "$build_dir/bin/ckgit" | tr -d ' ')" in
    3e00) built_for=amd64 ;;
    b700) built_for=arm64 ;;
    2800) built_for=armhf ;;
    f300) built_for=riscv64 ;;
    *) built_for=$arch ;;  # an architecture this script knows nothing about
  esac
  [ "$built_for" = "$arch" ] || fail "the programs in $build_dir are built for $built_for, not for $arch"
fi
maintainer=${CKGIT_MAINTAINER:-'C. Klukas <christian.klukas@gmail.com>'}

# Directories created on the way must not take over a private umask.
umask 022
mkdir -p "$output"
server_root="$output/ck-git-hosting"
client_root="$output/ckgit"
docs_root="$output/ckdocs"
runner_root="$output/ck-git-runner"
rm -rf "$server_root" "$client_root" "$docs_root" "$runner_root"

# The packages of the shared libraries the given programs need, as one line for
# a control field.  dpkg-shlibdeps insists on a source package's debian/control.
shared_libraries() {  # shared_libraries PROGRAM...
  command -v dpkg-shlibdeps >/dev/null 2>&1 || return 0
  shlibs_dir=$(mktemp -d "$output/.shlibs.XXXXXX")
  mkdir "$shlibs_dir/debian"
  printf 'Source: ck-git-hosting\n\nPackage: ck-git-hosting\nArchitecture: any\n' >"$shlibs_dir/debian/control"
  if ! (cd "$shlibs_dir" && DEB_HOST_ARCH="$arch" dpkg-shlibdeps -O "$@") >"$shlibs_dir/out" 2>"$shlibs_dir/err"; then
    # Programs of another system or architecture can be staged, not packaged.
    if [ "$stage_only" -eq 0 ]; then
      cat "$shlibs_dir/err" >&2
      rm -rf "$shlibs_dir"
      fail "cannot determine the shared libraries of $*"
    fi
  fi
  sed -n 's/^shlibs:Depends=//p' "$shlibs_dir/out"
  rm -rf "$shlibs_dir"
}

# The libraries go into Pre-Depends.  With Depends, `dpkg -i` on a system that
# is too old would first replace the working programs with ones that cannot
# start and complain afterwards; this way it refuses and leaves them alone.
library_field() {  # library_field PROGRAM...
  libraries=$(shared_libraries "$@") || exit 1
  if [ -n "$libraries" ]; then
    printf 'Pre-Depends: %s\n' "$libraries"
  elif [ "$stage_only" -eq 0 ]; then
    fail "no shared library found for $*"
  fi
}

# Removes the empty line an empty field would leave: it would end the control
# paragraph.
write_control() {  # write_control PACKAGE_ROOT <control
  sed '/^$/d' >"$1/DEBIAN/control"
  chmod 0644 "$1/DEBIAN/control"
}

install_maintainer_scripts() {  # install_maintainer_scripts PACKAGE_ROOT PACKAGE
  for script in postinst prerm postrm; do
    install -m 0755 "$script_dir/debian/$2.$script" "$1/DEBIAN/$script"
  done
}

write_copyright() {  # write_copyright PACKAGE_ROOT PACKAGE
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
mv "$server_root"/etc/systemd/system/* "$server_root/usr/lib/systemd/system/"
rmdir "$server_root/etc/systemd/system" "$server_root/etc/systemd"
write_copyright "$server_root" ck-git-hosting
install -d -m 0755 "$server_root/DEBIAN"
# Every program install.sh put there; the deploy script is the one that is not
# compiled.
set -- "$server_root"/usr/lib/ck-git-hosting/hooks/post-receive
for program in "$server_root"/usr/bin/*; do
  [ "${program##*/}" = ck-git-hosting-deploy ] || set -- "$@" "$program"
done
libraries=$(library_field "$@")
write_control "$server_root" <<CONTROL
Package: ck-git-hosting
Version: $version
Section: vcs
Priority: optional
Architecture: $arch
Maintainer: $maintainer
$libraries
Depends: git, openssh-server, systemd, curl, passwd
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
printf '%s\n' /etc/ck-git-hosting/server.ini /etc/ck-git-hosting/deploy.d/ck-git-hosting.conf.example \
  /etc/ssh/sshd_config.d/ck-git-hosting.conf >"$server_root/DEBIAN/conffiles"
chmod 0644 "$server_root/DEBIAN/conffiles"
install_maintainer_scripts "$server_root" ck-git-hosting

# ---- client package -------------------------------------------------------
install -d -m 0755 "$client_root/usr/bin"
install -m 0755 "$build_dir/bin/ckgit" "$client_root/usr/bin/ckgit"
write_copyright "$client_root" ckgit
install -d -m 0755 "$client_root/DEBIAN"
libraries=$(library_field "$client_root/usr/bin/ckgit")
write_control "$client_root" <<CONTROL
Package: ckgit
Version: $version
Section: vcs
Priority: optional
Architecture: $arch
Maintainer: $maintainer
$libraries
Depends: git, openssh-client
Description: client for a private ck-git-hosting Git server
 ckgit discovers local Git working trees without modifying them, compares
 refs against the paired server, publishes and clones projects, registers
 checkouts, and performs a safe non-force sync of committed branches and
 tags over the restricted SSH command.
CONTROL

# ---- ckdocs package --------------------------------------------------------
install -d -m 0755 "$docs_root/usr/bin"
install -m 0755 "$build_dir/bin/ckdocs" "$docs_root/usr/bin/ckdocs"
write_copyright "$docs_root" ckdocs
install -d -m 0755 "$docs_root/DEBIAN"
libraries=$(library_field "$docs_root/usr/bin/ckdocs")
write_control "$docs_root" <<CONTROL
Package: ckdocs
Version: $version
Section: doc
Priority: optional
Architecture: $arch
Maintainer: $maintainer
$libraries
Description: documentation-site generator for Markdown
 ckdocs turns a repository's README and docs/ tree into a self-contained
 static documentation site: tabs, a sidebar, section outlines, previous/next
 navigation, relative links that work from file:// or under any URL prefix,
 and a pull model for referenced images and files. It has no dependencies
 beyond the standard C++ library and no JavaScript in its own output.
CONTROL

# ---- remote runner package ------------------------------------------------
install -d -m 0755 "$runner_root/usr/lib/ck-git-runner" "$runner_root/usr/bin" "$runner_root/usr/lib/systemd/system"
install -m 0755 "$build_dir/bin/ck-ci-runnerd" "$runner_root/usr/lib/ck-git-runner/ck-ci-runnerd"
ln -s ../lib/ck-git-runner/ck-ci-runnerd "$runner_root/usr/bin/ck-git-runner"
install -m 0644 "$script_dir/systemd/ck-git-runner.service" "$runner_root/usr/lib/systemd/system/ck-git-runner.service"
write_copyright "$runner_root" ck-git-runner
install -d -m 0755 "$runner_root/DEBIAN"
libraries=$(library_field "$runner_root/usr/lib/ck-git-runner/ck-ci-runnerd")
write_control "$runner_root" <<CONTROL
Package: ck-git-runner
Version: $version
Section: vcs
Priority: optional
Architecture: $arch
Maintainer: $maintainer
$libraries
Depends: git, openssh-client, tar, systemd, passwd
Description: remote CI runner for a ck-git-hosting server
 ck-git-runner runs CI jobs for a main ck-git-hosting server it reaches over
 SSH with its own restricted runner key, so several machines share the
 server's CI load: it claims queued jobs, checks out the source as shallow Git
 clones, runs each step in the same unprivileged namespace sandbox, relays
 progress and logs live, uploads its results, and keeps nothing between jobs.
CONTROL
install_maintainer_scripts "$runner_root" ck-git-runner

if [ "$stage_only" -eq 1 ]; then
  printf 'Staged package roots: %s %s %s %s\n' "$server_root" "$client_root" "$docs_root" "$runner_root"
  exit 0
fi

write_md5sums() {
  (cd "$1" && find . -type f ! -path './DEBIAN/*' -printf '%P\0' | LC_ALL=C sort -z | xargs -0 md5sum >DEBIAN/md5sums)
  chmod 0644 "$1/DEBIAN/md5sums"
}
write_md5sums "$server_root"
write_md5sums "$client_root"
write_md5sums "$docs_root"
write_md5sums "$runner_root"
# Written beside its final name, so a build that fails halfway leaves no
# package that looks finished.
build_package() {  # build_package PACKAGE_ROOT PACKAGE
  package_file="$output/$2_${version}_${arch}.deb"
  dpkg-deb --root-owner-group --build "$1" "$package_file.new" >/dev/null
  mv "$package_file.new" "$package_file"
}
build_package "$server_root" ck-git-hosting
build_package "$client_root" ckgit
build_package "$docs_root" ckdocs
build_package "$runner_root" ck-git-runner
rm -rf "$server_root" "$client_root" "$docs_root" "$runner_root"
printf 'Built %s, %s, %s, and %s\n' "$output/ck-git-hosting_${version}_${arch}.deb" "$output/ckgit_${version}_${arch}.deb" \
  "$output/ckdocs_${version}_${arch}.deb" "$output/ck-git-runner_${version}_${arch}.deb"
