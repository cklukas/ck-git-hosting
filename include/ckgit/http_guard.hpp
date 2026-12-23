// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// Decides, before any page is built, whether a request may be answered at all
// and whether it may change something.
//
// Which names a server answers to matters even on loopback: a web page may let
// its own domain name point at 127.0.0.1 and would then read the dashboard as
// if it were its own site. The browser still sends that domain as Host.

#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/http_request.hpp"
#include "ckgit/http_router.hpp"

namespace ckgit {

// A Host header or the authority of an Origin: the name in lower case without
// a trailing dot, an IPv6 address in brackets, and the port, 0 when not given.
struct HttpAuthority {
  std::string host;
  unsigned port = 0;
};
std::optional<HttpAuthority> parseHttpAuthority(std::string_view value);

// A comma-separated list of host names and addresses as server.ini holds it,
// without scheme or port. std::nullopt when an entry is none of these.
std::optional<std::vector<std::string>> parseHttpHostList(std::string_view value);
std::string formatHttpHostList(const std::vector<std::string>& hosts);

enum class HttpHostKind {
  kRefused,   // not a name of this server
  kPublic,    // a configured name, or a request that came through a proxy
  kLoopback,  // localhost, 127.x.x.x or [::1], and no proxy announced itself
};

// The names one server answers to. Loopback names always belong to it, with
// any port: `ckgit web` tunnels from whatever local port is free, and a port
// protects nothing here, since a foreign page can use the same one.
class HttpHostPolicy {
 public:
  explicit HttpHostPolicy(std::vector<std::string> names = {}) : names_(std::move(names)) {}
  // Also accept what no outsider can own on the public Internet: IP addresses,
  // single-label names, and the suffixes reserved for private networks.
  void acceptPrivateNames() { private_names_ = true; }
  void accept(std::string name) { names_.push_back(std::move(name)); }
  HttpHostKind classify(const HttpRequest& request) const;

 private:
  std::vector<std::string> names_;
  bool private_names_ = false;
};

// Tells the reader of a refused address, and the operator, which server.ini
// key accepts it. Plain text; the name in it is a valid host name or address.
std::string refusedHostMessage(const HttpRequest& request, std::string_view config_key);

struct RequestAdmission {
  int status = 200;  // 200: go on; anything else is the answer, with `message`
  std::string message;
  HttpHostKind host = HttpHostKind::kRefused;
  // The checked request changes something. A handler for an action route never
  // sees any other request, whatever its method or origin.
  bool action = false;
  // Whether this reader may use actions: decides if pages offer them.
  bool actions_allowed = false;

  bool admitted() const { return status == 200; }
};

// The single gate in front of every dashboard route. A route that changes
// something is listed in isActionRoute() and is then reachable only by a POST
// that passes every check below; a route that is not listed there answers a
// POST with 405, so a forgotten entry fails closed.
//
//  - Host must be a name of this server.
//  - Actions work through loopback names only, unless configured otherwise.
//  - Sec-Fetch-Site, sent by current browsers, must be "same-origin".
//  - Origin, when present, must be this very address. "null" is what a browser
//    sends when it withholds the origin; it counts only together with
//    "Sec-Fetch-Site: same-origin".
//  - The form must carry this process's token, which only a reader of these
//    pages can know. It is required without exception, so the protection does
//    not depend on what a browser chooses to send.
class RequestGuard {
 public:
  explicit RequestGuard(HttpHostPolicy hosts, bool public_actions = false);
  RequestAdmission admit(const HttpRequest& request, const Route& route, std::string_view form_body) const;
  // Belongs into every form that posts to an action route, as "token".
  const std::string& formToken() const { return token_; }

 private:
  HttpHostPolicy hosts_;
  bool public_actions_;
  std::string token_;
};

// Remembers the refused names, so each is logged once and a stream of odd
// requests fills neither the log nor the memory.
class RefusedHosts {
 public:
  // False when the name was reported before or the limit is reached.
  bool firstTime(const HttpRequest& request);

 private:
  static constexpr std::size_t kMaximumNames = 32;
  std::mutex mutex_;
  std::vector<std::string> seen_;
};

}  // namespace ckgit
