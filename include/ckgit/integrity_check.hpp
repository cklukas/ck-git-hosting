// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace ckgit {

// Reads hosted repositories back completely, in turns: the one that was not
// looked at for the longest time comes first. A disk that forgets is found
// while the backups still have what it lost.
struct IntegrityCheck {
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
  std::optional<std::string> project;   // only this one
  std::chrono::seconds budget{0};       // begin no further one after this time; 0: all
  std::function<void(const std::string&)> log;
  std::function<std::uint64_t()> clock;  // seconds since 1970; empty: the real one
  // Whether the clock is known to be right; empty: systemClockSynchronised().
  std::function<std::optional<bool>()> clock_synchronised;
};

struct IntegritySummary {
  std::size_t checked{};
  std::size_t damaged{};
  std::size_t waiting{};  // not reached within the budget
};

// Records each result for the doctor (see loadIntegrityResults) and forgets
// deleted branches and tags whose time is over.
IntegritySummary checkRepositories(const IntegrityCheck& check);

}  // namespace ckgit
