// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What may change a run's record, how a finished run is published, and that
// nothing left behind by a crash, a race or an earlier version keeps later runs
// waiting.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <sys/file.h>
#include <thread>

#include "ci_lab.hpp"
#include "ckgit/ci_schedule.hpp"

namespace {

using cilab::check;
using cilab::failureOf;
using cilab::inodeOf;
using cilab::kTwoJobs;
using cilab::Lab;
using cilab::readAll;
using cilab::writePrivate;
using ckgit::CiRecordWrite;
using ckgit::CiRunStatus;
namespace fs = std::filesystem;

const char* kOneJob = "version: 1\njobs:\n  - name: build\n    steps:\n      - run: [make]\n";

void testFinalRecordStands() {
  Lab lab;
  const auto commit = lab.commit(kOneJob);
  const auto id = lab.push(commit);
  const auto claim = lab.claim();
  check(claim.has_value(), "the job is claimed");
  auto progress = lab.runningRecord(*claim);
  check(ckgit::updateCiRunRecord(lab.state, progress) == CiRecordWrite::kStored, "progress is stored");
  check(lab.run(id).queued_epoch_seconds == 1790000000, "a runner's record keeps when the run was queued");
  auto final = progress;
  final.status = CiRunStatus::Cancelled;
  final.finished_epoch_seconds = 1790000200;
  check(ckgit::writeCiRunRecord(lab.state, final) == CiRecordWrite::kStored, "the final result is stored");
  progress.heartbeat_epoch_seconds = 1790000201;
  check(ckgit::updateCiRunRecord(lab.state, progress) == CiRecordWrite::kFinal &&
            ckgit::writeCiRunRecord(lab.state, progress) == CiRecordWrite::kFinal,
        "a late progress report is refused");
  auto other = final;
  other.status = CiRunStatus::Success;
  check(ckgit::writeCiRunRecord(lab.state, other) == CiRecordWrite::kFinal, "a second final result is refused");
  check(lab.run(id).status == CiRunStatus::Cancelled, "the first final result stands");
  check(ckgit::recordCiOutcome(lab.state, claim->job, CiRunStatus::Error, "late").status == CiRunStatus::Cancelled,
        "a late outcome reports the result that stands");
  // The same through the commit path: nothing of the late result is stored.
  check(lab.finish(*claim).status == CiRunStatus::Cancelled && lab.run(id).status == CiRunStatus::Cancelled,
        "a late success does not replace a cancellation");
}

void testAttemptsOwnTheirRecord() {
  Lab lab;
  const auto id = lab.push(lab.commit(kOneJob));
  const auto first = lab.claim();
  auto stale = lab.runningRecord(*first);
  ckgit::writeCiRunRecord(lab.state, stale);
  check(ckgit::abandonCiJob(lab.state, id, first->lease.token, "primary"), "the job goes back to the queue");
  check(ckgit::updateCiRunRecord(lab.state, stale) == CiRecordWrite::kNewerAttempt,
        "the first attempt cannot touch the record of the second");
  stale.status = CiRunStatus::Success;
  check(ckgit::writeCiRunRecord(lab.state, stale) == CiRecordWrite::kNewerAttempt &&
            lab.run(id).status == CiRunStatus::Pending && lab.run(id).attempt == 2,
        "not even with a final result");
  const auto second = lab.claim();
  check(second && second->job.attempt == 2 && lab.finish(*second).status == CiRunStatus::Success,
        "the second attempt decides");
}

void testProgressNeverRevivesADeletedRun() {
  Lab lab;
  const auto id = lab.push(lab.commit(kOneJob));
  const auto claim = lab.claim();
  ckgit::removeProjectCi(lab.state, "demo");
  check(ckgit::updateCiRunRecord(lab.state, lab.runningRecord(*claim)) == CiRecordWrite::kGone &&
            !fs::exists(lab.runDirectory(id)),
        "progress of a deleted project's job is refused and creates nothing");
}

// A runner that recorded its result and died before releasing the job.
void testFinishedJobIsNotRunAgain() {
  Lab lab;
  const auto id = lab.push(lab.commit(kOneJob));
  const auto claim = lab.claim();
  auto record = lab.runningRecord(*claim);
  record.status = CiRunStatus::Success;
  record.finished_epoch_seconds = 1790000300;
  ckgit::writeCiRunRecord(lab.state, record);
  ckgit::CiReapOptions options;
  options.now_epoch_seconds = claim->lease.expires_epoch_seconds + 1;
  const auto reaped = ckgit::reapCiLeases(lab.state, options);
  check(reaped.requeued.empty() && reaped.failed.empty() && !lab.claim(),
        "a finished run of a single job is not queued again when its lease lapses");
  check(lab.run(id).status == CiRunStatus::Success && !fs::exists(lab.ci("working/" + id + ".ini")) &&
            !fs::exists(lab.ci("leases/" + id + ".ini")),
        "its result stands and its claim is gone");
}

// The state a server of version 1.1 was left in when a run was cancelled while
// a runner still reported: the workflow is over, one job says it is running,
// nothing holds that job, and every later run of the branch waits.
void testLateReportOfAnEarlierVersionIsSettled() {
  for (const bool cancelled : {true, false}) {
    Lab lab;
    const auto commit = lab.commit(kTwoJobs);
    const auto stuck = lab.push(commit);
    const auto first = lab.claim(), second = lab.claim();
    check(first && second, "both jobs are claimed");
    lab.finish(*first, cancelled ? CiRunStatus::Cancelled : CiRunStatus::Success, "one", false);
    lab.finish(*second, cancelled ? CiRunStatus::Cancelled : CiRunStatus::Success, "two", false);
    check(!ckgit::ciRunStatusIsActive(lab.run(stuck).status) &&
              fs::exists(lab.ci("groups/" + stuck + ".unpublished")),
          "the workflow is over and waits for its publication");
    const auto child_record = lab.runDirectory(second->job.job_id) / "run.ini";
    lab.setField(child_record, "status", "running");
    lab.setField(child_record, "finished_epoch", "0");
    const auto next = lab.push(commit);
    lab.recover();
    const auto settled = lab.run(second->job.job_id);
    check(settled.status == (cancelled ? CiRunStatus::Cancelled : CiRunStatus::Success) &&
              settled.finished_epoch_seconds != 0,
          "the job gets the result the workflow's own implies");
    check(fs::exists(lab.runDirectory(stuck) / "outputs-committed") &&
              !fs::exists(lab.ci("groups/" + stuck + ".unpublished")),
          "the workflow is published");
    check(lab.run(stuck).status == (cancelled ? CiRunStatus::Cancelled : CiRunStatus::Success),
          "with its own result");
    const auto after = lab.claim();
    check(after && after->job.parent_run_id == next, "the next run of the branch starts");
  }
}

// `rerun --job` of version 1.1 queued a workflow run with fewer jobs than the
// workflow has, and nothing that says so.
void testPartOfAWorkflowIsPublishedAsAPart() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  lab.tag("v1", commit);
  auto parent = lab.request(commit, "refs/tags/v1");
  auto child = parent;
  child.job_id = ckgit::generateCiId();
  child.parent_run_id = parent.job_id;
  child.workflow_job = "linux";
  ckgit::enqueueCiWorkflowJobs(lab.state, parent, {child});
  const auto next = lab.push(commit, "refs/tags/v1");
  lab.finish(*lab.claim(), CiRunStatus::Success, "part");
  const auto run = lab.run(parent.job_id);
  check(run.status == CiRunStatus::Success && run.detail.find("no release is published") != std::string::npos,
        "the run succeeds and says what it did not publish: " + run.detail);
  check(run.artifacts.size() == 1 && ckgit::readCiArtifact(lab.state, "demo", run.run_id, "linux-package", 100) == "part",
        "its artifact is kept");
  check(ckgit::loadReleases(lab.state, "demo").empty(), "an incomplete set is not published as a release");
  const auto after = lab.claim();
  check(after && after->job.parent_run_id == next, "the next run of the tag starts");
}

// A repository Git cannot read just now is not a commit without a workflow: a
// run queued like that would have lost its labels, and would end the runs that
// its workflow wants to keep.
void testUnreadableWorkflowQueuesNothing() {
  Lab lab;
  const auto commit = lab.commit("version: 1\nauto_cancel: false\nruns_on: [special]\njobs:\n  - name: build\n"
                                 "    steps:\n      - run: [make]\n");
  const auto first = lab.push(commit, "refs/heads/main", "demo", true);
  check(lab.run(first).detail.find("special") != std::string::npos, "a run asks for the labels of its workflow");
  const auto objects = lab.repository() / "objects";
  fs::rename(objects, lab.root / "objects");
  std::string said;
  try {
    lab.push(commit, "refs/heads/main", "demo", true);
  } catch (const std::exception& error) {
    said = error.what();
  }
  fs::rename(lab.root / "objects", objects);
  check(said.find("could not read .ckgit/ci.yml") != std::string::npos, "whoever pushed is told: " + said);
  check(lab.run(first).status == CiRunStatus::Pending && !lab.claim(), "nothing is queued, and nothing is replaced");
  const auto second = lab.push(commit, "refs/heads/main", "demo", true);
  check(lab.run(first).status == CiRunStatus::Pending && lab.run(second).status == CiRunStatus::Pending,
        "auto_cancel: false keeps both");
}

// Jobs behind a failed one end with it, in whatever order they are declared,
// and the run with them: nobody has to ask for more work first.
void testRunEndsWithItsLastJob() {
  Lab lab;
  const std::string step = "    runs_on: [primary]\n    steps:\n      - run: [make]\n";
  const auto id = lab.push(lab.commit("version: 2\njobs:\n  - name: deploy\n    needs: [test]\n" + step +
                                      "  - name: test\n    needs: [build]\n" + step + "  - name: build\n" + step +
                                      "  - name: extra\n    optional: true\n    runs_on: [nowhere]\n" +
                                      "    steps:\n      - run: [make]\n"));
  const auto claim = lab.claim();
  check(claim && claim->job.workflow_job == "build" && !lab.claim(), "one job can start");
  lab.finish(*claim, CiRunStatus::Failure);
  for (const char* job : {"test", "deploy", "extra"})
    check(lab.run(lab.child(id, job)).status == CiRunStatus::Skipped, std::string(job) + " is skipped at once");
  check(lab.run(id).status == CiRunStatus::Failure && fs::exists(lab.runDirectory(id) / "outputs-committed"),
        "the run has its result, and is published");
}

void testPublicationFailureIsLimitedAndSaid() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto id = lab.push(commit);
  lab.finish(*lab.claim(), CiRunStatus::Success, "one", false);
  lab.finish(*lab.claim(), CiRunStatus::Success, "two", false);
  const auto next = lab.push(commit);
  const auto away = lab.repositories / "moved";
  fs::rename(lab.repository(), away);
  const auto attempt = [&] { return ckgit::recoverCiWorkflowResults(lab.policy("unused"), lab.repositories); };
  check(attempt().size() == 1, "a failed attempt is reported");
  auto state = ckgit::loadCiPublicationState(lab.state, "demo", id);
  check(state && state->attempts == 1 && !state->error.empty() && state->next_epoch_seconds > 0, "and remembered");
  check(ckgit::nextCiPublicationAttempt(lab.state) == state->next_epoch_seconds, "the runner knows when to try again");
  check(attempt().empty() && attempt().empty() && ckgit::loadCiPublicationState(lab.state, "demo", id)->attempts == 1,
        "it is not repeated before its time");
  check(!lab.claim(), "meanwhile the next run of the branch waits");
  const auto file = lab.runDirectory(id) / "publication.ini";
  for (unsigned i = 2; i < ckgit::kMaximumCiPublicationAttempts; ++i) {
    lab.setField(file, "next_epoch", "1");
    check(attempt().size() == 1 && ckgit::loadCiPublicationState(lab.state, "demo", id)->attempts == i,
          "it is repeated when its time has come");
    check(lab.run(id).status == CiRunStatus::Success, "the run keeps its result as long as there is hope");
  }
  lab.setField(file, "next_epoch", "1");
  check(attempt().size() == 1, "the last failure is reported");
  const auto failed = lab.run(id);
  check(failed.status == CiRunStatus::Error && failed.detail.find("could not be published") != std::string::npos,
        "the run ends with an error that says why: " + failed.detail);
  check(attempt().empty(), "and is left alone");
  check(!ckgit::nextCiPublicationAttempt(lab.state), "nothing is due any more");
  fs::rename(away, lab.repository());
  const auto after = lab.claim();
  check(after && after->job.parent_run_id == next, "the next run of the branch starts");
}

void testPublicationSurvivesAPassingFailure() {
  Lab lab;
  const auto id = lab.push(lab.commit(kTwoJobs));
  lab.finish(*lab.claim(), CiRunStatus::Success, "one", false);
  lab.finish(*lab.claim(), CiRunStatus::Success, "two", false);
  // The disk with the repositories is not there at all: that is not a failure
  // of this run, and is not counted.
  fs::rename(lab.repositories, lab.root / "unmounted");
  for (int i = 0; i < 20; ++i) lab.recover();
  check(!ckgit::loadCiPublicationState(lab.state, "demo", id), "no attempt is counted without the repositories");
  fs::rename(lab.root / "unmounted", lab.repositories);
  lab.recover();
  check(lab.run(id).status == CiRunStatus::Success && lab.run(id).artifacts.size() == 2, "it is published later");
}

void testUnpublishedRunCanBeCancelled() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto id = lab.push(commit);
  lab.finish(*lab.claim(), CiRunStatus::Success, "one", false);
  lab.finish(*lab.claim(), CiRunStatus::Success, "two", false);
  fs::remove_all(lab.repository());
  check(ckgit::cancelCiRun(lab.state, "demo", id), "the run is known");
  check(lab.run(id).status == CiRunStatus::Cancelled && !fs::exists(lab.ci("groups/" + id + ".unpublished")) &&
            !fs::exists(lab.runDirectory(id) / "cancel"),
        "it ends at once, whatever kept it from being published");
  check(!ckgit::cancelCiRun(lab.state, "demo", ckgit::generateCiId()), "an unknown run is reported");
}

// Publishing a large site takes minutes. Everything that needs the queue goes on
// meanwhile, above all what asks the run being published to stop: a push to its
// branch, or a person.
void testPublicationDoesNotHoldTheQueue() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto id = lab.push(commit);
  lab.finish(*lab.claim(), CiRunStatus::Success, "one", false);
  lab.finish(*lab.claim(), CiRunStatus::Success, "two", false);
  lab.commit(kOneJob, "other");
  lab.push(Lab::git(lab.repository("other"), {"rev-parse", "main"}), "refs/heads/main", "other");
  const auto held = lab.claim();
  check(held && held->job.project_name == "other", "another project's job runs");
  // What a publication holds for as long as it takes.
  int publication = ::open(lab.runDirectory(id).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  check(publication >= 0 && ::flock(publication, LOCK_EX) == 0, "could not hold the publication lock");
  auto others = std::async(std::launch::async, [&] {
    const auto pushed = lab.push(commit, "refs/heads/main", "demo", true);
    const bool renewed = ckgit::renewCiLease(lab.state, held->job.job_id, held->lease.token, 90);
    const bool cancelled = ckgit::cancelCiRun(lab.state, "demo", id);
    ckgit::reapCiLeases(lab.state, {});
    return renewed && cancelled ? pushed : std::string();
  });
  const bool went_on = others.wait_for(std::chrono::seconds(60)) == std::future_status::ready;
  ::close(publication);
  const auto pushed = others.get();
  check(went_on, "a push, a lease and a cancellation do not wait for a publication");
  check(!pushed.empty(), "and all of them succeed");
  check(lab.run(id).status == CiRunStatus::Success && ckgit::isCiCancelRequested(lab.state, "demo", id),
        "the publication is asked to stop, and left to decide");
  lab.recover();
  check(lab.run(id).status == CiRunStatus::Cancelled && !fs::exists(lab.runDirectory(id) / "cancel"),
        "it had not decided yet, so nothing is published");
  const auto next = lab.claim();
  check(next && next->job.parent_run_id == pushed, "the newer run goes on");
  // After the decision a request comes too late and leaves nothing behind.
  lab.finish(*next, CiRunStatus::Success, "one");
  lab.finishAll();
  check(ckgit::requestCiCancel(lab.state, "demo", pushed) && lab.run(pushed).status == CiRunStatus::Success &&
            !fs::exists(lab.runDirectory(pushed) / "cancel"),
        "a published run is not cancelled any more");
}

// A removal that does not get to its end. Here because one directory cannot be
// emptied; after a power cut the disk looks the same. (Root, and a CI step,
// which is root in its namespace, can empty it all the same.)
void testInterruptedRemovalLeavesNoPart() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto stubborn = [&](const fs::path& directory) {
    fs::create_directories(directory / "stuck");
    writePrivate(directory / "stuck/file", "x");
    check(::chmod((directory / "stuck").c_str(), 0500) == 0, "could not protect a directory");
  };
  const auto leftoversIn = [](const fs::path& parent) {
    std::vector<fs::path> left;
    for (const auto& entry : fs::directory_iterator(parent))
      if (entry.path().filename().string().starts_with(".staging-")) left.push_back(entry.path());
    return left;
  };
  const auto quiet = [&](const std::string& what) {
    lab.recover();
    check(!lab.claim(), what + " starts nothing again");
    check(fs::is_empty(lab.ci("groups")) && fs::is_empty(lab.ci("spool")), what + " leaves nothing in the queue");
  };
  std::vector<std::string> runs;
  for (int i = 0; i < 3; ++i) {
    runs.push_back(lab.push(commit));
    lab.finishAll();
    check(lab.run(runs.back()).status == CiRunStatus::Success, "a run is published");
  }
  ckgit::CiArtifactSweepOptions sweep;
  sweep.runs_keep = 2;
  stubborn(lab.runDirectory(runs[0]));
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(!fs::exists(lab.runDirectory(runs[0])), "a run is there as a whole or not at all");
  const auto left = leftoversIn(lab.ci("runs/demo"));
  check(left.size() == (::geteuid() == 0 ? 0U : 1U), "what could not be removed has a name nobody looks for");
  quiet("an interrupted sweep");
  ckgit::sweepCiArtifacts(lab.state, sweep);
  quiet("the sweep after it");

  stubborn(lab.runDirectory(runs[1]));
  ckgit::CiPruneOptions prune;
  prune.keep_runs = 1;
  ckgit::pruneCiRuns(lab.state, "demo", prune);
  check(!fs::exists(lab.runDirectory(runs[1])) && fs::exists(lab.runDirectory(runs[2])), "the same for a removal by hand");
  quiet("an interrupted removal by hand");

  // A project deleted while its workflow waits.
  const auto waiting = lab.push(commit);
  stubborn(lab.runDirectory(waiting));
  ckgit::removeProjectCi(lab.state, "demo");
  check(!fs::exists(lab.ci("runs/demo")), "a deleted project has no runs");
  ckgit::sweepCiArtifacts(lab.state, sweep);
  quiet("a deleted project");

  for (const auto& entry : fs::recursive_directory_iterator(lab.ci("runs")))
    if (entry.path().filename() == "stuck") ::chmod(entry.path().c_str(), 0700);
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(leftoversIn(lab.ci("runs")).empty(), "a later sweep removes what was left");
}

// One run whose directory cannot be used keeps what it has; retention goes on
// for all the others.
void testOneUnusableRunDoesNotStopRetention() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  std::vector<std::string> runs;
  for (int i = 0; i < 4; ++i) {
    runs.push_back(lab.push(commit));
    lab.finishAll();
  }
  const auto child = lab.child(runs[1], "mac");
  for (const auto& id : {runs[1], child}) ::chmod(lab.runDirectory(id).c_str(), 0755);
  ckgit::CiArtifactSweepOptions sweep;
  sweep.runs_keep = 1;
  sweep.now_epoch_seconds = 1790000000;
  const auto failure = failureOf([&] { ckgit::sweepCiArtifacts(lab.state, sweep); });
  check(failure.empty(), "the sweep goes on: " + failure);
  check(!fs::exists(lab.runDirectory(runs[0])) && !fs::exists(lab.runDirectory(runs[2])) && fs::exists(lab.runDirectory(runs[3])),
        "the other runs are removed when their time has come");
  check(fs::exists(lab.runDirectory(runs[1]) / "outputs-committed"), "the unusable one is kept as it is");
  for (const auto& id : {runs[1], child}) ::chmod(lab.runDirectory(id).c_str(), 0700);
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(!fs::exists(lab.runDirectory(runs[1])), "and removed once it can be read again");
}

// A release that is replaced is there at every moment, the old one or the new.
void testReleaseIsReplacedInOneStep() {
  Lab lab;
  const auto commit = lab.commit(kOneJob);
  const auto publish = [&](int number) {
    const auto staging = lab.root / "staging";
    fs::create_directory(staging);
    check(::chmod(staging.c_str(), 0700) == 0, "could not make the staging directory private");
    ckgit::CiReleaseRecord release;
    release.tag = "v1";
    release.commit_id = commit;
    release.created_epoch_seconds = static_cast<std::uint64_t>(number);
    check(ckgit::publishCiRelease(lab.state, "demo", release, staging, {}), "a release is published");
  };
  publish(1);
  std::atomic<bool> done{false};
  std::atomic<unsigned> looked{0}, missed{0};
  std::thread reader([&] {
    while (!done) {
      ++looked;
      if (!fs::exists(lab.state / "releases/demo/v1")) ++missed;
    }
  });
  for (int number = 2; number < 300; ++number) publish(number);
  done = true;
  reader.join();
  check(looked > 1000 && missed == 0, "the release was missing " + std::to_string(missed) + " times of " + std::to_string(looked));
}

void testCancelEndsWhatNobodyRuns() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto id = lab.push(commit);
  check(ckgit::cancelCiRun(lab.state, "demo", id), "the run is known");
  check(lab.run(id).status == CiRunStatus::Cancelled && lab.run(lab.child(id, "mac")).status == CiRunStatus::Cancelled,
        "a workflow no runner has started is over at once");
  const auto single = lab.push(lab.commit(kOneJob));
  check(ckgit::cancelCiRun(lab.state, "demo", single) && lab.run(single).status == CiRunStatus::Cancelled &&
            !fs::exists(lab.ci("spool/" + single + ".ini")),
        "and so is a single queued job");
  const auto running = lab.push(lab.commit(kOneJob));
  lab.recover();
  const auto claim = lab.claim();
  check(claim && claim->job.job_id == running, "a third run starts");
  ckgit::writeCiRunRecord(lab.state, lab.runningRecord(*claim));
  check(ckgit::cancelCiRun(lab.state, "demo", running) && lab.run(running).status == CiRunStatus::Running &&
            ckgit::isCiCancelRequested(lab.state, "demo", running),
        "a job a runner holds is asked to stop");
}

void testNothingIsWrittenWithoutAChange() {
  Lab lab;
  const auto commit = lab.commit(
      "version: 2\non: { branches: [main] }\njobs:\n"
      "  - name: linux\n    runs_on: [primary]\n    steps:\n      - run: [make]\n"
      "  - name: board\n    runs_on: board\n    steps:\n      - run: [make]\n");
  const auto id = lab.push(commit);
  lab.finish(*lab.claim());
  const auto parent = lab.runDirectory(id) / "run.ini";
  const auto child = lab.runDirectory(lab.child(id, "board")) / "run.ini";
  const auto seen = lab.ci("runners/primary.seen");
  const auto before = std::vector{inodeOf(parent), inodeOf(child), inodeOf(seen)};
  for (int i = 0; i < 5; ++i) check(!lab.claim(), "the remaining job waits for its runner");
  ckgit::refreshCiWorkflowGroups(lab.state);
  // Every write replaces the file, so an unchanged inode is an untouched file.
  check(before == std::vector{inodeOf(parent), inodeOf(child), inodeOf(seen)},
        "polling an unchanged queue writes no record");
  check(ckgit::requestCiCancel(lab.state, "demo", id), "cancel requested");
  const auto marker = inodeOf(lab.runDirectory(id) / "cancel");
  check(ckgit::requestCiCancel(lab.state, "demo", id) && inodeOf(lab.runDirectory(id) / "cancel") == marker,
        "asking again to cancel writes nothing");
}

void testDamagedFilesAreSetAside() {
  Lab lab;
  const auto commit = lab.commit(kOneJob);
  const auto broken = lab.push(commit);
  const auto good = lab.push(commit);
  // One damaged file in every directory of the queue.
  writePrivate(lab.ci("spool/" + broken + ".ini"), "schema_version=9\n");
  const auto stray = ckgit::generateCiId();
  fs::create_directories(lab.ci("groups"));
  ::chmod(lab.ci("groups").c_str(), 0700);
  writePrivate(lab.ci("groups/" + stray + ".ini"), "not a journal");
  writePrivate(lab.ci("groups/" + ckgit::generateCiId() + ".unpublished"), std::string(200000, 'x'));
  fs::create_symlink(lab.root, lab.ci("groups/" + ckgit::generateCiId() + ".ini"));
  const auto claim = lab.claim();
  check(claim && claim->job.job_id == good, "the other jobs go on");
  const auto lost = lab.run(broken);
  check(lost.status == CiRunStatus::Error && lost.detail.find("damaged") != std::string::npos,
        "the run whose queue file is damaged ends with an error: " + lost.detail);
  check(ckgit::countCiSetAsideFiles(lab.state) == 4, "every damaged file is set aside and counted");
  check(fs::exists(lab.ci("spool/" + broken + ".ini.rejected")), "and kept for inspection");
  // A damaged claim and lease end like a lost runner.
  writePrivate(lab.ci("leases/" + good + ".ini"), "x");
  check(ckgit::reapCiLeases(lab.state, {}).requeued.size() == 1 && ckgit::countCiSetAsideFiles(lab.state) == 5,
        "a damaged lease has lapsed");
  const auto again = lab.claim();
  check(again && again->job.job_id == good && again->job.attempt == 2, "and the job is attempted again");
  writePrivate(lab.ci("working/" + good + ".ini"), "x");
  ckgit::CiReapOptions later;
  later.now_epoch_seconds = again->lease.expires_epoch_seconds + 1;
  ckgit::reapCiLeases(lab.state, later);
  check(lab.run(good).status == CiRunStatus::Error, "a damaged claim ends its run with an error");
  ckgit::CiArtifactSweepOptions sweep;
  sweep.now_epoch_seconds = 1;  // long before now: nothing is old
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(ckgit::countCiSetAsideFiles(lab.state) == 6, "set-aside files are kept for a while");
  sweep.now_epoch_seconds = static_cast<std::uint64_t>(std::time(nullptr)) + sweep.rejected_max_age_seconds + 10;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(ckgit::countCiSetAsideFiles(lab.state) == 0, "and then removed");
}

void testDamagedWorkflowFiles() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  // The journal has a second copy in the run directory, and the other way round.
  const auto first = lab.push(commit);
  writePrivate(lab.ci("groups/" + first + ".ini"), "x");
  const auto claim = lab.claim();
  check(claim && claim->job.parent_run_id == first && fs::exists(lab.ci("groups/" + first + ".ini")),
        "a damaged journal is restored");
  writePrivate(lab.runDirectory(first) / "workflow.ini", "x");
  lab.finish(*claim);
  check(ckgit::loadCiWorkflowJobs(lab.state, "demo", first).size() == 2, "a damaged copy is restored, too");
  // The summary is derived again from the jobs.
  writePrivate(lab.runDirectory(first) / "run.ini", "x");
  lab.finishAll();
  check(lab.run(first).status == CiRunStatus::Success && lab.run(first).artifacts.size() == 2,
        "a damaged workflow record is rebuilt");

  // A job that had ended is not run a second time because its record is damaged.
  const auto second = lab.push(commit);
  const auto one = lab.claim();
  lab.finish(*one);
  writePrivate(lab.runDirectory(one->job.job_id) / "run.ini", "x");
  lab.finishAll();
  check(lab.run(one->job.job_id).status == CiRunStatus::Error && lab.run(second).status == CiRunStatus::Error,
        "a damaged result is an error");

  // Both copies gone: the run ends, and says so; the next one starts.
  const auto third = lab.push(commit);
  const auto fourth = lab.push(commit);
  writePrivate(lab.ci("groups/" + third + ".ini"), "x");
  writePrivate(lab.runDirectory(third) / "workflow.ini", "x");
  const auto next = lab.claim();
  check(next && next->job.parent_run_id == fourth, "a workflow that is lost holds nobody back");
  check(lab.run(third).status == CiRunStatus::Error && lab.run(third).detail.find("damaged") != std::string::npos,
        "and ends with an error");

  // A finished workflow's marker and definition.
  lab.finish(*next, CiRunStatus::Success, "one", false);
  lab.finish(*lab.claim(), CiRunStatus::Success, "two", false);
  writePrivate(lab.ci("groups/" + fourth + ".unpublished"), "x");
  lab.recover();
  check(lab.run(fourth).status == CiRunStatus::Success && lab.run(fourth).artifacts.size() == 2,
        "a damaged publication marker is restored");
}

void testDamagedRunnerStaysOut() {
  Lab lab;
  ckgit::CiRunnerRecord runner;
  runner.name = "board";
  runner.labels = {"arm"};
  ckgit::writeCiRunnerRecord(lab.state, runner);
  writePrivate(lab.ci("runners/board.ini"), "enabled=tr");
  const auto known = ckgit::loadCiRunnerRecord(lab.state, "board");
  check(known && !known->enabled, "a runner whose record is damaged gets no jobs");
  ckgit::noteCiRunnerSeen(lab.state, "board", "1.2.3");
  const auto seen = ckgit::loadCiRunnerRecord(lab.state, "board");
  check(seen && !seen->enabled && seen->version == "1.2.3" && ckgit::countCiSetAsideFiles(lab.state) == 1,
        "and does not enable itself by asking for work");
}

// Runs an earlier version left active although nothing of them is queued.
void testOrphansAreSettled() {
  Lab lab;
  const auto commit = lab.commit(kOneJob);
  const auto waiting = lab.push(commit);
  const auto running = lab.push(commit);
  auto record = lab.run(running);
  record.status = CiRunStatus::Running;
  record.started_epoch_seconds = record.heartbeat_epoch_seconds = 1790000000;
  ckgit::writeCiRunRecord(lab.state, record);
  fs::remove(lab.ci("spool/" + waiting + ".ini"));
  fs::remove(lab.ci("spool/" + running + ".ini"));
  ckgit::CiArtifactSweepOptions sweep;
  sweep.now_epoch_seconds = 1790000000 + 60;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(lab.run(waiting).status == CiRunStatus::Error, "a waiting run that is not queued ends");
  check(lab.run(running).status == CiRunStatus::Running, "one that reported a minute ago may still run");
  sweep.now_epoch_seconds = 1790000000 + ckgit::kCiCommitLeaseSeconds + 1;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(lab.run(running).status == CiRunStatus::Error, "one that has been silent for longer than any lease has not");

  const auto workflow = lab.push(lab.commit(kTwoJobs));
  fs::remove(lab.ci("groups/" + workflow + ".ini"));
  for (const char* job : {"linux", "mac"}) fs::remove(lab.ci("spool/" + lab.child(workflow, job) + ".ini"));
  ckgit::sweepCiArtifacts(lab.state, sweep);
  lab.finishAll();
  check(lab.run(workflow).status == CiRunStatus::Success, "a workflow whose journal is missing is taken up again");
}

void testBundlesAreStoredOnce() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto id = lab.push(commit);
  lab.finishAll();
  const auto linux = lab.child(id, "linux");
  const auto bundle = [&](const std::string& run, const std::string& name) {
    return lab.runDirectory(run) / "artifacts" / (name + ".tar");
  };
  check(inodeOf(bundle(id, "linux-package")) == inodeOf(bundle(linux, "linux-package")),
        "a workflow's artifact and its job's are one file");
  lab.tag("v1", commit);
  const auto release = lab.push(commit, "refs/tags/v1");
  lab.finishAll();
  check(inodeOf(lab.state / "releases/demo/v1/mac-package.tar") ==
            inodeOf(bundle(lab.child(release, "mac"), "mac-package")),
        "and so are a release's asset and its job's artifact");
  const auto child = lab.run(lab.child(release, "mac"));
  check(child.artifacts.size() == 1 && child.artifacts[0].expires_epoch_seconds != 0,
        "the job's copy of a release asset expires like any artifact");
  // Budget: two bundles of five bytes, each with two names, and two that
  // releases hold anyway.
  ckgit::CiArtifactSweepOptions sweep;
  sweep.keep_latest = false;
  sweep.max_total_bytes = 10;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(fs::exists(bundle(id, "linux-package")) && fs::exists(bundle(id, "mac-package")),
        "bytes count once however many names they have");
  sweep.max_total_bytes = 5;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  const bool linux_left = fs::exists(bundle(id, "linux-package"));
  check(linux_left != fs::exists(bundle(id, "mac-package")) &&
            fs::exists(bundle(linux, "linux-package")) == linux_left,
        "over budget one bundle goes, with all its names");
  // After the job's copy has expired, the release still has its bytes.
  sweep = {};
  sweep.keep_latest = false;
  sweep.now_epoch_seconds = child.artifacts[0].expires_epoch_seconds + 1;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(!fs::exists(bundle(lab.child(release, "mac"), "mac-package")) &&
            ckgit::readCiReleaseAsset(lab.state, "demo", "v1", "mac-package", 100) == "built",
        "a release keeps its bytes when the job's artifact expires");
}

void testArtifactsOfARunInProgressStay() {
  Lab lab;
  const auto id = lab.push(lab.commit(kTwoJobs));
  const auto first = lab.claim();
  lab.finish(*first);
  ckgit::CiArtifactSweepOptions sweep;
  sweep.keep_latest = false;
  sweep.max_total_bytes = 1;
  sweep.now_epoch_seconds = 4000000000;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  lab.finishAll();
  check(lab.run(id).status == CiRunStatus::Success && lab.run(id).artifacts.size() == 2 &&
            lab.run(id).artifacts[0].note.empty() && lab.run(id).artifacts[1].note.empty(),
        "an artifact its own workflow still needs is not evicted");
}

// `ci_artifact_keep_latest`: the logs that a failed run keeps do not take the
// protection away from the last good build.
void testLatestGoodBuildIsProtected() {
  Lab lab;
  const std::string text =
      "version: 1\njobs:\n  - name: build\n    steps:\n      - run: [make]\n"
      "    artifacts: { name: out, paths: [out], when: always }\n";
  const auto bundle = [&](const std::string& run) { return lab.runDirectory(run) / "artifacts" / "out.tar"; };
  const auto build = [&](CiRunStatus status) {
    const auto id = lab.push(lab.commit(text));
    lab.finish(*lab.claim(), status);
    check(lab.run(id).status == status && fs::exists(bundle(id)), "every run keeps its artifact at first");
    return id;
  };
  ckgit::CiArtifactSweepOptions sweep;
  sweep.now_epoch_seconds = 1790000000 + 400ULL * 24 * 3600;
  const auto first_failure = build(CiRunStatus::Failure);
  const auto second_failure = build(CiRunStatus::Timeout);
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(!fs::exists(bundle(first_failure)) && fs::exists(bundle(second_failure)),
        "without a good build the newest run is protected");
  const auto old_build = build(CiRunStatus::Success);
  const auto good_build = build(CiRunStatus::Success);
  const auto third_failure = build(CiRunStatus::Failure);
  ckgit::sweepCiArtifacts(lab.state, sweep);
  check(fs::exists(bundle(good_build)), "the last good build is protected");
  check(!fs::exists(bundle(old_build)) && !fs::exists(bundle(second_failure)) && !fs::exists(bundle(third_failure)),
        "older builds and failed runs are not");
}

void testFinalStatesAreNoted() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto workflow = lab.push(commit);
  const auto first = lab.claim();
  lab.finish(*first, CiRunStatus::Failure);
  check(ckgit::listCiFinishedRuns(lab.state).empty(), "a job's end is not its workflow's");
  lab.finish(*lab.claim(), CiRunStatus::Success, "two", false);
  check(ckgit::listCiFinishedRuns(lab.state).empty(), "a workflow's result is not final before it is published");
  lab.recover();
  const auto single = lab.push(lab.commit(kOneJob));
  auto runs = ckgit::listCiFinishedRuns(lab.state);
  check(runs.size() == 1 && runs[0].run_id == workflow && runs[0].status == CiRunStatus::Failure,
        "then it is noted, once");
  lab.finish(*lab.claim());
  runs = ckgit::listCiFinishedRuns(lab.state);
  check(runs.size() == 2 && runs[1].run_id == single && runs[1].status == CiRunStatus::Success,
        "a run of one job is noted when it ends");
  ckgit::acknowledgeCiFinishedRun(lab.state, workflow);
  check(ckgit::listCiFinishedRuns(lab.state).size() == 1, "an acknowledged run is not reported again");
  const auto cancelled = lab.push(commit);
  ckgit::cancelCiRun(lab.state, "demo", cancelled);
  lab.recover();
  runs = ckgit::listCiFinishedRuns(lab.state);
  check(runs.size() == 2 && runs[1].run_id == cancelled && runs[1].status == CiRunStatus::Cancelled,
        "a run that never started is noted, too");
}

// A push replaces a scheduled run of its branch: it builds the same workflow
// with a newer commit. A scheduled run never replaces anything.
void testPushReplacesScheduledRun() {
  Lab lab;
  const auto text = std::string("version: 1\non: { branches: [main], schedule: ['* * * * *'] }\n") +
                    "jobs:\n  - name: build\n    steps:\n      - run: [make]\n";
  const auto commit = lab.commit(text);
  const auto pushed = lab.push(commit, "refs/heads/main", "demo", true);
  ckgit::CiScheduler scheduler(lab.state, lab.repositories);
  scheduler.evaluate(1790000040);  // sets the starting point
  const auto queued = scheduler.evaluate(1790000100).queued;
  check(queued.size() == 1 && lab.run(pushed).status == CiRunStatus::Pending,
        "a scheduled run waits its turn behind a push");
  const auto newer = lab.push(lab.commit(text + "\n"), "refs/heads/main", "demo", true);
  check(lab.run(queued[0].second).status == CiRunStatus::Cancelled &&
            lab.run(queued[0].second).detail.find(newer) != std::string::npos,
        "a later push replaces both, and the run names it");
}

}  // namespace

void testCiLifecycle() {
  cilab::runTests({
      {"testFinalRecordStands", testFinalRecordStands},
      {"testAttemptsOwnTheirRecord", testAttemptsOwnTheirRecord},
      {"testProgressNeverRevivesADeletedRun", testProgressNeverRevivesADeletedRun},
      {"testFinishedJobIsNotRunAgain", testFinishedJobIsNotRunAgain},
      {"testLateReportOfAnEarlierVersionIsSettled", testLateReportOfAnEarlierVersionIsSettled},
      {"testPartOfAWorkflowIsPublishedAsAPart", testPartOfAWorkflowIsPublishedAsAPart},
      {"testUnreadableWorkflowQueuesNothing", testUnreadableWorkflowQueuesNothing},
      {"testRunEndsWithItsLastJob", testRunEndsWithItsLastJob},
      {"testPublicationFailureIsLimitedAndSaid", testPublicationFailureIsLimitedAndSaid},
      {"testPublicationSurvivesAPassingFailure", testPublicationSurvivesAPassingFailure},
      {"testUnpublishedRunCanBeCancelled", testUnpublishedRunCanBeCancelled},
      {"testPublicationDoesNotHoldTheQueue", testPublicationDoesNotHoldTheQueue},
      {"testInterruptedRemovalLeavesNoPart", testInterruptedRemovalLeavesNoPart},
      {"testOneUnusableRunDoesNotStopRetention", testOneUnusableRunDoesNotStopRetention},
      {"testReleaseIsReplacedInOneStep", testReleaseIsReplacedInOneStep},
      {"testCancelEndsWhatNobodyRuns", testCancelEndsWhatNobodyRuns},
      {"testNothingIsWrittenWithoutAChange", testNothingIsWrittenWithoutAChange},
      {"testDamagedFilesAreSetAside", testDamagedFilesAreSetAside},
      {"testDamagedWorkflowFiles", testDamagedWorkflowFiles},
      {"testDamagedRunnerStaysOut", testDamagedRunnerStaysOut},
      {"testOrphansAreSettled", testOrphansAreSettled},
      {"testBundlesAreStoredOnce", testBundlesAreStoredOnce},
      {"testArtifactsOfARunInProgressStay", testArtifactsOfARunInProgressStay},
      {"testLatestGoodBuildIsProtected", testLatestGoodBuildIsProtected},
      {"testFinalStatesAreNoted", testFinalStatesAreNoted},
      {"testPushReplacesScheduledRun", testPushReplacesScheduledRun},
  });
}
