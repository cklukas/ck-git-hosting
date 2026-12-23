// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Where links lead -- between languages, into places of other pages, from the
// portal's own page -- and what a page is called and listed as.

#include "docs_test_support.hpp"

using namespace docs_test;

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs links: " + message);
}

// The page's own text, without the menus around it.
std::string article(const fs::path& page) {
  const auto html = slurp(page);
  const auto begin = html.find("<article");
  const auto end = html.find("</article>");
  if (begin == std::string::npos || end == std::string::npos) throw std::runtime_error("docs links: no article in " + page.string());
  return html.substr(begin, end - begin);
}

void testTranslations() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Manual\n  lang: en\n  url: https://example.org/\nsearch: true\n"
                             "i18n:\n  locales:\n    - lang: de\n      source: docs/de\n");
  write(root / "README.md", "# Manual\n\n[Guide](docs/guide.md), [deutsche Anleitung](docs/de/guide.md#erste-schritte), [Start](docs/de/README.md).\n");
  write(root / "docs/guide.md", "# Guide\n\n## First steps\n\n[Home](../README.md) and [only](only.md).\n");
  // Not translated: shown among the German pages as it is.
  write(root / "docs/only.md", "# Only here\n\n[Home](../README.md#manual), [guide](guide.md), [its steps](guide.md#first-steps), [German](de/guide.md).\n");
  write(root / "docs/de/README.md", "# Handbuch\n\n[Anleitung](guide.md), [English](../../README.md), [nur hier](../only.md).\n");
  write(root / "docs/de/guide.md", "# Anleitung\n\n## Erste Schritte\n\n[Start](README.md), [English guide](../guide.md#first-steps).\n");
  const auto out = scratch.root / "site";
  const auto built = build(root, out);
  require(built.report.broken_links.empty(), "no link is broken:\n" + joined(built.report.broken_links));

  const auto home = article(out / "index.html");
  require(contains(home, "href=\"guide.html\"") && contains(home, "href=\"de/guide.html#erste-schritte\"") &&
              contains(home, "href=\"de/index.html\""),
          "a page links to its own language and, by hand, to another: " + home);
  const auto german = article(out / "de/index.html");
  require(contains(german, "href=\"guide.html\"") && contains(german, "href=\"../index.html\""),
          "a translated page links to its translation and to the original it names: " + german);
  // The original of a page that has no translation is its stand-in here.
  require(contains(german, "only.html\""), "an untranslated page can be linked from a translation: " + german);
  require(contains(article(out / "de/guide.html"), "href=\"../guide.html#first-steps\""), "and the original's places as well");

  // A stand-in stays among the pages of its language, the home page included.
  fs::path stand_in;
  for (const auto& entry : fs::recursive_directory_iterator(out / "de")) {
    if (entry.path().filename() == "only.html") stand_in = entry.path();
  }
  require(!stand_in.empty(), "the untranslated page is among the German ones");
  const auto shown = article(stand_in);
  require(contains(shown, "index.html") && !contains(shown, "../index.html") && contains(shown, "guide.html"),
          "an untranslated page's links stay in the language: " + shown);
  // Its fragments name the original's places, which a translation need not have.
  require(built.report.broken_anchors.empty(), "a stand-in's fragments are the original's affair:\n" + joined(built.report.broken_anchors));
}

void testFragments() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Manual\n  lang: en\ni18n:\n  locales:\n    - lang: de\n      source: docs/de\n");
  write(root / "README.md", "# Manual\n\nText.\n\n[a](docs/guide.md#none) and\n[b](docs/guide.md#none), [c](docs/guide.md#steps).\n\n"
                            "[self](#manual) [top](#top) [text](docs/guide.md#:~:text=word)\n\n[here](#nowhere)\n\n[de](docs/de/guide.md#steps)\n");
  write(root / "docs/guide.md", "---\ntitle: Guide\n---\n\n# Guide\n\n## Steps\n\n<!--@include: ../parts/note.txt-->\n\n[^1]\n\n[^1]: A note.\n");
  write(root / "parts/note.txt", "[bad](#in-an-include)\n");
  write(root / "docs/de/guide.md", "# Anleitung\n\n## Schritte\n\n[x](#steps)\n");
  const auto report = build(root, scratch.root / "site").report;
  const auto findings = joined(report.broken_anchors);
  require(report.broken_links.empty(), "the pages exist: " + joined(report.broken_links));
  require(contains(findings, "README.md:5: '#none' names no heading on docs/guide.md (2 links; also line 6)\n"), "the first line of several: " + findings);
  require(contains(findings, "README.md:10: '#nowhere' names no heading on README.md\n"), "a page's own places: " + findings);
  require(contains(findings, "README.md:12: '#steps' names no heading on docs/de/guide.md\n"), "places in another language: " + findings);
  require(contains(findings, "docs/guide.md:9: '#in-an-include' names no heading on docs/guide.md\n"), "a link from an include: " + findings);
  require(contains(findings, "docs/de/guide.md:5: '#steps' names no heading on docs/de/guide.md\n"), "translations are checked: " + findings);
  require(report.broken_anchors.size() == 5, "nothing else: " + findings);
}

void testBannerLinks() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Manual\n");
  write(root / "README.md", "---\nlayout: home\nhero:\n  text: Welcome\n  actions:\n    - text: Go\n      link: docs/guide.md#steps\n"
                            "    - text: Lost\n      link: docs/guide.md#none\n    - text: Gone\n      link: docs/gone.md\n---\n\nText.\n");
  write(root / "docs/guide.md", "# Guide\n\n## Steps\n");
  const auto report = build(root, scratch.root / "site").report;
  require(contains(slurp(scratch.root / "site/index.html"), "href=\"guide.html#steps\""), "a banner links to a place");
  require(report.broken_anchors == std::vector<std::string>{"README.md: '#none' names no heading on docs/guide.md"},
          "a banner's fragment is checked: " + joined(report.broken_anchors));
  require(contains(joined(report.broken_links), "README.md: link target 'docs/gone.md'"), "and its target: " + joined(report.broken_links));
}

std::string titleOf(const std::string& content) {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Manual\n");
  write(root / "README.md", "# Manual\n");
  write(root / "docs/some-page.md", content);
  const auto model = ckgit::loadDocsSite(root, ckgit::readDocsConfig(root), nullptr);
  for (const auto& page : model.pages) {
    if (page.source == "docs/some-page.md") return page.title;
  }
  return "(no page)";
}

void testTitles() {
  for (const auto& [content, title] : std::vector<std::pair<std::string, std::string>>{
           {"# The title\n", "The title"},
           {"Intro.\n\n# Later\n\n# Second\n", "Later"},
           {"```sh\n# a comment\nmake\n```\n\n# After the code\n", "After the code"},
           {"~~~~\n# a\n~~~\n# b\n~~~~\n\n# After tildes\n", "After tildes"},
           {"    # indented code\n\n# Real\n", "Real"},
           {"<!--\n# hidden\n-->\n\n# Shown\n", "Shown"},
           {"Underlined\n==========\n\n# Second\n", "Underlined"},
           {"> # Quoted\n\n# Said\n", "Said"},
           {"# With `code`, *stress* &amp; more\n", "With code, stress & more"},
           {"---\ntitle: Given\n---\n\n# Written\n", "Given"}}) {
    const auto found = titleOf(content);
    require(found == title, "the title of\n" + content + "is '" + title + "', not '" + found + "'");
  }
  require(titleOf("```\n# only in code\n```\n") != "only in code", "a comment in code never names a page");
}

void testFrontMatterTitle() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Manual\n");
  write(root / "README.md", "# Manual\n");
  write(root / "docs/bare.md", "---\ntitle: Only <here>\nauthor: Someone\n---\n\nText.\n\n## Part\n");
  write(root / "docs/both.md", "---\ntitle: Short\n---\n\n# The long title\n\nText.\n");
  write(root / "docs/late.md", "---\ntitle: Short\n---\n\nText first.\n\n# Then the title\n");
  const auto out = scratch.root / "site";
  build(root, out);
  const auto bare = article(out / "bare.html");
  require(occurrences(bare, "<h1") == 1 && contains(bare, "Only &lt;here&gt;</h1>"), "a title only in front matter is shown: " + bare);
  require(bare.find("</h1>") < bare.find("class=\"byline\"") && bare.find("class=\"byline\"") < bare.find("Text."), "above the byline");
  require(contains(slurp(out / "bare.html.md"), "# Only <here>") || contains(slurp(out / "bare.html.md"), "# Only \\<here"),
          "and in the Markdown version: " + slurp(out / "bare.html.md"));
  require(occurrences(article(out / "both.html"), "<h1") == 1 && occurrences(article(out / "late.html"), "<h1") == 1,
          "a page with a heading of its own keeps just that");
}

void testUnlisted() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Manual\n  url: https://example.org/\nsearch: true\n");
  write(root / "README.md", "# Manual\n\n[hidden](docs/hidden.md)\n");
  write(root / "docs/guide.md", "---\ntags: [shared]\n---\n\n# Guide\n");
  write(root / "docs/hidden.md", "---\nunlisted: true\ntags: [shared, secretive]\ndescription: Quietly there.\n---\n\n# Hidden\n\nUnusualword.\n");
  write(root / "docs/apart.md", "---\nnav_exclude: true\n---\n\n# Apart\n");
  const auto out = scratch.root / "site";
  const auto built = build(root, out);
  require(built.report.broken_links.empty(), "an unlisted page can be linked");
  const auto hidden = slurp(out / "hidden.html");
  require(contains(hidden, "<meta name=\"robots\" content=\"noindex\">"), "it asks search engines not to list it");
  require(!contains(slurp(out / "apart.html"), "noindex") && contains(slurp(out / "sitemap.xml"), "apart.html"),
          "a page that is only out of the menus is listed");
  for (const auto* listing : {"sitemap.xml", "llms.txt", "guide.html", "tags/index.html", "tags/shared.html"}) {
    if (!fs::exists(out / listing)) continue;
    require(!contains(slurp(out / listing), "hidden.html"), std::string("it is not listed in ") + listing);
  }
  require(contains(slurp(out / "site-index.html"), "hidden.html"), "but the site index, which has every page, has it");
  require(!contains(slurp(out / "tags/index.html"), "secretive"), "a tag only it carries is not listed either");
  std::string index;
  for (const auto& entry : fs::recursive_directory_iterator(out / "_ckdocs-search")) {
    if (entry.is_regular_file()) index += slurp(entry.path());
  }
  require(!contains(index, "nusualword"), "the search leaves it out");
  require(fs::exists(out / "hidden.html.md"), "its Markdown version is there for whoever has the address");
}

void testPortalIntro() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Portal\nhome: portal/welcome.md\nsites:\n  - id: one\n    config: one.yml\n    title: One\n");
  write(root / "one.yml", "version: 1\nsite:\n  title: One\nexclude: [portal]\n");
  write(root / "README.md", "# One\n\n## Part\n");
  write(root / "parts/note.txt", "From *another* file.\n");
  write(root / "portal/welcome.md", "Hello.\n\n<!--@include: ../parts/note.txt-->\n\n<!--@include: ../parts/missing.txt-->\n\n"
                                    "```mermaid\nflowchart LR\nA-->B\n```\n\n```mermaid\nnonsense\n```\n\n$\\frac{1$\n\n[a](/one/index.html#part) [b](/one/index.html#none)\n");
  ckgit::DocsBuildOptions options;
  options.mermaid_renderer = [](std::string_view source) {
    if (ckgit::docsPatternMatches("nonsense*", source)) throw std::runtime_error("line 1: no diagram");
    return ckgit::DocsDiagram{"<svg xmlns=\"http://www.w3.org/2000/svg\"/>", "<svg xmlns=\"http://www.w3.org/2000/svg\"/>", "A chart", {}};
  };
  const auto out = scratch.root / "site";
  const auto built = build(root, out, options);
  const auto welcome = article(out / "index.html");
  require(contains(welcome, "From <em>another</em> file."), "the portal's intro has includes: " + welcome);
  require(contains(welcome, "class=\"mermaid\"") && contains(welcome, "alt=\"A chart\""), "and diagrams: " + welcome);
  require(contains(slurp(out / "index.html.md"), "A-->B"), "which its Markdown version keeps as their source");
  const auto broken = joined(built.report.broken_links);
  const auto warnings = joined(built.report.warnings);
  require(contains(broken, "portal/welcome.md:5: include '../parts/missing.txt'"), "a missing include is reported: " + broken);
  require(contains(warnings, "portal/welcome.md: Mermaid diagram 2: line 1: no diagram"), "a diagram that fails is reported: " + warnings);
  require(contains(warnings, "portal/welcome.md:16: "), "and a formula, with its line: " + warnings);
  require(joined(built.report.broken_anchors) == "portal/welcome.md:18: '#none' names no heading on README.md\n",
          "a fragment into a site is checked: " + joined(built.report.broken_anchors));
}

// Markdown that is no page of the site stays out of it, however a link to it
// is written, unless the configuration publishes the file.
void testMarkdownThatIsNoPage() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const std::string config = "version: 1\nsite:\n  title: Manual\nexclude: [internal, public/kept.md]\n";
  write(root / "ckdocs.yml", config);
  write(root / "docs/README.md",
        "# Manual\n\n[a](internal/notes.md) [b](/docs/internal/notes.md) ![c](/docs/internal/notes.md)\n"
        "[d](../CHANGELOG.md) [e](/CHANGELOG.md)\n[f](_part.md) [g](/docs/_part.md)\n[h](/kept.md)\n[i](/seen.md)\n[j](/docs/gone.md)\n"
        "[k](/docs/internal/plan.txt)\n");
  write(root / "docs/internal/notes.md", "PRIVATE\n");
  write(root / "docs/internal/plan.txt", "A plan.\n");
  write(root / "CHANGELOG.md", "PRIVATE\n");
  write(root / "docs/_part.md", "PRIVATE\n");
  write(root / "docs/public/kept.md", "PRIVATE\n");
  write(root / "docs/public/seen.md", "# Seen\n");
  const auto out = scratch.root / "site";
  const auto built = build(root, out);
  const std::string excluded = " is not a page of this site: exclude in ckdocs.yml names it";
  const std::string expected = "docs/README.md:3: link target 'internal/notes.md'" + excluded +
                               "\ndocs/README.md:3: link target '/docs/internal/notes.md'" + excluded +
                               "\ndocs/README.md:3: image target '/docs/internal/notes.md'" + excluded +
                               "\ndocs/README.md:4: link target '../CHANGELOG.md' is not a page of this site"
                               "\ndocs/README.md:4: link target '/CHANGELOG.md' is not a page of this site"
                               "\ndocs/README.md:5: link target '_part.md' is not a page of this site"
                               "\ndocs/README.md:5: link target '/docs/_part.md' is not a page of this site"
                               "\ndocs/README.md:6: link target '/kept.md'" + excluded +
                               "\ndocs/README.md:8: link target '/docs/gone.md' is not a page of this site\n";
  require(joined(built.report.broken_links) == expected, "every such link is reported:\n" + joined(built.report.broken_links));
  for (const auto& entry : fs::recursive_directory_iterator(out)) {
    require(!entry.is_regular_file() || !contains(slurp(entry.path()), "PRIVATE"), "nothing of them is in the output: " + entry.path().string());
  }
  const auto page = article(out / "index.html");
  require(contains(page, "href=\"public/seen.html\""), "a page among the static files is linked as the page it is: " + page);
  require(contains(page, "href=\"internal/plan.txt\"") && fs::exists(out / "internal/plan.txt"), "exclude speaks of pages only: " + page);

  // Named under publish, the file itself is on the site and can be linked.
  write(root / "ckdocs.yml", config + "publish: [docs/internal/notes.md, CHANGELOG.md]\n");
  const auto published = build(root, out, {.clean = true});
  const auto findings = joined(published.report.broken_links);
  const auto linked = article(out / "index.html");
  require(!contains(findings, "notes.md") && !contains(findings, "CHANGELOG.md") && contains(findings, "'/kept.md'"), "what is published is no finding: " + findings);
  require(occurrences(linked, "href=\"internal/notes.md\"") == 2 && occurrences(linked, "href=\"CHANGELOG.md\"") == 2 &&
              slurp(out / "internal/notes.md") == "PRIVATE\n",
          "both ways to write the link lead to it: " + linked);
}

// The pages of a portal and of its sites give their script the same texts.
void testScriptLabels() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Portal\n  lang: de\n  url: https://example.org/\nui:\n  diagram_zoom_in: Näher \"heran\"\n"
                             "sites:\n  - id: one\n    config: one.yml\n    title: One\n");
  write(root / "one.yml", "version: 1\nsite:\n  title: One\n  lang: de\nui:\n  diagram_zoom_in: Näher \"heran\"\n");
  write(root / "README.md", "# One\n");
  const auto out = scratch.root / "site";
  build(root, out);
  const auto labels = [&](const std::string& page) {
    const auto html = slurp(out / page);
    const auto body = html.find("<body");
    const auto begin = html.find(" data-", body);
    return html.substr(begin, html.find('>', body) - begin);
  };
  const auto expected = labels("one/index.html");
  require(contains(expected, "data-diagram-zoom-in=\"Näher &quot;heran&quot;\"") && occurrences(expected, " data-") == 7, "a page has them all: " + expected);
  for (const auto* page : {"index.html", "404.html"}) require(labels(page) == expected, std::string(page) + " has: " + labels(page));
}

}  // namespace

void testDocsLinks() {
  runEach({testMarkdownThatIsNoPage, testScriptLabels, testTranslations, testFragments, testBannerLinks, testTitles, testFrontMatterTitle, testUnlisted, testPortalIntro});
}
