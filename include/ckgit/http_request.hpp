// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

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
  // The Origin header value, or empty when absent. The dashboard is otherwise
  // read-only; the single mutating route (CI cancel) uses this to refuse a
  // cross-origin POST, since it carries no credentials to protect otherwise.
  std::string origin;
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
  // Optional Connection header value for HTTP/1.1 keep-alive handling.
  std::string connection;
  bool http10 = false;
};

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

// True when the client requested (or defaulted to, under HTTP/1.1) connection reuse.
bool httpKeepAliveRequested(const HttpRequest& request);

// Parses the complete header block for the deliberately small, one-request
// HTTP/1.1 or HTTP/1.0 surface. Only a bodyless GET, HEAD, or POST request is
// valid (a POST must still declare Content-Length: 0 — the surface carries no
// request bodies); callers pass at least one complete header block ending with
// CRLFCRLF.
std::optional<HttpRequest> parseReadOnlyHttpRequest(
    std::string_view request, HttpTargetMode target_mode = HttpTargetMode::kStrict);

// RFC 9110 §8.8.3.2 weak comparison for If-None-Match (supports "*", comma-
// separated entity-tag lists, quoted strings, and W/ weak tags).
bool httpEtagMatches(std::string_view if_none_match, std::string_view etag);

// True when `origin` is a strict loopback HTTP origin (http://127.0.0.1[:port],
// http://localhost[:port], or http://[::1][:port] with no userinfo, path, or
// trailing junk) whose host and port match the request's Host header. Prevents
// cross-site and cross-port loopback CSRF (for example from ck-pagesd).
bool isSameLoopbackOrigin(std::string_view origin, std::string_view host);

}  // namespace ckgit
