// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#ifdef __APPLE__
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
namespace ckgit {
// Parse hdiutil's bounded plist and require exactly one image/mount/device association.
std::string macosSdkDeviceFromPlist(std::string_view plist, const std::filesystem::path& image,
                                    const std::filesystem::path& mount);
// Trusts the operator/broker, not job-controlled source. The image bytes are
// hashed once at startup; before every claim the mount, image identity and
// hdiutil's backing association are rechecked. Any failure stops the runner.
class MacosSdkGuard {
 public:
  MacosSdkGuard(const std::filesystem::path& config, const std::filesystem::path& mount,
                const std::filesystem::path& image, const std::string& sha256);
  ~MacosSdkGuard();
  MacosSdkGuard(const MacosSdkGuard&) = delete;
  MacosSdkGuard& operator=(const MacosSdkGuard&) = delete;
  void verify() const;
 private:
  struct State;
  std::unique_ptr<State> state_;
};
}  // namespace ckgit
#endif
