# `ck-git-hosting` 360° Audit Findings

- **Audit date:** 2026-11-23
- **Baseline:** `v0.11.0` (commit `fbe21b4`)
- **Purpose:** Master tracking register of verified bugs, security issues, edge cases, performance bottlenecks, documentation drift, and high-value feature gaps to resolve step by step.
- **Status legend:** `[ ]` open · `[~]` in progress · `[x]` fixed · `[-]` deferred / won't fix

---

## Summary by Domain

| Prefix | Domain | Count | Highest Severity |
|---|---|---:|---|
| `SEC-*` | Security, Sandbox Isolation & CSRF | 6 | P0 |
| `BKP-*` | Backup, Recovery, Metadata & Repository Stores | 6 | P0 |
| `CI-*` | CI/CD Engine, Multi-OS Runners, Packaging & Build | 19 | P0 |
| `WEB-*` | HTTP Servers (`ck-git-hostingd`, `ck-pagesd`), Router, Dashboard & Markdown | 23 | P1 |
| `CLI-*` | Client CLI, Admin CLI, SSH Shell, Receive Hook & Cross-Platform Portability | 14 | P1 |
| `CKD-*` | `ckdocs` Static Site Generator Bugs, UX & Accessibility | 15 | P1 |
| `DOC-*` | Documentation Drift, Contradictions & Onboarding Friction | 12 | P1 |
| `FEAT-*` | High-Value New Features & `v1.0` Additions | 12 | Feature |
| **Total** | **All tracked findings (95 issues + 12 feature tracks)** | **107** | **P0** |

---

## 1. Security, Sandbox Isolation & CSRF (`SEC-*`)

### `SEC-01` `[x]` `[P0]` Path traversal in CI cache names escapes per-project cache isolation
- **Location:** `src/common/ci_workflow.cpp:87-94` (`isValidCiName`), `src/common/ci_types.cpp:113-120` (`isValidCiArtifactName`), `src/common/ci_runner.cpp:835-853` (`provisionCaches`)
- **Details:** `isValidCiName` and `isValidCiArtifactName` allow `.` without rejecting `"."` or `".."` (unlike `isValidReleaseTag` at `src/common/ci_types.cpp:131`). A workflow declaring `cache: [{ name: ".." }]` produces `real = cache_root / project / ".."` (= shared `cache_root` across all projects) and `relative = ".cache/.."` (= scratch root), bind-mounting all projects' caches into the job sandbox.
- **Fix:** Reject `"."` and `".."` (and leading `.`) in `isValidCiName` and `isValidCiArtifactName`; add unit tests for both and verify resolved cache paths stay strictly beneath `cache_root / project`.

### `SEC-02` `[x]` `[P0]` Linux remote runner leaks OpenSSH `ControlMaster` socket into the CI step sandbox
- **Location:** `src/common/ci_remote_transport.cpp:109-120` (`CiRemoteTransport::sshArguments`), `src/ci-runner/main.cpp:541-542` (`serveRemote`), `src/common/ci_runner.cpp:1157` (`hideSiblings`)
- **Details:** Persistent SSH control sockets are placed at `build_root.parent_path() / ".ssh-control-%C"` (e.g. `/var/lib/ck-git-runner/.ssh-control-*`, `ControlPersist=120`). Only `identity->parent_path()`, `known_hosts->parent_path()`, and siblings *inside* `build_root` are masked — never `build_root.parent_path()`. Because `AF_UNIX` sockets resolve via the mount namespace rather than `CLONE_NEWNET`, an untrusted step running as `ckgit-runner` can connect to the control socket and impersonate the runner (`ckgit-runner 2 ...`).
- **Fix:** Place SSH control sockets in a dedicated private directory (e.g. `/var/lib/ck-git-runner/ssh-control` or `/run/ck-git-runner/`) and always `tmpfs`-mask that directory inside `enterSandbox`.

### `SEC-03` `[x]` `[P0]` Unchecked `mount()` and `writeProcFile()` failures in Linux CI sandbox
- **Location:** `src/common/ci_runner.cpp:223-281` (`enterSandbox`), `src/common/ci_runner.cpp:516, 610-614` (`executeStep`)
- **Details:** `enterSandbox` ignores return values of `writeProcFile` and every `::mount(...)` call (scratch bind, cache binds, and `tmpfs` masks over `state_root`/`repo_root`/siblings). If any mask mount fails, the step still executes unmasked while `executeStep` records `isolation="linux-namespaces"`.
- **Fix:** Check every `writeProcFile` and `::mount` return value; abort the child immediately (`_exit(126)`) on any failure and propagate an explicit sandbox-setup error to the runner.

### `SEC-04` `[x]` `[P0]` `isLoopbackOrigin` CSRF bypass and cross-port acceptance on `/ci/<run>/cancel`
- **Location:** `src/server/main.cpp:835-848` (`isLoopbackOrigin`), `src/common/http_request.cpp:170-171`, `src/server/main.cpp:1148-1149`
- **Details:** `isLoopbackOrigin` accepts `http://127.0.0.1:80@evil.com` (`rfind(':')` extracts `127.0.0.1`) and `http://[::1]evil.com` (no validation after `]`). It also ignores the port, allowing untrusted project-generated JavaScript served by `ck-pagesd` on `http://127.0.0.1:<pages_port>` to `POST` to the dashboard's `/project/<p>/ci/<run>/cancel` endpoint. Duplicate `Origin` headers overwrite instead of failing; `kCiRun`'s custom CSP also omits `form-action 'self'`.
- **Fix:** Strictly parse `<scheme>://<host>[:<port>]` with no userinfo/path/trailing characters, verify the origin's port matches the dashboard's actual `http_port` (or `Host` header), reject duplicate `Origin` headers, and include `form-action 'self'` in `kCiRun` CSP.

### `SEC-05` `[x]` `[P1]` Missing `CLONE_NEWPID` and static sibling masking in Linux CI sandbox
- **Location:** `src/common/ci_runner.cpp:227` (`enterSandbox`), `src/common/ci_runner.cpp:493, 542, 553` (`executeStep`), `src/common/ci_runner.cpp:1146-1161` (`hideSiblings`), `packaging/systemd/ck-ci-runner.service:60`, `packaging/systemd/ck-git-runner.service:54`
- **Details:** Without `CLONE_NEWPID`, a step calling `setsid()` escapes `kill(-pid)` on timeout or cancellation, lingering after step exit and racing `packArtifact`/`putPagesSite`. `hideSiblings` snapshots `build_root` and `cache_root` once before steps start, leaving concurrent sibling directories and the current project's entire `cache_root/<project>` directory unmasked. Also `serve` (`src/ci-runner/main.cpp:326-341`) silently degrades to unsandboxed execution on the primary host with only a stderr warning (unlike `serveRemote` at `main.cpp:477-481`, which fails closed unless `ci_allow_degraded=true`).
- **Fix:** Add `pid` to `RestrictNamespaces` and `CLONE_NEWPID` (forking a PID-1 reaper inside the namespace), bind-mount only declared cache subdirectories rather than exposing `cache_root/<project>`, and make primary `serve` fail closed unless `ci_allow_degraded=true`.

### `SEC-06` `[x]` `[P1]` Symlinks preserved in Linux/macOS CI artifacts extracted by root deploy tool
- **Location:** `src/common/ci_runner.cpp:732-768` (`safeOutputPath`, `packArtifact`), `packaging/ck-git-hosting-deploy:250, 407`
- **Details:** `packArtifact` validates top-level declared paths, then invokes system `tar -cf -`, preserving nested symlinks inside output directories (whereas Windows rejects symlinks). `ck-git-hosting-deploy` extracts release tarballs as root.
- **Fix:** Use the internal regular-file-only tar packer (or reject symlinks/special files inside declared artifact trees) and validate archive members before root extraction in `ck-git-hosting-deploy`.

---

## 2. Backup, Recovery, Metadata & Repository Stores (`BKP-*`)

### `BKP-01` `[x]` `[P0]` `ckgit-admin backup` fails on every live server (`runtime`, `ci/groups`, `ci/dependencies`)
- **Location:** `src/common/recovery.cpp:332-392` (`validateState`), `src/common/recovery.cpp:495` (`backupHostedRepositories`), `src/common/runtime_status.cpp:47-90` (`recordRuntimeComponent`), `packaging/build-deb.sh:192`
- **Details:** `validateState` rejects any top-level entry in `state_root` other than `checkouts`, `projects`, `events`, `ci`, `releases`. However, `ck-git-hostingd`, `ck-ci-runnerd`, and `ck-pagesd` all write `state_root/runtime/<daemon>.txt` (and `build-deb.sh:192` creates `state/runtime` with mode `0755`, violating `requirePrivateTree`). Inside `state_root/ci`, `validateState` rejects `groups` (v2 multi-job workflows) and `dependencies` (dependency reviews).
- **Fix:** Exclude ephemeral `state/runtime/` from backups (or tolerate it safely without requiring backup/restore), allow `ci/groups` and `ci/dependencies` in `validateState`, fix `state/runtime` mode to `0700` where appropriate (or handle its expected permissions explicitly), and add an integration test backing up a live server that has run v2 CI and recorded runtime status.

### `BKP-02` `[x]` `[P1]` Unpaired locks, TOCTOU races, and in-place event rewrite in `metadata_store.cpp`
- **Location:** `src/common/metadata_store.cpp:418-437` (`registerCheckout`), `496-620` (`loadCheckoutMetadata`, `loadClientCheckouts`), `740-754` (`removeProjectMetadata`)
- **Details:**
  - `loadCheckoutMetadata` and `loadClientCheckouts` never acquire `LOCK_SH` on `state_root`, racing with `removeProjectMetadata` / `forgetCheckout` (`openat` throws on concurrent unlink instead of skipping `ENOENT`).
  - `registerCheckout` calls `loadCheckoutMetadata` to check `CheckoutConflict` *before* acquiring `LOCK_EX`.
  - `registerCheckout:431` uses `find('/')` to distinguish full vs. basename paths, breaking Windows `C:\Users\...` paths (a later basename report overwrites a Windows full-path registration).
  - `removeProjectMetadata` rewrites event logs in-place (`writeAll` + `ftruncate`); a crash between them corrupts the log permanently.
- **Fix:** Acquire `LOCK_SH` on reads and move conflict checking inside `LOCK_EX`; check both `'/'` and `'\\'` (or drive prefix) for full paths; rewrite event logs atomically via temp file + `fsync` + `renameat`.

### `BKP-03` `[x]` `[P1]` Backup/restore CI lock omission, partial-restore staging trap, and permission mismatch
- **Location:** `src/common/recovery.cpp:198-219, 312-314, 415-433, 454, 488-497, 559-581`
- **Details:**
  - `backupHostedRepositories` locks `repo_root` and `state_root`, but does not acquire `ci/spool` or `ci/dependencies` locks, allowing live CI mutations mid-`copyTree`.
  - `restoreBackup` creates `.ckgit-recovery-*` inside `paths.state_root`; on failure `state_stage.keep()` leaves it behind (unprinted), blocking retries with `"full restore requires an empty target metadata directory"`.
  - `install()` only `chmod`s `<name>.git` to `0750`, leaving internal files/dirs `0600`/`0700`; `chmod` return values in `copyTree` and `mirror` are ignored.
  - `publishDirectory` and `removeProject` `mkdir` + `rename` over an empty directory, exposing a brief empty-repo window to unlocked readers.
- **Fix:** Lock CI queues during backup, stage restores in a sibling/parent temp dir or clean up on failure, check `chmod` returns and restore `0750`/`0640` permissions recursively, and avoid pre-creating an empty target directory before atomic `rename`.

### `BKP-04` `[x]` `[P1]` `createBareRepository` partial-creation leak & thread-unsafe `ScopedUmask`
- **Location:** `src/common/repository_store.cpp:52-62` (`ScopedUmask`), `136-154` (`createBareRepository`), `262-265` (`removeProject`)
- **Details:** `createBareRepository` leaves a bare repo without `receive.denyDeletes`/`receive.denyNonFastForwards`/`core.hooksPath` if any step after `git init --bare` fails. `ScopedUmask` mutates process-global `umask()` inside multi-threaded `ck-git-hostingd`. `removeProject` does not guard negative epoch timestamps.
- **Fix:** Stage bare repo initialization in a hidden temporary directory and rename atomically once configured; replace `ScopedUmask` with explicit `chmod`/`open` modes; clamp epoch timestamps to `>= 0`.

### `BKP-05` `[x]` `[P1]` `removeProjectCi` leaks standalone v1 jobs, active leases, and dependency reviews
- **Location:** `src/common/ci_store.cpp:2314-2352` (`removeProjectCi`), `src/admin/main.cpp:441`
- **Details:** `removeProjectCi` only unlinks `spool/`, `working/`, and `leases/` entries referenced by v2 `ci/groups/*.ini`. Standalone v1 jobs remain queued/leased, and `state/ci/dependencies/<project>` is left behind.
- **Fix:** Scan `spool/`, `working/`, and `leases/` directly by project field (under the spool lock) and remove `ci/dependencies/<project>` during project removal.

### `BKP-06` `[x]` `[P2]` `git fsck --full --strict` in backup/restore has no override for legacy valid repos
- **Location:** `src/common/recovery.cpp:283, 309, 484, 543, 572, 618`
- **Details:** Historical third-party repositories with benign legacy fsck warnings (e.g., `zeroPaddedFilemode`) cannot be backed up or restored without modifying Git history.
- **Fix:** Support an explicit opt-in `--allow-legacy-fsck` flag (or configurable `fsck.<msgId>=warn` list) with clear warning output.

---

## 3. CI/CD Engine, Multi-OS Runners, Packaging & Build (`CI-*`)

### `CI-01` `[x]` `[P0]` Debian server `.deb` package leaves `/var/lib/ck-git-hosting/ci-cache` owned by `root:root` (`0700`)
- **Location:** `packaging/build-deb.sh:187-192, 405`, `packaging/install.sh:85, 162, 240`
- **Details:** `DEBIAN/postinst` chowns `repos`, `state`, `ci-build`, and `pages` to `ckgit:ckgit`, but omits `/var/lib/ck-git-hosting/ci-cache`. `dpkg-deb --root-owner-group` packages it as `root:root 0700`, breaking every workflow with `cache:` on `.deb` installs.
- **Fix:** Add `/var/lib/ck-git-hosting/ci-cache` to the `chown ckgit:ckgit` and `chmod 0700` lines in `packaging/build-deb.sh`.

### `CI-02` `[x]` `[P1]` Windows crash exit codes (>1000) break `parseCiFinishReport` on server and VM relay
- **Location:** `src/common/ci_runner_protocol.cpp:404-405` (`parseCiFinishReport`), `src/common/windows_ci_executor.cpp:289`, `src/ci-vm-windows/guest_executor.cpp:67`, `src/ci-vm-host-macos/result_relay.cpp:97`, `src/common/ci_gateway.cpp:290`
- **Details:** `parseCiFinishReport` rejects any step exit code with `|exit_code| > 1000`. Unclamped Windows NTSTATUS / Win32 exit codes (e.g., `0xC0000005` / `-1073741819`, `9009`) cause the gateway/relay to reject the finish report, triggering retries and lease expiry instead of recording the failed step.
- **Fix:** Allow full signed 32-bit `int` exit codes (or unsigned 32-bit DWORDs) in `parseCiFinishReport`, and add unit tests covering `9009` and `-1073741819`.

### `CI-03` `[x]` `[P1]` 90-second default lease expires during slow `git fetch` or `tar` artifact packing
- **Location:** `include/ckgit/ci_store.hpp:263` (`kCiDefaultLeaseSeconds`), `src/common/ci_runner.cpp:635-728, 756, 1067, 1105`, `src/ci-vm-host-macos/result_relay.cpp:195-197`, `src/common/ci_remote.cpp:284-291`
- **Details:** `executeCiJob` calls the 2-arg `source.checkout(...)` without passing `should_continue`, so no heartbeats or cancel checks occur during main/sister clones (up to 1800s). `packToFile`/`packArtifact` runs `tar` up to 300s with no heartbeats. On macOS VM, guest `"poll"` frames call `sink.tick()`, which skips `maybeHeartbeat(false)`.
- **Fix:** Pass `should_continue` + periodic heartbeat callbacks to `source.checkout`, `packToFile`/`packArtifact`, and `RemoteCiSink::tick()` (or call `sink.heartbeat()` on VM `"poll"` frames).

### `CI-04` `[x]` `[P1]` Windows HCS guest omits `$PSNativeCommandUseErrorActionPreference=$true`
- **Location:** `src/ci-vm-windows/guest_executor.cpp:58` vs. `src/common/ci_runner.cpp:1195`, `src/common/windows_ci_executor.cpp:258`
- **Details:** Linux/macOS and Windows LPAC set `$PSNativeCommandUseErrorActionPreference=$true;` before running PowerShell steps, but Windows HCS guest omits it — allowing failed native commands to pass silently if a later command succeeds.
- **Fix:** Prepend `$PSNativeCommandUseErrorActionPreference=$true;` consistently in `guest_executor.cpp:58`.

### `CI-05` `[x]` `[P1]` Unhandled `finalizeCiParentForChild` errors leak claims and scratch directories
- **Location:** `src/common/ci_gateway.cpp:202-211, 310-315` (`claim`, `finish`), `src/common/ci_runner.cpp:1462-1463, 1290` (`LocalCiSink::finish`, `executeCiJob`)
- **Details:** `ci_gateway.cpp:finish` calls `finalizeCiParentForChild` before `releaseCiClaim`; if it throws, the claim is never released and retries hit the same throw. In `LocalCiSink::finish`, an exception escapes `executeCiJob` before `removeScratch()`.
- **Fix:** Release claims and clean scratch directories via RAII/scope guard regardless of parent-finalization exceptions, and handle deleted/modified repositories gracefully during parent finalization.

### `CI-06` `[x]` `[P1]` Transient lease loss terminates Windows HCS and macOS VM runner daemons
- **Location:** `src/ci-vm-windows/executor.cpp:77`, `src/ci-runner-windows/main.cpp:173`, `src/ci-vm-host-macos/run_job.cpp:74`, `src/ci-runner/main.cpp:564`
- **Details:** Both VM executors throw on `sink.leaseLost()` *after* confirmed VM teardown; the runner daemon `main()` treats the exception as fatal (`return 1`) and exits instead of continuing the claim loop like Linux/LPAC.
- **Fix:** Return cleanly (not throw) after confirmed VM teardown on `leaseLost()`, logging a warning and returning to the claim loop.

### `CI-07` `[x]` `[P1]` macOS native step resource-limit errors escape `executeCiJob` without reporting failure
- **Location:** `src/ci-native-macos/main.cpp:372, 381`, `src/common/macos_native.cpp:63`, `src/common/ci_runner.cpp:442, 1202`, `src/ci-runner/main.cpp:562`
- **Details:** Exceeding 256 processes or 16 GiB RAM sends an `"E..."` frame → `runMacNative` throws → uncaught in `executeStep`/`executeCiJob` → caught in `serveRemote` without calling `sink.finish()` or `sink.abandon()`, leaving the job stuck until lease expiry.
- **Fix:** Catch resource-limit / supervisor errors inside `executeStep` and record them as a failed step with a descriptive message so `sink.finish()` settles the run immediately.

### `CI-08` `[x]` `[P1]` Store & gateway state-machine races (`StreamSession`, `releaseCiJob`, `put`, `noteCiRunnerSeen`)
- **Location:** `src/common/ci_gateway.cpp:276, 343-351`, `src/common/ci_store.cpp:1085-1099, 1906-1916`
- **Details:**
  - `StreamSession` fallback creates `record_` without `parent_run_id` / `workflow_job`, causing `reconcileWorkflowGroups` to throw `"distributed child record identity mismatch"` and stall `claimCiJob`.
  - `releaseCiJob` is unlocked and skips `fsync` and `reconcileWorkflowGroups`, racing with `reapCiLeases`.
  - `put()` ignores the return value of `renewCiLease`, returning `ok` after lease loss.
  - `noteCiRunnerSeen` performs an unlocked read-modify-write that can overwrite concurrent `runner labels` or `runner disable` edits.
- **Fix:** Populate distributed fields in `StreamSession`, lock and reconcile inside `releaseCiJob`, check `renewCiLease` in `put()`, and protect `noteCiRunnerSeen` with a runner-record lock.

### `CI-09` `[x]` `[P1]` Legacy unlabelled v1 workflow routing leaks onto `windows` / `macos-native` runners
- **Location:** `src/common/validation.cpp:190-201` (`ciRunnerMatches`)
- **Details:** When `runs_on` is empty, `ciRunnerMatches` excludes runners with label `"windows"` or name/label `"macos-vm"`, but fails to exclude a runner named `"windows"` without an explicit `"windows"` label, a Windows runner labelled only `"lpac"`, or a macOS native runner labelled `"macos"`.
- **Fix:** Exclude any runner whose name or labels include `"windows"`, `"lpac"`, `"hyperv-hcs"`, `"macos"`, `"macos-native"`, or `"macos-vm"` from unlabelled POSIX v1 jobs.

### `CI-10` `[x]` `[P1]` `packaging/ck-git-hosting-deploy` glob expansion, missing path checks, and stale health checks
- **Location:** `packaging/ck-git-hosting-deploy:91-93, 195, 334, 357, 384, 459, 477-493`
- **Details:**
  - `for pattern in $hook_tags;` runs without `set -f`, expanding `v*` against CWD filenames.
  - `--project`, `--asset`, and `--tag` in single-project mode are not validated against `/` or `..`.
  - `runtime_component_for ck-pages` still returns `""` and `healthy()` never probes `pages_http_port`, even though `ck-pagesd` now writes its runtime version.
  - `dpkg -i ... >/dev/null 2>&1` discards dpkg failure output.
- **Fix:** Guard glob matching with `set -f`/`set +f`, validate all CLI parameters against `/` and `..`, enable `ck-pages` runtime/HTTP health checks, and capture dpkg stderr on failure.

### `CI-11` `[x]` `[P1]` Windows service name validation mismatch allows unstartable `_` names
- **Location:** `packaging/windows/register-service.ps1:15`, `packaging/windows/ckdocs.iss:107` vs. `src/ci-runner-windows/main.cpp:436-438`
- **Details:** Installer and registration script allow `_` in service names, while `ck-ci-runner-windows` rejects `_` at startup.
- **Fix:** Align both validators to the exact same character set.

### `CI-12` `[x]` `[P2]` Global spool-lock scalability cliff (`O(N_children × N_projects × N_runs)` under `LOCK_EX`)
- **Location:** `src/common/ci_store.cpp:654, 841, 1695, 1743, 1783-1814` (`listCiUnpublishedWorkflows`), `src/common/ci_gateway.cpp:178`
- **Details:** `listCiUnpublishedWorkflows` walks every project and every historical run directory under `ci/runs/` while holding `LOCK_EX(spool_fd)`, called from `claimCiJob`, `supersedeCiJobs`, and inside per-child loops in `reconcileWorkflowGroups` and `enqueueCiWorkflowJobs`.
- **Fix:** Track active/unpublished multi-job workflows via `ci/groups/*.ini` directly (removing the full `ci/runs/` directory walk).

### `CI-13` `[x]` `[P2]` Timeout scope, execution report, and cache discrepancies across OS runners
- **Location:** `src/ci-vm-windows/executor.cpp:42, 46`, `src/ci-vm-host-macos/result_relay.cpp:97, 149`, `src/common/ci_types.cpp:24`, `src/common/ci_runner.cpp:460`, `src/common/windows_ci_executor.cpp:104-112, 318-322`
- **Details:**
  - Windows HCS enforces `timeout_seconds` as a whole-job wall clock (including up to 10-min VM boot) instead of per-step like Linux/macOS/LPAC; hardcodes arch `"x64"`.
  - macOS VM never populates `record.execution` and `parseCiExecutionReport` lacks an Apple VZ isolation token; `result_relay.cpp:149` passes `kMaximumPagesSiteBytes` as `max_file_bytes` instead of `kMaximumPagesFileBytes`.
  - macOS native reports `memory_bytes=0, process_limit=0` despite enforcing 16 GiB / 256 procs.
  - Windows LPAC cache writeback (`remove_all` + `copyTree`) is non-atomic (cancel mid-writeback destroys cache) and hardcodes `"windows-x64-v2"`.
- **Fix:** Align timeout semantics (separate boot budget from per-step timeout), populate full execution reports on all backends, fix `max_file_bytes`, and stage LPAC cache writeback atomically.

### `CI-14` `[x]` `[P2]` Windows LPAC/HCS fail on Git symlinks and empty `mode: archive` trees
- **Location:** `src/common/windows_ci_executor.cpp:168, 302`, `src/ci-vm-windows/executor.cpp:62-63`, `src/ci-vm-windows/guest_executor.cpp:23, 71`, `src/archive/tar.cpp:173`
- **Details:** Repositories containing symlinks or an empty archive tree hard-fail on Windows LPAC/HCS (while succeeding on Linux/macOS).
- **Fix:** Handle empty archive trees cleanly and provide clear diagnostics (or documented policy) for symlink entries.

### `CI-15` `[x]` `[P2]` macOS native runner recursively scans `/bin`, `/usr/bin`, and `Xcode.app` on every step
- **Location:** `src/ci-native-macos/main.cpp:241, 324` (`policy`)
- **Details:** Walks the entire `--toolchain` tree via `recursive_directory_iterator` on every step invocation to emit per-file setuid Seatbelt denials.
- **Fix:** Cache the setuid scan per daemon startup (or per toolchain mtime/fingerprint) instead of re-walking tens of thousands of Xcode files per step.

### `CI-16` `[x]` `[P2]` Hardcoded personal workstation drives/volumes and project names in runner code & scripts
- **Location:** `src/ci-native-macos/setup.inc:55-59`, `src/ci-vm-windows/storage.cpp:20`, `scripts/prepare-windows-vm-base.ps1:13-15`, `scripts/prepare-windows-vm-toolchain.ps1:13-17, 88`, `scripts/register-windows-vm-socket.ps1:8`, `scripts/setup-windows-hcs.ps1:19-23, 61`, `scripts/docs-web-screenshots.sh:43-52`, `.github/workflows/windows.yml:38-50`
- **Details:**
  - `/Volumes/S8T/tmp` and `/Volumes/PRO-BLADE/tmp` hardcoded in `setup.inc` and `docs-web-screenshots.sh`.
  - Host drive `V:` hardcoded in `storage.cpp` and Windows VM PowerShell scripts (forcing `.github/workflows/windows.yml` to mount a synthetic 24 GiB VHDX on `V:`).
  - Leftover `.orthomap-owner.json` check in `prepare-windows-vm-toolchain.ps1:88`.
  - Single hardcoded Windows Enterprise Evaluation `license.rtf` SHA-256 (`6b5d4b32...`) and WIM index 1 in `setup-windows-hcs.ps1:61`.
- **Fix:** Make work/image roots configurable via CLI/config with safe defaults, parameterize `-ImageIndex` and `-ExpectedLicenseSha256`, and remove unrelated project filenames.

### `CI-17` `[x]` `[P2]` Distro-neutral installer & tarball script rough edges
- **Location:** `packaging/install.sh:296`, `packaging/uninstall.sh:89`, `packaging/build-tarball.sh:20, 72-90`, `packaging/update-cli.sh:27-29, 62-75`
- **Details:** `install.sh` and `uninstall.sh` hardcode `ssh.service` without `sshd.service` fallback (breaking Fedora/RHEL/Arch); `build-tarball.sh` omits `ck-git-runner.service` and misstates `--client-only` contents; `update-cli.sh` builds `ckdocs` without installing it and lacks `$# -ge 2` guards before `shift 2`.
- **Fix:** Add `ssh.service` / `sshd.service` fallback, include `ck-git-runner.service`, install `ckdocs` alongside `ckgit` in `update-cli.sh`, and guard option shifts.

### `CI-18` `[x]` `[P2]` `Makefile` vs. `CMakeLists.txt` target/test/version divergence & workflow cleanups
- **Location:** `Makefile:192, 257-272`, `CMakeLists.txt:70, 131`, `.github/workflows/release.yml:84, 190`, `.ckgit/ci.yml:34`
- **Details:**
  - `Makefile` does not build `ckgit-macos-native` / `ckgit-macos-vm`; `CMakeLists.txt` omits 15/16 integration scripts, Linux `install()` rules, macOS `ckgit-macos-native` install, and git/`.ckgit/build-commit` version derivation.
  - `.github/workflows/release.yml:84` uploads `${{ runner.temp }}/dist/*` from inside a container instead of capturing container `$RUNNER_TEMP/dist`; line 190 omits the Windows `ck-git-runner` installer from release notes.
  - `.ckgit/ci.yml:34` still includes stale branch `windows-port-ci`.
- **Fix:** Align `CMakeLists.txt` version derivation and install targets, fix `release.yml` artifact upload path and release notes, and drop `windows-port-ci` from `.ckgit/ci.yml`.

### `CI-19` `[x]` `[P2]` `sweepCiArtifacts` leaves caches, attempt retries, and `.rejected` files unbounded
- **Location:** `src/common/ci_store.cpp:696, 725, 919, 1975-2163` (`sweepCiArtifacts`)
- **Details:** Persistent `ci_cache_root` directories, `ci/runs/.../attempt-<n>/` retry logs, `.rejected` spool/working files, and old releases are never pruned.
- **Fix:** Add bounded retention/pruning for attempt dirs, `.rejected` files, and optional cache TTL/quota (`WP6`).

---

## 4. HTTP Servers, Router, `ProjectIndex`, Dashboard & Markdown (`WEB-*`)

### `WEB-01` `[x]` `[P1]` Corrupted `200 OK` response on mid-stream read error in `ck-pagesd`
- **Location:** `src/pages-server/main.cpp:166-174` (`handle`), `src/common/site_file.cpp:92-107` (`streamSiteFile`), `src/common/tree_file.cpp:171-186`
- **Details:** If `read()` fails or the file shrinks after `200 OK` headers are written, `streamSiteFile` returns `false` and `handle()` appends a raw `HTTP/1.1 404 Not Found` response inside the active `200 OK` body.
- **Fix:** Track `bool headers_sent` in `handle()`; only send `404` when `!headers_sent`, otherwise close the socket immediately.

### `WEB-02` `[x]` `[P1]` Percent-encoded URLs fail with `400 Bad Request` on `ck-pagesd`
- **Location:** `src/common/http_request.cpp:57-65` (`isSafeTarget`), `src/common/http_router.cpp:20-24, 93-119`, `src/common/site_file.cpp:112-138`
- **Details:** `isSafeTarget()` falls back to dashboard `decodePathSegment()`, which rejects lowercase hex escapes (`%c3%a9`, `%2f`), percent-encoded unreserved bytes (`%7E`), and URLs combining `%`-encoding with valid sub-delims (`photo%20(1).png`), making `site_file.cpp:114`'s lowercase `hexNibble` dead code.
- **Fix:** Use a Pages-aware safe target check (or allow lowercase hex and URI sub-delims in `isSafeTarget` while keeping strict canonical validation inside `parseHttpRoute`).

### `WEB-03` `[x]` `[P1]` Broken directory / trailing-slash redirects on `ck-pagesd`
- **Location:** `src/pages-server/main.cpp:137-152` (`handle`), `src/common/site_file.cpp:18-34` (`splitSiteComponents`)
- **Details:** `/<project>` serves `index.html` with `200 OK` instead of redirecting to `/<project>/` (breaking all relative assets/links). `/<project>/sub` returns `404` when `sub/index.html` exists instead of redirecting to `/<project>/sub/`.
- **Fix:** Emit `308 Permanent Redirect` (or `301`) with `Location: /<project>/` and `/<project>/sub/` when the requested path resolves to a directory containing `index.html`.

### `WEB-04` `[x]` `[P1]` Broken immutable cache headers for `ckdocs` Mermaid SVGs in `ck-pagesd`
- **Location:** `src/pages-server/main.cpp:145-146` (`handle`) vs. `src/common/docs_site.cpp:3168`
- **Details:** `ck-pagesd` checks `path.find("assets/diagram-")`, whereas `ckdocs` writes content-hashed SVGs to `_ckdocs-mermaid/<sha256>.svg`. No `ckdocs` diagram ever gets `immutable`. (Also update stale comment at `pages-server/main.cpp:46-47`.)
- **Fix:** Match `_ckdocs-mermaid/` (and keep `assets/diagram-` for backward compatibility) when setting `public, max-age=31536000, immutable`.

### `WEB-05` `[x]` `[P1]` Case-sensitive MIME lookup in `ck-pagesd`
- **Location:** `src/common/site_file.cpp:42-63` (`pagesContentType`)
- **Details:** Does not lowercase the file extension (unlike `rawContentType` in `web/repository.cpp:226`), serving `.PNG`, `.JPG`, `.HTML`, `.SVG`, `.PDF` as `application/octet-stream`.
- **Fix:** Lowercase the extension before MIME table lookup.

### `WEB-06` `[x]` `[P1]` Header-read buffer overshoot causes false `400 Bad Request` on valid ~15–16 KiB headers
- **Location:** `src/server/main.cpp:1001-1008`, `src/pages-server/main.cpp:64-74`, `src/common/http_request.cpp:70-77`
- **Details:** Both servers read 1–4 KiB chunks while `size < 16384`, allowing the buffer to reach 17–20 KiB; `parseReadOnlyHttpRequest` checks `request.size() > 16384` *before* locating `\r\n\r\n`.
- **Fix:** Cap each `read()` to `kMaximumRequestBytes - buffer.size()` and validate header size up to `\r\n\r\n`.

### `WEB-07` `[x]` `[P1]` RFC 9110 `If-None-Match`, `304 Not Modified`, `405 Allow`, and `HTTP/1.0` issues
- **Location:** `src/pages-server/main.cpp:122-125, 153-161`, `src/server/main.cpp:817-818, 1024, 1107`, `src/common/web/dashboard.cpp:104-117`, `src/common/http_request.cpp:103, 174-176`
- **Details:**
  - `ck-pagesd` uses exact string equality for `If-None-Match` (fails on `*`, comma lists, `W/` weak ETags); `dashboard.cpp:etagMatches` lacks `W/` weak comparison; multiple `If-None-Match` header lines overwrite instead of combining.
  - `sendHttp` emits `Content-Length: 0` on `304 Not Modified`.
  - Neither server emits the required `Allow` header on `405 Method Not Allowed`.
  - `HTTP/1.0` requests are rejected with `400 Bad Request`.
- **Fix:** Share one RFC 9110-compliant `etagMatches` helper across both servers, combine multiple `If-None-Match` headers, omit `Content-Length` on `304`, add `Allow` on `405`, and accept `HTTP/1.0`.

### `WEB-08` `[x]` `[P1]` Dashboard auto-refresh disabled for JS-enabled browsers on all non-SSE pages
- **Location:** `src/common/web/layout.cpp:118-120` (`pageLayout`), `src/common/web_renderer.cpp:203`, `src/common/web/dashboard.cpp:240`, `src/server/main.cpp:1144`
- **Details:** `pageLayout` unconditionally wraps `<meta http-equiv="refresh">` inside `<noscript>`, disabling auto-refresh for JS-enabled browsers on `/`, `/project/<p>/ci`, multi-job runs, and `Pending` runs that have no SSE stream script.
- **Fix:** Only wrap `<meta http-equiv="refresh">` in `<noscript>` on pages that actually attach an active SSE live-log script; emit a bare `<meta http-equiv="refresh">` on all other auto-refreshing pages.

### `WEB-09` `[x]` `[P1]` `WebRepository::activity` crashes (`503`) on out-of-range commit timestamps
- **Location:** `src/common/web/repository.cpp:189-201` (`utcDate`, `activity`), `src/common/web/dashboard.cpp:370-371, 382-385`
- **Details:** Unbounded `tm_year` can insert empty key `""` into `data.counts`; `dashboard.cpp` calls `date.substr(5, 2)` → `std::out_of_range` → `503`.
- **Fix:** Guard `utcDate` identically to `project_index.cpp:utcDay` and skip empty date keys.

### `WEB-10` `[x]` `[P1]` Commit page returns `503` instead of truncating large `--stat` output
- **Location:** `src/common/web/repository.cpp:220` (`WebRepository::diff`), `src/common/web/dashboard.cpp:193` (`renderChangedFiles`)
- **Details:** `WebRepository::diff` passes `allow_truncation = !stat` (`false` when `stat == true`), throwing `503` when `--stat` exceeds 128 KiB even though `renderChangedFiles` handles `stat.output_truncated`.
- **Fix:** Pass `allow_truncation = true` for `--stat` as well.

### `WEB-11` `[x]` `[P1]` Detached `HEAD` bare repositories emit broken `heads/` URLs
- **Location:** `src/common/web_renderer.cpp:207, 214-215` (`renderProjectDetail`), `src/common/web/dashboard.cpp:228-231, 409`
- **Details:** When `project.valid_head` is true and `project.default_branch` is empty, links build `"heads/"` (invalid ref → 404).
- **Fix:** Guard with `!project.default_branch.empty()` (matching `layout.cpp:128`) and fall back to the resolved commit OID.

### `WEB-12` `[x]` `[P1]` Tag-only repos with non-commit tags permanently fail indexing; 500-ref cap evicts default branch
- **Location:** `src/common/project_index.cpp:231-240` (`readRefs`), `247-269, 710-713` (`readLastCommit`, `rebuild`)
- **Details:**
  - `git log --all` returns empty with exit 0 when tags point only to blobs/trees, throwing `"Git could not read the last commit"`.
  - `readLastCommit` scans `--all` (mismatching `fingerprint` and setting `history_truncated` falsely on default branch calendars).
  - Branches and tags share one 500-ref cap sorted by date, so >500 recent tags evict the default branch.
- **Fix:** Handle empty commit log on non-commit tags cleanly, scope `readLastCommit` to `refs/heads` + `refs/tags`, and reserve capacity for branches (always including `default_branch`) separately from tags.

### `WEB-13` `[x]` `[P1]` `blob`/`source` ETag collides across identical files at different paths
- **Location:** `src/common/web/dashboard.cpp:308-315, 345-351`
- **Details:** `blob`/`source` ETags omit `route.path`, so two identical files at different paths in the same commit share one ETag despite having different breadcrumbs, tree highlights, and relative Markdown links. Both `blob` and `commit` ETags also omit `pages_site_url` and daemon-version changes.
- **Fix:** Hash `route.path` (and layout/version fingerprint) into the `blob`/`source`/`commit` ETag.

### `WEB-14` `[x]` `[P2]` Router edge cases: slash-bearing release tags, `calendar`/`commits` branch names, `kTree` on files
- **Location:** `src/common/http_router.cpp:215-235, 275-293`, `src/common/web/dashboard.cpp:303-307`
- **Details:**
  - `releases/<tag>/<name>` splits at the *first* `/` and forbids `/` in tags, breaking `release/v1.0` or `pkg/v1.2.3`.
  - Branch names ending in `/XXXX/YY` (calendar) or containing `/before/<non-oid>` (commits/graph) return `404` without trailing `:`.
  - `/tree/<ref>:<file>` returns `404` instead of redirecting `302` to `blob` (symmetric with `blob` on a directory).
- **Fix:** Split `releases/<tag>/<name>` at the *last* `/` (validating `<tag>` with `isValidReleaseTag`), only strip valid date/OID suffixes in `calendar`/`commits`, and redirect `tree` on a regular file to `blob`.

### `WEB-15` `[x]` `[P2]` Control socket `EINTR`, `listProjects` loop guard, `--check` missing keys, `POST /cancel` refresh
- **Location:** `src/server/main.cpp:175-196, 238-257, 1116-1121`
- **Details:** `sendAll` treats `EINTR` as fatal; `listProjects` clears `error` without stopping on `increment(error)`; `--check` omits `pages_root`, `pages_http_port`, `pages_public_url`, and `ci_runner_labels`; `POST .../cancel` ignores `requestCiCancel()` return value and forces a full Git re-index even on nonexistent runs.
- **Fix:** Retry `EINTR` in `sendAll`, break on `increment` error, print Pages/CI keys in `effectiveConfig`, and return `404`/`409` when `requestCiCancel()` fails.

### `WEB-16` `[x]` `[P2]` Commit pagination off-by-one, negative/epoch-0 timestamps, indexing `200 OK`, error-page titles
- **Location:** `src/common/web/repository.cpp:182`, `src/common/web/history.cpp:77-78`, `src/common/display_format.cpp:23-24`, `src/common/web_renderer.cpp:46-47`, `src/common/web/dashboard.cpp:251-254, 406-424`, `src/common/web/ci.cpp:414-418`, `src/common/project_index.cpp:474-484`
- **Details:**
  - `skip + kCommitPageSize > kHistoryLimit` rejects `skip` in `[199951, 199999]` with `503`.
  - Pre-1970 (`int64_t < 0`) timestamps cast to `uint64_t` render as `"in the future"`; `epoch == 0` renders as `"none"`.
  - Indexing/empty repos return `200 OK` on nonexistent sub-routes; `403`/`405`/`413` error pages render `<h1>Content not found</h1>`.
  - `renderCiRunners` can duplicate `primary`; `refreshMetadata` never clears a stale `index_error` on subsequent success.
- **Fix:** Clamp `skip >= kHistoryLimit`, handle signed/zero epochs cleanly, return proper HTTP status/headings per code, deduplicate primary runner, and clear `index_error` on successful `refreshMetadata`.

### `WEB-17` `[x]` `[P2]` SSE `streamCiLog` O(N²) buffer shift, unbounded `\r` RAM, 64 MiB truncation & browser O(N²) replay
- **Location:** `src/server/main.cpp:908-928, 963, 979`, `src/common/web/ci.cpp:259-303, 353-358`, `src/common/web/style.hpp:90-91`
- **Details:**
  - `drainLines` calls `pending.erase(0, newline + 1)` per line (O(N²)); `\r`-only output grows `pending` unbounded; idle pings fire every 250ms; completion drain truncates at 64 MiB.
  - Browser JS clears SSR log (`x.textContent = ''`), replays the whole log from byte 0 with no `Last-Event-ID`, and uses `x.textContent += ...` per line (O(N²)).
  - `#ci-live-btn` is unstyled in `style.hpp`; `e.onerror` stays `"Reconnecting…"` forever even when `readyState === CLOSED`.
- **Fix:** Use cursor offset instead of `erase(0, ...)` and bound line length (flushing `\r` chunks), send SSE `id:` byte offsets + support `Last-Event-ID`, append `TextNode`s in batches in JS, style `#ci-live-btn`, and handle `EventSource.CLOSED`.

### `WEB-18` `[x]` `[P2]` Slow-loris header exhaustion, connection-queue drops & double open in `ck-pagesd`
- **Location:** `src/pages-server/main.cpp:64-74, 148, 166, 246-247, 282-292`
- **Details:** Per-`read()` 10s `SO_RCVTIMEO` allows 8 slow clients to hold all 8 workers indefinitely; `Connection: close` + 32-client queue can drop connections on 40-asset docs pages; every GET opens/stats the file twice (`inspectCurrentPage` + `streamCurrentPage`).
- **Fix:** Enforce a wall-clock total header deadline, raise queue limit / support HTTP/1.1 keep-alive, and combine inspect + stream into a single `openat` + `fstat`.

### `WEB-19` `[x]` `[P2]` `WebRepository::commits` 200k-commit walk & per-request redundant work
- **Location:** `src/common/web/repository.cpp:78, 174-184`, `src/common/project_index.cpp:599-640, 694-768`, `src/server/main.cpp:996-997`, `src/common/web/tree.cpp:107`
- **Details:** Every commit-page click runs `git rev-list --max-count=200001` with `core.commitGraph=false`; `handleHttpClient` reads runtime version files on every request (including `304`/raw/SSE); `renderFileTree` calls `parseHttpRoute()` up to 5,000 times per render.
- **Fix:** Walk directly from `<cursor>` (`git log --max-count=51 <cursor>^` / date cursor) without scanning 200k commits, cache runtime status with a short TTL or read only when rendering HTML layouts, and build tree URLs directly without round-tripping `parseHttpRoute`.

### `WEB-20` `[x]` `[P2]` Markdown: unclosed `<!--` leaks across blocks; CommonMark code spans break on `\`
- **Location:** `src/common/markdown.cpp:882-889, 1098, 1886-1934, 2101, 2159-2285`
- **Details:** Unclosed `<!--` stays open on `Renderer::comment_open_` and deletes all subsequent blocks. `find()` treats `\` before `` ` `` as an escape, breaking `` `foo\` ``. Emphasis, strikethrough, and link scans don't skip inline code spans.
- **Fix:** Scope HTML comment state per block, follow CommonMark verbatim code-span scanning (no backslash escapes inside backticks), and skip code spans during inline delimiter matching.
- **Later:** this fix did not hold in every case. The reader was replaced by one that follows CommonMark's algorithm (`fb8fb41`).

### `WEB-21` `[x]` `[P2]` Markdown: container colon count ignored, `<details>` fence indentation, `?` in relative links, `<a>` in `<label>`
- **Location:** `src/common/markdown.cpp:163, 587-605, 1501-1518, 1565, 1636, 1957-1960`
- **Details:** `:::` prematurely closes an outer `::::` container; `detailsEnd` ignores `indentation <= 3` for fence closers; `linkTarget` drops relative links with `?`; `::: tabs` permits `<a>` inside `<label>`.
- **Fix:** Check `colons >= open_colons`, enforce `<= 3` leading spaces in `detailsEnd`, allow query strings in relative links where safe, and set `allow_links=false` for tab `<label>` text.
- **Later:** this fix did not hold in every case; see `WEB-20`.

### `WEB-22` `[x]` `[P2]` Highlighter: interpolation closer mismatch & `#include "http://..."` cut by `//`
- **Location:** `src/common/highlight.cpp:332-337` (`tokenizeCFamily`), `1351-1360` (`Generic::punctuation`)
- **Details:** `Generic::punctuation` resumes interpolated strings on any `)`/`]`/`}` regardless of opening delimiter; `tokenizeCFamily` splits `#include`/`#define` at `//` inside string literals.
- **Fix:** Match closing delimiter against `x_.interpolation` and ignore `//` inside quoted strings on preprocessor lines.

### `WEB-23` `[x]` `[P2]` Dashboard UI polish & consistency issues
- **Location:** `src/common/web/ci.cpp:106, 205-207, 372-373`, `src/common/web/history.cpp:17, 32, 134-135`, `src/common/web/dashboard.cpp:165-175, 200`, `src/server/main.cpp:792`
- **Details:**
  - Commit SHAs in CI Runs and Releases tables and tag names in Releases are plain text instead of links.
  - Calendar year-strip prints `"1 commits"` (singular grammar).
  - Commit graph switches mid-table from SVG to text when exceeding 128 lanes.
  - Diff highlighting resets per line (losing multi-line comment/string state); `renderChangedFiles` uses `find(" | ")` instead of `rfind(" | ")`.
  - CI Cancel button has no visual "Cancel requested" feedback or confirmation.
  - External `https://` README badges/images are rendered as `<img>` by `markdown.cpp` but blocked by `img-src 'self'` CSP with no fallback indicator.
- **Fix:** Link commit SHAs and tags, fix singular/plural text, scan max lanes before rendering graph table, carry highlighter state across contiguous diff lines, use `rfind(" | ")`, and show cancel-requested state.

---

## 5. Client CLI, Admin CLI, SSH Shell, Receive Hook & Portability (`CLI-*`)

### `CLI-01` `[x]` `[P1]` `ckgit create` / `publish` fail on slash-bearing branches (`feature/foo`)
- **Location:** `src/common/ssh_command.cpp:23-25, 81`, `src/client/main.cpp:1299, 1384` vs. `src/client/default_branch.inc:71-76`
- **Details:** `allowedBareTokenCharacter` rejects `/` in `ckgit-rpc` tokens, so publishing or creating a project checked out on `feature/foo` fails remotely with exit 126.
- **Fix:** Allow validated branch names containing `/` in `ssh_command.cpp` (or pass encoded ref tokens consistently across `create`, `publish`, and `default-branch`).

### `CLI-02` `[x]` `[P1]` Pervasive Windows UTF-8 path corruption and missing console UTF-8 / VT mode
- **Location:** `src/client/main.cpp:65-69, 111-127, 227, 564-566, 696, 757, 793-865, 1062, 1178-1282, 1602-1862, 2109-2360, 2707-2775, 2915`, `src/client/{discovery,incoming,ci,open,setup_doctor}.inc`
- **Details:**
  - `wmain` converts `argv` to UTF-8, yet client handlers construct `std::filesystem::path` from narrow UTF-8 `std::string` without `ckgit::pathFromUtf8` and serialize with `.string()` (ACP) instead of `ckgit::pathToUtf8`, breaking non-ASCII Windows paths (`reportedPathForRegistration`, `IncomingIdentity::verify`, `setupCommand`).
  - `setenv`/`unsetenv` uses `_wputenv_s` while `IncomingGitEnvironment` reads ACP `std::getenv`.
  - `TransferSshGuard` sets `GIT_SSH_COMMAND="ssh ..."` (resolving MSYS2 `ssh.exe`), while `controlRpc`/`doctor` use `PATH` (`System32\OpenSSH\ssh.exe`), splitting SSH agents/configs.
  - `wmain` never enables `SetConsoleOutputCP(CP_UTF8)` or `ENABLE_VIRTUAL_TERMINAL_PROCESSING` (mojibake + raw ANSI codes in `conhost`).
  - `samePath` uses case-sensitive `lexically_normal()` (breaks Windows drive-letter case and macOS APFS `/var` vs `/private/var`).
  - `cloneCommand` emits POSIX single-quote escaping on Windows; `setup_doctor.inc` prints POSIX `0600` / `~/.ssh/config` on Windows.
- **Fix:** Convert all `fs::path` boundaries in `src/client/` to `pathFromUtf8`/`pathToUtf8`, enable `CP_UTF8` and VT processing in `wmain`, resolve absolute `ssh.exe` path for `GIT_SSH_COMMAND`, and use `fs::equivalent` / case-aware normalization in `samePath`.

### `CLI-03` `[x]` `[P1]` `ck-git-shell` hardcodes `/usr/bin/git-{upload,receive}-pack`
- **Location:** `src/ssh-dispatcher/main.cpp:104-106, 109, 114-116, 153-155`
- **Details:** Fails on macOS, BSD, NixOS, and custom prefixes; `PATH=/usr/bin:/bin` excludes Homebrew/local paths; `TMPDIR` is forwarded unvalidated.
- **Fix:** Add `--git-exec-path` (or `--git-upload-pack` / `--git-receive-pack`) option with build-time/runtime detection, and validate forwarded `TMPDIR`.

### `CLI-04` `[x]` `[P1]` `receive-hook` aborts all refs on `refs/notes/*` or non-ASCII refs & skips tag cleanup when CI disabled
- **Location:** `src/receive-hook/main.cpp:32-46, 105, 110-142, 174-182`
- **Details:** `isAllowedRef` rejects non-`heads`/`tags` refs and non-ASCII UTF-8 names, aborting event logging, CI enqueue, and dashboard refresh for every ref in the push. One ref's enqueue error aborts all remaining refs; disabling CI skips `removeCiRelease` on tag deletion; `isObjectId` accepts uppercase hex unlike `validation.cpp`.
- **Fix:** Ignore (rather than abort on) non-branch/tag refs, handle UTF-8 ref names, isolate per-ref `try/catch`, run `removeCiRelease` independently of CI enabled state, and reuse `isValidObjectId`.

### `CLI-05` `[x]` `[P1]` `ckgit-admin ci log --follow` reprints the entire final step & skips tail bytes
- **Location:** `src/admin/main.cpp:537-572, 1021`
- **Details:** Non-follow shows `steps.size() - 1` instead of the running step; `--follow` drops unread tail bytes on step transitions and reprints the entire last step from byte 0 when the run finishes (`target` flips from `N` to `N-1`). `std::stoul` ignores trailing garbage (`"1abc"`).
- **Fix:** Drain the current step file to EOF before advancing, track the last rendered step across terminal transition, and use strict integer parsing.

### `CLI-06` `[x]` `[P1]` `ckgit-admin` global `--help`/`--version` hijack & silent invalid-input bugs
- **Location:** `src/admin/main.cpp:192, 420-450, 463-480, 657-686, 731, 845-849, 1007-1031, 1092-1102`
- **Details:**
  - Scanning all `argv` for `--help`/`--version` hijacks delegated `ckgit-macos-native`/`ckgit-macos-vm` subcommands and values after `--`.
  - `runner enable`/`disable` silently create a nonexistent runner record; extra positional args and mismatched options (`--public-key`/`--shell` on `runner list`) are silently ignored.
  - `ci enable`/`disable` don't verify project existence or nudge `control_socket`.
  - `removeProject` prompts before checking if the repo exists, lacks `--pages-root`, and swallows errors from `removeProjectCi` / `removeProjectPages`.
  - `readPublicKeyFile` has a symlink TOCTOU race (no `O_NOFOLLOW`).
  - `recoveryCommand:192` prints `"Original Git config stays in the backup"` during `restore-project`.
- **Fix:** Scope `--help`/`--version` to leading flags, validate project/runner existence and extra args strictly, open key files with `O_NOFOLLOW`, and surface cleanup errors.

### `CLI-07` `[x]` `[P1]` Fixed `.NAME.tar.partial` download temp file causes concurrent clobbering
- **Location:** `src/client/main.cpp:2672-2694` (`installVerifiedDownload`)
- **Details:** Uses a fixed `.NAME.tar.partial` path with `std::ofstream(trunc)` (no `O_EXCL`/`O_NOFOLLOW`, no unique suffix), so concurrent downloads overwrite each other after SHA-256 verification.
- **Fix:** Create unique temporary files with `O_CREAT | O_EXCL | O_NOFOLLOW` (or Windows `CREATE_NEW`) and atomic rename.

### `CLI-08` `[x]` `[P1]` Client HTTP helper (`fetchHttpBody`, `probeDashboard`) `EINTR`, `SIGPIPE`, and buffer bugs
- **Location:** `src/client/main.cpp:2281, 2288, 2587-2635`, `src/common/process.cpp:121-128`
- **Details:** No `EINTR` retry on socket read/write; `MSG_NOSIGNAL`/`SO_NOSIGPIPE` omitted so early close under `--dashboard-url` kills `ckgit` via `SIGPIPE`; `buffer.size() > 16384` checked before `\r\n\r\n`; buffers entire download in RAM; rejects `HTTP/1.0 200`.
- **Fix:** Retry `EINTR`, suppress `SIGPIPE`, stream download body straight to temp file while computing SHA-256 incrementally, and accept `HTTP/1.0 200 `.

### `CLI-09` `[x]` `[P1]` Project names starting with `-` broken across client & admin CLIs
- **Location:** `src/common/validation.cpp:46-68`, `src/common/cli_help.cpp:754-761`, `src/client/main.cpp:1286, 2114, 2708, 2768`, `src/admin/main.cpp:227, 302, 380, 711, 872, 984`
- **Details:** `projectNameError` permits leading `-` (and also allows Windows-illegal trailing dots `foo.` and `con.txt`/`nul.1`), yet most client and admin subcommands fail to handle `--` before `-*` project names.
- **Fix:** Either disallow leading `-`, trailing `.`, and Windows reserved basenames in `projectNameError` (recommended for new projects) and consistently support `--` across all client/admin subcommands.

### `CLI-10` `[x]` `[P1]` `control_transport_posix.cpp`: `EAGAIN` on busy Unix socket & unguarded `MSG_NOSIGNAL`
- **Location:** `src/common/control_transport_posix.cpp:48, 92-95`
- **Details:** Non-blocking `connect()` on Linux `AF_UNIX` returns `EAGAIN` (not `EINPROGRESS`) when the listen backlog is full, throwing immediately; `MSG_NOSIGNAL` is used without `#ifdef` / `SO_NOSIGPIPE` guard for macOS/BSD.
- **Fix:** Treat `EAGAIN` identically to `EINPROGRESS` with bounded retry/poll, and guard `MSG_NOSIGNAL` / set `SO_NOSIGPIPE`.

### `CLI-11` `[x]` `[P2]` Client command bugs: trailing slash in `clone`, `web` exit code, `incoming` truncation, `ci show`/`log`/`lint`
- **Location:** `src/client/main.cpp:1203, 2453-2456`, `src/client/incoming.inc:321`, `src/client/ci.inc:463, 651-684, 846-867`, `src/client/open.inc:45-52, 94`
- **Details:**
  - `ckgit clone proj /tmp/proj/` fails because `parent_path()` returns `/tmp/proj`.
  - `webCommand` exits `0` when SSH unexpectedly exits `0` during tunnel loop.
  - `incomingOne` treats `output_truncated` on `git fetch` as failure even with exit `0`.
  - `ciShowCommand` hides the running step against older servers without `ci-jobs`.
  - `ci log RUN --follow` fails immediately on `Pending` runs (`nolog`) instead of waiting for step 0.
  - `readLintWorkflow` fails on CRLF and mistakes `git` timeout for missing `.ckgit/ci.yml`.
  - `openPagePath` overwrites `error` on second `weakly_canonical`.
- **Fix:** Normalize trailing slashes in `clone`, return non-zero on unexpected tunnel exit, handle `output_truncated` and `Pending` wait cleanly, strip `\r` in `readLintWorkflow`, and check both `weakly_canonical` calls.

### `CLI-12` `[x]` `[P2]` `cli_help.cpp` parser, help text, dead fallbacks, and zsh completion defects
- **Location:** `src/common/cli_help.cpp:119, 225, 483-552, 670-686, 712-726`, `src/client/main.cpp:1180-1873`
- **Details:**
  - Help text (`cli_help.cpp:225`) advertises nonexistent `ckgit-admin` `rerun`/`trigger`/`secrets` commands.
  - Valued options before a subcommand unconditionally skip the next token (`ckgit ci --project status` gives misleading error).
  - Duplicate non-repeatable options (`--config a --config b`) are silently forwarded; `doctor --timeout` lacks numeric range validation.
  - Zsh completion always invokes `_files` even for `--*` options; `ckgit help ci <TAB>` suggests flags.
  - Stale fallback usage strings in `src/client/main.cpp:1180-1873` falsely show `--config` as required.
- **Fix:** Fix subcommand option scanning, reject duplicate single-value flags, validate `--timeout` as `{1, 60}`, fix zsh completion, align help text with real commands, and delete dead fallback usage strings.

### `CLI-13` `[x]` `[P2]` `validation.cpp` branch-name gaps & four divergent SSH target validators
- **Location:** `src/common/validation.cpp:10-22, 101-129`, `src/common/client_config.cpp:45-62`, `src/common/cli_help.cpp:406-418`, `src/client/main.cpp:2186-2199`
- **Details:** `isValidBranchName` misses bare `"@"` and leading-dot components (`.foo`, `a/.b`); four separate SSH target validators disagree slightly.
- **Fix:** Tighten `isValidBranchName` and consolidate SSH target validation into one shared helper in `validation.cpp`.

### `CLI-14` `[x]` `[P2]` POSIX & Windows process-spawning edge cases (`process.cpp`, `process_windows.cpp`)
- **Location:** `src/common/process.cpp:36, 221, 266, 343-355, 381-382, 393`, `src/common/process_windows.cpp:151, 518, 583, 621`
- **Details:**
  - POSIX `runProcess` timeout `waitpid` does not retry `EINTR` (can leak zombie and return exit `0`); `runProcess`/`spawnAttachedProcess` don't reject embedded `\0` in args; `ManagedProcess` lacks `CLOEXEC` and reports exit `0` on `ECHILD`; `active_children` drops tracking above 16 children.
  - Windows `DuplicateHandle` in `runProcessImpl`/`execProcess`/`ProcessStream` fails when run detached/headless (`GetStdHandle == NULL/INVALID_HANDLE_VALUE`); line 583 is unreachable dead code.
- **Fix:** Retry `EINTR` on `waitpid`, reject embedded `\0` uniformly, fallback to `NUL` when Windows std handles are absent, and remove dead code.

---

## 6. `ckdocs` Static Site Generator Bugs, UX & Accessibility (`CKD-*`)

### `CKD-01` `[x]` `[P1]` Standalone `site.selector.links[].icon` is never copied and breaks on nested pages
- **Location:** `src/common/docs_site.cpp:2455, 2643-2656, 3149-3151`
- **Details:** `renderSite()` never calls `addAsset()` for standalone `selector.links[].icon` (only `buildDocsPortal()` does), and `renderStandaloneSiteSelector()` emits raw `link.icon` instead of `relativeUrl(from_dir, icon_output)`.
- **Fix:** Register standalone selector icons via `addAsset()` and render their `relativeUrl`.

### `CKD-02` `[x]` `[P1]` Empty 220px left sidebar column on `sidebar: false` / unlisted pages at `>=1180px`
- **Location:** `src/common/docs_site.cpp:2501-2528`, `include/ckgit/docs_theme.hpp:163-172`
- **Details:** When a page has no sidebar nav (`sidebar: false` or unlisted) but has `toc: true`, `kDocsUiScript` moves `nav.outline` out of `aside.sidebar` into column 3 and adds `.has-outline`, leaving an empty 220px `<aside class="sidebar"></aside>` in column 1.
- **Fix:** Remove or collapse `aside.sidebar` (or omit `.sidebar` grid column) when `aside.sidebar` has no remaining child elements after moving `nav.outline`.

### `CKD-03` `[x]` `[P1]` Mermaid expanded-dialog zoom clips top/left edges & breaks `100%` fit reset
- **Location:** `include/ckgit/docs_theme.hpp:97, 198-212`
- **Details:** `.diagram-dialog picture` uses flexbox `align-items:center; justify-content:center; overflow:auto`, which clips the top and left edges out of the scrollable area when zoomed past `100%`. Clicking `100%` sets `img.style.height='auto'`, breaking fit-to-viewport on tall diagrams. Zoom buttons also lack `aria-label`, `title`, and `DocsUiText` localization.
- **Fix:** Use `margin: auto` on the `<img>` inside a non-centering scroll container (or `safe center`), restore `height: 100%; width: auto; object-fit: contain` when scale == `100%`, and localize button labels.

### `CKD-04` `[x]` `[P1]` `ckdocs serve` live-reload `swap()` leaks listeners and breaks `Ctrl+K` / `Escape`
- **Location:** `src/ckdocs/main.cpp:446-462`
- **Details:** Replacing `document.body` and re-running inline `<script>` blocks attaches duplicate `document`/`window` listeners on every hot reload without detaching old ones; also fails to update `<html lang>`/`dir` and `<head>` meta tags.
- **Fix:** Use an `AbortController` (stored on `window.__ckdocsAbort`) torn down before re-executing scripts on `swap()`, and sync `<html lang>`/`dir` and `<title>`.

### `CKD-05` `[x]` `[P1]` `ckdocs serve` file watcher misses `favicon`, selector icons, external i18n trees, and `--ref-tree`
- **Location:** `src/ckdocs/main.cpp:853-860`
- **Details:** Single-site watch omits `config.favicon`, `selector.links[].icon`, and `i18n.locales[].source` outside `model->source`; portal mode omits `--ref-tree REF=DIR` paths.
- **Fix:** Add all referenced asset files, locale source trees, and `--ref-tree` directories to the watch set.

### `CKD-06` `[x]` `[P1]` Search index links unencoded; landing pages unsearchable by title; O(N²) truncation
- **Location:** `include/ckgit/docs_theme.hpp:238-324`, `src/common/docs_site.cpp:2875-2893, 3361, 3374-3379`
- **Details:**
  - `page.output` and `s.anchor` are concatenated raw into `link.href` (breaks on spaces/`%`/`#`/`?`).
  - Line 296 skips pages without `description`/`tags`/`sections` (e.g., landing pages), making them unsearchable by title.
  - Pressing `Enter` on a same-page `#anchor` result leaves the search dropdown open.
  - No empty-results or `fetch()` error feedback (`file://` CORS), and missing `role="listbox"` / `aria-live`.
  - `buildSearchIndexJson()` re-serializes the full multi-MiB JSON on every trim iteration (O(N²)).
- **Fix:** Percent-encode output/anchor paths, allow title-only matching on landing pages, close dropdown on same-page `Enter`, show "No results" / fetch error state with ARIA roles, and track serialized byte size incrementally.

### `CKD-07` `[x]` `[P1]` i18n `hreflang` URLs broken in portals & `fallback: false` + explicit `nav` fatal trap
- **Location:** `src/common/docs_site.cpp:1503-1518, 2338-2354`
- **Details:** `renderAlternates()` reads `root.config.url` instead of `portal->portal->config.url` (degrading to relative URLs or double-prefixing `<id>/`). Locales with `fallback: false` inheriting explicit default `nav:` throw a fatal `siteError` on untranslated entries instead of pruning them.
- **Fix:** Resolve canonical base URL from the portal config when inside a portal, and skip untranslated nav entries cleanly when `fallback: false`.

### `CKD-08` `[x]` `[P2]` Output path collision gaps & duplicate `nav:` entries silently corrupt reading order
- **Location:** `src/common/docs_site.cpp:806-825, 2569, 3128-3130, 3488, 3568-3574`
- **Details:** `slug: /site-index` is silently overwritten by the generated `site-index.html`; `placeAsset()` skips `search-index.json`/`site-index.html` collision checks inside portals (`!prefix.empty()`); duplicate pages in `nav:` break `findTrail()`, prev/next links, and duplicate `llms.txt` entries.
- **Fix:** Reserve `site-index.html`/`search-index.json` regardless of `prefix`, and emit a warning/error on duplicate `nav:` page references.

### `CKD-09` `[x]` `[P2]` `ckdocs` CLI accepts `--strict` on `serve` and `check` despite usage docs
- **Location:** `src/ckdocs/main.cpp:138-139, 247-248`
- **Details:** `parseOptions()` never rejects `--strict` for `serve`/`check`, causing warnings to crash `ckdocs serve`.
- **Fix:** Restrict `--strict` to `build` (or explicitly document and handle it on `check` while rejecting it on `serve`).

### `CKD-10` `[x]` `[P2]` Protocol-relative URLs (`//evil.example`) allowed in Mermaid links
- **Location:** `src/ckdocs/mermaid.cpp:15-23` (`safeDiagramLink`)
- **Details:** Returns `true` when `colon == npos` without checking `!target.starts_with("//")` (unlike `renderHome()` at `docs_site.cpp:2212`).
- **Fix:** Reject targets starting with `//` in `safeDiagramLink`.

### `CKD-11` `[x]` `[P2]` `llms.txt` / `.html.md` omits tag/translation links and double-renders every page
- **Location:** `src/common/docs_site.cpp:2269-2284, 3387-3401, 3509-3524`
- **Details:** `markdownPageLinks()` omits `tags/*.html` and portal translation pages; `renderSite()` parses and renders every page's Markdown twice when `llms: true` even when the page has no Mermaid diagrams.
- **Fix:** Include tag/translation pages in `markdownPageLinks()` and skip the second render pass when a page contains zero Mermaid blocks.

### `CKD-12` `[x]` `[P2]` Header popups ignore Escape/outside-click; RTL CSS missing for 0.11.0 layout
- **Location:** `include/ckgit/docs_theme.hpp:117, 142`
- **Details:** `kDocsUiScript` only closes `.tab-menu` on Escape/outside-click, leaving `.site-select`, `.lang-select`, and `.theme-picker` open. `[dir=rtl]` lacks rules for `.page.has-outline>.outline`, `.heading-anchor`, `.diagram-tools`, `.theme-options`, and `.site-select ul`.
- **Fix:** Close all header `<details>` menus on Escape/outside-click and add logical/RTL CSS properties.

### `CKD-13` `[x]` `[P2]` Scrollspy bottom-section edge case, heading anchors on `h5`/`h6` & touch, and site-specific CSS leak
- **Location:** `include/ckgit/docs_theme.hpp:57, 126-128, 180-193`
- **Details:**
  - `spy()` cannot highlight short final sections at page bottom and omits `aria-current="location"`.
  - Heading anchors skip `h5`/`h6`, stay `opacity: 0` on touch devices, and use bare heading text as `aria-label`.
  - Line 57 hardcodes `article img[src*="images/web-"]` (specific to `ck-git-hosting`'s own docs) inside the generic `ckdocs` theme.
- **Fix:** Highlight last heading when scrolled to bottom, set `aria-current="location"`, support `h5`/`h6` and `@media (hover: none)` visibility, prefix `aria-label` with `"Permalink: "`, and move the `images/web-` rule into `ck-git-hosting`'s custom stylesheet.

### `CKD-14` `[x]` `[P2]` This repo's `ckdocs.yml` icon & `docs/ck-git-hosting.yml` duplicate `nav:` entries
- **Location:** `ckdocs.yml:31`, `docs/ck-git-hosting.yml:31-32, 40-41`
- **Details:** `ckdocs.yml` sets `ck-git-hosting.svg` as the `ckdocs` site icon instead of `docs/ckdocs/images/ckdocs.svg`. `docs/ck-git-hosting.yml` lists `runner-setup.md` and `runner-windows.md` under both `Server` and `CI`, breaking prev/next navigation and duplicating `llms.txt` entries.
- **Fix:** Point `ckdocs.yml:31` at `docs/ckdocs/images/ckdocs.svg` and list each runner doc once in `docs/ck-git-hosting.yml`.

### `CKD-15` `[x]` `[P3]` `docs/ckdocs/pages.md` typo & outdated `ckdocs` docs
- **Location:** `docs/ckdocs/pages.md:12`, `docs/ckdocs/appearance.md:11, 96-98`, `docs/ckdocs/front-matter.md:188-190`, `docs/ckdocs/portals.md:59-67`, `docs/ckdocs/search.md:15`, `docs/ckdocs/limits.md:59-68`, `docs/ckdocs/getting-started.md:10-15`
- **Details:** Typo `"for tracked instance"`; `appearance.md` omits 3-column sticky outline, scrollspy, `#` permalinks, and Mermaid zoom controls; `portals.md` omits standalone `site.selector`; `search.md` says script is `<3 KiB` (actually ~4.8 KiB); `limits.md` omits per-diagram Mermaid limits (`64 KiB`, `1024` lines, `4 MiB`, `100k × 100k` px); `getting-started.md` omits Windows `ckdocs.exe` packages and CMake 3.24+ source prerequisite.
- **Fix:** Update all `docs/ckdocs/` pages to match `0.11.0+` behavior accurately.

---

## 7. Documentation Drift, Contradictions & Onboarding Friction (`DOC-*`)

### `DOC-01` `[x]` `[P1]` `README.md` falsely advertises `?diff=split` (returns `404`) and `cgroups`
- **Location:** `README.md:19, 21` vs. `src/common/web/dashboard.cpp:121`, `src/common/http_router.cpp:125`, `src/common/ci_runner.cpp`
- **Details:** Side-by-side diff is a pure-CSS checkbox (`#diff-split`), not `?diff=split` (any `?` returns `404`). Linux CI uses namespaces + `RLIMIT_CORE`/`RLIMIT_FSIZE`, with zero `cgroup` usage.
- **Fix:** Correct both claims in `README.md`.

### `DOC-02` `[x]` `[P1]` `docs/operations/releases.md` instructs `git push origin :refs/tags/...` which fails
- **Location:** `docs/operations/releases.md:28-29` vs. `src/common/repository_store.cpp:144`
- **Details:** Uses `origin` instead of `ckgit` and instructs remote tag deletion, which `receive.denyDeletes=true` blocks on every hosted repo.
- **Fix:** Document the real remote name (`ckgit`) and the actual admin procedure for deleting a tag/release.

### `DOC-03` `[x]` `[P1]` `docs/operations/06-ci-yml-reference.md` falsely claims `>` and `|-`/`|+` YAML scalars are rejected
- **Location:** `docs/operations/06-ci-yml-reference.md:90-95` vs. `src/common/yaml_subset.cpp:197-198, 249`
- **Details:** `yaml_subset.cpp` explicitly supports `|`, `|-`, `|+`, `>`, `>-`, `>+`.
- **Fix:** Update the YAML subset table to accurately reflect supported block scalar styles.

### `DOC-04` `[x]` `[P2]` Overstated "zero-JS" and "GET+HEAD only / no HTTP writes" claims
- **Location:** `README.md:5, 21`, `docs/_portal.md:3`, `docs/reference/dashboard.md:71-72`, `docs/operations/manage-projects.md:51-53`
- **Details:** Contradicts loopback `POST /project/<id>/ci/<run>/cancel` and the optional nonce-scoped SSE script for live CI log streaming (`docs/guides/watch-ci.md`).
- **Fix:** State clearly: read-only on LAN (`GET`/`HEAD`, no JS required), with one loopback-only `POST` cancel action and optional nonce-scoped SSE live log tailing.

### `DOC-05` `[x]` `[P2]` `docs/reference/dashboard.md` still claims 5 highlighted languages (actually 73)
- **Location:** `docs/reference/dashboard.md:43-44`
- **Fix:** Update to 73 languages (matching `src/common/highlight.cpp` and `docs/ckdocs/code.md`).

### `DOC-06` `[x]` `[P2]` Pre-release placeholder text & self-contradiction in release/deploy docs
- **Location:** `docs/operations/05-releases-and-deploy.md:102, 258-261`, `docs/operations/02-packages-and-releases.md:112, 145-146, 165-167`
- **Details:** Claims *"No release has shipped yet"*, *"There is no such timer today"* (contradicting lines 135–143 of the same file), *"Until the first release only `--HEAD` installs succeed"*, *"the two package roots"* (actually 4 packages), and omits CMake 3.24+ from build prerequisites.
- **Fix:** Remove pre-release placeholders, reconcile timer docs, update package count to 4, and add real version/config upgrade history.

### `DOC-07` `[x]` `[P2]` Outdated `.ckgit/ci.yml` example and outdated macOS/Windows runner notes
- **Location:** `docs/reference/ci-examples.md:71-109`, `docs/operations/ci-runner.md:164-165`, `docs/reference/ci-runtime.md:19-20, 86, 141-147`
- **Details:** `ci-examples.md` still shows a v1 single-job `.ckgit/ci.yml`; `ci-runner.md` and `ci-runtime.md` omit `macos-native` and Windows LPAC/HCS backends, omit v2 `shell:`, and say *"five built-in defaults"* above an 11-variable table.
- **Fix:** Sync examples and runtime reference with current v2 `.ckgit/ci.yml` and all supported runner backends.

### `DOC-08` `[x]` `[P2]` Missing `server.ini` keys and CLI subcommands in reference docs
- **Location:** `docs/operations/ci-runner.md:33-57`, `docs/reference/commands.md:18, 46-50, 77-78`
- **Details:** `ci-runner.md` omits `ci_runner_labels`; `commands.md` omits `ckgit setup` options (`--scan-root`, `--git-program`, `--ssh-program`, `--config`), `--job NAME` on `ckgit ci`, `ck-git-runner check`, `ckgit-admin ci dependencies`, and `ckgit-admin runner macos-native`.
- **Fix:** Add all missing keys and subcommands to the reference tables.

### `DOC-09` `[x]` `[P2]` Dangling `§` section numbers and stale internal cross-references
- **Location:** `docs/operations/06-ci-yml-reference.md:30, 129, 429-433`, `docs/reference/ci-runtime.md:57, 158`, `docs/reference/ci-examples.md:85`, `docs/operations/04-ci-cd.md:89, 93`, `docs/operations/01-installation.md:82`, `docs/operations/releases.md:82-84`, `docs/operations/pages-hosting.md:33`
- **Details:** Leftover `§2`/`§4`/`§6`/`§7`/`§8`/`§10` pointers, broken `"See below."` pointers, mismatched `[04-ci-cd.md](ci-runner.md#...)` label, wrong release-deploy link, and raw C++ symbol `kMaximumPagesSiteBytes` instead of `"8 GiB"`.
- **Fix:** Replace all `§` numbers and stale pointers with real Markdown links and human-readable units.

### `DOC-10` `[x]` `[P2]` `docs/reference/build-and-test.md` buries build instructions under 320 lines of dated logs
- **Location:** `docs/reference/build-and-test.md:6-327`, `docs/operations/ci-remote-runners.md:95-180, 231-249`
- **Details:** Basic `## Compile and test` doesn't start until line 328, buried beneath dated October/November 2026 qualification logs and expired CI artifact hashes.
- **Fix:** Move build/test instructions to the top of `build-and-test.md` and archive historical validation logs under `validation/` or a separate appendix.

### `DOC-11` `[x]` `[P2]` Hardcoded personal machine paths in public runner docs
- **Location:** `docs/operations/runner-macos-native.md:30-31, 40-53`, `docs/operations/runner-macos-development.md:69-76, 134-155, 165`, `docs/operations/runner-windows.md:28-29, 55-76`
- **Details:** `/Volumes/S8T/tmp`, `/Volumes/PRO-BLADE/tmp`, `ORTHOMAP_OPENMVS_BIN`, and `V:` appear in public docs as requirements/defaults without clarifying generic paths.
- **Fix:** Use neutral example paths (aligned with `CI-16`) and clearly mark platform-specific requirements.

### `DOC-12` `[x]` `[P3]` Missing end-user onboarding & operations guides
- **Details:** No single end-to-end "Quickstart: zero to server + `~/.ssh/config` + first push + dashboard" page; no troubleshooting guide (SSH keys, `denyDeletes`, diverged branches, `ck-pagesd` inactive condition, `file://` search); no reverse-proxy TLS / LAN exposure guide; no operator documentation for `ckgit-admin ci dependencies`.
- **Fix:** Add a Quickstart guide, a Troubleshooting guide, a Reverse-Proxy / TLS section (paired with `FEAT-09`), and document `ci dependencies` status clearly.

---

## 8. High-Value New Features & `v1.0` Roadmap Additions (`FEAT-*`)

*(Cross-referenced with `docs/planning/15-v1.0-work-packages.md`)*

| ID | Status | Area | Feature | Notes / Reference |
|---|---|---|---|---|
| `FEAT-01` | `[x]` | Web Dashboard | **Per-file commit history** (`/project/<id>/history/<ref>:<path>`) | `15-v1.0-work-packages.md` WP1 |
| `FEAT-02` | `[x]` | Web Dashboard | **File blame view** (`/project/<id>/blame/<ref>:<path>`) | `15-v1.0-work-packages.md` WP2 |
| `FEAT-03` | `[x]` | Web Dashboard | **Ref comparison view** (`/project/<id>/compare/<base>...<head>`) | `15-v1.0-work-packages.md` WP3 |
| `FEAT-04` | `[x]` | Web Dashboard | **Bidirectional commit pagination (`Newer`/`Older`) & bounded repo search (`git grep`)** | `15-v1.0-work-packages.md` WP4 |
| `FEAT-05` | `[x]` | Web / Pages | **HTTP `Range` (`206 Partial Content`), keep-alive, custom `404.html`, and ref tarball downloads** | Enables PDF seeking, resumable multi-GB artifact/release downloads, and faster multi-asset Pages loads |
| `FEAT-06` | `[x]` | Server Scale | **Persisted `ProjectIndex` snapshots** (`state/projects/<name>/index.ini`) | `15-v1.0-work-packages.md` WP5 |
| `FEAT-07` | `[x]` | CI/CD | **Manual workflow triggers (`workflow_dispatch`) & run/job re-runs** | Exposed via `ckgit-admin ci trigger` and `ckgit-admin ci rerun` |
| `FEAT-08` | `[x]` | CI/CD | **Workflow DAG & ergonomics**: cross-job artifact passing in `needs_artifacts:`, branch globs (`release/*`), step `always`/`on_failure` conditionals, and `matrix:` / scheduled `cron:` triggers | Full v2 workflow DAG, matrix expansion, and UTC cron scheduler |
| `FEAT-09` | `[x]` | Operations | **`ckgit-admin doctor` + `ci prune` + `trash purge` + `keys list/audit` + `deploy/` TLS templates** | `15-v1.0-work-packages.md` WP6, WP7 + CLI audit gaps |
| `FEAT-10` | `[x]` | Multi-OS CI | **Protocol-3 `dependency_admission=permit-v1` wiring**, experimental `macos-vm` build gating (`CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM`), and `hyperv-hcs` WIM generalization (`-ImageIndex` / `-ExpectedLicenseSha256`) | `15-v1.0-work-packages.md` WP8, WP9, WP10 (root macOS launchd & live Windows Hyper-V hardware qualification remain host-bound) |
| `FEAT-11` | `[x]` | Client / Admin CLI | **Uniform `--json` output** (`status`, `checkout list`, `sync --dry-run`, `doctor`, and `ckgit-admin` list commands), `ckgit branches`, `release download --output`, and `fish`/`powershell` completions | `15-v1.0-work-packages.md` WP11 + CLI audit gaps |
| `FEAT-12` | `[x]` | `v1.0.0` Freeze | **Frozen `v1.0` on-disk state / config / protocol compatibility test corpus** | `15-v1.0-work-packages.md` WP12 (`tests/fixtures/v1_0_state/` + `tests/unit/v1_compatibility_tests.cpp`) |
