// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/ci_store.hpp"

namespace ckgit {

// Running a finished run again: all of it, only the jobs that did not succeed,
// or one job. A re-run is a run of its own, with a new id, of the same commit
// and ref; its record names the run it repeats (CiRunRecord::rerun_of, the
// first run when a re-run is itself repeated).
//
// What it may publish:
//   - A re-run of the whole run publishes like the original.
//   - A re-run of the failed jobs takes over the results and artifacts of the
//     jobs that succeeded. Together they are the whole workflow, so it
//     publishes like the original, too. A job that succeeded runs again when
//     its outcome cannot be taken over: it needs a job that runs again, its
//     artifact is needed and has expired, or it builds the Pages site, which
//     is not kept.
//   - A re-run of one job publishes a release or a Pages site only if the
//     results of all other required jobs can be taken over; a job that was
//     built from the repeated one's earlier artifact cannot. Otherwise it
//     keeps its artifacts and publishes nothing.
//   - A site never replaces that of a run newer than the original, and a
//     release only while the tag still names the commit (commitCiRun).
// All jobs of a re-run of some jobs build the original's sister commits; a
// re-run of the whole run resolves them anew.

enum class CiRerunScope { kRun, kFailedJobs, kJob };

struct CiRerunRequest {
  std::string project_name;
  std::string run_id;  // the finished run to repeat
  CiRerunScope scope = CiRerunScope::kRun;
  std::string job_name;  // kJob: which
  std::string client_id = "admin-rerun";
  std::string new_run_id;  // the id of the new run when the caller chose it before; empty: a new one
  std::string origin;      // see CiJobRequest::origin
};

struct CiRerunPlan {
  std::string original_run_id;
  std::vector<std::string> jobs;  // what runs again, in workflow order; empty: a run without separate jobs
  std::vector<CiJobRun> reused;   // the results taken over
  bool publishes = true;          // false: artifacts only, no release and no Pages site
};

// What such a re-run would do. Throws std::runtime_error with the reason when
// it is not possible: the run is unknown or not over, no job of it failed, or
// something a job needs is gone.
CiRerunPlan planCiRerun(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                        const CiRerunRequest& request);

struct CiRerun {
  std::string run_id;  // the new run
  CiRerunPlan plan;
};
// Queues it. Throws like planCiRerun, and when CI is not enabled for the project.
CiRerun rerunCi(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                const CiRerunRequest& request);

// The original of `run_id` and its re-runs that are still kept, oldest first,
// including the run itself. Only that run when it was never repeated. Other
// re-runs are looked for among the project's 512 newest runs.
std::vector<CiRunRecord> listCiRerunChain(const std::filesystem::path& state_root, std::string_view project,
                                          std::string_view run_id);

}  // namespace ckgit
