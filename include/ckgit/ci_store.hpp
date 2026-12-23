// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// On-disk state for on-server CI, kept beside the checkout metadata under the
// same private state root and with the same discipline: strict, fixed-schema
// records written through a same-directory staged, fsynced, atomic rename, in
// directories that must be private (0700) and owned by the daemon user.
//
//   <state_root>/ci/spool/<job_id>.ini      queued by the post-receive hook
//   <state_root>/ci/working/<job_id>.ini    claimed by the runner
//   <state_root>/ci/runs/<project>/<run_id>/run.ini
//   <state_root>/ci/runs/<project>/<run_id>/steps/<n>.log
//
// The hook writes to the spool; the runner claims from it and writes runs; the
// daemon dashboard only ever reads runs. No component in this file executes
// anything — it is storage only.

// An already-validated, open private store file. Move-only so the descriptor
// remains valid even if retention unlinks the pathname during a download.
class CiStoredFile {
 public:
  CiStoredFile(int descriptor, std::uint64_t size) : descriptor_(descriptor), size_(size) {}
  ~CiStoredFile();
  CiStoredFile(const CiStoredFile&) = delete;
  CiStoredFile& operator=(const CiStoredFile&) = delete;
  CiStoredFile(CiStoredFile&& other) noexcept;
  CiStoredFile& operator=(CiStoredFile&& other) noexcept;
  int descriptor() const { return descriptor_; }
  std::uint64_t size() const { return size_; }
 private:
  int descriptor_;
  std::uint64_t size_;
};
std::optional<CiStoredFile> openCiArtifact(const std::filesystem::path&, std::string_view project,
                                           std::string_view run, std::string_view name);
std::optional<CiStoredFile> openCiReleaseAsset(const std::filesystem::path&, std::string_view project,
                                               std::string_view tag, std::string_view name);

enum class CiRunStatus {
  Pending,
  Running,
  Success,
  Failure,    // a step exited non-zero
  Timeout,    // a step exceeded its wall-clock budget
  Error,      // the runner could not set the job up (bad workflow, checkout failed, …)
  Skipped,    // the pushed commit declared no workflow for this branch
  Cancelled,  // an operator cancelled the run while it was in progress
};

std::string_view ciRunStatusName(CiRunStatus status);
std::optional<CiRunStatus> ciRunStatusFromName(std::string_view name);
// True for a status a run can still leave: Pending or Running. Terminal
// statuses (the rest) never change once recorded.
bool ciRunStatusIsActive(CiRunStatus status);
// A short unicode glyph for at-a-glance status, shared by the web dashboard and
// the CLI. Presentation only; the on-disk record always uses the name above.
std::string_view ciRunStatusIcon(CiRunStatus status);

// A Running record whose heartbeat has not advanced within this many seconds is
// treated as interrupted (its runner is gone): front-ends stop counting it as
// live and show it as such rather than as an ever-growing clock. The bound is
// generous enough to survive the dashboard's periodic (60 s) metadata reload.
inline constexpr std::uint64_t kCiRunStaleSeconds = 90;

// A sister project as it was resolved when the run was queued: every job and
// every attempt of the run builds this commit, whatever is pushed meanwhile.
struct CiQueuedSister {
  std::string name;
  std::string commit;
  bool operator==(const CiQueuedSister&) const = default;
};

// A job of a workflow and the run that holds its result.
struct CiJobRun {
  std::string job;     // the job's name
  std::string run_id;  // its own (child) run
  bool operator==(const CiJobRun&) const = default;
};

// A job the hook queued for the runner: enough to check out the exact commit
// and attribute the run, and nothing the runner should instead read from the
// commit itself.
struct CiJobRequest {
  std::string job_id;
  std::string project_name;
  std::string ref;         // e.g. refs/heads/main
  std::string commit_id;   // the pushed new object id (40 or 64 hex)
  std::string client_id;
  std::uint64_t queued_epoch_seconds = 0;
  // 1 for a fresh job; incremented each time the job is requeued because the
  // runner holding it was lost (see reapCiLeases).
  unsigned attempt = 1;
  // The labels the commit's workflow asks for (`runs_on:`), recorded when the
  // job is queued; only a runner carrying all of them claims it. Empty: any.
  std::vector<std::string> runs_on;
  // Policy from the incoming commit; applies only to branch refs.
  bool auto_cancel = true;
  // Version-2 child jobs share a parent run. Empty on legacy whole-workflow jobs.
  std::string parent_run_id;
  std::string workflow_job;
  std::vector<std::string> needs;  // child run IDs, never names or paths
  // Reserved for dependency-aware dispatch. A nonempty value is currently
  // always held in the queue: start permits and inventory verification are
  // not implemented. Older record readers reject its version rather than
  // treating it as an ordinary job.
  std::string dependency_lock_sha256;
  // A version-2 child whose workflow job says `optional: true`: its outcome
  // never decides the parent run's status, and once every required sibling is
  // finished it is skipped if it has not started and no matching runner is
  // live. Recorded as a trailing `optional=true` line only when set, so
  // records of required jobs keep their exact earlier bytes; a record without
  // the line is a required job.
  bool optional = false;
  // The sister commits the whole run builds against. Empty for a workflow
  // without sisters and for jobs queued by versions that did not record them;
  // those are resolved when a runner prepares the job.
  std::vector<CiQueuedSister> sisters;
  // Where the artifacts of `needs_artifacts:` come from, one entry per needed
  // job: usually a sibling, for a re-run also a job of the earlier run. A
  // runner that cannot fetch them is never given the job.
  std::vector<CiJobRun> artifact_sources;
  // A workflow run that repeats only some jobs of an earlier one: the jobs
  // whose earlier successful results it takes over. Set on the parent only.
  std::vector<CiJobRun> reused_results;
  // The first run of the chain when this one repeats an earlier run: what it
  // publishes ranks with that run, never above a newer one's results.
  std::string rerun_of;
  // How the run was started, when that was not a push, a schedule or the
  // command line: kCiOriginDashboard. The jobs of a workflow carry it, too.
  std::string origin;
};
inline constexpr char kCiOriginDashboard[] = "dashboard";

struct CiStepResult {
  std::string name;              // the step's label, or empty
  int exit_code = 0;
  bool timed_out = false;
  bool output_truncated = false;
};

// A build output a job published, stored as a tar bundle beside the run record
// (<run>/artifacts/<name>.tar) with this metadata in a sidecar (<name>.ini).
// `expires_epoch_seconds` of 0 means durable (a release asset); any other value
// is when the retention sweep may delete an ephemeral CI artifact. `note` is
// empty on success, or a short reason the bundle was not stored (e.g. over the
// size cap), in which case `bytes`/`sha256` are absent.
struct CiArtifactRecord {
  std::string name;
  std::uint64_t bytes = 0;
  std::string sha256;                       // 64 lowercase hex, or empty
  std::uint64_t created_epoch_seconds = 0;
  std::uint64_t expires_epoch_seconds = 0;  // 0 = durable
  std::string note;                         // empty on success
};

// Runner-reported execution properties, not a host attestation. Absent for
// old records and jobs which never launched a sandboxed process. Zero resource
// limits mean not configured, not a zero allowance. Timeout is per step.
struct CiExecutionReport {
  std::string platform;
  std::string architecture;
  std::string isolation;
  std::string network;
  std::uint64_t memory_bytes = 0;
  unsigned process_limit = 0;
  unsigned timeout_seconds = 0;
  bool operator==(const CiExecutionReport&) const = default;
};
std::string formatCiExecutionReport(const CiExecutionReport& report);
CiExecutionReport parseCiExecutionReport(std::string_view text);

struct CiRunRecord {
  std::string run_id;
  std::string project_name;
  std::string ref;
  std::string commit_id;
  CiRunStatus status = CiRunStatus::Pending;
  std::uint64_t started_epoch_seconds = 0;
  std::uint64_t finished_epoch_seconds = 0;
  // Advanced by the runner while a run is in progress (at each step boundary and
  // periodically within a long step). Zero in a terminal record written by older
  // code; a live record with a stale heartbeat marks an interrupted run.
  std::uint64_t heartbeat_epoch_seconds = 0;
  // Which runner executes (or executed) the run -- "primary" for the server's
  // own, a remote runner's client id otherwise, empty while it is queued --
  // and which attempt this is (above 1 after its runner was lost).
  std::string runner;
  unsigned attempt = 1;
  std::string detail;  // one short human-readable line (e.g. the failing step)
  std::vector<CiStepResult> steps;
  std::vector<CiArtifactRecord> artifacts;  // populated by loadCiRuns from sidecars
  std::string parent_run_id;
  std::string workflow_job;
  std::optional<CiExecutionReport> execution;
  // When the run was queued (0 in records of older versions), and, for a run
  // of several jobs, how many seconds between its start and its end no job was
  // running because the next one waited. Neither counts as build time.
  std::uint64_t queued_epoch_seconds = 0;
  std::uint64_t idle_seconds = 0;
  std::string rerun_of;  // the original run when this one repeats it
  std::string origin;    // see CiJobRequest::origin
};

// A released version: a tag with durable assets, produced by a tag build.
// Assets reuse CiArtifactRecord with expires 0 (never swept). Stored under
// <state_root>/releases/<project>/<tag>/ — release.ini plus the asset bundles.
struct CiReleaseRecord {
  std::string tag;
  std::string commit_id;
  std::uint64_t created_epoch_seconds = 0;
  std::string notes;                        // from the annotated tag message, if any
  std::vector<CiArtifactRecord> assets;     // populated by loadReleases from sidecars
};

// Bounds, public for tests and callers.
inline constexpr std::size_t kMaximumCiIdBytes = 64;
inline constexpr std::size_t kMaximumReleaseTagBytes = 128;
inline constexpr std::size_t kMaximumReleaseNotesBytes = 8192;
inline constexpr std::size_t kMaximumReleaseRecordBytes = 16 * 1024;
inline constexpr std::size_t kMaximumCiDetailBytes = 512;
inline constexpr std::size_t kMaximumCiRunRecordBytes = 64 * 1024;
inline constexpr std::size_t kMaximumCiSpoolJobs = 4096;
inline constexpr std::size_t kMaximumCiArtifactRecordBytes = 4096;
inline constexpr std::size_t kMaximumCiArtifactNameBytes = 64;
// The most step results one run record holds. The running step's index is the
// number of completed steps, so a valid step index is at most this value.
inline constexpr std::size_t kMaximumCiSteps = 4096;

// True for a syntactically valid job/run id: a sortable, filesystem-safe token
// this module generates. A run id a client names (a `ci-*` control request)
// must pass this before it selects a run directory.
bool isValidCiId(std::string_view id);

// True for a valid artifact or release asset name: non-empty, at most
// kMaximumCiArtifactNameBytes, and [A-Za-z0-9._-]. The name is also the bundle's
// file stem (<name>.tar) and its download path segment.
bool isValidCiArtifactName(std::string_view name);

// Generates a fresh, chronologically sortable id (zero-padded microseconds plus
// a random suffix) suitable for a job or a run.
std::string generateCiId();

// Ids for new jobs and runs of this state root, in order, each later than all
// it gave before, whatever the clock says. Runs of a branch replace each other
// by the order of their ids: were the clock alone to decide, the push after it
// was set back would lose to the one before, and its commit never be built.
std::vector<std::string> nextCiIds(const std::filesystem::path& state_root, std::size_t count);
std::string nextCiId(const std::filesystem::path& state_root);

// --- hook side --------------------------------------------------------------

// Atomically queues a job under <state_root>/ci/spool. Fails closed if the
// state root is not private and daemon-owned. With auto_cancel (the default),
// supersedes older queued/running jobs of this project and branch under the
// queue lock. Tag jobs are never superseded.
void enqueueCiJob(const std::filesystem::path& state_root, const CiJobRequest& request);

// Commit a complete distributed workflow before making any child claimable.
// A journal repairs interrupted materialization on the next claim. Repeating
// the same parent/children is idempotent; changing an existing graph is refused.
void enqueueCiWorkflowJobs(const std::filesystem::path& state_root, const CiJobRequest& parent,
                           const std::vector<CiJobRequest>& children);
// The parent job a workflow run was queued with, and its children, from the
// definition kept with the run. Nothing for a run of a single job.
std::optional<CiJobRequest> loadCiWorkflowParent(const std::filesystem::path& state_root,
                                                 std::string_view project, std::string_view parent_run_id);
std::vector<CiJobRequest> loadCiWorkflowJobs(const std::filesystem::path& state_root,
                                          std::string_view project, std::string_view parent_run_id);
// Recover active graphs and update their parent statuses under the queue lock.
void refreshCiWorkflowGroups(const std::filesystem::path& state_root);
// Terminal parents whose immutable graph has not completed result publication.
std::vector<CiJobRequest> listCiUnpublishedWorkflows(const std::filesystem::path& state_root);
// Whether this run is over but its results are not published yet. Such a run
// can still be cancelled, and later runs of its branch wait for it.
bool isCiRunUnpublished(const std::filesystem::path& state_root, std::string_view run_id);

// --- runner side ------------------------------------------------------------

// The two queue directories a runner watches for changes: a new job appears in
// spool/ and a claimed one leaves working/ when its run ends. Both are created
// (private, daemon-owned) when absent, so a watch can be set up before the
// first push ever queued anything.
struct CiQueuePaths {
  std::filesystem::path spool;
  std::filesystem::path working;
};
CiQueuePaths ensureCiQueueDirectories(const std::filesystem::path& state_root);

// Claims the oldest queued job by atomically renaming it into ci/working, then
// returns it. Returns std::nullopt when the spool is empty. A malformed spool
// entry is moved aside (never executed) and skipped.
std::optional<CiJobRequest> claimNextCiJob(const std::filesystem::path& state_root);

// Removes a claimed job (and its lease) from ci/working once its run has been
// recorded.
void releaseCiJob(const std::filesystem::path& state_root, std::string_view job_id);

// --- leases: several runners sharing one queue ------------------------------
//
// A claimed job carries a lease: which runner holds it, a random token that
// proves ownership on every later write, and when the claim lapses unless the
// runner renews it. Leases live in ci/leases/<job_id>.ini, apart from
// working/, so a renewal is not mistaken for a queue change by a runner
// watching the queue directories. A job whose lease lapses -- its runner
// crashed, went to sleep, or lost the network -- is requeued by reapCiLeases
// for any runner to pick up, up to a maximum number of attempts. Claims,
// renewals, and the reaper all hold the spool lock, so they never interleave.

inline constexpr unsigned kCiDefaultLeaseSeconds = 90;
// How long a lease is held while a finished run is committed: the server
// verifies and unpacks a remote runner's Pages site and copies it into the
// Pages store, which for a site near its 8 GiB limit takes many minutes on a
// small host. Nothing renews the lease during that work, so it is extended
// once, up front, to cover it; the reaper must never requeue a job whose
// result is being committed.
inline constexpr unsigned kCiCommitLeaseSeconds = 3600;
// How recently a runner must have been seen (asked for work, renewed a lease,
// or finished a job) to count as live for an optional workflow job that has
// not started when its run's required jobs are done. It covers a remote
// runner's longest claim long-poll (120 s) and the primary's default idle
// rescan (300 s) with room to spare; a runner holding a live lease counts as
// live whatever its last-seen time.
inline constexpr std::uint64_t kCiOptionalRunnerLiveSeconds = 600;
// A runner not heard from for this long is shown as offline. A remote runner
// asks for work at least every two minutes; the server's own wakes at least
// once a minute.
inline constexpr std::uint64_t kCiRunnerOfflineSeconds = 180;
inline constexpr unsigned kCiDefaultMaxAttempts = 2;
// The runner name the server's own (local) runner uses in leases and records.
inline constexpr char kCiPrimaryRunnerName[] = "primary";

struct CiLease {
  std::string runner;                       // client id of the runner holding the job
  std::string token;                        // 32 lowercase hex
  std::uint64_t expires_epoch_seconds = 0;
};

struct CiClaim {
  CiJobRequest job;
  CiLease lease;
};

struct CiClaimOptions {
  // Old callers cannot claim distributed children without explicitly opting in.
  unsigned protocol_version = 1;
  std::string runner = kCiPrimaryRunnerName;
  unsigned lease_seconds = kCiDefaultLeaseSeconds;
  // Only jobs that have waited in the spool at least this long are eligible,
  // measured from when the job entered the spool (queued, or requeued). The
  // primary uses it so a free secondary runner gets a new job first; a
  // secondary claims with no delay.
  std::chrono::milliseconds min_age{0};
  // Skips a job whose project and ref already have a run in progress, so a
  // project's runs on one ref finish in push order and an older commit can
  // never publish after a newer one. Other projects and refs still run in
  // parallel on other runners.
  bool one_per_ref = true;
  // The claiming runner's labels besides its name: a job whose `runs_on`
  // asks for a label the runner lacks stays queued for another runner.
  std::vector<std::string> labels;
  // Empty for legacy and non-Windows claimants. Reserved isolation labels
  // are only claimable by a runner declaring the matching backend.
  std::string isolation;
  // The runner can fetch the artifacts of other jobs (`needs_artifacts:`). The
  // primary reads them from the store and always can.
  bool artifact_fetch = false;
};

// Claims the oldest eligible queued job and records a fresh lease for
// `options.runner`. std::nullopt when nothing is eligible; then `retry_in`,
// when given, tells how long until the earliest job held back only by
// min_age becomes eligible (nullopt: nothing is waiting on the delay).
std::optional<CiClaim> claimCiJob(const std::filesystem::path& state_root, const CiClaimOptions& options,
                                  std::optional<std::chrono::milliseconds>* retry_in = nullptr);

// Extends a lease by `lease_seconds` from now. False when the job is no longer
// claimed or `token` does not match -- the runner has lost the job (it was
// requeued) and must stop working on it without writing anything further.
bool renewCiLease(const std::filesystem::path& state_root, std::string_view job_id, std::string_view token,
                  unsigned lease_seconds);

// The claimed job and its lease, or std::nullopt when the job is not claimed.
std::optional<CiClaim> loadCiClaim(const std::filesystem::path& state_root, std::string_view job_id);
// Run a short transaction while the spool lock protects this exact, unexpired
// lease against release, requeue or renewal. This does not check dependency
// approval or inventory. Do not call other spool operations from the callback.
bool withLiveCiClaim(const std::filesystem::path& state_root, std::string_view job_id,
                     std::string_view runner, std::string_view token,
                     const std::function<void(const CiClaim&)>& transaction);

struct CiReapOptions {
  std::uint64_t now_epoch_seconds = 0;  // 0 = the current time
  unsigned max_attempts = kCiDefaultMaxAttempts;
  // Leases held by this runner are treated as lapsed at once: the runner has
  // restarted, so nothing it claimed before is still being worked on.
  std::string restarted_runner;
  // A queued job that no runner took for this long ends with an error saying
  // which runner it wanted; 0 waits for ever. Only the time it could have been
  // taken counts, not the wait for a needed job, an earlier run of the same
  // branch, or an approval.
  std::uint64_t queue_timeout_seconds = 0;
};

struct CiReapResult {
  std::vector<std::string> requeued;  // job ids put back into the spool
  std::vector<std::string> failed;    // job ids recorded as error after the last attempt
  std::vector<std::string> cancelled; // cancelled jobs whose runner was lost; never requeued
  std::vector<std::string> timed_out; // queued jobs that no runner took in time
  // When the earliest remaining lease lapses, so a caller can sleep until then.
  std::optional<std::uint64_t> next_expiry_epoch_seconds;
};

// Requeues every claimed job whose lease has lapsed (or that has no lease at
// all, a claim interrupted by a crash): the job goes back into the spool with
// its attempt incremented, the run record returns to Pending, and the lost
// attempt's step logs are kept aside under attempt-<n>/ in the run directory.
// A job that has used up `max_attempts` is recorded as an error instead.
CiReapResult reapCiLeases(const std::filesystem::path& state_root, const CiReapOptions& options);

// Gives a leased job back at once (a runner shutting down cleanly, or one that
// cannot work on it): the same requeue the reaper performs, without waiting
// for the lease to lapse and without counting against the attempt limit.
// False when the job is not claimed under `token`.
bool abandonCiJob(const std::filesystem::path& state_root, std::string_view job_id, std::string_view token,
                  std::string_view runner);

// Releases a leased job once its run has been recorded, like releaseCiJob, but
// only while `token` still holds the lease. A runner whose lease lapsed (or
// that gave the job back) must not release it: the job is queued again or
// already claimed by another runner, whose working entry and lease it would
// otherwise remove. False when the job is no longer claimed under `token`.
bool releaseCiClaim(const std::filesystem::path& state_root, std::string_view job_id, std::string_view token);

// Ensures <state_root>/ci/runs/<project>/<run_id>/steps exists (private) and
// returns the run directory, so the runner can stream step logs into it.
std::filesystem::path prepareCiRunDirectory(const std::filesystem::path& state_root,
                                            std::string_view project_name, std::string_view run_id);

// Ensures <state_root>/ci/runs/<project>/<run_id>/incoming exists (private)
// and returns it: the staging area for a run's outputs until it commits (see
// ci_results.hpp).
std::filesystem::path prepareCiIncomingDirectory(const std::filesystem::path& state_root,
                                                 std::string_view project_name, std::string_view run_id);

// What became of a request to change a run record. Several processes write the
// same record: the runner's progress stream, its final report, the reaper, a
// cancellation, the workflow's own bookkeeping. Every write is therefore
// checked against the record on disk, under one lock per project, and only a
// legal transition is stored: a final result is never replaced, and an attempt
// that lost its job never touches the record of the next one.
enum class CiRecordWrite {
  kStored,        // the record says this now (or said it already)
  kFinal,         // refused: the run already has its final result
  kNewerAttempt,  // refused: a later attempt of the job owns the record
  kGone,          // refused: the run no longer exists (updateCiRunRecord only)
};

// Atomically writes the run record (run.ini) into its run directory, creating
// both when they are missing. An unchanged record is not written again.
CiRecordWrite writeCiRunRecord(const std::filesystem::path& state_root, const CiRunRecord& record);
// The same for a run that must still exist: progress of a job whose run or
// project was deleted meanwhile must not bring it back.
CiRecordWrite updateCiRunRecord(const std::filesystem::path& state_root, const CiRunRecord& record);
// Records what publishing a finished workflow's outputs led to: the one case in
// which a final record is amended. The caller holds the publication lock.
CiRecordWrite publishCiRunRecord(const std::filesystem::path& state_root, const CiRunRecord& record);

// Ensures <run>/artifacts exists (private) and returns it, so the runner can
// stream a packed artifact bundle (<name>.tar) into it.
std::filesystem::path prepareCiArtifactDirectory(const std::filesystem::path& state_root,
                                                 std::string_view project_name, std::string_view run_id);

// Atomically writes an artifact's metadata sidecar (<name>.ini). The bundle
// blob (<name>.tar) must already be present for a stored artifact; a record with
// a non-empty note and no blob marks one that could not be stored. This sidecar
// is the artifact's commit point: loaders ignore a bundle without one.
void writeCiArtifactRecord(const std::filesystem::path& state_root, std::string_view project_name,
                           std::string_view run_id, const CiArtifactRecord& record);

// The retention sweep the runner runs periodically. It prunes run directories
// beyond `runs_keep` per project (oldest first), deletes ephemeral artifacts
// past their expiry, evicts the oldest artifacts while over a byte budget, and
// removes crash-orphaned bundles. Durable artifacts (expires 0) and, when
// `keep_latest` is set, the artifacts of each project's newest successful run
// (of its newest run while none succeeded) are never removed by the timer or
// the budget. A zero budget disables that budget. Returns the
// number of artifacts removed.
struct CiArtifactSweepOptions {
  std::uint64_t now_epoch_seconds = 0;
  std::uint64_t max_total_bytes = 0;    // 0 = no global budget
  std::uint64_t max_project_bytes = 0;  // 0 = no per-project budget
  std::size_t runs_keep = 0;            // 0 = keep every run directory
  bool keep_latest = true;
  // Diagnostic attempt-<n>/ directories kept per run (newest first).
  std::size_t attempts_keep = 3;
  // Age threshold for removing stale .rejected files from spool/working (0 = off).
  std::uint64_t rejected_max_age_seconds = 7ULL * 24 * 3600;
  // Optional CI cache root to sweep for expired/over-budget caches.
  std::filesystem::path cache_root;
  std::uint64_t cache_max_age_seconds = 30ULL * 24 * 3600;  // 0 = off
  std::uint64_t cache_max_total_bytes = 0;                  // 0 = unlimited
};
std::size_t sweepCiArtifacts(const std::filesystem::path& state_root,
                             const CiArtifactSweepOptions& options);

// --- dashboard side ---------------------------------------------------------

// What a compact status (the projects table) shows for a project, from its
// runs newest first: every run executing right now (one per busy runner) and
// the newest queued run, so a queued run never hides a running one and vice
// versa; with nothing active, just the newest run. `queued` receives how many
// runs are queued, so the queued pill can say "3 pending".
std::vector<CiRunRecord> ciRunsToShow(const std::vector<CiRunRecord>& newest_first, std::size_t* queued = nullptr);

// Loads up to `maximum` newest run records for a project, newest first. A
// missing runs directory means no runs; a malformed record is skipped.
// workflows_only excludes distributed children before applying the limit.
std::vector<CiRunRecord> loadCiRuns(const std::filesystem::path& state_root,
                                    std::string_view project_name, std::size_t maximum = 16, bool workflows_only = false);

// Loads one run record fresh from disk (with its artifacts). Unlike the cached
// dashboard snapshot this always reflects the record's current bytes, so a live
// status view sees the newest heartbeat, step count, and status. std::nullopt
// when the run is absent or its record is malformed.
std::optional<CiRunRecord> loadCiRun(const std::filesystem::path& state_root,
                                     std::string_view project_name, std::string_view run_id);

// Reads one step's captured log for a run, bounded to `cap` bytes. Returns
// std::nullopt when the run or its step log is absent. Used by the read-only
// dashboard to serve a log view.
std::optional<std::string> readCiRunLog(const std::filesystem::path& state_root,
                                        std::string_view project_name, std::string_view run_id,
                                        std::size_t step_index, std::size_t cap);

// The last `max_bytes` of a step's log and the log's full size: what a page
// that shows only the end of a possibly very large log needs (a step log may
// grow to ci_max_log_bytes). std::nullopt when the step log is absent.
struct CiLogTail {
  std::string bytes;
  std::uint64_t total = 0;
};
std::optional<CiLogTail> readCiRunLogTail(const std::filesystem::path& state_root, std::string_view project_name,
                                          std::string_view run_id, std::size_t step_index, std::size_t max_bytes);

// Reads up to `cap` bytes of a step's log starting at byte `offset`, for live
// tailing: only the bytes appended since `offset` are returned. An empty string
// means the log exists but has not grown past `offset` yet; std::nullopt means
// the step log is absent. Step logs are append-only, so an offset stays valid
// across polls.
std::optional<std::string> readCiRunLogChunk(const std::filesystem::path& state_root,
                                             std::string_view project_name, std::string_view run_id,
                                             std::size_t step_index, std::uint64_t offset, std::size_t cap);

// Reads one artifact bundle (<run>/artifacts/<name>.tar) for a run, bounded to
// `cap` bytes. Returns std::nullopt when it is absent or `name` is invalid. Used
// by the read-only dashboard to serve an artifact download.
std::optional<std::string> readCiArtifact(const std::filesystem::path& state_root,
                                          std::string_view project_name, std::string_view run_id,
                                          std::string_view artifact_name, std::size_t cap);

// --- cooperative cancellation -----------------------------------------------

// A run is cancelled by dropping a marker file in its run directory, which the
// runner polls between and within steps: on seeing it, the runner kills the
// current step's process group and records the run as Cancelled. This keeps the
// mutation off the read-only dashboard's Git and ref state — a front-end (the
// daemon on behalf of a loopback POST, or ckgit-admin) only writes a marker,
// and only the runner acts on it. Requesting a cancel for a finished or unknown
// run is harmless.

// Writes the cancel marker for a run. Returns false when the run directory does
// not exist (nothing to cancel); true once the marker is committed. Never waits
// for a publication: one that has already decided to publish goes on, and the
// request is then dropped.
bool requestCiCancel(const std::filesystem::path& state_root, std::string_view project_name,
                     std::string_view run_id);

// True when a run has a pending cancel marker. Used by the runner's poll loop.
bool isCiCancelRequested(const std::filesystem::path& state_root, std::string_view project_name,
                         std::string_view run_id);

// What an operator's cancel does: requests the cancel and ends at once whatever
// no runner has started, so a run that waits for an absent runner is over
// immediately rather than when that runner returns. False when the run does not
// exist.
bool cancelCiRun(const std::filesystem::path& state_root, std::string_view project_name, std::string_view run_id);

// Removes a run's cancel marker if present. The runner clears it when the run
// ends so a marker never outlives the run it targeted.
void clearCiCancel(const std::filesystem::path& state_root, std::string_view project_name,
                   std::string_view run_id);

// --- releases (durable, tag-scoped) -----------------------------------------

// True for a tag name safe to use as a release directory: non-empty, bounded,
// [A-Za-z0-9._-], and not "." or "..". Hierarchical (slashed) tags are not
// eligible for releases in this version.
bool isValidReleaseTag(std::string_view tag);

// Runner: ensure releases/<project>/<tag> exists (private) and return it, so the
// runner can stream durable release asset bundles into it.
std::filesystem::path prepareCiReleaseDirectory(const std::filesystem::path& state_root,
                                                std::string_view project_name, std::string_view tag);

// Runner: write a release asset's sidecar (<name>.ini) beside its bundle. The
// asset's expires_epoch_seconds must be 0 (durable); the sweep never touches it.
void writeCiReleaseArtifactRecord(const std::filesystem::path& state_root, std::string_view project_name,
                                  std::string_view tag, const CiArtifactRecord& record);

// Runner: write the release record (release.ini). This is the release's commit
// point; loaders ignore a tag directory without one.
void writeCiReleaseRecord(const std::filesystem::path& state_root, std::string_view project_name,
                          const CiReleaseRecord& record);

// Dashboard: load a project's releases, newest first (by creation time), each
// with its assets. A malformed release is skipped.
std::vector<CiReleaseRecord> loadReleases(const std::filesystem::path& state_root,
                                          std::string_view project_name, std::size_t maximum = 64);

// Client: parses a bounded, version-1 `releases` control response (see
// docs/protocol/01-ssh-and-control-v1.md) into the same record type
// `loadReleases` returns. Every tag, commit, name, and checksum is
// re-validated; a release's assets are the `asset` lines that follow it up to
// the next `release` line.
std::vector<CiReleaseRecord> parseReleasesControlResponse(std::string_view response);

// Dashboard: read one release asset bundle (releases/<project>/<tag>/<name>.tar),
// bounded to `cap`. std::nullopt when absent or a name/tag is invalid.
std::optional<std::string> readCiReleaseAsset(const std::filesystem::path& state_root,
                                              std::string_view project_name, std::string_view tag,
                                              std::string_view asset_name, std::size_t cap);

// Puts a complete release in place of whatever its tag had, in one step: a
// reader sees the old release or the new one, never a part of either.
// `bundles` is a private directory on the state root's file system with
// `<asset>.tar` for every asset of `release` that has bytes; the records are
// added to it, everything is made durable, and the directory becomes the
// release. `still_wanted` is asked last, when nobody else can change this
// project's releases; false leaves the tag's release as it is. Returns whether
// the release was published.
bool publishCiRelease(const std::filesystem::path& state_root, std::string_view project_name,
                      const CiReleaseRecord& release, const std::filesystem::path& bundles,
                      const std::function<bool()>& still_wanted);
// Removes a tag's release if `condition` says so about the release it has;
// asked under the same lock as publishCiRelease.
bool removeCiReleaseIf(const std::filesystem::path& state_root, std::string_view project_name, std::string_view tag,
                       const std::function<bool(const CiReleaseRecord&)>& condition);
// Deletes a single release and all its assets. Used when a tag is deleted.
void removeCiRelease(const std::filesystem::path& state_root, std::string_view project_name,
                     std::string_view tag);

// --- registered runners -----------------------------------------------------

// A remote runner the administrator registered (ckgit-admin runner add), at
// ci/runners/<name>.ini. Its key in authorized_keys decides whether it can
// connect at all; the record lets an administrator drain it (disabled: it
// finishes its current job but claims no new one) and shows when it was last
// seen and which build it runs.
struct CiRunnerRecord {
  std::string name;
  bool enabled = true;
  std::uint64_t last_seen_epoch_seconds = 0;
  std::string version;  // the runner's build version, as it reported it
  // Labels an administrator gave the runner (`ckgit-admin runner labels`),
  // matched against a workflow's `runs_on:`; its name counts as one too.
  std::vector<std::string> labels;
};

void writeCiRunnerRecord(const std::filesystem::path& state_root, const CiRunnerRecord& record);
// Atomically loads, mutates, and writes a runner record under an exclusive
// lock on ci/runners/. Returns false without writing if mutate returns false.
bool updateCiRunnerRecord(const std::filesystem::path& state_root, std::string_view name,
                          const std::function<bool(std::optional<CiRunnerRecord>&)>& mutate);
std::optional<CiRunnerRecord> loadCiRunnerRecord(const std::filesystem::path& state_root, std::string_view name);
std::vector<CiRunnerRecord> loadCiRunnerRecords(const std::filesystem::path& state_root);
// Removes a runner's record; false when there was none.
bool removeCiRunnerRecord(const std::filesystem::path& state_root, std::string_view name);
// Updates last-seen (and the version, when given) of a known runner, creating
// its record when there is none. Best-effort.
void noteCiRunnerSeen(const std::filesystem::path& state_root, std::string_view name, std::string_view version);

// Every claimed job with its lease: what each runner is working on now.
std::vector<CiClaim> listCiClaims(const std::filesystem::path& state_root);
// Every queued job, oldest first.
std::vector<CiJobRequest> listCiQueuedJobs(const std::filesystem::path& state_root);

// When the server's own runner last asked for work and the labels it did it
// with; std::nullopt when it never has.
struct CiPrimaryRunner {
  std::uint64_t last_seen_epoch_seconds = 0;
  std::vector<std::string> labels;
};
std::optional<CiPrimaryRunner> loadCiPrimaryRunner(const std::filesystem::path& state_root);

// Whether a remote runner said, when it last asked for work, that it can fetch
// the artifacts of other jobs. Kept beside its record, best-effort.
void noteCiRunnerArtifactFetch(const std::filesystem::path& state_root, std::string_view name, bool supported);
bool ciRunnerFetchesArtifacts(const std::filesystem::path& state_root, std::string_view name);

// --- damaged files ----------------------------------------------------------

// A CI state file that cannot be read as what it should be (malformed, not
// private, not a regular file) never stops CI: it is renamed to
// `<name>.rejected`, reported once on stderr, and the work goes on without it.
// The run it belonged to is restored from a second copy where one exists, and
// otherwise ends with an error. This counts the files set aside and not yet
// removed (the retention sweep removes them after a week), for
// checkCiHealth (ci_health.hpp) and `ckgit-admin doctor`.
std::size_t countCiSetAsideFiles(const std::filesystem::path& state_root);

// --- final states -----------------------------------------------------------

// Ends the publication of a finished workflow: stores its final record, then
// the marker that nothing more is to be published, and lets the next run of
// the branch go ahead. The caller holds the run's publication lock (an
// exclusive flock on its run directory).
void completeCiPublication(const std::filesystem::path& state_root, const CiRunRecord& record);
// Gives up publishing a finished workflow: a success becomes `status` with
// `reason` as its detail; any other result stands and the reason is added.
// Takes the publication lock. False when there was nothing left to publish, or
// when `wait` is false and it is being published right now: whoever holds the
// queue's lock must not wait for that.
bool abandonCiPublication(const std::filesystem::path& state_root, std::string_view project_name,
                          std::string_view run_id, CiRunStatus status, const std::string& reason,
                          bool wait = true);

// The runs whose final result became known and was not acknowledged yet, oldest
// first: a run of one job when its result is stored, a workflow when its
// results are published or given up. Each such run is noted durably before its
// final record is written, so a reader that acts on a run and then
// acknowledges it misses none and, after a crash, may see one twice. A note
// nobody acknowledges is dropped after a week by the retention sweep.
std::vector<CiRunRecord> listCiFinishedRuns(const std::filesystem::path& state_root);
void acknowledgeCiFinishedRun(const std::filesystem::path& state_root, std::string_view run_id);

// --- per-project opt-in -----------------------------------------------------

// Records whether a project runs CI, at ci/projects/<project>.ini. CI is
// off until an administrator turns it on, so a push to a project that never
// opted in is never executed.
void setProjectCiEnabled(const std::filesystem::path& state_root, std::string_view project_name,
                         bool enabled);

// True only when the project has an explicit, well-formed opt-in record with
// ci_enabled=true. Absent or malformed configuration reads as disabled.
bool isProjectCiEnabled(const std::filesystem::path& state_root, std::string_view project_name);

// Removes a project's CI opt-in and its whole run history. Used when a project
// is deleted so no orphaned CI state is left behind.
void removeProjectCi(const std::filesystem::path& state_root, std::string_view project_name);

// Explicit operator pruning of terminal CI runs and ephemeral artifacts (WP6).
// Safety invariants: never prunes Pending/Running runs or runs referenced by a
// durable release record under state/releases/<project>/<tag>/release.ini.
struct CiPruneOptions {
  std::optional<std::size_t> keep_runs = 50;
  std::optional<std::uint64_t> keep_days;
  bool artifacts_only = false;
  bool dry_run = false;
  std::uint64_t now_epoch_seconds = 0;  // 0 = current wall-clock time
};

struct CiPruneResult {
  std::size_t runs_removed = 0;
  std::size_t artifacts_removed = 0;
  std::uint64_t bytes_reclaimed = 0;
  std::size_t preserved_active = 0;
  std::size_t preserved_release = 0;
  std::vector<std::string> affected_runs;
};

CiPruneResult pruneCiRuns(const std::filesystem::path& state_root,
                          std::optional<std::string_view> project_name,
                          const CiPruneOptions& options);

}  // namespace ckgit
