// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_output.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "ckgit/docs_paths.hpp"
#include "ckgit/docs_site.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/http_router.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/path_utf8.hpp"
#include "ckgit/temp_directory.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;
using docs::directoryOf;
using docs::joinPath;
using docs::lowerAscii;
using docs::normalizePath;
using docs::splitPath;

// A build's private directory holds the new site, the lock the build keeps
// while it runs (another build can tell one that is at work from one that was
// killed), and for the moment of the swap the previous site.
constexpr std::string_view kBuildingLock = ".ckdocs-building";
constexpr std::string_view kNewSite = "site";
constexpr std::string_view kPreviousSite = "previous";
constexpr std::string_view kTemporaryInfix = ".tmp-";
constexpr std::size_t kTemporarySuffixBytes = 6;     // mkdtemp's
constexpr std::size_t kWindowsSuffixBytes = 32;      // createTempDirectory's on Windows
constexpr std::size_t kRecordedHashBytes = 32;       // hexadecimal digits of SHA-256 kept per file

[[noreturn]] void outputError(const std::string& message) { throw std::runtime_error("ckdocs: " + message); }

std::string shown(const fs::path& path) { return "'" + pathToUtf8(path) + "'"; }

fs::file_status statusOf(const fs::path& path) {
  std::error_code error;
  return fs::symlink_status(path, error);
}

fs::path below(const fs::path& directory, std::string_view relative) {
  return relative.empty() ? directory : directory / pathFromUtf8(std::string(relative));
}

std::string recordOf(std::string_view path) { return sha256Hex(path).substr(0, kRecordedHashBytes); }

std::string markerText(const std::string& version, std::size_t pages, const std::set<std::string>& records) {
  std::string text = "version=2\ngenerator=ckdocs " + version + "\npages=" + std::to_string(pages) +
                     "\nfiles=" + std::to_string(records.size()) + "\n";
  for (const auto& record : records) text += record + "\n";
  return text;
}

std::optional<std::string> readFile(const fs::path& path) {
  if (!fs::is_regular_file(statusOf(path))) return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (!in && !in.eof()) return std::nullopt;
  return std::move(buffer).str();
}

void writeFile(const fs::path& path, std::string_view content) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(content.data(), static_cast<std::streamsize>(content.size()));
  stream.flush();
  if (!stream) outputError("cannot write " + shown(path));
}

std::string decodedReference(std::string_view value) {
  value = value.substr(0, value.find_first_of("#?"));
  std::string text;
  for (std::size_t at = 0; at < value.size();) {
    if (value.substr(at).starts_with("&amp;")) {
      text += '&';
      at += 5;
    } else {
      text += value[at++];
    }
  }
  return decodePathSegment(text).value_or(std::string());
}

// The files an older version wrote, which kept no record of them: its pages
// carry its name (a redirect page its fixed form), and they name everything
// else -- the images and downloads they reference, their Markdown versions --
// besides the few files with fixed names.
std::set<std::string> filesOfOlderVersion(const fs::path& site) {
  std::set<std::string> files;
  const auto take = [&](const std::string& path) {
    if (fs::is_regular_file(statusOf(below(site, path)))) files.insert(path);
  };
  std::error_code error;
  fs::recursive_directory_iterator iterator(site, fs::directory_options::skip_permission_denied, error);
  std::set<std::string> roots;
  for (const fs::recursive_directory_iterator end; !error && iterator != end; iterator.increment(error)) {
    std::error_code ignored;
    const auto& entry = *iterator;
    const auto name = pathToUtf8(entry.path().filename());
    if (entry.is_symlink(ignored) || name.starts_with(".")) {
      if (entry.is_directory(ignored)) iterator.disable_recursion_pending();
      continue;
    }
    if (!entry.is_regular_file(ignored)) continue;
    const auto path = docs::treePath(entry.path(), site);
    const auto directory = std::string(directoryOf(path));
    if (directory.ends_with("_ckdocs-mermaid") && name.size() == 68 && name.ends_with(".svg")) files.insert(path);
    if (!name.ends_with(".html")) continue;
    const auto content = readFile(entry.path());
    if (!content) continue;
    const std::string_view head = std::string_view(*content).substr(0, 16 * 1024);
    const bool page = head.find("<meta name=\"generator\" content=\"ckdocs ") != std::string_view::npos;
    const bool redirect = head.starts_with("<!doctype html><html lang=\"") &&
                          head.find("<meta http-equiv=\"refresh\" content=\"0; url=") != std::string_view::npos &&
                          head.find("<meta name=\"robots\" content=\"noindex\">") != std::string_view::npos;
    if (!page && !redirect) continue;
    files.insert(path);
    take(path + ".md");
    if (name == kDocsSiteIndexPage) roots.insert(directory);
    if (redirect) continue;
    for (const std::string_view attribute : {" href=\"", " src=\"", " srcset=\""}) {
      for (std::size_t at = content->find(attribute); at != std::string::npos; at = content->find(attribute, at)) {
        at += attribute.size();
        const auto close = content->find('"', at);
        if (close == std::string::npos) break;
        const auto value = std::string_view(*content).substr(at, close - at);
        at = close;
        if (value.empty() || value.front() == '#' || value.front() == '/' || value.find("//") != std::string_view::npos ||
            value.starts_with("mailto:")) {
          continue;
        }
        const auto reference = decodedReference(value);
        if (reference.empty() || reference.ends_with(".html") || reference.ends_with(".html.md")) continue;
        if (const auto target = normalizePath(joinPath(directory, reference))) take(*target);
      }
    }
  }
  roots.insert("");
  for (const auto& root : roots) {
    for (const std::string_view name : {std::string_view("search-index.json"), kDocsSitemapFile, kDocsLlmsFile}) {
      take(joinPath(root, name));
    }
  }
  return files;
}

void removeEmptyParents(const fs::path& root, std::string_view path) {
  std::error_code error;
  for (auto directory = directoryOf(path); !directory.empty(); directory = directoryOf(directory)) {
    // Refuses a directory that still holds something.
    if (!fs::remove(below(root, directory), error) || error) return;
  }
}

// Removes a site's own files, its marker and the directories that leaves
// empty; anything else in it stays, with the directories above it.
void removeSite(const fs::path& site, const std::vector<std::string>& own) {
  std::error_code error;
  for (const auto& file : own) {
    fs::remove(below(site, file), error);
    removeEmptyParents(site, file);
  }
  if (std::distance(fs::directory_iterator(site, error), fs::directory_iterator()) <= 1) fs::remove(site / kDocsSiteMarker, error);
  fs::remove(site, error);
}

bool isTemporaryOf(std::string_view name, std::string_view out_name) {
  if (!name.starts_with(out_name)) return false;
  name.remove_prefix(out_name.size());
  if (!name.starts_with(kTemporaryInfix)) return false;
  name.remove_prefix(kTemporaryInfix.size());
  return (name.size() == kTemporarySuffixBytes || name.size() == kWindowsSuffixBytes) &&
         std::all_of(name.begin(), name.end(), [](unsigned char byte) { return std::isalnum(byte) != 0; });
}

// An output reached through a link is the directory the link leads to, which
// is what a build has to replace -- not the link.
fs::path resolvedOutput(const fs::path& out) {
  std::error_code error;
  auto path = fs::absolute(out).lexically_normal();
  if (path.filename().empty()) path = path.parent_path();
  // Not a directory itself: a link, or what Windows calls a junction.
  if (const auto status = statusOf(path); fs::exists(status) && !fs::is_directory(status)) {
    const auto target = fs::canonical(path, error);
    if (!error) return target;
  }
  return path;
}

}  // namespace

// What an output directory holds, told apart by the marker's record.
struct DocsOutput::Contents {
  bool exists = false;
  bool marked = false;
  std::vector<std::string> own;             // files of the previous site that are still there
  std::vector<std::string> foreign;         // files, links and empty directories of anybody else
  std::set<std::string> foreign_directories;  // the directories above those
  std::set<std::string> records;            // the marker's, whether or not the files are there

  static Contents of(const fs::path& directory) {
    Contents contents;
    const auto status = statusOf(directory);
    if (!fs::exists(status)) return contents;
    contents.exists = true;
    if (!fs::is_directory(status)) outputError("output path " + shown(directory) + " exists and is not a directory");
    if (const auto marker = readFile(directory / kDocsSiteMarker)) {
      contents.marked = true;
      std::istringstream lines(*marker);
      std::string line;
      bool older = false;
      while (std::getline(lines, line)) {
        if (line == "version=1") older = true;
        if (line.size() == kRecordedHashBytes && line.find('=') == std::string::npos) contents.records.insert(line);
      }
      if (older) {
        for (const auto& file : filesOfOlderVersion(directory)) contents.records.insert(recordOf(file));
      }
    }
    contents.scan(directory, "");
    std::sort(contents.own.begin(), contents.own.end());
    std::sort(contents.foreign.begin(), contents.foreign.end());
    for (const auto& path : contents.foreign) {
      for (auto parent = directoryOf(path); !parent.empty(); parent = directoryOf(parent)) {
        contents.foreign_directories.emplace(parent);
      }
    }
    return contents;
  }

  // The foreign entries, each at the highest directory that holds no file of
  // the site: a checkout's `.git/` is one entry.
  std::vector<std::string> foreignEntries(const std::set<std::string>& site_directories, const fs::path& directory) const {
    std::set<std::string> entries;
    for (const auto& path : foreign) {
      std::string entry;
      for (const auto part : splitPath(path)) {
        entry = joinPath(entry, part);
        if (site_directories.count(entry) == 0) break;
      }
      if (fs::is_directory(statusOf(below(directory, entry)))) entry += "/";
      entries.insert(entry);
    }
    return {entries.begin(), entries.end()};
  }

 private:
  void scan(const fs::path& root, const std::string& directory) {
    std::error_code error;
    bool empty = true;
    for (fs::directory_iterator iterator(below(root, directory), error), end; !error && iterator != end; iterator.increment(error)) {
      empty = false;
      const auto name = pathToUtf8(iterator->path().filename());
      const auto path = joinPath(directory, name);
      const auto status = statusOf(iterator->path());
      if (fs::is_directory(status)) {
        if (lowerAscii(name) == ".git") foreign.push_back(path);
        else scan(root, path);
      } else if (path != kDocsSiteMarker) {
        (records.count(recordOf(path)) != 0 ? own : foreign).push_back(path);
      }
    }
    if (error) outputError("cannot read " + shown(below(root, directory)) + ": " + error.message());
    if (empty && !directory.empty()) foreign.push_back(directory);
  }
};

DocsOutput::DocsOutput(const fs::path& out, bool clean) : out_(resolvedOutput(out)) {
  settleDocsOutput(out_);
  const auto present = Contents::of(out_);
  if (present.marked) {
    if (!clean) outputError("output directory " + shown(out_) + " already holds a site; use --clean to replace it");
  } else {
    for (const auto& path : present.foreign) {
      if (path == "CNAME" || path.front() == '.') continue;
      outputError("output directory " + shown(out_) + " exists and was not written by ckdocs (it holds '" + path +
                  "'); refusing to touch it. Choose another directory, or put an empty " + std::string(kDocsSiteMarker) +
                  " file there to have the site written beside what it holds");
    }
  }
  std::error_code error;
  std::vector<fs::path> missing;
  for (auto parent = out_.parent_path(); !parent.empty() && !fs::exists(statusOf(parent)); parent = parent.parent_path()) {
    missing.push_back(parent);
    if (parent == parent.parent_path()) break;  // a drive that is not there
  }
  try {
    for (auto parent = missing.rbegin(); parent != missing.rend(); ++parent) {
      if (!fs::create_directory(*parent, error) && error) {
        outputError("cannot create " + shown(*parent) + " for the output: " + error.message());
      }
      created_parents_.push_back(*parent);
    }
    try {
      temporary_ = createTempDirectory(out_.parent_path(), pathToUtf8(out_.filename()) + std::string(kTemporaryInfix));
    } catch (const std::exception&) {
      outputError("cannot create a directory beside " + shown(out_) + " to build in; is " + shown(out_.parent_path()) + " writable?");
    }
    // Marked from the start: whatever becomes of this build, nothing takes
    // its files for somebody's sources.
    writeFile(temporary_ / kDocsSiteMarker, markerText("", 0, {}));
    building_ = SyncLock::tryAcquire(temporary_ / kBuildingLock);
    // The private directory is the owner's alone; the site in it gets the
    // permissions any new directory gets, for the web server that reads it.
    site_ = temporary_ / kNewSite;
    fs::create_directory(site_);
  } catch (...) {
    discard();
    throw;
  }
}

DocsOutput::~DocsOutput() {
  if (!committed_) discard();
}

void DocsOutput::discard() noexcept {
  std::error_code error;
  building_.reset();  // Windows cannot remove an open file
  if (!temporary_.empty()) fs::remove_all(temporary_, error);
  for (auto parent = created_parents_.rbegin(); parent != created_parents_.rend(); ++parent) fs::remove(*parent, error);
  created_parents_.clear();
}

std::optional<std::string> DocsOutput::present(const std::string& path) const {
  if (files_.count(path) != 0) return path;
  const auto place = below(site_, path);
  const auto status = statusOf(place);
  if (!fs::exists(status)) return std::nullopt;
  if (fs::is_directory(status)) return path + "/";
  for (const auto& file : files_) {
    std::error_code error;
    if (fs::equivalent(below(site_, file), place, error) && !error) return file;
  }
  return path;
}

void DocsOutput::write(const std::string& path, std::string_view content) {
  if (const auto other = present(path)) {
    if (*other == path) outputError("two files of the site would be written to '" + path + "'");
    outputError("the site would have both '" + *other + "' and '" + path + "', which are one file on this disk; rename one of them");
  }
  for (auto parent = directoryOf(path); !parent.empty(); parent = directoryOf(parent)) {
    if (!directories_.emplace(parent).second) break;
    fs::create_directories(below(site_, parent));
  }
  writeFile(below(site_, path), content);
  files_.insert(path);
  bytes_ += content.size();
  if (bytes_ > kMaximumPagesSiteBytes) outputError("the site exceeds the size limit for a Pages site");
  if (directories_.size() + files_.size() + 1 > kMaximumPagesEntries) outputError("the site exceeds the entry limit for a Pages site");
}

void DocsOutput::commit(const std::string& version, std::size_t pages) {
  std::set<std::string> records;
  for (const auto& file : files_) records.insert(recordOf(file));
  const auto marker = markerText(version, pages, records);
  writeFile(site_ / kDocsSiteMarker, marker);

  // Looked at again: the build took a while, and somebody may have added to it.
  std::error_code error;
  const auto present = Contents::of(out_);
  bool swapped = false;
  if (!present.exists) {
    fs::rename(site_, out_, error);
    if (error) outputError("cannot move the new site into place: " + error.message());
    swapped = true;
  } else if (present.foreign.empty()) {
    const fs::path previous = temporary_ / kPreviousSite;
    fs::rename(out_, previous, error);
    // An output that is a mount point cannot be renamed; its files can.
    if (!error) {
      fs::rename(site_, out_, error);
      if (error) {
        std::error_code restore;
        fs::rename(previous, out_, restore);
        outputError("cannot move the new site into place: " + error.message());
      }
      swapped = true;
      removeSite(previous, present.own);
    }
  }
  if (!swapped) {
    moveIn(present);
    writeFile(out_ / kDocsSiteMarker, marker);
    kept_ = present.foreignEntries(directories_, out_);
  }
  committed_ = true;
  building_.reset();
  if (!fs::exists(statusOf(temporary_ / kPreviousSite))) fs::remove_all(temporary_, error);
}

// Moves the new files among foreign ones. Nothing is changed before it is
// certain that no foreign file is in the way.
void DocsOutput::moveIn(const Contents& present) {
  // Names are compared without letter case: on a file system that ignores it,
  // `Readme.html` and `readme.html` are one file.
  std::map<std::string, std::string> foreign;
  std::set<std::string> foreign_directories;
  for (const auto& path : present.foreign) foreign.emplace(lowerAscii(path), path);
  for (const auto& path : present.foreign_directories) foreign_directories.insert(lowerAscii(path));
  const auto inTheWay = [&](const std::string& file, const std::string& other) {
    outputError("the site would write '" + file + "' where " + shown(out_) + " holds '" + other +
                "', which ckdocs did not write; remove or rename one of them");
  };
  for (const auto& file : files_) {
    const auto folded = lowerAscii(file);
    if (foreign_directories.count(folded) != 0) inTheWay(file, file + "/");
    if (const auto found = foreign.find(folded); found != foreign.end()) {
      // The very same file is no obstacle; it becomes the site's.
      const auto mine = readFile(below(site_, file));
      if (found->second != file || !mine || readFile(below(out_, file)) != mine) inTheWay(file, found->second);
    }
    for (auto parent = directoryOf(folded); !parent.empty(); parent = directoryOf(parent)) {
      const auto found = foreign.find(std::string(parent));
      if (found == foreign.end()) continue;
      const auto status = statusOf(below(out_, found->second));
      if (!fs::is_directory(status)) inTheWay(file, found->second);  // an empty directory may be filled
    }
  }

  // Both sites' files are the marker's until the move is complete, so a build
  // that is killed here leaves nothing the next one takes for foreign.
  auto records = present.records;
  std::set<std::string> new_names;
  for (const auto& file : files_) {
    records.insert(recordOf(file));
    new_names.insert(lowerAscii(file));
    for (auto parent = directoryOf(file); !parent.empty(); parent = directoryOf(parent)) new_names.insert(lowerAscii(parent));
  }
  writeFile(out_ / kDocsSiteMarker, markerText("", 0, records));

  std::error_code error;
  const auto removeOwn = [&](const std::string& file) {
    fs::remove(below(out_, file), error);
    if (error) outputError("cannot remove " + shown(below(out_, file)) + ": " + error.message());
    removeEmptyParents(out_, file);
  };
  // An old file whose name a new one takes in other letters, or as a
  // directory, goes first; the rest only when the new site is there.
  std::vector<std::string> obsolete;
  for (const auto& file : present.own) {
    if (files_.count(file) != 0) continue;
    if (new_names.count(lowerAscii(file)) != 0) removeOwn(file);
    else obsolete.push_back(file);
  }
  for (const auto& file : present.own) {
    // An old directory in the place of a new file: all its files are old.
    for (auto parent = directoryOf(file); !parent.empty(); parent = directoryOf(parent)) {
      if (files_.count(std::string(parent)) == 0) continue;
      if (fs::exists(statusOf(below(out_, file)))) removeOwn(file);
      break;
    }
  }
  for (const auto& file : files_) {
    const auto target = below(out_, file);
    fs::create_directories(target.parent_path(), error);
    if (error) outputError("cannot create " + shown(target.parent_path()) + ": " + error.message());
    fs::rename(below(site_, file), target, error);
    if (error) {
      // The output is another file system (a mount point): copy beside the
      // target, then rename, so a reader never sees half a file.
      const fs::path partial = fs::path(target).concat(".ckdocs-partial");
      std::error_code copied;
      fs::copy_file(below(site_, file), partial, fs::copy_options::overwrite_existing, copied);
      if (!copied) fs::rename(partial, target, copied);
      if (copied) {
        std::error_code ignored;
        fs::remove(partial, ignored);
        outputError("cannot write " + shown(target) + ": " + copied.message());
      }
    }
  }
  for (const auto& file : obsolete) {
    if (fs::exists(statusOf(below(out_, file)))) removeOwn(file);
  }
}

void settleDocsOutput(const fs::path& out_path) {
  const auto out = resolvedOutput(out_path);
  const auto out_name = pathToUtf8(out.filename());
  std::error_code error;
  std::vector<fs::path> siblings;
  for (fs::directory_iterator iterator(out.parent_path(), error), end; !error && iterator != end; iterator.increment(error)) {
    if (fs::is_directory(statusOf(iterator->path()))) siblings.push_back(iterator->path());
  }
  std::sort(siblings.begin(), siblings.end());
  // A site that was moved aside goes back when nothing took its place.
  const auto settlePrevious = [&](const fs::path& previous) {
    if (!fs::is_directory(statusOf(previous))) return;
    if (!fs::exists(statusOf(out))) {
      fs::rename(previous, out, error);
      if (!error) return;
    }
    if (const auto contents = DocsOutput::Contents::of(previous); contents.marked) removeSite(previous, contents.own);
  };
  for (const auto& directory : siblings) {
    const auto name = pathToUtf8(directory.filename());
    if (isTemporaryOf(name, out_name) && fs::is_regular_file(statusOf(directory / kBuildingLock))) {
      std::optional<SyncLock> lock;
      try {
        lock = SyncLock::tryAcquire(directory / kBuildingLock);
      } catch (const std::exception&) {
        continue;  // another account's: its own next build clears it up
      }
      if (!lock) continue;  // at work
      settlePrevious(directory / kPreviousSite);
      fs::remove_all(directory / kNewSite, error);
      fs::remove(directory / kDocsSiteMarker, error);
      lock.reset();
      fs::remove(directory / kBuildingLock, error);
      fs::remove(directory, error);
      continue;
    }
    // Versions without the lock left `<out>.tmp-XXXXXX`, unmarked and for
    // the owner alone (which Windows does not say, but its names are longer),
    // and `<out>.tmp-XXXXXX.old`. They may still be at work.
    const auto written = fs::last_write_time(directory, error);
    if (error || fs::file_time_type::clock::now() - written < std::chrono::minutes(10)) continue;
    if (name.ends_with(".old") && isTemporaryOf(std::string_view(name).substr(0, name.size() - 4), out_name)) {
      settlePrevious(directory);
    } else if (isTemporaryOf(name, out_name) && !fs::exists(statusOf(directory / kDocsSiteMarker)) &&
               (name.size() == out_name.size() + kTemporaryInfix.size() + kWindowsSuffixBytes ||
                (statusOf(directory).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none)) {
      const auto files = filesOfOlderVersion(directory);
      if (!files.empty()) removeSite(directory, {files.begin(), files.end()});
    }
  }
}

}  // namespace ckgit
