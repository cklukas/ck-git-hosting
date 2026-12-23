// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Backups of a server that goes on working, one after the other, and what a
// full disk, a crash, bad disks and missing disks do to them.

#include "ckgit/backup_schedule.hpp"
#include "ckgit/backup_status.hpp"
#include "ckgit/durable_file.hpp"
#include "ckgit/integrity_check.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/recovery.hpp"
#include "ckgit/repository_store.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <map>
#include <set>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "test_support.hpp"

namespace {

using namespace ckgit_test;
using ckgit::BackupCheck;

std::string run(std::vector<std::string> command, bool must_succeed = true) {
  const auto result = ckgit::runProcess(command, std::chrono::seconds(120), 4 * 1024 * 1024);
  std::string text;
  for (const auto& part : command) text += part + " ";
  require(!must_succeed || result.exit_code == 0, text + "failed: " + result.output);
  auto output = result.output;
  while (!output.empty() && output.back() == '\n') output.pop_back();
  return result.exit_code == 0 ? output : std::string{};
}

std::string git(const fs::path& repository, std::vector<std::string> arguments, bool must_succeed = true) {
  arguments.insert(arguments.begin(), {"git", "-C", repository.string(), "-c", "user.name=Test", "-c", "user.email=test@example.org"});
  return run(arguments, must_succeed);
}

ino_t inodeOf(const fs::path& path) {
  struct stat status {};
  require(lstat(path.c_str(), &status) == 0, "cannot inspect " + path.string());
  return status.st_ino;
}

template <typename Action>
std::string errorOf(Action action) {
  try {
    action();
  } catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// A server with hosted projects and one checkout that pushes to them.
struct Server {
  fs::path root, repos, state, work, backups;
  int commits = 0;

  explicit Server(const fs::path& directory) : root(privateDirectory(directory)) {
    repos = privateDirectory(root / "repos");
    state = privateDirectory(root / "state");
    backups = privateDirectory(root / "backups");
    work = root / "work";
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
    return result;
  }
};

std::string backedUp(const fs::path& backup, const std::string& project, const std::string& ref = "refs/heads/main") {
  return git(backup / "repositories" / (project + ".git"), {"rev-parse", "--verify", "--quiet", ref}, false);
}

std::vector<fs::path> packs(const fs::path& repository) {
  std::vector<fs::path> result;
  for (const auto& entry : fs::directory_iterator(repository / "objects" / "pack")) {
    if (entry.path().extension() == ".pack") result.push_back(entry.path());
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> setNames(const fs::path& root) {
  std::vector<std::string> result;
  for (const auto& set : ckgit::listBackupSets(root)) result.push_back(set.name);
  return result;
}

bool holdsLeftovers(const fs::path& root) {
  return std::any_of(fs::directory_iterator(root), fs::directory_iterator{}, [](const fs::directory_entry& entry) {
    const auto name = entry.path().filename().string();
    return name.starts_with(".ckgit-recovery-") || name.starts_with(".ckgit-copy-");
  });
}

// Flips one byte and keeps the size and the time. The first object of a pack is
// a commit, the last one the content of a file.
enum class Damage { kFirstObject, kLastObject };
void damage(const fs::path& path, Damage where = Damage::kLastObject) {
  const auto time = fs::last_write_time(path);
  auto content = readFile(path);
  const auto offset = where == Damage::kFirstObject ? std::size_t{30} : content.size() - 28;
  content[offset] = static_cast<char>(content[offset] ^ 0x55);
  require(chmod(path.c_str(), 0600) == 0, "cannot make a file writable");
  std::ofstream(path, std::ios::binary | std::ios::in).write(content.data(), static_cast<std::streamsize>(content.size()));
  fs::last_write_time(path, time);
}

std::string incompressible(std::size_t size) {
  std::string result;
  for (unsigned value = 1; result.size() < size; value = value * 1664525U + 1013904223U) result += static_cast<char>(value >> 24);
  return result;
}

constexpr std::uint64_t kDay = 86400;
constexpr std::uint64_t kStart = 1767571200;  // Monday, 5 January 2026

void testNamesAndRotation() {
  require(ckgit::backupSetName(kStart) == "20260105T000000Z", "a backup is named after its UTC time");
  require(ckgit::parseBackupSetName("20260105T000000Z") == kStart, "the name gives the time back");
  for (const char* wrong : {"20260231T000000Z", "20260105T006000Z", "20260105T000000", "2026-105T000000Z", "x"}) {
    require(!ckgit::parseBackupSetName(wrong).has_value(), std::string("not the name of a backup: ") + wrong);
  }
  // Two backups a day for nine weeks.
  std::vector<ckgit::BackupSet> sets;
  for (std::uint64_t half = 0; half < 126; ++half) {
    const auto time = kStart + half * kDay / 2;
    sets.push_back({ckgit::backupSetName(time), time});
  }
  const auto expired = ckgit::expiredBackupSets(sets, 3, 4);
  std::set<std::string> kept;
  for (const auto& set : sets) kept.insert(set.name);
  for (const auto& name : expired) kept.erase(name);
  std::set<std::string> expected;
  for (const std::uint64_t day : {60, 61, 62}) expected.insert(ckgit::backupSetName(kStart + day * kDay + kDay / 2));
  for (const std::uint64_t week : {5, 6, 7, 8}) expected.insert(ckgit::backupSetName(kStart + week * 7 * kDay + 6 * kDay + kDay / 2));
  require(kept == expected, "the last backup of each of three days and four weeks stays");
  // Applying the rule day by day ends in the same place.
  std::vector<ckgit::BackupSet> rolling;
  for (const auto& set : sets) {
    rolling.push_back(set);
    for (const auto& name : ckgit::expiredBackupSets(rolling, 3, 4)) std::erase_if(rolling, [&](const auto& each) { return each.name == name; });
  }
  std::set<std::string> rolled;
  for (const auto& set : rolling) rolled.insert(set.name);
  require(rolled == expected, "daily rotation keeps the weekly backups");
  require(ckgit::expiredBackupSets({sets.front()}, 0, 0).empty(), "the newest backup always stays");
}

void testPushesDuringBackup(const fs::path& scratch) {
  Server server(scratch / "pushes");
  for (const char* project : {"alpha", "beta", "gone"}) server.create(project);
  ckgit::BackupOptions options;
  std::string late;
  options.progress = [&](const std::string& text) {
    // Each of these waited for the end of the backup, which then threw its
    // work away because a ref had changed.
    if (text == "copying beta") {
      server.commit();
      server.push("alpha");
      late = server.commit();
      server.push("beta");
      server.create("newcomer");
      ckgit::removeProject(server.repos, server.state, "gone");
    }
  };
  const auto backup = server.root / "backup";
  const auto started = std::chrono::steady_clock::now();
  const auto summary = ckgit::backupHostedRepositories(server.paths(), backup, options);
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(60), "nothing waits for the backup");
  require(summary.projects == std::vector<std::string>({"alpha", "beta", "newcomer"}), "the projects at the end are in the backup");
  for (const char* project : {"alpha", "beta", "newcomer"}) {
    require(backedUp(backup, project) == server.tip(project) && !server.tip(project).empty(), std::string("the last push is saved: ") + project);
  }
  require(backedUp(backup, "beta") == late, "a push during the copy of its own project is saved");
  ckgit::verifyBackup(backup, BackupCheck::kFull, false);
  const auto events = readFile(backup / "state" / "events" / "events.log");
  require(contains(events, "newcomer") && !contains(events, "\tgone\t"), "the events belong to the same moment as the projects");

  // A writer that never stops: the backup ends all the same, and every ref in
  // it is one the server had.
  std::atomic<bool> stop{false};
  std::vector<std::string> tips{server.tip("alpha")};
  std::thread writer([&] {
    while (!stop) {
      tips.push_back(server.commit());
      server.push("alpha");
    }
  });
  const auto second = server.root / "second";
  std::string failure = errorOf([&] { ckgit::backupHostedRepositories(server.paths(), second, ckgit::BackupOptions{}); });
  stop = true;
  writer.join();
  require(failure.empty(), "a backup under constant pushes succeeds: " + failure);
  require(tips.size() > 2, "pushes went through during the backup");
  require(std::find(tips.begin(), tips.end(), backedUp(second, "alpha")) != tips.end(), "the saved ref is one the server had");
}

void testEveryKindOfRef(const fs::path& scratch) {
  Server server(scratch / "refs");
  server.create("alpha");
  ckgit::createBareRepository(server.repos, "empty", "main");
  git(server.work, {"tag", "-a", "v1", "-m", "one"});
  git(server.work, {"push", "-q", server.bare("alpha").string(), "v1", "HEAD:refs/notes/x", "HEAD:refs/heads/a/b"});
  git(server.bare("alpha"), {"symbolic-ref", "refs/heads/alias", "refs/heads/main"});
  const auto blob = git(server.work, {"hash-object", "-w", "file1"});
  git(server.bare("alpha"), {"update-ref", "refs/blobs/one", blob});
  ckgit::deleteHostedRef(server.repos, "alpha", "refs/heads/a/b", kStart);
  // A commit that only a detached HEAD holds.
  const auto lonely = server.commit();
  git(server.work, {"push", "-q", server.bare("alpha").string(), "HEAD:refs/heads/temporary"});
  git(server.bare("alpha"), {"update-ref", "--no-deref", "HEAD", lonely});
  git(server.bare("alpha"), {"update-ref", "-d", "refs/heads/temporary"});
  const auto backup = server.root / "backup";
  ckgit::backupHostedRepositories(server.paths(), backup, ckgit::BackupOptions{});
  const std::vector<std::string> all{"for-each-ref", "--format=%(refname) %(objectname) %(symref)"};
  const auto copy = backup / "repositories" / "alpha.git";
  require(git(copy, all) == git(server.bare("alpha"), all) && contains(git(copy, all), "refs/ckgit/deleted/"), "every ref is saved as it is");
  require(readFile(copy / "HEAD") == lonely + "\n" && git(copy, {"cat-file", "-t", "HEAD"}) == "commit", "a detached HEAD is saved with its commit");
  require(readFile(backup / "repositories" / "empty.git" / "HEAD") == "ref: refs/heads/main\n", "an empty repository is saved");
  require(readFile(backup / "manifest.sha256").starts_with("CKGIT-BACKUP 1\nHASH SHA256\n"), "without server files it is the format older versions read");
}

void testIncremental(const fs::path& scratch) {
  Server server(scratch / "incremental");
  writeFile(server.work / "large", incompressible(100000));
  server.commit();
  server.create("alpha");
  server.create("beta");
  const auto first = server.root / "first", second = server.root / "second", third = server.root / "third";
  const auto whole = ckgit::backupHostedRepositories(server.paths(), first, ckgit::BackupOptions{});
  server.commit();
  server.push("alpha");
  ckgit::BackupOptions options;
  options.previous = first;
  options.check = BackupCheck::kInventory;
  const auto part = ckgit::backupHostedRepositories(server.paths(), second, options);
  require(part.bytes >= whole.bytes && part.new_bytes < part.bytes / 2, "only the difference is written");
  const auto before = packs(first / "repositories" / "alpha.git"), after = packs(second / "repositories" / "alpha.git");
  require(before.size() == 1 && after.size() == 2, "the new objects are in a pack of their own");
  require(std::any_of(after.begin(), after.end(), [&](const fs::path& pack) { return inodeOf(pack) == inodeOf(before[0]); }),
          "an old pack is the same file in both backups");
  require(inodeOf(first / "repositories" / "alpha.git" / "packed-refs") != inodeOf(second / "repositories" / "alpha.git" / "packed-refs"),
          "files that Git may change are never shared");
  // Each stands on its own.
  ckgit::removeBackupDirectory(first);
  ckgit::verifyBackup(second, BackupCheck::kFull, false);
  require(backedUp(second, "alpha") == server.tip("alpha"), "the later backup is complete without the earlier one");

  // Many small packs become few, and the large one stays shared.
  options.previous = second;
  for (int round = 0; round < 32; ++round) {
    server.commit();
    server.push("beta");
    const auto next = server.root / ("round" + std::to_string(round));
    ckgit::backupHostedRepositories(server.paths(), next, options);
    if (options.previous != second) ckgit::removeBackupDirectory(options.previous);
    options.previous = next;
  }
  require(packs(options.previous / "repositories" / "beta.git").size() < 10, "small packs are joined");
  ckgit::verifyBackup(options.previous, BackupCheck::kFull, false);

  // A shared file that went bad is noticed, whatever the disk returns today.
  const auto pack = packs(second / "repositories" / "alpha.git").front();
  damage(pack);
  options.previous = second;
  ckgit::backupHostedRepositories(server.paths(), third, options);
  require(contains(errorOf([&] { ckgit::verifyBackup(third, BackupCheck::kFull, false); }), "checksum"), "damage of a shared file shows in the later backup");
  require(ckgit::damagedBackupFiles(third) == std::vector<std::string>{fs::path("repositories/alpha.git/objects/pack") / pack.filename()},
          "the damaged file is named");
  // One that Git stumbles over at once does not cost the backup either.
  for (const auto& each : packs(second / "repositories" / "alpha.git")) damage(each, Damage::kFirstObject);
  const auto healed = ckgit::backupHostedRepositories(server.paths(), server.root / "fourth", options);
  require(healed.failures.empty() && healed.notes.size() == 1 && contains(healed.notes[0], "alpha"), "a project whose earlier copy is unusable is copied anew");
  ckgit::verifyBackup(server.root / "fourth", BackupCheck::kFull, false);
}

void testSchedule(const fs::path& scratch) {
  Server server(scratch / "schedule");
  server.create("alpha");
  server.create("beta");
  auto schedule = server.schedule(kStart);
  schedule.server_files = {{"server.ini", server.root / "server.ini"}};
  writeFile(server.root / "server.ini", "schema_version=1\n");
  require(ckgit::runScheduledBackup(schedule), "the first scheduled backup succeeds");
  auto status = ckgit::loadBackupStatus(server.state);
  require(status.backup.success_at == kStart && !status.backup.failing() && status.backup.success_set == "20260105T000000Z" &&
              status.verified_at == kStart && status.running_since == 0 && status.backup.success_bytes > 0,
          "the success is on record");
  const auto first = server.backups / "20260105T000000Z";
  require(readFile(first / "server" / "server.ini") == "schema_version=1\n" &&
              readFile(first / "manifest.sha256").starts_with("CKGIT-BACKUP 2\n"), "the configuration of the server is in it");

  server.commit();
  server.push("alpha");
  require(ckgit::runScheduledBackup(server.schedule(kStart + kDay)), "the next one succeeds");
  status = ckgit::loadBackupStatus(server.state);
  require(status.backup.success_new_bytes < status.backup.success_bytes && status.verified_at == kStart, "it adds the difference and is not read back again");
  require(ckgit::runScheduledBackup(server.schedule(kStart + kDay)), "a second one in the same second succeeds");
  require(setNames(server.backups) == std::vector<std::string>({"20260105T000000Z", "20260106T000001Z"}), "one for each day stays");

  // One project cannot be read: the others are saved, its last copy stays, and
  // the failure is on record until it is over.
  server.commit();
  server.push("alpha");
  server.push("beta");
  const auto saved_tip = backedUp(server.backups / "20260106T000001Z", "alpha");
  const auto object = server.bare("alpha") / "objects";
  fs::rename(object, server.root / "objects-away");
  fs::create_directory(object);
  require(!ckgit::runScheduledBackup(server.schedule(kStart + 2 * kDay)), "a project that cannot be read is a failure");
  status = ckgit::loadBackupStatus(server.state);
  require(status.backup.failing() && contains(status.backup.failure, "alpha") && status.backup.success_set == "20260107T000000Z",
          "the failure names the project: " + status.backup.failure);
  require(backedUp(server.backups / "20260107T000000Z", "beta") == server.tip("beta") &&
              backedUp(server.backups / "20260107T000000Z", "alpha") == saved_tip, "the others are new and the damaged one is the last good copy");
  ckgit::verifyBackup(server.backups / "20260107T000000Z", BackupCheck::kFull, false);
  fs::remove(object);
  fs::rename(server.root / "objects-away", object);
  require(ckgit::runScheduledBackup(server.schedule(kStart + 3 * kDay)) && !ckgit::loadBackupStatus(server.state).backup.failing(),
          "the next good backup ends the failure");

  // A bad sector in a file that all backups share.
  const auto newest = server.backups / "20260108T000000Z";
  damage(packs(newest / "repositories" / "alpha.git").front());
  require(ckgit::runScheduledBackup(server.schedule(kStart + 8 * kDay)), "a backup with a due check repairs what went bad");
  status = ckgit::loadBackupStatus(server.state);
  require(contains(status.note, "gone bad") && status.verified_at == kStart + 8 * kDay, "the damage is reported: " + status.note);
  ckgit::verifyBackup(server.backups / status.backup.success_set, BackupCheck::kFull, false);

  // Backups "from the future" of a clock that was wrong must not stay the
  // newest for ever.
  fs::rename(server.backups / status.backup.success_set, server.backups / "20990101T000000Z");
  require(ckgit::runScheduledBackup(server.schedule(kStart + 9 * kDay)), "a backup after a wrong clock succeeds");
  require(setNames(server.backups).back() == ckgit::backupSetName(kStart + 9 * kDay + 1), "the newest backup is today's");
  require(!holdsLeftovers(server.backups), "nothing is left behind");

  // The disk with the repositories, then the one with the backups, is missing.
  const auto count = setNames(server.backups).size();
  fs::rename(server.repos, server.root / "repos-away");
  privateDirectory(server.repos);
  require(!ckgit::runScheduledBackup(server.schedule(kStart + 10 * kDay)), "an empty mount point is not a server without projects");
  require(contains(ckgit::loadBackupStatus(server.state).backup.failure, "mounted"), "the failure says what to look at");
  require(setNames(server.backups).size() == count, "no empty backup was made");
  fs::remove_all(server.repos);
  fs::rename(server.root / "repos-away", server.repos);
  fs::rename(server.backups, server.root / "backups-away");
  privateDirectory(server.backups);
  require(!ckgit::runScheduledBackup(server.schedule(kStart + 11 * kDay)) && fs::is_empty(server.backups),
          "nothing is written to the mount point of a missing disk");
  auto fresh = server.schedule(kStart + 11 * kDay);
  fresh.new_directory = true;
  require(ckgit::runScheduledBackup(fresh) && setNames(server.backups).size() == 1, "a new disk is accepted when the administrator says so");
}

void testFullDisk(const fs::path& scratch) {
  Server server(scratch / "full");
  server.create("alpha");
  require(ckgit::runScheduledBackup(server.schedule(kStart)), "there is an earlier backup");
  const auto noise = incompressible(200000);
  writeFile(server.work / "noise", noise);
  server.commit();
  server.push("alpha");
  const auto attempt = [&](std::uint64_t time) {
    return failsWithFileLimit(100000, [&] {
      if (!ckgit::runScheduledBackup(server.schedule(time))) throw std::runtime_error("failed");
    });
  };
  // What fits is saved, and the project that does not fit keeps its last copy.
  require(attempt(kStart + kDay), "a project that does not fit is a failure");
  auto status = ckgit::loadBackupStatus(server.state);
  require(status.backup.failing() && contains(status.backup.failure, "alpha") && status.running_since == 0, "the failure is on record");
  const auto partial = server.backups / "20260106T000000Z";
  ckgit::verifyBackup(partial, BackupCheck::kFull, false);
  require(backedUp(partial, "alpha") == backedUp(server.backups / "20260105T000000Z", "alpha") && !holdsLeftovers(server.backups),
          "the last good copy is in the new backup");
  // Where nothing useful can be made, nothing is left behind.
  writeFile(privateDirectory(privateDirectory(server.state / "releases") / "alpha") / "large", noise);
  require(attempt(kStart + 2 * kDay), "a backup that does not fit fails");
  status = ckgit::loadBackupStatus(server.state);
  require(status.backup.failing() && status.backup.success_set == "20260106T000000Z" && status.running_since == 0, "the second failure is on record");
  require(setNames(server.backups).size() == 2 && !holdsLeftovers(server.backups), "a full disk leaves the earlier backups and nothing else");
  ckgit::verifyBackup(partial, BackupCheck::kFull, false);
}

void testCrash(const fs::path& scratch) {
  Server server(scratch / "crash");
  server.create("alpha");
  server.create("beta");
  int interrupted = 0;
  for (int round = 0; round < 12; ++round) {
    server.commit();
    server.push(round % 2 == 0 ? "alpha" : "beta");
    const pid_t child = fork();
    require(child >= 0, "could not fork");
    if (child == 0) {
      setpgid(0, 0);
      _exit(ckgit::runScheduledBackup(server.schedule(kStart + static_cast<std::uint64_t>(round) * kDay)) ? 0 : 1);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20 + round * 60));
    kill(child, SIGKILL);
    int result = 0;
    waitpid(child, &result, 0);
    if (WIFSIGNALED(result)) ++interrupted;
    for (const auto& name : setNames(server.backups)) {
      const auto failure = errorOf([&] { ckgit::verifyBackup(server.backups / name, BackupCheck::kFull, false); });
      require(failure.empty(), "what carries the name of a backup is complete after a crash: " + failure);
    }
  }
  require(interrupted > 0, "at least one backup was interrupted");
  require(ckgit::runScheduledBackup(server.schedule(kStart + 20 * kDay)) && !holdsLeftovers(server.backups),
          "the next backup removes what crashes left");
}

void testSecondCopy(const fs::path& scratch) {
  Server server(scratch / "copy");
  writeFile(server.work / "large", incompressible(100000));
  server.commit();
  server.create("alpha");
  // Names that a shell, a list format or a glob would take apart.
  const auto release = privateDirectory(privateDirectory(privateDirectory(server.state / "releases") / "alpha") / "v1");
  for (const char* name : {"it's $HOME `x` \"y\"", "back\\slash", "line\nbreak", "-n", "*", "sp  ace "}) writeFile(release / name, std::string("content of ") + name);
  const auto copies = privateDirectory(server.root / "o'ther disk");
  const auto with_copy = [&](std::uint64_t time) {
    auto schedule = server.schedule(time);
    schedule.settings.copy_to = copies.string();
    return schedule;
  };
  require(ckgit::runScheduledBackup(with_copy(kStart)), "the first second copy succeeds: " + ckgit::loadBackupStatus(server.state).copy.failure);
  const std::string first = "20260105T000000Z", second = "20260106T000000Z";
  ckgit::verifyBackup(copies / first, BackupCheck::kFull, false);
  server.commit();
  server.push("alpha");
  require(ckgit::runScheduledBackup(with_copy(kStart + kDay)), "the next one succeeds: " + ckgit::loadBackupStatus(server.state).copy.failure);
  auto status = ckgit::loadBackupStatus(server.state);
  require(status.copy.success_set == second && status.copy.success_new_bytes < status.copy.success_bytes / 2, "only the difference is sent");
  ckgit::verifyBackup(copies / second, BackupCheck::kFull, false);
  require(setNames(copies) == setNames(server.backups), "both places rotate alike");
  const auto pack = packs(copies / first / "repositories" / "alpha.git").front();
  require(inodeOf(pack) == inodeOf(copies / second / "repositories" / "alpha.git" / "objects" / "pack" / pack.filename()),
          "unchanged files are shared there too");

  // The other disk goes bad; the due check notices and repairs.
  damage(pack);
  require(ckgit::runScheduledBackup(with_copy(kStart + 8 * kDay)), "a due check repairs the second copy: " + ckgit::loadBackupStatus(server.state).copy.failure);
  status = ckgit::loadBackupStatus(server.state);
  require(contains(status.note, "second copy"), "the damage is reported: " + status.note);
  ckgit::verifyBackup(copies / status.copy.success_set, BackupCheck::kFull, false);

  // The other disk is missing: the backup itself is still made.
  fs::rename(copies, server.root / "away");
  privateDirectory(copies);
  require(!ckgit::runScheduledBackup(with_copy(kStart + 9 * kDay)) && fs::is_empty(copies), "nothing goes to the mount point of a missing disk");
  status = ckgit::loadBackupStatus(server.state);
  require(!status.backup.failing() && status.copy.failing(), "only the second copy failed");
  fs::remove(copies);
  fs::rename(server.root / "away", copies);
  require(ckgit::runScheduledBackup(with_copy(kStart + 10 * kDay)) && !ckgit::loadBackupStatus(server.state).copy.failing(), "it catches up when the disk is back");
  require(!holdsLeftovers(copies) && !holdsLeftovers(server.backups), "nothing is left behind");

  // From there onto a new machine, where the services ran once already.
  const auto repos = privateDirectory(server.root / "new-repos"), state = privateDirectory(server.root / "new-state");
  for (const char* name : {"runtime", "ci", "ci/spool", "events", "secrets"}) privateDirectory(state / name);
  writeFile(state / "secrets" / "notify.ini", "token=x\n");
  const auto newest = copies / ckgit::loadBackupStatus(server.state).copy.success_set;
  require(ckgit::restoreBackup({repos, state, std::nullopt}, newest) == std::vector<std::string>{"alpha"}, "the second copy can be restored");
  require(git(repos / "alpha.git", {"rev-parse", "main"}) == server.tip("alpha") && readFile(state / "releases" / "alpha" / "v1" / "line\nbreak") == "content of line\nbreak",
          "history and metadata are back");
  require(git(repos / "alpha.git", {"config", "transfer.hideRefs"}) == "refs/ckgit" && fs::exists(state / "secrets" / "notify.ini"),
          "a restored repository has the settings of a hosted one, and the new machine keeps its own secrets");
}

// The same through ssh. The program is a stand-in that runs the remote command
// here; what matters is what is asked of it.
void testCopyOverSsh(const fs::path& scratch) {
  Server server(scratch / "ssh");
  server.create("alpha");
  const auto copies = privateDirectory(server.root / "remote");
  const auto tools = privateDirectory(server.root / "bin");
  writeFile(tools / "ssh", "#!/bin/sh\nprintf '%s\\n' \"$*\" >>'" + (server.root / "asked").string() +
                               "'\n[ -e '" + (server.root / "down").string() + "' ] && { echo 'connection refused' >&2; exit 255; }\n"
                               "for last; do :; done\nexec sh -c \"$last\"\n");
  require(chmod((tools / "ssh").c_str(), 0700) == 0, "cannot make the stand-in executable");
  const std::string path = std::getenv("PATH");
  setenv("PATH", (tools.string() + ":" + path).c_str(), 1);
  auto schedule = server.schedule(kStart);
  schedule.settings.copy_to = "backup@nas.example:" + copies.string();
  schedule.settings.copy_key = server.root / "key";
  schedule.settings.copy_port = static_cast<unsigned short>(2222);
  const bool copied = ckgit::runScheduledBackup(schedule);
  writeFile(server.root / "down", "");
  schedule.clock = [] { return kStart + kDay; };
  const bool failed = !ckgit::runScheduledBackup(schedule);
  setenv("PATH", path.c_str(), 1);
  require(copied, "a copy over ssh succeeds");
  ckgit::verifyBackup(copies / "20260105T000000Z", BackupCheck::kFull, false);
  const auto asked = readFile(server.root / "asked");
  require(contains(asked, "BatchMode=yes") && contains(asked, "-i " + (server.root / "key").string()) && contains(asked, "IdentitiesOnly=yes") &&
              contains(asked, "-p 2222 -- backup@nas.example "), "ssh is asked for the configured machine and key, without questions");
  const auto status = ckgit::loadBackupStatus(server.state);
  require(failed && !status.backup.failing() && status.copy.failing() && contains(status.copy.failure, "connection refused"),
          "an unreachable machine is reported and does not cost the backup");
}

void testDeletedRefs(const fs::path& scratch) {
  Server server(scratch / "deleted");
  server.create("alpha");
  const auto lost = server.commit();
  server.push("alpha", "topic/one");
  require(contains(errorOf([&] { ckgit::deleteHostedRef(server.repos, "alpha", "refs/heads/main", kStart); }), "default branch"), "the default branch stays");
  require(contains(errorOf([&] { ckgit::deleteHostedRef(server.repos, "alpha", "refs/heads/topic", kStart); }), "does not exist"), "a prefix is not a branch");
  for (const char* wrong : {"refs/ckgit/deleted/1/heads/x", "HEAD", "refs/heads/../x", "refs/heads/"}) {
    require(!errorOf([&] { ckgit::deleteHostedRef(server.repos, "alpha", wrong, kStart); }).empty(), std::string("refused: ") + wrong);
  }
  ckgit::deleteHostedRef(server.repos, "alpha", "refs/heads/topic/one", kStart, true);
  require(server.tip("alpha", "refs/heads/topic/one") == lost, "a preview changes nothing");
  require(ckgit::deleteHostedRef(server.repos, "alpha", "refs/heads/topic/one", kStart).object == lost && server.tip("alpha", "refs/heads/topic/one").empty(),
          "a branch is deleted");
  git(server.bare("alpha"), {"reflog", "expire", "--expire=now", "--all"});
  git(server.bare("alpha"), {"gc", "-q", "--prune=now"});
  require(git(server.bare("alpha"), {"cat-file", "-t", lost}) == "commit", "its commit outlives a garbage collection");
  require(!contains(run({"git", "ls-remote", server.bare("alpha").string()}), "refs/ckgit"), "clients do not see it");
  const auto kept = ckgit::listDeletedRefs(server.repos, "alpha");
  require(kept.size() == 1 && kept[0].ref == "refs/heads/topic/one" && kept[0].object == lost && kept[0].deleted_at == kStart, "it is listed");
  // In the meantime another branch took a name that excludes the old one.
  git(server.bare("alpha"), {"update-ref", "refs/heads/topic", "refs/heads/main"});
  require(!errorOf([&] { ckgit::restoreDeletedRef(server.repos, "alpha", "refs/heads/topic/one"); }).empty() &&
              ckgit::listDeletedRefs(server.repos, "alpha").size() == 1, "a name that cannot come back keeps the commit");
  ckgit::restoreDeletedRef(server.repos, "alpha", "refs/heads/topic/one", "refs/heads/rescued");
  require(server.tip("alpha", "refs/heads/rescued") == lost && ckgit::listDeletedRefs(server.repos, "alpha").empty(), "it comes back under another name");
  require(contains(errorOf([&] { ckgit::restoreDeletedRef(server.repos, "alpha", "refs/heads/rescued"); }), "no deleted"), "nothing is restored twice");

  git(server.work, {"push", "-q", server.bare("alpha").string(), "HEAD:refs/tags/v1"});
  ckgit::deleteHostedRef(server.repos, "alpha", "refs/tags/v1", kStart);
  require(ckgit::expireDeletedRefs(server.repos, "alpha", kStart + ckgit::kDeletedRefSeconds) == 0 &&
              ckgit::expireDeletedRefs(server.repos, "alpha", kStart + ckgit::kDeletedRefSeconds + 1) == 1 &&
              ckgit::listDeletedRefs(server.repos, "alpha").empty(), "after 90 days it is forgotten");
}

void testIntegrityCheck(const fs::path& scratch) {
  Server server(scratch / "integrity");
  for (const char* project : {"alpha", "beta", "gamma"}) server.create(project);
  std::uint64_t time = kStart;
  ckgit::IntegrityCheck check;
  check.repo_root = server.repos;
  check.state_root = server.state;
  check.clock = [&] { return time++; };
  check.project = "beta";
  require(ckgit::checkRepositories(check).checked == 1, "one project can be checked");
  check.project.reset();
  std::vector<std::string> order;
  check.log = [&](const std::string& text) { order.push_back(text.substr(0, text.find(':'))); };
  check.budget = std::chrono::hours(1);
  require(ckgit::checkRepositories(check).damaged == 0 && order == std::vector<std::string>({"alpha", "gamma", "beta"}),
          "the ones that waited longest come first");
  git(server.bare("gamma"), {"repack", "-a", "-d", "-q"});
  damage(packs(server.bare("gamma")).front());
  require(ckgit::checkRepositories(check).damaged == 1, "a damaged repository is found");
  auto results = ckgit::loadIntegrityResults(server.state);
  require(results.size() == 3 && !results["gamma"].intact && !results["gamma"].detail.empty() && results["alpha"].intact, "the result is on record");
  fs::remove_all(server.bare("gamma"));
  ckgit::checkRepositories(check);
  require(ckgit::loadIntegrityResults(server.state).size() == 2, "a removed project is forgotten");
}

// Every directory below the state root is either in the backup or one of those
// that are left out on purpose. A part of the server that adds one later is
// saved without any change here; if it must not be, it has to be named.
void testStateFolders(const fs::path& scratch) {
  Server server(scratch / "folders");
  server.create("alpha");
  const std::set<std::string> left_out{"runtime", "outbox", "secrets"};
  const std::string password = "password-that-stays-here";
  for (const char* directory : {"runtime", "outbox", "outbox/messages", "outbox/messages/waiting", "secrets", "later", "later/deep", "ci"}) {
    privateDirectory(server.state / directory);
  }
  writeFile(server.state / "runtime" / "server.ini", "version=1\n");
  writeFile(server.state / "outbox" / "messages" / "waiting" / "owner.ini", password + "\n");
  writeFile(server.state / "secrets" / "notify.ini", password + "\n");
  writeFile(server.state / "secrets" / "mirror-alpha.key", password + "\n");
  writeFile(server.state / "secrets" / ".staging-1", password + "\n");
  writeFile(server.state / "later" / "deep" / "record.ini", "kept=1\n");
  writeFile(server.state / "ci" / "schedule.ini", "schema_version=1\n");
  writeFile(server.root / "server.ini", "schema_version=1\n");

  const auto backup = server.root / "saved";
  ckgit::BackupOptions options;
  options.server_files = {{"server.ini", server.root / "server.ini"}};
  ckgit::backupHostedRepositories(server.paths(), backup, options);
  ckgit::verifyBackup(backup, BackupCheck::kFull, false);
  for (const auto& entry : fs::directory_iterator(server.state)) {
    const auto name = entry.path().filename().string();
    require(fs::exists(backup / "state" / name) != left_out.contains(name), "the state directory " + name + " is saved, or left out on purpose");
  }
  for (const auto& entry : fs::recursive_directory_iterator(backup)) {
    if (entry.is_regular_file()) require(!contains(readFile(entry.path()), password), "no credential is in " + entry.path().string());
  }
  require(ckgit::credentialsMissingFromBackup(backup) == std::vector<std::string>({"mirror-alpha.key", "notify.ini"}),
          "the names of the credentials are in the backup");
  options.server_files.clear();
  ckgit::backupHostedRepositories(server.paths(), server.root / "plain", options);
  require(ckgit::credentialsMissingFromBackup(server.root / "plain").empty() &&
              readFile(server.root / "plain" / "manifest.sha256").starts_with("CKGIT-BACKUP 1\n"),
          "without the configuration it stays in the older format");

  // What the services of the new server have made already stays.
  const ckgit::RecoveryPaths fresh{privateDirectory(server.root / "new-repos"), privateDirectory(server.root / "new-state"), std::nullopt};
  for (const char* directory : {"runtime", "outbox", "outbox/messages", "secrets", "ci"}) privateDirectory(fresh.state_root / directory);
  writeFile(fresh.state_root / "secrets" / "notify.ini", "new\n");
  ckgit::restoreBackup(fresh, backup);
  require(readFile(fresh.state_root / "later" / "deep" / "record.ini") == "kept=1\n" && fs::exists(fresh.state_root / "ci" / "schedule.ini"),
          "directories that this version does not know are restored");
  require(readFile(fresh.state_root / "secrets" / "notify.ini") == "new\n" && fs::exists(fresh.state_root / "outbox" / "messages") &&
              !fs::exists(fresh.state_root / "secrets" / "mirror-alpha.key"),
          "the credentials and the outgoing work of this machine are not touched");
}

}  // namespace

void testBackups() {
  const Scratch scratch("backups");
  testNamesAndRotation();
  testPushesDuringBackup(scratch.path());
  testEveryKindOfRef(scratch.path());
  testIncremental(scratch.path());
  testStateFolders(scratch.path());
  testSchedule(scratch.path());
  testFullDisk(scratch.path());
  testCrash(scratch.path());
  testSecondCopy(scratch.path());
  testCopyOverSsh(scratch.path());
  testDeletedRefs(scratch.path());
  testIntegrityCheck(scratch.path());
}
