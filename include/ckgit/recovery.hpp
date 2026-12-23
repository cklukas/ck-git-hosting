// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ckgit {

struct RecoveryPaths {
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
  std::optional<std::filesystem::path> hook_directory;
};

struct BackupSummary {
  std::vector<std::string> projects;
  std::size_t files{};
  std::uintmax_t bytes{};
  std::uintmax_t new_bytes{};  // not shared with the previous backup
  // With BackupOptions::keep_going: what could not be copied, and why. The
  // project's last good copy is in the backup if there was one.
  std::map<std::string, std::string> failures;
  // The projects among them whose repositories are gone although nobody removed
  // them with removeProject().
  std::vector<std::string> missing;
  std::vector<std::string> notes;
};

// How much of a finished backup is read back.
enum class BackupCheck {
  kInventory,  // that every file is there and has its size, and what is written in the metadata
  kFull,       // every byte against its digest, and every Git object with everything it refers to
};

struct BackupOptions {
  bool dry_run{false};
  bool allow_legacy_fsck{false};
  // How much of the finished backup is read back. Every Git object that is
  // copied is checked at once in any case, together with what it refers to.
  BackupCheck check{BackupCheck::kFull};
  // A finished backup on the same filesystem. Files that did not change since
  // become second names of the files there (hard links), so only the difference
  // takes time and space; the new backup is still complete by itself.
  std::filesystem::path previous;
  // Files of `previous` that went bad: they are copied from the server again.
  std::set<std::string> distrusted;
  // Save the rest when a project or a metadata file cannot be read.
  bool keep_going{false};
  // Name in the backup's "server" directory and the file to copy.
  std::vector<std::pair<std::string, std::filesystem::path>> server_files;
  std::function<void(const std::string&)> progress;
};

// Backups contain reachable Git objects and every hosted ref/HEAD, separately
// preserved original Git configuration, and private metadata. The server goes on
// working: repositories are copied without a lock, each from one snapshot of its
// refs, and changes made meanwhile are added at the end. Reflogs, unreachable
// objects, and three state directories are left out: `runtime` (what this
// machine is doing), `outbox` (work for other machines that still waits) and
// `secrets` (keys and tokens that can be made again and must not travel). Any
// other state directory is copied, whether this version knows it or not. Set
// allow_legacy_fsck only for historical repositories with benign Git fsck
// formatting quirks (such as zeroPaddedFilemode); object-hash and graph
// integrity remain enforced.
BackupSummary backupHostedRepositories(const RecoveryPaths& paths, const std::filesystem::path& output,
                                       const BackupOptions& options);
BackupSummary backupHostedRepositories(const RecoveryPaths& paths,
                                       const std::filesystem::path& output, bool dry_run = false,
                                       bool allow_legacy_fsck = false);
BackupSummary verifyBackup(const std::filesystem::path& backup, bool allow_legacy_fsck = false);
BackupSummary verifyBackup(const std::filesystem::path& backup, BackupCheck check, bool allow_legacy_fsck);

// What a backup's manifest lists, by path below the backup.
struct BackupFile {
  std::uint64_t bytes{};
  std::string sha256;
  bool operator==(const BackupFile&) const = default;
};
struct BackupManifest {
  // Format 1 holds repositories, configs and state. Format 2 has the server's
  // own configuration files in "server" as well.
  int format{};
  std::vector<std::string> directories;  // each after the one it lies in
  std::map<std::string, BackupFile> files;
};
constexpr std::size_t kMaximumBackupManifestBytes = 64 * 1024 * 1024;
BackupManifest readBackupManifest(std::string_view text);
// The names of the credentials that the backed-up server had in `secrets`, for
// whoever has to set them up again after a restore. Nothing for a format 1
// backup, which does not record them.
std::vector<std::string> credentialsMissingFromBackup(const std::filesystem::path& backup);
// The files that no longer have the content they were backed up with.
std::vector<std::string> damagedBackupFiles(const std::filesystem::path& backup);
// Takes the backup's name away first, so that an interruption leaves nothing
// that looks like a backup.
void removeBackupDirectory(const std::filesystem::path& backup);

// Every copy is built in a private directory beside its destination. A run
// that was killed leaves that directory behind; this removes the ones that no
// process uses any more, and returns their number. The one of a restore that
// has to be repeated says which backup the installed projects come from; it goes
// only if `marked` ones are to go too.
std::size_t removeAbandonedRecoveryStages(const std::filesystem::path& parent, bool marked = false);
// Removes what killed restores left in the roots of a server and nobody needs.
void removeRestoreLeftovers(const std::filesystem::path& repo_root, const std::filesystem::path& state_root);

// Such a directory for other work on the same disk; removed at the end.
class RecoveryScratch {
 public:
  explicit RecoveryScratch(const std::filesystem::path& parent);
  ~RecoveryScratch();
  RecoveryScratch(const RecoveryScratch&) = delete;
  RecoveryScratch& operator=(const RecoveryScratch&) = delete;
  const std::filesystem::path& path() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// Git's complete check of one bare repository: every object, and everything it
// refers to. Throws with Git's first complaints. `allow_legacy_fsck` as above.
void checkRepository(const std::filesystem::path& repository, bool allow_legacy_fsck);

// Full recovery requires target metadata without records and absent project
// destinations. What the services write when they are started for the first
// time is no record. A restore that was interrupted can be repeated with the
// same backup: what it had installed is replaced if it is still as it was.
// Target root directories retain their inodes and cross-process locks.
std::vector<std::string> restoreBackup(const RecoveryPaths& paths,
                                       const std::filesystem::path& backup, bool dry_run = false,
                                       bool allow_legacy_fsck = false,
                                       BackupCheck preview = BackupCheck::kFull);

struct TrashedRepository {
  std::string entry;
  std::string project;
};
std::vector<TrashedRepository> listTrashedRepositories(const RecoveryPaths& paths);

// Restores the Git repository of one project from a backup, with fresh hosting
// settings and target hooks. The project must not exist. If its repository was
// lost, the metadata the server still has of it stays as it is; otherwise it
// has none, as after restoreTrashedRepository().
std::filesystem::path restoreProjectFromBackup(const RecoveryPaths& paths, std::string_view project,
                                               const std::filesystem::path& backup, bool dry_run = false,
                                               bool allow_legacy_fsck = false);

// Restore Git only, using fresh hosting settings and target hooks. The retained
// trash entry is kept as a recovery copy; removed metadata is never recreated.
std::filesystem::path restoreTrashedRepository(const RecoveryPaths& paths, std::string_view entry,
                                               const std::optional<std::string>& name = std::nullopt,
                                               bool dry_run = false, bool allow_legacy_fsck = false);

}  // namespace ckgit
