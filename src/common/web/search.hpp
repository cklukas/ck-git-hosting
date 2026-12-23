// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <string>
#include <vector>
#include "ckgit/web_repository.hpp"
namespace ckgit {
// The first `maximum` matches as a list with links to their lines.
std::string renderSearchMatches(const std::string& project, const std::string& ref, const std::string& query,
                                bool exact_case, const std::vector<SearchMatch>& matches, std::size_t maximum);
}
