---
description: Which packages are built where, installing on Linux, macOS and Windows, and cutting a release.
---
# Packages, continuous integration, and releases

## What is built where

| Artifact | Built by | Target |
|---|---|---|
| `ck-git-hosting_V_arm64.deb`, `ck-git-hosting_V_amd64.deb` | `packaging/build-deb.sh` in a Debian 12 container | servers with Debian 12, Ubuntu 24.04, or newer, including Raspberry Pi 4/5 on arm64 |
| `ckgit_V_arm64.deb`, `ckgit_V_amd64.deb` | same | clients with the same systems |
| `ckdocs_V_arm64.deb`, `ckdocs_V_amd64.deb` | same | the documentation-site generator, standalone (no file overlap with the other two, so it installs anywhere independently) |
| `ck-git-runner_V_arm64.deb`, `ck-git-runner_V_amd64.deb` | same | a [remote CI runner](ci-remote-runners.md) for another machine (its own binary path, account and unit; no file overlap with the server package) |
| `ck-git-hosting-V-linux-{arm64,amd64}.tar.gz` | `packaging/build-tarball.sh` | other systemd distributions with glibc 2.36 and GCC 12's libstdc++ or newer; carries `bin/ckdocs` too |
| `ckgit-V-macos-{arm64,x86-64}.tar.gz` | same, `--client-only` | macOS clients; carries `bin/ckdocs` too |
| `ckgit-V-windows-x64.zip` | CMake/CPack in the Windows workflow | portable Windows 11 x64 client, ckdocs and remote CI runner |
| `ckgit-V-windows-x64-setup.exe` | `packaging/windows/ckgit.iss` with Inno Setup 6 | Windows client plus ckdocs; current-user or all-users installation |
| `ckdocs-V-windows-x64-setup.exe` | `packaging/windows/ckdocs.iss` with Inno Setup 6 | standalone Windows documentation tool |
| `ck-git-runner-V-windows-x64-setup.exe` | `packaging/windows/ck-git-runner.iss` with Inno Setup 6 | Windows remote CI runner; current-user or all-users installation |
| `ck-git-hosting-V-source.tar.gz` | `git archive` | Homebrew formula source |
| `SHA256SUMS` | release job | verification |
| `packages` (a `.tar` bundling the arm64/amd64 `.deb`s, a source tarball, and `build-version`) | this project's own self-hosted CI (`.ckgit/ci.yml`), stored as a release asset on the server | `ck-git-hosting-deploy` (the server package) and `ckgit release download` / `packaging/update-cli.sh` (the source tarball) |
| `windows-installers` (a `.tar` containing the three installers, portable ZIP and build manifests) | the Windows job in this project's own self-hosted CI | downloadable workflow artifact; combined with Linux artifacts for successful tag releases |
| this repository's documentation site (`ckdocs.yml`, README.md, `docs/`) | `ckdocs build` in both CI channels: `.ckgit/ci.yml`'s `docs` step (self-hosted) and `.github/workflows/pages.yml` (GitHub) | ck-git Pages on the server (the dashboard's **Docs** button) and <https://cklukas.github.io/ck-git-hosting/> |

The version comes from the `VERSION` file. A release is created by pushing a
tag `vMAJOR.MINOR.PATCH` that matches it; the workflow refuses a mismatch.
Pushing the same tag to both the GitHub `origin` remote and this project's
own hosted `ckgit` remote produces the two channels side by side -- see
[Releases](releases.md#releases) and the
[self-hosted release and deploy guide](05-releases-and-deploy.md).

## Continuous integration

The reusable Windows workflow builds native binaries, checks the client and
documentation tools, and tests installer installation, reinstallation and
uninstallation in both scopes. It uploads the portable ZIP and installer
files; the release workflow includes them in the shared release and checksums.
The all-users ckdocs lifecycle test also upgrades while an installed preview
is serving. It verifies a clean process exit, removal of the temporary preview
site and preservation of user data. Closing the Windows console now gives
the preview loop time to perform that cleanup.
For manual current-user upgrade qualification, run the preview and installer
from an ordinary non-elevated shell. `runas /trustlevel:0x20000` adds SAFER
restrictions and is not equivalent: on the Windows test machine it prevented
Restart Manager from querying processes, while the ordinary limited UAC token
completed the running-preview upgrade and cleanup successfully.
Windows installers are unsigned. Git for Windows and OpenSSH are external
client prerequisites; see [client setup](../guides/client-setup.md).

`.github/workflows/ci.yml` runs on every push, and on pull requests from other
repositories:

- Linux amd64 and arm64 with GCC and Clang, and macOS on Intel: strict
  `-Werror` build plus every test (`make all check`).
- The unit tests with AddressSanitizer and UBSan (`make test-asan`), and half a
  minute of searching with each [fuzz target](../reference/build-and-test.md#memory-checks-and-fuzzing).
  An input that makes one fail is kept as the `failing-fuzz-inputs` artifact.
- Debian 12 container on both architectures: every test, then all four packages,
  `lintian` for information, and installation, update, failed update and removal
  with `packaging/install.sh`.
- The packages from that job on Debian 12, Debian 13 and Ubuntu 24.04:
  `tests/packages/package_cycle.sh` installs them with `apt`, follows the
  [quickstart](../guides/quickstart.md) command by command against a real sshd,
  updates, removes and purges them, and checks what must survive each step.

A push that changes only documentation runs only the tests that read it. A new
push replaces the run of an older one on the same branch; on `master` a run that
has started is finished.

macOS on Apple silicon has a workflow of its own, `macos-arm64.yml`. GitHub can
be out of these machines for hours and then cancels the job, and the CI run
neither waits for it nor fails with it.

The Debian jobs upload `debian-amd64` and `debian-arm64` artifacts containing the
exact tested `.deb` files, `SHA256SUMS` and `BUILD-INFO` with the source commit
and architecture. The Windows job uploads `windows-x64`. These branch/PR
artifacts let an operator qualify matching server and Windows packages before
creating a release tag; uploading them does not deploy a server or publish a
release.

Debian CI pins the binaries' runtime version and the package version to the
tested GitHub commit. Verify the downloaded checksums and `BUILD-INFO` before
installing; a successful upload alone does not establish that every expected
file arrived.

Every action is fixed by its commit, and `tests/integration/workflows.sh` (part
of `make check`) refuses a workflow with an action that is not, a job without a
time limit, or more rights than a job needs.

Every job passes `BUILD_ROOT=$RUNNER_TEMP`, overriding the Makefile's own
portable default (`TMPDIR`, or `/tmp`; a checkout's own `local.mk` can pin a
different one — see `local.mk.example`), and the Makefile only accepts build
directories beneath the selected root either way. The arm64 jobs use the
`ubuntu-24.04-arm` runner label and the Intel macOS job uses `macos-15-intel`;
both are hosted labels that GitHub may rename in future, in which case only
those labels change.

## Debian and Raspberry Pi

```sh
sudo apt install ./ck-git-hosting_<version>_<arch>.deb
sudo ckgit-admin authorized-key --client-id mac-studio --public-key mac-studio.pub --install
```

The packages name the C and C++ libraries they were built against and are built
on Debian 12, the oldest supported system, so they install there and on
everything newer. On an older system `apt` and `dpkg` refuse them before
touching an installed version.

The package installs the same tree as `packaging/install.sh`, with two
package-specific choices: the units live in `/usr/lib/systemd/system`, and
`authorized_keys` is created by the maintainer script rather than shipped, so
neither an upgrade nor a purge touches device keys by accident.
`server.ini`, the sshd drop-in, and the example in `deploy.d` are conffiles.
Installing a newer package updates the server and restarts its services; one you
disabled stays disabled. `apt remove` keeps configuration, state, repositories,
and the account; `apt purge` removes configuration and state and still keeps
every bare repository and the account, printing what was left behind. The
`runner.ini` of a `ck-git-runner` package on the same machine stays.

The maintainer scripts skip `systemctl` when systemd is not running and skip
the sshd reload when `sshd` is absent, which is how the container test runs.
If `sshd -t` rejects the drop-in, it is renamed to `.disabled` and sshd is not
reloaded; if sshd rejects its configuration without the drop-in too, nothing is
renamed and the package says so.

Build packages locally on a Debian host:

```text
make BUILD_ROOT=/tmp/ck BUILD_DIR=/tmp/ck/build all check
sh packaging/build-deb.sh --build-dir /tmp/ck/build --output /tmp/ck/dist
```

`dpkg-shlibdeps` (package `dpkg-dev`) reads the library versions from the built
programs, so a package built on your system installs on that release and newer
ones.

`--stage-only` writes the four package roots (`ck-git-hosting`, `ckgit`,
`ck-git-runner`, and `ckdocs`) without `dpkg-deb`, which the test suite uses on
a workstation. `CKGIT_MAINTAINER` overrides the `Maintainer` field.

Without `--version`, a local build is stamped `0.1.0~YYYYMMDD.HHMM.<commit>`.
dpkg orders `~` below anything, including the empty string, so this snapshot
sorts *below* the plain release `0.1.0` and above every earlier snapshot of
the same `VERSION` — a real `0.1.0` release is never seen as a downgrade from
an earlier development build, and `apt install ./ck-git-hosting_*.deb` still
always upgrades from one snapshot to the next. A rebuilt package with an
unchanged version is "already installed" to apt and needs `dpkg -i` or
`apt reinstall`. Both the GitHub release workflow and this project's own
self-hosted CI (`.ckgit/ci.yml`) pass the tag version explicitly for a tag
matching `VERSION`, so a release published either way carries the identical
clean version, for example `0.1.0`. Installing a snapshot of an
already-released `VERSION` over that release (for example testing a further
change to `master` before bumping `VERSION` again) needs `apt
--allow-downgrades` or `dpkg -i`, which only warns; this is deliberate — bump
`VERSION` on `master` right after tagging a release, and a plain `apt
upgrade` keeps working during the normal cycle.

## Other Linux distributions

Unpack the Linux tarball and run the installer from inside it; the unpacked
directory is a valid `--build-dir`:

```text
tar -xzf ck-git-hosting-0.1.0-linux-arm64.tar.gz
cd ck-git-hosting-0.1.0-linux-arm64
sudo sh packaging/install.sh --build-dir . --dry-run
sudo sh packaging/install.sh --build-dir . --yes
```

The archive is built against Debian 12's glibc. Older distributions build
from source with Make, a C++20 compiler, and CMake 3.24+ (for the bundled
`libarchive` build and the pinned `ckplots` library; a release's source
archive carries both, a Git checkout fetches `ckplots`, see
[Build from source](../reference/build-and-test.md)):

```text
make BUILD_ROOT=/tmp/ck BUILD_DIR=/tmp/ck/build all check
```

## macOS client with Homebrew

This repository is also a Homebrew tap: `Formula/ckgit.rb` builds the client
from the released source archive with a verified checksum.

```text
brew tap cklukas/ck-git-hosting https://github.com/cklukas/ck-git-hosting
brew install ckgit
brew install --HEAD ckgit
```

After every release the workflow rewrites the formula's `url`, `sha256`,
`homepage`, and `head` for that release and commits the change to the default
branch, so `brew upgrade ckgit` follows releases automatically. Use `--HEAD` if
you want to build directly from the tip of `master`.

Without Homebrew, unpack `ckgit-V-macos-arm64.tar.gz` or the `x86-64`
archive and copy `bin/ckgit` to a directory on `PATH`.

## Cutting a release

1. Update `VERSION` and land the change on the default branch with CI green.
2. Tag and push: `git tag v0.1.0 && git push origin v0.1.0`.
3. The release workflow builds and tests every artifact, publishes the
   release with `SHA256SUMS`, and updates the Homebrew formula.

The release is a draft, which only you can see, until every file is there and
its bytes on GitHub are those that were built. When a job fails, **Re-run failed
jobs** continues where it stopped. Every job can be repeated, also for a release
that is already published: a file that is there is never replaced, even if a
second build came out different, and `SHA256SUMS` and the checksum in the
Homebrew formula are always computed from the published files. A tag that was
moved to another commit is refused; give the changed version a new number.

The release does not wait for the macOS Apple silicon client. Once the release
is published, the workflow starts `release-macos-arm64.yml`, which builds the
tarball and adds it and its line in `SHA256SUMS`. If GitHub has no machine for
so long that it cancels the job, the daily run of that workflow tries again for
the latest release until the file is there; **Run workflow** with a tag does it
for any release at once. Homebrew builds from the source archive and does not
need it.

Release notes are generated from a fixed template; edit the release on GitHub
afterwards for anything version-specific.
