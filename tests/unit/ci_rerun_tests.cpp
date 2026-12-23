// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Running a finished run again: what is repeated, what is taken over, what may
// be published, and that all jobs of a run build the same sister commits.
#include <algorithm>

#include "ci_lab.hpp"
#include "ckgit/ci_rerun.hpp"

namespace {

using cilab::check;
using cilab::failureOf;
using cilab::kTwoJobs;
using cilab::Lab;
using ckgit::CiRerunScope;
using ckgit::CiRunStatus;
namespace fs = std::filesystem;
using Names = std::vector<std::string>;

ckgit::CiRerunRequest again(const std::string& run, CiRerunScope scope = CiRerunScope::kRun, const std::string& job = {}) {
  ckgit::CiRerunRequest request;
  request.project_name = "demo";
  request.run_id = run;
  request.scope = scope;
  request.job_name = job;
  return request;
}

ckgit::CiRerun rerun(const Lab& lab, const ckgit::CiRerunRequest& request) {
  return ckgit::rerunCi(lab.state, lab.repository(), request);
}

// Ends the run's claimable jobs: those named in `failing` fail.
void finishRun(const Lab& lab, const Names& failing = {}, const std::string& bytes = "built") {
  while (const auto claim = lab.claim()) {
    const bool fails = std::find(failing.begin(), failing.end(), claim->job.workflow_job) != failing.end();
    lab.finish(*claim, fails ? CiRunStatus::Failure : CiRunStatus::Success, bytes);
  }
}

Names reusedJobs(const ckgit::CiRerunPlan& plan) {
  Names names;
  for (const auto& reused : plan.reused) names.push_back(reused.job);
  return names;
}

// Three jobs in a row and one apart: `test` needs the artifact of `build`.
const char* kChain =
    "version: 2\n"
    "on: { branches: [main], tags: ['v*'] }\n"
    "jobs:\n"
    "  - name: build\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: program, paths: [out] }\n"
    "  - name: test\n    runs_on: [primary]\n    needs: [build]\n    needs_artifacts: [build]\n    steps:\n      - run: [make]\n"
    "    artifacts: { name: report, paths: [out] }\n"
    "  - name: lint\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: findings, paths: [out] }\n";

void testWholeRunAgain() {
  Lab lab;
  const auto commit = lab.commit(kTwoJobs);
  const auto first = lab.push(commit);
  check(failureOf([&] { rerun(lab, again(first)); }).find("active") != std::string::npos,
        "a run that is not over is not repeated");
  finishRun(lab);
  const auto second = rerun(lab, again(first));
  check(second.plan.jobs.empty() && second.plan.publishes && second.plan.original_run_id == first,
        "the whole run is repeated");
  check(lab.run(second.run_id).rerun_of == first && lab.run(lab.child(second.run_id, "mac")).rerun_of == first,
        "the new run names the one it repeats");
  finishRun(lab);
  const auto third = rerun(lab, again(second.run_id));
  check(lab.run(third.run_id).rerun_of == first, "a re-run of a re-run names the original");
  const auto chain = ckgit::listCiRerunChain(lab.state, "demo", second.run_id);
  check(chain.size() == 3 && chain[0].run_id == first && chain[1].run_id == second.run_id &&
            chain[2].run_id == third.run_id,
        "all of them are found from any one, oldest first");
  check(ckgit::listCiRerunChain(lab.state, "demo", "nothing").empty(), "an unknown run has none");
}

void testFailedJobsAgain() {
  Lab lab;
  const auto commit = lab.commit(kChain);
  lab.tag("v1", commit);
  const auto first = lab.push(commit, "refs/tags/v1");
  finishRun(lab, {"test"}, "first");
  check(lab.run(first).status == CiRunStatus::Failure && ckgit::loadReleases(lab.state, "demo").empty(),
        "the original failed and published nothing");
  const auto plan = ckgit::planCiRerun(lab.state, lab.repository(), again(first, CiRerunScope::kFailedJobs));
  check(plan.jobs == Names{"test"} && reusedJobs(plan) == Names{"build", "lint"} && plan.publishes,
        "only the failed job is repeated, the others are taken over");
  const auto second = rerun(lab, again(first, CiRerunScope::kFailedJobs));
  const auto claim = lab.claim();
  check(claim && claim->job.workflow_job == "test" && claim->job.needs.empty(), "it can start at once");
  check(claim->job.artifact_sources == std::vector{ckgit::CiJobRun{"build", lab.child(first, "build")}},
        "with the artifact the original built");
  lab.finish(*claim, CiRunStatus::Success, "second");
  const auto run = lab.run(second.run_id);
  check(run.status == CiRunStatus::Success && run.detail.find("2 taken over") != std::string::npos,
        "the run is complete with the earlier results: " + run.detail);
  const auto releases = ckgit::loadReleases(lab.state, "demo");
  check(releases.size() == 1 && releases[0].assets.size() == 3 &&
            ckgit::readCiReleaseAsset(lab.state, "demo", "v1", "program", 100) == "first" &&
            ckgit::readCiReleaseAsset(lab.state, "demo", "v1", "report", 100) == "second",
        "and publishes the release from both");
  check(failureOf([&] { rerun(lab, again(second.run_id, CiRerunScope::kFailedJobs)); }).find("no failed job") !=
            std::string::npos,
        "a successful run has nothing to repeat");
}

void testFailedJobsTakeTheirDependentsAlong() {
  Lab lab;
  const auto first = lab.push(lab.commit(kChain));
  finishRun(lab, {"build"});
  check(lab.run(lab.child(first, "test")).status == CiRunStatus::Skipped, "a job behind a failed one is skipped");
  auto second = rerun(lab, again(first, CiRerunScope::kFailedJobs));
  check(second.plan.jobs == Names{"build", "test"} && reusedJobs(second.plan) == Names{"lint"},
        "both run again, in order");
  auto claim = lab.claim();
  check(claim && claim->job.workflow_job == "build" && !lab.claim(), "the second waits for the first");
  lab.finish(*claim);
  claim = lab.claim();
  check(claim && claim->job.artifact_sources == std::vector{ckgit::CiJobRun{"build", lab.child(second.run_id, "build")}},
        "and takes its new artifact");
  lab.finish(*claim, CiRunStatus::Failure);
  check(lab.run(second.run_id).status == CiRunStatus::Failure, "the run fails with the job");
  // Repeated once more, the results of both earlier runs are taken over.
  second = rerun(lab, again(second.run_id, CiRerunScope::kFailedJobs));
  check(second.plan.jobs == Names{"test"} && reusedJobs(second.plan) == Names{"build", "lint"},
        "a re-run of a re-run takes over what it had taken over itself");
  finishRun(lab);
  check(lab.run(second.run_id).status == CiRunStatus::Success && lab.run(second.run_id).artifacts.size() == 3,
        "and is complete");
}

void testExpiredArtifactIsBuiltAgain() {
  Lab lab;
  const auto first = lab.push(lab.commit(kChain));
  finishRun(lab, {"test"});
  fs::remove_all(lab.runDirectory(lab.child(first, "build")) / "artifacts");
  const auto plan = ckgit::planCiRerun(lab.state, lab.repository(), again(first, CiRerunScope::kFailedJobs));
  check(plan.jobs == Names{"build", "test"}, "a needed artifact that has expired is built again");
  check(failureOf([&] { rerun(lab, again(first, CiRerunScope::kJob, "test")); }).find("no longer has") !=
            std::string::npos,
        "a re-run of only the job that needs it says so at once");
}

void testOneJobAgain() {
  Lab lab;
  const auto commit = lab.commit(kChain);
  lab.tag("v1", commit);
  const auto first = lab.push(commit, "refs/tags/v1");
  finishRun(lab, {}, "first");
  const auto created = ckgit::loadReleases(lab.state, "demo").at(0).assets.size();
  check(created == 3, "the original published a release");

  // `test` was built from the artifact of `build`: a new `build` does not go
  // with it, so this is no complete set.
  const auto part = rerun(lab, again(first, CiRerunScope::kJob, "build"));
  check(part.plan.jobs == Names{"build"} && reusedJobs(part.plan) == Names{"lint"} && !part.plan.publishes,
        "one job is repeated and the plan says it publishes nothing");
  finishRun(lab, {}, "changed");
  const auto run = lab.run(part.run_id);
  check(run.status == CiRunStatus::Success && run.detail.find("no release is published") != std::string::npos &&
            ckgit::readCiArtifact(lab.state, "demo", part.run_id, "program", 100) == "changed",
        "its artifact is kept: " + run.detail);
  check(ckgit::readCiReleaseAsset(lab.state, "demo", "v1", "program", 100) == "first", "the release is left alone");

  const auto last = rerun(lab, again(first, CiRerunScope::kJob, "test"));
  check(last.plan.publishes && reusedJobs(last.plan) == Names{"build", "lint"}, "nothing was built from the last job");
  finishRun(lab, {}, "new report");
  check(ckgit::readCiReleaseAsset(lab.state, "demo", "v1", "report", 100) == "new report" &&
            ckgit::readCiReleaseAsset(lab.state, "demo", "v1", "program", 100) == "first",
        "so its re-run publishes the complete set");
  check(failureOf([&] { rerun(lab, again(first, CiRerunScope::kJob, "deploy")); }).find("no job named") !=
            std::string::npos, "an unknown job is reported");
  check(failureOf([&] { rerun(lab, again(lab.child(first, "lint"))); }).find(first) != std::string::npos,
        "the run of a single job names the run it belongs to");
}

void testPagesOfReruns() {
  Lab lab;
  const std::string text =
      "version: 2\non: { branches: [main] }\npages: { path: public, job: docs }\njobs:\n"
      "  - name: docs\n    runs_on: [primary]\n    steps:\n      - run: [make]\n"
      "  - name: check\n    runs_on: [primary]\n    steps:\n      - run: [make]\n";
  const auto old = lab.push(lab.commit(text));
  finishRun(lab, {"check"}, "old site");
  check(!ckgit::currentPagesVersion(lab.pages, "demo"), "a failed run publishes no site");
  const auto one = rerun(lab, again(old, CiRerunScope::kJob, "check"));
  finishRun(lab);
  check(!one.plan.publishes && lab.run(one.run_id).status == CiRunStatus::Success &&
            !ckgit::currentPagesVersion(lab.pages, "demo"),
        "a job that does not build the site cannot publish it");
  const auto failed = rerun(lab, again(old, CiRerunScope::kFailedJobs));
  check(failed.plan.jobs == Names{"docs", "check"}, "the site is not kept, so its job runs again");
  finishRun(lab, {}, "repaired site");
  check(ckgit::currentPagesVersion(lab.pages, "demo") == failed.run_id, "and the site is published");

  const auto newer = lab.push(lab.commit(text + "\n"));
  finishRun(lab, {}, "newer site");
  check(ckgit::currentPagesVersion(lab.pages, "demo") == newer, "a later push follows a re-run of an earlier one");
  const auto late = rerun(lab, again(old));
  finishRun(lab, {}, "old site again");
  check(lab.run(late.run_id).status == CiRunStatus::Success &&
            lab.run(late.run_id).detail.find("newer Pages site") != std::string::npos &&
            ckgit::currentPagesVersion(lab.pages, "demo") == newer,
        "a re-run of an old run does not replace a newer site: " + lab.run(late.run_id).detail);
  const auto renewed = rerun(lab, again(newer));
  finishRun(lab, {}, "newer site, built again");
  check(ckgit::currentPagesVersion(lab.pages, "demo") == renewed.run_id, "a re-run of the newest run does");
}

void testReleasesOfReruns() {
  Lab lab;
  for (const bool workflow : {false, true}) {
    const std::string tag = workflow ? "v2" : "v1";
    const auto commit = lab.commit(workflow ? kTwoJobs :
        "version: 1\non: { branches: [main], tags: ['v*'] }\njobs:\n  - name: build\n    steps:\n      - run: [make]\n"
        "    artifacts: { name: linux-package, paths: [out] }\n");
    lab.tag(tag, commit);
    const auto good = lab.push(commit, "refs/tags/" + tag);
    finishRun(lab, {}, "good");
    const auto asset = [&] { return ckgit::readCiReleaseAsset(lab.state, "demo", tag, "linux-package", 100); };
    check(asset() == "good", "the tag has a release");
    const auto failing = rerun(lab, again(good));
    while (const auto claim = lab.claim()) lab.finish(*claim, CiRunStatus::Failure);
    check(lab.run(failing.run_id).status == CiRunStatus::Failure && asset() == "good",
          "a failed re-run leaves the release alone");
    const auto cancelled = rerun(lab, again(good));
    ckgit::cancelCiRun(lab.state, "demo", cancelled.run_id);
    lab.recover();
    check(lab.run(cancelled.run_id).status == CiRunStatus::Cancelled && asset() == "good", "so does a cancelled one");
    rerun(lab, again(good));
    finishRun(lab, {}, "better");
    check(asset() == "better", "a successful one replaces it");
    check(ckgit::loadReleases(lab.state, "demo").size() == (workflow ? 2u : 1u), "in place");

    // The tag moves on. Its release belongs to another commit now.
    const auto moved = lab.commit(std::string(workflow ? kTwoJobs :
        "version: 1\non: { branches: [main], tags: ['v*'] }\njobs:\n  - name: build\n    steps:\n      - run: [make]\n"
        "    artifacts: { name: linux-package, paths: [out] }\n") + "# " + tag + "\n");
    lab.tag(tag, moved);
    const auto stale = rerun(lab, again(good));
    finishRun(lab, {}, "stale");
    check(asset() == "better" && lab.run(stale.run_id).status == CiRunStatus::Success &&
              lab.run(stale.run_id).detail.find("no longer points") != std::string::npos,
          "a re-run of the commit a tag has left does not become its release");
    lab.push(moved, "refs/tags/" + tag);
    while (const auto claim = lab.claim()) lab.finish(*claim, CiRunStatus::Failure);
    check(!asset(), "when the tag's own commit fails to build, the release of the commit it left goes");
    lab.push(moved, "refs/tags/" + tag);
    finishRun(lab, {}, "moved");
    check(asset() == "moved", "and a successful build publishes the new one");
  }
}

// All jobs of a run, and all attempts, build the sister commits it was queued
// with.
void testSistersAreFixedWhenQueued() {
  Lab lab;
  const auto library = lab.commit("one", "library", "main", "file");
  const std::string text = std::string("version: 2\nsisters: [library]\n") +
                           "on: { branches: [main] }\njobs:\n"
                           "  - name: first\n    runs_on: [primary]\n    steps:\n      - run: [make]\n"
                           "  - name: second\n    runs_on: [primary]\n    needs: [first]\n    steps:\n      - run: [make]\n";
  const auto commit = lab.commit(text);
  const auto id = lab.push(commit);
  const auto sisterOf = [&](const ckgit::CiJobRequest& job) {
    const auto preparation = ckgit::prepareCiJob(lab.repository(), job);
    check(preparation.prepared.has_value(), "the job can be prepared: " + preparation.detail);
    return preparation.prepared->sisters.at(0).commit;
  };
  auto claim = lab.claim();
  check(sisterOf(claim->job) == library, "the first job builds the sister's commit");
  lab.commit("two", "library", "main", "file");
  check(ckgit::abandonCiJob(lab.state, claim->job.job_id, claim->lease.token, "primary"), "the job is given back");
  claim = lab.claim();
  check(claim->job.attempt == 2 && sisterOf(claim->job) == library, "so does its next attempt after a push there");
  lab.finish(*claim);
  // The sister's branch is gone: neither the next job nor publication needs it.
  Lab::git(lab.repository("library"), {"update-ref", "-d", "refs/heads/main"});
  claim = lab.claim();
  check(claim && sisterOf(claim->job) == library, "and so does the next job after its branch was deleted");
  lab.finish(*claim, CiRunStatus::Failure);
  check(lab.run(id).status == CiRunStatus::Failure, "the run ends like any other");
  const auto part = rerun(lab, again(id, CiRerunScope::kFailedJobs));
  claim = lab.claim();
  check(part.plan.jobs == Names{"second"} && claim && sisterOf(claim->job) == library,
        "a re-run of its failed jobs builds the same commit, too");
  lab.finish(*claim);

  // A run queued by a version that did not record them resolves its own, and
  // cannot lend its results.
  const auto two = lab.commit("three", "library", "main", "file");
  auto parent = lab.request(commit);
  std::vector<ckgit::CiJobRequest> children;
  for (const char* name : {"first", "second"}) {
    auto child = parent;
    child.job_id = ckgit::generateCiId();
    child.parent_run_id = parent.job_id;
    child.workflow_job = name;
    if (!children.empty()) child.needs = {children.front().job_id};
    children.push_back(child);
  }
  ckgit::enqueueCiWorkflowJobs(lab.state, parent, children);
  claim = lab.claim();
  check(claim && claim->job.sisters.empty() && sisterOf(claim->job) == two, "an old queue entry still works");
  lab.finish(*claim);
  lab.finish(*lab.claim(), CiRunStatus::Failure);
  lab.recover();
  check(failureOf([&] { rerun(lab, again(parent.job_id, CiRerunScope::kFailedJobs)); }).find("sister commits") !=
            std::string::npos,
        "its results are not combined with new ones");
}

// Publishing needs nothing that may have changed since the run was queued.
void testPublicationNeedsNoTriggerAndNoSister() {
  Lab lab;
  lab.commit("one", "library", "main", "file");
  const std::string text = std::string("version: 2\nsisters: [library]\non: { branches: [topic] }\njobs:\n") +
                           "  - name: build\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: out, paths: [out] }\n";
  const auto id = lab.push(lab.commit(text, "demo", "topic"), "refs/heads/topic");
  const auto claim = lab.claim();
  check(claim.has_value(), "the job starts");
  lab.finish(*claim, CiRunStatus::Success, "bytes", false);
  fs::remove_all(lab.repository("library"));
  lab.recover();
  check(lab.run(id).status == CiRunStatus::Success && lab.run(id).artifacts.size() == 1,
        "the results are published although the sister is gone");
}

void testTooLargeArtifactSaysWhichLimit() {
  Lab lab;
  const auto id = lab.push(lab.commit("version: 2\non: { branches: [main] }\njobs:\n  - name: build\n    runs_on: [primary]\n"
                                      "    steps:\n      - run: [make]\n    artifacts: { name: out, paths: [out] }\n"));
  const auto claim = lab.claim();
  check(claim.has_value(), "the job starts");
  lab.finish(*claim, CiRunStatus::Success, "bytes", false);
  auto policy = lab.policy();
  policy.artifact_max_bytes = 4;
  ckgit::finalizeCiParentForChild(policy, claim->job);
  const auto run = lab.run(id);
  check(run.status == CiRunStatus::Success && run.artifacts.size() == 1 && run.artifacts.front().bytes == 0 &&
            run.artifacts.front().note == "not kept: it has 5 B, and ci_artifact_max_bytes allows 4 B",
        "a job's artifact that is too large for the run says so: " + (run.artifacts.empty() ? "" : run.artifacts.front().note));
}

void testEarlierResultsAreKeptForARerun() {
  Lab lab;
  const auto first = lab.push(lab.commit(kChain));
  finishRun(lab, {"test"});
  const auto second = rerun(lab, again(first, CiRerunScope::kFailedJobs));
  ckgit::CiArtifactSweepOptions sweep;
  sweep.runs_keep = 1;
  sweep.now_epoch_seconds = 4000000000;
  ckgit::sweepCiArtifacts(lab.state, sweep);
  ckgit::CiPruneOptions prune;
  prune.keep_runs = 0;
  ckgit::pruneCiRuns(lab.state, "demo", prune);
  finishRun(lab);
  check(lab.run(second.run_id).status == CiRunStatus::Success && lab.run(second.run_id).artifacts.size() == 3,
        "retention leaves the results a waiting re-run stands on");
}

}  // namespace

void testCiRerun() {
  cilab::runTests({
      {"testWholeRunAgain", testWholeRunAgain},
      {"testFailedJobsAgain", testFailedJobsAgain},
      {"testFailedJobsTakeTheirDependentsAlong", testFailedJobsTakeTheirDependentsAlong},
      {"testExpiredArtifactIsBuiltAgain", testExpiredArtifactIsBuiltAgain},
      {"testOneJobAgain", testOneJobAgain},
      {"testPagesOfReruns", testPagesOfReruns},
      {"testReleasesOfReruns", testReleasesOfReruns},
      {"testSistersAreFixedWhenQueued", testSistersAreFixedWhenQueued},
      {"testPublicationNeedsNoTriggerAndNoSister", testPublicationNeedsNoTriggerAndNoSister},
      {"testTooLargeArtifactSaysWhichLimit", testTooLargeArtifactSaysWhichLimit},
      {"testEarlierResultsAreKeptForARerun", testEarlierResultsAreKeptForARerun},
  });
}
