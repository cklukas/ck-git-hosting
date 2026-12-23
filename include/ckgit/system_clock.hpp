// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <optional>

namespace ckgit {

// Two clocks that differ by less than this do not contradict each other: a
// time server moves a clock back by a moment, and a backup made in the same
// second as another one is named after the next second.
constexpr std::uint64_t kClockTolerance = 5 * 60;

// Whether the kernel calls the clock synchronised with a time source, or
// nothing where that is not known. A small computer without a battery starts
// with the time of its last shutdown, or an older one, until it reaches a
// time server; what is deleted for its age must not depend on such a clock.
std::optional<bool> systemClockSynchronised();

}  // namespace ckgit
