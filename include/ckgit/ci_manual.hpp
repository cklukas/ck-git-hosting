// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ckgit/ci_store.hpp"

namespace ckgit {

// Runs an operator asks for in the dashboard: start one for a branch or a tag,
// or repeat an earlier one. The dashboard never touches the queue. As with a
// cancellation it only leaves a small file,
//
//   <state_root>/ci/requests/<key>.ini
//
// and the owner of the queue (`ck-ci-runnerd serve`) takes it, checks it
// against the repository and the queue as they are by then, and writes its
// answer into the same file, where the dashboard finds it. The key comes from
// the form that was sent: a form sent twice, reloaded, or found again with the
// browser's Back button names the same file and gets the first answer again.

enum class CiManualAction {
  kStart,        // build the current commit of a branch or tag
  kRerun,        // repeat a finished run with all its jobs
  kRerunFailed,  // repeat its jobs that did not succeed
  kRerunJob,     // repeat one of its jobs
};
std::string_view ciManualActionName(CiManualAction action);
std::optional<CiManualAction> ciManualActionFromName(std::string_view name);

enum class CiManualState {
  kWaiting,  // left by the dashboard, not looked at yet
  kTaken,    // its run id is chosen, so a restart can tell whether it was queued
  kQueued,   // answered: result_run_id is the new run
  kActive,   // answered: result_run_id was already doing the same work
  kRefused,  // answered: message says why
};

struct CiManualRequest {
  std::string key;
  std::string project_name;
  CiManualAction action = CiManualAction::kStart;
  std::string ref;     // kStart: refs/heads/... or refs/tags/...
  std::string run_id;  // the others: the run to repeat
  std::string job;     // kRerunJob: the job's name in the workflow
  std::uint64_t requested_epoch_seconds = 0;
  CiManualState state = CiManualState::kWaiting;
  std::string result_run_id;
  std::string message;
};
bool ciManualRequestIsOpen(const CiManualRequest& request);

// How long a rendered form can be sent, and how long the CI service may take to
// get to it. Answers are kept longer than both, so that a form which can still
// be sent always finds the answer to its first use.
inline constexpr std::uint64_t kCiManualFormSeconds = 24 * 3600;
inline constexpr std::uint64_t kCiManualAnswerSeconds = 3 * kCiManualFormSeconds;
// Who asked, in the job, the events and the log.
inline constexpr char kCiDashboardClient[] = "dashboard";
// Requests of one project the CI service has not looked at yet, and runs of one
// project started by hand that wait in the queue. A person never needs more;
// both only keep a stuck key or a script from filling the queue.
inline constexpr std::size_t kMaximumOpenCiManualRequests = 8;
inline constexpr std::size_t kMaximumWaitingCiManualRuns = 5;

// A key for one rendered form. It carries the time it was made.
std::string newCiManualKey();
// Why a form with this key is not accepted, as a sentence, or empty.
std::string ciManualKeyProblem(std::string_view key, std::uint64_t now_epoch_seconds);

struct CiManualSubmission {
  // The request on record under this key: the one just stored, or the one the
  // same form left earlier. Absent when the request was refused at once.
  std::optional<CiManualRequest> request;
  std::string problem;  // why it was refused, as a sentence
};
// Stores a request, or finds the one its form left before. `request` carries the
// key, the project, and what to do; everything else is filled in here.
CiManualSubmission submitCiManualRequest(const std::filesystem::path& state_root, CiManualRequest request,
                                         std::uint64_t now_epoch_seconds = 0);
std::optional<CiManualRequest> loadCiManualRequest(const std::filesystem::path& state_root, std::string_view key);

// --- what a run would do ----------------------------------------------------

struct CiPlannedJob {
  std::string name;
  std::vector<std::string> runs_on;
  bool optional = false;
};

// What starting a run would do now, decided by the same code that decides about
// a push. The page shows it before the button is pressed, and the CI service
// decides again when it queues the run.
struct CiRunPlan {
  std::string ref;        // the full name of the branch or tag
  std::string commit_id;  // what a push of that ref would build
  std::string problem;    // why no run can be started, as a sentence, or empty
  std::vector<CiPlannedJob> jobs;
  std::vector<std::string> reused;  // jobs of the repeated run whose results are kept
  bool distributed = false;     // the jobs are placed one by one, each a run of its own
  std::string release_tag;      // set when a successful run publishes this release
  bool publishes_site = false;  // a successful run publishes the project's site
};
// `ref` is a full ref name or, as a person types it, the name of a branch or
// (when there is no such branch) of a tag. Never throws for an answer that is
// merely "no": that is `problem`.
CiRunPlan planCiStart(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                      std::string_view project_name, std::string_view ref);
// The same for repeating `run`, a run as a whole, with `action`. The rules are
// those of planCiRerun; this adds what the page has to say about it.
CiRunPlan planCiRepeat(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                       const CiRunRecord& run, CiManualAction action, std::string_view job = {});

// The run that already does the work of `plan`: same project, ref and commit,
// waiting or running, and with all its jobs. Empty when there is none.
std::string activeCiRunFor(const std::filesystem::path& state_root, std::string_view project_name,
                           const CiRunPlan& plan);

// --- the owner of the queue -------------------------------------------------

// The directory the CI service watches for new requests (created when absent).
std::filesystem::path ensureCiManualDirectory(const std::filesystem::path& state_root);

// Answers every open request, oldest first, and forgets answers nobody can ask
// for any more. Each request is answered once: one that was interrupted by a
// restart is finished rather than repeated. Returns the requests answered now.
std::vector<CiManualRequest> handleCiManualRequests(const std::filesystem::path& state_root,
                                                    const std::filesystem::path& repository_root,
                                                    std::uint64_t now_epoch_seconds = 0);

// Answers requests as they arrive, on a thread of its own: the runner that owns
// the queue executes jobs meanwhile, for half an hour if need be, and nobody
// should wait that long to learn that a branch does not exist. The callbacks
// are called on that thread.
class CiManualService {
 public:
  CiManualService(std::filesystem::path state_root, std::filesystem::path repository_root,
                  std::function<void(const CiManualRequest&)> answered,
                  std::function<void(const std::string&)> failed);
  ~CiManualService();
  CiManualService(const CiManualService&) = delete;
  CiManualService& operator=(const CiManualService&) = delete;

 private:
  void run();
  std::filesystem::path state_root_;
  std::filesystem::path repository_root_;
  std::function<void(const CiManualRequest&)> answered_;
  std::function<void(const std::string&)> failed_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace ckgit
