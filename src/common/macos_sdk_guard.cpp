// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#ifdef __APPLE__
#include "ckgit/macos_sdk_guard.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <sys/acl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstring>
#include <limits.h>
#include <stdexcept>
#include <utility>

#include "ckgit/hash.hpp"
#include "ckgit/process.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {
[[noreturn]] void fail(const char* why) { throw std::runtime_error(std::string("macOS SDK guard: ") + why); }
void noAcl(const std::filesystem::path& path) {
  errno = 0;
  acl_t acl = acl_get_file(path.c_str(), ACL_TYPE_EXTENDED);
  if (acl) { acl_free(acl); fail("configuration path has an extended ACL"); }
  if (errno != ENOENT) fail("cannot inspect configuration ACL");
}
void protectedConfig(const std::filesystem::path& path) {
  if (!path.is_absolute() || std::filesystem::canonical(path) != path) fail("configuration path must be canonical");
  bool file = true;
  for (auto p = path; !p.empty();) {
    struct stat st{};
    if (::lstat(p.c_str(), &st) || st.st_uid != 0 || (st.st_mode & 0022) ||
        (file ? (!S_ISREG(st.st_mode) || st.st_nlink != 1) : !S_ISDIR(st.st_mode)))
      fail("configuration and ancestors must be root-owned and protected");
    noAcl(p); file = false;
    if (p == p.parent_path()) break;
    p = p.parent_path();
  }
}
std::string cfString(CFTypeRef value) {
  if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return {};
  char buf[PATH_MAX];
  if (!CFStringGetCString(static_cast<CFStringRef>(value), buf, sizeof(buf), kCFStringEncodingUTF8)) return {};
  return buf;
}
}  // namespace
std::string macosSdkDeviceFromPlist(std::string_view content, const std::filesystem::path& image,
                                    const std::filesystem::path& mount) {
  if (content.empty() || content.size() > 4 * 1024 * 1024) fail("invalid image metadata size");
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(content.data()),
                                static_cast<CFIndex>(content.size()));
  if (!data) fail("cannot allocate image metadata");
  CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
  CFRelease(data);
  if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) { if (plist) CFRelease(plist); fail("invalid image metadata"); }
  std::string device; unsigned matches = 0;
  auto images = CFDictionaryGetValue(static_cast<CFDictionaryRef>(plist), CFSTR("images"));
  if (images && CFGetTypeID(images) == CFArrayGetTypeID()) {
    auto array = static_cast<CFArrayRef>(images);
    for (CFIndex i = 0; i < CFArrayGetCount(array); ++i) {
      auto item = CFArrayGetValueAtIndex(array, i);
      if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
      auto dict = static_cast<CFDictionaryRef>(item);
      if (cfString(CFDictionaryGetValue(dict, CFSTR("image-path"))) != image.string()) continue;
      auto entities = CFDictionaryGetValue(dict, CFSTR("system-entities"));
      if (!entities || CFGetTypeID(entities) != CFArrayGetTypeID()) continue;
      auto values = static_cast<CFArrayRef>(entities);
      for (CFIndex j = 0; j < CFArrayGetCount(values); ++j) {
        auto e = CFArrayGetValueAtIndex(values, j);
        if (!e || CFGetTypeID(e) != CFDictionaryGetTypeID()) continue;
        auto entity = static_cast<CFDictionaryRef>(e);
        if (cfString(CFDictionaryGetValue(entity, CFSTR("mount-point"))) == mount.string()) {
          device = cfString(CFDictionaryGetValue(entity, CFSTR("dev-entry"))); ++matches;
        }
      }
    }
  }
  CFRelease(plist);
  if (matches != 1 || device.empty()) fail("SDK image is not uniquely associated with the mount");
  return device;
}
namespace {
std::string imageDevice(const std::filesystem::path& image, const std::filesystem::path& mount) {
  ProcessOptions options; options.timeout = std::chrono::seconds(20); options.output_limit = 4 * 1024 * 1024;
  auto result = runProcess({"/usr/bin/hdiutil", "info", "-plist"}, options);
  if (result.exit_code || result.timed_out || result.output_truncated) fail("cannot inspect mounted disk images");
  return macosSdkDeviceFromPlist(result.output, image, mount);
}
struct stat imageStat(const std::filesystem::path& image) {
  struct stat st{};
  if (!image.is_absolute() || std::filesystem::canonical(image) != image || ::lstat(image.c_str(), &st) ||
      !S_ISREG(st.st_mode) || st.st_uid != 0 || st.st_nlink != 1 || (st.st_mode & 06022) || st.st_size <= 0)
    fail("backing image is not a protected root-owned regular file");
  noAcl(image);
  return st;
}
bool sameFile(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size && a.st_mode == b.st_mode &&
         a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec && a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec &&
         a.st_ctimespec.tv_sec == b.st_ctimespec.tv_sec && a.st_ctimespec.tv_nsec == b.st_ctimespec.tv_nsec;
}
struct statfs mountStat(const std::filesystem::path& mount) {
  struct stat st{}; struct statfs fs{};
  if (!mount.is_absolute() || std::filesystem::canonical(mount) != mount || ::lstat(mount.c_str(), &st) ||
      !S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022) || ::statfs(mount.c_str(), &fs) ||
      mount.string() != fs.f_mntonname || !(fs.f_flags & MNT_RDONLY) || (fs.f_flags & MNT_IGNORE_OWNERSHIP))
    fail("SDK mount is not canonical, root-owned, readonly and ownership-enforced");
  noAcl(mount);
  return fs;
}
}  // namespace
MacosImageDigest::MacosImageDigest() : MacosImageDigest([](const auto& image) { return sha256HexOfFile(image); }) {}
MacosImageDigest::MacosImageDigest(Hash hash) : hash_(std::move(hash)) {}
const std::string& MacosImageDigest::of(const std::filesystem::path& image) {
  struct stat before{}, after{};
  if (::lstat(image.c_str(), &before)) fail("cannot inspect the image file");
  if (!sha256_.empty() && sameFile(before, file_)) return sha256_;
  sha256_.clear();
  auto sha256 = hash_(image);
  if (::lstat(image.c_str(), &after) || !sameFile(before, after)) fail("the image changed while it was read");
  file_ = after; sha256_ = std::move(sha256);
  return sha256_;
}
struct MacosSdkGuard::State {
  std::filesystem::path config, mount, image;
  std::string sha256;
  bool image_verified = false;
  struct stat file{};
  struct statfs filesystem{};
  std::string device;
};
MacosSdkGuard::MacosSdkGuard(const std::filesystem::path& config, const std::filesystem::path& mount,
                             const std::filesystem::path& image, const std::string& sha256)
    : state_(std::make_unique<State>()) {
  if (!isValidSha256Hex(sha256)) fail("invalid image digest");
  state_->config = config; state_->mount = mount; state_->image = image; state_->sha256 = sha256;
  protectedConfig(config);
  state_->file = imageStat(image);
  state_->filesystem = mountStat(mount);
  state_->device = imageDevice(image, mount);
  if (state_->device != state_->filesystem.f_mntfromname) fail("the SDK mount does not come from the image");
}
MacosSdkGuard::~MacosSdkGuard() = default;
void MacosSdkGuard::verifyImage(MacosImageDigest& digest) {
  if (digest.of(state_->image) != state_->sha256) fail("the SDK image does not have the SHA-256 of ci_macos_sdk_sha256");
  state_->image_verified = true;
  verify();  // The bytes read are those of the file that was checked and is mounted.
}
void MacosSdkGuard::verify() const {
  if (!state_->image_verified) fail("the SDK image was not compared with its digest");
  protectedConfig(state_->config);
  const auto file = imageStat(state_->image); const auto fs = mountStat(state_->mount);
  if (!sameFile(file, state_->file) || std::memcmp(&fs.f_fsid, &state_->filesystem.f_fsid, sizeof(fs.f_fsid)) ||
      state_->device != fs.f_mntfromname || imageDevice(state_->image, state_->mount) != state_->device)
    fail("SDK image or mount changed; refusing to claim work");
}
}  // namespace ckgit
#endif
