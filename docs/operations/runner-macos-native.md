---
description: "Native macOS CI runner setup and qualification with an exclusive build identity."
---
# Native macOS runner

The native backend uses Apple's Seatbelt sandbox and an exclusive non-login
build account. A root launchd supervisor owns cleanup; the SSH broker runs as
a different, unprivileged account. It requires no VM. The initial implementation
supports one active job per installation, offline execution, and ephemeral
caches. Each step ends with a process drain; background processes do not survive
a step boundary. It does not permit degraded execution.

The setup command **does not start the SSH broker or claim hosted jobs**. It
installs and tests the supervisor, then leaves the broker's launchd file ready
for an explicit start. A runner cannot claim work unless the supervisor has a
successful qualification record matching its executable, configuration and
macOS build. A failed cleanup or qualification prevents admission.

## Prepare the broker

Use an existing unprivileged service account, its private SSH identity, a
verified `known_hosts` file, and a runner configuration containing `server`,
`name`, `ci_build_root`, `identity` and `known_hosts`. Admit its public key on
the hosting server through the existing `ckgit-admin runner add` workflow.
Do not use root as the broker, and do not use the generated build account as
an SSH account. Prefer a dedicated service account over an interactive login.

Build `ckgit-admin`, `ck-ci-runnerd` and `ckgit-macos-native` together. They
must be in the same directory for setup. Default macOS builds expose only the
`macos-native` runner workflow; the experimental `Virtualization.framework`
runner targets and `ckgit-admin runner macos-vm` subcommands are gated behind
`CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM` (off by default — enable explicitly with
`-DCKGIT_ENABLE_EXPERIMENTAL_MACOS_VM=ON` in CMake or
`CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM=1` in Make; see
[macOS VM runner development](runner-macos-development.md)). Choose an
existing, traversable
parent directory on a local disk or mounted external APFS volume (for example
`/Volumes/CIWork/tmp/ckgit-native-jobs`). The job work directory must be new or
empty. For paths under `/Volumes/<Name>`, setup verifies that the volume is
mounted and refuses a stale mount-point directory. Keep the SSH key and broker
home outside the job work directory.
The selected filesystem must enforce file ownership. A macOS volume mounted
with ownership ignored (`noowners`) cannot safely isolate the build account;
setup and the supervisor reject it. Select an ownership-enabled volume or
enable ownership on the selected volume before setup.

## Preview and install

With paths and account names adjusted to your machine:

```sh
export TMPDIR=/Volumes/CIWork/tmp/native-setup-task
mkdir -p "$TMPDIR"
ckgit-admin runner macos-native setup \
  --config /absolute/path/to/runner.ini \
  --broker-user ckgitrunner \
  --work-root /Volumes/CIWork/tmp/ckgit-native-jobs \
  --toolchain /Applications/Xcode.app/Contents \
  --dry-run

sudo ckgit-admin runner macos-native setup \
  --config /absolute/path/to/runner.ini \
  --broker-user ckgitrunner \
  --work-root /Volumes/CIWork/tmp/ckgit-native-jobs \
  --toolchain /Applications/Xcode.app/Contents
```

Verify the selected volume is mounted before creating the task directory.
`--toolchain` is repeatable. Each path grants read and executable access to an
operator-approved directory under `/Applications`, `/Library/Developer`, or
`/opt`; do not select a tree containing credentials. No toolchain is downloaded
or installed by this command. Compiler caches and temporary files are forced
into the active workspace. Existing `bin`/`usr/bin` directories in approved roots
(and the standard Xcode compiler directory) are prepended to the step PATH.
A selected Xcode root also pins `DEVELOPER_DIR`; the policy allows its specific
system license-preference file, without permitting general preference access.
Toolchains remain operator-managed trusted inputs;
requalify after changes. Swift builds may need the compiler's
`-disable-sandbox` option for its nested driver sandbox; the outer job sandbox
must remain enabled. For that integration, the trusted launcher sets
`CKGIT_MACOS_SANDBOX=seatbelt-v1` only after Seatbelt installation and only when
the root-owned qualification matches the helper/configuration/macOS build. It
removes any workflow-supplied value first. Consumers may use this exact marker
inside runner jobs for nested Swift sandbox compatibility; `CKGIT_CI` alone
is insufficient. Like any environment variable, it is not independent proof
of confinement when manually set outside this runner.

An operator-managed read-only SDK disk image can additionally be bound to a
native runner by setting all three fields in its root-owned installed
`runner.ini`: `ci_macos_sdk_mount`, `ci_macos_sdk_image`, and
`ci_macos_sdk_sha256`. The guard checks the read-only, ownership-enforced mount,
backing image identity, and device association at startup and before and after
every claim poll. Once the supervisor is ready it also reads the whole image and
compares its digest; the broker keeps the result for as long as the file is
unchanged. If any check fails, the broker takes no job and waits until the check
succeeds; its log names the reason. The image and mount must already have been
provisioned and the mount path separately approved in the supervisor's root configuration;
these settings do not provision dependencies or approve dependency-lock jobs.
The broker and operator are trusted; the separate sandboxed build identity
must not be able to modify the image or its mounted contents.

Setup performs these actions:

1. Validates the broker, private key, pinned-host file, scratch volume, empty
   workspace and explicit toolchain paths.
2. Allocates an unused UID/GID in 61000–61999 for `_ckgit_<runner-name>`, with
   disabled password, `/usr/bin/false` shell and `/var/empty` home. It refuses
   to adopt an existing account or overwrite an existing installation.
3. Installs root-owned helper/runner executables under
   `/Library/PrivilegedHelperTools/org.ckgit.native.<name>/` and root-controlled
   state under `/Library/Application Support/ckgit-native/<name>/`.
4. Saves the original configuration as private rollback evidence and writes a
   separate installed `runner.ini`, selecting the authenticated native socket,
   offline execution and the selected work root. The input configuration is
   not overwritten. A prior optional VM configuration is cleared in this copy.
5. Installs and starts `org.ckgit.native.<name>` as a root launchd service.
   Installs, but does not start, `org.ckgit.runner.<name>` under the broker account.
6. Runs restriction, detached-process, fork-burst, rapid parent/child handoff, cancellation, closed-output
   timeout, disconnect, and supervisor-SIGKILL/restart checks. A failure leaves
   the broker disabled and prints the failing check.

On success, setup prints the installed runner configuration and the exact
`launchctl bootstrap system ...` command to start the broker. Use that installed
configuration, not the original input. The native socket is accessible only to
its broker UID, and the client verifies that the server is root. A broker flock
prevents concurrent runner instances from sharing the build root.

## Cleanup and recovery

The supervisor records the active workspace before transferring ownership or
launching untrusted code. The child drops real/effective/saved credentials and
supplementary groups, closes inherited descriptors, installs limits and
Seatbelt, and executes in the workspace. Set-ID executables in allowed tool
paths are denied. Network and Mach-service access are denied by default.

Completion, cancellation, timeout and broker disconnection all trigger bounded
UID enumeration, stop/kill sweeps and verification. Completion requires an empty
raw UID snapshot; stale PIDs and zombies are retried, never filtered into a
false empty result. The direct child is reaped during cleanup. Signals are delivered by an
expendable helper running with the job UID, so a recycled PID cannot authorize
signaling another user's process. The root supervisor survives job signals.
Only after the UID is empty does it return workspace ownership to the broker
and report completion. On restart, launchd starts the supervisor and it drains
the UID and reconciles the active journal before opening its socket. Even if
the work volume is missing, UID cleanup precedes workspace validation.

Limits include 256 processes, 512 descriptors per process, a 16 GiB file-size
limit, and a sampled 16 GiB aggregate resident-memory ceiling. Cleanup has a
10-second deadline; failure quarantines the slot rather than accepting another
job. Files with multiple hard links and special filesystem objects cause
workspace validation to fail closed. Artifact operands, the checkout root,
Pages roots and artifact staging directories cannot traverse symlinks; the
broker must not be redirected into its private host files during collection. This may reject build tools that depend
on those objects; no unsafe ownership recovery is attempted.

For manual recovery, first stop the broker and supervisor through their exact
launchd labels. Then run the installed helper's root-only
`reconcile '/Library/Application Support/ckgit-native/<name>'` command. It takes
the supervisor lock, verifies the account, drains its processes, and restores
the recorded workspace. Do not delete the build account or journal before
reconciliation succeeds. Do not rerun setup over a partial installation.

## When the runner takes no jobs

Both services wait for what they need instead of ending: a volume that is not
mounted yet, the SDK's disk image, each other. They look again every 30 seconds
and write the reason to their logs once. The runner's log repeats what the
supervisor refuses for:

```sh
sudo tail '/Library/Application Support/ckgit-native/<name>/supervisor.stderr'
sudo tail '/Library/Application Support/ckgit-native/<name>/runner.log'
```

The main host shows such a runner as offline. With
[messages](messages.md) set up it also tells you when jobs wait for it.

**After a macOS update.** Updates put local accounts from UID 500 on into group
20 (`staff`), the build account too. The supervisor recognizes its own account,
puts it back into its own group and says so in its log. An account that differs
in anything else is refused: compare it with the setup's description above.
The self-test counts for one macOS build only, so [repeat it](#repeat-the-self-test).

**After a restart of the Mac** an SDK disk image must be attached again; this is
the operator's task, for example with a launchd service of your own.

### Replace the programs of an installed runner

Setup never replaces an installation. To install a newer version, stop both
services, copy the two programs, start the supervisor, let it pass its self-test
again, and start the runner:

```sh
name=<name>
helper=/Library/PrivilegedHelperTools/org.ckgit.native.$name
sudo launchctl bootout system/org.ckgit.runner.$name
sudo launchctl bootout system/org.ckgit.native.$name
sudo install -o root -g wheel -m 755 build/bin/ck-ci-runnerd build/bin/ckgit-macos-native "$helper/"
sudo launchctl bootstrap system /Library/LaunchDaemons/org.ckgit.native.$name.plist
sudo "$helper/ckgit-macos-native" qualify "/Library/Application Support/ckgit-native/$name"
sudo launchctl bootstrap system /Library/LaunchDaemons/org.ckgit.runner.$name.plist
```

If the self-test fails, leave the runner stopped: it would take no jobs.

If the job work directory is on an external or removable volume, macOS may refuse
the replaced supervisor access to it, because it ties that permission to the exact
program. The self-test then fails because the supervisor does not start, and the
supervisor's log says "Operation not permitted". Under System Settings, Privacy &
Security, Full Disk Access, remove the entry `ckgit-macos-native` and add the
installed program again. The supervisor notices within 30 seconds; then repeat the
self-test and start the runner.

Installations made before version 1.2.0 have no log for the runner. Add it while
the services are stopped; `<broker>` is the account that runs the runner:

```sh
log="/Library/Application Support/ckgit-native/$name/runner.log"
plist=/Library/LaunchDaemons/org.ckgit.runner.$name.plist
sudo install -o <broker> -m 600 /dev/null "$log"
sudo plutil -insert StandardOutPath -string "$log" "$plist"
sudo plutil -insert StandardErrorPath -string "$log" "$plist"
```

### Repeat the self-test

The supervisor lets the runner take jobs only when its self-test has passed for
exactly this supervisor program, its configuration and this macOS build. After a
change of any of them, stop the runner, but not the supervisor, and run it again:

```sh
name=<name>
helper=/Library/PrivilegedHelperTools/org.ckgit.native.$name
sudo launchctl bootout system/org.ckgit.runner.$name
sudo "$helper/ckgit-macos-native" qualify "/Library/Application Support/ckgit-native/$name"
sudo launchctl bootstrap system /Library/LaunchDaemons/org.ckgit.runner.$name.plist
```

It runs the same checks as the setup. A self-test that failed or was interrupted can
leave folders named `qualification-*` in the job work directory, and the file
`ckgit-qualification-sentinel-<name>` beside that directory. Delete them before the
next one.

## Development validation

The unprivileged CTest `macos-native-policy` exercises the actual generated
policy but does not prove exclusive-UID cleanup. The privileged integration
script tests the admin route, real account/service installation, and recovery:

```sh
sudo /bin/sh tests/integration/macos_native.sh \
  /absolute/path/to/build/bin existing-unprivileged-user \
  /Volumes/CIWork/tmp/unique-native-qualification-task
```

It creates an isolated test installation, never starts its SSH broker, and
removes the test account/services after successful reconciliation. Failed
recovery preserves that isolated state for inspection. Do not treat an
unprivileged policy test as a substitute for this qualification.
