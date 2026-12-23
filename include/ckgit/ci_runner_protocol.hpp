// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/ci_results.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_store.hpp"

namespace ckgit {

// The runner protocol, versions 1 and 2: how a remote runner works on the main
// host's queue through the restricted SSH account. A runner key's forced
// command accepts only
//
//   ckgit-runner 1 hello <version-hex>
//   ckgit-runner 1 claim <wait-seconds>
//   ckgit-runner 1 upload-pack <job-id> <token> <project>
//   ckgit-runner 1 artifacts <job-id> <token>
//   ckgit-runner 1 fetch <job-id> <token> <run-id> <name> <offset> <length>
//   ckgit-runner 1 stream <job-id> <token>
//   ckgit-runner 1 heartbeat <job-id> <token>
//   ckgit-runner 1 put <job-id> <token> <kind> <name> <offset> <total> <sha256>
//   ckgit-runner 1 finish <job-id> <token>
//   ckgit-runner 1 abandon <job-id> <token>
//
// with unquoted tokens of [A-Za-z0-9._-] only, and runs them in the gateway
// (`ck-ci-runnerd gateway`) on the main host. Payloads -- a put's chunk, a
// finish's final record, a stream's frames, upload-pack's pack protocol -- use
// the SSH session's stdin and stdout. Every operation on a job carries the
// lease token its claim returned; a request with any other token is refused,
// so a runner that lost its job can never write into the next attempt.
//
// What a version gained later is offered by the main host's greeting and used
// only then: `execution_report=1`, `isolation_claim=1` (an isolation profile
// behind claim's wait), and `artifact_fetch=1`. A runner that can fetch the
// artifacts of other jobs answers the last by ending its claims with the word
// `artifacts`; only such a runner is given a job with `needs_artifacts:`.
// `artifacts` lists what the job may fetch and `fetch` returns a part of one of
// those bundles, nothing else.

inline constexpr int kCiRunnerProtocolVersion = 2;
inline constexpr unsigned kMaximumCiClaimWaitSeconds = 120;
inline constexpr std::size_t kMaximumCiFinishPayloadBytes = 512 * 1024;
inline constexpr std::size_t kMaximumCiClaimResponseBytes = 256 * 1024;
// A stream's log frame carries at most this many bytes.
inline constexpr std::size_t kMaximumCiLogFrameBytes = 64 * 1024;

// A fetch returns at most this many bytes of an artifact.
inline constexpr std::uint64_t kMaximumCiFetchChunkBytes = 4u << 20;

enum class CiRunnerOp {
  kHello, kClaim, kUploadPack, kStream, kHeartbeat, kPut, kFinish, kAbandon, kStartPermit, kConsumePermit,
  kArtifacts, kFetch
};

struct CiRunnerCommand {
  unsigned protocol_version = 1;  // legacy default until explicitly negotiated
  CiRunnerOp op = CiRunnerOp::kHello;
  std::string version_hex;  // hello
  unsigned wait_seconds = 0;  // claim
  std::string isolation;  // claim: empty (legacy), lpac, or hyperv-hcs
  bool artifacts = false;  // claim: this runner can fetch the artifacts of other jobs
  std::string job_id;
  std::string token;
  std::string project;  // upload-pack
  std::string kind;     // put: artifact, asset, or pages
  std::string name;     // put, fetch
  std::string run_id;   // fetch: the run that holds the artifact
  std::uint64_t offset = 0;
  std::uint64_t length = 0;  // fetch
  std::uint64_t total = 0;
  std::string sha256;
  std::string platform;      // start-permit: linux, macos, windows
  std::string architecture;  // start-permit: x64, arm64
};

// Parses a complete `ckgit-runner 1 ...` command line; std::nullopt (with a
// safe `reason`) for anything else.
std::optional<CiRunnerCommand> parseCiRunnerCommand(std::string_view command, std::string* reason = nullptr);
// The command line for `command`, as the runner sends it.
std::string formatCiRunnerCommand(const CiRunnerCommand& command);

// The policy a runner must apply, sent with every claimed job: the main host's
// limits are authoritative (a runner may only tighten them).
struct CiRemotePolicy {
  unsigned timeout_seconds = 1800;
  std::uint64_t max_log_bytes = 1u << 20;
  std::uint64_t artifact_max_bytes = static_cast<std::uint64_t>(256) << 20;
  bool allow_network = false;
  unsigned lease_seconds = kCiDefaultLeaseSeconds;
};

// A claimed job as the runner receives it.
struct CiRemoteJob {
  CiPreparedJob prepared;
  std::string token;
  CiRemotePolicy policy;
};

// `claim`'s answer: "none\n", "job\n" (v1), or "job2\n" with child assignment (v2).
std::string formatCiClaimResponse(const CiPreparedJob& prepared, const CiLease& lease, const CiRemotePolicy& policy,
                                  unsigned protocol_version = 1);
// std::nullopt for "none"; throws std::invalid_argument for a malformed answer.
std::optional<CiRemoteJob> parseCiClaimResponse(std::string_view response);

// `artifacts`' answer: one line for each artifact the job may fetch.
std::string formatCiNeededArtifacts(const std::vector<CiNeededArtifact>& artifacts);
// Throws std::invalid_argument for a malformed answer.
std::vector<CiNeededArtifact> parseCiNeededArtifacts(std::string_view response);

// Experimental wire representation only. Parsing this object neither issues
// nor consumes a permit; the disabled gateway has no permit operation yet.
// The server must atomically record a fresh nonce and consume it once under
// the lease and approval policy before any future runner can start a job.
inline constexpr std::uint64_t kMaximumCiDependencyPermitLifetimeSeconds = 120;
// Recognizes a future explicit protocol-3 offer only; current gateways never
// advertise it and callers must not infer that this runner implements it.
bool ciServerAdvertisesDependencyPermitV1(std::string_view hello, unsigned negotiated_protocol);
struct CiDependencyStartPermit {
  std::string project, commit, lock_sha256, inventory_sha256;
  std::string platform, architecture, abi;
  std::string job_id, lease_sha256, nonce;
  unsigned attempt = 0;
  std::uint64_t issued_epoch = 0, expires_epoch = 0;
};
std::string formatCiDependencyStartPermit(const CiDependencyStartPermit& permit);
CiDependencyStartPermit parseCiDependencyStartPermit(std::string_view payload);
bool ciDependencyStartPermitValidAt(const CiDependencyStartPermit& permit, std::uint64_t now);

// `finish`'s payload: the final record and the outputs the run declared.
struct CiFinishReport {
  CiRunStatus status = CiRunStatus::Error;
  std::uint64_t started_epoch_seconds = 0;
  std::string detail;
  std::vector<CiStepResult> steps;
  std::vector<CiDeclaredOutput> outputs;
  std::optional<CiExecutionReport> execution;
};
std::string formatCiFinishReport(const CiFinishReport& report);
CiFinishReport parseCiFinishReport(std::string_view payload);

// --- stream frames ------------------------------------------------------------
//
// Runner to main host, one line each (a log line is followed by exactly
// <length> raw bytes):
//   started <epoch>
//   step-start <n> <name-hex>
//   log <n> <offset> <length>
//   step-end <n> <exit> <timed-out 0|1> <truncated 0|1> <name-hex>
//   heartbeat
//   progress <detail-hex>
//   execution <versioned-report|->  (only after execution_report=1 negotiation; - clears)
// Main host to runner:
//   held <n> <bytes>      (at stream start, for every step log it holds)
//   ready
//   ack <n> <bytes>       (log bytes of step n held durably)
//   cancel
//   lease-lost
// An empty hex field is written as "-".

std::string hexOrDash(std::string_view text);
std::optional<std::string> fromHexOrDash(std::string_view token, std::size_t cap);

}  // namespace ckgit
