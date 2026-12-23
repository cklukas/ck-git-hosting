// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_wait.hpp"

#include <algorithm>
#include <ctime>

#include "ckgit/ci_dependency_store.hpp"
#include "ckgit/ci_results.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"  // formatUtcTimestamp

namespace ckgit {
namespace {

// The group a job belongs to when runs of one branch take turns: its workflow,
// or itself.
const std::string& groupOf(const CiJobRequest& job) {
  return job.parent_run_id.empty() ? job.job_id : job.parent_run_id;
}

std::string quotedList(const std::vector<std::string>& labels) {
  std::string out;
  for (const auto& label : labels) out += (out.empty() ? "" : ", ") + label;
  return out;
}

std::string since(std::uint64_t epoch) { return " since " + formatUtcTimestamp(epoch); }

std::string describeRunner(const CiWaitRunner& runner) {
  const std::string name = runner.name == kCiPrimaryRunnerName ? "the server's own runner" : runner.name;
  if (runner.state == "disabled") return name + " is disabled";
  if (runner.state == "no-artifacts") return name + " cannot fetch the artifacts of other jobs";
  if (runner.state == "offline") {
    return name + (runner.since_epoch_seconds == 0 ? " was never online"
                                                   : " is offline" + since(runner.since_epoch_seconds));
  }
  if (runner.state == "busy")
    return name + " is busy with " + (runner.busy_with.empty() ? "another project" : "run " + runner.busy_with);
  return name + " is ready";
}

std::string describeRunners(const std::vector<CiWaitRunner>& runners) {
  constexpr std::size_t kNamed = 4;
  std::string out;
  for (std::size_t i = 0; i < runners.size() && i < kNamed; ++i)
    out += (i == 0 ? "" : "; ") + describeRunner(runners[i]);
  if (runners.size() > kNamed) out += "; and " + std::to_string(runners.size() - kNamed) + " more";
  return out;
}

// Which runners have what the job asks for, and what keeps each from taking it.
CiWait explainRunners(const CiQueueSnapshot& queue, const CiJobRequest& job) {
  CiWait wait;
  wait.labels = job.runs_on;
  const std::uint64_t now = queue.now_epoch_seconds;
  const auto add = [&](const std::string& name, bool enabled, std::uint64_t last_seen, std::uint64_t live_seconds) {
    CiWaitRunner runner;
    runner.name = name;
    const auto claim = std::find_if(queue.claims.begin(), queue.claims.end(), [&](const CiClaim& held) {
      return held.lease.runner == name && held.lease.expires_epoch_seconds >= now;
    });
    if (!enabled) {
      runner.state = "disabled";
    } else if (!job.artifact_sources.empty() && name != kCiPrimaryRunnerName && !queue.artifact_fetchers.count(name)) {
      runner.state = "no-artifacts";
    } else if (claim != queue.claims.end()) {
      runner.state = "busy";
      if (claim->job.project_name == job.project_name) runner.busy_with = groupOf(claim->job);
    } else if (last_seen == 0 || last_seen + live_seconds < now) {
      runner.state = "offline";
      runner.since_epoch_seconds = last_seen;
    } else {
      runner.state = "ready";
    }
    wait.runners.push_back(std::move(runner));
  };
  if (queue.primary && ciRunnerMatches(kCiPrimaryRunnerName, queue.primary->labels, job.runs_on))
    add(kCiPrimaryRunnerName, true, queue.primary->last_seen_epoch_seconds, kCiOptionalRunnerLiveSeconds);
  for (const auto& runner : queue.runners) {
    if (ciRunnerMatches(runner.name, runner.labels, job.runs_on))
      add(runner.name, runner.enabled, runner.last_seen_epoch_seconds, kCiRunnerOfflineSeconds);
  }
  const auto any = [&](std::string_view state) {
    return std::any_of(wait.runners.begin(), wait.runners.end(),
                       [&](const CiWaitRunner& runner) { return runner.state == state; });
  };
  const std::string wanted = job.runs_on.empty() ? "a runner for jobs without runs_on"
                                                 : "a runner with the labels " + quotedList(job.runs_on);
  if (wait.runners.empty()) {
    wait.kind = CiWaitKind::kNoRunner;
    wait.text = job.runs_on.empty()
                    ? "no runner takes jobs without runs_on: the server's own runner has not started yet"
                    : "no registered runner has the labels " + quotedList(job.runs_on);
  } else if (any("ready")) {
    wait.kind = CiWaitKind::kStarting;
    wait.text = "a runner is about to take it";
  } else if (any("busy")) {
    wait.kind = CiWaitKind::kRunnersBusy;
    wait.text = "waiting for " + wanted + ": " + describeRunners(wait.runners);
  } else if (any("offline") || any("disabled")) {
    wait.kind = CiWaitKind::kRunnersAway;
    wait.text = "waiting for " + wanted + ": " + describeRunners(wait.runners);
  } else {
    wait.kind = CiWaitKind::kNoArtifacts;
    wait.text = "needs the artifacts of other jobs, which no matching runner can fetch until it is updated: " +
                describeRunners(wait.runners);
  }
  return wait;
}

}  // namespace

CiQueueSnapshot loadCiQueueSnapshot(const std::filesystem::path& state_root) {
  CiQueueSnapshot queue;
  queue.now_epoch_seconds = static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
  queue.queued = listCiQueuedJobs(state_root);
  if (queue.queued.empty()) return queue;  // nothing waits, so nothing else matters
  queue.claims = listCiClaims(state_root);
  queue.unpublished = listCiUnpublishedWorkflows(state_root);
  queue.runners = loadCiRunnerRecords(state_root);
  for (const auto& runner : queue.runners) {
    if (ciRunnerFetchesArtifacts(state_root, runner.name)) queue.artifact_fetchers.insert(runner.name);
  }
  queue.primary = loadCiPrimaryRunner(state_root);
  return queue;
}

std::vector<CiWait> explainCiWait(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                                  const CiJobRequest& job) {
  std::vector<CiWait> reasons;
  for (const auto& needed : job.needs) {
    const auto run = loadCiRun(state_root, job.project_name, needed);
    if (run && !ciRunStatusIsActive(run->status)) continue;
    CiWait wait;
    wait.kind = CiWaitKind::kNeededJob;
    wait.run_id = needed;
    if (run) wait.job = run->workflow_job;
    wait.text = "waiting for job " + (wait.job.empty() ? needed : wait.job) +
                (run && run->status == CiRunStatus::Running ? ", which is running" : ", which has not started");
    reasons.push_back(std::move(wait));
  }
  if (!job.dependency_lock_sha256.empty() &&
      !ciDependencyApprovedFor(state_root, job.project_name, job.dependency_lock_sha256, job.commit_id)) {
    CiWait wait;
    wait.kind = CiWaitKind::kApproval;
    wait.text = "its dependency list (" + job.dependency_lock_sha256.substr(0, 12) +
                ") waits for approval by the server's administrator";
    reasons.push_back(std::move(wait));
  }
  // Runs of one branch take turns, oldest first.
  const std::string& own = groupOf(job);
  const auto sameRef = [&](const CiJobRequest& other) {
    return other.project_name == job.project_name && other.ref == job.ref;
  };
  std::string earlier;
  for (const auto& claim : queue.claims) {
    if (sameRef(claim.job) && groupOf(claim.job) != own && (earlier.empty() || groupOf(claim.job) < earlier))
      earlier = groupOf(claim.job);
  }
  for (const auto& other : queue.queued) {
    if (sameRef(other) && !other.parent_run_id.empty() && other.parent_run_id < own &&
        (earlier.empty() || other.parent_run_id < earlier))
      earlier = other.parent_run_id;
  }
  if (!earlier.empty()) {
    CiWait wait;
    wait.kind = CiWaitKind::kEarlierRun;
    wait.run_id = earlier;
    wait.text = std::string("waiting for ") + (earlier < own ? "the earlier" : "the") + " run " + earlier +
                " of the same " + (job.ref.rfind("refs/tags/", 0) == 0 ? "tag" : "branch") + " to end";
    reasons.push_back(std::move(wait));
  } else {
    for (const auto& parent : queue.unpublished) {
      if (!sameRef(parent) || parent.job_id >= own) continue;
      CiWait wait;
      wait.kind = CiWaitKind::kPublication;
      wait.run_id = parent.job_id;
      wait.text = "waiting until the results of the earlier run " + parent.job_id + " are published";
      if (const auto state = loadCiPublicationState(state_root, parent.project_name, parent.job_id);
          state && state->attempts != 0)
        wait.text += " (failed " + std::to_string(state->attempts) + " of " +
                     std::to_string(kMaximumCiPublicationAttempts) + " times: " + state->error + ")";
      reasons.push_back(std::move(wait));
      break;
    }
  }
  // A missing runner is worth saying even while something else is in the way;
  // a busy or ready one is not.
  auto runners = explainRunners(queue, job);
  if (reasons.empty() || (runners.kind != CiWaitKind::kRunnersBusy && runners.kind != CiWaitKind::kStarting))
    reasons.push_back(std::move(runners));
  return reasons;
}

bool ciWaitsForAbsentRunner(const std::vector<CiWait>& reasons) {
  return reasons.size() == 1 && (reasons.front().kind == CiWaitKind::kNoRunner ||
                                 reasons.front().kind == CiWaitKind::kNoArtifacts ||
                                 reasons.front().kind == CiWaitKind::kRunnersAway);
}

std::vector<CiJobWait> explainCiRunWait(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                                        std::string_view project, std::string_view run_id) {
  std::vector<CiJobWait> waits;
  for (const auto& job : queue.queued) {
    if (job.project_name != project || (job.job_id != run_id && job.parent_run_id != run_id)) continue;
    waits.push_back({job.job_id, job.workflow_job, job.queued_epoch_seconds, explainCiWait(state_root, queue, job)});
  }
  return waits;
}

std::string summarizeCiRunWait(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                               std::string_view project, std::string_view run_id) {
  for (const auto& claim : queue.claims) {
    if (claim.job.project_name == project && groupOf(claim.job) == run_id) return {};
  }
  const auto waits = explainCiRunWait(state_root, queue, project, run_id);
  // The jobs behind another one wait for the same thing as that one.
  for (const auto& wait : waits) {
    if (wait.reasons.front().kind == CiWaitKind::kNeededJob) continue;
    return (wait.job.empty() ? "" : wait.job + ": ") + describeCiWait(wait.reasons);
  }
  return {};
}

}  // namespace ckgit
