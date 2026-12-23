// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_manual.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <random>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ckgit/ci_rerun.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/dir_watch.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumRequestBytes = 8 * 1024;
constexpr std::size_t kMaximumRefBytes = 512;
constexpr std::string_view kSuffix = ".ini";
constexpr std::string_view kBranchPrefix = "refs/heads/";
constexpr std::string_view kTagPrefix = "refs/tags/";
constexpr auto kGitTimeout = std::chrono::seconds(20);
// A clock that was set back a little must not make a fresh page unusable.
constexpr std::uint64_t kClockToleranceSeconds = 300;

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error("ci requests: " + message); }

std::uint64_t currentEpoch() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
}

class Descriptor {
 public:
  explicit Descriptor(int value) : value_(value) {}
  ~Descriptor() {
    if (value_ >= 0) ::close(value_);
  }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  operator int() const { return value_; }

 private:
  int value_;
};

bool isPrivate(int descriptor, bool directory, struct stat* status) {
  return ::fstat(descriptor, status) == 0 && status->st_uid == ::geteuid() && (status->st_mode & 0077) == 0 &&
         (directory ? S_ISDIR(status->st_mode) : S_ISREG(status->st_mode));
}

// Opens <state_root>/ci/requests, creating it for a writer. A reader of a
// server where nobody ever asked for a run gets -1.
int openRequests(const std::filesystem::path& state_root, bool create) {
  int directory = ::open(validatedMetadataRoot(state_root).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (directory < 0) fail("could not open the state directory");
  for (const char* name : {"ci", "requests"}) {
    const Descriptor parent(directory);
    if (create && ::mkdirat(parent, name, 0700) != 0 && errno != EEXIST) fail("could not create the directory");
    directory = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0) {
      if (!create && errno == ENOENT) return -1;
      fail("could not open the directory");
    }
    struct stat status {};
    if (!isPrivate(directory, true, &status)) {
      ::close(directory);
      fail("the directory is not private and owned by this user");
    }
  }
  return directory;
}

std::optional<std::string> readRequestFile(int directory, const std::string& name) {
  const Descriptor file(::openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (file < 0) {
    if (errno == ENOENT) return std::nullopt;
    fail("could not open a request");
  }
  struct stat status {};
  if (!isPrivate(file, false, &status) || status.st_size < 0 ||
      static_cast<std::size_t>(status.st_size) > kMaximumRequestBytes) {
    fail("a request is unsafe or too large");
  }
  std::string content(static_cast<std::size_t>(status.st_size), '\0');
  std::size_t offset = 0;
  while (offset < content.size()) {
    const ssize_t received = ::read(file, content.data() + offset, content.size() - offset);
    if (received < 0 && errno == EINTR) continue;
    if (received <= 0) fail("could not read a request");
    offset += static_cast<std::size_t>(received);
  }
  return content;
}

// Writes `content` beside `name` and puts it in place in one step: over an
// earlier version, or (`only_new`) only when there is none. False when there
// is one.
bool placeRequestFile(int directory, const std::string& name, std::string_view content, bool only_new) {
  std::random_device device;
  const std::string staging = ".staging-" + std::to_string(::getpid()) + "-" + std::to_string(device());
  {
    const Descriptor file(::openat(directory, staging.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (file < 0) fail("could not store a request");
    std::size_t offset = 0;
    while (offset < content.size()) {
      const ssize_t written = ::write(file, content.data() + offset, content.size() - offset);
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) break;
      offset += static_cast<std::size_t>(written);
    }
    if (offset != content.size() || ::fsync(file) != 0) {
      ::unlinkat(directory, staging.c_str(), 0);
      fail("could not write a request");
    }
  }
  // A hard link is the one way to say "unless it exists" that also holds
  // against another process.
  const int placed = only_new ? ::linkat(directory, staging.c_str(), directory, name.c_str(), 0)
                              : ::renameat(directory, staging.c_str(), directory, name.c_str());
  const int error = placed == 0 ? 0 : errno;
  if (only_new || placed != 0) ::unlinkat(directory, staging.c_str(), 0);
  if (error == EEXIST && only_new) return false;
  if (error != 0 || ::fsync(directory) != 0) fail("could not commit a request");
  return true;
}

std::vector<std::string> requestNames(int directory) {
  const int copy = ::openat(directory, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  DIR* listing = copy < 0 ? nullptr : ::fdopendir(copy);
  if (listing == nullptr) {
    if (copy >= 0) ::close(copy);
    fail("could not list the directory");
  }
  std::vector<std::string> names;
  while (const dirent* entry = ::readdir(listing)) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..") names.emplace_back(name);
  }
  ::closedir(listing);
  std::sort(names.begin(), names.end());  // keys sort by time
  return names;
}

constexpr std::string_view stateName(CiManualState state) {
  switch (state) {
    case CiManualState::kWaiting: return "waiting";
    case CiManualState::kTaken: return "taken";
    case CiManualState::kQueued: return "queued";
    case CiManualState::kActive: return "active";
    case CiManualState::kRefused: return "refused";
  }
  return "";
}

std::string serialize(const CiManualRequest& request) {
  return "schema_version=1\nkey=" + request.key + "\nproject=" + request.project_name +
         "\naction=" + std::string(ciManualActionName(request.action)) + "\nref_hex=" + hexEncode(request.ref) +
         "\nrun_id=" + request.run_id + "\njob=" + request.job +
         "\nrequested_epoch=" + std::to_string(request.requested_epoch_seconds) +
         "\nstate=" + std::string(stateName(request.state)) + "\nresult_run_id=" + request.result_run_id +
         "\nmessage_hex=" + hexEncode(request.message) + "\n";
}

// The full name of a branch or tag, by Git's own rules for such names.
bool isRefName(std::string_view ref) {
  if (ref.size() > kMaximumRefBytes || !isValidUtf8(ref)) return false;
  for (const auto prefix : {kBranchPrefix, kTagPrefix}) {
    if (ref.starts_with(prefix)) return isValidBranchName(ref.substr(prefix.size()));
  }
  return false;
}

// What the dashboard may ask for. The CI service applies the same rules to what
// it reads, so nothing else ever reaches the queue.
bool isWellFormed(const CiManualRequest& request) {
  if (!isValidCiId(request.key) || !isValidProjectName(request.project_name)) return false;
  const bool starts = request.action == CiManualAction::kStart;
  if (starts != request.run_id.empty() || starts == request.ref.empty()) return false;
  if (starts && !isRefName(request.ref)) return false;
  if (!starts && !isValidCiId(request.run_id)) return false;
  return (request.action == CiManualAction::kRerunJob) == !request.job.empty() &&
         (request.job.empty() || isValidCiArtifactName(request.job));
}

std::optional<CiManualRequest> parse(std::string_view content) {
  std::vector<std::string_view> lines;
  while (!content.empty()) {
    const std::size_t newline = content.find('\n');
    if (newline == std::string_view::npos) return std::nullopt;
    lines.push_back(content.substr(0, newline));
    content.remove_prefix(newline + 1);
  }
  constexpr std::string_view keys[] = {"schema_version=", "key=",   "project=",         "action=",
                                       "ref_hex=",        "run_id=", "job=",             "requested_epoch=",
                                       "state=",          "result_run_id=", "message_hex="};
  if (lines.size() != std::size(keys)) return std::nullopt;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    if (lines[index].rfind(keys[index], 0) != 0) return std::nullopt;
    lines[index].remove_prefix(keys[index].size());
  }
  CiManualRequest request;
  request.key = lines[1];
  request.project_name = lines[2];
  const auto action = ciManualActionFromName(lines[3]);
  const auto ref = lines[4].empty() ? std::optional<std::string>("") : hexDecode(lines[4], kMaximumRefBytes);
  request.run_id = lines[5];
  request.job = lines[6];
  const auto [end, error] =
      std::from_chars(lines[7].data(), lines[7].data() + lines[7].size(), request.requested_epoch_seconds);
  request.result_run_id = lines[9];
  const auto message = lines[10].empty() ? std::optional<std::string>("") : hexDecode(lines[10], kMaximumCiDetailBytes);
  if (lines[0] != "1" || !action || !ref || !message || error != std::errc{} || end != lines[7].data() + lines[7].size() ||
      (!request.result_run_id.empty() && !isValidCiId(request.result_run_id)))
    return std::nullopt;
  request.action = *action;
  request.ref = *ref;
  request.message = *message;
  bool known = false;
  for (const auto state : {CiManualState::kWaiting, CiManualState::kTaken, CiManualState::kQueued,
                           CiManualState::kActive, CiManualState::kRefused}) {
    if (lines[8] != stateName(state)) continue;
    request.state = state;
    known = true;
  }
  const bool has_run = request.state == CiManualState::kTaken || request.state == CiManualState::kQueued ||
                       request.state == CiManualState::kActive;
  if (!known || has_run == request.result_run_id.empty() || !isWellFormed(request)) return std::nullopt;
  return request;
}

std::optional<CiManualRequest> loadRequest(int directory, const std::string& name) {
  const auto content = readRequestFile(directory, name);
  if (!content) return std::nullopt;
  auto request = parse(*content);
  if (request && request->key + std::string(kSuffix) != name) return std::nullopt;
  return request;
}

bool sameWish(const CiManualRequest& left, const CiManualRequest& right) {
  return left.project_name == right.project_name && left.action == right.action && left.ref == right.ref &&
         left.run_id == right.run_id && left.job == right.job;
}

}  // namespace

std::string_view ciManualActionName(CiManualAction action) {
  switch (action) {
    case CiManualAction::kStart: return "start";
    case CiManualAction::kRerun: return "rerun";
    case CiManualAction::kRerunFailed: return "rerun-failed";
    case CiManualAction::kRerunJob: return "rerun-job";
  }
  return "";
}

std::optional<CiManualAction> ciManualActionFromName(std::string_view name) {
  for (const auto action : {CiManualAction::kStart, CiManualAction::kRerun, CiManualAction::kRerunFailed,
                            CiManualAction::kRerunJob}) {
    if (name == ciManualActionName(action)) return action;
  }
  return std::nullopt;
}

bool ciManualRequestIsOpen(const CiManualRequest& request) {
  return request.state == CiManualState::kWaiting || request.state == CiManualState::kTaken;
}

std::string newCiManualKey() { return generateCiId(); }

std::string ciManualKeyProblem(std::string_view key, std::uint64_t now_epoch_seconds) {
  // generateCiId(): microseconds, a dash, and random digits.
  std::uint64_t micros = 0;
  const auto [end, error] = std::from_chars(key.data(), key.data() + key.size(), micros);
  if (!isValidCiId(key) || error != std::errc{} || end != key.data() + 20 || key.size() != 29 || *end != '-')
    return "The form was incomplete. Go back to the page, reload it, and try again.";
  const std::uint64_t made = micros / 1000000;
  if (made > now_epoch_seconds + kClockToleranceSeconds || now_epoch_seconds > made + kCiManualFormSeconds)
    return "This page was opened too long ago. Reload it and try again.";
  return {};
}

CiManualSubmission submitCiManualRequest(const std::filesystem::path& state_root, CiManualRequest request,
                                         std::uint64_t now_epoch_seconds) {
  if (now_epoch_seconds == 0) now_epoch_seconds = currentEpoch();
  request.requested_epoch_seconds = now_epoch_seconds;
  request.state = CiManualState::kWaiting;
  request.result_run_id.clear();
  request.message.clear();
  if (!isWellFormed(request)) return {std::nullopt, "The form was incomplete. Go back to the page, reload it, and try again."};
  if (auto problem = ciManualKeyProblem(request.key, now_epoch_seconds); !problem.empty())
    return {std::nullopt, std::move(problem)};
  const Descriptor directory(openRequests(state_root, true));
  const std::string name = request.key + std::string(kSuffix);
  const auto earlier = [&]() -> CiManualSubmission {
    auto stored = loadRequest(directory, name);
    if (!stored || !sameWish(*stored, request))
      return {std::nullopt, "This form was already used for something else. Reload the page and try again."};
    return {std::move(stored), {}};
  };
  struct stat status {};
  if (::fstatat(directory, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) return earlier();
  std::size_t open = 0;
  for (const auto& other : requestNames(directory)) {
    if (!other.ends_with(kSuffix)) continue;
    try {
      const auto stored = loadRequest(directory, other);
      if (stored && ciManualRequestIsOpen(*stored) && stored->project_name == request.project_name) ++open;
    } catch (const std::exception&) {
      // A damaged file is no open request, and no reason to refuse this one.
    }
  }
  if (open >= kMaximumOpenCiManualRequests)
    return {std::nullopt, std::to_string(open) + " requests for this project are still waiting for the CI service. "
                          "Is ck-ci-runner.service running on the server?"};
  if (!placeRequestFile(directory, name, serialize(request), true)) return earlier();
  return {std::move(request), {}};
}

std::optional<CiManualRequest> loadCiManualRequest(const std::filesystem::path& state_root, std::string_view key) {
  if (!isValidCiId(key)) return std::nullopt;
  const Descriptor directory(openRequests(state_root, false));
  if (directory < 0) return std::nullopt;
  return loadRequest(directory, std::string(key) + std::string(kSuffix));
}

std::filesystem::path ensureCiManualDirectory(const std::filesystem::path& state_root) {
  const Descriptor directory(openRequests(state_root, true));
  return validatedMetadataRoot(state_root) / "ci" / "requests";
}

// --- what a run would do ----------------------------------------------------

namespace {

std::string firstLineOf(std::string text) {
  if (const auto end = text.find_first_of("\r\n"); end != std::string::npos) text.resize(end);
  return text;
}

// "branch main" or "tag v1".
std::string refInWords(std::string_view ref) {
  if (ref.starts_with(kBranchPrefix)) return "branch " + std::string(ref.substr(kBranchPrefix.size()));
  return "tag " + std::string(ref.substr(std::min(ref.size(), kTagPrefix.size())));
}

// The object a ref names, exactly as a push of it reports it: for an annotated
// tag the tag itself, whose message becomes the notes of the release. Only the
// name of a ref is accepted here, never an expression such as main~3 -- the run
// would carry the branch's name with a commit the branch does not have.
std::optional<std::string> refObject(const std::filesystem::path& repository, const std::string& ref) {
  const auto shown = runProcess({"git", "--no-optional-locks", "--git-dir", repository.string(), "show-ref",
                                 "--verify", "--hash", "--", ref},
                                kGitTimeout, 256);
  if (shown.timed_out) throw std::runtime_error("Git did not answer in time");
  const std::string id = firstLineOf(shown.output);
  if (shown.exit_code != 0 || !isValidObjectId(id)) return std::nullopt;
  return id;
}

bool isCommit(const std::filesystem::path& repository, const std::string& object) {
  const auto found = runProcess({"git", "--no-optional-locks", "--git-dir", repository.string(), "rev-parse",
                                 "--quiet", "--verify", "--end-of-options", object + "^{commit}"},
                                kGitTimeout, 256);
  if (found.timed_out) throw std::runtime_error("Git did not answer in time");
  return found.exit_code == 0;
}

bool isRepository(const std::filesystem::path& repository) {
  std::error_code error;
  return std::filesystem::is_directory(std::filesystem::symlink_status(repository, error));
}

std::string projectProblem(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                           std::string_view project_name) {
  if (!isRepository(repository)) return "The project does not exist any more.";
  if (!isProjectCiEnabled(state_root, project_name))
    return "CI is not enabled for this project. On the server, ckgit-admin ci enable " + std::string(project_name) +
           " enables it.";
  return {};
}

CiJobRequest jobOf(std::string_view project_name, const CiRunPlan& plan) {
  CiJobRequest job;
  job.project_name = std::string(project_name);
  job.ref = plan.ref;
  job.commit_id = plan.commit_id;
  job.client_id = kCiDashboardClient;
  job.origin = kCiOriginDashboard;
  job.queued_epoch_seconds = currentEpoch();
  return job;
}

CiRerunRequest rerunRequest(const std::string& project_name, const std::string& run_id, CiManualAction action,
                            std::string_view job) {
  CiRerunRequest request;
  request.project_name = project_name;
  request.run_id = run_id;
  request.scope = action == CiManualAction::kRerunJob      ? CiRerunScope::kJob
                  : action == CiManualAction::kRerunFailed ? CiRerunScope::kFailedJobs
                                                           : CiRerunScope::kRun;
  request.job_name = std::string(job);
  request.client_id = kCiDashboardClient;
  request.origin = kCiOriginDashboard;
  return request;
}

// What the run would execute and publish, for the page and for the comparison
// with runs that are under way.
void describeWork(const CiPreparedJob& prepared, CiRunPlan& plan) {
  const CiWorkflow& workflow = prepared.workflow;
  plan.distributed = workflow.version == 2;
  for (const CiJob& job : workflow.jobs)
    plan.jobs.push_back({job.name, plan.distributed ? job.runs_on : workflow.runs_on, job.optional});
  if (prepared.is_release) plan.release_tag = prepared.release_tag;
  plan.publishes_site = prepared.is_default_branch && workflow.pages_path.has_value();
}

// The run as a whole that a queued or claimed job belongs to.
const std::string& runOf(const CiJobRequest& job) { return job.parent_run_id.empty() ? job.job_id : job.parent_run_id; }

std::string sentence(std::string text) {
  text = firstLineOf(std::move(text));
  if (!text.empty() && text.back() != '.') text += '.';
  return text;
}

}  // namespace

CiRunPlan planCiStart(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                      std::string_view project_name, std::string_view ref) {
  CiRunPlan plan;
  try {
    if (plan.problem = projectProblem(state_root, repository, project_name); !plan.problem.empty()) return plan;
    const bool full = ref.starts_with(kBranchPrefix) || ref.starts_with(kTagPrefix);
    if (!isRefName(full ? std::string(ref) : std::string(kBranchPrefix) + std::string(ref))) {
      plan.problem = "This is not the name of a branch or tag.";
      return plan;
    }
    std::optional<std::string> object;
    if (full) {
      plan.ref = ref;
      object = refObject(repository, plan.ref);
      if (!object) plan.problem = "There is no " + refInWords(ref) + " any more.";
    } else {
      for (const auto prefix : {kBranchPrefix, kTagPrefix}) {
        plan.ref = std::string(prefix) + std::string(ref);
        if ((object = refObject(repository, plan.ref))) break;
      }
      if (!object) {
        plan.ref.clear();
        plan.problem = "There is no branch or tag named " + std::string(ref) + ".";
      }
    }
    if (!object) return plan;
    if (!isCommit(repository, *object)) {
      plan.problem = "The " + refInWords(plan.ref) + " does not name a commit.";
      return plan;
    }
    plan.commit_id = *object;
    const auto preparation = prepareCiJob(repository, jobOf(project_name, plan), true);
    if (!preparation.prepared) {
      plan.problem = (preparation.status == CiRunStatus::Skipped
                          ? "The workflow has no job for " + refInWords(plan.ref) + ": "
                          : std::string("This commit cannot be built: ")) +
                     sentence(preparation.detail);
      return plan;
    }
    describeWork(*preparation.prepared, plan);
  } catch (const std::exception& error) {
    plan.problem = "The repository could not be read: " + sentence(error.what());
  }
  return plan;
}

CiRunPlan planCiRepeat(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                       const CiRunRecord& run, CiManualAction action, std::string_view job) {
  CiRunPlan plan;
  plan.ref = run.ref;
  plan.commit_id = run.commit_id;
  try {
    if (plan.problem = projectProblem(state_root, repository, run.project_name); !plan.problem.empty()) return plan;
    if (ciRunStatusIsActive(run.status)) {
      plan.problem = "The run is not over yet. It can run again afterwards.";
      return plan;
    }
    if (run.status == CiRunStatus::Skipped && !loadCiWorkflowParent(state_root, run.project_name, run.run_id)) {
      // Nothing ran, and the same commit gives the same answer.
      plan.problem = "This run was skipped, because the workflow has no job for " + refInWords(run.ref) + ": " +
                     sentence(run.detail);
      return plan;
    }
    if (!isCommit(repository, run.commit_id)) {
      plan.problem = "The commit of this run is not in the repository any more.";
      return plan;
    }
    CiJobRequest definition = jobOf(run.project_name, plan);
    definition.job_id = run.run_id;
    const auto preparation = prepareCiPublication(repository, definition);
    if (!preparation.prepared) {
      plan.problem = "This commit cannot be built: " + sentence(preparation.detail);
      return plan;
    }
    CiRerunPlan rerun;
    try {
      rerun = planCiRerun(state_root, repository, rerunRequest(run.project_name, run.run_id, action, job));
    } catch (const std::exception& error) {
      plan.problem = "This is not possible: " + sentence(error.what());
      return plan;
    }
    describeWork(*preparation.prepared, plan);
    if (!rerun.jobs.empty()) {
      std::erase_if(plan.jobs, [&](const CiPlannedJob& each) {
        return std::find(rerun.jobs.begin(), rerun.jobs.end(), each.name) == rerun.jobs.end();
      });
    }
    for (const auto& reused : rerun.reused) plan.reused.push_back(reused.job);
    if (!rerun.publishes) plan.publishes_site = false;
    // A release is not built from a tag that moved on or is gone.
    if (!rerun.publishes || (!plan.release_tag.empty() && refObject(repository, run.ref) != run.commit_id))
      plan.release_tag.clear();
  } catch (const std::exception& error) {
    plan.problem = "The repository could not be read: " + sentence(error.what());
  }
  return plan;
}

std::string activeCiRunFor(const std::filesystem::path& state_root, std::string_view project_name,
                           const CiRunPlan& plan) {
  std::vector<CiJobRequest> active = listCiQueuedJobs(state_root);
  for (auto& claim : listCiClaims(state_root)) active.push_back(std::move(claim.job));
  std::set<std::string> seen;
  std::string found;
  for (const CiJobRequest& job : active) {
    if (job.project_name != project_name || job.ref != plan.ref || job.commit_id != plan.commit_id) continue;
    const std::string& run = runOf(job);
    if (!seen.insert(run).second || isCiCancelRequested(state_root, project_name, run)) continue;
    // A runner stores the result of a run before it gives up its claim.
    const auto record = loadCiRun(state_root, project_name, run);
    if (record && !ciRunStatusIsActive(record->status)) continue;
    // A run that repeats a single job does not do the work of a whole workflow.
    if (!job.parent_run_id.empty() || plan.distributed) {
      const auto own = loadCiWorkflowJobs(state_root, project_name, run);
      const bool complete = std::all_of(plan.jobs.begin(), plan.jobs.end(), [&](const CiPlannedJob& wanted) {
        return std::any_of(own.begin(), own.end(),
                           [&](const CiJobRequest& candidate) { return candidate.workflow_job == wanted.name; });
      });
      if (!complete) continue;
    }
    found = std::max(found, run);
  }
  return found;
}

// --- the owner of the queue -------------------------------------------------

namespace {

// Whether a run under this id made it into the queue before a restart.
bool wasQueued(const std::filesystem::path& state_root, const std::string& project, const std::string& run_id) {
  refreshCiWorkflowGroups(state_root);  // finishes a graph that was committed but not laid out
  if (loadCiRun(state_root, project, run_id)) return true;
  const auto queued = listCiQueuedJobs(state_root);
  return std::any_of(queued.begin(), queued.end(), [&](const CiJobRequest& job) { return runOf(job) == run_id; }) ||
         loadCiClaim(state_root, run_id).has_value();
}

// How many runs somebody started by hand wait without any of their jobs
// having begun.
std::size_t waitingManualRuns(const std::filesystem::path& state_root, const std::string& project) {
  std::set<std::string> waiting;
  for (const auto& job : listCiQueuedJobs(state_root)) {
    if (job.project_name == project && job.origin == kCiOriginDashboard) waiting.insert(runOf(job));
  }
  for (const auto& claim : listCiClaims(state_root)) waiting.erase(runOf(claim.job));
  return waiting.size();
}

void recordStart(const std::filesystem::path& state_root, const CiManualRequest& request) {
  try {
    appendStateEvent(state_root, request.action == CiManualAction::kStart ? "ci-start" : "ci-rerun",
                     request.project_name, kCiDashboardClient);
  } catch (const std::exception&) {
    // The run itself says who started it; the event list is a convenience.
  }
}

void refuse(CiManualRequest& request, std::string message) {
  request.state = CiManualState::kRefused;
  request.result_run_id.clear();
  if (message.size() > kMaximumCiDetailBytes) message.resize(kMaximumCiDetailBytes);
  while (!isValidUtf8(message)) message.pop_back();
  request.message = std::move(message);
}

void queueRun(const std::filesystem::path& state_root, const std::filesystem::path& repository,
              const CiManualRequest& request, const CiRunPlan& plan) {
  if (request.action != CiManualAction::kStart) {
    auto rerun = rerunRequest(request.project_name, request.run_id, request.action, request.job);
    rerun.new_run_id = request.result_run_id;
    rerunCi(state_root, repository, rerun);
    return;
  }
  CiJobRequest job = jobOf(request.project_name, plan);
  job.job_id = request.result_run_id;
  enqueueCiWorkflow(state_root, repository, job);
}

// Decides one request. `store` makes its state durable.
void answer(const std::filesystem::path& state_root, const std::filesystem::path& repository_root,
            std::uint64_t now, CiManualRequest& request, const std::function<void()>& store) {
  if (request.state == CiManualState::kTaken && wasQueued(state_root, request.project_name, request.result_run_id)) {
    request.state = CiManualState::kQueued;
    recordStart(state_root, request);
    return;
  }
  if (now > request.requested_epoch_seconds + kCiManualFormSeconds) {
    refuse(request, "The CI service was not running for a day after this was requested. Ask again if the run is still wanted.");
    return;
  }
  // The id is chosen, and on record, before the ref is read: whoever pushes to
  // it later gets a later id, so the newer commit always wins, and whoever
  // finds this file after a crash can tell whether the run exists.
  if (request.state == CiManualState::kWaiting) {
    request.state = CiManualState::kTaken;
    request.result_run_id = generateCiId();
    store();
  }
  const auto repository = bareRepositoryPath(repository_root, request.project_name);
  CiRunPlan plan;
  if (request.action == CiManualAction::kStart) {
    plan = planCiStart(state_root, repository, request.project_name, request.ref);
  } else {
    const auto prior = loadCiRun(state_root, request.project_name, request.run_id);
    if (!prior) {
      refuse(request, "The run does not exist any more.");
      return;
    }
    plan = planCiRepeat(state_root, repository, *prior, request.action, request.job);
  }
  if (!plan.problem.empty()) {
    refuse(request, plan.problem);
    return;
  }
  if (const auto active = activeCiRunFor(state_root, request.project_name, plan); !active.empty()) {
    request.state = CiManualState::kActive;
    request.result_run_id = active;
    return;
  }
  if (const auto waiting = waitingManualRuns(state_root, request.project_name); waiting >= kMaximumWaitingCiManualRuns) {
    refuse(request, std::to_string(waiting) + " runs started from the dashboard are already waiting for a runner. "
                    "Wait for one of them to start, or cancel one.");
    return;
  }
  queueRun(state_root, repository, request, plan);
  request.state = CiManualState::kQueued;
  recordStart(state_root, request);
}

}  // namespace

std::vector<CiManualRequest> handleCiManualRequests(const std::filesystem::path& state_root,
                                                    const std::filesystem::path& repository_root,
                                                    std::uint64_t now_epoch_seconds) {
  std::vector<CiManualRequest> answered;
  const Descriptor directory(openRequests(state_root, false));
  if (directory < 0) return answered;
  // Two passes at once would queue a request twice.
  if (::flock(directory, LOCK_EX | LOCK_NB) != 0) return answered;
  const std::uint64_t now = now_epoch_seconds != 0 ? now_epoch_seconds : currentEpoch();
  for (const auto& name : requestNames(directory)) {
    std::optional<CiManualRequest> request;
    if (name.ends_with(kSuffix)) {
      try {
        request = loadRequest(directory, name);
      } catch (const std::exception&) {
      }
    }
    if (!request || !ciManualRequestIsOpen(*request)) {
      // An old answer, or something that is no request (a write that was
      // interrupted, a damaged file): nobody asks for it after this time.
      struct stat status {};
      if (::fstatat(directory, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISDIR(status.st_mode) &&
          now > static_cast<std::uint64_t>(std::max<time_t>(0, status.st_mtime)) + kCiManualAnswerSeconds)
        ::unlinkat(directory, name.c_str(), 0);
      continue;
    }
    const auto store = [&] { placeRequestFile(directory, name, serialize(*request), false); };
    try {
      answer(state_root, repository_root, now, *request, store);
    } catch (const std::exception& error) {
      // Whatever went wrong may have happened after the run was queued.
      if (request->state == CiManualState::kTaken &&
          wasQueued(state_root, request->project_name, request->result_run_id)) {
        request->state = CiManualState::kQueued;
      } else {
        refuse(*request, "The run could not be queued: " + sentence(error.what()));
      }
    }
    store();
    answered.push_back(std::move(*request));
  }
  return answered;
}

CiManualService::CiManualService(std::filesystem::path state_root, std::filesystem::path repository_root,
                                 std::function<void(const CiManualRequest&)> answered,
                                 std::function<void(const std::string&)> failed)
    : state_root_(std::move(state_root)), repository_root_(std::move(repository_root)),
      answered_(std::move(answered)), failed_(std::move(failed)), thread_([this] { run(); }) {}

CiManualService::~CiManualService() {
  stop_ = true;
  thread_.join();
}

void CiManualService::run() {
  constexpr auto kStopCheck = std::chrono::milliseconds(250);
  // The watch reports new files at once where the system has one; the rescan is
  // for those without, and for answers that have to be forgotten.
  constexpr auto kWatchedRescan = std::chrono::seconds(300);
  constexpr auto kUnwatchedRescan = std::chrono::seconds(1);
  // After a failure, whatever arrives has to wait: the pass itself writes into
  // the directory it watches, so on a full disk it would wake itself for ever.
  constexpr auto kAfterFailure = std::chrono::seconds(5);
  DirectoryWatch watch;
  bool watched = false;
  std::string last_failure;
  while (!stop_) {
    bool failing = false;
    try {
      // The directory first: what arrives during the pass wakes the next one.
      if (!watched) {
        watch.add(ensureCiManualDirectory(state_root_));
        watched = watch.active();
      }
      for (const auto& request : handleCiManualRequests(state_root_, repository_root_)) answered_(request);
      last_failure.clear();
    } catch (const std::exception& error) {
      if (last_failure != error.what()) failed_(error.what());
      last_failure = error.what();
      failing = true;
    }
    const std::chrono::milliseconds pause = failing ? kAfterFailure : watched ? kWatchedRescan : kUnwatchedRescan;
    const auto due = std::chrono::steady_clock::now() + pause;
    while (!stop_ && std::chrono::steady_clock::now() < due) {
      if (watch.wait(kStopCheck) && !failing) break;
    }
  }
}

}  // namespace ckgit
