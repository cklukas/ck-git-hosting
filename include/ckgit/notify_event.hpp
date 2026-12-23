// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// What the server tells its owner, and how it reads.
//
// A message leaves the house, often through a service of somebody else. It
// therefore holds only what this struct has room for: what kind of problem,
// which project, branch, job and step, since when. There is no field for a
// path, a commit text or an address, and none may be added for convenience.
struct NotifyProblem {
  std::string key;         // the same as long as it is the same problem
  std::string kind;        // for programs: "ci-failed", "disk", "backup", ...
  bool error = true;       // false: a warning
  std::string title;       // "CI failed for demo on main"
  std::string over_title;  // "CI works again for demo on main"; empty: the title, said to be over
  std::string detail;      // "Job build, step unit tests", or empty
  std::string project;
  std::string branch;
  std::string tag;
  std::string job;
  std::string step;
  std::string page;               // path on the dashboard, "/project/demo/ci/ID", or empty
  std::uint64_t since = 0;        // when it began; 0: when it was first noticed
  std::string log;                // the end of the step's log, only where the owner asked for it
  bool immediate = false;         // a finished fact, not a measurement that can waver
  bool operator==(const NotifyProblem&) const = default;
};

enum class NotifyChange {
  kStarted,
  kExisting,  // it was there before this target was: part of its first message
  kReminder,
  kOver,
  kTest,
};
std::string_view notifyChangeName(NotifyChange change);

struct NotifyEvent {
  NotifyChange change = NotifyChange::kStarted;
  NotifyProblem problem;
  std::uint64_t time = 0;      // when it was noticed
  std::uint64_t sequence = 0;  // grows with every event of this server
  bool operator==(const NotifyEvent&) const = default;
};

// One line of printable, valid text of at most `maximum` bytes.
std::string notifyLine(std::string_view text, std::size_t maximum);

// Fields on lines of their own, texts in hexadecimal. The readers throw
// std::runtime_error for anything the writers would not have written.
std::string serializeNotifyEvents(const std::vector<NotifyEvent>& events);
std::vector<NotifyEvent> parseNotifyEvents(std::string_view text);
void appendNotifyProblem(std::string& out, const NotifyProblem& problem);
// Takes one problem from the front of `text`.
NotifyProblem takeNotifyProblem(std::string_view& text);
void appendNotifyField(std::string& out, std::string_view name, std::string_view text);
void appendNotifyField(std::string& out, std::string_view name, std::uint64_t number);
std::string takeNotifyText(std::string_view& text, std::string_view name);
std::uint64_t takeNotifyNumber(std::string_view& text, std::string_view name);

// The events as work for the outbox. Of far more problems than one record has
// room for only the newest stay.
std::string notifyPayload(std::vector<NotifyEvent> events);

// Joins two undelivered messages for one target. Per problem only the newest
// event stays: a target that was away hears how things are, not every step of
// how they got there. Joining the same message twice changes nothing.
std::string mergeNotifyPayloads(const std::string& older, const std::string& newer);

struct NotifyText {
  std::string title;  // one line
  std::string body;   // lines, without a newline at the end
};
struct NotifyTextOptions {
  std::size_t maximum_bytes = 3500;  // of the body
  std::string dashboard_url;         // without a slash at the end; empty: no links
  // Applied to every text except links: what the receiving side would take for
  // markup.
  std::function<std::string(std::string_view)> escape;
};
NotifyText renderNotifyText(const std::vector<NotifyEvent>& events, const NotifyTextOptions& options);
// "high" for a new error, "low" when everything in it is over, else "default".
std::string_view notifyPriority(const std::vector<NotifyEvent>& events);

// The message for programs, documented in docs/operations/messages.md.
std::string renderNotifyJson(const std::vector<NotifyEvent>& events, const std::string& dashboard_url);
// A string with its quotes.
std::string notifyJsonString(std::string_view text);
// RFC 2047, for a mail or HTTP header; plain ASCII stays as it is.
std::string notifyHeaderText(std::string_view text);
std::string base64Encode(std::string_view bytes);

}  // namespace ckgit
