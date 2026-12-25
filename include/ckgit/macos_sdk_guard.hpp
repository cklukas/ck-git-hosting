// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#ifdef __APPLE__
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
namespace ckgit {
// Parse hdiutil's bounded plist and require exactly one image/mount/device association.
std::string macosSdkDeviceFromPlist(std::string_view plist, const std::filesystem::path& image,
                                    const std::filesystem::path& mount);
// The SHA-256 of a disk image, which may take minutes to read. It is computed
// once and kept for as long as the file is the same one, unchanged, so that a
// runner that waits for something else does not read the image at every try.
class MacosImageDigest {
 public:
  using Hash = std::function<std::string(const std::filesystem::path&)>;
  MacosImageDigest();
  explicit MacosImageDigest(Hash hash);
  const std::string& of(const std::filesystem::path& image);
 private:
  Hash hash_;
  struct stat file_{};
  std::string sha256_;
};
// Trusts the operator/broker, not job-controlled source. Constructing it checks
// everything that is quick: configuration, image file, mount and hdiutil's
// backing association. verifyImage then compares the image's bytes with the
// digest; before every claim verify rechecks the rest and refuses an image whose
// bytes were not compared. A failure means that no job may be claimed.
class MacosSdkGuard {
 public:
  MacosSdkGuard(const std::filesystem::path& config, const std::filesystem::path& mount,
                const std::filesystem::path& image, const std::string& sha256);
  ~MacosSdkGuard();
  MacosSdkGuard(const MacosSdkGuard&) = delete;
  MacosSdkGuard& operator=(const MacosSdkGuard&) = delete;
  void verifyImage(MacosImageDigest& digest);
  void verify() const;
 private:
  struct State;
  std::unique_ptr<State> state_;
};
}  // namespace ckgit
#endif
