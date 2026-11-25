// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

#include "ckgit/ci_runner_protocol.hpp"

namespace ckgit {

// Default permit lifetime in seconds (bounded by kMaximumCiDependencyPermitLifetimeSeconds = 120).
inline constexpr std::uint64_t kDefaultCiDependencyPermitLifetimeSeconds = 60;

// Issues a single-use dependency-permit-v1 for a runner holding an active lease
// on a dependency-gated job. Atomically verifies the live lease, complete
// package approval for the exact commit and target under the review lock,
// generates a fresh 32-hex nonce, and persists the permit record under
// <state_root>/ci/permits/<job_id>.ini.
// Throws std::runtime_error on any validation, lease, approval, or replay error.
CiDependencyStartPermit issueCiDependencyStartPermit(
    const std::filesystem::path& state_root,
    std::string_view runner,
    std::string_view job_id,
    std::string_view lease_token,
    std::string_view inventory_sha256,
    std::string_view platform,
    std::string_view architecture,
    std::uint64_t now_epoch_seconds = 0,
    std::uint64_t lifetime_seconds = kDefaultCiDependencyPermitLifetimeSeconds);

// Durably consumes a previously issued dependency-permit-v1. Enforces exact
// field equality, time validity, single consumption (rejects replay), and
// re-checks the dependency review lock so a revocation committed prior to
// consumption blocks admission.
// Throws std::runtime_error on any mismatch, expiry, replay, or revocation.
void consumeCiDependencyStartPermit(
    const std::filesystem::path& state_root,
    const CiDependencyStartPermit& permit,
    std::uint64_t now_epoch_seconds = 0);

// Verifies that a dependency-permit-v1 for this exact job, active lease token,
// attempt, and lock digest was durably issued and consumed before accepting
// uploaded outputs or a successful completion from a runner.
// Throws std::runtime_error if no matching consumed permit exists.
void verifyConsumedCiDependencyStartPermit(
    const std::filesystem::path& state_root,
    std::string_view job_id,
    std::string_view lease_token,
    unsigned attempt,
    std::string_view expected_lock_sha256);

}  // namespace ckgit
