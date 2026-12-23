---
description: Build related projects together with sisters, speed up repeat builds with caches, and keep build outputs as artifacts with retention.
---
# Build artifacts and caches

## Sister projects and build caches

A suite whose parts live in separate repositories can build them together with
no network access, and keep repeat builds fast, by declaring the dependencies
as `sisters` and a compiler cache as a `cache`:

```text
version: 1
sisters:
  - ckmath
  - name: ckvision
    ref: v0.5.0
cache:
  - name: ccache
    env: [CCACHE_DIR]
jobs:
  - name: build
    env: { CCACHE_MAXSIZE: "8G" }
    steps:
      - script: |
          cmake -S . -B build -G Ninja \
            -DCMAKE_C_COMPILER_LAUNCHER=ccache \
            -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
            -DCKMATH_DIR="$CKGIT_SISTER_CKMATH" \
            -DCKVISION_DIR="$CKGIT_SISTER_CKVISION"
      - script: cmake --build build
```

Each sister is a read-only snapshot from its own hosted project, placed beside
the checkout, so a build finds `../ckmath` (or `$CKGIT_SISTER_CKMATH`) with no
network and no submodules. A project can also list itself with a `ref` to get
another of its own branches beside the checkout, as a
[documentation portal](../ckdocs/publishing.md#several-sites-from-several-branches)
does. The cache is a directory private to this project,
owned by the runner account — on Linux, with the service tree masked (see
[sandbox requirements](ci-runner.md#the-sandbox-and-its-requirements)), the checkout and this project's
own declared caches are the only places a step can write — exported here as
both `CKGIT_CACHE_CCACHE` and `CCACHE_DIR`. Because every run executes at the
same fixed path, ccache's stored objects stay valid from one run to the next:
the first build fills the store and later builds recompile only what changed.
Install `ccache` on the runner host and set `ci_cache_root` for the store to
persist; leave `ci_cache_root` unset and the same workflow still runs, just
without cross-run reuse. The store's size is the
tool's to manage (`CCACHE_MAXSIZE` above).

## Build artifacts and retention

A job's `artifacts:` block collects build outputs when the job succeeds, or, with
`when: on_failure` or `when: always`, what a failed job left, such as its test
logs ([Artifacts of a failed job](06-ci-yml-reference.md#artifacts-of-a-failed-job)). The
runner packs the declared paths into a single `<name>.tar` bundle stored beside
the run, checksums it, and shows it on the CI run page with a download link. A
bundle over `ci_artifact_max_bytes` is dropped and the run notes why; the build
still counts as successful.

In a version-2 workflow a downstream job can pass
upstream job names in `needs_artifacts:` (every entry must also appear in
`needs:` and declare `artifacts:`). Before the job's steps execute, the runner
extracts each upstream tarball safely (regular files only, bounded by the
artifact cap) into `$CKGIT_NEEDS_DIR/<job>` and exports `CKGIT_NEED_<JOB>`
(uppercased, non-alphanumerics mapped to `_`). A remote runner fetches the
bundles from the server first, in parts, and checks size and SHA-256; it can
obtain only the artifacts its own job declares. Linux and native macOS runners
of this version can do so. Windows runners and macOS runners that build in a
virtual machine cannot yet, and neither can runners older than the server: they
are not given such a job, and the run says that it waits for a runner that can.

The bytes of a bundle exist once on the server. The run as a whole, the job that
built it and, for a tag build, the release share one file, which counts once
against the budgets below and disappears with its last user.

Artifacts are **ephemeral** and bounded three ways so a busy project cannot fill
the disk:

- **Time** — each artifact expires after `ci_artifact_retention_days` (also
  accepted as `ci_artifact_retain_days`, default 7), or the workflow's own
  `retention_days`, capped by `ci_artifact_max_retention_days`.
- **Budget** — when a project exceeds `ci_artifact_max_project_bytes` or the
  server exceeds `ci_artifact_max_total_bytes`, the oldest artifacts are evicted
  until under budget.
- **Run history** — only the newest `ci_runs_keep` (also accepted as
  `ci_retain_runs`, default 200) run directories per project are kept; older
  ones (and their artifacts and logs) are pruned.

With `ci_artifact_keep_latest` (default on), the artifacts of each project's
newest successful run are never removed by the timer or the budget, so the
latest good build is always downloadable. What a newer failed run keeps
(`when: on_failure`) does not take that place; only in a project without a
successful run the newest run is protected instead. The runner enforces all of this in a sweep every
`ci_cleanup_interval_seconds`.

Operators can also prune historical runs or strip ephemeral artifacts on demand
with `ckgit-admin ci prune`:

```sh
sudo -u ckgit ckgit-admin ci prune --all --keep-runs 50 --dry-run --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin ci prune myproject --keep-days 14 --artifacts-only --yes --config /etc/ck-git-hosting/server.ini
```

`ci prune` never removes active (`Pending`/`Running`) runs or runs referenced by
a durable release under `state/releases/`.

Download a bundle from the run page or directly (single-range HTTP `Range`
requests are supported for resumable downloads):

```text
curl -O http://127.0.0.1:<http_port>/project/myproject/ci/<run-id>/artifacts/<name>
```

From a paired device, `ckgit ci artifacts RUN` lists a run's bundles and
`ckgit ci download RUN NAME` fetches one exactly like `ckgit release download`
(see [releases](releases.md)): through a short-lived tunnel over your ordinary SSH
login, verified against the listed size and checksum before it is written.

Durable release assets, attached to a tag, never expire; see [releases](releases.md).
