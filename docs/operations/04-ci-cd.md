---
description: Enable CI for a project and add a first .ckgit/ci.yml workflow that builds and tests pushed commits.
---
# Run your first CI workflow

Add a `.ckgit/ci.yml` workflow to a hosted project to build and test pushed commits.
New branch pushes cancel older pending/running runs by default. To build every
commit in order, set [`auto_cancel: false`](06-ci-yml-reference.md#superseded-branch-runs-auto_cancel)
in that same workflow.
Results, logs, and artifacts appear in the dashboard and in `ckgit ci`.

The server administrator first [configures the main host runner](ci-runner.md).
To build on another machine, see [Install and connect CI runners](runner-setup.md),
including the [Windows runner setup](runner-windows.md).

## Enable CI for a project

Opt in per project with `ckgit-admin` on the server. It must run as the `ckgit`
service account, which owns the private state root (plain `sudo` runs it as
root, which the state root's ownership check refuses), and it needs the
configuration file to find that state root:

```text
sudo -u ckgit ckgit-admin ci enable myproject --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci status myproject --config /etc/ck-git-hosting/server.ini
```

`ci status` prints `myproject: CI enabled` or `myproject: CI disabled`. Use
`ci disable` to turn it off again; disabling stops new runs but keeps existing
run history. Removing the project also clears its CI opt-in and records.
Enabling and disabling CI are administrator actions: a paired device can see
whether CI is on (`ckgit ci status`) but cannot change it.

## Write `.ckgit/ci.yml`

Commit the workflow at `.ckgit/ci.yml` in the repository. It is read from the
pushed commit, so a build always matches the commit that triggered it. This
section gets a first workflow running; the
[`.ckgit/ci.yml` reference](06-ci-yml-reference.md) has every accepted and
rejected syntax construct, the complete schema and bounds, the trigger
matrix, and the exact sandbox and environment a step runs in.

```text
version: 1
on: { branches: [main] }
env: { BUILD_ROOT: /tmp/ck }
jobs:
  - name: build
    steps:
      - run: [make, all]
      - name: tests
        run: make check
      - script: |
          make docs
    artifacts:
      name: build
      paths: [dist/, build/app.bin]
      retention_days: 14
```

- `version: 1` runs the workflow on one runner. Use `version: 2` for
  independently scheduled jobs, per-job `runs_on`, `needs` / `needs_artifacts`
  dependencies, and `dependency_lock` admission.
- A version-2 job marked `optional: true` never decides the run's status, and
  a run no longer waits for it when no runner that could take it is online: it
  is skipped once the required jobs have finished. See
  [Optional jobs](06-ci-yml-reference.md#optional-jobs-optional).
- `on: { branches: [...], tags: [...], workflow_dispatch: true, schedule: [...] }`
  chooses what triggers the workflow. `branches` accepts exact names or `*` glob
  patterns (such as `release/*`), while `tags` accepts exact names or a single
  trailing `*` wildcard (such as `v*` or `*`). `workflow_dispatch`
  allows manual triggers via `ckgit-admin ci trigger`; `schedule` accepts
  5-field UTC [cron expressions](06-ci-yml-reference.md#cron-expressions)
  evaluated on the default branch. Omit `on:`
  entirely to build the default branch, allow manual dispatch, and cut a release
  on any tag. A non-triggering ref is recorded `skipped`, as is a commit with no
  `.ckgit/ci.yml`. The default branch is whatever the hosted repository's `HEAD`
  names; `ckgit default-branch` shows it and `ckgit default-branch BRANCH`
  changes it. The change takes effect for the next push; it does not start a
  build by itself.
- `env:` is fixed `key: value` pairs; there is no `$VAR` expansion. A job's
  `env:` is merged over the top-level `env:`. Jobs may also declare `matrix:` to
  expand combinations of environment variables into separate jobs (up to 64
  total jobs).
- A step's `run:` written as a **list** is an exact command with no shell. A
  `run:` **scalar** or a `script:` block uses the runner's default shell:
  `sh` on Linux, PowerShell on Windows. Version 2 can select `shell` explicitly;
  that shell must be available in the job's toolchain. Any step may set `when:`
  (or `if:`) to `on_success` (default), `on_failure`, or `always` for cleanup or
  diagnostic steps.
- `timeout_minutes:` on a job or a step sets a shorter
  [time limit](06-ci-yml-reference.md#time-limits) than the server's.
- `artifacts:` (optional, per job) packs the named `paths` into one bundle after
  the job's steps succeed, or, with `when: on_failure` or `when: always`, also
  [when they failed](06-ci-yml-reference.md#artifacts-of-a-failed-job). `paths` are relative to the checkout and may not be
  absolute or contain `..`; `name` defaults to the job name and may not be
  `release`, which names the release record a tag build writes beside each
  asset's own sidecar; `retention_days` overrides the server default and is
  clamped to its maximum. In version-2 workflows a
  dependent job can list upstream jobs in `needs_artifacts:` (a subset of
  `needs:`) to extract their artifact bundles automatically into
  `$CKGIT_NEEDS_DIR/<job>` (exported as `CKGIT_NEED_<JOB>`).
- `sisters:` lists other projects hosted on this server whose source the build
  needs. Each is materialised read-only beside the checkout — reachable as
  `../<name>` and exported as `CKGIT_SISTER_<NAME>` — from its default branch, or
  a branch, tag, or commit you pin. No network is used and only same-server
  projects are allowed. Write `- name` for the default branch, or the two-line
  form below it to pin. The project may name itself only with a pinned `ref`,
  to read another of its own branches (see [Artifacts, sisters, and caches](ci-artifacts-and-cache.md)).
- `cache:` lists persistent build caches (e.g. a ccache store) kept across runs.
  Each is a directory exported as `CKGIT_CACHE_<NAME>`, plus any variables bound
  with `env:`. Persistence needs `ci_cache_root` set on the server; without it a
  declared cache still works, only per-run, so a workflow is portable (see [Artifacts, sisters, and caches](ci-artifacts-and-cache.md)).

The format is a strict, bounded subset of YAML — not GitHub Actions. Unknown
keys, tabs for indentation, wrong types, or anything past the documented size
limits are rejected, and the run is recorded `error` with the reason. Keep a
workflow well under 64 KiB, 64 jobs, and 128 steps per job.

Check a workflow before pushing it: `ckgit ci lint` parses `.ckgit/ci.yml`
from the working tree (or a file, or a commit with `--rev REV`) with the
runner's own parser, and prints a summary of its triggers (with the next times
of each schedule) and jobs, or the first error with its line. It works offline,
so it cannot know the server's default branch, whether sister projects exist, or
the server's limits.

## Next steps

- [Read results, follow logs, and cancel a run](../guides/watch-ci.md)
- [Keep artifacts and reuse build caches](ci-artifacts-and-cache.md)
- [Create a release](releases.md)
- [Publish a project website](pages-hosting.md)
- [Configure the runner and sandbox](ci-runner.md)
- [Share CI load with remote runners](ci-remote-runners.md)
- [Workflow reference and troubleshooting](06-ci-yml-reference.md)

## Inspect a distributed workflow

`ckgit ci list`, `status` and the dashboard overview list whole workflows;
child jobs do not consume the run-list limit.

`ckgit ci show RUN --project PROJECT` lists the jobs of a version-2 workflow,
with their status, requested runner labels, assigned runner, attempt and child
run ID. The dashboard workflow page shows the same job mapping; each job links
to its own steps and artifacts, and child pages link back to the workflow. `--json` includes the same mapping in `jobs`. Labels describe requested
placement; they are not an isolation attestation.

Select a job by its workflow name without looking up its child run ID:

```sh
ckgit ci show RUN --project ck-git-hosting --job windows-installers
ckgit ci log RUN --project ck-git-hosting --job windows-installers --follow
ckgit ci artifacts RUN --project ck-git-hosting --job windows-installers
ckgit ci download RUN windows-installers --project ck-git-hosting --job windows-installers --into downloads
```

Without `--job`, `ci log` shows the job that is running, or else the one that
failed, and says which; when there are several it lists them and how to choose.
With `--follow` it goes on from job to job until the run is over.

The download directory must already exist. A finished child's artifact can be
inspected and downloaded while other jobs still run; release publication still
waits for the whole workflow. An unknown job fails explicitly. Omitting `--job`
on `show`, `artifacts` and `download` means the workflow as a whole. Named-job selection needs
both the updated client and server; ordinary inspection still works against
older servers.

## Trigger, rerun, and prune runs

The dashboard starts a run for a branch or tag and repeats a finished run, its
failed jobs, or one job; see
[Start a run, or run it again](08-web-dashboard.md#start-a-run-or-run-it-again).
A start there builds what a push of the ref would build, under the triggers of
`on:`. `ci trigger` below differs: it needs `workflow_dispatch` in the workflow
and then builds any ref. Repeating follows the same rules in both places.

On the server, administrators can trigger a `workflow_dispatch` workflow manually, rerun a
finished run (or one job of a version-2 workflow), or prune old runs and
ephemeral artifacts on demand:

```sh
# Manually trigger a workflow on the default branch or a specific ref
sudo -u ckgit ckgit-admin ci trigger myproject --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci trigger myproject --ref release/v1 --config /etc/ck-git-hosting/server.ini

# Rerun a completed workflow, only its failed jobs, or a single job
sudo -u ckgit ckgit-admin ci rerun myproject RUN_ID --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci rerun myproject RUN_ID --failed --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci rerun myproject RUN_ID --job linux --config /etc/ck-git-hosting/server.ini

# Preview and execute run / artifact pruning (preserves active and release-backed runs)
sudo -u ckgit ckgit-admin ci prune --all --keep-runs 50 --dry-run --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci prune myproject --keep-days 14 --artifacts-only --yes --config /etc/ck-git-hosting/server.ini
```

A rerun is a run of its own, of the same commit and ref; the run page, `ci show`
and `ci show --json` link the two. The original is never changed.

- **The whole run** builds every job again, with the sister projects' present
  commits, and publishes like the original.
- **`--failed`** runs the jobs that failed, were cancelled or were skipped, and
  every job that needs one of them. The results and artifacts of the jobs that
  succeeded are taken over. Together they are the complete workflow, so a
  release or a Pages site is published when all of it succeeds. A job that had
  succeeded is built again only when its outcome cannot be taken over: its
  artifact is needed and has expired, or it builds the Pages site.
- **`--job NAME`** runs that job alone; what it takes with `needs_artifacts:`
  comes from the original run. It publishes a release or a site only when the
  results of all other required jobs can be taken over and none of them was
  built from the repeated job's earlier artifact. Otherwise it stores its own
  artifacts and publishes nothing, and the command says so: an incomplete set
  is never published as a complete one.

In no case does an older run's site replace a newer one, or a failed rerun
remove a release. See [Artifacts, releases, and Pages](06-ci-yml-reference.md#artifacts-releases-and-pages).

For automatic background retention settings (`ci_retain_runs` / `ci_runs_keep`
and `ci_artifact_retain_days` / `ci_artifact_retention_days`), see
[Build artifacts and caches](ci-artifacts-and-cache.md).

## Dependency admission (`ckgit-admin ci dependencies`)

Version-2 jobs that declare `dependency_lock: <path>` opt into protocol-3
`dependency_admission=permit-v1` admission. Before a remote runner starts such a
job, the server verifies that the committed lock SHA-256 is approved for the
project, commit, and target platform/architecture, binds the runner's supplied
inventory digest into a single-use start permit recorded under
`<state_root>/ci/permits/`, and requires that permit to be consumed before
uploading outputs or finishing successfully.

Manage committed lock requests (`request`/`check`), local lock-file
registrations (`register`), and per-package review decisions
(`approve`/`reject`/`revoke`) with `ckgit-admin ci dependencies`:

```sh
sudo -u ckgit ckgit-admin ci dependencies list myproject --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci dependencies request myproject ... --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci dependencies register myproject ... --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci dependencies approve myproject ... --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci dependencies check myproject ... --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci dependencies reject myproject ... --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci dependencies revoke myproject ... --config /etc/ck-git-hosting/server.ini
```

Dependency admission is an opt-in operator workflow; standard offline builds
with pre-installed runner toolchains do not require it.
