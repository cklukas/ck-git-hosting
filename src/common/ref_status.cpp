// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ref_status.hpp"

#include "ckgit/control_rpc.hpp"
#include "ckgit/validation.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace ckgit {
namespace {

bool isSafeRefName(std::string_view name) {
  if (!(name.rfind("refs/heads/", 0) == 0 || name.rfind("refs/tags/", 0) == 0) ||
      name.size() > 1024) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](unsigned char character) {
    return character > 0x20 && character < 0x7f;
  });
}

bool isObjectId(std::string_view object_id) {
  return (object_id.size() == 40 || object_id.size() == 64) &&
         std::all_of(object_id.begin(), object_id.end(), [](unsigned char character) {
           return std::isxdigit(character) != 0;
         });
}

std::map<std::string, std::string> asRefMap(const std::vector<RefTip>& refs,
                                             std::string_view source) {
  std::map<std::string, std::string> result;
  for (const auto& ref : refs) {
    if (!isSafeRefName(ref.name) || !isObjectId(ref.object_id) ||
        !result.emplace(ref.name, ref.object_id).second) {
      throw std::invalid_argument("invalid or duplicate " + std::string(source) + " ref data");
    }
  }
  return result;
}

void requireResponseFraming(std::string_view response, std::string_view operation) {
  if (response.empty() || response.size() > kMaximumControlResponseBytes || response.back() != '\n' ||
      response.find('\r') != std::string_view::npos || response.find('\0') != std::string_view::npos) {
    throw std::invalid_argument("invalid " + std::string(operation) + " response framing");
  }
}

RefTip parseRefRecord(std::string_view line) {
  const std::size_t separator = line.find(' ');
  if (separator == std::string_view::npos || separator == 0 || separator + 1 == line.size() ||
      line.find(' ', separator + 1) != std::string_view::npos) {
    throw std::invalid_argument("refs response has an invalid ref record");
  }
  const std::string_view name = line.substr(0, separator);
  const std::string_view object_id = line.substr(separator + 1);
  if (!isSafeRefName(name) || !isObjectId(object_id)) {
    throw std::invalid_argument("refs response has unsafe ref data");
  }
  return RefTip{std::string(name), std::string(object_id)};
}

template <typename Number>
Number parseNumber(std::string_view text, std::string_view what) {
  Number value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
    throw std::invalid_argument("checkout-refs response has an invalid " + std::string(what));
  }
  return value;
}

std::vector<std::string_view> splitFields(std::string_view line) {
  std::vector<std::string_view> fields;
  for (std::size_t start = 0; start <= line.size();) {
    const auto end = std::min(line.find(' ', start), line.size());
    fields.push_back(line.substr(start, end - start));
    start = end + 1;
  }
  return fields;
}

}  // namespace

std::vector<RefTip> parseRefsControlResponse(std::string_view response) {
  requireResponseFraming(response, "refs");
  const std::size_t first_newline = response.find('\n');
  const std::string_view first_line = response.substr(0, first_newline);
  constexpr std::string_view prefix{"ok "};
  if (first_line.rfind(prefix, 0) != 0 || first_line.size() == prefix.size()) {
    throw std::invalid_argument("refs response has no valid ok count");
  }
  std::size_t expected = 0;
  const auto [count_end, count_error] = std::from_chars(
      first_line.data() + prefix.size(), first_line.data() + first_line.size(), expected);
  if (count_error != std::errc{} || count_end != first_line.data() + first_line.size() ||
      expected > kMaximumControlRefs) {
    throw std::invalid_argument("refs response has an invalid count");
  }

  std::vector<RefTip> refs;
  std::size_t start = first_newline + 1;
  while (start < response.size()) {
    const std::size_t newline = response.find('\n', start);
    if (newline == std::string_view::npos || newline == start) {
      throw std::invalid_argument("refs response has an empty or unterminated record");
    }
    refs.push_back(parseRefRecord(response.substr(start, newline - start)));
    start = newline + 1;
  }
  if (refs.size() != expected) {
    throw std::invalid_argument("refs response count does not match records");
  }
  static_cast<void>(asRefMap(refs, "server"));
  return refs;
}

CheckoutRefsReport parseCheckoutRefsControlResponse(std::string_view response) {
  requireResponseFraming(response, "checkout-refs");
  std::size_t start = 0;
  const auto nextLine = [&]() -> std::string_view {
    if (start >= response.size()) throw std::invalid_argument("checkout-refs response count does not match records");
    const auto newline = response.find('\n', start);
    const auto line = response.substr(start, newline - start);
    start = newline + 1;
    return line;
  };
  const auto header = splitFields(nextLine());
  if (header.size() != 4 || header[0] != "ok" || header[2].empty()) {
    throw std::invalid_argument("checkout-refs response has no valid header");
  }
  CheckoutRefsReport report;
  report.server_epoch_seconds = parseNumber<std::uint64_t>(header[1], "server time");
  report.server_version = std::string(header[2]);
  const auto expected = parseNumber<std::size_t>(header[3], "project count");
  std::set<std::string, std::less<>> names;
  for (std::size_t index = 0; index < expected; ++index) {
    const auto fields = splitFields(nextLine());
    if (fields.size() != 6 || fields[0] != "checkout" || !isValidProjectName(fields[1]) ||
        !names.emplace(fields[1]).second) {
      throw std::invalid_argument("checkout-refs response has an invalid checkout record");
    }
    HostedCheckout checkout;
    checkout.project_name = std::string(fields[1]);
    const auto path = decodeCheckoutPathToken(fields[2]);
    if (!path.has_value()) throw std::invalid_argument("checkout-refs response has an invalid checkout path");
    checkout.reported_path = *path;
    checkout.last_seen_epoch_seconds = parseNumber<std::uint64_t>(fields[3], "report time");
    if (fields[4] != "-") {
      checkout.work = decodeCheckoutWork(fields[4]);
      if (!checkout.work.has_value()) throw std::invalid_argument("checkout-refs response has an invalid work report");
    }
    if (fields[5] == "gone") {
      checkout.hosted = false;
    } else if (fields[5] != "-") {
      const auto count = parseNumber<std::size_t>(fields[5], "ref count");
      std::vector<RefTip> refs;
      for (std::size_t ref = 0; ref < count; ++ref) refs.push_back(parseRefRecord(nextLine()));
      static_cast<void>(asRefMap(refs, "server"));
      checkout.refs = std::move(refs);
    }
    report.checkouts.push_back(std::move(checkout));
  }
  if (start != response.size()) throw std::invalid_argument("checkout-refs response has records beyond its count");
  return report;
}

std::vector<RefStatus> compareRefTips(const std::vector<RefTip>& local,
                                      const std::vector<RefTip>& server) {
  const auto local_refs = asRefMap(local, "local");
  const auto server_refs = asRefMap(server, "server");
  std::vector<RefStatus> status;
  auto local_it = local_refs.begin();
  auto server_it = server_refs.begin();
  while (local_it != local_refs.end() || server_it != server_refs.end()) {
    if (server_it == server_refs.end() ||
        (local_it != local_refs.end() && local_it->first < server_it->first)) {
      status.push_back(RefStatus{local_it->first, RefRelation::kLocalOnly, local_it->second, {}});
      ++local_it;
    } else if (local_it == local_refs.end() || server_it->first < local_it->first) {
      status.push_back(RefStatus{server_it->first, RefRelation::kServerOnly, {}, server_it->second});
      ++server_it;
    } else {
      status.push_back(RefStatus{local_it->first,
                                 local_it->second == server_it->second ? RefRelation::kEqual
                                                                       : RefRelation::kMismatched,
                                 local_it->second, server_it->second});
      ++local_it;
      ++server_it;
    }
  }
  return status;
}

}  // namespace ckgit
