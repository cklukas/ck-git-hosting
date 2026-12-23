// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/backup_schedule.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "ckgit/backup_copy.hpp"
#include "ckgit/backup_status.hpp"
#include "ckgit/durable_file.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/system_clock.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {
namespace fs = std::filesystem;

constexpr std::uint64_t kDay = 24 * 60 * 60;
// Two backups that follow each other are not further apart than this; a clock
// that says so was set in between.
constexpr std::uint64_t kLongestGap = 31 * kDay;
constexpr std::string_view kClockRemedy = "If the clock is right, run the backup once with --trust-clock";
constexpr std::string_view kRootMarker = ".ckgit-backup-root";
// Left free on the backup disk, which may be the one the server works on.
constexpr std::uint64_t kReserveBytes = std::uint64_t{1} << 30;

std::uint64_t systemNow() {
  return static_cast<std::uint64_t>(std::max<std::int64_t>(
      0, std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
}

// Only one run at a time; the lock ends with the process, however it ends.
class RunLock {
 public:
  explicit RunLock(const fs::path& state_root) {
    const auto path = state_root / "runtime" / "backup.lock";
    descriptor_ = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor_ < 0) throw std::runtime_error("could not open " + path.string() + ": " + std::strerror(errno));
    if (flock(descriptor_, LOCK_EX | LOCK_NB) != 0) {
      const int reason = errno;
      close(descriptor_);
      throw std::runtime_error(reason == EWOULDBLOCK ? "another backup is running"
                                                     : "could not lock " + path.string() + ": " + std::strerror(reason));
    }
  }
  ~RunLock() { close(descriptor_); }
  RunLock(const RunLock&) = delete;
  RunLock& operator=(const RunLock&) = delete;

 private:
  int descriptor_;
};

// ISO 8601 weeks begin on Monday and are counted here from the first one of
// 1970, whose Monday was three days before the first of January.
std::uint64_t weekOf(std::uint64_t epoch_seconds) { return (epoch_seconds / kDay + 3) / 7; }

std::uint64_t treeBytes(const fs::path& root) {
  std::uint64_t bytes = 0;
  std::error_code error;
  for (fs::recursive_directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error)) {
    struct stat status {};
    if (lstat(entry->path().c_str(), &status) == 0 && S_ISREG(status.st_mode)) bytes += static_cast<std::uint64_t>(status.st_size);
  }
  return bytes;
}

class ScheduledRun {
 public:
  explicit ScheduledRun(const BackupSchedule& schedule)
      : schedule_(schedule), state_root_(schedule.paths.state_root), lock_(prepared(state_root_)),
        status_(loadBackupStatus(state_root_)) {
    if (!schedule_.settings.root.has_value()) throw std::runtime_error("backup_root is not set in the server configuration");
    root_ = *schedule_.settings.root;
    status_.running_since = now();
    status_.running_pid = static_cast<long>(getpid());
    save();
  }

  bool run() {
    const auto started = now();
    std::string set;
    try {
      open();
      set = make(started);
    } catch (const std::exception& error) {
      failed(status_.backup, "The backup failed: ", error.what());
    }
    if (!set.empty()) {
      rotate();
      copy(set);
    } else if (!status_.backup.success_set.empty() && status_.copy.success_set != status_.backup.success_set && opened_) {
      // Today's backup failed; yesterday's can still reach the other place.
      copy(status_.backup.success_set);
    }
    return finish();
  }

  bool verify() {
    try {
      open();
      const auto sets = listBackupSets(root_);
      if (sets.empty()) throw std::runtime_error("there is no backup in " + root_.string());
      log("reading back " + sets.back().name);
      static_cast<void>(verifyBackup(root_ / sets.back().name, BackupCheck::kFull, true));
      status_.verified_at = now();
      status_.verified_set = sets.back().name;
      copy_check_ = true;
      copy(sets.back().name);
    } catch (const std::exception& error) {
      failed(status_.backup, "The check of the newest backup failed: ", error.what());
    }
    return finish();
  }

 private:
  static const fs::path& prepared(const fs::path& state_root) {
    const auto runtime = state_root / "runtime";
    if (mkdir(runtime.c_str(), 0700) != 0 && errno != EEXIST) {
      throw std::runtime_error("could not create " + runtime.string() + ": " + std::strerror(errno));
    }
    return state_root;
  }

  static std::string firstLine(const std::string& text) { return text.substr(0, text.find('\n')); }

  std::uint64_t now() const { return schedule_.clock ? schedule_.clock() : systemNow(); }
  void log(const std::string& text) const { if (schedule_.log) schedule_.log(text); }

  void failed(BackupOutcome& outcome, const std::string& what, const std::string& reason) {
    ok_ = false;
    // Two events in one second: the failure is the later one.
    outcome.failure_at = std::max(now(), outcome.success_at + 1);
    outcome.failure = reason;
    log(what + reason);
  }

  void succeeded(BackupOutcome& outcome, std::uint64_t started) {
    outcome.success_at = now();
    outcome.success_seconds = outcome.success_at > started ? outcome.success_at - started : 0;
    // A failure is never the later one of the two, whatever the clock said
    // when it was recorded.
    outcome.failure_at = std::min(outcome.failure_at, outcome.success_at);
  }

  bool finish() {
    status_.running_since = 0;
    status_.running_pid = 0;
    save();
    return ok_;
  }

  // The disk of the server may be full, which is no reason to go without a
  // backup on another one.
  void save() {
    try {
      saveBackupStatus(state_root_, status_);
    } catch (const std::exception& error) {
      ok_ = false;
      log(std::string("The result of this backup could not be recorded: ") + error.what());
    }
  }

  // The directory is there, and it is the one it is taken for.
  void open() {
    if (!fs::is_directory(fs::symlink_status(root_))) {
      throw std::runtime_error("backup_root " + root_.string() + " is not a directory; create it, owned by this user, or connect its disk");
    }
    const auto marker = root_ / kRootMarker;
    std::string id;
    if (fs::exists(fs::symlink_status(marker))) {
      id = firstLine(readBoundedFile(marker, 256));
    } else {
      if (!status_.backup.root_id.empty() && !schedule_.new_directory) {
        throw std::runtime_error("backup_root " + root_.string() +
                                 " is not the directory of the earlier backups; if its disk is not connected, connect it; "
                                 "if this is a new one, run the backup once with --new-directory");
      }
      id = newIdentity();
      replaceFileDurably(root_, kRootMarker, id + "\n");
    }
    status_.backup.root_id = id;
    opened_ = true;
    if (const auto removed = removeAbandonedRecoveryStages(root_); removed != 0) {
      log("removed what " + std::to_string(removed) + " interrupted backup(s) left behind");
    }
    settleDates();
    // Before the backup too: a full disk must not keep rotation from ever
    // making room.
    rotate();
  }

  bool clockIsRight() const {
    return schedule_.trust_clock ||
           (schedule_.clock_synchronised ? schedule_.clock_synchronised() : systemClockSynchronised()).value_or(false);
  }

  // Backups made "in the future" would count as the newest for ever. They get
  // the dates they should have, or nothing is removed as long as it is open
  // which of the two times is wrong.
  void settleDates() {
    const auto dates = settleBackupDates(listBackupSets(root_), now(), clockIsRight());
    for (const auto& [from, to] : dates.renames) {
      fs::rename(root_ / from, root_ / to);
      log("the clock was wrong when " + from + " was made; it is now " + to);
      for (auto* name : {&status_.backup.success_set, &status_.copy.success_set, &status_.verified_set}) {
        if (*name == from) *name = to;
      }
    }
    if (!dates.renames.empty()) syncDirectory(root_);
    status_.clock_doubt = dates.doubt;
    if (!dates.doubt.empty()) log("no backup is removed for its age: " + dates.doubt + ". " + std::string(kClockRemedy));
  }

  // Removes what has expired, unless the clock contradicts the dates of the
  // backups: by a clock that is behind, all of them can seem to be of one day.
  void rotate() {
    if (!status_.clock_doubt.empty()) return;
    try {
      for (const auto& name : expiredBackupSets(listBackupSets(root_), schedule_.settings.keep_daily, schedule_.settings.keep_weekly)) {
        log("removing the expired backup " + name);
        removeBackupDirectory(root_ / name);
      }
    } catch (const std::exception& error) {
      failed(status_.backup, "Expired backups could not be removed: ", error.what());
    }
  }

  // The newest backup that can serve as the base of the next one.
  fs::path base() {
    const auto sets = listBackupSets(root_);
    for (auto set = sets.rbegin(); set != sets.rend(); ++set) {
      try {
        static_cast<void>(verifyBackup(root_ / set->name, BackupCheck::kInventory, true));
        return root_ / set->name;
      } catch (const std::exception& error) {
        note(set->name + " is not a usable backup: " + error.what());
      }
    }
    return {};
  }

  void note(const std::string& text) {
    log(text);
    if (!status_.note.empty()) status_.note += "; ";
    status_.note += text;
  }

  void requireSpace(const fs::path& previous) const {
    struct statvfs info {};
    if (statvfs(root_.c_str(), &info) != 0) throw std::runtime_error("cannot query the free space of " + root_.string());
    const auto available = static_cast<std::uint64_t>(info.f_bavail) * info.f_frsize;
    std::uint64_t needed = kReserveBytes;
    for (const auto& entry : fs::directory_iterator(schedule_.paths.repo_root)) {
      const auto name = entry.path().filename();
      if (name.extension() == ".git" && (previous.empty() || !fs::exists(previous / "repositories" / name))) needed += treeBytes(entry.path());
    }
    if (previous.empty()) {
      for (const auto& entry : fs::directory_iterator(state_root_)) needed += treeBytes(entry.path());
    }
    if (available < needed) {
      throw std::runtime_error("not enough space in " + root_.string() + ": " + formatBytes(needed) + " needed, " +
                               formatBytes(available) + " free");
    }
  }

  std::string make(std::uint64_t started) {
    status_.note.clear();
    const auto previous = base();
    requireSpace(previous);
    BackupOptions options;
    options.previous = previous;
    // Historical formatting quirks are no reason to go without a backup; the
    // hash of every object and the graph are checked all the same.
    options.allow_legacy_fsck = true;
    options.check = BackupCheck::kInventory;
    options.keep_going = true;
    options.server_files = schedule_.server_files;
    auto name = freeName(started);
    log("making " + name + (previous.empty() ? std::string(", a first one") : " on the base of " + previous.filename().string()));
    auto summary = backupHostedRepositories(schedule_.paths, root_ / name, options);

    if (status_.verified_at + std::uint64_t{schedule_.settings.verify_days} * kDay <= started ||
        status_.verified_at > started + kClockTolerance) {
      log("reading back " + name);
      copy_check_ = true;
      try {
        static_cast<void>(verifyBackup(root_ / name, BackupCheck::kFull, true));
      } catch (const std::exception& error) {
        // Files are shared between backups, and so is damage to one of them.
        // The next backup gets a fresh copy of what went bad.
        const auto damaged = damagedBackupFiles(root_ / name);
        if (damaged.empty()) throw std::runtime_error("the complete check of " + name + " failed: " + error.what());
        note(std::to_string(damaged.size()) + " file(s) had gone bad on the backup disk and were copied again, the first was " +
             damaged.front() + "; check the health of that disk");
        options.previous = root_ / name;
        options.distrusted.insert(damaged.begin(), damaged.end());
        const auto repaired = backupSetName(std::max(now(), *parseBackupSetName(name) + 1));
        summary = backupHostedRepositories(schedule_.paths, root_ / repaired, options);
        static_cast<void>(verifyBackup(root_ / repaired, BackupCheck::kFull, true));
        removeBackupDirectory(root_ / name);
        name = repaired;
      }
      status_.verified_at = now();
      status_.verified_set = name;
    }

    auto& outcome = status_.backup;
    succeeded(outcome, started);
    outcome.success_bytes = summary.bytes;
    outcome.success_new_bytes = summary.new_bytes;
    outcome.success_set = name;
    for (const auto& text : summary.notes) note(text);
    log(name + " is complete: " + std::to_string(summary.projects.size()) + " project(s), " + formatBytes(summary.bytes) + ", " +
        formatBytes(summary.new_bytes) + " of it new");
    status_.missing = summary.missing;
    if (!summary.failures.empty()) {
      // All of them in the log, their names in the record, which has a limit.
      constexpr std::size_t kNamed = 10;
      std::string names;
      std::size_t count = 0;
      for (const auto& [what, reason] : summary.failures) {
        if (summary.failures.size() > 1) log(what + ": " + reason);
        if (++count <= kNamed) names += (names.empty() ? "" : ", ") + what;
      }
      if (count > kNamed) names += " and " + std::to_string(count - kNamed) + " more";
      const auto& [first, reason] = *summary.failures.begin();
      failed(outcome, "Not everything could be saved: ",
             count == 1 ? first + ": " + reason : names + ". The first one: " + reason);
    }
    save();
    return name;
  }

  std::string freeName(std::uint64_t time) const {
    // Later than every existing one, whatever the clock says.
    const auto sets = listBackupSets(root_);
    if (sets.empty() || sets.back().made_at < time) return backupSetName(time);
    // A clock that is behind still tells how much time passed since it saw the
    // last backup being made, unless it was set back in between. Keeping that
    // distance keeps backups of different days apart.
    std::uint64_t passed = kDay;
    if (status_.backup.success_set == sets.back().name && status_.backup.success_at <= time + kClockTolerance &&
        time < status_.backup.success_at + kLongestGap) {
      passed = time > status_.backup.success_at ? time - status_.backup.success_at : 1;
    }
    return backupSetName(sets.back().made_at + passed);
  }

  void copy(const std::string& set) {
    const auto& settings = schedule_.settings;
    if (!settings.copy_to.has_value()) return;
    try {
      const auto started = now();
      const RecoveryScratch scratch(root_);
      BackupCopy request;
      request.root = root_;
      request.set = set;
      request.destination = *settings.copy_to;
      request.key = settings.copy_key;
      request.port = settings.copy_port;
      request.root_id = status_.copy.root_id;
      request.new_directory = schedule_.new_directory;
      request.verify = copy_check_;
      request.keep_daily = settings.keep_daily;
      request.keep_weekly = settings.keep_weekly;
      request.now = started;
      request.clock_is_right = clockIsRight();
      request.keep_all = !status_.clock_doubt.empty();
      request.scratch = scratch.path();
      request.log = schedule_.log;
      const auto result = copyBackup(request);
      auto& outcome = status_.copy;
      outcome.root_id = result.root_id;
      succeeded(outcome, started);
      outcome.success_bytes = result.bytes;
      outcome.success_new_bytes = result.new_bytes;
      outcome.success_set = set;
      if (!result.clock_doubt.empty() && status_.clock_doubt.empty()) {
        status_.clock_doubt = "in the second copy, " + result.clock_doubt;
        log("no copy is removed for its age: " + result.clock_doubt + ". " + std::string(kClockRemedy));
      }
      if (result.repaired != 0) {
        note(std::to_string(result.repaired) + " file(s) had gone bad in the second copy and were sent again; check the health of that disk");
      }
      log("the second copy of " + set + " is complete, " + formatBytes(result.new_bytes) + " sent");
    } catch (const std::exception& error) {
      failed(status_.copy, "The second copy failed: ", error.what());
    }
  }

  const BackupSchedule& schedule_;
  fs::path state_root_;
  RunLock lock_;
  BackupStatus status_;
  fs::path root_;
  bool opened_{false};
  bool copy_check_{false};
  bool ok_{true};
};

}  // namespace

std::string backupSetName(std::uint64_t epoch_seconds) {
  const auto time = static_cast<std::time_t>(epoch_seconds);
  std::tm parts{};
  char text[32];
  if (gmtime_r(&time, &parts) == nullptr || std::strftime(text, sizeof(text), "%Y%m%dT%H%M%SZ", &parts) != 16) {
    throw std::runtime_error("the time cannot be written as the name of a backup");
  }
  return text;
}

std::optional<std::uint64_t> parseBackupSetName(std::string_view name) {
  if (name.size() != 16 || name[8] != 'T' || name[15] != 'Z') return std::nullopt;
  const auto number = [&](std::size_t start, std::size_t length) {
    int value = 0;
    for (const char digit : name.substr(start, length)) {
      if (digit < '0' || digit > '9') return -1;
      value = value * 10 + (digit - '0');
    }
    return value;
  };
  std::tm parts{};
  parts.tm_year = number(0, 4) - 1900;
  parts.tm_mon = number(4, 2) - 1;
  parts.tm_mday = number(6, 2);
  parts.tm_hour = number(9, 2);
  parts.tm_min = number(11, 2);
  parts.tm_sec = number(13, 2);
  const auto time = timegm(&parts);
  // timegm() accepts the 31st of February; the way back tells.
  if (time < 0 || backupSetName(static_cast<std::uint64_t>(time)) != name) return std::nullopt;
  return static_cast<std::uint64_t>(time);
}

std::vector<BackupSet> listBackupSets(const fs::path& root) {
  std::vector<BackupSet> sets;
  for (const auto& entry : fs::directory_iterator(root)) {
    auto name = entry.path().filename().string();
    const auto time = parseBackupSetName(name);
    if (time.has_value() && fs::is_directory(entry.symlink_status())) sets.push_back({std::move(name), *time});
  }
  std::sort(sets.begin(), sets.end(), [](const BackupSet& left, const BackupSet& right) { return left.made_at < right.made_at; });
  return sets;
}

BackupDates settleBackupDates(const std::vector<BackupSet>& sets, std::uint64_t now, bool clock_is_right) {
  BackupDates result;
  const auto first = std::find_if(sets.begin(), sets.end(), [&](const BackupSet& set) { return set.made_at > now + kClockTolerance; });
  if (first == sets.end()) return result;
  const std::string contradiction = "the clock says " + backupSetName(now) + ", but the newest backup is " + sets.back().name;
  if (!clock_is_right) {
    result.doubt = contradiction;
    return result;
  }
  // By whole days, which keeps the time of day: the last of them was made
  // yesterday, or today when that leaves too few days for the others.
  for (const std::uint64_t ago : {1, 0}) {
    const auto shift = (sets.back().made_at / kDay - now / kDay + ago) * kDay;
    std::vector<std::pair<std::string, std::string>> renames;
    std::set<std::uint64_t> days_before, days_after;
    std::uint64_t previous = 0;
    if (first != sets.begin()) {
      previous = std::prev(first)->made_at;
      days_before.insert(previous / kDay);
      days_after.insert(previous / kDay);
    }
    for (auto set = first; set != sets.end(); ++set) {
      // After the one before it, and not later than now.
      const auto following = static_cast<std::uint64_t>(sets.end() - set);
      auto time = set->made_at > shift ? set->made_at - shift : 0;
      time = std::max(std::min(time, now > following ? now - following : 0), previous + 1);
      days_before.insert(set->made_at / kDay);
      days_after.insert(time / kDay);
      renames.emplace_back(set->name, backupSetName(time));
      previous = time;
    }
    // Rotation keeps one backup of a day, so two days must not become one.
    if (previous < now && days_after.size() == days_before.size()) {
      result.renames = std::move(renames);
      return result;
    }
  }
  result.doubt = contradiction + ", and the backups with such dates are of more days than there were since the one before them";
  return result;
}

std::vector<std::string> expiredBackupSets(const std::vector<BackupSet>& sets, unsigned daily, unsigned weekly) {
  std::set<std::uint64_t> days, weeks;
  std::vector<std::string> expired;
  for (auto set = sets.rbegin(); set != sets.rend(); ++set) {
    const auto day = set->made_at / kDay, week = weekOf(set->made_at);
    const bool newest = set == sets.rbegin();
    // The first one met of a day or a week is its newest.
    const bool of_day = !days.contains(day) && days.size() < daily;
    const bool of_week = !weeks.contains(week) && weeks.size() < weekly;
    if (of_day) days.insert(day);
    if (of_week) weeks.insert(week);
    if (!newest && !of_day && !of_week) expired.push_back(set->name);
  }
  std::reverse(expired.begin(), expired.end());
  return expired;
}

bool runScheduledBackup(const BackupSchedule& schedule) { return ScheduledRun(schedule).run(); }
bool verifyNewestBackup(const BackupSchedule& schedule) { return ScheduledRun(schedule).verify(); }

std::vector<std::pair<std::string, fs::path>> serverConfigurationFiles(const fs::path& config_path) {
  std::vector<std::pair<std::string, fs::path>> files;
  const auto take = [&](const std::string& name, const fs::path& path) {
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)) || access(path.c_str(), R_OK) != 0) return;
    try {
      const auto content = readBoundedFile(path, 1024 * 1024);
      if (content.find("PRIVATE KEY-----") == std::string::npos) files.emplace_back(name, path);
    } catch (const std::exception&) {
      // Not a configuration file: too large, or gone since.
    }
  };
  std::error_code error;
  for (fs::directory_iterator entry(config_path.parent_path(), error), end; !error && entry != end; entry.increment(error)) {
    if (!entry->path().filename().string().starts_with('.')) take(entry->path().filename().string(), entry->path());
  }
  take("sshd_config.d-ck-git-hosting.conf", "/etc/ssh/sshd_config.d/ck-git-hosting.conf");
  std::sort(files.begin(), files.end());
  return files;
}

}  // namespace ckgit
