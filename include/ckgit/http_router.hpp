// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "ckgit/text.hpp"

namespace ckgit {

inline constexpr std::size_t kMaximumRouteBytes = 8192;
inline constexpr std::size_t kMaximumRouteComponentBytes = 255;
inline constexpr std::size_t kMaximumRoutePathDepth = 32;

enum class RouteKind {
  kNotFound, kTable, kOverview, kCommits, kCommit, kTree, kBlob, kSource, kRaw,
  kHistory, kBlame, kCompare, kSearch, kArchive,
  kCalendar, kDay, kGraph, kCiRuns, kCiRun, kCiCancel, kCiLog, kCiLogStream, kCiArtifact, kReleases, kReleaseAsset,
  kCiRunners
};

// Whether a route changes something and therefore takes only a guarded POST
// (see RequestGuard). Every new kind has to be placed in its switch.
bool isActionRoute(RouteKind kind);

struct Route {
  RouteKind kind = RouteKind::kNotFound;
  std::string project;
  std::string ref;
  std::string path;
  std::string cursor;
  bool cursor_after = false;
  std::string query;
  int year = 0;
  int month = 0;
  int day = 0;
  bool sort_by_name = false;
  // CI log route: which run and which step's log to serve.
  std::string run_id;
  int step = -1;
};

bool isObjectId(std::string_view value);
// Encode a ref or repository path; slash separators are deliberately retained.
std::string encodePathSegment(std::string_view value);
// Decode only the canonical uppercase escape spelling; encoded slashes,
// controls, invalid UTF-8 and backslashes are rejected.
std::optional<std::string> decodePathSegment(std::string_view value);
// Encode a single route token (such as a search query or encoded compare ref),
// percent-encoding slashes and delimiters as well as non-unreserved bytes.
std::string encodeRouteToken(std::string_view value);
// Decode a search query token from a route segment (accepting uppercase or
// lowercase hex escapes, rejecting control bytes and invalid UTF-8).
std::optional<std::string> decodeRouteToken(std::string_view value);
// Decode a single parameter from an application/x-www-form-urlencoded query string.
std::optional<std::string> parseQueryParameter(std::string_view query_string, std::string_view key);
Route parseHttpRoute(std::string_view target);

}  // namespace ckgit
