// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ckgit {

enum class DoctorSeverity { Ok, Warn, Error };

struct ServerDoctorCheck {
  std::string id;
  DoctorSeverity severity = DoctorSeverity::Ok;
  std::string message;
  std::string remediation;
};

struct ServerDoctorOptions {
  std::optional<std::filesystem::path> config_path;
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
  std::optional<std::filesystem::path> pages_root;
  std::optional<std::filesystem::path> hook_directory;
  std::optional<std::filesystem::path> control_socket;
  std::uint64_t now_epoch_seconds = 0;  // 0 = current wall-clock time
};

struct ServerDoctorReport {
  std::vector<ServerDoctorCheck> checks;
  bool hasWarnings() const;
  bool hasErrors() const;
  bool healthy() const { return !hasWarnings() && !hasErrors(); }
};

ServerDoctorReport runServerDoctor(const ServerDoctorOptions& options);
std::string renderServerDoctorText(const ServerDoctorReport& report);
std::string renderServerDoctorJson(const ServerDoctorReport& report);

// Parses and audits an OpenSSH authorized_keys file for ck-git-shell entries.
struct AuthorizedKeyEntry {
  std::size_t line_number = 0;
  std::string client_id;
  std::string role;       // "device", "runner", or "unrestricted"
  std::string key_type;
  std::string key_data;  // the key itself, base64 as in the file
  std::string key_fingerprint;
  std::string shell_path;
  std::string repo_root;
  std::string state_root;
  std::string control_socket;
  std::vector<std::string> warnings;
};

std::vector<AuthorizedKeyEntry> inspectAuthorizedKeysFile(
    const std::filesystem::path& path,
    const std::optional<std::filesystem::path>& expected_repo_root = std::nullopt,
    const std::optional<std::filesystem::path>& expected_state_root = std::nullopt,
    const std::optional<std::filesystem::path>& expected_control_socket = std::nullopt);

// The same for a file's content that is already in memory.
std::vector<AuthorizedKeyEntry> inspectAuthorizedKeys(
    const std::string& content,
    const std::optional<std::filesystem::path>& expected_repo_root = std::nullopt,
    const std::optional<std::filesystem::path>& expected_state_root = std::nullopt,
    const std::optional<std::filesystem::path>& expected_control_socket = std::nullopt);

std::string renderAuthorizedKeysText(const std::vector<AuthorizedKeyEntry>& entries, bool audit_mode);
std::string renderAuthorizedKeysJson(const std::vector<AuthorizedKeyEntry>& entries, bool audit_mode);

}  // namespace ckgit
