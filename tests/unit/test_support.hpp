// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <csignal>
#include <unistd.h>

// Small helpers for tests that work on a server's directories.
namespace ckgit_test {

namespace fs = std::filesystem;

inline void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

inline void requireFailure(const std::function<void()>& action, const std::string& message) {
  try {
    action();
  } catch (const std::exception&) {
    return;
  }
  throw std::runtime_error(message);
}

// A private directory below TMPDIR that disappears with the test.
class Scratch {
 public:
  explicit Scratch(const std::string& name) {
    const char* parent = std::getenv("TMPDIR");
    require(parent != nullptr && *parent != '\0', "TMPDIR must be set");
    static std::atomic<unsigned> sequence{0};
    path_ = fs::path(parent) / ("ckgit-" + name + "-" + std::to_string(getpid()) + "-" + std::to_string(++sequence));
    fs::create_directories(path_);
    path_ = fs::canonical(path_);
    require(chmod(path_.c_str(), 0700) == 0, "could not make the scratch directory private");
  }
  ~Scratch() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

inline fs::path privateDirectory(const fs::path& path) {
  fs::create_directories(path);
  require(chmod(path.c_str(), 0700) == 0, "could not make a test directory private");
  return path;
}

inline void writeFile(const fs::path& path, const std::string& content, mode_t mode = 0600) {
  std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
  require(chmod(path.c_str(), mode) == 0, "could not set the mode of a test file");
}

inline std::string readFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Runs `action` in a child process that cannot make any file longer than
// `bytes`: the write that crosses the limit is cut short and the next one
// fails, as on a disk that has just become full. Returns whether `action`
// threw.
inline bool failsWithFileLimit(rlim_t bytes, const std::function<void()>& action) {
  const pid_t child = fork();
  require(child >= 0, "could not fork");
  if (child == 0) {
    signal(SIGXFSZ, SIG_IGN);
    const rlimit limit{bytes, bytes};
    if (setrlimit(RLIMIT_FSIZE, &limit) != 0) _exit(2);
    try {
      action();
    } catch (const std::exception&) {
      _exit(1);
    }
    _exit(0);
  }
  int status = 0;
  require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) < 2,
          "the child with the file size limit did not finish");
  return WEXITSTATUS(status) == 1;
}

}  // namespace ckgit_test
