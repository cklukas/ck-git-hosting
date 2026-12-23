// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/secret_file.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace ckgit {
namespace {

struct Descriptor {
  int value = -1;
  explicit Descriptor(int descriptor) : value(descriptor) {}
  ~Descriptor() { if (value >= 0) ::close(value); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
};

void requireClosed(int descriptor, bool directory, const std::filesystem::path& path) {
  struct stat status {};
  if (::fstat(descriptor, &status) != 0) {
    throw std::runtime_error("could not inspect " + path.string() + ": " + std::strerror(errno));
  }
  if (directory ? !S_ISDIR(status.st_mode) : !S_ISREG(status.st_mode)) {
    throw std::runtime_error(path.string() + " must be a " + (directory ? "directory" : "regular file"));
  }
  if (status.st_uid != ::geteuid()) {
    throw std::runtime_error(path.string() + " must belong to the account this program runs as; run it as the service "
                             "account, or change the owner with chown");
  }
  if ((status.st_mode & 0077) != 0) {
    throw std::runtime_error(path.string() + " is open to other accounts; close it with: chmod " +
                             (directory ? "0700 " : "0600 ") + path.string());
  }
}

// An open descriptor of the checked file, or -1 when it does not exist.
int openSecret(const std::filesystem::path& state_root, std::string_view name) {
  if (name.empty() || name.size() > 128 || name.front() == '.' || name.find('/') != std::string_view::npos ||
      name.find('\0') != std::string_view::npos) {
    throw std::invalid_argument("invalid name of a secret");
  }
  const auto directory_path = state_root / "secrets";
  const Descriptor directory(::open(directory_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.value < 0) {
    if (errno == ENOENT) return -1;
    throw std::runtime_error("could not open " + directory_path.string() + ": " + std::strerror(errno));
  }
  requireClosed(directory.value, true, directory_path);
  const auto path = directory_path / std::string(name);
  Descriptor file(::openat(directory.value, std::string(name).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (file.value < 0) {
    if (errno == ENOENT) return -1;
    if (errno == ELOOP) throw std::runtime_error(path.string() + " must be a regular file, not a symbolic link");
    throw std::runtime_error("could not open " + path.string() + ": " + std::strerror(errno));
  }
  requireClosed(file.value, false, path);
  const int descriptor = file.value;
  file.value = -1;
  return descriptor;
}

}  // namespace

std::optional<std::filesystem::path> secretFilePath(const std::filesystem::path& state_root, std::string_view name) {
  const Descriptor file(openSecret(state_root, name));
  if (file.value < 0) return std::nullopt;
  return state_root / "secrets" / std::string(name);
}

std::optional<std::string> readSecretFile(const std::filesystem::path& state_root, std::string_view name,
                                          std::size_t maximum) {
  const Descriptor file(openSecret(state_root, name));
  if (file.value < 0) return std::nullopt;
  const auto path = state_root / "secrets" / std::string(name);
  std::string content;
  char buffer[4096];
  for (;;) {
    const ssize_t received = ::read(file.value, buffer, sizeof(buffer));
    if (received < 0 && errno == EINTR) continue;
    if (received < 0) throw std::runtime_error("could not read " + path.string() + ": " + std::strerror(errno));
    if (received == 0) return content;
    if (content.size() + static_cast<std::size_t>(received) > maximum) {
      throw std::runtime_error(path.string() + " is larger than " + std::to_string(maximum) + " bytes");
    }
    content.append(buffer, static_cast<std::size_t>(received));
  }
}

}  // namespace ckgit
