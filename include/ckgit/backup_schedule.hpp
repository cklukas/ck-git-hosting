// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/recovery.hpp"
#include "ckgit/server_config.hpp"

namespace ckgit {

// Regular backups into one directory, each a complete backup of its own that
// shares unchanged files with its neighbours. The directory holds
//
//   .ckgit-backup-root    its identity; made on the first run
//   20260102T030405Z/     one backup, named after the UTC time it was made
//
// Once a directory was used, its identity must be there: the empty mount point
// of a disk that is not connected is not a place for a backup.
struct BackupSchedule {
  RecoveryPaths paths;
  ServerConfig::Backup settings;
  std::vector<std::pair<std::string, std::filesystem::path>> server_files;
  // The administrator says that a directory without identity is a new one.
  bool new_directory{false};
  std::function<void(const std::string&)> log;
  std::function<std::uint64_t()> clock;  // seconds since 1970; empty: the real one
};

struct BackupSet {
  std::string name;
  std::uint64_t made_at{};
};

std::string backupSetName(std::uint64_t epoch_seconds);
std::optional<std::uint64_t> parseBackupSetName(std::string_view name);
// The finished backups in `root`, the oldest first.
std::vector<BackupSet> listBackupSets(const std::filesystem::path& root);

// What rotation removes: everything but the newest backup of each of the last
// `daily` days and of each of the last `weekly` ISO weeks that have one. The
// newest of all always stays.
std::vector<std::string> expiredBackupSets(const std::vector<BackupSet>& sets, unsigned daily, unsigned weekly);

// Makes a backup, reads it back completely when that is due, removes expired
// ones, and brings the second copy up to date. What happened is recorded for
// the doctor (backup_status.hpp). Returns false after a failure, which is
// logged and recorded; throws when nothing could be recorded or another run is
// active.
bool runScheduledBackup(const BackupSchedule& schedule);

// Reads the newest backup back completely, and the second copy too.
bool verifyNewestBackup(const BackupSchedule& schedule);

// The configuration of the server itself, as far as this user can read it: the
// files beside server.ini, among them authorized_keys, and the sshd drop-in.
// Private keys are never among them.
std::vector<std::pair<std::string, std::filesystem::path>> serverConfigurationFiles(
    const std::filesystem::path& config_path);

}  // namespace ckgit
