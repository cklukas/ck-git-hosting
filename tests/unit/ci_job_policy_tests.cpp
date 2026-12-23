// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What a workflow says about how its jobs run: `timeout_minutes`, `when:` on
// steps and artifacts, and what becomes of a step that leaves processes behind.

#include "ckgit/ci_results.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/process.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci job policy: " + message);
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

const std::string kSteps = "    steps:\n      - run: [true]\n";

std::string refusal(const std::string& content) {
  try {
    ckgit::parseCiWorkflow(content);
  } catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

void testTimeoutGrammar() {
  const auto workflow = ckgit::parseCiWorkflow(
      "version: 1\njobs:\n  - name: a\n    timeout_minutes: 30\n    steps:\n"
      "      - run: [true]\n        timeout_minutes: 5\n      - run: [true]\n");
  require(workflow.jobs[0].timeout_minutes == 30 && workflow.jobs[0].steps[0].timeout_minutes == 5 &&
              workflow.jobs[0].steps[1].timeout_minutes == 0,
          "timeout_minutes on a job and a step");
  const auto graph = ckgit::parseCiWorkflow("version: 2\njobs:\n  - name: a\n    runs_on: linux\n    timeout_minutes: 1440\n" + kSteps);
  require(graph.jobs[0].timeout_minutes == 1440, "timeout_minutes in version 2");
  for (const char* value : {"0", "-1", "1441", "5.5", "five", "''", "[5]", "99999999999999999999"}) {
    const std::string line = std::string("timeout_minutes: ") + value + "\n";
    require(contains(refusal("version: 1\njobs:\n  - name: a\n    " + line + kSteps), "timeout_minutes"),
            std::string("a job's timeout_minutes: ") + value + " is refused by name");
    require(contains(refusal("version: 1\njobs:\n  - name: a\n" + kSteps + "        " + line), "timeout_minutes"),
            std::string("a step's timeout_minutes: ") + value + " is refused by name");
  }
}

void testArtifactConditionGrammar() {
  const auto with = [](const std::string& when) {
    return "version: 1\njobs:\n  - name: a\n" + kSteps + "    artifacts:\n      name: out\n      paths: [out]\n" + when;
  };
  using Condition = ckgit::CiStepCondition;
  const std::vector<std::pair<std::string, Condition>> values = {
      {"", Condition::OnSuccess}, {"      when: on_success\n", Condition::OnSuccess},
      {"      when: on_failure\n", Condition::OnFailure}, {"      when: always\n", Condition::Always}};
  for (const auto& [text, expected] : values) {
    require(ckgit::parseCiWorkflow(with(text)).jobs[0].artifact->condition == expected, "artifacts.when:" + text);
  }
  require(contains(refusal(with("      when: sometimes\n")), "artifact condition"), "an unknown artifacts.when is refused");
  const std::string needing =
      "version: 2\njobs:\n  - name: a\n    runs_on: linux\n" + kSteps +
      "    artifacts:\n      name: out\n      paths: [out]\n      when: WHEN\n"
      "  - name: b\n    runs_on: linux\n    needs: [a]\n    needs_artifacts: [a]\n" + kSteps;
  const auto when = [&needing](const char* value) {
    auto text = needing;
    return text.replace(text.find("WHEN"), 4, value);
  };
  require(refusal(when("always")).empty() && contains(refusal(when("on_failure")), "on_failure"),
          "a job cannot need an artifact that only a failure leaves");
}

void testJobClock() {
  using std::chrono::seconds;
  ckgit::CiJob job;
  job.name = "build";
  job.steps.resize(2);
  const ckgit::CiJobClock::Clock::time_point start{};
  ckgit::CiJobClock plain(job, 1800);
  require(plain.limitFor(job.steps[0], start) == 1800 && plain.description() == "its 1800s budget", "the runner's limit");
  job.steps[1].timeout_minutes = 5;
  require(plain.limitFor(job.steps[1], start) == 300 && plain.description() == "its timeout_minutes: 5", "a step's limit");
  job.steps[1].timeout_minutes = 60;
  require(plain.limitFor(job.steps[1], start) == 1800 && plain.description() == "its 1800s budget",
          "a workflow cannot raise the runner's limit");
  job.timeout_minutes = 20;
  ckgit::CiJobClock clock(job, 1800);
  require(clock.limitFor(job.steps[0], start) == 1200 && clock.description() == "the timeout_minutes: 20 of job 'build'",
          "a job's limit");
  require(clock.limitFor(job.steps[1], start + seconds(1100)) == 100, "what is left of the job's limit");
  require(clock.limitFor(job.steps[1], start + seconds(1200)) == 0 && clock.limitFor(job.steps[1], start + seconds(5000)) == 0,
          "nothing left");
}

void testStepOrder() {
  auto workflow = ckgit::parseCiWorkflow(
      "version: 1\njobs:\n  - name: a\n    steps:\n      - name: one\n        run: [true]\n"
      "      - name: two\n        run: [true]\n      - name: collect\n        run: [true]\n        when: on_failure\n"
      "      - name: clean\n        run: [true]\n        when: always\n"
      "  - name: b\n    steps:\n      - name: three\n        run: [true]\n");
  const auto names = [&workflow](const std::string& failing) {
    std::string order;
    ckgit::CiStepOrder steps(workflow);
    while (steps.step() != nullptr) {
      order += steps.job()->name + "." + steps.step()->name + " ";
      steps.ended(contains(failing, steps.step()->name));
    }
    return order + (steps.succeeded() ? "ok" : "failed");
  };
  require(names("") == "a.one a.two a.clean b.three ok", "without a failure: " + names(""));
  require(names("one") == "a.one a.collect a.clean failed", "after a failure: " + names("one"));
  require(names("clean") == "a.one a.two a.clean failed", "a failing last step: " + names("clean"));
  require(names("three") == "a.one a.two a.clean b.three failed", "a failing last job: " + names("three"));
  ckgit::CiStepOrder order(workflow);
  require(!order.outcome(0), "a job has no outcome before its steps have run");
  order.ended(false); order.ended(false); order.ended(false);
  require(order.outcome(0) == false && !order.outcome(1) && !order.succeeded(), "the first job succeeded");
  order.ended(true);
  require(order.outcome(0) == false && order.outcome(1) == true && !order.succeeded(), "the second failed");
}

struct PolicyFixture {
  PolicyFixture() {
    const char* configured = std::getenv("TMPDIR");
    require(configured != nullptr && *configured != '\0', "TMPDIR must be explicitly selected");
    std::string pattern = (std::filesystem::path(configured) / "ckgit-ci-policy-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "could not create the fixture");
    root = pattern;
    for (const char* name : {"repo/.ckgit", "state", "build"}) std::filesystem::create_directories(root / name);
    std::filesystem::permissions(root / "state", std::filesystem::perms::owner_all);
    git({"init", "-q", "-b", "main"});
  }
  ~PolicyFixture() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
  std::string git(std::vector<std::string> arguments) const {
    std::vector<std::string> argv = {"git", "-C", (root / "repo").string(), "-c", "user.email=t@example.invalid", "-c", "user.name=Test"};
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    const auto result = ckgit::runProcess(argv, std::chrono::seconds(20));
    require(result.exit_code == 0, "git failed: " + result.output);
    return result.output.substr(0, result.output.find('\n'));
  }
  ckgit::CiRunRecord run(const std::string& steps, const std::string& ref = "refs/heads/main", bool require_sandbox = false,
                         ckgit::CiSandboxReport* report = nullptr) {
    std::ofstream(root / "repo/.ckgit/ci.yml") << "version: 1\njobs:\n  - name: build\n" << steps;
    git({"add", "-A"});
    git({"commit", "-q", "--allow-empty", "-m", "x"});
    ckgit::CiRunnerOptions options;
    options.repository = root / "repo/.git";
    options.commit_id = git({"rev-parse", "HEAD"});
    options.project_name = "demo";
    options.ref = ref;
    options.state_root = root / "state";
    options.build_root = root / "build";
    options.timeout_seconds = 60;
    options.require_sandbox = require_sandbox;
    return ckgit::runCiWorkflow(options, report);
  }
  std::string log(const ckgit::CiRunRecord& record, std::size_t step) const {
    std::ifstream in(root / "state/ci/runs/demo" / record.run_id / "steps" / (std::to_string(step) + ".log"), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }
  std::filesystem::path root;
};

void testBackgroundProcessIsNoted() {
  PolicyFixture fixture;
  // Waiting for the background process would take the step over its limit and
  // end the run as a time-out, on a busy machine as well.
  const auto record = fixture.run("    steps:\n      - name: serve\n        run: sleep 3000 & echo finished\n");
  require(record.status == ckgit::CiRunStatus::Success,
          "a step that leaves a background process succeeds: " + record.detail);
  require(contains(record.detail, "serve") && contains(record.detail, "background"), "the run says so: " + record.detail);
  require(contains(fixture.log(record, 0), "finished\n") && contains(fixture.log(record, 0), "background"),
          "the log says so: " + fixture.log(record, 0));
}

void testFailedJobKeepsArtifact() {
  PolicyFixture fixture;
  const std::string failing =
      "    steps:\n      - run: mkdir out && echo diagnosis >out/log && exit 7\n"
      "    artifacts:\n      name: report\n      paths: [out]\n";
  auto record = fixture.run(failing);
  require(record.status == ckgit::CiRunStatus::Failure && record.artifacts.empty(), "by default a failed job leaves no artifact");
  for (const char* when : {"on_failure", "always"}) {
    record = fixture.run(failing + "      when: " + when + "\n");
    require(record.status == ckgit::CiRunStatus::Failure && contains(record.detail, "exited 7") && record.artifacts.size() == 1 &&
                record.artifacts[0].bytes > 0,
            std::string("a failed job leaves its artifact with when: ") + when + ": " + record.detail);
    require(std::filesystem::exists(fixture.root / "state/ci/runs/demo" / record.run_id / "artifacts/report.tar"),
            "and it is stored with the run");
  }
  const std::string passing = "    steps:\n      - run: mkdir out && echo x >out/log\n"
                              "    artifacts:\n      name: report\n      paths: [out]\n";
  record = fixture.run(passing + "      when: on_failure\n");
  require(record.status == ckgit::CiRunStatus::Success && record.artifacts.empty(), "a job that passed leaves none with on_failure");
  record = fixture.run(passing + "      when: always\n");
  require(record.status == ckgit::CiRunStatus::Success && record.artifacts.size() == 1, "but one with always");

  // The artifact of a failed tag build is no release asset.
  record = fixture.run(failing + "      when: always\n", "refs/tags/v1");
  require(record.status == ckgit::CiRunStatus::Failure && record.artifacts.size() == 1, "a failed tag build: " + record.detail);
  require(!std::filesystem::exists(fixture.root / "state/releases/demo/v1") &&
              std::filesystem::exists(fixture.root / "state/ci/runs/demo" / record.run_id / "artifacts/report.tar"),
          "a failed tag build publishes no release");
}

// The same for a workflow whose jobs run on several runners: the server takes a
// failed job's artifact when the workflow keeps it for that, lists it with the
// whole run, and never puts it into the tag's release.
void testServerKeepsFailedJobsArtifacts() {
  using Status = ckgit::CiRunStatus;
  for (const bool tag : {false, true}) {
    PolicyFixture fixture;
    ckgit::CiCommitPolicy policy;
    policy.state_root = fixture.root / "state";
    ckgit::CiPreparedJob parent;
    parent.job.job_id = ckgit::generateCiId();
    parent.job.project_name = "demo";
    parent.job.ref = tag ? "refs/tags/v1" : "refs/heads/main";
    parent.job.commit_id = std::string(40, 'a');
    parent.job.client_id = "mac";
    parent.is_release = tag;
    if (tag) parent.release_tag = "v1";
    const auto job = [](const std::string& name, const std::string& when, const std::string& extra = "") {
      return "  - name: " + name + "\n    runs_on: linux\n" + extra + kSteps + "    artifacts: {name: " + name +
             "-out, paths: [out], when: " + when + "}\n";
    };
    parent.workflow = ckgit::parseCiWorkflow("version: 2\njobs:\n" + job("pack", "on_success") +
                                             job("quiet", "on_failure") + job("fuzz", "always", "    optional: true\n") +
                                             job("early", "always", "    optional: true\n"));
    std::vector<ckgit::CiPreparedJob> children;
    std::vector<ckgit::CiJobRequest> requests;
    for (const auto& declared : parent.workflow.jobs) {
      auto child = parent;
      do child.job.job_id = ckgit::generateCiId();
      while (!(parent.job.job_id < child.job.job_id));
      child.job.parent_run_id = parent.job.job_id;
      child.job.workflow_job = declared.name;
      child.job.runs_on = declared.runs_on;
      child.job.optional = declared.optional;
      child.workflow = ckgit::selectCiWorkflowJob(parent.workflow, declared.name);
      requests.push_back(child.job);
      children.push_back(std::move(child));
    }
    ckgit::enqueueCiWorkflowJobs(policy.state_root, parent.job, requests);
    const auto finish = [&](std::size_t index, Status status, bool with_output, bool as_release) {
      const auto& child = children[index];
      const std::string name = child.job.workflow_job + "-out";
      std::vector<ckgit::CiDeclaredOutput> outputs;
      if (with_output) {
        ckgit::appendCiStagedUpload(policy.state_root, "demo", child.job.job_id,
                                    as_release ? ckgit::CiUploadKind::kAsset : ckgit::CiUploadKind::kArtifact, name,
                                    name.size(), ckgit::sha256Hex(name), 0, name, 1024);
        outputs.push_back({name, as_release, 0, ""});
      }
      ckgit::CiRunRecord record;
      record.run_id = child.job.job_id;
      record.project_name = "demo";
      record.ref = child.job.ref;
      record.commit_id = child.job.commit_id;
      record.status = status;
      return ckgit::commitCiRun(policy, child, record, outputs);
    };
    finish(0, Status::Success, true, tag);
    finish(1, Status::Success, false, false);
    const auto fuzz = finish(2, Status::Failure, true, false);
    require(fuzz.artifacts.size() == 1 && fuzz.artifacts[0].note.empty() && fuzz.artifacts[0].bytes != 0,
            "the server stores a failed job's artifact");
    finish(3, Status::Timeout, false, false);
    const auto run = ckgit::finalizeCiWorkflowResults(policy, parent);
    require(run && run->status == Status::Success, "optional failures leave the run a success: " + (run ? run->detail : "none"));
    std::string listed;
    for (const auto& artifact : run->artifacts) listed += artifact.name + (artifact.note.empty() ? " " : "! ");
    require(contains(listed, "pack-out ") && contains(listed, "fuzz-out ") && !contains(listed, "quiet") && !contains(listed, "early") &&
                !contains(listed, "!"),
            "the run lists what its jobs kept: " + listed);
    const auto releases = ckgit::loadReleases(policy.state_root, "demo");
    require(releases.size() == (tag ? 1u : 0u), "a tag build publishes a release");
    if (tag) require(releases[0].assets.size() == 1 && releases[0].assets[0].name == "pack-out", "only of jobs that passed");
    // A failed job's output that the workflow does not keep, or that is
    // reported as a release asset, is left out.
    for (const bool as_release : {false, true}) {
      auto child = children[as_release ? 2 : 0];
      child.job.parent_run_id = ckgit::generateCiId();  // not the run that is finished
      child.job.job_id = ckgit::generateCiId();
      const std::string name = child.job.workflow_job + "-out";
      ckgit::appendCiStagedUpload(policy.state_root, "demo", child.job.job_id,
                                  as_release ? ckgit::CiUploadKind::kAsset : ckgit::CiUploadKind::kArtifact, name,
                                  name.size(), ckgit::sha256Hex(name), 0, name, 1024);
      ckgit::CiRunRecord record;
      record.run_id = child.job.job_id;
      record.project_name = "demo";
      record.ref = child.job.ref;
      record.commit_id = child.job.commit_id;
      record.status = Status::Failure;
      const auto stored = ckgit::commitCiRun(policy, child, record, {{name, as_release, 0, ""}});
      require(stored.status == Status::Failure && stored.artifacts.empty(),
              as_release ? "a failed job leaves no release asset" : "an artifact kept on success only is left out");
    }
  }
}

void testMissingSandboxIsAnError() {
  PolicyFixture fixture;
  std::string failure;
  const bool available = ckgit::ciSandboxAvailable(&failure);
  require(available == failure.empty(), "a missing sandbox says what is missing");
  const std::string step = "    steps:\n      - run: [\"true\"]\n";
  ckgit::CiSandboxReport report;
  auto record = fixture.run(step, "refs/heads/main", true, &report);
  require(report.probed && report.namespaces_available == available && report.failure == failure,
          "a run reports the sandbox it had: " + report.failure);
  if (available) {
    require(record.status == ckgit::CiRunStatus::Success, "a run in the sandbox: " + record.detail);
    return;
  }
  require(record.status == ckgit::CiRunStatus::Error && record.steps.empty() && contains(record.detail, failure),
          "without the sandbox no step runs where it is required: " + record.detail);
  record = fixture.run(step, "refs/heads/main", false, &report);
  require(record.status == ckgit::CiRunStatus::Success && report.failure == failure, "and does where it is not: " + record.detail);
}

}  // namespace

void testCiJobPolicy() {
  testTimeoutGrammar();
  testArtifactConditionGrammar();
  testJobClock();
  testStepOrder();
  testBackgroundProcessIsNoted();
  testFailedJobKeepsArtifact();
  testServerKeepsFailedJobsArtifacts();
  testMissingSandboxIsAnError();
}
