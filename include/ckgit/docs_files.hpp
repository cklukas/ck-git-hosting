// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/process.hpp"

namespace ckgit {

// Which files of a directory tree ckdocs may publish. Every way a file can
// enter a site -- a page, an image or download a page links, an include, a
// snippet, a logo, a favicon, a stylesheet, an icon -- asks this one class, so
// one rule holds for all of them:
//
//  - inside a Git work tree, only files Git tracks. What a developer keeps
//    beside them (an ignored .env, a planning folder, a build result) stays
//    private, and a page never relies on a file another checkout lacks;
//  - outside one, only what a walk without links and hidden names finds;
//  - never anything of a Git directory, whatever the configuration says;
//  - a hidden file (`.name`, or one below a `.name/` directory) and an
//    untracked file only when `publish:` in ckdocs.yml names it;
//  - never a file of a site ckdocs wrote into the same tree.
class DocsTree {
 public:
  // The commits the files are from: a directory of a repository, the commit
  // to look back from, and where the files lie in the repository.
  struct Origin {
    std::filesystem::path directory;
    std::string revision;  // "HEAD", or a commit's id
    std::string prefix;    // "" or "docs/site/"
    bool shallow = false;  // the repository lacks a part of its history
  };

  // Finds the repository the way Git does: in `root` or any directory above
  // it, with `.git` a directory (a clone) or a file (a worktree, a
  // submodule). `complete` says that the directory was unpacked from a commit
  // (`git archive`), or that its caller vouches for it: then only a `.git` in
  // `root` itself counts, not one of a repository the directory lies in;
  // `origin` then says which commit, when that is known. Throws std::runtime_error ("ckdocs: ...") when Git cannot list the files.
  static std::shared_ptr<const DocsTree> open(const std::filesystem::path& root, bool complete = false,
                                              std::optional<Origin> origin = std::nullopt);

  const std::filesystem::path& root() const { return root_; }
  // Whether Git's list of tracked files decides.
  bool repository() const { return repository_; }
  // The files' history; nothing outside Git.
  const std::optional<Origin>& origin() const { return origin_; }
  // The files whose change can alter the list: Git's index. Empty outside Git.
  const std::vector<std::filesystem::path>& watchedFiles() const { return watched_; }

  // The candidates for pages: every publishable file below `source` ("" is
  // the root) plus the root's own README.md and index.md, sorted. The files
  // of submodules are not pages of this repository.
  std::vector<std::string> pageFiles(const std::string& source) const;

  // Why the root-relative file `path` may not be published, as the end of a
  // sentence about it ("is not tracked by Git ..."); empty when it may.
  // `publish` holds the configuration's patterns.
  std::string refusal(std::string_view path, const std::vector<std::string>& publish) const;

  // The files `publish` names, sorted. A pattern that begins with a wildcard
  // names tracked files only; any other also reaches untracked ones in the
  // place it spells out.
  std::vector<std::string> publishedFiles(const std::vector<std::string>& publish) const;

 private:
  explicit DocsTree(std::filesystem::path root) : root_(std::move(root)) {}
  std::string writtenSite(std::string_view path) const;

  std::filesystem::path root_;
  bool repository_ = false;
  std::optional<Origin> origin_;
  std::vector<std::filesystem::path> watched_;
  std::vector<std::string> tracked_;       // sorted; the files of submodules too
  std::vector<std::string> own_;           // the same without submodules, when there are any
  bool submodules_ = false;
  mutable std::map<std::string, std::string> by_lower_case_;  // filled when a name is not found
  mutable std::map<std::string, bool, std::less<>> written_sites_;
};

// Git run in a directory of the caller's choice: the variables a surrounding
// Git process (a hook, an alias) exports would point it at another repository.
ProcessOptions docsGitOptions();

// Path patterns of ckdocs.yml (`exclude`, `publish`). A pattern is a relative
// path whose components may hold `*` (any run of characters), `?` (one
// character) and `[a-z]` / `[!a-z]`; a component `**` stands for any number of
// directories. It matches a path when it matches the whole path or one of the
// directories above it. A pattern without `/` that begins with a wildcard
// (`*.draft.md`) matches a name in any directory.
//
// What is wrong with a pattern, as the end of a sentence about it; empty when
// it is usable. A form with another meaning elsewhere is refused by name.
std::string docsPatternProblem(std::string_view pattern);
// `explicit_hidden`: a hidden name matches only where the pattern spells out
// its dot -- not through a wildcard, nor below a directory the pattern names.
bool docsPatternMatches(std::string_view pattern, std::string_view path, bool explicit_hidden = false);

// Whether a component of the path begins with a dot.
bool docsPathIsHidden(std::string_view path);
// Whether the path names a Git directory or something in one, in any spelling
// a file system without letter case (or with short names) would accept.
bool docsPathIsGitInternal(std::string_view path);

}  // namespace ckgit
