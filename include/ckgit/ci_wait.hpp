// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/ci_store.hpp"

namespace ckgit {

// Why a queued job has not started. claimCiJob decides whether a job may start;
// this says, by the same rules, what is still missing, so that a run never
// waits without a stated reason.

enum class CiWaitKind {
  kNeededJob,    // a job named in `needs:` has not finished
  kApproval,     // its dependency list has not been approved
  kEarlierRun,   // an earlier run of the same branch is not over
  kPublication,  // an earlier run of the same branch is over but not published
  kNoRunner,     // no registered runner has the labels
  kNoArtifacts,  // the runners that have them cannot fetch other jobs' artifacts
  kRunnersAway,  // the runners that have them are offline or disabled
  kRunnersBusy,  // the runners that have them are working on something else
  kStarting,     // nothing is in the way: a runner is about to take it
};

// The kind as the control protocol and --json spell it, for example "no-runner".
std::string_view ciWaitKindName(CiWaitKind kind);
std::optional<CiWaitKind> ciWaitKindFromName(std::string_view name);

// A runner whose labels match a waiting job.
struct CiWaitRunner {
  std::string name;   // "primary" for the server's own
  std::string state;  // "disabled", "no-artifacts", "offline", "busy" or "ready"
  std::uint64_t since_epoch_seconds = 0;  // offline: when it was last seen, 0 when never
  std::string busy_with;  // busy: the run id, when it belongs to the same project
};

struct CiWait {
  CiWaitKind kind = CiWaitKind::kStarting;
  std::vector<std::string> labels;    // the runner reasons: what runs_on asks for
  std::vector<CiWaitRunner> runners;  // the runner reasons: who has them
  std::string run_id;                 // the needed job's run, or the earlier run
  std::string job;                    // kNeededJob: its name
  std::string text;                   // the reason as a sentence without a full stop
};

// What of the queue decides: read once, used for any number of jobs.
struct CiQueueSnapshot {
  std::uint64_t now_epoch_seconds = 0;
  std::vector<CiJobRequest> queued;  // oldest first
  std::vector<CiClaim> claims;
  std::vector<CiJobRequest> unpublished;  // finished workflows still to be published
  std::vector<CiRunnerRecord> runners;
  std::set<std::string> artifact_fetchers;  // runners that can fetch other jobs' artifacts
  std::optional<CiPrimaryRunner> primary;
};
CiQueueSnapshot loadCiQueueSnapshot(const std::filesystem::path& state_root);

// The reasons this queued job waits, the one that has to go first at the
// front. Never empty.
std::vector<CiWait> explainCiWait(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                                  const CiJobRequest& job);
// Those reasons as one line.
std::string describeCiWait(const std::vector<CiWait>& reasons);
// True when nothing but the absence of a runner keeps the job waiting: the
// time `ci_queue_timeout_seconds` limits.
bool ciWaitsForAbsentRunner(const std::vector<CiWait>& reasons);

// The waiting jobs of one run: the run itself, or the queued jobs of a
// workflow, in queue order.
struct CiJobWait {
  std::string run_id;
  std::string job;  // empty for a run of a single job
  std::uint64_t queued_epoch_seconds = 0;
  std::vector<CiWait> reasons;
};
std::vector<CiJobWait> explainCiRunWait(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                                        std::string_view project, std::string_view run_id);
// One line for a list of runs: why the run as a whole does not go on, or empty
// when one of its jobs is running or nothing of it waits.
std::string summarizeCiRunWait(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                               std::string_view project, std::string_view run_id);

}  // namespace ckgit
