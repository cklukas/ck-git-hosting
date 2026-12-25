// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <fstream>
#include <sstream>
#include <pwd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#ifdef __APPLE__
#include <sys/mount.h>
#endif
#include <unistd.h>
#include <vector>

#include "ckgit/ci_gateway.hpp"
#include "ckgit/ci_manual.hpp"
#include "ckgit/ci_remote.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_schedule.hpp"
#include "ckgit/ci_step.hpp"
#include "ckgit/ci_results.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/dir_watch.hpp"
#include "ckgit/install_layout.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/process.hpp"
#include "ckgit/macos_vm_storage.hpp"
#include "ckgit/macos_native.hpp"
#include "ckgit/text.hpp"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include "ckgit/macos_vm_workspace.hpp"
#include "ckgit/macos_sdk_guard.hpp"
#include "ckgit/until_ready.hpp"
#include "../ci-vm-host-macos/run_job.hpp"
#endif

namespace {

#ifdef __APPLE__
struct BrokerLock {
  int fd = -1;
  ~BrokerLock() { if (fd >= 0) ::close(fd); }
};

// Shared by serve and check: readiness and exclusive ownership must follow the
// same path. The optional SDK guard is verified immediately before claims. What
// is quick comes first: reading the SDK image takes minutes, and a supervisor
// that is not ready must be able to say so before that.
void prepareNativeBroker(const ckgit::RunnerConfig& config, const std::filesystem::path& config_path,
                         ckgit::MacosImageDigest& image_digest, BrokerLock& lock,
                         std::unique_ptr<ckgit::MacosSdkGuard>& sdk_guard) {
  if (!config.macos_native_socket) throw std::runtime_error("native macOS supervisor is not configured");
  if (lock.fd >= 0) { ::close(lock.fd); lock.fd = -1; }
  sdk_guard.reset();
  if (config.macos_sdk_mount) {
    sdk_guard = std::make_unique<ckgit::MacosSdkGuard>(config_path, *config.macos_sdk_mount,
                                                      *config.macos_sdk_image, *config.macos_sdk_sha256);
  }
  ckgit::macNativeReady(*config.macos_native_socket, config.build_root);
  if (sdk_guard) {
    sdk_guard->verifyImage(image_digest);
    ckgit::macNativeReady(*config.macos_native_socket, config.build_root);  // Still, after those minutes.
  }
  lock.fd = ::open((config.macos_native_socket->string()+".broker-lock").c_str(), O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  struct stat info{};
  if (lock.fd < 0 || ::fstat(lock.fd,&info)!=0 || !S_ISREG(info.st_mode) ||
      info.st_uid!=::geteuid() || info.st_nlink!=1 || ::flock(lock.fd,LOCK_EX|LOCK_NB)!=0)
    throw std::runtime_error("native runner is already active or its broker lock is unavailable");
}

std::filesystem::path validateVmBuildRoot(const std::filesystem::path& build,
                                          const std::filesystem::path& base,
                                          const std::filesystem::path& work) {
  const auto resolved = std::filesystem::canonical(build);
  if (resolved != build.lexically_normal()) throw std::runtime_error("VM runner build root contains symlinks");
  struct stat info {};
  if (::lstat(resolved.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid())
    throw std::runtime_error("VM runner build root must be an owned directory");
  const auto overlaps = [](const std::filesystem::path& a, const std::filesystem::path& b) {
    auto left = a.begin(); auto right = b.begin();
    while (left != a.end() && right != b.end() && *left == *right) { ++left; ++right; }
    return left == a.end() || right == b.end();
  };
  if (overlaps(resolved, base.lexically_normal()) || overlaps(resolved, work.lexically_normal()))
    throw std::runtime_error("VM base, work root and runner build root must be separate");
  return resolved;
}
#endif

volatile std::sig_atomic_t g_stop = 0;
void onStop(int) { g_stop = 1; }

// Everything of the server's a step must not see: all that its configuration
// names, whatever it is for, and the configuration itself with what is kept
// beside it (the device keys, the settings of other services).
std::vector<std::filesystem::path> serverPlaces(const ckgit::ServerConfig& config, const std::filesystem::path& config_path) {
  std::vector<std::filesystem::path> places = config.paths;
  places.push_back(ckgit::ciPrivateDirectory(std::filesystem::absolute(config_path)));
  places.push_back(ckgit::ciPrivateDirectory(config.control_socket));
  if (config.backup.copy_key) places.push_back(ckgit::ciPrivateDirectory(*config.backup.copy_key));
  return places;
}

int usage(std::ostream& out, int code) {
  out << "usage:\n"
         "  ck-ci-runnerd serve --config FILE [--once]\n"
         "  ck-ci-runnerd serve --remote --config RUNNER.INI [--once]\n"
         "  ck-ci-runnerd register --server USER@HOST --name NAME [--config RUNNER.INI]\n"
         "                         [--home DIR] [--account USER] [--force]\n"
#ifdef __APPLE__
         "  ck-ci-runnerd check --config RUNNER.INI\n"
         "  ck-ci-runnerd configure-macos-vm --config RUNNER.INI --base DIR --work-root DIR\n"
         "                                  [--min-free-gib N]\n"
         "  ck-ci-runnerd status-macos-vm --config RUNNER.INI\n"
#endif
         "  ck-ci-runnerd gateway --config FILE --runner ID --command 'ckgit-runner 1 ...'\n"
         "  ck-ci-runnerd run --repo DIR --commit ID --project NAME --state-root DIR\n"
         "                    --build-root DIR [--ref REF] [--timeout SECONDS]\n"
         "                    [--max-log-bytes N] [--allow-network] [--keep-scratch]\n"
         "                    [--env KEY=VALUE ...]\n"
         "\n"
         "serve consumes the CI job spool and runs each job; run executes one job\n"
         "directly. Each step is sandboxed and the result is recorded under the state\n"
         "root (a run.ini plus per-step logs).\n";
  return code;
}

// Evaluates `on.schedule` once a minute, whatever job is running meanwhile. The
// clock is read again after every short wait, so a clock that is set, or a
// machine that slept, is noticed at once.
class ScheduleThread {
 public:
  ScheduleThread(const std::filesystem::path& state_root, const std::filesystem::path& repo_root)
      : scheduler_(state_root, repo_root), thread_([this] { run(); }) {}
  ~ScheduleThread() {
    stop_ = true;
    thread_.join();
  }

 private:
  void run() {
    std::optional<std::uint64_t> evaluated;
    std::string last_failure;
    while (g_stop == 0 && !stop_) {
      const auto now = static_cast<std::uint64_t>(std::time(nullptr));
      if (evaluated != now / 60) {
        evaluated = now / 60;
        try {
          const auto result = scheduler_.evaluate(now);
          for (const auto& [project, job] : result.queued) say(std::cout, "scheduled " + project + " " + job);
          for (const auto& problem : result.problems) say(std::cerr, "schedule: " + problem);
          last_failure.clear();
        } catch (const std::exception& error) {
          if (last_failure != error.what()) say(std::cerr, error.what());
          last_failure = error.what();
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }
  // One write per line: the main thread reports its runs meanwhile.
  static void say(std::ostream& out, const std::string& line) {
    out << ("ck-ci-runnerd: " + line + "\n") << std::flush;
  }

  ckgit::CiScheduler scheduler_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

// Consumes the spool: claim the oldest job, resolve its bare repository from the
// configured repo root, run it, then release it. When the spool is empty it
// waits for a change notification on the queue directories (inotify), with a
// slow safety rescan behind it, instead of polling. Stops promptly on
// SIGTERM/SIGINT. With `once`, drains the current spool and returns instead of
// waiting (a cron-style single pass, and how tests drive it).
int serve(const std::filesystem::path& config_path, bool once) {
  const ckgit::ServerConfig config = ckgit::loadServerConfig(config_path);
  if (!config.state_root.has_value() || config.state_root->empty()) {
    std::cerr << "ck-ci-runnerd: serve requires state_root in the configuration\n";
    return 2;
  }
  if (!config.ci_build_root.has_value()) {
    std::cerr << "ck-ci-runnerd: serve requires ci_build_root in the configuration\n";
    return 2;
  }
  std::string missing;
  if (!config.ci_allow_degraded && !ckgit::ciSandboxAvailable(&missing)) {
    std::cerr << "ck-ci-runnerd: the step sandbox is unavailable on this host (" << missing
              << "); refusing to run jobs without it (set ci_allow_degraded=true in server.ini to accept that)\n";
    return 1;
  }
  const std::filesystem::path state_root = *config.state_root;
  ckgit::recordRuntimeComponent(state_root, "ck-ci-runnerd", ckgit::buildVersion());
  const std::filesystem::path repo_root = config.repo_root;
  const std::filesystem::path build_root = *config.ci_build_root;
  const std::vector<std::filesystem::path> service_places = serverPlaces(config, config_path);
  // Where notifications are unavailable the rescan is the only way to notice a
  // job, so it falls back to the old, short poll interval.
  const unsigned fallback_poll = config.ci_poll_seconds.value_or(5);
  const unsigned cleanup_interval = config.ci_cleanup_interval_seconds.value_or(3600);

  const auto nowEpoch = []() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
  };
  std::uint64_t last_sweep = 0;
  const auto maybeSweep = [&](bool force) {
    const std::uint64_t now = nowEpoch();
    if (!force && last_sweep != 0 && now - last_sweep < cleanup_interval) return;
    last_sweep = now;
    ckgit::CiArtifactSweepOptions sweep;
    sweep.now_epoch_seconds = now;
    sweep.max_total_bytes =
        config.ci_artifact_max_total_bytes.value_or(static_cast<unsigned long long>(10) << 30);
    sweep.max_project_bytes =
        config.ci_artifact_max_project_bytes.value_or(static_cast<unsigned long long>(2) << 30);
    sweep.runs_keep = config.ci_runs_keep.value_or(200);
    sweep.keep_latest = config.ci_artifact_keep_latest.value_or(true);
    if (config.ci_cache_root) sweep.cache_root = *config.ci_cache_root;
    try {
      ckgit::sweepCiArtifacts(state_root, sweep);
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: artifact sweep failed: " << error.what() << "\n";
    }
  };

  std::signal(SIGTERM, onStop);
  std::signal(SIGINT, onStop);

  ckgit::DirectoryWatch watch;
  try {
    const ckgit::CiQueuePaths queue = ckgit::ensureCiQueueDirectories(state_root);
    watch.add(queue.spool);
    watch.add(queue.working);
  } catch (const std::exception& error) {
    std::cerr << "ck-ci-runnerd: could not prepare the CI queue: " << error.what() << "\n";
  }
  const unsigned rescan = watch.active() ? config.ci_rescan_seconds.value_or(300) : fallback_poll;
  const unsigned lease_seconds = config.ci_lease_seconds.value_or(ckgit::kCiDefaultLeaseSeconds);
  const unsigned max_attempts = config.ci_max_attempts.value_or(ckgit::kCiDefaultMaxAttempts);
  // The primary claims a new job only after it waited this long without a
  // free secondary runner taking it.
  const std::chrono::milliseconds claim_delay(config.ci_claim_delay_ms.value_or(1000));
  std::optional<std::chrono::milliseconds> claim_retry;

  // Requeues jobs whose runner was lost (its lease lapsed). On start-up the
  // primary's own earlier leases count as lapsed too: whatever this runner was
  // doing before it restarted is no longer running.
  std::optional<std::uint64_t> next_lease_expiry;
  const auto reapLeases = [&](bool restarted) {
    try {
      ckgit::CiReapOptions reap;
      reap.max_attempts = max_attempts;
      reap.queue_timeout_seconds = config.ci_queue_timeout_seconds.value_or(0);
      if (restarted) reap.restarted_runner = ckgit::kCiPrimaryRunnerName;
      const ckgit::CiReapResult result = ckgit::reapCiLeases(state_root, reap);
      next_lease_expiry = result.next_expiry_epoch_seconds;
      for (const std::string& id : result.requeued) {
        std::cout << "ck-ci-runnerd: requeued " << id << " (its runner was lost)\n";
      }
      for (const std::string& id : result.cancelled) {
        std::cout << "ck-ci-runnerd: cancelled " << id << " (its runner was lost)\n";
      }
      for (const std::string& id : result.failed) {
        std::cout << "ck-ci-runnerd: gave up on " << id << " (its runner was lost on the last attempt)\n";
      }
      for (const std::string& id : result.timed_out) {
        std::cout << "ck-ci-runnerd: gave up on " << id << " (no runner took it in time)\n";
      }
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: could not check CI leases: " << error.what() << "\n";
    }
  };
  reapLeases(true);
  if (!once && !watch.active()) {
    std::cerr << "ck-ci-runnerd: warning: spool notifications unavailable — rescanning every " << rescan
              << "s\n";
  }
  // Waits until the queue changes, the next safety rescan, repeated publication
  // or maintenance sweep is due, or a stop is requested. Waiting happens in short slices only so a
  // signal is noticed promptly; the spool itself is not read while waiting.
  const auto waitForWork = [&]() {
    const auto start = std::chrono::steady_clock::now();
    auto deadline = start + std::chrono::seconds(rescan);
    if (claim_retry.has_value() && start + *claim_retry < deadline) {
      // A queued job becomes eligible for the primary when its delay is over.
      deadline = start + *claim_retry;
    }
    if (next_lease_expiry.has_value()) {
      // Wake one second after the earliest lease lapses, to requeue it.
      const std::uint64_t now = nowEpoch();
      const auto lapse_in =
          std::chrono::seconds(*next_lease_expiry + 1 > now ? *next_lease_expiry + 1 - now : 0);
      if (start + lapse_in < deadline) deadline = start + lapse_in;
    }
    try {
      if (const auto due = ckgit::nextCiPublicationAttempt(state_root)) {
        // One that is overdue could not even be tried (the repositories' disk
        // is not there, say): look again soon, but not all the time.
        const std::uint64_t now = nowEpoch();
        const auto due_in = std::chrono::seconds(std::max<std::uint64_t>(*due > now ? *due - now : 0, 5));
        if (start + due_in < deadline) deadline = start + due_in;
      }
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: could not look for results to publish: " << error.what() << "\n";
    }
    if (last_sweep != 0) {
      const std::uint64_t now = nowEpoch();
      const std::uint64_t due = last_sweep + cleanup_interval;
      const auto sweep_in = std::chrono::seconds(due > now ? due - now : 0);
      if (start + sweep_in < deadline) deadline = start + sweep_in;
    }
    while (g_stop == 0) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (remaining <= std::chrono::milliseconds::zero()) return;
      if (watch.wait(std::min(remaining, std::chrono::milliseconds(500)))) return;
    }
  };

  // Runs asked for in the dashboard, which must not queue them itself.
  const auto manualAnswered = [&config](const ckgit::CiManualRequest& request) {
    std::string line = "ck-ci-runnerd: dashboard request for " + request.project_name + ": ";
    if (request.state == ckgit::CiManualState::kQueued) line += "queued " + request.result_run_id;
    else if (request.state == ckgit::CiManualState::kActive) line += "already under way in " + request.result_run_id;
    else line += "refused: " + request.message;
    std::cout << line + "\n" << std::flush;
    if (config.control_socket.empty()) return;
    try {
      ckgit::forwardControlRpc(config.control_socket, "ci-runner", "refresh", {request.project_name}, nullptr,
                               std::chrono::seconds(2));
    } catch (const std::exception&) {
    }
  };
  std::optional<ckgit::CiManualService> manual;
  try {
    if (once) for (const auto& request : ckgit::handleCiManualRequests(state_root, repo_root)) manualAnswered(request);
    else manual.emplace(state_root, repo_root, manualAnswered, [](const std::string& problem) {
      std::cerr << "ck-ci-runnerd: " + problem + "\n" << std::flush;
    });
  } catch (const std::exception& error) {
    std::cerr << "ck-ci-runnerd: " << error.what() << "\n";
  }

  ckgit::CiCommitPolicy publication;
  publication.state_root = state_root;
  publication.pages_root = config.pages_root.value_or(std::filesystem::path{});
  publication.pages_keep_versions = config.pages_keep_versions.value_or(3);
  publication.artifact_retention_days = config.ci_artifact_retention_days.value_or(7);
  publication.artifact_max_retention_days = config.ci_artifact_max_retention_days.value_or(90);
  publication.artifact_max_bytes = config.ci_artifact_max_bytes.value_or(static_cast<unsigned long long>(256) << 20);
  // Not with `once`: a pass over what is queued now has no part in what is due.
  std::optional<ScheduleThread> schedules;
  if (!once) schedules.emplace(state_root, repo_root);
  bool warned_degraded = false;
  bool warned_loopback = false;
  while (g_stop == 0) {
    reapLeases(false);
    try {
      for (const auto& error : ckgit::recoverCiWorkflowResults(publication, repo_root))
        std::cerr << "ck-ci-runnerd: workflow publication: " << error << "\n";
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: workflow recovery: " << error.what() << "\n";
    }
    std::optional<ckgit::CiJobRequest> job;
    std::string lease_token;
    try {
      ckgit::CiClaimOptions claim_options;
      claim_options.protocol_version = 2;
      claim_options.labels = config.ci_runner_labels;
      claim_options.lease_seconds = lease_seconds;
      claim_options.min_age = claim_delay;
      if (std::optional<ckgit::CiClaim> claim = ckgit::claimCiJob(state_root, claim_options, &claim_retry)) {
        job = claim->job;
        lease_token = claim->lease.token;
      }
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: could not read the spool: " << error.what() << "\n";
    }
    if (!job.has_value()) {
      if (once && !claim_retry.has_value()) {
        maybeSweep(true);  // a final maintenance pass before draining out
        break;
      }
      if (once) {
        // A queued job is still inside its claim delay: drain it too.
        std::this_thread::sleep_for(*claim_retry + std::chrono::milliseconds(10));
        continue;
      }
      maybeSweep(false);
      waitForWork();
      continue;
    }
    ckgit::CiRunnerOptions options;
    options.repository = repo_root / (job->project_name + ".git");
    options.project_name = job->project_name;
    options.ref = job->ref;
    options.commit_id = job->commit_id;
    options.run_id = job->job_id;
    options.parent_run_id = job->parent_run_id;
    options.workflow_job = job->workflow_job;
    options.needs = job->needs;
    options.client_id = job->client_id;
    options.attempt = job->attempt;
    options.state_root = state_root;
    options.build_root = build_root;
    options.timeout_seconds = config.ci_timeout_seconds.value_or(1800);
    options.max_log_bytes = config.ci_max_log_bytes.value_or(1u << 20);
    options.allow_network = config.ci_allow_network;
    options.artifact_retention_days = config.ci_artifact_retention_days.value_or(7);
    options.artifact_max_retention_days = config.ci_artifact_max_retention_days.value_or(90);
    options.artifact_max_bytes = static_cast<std::size_t>(
        config.ci_artifact_max_bytes.value_or(static_cast<unsigned long long>(256) << 20));
    options.pages_root = config.pages_root.value_or(std::filesystem::path{});
    options.pages_keep_versions = config.pages_keep_versions.value_or(3);
    options.cache_root = config.ci_cache_root.value_or(std::filesystem::path{});
    options.require_sandbox = !config.ci_allow_degraded;
    options.hidden_paths = service_places;
    options.visible_paths = config.ci_host_paths;
    {
      const std::string job_id = job->job_id;
      options.keep_alive = [state_root, job_id, lease_token, lease_seconds]() {
        return ckgit::renewCiLease(state_root, job_id, lease_token, lease_seconds);
      };
      options.keep_alive_seconds = std::max(1u, lease_seconds / 6);
      options.hold_for_commit = [state_root, job_id, lease_token, lease_seconds]() {
        return ckgit::renewCiLease(state_root, job_id, lease_token,
                                   std::max(lease_seconds, ckgit::kCiCommitLeaseSeconds));
      };
      // A stop (a restart or package upgrade) hands the job back to the queue,
      // the same as a remote runner does, rather than failing the run.
      options.stop_requested = []() { return g_stop != 0; };
      options.give_back = [state_root, job_id, lease_token]() {
        return ckgit::abandonCiJob(state_root, job_id, lease_token, ckgit::kCiPrimaryRunnerName);
      };
    }
    if (!config.control_socket.empty()) {
      // Refresh the dashboard as soon as the run publishes itself as Running, so
      // a new run appears within seconds rather than at the next periodic sweep.
      const std::filesystem::path socket = config.control_socket;
      const std::string project = job->project_name;
      options.on_run_started = [socket, project]() {
        try {
          ckgit::forwardControlRpc(socket, "ci-runner", "refresh", {project}, nullptr,
                                   std::chrono::seconds(2));
        } catch (const std::exception&) {
        }
      };
    }
    try {
      ckgit::CiSandboxReport sandbox;
      const ckgit::CiRunRecord record = ckgit::runCiWorkflow(options, &sandbox);
      if (sandbox.probed && !sandbox.namespaces_available && !warned_degraded) {
        std::cerr << "ck-ci-runnerd: warning: the step sandbox is unavailable (" << sandbox.failure
                  << ") — steps run without network/mount isolation\n";
        warned_degraded = true;
      }
      if (sandbox.namespaces_available && !sandbox.loopback_available && !warned_loopback) {
        std::cerr << "ck-ci-runnerd: warning: could not bring up loopback inside the isolated network "
                     "namespace — steps cannot reach 127.0.0.1/::1\n";
        warned_loopback = true;
      }
      std::cout << "ck-ci-runnerd: " << job->project_name << " " << record.run_id << " "
                << (record.status == ckgit::CiRunStatus::Pending ? std::string("handed back")
                                                                 : std::string(ckgit::ciRunStatusName(record.status)))
                << "\n";
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: run failed for " << job->project_name << ": " << error.what() << "\n";
    }
    try {
      // Only while this runner still holds the lease: a job it lost or gave
      // back may already belong to another runner.
      ckgit::releaseCiClaim(state_root, job->job_id, lease_token);
    } catch (const std::exception& error) {
      std::cerr << "ck-ci-runnerd: could not release job " << job->job_id << ": " << error.what() << "\n";
    }
    if (!config.control_socket.empty()) {
      // Nudge the dashboard to pick up the new run record now, rather than at
      // the next periodic sweep. Best-effort: the sweep is the fallback.
      try {
        ckgit::forwardControlRpc(config.control_socket, "ci-runner", "refresh", {job->project_name},
                                 nullptr, std::chrono::seconds(2));
      } catch (const std::exception&) {
      }
    }
    maybeSweep(false);
  }
  return 0;
}

// Empties a directory without removing it (the runner's build root). Returns
// false when something could not be removed.
bool emptyDirectory(const std::filesystem::path& directory) {
  std::error_code error;
  if (!std::filesystem::exists(directory, error)) return true;
  std::vector<std::filesystem::path> children;
  for (const auto& child : std::filesystem::directory_iterator(directory, error)) children.push_back(child.path());
  bool clean = !error;
  for (const auto& child : children) clean = ckgit::removeCiTree(child) && clean;
  return clean;
}

// A remote runner (see ci_remote.hpp): claims jobs from the main host over
// SSH, runs them in the same sandbox, relays everything back, and keeps
// nothing between jobs. Stops on SIGTERM/SIGINT, handing a job in progress
// back to the queue. With `once`, exits when the queue is empty.
int serveRemote(const std::filesystem::path& config_path, bool once) {
  ckgit::RunnerConfig config = ckgit::loadRunnerConfig(config_path);
  const bool vm_active = config.macos_vm_base.has_value();
  std::signal(SIGTERM, onStop);
  std::signal(SIGINT, onStop);
  std::signal(SIGPIPE, SIG_IGN);
#ifdef __APPLE__
  if (!config.macos_native_socket && !vm_active && !config.allow_degraded) {
    std::cerr << "ck-ci-runnerd: configure a native macOS supervisor or a macOS VM before running jobs "
                 "(or explicitly set ci_allow_degraded=true)\n";
    return 1;
  }
  BrokerLock broker_lock;
  std::unique_ptr<ckgit::MacosVmRunnerLock> vm_lock;
  std::unique_ptr<ckgit::MacosSdkGuard> sdk_guard;
  ckgit::MacosImageDigest image_digest;
  std::filesystem::path vm_helper;
  if (config.macos_native_socket && once) {
    prepareNativeBroker(config, config_path, image_digest, broker_lock, sdk_guard);
  } else if (config.macos_native_socket) {
    // After a restart of the Mac the runner may be here before the supervisor
    // or the SDK's disk image. What it waits for may be in its configuration.
    const auto prepare = [&] {
      auto current = ckgit::loadRunnerConfig(config_path);
      prepareNativeBroker(current, config_path, image_digest, broker_lock, sdk_guard);
      config = std::move(current);
    };
    if (!ckgit::untilReady(std::cerr, "ck-ci-runnerd", prepare, [] { return g_stop != 0; })) return 0;
  } else if (vm_active) {
    ckgit::validateMacosVmStorage(*config.macos_vm_base, *config.macos_vm_work_root, config.macos_vm_min_free_gib);
    validateVmBuildRoot(config.build_root, *config.macos_vm_base, *config.macos_vm_work_root);
    vm_lock = std::make_unique<ckgit::MacosVmRunnerLock>(*config.macos_vm_work_root);
    char self[4096]; uint32_t self_size = sizeof(self);
    if (_NSGetExecutablePath(self, &self_size) != 0) throw std::runtime_error("cannot locate VM runner executable");
    vm_helper = std::filesystem::canonical(self).parent_path() / "ckgit-macos-vm";
    struct stat helper_info{};
    if (::lstat(vm_helper.c_str(), &helper_info) != 0 || !S_ISREG(helper_info.st_mode) ||
        (helper_info.st_uid != ::geteuid() && helper_info.st_uid != 0) ||
        (helper_info.st_mode & 0022) != 0 || ::access(vm_helper.c_str(), X_OK) != 0)
      throw std::runtime_error("the protected Apple VM helper is missing or not executable");
  }
#else
  if (config.macos_native_socket) throw std::runtime_error("native macOS supervisor configuration requires macOS");
  if (vm_active) throw std::runtime_error("macOS VM configuration requires macOS");
#endif
  ckgit::CiRemoteTransport transport(config, config_path);
  std::error_code error;
  if (!vm_active) {
    std::filesystem::create_directories(config.build_root, error);
    if (error) throw std::runtime_error("cannot create runner build root");
  }
#ifdef __APPLE__
  if (vm_active) {
    const auto build_root = validateVmBuildRoot(config.build_root, *config.macos_vm_base, *config.macos_vm_work_root);
    broker_lock.fd = ::open(build_root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat build_info{};
    if (broker_lock.fd < 0 || ::fstat(broker_lock.fd, &build_info) != 0 || build_info.st_uid != ::geteuid() ||
        ::flock(broker_lock.fd, LOCK_EX | LOCK_NB) != 0)
      throw std::runtime_error("VM runner build root is not owned or already in use");
    auto component = build_root.begin();
    if (component != build_root.end() && *component == "/" && ++component != build_root.end() &&
        *component == "Volumes" && ++component != build_root.end()) {
      const auto expected = std::filesystem::path("/Volumes") / *component;
      struct statfs mount {};
      if (::fstatfs(broker_lock.fd, &mount) != 0 || std::filesystem::path(mount.f_mntonname) != expected)
        throw std::runtime_error("the VM runner build volume is not mounted at its expected path");
    }
    // Both the VM root and relay root are locked and validated before any
    // recovery or clone creation. No VM is started during this preflight.
    ckgit::MacosVmWorkspace preflight(*config.macos_vm_base, *config.macos_vm_work_root, config.macos_vm_min_free_gib);
    preflight.removeAfterConfirmedStop();
  }
#endif
  ::chmod(config.build_root.c_str(), config.macos_native_socket ? 0711 : 0700);
#ifdef __APPLE__
  if (vm_active) ckgit::reconcileMacosVmRelays(config.build_root);
#endif
  // A clean runner: whatever a crash or power loss left behind goes first.
  // Recognized VM relays were recovered only after VM workspace preflight;
  // unknown data is still preserved for operator inspection.
  const bool clean_at_start = vm_active ? std::filesystem::is_empty(config.build_root, error) && !error
                                        : emptyDirectory(config.build_root);
  if (!clean_at_start) {
    std::cerr << "ck-ci-runnerd: cannot empty the build root " << config.build_root << "\n";
    return 1;
  }
  std::string missing;
  if (!config.macos_native_socket && !vm_active && !config.allow_degraded && !ckgit::ciSandboxAvailable(&missing)) {
    std::cerr << "ck-ci-runnerd: the step sandbox is unavailable on this host (" << missing
              << "); refusing to run jobs without it (set ci_allow_degraded=true to accept that)\n";
    return 1;
  }
  // A stop does not wait for the end of a long poll.
  const std::function<bool()> running = [] { return g_stop == 0; };
  bool negotiated = false;
  unsigned failures = 0;
  while (g_stop == 0) {
#ifdef __APPLE__
    if (sdk_guard) sdk_guard->verify();
#endif
    ckgit::CiRunnerCommand claim;
    claim.op = ckgit::CiRunnerOp::kClaim;
    claim.wait_seconds = once ? 0 : config.claim_wait_seconds;
    if (!negotiated) {
      negotiated = transport.negotiate(ckgit::hexEncode(ckgit::buildVersion()), running);
      if (negotiated) {
        std::cout << "ck-ci-runnerd: connected to " << config.server << " as " << config.name
                  << " (protocol " << transport.protocolVersion() << ")\n";
      }
    }
    // A job in a VM gets its sources staged beforehand; no artifacts yet.
    claim.artifacts = negotiated && transport.supportsArtifactFetch() && !vm_active;
    const auto answer = negotiated
        ? transport.run(claim, {}, std::chrono::seconds(claim.wait_seconds + 60), running)
        : ckgit::CiRemoteTransport::Result{};
#ifdef __APPLE__
    // A long poll can outlive a mount change. Refuse execution even if the
    // server has just leased a job; the lease will expire without a start.
    if (sdk_guard) sdk_guard->verify();
#endif
    std::optional<ckgit::CiRemoteJob> job;
    bool ok = answer.exit_code == 0;
    if (ok) {
      try {
        job = ckgit::parseCiClaimResponse(answer.output);
      } catch (const std::exception& parse_error) {
        std::cerr << "ck-ci-runnerd: unusable claim answer: " << parse_error.what() << "\n";
        ok = false;
      }
    }
    if (g_stop != 0 && !job) break;
    if (!ok) {
      negotiated = false;
      // Unreachable main host (or asleep, or rebooting): back off, try again.
      ++failures;
      const unsigned delay = std::min(60u, 1u << std::min(failures, 6u));
      for (unsigned tick = 0; tick < delay * 10 && g_stop == 0; ++tick) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (once && failures > 3) return 1;
      continue;
    }
    failures = 0;
    if (!job.has_value()) {
      if (once) break;
      continue;  // the long poll ended without work; ask again
    }
    const std::string run_id = job->prepared.job.job_id;
    std::cout << "ck-ci-runnerd: " << job->prepared.job.project_name << " " << run_id << " claimed (attempt "
              << job->prepared.job.attempt << ")\n";
    ckgit::CiExecutionOptions execution;
    execution.runner = config.name;
    execution.macos_native_socket = config.macos_native_socket;
    execution.build_root = config.build_root;
    execution.timeout_seconds = job->policy.timeout_seconds;
    if (config.timeout_seconds.has_value()) {
      execution.timeout_seconds = std::min(execution.timeout_seconds, *config.timeout_seconds);
    }
    execution.max_log_bytes = static_cast<std::size_t>(job->policy.max_log_bytes);
    execution.allow_network = job->policy.allow_network && config.allow_network;
    execution.artifact_max_bytes = static_cast<std::size_t>(job->policy.artifact_max_bytes);
    execution.cache_root = config.cache_root.value_or(std::filesystem::path{});
    execution.require_sandbox = !config.macos_native_socket && !config.allow_degraded;
    // The runner's own places besides its home: its configuration, its key, and
    // the OpenSSH ControlMaster sockets, through which a step could pass itself
    // off as this runner.
    execution.hidden_paths = {ckgit::ciPrivateDirectory(std::filesystem::absolute(config_path)),
                              ckgit::ciRemoteSshControlDirectory(config.build_root)};
    for (const auto& file : {config.identity, config.known_hosts}) {
      if (file.has_value()) execution.hidden_paths.push_back(ckgit::ciPrivateDirectory(*file));
    }
    execution.visible_paths = config.host_paths;
    ckgit::RemoteCiSource source(transport, run_id, job->token);
    ckgit::RemoteCiSink sink(transport, *job, config.build_root / (run_id + ".relay"), [] { return g_stop != 0; }, vm_active);
    try {
      ckgit::CiSandboxReport sandbox;
      ckgit::CiRunRecord record;
#ifdef __APPLE__
      if (vm_active) {
        auto vm_policy = job->policy;
        vm_policy.timeout_seconds = execution.timeout_seconds;
        vm_policy.allow_network = false;
        const ckgit::CiMacosVmOptions options{vm_helper, *config.macos_vm_base, *config.macos_vm_work_root,
                                            config.build_root, config.macos_vm_min_free_gib};
        record = ckgit::runCiMacosVmJob(job->prepared, vm_policy, source, sink, options);
      } else
#endif
      record = ckgit::executeCiJob(job->prepared, execution, source, sink, &sandbox);
      // Name the reason too: "error" alone leaves the journal no way to tell
      // a step's failure from a lost upload or a refused publication.
      std::cout << "ck-ci-runnerd: " << job->prepared.job.project_name << " " << run_id << " "
                << (sink.abandoned() ? std::string("handed back")
                    : sink.leaseLost() ? std::string("lease lost")
                                       : std::string(ckgit::ciRunStatusName(record.status)))
                << (record.detail.empty() ? std::string() : ": " + record.detail) << "\n";
    } catch (const std::exception& run_error) {
      std::cerr << "ck-ci-runnerd: run failed for " << run_id << ": " << run_error.what() << "\n";
      if (vm_active) return 1;  // VM state must be checked before claiming anything else.
    }
#ifdef __APPLE__
    // A lost response may mean the service is still recovering the UID. Never
    // remove its workspace or accept another job until root confirms ready.
    if (config.macos_native_socket) ckgit::macNativeReady(*config.macos_native_socket, config.build_root);
#endif
    // Keep nothing: the checkout, sisters, build outputs, packed bundles.
    if (!emptyDirectory(config.build_root)) {
      std::cerr << "ck-ci-runnerd: could not empty the build root after " << run_id << "; not taking new jobs\n";
      return 1;
    }
  }
  return 0;
}

// Prepares this machine as a remote runner (run as root, after installing the
// ck-git-runner package): an SSH key for the runner account, the main host's
// pinned host key, and runner.ini; then prints what the main host's
// administrator runs to admit the key.
int registerRunner(const std::string& server, const std::string& name, const std::filesystem::path& config_path,
                   const std::filesystem::path& home, const std::string& account, bool force) {
  if (!ckgit::isValidSshCloneTarget(server) || !ckgit::isValidClientId(name) || name == ckgit::kCiPrimaryRunnerName) {
    std::cerr << "ck-ci-runnerd: register needs --server user@host and a valid --name\n";
    return 2;
  }
  const struct passwd* user = ::getpwnam(account.c_str());
  if (user == nullptr) {
    std::cerr << "ck-ci-runnerd: the account '" << account << "' does not exist (install the ck-git-runner package)\n";
    return 1;
  }
  const uid_t uid = user->pw_uid;
  const gid_t gid = user->pw_gid;
  const auto own = [&](const std::filesystem::path& path, mode_t mode) {
    if (::chown(path.c_str(), uid, gid) != 0 || ::chmod(path.c_str(), mode) != 0) {
      throw std::runtime_error("could not secure " + path.string());
    }
  };
  if (std::filesystem::exists(config_path) && !force) {
    std::cerr << "ck-ci-runnerd: " << config_path << " already exists (use --force to replace it)\n";
    return 1;
  }
  const std::filesystem::path ssh_dir = home / ".ssh";
  const std::filesystem::path identity = ssh_dir / "id_ed25519";
  const std::filesystem::path known_hosts = ssh_dir / "known_hosts";
  const std::filesystem::path build_root = home / "ci-build";
  std::filesystem::create_directories(ssh_dir);
  std::filesystem::create_directories(build_root);
  own(home, 0700);
  own(ssh_dir, 0700);
  own(build_root, 0700);
  if (!std::filesystem::exists(identity)) {
    const auto keygen = ckgit::runProcess(
        {"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "ck-git-runner " + name, "-f", identity.string()},
        std::chrono::seconds(30));
    if (keygen.exit_code != 0) throw std::runtime_error("ssh-keygen failed: " + keygen.output);
  }
  own(identity, 0600);
  own(std::filesystem::path(identity.string() + ".pub"), 0644);
  // Pin the main host's key now, so the runner never accepts another one.
  const std::string host = server.substr(server.find('@') + 1);
  const auto scan = ckgit::runProcess({"ssh-keyscan", "-T", "10", "-t", "ed25519,ecdsa,rsa", host},
                                      std::chrono::seconds(30));
  bool pinned = false;
  if (scan.exit_code == 0 && scan.output.find(' ') != std::string::npos) {
    std::string lines;
    std::istringstream in(scan.output);
    for (std::string line; std::getline(in, line);) {
      if (!line.empty() && line.front() != '#') lines += line + "\n";
    }
    if (!lines.empty()) {
      std::ofstream(known_hosts, std::ios::trunc) << lines;
      own(known_hosts, 0644);
      pinned = true;
    }
  }
  ckgit::RunnerConfig config;
  config.server = server;
  config.name = name;
  config.build_root = build_root;
  config.identity = identity;
  if (pinned) config.known_hosts = known_hosts;
  std::filesystem::create_directories(config_path.parent_path());
  std::ofstream(config_path, std::ios::trunc) << ckgit::renderRunnerConfig(config);
  ::chmod(config_path.c_str(), 0644);
  std::ifstream public_key(identity.string() + ".pub");
  std::string key;
  std::getline(public_key, key);
  std::cout << "Wrote " << config_path.string() << (pinned ? "" : " (the main host's key was not pinned: "
                                                                 "it is accepted on first use)")
            << ".\n\nOn the main host, admit this runner's key (as root):\n\n"
            << "  printf '%s\\n' '" << key << "' > /tmp/" << name << ".pub\n"
            << "  sudo -u ckgit ckgit-admin runner add " << name << " --public-key /tmp/" << name
            << ".pub --config /etc/ck-git-hosting/server.ini\n"
            << "  ckgit-admin authorized-key --runner --client-id " << name << " --public-key /tmp/" << name
            << ".pub --install\n\n"
            << "Then start the runner here:\n\n  systemctl enable --now ck-git-runner.service\n";
  return 0;
}

std::string need(int& index, int argc, char** argv, const std::string& option) {
  if (++index >= argc) throw std::runtime_error(option + " requires a value");
  return argv[index];
}

#ifdef __APPLE__
void writeRunnerConfigAtomically(const std::filesystem::path& path, const std::string& content) {
  struct stat info {};
  if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1)
    throw std::runtime_error("runner configuration must be an owned regular file without hard links");
  std::string pattern = (path.parent_path() / ".ckgit-runner-config-XXXXXX").string();
  std::vector<char> temporary(pattern.begin(), pattern.end());
  temporary.push_back('\0');
  const int fd = ::mkstemp(temporary.data());
  if (fd < 0) throw std::runtime_error("cannot create temporary runner configuration");
  bool published = false;
  try {
    std::size_t offset = 0;
    while (offset < content.size()) {
      const auto n = ::write(fd, content.data() + offset, content.size() - offset);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) throw std::runtime_error("cannot write runner configuration");
      offset += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0) throw std::runtime_error("cannot sync runner configuration");
    if (::rename(temporary.data(), path.c_str()) != 0) throw std::runtime_error("cannot publish runner configuration");
    published = true;
    ::close(fd);
  } catch (...) {
    ::close(fd);
    if (!published) ::unlink(temporary.data());
    throw;
  }
}
#endif

}  // namespace

int main(int argc, char** argv) {
  // Under systemd stdout is a pipe to the journal: line-buffer it so each
  // progress line (connected, claimed, finished) appears when it happens.
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    if (argc < 2) return usage(std::cerr, 2);
    const std::string command = argv[1];
    if (command == "-h" || command == "--help") return usage(std::cout, 0);
    if (command == "--version" || command == "-V") { std::cout << ckgit::versionLine("ck-ci-runnerd"); return 0; }
#ifdef __APPLE__
    if (command == "check") {
      if (argc != 4 || std::string_view(argv[2]) != "--config")
        throw std::runtime_error("check requires --config RUNNER.INI");
      const auto config = ckgit::loadRunnerConfig(argv[3]);
      if (!config.macos_native_socket || !config.macos_sdk_mount)
        throw std::runtime_error("check requires native macOS supervisor and protected SDK configuration");
      BrokerLock lock;
      std::unique_ptr<ckgit::MacosSdkGuard> guard;
      ckgit::MacosImageDigest image_digest;
      prepareNativeBroker(config, argv[3], image_digest, lock, guard);
      guard->verify();
      std::cout << "native macOS runner and protected SDK ready\n";
      return 0;
    }
    if (command == "status-macos-vm") {
      if (argc != 4 || std::string_view(argv[2]) != "--config")
        throw std::runtime_error("status-macos-vm requires --config RUNNER.INI");
      const auto config = ckgit::loadRunnerConfig(argv[3]);
      if (!config.macos_vm_base || !config.macos_vm_work_root)
        throw std::runtime_error("macOS VM storage is not configured");
      const auto storage = ckgit::inspectMacosVmStorage(*config.macos_vm_base, *config.macos_vm_work_root);
      const auto disk = std::filesystem::file_size(*config.macos_vm_base / "Disk.img");
      std::size_t candidates = 0, other = 0;
      for (const auto& entry : std::filesystem::directory_iterator(*config.macos_vm_work_root)) {
        const auto name = entry.path().filename().string();
        const auto status = entry.symlink_status();
        if (name == ".ckgit-runner.lock" && std::filesystem::is_regular_file(status)) continue;
        const bool job_name = name.size() == 36 && name.starts_with("job-") &&
                              name.find_first_not_of("0123456789abcdef", 4) == std::string::npos;
        if (job_name && std::filesystem::is_directory(status)) ++candidates;
        else ++other;
      }
      constexpr std::uintmax_t gib = 1024ull * 1024 * 1024;
      const auto reserve = static_cast<std::uintmax_t>(config.macos_vm_min_free_gib) * gib;
      const bool sufficient = storage.available >= reserve && storage.available - reserve >= storage.image_maximum;
      std::cout << "Runner: " << config.name << "\nBase: " << config.macos_vm_base->string()
                << "\nWork root: " << config.macos_vm_work_root->string()
                << "\nDisk logical maximum: " << disk << " bytes\nBase components logical total: " << storage.image_maximum
                << " bytes\nBase components allocated (filesystem estimate): " << storage.base_allocated
                << " bytes\nAvailable: " << storage.available
                << " bytes (" << storage.available / gib << " GiB)\nFree-space reserve: " << config.macos_vm_min_free_gib
                << " GiB\nCapacity: " << (sufficient ? "sufficient" : "insufficient")
                << "\nPolicy: one disposable job VM per work root; no retained pool\n"
                << "Workspace-like directories: " << candidates << "\nOther entries: " << other
                << "\nEntries are not proof that a VM is stopped; inspect before cleanup.\n";
      return sufficient ? 0 : 1;
    }
    if (command == "configure-macos-vm") {
      std::filesystem::path config_path, base, work_root;
      unsigned min_free_gib = 20;
      for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--config") config_path = need(i, argc, argv, option);
        else if (option == "--base") base = need(i, argc, argv, option);
        else if (option == "--work-root") work_root = need(i, argc, argv, option);
        else if (option == "--min-free-gib") {
          const auto value = need(i, argc, argv, option);
          const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), min_free_gib);
          if (error != std::errc{} || end != value.data() + value.size() || min_free_gib == 0 || min_free_gib > 65536)
            throw std::runtime_error("--min-free-gib must be a number from 1 to 65536");
        } else throw std::runtime_error("unknown configure-macos-vm option: " + option);
      }
      if (config_path.empty() || base.empty() || work_root.empty())
        throw std::runtime_error("configure-macos-vm requires --config, --base and --work-root");
      auto config = ckgit::loadRunnerConfig(config_path);
      if (config.cache_root) throw std::runtime_error("remove ci_cache_root before configuring a macOS VM runner");
      if (config.toolchain_root || !config.toolchain_environment.empty() ||
          config.toolchain_paths != ckgit::RunnerConfig{}.toolchain_paths)
        throw std::runtime_error("remove Windows ci_toolchain settings before configuring a macOS VM runner; install tools in the guest");
      if (config.macos_native_socket)
        throw std::runtime_error("remove ci_macos_native_socket before configuring a macOS VM runner");
      const auto available = ckgit::validateMacosVmStorage(base, work_root, min_free_gib);
      validateVmBuildRoot(config.build_root, base, work_root);
      config.macos_vm_base = base;
      config.macos_vm_work_root = work_root;
      config.macos_vm_min_free_gib = min_free_gib;
      config.allow_network = false;
      config.allow_degraded = false;
      writeRunnerConfigAtomically(config_path, ckgit::renderRunnerConfig(config));
      std::cout << "VM storage configured; " << available / (1024ull * 1024 * 1024) << " GiB available.\n"
                   "The runner can claim VM jobs when started with serve --remote.\n";
      return 0;
    }
#endif
    if (command == "serve") {
      std::filesystem::path config_path;
      bool once = false;
      bool remote = false;
      for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--config") config_path = need(i, argc, argv, option);
        else if (option == "--once") once = true;
        else if (option == "--remote") remote = true;
        else throw std::runtime_error("unknown serve option: " + option);
      }
      if (config_path.empty()) {
        std::cerr << "ck-ci-runnerd: serve requires --config FILE\n";
        return usage(std::cerr, 2);
      }
      return remote ? serveRemote(config_path, once) : serve(config_path, once);
    }
    if (command == "register") {
      std::string server;
      std::string name;
      std::filesystem::path config_path = "/etc/ck-git-hosting/runner.ini";
      std::filesystem::path home = "/var/lib/ck-git-runner";
      std::string account = "ckgit-runner";
      bool force = false;
      for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--server") server = need(i, argc, argv, option);
        else if (option == "--name") name = need(i, argc, argv, option);
        else if (option == "--config") config_path = need(i, argc, argv, option);
        else if (option == "--home") home = need(i, argc, argv, option);
        else if (option == "--account") account = need(i, argc, argv, option);
        else if (option == "--force") force = true;
        else throw std::runtime_error("unknown register option: " + option);
      }
      return registerRunner(server, name, config_path, home, account, force);
    }
    if (command == "ssh-shim") {
      // What GIT_SSH_COMMAND runs while a remote runner fetches a job's source.
      std::filesystem::path config_path;
      std::string job_id;
      std::string token;
      unsigned protocol_version = 1;
      int i = 2;
      for (; i + 1 < argc; i += 2) {
        const std::string option = argv[i];
        if (option == "--config") config_path = argv[i + 1];
        else if (option == "--job") job_id = argv[i + 1];
        else if (option == "--token") token = argv[i + 1];
        else if (option == "--protocol") {
          const std::string value = argv[i + 1];
          if (value != "1" && value != "2") throw std::runtime_error("invalid shim protocol version");
          protocol_version = value == "2" ? 2u : 1u;
        }
        else break;
      }
      std::vector<std::string> git_arguments(argv + i, argv + argc);
      return ckgit::runCiSshShim(config_path, job_id, token, git_arguments, protocol_version);
    }
    if (command == "gateway") {
      // Started by ck-git-shell for a runner key; see ci_gateway.hpp.
      std::filesystem::path config_path;
      std::string runner;
      std::string line;
      for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--config") config_path = need(i, argc, argv, option);
        else if (option == "--runner") runner = need(i, argc, argv, option);
        else if (option == "--command") line = need(i, argc, argv, option);
        else throw std::runtime_error("unknown gateway option: " + option);
      }
      std::string reason;
      const std::optional<ckgit::CiRunnerCommand> parsed = ckgit::parseCiRunnerCommand(line, &reason);
      if (config_path.empty() || runner.empty() || !parsed.has_value()) {
        std::cout << "error " << (reason.empty() ? "invalid gateway invocation" : reason) << "\n";
        return 2;
      }
      std::signal(SIGPIPE, SIG_IGN);
      return ckgit::runCiGateway(ckgit::loadServerConfig(config_path), runner, *parsed, STDIN_FILENO, STDOUT_FILENO);
    }
    if (command != "run") {
      std::cerr << "ck-ci-runnerd: unknown command '" << command << "'\n";
      return usage(std::cerr, 2);
    }

    ckgit::CiRunnerOptions options;
    options.ref = "refs/heads/main";
    // No server.ini is read here that would name the server's places.
    options.hidden_paths = {std::filesystem::path(ckgit::kInstalledServerConfig).parent_path()};
    for (int i = 2; i < argc; ++i) {
      const std::string option = argv[i];
      if (option == "--repo") options.repository = need(i, argc, argv, option);
      else if (option == "--commit") options.commit_id = need(i, argc, argv, option);
      else if (option == "--project") options.project_name = need(i, argc, argv, option);
      else if (option == "--ref") options.ref = need(i, argc, argv, option);
      else if (option == "--state-root") options.state_root = need(i, argc, argv, option);
      else if (option == "--build-root") options.build_root = need(i, argc, argv, option);
      else if (option == "--cache-root") options.cache_root = need(i, argc, argv, option);
      else if (option == "--timeout") options.timeout_seconds = std::stoul(need(i, argc, argv, option));
      else if (option == "--max-log-bytes") options.max_log_bytes = std::stoul(need(i, argc, argv, option));
      else if (option == "--allow-network") options.allow_network = true;
      else if (option == "--keep-scratch") options.keep_scratch = true;
      else if (option == "--env") options.extra_env.push_back(need(i, argc, argv, option));
      else throw std::runtime_error("unknown option: " + option);
    }
    if (options.repository.empty() || options.commit_id.empty() || options.project_name.empty() ||
        options.state_root.empty() || options.build_root.empty()) {
      std::cerr << "ck-ci-runnerd: --repo, --commit, --project, --state-root and --build-root are required\n";
      return usage(std::cerr, 2);
    }

    ckgit::CiSandboxReport sandbox;
    const ckgit::CiRunRecord record = ckgit::runCiWorkflow(options, &sandbox);

    if (!sandbox.probed) {
      // The run ended before anything executed (skipped or cancelled).
    } else if (!sandbox.namespaces_available) {
      std::cerr << "ck-ci-runnerd: warning: the step sandbox is unavailable (" << sandbox.failure
                << ") — steps ran without network/mount isolation\n";
    } else if (!sandbox.network_isolated) {
      std::cerr << "ck-ci-runnerd: note: network access was enabled for this run\n";
    } else if (!sandbox.loopback_available) {
      std::cerr << "ck-ci-runnerd: warning: could not bring up loopback inside the isolated network "
                   "namespace — steps could not reach 127.0.0.1/::1\n";
    }
    std::cout << "run " << record.run_id << ": " << ckgit::ciRunStatusName(record.status);
    if (!record.detail.empty()) std::cout << " (" << record.detail << ")";
    std::cout << "\n";
    for (const ckgit::CiStepResult& step : record.steps) {
      std::cout << "  step " << step.name << ": exit " << step.exit_code
                << (step.timed_out ? " [timeout]" : "") << (step.output_truncated ? " [log truncated]" : "")
                << "\n";
    }

    switch (record.status) {
      case ckgit::CiRunStatus::Success:
      case ckgit::CiRunStatus::Skipped:
        return 0;
      default:
        return 1;
    }
  } catch (const std::exception& error) {
    std::cerr << "ck-ci-runnerd: " << error.what() << "\n";
    return 2;
  }
}
