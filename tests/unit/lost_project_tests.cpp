// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// A repository that disappears although nobody removed the project: a stray
// command, a file system repair. Its last copy is in the backups, which must
// not lose it without a word.

#include "ckgit/backup_schedule.hpp"
#include "ckgit/backup_status.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/repository_store.hpp"

#include "backup_fixture.hpp"

namespace {

using namespace ckgit_test;
using ckgit::BackupCheck;

void testLastCopyStays(const fs::path& scratch) {
  Server server(scratch / "lost");
  for (const char* project : {"alpha", "beta", "gamma"}) server.create(project);
  ckgit::registerCheckout(server.state, "alpha", "laptop", ckgit::encodeCheckoutPath("/work/alpha"));
  require(ckgit::runScheduledBackup(server.schedule(kStart)), "a first backup succeeds");
  const auto tip = server.tip("alpha");
  fs::remove_all(server.bare("alpha"));
  ckgit::removeProject(server.repos, server.state, "gamma");
  require(ckgit::sweepOrphanProjectMetadata(server.repos, server.state).kept == std::vector<std::string>{"alpha"} &&
              !ckgit::loadCheckoutMetadata(server.state, "alpha").empty(),
          "the sweep keeps what the server knows about a lost project");

  // Long enough for every older backup to expire.
  for (std::uint64_t day = 1; day <= 40; ++day) {
    require(!ckgit::runScheduledBackup(server.schedule(kStart + day * kDay)), "each backup without the project counts as a failure");
  }
  const auto status = ckgit::loadBackupStatus(server.state);
  require(status.missing == std::vector<std::string>{"alpha"} && status.backup.failure.starts_with("alpha: ") &&
              contains(status.backup.failure, "remove-project") && contains(status.backup.failure, "was kept"),
          "the failure names the project and what to do: " + status.backup.failure);
  const auto newest = server.backups / status.backup.success_set;
  require(setNames(server.backups).front() > ckgit::backupSetName(kStart), "the backup from before the loss is gone");
  require(ckgit::verifyBackup(newest, BackupCheck::kFull, false).projects == std::vector<std::string>({"alpha", "beta"}),
          "the lost project is in the newest backup, the removed one is not");
  require(backedUp(newest, "alpha") == tip && fs::exists(newest / "state" / "checkouts" / "alpha" / "laptop.ini"), "with its history and its metadata");

  // The way back that the messages name.
  const auto again = [&](bool dry_run) { return ckgit::restoreProjectFromBackup(server.paths(), "alpha", newest, dry_run); };
  require(again(true) == server.bare("alpha") && !fs::exists(server.bare("alpha")), "a preview changes nothing");
  again(false);
  require(server.tip("alpha") == tip && !ckgit::loadCheckoutMetadata(server.state, "alpha").empty(), "the project is back with its checkouts");
  require(git(server.bare("alpha"), {"config", "transfer.hideRefs"}) == "refs/ckgit", "and has the settings of a hosted repository");
  require(contains(errorOf([&] { again(false); }), "already exists"), "an existing project is never replaced");
  require(contains(errorOf([&] { ckgit::restoreProjectFromBackup(server.paths(), "gamma", newest); }), "no project named gamma"), "another name is refused");
  require(ckgit::runScheduledBackup(server.schedule(kStart + 41 * kDay)) && ckgit::loadBackupStatus(server.state).missing.empty(), "the failure is over");
}

void testConfirmedRemoval(const fs::path& scratch) {
  Server server(scratch / "confirmed");
  for (const char* project : {"alpha", "beta"}) server.create(project);
  require(ckgit::runScheduledBackup(server.schedule(kStart)), "a first backup succeeds");
  fs::remove_all(server.bare("alpha"));
  ckgit::BackupOptions strict;
  require(contains(errorOf([&] { ckgit::backupHostedRepositories(server.paths(), server.root / "single", strict); }), "alpha: its repository is gone"),
          "a single backup refuses and names the project");
  strict.dry_run = true;
  require(contains(errorOf([&] { ckgit::backupHostedRepositories(server.paths(), server.root / "single", strict); }), "alpha"), "its preview does so too");

  ckgit::removeProject(server.repos, server.state, "alpha", true);
  require(ckgit::listProjectMetadataNames(server.state) == std::vector<std::string>({"alpha", "beta"}), "a preview changes nothing");
  ckgit::removeProject(server.repos, server.state, "alpha");
  require(ckgit::runScheduledBackup(server.schedule(kStart + kDay)) && !fs::exists(server.backups / "20260106T000000Z" / "repositories" / "alpha.git"),
          "a confirmed removal is no failure, and the next backup is without the project");
  require(contains(errorOf([&] { ckgit::removeProject(server.repos, server.state, "alpha"); }), "no hosted project"), "it is known no longer");
  // A new project of that name starts afresh.
  server.create("alpha");
  require(ckgit::runScheduledBackup(server.schedule(kStart + 2 * kDay)), "the new project is saved");
  fs::remove_all(server.bare("alpha"));
  require(!ckgit::runScheduledBackup(server.schedule(kStart + 3 * kDay)) && ckgit::loadBackupStatus(server.state).missing == std::vector<std::string>{"alpha"},
          "the removal of its predecessor does not excuse its loss");
}

// Versions before this one left no record of a removal, and deleted what they
// knew about a lost project.
void testEarlierVersions(const fs::path& scratch) {
  Server server(scratch / "earlier");
  for (const char* project : {"alpha", "beta", "gamma"}) server.create(project);
  require(ckgit::runScheduledBackup(server.schedule(kStart)), "a first backup succeeds");
  ckgit::removeProject(server.repos, server.state, "alpha");
  fs::remove_all(server.state / "runtime" / "removed-projects");
  fs::remove_all(server.bare("beta"));
  ckgit::removeProjectMetadata(server.state, "beta");
  require(!ckgit::runScheduledBackup(server.schedule(kStart + kDay)), "the lost one is a failure");
  require(ckgit::loadBackupStatus(server.state).missing == std::vector<std::string>{"beta"}, "the one in the trash was removed");
  require(ckgit::removeProject(server.repos, server.state, "beta").empty() && ckgit::runScheduledBackup(server.schedule(kStart + 2 * kDay)),
          "and one that only the backup knows can be given up");
}

// Files that cannot be read cost these files, not the backup.
void testUnusualState(const fs::path& scratch) {
  Server server(scratch / "state");
  server.create("alpha");
  const auto site = privateDirectory(server.state / "ci");
  // What the shell of another machine leaves with an ordinary file mask.
  fs::create_directories(site / "incoming" / "site");
  for (const char* directory : {"incoming", "incoming/site"}) require(chmod((site / directory).c_str(), 0755) == 0, "cannot set a mode");
  writeFile(site / "incoming" / "site" / "index.html", "hello\n", 0644);
  writeFile(site / "record", "one\n");
  writeFile(privateDirectory(privateDirectory(site / "closed") / "deep") / "log", "earlier\n");
  const auto strict = server.root / "strict";
  ckgit::backupHostedRepositories(server.paths(), strict, ckgit::BackupOptions{});
  struct stat status {};
  require(lstat((strict / "state/ci/incoming/site/index.html").c_str(), &status) == 0 && (status.st_mode & 0777) == 0600, "the copy of a readable file is private");
  require(ckgit::runScheduledBackup(server.schedule(kStart)), "files that others may read do not stop a backup");

  fs::create_symlink("/etc/hosts", site / "link");
  if (geteuid() != 0) {
    writeFile(site / "record", "a newer one\n", 0);
    require(chmod((site / "closed").c_str(), 0) == 0, "cannot set a mode");
  }
  require(contains(errorOf([&] { ckgit::backupHostedRepositories(server.paths(), server.root / "again", ckgit::BackupOptions{}); }), "cannot save "),
          "a single backup names what it cannot save");
  server.commit();
  server.push("alpha");
  require(!ckgit::runScheduledBackup(server.schedule(kStart + kDay)), "a file that cannot be saved is a failure");
  const auto record = ckgit::loadBackupStatus(server.state);
  const auto newest = server.backups / "20260106T000000Z";
  require(contains(record.backup.failure, "ci/link") && record.backup.success_set == newest.filename() && record.missing.empty(),
          "it is named, and the backup was made: " + record.backup.failure);
  ckgit::verifyBackup(newest, BackupCheck::kFull, false);
  require(backedUp(newest, "alpha") == server.tip("alpha") && !fs::exists(fs::symlink_status(newest / "state/ci/link")), "everything else is saved");
  if (geteuid() != 0) {
    require(contains(record.backup.failure, "ci/record") && contains(record.backup.failure, "ci/closed") &&
                readFile(newest / "state/ci/record") == "one\n" && readFile(newest / "state/ci/closed/deep/log") == "earlier\n",
            "the last good copy of what cannot be read stays: " + record.backup.failure);
    require(chmod((site / "closed").c_str(), 0700) == 0 && chmod((site / "record").c_str(), 0600) == 0, "cannot set a mode");
    require(ckgit::runScheduledBackup(server.schedule(kStart + kDay)) == false, "the link is still there");
    require(readFile(server.backups / ckgit::loadBackupStatus(server.state).backup.success_set / "state/ci/record") == "a newer one\n", "what can be read again is saved");
  }
  fs::remove(site / "link");
  require(ckgit::runScheduledBackup(server.schedule(kStart + 2 * kDay)), "the failure ends with its cause");
}

}  // namespace

void testLostProjects() {
  const Scratch scratch("lost");
  testLastCopyStays(scratch.path());
  testConfirmedRemoval(scratch.path());
  testEarlierVersions(scratch.path());
  testUnusualState(scratch.path());
}
