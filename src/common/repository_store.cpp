// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/repository_store.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <tuple>
#include <sstream>
#include <charconv>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

#include "ckgit/backup_status.hpp"
#include "ckgit/durable_file.hpp"
#include "ckgit/process.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/repository_settings.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

// Repository lifecycle and registration share one cross-process gate. Always
// acquire it before the metadata-state lock, and never while holding an index
// mutex. The orphan check and cleanup must be one operation relative to create.
class RepositoryMutationLock {
 public:
  explicit RepositoryMutationLock(const std::filesystem::path& root) {
    descriptor_ = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor_ < 0) throw std::runtime_error("could not open repository lifecycle lock");
    while (flock(descriptor_, LOCK_EX) != 0) {
      if (errno != EINTR) {
        close(descriptor_);
        throw std::runtime_error("could not acquire repository lifecycle lock");
      }
    }
  }
  ~RepositoryMutationLock() { close(descriptor_); }
  RepositoryMutationLock(const RepositoryMutationLock&) = delete;
  RepositoryMutationLock& operator=(const RepositoryMutationLock&) = delete;
 private:
  int descriptor_ = -1;
};

void runGitOrThrow(const std::vector<std::string>& command, std::string_view action) {
  const ProcessResult result = runProcess(command, std::chrono::seconds(60));
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
    throw std::runtime_error("Git could not " + std::string(action) + ": " + result.output);
  }
}

void applyHostedRepositoryModes(const std::filesystem::path& repository) {
  if (chmod(repository.c_str(), 0750) != 0) {
    throw std::runtime_error("could not set repository mode: " + std::string(std::strerror(errno)));
  }
  for (const auto& entry : std::filesystem::recursive_directory_iterator(repository)) {
    const auto status = entry.symlink_status();
    if (std::filesystem::is_symlink(status)) {
      throw std::runtime_error("unexpected symbolic link in newly created repository");
    }
    const mode_t mode = std::filesystem::is_directory(status) ? 0750 : 0640;
    if (chmod(entry.path().c_str(), mode) != 0) {
      throw std::runtime_error("could not set repository entry mode: " + std::string(std::strerror(errno)));
    }
  }
}

bool renameExclusiveAt(int from_dir, const char* from_name, int to_dir, const char* to_name) {
#if defined(__APPLE__)
  return renameatx_np(from_dir, from_name, to_dir, to_name, RENAME_EXCL) == 0;
#elif defined(__linux__)
  if (renameat2(from_dir, from_name, to_dir, to_name, RENAME_NOREPLACE) == 0) return true;
  if (errno != ENOSYS && errno != EINVAL) return false;
  if (mkdirat(to_dir, to_name, 0700) != 0) return false;
  if (renameat(from_dir, from_name, to_dir, to_name) != 0) {
    const int saved = errno;
    unlinkat(to_dir, to_name, AT_REMOVEDIR);
    errno = saved;
    return false;
  }
  return true;
#else
  if (mkdirat(to_dir, to_name, 0700) != 0) return false;
  if (renameat(from_dir, from_name, to_dir, to_name) != 0) {
    const int saved = errno;
    unlinkat(to_dir, to_name, AT_REMOVEDIR);
    errno = saved;
    return false;
  }
  return true;
#endif
}

struct StagedRepository {
  std::filesystem::path path;
  bool published = false;
  ~StagedRepository() {
    if (!published && !path.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  }
};

std::optional<std::filesystem::path> validatedHookDirectory(
    const std::optional<std::filesystem::path>& requested_directory) {
  if (!requested_directory.has_value()) {
    return std::nullopt;
  }
  std::error_code error;
  const auto directory_status = std::filesystem::symlink_status(*requested_directory, error);
  if (error || !std::filesystem::is_directory(directory_status) ||
      std::filesystem::is_symlink(directory_status)) {
    throw std::invalid_argument("hook directory must be an existing non-symlink directory");
  }
  const auto directory = std::filesystem::canonical(*requested_directory, error);
  if (error) {
    throw std::invalid_argument("hook directory cannot be resolved");
  }
  const auto hook = directory / "post-receive";
  const auto hook_status = std::filesystem::symlink_status(hook, error);
  if (error || !std::filesystem::is_regular_file(hook_status) || std::filesystem::is_symlink(hook_status) ||
      access(hook.c_str(), X_OK) != 0) {
    throw std::invalid_argument("hook directory must contain an executable non-symlink post-receive hook");
  }
  return directory;
}

}  // namespace

std::filesystem::path validatedRepositoryRoot(const std::filesystem::path& root) {
  if (root.empty()) {
    throw std::invalid_argument("repository root is required");
  }
  std::error_code error;
  const auto status = std::filesystem::symlink_status(root, error);
  if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
    throw std::invalid_argument("repository root must be an existing non-symlink directory");
  }
  const auto canonical = std::filesystem::canonical(root, error);
  if (error) {
    throw std::invalid_argument("repository root cannot be resolved");
  }
  return canonical;
}

std::filesystem::path bareRepositoryPath(const std::filesystem::path& root,
                                         std::string_view project_name) {
  if (!isValidProjectName(project_name)) {
    throw std::invalid_argument("invalid project name: " + projectNameError(project_name));
  }
  return validatedRepositoryRoot(root) / (std::string(project_name) + ".git");
}

std::filesystem::path createBareRepository(const std::filesystem::path& root,
                                           std::string_view project_name,
                                           std::string_view default_branch,
                                           bool dry_run,
                                           const std::optional<std::filesystem::path>& hook_directory) {
  const auto repository = bareRepositoryPath(root, project_name);
  const RepositoryMutationLock lifecycle(repository.parent_path());
  if (!isValidBranchName(default_branch)) {
    throw std::invalid_argument("invalid default branch");
  }
  std::error_code error;
  const auto existing = std::filesystem::symlink_status(repository, error);
  const bool absent = existing.type() == std::filesystem::file_type::not_found ||
                      error == std::errc::no_such_file_or_directory;
  if (!absent && !error) {
    throw RepositoryExistsError("repository already exists: " + repository.string());
  }
  if (!absent) {
    throw std::runtime_error("repository cannot be inspected: " + repository.string() + ": " + error.message());
  }
  const auto hooks = validatedHookDirectory(hook_directory);
  if (dry_run) {
    return repository;
  }

  // Stage initialization in a private sibling directory and publish atomically
  // so a failure never leaves a half-configured bare repository behind and
  // process-global umask() is never mutated in a multi-threaded daemon.
  const auto parent = repository.parent_path();
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  StagedRepository staged;
  for (unsigned sequence = 0; sequence < 1000; ++sequence) {
    const auto candidate = parent / (".ckgit-create-" + std::to_string(getpid()) + "-" +
                                     std::to_string(stamp) + "-" + std::to_string(sequence));
    if (mkdir(candidate.c_str(), 0700) == 0) {
      staged.path = candidate;
      break;
    }
    if (errno != EEXIST) {
      throw std::runtime_error("could not create repository staging directory: " +
                               std::string(std::strerror(errno)));
    }
  }
  if (staged.path.empty()) {
    throw std::runtime_error("could not allocate repository staging directory");
  }
  runGitOrThrow({"git", "init", "--bare", "--initial-branch=" + std::string(default_branch),
                 staged.path.string()},
                "create bare repository");
  runGitOrThrow({"git", "-C", staged.path.string(), "config", "receive.denyDeletes", "true"},
                "configure receive.denyDeletes");
  runGitOrThrow({"git", "-C", staged.path.string(), "config", "receive.denyNonFastForwards", "true"},
                "configure receive.denyNonFastForwards");
  runGitOrThrow({"git", "-C", staged.path.string(), "config", "receive.advertisePushOptions", "false"},
                "disable receive push options");
  if (hooks.has_value()) {
    runGitOrThrow({"git", "-C", staged.path.string(), "config", "core.hooksPath", hooks->string()},
                  "configure post-receive hook path");
  }
  applyRepositorySettings(staged.path);
  applyHostedRepositoryModes(staged.path);
  // Complete on the disk before it gets its name: a power cut may otherwise
  // leave a hosted project with empty files.
  syncTree(staged.path);
  const int parent_fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (parent_fd < 0) {
    throw std::runtime_error("could not open repository root for publication");
  }
  const std::string staged_name = staged.path.filename().string();
  const std::string target_name = repository.filename().string();
  if (!renameExclusiveAt(parent_fd, staged_name.c_str(), parent_fd, target_name.c_str())) {
    const int saved = errno;
    close(parent_fd);
    if (saved == EEXIST || saved == ENOTEMPTY) {
      throw RepositoryExistsError("repository already exists: " + repository.string());
    }
    throw std::runtime_error("could not publish bare repository: " + std::string(std::strerror(saved)));
  }
  staged.published = true;
  const int synced = fsync(parent_fd);
  close(parent_fd);
  if (synced != 0) {
    throw std::runtime_error("could not sync repository root after creation");
  }
  return repository;
}

namespace {

// The hosted repository for a default-branch request, or DefaultBranchError
// when it is not an existing non-symlink directory.
std::filesystem::path requireHostedRepository(const std::filesystem::path& repository,
                                              std::string_view project_name) {
  struct stat status {};
  if (lstat(repository.c_str(), &status) != 0) {
    if (errno == ENOENT) {
      throw DefaultBranchError("noproject", "no hosted project named " + std::string(project_name));
    }
    throw std::runtime_error("could not inspect repository " + repository.string());
  }
  if (!S_ISDIR(status.st_mode)) {
    throw DefaultBranchError("noproject", "no hosted project named " + std::string(project_name));
  }
  return repository;
}

// The branch the bare HEAD names, read through Git so a packed or unusual
// HEAD is interpreted exactly as Git does. std::nullopt for a detached HEAD or
// one naming something other than a valid branch.
std::optional<std::string> headBranch(const std::filesystem::path& repository) {
  const ProcessResult head = runProcess(
      {"git", "--git-dir", repository.string(), "symbolic-ref", "--quiet", "HEAD"}, std::chrono::seconds(30), 4096);
  if (head.exit_code != 0 || head.timed_out || head.output_truncated) return std::nullopt;
  std::string reference = head.output;
  while (!reference.empty() && (reference.back() == '\n' || reference.back() == '\r')) reference.pop_back();
  constexpr std::string_view kPrefix{"refs/heads/"};
  if (reference.rfind(kPrefix, 0) != 0) return std::nullopt;
  std::string branch = reference.substr(kPrefix.size());
  if (!isValidBranchName(branch)) return std::nullopt;
  return branch;
}

// True when refs/heads/BRANCH exists and names a commit.
bool branchHasCommit(const std::filesystem::path& repository, std::string_view branch) {
  const ProcessResult result = runProcess(
      {"git", "--git-dir", repository.string(), "rev-parse", "--quiet", "--verify", "--end-of-options",
       "refs/heads/" + std::string(branch) + "^{commit}"},
      std::chrono::seconds(30), 4096);
  if (result.timed_out || result.output_truncated) {
    throw std::runtime_error("Git could not inspect branch " + std::string(branch));
  }
  return result.exit_code == 0;
}

}  // namespace

namespace {

constexpr std::string_view kRootMarker = ".ckgit-root";
constexpr std::string_view kRootRecord = "repo-root.ini";
constexpr std::string_view kRootMarkerPrefix = "ckgit repository root, do not remove\nid=";

// The identity the marker in `root` names; empty when there is no marker.
std::string markedIdentity(const std::filesystem::path& root) {
  const auto marker = root / std::string(kRootMarker);
  struct stat status {};
  if (lstat(marker.c_str(), &status) != 0) {
    if (errno == ENOENT) return {};
    throw std::runtime_error("could not inspect " + marker.string() + ": " + std::strerror(errno));
  }
  std::string content = readBoundedFile(marker, 4096);
  while (!content.empty() && content.back() == '\n') content.pop_back();
  return content.starts_with(kRootMarkerPrefix) ? content.substr(kRootMarkerPrefix.size()) : std::string{};
}

std::string rememberedIdentity(const std::filesystem::path& state_root) {
  auto record = loadRuntimeRecord(state_root, kRootRecord);
  return record["id"];
}

RepositoryRootIdentity inspectIdentity(const std::filesystem::path& root, const std::filesystem::path& state_root) {
  const auto marked = markedIdentity(root);
  const auto remembered = rememberedIdentity(state_root);
  if (!marked.empty() && marked == remembered) return {true, {}};
  if (remembered.empty()) {
    return {false, "this server has not yet recorded which directory holds its repositories"};
  }
  return {false, marked.empty() ? root.string() + " does not carry the marker of this server's repository root"
                                : root.string() + " carries the marker of another repository root"};
}

// A new identity each time: a stale marker, for instance in the directory below
// a mount point, can then never be mistaken for the current one.
void adoptIdentity(const std::filesystem::path& root, const std::filesystem::path& state_root) {
  const std::string identity = newIdentity();
  replaceFileDurably(root, kRootMarker, std::string(kRootMarkerPrefix) + identity + "\n", 0640);
  saveRuntimeRecord(state_root, kRootRecord, {{"id", identity}, {"path", root.string()}});
}

// One small file for each project that was removed on purpose. It describes this
// server and its backups, so it lies with the other records of that kind.
std::filesystem::path removalRecords(const std::filesystem::path& state_root) {
  return validatedMetadataRoot(state_root) / "runtime" / "removed-projects";
}

void makeRemovalRecords(const std::filesystem::path& directory) {
  for (const auto& path : {directory.parent_path(), directory}) {
    if (mkdir(path.c_str(), 0700) == 0) syncDirectory(path.parent_path());
    else if (errno != EEXIST) throw std::runtime_error("could not create " + path.string() + ": " + std::strerror(errno));
  }
}

// For the right repository root, with its lifecycle lock held.
void settleRemovals(const std::filesystem::path& root, const std::filesystem::path& state_root) {
  const auto present = [&](const std::string& name) {
    struct stat status {};
    return lstat((root / (name + ".git")).c_str(), &status) == 0;
  };
  const auto records = removalRecords(state_root);
  struct stat status {};
  std::error_code none;
  if (lstat(records.c_str(), &status) != 0 && errno == ENOENT) {
    // Versions without these records left only the trash behind. They removed
    // the metadata at once, or within a minute after a crash, so a project that
    // still has some was not removed.
    const auto known = listProjectMetadataNames(state_root);
    std::vector<std::string> removed;
    for (const auto& entry : std::filesystem::directory_iterator(root / ".trash", none)) {
      const auto name = trashedProject(entry.path().filename().string());
      if (name.has_value() && !present(*name) && std::find(known.begin(), known.end(), *name) == known.end()) removed.push_back(*name);
    }
    makeRemovalRecords(records);
    for (const auto& name : removed) replaceFileDurably(records, name, "0\n");
  }
  // A record says nothing about a project of the same name that exists again.
  for (const auto& entry : std::filesystem::directory_iterator(records, none)) {
    const auto name = entry.path().filename().string();
    if (isValidProjectName(name) && present(name)) unlink(entry.path().c_str());
  }
}

}  // namespace

std::optional<std::string> trashedProject(std::string_view entry) {
  const auto split = entry.rfind(".git.");
  if (split == std::string_view::npos || !isValidProjectName(entry.substr(0, split))) return std::nullopt;
  const auto suffix = entry.substr(split + 5);
  if (suffix.empty() || suffix.front() == '.' || suffix.back() == '.' ||
      suffix.find("..") != std::string_view::npos ||
      !std::all_of(suffix.begin(), suffix.end(), [](unsigned char byte) { return (byte >= '0' && byte <= '9') || byte == '.'; })) return std::nullopt;
  return std::string(entry.substr(0, split));
}

void settleRemovalRecords(const std::filesystem::path& repo_root, const std::filesystem::path& state_root) {
  const auto root = validatedRepositoryRoot(repo_root);
  const RepositoryMutationLock lifecycle(root);
  if (inspectIdentity(root, state_root).confirmed) settleRemovals(root, state_root);
}

bool wasProjectRemoved(const std::filesystem::path& state_root, std::string_view project_name) {
  if (!isValidProjectName(project_name)) return false;
  struct stat status {};
  return lstat((removalRecords(state_root) / std::string(project_name)).c_str(), &status) == 0 && S_ISREG(status.st_mode);
}

DefaultBranchStatus readDefaultBranch(const std::filesystem::path& repo_root, std::string_view project_name) {
  const auto repository = requireHostedRepository(bareRepositoryPath(repo_root, project_name), project_name);
  DefaultBranchStatus status;
  status.branch = headBranch(repository);
  status.exists = status.branch.has_value() && branchHasCommit(repository, *status.branch);
  return status;
}

DefaultBranchChange setDefaultBranch(const std::filesystem::path& repo_root, std::string_view project_name,
                                     std::string_view branch, bool dry_run) {
  const auto repository = bareRepositoryPath(repo_root, project_name);
  if (!isValidBranchName(branch)) {
    throw std::invalid_argument("invalid branch name: " + std::string(branch));
  }
  const RepositoryMutationLock lifecycle(repository.parent_path());
  requireHostedRepository(repository, project_name);
  DefaultBranchChange change;
  change.previous = headBranch(repository);
  // Hosted repositories deny ref deletion, so a branch verified here still
  // exists when HEAD is pointed at it a moment later.
  if (!branchHasCommit(repository, branch)) {
    throw DefaultBranchError("nobranch", "branch " + std::string(branch) + " does not exist in " +
                                             std::string(project_name) + "; push it first");
  }
  if (change.previous.has_value() && *change.previous == branch) return change;
  change.changed = true;
  if (dry_run) return change;
  runGitOrThrow({"git", "--git-dir", repository.string(), "symbolic-ref", "-m", "ckgit: set default branch", "HEAD",
                 "refs/heads/" + std::string(branch)},
                "update the default branch");
  return change;
}

namespace {

// Whether anything here still speaks of a project without a repository.
bool isKnownProject(const std::filesystem::path& state_root, std::string_view project_name) {
  const auto names = listProjectMetadataNames(state_root);
  if (std::find(names.begin(), names.end(), project_name) != names.end()) return true;
  const auto missing = loadBackupStatus(state_root).missing;
  return std::find(missing.begin(), missing.end(), project_name) != missing.end();
}

}  // namespace

std::filesystem::path removeProject(const std::filesystem::path& repo_root,
                                    const std::filesystem::path& state_root,
                                    std::string_view project_name, bool dry_run) {
  const auto root = validatedRepositoryRoot(repo_root);
  const RepositoryMutationLock lifecycle(root);
  const auto repository = bareRepositoryPath(root, project_name);
  const auto raw_seconds = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  const std::uint64_t seconds = raw_seconds < 0 ? 0u : static_cast<std::uint64_t>(raw_seconds);
  struct stat repository_status {};
  if (lstat(repository.c_str(), &repository_status) != 0) {
    if (errno != ENOENT) throw std::runtime_error("could not inspect " + repository.string() + ": " + std::strerror(errno));
    // Its repository is gone already. The administrator says that this is right.
    if (!isKnownProject(state_root, project_name)) {
      throw std::runtime_error("no hosted project named " + std::string(project_name));
    }
    const auto identity = inspectRepositoryRoot(root, state_root);
    if (!identity.confirmed) {
      throw std::runtime_error("the repository of " + std::string(project_name) + " is not in " + root.string() + ", and " + identity.doubt +
                               "; mount the disk with the repositories, or accept this directory with `ckgit-admin adopt-repo-root`");
    }
    removeProjectMetadata(state_root, project_name, true);
    if (dry_run) return {};
    settleRemovals(root, state_root);
    replaceFileDurably(removalRecords(state_root), project_name, std::to_string(seconds) + "\n");
    removeProjectMetadata(state_root, project_name);
    return {};
  }
  if (!S_ISDIR(repository_status.st_mode)) {
    throw std::runtime_error("repository to remove must be an existing non-symlink directory");
  }
  // Check metadata and trash before moving the repository, so unsafe state
  // does not turn an ordinary validation failure into a partial removal.
  removeProjectMetadata(state_root, project_name, true);
  const auto trash = root / ".trash";
  struct stat trash_status {};
  if (lstat(trash.c_str(), &trash_status) == 0) {
    if (!S_ISDIR(trash_status.st_mode) || trash_status.st_uid != geteuid() ||
        (trash_status.st_mode & 0022) != 0) {
      throw std::runtime_error("repository trash must be a non-symlink directory owned by the current user");
    }
  } else if (errno != ENOENT) {
    throw std::runtime_error("could not inspect repository trash");
  }
  const std::string prefix = std::string(project_name) + ".git." + std::to_string(seconds);
  std::filesystem::path destination;
  for (unsigned sequence = 0; sequence < 1000000; ++sequence) {
    destination = trash / (prefix + (sequence == 0 ? std::string{} : "." + std::to_string(sequence)));
    struct stat existing {};
    if (lstat(destination.c_str(), &existing) != 0) {
      if (errno != ENOENT) throw std::runtime_error("could not inspect repository trash destination");
      break;
    }
    destination.clear();
  }
  if (destination.empty()) throw std::runtime_error("repository trash sequence exhausted");
  if (dry_run) return destination;
  // First, so that whoever finds the repository gone also finds the reason, and
  // the next sweep completes a removal that a crash interrupts. If the move
  // fails, the repository is still there, and the record means nothing.
  settleRemovals(root, state_root);
  replaceFileDurably(removalRecords(state_root), project_name, std::to_string(seconds) + "\n");
  if (mkdir(trash.c_str(), 0700) != 0 && errno != EEXIST) {
    throw std::runtime_error("could not create repository trash");
  }
  const int root_descriptor = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  const int trash_descriptor = root_descriptor < 0 ? -1 : openat(root_descriptor, ".trash",
      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (root_descriptor < 0 || trash_descriptor < 0) {
    if (root_descriptor >= 0) close(root_descriptor);
    throw std::runtime_error("could not open repository trash");
  }
  try {
    struct stat checked {};
    if (fstat(trash_descriptor, &checked) != 0 || checked.st_uid != geteuid() ||
        (checked.st_mode & 0022) != 0) throw std::runtime_error("repository trash is unsafe");
    const std::string repository_name = repository.filename().string();
    if (fstatat(root_descriptor, repository_name.c_str(), &checked, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISDIR(checked.st_mode) || checked.st_dev != repository_status.st_dev ||
        checked.st_ino != repository_status.st_ino) {
      throw std::runtime_error("repository changed while preparing removal");
    }
    const std::string destination_name = destination.filename().string();
    // Atomically move without pre-creating an empty placeholder directory.
    if (!renameExclusiveAt(root_descriptor, repository_name.c_str(), trash_descriptor, destination_name.c_str())) {
      throw std::runtime_error("could not move repository to trash");
    }
    if (fsync(root_descriptor) != 0 || fsync(trash_descriptor) != 0) {
      throw std::runtime_error("could not sync repository removal");
    }
    close(trash_descriptor);
    close(root_descriptor);
  } catch (...) {
    close(trash_descriptor);
    close(root_descriptor);
    throw;
  }
  removeProjectMetadata(state_root, project_name);
  return destination;
}

RepositoryRootIdentity inspectRepositoryRoot(const std::filesystem::path& repo_root,
                                             const std::filesystem::path& state_root) {
  return inspectIdentity(validatedRepositoryRoot(repo_root), state_root);
}

void adoptRepositoryRoot(const std::filesystem::path& repo_root, const std::filesystem::path& state_root) {
  const auto root = validatedRepositoryRoot(repo_root);
  const RepositoryMutationLock lifecycle(root);
  adoptIdentity(root, state_root);
}

MetadataSweep sweepOrphanProjectMetadata(const std::filesystem::path& repo_root,
                                         const std::filesystem::path& state_root) {
  const auto root = validatedRepositoryRoot(repo_root);
  const RepositoryMutationLock lifecycle(root);
  const auto identity = inspectIdentity(root, state_root);
  if (identity.confirmed) settleRemovals(root, state_root);
  MetadataSweep sweep;
  for (const auto& name : listProjectMetadataNames(state_root)) {
    struct stat status {};
    // Whatever stands at the repository's path, only its absence means that
    // the project is gone.
    if (lstat((root / (name + ".git")).c_str(), &status) == 0) continue;
    if (errno != ENOENT) throw std::runtime_error("could not inspect orphan repository");
    (wasProjectRemoved(state_root, name) ? sweep.removed : sweep.kept).push_back(name);
  }
  if (!identity.confirmed) {
    if (!sweep.kept.empty()) {
      sweep.doubt = identity.doubt;
    } else {
      adoptIdentity(root, state_root);
      settleRemovals(root, state_root);
    }
  }
  for (const auto& name : sweep.removed) removeProjectMetadata(state_root, name);
  return sweep;
}

void registerHostedCheckout(const std::filesystem::path& repo_root,
                             const std::filesystem::path& state_root,
                             std::string_view project_name, std::string_view client_id,
                             std::string_view encoded_path, bool replace,
                             const std::optional<CheckoutWorkReport>& work) {
  const auto repository = bareRepositoryPath(repo_root, project_name);
  const RepositoryMutationLock lifecycle(repository.parent_path());
  struct stat status {};
  if (lstat(repository.c_str(), &status) != 0 || !S_ISDIR(status.st_mode)) {
    throw std::runtime_error("cannot register a checkout for an unavailable repository");
  }
  const bool changed = registerCheckout(state_root, project_name, client_id, encoded_path, replace, work);
  if (changed || !work.has_value()) {
    appendStateEvent(state_root, "checkout-registered", project_name, client_id);
  }
}

bool forgetHostedCheckout(const std::filesystem::path& repo_root,
                          const std::filesystem::path& state_root,
                          std::string_view project_name, std::string_view client_id) {
  const auto root = validatedRepositoryRoot(repo_root);
  const RepositoryMutationLock lifecycle(root);
  // Forgetting remains useful after a repository was removed. It only removes
  // this client's existing report and cannot recreate any project metadata.
  return forgetCheckout(state_root, project_name, client_id);
}

bool appendHostedStateEvent(const std::filesystem::path& repo_root,
                            const std::filesystem::path& state_root,
                            std::string_view kind, std::string_view project_name,
                            std::string_view client_id) {
  const auto repository = bareRepositoryPath(repo_root, project_name);
  const RepositoryMutationLock lifecycle(repository.parent_path());
  struct stat status {};
  if (lstat(repository.c_str(), &status) != 0) {
    if (errno == ENOENT) return false;
    throw std::runtime_error("could not inspect repository before recording event");
  }
  if (!S_ISDIR(status.st_mode)) return false;
  appendStateEvent(state_root, kind, project_name, client_id);
  return true;
}

namespace {

// A full branch or tag name with the rules Git has for both.
bool isBranchOrTag(std::string_view ref) {
  for (const std::string_view prefix : {"refs/heads/", "refs/tags/"}) {
    if (ref.starts_with(prefix)) return isValidBranchName(ref.substr(prefix.size()));
  }
  return false;
}

std::string gitOutput(const std::filesystem::path& repository, std::vector<std::string> arguments, std::string_view action) {
  arguments.insert(arguments.begin(), {"git", "--git-dir", repository.string()});
  const ProcessResult result = runProcess(arguments, std::chrono::seconds(60), 16 * 1024 * 1024);
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
    throw std::runtime_error("Git could not " + std::string(action) + ": " + result.output);
  }
  return result.output;
}

// The object a ref names, or an empty string when there is no such ref.
std::string refObject(const std::filesystem::path& repository, const std::string& ref) {
  std::istringstream lines(gitOutput(repository, {"for-each-ref", "--format=%(refname) %(objectname) %(symref)", ref}, "read " + ref));
  for (std::string line; std::getline(lines, line);) {
    std::istringstream fields(line);
    std::string name, object, target;
    fields >> name >> object >> target;
    if (name != ref) continue;  // for a branch "a" this also lists "a/b"
    if (!target.empty()) throw std::runtime_error(ref + " only stands for " + target);
    return object;
  }
  return {};
}

std::string deletedRefName(const DeletedRef& deleted) {
  return std::string(kDeletedRefPrefix) + std::to_string(deleted.deleted_at) + "/" + deleted.ref.substr(std::string_view("refs/").size());
}

std::vector<DeletedRef> readDeletedRefs(const std::filesystem::path& repository) {
  std::vector<DeletedRef> result;
  std::istringstream lines(gitOutput(repository, {"for-each-ref", "--format=%(refname) %(objectname)", std::string(kDeletedRefPrefix)},
                                     "list deleted branches and tags"));
  for (std::string name, object; lines >> name >> object;) {
    if (!name.starts_with(kDeletedRefPrefix)) continue;
    const auto rest = std::string_view(name).substr(kDeletedRefPrefix.size());
    const auto slash = rest.find('/');
    DeletedRef deleted{slash == std::string_view::npos ? std::string{} : "refs/" + std::string(rest.substr(slash + 1)), object, 0};
    const auto [end, error] = std::from_chars(rest.data(), rest.data() + std::min(slash, rest.size()), deleted.deleted_at);
    if (error == std::errc{} && slash != std::string_view::npos && end == rest.data() + slash && isBranchOrTag(deleted.ref)) {
      result.push_back(std::move(deleted));
    }
  }
  std::sort(result.begin(), result.end(), [](const DeletedRef& left, const DeletedRef& right) {
    return std::tie(left.deleted_at, left.ref) < std::tie(right.deleted_at, right.ref);
  });
  return result;
}

}  // namespace

DeletedRef deleteHostedRef(const std::filesystem::path& repo_root, std::string_view project_name, std::string_view ref,
                           std::uint64_t now, bool dry_run) {
  const auto repository = bareRepositoryPath(repo_root, project_name);
  if (!isBranchOrTag(ref)) throw std::runtime_error("not the name of a branch or tag: " + std::string(ref));
  const RepositoryMutationLock lifecycle(repository.parent_path());
  requireHostedRepository(repository, project_name);
  DeletedRef deleted{std::string(ref), refObject(repository, std::string(ref)), now};
  if (deleted.object.empty()) throw std::runtime_error(deleted.ref + " does not exist in " + std::string(project_name));
  if (const auto head = headBranch(repository); head.has_value() && ref == "refs/heads/" + *head) {
    throw std::runtime_error(*head + " is the default branch of " + std::string(project_name) +
                             "; choose another one first with `ckgit-admin default-branch`");
  }
  if (dry_run) return deleted;
  // Kept first, then deleted: a crash in between leaves one name too many and
  // never a commit without a name. Git deletes only what still has this value.
  runGitOrThrow({"git", "--git-dir", repository.string(), "update-ref", deletedRefName(deleted), deleted.object, ""},
                "keep the commit of " + deleted.ref);
  runGitOrThrow({"git", "--git-dir", repository.string(), "update-ref", "-d", deleted.ref, deleted.object}, "delete " + deleted.ref);
  return deleted;
}

std::vector<DeletedRef> listDeletedRefs(const std::filesystem::path& repo_root, std::string_view project_name) {
  return readDeletedRefs(requireHostedRepository(bareRepositoryPath(repo_root, project_name), project_name));
}

DeletedRef restoreDeletedRef(const std::filesystem::path& repo_root, std::string_view project_name, std::string_view ref,
                             std::string_view target) {
  const auto repository = bareRepositoryPath(repo_root, project_name);
  if (target.empty()) target = ref;
  if (!isBranchOrTag(ref) || !isBranchOrTag(target)) throw std::runtime_error("not the name of a branch or tag");
  const RepositoryMutationLock lifecycle(repository.parent_path());
  requireHostedRepository(repository, project_name);
  const auto all = readDeletedRefs(repository);
  const auto found = std::find_if(all.rbegin(), all.rend(), [&](const DeletedRef& deleted) { return deleted.ref == ref; });
  if (found == all.rend()) throw std::runtime_error("no deleted " + std::string(ref) + " is kept in " + std::string(project_name));
  if (!refObject(repository, std::string(target)).empty()) {
    throw std::runtime_error(std::string(target) + " exists; restore under another name with --as");
  }
  runGitOrThrow({"git", "--git-dir", repository.string(), "update-ref", std::string(target), found->object, ""},
                "restore " + std::string(target));
  runGitOrThrow({"git", "--git-dir", repository.string(), "update-ref", "-d", deletedRefName(*found), found->object},
                "forget the deletion of " + found->ref);
  auto restored = *found;
  restored.ref = target;
  return restored;
}

std::size_t expireDeletedRefs(const std::filesystem::path& repo_root, std::string_view project_name, std::uint64_t now) {
  const auto repository = bareRepositoryPath(repo_root, project_name);
  std::size_t expired = 0;
  const RepositoryMutationLock lifecycle(repository.parent_path());
  for (const auto& deleted : readDeletedRefs(requireHostedRepository(repository, project_name))) {
    if (deleted.deleted_at + kDeletedRefSeconds >= now) continue;
    runGitOrThrow({"git", "--git-dir", repository.string(), "update-ref", "-d", deletedRefName(deleted), deleted.object},
                  "forget the deleted " + deleted.ref);
    ++expired;
  }
  return expired;
}

}  // namespace ckgit
