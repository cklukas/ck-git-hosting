// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_search.hpp"

#include <set>

#include "docs_test_support.hpp"
#include "ckgit/text.hpp"

namespace docs_test {
namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs search: " + message);
}

// The words of `text`, forms of one joined by `/`.
std::string words(std::string_view text) {
  std::string out;
  for (const auto& forms : ckgit::docsSearchWords(text)) {
    out += out.empty() ? "" : " ";
    for (std::size_t index = 0; index < forms.size(); ++index) out += (index > 0 ? "/" : "") + forms[index];
  }
  return out;
}

void testWords() {
  const auto same = [](std::string_view text, std::string_view expected) {
    require(words(text) == expected, "'" + std::string(text) + "' is '" + words(text) + "', not '" + std::string(expected) + "'");
  };
  same("Install the server, then (re)start it.", "install the server then re start it");
  same("don't re-use site.url", "don t re use site url");
  // An identifier is found whole and by each of its parts.
  same("readTreeFile", "readtreefile/read/tree/file");
  same("max_item_count __init__", "max_item_count/max/item/count __init__/init");
  same("HTTPServer parseHTML2 sha256", "httpserver/http/server parsehtml2/parse/html sha256/sha/256");
  same("C++ C# F#7 C++x a+b", "c++/c c#/c f 7 c x a b");
  // One form for each way to write a letter.
  same("\u00dcbersicht Stra\u00dfe \u0141\u00f3d\u017a \u00c6on", "ubersicht strasse lodz aeon");
  same("e\u0301le\u0300ve Donau\u00addampf", "eleve donaudampf");
  same("\u042d\u043b\u044c\u0444 \u0401\u043b\u043a\u0430", "\u044d\u043b\u044c\u0444 \u0435\u043b\u043a\u0430");
  same("\u0395\u03af\u03bd\u03b1\u03b9 \u03bb\u03cc\u03b3\u03bf\u03c2", "\u03b5\u03b9\u03bd\u03b1\u03b9 \u03bb\u03bf\u03b3\u03bf\u03c3");
  same("\uff21\uff22\uff11", "ab1");
  same("\u201cquoted\u201d \u2013 dash\u2026 \u20ac5", "quoted dash 5");
  // Scripts without spaces: every two characters, and the last one.
  same("\u6771\u4eac\u90fd\u3002", "\u6771\u4eac \u4eac\u90fd \u90fd");
  same("Git\u306e\u4f7f", "git \u306e\u4f7f \u4f7f");
  same("", "");
  same("... --- ***", "");
  const auto lengthy = ckgit::docsSearchWords(std::string(200, 'x'));
  require(lengthy.size() == 1 && lengthy[0][0].size() == ckgit::kMaximumDocsSearchWordChars, "a very long word is cut");
}

ckgit::DocsSearchPage page(const std::string& title, const std::string& url, const std::string& text) {
  ckgit::DocsSearchPage result;
  result.title = title;
  result.url = url;
  result.sections = {{"", "", text}};
  return result;
}

void testFiles() {
  ckgit::DocsSearchIndex index;
  auto first = page("Alpha", "alpha.html", "");
  first.description = "About \"it\"";
  first.tags = {"net", "\u00dcber"};
  first.sections.push_back({"Alpha", "alpha", "One two."});
  first.sections.push_back({"Details", "details", "Two\u2028three."});
  index.add(first);
  index.add(page("Beta", "beta.html", "two two two"));
  const auto files = index.files();
  require(files.size() == 4 && files.front().first == "_ckdocs-search/index.js", "the contents, one part of words, the list of words, one of pages");
  std::string all;
  std::set<std::string> names;
  for (const auto& [name, content] : files) {
    names.insert(name);
    all += content;
    require(content.starts_with("ckdocsSearch([\"") && content.ends_with("])\n"), name + " is a script with one call");
    require(ckgit::isValidUtf8(content), name + " is UTF-8");
    require(content.find("\u2028") == std::string::npos, name + " holds no line separator, which old engines refuse");
  }
  require(names.size() == files.size(), "no name twice");
  require(contains(files.front().second, "\"sections\":[2,1]"), "two sections and one: a heading that repeats the title is none: " + files.front().second);
  require(contains(all, "[\"Alpha\",\"alpha.html\",\"About \\\"it\\\"\",[\"net\",\"\u00dcber\"],[[\"\",\"\",\"One two.\"],[\"details\",\"Details\",\"Two\\u2028three.\"]]]"),
          "a page's entry: " + all);
  // "two" stands in all three sections, most often in the last.
  require(contains(all, "two "), "a word with its places: " + all);

  // The same pages make the same files; another page changes the directory
  // the parts lie in, so that a cached part never meets another build's.
  ckgit::DocsSearchIndex again;
  again.add(first);
  again.add(page("Beta", "beta.html", "two two two"));
  require(again.files() == files, "the index depends on the pages alone");
  ckgit::DocsSearchIndex other;
  other.add(first);
  other.add(page("Beta", "beta.html", "two two four"));
  require(other.files()[1].first != files[1].first, "other pages, another directory");

  const auto nothing = ckgit::DocsSearchIndex{}.files();
  require(!nothing.empty() && contains(nothing.front().second, "\"sections\":[]"), "a site without a page to find has an empty index");
}

void testParts() {
  // A large site: every part stays small, and none is lost.
  ckgit::DocsSearchIndex index;
  for (int number = 0; number < 1500; ++number) {
    std::string text;
    for (int word = 0; word < 60; ++word) text += "word" + std::to_string((number * 61 + word * 7919) % 20000) + "x ";
    index.add(page("Page " + std::to_string(number), "page-" + std::to_string(number) + ".html", text));
  }
  std::size_t words = 0, pages = 0;
  for (const auto& [name, content] : index.files()) {
    const auto base = name.substr(name.rfind('/') + 1);
    if (base[0] == 't') ++words;
    if (base[0] == 'd') ++pages;
    if (base[0] == 't' || base[0] == 'd') {
      require(content.size() < 2 * ckgit::kDocsSearchPartBytes, name + " is a small part: " + std::to_string(content.size()));
    }
  }
  require(words > 3 && pages > 3, "a large index is split: " + std::to_string(words) + " and " + std::to_string(pages));
}

void testArticle() {
  const std::vector<ckgit::MarkdownHeading> outline{{1, "one", "One"}, {2, "two-x", "Two & x"}};
  const auto sections = ckgit::docsArticleSections(
      "<p>Lead<sup class=\"footnote-ref\"><a href=\"#fn1\">1</a></sup>.</p><h1 id=\"one\">One</h1><p>a<wbr>b <code>c</code>d</p>"
      "<blockquote><h2 id=\"quoted\">Quoted</h2></blockquote><ul><li>x</li><li>y</li></ul><h2 id=\"two-x\">Two &amp; x</h2>"
      "<p><img src=\"a.png\" alt=\"A &quot;b&quot;\"> &lt;tag&gt;</p>",
      outline);
  require(sections.size() == 3 && sections[0].text == "Lead." && sections[0].anchor.empty(), "the text before the first heading");
  require(sections[1].heading == "One" && sections[1].anchor == "one" && sections[1].text == "ab cd Quoted x y",
          "a quoted heading starts no section, inline tags join and others separate: " + sections[1].text);
  require(sections[2].heading == "Two & x" && sections[2].text == "A \"b\" <tag>", "an image's text, and entities: " + sections[2].text);
  require(ckgit::docsArticleLead({{"", "", ""}, {"H", "h", "First. Second."}}, 200) == "First.", "the opening sentence");
  require(ckgit::docsArticleLead({{"", "", "\u00fc\u00fc\u00fc"}}, 5) == "\u00fc\u00fc", "never half a character");
  require(ckgit::docsArticleLead({}, 5).empty(), "no text, no opening");
  require(ckgit::docsArticleAnchors("<h2 id=\"a&amp;b\"><li id=\"fn1\">") == std::set<std::string>{"a&b", "fn1"}, "every id");
}

}  // namespace

}  // namespace docs_test

void testDocsSearch() {
  docs_test::testWords();
  docs_test::testArticle();
  docs_test::testFiles();
  docs_test::testParts();
}
