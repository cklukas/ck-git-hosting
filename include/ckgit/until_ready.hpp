// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>

namespace ckgit {

// For a service that may be started before what it needs is there: a disk that
// is mounted later, another service. Calls `attempt` until it returns without an
// exception. The reason is logged once, and again only when it changes, so that
// a service that waits for days neither restarts in a circle nor fills its log.
// Returns false when `stopped()` became true first.
template <class Attempt, class Stopped>
bool untilReady(std::ostream& log, std::string_view program, const Attempt& attempt, const Stopped& stopped,
                std::chrono::milliseconds interval = std::chrono::seconds(30)) {
  const auto line = [&](const std::string& text) {
    // launchd adds no time to what a service writes.
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    char stamp[32] = "";
    if (::localtime_r(&now, &local) != nullptr) std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S ", &local);
    log << stamp << program << ": " << text << std::endl;
  };
  std::string reason;
  while (!stopped()) {
    try {
      attempt();
      if (!reason.empty()) line("ready");
      return true;
    } catch (const std::exception& error) {
      if (const std::string current = error.what(); current != reason) {
        reason = current;
        line("not ready, waiting: " + reason);
      }
    }
    const auto next = std::chrono::steady_clock::now() + interval;
    while (!stopped() && std::chrono::steady_clock::now() < next)
      std::this_thread::sleep_for(std::min(interval, std::chrono::milliseconds(100)));
  }
  return false;
}

}  // namespace ckgit
