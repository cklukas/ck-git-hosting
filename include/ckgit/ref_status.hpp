// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/git_repository.hpp"
#include "ckgit/metadata_store.hpp"

namespace ckgit {

enum class RefRelation { kEqual, kLocalOnly, kServerOnly, kMismatched };

struct RefStatus {
  std::string name;
  RefRelation relation;
  std::string local_object_id;
  std::string server_object_id;
};

// Parses a bounded, version-1 `refs` control response.  It accepts only branch
// and tag names plus SHA-1 or SHA-256 object IDs.
std::vector<RefTip> parseRefsControlResponse(std::string_view response);

// One of this device's registrations in a `checkout-refs` response.
struct HostedCheckout {
  std::string project_name;
  std::string reported_path;
  std::uint64_t last_seen_epoch_seconds{};
  std::optional<CheckoutWorkReport> work{};
  bool hosted{true};  // false: the registration outlived its hosted project
  // Absent when the reply had no room for them; the `refs` operation has them.
  std::optional<std::vector<RefTip>> refs;
};

struct CheckoutRefsReport {
  std::uint64_t server_epoch_seconds{};
  std::string server_version;
  std::vector<HostedCheckout> checkouts;
};

// Parses a bounded, version-1 `checkout-refs` control response with the same
// strictness: counts must match, projects are unique, and every field is valid.
CheckoutRefsReport parseCheckoutRefsControlResponse(std::string_view response);

// Compares exact tips only.  A mismatched tip is deliberately not called
// fast-forward or divergent: the client has not fetched any server objects.
std::vector<RefStatus> compareRefTips(const std::vector<RefTip>& local,
                                      const std::vector<RefTip>& server);

}  // namespace ckgit
