// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/system_clock.hpp"

#ifdef __linux__
#include <sys/timex.h>
#endif

namespace ckgit {

std::optional<bool> systemClockSynchronised() {
#ifdef __linux__
  struct timex state {};
  if (adjtimex(&state) < 0) return std::nullopt;  // for instance forbidden to a sandboxed service
  // The same test as systemd's: without a time source the error estimate grows
  // to this limit and stays there.
  constexpr long kUnsynchronised = 16000000;
  return state.maxerror < kUnsynchronised;
#else
  return std::nullopt;
#endif
}

}  // namespace ckgit
