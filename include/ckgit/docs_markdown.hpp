// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace ckgit {

// The Markdown version of a page (`<page>.html.md`), written from the
// renderer's own article fragment, never from the site shell: both views of a
// page then follow the same parsing and the same link resolution.
//
// Every element the renderer can write is understood; one without a Markdown
// form gives its text. There is no limit of its own: the fragment is bounded
// by the renderer, a generated list by the number of pages. `link` maps a
// link's target to the one the Markdown version should name. Throws
// std::runtime_error, without naming the page, when `html` is no well-formed
// fragment.
std::string docsMarkdownPage(std::string_view html, const std::function<std::string(const std::string& href)>& link);

// Text and a link target with the characters Markdown would interpret escaped.
std::string docsMarkdownText(std::string_view text, bool in_cell = false);
std::string docsMarkdownDestination(std::string_view href);

}  // namespace ckgit
