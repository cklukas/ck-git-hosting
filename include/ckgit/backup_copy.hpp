// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace ckgit {

// The second copy of a backup: the same directory on another disk of this
// machine or, over SSH, on another machine. There it needs only a POSIX shell,
// tar, and sha256sum or shasum. Files that the newest backup there already has
// become second names of those (hard links); only the others are sent. What was
// sent is read back there before the backup gets its final name.
struct BackupCopy {
  std::filesystem::path root;  // where the backups are here
  std::string set;             // the one to copy
  std::string destination;     // see parseBackupCopyDestination()
  std::optional<std::filesystem::path> key;
  std::optional<unsigned short> port;
  std::string root_id;         // identity the destination had last time, or empty
  bool new_directory{false};
  bool verify{false};          // read the whole backup back, not only what was sent
  unsigned keep_daily{};
  unsigned keep_weekly{};
  // For backups there that are dated later than the present, see
  // settleBackupDates(). `keep_all` when the dates here are in doubt already.
  std::uint64_t now{};
  bool clock_is_right{false};
  bool keep_all{false};
  std::filesystem::path scratch;  // a private directory for the lists
  std::function<void(const std::string&)> log;
};

struct BackupCopyResult {
  std::string root_id;
  std::uint64_t bytes{};
  std::uint64_t new_bytes{};
  std::size_t repaired{};  // files that had gone bad there and were sent again
  std::string clock_doubt;  // why no copy was removed for its age, or empty
};

BackupCopyResult copyBackup(const BackupCopy& copy);

}  // namespace ckgit
