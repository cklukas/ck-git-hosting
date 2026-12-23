// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/private_store.hpp"

namespace ckgit {

// Work that reaches out to other machines: a message to the owner, a push to a
// mirror. Whoever has such work (the receive hook, the problem monitor, an
// administrator's command) only writes it down; ck-outboxd, the one server
// process that may open outgoing connections, does it later.
//
//   <state_root>/outbox/<queue>/waiting/<key>.ini    to be done
//   <state_root>/outbox/<queue>/active/<key>.ini     being done now
//   <state_root>/outbox/<queue>/given-up/<key>.ini   tried to the limit
//   <state_root>/outbox/<queue>/results/<key>.ini    how the last attempts ended
//   <state_root>/outbox/<queue>/set-aside/           records that cannot be read
//
// A record has a key, which says what it is about: the target of a message,
// the project to mirror. There is at most one waiting and one active record
// per key, so a queue never holds more records than there are keys, work for
// one key is never done twice at once, and new work for a key that still waits
// joins the waiting record (see OutboxMerge).
//
// A record moves from one directory to the next with a rename, after its new
// content is on the disk. Whenever the process or the machine stops, the
// record is in at least one of them, so work is never lost. It can be done a
// second time when the machine stops between the work and the note that it is
// done: a handler must tolerate that, and nothing here can avoid it.
//
// What is due is done in the order in which it became due, whether it is new,
// tried again or the next part of something large that queues itself again. So
// no key can keep the others waiting for longer than one attempt of each.

inline constexpr std::size_t kMaximumOutboxPayloadBytes = 64 * 1024;
inline constexpr std::size_t kMaximumOutboxKeys = 4096;      // per queue
inline constexpr std::size_t kMaximumOutboxSetAside = 100;   // the oldest go first
inline constexpr std::size_t kMaximumOutboxReasonBytes = 300;
inline constexpr std::uint64_t kOutboxSetAsideSeconds = 7 * 86400;
inline constexpr std::uint64_t kOutboxGivenUpSeconds = 30 * 86400;

// 1 to 128 letters, digits, '.', '_', '-', '+' or '@', not starting with a dot.
bool isValidOutboxKey(std::string_view key);
// 1 to 32 lowercase letters, digits or '-'.
bool isValidOutboxQueueName(std::string_view queue);

// Joins the payload that waits with the newer one; the result must fit the
// limit. After a crash the same payload may be joined twice, so joining a
// payload with one that already contains it must change nothing. Without a
// function the newer payload replaces the older.
using OutboxMerge = std::function<std::string(const std::string& older, const std::string& newer)>;

struct OutboxEnqueueOptions {
  OutboxMerge merge;
  // Due now even when an earlier failure of this key made it wait, or when the
  // attempt under way fails: for work somebody asks for by hand.
  bool now = false;
  // How often to try; 0 for the limit of the lane. Work that joins a record
  // keeps the limit of that one.
  unsigned attempt_limit = 0;
};

// Queues work and returns the id of the record that holds it. Throws when the
// queue is full or cannot be written. The receive hook, the administrator's
// commands and the service itself may do this at the same time.
std::string enqueueOutbox(const std::filesystem::path& state_root, std::string_view queue, std::string_view key,
                          std::string_view payload, const OutboxEnqueueOptions& options = {});

// Asks for an attempt now for whatever there is to do for a key: something it
// failed for was put right. Waiting work becomes due. An attempt under way may
// still fail for the old reason; it is then followed by one more at once, even
// if it was the last. False when there is no work for the key.
bool hurryOutbox(const std::filesystem::path& state_root, std::string_view queue, std::string_view key);

// Forgets everything about a key: for a project that was removed, or a target
// that is no longer configured. Work that is being done is not interrupted.
void forgetOutboxKey(const std::filesystem::path& state_root, std::string_view queue, std::string_view key);

struct OutboxRecord {
  std::string id;
  std::string key;
  std::string payload;
  std::uint64_t created_epoch_seconds = 0;
  std::uint64_t next_attempt_epoch_seconds = 0;  // 0: at once; given up: when that was
  unsigned attempts = 0;                         // started so far
  // How many of these were made before the newest part of the payload joined.
  // They count for the pauses, because the other side has been failing for that
  // long, but not for the limit: every piece of work gets all its attempts.
  unsigned attempts_before = 0;
  unsigned attempt_limit = 0;
  // Somebody asked for an attempt now: a failure of the one under way does not
  // make this work wait.
  bool at_once = false;
  std::string last_error;
};

enum class OutboxEnd { kDone, kRetry, kGivenUp, kInterrupted };
std::string_view outboxEndName(OutboxEnd end);

// How the attempts for a key went, kept after its record is gone.
struct OutboxResult {
  std::string key;
  std::string last_id;
  OutboxEnd last_end = OutboxEnd::kDone;
  std::uint64_t last_end_epoch_seconds = 0;
  std::uint64_t last_success_epoch_seconds = 0;   // 0: never
  std::uint64_t failing_since_epoch_seconds = 0;  // 0: the last attempt succeeded
  unsigned failures = 0;                          // since then
  std::string last_error;
};

struct OutboxStatus {
  std::vector<OutboxRecord> waiting;
  std::vector<OutboxRecord> active;
  std::vector<OutboxRecord> given_up;
  std::vector<OutboxResult> results;
  std::size_t set_aside = 0;   // damaged records, kept for a week
  std::size_t unreadable = 0;  // damaged records the service has not seen yet
  bool served = false;         // a running service works on this queue
};

// Reads a queue without changing anything. A queue nobody used is empty.
OutboxStatus readOutboxStatus(const std::filesystem::path& state_root, std::string_view queue);

// Asks the threads of a service to stop, from a signal handler too.
class StopSignal {
 public:
  StopSignal();
  ~StopSignal();
  StopSignal(const StopSignal&) = delete;
  StopSignal& operator=(const StopSignal&) = delete;
  void request() noexcept;
  bool requested() const noexcept { return requested_.load(); }
  // Readable from the moment the stop was requested.
  int descriptor() const noexcept { return pipe_[0]; }

 private:
  std::atomic<bool> requested_{false};
  int pipe_[2] = {-1, -1};
};

struct OutboxOutcome {
  OutboxEnd end = OutboxEnd::kDone;
  // One short line for the journal, `status` and the doctor. It is shown to
  // people: a handler never puts an address, a token or a password in it.
  std::string reason;
  // The earliest time to try again, when the other side asked for one.
  std::optional<std::chrono::seconds> retry_after;

  static OutboxOutcome done() { return {}; }
  static OutboxOutcome retry(std::string reason, std::optional<std::chrono::seconds> after = std::nullopt) {
    return {OutboxEnd::kRetry, std::move(reason), after};
  }
  static OutboxOutcome giveUp(std::string reason) { return {OutboxEnd::kGivenUp, std::move(reason), std::nullopt}; }
  // The service has to stop: the attempt does not count, and the work is due
  // again as soon as the service runs.
  static OutboxOutcome interrupted() { return {OutboxEnd::kInterrupted, "the service was stopped", std::nullopt}; }
};

struct OutboxRetryPolicy {
  std::chrono::seconds first_delay{30};
  std::chrono::seconds maximum_delay{3600};
  unsigned attempts = 80;  // with the delays above: about three days
};
// The wait after the given number of failed attempts: doubled each time.
std::chrono::seconds outboxRetryDelay(const OutboxRetryPolicy& policy, unsigned attempts);

// One kind of work. Each lane has threads of its own, so work that takes hours
// in one lane never delays another.
struct OutboxLane {
  std::string queue;
  std::size_t threads = 1;
  OutboxRetryPolicy retry;
  OutboxMerge merge;
  // Does the work, in one of the lane's threads. `attempts` in the record
  // counts this attempt. A handler that can take longer than a moment checks
  // `stop` (runProcess: should_continue) and then returns interrupted().
  // An exception counts as a failed attempt, with its text as the reason.
  std::function<OutboxOutcome(const OutboxRecord& record, const StopSignal& stop)> handle;
};

// Takes work from one queue. Only one worker, in one process, serves a queue
// at a time; a second one throws when it is made.
class OutboxWorker {
 public:
  using Clock = std::function<std::uint64_t()>;  // seconds since 1970
  // Puts back what an earlier process had begun and not finished.
  OutboxWorker(const std::filesystem::path& state_root, OutboxLane lane, Clock clock = {});

  const OutboxLane& lane() const { return lane_; }
  // Does one due piece of work. False when none is due; `next`, when given,
  // is then the time until one will be (std::nullopt: nothing waits).
  bool step(const StopSignal& stop, std::optional<std::chrono::seconds>* next = nullptr);
  // Works until the stop: what each thread of the lane runs.
  void run(const StopSignal& stop);

 private:
  std::optional<OutboxRecord> claim(std::uint64_t now, std::optional<std::chrono::seconds>* next);
  void finish(const OutboxRecord& record, const OutboxOutcome& outcome, std::uint64_t now);
  bool putBack(OutboxRecord record, const std::string& reason, std::uint64_t due);
  void giveUp(OutboxRecord record, const std::string& reason);
  void noteResult(const OutboxRecord& record, OutboxEnd end, const std::string& reason, std::uint64_t now);
  void recover();
  void sweep(std::uint64_t now);

  OutboxLane lane_;
  Clock clock_;
  PrivateDirectory queue_, waiting_, active_, given_up_, results_, set_aside_;
  std::optional<PrivateLock> owner_;  // held as long as this worker exists
  std::atomic<std::uint64_t> last_sweep_{0};
};

// Something the service does from time to time in a thread of its own.
struct OutboxJob {
  std::string name;
  // Returns how long to wait until the next call.
  std::function<std::chrono::milliseconds(const StopSignal& stop)> run;
  // A change in one of these directories ends the wait early. `settle` is how
  // long to let further changes arrive first.
  std::vector<std::filesystem::path> watch;
  std::chrono::milliseconds settle{0};
};

// Everything ck-outboxd does; each feature adds its lane and jobs when it is
// configured.
struct OutboxParts {
  std::vector<OutboxLane> lanes;
  std::vector<OutboxJob> jobs;
  bool empty() const { return lanes.empty() && jobs.empty(); }
};

// Runs all parts until the stop. With `once`, runs every job one time and then
// all the work that is due, in the calling thread. A failure in one part is
// reported on stderr and tried again; it never stops another part.
void runOutbox(const std::filesystem::path& state_root, OutboxParts parts, const StopSignal& stop, bool once);

}  // namespace ckgit
