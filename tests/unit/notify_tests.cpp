// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ci_lab.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/notify.hpp"
#include "ckgit/notify_send.hpp"
#include "ckgit/private_store.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;
using ckgit::NotifyChange;
using ckgit::NotifyEvent;
using ckgit::NotifyObservation;
using ckgit::NotifyProblem;
using ckgit::NotifyRules;
using ckgit::NotifyState;
using ckgit::OutboxEnd;
using ckgit::OutboxOutcome;

constexpr std::uint64_t kMinute = 60;
constexpr std::uint64_t kHour = 3600;
constexpr std::uint64_t kDay = 86400;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("notify: " + message);
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

class Fixture {
 public:
  Fixture() {
    const char* configured_tmp = std::getenv("TMPDIR");
    require(configured_tmp && *configured_tmp, "TMPDIR must be explicitly selected");
    auto pattern = (fs::path(configured_tmp) / "ckgit-notify-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    require(mkdtemp(writable.data()) != nullptr, "could not create isolated fixture");
    root = writable.data();
    state = root / "state";
    repos = root / "repos";
    fs::create_directory(state);
    fs::create_directory(repos);
    chmod(state.c_str(), 0700);
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  void settings(const std::string& text) const {
    fs::create_directory(state / "secrets");
    chmod((state / "secrets").c_str(), 0700);
    std::ofstream(state / "secrets/notify.ini", std::ios::trunc) << "schema_version=1\n" << text;
    chmod((state / "secrets/notify.ini").c_str(), 0600);
  }
  fs::path script(const std::string& name, const std::string& body) const {
    const auto path = root / name;
    std::ofstream(path) << "#!/bin/sh\n" << body;
    chmod(path.c_str(), 0700);
    return path;
  }
  std::string read(const std::string& name) const {
    std::ifstream in(root / name, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }
  fs::path root, state, repos;
};

NotifyProblem problem(const std::string& key, bool immediate = false) {
  NotifyProblem result;
  result.key = key;
  result.kind = immediate ? "ci-failed" : "disk";
  result.title = "Trouble with " + key;
  result.immediate = immediate;
  return result;
}

// --- what is told, and when --------------------------------------------------

// The tracker with a clock of its own. Every step writes the state down and
// reads it back, as a restart of the service would.
class Story {
 public:
  explicit Story(std::vector<std::string> names = {"phone"}) : targets(std::move(names)) {}
  // The messages of one look, as "target: change key, change key".
  std::string look(std::uint64_t after, const std::vector<NotifyProblem>& problems,
                   const std::set<std::string>& forgotten = {}) {
    now += after;
    NotifyState state = stored.empty() ? NotifyState{} : ckgit::parseNotifyState(stored);
    again = ckgit::updateNotifyState(state, NotifyObservation{problems, forgotten}, targets, rules, now);
    // Between two writes the messages are part of the state.
    state = ckgit::parseNotifyState(ckgit::serializeNotifyState(state));
    std::string text;
    for (const auto& batch : state.outgoing) {
      for (const auto& target : batch.targets) {
        text += (text.empty() ? "" : " | ") + target + ":";
        for (const auto& event : batch.events) {
          require(event.sequence > sequence, "every event has a number of its own, larger than the last one");
          text += " " + std::string(ckgit::notifyChangeName(event.change)) + " " + event.problem.key;
        }
      }
      sequence = batch.events.back().sequence;
    }
    state.outgoing.clear();
    stored = ckgit::serializeNotifyState(state);
    return text;
  }
  // A story that begins with nothing wrong and a target that knows it.
  void begin() { require(look(0, {}).empty(), "a healthy server says nothing"); }
  std::vector<std::string> targets;
  NotifyRules rules;
  std::uint64_t now = 2000000000;
  std::uint64_t again = 0;
  std::uint64_t sequence = 0;
  std::string stored;
};

void expect(const std::string& found, const std::string& wanted, const std::string& what) {
  require(found == wanted, what + ": expected \"" + wanted + "\", found \"" + found + "\"");
}

void testStartReminderOver() {
  Story story;
  story.begin();
  const auto disk = problem("disk");
  expect(story.look(kMinute, {disk}), "", "a measurement is confirmed first");
  require(story.again == 120, "the next look is asked for in time");
  expect(story.look(120, {disk}), "phone: started disk", "then it is told");
  for (int count = 0; count < 10; ++count) expect(story.look(kHour, {disk}), "", "it is told once");
  expect(story.look(14 * kHour - 1, {disk}), "", "not reminded before a day has passed");
  expect(story.look(1, {disk}), "phone: reminder disk", "reminded after a day");
  expect(story.look(23 * kHour, {disk}), "", "reminded once a day");
  expect(story.look(kHour, {disk}), "phone: reminder disk", "and again the next day");
  expect(story.look(kMinute, {}), "", "it has to stay away before it is over");
  require(story.again == 900, "a look is asked for when it may be over");
  expect(story.look(899, {}), "", "not over yet");
  expect(story.look(1, {}), "phone: over disk", "over");
  expect(story.look(kDay, {}), "", "over is told once");
}

void testRestartAndDowntime() {
  Story story;
  story.begin();
  expect(story.look(0, {problem("ci:a", true)}), "phone: started ci:a", "a finished fact is told at once");
  // Three weeks off. What happened in between is not told; the difference is.
  expect(story.look(21 * kDay, {problem("ci:b", true), problem("ci:c", true)}),
         "phone: over ci:a started ci:b started ci:c", "one message after a long downtime");
  expect(story.look(kMinute, {problem("ci:b", true), problem("ci:c", true)}), "", "and no second one");
}

void testFirstStart() {
  Story story;
  // Old failures exist, and the server itself has a problem that is not sure yet.
  const std::vector<NotifyProblem> old = {problem("ci:a", true), problem("ci:b", true), problem("disk")};
  expect(story.look(0, old), "", "the first message waits until it is complete");
  expect(story.look(120, old), "phone: existing ci:a existing ci:b existing disk", "one summary");
  expect(story.look(kMinute, old), "", "nothing after it");
  story.targets = {"phone", "mail"};
  expect(story.look(kMinute, old), "mail: existing ci:a existing ci:b existing disk", "a new target gets its own summary");
  expect(story.look(0, {problem("ci:a", true), problem("disk")}), "phone: over ci:b | mail: over ci:b", "both hear the rest");
  story.targets = {"mail"};
  expect(story.look(0, {problem("disk")}), "mail: over ci:a", "a target that is gone hears nothing");
  story.targets = {"mail", "phone"};
  expect(story.look(0, {problem("disk")}), "phone: existing disk", "one that comes back starts anew");
}

void testTogether() {
  Story story;
  story.begin();
  expect(story.look(0, {problem("disk"), problem("power")}), "", "both have to be sure");
  expect(story.look(60, {problem("disk"), problem("power"), problem("ci:a", true)}), "",
         "a third waits for them, for it may have the same cause");
  expect(story.look(60, {problem("disk"), problem("power"), problem("ci:a", true)}),
         "phone: started ci:a started disk started power", "all in one message");
  // New unsure problems at every look must not hold back a sure one for ever.
  std::vector<NotifyProblem> growing = {problem("disk"), problem("power"), problem("ci:a", true), problem("ci:b", true)};
  std::string told;
  std::uint64_t waited = 0;
  for (int count = 0; told.empty(); ++count) {
    require(count < 20, "a problem is held back for ever");
    growing.push_back(problem("new" + std::to_string(count)));
    told = story.look(30, growing);
    waited += 30;
  }
  require(contains(told, "started ci:b") && waited <= 150, "it is told after at most two minutes");
}

void testFlapping() {
  Story story;
  story.begin();
  const auto disk = problem("disk");
  int messages = 0;
  // Bad for five minutes, good for twenty-five, for four days.
  for (int count = 0; count < 4 * 48; ++count) {
    messages += !story.look(0, {disk}).empty();
    messages += !story.look(5 * kMinute, {disk}).empty();
    messages += !story.look(5 * kMinute, {}).empty();
    messages += !story.look(20 * kMinute, {}).empty();
  }
  require(messages >= 3 && messages <= 12, "a problem that comes and goes is damped, found " + std::to_string(messages));
  expect(story.look(kDay, {}), "phone: over disk", "in the end it is over");
  expect(story.look(2 * kDay, {}), "", "and forgotten");
  static_cast<void>(story.look(0, {disk}));
  static_cast<void>(story.look(120, {disk}));
  static_cast<void>(story.look(0, {}));
  expect(story.look(900, {}), "phone: over disk", "after a quiet time it is over quickly again");
  // Never confirmed, never told.
  expect(story.look(3 * kDay, {problem("power")}) + story.look(60, {}) + story.look(kHour, {}), "", "a hiccup is not told");
}

void testClockJumps() {
  Story story;
  story.begin();
  const auto disk = problem("disk");
  static_cast<void>(story.look(0, {disk}));
  expect(story.look(120, {disk}), "phone: started disk", "told");
  // The clock was five years ahead and is set right.
  story.now -= 5 * 365 * kDay;
  expect(story.look(0, {disk}), "", "nothing is repeated when the clock goes back");
  expect(story.look(23 * kHour, {disk}), "", "still less than a day by any clock");
  expect(story.look(kHour, {disk}), "phone: reminder disk", "the reminder does not wait for years");
  story.now -= 10 * kDay;
  expect(story.look(0, {}), "", "it begins to be over");
  expect(story.look(900, {}), "phone: over disk", "over, by the new clock");
  static_cast<void>(story.look(0, {disk}));
  static_cast<void>(story.look(120, {disk}));
  story.now += 10 * 365 * kDay;
  expect(story.look(0, {disk}), "phone: reminder disk", "a jump ahead gives one reminder, not many");
  expect(story.look(1, {disk}), "", "one");
  story.now = 5;
  expect(story.look(0, {disk}), "", "a clock at zero is survived");
}

void testForgottenAndReminders() {
  Story story;
  story.begin();
  const auto a = problem("ci:a", true), b = problem("ci:b", true);
  expect(story.look(0, {a}), "phone: started ci:a", "started");
  expect(story.look(0, {}, {"ci:a"}), "", "a problem of a deleted branch goes without a word");
  expect(story.look(0, {}), "", "and stays away");
  static_cast<void>(story.look(0, {a}));
  static_cast<void>(story.look(5 * kHour, {a, b}));
  expect(story.look(19 * kHour, {a, b}), "phone: reminder ci:a", "a is due");
  expect(story.look(5 * kHour, {a, b}), "", "b has to wait for the next day: one reminder a day");
  expect(story.look(19 * kHour, {a, b}), "phone: reminder ci:a reminder ci:b", "then both");
  story.rules.remind_seconds = 0;
  expect(story.look(30 * kDay, {a, b}), "", "reminders can be switched off");
  Story many;
  many.begin();
  std::vector<NotifyProblem> problems;
  for (int count = 0; count < 2000; ++count) problems.push_back(problem("ci:" + std::to_string(count), true));
  static_cast<void>(many.look(0, problems));
  require(ckgit::parseNotifyState(many.stored).entries.size() == ckgit::kMaximumNotifyEntries, "the memory is bounded");
}

void testDamagedState() {
  Story story;
  story.begin();
  static_cast<void>(story.look(0, {problem("ci:a", true)}));
  for (std::size_t index = 0; index < story.stored.size(); index += 7) {
    std::string changed = story.stored;
    changed[index] = static_cast<char>(changed[index] ^ 1);
    bool refused = false;
    try { static_cast<void>(ckgit::parseNotifyState(changed)); } catch (const std::runtime_error&) { refused = true; }
    require(refused, "a changed state is recognised");
    refused = false;
    try { static_cast<void>(ckgit::parseNotifyState(story.stored.substr(0, index))); } catch (const std::runtime_error&) { refused = true; }
    require(refused, "a shortened state is recognised");
  }
}

// --- what a message says -----------------------------------------------------

NotifyEvent event(NotifyChange change, NotifyProblem what, std::uint64_t sequence, std::uint64_t time = 2000000000) {
  return {change, std::move(what), time, sequence};
}

NotifyProblem ciProblem() {
  NotifyProblem result = problem("ci:demo:refs/heads/main", true);
  result.title = "CI failed for demo on main";
  result.over_title = "CI works again for demo on main";
  result.detail = "Job build, step unit tests";
  result.project = "demo";
  result.branch = "main";
  result.job = "build";
  result.step = "unit tests";
  result.page = "/project/demo/ci/1";
  result.since = 1999999000;
  return result;
}

void testMerging() {
  auto disk = problem("disk");
  const auto start = event(NotifyChange::kStarted, disk, 5);
  const auto over = event(NotifyChange::kOver, disk, 9);
  const auto ci = event(NotifyChange::kStarted, ciProblem(), 7);
  const std::string older = ckgit::serializeNotifyEvents({start, ci});
  require(ckgit::parseNotifyEvents(older) == std::vector<NotifyEvent>({start, ci}), "events survive being written");
  const std::string newer = ckgit::serializeNotifyEvents({over});
  const std::string joined = ckgit::mergeNotifyPayloads(older, newer);
  require(ckgit::parseNotifyEvents(joined) == std::vector<NotifyEvent>({ci, over}), "the newest event of each problem stays");
  require(ckgit::mergeNotifyPayloads(joined, newer) == joined && ckgit::mergeNotifyPayloads(older, joined) == joined &&
              ckgit::mergeNotifyPayloads(joined, older) == joined,
          "joining again changes nothing");
  require(ckgit::mergeNotifyPayloads("from another version", newer) == newer, "an unknown message does not block a new one");
  std::vector<NotifyEvent> many;
  for (std::uint64_t index = 1; index <= 900; ++index) {
    auto one = problem("p" + std::to_string(index));
    one.log = std::string(1000, 'x');
    many.push_back(event(NotifyChange::kStarted, one, index));
  }
  const auto bounded = ckgit::notifyPayload(many);
  require(bounded.size() <= ckgit::kMaximumOutboxPayloadBytes && ckgit::parseNotifyEvents(bounded).back() == many.back(),
          "a message fits its record, with the newest events");
}

void testRendering() {
  const auto failed = event(NotifyChange::kStarted, ciProblem(), 1);
  auto text = ckgit::renderNotifyText({failed}, {3500, "https://git.example", {}});
  require(text.title == "CI failed for demo on main", "the title says it all");
  require(text.body.starts_with("Job build, step unit tests\nSince 20") &&
              text.body.ends_with("\nhttps://git.example/project/demo/ci/1"),
          "details, time and link: " + text.body);
  text = ckgit::renderNotifyText({event(NotifyChange::kOver, ciProblem(), 2)}, {});
  require(text.title == "CI works again for demo on main" && contains(text.body, "From ") && contains(text.body, " to ") &&
              !contains(text.body, "http"),
          "over, without a link when there is no address");
  text = ckgit::renderNotifyText({failed, event(NotifyChange::kOver, problem("disk"), 2),
                                  event(NotifyChange::kReminder, problem("power"), 3)}, {});
  require(text.title == "Git server: 1 new problem, 1 problem still exists, 1 problem is over", "a title for several: " + text.title);
  require(contains(text.body, "- CI failed for demo on main (Job build, step unit tests; since ") &&
              contains(text.body, "- Still: Trouble with power (since ") && contains(text.body, "- Over: Trouble with disk (from ") &&
              contains(text.body, "ckgit-admin doctor"),
          "a line for each: " + text.body);
  std::vector<NotifyEvent> many;
  for (std::uint64_t index = 0; index < 400; ++index) many.push_back(event(NotifyChange::kStarted, problem("p" + std::to_string(index)), index));
  text = ckgit::renderNotifyText(many, {3500, "", {}});
  require(text.body.size() <= 3500 && contains(text.body, " more"), "a long message says that something is missing");
  auto with_log = ciProblem();
  with_log.log = "first\nlast";
  require(contains(ckgit::renderNotifyText({event(NotifyChange::kStarted, with_log, 1)}, {}).body, "End of the log:\nfirst\nlast"),
          "log lines when there are some");

  require(ckgit::notifyPriority({failed}) == "high" && ckgit::notifyPriority({event(NotifyChange::kOver, ciProblem(), 1)}) == "low" &&
              ckgit::notifyPriority({event(NotifyChange::kReminder, ciProblem(), 1)}) == "default",
          "priorities");
  auto hostile = ciProblem();
  hostile.job = "a\"b\\c\x01";
  const auto json = ckgit::renderNotifyJson({event(NotifyChange::kStarted, hostile, 1)}, "https://git.example");
  require(contains(json, R"("job":"a\"b\\c\u0001")") && contains(json, R"("change":"started")") &&
              contains(json, R"("since":"2033-05-18T03:16:40Z")") && contains(json, R"("link":"https://git.example/project/demo/ci/1")"),
          "the message for programs: " + json);
  require(ckgit::notifyHeaderText("plain") == "plain" &&
              ckgit::notifyHeaderText("Gr\xC3\xBC\xC3\x9F" "e") == "=?UTF-8?B?R3LDvMOfZQ==?=",
          "headers are ASCII");
  require(ckgit::notifyLine("a\nb\x1b[31m", 100) == "a b [31m" && ckgit::notifyLine("\xff\xfe", 10) == "??" &&
              ckgit::notifyLine("\xC3\xBC\xC3\xBC\xC3\xBC", 5) == "\xC3\xBC...",
          "a line is one line of valid text");
}

void testTargetFormats() {
  ckgit::NotifyTarget target;
  auto what = ciProblem();
  what.title = "CI failed for demo on @channel <!here> *x_y*";
  const std::vector<NotifyEvent> events = {event(NotifyChange::kStarted, what, 1)};
  target.type = ckgit::NotifyTargetType::kSlack;
  auto request = ckgit::renderNotifyRequest(target, events, "https://git.example/a_b");
  require(contains(request.body, "&lt;!here&gt;") && contains(request.body, "\"mrkdwn\":false") &&
              contains(request.body, "https://git.example/a_b/project"),
          "Slack: " + request.body);
  target.type = ckgit::NotifyTargetType::kDiscord;
  request = ckgit::renderNotifyRequest(target, events, "https://git.example/a_b");
  require(contains(request.body, "\"allowed_mentions\":{\"parse\":[]}") && contains(request.body, "@\xE2\x80\x8B" "channel") &&
              contains(request.body, R"(\\*x\\_y\\*)") && contains(request.body, "https://git.example/a_b/project"),
          "Discord: " + request.body);
  target.type = ckgit::NotifyTargetType::kMattermost;
  require(contains(ckgit::renderNotifyRequest(target, events, "").body, "{\"text\":\"CI failed"), "Mattermost");
  target.type = ckgit::NotifyTargetType::kNtfy;
  request = ckgit::renderNotifyRequest(target, {event(NotifyChange::kStarted, ciProblem(), 1)}, "https://git.example");
  require(std::find(request.headers.begin(), request.headers.end(), "Title: CI failed for demo on main") != request.headers.end() &&
              std::find(request.headers.begin(), request.headers.end(), "Priority: high") != request.headers.end() &&
              std::find(request.headers.begin(), request.headers.end(), "Click: https://git.example/project/demo/ci/1") != request.headers.end(),
          "ntfy headers");
  target.type = ckgit::NotifyTargetType::kMail;
  target.from = "git@home.example";
  target.to = {"me@home.example", "you@home.example"};
  const auto mail = ckgit::renderNotifyMail(target, {event(NotifyChange::kStarted, ciProblem(), 1)}, "", 2000000000);
  require(mail.starts_with("From: git@home.example\nTo: me@home.example,\n you@home.example\nSubject: CI failed for demo on main\nDate: ") &&
              contains(mail, "\nMessage-ID: <ck-git-hosting.2000000000.1@home.example>\n") && contains(mail, "\nAuto-Submitted: auto-generated\n"),
          "mail: " + mail);
}

// --- notify.ini --------------------------------------------------------------

void testSettings() {
  const auto settings = ckgit::parseNotifySettings(R"(# comment
schema_version=1
[messages]
ci_branches = all
mute_projects = one, two
ignore = backup
remind_hours = 48
waiting_minutes = 5
log_lines = 10
dashboard_url = https://git.example/

[target phone]
type = ntfy
url = https://ntfy.example/secret-topic
token = tk_secret

[target desk]
type = command
command = /usr/local/bin/tell
argument = --from
argument = the server

[target post]
type = mail
command = /usr/bin/msmtp
argument = -t
from = git@home.example
to = me@home.example
)");
  require(settings.all_branches && settings.muted.size() == 2 && settings.ignored.contains("backup") && settings.remind_hours == 48 &&
              settings.waiting_minutes == 5 && settings.log_lines == 10 && settings.dashboard_url == "https://git.example" &&
              settings.targets.size() == 3 && settings.targets[0].token == "tk_secret" &&
              settings.targets[1].command == std::vector<std::string>({"/usr/local/bin/tell", "--from", "the server"}) &&
              settings.targets[2].to.size() == 1,
          "the settings are read");
  const auto refused = [](const std::string& text, const std::string& reason) {
    try { static_cast<void>(ckgit::parseNotifySettings(text)); }
    catch (const std::runtime_error& error) {
      const std::string what = error.what();
      require(contains(what, reason), "the reason for \"" + text + "\" is \"" + what + "\"");
      require(!contains(what, "SECRET"), "an error shows a secret: " + what);
      return;
    }
    require(false, "accepted: " + text);
  };
  const std::string head = "schema_version=1\n";
  refused("", "nobody to tell");
  refused("[target a]\n", "schema_version=1");
  refused("schema_version=2\n", "schema_version=1");
  refused(head + "[messages]\n", "nobody to tell");
  refused(head + "https://SECRET\n", "line 2: expected NAME=VALUE");
  refused(head + "url=https://SECRET\n", "line 2");
  refused(head + "[target a]\ntype=slack\nhttps://SECRET=1\n", "line 4");
  refused(head + "[target a]\ntype=slack\nurl=http://user:SECRET@host/\n", "line 4: url must be");
  refused(head + "[target a]\ntype=slack\nurl=https://host/SE CRET\n", "line 4: url must be");
  refused(head + "[target a]\ntype=slack\nurl=ftp://SECRET/\n", "line 4: url must be");
  refused(head + "[target a]\ntype=slack\nurl=https://h/SECRET\ntoken=SECRET\n", "does not have");
  refused(head + "[target a]\ntype=ntfy\nurl=https://h/\ntoken=SEC RET\n", "line 5: token must be");
  refused(head + "[target a]\ntype=slack\n", "line 2: the target a has no url");
  refused(head + "[target a]\n[target b]\n", "line 2: the target a has no type");
  refused(head + "[target a]\ntype=command\ncommand=tell SECRET\n", "absolute path");
  refused(head + "[target a]\ntype=command\nargument=SECRET\n", "after command");
  refused(head + "[target a]\ntype=mail\ncommand=/m\nfrom=a@b\n", "has no to");
  refused(head + "[target a]\ntype=mail\ncommand=/m\nto=SECRET\n", "plain mail address");
  refused(head + "[target A]\n", "a section is");
  refused(head + "[target a]\ntype=slack\nurl=https://h/\n[target a]\n", "another target");
  refused(head + "[messages]\nremind_hours=5\n", "at least 24");
  refused(head + "[messages]\nremind_hours=24\nremind_hours=24\n", "twice");
  refused(head + "[messages]\ncolour=SECRET\n", "unknown setting");
  require(!ckgit::parseNotifyAddress("https://"), "an address has a host");
  const auto v6 = ckgit::parseNotifyAddress("http://[fd00::1]:8080/x?y=1");
  require(v6 && v6->host == "fd00::1" && v6->port == 8080 && v6->ipv6 && !v6->encrypted, "an IPv6 address");
  for (const char* bad : {"https://h:0/", "https://h:99999/", "https://[::1", "https://[::1]80/", "https://h:/", "https://-o/", "https://h#a", "https://h\"/"}) {
    require(!ckgit::parseNotifyAddress(bad), std::string("refused: ") + bad);
  }
}

void testPrivateAddresses() {
  const auto isPrivate = [](const char* text) {
    sockaddr_in v4 {};
    sockaddr_in6 v6 {};
    if (inet_pton(AF_INET, text, &v4.sin_addr) == 1) {
      v4.sin_family = AF_INET;
      return ckgit::isPrivateNetworkAddress(reinterpret_cast<const sockaddr*>(&v4));
    }
    require(inet_pton(AF_INET6, text, &v6.sin6_addr) == 1, std::string("not an address: ") + text);
    v6.sin6_family = AF_INET6;
    return ckgit::isPrivateNetworkAddress(reinterpret_cast<const sockaddr*>(&v6));
  };
  for (const char* address : {"127.0.0.1", "127.9.9.9", "10.0.0.1", "172.16.0.1", "172.31.255.255", "192.168.1.1", "169.254.1.1",
                              "::1", "fd12::1", "fe80::1", "::ffff:192.168.1.1"}) {
    require(isPrivate(address), std::string(address) + " is private");
  }
  for (const char* address : {"8.8.8.8", "172.15.0.1", "172.32.0.1", "192.169.0.1", "11.0.0.1", "0.0.0.0", "100.64.0.1", "::",
                              "2001:db8::1", "fec0::1", "::ffff:8.8.8.8", "::2"}) {
    require(!isPrivate(address), std::string(address) + " is not private");
  }
}

// --- delivery ----------------------------------------------------------------

// A web server on this machine that keeps what it was sent and answers as it
// is told to; an empty answer keeps the connection open and says nothing.
class WebServer {
 public:
  explicit WebServer(std::string answer) : answer_(std::move(answer)) {
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    require(listener_ >= 0 && bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                listen(listener_, 8) == 0 && getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0,
            "could not start the test web server");
    port = ntohs(address.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~WebServer() {
    stop_ = true;
    thread_.join();
    close(listener_);
  }
  std::string request() {
    std::lock_guard lock(mutex_);
    return request_;
  }
  std::string url(const std::string& path = "/topic") const { return "http://127.0.0.1:" + std::to_string(port) + path; }
  int port = 0;
  std::atomic<int> requests{0};
  bool endless = false;

 private:
  bool readable(int descriptor) const {
    while (!stop_) {
      pollfd entry {descriptor, POLLIN, 0};
      if (poll(&entry, 1, 20) > 0) return true;
    }
    return false;
  }
  void serve() {
    while (readable(listener_)) {
      const int connection = accept(listener_, nullptr, nullptr);
      if (connection < 0) continue;
#ifdef __APPLE__
      int enabled = 1;
      setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
      std::string text;
      char buffer[4096];
      while (readable(connection)) {
        const auto received = recv(connection, buffer, sizeof(buffer), 0);
        if (received <= 0) break;
        text.append(buffer, static_cast<std::size_t>(received));
        const auto end = text.find("\r\n\r\n");
        const auto length = text.find("Content-Length: ");
        if (end != std::string::npos && length != std::string::npos &&
            text.size() >= end + 4 + std::stoul(text.substr(length + 16))) break;
      }
      { std::lock_guard lock(mutex_); request_ = text; }
      ++requests;
      if (answer_.empty()) {
        // Until the client gives up or the test ends.
        while (readable(connection) && recv(connection, buffer, sizeof(buffer), 0) > 0) {}
      } else {
        send(answer_, connection);
        const std::string more(16384, 'x');
        while (endless && !stop_ && send(more, connection)) {}
      }
      close(connection);
    }
  }
  static bool send(const std::string& text, int connection) {
#ifdef MSG_NOSIGNAL
    return ::send(connection, text.data(), text.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(text.size());
#else
    return ::send(connection, text.data(), text.size(), 0) == static_cast<ssize_t>(text.size());
#endif
  }
  std::string answer_, request_;
  std::mutex mutex_;
  int listener_ = -1;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

ckgit::NotifyTarget webTarget(const std::string& url, ckgit::NotifyTargetType type = ckgit::NotifyTargetType::kNtfy) {
  ckgit::NotifyTarget target;
  target.name = "web";
  target.type = type;
  target.address = *ckgit::parseNotifyAddress(url);
  return target;
}

const std::vector<NotifyEvent>& sample() {
  static const std::vector<NotifyEvent> events = {event(NotifyChange::kStarted, ciProblem(), 1)};
  return events;
}

void testWebDelivery() {
  Fixture fixture;
  ckgit::StopSignal stop;
  ckgit::NotifySendOptions options;
  options.state_root = fixture.state;
  {
    WebServer server("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    auto target = webTarget(server.url("/topic?a=1&b=[2]"));
    target.token = "tk_\\quoted\"secret";
    require(ckgit::sendNotifyMessage(target, sample(), options, stop).end == OutboxEnd::kDone, "delivered");
    const auto request = server.request();
    require(request.starts_with("POST /topic?a=1&b=[2] HTTP/1.1\r\n") && contains(request, "\r\nTitle: CI failed for demo on main\r\n") &&
                contains(request, "\r\nAuthorization: Bearer tk_\\quoted\"secret\r\n") &&
                contains(request, "\r\n\r\nJob build, step unit tests\nSince "),
            "the request arrives as it should: " + request);
    target = webTarget("http://localhost:" + std::to_string(server.port) + "/", ckgit::NotifyTargetType::kJson);
    require(ckgit::sendNotifyMessage(target, sample(), options, stop).end == OutboxEnd::kDone &&
                contains(server.request(), "\r\nContent-Type: application/json\r\n") &&
                contains(server.request(), "\r\n\r\n{\"schema_version\":1,"),
            "JSON to a name that is this machine");
  }
  const auto answer = [&](const std::string& text, std::chrono::seconds limit = std::chrono::seconds(10)) {
    WebServer server(text);
    options.time_limit = limit;
    const auto outcome = ckgit::sendNotifyMessage(webTarget(server.url("/SECRET")), sample(), options, stop);
    require(!contains(outcome.reason, "SECRET") && !contains(outcome.reason, "127.0.0.1"), "a reason shows an address: " + outcome.reason);
    return outcome;
  };
  auto outcome = answer("HTTP/1.1 503 Busy\r\nRetry-After: 77\r\nContent-Length: 0\r\n\r\n");
  require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "503"), "a busy server is tried again: " + outcome.reason);
  outcome = answer("HTTP/1.1 403 No SECRET\r\nContent-Length: 6\r\n\r\nSECRET");
  require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "refused") && outcome.retry_after >= std::chrono::minutes(30),
          "a refusal is not hammered: " + outcome.reason);
  outcome = answer("", std::chrono::seconds(1));
  require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "in time"), "a silent server ends after the limit: " + outcome.reason);
  outcome = answer("this is not HTTP\r\n\r\n");
  require(outcome.end == OutboxEnd::kRetry, "nonsense is a failure");
  {
    WebServer other("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    outcome = answer("HTTP/1.1 307 There\r\nLocation: " + other.url() + "\r\nContent-Length: 0\r\n\r\n");
    require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "redirect") && other.requests == 0,
            "a redirect is not followed: " + outcome.reason);
  }
  {
    WebServer server("HTTP/1.1 200 OK\r\n\r\n");
    server.endless = true;
    options.time_limit = std::chrono::seconds(2);
    const auto before = std::chrono::steady_clock::now();
    static_cast<void>(ckgit::sendNotifyMessage(webTarget(server.url()), sample(), options, stop));
    require(std::chrono::steady_clock::now() - before < std::chrono::seconds(8), "an endless answer ends");
  }
  {
    int port = 0;
    { WebServer gone("x"); port = gone.port; }
    outcome = ckgit::sendNotifyMessage(webTarget("http://127.0.0.1:" + std::to_string(port) + "/SECRET"), sample(), options, stop);
    require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "no connection"), "nobody there: " + outcome.reason);
  }
  outcome = ckgit::sendNotifyMessage(webTarget("http://192.0.2.1/SECRET"), sample(), options, stop);
  require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "https://") && !contains(outcome.reason, "192.0.2.1"),
          "a public address without encryption is refused before it is contacted: " + outcome.reason);
  {
    WebServer server("");
    std::thread stopper([&] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); stop.request(); });
    options.time_limit = std::chrono::seconds(30);
    const auto before = std::chrono::steady_clock::now();
    outcome = ckgit::sendNotifyMessage(webTarget(server.url()), sample(), options, stop);
    stopper.join();
    require(outcome.end == OutboxEnd::kInterrupted && std::chrono::steady_clock::now() - before < std::chrono::seconds(5),
            "a stop of the service does not wait for a slow target");
  }
}

// Whatever other users can see of a process are its arguments.
void testSecretsStayOutOfArguments() {
  Fixture fixture;
  ckgit::StopSignal stop;
  ckgit::NotifySendOptions options;
  options.state_root = fixture.state;
  options.curl = fixture.script("curl", "printf '%s\\n' \"$@\" >'" + (fixture.root / "arguments").string() + "'\ncat >'" +
                                            (fixture.root / "input").string() + "'\nprintf '200 '\n").string();
  auto target = webTarget("https://hooks.example/SECRET-PATH");
  target.token = "SECRET-TOKEN";
  require(ckgit::sendNotifyMessage(target, sample(), options, stop).end == OutboxEnd::kDone, "the stand-in for curl ran");
  require(fixture.read("arguments") == "--disable\n--silent\n--config\n-\n", "curl has no telling argument: " + fixture.read("arguments"));
  const auto input = fixture.read("input");
  require(contains(input, "url = \"https://hooks.example/SECRET-PATH\"") && contains(input, "Bearer SECRET-TOKEN") &&
              contains(input, "proto = \"=https\"") && contains(input, "no-location"),
          "it learns the rest from its input");
}

// The message has arrived when curl has ended well. That something else still
// has its output open must not look like a missing answer, because then the
// message would be sent again.
void testOutputHeldOpen() {
  Fixture fixture;
  ckgit::StopSignal stop;
  ckgit::NotifySendOptions options;
  options.state_root = fixture.state;
  options.time_limit = std::chrono::seconds(1);
  options.curl = fixture.script("curl", "cat >/dev/null\nsleep 30 &\nprintf '200 '\n").string();
  auto outcome = ckgit::sendNotifyMessage(webTarget("https://hooks.example/"), sample(), options, stop);
  require(outcome.end == OutboxEnd::kDone, "curl ended with an answer: " + outcome.reason);

  options.time_limit = std::chrono::seconds(4);
  ckgit::NotifyTarget target;
  target.name = "desk";
  target.type = ckgit::NotifyTargetType::kCommand;
  target.command = {fixture.script("tell", "{ sleep 6; echo done >'" + (fixture.root / "delivered").string() + "'; } &\n").string()};
  outcome = ckgit::sendNotifyMessage(target, sample(), options, stop);
  require(outcome.end == OutboxEnd::kDone, "a program that goes on in the background has succeeded: " + outcome.reason);
  for (int count = 0; count < 3000 && !fs::exists(fixture.root / "delivered"); ++count) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  require(fs::exists(fixture.root / "delivered"), "what it left running may finish");
}

void testProgramDelivery() {
  Fixture fixture;
  ckgit::StopSignal stop;
  ckgit::NotifySendOptions options;
  options.state_root = fixture.state;
  ckgit::NotifyTarget target;
  target.name = "desk";
  target.type = ckgit::NotifyTargetType::kCommand;
  const auto run = [&](const std::string& body, std::vector<std::string> arguments = {}) {
    target.command = {fixture.script("tell", body).string()};
    target.command.insert(target.command.end(), arguments.begin(), arguments.end());
    return ckgit::sendNotifyMessage(target, sample(), options, stop);
  };
  const auto out = "'" + (fixture.root / "out").string() + "'";
  require(run("{ printf '%s|' \"$@\"; cat /dev/stdin; } >" + out + "\n", {"$(id)", "a b", "SECRET"}).end == OutboxEnd::kDone,
          "the program ran");
  require(fixture.read("out").starts_with("$(id)|a b|SECRET|{\"schema_version\":1,\"source\":\"ck-git-hosting\",\"title\":\"CI failed for demo on main\""),
          "arguments as they are, no shell, and the message on standard input: " + fixture.read("out"));
  auto outcome = run("echo SECRET >&2; exit 7\n", {"SECRET"});
  require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "status 7") && !contains(outcome.reason, "SECRET"),
          "a failing program: " + outcome.reason);
  require(run("exec 0<&-; head -c 3000000 /dev/zero\n").end == OutboxEnd::kDone, "one that reads nothing and writes a lot");
  options.time_limit = std::chrono::seconds(1);
  outcome = run("sleep 60 & wait\n");
  require(outcome.end == OutboxEnd::kRetry && contains(outcome.reason, "within 1 seconds"), "one that hangs: " + outcome.reason);
  target.command = {"/nonexistent/SECRET"};
  outcome = ckgit::sendNotifyMessage(target, sample(), options, stop);
  require(outcome.end == OutboxEnd::kRetry && !contains(outcome.reason, "SECRET"), "one that does not exist: " + outcome.reason);
  target.type = ckgit::NotifyTargetType::kMail;
  target.from = "git@home.example";
  target.to = {"me@home.example"};
  options.time_limit = std::chrono::seconds(10);
  require(run("cat >" + out + "\n", {"-t"}).end == OutboxEnd::kDone && fixture.read("out").starts_with("From: git@home.example\nTo: me@home.example\n"),
          "a mail for the local mail program");
  require(fs::is_empty(fixture.state / "outbox/messages/sending"), "no message is left behind");
}

// --- the server's state ------------------------------------------------------

struct Ci {
  explicit Ci(const Fixture& fixture_) : fixture(fixture_) {}
  void project(const std::string& name) const {
    fs::create_directories(fixture.repos / (name + ".git"));
    std::ofstream(fixture.repos / (name + ".git") / "HEAD") << "ref: refs/heads/main\n";
    ckgit::setProjectCiEnabled(fixture.state, name, true);
  }
  std::string run(const std::string& project, const std::string& ref, ckgit::CiRunStatus status) {
    ckgit::CiRunRecord record;
    char id[64];
    std::snprintf(id, sizeof(id), "%020d-abcdef01", ++number);
    record.run_id = id;
    record.project_name = project;
    record.ref = ref;
    record.commit_id = std::string(40, 'a');
    record.status = status;
    record.started_epoch_seconds = 1000;
    record.finished_epoch_seconds = 1100;
    record.detail = "step 'unit tests' exited 1 in /home/secret";
    record.steps = {{"prepare", 0, false, false}, {"unit tests", status == ckgit::CiRunStatus::Failure ? 1 : 0, false, false}};
    ckgit::writeCiRunRecord(fixture.state, record);
    return id;
  }
  const Fixture& fixture;
  int number = 100;
};

void testCiObservation() {
  using Status = ckgit::CiRunStatus;
  Fixture fixture;
  Ci ci(fixture);
  ci.project("demo");
  ckgit::NotifySettings settings;
  NotifyState known;
  const auto look = [&] {
    NotifyObservation observation;
    ckgit::observeNotifyCi(fixture.state, fixture.repos, settings, known, 2000, observation);
    std::string text;
    for (const auto& one : observation.problems) text += one.title + ";";
    for (const auto& one : observation.forgotten) text += "gone " + one + ";";
    known.entries.clear();
    for (const auto& one : observation.problems) {
      known.entries[one.key].problem = one;
      known.entries[one.key].told = 1;
    }
    return text;
  };
  expect(look(), "", "no run, no problem");
  ci.run("demo", "refs/heads/main", Status::Success);
  const auto failed = ci.run("demo", "refs/heads/main", Status::Failure);
  expect(look(), "CI failed for demo on main;", "the default branch counts");
  const auto& problem = known.entries.begin()->second.problem;
  require(problem.step == "unit tests" && problem.detail == "Step unit tests" && problem.page == "/project/demo/ci/" + failed &&
              problem.since == 1100 && problem.immediate && problem.log.empty(),
          "the failing step is named, and nothing of the record's detail: " + problem.detail);
  ci.run("demo", "refs/heads/main", Status::Cancelled);
  ci.run("demo", "refs/heads/main", Status::Running);
  ci.run("demo", "refs/heads/main", Status::Skipped);
  expect(look(), "CI failed for demo on main;", "a run that was cancelled, skipped or goes on decides nothing");
  ci.run("demo", "refs/heads/feature", Status::Failure);
  ci.run("demo", "refs/tags/v1", Status::Failure);
  expect(look(), "CI failed for demo, tag v1;CI failed for demo on main;", "tags count, other branches do not");
  // The failed run is cleaned up; that is no success.
  fs::remove_all(fixture.state / "ci/runs/demo" / failed);
  fs::remove_all(fixture.state / "ci/runs/demo/00000000000000000101-abcdef01");
  expect(look(), "CI failed for demo, tag v1;CI failed for demo on main;", "a failure outlives its run");
  ci.run("demo", "refs/heads/main", Status::Success);
  ci.run("demo", "refs/tags/v2", Status::Success);
  expect(look(), "", "a success ends it");
  ci.run("demo", "refs/heads/main", Status::Timeout);
  expect(look(), "CI failed for demo on main;", "out of time is a failure");
  settings.muted = {"demo"};
  expect(look(), "gone ci:demo:refs/heads/main;", "a muted project is dropped");
  settings.muted.clear();
  expect(look(), "CI failed for demo on main;", "and back");
  ckgit::setProjectCiEnabled(fixture.state, "demo", false);
  expect(look(), "gone ci:demo:refs/heads/main;", "CI switched off");
  ckgit::setProjectCiEnabled(fixture.state, "demo", true);
  static_cast<void>(look());
  std::ofstream(fixture.repos / "demo.git/HEAD") << "ref: refs/heads/other\n";
  expect(look(), "gone ci:demo:refs/heads/main;", "another default branch");
  fs::remove_all(fixture.repos / "demo.git");
  expect(look(), "", "a project that is gone");
}

// Why CI does not get on, from the same source as `ckgit ci` and the dashboard.
void testCiHealth() {
  constexpr std::uint64_t queued = 1790000000;  // when the lab queues its runs
  constexpr char windows[] =
      "version: 2\non: { branches: [main] }\njobs:\n"
      "  - name: win\n    runs_on: [windows, x64]\n    steps:\n      - run: [make]\n";
  cilab::Lab lab;
  ckgit::NotifySettings settings;
  const auto look = [&](std::uint64_t now) {
    NotifyObservation observation;
    ckgit::observeNotifyCi(lab.state, lab.repositories, settings, {}, now, observation);
    std::string text;
    for (const auto& one : observation.problems) {
      text += one.kind + ": " + one.title + (one.detail.empty() ? "" : " (" + one.detail + ")") + ";";
      require(!one.immediate || one.kind == "ci-failed", "what may pass by itself has to last");
    }
    return text;
  };
  const auto runner = [&](bool enabled, std::uint64_t seen) {
    ckgit::CiRunnerRecord record;
    record.name = "winbox";
    record.labels = {"windows", "x64"};
    record.enabled = enabled;
    record.last_seen_epoch_seconds = seen;
    ckgit::writeCiRunnerRecord(lab.state, record);
  };

  lab.push(lab.commit(windows));
  expect(look(queued + 3599), "", "a run may wait for a while");
  expect(look(queued + 3600), "ci-waiting: A CI run of demo has waited for more than 60 minutes "
                              "(Job win: no runner has the labels it asks for);", "then it is told, and why");
  lab.push(lab.commit(windows));
  const auto one = look(queued + 7200);
  require(one.find("ci-waiting") == one.rfind("ci-waiting"), "several waiting runs of a project are one problem: " + one);
  settings.waiting_minutes = 0;
  expect(look(queued + 7200), "", "it can be switched off");
  settings.waiting_minutes = 60;

  runner(true, queued - 1000);
  const auto away = look(queued + 7200);
  require(away.starts_with("runner-offline: The CI runner winbox is not available, and ") &&
              !contains(away, "runners that could do it"),
          "the runner that is away is the problem, not each run behind it: " + away);
  settings.ignored = {"runner-offline"};
  require(contains(look(queued + 7200), "(Job win: "), "without that kind the waiting run is told");
  settings.ignored = {};
  runner(true, static_cast<std::uint64_t>(std::time(nullptr)));
  require(!contains(look(queued + 7200), "runner-offline"), "it is back");

  // It takes the job and is never heard of again.
  auto claim = lab.claim("winbox", {"windows", "x64"});
  require(claim.has_value(), "the runner takes the job");
  require(!contains(look(queued + 60), "ci-stuck"), "a job that runs is no problem");
  lab.setField(lab.ci("leases") / (claim->job.job_id + ".ini"), "expires_epoch", std::to_string(queued));
  require(contains(look(queued + 60), "ci-stuck: A CI run of demo is stuck (Job win: The CI runner winbox no longer reports);"),
          "a silent runner is told: " + look(queued + 60));
  settings.muted = {"demo"};
  require(!contains(look(queued + 7200), "demo"), "a muted project is silent about all of this");
  settings.muted = {};

  cilab::writePrivate(lab.ci("spool") / (ckgit::generateCiId() + ".ini"), "not a job\n");
  static_cast<void>(lab.claim());
  require(contains(look(queued + 60), "damaged-ci-records: Damaged CI records were set aside;"), "damage is told");
  // The doctor finds the same, and each of it reaches the owner once.
  ckgit::ServerDoctorOptions options;
  options.repo_root = lab.repositories;
  options.state_root = lab.state;
  const auto report = ckgit::runServerDoctor(options);
  std::string findings;
  for (const auto& check : report.checks) {
    if (check.id.starts_with("ci.") && check.severity != ckgit::DoctorSeverity::Ok) findings += check.id + ";";
  }
  expect(findings, "ci.leases;ci.waiting;ci.records;", "the doctor's view of the CI");
  for (const auto& problem : ckgit::notifyProblemsOfDoctor(report, settings)) {
    require(!problem.kind.starts_with("ci"), "the doctor's view is not told a second time");
  }

  // The jobs passed, and their results cannot be put where they belong.
  cilab::Lab other;
  other.push(other.commit(cilab::kTwoJobs));
  other.finish(*other.claim(), ckgit::CiRunStatus::Success, "one", false);
  other.finish(*other.claim(), ckgit::CiRunStatus::Success, "two", false);
  fs::rename(other.repository(), other.repositories / "moved");
  ckgit::recoverCiWorkflowResults(other.policy("unused"), other.repositories);
  fs::rename(other.repositories / "moved", other.repository());
  NotifyObservation observation;
  ckgit::observeNotifyCi(other.state, other.repositories, settings, {}, queued, observation);
  require(observation.problems.size() == 1 && observation.problems[0].kind == "ci-publish" &&
              observation.problems[0].title == "The results of a CI run of demo could not be published",
          "a failed publication is told");
}

// Behind a run with a problem that is told, the later runs of its branch are no
// news; behind a run that simply takes long they are.
void testCiRunsBehindOthers() {
  const auto workflow = [](const std::string& job, const std::string& labels) {
    return "version: 2\non: { branches: [main, topic] }\njobs:\n  - name: " + job + "\n" + labels +
           "    steps:\n      - run: [make]\n";
  };
  cilab::Lab lab;
  ckgit::CiRunnerRecord record;
  record.name = "winbox";
  record.labels = {"windows"};
  record.enabled = true;
  record.last_seen_epoch_seconds = 1780000000;
  ckgit::writeCiRunnerRecord(lab.state, record);
  const auto look = [&] {
    NotifyObservation observation;
    ckgit::observeNotifyCi(lab.state, lab.repositories, {}, {}, 1790007200, observation);
    std::vector<std::string> found;
    for (const auto& one : observation.problems) found.push_back(one.kind + ": " + one.detail);
    return found;
  };
  const auto windows = workflow("win", "    runs_on: [windows]\n");
  lab.push(lab.commit(windows));
  lab.push(lab.commit(windows));
  auto found = look();
  require(found.size() == 1 && found[0].starts_with("runner-offline: "),
          "the second run waits for the first, and that one for the runner");
  const auto linux = workflow("lin", "");
  lab.push(lab.commit(linux, "demo", "topic"), "refs/heads/topic");
  require(lab.claim().has_value(), "the run on the other branch is taken");
  lab.push(lab.commit(linux, "demo", "topic"), "refs/heads/topic");
  found = look();
  std::sort(found.begin(), found.end());
  require(found.size() == 2 && found[0] == "ci-waiting: Reason: an earlier run of the same branch is not over",
          "a run behind one that takes long is told: " + (found.empty() ? std::string("nothing") : found[0]));
}

// A failed workflow names its job and step; a repeated old run says nothing new
// about the branch.
void testCiFailureOfWorkflow() {
  cilab::Lab lab;
  ckgit::NotifySettings settings;
  settings.log_lines = 2;
  const auto look = [&] {
    NotifyObservation observation;
    ckgit::observeNotifyCi(lab.state, lab.repositories, settings, {}, 1790000100, observation);
    return observation.problems;
  };
  const auto fail = [&](const ckgit::CiClaim& claim) {
    auto record = lab.runningRecord(claim);
    record.steps = {{"compile", 0, false, false}, {"tests", 7, false, false}};
    record.status = ckgit::CiRunStatus::Failure;
    record.detail = "in /home/secret";
    record.finished_epoch_seconds = record.started_epoch_seconds + 5;
    const auto steps = lab.runDirectory(record.run_id) / "steps";
    fs::create_directory(steps);
    fs::permissions(steps, fs::perms::owner_all);
    cilab::writePrivate(steps / "1.log", "one\n\x1b[31mtwo\x1b[0m\nthree\n");
    ckgit::writeCiRunRecord(lab.state, record);
    ckgit::finalizeCiParentForChild(lab.policy(), claim.job);
    ckgit::releaseCiClaim(lab.state, claim.job.job_id, claim.lease.token);
  };
  const auto commit = lab.commit(cilab::kTwoJobs);
  const auto first = lab.push(commit);
  for (int count = 0; count < 2; ++count) {
    const auto claim = lab.claim();
    require(claim.has_value(), "a job is claimed");
    if (claim->job.workflow_job == "mac") fail(*claim); else lab.finish(*claim);
  }
  auto problems = look();
  require(problems.size() == 1 && problems[0].job == "mac" && problems[0].step == "tests" &&
              problems[0].detail == "Job mac, step tests" && problems[0].page == "/project/demo/ci/" + first,
          "the failed job and its step are named");
  require(problems[0].log == "two\nthree", "log lines only because they were asked for: " + problems[0].log);
  settings.log_lines = 0;
  require(look()[0].log.empty(), "and not without that");

  const auto second = lab.push(commit);
  for (int count = 0; count < 2; ++count) fail(*lab.claim());
  problems = look();
  require(problems.size() == 1 && problems[0].page == "/project/demo/ci/" + second &&
              contains(problems[0].detail, "Jobs ") && contains(problems[0].detail, ": step tests)"),
          "two failed jobs: " + problems[0].detail);
  lab.push(commit);
  lab.finishAll();
  require(look().empty(), "the newest run passed");
  // Somebody repeats the first run, and it fails again.
  auto repeated = lab.run(second);
  repeated.run_id = ckgit::generateCiId();
  repeated.rerun_of = first;
  repeated.steps = {{"tests", 7, false, false}};
  ckgit::writeCiRunRecord(lab.state, repeated);
  require(look().empty(), "an old commit that fails again does not make the branch fail");
}

void testDoctorProblems() {
  ckgit::ServerDoctorReport report;
  const auto add = [&](const std::string& id, ckgit::DoctorSeverity severity, const std::string& project = {}) {
    ckgit::ServerDoctorCheck check;
    check.id = id;
    check.severity = severity;
    check.message = "/srv/SECRET/file is broken";
    check.project = project;
    report.checks.push_back(check);
  };
  add("disk.repo_root", ckgit::DoctorSeverity::Warn);
  add("disk.state_root", ckgit::DoctorSeverity::Error);
  add("clock", ckgit::DoctorSeverity::Ok);
  add("integrity", ckgit::DoctorSeverity::Error, "demo");
  add("something.new", ckgit::DoctorSeverity::Warn);
  add("backup", ckgit::DoctorSeverity::Warn);
  ckgit::NotifySettings settings;
  settings.ignored = {"backup"};
  const auto problems = ckgit::notifyProblemsOfDoctor(report, settings);
  require(problems.size() == 3, "one full disk is one problem, and what is fine or ignored is none");
  for (const auto& one : problems) {
    require(!contains(one.title + one.detail, "SECRET"), "a message has no path");
    if (one.kind == "disk") require(one.error, "the worst finding counts");
    require(one.kind != "integrity", "damage is not told as a check that was missed");
    if (one.kind == "damaged-repository") require(one.project == "demo" && contains(one.title, "damage in a repository (demo)"), "the project is named");
    if (one.kind == "something.new") require(contains(one.title, "something.new"), "an unknown check is named");
  }
}

ckgit::NotifyMonitorOptions monitorOptions(const Fixture& fixture, std::uint64_t& now, std::vector<std::string>& findings) {
  ckgit::NotifyMonitorOptions options;
  options.state_root = fixture.state;
  options.repo_root = fixture.repos;
  options.clock = [&now] { return now; };
  options.doctor = [&findings] {
    ckgit::ServerDoctorReport report;
    for (const auto& id : findings) {
      report.checks.emplace_back().id = id;
      report.checks.back().severity = ckgit::DoctorSeverity::Error;
    }
    return report;
  };
  return options;
}

std::vector<NotifyEvent> waitingEvents(const fs::path& state, const std::string& target) {
  for (const auto& record : ckgit::readOutboxStatus(state, "messages").waiting) {
    if (record.key == target) return ckgit::parseNotifyEvents(record.payload);
  }
  return {};
}

void testMonitor() {
  Fixture fixture;
  Ci ci(fixture);
  ci.project("demo");
  ci.run("demo", "refs/heads/main", ckgit::CiRunStatus::Success);
  const std::string targets = "[target a]\ntype=command\ncommand=/bin/cat\n[target b]\ntype=command\ncommand=/bin/cat\n";
  std::uint64_t now = 2000000000;
  std::vector<std::string> findings;
  ckgit::NotifyMonitor monitor(monitorOptions(fixture, now, findings));
  require(monitor.look() == std::chrono::seconds(300) && !fs::exists(fixture.state / "outbox"), "without a file nothing happens");
  fixture.settings(targets);
  require(monitor.look() == std::chrono::seconds(600), "the next look is after ten minutes");
  ci.run("demo", "refs/heads/main", ckgit::CiRunStatus::Failure);
  now += 60;
  require(monitor.look() == std::chrono::seconds(540), "a look because a job ended does not move the next one");
  require(waitingEvents(fixture.state, "a").size() == 1 && waitingEvents(fixture.state, "b").size() == 1, "both targets are told");
  findings = {"disk.repo_root"};
  now += 540;
  require(monitor.look() == std::chrono::seconds(120), "a finding is confirmed soon");
  now += 120;
  static_cast<void>(monitor.look());
  require(waitingEvents(fixture.state, "a").size() == 2, "what a target has not received yet is joined");
  // The disk with the repositories is gone: that is told, although nobody can
  // say any more how the CI is, and the failed run is not taken as repaired.
  fs::rename(fixture.repos, fixture.root / "elsewhere");
  findings = {"disk.repo_root", "repo_root"};
  now += 600;
  static_cast<void>(monitor.look());
  now += 120;
  static_cast<void>(monitor.look());
  std::set<std::string> kinds;
  for (const auto& one : waitingEvents(fixture.state, "a")) {
    require(one.change == NotifyChange::kStarted, "nothing is over");
    kinds.insert(one.problem.kind);
  }
  require(kinds == std::set<std::string>({"ci-failed", "ci-state", "disk", "repositories"}), "all of it is told");
  fs::rename(fixture.root / "elsewhere", fixture.repos);
  findings = {"disk.repo_root"};
  for (const std::uint64_t pause : {600, 900}) {
    now += pause;
    static_cast<void>(monitor.look());
  }
  // A broken file stops everything and changes nothing.
  fixture.settings("nonsense");
  static_cast<void>(monitor.look());
  auto checks = ckgit::notifyDoctorChecks(fixture.state, now);
  require(checks.size() == 1 && checks[0].severity == ckgit::DoctorSeverity::Error && contains(checks[0].message, "line 2"),
          "the doctor says what is wrong with the file");
  fixture.settings("[target a]\ntype=command\ncommand=/bin/cat\n");
  static_cast<void>(monitor.look());
  require(waitingEvents(fixture.state, "b").empty(), "a target that is gone leaves nothing behind");
  // The memory of the monitor is damaged: said once more, and nothing blocks.
  const auto path = fixture.state / "outbox/monitor/state.txt";
  std::ofstream(path, std::ios::app) << "x";
  now += 600;
  static_cast<void>(monitor.look());
  now += 120;
  static_cast<void>(monitor.look());
  std::multiset<std::string> anew;
  for (const auto& one : waitingEvents(fixture.state, "a")) {
    if (one.change != NotifyChange::kOver) anew.insert(std::string(ckgit::notifyChangeName(one.change)) + " " + one.problem.kind);
  }
  require(anew == std::multiset<std::string>({"existing ci-failed", "existing disk"}),
          "the problems that exist are told anew, once each");
}

void testMonitorCrashes() {
  // Whatever moment the process ends at: after the next start the message is
  // in the queue, once.
  for (int point = 1;; ++point) {
    require(point < 100, "the look never completes");
    Fixture fixture;
    Ci ci(fixture);
    ci.project("demo");
    fixture.settings("[target a]\ntype=command\ncommand=/bin/cat\n[target b]\ntype=command\ncommand=/bin/cat\n");
    std::uint64_t now = 2000000000;
    std::vector<std::string> findings;
    static_cast<void>(ckgit::NotifyMonitor(monitorOptions(fixture, now, findings)).look());
    ci.run("demo", "refs/heads/main", ckgit::CiRunStatus::Failure);
    now += 60;
    const pid_t child = fork();
    require(child >= 0, "fork failed");
    if (child == 0) {
      int changes = 0;
      ckgit::setPrivateStoreChangeHook([&](const std::string&) { if (++changes == point) _exit(9); });
      try { static_cast<void>(ckgit::NotifyMonitor(monitorOptions(fixture, now, findings)).look()); } catch (...) { _exit(1); }
      _exit(0);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {}
    require(WIFEXITED(status) && WEXITSTATUS(status) != 1, "the look failed by itself");
    now += 60;
    static_cast<void>(ckgit::NotifyMonitor(monitorOptions(fixture, now, findings)).look());
    for (const char* target : {"a", "b"}) {
      const auto events = waitingEvents(fixture.state, target);
      require(events.size() == 1 && events[0].change == NotifyChange::kStarted,
              "ended before change " + std::to_string(point) + ": the message is queued once");
    }
    now += 3600;
    static_cast<void>(ckgit::NotifyMonitor(monitorOptions(fixture, now, findings)).look());
    require(waitingEvents(fixture.state, "a").size() == 1, "and not again later");
    if (WEXITSTATUS(status) == 0) {
      require(point > 5, "the look changed the disk");
      break;
    }
  }
}

void testServiceAndTestMessage() {
  Fixture fixture;
  const auto out = (fixture.root / "out").string();
  const auto good = fixture.script("good", "cat >>'" + out + "'\n").string();
  const auto bad = fixture.script("bad", "exit 3\n").string();
  std::ostringstream text, errors;
  require(!ckgit::sendNotifyTest({fixture.state, {}}, text, errors) && contains(errors.str(), "Messages are off"), "off");
  fixture.settings("[target good]\ntype=command\ncommand=" + good + "\n[target bad]\ntype=command\ncommand=" + bad + "\n");
  errors.str("");
  require(!ckgit::sendNotifyTest({fixture.state, {}}, text, errors) && contains(errors.str(), "not running"), "no service");
  auto checks = ckgit::notifyDoctorChecks(fixture.state, 1);
  require(checks.size() == 1 && contains(checks[0].message, "not running"), "the doctor says so");
  ckgit::StopSignal stop;
  std::uint64_t now = 2000000000;
  std::vector<std::string> findings;
  ckgit::OutboxParts parts;
  ckgit::addNotifyParts(parts, monitorOptions(fixture, now, findings));
  require(parts.lanes.size() == 1 && parts.jobs.size() == 1, "both parts of the service");
  std::thread service([&] { ckgit::runOutbox(fixture.state, std::move(parts), stop, false); });
  try {
    for (int count = 0; count < 500 && !ckgit::readNotifyStatus(fixture.state).service_running; ++count) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    text.str("");
    require(!ckgit::sendNotifyTest({fixture.state, {}}, text, errors), "one of two fails");
    require(contains(text.str(), "good: delivered\n") && contains(text.str(), "bad: failed: its command ended with status 3\n"),
            "a line for each target: " + text.str());
    text.str("");
    require(ckgit::sendNotifyTest({fixture.state, "good"}, text, errors) && text.str() == "good: delivered\n", "one target");
    require(contains(fixture.read("out"), "\"change\":\"test\"") && contains(fixture.read("out"), "Test message from ck-git-hosting"),
            "the message says that it is a test");
    require(!ckgit::sendNotifyTest({fixture.state, "nobody"}, text, errors), "an unknown target");
    const auto status = ckgit::readNotifyStatus(fixture.state);
    require(status.targets.size() == 2 && ckgit::notifyDoctorChecks(fixture.state, 1)[0].severity == ckgit::DoctorSeverity::Ok,
            "a failed test is no lasting trouble");
  } catch (...) {
    stop.request();
    service.join();
    throw;
  }
  stop.request();
  service.join();
}

void testStatus() {
  Fixture fixture;
  ckgit::StopSignal stop;
  fixture.settings("[target bad]\ntype=command\ncommand=/nonexistent\n");
  ckgit::enqueueOutbox(fixture.state, "messages", "bad", ckgit::serializeNotifyEvents(sample()), {ckgit::mergeNotifyPayloads, false, 0});
  std::uint64_t now = 2000000000;
  ckgit::OutboxWorker worker(fixture.state, ckgit::notifyLane(fixture.state), [&] { return now; });
  require(worker.step(stop), "one attempt");
  auto status = ckgit::readNotifyStatus(fixture.state);
  require(status.configured && status.service_running && status.targets.size() == 1 && status.targets[0].failures == 1 &&
              status.targets[0].waiting == 1 && status.targets[0].failing_since_epoch_seconds == now,
          "the status of a target that fails");
  require(ckgit::notifyDoctorChecks(fixture.state, now + 60)[0].severity == ckgit::DoctorSeverity::Ok &&
              ckgit::notifyDoctorChecks(fixture.state, now + 3600)[0].severity == ckgit::DoctorSeverity::Error,
          "a target that fails for longer is a finding of the doctor");
  require(contains(ckgit::renderNotifyStatusText(status, now), "bad (command)\n  last delivered: never\n  failing since ") &&
              contains(ckgit::renderNotifyStatusJson(status), "\"failures\":1,\"last_error\":\"its command does not exist"),
          "both forms of the status");
}

}  // namespace

void testNotify() {
  testStartReminderOver();
  testRestartAndDowntime();
  testFirstStart();
  testTogether();
  testFlapping();
  testClockJumps();
  testForgottenAndReminders();
  testDamagedState();
  testMerging();
  testRendering();
  testTargetFormats();
  testSettings();
  testPrivateAddresses();
  testWebDelivery();
  testSecretsStayOutOfArguments();
  testOutputHeldOpen();
  testProgramDelivery();
  testCiObservation();
  testCiHealth();
  testCiRunsBehindOthers();
  testCiFailureOfWorkflow();
  testDoctorProblems();
  testMonitor();
  testMonitorCrashes();
  testServiceAndTestMessage();
  testStatus();
}
