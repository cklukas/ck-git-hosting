// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// A directory of small private records below the state root: the directory is
// 0700, each file 0600, both owned by this user, and nothing is ever opened
// through a symbolic link. A change counts only once it is on the disk: a
// record is staged beside its destination, synced and renamed, so a reader or
// a power cut sees the old record or the complete new one.
//
// Every function throws std::runtime_error naming the path and the reason.
class PrivateDirectory {
 public:
  // An existing private directory.
  explicit PrivateDirectory(const std::filesystem::path& path);
  ~PrivateDirectory();
  PrivateDirectory(PrivateDirectory&& other) noexcept;
  PrivateDirectory& operator=(PrivateDirectory&& other) noexcept;
  PrivateDirectory(const PrivateDirectory&) = delete;
  PrivateDirectory& operator=(const PrivateDirectory&) = delete;

  const std::filesystem::path& path() const { return path_; }

  // The directory `name` inside this one, created when it is missing.
  PrivateDirectory ensure(std::string_view name) const;
  // The same without creating it; std::nullopt when it does not exist.
  std::optional<PrivateDirectory> find(std::string_view name) const;

  // The names of all entries in a fixed order, without unfinished writes.
  std::vector<std::string> names() const;
  // The content of a file of at most `maximum` bytes; std::nullopt when there
  // is none. Throws for a file that is larger, not private, or not a file.
  std::optional<std::string> read(std::string_view name, std::size_t maximum) const;

  void write(std::string_view name, std::string_view content) const;
  // Renames an entry into `to`, replacing one of that name.
  void move(std::string_view name, const PrivateDirectory& to, std::string_view new_name) const;
  // Removes a file; false when there was none.
  bool remove(std::string_view name) const;
  // Removes what writers that did not finish left behind. Only for a caller
  // that holds the lock every writer of this directory takes.
  void removeUnfinishedWrites() const;

 private:
  friend class PrivateLock;
  PrivateDirectory(std::filesystem::path path, int descriptor);
  void sync() const;
  std::filesystem::path path_;
  int descriptor_ = -1;
};

// An advisory lock on a file inside a private directory, held until this
// object goes. It excludes other processes and other threads alike.
class PrivateLock {
 public:
  enum class Mode { kExclusive, kShared };
  PrivateLock(const PrivateDirectory& directory, std::string_view name, Mode mode = Mode::kExclusive);
  // Only when no other holder is in the way.
  static std::optional<PrivateLock> tryExclusive(const PrivateDirectory& directory, std::string_view name);
  static std::optional<PrivateLock> tryShared(const PrivateDirectory& directory, std::string_view name);
  ~PrivateLock();
  PrivateLock(PrivateLock&& other) noexcept;
  PrivateLock& operator=(PrivateLock&&) = delete;
  PrivateLock(const PrivateLock&) = delete;
  PrivateLock& operator=(const PrivateLock&) = delete;

 private:
  explicit PrivateLock(int descriptor) : descriptor_(descriptor) {}
  static std::optional<PrivateLock> tryLock(const PrivateDirectory& directory, std::string_view name, Mode mode);
  int descriptor_ = -1;
};

// For tests: called with a short description before every change a
// PrivateDirectory makes on the disk, so that a test can end the process
// between any two of them. An empty function removes the hook.
void setPrivateStoreChangeHook(std::function<void(const std::string&)> hook);

}  // namespace ckgit
