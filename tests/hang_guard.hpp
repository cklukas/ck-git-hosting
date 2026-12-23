// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>

// How long a test waits for something that has to happen, such as the end of a
// Git command. Only a hang reaches it: a few seconds are not enough on a busy
// machine and would report a fault where there is none. What a test measures
// ("returns promptly") has a bound of its own.
inline constexpr std::chrono::seconds kHangGuard{120};
