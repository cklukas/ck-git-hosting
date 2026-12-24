---
description: Compile ck-git-hosting from source, run the test suite, and choose where build products go.
---
# Build from source

## Compile and test

The Make build (Linux and macOS) requires a C++20 compiler, a C compiler, GNU
Make, and CMake 3.24 or newer. It builds the bundled `libarchive` source
offline beneath `BUILD_DIR/libarchive`; no system `libarchive` development
package is needed. `CMAKE`, `CC`, and `ARCHIVE_BUILD_JOBS` select that
dependency's CMake command, C compiler, and parallelism (two jobs by default).

ckdocs renders diagrams with [ckplots](https://github.com/cklukas/ckplots) at
the commit pinned in `third_party/ckplots/ckplots.cmake`. A release's source
archive carries those sources in `third_party/ckplots/source`. A Git checkout
uses `CKPLOTS_DIR` when set (a make, CMake or environment variable naming a
ckplots checkout), else a sibling `../ckplots` checkout, else Git fetches the
pinned commit into `BUILD_DIR/_deps/ckplots-src` and checks its hash;
`CKPLOTS_URL` names another copy of the repository to fetch from. A checkout
at another commit builds with a warning, or fails with `CKPLOTS_REQUIRE_PIN=ON`.
[`third_party/ckplots/README.md`](https://github.com/cklukas/ck-git-hosting/blob/master/third_party/ckplots/README.md)
has the details.

`make check` runs every test: the Mermaid tests (ckdocs' own and ckplots'
suite), `tests/unit`, the programs in `tests/platform`, the fuzz targets on
their committed inputs, and the scripts in `tests/integration`. `make
test-unit`, `test-platform`, `test-mermaid`, `test-fuzz` and `test-integration`
run one group, `make run-install` runs `tests/integration/install.sh` alone, and
`make -k check` goes on after a failure. The tests also need Git, curl, the
OpenSSH programs and Python 3; without Node.js the search test is skipped. CMake builds the same tests for
`ctest`; `ctest -L integration` selects the scripts and `-LE integration`
leaves them out.

A source file in `src/common` and a test file in any of these directories takes
part by being there; no list needs to be changed. The exceptions are the
portable layer (`PORTABLE_SOURCES` in `CMakeLists.txt`) and a new program in
`tests/platform`, whose arguments and libraries `CMakeLists.txt` has to say.
`tests/integration/build_files.sh` fails when the two build files know
different tests. Debian packages and the Homebrew installation
carry the upstream copyright/license notices alongside the project license.

`tests/packages` is not part of `make check`: its two scripts install the Debian
packages or run `packaging/install.sh` for real and need a throwaway system.
[CI](../operations/02-packages-and-releases.md#continuous-integration) runs them
in containers.

The source tree is never used for build products; every build directory must
lie beneath a build root, and the test suite keeps every scratch file there
too. This is the portable form, explicit about both and safe to copy verbatim
onto another machine or into CI:

```sh
make BUILD_ROOT=/tmp/ck BUILD_DIR=/tmp/ck/build all check
```

For everyday local use, `BUILD_ROOT` defaults to your system's temporary
directory (`TMPDIR`, or `/tmp`), so a bare `BUILD_DIR=` works unmodified on a
fresh clone; choose a new directory under the root for each build:

```sh
make BUILD_DIR=/tmp/ck-git-hosting-my-build all
make BUILD_DIR=/tmp/ck-git-hosting-my-build check
```

To pin a different default for one checkout instead of typing `BUILD_ROOT=`
every time — for example to keep build products off a network-mounted source
volume — copy `local.mk.example` to `local.mk` (gitignored) and set
`BUILD_ROOT` there. `BUILD_ROOT` may name several approved roots separated by
spaces, such as two scratch volumes; `BUILD_DIR` can then be beneath any of
them:

```makefile
BUILD_ROOT := /path/to/build-volume-one /path/to/build-volume-two
```

`ckgit --version` identifies the release version and Git revision, including
tracked changes. A source archive with no `.git` (a `git archive` export, or a
CI checkout) instead reads the commit `export-subst` stamps into
`.ckgit/build-commit`, falling back to a plain `+source` suffix only if that is
unavailable too. Packaging can supply `CKGIT_BUILD_VERSION=0.11.0` or another
exact build identifier to `make`.

This project builds, tests, and releases itself through its own CI and release
mechanism — see
[Deploying ck-git-hosting's own release](../operations/releases.md#deploying-ck-git-hostings-own-release)
and the [self-hosted release and deploy guide](../operations/05-releases-and-deploy.md)
for the end-to-end flow from a pushed tag to an upgraded server.

## Memory checks and fuzzing

```sh
make BUILD_DIR=/tmp/ck-git-hosting-my-build test-asan
make BUILD_DIR=/tmp/ck-git-hosting-my-build CXX=clang++ FUZZ_SECONDS=60 fuzz
```

`test-asan` builds everything once more, below `BUILD_DIR/asan`, with
AddressSanitizer and UndefinedBehaviorSanitizer and runs all tests except the
integration scripts; `SANITIZE_TESTS=check` runs those too. The CMake preset
`asan` does the same:

```sh
export TMPDIR=/path/to/scratch
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
```

`tests/fuzz` has a target for each parser that reads what others write:
Markdown, formulas, highlighted source, YAML, workflows, request paths, runner
messages and public keys. `make fuzz` searches for inputs that make one fail,
`FUZZ_SECONDS` for each, starting from the files in `tests/fuzz/corpus`. It uses
libFuzzer when the compiler has it. Apple's compiler and GCC do not; the driver
in `tests/fuzz/standalone_main.cpp` then varies the inputs without feedback,
which finds less. A failing input is written below `BUILD_DIR/fuzz/found` (or
`BUILD_DIR/asan/found`); run the target on that file to repeat the failure, and
add the file to the corpus together with the correction, so every later test run
includes it.

## Windows builds

The CMake build produces native x64 `ckgit`, `ckdocs`, their tests, the
AppContainer qualification tools, and the remote Windows CI runner (`ck-git-runner`).
The hosting server remains Linux-only.

### Prerequisites and commands

Use Visual Studio 2022 Build Tools with the C++ workload, a Windows SDK, CMake
3.24 or later, and Ninja. Run from an x64 Visual Studio Developer PowerShell so
MSVC and the Windows SDK environment are initialized. Install Git for Windows
and make `git.exe` available on `PATH` for repository inspection and
integration tests; the configure step also uses it to fetch the pinned
`ckplots`, unless `-DCKPLOTS_DIR=` names a checkout. All Windows executables
link the C++ runtime, the bundled `libarchive` 3.8.10 and `ckplots` statically.

Keep sources in a permanent directory and choose a unique temporary directory
before running development tools:

```powershell
$scratchBase = Join-Path $env:LOCALAPPDATA 'ckgit-builds'
New-Item -ItemType Directory -Force $scratchBase | Out-Null
$scratch = Join-Path $scratchBase ('ckgit-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $scratch | Out-Null
$env:TEMP = $scratch; $env:TMP = $scratch; $env:TMPDIR = $scratch
cmake --preset windows-release
cmake --build --preset windows-release
ctest --preset windows-release
cpack --config "$scratch\ckgit-ninja-release\CPackConfig.cmake" -C Release -B "$scratch\dist"
```

Supply `-DCKGIT_BUILD_VERSION=<exact-version>` when configuring a release; the
default is the version in `VERSION` with a Git or `+source` suffix. The native
AppContainer runner also uses `windows-release` with an operator-built
LPAC-compatible Ninja; the older `windows-lpac-release` NMake preset remains
available for explicit diagnostics. See [Windows runner](../operations/ci-remote-runners.md#windows-runner)
and [Install and connect a Windows runner](../operations/runner-windows.md) for
runner setup and toolchain staging.

### Windows installers

Inno Setup 6 builds `packaging/windows/ckdocs.iss`, `packaging/windows/ckgit.iss`,
and `packaging/windows/ck-git-runner.iss` with explicit `/DBinaryDir`,
`/DOutputDir`, and `/DReleaseVersion` definitions:

- Installers support `/CURRENTUSER` without elevation and `/ALLUSERS` with
  administrator rights, preserve existing configuration on uninstall, and
  manage their own `PATH` entry.
- The combined `ckgit` installer offers `ckgit`, `ckdocs`, or both (default);
  for unattended installs, pass `/COMPONENTS="ckgit"`, `/COMPONENTS="ckdocs"`,
  or `/COMPONENTS="ckgit,ckdocs"`.
- `tests/integration/windows_installer.ps1` verifies install, reinstall,
  component upgrades, binary identity, and uninstall across scopes (pass
  `-RequireNonAdmin` to test non-elevated installation, or
  `-ExerciseRunningUpgrade` to check active `ckdocs` / idle runner upgrades).
- `tests/integration/windows_runner_shutdown.ps1` verifies clean shutdown,
  SSH child cleanup, and lock release during stalled negotiation or claims.

### AppContainer qualification

`ckgit-lpac-probe` exercises the Windows Less Privileged AppContainer (LPAC)
sandbox with staged compiler, CMake, and NMake binaries. Pass the temporary
parent, MSVC `Hostx64/x64` directory, CMake directory, and `kernel32.lib` path,
in that order. It runs outside CTest because it creates Windows-managed
AppContainer profiles in the user's profile directory while keeping job data,
tools, and temporary output beneath the explicit test directory.

Each executing step gets a fresh noninteractive Window Station and desktop;
background descendants are contained in an atomic UI-restricted Job Object. For
a lightweight path-compatibility check without staging a compiler, run:

```powershell
ckgit-lpac-probe.exe --path-diagnostics C:\ci-example\tmp\YOUR-TASK
```

Keep `ckgit-job-launcher.exe` beside the probe. This mode creates one
disposable LPAC profile and workspace, reports Win32 status for attribute
queries, full/long path conversion, and directory changes without granting
access to workspace ancestors, and removes its profile and workspace on normal
exit.
