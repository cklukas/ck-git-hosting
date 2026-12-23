// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

// A small server with hosted projects, and what the tests of backups and
// restores look at.

#include "ckgit/backup_schedule.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/recovery.hpp"
#include "ckgit/repository_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "test_support.hpp"

namespace ckgit_test {

inline std::string run(std::vector<std::string> command, bool must_succeed = true) {
  const auto result = ckgit::runProcess(command, std::chrono::seconds(120), 4 * 1024 * 1024);
  std::string text;
  for (const auto& part : command) text += part + " ";
  require(!must_succeed || result.exit_code == 0, text + "failed: " + result.output);
  auto output = result.output;
  while (!output.empty() && output.back() == '\n') output.pop_back();
  return result.exit_code == 0 ? output : std::string{};
}

inline std::string git(const fs::path& repository, std::vector<std::string> arguments, bool must_succeed = true) {
  arguments.insert(arguments.begin(), {"git", "-C", repository.string(), "-c", "user.name=Test", "-c", "user.email=test@example.org"});
  return run(arguments, must_succeed);
}

inline ino_t inodeOf(const fs::path& path) {
  struct stat status {};
  require(lstat(path.c_str(), &status) == 0, "cannot inspect " + path.string());
  return status.st_ino;
}

template <typename Action>
inline std::string errorOf(Action action) {
  try {
    action();
  } catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

inline bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// A server with hosted projects and one checkout that pushes to them.
struct Server {
  fs::path root, repos, state, work, backups;
  int commits = 0;

  explicit Server(const fs::path& directory) : root(privateDirectory(directory)) {
    repos = privateDirectory(root / "repos");
    state = privateDirectory(root / "state");
    backups = privateDirectory(root / "backups");
    work = root / "work";
    // What the server does when it starts.
    ckgit::adoptRepositoryRoot(repos, state);
    run({"git", "init", "-q", "--initial-branch=main", work.string()});
    commit();
  }

  fs::path bare(const std::string& project) const { return repos / (project + ".git"); }
  ckgit::RecoveryPaths paths() const { return {repos, state, std::nullopt}; }

  void create(const std::string& project) {
    ckgit::createBareRepository(repos, project, "main");
    push(project);
  }

  std::string commit() {
    ++commits;
    writeFile(work / ("file" + std::to_string(commits)), std::string(4000, 'a') + std::to_string(commits) + "\n");
    git(work, {"add", "-A"});
    git(work, {"commit", "-q", "-m", "commit " + std::to_string(commits)});
    return git(work, {"rev-parse", "HEAD"});
  }

  // A push the way the SSH dispatcher runs one: Git, then the event, which
  // needs the lock on the repository root.
  void push(const std::string& project, const std::string& target = "main") {
    git(work, {"push", "-q", bare(project).string(), "HEAD:refs/heads/" + target});
    static_cast<void>(ckgit::appendHostedStateEvent(repos, state, "git-push", project, "laptop"));
  }

  std::string tip(const std::string& project, const std::string& ref = "refs/heads/main") const {
    return git(bare(project), {"rev-parse", "--verify", "--quiet", ref}, false);
  }

  ckgit::BackupSchedule schedule(std::uint64_t time) const {
    ckgit::BackupSchedule result;
    result.paths = paths();
    result.settings.root = backups;
    result.clock = [time] { return time; };
    result.clock_synchronised = [] { return true; };
    return result;
  }
};

inline std::string backedUp(const fs::path& backup, const std::string& project, const std::string& ref = "refs/heads/main") {
  return git(backup / "repositories" / (project + ".git"), {"rev-parse", "--verify", "--quiet", ref}, false);
}

inline std::vector<fs::path> packs(const fs::path& repository) {
  std::vector<fs::path> result;
  for (const auto& entry : fs::directory_iterator(repository / "objects" / "pack")) {
    if (entry.path().extension() == ".pack") result.push_back(entry.path());
  }
  std::sort(result.begin(), result.end());
  return result;
}

inline std::vector<std::string> setNames(const fs::path& root) {
  std::vector<std::string> result;
  for (const auto& set : ckgit::listBackupSets(root)) result.push_back(set.name);
  return result;
}

inline bool holdsLeftovers(const fs::path& root) {
  return std::any_of(fs::directory_iterator(root), fs::directory_iterator{}, [](const fs::directory_entry& entry) {
    const auto name = entry.path().filename().string();
    return name.starts_with(".ckgit-recovery-") || name.starts_with(".ckgit-copy-");
  });
}

// Flips one byte and keeps the size and the time. The first object of a pack is
// a commit, the last one the content of a file.
enum class Damage { kFirstObject, kLastObject };
inline void damage(const fs::path& path, Damage where = Damage::kLastObject) {
  const auto time = fs::last_write_time(path);
  auto content = readFile(path);
  const auto offset = where == Damage::kFirstObject ? std::size_t{30} : content.size() - 28;
  content[offset] = static_cast<char>(content[offset] ^ 0x55);
  require(chmod(path.c_str(), 0600) == 0, "cannot make a file writable");
  std::ofstream(path, std::ios::binary | std::ios::in).write(content.data(), static_cast<std::streamsize>(content.size()));
  fs::last_write_time(path, time);
}

inline std::string incompressible(std::size_t size) {
  std::string result;
  for (unsigned value = 1; result.size() < size; value = value * 1664525U + 1013904223U) result += static_cast<char>(value >> 24);
  return result;
}

constexpr std::uint64_t kDay = 86400;
constexpr std::uint64_t kStart = 1767571200;  // Monday, 5 January 2026

}  // namespace ckgit_test
