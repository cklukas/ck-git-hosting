// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/notify.hpp"

#include <algorithm>
#include <ctime>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <thread>

#include "ckgit/hash.hpp"
#include "ckgit/notify_send.hpp"
#include "ckgit/private_store.hpp"
#include "ckgit/secret_file.hpp"
#include "ckgit/text.hpp"

namespace ckgit {
namespace {

using std::chrono::seconds;

constexpr std::string_view kStateFile = "state.txt";
constexpr std::string_view kMonitorDirectory = "monitor";
constexpr std::size_t kMaximumStateBytes = 16 * 1024 * 1024;
constexpr std::string_view kTestSuffix = ".test";
// Failing for a moment is normal for a network; the owner hears of a target
// that fails for longer through the others.
constexpr std::uint64_t kTroubleSeconds = 15 * 60;

std::uint64_t systemClock() { return static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr))); }

PrivateDirectory monitorDirectory(const std::filesystem::path& state_root) {
  return PrivateDirectory(state_root).ensure("outbox").ensure(kMonitorDirectory);
}

NotifyState loadState(const PrivateDirectory& directory, std::uint64_t now) {
  std::string reason;
  try {
    const auto content = directory.read(kStateFile, kMaximumStateBytes);
    if (content) return parseNotifyState(*content);
  } catch (const std::exception& error) {
    reason = error.what();
    directory.move(kStateFile, directory, "damaged-state.txt");
  }
  if (!reason.empty()) {
    std::cerr << ("ck-outboxd: the record of what was told is damaged and was set aside; the problems that exist are "
                  "told once more: " + reason + "\n") << std::flush;
  }
  NotifyState state;
  // Above everything a lost record could have used, so that what still waits in
  // a queue is recognised as older.
  state.sequence = now * 1000;
  return state;
}

// Queues what the state says is on its way. A crash in the middle repeats it;
// a target that has it already recognises the events and changes nothing.
void queueOutgoing(const std::filesystem::path& state_root, NotifyState& state) {
  for (const NotifyBatch& batch : state.outgoing) {
    const std::string payload = notifyPayload(batch.events);
    for (const std::string& target : batch.targets) {
      enqueueOutbox(state_root, kNotifyQueue, target, payload, {mergeNotifyPayloads, false, 0});
    }
  }
  state.outgoing.clear();
}

std::string withoutTestSuffix(const std::string& key) {
  return key.ends_with(kTestSuffix) ? key.substr(0, key.size() - kTestSuffix.size()) : key;
}

NotifyEvent testEvent(std::uint64_t now) {
  NotifyEvent event;
  event.change = NotifyChange::kTest;
  event.time = now;
  event.sequence = now * 1000;
  event.problem.key = "test";
  event.problem.kind = "test";
  event.problem.error = false;
  event.problem.title = "Test message from ck-git-hosting";
  event.problem.detail = "Messages from this server arrive here.";
  return event;
}

std::string shortTime(std::uint64_t epoch) {
  const auto time = static_cast<std::time_t>(epoch);
  std::tm fields {};
  char text[64];
  if (localtime_r(&time, &fields) == nullptr || std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &fields) == 0) return "?";
  return text;
}

}  // namespace

NotifyMonitor::NotifyMonitor(NotifyMonitorOptions options) : options_(std::move(options)) {
  if (!options_.clock) options_.clock = systemClock;
}

// The CI state that cannot be read must not keep the owner from hearing of
// everything else, least of all of the disk that is the reason for it.
void NotifyMonitor::observeCi(const NotifySettings& settings, const NotifyState& known, std::uint64_t now,
                              NotifyObservation& observation) {
  NotifyObservation found;
  try {
    observeNotifyCi(options_.state_root, options_.repo_root, settings, known, now, found);
    ci_error_.clear();
  } catch (const std::exception& error) {
    if (ci_error_ != error.what()) std::cerr << ("ck-outboxd: the state of the CI cannot be read: " + std::string(error.what()) + "\n") << std::flush;
    ci_error_ = error.what();
    found = {};
    for (const auto& [key, entry] : known.entries) {
      if (!key.starts_with("server:") && entry.over == 0) found.problems.push_back(entry.problem);
    }
    NotifyProblem problem;
    problem.key = "server:ci-state";
    problem.kind = "ci-state";
    problem.title = "The state of the CI cannot be read";
    if (!settings.ignored.contains(problem.kind)) found.problems.push_back(std::move(problem));
  }
  std::move(found.problems.begin(), found.problems.end(), std::back_inserter(observation.problems));
  observation.forgotten.merge(found.forgotten);
}

seconds NotifyMonitor::look() {
  constexpr seconds kUnusable{300};
  std::string content;
  NotifySettings settings;
  try {
    const auto text = readSecretFile(options_.state_root, kNotifyFileName);
    if (!text) return kUnusable;  // switched off while the service runs
    settings = parseNotifySettings(*text);
    content = *text;
    settings_error_.clear();
  } catch (const std::exception& error) {
    // Said once. What is told stays as it is until the file can be used again.
    if (settings_error_ != error.what()) std::cerr << ("ck-outboxd: messages are off: " + std::string(error.what()) + "\n") << std::flush;
    settings_error_ = error.what();
    return kUnusable;
  }

  const PrivateDirectory directory = monitorDirectory(options_.state_root);
  const PrivateLock lock(directory, "lock");
  directory.removeUnfinishedWrites();
  const std::uint64_t now = options_.clock();
  NotifyState state = loadState(directory, now);
  std::string stored = serializeNotifyState(state);
  const auto store = [&] {
    std::string content_now = serializeNotifyState(state);
    if (content_now == stored) return;
    directory.write(kStateFile, content_now);
    stored = std::move(content_now);
  };
  if (!state.outgoing.empty()) {
    queueOutgoing(options_.state_root, state);
    store();
  }

  std::vector<std::string> targets;
  for (const NotifyTarget& target : settings.targets) targets.push_back(target.name);
  for (const auto& [name, target] : state.targets) {
    if (std::find(targets.begin(), targets.end(), name) != targets.end()) continue;
    forgetOutboxKey(options_.state_root, kNotifyQueue, name);
    forgetOutboxKey(options_.state_root, kNotifyQueue, name + std::string(kTestSuffix));
  }
  // The file was corrected, or the service was started again after that: what
  // could not be delivered before is worth another attempt now.
  if (const auto digest = sha256Hex(content); digest != settings_digest_) {
    for (const std::string& target : targets) static_cast<void>(hurryOutbox(options_.state_root, kNotifyQueue, target));
    settings_digest_ = digest;
  }

  NotifyRules rules = options_.rules;
  rules.remind_seconds = std::uint64_t{settings.remind_hours} * 3600;
  const std::uint64_t interval = std::uint64_t{settings.check_minutes} * 60;
  // Every job that ends brings the monitor here; the server itself is looked at
  // in its own rhythm, and earlier only when the last look asked for another.
  if (!report_ || now < reported_ || now - reported_ >= interval || (again_ != 0 && now >= again_)) {
    report_ = options_.doctor();
    reported_ = now;
  }
  NotifyObservation observation;
  observation.problems = notifyProblemsOfDoctor(*report_, settings);
  observeCi(settings, state, now, observation);
  const std::uint64_t again = updateNotifyState(state, observation, targets, rules, now);
  again_ = again == 0 ? 0 : now + again;
  store();
  if (!state.outgoing.empty()) {
    queueOutgoing(options_.state_root, state);
    store();
  }
  const std::uint64_t next = reported_ + interval > now ? reported_ + interval - now : 1;
  return seconds(again == 0 ? next : std::min(again, next));
}

OutboxLane notifyLane(const std::filesystem::path& state_root) {
  OutboxLane lane;
  lane.queue = kNotifyQueue;
  // A target that hangs until its time limit must not hold up the others.
  lane.threads = 4;
  lane.merge = mergeNotifyPayloads;
  lane.handle = [state_root](const OutboxRecord& record, const StopSignal& stop) {
    // Read for every message, so a correction counts at once.
    std::optional<NotifySettings> settings;
    try {
      settings = loadNotifySettings(state_root);
    } catch (const std::exception& error) {
      return OutboxOutcome::retry(error.what());
    }
    const std::string name = withoutTestSuffix(record.key);
    const NotifyTarget* target = nullptr;
    if (settings) {
      for (const NotifyTarget& candidate : settings->targets) if (candidate.name == name) target = &candidate;
    }
    if (target == nullptr) return OutboxOutcome::giveUp("the target is not configured any more");
    NotifySendOptions options;
    options.state_root = state_root;
    options.file_name = record.key;
    options.dashboard_url = settings->dashboard_url;
    const OutboxOutcome outcome = sendNotifyMessage(*target, parseNotifyEvents(record.payload), options, stop);
    if (outcome.end == OutboxEnd::kDone && name != record.key) static_cast<void>(hurryOutbox(state_root, kNotifyQueue, name));
    return outcome;
  };
  return lane;
}

void addNotifyParts(OutboxParts& parts, const NotifyMonitorOptions& options) {
  if (!notifyConfigured(options.state_root)) return;
  parts.lanes.push_back(notifyLane(options.state_root));
  const auto monitor = std::make_shared<NotifyMonitor>(options);
  OutboxJob job;
  job.name = "problem monitor";
  job.run = [monitor](const StopSignal&) { return std::chrono::milliseconds(monitor->look()); };
  job.watch = {options.state_root / "ci" / "working", options.state_root / "secrets"};
  job.settle = std::chrono::seconds(5);
  parts.jobs.push_back(std::move(job));
}

NotifyStatus readNotifyStatus(const std::filesystem::path& state_root) {
  NotifyStatus status;
  status.configured = notifyConfigured(state_root);
  std::vector<NotifyTargetStatus>& targets = status.targets;
  try {
    if (const auto settings = loadNotifySettings(state_root)) {
      for (const NotifyTarget& target : settings->targets) {
        targets.emplace_back().name = target.name;
        targets.back().type = std::string(notifyTargetTypeName(target.type));
      }
    }
  } catch (const std::exception& error) {
    status.error = error.what();
  }
  const OutboxStatus queue = readOutboxStatus(state_root, kNotifyQueue);
  status.service_running = queue.served;
  status.damaged = queue.set_aside + queue.unreadable;
  const auto entryFor = [&](const std::string& key) -> NotifyTargetStatus* {
    if (key.ends_with(kTestSuffix)) return nullptr;  // tests are reported by the command that sends them
    for (auto& target : targets) if (target.name == key) return &target;
    targets.emplace_back().name = key;
    targets.back().configured = false;
    return &targets.back();
  };
  for (const OutboxResult& result : queue.results) {
    if (auto* target = entryFor(result.key)) {
      target->last_success_epoch_seconds = result.last_success_epoch_seconds;
      target->failing_since_epoch_seconds = result.failing_since_epoch_seconds;
      target->failures = result.failures;
      target->last_error = result.last_error;
    }
  }
  for (const auto* records : {&queue.waiting, &queue.active}) {
    for (const OutboxRecord& record : *records) {
      auto* target = entryFor(record.key);
      if (target == nullptr) continue;
      target->next_attempt_epoch_seconds = record.next_attempt_epoch_seconds;
      try { target->waiting += parseNotifyEvents(record.payload).size(); }
      catch (const std::exception&) { ++target->waiting; }
    }
  }
  for (const OutboxRecord& record : queue.given_up) {
    if (auto* target = entryFor(record.key)) ++target->given_up;
  }
  try {
    const auto outbox = PrivateDirectory(state_root).find("outbox");
    const auto directory = outbox ? outbox->find(kMonitorDirectory) : std::nullopt;
    const auto content = directory ? directory->read(kStateFile, kMaximumStateBytes) : std::nullopt;
    if (content) {
      for (auto& [key, entry] : parseNotifyState(*content).entries) {
        if (entry.over == 0 && entry.told != 0) status.problems.push_back(entry);
      }
    }
  } catch (const std::exception&) {
    ++status.damaged;
  }
  return status;
}

std::string renderNotifyStatusText(const NotifyStatus& status, std::uint64_t now) {
  if (!status.configured) return "Messages are off: there is no state/secrets/notify.ini.\n";
  std::string text;
  if (!status.error.empty()) text += "Messages are off: " + status.error + "\n";
  if (!status.service_running) {
    text += "ck-outboxd is not running, so nothing is sent. Start it with: sudo systemctl restart ck-outbox\n";
  }
  for (const NotifyTargetStatus& target : status.targets) {
    text += target.name + (target.configured ? " (" + target.type + ")" : " (not configured any more)") + "\n";
    text += "  last delivered: " +
            (target.last_success_epoch_seconds == 0 ? "never" : shortTime(target.last_success_epoch_seconds)) + "\n";
    if (target.failing_since_epoch_seconds != 0) {
      text += "  failing since " + shortTime(target.failing_since_epoch_seconds) + " (" + std::to_string(target.failures) +
              " attempts): " + target.last_error + "\n";
    }
    if (target.waiting != 0) {
      text += "  waiting: " + std::to_string(target.waiting) + ", next attempt " +
              (target.next_attempt_epoch_seconds <= now ? "now" : "at " + shortTime(target.next_attempt_epoch_seconds)) + "\n";
    }
    if (target.given_up != 0) text += "  given up after the last attempt: " + std::to_string(target.given_up) + "\n";
  }
  if (status.damaged != 0) text += "Records that could not be read: " + std::to_string(status.damaged) + "\n";
  text += status.problems.empty() ? "No open problem.\n" : "Open problems:\n";
  for (const NotifyEntry& entry : status.problems) {
    text += "  " + entry.problem.title + ", since " +
            shortTime(entry.problem.since != 0 ? entry.problem.since : entry.first_seen) + "\n";
  }
  return text;
}

std::string renderNotifyStatusJson(const NotifyStatus& status) {
  const auto boolean = [](bool value) { return std::string(value ? "true" : "false"); };
  std::string json = "{\"schema_version\":1,\"configured\":" + boolean(status.configured) +
                     ",\"service_running\":" + boolean(status.service_running) + ",\"error\":" +
                     (status.error.empty() ? "null" : notifyJsonString(status.error)) + ",\"targets\":[";
  for (std::size_t index = 0; index < status.targets.size(); ++index) {
    const NotifyTargetStatus& target = status.targets[index];
    json += std::string(index == 0 ? "" : ",") + "{\"name\":" + notifyJsonString(target.name) + ",\"type\":" +
            (target.configured ? notifyJsonString(target.type) : "null") + ",\"configured\":" + boolean(target.configured) +
            ",\"last_success_epoch\":" + std::to_string(target.last_success_epoch_seconds) +
            ",\"failing_since_epoch\":" + std::to_string(target.failing_since_epoch_seconds) +
            ",\"failures\":" + std::to_string(target.failures) + ",\"last_error\":" +
            (target.last_error.empty() ? "null" : notifyJsonString(target.last_error)) +
            ",\"waiting\":" + std::to_string(target.waiting) +
            ",\"next_attempt_epoch\":" + std::to_string(target.next_attempt_epoch_seconds) +
            ",\"given_up\":" + std::to_string(target.given_up) + "}";
  }
  json += "],\"problems\":[";
  for (std::size_t index = 0; index < status.problems.size(); ++index) {
    const NotifyEntry& entry = status.problems[index];
    json += std::string(index == 0 ? "" : ",") + "{\"kind\":" + notifyJsonString(entry.problem.kind) + ",\"severity\":" +
            (entry.problem.error ? "\"error\"" : "\"warning\"") + ",\"title\":" + notifyJsonString(entry.problem.title) +
            ",\"since_epoch\":" + std::to_string(entry.problem.since != 0 ? entry.problem.since : entry.first_seen) +
            ",\"told_epoch\":" + std::to_string(entry.told) + "}";
  }
  return json + "],\"damaged_records\":" + std::to_string(status.damaged) + "}\n";
}

std::vector<ServerDoctorCheck> notifyDoctorChecks(const std::filesystem::path& state_root, std::uint64_t now) {
  const auto finding = [](DoctorSeverity severity, std::string message, std::string remediation) {
    ServerDoctorCheck check;
    check.id = "messages";
    check.severity = severity;
    check.message = std::move(message);
    check.remediation = std::move(remediation);
    return std::vector<ServerDoctorCheck>{std::move(check)};
  };
  NotifyStatus status;
  try {
    status = readNotifyStatus(state_root);
  } catch (const std::exception& error) {
    return finding(DoctorSeverity::Error, std::string("The state of the messages cannot be read: ") + error.what(),
                   "Check the owner and the mode of state/secrets and state/outbox.");
  }
  if (!status.configured) return {};
  if (!status.error.empty()) {
    return finding(DoctorSeverity::Error, "Messages are off: " + status.error, "Correct state/secrets/notify.ini; see docs/operations/messages.md.");
  }
  if (!status.service_running) {
    return finding(DoctorSeverity::Error, "Messages are configured, but ck-outboxd is not running, so nobody is told of a problem.",
                   "Run `sudo systemctl restart ck-outbox` and look at `systemctl status ck-outbox`.");
  }
  std::string failing;
  for (const NotifyTargetStatus& target : status.targets) {
    if (!target.configured || target.failing_since_epoch_seconds == 0) continue;
    if (target.given_up == 0 && now < target.failing_since_epoch_seconds + kTroubleSeconds) continue;
    failing += (failing.empty() ? "" : "; ") + target.name + " since " + shortTime(target.failing_since_epoch_seconds) + ": " +
               target.last_error;
  }
  if (!failing.empty()) {
    return finding(DoctorSeverity::Error, "Messages cannot be delivered: " + failing + ".",
                   "Correct the target in state/secrets/notify.ini, then run `ckgit-admin notify test`.");
  }
  return finding(DoctorSeverity::Ok, "Messages go to " + std::to_string(status.targets.size()) + " target(s).", {});
}

bool sendNotifyTest(const NotifyTestOptions& options, std::ostream& out, std::ostream& errors) {
  const auto settings = loadNotifySettings(options.state_root);
  if (!settings) {
    errors << "Messages are off: there is no " << (options.state_root / "secrets" / kNotifyFileName).string()
           << ". See docs/operations/messages.md.\n";
    return false;
  }
  if (!readOutboxStatus(options.state_root, kNotifyQueue).served) {
    errors << "ck-outboxd is not running, so nothing can be sent. Start it with: sudo systemctl restart ck-outbox\n";
    return false;
  }
  struct Pending { std::string name; std::string key; std::string id; };
  std::vector<Pending> pending;
  for (const NotifyTarget& target : settings->targets) {
    if (options.target && *options.target != target.name) continue;
    const std::string key = target.name + std::string(kTestSuffix);
    // One attempt: a test that fails is for the person at the keyboard, not
    // for a retry in the night.
    pending.push_back({target.name, key,
                       enqueueOutbox(options.state_root, kNotifyQueue, key, serializeNotifyEvents({testEvent(systemClock())}),
                                     {{}, true, 1})});
  }
  if (pending.empty()) {
    errors << "There is no target of this name in " << kNotifyFileName << ".\n";
    return false;
  }
  bool all = true;
  const auto deadline = std::chrono::steady_clock::now() + options.wait;
  while (!pending.empty()) {
    const auto results = readOutboxStatus(options.state_root, kNotifyQueue).results;
    std::erase_if(pending, [&](const Pending& test) {
      const auto found = std::find_if(results.begin(), results.end(), [&](const OutboxResult& result) {
        return result.key == test.key && result.last_id == test.id;
      });
      if (found == results.end()) return false;
      if (found->last_end == OutboxEnd::kDone) {
        out << test.name << ": delivered\n";
      } else {
        out << test.name << ": failed: " << found->last_error << "\n";
        all = false;
      }
      return true;
    });
    if (pending.empty()) break;
    if (std::chrono::steady_clock::now() >= deadline) {
      for (const Pending& test : pending) out << test.name << ": no result after " << options.wait.count() << " seconds\n";
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return all;
}

}  // namespace ckgit
