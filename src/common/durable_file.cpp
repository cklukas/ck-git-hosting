// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/durable_file.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "ckgit/hash.hpp"
#include "ckgit/text.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;

std::string failure(std::string_view action, std::string_view what, int error) {
  return "could not " + std::string(action) + " " + std::string(what) + ": " + std::strerror(error);
}

[[noreturn]] void fail(std::string_view action, std::string_view what, int error) {
  throw std::runtime_error(failure(action, what, error));
}

class Descriptor {
 public:
  explicit Descriptor(int value) : value_(value) {}
  ~Descriptor() { if (value_ >= 0) close(value_); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  int get() const { return value_; }
  // A delayed write error may only be reported here.
  bool closeNow() {
    const int descriptor = value_;
    value_ = -1;
    return close(descriptor) == 0;
  }

 private:
  int value_;
};

void syncPath(const fs::path& path, int flags) {
  const Descriptor descriptor(open(path.c_str(), flags | O_NOFOLLOW | O_CLOEXEC));
  if (descriptor.get() < 0) fail("open for syncing", path.string(), errno);
  while (fsync(descriptor.get()) != 0) {
    if (errno != EINTR) fail("sync", path.string(), errno);
  }
}

void syncEachEntry(const fs::path& directory) {
  for (const auto& entry : fs::directory_iterator(directory)) {
    const auto status = entry.symlink_status();
    if (fs::is_directory(status)) syncEachEntry(entry.path());
    else if (fs::is_regular_file(status)) syncFile(entry.path());
  }
  syncDirectory(directory);
}

}  // namespace

void writeAllBytes(int descriptor, std::string_view bytes, std::string_view description) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t written = write(descriptor, bytes.data() + offset, bytes.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) fail("write", description, written < 0 ? errno : ENOSPC);
    offset += static_cast<std::size_t>(written);
  }
}

void appendAllBytes(int descriptor, std::string_view bytes, std::string_view description) {
  struct stat status {};
  if (fstat(descriptor, &status) != 0 || lseek(descriptor, status.st_size, SEEK_SET) != status.st_size) {
    fail("inspect", description, errno);
  }
  try {
    writeAllBytes(descriptor, bytes, description);
  } catch (...) {
    // Nothing more can be done should this fail, too: the first error is told.
    if (ftruncate(descriptor, status.st_size) != 0) lseek(descriptor, status.st_size, SEEK_SET);
    throw;
  }
}

void appendToFile(const fs::path& path, std::string_view bytes, std::string_view description) {
  const Descriptor file(open(path.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (file.get() < 0) fail("open", description, errno);
  appendAllBytes(file.get(), bytes, description);
}

CopiedFile copyRegularFile(const fs::path& from, const fs::path& to, mode_t mode, bool keep_time) {
  const Descriptor in(open(from.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (in.get() < 0) throw UnreadableFile(failure("open", from.string(), errno));
  struct stat status {};
  if (fstat(in.get(), &status) != 0) throw UnreadableFile(failure("inspect", from.string(), errno));
  if (!S_ISREG(status.st_mode)) throw UnreadableFile("not a regular file: " + from.string());
  // Created readable by its owner from the start: some FUSE-backed mounts
  // (seen with virtiofs) refuse to create a file that has no read bit.
  Descriptor out(open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (out.get() < 0) fail("create", to.string(), errno);
  CopiedFile result;
  Sha256 digest;
  std::array<char, 128 * 1024> buffer{};
  for (;;) {
    const ssize_t received = read(in.get(), buffer.data(), buffer.size());
    if (received < 0 && errno == EINTR) continue;
    if (received < 0) throw UnreadableFile(failure("read", from.string(), errno));
    if (received == 0) break;
    const std::string_view chunk(buffer.data(), static_cast<std::size_t>(received));
    writeAllBytes(out.get(), chunk, to.string());
    digest.add(chunk);
    result.bytes += chunk.size();
  }
  if (fchmod(out.get(), mode) != 0) fail("set permissions on", to.string(), errno);
  if (keep_time) {
#ifdef __APPLE__
    const struct timespec times[2] = {status.st_atimespec, status.st_mtimespec};
#else
    const struct timespec times[2] = {status.st_atim, status.st_mtim};
#endif
    if (futimens(out.get(), times) != 0) fail("set the time of", to.string(), errno);
  }
  if (!out.closeNow()) fail("finish writing", to.string(), errno);
  result.sha256 = digest.finish();
  return result;
}

void syncFile(const fs::path& path) { syncPath(path, O_RDONLY | O_NONBLOCK); }

void syncDirectory(const fs::path& path) { syncPath(path, O_RDONLY | O_DIRECTORY); }

void syncTree(const fs::path& root) {
#ifdef __linux__
  const Descriptor descriptor(open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (descriptor.get() < 0) fail("open for syncing", root.string(), errno);
  if (syncfs(descriptor.get()) == 0) return;
  if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) fail("sync", root.string(), errno);
#endif
  syncEachEntry(root);
}

void replaceFileDurably(const fs::path& directory, std::string_view name, std::string_view content, mode_t mode) {
  static std::atomic<unsigned long> sequence{0};
  const fs::path target = directory / std::string(name);
  const fs::path staging = directory / (".staging-" + std::to_string(getpid()) + "-" + std::to_string(++sequence) +
                                        "-" + std::string(name));
  // Only this process uses this name, so a file already there was left behind
  // by an earlier process with the same number that did not finish.
  if (unlink(staging.c_str()) != 0 && errno != ENOENT) fail("replace", staging.string(), errno);
  Descriptor out(open(staging.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (out.get() < 0) fail("create", staging.string(), errno);
  try {
    writeAllBytes(out.get(), content, target.string());
    if (fchmod(out.get(), mode) != 0) fail("set permissions on", target.string(), errno);
    if (fsync(out.get()) != 0) fail("sync", target.string(), errno);
    if (!out.closeNow()) fail("finish writing", target.string(), errno);
    if (rename(staging.c_str(), target.c_str()) != 0) fail("replace", target.string(), errno);
  } catch (...) {
    unlink(staging.c_str());
    throw;
  }
  syncDirectory(directory);
}

std::string readBoundedFile(const fs::path& path, std::size_t maximum) {
  const Descriptor in(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (in.get() < 0) fail("open", path.string(), errno);
  struct stat status {};
  if (fstat(in.get(), &status) != 0) fail("inspect", path.string(), errno);
  if (!S_ISREG(status.st_mode)) throw std::runtime_error("not a regular file: " + path.string());
  std::string result;
  std::array<char, 65536> buffer{};
  for (;;) {
    const ssize_t received = read(in.get(), buffer.data(), buffer.size());
    if (received < 0 && errno == EINTR) continue;
    if (received < 0) fail("read", path.string(), errno);
    if (received == 0) return result;
    if (result.size() + static_cast<std::size_t>(received) > maximum) {
      throw std::runtime_error("file is larger than its limit of " + std::to_string(maximum) + " bytes: " +
                               path.string());
    }
    result.append(buffer.data(), static_cast<std::size_t>(received));
  }
}

std::string newIdentity() {
  std::random_device random;
  std::string bytes;
  while (bytes.size() < 16) bytes += static_cast<char>(random() & 0xff);
  return hexEncode(bytes);
}

}  // namespace ckgit
