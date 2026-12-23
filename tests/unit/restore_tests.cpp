// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// A full restore on a machine whose services ran before, and one that is
// killed on its way.

#include "ckgit/metadata_store.hpp"
#include "ckgit/recovery.hpp"

#include <chrono>
#include <csignal>
#include <sys/wait.h>
#include <thread>

#include "backup_fixture.hpp"

namespace {

using namespace ckgit_test;

struct Target {
  fs::path repos, state;
  explicit Target(const fs::path& root) : repos(privateDirectory(root / "repos")), state(privateDirectory(root / "state")) {}
  ckgit::RecoveryPaths paths() const { return {repos, state, std::nullopt}; }
};

void testStartedServer(const fs::path& scratch, const fs::path& backup) {
  const Target target(scratch / "started");
  for (const char* directory : {"runtime", "ci", "ci/spool", "ci/runners", "outbox", "secrets", "events"}) privateDirectory(target.state / directory);
  writeFile(target.state / "runtime" / "server.ini", "version=1\n");
  writeFile(target.state / "ci" / "schedule.lock", "");
  writeFile(target.state / "ci" / "schedule.ini", "schema_version=1\n");
  writeFile(target.state / "ci" / "runners" / "primary.seen", "1700000000\n");
  const auto refused = [&](const fs::path& record) {
    const auto error = errorOf([&] { ckgit::restoreBackup(target.paths(), backup); });
    require(contains(error, record.string()) && fs::is_empty(target.repos), "the record in the way is named: " + error);
    fs::remove(record);
  };
  writeFile(target.state / "events" / "events.log", "1700000000\tgit-push\tother\tclient\n");
  refused(target.state / "events" / "events.log");
  fs::create_symlink("/dev/null", target.state / "ci" / "schedule.old");
  refused(target.state / "ci" / "schedule.old");
  require(ckgit::restoreBackup(target.paths(), backup).size() == 3, "what the services write at their first start is no obstacle");
  require(!fs::exists(target.state / "ci" / "schedule.lock") && fs::exists(target.state / "runtime" / "server.ini"), "the state is that of the backup");
}

void testInterrupted(const fs::path& scratch, const Server& server, const fs::path& backup, const fs::path& other) {
  std::map<std::string, std::string> tips;
  for (const char* project : {"alpha", "beta", "gamma"}) tips[project] = server.tip(project);
  int interrupted = 0, partly = 0;
  for (int round = 0; round < 24; ++round) {
    const Target target(scratch / ("killed" + std::to_string(round)));
    const pid_t child = fork();
    require(child >= 0, "could not fork");
    if (child == 0) {
      setpgid(0, 0);
      try { ckgit::restoreBackup(target.paths(), backup); } catch (const std::exception&) { _exit(1); }
      _exit(0);
    }
    // At one moment after the other, and in the end while projects appear in
    // their places.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    if (round < 12) std::this_thread::sleep_for(std::chrono::milliseconds(round * 15));
    else while (!fs::exists(target.repos / (round % 2 == 0 ? "alpha.git" : "gamma.git")) && std::chrono::steady_clock::now() < deadline) {}
    kill(child, SIGKILL);
    int result = 0;
    waitpid(child, &result, 0);
    const bool present = fs::exists(target.repos / "alpha.git");
    if (WIFSIGNALED(result)) ++interrupted;
    if (WIFSIGNALED(result) && present) ++partly;
    // Some rounds are killed so late that nothing was left to do.
    const bool leftovers = holdsLeftovers(target.repos);
    if (!leftovers) require(!present || !WIFSIGNALED(result) || fs::exists(target.state / "events"), "what is there without a trace of the restore is complete");
    if (present && leftovers && fs::exists(target.repos / "gamma.git")) {
      // Another backup, or a project that somebody works on already, is refused.
      require(contains(errorOf([&] { ckgit::restoreBackup(target.paths(), other); }), "another backup was interrupted"), "the interrupted restore is named");
      git(target.repos / "gamma.git", {"update-ref", "refs/heads/new", "refs/heads/main"});
      require(contains(errorOf([&] { ckgit::restoreBackup(target.paths(), backup); }), "gamma.git was changed"), "a changed project is not replaced");
      git(target.repos / "gamma.git", {"update-ref", "-d", "refs/heads/new"});
    }
    if (!present || leftovers) {
      ckgit::restoreBackup(target.paths(), backup, true);
      const auto error = errorOf([&] { ckgit::restoreBackup(target.paths(), backup); });
      require(error.empty(), "the same command completes an interrupted restore: " + error);
    }
    for (const auto& [project, tip] : tips) {
      require(git(target.repos / (project + ".git"), {"rev-parse", "main"}) == tip, project + " is restored");
      git(target.repos / (project + ".git"), {"fsck", "--full", "--strict"});
    }
    require(!holdsLeftovers(target.repos) && !holdsLeftovers(target.state) && ckgit::listProjectMetadataNames(target.state).size() == 3,
            "nothing is left behind, and the metadata is complete");
    require(contains(errorOf([&] { ckgit::restoreBackup(target.paths(), backup); }), "exists"), "a complete restore is not repeated");
  }
  require(interrupted >= 12 && partly > 0, "restores were interrupted before and while projects were installed");
}

}  // namespace

void testRestore() {
  const Scratch scratch("restore");
  Server server(scratch.path() / "server");
  for (const char* project : {"alpha", "beta", "gamma"}) server.create(project);
  const auto backup = server.root / "backup", other = server.root / "other";
  ckgit::backupHostedRepositories(server.paths(), backup, ckgit::BackupOptions{});
  server.commit();
  server.push("alpha");
  ckgit::backupHostedRepositories(server.paths(), other, ckgit::BackupOptions{});
  git(server.bare("alpha"), {"update-ref", "refs/heads/main", "refs/heads/main~1"});
  testStartedServer(scratch.path(), backup);
  testInterrupted(scratch.path(), server, backup, other);
}
