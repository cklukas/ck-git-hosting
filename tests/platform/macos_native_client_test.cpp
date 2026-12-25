// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "../../src/ci-native-macos/account.hpp"
#include "../../src/ci-native-macos/wire.hpp"
#include "ckgit/until_ready.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <sys/wait.h>
#include <vector>

using namespace ckgit::native;

namespace {

void testBuildAccount() {
  using State = BuildAccountState;
  const BuildAccount ours{"_ckgit_mac", 61002, 61002, "/usr/bin/false", "/var/empty", "ckgit exclusive build slot mac"};
  const auto state = [](const BuildAccount& found, gid_t group_gid = 61002) {
    return buildAccountState(found, "_ckgit_mac", 61002, 61002, group_gid);
  };
  check(state(ours) == State::kIntact, "setup's account is intact");
  auto moved = ours;
  moved.gid = 20;  // what the update to macOS 27.3 did
  check(state(moved) == State::kGroupMoved, "an update that moves the account's group is recognized");
  check(state(moved, 0) == State::kForeign && state(moved, 20) == State::kForeign, "without its own group it is not ours");
  auto other = moved;
  other.real_name = "somebody";
  check(state(other) == State::kForeign, "an account with another name is not repaired");
  for (int field = 0; field < 4; ++field) {
    auto changed = ours;
    if (field == 0) changed.uid = 501;
    if (field == 1) changed.shell = "/bin/zsh";
    if (field == 2) changed.home = "/Users/somebody";
    if (field == 3) changed.name = "somebody";
    check(state(changed) == State::kForeign, "a changed account is refused");
  }
}

std::size_t occurrences(const std::string& text, const std::string& part) {
  std::size_t count = 0;
  for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) ++count;
  return count;
}

void testUntilReady() {
  const std::chrono::milliseconds soon{1};
  int calls = 0;
  std::ostringstream log;
  const bool ready = ckgit::untilReady(log, "service", [&] {
    ++calls;
    if (calls <= 3) throw std::runtime_error("no disk");
    if (calls <= 5) throw std::runtime_error("no socket");
  }, [] { return false; }, soon);
  check(ready && calls == 6, "it tries until everything is there");
  check(occurrences(log.str(), "no disk") == 1 && occurrences(log.str(), "no socket") == 1 &&
        occurrences(log.str(), "service: ready") == 1, "each reason is logged once");
  std::ostringstream quiet;
  check(ckgit::untilReady(quiet, "service", [] {}, [] { return false; }, soon) && quiet.str().empty(),
        "a service that is ready at once says nothing");
  calls = 0;
  check(!ckgit::untilReady(quiet, "service", [&] { ++calls; throw std::runtime_error("no disk"); },
                           [&] { return calls == 2; }, soon) && calls == 2, "a stop ends the waiting");
}

std::string refusal(const std::string& answer) {
  try { checkReady(answer); } catch (const std::exception& error) { return error.what(); }
  return {};
}

void testReadyAnswer() {
  check(refusal("ready-v1").empty(), "a ready supervisor is accepted");
  check(refusal("Ethe self-test has not passed") == "native supervisor: the self-test has not passed",
        "the supervisor's own reason is passed on");
  for (const std::string answer : {"", "E", "ready-v2", "O"})
    check(refusal(answer).find("unknown answer") != std::string::npos, "any other answer is refused");
}

}  // namespace

int main() {
  try {
    testReadyAnswer();
    testBuildAccount();
    testUntilReady();
  } catch (const std::exception& error) { std::cerr << "failed: " << error.what() << '\n'; return 1; }
  const char* temp = std::getenv("TMPDIR");
  if (!temp || !*temp) { std::cerr << "TMPDIR is required\n"; return 1; }
  auto pattern = (std::filesystem::path(temp) / "native-client-XXXXXX").string();
  std::vector<char> name(pattern.begin(), pattern.end()); name.push_back('\0');
  if (!::mkdtemp(name.data())) return 1;
  const auto path = (std::filesystem::path(name.data()) / "socket").string();
  int result = 1;
  try {
    const auto addr = address(path);
    Fd listener(::socket(AF_UNIX, SOCK_STREAM, 0));
    check(listener.value >= 0 && ::bind(listener.value, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
          ::listen(listener.value, 4) == 0, "cannot create test listener");
    const auto first = ::fork(); check(first >= 0, "cannot fork closed peer");
    if (!first) {
      Fd fd(::socket(AF_UNIX, SOCK_STREAM, 0));
      _exit(fd.value >= 0 && ::connect(fd.value, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 ? 0 : 1);
    }
    int status = 0;
    check(::waitpid(first, &status, 0) == first && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "closed peer did not connect");
    Fd closed(::accept(listener.value, nullptr, nullptr));
    check(closed.value >= 0 && !prepareClient(closed.value, ::getuid()), "closed peer should be rejected");
    const auto second = ::fork(); check(second >= 0, "cannot fork live peer");
    if (!second) {
      try {
        Fd fd(::socket(AF_UNIX, SOCK_STREAM, 0));
        check(fd.value >= 0, "socket failed"); noSigpipe(fd.value);
        check(::connect(fd.value, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "connect failed");
        send(fd.value, "probe"); _exit(receive(fd.value) == "ready" ? 0 : 1);
      } catch (...) { _exit(1); }
    }
    Fd live(::accept(listener.value, nullptr, nullptr));
    check(live.value >= 0 && prepareClient(live.value, ::getuid()), "live peer rejected");
    check(receive(live.value) == "probe", "live probe missing"); send(live.value, "ready");
    check(::waitpid(second, &status, 0) == second && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "live peer did not receive response");
    result = 0;
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
  ::unlink(path.c_str());
  ::rmdir(name.data());
  return result;
}
