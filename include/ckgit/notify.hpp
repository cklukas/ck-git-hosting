// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include "ckgit/notify_config.hpp"
#include "ckgit/notify_tracker.hpp"
#include "ckgit/outbox.hpp"
#include "ckgit/server_doctor.hpp"

namespace ckgit {

// Tells the owner when something is wrong with the server or its CI.
//
//   the server's state --monitor--> outbox queue "messages" --lane--> targets
//
// The monitor looks at the server every few minutes with the checks of
// `ckgit-admin doctor` and at the CI results whenever a job ends. It keeps what
// it told in <state_root>/outbox/monitor and has no other memory. Both parts run
// inside ck-outboxd and only when notify.ini exists.

inline constexpr char kNotifyQueue[] = "messages";

struct NotifyMonitorOptions {
  std::filesystem::path state_root;
  std::filesystem::path repo_root;
  std::function<ServerDoctorReport()> doctor;
  std::function<std::uint64_t()> clock;  // seconds since 1970; empty: the system clock
  NotifyRules rules;                     // remind_seconds comes from notify.ini
};

class NotifyMonitor {
 public:
  explicit NotifyMonitor(NotifyMonitorOptions options);
  // One look: finds out what is wrong, and queues what has to be told. Returns
  // how long to wait for the next one.
  std::chrono::seconds look();

 private:
  void observeCi(const NotifySettings& settings, const NotifyState& known, std::uint64_t now,
                 NotifyObservation& observation);

  NotifyMonitorOptions options_;
  std::string settings_digest_;
  std::string settings_error_;
  std::string ci_error_;
  std::optional<ServerDoctorReport> report_;
  std::uint64_t reported_ = 0;  // when report_ was made
  std::uint64_t again_ = 0;     // when it has to be made again to be sure; 0: never
};

// The parts of ck-outboxd for messages; adds nothing without notify.ini.
void addNotifyParts(OutboxParts& parts, const NotifyMonitorOptions& options);
OutboxLane notifyLane(const std::filesystem::path& state_root);

// What the doctor's findings and the CI runs are to the owner. Findings that
// are not problems, and kinds the owner ignores, are left out.
std::vector<NotifyProblem> notifyProblemsOfDoctor(const ServerDoctorReport& report, const NotifySettings& settings);
void observeNotifyCi(const std::filesystem::path& state_root, const std::filesystem::path& repo_root,
                     const NotifySettings& settings, const NotifyState& known, std::uint64_t now,
                     NotifyObservation& observation);

struct NotifyTargetStatus {
  std::string name;
  std::string type;
  bool configured = true;                       // false: only its history is left
  std::uint64_t last_success_epoch_seconds = 0;  // 0: never
  std::uint64_t failing_since_epoch_seconds = 0;
  unsigned failures = 0;
  std::string last_error;
  std::size_t waiting = 0;                       // events not delivered yet
  std::uint64_t next_attempt_epoch_seconds = 0;  // of what waits; 0: at once
  std::size_t given_up = 0;                      // messages dropped after the last attempt
};

struct NotifyStatus {
  bool configured = false;
  std::string error;              // why notify.ini cannot be used
  bool service_running = false;
  std::vector<NotifyTargetStatus> targets;
  std::vector<NotifyEntry> problems;  // what the owner was told and is not over
  std::size_t damaged = 0;            // records that could not be read
};
NotifyStatus readNotifyStatus(const std::filesystem::path& state_root);
std::string renderNotifyStatusText(const NotifyStatus& status, std::uint64_t now);
std::string renderNotifyStatusJson(const NotifyStatus& status);

// For the doctor: nothing without notify.ini, else whether messages arrive.
std::vector<ServerDoctorCheck> notifyDoctorChecks(const std::filesystem::path& state_root, std::uint64_t now);

// `ckgit-admin notify test`: queues a test message for one target or for all
// and waits for the service to deliver it. Prints one line per target and
// returns whether all arrived.
struct NotifyTestOptions {
  std::filesystem::path state_root;
  std::optional<std::string> target;
  std::chrono::seconds wait{60};
};
bool sendNotifyTest(const NotifyTestOptions& options, std::ostream& out, std::ostream& errors);

// `ckgit-admin notify ARGUMENTS...`; returns the exit status.
int notifyCommand(const std::vector<std::string>& arguments, std::ostream& out, std::ostream& errors);

}  // namespace ckgit
