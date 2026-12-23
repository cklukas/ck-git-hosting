// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What a site makes of the Markdown rules that reach beyond one page: titles
// and drafts, checked links, and the Markdown copy of a page.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

#include "ckgit/docs_site.hpp"

namespace {

namespace fs = std::filesystem;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs Markdown: " + message);
}

bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

std::size_t count(const std::vector<std::string>& lines, std::string_view part) {
  return static_cast<std::size_t>(std::count_if(lines.begin(), lines.end(), [&](const std::string& line) { return contains(line, part); }));
}

std::string all(const std::vector<std::string>& lines) {
  std::string result;
  for (const auto& line : lines) result += "\n  " + line;
  return result;
}

void write(const fs::path& path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out << content;
  require(bool(out), "write fixture " + path.string());
}

std::string slurp(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

// A directory beneath TMPDIR, removed when the fixture goes away.
class Scratch {
 public:
  Scratch() {
    const char* configured = std::getenv("TMPDIR");
    require(configured != nullptr && *configured != '\0', "TMPDIR must be explicitly selected");
    auto pattern = (fs::path(configured) / "ckdocs-markdown-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    require(mkdtemp(writable.data()) != nullptr, "could not create the fixture directory");
    root = writable.data();
  }
  ~Scratch() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  fs::path root;
};

void testSite() {
  const Scratch scratch;
  const fs::path& root = scratch.root;
  const std::string mark = "\xef\xbb\xbf";  // a byte order mark, as some editors write one
  write(root / "ckdocs.yml", mark + "version: 1\nsite:\n  title: Marked\nsource: docs\nllms: true\n");
  write(root / "docs/README.md", "Setext home\n===========\n\n[Page](page.md?v=2#part-one) [bad](page.md?v=2#nowhere) [call](tel:+4930)\n"
                                 "[run](javascript:x)\n\n![Plot](plot.png \"P\"){width=300 caption=\"The *plot*\"}\n\n"
                                 "| a |\n|---|\n| `x\\|y` `x\\\\|y` x\\|y |\n");
  write(root / "docs/plot.png", "\x89PNG");
  write(root / "docs/page.md", mark + "---\ndescription: D\n---\n<!-- # Not this -->\n\n# The page\n\nPart *one*\n---\n\nText.\n\n<!-- open\n\n# Lost\n");
  write(root / "docs/draft.md", mark + "---\ndraft: true\n---\n# Draft\n");
  write(root / "docs/marked.md", mark + "# Marked heading\n");
  const auto model = ckgit::loadDocsSite(root, ckgit::readDocsConfig(root), nullptr);
  require(model.config.title == "Marked", "a configuration file may start with a byte order mark");
  const auto title = [&](std::string_view source) -> std::string {
    for (const auto& page : model.pages) {
      if (page.source == source) return page.title;
    }
    return "(no page)";
  };
  require(title("docs/README.md") == "Setext home" && title("docs/page.md") == "The page" && title("docs/marked.md") == "Marked heading",
          "titles come from underlined headings too, never from a comment, and a byte order mark hides none");
  require(title("docs/draft.md") == "(no page)", "a draft stays one behind a byte order mark");
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, root / "site", ckgit::DocsBuildOptions{}, &report);
  const auto home = slurp(root / "site/index.html");
  require(contains(home, "href=\"page.html?v=2#part-one\"") && contains(home, "href=\"tel:+4930\""), "a query and a telephone link are kept");
  require(count(report.broken_anchors, "#part-one") == 0 && count(report.broken_anchors, "#nowhere") == 1,
          "a fragment is checked behind a query:" + all(report.broken_anchors));
  require(contains(home, "[run](javascript:x)") && count(report.warnings, "docs/README.md:5: link target 'javascript:x' has a scheme") == 1,
          "a refused link is reported with its page and line:" + all(report.warnings));
  require(contains(home, "<figure><img src=\"plot.png\" title=\"P\" alt=\"Plot\" width=\"300\" loading=\"lazy\"><figcaption>The <em>plot</em>"
                         "</figcaption></figure>") && fs::exists(root / "site/plot.png"),
          "a captioned image is a figure and its file is copied");
  const auto copy = slurp(root / "site/index.html.md");
  require(contains(copy, "![Plot](<plot.png>") && contains(copy, "\n\nThe *plot*\n") && contains(copy, "(<page.html.md?v=2#part-one>)"),
          "the page's Markdown copy has the image, its caption and links to other copies: " + copy);
  require(contains(copy, "\n| `x\\|y` `x\\\\|y` x\\|y |\n"), "a pipe in a cell is written so that it is read as one again: " + copy);
  require(count(report.warnings, "docs/page.md:13: the HTML comment that starts here is never closed") == 1,
          "a comment that hides the rest of a page is reported where it starts:" + all(report.warnings));
}

}  // namespace

void testMarkdownPages() { testSite(); }
