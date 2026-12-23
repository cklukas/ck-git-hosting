---
description: "The complete .ckgit/ci.yml syntax: triggers, jobs, steps, checkout depth, sisters, caches, artifacts, Pages, runner labels, and limits."
---
# `.ckgit/ci.yml` reference

Workflow syntax, triggers, outputs, and limits. For a first workflow, see
[Run your first CI workflow](04-ci-cd.md). See also the
[execution environment](../reference/ci-runtime.md) and
[worked examples](../reference/ci-examples.md).

## File location and reading rules

The workflow is read from the **pushed commit object** —
`git cat-file -p <commit>:.ckgit/ci.yml` — never from a working tree and
never from any other commit. A build always matches the exact commit that
triggered it, and a workflow edited on a branch takes effect starting with
the commit that changed it, not retroactively.

A commit that has no `.ckgit/ci.yml` at all records the run as **skipped**,
with no error. This is normal for a project that has not opted into CI, and
for a commit that predates the file being added.

Check a workflow before pushing it with `ckgit ci lint`, which parses it with
the runner's own parser -- from the working tree, a file, or a commit
(`ckgit ci lint --rev HEAD`, read the same way the runner reads it) -- and
prints either a summary of its triggers and jobs or the first error with the
offending line. Only the server can decide what depends on it: which branch
is the repository's default branch (for a workflow without `on:`, and for
Pages), whether the sister projects exist, and the limits in
[Bounds table](#bounds-table) that the server configures (step timeout, log and
artifact sizes, retention cap, network policy).

## Superseded branch runs (`auto_cancel`)

By default, a new branch push cancels older pending and running runs for the
same project and full branch ref. Pending runs become **cancelled** immediately;
running jobs receive a cancellation request, stop their step processes, and
release the branch before its newest run starts. Other branches, other projects,
and tag/release runs are unaffected. Run history and existing logs are retained.

To build every pushed commit in order, add this top-level setting to the
project's existing `.ckgit/ci.yml`:

```yaml
auto_cancel: false
```

Omitting the setting or setting `auto_cancel: true` enables cancellation.
Only `true` and `false` are accepted. The incoming commit's workflow determines
whether it supersedes older runs, including jobs queued before this feature was
installed. Turning it off does not resurrect previously cancelled jobs. A missing
or invalid workflow uses the default policy; its own run still reports the normal
skipped/error result. At most one run per project and branch executes at a time,
even with cancellation disabled.

A run started by `on.schedule` or by hand is a run of its branch like any other:
a push to that branch supersedes it, too. Where a nightly build has to come to
its end whatever is pushed meanwhile, set `auto_cancel: false`.

## Syntax

The format is a small, strict, hand-rolled subset of YAML — not a full YAML
parser, and not GitHub Actions: there is no `uses:`, no marketplace, no
`${{ }}` expression language, and no implicit type coercion. Anything the
parser does not explicitly understand is rejected, not guessed at.
`ckdocs.yml`, the documentation-site generator's own configuration (see
[Documentation sites from Markdown](07-docs-sites.md)), is written in this
exact same subset — one syntax, two schemas.

**Accepted:**

- Block mappings (`key:` / indented `key: value` lines) and block sequences
  (`- item`), and flow mappings `{a: b, c: d}` and flow sequences `[a, b]`,
  nested up to 16 levels deep.
- Plain scalars (unquoted text), single-quoted scalars (`'...'`, with `''`
  as the only escape, meaning a literal `'`), and double-quoted scalars
  (`"..."`).
- Exactly four backslash escapes inside a double-quoted scalar: `\\`, `\"`,
  `\n`, `\t`. Any other escape (`\r`, `\u...`, `\/`, ...) is rejected.
- Block scalars (`|`, `|-`, `|+`, `>`, `>-`, `>+`) for multi-line values such as
  `script:` bodies, as YAML 1.2 defines them. `|` preserves line breaks
  literally; `>` folds lines at the base indentation with a space while keeping
  blank lines and more-indented lines verbatim. Chomping defaults to clip (one
  trailing newline), `-` strips trailing newlines, and `+` keeps all trailing
  newlines. The body is every following line indented at least as far as its
  first non-blank line; that indentation is removed, and **everything behind it
  is text**: a line that starts with `#` (a shebang, an `#include` in a
  here-document, a comment for the shell) and a tab reach the script as they
  are written. A body whose first line starts with spaces of its own needs the
  indentation as a number, counted from the key: `script: |2`, or `|2-`.
- `#` comments: a `#` starts a comment only outside quotes, flow brackets and
  block scalars, and only at the start of a line or immediately after a space —
  `value#not-a-comment` keeps the `#`, `value # comment` strips it.
- Spaces-only indentation, LF or CRLF line endings, UTF-8-only content.

**Rejected, with the exact reason:**

- **Tabs for indentation** — `"tabs may not be used for indentation"`. (A tab
  behind the indentation of a block scalar is part of its text.)
- **Bare carriage returns** — a CR must be followed by LF. Regular Windows
  CRLF line endings are accepted and normalize to LF in script blocks.
- **A line of a block scalar that is indented less than its first line**, but
  deeper than the key — `"block scalar line is under-indented"`. A `#` line
  indented like that is a comment and ends the block scalar, so text after it
  is rejected too, with the number of the comment's line: indent a comment
  inside a script like the script.
- **A block scalar without text**, and an unquoted value that starts with `|`
  or `>` but is not one, such as `>= 1.2`: quote it.
- **Duplicate keys** in the same mapping, and **unknown keys** anywhere the
  schema defines a fixed set (see the schema table below) — both rejected
  outright, never silently overwritten or ignored.
- **Anchors, aliases, tags, `---`/`...` document markers, and `<<:` merge
  keys** are never recognized as such — there is no anchor/alias resolution
  in this parser at all. In practice this means: a merge key is rejected by
  the key-character rule (`<` is not allowed in a key); a document marker on
  its own line has no `:` and fails as an invalid entry; `key: &anchor
  value` or `key: !!str value` are parsed as the literal plain-scalar text
  `&anchor value` / `!!str value`, which is then accepted or rejected purely
  by whatever that field's own validation does with an ordinary string (a
  job or artifact name rejects it on charset grounds; a plain `env:` value,
  which has no charset restriction, would actually accept it as that literal
  string — this is a real difference from "rejected", worth knowing if you
  ever see one of these bytes survive into a build unexpectedly).
- A **flow sequence's items are always scalars**, never nested mappings or
  sequences — `[a, {b: c}]` does not give you a list containing a mapping;
  the text `{b: c}` (braces included) becomes one literal scalar string. A
  flow *mapping's* values, by contrast, can be nested (`{a: [1, 2]}`,
  `{a: {b: c}}`), up to the same 16-level depth limit.
- **A block sequence item that starts with a flow mapping on the same
  line**, for example `- { name: lib, ref: v1.2.0 }`, does **not** parse the
  way it looks like it should: the parser finds the first colon-followed-by-
  space to decide whether the item is itself a small mapping, and that scan
  does not track bracket depth, so it locks onto the colon *inside* the
  braces (after `name`) rather than treating the whole `{ ... }` as one
  value. The result is a rejected key `{ name` (the literal `{` fails the
  key-character rule). **Always use the two-line block form** for a `sisters:`
  or `cache:` entry that needs more than a bare name — see the schema table
  and worked examples below. (`pages: { path: public }` and similar *are*
  fine: there the real key comes before the brace, so the scan finds the
  genuine key/value colon correctly. The failure is specific to a flow
  mapping opening immediately after a sequence dash.)
- Anything over the size and count bounds in [Bounds table](#bounds-table) below.

## Schema table

| Key | Type | Required | Default | Validation |
|---|---|---|---|---|
| `version` | integer | yes | — | `1` for one runner; `2` for distributed jobs |
| `on.branches` | list of strings | no | none | exact branch name or glob pattern using `*` (for example `release/*`); see [trigger matrix](#trigger-matrix) |
| `on.tags` | list of strings | no | none | exact tag name, or a name ending in a single trailing `*` wildcard (for example `v*` or `*`) |
| `on.workflow_dispatch` | boolean or `{}` | no | `true` when `on:` is absent, else `false` | `true`, `false`, or empty mapping `{}`; allows manual runs via `ckgit-admin ci trigger` |
| `on.schedule` | list of cron strings or `{cron}` mappings | no | empty | up to 16 standard 5-field UTC cron expressions (`min hour dom month dow`) evaluated against the default branch; see [Cron expressions](#cron-expressions) |
| `env` (top level) | mapping | no | empty | keys: `[A-Za-z_][A-Za-z0-9_]*`; values: any scalar |
| `sisters[]` | list of a bare name or a `{name, ref, depth, since, tags}` mapping | no | empty | `name`: a valid project name (same rule as a hosted project's own name); `ref` (optional): a branch, tag, or commit-like ref, not starting with `-`/`/`, no `..`; each name at most once; the project's own name only with a `ref`; `depth`/`since`/`tags` as for `checkout` below, for the history of the sister's commit |
| `checkout.depth` | integer | no | `1` | `0` (full history) to `100000`; the number of commits the checkout carries, ending at the commit under build |
| `checkout.since` | date | no | — | `YYYY-MM-DD`; every commit since that date instead of a fixed depth; not together with `depth` |
| `checkout.tags` | boolean | no | `false` | `true` also fetches the tags inside that history (for `git describe`) |
| `checkout.mode` | `git` or `archive` | no | `git` | `archive` removes `.git` after the checkout: the plain tree earlier runners produced |
| `auto_cancel` | boolean | no | `true` | `true` or `false`; supersede older runs on the same branch |
| `runs_on` | a label, or a list of up to 16 labels | no; version 1 only | any eligible runner | each label: 1–32 bytes of lowercase letters, digits, `.`, `_`, `-`, starting with a letter or digit; only a runner carrying every label takes the run (see [Choose a runner](#choose-a-runner-runs_on)) |
| `cache[]` | list of a bare name or a `{name, env}` mapping | no | empty | `name`: a valid CI name (letters, digits, `. _ -`); `env` (optional): list of variable names to also bind to the cache path |
| `pages.path` | string | required *within* `pages:` | — | a safe relative path: no leading `/`, no `.`/`..` component, no backslash |
| `pages.job` | string | required within version-2 `pages` | — | name of the producing job; forbidden in version 1 |
| `jobs[]` | list of mappings | required, non-empty | — | unique `name` per job (including matrix-expanded names) |
| `jobs[].name` | string | required | — | valid CI name |
| `jobs[].env` | mapping | no | empty | same rule as top-level `env`; merged **over** it at run time |
| `jobs[].matrix` | mapping of `AXIS: [values...]` | no | none | up to 8 valid env-name axes with non-empty scalar lists; expands the job into `name-<val1>-<val2>` variants with axis values merged into `env` (and suffixed artifact names), capped at 64 total jobs |
| `jobs[].runs_on` | label or non-empty label list | required in version 2; forbidden in version 1 | — | runner must carry every label; no workflow-level default |
| `jobs[].needs` | list of job names | no; version 2 only | empty | existing distinct jobs (naming a matrix job's base name expands to all of its variants); no self-dependency or cycles |
| `jobs[].needs_artifacts` | list of job names | no; version 2 only | empty | subset of `needs` whose jobs declare `artifacts:`; extracted into `$CKGIT_NEEDS_DIR/<job>` and exported as `CKGIT_NEED_<JOB>` |
| `jobs[].optional` | boolean | no; version 2 only | `false` | `true` or `false`; inherited by matrix variants; a required job may not `needs:` an optional one, `pages.job` may not be optional, and at least one job must stay required (see [Optional jobs](#optional-jobs-optional)) |
| `jobs[].dependency_lock` | string | no; version 2 only | empty | safe relative path to a committed dependency lock file; requires approved `permit-v1` admission before execution |
| `jobs[].timeout_minutes` | integer | no | none | 1–1440; all steps of the job together; can only shorten the server's limit (see [Time limits](#time-limits)) |
| `jobs[].steps` | list of mappings | required, non-empty | — | — |
| `jobs[].artifacts` | mapping | no | none | see below |
| `steps[].name` | string | no | falls back to the job's name | no charset restriction, just a length cap |
| `steps[].run` (list form) | list of strings | exactly one of `run`/`script` required | — | executed as a literal argument vector, **no shell** |
| `steps[].run` (scalar form) | string | (same) | — | executed with the selected shell |
| `steps[].script` | string, typically a `\|` block | (same) | — | executed with the selected shell |
| `steps[].when` / `steps[].if` | string | no | `on_success` | `on_success` (`success`), `on_failure` (`failure`), or `always`; give at most one of `when` or `if` |
| `steps[].timeout_minutes` | integer | no | none | 1–1440; this step alone; can only shorten the server's limit (see [Time limits](#time-limits)) |
| `jobs[].shell` | string | no; version 2 only | runner default | Job default for script steps: `sh`, `pwsh`, or explicitly `powershell` |
| `steps[].shell` | string | no; version 2 only | job shell, then runner default | Overrides the job shell; forbidden with an argv list |
| `artifacts.name` | string | no | the owning job's name | valid CI name; **must not be `release`** — that name is reserved for the tag build's own release record |
| `artifacts.paths` | list of strings | required, non-empty | — | each a safe relative path under the checkout |
| `artifacts.when` | string | no | `on_success` | `on_success` (`success`), `on_failure` (`failure`), or `always`; see [Artifacts of a failed job](#artifacts-of-a-failed-job) |
| `artifacts.retention_days` | integer | no | `0` (use the server default) | `0` is rejected if written explicitly; capped to the server's configured maximum; **ignored entirely on a tag/release build**, which is always durable regardless of this value |

**Reserved names**, enforced at different times:

- An artifact named `release` is rejected while **parsing** the workflow
  (`interpretArtifact`), whether written explicitly or defaulted from a job
  named `release`.
- A sister named `src`, `home`, or `tmp` — the sandbox's own fixed mount
  points — parses successfully (these are ordinary valid names) and is only
  rejected when the server **prepares** the job for a runner. A syntax-only
  check of a workflow cannot catch this; only a real run can. The same is
  true of a sister that names the project it belongs to **without** a `ref`,
  and of a sister that is not hosted on the server or whose `ref` does not
  resolve.
  With a `ref`, the project may list itself: that branch, tag, or commit of
  its own repository is placed at `../<name>` and exported as
  `CKGIT_SISTER_<NAME>` like any other sister. This lets one branch's build
  read another branch's files, for example a documentation portal that also
  renders the default branch's docs with
  `ckdocs build --ref-tree main="$CKGIT_SISTER_<NAME>"` (see
  [Publishing](../ckdocs/publishing.md#several-sites-from-several-branches)).

## Trigger matrix

| `on:` in the file | Branch push | Tag push | Manual / scheduled |
|---|---|---|---|
| absent entirely | only the repository's **default branch** triggers | **every** tag triggers a release | `workflow_dispatch` allowed; no schedule |
| `on: { branches: [...] }` (no `tags:`) | branches matching a listed pattern trigger | **no tag ever triggers**, including one matching a branch name | only if `workflow_dispatch` or `schedule` is set |
| `on: { tags: [...] }` (no `branches:`) | **no branch ever triggers, not even the default branch** | only tags matching a listed pattern trigger | only if `workflow_dispatch` or `schedule` is set |
| `on: { branches: [...], tags: [...] }` | branches matching a listed pattern trigger | only tags matching a listed pattern | only if `workflow_dispatch` or `schedule` is set |

Branch patterns support exact names and `*` wildcard globs (for example
`release/*`, `feat/*`, or bare `*`). Tag patterns support exact names or a
single trailing `*` wildcard (for example `v*` or bare `*`).

- `on.workflow_dispatch` (`true` or `{}`) enables manual triggers via
  `ckgit-admin ci trigger NAME [--ref REF]` on the server, bypassing branch
  filters for the chosen ref.
- `on.schedule` accepts up to 16 [cron expressions](#cron-expressions), either
  as bare strings or `{ cron: "15 3 * * 1-5" }` mappings. The server's runner
  evaluates them once per UTC minute against each CI-enabled project's default
  branch, also while it runs a job (with `auto_cancel: false` and
  `client_id="schedule"`). Times missed while it was stopped lead to at most
  one catch-up run; see [Scheduled runs](ci-runner.md#scheduled-runs).

### Cron expressions

An expression has five fields, `minute hour day-of-month month day-of-week`, all
in UTC. It means what it means to `cron`:

- A field is `*`, a value, a range `a-b`, or a comma-separated list of these.
  Each may have a step: `*/15`, `10-40/10`, or `5/20` (from 5 to the end of the
  field).
- Months may be written `JAN` to `DEC` and weekdays `SUN` to `SAT`, in any case.
  Both `0` and `7` are Sunday, and `FRI-SUN` is Friday to Sunday.
- **When both the day of the month and the day of the week are restricted, a day
  that matches either is enough**: `0 3 1 * MON` runs on the first of the month
  *and* on every Monday. A field that starts with `*` is not a restriction.

`ckgit ci lint` shows the next times of each expression, and warns about one that
never comes (`0 0 31 2 *`).

Branch **deletions** queue no CI job at all — no run record of any kind.
Tag **deletions** also queue no job, but do delete that tag's release record
and every one of its assets, if it has one.

One CI job is queued **per updated ref in a push**, unconditionally — the
receive hook never parses the workflow or evaluates `on:` itself; that
happens only once a runner claims the job, on the server itself (a remote
runner never even sees a job that resolves to skipped). This is why a push to a
non-triggering branch still produces a visible run in the dashboard: the job
really was queued, and the run really was created — it simply resolved to
**skipped** once the runner read the workflow and matched the ref.

A tag additionally has to be a syntactically valid release tag (letters,
digits, `. _ -` only, no `/`, at most 128 bytes) to trigger a release, even
if it matches an `on.tags` pattern; an invalid tag's run is skipped with a
stated reason.

Jobs are claimed from the spool **oldest first**, with two rules on top: a job
waits while its project already has a run in progress on the same ref (so runs
of one ref finish in push order), and the server's own runner leaves a new job
for `ci_claim_delay_ms` to a free remote runner first (see
[Share CI load with remote runners](ci-remote-runners.md)).

### Choose a runner: `runs_on`

`runs_on:` sends the workflow's runs only to a runner that carries every
label it names. Without it, compatible legacy runners remain eligible; runners
registered with the `windows` or `macos-vm` label skip unlabelled work.

```yaml
version: 1
runs_on: [macos, arm64]   # or a single label: runs_on: linux-builder
jobs:
  - name: build
    steps:
      - run: make
```

A runner's labels are set on the server, never by the runner itself: the
server's own runner has `ci_runner_labels` in `server.ini`, and an
administrator gives a remote runner its labels with `ckgit-admin runner
labels` (see [Labels](ci-remote-runners.md#labels)). Every runner's name
also counts as a label, so `runs_on: linux-builder` picks that one runner and
`runs_on: primary` the server's own.

For Windows jobs that require a particular sandbox, use the reserved `lpac`
or `hyperv-hcs` label as well as the platform labels. These labels are checked
against the runner's configured backend before a lease is issued; see
[Require a Windows isolation backend](ci-remote-runners.md#require-a-windows-isolation-backend)
for registration, compatibility and upgrade requirements.

The labels are read from the pushed commit's workflow when the push queues
the run. Until a runner with all of them is free, the run stays pending, and
its detail line says which labels it waits for. Other runners skip it and
take later jobs. A run that no runner can take waits until an administrator
gives a runner the labels or cancels the run. `ckgit ci lint` shows the
labels a workflow asks for.

### Build on Linux and Windows from one push

Version 2 creates one parent run and a separate child run for each job. Jobs
without dependencies can run concurrently on different machines. Each gets its
own checkout of the same pushed commit. `needs: [build]` waits for that job to
succeed without transferring its working directory; add `needs_artifacts:
[build]` (a subset of `needs:`) to extract that job's published artifact
tarball into `$CKGIT_NEEDS_DIR/build` and export `$CKGIT_NEED_BUILD`; a remote
runner fetches it from the server first (see
[Remote runners](ci-remote-runners.md)). Dependency cycles and unknown names are rejected. Jobs can
also define `matrix:` axes (expanding into `name-<val1>-<val2>` variants with
axis values in `env`), steps can set `when:`/`if:` (`on_success`, `on_failure`,
or `always`), and jobs needing operator-reviewed toolchains can declare
`dependency_lock: <path>` for protocol-3 `permit-v1` admission. Version 1
retains its single-runner behavior. Distributed jobs require a version-2 server
and runner protocol (and protocol 3 for `dependency_lock`).

```yaml
version: 2
on: { branches: [main] }
jobs:
  - name: linux
    runs_on: [linux]
    steps:
      - run: [make, all]
  - name: windows
    runs_on: [windows, x64]
    steps:
      - run: [cmake.exe, -P, packaging/windows/build-ci.cmake]
    artifacts:
      name: windows-installers
      paths: [dist]
```

The Windows command above is ck-git-hosting's own build entry point; other
projects supply their own build commands. It builds ckgit, ckdocs, and the
Windows runner with MSVC, then creates three installers and a portable ZIP
using Inno Setup and CPack. The `dist` artifact includes package checksums,
source fingerprints, the commit, and build timing. These commands execute on
Windows inside the [AppContainer runner](ci-remote-runners.md#windows-runner).

Version 2 requires explicit, non-empty `runs_on` labels on every job and rejects
workflow-level `runs_on`. Version 1 still permits unlabelled workflows, but
Windows runners skip them. Linux scripts default to
`sh`; Windows scripts default to `pwsh` (PowerShell 7). Set `shell` on the job
to choose a default for its script steps, or on an individual script step to
override that default. Set `shell: powershell` explicitly for Windows PowerShell
5.1. The selected shell must be present in the runner's staged tools; missing
tools fail the job. Argument-list steps need no shell and ignore the job default.

For Pages in version 2, select exactly one producer with
`pages: { job: linux, path: public }`. A successful tag workflow combines its
jobs' release outputs; it does not publish a successful release while another
required job remains pending or has failed.

### Time limits

The server limits each step to `ci_timeout_seconds` (30 minutes unless it is
configured otherwise). A workflow can set shorter limits, so a hanging test does
not occupy a runner until then:

```yaml
jobs:
  - name: test
    timeout_minutes: 20
    steps:
      - run: [make, all]
      - run: [make, check]
        timeout_minutes: 5
```

`timeout_minutes` on a step limits that step. On a job it limits all its steps
together, counted from the start of the first one; the checkout before and the
packing of artifacts afterwards are not included. Whichever limit is reached
first ends the step and the run with the status `timeout`, and the run's details
name it: `step 'check' exceeded its timeout_minutes: 5`. A value above the
server's limit has no effect.

Steps with `when: on_failure` or `when: always` still run after a step exceeded
its limit, within what is left of the job's. When the job's own limit is used up,
no further step of it starts.

### Optional jobs: `optional`

A version-2 job marked `optional: true` builds when it can, but never decides
or holds up the run. Use it for a platform whose runner is not always online,
such as a Windows machine that is switched off now and then:

```yaml
  - name: windows-installers
    runs_on: [windows, x64]
    optional: true
    steps:
      - run: [cmake.exe, -P, packaging/windows/build-ci.cmake]
    artifacts:
      name: windows-installers
      paths: [dist]
```

- **Status.** The run's status comes from its required jobs alone. When an
  optional job fails, times out, errors, or is cancelled, the run still
  succeeds if every required job did, and the run's detail says so, for
  example `2/2 jobs completed, optional windows-installers failed`.
- **A job nobody started.** Once every required job has finished, an optional
  job that no runner has claimed yet is marked `skipped` (detail: *optional
  job not started: no runner took it before the required jobs finished*) and
  the run completes. It keeps waiting instead while a runner that could take
  it is live: an enabled runner carrying all of its labels that was seen in
  the last 10 minutes or holds a job right now. A Windows runner that is only
  busy therefore still gets to build it; the detail then reads
  `waiting for optional windows-installers (a matching runner is online)`.
  When that runner stops being seen for 10 minutes, the job is skipped.
- **A started job.** An optional job a runner has claimed is waited for like
  any other job.
- **Releases.** A tag build publishes its release from the required jobs. A
  successful optional job's artifact joins the release as usual; a failed or
  skipped optional job (or one whose artifact cannot be collected intact) is
  simply left out and never blocks publication.
- **Rules.** A required job may not `needs:` an optional job, because it would
  then depend on something that may never run; make it optional too, or drop
  the dependency. An optional job may need required or optional jobs. The
  Pages producer (`pages.job`) may not be optional, and a workflow needs at
  least one required job. Matrix variants inherit the flag. Rerunning one
  named job (`ckgit-admin ci rerun --job`) treats it as required, because
  that job is then the whole run.
- **Display.** `ckgit ci show` and `ckgit ci watch` mark such jobs
  `[optional]` (and `"optional": true` in `--json`), `ckgit ci lint` lists
  them the same way, and the web run page shows *(optional)*. A skipped job
  shows `skipped` and *not started* where a runner would be.

A server older than this key rejects `optional:` as unknown, and so does an
older remote runner, which parses the workflow it is handed. Upgrade the
server and every remote runner before committing a workflow that uses it.

## Checkout and history

Every checkout is a **shallow Git clone of exactly the commit under build**,
fetched by its hash, so a step can run `git log`, `git describe` or
`git rev-parse` in it. By default it carries only that commit (`depth: 1`);
ask for more history when a step needs it — the sandbox has no network, so a
step cannot fetch more later:

```yaml
checkout:
  depth: 50          # 50 commits ending at the commit under build; 0 = full history
  tags: true         # also the tags inside that history, for git describe

sisters:
  - libckvision                 # its default branch's newest commit, depth 1
  - name: cworks
    ref: 3f2a9c1e0b7d4e5f6a7b8c9d0e1f2a3b4c5d6e7f
    depth: 200                  # history of that commit
```

- `since: 2026-01-31` takes every commit since that date instead of a fixed
  `depth`.
- A tag build also fetches its own tag, so `git describe --tags` names it even
  at depth 1; a branch build gets `refs/remotes/origin/<branch>`. `CKGIT_BRANCH`
  or `CKGIT_TAG` name the ref too (see the
  [runtime reference](../reference/ci-runtime.md#environment)).
- `mode: archive` removes `.git` after the checkout: the plain tree earlier
  runners produced, for a build that packs the whole checkout and must not
  include `.git`.
- Sisters are resolved to one commit each when the run is queued. All jobs of
  the run, and every later attempt of each — on whichever runner — build
  against the same sister source, whatever is pushed to the sister meanwhile.
  Repeating only some jobs of a run keeps its sister commits; repeating the
  whole run resolves them anew.
- No hooks, submodules, or user or system Git configuration take part in a
  checkout.

## Artifacts, releases, and Pages

**Packing.** An `artifacts:` block is packed after **every** step in its job
has succeeded; unless it says otherwise with
[`when:`](#artifacts-of-a-failed-job), a job with any failed step never has its
artifact packed, not even partially. Packing runs `tar` over the declared `paths`,
relative to the checkout, outside the sandbox (it is the runner's own
scratch tree being packed, not untrusted step execution), capped at the
server's configured artifact-bundle byte limit. A bundle over the cap, or a
`tar` failure (for example a declared path that does not exist), is
recorded as a failed artifact and nothing is stored — the run itself is
unaffected by an artifact failure, since its steps already decided it.

**Branch build vs. tag/release build** — the same `artifacts:` block
behaves differently depending on what triggered the run:

| | Branch build (ephemeral) | Tag build (release, durable) |
|---|---|---|
| Where it lands | the run's own artifact store, alongside its logs | the project's durable release store, under the pushed tag |
| Expiry | `retention_days` (the workflow's value, or the server default; always capped to the server's maximum) | never — a release asset has no expiry at all |
| Removed by | the periodic retention sweep (age, per-project or global byte budget, or run-count pruning) | only an explicit tag deletion, or removing the project |
| A failed run | nothing is packed, except with [`when:`](#artifacts-of-a-failed-job) | publishes nothing. A release the same tag already has stays as it is, so a failed or cancelled repetition never takes a good release away. Only when the tag was moved to another commit is the release of the old commit removed: it is no longer what the tag names |

A tag build additionally writes a release record (the tag, its commit, when
it was created, and the annotated tag's message as release notes — empty
for a lightweight tag) alongside the asset. Both a normal CI run record
(with its logs) *and* the separate durable release record exist for a
successful tag push; they are not the same thing. On disk the bytes of a bundle
exist once: the run and the release share one file for as long as both keep it,
and pruning the run leaves the release whole.

A release is published in one step, with all of its assets, and only while the
tag still names the commit the run built. A run that was overtaken by a moved
or deleted tag succeeds without a release and says so in its detail.

### Artifacts of a failed job

`when:` in an `artifacts:` block says for which outcome of the job it is packed:
`on_success` (the default), `on_failure`, or `always`. This keeps the logs or
core files of a failing test:

```yaml
    artifacts:
      name: test-logs
      paths: [build/test-logs]
      when: on_failure
```

A job that timed out counts as failed; of a cancelled one nothing is packed. The
artifact is an ordinary one of that run, with `retention_days`, also in a tag
build: what a failed job leaves is never a release asset or a Pages site. The
declared paths must exist, so create the directory in the first step. A job that
other jobs name in `needs_artifacts:` cannot use `on_failure`.

### Pages

A `pages: { path: ... }` block publishes only when **all** of
these hold for a given run: every job's every step succeeded; the build was
**not** a tag/release build (a tag never publishes Pages, regardless of
which branch it points at); the server has Pages storage configured at all;
this push's branch is exactly the repository's own default branch; and the
declared `path`, relative to the checkout, exists as a directory once the
steps finish. If the path does not exist, or the default branch cannot be
resolved, publishing is silently skipped — not an error, the run still
reports whatever the steps themselves produced. If the site directory
*does* exist and publishing itself fails (for example the site is over the
Pages size or file-count cap), the run's outcome is overwritten to `error`
even though every step passed — a build that silently kept the previous
live site is worse than a failed run, so that failure is never hidden.
A run never replaces the site of a run that was queued after it. A repeated run
counts as old as the one it repeats: running last month's build again does not
put last month's site online. To go back to an older site, revert the commit
and push.
The default branch is read from the hosted repository's `HEAD` when the run
starts; change it with `ckgit default-branch BRANCH`.

## Bounds table

Every one of these throws before a step ever runs — either during parsing
(a `std::length_error` naming which bound, or `std::runtime_error` for any
other malformed input) or, for the run-time-only entries at the bottom, once
the runner acts on the parsed workflow.

| Bound | Value | Applies to |
|---|---|---|
| Whole file | 65536 bytes (64 KiB) | the complete `.ckgit/ci.yml` |
| Per physical line | 4096 bytes | any one line, before indentation/CR checks |
| Total physical lines | 4096 | the whole file |
| Jobs | 64 | `jobs:` (after `matrix:` expansion) |
| Matrix axes | 8 | `jobs[].matrix:` |
| Steps per job | 128 | `jobs[].steps:` |
| `env:` entries | 64 | top-level or per-job `env:`, checked separately |
| Branches / tag patterns | 64 each | `on.branches` and `on.tags` share this one bound |
| Scheduled cron triggers | 16 | `on.schedule:` |
| Items in one `run:` list | 64 | a step's `run:` as a list |
| Name length | 64 bytes | job, cache, and artifact names |
| Key length | 128 bytes | any mapping key |
| Plain/quoted scalar | 4096 bytes | any scalar value, including a `run:` scalar |
| `script:` block | 16384 bytes (16 KiB) | a `\|` block or `script:` value |
| Artifact `paths:` entries | 64 | one artifact block |
| Path length | 1024 bytes | any `paths:`/`pages.path` entry |
| Sisters | 16 | `sisters:` |
| Checkout depth | 100000 commits | `checkout.depth`, `sisters[].depth` (`0` means the full history) |
| Caches | 8 | `cache:` |
| `env:` names per cache | 8 | `cache[].env:` |
| `retention_days` | 3650 (10 years) | `artifacts.retention_days`, as an upper cap |
| `timeout_minutes` | 1440 (a day) | `jobs[].timeout_minutes`, `steps[].timeout_minutes` |
| Flow/block nesting | 16 levels | any nested mapping or sequence |

Two further, server-configured bounds are not part of the workflow schema
itself but shape what a step and its artifact can do in practice: the
per-step log cap (`ci_max_log_bytes`, default 1 MiB) and the per-artifact
bundle cap (`ci_artifact_max_bytes`, default 256 MiB) — see
[Configure the runner](ci-runner.md#configure-the-runner) for the full,
current key table. A published Pages site has its own separate caps, entirely
unrelated to the workflow file: 8 GiB total, 1 GiB per file, and 100000
entries.

## Troubleshooting

| Symptom | Likely cause and fix |
|---|---|
| No run appears after a push | CI is not enabled for the project (`ckgit ci status` shows it, `sudo -u ckgit ckgit-admin ci enable NAME --config /etc/ck-git-hosting/server.ini` turns it on), or the runner is not running (`systemctl status ck-ci-runner.service`). |
| Every run is `skipped` | The branch is not a trigger under [Trigger matrix](#trigger-matrix); add it to `on: { branches: [...] }`, or push the default branch. A commit with no `.ckgit/ci.yml` is also skipped. |
| Run is `error` before any step | The workflow is malformed, or over one of the bounds in [Bounds table](#bounds-table); the run's own detail names the reason (`ckgit ci show RUN`). `ckgit ci lint` finds the same parse errors before a push. |
| A step cannot reach the network | Expected: the sandbox denies the network beyond loopback by default. Set `ci_allow_network=true` and restart the runner if a build genuinely needs it — see the networking note in [Filesystem](../reference/ci-runtime.md#filesystem) for exactly what that changes. |
| A `sisters:`/`cache:` entry with extra fields is rejected as an unsupported key | The single-line `- { name: ..., ref: ... }` form does not parse — see the syntax note in [Syntax](#syntax); use the two-line block form instead. |
| A run is `error`: "the step sandbox is unavailable on this runner" | The host refuses a part of the [sandbox](ci-runner.md#the-sandbox-and-its-requirements), which the message names; most often unprivileged user namespaces are disabled. With `ci_allow_degraded=true` steps run there without network or filesystem isolation from the rest of the server, and the runner's log warns of it. |
| A step does not find a tool or a directory that is on the machine, or gets "Read-only file system" outside its checkout | A step sees the installed software read-only, and nothing in home directories, `/srv` or on other disks; see [What a step sees](ci-runner.md#what-a-step-sees). Name further directories in `ci_host_paths`. |
| A log ends with "it left 1 background process running, which was ended" | A step ends with its main process; see [What ends with a step](ci-runner.md#what-ends-with-a-step). Start a server in the step that uses it. |
| `timeout_minutes` or `artifacts.when` is rejected as an unsupported key | The server or the runner that took the job is older than the key; upgrade both. |
| `ckgit-admin ci ...` errors about state, or reports that the metadata state directory is not private and daemon-owned | Pass `--config /etc/ck-git-hosting/server.ini` (or `--state-root`) so it can find the state root, and run it as the `ckgit` service account that owns that directory: `sudo -u ckgit ckgit-admin ci ...`. Plain `sudo` runs it as root, which the private-state check refuses. |
