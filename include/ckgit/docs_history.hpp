// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <map>
#include <set>
#include <string>

#include "ckgit/docs_files.hpp"

namespace ckgit {

// When files were last changed, as Git's history has it (`site.last_changed`).
// The day is the author's, in the author's time zone, so that every build of a
// commit writes the same, wherever and whenever it runs.
struct DocsHistory {
  std::map<std::string, std::string> dates;  // relative to the origin's directory -> YYYY-MM-DD
  // Files a clone without its full history (`fetch-depth: 1`, the usual one in
  // CI) can say nothing about: all their changes lie before what it holds.
  std::set<std::string> unknown;
  std::string error;  // why Git gave no answer; empty when it did
};

// One walk through the history back from the origin's commit, which ends as
// soon as every one of `files` was met. A file never committed is in neither
// list. Merges do not count as changes.
DocsHistory docsLastChanged(const DocsTree::Origin& origin, const std::set<std::string>& files);

}  // namespace ckgit
