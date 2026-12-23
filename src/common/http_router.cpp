// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/http_router.hpp"

#include <algorithm>
#include <charconv>

#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

bool unreserved(unsigned char byte) {
  return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
         (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' ||
         byte == '.' || byte == '~' || byte == '/';
}

int hexDigit(unsigned char byte) {
  if (byte >= '0' && byte <= '9') return byte - '0';
  if (byte >= 'A' && byte <= 'F') return byte - 'A' + 10;
  return -1;
}

int hexDigitAnyCase(unsigned char byte) {
  if (byte >= '0' && byte <= '9') return byte - '0';
  if (byte >= 'A' && byte <= 'F') return byte - 'A' + 10;
  if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
  return -1;
}

bool unreservedNoSlash(unsigned char byte) {
  return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
         (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' ||
         byte == '.' || byte == '~';
}

bool hasC1Control(std::string_view decoded) {
  for (std::size_t position = 1; position < decoded.size(); ++position) {
    if (static_cast<unsigned char>(decoded[position - 1]) == 0xc2 &&
        static_cast<unsigned char>(decoded[position]) >= 0x80 &&
        static_cast<unsigned char>(decoded[position]) <= 0x9f) return true;
  }
  return false;
}

std::optional<std::string> decodeCompareRef(std::string_view value) {
  if (value.empty() || value.size() > kMaximumRouteBytes) return std::nullopt;
  std::string decoded;
  decoded.reserve(value.size());
  for (std::size_t position = 0; position < value.size(); ++position) {
    unsigned char byte = value[position];
    if (byte == '%') {
      if (position + 2 >= value.size()) return std::nullopt;
      const int high = hexDigit(value[position + 1]);
      const int low = hexDigit(value[position + 2]);
      if (high < 0 || low < 0) return std::nullopt;
      byte = static_cast<unsigned char>((high << 4) | low);
      if (unreservedNoSlash(byte)) return std::nullopt;
      position += 2;
    } else if (!unreserved(byte)) {
      return std::nullopt;
    }
    if (byte < 0x20 || byte == 0x7f || byte == '\\') return std::nullopt;
    decoded += static_cast<char>(byte);
  }
  if (!isValidUtf8(decoded) || hasC1Control(decoded)) return std::nullopt;
  return decoded;
}

bool validComponents(std::string_view value, bool allow_empty) {
  if (value.empty()) return allow_empty;
  std::size_t depth = 0;
  for (std::size_t start = 0; start <= value.size();) {
    const auto slash = value.find('/', start);
    const auto component = value.substr(start, slash == std::string_view::npos ?
        value.size() - start : slash - start);
    if (component.empty() || component == "." || component == ".." ||
        component.size() > kMaximumRouteComponentBytes || ++depth > kMaximumRoutePathDepth) {
      return false;
    }
    if (slash == std::string_view::npos) return true;
    start = slash + 1;
  }
  return false;
}

bool validRef(std::string_view value) {
  if (isObjectId(value)) return true;
  if (value.starts_with("heads/")) value.remove_prefix(6);
  else if (value.starts_with("tags/")) value.remove_prefix(5);
  if (!isValidBranchName(value) || value == "@" || !validComponents(value, false)) return false;
  for (std::size_t position = 0; position < value.size(); ++position) {
    if (value[position] == '.' && (position == 0 || value[position - 1] == '/')) return false;
  }
  return true;
}

bool validRunId(std::string_view run) {
  return !run.empty() && run.size() <= 64 && std::all_of(run.begin(), run.end(), [](unsigned char byte) {
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-';
  });
}

bool parseDecimal(std::string_view text, std::size_t width, int minimum, int maximum, int& value) {
  if (text.size() != width || !std::all_of(text.begin(), text.end(), [](unsigned char byte) {
        return byte >= '0' && byte <= '9';
      })) return false;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  return error == std::errc{} && end == text.data() + text.size() &&
         value >= minimum && value <= maximum;
}

bool validDate(int year, int month, int day) {
  static constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
  return day >= 1 && day <= days[month - 1] + (month == 2 && leap ? 1 : 0);
}

}  // namespace

bool isActionRoute(RouteKind kind) {
  switch (kind) {  // no default: the compiler reports a kind that is missing
    case RouteKind::kCiCancel: case RouteKind::kCiStart: case RouteKind::kCiRerun:
      return true;
    case RouteKind::kNotFound: case RouteKind::kTable: case RouteKind::kOverview: case RouteKind::kCommits:
    case RouteKind::kCommit: case RouteKind::kTree: case RouteKind::kBlob: case RouteKind::kSource:
    case RouteKind::kRaw: case RouteKind::kHistory: case RouteKind::kBlame: case RouteKind::kCompare:
    case RouteKind::kSearch: case RouteKind::kArchive: case RouteKind::kCalendar: case RouteKind::kDay:
    case RouteKind::kCiNew: case RouteKind::kCiRequest:
    case RouteKind::kGraph: case RouteKind::kCiRuns: case RouteKind::kCiRun: case RouteKind::kCiLog:
    case RouteKind::kCiLogStream: case RouteKind::kCiArtifact: case RouteKind::kReleases:
    case RouteKind::kReleaseAsset: case RouteKind::kCiRunners: case RouteKind::kSearchAll:
    case RouteKind::kHealth:
      return false;
  }
  return false;
}

bool isObjectId(std::string_view value) {
  return (value.size() == 40 || value.size() == 64) &&
         std::all_of(value.begin(), value.end(), [](unsigned char byte) {
           return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
         });
}

bool isShortObjectId(std::string_view value) {
  return value.size() >= 7 && value.size() < 64 && !isObjectId(value) &&
         std::all_of(value.begin(), value.end(), [](unsigned char byte) {
           return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
         });
}

bool isLocalAddress(std::string_view address) {
  const auto query = address.find('?');
  return address.size() <= kMaximumRouteBytes &&
         parseHttpRoute(address.substr(0, query)).kind != RouteKind::kNotFound &&
         std::all_of(address.begin(), address.end(), [](unsigned char byte) {
           return byte > 0x20 && byte < 0x7f && byte != '#' && byte != '\\';
         });
}

std::string encodePathSegment(std::string_view value) {
  static constexpr char hex[] = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(value.size());
  for (const unsigned char byte : value) {
    if (unreserved(byte)) encoded += static_cast<char>(byte);
    else {
      encoded += '%';
      encoded += hex[byte >> 4];
      encoded += hex[byte & 15];
    }
  }
  return encoded;
}

std::optional<std::string> decodeRepositoryPath(std::string_view value) {
  if (value.size() > kMaximumRouteBytes) return std::nullopt;
  std::string decoded;
  decoded.reserve(value.size());
  for (std::size_t position = 0; position < value.size(); ++position) {
    unsigned char byte = value[position];
    if (byte == '%') {
      if (position + 2 >= value.size()) return std::nullopt;
      const int high = hexDigit(value[position + 1]);
      const int low = hexDigit(value[position + 2]);
      if (high < 0 || low < 0) return std::nullopt;
      byte = static_cast<unsigned char>((high << 4) | low);
      if (byte == 0 || unreserved(byte)) return std::nullopt;
      position += 2;
    } else if (!unreserved(byte)) return std::nullopt;
    decoded += static_cast<char>(byte);
  }
  return decoded;
}

std::optional<std::string> decodePathSegment(std::string_view value) {
  auto decoded = decodeRepositoryPath(value);
  if (!decoded || hasControlCharacter(*decoded) || decoded->find('\\') != std::string::npos ||
      !isValidUtf8(*decoded) || hasC1Control(*decoded)) return std::nullopt;
  return decoded;
}

std::string encodeRouteToken(std::string_view value) {
  static constexpr char hex[] = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(value.size());
  for (const unsigned char byte : value) {
    if (unreservedNoSlash(byte)) {
      encoded += static_cast<char>(byte);
    } else {
      encoded += '%';
      encoded += hex[byte >> 4];
      encoded += hex[byte & 15];
    }
  }
  return encoded;
}

std::optional<std::string> decodeRouteToken(std::string_view value) {
  if (value.empty() || value.size() > kMaximumRouteBytes) return std::nullopt;
  std::string decoded;
  decoded.reserve(value.size());
  for (std::size_t position = 0; position < value.size(); ++position) {
    unsigned char byte = value[position];
    if (byte == '%') {
      if (position + 2 >= value.size()) return std::nullopt;
      const int high = hexDigitAnyCase(value[position + 1]);
      const int low = hexDigitAnyCase(value[position + 2]);
      if (high < 0 || low < 0) return std::nullopt;
      byte = static_cast<unsigned char>((high << 4) | low);
      position += 2;
    } else if (byte < 0x21 || byte > 0x7e) {
      return std::nullopt;
    }
    if (byte < 0x20 || byte == 0x7f) return std::nullopt;
    decoded += static_cast<char>(byte);
  }
  if (!isValidUtf8(decoded) || hasC1Control(decoded)) return std::nullopt;
  return decoded;
}

std::optional<std::string> parseQueryParameter(std::string_view query_string, std::string_view key) {
  if (key.empty() || query_string.size() > kMaximumRouteBytes) return std::nullopt;
  std::size_t pos = 0;
  while (pos <= query_string.size()) {
    const std::size_t amp = query_string.find('&', pos);
    const std::string_view part = query_string.substr(
        pos, amp == std::string_view::npos ? query_string.size() - pos : amp - pos);
    const std::size_t eq = part.find('=');
    const std::string_view name = eq == std::string_view::npos ? part : part.substr(0, eq);
    if (name == key) {
      const std::string_view raw = eq == std::string_view::npos ? std::string_view{} : part.substr(eq + 1);
      std::string decoded;
      decoded.reserve(raw.size());
      for (std::size_t i = 0; i < raw.size(); ++i) {
        unsigned char byte = raw[i];
        if (byte == '+') {
          byte = ' ';
        } else if (byte == '%') {
          if (i + 2 >= raw.size()) return std::nullopt;
          const int hi = hexDigitAnyCase(raw[i + 1]);
          const int lo = hexDigitAnyCase(raw[i + 2]);
          if (hi < 0 || lo < 0) return std::nullopt;
          byte = static_cast<unsigned char>((hi << 4) | lo);
          i += 2;
        }
        if (byte < 0x20 || byte == 0x7f) return std::nullopt;
        decoded += static_cast<char>(byte);
      }
      if (!isValidUtf8(decoded) || hasC1Control(decoded)) return std::nullopt;
      return decoded;
    }
    if (amp == std::string_view::npos) break;
    pos = amp + 1;
  }
  return std::nullopt;
}

Route parseHttpRoute(std::string_view target) {
  Route route;
  if (target.empty() || target.size() > kMaximumRouteBytes ||
      std::any_of(target.begin(), target.end(), [](unsigned char byte) {
        return byte < 0x21 || byte > 0x7e || byte == '?' || byte == '#' || byte == '\\';
      })) return {};
  if (target == "/" || target == "/by-name") {
    route.kind = RouteKind::kTable;
    route.sort_by_name = target == "/by-name";
    return route;
  }
  if (target == "/search" || target == "/healthz") {
    route.kind = target == "/search" ? RouteKind::kSearchAll : RouteKind::kHealth;
    return route;
  }
  if (target == "/ci/runners") {
    route.kind = RouteKind::kCiRunners;
    return route;
  }
  if (constexpr std::string_view requests = "/ci/requests/"; target.starts_with(requests)) {
    // Not below the project: the answer may be that the project is gone.
    if (!validRunId(target.substr(requests.size()))) return {};
    route.kind = RouteKind::kCiRequest;
    route.run_id = target.substr(requests.size());
    return route;
  }
  if (!target.starts_with("/project/")) return {};
  target.remove_prefix(9);
  const auto project_end = target.find('/');
  const auto project = target.substr(0, project_end);
  if (!isValidProjectName(project)) return {};
  route.project = project;
  if (project_end == std::string_view::npos) {
    route.kind = RouteKind::kOverview;
    return route;
  }
  target.remove_prefix(project_end + 1);
  if (target == "ci") {
    route.kind = RouteKind::kCiRuns;
    return route;
  }
  if (target == "releases") {
    route.kind = RouteKind::kReleases;
    return route;
  }
  if (target == "search") {
    route.kind = RouteKind::kSearch;
    return route;
  }
  const auto operation_end = target.find('/');
  if (operation_end == std::string_view::npos) return {};
  const auto operation = target.substr(0, operation_end);
  target.remove_prefix(operation_end + 1);
  if (operation == "commit") {
    if (!isObjectId(target) && !isShortObjectId(target)) return {};
    route.kind = RouteKind::kCommit;
    route.ref = target;
    return route;
  }
  if (operation == "ci") {
    // /project/<id>/ci/new                          — choose what to start a run for
    // /project/<id>/ci/start                        — POST: start it
    // /project/<id>/ci/<run-id>                     — the live run status page
    // /project/<id>/ci/<run-id>/rerun               — POST: repeat the run or some of its jobs
    // /project/<id>/ci/<run-id>/cancel              — POST: request cancellation
    // /project/<id>/ci/<run-id>/<step>.log          — a single step's captured log
    // /project/<id>/ci/<run-id>/<step>.stream       — that step's log as a live SSE tail
    // /project/<id>/ci/<run-id>/artifacts/<name>    — an artifact bundle download
    if (target == "new" || target == "start") {
      route.kind = target == "new" ? RouteKind::kCiNew : RouteKind::kCiStart;
      return route;
    }
    const auto slash = target.find('/');
    const auto run = slash == std::string_view::npos ? target : target.substr(0, slash);
    const auto tail = slash == std::string_view::npos ? std::string_view{} : target.substr(slash + 1);
    if (!validRunId(run)) return {};
    route.run_id = std::string(run);
    if (tail.empty()) {
      route.kind = RouteKind::kCiRun;
      return route;
    }
    if (tail == "cancel" || tail == "rerun") {
      route.kind = tail == "cancel" ? RouteKind::kCiCancel : RouteKind::kCiRerun;
      return route;
    }
    if (tail.starts_with("artifacts/")) {
      const auto name = tail.substr(10);
      if (name.empty() || name.size() > 64 ||
          !std::all_of(name.begin(), name.end(), [](unsigned char byte) {
            return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                   (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
          })) return {};
      route.kind = RouteKind::kCiArtifact;
      route.path = std::string(name);
      return route;
    }
    if (tail.ends_with(".stream")) {
      const auto number = tail.substr(0, tail.size() - 7);
      if (number.empty() || number.size() > 6 || !parseDecimal(number, number.size(), 0, 100000, route.step)) {
        return {};
      }
      route.kind = RouteKind::kCiLogStream;
      return route;
    }
    if (!tail.ends_with(".log")) return {};
    const auto number = tail.substr(0, tail.size() - 4);
    if (number.empty() || number.size() > 6 || !parseDecimal(number, number.size(), 0, 100000, route.step)) {
      return {};
    }
    route.kind = RouteKind::kCiLog;
    return route;
  }
  if (operation == "releases") {
    // /project/<id>/releases/<tag>/<name> — a durable release asset download.
    const auto slash = target.find('/');
    if (slash == std::string_view::npos) return {};
    const auto tag = target.substr(0, slash);
    const auto name = target.substr(slash + 1);
    const auto safe = [](std::string_view value) {
      return std::all_of(value.begin(), value.end(), [](unsigned char byte) {
        return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
               (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
      });
    };
    if (tag.empty() || tag.size() > 128 || tag == "." || tag == ".." || !safe(tag) ||
        name.empty() || name.size() > 64 || !safe(name)) {
      return {};
    }
    route.kind = RouteKind::kReleaseAsset;
    route.run_id = std::string(tag);
    route.path = std::string(name);
    return route;
  }
  if (operation == "tree" || operation == "blob" || operation == "source" || operation == "raw" ||
      operation == "blame") {
    const auto colon = target.find(':');
    if (colon == std::string_view::npos || target.find(':', colon + 1) != std::string_view::npos) return {};
    const auto ref = decodePathSegment(target.substr(0, colon));
    const auto path = decodeRepositoryPath(target.substr(colon + 1));
    if (!ref || !validRef(*ref) || !path || !validComponents(*path, operation == "tree")) return {};
    if (operation == "raw" && !isObjectId(*ref)) return {};
    route.kind = operation == "tree" ? RouteKind::kTree :
                 operation == "blob" ? RouteKind::kBlob :
                 operation == "source" ? RouteKind::kSource :
                 operation == "blame" ? RouteKind::kBlame : RouteKind::kRaw;
    route.ref = *ref;
    route.path = *path;
    return route;
  }
  if (operation == "history") {
    // /project/<id>/history/<ref>:<path>[/(before|after)/<oid>]
    const auto colon = target.find(':');
    if (colon == std::string_view::npos || target.find(':', colon + 1) != std::string_view::npos) return {};
    const auto ref = decodePathSegment(target.substr(0, colon));
    if (!ref || !validRef(*ref)) return {};
    std::string_view tail = target.substr(colon + 1);
    const auto before_pos = tail.rfind("/before/");
    const auto after_pos = tail.rfind("/after/");
    if (before_pos != std::string_view::npos && (after_pos == std::string_view::npos || before_pos > after_pos)) {
      const auto cand = tail.substr(before_pos + 8);
      if (isObjectId(cand)) {
        route.cursor = std::string(cand);
        route.cursor_after = false;
        tail = tail.substr(0, before_pos);
      } else if (before_pos == 0) {
        return {};
      }
    } else if (after_pos != std::string_view::npos) {
      const auto cand = tail.substr(after_pos + 7);
      if (isObjectId(cand)) {
        route.cursor = std::string(cand);
        route.cursor_after = true;
        tail = tail.substr(0, after_pos);
      } else if (after_pos == 0) {
        return {};
      }
    }
    const auto path = decodeRepositoryPath(tail);
    if (!path || !validComponents(*path, true)) return {};
    route.kind = RouteKind::kHistory;
    route.ref = *ref;
    route.path = *path;
    return route;
  }
  if (operation == "compare") {
    // /project/<id>/compare/<base>...<head>
    const auto dots = target.find("...");
    if (dots == std::string_view::npos || dots == 0 || dots + 3 >= target.size()) return {};
    if (target.find("...", dots + 3) != std::string_view::npos) return {};
    const auto base = decodeCompareRef(target.substr(0, dots));
    const auto head = decodeCompareRef(target.substr(dots + 3));
    if (!base || !validRef(*base) || !head || !validRef(*head)) return {};
    route.kind = RouteKind::kCompare;
    route.ref = *base;
    route.cursor = *head;
    return route;
  }
  if (operation == "search") {
    // /project/<id>/search/<ref>:<encoded-query>
    const auto colon = target.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= target.size()) return {};
    const auto ref = decodePathSegment(target.substr(0, colon));
    const auto query = decodeRouteToken(target.substr(colon + 1));
    if (!ref || !validRef(*ref) || !query || query->empty() || query->size() > 256) return {};
    route.kind = RouteKind::kSearch;
    route.ref = *ref;
    route.query = *query;
    return route;
  }
  if (operation == "archive") {
    // /project/<id>/archive/<ref>.tar.gz or /project/<id>/archive/<ref>.tar
    std::string_view format;
    std::string_view ref_part;
    if (target.ends_with(".tar.gz") && target.size() > 7) {
      format = "tar.gz";
      ref_part = target.substr(0, target.size() - 7);
    } else if (target.ends_with(".tar") && target.size() > 4) {
      format = "tar";
      ref_part = target.substr(0, target.size() - 4);
    } else {
      return {};
    }
    const auto ref = decodePathSegment(ref_part);
    if (!ref || !validRef(*ref)) return {};
    route.kind = RouteKind::kArchive;
    route.ref = *ref;
    route.path = std::string(format);
    return route;
  }
  // Git refs may themselves end in /YYYY/MM or /before/<object> or /after/<object>.
  // An explicit colon separates those ref names from an optional calendar/paging suffix.
  // Existing unambiguous routes retain their original spelling below.
  const auto ref_boundary = target.find(':');
  if (ref_boundary != std::string_view::npos &&
      (operation == "calendar" || operation == "commits" || operation == "graph")) {
    const auto ref = decodePathSegment(target.substr(0, ref_boundary));
    const auto suffix = target.substr(ref_boundary + 1);
    if (!ref || !validRef(*ref)) return {};
    route.kind = operation == "calendar" ? RouteKind::kCalendar :
                 operation == "commits" ? RouteKind::kCommits : RouteKind::kGraph;
    route.ref = *ref;
    if (suffix.empty()) return route;
    if (operation == "calendar") {
      if (suffix.size() != 8 || suffix[0] != '/' || suffix[5] != '/' ||
          !parseDecimal(suffix.substr(1, 4), 4, 1, 9999, route.year) ||
          !parseDecimal(suffix.substr(6), 2, 1, 12, route.month)) return {};
    } else {
      if (suffix.starts_with("/before/") && isObjectId(suffix.substr(8))) {
        route.cursor = suffix.substr(8);
        route.cursor_after = false;
      } else if (suffix.starts_with("/after/") && isObjectId(suffix.substr(7))) {
        route.cursor = suffix.substr(7);
        route.cursor_after = true;
      } else {
        return {};
      }
    }
    return route;
  }
  if (operation == "overview") {
    route.kind = RouteKind::kOverview;
  } else if (operation == "commits" || operation == "graph") {
    const auto before_start = target.rfind("/before/");
    const auto after_start = target.rfind("/after/");
    if (before_start != std::string_view::npos && (after_start == std::string_view::npos || before_start > after_start)) {
      const auto cursor = target.substr(before_start + 8);
      if (!isObjectId(cursor)) return {};
      route.cursor = cursor;
      route.cursor_after = false;
      target = target.substr(0, before_start);
    } else if (after_start != std::string_view::npos) {
      const auto cursor = target.substr(after_start + 7);
      if (!isObjectId(cursor)) return {};
      route.cursor = cursor;
      route.cursor_after = true;
      target = target.substr(0, after_start);
    }
    route.kind = operation == "commits" ? RouteKind::kCommits : RouteKind::kGraph;
  } else if (operation == "calendar") {
    // A YYYY/MM suffix selects a month; slash-bearing branch names otherwise
    // remain intact. Only treat the tail as a date suffix when its 4+2
    // characters are ASCII digits so non-numeric branch names like
    // feature/docs/en work without a trailing colon.
    if (target.size() >= 8 && target[target.size() - 3] == '/' && target[target.size() - 8] == '/') {
      const auto suffix = target.substr(target.size() - 7);
      const auto allDigits = [](std::string_view s) {
        return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
      };
      if (allDigits(suffix.substr(0, 4)) && allDigits(suffix.substr(5, 2))) {
        if (!parseDecimal(suffix.substr(0, 4), 4, 1, 9999, route.year) ||
            !parseDecimal(suffix.substr(5), 2, 1, 12, route.month)) return {};
        target.remove_suffix(8);
      }
    }
    route.kind = RouteKind::kCalendar;
  } else if (operation == "day") {
    const auto slash = target.rfind('/');
    if (slash == std::string_view::npos) return {};
    const auto date = target.substr(slash + 1);
    if (date.size() != 10 || date[4] != '-' || date[7] != '-' ||
        !parseDecimal(date.substr(0, 4), 4, 1, 9999, route.year) ||
        !parseDecimal(date.substr(5, 2), 2, 1, 12, route.month) ||
        !parseDecimal(date.substr(8, 2), 2, 1, 31, route.day) ||
        !validDate(route.year, route.month, route.day)) return {};
    target = target.substr(0, slash);
    route.kind = RouteKind::kDay;
  } else return {};
  const auto ref = decodePathSegment(target);
  if (!ref || !validRef(*ref)) return {};
  route.ref = *ref;
  return route;
}

void applyRouteQuery(Route& route, std::string_view query_string) {
  if (route.kind == RouteKind::kTree) {
    const auto page = parseQueryParameter(query_string, "page").value_or(std::string());
    // Seven digits exceed any folder; anything else is not a page number.
    int number = 0;
    if (page.size() <= 7 && parseDecimal(page, page.size(), 1, 9999999, number)) route.page = static_cast<std::size_t>(number);
  } else if (route.kind == RouteKind::kSearch) {
    route.exact_case = parseQueryParameter(query_string, "case") == "exact";
  } else if (route.kind == RouteKind::kSearchAll) {
    route.query = parseQueryParameter(query_string, "q").value_or(std::string());
    route.exact_case = parseQueryParameter(query_string, "case") == "exact";
  } else if (route.kind == RouteKind::kTable) {
    route.query = parseQueryParameter(query_string, "q").value_or(std::string());
    route.only_failing = parseQueryParameter(query_string, "ci") == "failing";
  }
}

}  // namespace ckgit
