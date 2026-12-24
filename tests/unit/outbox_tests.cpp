// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/outbox.hpp"
#include "ckgit/secret_file.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using ckgit::OutboxOutcome;
using ckgit::OutboxRecord;
using std::chrono::seconds;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("outbox: " + message);
}

class Fixture {
 public:
  Fixture() {
    const char* configured_tmp = std::getenv("TMPDIR");
    require(configured_tmp && *configured_tmp, "TMPDIR must be explicitly selected");
    auto pattern = (fs::path(configured_tmp) / "ckgit-outbox-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    require(mkdtemp(writable.data()) != nullptr, "could not create isolated fixture");
    root = writable.data();
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  fs::path root;  // 0700, like a state root
};

std::vector<std::string> entries(const fs::path& directory) {
  std::vector<std::string> names;
  std::error_code error;
  for (const auto& entry : fs::directory_iterator(directory, error)) names.push_back(entry.path().filename().string());
  return names;
}

// The payloads of these tests are sets of words, joined without repeating one.
std::string joinWords(const std::string& older, const std::string& newer) {
  std::set<std::string> seen;
  std::string joined;
  for (const std::string& part : {older, newer}) {
    std::size_t start = 0;
    while (start < part.size()) {
      const auto end = std::min(part.find(' ', start), part.size());
      const std::string word = part.substr(start, end - start);
      if (!word.empty() && seen.insert(word).second) joined += (joined.empty() ? "" : " ") + word;
      start = end + 1;
    }
  }
  return joined;
}

ckgit::OutboxLane lane(std::function<OutboxOutcome(const OutboxRecord&, const ckgit::StopSignal&)> handle) {
  ckgit::OutboxLane result;
  result.queue = "work";
  result.merge = joinWords;
  result.handle = std::move(handle);
  return result;
}

void testDoneAndJoined() {
  Fixture fixture;
  ckgit::StopSignal stop;
  const auto first = ckgit::enqueueOutbox(fixture.root, "work", "a", "one", {joinWords});
  const auto second = ckgit::enqueueOutbox(fixture.root, "work", "a", "two", {joinWords});
  require(first == second, "work for a key that waits joins the waiting record");
  ckgit::enqueueOutbox(fixture.root, "work", "b", std::string("line\n\0binary", 12), {joinWords});
  std::map<std::string, std::string> done;
  ckgit::OutboxWorker worker(fixture.root, lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    require(record.attempts == 1, "the first attempt has number one");
    require(entries(fixture.root / "outbox/work/active").size() == 1, "work that is being done is active");
    done[record.key] = record.payload;
    return OutboxOutcome::done();
  }));
  while (worker.step(stop)) {}
  require(done.size() == 2 && done["a"] == "one two", "both keys are done, each once");
  require(done["b"] == std::string("line\n\0binary", 12), "a payload is kept byte for byte");
  const auto status = ckgit::readOutboxStatus(fixture.root, "work");
  require(status.waiting.empty() && status.active.empty() && status.given_up.empty(), "nothing is left");
  require(status.results.size() == 2 && status.results[0].last_id == first &&
              status.results[0].last_end == ckgit::OutboxEnd::kDone && status.results[0].failures == 0,
          "the result names the record that was done");
  require(ckgit::readOutboxStatus(fixture.root, "unused").waiting.empty(), "a queue nobody used is empty");
}

void testRetriesAndLimit() {
  Fixture fixture;
  ckgit::StopSignal stop;
  std::uint64_t now = 1000000;
  std::vector<std::uint64_t> attempts;
  std::string seen;
  auto failing = lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    attempts.push_back(now);
    seen = record.payload;
    return OutboxOutcome::retry("no\nanswer");
  });
  failing.retry = {seconds(30), seconds(100), 5};
  {
    ckgit::OutboxWorker worker(fixture.root, failing, [&] { return now; });
    ckgit::enqueueOutbox(fixture.root, "work", "a", "one", {joinWords});
    std::optional<seconds> next;
    require(worker.step(stop, &next), "new work is due at once");
    require(!worker.step(stop, &next) && next == seconds(30), "after a failure it waits for the first delay");
    now += 29;
    require(!worker.step(stop, &next) && next == seconds(1), "it is not tried early");
    ++now;
    ckgit::enqueueOutbox(fixture.root, "work", "a", "two", {joinWords});
    require(worker.step(stop, &next) && seen == "one two", "work that came meanwhile joined it");
    const auto status = ckgit::readOutboxStatus(fixture.root, "work");
    require(status.waiting.size() == 1 && status.waiting[0].attempts == 2 && status.waiting[0].last_error == "no answer",
            "the record says how often and why it failed, on one line");
    require(status.results[0].failures == 2 && status.results[0].failing_since_epoch_seconds == 1000000,
            "the result says since when it fails");
  }
  // The state survives a restart of the service.
  ckgit::OutboxWorker worker(fixture.root, failing, [&] { return now; });
  for (int guard = 0; guard < 1000 && !ckgit::readOutboxStatus(fixture.root, "work").waiting.empty(); ++guard) {
    ++now;
    static_cast<void>(worker.step(stop));
  }
  std::vector<std::uint64_t> delays;
  for (std::size_t index = 1; index < attempts.size(); ++index) delays.push_back(attempts[index] - attempts[index - 1]);
  // The second piece of work joined after the first attempt.
  require(delays == std::vector<std::uint64_t>({30, 60, 100, 100, 100}), "the delays double up to the longest one");
  const auto status = ckgit::readOutboxStatus(fixture.root, "work");
  require(status.given_up.size() == 1 && status.given_up[0].attempts == 6 && status.given_up[0].payload == "one two" &&
              status.results[0].last_end == ckgit::OutboxEnd::kGivenUp,
          "at the limit it is given up, and kept with the reason");
  now += ckgit::kOutboxGivenUpSeconds + 7200;
  static_cast<void>(worker.step(stop));
  require(ckgit::readOutboxStatus(fixture.root, "work").given_up.empty(), "what was given up is not kept for ever");
}

// What joins a record that failed for a long time gets as many attempts as any
// other work, at the pace the failures so far have led to.
void testJoiningWorkGetsAllItsAttempts() {
  Fixture fixture;
  ckgit::StopSignal stop;
  std::uint64_t now = 1000000;
  std::string during;  // joins while the next attempt is under way
  auto failing = lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    if (!during.empty()) ckgit::enqueueOutbox(fixture.root, "work", record.key, std::exchange(during, {}), {joinWords});
    return OutboxOutcome::retry("no answer");
  });
  failing.retry = {seconds(10), seconds(40), 3};
  ckgit::OutboxWorker worker(fixture.root, failing, [&] { return now; });
  const auto waiting = [&] { return ckgit::readOutboxStatus(fixture.root, "work").waiting; };
  const auto attempt = [&] { now += 40; require(worker.step(stop), "an attempt is due"); };
  ckgit::enqueueOutbox(fixture.root, "work", "a", "one", {joinWords});
  attempt();
  attempt();
  // The third attempt would have been the last.
  ckgit::enqueueOutbox(fixture.root, "work", "a", "two", {joinWords});
  attempt();
  require(waiting().size() == 1 && waiting()[0].payload == "one two", "newer work is not given up with the older");
  std::optional<seconds> next;
  require(!worker.step(stop, &next) && next == seconds(40), "the pauses do not begin again: the other side still fails");
  attempt();
  during = "three";
  attempt();
  auto left = waiting();
  require(left.size() == 1 && left[0].payload == "three" && left[0].attempts == 0,
          "at its limit the older work is given up; what came meanwhile is not");
  require(ckgit::readOutboxStatus(fixture.root, "work").given_up[0].payload == "one two", "given up and kept");
  ckgit::forgetOutboxKey(fixture.root, "work", "a");

  ckgit::enqueueOutbox(fixture.root, "work", "b", "one", {joinWords});
  attempt();
  during = "two";
  attempt();
  for (int count = 0; count < 2; ++count) {
    attempt();
    require(waiting().size() == 1, "what joins during an attempt gets all its attempts too");
    // Asking for the same again is nothing new, and does not keep it for ever.
    ckgit::enqueueOutbox(fixture.root, "work", "b", "two", {joinWords});
  }
  attempt();
  require(waiting().empty(), "then it is given up");
}

// Somebody asks for an attempt while one is under way and fails.
void testAskedForDuringAnAttempt() {
  Fixture fixture;
  ckgit::StopSignal stop;
  std::uint64_t now = 1000000;
  std::function<void()> during;
  std::vector<std::string> seen;
  auto failing = lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    seen.push_back(record.payload);
    if (during) std::exchange(during, nullptr)();
    return OutboxOutcome::retry("no answer", seconds(500));
  });
  failing.retry = {seconds(30), seconds(1000), 4};
  ckgit::OutboxWorker worker(fixture.root, failing, [&] { return now; });
  const auto queue = [&](const std::string& payload, bool at_once) {
    ckgit::enqueueOutbox(fixture.root, "work", "a", payload, {joinWords, at_once});
  };
  std::optional<seconds> next;
  queue("one", false);
  during = [&] { queue("two", false); };
  require(worker.step(stop) && !worker.step(stop, &next) && next == seconds(500),
          "work that merely came meanwhile waits like the attempt that failed");
  now += 500;
  during = [&] { queue("three", true); };
  require(worker.step(stop) && worker.step(stop, &next), "an order that came meanwhile is carried out at once");
  require(seen == std::vector<std::string>({"one", "one two", "one two three"}), "together with the rest");
  require(!worker.step(stop, &next) && next == seconds(500), "once; after that it waits as before");

  now += 500;
  during = [&] { require(ckgit::hurryOutbox(fixture.root, "work", "a"), "there is work to hurry"); };
  require(worker.step(stop) && worker.step(stop) && !worker.step(stop), "hurried during an attempt, it gets another one at once");
  now += 500;
  during = [&] { ckgit::hurryOutbox(fixture.root, "work", "a"); };
  require(worker.step(stop) && ckgit::readOutboxStatus(fixture.root, "work").waiting.size() == 1,
          "even when that attempt was the last one");
  require(worker.step(stop) && !worker.step(stop) && ckgit::readOutboxStatus(fixture.root, "work").given_up.size() == 1,
          "and is given up after it");
}

// Something large sends itself in parts: each part queues the next one.
void testPartsLetOthersPass() {
  Fixture fixture;
  ckgit::StopSignal stop;
  std::vector<std::string> order;
  std::time_t due = 0;
  int parts = 0;
  auto sending = lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    order.push_back(record.key);
    if (record.key == "small") return record.attempts == 1 ? OutboxOutcome::retry("no answer") : OutboxOutcome::done();
    // The first part takes until after the other one is due again.
    while (std::time(nullptr) <= due) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (++parts < 5) ckgit::enqueueOutbox(fixture.root, "work", "large", "part", {});
    return OutboxOutcome::done();
  });
  sending.retry.first_delay = seconds(1);
  ckgit::OutboxWorker worker(fixture.root, sending);
  ckgit::enqueueOutbox(fixture.root, "work", "small", "one");
  require(worker.step(stop), "the small one fails once");
  due = static_cast<std::time_t>(ckgit::readOutboxStatus(fixture.root, "work").waiting.at(0).next_attempt_epoch_seconds);
  ckgit::enqueueOutbox(fixture.root, "work", "large", "part");
  while (worker.step(stop)) {}
  require(order.size() == 7 && (order[1] == "small" || order[2] == "small"), "a retry that is due comes before the next part");
}

void testAskedForDelayAndHurry() {
  Fixture fixture;
  ckgit::StopSignal stop;
  std::uint64_t now = 5000;
  int count = 0;
  auto busy = lane([&](const OutboxRecord&, const ckgit::StopSignal&) {
    ++count;
    return OutboxOutcome::retry("later please", seconds(1000));
  });
  ckgit::OutboxWorker worker(fixture.root, busy, [&] { return now; });
  ckgit::enqueueOutbox(fixture.root, "work", "a", "one");
  std::optional<seconds> next;
  require(worker.step(stop) && !worker.step(stop, &next) && next == seconds(1000),
          "a delay the other side asked for is kept");
  require(ckgit::hurryOutbox(fixture.root, "work", "a") && worker.step(stop) && count == 2, "hurried work is due now");
  require(!ckgit::hurryOutbox(fixture.root, "work", "b"), "there must be work to hurry");
  // The clock was wrong, far in the future, when the next attempt was set.
  now = 4000000000;
  require(worker.step(stop), "due by the wrong clock");
  now = 5000;
  require(worker.step(stop), "after the clock is set back it does not wait for years");
  ckgit::forgetOutboxKey(fixture.root, "work", "a");
  const auto status = ckgit::readOutboxStatus(fixture.root, "work");
  require(status.waiting.empty() && status.results.empty(), "a forgotten key leaves nothing");
}

void testInterruptedAndGivenUp() {
  Fixture fixture;
  ckgit::StopSignal stop;
  int attempts = 0;
  ckgit::OutboxWorker worker(fixture.root, lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    ++attempts;
    require(record.attempts == 1, "an interrupted attempt does not count");
    if (attempts == 1) return OutboxOutcome::interrupted();
    return OutboxOutcome::giveUp("not configured any more");
  }));
  ckgit::enqueueOutbox(fixture.root, "work", "a", "one");
  require(worker.step(stop) && worker.step(stop) && !worker.step(stop), "interrupted work is due again at once");
  const auto status = ckgit::readOutboxStatus(fixture.root, "work");
  require(status.given_up.size() == 1 && status.given_up[0].last_error == "not configured any more", "given up at once");
}

void testExceptionAndOversizedJoin() {
  Fixture fixture;
  ckgit::StopSignal stop;
  auto throwing = lane([&](const OutboxRecord& record, const ckgit::StopSignal&) -> OutboxOutcome {
    if (record.payload[0] == 'x') {
      ckgit::enqueueOutbox(fixture.root, "work", "a", std::string(40000, 'y'));
      throw std::runtime_error("boom");
    }
    return OutboxOutcome::done();
  });
  throwing.merge = [](const std::string& older, const std::string& newer) { return older + newer; };
  ckgit::OutboxWorker worker(fixture.root, throwing);
  ckgit::enqueueOutbox(fixture.root, "work", "a", std::string(40000, 'x'));
  require(worker.step(stop), "the exception is a failed attempt");
  auto status = ckgit::readOutboxStatus(fixture.root, "work");
  require(status.given_up.size() == 1 && status.waiting.size() == 1 && status.waiting[0].payload[0] == 'y',
          "work that cannot be joined does not block the newer work");
  require(status.results.size() == 1 && status.results[0].last_end == ckgit::OutboxEnd::kGivenUp && status.results[0].failures == 1,
          "the attempt is noted once, as what it ended in");
  require(worker.step(stop) && !worker.step(stop), "the newer work is done");
  bool refused = false;
  try { ckgit::enqueueOutbox(fixture.root, "work", "a", std::string(ckgit::kMaximumOutboxPayloadBytes + 1, 'z')); }
  catch (const std::invalid_argument&) { refused = true; }
  require(refused, "a payload has a limit");
}

void testDamagedRecords() {
  Fixture fixture;
  ckgit::StopSignal stop;
  ckgit::enqueueOutbox(fixture.root, "work", "a", "one");
  ckgit::enqueueOutbox(fixture.root, "work", "b", "two");
  const fs::path waiting = fixture.root / "outbox/work/waiting";
  {
    std::ofstream(waiting / "a.ini", std::ios::app) << "tail";      // the checksum no longer matches
    std::ofstream(waiting / "c.ini") << "schema_version=9\n";       // not private, and a version from the future
    std::ofstream(waiting / "notes~") << "left by an editor";
  }
  fs::create_directory(waiting / "d.ini");
  fs::create_symlink("/etc/passwd", waiting / "e.ini");
  require(ckgit::readOutboxStatus(fixture.root, "work").unreadable == 5, "status counts what it cannot read");
  std::vector<std::string> done;
  ckgit::OutboxWorker worker(fixture.root, lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    done.push_back(record.key);
    return OutboxOutcome::done();
  }));
  while (worker.step(stop)) {}
  require(done == std::vector<std::string>{"b"}, "damaged records do not block the others");
  auto status = ckgit::readOutboxStatus(fixture.root, "work");
  require(status.set_aside == 5 && status.unreadable == 0 && status.waiting.empty(), "they are set aside");
  for (int count = 0; count < 120; ++count) {
    std::ofstream(waiting / ("x" + std::to_string(count) + ".ini")) << "?";
  }
  require(!worker.step(stop), "nothing to do among damaged records");
  require(ckgit::readOutboxStatus(fixture.root, "work").set_aside == ckgit::kMaximumOutboxSetAside,
          "only so many are kept");
  // The same key can be used again.
  ckgit::enqueueOutbox(fixture.root, "work", "a", "again");
  require(worker.step(stop) && done.back() == "a", "the key works again");
}

void testOneWorkerPerQueue() {
  Fixture fixture;
  const auto idle = lane([](const OutboxRecord&, const ckgit::StopSignal&) { return OutboxOutcome::done(); });
  ckgit::OutboxWorker worker(fixture.root, idle);
  bool refused = false;
  try { ckgit::OutboxWorker second(fixture.root, idle); }
  catch (const std::runtime_error&) { refused = true; }
  require(refused, "a second worker for the queue is refused");
}

// Runs `action` in a child that ends itself before the n-th change on the
// disk, for every n until the action completes. After each, `check` looks at
// what a restarted service finds.
void crashEverywhere(const std::string& what, const std::function<void(const fs::path&)>& prepare,
                     const std::function<void(const fs::path&)>& action,
                     const std::function<void(const fs::path&, const std::string&)>& check) {
  int points = 0;
  for (int point = 1;; ++point) {
    require(point < 200, what + ": the action never completes");
    Fixture fixture;
    prepare(fixture.root);
    const pid_t child = fork();
    require(child >= 0, "fork failed");
    if (child == 0) {
      int changes = 0;
      ckgit::setPrivateStoreChangeHook([&](const std::string&) { if (++changes == point) _exit(9); });
      try { action(fixture.root); } catch (...) { _exit(1); }
      _exit(0);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {}
    require(WIFEXITED(status) && WEXITSTATUS(status) != 1, what + ": the action failed by itself");
    check(fixture.root, what + ", ended before change " + std::to_string(point));
    if (WEXITSTATUS(status) == 0) break;
    ++points;
  }
  require(points > 0, what + ": no crash point was reached");
}

std::vector<std::string> drainAll(const fs::path& root) {
  std::uint64_t now = 4000000000;  // later than any retry
  ckgit::StopSignal stop;
  std::vector<std::string> done;
  ckgit::OutboxWorker worker(root, lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    done.push_back(record.payload);
    return OutboxOutcome::done();
  }), [&] { return now; });
  while (worker.step(stop)) {}
  now += 4000;
  while (worker.step(stop)) {}
  const auto status = ckgit::readOutboxStatus(root, "work");
  require(status.waiting.empty() && status.active.empty() && status.set_aside == 0 && status.unreadable == 0,
          "everything is worked off and nothing was damaged");
  return done;
}

void testCrashes() {
  const auto queueOne = [](const fs::path& root) { ckgit::enqueueOutbox(root, "work", "a", "one", {joinWords}); };
  const auto nothing = [](const fs::path&) {};
  crashEverywhere("queueing", nothing, queueOne, [](const fs::path& root, const std::string& where) {
    const auto done = drainAll(root);
    require(done.empty() || done == std::vector<std::string>{"one"}, where + ": all or nothing is queued");
  });
  crashEverywhere("joining", queueOne,
                  [](const fs::path& root) { ckgit::enqueueOutbox(root, "work", "a", "two", {joinWords}); },
                  [](const fs::path& root, const std::string& where) {
                    const auto done = drainAll(root);
                    require(done.size() == 1 && (done[0] == "one" || done[0] == "one two"),
                            where + ": the waiting work survives");
                  });
  crashEverywhere("doing work", queueOne,
                  [](const fs::path& root) {
                    ckgit::StopSignal stop;
                    ckgit::OutboxWorker worker(root, lane([&](const OutboxRecord&, const ckgit::StopSignal&) {
                      return OutboxOutcome::done();
                    }));
                    static_cast<void>(worker.step(stop));
                  },
                  [](const fs::path& root, const std::string& where) {
                    const auto done = drainAll(root);
                    require(done.size() <= 1 && (done.empty() || done[0] == "one"), where + ": done at most once more");
                    const auto status = ckgit::readOutboxStatus(root, "work");
                    // Not done again only when it was done before.
                    require(done.size() == 1 || status.results.empty() || status.results[0].last_success_epoch_seconds > 0,
                            where + ": the work is not lost");
                  });
  crashEverywhere("failing with newer work waiting", queueOne,
                  [](const fs::path& root) {
                    ckgit::StopSignal stop;
                    ckgit::OutboxWorker worker(root, lane([&](const OutboxRecord&, const ckgit::StopSignal&) {
                      ckgit::enqueueOutbox(root, "work", "a", "two", {joinWords});
                      return OutboxOutcome::retry("no answer");
                    }));
                    static_cast<void>(worker.step(stop));
                  },
                  [](const fs::path& root, const std::string& where) {
                    const auto done = drainAll(root);
                    require(done.size() == 1 && (done[0] == "one" || done[0] == "one two"),
                            where + ": both are in one record, once");
                  });
  // A crash while recovering from a crash.
  crashEverywhere("recovering",
                  [&](const fs::path& root) {
                    queueOne(root);
                    const pid_t child = fork();
                    if (child == 0) {
                      ckgit::StopSignal stop;
                      ckgit::OutboxWorker worker(root, lane([&](const OutboxRecord&, const ckgit::StopSignal&) -> OutboxOutcome {
                        ckgit::enqueueOutbox(root, "work", "a", "two", {joinWords});
                        _exit(0);
                      }));
                      static_cast<void>(worker.step(stop));
                      _exit(1);
                    }
                    int status = 0;
                    while (waitpid(child, &status, 0) < 0) {}
                  },
                  [](const fs::path& root) {
                    ckgit::OutboxWorker worker(root, lane([](const OutboxRecord&, const ckgit::StopSignal&) {
                      return OutboxOutcome::done();
                    }));
                  },
                  [](const fs::path& root, const std::string& where) {
                    require(drainAll(root) == std::vector<std::string>{"one two"}, where + ": nothing is lost or repeated");
                  });
}

void testWorkThatEndsTheService() {
  Fixture fixture;
  ckgit::enqueueOutbox(fixture.root, "work", "a", "one");
  auto deadly = lane([](const OutboxRecord&, const ckgit::StopSignal&) -> OutboxOutcome { _exit(3); });
  deadly.retry = {seconds(1), seconds(1), 3};
  std::uint64_t now = 1000;
  int starts = 0;
  for (;; ++starts) {
    require(starts < 20, "work that ends the service is tried for ever");
    now += 10;
    const pid_t child = fork();
    if (child == 0) {
      ckgit::StopSignal stop;
      ckgit::OutboxWorker worker(fixture.root, deadly, [&] { return now; });
      now += 10;
      static_cast<void>(worker.step(stop));
      _exit(0);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {}
    if (WEXITSTATUS(status) == 0) break;
  }
  require(starts == 3 && ckgit::readOutboxStatus(fixture.root, "work").given_up.size() == 1,
          "it is given up after the limit");
}

// What the build switches off for GCC 12; see the Makefile. Whether that shows
// depends on what is done with the value: here it is an argument.
[[gnu::noinline]] std::int64_t countOf(std::chrono::milliseconds value) { return value.count(); }
[[gnu::noinline]] std::int64_t keptValue(const std::function<std::chrono::milliseconds()>& call) {
  std::chrono::milliseconds value{300000};
  try {
    value = call();
  } catch (const std::exception&) {
  }
  return countOf(value);
}

void testKeptValue() {
  require(keptValue([]() -> std::chrono::milliseconds { throw std::runtime_error("no value"); }) == 300000,
          "a variable keeps its value when the call for a new one throws; see CXX_GCC_MAJOR in the Makefile");
}

void testServiceThreads() {
  Fixture fixture;
  ckgit::StopSignal stop;
  std::mutex mutex;
  std::map<std::string, int> running;
  std::atomic<int> done{0};
  std::atomic<bool> twice{false};
  std::atomic<bool> slow_started{false}, slow_interrupted{false};
  ckgit::OutboxParts parts;
  parts.lanes.push_back(lane([&](const OutboxRecord& record, const ckgit::StopSignal&) {
    { std::lock_guard lock(mutex); if (++running[record.key] > 1) twice = true; }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    { std::lock_guard lock(mutex); --running[record.key]; }
    ++done;
    return OutboxOutcome::done();
  }));
  parts.lanes.back().threads = 4;
  ckgit::OutboxLane slow;
  slow.queue = "slow";
  slow.handle = [&](const OutboxRecord&, const ckgit::StopSignal& signal) {
    slow_started = true;
    while (!signal.requested()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    slow_interrupted = true;
    return OutboxOutcome::interrupted();
  };
  parts.lanes.push_back(slow);
  std::atomic<int> looks{0};
  const fs::path watched = fixture.root / "watched";
  fs::create_directory(watched);
  parts.jobs.push_back({"look", [&](const ckgit::StopSignal&) { ++looks; return std::chrono::hours(1); }, {watched},
                        std::chrono::milliseconds(10)});
  std::atomic<int> failures{0};
  parts.jobs.push_back({"broken", [&](const ckgit::StopSignal&) -> std::chrono::milliseconds {
    ++failures;
    throw std::runtime_error("this part always fails");
  }, {}, {}});
  ckgit::enqueueOutbox(fixture.root, "slow", "mirror", "hours of work");
  std::thread service([&] { ckgit::runOutbox(fixture.root, std::move(parts), stop, false); });
  const auto waitFor = [](const std::function<bool()>& condition, const std::string& what) {
    for (int count = 0; count < 2000 && !condition(); ++count) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(condition(), what);
  };
  try {
    waitFor([&] { return slow_started.load() && looks.load() == 1; }, "every part starts");
    int queued = 0;
    for (int round = 0; round < 10; ++round) {
      for (const char* key : {"a", "b", "c"}) {
        ckgit::enqueueOutbox(fixture.root, "work", key, std::to_string(++queued), {joinWords});
      }
    }
    waitFor([&] { const auto status = ckgit::readOutboxStatus(fixture.root, "work");
                  return done.load() > 0 && status.waiting.empty() && status.active.empty(); },
            "short work is done while long work runs");
    std::ofstream(watched / "change") << "x";
    waitFor([&] { return looks.load() >= 2; }, "a change in a watched directory wakes the job");
  } catch (...) {
    stop.request();
    service.join();
    throw;
  }
  const auto before = std::chrono::steady_clock::now();
  stop.request();
  service.join();
  require(std::chrono::steady_clock::now() - before < std::chrono::seconds(3), "the service stops promptly");
  require(!twice, "work for one key is never done twice at once");
  require(failures == 1, "a part that fails waits before it runs again, but ran " + std::to_string(failures) + " times");
  require(slow_interrupted && ckgit::readOutboxStatus(fixture.root, "slow").waiting.size() == 1,
          "interrupted work waits for the next start");
}

// A job looks again early when something changes in its directory, also when
// that directory did not exist at the start.
void testJobWatchesDirectory() {
  Fixture fixture;
  const auto directory = fixture.root / "later";
  std::atomic<int> runs{0};
  ckgit::OutboxJob job;
  job.name = "watcher";
  job.watch = {directory};
  job.settle = std::chrono::milliseconds(10);
  job.run = [&](const ckgit::StopSignal&) {
    if (++runs == 1) {
      fs::create_directory(directory);
      return std::chrono::milliseconds(1);
    }
    return std::chrono::milliseconds(600000);
  };
  ckgit::OutboxParts parts;
  parts.jobs.push_back(std::move(job));
  ckgit::StopSignal stop;
  std::thread service([&] { ckgit::runOutbox(fixture.root, std::move(parts), stop, false); });
  const auto reaches = [&](int wanted) {
    for (int count = 0; count < 1000 && runs < wanted; ++count) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return runs >= wanted;
  };
  const bool looked = reaches(2);
  // The wait of the second run may begin a moment after it is counted.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  std::ofstream(directory / "change") << "x";
  const bool woken = reaches(3);
  stop.request();
  service.join();
  require(looked && woken, "a change in a directory that appeared later ends the wait");
}

void testSecretFiles() {
  Fixture fixture;
  require(!ckgit::readSecretFile(fixture.root, "notify.ini"), "a missing secret is not an error");
  const fs::path directory = fixture.root / "secrets";
  fs::create_directory(directory);
  chmod(directory.c_str(), 0700);
  const fs::path file = directory / "notify.ini";
  std::ofstream(file) << "token=quite-secret\n";
  chmod(file.c_str(), 0600);
  require(ckgit::readSecretFile(fixture.root, "notify.ini") == "token=quite-secret\n" &&
              ckgit::secretFilePath(fixture.root, "notify.ini") == file,
          "a closed file is read");
  const auto refused = [&](const std::string& what) {
    try { static_cast<void>(ckgit::readSecretFile(fixture.root, "notify.ini")); }
    catch (const std::runtime_error& error) {
      require(std::string(error.what()).find("quite-secret") == std::string::npos, "an error never shows a secret");
      return;
    }
    require(false, what);
  };
  for (const mode_t mode : {0640, 0604, 0620, 0601}) {
    chmod(file.c_str(), mode);
    refused("a file open to others is refused");
  }
  chmod(file.c_str(), 0600);
  chmod(directory.c_str(), 0750);
  refused("a directory open to others is refused");
  chmod(directory.c_str(), 0700);
  fs::rename(file, directory / "elsewhere");
  fs::create_symlink(directory / "elsewhere", file);
  refused("a symbolic link is refused");
  bool invalid = false;
  try { static_cast<void>(ckgit::readSecretFile(fixture.root, "../notify.ini")); }
  catch (const std::invalid_argument&) { invalid = true; }
  require(invalid, "a name cannot leave the directory");
}

}  // namespace

void testOutbox() {
  testDoneAndJoined();
  testRetriesAndLimit();
  testJoiningWorkGetsAllItsAttempts();
  testAskedForDelayAndHurry();
  testAskedForDuringAnAttempt();
  testPartsLetOthersPass();
  testInterruptedAndGivenUp();
  testExceptionAndOversizedJoin();
  testDamagedRecords();
  testOneWorkerPerQueue();
  testCrashes();
  testWorkThatEndsTheService();
  testKeptValue();
  testServiceThreads();
  testJobWatchesDirectory();
  testSecretFiles();
}
