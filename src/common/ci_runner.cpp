// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_runner.hpp"
#include "ckgit/macos_native.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <optional>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "ckgit/archive.hpp"
#include "ckgit/ci_dependency_commit.hpp"
#include "ckgit/ci_rerun.hpp"
#include "ckgit/ci_results.hpp"
#include "ckgit/ci_step.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/durable_file.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

// When the Linux sandbox is active, every step sees the per-run scratch tree at
// kCiSandboxRoot, no matter where it physically lives (a workstation temp dir, a
// Pi's build root, a CI prefix). A build and everything it renders -- a checkout
// at /mnt/src, a tool's TMPDIR at /mnt/tmp, a sister at /mnt/<name> -- then look
// identical on every run, which keeps generated output such as documentation
// screenshots reproducible without pinning the scratch location or its length.
const std::filesystem::path kSandboxRoot = kCiSandboxRoot;

std::uint64_t nowEpoch() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

std::string branchOf(const std::string& ref) {
  const std::string prefix = "refs/heads/";
  return ref.rfind(prefix, 0) == 0 ? ref.substr(prefix.size()) : ref;
}

std::string firstLine(const std::string& text) {
  const std::size_t newline = text.find('\n');
  std::string line = newline == std::string::npos ? text : text.substr(0, newline);
  if (line.size() > kMaximumCiDetailBytes) line.resize(kMaximumCiDetailBytes);
  return line;
}

// The repository's default branch, taken from its HEAD symbolic ref (e.g.
// "main"). std::nullopt when HEAD does not name a branch (an unborn or detached
// bare HEAD), in which case the caller runs the workflow rather than guessing.
// Throws when Git did not answer, which says nothing about the branch.
std::optional<std::string> defaultBranch(const std::filesystem::path& repository) {
  ProcessOptions options;
  options.output_limit = 4096;
  const ProcessResult result = runProcess(
      {"git", "--git-dir", repository.string(), "symbolic-ref", "--short", "HEAD"}, options);
  if (result.timed_out) throw std::runtime_error("reading the default branch took too long");
  if (result.exit_code != 0) return std::nullopt;
  std::string branch = result.output;
  while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r')) branch.pop_back();
  if (branch.empty()) return std::nullopt;
  return branch;
}

// A tag trigger pattern matches by exact name or a single trailing-'*' prefix.
bool tagMatches(const std::string& tag, const std::string& pattern) {
  if (!pattern.empty() && pattern.back() == '*') {
    const std::string prefix = pattern.substr(0, pattern.size() - 1);
    return tag.size() >= prefix.size() && tag.compare(0, prefix.size(), prefix) == 0;
  }
  return tag == pattern;
}

bool anyTagMatches(const std::string& tag, const std::vector<std::string>& patterns) {
  for (const std::string& pattern : patterns) {
    if (tagMatches(tag, pattern)) return true;
  }
  return false;
}

// Reads .ckgit/ci.yml from the commit object; std::nullopt means the commit has
// no workflow (a non-CI push), which the caller records as Skipped. Throws when
// Git could not tell: a run without its labels would go to the wrong runner, and
// one without its `auto_cancel: false` would end the runs before it.
std::optional<std::string> readWorkflowBlob(const std::filesystem::path& repository,
                                            const std::string& commit) {
  ProcessOptions options;
  options.output_limit = kMaximumCiWorkflowBytes + 4096;
  const ProcessResult result = runProcess(
      {"git", "--git-dir", repository.string(), "cat-file", "-p", commit + ":.ckgit/ci.yml"}, options);
  if (result.timed_out) throw std::runtime_error("reading .ckgit/ci.yml took too long");
  if (result.exit_code == 0) return result.output;
  // Git ends in the same way for a path that is not in the commit and for a
  // repository it cannot read. Its list of the path is empty in the first case.
  const ProcessResult listed = runProcess(
      {"git", "--git-dir", repository.string(), "ls-tree", "--name-only", commit, ".ckgit/ci.yml"}, options);
  if (listed.exit_code == 0 && !listed.timed_out && listed.output.empty()) return std::nullopt;
  throw std::runtime_error("could not read .ckgit/ci.yml: " +
                           firstLine(listed.exit_code == 0 ? result.output : listed.output));
}


// Base + workflow + job + caller env, later definitions winning, as KEY=VALUE.
std::vector<std::string> buildEnv(const CiWorkflow& workflow, const CiJob& ci_job, const CiJobRequest& job,
                                  const std::vector<std::string>& extra_env, const std::filesystem::path& home,
                                  const std::filesystem::path& tmp,
                                  const std::vector<std::string>& extra_run_env) {
  std::vector<std::pair<std::string, std::string>> ordered = {
      {"PATH", "/usr/local/bin:/usr/bin:/bin"},
      {"HOME", home.string()},
      {"TMPDIR", tmp.string()},
      {"LANG", "C"},
      {"LC_ALL", "C"},
      {"CKGIT_CI", "1"},
      {"CI", "true"},
      // The commit and ref under build, so a step can stamp a reliable version
      // into the artifacts even from a depth-1 checkout or `mode: archive`.
      {"CKGIT_COMMIT", job.commit_id},
      {"CKGIT_REF", job.ref},
  };
  if (job.ref.rfind("refs/heads/", 0) == 0) ordered.emplace_back("CKGIT_BRANCH", job.ref.substr(11));
  if (job.ref.rfind("refs/tags/", 0) == 0) ordered.emplace_back("CKGIT_TAG", job.ref.substr(10));
  const auto put = [&ordered](const std::string& key, const std::string& value) {
    for (auto& entry : ordered) {
      if (entry.first == key) { entry.second = value; return; }
    }
    ordered.emplace_back(key, value);
  };
  for (const auto& [key, value] : workflow.env) put(key, value);
  for (const auto& [key, value] : ci_job.env) put(key, value);
  for (const std::string& assignment : extra_env) {
    const std::size_t equals = assignment.find('=');
    if (equals != std::string::npos) put(assignment.substr(0, equals), assignment.substr(equals + 1));
  }
  // Runner-provided paths (sisters, caches) last: a workflow cannot shadow the
  // CKGIT_SISTER_<NAME> / CKGIT_CACHE_<NAME> exports or a cache's bound vars.
  for (const std::string& assignment : extra_run_env) {
    const std::size_t equals = assignment.find('=');
    if (equals != std::string::npos) put(assignment.substr(0, equals), assignment.substr(equals + 1));
  }
  std::vector<std::string> env;
  env.reserve(ordered.size());
  for (const auto& [key, value] : ordered) env.push_back(key + "=" + value);
  return env;
}

struct StepOutcome {
  int exit_code = 0;
  bool timed_out = false;
  bool truncated = false;
  bool spawn_failed = false;
  std::string spawn_detail;  // why the step could not start, when known
  bool cancelled = false;
  std::string error_detail;
  std::string note;          // what happened to background processes the step left
  std::optional<CiExecutionReport> execution;
};

// The runner's own architecture as execution reports name it; empty when it is
// one they do not know, in which case a run carries no report.
std::string hostArchitecture() {
#if defined(__aarch64__) || defined(__arm64__)
  return "arm64";
#elif defined(__x86_64__)
  return "x64";
#elif defined(__i386__)
  return "x86";
#else
  return {};
#endif
}

// Runs one step with the isolation this run was found to have, streaming its
// combined output to the sink (up to the log cap) and reporting liveness and
// cancellation through `hooks`. `timeout_seconds` is this step's own limit.
StepOutcome executeStep(const std::vector<std::string>& argv, const std::filesystem::path& cwd,
                        const std::vector<std::string>& env, const CiExecutionOptions& options,
                        unsigned timeout_seconds, CiResultSink& sink, std::size_t step_index,
                        const std::optional<CiStepSandbox>& sandbox, const CiStepIsolation& isolation,
                        const CiStepHooks& hooks) {
  StepOutcome outcome;
  const std::string architecture = hostArchitecture();
#ifdef __APPLE__
  if (options.macos_native_socket) {
    auto last_heartbeat = std::chrono::steady_clock::now();
    try {
      const auto result = runMacNative(*options.macos_native_socket, cwd.parent_path(), argv, env,
          timeout_seconds, options.max_log_bytes,
          [&](std::string_view bytes) { sink.appendLog(step_index, bytes); }, hooks.cancel_requested,
          [&] {
            if (hooks.tick) hooks.tick();
            if (std::chrono::steady_clock::now() - last_heartbeat >= std::chrono::seconds(1)) {
              last_heartbeat = std::chrono::steady_clock::now();
              if (hooks.heartbeat) hooks.heartbeat();
            }
          });
      outcome.exit_code = result.exit_code; outcome.cancelled = result.cancelled;
      outcome.timed_out = result.timed_out; outcome.truncated = result.truncated;
      if (result.exit_code != 126)
        outcome.execution = CiExecutionReport{"macos", architecture, "seatbelt", "denied",
                                              16ull * 1024 * 1024 * 1024, 256, options.timeout_seconds};
      return outcome;
    } catch (const std::exception& error) {
      // Resource limits (e.g. 256 processes / 16 GiB RAM) and supervisor errors
      // arrive as exceptions from runMacNative. Record them as a failed step so
      // executeCiJob settles the run immediately instead of abandoning the lease.
      const std::string message = firstLine(error.what());
      sink.appendLog(step_index, "macos-native: " + message + "\n");
      outcome.exit_code = -1;
      outcome.error_detail = message;
      return outcome;
    }
  }
#endif
  CiStepCommand command;
  command.argv = argv;
  command.cwd = cwd;
  command.env = env;
  command.sandbox = sandbox;
  command.isolation = isolation;
  command.timeout_seconds = timeout_seconds;
  command.max_log_bytes = options.max_log_bytes;
  std::size_t logged = 0;
  bool line_open = false;
  const CiStepOutcome result = runCiStep(command, [&](std::string_view bytes) {
    logged += bytes.size();
    line_open = bytes.back() != '\n';
    sink.appendLog(step_index, bytes);
  }, hooks);
  outcome.exit_code = result.exit_code;
  outcome.timed_out = result.timed_out;
  outcome.cancelled = result.cancelled;
  outcome.truncated = result.truncated;
  outcome.spawn_failed = result.spawn_failed;
  outcome.spawn_detail = result.spawn_detail;
  if (result.survivors) {
    outcome.note = "some of its processes could not be ended";
  } else if (result.left_running != 0) {
    outcome.note = "it left " + std::to_string(result.left_running) + " background process" +
                   (result.left_running == 1 ? "" : "es") + " running, which " +
                   (result.left_running == 1 ? "was" : "were") + " ended";
  }
  if (!outcome.note.empty()) {
    const std::string line = std::string(line_open ? "\n" : "") + "[ck-ci-runnerd] the step ended; " + outcome.note + "\n";
    if (options.max_log_bytes - logged >= line.size()) sink.appendLog(step_index, line);
  }
  // Unknown architectures/platforms keep an absent report rather than guessing.
#if defined(__linux__)
  const std::string platform = "linux";
#elif defined(__APPLE__)
  const std::string platform = "macos";
#else
  const std::string platform;
#endif
  if (!result.spawn_failed && !platform.empty() && !architecture.empty()) {
    const char* const network = !sandbox || options.allow_network ? "unrestricted" : result.loopback ? "loopback-only" : "denied";
    outcome.execution = CiExecutionReport{platform, architecture, sandbox ? "linux-namespaces" : "none",
                                          network, 0, 0, options.timeout_seconds};
  }
  return outcome;
}

// Collection runs as the broker after execution. Never let a job redirect
// an output operand (or replace src itself) to a broker-only host directory.
bool safeOutputPath(const std::filesystem::path& root, const std::filesystem::path& relative) {
  std::error_code error;
  if (!std::filesystem::is_directory(std::filesystem::symlink_status(root, error)) || error || relative.is_absolute()) return false;
  auto current = root;
  for (const auto& component : relative) {
    if (component == "..") return false;
    if (component == "." || component.empty()) continue;
    current /= component;
    const auto status = std::filesystem::symlink_status(current,error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::exists(status)) return false;
  }
  return true;
}

// Packs one job's declared artifact from the checkout into `bundle` (an
// uncompressed PAX tar containing strictly regular files and directories —
// rejecting symlinks and special nodes everywhere inside declared paths, matching
// Windows runners and protecting root deploy extraction). Returns an empty string
// on success, or a short note on error (removing any partial bundle).
std::string packArtifact(const CiArtifact& artifact, const std::filesystem::path& work,
                         const std::filesystem::path& bundle, std::size_t max_bytes,
                         const CiStepHooks& hooks) {
  for (const auto& path : artifact.paths)
    if (!safeOutputPath(work, path)) return "artifact path is missing or traverses a symlink";
  TarPackOptions pack;
  pack.max_bytes = max_bytes;
  pack.timeout = std::chrono::seconds(300);
  pack.skip_non_regular = false;
  auto last_heartbeat = std::chrono::steady_clock::now();
  pack.should_continue = [&]() {
    if (hooks.tick) hooks.tick();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_heartbeat >= std::chrono::seconds(1)) {
      last_heartbeat = now;
      if (hooks.heartbeat) hooks.heartbeat();
    }
    return !(hooks.cancel_requested && hooks.cancel_requested());
  };
  try {
    packRegularTreeTar(work, artifact.paths, bundle, pack);
    return {};
  } catch (const std::exception& error) {
    std::error_code ignored;
    std::filesystem::remove(bundle, ignored);
    const std::string msg = error.what();
    if (msg.find("size") != std::string::npos || msg.find("cap") != std::string::npos ||
        msg.find("limit") != std::string::npos) {
      return "artifact exceeds the size cap";
    }
    if (msg.find("symlink") != std::string::npos || msg.find("regular") != std::string::npos ||
        msg.find("link") != std::string::npos) {
      return "artifact path traverses a symlink or non-regular file";
    }
    return firstLine(msg.empty() ? std::string("packing failed") : msg);
  }
}

// The suffix of a sister's CKGIT_SISTER_<NAME> variable: the project name
// uppercased with every non-alphanumeric byte mapped to '_', so it is a valid
// shell variable name.
std::string sisterEnvName(const std::string& name) {
  std::string out = "CKGIT_SISTER_";
  for (const unsigned char c : name) {
    out.push_back(std::isalnum(c) ? static_cast<char>(std::toupper(c)) : '_');
  }
  return out;
}

// The default variable a cache is exported as: CKGIT_CACHE_<NAME>, the name
// uppercased with non-alphanumeric bytes mapped to '_'.
std::string cacheEnvName(const std::string& name) {
  std::string out = "CKGIT_CACHE_";
  for (const unsigned char c : name) {
    out.push_back(std::isalnum(c) ? static_cast<char>(std::toupper(c)) : '_');
  }
  return out;
}

// The result of provisioning a workflow's declared caches: the environment
// pointing steps at each one, plus the real directory and the name under
// .cache where the step sandbox binds a *persistent* (cache_root-backed) cache,
// so it appears at the same fixed path (visible_root/.cache/<name>) as an
// ephemeral one would.
// Empty in degraded mode (no Linux sandbox at all) and for an ephemeral
// cache, which is already inside the scratch tree the whole-scratch bind
// carries across — see provisionCaches for exactly when an entry is added.
struct CacheProvision {
  std::vector<std::string> env;
  std::vector<std::pair<std::filesystem::path, std::string>> mounts;
};

// Provisions each declared build cache. With a configured cache_root a cache
// persists across runs at cache_root/<project>/<name>; without one it falls
// back to a directory inside the scratch (so the workflow still runs, only
// without persistence). Under the Linux sandbox a step always sees it at the
// same fixed path — visible_root/.cache/<name> — so a workflow does not need
// to know whether this server configured persistence. In degraded mode (no Linux
// sandbox: no bind is available to redirect a fixed path to) a persistent
// cache is exported at its real, persistent path directly instead.
CacheProvision provisionCaches(const CiWorkflow& workflow, const std::string& project,
                               const std::filesystem::path& cache_root,
                               const std::filesystem::path& scratch,
                               const std::filesystem::path& visible_root) {
  // The scratch-at-kSandboxRoot bind (established for each step) is what makes a
  // fixed visible_root/.cache/<name> path meaningful. Without it -- degraded
  // mode: no Linux sandbox at all, so visible_root is scratch itself -- a step runs directly in the real filesystem and there is no
  // bind to redirect a persistent cache's fixed path to; it must be exported
  // at its real, persistent path instead, exactly as before this cache also
  // supported the fixed-path form.
  const bool sandboxed = visible_root != scratch;
  CacheProvision result;
  for (const CiCache& cache : workflow.caches) {
    if (!isValidCiArtifactName(cache.name)) {
      throw std::runtime_error("invalid cache name '" + cache.name + "'");
    }
    const std::filesystem::path relative = std::filesystem::path(".cache") / cache.name;
    std::filesystem::path visible;
    std::error_code error;
    if (!cache_root.empty()) {
      const std::filesystem::path project_cache_root = (cache_root / project).lexically_normal();
      const std::filesystem::path real = (project_cache_root / cache.name).lexically_normal();
      if (real.parent_path() != project_cache_root) {
        throw std::runtime_error("cache path escapes project cache root: '" + cache.name + "'");
      }
      std::filesystem::create_directories(real, error);
      if (error) throw std::runtime_error("could not create the cache '" + cache.name + "'");
      if (sandboxed) {
        // The sandbox shows `real` at the same fixed path every run, exactly
        // like an ephemeral cache below; here only .cache itself must exist.
        std::filesystem::create_directories(scratch / ".cache", error);
        if (error) throw std::runtime_error("could not create the cache directory");
        result.mounts.emplace_back(real, cache.name);
        visible = visible_root / relative;
      } else {
        visible = real;  // no bind is coming; the real path is the only path
      }
    } else {
      std::filesystem::create_directories(scratch / relative, error);  // ephemeral, wiped with the run
      if (error) throw std::runtime_error("could not create the cache '" + cache.name + "'");
      visible = visible_root / relative;  // == scratch/relative in degraded mode: already correct
    }
    const std::string path = visible.string();
    result.env.push_back(cacheEnvName(cache.name) + "=" + path);
    for (const std::string& var : cache.env) result.env.push_back(var + "=" + path);
  }
  return result;
}

}  // namespace

bool ciSandboxAvailable(std::string* failure) {
  const CiStepIsolation isolation = probeCiStepIsolation({});
  if (failure != nullptr) *failure = isolation.failure;
  return isolation.sandbox;
}

bool ciSandboxCompiledIn() {
#if defined(__linux__)
  return true;
#else
  return false;
#endif
}

namespace {

// The part of preparing a job that depends on nothing but its commit and ref:
// the workflow (narrowed to the assigned job) and what the ref publishes.
// Returns the outcome of a job for which that already decides it.
std::optional<CiPreparation> readJobDefinition(const std::filesystem::path& repository, const CiJobRequest& job,
                                               CiPreparedJob& prepared) {
  const auto outcome = [](CiRunStatus status, std::string detail) {
    CiPreparation result;
    result.status = status;
    result.detail = std::move(detail);
    return result;
  };
  prepared.job = job;
  try {
    const std::optional<std::string> text = readWorkflowBlob(repository, job.commit_id);
    if (!text.has_value()) return outcome(CiRunStatus::Skipped, "no .ckgit/ci.yml in this commit");
    prepared.workflow_text = *text;
    prepared.workflow = parseCiWorkflow(*text);
  } catch (const std::exception& error) {
    return outcome(CiRunStatus::Error, std::string("workflow: ") + error.what());
  }
  if (prepared.workflow.version == 2) {
    if (!job.parent_run_id.empty()) {
      if (!isValidCiId(job.parent_run_id) || job.parent_run_id == job.job_id)
        return outcome(CiRunStatus::Error, "invalid workflow parent assignment");
      try { prepared.workflow = selectCiWorkflowJob(std::move(prepared.workflow), job.workflow_job); }
      catch (const std::exception& error) { return outcome(CiRunStatus::Error, error.what()); }
    }
  } else if (!job.parent_run_id.empty() || !job.workflow_job.empty()) {
    return outcome(CiRunStatus::Error, "legacy workflow cannot have a child assignment");
  }
  if (job.ref.rfind("refs/tags/", 0) == 0) {
    prepared.is_release = true;
    prepared.release_tag = job.ref.substr(std::string_view("refs/tags/").size());
  } else {
    // Only the default branch may replace the live Pages site.
    try {
      const std::optional<std::string> def = defaultBranch(repository);
      prepared.is_default_branch = def.has_value() && branchOf(job.ref) == *def;
    } catch (const std::exception& error) {
      return outcome(CiRunStatus::Error, error.what());
    }
  }
  return std::nullopt;
}

// Resolves every sister the workflow names to one commit.
std::vector<CiQueuedSister> resolveSisters(const std::filesystem::path& repository, const std::string& project,
                                           const CiWorkflow& workflow) {
  std::vector<CiQueuedSister> resolved_sisters;
  const std::filesystem::path repo_root = repository.parent_path();
  for (const CiSister& sister : workflow.sisters) {
    // The project itself is allowed with an explicit ref: another branch's
    // tree beside the checkout (a docs portal rendering two branches, say).
    // Without one it would only repeat the checkout.
    if (sister.name == project && sister.ref.empty()) {
      throw std::runtime_error("a project can list itself as a sister only with an explicit ref: " + sister.name);
    }
    if (sister.name == "src" || sister.name == "home" || sister.name == "tmp") {
      throw std::runtime_error("reserved sister name: " + sister.name);
    }
    const std::filesystem::path sister_repo =
        sister.name == project ? repository : repo_root / (sister.name + ".git");
    if (!std::filesystem::is_directory(sister_repo)) {
      throw std::runtime_error("sister project '" + sister.name + "' is not hosted here");
    }
    const std::string spec = sister.ref.empty() ? "HEAD" : sister.ref;
    ProcessOptions resolve;
    resolve.timeout = std::chrono::seconds(20);
    resolve.output_limit = 256;
    const ProcessResult resolved = runProcess(
        {"git", "--git-dir", sister_repo.string(), "rev-parse", "--verify", "--end-of-options",
         spec + "^{commit}"},
        resolve);
    if (resolved.timed_out || resolved.exit_code != 0) {
      throw std::runtime_error("sister project '" + sister.name + "' has no " +
                               (sister.ref.empty() ? "commits" : "ref '" + sister.ref + "'"));
    }
    std::string commit = resolved.output;
    while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
    if (!isValidObjectId(commit)) throw std::runtime_error("sister project '" + sister.name + "' did not resolve");
    resolved_sisters.push_back(CiQueuedSister{sister.name, commit});
  }
  return resolved_sisters;
}

}  // namespace

CiPreparation prepareCiPublication(const std::filesystem::path& repository, const CiJobRequest& job) {
  CiPreparedJob prepared;
  if (auto outcome = readJobDefinition(repository, job, prepared)) return *outcome;
  CiPreparation result;
  result.prepared = std::move(prepared);
  return result;
}

CiPreparation prepareCiJob(const std::filesystem::path& repository, const CiJobRequest& job,
                            bool allow_workflow_parent) {
  CiPreparation result;
  CiPreparedJob prepared;
  const auto outcome = [&result](CiRunStatus status, std::string detail) {
    result.status = status;
    result.detail = std::move(detail);
    return result;
  };
  if (auto decided = readJobDefinition(repository, job, prepared)) return *decided;
  const CiWorkflow& workflow = prepared.workflow;

  // Decide whether this ref triggers the workflow.
  // Tag pushes match `on.tags`; branch pushes match `on.branches` (supporting
  // glob patterns like `release/*`), or the repository's default branch when
  // the workflow omits `on:` entirely. Manual workflow_dispatch and reruns
  // bypass branch/tag filters when permitted.
  const bool is_dispatch = (job.client_id == "workflow-dispatch" && workflow.workflow_dispatch);
  const bool is_rerun = (job.client_id == "admin-rerun" || !job.rerun_of.empty());
  const bool is_schedule = (job.client_id == "schedule" && !workflow.schedules.empty());
  if (prepared.is_release) {
    const std::string& tag = prepared.release_tag;
    if (!is_dispatch && !is_rerun && !anyTagMatches(tag, workflow.tags))
      return outcome(CiRunStatus::Skipped, "tag " + tag + " is not a trigger");
    if (!isValidReleaseTag(tag)) {
      return outcome(CiRunStatus::Skipped, "tag " + tag + " is not a supported release tag");
    }
  } else if (!is_dispatch && !is_rerun && !is_schedule) {
    const std::string branch = branchOf(job.ref);
    if (workflow.triggers_default_branch) {
      const std::optional<std::string> def = defaultBranch(repository);
      if (def.has_value() && branch != *def) {
        return outcome(CiRunStatus::Skipped, "branch " + branch + " is not the default branch " + *def);
      }
    } else {
      const bool branch_matched = std::any_of(
          workflow.branches.begin(), workflow.branches.end(),
          [&](const std::string& pattern) { return ciPatternMatches(branch, pattern); });
      if (!branch_matched) {
        return outcome(CiRunStatus::Skipped, "branch " + branch + " is not a trigger");
      }
    }
  }

  // Every job and every attempt of a run builds against the same sister
  // source: the commits resolved when it was queued. A job queued by a version
  // that did not record them resolves its own.
  try {
    if (prepared.job.sisters.empty()) prepared.job.sisters = resolveSisters(repository, job.project_name, workflow);
    for (const CiSister& sister : workflow.sisters) {
      const auto queued = std::find_if(prepared.job.sisters.begin(), prepared.job.sisters.end(),
                                       [&](const CiQueuedSister& known) { return known.name == sister.name; });
      if (queued == prepared.job.sisters.end())
        throw std::runtime_error("no commit was recorded for sister project '" + sister.name + "'");
      prepared.sisters.push_back(CiResolvedSister{sister.name, queued->commit, sister.checkout});
    }
  } catch (const std::exception& error) {
    return outcome(CiRunStatus::Error, std::string("sisters: ") + error.what());
  }
  // Trigger and definition errors remain the same for legacy queue entries;
  // only an actually executable distributed parent needs a child assignment.
  if (prepared.workflow.version == 2 && job.parent_run_id.empty() && !allow_workflow_parent)
    return outcome(CiRunStatus::Error, "distributed workflow requires a child assignment");
  result.prepared = std::move(prepared);
  return result;
}

CiRunRecord recordCiOutcome(const std::filesystem::path& state_root, const CiJobRequest& job, CiRunStatus status,
                            const std::string& detail) {
  CiRunRecord record;
  record.run_id = job.job_id;
  record.parent_run_id = job.parent_run_id;
  record.workflow_job = job.workflow_job;
  record.project_name = job.project_name;
  record.ref = job.ref;
  record.commit_id = job.commit_id;
  record.attempt = job.attempt;
  record.status = status;
  record.started_epoch_seconds = nowEpoch();
  record.finished_epoch_seconds = record.started_epoch_seconds;
  record.heartbeat_epoch_seconds = record.started_epoch_seconds;
  record.detail = firstLine(detail);
  if (writeCiRunRecord(state_root, record) != CiRecordWrite::kStored) {
    // The run has its final result, or a later attempt of the job owns it.
    if (auto known = loadCiRun(state_root, job.project_name, job.job_id)) return *known;
  }
  try {
    clearCiCancel(state_root, job.project_name, job.job_id);
  } catch (const std::exception&) {
  }
  return record;
}

CiRunRecord executeCiJob(const CiPreparedJob& prepared, const CiExecutionOptions& options,
                         CiSourceProvider& source, CiResultSink& sink, CiSandboxReport* sandbox) {
  const CiJobRequest& job = prepared.job;
  const CiWorkflow& workflow = prepared.workflow;
  CiRunRecord record;
  record.run_id = job.job_id;
  record.parent_run_id = job.parent_run_id;
  record.workflow_job = job.workflow_job;
  record.project_name = job.project_name;
  record.ref = job.ref;
  record.commit_id = job.commit_id;
  record.runner = options.runner;
  record.attempt = job.attempt;
  record.status = CiRunStatus::Running;
  record.started_epoch_seconds = nowEpoch();

  std::filesystem::path scratch;
  // The job's own /tmp and /var/tmp, and the root directories of its steps, on
  // the same disk as the checkout so a large build fits. Beside the scratch rather than in it: a step can replace
  // anything in the tree it sees at /mnt, and the runner binds these by path.
  std::filesystem::path private_directories;
  const auto removeScratch = [&]() {
    if (scratch.empty() || options.keep_scratch) return;
    removeCiTree(scratch);
    removeCiTree(private_directories);
    scratch.clear();
  };
  struct ScratchGuard {
    const std::function<void()>& cleanup;
    ~ScratchGuard() { cleanup(); }
  };
  const std::function<void()> scratch_cleanup = removeScratch;
  ScratchGuard scratch_guard{scratch_cleanup};
  const auto finish = [&](CiRunStatus status, const std::string& detail) -> CiRunRecord {
    record.status = status;
    record.detail = firstLine(detail);
    record.finished_epoch_seconds = nowEpoch();
    record.heartbeat_epoch_seconds = record.finished_epoch_seconds;
    return sink.finish(record);
  };

  // A queued job can be cancelled while it still sits in the spool, before any
  // runner claims it: the dashboard publishes it as Pending (same run_id) as
  // soon as it is queued, and its Cancel button writes the ordinary marker.
  // Honor that before doing anything else — no sandbox probe, no checkout — so
  // the record goes straight from Pending to Cancelled and never shows Running.
  if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled before it started");

  auto last_setup_heartbeat = std::chrono::steady_clock::now();
  const auto checkoutContinue = [&]() {
    sink.tick();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_setup_heartbeat >= std::chrono::seconds(1)) {
      last_setup_heartbeat = now;
      sink.heartbeat(record);
    }
    return !sink.leaseLost() && !sink.cancelRequested();
  };

  try {
    // Publish the run as Running before any slow setup (checkout, sisters,
    // caches) so the dashboard shows it immediately.
    record.heartbeat_epoch_seconds = record.started_epoch_seconds;
    sink.runStarted(record);
    std::error_code error;
    std::filesystem::create_directories(options.build_root, error);
    scratch = options.build_root / record.run_id;
    private_directories = options.build_root / (record.run_id + ".private");
    removeCiTree(scratch);
    removeCiTree(private_directories);
    std::filesystem::create_directories(scratch / "src", error);
    if (error) throw std::runtime_error("could not create the scratch workspace");
    source.checkout(CiCheckoutRequest{job.project_name, job.commit_id, workflow.checkout, job.ref}, scratch / "src",
                    checkoutContinue);
  } catch (const std::exception& error) {
    removeScratch();
    if (sink.leaseLost()) return finish(CiRunStatus::Error, "lease lost");
    if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled during setup");
    return finish(CiRunStatus::Error, std::string("setup: ") + error.what());
  }
  sink.heartbeat(record);
  if (sink.leaseLost()) {
    removeScratch();
    return finish(CiRunStatus::Error, "lease lost");
  }

  const std::filesystem::path work = scratch / "src";  // physical: host-side packing/publishing

  // The service's own places, which a step must never see: what the caller
  // names, every other run's scratch, every cache, and the account's home. That
  // one holds all of the service in a standard installation, and in any other
  // the account's keys and the configuration ssh and git read. The step's own
  // scratch and the caches it declares it finds at their fixed places.
  CiStepSandbox sandbox_plan;
  sandbox_plan.workspace = scratch;
  sandbox_plan.allow_network = options.allow_network;
  sandbox_plan.hidden = options.hidden_paths;
  sandbox_plan.hidden.push_back(options.build_root);
  if (!options.cache_root.empty()) sandbox_plan.hidden.push_back(options.cache_root);
  if (const struct passwd* account = ::getpwuid(::geteuid()); account != nullptr && account->pw_dir != nullptr) {
    sandbox_plan.hidden.emplace_back(account->pw_dir);
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home == '/') sandbox_plan.hidden.emplace_back(home);
  sandbox_plan.visible = options.visible_paths;
  if (ciSandboxCompiledIn()) {
    std::error_code error;
    const auto privateDirectory = [&](const char* name, mode_t permissions = 01777) {  // what programs expect of /tmp
      const auto directory = private_directories / name;
      std::filesystem::create_directories(directory, error);
      ::chmod(directory.c_str(), permissions);
      return directory;
    };
    sandbox_plan.private_tmp = privateDirectory("tmp");
    sandbox_plan.private_var_tmp = privateDirectory("var-tmp");
    sandbox_plan.private_root = privateDirectory("roots", 0700);
    ::chmod(private_directories.c_str(), 0700);
  }
  const CiStepIsolation isolation = probeCiStepIsolation(sandbox_plan);
  // Where a running step sees the tree. When the Linux sandbox is active its
  // bind mount presents the scratch at one fixed canonical path (kSandboxRoot),
  // so cwd, HOME, TMPDIR and every sister look identical on every run; without
  // the sandbox the step uses the physical scratch directly. Holding this
  // constant is what keeps a build's rendered paths reproducible.
  CiSandboxReport report;
  report.probed = true;
  report.namespaces_available = isolation.sandbox;
  report.network_isolated = isolation.sandbox && !options.allow_network;
  report.loopback_available = !isolation.sandbox || isolation.loopback;
  report.filesystem_masked = isolation.sandbox;
  report.failure = isolation.failure;
  if (sandbox != nullptr) *sandbox = report;
  if (!isolation.sandbox && options.require_sandbox) {
    removeScratch();
    return finish(CiRunStatus::Error, "the step sandbox is unavailable on this runner: " + isolation.failure);
  }
  const std::filesystem::path visible_root = isolation.sandbox ? kSandboxRoot : scratch;
  const std::filesystem::path work_visible = visible_root / "src";
  const std::filesystem::path home_visible = visible_root / "home";
  const std::filesystem::path tmp_visible = visible_root / "tmp";
  std::error_code scratch_error;
  std::filesystem::create_directories(scratch / "home", scratch_error);
  std::filesystem::create_directories(scratch / "tmp", scratch_error);

  // Materialise the sister projects this workflow declared before any step
  // runs, at scratch/<name> (reached from the checkout as ../<name>) and
  // exported as CKGIT_SISTER_<NAME> where the step will see it.
  std::vector<std::string> run_env;
  try {
    for (const CiResolvedSister& sister : prepared.sisters) {
      const std::filesystem::path destination = scratch / sister.name;
      std::error_code error;
      std::filesystem::create_directories(destination, error);
      if (error) throw std::runtime_error("could not create the sister workspace for '" + sister.name + "'");
      source.checkout(CiCheckoutRequest{sister.name, sister.commit, sister.checkout, {}}, destination, checkoutContinue);
      run_env.push_back(sisterEnvName(sister.name) + "=" + (visible_root / sister.name).string());
    }
  } catch (const std::exception& error) {
    removeScratch();
    if (sink.leaseLost()) return finish(CiRunStatus::Error, "lease lost");
    if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled during sister checkout");
    return finish(CiRunStatus::Error, std::string("sisters: ") + error.what());
  }
  sink.heartbeat(record);
  // Provision build caches (a warm ccache store, say), which survive across
  // runs when this runner configures a cache root.
  CacheProvision cache_provision;
  try {
    cache_provision = provisionCaches(workflow, job.project_name, options.cache_root, scratch, visible_root);
    run_env.insert(run_env.end(), cache_provision.env.begin(), cache_provision.env.end());
  } catch (const std::exception& error) {
    removeScratch();
    return finish(CiRunStatus::Error, std::string("cache: ") + error.what());
  }

  // Unpack the artifact of each job named by `needs_artifacts:` into
  // scratch/needs/<job>, exported as CKGIT_NEEDS_DIR and CKGIT_NEED_<JOB>.
  try {
    const std::filesystem::path needs_physical = scratch / "needs";
    const std::filesystem::path staging = scratch / "needs.tar";
    std::set<std::string> extracted;
    for (const CiJob& ci_job : workflow.jobs) {
      for (const std::string& needed : ci_job.needs_artifacts) {
        if (!extracted.insert(needed).second) continue;
        if (extracted.size() == 1) {
          std::filesystem::create_directories(needs_physical);
          run_env.push_back("CKGIT_NEEDS_DIR=" + (visible_root / "needs").string());
        }
        TarExtractOptions limits;
        limits.max_archive_bytes = options.artifact_max_bytes;
        limits.max_bytes = options.artifact_max_bytes * 2;
        limits.max_file_bytes = options.artifact_max_bytes;
        extractRegularTreeTar(source.neededArtifact(prepared, needed, staging, checkoutContinue),
                              needs_physical / needed, limits);
        std::filesystem::remove(staging);
        std::string name = "CKGIT_NEED_";
        for (const char ch : needed) {
          if (ch >= 'a' && ch <= 'z') name.push_back(static_cast<char>(ch - 'a' + 'A'));
          else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) name.push_back(ch);
          else name.push_back('_');
        }
        run_env.push_back(name + "=" + (visible_root / "needs" / needed).string());
      }
    }
  } catch (const std::exception& error) {
    removeScratch();
    if (sink.leaseLost()) return finish(CiRunStatus::Error, "lease lost");
    if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled while fetching artifacts");
    return finish(CiRunStatus::Error, std::string("needs_artifacts: ") + error.what());
  }

  std::optional<CiStepSandbox> step_sandbox;
  if (isolation.sandbox) {
    // A cache could be bound only now that it exists; the probe above already
    // showed that binding works here.
    sandbox_plan.caches = cache_provision.mounts;
    step_sandbox = sandbox_plan;
  }

  const CiStepHooks hooks{[&]() { sink.heartbeat(record); },
                        [&]() { return sink.leaseLost() || sink.cancelRequested(); },
                        [&]() { sink.tick(); }};

  // Packed artifacts wait here, outside the checkout, until the sink takes them.
  const std::filesystem::path outputs = scratch / ".outputs";

  CiRunStatus status = CiRunStatus::Success;
  std::string detail;
  std::string notes;  // what a successful run still has to say
  std::size_t step_index = 0;
  bool stop = false;
  bool consistent_execution = true;
  for (const CiJob& ci_job : workflow.jobs) {
    if (stop) break;
    if (sink.cancelRequested()) {
      status = CiRunStatus::Cancelled;
      detail = "run cancelled before job '" + ci_job.name + "'";
      break;
    }
    const std::vector<std::string> env =
        buildEnv(workflow, ci_job, job, options.extra_env, home_visible, tmp_visible, run_env);
    bool job_failed = false;
    bool cancelled = false;
    CiJobClock clock(ci_job, options.timeout_seconds);
    for (const CiStep& step : ci_job.steps) {
      if (!ciConditionHolds(step.condition, job_failed)) continue;
      if (sink.cancelRequested()) {
        status = CiRunStatus::Cancelled;
        detail = "run cancelled before step '" + (step.name.empty() ? ci_job.name : step.name) + "'";
        stop = cancelled = true;
        break;
      }
      const unsigned limit = clock.limitFor(step);
      if (limit == 0) {
        // Even a cleanup step has no time left to run in.
        if (!job_failed) {
          status = CiRunStatus::Timeout;
          detail = "no time was left for step '" + (step.name.empty() ? ci_job.name : step.name) +
                   "' under " + clock.description();
        }
        job_failed = stop = true;
        break;
      }
      std::vector<std::string> argv;
      if (step.usesShell()) {
        if (step.shell.empty() || step.shell == "sh") argv = {"/bin/sh", "-ec", step.script};
        else argv = {step.shell, "-NoProfile", "-NonInteractive", "-Command",
                     "$ErrorActionPreference='Stop'; $PSNativeCommandUseErrorActionPreference=$true; & {\n" +
                     step.script + "\n}; if (!$?) { exit 1 }; if ($null -ne $LASTEXITCODE) { exit $LASTEXITCODE }"};
      } else {
        argv = step.argv;
      }
      sink.stepStarted(record, step_index);
      const StepOutcome outcome =
          executeStep(argv, work_visible, env, options, limit, sink, step_index, step_sandbox, isolation, hooks);
      if (!outcome.note.empty()) {
        notes += "; step '" + (step.name.empty() ? ci_job.name : step.name) + "' ended, but " + outcome.note;
      }
      if (outcome.execution && consistent_execution) {
        if (record.execution && record.execution != outcome.execution) {
          record.execution.reset();
          consistent_execution = false;
        } else record.execution = outcome.execution;
      }
      CiStepResult result;
      result.name = step.name.empty() ? ci_job.name : step.name;
      result.exit_code = outcome.exit_code;
      result.timed_out = outcome.timed_out;
      result.output_truncated = outcome.truncated;
      record.steps.push_back(result);
      sink.stepFinished(record, step_index);  // publish the just-finished step promptly
      ++step_index;
      if (outcome.cancelled) {
        status = CiRunStatus::Cancelled;
        detail = "run cancelled during step '" + result.name + "'";
        stop = cancelled = true;
        break;
      }
      if (!outcome.error_detail.empty()) {
        if (!job_failed) {
          status = outcome.error_detail.find("limit exceeded") != std::string::npos
                       ? CiRunStatus::Failure
                       : CiRunStatus::Error;
          detail = "step '" + result.name + "': " + outcome.error_detail;
        }
        job_failed = true;
        stop = true;
        continue;
      }
      if (outcome.spawn_failed) {
        if (!job_failed) {
          status = CiRunStatus::Error;
          detail = "could not start step '" + result.name + "'" +
                   (outcome.spawn_detail.empty() ? std::string() : " (" + outcome.spawn_detail + ")");
        }
        job_failed = true;
        stop = true;
        continue;
      }
      if (outcome.timed_out) {
        if (!job_failed) {
          status = CiRunStatus::Timeout;
          detail = "step '" + result.name + "' exceeded " + clock.description();
        }
        job_failed = true;
        stop = true;
        continue;
      }
      if (outcome.exit_code != 0) {
        if (!job_failed) {
          status = CiRunStatus::Failure;
          detail = "step '" + result.name + "' exited " + std::to_string(outcome.exit_code);
        }
        job_failed = true;
        stop = true;
        continue;
      }
    }
    // A stopped run ends with the job that failed; `stop` is set here only by
    // this job's own outcome, or by a cancellation, which publishes nothing.
    if (!cancelled && ci_job.artifact.has_value() && ciConditionHolds(ci_job.artifact->condition, job_failed)) {
      try {
        std::error_code error;
        const auto output_status = std::filesystem::symlink_status(outputs,error);
        if (std::filesystem::exists(output_status) && !std::filesystem::is_directory(output_status))
          throw std::runtime_error("artifact staging path is not a real directory");
        error.clear();
        std::filesystem::create_directories(outputs, error);
        const std::filesystem::path bundle = outputs / (ci_job.artifact->name + ".tar");
        const std::string note = packArtifact(*ci_job.artifact, work, bundle, options.artifact_max_bytes, hooks);
        // What a failed job leaves is for looking at, never a release asset.
        record.artifacts.push_back(
            sink.putArtifact(*ci_job.artifact, bundle, note, prepared.is_release && !job_failed));
        std::filesystem::remove(bundle, error);
      } catch (const std::exception&) {
        // Artifact collection never decides a build; the steps already did.
      }
    }
  }

  if (sink.leaseLost()) {
    // The job was requeued under this run: leave every result to the attempt
    // that claims it next, and only clean up this runner's own scratch.
    removeScratch();
    return finish(CiRunStatus::Error, "lease lost");
  }

  // A successful default-branch build hands its declared Pages directory to
  // the sink, which publishes it as the project's site when the run commits.
  if (status == CiRunStatus::Success && !prepared.is_release && workflow.pages_path.has_value() &&
      prepared.is_default_branch) {
    const std::filesystem::path site = work / *workflow.pages_path;
    std::error_code error;
    if (!safeOutputPath(work,*workflow.pages_path)) {
      status = CiRunStatus::Error;
      detail = "Pages source is missing or traverses a symlink";
    } else if (std::filesystem::is_directory(site, error)) {
      try {
        sink.putPagesSite(site);
      } catch (const std::exception& publish_error) {
        status = sink.cancelRequested() ? CiRunStatus::Cancelled : CiRunStatus::Error;
        detail = status == CiRunStatus::Cancelled ? "cancelled during Pages publication"
            : std::string("steps passed but the Pages site failed to publish: ") + publish_error.what();
      }
    }
  }

  if (status == CiRunStatus::Success) detail = "all steps passed" + notes;
  // Commit before the scratch goes: the sink may still read the Pages site.
  const CiRunRecord stored = finish(status, detail);
  removeScratch();
  return stored;
}

// --- the primary's direct path ----------------------------------------------

LocalCiSource::LocalCiSource(std::filesystem::path repository, std::string project_name,
                             std::filesystem::path state_root)
    : repository_(std::move(repository)), project_name_(std::move(project_name)), state_root_(std::move(state_root)) {}

std::filesystem::path LocalCiSource::neededArtifact(const CiPreparedJob& prepared, const std::string& needed,
                                                    const std::filesystem::path&,
                                                    const std::function<bool()>& should_continue) {
  if (state_root_.empty() || prepared.job.parent_run_id.empty())
    throw std::runtime_error("the artifacts of other jobs are only available to a job of a stored workflow run");
  for (const auto& artifact : ciNeededArtifacts(state_root_, prepared.job, prepared.workflow)) {
    if (artifact.job != needed) continue;
    const auto bundle = state_root_ / "ci" / "runs" / prepared.job.project_name / artifact.run_id / "artifacts" /
                        (artifact.name + ".tar");
    const auto checksum = sha256HexOfFile(bundle, [&] { return !should_continue || should_continue(); });
    if (checksum != artifact.sha256) throw std::runtime_error("the artifact of job '" + needed + "' is damaged");
    return bundle;
  }
  throw std::runtime_error("job '" + needed + "' is not one this job may take artifacts from");
}

void LocalCiSource::checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination) {
  checkout(request, destination, {});
}

void LocalCiSource::checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination,
                             const std::function<bool()>& should_continue) {
  if (!isValidProjectName(request.project)) throw std::runtime_error("invalid checkout request");
  const std::filesystem::path repository =
      request.project == project_name_ ? repository_ : repository_.parent_path() / (request.project + ".git");
  // file:// rather than a plain path: only a transport honours --depth. The
  // repository's upload-pack is allowed to serve any reachable commit by hash,
  // so the run gets exactly its commit even after the branch moved on.
  cloneCiCheckout("file://" + std::filesystem::absolute(repository).string(), request, destination, {},
                  "git -c uploadpack.allowAnySHA1InWant=true upload-pack", should_continue);
}

LocalCiSink::LocalCiSink(const CiRunnerOptions& options, const CiPreparedJob& prepared)
    : options_(options), prepared_(prepared) {}

LocalCiSink::~LocalCiSink() {
  if (log_fd_ >= 0) ::close(log_fd_);
}

void LocalCiSink::write(const CiRunRecord& record, bool force) {
  if (lease_lost_) return;
  const std::uint64_t now = nowEpoch();
  if (!force && now - last_write_ < 3) return;  // bound fsync churn on chatty steps
  last_write_ = now;
  CiRunRecord copy = record;
  copy.heartbeat_epoch_seconds = now;
  try {
    // A run that has its final result, or has gone to another attempt, is not
    // this runner's any more.
    if (writeCiRunRecord(options_.state_root, copy) != CiRecordWrite::kStored) lease_lost_ = true;
  } catch (const std::exception&) {
    // A dropped heartbeat only delays liveness; the terminal write is authoritative.
  }
}

void LocalCiSink::keepAlive(bool force) {
  if (lease_lost_ || !options_.keep_alive) return;
  const std::uint64_t now = nowEpoch();
  if (!force && now - last_keep_alive_ < std::max(1u, options_.keep_alive_seconds)) return;
  last_keep_alive_ = now;
  try {
    if (!options_.keep_alive()) lease_lost_ = true;
  } catch (const std::exception&) {
    // A failed renewal is retried at the next heartbeat; only an explicit
    // "lost" answer gives the job up.
  }
}

void LocalCiSink::runStarted(const CiRunRecord& record) {
  prepareCiRunDirectory(options_.state_root, record.project_name, record.run_id);
  last_keep_alive_ = nowEpoch();
  write(record, true);
  if (options_.on_run_started) options_.on_run_started();
}

void LocalCiSink::stepStarted(const CiRunRecord& record, std::size_t index) {
  if (log_fd_ >= 0) ::close(log_fd_);
  log_fd_ = -1;
  if (lease_lost_) return;
  const std::filesystem::path run_dir =
      prepareCiRunDirectory(options_.state_root, record.project_name, record.run_id);
  const std::filesystem::path log_path = run_dir / "steps" / (std::to_string(index) + ".log");
  log_fd_ = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
}

void LocalCiSink::appendLog(std::size_t, std::string_view bytes) {
  if (log_fd_ < 0 || lease_lost_) return;
  try {
    appendAllBytes(log_fd_, bytes, "a step log");
  } catch (const std::exception& error) {
    // What is there is the beginning of the output. Going on after a gap that
    // nobody can see would make it something the step never wrote.
    std::cerr << "ck-ci-runnerd: the rest of a step's output is not kept: " << error.what() << "\n";
    ::close(log_fd_);
    log_fd_ = -1;
  }
}

void LocalCiSink::stepFinished(const CiRunRecord& record, std::size_t) {
  if (log_fd_ >= 0) ::close(log_fd_);
  log_fd_ = -1;
  write(record, true);
}

void LocalCiSink::heartbeat(const CiRunRecord& record) {
  keepAlive(false);
  write(record, false);
}

void LocalCiSink::progress(const CiRunRecord& record) { write(record, true); }

bool LocalCiSink::stopping() const {
  try {
    return options_.stop_requested && options_.stop_requested();
  } catch (const std::exception&) {
    return false;
  }
}

bool LocalCiSink::cancelRequested() {
  if (stopping()) return true;
  try {
    return isCiCancelRequested(options_.state_root, prepared_.job.project_name, prepared_.job.job_id);
  } catch (const std::exception&) {
    return false;
  }
}

bool LocalCiSink::leaseLost() { return lease_lost_; }

CiArtifactRecord LocalCiSink::putArtifact(const CiArtifact& artifact, const std::filesystem::path& bundle,
                                          const std::string& note, bool release) {
  // Staged now, committed at finish: a release asset only if the whole run
  // succeeds, a CI artifact in any case.
  CiDeclaredOutput output{artifact.name, release, artifact.retention_days, note};
  CiArtifactRecord provisional;
  provisional.name = artifact.name;
  provisional.note = note;
  if (note.empty() && !lease_lost_) {
    stageCiFile(options_.state_root, prepared_.job.project_name, prepared_.job.job_id,
                release ? CiUploadKind::kAsset : CiUploadKind::kArtifact, artifact.name, bundle);
    provisional.bytes = std::filesystem::file_size(bundle);
    provisional.sha256 = sha256HexOfFile(bundle);
  }
  outputs_.push_back(std::move(output));
  return provisional;
}

void LocalCiSink::putPagesSite(const std::filesystem::path& site) { site_ = site; }

CiRunRecord LocalCiSink::finish(CiRunRecord record) {
  if (log_fd_ >= 0) ::close(log_fd_);
  log_fd_ = -1;
  if (lease_lost_) {
    record.status = CiRunStatus::Error;
    record.detail = "this runner lost its lease on the job; it was requeued";
    return record;
  }
  bool operator_cancel = false;
  try {
    operator_cancel = isCiCancelRequested(options_.state_root, prepared_.job.project_name, prepared_.job.job_id);
  } catch (const std::exception&) {
  }
  if (stopping() && !operator_cancel && record.status != CiRunStatus::Success && options_.give_back) {
    // Shutting down mid-run: the stop (or the service manager's signal to the
    // step) ended the run, not the build itself. Hand the job back for the
    // next runner instead of committing a cancel or a failure nobody caused;
    // the requeue rewrites the run as Pending, keeps this attempt's step logs
    // aside, and drops anything it staged.
    bool given_back = false;
    try {
      given_back = options_.give_back();
    } catch (const std::exception&) {
    }
    lease_lost_ = true;  // either way this runner no longer owns the job
    record.status = CiRunStatus::Pending;
    record.detail = given_back ? "handed back: the runner is shutting down"
                               : "this runner lost its lease on the job; it was requeued";
    return record;
  }
  if (options_.hold_for_commit) {
    bool held = true;
    try {
      held = options_.hold_for_commit();
    } catch (const std::exception&) {
      // A failed renewal leaves the ordinary lease in place; commit anyway.
    }
    if (!held) {
      lease_lost_ = true;
      record.status = CiRunStatus::Error;
      record.detail = "this runner lost its lease on the job; it was requeued";
      return record;
    }
  }
  CiCommitPolicy policy;
  policy.state_root = options_.state_root;
  policy.repository = options_.repository;
  policy.pages_root = options_.pages_root;
  policy.pages_keep_versions = options_.pages_keep_versions;
  policy.artifact_retention_days = options_.artifact_retention_days;
  policy.artifact_max_retention_days = options_.artifact_max_retention_days;
  policy.artifact_max_bytes = options_.artifact_max_bytes;
  const auto stored = commitCiRun(policy, prepared_, std::move(record), outputs_, site_);
  try {
    finalizeCiParentForChild(policy, prepared_.job);
  } catch (const std::exception& error) {
    std::cerr << "ck-ci-runnerd: workflow publication deferred: " << error.what() << "\n";
  }
  return stored;
}

CiJobRequest ciWorkflowChildRequest(const std::filesystem::path& repository, const CiJobRequest& parent,
                                    const CiJob& job, std::string id) {
  CiJobRequest child = parent;
  child.job_id = std::move(id);
  child.parent_run_id = parent.job_id;
  child.workflow_job = job.name;
  child.runs_on = job.runs_on;
  child.optional = job.optional;
  child.needs.clear();
  child.artifact_sources.clear();
  child.reused_results.clear();
  if (!job.dependency_lock.empty())
    child.dependency_lock_sha256 = readCiDependencyCommitLock(repository, parent.commit_id, job.dependency_lock).lock.sha256;
  return child;
}

void enqueueCiWorkflow(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                       CiJobRequest parent) {
  // What cannot be read stops here and is told to whoever asked for the run.
  const auto text = readWorkflowBlob(repository, parent.commit_id);
  std::optional<CiWorkflow> workflow;
  try {
    if (text) workflow = parseCiWorkflow(*text);
  } catch (const std::exception&) {
    // An invalid definition is queued like any other: the run gets the ordinary
    // error record when a runner prepares it.
  }
  parent.runs_on = workflow ? workflow->runs_on : std::vector<std::string>{};
  parent.auto_cancel = parent.auto_cancel && (!workflow || workflow->auto_cancel);
  if (!workflow || workflow->version == 1) {
    try {
      if (workflow) parent.sisters = resolveSisters(repository, parent.project_name, *workflow);
    } catch (const std::exception&) {
      // Resolved again, and reported, when the job is prepared.
    }
    enqueueCiJob(state_root, parent);
    return;
  }
  const auto preparation = prepareCiJob(repository, parent, true);
  if (!preparation.prepared) {
    // Keep the normal queue policy (including superseding older branch runs)
    // for skipped/error outcomes that need no distributed execution.
    enqueueCiJob(state_root, parent);
    return;
  }
  parent.sisters = preparation.prepared->job.sisters;
  std::map<std::string, std::string> ids;
  const auto new_ids = nextCiIds(state_root, workflow->jobs.size());
  for (std::size_t index = 0; index < new_ids.size(); ++index) ids.emplace(workflow->jobs[index].name, new_ids[index]);
  std::vector<CiJobRequest> children;
  for (const auto& job : workflow->jobs) {
    auto child = ciWorkflowChildRequest(repository, parent, job, ids.at(job.name));
    for (const auto& dependency : job.needs) child.needs.push_back(ids.at(dependency));
    for (const auto& needed : job.needs_artifacts) child.artifact_sources.push_back(CiJobRun{needed, ids.at(needed)});
    children.push_back(std::move(child));
  }
  enqueueCiWorkflowJobs(state_root, parent, children);
}

std::string triggerCiWorkflow(const std::filesystem::path& state_root,
                              const std::filesystem::path& repository,
                              std::string_view project_name,
                              std::string_view ref,
                              std::string_view client_id) {
  if (!isValidProjectName(project_name)) throw std::invalid_argument("invalid project name");
  if (!isValidClientId(client_id)) throw std::invalid_argument("invalid client id");
  if (!isProjectCiEnabled(state_root, project_name)) {
    throw std::runtime_error("CI is not enabled for project '" + std::string(project_name) + "'");
  }
  std::string resolved_ref(ref);
  if (resolved_ref.empty()) {
    const auto def = defaultBranch(repository);
    if (!def.has_value()) throw std::runtime_error("repository has no valid default branch");
    resolved_ref = "refs/heads/" + *def;
  } else if (resolved_ref.rfind("refs/", 0) != 0) {
    resolved_ref = "refs/heads/" + resolved_ref;
  }
  const auto rev = runProcess(
      {"git", "--no-optional-locks", "--git-dir", repository.string(),
       "rev-parse", "--verify", "--end-of-options", resolved_ref + "^{commit}"},
      kProcessTimeout, 256);
  if (rev.timed_out || rev.exit_code != 0) {
    throw std::runtime_error("could not resolve ref '" + resolved_ref + "' to a commit");
  }
  std::string commit = rev.output;
  while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
  if (!isValidObjectId(commit)) throw std::runtime_error("resolved commit id is invalid");

  const auto workflow_text = readWorkflowBlob(repository, commit);
  if (!workflow_text.has_value()) throw std::runtime_error("commit has no .ckgit/ci.yml workflow");
  const auto workflow = parseCiWorkflow(*workflow_text);
  if (!workflow.workflow_dispatch) {
    throw std::runtime_error("workflow does not enable on.workflow_dispatch");
  }
  CiJobRequest job;
  job.job_id = nextCiId(state_root);
  job.project_name = std::string(project_name);
  job.ref = resolved_ref;
  job.commit_id = commit;
  job.client_id = std::string(client_id);
  job.queued_epoch_seconds = nowEpoch();
  job.auto_cancel = false;
  enqueueCiWorkflow(state_root, repository, job);
  return job.job_id;
}

std::string rerunCiWorkflow(const std::filesystem::path& state_root,
                            const std::filesystem::path& repository,
                            std::string_view project_name,
                            std::string_view run_id,
                            std::string_view job_name,
                            std::string_view client_id) {
  CiRerunRequest request;
  request.project_name = std::string(project_name);
  request.run_id = std::string(run_id);
  request.scope = job_name.empty() ? CiRerunScope::kRun : CiRerunScope::kJob;
  request.job_name = std::string(job_name);
  request.client_id = std::string(client_id);
  return rerunCi(state_root, repository, request).run_id;
}

CiRepositorySchedules readCiSchedules(const std::filesystem::path& repository) {
  const auto ask = [&repository](std::vector<std::string> question) -> std::string {
    std::vector<std::string> argv = {"git", "--no-optional-locks", "--git-dir", repository.string()};
    argv.insert(argv.end(), question.begin(), question.end());
    const auto answer = runProcess(argv, kProcessTimeout, 4096);
    if (answer.timed_out) throw std::runtime_error("git did not answer in time");
    if (answer.exit_code != 0) return {};
    return firstLine(answer.output);
  };
  CiRepositorySchedules found;
  found.ref = ask({"symbolic-ref", "HEAD"});
  if (found.ref.rfind("refs/heads/", 0) != 0) return found;
  found.commit_id = ask({"rev-parse", "--verify", "--end-of-options", found.ref + "^{commit}"});
  if (!isValidObjectId(found.commit_id)) return found;
  const auto text = readWorkflowBlob(repository, found.commit_id);
  if (!text.has_value()) return found;
  try {
    found.schedules = parseCiWorkflow(*text).schedules;
  } catch (const std::exception&) {
    // An invalid workflow is reported by the runs of its pushes.
  }
  return found;
}

CiRunRecord runCiWorkflow(const CiRunnerOptions& options, CiSandboxReport* sandbox) {
  if (!isValidProjectName(options.project_name)) throw std::runtime_error("ci runner: invalid project name");
  CiJobRequest job;
  job.job_id = options.run_id.empty() ? nextCiId(options.state_root) : options.run_id;
  job.project_name = options.project_name;
  job.ref = options.ref;
  job.commit_id = options.commit_id;
  job.client_id = options.client_id.empty() ? std::string(kCiPrimaryRunnerName) : options.client_id;
  job.queued_epoch_seconds = nowEpoch();
  job.attempt = options.attempt;
  job.parent_run_id = options.parent_run_id;
  job.workflow_job = options.workflow_job;
  job.needs = options.needs;
  // A claimed job carries what was fixed when it was queued: its sister
  // commits, the artifacts it takes, the run it repeats.
  if (!options.run_id.empty() && !options.state_root.empty()) {
    if (const auto claim = loadCiClaim(options.state_root, options.run_id);
        claim && claim->job.project_name == job.project_name && claim->job.commit_id == job.commit_id &&
        claim->job.attempt == job.attempt)
      job = claim->job;
  }

  // A cancel requested while the job was still queued ends it before anything
  // is read: no workflow, no sandbox probe, no checkout.
  try {
    if (isCiCancelRequested(options.state_root, options.project_name, job.job_id)) {
      return recordCiOutcome(options.state_root, job, CiRunStatus::Cancelled, "cancelled before it started");
    }
  } catch (const std::exception&) {
  }
  const CiPreparation preparation = prepareCiJob(options.repository, job);
  if (!preparation.prepared.has_value()) {
    return recordCiOutcome(options.state_root, job, preparation.status, preparation.detail);
  }

  CiExecutionOptions execution;
  execution.runner = kCiPrimaryRunnerName;
  execution.build_root = options.build_root;
  execution.timeout_seconds = options.timeout_seconds;
  execution.max_log_bytes = options.max_log_bytes;
  execution.allow_network = options.allow_network;
  execution.keep_scratch = options.keep_scratch;
  execution.artifact_max_bytes = options.artifact_max_bytes;
  execution.cache_root = options.cache_root;
  execution.extra_env = options.extra_env;
  execution.require_sandbox = options.require_sandbox;
  // The primary's places: the private state root (spool, run records, other
  // projects' releases), Pages, and the bare-repository root (every hosted
  // project's real Git data; sisters are the sanctioned, read-only way to reach
  // another one), plus what the caller knows of.
  execution.hidden_paths = options.hidden_paths;
  execution.visible_paths = options.visible_paths;
  execution.hidden_paths.push_back(options.state_root);
  execution.hidden_paths.push_back(options.pages_root);
  if (!options.repository.empty()) execution.hidden_paths.push_back(options.repository.parent_path());

  LocalCiSource source(options.repository, options.project_name, options.state_root);
  LocalCiSink sink(options, *preparation.prepared);
  return executeCiJob(*preparation.prepared, execution, source, sink, sandbox);
}

}  // namespace ckgit
