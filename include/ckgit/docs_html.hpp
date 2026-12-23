// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace ckgit {

// The elements of the HTML standard that have no content and no end tag. The
// Markdown renderer may write any of them; whoever reads its output back
// decides by this one list which tag opens an element.
inline constexpr std::array<std::string_view, 13> kHtmlVoidElements{
    "area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr"};

constexpr bool isHtmlVoidElement(std::string_view tag) {
  return std::find(kHtmlVoidElements.begin(), kHtmlVoidElements.end(), tag) != kHtmlVoidElements.end();
}

namespace docs {

inline std::string escapeHtml(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char byte : value) {
    switch (byte) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += byte;
    }
  }
  return out;
}

// The inverse for what escapeHtml (and the Markdown renderer) writes.
inline std::string unescapeHtml(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (std::size_t index = 0; index < value.size();) {
    if (value[index] == '&') {
      bool decoded = false;
      for (const auto& [entity, character] : {std::pair<std::string_view, char>{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'},
                                              {"&quot;", '"'}, {"&#39;", '\''}}) {
        if (!value.substr(index).starts_with(entity)) continue;
        out += character;
        index += entity.size();
        decoded = true;
        break;
      }
      if (decoded) continue;
    }
    out += value[index++];
  }
  return out;
}

// The value of ` key="..."` in a start tag, unescaped; empty without one.
inline std::string htmlAttribute(std::string_view opening, std::string_view key) {
  const std::string start = " " + std::string(key) + "=\"";
  const auto at = opening.find(start);
  if (at == std::string_view::npos) return {};
  const auto begin = at + start.size(), end = opening.find('"', begin);
  return end == std::string_view::npos ? std::string() : unescapeHtml(opening.substr(begin, end - begin));
}

inline bool htmlHasClass(std::string_view opening, std::string_view name) {
  const auto classes = htmlAttribute(opening, "class");
  for (std::size_t start = 0; start <= classes.size();) {
    const auto space = classes.find(' ', start);
    if (std::string_view(classes).substr(start, space == std::string::npos ? std::string::npos : space - start) == name) return true;
    if (space == std::string::npos) break;
    start = space + 1;
  }
  return false;
}

}  // namespace docs
}  // namespace ckgit
