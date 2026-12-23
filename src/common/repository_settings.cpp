// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/repository_settings.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <utility>

#include "ckgit/durable_file.hpp"
#include "ckgit/process.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumConfigBytes = 1024 * 1024;
constexpr std::string_view kHiddenRefs = "refs/ckgit";
// "committed" stands for everything a commit needs; refs are part of it since
// 2.36, and named here because Git's manual does not promise that.
constexpr std::string_view kDurability = "committed,reference";

std::string lower(std::string_view text) {
  std::string result(text);
  std::transform(result.begin(), result.end(), result.begin(),
                 [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
  return result;
}

std::string_view trimmed(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) text.remove_prefix(1);
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) text.remove_suffix(1);
  return text;
}

// A value as Git reads it: quotes removed, escapes resolved, a comment and the
// space before it dropped.
std::string configValue(std::string_view text) {
  std::string result;
  std::size_t kept = 0;
  bool quoted = false;
  for (std::size_t index = 0; index < text.size(); ++index) {
    const char character = text[index];
    if (character == '"') {
      quoted = !quoted;
      kept = result.size();
      continue;
    }
    if (!quoted && (character == '#' || character == ';')) break;
    if (character == '\\' && index + 1 < text.size()) {
      const char escaped = text[++index];
      result += escaped == 'n' ? '\n' : escaped == 't' ? '\t' : escaped == 'b' ? '\b' : escaped;
      kept = result.size();
      continue;
    }
    result += character;
    if (quoted || std::isspace(static_cast<unsigned char>(character)) == 0) kept = result.size();
  }
  result.resize(kept);
  return result;
}

void runGit(const std::filesystem::path& repository, const std::vector<std::string>& arguments) {
  std::vector<std::string> command{"git", "--git-dir", repository.string(), "config"};
  command.insert(command.end(), arguments.begin(), arguments.end());
  const auto result = runProcess(command, std::chrono::seconds(60));
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
    throw std::runtime_error("Git could not configure " + repository.string() + ": " + result.output);
  }
}

bool isTrue(std::string_view value) {
  const auto text = lower(value);
  return text == "true" || text == "yes" || text == "on" || text == "1";
}

struct MissingSettings {
  bool durability{};
  bool old_durability{};           // for a Git that does not know core.fsync
  bool obsolete_old_durability{};  // a Git that does know it warns about the old key
  bool hidden_refs{};
};

MissingSettings inspect(const std::filesystem::path& repository) {
  const auto config = readRepositoryConfig(repository);
  const auto last = [&](const std::string& key) {
    const auto found = config.find(key);
    return found == config.end() || found->second.empty() ? std::string{} : found->second.back();
  };
  const bool knows_fsync = gitVersionAtLeast(2, 36);
  MissingSettings missing;
  // A value somebody chose stays: only an absent one is filled in.
  missing.durability = config.count("core.fsync") == 0;
  missing.old_durability = !knows_fsync && !isTrue(last("core.fsyncobjectfiles"));
  missing.obsolete_old_durability = knows_fsync && config.count("core.fsyncobjectfiles") != 0;
  const auto hidden = config.find("transfer.hiderefs");
  missing.hidden_refs = hidden == config.end() ||
                        std::find(hidden->second.begin(), hidden->second.end(), kHiddenRefs) == hidden->second.end();
  return missing;
}

}  // namespace

std::map<std::string, std::vector<std::string>> readRepositoryConfig(const std::filesystem::path& repository) {
  const auto content = readBoundedFile(repository / "config", kMaximumConfigBytes);
  std::map<std::string, std::vector<std::string>> values;
  std::string section;
  std::string line;
  std::size_t start = 0;
  while (start < content.size()) {
    auto end = content.find('\n', start);
    if (end == std::string::npos) end = content.size();
    std::string_view part(content.data() + start, end - start);
    start = end + 1;
    if (!part.empty() && part.back() == '\r') part.remove_suffix(1);
    if (!part.empty() && part.back() == '\\') {
      line += part.substr(0, part.size() - 1);
      if (start < content.size()) continue;
    } else {
      line += part;
    }
    const std::string complete = std::exchange(line, {});
    auto text = trimmed(complete);
    if (text.empty() || text.front() == '#' || text.front() == ';') continue;
    if (text.front() == '[') {
      const auto close = text.rfind(']');
      if (close == std::string_view::npos) continue;
      const auto header = text.substr(1, close - 1);
      const auto quote = header.find('"');
      section = lower(trimmed(header.substr(0, quote)));
      if (quote != std::string_view::npos) section += "." + configValue(header.substr(quote));
      text = trimmed(text.substr(close + 1));
      if (text.empty()) continue;
    }
    const auto equals = text.find('=');
    const auto key = section + "." + lower(trimmed(text.substr(0, equals)));
    values[key].push_back(equals == std::string_view::npos ? "true" : configValue(trimmed(text.substr(equals + 1))));
  }
  return values;
}

bool gitVersionAtLeast(int major, int minor) {
  // The installed Git does not change under a running process in a way that
  // matters here: the next start looks again.
  static const std::pair<int, int> installed = [] {
    const auto result = runProcess({"git", "version"}, std::chrono::seconds(30), 4096);
    constexpr std::string_view prefix = "git version ";
    if (result.exit_code != 0 || !result.output.starts_with(prefix)) {
      throw std::runtime_error("could not determine the version of Git: " + result.output);
    }
    const std::string text = result.output.substr(prefix.size());
    std::pair<int, int> version{0, 0};
    const char* const end = text.data() + text.size();
    const auto [dot, error] = std::from_chars(text.data(), end, version.first);
    if (error != std::errc{} || dot == end || *dot != '.' ||
        std::from_chars(dot + 1, end, version.second).ec != std::errc{}) {
      throw std::runtime_error("could not understand the version of Git: " + result.output);
    }
    return version;
  }();
  return installed >= std::pair<int, int>{major, minor};
}

std::vector<std::string> missingRepositorySettings(const std::filesystem::path& repository) {
  const auto missing = inspect(repository);
  std::vector<std::string> keys;
  if (missing.durability) keys.emplace_back("core.fsync");
  if (missing.old_durability) keys.emplace_back("core.fsyncObjectFiles");
  if (missing.hidden_refs) keys.emplace_back("transfer.hideRefs");
  return keys;
}

bool applyRepositorySettings(const std::filesystem::path& repository) {
  const auto missing = inspect(repository);
  if (missing.obsolete_old_durability) runGit(repository, {"--unset-all", "core.fsyncObjectFiles"});
  if (missing.durability) runGit(repository, {"core.fsync", std::string(kDurability)});
  if (missing.old_durability) runGit(repository, {"core.fsyncObjectFiles", "true"});
  if (missing.hidden_refs) runGit(repository, {"--add", "transfer.hideRefs", std::string(kHiddenRefs)});
  return missing.obsolete_old_durability || missing.durability || missing.old_durability || missing.hidden_refs;
}

namespace {

std::int64_t modificationTime(const std::filesystem::path& path) {
  struct stat status {};
  return lstat(path.c_str(), &status) == 0 && S_ISDIR(status.st_mode) ? static_cast<std::int64_t>(status.st_mtime) : -1;
}

}  // namespace

void syncReceivedPush(const std::filesystem::path& repository, const std::vector<std::string>& refs) {
  const auto objects = repository / "objects";
  std::vector<std::pair<std::int64_t, std::filesystem::path>> directories;
  for (const auto& entry : std::filesystem::directory_iterator(objects)) {
    const auto name = entry.path().filename().string();
    if (name != "pack" && name.size() != 2) continue;
    if (const auto time = modificationTime(entry.path()); time >= 0) directories.emplace_back(time, entry.path());
  }
  std::int64_t newest = 0;
  for (const auto& [time, path] : directories) newest = std::max(newest, time);
  std::set<std::filesystem::path> changed{objects, repository};
  // The new objects were all moved in together, right before the refs changed.
  for (const auto& [time, path] : directories) if (time + 60 >= newest) changed.insert(path);
  for (const auto& ref : refs) {
    for (auto parent = std::filesystem::path(ref).parent_path(); !parent.empty(); parent = parent.parent_path()) {
      if (modificationTime(repository / parent) >= 0) changed.insert(repository / parent);
    }
  }
  for (const auto& path : changed) syncDirectory(path);
}

}  // namespace ckgit
