// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <stdexcept>
#include <vector>

#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"

namespace ckgit {

// What a single run needs to know. The runner never trusts the working tree of
// any repository: it reads the workflow and the file set from the pushed commit
// object, so a push cannot influence a run through anything but its own content.
struct CiRunnerOptions {
  std::filesystem::path repository;      // the bare git directory to read the commit from
  std::string project_name;              // validated project id (record + run directory)
  std::string ref;                       // e.g. refs/heads/main (branch-trigger + record)
  std::string commit_id;                 // the commit to check out and run (40/64 hex)
  std::filesystem::path state_root;      // where ci/runs/... records and logs are written
  std::filesystem::path build_root;      // scratch parent; a per-run subtree is created here

  // The queued job's id, when this run came from the spool: the run reuses it
  // as its run_id so it becomes the same run the dashboard already published as
  // Pending (see enqueueCiJob), rather than a second, disconnected record.
  // Empty generates a fresh id instead (the one-shot `run` command, and tests).
  std::string run_id;
  std::string parent_run_id;
  std::string workflow_job;
  std::vector<std::string> needs;
  std::string client_id;
  unsigned attempt = 1;                  // the queued job's attempt, for the record

  unsigned timeout_seconds = 1800;       // per-step wall-clock budget
  std::size_t max_log_bytes = 1u << 20;  // per-step captured-output cap
  bool allow_network = false;            // Linux: keep a network namespace? default: deny
  bool keep_scratch = false;             // leave the checkout in place for debugging

  // A job's declared artifacts are packed after its steps succeed (or as their
  // `when:` says). Retention
  // defaults to artifact_retention_days when the workflow does not set one, and
  // any value is clamped to artifact_max_retention_days. A bundle over
  // artifact_max_bytes is dropped and recorded with a note.
  unsigned artifact_retention_days = 7;
  unsigned artifact_max_retention_days = 90;
  std::size_t artifact_max_bytes = static_cast<std::size_t>(256) << 20;

  // Pages hosting. When pages_root is set and a workflow declares `pages:`, a
  // successful default-branch build publishes that directory as the project's
  // site, keeping pages_keep_versions versions for rollback. Empty disables it.
  std::filesystem::path pages_root;
  unsigned pages_keep_versions = 3;

  // Persistent build caches. When cache_root is set, each cache a workflow
  // declares gets a directory under cache_root/<project>/ that survives across
  // runs (a warm ccache store, say); empty makes declared caches ephemeral
  // (created under the scratch), so a workflow runs either way. The directory
  // is owned by the runner account, the one place besides the scratch a step
  // can write, and is exported as CKGIT_CACHE_<NAME> plus any bound variables.
  std::filesystem::path cache_root;

  // Refuse to run a step without the Linux sandbox: the run ends as an error
  // that names what is missing. The serving daemon sets it unless
  // ci_allow_degraded accepts such runs.
  bool require_sandbox = false;
  // More places of the service a step must never see, besides the account's
  // home, the state root, Pages, the repositories and the build and cache
  // roots: whatever else the configuration names.
  std::vector<std::filesystem::path> hidden_paths;
  // Directories of the host a step may read besides its installed software.
  std::vector<std::filesystem::path> visible_paths;

  // Extra environment exported to every step, as KEY=VALUE. Used to expose the
  // sibling checkouts (e.g. CWORKS_CKVISION_DIR) a suite build needs. Values
  // are literal; the runner performs no substitution.
  std::vector<std::string> extra_env;

  // Called once, after the initial Running record is written and before the
  // first step. The serving daemon uses it to refresh its dashboard cache so a
  // new run appears promptly rather than at the next periodic sweep. Empty by
  // default (the one-shot `run` command needs no notification).
  std::function<void()> on_run_started;

  // Renews the runner's lease on the job (see renewCiLease), called about every
  // keep_alive_seconds while the run is in progress -- from the step heartbeat
  // and between setup phases. Returning false means the lease was lost: the
  // job has been requeued for another runner, so the run stops at once, kills
  // its step, and writes nothing further. Empty when there is no lease to keep
  // (the one-shot `run` command, and tests).
  std::function<bool()> keep_alive;
  unsigned keep_alive_seconds = 15;

  // Extends the lease once, before the finished run is committed, to cover
  // the commit (kCiCommitLeaseSeconds): publishing a large Pages site outlasts
  // an ordinary lease, and no heartbeat runs meanwhile. False means the lease
  // was already lost. Empty when there is no lease to keep.
  std::function<bool()> hold_for_commit;

  // True once the runner itself is shutting down (the serving daemon's
  // SIGTERM). Polled with the cancel check, it stops the run the same way: the
  // step's process group is killed. Unless an operator also asked to cancel
  // or the run already succeeded, the run then ends through give_back, which
  // returns the job to the queue (abandonCiJob) for the next runner, instead
  // of being recorded as a cancel or as the failure of a step the shutdown
  // killed. Both empty for the one-shot `run` command and most tests.
  std::function<bool()> stop_requested;
  std::function<bool()> give_back;
};

// Isolation the runner applied to a run. On Linux the runner confines each step
// in unprivileged user, network and mount namespaces (see ci_step.hpp): a step
// has no network unless allow_network is set, and sees neither the service tree
// nor the host's /tmp, /run and terminals. The runner builds the whole sandbox
// once per run to find out whether it works, so it is applied completely or not
// at all: namespaces_available and filesystem_masked are true together, and
// `failure` otherwise says what this host refuses. Where it is unavailable
// (macOS development hosts, or a kernel without unprivileged user namespaces)
// the runner still applies rlimits and the timeout. An isolated network
// namespace has its loopback brought up, so 127.0.0.1/::1 stays reachable (a
// step's own local server or test fixture) while the LAN is denied;
// loopback_available reports whether that succeeded, and is true when no
// isolated namespace was created (loopback then simply is the host's).
struct CiSandboxReport {
  bool probed = false;  // false when the run ended before anything executed (skipped, cancelled)
  bool namespaces_available = false;
  bool network_isolated = false;
  bool loopback_available = false;
  bool filesystem_masked = false;
  std::string failure;
};

// --- preparing a job (always on the main host) ------------------------------

// A sister project as the main host resolved it for one run: the project name
// and the exact commit every attempt of the run builds against, wherever it
// executes.
struct CiResolvedSister {
  std::string name;
  std::string commit;
  CiCheckout checkout;  // the history the workflow asked for
};

// A queued job as the main host has prepared it for whichever runner executes
// it: the workflow read from the commit, the trigger decision already made, and
// sister refs already resolved to commits. A runner needs nothing else from the
// repositories than the commits named here.
struct CiPreparedJob {
  CiJobRequest job;                       // job_id doubles as the run id
  std::string workflow_text;              // the commit's .ckgit/ci.yml
  CiWorkflow workflow;                    // parsed from workflow_text
  bool is_release = false;                // a tag build that publishes a release
  std::string release_tag;
  bool is_default_branch = false;         // only such a build may publish Pages
  std::vector<CiResolvedSister> sisters;  // in workflow order
};

// Either a prepared job, or the terminal outcome a job has without running
// anything: Skipped (no workflow, or the ref is not a trigger) or Error (an
// unparsable workflow, an unknown sister).
struct CiPreparation {
  std::optional<CiPreparedJob> prepared;
  CiRunStatus status = CiRunStatus::Pending;
  std::string detail;
};

// Prepares `job` from the bare repository `repository`; sisters are looked up
// as siblings of it (<repository's parent>/<name>.git).
CiPreparation prepareCiJob(const std::filesystem::path& repository, const CiJobRequest& job,
                            bool allow_workflow_parent = false);
// What publishing a finished run needs of the same: its workflow, and whether
// it is a release or the default branch's. What has already run is not asked
// again whether it may, and needs no sisters, so nothing that changed since --
// a trigger, a deleted sister branch -- can keep its results from being
// published.
CiPreparation prepareCiPublication(const std::filesystem::path& repository, const CiJobRequest& job);

// --- executing a job (on any runner) ----------------------------------------

// One output a run declared, as the runner reports it at the end: its name,
// whether it is a release asset, the retention its workflow asked for, and a
// note instead of bytes when it could not be packed (over the cap, a missing
// path). A declared output without a note must have a complete staged upload.
struct CiDeclaredOutput {
  std::string name;
  bool release = false;
  unsigned retention_days = 0;  // 0 = the server default
  std::string note;
};


// One checkout a run needs: the project and the exact commit, how much history
// to bring along, and -- for the run's own project only -- the ref under build,
// so a tag build also gets its tag and a branch build an origin/<branch> ref.
struct CiCheckoutRequest {
  std::string project;
  std::string commit;
  CiCheckout spec;
  std::string ref;  // empty for a sister
};

// Where a run's source comes from. The primary fetches from the server's own
// bare repositories; a remote runner fetches through the server. Either way a
// checkout is a shallow Git clone made by cloneCiCheckout.
class CiSourceProvider {
 public:
  virtual ~CiSourceProvider() = default;
  // Materialises the request into the empty directory `destination`. Throws
  // std::runtime_error with a short reason when it cannot.
  virtual void checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination) = 0;
  // Remote sources override this to maintain the lease during long Git calls.
  virtual void checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination,
                        const std::function<bool()>& should_continue) {
    if (should_continue && !should_continue()) throw std::runtime_error("checkout cancelled");
    checkout(request, destination);
    if (should_continue && !should_continue()) throw std::runtime_error("checkout cancelled");
  }
  // The bundle of the artifact that job `needed` of this workflow produced,
  // verified against its recorded size and checksum: a file of the store, or a
  // copy written to `staging`. A source that cannot do this is never given such
  // a job by a current server.
  virtual std::filesystem::path neededArtifact(const CiPreparedJob& prepared, const std::string& needed,
                                               const std::filesystem::path& staging,
                                               const std::function<bool()>& should_continue) {
    (void)prepared; (void)staging; (void)should_continue;
    throw std::runtime_error("this runner cannot fetch the artifact of job '" + needed + "'");
  }
};

// Makes the shallow clone a CiSourceProvider promises: `git init`, a fetch of
// exactly `request.commit` from `url` at the requested depth (plus the build's
// tag, or every tag when asked), a detached checkout, and for a branch build
// refs/remotes/origin/<branch>. No hooks, submodules, or user or system Git
// configuration take part. `environment` adds KEY=VALUE pairs to every git
// process (a remote runner's GIT_SSH_COMMAND); `upload_pack` replaces the
// remote's git-upload-pack command (the primary uses it to allow fetching any
// reachable commit by hash). With spec.archive the .git directory is removed
// afterwards.
void cloneCiCheckout(const std::string& url, const CiCheckoutRequest& request, const std::filesystem::path& destination,
                     const std::vector<std::string>& environment = {}, const std::string& upload_pack = {},
                     const std::function<bool()>& should_continue = {});

// Where a run's progress and results go. The primary writes the server's state
// root directly; a remote runner relays everything to the server. The executor
// calls these in the order the dashboard relies on: runStarted, then for each
// step stepStarted, appendLog..., stepFinished, and finally finish.
class CiResultSink {
 public:
  virtual ~CiResultSink() = default;
  // The run is about to set up: publish it as Running.
  virtual void runStarted(const CiRunRecord& record) = 0;
  // Step `index` (== record.steps.size()) starts; its log begins empty.
  virtual void stepStarted(const CiRunRecord& record, std::size_t index) = 0;
  // More output of step `index`, already capped by the executor.
  virtual void appendLog(std::size_t index, std::string_view bytes) = 0;
  // Step `index` ended; its result is record.steps.back().
  virtual void stepFinished(const CiRunRecord& record, std::size_t index) = 0;
  // Called about once a second while a step runs and between setup phases.
  virtual void heartbeat(const CiRunRecord& record) = 0;
  // Called every few hundred milliseconds while a step runs (log flushing).
  virtual void tick() {}
  // The run's detail line changed while it is still running (e.g. uploads).
  virtual void progress(const CiRunRecord& record) = 0;
  virtual bool cancelRequested() = 0;
  // True once the runner's lease on the job is gone: stop and write nothing.
  virtual bool leaseLost() = 0;
  // One job's declared artifact, packed at `bundle` (or not, with `note` set).
  // Returns the record as stored (sizes, checksum, expiry, or a note).
  virtual CiArtifactRecord putArtifact(const CiArtifact& artifact, const std::filesystem::path& bundle,
                                       const std::string& note, bool release) = 0;
  // The Pages site directory of a successful default-branch build.
  virtual void putPagesSite(const std::filesystem::path& site) = 0;
  // Commits everything staged according to `record.status` and writes the
  // terminal record; may turn a success into an error (a site that failed to
  // publish). Returns the record as finally stored.
  virtual CiRunRecord finish(CiRunRecord record) = 0;
};

// The runner-side knobs of an execution.
struct CiExecutionOptions {
  bool require_sandbox = false;  // see CiRunnerOptions
  std::optional<std::filesystem::path> macos_native_socket;
  std::string runner;  // the executing runner's name, recorded on the run
  std::filesystem::path build_root;
  unsigned timeout_seconds = 1800;
  std::size_t max_log_bytes = 1u << 20;
  bool allow_network = false;
  bool keep_scratch = false;
  std::size_t artifact_max_bytes = static_cast<std::size_t>(256) << 20;
  std::filesystem::path cache_root;
  std::vector<std::string> extra_env;
  // The service's places on this host, which a step must never see; the
  // account's home, the build root and the cache root are always added. See
  // CiStepSandbox.
  std::vector<std::filesystem::path> hidden_paths;
  std::vector<std::filesystem::path> visible_paths;  // see CiRunnerOptions
};

// Executes a prepared job: checkout, sisters, caches, steps in the sandbox,
// artifacts, Pages, and the terminal record through `sink`. Returns the record
// as the sink stored it. Does not throw for a job outcome.
CiRunRecord executeCiJob(const CiPreparedJob& prepared, const CiExecutionOptions& options,
                         CiSourceProvider& source, CiResultSink& sink, CiSandboxReport* sandbox = nullptr);

// --- the primary's direct path ----------------------------------------------

// Reads source straight from the server's bare repositories: `repository` for
// the project itself, its siblings for sisters. The artifacts of other jobs
// come from `state_root`.
class LocalCiSource : public CiSourceProvider {
 public:
  LocalCiSource(std::filesystem::path repository, std::string project_name, std::filesystem::path state_root = {});
  void checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination) override;
  void checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination,
                const std::function<bool()>& should_continue) override;
  std::filesystem::path neededArtifact(const CiPreparedJob& prepared, const std::string& needed,
                                       const std::filesystem::path& staging,
                                       const std::function<bool()>& should_continue) override;

 private:
  std::filesystem::path repository_;
  std::string project_name_;
  std::filesystem::path state_root_;
};

// Writes progress and results straight into the server's state root, Pages
// root, and release store, using the options' policy (retention, Pages
// versions) and lease keeping.
class LocalCiSink : public CiResultSink {
 public:
  LocalCiSink(const CiRunnerOptions& options, const CiPreparedJob& prepared);
  ~LocalCiSink() override;
  void runStarted(const CiRunRecord& record) override;
  void stepStarted(const CiRunRecord& record, std::size_t index) override;
  void appendLog(std::size_t index, std::string_view bytes) override;
  void stepFinished(const CiRunRecord& record, std::size_t index) override;
  void heartbeat(const CiRunRecord& record) override;
  void progress(const CiRunRecord& record) override;
  bool cancelRequested() override;
  bool leaseLost() override;
  CiArtifactRecord putArtifact(const CiArtifact& artifact, const std::filesystem::path& bundle,
                               const std::string& note, bool release) override;
  void putPagesSite(const std::filesystem::path& site) override;
  CiRunRecord finish(CiRunRecord record) override;

 private:
  void write(const CiRunRecord& record, bool force);
  void keepAlive(bool force);
  bool stopping() const;

  const CiRunnerOptions& options_;
  const CiPreparedJob& prepared_;
  std::vector<CiDeclaredOutput> outputs_;
  int log_fd_ = -1;
  std::uint64_t last_write_ = 0;
  std::uint64_t last_keep_alive_ = 0;
  bool lease_lost_ = false;
  std::optional<std::filesystem::path> site_;
};

// One job of a version 2 workflow as a queue entry of `parent`: its labels,
// whether it is optional, and the digest of its committed dependency lock. The
// caller adds what the job needs.
CiJobRequest ciWorkflowChildRequest(const std::filesystem::path& repository, const CiJobRequest& parent,
                                    const CiJob& job, std::string id);

// Scheduling policy from the existing workflow at the pushed commit. Missing
// or invalid workflows use no labels and auto_cancel=true; execution still
// records the usual skipped/error result.
struct CiQueuePolicy {
  std::vector<std::string> runs_on;
  bool auto_cancel = true;
};
CiQueuePolicy ciWorkflowQueuePolicy(const std::filesystem::path& repository, const std::string& commit);
// Queue the pushed workflow as one legacy job or a durable distributed graph.
void enqueueCiWorkflow(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                       CiJobRequest parent);

// Manually triggers a workflow (FEAT-07, workflow_dispatch) for `ref` (or the
// repository's default branch when `ref` is empty). Returns the newly queued
// parent/run ID. Throws std::runtime_error if CI is disabled, the ref cannot be
// resolved, or the workflow does not permit manual dispatch.
std::string triggerCiWorkflow(const std::filesystem::path& state_root,
                              const std::filesystem::path& repository,
                              std::string_view project_name,
                              std::string_view ref = {},
                              std::string_view client_id = "workflow-dispatch");

// Re-runs an existing terminal CI run (whole workflow, or one specific job in a
// version-2 workflow when `job_name` is non-empty). Returns the new run ID.
std::string rerunCiWorkflow(const std::filesystem::path& state_root,
                            const std::filesystem::path& repository,
                            std::string_view project_name,
                            std::string_view run_id,
                            std::string_view job_name = {},
                            std::string_view client_id = "admin-rerun");

// What a repository's default branch schedules at its tip (see ci_schedule.hpp).
struct CiRepositorySchedules {
  std::string ref;        // refs/heads/<default branch>
  std::string commit_id;
  std::vector<std::string> schedules;  // empty when there is nothing to schedule
};

// Throws when the repository could not be read in time. A repository without
// commits, or with an invalid workflow, schedules nothing.
CiRepositorySchedules readCiSchedules(const std::filesystem::path& repository);

// Runs the workflow found at .ckgit/ci.yml in `commit` and records the result
// under the state root (a run.ini plus steps/<n>.log): prepareCiJob, then
// executeCiJob with the local source and sink. A missing workflow or a branch
// the workflow does not list is recorded as Skipped; an unparsable workflow or
// a failed checkout is recorded as Error; a step exiting non-zero is Failure
// and a step exceeding its budget is Timeout (both stop the run). The returned
// record is the same one written to disk. This function does not throw for a
// job outcome — only for an options/state-root problem it cannot record.
CiRunRecord runCiWorkflow(const CiRunnerOptions& options, CiSandboxReport* sandbox = nullptr);

// Writes the terminal record of a job that ends without running (a prepared
// Skipped or Error outcome, or a cancel before it started), and clears any
// cancel marker. Returns the record written.
CiRunRecord recordCiOutcome(const std::filesystem::path& state_root, const CiJobRequest& job, CiRunStatus status,
                            const std::string& detail);

// Whether this build was compiled with the Linux namespace sandbox. False on
// macOS and other non-Linux hosts; a caller/test can use it to scope
// network-isolation expectations.
bool ciSandboxCompiledIn();

// Whether this host can confine a step in unprivileged user, mount and network
// namespaces right now; otherwise `failure` receives what it refused. A runner
// refuses jobs without it unless its configuration explicitly allows running
// degraded.
bool ciSandboxAvailable(std::string* failure = nullptr);

}  // namespace ckgit
