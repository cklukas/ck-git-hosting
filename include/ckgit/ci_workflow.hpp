// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/yaml_subset.hpp"

namespace ckgit {

// A CI workflow parsed from a repository's `.ckgit/ci.yml`.
//
// The file format is a deliberately small, strict subset of YAML — enough to
// express "on these branches, run these jobs, each a list of steps" and no
// more. It is NOT GitHub Actions: there is no `uses:`, no marketplace, no
// `${{ }}` expression language, and no implicit type coercion. The parser is
// bounded and fail-closed in the same spirit as the INI metadata store: any
// construct it does not explicitly understand is rejected rather than guessed.
//
// The supported subset, by example:
//
//   version: 1                     # required; 1 = sequential, 2 = distributed
//   on: { branches: [main] }       # optional; default = the repo default branch
//   env: { BUILD_ROOT: /tmp/ck }   # optional; fixed key=value, no interpolation
//   jobs:                          # required, non-empty, run in listed order
//     - name: build                # required, unique per file
//       env: { CC: clang }         # optional, merged over the top-level env
//       steps:                     # required, non-empty
//         - run: [make, all]       # a list is an exact argv, run without a shell
//         - name: tests            # an optional step label
//           run: make check        # a scalar is run with `sh -ec`
//         - script: |              # a block scalar is a multi-line `sh -ec` script
//             make docs
//
// Version 2 requires non-empty per-job runs_on and additionally accepts needs
// (a list of job names), optional (a boolean; see CiJob::optional), and a shell
// on jobs and script steps (sh, powershell, pwsh). Top-level runs_on is version 1 only. Empty needs means independent execution;
// unknown dependencies, self dependencies and cycles are rejected.
//
// Both flow (`{a: b}`, `[a, b]`) and block (`key:` / `- item`) styles are
// accepted for mappings and sequences; scalars may be plain, single-quoted, or
// double-quoted; `|` introduces a block literal. Indentation is spaces only.

// Bounds. Public so tests and the fuzz target can reference them, and so a
// caller can report the limit that a rejected file exceeded. A file, count, or
// length beyond these throws std::length_error; any other malformed input
// throws std::runtime_error.
inline constexpr std::size_t kMaximumCiWorkflowBytes = 64 * 1024;
inline constexpr std::size_t kMaximumCiLineBytes = 4096;
inline constexpr std::size_t kMaximumCiLines = 4096;
inline constexpr std::size_t kMaximumCiJobs = 64;
inline constexpr std::size_t kMaximumCiStepsPerJob = 128;
inline constexpr std::size_t kMaximumCiEnvEntries = 64;
inline constexpr std::size_t kMaximumCiBranches = 64;
inline constexpr std::size_t kMaximumCiArgvItems = 64;
inline constexpr std::size_t kMaximumCiNameBytes = 64;
inline constexpr std::size_t kMaximumCiKeyBytes = 128;
inline constexpr std::size_t kMaximumCiScalarBytes = 4096;
inline constexpr std::size_t kMaximumCiScriptBytes = 16 * 1024;
inline constexpr std::size_t kMaximumCiArtifactPaths = 64;
inline constexpr std::size_t kMaximumCiPathBytes = 1024;
inline constexpr std::size_t kMaximumCiSisters = 16;
inline constexpr std::size_t kMaximumCiCaches = 8;
inline constexpr std::size_t kMaximumCiCacheEnv = 8;
// A parser sanity bound on a workflow's retention_days; the runner clamps the
// effective value to the server's configured maximum.
inline constexpr unsigned kMaximumCiRetentionDaysCap = 3650;
// The longest `timeout_minutes` a job or step may ask for: one day, the most a
// server's own limit (ci_timeout_seconds) can allow.
inline constexpr unsigned kMaximumCiTimeoutMinutes = 1440;
// The deepest finite history a checkout may ask for (0 means full history).
inline constexpr unsigned kMaximumCiCheckoutDepth = 100000;

// How the shared YAML subset is bounded and named when it reads a workflow:
// the limits above, applied by the parser, plus the "ci workflow: ..." wording
// of every error. A block sequence may hold as many items as the larger of the
// job and step limits; a mapping may hold the env limit plus the schema's own
// keys; the tree may nest 16 deep, more than the schema ever needs.
inline constexpr YamlBounds kCiWorkflowYamlBounds{
    kMaximumCiWorkflowBytes,
    kMaximumCiLineBytes,
    kMaximumCiLines,
    kMaximumCiKeyBytes,
    kMaximumCiScalarBytes,
    kMaximumCiScriptBytes,
    kMaximumCiArgvItems,
    kMaximumCiJobs > kMaximumCiStepsPerJob ? kMaximumCiJobs : kMaximumCiStepsPerJob,
    kMaximumCiEnvEntries + 8,
    16,
};
inline constexpr YamlDialect kCiWorkflowYamlDialect{kCiWorkflowYamlBounds, "ci workflow", "the workflow"};

// One environment binding, kept in file order. Values are literal: the runner
// never expands `$VAR` or any other reference when applying them.
using CiEnv = std::vector<std::pair<std::string, std::string>>;

// When a step executes, or an artifact is packed, relative to the outcome of
// the steps before it in the same job.
enum class CiStepCondition { OnSuccess, OnFailure, Always };

// Whether something under `condition` happens in a job that has (or has not)
// failed so far. Every executor asks here, so a workflow means the same thing
// on every kind of runner.
constexpr bool ciConditionHolds(CiStepCondition condition, bool job_failed) {
  return condition == CiStepCondition::Always ||
         (condition == CiStepCondition::OnFailure) == job_failed;
}

// One step of a job. Exactly one execution form is set:
//   - `argv` non-empty: run this exact argument vector, without a shell.
//   - `script` non-empty: run this text with `sh -ec` inside the sandbox.
struct CiStep {
  std::string name;               // optional label; may be empty
  std::vector<std::string> argv;  // set for the list `run:` form
  std::string script;             // set for the scalar `run:` / block `script:` form

  // Version 2 only: resolved job/step shell; empty selects sh on POSIX, pwsh on Windows.
  std::string shell;  // sh, powershell, or pwsh; illegal with exact argv

  CiStepCondition condition = CiStepCondition::OnSuccess;

  // `timeout_minutes:`; 0 leaves the step to the job's and the server's limit.
  unsigned timeout_minutes = 0;

  bool usesShell() const { return argv.empty(); }
};

// An optional bundle of build outputs a job publishes when all its steps
// succeed, or as `condition` (`when:`) says otherwise: a failed job can keep its
// test reports, say. What a failed job publishes is always an ordinary CI
// artifact, never part of a release. `paths` are relative to the checkout,
// validated to stay within it; `retention_days` of 0 means "use the server
// default", and the runner clamps any value to the server's maximum. `name`
// defaults to the job's name, and may not be "release" (reserved for the
// tag-build release record; see ci_store.hpp).
struct CiArtifact {
  std::string name;
  std::vector<std::string> paths;
  unsigned retention_days = 0;
  CiStepCondition condition = CiStepCondition::OnSuccess;
};

struct CiJob {
  std::string name;
  CiEnv env;
  std::vector<CiStep> steps;
  std::optional<CiArtifact> artifact;
  // Version 2: independently placed jobs; empty needs means runnable immediately.
  std::vector<std::string> runs_on;
  std::vector<std::string> needs;
  // Subset of `needs` whose published artifacts are extracted into the workspace before steps run.
  std::vector<std::string> needs_artifacts;
  // Optional safe relative path to a committed dependency lock file (permit-v1 admission).
  std::string dependency_lock;
  // Version 2: `optional: true`. The run's status comes from the required jobs
  // alone; an optional job's failure does not fail the run, and one no runner
  // has started is skipped once every required job is finished and no
  // matching runner is live. Matrix variants inherit it. A required job may
  // not need an optional one, and the Pages job may not be optional.
  bool optional = false;
  // `timeout_minutes:`, for all of the job's steps together; 0 sets no such
  // limit. Checkout, caches and packing do not count.
  unsigned timeout_minutes = 0;
};

// How much Git history a checkout carries. Every checkout is a shallow Git
// clone of exactly the commit under build, `depth` commits deep (1 = only that
// commit, 0 = the full history), or with `since` set, every commit since that
// date (YYYY-MM-DD) instead. `tags` also fetches the tags inside that history,
// for `git describe`. `archive` drops the .git directory afterwards: the plain
// tree a runner produced before checkouts were Git clones.
struct CiCheckout {
  unsigned depth = 1;
  std::string since;
  bool tags = false;
  bool archive = false;
};

// One sister project a workflow depends on: another project hosted on this same
// server whose source is materialised beside the checkout. `ref` pins it to a
// branch, tag, or commit; empty means the project's current default branch.
// The project may name itself, but only with a `ref` (another of its branches).
// `checkout` sets how much of the sister's history comes along (its `archive`
// is never set: a sister is always a Git clone like the main checkout).
struct CiSister {
  std::string name;
  std::string ref;  // empty = default-branch HEAD
  CiCheckout checkout;
};

// One build cache a workflow keeps across runs: a persistent, project-scoped
// directory (e.g. a ccache store). The runner exports its path as
// CKGIT_CACHE_<NAME>, plus any environment variables named in `env` (e.g.
// CCACHE_DIR), to every step.
struct CiCache {
  std::string name;
  std::vector<std::string> env;
};

struct CiWorkflow {
  int version = 1;
  // New branch pushes supersede older queued/running jobs of the same ref.
  bool auto_cancel = true;
  // Trigger sets, resolved from the optional `on:` block:
  //   - no `on:` at all  -> triggers_default_branch = true, tags = ["*"]
  //     (build the repo's default branch, and cut a release on any tag)
  //   - `on: { branches: [...] }` -> those branches; tags only if listed too
  //   - `on: { tags: [...] }`     -> those tag patterns; branches only if listed
  // A tag pattern is an exact name or a trailing-'*' prefix (e.g. "v*"). The
  // caller resolves the repository's default branch; the file never names one.
  std::vector<std::string> branches;
  std::vector<std::string> tags;
  bool triggers_default_branch = false;
  bool workflow_dispatch = false;
  std::vector<std::string> schedules;  // 5-field UTC cron expressions from `on.schedule`
  CiEnv env;
  // Other projects hosted on this same server whose source this build needs
  // (e.g. a shared library checked out beside the repository). The runner
  // materialises each one's snapshot, read-only, next to the checkout so a
  // build finds it at `../<name>`, and exports its absolute path as
  // `CKGIT_SISTER_<NAME>`. Nothing leaves the server and no network is used —
  // see runCiWorkflow. Empty means none.
  std::vector<CiSister> sisters;
  // How the commit under build is checked out (see CiCheckout); the default is
  // a depth-1 Git clone.
  CiCheckout checkout;
  // `runs_on:` -- the runner labels this workflow needs (`runs_on: macos` or
  // `runs_on: [arm64, big-disk]`): only a runner carrying every one of them
  // (a runner's name counts as a label) takes its jobs. Empty: any runner.
  std::vector<std::string> runs_on;
  // Persistent build caches this workflow keeps across runs. See CiCache and
  // runCiWorkflow.
  std::vector<CiCache> caches;
  std::vector<CiJob> jobs;
  // Optional static site to publish from a successful default-branch build: the
  // directory (relative to the checkout) whose contents become the project's
  // Pages site. Empty means the workflow publishes no site.
  std::optional<std::string> pages_path;
  std::string pages_job;  // required Pages producer in version 2; empty in version 1
};

// Parses the whole `.ckgit/ci.yml` content. Throws std::length_error when a
// documented bound is exceeded and std::runtime_error when the content is
// outside the supported subset or otherwise malformed. On success every field
// is validated: version is 1 or 2, at least one job, unique job names, each job has
// at least one step, and each step has exactly one execution form.
CiWorkflow parseCiWorkflow(std::string_view content);

// Reduce a validated version-2 workflow to precisely the assigned job.
// The original workflow text remains authoritative for wire transport.
CiWorkflow selectCiWorkflowJob(CiWorkflow workflow, std::string_view name);

// Wildcard glob matcher ('*' matches any sequence of characters) used for
// branch and tag trigger patterns (for example "release/*", "v*").
bool ciPatternMatches(std::string_view value, std::string_view pattern);

// A parsed `on.schedule` cron expression: "minute hour day-of-month month
// day-of-week", evaluated in UTC, in the notation of cron(8).
//
//   - Each field is a comma-separated list of `*`, a value, or a range `a-b`,
//     each with an optional step: `*/n`, `a-b/n`, or `a/n` (from a to the end).
//   - Months may be named JAN to DEC and days of the week SUN to SAT, in any
//     case; 0 and 7 are both Sunday.
//   - When both day fields are restricted, a day matching either one is enough
//     ("0 3 1 * MON" is the first of the month and every Monday). A day field
//     that starts with `*` is not restricted; then both must match.
class CiCron {
 public:
  // std::nullopt when the expression is malformed or a value is out of range.
  static std::optional<CiCron> parse(std::string_view expression);
  // Whether the minute that contains `epoch_seconds` is one of the schedule's.
  bool matches(std::uint64_t epoch_seconds) const;
  // The first `count` minutes of the schedule after `epoch_seconds`, as epoch
  // seconds. Fewer, or none, when the schedule has no more ("0 0 31 2 *").
  std::vector<std::uint64_t> next(std::uint64_t epoch_seconds, std::size_t count) const;
  // The last minute of the schedule in (after, until], if there is one.
  std::optional<std::uint64_t> latest(std::uint64_t after_epoch_seconds, std::uint64_t until_epoch_seconds) const;

 private:
  bool matchesDay(std::uint64_t day) const;  // days since the epoch
  // Bit n stands for the value n.
  std::uint64_t minutes_ = 0, hours_ = 0, days_ = 0, months_ = 0, weekdays_ = 0;
  bool any_day_ = false, any_weekday_ = false;
};

// Validates a standard 5-field UTC cron expression ("min hour dom month dow").
bool isValidCiCron(std::string_view expr);

// True when the UTC timestamp (epoch seconds, evaluated at minute granularity)
// satisfies a valid 5-field cron expression.
bool ciCronMatches(std::string_view expr, std::uint64_t epoch_seconds);

// The order in which the steps of a workflow run, given how each one ended:
// after a failure only the steps of the same job that ask for it (`when:`), and
// no further job. For a host that checks what a guest reports.
class CiStepOrder {
 public:
  explicit CiStepOrder(const CiWorkflow& workflow) : workflow_(workflow) { advance(); }
  // The job and step that run next; nullptr when none is left.
  const CiJob* job() const { return step_ == nullptr ? nullptr : &workflow_.jobs[job_index_]; }
  const CiStep* step() const { return step_; }
  // The step that runs next has run.
  void ended(bool failed);
  // Whether the job failed; std::nullopt while steps of it are still to run.
  std::optional<bool> outcome(std::size_t job) const;
  // Every job has run, and none failed.
  bool succeeded() const { return outcomes_.size() == workflow_.jobs.size() && !failed_; }

 private:
  void advance();
  const CiWorkflow& workflow_;
  std::size_t job_index_ = 0, step_index_ = 0;
  const CiStep* step_ = nullptr;
  bool failed_ = false;
  std::vector<bool> outcomes_;  // of the jobs whose steps have all run
};

// The wall-clock limits of one job, shared by every executor: the runner's own
// limit applies to each step, a step's timeout_minutes to that step, and the
// job's timeout_minutes to all of its steps together. The limit that is
// smallest when a step starts is the one that can strike.
class CiJobClock {
 public:
  using Clock = std::chrono::steady_clock;
  CiJobClock(const CiJob& job, unsigned runner_limit_seconds) : job_(job), runner_limit_(runner_limit_seconds) {}

  // The seconds `step` may take when it starts at `now`; 0 when the job's time
  // is used up and the step must not start.
  unsigned limitFor(const CiStep& step, Clock::time_point now = Clock::now());
  // Which limit limitFor() last applied, to say after "step 'x' exceeded ":
  // "its 1800s budget", "its timeout_minutes: 5", ...
  std::string description() const { return description_; }

 private:
  const CiJob& job_;
  unsigned runner_limit_;
  std::optional<Clock::time_point> started_;
  std::string description_;
};

}  // namespace ckgit
