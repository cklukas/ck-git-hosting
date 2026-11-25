// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/http_request.hpp"

#include "ckgit/http_router.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>

namespace ckgit {
namespace {

constexpr std::size_t kMaximumRequestBytes = 16 * 1024;
constexpr std::size_t kMaximumRequestLineBytes = kMaximumRouteBytes + 32;
constexpr std::size_t kMaximumHeaderCount = 32;

bool isTokenCharacter(unsigned char character) {
  return (character >= '0' && character <= '9') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= 'a' && character <= 'z') ||
         character == '!' || character == '#' || character == '$' || character == '%' ||
         character == '&' || character == '\'' || character == '*' || character == '+' ||
         character == '-' || character == '.' || character == '^' || character == '_' ||
         character == '`' || character == '|' || character == '~';
}

bool equalsIgnoreCase(std::string_view left, std::string_view right) {
  return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(),
      [](unsigned char lhs, unsigned char rhs) {
        const auto lower = [](unsigned char character) {
          return character >= 'A' && character <= 'Z'
                     ? static_cast<unsigned char>(character - 'A' + 'a')
                     : character;
        };
        return lower(lhs) == lower(rhs);
      });
}

bool isSafeHeaderValue(std::string_view value) {
  return std::all_of(value.begin(), value.end(), [](unsigned char character) {
    return character == '\t' || (character >= 0x20 && character != 0x7f);
  });
}

std::string_view trimOptionalWhitespace(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
  return value;
}

bool isSafeTarget(std::string_view target, HttpTargetMode mode) {
  if (target.empty() || target.size() > kMaximumRouteBytes || target.front() != '/') {
    return false;
  }
  if (mode == HttpTargetMode::kStaticSite) {
    for (std::size_t index = 0; index < target.size(); ++index) {
      const unsigned char character = target[index];
      if (character < 0x21 || character > 0x7e || character == '\\' ||
          character == '#' || character == '?') {
        return false;
      }
      if (character == '%') {
        if (index + 2 >= target.size()) return false;
        const auto hex = [](unsigned char c) {
          return (c >= '0' && c <= '9') ? (c - '0')
               : (c >= 'A' && c <= 'F') ? (c - 'A' + 10)
               : (c >= 'a' && c <= 'f') ? (c - 'a' + 10) : -1;
        };
        const int high = hex(target[index + 1]);
        const int low = hex(target[index + 2]);
        if (high < 0 || low < 0) return false;
        const unsigned char decoded = static_cast<unsigned char>((high << 4) | low);
        if (decoded < 0x20 || decoded == 0x7f || decoded == '\\') return false;
        index += 2;
      }
    }
    return true;
  }
  return std::all_of(target.begin(), target.end(), [](unsigned char character) {
           return character >= 0x21 && character <= 0x7e && character != '\\' &&
                  character != '#' && character != '?';
         }) && (target.find('%') == std::string_view::npos ||
                 parseHttpRoute(target).kind != RouteKind::kNotFound ||
                 decodePathSegment(target).has_value());
}

}  // namespace

std::optional<HttpRequest> parseReadOnlyHttpRequest(std::string_view request, HttpTargetMode target_mode) {
  if (request.size() < 4) {
    return std::nullopt;
  }
  const std::size_t header_end = request.find("\r\n\r\n");
  if (header_end == std::string_view::npos || header_end + 4 > kMaximumRequestBytes) {
    return std::nullopt;
  }
  request = request.substr(0, header_end + 4);
  for (std::size_t index = 0; index < request.size(); ++index) {
    const unsigned char character = request[index];
    if (character == '\r') {
      if (index + 1 >= request.size() || request[index + 1] != '\n') {
        return std::nullopt;
      }
    } else if (character == '\n' && (index == 0 || request[index - 1] != '\r')) {
      return std::nullopt;
    } else if (character < 0x20 && character != '\r' && character != '\n' && character != '\t') {
      return std::nullopt;
    } else if (character == 0x7f) {
      return std::nullopt;
    }
  }

  const std::size_t request_line_end = request.find("\r\n");
  if (request_line_end == std::string_view::npos || request_line_end > kMaximumRequestLineBytes) {
    return std::nullopt;
  }
  const std::string_view request_line = request.substr(0, request_line_end);
  const std::size_t first_space = request_line.find(' ');
  const std::size_t second_space = first_space == std::string_view::npos ? std::string_view::npos :
                                   request_line.find(' ', first_space + 1);
  if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
      request_line.find(' ', second_space + 1) != std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view version = request_line.substr(second_space + 1);
  const bool http10 = version == "HTTP/1.0";
  if (!http10 && version != "HTTP/1.1") {
    return std::nullopt;
  }
  const std::string_view method_text = request_line.substr(0, first_space);
  std::string_view target = request_line.substr(first_space + 1, second_space - first_space - 1);
  // A read-only server routes and serves by path alone; separate any ?query or
  // #fragment. Static sites request assets with a cache-busting query
  // (theme.css?digest=..., pygments.css?v=...), and the dashboard search form
  // submits ?ref=...&q=... to redirect to a canonical path-only route.
  std::string query_string;
  const std::size_t fragment = target.find('#');
  if (fragment != std::string_view::npos) target = target.substr(0, fragment);
  const std::size_t query = target.find('?');
  if (query != std::string_view::npos) {
    const std::string_view raw_query = target.substr(query + 1);
    if (raw_query.size() > kMaximumRouteBytes ||
        std::any_of(raw_query.begin(), raw_query.end(), [](unsigned char character) {
          return character < 0x21 || character > 0x7e;
        })) {
      return std::nullopt;
    }
    query_string = std::string(raw_query);
    target = target.substr(0, query);
  }
  if (!isSafeTarget(target, target_mode)) {
    return std::nullopt;
  }
  const std::optional<HttpMethod> method = method_text == "GET" ? std::optional<HttpMethod>(HttpMethod::kGet)
                                       : method_text == "HEAD" ? std::optional<HttpMethod>(HttpMethod::kHead)
                                       : method_text == "POST" ? std::optional<HttpMethod>(HttpMethod::kPost)
                                                               : std::nullopt;
  if (!method.has_value()) {
    return std::nullopt;
  }

  bool host_seen = false;
  bool content_length_seen = false;
  bool origin_seen = false;
  std::string origin;
  std::string last_event_id;
  std::string host;
  std::string if_none_match;
  std::string range;
  std::string connection;
  std::size_t header_count = 0;
  for (std::size_t position = request_line_end + 2; position < request.size() - 2;) {
    const std::size_t line_end = request.find("\r\n", position);
    if (line_end == std::string_view::npos || line_end == position) {
      return std::nullopt;
    }
    if (++header_count > kMaximumHeaderCount) {
      return std::nullopt;
    }
    const std::string_view line = request.substr(position, line_end - position);
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0 ||
        !std::all_of(line.begin(), line.begin() + static_cast<std::ptrdiff_t>(colon), isTokenCharacter)) {
      return std::nullopt;
    }
    const std::string_view name = line.substr(0, colon);
    const std::string_view value = trimOptionalWhitespace(line.substr(colon + 1));
    if (!isSafeHeaderValue(value)) {
      return std::nullopt;
    }
    if (equalsIgnoreCase(name, "host")) {
      if (host_seen || value.empty()) {
        return std::nullopt;
      }
      host_seen = true;
      host = std::string(value);
    } else if (equalsIgnoreCase(name, "transfer-encoding")) {
      return std::nullopt;
    } else if (equalsIgnoreCase(name, "content-length")) {
      if (content_length_seen || value.empty()) {
        return std::nullopt;
      }
      std::size_t length = 0;
      const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), length);
      if (error != std::errc{} || end != value.data() + value.size() || length != 0) {
        return std::nullopt;
      }
      content_length_seen = true;
    } else if (equalsIgnoreCase(name, "origin")) {
      if (origin_seen) {
        return std::nullopt;
      }
      origin_seen = true;
      origin = std::string(value);
    } else if (equalsIgnoreCase(name, "last-event-id")) {
      last_event_id = std::string(value);
    } else if (equalsIgnoreCase(name, "if-none-match")) {
      if (!value.empty()) {
        if (!if_none_match.empty()) if_none_match += ", ";
        if_none_match.append(value);
      }
    } else if (equalsIgnoreCase(name, "range")) {
      if (range.empty() && !value.empty()) {
        range = std::string(value);
      }
    } else if (equalsIgnoreCase(name, "connection")) {
      if (!value.empty()) {
        if (!connection.empty()) connection += ", ";
        connection.append(value);
      }
    }
    position = line_end + 2;
  }
  if (!http10 && !host_seen) {
    return std::nullopt;
  }
  return HttpRequest{*method, std::string(target), origin, last_event_id, host, if_none_match,
                     std::move(query_string), std::move(range), std::move(connection), http10};
}

std::optional<HttpByteRange> parseHttpByteRange(std::string_view range_header, std::uint64_t total_size) {
  range_header = trimOptionalWhitespace(range_header);
  if (range_header.size() < 7) return std::nullopt;
  if (!equalsIgnoreCase(range_header.substr(0, 6), "bytes=")) return std::nullopt;
  const std::string_view spec = trimOptionalWhitespace(range_header.substr(6));
  if (spec.empty() || spec.find(',') != std::string_view::npos) return std::nullopt;
  const std::size_t dash = spec.find('-');
  if (dash == std::string_view::npos || spec.find('-', dash + 1) != std::string_view::npos) return std::nullopt;
  const std::string_view left = spec.substr(0, dash);
  const std::string_view right = spec.substr(dash + 1);
  if (left.empty() && right.empty()) return std::nullopt;
  const auto parseUint = [](std::string_view s, std::uint64_t& out) -> bool {
    if (s.empty() || s.size() > 20) return false;
    for (const unsigned char c : s) if (c < '0' || c > '9') return false;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc{} && end == s.data() + s.size();
  };
  if (total_size == 0) {
    return HttpByteRange{0, 0, false};
  }
  if (left.empty()) {
    std::uint64_t suffix = 0;
    if (!parseUint(right, suffix)) return std::nullopt;
    if (suffix == 0) return HttpByteRange{0, 0, false};
    const std::uint64_t len = std::min(suffix, total_size);
    return HttpByteRange{total_size - len, total_size - 1, true};
  }
  std::uint64_t start = 0;
  if (!parseUint(left, start)) return std::nullopt;
  if (start >= total_size) return HttpByteRange{0, 0, false};
  std::uint64_t end = total_size - 1;
  if (!right.empty()) {
    if (!parseUint(right, end)) return std::nullopt;
    if (end < start) return HttpByteRange{0, 0, false};
    if (end >= total_size) end = total_size - 1;
  }
  return HttpByteRange{start, end, true};
}

bool httpKeepAliveRequested(const HttpRequest& request) {
  bool saw_close = false;
  bool saw_keep_alive = false;
  std::string_view header = request.connection;
  std::size_t pos = 0;
  while (pos < header.size()) {
    const std::size_t comma = header.find(',', pos);
    const std::string_view token = trimOptionalWhitespace(
        header.substr(pos, comma == std::string_view::npos ? header.size() - pos : comma - pos));
    if (equalsIgnoreCase(token, "close")) saw_close = true;
    else if (equalsIgnoreCase(token, "keep-alive")) saw_keep_alive = true;
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  if (saw_close) return false;
  return request.http10 ? saw_keep_alive : true;
}

bool httpEtagMatches(std::string_view if_none_match, std::string_view etag) {
  if (if_none_match.empty() || etag.empty()) return false;
  const auto stripWeak = [](std::string_view tag) {
    if (tag.size() >= 2 && tag[0] == 'W' && tag[1] == '/') tag.remove_prefix(2);
    return tag;
  };
  const std::string_view target = stripWeak(trimOptionalWhitespace(etag));
  if (target.size() < 2 || target.front() != '"' || target.back() != '"') return false;
  std::size_t pos = 0;
  while (pos < if_none_match.size()) {
    while (pos < if_none_match.size() &&
           (if_none_match[pos] == ' ' || if_none_match[pos] == '\t' || if_none_match[pos] == ',')) {
      ++pos;
    }
    if (pos >= if_none_match.size()) break;
    if (if_none_match[pos] == '*') {
      std::size_t end = pos + 1;
      while (end < if_none_match.size() && (if_none_match[end] == ' ' || if_none_match[end] == '\t')) ++end;
      if (end == if_none_match.size() || if_none_match[end] == ',') return true;
      pos = end;
      continue;
    }
    const std::size_t start = pos;
    if (pos + 1 < if_none_match.size() && if_none_match[pos] == 'W' && if_none_match[pos + 1] == '/') {
      pos += 2;
    }
    if (pos < if_none_match.size() && if_none_match[pos] == '"') {
      ++pos;
      while (pos < if_none_match.size() && if_none_match[pos] != '"') ++pos;
      if (pos >= if_none_match.size()) break;
      ++pos;
      if (stripWeak(if_none_match.substr(start, pos - start)) == target) return true;
    } else {
      const std::size_t comma = if_none_match.find(',', pos);
      if (comma == std::string_view::npos) break;
      pos = comma + 1;
    }
  }
  return false;
}

namespace {

struct LoopbackAuthority {
  std::string host;
  unsigned short port = 80;
};

std::optional<LoopbackAuthority> parseLoopbackAuthority(std::string_view authority) {
  if (authority.empty()) return std::nullopt;
  std::string_view host_part;
  std::string_view port_part;
  if (authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos) return std::nullopt;
    host_part = authority.substr(0, close + 1);
    const std::string_view rest = authority.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != ':') return std::nullopt;
      port_part = rest.substr(1);
      if (port_part.empty()) return std::nullopt;
    }
  } else {
    const std::size_t colon = authority.find(':');
    if (colon == std::string_view::npos) {
      host_part = authority;
    } else {
      host_part = authority.substr(0, colon);
      port_part = authority.substr(colon + 1);
      if (port_part.empty()) return std::nullopt;
    }
  }
  std::string canonical_host;
  if (host_part == "127.0.0.1") {
    canonical_host = "127.0.0.1";
  } else if (host_part == "[::1]") {
    canonical_host = "[::1]";
  } else if (equalsIgnoreCase(host_part, "localhost")) {
    canonical_host = "localhost";
  } else {
    return std::nullopt;
  }
  unsigned short port = 80;
  if (!port_part.empty()) {
    if (port_part.size() > 5 ||
        !std::all_of(port_part.begin(), port_part.end(),
                     [](unsigned char c) { return c >= '0' && c <= '9'; })) {
      return std::nullopt;
    }
    unsigned int parsed_port = 0;
    const auto [end, error] =
        std::from_chars(port_part.data(), port_part.data() + port_part.size(), parsed_port);
    if (error != std::errc{} || end != port_part.data() + port_part.size() ||
        parsed_port == 0 || parsed_port > 65535) {
      return std::nullopt;
    }
    port = static_cast<unsigned short>(parsed_port);
  }
  return LoopbackAuthority{std::move(canonical_host), port};
}

}  // namespace

bool isSameLoopbackOrigin(std::string_view origin, std::string_view host) {
  constexpr std::string_view kScheme = "http://";
  if (origin.rfind(kScheme, 0) != 0) return false;
  const auto origin_authority = parseLoopbackAuthority(origin.substr(kScheme.size()));
  const auto host_authority = parseLoopbackAuthority(host);
  return origin_authority.has_value() && host_authority.has_value() &&
         origin_authority->host == host_authority->host &&
         origin_authority->port == host_authority->port;
}

}  // namespace ckgit
