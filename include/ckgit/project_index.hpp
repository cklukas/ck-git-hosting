// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "ckgit/project_summary.hpp"
#include "ckgit/ci_control.hpp"

namespace ckgit {

inline constexpr std::size_t kProjectIndexCommitLimit = 200000;
inline constexpr std::size_t kProjectIndexRefLimit = 500;
inline constexpr std::size_t kProjectIndexReadmeLimit = 512 * 1024;
inline constexpr std::size_t kProjectIndexCiLogLimit = 1u << 20;
inline constexpr std::size_t kProjectIndexCiArtifactLimit = static_cast<std::size_t>(512) << 20;

// In-memory snapshots. Construction only inventories the root and creates
// placeholders: start() performs the Git work on one background thread. All
// HTTP readers only copy already-published records, never run Git or write.
class ProjectIndex {
 public:
  explicit ProjectIndex(
      const std::filesystem::path& repo_root,
      const std::optional<std::filesystem::path>& state_root = std::nullopt);
  ~ProjectIndex();
  ProjectIndex(const ProjectIndex&) = delete;
  ProjectIndex& operator=(const ProjectIndex&) = delete;

  void start();
  void stop();
  // Deduplicated, asynchronous, and deliberately forced even when refs have
  // not changed: registration and event updates also use this operation.
  void refresh(std::string_view project_name);
  // Publishes checkout/event changes immediately, with no Git subprocesses.
  // Read failures preserve metadata and appear in index_error, so refreshing
  // a derived cache cannot fail an already-successful registration RPC.
  void refreshMetadata(std::string_view project_name);
  // Synchronous sweep for administration and tests. Background sweeps run
  // every 60 seconds; unchanged fingerprints avoid expensive rebuilding.
  void sweep();
  void erase(std::string_view project_name);
  std::vector<ProjectSummary> snapshot() const;
  // Table rows omit the potentially large README, activity, refs and event
  // collections. Full snapshots and find() retain every indexed field.
  std::vector<ProjectSummary> tableSnapshot() const;
  std::optional<ProjectSummary> find(std::string_view project_name) const;
  // Whether the background thread does its work: kFailing when it could not
  // read the project folder at its last attempt, or came to no result for far
  // longer than one project may take.
  enum class Health { kBuilding, kReady, kFailing };
  Health health() const;
  // Reads one CI step log on demand (bounded), for the read-only log view. It
  // touches only the private state root and never runs Git.
  std::optional<std::string> readCiLog(std::string_view project_name, std::string_view run_id,
                                       std::size_t step_index) const;
  // Reads only the last `max_bytes` of a step log (and its full size): for a
  // page that shows the end of a log that may be far larger than it can hold.
  std::optional<CiLogTail> readCiLogTail(std::string_view project_name, std::string_view run_id,
                                         std::size_t step_index, std::size_t max_bytes) const;
  // Reads one run fresh from disk (with artifacts), bypassing the cached
  // snapshot so the live status page reflects the run's current bytes.
  std::vector<CiWorkflowJobSummary> readCiJobs(std::string_view project_name, std::string_view run_id) const;
  std::optional<CiRunRecord> readCiRun(std::string_view project_name, std::string_view run_id) const;
  // Reads only a step log's bytes appended past `offset`, for live SSE tailing.
  std::optional<std::string> readCiLogChunk(std::string_view project_name, std::string_view run_id,
                                            std::size_t step, std::uint64_t offset, std::size_t cap) const;
  // Requests cancellation of a run (drops its marker for the runner to honour).
  // Returns false when no such run exists. The only index entry point that
  // writes: it touches the private CI state, never Git or the ref cache.
  bool requestCiCancel(std::string_view project_name, std::string_view run_id) const;
  // Reads one CI artifact bundle on demand (bounded), for the download route.
  std::optional<std::string> readCiArtifact(std::string_view project_name, std::string_view run_id,
                                            std::string_view artifact_name) const;
  // Reads one durable release asset bundle on demand (bounded), for download.
  std::optional<std::string> readReleaseAsset(std::string_view project_name, std::string_view tag,
                                              std::string_view asset_name) const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ckgit
