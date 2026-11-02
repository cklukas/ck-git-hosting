// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "../../src/ci-native-macos/wire.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sys/wait.h>
#include <vector>

using namespace ckgit::native;

int main() {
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
