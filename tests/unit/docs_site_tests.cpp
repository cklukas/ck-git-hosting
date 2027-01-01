// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_site.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

#include "ckgit/http_router.hpp"
#include "ckgit/markdown.hpp"
#include "ckgit/process.hpp"
#include "../hang_guard.hpp"

namespace {

namespace fs = std::filesystem;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs site: " + message);
}

bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

// The message a rejected config carries, or "" when it parsed.
std::string rejection(const std::string& yaml) {
  try {
    static_cast<void>(ckgit::parseDocsConfig(yaml));
    return {};
  } catch (const std::exception& error) {
    return error.what();
  }
}

std::string loadError(const fs::path& root, const ckgit::DocsConfig& config) {
  try {
    static_cast<void>(ckgit::loadDocsSite(root, config, nullptr));
    return {};
  } catch (const std::exception& error) {
    return error.what();
  }
}

void write(const fs::path& path, const std::string& content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out << content;
  require(bool(out), "write fixture " + path.string());
}

void git(const fs::path& path, std::vector<std::string> arguments) {
  std::vector<std::string> command{"git", "-C", path.string(), "-c", "commit.gpgSign=false"};
  command.insert(command.end(), arguments.begin(), arguments.end());
  const auto result = ckgit::runProcess(command, kHangGuard, 4 * 1024 * 1024);
  require(result.exit_code == 0 && !result.timed_out, "fixture git failed: " + result.output);
}

// A scratch directory beneath TMPDIR, removed when the fixture goes away.
class Scratch {
 public:
  Scratch() {
    const char* configured = std::getenv("TMPDIR");
    require(configured != nullptr && *configured != '\0', "TMPDIR must be explicitly selected");
    auto pattern = (fs::path(configured) / "ckdocs-tests-XXXXXX").string();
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

// The page tree every discovery test starts from.
void writeFixtureTree(const fs::path& root) {
  write(root / "README.md", "# Fixture home\n\nIntro.\n");
  write(root / "docs/a/01-x.md", "# X page\n\nBody.\n");
  write(root / "docs/a/02-y.md", "---\ntitle: Why\nnav_order: 1\n---\n# Y\n");
  write(root / "docs/b/README.md", "---\ntitle: Bee\ndescription: About b\n---\n# B\n");
  write(root / "docs/b/deep/inner.md", "# Inner\n");
  write(root / "docs/z.md", "```\n# not a title\n```\n# Zed *page*\n");
  write(root / "docs/hidden.md", "---\nnav_exclude: true\npermalink: /hidden/\n---\n# Hidden\n");
  write(root / "docs/.drafts/n.md", "# Draft\n");
  write(root / "docs/notes.txt", "not a page\n");
  fs::create_symlink("z.md", root / "docs/link.md");
}

const ckgit::DocsPage& pageNamed(const ckgit::DocsSiteModel& model, std::string_view source) {
  for (const auto& page : model.pages) {
    if (page.source == source) return page;
  }
  throw std::runtime_error("docs site: no page " + std::string(source));
}

std::size_t indexOf(const ckgit::DocsSiteModel& model, std::string_view source) {
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    if (model.pages[index].source == source) return index;
  }
  throw std::runtime_error("docs site: no page " + std::string(source));
}

void checkDerivedModel(const ckgit::DocsSiteModel& model, const fs::path& root) {
  require(model.source == "docs", "docs/ is the default source");
  require(model.title == root.filename().string(), "the site title defaults to the root directory's name");
  const std::vector<std::string> expected{"README.md",       "docs/a/01-x.md", "docs/a/02-y.md", "docs/b/README.md",
                                          "docs/b/deep/inner.md", "docs/hidden.md", "docs/z.md"};
  require(model.pages.size() == expected.size(), "seven pages: no symlink, dot-directory, or .txt");
  for (std::size_t index = 0; index < expected.size(); ++index) {
    require(model.pages[index].source == expected[index], "pages are sorted by source path: " + expected[index]);
  }
  require(model.home == 0 && model.pages[0].home && model.pages[0].output == "index.html" && model.pages[0].title == "Fixture home",
          "the root README is the home page, written as index.html, titled by its heading");
  require(pageNamed(model, "docs/a/01-x.md").output == "a/01-x.html" && pageNamed(model, "docs/a/01-x.md").title == "X page",
          "a page keeps its source-relative path with .html");
  require(pageNamed(model, "docs/a/02-y.md").title == "Why" && pageNamed(model, "docs/a/02-y.md").nav_order == 1,
          "front matter title and nav_order");
  require(pageNamed(model, "docs/b/README.md").output == "b/index.html" && pageNamed(model, "docs/b/README.md").title == "Bee" &&
              pageNamed(model, "docs/b/README.md").description == "About b",
          "a directory README becomes its index.html and carries its description");
  require(pageNamed(model, "docs/b/deep/inner.md").output == "b/deep/inner.html", "nested output path");
  require(pageNamed(model, "docs/z.md").title == "Zed page", "the first heading outside fences names a page, as plain text");
  require(pageNamed(model, "docs/hidden.md").nav_exclude && pageNamed(model, "docs/hidden.md").output == "hidden.html",
          "nav_exclude is read; the page is still built");

  require(model.nav.size() == 4, "tabs: Home, A, Bee, Zed");
  require(model.nav[0].title == "Home" && model.nav[0].page == model.home && model.nav[0].children.empty(), "the Home tab");
  require(model.nav[1].title == "A" && !model.nav[1].page && model.nav[1].children.size() == 2, "a directory tab titled by its name");
  require(model.nav[1].children[0].title == "Why" && model.nav[1].children[0].page == indexOf(model, "docs/a/02-y.md") &&
              model.nav[1].children[1].title == "X page",
          "nav_order puts Why before X page despite the filenames");
  require(model.nav[2].title == "Bee" && model.nav[2].page == indexOf(model, "docs/b/README.md") &&
              model.nav[2].children.size() == 1 && model.nav[2].children[0].title == "Deep" &&
              model.nav[2].children[0].children.size() == 1 && model.nav[2].children[0].children[0].title == "Inner",
          "a directory with a README is titled by it and groups its subdirectory");
  require(model.nav[3].title == "Zed page" && model.nav[3].page == indexOf(model, "docs/z.md") && model.nav[3].children.empty(),
          "a top-level page is a one-page tab, ordered by filename after the directories");
  const std::vector<std::size_t> order{0, indexOf(model, "docs/a/02-y.md"), indexOf(model, "docs/a/01-x.md"),
                                       indexOf(model, "docs/b/README.md"), indexOf(model, "docs/b/deep/inner.md"),
                                       indexOf(model, "docs/z.md")};
  require(model.reading_order == order, "reading order is depth-first through the tabs");
  require(model.unlisted == std::vector<std::size_t>{indexOf(model, "docs/hidden.md")}, "an excluded page is unlisted");
}

void testConfig() {
  const auto config = ckgit::parseDocsConfig(
      "version: 1\n"
      "site:\n"
      "  title: ck-git-hosting\n"
      "  brand: ck git hosting\n"
      "  logo: docs/assets/logo.svg\n"
      "  favicon: docs/assets/logo.svg\n"
      "  description: A small Git control plane\n"
      "  footer: \"© 2026 C. Klukas\"\n"
      "  links:\n"
      "    - title: GitHub\n"
      "      url: https://github.com/cklukas/ck-git-hosting\n"
      "      icon: github\n"
      "    - title: Mail\n"
      "      url: mailto:someone@example.test\n"
      "  stylesheet: docs/assets/site.css\n"
      "source: docs\n"
      "home: README.md\n"
      "exclude: [drafts, internal/*]\n"
      "nav:\n"
      "  - page: README.md\n"
      "  - title: Operations\n"
      "    pages:\n"
      "      - docs/operations/01-installation.md\n"
      "      - title: Continuous delivery\n"
      "        pages: [docs/operations/04-ci-cd.md]\n"
      "search: true\n");
  require(config.title == "ck-git-hosting" && config.brand == "ck git hosting" && config.logo == "docs/assets/logo.svg" &&
              config.favicon == "docs/assets/logo.svg" && config.description == "A small Git control plane" && config.footer == "© 2026 C. Klukas" &&
              config.stylesheet == "docs/assets/site.css" && config.source == "docs" && config.home == "README.md" && config.search,
          "every site field is read");
  require(config.links.size() == 2 && config.links[0].title == "GitHub" && config.links[0].icon == "github" &&
              config.links[1].url == "mailto:someone@example.test" && config.links[1].icon.empty(),
          "links retain their accessible title and optionally select an icon");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  links:\n    - title: A\n      url: https://x\n      icon: arbitrary\n"),
                   "link icon must be github"), "unknown built-in icons are rejected");
  require(config.exclude == std::vector<std::string>{"drafts", "internal/*"}, "exclude patterns");
  require(config.nav.size() == 2 && config.nav[0].page == "README.md" && config.nav[0].title.empty() &&
              config.nav[1].title == "Operations" && config.nav[1].pages.size() == 2 &&
              config.nav[1].pages[0].page == "docs/operations/01-installation.md" &&
              config.nav[1].pages[1].title == "Continuous delivery" && config.nav[1].pages[1].pages.size() == 1 &&
              config.nav[1].pages[1].pages[0].page == "docs/operations/04-ci-cd.md",
          "nav entries: bare pages, titled pages, groups");

  const std::string minimal = "version: 1\nsite:\n  title: x\n";
  require(rejection(minimal).empty(), "a minimal config parses");
  require(ckgit::parseDocsConfig(minimal).llms && !ckgit::parseDocsConfig(minimal + "llms: false\n").llms,
          "llms publishing defaults on and can be disabled");
  require(contains(rejection(minimal + "llms: maybe\n"), "llms must be true or false"), "llms requires a boolean");
  require(contains(rejection(""), "ckdocs.yml: the config file is empty (line 1)"), "an empty file names itself");
  require(contains(rejection("site:\n  title: x\n"), "missing 'version'"), "version is required");
  require(contains(rejection("version: 2\nsite:\n  title: x\n"), "version must be 1"), "version must be 1");
  require(contains(rejection("version: 1\n"), "missing 'site'"), "site is required");
  require(contains(rejection("version: 1\nsite:\n  brand: x\n"), "site needs a 'title'"), "site.title is required");
  require(contains(rejection("version: 1\nsite:\n  title: ''\n"), "site.title is empty"), "an empty title");
  require(contains(rejection("version: 1\nsite:\n  title: \"a\\tb\"\n"), "site.title is empty, longer"), "a control character in a title");
  require(contains(rejection(minimal + "bogus: 1\n"), "unknown key 'bogus'"), "unknown top-level keys are rejected");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  theme: dark\n"), "unknown key 'theme'"), "unknown site keys are rejected");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  logo: ../x.svg\n"), "site.logo must be a relative path"),
          "paths may not leave the repository");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  logo: /x.svg\n"), "site.logo must be a relative path"), "no absolute paths");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  favicon: ../x.png\n"), "site.favicon must be a relative path"),
          "favicon paths may not leave the repository");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  links:\n    - title: A\n      url: ftp://x\n"), "must be http(s) or mailto"),
          "link schemes are limited");
  require(contains(rejection("version: 1\nsite:\n  title: x\n  links:\n    - url: https://x\n"), "needs both 'title' and 'url'"),
          "a link needs a title");
  std::string many_links = "version: 1\nsite:\n  title: x\n  links:\n";
  for (int index = 0; index < 9; ++index) many_links += "    - title: L" + std::to_string(index) + "\n      url: https://x/" + std::to_string(index) + "\n";
  require(contains(rejection(many_links), "site has too many links"), "at most 8 links");
  require(contains(rejection(minimal + "exclude: ['*']\n"), "exclude pattern '*' matches everything"), "an exclude that matches everything");
  require(contains(rejection(minimal + "exclude: ['../x']\n"), "exclude pattern '../x' must be a relative path"), "an exclude outside the tree");
  require(contains(rejection(minimal + "home: docs/x.txt\n"), "home must be a Markdown page"), "home must be Markdown");
  require(contains(rejection(minimal + "nav:\n  - title: A\n"), "a nav entry needs a 'page', 'pages' or both"),
          "a nav entry is a page, a group or a group with a page");
  const auto own_page = ckgit::parseDocsConfig(minimal + "nav:\n  - page: a.md\n    pages: [b.md]\n");
  require(own_page.nav.size() == 1 && own_page.nav[0].page == "a.md" && own_page.nav[0].pages.size() == 1 && own_page.nav[0].title.empty(),
          "a group may have a page of its own, which can title it");
  require(contains(rejection(minimal + "nav:\n  - pages: [a.md]\n"), "a nav group needs a 'title' or a 'page'"), "groups are titled");
  require(contains(rejection(minimal + "nav:\n  - page: a.txt\n"), "is not a Markdown file"), "nav pages are Markdown");
  require(contains(rejection(minimal + "nav:\n  - title: A\n    pages: []\n"), "a nav list is empty"), "groups are not empty");
  require(contains(rejection(minimal + "nav:\n  - 7\n"), "is not a Markdown file"), "a bare nav entry must be a page path");
  require(contains(rejection(minimal + "nav:\n  - title: A\n    pages:\n      - title: B\n        pages:\n          - title: C\n"
                                       "            pages:\n              - title: D\n                pages: [x.md]\n"),
                   "nested more than 4 levels deep"),
          "a group at depth 4 is one too many");
  require(rejection(minimal + "nav:\n  - title: A\n    pages:\n      - title: B\n        pages:\n          - title: C\n"
                              "            pages: [x.md]\n").empty(),
          "groups to depth 3 with pages at depth 4 are fine");
  require(contains(rejection(minimal + "search: maybe\n"), "search must be true or false"), "search is a boolean");
  require(ckgit::parseDocsConfig(minimal).foreign_front_matter_keys.empty(), "no foreign front matter keys by default");
  require(ckgit::docsTitleFromFilename("01-getting-started.md") == "Getting started" &&
              ckgit::docsTitleFromFilename("docs/ci-yml-reference.md") == "Ci yml reference" &&
              ckgit::docsTitleFromFilename("README") == "README" && ckgit::docsTitleFromFilename("2024_notes.md") == "Notes" &&
              ckgit::docsTitleFromFilename("007.md") == "007" && ckgit::docsTitleFromFilename("Über_uns.md") == "Über uns",
          "filename titles strip a numeric prefix and separators and capitalise ASCII");
}

void testForeignKeyConfig() {
  const std::string minimal = "version: 1\nsite:\n  title: x\n";
  const auto config = ckgit::parseDocsConfig(minimal + "front_matter:\n  foreign_keys: [format, pdf.theme, Paper_size-2]\n");
  require(config.foreign_front_matter_keys == std::vector<std::string>{"format", "pdf.theme", "Paper_size-2"},
          "foreign keys are read in order, with every key character front matter allows");
  const auto block = ckgit::parseDocsConfig(minimal + "front_matter:\n  foreign_keys:\n    - format\n    - 'permalink'\n");
  require(block.foreign_front_matter_keys == std::vector<std::string>{"format", "permalink"}, "a block list and quoted keys");

  const auto foreign = [&](const std::string& list) { return rejection(minimal + "front_matter:\n  foreign_keys: " + list + "\n"); };
  for (const auto* reserved : {"title", "description", "nav_order", "nav_exclude", "author", "date"}) {
    require(contains(foreign(std::string("[format, ") + reserved + "]"),
                     std::string("front matter key '") + reserved + "' is read by ckdocs itself and cannot be foreign (line 5)"),
            std::string("a key ckdocs reads itself cannot be declared foreign: ") + reserved);
  }
  require(contains(foreign("[format, pdf, format]"), "foreign front matter key 'format' is listed twice (line 5)"), "a duplicate");
  require(contains(foreign("[bad key]"), "foreign front matter key 'bad key' must be 1 to 64 ASCII letters, digits, '.', '_' or '-'"),
          "a space is not a key character");
  require(contains(foreign("['a:b']"), "foreign front matter key 'a:b' must be"), "a colon is not a key character");
  require(contains(foreign("['Grüße']"), "foreign front matter key 'Grüße' must be"), "non-ASCII is not a key character");
  require(contains(foreign("['']"), "foreign front matter key '' must be"), "an empty key");
  require(contains(foreign("[" + std::string(65, 'k') + "]"), "must be 1 to 64 ASCII"), "a key longer than front matter allows");
  require(rejection(minimal + "front_matter:\n  foreign_keys: [" + std::string(64, 'k') + "]\n").empty(), "a 64-byte key is fine");
  require(contains(foreign("[]"), "front_matter.foreign_keys is empty"), "an empty list");
  require(contains(foreign("format"), "front_matter.foreign_keys to be a list"), "a bare scalar is not a list");
  require(contains(foreign("\n    - name: format"), "each foreign front matter key to be a scalar"), "a mapping is not a key");
  require(contains(foreign("[[a]]"), "foreign front matter key '[a]' must be"), "a flow list inside the list is not a key");
  std::string keys;
  for (std::size_t index = 0; index < ckgit::kMaximumDocsForeignFrontMatterKeys; ++index) keys += (index ? ", k" : "k") + std::to_string(index);
  require(ckgit::parseDocsConfig(minimal + "front_matter:\n  foreign_keys: [" + keys + "]\n").foreign_front_matter_keys.size() == 32,
          "32 foreign keys are within the bound");
  bool too_many = false;
  try {
    static_cast<void>(ckgit::parseDocsConfig(minimal + "front_matter:\n  foreign_keys: [" + keys + ", k32]\n"));
  } catch (const std::length_error& error) {
    too_many = contains(error.what(), "front_matter.foreign_keys has more than 32 keys");
  }
  require(too_many, "a 33rd foreign key exceeds the bound");
  require(contains(rejection(minimal + "front_matter:\n  foreign_keys: [format]\n  known_keys: [x]\n"), "unknown key 'known_keys'"),
          "an unknown key under front_matter is rejected");
  require(contains(rejection(minimal + "front_matter:\n  foreign: [x]\n"), "unknown key 'foreign'"), "a misspelt foreign_keys is rejected");
  require(contains(rejection(minimal + "front_matter: format\n"), "front_matter to be a mapping"), "front_matter is a mapping");
  require(contains(rejection(minimal + "front_matter: {}\n"), "front_matter needs 'foreign_keys' (line 4)"), "front_matter is not empty");
  require(ckgit::parseDocsConfig(minimal + "front_matter: {foreign_keys: [format]}\n").foreign_front_matter_keys ==
              std::vector<std::string>{"format"},
          "the flow form");
  require(contains(rejection(minimal + "front_matter:\n  foreign_keys: [format]\nfront_matter:\n  foreign_keys: [pdf]\n"), "duplicate key"),
          "front_matter appears once");
}

void testDiscovery() {
  Scratch scratch;
  writeFixtureTree(scratch.root);
  std::vector<std::string> warnings;
  const auto walked = ckgit::loadDocsSite(scratch.root, ckgit::DocsConfig{}, &warnings);
  checkDerivedModel(walked, scratch.root);
  require(warnings.size() == 1 && warnings[0] == "docs/hidden.md: unknown front matter key 'permalink' ignored; list it under "
                                                 "front_matter.foreign_keys in ckdocs.yml if another tool reads it",
          "unknown front matter keys are warned about, once each, naming the way to declare another tool's key");
  require(ckgit::readDocsConfig(scratch.root).title.empty(), "no ckdocs.yml means defaults");

  // The same tree inside a Git work tree: only tracked files are pages.
  git(scratch.root, {"init", "-q", "--initial-branch=main"});
  git(scratch.root, {"add", "-A"});
  write(scratch.root / "docs/untracked.md", "# Untracked\n");
  warnings.clear();
  const auto tracked = ckgit::loadDocsSite(scratch.root, ckgit::DocsConfig{}, &warnings);
  checkDerivedModel(tracked, scratch.root);
  require(std::none_of(tracked.pages.begin(), tracked.pages.end(), [](const ckgit::DocsPage& page) { return page.source == "docs/untracked.md"; }),
          "an untracked file is never a page inside a work tree");

  // An explicit nav names pages; the rest are unlisted with a warning.
  write(scratch.root / "ckdocs.yml",
        "version: 1\nsite:\n  title: Fixture\nnav:\n  - title: Start\n    page: README.md\n  - title: Guides\n    pages:\n"
        "      - docs/a/02-y.md\n      - title: Extra\n        pages: [docs/a/01-x.md]\n");
  warnings.clear();
  const auto configured = ckgit::loadDocsSite(scratch.root, ckgit::readDocsConfig(scratch.root), &warnings);
  require(configured.title == "Fixture", "the configured title");
  require(configured.nav.size() == 2 && configured.nav[0].title == "Start" && configured.nav[0].page == configured.home &&
              configured.nav[1].title == "Guides" && configured.nav[1].children.size() == 2 &&
              configured.nav[1].children[0].title == "Why" && configured.nav[1].children[1].title == "Extra" &&
              configured.nav[1].children[1].children.size() == 1 && configured.nav[1].children[1].children[0].title == "X page",
          "explicit nav: titles from the config or the page, groups nested");
  require(configured.reading_order == std::vector<std::size_t>{0, indexOf(configured, "docs/a/02-y.md"), indexOf(configured, "docs/a/01-x.md")},
          "reading order follows the explicit nav");
  require(configured.unlisted.size() == 4, "pages the nav does not name are unlisted");
  require(std::count_if(warnings.begin(), warnings.end(), [](const std::string& warning) { return contains(warning, "not named by nav"); }) == 3,
          "unmentioned pages are warned about, except the excluded one");
  ckgit::DocsConfig missing;
  missing.nav.push_back(ckgit::DocsNavEntry{"", "docs/none.md", {}, {}});
  require(contains(loadError(scratch.root, missing), "nav names 'docs/none.md', which is not a page"), "a nav path must be a page");

  // Excludes match root- and source-relative paths; home can be chosen.
  ckgit::DocsConfig excluding;
  excluding.exclude = {"b", "docs/a/*"};
  const auto excluded = ckgit::loadDocsSite(scratch.root, excluding, nullptr);
  require(excluded.pages.size() == 3 && excluded.nav.size() == 2, "excluded directories leave Home and Zed");
  ckgit::DocsConfig homed;
  homed.home = "docs/z.md";
  const auto rehomed = ckgit::loadDocsSite(scratch.root, homed, nullptr);
  require(rehomed.pages[rehomed.home].source == "docs/z.md" && rehomed.pages[rehomed.home].output == "index.html" &&
              std::none_of(rehomed.pages.begin(), rehomed.pages.end(), [](const ckgit::DocsPage& page) { return page.source == "README.md"; }),
          "a configured home replaces the root README, which is then outside the site");
  ckgit::DocsConfig rooted;
  rooted.source = "docs/b";
  const auto sub = ckgit::loadDocsSite(scratch.root, rooted, nullptr);
  require(sub.source == "docs/b" && sub.pages.size() == 2 && sub.pages[sub.home].source == "docs/b/README.md" &&
              sub.pages[sub.home].output == "index.html" && sub.nav.size() == 2 && sub.nav[0].title == "Home" &&
              sub.nav[1].title == "Deep" && pageNamed(sub, "docs/b/deep/inner.md").output == "deep/inner.html",
          "a source tree's own README is its home and the root README stays out");
}

void testEdges() {
  Scratch scratch;
  write(scratch.root / "README.md", "# Home\n");
  write(scratch.root / "docs/README.md", "# Docs\n");
  write(scratch.root / "docs/index.md", "# Index\n");
  const auto collision = loadError(scratch.root, ckgit::DocsConfig{});
  require(contains(collision, "'docs/README.md' and 'docs/index.md' would both be written to 'index.html'") &&
              contains(collision, "exclude or rename"),
          "two index pages in one directory are an error with a hint");
  ckgit::DocsConfig chosen;
  chosen.exclude = {"docs/index.md"};
  const auto resolved = ckgit::loadDocsSite(scratch.root, chosen, nullptr);
  require(resolved.pages.size() == 1 && resolved.pages[0].source == "docs/README.md" && resolved.pages[0].title == "Docs" &&
              resolved.pages[0].home,
          "the docs tree's README is the home ahead of the root README, which then stays out");
  ckgit::DocsConfig root_home;
  root_home.exclude = {"docs/index.md"};
  root_home.home = "README.md";
  require(contains(loadError(scratch.root, root_home), "'README.md' and 'docs/README.md' would both be written to 'index.html'"),
          "home: README.md next to a docs README is a collision, reported with both names");
  ckgit::DocsConfig bad_home;
  bad_home.home = "docs/none.md";
  require(contains(loadError(scratch.root, bad_home), "home page 'docs/none.md' is not a page"), "a missing home is an error");
  ckgit::DocsConfig bad_source;
  bad_source.source = "elsewhere";
  require(contains(loadError(scratch.root, bad_source), "source directory 'elsewhere' does not exist"), "a missing source is an error");

  Scratch empty;
  fs::create_directories(empty.root / "docs");
  write(empty.root / "docs/notes.txt", "x");
  require(contains(loadError(empty.root, ckgit::DocsConfig{}), "no Markdown pages found under 'docs'"), "a tree without pages");

  Scratch flat;
  write(flat.root / "guide.md", "---\ntitle: Guide\n---\n");
  write(flat.root / "b/c/d/e/f.md", "# F\n");
  write(flat.root / "b/c/d/e/h.md", "# H\n");
  write(flat.root / "b/c/d/g.md", "# G\n");
  const auto site = ckgit::loadDocsSite(flat.root, ckgit::DocsConfig{}, nullptr);
  require(site.source.empty() && site.pages[site.home].source == "b/c/d/e/f.md",
          "without docs/ the root is the source, and without a README the first page is the home");
  require(site.nav.size() == 3 && site.nav[0].title == "Home" && site.nav[1].title == "B" && site.nav[2].title == "Guide",
          "tabs: Home, the b directory, and the top-level page");
  require(site.nav[1].children.size() == 1 && site.nav[1].children[0].title == "C" && site.nav[1].children[0].children.size() == 1 &&
              site.nav[1].children[0].children[0].title == "D",
          "groups nest to depth 3");
  const auto& d = site.nav[1].children[0].children[0];
  require(d.children.size() == 2 && d.children[0].title == "H" && d.children[0].page == indexOf(site, "b/c/d/e/h.md") &&
              d.children[0].children.empty() && d.children[1].title == "G",
          "a directory that would be a depth-4 group is listed flat inside its parent, in its place");
}

// The repository this test suite belongs to, when the build points at it.
void testThisRepository() {
  const char* configured = std::getenv("CKGIT_SOURCE_ROOT");
  if (configured == nullptr || *configured == '\0') return;
  const fs::path root(configured);
  if (!fs::is_directory(root / "docs/operations") || !fs::is_regular_file(root / "README.md")) return;

  // Zero-config derivation on this repository's real content (WP4's own
  // acceptance case), independent of whatever ckdocs.yml the repository
  // happens to carry -- this is the fallback every project without one gets.
  {
    std::vector<std::string> warnings;
    const auto model = ckgit::loadDocsSite(root, ckgit::DocsConfig{}, &warnings);
    require(model.source == "docs" && model.pages[model.home].source == "README.md", "this repository's docs tree and README");
    require(std::none_of(model.pages.begin(), model.pages.end(), [](const ckgit::DocsPage& page) { return contains(page.source, "planning"); }),
            "gitignored planning documents are never pages");
    require(model.nav.size() == 6 && model.nav[0].title == "Home" && model.nav[1].title == "ckdocs" &&
                model.nav[2].title == "Guides" && model.nav[3].title == "Operations" &&
                model.nav[4].title == "Protocol" && model.nav[5].title == "Reference",
            "derived tabs follow the documentation directories");
    const auto& operations = model.nav[3].children;
    require(operations.size() >= 8, "the original operations guides remain available");
    for (std::size_t index = 0; index < 8; ++index) {
      require(operations[index].page.has_value() && model.pages[*operations[index].page].source.starts_with("docs/operations/0" + std::to_string(index + 1) + "-"),
              "operations pages follow their numeric prefixes");
    }
  }

  // Exercise the portal actually published on both hosts: the ck-git-hosting
  // manual and the ckdocs manual as two sites of one portal.
  {
    const auto config = ckgit::readDocsConfig(root);
    require(config.title == "ck-git-hosting" && config.sites.size() == 2 && !config.logo.empty() &&
                !config.favicon.empty() && config.links.size() == 1 && config.links[0].title == "GitHub" &&
                !config.footer.empty(),
            "this repository's ckdocs.yml is a branded portal with a header link and footer");
    std::vector<std::string> warnings;
    const auto portal = ckgit::loadDocsPortal(root, config, ckgit::DocsPortalOptions{}, &warnings);
    require(warnings.empty(), "every documentation page belongs to its site's navigation");
    require(portal.sites.size() == 2 && portal.sites[0].entry.id == "hosting" && portal.sites[1].entry.id == "ckdocs",
            "the portal's two sites");

    const auto& hosting = portal.sites[0].model;
    require(hosting.title == "ck-git-hosting" && hosting.pages[hosting.home].source == "README.md" &&
                hosting.nav.size() == 5 && hosting.nav[0].title == "Home" && hosting.nav[1].title == "Guides" &&
                hosting.nav[2].title == "Server" && hosting.nav[3].title == "CI" && hosting.nav[4].title == "Reference",
            "the ck-git-hosting site: title, home, and task-based tabs");
    require(std::none_of(hosting.pages.begin(), hosting.pages.end(),
                         [](const ckgit::DocsPage& page) { return page.source.starts_with("docs/ckdocs/"); }),
            "the ckdocs manual is not part of the ck-git-hosting site");
    const auto& guides = hosting.nav[1].children;
    require(!guides.empty() && guides[0].page.has_value() &&
                hosting.pages[*guides[0].page].source == "docs/guides/quickstart.md",
            "the user guides begin with quickstart");

    const auto& manual = portal.sites[1].model;
    require(manual.title == "ckdocs" && manual.pages[manual.home].source == "docs/ckdocs/README.md" &&
                !manual.config.logo.empty() && manual.config.logo != config.logo,
            "the ckdocs manual has its own home page and logo");
    require(manual.nav.size() == 4 && manual.nav[0].title == "Home" && manual.nav[1].title == "Guide" &&
                manual.nav[2].title == "Diagrams" && manual.nav[3].title == "Reference",
            "the ckdocs manual's tabs");
    std::size_t diagram_pages = 0;
    for (const auto& group : manual.nav[2].children) {
      for (const auto& example : group.children) {
        require(example.page.has_value() && manual.pages[*example.page].source.starts_with("docs/ckdocs/diagrams/"),
                "diagram categories link to individual example pages");
        ++diagram_pages;
      }
    }
    require(diagram_pages == 24, "all supported diagram examples appear in navigation");
  }
}

std::string slurp(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  require(bool(in), "read " + path.string());
  return buffer.str();
}

std::size_t occurrences(std::string_view text, std::string_view needle) {
  std::size_t count = 0;
  for (auto at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + needle.size())) ++count;
  return count;
}

std::string between(const std::string& html, const std::string& open, const std::string& close) {
  const auto start = html.find(open);
  require(start != std::string::npos, "markup present: " + open);
  const auto end = html.find(close, start);
  require(end != std::string::npos, "markup closed: " + close);
  return html.substr(start, end - start);
}

// Every internal href/src of a written page resolves to a file of the site.
void checkInternalReferences(const fs::path& site, const std::string& page, const std::string& html) {
  const auto directory = fs::path(page).parent_path();
  for (const char* attribute : {"href=\"", "src=\""}) {
    for (auto at = html.find(attribute); at != std::string::npos; at = html.find(attribute, at + 1)) {
      const auto start = at + std::strlen(attribute);
      auto value = html.substr(start, html.find('"', start) - start);
      if (value.starts_with("http") || value.starts_with("mailto:") || value.starts_with("#")) continue;
      value = value.substr(0, value.find('#'));
      const auto decoded = ckgit::decodePathSegment(value);
      require(decoded.has_value(), "internal reference is canonically encoded: " + value);
      require(fs::exists((site / directory / *decoded).lexically_normal()), "internal reference from " + page + " resolves: " + value);
    }
  }
}

bool hasTemporaryLeftovers(const fs::path& parent, std::string_view name) {
  for (const auto& entry : fs::directory_iterator(parent)) {
    if (entry.path().filename().string().starts_with(std::string(name) + ".tmp-")) return true;
  }
  return false;
}

void testBuild() {
  Scratch scratch;
  writeFixtureTree(scratch.root);
  write(scratch.root / "docs/a/01-x.md",
        "# X page\n\n[to y](02-y.md#y) [home](../../README.md) [missing](nope.md) [bad anchor](02-y.md#nope) "
        "[dir](../b/) [abs](/docs/z.md) [pdf](../files/spec.pdf) [self](#install) [outside](../../CONTRIBUTING.md) "
        "[sp](my%20page.md) [ext](https://example.test/x#frag)\n\n![flow](../img/flow.png)\n\n"
        "| Figure |\n|---|\n| [![badge](../img/badge.svg \"Badge\")](02-y.md) |\n\n"
        "## Install\n\nText.\n\n### Pair\n\nMore.\n\n## Use\n");
  write(scratch.root / "docs/a/02-y.md", "---\ntitle: Why\nnav_order: 1\n---\n# Y\n\n> [!NOTE]\n> Noted.\n\n- [ ] task\n\n```cpp\nint x;\n```\n");
  write(scratch.root / "docs/a/my page.md", "# My page\n");
  write(scratch.root / "docs/img/flow.png", "PNGDATA");
  write(scratch.root / "docs/img/unref.png", "UNREF");
  write(scratch.root / "docs/img/badge.svg", "<svg/>");
  write(scratch.root / "docs/files/spec.pdf", "%PDF");
  write(scratch.root / "CONTRIBUTING.md", "# Contributing\n");
  write(scratch.root / "docs/site.css", "body{}");
  write(scratch.root / "ckdocs.yml",
        "version: 1\nsite:\n  title: Fixture\n  logo: docs/img/flow.png\n  favicon: docs/img/flow.png\n  stylesheet: docs/site.css\n  footer: \"© Fixture\"\n"
        "  links:\n    - title: Source\n      url: https://example.test/src\n");
  const auto model = ckgit::loadDocsSite(scratch.root, ckgit::readDocsConfig(scratch.root), nullptr);
  const auto site = scratch.root / "site";
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, site, ckgit::DocsBuildOptions{}, &report);
  require(report.pages_written == 8 && report.assets_copied == 4,
          "eight pages; the logo, the stylesheet and three referenced files (one only as a linked image)");
  for (const auto* file : {"index.html", "a/01-x.html", "a/02-y.html", "a/my page.html", "b/index.html", "b/deep/inner.html",
                           "z.html", "hidden.html", "site-index.html", ".ckdocs", "img/flow.png", "img/badge.svg", "files/spec.pdf", "site.css"}) {
    require(fs::is_regular_file(site / file), std::string("written: ") + file);
  }
  require(!fs::exists(site / "img/unref.png"), "an unreferenced file is not copied");
  require(!hasTemporaryLeftovers(scratch.root, "site"), "no temporary directory is left behind");

  const auto x = slurp(site / "a/01-x.html");
  checkInternalReferences(site, "a/01-x.html", x);
  require(contains(x, "<link rel=\"icon\" href=\"../img/flow.png\">"), "nested pages resolve the favicon relative to the page");
  require(contains(x, "<title>X page · Fixture</title>") && contains(x, "<link rel=\"stylesheet\" href=\"../site.css\">"),
          "title and the extra stylesheet, relative to the page");
  require(contains(x, "href=\"02-y.html#y\"") && contains(x, "href=\"../index.html\"") && contains(x, "href=\"../b/index.html\"") &&
              contains(x, "href=\"../z.html\"") && contains(x, "href=\"../files/spec.pdf\"") && contains(x, "href=\"#install\"") &&
              contains(x, "href=\"my%20page.html\"") && contains(x, "src=\"../img/flow.png\" alt=\"flow\""),
          "page, directory, absolute, file, fragment and encoded links resolve relative to the page");
  require(contains(x, "<td class=\"align-left\"><a href=\"02-y.html\"><img src=\"../img/badge.svg\" title=\"Badge\" alt=\"badge\" loading=\"lazy\"></a></td>"),
          "a linked image in a table cell links to the page and shows the copied image");
  require(contains(x, "[missing](nope.md)") && contains(x, "[outside](../../CONTRIBUTING.md)") && !contains(x, "nope.html"),
          "links to nothing stay text");
  require(report.broken_links.size() == 2 && contains(report.broken_links[0], "docs/a/01-x.md:3: link target 'nope.md' is not a page") &&
              contains(report.broken_links[1], "'../../CONTRIBUTING.md' is not a page"),
          "broken links are reported with their page");
  require(report.broken_anchors.size() == 1 && contains(report.broken_anchors[0], "docs/a/01-x.md:3: '#nope' names no heading on docs/a/02-y.md"),
          "a fragment that names no heading is reported; #y and #install are fine");
  const auto tabs = between(x, "<nav class=\"tabs\"", "</nav>");
  require(contains(tabs, "<a class=\"tab-link\" href=\"../index.html\">Home</a>") &&
              contains(tabs, "<details class=\"tab-menu is-active\"><summary><span>A</span>") &&
              contains(tabs, "<a class=\"tab-link\" href=\"../b/index.html\">Bee</a><details class=\"tab-menu\"><summary aria-label=\"Bee\"><svg") &&
              !contains(tabs, ">Overview</a>") &&
              contains(tabs, "<a class=\"tab-link\" href=\"../z.html\">Zed page</a>"),
          "page tabs stay links, category tabs disclose their pages, and one with an index links to it beside its menu");
  const auto aside = between(x, "<aside class=\"sidebar\">", "</aside>");
  require(contains(aside, "<p class=\"side-title\">A</p>") && contains(aside, "<a href=\"02-y.html\">Why</a>") &&
              contains(aside, "<a href=\"01-x.html\" aria-current=\"page\">X page</a>") && occurrences(aside, "aria-current") == 1,
          "the sidebar lists the active tab's pages and marks the current one");
  require(contains(aside, "<li><a href=\"#install\">Install</a><ul><li><a href=\"#pair\">Pair</a></li></ul></li><li><a href=\"#use\">Use</a></li>"),
          "the outline nests h3 under h2");
  require(contains(x, "<nav class=\"crumbs\" aria-label=\"Breadcrumb\"><ol><li><a href=\"02-y.html\">A</a></li><li aria-current=\"page\">X page</li></ol></nav>"),
          "breadcrumbs: tab, page");
  require(contains(x, "rel=\"prev\" href=\"02-y.html\"") && contains(x, "rel=\"next\" href=\"my%20page.html\""), "previous and next follow reading order");
  require(contains(x, "<img src=\"../img/flow.png\" alt=\"\">") && contains(x, "<a href=\"https://example.test/src\" rel=\"noopener\">Source</a>") &&
              contains(x, "© Fixture") && contains(x, "Built with ckdocs") && contains(x, "<a href=\"../site-index.html\">Site index</a>"),
          "logo, header links, footer, site index link");
  require(contains(x, "<input class=\"nav-switch\" id=\"nav-toggle\" type=\"checkbox\">") && contains(x, "class=\"theme-toggle\""),
          "the sidebar keeps its no-script checkbox and the theme control enhances the shell");

  const auto home = slurp(site / "index.html");
  checkInternalReferences(site, "index.html", home);
  require(contains(home, "<link rel=\"icon\" href=\"img/flow.png\">"), "the home page uses the shared logo as its favicon");
  require(contains(home, "<title>Fixture home · Fixture</title>") && !contains(home, "class=\"crumbs\"") &&
              !contains(home, "rel=\"prev\"") && contains(home, "rel=\"next\" href=\"a/02-y.html\"") &&
              contains(home, "<a href=\"site-index.html\">Site index</a>") && contains(home, "<summary><span>A</span>"),
          "the home page: no breadcrumbs, no previous, links from the root");
  const auto y = slurp(site / "a/02-y.html");
  require(contains(y, "class=\"alert alert-note\"") && contains(y, "task-list-item") && contains(y, "<span class=\"hl-k\">int</span>"),
          "alerts, task lists and highlighting reach the site");
  const auto last = slurp(site / "z.html");
  require(!contains(last, "rel=\"next\"") && contains(last, "rel=\"prev\""), "the last page has no next");
  const auto index = slurp(site / "site-index.html");
  checkInternalReferences(site, "site-index.html", index);
  require(contains(index, "<link rel=\"icon\" href=\"img/flow.png\">"), "the generated site index has the favicon");
  require(contains(index, "<title>Site index · Fixture</title>") && contains(index, "<h2>A</h2>") && contains(index, "<h2>Bee</h2>") &&
              contains(index, "<h2>Other pages</h2>") && contains(index, "href=\"hidden.html\">Hidden</a>") &&
              contains(index, "href=\"a/01-x.html#install\">Install</a>") && contains(index, "href=\"b/deep/inner.html\">Inner</a>"),
          "the site index lists every tab, page, heading, and unlisted page");
  const auto marker = slurp(site / ".ckdocs");
  require(contains(marker, "version=2\n") && contains(marker, "pages=8\n"), "the marker records the site");

  // Rebuilding: refused without --clean, replaced with it, never touching foreign directories.
  bool refused = false;
  try {
    ckgit::buildDocsSite(model, site, ckgit::DocsBuildOptions{}, nullptr);
  } catch (const std::runtime_error& error) {
    refused = contains(error.what(), "use --clean");
  }
  require(refused && fs::is_regular_file(site / "index.html") && !hasTemporaryLeftovers(scratch.root, "site"),
          "a second build without --clean is refused and leaves the site");
  write(site / "stale.html", "old");
  ckgit::DocsBuildOptions clean;
  clean.clean = true;
  ckgit::buildDocsSite(model, site, clean, &report);
  require(slurp(site / "stale.html") == "old" && report.kept == std::vector<std::string>{"stale.html"} &&
              fs::is_regular_file(site / ".ckdocs") && report.pages_written == 8 && !hasTemporaryLeftovers(scratch.root, "site"),
          "--clean replaces the previous site and keeps what ckdocs did not write");
  fs::remove(site / "stale.html");
  fs::create_directories(scratch.root / "other");
  write(scratch.root / "other/x.txt", "keep");
  bool foreign = false;
  try {
    ckgit::buildDocsSite(model, scratch.root / "other", clean, nullptr);
  } catch (const std::runtime_error& error) {
    foreign = contains(error.what(), "not written by ckdocs");
  }
  require(foreign && fs::is_regular_file(scratch.root / "other/x.txt") && !hasTemporaryLeftovers(scratch.root, "other"),
          "a directory without the marker is refused untouched, even with --clean");
  bool not_directory = false;
  try {
    ckgit::buildDocsSite(model, scratch.root / "other/x.txt", clean, nullptr);
  } catch (const std::runtime_error& error) {
    not_directory = contains(error.what(), "is not a directory");
  }
  require(not_directory, "a file in the way is an error");
  fs::create_directories(scratch.root / "empty");
  ckgit::buildDocsSite(model, scratch.root / "empty", ckgit::DocsBuildOptions{}, nullptr);
  require(fs::is_regular_file(scratch.root / "empty/index.html"), "an empty directory is filled without --clean");
}

// One unusable file does not stop a site: a page over the 512 KiB limit or
// not UTF-8 is left out with a warning (and dropped from nav), and links to it
// say why. Broken links are reported once per page and target with the lines
// they are on, counted past front matter; a linked file that would overwrite
// a page is that link's problem; repeated bad fragments are counted.
void testFindingsAndLeftOutPages() {
  Scratch scratch;
  write(scratch.root / "docs/index.md", "# Home\n\n[links](links.md)\n");
  write(scratch.root / "docs/big.md", "# Big\n\n" + std::string(ckgit::kMaximumMarkdownInputBytes, 'x') + "\n");
  write(scratch.root / "docs/bad.md", "# Bad \xff\n");
  write(scratch.root / "docs/page.md", "# Page\n");
  write(scratch.root / "docs/page.html", "<p>generated</p>\n");
  write(scratch.root / "docs/links.md",
        "---\ntitle: Links\n---\n"
        "# Links\n"
        "[a](nope.md) and [b](nope.md)\n"
        "[big](big.md)\n"
        "[again](nope.md) [frag](page.md#none) [frag](page.md#none)\n"
        "[raw](page.html)\n");
  write(scratch.root / "ckdocs.yml",
        "version: 1\nsite:\n  title: Findings\nnav:\n  - title: Home\n    page: docs/index.md\n  - title: Big\n    page: docs/big.md\n"
        "  - title: Rest\n    pages: [docs/links.md, docs/page.md]\n  - title: Broken\n    pages: [docs/bad.md]\n");
  std::vector<std::string> warnings;
  const auto model = ckgit::loadDocsSite(scratch.root, ckgit::readDocsConfig(scratch.root), &warnings);
  require(model.skipped.size() == 2 && model.skipped.at("docs/big.md") == "exceeds the 512 KiB page limit" &&
              model.skipped.at("docs/bad.md") == "is not valid UTF-8",
          "the unusable files are left out with their reasons");
  require(std::any_of(warnings.begin(), warnings.end(), [](const std::string& warning) {
            return warning.starts_with("docs/big.md: exceeds the 512 KiB page limit; left out of the site");
          }),
          "leaving a page out is a warning");
  require(model.pages.size() == 3 && model.nav.size() == 2 && model.nav[0].title == "Home" && model.nav[1].title == "Rest",
          "nav entries for left-out pages are dropped, and a section left empty with them");

  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, scratch.root / "site", ckgit::DocsBuildOptions{}, &report);
  const std::vector<std::string> expected{
      "docs/links.md:5: link target 'nope.md' is not a page of this site (3 links; also line 7)",
      "docs/links.md:6: link target 'big.md' was left out of the site: it exceeds the 512 KiB page limit",
      "docs/links.md:8: link target 'page.html' would overwrite the page 'page.html'"};
  require(report.broken_links == expected, "broken links are grouped per target with their lines: " +
                                               (report.broken_links.empty() ? std::string() : report.broken_links[0]));
  require(report.broken_anchors.size() == 1 &&
              report.broken_anchors[0] == "docs/links.md:7: '#none' names no heading on docs/page.md (2 links)",
          "a repeated bad fragment is reported once with its count");

  write(scratch.root / "docs/index.md", "# Home\n" + std::string(ckgit::kMaximumMarkdownInputBytes, 'x') + "\n");
  require(contains(loadError(scratch.root, ckgit::readDocsConfig(scratch.root)),
                   "the home page 'docs/index.md' exceeds the 512 KiB page limit"),
          "a site cannot leave its home page out");
}

// site.url: validated and given a trailing slash; with it a build writes
// Both representations share content and resolution, including relocated home
// pages, assets, fragments, fenced code and landing metadata. Disabling the
// feature removes every generated representation/link while retaining HTML.
void testMarkdownPages() {
  Scratch scratch;
  write(scratch.root / "README.md", "---\ntitle: Welcome\nauthor: A Person\n---\n# Home\n\n[guide](docs/nested/guide.md#use)\n");
  write(scratch.root / "docs/nested/guide.md",
        "---\ndescription: Page summary\n---\n# Guide\n\n## Use\n\n"
        "[home](../../README.md#home) [clean](/nested/child) [self](#use)\n\n"
        "![figure](../image.png) [PDF](../files/a%20b.pdf)\n\n"
        "**Bold** and *emphasis* with `a < b` and escaped \\[label\\].\n\n"
        "> A quote with a [child](child.md).\n\n- [x] Task\n- List\n  - Nested\n\n"
        "> [!NOTE]\n> Remember the boundary.\n\n\\- literal list marker\n\n<script>literal</script>\n\n"
        "| Key | Value |\n| --- | --- |\n| A | [child](child.md) |\n\n"
        "````markdown\n[code](never-rewrite.md)\n\n\n```\n````\n\n"
        "```mermaid\nflowchart LR\n  A --> B\n```\n");
  write(scratch.root / "docs/nested/child.md", "# Child\n");
  write(scratch.root / "docs/image.png", "PNG");
  write(scratch.root / "docs/files/a b.pdf", "%PDF");
  write(scratch.root / "ckdocs.yml", "version: 1\nsite:\n  title: Test\n  url: https://example.test/project/\n");
  const auto model = ckgit::loadDocsSite(scratch.root, ckgit::readDocsConfig(scratch.root), nullptr);
  const auto out = scratch.root / "site";
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, out, ckgit::DocsBuildOptions{}, &report);
  require(report.broken_links.empty() && report.broken_anchors.empty(), "valid source links and fragments");
  const auto html = slurp(out / "nested/guide.html");
  require(contains(html, "<link rel=\"describedby\" href=\"../llms.txt\" type=\"text/plain\">") &&
              contains(html, "<link rel=\"alternate\" type=\"text/markdown\" href=\"guide.html.md\">") &&
              contains(html, "href=\"guide.html.md\" title=\"Read this page as plain Markdown\">Markdown</a>"),
          "nested discovery and a subtle plain-Markdown footer link");
  const auto md = slurp(out / "nested/guide.html.md");
  require(contains(md, "# Guide") && contains(md, "## Use") && !contains(md, "description:") &&
              !contains(md, "<nav") && !contains(md, "Built with ckdocs"), "Markdown contains article content, without front matter or shell");
  require(contains(md, "[home](<../index.html.md#home>)") && contains(md, "[clean](<child.html.md>)") &&
              contains(md, "[self](<#use>)") && contains(md, "![figure](<../image.png>)") &&
              contains(md, "[PDF](<../files/a%20b.pdf>)"), "published Markdown links resolve to Markdown pages and copied assets");
  require(contains(md, "**Bold**") && contains(md, "*emphasis*") && contains(md, "`a < b`") &&
              contains(md, "> A quote with a [child](<child.html.md>)") && contains(md, "- [x]") &&
              contains(md, "| A | [child](<child.html.md>) |"), "formatting, quotes, tasks and tables remain Markdown");
  require(contains(md, "> [!NOTE]\n> Remember the boundary.") && contains(md, "\\- literal list marker") &&
              contains(md, "\\<script\\>literal\\</script\\>"), "alerts and literal Markdown/HTML retain their meaning");
  require(contains(md, "````markdown\n[code](never-rewrite.md)\n\n\n```\n````") &&
              contains(md, "```mermaid\nflowchart LR\n  A --> B\n```"), "code and Mermaid source survive literally, including blank lines and nested fences");
  require(contains(slurp(out / "index.html.md"), "[guide](<nested/guide.html.md#use>)") &&
              contains(slurp(out / "index.html.md"), "A Person"), "relocated home links and author content");
  require(contains(slurp(out / "site-index.html.md"), "nested/guide.html.md#use"), "the generated site index has a Markdown view too");
  const auto index_html = slurp(out / "site-index.html");
  require(contains(between(index_html, "<footer class=\"site\">", "</footer>"),
                   ">Markdown</a><a href=\"llms.txt\" title=\"Read the documentation index for agents\">llms.txt</a>"),
          "the site index links to llms.txt immediately after Markdown");
  require(!contains(between(html, "<footer class=\"site\">", "</footer>"), ">llms.txt</a>"),
          "the llms.txt footer link is specific to the site index");
  checkInternalReferences(out, "nested/guide.html", html);
  checkInternalReferences(out, "site-index.html", index_html);

  write(scratch.root / "docs/public/nested/guide.html.md", "collision");
  auto collision_config = ckgit::readDocsConfig(scratch.root);
  collision_config.stylesheet = "docs/public/nested/guide.html.md";
  bool refused = false;
  try { ckgit::buildDocsSite(ckgit::loadDocsSite(scratch.root, collision_config, nullptr), scratch.root / "collision", {}, nullptr); }
  catch (const std::runtime_error& error) { refused = contains(error.what(), "would overwrite the generated Markdown page"); }
  require(refused && !fs::exists(scratch.root / "collision"), "a copied asset cannot overwrite a generated Markdown page");

  auto disabled = ckgit::readDocsConfig(scratch.root);
  disabled.llms = false;
  ckgit::DocsBuildOptions clean;
  clean.clean = true;
  ckgit::buildDocsSite(ckgit::loadDocsSite(scratch.root, disabled, nullptr), out, clean, &report);
  require(fs::is_regular_file(out / "sitemap.xml") && !fs::exists(out / "llms.txt") &&
              !fs::exists(out / "index.html.md") && !fs::exists(out / "nested/guide.html.md") &&
              !fs::exists(out / "site-index.html.md"), "disabling llms removes old generated files but keeps the sitemap");
  const auto disabled_html = slurp(out / "nested/guide.html");
  require(!contains(disabled_html, "rel=\"describedby\"") && !contains(disabled_html, "rel=\"alternate\"") &&
              !contains(disabled_html, ">Markdown</a>"), "disabled sites omit machine and footer discovery links");
  const auto disabled_index_footer = between(slurp(out / "site-index.html"), "<footer class=\"site\">", "</footer>");
  require(!contains(disabled_index_footer, ">Markdown</a>") && !contains(disabled_index_footer, ">llms.txt</a>"),
          "the llms switch hides both site index footer links");
}

// sitemap.xml (absolute, encoded URLs in nav order, front matter dates as
// lastmod) and llms.txt with absolute links; nav-less pages go under Optional.
void testListings() {
  const auto parse = [](const std::string& url) {
    return ckgit::parseDocsConfig("version: 1\nsite:\n  title: T\n  url: " + url + "\n");
  };
  require(parse("https://example.test/docs").url == "https://example.test/docs/", "a trailing slash is added");
  for (const auto* bad : {"ftp://example.test/", "mailto:a@example.test", "/docs/", "https://example.test/?q=1",
                          "https://example.test/#top", "\"https://exa mple.test/\""}) {
    bool rejected = false;
    try {
      parse(bad);
    } catch (const std::exception&) {
      rejected = true;
    }
    require(rejected, std::string("site.url is rejected: ") + bad);
  }

  Scratch scratch;
  write(scratch.root / "docs/index.md", "# Home\n");
  write(scratch.root / "docs/guide.md", "---\ndescription: How to [start]\ndate: 2026-10-01\n---\n# Guide & more\n");
  write(scratch.root / "docs/my page.md", "# Spaced\n\nFirst sentence here. Second sentence.\n");
  write(scratch.root / "docs/hidden.md", "---\nnav_exclude: true\n---\n# Hidden\n");
  write(scratch.root / "ckdocs.yml", "version: 1\nsite:\n  title: Listed\n  description: All the pages\n"
                                     "  url: https://example.test/docs\n");
  const auto model = ckgit::loadDocsSite(scratch.root, ckgit::readDocsConfig(scratch.root), nullptr);
  ckgit::buildDocsSite(model, scratch.root / "site", ckgit::DocsBuildOptions{}, nullptr);
  const auto sitemap = slurp(scratch.root / "site/sitemap.xml");
  require(sitemap.starts_with("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">") &&
              contains(sitemap, "<url><loc>https://example.test/docs/index.html</loc></url>") &&
              contains(sitemap, "<url><loc>https://example.test/docs/guide.html</loc><lastmod>2026-10-01</lastmod></url>") &&
              contains(sitemap, "<loc>https://example.test/docs/my%20page.html</loc>") &&
              contains(sitemap, "<loc>https://example.test/docs/hidden.html</loc>") && !contains(sitemap, "site-index"),
          "the sitemap lists every page by absolute URL: " + sitemap);
  const auto llms = slurp(scratch.root / "site/llms.txt");
  require(llms.starts_with("# Listed\n\n> All the pages\n") &&
              contains(llms, "- [Guide & more](https://example.test/docs/guide.html.md): How to \\[start\\]\n") &&
              contains(llms, "- [Spaced](https://example.test/docs/my%20page.html.md): First sentence here.\n") &&
              contains(llms, "## Optional\n\n- [Hidden](https://example.test/docs/hidden.html.md)\n"),
          "llms.txt lists tabs, absolute links, descriptions and Optional pages: " + llms);

  write(scratch.root / "ckdocs.yml", "version: 1\nsite:\n  title: Listed\n");
  write(scratch.root / "docs/llms.txt", "mine\n");
  write(scratch.root / "docs/index.md", "# Home\n\n[mine](llms.txt)\n");
  const auto relative = ckgit::loadDocsSite(scratch.root, ckgit::readDocsConfig(scratch.root), nullptr);
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(relative, scratch.root / "site2", ckgit::DocsBuildOptions{}, &report);
  require(!fs::exists(scratch.root / "site2/sitemap.xml") && contains(slurp(scratch.root / "site2/llms.txt"), "(guide.html.md)"),
          "without site.url: no sitemap, relative llms.txt links");
  require(report.broken_links.size() == 1 && contains(report.broken_links[0], "would overwrite the generated 'llms.txt'"),
          "a linked file cannot replace a generated one");
}

// Everything the search of a site can load, as one text.
std::string searchIndex(const fs::path& site) {
  std::set<fs::path> files;
  for (const auto& entry : fs::recursive_directory_iterator(site / "_ckdocs-search")) {
    if (entry.is_regular_file()) files.insert(entry.path());
  }
  std::string text;
  for (const auto& file : files) text += slurp(file);
  return text;
}

// What the index holds; how it is written is docs_search_tests.cpp's subject,
// and how it is read docs_search_test.mjs's.
void testSearch() {
  Scratch scratch;
  std::string long_paragraph;
  while (long_paragraph.size() < 5000) long_paragraph += "lorem ipsum ";
  write(scratch.root / "README.md",
        "A lead paragraph before any heading, mentioning zephyrxyz uniquely here.\n\n"
        "# Home\n\nIntro text for the first section.\n\n"
        "## Alpha\n\nAlpha section body.\n\n"
        "## Beta\n\n" + long_paragraph + "final\n");
  write(scratch.root / "hidden.md", "---\nnav_exclude: true\n---\n# Hidden page\n\nHidden body text.\n");
  write(scratch.root / "notes/extra.md", "---\ndescription: Checks a \"relative\" data-index\n---\n"
                                         "# Extra notes\n\nA nested page, for checking a relative data-index.\n");

  ckgit::DocsConfig config;
  config.title = "Fixture";
  config.search = true;
  const auto model = ckgit::loadDocsSite(scratch.root, config, nullptr);
  const auto site = scratch.root / "site";
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, site, ckgit::DocsBuildOptions{}, &report);
  require(report.warnings.empty(), "no warning");
  require(fs::is_regular_file(site / "_ckdocs-search/index.js"), "search: true writes the index");
  const auto index = searchIndex(site);
  require(contains(index, "[\"Home\",\"index.html\",\"\",[],[[\"\",\"\",\"A lead paragraph before any heading, mentioning zephyrxyz uniquely here. "
                          "Intro text for the first section.\"],[\"alpha\",\"Alpha\",\"Alpha section body.\"],[\"beta\",\"Beta\",\"lorem ipsum "),
          "a page's own text, then a section per heading: " + index.substr(0, 2000));
  require(contains(index, "lorem ipsum final\"]]]"), "a long section is there to its last word");
  require(contains(index, "[\"Extra notes\",\"notes/extra.html\",\"Checks a \\\"relative\\\" data-index\",[],"),
          "a page's description travels in its entry");
  const auto index_page = slurp(site / "site-index.html");
  require(contains(index_page, "notes/extra.html\">Extra notes</a><p class=\"index-description\">Checks a &quot;relative&quot; data-index</p>"),
          "the site index shows a page's description under its link, escaped");
  require(!contains(between(index_page, "index.html\">Home</a>", "</li>"), "index-description"),
          "a page without a description shows none");
  require(contains(index, "[\"Hidden page\",\"hidden.html\""),
          "a page excluded from navigation (nav_exclude) is still part of the site and found");

  // Disabled by default: no index, and no search markup on the page. A
  // separate model, loaded without search: true -- model.config.search is
  // fixed at load time, so building the *same* model twice would write the
  // index into both output directories regardless of where it is built.
  ckgit::DocsConfig plain_config;
  plain_config.title = "Fixture";
  const auto plain_model = ckgit::loadDocsSite(scratch.root, plain_config, nullptr);
  ckgit::DocsBuildReport plain_report;
  const auto plain_site = scratch.root / "plain";
  ckgit::buildDocsSite(plain_model, plain_site, ckgit::DocsBuildOptions{}, &plain_report);
  require(!fs::exists(plain_site / "_ckdocs-search"), "the index is only written when search: true");
  const auto plain_home = slurp(plain_site / "index.html");
  require(!contains(plain_home, "<input type=\"search\"") && !contains(plain_home, "data-index=") &&
              !contains(plain_home, "fetch("),
          "search off emits neither its input nor its index loader");

  // Enabled: the input, its noscript fallback, and the script are present;
  // the input's data-index is relative to the page the same way any other
  // page-to-root reference is.
  const auto home = slurp(site / "index.html");
  require(contains(home, "<div class=\"search-panel\" id=\"ckdocs-search-panel\" hidden><input type=\"search\" id=\"ckdocs-search\"") &&
              contains(home, " data-index=\"_ckdocs-search/index.js\">"),
          "the root page's search input points at the index directly");
  require(contains(home, "<noscript><a href=\"site-index.html\">Site index</a></noscript>"),
          "the no-script fallback links to the site index");
  require(contains(home, "aria-label=\"Open search\"") &&
              contains(home, "aria-expanded=\"false\" aria-controls=\"ckdocs-search-panel\" hidden>"),
          "search starts as a labelled collapsed disclosure, enhanced only when script runs");
  require(contains(home, "<script>") && contains(home, "getElementById('ckdocs-search')"),
          "the inline search script is embedded in the page");
  const auto hidden_page = slurp(site / "hidden.html");
  require(contains(hidden_page, "data-index=\"_ckdocs-search/index.js\""),
          "a root-level page's data-index points at the index directly, like any other page-relative reference");
  const auto nested_page = slurp(site / "notes/extra.html");
  require(contains(nested_page, "data-index=\"../_ckdocs-search/index.js\""),
          "a nested page's data-index climbs back to the site root, like any other page-relative reference");
}

// Front matter ckdocs reads for the page head and byline, another tool's
// declared keys carried through, and the warnings (and so --strict) that
// separate a declared key from a typo.
void testFrontMatter() {
  Scratch scratch;
  write(scratch.root / "README.md",
        "---\ntitle: Home\nauthor: C. Klukas\ndate: 2026-08-09\nformat: pdf\n---\n# Home\n\nBody text.\n");
  write(scratch.root / "hostile.md",
        "---\nauthor: \"<script>alert('x')</script> & co\"\nformat: \"a\\\"b<c>&'d\"\npdf.theme: \"\\\"><script>\"\n---\n"
        "Text before any heading.\n\n# Later heading\n");
  write(scratch.root / "dated.md", "---\ndate: 2024-02-29\nformat: \"two\\nlines\"\npdf.theme: " + std::string(1025, 't') +
                                         "\n---\n# Dated\n");
  write(scratch.root / "plain.md", "# Plain\n\nNo front matter.\n");

  ckgit::DocsConfig config;
  config.title = "Fixture";
  config.search = true;
  config.foreign_front_matter_keys = {"format", "pdf.theme"};
  std::vector<std::string> warnings;
  const auto model = ckgit::loadDocsSite(scratch.root, config, &warnings);
  require(warnings.empty(), "declared foreign keys, author and date raise no warning -- --strict and check pass");
  const auto& home = pageNamed(model, "README.md");
  require(home.author == "C. Klukas" && home.date == "2026-08-09" &&
              home.foreign_front_matter == std::vector<std::pair<std::string, std::string>>{{"format", "pdf"}},
          "author, date and the declared key are read");
  const auto& hostile = pageNamed(model, "hostile.md");
  require(hostile.author == "<script>alert('x')</script> & co" &&
              hostile.foreign_front_matter == std::vector<std::pair<std::string, std::string>>{{"format", "a\"b<c>&'d"},
                                                                                               {"pdf.theme", "\"><script>"}},
          "values are kept exactly as parsed, in file order");
  const auto& dated = pageNamed(model, "dated.md");
  require(dated.date == "2024-02-29" && dated.foreign_front_matter.empty(),
          "a leap day is a date; a foreign value with a newline or over 1024 bytes is accepted silently but not carried");

  // Undeclared: the same keys warn, exactly as any unknown key does.
  std::vector<std::string> undeclared_warnings;
  ckgit::DocsConfig undeclared = config;
  undeclared.foreign_front_matter_keys = {"pdf.theme"};
  static_cast<void>(ckgit::loadDocsSite(scratch.root, undeclared, &undeclared_warnings));
  require(undeclared_warnings.size() == 3 &&
              std::all_of(undeclared_warnings.begin(), undeclared_warnings.end(),
                          [](const std::string& warning) { return contains(warning, "unknown front matter key 'format' ignored"); }),
          "a key the config does not declare still warns on every page, so --strict and check still fail on it");

  // Values ckdocs cannot use are warned about and dropped.
  Scratch invalid;
  std::string pages;
  const std::vector<std::string> bad_dates{"2026-02-29", "1900-02-29", "2026-13-01", "2026-00-10", "2026-04-31", "2026-01-00",
                                           "2026-8-9",   "26-08-09",   "2026/08/09", "2026-08-09T10:00", "+026-08-09", "２026-08-09"};
  for (std::size_t index = 0; index < bad_dates.size(); ++index) {
    write(invalid.root / ("d" + std::to_string(index) + ".md"), "---\ndate: \"" + bad_dates[index] + "\"\n---\n# D\n");
  }
  write(invalid.root / "README.md", "---\nauthor: \"\"\ndate: 2000-02-29\n---\n# Home\n");
  write(invalid.root / "long.md", "---\nauthor: " + std::string(129, 'a') + "\n---\n# Long\n");
  write(invalid.root / "control.md", "---\nauthor: \"a\\tb\"\n---\n# Control\n");
  std::vector<std::string> invalid_warnings;
  const auto rejected = ckgit::loadDocsSite(invalid.root, ckgit::DocsConfig{}, &invalid_warnings);
  for (std::size_t index = 0; index < bad_dates.size(); ++index) {
    const auto& page = pageNamed(rejected, "d" + std::to_string(index) + ".md");
    require(page.date.empty() && std::count(invalid_warnings.begin(), invalid_warnings.end(),
                                             page.source + ": date '" + bad_dates[index] + "' is not a YYYY-MM-DD calendar date; ignored") == 1,
            "not a calendar date: " + bad_dates[index]);
  }
  require(pageNamed(rejected, "README.md").date == "2000-02-29" && pageNamed(rejected, "README.md").author.empty(),
          "2000 is a leap year; an empty author is dropped");
  for (const auto* source : {"README.md", "long.md", "control.md"}) {
    require(pageNamed(rejected, source).author.empty() &&
                std::count(invalid_warnings.begin(), invalid_warnings.end(),
                           std::string(source) + ": front matter author is empty, too long, or has control characters; ignored") == 1,
            std::string("an unusable author is warned about and dropped: ") + source);
  }
  require(invalid_warnings.size() == bad_dates.size() + 3, "nothing else is reported");

  // The built pages: meta tags in the head, a byline under the title.
  const auto site = scratch.root / "site";
  ckgit::buildDocsSite(model, site, ckgit::DocsBuildOptions{}, nullptr);
  const auto index = slurp(site / "index.html");
  const auto head = between(index, "<head>", "</head>");
  require(contains(head, "<meta name=\"author\" content=\"C. Klukas\"><meta name=\"date\" content=\"2026-08-09\">"
                         "<meta name=\"front-matter:format\" content=\"pdf\">"),
          "author, date and the foreign key are meta tags, the foreign one namespaced");
  require(contains(index, "<article><h1 id=\"home\">Home</h1>\n<p class=\"byline\"><span class=\"author\">C. Klukas</span> · "
                          "<time datetime=\"2026-08-09\">2026-08-09</time></p>\n<p>Body text.</p>"),
          "the byline sits right under the leading heading");
  const auto hostile_page = slurp(site / "hostile.html");
  require(contains(hostile_page, "<meta name=\"author\" content=\"&lt;script&gt;alert(&#39;x&#39;)&lt;/script&gt; &amp; co\">"
                                 "<meta name=\"front-matter:format\" content=\"a&quot;b&lt;c&gt;&amp;&#39;d\">"
                                 "<meta name=\"front-matter:pdf.theme\" content=\"&quot;&gt;&lt;script&gt;\">"),
          "hostile values are escaped in the head");
  require(contains(hostile_page, "<article><p class=\"byline\"><span class=\"author\">&lt;script&gt;alert(&#39;x&#39;)&lt;/script&gt; "
                                 "&amp; co</span></p>\n<p>Text before any heading.</p>") &&
              !contains(hostile_page, "<script>alert") && !contains(hostile_page, "\"><script>"),
          "without a leading heading the byline opens the article; nothing hostile becomes markup");
  const auto dated_page = slurp(site / "dated.html");
  require(contains(dated_page, "<p class=\"byline\"><time datetime=\"2024-02-29\">2024-02-29</time></p>") &&
              !contains(dated_page, "<meta name=\"author\"") && !contains(dated_page, "front-matter:"),
          "only the parts present are shown; an uncarried value has no meta tag");
  const auto plain = slurp(site / "plain.html");
  require(!contains(plain, "class=\"byline\"") && !contains(plain, "<meta name=\"author\"") && !contains(plain, "<meta name=\"date\""),
          "a page without author or date has neither byline nor meta tags");
  require(!contains(slurp(site / "site-index.html"), "<meta name=\"author\""), "the site index carries no page's metadata");
  const auto search = searchIndex(site);
  require(contains(search, "[[\"\",\"\",\"Body text.\"]]]") && !contains(search, "Klukas"), "the byline is no part of a page's text");
}

void testMermaidArtifacts() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const auto out = scratch.root / "site";
  write(root / "docs/README.md", "# Home\n\n```mermaid\nflowchart TD\nA --> B\n```\n");
  write(root / "docs/nested/guide.md", "# Guide\n\n> ```mermaid\n> flowchart TD\n> A --> B\n> ```\n\n"
        "~~~mermaid\nflowchart TD\nA --> B\n~~~\n\n```mermaid\nbad diagram\n```\n");
  const auto model = ckgit::loadDocsSite(root, {}, nullptr);
  ckgit::DocsBuildOptions options;
  ckgit::DocsBuildReport report;
  int renders = 0;
  options.mermaid_renderer = [&](std::string_view source) {
    ++renders;
    if (source == "bad diagram\n") throw std::runtime_error("unknown diagram type");
    require(source == "flowchart TD\nA --> B\n", "nested Mermaid fences are deindented");
    return ckgit::DocsDiagram{"<svg>light</svg>", "<svg>dark</svg>", "A < B & \"quoted\"", {"line 2: test warning"}};
  };
  ckgit::buildDocsSite(model, out, options, &report);
  require(renders == 2 && report.diagrams_rendered == 3 && report.assets_generated == 2, "diagrams are rendered once and SVGs deduplicated across pages");
  require(report.warnings.size() == 4, "cached warnings reach every occurrence; fatal errors are reported");
  require(contains(report.warnings.back(), "docs/nested/guide.md: Mermaid diagram 3: unknown diagram type"), "error identifies page and diagram");
  const auto home = slurp(out / "index.html");
  const auto nested = slurp(out / "nested/guide.html");
  require(contains(home, "src=\"_ckdocs-mermaid/") && contains(nested, "src=\"../_ckdocs-mermaid/"), "generated URLs are relative to each page");
  require(contains(nested, "media=\"(prefers-color-scheme: dark)\"") && contains(nested, "srcset=\"../_ckdocs-mermaid/"), "dark SVG has a relative source");
  require(contains(home, "alt=\"A &lt; B &amp; &quot;quoted&quot;\""), "diagram alt text is escaped");
  require(contains(nested, "<pre><code class=\"language-mermaid\">bad diagram"), "failed diagrams retain their source");
  for (const auto& entry : fs::directory_iterator(out / "_ckdocs-mermaid")) {
    const auto bytes = slurp(entry.path());
    require(bytes == "<svg>light</svg>" || bytes == "<svg>dark</svg>", "SVG bytes are copied exactly");
  }
  options.clean = true;
  options.mermaid_renderer = {};
  ckgit::buildDocsSite(model, out, options, &report);
  require(contains(slurp(out / "index.html"), "<pre><code class=\"language-mermaid\">") &&
          !fs::exists(out / "_ckdocs-mermaid"), "without renderer fences remain code, and clean removes obsolete generated assets");
  const auto previous = slurp(out / "index.html");
  options.mermaid_renderer = [](std::string_view) { return ckgit::DocsDiagram{}; };
  bool refused = false;
  try { ckgit::buildDocsSite(model, out, options, &report); } catch (const std::exception&) { refused = true; }
  require(refused && slurp(out / "index.html") == previous, "an invalid SVG result aborts without replacing the existing site");
  write(root / "docs/_ckdocs-mermaid/custom.svg", "<svg/>");
  write(root / "docs/README.md", "# Home\n\n![collision](_ckdocs-mermaid/custom.svg)\n");
  refused = false;
  try { ckgit::buildDocsSite(model, out, options, &report); } catch (const std::exception&) { refused = true; }
  require(refused && slurp(out / "index.html") == previous, "user assets cannot overwrite generated SVGs");
}


// ---- several sites in one build (a portal) ----------------------------------

const std::string kPortalHead = "version: 1\nsite:\n  title: Portal\n";

void testPortalConfig() {
  const auto config = ckgit::parseDocsConfig(
      kPortalHead +
      "  description: Both editions\n"
      "  selector:\n"
      "    icon_size: 24\n"
      "    links:\n"
      "      - title: Another project\n"
      "        url: https://example.test/another/\n"
      "        icon: portal/another.svg\n"
      "home: portal/welcome.md\n"
      "sites:\n"
      "  - id: cpp\n"
      "    title: C++ edition\n"
      "    description: The native port\n"
      "    config: docs/cpp.yml\n"
      "  - id: python-3\n"
      "    title: Python edition\n"
      "    ref: release/1.x\n"
      "    redirect_from_root: true\n");
  require(config.title == "Portal" && config.description == "Both editions" && config.home == "portal/welcome.md" &&
              config.selector.icon_size == 24 && config.selector.links.size() == 1 &&
              config.selector.links[0].title == "Another project" && config.selector.links[0].url == "https://example.test/another/" &&
              config.selector.links[0].icon == "portal/another.svg",
          "a portal keeps site and home");
  require(config.sites.size() == 2 && config.sites[0].id == "cpp" && config.sites[0].title == "C++ edition" &&
              config.sites[0].description == "The native port" && config.sites[0].config == "docs/cpp.yml" &&
              config.sites[0].ref.empty() && !config.sites[0].redirect_from_root,
          "the first site's fields");
  require(config.sites[1].id == "python-3" && config.sites[1].ref == "release/1.x" && config.sites[1].config.empty() &&
              config.sites[1].redirect_from_root,
          "the second site's ref and redirect");
  require(ckgit::parseDocsConfig(kPortalHead).sites.empty(), "no sites: an ordinary config");

  const std::string one = "sites:\n  - id: a\n    title: A\n";
  for (const auto* key : {"source: docs\n", "nav: [README.md]\n", "search: true\n", "exclude: [x]\n",
                          "front_matter:\n  foreign_keys: [permalink]\n", "toc:\n  max_level: 4\n",
                          "markdown:\n  line_numbers: true\n", "i18n:\n  locales: [{lang: de}]\n"}) {
    const std::string name = std::string(key).substr(0, std::string(key).find(':'));
    require(contains(rejection(kPortalHead + key + one), "'" + name + "' belongs to a site's own config when 'sites' is given"),
            "a page-tree key beside sites is rejected: " + name);
  }
  for (const auto* id : {"Cpp", "-x", "a_b", "a.b", "abcdefghijabcdefghijabcdefghijabc", "\"\""}) {
    require(contains(rejection(kPortalHead + "sites:\n  - id: " + id + "\n    title: A\n"), "must be 1 to 32 lowercase letters"),
            std::string("a bad site id is rejected: ") + id);
  }
  require(rejection(kPortalHead + "sites:\n  - id: abcdefghijabcdefghijabcdefghijab\n    title: A\n").empty(), "a 32-byte id is fine");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n    title: A\n  - id: a\n    title: B\n"), "site id 'a' is listed twice"),
          "duplicate ids are rejected");
  std::string nine = kPortalHead + "sites:\n";
  for (int index = 0; index < 9; ++index) nine += "  - id: s" + std::to_string(index) + "\n    title: S\n";
  require(contains(rejection(nine), "more than 8"), "at most eight sites");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n    title: A\n    redirect_from_root: true\n"
                                           "  - id: b\n    title: B\n    redirect_from_root: true\n"),
                   "only one site may set redirect_from_root"),
          "two redirecting sites are rejected");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n"), "a site needs both 'id' and 'title'"), "a title is required");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n    title: A\n    ref: --upload-pack=x\n"), "invalid site ref"),
          "a ref that looks like an option is rejected");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n    title: A\n    ref: a..b\n"), "invalid site ref"), "a range is not a ref");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n    title: A\n    colour: red\n"), "colour"), "unknown site keys are rejected");
  require(contains(rejection(kPortalHead + "sites:\n  - id: a\n    title: A\n    redirect_from_root: yes\n"), "must be true or false"),
          "redirect_from_root is a boolean");

  Scratch scratch;
  write(scratch.root / "README.md", "# Home\n");
  require(contains(loadError(scratch.root, ckgit::parseDocsConfig(kPortalHead + one)), "describes a portal"),
          "loadDocsSite refuses a portal config");
}

void commitAll(const fs::path& root, const std::string& message) {
  git(root, {"add", "-A"});
  git(root, {"-c", "user.email=t@example.invalid", "-c", "user.name=Test", "commit", "-q", "-m", message});
}

std::string portalLoadError(const fs::path& root, const std::string& yaml, const ckgit::DocsPortalOptions& options = {}) {
  try {
    static_cast<void>(ckgit::loadDocsPortal(root, ckgit::parseDocsConfig(yaml), options, nullptr));
    return {};
  } catch (const std::exception& error) {
    return error.what();
  }
}

void testPortalBuild() {
  Scratch scratch;
  const fs::path root = scratch.root / "repo";
  // The Python edition lives on main, as a formerly single-site project.
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: Python docs\nsearch: true\n");
  write(root / "docs/README.md", "# Python home\n\nRead the [guide](guide.md).\n");
  write(root / "docs/guide.md", "# Guide\n\nA [missing](nope.md) page.\n\n## Usage\n");
  git(root, {"init", "-q", "--initial-branch=main"});
  commitAll(root, "python");
  // A branch whose page would land inside the C++ site's directory.
  git(root, {"checkout", "-q", "-b", "clash"});
  write(root / "docs/cpp/clash.md", "# Clash\n");
  commitAll(root, "clash");
  // The C++ edition and the portal live on the branch being built.
  git(root, {"checkout", "-q", "-b", "cpp-work", "main"});
  const std::string portal_yaml =
      "version: 1\n"
      "site:\n"
      "  title: Portal\n"
      "  logo: portal/logo.svg\n"
      "  favicon: portal/logo.svg\n"
      "  description: Both editions\n"
      "  selector:\n"
      "    icon_size: 24\n"
      "    links:\n"
      "      - title: Another project\n"
      "        url: https://example.test/another/\n"
      "        icon: portal/another.svg\n"
      "  footer: \"© Portal\"\n"
      "  links:\n"
      "    - title: Source\n"
      "      url: https://example.test/src\n"
      "home: portal/welcome.md\n"
      "sites:\n"
      "  - id: cpp\n"
      "    title: C++ edition\n"
      "    description: The native port\n"
      "    icon: portal/cpp.svg\n"
      "    config: cpp-docs/ckdocs.yml\n"
      "  - id: python\n"
      "    title: Python edition\n"
      "    icon: portal/python.svg\n"
      "    ref: main\n"
      "    redirect_from_root: true\n";
  write(root / "ckdocs.yml", portal_yaml);
  write(root / "cpp-docs/ckdocs.yml", "version: 1\nsite:\n  title: C++ docs\n  favicon: cpp-docs/icon.svg\nllms: false\nsource: cpp-docs\n");
  write(root / "cpp-docs/icon.svg", "<svg/>");
  write(root / "cpp-docs/README.md", "# C++ home\n\nSee the [API](api.md#calls).\n");
  write(root / "cpp-docs/api.md", "# API\n\n## Calls\n");
  write(root / "portal/welcome.md", "Choose an edition, or start with the [Python guide](/python/guide.html).\n\n"
                                    "![logo](logo.svg) [nowhere](#nowhere)\n");
  write(root / "portal/logo.svg", "<svg/>");
  write(root / "portal/another.svg", "<svg/>");
  write(root / "portal/cpp.svg", "<svg/>");
  write(root / "portal/python.svg", "<svg/>");
  commitAll(root, "portal");

  const auto config = ckgit::readDocsConfig(root);
  const auto out = scratch.root / "out";
  ckgit::DocsBuildReport report;
  std::vector<std::string> warnings;
  fs::path extracted;
  std::string python_guide;
  {
    const auto portal = ckgit::loadDocsPortal(root, config, ckgit::DocsPortalOptions{}, &warnings);
    require(portal.sites.size() == 2 && portal.sites[0].model.title == "C++ docs" && portal.sites[1].model.title == "Python docs",
            "each site reads its own config");
    require(portal.extracted && fs::is_directory(*portal.extracted) && portal.sites[1].model.root.string().starts_with(portal.extracted->string()),
            "the ref is extracted into the portal's private directory");
    require(portal.sites[0].model.root == root, "a site without a ref is rooted at the work tree");
    extracted = *portal.extracted;
    ckgit::buildDocsPortal(portal, out, ckgit::DocsBuildOptions{}, &report);
  }
  require(!fs::exists(extracted), "the extracted ref tree is removed with the model");
  require(warnings.empty(), "no load warnings");
  for (const auto* file : {"index.html", ".ckdocs", "portal/logo.svg", "guide.html", "cpp/index.html", "cpp/api.html",
                           "cpp/site-index.html", "python/index.html", "python/guide.html", "python/site-index.html",
                           "python/_ckdocs-search/index.js"}) {
    require(fs::is_regular_file(out / file), std::string("portal output: ") + file);
  }
  for (const auto* index : {"cpp/site-index.html", "python/site-index.html"}) {
    const auto index_html = slurp(out / index);
    require(contains(between(index_html, "<footer class=\"site\">", "</footer>"),
                     ">Markdown</a><a href=\"../llms.txt\" title=\"Read the documentation index for agents\">llms.txt</a>"),
            "each portal site index links to the covering root llms.txt beside Markdown");
    checkInternalReferences(out, index, index_html);
  }
  const auto portal_llms = slurp(out / "llms.txt");
  require(portal_llms.starts_with("# Portal\n\n> Both editions\n") && contains(portal_llms, "## C++ edition: ") &&
              contains(portal_llms, "(cpp/index.html.md)") && contains(portal_llms, "## Python edition: ") &&
              contains(portal_llms, "(python/guide.html.md)") && !fs::exists(out / "sitemap.xml") &&
              !fs::exists(out / "cpp/llms.txt"),
          "a portal writes one llms.txt for every site and no sitemap without site.url");
  require(!fs::exists(out / "_ckdocs-search") && !fs::exists(out / "site-index.html") && !fs::exists(out / "cpp/_ckdocs-search") &&
              !fs::exists(out / "cpp/.ckdocs") && !fs::exists(out / "python/.ckdocs"),
          "one marker; search only where a site asked for it");
  require(report.pages_written == 5 && report.redirects_written == 1 && report.assets_copied == 5,
          "two pages per site, the welcome page, one redirect, and all portal and site-selector assets");
  for (const auto* file : {"portal/another.svg", "portal/cpp.svg", "portal/python.svg"}) {
    require(fs::is_regular_file(out / file), std::string("selector asset: ") + file);
  }
  require(report.broken_links.size() == 1 && report.broken_links[0] == "python: docs/guide.md:3: link target 'nope.md' is not a page of this site",
          "a site's broken link is reported under its id");
  require(report.broken_anchors.size() == 1 && contains(report.broken_anchors[0], "portal/welcome.md:3: '#nowhere' names no heading on portal/welcome.md"),
          "the intro's own fragments are checked");
  require(!hasTemporaryLeftovers(scratch.root, "out"), "no temporary directory is left behind");

  python_guide = slurp(out / "python/guide.html");
  checkInternalReferences(out, "python/guide.html", python_guide);
  require(contains(python_guide, "<link rel=\"icon\" href=\"../portal/logo.svg\">"), "a site from another ref uses the portal favicon");
  require(contains(python_guide, "<title>Guide · Python docs</title>"), "the site's own title in <title>");
  require(contains(python_guide, "<a class=\"brand\" href=\"../index.html\"><img src=\"../portal/logo.svg\" alt=\"\">Portal</a>"
                                 "<details class=\"site-select\" style=\"--site-select-icon-size:24px\"><summary><img class=\"site-select-icon\" src=\"../portal/python.svg\" alt=\"\" aria-hidden=\"true\">Python edition</summary>"),
          "the portal's brand links to the welcome page, followed by the selector");
  const auto selector = between(python_guide, "<details class=\"site-select\"", "</details>");
  require(contains(selector, "<a href=\"../cpp/index.html\"><img class=\"site-select-icon\" src=\"../portal/cpp.svg\" alt=\"\" aria-hidden=\"true\">C++ edition</a>") &&
              contains(selector, "<a href=\"index.html\" aria-current=\"true\"><img class=\"site-select-icon\" src=\"../portal/python.svg\" alt=\"\" aria-hidden=\"true\">Python edition</a>") &&
              contains(selector, "<li class=\"site-select-separator\" role=\"separator\"></li>") &&
              contains(selector, "<a href=\"https://example.test/another/\" rel=\"noopener\"><img class=\"site-select-icon\" src=\"../portal/another.svg\" alt=\"\" aria-hidden=\"true\">Another project</a>") &&
              occurrences(selector, "aria-current") == 1,
          "the selector lists internal sites with icons, separates external links, and marks the current site");
  require(contains(python_guide, "<a href=\"https://example.test/src\" rel=\"noopener\">Source</a>") &&
              contains(python_guide, "<span>© Portal</span>"),
          "a site without links or footer shows the portal's");
  require(contains(python_guide, "<nav class=\"tabs\"") && contains(python_guide, "data-index=\"_ckdocs-search/index.js\""),
          "the site keeps its tabs and its own search");

  const auto api = slurp(out / "cpp/api.html");
  checkInternalReferences(out, "cpp/api.html", api);
  require(contains(api, "<link rel=\"icon\" href=\"icon.svg\">") && !contains(api, "href=\"../portal/logo.svg\">"),
          "a child site's own favicon replaces the portal's on its pages");
  require(contains(api, "<summary><img class=\"site-select-icon\" src=\"../portal/cpp.svg\" alt=\"\" aria-hidden=\"true\">C++ edition</summary>") &&
              contains(api, "<a href=\"index.html\" aria-current=\"true\"><img class=\"site-select-icon\" src=\"../portal/cpp.svg\" alt=\"\" aria-hidden=\"true\">C++ edition</a>") &&
              contains(api, "<a href=\"../python/index.html\"><img class=\"site-select-icon\" src=\"../portal/python.svg\" alt=\"\" aria-hidden=\"true\">Python edition</a>") && !contains(api, "ckdocs-search"),
          "the C++ site's selector");
  require(contains(slurp(out / "cpp/index.html"), "href=\"api.html#calls\""), "links within a site stay relative");

  const auto welcome = slurp(out / "index.html");
  checkInternalReferences(out, "index.html", welcome);
  require(contains(welcome, "<link rel=\"icon\" href=\"portal/logo.svg\">"), "the welcome page uses the same copied portal favicon");
  require(contains(welcome, "<title>Portal</title>") && contains(welcome, "<h1>Portal</h1>") &&
              contains(welcome, "<p class=\"portal-description\">Both editions</p>") &&
              contains(welcome, "<details class=\"site-select\" style=\"--site-select-icon-size:24px\"><summary>Sites</summary>") &&
              !contains(welcome, "aria-current=\"true\""),
          "the welcome page: title, description, a selector with no current site");
  require(contains(welcome, "<a href=\"python/guide.html\">Python guide</a>") && contains(welcome, "src=\"portal/logo.svg\" alt=\"logo\""),
          "the intro links to a site's page and to a file of the work tree");
  require(contains(welcome, "<li><a href=\"cpp/index.html\">C++ edition</a><p>The native port</p></li>") &&
              contains(welcome, "<li><a href=\"python/index.html\">Python edition</a></li>"),
          "a card per site");
  require(!contains(welcome, "class=\"tabs\"") && !contains(welcome, "<aside") && !contains(welcome, "ckdocs-search"),
          "no tabs, sidebar or search on the welcome page");
  require(contains(welcome, "class=\"theme-picker\"") && contains(welcome, "ckdocs-theme"),
          "the welcome page includes the theme picker and theme bootstrap script");

  require(contains(python_guide, "rel=\"describedby\" href=\"../llms.txt\"") &&
              contains(api, "rel=\"alternate\" type=\"text/markdown\" href=\"api.html.md\"") &&
              contains(welcome, "href=\"index.html.md\""), "portal discovery uses the covering root index and local Markdown views");
  require(contains(slurp(out / "index.html.md"), "[Python guide](<python/guide.html.md>)") &&
              contains(slurp(out / "cpp/api.html.md"), "# API") && fs::is_regular_file(out / "guide.html.md"),
          "portal welcome, child pages and redirect aliases have Markdown versions");
  auto disabled_config = config;
  disabled_config.llms = false;
  const auto disabled_portal = ckgit::loadDocsPortal(root, disabled_config, ckgit::DocsPortalOptions{}, nullptr);
  const auto disabled_out = scratch.root / "disabled";
  ckgit::buildDocsPortal(disabled_portal, disabled_out, ckgit::DocsBuildOptions{}, nullptr);
  require(!fs::exists(disabled_out / "llms.txt") && !fs::exists(disabled_out / "index.html.md") &&
              !fs::exists(disabled_out / "python/guide.html.md") && !fs::exists(disabled_out / "guide.html.md") &&
              !contains(slurp(disabled_out / "cpp/api.html"), "rel=\"alternate\""),
          "the portal switch disables publishing for all sites and redirect aliases");
  for (const auto* index : {"cpp/site-index.html", "python/site-index.html"}) {
    const auto footer = between(slurp(disabled_out / index), "<footer class=\"site\">", "</footer>");
    require(!contains(footer, ">Markdown</a>") && !contains(footer, ">llms.txt</a>"),
            "the portal llms switch hides both child site index footer links");
  }

  const auto redirect = slurp(out / "guide.html");
  require(contains(redirect, "<meta http-equiv=\"refresh\" content=\"0; url=python/guide.html\">") &&
              contains(redirect, "<link rel=\"canonical\" href=\"python/guide.html\">") &&
              contains(redirect, "<a href=\"python/guide.html\">Guide</a>"),
          "an old root URL redirects to the page's new place");

  // --ref-tree: a directory already holding the ref's tree gives the same site.
  const auto tree = scratch.root / "main-tree";
  fs::create_directories(tree);
  const auto archived = ckgit::runProcess({"git", "-C", root.string(), "archive", "--format=tar",
                                           "--output=" + (scratch.root / "main.tar").string(), "main"},
                                          kHangGuard, 64 * 1024);
  require(archived.exit_code == 0, "fixture archive");
  const auto unpacked = ckgit::runProcess({"tar", "-xf", (scratch.root / "main.tar").string(), "-C", tree.string()},
                                          kHangGuard, 64 * 1024);
  require(unpacked.exit_code == 0, "fixture unpack");
  ckgit::DocsPortalOptions given;
  given.ref_trees.emplace("main", tree);
  {
    const auto portal = ckgit::loadDocsPortal(root, config, given, nullptr);
    require(!portal.extracted && portal.sites[1].model.root == tree, "a given ref tree is used as it is");
    ckgit::DocsBuildOptions clean;
    clean.clean = true;
    ckgit::buildDocsPortal(portal, out, clean, &report);
  }
  require(slurp(out / "python/guide.html") == python_guide, "--ref-tree builds the same pages as the extracted ref");

  // origin/<ref> stands in for a ref only fetched as a remote-tracking branch.
  const auto head = ckgit::runProcess({"git", "-C", root.string(), "rev-parse", "main"}, kHangGuard, 4096);
  git(root, {"update-ref", "refs/remotes/origin/published", head.output.substr(0, head.output.find('\n'))});
  std::string variant = portal_yaml;
  variant.replace(variant.find("ref: main"), 9, "ref: published");
  require(portalLoadError(root, variant).empty(), "origin/<ref> is resolved when <ref> is not a local branch");

  // A ref nobody has, here or as a given tree.
  variant = portal_yaml;
  variant.replace(variant.find("ref: main"), 9, "ref: nope");
  require(portalLoadError(root, variant) ==
              "ckdocs: site 'python': ref 'nope' is not available (no Git repository here, or a clone without that branch); "
              "fetch it, or pass --ref-tree nope=DIR",
          "a missing ref names the way out");
  const auto plain = scratch.root / "plain";
  write(plain / "README.md", "# Plain\n");
  require(contains(portalLoadError(plain, kPortalHead + "sites:\n  - id: a\n    title: A\n    ref: main\n"), "ref 'main' is not available"),
          "outside a Git repository a ref needs --ref-tree");
  ckgit::DocsPortalOptions missing_tree;
  missing_tree.ref_trees.emplace("main", scratch.root / "absent");
  require(contains(portalLoadError(root, portal_yaml, missing_tree), "--ref-tree main=") , "a --ref-tree that is no directory is refused");

  // A site whose config is the portal's own file (the default ckdocs.yml at
  // the work tree root) would nest portals.
  require(contains(portalLoadError(root, kPortalHead + "sites:\n  - id: a\n    title: A\n"), "lists 'sites' itself"),
          "a site's config must not list sites");
  require(contains(portalLoadError(root, kPortalHead + "sites:\n  - id: a\n    title: A\n    config: absent.yml\n"),
                   "site 'a': config 'absent.yml' does not exist"),
          "an explicit site config must exist");

  // A redirect landing inside another site's directory is refused, and the
  // existing output is left as it was.
  variant = portal_yaml;
  variant.replace(variant.find("ref: main"), 9, "ref: clash");
  const auto before = slurp(out / "index.html");
  bool refused = false;
  try {
    const auto portal = ckgit::loadDocsPortal(root, ckgit::parseDocsConfig(variant), {}, nullptr);
    ckgit::DocsBuildOptions clean;
    clean.clean = true;
    ckgit::buildDocsPortal(portal, out, clean, &report);
  } catch (const std::exception& error) {
    refused = contains(error.what(), "site 'python': redirect_from_root would write 'cpp/clash.html', inside site 'cpp's directory");
  }
  require(refused && slurp(out / "index.html") == before && !hasTemporaryLeftovers(scratch.root, "out"),
          "a colliding redirect fails the build and leaves the output alone");
}

void testNavigationGroupsWithTheirOwnPage() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  for (const auto* name : {"index", "models", "bench", "by-lab", "sorting", "more"})
    write(root / "docs" / (std::string(name) + ".md"), "# Page " + std::string(name) + "\n");
  const std::string head = "version: 1\nsite: {title: Fixture}\nnav:\n  - docs/index.md\n";
  const auto build = [&](const std::string& nav, const std::string& page, std::vector<std::string>* warnings = nullptr) {
    const auto config = ckgit::parseDocsConfig(head + nav);
    const auto model = ckgit::loadDocsSite(root, config, warnings);
    const auto out = scratch.root / "out";
    fs::remove_all(out);
    ckgit::buildDocsSite(model, out, {}, nullptr);
    return slurp(out / page);
  };
  const std::string nested =
      "  - title: Models\n    pages:\n      - docs/models.md\n      - title: Benchmarks\n        page: docs/bench.md\n"
      "        pages: [docs/by-lab.md, docs/sorting.md]\n      - docs/more.md\n";

  const auto lab = build(nested, "by-lab.html");
  const auto tabs = between(lab, "<nav class=\"tabs\"", "</nav>");
  require(contains(tabs, "<div class=\"nav-split\"><a href=\"bench.html\">Benchmarks</a><details class=\"nav-group\" open>"
                         "<summary aria-label=\"Benchmarks\"><svg") &&
              occurrences(tabs, "href=\"bench.html\"") == 1 && !contains(tabs, ">Overview</a>"),
          "a nested group's name opens its page and the chevron beside it opens its list");
  require(contains(tabs, "<summary><span>Models</span>"), "a group without a page keeps its whole name as the control");
  const auto aside = between(lab, "<aside class=\"sidebar\">", "</aside>");
  require(contains(aside, "<div class=\"nav-split\"><a href=\"bench.html\">Benchmarks</a><details class=\"nav-group\" open>") &&
              contains(aside, "<a href=\"by-lab.html\" aria-current=\"page\">"),
          "the sidebar splits the same way and shows the open group");
  require(contains(lab, "<li><a href=\"bench.html\">Benchmarks</a></li><li aria-current=\"page\">Page by-lab</li>"),
          "breadcrumbs lead to the group's own page");
  require(contains(lab, "rel=\"prev\" href=\"bench.html\"") && contains(lab, "rel=\"next\" href=\"sorting.html\""),
          "the reading order puts the group's page before its list");
  require(contains(between(build(nested, "bench.html"), "<aside class=\"sidebar\">", "</aside>"),
                   "<a href=\"bench.html\" aria-current=\"page\">Benchmarks</a><details class=\"nav-group\" open>"),
          "on the group's page its name is current and its list is open");

  // As a tab, untitled: the page names it.
  const auto tab_page = build("  - page: docs/bench.md\n    pages: [docs/by-lab.md, docs/sorting.md, docs/models.md, docs/more.md]\n", "by-lab.html");
  require(contains(between(tab_page, "<nav class=\"tabs\"", "</nav>"),
                   "<a class=\"tab-link is-active\" href=\"bench.html\">Page bench</a><details class=\"tab-menu is-active\">"
                   "<summary aria-label=\"Page bench\">"),
          "a tab with a page of its own is a link beside its menu");

  // A page named twice stays where it came first; the group keeps its list.
  std::vector<std::string> warnings;
  const auto twice = build("  - docs/bench.md\n" + nested, "by-lab.html", &warnings);
  require(contains(between(twice, "<aside class=\"sidebar\">", "</aside>"), "<summary><span>Benchmarks</span>") &&
              std::any_of(warnings.begin(), warnings.end(),
                          [](const std::string& text) { return contains(text, "docs/bench.md: named more than once in nav"); }),
          "a group whose page is already listed is still a group");
}

void testNavigationDisclosures() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "docs/index.md", "# Home\n");
  write(root / "docs/concepts/index.md", "# Concepts\n");
  write(root / "docs/concepts/agent.md", "# Agent\n");
  write(root / "docs/topics/index.md", "# Topics\n");
  write(root / "docs/topics/tools.md", "# Tools\n");
  auto config = ckgit::parseDocsConfig(
      "version: 1\nsite: {title: Fixture}\nnav:\n  - title: Start\n    page: docs/index.md\n  - title: Learn\n    pages:\n"
      "      - title: Concepts\n        pages: [docs/concepts/index.md, docs/concepts/agent.md]\n"
      "      - title: Topics\n        pages: [docs/topics/index.md, docs/topics/tools.md]\n");
  config.links.push_back({"GitHub", "https://github.com/cklukas/Agentic-Web-Stack", "github"});
  auto model = ckgit::loadDocsSite(root, config, nullptr);
  const auto out = scratch.root / "out";
  ckgit::buildDocsSite(model, out, {}, nullptr);
  const auto html = slurp(out / "concepts/agent.html");
  require(contains(html, "class=\"icon-button header-icon github-link\"") &&
              contains(html, "rel=\"noopener\" aria-label=\"GitHub\" title=\"GitHub\"") &&
              !contains(html, ">GitHub</a>") && contains(html, "Copyright (c) 2026 GitHub Inc."),
          "GitHub icon links keep their accessible label and the icon's upstream licence notice");
  const auto tabs = between(html, "<nav class=\"tabs\"", "</nav>");
  require(contains(tabs, "<summary><span>Learn</span>") && !contains(tabs, ">Learn</a>") &&
              !contains(between(tabs, "<summary>", "</summary>"), "<a "),
          "the whole category label toggles its menu without a competing page link");
  const auto aside = between(html, "<aside class=\"sidebar\">", "</aside>");
  require(contains(aside, "class=\"nav-group\" open><summary><span>Concepts</span>") &&
              contains(aside, "class=\"nav-group\"><summary><span>Topics</span>"),
          "the current category is expanded and unrelated categories start collapsed");
  require(contains(aside, "href=\"index.html\">Overview</a>") && !contains(aside, ">Concepts</a>") &&
              contains(aside, "href=\"agent.html\" aria-current=\"page\">Agent</a>"),
          "a repeated category index becomes Overview and the current page stays highlighted");

  // Automatic directories carry their index on the category itself rather
  // than as a child. In the top menu the category's name links to it, beside
  // the arrow that opens the list; the sidebar lists it as Overview.
  config.nav.clear();
  model = ckgit::loadDocsSite(root, config, nullptr);
  ckgit::DocsBuildOptions clean;
  clean.clean = true;
  ckgit::buildDocsSite(model, out, clean, nullptr);
  const auto automatic = slurp(out / "concepts/agent.html");
  require(contains(between(automatic, "<nav class=\"tabs\"", "</nav>"),
                   "<a class=\"tab-link is-active\" href=\"index.html\">Concepts</a><details class=\"tab-menu is-active\">") &&
              contains(between(automatic, "<aside class=\"sidebar\">", "</aside>"), "href=\"index.html\">Overview</a>"),
          "automatic category indexes remain reachable from both menus");
}

void testHomeLayout() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  const std::string home =
      "---\nlayout: home\nhero:\n  name: Agent & Web\n  text: Build <systems>\n"
      "  tagline: Context before tools.\n  image:\n    light:\n      src: /images/light.svg\n      alt: Stack layers\n"
      "    dark:\n      src: /images/dark.svg\n  actions:\n    - theme: brand\n      text: Start here\n      link: /guide\n"
      "features:\n  - title: Discovery\n    details: Read <context> first.\n---\n\n"
      "## Details\n\n[Guide](/guide) and [directory](/nested/) and [home](/).\n";
  write(root / "docs/index.md", home);
  write(root / "docs/guide.md", "# Guide\n\n[Home](/) and [clean HTML](/guide.html).\n");
  write(root / "docs/nested/index.md", "# Nested\n");
  write(root / "docs/public/images/light.svg", "<svg>light</svg>");
  write(root / "docs/public/images/dark.svg", "<svg>dark</svg>");
  const auto config = ckgit::parseDocsConfig("version: 1\nsite: {title: Example}\nnav:\n  - title: Guides\n    pages: [docs/guide.md, docs/nested/index.md]\n");
  std::vector<std::string> warnings;
  auto model = ckgit::loadDocsSite(root, config, &warnings);
  require(warnings.empty(), "valid home front matter is recognized, including nested image variants");
  require(model.pages[model.home].landing.has_value(), "home data survives loading");
  const auto out = scratch.root / "out";
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, out, {}, &report);
  require(report.broken_links.empty() && report.warnings.empty(), "source-relative clean URLs and public assets resolve");
  const auto html = slurp(out / "index.html");
  for (const auto* expected : {"class=\"page landing\"", "Agent &amp; Web", "Build &lt;systems&gt;", "Read &lt;context&gt; first.",
                               "href=\"guide.html\"", "src=\"images/light.svg\"", "srcset=\"images/dark.svg\"",
                               "class=\"tab-menu\"", "class=\"theme-toggle\""})
    require(contains(html, expected), std::string("landing output contains ") + expected);
  require(slurp(out / "images/light.svg") == "<svg>light</svg>", "referenced public asset bytes preserved");
  const auto home_markdown = slurp(out / "index.html.md");
  require(contains(home_markdown, "# Agent \\& Web Build \\<systems\\>") &&
              contains(home_markdown, "guide.html.md") && contains(home_markdown, "images/light.svg") &&
              !contains(home_markdown, "hero:") && !contains(home_markdown, "class="),
          "landing metadata becomes readable Markdown content without its implementation markup");
  require(!contains(html, "<systems>") && !contains(html, "<context>"), "landing text never acts as markup");

  // Invalid action URLs must neither execute nor become clickable, and
  // missing targets must still fail the same strict reporting path.
  auto bad = home;
  bad.replace(bad.find("link: /guide"), 12, "link: javascript:alert(1)");
  write(root / "docs/index.md", bad);
  model = ckgit::loadDocsSite(root, config, nullptr);
  ckgit::DocsBuildOptions clean;
  clean.clean = true;
  ckgit::buildDocsSite(model, out, clean, &report);
  require(!report.warnings.empty() && !contains(slurp(out / "index.html"), "href=\"javascript:"), "unsafe action is reported and never linked");
  bad = home;
  bad.replace(bad.find("link: /guide"), 12, "link: /absent");
  write(root / "docs/index.md", bad);
  model = ckgit::loadDocsSite(root, config, nullptr);
  ckgit::buildDocsSite(model, out, clean, &report);
  require(!report.broken_links.empty(), "missing hero action is reported");
  write(root / "docs/index.md", "---\nlayout: home\nhero:\n  actions: wrong\n---\n# Home\n");
  warnings.clear();
  static_cast<void>(ckgit::loadDocsSite(root, config, &warnings));
  require(!warnings.empty() && contains(warnings.front(), "hero.actions"), "invalid structured metadata names its field");
}

void testScripts() {
  Scratch scratch;
  const auto root = scratch.root / "repo";
  write(root / "docs/index.md", "# Home\n\nPlain page.\n");
  write(root / "docs/app.md",
        "---\n"
        "title: Interactive\n"
        "scripts:\n"
        "  - scripts/data.js\n"
        "  - /docs/scripts/widget.mjs\n"
        "  - scripts/data.js\n"
        "---\n"
        "# Interactive\n\n<script>alert(1)</script>\n");
  write(root / "docs/nested/single.md",
        "---\n"
        "script: ../scripts/data.js\n"
        "---\n"
        "# Nested\n");
  write(root / "docs/scripts/site.js", "window.__site = 1;\n");
  write(root / "docs/scripts/data.js", "window.__data = [1, 2, 3];\n");
  write(root / "docs/scripts/widget.mjs", "export const ok = true;\n");

  const auto config = ckgit::parseDocsConfig(
      "version: 1\n"
      "site:\n"
      "  title: Scripts Fixture\n"
      "  script: docs/scripts/site.js\n");
  require(config.script == "docs/scripts/site.js", "site.script parsed from ckdocs.yml");

  std::vector<std::string> warnings;
  const auto model = ckgit::loadDocsSite(root, config, &warnings);
  require(warnings.empty(), "valid script/scripts front matter produces zero warnings");

  const auto out = scratch.root / "out";
  ckgit::DocsBuildReport report;
  ckgit::buildDocsSite(model, out, {}, &report);
  require(report.warnings.empty() && report.broken_links.empty(), "valid scripts build cleanly");

  const auto home_html = slurp(out / "index.html");
  const auto app_html = slurp(out / "app.html");
  const auto nested_html = slurp(out / "nested/single.html");
  require(contains(home_html, "<script defer src=\"scripts/site.js\"></script>"), "site.script emitted on home page");
  require(!contains(home_html, "scripts/data.js"), "page-only scripts stay off other pages");
  require(contains(app_html, "<script defer src=\"scripts/site.js\"></script>"
                             "<script defer src=\"scripts/data.js\"></script>"
                             "<script type=\"module\" src=\"scripts/widget.mjs\"></script>"),
          "site and page scripts emitted in order, deduplicated, with defer for .js and module for .mjs");
  require(contains(app_html, "&lt;script&gt;alert(1)&lt;/script&gt;"), "inline raw <script> in Markdown remains escaped");
  require(contains(nested_html, "<script defer src=\"../scripts/site.js\"></script>"
                                "<script defer src=\"../scripts/data.js\"></script>"),
          "nested page links scripts with relative URLs");
  require(slurp(out / "scripts/site.js") == "window.__site = 1;\n", "site.script bytes copied");
  require(slurp(out / "scripts/widget.mjs") == "export const ok = true;\n", "page .mjs bytes copied");

  bool bad_ext_rejected = false;
  try {
    static_cast<void>(ckgit::parseDocsConfig("version: 1\nsite:\n  title: Bad\n  script: docs/index.md\n"));
  } catch (const std::exception&) {
    bad_ext_rejected = true;
  }
  require(bad_ext_rejected, "non-.js/.mjs site.script is rejected");

  // Missing page script and non-JS front-matter entry produce warnings.
  write(root / "docs/broken.md",
        "---\n"
        "scripts:\n"
        "  - scripts/missing.js\n"
        "  - scripts/bad.txt\n"
        "---\n"
        "# Broken\n");
  warnings.clear();
  const auto broken_model = ckgit::loadDocsSite(root, config, &warnings);
  require(!warnings.empty() && contains(warnings.front(), "bad.txt"), "non-js front-matter script warns");
  ckgit::DocsBuildOptions clean;
  clean.clean = true;
  ckgit::buildDocsSite(broken_model, out, clean, &report);
  require(!report.warnings.empty() && contains(report.warnings.front(), "missing.js"), "missing page script warns");
}

}  // namespace

void testDocsSite() {
  testScripts();
  testNavigationGroupsWithTheirOwnPage();
  testNavigationDisclosures();
  testHomeLayout();
  testConfig();
  testForeignKeyConfig();
  testFrontMatter();
  testDiscovery();
  testEdges();
  testBuild();
  testFindingsAndLeftOutPages();
  testListings();
  testMarkdownPages();
  testMermaidArtifacts();
  testSearch();
  testPortalConfig();
  testPortalBuild();
  testThisRepository();
}
