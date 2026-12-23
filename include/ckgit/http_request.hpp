// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ckgit {

enum class HttpMethod { kGet, kHead, kPost };

// Controls request-target validation strictness:
// - kStrict: dashboard canonical route validation (default, used by ck-git-hostingd)
// - kStaticSite: RFC 3986 percent-encoded path validation for static file servers
//   (ck-pagesd and ckdocs serve), allowing lowercase hex escapes, encoded unreserved
//   bytes, and URI sub-delims while still forbidding controls and backslashes.
enum class HttpTargetMode { kStrict, kStaticSite };

struct HttpRequest {
  HttpMethod method;
  std::string target;
  // The Origin and Sec-Fetch-Site header values, or empty when absent: where a
  // form was sent from. RequestGuard checks them before anything is changed.
  std::string origin;
  std::string fetch_site;
  // The Last-Event-ID header, or empty. An SSE client sends it on reconnect so
  // the log-stream endpoint can resume tailing from that byte offset instead of
  // replaying the whole log.
  std::string last_event_id;
  // The Host header value (host[:port]), or empty. The dashboard derives the
  // published Pages site's link from it, swapping in the Pages port.
  std::string host;
  // The If-None-Match header value, or empty. Used by ck-pagesd to answer
  // conditional GET/HEAD requests with 304 Not Modified.
  std::string if_none_match;
  // Optional raw query string (without the leading '?') preserved for routes
  // that redirect GET search forms to canonical path-only routes.
  std::string query_string;
  // Optional HTTP Range header (e.g. "bytes=0-1023") for 206 Partial Content.
  std::string range;
  // The validator the client's part belongs to; see httpRangeApplies.
  std::string if_range;
  // Optional Connection header value for HTTP/1.1 keep-alive handling.
  std::string connection;
  bool http10 = false;
  // A reverse proxy announced itself (Forwarded, Via, X-Forwarded-*, X-Real-IP).
  // Its requests arrive on loopback, but the reader is somewhere else.
  bool proxied = false;
  // The bytes of the form that follow the header block of a POST.
  std::size_t content_length = 0;
};

inline constexpr std::size_t kMaximumFormBytes = 4096;

struct HttpByteRange {
  std::uint64_t start = 0;
  std::uint64_t end = 0;  // inclusive
  bool satisfiable = false;
};

// Parses a single RFC 9110 §14.1.2 byte range ("bytes=start-end", "bytes=start-",
// or "bytes=-suffix") against `total_size`. Returns std::nullopt when the header
// is absent, not a bytes unit, syntactically malformed, or a multi-range list
// (allowing callers to fall back to a full 200 OK). Returns satisfiable=false
// for an unsatisfiable single byte range (-> 416 Range Not Satisfiable).
std::optional<HttpByteRange> parseHttpByteRange(std::string_view range_header, std::uint64_t total_size);

// Whether the Range header counts, by RFC 9110 section 13.1.5. With If-Range it
// does only while the file is still the one the client has a part of: the
// entity tag has to be equal and strong. These servers send no Last-Modified, so a date
// can never confirm that, and the client gets the whole file.
bool httpRangeApplies(const HttpRequest& request, std::string_view etag);

// True when the client requested (or defaulted to, under HTTP/1.1) connection reuse.
bool httpKeepAliveRequested(const HttpRequest& request);

// Parses the complete header block for the deliberately small, one-request
// HTTP/1.1 or HTTP/1.0 surface. Only GET, HEAD, and POST are valid. A POST to
// the dashboard (kStrict) may carry a small form of a declared length; no other
// request has a body. Callers pass at least one complete header block ending
// with CRLFCRLF and read the form themselves.
std::optional<HttpRequest> parseReadOnlyHttpRequest(
    std::string_view request, HttpTargetMode target_mode = HttpTargetMode::kStrict);

// RFC 9110 §8.8.3.2 weak comparison for If-None-Match (supports "*", comma-
// separated entity-tag lists, quoted strings, and W/ weak tags).
bool httpEtagMatches(std::string_view if_none_match, std::string_view etag);

}  // namespace ckgit
