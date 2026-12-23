// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/outbox.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iostream>
#include <set>
#include <stdexcept>
#include <thread>
#include <unistd.h>
#include <utility>

#include "ckgit/ci_store.hpp"
#include "ckgit/dir_watch.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/text.hpp"

namespace ckgit {
namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr std::string_view kSuffix = ".ini";
constexpr std::string_view kLockName = "lock";
constexpr std::string_view kWorkerLockName = "worker.lock";
constexpr std::size_t kMaximumHeaderBytes = 4096;
constexpr std::uint64_t kSweepSeconds = 3600;
constexpr std::uint64_t kResultSeconds = 90 * 86400;
// The longest sleep of an idle thread. Everything normally ends it earlier: a
// new record, the time of the next attempt, a stop.
constexpr seconds kIdleWait{300};
constexpr seconds kUnwatchedWait{5};
constexpr seconds kStoreTroubleWait{10};

std::uint64_t systemClock() {
  return static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
}

// One write per line, so lines of several threads do not mix.
void report(std::ostream& out, const std::string& line) { out << ("ck-outboxd: " + line + "\n") << std::flush; }

// Reasons reach the journal, a terminal and the dashboard: one line of
// printable, valid text.
std::string singleLine(std::string_view text, std::size_t maximum) {
  std::string line;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    line.push_back(byte < 0x20 || byte == 0x7f ? ' ' : c);
  }
  while (!line.empty() && line.back() == ' ') line.pop_back();
  if (line.size() > maximum) {
    line.resize(maximum);
    while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80) line.pop_back();
    if (!line.empty() && (static_cast<unsigned char>(line.back()) & 0x80) != 0) line.pop_back();
  }
  return isValidUtf8(line) ? line : std::string("(unreadable text)");
}

std::uint64_t parseNumber(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
    throw std::runtime_error("a number is malformed");
  }
  return value;
}

// Fields in a fixed order: "name=value\n" each.
class FieldReader {
 public:
  explicit FieldReader(std::string_view text) : text_(text) {}
  std::string_view field(std::string_view name) {
    const auto newline = text_.find('\n');
    if (newline == std::string_view::npos || newline > kMaximumHeaderBytes) throw std::runtime_error("it is cut short");
    const auto line = text_.substr(0, newline);
    if (line.size() <= name.size() || !line.starts_with(name) || line[name.size()] != '=') {
      throw std::runtime_error("the field " + std::string(name) + " is missing");
    }
    text_.remove_prefix(newline + 1);
    return line.substr(name.size() + 1);
  }
  std::uint64_t number(std::string_view name) { return parseNumber(field(name)); }
  std::string text(std::string_view name) {
    const auto decoded = hexDecode(field(name), kMaximumOutboxReasonBytes);
    if (!decoded) throw std::runtime_error("the field " + std::string(name) + " is malformed");
    return *decoded;
  }
  std::string_view rest() const { return text_; }

 private:
  std::string_view text_;
};

std::string serializeRecord(const OutboxRecord& record) {
  return "schema_version=1\nid=" + record.id + "\nkey=" + record.key +
         "\ncreated_epoch=" + std::to_string(record.created_epoch_seconds) +
         "\nnext_attempt_epoch=" + std::to_string(record.next_attempt_epoch_seconds) +
         "\nattempts=" + std::to_string(record.attempts) + "\nattempts_before=" + std::to_string(record.attempts_before) +
         "\nattempt_limit=" + std::to_string(record.attempt_limit) + "\nat_once=" + (record.at_once ? "1" : "0") +
         "\nlast_error_hex=" + hexEncode(record.last_error) + "\npayload_sha256=" + sha256Hex(record.payload) + "\n" +
         record.payload;
}

OutboxRecord parseRecord(std::string_view content, std::string_view key) {
  FieldReader fields(content);
  OutboxRecord record;
  if (fields.field("schema_version") != "1") throw std::runtime_error("its version is unknown");
  record.id = std::string(fields.field("id"));
  if (!isValidCiId(record.id)) throw std::runtime_error("its id is malformed");
  record.key = std::string(fields.field("key"));
  if (record.key != key) throw std::runtime_error("its key does not match its name");
  record.created_epoch_seconds = fields.number("created_epoch");
  record.next_attempt_epoch_seconds = fields.number("next_attempt_epoch");
  const std::uint64_t attempts = fields.number("attempts");
  const std::uint64_t before = fields.number("attempts_before");
  const std::uint64_t limit = fields.number("attempt_limit");
  if (attempts > 1000000 || before > attempts || limit > 1000000) {
    throw std::runtime_error("its number of attempts is out of range");
  }
  record.attempts = static_cast<unsigned>(attempts);
  record.attempts_before = static_cast<unsigned>(before);
  record.attempt_limit = static_cast<unsigned>(limit);
  const std::uint64_t at_once = fields.number("at_once");
  if (at_once > 1) throw std::runtime_error("the field at_once is malformed");
  record.at_once = at_once == 1;
  record.last_error = fields.text("last_error_hex");
  const std::string digest(fields.field("payload_sha256"));
  record.payload = std::string(fields.rest());
  if (record.payload.size() > kMaximumOutboxPayloadBytes || sha256Hex(record.payload) != digest) {
    throw std::runtime_error("its content does not match its checksum");
  }
  return record;
}

std::string serializeResult(const OutboxResult& result) {
  return "schema_version=1\nlast_id=" + result.last_id + "\nlast_end=" + std::string(outboxEndName(result.last_end)) +
         "\nlast_end_epoch=" + std::to_string(result.last_end_epoch_seconds) +
         "\nlast_success_epoch=" + std::to_string(result.last_success_epoch_seconds) +
         "\nfailing_since_epoch=" + std::to_string(result.failing_since_epoch_seconds) +
         "\nfailures=" + std::to_string(result.failures) + "\nlast_error_hex=" + hexEncode(result.last_error) + "\n";
}

OutboxResult parseResult(std::string_view content, std::string_view key) {
  FieldReader fields(content);
  OutboxResult result;
  result.key = std::string(key);
  if (fields.field("schema_version") != "1") throw std::runtime_error("its version is unknown");
  result.last_id = std::string(fields.field("last_id"));
  const auto end = fields.field("last_end");
  if (end == "done") result.last_end = OutboxEnd::kDone;
  else if (end == "retry") result.last_end = OutboxEnd::kRetry;
  else if (end == "given-up") result.last_end = OutboxEnd::kGivenUp;
  else throw std::runtime_error("the field last_end is malformed");
  result.last_end_epoch_seconds = fields.number("last_end_epoch");
  result.last_success_epoch_seconds = fields.number("last_success_epoch");
  result.failing_since_epoch_seconds = fields.number("failing_since_epoch");
  result.failures = static_cast<unsigned>(std::min<std::uint64_t>(fields.number("failures"), 1000000));
  result.last_error = fields.text("last_error_hex");
  return result;
}

constexpr std::size_t kMaximumRecordBytes = kMaximumOutboxPayloadBytes + kMaximumHeaderBytes;

std::optional<std::string> keyOfFile(std::string_view name) {
  if (!name.ends_with(kSuffix)) return std::nullopt;
  const auto key = name.substr(0, name.size() - kSuffix.size());
  return isValidOutboxKey(key) ? std::optional<std::string>(key) : std::nullopt;
}

std::string fileOfKey(std::string_view key) { return std::string(key) + std::string(kSuffix); }

// A record that cannot be read never blocks the others: it is moved away under
// a name that starts with the time, said once, and removed after a week.
void setAside(const PrivateDirectory& from, const std::string& name, const PrivateDirectory& to,
              const std::string& reason) {
  static std::atomic<unsigned> sequence{0};
  std::string number = std::to_string(++sequence);
  number.insert(0, 6 - std::min<std::size_t>(6, number.size()), '0');
  const std::string kept = std::to_string(systemClock()) + "-" + std::to_string(::getpid()) + "-" + number + "-" +
                           name.substr(0, 150);
  from.move(name, to, kept);
  report(std::cerr, "set aside the damaged record " + (from.path() / singleLine(name, 150)).string() + ": " + reason);
  const auto names = to.names();
  // The names start with a time of ten digits, so the oldest come first.
  std::size_t surplus = names.size() - std::min(names.size(), kMaximumOutboxSetAside);
  for (const std::string& old : names) {
    if (surplus == 0) break;
    try {
      static_cast<void>(to.remove(old));
      --surplus;
    } catch (const std::exception&) {
      // A directory somebody made there, not a record: the next one goes.
    }
  }
}

std::optional<OutboxRecord> loadRecord(const PrivateDirectory& directory, std::string_view key,
                                       const PrivateDirectory& set_aside) {
  const std::string name = fileOfKey(key);
  std::string reason;
  try {
    const auto content = directory.read(name, kMaximumRecordBytes);
    if (!content) return std::nullopt;
    return parseRecord(*content, key);
  } catch (const std::exception& error) {
    reason = error.what();
  }
  setAside(directory, name, set_aside, reason);
  return std::nullopt;
}

// Like loadRecord, but a damaged record stays where it is, for the service to
// report it: moving that of an attempt under way out of `active` would let the
// same key be worked on twice.
std::optional<OutboxRecord> peekRecord(const PrivateDirectory& directory, std::string_view key) {
  try {
    if (const auto content = directory.read(fileOfKey(key), kMaximumRecordBytes)) return parseRecord(*content, key);
  } catch (const std::exception&) {
    // For the caller there is none.
  }
  return std::nullopt;
}

// Adds newer work to a record. Its attempts are counted from here; work that
// the record holds already is not new.
void join(OutboxRecord& record, const OutboxMerge& merge, const std::string& newer) {
  std::string payload = merge ? merge(record.payload, newer) : newer;
  if (payload.size() > kMaximumOutboxPayloadBytes) throw std::runtime_error("the joined work is too large to queue");
  if (payload == record.payload) return;
  record.payload = std::move(payload);
  record.attempts_before = record.attempts;
}

PrivateDirectory openQueue(const std::filesystem::path& state_root, std::string_view queue) {
  if (!isValidOutboxQueueName(queue)) throw std::invalid_argument("invalid outbox queue name");
  return PrivateDirectory(state_root).ensure("outbox").ensure(queue);
}

std::uint64_t setAsideTime(std::string_view name) {
  std::uint64_t time = 0;
  std::from_chars(name.data(), name.data() + name.size(), time);
  return time;
}

}  // namespace

bool isValidOutboxKey(std::string_view key) {
  return !key.empty() && key.size() <= 128 && key.front() != '.' &&
         std::all_of(key.begin(), key.end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                  c == '-' || c == '+' || c == '@';
         });
}

bool isValidOutboxQueueName(std::string_view queue) {
  return !queue.empty() && queue.size() <= 32 && std::all_of(queue.begin(), queue.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
  });
}

std::string_view outboxEndName(OutboxEnd end) {
  switch (end) {
    case OutboxEnd::kDone: return "done";
    case OutboxEnd::kRetry: return "retry";
    case OutboxEnd::kGivenUp: return "given-up";
    case OutboxEnd::kInterrupted: return "interrupted";
  }
  return "retry";
}

std::string enqueueOutbox(const std::filesystem::path& state_root, std::string_view queue, std::string_view key,
                          std::string_view payload, const OutboxEnqueueOptions& options) {
  if (!isValidOutboxKey(key)) throw std::invalid_argument("invalid outbox key");
  if (payload.size() > kMaximumOutboxPayloadBytes) throw std::invalid_argument("the work is too large to queue");
  const PrivateDirectory directory = openQueue(state_root, queue);
  const PrivateLock lock(directory, kLockName);
  const PrivateDirectory waiting = directory.ensure("waiting");
  const PrivateDirectory set_aside = directory.ensure("set-aside");
  auto record = loadRecord(waiting, key, set_aside);
  if (record) {
    join(*record, options.merge, std::string(payload));
  } else {
    if (waiting.names().size() >= kMaximumOutboxKeys) {
      throw std::runtime_error("the outbox queue " + std::string(queue) + " is full");
    }
    record.emplace();
    record->id = generateCiId();
    record->key = std::string(key);
    record->payload = std::string(payload);
    record->created_epoch_seconds = systemClock();
    record->attempt_limit = options.attempt_limit;
  }
  if (options.now) {
    record->next_attempt_epoch_seconds = 0;
    record->at_once = true;
  }
  waiting.write(fileOfKey(key), serializeRecord(*record));
  return record->id;
}

bool hurryOutbox(const std::filesystem::path& state_root, std::string_view queue, std::string_view key) {
  if (!isValidOutboxKey(key)) throw std::invalid_argument("invalid outbox key");
  const PrivateDirectory directory = openQueue(state_root, queue);
  const PrivateLock lock(directory, kLockName);
  bool found = false;
  for (const char* const state : {"waiting", "active"}) {
    const PrivateDirectory records = directory.ensure(state);
    auto record = peekRecord(records, key);
    if (!record) continue;
    found = true;
    if (record->at_once && record->next_attempt_epoch_seconds == 0) continue;
    record->next_attempt_epoch_seconds = 0;
    record->at_once = true;
    records.write(fileOfKey(key), serializeRecord(*record));
  }
  return found;
}

void forgetOutboxKey(const std::filesystem::path& state_root, std::string_view queue, std::string_view key) {
  if (!isValidOutboxKey(key)) throw std::invalid_argument("invalid outbox key");
  const PrivateDirectory directory = openQueue(state_root, queue);
  const PrivateLock lock(directory, kLockName);
  for (const char* name : {"waiting", "given-up", "results"}) {
    if (const auto records = directory.find(name)) static_cast<void>(records->remove(fileOfKey(key)));
  }
}

OutboxStatus readOutboxStatus(const std::filesystem::path& state_root, std::string_view queue) {
  if (!isValidOutboxQueueName(queue)) throw std::invalid_argument("invalid outbox queue name");
  OutboxStatus status;
  const auto outbox = PrivateDirectory(state_root).find("outbox");
  if (!outbox) return status;
  const auto directory = outbox->find(queue);
  if (!directory) return status;
  const auto entries = directory->names();
  if (std::find(entries.begin(), entries.end(), kLockName) == entries.end()) return status;
  const PrivateLock lock(*directory, kLockName, PrivateLock::Mode::kShared);
  const auto load = [&](std::string_view name, const auto& add) {
    const auto records = directory->find(name);
    if (!records) return;
    for (const std::string& file : records->names()) {
      try {
        const auto key = keyOfFile(file);
        const auto content = key ? records->read(file, kMaximumRecordBytes) : std::nullopt;
        if (!content) throw std::runtime_error("not a record");
        add(*content, *key);
      } catch (const std::exception&) {
        ++status.unreadable;
      }
    }
  };
  load("waiting", [&](const auto& content, const auto& key) { status.waiting.push_back(parseRecord(content, key)); });
  load("active", [&](const auto& content, const auto& key) { status.active.push_back(parseRecord(content, key)); });
  load("given-up", [&](const auto& content, const auto& key) { status.given_up.push_back(parseRecord(content, key)); });
  load("results", [&](const auto& content, const auto& key) { status.results.push_back(parseResult(content, key)); });
  if (const auto set_aside = directory->find("set-aside")) status.set_aside = set_aside->names().size();
  // The worker takes this lock while it holds the queue's, so that looking here
  // never makes a service believe that another one is running.
  status.served = std::find(entries.begin(), entries.end(), kWorkerLockName) != entries.end() &&
                  !PrivateLock::tryShared(*directory, kWorkerLockName).has_value();
  return status;
}

StopSignal::StopSignal() {
  if (::pipe(pipe_) != 0) throw std::runtime_error(std::string("could not create the stop signal: ") + std::strerror(errno));
  for (const int descriptor : pipe_) {
    ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
    ::fcntl(descriptor, F_SETFL, O_NONBLOCK);
  }
}

StopSignal::~StopSignal() {
  for (const int descriptor : pipe_) ::close(descriptor);
}

void StopSignal::request() noexcept {
  requested_.store(true);
  // Never read, so it stays readable for every thread that waits on it.
  const int saved = errno;
  const ssize_t ignored = ::write(pipe_[1], "s", 1);
  static_cast<void>(ignored);
  errno = saved;
}

seconds outboxRetryDelay(const OutboxRetryPolicy& policy, unsigned attempts) {
  seconds delay = policy.first_delay;
  for (unsigned count = 1; count < attempts && delay < policy.maximum_delay; ++count) delay *= 2;
  return std::min(delay, policy.maximum_delay);
}

OutboxWorker::OutboxWorker(const std::filesystem::path& state_root, OutboxLane lane, Clock clock)
    : lane_(std::move(lane)),
      clock_(clock ? std::move(clock) : Clock(systemClock)),
      queue_(openQueue(state_root, lane_.queue)),
      waiting_(queue_.ensure("waiting")),
      active_(queue_.ensure("active")),
      given_up_(queue_.ensure("given-up")),
      results_(queue_.ensure("results")),
      set_aside_(queue_.ensure("set-aside")) {
  {
    const PrivateLock lock(queue_, kLockName);
    if (auto owner = PrivateLock::tryExclusive(queue_, kWorkerLockName)) owner_.emplace(std::move(*owner));
  }
  if (!owner_) {
    throw std::runtime_error("another ck-outboxd already works on the queue " + lane_.queue + " in " +
                             queue_.path().string());
  }
  recover();
}

void OutboxWorker::recover() {
  const PrivateLock lock(queue_, kLockName);
  for (const PrivateDirectory* directory : {&waiting_, &active_, &given_up_, &results_}) directory->removeUnfinishedWrites();
  const std::uint64_t now = clock_();
  for (const std::string& name : active_.names()) {
    const auto key = keyOfFile(name);
    if (!key) {
      setAside(active_, name, set_aside_, "it is not a record");
      continue;
    }
    auto record = loadRecord(active_, *key, set_aside_);
    if (!record) continue;
    // Counted like a failure: work that ends the service each time must not be
    // tried for ever.
    const std::string reason = "the service stopped before it was finished";
    static_cast<void>(putBack(std::move(*record), reason, now));
  }
  sweep(now);
}

void OutboxWorker::giveUp(OutboxRecord record, const std::string& reason) {
  const std::string file = fileOfKey(record.key);
  record.last_error = reason;
  record.next_attempt_epoch_seconds = clock_();
  given_up_.write(file, serializeRecord(record));
  static_cast<void>(active_.remove(file));
  noteResult(record, OutboxEnd::kGivenUp, reason, clock_());
}

// Gives an active record back to `waiting`, or gives it up at its limit: false.
bool OutboxWorker::putBack(OutboxRecord record, const std::string& reason, std::uint64_t due) {
  const std::string file = fileOfKey(record.key);
  // What was asked for while the attempt was under way is only on the disk.
  const auto active = peekRecord(active_, record.key);
  const bool asked = active && active->at_once;
  const unsigned limit = record.attempt_limit != 0 ? record.attempt_limit : lane_.retry.attempts;
  if (!asked && record.attempts - record.attempts_before >= limit) {
    giveUp(std::move(record), reason);
    return false;
  }
  record.last_error = reason;
  record.next_attempt_epoch_seconds = asked ? 0 : due;
  record.at_once = asked;
  if (const auto newer = loadRecord(waiting_, record.key, set_aside_)) {
    try {
      join(record, lane_.merge, newer->payload);
    } catch (const std::exception& error) {
      // Only the newer work can still be done; the older must not block it.
      giveUp(std::move(record), std::string(error.what()));
      return false;
    }
    if (newer->at_once) {
      record.next_attempt_epoch_seconds = 0;
      record.at_once = true;
    }
  }
  // The waiting record holds both before the active one goes. A crash between
  // the two joins them once more at the next start, which changes nothing.
  waiting_.write(file, serializeRecord(record));
  static_cast<void>(active_.remove(file));
  return true;
}

void OutboxWorker::noteResult(const OutboxRecord& record, OutboxEnd end, const std::string& reason,
                              std::uint64_t now) {
  const std::string file = fileOfKey(record.key);
  OutboxResult result;
  result.key = record.key;
  try {
    if (const auto content = results_.read(file, kMaximumHeaderBytes)) result = parseResult(*content, record.key);
  } catch (const std::exception&) {
    // Only a history: it starts again with this attempt.
  }
  result.last_id = record.id;
  result.last_end = end;
  result.last_end_epoch_seconds = now;
  if (end == OutboxEnd::kDone) {
    result.last_success_epoch_seconds = now;
    result.failing_since_epoch_seconds = 0;
    result.failures = 0;
    result.last_error.clear();
  } else {
    if (result.failing_since_epoch_seconds == 0) result.failing_since_epoch_seconds = std::max<std::uint64_t>(now, 1);
    ++result.failures;
    result.last_error = reason;
  }
  // Never a reason to repeat what the caller did with the record itself: that
  // is finished, and the key may already have new work.
  try {
    results_.write(file, serializeResult(result));
  } catch (const std::exception& error) {
    report(std::cerr, lane_.queue + " " + record.key + ": could not note the result: " + singleLine(error.what(), 500));
  }
}

std::optional<OutboxRecord> OutboxWorker::claim(std::uint64_t now, std::optional<seconds>* next) {
  if (next != nullptr) next->reset();
  const PrivateLock lock(queue_, kLockName);
  if (now >= last_sweep_ + kSweepSeconds || now < last_sweep_) sweep(now);
  const auto busy_names = active_.names();
  const std::set<std::string> busy(busy_names.begin(), busy_names.end());
  std::optional<OutboxRecord> chosen;
  // Since when a record has been due: at_once and new work have no time of
  // their own, and must not pass others because of that.
  const auto since = [](const OutboxRecord& record) {
    return std::max(record.next_attempt_epoch_seconds, record.created_epoch_seconds);
  };
  for (const std::string& name : waiting_.names()) {
    const auto key = keyOfFile(name);
    if (!key) {
      setAside(waiting_, name, set_aside_, "it is not a record");
      continue;
    }
    if (busy.contains(name)) continue;
    auto record = loadRecord(waiting_, *key, set_aside_);
    if (!record) continue;
    // A time further away than any delay was written before the clock was set
    // back; waiting for it could take years.
    const auto longest = static_cast<std::uint64_t>(lane_.retry.maximum_delay.count());
    const std::uint64_t due = record->next_attempt_epoch_seconds > now + longest ? 0 : record->next_attempt_epoch_seconds;
    if (due > now) {
      const seconds wait(due - now);
      if (next != nullptr && (!next->has_value() || wait < **next)) *next = wait;
      continue;
    }
    record->next_attempt_epoch_seconds = due;
    if (!chosen || since(*record) < since(*chosen)) chosen = std::move(record);
  }
  if (!chosen) return std::nullopt;
  // The attempt is counted before it starts, so one that ends this process is
  // counted too.
  ++chosen->attempts;
  chosen->at_once = false;  // this is the attempt that was asked for
  const std::string file = fileOfKey(chosen->key);
  waiting_.write(file, serializeRecord(*chosen));
  waiting_.move(file, active_, file);
  return chosen;
}

void OutboxWorker::finish(const OutboxRecord& claimed, const OutboxOutcome& outcome, std::uint64_t now) {
  const PrivateLock lock(queue_, kLockName);
  OutboxRecord record = claimed;
  switch (outcome.end) {
    case OutboxEnd::kDone:
      // First of all: from here on the work is not done again.
      static_cast<void>(active_.remove(fileOfKey(record.key)));
      noteResult(record, OutboxEnd::kDone, {}, now);
      return;
    case OutboxEnd::kGivenUp:
      giveUp(std::move(record), outcome.reason);
      return;
    case OutboxEnd::kInterrupted:
      if (record.attempts > 0) --record.attempts;
      static_cast<void>(putBack(std::move(record), claimed.last_error, 0));
      return;
    case OutboxEnd::kRetry: {
      seconds delay = outboxRetryDelay(lane_.retry, record.attempts);
      if (outcome.retry_after) delay = std::max(delay, std::min(*outcome.retry_after, lane_.retry.maximum_delay));
      if (putBack(std::move(record), outcome.reason, now + static_cast<std::uint64_t>(delay.count()))) {
        noteResult(claimed, OutboxEnd::kRetry, outcome.reason, now);
      }
      return;
    }
  }
}

bool OutboxWorker::step(const StopSignal& stop, std::optional<seconds>* next) {
  const auto record = claim(clock_(), next);
  if (!record) return false;
  OutboxOutcome outcome;
  try {
    outcome = lane_.handle(*record, stop);
  } catch (const std::exception& error) {
    outcome = OutboxOutcome::retry(error.what());
  }
  outcome.reason = singleLine(outcome.reason, kMaximumOutboxReasonBytes);
  const std::string about = lane_.queue + " " + record->key + ": ";
  if (outcome.end == OutboxEnd::kDone) report(std::cout, about + "done");
  else if (outcome.end != OutboxEnd::kInterrupted) {
    report(std::cerr, about + "attempt " + std::to_string(record->attempts) + " failed: " + outcome.reason);
  }
  for (;;) {
    try {
      finish(*record, outcome, clock_());
      return true;
    } catch (const std::exception& error) {
      // The disk is full or broken. The record stays active, so nobody else
      // takes it, and what came of it is noted as soon as that is possible.
      report(std::cerr, about + "could not finish the record: " + singleLine(error.what(), 500));
    }
    if (stop.requested()) return true;
    DirectoryWatch().wait(kStoreTroubleWait, stop.descriptor());
  }
}

void OutboxWorker::sweep(std::uint64_t now) {
  last_sweep_ = now;
  // With a clock that was set back everything looks new, never old.
  const auto older = [now](std::uint64_t time, std::uint64_t age) { return now > age && time < now - age; };
  for (const std::string& name : set_aside_.names()) {
    if (!older(setAsideTime(name), kOutboxSetAsideSeconds)) continue;
    try { static_cast<void>(set_aside_.remove(name)); } catch (const std::exception&) { /* a directory, not a record */ }
  }
  for (const std::string& name : given_up_.names()) {
    const auto key = keyOfFile(name);
    const auto record = key ? loadRecord(given_up_, *key, set_aside_) : std::nullopt;
    if (record && older(record->next_attempt_epoch_seconds, kOutboxGivenUpSeconds)) {
      static_cast<void>(given_up_.remove(name));
    }
  }
  const auto in_use = [&](const std::string& name) {
    return waiting_.read(name, kMaximumRecordBytes).has_value() || active_.read(name, kMaximumRecordBytes).has_value();
  };
  for (const std::string& name : results_.names()) {
    bool remove = false;
    try {
      const auto key = keyOfFile(name);
      const auto content = key ? results_.read(name, kMaximumHeaderBytes) : std::nullopt;
      remove = !content || (older(parseResult(*content, *key).last_end_epoch_seconds, kResultSeconds) && !in_use(name));
    } catch (const std::exception&) {
      remove = true;  // only a history
    }
    if (remove) {
      try { static_cast<void>(results_.remove(name)); } catch (const std::exception&) { /* not a record */ }
    }
  }
}

void OutboxWorker::run(const StopSignal& stop) {
  DirectoryWatch watch;
  const bool watched = watch.add(waiting_.path());
  while (!stop.requested()) {
    std::optional<seconds> next;
    try {
      if (step(stop, &next)) continue;
    } catch (const std::exception& error) {
      report(std::cerr, lane_.queue + ": " + singleLine(error.what(), 500));
      next = kStoreTroubleWait;
    }
    const seconds longest = watched ? kIdleWait : kUnwatchedWait;
    watch.wait(std::clamp(next.value_or(longest), seconds(1), longest), stop.descriptor());
  }
}

namespace {

void runJob(const OutboxJob& job, const StopSignal& stop) {
  DirectoryWatch watch;
  // A directory that does not exist yet, on a server where no CI job ever ran
  // for instance, is watched as soon as it is there.
  std::vector<std::filesystem::path> unwatched = job.watch;
  while (!stop.requested()) {
    std::erase_if(unwatched, [&](const auto& directory) { return watch.add(directory); });
    milliseconds wait = kIdleWait;
    try {
      wait = job.run(stop);
    } catch (const std::exception& error) {
      report(std::cerr, job.name + ": " + singleLine(error.what(), 500));
    }
    if (!watch.wait(wait, stop.descriptor()) || stop.requested()) continue;
    // Something changed. Let what belongs together arrive before looking.
    if (job.settle > milliseconds::zero()) {
      DirectoryWatch().wait(job.settle, stop.descriptor());
      while (watch.wait(milliseconds::zero())) {}
    }
  }
}

}  // namespace

void runOutbox(const std::filesystem::path& state_root, OutboxParts parts, const StopSignal& stop, bool once) {
  std::vector<std::unique_ptr<OutboxWorker>> workers;
  for (OutboxLane& lane : parts.lanes) workers.push_back(std::make_unique<OutboxWorker>(state_root, std::move(lane)));
  if (once) {
    for (const OutboxJob& job : parts.jobs) static_cast<void>(job.run(stop));
    for (const auto& worker : workers) {
      while (!stop.requested() && worker->step(stop)) {}
    }
    return;
  }
  std::vector<std::thread> threads;
  for (const auto& worker : workers) {
    for (std::size_t count = 0; count < std::max<std::size_t>(1, worker->lane().threads); ++count) {
      threads.emplace_back([&worker = *worker, &stop] { worker.run(stop); });
    }
  }
  for (const OutboxJob& job : parts.jobs) threads.emplace_back([&job, &stop] { runJob(job, stop); });
  for (std::thread& thread : threads) thread.join();
}

}  // namespace ckgit
