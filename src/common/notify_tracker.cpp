// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/notify_tracker.hpp"

#include <algorithm>
#include <stdexcept>

#include "ckgit/hash.hpp"

namespace ckgit {
namespace {

constexpr std::string_view kHeader = "schema_version=1\n";

// A time in the future was written before the clock was set back. Taking it for
// now keeps every rule: nothing is told early, and nothing waits for years.
void limitToNow(NotifyState& state, std::uint64_t now) {
  const auto limit = [now](std::uint64_t& time) { time = std::min(time, now); };
  limit(state.reminded);
  for (auto& [key, entry] : state.entries) {
    for (auto* time : {&entry.first_seen, &entry.told, &entry.absent_since, &entry.over, &entry.returned}) limit(*time);
  }
  for (auto& [name, target] : state.targets) limit(target.first_seen);
}

std::uint64_t settleSeconds(const NotifyEntry& entry, const NotifyRules& rules) {
  if (entry.problem.immediate) return 0;
  std::uint64_t seconds = rules.settle_seconds;
  for (unsigned count = 0; count < entry.returns && seconds < rules.maximum_settle_seconds; ++count) seconds *= 2;
  return std::min(seconds, rules.maximum_settle_seconds);
}

void countReturn(NotifyEntry& entry, const NotifyRules& rules, std::uint64_t now) {
  if (entry.returned != 0 && now - entry.returned > rules.memory_seconds) entry.returns = 0;
  entry.returned = now;
  entry.returns = std::min(entry.returns + 1, 32U);
}

bool isOpen(const NotifyEntry& entry) { return entry.over == 0; }

}  // namespace

std::uint64_t updateNotifyState(NotifyState& state, const NotifyObservation& observation,
                                const std::vector<std::string>& targets, const NotifyRules& rules,
                                std::uint64_t now) {
  now = std::max<std::uint64_t>(now, 1);  // 0 means "never" in the state
  limitToNow(state, now);
  std::uint64_t look_again = 0;
  const auto lookIn = [&](std::uint64_t seconds) {
    if (look_again == 0 || seconds < look_again) look_again = std::max<std::uint64_t>(seconds, 1);
  };
  std::vector<NotifyEvent> events;
  const auto tell = [&](NotifyChange change, const NotifyProblem& problem) {
    events.push_back({change, problem, now, ++state.sequence});
  };

  std::set<std::string> present;
  for (const NotifyProblem& problem : observation.problems) {
    present.insert(problem.key);
    auto found = state.entries.find(problem.key);
    if (found == state.entries.end()) {
      if (state.entries.size() >= kMaximumNotifyEntries) continue;
      found = state.entries.emplace(problem.key, NotifyEntry{}).first;
      found->second.first_seen = now;
    } else if (!isOpen(found->second)) {
      countReturn(found->second, rules, now);
      found->second.first_seen = now;
      found->second.told = found->second.over = found->second.absent_since = 0;
      found->second.problem.since = 0;
    } else if (found->second.absent_since != 0) {
      countReturn(found->second, rules, now);
      found->second.absent_since = 0;
    }
    NotifyEntry& entry = found->second;
    const std::uint64_t since = entry.problem.since;
    entry.problem = problem;
    // It began with the first failure, not with the newest one.
    if (since != 0) entry.problem.since = since;
    else if (problem.since == 0 || problem.since > now) entry.problem.since = entry.first_seen;
  }

  for (auto iterator = state.entries.begin(); iterator != state.entries.end();) {
    NotifyEntry& entry = iterator->second;
    bool forget = observation.forgotten.contains(iterator->first);
    if (!forget && !isOpen(entry)) {
      forget = now - entry.over > rules.memory_seconds;
    } else if (!forget && !present.contains(iterator->first)) {
      if (entry.absent_since == 0) entry.absent_since = now;
      if (entry.told == 0) {
        forget = true;  // gone before anybody heard of it
      } else if (const auto settle = settleSeconds(entry, rules); now - entry.absent_since >= settle) {
        tell(NotifyChange::kOver, entry.problem);
        entry.over = now;
        forget = entry.problem.immediate;
      } else {
        lookIn(settle - (now - entry.absent_since));
      }
    }
    iterator = forget ? state.entries.erase(iterator) : std::next(iterator);
  }

  // What starts together is told together: while something may still turn out
  // to be a problem, the others wait for it, but never longer than it takes to
  // be sure.
  const auto confirmedAt = [&](const NotifyEntry& entry) {
    return entry.first_seen + (entry.problem.immediate ? 0 : rules.confirm_seconds);
  };
  bool unsure = false;
  std::uint64_t oldest_untold = now;
  for (const auto& [key, entry] : state.entries) {
    if (!isOpen(entry) || entry.told != 0) continue;
    if (confirmedAt(entry) > now) {
      unsure = true;
      lookIn(confirmedAt(entry) - now);
    } else {
      oldest_untold = std::min(oldest_untold, confirmedAt(entry));
    }
  }
  const bool hold = unsure && now - oldest_untold < rules.confirm_seconds;
  if (!hold) {
    for (auto& [key, entry] : state.entries) {
      if (!isOpen(entry) || entry.told != 0 || confirmedAt(entry) > now) continue;
      tell(NotifyChange::kStarted, entry.problem);
      entry.told = now;
    }
  }

  const auto lasting = [&](const NotifyEntry& entry) {
    return isOpen(entry) && entry.told != 0 && entry.absent_since == 0 && now - entry.told >= rules.remind_seconds;
  };
  if (rules.remind_seconds != 0 && now - state.reminded >= rules.remind_seconds &&
      std::any_of(state.entries.begin(), state.entries.end(), [&](const auto& entry) { return lasting(entry.second); })) {
    for (auto& [key, entry] : state.entries) {
      if (!lasting(entry)) continue;
      tell(NotifyChange::kReminder, entry.problem);
      entry.told = now;
    }
    state.reminded = now;
  }

  std::erase_if(state.targets, [&](const auto& target) {
    return std::find(targets.begin(), targets.end(), target.first) == targets.end();
  });
  std::vector<std::string> known, fresh;
  for (const std::string& name : targets) {
    const auto [target, created] = state.targets.try_emplace(name);
    if (created) target->second.first_seen = now;
    if (target->second.introduced) {
      known.push_back(name);
    } else if (!hold && (!unsure || now - target->second.first_seen >= 5 * rules.confirm_seconds)) {
      fresh.push_back(name);
      target->second.introduced = true;
    }
  }
  if (!known.empty() && !events.empty()) state.outgoing.push_back({known, events});
  if (!fresh.empty()) {
    std::vector<NotifyEvent> existing;
    for (const auto& [key, entry] : state.entries) {
      if (isOpen(entry) && entry.told != 0) existing.push_back({NotifyChange::kExisting, entry.problem, now, ++state.sequence});
    }
    if (!existing.empty()) state.outgoing.push_back({fresh, existing});
  }
  return look_again;
}

std::string serializeNotifyState(const NotifyState& state) {
  std::string body;
  appendNotifyField(body, "sequence", state.sequence);
  appendNotifyField(body, "reminded", state.reminded);
  appendNotifyField(body, "targets", state.targets.size());
  for (const auto& [name, target] : state.targets) {
    appendNotifyField(body, "name", name);
    appendNotifyField(body, "first_seen", target.first_seen);
    appendNotifyField(body, "introduced", target.introduced ? 1 : 0);
  }
  appendNotifyField(body, "entries", state.entries.size());
  for (const auto& [key, entry] : state.entries) {
    appendNotifyField(body, "first_seen", entry.first_seen);
    appendNotifyField(body, "told", entry.told);
    appendNotifyField(body, "absent_since", entry.absent_since);
    appendNotifyField(body, "over", entry.over);
    appendNotifyField(body, "returned", entry.returned);
    appendNotifyField(body, "returns", entry.returns);
    appendNotifyProblem(body, entry.problem);
  }
  appendNotifyField(body, "outgoing", state.outgoing.size());
  for (const NotifyBatch& batch : state.outgoing) {
    appendNotifyField(body, "batch_targets", batch.targets.size());
    for (const std::string& name : batch.targets) appendNotifyField(body, "name", name);
    const std::string events = serializeNotifyEvents(batch.events);
    appendNotifyField(body, "batch_bytes", events.size());
    body += events;
  }
  return std::string(kHeader) + "sha256=" + sha256Hex(body) + "\n" + body;
}

NotifyState parseNotifyState(std::string_view text) {
  if (!text.starts_with(kHeader)) throw std::runtime_error("its version is unknown");
  text.remove_prefix(kHeader.size());
  constexpr std::string_view digest = "sha256=";
  if (!text.starts_with(digest) || text.size() < digest.size() + 65 || text[digest.size() + 64] != '\n') {
    throw std::runtime_error("its checksum is missing");
  }
  const auto expected = text.substr(digest.size(), 64);
  text.remove_prefix(digest.size() + 65);
  if (sha256Hex(text) != expected) throw std::runtime_error("its content does not match its checksum");
  // From here on only a mistake in this program could make it malformed.
  NotifyState state;
  const auto count = [&](std::string_view name) {
    const auto value = takeNotifyNumber(text, name);
    if (value > 100000) throw std::runtime_error("a count is out of range");
    return value;
  };
  state.sequence = takeNotifyNumber(text, "sequence");
  state.reminded = takeNotifyNumber(text, "reminded");
  for (auto left = count("targets"); left != 0; --left) {
    const auto name = takeNotifyText(text, "name");
    NotifyTargetEntry& target = state.targets[name];
    target.first_seen = takeNotifyNumber(text, "first_seen");
    target.introduced = takeNotifyNumber(text, "introduced") != 0;
  }
  for (auto left = count("entries"); left != 0; --left) {
    NotifyEntry entry;
    entry.first_seen = takeNotifyNumber(text, "first_seen");
    entry.told = takeNotifyNumber(text, "told");
    entry.absent_since = takeNotifyNumber(text, "absent_since");
    entry.over = takeNotifyNumber(text, "over");
    entry.returned = takeNotifyNumber(text, "returned");
    entry.returns = static_cast<unsigned>(std::min<std::uint64_t>(takeNotifyNumber(text, "returns"), 32));
    entry.problem = takeNotifyProblem(text);
    const std::string key = entry.problem.key;
    state.entries.emplace(key, std::move(entry));
  }
  for (auto left = count("outgoing"); left != 0; --left) {
    NotifyBatch batch;
    for (auto names = count("batch_targets"); names != 0; --names) batch.targets.push_back(takeNotifyText(text, "name"));
    const auto bytes = takeNotifyNumber(text, "batch_bytes");
    if (bytes > text.size()) throw std::runtime_error("it is cut short");
    batch.events = parseNotifyEvents(text.substr(0, bytes));
    text.remove_prefix(bytes);
    state.outgoing.push_back(std::move(batch));
  }
  if (!text.empty()) throw std::runtime_error("it has more than its fields");
  return state;
}

}  // namespace ckgit
