// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/server_doctor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "ckgit/backup_status.hpp"
#include "ckgit/ci_health.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/mirror.hpp"
#include "ckgit/mirror_report.hpp"
#include "ckgit/mirror_service.hpp"
#include "ckgit/notify.hpp"
#include "ckgit/outbox.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_settings.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/system_clock.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;

const char* severityName(DoctorSeverity s) {
  switch (s) {
    case DoctorSeverity::Ok: return "ok";
    case DoctorSeverity::Warn: return "warn";
    case DoctorSeverity::Error: return "error";
  }
  return "error";
}

constexpr std::uint64_t kMiB = 1024ULL * 1024;
constexpr std::uint64_t kGiB = 1024 * kMiB;
constexpr std::uint64_t kDay = 24 * 60 * 60;
// Free space is judged by its amount and by its share. The share alone would
// call 300 GiB on a large disk "nearly full", so it only counts below a size
// that a few large pushes or CI runs can fill.
constexpr std::uint64_t kDiskWarnBytes = 512 * kMiB;
constexpr std::uint64_t kDiskErrorBytes = 64 * kMiB;
constexpr std::uint64_t kDiskWarnPercent = 5;
constexpr std::uint64_t kDiskErrorPercent = 1;
constexpr std::uint64_t kDiskWarnShareBelow = 20 * kGiB;
constexpr std::uint64_t kDiskErrorShareBelow = 2 * kGiB;
// Every repository gets its turn within this time; see integrity_check.hpp.
constexpr std::uint64_t kIntegrityMaximumAge = 45 * kDay;
constexpr std::uint64_t kBackupMaximumDuration = 2 * kDay;
// How long a CI run may wait before that is worth a word.
constexpr std::uint64_t kCiLongWait = 60 * 60;

std::string joined(const std::vector<std::string>& items) {
  constexpr std::size_t kShown = 12;
  std::string list;
  for (std::size_t index = 0; index < items.size() && index < kShown; ++index) {
    if (index != 0) list += ", ";
    list += items[index];
  }
  if (items.size() > kShown) list += " and " + std::to_string(items.size() - kShown) + " more";
  return list;
}

std::string age(std::uint64_t now, std::uint64_t then) {
  if (then >= now) return "just now";
  const std::uint64_t seconds = now - then;
  if (seconds < 2 * 60) return std::to_string(seconds) + " seconds ago";
  if (seconds < 2 * 60 * 60) return std::to_string(seconds / 60) + " minutes ago";
  if (seconds < 2 * kDay) return std::to_string(seconds / 3600) + " hours ago";
  return std::to_string(seconds / kDay) + " days ago";
}

std::uint64_t modifiedAt(const fs::path& path) {
  struct stat status {};
  return lstat(path.c_str(), &status) == 0 ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, status.st_mtime)) : 0;
}

std::string firstLine(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::string line;
  std::getline(in, line);
  while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())) != 0) line.pop_back();
  return line;
}

// The numeric part of a version ("1.2.3-45-gabc" is 1.2.3). Builds of one
// release differ behind it and are not told apart.
std::vector<unsigned> versionNumbers(std::string_view version) {
  std::vector<unsigned> numbers;
  if (version.starts_with('v')) version.remove_prefix(1);
  while (!version.empty() && numbers.size() < 4) {
    unsigned number = 0;
    const auto [end, error] = std::from_chars(version.data(), version.data() + version.size(), number);
    if (error != std::errc{}) break;
    numbers.push_back(number);
    version.remove_prefix(static_cast<std::size_t>(end - version.data()));
    if (!version.starts_with('.')) break;
    version.remove_prefix(1);
  }
  return numbers;
}

bool olderVersion(std::string_view version, std::string_view than) {
  const auto left = versionNumbers(version), right = versionNumbers(than);
  return !left.empty() && !right.empty() && left < right;
}

// The branches of a repository, read from its files. Starting Git for each of
// many repositories would make a frequent check expensive.
std::set<std::string> branchesOf(const fs::path& repository) {
  std::set<std::string> branches;
  constexpr std::string_view prefix = "refs/heads/";
  std::ifstream packed(repository / "packed-refs", std::ios::binary);
  for (std::string line; std::getline(packed, line);) {
    const auto space = line.find(' ');
    if (space == std::string::npos || line.front() == '#') continue;
    const std::string_view name = std::string_view(line).substr(space + 1);
    if (name.starts_with(prefix)) branches.emplace(name.substr(prefix.size()));
  }
  const auto heads = repository / "refs" / "heads";
  std::error_code error;
  if (!fs::is_directory(heads, error)) return branches;
  for (const auto& entry : fs::recursive_directory_iterator(heads)) {
    const auto name = entry.path().lexically_relative(heads).generic_string();
    if (entry.is_regular_file() && !name.ends_with(".lock")) branches.insert(name);
  }
  return branches;
}

class Doctor {
 public:
  explicit Doctor(const ServerDoctorOptions& options)
      : options_(options),
        now_(options.now_epoch_seconds != 0
                 ? options.now_epoch_seconds
                 : static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)))) {}

  ServerDoctorReport run() {
    report_.checked_epoch_seconds = now_;
    if (!readConfiguration()) return std::move(report_);
    // One check that cannot be made is a finding of its own and never costs the
    // others.
    guarded("repo_root", [this] { checkRepositoryRoot(); });
    guarded("state_root", [this] { checkStateRoot(); });
    guarded("pages_root", [this] { checkPagesRoot(); });
    guarded("repos", [this] { checkRepositories(); });
    if (state_ok_) {
      guarded("metadata.consistency", [this] { checkMetadataConsistency(); });
      guarded("metadata.events", [this] { checkMetadataDamage(); });
      guarded("integrity", [this] { checkIntegrity(); });
      guarded("ci.work", [this] { checkCiWork(); });
      guarded("ci.runners", [this] { checkCiRunners(); });
      guarded("mirror", [this] { checkMirrors(); });
    }
    // What follows describes a running server, so it needs its configuration.
    if (config_.has_value()) {
      guarded("daemon", [this] { checkDaemon(); });
      if (state_ok_) guarded("services", [this] { checkServices(); });
      if (state_ok_) guarded("backup", [this] { checkBackup(); });
      if (state_ok_) guarded("messages", [this] { checkMessages(); });
      guarded("power", [this] { checkPower(); });
      guarded("clock", [this] { checkClock(); });
    }
    return std::move(report_);
  }

 private:
  void add(std::string id, DoctorSeverity severity, std::string message, std::string remediation = {},
           std::string project = {}) {
    report_.checks.push_back(
        {std::move(id), severity, std::move(message), std::move(remediation), std::move(project)});
  }

  void guarded(const std::string& id, const std::function<void()>& check) {
    try {
      check();
    } catch (const std::exception& error) {
      add(id, DoctorSeverity::Error, std::string("This check could not be made: ") + error.what(),
          "Look at the named file or directory: its permissions, its owner, and the health of the disk.");
    }
  }

  std::string configArgument() const {
    return " --config " + (options_.config_path.has_value() ? options_.config_path->string() : std::string("FILE"));
  }

  bool readConfiguration() {
    repo_root_ = options_.repo_root;
    state_root_ = options_.state_root;
    pages_root_ = options_.pages_root;
    hook_directory_ = options_.hook_directory;
    control_socket_ = options_.control_socket;
    if (!options_.config_path.has_value() || options_.config_path->empty()) return true;
    try {
      config_ = loadServerConfig(*options_.config_path);
    } catch (const std::exception& error) {
      add("config", DoctorSeverity::Error, std::string("Server configuration failed validation: ") + error.what(),
          "Fix syntax or path errors in " + options_.config_path->string());
      return false;
    }
    add("config", DoctorSeverity::Ok, "Valid server configuration: " + options_.config_path->string());
    if (repo_root_.empty()) repo_root_ = config_->repo_root;
    if (state_root_.empty() && config_->state_root.has_value()) state_root_ = *config_->state_root;
    if (!pages_root_.has_value()) pages_root_ = config_->pages_root;
    if (!hook_directory_.has_value()) hook_directory_ = config_->hook_directory;
    if (!control_socket_.has_value() && !config_->control_socket.empty()) control_socket_ = config_->control_socket;
    return true;
  }

  void checkDiskSpace(const std::string& id, const fs::path& path, const std::string& label,
                      const std::string& remediation =
                          "Free disk space, for instance with `ckgit-admin ci prune --all` or `ckgit-admin trash purge`.") {
    struct statvfs info {};
    if (statvfs(path.c_str(), &info) != 0) {
      add(id, DoctorSeverity::Warn,
          "Could not query free disk space on " + label + " (" + path.string() + "): " + std::strerror(errno),
          "Verify filesystem mount health and permissions.");
      return;
    }
    const std::uint64_t unit = info.f_frsize;
    const std::uint64_t available = static_cast<std::uint64_t>(info.f_bavail) * unit;
    const std::uint64_t total = static_cast<std::uint64_t>(info.f_blocks) * unit;
    const auto below = [&](std::uint64_t percent, std::uint64_t cap) {
      return available < cap && available / percent < total / 100;
    };
    const std::string amount = formatBytes(available) + " of " + formatBytes(total);
    if (available < kDiskErrorBytes || below(kDiskErrorPercent, kDiskErrorShareBelow)) {
      add(id, DoctorSeverity::Error, label + " has critically low free space: " + amount, remediation);
    } else if (available < kDiskWarnBytes || below(kDiskWarnPercent, kDiskWarnShareBelow)) {
      add(id, DoctorSeverity::Warn, label + " free space is low: " + amount, remediation);
    } else if (info.f_files != 0 && info.f_favail < info.f_files / 100) {
      add(id, DoctorSeverity::Warn,
          label + " can take only " + std::to_string(info.f_favail) + " more files, although " + formatBytes(available) +
              " are free",
          remediation);
    } else {
      add(id, DoctorSeverity::Ok, label + " free disk space: " + amount);
    }
  }

  void checkRepositoryRoot() {
    if (repo_root_.empty()) {
      add("repo_root", DoctorSeverity::Error, "repo_root is not configured.",
          "Set repo_root=/path/to/repos in server.ini or pass --repo-root.");
      return;
    }
    struct stat status {};
    if (lstat(repo_root_.c_str(), &status) != 0) {
      add("repo_root", DoctorSeverity::Error,
          "repo_root does not exist or cannot be inspected: " + repo_root_.string() + ": " + std::strerror(errno),
          "Check that its disk is mounted. On a new server, create it with `install -d -m 0750 " + repo_root_.string() +
              "`.");
      return;
    }
    if (!S_ISDIR(status.st_mode)) {
      add("repo_root", DoctorSeverity::Error, "repo_root is not a regular non-symlink directory: " + repo_root_.string(),
          "Point repo_root at a real directory (not a symlink).");
      return;
    }
    repositories_ok_ = true;
    add("repo_root", DoctorSeverity::Ok, "repo_root is a valid directory: " + repo_root_.string());
    checkDiskSpace("disk.repo_root", repo_root_, "repo_root");
  }

  void checkStateRoot() {
    if (state_root_.empty()) {
      add("state_root", DoctorSeverity::Error, "state_root is not configured.",
          "Set state_root=/path/to/state in server.ini or pass --state-root.");
      return;
    }
    struct stat status {};
    if (lstat(state_root_.c_str(), &status) != 0) {
      add("state_root", DoctorSeverity::Error,
          "state_root does not exist or cannot be inspected: " + state_root_.string() + ": " + std::strerror(errno),
          "Check that its disk is mounted. On a new server, create it with `install -d -m 0700 " +
              state_root_.string() + "`.");
      return;
    }
    if (!S_ISDIR(status.st_mode)) {
      add("state_root", DoctorSeverity::Error, "state_root is not a regular non-symlink directory: " + state_root_.string(),
          "Point state_root at a real private directory.");
      return;
    }
    if (status.st_uid != geteuid()) {
      add("state_root", DoctorSeverity::Error,
          "state_root is not owned by the current service user (uid " + std::to_string(geteuid()) + ").",
          "Run `ckgit-admin doctor` as the service user or fix ownership with `chown`.");
      return;
    }
    if ((status.st_mode & 0077) != 0) {
      add("state_root.mode", DoctorSeverity::Error,
          "state_root has overly permissive mode (must be 0700): " + state_root_.string(),
          "Run `chmod 0700 " + state_root_.string() + "`.");
      return;
    }
    state_ok_ = true;
    add("state_root", DoctorSeverity::Ok, "state_root is private (0700) and owned by current user: " + state_root_.string());
    std::vector<std::string> unsafe;
    for (const char* name : {"checkouts", "projects", "events", "ci", "releases", "runtime", "outbox", "secrets"}) {
      struct stat entry {};
      if (lstat((state_root_ / name).c_str(), &entry) == 0 &&
          (!S_ISDIR(entry.st_mode) || entry.st_uid != geteuid() || (entry.st_mode & 0077) != 0)) {
        unsafe.emplace_back(name);
      }
    }
    if (!unsafe.empty()) {
      add("state_root.subdirs", DoctorSeverity::Error,
          "Private state subdirectories have invalid mode or ownership: " + joined(unsafe),
          "Run `chmod 0700` on private directories under " + state_root_.string() + ".");
    }
    checkDiskSpace("disk.state_root", state_root_, "state_root");
  }

  void checkPagesRoot() {
    if (!pages_root_.has_value() || pages_root_->empty()) return;
    struct stat status {};
    if (lstat(pages_root_->c_str(), &status) != 0 || !S_ISDIR(status.st_mode)) {
      add("pages_root", DoctorSeverity::Warn, "Configured pages_root is missing or not a directory: " + pages_root_->string(),
          "Create pages_root with `install -d -m 0755 " + pages_root_->string() + "`.");
      return;
    }
    add("pages_root", DoctorSeverity::Ok, "pages_root is available: " + pages_root_->string());
    checkDiskSpace("disk.pages_root", *pages_root_, "pages_root");
  }

  void checkRepositories() {
    if (!repositories_ok_) return;
    for (const auto& entry : fs::directory_iterator(repo_root_)) {
      const auto filename = entry.path().filename().string();
      if (filename.front() == '.' || !filename.ends_with(".git") || !fs::is_directory(entry.symlink_status())) continue;
      const auto project = filename.substr(0, filename.size() - 4);
      if (isValidProjectName(project)) projects_.insert(project);
    }
    const auto findings_before = report_.checks.size();
    std::vector<std::string> unreadable, without_hook, not_durable;
    for (const auto& project : projects_) {
      const auto repository = repo_root_ / (project + ".git");
      checkHead(project, repository);
      std::map<std::string, std::vector<std::string>> settings;
      try {
        settings = readRepositoryConfig(repository);
        if (const auto missing = missingRepositorySettings(repository);
            std::any_of(missing.begin(), missing.end(), [](const auto& key) { return key.starts_with("core."); })) {
          not_durable.push_back(project);
        }
      } catch (const std::exception&) {
        unreadable.push_back(project);
        continue;
      }
      const auto configured = settings.find("core.hookspath");
      const fs::path hook = (configured == settings.end() ? repository / "hooks" : fs::path(configured->second.back())) /
                            "post-receive";
      const bool usable = access(hook.c_str(), X_OK) == 0 &&
                          (!hook_directory_.has_value() || hook_directory_->empty() ||
                           access((*hook_directory_ / "post-receive").c_str(), X_OK) == 0);
      if (!usable) without_hook.push_back(project);
    }
    const std::string all = "All " + std::to_string(projects_.size()) + " hosted repositories ";
    if (report_.checks.size() == findings_before) {
      add("repos.head", DoctorSeverity::Ok, all + "have a default branch that exists or are empty.");
    }
    if (!unreadable.empty()) {
      add("repos.config", DoctorSeverity::Error, "The Git configuration cannot be read in: " + joined(unreadable),
          "Check permissions and disk health, then restore the `config` file from a backup's configs directory.");
    }
    if (without_hook.empty()) {
      add("repos.hooks", DoctorSeverity::Ok, all + "have a post-receive hook configured.");
    } else {
      add("repos.hooks", DoctorSeverity::Warn, "Repositories missing an active post-receive hook: " + joined(without_hook),
          "Configure core.hooksPath or install the post-receive hook symlink.");
    }
    if (not_durable.empty()) {
      add("repos.durability", DoctorSeverity::Ok, all + "write a push to the disk before they confirm it.");
    } else {
      add("repos.durability", DoctorSeverity::Warn,
          "A power cut can lose pushes that were confirmed moments before in: " + joined(not_durable),
          "Restart ck-git-hostingd, which adds the missing Git settings.");
    }
  }

  void checkHead(const std::string& project, const fs::path& repository) {
    const auto head = firstLine(repository / "HEAD");
    constexpr std::string_view prefix = "ref: refs/heads/";
    if (!head.starts_with(prefix) || !isValidBranchName(head.substr(prefix.size()))) {
      add("repos.head", DoctorSeverity::Error, "The HEAD of " + project + " names no branch, so a clone checks nothing out.",
          "Run `ckgit-admin default-branch " + project + " BRANCH" + configArgument() + "`.", project);
      return;
    }
    // Git keeps refs in another format here; it is only asked where needed.
    std::set<std::string> branches;
    std::error_code error;
    if (fs::is_directory(repository / "reftable", error)) {
      const auto listed = runProcess({"git", "--git-dir", repository.string(), "for-each-ref",
                                      "--format=%(refname:lstrip=2)", "refs/heads"},
                                     std::chrono::seconds(10), 1024 * 1024);
      std::istringstream lines(listed.output);
      for (std::string line; std::getline(lines, line);) branches.insert(line);
    } else {
      branches = branchesOf(repository);
    }
    const auto branch = head.substr(prefix.size());
    if (branches.empty() || branches.count(branch) != 0) return;
    add("repos.head", DoctorSeverity::Warn,
        "The default branch of " + project + " is " + branch + ", which does not exist, so a clone checks nothing out.",
        "Run `ckgit-admin default-branch " + project + " " + *branches.begin() + configArgument() +
            "` or name another branch.",
        project);
  }

  void checkMetadataConsistency() {
    if (!repositories_ok_) return;
    // The last backup knows projects without metadata as well.
    std::set<std::string> known;
    for (const auto& project : listProjectMetadataNames(state_root_)) known.insert(project);
    for (const auto& project : loadBackupStatus(state_root_).missing) known.insert(project);
    std::vector<std::string> orphans;
    for (const auto& project : known) {
      struct stat status {};
      if (lstat((repo_root_ / (project + ".git")).c_str(), &status) != 0 && errno == ENOENT &&
          !wasProjectRemoved(state_root_, project)) orphans.push_back(project);
    }
    const auto identity = inspectRepositoryRoot(repo_root_, state_root_);
    if (orphans.empty()) {
      add("metadata.consistency", DoctorSeverity::Ok, "All state metadata records match existing hosted repositories.");
    } else if (identity.confirmed) {
      add("metadata.consistency", DoctorSeverity::Error,
          "The repositories of " + std::to_string(orphans.size()) + " project(s) are gone, although nobody removed them with "
              "remove-project: " + joined(orphans) + ".",
          "Bring each back with `ckgit-admin restore-project PROJECT --from BACKUP" + configArgument() + "`, or, if it was "
          "deleted on purpose, confirm that with `ckgit-admin remove-project PROJECT" + configArgument() + "`.");
    } else {
      add("metadata.consistency", DoctorSeverity::Error,
          "The repositories of " + std::to_string(orphans.size()) + " known project(s) are missing (" + joined(orphans) +
              "), and " + identity.doubt + ".",
          "Nothing was deleted. Check that the disk with the repositories is mounted. If this is the right directory, although "
          "the projects are missing from it, run `ckgit-admin adopt-repo-root" + configArgument() + "`.");
    }
  }

  void checkMetadataDamage() {
    const auto damage = inspectStateMetadata(state_root_);
    if (!damage.event_logs.empty()) {
      std::vector<std::string> logs;
      for (const auto& [name, lines] : damage.event_logs) {
        logs.push_back(name + " (" + std::to_string(lines) + " line(s))");
      }
      add("metadata.events", DoctorSeverity::Warn, "The server event log has damaged lines: " + joined(logs),
          "Restart ck-git-hostingd, which repairs them and keeps every complete event.");
    } else {
      add("metadata.events", DoctorSeverity::Ok,
          "The server event log is intact" +
              (damage.repaired_event_lines == 0
                   ? std::string(".")
                   : "; " + std::to_string(damage.repaired_event_lines) + " damaged line(s) were repaired earlier, see " +
                         (state_root_ / "runtime" / "event-log-repairs.log").string() + "."));
    }
    if (!damage.checkout_records.empty()) {
      add("metadata.checkouts", DoctorSeverity::Warn,
          "Checkout reports that cannot be read (PROJECT/CLIENT): " + joined(damage.checkout_records),
          "Run `ckgit checkout register` in that checkout on the named client, which replaces the report.");
    }
  }

  void checkIntegrity() {
    if (!repositories_ok_) return;
    const auto results = loadIntegrityResults(state_root_);
    std::vector<std::string> unchecked;
    std::size_t waiting = 0;
    std::uint64_t oldest = now_;
    bool damaged = false;
    for (const auto& project : projects_) {
      const auto found = results.find(project);
      // A repository that was never checked has waited since it was made or an
      // update of the server last changed its settings.
      const bool never = found == results.end();
      const auto since = never ? modifiedAt(repo_root_ / (project + ".git") / "config") : found->second.checked_at;
      if (since + kIntegrityMaximumAge < now_) unchecked.push_back(project);
      else if (never) ++waiting;
      else oldest = std::min(oldest, since);
      if (found == results.end() || found->second.intact) continue;
      damaged = true;
      add("integrity", DoctorSeverity::Error,
          "Git found damage in " + project + " (" + age(now_, found->second.checked_at) + "): " + found->second.detail,
          "Restore the project from a backup, or push it again from a complete clone. Then run "
          "`ckgit-admin check-repositories " + project + configArgument() + "`.",
          project);
    }
    if (damaged) return;
    // Only a running server has a schedule that could have been missed.
    if (config_.has_value() && !unchecked.empty()) {
      add("integrity", DoctorSeverity::Warn,
          "Not checked for damage in the last " + std::to_string(kIntegrityMaximumAge / kDay) + " days: " + joined(unchecked),
          "Enable the check with `sudo systemctl enable --now ck-git-hosting-check.timer`, or run `ckgit-admin "
          "check-repositories" + configArgument() + "` as the service user.");
    } else if (!projects_.empty() && unchecked.empty()) {
      const auto checked = projects_.size() - waiting;
      add("integrity", DoctorSeverity::Ok,
          (checked == 0 ? std::string("No repository was checked for damage yet.")
                        : "Git found no damage; the oldest check was " + age(now_, oldest) + ".") +
              (checked != 0 && waiting != 0 ? " Not checked yet: " + std::to_string(waiting) + "." : ""));
    }
  }

  // The findings of checkCiHealth, which `ckgit ci`, the dashboard and the
  // messages use too, so that all of them say the same. One for each kind and
  // project: ten waiting runs of a project have one cause and need one action.
  void checkCiWork() {
    std::map<CiProblemKind, std::map<std::string, std::vector<std::string>>> found;
    for (const auto& problem : checkCiHealth(state_root_)) {
      // A run that waits for its turn is no finding.
      if (problem.kind == CiProblemKind::kWaiting &&
          (problem.since_epoch_seconds == 0 || problem.since_epoch_seconds + kCiLongWait > now_)) {
        continue;
      }
      std::string where;
      if (!problem.run_id.empty()) where = "run " + problem.run_id + (problem.job.empty() ? "" : " (job " + problem.job + ")") + ": ";
      found[problem.kind][problem.project].push_back(where + problem.text);
    }
    const auto report = [&](CiProblemKind kind, const std::string& id, const std::string& what, const std::string& remediation) {
      for (const auto& [project, problems] : found[kind]) {
        auto action = remediation;
        if (const auto at = action.find("PROJECT"); at != std::string::npos && !project.empty()) {
          action.replace(at, std::string_view("PROJECT").size(), project);
        }
        add(id, DoctorSeverity::Warn, what + (project.empty() ? "" : " in " + project) + ": " + joined(problems) + ".",
            action, project);
      }
    };
    const bool good = found.empty();
    const std::string cancel = "`ckgit-admin ci cancel PROJECT RUN" + configArgument() + "`";
    report(CiProblemKind::kUnpublished, "ci.publication", "Results of finished CI runs are not published",
           "The server tries again by itself. Remove the cause it names, for instance a full disk, or give up with " + cancel + ".");
    report(CiProblemKind::kSilent, "ci.leases", "CI jobs are stuck",
           "Ensure ck-ci-runnerd is running, which gives such a job to another runner.");
    report(CiProblemKind::kWaiting, "ci.waiting", "CI runs have waited for more than an hour",
           "Remove the reason, or cancel the run with " + cancel + ".");
    report(CiProblemKind::kRunnerAway, "ci.runner_offline", "Jobs wait for a CI runner that is away",
           "Start the runner, enable it with `ckgit-admin runner enable`, or cancel the runs.");
    report(CiProblemKind::kSetAside, "ci.records", "CI records are damaged",
           "Look at the *.rejected files below " + (state_root_ / "ci").string() + " and delete them. When it happens again, "
           "look at the disk and at the supply voltage.");
    if (good) add("ci.work", DoctorSeverity::Ok, "No CI run is stuck, unpublished or waiting for long.");
  }

  void checkCiRunners() {
    const auto runners = loadCiRunnerRecords(state_root_);
    std::size_t enabled = 0;
    std::vector<std::string> old;
    for (const auto& runner : runners) {
      if (!runner.enabled) continue;
      ++enabled;
      if (olderVersion(runner.version, buildVersion())) old.push_back(runner.name + " (" + runner.version + ")");
    }
    add("ci.runners", DoctorSeverity::Ok,
        std::to_string(runners.size()) + " registered remote runner(s) (" + std::to_string(enabled) + " enabled).");
    if (!old.empty()) {
      add("ci.runner_versions", DoctorSeverity::Warn,
          "CI runners older than this server (" + buildVersion() + "): " + joined(old), "Update ckgit on these machines.");
    }
  }

  void checkMirrors() {
    const auto mirrors = listMirrors(state_root_);
    const auto troubles = findMirrorTroubles(state_root_, now_);
    for (const auto& trouble : troubles) {
      add("mirror." + trouble.project, DoctorSeverity::Warn, "The mirror of " + trouble.project + " needs attention: " + trouble.text,
          trouble.action);
      report_.checks.back().project = trouble.project;
    }
    const bool started = std::any_of(mirrors.begin(), mirrors.end(), [this](const auto& project) {
      const auto mirror = loadMirrorOverview(state_root_, project);
      return mirror && mirror->health != MirrorHealth::kNotStarted;
    });
    if (started && !readOutboxStatus(state_root_, kMirrorQueue).served) {
      add("mirror", DoctorSeverity::Warn, "ck-outboxd is not running, so no mirror gets what is pushed here.",
          "Look at `systemctl status ck-outbox` and start it with `sudo systemctl restart ck-outbox`.");
    } else if (troubles.empty() && !mirrors.empty()) {
      add("mirror", DoctorSeverity::Ok, std::to_string(mirrors.size()) + " mirrored project(s), none needs attention.");
    }
  }

  void checkDaemon() {
    if (!control_socket_.has_value() || control_socket_->empty()) return;
    std::string response;
    try {
      if (!forwardControlRpc(*control_socket_, "doctor", "versions", {}, &response, std::chrono::seconds(5))) {
        throw std::runtime_error(response);
      }
    } catch (const std::exception& error) {
      add("daemon", DoctorSeverity::Error,
          "ck-git-hostingd does not answer on " + control_socket_->string() + ": " + error.what(),
          "Look at `systemctl status ck-git-hosting` and `journalctl -u ck-git-hosting`. Pushes and clones over SSH still "
          "work; the dashboard and `ckgit` do not.");
      return;
    }
    std::istringstream lines(response);
    std::string name, version;
    for (std::string line; std::getline(lines, line);) {
      std::istringstream fields(line);
      if (fields >> name >> version && name == "ck-git-hostingd") break;
      version.clear();
    }
    if (!version.empty() && version != buildVersion()) {
      add("daemon", DoctorSeverity::Warn,
          "ck-git-hostingd still runs version " + version + "; " + buildVersion() + " is installed.",
          "Restart it with `sudo systemctl restart ck-git-hosting`.");
    } else {
      add("daemon", DoctorSeverity::Ok, "ck-git-hostingd answers.");
    }
  }

  void checkServices() {
    struct Service { const char* name; const char* unit; const char* id; bool expected; const char* effect; };
    const auto components = readRuntimeComponents(state_root_);
    for (const Service& service :
         {Service{"ck-ci-runnerd", "ck-ci-runner", "runner", config_->ci_build_root.has_value(), "CI jobs are not run."},
          Service{"ck-pagesd", "ck-pages", "pages", config_->pages_root.has_value() && config_->pages_http_port.has_value(),
                  "Published sites are not served."}}) {
      if (!service.expected) continue;
      const auto found = std::find_if(components.begin(), components.end(),
                                      [&](const RuntimeComponent& component) { return component.name == service.name; });
      const std::string unit = service.unit;
      if (found == components.end() || !found->running) {
        add(service.id, DoctorSeverity::Error, std::string(service.name) + " is not running. " + service.effect,
            "Look at `systemctl status " + unit + "`. Remove its settings from server.ini if this server does not need it.");
      } else if (found->version != buildVersion()) {
        add(service.id, DoctorSeverity::Warn,
            std::string(service.name) + " still runs version " + found->version + "; " + buildVersion() + " is installed.",
            "Restart it with `sudo systemctl restart " + unit + "`.");
      } else {
        add(service.id, DoctorSeverity::Ok, std::string(service.name) + " is running.");
      }
    }
  }

  void checkMessages() {
    for (auto& check : notifyDoctorChecks(state_root_, now_)) report_.checks.push_back(std::move(check));
  }

  void checkBackup() {
    const auto& settings = config_->backup;
    const std::string guide = "See docs/operations/03-backup-and-recovery.md.";
    if (!settings.root.has_value()) {
      add("backup", DoctorSeverity::Warn, "No backup is configured. A failed disk loses every project hosted here.",
          "Set backup_root in server.ini and enable ck-git-hosting-backup.timer. " + guide);
      return;
    }
    const auto status = loadBackupStatus(state_root_);
    const bool active = status.running_since != 0 && status.running_pid > 0 &&
                        (kill(static_cast<pid_t>(status.running_pid), 0) == 0 || errno == EPERM);
    const std::uint64_t maximum_age = std::uint64_t{settings.max_age_hours} * 3600;
    const auto& backup = status.backup;
    const std::string last = backup.success_at == 0 ? "No backup has succeeded yet"
                                                    : "The last good backup is from " + age(now_, backup.success_at);
    if (backup.failing() && !active) {
      add("backup", DoctorSeverity::Error,
          "The backup failed " + age(now_, backup.failure_at) + ": " + backup.failure + ". " + last + ".",
          "Remove the cause and run `ckgit-admin backup" + configArgument() + "` as the service user.");
    } else if (status.running_since != 0 && !active) {
      add("backup", DoctorSeverity::Error,
          "The backup that began " + age(now_, status.running_since) + " was interrupted. " + last + ".",
          "Run `ckgit-admin backup" + configArgument() + "` as the service user, or wait for the timer.");
    } else if (active && status.running_since + kBackupMaximumDuration < now_) {
      add("backup", DoctorSeverity::Warn, "A backup has been running since " + age(now_, status.running_since) + ". " + last + ".",
          "Look at `journalctl -u ck-git-hosting-backup` and at the speed of the backup disk.");
    } else if (backup.success_at == 0 && active) {
      add("backup", DoctorSeverity::Ok, "The first backup is running.");
    } else if (backup.success_at == 0) {
      add("backup", DoctorSeverity::Warn, "A backup is configured but none was made yet.",
          "Run `ckgit-admin backup" + configArgument() +
              "` as the service user, then enable ck-git-hosting-backup.timer. " + guide);
    } else if (backup.success_at + maximum_age < now_) {
      add("backup", DoctorSeverity::Error, last + ", which is older than " + std::to_string(settings.max_age_hours) + " hours.",
          "Check `systemctl list-timers ck-git-hosting-backup.timer` and `journalctl -u ck-git-hosting-backup`.");
    } else {
      add("backup", DoctorSeverity::Ok,
          last + ": " + formatBytes(backup.success_bytes) + ", " + formatBytes(backup.success_new_bytes) + " of it new" +
              (status.note.empty() ? "." : ". " + status.note));
    }
    if (backup.success_at == 0) return;

    const std::string trust = "If the clock is right now, run `ckgit-admin backup --trust-clock" + configArgument() +
                              "` once as the service user. Otherwise set the clock, for instance with `sudo timedatectl set-ntp true`.";
    if (!status.clock_doubt.empty()) {
      add("backup.clock", DoctorSeverity::Warn,
          "No backup is removed for its age at the moment: " + status.clock_doubt + ". Backups go on, and need more and more space.", trust);
    } else if (backup.success_at > now_ + kClockTolerance) {
      add("backup.clock", DoctorSeverity::Warn,
          "The last backup, " + backup.success_set + ", was made later than the clock says it is now, so its age is not known.", trust);
    }

    const std::uint64_t verify_within = (std::uint64_t{settings.verify_days} * 2 + 1) * kDay;
    if (status.verified_at + verify_within < now_) {
      add("backup.verified", DoctorSeverity::Warn,
          status.verified_at == 0 ? "No backup was ever read back completely."
                                  : "The last complete check of a backup is from " + age(now_, status.verified_at) + ".",
          "Run `ckgit-admin backup --verify" + configArgument() + "` as the service user.");
    } else {
      add("backup.verified", DoctorSeverity::Ok,
          "A backup was read back completely " + age(now_, status.verified_at) + " (" + status.verified_set + ").");
    }

    if (settings.copy_to.has_value()) {
      if (status.copy.failing()) {
        add("backup.copy", DoctorSeverity::Error,
            "The second copy to " + *settings.copy_to + " failed " + age(now_, status.copy.failure_at) + ": " +
                status.copy.failure + ".",
            "Check that the destination is reachable and has space, then run `ckgit-admin backup" + configArgument() + "`.");
      } else if (status.copy.success_at + maximum_age < now_) {
        add("backup.copy", DoctorSeverity::Error,
            status.copy.success_at == 0
                ? "There is no second copy at " + *settings.copy_to + " yet."
                : "The second copy at " + *settings.copy_to + " is from " + age(now_, status.copy.success_at) + ".",
            "Run `ckgit-admin backup" + configArgument() + "` as the service user.");
      } else {
        add("backup.copy", DoctorSeverity::Ok,
            "The second copy at " + *settings.copy_to + " is from " + age(now_, status.copy.success_at) + ".");
      }
    }

    struct stat hosted {}, stored {};
    if (lstat(settings.root->c_str(), &stored) != 0) {
      add("backup.disk", DoctorSeverity::Error,
          "backup_root cannot be inspected: " + settings.root->string() + ": " + std::strerror(errno),
          "Check that the backup disk is connected and mounted.");
      return;
    }
    checkDiskSpace("disk.backup_root", *settings.root, "backup_root",
                   "Lower backup_keep_daily or backup_keep_weekly, or use a larger disk.");
    if (stat(repo_root_.c_str(), &hosted) == 0 && hosted.st_dev == stored.st_dev && status.copy.success_at == 0) {
      add("backup.disk", DoctorSeverity::Warn,
          "The backup is on the same disk as the repositories, so it does not survive a failure of that disk.",
          "Put backup_root on another disk or set backup_copy_to. " + guide);
    }
  }

  // A Raspberry Pi with a weak supply or cable corrupts what it writes. Its
  // firmware tells through these files; other hardware has none of them.
  void checkPower() {
    bool known = false, now = false, since_start = false, throttled = false;
    std::error_code error;
    for (fs::directory_iterator entry(options_.sysfs_root / "class" / "hwmon", error), end; !error && entry != end;
         entry.increment(error)) {
      if (firstLine(entry->path() / "name") != "rpi_volt") continue;
      const auto alarm = firstLine(entry->path() / "in0_lcrit_alarm");
      known = known || !alarm.empty();
      now = now || alarm == "1";
    }
    for (fs::directory_iterator entry(options_.sysfs_root / "devices" / "platform" / "soc", error), end;
         !error && entry != end; entry.increment(error)) {
      if (!entry->path().filename().string().ends_with(":firmware")) continue;
      const auto text = firstLine(entry->path() / "get_throttled");
      std::string_view digits = text;
      if (digits.starts_with("0x")) digits.remove_prefix(2);
      std::uint32_t flags = 0;
      const auto [last, parsed] = std::from_chars(digits.data(), digits.data() + digits.size(), flags, 16);
      if (digits.empty() || parsed != std::errc{} || last != digits.data() + digits.size()) continue;
      known = true;
      now = now || (flags & 0x1U) != 0;
      since_start = since_start || (flags & 0x10000U) != 0;
      throttled = throttled || (flags & 0x4U) != 0;
    }
    if (!known) return;
    const std::string supply = "Use the official power supply and a short cable, and give disks their own power. Data written "
                               "while the voltage is low can be damaged, so check the backup.";
    if (now) {
      add("power", DoctorSeverity::Error, "The supply voltage of this computer is too low right now.", supply);
    } else if (since_start) {
      add("power", DoctorSeverity::Warn, "The supply voltage of this computer was too low at least once since it started.",
          supply);
    } else if (throttled) {
      add("power", DoctorSeverity::Warn, "This computer slows itself down, because it is too hot.",
          "Improve its cooling.");
    } else {
      add("power", DoctorSeverity::Ok, "The supply voltage has been sufficient since this computer started.");
    }
  }

  void checkClock() {
    const auto synchronised =
        options_.clock_synchronised.has_value() ? options_.clock_synchronised : systemClockSynchronised();
    if (!synchronised.has_value()) return;
    if (*synchronised) {
      add("clock", DoctorSeverity::Ok, "The clock is synchronised.");
    } else {
      add("clock", DoctorSeverity::Warn,
          "The clock is not synchronised. Times of pushes, CI runs and backups can be wrong.",
          "Check `timedatectl` and the network, and enable time synchronisation with `sudo timedatectl set-ntp true`.");
    }
  }

  const ServerDoctorOptions& options_;
  const std::uint64_t now_;
  ServerDoctorReport report_;
  std::optional<ServerConfig> config_;
  fs::path repo_root_;
  fs::path state_root_;
  std::optional<fs::path> pages_root_;
  std::optional<fs::path> hook_directory_;
  std::optional<fs::path> control_socket_;
  bool repositories_ok_{false};
  bool state_ok_{false};
  std::set<std::string> projects_;
};

}  // namespace

bool ServerDoctorReport::hasWarnings() const {
  return std::any_of(checks.begin(), checks.end(),
                     [](const ServerDoctorCheck& c) { return c.severity == DoctorSeverity::Warn; });
}

bool ServerDoctorReport::hasErrors() const {
  return std::any_of(checks.begin(), checks.end(),
                     [](const ServerDoctorCheck& c) { return c.severity == DoctorSeverity::Error; });
}

ServerDoctorReport runServerDoctor(const ServerDoctorOptions& options) { return Doctor(options).run(); }

std::string renderServerDoctorText(const ServerDoctorReport& report) {
  std::ostringstream out;
  for (const auto& check : report.checks) {
    const char* tag = check.severity == DoctorSeverity::Ok ? "[OK]   "
                    : check.severity == DoctorSeverity::Warn ? "[WARN] " : "[ERR]  ";
    out << tag << check.id << ": " << check.message << "\n";
    if (!check.remediation.empty()) {
      out << "       remediation: " << check.remediation << "\n";
    }
  }
  return out.str();
}

std::string renderServerDoctorJson(const ServerDoctorReport& report) {
  std::ostringstream out;
  out << "{\"schema_version\":1,\"status\":\""
      << (report.hasErrors() ? "error" : report.hasWarnings() ? "warn" : "ok")
      << "\",\"checked_epoch_seconds\":" << report.checked_epoch_seconds
      << ",\"healthy\":" << (report.healthy() ? "true" : "false")
      << ",\"has_warnings\":" << (report.hasWarnings() ? "true" : "false")
      << ",\"has_errors\":" << (report.hasErrors() ? "true" : "false")
      << ",\"checks\":[";
  for (std::size_t i = 0; i < report.checks.size(); ++i) {
    const auto& c = report.checks[i];
    if (i > 0) out << ",";
    out << "{\"id\":\"" << escapeJson(c.id)
        << "\",\"severity\":\"" << severityName(c.severity)
        << "\",\"message\":\"" << escapeJson(c.message) << "\"";
    if (!c.project.empty()) out << ",\"project\":\"" << escapeJson(c.project) << "\"";
    if (!c.remediation.empty()) {
      out << ",\"remediation\":\"" << escapeJson(c.remediation) << "\"";
    }
    out << "}";
  }
  out << "]}\n";
  return out.str();
}

namespace {

constexpr std::string_view kBase64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(std::string_view bytes) {
  std::string text;
  std::uint32_t buffer = 0;
  unsigned bits = 0;
  for (const char character : bytes) {
    buffer = (buffer << 8) | static_cast<unsigned char>(character);
    for (bits += 8; bits >= 6; bits -= 6) text += kBase64[(buffer >> (bits - 6)) & 63];
  }
  if (bits != 0) text += kBase64[(buffer << (6 - bits)) & 63];
  return text;
}

std::optional<std::string> base64Decode(std::string_view text) {
  while (text.ends_with('=')) text.remove_suffix(1);
  std::string bytes;
  std::uint32_t buffer = 0;
  unsigned bits = 0;
  for (const char character : text) {
    const auto digit = kBase64.find(character);
    if (digit == std::string_view::npos) return std::nullopt;
    buffer = (buffer << 6) | static_cast<std::uint32_t>(digit);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      bytes += static_cast<char>((buffer >> bits) & 0xff);
    }
  }
  return bytes;
}

// The form `ssh-keygen -lf` prints and OpenSSH logs, so that a key can be
// compared: SHA-256 of the key itself, in base64 without padding.
std::string keyFingerprint(std::string_view key_data) {
  const auto key = base64Decode(key_data);
  if (!key.has_value()) return "invalid";
  const auto digest = hexDecode(sha256Hex(*key), 32);
  return "SHA256:" + base64Encode(digest.value());
}

std::string extractOptionArg(std::string_view cmd, std::string_view flag) {
  const auto pos = cmd.find(flag);
  if (pos == std::string_view::npos) return {};
  std::size_t start = pos + flag.size();
  while (start < cmd.size() && cmd[start] == ' ') ++start;
  if (start >= cmd.size()) return {};
  if (cmd[start] == '\'' || cmd[start] == '"') {
    const char quote = cmd[start++];
    const auto end = cmd.find(quote, start);
    return end == std::string_view::npos ? std::string{} : std::string(cmd.substr(start, end - start));
  }
  const auto end = cmd.find(' ', start);
  return std::string(cmd.substr(start, end == std::string_view::npos ? cmd.size() - start : end - start));
}

}  // namespace

std::vector<AuthorizedKeyEntry> inspectAuthorizedKeysFile(
    const fs::path& path,
    const std::optional<fs::path>& expected_repo_root,
    const std::optional<fs::path>& expected_state_root,
    const std::optional<fs::path>& expected_control_socket) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("cannot open authorized_keys file: " + path.string());
  }
  struct Guard { int fd; ~Guard() { if (fd >= 0) ::close(fd); } } guard{fd};
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    throw std::runtime_error("authorized_keys must be a regular non-symlink file: " + path.string());
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read authorized_keys file: " + path.string());
  std::ostringstream content;
  content << in.rdbuf();
  return inspectAuthorizedKeys(content.str(), expected_repo_root, expected_state_root, expected_control_socket);
}

std::vector<AuthorizedKeyEntry> inspectAuthorizedKeys(
    const std::string& content,
    const std::optional<fs::path>& expected_repo_root,
    const std::optional<fs::path>& expected_state_root,
    const std::optional<fs::path>& expected_control_socket) {
  std::istringstream in(content);
  std::vector<AuthorizedKeyEntry> entries;
  std::size_t line_no = 0;
  for (std::string line; std::getline(in, line);) {
    ++line_no;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    std::string_view sv(line);
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    if (sv.empty() || sv.front() == '#') continue;

    AuthorizedKeyEntry entry;
    entry.line_number = line_no;

    // Parse optional leading OpenSSH options before ssh-ed25519 / ssh-rsa / ecdsa-* / sk-*
    std::string_view options_part;
    std::string_view key_part = sv;
    std::size_t key_pos = std::string_view::npos;
    bool in_quotes = false;
    for (std::size_t i = 0; i < sv.size(); ++i) {
      if (sv[i] == '"' && (i == 0 || sv[i - 1] != '\\')) {
        in_quotes = !in_quotes;
      } else if (!in_quotes && (i == 0 || sv[i - 1] == ' ' || sv[i - 1] == '\t')) {
        const auto rest = sv.substr(i);
        if (rest.starts_with("ssh-") || rest.starts_with("ecdsa-sha2-") || rest.starts_with("sk-")) {
          key_pos = i;
          break;
        }
      }
    }
    if (key_pos != std::string_view::npos && key_pos > 0) {
      options_part = sv.substr(0, key_pos);
      key_part = sv.substr(key_pos);
    }

    // Parse key_type, key_blob, comment
    std::istringstream ks{std::string(key_part)};
    std::string key_blob, comment;
    ks >> entry.key_type >> key_blob;
    std::getline(ks >> std::ws, comment);
    entry.key_data = key_blob;
    if (!key_blob.empty()) {
      entry.key_fingerprint = keyFingerprint(key_blob);
    }

    const auto cmd_pos = options_part.find("command=\"");
    if (cmd_pos == std::string_view::npos) {
      entry.role = "unrestricted";
      entry.client_id = comment;
      entry.warnings.push_back("Key has no forced command=\"...\" restriction.");
    } else {
      std::string cmd;
      std::size_t cmd_end = options_part.size();
      for (std::size_t i = cmd_pos + 9; i < options_part.size(); ++i) {
        if (options_part[i] == '\\' && i + 1 < options_part.size()) {
          cmd.push_back(options_part[++i]);
        } else if (options_part[i] == '"') {
          cmd_end = i + 1;
          break;
        } else {
          cmd.push_back(options_part[i]);
        }
      }
      // First token is the shell path (strip optional single quotes).
      std::istringstream cs(cmd);
      cs >> entry.shell_path;
      if (entry.shell_path.size() >= 2 &&
          ((entry.shell_path.front() == '\'' && entry.shell_path.back() == '\'') ||
           (entry.shell_path.front() == '"' && entry.shell_path.back() == '"'))) {
        entry.shell_path = entry.shell_path.substr(1, entry.shell_path.size() - 2);
      }
      entry.client_id = extractOptionArg(cmd, "--client-id");
      if (entry.client_id.empty()) entry.client_id = comment;
      entry.repo_root = extractOptionArg(cmd, "--repo-root");
      entry.state_root = extractOptionArg(cmd, "--state-root");
      entry.control_socket = extractOptionArg(cmd, "--control-socket");
      const bool is_runner = cmd.find("--runner") != std::string::npos;
      entry.role = is_runner ? "runner" : "device";

      // Check OpenSSH options outside command="..." so substrings in the forced
      // command itself never mask missing `restrict` / `no-port-forwarding`.
      const std::string non_cmd_options =
          std::string(options_part.substr(0, cmd_pos)) +
          (cmd_end < options_part.size() ? std::string(options_part.substr(cmd_end)) : std::string{});
      if (non_cmd_options.find("restrict") == std::string::npos &&
          non_cmd_options.find("no-port-forwarding") == std::string::npos) {
        entry.warnings.push_back("Missing `restrict` or `no-port-forwarding` OpenSSH key options.");
      }
      std::error_code sh_ec;
      if (!entry.shell_path.empty() && !fs::exists(entry.shell_path, sh_ec)) {
        entry.warnings.push_back("Forced command binary does not exist: " + entry.shell_path);
      }
      if (!is_runner) {
        if (expected_repo_root.has_value() && !expected_repo_root->empty() &&
            !entry.repo_root.empty() && entry.repo_root != expected_repo_root->string()) {
          entry.warnings.push_back("repo_root mismatch (" + entry.repo_root + " vs " + expected_repo_root->string() + ")");
        }
        if (expected_state_root.has_value() && !expected_state_root->empty() &&
            !entry.state_root.empty() && entry.state_root != expected_state_root->string()) {
          entry.warnings.push_back("state_root mismatch (" + entry.state_root + " vs " + expected_state_root->string() + ")");
        }
        if (expected_control_socket.has_value() && !expected_control_socket->empty() &&
            !entry.control_socket.empty() && entry.control_socket != expected_control_socket->string()) {
          entry.warnings.push_back("control_socket mismatch (" + entry.control_socket + " vs " + expected_control_socket->string() + ")");
        }
      }
    }
    // sshd obeys the first line of a key and never reaches a second one, and a
    // client ID shared by two keys makes their events indistinguishable.
    for (const auto& earlier : entries) {
      if (!entry.key_data.empty() && earlier.key_data == entry.key_data) {
        entry.warnings.push_back("Same key as line " + std::to_string(earlier.line_number) +
                                 "; sshd uses only the first line of a key.");
      }
      if (entry.role != "unrestricted" && earlier.role != "unrestricted" && !entry.client_id.empty() &&
          earlier.client_id == entry.client_id) {
        entry.warnings.push_back("Client ID '" + entry.client_id + "' is also used on line " +
                                 std::to_string(earlier.line_number) + ".");
      }
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

std::string renderAuthorizedKeysText(const std::vector<AuthorizedKeyEntry>& entries, bool audit_mode) {
  if (entries.empty()) return "No SSH keys found.\n";
  std::ostringstream out;
  for (const auto& e : entries) {
    out << "line " << e.line_number << ": " << (e.client_id.empty() ? "<unnamed>" : e.client_id)
        << " [" << e.role << "] " << e.key_type << " " << e.key_fingerprint << "\n";
    if (audit_mode) {
      for (const auto& w : e.warnings) {
        out << "  WARN: " << w << "\n";
      }
    }
  }
  return out.str();
}

std::string renderAuthorizedKeysJson(const std::vector<AuthorizedKeyEntry>& entries, bool audit_mode) {
  std::ostringstream out;
  out << "{\"keys\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const auto& e = entries[i];
    if (i > 0) out << ",";
    out << "{\"line\":" << e.line_number
        << ",\"client_id\":\"" << escapeJson(e.client_id)
        << "\",\"role\":\"" << escapeJson(e.role)
        << "\",\"key_type\":\"" << escapeJson(e.key_type)
        << "\",\"fingerprint\":\"" << escapeJson(e.key_fingerprint) << "\"";
    if (audit_mode) {
      out << ",\"warnings\":[";
      for (std::size_t w = 0; w < e.warnings.size(); ++w) {
        if (w > 0) out << ",";
        out << "\"" << escapeJson(e.warnings[w]) << "\"";
      }
      out << "]";
    }
    out << "}";
  }
  out << "]}\n";
  return out.str();
}

}  // namespace ckgit
