// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/notify_event.hpp"

namespace ckgit {

// Which problems the owner knows about, and what to tell next.
//
//   - A problem is told once when it starts and once when it is over.
//   - While it lasts, all lasting problems are repeated together once a day.
//   - A measurement (a disk, a service) must fail for two minutes before it is
//     told, so a restart is no problem, and must be good for a quarter of an
//     hour before it is over. A problem that keeps coming back has to stay away
//     twice as long each time.
//   - Whatever is known at the same moment goes into one message.
//   - A target that is new hears of everything that exists in one message.
//
// Everything is decided from the present state of the server and what was told
// before, never from a list of past events: after a long downtime the owner
// hears the difference, not the history.

struct NotifyRules {
  std::uint64_t confirm_seconds = 120;
  std::uint64_t settle_seconds = 900;
  std::uint64_t maximum_settle_seconds = 86400;
  std::uint64_t remind_seconds = 86400;  // 0: never
  std::uint64_t memory_seconds = 86400;  // how long a problem that is over still counts as "back again"
};

struct NotifyEntry {
  NotifyProblem problem;
  std::uint64_t first_seen = 0;
  std::uint64_t told = 0;          // last time it was in a message; 0: never
  std::uint64_t absent_since = 0;  // 0: it is there
  std::uint64_t over = 0;          // when it was told to be over; 0: it is not
  std::uint64_t returned = 0;      // when it last came back
  unsigned returns = 0;            // how often it came back lately
};

struct NotifyTargetEntry {
  std::uint64_t first_seen = 0;
  bool introduced = false;  // has heard of everything that existed
};

// Events on their way into the queues of these targets.
struct NotifyBatch {
  std::vector<std::string> targets;
  std::vector<NotifyEvent> events;
};

struct NotifyState {
  std::uint64_t sequence = 0;
  std::uint64_t reminded = 0;
  std::map<std::string, NotifyEntry> entries;          // by the key of the problem
  std::map<std::string, NotifyTargetEntry> targets;    // by name
  std::vector<NotifyBatch> outgoing;  // written down before they are queued, so a crash loses none
};

struct NotifyObservation {
  std::vector<NotifyProblem> problems;  // everything that is wrong now
  // Problems nobody can say anything about any more (the project or the branch
  // is gone, the owner muted it): dropped without a word.
  std::set<std::string> forgotten;
};

inline constexpr std::size_t kMaximumNotifyEntries = 500;

// Brings the state up to date and puts what has to be told into
// `state.outgoing`. Returns the seconds after which it has to look again, 0
// when nothing but the next regular look is needed.
std::uint64_t updateNotifyState(NotifyState& state, const NotifyObservation& observation,
                                const std::vector<std::string>& targets, const NotifyRules& rules, std::uint64_t now);

std::string serializeNotifyState(const NotifyState& state);
// Throws std::runtime_error when the text is not such a state.
NotifyState parseNotifyState(std::string_view text);

}  // namespace ckgit
