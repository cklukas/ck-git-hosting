// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// A scratch repository written through git fast-import, so the web tests can
// build long histories and wide folders in well under a second.
#pragma once
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "ckgit/dashboard.hpp"
#include "ckgit/process.hpp"
#include "ckgit/project_index.hpp"

namespace web_fixture {

inline void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("web: " + message);
}

class Scratch {
 public:
  explicit Scratch(const std::string& name) {
    const char* temporary = std::getenv("TMPDIR");
    require(temporary != nullptr && *temporary != '\0', "TMPDIR selects the scratch folder");
    root_ = std::filesystem::path(temporary) / (name + "-" + std::to_string(getpid()));
    std::filesystem::create_directories(root_ / "repos");
  }
  ~Scratch() {
    std::error_code ignored;
    std::filesystem::remove_all(root_, ignored);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  const std::filesystem::path& root() const { return root_; }
  std::filesystem::path repositories() const { return root_ / "repos"; }

 private:
  std::filesystem::path root_;
};

class Repository {
 public:
  Repository(const Scratch& scratch, const std::string& name)
      : name_(name), root_(scratch.root()), repositories_(scratch.repositories()),
        path_(repositories_ / (name + ".git")) {
    run({"git", "init", "-q", "--bare", "--initial-branch=main", path_.string()});
  }

  // Appends one commit to `branch`. `changes` holds fast-import file commands.
  void commit(const std::string& branch, const std::string& subject, const std::string& changes,
              const std::string& merge = {}) {
    const auto when = std::to_string(1700000000 + 60 * clock_++) + " +0000";
    stream_ += "commit refs/heads/" + branch + "\nauthor A <a@example.test> " + when +
               "\ncommitter A <a@example.test> " + when + "\ndata " + std::to_string(subject.size()) + "\n" +
               subject + "\n";
    if (!merge.empty()) stream_ += "merge " + merge + "\n";
    stream_ += changes + "\n";
  }
  static std::string file(const std::string& quoted_path, const std::string& content) {
    return "M 100644 inline " + quoted_path + "\ndata " + std::to_string(content.size()) + "\n" + content + "\n";
  }
  void raw(const std::string& commands) { stream_ += commands; }
  void write() {
    const auto input = root_ / "fast-import";
    std::ofstream(input, std::ios::binary) << stream_ << "done\n";
    stream_.clear();
    ckgit::ProcessOptions options;
    options.timeout = std::chrono::seconds(60);
    options.input_file = std::filesystem::absolute(input);
    // On macOS Git compares names without regard to case, which takes a minute
    // for the test with 30,000 long names in one folder.
    const auto result = ckgit::runProcess({"git", "-C", path_.string(), "-c", "core.ignorecase=false", "fast-import",
                                           "--quiet", "--done"}, options);
    require(result.exit_code == 0 && !result.timed_out, "fast-import: " + result.output);
  }

  std::string git(std::vector<std::string> arguments) const {
    std::vector<std::string> command{"git", "-C", path_.string()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    return run(command);
  }
  std::vector<std::string> lines(std::vector<std::string> arguments) const {
    std::vector<std::string> result;
    const auto text = git(std::move(arguments));
    for (std::size_t start = 0; start < text.size();) {
      const auto end = std::min(text.find('\n', start), text.size());
      result.push_back(text.substr(start, end - start));
      start = end + 1;
    }
    return result;
  }
  const std::filesystem::path& path() const { return path_; }

  ckgit::ProjectSummary summary() const {
    ckgit::ProjectIndex index(repositories_);
    index.sweep();
    const auto project = index.find(name_);
    require(project.has_value() && project->index_error.empty(), "fixture project is indexed");
    return *project;
  }
  ckgit::DashboardResponse page(const ckgit::ProjectSummary& project, const std::string& target) const {
    const auto query = target.find('?');
    auto route = ckgit::parseHttpRoute(target.substr(0, query));
    require(route.kind != ckgit::RouteKind::kNotFound, "address is served: " + target);
    if (query != std::string::npos) ckgit::applyRouteQuery(route, target.substr(query + 1));
    return ckgit::renderDashboard(route, project, path_);
  }

 private:
  static std::string run(const std::vector<std::string>& command) {
    auto result = ckgit::runProcess(command, ckgit::kProcessTimeout, 32 * 1024 * 1024);
    require(result.exit_code == 0 && !result.timed_out && !result.output_truncated, "git failed: " + result.output);
    while (!result.output.empty() && result.output.back() == '\n') result.output.pop_back();
    return result.output;
  }
  std::string name_;
  std::filesystem::path root_, repositories_, path_;
  std::string stream_;
  int clock_ = 0;
};

// The address of the first link with this text, unescaped; empty when absent.
inline std::string linkTo(const std::string& html, const std::string& text) {
  const auto label = html.find("\">" + text + "</a>");
  if (label == std::string::npos) return {};
  const auto start = html.rfind("href=\"", label);
  require(start != std::string::npos, "link has an address: " + text);
  auto address = html.substr(start + 6, html.find('"', start + 6) - start - 6);
  for (std::size_t at; (at = address.find("&amp;")) != std::string::npos;) address.erase(at + 1, 4);
  return address;
}

}  // namespace web_fixture
