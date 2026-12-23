---
description: "Configure and operate the server's own CI runner: settings, leases, sizing on a Raspberry Pi, and the step sandbox."
---
# Configure and operate the CI runner

## What the package installs

The server package and `packaging/install.sh` add the runner alongside the
daemon:

| Path | Owner and mode | Purpose |
|---|---|---|
| `/usr/bin/ck-ci-runnerd` | `root:root 0755` | the CI runner binary |
| `/usr/lib/systemd/system/ck-ci-runner.service` (package) or `/etc/systemd/system/ck-ci-runner.service` (script) | `root:root 0644` | hardened runner unit |
| `/var/lib/ck-git-hosting/ci-build` | `ckgit:ckgit 0700` | per-run scratch build root |

Run records and logs live under the private state root
(`/var/lib/ck-git-hosting/state/ci`), which the runner creates on first use.

The runner unit runs as `ckgit`, the same account as the daemon, so it can read
the job spool the receive hook writes. Unlike the daemon it is allowed to create
the unprivileged user, mount, network, and PID namespaces that confine each build
step; that is why its unit carries `RestrictNamespaces=user mnt net pid` and, unlike
the daemon, sets no system-call allow-list (a build runs arbitrary tools whose
syscall surface is open-ended).

The service also answers what is asked for in the dashboard: it takes the
requests the daemon leaves in `<state_root>/ci/requests` and queues the runs
(see [CI actions](../reference/dashboard.md#ci-actions)). While it is stopped,
they wait.

## Configure the runner

The runner reads the same `/etc/ck-git-hosting/server.ini` as the daemon. The
daemon ignores the CI keys; only the runner uses them. `ci_build_root` is
required for the service; the rest are optional with the defaults shown.

```text
ci_build_root=/var/lib/ck-git-hosting/ci-build
# ci_timeout_seconds=1800            # per-step wall-clock budget (1..86400)
# ci_max_log_bytes=1048576           # per-step captured-output cap (1024..1073741824)
# ci_rescan_seconds=300              # safety rescan behind the queue notifications (10..3600)
# ci_claim_delay_ms=1000             # leave a new job this long for a free remote runner (0..60000)
# ci_lease_seconds=90                # a claim lapses without renewal after this long (10..3600)
# ci_max_attempts=2                  # attempts before a job whose runner keeps getting lost is an error (1..10)
# ci_queue_timeout_seconds=0         # give up a job no runner could have taken for this long (60..2592000; 0 = never)
# ci_allow_network=false             # true skips network isolation: the step shares the host's real network
# ci_allow_degraded=false            # true allows running steps unsandboxed when Linux namespaces are unavailable
# ci_runner_labels=linux,arm64       # comma-separated labels for the local runner (`runs_on:` matching)
# ci_cache_root=/var/lib/ck-git-hosting/ci-cache   # persist `cache:` dirs (ccache, ...) across runs; unset = per-run
# --- artifact retention (enforced by the runner's periodic sweep) ---
# ci_artifact_retention_days=7       # default lifetime of an ephemeral artifact (1..3650); alias: ci_artifact_retain_days
# ci_artifact_max_retention_days=90  # cap on a workflow's own retention_days
# ci_artifact_max_bytes=268435456    # per-artifact bundle cap (>=1024); larger is dropped
# ci_artifact_max_project_bytes=2147483648   # per-project budget; 0 disables (evict oldest)
# ci_artifact_max_total_bytes=10737418240     # global budget; 0 disables (evict oldest)
# ci_artifact_keep_latest=true       # keep each project's newest run's artifacts
# ci_runs_keep=200                   # keep this many run directories per project (0 = all); alias: ci_retain_runs
# ci_cleanup_interval_seconds=3600   # how often the sweep runs (60..86400)
# --- pages hosting (served by ck-pagesd, a separate origin; see the Pages hosting guide) ---
# pages_root=/var/lib/ck-git-hosting/pages   # where published sites are stored (set by a fresh install)
# pages_http_port=8421               # ck-pagesd's port (LAN-exposable); then enable ck-pages.service
# pages_keep_versions=3              # site versions kept (1..1000)
# pages_public_url=https://pages.example.lan   # exact base URL for site links; overrides the derived one
# pages_http_hosts=docs.example.org  # further public names ck-pagesd answers to; private names need no entry
```

The dashboard normally derives a project's Pages site link from the
advertised SSH clone host plus `pages_http_port`, but a dashboard request
often arrives through a loopback tunnel that cannot reach that port itself.
Set `pages_public_url` to an `http(s)://` URL (no path) when the derived link
would be wrong -- a reverse proxy, a different public hostname, or a
different port than `pages_http_port` -- and every project's site link uses
it verbatim instead.

A fresh install written with `packaging/install.sh` already sets
`ci_build_root`. Confirm the daemon still parses the file after any edit
(`--check` prints the daemon, Pages, and runner-label keys it validates):

```text
sudo ck-git-hostingd --config /etc/ck-git-hosting/server.ini --check
```

`ci_poll_seconds` from earlier versions is still accepted: the runner no longer
polls the spool but is woken by a change notification on it (inotify), with a
slow `ci_rescan_seconds` rescan behind it; only where notifications are
unavailable does it fall back to rescanning every `ci_poll_seconds` (default 5).
In daemon mode (`serve` without `--once`), the idle wait is also capped at the
next UTC minute boundary so `on.schedule` cron expressions on CI-enabled
projects are evaluated every minute without missing scheduled triggers.

### Leases, dependency admission, and requeueing

A claimed job carries a lease, renewed while the run is in progress. When it
lapses -- the runner crashed, or a remote runner went to sleep or lost the
network -- the job goes back into the queue as its next attempt (its run shows
Pending again and the lost attempt's step logs are kept aside in the run
directory as `attempt-<n>/`), until `ci_max_attempts` is used up and the run is
recorded as an error. A restarted runner requeues whatever it held before at
once. Remote runners, which share this queue, are described in
[Share CI load with remote runners](ci-remote-runners.md).

A job's result is final. Whatever arrives after it -- a last progress report of
a runner whose job was cancelled meanwhile, a heartbeat of an earlier attempt --
no longer changes the record.

### Why a run waits

A queued run always says what it waits for, on its page and in `ckgit ci show`,
`status` and `watch` (and `--json`):

- a job named in `needs:` that has not finished;
- an earlier run of the same branch or tag that has not ended, or whose results
  are not published yet;
- the approval of its dependency list;
- a runner: which labels it asks for and that no registered runner has them, or
  which runners have them and that each is offline since when, disabled, or busy.

By default a run waits for its runner as long as it takes. Set
`ci_queue_timeout_seconds` to end it with an error that names the missing
runner instead. Only the time in which nothing but an absent runner kept the
job waiting counts: not the wait for another job, for an earlier run, or for a
runner that is merely busy. The time a run waited is reported apart from the
time it ran.

### When results cannot be published

After its last job, a run's artifacts, release and Pages site are stored. When
that fails -- a full disk, for example -- it is tried again after 10 seconds, 30
seconds, and then 2, 5 and 10 minutes. The run page and `ckgit ci show` give the
number of attempts and the reason meanwhile, and later runs of the branch wait.
After the sixth failure the run ends as an **error** with that reason, and the
branch goes on. `ckgit ci cancel` (or the run page's button) gives up at once.

### Damaged files

A file below `state/ci` that cannot be read as what it should be is renamed to
`<name>.rejected`, reported once in the service's log, and left for you to look
at; all other projects and runs go on. A damaged runner record counts as
disabled until the runner is registered again.

Jobs that declare `dependency_lock:` in a version-2 workflow remain held in the
spool until the lock's SHA-256 is approved via `ckgit-admin ci dependencies`
and a protocol-3 runner claims the job and exchanges a single-use `permit-v1`
start permit (`start-permit` / `consume-permit`, persisted under
`<state_root>/ci/permits/`). Use `sudo -u ckgit ckgit-admin doctor --config /etc/ck-git-hosting/server.ini`
to inspect stale leases, runner state, and disk headroom, and
`sudo -u ckgit ckgit-admin ci prune` for on-demand run/artifact pruning.

Restart the runner after changing any CI key:

```text
sudo systemctl restart ck-ci-runner.service
```

### Sizing on a Raspberry Pi

A Raspberry Pi 4 is a realistic target for this daemon, but its four Cortex-A72
cores are slow for C++ compilation. Measured on real Pi 4 hardware, `make
all` for this project's own C++20 sources -- six binaries, `-O2 -Wall -Wextra
-Wpedantic -Werror`, no parallel `-j` -- takes just under 7 minutes wall
clock. A `check` step that also builds and runs the unit binary plus every
`tests/integration/*.sh` script (several of which wait on real multi-second
timeouts, independent of CPU speed) adds meaningfully more on top of that. The
default `ci_timeout_seconds=1800` (30 minutes) has headroom above the plain
build alone, but a `.ckgit/ci.yml` whose `check` step mirrors this project's
own -- `make ... all check` in one step -- should raise `ci_timeout_seconds`
well past the default rather than risk a slow but otherwise successful build
being killed at the wall-clock limit; there is no way to distinguish "still
building" from "hung" from outside the step. This project's own Pi 4 server
runs with `ci_timeout_seconds=14400` (4 hours) for exactly this reason -- a
generous, rarely-hit ceiling rather than a tight one tuned to the common case.
Raise `ci_max_log_bytes` too (the default 1 MiB) if the full test suite's
combined output would otherwise be truncated; this server runs with
`ci_max_log_bytes=16777216` (16 MiB).

## The sandbox and its requirements

Each step runs with a wall-clock timeout, an output-size cap, a scrubbed
environment, and no core dumps or single file over 4 GiB (`RLIMIT_CORE` and
`RLIMIT_FSIZE`; the timeout and output cap are the operative bounds on CPU and
memory use, not a `setrlimit` on either). On Linux it is additionally placed in
its own user and mount namespace, and, unless `ci_allow_network=true`, its own
network namespace too: it has no network beyond loopback, and cannot see the
host's mount table. `ci_allow_network=true` skips the network namespace
entirely rather than granting the step an isolated one of its own, so a step
run that way sees the host's real interfaces and the LAN, not a sandboxed copy.

On Linux the mount namespace also **masks the service tree**: the private
state root, the CI build root (other runs' scratch), the cache root (other
projects' caches), Pages, and the bare-repository root are each covered with
an empty, private `tmpfs`, so a step can see and write only its own checkout
and its own declared caches — not the CI spool or run records, not another
project's release or cache, not the repositories directly (a `sisters` entry
is the sanctioned, read-only way to reach another hosted project's source).

A step may build sandboxes of its own inside this one, for example with
bubblewrap to confine code it compiles and runs: the unit allows the mount API
such tools need (it does not set `RestrictSUIDSGID`, whose seccomp filter would
refuse it; `NoNewPrivileges` already makes set-user-ID files harmless). Such a
nested sandbox cannot create a network namespace of its own, because the unit
admits only `AF_UNIX`, `AF_INET` and `AF_INET6` sockets and bringing up its
loopback needs netlink; the step's own network namespace isolates it instead.

The network and mount isolation, and the masking above, need **unprivileged
user namespaces** enabled on the host. On Debian they are on by default;
confirm with:

```text
sysctl kernel.unprivileged_userns_clone   # 1 means enabled (if the key exists)
cat /proc/sys/user/max_user_namespaces    # a non-zero value
```

If they are disabled, the runner still enforces the timeout, output cap, and
rlimits, and the working directory is still the scratch checkout, but there is
no network or mount isolation at all: a step then sees the whole host
filesystem exactly as the runner account does, and `ck-ci-runnerd` logs a
warning to that effect. When namespaces are available but the mount masking
itself could not be established (a restrictive LSM, say), a separate warning
names that specifically, since the namespace warning above does not fire in
that case. Enable user namespaces, or do not enable CI for untrusted work, if
that isolation matters to you. For native isolation on non-Linux remote
runners, use the platform-specific sandboxes: [Windows LPAC / Hyper-V HCS](runner-windows.md),
[macOS native Seatbelt](runner-macos-native.md), or [macOS Virtualization.framework VMs](runner-macos-development.md).

## Operate the service

```text
systemctl status ck-ci-runner.service
journalctl -u ck-ci-runner.service          # runner log, including degraded-mode warnings
sudo systemctl restart ck-ci-runner.service # after a server.ini change
```

To reproduce one run by hand without the spool:

```text
sudo -u ckgit ck-ci-runnerd run \
  --repo /srv/ck-git-hosting/repos/myproject.git \
  --commit <sha> --project myproject \
  --state-root /var/lib/ck-git-hosting/state \
  --build-root /var/lib/ck-git-hosting/ci-build
```
