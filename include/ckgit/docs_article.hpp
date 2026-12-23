// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/markdown.hpp"

namespace ckgit {

// What a rendered article says, for whatever lists, searches or summarizes
// pages: read from the renderer's own fragment, so it follows the same
// parsing as the page itself.

// The text a reader sees, on one line: tags gone, entities decoded, runs of
// white space one space, an image by its alternative text. Decoration (a code
// line's number, a footnote's mark) and a formula's TeX source are left out.
std::string docsArticleText(std::string_view html);

// The article cut at its own headings (`outline`, from renderMarkdown). The
// first section is what stands above the first heading, with an empty heading
// and anchor, present even when it is empty. A heading inside a quote or a
// list item starts no section; its words belong to the one around it.
struct DocsArticleSection {
  std::string heading;
  std::string anchor;
  std::string text;
};
std::vector<DocsArticleSection> docsArticleSections(std::string_view html, const std::vector<MarkdownHeading>& outline);

// The opening of a page's text, for a list that has no description of it: the
// first sentence, at most `maximum_bytes` long and never cut inside a
// character.
std::string docsArticleLead(const std::vector<DocsArticleSection>& sections, std::size_t maximum_bytes);

// Every `id` in the article: what a `#fragment` can name.
std::set<std::string> docsArticleAnchors(std::string_view html);

}  // namespace ckgit
