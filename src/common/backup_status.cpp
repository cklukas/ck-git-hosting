// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/backup_status.hpp"

#include <cerrno>
#include <charconv>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>

#include "ckgit/durable_file.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumRecordBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaximumTextBytes = 2000;
constexpr std::string_view kBackupRecord = "backup.ini";
constexpr std::string_view kIntegrityRecord = "integrity.ini";

std::filesystem::path runtimeDirectory(const std::filesystem::path& state_root) {
  return validatedMetadataRoot(state_root) / "runtime";
}

std::uint64_t number(const RuntimeRecord& record, const std::string& key) {
  const auto found = record.find(key);
  std::uint64_t value = 0;
  if (found != record.end()) {
    std::from_chars(found->second.data(), found->second.data() + found->second.size(), value);
  }
  return value;
}

std::string text(const RuntimeRecord& record, const std::string& key) {
  const auto found = record.find(key);
  return found == record.end() ? std::string{} : found->second;
}

// One printable line: the record is a line format, and the text ends up in
// terminals and messages.
std::string oneLine(std::string_view value) {
  std::string result;
  for (const char character : value.substr(0, kMaximumTextBytes)) {
    const auto byte = static_cast<unsigned char>(character);
    const bool blank = byte < 0x20 || byte == 0x7f;
    if (blank && (result.empty() || result.back() == ' ')) continue;
    result += blank ? ' ' : character;
  }
  while (!result.empty() && result.back() == ' ') result.pop_back();
  // The cut above may have split a character.
  while (!result.empty() && !isValidUtf8(result)) result.pop_back();
  return result;
}

BackupOutcome loadOutcome(const RuntimeRecord& record, const std::string& prefix) {
  BackupOutcome outcome;
  outcome.success_at = number(record, prefix + "_success_at");
  outcome.success_seconds = number(record, prefix + "_success_seconds");
  outcome.success_bytes = number(record, prefix + "_success_bytes");
  outcome.success_new_bytes = number(record, prefix + "_success_new_bytes");
  outcome.success_set = text(record, prefix + "_success_set");
  outcome.failure_at = number(record, prefix + "_failure_at");
  outcome.failure = text(record, prefix + "_failure");
  outcome.root_id = text(record, prefix + "_root_id");
  return outcome;
}

void storeOutcome(RuntimeRecord& record, const std::string& prefix, const BackupOutcome& outcome) {
  record[prefix + "_success_at"] = std::to_string(outcome.success_at);
  record[prefix + "_success_seconds"] = std::to_string(outcome.success_seconds);
  record[prefix + "_success_bytes"] = std::to_string(outcome.success_bytes);
  record[prefix + "_success_new_bytes"] = std::to_string(outcome.success_new_bytes);
  record[prefix + "_success_set"] = outcome.success_set;
  record[prefix + "_failure_at"] = std::to_string(outcome.failure_at);
  record[prefix + "_failure"] = outcome.failure;
  record[prefix + "_root_id"] = outcome.root_id;
}

}  // namespace

RuntimeRecord loadRuntimeRecord(const std::filesystem::path& state_root, std::string_view name) {
  const auto path = runtimeDirectory(state_root) / std::string(name);
  struct stat status {};
  if (lstat(path.c_str(), &status) != 0) {
    if (errno == ENOENT) return {};
    throw std::runtime_error("could not inspect " + path.string() + ": " + std::strerror(errno));
  }
  const auto content = readBoundedFile(path, kMaximumRecordBytes);
  RuntimeRecord record;
  std::size_t start = 0;
  while (start < content.size()) {
    auto end = content.find('\n', start);
    if (end == std::string::npos) end = content.size();
    const auto line = std::string_view(content).substr(start, end - start);
    start = end + 1;
    const auto equals = line.find('=');
    if (equals != std::string_view::npos) record[std::string(line.substr(0, equals))] = line.substr(equals + 1);
  }
  return record;
}

void saveRuntimeRecord(const std::filesystem::path& state_root, std::string_view name, const RuntimeRecord& record) {
  const auto directory = runtimeDirectory(state_root);
  if (mkdir(directory.c_str(), 0700) == 0) syncDirectory(directory.parent_path());
  else if (errno != EEXIST) throw std::runtime_error("could not create " + directory.string() + ": " + std::strerror(errno));
  std::string content;
  for (const auto& [key, value] : record) content += key + "=" + oneLine(value) + "\n";
  replaceFileDurably(directory, name, content);
}

BackupStatus loadBackupStatus(const std::filesystem::path& state_root) {
  const auto record = loadRuntimeRecord(state_root, kBackupRecord);
  BackupStatus status;
  status.backup = loadOutcome(record, "backup");
  status.copy = loadOutcome(record, "copy");
  status.verified_at = number(record, "verified_at");
  status.verified_set = text(record, "verified_set");
  status.running_since = number(record, "running_since");
  status.running_pid = static_cast<long>(number(record, "running_pid"));
  status.note = text(record, "note");
  status.clock_doubt = text(record, "clock_doubt");
  std::istringstream missing(text(record, "missing"));
  for (std::string name; missing >> name;) {
    if (isValidProjectName(name)) status.missing.push_back(name);
  }
  return status;
}

void saveBackupStatus(const std::filesystem::path& state_root, const BackupStatus& status) {
  auto record = loadRuntimeRecord(state_root, kBackupRecord);
  storeOutcome(record, "backup", status.backup);
  storeOutcome(record, "copy", status.copy);
  record["verified_at"] = std::to_string(status.verified_at);
  record["verified_set"] = status.verified_set;
  record["running_since"] = std::to_string(status.running_since);
  record["running_pid"] = std::to_string(status.running_pid);
  record["note"] = status.note;
  record["clock_doubt"] = status.clock_doubt;
  // Whole names only: a line has a limit, and the failure tells the number.
  std::string missing;
  for (const auto& name : status.missing) {
    if (missing.size() + 1 + name.size() <= kMaximumTextBytes) missing += (missing.empty() ? "" : " ") + name;
  }
  record["missing"] = missing;
  saveRuntimeRecord(state_root, kBackupRecord, record);
}

std::map<std::string, IntegrityResult> loadIntegrityResults(const std::filesystem::path& state_root) {
  std::map<std::string, IntegrityResult> results;
  for (const auto& [project, value] : loadRuntimeRecord(state_root, kIntegrityRecord)) {
    if (!isValidProjectName(project)) continue;
    // TIME SECONDS intact|damaged [DETAIL]
    IntegrityResult result;
    const char* const end = value.data() + value.size();
    const auto time = std::from_chars(value.data(), end, result.checked_at);
    if (time.ec != std::errc{} || time.ptr == end) continue;
    const auto seconds = std::from_chars(time.ptr + 1, end, result.seconds);
    if (seconds.ec != std::errc{} || seconds.ptr == end) continue;
    const std::string_view rest(seconds.ptr + 1, static_cast<std::size_t>(end - seconds.ptr - 1));
    result.intact = rest == "intact";
    if (!result.intact && !rest.starts_with("damaged")) continue;
    if (!result.intact && rest.size() > 8) result.detail = rest.substr(8);
    results.emplace(project, std::move(result));
  }
  return results;
}

void saveIntegrityResults(const std::filesystem::path& state_root,
                          const std::map<std::string, IntegrityResult>& results) {
  RuntimeRecord record;
  for (const auto& [project, result] : results) {
    record[project] = std::to_string(result.checked_at) + " " + std::to_string(result.seconds) +
                      (result.intact ? " intact" : " damaged " + result.detail);
  }
  saveRuntimeRecord(state_root, kIntegrityRecord, record);
}

}  // namespace ckgit
