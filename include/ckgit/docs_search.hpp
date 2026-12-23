// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/docs_article.hpp"

namespace ckgit {

// The full-text index of a site's search: static files that a script in the
// page reads part by part. Nothing of it is loaded before the search is used,
// and then only the parts a query needs, so a site of thousands of pages
// answers as fast as a small one.
//
//   _ckdocs-search/index.js        the table of contents of the parts, and
//                                  how characters are folded
//   _ckdocs-search/<id>/t<n>.js    words and where they occur, in order
//   _ckdocs-search/<id>/w.js       every word of the index, for a query that
//                                  names none of them exactly
//   _ckdocs-search/<id>/d<n>.js    the pages' titles, addresses and text
//
// <id> is a digest of the parts, so a reader's cache can never pair the parts
// of two builds. Every file is one call, `ckdocsSearch(["<name>",<data>])`: a
// page on a web server fetches it and reads the array as JSON, one opened as a
// file, where a script may fetch nothing, loads it as a script.
inline constexpr std::string_view kDocsSearchDirectory = "_ckdocs-search";
inline constexpr std::string_view kDocsSearchIndexFile = "_ckdocs-search/index.js";

inline constexpr std::size_t kDocsSearchPartBytes = 32 * 1024;  // a part ends with the entry that passes this
inline constexpr std::size_t kMaximumDocsSearchWordChars = 48;  // of a word, here and in the query alike

struct DocsSearchPage {
  std::string title;
  std::string url;  // relative to the site's root, percent-encoded
  std::string description;
  std::string author;
  std::vector<std::string> tags;
  std::vector<std::string> keywords;
  std::vector<DocsArticleSection> sections;  // from docsArticleSections
};

// A word of a text as the index holds it: folded to lower case without
// accents, the whole word first, then the parts of an identifier
// (`readTreeFile`, `max_item_count`). In a script written without spaces every
// two neighbouring characters are a word.
//
// The script in the page splits a query, and the text it shows, by the same
// rules (kDocsSearchScript); what depends on the character is written into the
// index, so there is one table of it and it is here.
std::vector<std::vector<std::string>> docsSearchWords(std::string_view text);

class DocsSearchIndex {
 public:
  void add(const DocsSearchPage& page);

  // The files, below the site's root, in a fixed order.
  std::vector<std::pair<std::string, std::string>> files() const;

 private:
  enum class Field : std::uint8_t { kText = 0, kAbout = 1, kHeading = 2, kTitle = 3 };
  struct Posting {
    std::uint32_t section = 0;
    Field field = Field::kText;
    std::uint8_t impact = 0;
  };

  void count(std::string_view text, Field field);
  void endSection();

  // In UTF-16 order, the order the script's string comparison has.
  std::map<std::u16string, std::vector<Posting>> words_;
  std::vector<std::size_t> sections_per_page_;
  std::vector<std::string> pages_;  // each as its JSON array
  std::set<char32_t> characters_;   // every character beyond ASCII that occurs
  std::uint32_t section_ = 0;
  struct Count {
    Field field = Field::kText;
    std::size_t times = 0;
  };
  std::map<std::u16string, Count> counts_;  // of the section being added
  std::size_t lengths_[4] = {0, 0, 0, 0};    // its fields' lengths in words
};

}  // namespace ckgit
