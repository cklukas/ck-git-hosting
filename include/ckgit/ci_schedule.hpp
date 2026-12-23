// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ckgit {

// How far back a missed `on.schedule` run is still made up for: after a pause
// longer than this, a schedule simply goes on with its next time.
inline constexpr std::uint64_t kCiScheduleCatchUpMinutes = 24 * 60;

// How long the clock must stand more than that behind the last evaluation
// before the scheduler takes it as the right one. A machine without a clock of
// its own starts in the past and is set a little later.
inline constexpr std::chrono::minutes kCiScheduleClockPatience{15};

struct CiScheduleResult {
  std::vector<std::pair<std::string, std::string>> queued;  // project and job id
  std::vector<std::string> problems;                        // to report; each names its project
};

// Queues the default-branch runs that `on.schedule` asks for. What has been
// evaluated is kept in <state_root>/ci/schedule.ini, so that every minute is
// evaluated once, however late, by whichever process gets to it:
//
//   - Minutes that passed unevaluated -- the scheduler was not running, or the
//     clock was set forward -- are looked at together. A project with at least
//     one scheduled time among them gets one run, not one per time. After more
//     than kCiScheduleCatchUpMinutes only the current minute is looked at.
//   - When the clock is set back, nothing happens until it has passed the last
//     evaluated minute again.
//   - A run is written down, with its id, before it is queued, and is queued
//     again under the same id only if a crash kept it from being. A project
//     that could not be read or queued is tried again every minute, for as long
//     as a missed run is made up for.
//   - The first evaluation of a new state root only sets the starting point.
//
// All times are UTC. Evaluate at least once per minute.
class CiScheduler {
 public:
  using Clock = std::chrono::steady_clock;
  CiScheduler(std::filesystem::path state_root, std::filesystem::path repo_root)
      : state_root_(std::move(state_root)), repo_root_(std::move(repo_root)) {}

  // Throws when the state cannot be read or written; nothing is queued then
  // that a later evaluation would not know of.
  CiScheduleResult evaluate(std::uint64_t now_epoch_seconds, Clock::time_point now = Clock::now());

 private:
  std::filesystem::path state_root_;
  std::filesystem::path repo_root_;
  std::optional<Clock::time_point> behind_since_;
  std::set<std::string> reported_;  // runs whose trouble was reported already
};

}  // namespace ckgit
