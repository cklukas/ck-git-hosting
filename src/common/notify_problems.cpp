// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What is wrong, in words that may leave the house.

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <set>

#include "ckgit/ci_health.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/notify.hpp"
#include "ckgit/process.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumNameBytes = 120;
constexpr std::size_t kMaximumLogBytes = 2000;
constexpr std::size_t kRunsRead = 200;
constexpr std::string_view kBranchPrefix = "refs/heads/";
constexpr std::string_view kTagPrefix = "refs/tags/";

// A finding of the doctor names files, addresses and the text of errors, which
// is right on the server and wrong in a message. So a message has a sentence of
// its own per finding, and a finding this table does not know gets a general
// one. `kind` joins findings that are one problem to the owner: one full disk
// is seen in several directories.
struct Finding {
  // With a dot at the end: everything that begins like this. With an
  // exclamation mark: only an error of this check, where it means another thing
  // than a warning.
  std::string_view id;
  std::string_view kind;
  std::string_view title;
};
constexpr std::array<Finding, 31> kFindings = {{
    {"config", "config", "The server configuration cannot be used"},
    {"repo_root", "repositories", "The directory with the repositories cannot be used"},
    {"repos", "repositories", "The repositories cannot be inspected"},
    {"state_root", "state", "The directory with the server's records cannot be used"},
    {"state_root.", "state", "The directory with the server's records cannot be used"},
    {"pages_root", "pages", "The directory with the published sites cannot be used"},
    {"disk.backup_root", "backup-disk-full", "The backup disk is nearly full"},
    {"disk.", "disk", "The disk of the server is nearly full"},
    {"repos.head", "default-branch", "The default branch does not exist, so a clone is empty"},
    {"repos.config", "repository-config", "The Git configuration of a repository cannot be read"},
    {"repos.hooks", "hooks", "A repository does not report its pushes, so CI does not start"},
    {"repos.durability", "durability", "A power cut could lose confirmed pushes"},
    {"metadata.consistency", "missing-repositories", "Repositories are missing that nobody removed"},
    {"metadata.", "damaged-records", "Records of the server are damaged"},
    {"integrity", "integrity", "The repositories were not checked for damage for a long time"},
    {"integrity!", "damaged-repository", "Git found damage in a repository"},
    {"ci.runner_versions", "runner-version", "A CI runner is older than the server"},
    {"daemon", "daemon", "The main service of the server does not answer"},
    {"services", "services", "The state of the server's services cannot be read"},
    {"runner", "runner", "The server's own CI runner has a problem"},
    {"pages", "pages", "The service for published sites has a problem"},
    {"backup", "backup", "The backup failed, is too old, or was never made"},
    {"backup.verified", "backup-check", "No backup was read back completely for a long time"},
    {"backup.copy", "backup-copy", "The second copy of the backup failed or is too old"},
    {"backup.clock", "backup-clock", "The dates of the backups and the clock contradict each other"},
    {"backup.disk", "backup-disk", "The backup would not survive a failure of the disk"},
    {"power", "power", "The power supply or the cooling of the server is not sufficient"},
    {"clock", "clock", "The clock of the server is not synchronised"},
    {"messages", "messages", "Messages cannot be delivered to one of the targets"},
    {"mirror", "mirror", "A project could not be copied to its mirror"},
    {"mirror.", "mirror", "A project could not be copied to its mirror"},
}};

const Finding* findingFor(const ServerDoctorCheck& check) {
  const Finding* best = nullptr;
  const std::string error_id = check.id + "!";
  for (const Finding& finding : kFindings) {
    const bool fits = finding.id.ends_with('.') ? check.id.starts_with(finding.id)
                                                : finding.id == check.id || (check.severity == DoctorSeverity::Error &&
                                                                             finding.id == error_id);
    if (fits && (best == nullptr || finding.id.size() > best->id.size())) best = &finding;
  }
  return best;
}

std::string listed(const std::vector<std::string>& names) {
  std::string text;
  for (std::size_t index = 0; index < names.size() && index < 3; ++index) text += (index == 0 ? "" : ", ") + names[index];
  if (names.size() > 3) text += " and " + std::to_string(names.size() - 3) + " more";
  return text;
}

std::optional<std::string> defaultBranch(const std::filesystem::path& repository) {
  std::ifstream head(repository / "HEAD", std::ios::binary);
  std::string line;
  constexpr std::string_view prefix = "ref: refs/heads/";
  if (!std::getline(head, line) || !line.starts_with(prefix)) return std::nullopt;
  return line.substr(prefix.size());
}

// Only a clear "no" counts: a repository that cannot be asked says nothing
// about its branches.
bool branchIsGone(const std::filesystem::path& repository, const std::string& branch) {
  try {
    const auto result = runProcess({"git", "--git-dir", repository.string(), "show-ref", "--verify", "--quiet",
                                    std::string(kBranchPrefix) + branch}, std::chrono::seconds(20), 4096);
    return !result.timed_out && result.exit_code == 1;
  } catch (const std::exception&) {
    return false;
  }
}

// The end of a log as plain text: no colours, no control characters.
std::string logEnd(const std::string& bytes, unsigned lines) {
  std::vector<std::string> kept;
  std::string line;
  bool escape = false;
  const auto finish = [&] {
    if (auto clean = notifyLine(line, 200); !clean.empty()) kept.push_back(std::move(clean));
    line.clear();
    escape = false;
  };
  for (const char c : bytes) {
    if (c == '\n') finish();
    else if (escape) escape = !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
    else if (c == '\x1b') escape = true;
    else line += c;
  }
  finish();
  std::string text;
  for (std::size_t index = kept.size() - std::min<std::size_t>(kept.size(), lines); index < kept.size(); ++index) {
    text += (text.empty() ? "" : "\n") + kept[index];
  }
  while (text.size() > kMaximumLogBytes) {
    const auto newline = text.find('\n');
    if (newline == std::string::npos) return notifyLine(text, kMaximumLogBytes);
    text.erase(0, newline + 1);
  }
  return text;
}

// The part of a problem's key that names a branch, whatever bytes the name has.
std::string refInKey(const std::string& ref) {
  return isValidUtf8(ref) && ref.size() <= 512 ? ref : "sha256/" + sha256Hex(ref);
}

bool failed(const CiRunRecord& run) {
  return run.status == CiRunStatus::Failure || run.status == CiRunStatus::Timeout || run.status == CiRunStatus::Error;
}

// Names the jobs and the step that made a run fail. The record's own `detail`
// is not used: it can hold a path or a part of a log.
void describeFailure(const std::filesystem::path& state_root, const CiRunRecord& run, unsigned log_lines,
                     NotifyProblem& problem) {
  const auto failures = loadCiFailures(state_root, run, std::max(1U, log_lines));
  std::vector<std::string> jobs;
  for (const CiFailure& failure : failures) {
    if (!failure.job.empty()) jobs.push_back(notifyLine(failure.job, kMaximumNameBytes));
  }
  if (!jobs.empty()) {
    problem.job = jobs.front();
    problem.detail = (jobs.size() == 1 ? "Job " : "Jobs ") + listed(jobs);
  }
  const auto step = std::find_if(failures.begin(), failures.end(),
                                 [](const CiFailure& failure) { return failure.step.has_value(); });
  if (step == failures.end()) {
    problem.detail += (problem.detail.empty() ? "It" : ". It") +
                      std::string(" could not be prepared, or its results could not be published; its page says why");
    return;
  }
  problem.step = notifyLine(step->step_name.empty() ? "number " + std::to_string(*step->step + 1) : step->step_name,
                            kMaximumNameBytes);
  std::string where = (problem.detail.empty() ? "Step " : "step ") + problem.step;
  if (step->timed_out) where += ", ran out of time";
  if (jobs.size() > 1) {
    problem.job = notifyLine(step->job, kMaximumNameBytes);
    problem.detail += " (" + problem.job + ": " + where + ")";
  } else {
    problem.detail += (problem.detail.empty() ? "" : ", ") + where;
  }
  if (log_lines != 0) problem.log = logEnd(step->log_tail, log_lines);
}

NotifyProblem runProblem(const std::filesystem::path& state_root, const CiRunRecord& run, const std::string& key,
                         unsigned log_lines) {
  NotifyProblem problem;
  problem.key = key;
  problem.kind = "ci-failed";
  problem.immediate = true;
  problem.project = run.project_name;
  problem.since = run.finished_epoch_seconds;
  problem.page = "/project/" + run.project_name + "/ci/" + run.run_id;
  if (run.ref.starts_with(kTagPrefix)) {
    problem.tag = notifyLine(run.ref.substr(kTagPrefix.size()), kMaximumNameBytes);
    problem.title = "CI failed for " + run.project_name + ", tag " + problem.tag;
    problem.over_title = "CI works again for the tags of " + run.project_name;
  } else {
    problem.branch = notifyLine(run.ref.starts_with(kBranchPrefix) ? run.ref.substr(kBranchPrefix.size()) : run.ref,
                                kMaximumNameBytes);
    problem.title = "CI failed for " + run.project_name + " on " + problem.branch;
    problem.over_title = "CI works again for " + run.project_name + " on " + problem.branch;
  }
  describeFailure(state_root, run, log_lines, problem);
  return problem;
}

// Why a run waits, without the names of runners and labels: the page has them.
std::string_view waitReason(CiWaitKind kind) {
  switch (kind) {
    case CiWaitKind::kNeededJob: return "a job it needs has not finished";
    case CiWaitKind::kApproval: return "its list of dependencies has not been approved";
    case CiWaitKind::kEarlierRun: return "an earlier run of the same branch is not over";
    case CiWaitKind::kPublication: return "the results of an earlier run of the same branch are not published";
    case CiWaitKind::kNoRunner: return "no runner has the labels it asks for";
    case CiWaitKind::kNoArtifacts: return "no suitable runner can fetch the artifacts it needs; update the runners";
    case CiWaitKind::kRunnersAway: return "the runners that could do it are offline or disabled";
    case CiWaitKind::kRunnersBusy: return "the runners that could do it are busy";
    case CiWaitKind::kStarting: return "a runner is about to take it";
  }
  return "its page says why";
}

void observeHealth(const std::filesystem::path& state_root, const NotifySettings& settings, std::uint64_t now,
                   NotifyObservation& observation) {
  const auto found = checkCiHealth(state_root);
  std::set<std::string> added;
  const auto add = [&](NotifyProblem problem) {
    if (!settings.ignored.contains(problem.kind) && added.insert(problem.key).second) {
      observation.problems.push_back(std::move(problem));
    }
  };
  // A run that waits for a runner that is away is told as the absence of that
  // runner, which names the cause and covers all the runs behind it.
  const bool away = !settings.ignored.contains("runner-offline") &&
                    std::any_of(found.begin(), found.end(), [](const CiProblem& one) { return one.kind == CiProblemKind::kRunnerAway; });
  // The branches on which a run has such a problem of its own. The later runs of
  // the branch wait for that one, which is no news.
  const auto branchOf = [&](const CiProblem& one) {
    const auto run = loadCiRun(state_root, one.project, one.run_id);
    return std::pair(one.project, run ? run->ref : std::string());
  };
  std::set<std::pair<std::string, std::string>> blocked;
  for (const CiProblem& one : found) {
    if ((one.kind == CiProblemKind::kUnpublished && !settings.ignored.contains("ci-publish")) ||
        (one.kind == CiProblemKind::kSilent && !settings.ignored.contains("ci-stuck")) ||
        (one.kind == CiProblemKind::kWaiting && away && one.wait == CiWaitKind::kRunnersAway)) {
      blocked.insert(branchOf(one));
    }
  }
  for (const CiProblem& one : found) {
    if (!one.project.empty() && settings.muted.contains(one.project)) continue;
    NotifyProblem problem;
    problem.project = one.project;
    problem.job = notifyLine(one.job, kMaximumNameBytes);
    problem.since = one.since_epoch_seconds;
    if (!one.run_id.empty()) problem.page = "/project/" + one.project + "/ci/" + one.run_id;
    const std::string runner = one.runner == kCiPrimaryRunnerName ? "The server's own CI runner"
                                                                  : "The CI runner " + notifyLine(one.runner, kMaximumNameBytes);
    switch (one.kind) {
      case CiProblemKind::kUnpublished:
        problem.kind = "ci-publish";
        problem.title = "The results of a CI run of " + one.project + " could not be published";
        problem.over_title = "The results of the CI run of " + one.project + " are published";
        break;
      case CiProblemKind::kSilent:
        problem.kind = "ci-stuck";
        problem.title = "A CI run of " + one.project + " is stuck";
        problem.over_title = "The CI run of " + one.project + " goes on";
        problem.detail = (problem.job.empty() ? "" : "Job " + problem.job + ": ") + runner + " no longer reports";
        break;
      case CiProblemKind::kWaiting:
        if (settings.waiting_minutes == 0 || one.since_epoch_seconds == 0 ||
            now < one.since_epoch_seconds + std::uint64_t{settings.waiting_minutes} * 60 ||
            (away && one.wait == CiWaitKind::kRunnersAway) ||
            ((one.wait == CiWaitKind::kEarlierRun || one.wait == CiWaitKind::kPublication) &&
             blocked.contains(branchOf(one)))) {
          continue;
        }
        problem.kind = "ci-waiting";
        problem.error = false;
        problem.title = "A CI run of " + one.project + " has waited for more than " +
                        std::to_string(settings.waiting_minutes) + " minutes";
        problem.over_title = "The CI run of " + one.project + " no longer waits";
        problem.detail = (problem.job.empty() ? "Reason: " : "Job " + problem.job + ": ") +
                         std::string(waitReason(one.wait.value_or(CiWaitKind::kStarting)));
        break;
      case CiProblemKind::kRunnerAway:
        problem.kind = "runner-offline";
        problem.title = runner + " is not available, and " + std::to_string(one.count) +
                        (one.count == 1 ? " job waits for it" : " jobs wait for it");
        problem.over_title = runner + " is available again, or nothing waits for it any more";
        break;
      case CiProblemKind::kSetAside:
        problem.kind = "damaged-ci-records";
        problem.error = false;
        problem.title = "Damaged CI records were set aside";
        break;
    }
    // Per project, not per run: ten runs that wait for one approval are one
    // problem to the owner.
    problem.key = "ci-health:" + problem.kind + ":" + (one.project.empty() ? one.runner : one.project);
    add(std::move(problem));
  }
}

}  // namespace

std::vector<NotifyProblem> notifyProblemsOfDoctor(const ServerDoctorReport& report, const NotifySettings& settings) {
  std::map<std::string, NotifyProblem> problems;
  for (const ServerDoctorCheck& check : report.checks) {
    // The state of the CI is told run by run, from the same source as these.
    if (check.severity == DoctorSeverity::Ok || (check.id.starts_with("ci.") && check.id != "ci.runner_versions")) continue;
    const Finding* const finding = findingFor(check);
    NotifyProblem problem;
    problem.kind = finding != nullptr ? std::string(finding->kind) : notifyLine(check.id, 64);
    if (settings.ignored.contains(problem.kind) || settings.ignored.contains(check.id)) continue;
    problem.key = "server:" + problem.kind + (check.project.empty() ? "" : ":" + check.project);
    problem.error = check.severity == DoctorSeverity::Error;
    problem.project = check.project;
    problem.title = finding != nullptr ? std::string(finding->title) : "The server check \"" + problem.kind + "\" failed";
    if (!check.project.empty()) problem.title += " (" + check.project + ")";
    const auto [known, added] = problems.emplace(problem.key, problem);
    if (!added) known->second.error = known->second.error || problem.error;
  }
  std::vector<NotifyProblem> list;
  for (auto& [key, problem] : problems) list.push_back(std::move(problem));
  return list;
}

void observeNotifyCi(const std::filesystem::path& state_root, const std::filesystem::path& repo_root,
                     const NotifySettings& settings, const NotifyState& known, std::uint64_t now,
                     NotifyObservation& observation) {
  observeHealth(state_root, settings, now, observation);
  const bool ignored = settings.ignored.contains("ci-failed");
  std::set<std::string> projects;
  for (const auto& entry : std::filesystem::directory_iterator(repo_root)) {
    const auto name = entry.path().filename().string();
    if (!name.ends_with(".git") || !entry.is_directory()) continue;
    const auto project = name.substr(0, name.size() - 4);
    if (isValidProjectName(project) && !ignored && !settings.muted.contains(project) &&
        isProjectCiEnabled(state_root, project)) {
      projects.insert(project);
    }
  }
  std::set<std::string> decided;
  for (const std::string& project : projects) {
    const auto repository = repo_root / (project + ".git");
    const auto standard = defaultBranch(repository);
    auto runs = loadCiRuns(state_root, project, kRunsRead, /*workflows_only=*/true);
    // A run that repeats an old one says something about that old commit, not
    // about the branch as it is now, so it takes the place of the original.
    std::stable_sort(runs.begin(), runs.end(), [](const CiRunRecord& a, const CiRunRecord& b) {
      const auto place = [](const CiRunRecord& run) { return run.rerun_of.empty() ? run.run_id : run.rerun_of; };
      return std::pair(place(a), a.run_id) > std::pair(place(b), b.run_id);
    });
    for (const CiRunRecord& run : runs) {
      // Only an end that says something about the code: not a run that was
      // cancelled, superseded, skipped, or is still under way.
      if (!failed(run) && run.status != CiRunStatus::Success) continue;
      const bool tag = run.ref.starts_with(kTagPrefix);
      const bool branch = run.ref.starts_with(kBranchPrefix);
      if (!tag && !branch) continue;
      const std::string name = branch ? run.ref.substr(kBranchPrefix.size()) : std::string{};
      if (branch && !settings.all_branches && name != standard) continue;
      const std::string key = "ci:" + project + ":" + (tag ? std::string("tags") : refInKey(run.ref));
      if (!decided.insert(key).second) continue;  // a newer run has decided it
      if (!failed(run)) continue;
      if (branch && name != standard && branchIsGone(repository, name)) {
        observation.forgotten.insert(key);
        continue;
      }
      observation.problems.push_back(runProblem(state_root, run, key, settings.log_lines));
    }
  }
  // A failure whose run was cleaned up, or lies behind many runs of other
  // branches, is not over. It is dropped when nobody can say any more whether
  // it is.
  for (const auto& [key, entry] : known.entries) {
    const NotifyProblem& problem = entry.problem;
    if (problem.kind != "ci-failed" || decided.contains(key)) continue;
    bool gone = !projects.contains(problem.project);
    const std::string branch_key = "ci:" + problem.project + ":" + std::string(kBranchPrefix);
    if (!gone && key.starts_with(branch_key)) {
      const auto repository = repo_root / (problem.project + ".git");
      const auto branch = key.substr(branch_key.size());
      gone = defaultBranch(repository) != branch && (!settings.all_branches || branchIsGone(repository, branch));
    }
    if (gone) observation.forgotten.insert(key);
    else if (entry.over == 0) observation.problems.push_back(problem);
  }
}

}  // namespace ckgit
