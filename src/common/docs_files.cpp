// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_files.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "ckgit/docs_paths.hpp"
#include "ckgit/docs_site.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/path_utf8.hpp"
#include "ckgit/tree_file.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;
using docs::isBelow;
using docs::joinPath;
using docs::lowerAscii;
using docs::splitPath;

// A list of a million files with long names still fits; a listing beyond that
// is no repository to take documentation from.
constexpr std::size_t kMaximumListingBytes = 256 * 1024 * 1024;

[[noreturn]] void treeError(const std::string& message) { throw std::runtime_error("ckdocs: " + message); }

std::string firstLine(std::string_view text) {
  while (!text.empty() && (text.front() == '\n' || text.front() == '\r')) text.remove_prefix(1);
  const auto end = text.find_first_of("\r\n");
  return std::string(text.substr(0, end));
}

// Git's NUL-separated output, however long, one record at a time. Standard
// error stays on the terminal: mixed into the records it would corrupt them.
std::size_t eachGitRecord(const std::vector<std::string>& arguments, const char* what,
                          const std::function<void(std::string_view)>& record) {
  auto options = docsGitOptions();
  options.timeout = std::chrono::minutes(2);
  options.output_limit = 1;
  options.inherit_stderr = true;
  std::string pending;
  std::size_t total = 0;
  options.on_output = [&](std::string_view chunk) {
    total += chunk.size();
    if (total > kMaximumListingBytes) treeError(std::string(what) + " listed more files than ckdocs can consider");
    for (;;) {
      const auto end = chunk.find('\0');
      if (end == std::string_view::npos) break;
      if (pending.empty()) {
        record(chunk.substr(0, end));
      } else {
        pending.append(chunk.substr(0, end));
        record(pending);
        pending.clear();
      }
      chunk.remove_prefix(end + 1);
    }
    pending.append(chunk);
  };
  const auto result = runProcess(arguments, options);
  if (result.timed_out) treeError(std::string(what) + " timed out");
  if (result.exit_code != 0) treeError(std::string(what) + " failed with exit code " + std::to_string(result.exit_code));
  return total;
}

// Whether `root` or a directory above it holds a `.git` entry: only then is
// Git asked, so a tree without a repository needs no Git on the machine.
bool gitEntryAbove(const fs::path& root) {
  std::error_code error;
  fs::path directory = fs::canonical(root, error);
  if (error) directory = fs::absolute(root).lexically_normal();
  for (;;) {
    if (fs::exists(fs::symlink_status(directory / ".git", error))) return true;
    const auto parent = directory.parent_path();
    if (parent == directory || parent.empty()) return false;
    directory = parent;
  }
}

std::size_t characterLength(std::string_view text) {
  std::size_t length = 1;
  while (length < text.size() && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80) ++length;
  return length;
}

// The end of the class that opens at `pattern[open]`, or npos.
std::size_t classEnd(std::string_view pattern, std::size_t open) {
  std::size_t at = open + 1;
  if (at < pattern.size() && (pattern[at] == '!' || pattern[at] == '^')) ++at;
  if (at < pattern.size() && pattern[at] == ']') ++at;  // a first `]` stands for itself
  return pattern.find(']', at);
}

bool classMatches(std::string_view inside, std::string_view character) {
  bool negated = false;
  if (!inside.empty() && (inside.front() == '!' || inside.front() == '^')) {
    negated = true;
    inside.remove_prefix(1);
  }
  bool found = false;
  while (!inside.empty() && !found) {
    const auto low = inside.substr(0, characterLength(inside));
    inside.remove_prefix(low.size());
    if (inside.size() >= 2 && inside.front() == '-') {
      inside.remove_prefix(1);
      const auto high = inside.substr(0, characterLength(inside));
      inside.remove_prefix(high.size());
      found = low <= character && character <= high;  // UTF-8 orders like the code points it encodes
    } else {
      found = low == character;
    }
  }
  return found != negated;
}

// One component against one component. A star backtracks to the last star
// only, so the work stays proportional to the two lengths' product.
bool componentMatches(std::string_view pattern, std::string_view name, bool explicit_hidden) {
  if (explicit_hidden && !name.empty() && name.front() == '.' && (pattern.empty() || pattern.front() != '.')) return false;
  std::size_t at = 0, in = 0;
  std::size_t star = std::string_view::npos, resume = 0;
  while (in < name.size()) {
    if (at < pattern.size() && pattern[at] == '*') {
      star = at++;
      resume = in;
      continue;
    }
    std::size_t next_at = std::string_view::npos, next_in = in;
    if (at < pattern.size()) {
      const auto character = name.substr(in, characterLength(name.substr(in)));
      if (pattern[at] == '?') {
        next_at = at + 1;
        next_in = in + character.size();
      } else if (pattern[at] == '[' && classEnd(pattern, at) != std::string_view::npos) {
        const auto end = classEnd(pattern, at);
        if (classMatches(pattern.substr(at + 1, end - at - 1), character)) {
          next_at = end + 1;
          next_in = in + character.size();
        }
      } else if (pattern[at] == name[in]) {
        next_at = at + 1;
        next_in = in + 1;
      }
    }
    if (next_at != std::string_view::npos) {
      at = next_at;
      in = next_in;
    } else if (star != std::string_view::npos) {
      at = star + 1;
      resume += characterLength(name.substr(resume));
      in = resume;
    } else {
      return false;
    }
  }
  while (at < pattern.size() && pattern[at] == '*') ++at;
  return at == pattern.size();
}

bool isWildcard(char byte) { return byte == '*' || byte == '?' || byte == '['; }

// The directories a pattern spells out before its first wildcard.
std::string literalBase(std::string_view pattern) {
  std::string base;
  for (const auto part : splitPath(pattern)) {
    if (std::any_of(part.begin(), part.end(), isWildcard)) break;
    base = joinPath(base, part);
  }
  return base;
}

// Walks a tree without following links. `hidden` also visits dot names (of a
// directory a pattern names); a Git directory and a written site never.
void walkTree(const fs::path& root, const std::string& base, bool hidden, const std::function<void(const std::string&)>& found) {
  const fs::path start = base.empty() ? root : root / pathFromUtf8(base);
  std::error_code error;
  fs::recursive_directory_iterator iterator(start, fs::directory_options::skip_permission_denied, error);
  if (error) treeError("cannot read " + pathToUtf8(start) + ": " + error.message());
  for (const fs::recursive_directory_iterator end; iterator != end; iterator.increment(error)) {
    if (error) break;
    const fs::directory_entry& entry = *iterator;
    const auto name = pathToUtf8(entry.path().filename());
    std::error_code ignored;
    const bool directory = !entry.is_symlink(ignored) && entry.is_directory(ignored);
    if (name.empty() || (name.front() == '.' && !hidden) || docsPathIsGitInternal(name) || entry.is_symlink(ignored) ||
        (directory && fs::is_regular_file(fs::symlink_status(entry.path() / kDocsSiteMarker, ignored)))) {
      if (entry.is_directory(ignored)) iterator.disable_recursion_pending();
      continue;
    }
    if (!entry.is_regular_file(ignored)) continue;
    found(pathToUtf8(entry.path().lexically_relative(root)));
  }
  if (error) treeError("cannot read " + pathToUtf8(start) + ": " + error.message());
}

bool isRegularTreeFile(const fs::path& root, std::string_view path) {
  std::vector<std::string> parts;
  for (const auto part : splitPath(path)) parts.emplace_back(part);
  return platform::readTreeFile(root, parts, std::numeric_limits<std::uintmax_t>::max(), false, true).status ==
         platform::TreeFileStatus::Ok;
}

}  // namespace

ProcessOptions docsGitOptions() {
  ProcessOptions options;
  options.timeout = std::chrono::seconds(20);
  for (const auto* name : {"GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_PREFIX", "GIT_NAMESPACE",
                           "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CEILING_DIRECTORIES",
                           "GIT_LITERAL_PATHSPECS", "GIT_GLOB_PATHSPECS", "GIT_NOGLOB_PATHSPECS", "GIT_ICASE_PATHSPECS"}) {
    options.environment[name] = std::nullopt;
  }
  options.environment["GIT_OPTIONAL_LOCKS"] = "0";
  options.environment["GIT_TERMINAL_PROMPT"] = "0";
  options.environment["LC_ALL"] = "C";
  return options;
}

bool docsPathIsHidden(std::string_view path) {
  const auto parts = splitPath(path);
  return std::any_of(parts.begin(), parts.end(), [](std::string_view part) { return part.front() == '.'; });
}

bool docsPathIsGitInternal(std::string_view path) {
  const auto parts = splitPath(path);
  return std::any_of(parts.begin(), parts.end(), [](std::string_view part) {
    auto name = lowerAscii(part);
    if (name.starts_with("git~") && name.size() == 5) return true;  // the 8.3 name of `.git`
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
    return name == ".git";
  });
}

std::string docsPatternProblem(std::string_view pattern) {
  if (pattern.empty()) return "is empty";
  if (pattern.front() == '!') return "begins with '!'; a pattern cannot take back what another one matches";
  if (pattern.front() == '/') return "begins with '/'; patterns are relative to the repository or the source directory already";
  if (pattern.find('\\') != std::string_view::npos) return "contains '\\'; use '/' between directories";
  if (pattern.find('{') != std::string_view::npos && pattern.find('}') != std::string_view::npos) {
    return "uses '{...}'; list one pattern for each alternative instead";
  }
  if (!isSafeRelativePath(pattern)) return "must be a relative path inside the repository, without '.' or '..'";
  bool everything = true;
  for (const auto part : splitPath(pattern)) {
    if (part != "*" && part != "**") everything = false;
    if (part != "**" && part.find("**") != std::string_view::npos) return "uses '**' inside a name; it stands for whole directories only";
    for (std::size_t at = part.find('['); at != std::string_view::npos; at = part.find('[', at)) {
      const auto end = classEnd(part, at);
      if (end == std::string_view::npos) return "opens '[' without closing it";
      at = end + 1;
    }
  }
  return everything ? "matches everything" : "";
}

bool docsPatternMatches(std::string_view pattern, std::string_view path, bool explicit_hidden) {
  while (pattern.size() > 1 && pattern.back() == '/') pattern.remove_suffix(1);
  if (pattern.empty() || path.empty()) return false;
  // What lies below the directory a pattern names has to be visible.
  const auto visible = [&](std::string_view rest) { return !explicit_hidden || !docsPathIsHidden(rest); };
  // A name that holds a wildcard character is still named by itself.
  if (path == pattern || isBelow(path, pattern)) return visible(path.substr(pattern.size()));
  auto wanted = splitPath(pattern);
  if (wanted.size() == 1 && isWildcard(pattern.front())) wanted.insert(wanted.begin(), "**");
  const auto parts = splitPath(path);
  const auto rest_visible = [&](std::size_t from) {
    return std::all_of(parts.begin() + static_cast<std::ptrdiff_t>(from), parts.end(), visible);
  };
  // The pattern may match any directory above the path, as if `**` followed.
  std::size_t at = 0, in = 0;
  std::size_t deep = std::string_view::npos, resume = 0;
  while (in < parts.size()) {
    if (at == wanted.size()) return rest_visible(in);
    if (wanted[at] == "**") {
      deep = at++;
      resume = in;
      if (at == wanted.size()) return rest_visible(in);
      continue;
    }
    if (componentMatches(wanted[at], parts[in], explicit_hidden)) {
      ++at;
      ++in;
    } else if (deep != std::string_view::npos && visible(parts[resume])) {
      at = deep + 1;
      in = ++resume;
    } else {
      return false;
    }
  }
  return at == wanted.size();
}

std::shared_ptr<const DocsTree> DocsTree::open(const fs::path& root, bool complete, std::optional<Origin> origin) {
  const std::shared_ptr<DocsTree> tree(new DocsTree(root));
  tree->origin_ = std::move(origin);
  std::error_code error;
  if (fs::exists(fs::symlink_status(root / kDocsSiteMarker, error))) {
    treeError("'" + pathToUtf8(root) + "' is a site ckdocs wrote, not the source of one");
  }
  const bool ask = complete ? fs::exists(fs::symlink_status(root / ".git", error)) : gitEntryAbove(root);
  if (!ask) return tree;

  const std::vector<std::string> git{"git", "-C", pathToUtf8(root)};
  const auto run = [&](std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), git.begin(), git.end());
    return runProcess(arguments, docsGitOptions());
  };
  const auto inside = run({"rev-parse", "--is-inside-work-tree"});
  if (inside.timed_out) treeError("git rev-parse timed out");
  if (inside.exit_code != 0) {
    // A stray `.git` that is no repository: Git looks past it, and so does this.
    if (inside.output.find("not a git repository (or any") != std::string::npos) return tree;
    treeError("there is a Git repository around '" + pathToUtf8(root) + "', but Git cannot use it: " + firstLine(inside.output));
  }
  if (!firstLine(inside.output).starts_with("true")) {
    treeError("'" + pathToUtf8(root) + "' lies inside a Git directory, not in a work tree");
  }
  const auto facts = run({"rev-parse", "--is-shallow-repository", "--git-path", "index", "--show-prefix"});
  if (facts.exit_code != 0 || facts.timed_out) treeError("git rev-parse failed: " + firstLine(facts.output));
  std::vector<std::string> lines;
  for (std::size_t start = 0; start < facts.output.size();) {
    const auto end = facts.output.find('\n', start);
    lines.push_back(facts.output.substr(start, end == std::string::npos ? end : end - start));
    if (end == std::string::npos) break;
    start = end + 1;
  }
  if (lines.size() < 2) treeError("git rev-parse gave no usable answer: " + firstLine(facts.output));
  const std::string prefix = lines.size() > 2 ? lines[2] : std::string();
  tree->watched_.push_back(root / pathFromUtf8(lines[1]));

  auto listing = git;
  listing.insert(listing.end(), {"ls-files", "-z", "--stage"});
  eachGitRecord(listing, "git ls-files", [&](std::string_view record) {
    // "<mode> <object> <stage>\t<path>"
    const auto tab = record.find('\t');
    if (tab == std::string_view::npos) return;
    if (record.starts_with("160000 ")) tree->submodules_ = true;
    else tree->tracked_.emplace_back(record.substr(tab + 1));
  });
  if (tree->submodules_) {
    tree->own_ = std::move(tree->tracked_);
    tree->tracked_.clear();
    auto recursive = git;
    recursive.insert(recursive.end(), {"ls-files", "-z", "--cached", "--recurse-submodules"});
    eachGitRecord(recursive, "git ls-files --recurse-submodules",
                  [&](std::string_view record) { tree->tracked_.emplace_back(record); });
  }
  for (auto* files : {&tree->tracked_, &tree->own_}) {
    std::sort(files->begin(), files->end());
    files->erase(std::unique(files->begin(), files->end()), files->end());
  }
  if (tree->tracked_.empty() && !prefix.empty()) {
    // A directory the repository ignores as a whole -- generated
    // documentation in a build folder -- is not part of it.
    const auto ignored = run({"check-ignore", "--quiet", "."});
    if (ignored.timed_out || ignored.exit_code > 1) treeError("git check-ignore failed: " + firstLine(ignored.output));
    if (ignored.exit_code == 0) return std::shared_ptr<DocsTree>(new DocsTree(root));
  }
  tree->repository_ = true;
  tree->origin_ = Origin{root, "HEAD", prefix, lines[0] == "true"};
  return tree;
}

std::vector<std::string> DocsTree::pageFiles(const std::string& source) const {
  std::vector<std::string> files;
  if (repository_) {
    for (const auto& file : submodules_ ? own_ : tracked_) {
      if (isBelow(file, source) || file == "README.md" || file == "index.md") files.push_back(file);
    }
  } else {
    walkTree(root_, source, false, [&](const std::string& file) { files.push_back(file); });
    if (!source.empty()) {
      for (const auto* name : {"README.md", "index.md"}) {
        if (isRegularTreeFile(root_, name)) files.emplace_back(name);
      }
    }
  }
  files.erase(std::remove_if(files.begin(), files.end(),
                             [&](const std::string& file) { return docsPathIsHidden(file) || !writtenSite(file).empty(); }),
              files.end());
  std::sort(files.begin(), files.end());
  files.erase(std::unique(files.begin(), files.end()), files.end());
  return files;
}

// The directory of a written site that holds `path`; empty when none does.
std::string DocsTree::writtenSite(std::string_view path) const {
  for (auto slash = path.find('/'); slash != std::string_view::npos; slash = path.find('/', slash + 1)) {
    const auto directory = path.substr(0, slash);
    auto known = written_sites_.find(directory);
    if (known == written_sites_.end()) {
      known = written_sites_.emplace(std::string(directory),
                                     isRegularTreeFile(root_, joinPath(directory, kDocsSiteMarker))).first;
    }
    if (known->second) return std::string(directory);
  }
  return {};
}

std::string DocsTree::refusal(std::string_view path, const std::vector<std::string>& publish) const {
  if (docsPathIsGitInternal(path)) return "belongs to a Git directory, which is never published";
  if (const auto site = writtenSite(path); !site.empty()) return "is part of '" + site + "', a site ckdocs wrote";
  const bool known = !repository_ || std::binary_search(tracked_.begin(), tracked_.end(), path);
  if (std::any_of(publish.begin(), publish.end(), [&](const std::string& pattern) {
        // A pattern that begins with a wildcard names no place: it reaches
        // tracked files only, not every build folder of the work tree.
        return docsPatternMatches(pattern, path, true) && (known || !literalBase(pattern).empty());
      })) {
    return {};
  }
  if (docsPathIsHidden(path)) {
    return "is a hidden file or inside a hidden directory; name it under publish in ckdocs.yml if it belongs on the site";
  }
  if (known) return {};
  if (by_lower_case_.empty()) {
    for (const auto& file : tracked_) by_lower_case_.emplace(lowerAscii(file), file);
  }
  if (const auto other = by_lower_case_.find(lowerAscii(path)); other != by_lower_case_.end()) {
    return "is tracked by Git as '" + other->second + "'; upper and lower case must match";
  }
  return "is not tracked by Git, so another checkout lacks it; run git add, or name it under publish in ckdocs.yml";
}

std::vector<std::string> DocsTree::publishedFiles(const std::vector<std::string>& publish) const {
  std::set<std::string> files;
  const auto add = [&](const std::string& file) {
    if (!refusal(file, publish).empty()) return;
    files.insert(file);
    if (files.size() > kMaximumPagesEntries) treeError("publish in ckdocs.yml names more files than a site can hold");
  };
  for (const auto& pattern : publish) {
    if (isRegularTreeFile(root_, pattern)) {
      add(pattern);
      continue;
    }
    const auto base = literalBase(pattern);
    if (repository_ && base.empty()) {
      for (const auto& file : tracked_) {
        if (docsPatternMatches(pattern, file, true)) add(file);
      }
      continue;
    }
    // Only the place the pattern names is walked, hidden names included: the
    // pattern itself decides about those.
    std::error_code error;
    if (!base.empty() && !fs::is_directory(fs::symlink_status(root_ / pathFromUtf8(base), error))) continue;
    walkTree(root_, base, true, [&](const std::string& file) {
      if (docsPatternMatches(pattern, file, true)) add(file);
    });
  }
  return {files.begin(), files.end()};
}

}  // namespace ckgit
