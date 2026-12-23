// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/ci_results.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_wait.hpp"

namespace ckgit {

// What a run's record does not say by itself: what it waits for, how its
// publication stands, and which other runs repeat it.
struct CiRunLink {
  std::string run_id;
  CiRunStatus status = CiRunStatus::Pending;
};
struct CiRunInfo {
  std::string run_id;
  std::uint64_t queued_epoch_seconds = 0;  // 0: queued by an older version
  std::uint64_t idle_seconds = 0;          // see CiRunRecord::idle_seconds
  std::string rerun_of;                    // the run this one repeats
  // The original and its re-runs without this one, oldest first; the newest
  // kMaximumCiRunLinks of them.
  std::vector<CiRunLink> linked;
  // Set while the run is over but its results are not published.
  std::optional<CiPublicationState> publication;
  std::vector<CiJobWait> waits;
};
inline constexpr std::size_t kMaximumCiRunLinks = 16;

// `with_links` looks through all runs of the project; leave it out for lists.
CiRunInfo loadCiRunInfo(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                        const CiRunRecord& run, bool with_links);

// What went wrong in a run that failed: the job, the step, and the end of its
// log. One entry for a run of a single job, one for each failed required job of
// a workflow (its failed optional jobs when no required one failed).
struct CiFailure {
  std::string run_id;  // the run the steps and logs belong to: the job's own
  std::string job;     // empty for a run of a single job
  CiRunStatus status = CiRunStatus::Failure;
  std::string detail;
  // The step that failed; none when the job broke down outside of its steps.
  std::optional<std::size_t> step;
  std::string step_name;
  int exit_code = 0;
  bool timed_out = false;
  std::string log_tail;  // its last lines, at most 16 KiB
  bool log_complete = false;  // the tail is the whole log
};
// Empty for a run that succeeded, was cancelled or skipped, or is not over.
std::vector<CiFailure> loadCiFailures(const std::filesystem::path& state_root, const CiRunRecord& run,
                                      std::size_t maximum_lines = 40);

// Everything that is wrong with CI right now, for a doctor, an alert, or a
// status page. A healthy server has none of these; a queue that merely has work
// in it reports the waiting runs, each with its reason and since when.
enum class CiProblemKind {
  kUnpublished,  // a run is over and publishing its results has failed so far
  kSilent,       // a job's runner stopped reporting and nobody has taken the job back
  kWaiting,      // a run waits; `wait` says for what
  kRunnerAway,   // a runner is offline or disabled while a job waits for one like it
  kSetAside,     // damaged files were set aside
};
// "unpublished", "silent", "waiting", "runner-away", "set-aside".
std::string_view ciProblemKindName(CiProblemKind kind);

struct CiProblem {
  CiProblemKind kind = CiProblemKind::kWaiting;
  std::string project;                    // empty when it concerns no single project
  std::string run_id;                     // the run as a whole, never one of its jobs
  std::string job;                        // the job of it, when it has several
  std::string runner;                     // kSilent, kRunnerAway
  std::optional<CiWaitKind> wait;         // kWaiting: the first reason
  bool absent_runner = false;             // kWaiting: only a runner that is there can help
  std::uint64_t since_epoch_seconds = 0;  // 0: unknown
  std::size_t count = 1;                  // kRunnerAway: waiting jobs; kSetAside: files
  std::string text;                       // one sentence without a full stop
};
// In the order of the kinds above, then by project and run.
std::vector<CiProblem> checkCiHealth(const std::filesystem::path& state_root);

}  // namespace ckgit
