# Changes

## 1.3.0 — 2027-01-01

- **Documentation sites (`ckdocs`) — site and per-page scripts:**
  - `site.script` in `ckdocs.yml` and `script` / `scripts` in page front matter
    (single path or up to 16 entries) copy `.js` / `.mjs` assets through the
    same repository-only, no-symlink, Git-tracked/`publish` rules as
    `site.stylesheet`, linking `.js` with `defer` (working offline over
    `file://`) and `.mjs` as `type="module"`.
  - `ckdocs serve` detects changes to linked external scripts and reloads open
    pages cleanly. Markdown body HTML remains escaped, builds execute nothing,
    and the read-only `ckgit` dashboard never loads site or page scripts.
- **Native macOS runner:**
  - The guide for replacing its programs left out the self-test, without which the
    runner takes no jobs. The test is also needed after every macOS update.
  - The runner's log says why the supervisor refuses, with the command to run,
    instead of "native supervisor not ready or build root mismatch".
  - A runner that waits for its supervisor no longer reads the whole SDK image at
    every try. The image is read once, after the supervisor is ready.

## 1.2.1 — 2026-12-24

- **A build step has a full-size main disk again.** Since 1.2.0, `/` was a file
  system of 4 MB in memory, and a program that asked for the size or the free
  space of the main disk got that. Now it is the disk the build works on. A step
  still cannot write to `/` itself. `/run` and `/mnt/.cache` have no small limits
  of their own any more.
- **Diagrams and charts** are drawn with ckplots 0.2.1:
  - Large Sankey diagrams are quick: 10,000 flows into one node took 8 seconds
    and take less than a tenth of one. Crowded ones show more names.
  - Long numbers beside a colour bar are no longer cut off.
  - The names of points keep off a trend line, too.
  - A legend inside a chart wraps its labels only when it would take more than
    half of the width.

## 1.2.0 — 2026-12-24

### Before you update a server

- The dashboard answers only to `localhost` and loopback addresses, the way
  `ckgit web` reaches it. Behind a proxy, set the public name with `http_hosts=`
  in `server.ini`. The pages server also answers to addresses, private names such
  as `rpi4` or `server.local`, and the host in `pages_public_url`; further names
  go into `pages_http_hosts=`. Other names get `421`.
- Without a working sandbox a runner refuses jobs, unless
  `ci_allow_degraded=true` is set.
- A build step on Linux sees the installed software, read-only, and its own
  checkout and caches. `/home`, `/srv` and other places are gone. Name what your
  builds need from there in `ci_host_paths=`.
- Cron: when both the day of month and the day of week are restricted, either is
  enough, as in cron(8). Check schedules that set both.
- Running an old build again no longer puts its Pages site back. Revert the
  commit and push instead.
- `ckgit status` ends with exit code 3 when something needs a decision;
  unpublished or missing commits alone are exit code 0.
- In `.ckgit/ci.yml` and `ckdocs.yml`, a `#` line indented less than the script it
  stands in ends the script, as YAML says. A value that starts with `>` or `|`,
  such as `>= 1.2`, needs quotes.
- `ckdocs` publishes only files Git tracks. `publish` names the exceptions.

### New

- **Messages.** The server can tell you when something is wrong: a failed run
  and its recovery, a run that is stuck or waits too long, an absent runner, a
  failed publication, trouble with backup, disk, power or temperature. They go to
  a command, a mail program, ntfy, Slack, Mattermost, Discord or a web address.
  Off until you [set it up](docs/operations/messages.md).
- **Mirrors.** `ckgit-admin mirror add PROJECT ADDRESS` copies selected branches
  and tags of a project to GitHub or another Git server, over SSH and with a key
  of its own. It never overwrites or deletes anything there by itself. Off for
  every project until you [add one](docs/operations/mirror-to-github.md).
- **Start CI from the dashboard.** Start a run for a branch or tag, or repeat a
  run, its failed jobs, or one job. The page shows beforehand what would be built
  and published. The buttons work through `ckgit web` and on the server itself;
  `http_public_actions=true` allows them behind a proxy that asks for a login.
- **Scheduled backups.** Name a directory in `backup_root` and enable
  `ck-git-hosting-backup.timer`. Every backup is complete, but only what is new
  takes space. Old ones are rotated, and a second copy can go to another disk or
  machine. A clock that contradicts the dates of the backups removes none of
  them, and one unreadable file does not keep the rest from being saved. [How to set it up, and how to restore](docs/operations/03-backup-and-recovery.md).
- **Delete a branch or tag, and get it back** for 90 days:
  `ckgit-admin delete-ref` and `restore-ref`.
- `ck-outbox.service` sends the messages and pushes the mirrors. It is the only
  part of the server that connects to other machines, and idle until one of the
  two is set up.

### CI

- Lines of a script that start with `#`, and tabs, reach the shell. They were
  left out, which broke here-documents and `#include` lines.
- A run that is finished or cancelled stays that way. A late report could change
  its result and block every later run of the branch; runs stuck like this settle
  by themselves when the server starts.
- The newest push always wins, also after the server's clock was set back. Its run
  could be cancelled as the older one, and its commit was never built.
- A `.ckgit/ci.yml` that Git cannot read for a moment no longer counts as
  missing. Such a run lost its labels and ended the runs before it; now whoever
  pushed is told, and nothing is queued.
- A single job can be run again. The result could not be published and blocked
  the branch for good. A partial run keeps its artifacts and publishes a release
  or site only when earlier results complete it.
- Results that cannot be published are tried again for about 18 minutes. Then the
  run ends with the reason, and the branch goes on.
- Waiting runs say why: missing labels, offline or busy runners, an earlier run,
  or a job they need. `ci_queue_timeout_seconds` can end them.
- A build step on Linux gets a file system of its own, in which the server's
  files, keys and backups do not exist. Before, it could remove the mounts that
  hid them, and some paths were not hidden at all. Every run has its own `/tmp`
  and `/var/tmp`.
- On a full disk no part of a job's output is lost without a word.
- A step ends with its main process. Background processes it leaves behind are
  ended and no longer count as a timeout.
- Schedules are kept while the runner is busy; times missed within 24 hours are
  made up for by one run. `ckgit ci lint` shows the next times.
- New in `.ckgit/ci.yml`: `timeout_minutes` for jobs and steps, and
  `artifacts.when: on_success|on_failure|always`.
- `needs_artifacts` works on remote Linux runners, and all jobs of a run build
  the same commits of other projects.
- Artifacts are stored once instead of twice. The newest successful build is kept
  when later runs fail.
- One damaged file no longer stops CI for all projects.
- `ckgit ci log --follow` no longer fails when the run is cancelled or ends between
  two steps.
- `ckgit ci log RUN` shows the running or failed job; `ckgit-admin ci rerun
  --failed` repeats only what did not succeed.

### Storage

- A confirmed push survives a power cut. Existing repositories get the settings
  by themselves. A push of many small objects takes longer.
- `ckgit-admin backup` works beside the running server: pushes do not wait, and a
  push during a backup no longer makes it fail.
- An empty or unmounted repository directory no longer removes the metadata of
  its projects. A repository that disappears without `ckgit-admin
  remove-project` counts as lost: its metadata stays, the doctor and the backup
  name it, and its last copy is not rotated away.
  `ckgit-admin restore-project PROJECT --from BACKUP` brings back a single one.
- `ckgit-admin restore` also works after the services were started once, and
  completes a restore that was interrupted when it is repeated.
- A record file with an unfinished line repairs itself and loses nothing else.
- `ckgit-admin doctor` also checks backups, disks, power, clock, services, CI and
  repositories, and says what to do.
- On a slow or busy disk a project no longer appears without its default branch:
  the commands behind the list had only five seconds.
- A nightly check reads the repositories back in turns and reports damage.

### Runners

- macOS: a native runner survives updates of macOS, which move its build account
  into another group. It waits for a missing disk or SDK instead of ending every
  ten seconds, says why, and has a log.
- Windows VM runners: `setup-windows-hcs.ps1 -Phase UpdateGuest` puts the current
  guest program into a copy of the image. An older one refuses newer workflows; the
  run now says so instead of `VM socket write failed: Winsock 10054`.
- Windows runners follow a step's `when:` and no longer open an SSH connection
  every five seconds.
- A runner's key goes in with `ckgit-admin authorized-key --runner --install`.

### Dashboard and pages

- Actions need a token and a request from the dashboard's own page.
- The CI page starts with the runs. A failed run shows the job, the step and its
  last lines.
- The project list can be filtered by name and by failing CI. `/search` searches
  all projects.
- File histories show every commit; "Older" repeated the same page. Folders of
  any size and files with any name can be opened.
- Downloads no longer break off after 30 seconds, and archives have no size
  limit.
- `/healthz` tells a monitor whether the index and the control socket work.
- On a very busy server a request no longer fails with an unexplained error when its
  program has to wait two seconds for the processor.
- A site is completely on disk before it goes live.
- Browsers no longer keep an old release file after its tag was built again, and
  slow readers of large files no longer hold up a pages server.
- A run cancelled in the dashboard leaves an event that says so.

### ckgit

- `ckgit status` shows work that exists only in a checkout: changed files,
  stashes, unfinished operations, commits on no branch, and what each branch is
  ahead or behind.
- `ckgit sync` uploads what can be uploaded and reports the rest one by one.
  `ckgit update` also brings branches forward that are not checked out, and never
  one that is in use, under whatever name.
- `ckgit sync` and `ckgit publish` do not upload when Git's configuration would
  send it to another server than the one named; the message names the address.
- A submodule that was left behind after an update is named, with the command
  that brings it forward. Trouble with one project no longer ends `ckgit sync`.
- `ckgit link NAME` connects an existing clone with a hosted project.
- All projects take one request over one connection, and one attempt when the
  server cannot be reached.
- Mistyped commands and options get a suggestion. Completion offers projects,
  branches, runs and jobs, also in PowerShell and Git Bash.

### ckdocs

- **Full-text search** finds every word, ranks the results, forgives typing
  errors, and works in any language and from `file://`.
- Markdown is read by CommonMark's rules, with reference links, nested emphasis
  and images with a size and a caption. An unclosed `<!--` no longer hides the
  rest of a page. In a table, write `\|` for a pipe, also inside code.
- Charts and diagrams come from ckplots 0.2.0: all Mermaid types follow their
  documented syntax, lines keep clear of boxes and labels, and names of points
  stand at their points. See its
  [changes](https://github.com/cklukas/ckplots/blob/main/CHANGES.md).
- `redirects` and `redirect_from` for moved pages, a `404.html`, edit links and
  dates of the last change.
- Links between languages and to headings are checked, with line numbers. A link
  to Markdown that is not a page is reported and does not publish the file.
- `--clean` replaces only what ckdocs wrote; `.git`, `CNAME` and other files stay.
- `serve` answers to local names only and no longer rebuilds without end.

### Installation and build

- `ckgit-admin authorized-key --install` pairs a device: it puts the key into the
  file sshd reads and refuses duplicates.
- Packages name the libraries they need and are built on Debian 12. An update
  keeps services disabled that the administrator disabled; one that fails puts
  the previous files back.
- Releases appear only when they are complete and are never overwritten. The
  Apple silicon client may follow later.
- `make test-asan`, `make fuzz`, and the CMake preset `asan`.

## 1.1.6 — 2026-12-22

### ckdocs

- A `nav:` group may have a page of its own: give it `page` as well as `pages`.
  In the menus and the sidebar its name opens that page, and the arrow beside
  the name opens its list. Directories with an `index.md` or `README.md` in
  automatic navigation work the same way; their menus had an **Overview** entry
  instead.
- Opening a group inside a header menu no longer closes that menu, which had
  made the group's pages unreachable from it.

### Build

- The documentation screenshots retry a temporary 503 answer of their demo
  server instead of failing the build.
- `ckdocs` builds with GCC 12 (Debian 12) again: its preview server set off a
  false uninitialized-value warning, which the build treats as an error.

## 1.1.5 — 2026-12-22

### ckdocs / ckplots

- Update pinned `ckplots` to `v0.1.2` (`cc4ef47b`). Point labels of an XY chart
  are placed together, with more positions and longer connector lines, so
  crowded scatter charts keep labels they used to leave out.
- Mermaid `line` series take `width: 7` (pixels), and `yAxis: gridStyle: dotted`
  or `dashed` (also for `xAxis`) under `config: xyChart:` styles the gridlines
  of one axis. The XY chart page describes both, `bold` and `pointLabels`.

### CI

- The self-hosted workflow takes `ckplots` from the pinned commit again; its
  sister reference had stayed at the pin of 1.1.1.
- Builds with GCC 12 again, which reported a false `-Wrestrict` error in
  `ci_dependency_commit.cpp`.

## 1.1.4 — 2026-12-14

### ckdocs / ckplots

- Update pinned `ckplots` to `v0.1.1` (`8130535c`): hard data-line avoidance
  for point labels (no label on top of a data/Pareto line; no line separating a
  dot from its label), short non-crossing grey connectors for diagonal and
  above/below placements, and `bold: true` series option for bold point labels
  and legend entries.

## 1.1.3 — 2026-12-14

### Build

- Pass `-DCKPLOTS_SOURCE_ROOT` when compiling `ckplots-tests` via `Makefile`,
  so the `ckplots` `v0.1.0` architecture guard test builds on Linux and macOS.

## 1.1.2 — 2026-12-14

### ckdocs / ckplots

- Update pinned `ckplots` to `v0.1.0` (`54eb4343`): scatter and line point labels
  that cannot fit in any of the eight adjacent slots now automatically move onto
  concentric outer rings connected by thin, theme-aware grey leader lines that
  never cross other leader lines, data lines, labels, or markers (configurable
  or disableable via `config.xyChart.pointLabels`).

## 1.1.1 — 2026-12-07

### CI/CD: Linux step sandbox under the systemd units

- Steps run by `ck-ci-runner.service` and `ck-git-runner.service` could not
  use bubblewrap (`bwrap: open /proc/N/ns/ns failed`). Since 1.0 each step got
  its own PID namespace, but the units' `ProtectProc=invisible` and
  `ProtectKernelTunables` keep a step from mounting its own `/proc`, so tools
  saw the service's `/proc` with the wrong PIDs. The runner now checks once
  whether a step's PID namespace can mount its own `/proc` and, where it
  cannot, runs steps without a PID namespace (user, mount and network
  namespaces stay), with one warning in the journal.
- Both runner units allow `AF_NETLINK`, so `bwrap --unshare-net` in a step can
  bring up loopback in its own network namespace. The units keep no
  capabilities, so a step cannot change the host's interfaces through it.
- The loopback, service-tree-mask and `/mnt/src` workspace probes read the
  user id after entering the new user namespace, where it is always 65534, so
  they always failed: false "could not mask the service tree" and "could not
  bring up loopback" warnings, and steps worked in the physical scratch path
  instead of `/mnt/src`. The steps themselves were isolated as documented.

### Native macOS runner

- The runner checks the SDK disk image before it claims a job and refuses
  volumes that ignore ownership; the supervisor stays up after a client
  disconnects and its diagnostics are root-only; a safe health check reports
  why a native runner is not taking jobs.
- The Makefile build links `macos_sdk_guard.cpp` and CoreFoundation, as the
  CMake build already did.

## 1.1.0 — 2026-12-07

### Build: ckdocs diagrams from ckplots

- ckdocs renders Mermaid diagrams, XY charts and heatmaps with
  [ckplots](https://github.com/cklukas/ckplots) (MIT, same author) at a
  pinned commit, instead of the copy of the diagram engine in
  `src/ckdocs/mermaid/`, which is gone. Make and CMake take ckplots from
  `CKPLOTS_DIR`, a source archive's bundled snapshot, a sibling `../ckplots`
  checkout, or a fetch of the pinned commit that checks its hash
  (`CKPLOTS_URL` names another copy of the repository); building from a Git
  checkout now needs Git. `CKPLOTS_REQUIRE_PIN=ON` refuses any other commit.
  The self-hosted CI takes ckplots as a pinned sister project, and both source
  archives (`ck-git-hosting-src.tar.gz`, the GitHub release's
  `-source.tar.gz`) carry the pinned sources in `third_party/ckplots/source`,
  so they still build offline. See `third_party/ckplots/README.md`.
- `make check` and CTest run ckplots' own test suite, SVG goldens included,
  from the pinned source in place of this project's copies of those tests;
  `tests/mermaid` keeps the ckdocs adapter tests.
- Behaviour changes that come with ckplots: a flowchart with no nodes renders
  an empty picture instead of failing. The parsers' bounds on packet, block
  and Gantt ranges and on graph size are unchanged; ckplots has them too.

### CI/CD

- A remote runner's large Pages site could fail to publish and run its job a
  second time. While the main host committed a finished run, it unpacked and
  copied the site with nothing renewing the runner's 90-second lease; for a
  site of about a gigabyte on a Raspberry Pi the lease lapsed mid-commit, the
  reaper requeued the job and deleted the staged site under the copy, the
  publication failed, and the job started again from scratch. The main host
  now extends the lease to one hour (`kCiCommitLeaseSeconds`) when it accepts
  a finish, and the primary runner does the same before it commits its own
  run; a lease already lost by then refuses the commit.
- A failed Pages publication no longer leaves a half-copied site version in
  the Pages store; the live site is untouched either way.
- `ck-ci-runnerd` and the Windows runner log the reason with a run's result
  (`... error: steps passed but the Pages site failed to publish: ...`), not
  the bare status.

- `ckgit release download` (and the CI artifact download) owned its staging
  file through a copyable object: a copy made when the staging file was
  returned closed the descriptor and deleted the file while the download still
  wrote to it, so on some compilers (GCC on Linux) the download failed with
  "could not flush". The object is move-only now, and that error names the
  system error.
- The `control_socket` integration test no longer counts unreaped zombies as
  survivors of an interrupted client; in a container without an init process
  nothing reaps the orphaned stub.
- The documentation screenshots give the browser a short temporary directory
  of its own. Below a CI runner's build directory, Chromium's singleton socket
  path exceeded the 108-byte Unix limit, and Chromium aborted ("Socket path too
  long").
- Added `optional: true` for version-2 workflow jobs. An optional job's
  failure, timeout, error, or cancellation no longer decides the run's status;
  the run's detail names it instead (`optional windows-installers failed`).
  Once every required job has finished, an optional job that no runner has
  started is skipped, unless an enabled runner carrying its labels was seen in
  the last 10 minutes or is busy, so a run no longer waits forever for an
  offline runner. Tag builds publish their release from the required jobs; a
  successful optional job's artifact is still included. A required job may not
  need an optional one, and the Pages job may not be optional. `ckgit ci show`,
  `ckgit ci watch`, `ckgit ci lint`, and the web run page mark optional jobs;
  the new `ci-jobs2` control operation carries the flag (older clients keep
  using `ci-jobs`). See "Optional jobs" in
  `docs/operations/06-ci-yml-reference.md`.
  The server and every remote runner must be upgraded before a workflow uses
  the key.
- A Linux CI step that runs in its own PID namespace now also gets that
  namespace's `/proc`. Before, `/proc` still listed the host's processes under
  host PIDs, so `ps`, `pgrep` and `pkill` inside a step misbehaved; `pgrep -f`
  even matched its own command line.
- The Linux CI sandbox probe now checks what a step's setup really needs (the
  namespaces, the id maps and a private mount tree), not only that the
  namespaces can be created. On hosts that allow the namespace but deny the id
  maps (Ubuntu 24.04 with `kernel.apparmor_restrict_unprivileged_userns=1`,
  e.g. GitHub-hosted runners) the runner now reports "no sandbox" (and so
  requires `ci_allow_degraded=true`) instead of failing every step with
  "could not start step". When a step's setup does fail, the run detail now
  names the failing stage and its error, e.g. `could not start step 'build'
  (writing /proc/self/uid_map: Operation not permitted)`.

### Documentation (ckdocs)

- Mermaid charts: a chart that cplot refuses (for example a sankey cycle) no
  longer crashes the Windows build. The renderer rethrew its framed
  `cdiagram::Error` from inside the `catch` handler, which crashed the
  Windows C++ exception runtime; it now leaves the handler first.

## 1.0.0 — 2026-11-25

### Web Dashboard & Pages

- Added per-file commit history (`/project/<id>/history/<ref>:<path>` with `git log --follow`),
  syntax-highlighted file blame (`/project/<id>/blame/<ref>:<path>`), ref comparison
  (`/project/<id>/compare/<base>...<head>`), bidirectional commit pagination (`Newest`, `← Newer`,
  `Older →`), and bounded fixed-string repository search (`/project/<id>/search/<ref>:<query>`).
- Added RFC 9110 single-range `Range` (`206 Partial Content` / `416 Range Not Satisfiable`) support
  across `ck-pagesd` and `ck-git-hostingd` (raw files, archives, CI artifacts, and release assets),
  HTTP/1.1 keep-alive and custom per-project `404.html` on `ck-pagesd`, and ref tarball downloads
  (`/project/<id>/archive/<ref>.tar.gz` and `.tar`).

### Server Scale, Operations & CLI

- Persisted `ProjectIndex` snapshots under `<state_root>/projects/<name>/index.ini` (+ `readme.md`)
  for zero-placeholder cold starts and zero-`git`-spawn sweeps on unchanged repositories, with
  automatic fallback on corrupt/future snapshots.
- Added `ckgit-admin doctor [--json]`, `ckgit-admin ci prune`, `ckgit-admin trash purge`,
  `ckgit-admin keys (list|audit) [--json]`, `ckgit-admin (trash list|runner list|ci runs) --json`,
  and hardened TLS reverse-proxy templates under `deploy/caddy/` and `deploy/nginx/`.
- Added uniform `--json` output to `ckgit status`, `ckgit checkout list`, `ckgit sync --dry-run`,
  and `ckgit doctor`, added `ckgit branches [--json]`, added `--output PATH` to
  `ckgit release download`, and added `fish` and `powershell` completion generators.

### CI/CD, Multi-OS Isolation & v1.0 Compatibility Corpus

- Added `on.workflow_dispatch`, `on.schedule` (5-field UTC cron), branch glob patterns (`release/*`),
  `ckgit-admin ci trigger` and `ckgit-admin ci rerun`, job `matrix:` expansion, step `when`/`if`
  conditions (`on_success`, `on_failure`, `always`), and cross-job `needs_artifacts` extraction.
- Wired protocol-3 `dependency_admission=permit-v1` single-use start permits
  (`start-permit` / `consume-permit` gateway RPCs and durable `<state_root>/ci/permits/` store),
  gated experimental `macos-vm` targets behind `CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM` (off by default),
  and generalized Windows `hyperv-hcs` WIM provisioning for arbitrary x64 editions, `-ImageIndex`,
  and `-ExpectedLicenseSha256`.
- Added frozen `v1.0` config, on-disk state, and wire protocol compatibility corpus under
  `tests/fixtures/v1_0_state/` verified by `tests/unit/v1_compatibility_tests.cpp`.

### Security, Reliability & Audit Hardening

- Closed all 95 audit findings across security/sandboxing (`SEC-01`–`SEC-06`), backup/recovery/stores
  (`BKP-01`–`BKP-06`), CI scaling and cross-OS runners (`CI-01`–`CI-19`), HTTP servers/SSE/Markdown/
  highlighter/dashboard (`WEB-01`–`WEB-23`), client/admin/SSH/process spawning (`CLI-01`–`CLI-14`),
  `ckdocs` (`CKD-01`–`CKD-15`), and public documentation (`DOC-01`–`DOC-12`), including onboarding
  `quickstart.md` and `troubleshooting.md` guides.

## 0.11.0 — 2026-11-16

### Windows HCS VM runner and isolation-checked claims

- Added the opt-in offline Hyper-V/HCS VM backend (`ci_windows_backend=hyperv-hcs`),
  native Windows guest service (`ckgit-windows-vm-guest`), host preflight and
  first-boot verification tool (`ckgit-windows-vm-host-check`), and two-phase
  operator provisioning script (`scripts/setup-windows-hcs.ps1`), packaged in
  the Windows runner installer's `hcs` directory.
- Added reserved Windows isolation labels (`lpac` and `hyperv-hcs`) to the
  runner claim protocol and enforced them on the server before issuing a lease,
  so jobs requesting `runs_on: [windows, x64, lpac]` or
  `runs_on: [windows, x64, hyperv-hcs]` only run on a runner configured with
  that backend.
- Deferred VM output uploads until after guest acknowledgement, restricted
  per-VM disk ACLs to disposable job disks, and qualified HCS job cancellation,
  timeout, and owner-death teardown.

### Server, Pages, and transport performance and reliability

- `ck-pagesd` now serves requests across an 8-worker bounded thread pool with
  64 KiB chunked file streaming, zero-copy `HEAD` inspection, strong `ETag` and
  `If-None-Match` (`304 Not Modified`) revalidation, and immutable cache
  headers for content-hashed diagram SVGs.
- `ck-git-hostingd` now streams CI artifact and release asset downloads directly
  from disk, emits strong `ETag` headers with `If-None-Match` (`304 Not Modified`)
  short-circuiting on immutable object-ID routes (`/raw/<oid>:…`,
  `/blob/<oid>:…`, `/source/<oid>:…`, and `/commit/<oid>`), and reuses the
  resolved commit metadata when rendering commit diffs.
- `ck-git-shell` now forwards validated `GIT_PROTOCOL` values (such as
  `version=2`) to standard SSH `git-upload-pack` and `git-receive-pack`
  invocations in addition to remote runner gateways.
- Fixed HTTP request parsing for canonical percent-encoded static site paths
  (such as non-ASCII tag URLs) and socket chunk over-reads past `\r\n\r\n`,
  ignored `SIGPIPE` in `ck-pagesd` and `ck-git-hostingd`, returned
  `405 Method Not Allowed` for `POST` requests to `ck-pagesd` and
  `ckdocs serve`, preserved concurrent `refreshMetadata()` updates across
  `ProjectIndex::rebuild()`, and kept multi-job workflow parents in `Pending`
  while waiting for queued child jobs.

### ckdocs and web dashboard UX

- `ckdocs` pages now use a 3-column layout on wide desktop viewports
  (`1180px` and wider) that docks the "On this page" outline into a sticky
  right column with active-section scrollspy, reveal `#` permalink anchors on
  headings, include `−`, `100%`, and `+` (plus Ctrl/Cmd-wheel) zoom controls in
  the expanded Mermaid diagram dialog, include the theme picker on portal
  welcome pages, and render standalone `site.selector.links` beside the brand
  on single-site builds.
- `ckdocs` search now filters by whitespace-separated query tokens, highlights
  matched terms with `<mark>`, and supports `ArrowDown`, `ArrowUp`, and `Enter`
  keyboard navigation.
- Dashboard commit diffs now include old and new line-number columns, per-file
  headers, server-side syntax highlighting, and a zero-JavaScript
  **Side-by-side diff** toggle on wide viewports; file previews include a
  **Commit history** link and the dashboard tour screenshots have been
  refreshed.

## 0.10.1 — 2026-11-02

This patch release makes the accumulated CI and integration fixes portable
across the supported build paths while retaining the complete 0.10.0 feature
set, including the ckdocs portal selector links and the experimental native
macOS sandbox.

### CI portability and integration

- Make-based release builds now include all dependency-review, VM, native
  macOS, and Darwin VM-host sources and tests.
- macOS VM protocol fixtures use portable thread primitives and the required
  private filesystem permissions.
- macOS remote runners honor explicit `ci_allow_degraded=true`; VM storage
  preflight is applied only when VM execution is selected.
- Bulk-publish integration failures now emit fixture diagnostics in CI.

## 0.10.0 — 2026-11-02

This release combines the accumulated Windows, CI, runner, macOS, and ckdocs
work since 0.9.0.

### ckdocs: portal site selector links and icons

- Portal site selectors can now include configured external destinations with
  a title, URL, and optional local icon under `site.selector.links`.
- Generated portal sites can define their own selector icon with
  `sites[].icon`; all selector icons use the configurable `site.selector.icon_size`
  (12–48 CSS pixels), are centered and contain-fitted, and keep a consistent
  label gap.
- Selector icons are copied into the generated portal, so the dropdown remains
  self-contained under URL prefixes and when opened from `file://`.

### CI and runners

- Windows CI now has explicit runner routing, native toolchain staging,
  restricted LPAC execution, service supervision and recovery checks, artifact
  upload handling, installer packaging, and documented qualification evidence.
- Distributed CI gains stronger claim and cancellation handling, job selection,
  execution reports, remote-runner lifecycle handling, safer artifact and Pages
  path validation, and reduced build-tool telemetry.
- The native macOS Seatbelt runner is included as an experimental, non-VM
  sandbox with an exclusive build identity, supervisor, admin setup flow,
  cleanup checks, policy tests, and qualification documentation. Privileged
  lifecycle and crash-recovery qualification is still open; it is not enabled
  for hosted jobs by default.
- macOS Virtualization runner scaffolding, offline guest transport, storage
  checks, and lifecycle tests are included as experimental infrastructure. It
  is not advertised as a qualified CI execution path.

### Dependency review foundations

- CI dependency-lock parsing, request/review records, provisioned-inventory
  records, administrative review commands, and protocol design/tests are now
  present. Jobs carrying dependency requirements remain held because trusted
  inventory admission and one-use start permits are intentionally not enabled
  yet.

## 0.9.0 — 2026-10-27

### ckdocs: XY charts

- Every `bar` and `line` statement in an `xychart-beta` is now a series of its
  own, as in Mermaid: bar series stand side by side within each category and
  lines are drawn over them. Before, only the last bar and the last line
  statement were drawn. A series whose value count differs from the
  categories is reported with its line number.
- `xychart-beta horizontal` draws horizontal bars with the axes swapped.
- New `error` line, written directly under a `bar` or `line` series: one list
  gives symmetric amounts (`error [1.4, 0.3, 0.8]`), two lists give the lower,
  then the upper amount. Amounts are offsets from the value; an empty entry
  draws no whisker. This is an extension of the CWorks renderer that ckdocs
  embeds; standard Mermaid renderers reject a diagram that uses it. See
  `docs/ckdocs/xy-charts.md`.
- Clickable chart regions keep their source order with several series.

## 0.8.2 — 2026-10-25

### CI scheduling

- New branch pushes automatically cancel older pending and running runs for
  the same project and branch. Pending jobs leave the queue immediately;
  active jobs stop through the existing local/remote cancellation protocol.
- Set top-level `auto_cancel: false` in the existing `.ckgit/ci.yml` to build
  every commit in order. The default is `true`; tag/release jobs and other
  branches and projects are preserved.
- Cancelled jobs are not resurrected when a runner disconnects, and a late
  success report cannot publish a cancelled Pages build. Existing queued
  jobs are superseded by the next branch push after upgrading the server.

## 0.8.1 — 2026-10-20

### Security

- ckdocs never reads a file outside the repository it builds. Before, a
  symbolic link to a directory committed to the repository
  (`docs/system -> /etc`) let an include, a `<<<` snippet, an image or a
  linked file copy a file from outside the repository into the built site,
  for example `<!--@include: system/passwd-->`. A link that was the file
  itself was already refused.
- Every file a site reads (pages, includes, snippets, configs, logos,
  stylesheets and assets) is now opened one path component at a time
  without following links. A path that goes through a link, or leaves the
  repository with `..`, is refused and reported as a broken reference, so
  `ckdocs check` fails on it. A regression test covers every kind of file.

## 0.8.0 — 2026-10-20

A major ckdocs release: translations, much richer Markdown and code blocks,
full YAML front matter, a live-updating preview, and agent-readable Markdown
for every page. This repository's documentation is now a portal of two
manuals, ck-git-hosting and ckdocs.

### ckdocs

**Translations**

- A site can be published in several languages. Each translation mirrors the
  default page tree and is built into its own directory. Every page gets a
  language menu, `hreflang` alternates and translated sitemap entries.
- Pages that are not translated yet fall back to the default language, with
  a note on the page. Navigation, links and search stay in the reader's
  language.
- The site's own interface text is built in for 21 languages and English.
  Single texts can be overridden with `ui:`. Right-to-left languages get a
  mirrored layout.

**Markdown**

- Footnotes, definition lists, emoji shortcodes (`:zap:`), and custom
  containers (`::: tip`, `::: warning`, `::: details`, …).
- Tabs and code groups.
- TeX math (`$…$`, `$$…$$`, `math` fences), rendered to MathML at build
  time, with no scripts or fonts to load.
- The same constructs render on the dashboard as well.

**Code blocks**

- Syntax highlighting for 73 languages, up from 5.
- Titles, line numbers, highlighted lines, and diff, focus, warning and error
  markers (`// [!code ++]`, `highlight-next-line`, …).
- Snippets taken from repository files with `<<< path`, including regions
  and line ranges. A missing file or region is reported as a broken
  reference.
- A copy button on every code block.

**Front matter and pages**

- Front matter is now full YAML.
- New keys: `layout` (`doc`, `home`, `page`), `sidebar`, `toc` depth,
  `hide_table_of_contents`, `slug`, `tags` (with generated tag pages),
  `draft`, `sidebar_label` and `sidebar_position`.
- Landing pages (`layout: home`) with a hero, actions and feature cards.
- Partials (`_name.md`) and drafts. `--drafts` builds drafts too.

**Live preview**

- `ckdocs serve` updates the open page in the browser as soon as a file is
  saved, with no manual reload. It watches every file that pages include,
  and caches diagrams between rebuilds.

**Agents and search engines**

- `llms.txt` (v2) is on by default.
- Every page has a clean Markdown version at its URL plus `.md`, with
  discovery links in the page head and a Markdown link in the footer. The
  site index's footer also links to `llms.txt`.
- `--site-url` sets the publishing host for `sitemap.xml` and `llms.txt`
  without editing the configuration.

**Portals**

- A portal site's own logo, favicon and brand now appear in the header of
  that site's pages.
- Links between the sites of a portal resolve to the other site's built
  pages.
- Portals and sites can share a favicon.

**Interface**

- Compact icon controls in the header: GitHub, an expandable search box
  (⌘K / Ctrl+K), and a one-icon colour theme picker (system, light, dark).
- Navigation uses full-row disclosures. The current section starts
  expanded.
- Landing pages and navigation are kept when a site is published on Pages.
- Fixed dotted flowchart edge labels.

### Documentation

- The docs are now two manuals in one portal:
  - **ck-git-hosting** under `hosting/`;
  - **ckdocs** under `ckdocs/`, with a landing page.

  The site menu in the header switches between them, and former page
  addresses redirect to their new places.
- New logos and favicons for both manuals, and an illustrated hero image for
  ckdocs.
- The ckdocs manual covers every feature. New pages:
  - getting started;
  - code blocks;
  - look and feel;
  - translations;
  - several sites in one build;
  - search and AI tools;
  - command line;
  - limits.
