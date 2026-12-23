// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/private_store.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ckgit {
namespace {

constexpr mode_t kPrivateDirectoryMode = 0700;
constexpr mode_t kPrivateFileMode = 0600;
constexpr std::string_view kStagingPrefix = ".staging-";

std::function<void(const std::string&)>& changeHook() {
  static std::function<void(const std::string&)> hook;
  return hook;
}

void beforeChange(std::string_view action, const std::filesystem::path& path) {
  if (changeHook()) changeHook()(std::string(action) + " " + path.string());
}

[[noreturn]] void fail(std::string_view action, const std::filesystem::path& path, int error) {
  throw std::runtime_error("could not " + std::string(action) + " " + path.string() + ": " + std::strerror(error));
}

class Descriptor {
 public:
  explicit Descriptor(int value) : value_(value) {}
  ~Descriptor() { if (value_ >= 0) ::close(value_); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  int get() const { return value_; }
  int release() { return std::exchange(value_, -1); }

 private:
  int value_;
};

// One plain name: a caller can never leave the directory it opened.
std::string checkedName(std::string_view name) {
  if (name.empty() || name.size() > 255 || name == "." || name == ".." || name.find('/') != std::string_view::npos ||
      name.find('\0') != std::string_view::npos) {
    throw std::invalid_argument("invalid record name");
  }
  return std::string(name);
}

void requirePrivate(int descriptor, bool directory, const std::filesystem::path& path) {
  struct stat status {};
  if (::fstat(descriptor, &status) != 0) fail("inspect", path, errno);
  if (directory ? !S_ISDIR(status.st_mode) : !S_ISREG(status.st_mode)) {
    throw std::runtime_error(path.string() + (directory ? " is not a directory" : " is not a regular file"));
  }
  if (status.st_uid != ::geteuid() || (status.st_mode & 0077) != 0) {
    throw std::runtime_error(path.string() + " must belong to this user and allow no access to others");
  }
}

int openDirectory(int parent, const std::string& name, const std::filesystem::path& path) {
  Descriptor descriptor(::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (descriptor.get() < 0) {
    if (errno == ENOENT) return -1;
    fail("open", path, errno);
  }
  requirePrivate(descriptor.get(), true, path);
  return descriptor.release();
}

int openLockFile(int directory, std::string_view name, const std::filesystem::path& path) {
  // Read access is enough to lock, and a reader may be unable to write here:
  // a service with a read-only view of the state root still takes the lock.
  const std::string file = checkedName(name);
  Descriptor descriptor(::openat(directory, file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (descriptor.get() < 0 && errno == ENOENT) {
    Descriptor created(::openat(directory, file.c_str(), O_RDONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, kPrivateFileMode));
    if (created.get() < 0) fail("create", path / file, errno);
    requirePrivate(created.get(), false, path / file);
    return created.release();
  }
  if (descriptor.get() < 0) fail("open", path / file, errno);
  requirePrivate(descriptor.get(), false, path / file);
  return descriptor.release();
}

}  // namespace

void setPrivateStoreChangeHook(std::function<void(const std::string&)> hook) { changeHook() = std::move(hook); }

PrivateDirectory::PrivateDirectory(const std::filesystem::path& path) : path_(path) {
  descriptor_ = openDirectory(AT_FDCWD, path.string(), path);
  if (descriptor_ < 0) fail("open", path, ENOENT);
}

PrivateDirectory::PrivateDirectory(std::filesystem::path path, int descriptor)
    : path_(std::move(path)), descriptor_(descriptor) {}

PrivateDirectory::~PrivateDirectory() { if (descriptor_ >= 0) ::close(descriptor_); }

PrivateDirectory::PrivateDirectory(PrivateDirectory&& other) noexcept
    : path_(std::move(other.path_)), descriptor_(std::exchange(other.descriptor_, -1)) {}

PrivateDirectory& PrivateDirectory::operator=(PrivateDirectory&& other) noexcept {
  if (this != &other) {
    if (descriptor_ >= 0) ::close(descriptor_);
    path_ = std::move(other.path_);
    descriptor_ = std::exchange(other.descriptor_, -1);
  }
  return *this;
}

void PrivateDirectory::sync() const {
  while (::fsync(descriptor_) != 0) {
    if (errno != EINTR) fail("sync", path_, errno);
  }
}

PrivateDirectory PrivateDirectory::ensure(std::string_view name) const {
  if (auto existing = find(name)) return std::move(*existing);
  const std::string directory = checkedName(name);
  beforeChange("create", path_ / directory);
  if (::mkdirat(descriptor_, directory.c_str(), kPrivateDirectoryMode) != 0 && errno != EEXIST) {
    fail("create", path_ / directory, errno);
  }
  sync();
  auto created = find(name);
  if (!created) fail("open", path_ / directory, ENOENT);
  return std::move(*created);
}

std::optional<PrivateDirectory> PrivateDirectory::find(std::string_view name) const {
  const std::string directory = checkedName(name);
  const int descriptor = openDirectory(descriptor_, directory, path_ / directory);
  if (descriptor < 0) return std::nullopt;
  return PrivateDirectory(path_ / directory, descriptor);
}

std::vector<std::string> PrivateDirectory::names() const {
  // A second descriptor: reading must not depend on where an earlier listing
  // through this one stopped.
  Descriptor copy(::openat(descriptor_, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (copy.get() < 0) fail("list", path_, errno);
  DIR* directory = ::fdopendir(copy.get());
  if (directory == nullptr) fail("list", path_, errno);
  static_cast<void>(copy.release());
  std::vector<std::string> names;
  errno = 0;
  while (const dirent* entry = ::readdir(directory)) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != ".." && !name.starts_with(kStagingPrefix)) names.emplace_back(name);
    errno = 0;
  }
  const int error = errno;
  ::closedir(directory);
  if (error != 0) fail("list", path_, error);
  std::sort(names.begin(), names.end());
  return names;
}

std::optional<std::string> PrivateDirectory::read(std::string_view name, std::size_t maximum) const {
  const std::string file = checkedName(name);
  // O_NONBLOCK: a FIFO put in place of a record must not hold the reader up.
  const Descriptor descriptor(::openat(descriptor_, file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (descriptor.get() < 0) {
    if (errno == ENOENT) return std::nullopt;
    fail("open", path_ / file, errno);
  }
  requirePrivate(descriptor.get(), false, path_ / file);
  std::string content;
  char buffer[8192];
  for (;;) {
    const ssize_t received = ::read(descriptor.get(), buffer, sizeof(buffer));
    if (received < 0 && errno == EINTR) continue;
    if (received < 0) fail("read", path_ / file, errno);
    if (received == 0) return content;
    if (content.size() + static_cast<std::size_t>(received) > maximum) {
      throw std::runtime_error((path_ / file).string() + " is larger than its limit of " + std::to_string(maximum) +
                               " bytes");
    }
    content.append(buffer, static_cast<std::size_t>(received));
  }
}

void PrivateDirectory::write(std::string_view name, std::string_view content) const {
  static std::atomic<unsigned long> sequence{0};
  const std::string file = checkedName(name);
  const std::string staging =
      std::string(kStagingPrefix) + std::to_string(::getpid()) + "-" + std::to_string(++sequence);
  beforeChange("write", path_ / file);
  // Only this process uses this name now; a file already there was left by an
  // earlier process with the same number that did not finish.
  if (::unlinkat(descriptor_, staging.c_str(), 0) != 0 && errno != ENOENT) fail("replace", path_ / staging, errno);
  try {
    Descriptor out(::openat(descriptor_, staging.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            kPrivateFileMode));
    if (out.get() < 0) fail("create", path_ / staging, errno);
    for (std::size_t offset = 0; offset < content.size();) {
      const ssize_t written = ::write(out.get(), content.data() + offset, content.size() - offset);
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) fail("write", path_ / file, written < 0 ? errno : ENOSPC);
      offset += static_cast<std::size_t>(written);
    }
    while (::fsync(out.get()) != 0) {
      if (errno != EINTR) fail("sync", path_ / file, errno);
    }
    if (::close(out.release()) != 0) fail("write", path_ / file, errno);
    beforeChange("commit", path_ / file);
    if (::renameat(descriptor_, staging.c_str(), descriptor_, file.c_str()) != 0) fail("replace", path_ / file, errno);
  } catch (...) {
    ::unlinkat(descriptor_, staging.c_str(), 0);
    throw;
  }
  sync();
}

void PrivateDirectory::move(std::string_view name, const PrivateDirectory& to, std::string_view new_name) const {
  const std::string from_file = checkedName(name);
  const std::string to_file = checkedName(new_name);
  beforeChange("move", path_ / from_file);
  if (::renameat(descriptor_, from_file.c_str(), to.descriptor_, to_file.c_str()) != 0) {
    fail("move", path_ / from_file, errno);
  }
  // The new place first: after a power cut the record may be found in both,
  // never in neither.
  to.sync();
  sync();
}

bool PrivateDirectory::remove(std::string_view name) const {
  const std::string file = checkedName(name);
  beforeChange("remove", path_ / file);
  if (::unlinkat(descriptor_, file.c_str(), 0) != 0) {
    if (errno == ENOENT) return false;
    fail("remove", path_ / file, errno);
  }
  sync();
  return true;
}

void PrivateDirectory::removeUnfinishedWrites() const {
  Descriptor copy(::openat(descriptor_, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  DIR* directory = copy.get() < 0 ? nullptr : ::fdopendir(copy.get());
  if (directory == nullptr) fail("list", path_, errno);
  static_cast<void>(copy.release());
  std::vector<std::string> unfinished;
  while (const dirent* entry = ::readdir(directory)) {
    if (std::string_view(entry->d_name).starts_with(kStagingPrefix)) unfinished.emplace_back(entry->d_name);
  }
  ::closedir(directory);
  for (const std::string& name : unfinished) ::unlinkat(descriptor_, name.c_str(), 0);
}

PrivateLock::PrivateLock(const PrivateDirectory& directory, std::string_view name, Mode mode)
    : descriptor_(openLockFile(directory.descriptor_, name, directory.path())) {
  while (::flock(descriptor_, mode == Mode::kShared ? LOCK_SH : LOCK_EX) != 0) {
    if (errno == EINTR) continue;
    const int error = errno;
    ::close(std::exchange(descriptor_, -1));
    fail("lock", directory.path() / std::string(name), error);
  }
}

std::optional<PrivateLock> PrivateLock::tryExclusive(const PrivateDirectory& directory, std::string_view name) {
  return tryLock(directory, name, Mode::kExclusive);
}

std::optional<PrivateLock> PrivateLock::tryShared(const PrivateDirectory& directory, std::string_view name) {
  return tryLock(directory, name, Mode::kShared);
}

std::optional<PrivateLock> PrivateLock::tryLock(const PrivateDirectory& directory, std::string_view name, Mode mode) {
  PrivateLock lock(openLockFile(directory.descriptor_, name, directory.path()));
  while (::flock(lock.descriptor_, (mode == Mode::kShared ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
    if (errno == EINTR) continue;
    if (errno == EWOULDBLOCK) return std::nullopt;
    fail("lock", directory.path() / std::string(name), errno);
  }
  return lock;
}

PrivateLock::~PrivateLock() { if (descriptor_ >= 0) ::close(descriptor_); }

PrivateLock::PrivateLock(PrivateLock&& other) noexcept : descriptor_(std::exchange(other.descriptor_, -1)) {}

}  // namespace ckgit
