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
  kCiNew, kCiStart, kCiRerun, kCiRequest,
  kCalendar, kDay, kGraph, kCiRuns, kCiRun, kCiCancel, kCiLog, kCiLogStream, kCiArtifact, kReleases, kReleaseAsset,
  kCiRunners, kSearchAll, kHealth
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
  // The text to search for, or the words the project list is filtered by.
  std::string query;
  // Search only: letters match in one case. The default ignores it.
  bool exact_case = false;
  // Project list only: just the projects whose last finished CI run failed.
  bool only_failing = false;
  int year = 0;
  int month = 0;
  int day = 0;
  bool sort_by_name = false;
  // From the query string, see applyRouteQuery(); 0 when none was asked for.
  std::size_t page = 0;
  // CI log route: which run and which step's log to serve. For kCiRequest the
  // key of the request (see ci_manual.hpp).
  std::string run_id;
  int step = -1;
};

bool isObjectId(std::string_view value);
// The start of an object name: at least the seven digits Git prints itself.
bool isShortObjectId(std::string_view value);
// True for an address of this site that can be sent as a redirect: a route,
// optionally followed by a query string.
bool isLocalAddress(std::string_view address);
// Encode a ref or repository path; slash separators are deliberately retained.
std::string encodePathSegment(std::string_view value);
// Decode text in the canonical uppercase escape spelling only; encoded
// slashes, controls, invalid UTF-8 and backslashes are rejected.
std::optional<std::string> decodePathSegment(std::string_view value);
// Encode a single route token (such as a search query or encoded compare ref),
// percent-encoding slashes and delimiters as well as non-unreserved bytes.
std::string encodeRouteToken(std::string_view value);
// Decode a search query token from a route segment (accepting uppercase or
// lowercase hex escapes, rejecting control bytes and invalid UTF-8).
std::optional<std::string> decodeRouteToken(std::string_view value);
// Decode a single parameter from an application/x-www-form-urlencoded query string.
std::optional<std::string> parseQueryParameter(std::string_view query_string, std::string_view key);
// The same canonical spelling for repository paths. Git names are bytes, so
// anything but NUL is a valid part of one and stays reachable.
std::optional<std::string> decodeRepositoryPath(std::string_view value);
// A link may be offered exactly when this finds a route for its address.
Route parseHttpRoute(std::string_view target);
// Adds the options a page takes from "?name=value" pairs; others are ignored.
void applyRouteQuery(Route& route, std::string_view query_string);

}  // namespace ckgit
