// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace ckgit {

// The file operations behind everything the server promises to keep: a file or
// a tree is complete and on the disk before anything points at it, and a write
// that fails (a full disk, an I/O error) is reported, never a shortened file.
// Every function throws std::runtime_error naming the path and the reason.

// Writes all bytes at the descriptor's position. `description` names the file
// in the error message.
void writeAllBytes(int descriptor, std::string_view bytes, std::string_view description);

// Adds all bytes to the end of the file, or none: when it throws, the file is as
// long as it was before. The caller is the file's only writer meanwhile.
void appendAllBytes(int descriptor, std::string_view bytes, std::string_view description);
// The same for a private file (mode 0600), which is created if it is missing.
void appendToFile(const std::filesystem::path& path, std::string_view bytes, std::string_view description);

struct CopiedFile {
  std::uint64_t bytes{};
  std::string sha256;
};

// What copyRegularFile() throws when the reason lies with the file that is read,
// and not with the disk that is written to.
class UnreadableFile : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Copies one regular file (never through a symbolic link) to a path that must
// not exist, with exactly `mode`, and returns the size and digest of what was
// written. The copy keeps the source's modification time when `keep_time` is
// set. It is on the disk only after syncFile() or syncTree().
CopiedFile copyRegularFile(const std::filesystem::path& from, const std::filesystem::path& to, mode_t mode,
                           bool keep_time = false);

void syncFile(const std::filesystem::path& path);
void syncDirectory(const std::filesystem::path& path);
// Puts a whole tree on the disk: every file, every directory, and `root`
// itself. On Linux one syncfs() call does it, because a tree of a thousand
// small files would otherwise wait a thousand times for a slow card.
void syncTree(const std::filesystem::path& root);

// Replaces (or creates) `directory/name` so that a reader or a power cut sees
// either the old content or the complete new one: written to a staging file in
// the same directory, synced, renamed, and the directory synced.
void replaceFileDurably(const std::filesystem::path& directory, std::string_view name, std::string_view content,
                        mode_t mode = 0600);

// Reads a regular, non-symlink file of at most `maximum` bytes.
std::string readBoundedFile(const std::filesystem::path& path, std::size_t maximum);

// 32 random hexadecimal digits: the identity a directory carries in a marker
// file, by which it is told from the empty mount point of a missing disk.
std::string newIdentity();

}  // namespace ckgit
