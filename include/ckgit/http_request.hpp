// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace ckgit {

enum class HttpMethod { kGet, kHead, kPost };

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
};

// Parses the complete header block for the deliberately small, one-request
// HTTP/1.1 surface. Only a canonical, bodyless GET, HEAD, or POST request is
// valid (a POST must still declare Content-Length: 0 — the surface carries no
// request bodies); callers pass exactly one header block, including its final
// CRLFCRLF.
std::optional<HttpRequest> parseReadOnlyHttpRequest(std::string_view request);

// True when `origin` is a strict loopback HTTP origin (http://127.0.0.1[:port],
// http://localhost[:port], or http://[::1][:port] with no userinfo, path, or
// trailing junk) whose host and port match the request's Host header. Prevents
// cross-site and cross-port loopback CSRF (for example from ck-pagesd).
bool isSameLoopbackOrigin(std::string_view origin, std::string_view host);

}  // namespace ckgit
