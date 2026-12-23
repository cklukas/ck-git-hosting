// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/mirror_service.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <iostream>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <thread>

#include "ckgit/control_rpc.hpp"
#include "ckgit/mirror.hpp"
#include "ckgit/mirror_push.hpp"
#include "ckgit/mirror_report.hpp"
#include "ckgit/repository_store.hpp"

namespace ckgit {
namespace {

// What a record asks for. Looking at this server costs nothing; only a change
// that has to be pushed makes a connection. Comparing always asks the
// destination, and therefore includes looking.
constexpr std::string_view kLook = "look";
constexpr std::string_view kCompare = "compare";

constexpr std::uint64_t kCompareSeconds = 24 * 3600;
// Somebody who pushes a branch and then its tags, or ten times in a minute,
// makes one push there. Counted from the first push that is waiting.
constexpr std::chrono::seconds kSettle{5};

std::uint64_t now() { return static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr))); }

std::string joinWork(const std::string& older, const std::string& newer) {
  return std::string(older == kCompare || newer == kCompare ? kCompare : kLook);
}

void enqueue(const std::filesystem::path& state_root, std::string_view project, std::string_view work, bool at_once) {
  OutboxEnqueueOptions options;
  options.merge = joinWork;
  options.now = at_once;
  static_cast<void>(enqueueOutbox(state_root, kMirrorQueue, project, work, options));
}

void tellDashboard(const MirrorServiceOptions& options, const std::string& project) {
  if (!options.control_socket) return;
  try {
    forwardControlRpc(*options.control_socket, "admin", "refresh", {project}, nullptr, std::chrono::seconds(2));
  } catch (const std::exception&) {
    // The dashboard may be down; its periodic sweep catches up.
  }
}

OutboxOutcome handle(const MirrorServiceOptions& options, const OutboxRecord& record, const StopSignal& stop) {
  const auto& project = record.key;
  if (record.payload == kLook && record.attempts <= 1) {
    const auto due = record.created_epoch_seconds + static_cast<std::uint64_t>(kSettle.count());
    // Only while the clock agrees: after a jump there is nothing to wait for.
    while (now() < due && now() >= record.created_epoch_seconds) {
      if (stop.requested()) return OutboxOutcome::interrupted();
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  MirrorRunOptions run_options;
  run_options.should_continue = [&stop] { return !stop.requested(); };
  const MirrorPaths paths{options.repo_root, options.state_root};
  const auto config = loadMirrorConfig(options.state_root, project);
  // After a failure the destination has to be asked, whatever began the work.
  const bool connect = record.payload != kLook || record.attempts > 1;
  const auto result = runMirror(paths, project, connect, run_options);
  if (config && result.end != MirrorRunEnd::kGone) {
    if (const auto event = mirrorRunEvent(*config, result.before, result.after, !result.pushed.empty(), now())) {
      try {
        static_cast<void>(appendHostedStateEvent(options.repo_root, options.state_root, *event, project, "mirror"));
      } catch (const std::exception& error) {
        std::cerr << "ck-outboxd: mirror of " << project << ": cannot record an event: " << error.what() << "\n";
      }
    }
    tellDashboard(options, project);
    if (!result.reason.empty() || !result.pushed.empty()) {
      std::cout << "ck-outboxd: mirror of " << project << ": ";
      if (!result.pushed.empty()) std::cout << result.pushed.size() << (result.pushed.size() == 1 ? " ref" : " refs") << " changed at the destination";
      if (!result.reason.empty()) std::cout << (result.pushed.empty() ? "" : "; ") << result.reason;
      std::cout << "\n" << std::flush;
    }
  }
  switch (result.end) {
    case MirrorRunEnd::kInterrupted: return OutboxOutcome::interrupted();
    case MirrorRunEnd::kRetry: return OutboxOutcome::retry(result.reason);
    case MirrorRunEnd::kContinue:
      // Back to the end of the queue: another mirror gets its turn between
      // two parts of a large push.
      enqueue(options.state_root, project, kCompare, false);
      return OutboxOutcome::done();
    // A stopped mirror has its own record of what is wrong. Trying it again
    // before somebody acted, or before the daily comparison, is pointless.
    case MirrorRunEnd::kStopped:
    case MirrorRunEnd::kDone:
    case MirrorRunEnd::kGone: return OutboxOutcome::done();
  }
  return OutboxOutcome::done();
}

}  // namespace

void noteMirrorWork(const std::filesystem::path& state_root, std::string_view project) noexcept {
  try {
    struct stat status {};
    if (::lstat((mirrorDirectory(state_root, project) / "mirror.ini").c_str(), &status) != 0) return;
    enqueue(state_root, project, kLook, false);
  } catch (const std::exception& error) {
    std::cerr << "ckgit post-receive: the mirror was not told about this push; its daily comparison will notice: " << error.what() << "\n";
  }
}

void orderMirrorWork(const std::filesystem::path& state_root, std::string_view project) {
  enqueue(state_root, project, kCompare, true);
}

void addMirrorParts(OutboxParts& parts, const MirrorServiceOptions& options) {
  OutboxLane lane;
  lane.queue = kMirrorQueue;
  // One at a time: the server's line and its single disk are shared with the
  // people who use it.
  lane.threads = 1;
  lane.retry.first_delay = std::chrono::minutes(1);
  lane.retry.maximum_delay = std::chrono::hours(1);
  // A mirror is not given up: the network may be away for weeks.
  lane.retry.attempts = std::numeric_limits<unsigned>::max();
  lane.merge = joinWork;
  lane.handle = [options](const OutboxRecord& record, const StopSignal& stop) { return handle(options, record, stop); };
  parts.lanes.push_back(std::move(lane));

  OutboxJob job;
  job.name = "mirror comparison";
  job.run = [options, first = true](const StopSignal& stop) mutable {
    for (const auto& project : listMirrors(options.state_root)) {
      if (stop.requested()) break;
      try {
        const auto config = loadMirrorConfig(options.state_root, project);
        if (!config || !config->started) continue;
        const auto status = loadMirrorStatus(options.state_root, project);
        // A run without a connection is no comparison; a failed one was an attempt.
        const auto compared = status.problem == MirrorProblem::kNone ? status.last_check_epoch_seconds : status.last_run_epoch_seconds;
        const auto time = now();
        // After a start, a push may have gone unnoticed: looking is cheap.
        if (compared > time || time - compared >= kCompareSeconds) enqueue(options.state_root, project, kCompare, false);
        else if (first) enqueue(options.state_root, project, kLook, false);
      } catch (const std::exception& error) {
        std::cerr << "ck-outboxd: mirror of " << project << ": " << error.what() << "\n";
      }
    }
    first = false;
    return std::chrono::milliseconds(std::chrono::minutes(30));
  };
  parts.jobs.push_back(std::move(job));
}

}  // namespace ckgit
