// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/git_repository.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include "ckgit/path_utf8.hpp"

#include "ckgit/process.hpp"

namespace ckgit {
namespace {
bool canInspectDirectory(const std::filesystem::path& path, bool enumerate) {
#ifdef _WIN32
  const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_TRAVERSE |
      (enumerate ? FILE_LIST_DIRECTORY : 0), FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  CloseHandle(handle);
  return true;
#else
  return access(path.c_str(), X_OK | (enumerate ? R_OK : 0)) == 0;
#endif
}

std::string trimTrailingNewlines(std::string value) {
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
    value.pop_back();
  }
  return value;
}

std::vector<std::string> splitLines(const std::string& value) {
  std::vector<std::string> lines;
  std::istringstream stream(value);
  for (std::string line; std::getline(stream, line);) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (!line.empty()) {
      lines.push_back(std::move(line));
    }
  }
  return lines;
}

// Inspection is read-only but not free: status on a large working tree or a
// cold disk can take well over the process helper's short default.
constexpr std::chrono::seconds kInspectionTimeout{120};
constexpr std::size_t kStatusOutputLimit = 8 * 1024 * 1024;

constexpr std::size_t kListingOutputLimit = 8 * 1024 * 1024;

ProcessResult git(const std::filesystem::path& path,
                  std::initializer_list<std::string> arguments) {
  std::vector<std::string> command{"git", "-C", pathToUtf8(path)};
  command.insert(command.end(), arguments.begin(), arguments.end());
  return runProcess(command, kInspectionTimeout, kListingOutputLimit);
}

// Says which of the three failure modes happened, with Git's own last line.
std::string describeGitFailure(const ProcessResult& result) {
  if (result.timed_out) {
    return "timed out after " + std::to_string(kInspectionTimeout.count()) + " s";
  }
  if (result.output_truncated) {
    return "output exceeded " + std::to_string(kListingOutputLimit / (1024 * 1024)) + " MiB";
  }
  std::string tail;
  for (const auto& line : splitLines(result.output)) {
    tail = line;
  }
  for (auto& character : tail) {
    if (static_cast<unsigned char>(character) < 0x20 || character == 0x7f) {
      character = ' ';
    }
  }
  if (tail.size() > 200) {
    tail.resize(200);
  }
  return "exit code " + std::to_string(result.exit_code) + (tail.empty() ? "" : ": " + tail);
}

std::string requireGitOutput(const std::filesystem::path& path,
                             std::initializer_list<std::string> arguments,
                             std::string_view operation) {
  const ProcessResult result = git(path, arguments);
  if (result.timed_out || result.output_truncated || result.exit_code != 0) {
    throw std::runtime_error("Git could not " + std::string(operation) + " for " +
                             pathToUtf8(path) + " (" + describeGitFailure(result) + ")");
  }
  return trimTrailingNewlines(result.output);
}

// A `.git` directory without HEAD is debris Git itself ignores, for example
// the leftover socket of a file monitor after the repository was removed.
bool isRepositoryEntry(const std::filesystem::path& git_entry, const std::filesystem::file_status& status) {
  if (std::filesystem::is_regular_file(status)) {
    return true;  // A worktree or submodule gitfile.
  }
  std::error_code error;
  return std::filesystem::is_directory(status) &&
         std::filesystem::is_regular_file(std::filesystem::symlink_status(git_entry / "HEAD", error));
}

std::filesystem::path canonicalDirectory(const std::filesystem::path& path) {
  std::error_code error;
  const auto resolved = std::filesystem::canonical(path, error);
  if (error) {
    throw std::runtime_error("cannot resolve " + pathToUtf8(path) + ": " + error.message());
  }
  return resolved;
}

bool globMatches(std::string_view pattern, std::string_view value) {
  std::size_t pattern_index = 0;
  std::size_t value_index = 0;
  std::size_t star_index = std::string_view::npos;
  std::size_t star_value_index = 0;
  while (value_index < value.size()) {
    if (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
      star_index = pattern_index++;
      star_value_index = value_index;
    } else if (pattern_index < pattern.size() && pattern[pattern_index] == value[value_index]) {
      ++pattern_index;
      ++value_index;
    } else if (star_index != std::string_view::npos) {
      pattern_index = star_index + 1;
      value_index = ++star_value_index;
    } else {
      return false;
    }
  }
  while (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
    ++pattern_index;
  }
  return pattern_index == pattern.size();
}

bool isExcluded(const std::filesystem::path& entry, const std::filesystem::path& root,
                const std::vector<std::string>& exclusions) {
  std::error_code error;
  const auto relative = std::filesystem::relative(entry, root, error);
  if (error) {
    return false;
  }
  const auto utf8 = relative.generic_u8string();
  const std::string candidate(utf8.begin(), utf8.end());
  for (const auto& pattern : exclusions) {
    if (globMatches(pattern, candidate)) {
      return true;
    }
    // A leading */ is conventionally used to mean any directory depth,
    // including the configured scan root itself.
    if (pattern.rfind("*/", 0) == 0 && globMatches(std::string_view(pattern).substr(2), candidate)) {
      return true;
    }
  }
  return false;
}

}  // namespace

DiscoveryResult discoverWorkingTrees(const std::vector<std::filesystem::path>& roots,
                                     const std::vector<std::string>& exclusions) {
  DiscoveryResult result;
  std::set<std::filesystem::path> found;
  for (const auto& requested_root : roots) {
    std::error_code error;
    const auto root = std::filesystem::canonical(requested_root, error);
    if (error || !std::filesystem::is_directory(root, error)) {
      result.warnings.push_back("unavailable scan root: " + pathToUtf8(requested_root));
      continue;
    }
    if (!canInspectDirectory(root, true)) {
      // The iterator below skips permission errors silently; an unreadable
      // root must not look like a root without repositories.
      result.warnings.push_back("unreadable scan root: " + pathToUtf8(requested_root));
      continue;
    }

    std::filesystem::recursive_directory_iterator iterator(
        root, std::filesystem::directory_options::skip_permission_denied, error);
    if (error) {
      result.warnings.push_back("cannot scan root: " + pathToUtf8(root));
      continue;
    }
    const std::filesystem::recursive_directory_iterator end;
    while (iterator != end) {
      const auto entry = *iterator;
      const auto status = entry.symlink_status(error);
      if (error) {
        result.warnings.push_back("cannot inspect: " + pathToUtf8(entry.path()));
        error.clear();
        iterator.increment(error);
        continue;
      }
      if (isExcluded(entry.path(), root, exclusions)) {
        if (std::filesystem::is_directory(status)) {
          iterator.disable_recursion_pending();
        }
      } else if (std::filesystem::is_symlink(status)) {
        if (entry.is_directory(error)) {
          iterator.disable_recursion_pending();
        }
      } else if (entry.path().filename() == ".git" && isRepositoryEntry(entry.path(), status)) {
        std::error_code parent_error;
        const auto parent = std::filesystem::canonical(entry.path().parent_path(), parent_error);
        if (parent_error) {
          result.warnings.push_back("cannot resolve repository: " +
                                    pathToUtf8(entry.path().parent_path()));
        } else {
          found.insert(parent);
        }
        if (std::filesystem::is_directory(status)) {
          iterator.disable_recursion_pending();
        }
      }
      iterator.increment(error);
      if (error) {
        result.warnings.push_back("cannot continue scan at: " + pathToUtf8(entry.path()));
        error.clear();
      }
    }
  }
  result.repositories.assign(found.begin(), found.end());
  return result;
}

bool hasRepositoryContext(const std::filesystem::path& requested_path) {
  auto path = canonicalDirectory(requested_path);
  if (!std::filesystem::is_directory(path)) {
    throw std::runtime_error(pathToUtf8(path) + " is not a directory");
  }
  for (;;) {
    if (!canInspectDirectory(path, false)) {
      throw std::runtime_error("cannot inspect directory: " + pathToUtf8(path));
    }
    std::error_code error;
    const auto metadata = std::filesystem::symlink_status(path / ".git", error);
    if (error && error != std::errc::no_such_file_or_directory) {
      throw std::runtime_error("cannot inspect Git metadata: " + pathToUtf8((path / ".git")) +
                               ": " + error.message());
    }
    // symlink_status also recognizes a dangling .git symlink. An invalid
    // marker must still select normal repository inspection and its error.
    if (std::filesystem::exists(metadata)) {
      return true;
    }
    error.clear();
    const bool head = std::filesystem::exists(
        std::filesystem::symlink_status(path / "HEAD", error));
    if (error && error != std::errc::no_such_file_or_directory) {
      throw std::runtime_error("cannot inspect Git HEAD: " + pathToUtf8(path) + ": " + error.message());
    }
    if (head) {
      const bool objects = std::filesystem::is_directory(path / "objects", error);
      if (error && error != std::errc::no_such_file_or_directory) {
        throw std::runtime_error("cannot inspect Git objects: " + pathToUtf8(path) + ": " + error.message());
      }
      error.clear();
      const bool refs = std::filesystem::is_directory(path / "refs", error);
      if (error && error != std::errc::no_such_file_or_directory) {
        throw std::runtime_error("cannot inspect Git refs: " + pathToUtf8(path) + ": " + error.message());
      }
      if (objects && refs) {
        return true;
      }
    }
    const auto parent = path.parent_path();
    if (parent == path) {
      return false;
    }
    path = parent;
  }
}

DiscoveryResult discoverImmediateWorkingTrees(const std::filesystem::path& folder) {
  DiscoveryResult result;
  const auto root = canonicalDirectory(folder);
  if (!std::filesystem::is_directory(root)) {
    throw std::runtime_error(pathToUtf8(root) + " is not a directory");
  }
  if (!canInspectDirectory(root, true)) {
    throw std::runtime_error("unreadable scan folder: " + pathToUtf8(root));
  }
  std::error_code error;
  std::filesystem::directory_iterator iterator(root, error);
  if (error) {
    throw std::runtime_error("cannot scan folder: " + pathToUtf8(root) + ": " + error.message());
  }
  const std::filesystem::directory_iterator end;
  while (iterator != end) {
    const auto child = iterator->path();
    const auto inspect_child = [&] {
      const auto status = iterator->symlink_status(error);
      if (error) {
        result.warnings.push_back("cannot inspect: " + pathToUtf8(child) + ": " + error.message());
        return;
      }
      if (!std::filesystem::is_directory(status)) {
        return;
      }
      if (!canInspectDirectory(child, true)) {
        result.warnings.push_back("unreadable directory: " + pathToUtf8(child));
        return;
      }
      const auto git_entry = child / ".git";
      const auto git_status = std::filesystem::symlink_status(git_entry, error);
      if (error && error != std::errc::no_such_file_or_directory) {
        result.warnings.push_back("cannot inspect: " + pathToUtf8(git_entry) + ": " + error.message());
        return;
      }
      if (!std::filesystem::exists(git_status)) {
        return;
      }
      if (std::filesystem::is_symlink(git_status)) {
        result.warnings.push_back("skipping symlinked Git metadata: " + pathToUtf8(git_entry));
        return;
      }
      if (!isRepositoryEntry(git_entry, git_status)) {
        result.warnings.push_back("malformed Git metadata: " + pathToUtf8(git_entry));
        return;
      }
      try {
        const auto repository_root = canonicalDirectory(requireGitOutput(
            child, {"rev-parse", "--show-toplevel"}, "find repository root"));
        if (repository_root != child) {
          result.warnings.push_back("not a repository root: " + pathToUtf8(child));
          return;
        }
        result.repositories.push_back(child);
      } catch (const std::exception& exception) {
        result.warnings.push_back("cannot inspect repository: " + pathToUtf8(child) + ": " + exception.what());
      }
    };
    inspect_child();
    error.clear();
    iterator.increment(error);
    if (error) {
      result.warnings.push_back("cannot continue scan after: " + pathToUtf8(child) + ": " + error.message());
      break;
    }
  }
  std::sort(result.repositories.begin(), result.repositories.end());
  std::sort(result.warnings.begin(), result.warnings.end());
  return result;
}

namespace {

// The unfinished operation a working tree's metadata directory records. An
// unreadable directory is an error, never "nothing in progress".
std::string operationInProgress(const std::filesystem::path& git_directory) {
  const auto present = [&](const std::filesystem::path& marker) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(git_directory / marker, error);
    if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory) {
      throw std::runtime_error("cannot inspect an unfinished Git operation in " + pathToUtf8(git_directory) + ": " +
                               error.message());
    }
    return std::filesystem::exists(status);
  };
  if (present("rebase-merge")) return "rebase";
  if (present("rebase-apply")) return present(std::filesystem::path("rebase-apply") / "applying") ? "am" : "rebase";
  if (present("MERGE_HEAD")) return "merge";
  if (present("CHERRY_PICK_HEAD")) return "cherry-pick";
  if (present("REVERT_HEAD")) return "revert";
  // Between two commits of a sequence neither head exists, only the plan.
  if (present("sequencer")) return "cherry-pick";
  if (present("BISECT_LOG")) return "bisect";
  return {};
}

// First line of a small metadata file; empty when it does not exist.
std::string firstLine(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  std::string line;
  if (input && std::getline(input, line) && !line.empty() && line.back() == '\r') line.pop_back();
  return line;
}

std::string withoutBranchPrefix(std::string name) {
  constexpr std::string_view kPrefix{"refs/heads/"};
  if (name.rfind(kPrefix, 0) == 0) name.erase(0, kPrefix.size());
  return name;
}

void readWorkingTreePaths(const std::filesystem::path& path, RepositoryAudit* audit) {
  const auto answer = requireGitOutput(
      path, {"rev-parse", "--is-inside-work-tree", "--show-toplevel", "--absolute-git-dir", "--git-common-dir"},
      "identify a working tree");
  auto lines = splitLines(answer);
  if (lines.size() != 4) {
    // A folder name containing a line break: ask for each value by itself.
    lines = {requireGitOutput(path, {"rev-parse", "--is-inside-work-tree"}, "identify a working tree"),
             requireGitOutput(path, {"rev-parse", "--show-toplevel"}, "find the repository root"),
             requireGitOutput(path, {"rev-parse", "--absolute-git-dir"}, "find the repository metadata"),
             requireGitOutput(path, {"rev-parse", "--git-common-dir"}, "find the shared repository metadata")};
  }
  if (lines[0] != "true") throw std::runtime_error(pathToUtf8(path) + " is not a Git working tree");
  audit->path = canonicalDirectory(pathFromUtf8(lines[1]));
  audit->git_directory = canonicalDirectory(pathFromUtf8(lines[2]));
  auto common = pathFromUtf8(lines[3]);
  if (common.is_relative()) common = path / common;
  audit->common_directory = canonicalDirectory(common);
}

// One status run answers what HEAD is, how much is uncommitted, and how many
// stashes exist.
void readWorkingTreeStatus(RepositoryAudit* audit) {
  const ProcessResult porcelain = runProcess(
      {"git", "--no-optional-locks", "-C", pathToUtf8(audit->path), "status", "--porcelain=v2", "--branch",
       "--no-ahead-behind", "--show-stash", "--untracked-files=normal"},
      kInspectionTimeout, kStatusOutputLimit);
  if (porcelain.timed_out || porcelain.exit_code != 0) {
    throw std::runtime_error("Git could not read worktree status for " + pathToUtf8(audit->path) + " (" +
                             describeGitFailure(porcelain) + ")");
  }
  constexpr std::string_view kCommit{"# branch.oid "};
  constexpr std::string_view kBranch{"# branch.head "};
  constexpr std::string_view kStash{"# stash "};
  for (const auto& line : splitLines(porcelain.output)) {
    if (line.rfind(kCommit, 0) == 0) {
      const auto commit = line.substr(kCommit.size());
      if (commit != "(initial)") audit->head_commit = commit;
    } else if (line.rfind(kBranch, 0) == 0) {
      const auto branch = line.substr(kBranch.size());
      if (branch == "(detached)") audit->detached_head = true;
      else audit->current_branch = branch;
    } else if (line.rfind(kStash, 0) == 0) {
      const auto count = line.substr(kStash.size());
      static_cast<void>(std::from_chars(count.data(), count.data() + count.size(), audit->work.stashes));
    } else if (line.rfind("1 ", 0) == 0 || line.rfind("2 ", 0) == 0) {
      ++audit->work.changed;
      // "1 XY SCMU ...": changed in the working tree only, and there only in
      // the commit a submodule has checked out.
      if (line.rfind("1 .M SC.. ", 0) == 0) ++audit->moved_submodules;
    } else if (line.rfind("u ", 0) == 0) {
      ++audit->work.changed;
      ++audit->work.conflicted;
    } else if (line.rfind("? ", 0) == 0) {
      ++audit->work.untracked;
    }
  }
  if (!audit->detached_head && audit->current_branch.empty()) {
    throw std::runtime_error("Git could not inspect HEAD for " + pathToUtf8(audit->path));
  }
  // A truncated listing still proves the tree is dirty; only the count is a lower bound.
  audit->changed_entries = audit->work.changed + audit->work.untracked;
  audit->changed_entries_truncated = porcelain.output_truncated;
}

void readRefs(const std::string& tracking_remote, RepositoryAudit* audit) {
  std::vector<std::string> command{
      "git", "-C", pathToUtf8(audit->path), "for-each-ref",
      "--format=%(refname)%00%(objectname)%00%(HEAD)%00%(symref)%00%(worktreepath)%00",
      "refs/heads", "refs/tags", "refs/stash"};
  const std::string tracking_prefix = "refs/remotes/" + tracking_remote + "/";
  if (!tracking_remote.empty()) command.push_back("refs/remotes/" + tracking_remote);
  const ProcessResult listing = runProcess(command, kInspectionTimeout, kListingOutputLimit);
  if (listing.timed_out || listing.output_truncated || listing.exit_code != 0) {
    throw std::runtime_error("Git could not read local refs for " + pathToUtf8(audit->path) + " (" +
                             describeGitFailure(listing) + ")");
  }
  const std::string& output = listing.output;
  std::size_t start = 0;
  while (start < output.size()) {
    std::array<std::string, 5> fields;
    for (auto& field : fields) {
      const auto end = output.find('\0', start);
      if (end == std::string::npos) {
        throw std::runtime_error("Git returned an invalid ref record for " + pathToUtf8(audit->path));
      }
      field = output.substr(start, end - start);
      start = end + 1;
    }
    if (start >= output.size() || output[start] != '\n') {
      throw std::runtime_error("Git returned an invalid ref record for " + pathToUtf8(audit->path));
    }
    ++start;
    auto& [name, object_id, head, symbolic, working_tree] = fields;
    if (name.rfind("refs/heads/", 0) == 0) {
      const auto branch = name.substr(11);
      if (!symbolic.empty()) audit->symbolic_branches.emplace(branch, symbolic);
      if (head == "*" && audit->detached_head) {
        // A branch literally named "(detached)" reads like a detached HEAD in
        // the status header; the ref listing knows better.
        audit->detached_head = false;
        audit->current_branch = branch;
      }
      if (!working_tree.empty()) audit->checked_out[branch].push_back(working_tree);
      audit->branches.push_back({name, object_id});
    } else if (name.rfind("refs/tags/", 0) == 0) {
      audit->tags.push_back({name, object_id});
    } else if (name == "refs/stash") {
      // Git before 2.35 does not count stashes in its status.
      audit->work.stashes = std::max<std::size_t>(audit->work.stashes, 1);
    } else if (!tracking_remote.empty() && name.rfind(tracking_prefix, 0) == 0) {
      if (!symbolic.empty()) audit->symbolic_tracking.push_back(name);
      audit->tracking.push_back({name, object_id});
    }
  }
}

// The ref listing names one working tree for each branch, but the same branch
// can be checked out in several.
void readLinkedWorkingTrees(RepositoryAudit* audit) {
  std::error_code error;
  if (std::filesystem::is_empty(audit->common_directory / "worktrees", error) || error) return;
  constexpr std::string_view kPath{"worktree "};
  constexpr std::string_view kBranch{"branch refs/heads/"};
  std::string path;
  audit->checked_out.clear();
  for (const auto& line : splitLines(requireGitOutput(audit->path, {"worktree", "list", "--porcelain"},
                                                      "list the working trees of " + pathToUtf8(audit->path)))) {
    if (line.rfind(kPath, 0) == 0) path = line.substr(kPath.size());
    else if (line.rfind(kBranch, 0) == 0) audit->checked_out[line.substr(kBranch.size())].push_back(path);
  }
}

// Whether a fetch mapping such as "+refs/heads/*:refs/remotes/ckgit/*" writes
// anything but the remote's own remote-tracking branches.
bool mapsElsewhere(const std::string& refspec, const std::string& remote_name) {
  const auto separator = refspec.find(':');
  if (separator == std::string::npos || separator + 1 == refspec.size() || refspec.front() == '^') return false;
  return refspec.compare(separator + 1, 14 + remote_name.size(), "refs/remotes/" + remote_name + "/") != 0;
}

// The first of the longest matching rules decides, as in Git.
std::optional<std::string> applyRewrites(const std::vector<UrlRewrite>& rules, const std::string& url, bool push_only) {
  const UrlRewrite* chosen = nullptr;
  for (const auto& rule : rules) {
    if (rule.push_only == push_only && url.rfind(rule.prefix, 0) == 0 &&
        (chosen == nullptr || rule.prefix.size() > chosen->prefix.size())) {
      chosen = &rule;
    }
  }
  if (chosen == nullptr) return std::nullopt;
  return chosen->base + url.substr(chosen->prefix.size());
}

std::string lowerCase(std::string text) {
  for (auto& character : text) {
    if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
  }
  return text;
}

void readConfiguration(const std::string& tracking_remote, RepositoryAudit* audit) {
  const ProcessResult listing = git(audit->path, {"config", "--null", "--get-regexp",
      "^(remote\\..*\\.(url|pushurl|fetch)|url\\..*\\.(push)?insteadof|core\\.(sshcommand|ignorecase))$"});
  // Exit status 1 means that nothing matched.
  if (listing.timed_out || listing.output_truncated || (listing.exit_code != 0 && listing.exit_code != 1)) {
    throw std::runtime_error("Git could not read remotes for " + pathToUtf8(audit->path) + " (" +
                             describeGitFailure(listing) + ")");
  }
  if (listing.exit_code == 1) return;
  struct Addresses {
    std::vector<std::string> url, pushurl;
  };
  std::map<std::string, Addresses> remotes;
  for (std::size_t start = 0; start < listing.output.size();) {
    const auto end = listing.output.find('\0', start);
    if (end == std::string::npos) {
      throw std::runtime_error("Git returned an invalid configuration record for " + pathToUtf8(audit->path));
    }
    const auto record = listing.output.substr(start, end - start);
    start = end + 1;
    const auto separator = record.find('\n');
    const auto key = record.substr(0, separator);
    const auto value = separator == std::string::npos ? std::string{} : record.substr(separator + 1);
    // <section>.<name>.<variable>: only the name may contain further dots.
    const auto first = key.find('.');
    const auto last = key.rfind('.');
    const auto section = key.substr(0, first);
    const auto variable = key.substr(last + 1);
    const auto name = first == last ? std::string{} : key.substr(first + 1, last - first - 1);
    if (variable == "sshcommand") {
      audit->ssh_command_configured = !value.empty();
    } else if (variable == "ignorecase") {
      // A key without a value means true.
      const auto word = separator == std::string::npos ? "true" : lowerCase(value);
      audit->ignores_case = word == "true" || word == "yes" || word == "on" || word == "1";
    } else if (section == "url") {
      audit->url_rewrites.push_back({name, value, variable == "pushinsteadof"});
    } else if (variable == "fetch") {
      if (name == tracking_remote && mapsElsewhere(value, name)) audit->tracking_mapped_elsewhere = true;
    } else {
      auto& known = variable == "url" ? remotes[name].url : remotes[name].pushurl;
      // Since Git 2.46 an empty value clears the addresses given before it.
      if (value.empty()) known.clear();
      else known.push_back(value);
    }
  }
  for (const auto& [name, addresses] : remotes) {
    for (const auto& url : addresses.url) audit->remotes.push_back(parseRemoteUrl(name, rewrittenUrl(*audit, url, false)));
    // Addresses for pushing replace the ordinary ones: those configured as
    // such, else the ones a pushInsteadOf rule makes, else the ordinary ones.
    std::vector<std::string> push;
    for (const auto& url : addresses.pushurl) push.push_back(rewrittenUrl(*audit, url, false));
    if (push.empty()) {
      for (const auto& url : addresses.url) {
        if (auto rewritten = applyRewrites(audit->url_rewrites, url, true)) push.push_back(std::move(*rewritten));
      }
    }
    if (push.empty()) {
      for (const auto& url : addresses.url) push.push_back(rewrittenUrl(*audit, url, false));
    }
    for (const auto& url : push) audit->push_remotes.push_back(parseRemoteUrl(name, url));
  }
}

// The full name of what a branch really is, spelled so that two names for one
// thing compare equal.
std::string branchIdentity(const RepositoryAudit& audit, const std::string& branch) {
  const auto target = audit.symbolic_branches.find(branch);
  const auto name = target == audit.symbolic_branches.end() ? "refs/heads/" + branch : target->second;
  return audit.ignores_case ? lowerCase(name) : name;
}

}  // namespace

RepositoryAudit inspectRepository(const std::filesystem::path& input_path, const std::string& tracking_remote) {
  RepositoryAudit audit;
  readWorkingTreePaths(canonicalDirectory(input_path), &audit);
  std::error_code error;
  audit.linked_worktree = std::filesystem::is_regular_file(
      std::filesystem::symlink_status(audit.path / ".git", error));
  readWorkingTreeStatus(&audit);
  readRefs(tracking_remote, &audit);
  readLinkedWorkingTrees(&audit);
  readConfiguration(tracking_remote, &audit);
  audit.work.operation = operationInProgress(audit.git_directory);
  error.clear();
  audit.shallow = std::filesystem::exists(audit.common_directory / "shallow", error) &&
                  std::filesystem::file_size(audit.common_directory / "shallow", error) != 0;
  if (audit.detached_head && !audit.head_commit.empty()) {
    const auto count = requireGitOutput(
        audit.path, {"rev-list", "--count", audit.head_commit, "--not", "--branches", "--tags", "--remotes"},
        "count the commits of a detached HEAD");
    static_cast<void>(std::from_chars(count.data(), count.data() + count.size(), audit.work.detached_commits));
  }
  return audit;
}

RepositoryAudit inspectDiscoveredRepository(const std::filesystem::path& path, const std::string& tracking_remote) {
  const auto requested = canonicalDirectory(path);
  RepositoryAudit audit = inspectRepository(requested, tracking_remote);
  if (audit.path != requested) {
    throw std::runtime_error(pathToUtf8(requested) + " is not a repository root; its .git entry is stale and Git resolves it to " +
                             pathToUtf8(audit.path));
  }
  return audit;
}

std::optional<std::string> branchInUse(const RepositoryAudit& audit, const std::string& branch, bool elsewhere) {
  const auto identity = branchIdentity(audit, branch);
  const auto is_branch = [&](const std::string& name) { return !name.empty() && branchIdentity(audit, name) == identity; };
  // After `git checkout Main` on a disk that ignores case, HEAD says Main while
  // the branch is listed as main, and Git's listing shows no use of it.
  if (!elsewhere && !audit.detached_head && is_branch(audit.current_branch)) {
    return "checked out in " + pathToUtf8(audit.path) + (audit.current_branch == branch ? "" : " as " + audit.current_branch);
  }
  std::vector<std::pair<std::string, std::string>> users;  // folder and branch name
  for (const auto& [name, folders] : audit.checked_out) {
    if (!is_branch(name)) continue;
    for (const auto& folder : folders) users.emplace_back(folder, name);
  }
  // Exactly one of them is this working tree. Git does not necessarily list it
  // under the path it was found at, so their number decides.
  if (users.size() > (elsewhere ? 1U : 0U)) {
    const auto other = std::find_if(users.begin(), users.end(), [&](const auto& user) {
      std::error_code error;
      return !elsewhere || !std::filesystem::equivalent(pathFromUtf8(user.first), audit.path, error);
    });
    const auto& [folder, name] = other == users.end() ? users.back() : *other;
    return "checked out in " + folder + (name == branch ? "" : " as " + name);
  }
  std::vector<std::filesystem::path> metadata{audit.common_directory};
  std::error_code error;
  std::filesystem::directory_iterator iterator(audit.common_directory / "worktrees", error);
  for (const std::filesystem::directory_iterator end; !error && iterator != end; iterator.increment(error)) {
    metadata.push_back(iterator->path());
  }
  for (const auto& directory : metadata) {
    for (const char* rebase : {"rebase-merge", "rebase-apply"}) {
      if (is_branch(withoutBranchPrefix(firstLine(directory / rebase / "head-name")))) {
        return "being rebased (" + pathToUtf8(directory / rebase) + ")";
      }
    }
    // `git rebase --update-refs` moves these branches when it finishes. The
    // file holds groups of three lines, each starting with the branch.
    std::ifstream pending(directory / "rebase-merge" / "update-refs", std::ios::binary);
    std::string line;
    for (std::size_t index = 0; std::getline(pending, line); ++index) {
      if (index % 3 == 0 && line.rfind("refs/heads/", 0) == 0 && is_branch(line.substr(11))) {
        return "part of an unfinished rebase (" + pathToUtf8(directory / "rebase-merge") + ")";
      }
    }
    if (is_branch(withoutBranchPrefix(firstLine(directory / "BISECT_START")))) {
      return "being bisected (" + pathToUtf8(directory) + ")";
    }
  }
  return std::nullopt;
}

std::string rewrittenUrl(const RepositoryAudit& audit, const std::string& url, bool push) {
  if (push) {
    if (auto rewritten = applyRewrites(audit.url_rewrites, url, true)) return *rewritten;
  }
  return applyRewrites(audit.url_rewrites, url, false).value_or(url);
}

std::string describeOperation(const std::string& operation) {
  if (operation == "am") return "applying mailed patches (git am)";
  if (operation == "bisect") return "a bisect";
  return "a " + operation;
}

}  // namespace ckgit
