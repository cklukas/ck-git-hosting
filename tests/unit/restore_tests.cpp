// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// A full restore on a machine whose services ran before, and one that is
// killed on its way.

#include "ckgit/hash.hpp"
#include "ckgit/integrity_check.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/recovery.hpp"

#include <chrono>
#include <csignal>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "backup_fixture.hpp"

namespace {

using namespace ckgit_test;

struct Target {
  fs::path repos, state;
  explicit Target(const fs::path& root) : repos(privateDirectory(root / "repos")), state(privateDirectory(root / "state")) {}
  ckgit::RecoveryPaths paths() const { return {repos, state, std::nullopt}; }
};

// Whether a restore that has to be repeated left its mark.
bool marked(const fs::path& repos) {
  return std::any_of(fs::directory_iterator(repos), fs::directory_iterator{}, [](const fs::directory_entry& entry) {
    return entry.path().filename().string().starts_with(".ckgit-recovery-") && fs::exists(entry.path() / "restoring.txt");
  });
}

// What a restore of `backup` leaves when it is killed; without one, at the very
// end, when only the empty directory is still to be removed.
fs::path killedStage(const fs::path& parent, const fs::path& backup = {}) {
  const auto stage = privateDirectory(parent / ".ckgit-recovery-1-1-0");
  if (!backup.empty()) writeFile(stage / "restoring.txt", "manifest " + ckgit::sha256HexOfFile(backup / "manifest.sha256") + "\n");
  return stage;
}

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
    // Some rounds are killed so late that nothing was left to do. The mark
    // tells, not what else of the restore is still there.
    const bool unfinished = marked(target.repos);
    if (present && unfinished && fs::exists(target.repos / "gamma.git")) {
      // Another backup, or a project that somebody works on already, is refused.
      require(contains(errorOf([&] { ckgit::restoreBackup(target.paths(), other); }), "another backup was interrupted"), "the interrupted restore is named");
      git(target.repos / "gamma.git", {"update-ref", "refs/heads/new", "refs/heads/main"});
      require(contains(errorOf([&] { ckgit::restoreBackup(target.paths(), backup); }), "gamma.git was changed"), "a changed project is not replaced");
      git(target.repos / "gamma.git", {"update-ref", "-d", "refs/heads/new"});
    }
    if (!present || unfinished) {
      ckgit::restoreBackup(target.paths(), backup, true);
      const auto error = errorOf([&] { ckgit::restoreBackup(target.paths(), backup); });
      require(error.empty(), "the same command completes an interrupted restore: " + error);
    }
    for (const auto& [project, tip] : tips) {
      require(git(target.repos / (project + ".git"), {"rev-parse", "main"}) == tip, project + " is restored");
      git(target.repos / (project + ".git"), {"fsck", "--full", "--strict"});
    }
    if (present && !unfinished) ckgit::backupHostedRepositories(target.paths(), scratch / ("after" + std::to_string(round)), ckgit::BackupOptions{});
    require(!holdsLeftovers(target.repos) && !holdsLeftovers(target.state) && ckgit::listProjectMetadataNames(target.state).size() == 3,
            "nothing is left behind, and the metadata is complete");
    require(contains(errorOf([&] { ckgit::restoreBackup(target.paths(), backup); }), "exists"), "a complete restore is not repeated");
  }
  require(interrupted >= 12 && partly > 0, "restores were interrupted before and while projects were installed");
}

// The moments at the end of a restore that no signal hits reliably, and what
// may happen before it is repeated.
void testMark(const fs::path& scratch, const fs::path& backup, const fs::path& other) {
  const Target target(scratch / "marked");
  const auto again = [&](const fs::path& from) { return errorOf([&] { ckgit::restoreBackup(target.paths(), from); }); };
  int copies = 0;
  const auto save = [&](const Target& server) {
    ckgit::backupHostedRepositories(server.paths(), scratch / ("saved" + std::to_string(++copies)), ckgit::BackupOptions{});
  };
  const auto check = [](const Target& server) {
    ckgit::IntegrityCheck options;
    options.repo_root = server.repos;
    options.state_root = server.state;
    ckgit::checkRepositories(options);
  };
  ckgit::restoreBackup(target.paths(), backup);

  // Everything is installed, and only the mark was not removed yet.
  killedStage(target.repos, backup);
  require(contains(again(other), "another backup was interrupted"), "the interrupted restore is named");
  privateDirectory(target.state / ".ckgit-recovery-1-1-0");
  save(target);
  require(marked(target.repos) && !holdsLeftovers(target.state), "a backup removes what nobody needs, and leaves the mark");
  require(again(backup).empty() && !holdsLeftovers(target.repos), "the same command completes it");

  // The last step was missing: that restore is complete.
  for (const bool by_check : {false, true}) {
    killedStage(target.repos);
    privateDirectory(target.state / ".ckgit-recovery-1-1-0");
    require(contains(again(backup), "exists"), "a complete restore is not repeated");
    if (by_check) check(target);
    else save(target);
    require(!holdsLeftovers(target.repos) && !holdsLeftovers(target.state), "an empty directory is no obstacle, and goes with the next backup or check");
  }

  // A repeated restore that fails leaves what the first one had installed, and
  // so it has to leave the mark.
  killedStage(target.repos, backup);
  const auto pack = packs(backup / "repositories" / "beta.git").front();
  damage(pack);
  require(!again(backup).empty() && marked(target.repos), "a damaged backup is refused, and the restore can still be repeated");
  damage(pack);
  const auto retried = again(backup);
  require(retried.empty() && !holdsLeftovers(target.repos), "with the backup in order it completes: " + retried);

  // Single projects are restored on a server whose full restore was interrupted.
  const Target single(scratch / "single");
  ckgit::restoreBackup(single.paths(), backup);
  killedStage(single.repos, backup);
  check(single);
  require(marked(single.repos), "a check leaves the mark");
  const auto trashed = ckgit::removeProject(single.repos, single.state, "gamma").filename().string();
  ckgit::restoreTrashedRepository(single.paths(), trashed);
  require(marked(single.repos), "a project restored from the trash leaves the mark");
  fs::remove_all(single.repos / "gamma.git");
  ckgit::restoreProjectFromBackup(single.paths(), "gamma", backup, false, false);
  require(marked(single.repos), "a single project restored from a backup leaves the mark");

  // What cannot be removed at the moment does not cost the mark either,
  // whichever of the two comes first in the directory.
  if (geteuid() == 0) return;
  for (const char* names : {"0aBm", "Qrxz", "3klT", "_9wE"}) {
    fs::path left;
    std::vector<fs::path> closed;
    {
      const ckgit::RecoveryScratch work(target.repos);
      left = work.path();
      writeFile(left / "restoring.txt", "manifest\n");
      for (const char name : std::string(names)) {
        closed.push_back(privateDirectory(left / std::string(1, name)));
        writeFile(closed.back() / "file", "x");
        require(chmod(closed.back().c_str(), 0500) == 0, "cannot set a mode");
      }
    }
    require(fs::exists(left / "restoring.txt"), "the mark is the last thing that is removed");
    for (const auto& path : closed) require(chmod(path.c_str(), 0700) == 0, "cannot set a mode");
    fs::remove_all(left);
  }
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
  testMark(scratch.path(), backup, other);
}
