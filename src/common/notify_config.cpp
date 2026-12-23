// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/notify_config.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <stdexcept>
#include <sys/stat.h>

#include "ckgit/secret_file.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumTargets = 16;
constexpr std::size_t kMaximumArguments = 64;
constexpr std::size_t kMaximumRecipients = 16;

struct TypeName { NotifyTargetType type; std::string_view name; };
constexpr std::array<TypeName, 7> kTypeNames = {{{NotifyTargetType::kCommand, "command"},
                                                  {NotifyTargetType::kMail, "mail"},
                                                  {NotifyTargetType::kNtfy, "ntfy"},
                                                  {NotifyTargetType::kJson, "json"},
                                                  {NotifyTargetType::kSlack, "slack"},
                                                  {NotifyTargetType::kMattermost, "mattermost"},
                                                  {NotifyTargetType::kDiscord, "discord"}}};

bool runsProgram(NotifyTargetType type) { return type == NotifyTargetType::kCommand || type == NotifyTargetType::kMail; }

std::string_view trimmed(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
  return text;
}

// Everything here may hold a secret, so an error names the line and the rule.
[[noreturn]] void fail(std::size_t line, const std::string& what) {
  throw std::runtime_error(std::string(kNotifyFileName) + ", line " + std::to_string(line) + ": " + what);
}

unsigned number(std::string_view value, unsigned minimum, unsigned maximum, std::string_view key, std::size_t line) {
  unsigned result = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (value.empty() || error != std::errc{} || end != value.data() + value.size() || result < minimum || result > maximum) {
    fail(line, std::string(key) + " must be " + std::to_string(minimum) + " to " + std::to_string(maximum));
  }
  return result;
}

std::set<std::string> list(std::string_view value) {
  std::set<std::string> items;
  while (!value.empty()) {
    const auto comma = std::min(value.find(','), value.size());
    if (const auto item = trimmed(value.substr(0, comma)); !item.empty()) items.emplace(item);
    value.remove_prefix(std::min(comma + 1, value.size()));
  }
  return items;
}

bool isTargetName(std::string_view name) {
  return !name.empty() && name.size() <= 32 && std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
  });
}

// Only what goes into a header line without quoting; a local part or a domain
// that needs more is refused.
bool isMailAddress(std::string_view address) {
  const auto at = address.find('@');
  return at != std::string_view::npos && at > 0 && at + 1 < address.size() && address.size() <= 254 &&
         address.find('@', at + 1) == std::string_view::npos &&
         std::all_of(address.begin(), address.end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '@' || c == '.' ||
                  c == '-' || c == '_' || c == '+';
         });
}

void readGeneral(NotifySettings& settings, std::string_view key, std::string_view value, std::size_t line) {
  if (key == "ci_branches") {
    if (value != "default" && value != "all") fail(line, "ci_branches must be default or all");
    settings.all_branches = value == "all";
  } else if (key == "mute_projects") {
    settings.muted = list(value);
    for (const auto& project : settings.muted) {
      if (!isValidProjectName(project)) fail(line, "mute_projects must be project names separated by commas");
    }
  } else if (key == "ignore") {
    settings.ignored = list(value);
  } else if (key == "remind_hours") {
    settings.remind_hours = number(value, 0, 8784, key, line);
    if (settings.remind_hours != 0 && settings.remind_hours < 24) fail(line, "remind_hours must be 0 or at least 24");
  } else if (key == "waiting_minutes") {
    settings.waiting_minutes = number(value, 0, 43200, key, line);
  } else if (key == "check_minutes") {
    settings.check_minutes = number(value, 1, 1440, key, line);
  } else if (key == "log_lines") {
    settings.log_lines = number(value, 0, 50, key, line);
  } else if (key == "dashboard_url") {
    while (value.ends_with('/')) value.remove_suffix(1);
    if (!parseNotifyAddress(value) || value.find('?') != std::string_view::npos) {
      fail(line, "dashboard_url must be an http:// or https:// address without a user name or a question mark");
    }
    settings.dashboard_url = std::string(value);
  } else {
    fail(line, "unknown setting in [messages]");
  }
}

void readTarget(NotifyTarget& target, bool& typed, std::string_view key, std::string_view value, std::size_t line) {
  if (key == "type") {
    const auto known = std::find_if(kTypeNames.begin(), kTypeNames.end(),
                                    [&](const TypeName& entry) { return entry.name == value; });
    if (typed) fail(line, "type is given twice");
    if (known == kTypeNames.end()) fail(line, "type must be command, mail, ntfy, json, slack, mattermost or discord");
    target.type = known->type;
    typed = true;
    return;
  }
  if (!typed) fail(line, "a target begins with its type");
  const bool program = runsProgram(target.type);
  if (key == "url" && !program) {
    if (!target.address.url.empty()) fail(line, "url is given twice");
    const auto address = parseNotifyAddress(value);
    if (!address) {
      fail(line, "url must be an http:// or https:// address without a user name, spaces, quotes or a # part");
    }
    target.address = *address;
  } else if (key == "token" && (target.type == NotifyTargetType::kNtfy || target.type == NotifyTargetType::kJson)) {
    if (!target.token.empty()) fail(line, "token is given twice");
    if (value.empty() || value.size() > 4096 ||
        !std::all_of(value.begin(), value.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; })) {
      fail(line, "token must be printable ASCII without spaces");
    }
    target.token = std::string(value);
  } else if (key == "command" && program) {
    if (!target.command.empty()) fail(line, "command is given twice or after its arguments");
    if (!value.starts_with('/') || value.size() > 1024) fail(line, "command must be the absolute path of a program");
    target.command.emplace_back(value);
  } else if (key == "argument" && program) {
    if (target.command.empty()) fail(line, "argument comes after command");
    if (target.command.size() > kMaximumArguments) fail(line, "too many arguments");
    target.command.emplace_back(value);
  } else if (key == "from" && target.type == NotifyTargetType::kMail) {
    if (!target.from.empty()) fail(line, "from is given twice");
    if (!isMailAddress(value)) fail(line, "from must be a plain mail address");
    target.from = std::string(value);
  } else if (key == "to" && target.type == NotifyTargetType::kMail) {
    if (!isMailAddress(value)) fail(line, "to must be a plain mail address; repeat the line for more than one");
    if (target.to.size() >= kMaximumRecipients) fail(line, "too many recipients");
    target.to.emplace_back(value);
  } else {
    fail(line, "a setting that a target of the type " + std::string(notifyTargetTypeName(target.type)) + " does not have");
  }
}

void requireComplete(const NotifyTarget& target, bool typed, std::size_t line) {
  const std::string about = "the target " + target.name + " has no ";
  if (!typed) fail(line, about + "type");
  if (runsProgram(target.type)) {
    if (target.command.empty()) fail(line, about + "command");
  } else if (target.address.url.empty()) {
    fail(line, about + "url");
  }
  if (target.type == NotifyTargetType::kMail && (target.from.empty() || target.to.empty())) {
    fail(line, about + (target.from.empty() ? "from" : "to"));
  }
}

}  // namespace

std::string_view notifyTargetTypeName(NotifyTargetType type) {
  for (const auto& entry : kTypeNames) if (entry.type == type) return entry.name;
  return "command";
}

std::optional<NotifyAddress> parseNotifyAddress(std::string_view url) {
  if (url.size() > 2048 || !std::all_of(url.begin(), url.end(), [](unsigned char c) {
        return c > 0x20 && c < 0x7f && std::string_view("\"\\<>{}|^`#").find(static_cast<char>(c)) == std::string_view::npos;
      })) {
    return std::nullopt;
  }
  NotifyAddress address;
  address.url = std::string(url);
  if (url.starts_with("https://")) { address.encrypted = true; url.remove_prefix(8); }
  else if (url.starts_with("http://")) url.remove_prefix(7);
  else return std::nullopt;
  auto authority = url.substr(0, url.find_first_of("/?"));
  if (authority.find('@') != std::string_view::npos) return std::nullopt;
  std::string_view port;
  if (authority.starts_with('[')) {
    const auto close = authority.find(']');
    if (close == std::string_view::npos) return std::nullopt;
    address.ipv6 = true;
    address.host = std::string(authority.substr(1, close - 1));
    if (address.host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string::npos) return std::nullopt;
    port = authority.substr(close + 1);
  } else {
    const auto colon = std::min(authority.find(':'), authority.size());
    address.host = std::string(authority.substr(0, colon));
    if (!std::all_of(address.host.begin(), address.host.end(), [](unsigned char c) {
          return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        })) {
      return std::nullopt;
    }
    port = authority.substr(colon);
  }
  if (address.host.empty() || address.host.size() > 253 || address.host.front() == '-') return std::nullopt;
  address.port = address.encrypted ? 443 : 80;
  if (!port.empty()) {
    if (port.front() != ':') return std::nullopt;
    port.remove_prefix(1);
    unsigned value = 0;
    const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), value);
    if (port.empty() || error != std::errc{} || end != port.data() + port.size() || value == 0 || value > 65535) {
      return std::nullopt;
    }
    address.port = static_cast<std::uint16_t>(value);
  }
  return address;
}

NotifySettings parseNotifySettings(std::string_view text) {
  if (!isValidUtf8(text)) throw std::runtime_error(std::string(kNotifyFileName) + " is not UTF-8 text");
  NotifySettings settings;
  bool versioned = false, general = false, general_seen = false, typed = false;
  std::set<std::string> general_keys;
  std::size_t line_number = 0, section_line = 0;
  const auto finishTarget = [&] {
    if (!general && !settings.targets.empty()) requireComplete(settings.targets.back(), typed, section_line);
  };
  while (!text.empty()) {
    ++line_number;
    const auto newline = std::min(text.find('\n'), text.size());
    const auto line = trimmed(text.substr(0, newline));
    text.remove_prefix(std::min(newline + 1, text.size()));
    if (line.empty() || line.front() == '#' || line.front() == ';') continue;
    if (hasControlCharacter(line)) fail(line_number, "a control character is not allowed");
    if (line.front() == '[') {
      if (!versioned) fail(line_number, "the file begins with schema_version=1");
      finishTarget();
      if (line == "[messages]") {
        if (general_seen) fail(line_number, "[messages] is there twice");
        general = general_seen = true;
        continue;
      }
      const auto name = line.ends_with(']') && line.starts_with("[target ") ? trimmed(line.substr(8, line.size() - 9))
                                                                           : std::string_view{};
      if (!isTargetName(name)) {
        fail(line_number, "a section is [messages] or [target NAME]; a name has lowercase letters, digits, - and _");
      }
      if (std::any_of(settings.targets.begin(), settings.targets.end(),
                      [&](const NotifyTarget& target) { return target.name == name; })) {
        fail(line_number, "there is another target of this name");
      }
      if (settings.targets.size() >= kMaximumTargets) fail(line_number, "too many targets");
      general = typed = false;
      section_line = line_number;
      settings.targets.emplace_back().name = std::string(name);
      continue;
    }
    const auto equals = line.find('=');
    if (equals == std::string_view::npos) fail(line_number, "expected NAME=VALUE");
    const auto key = trimmed(line.substr(0, equals));
    const auto value = trimmed(line.substr(equals + 1));
    if (!versioned) {
      if (key != "schema_version") fail(line_number, "the file begins with schema_version=1");
      if (value != "1") fail(line_number, "this version of ck-git-hosting only knows schema_version=1");
      versioned = true;
    } else if (general) {
      if (!general_keys.emplace(key).second) fail(line_number, "the same setting is there twice");
      readGeneral(settings, key, value, line_number);
    } else if (!settings.targets.empty()) {
      readTarget(settings.targets.back(), typed, key, value, line_number);
    } else {
      fail(line_number, "a setting belongs below [messages] or [target NAME]");
    }
  }
  finishTarget();
  if (settings.targets.empty()) {
    throw std::runtime_error(std::string(kNotifyFileName) + " has no [target NAME], so there is nobody to tell");
  }
  return settings;
}

std::optional<NotifySettings> loadNotifySettings(const std::filesystem::path& state_root) {
  const auto text = readSecretFile(state_root, kNotifyFileName);
  if (!text) return std::nullopt;
  return parseNotifySettings(*text);
}

bool notifyConfigured(const std::filesystem::path& state_root) {
  struct stat status {};
  return ::lstat((state_root / "secrets" / kNotifyFileName).c_str(), &status) == 0;
}

}  // namespace ckgit
