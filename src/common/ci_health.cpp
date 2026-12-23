// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_health.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

#include "ckgit/ci_rerun.hpp"
#include "ckgit/web_renderer.hpp"  // formatUtcTimestamp

namespace ckgit {
namespace {

const std::string& groupOf(const CiJobRequest& job) {
  return job.parent_run_id.empty() ? job.job_id : job.parent_run_id;
}

}  // namespace

CiRunInfo loadCiRunInfo(const std::filesystem::path& state_root, const CiQueueSnapshot& queue,
                        const CiRunRecord& run, bool with_links) {
  CiRunInfo info;
  info.run_id = run.run_id;
  info.queued_epoch_seconds = run.queued_epoch_seconds;
  info.idle_seconds = run.idle_seconds;
  info.rerun_of = run.rerun_of;
  if (ciRunStatusIsActive(run.status)) {
    info.waits = explainCiRunWait(state_root, queue, run.project_name, run.run_id);
  } else if (isCiRunUnpublished(state_root, run.run_id)) {
    info.publication = loadCiPublicationState(state_root, run.project_name, run.run_id).value_or(CiPublicationState{});
  }
  if (with_links) {
    for (const auto& other : listCiRerunChain(state_root, run.project_name, run.run_id)) {
      if (other.run_id != run.run_id) info.linked.push_back({other.run_id, other.status});
    }
    if (info.linked.size() > kMaximumCiRunLinks)
      info.linked.erase(info.linked.begin(), info.linked.end() - static_cast<std::ptrdiff_t>(kMaximumCiRunLinks));
  }
  return info;
}

std::vector<CiFailure> loadCiFailures(const std::filesystem::path& state_root, const CiRunRecord& run,
                                      std::size_t maximum_lines) {
  const auto failed = [](CiRunStatus status) {
    return status == CiRunStatus::Failure || status == CiRunStatus::Timeout || status == CiRunStatus::Error;
  };
  std::vector<CiFailure> failures;
  if (!failed(run.status)) return failures;
  const auto add = [&](const CiRunRecord& record) {
    CiFailure failure;
    failure.run_id = record.run_id;
    failure.job = record.workflow_job;
    failure.status = record.status;
    failure.detail = record.detail;
    for (std::size_t index = record.steps.size(); index-- > 0;) {
      const auto& step = record.steps[index];
      if (step.exit_code == 0 && !step.timed_out) continue;
      failure.step = index;
      failure.step_name = step.name;
      failure.exit_code = step.exit_code;
      failure.timed_out = step.timed_out;
      break;
    }
    if (failure.step) {
      constexpr std::size_t kTailBytes = 16 * 1024;
      if (const auto tail = readCiRunLogTail(state_root, record.project_name, record.run_id, *failure.step, kTailBytes)) {
        std::string_view text(tail->bytes);
        const bool whole = tail->total == text.size();
        // Start at a whole line, and keep only the last ones.
        std::size_t start = 0;
        if (!whole) {
          const auto newline = text.find('\n');
          start = newline == std::string_view::npos ? 0 : newline + 1;
        }
        std::size_t lines = 0;
        for (std::size_t at = text.size(); at > start; --at) {
          if (text[at - 1] != '\n' || at == text.size()) continue;
          if (++lines == maximum_lines) {
            start = at;
            break;
          }
        }
        failure.log_tail = std::string(text.substr(start));
        failure.log_complete = whole && start == 0;
      }
    }
    failures.push_back(std::move(failure));
  };
  const auto jobs = loadCiWorkflowJobs(state_root, run.project_name, run.run_id);
  if (jobs.empty()) {
    add(run);
    return failures;
  }
  for (const bool optional : {false, true}) {
    for (const auto& job : jobs) {
      if (job.optional != optional) continue;
      const auto record = loadCiRun(state_root, job.project_name, job.job_id);
      if (record && failed(record->status)) add(*record);
    }
    if (!failures.empty()) break;
  }
  return failures;
}

std::string_view ciProblemKindName(CiProblemKind kind) {
  switch (kind) {
    case CiProblemKind::kUnpublished: return "unpublished";
    case CiProblemKind::kSilent: return "silent";
    case CiProblemKind::kWaiting: return "waiting";
    case CiProblemKind::kRunnerAway: return "runner-away";
    case CiProblemKind::kSetAside: return "set-aside";
  }
  return "waiting";
}

std::vector<CiProblem> checkCiHealth(const std::filesystem::path& state_root) {
  std::vector<CiProblem> problems;
  for (const auto& parent : listCiUnpublishedWorkflows(state_root)) {
    const auto state = loadCiPublicationState(state_root, parent.project_name, parent.job_id);
    if (!state || state->attempts == 0) continue;  // its first attempt is under way
    CiProblem problem;
    problem.kind = CiProblemKind::kUnpublished;
    problem.project = parent.project_name;
    problem.run_id = parent.job_id;
    if (const auto run = loadCiRun(state_root, parent.project_name, parent.job_id))
      problem.since_epoch_seconds = run->finished_epoch_seconds;
    problem.count = state->attempts;
    problem.text = "its results could not be published in " + std::to_string(state->attempts) + " of " +
                   std::to_string(kMaximumCiPublicationAttempts) + " attempts: " + state->error;
    problems.push_back(std::move(problem));
  }

  const auto queue = loadCiQueueSnapshot(state_root);
  const auto claims = queue.queued.empty() ? listCiClaims(state_root) : queue.claims;
  for (const auto& claim : claims) {
    // The runners take a lapsed job back themselves whenever one asks for
    // work; what is left here for longer has nobody asking.
    const auto expired = claim.lease.expires_epoch_seconds;
    if (expired == 0 || expired + kCiRunnerOfflineSeconds >= queue.now_epoch_seconds) continue;
    CiProblem problem;
    problem.kind = CiProblemKind::kSilent;
    problem.project = claim.job.project_name;
    problem.run_id = groupOf(claim.job);
    problem.job = claim.job.workflow_job;
    problem.runner = claim.lease.runner;
    problem.since_epoch_seconds = expired;
    problem.text = "runner " + claim.lease.runner + " stopped reporting, and no runner is there to take the job back";
    problems.push_back(std::move(problem));
  }

  // One entry for each waiting run: its jobs wait for the same thing, or for
  // one another.
  struct Absent {
    std::string state;
    std::uint64_t since = 0;
    std::set<std::string> jobs;
  };
  std::map<std::string, Absent> away;
  std::set<std::string> seen;
  for (const auto& job : queue.queued) {
    const auto reasons = explainCiWait(state_root, queue, job);
    for (const auto& reason : reasons) {
      if (reason.kind != CiWaitKind::kRunnersAway) continue;
      for (const auto& runner : reason.runners) {
        if (runner.state != "offline" && runner.state != "disabled") continue;
        auto& entry = away[runner.name];
        entry.state = runner.state;
        entry.since = runner.since_epoch_seconds;
        entry.jobs.insert(job.job_id);
      }
    }
    if (reasons.front().kind == CiWaitKind::kNeededJob || reasons.front().kind == CiWaitKind::kStarting) continue;
    if (!seen.insert(groupOf(job)).second) continue;
    CiProblem problem;
    problem.kind = CiProblemKind::kWaiting;
    problem.project = job.project_name;
    problem.run_id = groupOf(job);
    problem.job = job.workflow_job;
    problem.wait = reasons.front().kind;
    problem.absent_runner = ciWaitsForAbsentRunner(reasons);
    problem.since_epoch_seconds = job.queued_epoch_seconds;
    problem.text = describeCiWait(reasons);
    problems.push_back(std::move(problem));
  }
  for (const auto& [name, entry] : away) {
    CiProblem problem;
    problem.kind = CiProblemKind::kRunnerAway;
    problem.runner = name;
    problem.since_epoch_seconds = entry.since;
    problem.count = entry.jobs.size();
    problem.text = (name == kCiPrimaryRunnerName ? std::string("the server's own runner") : "runner " + name) +
                   (entry.state == "disabled" ? " is disabled"
                    : entry.since == 0        ? " was never online"
                                              : " is offline since " + formatUtcTimestamp(entry.since)) +
                   " while " + std::to_string(entry.jobs.size()) +
                   (entry.jobs.size() == 1 ? " job waits for it" : " jobs wait for it");
    problems.push_back(std::move(problem));
  }
  if (const auto files = countCiSetAsideFiles(state_root); files != 0) {
    CiProblem problem;
    problem.kind = CiProblemKind::kSetAside;
    problem.count = files;
    problem.text = std::to_string(files) + (files == 1 ? " damaged CI file was" : " damaged CI files were") +
                   " set aside as *.rejected below ci/";
    problems.push_back(std::move(problem));
  }
  std::stable_sort(problems.begin(), problems.end(), [](const CiProblem& a, const CiProblem& b) {
    return std::tie(a.kind, a.project, a.run_id, a.job, a.runner) < std::tie(b.kind, b.project, b.run_id, b.job, b.runner);
  });
  return problems;
}

}  // namespace ckgit
