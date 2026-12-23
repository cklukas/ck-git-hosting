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

// One finding. `id` and `project` together name what was looked at and stay the
// same from run to run, whatever the outcome: a program that watches the server
// keys on them. Several findings may share an id only with different projects.
struct ServerDoctorCheck {
  std::string id;           // stable, for example "backup" or "repos.head"
  DoctorSeverity severity = DoctorSeverity::Ok;
  std::string message;      // what was found; may contain changing numbers
  std::string remediation;  // what to do; empty when nothing is wrong
  std::string project;      // the hosted project it is about, or empty
};

struct ServerDoctorOptions {
  std::optional<std::filesystem::path> config_path;
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
  std::optional<std::filesystem::path> pages_root;
  std::optional<std::filesystem::path> hook_directory;
  std::optional<std::filesystem::path> control_socket;
  std::uint64_t now_epoch_seconds = 0;  // 0 = current wall-clock time
  // Where the kernel describes the hardware, and whether it calls the clock
  // synchronised (asked when not given). A test supplies its own.
  std::filesystem::path sysfs_root = "/sys";
  std::optional<bool> clock_synchronised;
};

struct ServerDoctorReport {
  std::uint64_t checked_epoch_seconds = 0;
  std::vector<ServerDoctorCheck> checks;
  bool hasWarnings() const;
  bool hasErrors() const;
  bool healthy() const { return !hasWarnings() && !hasErrors(); }
};

// Looks at everything a server needs to work and to survive a fault, and
// changes nothing. It never throws: a check that cannot be made is a finding.
// It reads small files, takes shared locks for moments, asks the daemon one
// question with a time limit of five seconds, and starts no process per
// repository, so another process may call it every few minutes. It
// must run as the service user. With `config_path` it also judges the running
// server (daemon, runner, backup, power, clock); without, only the directories.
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
