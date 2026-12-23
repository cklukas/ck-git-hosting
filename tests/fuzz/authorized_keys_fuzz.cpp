// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/authorized_keys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

// A public key file comes from another machine. Whatever it holds, the result
// is refused or is one line whose only options are the restrictions, and the
// key in that line is accepted again and gives the same line.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static const ckgit::ForcedCommandLayout layout{
      "/usr/lib/ck-git-hosting/ck-git-shell", "/var/lib/ck-git-hosting/repos", "/run/ck-git-hosting/control.sock",
      "/var/lib/ck-git-hosting/state"};
  std::string line;
  try {
    line = ckgit::renderAuthorizedKeyLine("device", std::string_view(reinterpret_cast<const char*>(data), size), layout);
  } catch (const std::exception&) {
    return 0;
  }
  constexpr std::string_view kBeforeKey = "\" ";
  const auto options = line.find(kBeforeKey);
  // The one line break is the last character.
  if (!line.starts_with("restrict,command=\"") || options == std::string::npos ||
      line.find_first_of(std::string_view("\0\r\n", 3)) != line.size() - 1) std::abort();
  const std::string key = line.substr(options + kBeforeKey.size());
  if (ckgit::renderAuthorizedKeyLine("device", key, layout) != line) std::abort();
  return 0;
}
