// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_schedule.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumStateBytes = 4U << 20;

struct Pending {
  std::string job_id;
  std::uint64_t due_minute = 0;
};

struct State {
  std::uint64_t evaluated = 0;                // the last minute every project was evaluated for ...
  std::map<std::string, std::uint64_t> late;  // ... except these, which could not be read then
  std::map<std::string, Pending> pending;     // runs to queue
};

[[noreturn]] void fail(const std::string& what) {
  throw std::runtime_error("CI schedule: " + what + ": " + std::strerror(errno));
}

class Descriptor {
 public:
  Descriptor(int value, const std::string& what) : value_(value) {
    if (value_ < 0) fail(what);
  }
  ~Descriptor() { ::close(value_); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  operator int() const { return value_; }

 private:
  int value_;
};

std::optional<std::uint64_t> number(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
  return value;
}

// std::nullopt for a file that is not there or is damaged: then the present is
// the starting point again, as on the first day.
std::optional<State> readState(int directory) {
  const int raw = ::openat(directory, "schedule.ini", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (raw < 0 && errno == ENOENT) return std::nullopt;
  const Descriptor file(raw, "could not open schedule.ini");
  std::string text;
  char buffer[4096];
  for (;;) {
    const ssize_t got = ::read(file, buffer, sizeof(buffer));
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) fail("could not read schedule.ini");
    if (got == 0) break;
    text.append(buffer, static_cast<std::size_t>(got));
    if (text.size() > kMaximumStateBytes) return std::nullopt;
  }
  State state;
  bool versioned = false, evaluated = false;
  std::string_view rest = text;
  while (!rest.empty()) {
    const auto end = rest.find('\n');
    if (end == std::string_view::npos) return std::nullopt;
    const std::string_view line = rest.substr(0, end);
    rest.remove_prefix(end + 1);
    const auto equals = line.find('=');
    if (equals == std::string_view::npos) return std::nullopt;
    const std::string_view key = line.substr(0, equals);
    std::vector<std::string_view> words;
    for (std::string_view value = line.substr(equals + 1);;) {
      const auto space = value.find(' ');
      words.push_back(value.substr(0, space));
      if (space == std::string_view::npos) break;
      value.remove_prefix(space + 1);
    }
    if (key == "schema_version" && words.size() == 1 && words[0] == "1") {
      versioned = true;
    } else if (key == "evaluated_minute" && words.size() == 1 && number(words[0])) {
      state.evaluated = *number(words[0]);
      evaluated = true;
    } else if (key == "late" && words.size() == 2 && isValidProjectName(words[0]) && number(words[1])) {
      state.late.insert_or_assign(std::string(words[0]), *number(words[1]));
    } else if (key == "pending" && words.size() == 3 && isValidProjectName(words[0]) && isValidCiId(words[1]) &&
               number(words[2])) {
      state.pending.insert_or_assign(std::string(words[0]), Pending{std::string(words[1]), *number(words[2])});
    } else {
      return std::nullopt;
    }
  }
  if (!versioned || !evaluated) return std::nullopt;
  return state;
}

void writeState(int directory, const State& state) {
  std::string text = "schema_version=1\nevaluated_minute=" + std::to_string(state.evaluated) + "\n";
  for (const auto& [project, minute] : state.late) text += "late=" + project + " " + std::to_string(minute) + "\n";
  for (const auto& [project, run] : state.pending) {
    text += "pending=" + project + " " + run.job_id + " " + std::to_string(run.due_minute) + "\n";
  }
  // Only the holder of the lock writes, so one staging name is enough and a
  // file left by a crash is simply written over.
  constexpr const char* kStaging = ".schedule.ini.new";
  {
    const Descriptor file(::openat(directory, kStaging, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600),
                          "could not stage schedule.ini");
    for (std::string_view rest = text; !rest.empty();) {
      const ssize_t put = ::write(file, rest.data(), rest.size());
      if (put < 0 && errno == EINTR) continue;
      if (put <= 0) fail("could not write schedule.ini");
      rest.remove_prefix(static_cast<std::size_t>(put));
    }
    if (::fsync(file) != 0) fail("could not flush schedule.ini");
  }
  if (::renameat(directory, kStaging, directory, "schedule.ini") != 0 || ::fsync(directory) != 0) {
    fail("could not commit schedule.ini");
  }
}

// The hosted projects with CI, by name.
std::vector<std::string> projectsWithCi(const std::filesystem::path& state_root, const std::filesystem::path& repo_root) {
  std::vector<std::string> projects;
  if (!std::filesystem::exists(repo_root)) return projects;
  for (const auto& entry : std::filesystem::directory_iterator(repo_root)) {
    const std::string name = entry.path().filename().string();
    if (entry.path().extension() != ".git" || !std::filesystem::is_directory(entry.symlink_status())) continue;
    const std::string project = name.substr(0, name.size() - 4);
    if (isValidProjectName(project) && isProjectCiEnabled(state_root, project)) projects.push_back(project);
  }
  std::sort(projects.begin(), projects.end());
  return projects;
}

// Whether a run was queued before a crash kept the scheduler from noting it:
// it has a record, or its files in the queue are still to be turned into one.
bool alreadyQueued(const std::filesystem::path& state_root, const std::string& project, const std::string& job_id) {
  if (loadCiRun(state_root, project, job_id)) return true;
  for (const char* place : {"spool", "working", "groups"}) {
    if (std::filesystem::exists(state_root / "ci" / place / (job_id + ".ini"))) return true;
  }
  return false;
}

}  // namespace

CiScheduleResult CiScheduler::evaluate(std::uint64_t now_epoch_seconds, Clock::time_point now) {
  CiScheduleResult result;
  const std::uint64_t minute = now_epoch_seconds / 60;
  ensureCiQueueDirectories(state_root_);  // checks the state root, and makes its ci directory
  const Descriptor directory(::open((state_root_ / "ci").c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
                             "could not open the CI state");
  const Descriptor lock(::openat(directory, "schedule.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600),
                        "could not open schedule.lock");
  while (::flock(lock, LOCK_EX) != 0) {
    if (errno != EINTR) fail("could not lock the schedule");
  }

  std::optional<State> known = readState(directory);
  if (!known) {
    known.emplace();
    known->evaluated = minute;
    writeState(directory, *known);
    return result;
  }
  State& state = *known;
  if (minute + kCiScheduleCatchUpMinutes < state.evaluated) {
    if (!behind_since_) behind_since_ = now;
    if (now - *behind_since_ < kCiScheduleClockPatience) return result;
    // The clock was wrong when it was ahead.
    state = State{};
    state.evaluated = minute;
    writeState(directory, state);
    result.problems.push_back("the clock was more than a day ahead before; going on from the present time");
  }
  behind_since_.reset();

  if (minute > state.evaluated) {
    const auto start = [&](std::uint64_t evaluated) {
      return minute - evaluated > kCiScheduleCatchUpMinutes ? minute - 1 : evaluated;
    };
    std::map<std::string, std::uint64_t> late;
    for (const std::string& project : projectsWithCi(state_root_, repo_root_)) {
      const auto behind = state.late.find(project);
      const std::uint64_t after = start(behind == state.late.end() ? state.evaluated : behind->second);
      try {
        const auto found = readCiSchedules(repo_root_ / (project + ".git"));
        std::uint64_t due = 0;
        for (const auto& expression : found.schedules) {
          const auto cron = CiCron::parse(expression);
          if (!cron) continue;
          // The whole of the minute `after` has been evaluated.
          if (const auto time = cron->latest(after * 60 + 59, minute * 60)) due = std::max(due, *time / 60);
        }
        // A run still waiting to be queued stands for this one too.
        if (due != 0 && !state.pending.count(project)) state.pending[project] = Pending{nextCiId(state_root_), due};
      } catch (const std::exception& error) {
        late[project] = after;
        if (behind == state.late.end()) {
          result.problems.push_back(project + ": could not read its schedule, trying again: " + error.what());
        }
      }
    }
    state.late = std::move(late);
    state.evaluated = minute;
    writeState(directory, state);
  }

  bool changed = false;
  for (auto entry = state.pending.begin(); entry != state.pending.end();) {
    const auto& [project, run] = *entry;
    const auto repository = repo_root_ / (project + ".git");
    bool done = true;
    try {
      if (alreadyQueued(state_root_, project, run.job_id)) {
        result.queued.emplace_back(project, run.job_id);
      } else if (minute > run.due_minute + kCiScheduleCatchUpMinutes) {
        result.problems.push_back(project + ": gave up on a scheduled run that could not be queued for a day");
      } else if (std::filesystem::is_directory(repository) && isProjectCiEnabled(state_root_, project)) {
        const auto found = readCiSchedules(repository);
        if (!found.schedules.empty()) {
          CiJobRequest job;
          job.job_id = run.job_id;
          job.project_name = project;
          job.ref = found.ref;
          job.commit_id = found.commit_id;
          job.client_id = "schedule";
          job.queued_epoch_seconds = now_epoch_seconds;
          job.auto_cancel = false;
          enqueueCiWorkflow(state_root_, repository, job);
          result.queued.emplace_back(project, run.job_id);
        }
      }
    } catch (const std::exception& error) {
      done = false;
      if (reported_.insert(run.job_id).second) {
        result.problems.push_back(project + ": could not queue its scheduled run, trying again: " + error.what());
      }
    }
    changed = changed || done;
    entry = done ? state.pending.erase(entry) : std::next(entry);
  }
  if (changed) writeState(directory, state);
  return result;
}

}  // namespace ckgit
