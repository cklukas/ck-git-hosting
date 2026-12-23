// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "ckgit/remote_url.hpp"

namespace ckgit {

struct RefTip {
  std::string name;
  std::string object_id;
};

// Work a checkout holds that no push can carry: it exists only in this folder.
struct CheckoutWork {
  std::size_t changed{0};     // tracked entries differing from HEAD or the index
  std::size_t conflicted{0};  // how many of those are unmerged
  std::size_t untracked{0};
  std::size_t stashes{0};
  // Commits only a detached HEAD reaches: on no branch, tag, or
  // remote-tracking branch, so switching away leaves them unnamed.
  std::size_t detached_commits{0};
  // The unfinished Git operation ("merge", "rebase", "am", "cherry-pick",
  // "revert", or "bisect"); empty when there is none.
  std::string operation;
};

// One url.<base>.insteadOf or url.<base>.pushInsteadOf setting: an address that
// starts with `prefix` starts with `base` instead when Git connects.
struct UrlRewrite {
  std::string base;
  std::string prefix;
  bool push_only{false};
};

struct RepositoryAudit {
  std::filesystem::path path;
  std::string current_branch;
  // The commit HEAD names; empty on a branch without a commit.
  std::string head_commit;
  bool detached_head{false};
  // A linked worktree shares its object store with another checkout, so it
  // is a weaker candidate for the canonical checkout of a project.
  bool linked_worktree{false};
  std::size_t changed_entries{0};
  // True when the worktree status was larger than the bounded capture; the
  // count is then a lower bound rather than exact.
  bool changed_entries_truncated{false};
  // How many changed entries are nothing but a submodule whose checked-out
  // commit is not the recorded one: no file differs, and nothing is staged.
  std::size_t moved_submodules{0};
  CheckoutWork work;
  std::vector<RefTip> branches;
  std::vector<RefTip> tags;
  // Every address of every remote as Git would contact it, and where
  // `git push` sends that remote's refs: pushurl and pushInsteadOf can name
  // another place.
  std::vector<RemoteUrl> remotes;
  std::vector<RemoteUrl> push_remotes;
  std::vector<UrlRewrite> url_rewrites;
  // The fetch mapping of the remote named in the inspection leads outside
  // refs/remotes/<remote>/. `git push` updates what a mapping names, so it
  // could move a local branch.
  bool tracking_mapped_elsewhere{false};
  // The remote-tracking branches of the remote named in the inspection, and
  // those among them that are symbolic (usually only <remote>/HEAD).
  std::vector<RefTip> tracking;
  std::vector<std::string> symbolic_tracking;
  // Branches that are only another name for a reference (symbolic), with that
  // reference. Whoever writes one of them moves what it stands for.
  std::map<std::string, std::string> symbolic_branches;
  // Branches checked out in any working tree of this repository, with the
  // paths of those working trees.
  std::map<std::string, std::vector<std::string>> checked_out;
  // This disk does not tell upper and lower case apart, so two branches whose
  // names differ in nothing else share one file.
  bool ignores_case{false};
  // This working tree's own metadata directory and the one shared by all
  // working trees of the repository; equal unless this is a linked worktree.
  std::filesystem::path git_directory;
  std::filesystem::path common_directory;
  // History ends early in a shallow clone.
  bool shallow{false};
  // The user chose an SSH command for this repository (core.sshCommand).
  bool ssh_command_configured{false};
};

struct DiscoveryResult {
  std::vector<std::filesystem::path> repositories;
  std::vector<std::string> warnings;
};

// Finds working trees below explicit roots.  The walk never follows symlinks,
// and detects both normal repositories and linked worktrees.
DiscoveryResult discoverWorkingTrees(
    const std::vector<std::filesystem::path>& roots,
    const std::vector<std::string>& exclusions = {});

// Finds only the requested folder's immediate child working trees. Symlinked
// children are skipped, and malformed or unreadable candidates are warnings.
DiscoveryResult discoverImmediateWorkingTrees(const std::filesystem::path& folder);

// True when this directory or an ancestor contains Git repository metadata,
// including a bare repository or a broken .git entry. This deliberately keeps
// a damaged checkout from being mistaken for a folder to publish in bulk.
// An unavailable or non-directory path is an error.
bool hasRepositoryContext(const std::filesystem::path& path);

// Reads Git state only.  No fetch, refresh, checkout, or configuration write is
// performed by this function.  Like Git itself, a path inside a working tree
// resolves to that tree's root. `tracking_remote` also lists that remote's
// remote-tracking branches. A checkout costs a fixed four Git processes,
// however many remotes and refs it has, and a fifth if it has linked working
// trees.
RepositoryAudit inspectRepository(const std::filesystem::path& path, const std::string& tracking_remote = {});

// For discovered candidates: the path must be the root of its own working
// tree.  A stale `.git` entry inside another repository would otherwise be
// reported as a second checkout of the surrounding project.
RepositoryAudit inspectDiscoveredRepository(const std::filesystem::path& path,
                                            const std::string& tracking_remote = {});

// Why moving a local branch would disturb a working tree: it is checked out
// in one, or an unfinished rebase or bisect there will come back to it. The
// answer covers every name that leads to the same branch. nullopt when no
// working tree of the repository uses it. For the branch checked out here,
// `elsewhere` asks about the other working trees only.
std::optional<std::string> branchInUse(const RepositoryAudit& audit, const std::string& branch, bool elsewhere = false);

// Where Git connects for an address given to `git fetch` or `git push`, after
// the user's rewriting rules.
std::string rewrittenUrl(const RepositoryAudit& audit, const std::string& url, bool push);

// A one-line description of the unfinished operation for people ("a rebase").
std::string describeOperation(const std::string& operation);

}  // namespace ckgit
