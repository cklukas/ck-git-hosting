// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// Messages to the owner are configured in one file, <state_root>/secrets/
// notify.ini. It holds addresses and tokens that work as passwords, so it is
// read as a secret (see secret_file.hpp), and nothing from it but the names of
// the targets ever appears in a log, a page, a command's arguments or an error.
// Without the file the server sends nothing.
inline constexpr char kNotifyFileName[] = "notify.ini";

enum class NotifyTargetType { kCommand, kMail, kNtfy, kJson, kSlack, kMattermost, kDiscord };
std::string_view notifyTargetTypeName(NotifyTargetType type);

struct NotifyAddress {
  std::string url;
  std::string host;  // without the brackets of an IPv6 address
  std::uint16_t port = 0;
  bool encrypted = false;
  bool ipv6 = false;
};

struct NotifyTarget {
  std::string name;
  NotifyTargetType type = NotifyTargetType::kCommand;
  NotifyAddress address;             // the web types
  std::string token;                 // ntfy and json, may be empty
  std::vector<std::string> command;  // command and mail: program and arguments
  std::string from;                  // mail
  std::vector<std::string> to;       // mail
};

struct NotifySettings {
  bool all_branches = false;        // CI failures on every branch, not only the default one
  std::set<std::string> muted;      // projects whose CI is not reported
  std::set<std::string> ignored;    // kinds of problems that are not reported
  unsigned remind_hours = 24;       // 0: no reminders
  unsigned waiting_minutes = 60;    // a CI run waiting or standing still; 0: never reported
  unsigned check_minutes = 10;
  unsigned log_lines = 0;
  std::string dashboard_url;        // without a slash at the end
  std::vector<NotifyTarget> targets;  // in the order of the file, at least one
};

// Throws std::runtime_error naming the line and what is wrong there, never
// what the line says.
NotifySettings parseNotifySettings(std::string_view text);
// std::nullopt when the file does not exist: messages are off.
std::optional<NotifySettings> loadNotifySettings(const std::filesystem::path& state_root);
bool notifyConfigured(const std::filesystem::path& state_root);

// An http or https address without a user name, a fragment, or a character that
// needs quoting. std::nullopt when it is anything else.
std::optional<NotifyAddress> parseNotifyAddress(std::string_view url);

}  // namespace ckgit
