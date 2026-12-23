// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_markdown.hpp"

#include "ckgit/docs_html.hpp"
#include "ckgit/markdown.hpp"
#include "docs_test_support.hpp"

using namespace docs_test;

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs markdown: " + message);
}

std::string written(std::string_view html) {
  return ckgit::docsMarkdownPage(html, [](const std::string& href) { return href == "a.html" ? "a.html.md" : href; });
}

// The Markdown version of a document, by way of the renderer.
std::string again(std::string_view source) {
  ckgit::LinkContext context;
  context.resolver = [](std::string_view target, bool, std::size_t) -> std::optional<std::string> { return std::string(target); };
  return written(ckgit::renderMarkdown(source, context));
}

void testElements() {
  for (const auto tag : ckgit::kHtmlVoidElements) {
    require(contains(written("<p>be<" + std::string(tag) + ">fore</p><p>after</p>"), "after\n"), "<" + std::string(tag) + "> needs no end tag");
    require(contains(written("<p>be<" + std::string(tag) + " />fore</p><p>after</p>"), "after\n"), "<" + std::string(tag) + " /> neither");
  }
  require(written("<p>Donau<wbr>dampf<br>schiff</p>") == "Donaudampf  \nschiff\n", "<wbr> is no text, <br> a line break");
  require(written("<p>x<sup>2</sup> H<sub>2</sub>O <kbd>F1</kbd> <mark>m</mark> <ins>i</ins> <small>s</small></p>") ==
              "x<sup>2</sup> H<sub>2</sub>O <kbd>F1</kbd> <mark>m</mark> <ins>i</ins> <small>s</small>\n",
          "elements Markdown has no form for keep their tags");
  require(written("<p><a href=\"a.html\">A</a> <a href=\"b.html\">B</a></p>") == "[A](<a.html.md>) [B](<b.html>)\n", "links go through the caller");
  require(written("<figure><img src=\"p.png\" alt=\"P\"><figcaption>Words</figcaption></figure>") == "![P](<p.png>)\n\nWords\n", "a figure and its caption");
  require(written("<p><custom>text</custom></p>") == "text\n", "an element without a Markdown form gives its text");
}

// Everything the renderer has a form for goes through, on one page.
void testEveryConstruct() {
  const std::string source =
      "# One\n\nText with **bold**, *soft*, ~~gone~~, `code`, a [link](a.html), ![pic](p.png), <kbd>K</kbd>, a<wbr>b, a<br>b and $x^2$.[^n]\n\n"
      "[^n]: The note.\n\n> quote\n\n> [!WARNING]\n> careful\n\n- [x] done\n- [ ] open\n\n3. three\n4. four\n\n"
      "| a | b |\n|---|--:|\n| 1<wbr>2 | `x|y` |\n\nTerm\n: Meaning\n\n---\n\n"
      "```cpp {1} title=\"t.cpp\" :line-numbers\nint x;\n```\n\n"
      "::: details More\nhidden\n:::\n\n::: danger\nhot\n:::\n\n::: code-group\n\n```sh [one]\na\n```\n\n```sh [two]\nb\n```\n\n:::\n\n"
      "::: tabs\n== First\n1\n== Second\n2\n:::\n\n$$\ny\n$$\n\n<details>\n<summary>S</summary>\n\nbody\n\n</details>\n";
  const auto text = again(source);
  for (const auto* expected : {"# One", "**bold**", "*soft*", "~~gone~~", "`code`", "[link](<a.html.md>)", "![pic](<p.png>)", "<kbd>K</kbd>", "ab",
                               "a  \nb", "$x^2$", "[^1]", "The note.", "> quote", "> [!WARNING]\n> careful", "- [x] done", "- [ ] open", "3. three",
                               "| 12 | `x\\|y` |", "Term\n: Meaning", "---", "**t.cpp**", "```cpp\nint x;\n```", "**More**", "> [!CAUTION]", "**one**", "**two**",
                               "**First**", "$$\ny\n$$", "**S**", "body"}) {
    require(contains(text, expected), std::string("the page keeps '") + expected + "': " + text);
  }
  require(contains(text, "careful\n\n- [x]") && contains(text, "open\n\n3. three"), "a list does not run into what stands before it: " + text);
  require(again("- a\n  - b\n    3. c\n- d\n") == "- a\n  - b\n\n    3. c\n- d\n", "lists inside lists: " + again("- a\n  - b\n    3. c\n- d\n"));
}

void testSizes() {
  std::string table = "| a | b |\n|---|---|\n";
  for (int row = 0; row < 12000; ++row) table += "| r" + std::to_string(row) + " | x |\n";
  const auto text = again(table);
  require(occurrences(text, "\n") == 12002 && contains(text, "| r11999 | x |"), "a table may have as many rows as a page can hold");
  std::string deep, end;
  for (int level = 0; level < 600; ++level) {
    deep += "<div>";
    end += "</div>";
  }
  require(contains(errorOf([&] { written(deep + "x" + end); }), "nested too deeply"), "recursion has a bound");
  require(contains(errorOf([&] { written("<p>a"); }), "<p> is never closed") && contains(errorOf([&] { written("<p>a</b></p>"); }), "</b> closes <p>") &&
              contains(errorOf([&] { written("a</b>"); }), "</b> closes nothing"),
          "a fragment that is not well formed says how");
}

// A site with the elements that once stopped it, and an error that names its page.
void testSite() {
  Scratch scratch;
  const auto root = scratch.root / "work";
  write(root / "docs/README.md", "# Home\n\nLong<wbr>name.\n");
  const auto built = build(root, scratch.root / "site");
  require(built.warnings.empty() && contains(slurp(scratch.root / "site/index.html.md"), "Longname."), "a page with <wbr> is built");
}

}  // namespace

void testDocsMarkdownVersion() {
  testElements();
  testEveryConstruct();
  testSizes();
  testSite();
}
