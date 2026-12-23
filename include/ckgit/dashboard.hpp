// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>
#include "ckgit/http_router.hpp"
#include "ckgit/project_summary.hpp"
#include "ckgit/web_repository.hpp"
namespace ckgit {
struct DashboardResponse {
  int status{200};
  std::string body;
  std::string content_type{"text/html; charset=utf-8"};
  bool raw{false};
  // True when a raw download (e.g. /archive/<branch>.tar.gz) resolves a mutable
  // ref and must revalidate via ETag instead of advertising immutable caching.
  bool mutable_raw{false};
  std::string filename;
  std::string location;
  // Optional Content-Security-Policy override. Empty keeps the default strict
  // policy; the log-follow page sets a scoped policy that additionally permits
  // its nonce'd inline script and a same-origin EventSource connection.
  std::string csp;
  std::string etag;
  std::string allow;
};
DashboardResponse renderDashboard(const Route& route, const ProjectSummary& project,
                                   const std::filesystem::path& repository,
                                   std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25),
                                   std::string_view if_none_match = {});
// Searches the default branches of all projects in the given order, within one
// time limit for the whole request. What was left out is named on the page.
inline constexpr std::chrono::milliseconds kSiteSearchTimeLimit{15000};
inline constexpr std::size_t kMaximumSiteSearchLines = 200;
inline constexpr std::size_t kMaximumSiteSearchLinesPerProject = 10;
DashboardResponse renderSiteSearch(const Route& route, const std::vector<ProjectSummary>& projects,
                                   const std::filesystem::path& repository_root,
                                   std::chrono::milliseconds limit = kSiteSearchTimeLimit);
// The page for a failure outside any project, such as an unknown address.
DashboardResponse renderError(int status, const std::string& message);
DashboardResponse renderDashboardError(const Route& route, const ProjectSummary& project,
                                        int status, const std::string& message);
std::vector<std::string> renderGraphRows(const std::vector<WebCommit>& commits);
std::string renderCommitRows(const std::string& project, const std::vector<WebCommit>& commits);
std::string renderCalendarGrid(const std::string& project, const std::string& ref,
                               int year, int month, const ActivityData& activity);
}  // namespace ckgit
