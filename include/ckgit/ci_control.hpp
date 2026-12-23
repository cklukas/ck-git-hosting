// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/ci_health.hpp"
#include "ckgit/ci_store.hpp"

namespace ckgit {

// The CI control responses behind `ckgit ci` (docs/protocol/01-ssh-and-control-v1.md):
// the daemon formats them from the CI store and the client parses them back,
// so both ends share one definition of every line. Every response is bounded
// printable ASCII; free text (refs, details, step names, notes, log bytes)
// travels hex-encoded, and each timestamp is judged against the server clock
// the response carries rather than the client's.

// One run as listed by `ci-status` and `ci-overview`: the record's header
// fields only (`run` carries no detail, steps, or artifacts) plus the number of
// completed steps, which is also the running step's index.
struct CiRunSummary {
  CiRunRecord run;
  std::size_t completed_steps = 0;
};

struct CiProjectStatus {
  std::string project_name;
  bool ci_enabled = false;
  std::vector<CiRunSummary> runs;  // newest first
};

// `ci-status` reports one project with its kMaximumControlCiRuns newest runs;
// `ci-overview` reports every hosted project with its newest run and, when that
// run is not active, the newest active one (see kControlCiOverviewScanRuns).
struct CiStatusReport {
  std::uint64_t server_epoch_seconds = 0;
  std::vector<CiProjectStatus> projects;
};

// `ci-run`: one run with its detail, completed steps, and artifacts.
struct CiRunReport {
  std::uint64_t server_epoch_seconds = 0;
  CiRunRecord run;
};

// Optional, runner-reported execution properties. Separate operation preserves
// the existing ci-run wire format for older clients.
std::string formatCiExecutionControlResponse(const CiRunRecord& run);
std::optional<CiExecutionReport> parseCiExecutionControlResponse(std::string_view response);

// `ci-run-info` and `ci-status-info`: what `ci-run` and `ci-status` leave out
// for the runs they report -- when each was queued, how long it stood idle, why
// it waits, how its publication stands, and what it repeats. Operations of
// their own, so the older replies stay as they are.
struct CiInfoReport {
  std::uint64_t server_epoch_seconds = 0;
  std::vector<CiRunInfo> runs;
};
std::string formatCiInfoControlResponse(const CiInfoReport& report);
CiInfoReport parseCiInfoControlResponse(std::string_view response);
// Adds what an info says about a run to the run's record.
void applyCiRunInfo(const CiInfoReport& report, CiRunRecord& run);
const CiRunInfo* findCiRunInfo(const CiInfoReport& report, std::string_view run_id);

// `ci-placement`: the runner that executes (or executed) a run -- "primary"
// for the server's own, a remote runner's name otherwise, empty while the run
// is queued -- and which attempt the run is on.
struct CiRunPlacement {
  std::string runner;
  unsigned attempt = 1;
};

struct CiWorkflowJobSummary {
  std::string name;
  std::string run_id;
  CiRunStatus status = CiRunStatus::Pending;
  CiRunPlacement placement;
  std::vector<std::string> runs_on;
  // The workflow job says `optional: true`. Carried only by `ci-jobs2`; a
  // `ci-jobs` reply (and an older server) reports every job as required.
  bool optional = false;
};
struct CiJobsReport {
  std::string parent_run_id;
  std::vector<CiWorkflowJobSummary> jobs;
};
// Hosting-side reader; immutable job mapping plus current child placement/status.
CiJobsReport loadCiJobsReport(const std::filesystem::path& state_root,
    std::string_view project, std::string_view parent_run_id);
// `ci-jobs` replies with seven fields per job; `ci-jobs2` (with_roles) adds an
// eighth, "optional" or "required". The two differ in nothing else.
std::string formatCiJobsControlResponse(const CiJobsReport& report, bool with_roles = false);
CiJobsReport parseCiJobsControlResponse(std::string_view response, bool with_roles = false);

// `ci-log`: up to kMaximumControlLogChunkBytes of one step's log starting at
// `offset`. `complete` means the step's log has ended and this chunk reaches
// its last byte; otherwise the caller asks again from offset + bytes.size().
struct CiLogChunk {
  std::uint64_t offset = 0;
  std::string bytes;
  bool complete = false;
};

// Strips a record down to the fields a summary line carries.
CiRunSummary summarizeCiRun(const CiRunRecord& run);

// Formatters throw std::length_error when the response would exceed
// kMaximumControlResponseBytes, and std::invalid_argument for a record that
// cannot be represented (an invalid id, name, commit, or oversized text).
// Parsers throw std::invalid_argument for any framing, count, order, or field
// that does not match the documented grammar.
std::string formatCiStatusControlResponse(const CiStatusReport& report);
CiStatusReport parseCiStatusControlResponse(std::string_view response);

std::string formatCiRunControlResponse(const CiRunReport& report);
// `project_name` is the project the request named; it fills run.project_name.
CiRunReport parseCiRunControlResponse(std::string_view response, std::string_view project_name);

std::string formatCiPlacementControlResponse(const CiRunRecord& run);
CiRunPlacement parseCiPlacementControlResponse(std::string_view response);

// The placement note `ci-run` folds into a run's detail line ("on uconsole,
// attempt 2"), for clients older than `ci-placement`; empty for a first
// attempt on the primary. strippedCiPlacementDetail removes exactly that note
// from a received detail line again, once the placement is known separately.
std::string ciPlacementNote(const CiRunPlacement& placement);
std::string strippedCiPlacementDetail(const std::string& detail, const CiRunPlacement& placement);

std::string formatCiLogControlResponse(const CiLogChunk& chunk);
// Rejects a response for any other offset than the one requested.
CiLogChunk parseCiLogControlResponse(std::string_view response, std::uint64_t requested_offset);

}  // namespace ckgit
