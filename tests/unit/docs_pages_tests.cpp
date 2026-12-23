// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What a site has around its pages: redirects, the page for a missing
// address, the way to the source and its last change, what a page says to
// whoever previews a link to it, links out of the site, and the menus of a
// large site.

#include <algorithm>
#include <set>

#include "docs_test_support.hpp"

using namespace docs_test;

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs pages: " + message);
}

const std::string kSite = "version: 1\nsite:\n  title: Manual\n";

// Builds into the same directory again and again.
Built rebuild(const fs::path& root, const fs::path& out, ckgit::DocsBuildOptions options = {}) {
  options.clean = true;
  return build(root, out, options);
}

std::string buildError(const fs::path& root, const fs::path& out) {
  return errorOf([&] { rebuild(root, out); });
}

void testRedirects() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "ckdocs.yml", kSite + "  url: https://example.org/manual/\nredirects:\n"
                             "  - from: guide/setup.html\n    to: docs/install.md#linux\n"
                             "  - from: old/chat/\n    to: https://chat.example.org/room?a=1&b=2\n");
  write(root / "README.md", "# Manual\n");
  write(root / "docs/install.md", "---\nredirect_from: [setup.md, /start, \"/Setup Guide.html\", install.md, /intro/README.md]\n---\n\n# Install\n\n## Linux\n");
  const auto built = rebuild(root, out);
  require(built.warnings.empty() && built.report.broken_anchors.empty(), "no findings: " + joined(built.warnings) + joined(built.report.broken_anchors));
  require(built.report.redirects_written == 6, "six old addresses: " + std::to_string(built.report.redirects_written));
  for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{{"guide/setup.html", "../install.html#linux"},
                                                                                 {"setup.html", "install.html"},
                                                                                 {"start.html", "install.html"},
                                                                                 {"Setup Guide.html", "install.html"},
                                                                                 {"intro/index.html", "../install.html"},
                                                                                 {"old/chat/index.html", "https://chat.example.org/room?a=1&amp;b=2"}}) {
    require(fs::exists(out / from), "written: " + from);
    const auto page = slurp(out / from);
    require(contains(page, "<meta http-equiv=\"refresh\" content=\"0; url=" + to + "\">") && contains(page, "<a href=\"" + to + "\">") &&
                contains(page, "content=\"noindex\""),
            from + " leads to " + to + ": " + page);
  }
  require(contains(slurp(out / "guide/setup.html"), "<link rel=\"canonical\" href=\"https://example.org/manual/install.html\">"),
          "a search engine learns the new address");
  require(contains(slurp(out / "guide/setup.html.md"), "](<../install.html.md#linux>)"), "and so does a reader of the Markdown: " + slurp(out / "guide/setup.html.md"));
  require(!contains(slurp(out / "sitemap.xml"), "setup") && !contains(slurp(out / "llms.txt"), "setup"), "old addresses are listed nowhere");

  // What a page's own list gets wrong is a warning, as for any front matter;
  // the page itself still stands.
  write(root / "docs/other.md", "---\nredirect_from:\n  - install.html\n  - /start.html\n  - ../../outside.html\n  - \"a?b\"\n  - _ckdocs-search/x.html\n---\n\n# Other\n");
  const auto warnings = joined(rebuild(root, out).warnings);
  require(contains(warnings, "docs/other.md: redirect_from 'install.html' is where 'docs/install.md' is written; ignored") &&
              contains(warnings, "docs/other.md: redirect_from '/start.html' already leads to 'docs/install.md'; ignored") &&
              contains(warnings, "redirect_from '../../outside.html' is not the path of a former page") &&
              contains(warnings, "redirect_from 'a?b' is not the path of a former page") &&
              contains(warnings, "redirect_from '_ckdocs-search/x.html' is not the path of a former page"),
          "unusable entries: " + warnings);
  fs::remove(root / "docs/other.md");

  // In the configuration they are errors.
  const auto fails = [&](const std::string& entry, const std::string& message) {
    write(root / "ckdocs.yml", kSite + "redirects:\n" + entry);
    const auto error = buildError(root, out);
    require(contains(error, message), "'" + message + "' for\n" + entry + "got: " + error);
  };
  fails("  - from: a.html\n    to: docs/gone.md\n", "redirects: 'a.html' leads to 'docs/gone.md', which is not a page of the site");
  fails("  - from: install.html\n    to: README.md\n", "redirects: 'install.html' is where 'docs/install.md' is written");
  fails("  - from: start.html\n    to: README.md\n", "redirects: 'start.html' is named twice");
  fails("  - from: a.html\n    to: README.md\n  - from: a.md\n    to: README.md\n", "redirects: 'a.html' is named twice");
  fails("  - from: a.html\n", "a redirect needs both 'from' and 'to'");
  fails("  - from: index.html\n    to: docs/install.md\n", "a redirect cannot start from 'index.html'");
  fails("  - from: ../a.html\n    to: README.md\n", "a redirect cannot start from '../a.html'");
  fails("  - from: a.html\n    to: javascript:alert(1)\n", "a redirect leads to 'javascript:alert(1)'");
  fails("  - from: a.html\n    to: README.md\n    when: now\n", "unknown key 'when'");
  // A place the target does not have is a finding of `check`.
  write(root / "ckdocs.yml", kSite + "redirects:\n  - from: a.html\n    to: docs/install.md#gone\n");
  require(joined(rebuild(root, out).report.broken_anchors) == "ckdocs.yml:5: '#gone' names no heading on docs/install.md\n",
          "a redirect's fragment is checked: " + joined(rebuild(root, out).report.broken_anchors));
  // A project whose own front matter has such a key keeps it.
  write(root / "ckdocs.yml", kSite + "front_matter:\n  foreign_keys: [redirect_from]\n");
  require(rebuild(root, out).report.redirects_written == 0, "a foreign key stays foreign");
}

void testRedirectsWithTranslations() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "ckdocs.yml", kSite + "  lang: en\nredirects:\n  - from: old.html\n    to: docs/guide.md#steps\n  - from: older.html\n    to: docs/only.md\n"
                                     "i18n:\n  locales:\n    - lang: de\n      source: docs/de\n");
  write(root / "README.md", "# Manual\n");
  write(root / "docs/guide.md", "# Guide\n\n## Steps\n");
  write(root / "docs/only.md", "---\nredirect_from: former.md\n---\n\n# Only\n");
  write(root / "docs/de/guide.md", "---\nredirect_from: anleitung.md\n---\n\n# Anleitung\n");
  const auto built = rebuild(root, out);
  require(built.warnings.empty() && built.report.broken_anchors.empty(),
          "a translation may name its headings otherwise: " + joined(built.warnings) + joined(built.report.broken_anchors));
  require(contains(slurp(out / "old.html"), "url=guide.html#steps\"") && contains(slurp(out / "de/old.html"), "url=guide.html#steps\"") &&
              contains(slurp(out / "de/anleitung.html"), "url=guide.html\"") && fs::exists(out / "de/older.html"),
          "each language has the old addresses");
}

// A page renamed in nothing but upper and lower case has an old address that
// is the page itself on a disk that ignores case, and one of its own elsewhere.
void testRenamedInCaseOnly() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "ckdocs.yml", kSite + "redirects:\n  - from: Guide/SETUP.html\n    to: docs/guide/setup.md\n");
  write(root / "README.md", "# Manual\n");
  write(root / "docs/guide/setup.md", "---\nredirect_from: Setup.md\n---\n\n# Setup\n\nThe whole text.\n");
  const bool one_file = fs::exists(scratch.root / "REPO");
  const auto check = [&](const fs::path& site, const std::string& prefix, const Built& built, const std::string& place) {
    require(contains(slurp(site / "guide/setup.html"), "The whole text.") && contains(slurp(site / "guide/setup.html.md"), "The whole text."),
            place + ": the page is still there");
    require(built.warnings.empty() && built.report.warnings.empty(), place + ": nobody can do better: " + joined(built.report.warnings));
    const auto notes = joined(built.report.notes);
    if (one_file) {
      require(contains(notes, prefix + "docs/guide/setup.md: no redirect is written at '") &&
                  contains(notes, "guide/Setup.html', which is the same file as '") && contains(notes, "ckdocs.yml: no redirect is written at '"),
              place + ": the build says what it left out: " + notes);
    } else {
      require(notes.empty() && contains(slurp(site / "guide/Setup.html"), "url=setup.html\"") &&
                  contains(slurp(site / "Guide/SETUP.html"), "url=../guide/setup.html\""),
              place + ": the old addresses lead to the page: " + notes);
    }
  };
  check(out, "", rebuild(root, out), "a site");
  // The same site in a portal that also keeps its addresses from before.
  write(root / "one.yml", slurp(root / "ckdocs.yml"));
  write(root / "ckdocs.yml", kSite + "sites:\n  - id: one\n    config: one.yml\n    title: One\n    redirect_from_root: true\n");
  const auto built = rebuild(root, out);
  check(out / "one", "one: ", {built.warnings, built.report}, "a portal");
  require(contains(slurp(out / "guide/setup.html"), "url=../one/guide/setup.html\""), "and its root leads into the site");
}

// The page of a tag stands beside the list of all tags, `tags/index.html`.
void testTagNamedIndex() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "ckdocs.yml", kSite);
  write(root / "README.md", "---\ntags: [Index, index, other]\n---\n\n# Manual\n");
  rebuild(root, out);
  const auto all = slurp(out / "tags/index.html");
  require(contains(all, "class=\"tag-list\"") && contains(all, "href=\"index-2.html\">Index</a>") &&
              contains(all, "href=\"index-3.html\">index</a>") && contains(all, "href=\"other.html\">other</a>"),
          "every tag is listed with a page of its own: " + all);
  for (const auto* page : {"tags/index-2.html", "tags/index-3.html", "tags/other.html"}) {
    require(contains(slurp(out / page), "class=\"tagged-pages\""), std::string("a tag's pages: ") + page);
  }
  require(contains(slurp(out / "tags/index.html.md"), "index-2.html.md"), "the Markdown versions as well");
}

void testNotFoundPage() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "ckdocs.yml", kSite);
  write(root / "README.md", "# Manual\n");
  write(root / "docs/guide.md", "# Guide\n");
  rebuild(root, out);
  require(!fs::exists(out / "404.html"), "without site.url nobody knows where the site's root is");

  write(root / "ckdocs.yml", kSite + "  url: https://example.org/manual/\nsearch: true\n");
  auto built = rebuild(root, out);
  auto page = slurp(out / "404.html");
  // It is read under any address below the root, so nothing in it may be
  // relative to where it is read.
  for (auto at = page.find("href=\""); at != std::string::npos; at = page.find("href=\"", at + 1)) {
    const auto target = page.substr(at + 6, page.find('"', at + 6) - at - 6);
    require(target.starts_with("/manual/") || target.starts_with("#"), "a link of the page for a missing address: '" + target + "'");
  }
  require(contains(page, "href=\"/manual/index.html\"") && contains(page, "href=\"/manual/site-index.html\"") &&
              contains(page, "href=\"/manual/guide.html\"") && contains(page, "data-index=\"/manual/_ckdocs-search/index.js\"") &&
              contains(page, "content=\"noindex\"") && !contains(page, "rel=\"canonical\""),
          "it has the site's menus, home, index and search");
  require(!contains(slurp(out / "sitemap.xml"), "404") && !contains(slurp(out / "llms.txt"), "404") && !fs::exists(out / "404.html.md"),
          "it is no page of the site");

  // A preview serves the site at its own root, whatever site.url says.
  ckgit::DocsBuildOptions preview;
  preview.served_under = "/";
  rebuild(root, out, preview);
  require(contains(slurp(out / "404.html"), "href=\"/guide.html\""), "a preview's root");

  // A page of one's own.
  write(root / "docs/404.md", "---\ntitle: Lost\n---\n\nTry the [guide](guide.md) or [the start](../README.md). ![x](../x.png)\n");
  write(root / "x.png", "png");
  built = rebuild(root, out);
  page = slurp(out / "404.html");
  require(contains(page, "href=\"/manual/guide.html\"") && contains(page, "Lost</h1>") && contains(page, "src=\"/manual/x.png\"") &&
              contains(page, "content=\"noindex\""),
          "404.md takes its place: " + page);
  require(!contains(slurp(out / "site-index.html"), "404.html") && !contains(slurp(out / "sitemap.xml"), "404") && built.report.warnings.empty() &&
              built.report.broken_links.empty(),
          "and is listed nowhere: " + joined(built.report.warnings));
  write(root / "ckdocs.yml", kSite);
  require(contains(joined(rebuild(root, out).report.warnings), "404.md: without site.url"), "without site.url that is a warning");

  // A portal has one for all of its sites.
  fs::remove(root / "docs/404.md");
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Portal\n  url: https://example.org/\nsites:\n  - id: one\n    config: one.yml\n    title: One\n");
  write(root / "one.yml", kSite);
  rebuild(root, out);
  page = slurp(out / "404.html");
  require(contains(page, "href=\"/index.html\"") && contains(page, "href=\"/one/index.html\"") && !fs::exists(out / "one/404.html"), "a portal's: " + page);
}

void testPreviewTags() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "README.md", "---\ndescription: All of it.\n---\n\n# Manual\n");
  write(root / "docs/a b.md", "---\ndescription: \"Tom & \\\"Jerry\\\"\"\n---\n\n# The <b>\n");
  write(root / "docs/de/README.md", "# Handbuch\n");
  write(root / "img/card.png", "png");
  const std::string languages = "i18n:\n  locales:\n    - lang: de\n      source: docs/de\n";
  write(root / "ckdocs.yml", kSite + "  lang: en\n" + languages);
  rebuild(root, out);
  require(!contains(slurp(out / "index.html"), "property=\"og:") && !contains(slurp(out / "index.html"), "rel=\"canonical\""),
          "all of it needs the site's address");
  write(root / "ckdocs.yml", kSite + "  lang: en\n  url: https://example.org/m/\n  image: img/card.png\n" + languages);
  rebuild(root, out);
  const auto page = slurp(out / "a b.html");
  for (const auto* tag : {"<link rel=\"canonical\" href=\"https://example.org/m/a%20b.html\">",
                          "<meta property=\"og:url\" content=\"https://example.org/m/a%20b.html\">", "<meta property=\"og:type\" content=\"article\">",
                          "<meta property=\"og:title\" content=\"The &lt;b&gt;\">", "<meta property=\"og:site_name\" content=\"Manual\">",
                          "<meta property=\"og:description\" content=\"Tom &amp; &quot;Jerry&quot;\">",
                          "<meta property=\"og:image\" content=\"https://example.org/m/img/card.png\">",
                          "<meta name=\"twitter:card\" content=\"summary_large_image\">"}) {
    require(contains(page, tag), std::string("a page has ") + tag + "\n" + page.substr(0, 3000));
  }
  require(contains(slurp(out / "index.html"), "og:type\" content=\"website\"") && fs::exists(out / "img/card.png"), "the home page is the site");
  const auto sitemap = slurp(out / "sitemap.xml");
  require(contains(sitemap, "https://example.org/m/a%20b.html"), "the sitemap has the same address: " + sitemap);
  // The original's text in a translation's menus has the original's address.
  std::string stand_in;
  for (const auto& entry : fs::recursive_directory_iterator(out / "de")) {
    if (entry.path().filename() == "a b.html") stand_in = slurp(entry.path());
  }
  require(contains(stand_in, "rel=\"canonical\" href=\"https://example.org/m/a%20b.html\""), "an untranslated page points to the original");
  require(contains(slurp(out / "de/index.html"), "rel=\"canonical\" href=\"https://example.org/m/de/index.html\""), "a translated one to itself");
  write(root / "ckdocs.yml", kSite + "  image: img/none.png\n");
  require(contains(buildError(root, out), "site.image"), "a picture that is not there is an error");
}

// The end of a page's text, for a failure's message.
std::string tailOf(const std::string& html) {
  const auto end = html.find("</main>");
  return end == std::string::npos ? html : html.substr(end - std::min<std::size_t>(end, 600), 600);
}

// Commits everything with `day` as the author's date.
void commitOn(const fs::path& root, const std::string& day, const std::string& message) {
  git(root, {"add", "-A"});
  git(root, {"commit", "-q", "--date", day + "T23:30:00+13:00", "-m", message});
}

void testSourceLine() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  initRepository(root);
  const std::string config = kSite + "  url: https://example.org/\n  edit_url: https://git.example.org/me/manual/edit/main/{path}?plain=1\n  last_changed: true\n";
  write(root / "ckdocs.yml", config);
  write(root / "README.md", "# Manual\n");
  write(root / "docs/first.md", "# First\n");
  write(root / "docs/zwei \xc3\xa4.md", "---\ndate: 2019-01-01\n---\n\n# Second\n");
  commitOn(root, "2020-02-03", "one");
  write(root / "docs/first.md", "# First\n\nMore.\n");
  commitOn(root, "2021-04-05", "two");
  write(root / "docs/new.md", "# New\n");
  git(root, {"add", "-A"});
  auto built = rebuild(root, out);
  require(built.warnings.empty(), "no warnings: " + joined(built.warnings));
  auto page = slurp(out / "first.html");
  require(contains(page, "<a class=\"edit-page\" href=\"https://git.example.org/me/manual/edit/main/docs/first.md?plain=1\" rel=\"noopener\">Edit this page</a>") &&
              contains(page, "<time datetime=\"2021-04-05\">2021-04-05</time>"),
          "the source's address and its last change: " + tailOf(page));
  page = slurp(out / "zwei \xc3\xa4.html");
  require(contains(page, "/edit/main/docs/zwei%20%C3%A4.md?plain=1") && contains(page, "<time datetime=\"2020-02-03\">"), "names are encoded: " + tailOf(page));
  page = slurp(out / "new.html");
  require(contains(page, "edit-page") && !contains(page, "last-changed"), "a page never committed has no date");
  const auto sitemap = slurp(out / "sitemap.xml");
  require(contains(sitemap, "/first.html</loc><lastmod>2021-04-05</lastmod>") && !contains(sitemap, "2019"), "the sitemap has the same dates: " + sitemap);
  require(!contains(slurp(out / "site-index.html"), "class=\"page-source\""), "a generated page has no source");
  commitOn(root, "2022-06-07", "three");

  // A documentation in a part of the repository.
  write(root / "part/ckdocs.yml", config);
  write(root / "part/README.md", "# Part\n");
  commitOn(root, "2023-01-02", "four");
  rebuild(root / "part", out, {});
  page = slurp(out / "index.html");
  require(contains(page, "/edit/main/part/README.md?plain=1") && contains(page, "2023-01-02"), "its path is the repository's: " + tailOf(page));

  // A clone with only the last commit knows only what that changed.
  const auto shallow = scratch.root / "shallow";
  git(scratch.root, {"clone", "-q", "--depth", "1", "file://" + root.string(), shallow.string()});
  built = rebuild(shallow, out);
  require(built.warnings.empty() && built.report.notes.size() == 1 && contains(built.report.notes[0], "site.last_changed: ") &&
              contains(built.report.notes[0], "only a part of the history"),
          "one note, and no fault of the documentation: " + joined(built.report.notes) + joined(built.warnings));
  require(!contains(slurp(out / "first.html"), "last-changed"), "no date is better than a wrong one");
  fs::remove_all(shallow);
  git(scratch.root, {"clone", "-q", "--depth", "2", "file://" + root.string(), shallow.string()});
  built = rebuild(shallow / "part", out);
  require(built.report.notes.empty() && contains(slurp(out / "index.html"), "2023-01-02"), "what lies within it is known: " + joined(built.report.notes));

  // Outside Git there is no history.
  const auto plain = scratch.root / "plain";
  write(plain / "ckdocs.yml", config);
  write(plain / "README.md", "# Manual\n");
  built = rebuild(plain, out);
  require(built.warnings.empty() && built.report.notes.size() == 1 && contains(built.report.notes[0], "there is no Git history here"),
          "that is a note: " + joined(built.report.notes));

  // A site built from another branch has that branch's history.
  git(root, {"checkout", "-q", "-b", "next"});
  write(root / "docs/first.md", "# First\n\nMuch more.\n");
  commitOn(root, "2030-01-01", "five");
  git(root, {"checkout", "-q", "main"});
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Portal\nsites:\n  - id: now\n    config: site.yml\n    title: Now\n"
                             "  - id: next\n    config: ckdocs.yml\n    title: Next\n    ref: next\n");
  write(root / "site.yml", config);
  commitOn(root, "2024-01-01", "portal");
  built = rebuild(root, out);
  require(contains(slurp(out / "now/first.html"), "2021-04-05") && contains(slurp(out / "next/first.html"), "2030-01-01"),
          "each site has its own commit's dates: " + joined(built.warnings));

  for (const auto* bad : {"https://git.example.org/x", "javascript:{path}", "{path}"}) {
    write(root / "ckdocs.yml", kSite + "  edit_url: \"" + bad + "\"\n");
    require(contains(buildError(root, out), "site.edit_url must be"), std::string("refused: ") + bad);
  }
}

void testNavigationUrls() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  const std::string head = kSite + "  url: https://example.org/\nnav:\n  - page: README.md\n";
  write(root / "ckdocs.yml", head + "  - title: Guides\n    pages:\n      - docs/guide.md\n      - title: API <v2>\n        url: https://api.example.org/?a=1&b=2\n"
                                    "  - title: Forum\n    url: https://forum.example.org/\n"
                                    "  - title: Elsewhere\n    pages:\n      - title: Mail\n        url: mailto:docs@example.org\n");
  write(root / "README.md", "# Manual\n");
  write(root / "docs/guide.md", "# Guide\n");
  const auto built = rebuild(root, out);
  require(built.warnings.empty() && built.report.broken_links.empty(), "no findings: " + joined(built.warnings));
  const auto guide = slurp(out / "guide.html");
  const std::string api = "href=\"https://api.example.org/?a=1&amp;b=2\" rel=\"noopener\">API &lt;v2&gt;</a>";
  require(occurrences(guide, api) == 2, "in the header's menu and beside the page");
  require(contains(guide, "<a class=\"tab-link\" href=\"https://forum.example.org/\" rel=\"noopener\">Forum</a>") && contains(guide, "href=\"mailto:docs@example.org\""),
          "a tab may lead out, or hold only such links");
  require(contains(slurp(out / "site-index.html"), api) && contains(slurp(out / "site-index.html"), "https://forum.example.org/"), "the site index has them");
  require(!contains(slurp(out / "sitemap.xml"), "forum"), "the sitemap has only pages");
  for (const auto& [entry, message] : std::vector<std::pair<std::string, std::string>>{
           {"  - url: https://x.example/\n", "a nav entry with a 'url' needs a 'title'"},
           {"  - title: X\n    url: ftp://x.example/\n", "must be http(s) or mailto"},
           {"  - title: X\n    url: https://x.example/\n    page: docs/guide.md\n", "a nav entry with a 'url' has no 'page' or 'pages'"}}) {
    write(root / "ckdocs.yml", head + entry);
    require(contains(buildError(root, out), message), message + ": " + buildError(root, out));
  }
}

// Every page of the site can be reached from the home page by links alone.
std::size_t reachable(const fs::path& out) {
  std::set<fs::path> seen;
  std::vector<fs::path> open{fs::weakly_canonical(out / "index.html")};
  while (!open.empty()) {
    const auto page = open.back();
    open.pop_back();
    if (!seen.insert(page).second) continue;
    const auto html = slurp(page);
    for (auto at = html.find("<a "); at != std::string::npos; at = html.find("<a ", at + 1)) {
      const auto href = html.find("href=\"", at);
      auto target = html.substr(href + 6, html.find('"', href + 6) - href - 6);
      target.resize(std::min(target.size(), target.find('#')));
      if (!target.ends_with(".html") || contains(target, "://")) continue;
      open.push_back(fs::weakly_canonical(page.parent_path() / target));
    }
  }
  return seen.size();
}

void testMenusOfLargeSites() {
  Scratch scratch;
  const auto out = scratch.root / "site";
  // `groups` directories of `sections` directories of `pages` pages.
  const auto site = [&](const std::string& name, int groups, int sections, int pages) {
    const auto root = scratch.root / name;
    write(root / "ckdocs.yml", kSite);
    write(root / "README.md", "# Manual\n");
    for (int group = 0; group < groups; ++group) {
      for (int section = 0; section < sections; ++section) {
        for (int page = 0; page < pages; ++page) {
          const auto label = std::to_string(group) + "-" + std::to_string(section) + "-" + std::to_string(page);
          write(root / "docs" / ("g" + std::to_string(group)) / ("s" + std::to_string(section)) / ("p" + label + ".md"), "# Page " + label + "\n");
        }
      }
    }
    rebuild(root, out);
    // The home page, the pages, and the site index.
    const auto expected = static_cast<std::size_t>(groups * sections * pages) + 2;
    require(reachable(out) == expected, name + ": every page can be reached without scripting: " + std::to_string(reachable(out)) + " of " + std::to_string(expected));
  };
  const auto links = [&](const std::string& page) { return occurrences(slurp(out / page), "<a "); };

  site("small", 4, 5, 10);
  const auto small = slurp(out / "g1/s2/p1-2-3.html");
  require(contains(small, "p3-4-9.html") && !contains(small, "class=\"nav-more"), "a site of 200 pages has all of them in every menu");

  site("medium", 6, 10, 10);
  const auto medium = slurp(out / "g1/s2/p1-2-3.html");
  require(links("g1/s2/p1-2-3.html") < 260, "a site of 600 has not: " + std::to_string(links("g1/s2/p1-2-3.html")));
  require(contains(medium, "p1-2-9.html") && contains(medium, "p1-7-9.html") && contains(medium, "p5-9-0.html") && !contains(medium, "p5-9-1.html"),
          "its header leads to the sections, its sidebar has the whole tab");

  site("large", 3, 30, 12);
  const auto large = slurp(out / "g1/s2/p1-2-3.html");
  require(links("g1/s2/p1-2-3.html") < 200, "a site of 1080: " + std::to_string(links("g1/s2/p1-2-3.html")));
  require(contains(large, "p1-2-9.html") && contains(large, "p1-7-0.html") && !contains(large, "p1-7-1.html") && contains(large, "aria-current=\"page\""),
          "the sidebar unfolds what the page is in");

  site("flat", 1, 1, 700);
  const auto flat = slurp(out / "g0/s0/p0-0-350.html");
  require(links("g0/s0/p0-0-350.html") < 600 && contains(flat, "p0-0-351.html") && contains(flat, "class=\"nav-rest") && contains(flat, "aria-current=\"page\""),
          "a list too long is cut around the page: " + std::to_string(links("g0/s0/p0-0-350.html")));
}

}  // namespace

void testDocsPages() {
  runEach({testRedirects, testRedirectsWithTranslations, testRenamedInCaseOnly, testTagNamedIndex, testNotFoundPage, testPreviewTags, testSourceLine, testNavigationUrls, testMenusOfLargeSites});
}
