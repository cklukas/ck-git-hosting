// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/client_state.hpp"

namespace ckgit {

// The directory a build writes. ckdocs removes only what it wrote: the marker
// at the root of a site records every file of it, so a later build replaces
// exactly those and leaves everything else -- the `.git` of a gh-pages
// checkout, CNAME, .nojekyll, a file somebody put there -- where it is.
//
// The marker lists hashes, not names: it is published with the site, and an
// unlisted page's address must not be found in it.
//
// Files are written to a private sibling directory first. When the output
// holds nothing but the previous site, commit() swaps the two directories, so
// a reader sees the old site or the new one; beside foreign files, it moves
// the new files in one by one and then removes the obsolete ones.
class DocsOutput {
 public:
  // Checks what commit() would refuse, before any work: `out` may be absent
  // (with its parents), empty, a site ckdocs wrote when `clean` is set, or a
  // directory without a site that holds only hidden files and a CNAME (a
  // fresh gh-pages checkout). Throws std::runtime_error ("ckdocs: ...").
  DocsOutput(const std::filesystem::path& out, bool clean);
  ~DocsOutput();
  DocsOutput(const DocsOutput&) = delete;
  DocsOutput& operator=(const DocsOutput&) = delete;

  // Writes one file at its output-relative path, where the site must not have
  // one yet. The size and entry limits of a Pages site apply to everything
  // written so far.
  void write(const std::string& path, std::string_view content);
  // The name of what the site has at `path` already, if anything: `path`, or a
  // name that is spelled differently and still the same file, because the disk
  // ignores the case of letters or how an accent is composed (as on macOS and
  // Windows); a directory's name ends in `/`.
  std::optional<std::string> present(const std::string& path) const;
  bool written(const std::string& path) const { return present(path).has_value(); }
  const std::set<std::string>& files() const { return files_; }
  std::size_t bytes() const { return bytes_; }

  // Puts the site in place; `pages` goes into the marker.
  void commit(const std::string& version, std::size_t pages);
  // What the output holds that ckdocs did not write, a directory without any
  // file of ckdocs as one entry (`.git/`), sorted. Known after commit().
  const std::vector<std::string>& kept() const { return kept_; }

  struct Contents;  // of an output directory; for the implementation

 private:
  void discard() noexcept;
  void moveIn(const Contents& present);

  std::filesystem::path out_;
  std::filesystem::path temporary_;  // the build's private directory
  std::filesystem::path site_;       // the new site inside it
  std::vector<std::filesystem::path> created_parents_;  // deepest last
  std::optional<SyncLock> building_;
  std::set<std::string> directories_;
  std::set<std::string> files_;
  std::vector<std::string> kept_;
  std::size_t bytes_ = 0;
  bool committed_ = false;
};

// Clears up after builds of `out` that were killed: removes their private
// directories (never one of a build that still runs), and puts back a previous
// site such a build had moved aside. Builds do this themselves; a caller that
// reads the tree around `out` first does it before that.
void settleDocsOutput(const std::filesystem::path& out);

}  // namespace ckgit
