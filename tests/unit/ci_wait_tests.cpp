// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What a waiting run is said to wait for, when waiting ends by itself, what a
// failed run shows, and how all of it reaches a client.

#include <algorithm>
#include <ctime>
#include <string>
#include <vector>

#include "ci_lab.hpp"
#include "ckgit/ci_control.hpp"
#include "ckgit/ci_health.hpp"
#include "ckgit/ci_wait.hpp"
#include "ckgit/text.hpp"
#include "ckgit/web_renderer.hpp"

namespace {

using cilab::check;
using cilab::failureOf;
using cilab::Lab;
using ckgit::CiRunStatus;
using ckgit::CiWaitKind;

constexpr char kWindowsJob[] =
    "version: 2\non: { branches: [main] }\njobs:\n"
    "  - name: win\n    runs_on: [windows, x64]\n    steps:\n      - run: [make]\n";

constexpr char kChain[] =
    "version: 2\non: { branches: [main] }\njobs:\n"
    "  - name: build\n    runs_on: [primary]\n    steps:\n      - run: [make]\n"
    "  - name: pack\n    runs_on: [primary]\n    needs: [build]\n    steps:\n      - run: [make]\n";

std::uint64_t now() { return static_cast<std::uint64_t>(std::time(nullptr)); }

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void addRunner(const Lab& lab, const std::string& name, const std::vector<std::string>& labels, bool enabled,
               std::uint64_t last_seen) {
  ckgit::CiRunnerRecord record;
  record.name = name;
  record.labels = labels;
  record.enabled = enabled;
  record.last_seen_epoch_seconds = last_seen;
  ckgit::writeCiRunnerRecord(lab.state, record);
}

std::vector<ckgit::CiJobWait> waitsOf(const Lab& lab, const std::string& run) {
  return ckgit::explainCiRunWait(lab.state, ckgit::loadCiQueueSnapshot(lab.state), "demo", run);
}

std::string summaryOf(const Lab& lab, const std::string& run) {
  return ckgit::summarizeCiRunWait(lab.state, ckgit::loadCiQueueSnapshot(lab.state), "demo", run);
}

void testMissingRunnerIsNamed() {
  Lab lab;
  const auto run = lab.push(lab.commit(kWindowsJob));
  auto waits = waitsOf(lab, run);
  check(waits.size() == 1 && waits[0].job == "win" && waits[0].reasons.size() == 1 &&
            waits[0].reasons[0].kind == CiWaitKind::kNoRunner,
        "no runner has the labels");
  check(waits[0].reasons[0].labels == std::vector<std::string>({"windows", "x64"}) &&
            has(waits[0].reasons[0].text, "no registered runner has the labels windows, x64"),
        "the labels are named: " + waits[0].reasons[0].text);
  check(has(summaryOf(lab, run), "win: no registered runner"), "the run says which job: " + summaryOf(lab, run));

  addRunner(lab, "winbox", {"windows", "x64"}, true, 1790000000);
  addRunner(lab, "spare", {"windows", "x64"}, false, now());
  waits = waitsOf(lab, run);
  check(waits[0].reasons[0].kind == CiWaitKind::kRunnersAway, "its runners are away");
  check(has(waits[0].reasons[0].text, "winbox is offline since " + ckgit::formatUtcTimestamp(1790000000)) &&
            has(waits[0].reasons[0].text, "spare is disabled"),
        "every matching runner is named with its state: " + waits[0].reasons[0].text);
  check(ckgit::ciWaitsForAbsentRunner(waits[0].reasons), "only a runner is missing");

  addRunner(lab, "winbox", {"windows", "x64"}, true, now());
  waits = waitsOf(lab, run);
  check(waits[0].reasons[0].kind == CiWaitKind::kStarting && !ckgit::ciWaitsForAbsentRunner(waits[0].reasons),
        "a runner that is there takes it");

  // Another project keeps the runner busy; which one is not for this page.
  const auto other = lab.push(lab.commit(kWindowsJob, "other"), "refs/heads/main", "other");
  auto claim = lab.claim("winbox", {"windows", "x64"});
  check(claim && (claim->job.parent_run_id == run || claim->job.parent_run_id == other), "a job is claimed");
  const bool mine = claim->job.parent_run_id == run;
  const auto waiting = ckgit::explainCiRunWait(lab.state, ckgit::loadCiQueueSnapshot(lab.state),
                                               mine ? "other" : "demo", mine ? other : run);
  check(waiting.size() == 1 && waiting[0].reasons[0].kind == CiWaitKind::kRunnersBusy &&
            has(waiting[0].reasons[0].text, "winbox is busy with another project"),
        "a busy runner is said to be busy");
}

void testArtifactFetchIsNamed() {
  Lab lab;
  const auto run = lab.push(lab.commit(
      "version: 2\non: { branches: [main] }\njobs:\n"
      "  - name: build\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: bits, paths: [out] }\n"
      "  - name: pack\n    needs: [build]\n    needs_artifacts: [build]\n    runs_on: [windows]\n"
      "    steps:\n      - run: [make]\n"));
  lab.finish(*lab.claim());
  addRunner(lab, "winbox", {"windows"}, true, now());
  check(!lab.claim("winbox", {"windows"}, false), "a runner that cannot fetch artifacts is not given the job");
  auto waits = waitsOf(lab, run);
  check(waits.size() == 1 && waits[0].reasons[0].kind == CiWaitKind::kNoArtifacts &&
            has(waits[0].reasons[0].text, "winbox cannot fetch the artifacts of other jobs"),
        "and the run says so: " + (waits.empty() ? std::string() : waits[0].reasons[0].text));
  ckgit::noteCiRunnerArtifactFetch(lab.state, "winbox", true);
  waits = waitsOf(lab, run);
  check(waits[0].reasons[0].kind == CiWaitKind::kStarting, "an updated runner takes it");
  check(lab.claim("winbox", {"windows"}, true).has_value(), "and does");
}

void testNeededJobAndEarlierRun() {
  Lab lab;
  const auto id = lab.commit(kChain);
  const auto first = lab.push(id);
  const auto second = lab.push(id);
  const auto claim = lab.claim();
  check(claim && claim->job.workflow_job == "build" && claim->job.parent_run_id == first, "the first run starts");
  const auto waits = waitsOf(lab, first);
  check(waits.size() == 1 && waits[0].reasons[0].kind == CiWaitKind::kNeededJob && waits[0].reasons[0].job == "build" &&
            has(waits[0].reasons[0].text, "waiting for job build"),
        "a job says which job it needs");
  check(summaryOf(lab, first).empty(), "a run with a running job waits for nothing");
  const auto behind = waitsOf(lab, second);
  check(behind.size() == 2 && behind[0].reasons[0].kind == CiWaitKind::kEarlierRun &&
            behind[0].reasons[0].run_id == first,
        "the next run of the branch names the one before it");
  check(has(summaryOf(lab, second), first), "also in one line");
}

void testQueueTimeout() {
  Lab lab;
  const auto run = lab.push(lab.commit(kWindowsJob));
  ckgit::CiReapOptions options;
  const auto start = now();
  options.now_epoch_seconds = start;
  check(ckgit::reapCiLeases(lab.state, options).timed_out.empty(), "without the setting nothing ends");
  options.queue_timeout_seconds = 3600;
  check(ckgit::reapCiLeases(lab.state, options).timed_out.empty(), "the time starts when it is first seen");
  options.now_epoch_seconds = start + 3599;
  check(ckgit::reapCiLeases(lab.state, options).timed_out.empty(), "it is not over early");
  options.now_epoch_seconds = start + 3600;
  check(ckgit::reapCiLeases(lab.state, options).timed_out == std::vector<std::string>({lab.child(run, "win")}),
        "the job is given up");
  const auto job = lab.run(lab.child(run, "win"));
  check(job.status == CiRunStatus::Error && has(job.detail, "60 minutes") && has(job.detail, "windows, x64"),
        "with the reason: " + job.detail);
  check(!ckgit::ciRunStatusIsActive(lab.run(run).status), "and the run with it");

  lab.recover();  // which lets the branch go on

  // Waiting for another job is not waiting for a runner.
  const auto chain = lab.push(lab.commit(kChain));
  const auto claim = lab.claim();
  check(claim.has_value(), "the first job runs");
  options.now_epoch_seconds = start;
  ckgit::reapCiLeases(lab.state, options);
  options.now_epoch_seconds = claim->lease.expires_epoch_seconds;
  options.queue_timeout_seconds = 1;
  check(ckgit::reapCiLeases(lab.state, options).timed_out.empty() &&
            lab.run(lab.child(chain, "pack")).status == CiRunStatus::Pending,
        "a job behind another one is not given up");
}

void testQueueTimeoutStartsAnew() {
  Lab lab;
  const auto run = lab.push(lab.commit(kWindowsJob));
  addRunner(lab, "winbox", {"windows", "x64"}, true, now() - 100000);
  ckgit::CiReapOptions options;
  options.queue_timeout_seconds = 3600;
  options.now_epoch_seconds = now();
  ckgit::reapCiLeases(lab.state, options);
  addRunner(lab, "winbox", {"windows", "x64"}, true, now() + 3000);
  options.now_epoch_seconds = now() + 3000;
  ckgit::reapCiLeases(lab.state, options);  // it is back: the count is reset
  options.now_epoch_seconds = now() + 7000;
  check(ckgit::reapCiLeases(lab.state, options).timed_out.empty() &&
            lab.run(run).status == CiRunStatus::Pending,
        "a runner that came back in between starts the time anew");
}

void testWaitingIsNotCountedAsRunning() {
  ckgit::CiRunRecord run;
  run.status = CiRunStatus::Success;
  run.queued_epoch_seconds = 1000;
  run.started_epoch_seconds = 4600;
  run.finished_epoch_seconds = 8200;
  run.idle_seconds = 3000;
  const auto display = ckgit::ciRunDisplayAt(run, 9000);
  check(display.seconds == 600 && display.waited_seconds == 6600,
        "running and waiting are told apart: " + std::to_string(display.seconds) + "/" +
            std::to_string(display.waited_seconds));
  check(ckgit::formatDuration(59) == "0:59" && ckgit::formatDuration(3723) == "1:02:03" && ckgit::formatDuration(86399) == "23:59:59" &&
            ckgit::formatDuration(86400) == "1 d 0:00:00" && ckgit::formatDuration(484610) == "5 d 14:36:50", "a duration at every scale");
  check(ckgit::ciRunTiming(display) == "10:00 min" && !ckgit::ciRunWaitTiming(display).empty(), "both are shown");
}

void testFailuresNameJobStepAndOutput() {
  Lab lab;
  const auto run = lab.push(lab.commit(cilab::kTwoJobs));
  for (int i = 0; i < 2; ++i) {
    const auto claim = lab.claim();
    check(claim.has_value(), "a job is claimed");
    if (claim->job.workflow_job == "linux") {
      lab.finish(*claim);
      continue;
    }
    auto record = lab.runningRecord(*claim);
    record.steps = {{"build", 0, false, false}, {"tests", 7, false, false}};
    record.status = CiRunStatus::Failure;
    record.detail = "step 'tests' failed";
    record.finished_epoch_seconds = record.started_epoch_seconds + 5;
    std::string log = "first\n";
    for (int line = 0; line < 60; ++line) log += "line " + std::to_string(line) + "\n";
    const auto steps = lab.runDirectory(record.run_id) / "steps";
    std::filesystem::create_directory(steps);
    std::filesystem::permissions(steps, std::filesystem::perms::owner_all);
    cilab::writePrivate(steps / "1.log", log);
    ckgit::writeCiRunRecord(lab.state, record);
    ckgit::finalizeCiParentForChild(lab.policy(), claim->job);
    ckgit::releaseCiClaim(lab.state, claim->job.job_id, claim->lease.token);
  }
  const auto failures = ckgit::loadCiFailures(lab.state, lab.run(run), 10);
  check(failures.size() == 1 && failures[0].job == "mac" && failures[0].run_id == lab.child(run, "mac") &&
            failures[0].step == 1 && failures[0].step_name == "tests" && failures[0].exit_code == 7,
        "the failed job and step are named");
  check(failures[0].log_tail == "line 50\nline 51\nline 52\nline 53\nline 54\nline 55\nline 56\nline 57\nline 58\nline 59\n" &&
            !failures[0].log_complete,
        "with the last ten lines: " + failures[0].log_tail);
  check(ckgit::loadCiFailures(lab.state, lab.run(lab.child(run, "linux"))).empty(), "a job that passed has none");
}

void testHealthNamesWhatIsWrong() {
  Lab lab;
  check(ckgit::checkCiHealth(lab.state).empty(), "nothing is wrong with a server without CI");
  const auto run = lab.push(lab.commit(kWindowsJob));
  addRunner(lab, "winbox", {"windows", "x64"}, true, 1790000000);
  cilab::writePrivate(lab.ci("spool") / (ckgit::generateCiId() + ".ini"), "not a job\n");
  check(!lab.claim(), "nothing can be claimed");
  const auto problems = ckgit::checkCiHealth(lab.state);
  check(problems.size() == 3, "three things are wrong, not " + std::to_string(problems.size()));
  check(problems[0].kind == ckgit::CiProblemKind::kWaiting && problems[0].run_id == run && problems[0].project == "demo" &&
            problems[0].job == "win" && problems[0].wait == CiWaitKind::kRunnersAway && problems[0].absent_runner &&
            problems[0].since_epoch_seconds == 1790000000,
        "a run waits for a runner that is away");
  check(problems[1].kind == ckgit::CiProblemKind::kRunnerAway && problems[1].runner == "winbox" &&
            problems[1].count == 1 && has(problems[1].text, "is offline since"),
        "the runner is offline while a job waits");
  check(problems[2].kind == ckgit::CiProblemKind::kSetAside && problems[2].count == 1, "a damaged file was set aside");
}

void testInfoReachesTheClient() {
  Lab lab;
  const auto run = lab.push(lab.commit(kWindowsJob));
  addRunner(lab, "winbox", {"windows", "x64"}, true, 1790000000);
  ckgit::CiInfoReport report;
  report.server_epoch_seconds = now();
  report.runs.push_back(ckgit::loadCiRunInfo(lab.state, ckgit::loadCiQueueSnapshot(lab.state), lab.run(run), true));
  auto& info = report.runs.front();
  info.publication = ckgit::CiPublicationState{};
  info.publication->attempts = 2;
  info.publication->next_epoch_seconds = 1790000500;
  info.publication->error = "disk \xc3\xbc full\n";
  info.linked.push_back({ckgit::generateCiId(), CiRunStatus::Failure});
  info.idle_seconds = 17;
  const std::string text = ckgit::formatCiInfoControlResponse(report);
  const auto parsed = ckgit::parseCiInfoControlResponse(text);
  check(ckgit::formatCiInfoControlResponse(parsed) == text, "what is parsed says the same");
  const auto* found = ckgit::findCiRunInfo(parsed, run);
  check(found && found->waits.size() == 1 && found->waits[0].job == "win" &&
            found->waits[0].reasons[0].kind == CiWaitKind::kRunnersAway &&
            found->waits[0].reasons[0].labels == std::vector<std::string>({"windows", "x64"}) &&
            found->waits[0].reasons[0].runners.at(0).name == "winbox" &&
            found->waits[0].reasons[0].runners[0].since_epoch_seconds == 1790000000,
        "the reason arrives in full");
  check(found->publication && found->publication->attempts == 2 && found->publication->error == info.publication->error,
        "and the failed publication");
  auto record = lab.run(run);
  record.queued_epoch_seconds = 0;
  ckgit::applyCiRunInfo(parsed, record);
  check(record.queued_epoch_seconds == 1790000000 && record.idle_seconds == 17, "the times are added to the run");
  check(!ckgit::findCiRunInfo(parsed, ckgit::generateCiId()), "a run it does not mention has none");

  // A reply that breaks its own grammar is refused as a whole.
  const auto refused = [&](std::string broken, const std::string& what) {
    check(!failureOf([&] { ckgit::parseCiInfoControlResponse(broken); }).empty(), what + " is refused");
  };
  refused("", "an empty reply");
  refused(text.substr(0, text.size() - 1), "a cut reply");
  refused(text + "info x\n", "a reply with more than it announces");
  const auto swapped = [&](const std::string& from, const std::string& to) {
    std::string copy = text;
    const auto at = copy.find(from);
    check(at != std::string::npos, "the reply contains " + from);
    return copy.replace(at, from.size(), to);
  };
  refused(swapped("runners-away", "made-up"), "an unknown reason");
  refused(swapped("winbox offline", "win/box offline"), "a runner name with a slash");
  refused(swapped("winbox offline", "winbox off/line"), "a malformed runner state");
  refused(swapped(" 17 ", " -17 "), "a negative time");
}

}  // namespace

void testCiWait() {
  cilab::runTests({
      {"testMissingRunnerIsNamed", testMissingRunnerIsNamed},
      {"testArtifactFetchIsNamed", testArtifactFetchIsNamed},
      {"testNeededJobAndEarlierRun", testNeededJobAndEarlierRun},
      {"testQueueTimeout", testQueueTimeout},
      {"testQueueTimeoutStartsAnew", testQueueTimeoutStartsAnew},
      {"testWaitingIsNotCountedAsRunning", testWaitingIsNotCountedAsRunning},
      {"testFailuresNameJobStepAndOutput", testFailuresNameJobStepAndOutput},
      {"testHealthNamesWhatIsWrong", testHealthNamesWhatIsWrong},
      {"testInfoReachesTheClient", testInfoReachesTheClient},
  });
}
