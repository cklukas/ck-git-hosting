// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_files.hpp"

#include "docs_test_support.hpp"

using namespace docs_test;

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs files: " + message);
}

using Paths = std::vector<std::string>;

void testPatterns() {
  const auto matches = [](std::string_view pattern, std::string_view path) { return ckgit::docsPatternMatches(pattern, path); };
  struct Case { std::string_view pattern, path; bool match; };
  for (const auto& [pattern, path, match] : std::vector<Case>{
           {"planning", "planning", true}, {"planning", "planning/a/b.md", true}, {"planning/", "planning/a.md", true},
           {"planning", "planning.md", false}, {"planning", "docs/planning/a.md", false},
           {"docs/draft*", "docs/draft-1.md", true}, {"docs/draft*", "docs/drafts/x/y.md", true}, {"docs/draft*", "docs/a/draft-1.md", false},
           {"docs/*.draft.md", "docs/a.draft.md", true}, {"docs/*.draft.md", "docs/a/b.draft.md", false},
           {"*.draft.md", "a.draft.md", true}, {"*.draft.md", "docs/deep/b.draft.md", true}, {"*.draft.md", "docs/draft.md", false},
           {"**/internal", "internal/a.md", true}, {"**/internal", "docs/x/internal/a.md", true}, {"**/internal", "docs/internals/a.md", false},
           {"docs/**/old", "docs/old/a.md", true}, {"docs/**/old", "docs/a/b/old/c.md", true}, {"docs/**/old", "old/a.md", false},
           {"docs/**", "docs/a.md", true}, {"docs/**", "docs", false}, {"docs/a?.md", "docs/ab.md", true}, {"docs/a?.md", "docs/a.md", false},
           {"docs/a?.md", "docs/a\xc3\xa4.md", true}, {"v[0-9]", "v1/a.md", true}, {"v[0-9]", "va/a.md", false}, {"v[!0-9]", "va/a.md", true},
           {"docs/[draft].md", "docs/[draft].md", true}, {"a*b*c", "a-b-b-c", true}, {"a*b*c", "a-b-b-d", false}}) {
    require(matches(pattern, path) == match, "'" + std::string(pattern) + "' against '" + std::string(path) + "'");
  }
  // Where a dot has to be spelled out.
  require(!ckgit::docsPatternMatches("assets/*", "assets/.env", true) && !ckgit::docsPatternMatches("assets", "assets/.env", true) &&
              !ckgit::docsPatternMatches("assets/**", "assets/a/.git/config", true) &&
              ckgit::docsPatternMatches("assets/.well-known/*", "assets/.well-known/x", true) &&
              ckgit::docsPatternMatches("assets", "assets/a/b.png", true),
          "a wildcard or a directory does not name the hidden files in it");
  // A long pattern of stars must not take exponential time.
  require(!matches("**/a/**/a/**/a/**/a/**/a/**/a/**/b", std::string(2000, 'a') + "/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/c"),
          "nested wildcards stay cheap");

  require(ckgit::docsPatternProblem("docs/**/[a-z]?.md").empty() && ckgit::docsPatternProblem("planning/").empty(), "usable patterns");
  for (const auto& [pattern, reason] : std::vector<std::pair<std::string_view, std::string_view>>{
           {"", "is empty"}, {"*", "matches everything"}, {"**", "matches everything"}, {"**/*", "matches everything"},
           {"!docs/keep.md", "begins with '!'"}, {"/docs", "begins with '/'"}, {"../x", "must be a relative path"},
           {"docs\\a.md", "contains '\\'"}, {"docs/{a,b}.md", "uses '{...}'"}, {"docs/a**.md", "uses '**' inside a name"},
           {"docs/[ab.md", "opens '['"}}) {
    require(contains(ckgit::docsPatternProblem(pattern), reason), "'" + std::string(pattern) + "' is refused: " + std::string(reason));
  }
}

void testGitInternalNames() {
  for (const std::string_view path : {".git", ".git/config", "sub/.git/config", ".GIT/config", ".Git./x", "GIT~1/config", "a/.git /x"}) {
    require(ckgit::docsPathIsGitInternal(path), "a Git directory: " + std::string(path));
  }
  for (const std::string_view path : {".github/x.yml", ".gitignore", "git/a.md", "a.git", "docs/git~x.md"}) {
    require(!ckgit::docsPathIsGitInternal(path), "no Git directory: " + std::string(path));
  }
}

const Paths kNothing;

void testRepository() {
  Scratch scratch;
  const auto& root = scratch.root;
  initRepository(root);
  write(root / "README.md", "# R\n");
  write(root / "docs/a.md", "# A\n");
  write(root / "docs/pic.png", "png");
  write(root / "docs/.hidden.md", "# H\n");
  write(root / ".env.example", "A=1\n");
  write(root / "secret.txt", "s\n");
  write(root / ".gitignore", "secret.txt\n.env\nbuild/\n");
  commitAll(root);
  write(root / ".env", "KEY=1\n");
  write(root / "docs/new.png", "new");
  write(root / "docs/new.md", "# New\n");
  write(root / "build/diagram.svg", "<svg/>");
  write(root / "build/.cache", "c");

  const auto tree = ckgit::DocsTree::open(root);
  require(tree->repository() && tree->origin() && tree->origin()->prefix.empty() && !tree->origin()->shallow && tree->watchedFiles().size() == 1 &&
              fs::is_regular_file(tree->watchedFiles()[0]),
          "the repository around the root, and its index to watch");
  require(tree->pageFiles("docs") == Paths({"README.md", "docs/a.md", "docs/pic.png"}), "tracked, visible files of the source and the root's README");
  require(tree->refusal("docs/pic.png", kNothing).empty() && tree->refusal("README.md", kNothing).empty(), "tracked files may be published");
  require(contains(tree->refusal(".git/config", kNothing), "Git directory") && contains(tree->refusal(".git/config", {".git/config"}), "Git directory"),
          "a Git directory never is, even when it is named");
  require(contains(tree->refusal(".env", kNothing), "hidden file") && contains(tree->refusal(".env.example", kNothing), "hidden file"),
          "nor a hidden file, tracked or not");
  require(contains(tree->refusal("secret.txt", kNothing), "not tracked by Git") && contains(tree->refusal("docs/new.png", kNothing), "git add"),
          "nor an ignored or a new one");
  require(contains(tree->refusal("docs/Pic.PNG", kNothing), "tracked by Git as 'docs/pic.png'"), "another spelling is named");
  const Paths publish{".env.example", "build", "secret.txt"};
  require(tree->refusal(".env.example", publish).empty() && tree->refusal("secret.txt", publish).empty() && tree->refusal("build/diagram.svg", publish).empty(),
          "what publish names may be published");
  require(!tree->refusal("build/.cache", publish).empty() && !tree->refusal(".env", publish).empty(), "but nothing hidden beside it");
  require(tree->publishedFiles(publish) == Paths({".env.example", "build/diagram.svg", "secret.txt"}), "the files publish names");
  require(tree->publishedFiles({"*.png"}) == Paths({"docs/pic.png"}) && !tree->refusal("docs/new.png", {"*.png"}).empty(),
          "a pattern without a place names tracked files only");

  // The variables of a surrounding Git process must not redirect the lookup.
  Scratch other;
  initRepository(other.root);
  ::setenv("GIT_DIR", (other.root / ".git").c_str(), 1);
  const auto unmoved = ckgit::DocsTree::open(root);
  ::unsetenv("GIT_DIR");
  require(unmoved->refusal("docs/pic.png", kNothing).empty() && !unmoved->refusal("secret.txt", kNothing).empty(), "GIT_DIR of a hook is not used");
}

// The repository is found from a folder below its top, from a linked work
// tree and from a submodule, where `.git` is a file.
void testRepositoryLayouts() {
  Scratch scratch;
  const auto root = scratch.root / "main";
  initRepository(root);
  write(root / "site/README.md", "# S\n");
  write(root / ".gitignore", "secret.txt\ngenerated/\n");
  commitAll(root);
  write(root / "site/secret.txt", "s");
  write(root / "site/generated/README.md", "# G\n");
  write(root / "site/generated/a.png", "a");

  const auto below = ckgit::DocsTree::open(root / "site");
  require(below->repository() && below->origin() && below->origin()->prefix == "site/" && below->pageFiles("") == Paths({"README.md"}) &&
              contains(below->refusal("secret.txt", kNothing), "not tracked"),
          "a folder of a repository");
  const auto generated = ckgit::DocsTree::open(root / "site/generated");
  require(!generated->repository() && generated->pageFiles("") == Paths({"README.md", "a.png"}), "a folder the repository ignores is a tree of its own");

  git(root, {"worktree", "add", "-q", "../linked", "-b", "other"});
  write(scratch.root / "linked/secret.txt", "s");
  require(fs::is_regular_file(scratch.root / "linked/.git"), "the fixture has a .git file");
  const auto linked = ckgit::DocsTree::open(scratch.root / "linked");
  require(linked->repository() && contains(linked->refusal("secret.txt", kNothing), "not tracked") && linked->refusal("site/README.md", kNothing).empty(),
          "a linked work tree");

  const auto parent = scratch.root / "parent";
  initRepository(parent);
  write(parent / "README.md", "# P\n");
  git(parent, {"submodule", "add", "-q", root.string(), "part"});
  commitAll(parent);
  write(parent / "part/site/new.png", "n");
  const auto outer = ckgit::DocsTree::open(parent);
  require(outer->pageFiles("") == Paths({"README.md"}) && outer->refusal("part/site/README.md", kNothing).empty() &&
              contains(outer->refusal("part/site/new.png", kNothing), "not tracked"),
          "a submodule's tracked files may be linked, but are no pages");
  const auto inner = ckgit::DocsTree::open(parent / "part");
  require(inner->repository() && inner->pageFiles("") == Paths({"site/README.md"}), "a submodule as the root");

  // An unpacked tree counts by itself, wherever it lies.
  write(root / "tree/README.md", "# T\n");
  require(ckgit::DocsTree::open(root / "tree")->pageFiles("").empty(), "an untracked folder has no pages");
  require(ckgit::DocsTree::open(root / "tree", true)->pageFiles("") == Paths({"README.md"}), "unless its caller vouches for it");
  require(contains(errorOf([&] { ckgit::DocsTree::open(root / ".git"); }), "inside a Git directory"), "a Git directory is no source");

  // A work tree whose repository is gone must not fall back to publishing all.
  fs::remove_all(root / ".git/worktrees");
  require(contains(errorOf([&] { ckgit::DocsTree::open(scratch.root / "linked"); }), "Git cannot use it"), "a broken repository is an error");
}

void testPlainFolder() {
  Scratch scratch;
  const auto& root = scratch.root;
  write(root / "README.md", "# R\n");
  write(root / "docs/a.md", "# A\n");
  write(root / ".env", "KEY=1\n");
  write(root / "docs/.secret/key", "k");
  write(root / ".well-known/security.txt", "c");
  write(root / "docs/site/.ckdocs", "version=1\n");
  write(root / "docs/site/index.html.md", "# Old output\n");
  fs::create_symlink(root / ".env", root / "docs/link.txt");
  fs::create_directory(root / ".git");  // a stray folder, no repository
  const auto tree = ckgit::DocsTree::open(root);
  require(!tree->repository() && tree->watchedFiles().empty(), "no repository");
  require(tree->pageFiles("docs") == Paths({"README.md", "docs/a.md"}), "no hidden names, no links, no site written here before");
  require(!tree->refusal(".env", kNothing).empty() && !tree->refusal("docs/.secret/key", kNothing).empty() && !tree->refusal(".git/config", kNothing).empty(),
          "hidden files stay out");
  require(contains(tree->refusal("docs/site/index.html.md", kNothing), "part of 'docs/site'"), "and so does an earlier site");
  require(tree->publishedFiles({".well-known"}) == Paths({".well-known/security.txt"}), "publish names a hidden folder");
  require(contains(errorOf([&] { ckgit::DocsTree::open(root / "docs/site"); }), "is a site ckdocs wrote"), "a written site is no source");
}

// The one rule, at every place a file can enter a site.
void testEveryWayIn() {
  Scratch scratch;
  const auto root = scratch.root / "r";
  const auto out = scratch.root / "out";
  initRepository(root);
  write(root / "docs/README.md",
        "# Home\n\n[config](../.git/config) [env](../.env) [new](new.png) ![new](new.png) [ok](ok.png)\n\n"
        "<<< ../.env\n\n<<< ../notes.txt\n\n<!--@include: ../.git/config-->\n");
  write(root / "docs/ok.png", "ok");
  write(root / ".gitignore", ".env\nnotes.txt\n");
  commitAll(root);
  write(root / ".env", "TOKEN=abc\n");
  write(root / "notes.txt", "private-notes\n");
  write(root / "docs/new.png", "new");
  const auto built = build(root, out);
  const auto findings = joined(built.report.broken_links);
  require(contains(findings, "docs/README.md:3: link target '../.git/config' belongs to a Git directory") &&
              contains(findings, "docs/README.md:3: link target '../.env' is a hidden file") &&
              contains(findings, "docs/README.md:3: link target 'new.png' is not tracked by Git") &&
              contains(findings, "docs/README.md:3: image target 'new.png' is not tracked by Git") &&
              contains(findings, "docs/README.md:5: snippet '../.env' is a hidden file") &&
              contains(findings, "docs/README.md:7: snippet '../notes.txt' is not tracked by Git") &&
              contains(findings, "include '../.git/config' belongs to a Git directory"),
          "each refused file is reported with its line:\n" + findings);
  std::string everything;
  for (const auto& entry : fs::recursive_directory_iterator(out)) {
    if (!entry.is_regular_file()) continue;
    everything += entry.path().string() + "\n" + slurp(entry.path());
  }
  require(!contains(everything, "TOKEN=abc") && !contains(everything, "private-notes") && !contains(everything, "repositoryformatversion") &&
              !fs::exists(out / ".git") && !fs::exists(out / ".env") && !fs::exists(out / "new.png") && fs::exists(out / "ok.png"),
          "nothing of them is in the output");

  for (const std::string key : {"logo", "favicon", "stylesheet"}) {
    write(root / "ckdocs.yml", "version: 1\nsite:\n  title: T\n  " + key + ": .env\n");
    require(contains(errorOf([&] { build(root, scratch.root / "no"); }), "'.env' is a hidden file"), "site." + key + " follows the rule");
    write(root / "ckdocs.yml", "version: 1\nsite:\n  title: T\n  " + key + ": .git/config\n");
    require(contains(errorOf([&] { build(root, scratch.root / "no"); }), "'.git/config' belongs to a Git directory"), "site." + key + " and Git's directory");
  }

  // publish: hidden and untracked files, linked or not.
  write(root / ".well-known/security.txt", "contact");
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: T\npublish:\n  - docs/new.png\n  - .well-known\n");
  const auto published = build(root, out, {.clean = true});
  require(fs::exists(out / "new.png") && fs::exists(out / ".well-known/security.txt") && !contains(joined(published.report.broken_links), "new.png"),
          "publish lets named files in");
  require(contains(errorOf([] { ckgit::parseDocsConfig("version: 1\nsite:\n  title: T\npublish: [.git]\n"); }), "cannot name a Git directory"),
          "publish cannot name a Git directory");
}

// A portal's own files and its welcome page follow the same rule.
void testPortalFiles() {
  Scratch scratch;
  const auto root = scratch.root / "r";
  initRepository(root);
  const std::string sites = "sites:\n  - id: one\n    title: One\n    config: one.yml\n";
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: P\nhome: welcome.md\n" + sites);
  write(root / "one.yml", "version: 1\nsite:\n  title: One\nsource: docs\n");
  write(root / "docs/README.md", "# One\n");
  write(root / "welcome.md", "[a](.env) [b](.git/config) [c](new.txt)\n");
  commitAll(root);
  write(root / ".env", "TOKEN=abc\n");
  write(root / "new.txt", "n");
  const auto findings = joined(build(root, scratch.root / "out").report.broken_links);
  require(contains(findings, "welcome.md:1: link target '.env' is a hidden file") && contains(findings, "link target '.git/config' belongs to") &&
              contains(findings, "link target 'new.txt' is not tracked by Git") && !fs::exists(scratch.root / "out/.env") &&
              !fs::exists(scratch.root / "out/.git"),
          "the welcome page:\n" + findings);
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: P\nhome: new.md\n" + sites);
  write(root / "new.md", "text\n");
  require(contains(errorOf([&] { build(root, scratch.root / "out2"); }), "'new.md' (the welcome page's intro) is not tracked by Git"), "an untracked intro");
  write(root / "ckdocs.yml", "version: 1\nsite:\n  title: P\n  logo: .env\n" + sites);
  require(contains(errorOf([&] { build(root, scratch.root / "out2"); }), "site.logo '.env' is a hidden file"), "a portal's logo");
}

}  // namespace

void testDocsFiles() {
  testPatterns();
  testGitInternalNames();
  testRepository();
  testRepositoryLayouts();
  testPlainFolder();
  testEveryWayIn();
  testPortalFiles();
}
