// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_history.hpp"

#include <chrono>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/path_utf8.hpp"
#include "ckgit/process.hpp"

namespace ckgit {
namespace {

// A clone's boundary: the commits whose parents it lacks. Git shows such a
// commit as if it had created every file.
std::set<std::string> boundaryCommits(const DocsTree::Origin& origin) {
  std::set<std::string> commits;
  const auto found = runProcess({"git", "-C", pathToUtf8(origin.directory), "rev-parse", "--git-path", "shallow"}, docsGitOptions());
  if (found.exit_code != 0 || found.timed_out) return commits;
  std::ifstream in(origin.directory / pathFromUtf8(found.output.substr(0, found.output.find('\n'))));
  for (std::string line; std::getline(in, line);) {
    if (!line.empty()) commits.insert(line);
  }
  return commits;
}

}  // namespace

DocsHistory docsLastChanged(const DocsTree::Origin& origin, const std::set<std::string>& files) {
  DocsHistory history;
  if (files.empty()) return history;
  const auto boundary = origin.shallow ? boundaryCommits(origin) : std::set<std::string>{};

  // Records end with a NUL: a commit as "\x01<id> <day>", then its files.
  std::string date, pending;
  bool at_boundary = false;
  std::size_t open = files.size();
  const auto record = [&](std::string_view text) {
    while (text.starts_with('\n')) text.remove_prefix(1);
    if (text.starts_with('\x01')) {
      const auto space = text.find(' ');
      if (space == std::string_view::npos) return;
      at_boundary = boundary.count(std::string(text.substr(1, space - 1))) != 0;
      date = std::string(text.substr(space + 1));
      return;
    }
    const std::string file(text);
    if (files.count(file) == 0 || history.dates.count(file) != 0 || history.unknown.count(file) != 0) return;
    if (at_boundary) history.unknown.insert(file);
    else history.dates.emplace(file, date);
    --open;
  };

  // Only the directories with files in question, not the whole repository.
  std::set<std::string> places;
  for (const auto& file : files) places.insert(file.substr(0, file.find('/')));
  std::vector<std::string> command{"git", "--literal-pathspecs", "-C", pathToUtf8(origin.directory), "log", "-z", "--no-renames",
                                   "--no-ext-diff", "--no-textconv", "--no-show-signature", "--no-color", "--relative", "--name-only",
                                   "--format=%x01%H %as", "--end-of-options", origin.revision, "--"};
  constexpr std::size_t kPlaces = 64;
  if (places.size() > kPlaces) command.emplace_back(".");
  else command.insert(command.end(), places.begin(), places.end());

  auto options = docsGitOptions();
  options.timeout = std::chrono::seconds(120);
  options.output_limit = 4096;  // enough for an error; on_output sees everything
  options.on_output = [&](std::string_view text) {
    while (!text.empty()) {
      const auto end = text.find('\0');
      pending.append(text.substr(0, end));
      if (end == std::string_view::npos) return;
      record(pending);
      pending.clear();
      text.remove_prefix(end + 1);
    }
  };
  options.should_continue = [&] { return open > 0; };
  const auto result = runProcess(command, options);
  if (open == 0) return history;  // everything is known, whatever was still to come
  if (result.timed_out) {
    history.error = "git log took more than two minutes";
  } else if (result.exit_code != 0) {
    history.error = "git log failed: " + result.output.substr(0, result.output.find('\n'));
  }
  return history;
}

}  // namespace ckgit
