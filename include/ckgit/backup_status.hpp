// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// One line of "key=value" per field, in state_root/runtime. That directory
// describes this machine now; it is not hosted data and not part of a backup.
// Unknown keys are kept, so a record written by a newer version survives an
// older one. A missing file is an empty record.
using RuntimeRecord = std::map<std::string, std::string>;
RuntimeRecord loadRuntimeRecord(const std::filesystem::path& state_root, std::string_view name);
void saveRuntimeRecord(const std::filesystem::path& state_root, std::string_view name, const RuntimeRecord& record);

// The outcome of the last runs to one place: the backup directory itself, or
// the second copy. Times are seconds since 1970; 0 means never.
struct BackupOutcome {
  std::uint64_t success_at{};
  std::uint64_t success_seconds{};      // how long it took
  std::uint64_t success_bytes{};        // size of the complete backup
  std::uint64_t success_new_bytes{};    // of which written by this run
  std::string success_set;              // name of the backup below its root
  std::uint64_t failure_at{};
  std::string failure;                  // why, one line
  std::string root_id;                  // identity of the directory (see backup_schedule.hpp)

  bool failing() const { return failure_at > success_at; }
};

// What the scheduled backup last did. Written by `ckgit-admin backup`, read by
// the doctor and by anything that watches the server.
struct BackupStatus {
  BackupOutcome backup;
  BackupOutcome copy;
  std::uint64_t verified_at{};          // last full verification that passed
  std::string verified_set;
  std::uint64_t running_since{};        // 0 when no run is active
  long running_pid{};
  std::string note;                     // something worth knowing about the last success
  std::string clock_doubt;              // why no backup is removed for its age at the moment, or empty
  std::vector<std::string> missing;     // projects that are gone although nobody removed them
};

BackupStatus loadBackupStatus(const std::filesystem::path& state_root);
void saveBackupStatus(const std::filesystem::path& state_root, const BackupStatus& status);

// The last look at each repository by `ckgit-admin check-repositories`.
struct IntegrityResult {
  std::uint64_t checked_at{};
  std::uint64_t seconds{};
  bool intact{true};
  std::string detail;  // Git's first complaints, or empty
};
std::map<std::string, IntegrityResult> loadIntegrityResults(const std::filesystem::path& state_root);
void saveIntegrityResults(const std::filesystem::path& state_root,
                          const std::map<std::string, IntegrityResult>& results);

}  // namespace ckgit
