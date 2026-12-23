// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_article.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "ckgit/docs_html.hpp"
#include "ckgit/text.hpp"

namespace ckgit {
namespace {

using docs::htmlAttribute;
using docs::unescapeHtml;

// Elements that join their text to its neighbours: "<a>x</a>." reads "x.",
// and a word with a <wbr> in it is still one word. Every other tag separates.
constexpr std::array<std::string_view, 27> kInline{"a",    "abbr", "b",  "code",   "del",  "em",    "i",    "ins",  "kbd",
                                                   "mark", "s",    "small", "span", "strong", "sub", "sup", "time", "u",
                                                   "wbr",  "mi",   "mn", "mo",     "mtext", "mrow", "math", "semantics", "font"};

// Elements that are no part of the text, by the beginning of their tag.
struct Skipped {
  std::string_view opening, closing;
};
constexpr std::array<Skipped, 5> kSkipped{{{"<sup class=\"footnote-ref\"", "</sup>"},
                                           {"<a class=\"footnote-backref\"", "</a>"},
                                           {"<annotation", "</annotation>"},
                                           {"<span class=\"line-number\"", "</span>"},
                                           {"<svg", "</svg>"}}};

struct HeadingMark {
  std::size_t begin = 0;        // where its opening tag starts
  std::size_t content_end = 0;  // just past its closing tag
  const MarkdownHeading* heading = nullptr;
};

std::vector<HeadingMark> headingMarks(std::string_view html, const std::vector<MarkdownHeading>& outline) {
  std::vector<HeadingMark> marks;
  // The outline is in document order, so its ids are found one after another.
  std::size_t next = 0;
  for (std::size_t at = html.find("<h"); at != std::string_view::npos && next < outline.size(); at = html.find("<h", at)) {
    if (at + 2 >= html.size() || html[at + 2] < '1' || html[at + 2] > '6') {
      at += 2;
      continue;
    }
    const auto tag_end = html.find('>', at);
    if (tag_end == std::string_view::npos) break;
    if (htmlAttribute(html.substr(at, tag_end + 1 - at), "id") != outline[next].id) {
      at = tag_end + 1;
      continue;
    }
    const std::string closing = std::string("</h") + html[at + 2] + ">";
    const auto end = html.find(closing, tag_end + 1);
    const auto content_end = end == std::string_view::npos ? tag_end + 1 : end + closing.size();
    marks.push_back({at, content_end, &outline[next++]});
    at = content_end;
  }
  return marks;
}

}  // namespace

std::string docsArticleText(std::string_view html) {
  std::string raw;
  raw.reserve(html.size());
  for (std::size_t at = 0; at < html.size();) {
    if (html[at] != '<') {
      const auto next = std::min(html.find('<', at), html.size());
      raw.append(html.substr(at, next - at));
      at = next;
      continue;
    }
    const auto close = html.find('>', at);
    if (close == std::string_view::npos) break;
    const auto tag = html.substr(at, close + 1 - at);
    const auto skipped = std::find_if(kSkipped.begin(), kSkipped.end(), [&](const Skipped& one) { return tag.starts_with(one.opening); });
    if (skipped != kSkipped.end()) {
      const auto stop = html.find(skipped->closing, close);
      at = stop == std::string_view::npos ? html.size() : stop + skipped->closing.size();
      continue;
    }
    auto name = tag.substr(tag.size() > 1 && tag[1] == '/' ? 2 : 1);
    name = name.substr(0, name.find_first_of(" >/"));
    if (name == "img") {
      raw += ' ' + docs::escapeHtml(htmlAttribute(tag, "alt")) + ' ';
    } else if (std::find(kInline.begin(), kInline.end(), name) == kInline.end()) {
      raw += ' ';
    }
    at = close + 1;
  }
  const std::string text = unescapeHtml(raw);
  std::string collapsed;
  collapsed.reserve(text.size());
  for (const char byte : text) {
    if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r') {
      if (!collapsed.empty() && collapsed.back() != ' ') collapsed += ' ';
    } else {
      collapsed += byte;
    }
  }
  while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
  return collapsed;
}

std::vector<DocsArticleSection> docsArticleSections(std::string_view html, const std::vector<MarkdownHeading>& outline) {
  const auto marks = headingMarks(html, outline);
  std::vector<DocsArticleSection> sections;
  sections.push_back({{}, {}, docsArticleText(html.substr(0, marks.empty() ? html.size() : marks.front().begin))});
  for (std::size_t index = 0; index < marks.size(); ++index) {
    const auto end = index + 1 < marks.size() ? marks[index + 1].begin : html.size();
    sections.push_back({marks[index].heading->text, marks[index].heading->id,
                        docsArticleText(html.substr(marks[index].content_end, end - marks[index].content_end))});
  }
  return sections;
}

std::string docsArticleLead(const std::vector<DocsArticleSection>& sections, std::size_t maximum_bytes) {
  for (const auto& section : sections) {
    if (section.text.empty()) continue;
    const auto text = utf8Prefix(section.text, maximum_bytes);
    const auto stop = text.find(". ");
    return std::string(stop == std::string_view::npos ? text : text.substr(0, stop + 1));
  }
  return {};
}

std::set<std::string> docsArticleAnchors(std::string_view html) {
  std::set<std::string> anchors;
  constexpr std::string_view kId = " id=\"";
  for (auto at = html.find(kId); at != std::string_view::npos; at = html.find(kId, at)) {
    at += kId.size();
    const auto end = html.find('"', at);
    if (end == std::string_view::npos) break;
    anchors.insert(unescapeHtml(html.substr(at, end - at)));
  }
  return anchors;
}

}  // namespace ckgit
