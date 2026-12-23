// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// `on.schedule`: the cron notation, and the scheduler that turns it into runs
// (ci_schedule.hpp) -- each scheduled time once, whatever happens to the
// scheduler or to the clock.

#include "ckgit/ci_schedule.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/process.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci schedule: " + message);
}

constexpr std::uint64_t kMinute = 60, kHour = 60 * kMinute, kDay = 24 * kHour;
constexpr std::uint64_t kMonday0315 = 1767582900;  // Monday 2026-01-05 03:15:00 UTC
constexpr std::uint64_t kMonday0000 = kMonday0315 - 3 * kHour - 15 * kMinute;

void testCronDays() {
  const auto day = [](std::uint64_t offset) { return kMonday0000 + offset * kDay; };
  const auto matches = [](const char* expression, std::uint64_t time) {
    const auto cron = ckgit::CiCron::parse(expression);
    require(cron.has_value(), std::string("'") + expression + "' is valid");
    return cron->matches(time);
  };
  // Both day fields restricted: either is enough. 2026-01-13 is a Tuesday.
  require(matches("0 0 13 * MON", day(0)) && matches("0 0 13 * MON", day(8)) && !matches("0 0 13 * MON", day(1)),
          "a restricted day of the month and day of the week are alternatives");
  // One of them restricted: only that one counts.
  require(matches("0 0 13 * *", day(8)) && !matches("0 0 13 * *", day(0)), "only the day of the month counts");
  require(matches("0 0 * * MON", day(0)) && !matches("0 0 * * MON", day(8)), "only the day of the week counts");
  // A step over all days does not restrict in cron's sense: both must match.
  require(matches("0 0 */2 * MON", day(0)) && !matches("0 0 */2 * MON", day(7)) && !matches("0 0 */2 * MON", day(2)),
          "a day field that starts with an asterisk is combined, not an alternative");

  for (const char* sunday : {"0 0 * * 0", "0 0 * * 7", "0 0 * * SUN", "0 0 * * sun", "0 0 * * 5-7", "0 0 * * FRI-SUN", "0 0 * * 6,7"}) {
    require(matches(sunday, day(6)) && !matches(sunday, day(0)), std::string(sunday) + " includes Sunday, not Monday");
  }
  require(matches("0 0 * JAN-MAR/2 *", day(0)) && !matches("0 0 * JAN-MAR/2 *", day(40)) && matches("0 0 * JAN-MAR/2 *", day(60)),
          "month names take ranges and steps");
  require(matches("10/20 3 * * *", kMonday0315 - 5 * kMinute) && matches("10/20 3 * * *", kMonday0315 + 35 * kMinute) &&
              !matches("10/20 3 * * *", kMonday0315),
          "a step after a single value runs to the end of the field");
  require(matches("5,15-20/5,59 3 * * 1-5", kMonday0315) && !matches("5,15-20/5,59 3 * * 1-5", kMonday0315 + kMinute),
          "lists of values and stepped ranges");
  for (const char* invalid : {"", "* * * *", "* * * * * *", "60 * * * *", "* 24 * * *", "* * 0 * *", "* * 32 * *", "* * * 0 *",
                              "* * * 13 *", "* * * * 8", "*/0 * * * *", "5-1 * * * *", "1- * * * *", ",1 * * * *", "1, * * * *",
                              "* * * FOO *", "* * * * MONDAY", "MON * * * *", "+1 * * * *", "1-2-3 * * * *", "@daily", "*/ * * * *"}) {
    require(!ckgit::CiCron::parse(invalid), std::string("'") + invalid + "' is refused");
  }
}

void testCronTimes() {
  const auto cron = [](const char* expression) { return ckgit::CiCron::parse(expression).value(); };
  require(cron("15 3 * * *").next(kMonday0315, 2) == std::vector<std::uint64_t>{kMonday0315 + kDay, kMonday0315 + 2 * kDay},
          "the next times lie after the given one");
  require(cron("15 3 * * *").next(kMonday0315 - 1, 1) == std::vector<std::uint64_t>{kMonday0315}, "the next time may be a second away");
  // 2028-02-29 00:00 and 2032-02-29 00:00.
  require(cron("0 0 29 FEB *").next(kMonday0000, 2) == std::vector<std::uint64_t>{1835395200, 1961625600}, "leap days");
  require(cron("0 0 31 2 *").next(kMonday0000, 3).empty(), "a day that never comes");
  require(cron("0 * * * *").latest(kMonday0000 + 1, kMonday0315) == kMonday0000 + 3 * kHour, "the last time in a span");
  require(cron("0 0 * * *").latest(kMonday0000, kMonday0315) == std::nullopt, "a span does not include its start");
  require(cron("15 3 * * *").latest(kMonday0000, kMonday0315) == kMonday0315, "a span includes its end");
}

struct ScheduleFixture {
  ScheduleFixture() {
    const char* configured = std::getenv("TMPDIR");
    require(configured != nullptr && *configured != '\0', "TMPDIR must be explicitly selected");
    std::string pattern = (std::filesystem::path(configured) / "ckgit-ci-schedule-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "could not create the fixture");
    root = pattern;
    state = root / "state";
    repos = root / "repos";
    std::filesystem::create_directories(state);
    std::filesystem::create_directories(repos);
    std::filesystem::permissions(state, std::filesystem::perms::owner_all);
  }
  ~ScheduleFixture() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }

  static void git(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), "git");
    const auto result = ckgit::runProcess(arguments, std::chrono::seconds(20));
    require(result.exit_code == 0, "git failed: " + result.output);
  }

  void project(const std::string& name, const std::string& schedule, const std::string& jobs =
                                                                         "version: 1\njobs:\n  - name: a\n    steps:\n      - run: [true]\n") {
    const auto work = root / ("work-" + name);
    std::filesystem::create_directories(work / ".ckgit");
    std::ofstream(work / ".ckgit/ci.yml") << jobs << "on:\n  schedule: [" << schedule << "]\n";
    git({"init", "-q", "-b", "main", work.string()});
    git({"-C", work.string(), "add", "-A"});
    git({"-C", work.string(), "-c", "user.email=t@example.invalid", "-c", "user.name=Test", "commit", "-q", "-m", "x"});
    git({"clone", "-q", "--bare", work.string(), (repos / (name + ".git")).string()});
    ckgit::setProjectCiEnabled(state, name, true);
  }

  // The runs that one evaluation at `time` queues, as "project project ...".
  std::string at(std::uint64_t time) {
    std::string projects;
    problems = {};
    const auto result = scheduler.evaluate(time, steady);
    problems = result.problems;
    for (const auto& [name, id] : result.queued) {
      const auto record = ckgit::loadCiRun(state, name, id);
      require(record && record->status == ckgit::CiRunStatus::Pending, "a scheduled run is queued: " + name);
      projects += (projects.empty() ? "" : " ") + name;
    }
    return projects;
  }
  void restart() { scheduler = ckgit::CiScheduler(state, repos); }
  std::string stateFile() const {
    std::ifstream in(state / "ci/schedule.ini", std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }
  void setStateFile(const std::string& text) const { std::ofstream(state / "ci/schedule.ini", std::ios::binary) << text; }

  std::filesystem::path root, state, repos;
  ckgit::CiScheduler scheduler{{}, {}};
  ckgit::CiScheduler::Clock::time_point steady{};
  std::vector<std::string> problems;
};

void testScheduleEvaluation() {
  ScheduleFixture fixture;
  fixture.restart();
  fixture.project("daily", "'15 3 * * *'");
  fixture.project("hourly", "'0 * * * *', '30 * * * *'");
  fixture.project("disabled", "'* * * * *'");
  ckgit::setProjectCiEnabled(fixture.state, "disabled", false);

  require(fixture.at(kMonday0315 + 20).empty(), "the first evaluation only sets the starting point");
  require(fixture.at(kMonday0315 + 40).empty(), "nothing is due later in the same minute");
  require(fixture.at(kMonday0315 + 15 * kMinute).find("hourly") == 0, "a schedule's time is due");
  require(fixture.at(kMonday0315 + 15 * kMinute + 30).empty(), "a minute is evaluated once");

  // The scheduler was away from 03:30 to 05:10: 04:00, 04:30 and 05:00 passed.
  fixture.restart();
  require(fixture.at(kMonday0000 + 5 * kHour + 10 * kMinute) == "hourly", "missed times are made up for by one run");
  require(fixture.at(kMonday0000 + 5 * kHour + 11 * kMinute).empty(), "and by one only");

  // Within a day: made up for. Beyond: the schedule goes on with its next time.
  fixture.restart();
  require(fixture.at(kMonday0000 + kDay + 5 * kHour + 11 * kMinute) == "daily hourly", "a pause of a day is made up for");
  fixture.restart();
  require(fixture.at(kMonday0000 + 2 * kDay + 5 * kHour + 12 * kMinute).empty(), "a longer pause is not");
  require(fixture.at(kMonday0000 + 4 * kDay + 3 * kHour + 15 * kMinute) == "daily",
          "after a longer pause only the current minute counts");
}

void testScheduleClockChanges() {
  ScheduleFixture fixture;
  fixture.restart();
  fixture.project("hourly", "'0 * * * *'");
  const std::uint64_t noon = kMonday0000 + 12 * kHour;
  fixture.at(noon - kMinute);
  require(fixture.at(noon) == "hourly", "noon");
  // An hour back: noon comes a second time and is not run again.
  require(fixture.at(noon - kHour).empty() && fixture.at(noon - kMinute).empty() && fixture.at(noon).empty(),
          "a time that comes again after the clock was set back is not run again");
  fixture.restart();
  require(fixture.at(noon - 30 * kMinute).empty() && fixture.at(noon).empty(), "nor after a restart");
  require(fixture.at(noon + kHour) == "hourly", "the next hour runs");
  // Forward over several hours: one run.
  require(fixture.at(noon + 5 * kHour + 30 * kMinute) == "hourly", "times skipped by the clock are made up for once");

  // A machine that starts in 1970 and is set right a little later neither
  // forgets where it was nor runs anything twice.
  fixture.restart();
  require(fixture.at(100).empty() && fixture.at(160).empty(), "nothing is due in 1970");
  fixture.steady += std::chrono::minutes(2);
  require(fixture.at(noon + 6 * kHour + kMinute) == "hourly", "the time missed meanwhile is made up for");
  require(fixture.at(noon + 6 * kHour + 2 * kMinute).empty(), "once");

  // A clock that was ahead by years and then stays right is believed.
  fixture.at(noon + 1000 * kDay);
  require(fixture.at(noon + 7 * kHour).empty() && fixture.problems.empty(), "the clock goes back by years");
  fixture.steady += std::chrono::minutes(16);
  require(fixture.at(noon + 7 * kHour + 16 * kMinute).empty() && fixture.problems.size() == 1, "that is accepted, and said");
  require(fixture.at(noon + 8 * kHour) == "hourly", "and the schedule goes on");
}

void testScheduleSurvivesTrouble() {
  ScheduleFixture fixture;
  fixture.restart();
  fixture.project("hourly", "'0 * * * *'");
  fixture.project("v2", "'0 * * * *'",
                  "version: 2\njobs:\n  - name: a\n    runs_on: linux\n    steps:\n      - run: [true]\n"
                  "  - name: b\n    runs_on: linux\n    needs: [a]\n    steps:\n      - run: [true]\n");
  fixture.at(kMonday0000 + kHour - kMinute);
  const auto runs = [&fixture](const char* name) { return ckgit::loadCiRuns(fixture.state, name).size(); };

  // A crash after a run was written down and before, or after, it was queued:
  // the journal still names it.
  require(fixture.at(kMonday0000 + kHour) == "hourly v2" && runs("hourly") == 1, "an hour");
  const std::string minute = std::to_string((kMonday0000 + kHour) / 60);
  const auto known = ckgit::loadCiRuns(fixture.state, "hourly").at(0).run_id;
  const auto known_v2 = ckgit::loadCiRuns(fixture.state, "v2");
  std::string parent;
  for (const auto& run : known_v2) if (run.parent_run_id.empty()) parent = run.run_id;
  require(!parent.empty(), "a version 2 run has a parent record");
  const std::string before = "schema_version=1\nevaluated_minute=" + minute + "\n";
  fixture.setStateFile(before + "pending=hourly " + known + " " + minute + "\npending=v2 " + parent + " " + minute + "\n");
  fixture.restart();
  fixture.at(kMonday0000 + kHour + 10);
  require(runs("hourly") == 1 && runs("v2") == known_v2.size() && fixture.stateFile() == before,
          "a run queued before a crash is not queued again");
  const std::string fresh = ckgit::generateCiId();
  fixture.setStateFile(before + "pending=hourly " + fresh + " " + minute + "\n");
  fixture.restart();
  require(fixture.at(kMonday0000 + kHour + 20) == "hourly" && ckgit::loadCiRun(fixture.state, "hourly", fresh),
          "a run that a crash kept from being queued is queued under its id");

  // A queue that cannot be written: tried again, reported once.
  if (::geteuid() != 0) {
    ::chmod((fixture.state / "ci/spool").c_str(), 0500);
    // A distributed run counts as queued as soon as its graph is written down;
    // the runner completes it from there. Only the simple one has to wait.
    require(fixture.at(kMonday0000 + 2 * kHour) == "v2" && fixture.problems.size() == 1, "a full or broken queue is reported");
    require(fixture.at(kMonday0000 + 2 * kHour + kMinute).empty() && fixture.problems.empty(), "but reported once");
    ::chmod((fixture.state / "ci/spool").c_str(), 0700);
    require(fixture.at(kMonday0000 + 2 * kHour + 2 * kMinute) == "hourly", "and the run is queued when it works again");
    require(fixture.at(kMonday0000 + 2 * kHour + 3 * kMinute).empty(), "a run that was late is queued once");
    ckgit::refreshCiWorkflowGroups(fixture.state);
    require(runs("hourly") == 3 && runs("v2") == 2 * known_v2.size(), "no run is missing or there twice");
  }

  // Damaged state: the present is the starting point again.
  for (const char* damaged : {"", "garbage", "schema_version=1\n", "schema_version=9\nevaluated_minute=1\n",
                              "schema_version=1\nevaluated_minute=1\npending=../x y 1\n"}) {
    fixture.setStateFile(damaged);
    fixture.restart();
    require(fixture.at(kMonday0000 + 9 * kHour).empty(), "damaged state starts nothing");
    require(fixture.at(kMonday0000 + 10 * kHour) == "hourly v2", "and is repaired");
  }

  // A project that is gone, or has no workflow any more, is no trouble.
  fixture.setStateFile(before + "late=gone 5\npending=gone " + ckgit::generateCiId() + " " + minute + "\n");
  std::filesystem::create_directories(fixture.repos / "empty.git");
  ckgit::setProjectCiEnabled(fixture.state, "empty", true);
  fixture.restart();
  require(fixture.at(kMonday0000 + kHour + kMinute).empty() && fixture.problems.empty() &&
              fixture.stateFile() == "schema_version=1\nevaluated_minute=" + std::to_string((kMonday0000 + kHour) / 60 + 1) + "\n",
          "a deleted project's run is forgotten: " + fixture.stateFile());
}

}  // namespace

void testCiSchedule() {
  testCronDays();
  testCronTimes();
  testScheduleEvaluation();
  testScheduleClockChanges();
  testScheduleSurvivesTrouble();
}
