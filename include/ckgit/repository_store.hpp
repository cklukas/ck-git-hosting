// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/metadata_store.hpp"

namespace ckgit {

// Verifies a configured repository root without accepting a symlink root.
std::filesystem::path validatedRepositoryRoot(const std::filesystem::path& root);

// Forms a repository path only from a validated first-release project name.
std::filesystem::path bareRepositoryPath(const std::filesystem::path& root,
                                         std::string_view project_name);

// A project whose name is already taken, as opposed to a failed creation.
class RepositoryExistsError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Creates a standard bare repository with the product's receive safety
// settings.  The caller must provision the root with its service-account
// ownership and mode.  A dry run validates and returns the proposed path only.
// Throws RepositoryExistsError when the project already exists.
std::filesystem::path createBareRepository(const std::filesystem::path& root,
                                           std::string_view project_name,
                                           std::string_view default_branch,
                                           bool dry_run = false,
                                           const std::optional<std::filesystem::path>& hook_directory = std::nullopt);

// A refused default-branch request. code() is the stable control-protocol
// error code: "noproject" when the project is not a hosted repository, and
// "nobranch" when refs/heads/BRANCH does not exist in it.
class DefaultBranchError : public std::runtime_error {
 public:
  DefaultBranchError(std::string code, const std::string& message)
      : std::runtime_error(message), code_(std::move(code)) {}
  const std::string& code() const { return code_; }

 private:
  std::string code_;
};

// A hosted project's default branch: the branch its bare HEAD names, and
// whether that branch has a commit yet (an empty project's HEAD is unborn).
// branch is std::nullopt when HEAD does not name a valid branch.
struct DefaultBranchStatus {
  std::optional<std::string> branch;
  bool exists{false};
};

// Reads a hosted project's default branch. Throws DefaultBranchError
// ("noproject") when the project is not an existing non-symlink repository.
DefaultBranchStatus readDefaultBranch(const std::filesystem::path& repo_root, std::string_view project_name);

// The result of setDefaultBranch: the branch HEAD named before (std::nullopt
// when it named none) and whether HEAD was changed.
struct DefaultBranchChange {
  std::optional<std::string> previous;
  bool changed{false};
};

// Points a hosted project's HEAD at refs/heads/BRANCH under the repository
// lifecycle lock, so removal cannot race it. Refuses an invalid branch name
// (std::invalid_argument), a missing project or a branch with no commit
// (DefaultBranchError), so HEAD never names a branch that does not exist; Git
// writes the symbolic ref atomically through its lock file. Selecting the
// current default branch changes nothing. A dry run validates only.
DefaultBranchChange setDefaultBranch(const std::filesystem::path& repo_root, std::string_view project_name,
                                     std::string_view branch, bool dry_run = false);

// Renames a repository into durable repo_root/.trash and removes all project
// metadata. Never follows a repository, trash-directory, or metadata symlink.
// The returned path is the retained bare repository; --dry-run only validates.
// A project whose repository is missing is taken off the list of missing ones,
// together with its metadata; the returned path is empty then.
std::filesystem::path removeProject(const std::filesystem::path& repo_root,
                                    const std::filesystem::path& state_root,
                                    std::string_view project_name, bool dry_run = false);

// Whether the directory at repo_root is the one this server keeps its
// repositories in. A disk that is not mounted leaves an empty directory at the
// same path, and every project then looks deleted. The repository root therefore
// carries a marker file (.ckgit-root) with a random identity, and the state
// directory remembers that identity.
struct RepositoryRootIdentity {
  bool confirmed{};    // the marker is there and is the remembered one
  std::string doubt;   // otherwise: what is wrong, one sentence
};
RepositoryRootIdentity inspectRepositoryRoot(const std::filesystem::path& repo_root,
                                             const std::filesystem::path& state_root);
// Gives repo_root a new identity and remembers it. For an administrator who
// knows that this is the right directory although projects are missing from it.
// Deletes nothing.
void adoptRepositoryRoot(const std::filesystem::path& repo_root, const std::filesystem::path& state_root);

// Whether removeProject() removed the project of this name, and none of that
// name was made since. A repository that is gone without this was lost: to a
// stray command, a repair of the file system, or a disk that is not mounted.
bool wasProjectRemoved(const std::filesystem::path& state_root, std::string_view project_name);
// Drops the records of projects that exist again, and makes the ones that a
// version without them did not. Does nothing in a doubtful repository root.
void settleRemovalRecords(const std::filesystem::path& repo_root, const std::filesystem::path& state_root);
// The project of an entry in repo_root/.trash, or nothing for a foreign name.
std::optional<std::string> trashedProject(std::string_view entry);

struct MetadataSweep {
  std::vector<std::string> removed;  // removed projects whose metadata was still there
  std::vector<std::string> kept;     // projects that nobody removed and whose repositories are missing
  std::string doubt;                 // whether this is the right repository root at all
};
// Completes removals that were interrupted. Called by the index sweep. The
// metadata of a repository that is missing for another reason stays: it is
// needed when the repository comes back. A root without the right marker is
// adopted when no project is missing from it, because then nothing can be lost.
MetadataSweep sweepOrphanProjectMetadata(const std::filesystem::path& repo_root,
                                         const std::filesystem::path& state_root);

// Register and record the event while holding the repository lifecycle lock.
// The repository is rechecked inside that lock, so removal/sweep cannot race
// a successful registration into leaving or erasing metadata unexpectedly.
// `work` is the device's report of work it has not uploaded. A repeated report
// of the same folder that carries one is routine and records no event.
void registerHostedCheckout(const std::filesystem::path& repo_root,
                             const std::filesystem::path& state_root,
                             std::string_view project_name, std::string_view client_id,
                             std::string_view encoded_path, bool replace = false,
                             const std::optional<CheckoutWorkReport>& work = std::nullopt);

bool forgetHostedCheckout(const std::filesystem::path& repo_root,
                          const std::filesystem::path& state_root,
                          std::string_view project_name, std::string_view client_id);

// Ignore an event for a repository that was removed while a push or creation
// was finishing. Returns false if the repository is no longer available.
bool appendHostedStateEvent(const std::filesystem::path& repo_root,
                            const std::filesystem::path& state_root,
                            std::string_view kind, std::string_view project_name,
                            std::string_view client_id);

// A branch or tag that an administrator deleted. Its commit stays reachable
// through refs/ckgit/deleted/TIME/..., so Git keeps it, clients do not see it,
// and it can be put back until expireDeletedRefs() forgets it.
struct DeletedRef {
  std::string ref;     // refs/heads/... or refs/tags/...
  std::string object;
  std::uint64_t deleted_at{};
};
constexpr std::uint64_t kDeletedRefSeconds = std::uint64_t{90} * 24 * 60 * 60;

// Deletes one branch or tag. Clients cannot do this (receive.denyDeletes).
// Refuses the default branch. Throws std::runtime_error saying why.
DeletedRef deleteHostedRef(const std::filesystem::path& repo_root, std::string_view project_name,
                           std::string_view ref, std::uint64_t now, bool dry_run = false);
// The deleted branches and tags that can still be restored, the oldest first.
std::vector<DeletedRef> listDeletedRefs(const std::filesystem::path& repo_root, std::string_view project_name);
// Puts back the one deleted last under this name, as `target` when it is not
// empty. Never overwrites an existing branch or tag.
DeletedRef restoreDeletedRef(const std::filesystem::path& repo_root, std::string_view project_name,
                             std::string_view ref, std::string_view target = {});
// Forgets what was deleted before `now` - kDeletedRefSeconds; returns how many.
std::size_t expireDeletedRefs(const std::filesystem::path& repo_root, std::string_view project_name, std::uint64_t now);

}  // namespace ckgit
