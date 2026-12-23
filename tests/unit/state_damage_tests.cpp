// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What a full disk, a power cut, an unmounted disk or an older version leaves
// in the server's own files, and that the server settles it without losing
// what was confirmed.

#include "ckgit/backup_status.hpp"
#include "ckgit/durable_file.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/project_index.hpp"
#include "ckgit/repository_settings.hpp"
#include "ckgit/repository_store.hpp"

#include <algorithm>

#include "test_support.hpp"

namespace {

using namespace ckgit_test;

std::string line(std::uint64_t epoch, const std::string& project, const std::string& client) {
  return std::to_string(epoch) + "\tgit-push\t" + project + "\t" + client + "\n";
}

std::vector<std::string> clients(const fs::path& state, const std::string& project) {
  std::vector<std::string> result;
  for (const auto& event : ckgit::loadProjectEvents(state, project, 128)) result.push_back(event.client_id);
  return result;
}

fs::path stateWithLog(const fs::path& root, const std::string& content) {
  std::error_code ignored;
  fs::remove_all(root, ignored);
  privateDirectory(root);
  writeFile(privateDirectory(root / "events") / "events.log", content);
  return root;
}

void testUnfinishedAppend(const fs::path& scratch) {
  const std::string before = line(1700000001, "alpha", "first");
  const std::string cut = line(1700000002, "alpha", "second");
  for (std::size_t length = 0; length < cut.size(); ++length) {
    // A power cut in the middle of an append.
    const auto state = stateWithLog(scratch / "cut", before + cut.substr(0, length));
    require(clients(state, "alpha") == std::vector<std::string>{"first"}, "an unfinished event is not read as one");
    ckgit::appendStateEvent(state, "git-push", "alpha", "third");
    require(clients(state, "alpha") == std::vector<std::string>({"first", "third"}),
            "the next event stands on a line of its own after a cut at byte " + std::to_string(length));
    require(ckgit::inspectStateMetadata(state).event_logs.empty(), "no damaged line is left");

    // What older versions made of it: the next event behind the unfinished one.
    const auto glued = stateWithLog(scratch / "glued",
                                    before + cut.substr(0, length) + line(1700000003, "alpha", "third") +
                                        line(1700000004, "beta", "fourth"));
    require(clients(glued, "alpha") == std::vector<std::string>({"first", "third"}) &&
                clients(glued, "beta") == std::vector<std::string>{"fourth"},
            "every complete event is read from a damaged log cut at byte " + std::to_string(length));
    require(ckgit::inspectStateMetadata(glued).event_logs.empty() == (length == 0), "the damaged line is reported");
    require(ckgit::listProjectMetadataNames(glued) == std::vector<std::string>({"alpha", "beta"}),
            "project names are read from a damaged log");
    require(ckgit::repairStateMetadata(glued) == (length == 0 ? 0U : 1U), "the damaged line is repaired once");
    require(ckgit::repairStateMetadata(glued) == 0, "a repaired log needs no repair");
    require(readFile(glued / "events" / "events.log") ==
                before + line(1700000003, "alpha", "third") + line(1700000004, "beta", "fourth"),
            "the repaired log holds every complete event and nothing else");
    require(ckgit::inspectStateMetadata(glued).repaired_event_lines == (length == 0 ? 0U : 1U),
            "the repaired line is on record");
  }
  // Damage that no event can be found in costs its own line only.
  const auto noise = stateWithLog(scratch / "noise", before + std::string("\0\0\0\0\n", 5) + "text\n\n" +
                                                         line(1700000005, "alpha", "fifth"));
  require(clients(noise, "alpha") == std::vector<std::string>({"first", "fifth"}), "unreadable lines are passed over");
  ckgit::removeProjectMetadata(noise, "alpha");
  require(readFile(noise / "events" / "events.log").empty(), "a damaged log can be cleaned of a removed project");
}

void testFullDisk(const fs::path& scratch) {
  const std::string before = line(1700000001, "alpha", "first");
  const auto state = stateWithLog(scratch / "full", before);
  for (const rlim_t room : {rlim_t{0}, rlim_t{1}, rlim_t{20}, rlim_t{30}}) {
    require(failsWithFileLimit(before.size() + room, [&] { ckgit::appendStateEvent(state, "git-push", "alpha", "second"); }),
            "an event that does not fit is reported");
    require(readFile(state / "events" / "events.log") == before, "a failed append leaves nothing behind");
  }
  ckgit::appendStateEvent(state, "git-push", "alpha", "third");
  require(clients(state, "alpha") == std::vector<std::string>({"first", "third"}), "recording goes on when there is space");

  ckgit::registerCheckout(state, "alpha", "client", ckgit::encodeCheckoutPath("/work/alpha"));
  const auto record = readFile(state / "checkouts" / "alpha" / "client.ini");
  require(failsWithFileLimit(8, [&] {
            ckgit::registerCheckout(state, "alpha", "client", ckgit::encodeCheckoutPath("/work/elsewhere"), true);
          }), "a registration that does not fit is reported");
  require(readFile(state / "checkouts" / "alpha" / "client.ini") == record &&
              std::distance(fs::directory_iterator(state / "checkouts" / "alpha"), fs::directory_iterator{}) == 1,
          "a failed registration keeps the previous record and leaves no staging file");

  ckgit::BackupStatus status;
  status.backup.success_at = 5;
  ckgit::saveBackupStatus(state, status);
  status.backup.success_at = 6;
  require(failsWithFileLimit(8, [&] { ckgit::saveBackupStatus(state, status); }), "a status that does not fit is reported");
  require(ckgit::loadBackupStatus(state).backup.success_at == 5, "the previous status survives a full disk");
}

void testInterruptedRotation(const fs::path& scratch) {
  // An older version archives with link() and unlink(); a crash in between
  // leaves one file with two names.
  const auto state = stateWithLog(scratch / "rotation", line(1700000001, "alpha", "first"));
  const auto events = state / "events";
  fs::create_hard_link(events / "events.log", events / "events.2026-11.log");
  require(clients(state, "alpha") == std::vector<std::string>{"first"}, "an event in both names is read once");
  ckgit::appendStateEvent(state, "git-push", "alpha", "second");
  require(clients(state, "alpha") == std::vector<std::string>({"first", "second"}) &&
              readFile(events / "events.2026-11.log") == line(1700000001, "alpha", "first"),
          "the next event finishes the rotation instead of growing the archive");
}

void testDamagedCheckoutRecord(const fs::path& scratch) {
  const auto state = privateDirectory(scratch / "checkout");
  ckgit::registerCheckout(state, "alpha", "good", ckgit::encodeCheckoutPath("/work/alpha"));
  ckgit::registerCheckout(state, "alpha", "bad", ckgit::encodeCheckoutPath("/work/alpha"));
  writeFile(state / "checkouts" / "alpha" / "bad.ini", "schema_version=1\nclient_");
  writeFile(state / "checkouts" / "alpha" / ".staging-1-0", "left by a crash");
  require(ckgit::loadCheckoutMetadata(state, "alpha").size() == 1, "one damaged report does not hide the others");
  require(ckgit::inspectStateMetadata(state).checkout_records == std::vector<std::string>{"alpha/bad"},
          "the damaged report is named");
  ckgit::registerCheckout(state, "alpha", "bad", ckgit::encodeCheckoutPath("/work/alpha"));
  require(ckgit::loadCheckoutMetadata(state, "alpha").size() == 2, "the client's next report replaces the damaged one");
  ckgit::repairStateMetadata(state);
  require(!fs::exists(state / "checkouts" / "alpha" / ".staging-1-0"), "staging files of a crash are removed");
}

void testMissingRepositoryRoot(const fs::path& scratch) {
  const auto state = privateDirectory(scratch / "root-state");
  const auto repos = scratch / "mount";
  fs::create_directories(repos);
  for (const auto* name : {"alpha", "beta"}) {
    ckgit::createBareRepository(repos, name, "main");
    ckgit::registerHostedCheckout(repos, state, name, "client", ckgit::encodeCheckoutPath("/work"));
  }
  const auto known = std::vector<std::string>{"alpha", "beta"};
  const auto unmount = [&] {
    fs::rename(repos, scratch / "disk");
    fs::create_directories(repos);
  };
  const auto mount = [&] {
    fs::remove_all(repos);
    fs::rename(scratch / "disk", repos);
  };

  // The first start of this version, with the disk missing: nothing says yet
  // which directory is the right one, and the projects are not in it.
  unmount();
  auto swept = ckgit::sweepOrphanProjectMetadata(repos, state);
  require(swept.removed.empty() && swept.kept == known && !swept.doubt.empty() &&
              ckgit::listProjectMetadataNames(state) == known && !fs::exists(repos / ".ckgit-root"),
          "metadata of an unmarked empty root is kept");
  mount();
  require(ckgit::sweepOrphanProjectMetadata(repos, state).doubt.empty() &&
              ckgit::inspectRepositoryRoot(repos, state).confirmed,
          "a root that holds every known project is adopted");

  unmount();
  {
    ckgit::ProjectIndex index(repos, state);
    index.sweep();
  }
  swept = ckgit::sweepOrphanProjectMetadata(repos, state);
  require(swept.kept == known && ckgit::listProjectMetadataNames(state) == known &&
              ckgit::loadCheckoutMetadata(state, "alpha").size() == 1 && !ckgit::loadProjectEvents(state, "beta").empty(),
          "checkouts and events survive a start without the repository disk");
  // A marker from another time in the directory below the mount point.
  writeFile(repos / ".ckgit-root", "ckgit repository root, do not remove\nid=00\n");
  require(ckgit::sweepOrphanProjectMetadata(repos, state).kept == known, "another root's marker is not trusted");
  mount();

  fs::remove_all(repos / "beta.git");
  swept = ckgit::sweepOrphanProjectMetadata(repos, state);
  require(swept.removed.empty() && swept.kept == std::vector<std::string>{"beta"} && swept.doubt.empty() &&
              ckgit::listProjectMetadataNames(state) == known,
          "in the right root, a repository that nobody removed is missing, not deleted");
  require(ckgit::removeProject(repos, state, "beta").empty() && ckgit::sweepOrphanProjectMetadata(repos, state).kept.empty() &&
              ckgit::listProjectMetadataNames(state) == std::vector<std::string>{"alpha"},
          "until the administrator says that it was meant");
  fs::rename(repos / "alpha.git", scratch / "alpha.git");
  fs::create_directory_symlink(scratch / "alpha.git", repos / "alpha.git");
  require(ckgit::sweepOrphanProjectMetadata(repos, state).removed.empty(), "a project that became a link is not swept");
}

void testRepositorySettings(const fs::path& scratch) {
  const auto repos = scratch / "settings";
  fs::create_directories(repos);
  const auto repository = ckgit::createBareRepository(repos, "alpha", "main");
  require(ckgit::missingRepositorySettings(repository).empty(), "a new repository has every setting");
  const auto git = [&](std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), {"git", "--git-dir", repository.string(), "config"});
    const auto result = ckgit::runProcess(arguments);
    return result.exit_code == 0 ? result.output : "exit " + std::to_string(result.exit_code);
  };
  if (ckgit::gitVersionAtLeast(2, 36)) {
    require(git({"--get", "core.fsync"}) == "committed,reference\n", "a push is on the disk before it is confirmed");
    git({"core.fsyncObjectFiles", "true"});
    require(ckgit::applyRepositorySettings(repository) && git({"--get", "core.fsyncObjectFiles"}) == "exit 1",
            "a setting that this Git only warns about is removed");
    git({"core.fsync", "all"});
    require(!ckgit::applyRepositorySettings(repository) && git({"--get", "core.fsync"}) == "all\n",
            "a stricter choice of the administrator stays");
  }
  // As created by an older version.
  git({"--unset-all", "core.fsync"});
  git({"--unset-all", "transfer.hideRefs"});
  require(ckgit::missingRepositorySettings(repository) == std::vector<std::string>({"core.fsync", "transfer.hideRefs"}),
          "missing settings are named");
  {
    ckgit::ProjectIndex index(repos);
    index.sweep();
  }
  require(ckgit::missingRepositorySettings(repository).empty(), "the daemon adds missing settings");

  writeFile(repository / "config",
            "[core]\n\tbare = true ; comment\n\thooksPath = \"/a b/#c\" # other\n[Section \"Sub.Name\"] key\n"
            "\tKey = one\\\n two\n[transfer]\n\thideRefs = x\n\thideRefs = \"y\\\"z\"\n");
  const auto values = ckgit::readRepositoryConfig(repository);
  require(values.at("core.bare").back() == "true" && values.at("core.hookspath").back() == "/a b/#c" &&
              values.at("section.Sub.Name.key") == std::vector<std::string>({"true", "one two"}) &&
              values.at("transfer.hiderefs") == std::vector<std::string>({"x", "y\"z"}),
          "a configuration file is read as Git reads it");
}

}  // namespace

void testStateDamage() {
  const Scratch scratch("damage");
  testUnfinishedAppend(scratch.path());
  testFullDisk(scratch.path());
  testInterruptedRotation(scratch.path());
  testDamagedCheckoutRecord(scratch.path());
  testMissingRepositoryRoot(scratch.path());
  testRepositorySettings(scratch.path());
}
