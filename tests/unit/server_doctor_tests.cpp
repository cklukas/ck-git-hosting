// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/backup_status.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_doctor.hpp"

#include <fcntl.h>
#include <optional>

#include "ci_lab.hpp"
#include "test_support.hpp"

namespace {

using namespace ckgit_test;

constexpr std::uint64_t kNow = 1800000000;
constexpr std::uint64_t kDay = 24 * 60 * 60;

struct Server {
  explicit Server(const fs::path& root) : root(root) {
    fs::create_directories(root / "repos");
    privateDirectory(root / "state");
    privateDirectory(root / "backups");
    fs::create_directories(root / "hooks");
    writeFile(root / "hooks" / "post-receive", "#!/bin/sh\nexit 0\n", 0755);
    configure("");
    options.config_path = root / "server.ini";
    options.sysfs_root = root / "sys";
    options.now_epoch_seconds = kNow;
    options.clock_synchronised = true;
  }
  void configure(const std::string& more) const {
    writeFile(root / "server.ini", "schema_version=1\nrepo_root=" + (root / "repos").string() + "\nstate_root=" +
                                       (root / "state").string() + "\ncontrol_socket=" + (root / "s").string() +
                                       "\nhook_directory=" + (root / "hooks").string() + "\n" + more);
  }
  ckgit::ServerDoctorCheck find(const std::string& id, const std::string& project = {}) const {
    const auto report = ckgit::runServerDoctor(options);
    std::optional<ckgit::ServerDoctorCheck> found;
    for (const auto& check : report.checks) {
      if (check.id != id || check.project != project) continue;
      require(!found.has_value(), "an identifier names one finding per project: " + id);
      found = check;
      require(check.severity == ckgit::DoctorSeverity::Ok || !check.remediation.empty(),
              "a finding says what to do: " + id);
    }
    require(found.has_value(), "the doctor looks at " + id + "\n" + ckgit::renderServerDoctorText(report));
    return *found;
  }
  void expect(const std::string& id, ckgit::DoctorSeverity severity, const std::string& text,
              const std::string& project = {}) const {
    const auto check = find(id, project);
    require(check.severity == severity && check.message.find(text) != std::string::npos,
            id + " should say '" + text + "' but says: " + check.message);
  }

  fs::path root;
  ckgit::ServerDoctorOptions options;
};

constexpr auto Ok = ckgit::DoctorSeverity::Ok;
constexpr auto Warn = ckgit::DoctorSeverity::Warn;
constexpr auto Error = ckgit::DoctorSeverity::Error;

void git(const fs::path& repository, std::vector<std::string> arguments) {
  arguments.insert(arguments.begin(), {"git", "--git-dir", repository.string(), "-c", "user.name=T", "-c", "user.email=t@example.org"});
  const auto result = ckgit::runProcess(arguments, std::chrono::seconds(30));
  require(result.exit_code == 0, "Git failed: " + result.output);
}

void testRepositories(const Server& server) {
  const auto repos = server.root / "repos";
  const auto alpha = ckgit::createBareRepository(repos, "alpha", "main", false, server.root / "hooks");
  server.expect("repos.head", Ok, "exists or are empty");
  const std::string tree = ckgit::runProcess({"git", "--git-dir", alpha.string(), "hash-object", "-w", "-t", "tree", "/dev/null"}).output;
  git(alpha, {"update-ref", "refs/heads/topic/one",
              [&] {
                auto commit = ckgit::runProcess({"git", "--git-dir", alpha.string(), "-c", "user.name=T", "-c",
                                                 "user.email=t@example.org", "commit-tree", "-m", "x", tree.substr(0, 40)}).output;
                commit.pop_back();
                return commit;
              }()});
  server.expect("repos.head", Warn, "main, which does not exist", "alpha");
  require(server.find("repos.head", "alpha").remediation.find("default-branch alpha topic/one") != std::string::npos,
          "the remedy names a branch that exists");
  git(alpha, {"pack-refs", "--all"});
  server.expect("repos.head", Warn, "main, which does not exist", "alpha");
  git(alpha, {"symbolic-ref", "HEAD", "refs/heads/topic/one"});
  server.expect("repos.head", Ok, "exists or are empty");

  server.expect("repos.durability", Ok, "before they confirm");
  git(alpha, {"config", "--unset-all", "core.fsync"});
  server.expect("repos.durability", Warn, "alpha");
  git(alpha, {"config", "core.fsync", "all"});

  const auto made = [&](std::uint64_t time) {
    const struct timespec times[2] = {{static_cast<time_t>(time), 0}, {static_cast<time_t>(time), 0}};
    require(utimensat(AT_FDCWD, (alpha / "config").c_str(), times, 0) == 0, "cannot set a time");
  };
  made(kNow - kDay);
  server.expect("integrity", Ok, "checked for damage yet");
  made(kNow - 60 * kDay);
  server.expect("integrity", Warn, "alpha");
  ckgit::saveIntegrityResults(server.root / "state", {{"alpha", {kNow - 3600, 5, true, {}}}});
  server.expect("integrity", Ok, "no damage");
  ckgit::saveIntegrityResults(server.root / "state", {{"alpha", {kNow - 3600, 5, false, "missing blob 1234"}}});
  server.expect("integrity", Error, "missing blob 1234", "alpha");
  ckgit::saveIntegrityResults(server.root / "state", {{"alpha", {kNow - 60 * kDay, 5, true, {}}}});
  server.expect("integrity", Warn, "alpha");
}

void testMissingDisk(const Server& server) {
  const auto repos = server.root / "repos", state = server.root / "state";
  ckgit::sweepOrphanProjectMetadata(repos, state);
  ckgit::registerCheckout(state, "alpha", "client", ckgit::encodeCheckoutPath("/work"));
  server.expect("metadata.consistency", Ok, "match");
  fs::rename(repos, server.root / "disk");
  fs::create_directories(repos);
  server.expect("metadata.consistency", Error, "does not carry the marker");
  fs::remove(repos);
  fs::rename(server.root / "disk", repos);
  ckgit::registerCheckout(state, "gone", "client", ckgit::encodeCheckoutPath("/work"));
  server.expect("metadata.consistency", Error, "remove-project: gone");
  ckgit::sweepOrphanProjectMetadata(repos, state);
  server.expect("metadata.consistency", Error, "remove-project: gone");
  // One without metadata, of which only the last backup knew.
  ckgit::BackupStatus status;
  status.missing = {"alpha", "lost"};
  ckgit::saveBackupStatus(state, status);
  server.expect("metadata.consistency", Error, "remove-project: gone, lost");
  for (const char* name : {"gone", "lost"}) ckgit::removeProject(repos, state, name);
  server.expect("metadata.consistency", Ok, "match");

  privateDirectory(state / "events");
  writeFile(state / "events" / "events.log", "1700000000\tgit-pu1700000001\tgit-push\talpha\tclient\n");
  server.expect("metadata.events", Warn, "events.log (1 line(s))");
  ckgit::repairStateMetadata(state);
  server.expect("metadata.events", Ok, "1 damaged line(s) were repaired");
  writeFile(state / "checkouts" / "alpha" / "client.ini", "");
  server.expect("metadata.checkouts", Warn, "alpha/client");
  fs::remove(state / "checkouts" / "alpha" / "client.ini");
}

void testBackup(const Server& server) {
  const auto state = server.root / "state";
  server.expect("backup", Warn, "No backup is configured");
  server.configure("backup_root=" + (server.root / "backups").string() + "\n");
  server.expect("backup", Warn, "none was made yet");

  ckgit::BackupStatus status;
  status.backup.success_at = kNow - 3600;
  status.backup.success_bytes = 1024;
  status.verified_at = kNow - kDay;
  status.verified_set = "20270115T000000Z";
  ckgit::saveBackupStatus(state, status);
  server.expect("backup", Ok, "60 minutes ago");
  server.expect("backup.verified", Ok, "20270115T000000Z");
  server.expect("backup.disk", Warn, "same disk");

  status.backup.success_at = kNow - 3 * kDay;
  ckgit::saveBackupStatus(state, status);
  server.expect("backup", Error, "older than 48 hours");
  status.backup.failure_at = kNow - 60;
  status.backup.failure = "could not write\nthe file";
  ckgit::saveBackupStatus(state, status);
  server.expect("backup", Error, "could not write the file");
  status.backup.failure_at = 0;
  status.running_since = kNow - 600;
  status.running_pid = 2147483000;  // no such process
  ckgit::saveBackupStatus(state, status);
  server.expect("backup", Error, "was interrupted");
  status.running_pid = getpid();
  status.backup.success_at = kNow - 3600;
  ckgit::saveBackupStatus(state, status);
  server.expect("backup", Ok, "60 minutes ago");
  status.running_since = 0;
  status.verified_at = kNow - 40 * kDay;
  ckgit::saveBackupStatus(state, status);
  server.expect("backup.verified", Warn, "40 days ago");

  server.configure("backup_root=" + (server.root / "backups").string() + "\nbackup_copy_to=nas@nas:/backups/pi\n");
  server.expect("backup.copy", Error, "no second copy");
  status.copy.success_at = kNow - 7200;
  ckgit::saveBackupStatus(state, status);
  server.expect("backup.copy", Ok, "nas@nas:/backups/pi");
  status.copy.failure_at = kNow - 60;
  status.copy.failure = "connection refused";
  ckgit::saveBackupStatus(state, status);
  server.expect("backup.copy", Error, "connection refused");
}

void testMachine(const Server& server) {
  const auto has = [&](const std::string& id) {
    for (const auto& check : ckgit::runServerDoctor(server.options).checks) if (check.id == id) return true;
    return false;
  };
  require(!has("power"), "other hardware than a Raspberry Pi is not reported on");
  const auto hwmon = server.root / "sys" / "class" / "hwmon" / "hwmon3";
  const auto firmware = server.root / "sys" / "devices" / "platform" / "soc" / "soc:firmware";
  fs::create_directories(hwmon);
  fs::create_directories(firmware);
  writeFile(hwmon / "name", "rpi_volt\n");
  writeFile(hwmon / "in0_lcrit_alarm", "0\n");
  writeFile(firmware / "get_throttled", "0\n");
  server.expect("power", Ok, "sufficient");
  writeFile(firmware / "get_throttled", "50000\n");
  server.expect("power", Warn, "at least once");
  writeFile(hwmon / "in0_lcrit_alarm", "1\n");
  server.expect("power", Error, "right now");
  writeFile(hwmon / "in0_lcrit_alarm", "0\n");
  writeFile(firmware / "get_throttled", "0x4\n");
  server.expect("power", Warn, "too hot");
  writeFile(firmware / "get_throttled", "50005\n");
  server.expect("power", Error, "right now");

  server.expect("clock", Ok, "is synchronised");
  auto adrift = server;
  adrift.options.clock_synchronised = false;
  adrift.expect("clock", Warn, "not synchronised");

  server.expect("daemon", Error, "does not answer");
  require(!has("runner"), "a server without CI needs no runner");
  server.configure("ci_build_root=" + (server.root / "build").string() + "\n");
  server.expect("runner", Error, "is not running");
  ckgit::recordRuntimeComponent(server.root / "state", "ck-ci-runnerd", ckgit::buildVersion());
  server.expect("runner", Ok, "is running");
  ckgit::recordRuntimeComponent(server.root / "state", "ck-ci-runnerd", "0.1.0");
  server.expect("runner", Warn, "still runs version 0.1.0");
  ckgit::writeCiRunnerRecord(server.root / "state", {"laptop", true, kNow, "0.9.1", {}});
  server.expect("ci.runner_versions", Warn, "laptop (0.9.1)");
}

void testReport(const Server& server) {
  const auto report = ckgit::runServerDoctor(server.options);
  const auto json = ckgit::renderServerDoctorJson(report);
  require(json.starts_with("{\"schema_version\":1,\"status\":\"error\",\"checked_epoch_seconds\":1800000000,") &&
              json.find("\"id\":\"integrity\",\"severity\":\"warn\"") != std::string::npos,
          "the JSON report can be read by a program: " + json);
  auto broken = server.options;
  broken.config_path = server.root / "missing.ini";
  require(ckgit::runServerDoctor(broken).hasErrors(), "a missing configuration is a finding, not an exception");

  // Fingerprints as `ssh-keygen -lf` prints them for this key.
  writeFile(server.root / "keys",
            "restrict,command=\"/bin/sh --client-id a\" ssh-ed25519 "
            "AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl a\n");
  const auto keys = ckgit::inspectAuthorizedKeysFile(server.root / "keys");
  const auto printed = ckgit::runProcess({"ssh-keygen", "-lf", (server.root / "keys").string()});
  require(keys.size() == 1 && keys[0].key_fingerprint == "SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU",
          "a key fingerprint has OpenSSH's form: " + keys[0].key_fingerprint);
  require(printed.exit_code != 0 || printed.output.find(keys[0].key_fingerprint) != std::string::npos,
          "ssh-keygen prints the same fingerprint: " + printed.output);
}

void testCi() {
  cilab::Lab lab;
  // The findings about CI work. One kind of problem in one project is one finding.
  const auto look = [&](std::uint64_t now) {
    ckgit::ServerDoctorOptions options;
    options.repo_root = lab.repositories;
    options.state_root = lab.state;
    options.now_epoch_seconds = now;
    std::vector<ckgit::ServerDoctorCheck> found;
    for (auto& check : ckgit::runServerDoctor(options).checks)
      if (check.id.starts_with("ci.") && !check.id.starts_with("ci.runner")) found.push_back(std::move(check));
    return found;
  };
  const auto only = [](const std::vector<ckgit::ServerDoctorCheck>& checks, const std::string& id,
                       ckgit::DoctorSeverity severity, const std::string& project) {
    std::string seen;
    for (const auto& check : checks) seen += check.id + " [" + check.project + "] " + check.message + "\n";
    require(checks.size() == 1 && checks[0].id == id && checks[0].severity == severity && checks[0].project == project,
            "the doctor reports " + id + " and nothing else, but: " + seen);
    return checks[0];
  };
  constexpr std::uint64_t kQueued = 1790000000;  // see Lab::request
  only(look(kQueued), "ci.work", Ok, "");
  const std::string job = "    runs_on: [windows, x64]\n    steps:\n      - run: [make]\n";
  const auto commit = lab.commit("version: 2\non: { branches: [main] }\njobs:\n  - name: win\n" + job);
  const auto run = lab.push(commit);
  only(look(kQueued + 600), "ci.work", Ok, "");
  const auto waiting = only(look(kQueued + 3 * 3600), "ci.waiting", Warn, "demo");
  require(waiting.message.find("windows, x64") != std::string::npos && waiting.message.find(run) != std::string::npos &&
              waiting.remediation.find("ci cancel demo RUN") != std::string::npos,
          "a run that waits for a missing runner is named, with what ends it: " + waiting.message);
  writeFile(lab.state / "ci" / "spool" / "x.job.rejected", "?");
  only(look(kQueued), "ci.records", Warn, "");
}

}  // namespace

void testServerDoctor() {
  const Scratch scratch("doctor");
  const Server server(scratch.path());
  testRepositories(server);
  testMissingDisk(server);
  testBackup(server);
  testMachine(server);
  testReport(server);
  testCi();
}
