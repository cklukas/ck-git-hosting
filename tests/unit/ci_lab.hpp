// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// A server's CI on disk in miniature: hosted repositories, a state root and a
// Pages root, plus a runner that executes nothing and reports what the test
// tells it to.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "ckgit/ci_results.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/process.hpp"

namespace cilab {

namespace fs = std::filesystem;

inline void check(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci: " + message);
}

inline std::string readAll(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

inline void writePrivate(const fs::path& file, const std::string& content) {
  std::ofstream(file, std::ios::binary | std::ios::trunc) << content;
  check(::chmod(file.c_str(), 0600) == 0, "could not make a test file private");
}

inline ino_t inodeOf(const fs::path& file) {
  struct stat status {};
  check(::stat(file.c_str(), &status) == 0, "no such file: " + file.string());
  return status.st_ino;
}

template <typename Action>
std::string failureOf(Action action) {
  try {
    action();
  } catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

// Runs every test, also after one has failed, and then names those that did.
inline void runTests(std::initializer_list<std::pair<const char*, void (*)()>> tests) {
  std::string failed;
  for (const auto& [name, test] : tests) {
    try {
      test();
    } catch (const std::exception& error) {
      failed += std::string(failed.empty() ? "" : "\n  ") + name + ": " + error.what();
    }
  }
  if (!failed.empty()) throw std::runtime_error(failed);
}

class Lab {
 public:
  Lab() {
    const char* configured = std::getenv("TMPDIR");
    check(configured && *configured, "TMPDIR must be explicitly selected");
    std::string pattern = (fs::path(configured) / "ckgit-ci-lab-XXXXXX").string();
    check(::mkdtemp(pattern.data()) != nullptr, "could not create a fixture");
    root = pattern;
    state = root / "state";
    repositories = root / "git";
    pages = root / "pages";
    for (const auto& directory : {state, repositories, pages}) fs::create_directory(directory);
    check(::chmod(state.c_str(), 0700) == 0, "could not make the state root private");
  }
  ~Lab() {
    std::error_code ignored;
    fs::remove_all(root, ignored);
  }
  Lab(const Lab&) = delete;
  Lab& operator=(const Lab&) = delete;

  static std::string git(const fs::path& directory, std::vector<std::string> arguments) {
    std::vector<std::string> command{"git", "-C", directory.string(), "-c", "user.name=Test",
                                     "-c", "user.email=t@example.invalid"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto result = ckgit::runProcess(command, ckgit::kProcessTimeout);
    check(result.exit_code == 0 && !result.timed_out, "test git " + (result.timed_out ? "took too long: " : "failed with " + std::to_string(result.exit_code) + ": ") + result.output);
    return result.output.substr(0, result.output.find('\n'));
  }

  fs::path repository(const std::string& project = "demo") const { return repositories / (project + ".git"); }

  // Commits `text` as the project's workflow (or as `file`) on `branch` and
  // pushes it; creates the project on first use.
  std::string commit(const std::string& text, const std::string& project = "demo", const std::string& branch = "main",
                     const std::string& file = ".ckgit/ci.yml") {
    const auto work = root / ("work-" + project);
    if (!fs::exists(work)) {
      fs::create_directory(work);
      git(root, {"init", "-q", "--bare", "--initial-branch=main", repository(project).string()});
      git(work, {"init", "-q", "--initial-branch=main"});
      git(work, {"remote", "add", "origin", repository(project).string()});
      ckgit::setProjectCiEnabled(state, project, true);
    }
    git(work, {"checkout", "-q", "-B", branch});
    fs::create_directories((work / file).parent_path());
    std::ofstream(work / file) << text;
    git(work, {"add", "-A"});
    git(work, {"commit", "-q", "--allow-empty", "-m", "change"});
    git(work, {"push", "-q", "-f", "origin", branch});
    return git(work, {"rev-parse", "HEAD"});
  }
  void tag(const std::string& name, const std::string& commit_id, const std::string& project = "demo") {
    git(repository(project), {"tag", "-f", name, commit_id});
  }

  ckgit::CiJobRequest request(const std::string& commit_id, const std::string& ref = "refs/heads/main",
                              const std::string& project = "demo") const {
    ckgit::CiJobRequest job;
    job.job_id = ckgit::nextCiId(state);
    job.project_name = project;
    job.ref = ref;
    job.commit_id = commit_id;
    job.client_id = "tester";
    job.queued_epoch_seconds = 1790000000;
    job.auto_cancel = false;
    return job;
  }
  // Queues the commit's workflow as a push would and returns the run id.
  std::string push(const std::string& commit_id, const std::string& ref = "refs/heads/main",
                   const std::string& project = "demo", bool auto_cancel = false) const {
    auto job = request(commit_id, ref, project);
    job.auto_cancel = auto_cancel;
    ckgit::enqueueCiWorkflow(state, repository(project), job);
    return job.job_id;
  }

  ckgit::CiCommitPolicy policy(const std::string& project = "demo") const {
    ckgit::CiCommitPolicy result;
    result.state_root = state;
    result.repository = repository(project);
    result.pages_root = pages;
    return result;
  }

  std::optional<ckgit::CiClaim> claim(const std::string& runner = "primary",
                                      const std::vector<std::string>& labels = {}, bool artifacts = true) const {
    ckgit::CiClaimOptions options;
    options.runner = runner;
    options.labels = labels;
    options.protocol_version = 3;
    options.artifact_fetch = artifacts;
    return ckgit::claimCiJob(state, options);
  }

  // Ends a claimed job the way a runner does. A successful job delivers its
  // declared artifact (its content is `bytes`) and Pages site.
  ckgit::CiRunRecord finish(const ckgit::CiClaim& claim, ckgit::CiRunStatus status = ckgit::CiRunStatus::Success,
                            const std::string& bytes = "built", bool publish = true) const {
    const auto& job = claim.job;
    const auto preparation = ckgit::prepareCiJob(repository(job.project_name), job);
    if (!preparation.prepared) {
      const auto stored = ckgit::recordCiOutcome(state, job, preparation.status, preparation.detail);
      ckgit::releaseCiClaim(state, job.job_id, claim.lease.token);
      return stored;
    }
    const auto& prepared = *preparation.prepared;
    ckgit::CiRunRecord record = runningRecord(claim);
    record.status = status;
    record.detail = status == ckgit::CiRunStatus::Success ? "all steps passed" : "step 1 failed";
    record.finished_epoch_seconds = record.started_epoch_seconds + 60;
    std::vector<ckgit::CiDeclaredOutput> outputs;
    std::optional<fs::path> site;
    const bool failed = status == ckgit::CiRunStatus::Failure || status == ckgit::CiRunStatus::Timeout;
    if (failed || status == ckgit::CiRunStatus::Success) {
      for (const auto& declared : prepared.workflow.jobs) {
        if (!declared.artifact || !ckgit::ciConditionHolds(declared.artifact->condition, failed)) continue;
        const bool release = prepared.is_release && !failed;
        const auto kind = release ? ckgit::CiUploadKind::kAsset : ckgit::CiUploadKind::kArtifact;
        ckgit::appendCiStagedUpload(state, job.project_name, job.job_id, kind, declared.artifact->name, bytes.size(),
                                    ckgit::sha256Hex(bytes), 0, bytes, 1u << 20);
        outputs.push_back({declared.artifact->name, release, declared.artifact->retention_days, ""});
      }
      if (!failed && prepared.workflow.pages_path && prepared.is_default_branch) {
        site = root / ("site-" + job.job_id);
        fs::create_directory(*site);
        std::ofstream(*site / "index.html") << bytes;
      }
    }
    const auto stored = ckgit::commitCiRun(policy(job.project_name), prepared, record, outputs, site);
    if (publish) ckgit::finalizeCiParentForChild(policy(job.project_name), job);
    ckgit::releaseCiClaim(state, job.job_id, claim.lease.token);
    return stored;
  }
  // Runs everything that can be claimed now to its end.
  void finishAll() const {
    while (const auto job = claim()) finish(*job);
  }

  ckgit::CiRunRecord runningRecord(const ckgit::CiClaim& claim) const {
    ckgit::CiRunRecord record;
    record.run_id = claim.job.job_id;
    record.parent_run_id = claim.job.parent_run_id;
    record.workflow_job = claim.job.workflow_job;
    record.project_name = claim.job.project_name;
    record.ref = claim.job.ref;
    record.commit_id = claim.job.commit_id;
    record.attempt = claim.job.attempt;
    record.runner = claim.lease.runner;
    record.status = ckgit::CiRunStatus::Running;
    record.started_epoch_seconds = 1790000100;
    record.heartbeat_epoch_seconds = 1790000160;
    return record;
  }

  ckgit::CiRunRecord run(const std::string& id, const std::string& project = "demo") const {
    const auto record = ckgit::loadCiRun(state, project, id);
    check(record.has_value(), "run " + id + " has a record");
    return *record;
  }
  // The child run of a workflow's job.
  std::string child(const std::string& run_id, const std::string& job, const std::string& project = "demo") const {
    for (const auto& request : ckgit::loadCiWorkflowJobs(state, project, run_id))
      if (request.workflow_job == job) return request.job_id;
    throw std::runtime_error("ci: run " + run_id + " has no job " + job);
  }
  fs::path ci(const std::string& below = {}) const { return below.empty() ? state / "ci" : state / "ci" / below; }
  fs::path runDirectory(const std::string& id, const std::string& project = "demo") const {
    return state / "ci" / "runs" / project / id;
  }
  // Rewrites one line of a stored record, the way only an earlier version, or
  // damage, could have left it.
  void setField(const fs::path& file, const std::string& key, const std::string& value) const {
    std::string content = readAll(file);
    const auto at = content.find("\n" + key + "=");
    check(at != std::string::npos, "record has a field " + key);
    const auto end = content.find('\n', at + 1);
    content.replace(at + 1, end - at - 1, key + "=" + value);
    writePrivate(file, content);
  }
  void recover() const { ckgit::recoverCiWorkflowResults(policy("unused"), repositories); }

  fs::path root, state, repositories, pages;
};

inline const char* kTwoJobs =
    "version: 2\n"
    "on: { branches: [main], tags: ['v*'] }\n"
    "jobs:\n"
    "  - name: linux\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: linux-package, paths: [out] }\n"
    "  - name: mac\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: mac-package, paths: [out] }\n";

}  // namespace cilab
