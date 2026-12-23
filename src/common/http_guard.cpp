// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/http_guard.hpp"

#include <algorithm>
#include <charconv>
#include <random>

namespace ckgit {
namespace {

bool isDigit(unsigned char byte) { return byte >= '0' && byte <= '9'; }

std::string lowerCase(std::string_view value) {
  std::string result(value);
  for (char& c : result) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return result;
}

// Dotted decimal in its plain form. The shorthand and octal spellings some
// resolvers accept are not addresses here, as browsers never send them.
bool isIpv4(std::string_view host) {
  int parts = 0;
  for (std::size_t start = 0;; ++parts) {
    const auto dot = host.find('.', start);
    const auto part = host.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
    if (part.empty() || part.size() > 3 || !std::all_of(part.begin(), part.end(), isDigit) ||
        (part.size() > 1 && part.front() == '0')) return false;
    int value = 0;
    std::from_chars(part.data(), part.data() + part.size(), value);
    if (value > 255) return false;
    if (dot == std::string_view::npos) return parts == 3;
    start = dot + 1;
  }
}

bool isIpv6(std::string_view host) {
  return host.size() >= 4 && host.size() <= 64 && host.front() == '[' && host.back() == ']' &&
         host.find(':') != std::string_view::npos &&
         std::all_of(host.begin() + 1, host.end() - 1, [](unsigned char byte) {
           return isDigit(byte) || (byte >= 'a' && byte <= 'f') || byte == ':' || byte == '.';
         });
}

bool isHostName(std::string_view host) {
  if (host.empty() || host.size() > 253) return false;
  std::size_t label = 0;
  for (const unsigned char byte : host) {
    if (byte == '.') {
      if (label == 0) return false;
      label = 0;
    } else if ((byte >= 'a' && byte <= 'z') || isDigit(byte) || byte == '-' || byte == '_') {
      if (++label > 63) return false;
    } else {
      return false;
    }
  }
  return label != 0;
}

bool isLoopbackHost(std::string_view host) {
  // "localhost" and everything below it never leave the machine (RFC 6761).
  return host == "localhost" || host.ends_with(".localhost") || host == "[::1]" ||
         (isIpv4(host) && host.starts_with("127."));
}

// Names nobody can register on the public Internet, so none of them can be
// pointed at this server by an outsider: addresses, names without a dot, and
// the top-level names reserved for private or local use.
bool isPrivateHost(std::string_view host) {
  if (host.front() == '[' || isIpv4(host) || host.find('.') == std::string_view::npos) return true;
  for (const std::string_view suffix : {".local", ".internal", ".home.arpa", ".test",
                                        ".lan", ".home", ".corp", ".localdomain", ".intranet"}) {
    if (host.ends_with(suffix)) return true;
  }
  return false;
}

std::string randomToken() {
  std::random_device device;
  static constexpr char hex[] = "0123456789abcdef";
  std::string token;
  for (int i = 0; i < 32; ++i) token += hex[device() & 0x0f];
  return token;
}

// Takes the same time wherever the first difference is.
bool sameToken(std::string_view given, std::string_view expected) {
  if (given.size() != expected.size()) return false;
  unsigned difference = 0;
  for (std::size_t i = 0; i < given.size(); ++i)
    difference |= static_cast<unsigned char>(given[i]) ^ static_cast<unsigned char>(expected[i]);
  return difference == 0;
}

// `origin` is exactly the address the request was sent to. The dashboard only
// speaks HTTP, so on loopback an https page is somebody else's; behind a proxy
// the browser's scheme cannot be seen from here, and both are possible.
bool isOwnOrigin(std::string_view origin, std::string_view host, HttpHostKind kind) {
  unsigned default_port = 0;
  if (origin.starts_with("http://")) {
    default_port = 80;
    origin.remove_prefix(7);
  } else if (origin.starts_with("https://") && kind != HttpHostKind::kLoopback) {
    default_port = 443;
    origin.remove_prefix(8);
  } else {
    return false;
  }
  const auto from = parseHttpAuthority(origin);
  const auto to = parseHttpAuthority(host);
  return from && to && from->host == to->host &&
         (from->port ? from->port : default_port) == (to->port ? to->port : default_port);
}

RequestAdmission refuse(RequestAdmission admission, int status, std::string message) {
  admission.status = status;
  admission.message = std::move(message);
  admission.action = false;
  return admission;
}

}  // namespace

std::optional<HttpAuthority> parseHttpAuthority(std::string_view value) {
  HttpAuthority authority;
  const auto bracket = value.starts_with('[') ? value.find(']') : 0;
  if (bracket == std::string_view::npos) return std::nullopt;
  const auto colon = value.find(':', bracket);
  if (colon != std::string_view::npos) {
    const auto digits = value.substr(colon + 1);
    if (digits.empty() || digits.size() > 5 || !std::all_of(digits.begin(), digits.end(), isDigit)) return std::nullopt;
    std::from_chars(digits.data(), digits.data() + digits.size(), authority.port);
    if (authority.port == 0 || authority.port > 65535) return std::nullopt;
    value = value.substr(0, colon);
  }
  authority.host = lowerCase(value);
  if (authority.host.size() > 1 && authority.host.back() == '.') authority.host.pop_back();
  if (!isIpv6(authority.host) && !isHostName(authority.host)) return std::nullopt;
  return authority;
}

std::optional<std::vector<std::string>> parseHttpHostList(std::string_view value) {
  constexpr std::size_t kMaximumHosts = 32;
  std::vector<std::string> hosts;
  for (std::size_t start = 0;;) {
    const auto comma = value.find(',', start);
    auto item = value.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
    while (item.starts_with(' ')) item.remove_prefix(1);
    while (item.ends_with(' ')) item.remove_suffix(1);
    const auto parsed = parseHttpAuthority(item);
    if (!parsed || parsed->port != 0 || hosts.size() == kMaximumHosts) return std::nullopt;
    if (std::find(hosts.begin(), hosts.end(), parsed->host) == hosts.end()) hosts.push_back(parsed->host);
    if (comma == std::string_view::npos) return hosts;
    start = comma + 1;
  }
}

std::string formatHttpHostList(const std::vector<std::string>& hosts) {
  std::string result;
  for (const auto& host : hosts) result += (result.empty() ? "" : ",") + host;
  return result;
}

HttpHostKind HttpHostPolicy::classify(const HttpRequest& request) const {
  // Only an HTTP/1.0 request can come without a Host. No browser sends one.
  if (request.host.empty()) return request.proxied ? HttpHostKind::kPublic : HttpHostKind::kLoopback;
  const auto authority = parseHttpAuthority(request.host);
  if (!authority) return HttpHostKind::kRefused;
  const auto& host = authority->host;
  if (isLoopbackHost(host)) return request.proxied ? HttpHostKind::kPublic : HttpHostKind::kLoopback;
  if ((private_names_ && isPrivateHost(host)) ||
      std::find(names_.begin(), names_.end(), host) != names_.end()) return HttpHostKind::kPublic;
  return HttpHostKind::kRefused;
}

std::string refusedHostMessage(const HttpRequest& request, std::string_view config_key) {
  const auto authority = parseHttpAuthority(request.host);
  if (!authority) return "The host name in this address is not valid.";
  return "This server does not answer to the name \"" + authority->host + "\". If it should, add the name to " +
         std::string(config_key) + " in the server's server.ini (" + std::string(config_key) + "=" + authority->host +
         ") and restart the service.";
}

RequestGuard::RequestGuard(HttpHostPolicy hosts, bool public_actions)
    : hosts_(std::move(hosts)), public_actions_(public_actions), token_(randomToken()) {}

RequestAdmission RequestGuard::admit(const HttpRequest& request, const Route& route,
                                     std::string_view form_body) const {
  RequestAdmission admission;
  admission.host = hosts_.classify(request);
  if (admission.host == HttpHostKind::kRefused) {
    return refuse(std::move(admission), 421, refusedHostMessage(request, "http_hosts"));
  }
  admission.actions_allowed = public_actions_ || admission.host == HttpHostKind::kLoopback;
  const bool post = request.method == HttpMethod::kPost;
  if (isActionRoute(route.kind) != post) {
    return refuse(std::move(admission), 405, post ? "This resource is read-only."
                                                  : "This action needs the button on its page (a POST request).");
  }
  if (!post) return admission;
  if (!admission.actions_allowed) {
    return refuse(std::move(admission), 403,
                  "Actions are available on the server's loopback address only, for example through \"ckgit web\".");
  }
  const bool same_origin = request.fetch_site == "same-origin";
  if ((!request.fetch_site.empty() && !same_origin) ||
      (request.origin == "null" ? !same_origin
                                : !request.origin.empty() && !isOwnOrigin(request.origin, request.host, admission.host))) {
    return refuse(std::move(admission), 403, "Cross-origin request refused.");
  }
  if (!sameToken(parseQueryParameter(form_body, "token").value_or(std::string()), token_)) {
    return refuse(std::move(admission), 403,
                  "The page this request came from is no longer valid. Go back, reload it, and try again.");
  }
  admission.action = true;
  return admission;
}

bool RefusedHosts::firstTime(const HttpRequest& request) {
  const auto authority = parseHttpAuthority(request.host);
  std::string name = authority ? authority->host : std::string();
  std::lock_guard lock(mutex_);
  if (seen_.size() == kMaximumNames || std::find(seen_.begin(), seen_.end(), name) != seen_.end()) return false;
  seen_.push_back(std::move(name));
  return true;
}

}  // namespace ckgit
