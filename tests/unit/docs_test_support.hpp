// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

#include "ckgit/docs_site.hpp"
#include "ckgit/process.hpp"

// What the test files for ckdocs share: fixtures on disk below TMPDIR.
namespace docs_test {

namespace fs = std::filesystem;

inline bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

inline std::size_t occurrences(std::string_view text, std::string_view needle) {
  std::size_t count = 0;
  for (auto at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + needle.size())) ++count;
  return count;
}

inline std::string joined(const std::vector<std::string>& lines) {
  std::string text;
  for (const auto& line : lines) text += line + "\n";
  return text;
}

inline void write(const fs::path& path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
  if (!out) throw std::runtime_error("docs test: write fixture " + path.string());
}

inline std::string slurp(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("docs test: read " + path.string());
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

inline std::string git(const fs::path& path, std::vector<std::string> arguments) {
  std::vector<std::string> command{"git", "-C", path.string(), "-c", "commit.gpgSign=false", "-c", "user.name=Test",
                                   "-c", "user.email=test@example.invalid", "-c", "protocol.file.allow=always"};
  command.insert(command.end(), arguments.begin(), arguments.end());
  const auto result = ckgit::runProcess(command, std::chrono::seconds(20), 4 * 1024 * 1024);
  if (result.exit_code != 0 || result.timed_out) throw std::runtime_error("docs test: fixture git failed: " + result.output);
  return result.output;
}

inline void initRepository(const fs::path& path) {
  fs::create_directories(path);
  git(path, {"init", "-q", "-b", "main"});
}

inline void commitAll(const fs::path& path, const std::string& message = "fixture") {
  git(path, {"add", "-A"});
  git(path, {"commit", "-q", "--allow-empty", "-m", message});
}

// A scratch directory beneath TMPDIR, removed when the fixture goes away.
class Scratch {
 public:
  Scratch() {
    const char* configured = std::getenv("TMPDIR");
    if (configured == nullptr || *configured == '\0') throw std::runtime_error("TMPDIR must be explicitly selected");
    auto pattern = (fs::path(configured) / "ckdocs-tests-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    if (mkdtemp(writable.data()) == nullptr) throw std::runtime_error("could not create the fixture directory");
    root = writable.data();
  }
  ~Scratch() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  fs::path root;
};

// What `action` throws, or "" when it does not.
template <typename Action>
std::string errorOf(Action&& action) {
  try {
    action();
  } catch (const std::exception& error) {
    return error.what()[0] == '\0' ? "an error without a message" : error.what();
  }
  return {};
}

// Runs every one of `tests` and throws what all of them had to say.
inline void runEach(std::initializer_list<void (*)()> tests) {
  std::string failures;
  for (const auto test : tests) {
    if (const auto failure = errorOf(test); !failure.empty()) failures += (failures.empty() ? "" : "\n") + failure;
  }
  if (!failures.empty()) throw std::runtime_error(failures);
}

struct Built {
  std::vector<std::string> warnings;
  ckgit::DocsBuildReport report;
};

// Loads the tree's configuration and builds the site or portal it describes.
inline Built build(const fs::path& root, const fs::path& out, ckgit::DocsBuildOptions options = {}) {
  Built built;
  const auto config = ckgit::readDocsConfig(root);
  if (config.sites.empty()) {
    ckgit::buildDocsSite(ckgit::loadDocsSite(root, config, &built.warnings), out, options, &built.report);
  } else {
    ckgit::buildDocsPortal(ckgit::loadDocsPortal(root, config, {}, &built.warnings), out, options, &built.report);
  }
  return built;
}

}  // namespace docs_test
