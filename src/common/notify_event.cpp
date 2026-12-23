// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/notify_event.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <map>
#include <stdexcept>

#include "ckgit/outbox.hpp"
#include "ckgit/text.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumFieldBytes = 4096;
constexpr std::size_t kMaximumEvents = 1000;
// Room for the rest of a record around the events (see outbox.hpp).
constexpr std::size_t kMaximumJoinedBytes = kMaximumOutboxPayloadBytes - 1024;

struct ChangeName { NotifyChange change; std::string_view name; };
constexpr std::array<ChangeName, 5> kChangeNames = {{{NotifyChange::kStarted, "started"},
                                                      {NotifyChange::kExisting, "existing"},
                                                      {NotifyChange::kReminder, "reminder"},
                                                      {NotifyChange::kOver, "over"},
                                                      {NotifyChange::kTest, "test"}}};

std::string localTime(std::uint64_t epoch) {
  const auto time = static_cast<std::time_t>(epoch);
  std::tm fields {};
  char text[64];
  if (localtime_r(&time, &fields) == nullptr || std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M %Z", &fields) == 0) {
    return "an unknown time";
  }
  return text;
}

std::string isoTime(std::uint64_t epoch) {
  const auto time = static_cast<std::time_t>(epoch);
  std::tm fields {};
  char text[64];
  if (gmtime_r(&time, &fields) == nullptr || std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &fields) == 0) return {};
  return text;
}

std::string phrase(const NotifyEvent& event) {
  const NotifyProblem& problem = event.problem;
  switch (event.change) {
    case NotifyChange::kReminder: return "Still: " + problem.title;
    case NotifyChange::kOver: return problem.over_title.empty() ? "Over: " + problem.title : problem.over_title;
    case NotifyChange::kStarted:
    case NotifyChange::kExisting:
    case NotifyChange::kTest: break;
  }
  return problem.title;
}

std::string span(const NotifyEvent& event) {
  const std::uint64_t since = event.problem.since != 0 ? event.problem.since : event.time;
  if (event.change == NotifyChange::kOver) return "from " + localTime(since) + " to " + localTime(event.time);
  return "since " + localTime(since);
}

int rank(const NotifyEvent& event) {
  switch (event.change) {
    case NotifyChange::kTest: return 0;
    case NotifyChange::kStarted:
    case NotifyChange::kExisting: return event.problem.error ? 1 : 2;
    case NotifyChange::kReminder: return event.problem.error ? 3 : 4;
    case NotifyChange::kOver: return 5;
  }
  return 5;
}

std::string counted(std::size_t count, std::string_view one, std::string_view several) {
  return std::to_string(count) + " " + std::string(count == 1 ? one : several);
}

std::string titleOfSeveral(const std::vector<NotifyEvent>& events) {
  std::map<NotifyChange, std::size_t> counts;
  for (const auto& event : events) ++counts[event.change];
  std::string title;
  const auto add = [&](std::size_t count, std::string_view one, std::string_view several) {
    if (count != 0) title += (title.empty() ? "" : ", ") + counted(count, one, several);
  };
  add(counts[NotifyChange::kExisting], "problem exists already", "problems exist already");
  add(counts[NotifyChange::kStarted], "new problem", "new problems");
  add(counts[NotifyChange::kReminder], "problem still exists", "problems still exist");
  add(counts[NotifyChange::kOver], "problem is over", "problems are over");
  return "Git server: " + title;
}

std::string link(const NotifyEvent& event, const std::string& dashboard_url) {
  return dashboard_url.empty() || event.problem.page.empty() ? std::string{} : dashboard_url + event.problem.page;
}

// At most `maximum` bytes from the front, never a part of a character.
std::string_view cut(std::string_view text, std::size_t maximum) {
  if (text.size() <= maximum) return text;
  while (maximum > 0 && (static_cast<unsigned char>(text[maximum]) & 0xC0) == 0x80) --maximum;
  return text.substr(0, maximum);
}

bool needsDoctor(const NotifyEvent& event) {
  return event.problem.page.empty() && event.change != NotifyChange::kOver && event.change != NotifyChange::kTest;
}

}  // namespace

std::string_view notifyChangeName(NotifyChange change) {
  for (const auto& entry : kChangeNames) if (entry.change == change) return entry.name;
  return "started";
}

std::string notifyLine(std::string_view text, std::size_t maximum) {
  std::string line;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    line.push_back(byte < 0x20 || byte == 0x7f ? ' ' : c);
  }
  if (!isValidUtf8(line)) {
    for (char& c : line) if ((static_cast<unsigned char>(c) & 0x80) != 0) c = '?';
  }
  if (line.size() > maximum) line = std::string(cut(line, maximum < 3 ? 0 : maximum - 3)) + "...";
  while (!line.empty() && line.back() == ' ') line.pop_back();
  return line;
}

void appendNotifyField(std::string& out, std::string_view name, std::string_view text) {
  out += std::string(name) + "=" + hexEncode(cut(text, kMaximumFieldBytes)) + "\n";
}

void appendNotifyField(std::string& out, std::string_view name, std::uint64_t number) {
  out += std::string(name) + "=" + std::to_string(number) + "\n";
}

namespace {
std::string_view takeField(std::string_view& text, std::string_view name) {
  const auto newline = text.find('\n');
  if (newline == std::string_view::npos) throw std::runtime_error("the record is cut short");
  const auto line = text.substr(0, newline);
  if (line.size() <= name.size() || !line.starts_with(name) || line[name.size()] != '=') {
    throw std::runtime_error("the field " + std::string(name) + " is missing");
  }
  text.remove_prefix(newline + 1);
  return line.substr(name.size() + 1);
}
}  // namespace

std::string takeNotifyText(std::string_view& text, std::string_view name) {
  const auto decoded = hexDecode(takeField(text, name), kMaximumFieldBytes);
  if (!decoded || !isValidUtf8(*decoded)) throw std::runtime_error("the field " + std::string(name) + " is malformed");
  return *decoded;
}

std::uint64_t takeNotifyNumber(std::string_view& text, std::string_view name) {
  const auto field = takeField(text, name);
  std::uint64_t number = 0;
  const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), number);
  if (field.empty() || error != std::errc{} || end != field.data() + field.size()) {
    throw std::runtime_error("the field " + std::string(name) + " is malformed");
  }
  return number;
}

void appendNotifyProblem(std::string& out, const NotifyProblem& problem) {
  appendNotifyField(out, "key", problem.key);
  appendNotifyField(out, "kind", problem.kind);
  appendNotifyField(out, "error", problem.error ? 1 : 0);
  appendNotifyField(out, "title", problem.title);
  appendNotifyField(out, "over_title", problem.over_title);
  appendNotifyField(out, "detail", problem.detail);
  appendNotifyField(out, "project", problem.project);
  appendNotifyField(out, "branch", problem.branch);
  appendNotifyField(out, "tag", problem.tag);
  appendNotifyField(out, "job", problem.job);
  appendNotifyField(out, "step", problem.step);
  appendNotifyField(out, "page", problem.page);
  appendNotifyField(out, "since", problem.since);
  appendNotifyField(out, "log", problem.log);
  appendNotifyField(out, "immediate", problem.immediate ? 1 : 0);
}

NotifyProblem takeNotifyProblem(std::string_view& text) {
  NotifyProblem problem;
  problem.key = takeNotifyText(text, "key");
  problem.kind = takeNotifyText(text, "kind");
  problem.error = takeNotifyNumber(text, "error") != 0;
  problem.title = takeNotifyText(text, "title");
  problem.over_title = takeNotifyText(text, "over_title");
  problem.detail = takeNotifyText(text, "detail");
  problem.project = takeNotifyText(text, "project");
  problem.branch = takeNotifyText(text, "branch");
  problem.tag = takeNotifyText(text, "tag");
  problem.job = takeNotifyText(text, "job");
  problem.step = takeNotifyText(text, "step");
  problem.page = takeNotifyText(text, "page");
  problem.since = takeNotifyNumber(text, "since");
  problem.log = takeNotifyText(text, "log");
  problem.immediate = takeNotifyNumber(text, "immediate") != 0;
  return problem;
}

std::string serializeNotifyEvents(const std::vector<NotifyEvent>& events) {
  std::string out;
  appendNotifyField(out, "events", events.size());
  for (const NotifyEvent& event : events) {
    appendNotifyField(out, "change", notifyChangeName(event.change));
    appendNotifyField(out, "time", event.time);
    appendNotifyField(out, "sequence", event.sequence);
    appendNotifyProblem(out, event.problem);
  }
  return out;
}

std::vector<NotifyEvent> parseNotifyEvents(std::string_view text) {
  const std::uint64_t count = takeNotifyNumber(text, "events");
  if (count > kMaximumEvents) throw std::runtime_error("the message has too many events");
  std::vector<NotifyEvent> events;
  for (std::uint64_t index = 0; index < count; ++index) {
    NotifyEvent event;
    const std::string change = takeNotifyText(text, "change");
    const auto known = std::find_if(kChangeNames.begin(), kChangeNames.end(),
                                    [&](const ChangeName& entry) { return entry.name == change; });
    if (known == kChangeNames.end()) throw std::runtime_error("the field change is malformed");
    event.change = known->change;
    event.time = takeNotifyNumber(text, "time");
    event.sequence = takeNotifyNumber(text, "sequence");
    event.problem = takeNotifyProblem(text);
    events.push_back(std::move(event));
  }
  if (!text.empty()) throw std::runtime_error("the message has more than its events");
  return events;
}

std::string mergeNotifyPayloads(const std::string& older, const std::string& newer) {
  std::vector<NotifyEvent> waiting;
  try {
    waiting = parseNotifyEvents(older);
  } catch (const std::exception&) {
    // Queued by another version. What is new must get through all the same.
  }
  std::map<std::string, NotifyEvent> newest;
  for (std::vector<NotifyEvent> part : {std::move(waiting), parseNotifyEvents(newer)}) {
    for (NotifyEvent& event : part) {
      const auto found = newest.find(event.problem.key);
      if (found == newest.end()) newest.emplace(event.problem.key, std::move(event));
      else if (event.sequence >= found->second.sequence) found->second = std::move(event);
    }
  }
  std::vector<NotifyEvent> events;
  for (auto& [key, event] : newest) events.push_back(std::move(event));
  std::sort(events.begin(), events.end(),
            [](const NotifyEvent& a, const NotifyEvent& b) { return a.sequence < b.sequence; });
  return notifyPayload(std::move(events));
}

std::string notifyPayload(std::vector<NotifyEvent> events) {
  std::string payload = serializeNotifyEvents(events);
  while (payload.size() > kMaximumJoinedBytes && !events.empty()) {
    events.erase(events.begin(), events.begin() + static_cast<std::ptrdiff_t>(1 + events.size() / 10));
    payload = serializeNotifyEvents(events);
  }
  return payload;
}

NotifyText renderNotifyText(const std::vector<NotifyEvent>& events, const NotifyTextOptions& options) {
  const auto escaped = [&](const std::string& text) { return options.escape ? options.escape(text) : text; };
  NotifyText text;
  if (events.empty()) return text;
  std::vector<NotifyEvent> ordered = events;
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const NotifyEvent& a, const NotifyEvent& b) { return rank(a) < rank(b); });
  const auto add = [&](const std::string& line) {
    if (text.body.size() + 1 + line.size() > options.maximum_bytes) return false;
    text.body += (text.body.empty() ? "" : "\n") + line;
    return true;
  };
  if (ordered.size() == 1) {
    const NotifyEvent& event = ordered.front();
    text.title = notifyLine(phrase(event), 200);
    if (!event.problem.detail.empty()) add(escaped(event.problem.detail));
    if (event.change != NotifyChange::kTest) {
      std::string when = span(event);
      when.front() = static_cast<char>(when.front() - 'a' + 'A');
      add(escaped(when));
    }
    if (const auto address = link(event, options.dashboard_url); !address.empty()) add(address);
  } else {
    text.title = titleOfSeveral(ordered);
    std::size_t left = ordered.size();
    for (const NotifyEvent& event : ordered) {
      std::string line = "- " + escaped(phrase(event) + " (" +
                                        (event.problem.detail.empty() ? "" : event.problem.detail + "; ") + span(event) + ")");
      if (const auto address = link(event, options.dashboard_url); !address.empty()) line += "\n  " + address;
      // Always leave room for the line that says something is missing.
      if (text.body.size() + line.size() + 100 > options.maximum_bytes) break;
      add(line);
      --left;
    }
    if (left != 0) add("- and " + std::to_string(left) + " more");
  }
  if (std::any_of(ordered.begin(), ordered.end(), needsDoctor)) {
    add(escaped("For details run ckgit-admin doctor on the server."));
  }
  for (const NotifyEvent& event : ordered) {
    if (event.problem.log.empty() || event.change == NotifyChange::kOver || event.change == NotifyChange::kReminder) continue;
    const std::string heading = ordered.size() == 1 ? "End of the log:" : "End of the log of " + event.problem.project + ":";
    add("\n" + escaped(heading) + "\n" + escaped(event.problem.log));
  }
  return text;
}

std::string_view notifyPriority(const std::vector<NotifyEvent>& events) {
  bool all_over = true;
  for (const NotifyEvent& event : events) {
    all_over = all_over && event.change == NotifyChange::kOver;
    if (event.problem.error && event.change == NotifyChange::kStarted) return "high";
  }
  return all_over ? "low" : "default";
}

std::string notifyJsonString(std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if (c == '\n') out += "\\n";
    else if (byte < 0x20 || byte == 0x7f) {
      char code[8];
      std::snprintf(code, sizeof(code), "\\u%04x", byte);
      out += code;
    } else out += c;
  }
  return out + "\"";
}

std::string renderNotifyJson(const std::vector<NotifyEvent>& events, const std::string& dashboard_url) {
  const NotifyText text = renderNotifyText(events, {8000, dashboard_url, {}});
  std::uint64_t newest = 0;
  for (const auto& event : events) newest = std::max(newest, event.time);
  std::string out = "{\"schema_version\":1,\"source\":\"ck-git-hosting\",\"title\":" + notifyJsonString(text.title) +
                    ",\"text\":" + notifyJsonString(text.body) + ",\"priority\":" +
                    notifyJsonString(notifyPriority(events)) + ",\"time\":" + notifyJsonString(isoTime(newest)) + ",\"events\":[";
  bool first = true;
  for (const NotifyEvent& event : events) {
    const NotifyProblem& problem = event.problem;
    out += std::string(first ? "" : ",") + "{\"change\":" + notifyJsonString(notifyChangeName(event.change)) +
           ",\"kind\":" + notifyJsonString(problem.kind) +
           ",\"severity\":" + (problem.error ? "\"error\"" : "\"warning\"") +
           ",\"title\":" + notifyJsonString(phrase(event)) + ",\"detail\":" + notifyJsonString(problem.detail);
    first = false;
    const auto optional = [&](std::string_view name, const std::string& value) {
      if (!value.empty()) out += "," + notifyJsonString(name) + ":" + notifyJsonString(value);
    };
    optional("project", problem.project);
    optional("branch", problem.branch);
    optional("tag", problem.tag);
    optional("job", problem.job);
    optional("step", problem.step);
    optional("link", link(event, dashboard_url));
    if (event.change != NotifyChange::kOver) optional("log", problem.log);
    if (event.change != NotifyChange::kTest) optional("since", isoTime(problem.since != 0 ? problem.since : event.time));
    if (event.change == NotifyChange::kOver) optional("until", isoTime(event.time));
    out += "}";
  }
  return out + "]}";
}

std::string base64Encode(std::string_view bytes) {
  static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (std::size_t index = 0; index < bytes.size(); index += 3) {
    const std::size_t count = std::min<std::size_t>(3, bytes.size() - index);
    std::uint32_t group = 0;
    for (std::size_t offset = 0; offset < 3; ++offset) {
      group = group << 8 | (offset < count ? static_cast<unsigned char>(bytes[index + offset]) : 0U);
    }
    for (std::size_t digit = 0; digit < 4; ++digit) {
      out += digit <= count ? kDigits[group >> (18 - 6 * digit) & 0x3F] : '=';
    }
  }
  return out;
}

std::string notifyHeaderText(std::string_view text) {
  if (std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; })) return std::string(text);
  // An encoded word holds at most 75 characters and only whole code points.
  std::string out;
  while (!text.empty()) {
    std::size_t end = std::min<std::size_t>(45, text.size());
    while (end > 0 && end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    out += (out.empty() ? "" : " ") + std::string("=?UTF-8?B?") + base64Encode(text.substr(0, end)) + "?=";
    text.remove_prefix(end);
  }
  return out;
}

}  // namespace ckgit
