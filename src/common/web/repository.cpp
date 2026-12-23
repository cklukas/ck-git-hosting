// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/web_repository.hpp"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <ctime>
#include <deque>
#include <iterator>
#include <limits>
#include <sstream>
#include <unordered_map>
#include "ckgit/http_router.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {
constexpr std::size_t kHistoryLimit = 200000;
std::string trim(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  return s;
}
std::vector<std::string> split(std::string_view s, char separator) {
  std::vector<std::string> result;
  for (std::size_t i = 0; i < s.size();) {
    auto end = s.find(separator, i);
    if (end == std::string_view::npos) end = s.size();
    result.emplace_back(s.substr(i, end - i));
    i = end + 1;
  }
  return result;
}
std::int64_t number(std::string_view s) {
  std::int64_t n{};
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (ec != std::errc{} || end != s.data() + s.size()) throw WebError(503, "Invalid Git numeric data.");
  return n;
}
std::vector<WebCommit> parseCommits(std::string_view data) {
  std::vector<WebCommit> result;
  // -z terminates records; the seven internal fields are also NUL-delimited.
  while (!data.empty()) {
    while (!data.empty() && (data.front() == '\n' || data.front() == '\0')) data.remove_prefix(1);
    if (data.empty()) break;
    std::vector<std::string> fields;
    for (int i = 0; i < 8; ++i) {
      auto end = data.find('\0');
      if (end == std::string_view::npos) throw WebError(503, "Incomplete commit data.");
      fields.emplace_back(data.substr(0, end));
      data.remove_prefix(end + 1);
    }
    if (!isObjectId(fields[0])) throw WebError(503, "Invalid commit data.");
    WebCommit commit;
    commit.id = fields[0]; commit.parents = split(fields[1], ' ');
    if (commit.parents.size() > kMaximumCommitParents) throw WebError(413, "Commit exceeds the 128-parent viewing limit.");
    for (const auto& parent : commit.parents) if (!isObjectId(parent)) throw WebError(503, "Invalid parent.");
    commit.author = fields[2]; commit.epoch = number(fields[3]); commit.subject = fields[4];
    commit.committer = fields[5]; commit.author_epoch = number(fields[6]); commit.message = fields[7];
    result.push_back(std::move(commit));
  }
  return result;
}
const std::string kFormat = "--format=%H%x00%P%x00%an%x00%ct%x00%s%x00%cn%x00%at%x00%B%x00";
// The same fields for lists, which show no message body: fifty long messages
// must not push a page over its output limit.
const std::string kListFormat = "--format=%H%x00%P%x00%an%x00%ct%x00%s%x00%cn%x00%at%x00%x00";
constexpr std::chrono::milliseconds kGitTimeLimit{10000};
// No object name, path or number Git lists comes near this.
constexpr std::size_t kMaximumRecordBytes = 64 * 1024;
std::string lower(std::string s) {
  for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return s;
}
// "<mode> <type> <id>[ <size>]\t<name>", as ls-tree -z prints it.
TreeEntry parseTreeEntry(std::string_view record, bool with_size) {
  const auto tab = record.find('\t');
  const auto fields = split(record.substr(0, tab), ' ');
  if (tab == std::string_view::npos || fields.size() < (with_size ? 4u : 3u) || fields[0].empty() ||
      (fields[1] != "tree" && fields[1] != "blob" && fields[1] != "commit") || !isObjectId(fields[2]))
    throw WebError(503, "Invalid tree entry.");
  TreeEntry entry;
  entry.mode = fields[0]; entry.type = fields[1]; entry.id = fields[2];
  entry.name = record.substr(tab + 1);
  // The size is right-aligned with spaces, and "-" for folders and submodules.
  if (with_size && fields.back() != "-") entry.size = static_cast<std::uint64_t>(number(fields.back()));
  return entry;
}
}  // namespace

WebRepository::WebRepository(std::filesystem::path repository, std::chrono::steady_clock::time_point deadline)
    : repository_(std::move(repository)), deadline_(deadline) {
  std::error_code error;
  auto status = std::filesystem::symlink_status(repository_, error);
  if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status))
    throw WebError(404, "Repository is no longer available.");
}
std::vector<std::string> WebRepository::command(std::vector<std::string> arguments) const {
  // Paths come from tree listings and URLs, so a name such as "*.txt" or
  // ":(top)" always means exactly that file, never a pattern.
  std::vector<std::string> result{"git", "--no-optional-locks", "--literal-pathspecs", "--git-dir",
      repository_.string(), "-c", "core.quotePath=false", "-c", "log.showSignature=false"};
  result.insert(result.end(), std::make_move_iterator(arguments.begin()), std::make_move_iterator(arguments.end()));
  return result;
}
std::chrono::milliseconds WebRepository::timeLeft() const {
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now());
  if (remaining.count() <= 0) throw WebError(503, "Repository request exceeded its time limit.");
  return remaining;
}
ProcessResult WebRepository::git(std::vector<std::string> arguments, std::size_t limit,
                                 bool allow_failure, bool allow_truncation) const {
  auto result = runProcess(command(std::move(arguments)), std::min(timeLeft(), kGitTimeLimit), limit);
  // Time may suffice on the next try; a size limit is met every time.
  if (result.timed_out) throw WebError(503, "Repository data could not be read within the time limit.");
  if (result.output_truncated && !allow_truncation) throw WebError(413, "Repository data exceeds the size limit of this view.");
  if (result.exit_code != 0 && !allow_failure) throw WebError(503, "Repository data could not be read.");
  return result;
}
WebRepository::Walk WebRepository::walk(std::vector<std::string> arguments, char separator,
                                        const std::function<bool(std::string_view)>& record) const {
  bool stopped = false;
  std::string pending;
  ProcessOptions options;
  options.timeout = std::min(timeLeft(), kGitTimeLimit);
  options.output_limit = 0;
  // Only records may reach the callback; Git's messages go to the server log.
  options.inherit_stderr = true;
  options.on_output = [&](std::string_view chunk) {
    while (!stopped && !chunk.empty()) {
      const auto end = chunk.find(separator);
      if (pending.size() + std::min(end, chunk.size()) > kMaximumRecordBytes)
        throw WebError(503, "Repository data could not be read.");
      pending.append(chunk.substr(0, end));
      if (end == std::string_view::npos) return;
      chunk.remove_prefix(end + 1);
      stopped = !record(pending);
      pending.clear();
    }
  };
  options.should_continue = [&] { return !stopped; };
  const auto result = runProcess(command(std::move(arguments)), options);
  if (stopped) return Walk::kStopped;
  if (result.timed_out) return Walk::kTimedOut;
  return result.exit_code == 0 ? Walk::kFinished : Walk::kFailed;
}
ResolvedRef WebRepository::resolve(const std::string& ref) const {
  if (!isObjectId(ref) && !isValidBranchName(ref)) throw WebError(404, "Invalid ref.");
  auto resolveOne = [&](const std::string& name) {
    auto r = git({"rev-parse", "--verify", "--end-of-options", name + "^{commit}"}, 4096, true);
    auto id = trim(r.output);
    return r.exit_code == 0 && isObjectId(id) ? id : std::string{};
  };
  if (isObjectId(ref) || ref.rfind("heads/", 0) == 0 || ref.rfind("tags/", 0) == 0) {
    auto id = resolveOne(isObjectId(ref) ? ref : "refs/" + ref);
    if (id.empty()) throw WebError(404, "Ref or commit was not found.");
    return {id, ref, false};
  }
  const auto branch = resolveOne("refs/heads/" + ref), tag = resolveOne("refs/tags/" + ref);
  if (branch.empty() && tag.empty()) throw WebError(404, "Branch or tag was not found.");
  return {branch.empty() ? tag : branch, (branch.empty() ? "tags/" : "heads/") + ref,
          !branch.empty() && !tag.empty()};
}
FolderPage WebRepository::folder(const std::string& id, const std::string& path, std::size_t page_size,
                                 std::size_t page, const std::string& containing) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  const std::vector<std::string> list{"ls-tree", "-z", id + ":" + path};
  // Folders come first, so the place of a file is known only once all folders
  // are counted. The first pass counts, and keeps the entries as long as they
  // may all fit on one page; only a larger folder needs the second pass.
  std::size_t folders = 0, files = 0;
  std::optional<std::size_t> wanted;
  bool wanted_is_folder = false;
  FolderPage result;
  const auto read = [&](const std::function<void(std::string_view)>& entry) {
    const auto outcome = walk(list, '\0', [&](std::string_view record) { entry(record); return true; });
    if (outcome == Walk::kTimedOut) throw WebError(503, "This folder could not be read within the time limit.");
    if (outcome != Walk::kFinished) throw WebError(404, "Directory was not found.");
  };
  const auto isFolder = [](std::string_view record) { return record.starts_with("040000 "); };
  read([&](std::string_view record) {
    const bool is_folder = isFolder(record);
    auto& position = is_folder ? folders : files;
    if (!containing.empty() && record.ends_with(containing) &&
        record.substr(0, record.size() - containing.size()).ends_with('\t')) {
      wanted = position;
      wanted_is_folder = is_folder;
    }
    ++position;
    if (folders + files <= page_size) result.entries.push_back(parseTreeEntry(record, false));
    else result.entries.clear();
  });
  result.total = folders + files;
  result.pages = result.total == 0 ? 1 : (result.total + page_size - 1) / page_size;
  if (!containing.empty()) {
    if (!wanted) throw WebError(404, "File was not found.");
    page = (*wanted + (wanted_is_folder ? 0 : folders)) / page_size + 1;
  }
  if (page < 1 || page > result.pages)
    throw WebError(404, "This folder has " + std::to_string(result.pages) + (result.pages == 1 ? " page." : " pages."));
  result.page = page;
  if (result.total > page_size) {
    const std::size_t first = (page - 1) * page_size, end = first + page_size;
    std::size_t next_folder = 0, next_file = folders;
    read([&](std::string_view record) {
      const auto position = isFolder(record) ? next_folder++ : next_file++;
      if (position >= first && position < end) result.entries.push_back(parseTreeEntry(record, false));
    });
  }
  std::stable_partition(result.entries.begin(), result.entries.end(), [](const auto& entry) { return entry.type == "tree"; });
  return result;
}
std::optional<TreeEntry> WebRepository::readme(const std::string& id, const std::string& path) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  static constexpr std::string_view names[]{"readme.md", "readme.markdown", "readme", "readme.txt"};
  std::size_t best = std::size(names);
  std::string found;
  const auto outcome = walk({"ls-tree", "-z", id + ":" + path}, '\0', [&](std::string_view record) {
    const auto tab = record.find('\t');
    if (tab == std::string_view::npos || record.starts_with("120000 ") || record.substr(0, tab).find(" blob ") == std::string_view::npos)
      return true;
    const auto rank = static_cast<std::size_t>(std::find(std::begin(names), std::end(names), lower(std::string(record.substr(tab + 1)))) - std::begin(names));
    if (rank < best) { best = rank; found = record.substr(tab + 1); }
    return best != 0;
  });
  if (outcome == Walk::kTimedOut) throw WebError(503, "This folder could not be read within the time limit.");
  if (outcome == Walk::kFailed) throw WebError(404, "Directory was not found.");
  if (found.empty()) return std::nullopt;
  return entry(id, path.empty() ? found : path + "/" + found);
}
std::vector<TreeEntry> WebRepository::fileTree(const std::string& id) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  const auto result = git({"ls-tree", "-r", "-t", "-z", id}, 4 * 1024 * 1024, false, true);
  if (result.output_truncated) throw TreeLimitError("File tree exceeds the sidebar output limit.");
  std::vector<TreeEntry> entries;
  for (const auto& record : split(result.output, '\0')) {
    auto entry = parseTreeEntry(record, false);
    if (static_cast<std::size_t>(std::count(entry.name.begin(), entry.name.end(), '/')) + 1 > kMaximumTreeDepth)
      throw TreeLimitError("File tree exceeds the 32-level sidebar limit.");
    entries.push_back(std::move(entry));
    if (entries.size() > kMaximumTreeEntries) throw TreeLimitError("File tree exceeds the 5000-entry sidebar limit.");
  }
  return entries;
}
TreeEntry WebRepository::entry(const std::string& id, const std::string& path) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  auto listing = git({"ls-tree", "-z", "--long", id, "--", path}, kMaximumRecordBytes, true).output;
  if (!listing.empty() && listing.back() == '\0') listing.pop_back();
  if (listing.empty() || !listing.ends_with("\t" + path)) throw WebError(404, "File was not found.");
  auto entry = parseTreeEntry(listing, true);
  entry.name = path.substr(path.rfind('/') + 1);
  return entry;
}
std::string WebRepository::blob(const TreeEntry& entry, std::size_t limit) const {
  if (entry.type != "blob" || !isObjectId(entry.id)) throw WebError(404, "This entry is not a file.");
  if (entry.size > limit) throw WebError(413, "File exceeds this view's size limit.");
  auto result = git({"cat-file", "blob", entry.id}, limit);
  if (result.output.size() != entry.size) throw WebError(503, "Incomplete file data.");
  return result.output;
}
WebCommit WebRepository::commit(const std::string& id) const {
  auto commits = parseCommits(git({"show", "-s", "--no-notes", kFormat, "--end-of-options", id}, 1024 * 1024).output);
  if (commits.size() != 1) throw WebError(404, "Commit was not found.");
  return commits.front();
}
CommitPage WebRepository::commits(const std::string& id, const std::string& cursor, bool after) const {
  return pathCommits(id, {}, false, cursor, after);
}
CommitPage WebRepository::pathCommits(const std::string& id, const std::string& path, bool is_file,
                                      const std::string& cursor, bool after) const {
  if (!isObjectId(id) || (!cursor.empty() && !isObjectId(cursor))) throw WebError(404, "Invalid commit.");
  // Every page is cut from one and the same walk of the pinned tip, found by
  // the commit it starts at. Git's own --skip and --max-count cannot do that:
  // with --follow the first counts every commit walked and the second only
  // those shown, so a page addressed by numbers lands somewhere else.
  std::vector<std::string> list;
  if (path.empty()) {
    list = {"rev-list", "--date-order", id, "--"};
  } else {
    list = {"log", "--date-order", "--no-notes", "--no-color", "--format=%H"};
    // A rename is followed for a file only; Git accepts no folder there.
    if (is_file) list.push_back("--follow");
    list.insert(list.end(), {"--end-of-options", id, "--", path});
  }
  // At most one page of names is held, however long the history is.
  std::deque<std::string> ids;
  bool reached = cursor.empty();
  CommitPage page;
  const auto outcome = walk(std::move(list), '\n', [&](std::string_view commit) {
    if (after && !cursor.empty()) {
      if (commit == cursor) {
        reached = page.has_more = true;
        return false;
      }
      if (ids.size() == kCommitPageSize) {
        ids.pop_front();
        page.has_newer = true;
      }
    } else if (!reached) {
      reached = page.has_newer = commit == cursor;
      return true;
    } else if (ids.size() == kCommitPageSize) {
      page.has_more = true;
      return false;
    }
    ids.emplace_back(commit);
    return true;
  });
  if (outcome == Walk::kFailed) throw WebError(503, "Repository data could not be read.");
  if (outcome == Walk::kTimedOut) {
    // What was found is shown and marked as unfinished, unless it is not yet
    // the requested page.
    if (!reached || ids.empty()) throw WebError(503, "This part of the history could not be read within the time limit.");
    page.incomplete = true;
  }
  if (!reached) throw WebError(404, "Paging cursor is not in this history.");
  if (ids.empty()) return page;
  std::vector<std::string> details{"log", "--no-walk=unsorted", "--no-notes", "--no-color", kListFormat, "--end-of-options"};
  details.insert(details.end(), ids.begin(), ids.end());
  details.push_back("--");
  page.commits = parseCommits(git(std::move(details), 1024 * 1024).output);
  if (page.commits.size() != ids.size()) throw WebError(503, "Incomplete commit data.");
  return page;
}
BlamePage WebRepository::blame(const std::string& id, const std::string& path, const TreeEntry& e) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  if (e.type != "blob") throw WebError(404, "This entry is not a file.");
  if (e.mode == "120000") throw WebError(415, "Blame is unavailable for symbolic links.");
  if (e.size > kMaximumPreviewBytes) throw WebError(413, "File exceeds the 512 KiB blame preview limit.");
  const std::string raw = blob(e, kMaximumPreviewBytes);
  if (!isTextBlob(raw)) throw WebError(415, "Binary file; blame is unavailable.");
  if (raw.empty()) return {};
  const auto result = git({"blame", "--porcelain", id, "--", path}, 8 * 1024 * 1024, false, true);
  struct CommitMeta {
    std::string author;
    std::int64_t author_epoch{};
    std::string summary;
  };
  std::unordered_map<std::string, CommitMeta> meta_cache;
  BlamePage page;
  page.truncated = result.output_truncated;
  std::string_view text(result.output);
  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto nl = text.find('\n', pos);
    const std::string_view header = text.substr(pos, nl == std::string_view::npos ? text.size() - pos : nl - pos);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
    if (header.empty()) continue;
    const auto sp1 = header.find(' ');
    if (sp1 == std::string_view::npos) break;
    const std::string oid(header.substr(0, sp1));
    if (!isObjectId(oid)) {
      if (result.output_truncated) { page.truncated = true; break; }
      throw WebError(503, "Invalid blame commit header.");
    }
    const auto sp2 = header.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) break;
    const auto sp3 = header.find(' ', sp2 + 1);
    const std::string_view final_line_sv = header.substr(sp2 + 1, sp3 == std::string_view::npos ? header.size() - sp2 - 1 : sp3 - sp2 - 1);
    std::size_t final_line = 0;
    const auto [lend, lec] = std::from_chars(final_line_sv.data(), final_line_sv.data() + final_line_sv.size(), final_line);
    if (lec != std::errc{} || lend != final_line_sv.data() + final_line_sv.size()) {
      if (result.output_truncated) { page.truncated = true; break; }
      throw WebError(503, "Invalid blame line number.");
    }
    auto& meta = meta_cache[oid];
    std::string content;
    bool got_content = false;
    while (pos < text.size()) {
      const auto lnl = text.find('\n', pos);
      const std::string_view line = text.substr(pos, lnl == std::string_view::npos ? text.size() - pos : lnl - pos);
      if (lnl == std::string_view::npos) {
        if (!line.empty() && line.front() == '\t') {
          content.assign(line.substr(1));
          got_content = true;
        }
        pos = text.size();
        break;
      }
      pos = lnl + 1;
      if (!line.empty() && line.front() == '\t') {
        content.assign(line.substr(1));
        got_content = true;
        break;
      }
      if (line.starts_with("author ")) {
        meta.author.assign(line.substr(7));
      } else if (line.starts_with("author-time ")) {
        meta.author_epoch = number(line.substr(12));
      } else if (line.starts_with("summary ")) {
        meta.summary.assign(line.substr(8));
      }
    }
    if (!got_content) break;
    if (page.lines.size() >= kMaximumBlameLines) {
      page.truncated = true;
      break;
    }
    page.lines.push_back(BlameLine{oid, meta.author, meta.author_epoch, meta.summary, final_line, std::move(content)});
  }
  return page;
}
CompareData WebRepository::compare(const std::string& base_ref, const std::string& head_ref) const {
  CompareData data;
  data.base = resolve(base_ref);
  data.head = resolve(head_ref);
  const std::string triple = data.base.id + "..." + data.head.id;
  const std::string range = data.base.id + ".." + data.head.id;
  const auto counts = trim(git({"rev-list", "--left-right", "--count", "--end-of-options", triple}, 4096).output);
  const auto tab = counts.find('\t');
  if (tab != std::string::npos) {
    data.behind = static_cast<std::size_t>(std::max<std::int64_t>(0, number(std::string_view(counts).substr(0, tab))));
    data.ahead = static_cast<std::size_t>(std::max<std::int64_t>(0, number(std::string_view(counts).substr(tab + 1))));
  }
  auto rows = parseCommits(git({"log", "--date-order", "--no-notes", "-n",
                                std::to_string(kMaximumCompareCommits + 1),
                                kListFormat, "--end-of-options", range, "--"}, 2 * 1024 * 1024).output);
  data.commits_truncated = rows.size() > kMaximumCompareCommits;
  if (data.commits_truncated) rows.resize(kMaximumCompareCommits);
  data.commits = std::move(rows);
  data.stat = git({"diff", "--no-ext-diff", "--no-textconv", "--no-color", "--stat", "--stat-width=100",
                   triple, "--"}, 128 * 1024, true, true);
  if (data.stat.exit_code != 0) {
    data.stat = git({"diff", "--no-ext-diff", "--no-textconv", "--no-color", "--stat", "--stat-width=100",
                     data.base.id, data.head.id, "--"}, 128 * 1024, false, true);
  }
  data.diff = git({"diff", "--no-ext-diff", "--no-textconv", "--no-color", "-p",
                   triple, "--"}, kMaximumDiffBytes, true, true);
  if (data.diff.exit_code != 0) {
    data.diff = git({"diff", "--no-ext-diff", "--no-textconv", "--no-color", "-p",
                     data.base.id, data.head.id, "--"}, kMaximumDiffBytes, false, true);
  }
  return data;
}
std::string WebRepository::commitByPrefix(const std::string& prefix) const {
  if (!isShortObjectId(prefix)) throw WebError(404, "Invalid commit.");
  // Asks for object names only: "rev-parse <prefix>" would prefer a branch or
  // tag that happens to be called like that.
  constexpr std::size_t kMaximumCandidates = 16;
  std::vector<std::string> objects;
  const auto outcome = walk({"rev-parse", "--disambiguate=" + prefix}, '\n', [&](std::string_view id) {
    objects.emplace_back(id);
    return objects.size() <= kMaximumCandidates;
  });
  if (outcome == Walk::kTimedOut || outcome == Walk::kFailed) throw WebError(503, "Repository data could not be read.");
  std::string found;
  for (const auto& id : objects) {
    if (objects.size() <= kMaximumCandidates && trim(git({"cat-file", "-t", id}, 4096, true).output) != "commit") continue;
    if (!found.empty()) throw WebError(404, "More than one commit starts with " + prefix + ". Add more digits.");
    found = id;
  }
  if (found.empty()) throw WebError(404, "No commit starts with " + prefix + ".");
  return found;
}
SearchResult WebRepository::search(const std::string& id, const std::string& query, bool exact_case,
                                   std::chrono::milliseconds limit) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  if (query.empty() || query.size() > kMaximumSearchQueryBytes) {
    throw WebError(400, "Search query must be between 1 and 256 bytes.");
  }
  for (const unsigned char c : query) {
    if (c < 0x20 || c == 0x7f) throw WebError(400, "Search query contains invalid control characters.");
  }
  std::vector<std::string> arguments{"grep", "-I", "-n", "-z", "--fixed-strings", "--max-count=20"};
  if (!exact_case) arguments.push_back("--ignore-case");
  arguments.insert(arguments.end(), {"-e", query, id, "--"});
  // Git prints as it finds, so what a time-out leaves behind is a correct
  // beginning; only its last line may be cut.
  const auto result = runProcess(command(std::move(arguments)), std::min(timeLeft(), limit), 512 * 1024);
  if (!result.timed_out && result.exit_code != 0 && result.exit_code != 1) {
    throw WebError(503, "Repository search could not be completed.");
  }
  SearchResult out;
  out.truncated = result.output_truncated;
  out.incomplete = result.timed_out;
  if (!result.timed_out && result.exit_code == 1) return out;
  const std::string prefix = id + ":";
  std::string_view text(result.output);
  std::size_t pos = 0;
  // <commit>:<path> NUL <line number> NUL <text> LF. The path comes first and
  // may itself contain a line break.
  while (pos < text.size()) {
    if (!text.substr(pos).starts_with(prefix)) {  // a message of Git about an object
      const auto next = text.find('\n', pos);
      if (next == std::string_view::npos) break;
      pos = next + 1;
      continue;
    }
    const auto path_start = pos + prefix.size();
    const auto path_end = text.find('\0', path_start);
    const auto number_end = path_end == std::string_view::npos ? path_end : text.find('\0', path_end + 1);
    const auto line_end = number_end == std::string_view::npos ? number_end : text.find('\n', number_end + 1);
    if (line_end == std::string_view::npos) break;  // cut by a limit
    const std::string_view path_sv = text.substr(path_start, path_end - path_start);
    const std::string_view num_sv = text.substr(path_end + 1, number_end - path_end - 1);
    const std::string_view snippet_sv = text.substr(number_end + 1, line_end - number_end - 1);
    pos = line_end + 1;
    std::size_t line_num = 0;
    const auto [nend, nec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), line_num);
    if (nec != std::errc{} || nend != num_sv.data() + num_sv.size()) continue;
    if (out.matches.size() >= kMaximumSearchMatches) {
      out.truncated = true;
      break;
    }
    std::string snippet(snippet_sv);
    if (!snippet.empty() && snippet.back() == '\r') snippet.pop_back();
    if (snippet.size() > 400) {
      snippet.resize(400);
      while (!snippet.empty() && !isValidUtf8(snippet)) snippet.pop_back();
      snippet += "…";
    }
    out.matches.push_back(SearchMatch{std::string(path_sv), line_num, std::move(snippet)});
  }
  return out;
}
std::string utcDate(std::int64_t epoch) {
  if (epoch < 0 || epoch > static_cast<std::int64_t>(std::numeric_limits<std::time_t>::max())) return {};
  const auto t = static_cast<std::time_t>(epoch);
  std::tm utc{};
  char buffer[16]{};
  if (!gmtime_r(&t, &utc) || utc.tm_year < -1900 || utc.tm_year > 8099) return {};
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &utc) != 10) return {};
  return std::string(buffer, 10);
}
ActivityData WebRepository::activity(const std::string& id) const {
  auto rows = split(git({"log", "--format=%ct", "--max-count=" + std::to_string(kHistoryLimit + 1),
                         "--end-of-options", id, "--"}, 4 * 1024 * 1024).output, '\n');
  ActivityData data; data.truncated = rows.size() > kHistoryLimit;
  if (data.truncated) rows.resize(kHistoryLimit);
  for (const auto& epoch : rows) {
    const auto day = utcDate(number(epoch));
    if (!day.empty()) ++data.counts[day];
  }
  return data;
}
CommitPage WebRepository::day(const std::string& id, const std::string& date) const {
  auto rows = parseCommits(git({"log", "--date-order", "--no-notes", "--since-as-filter=" + date + "T00:00:00Z",
      "--until=" + date + "T23:59:59Z", "-n", std::to_string(kMaximumDayCommits + 1), kListFormat, "--end-of-options", id, "--"}, 4 * 1024 * 1024).output);
  const bool more = rows.size() > kMaximumDayCommits;
  if (more) rows.resize(kMaximumDayCommits);
  CommitPage page;
  page.commits = std::move(rows);
  page.has_more = more;
  return page;
}
std::string WebRepository::asOf(const std::string& id, const std::string& date) const {
  // Walk the first-parent timeline: a side branch committed earlier but
  // merged later must not become the project's historic tree.
  return trim(git({"rev-list", "--first-parent", "-1", "--before=" + date + "T23:59:59Z", id, "--"}, 4096).output);
}
ProcessResult WebRepository::diff(const WebCommit& c, bool stat) const {
  std::vector<std::string> args{"diff-tree", "--root", "--no-commit-id", "-r", "--no-ext-diff", "--no-textconv", "--no-color"};
  if (stat) { args.push_back("--stat"); args.push_back("--stat-width=100"); }
  else args.push_back("-p");
  if (!c.parents.empty()) args.push_back(c.parents.front());
  args.push_back(c.id); args.push_back("--");
  return git(std::move(args), stat ? 128 * 1024 : kMaximumDiffBytes, false, true);
}
ProcessResult WebRepository::diff(const std::string& id, bool stat) const {
  return diff(commit(id), stat);
}
std::string rawContentType(const std::string& path) {
  const auto dot = path.rfind('.'); auto extension = dot == std::string::npos ? "" : lower(path.substr(dot));
  if (extension == ".png") return "image/png";
  if (extension == ".jpg" || extension == ".jpeg") return "image/jpeg";
  if (extension == ".gif") return "image/gif";
  if (extension == ".webp") return "image/webp";
  if (extension == ".svg") return "image/svg+xml";
  for (auto e : {".txt", ".md", ".markdown", ".cpp", ".hpp", ".c", ".h", ".py", ".js", ".ts", ".css", ".html", ".xml", ".json", ".yml", ".yaml", ".sh", ".ini", ".toml", ".rs", ".go"})
    if (extension == e) return "text/plain; charset=utf-8";
  return "application/octet-stream";
}
bool isImageType(const std::string& type) { return type.rfind("image/", 0) == 0; }
bool isTextBlob(const std::string& content) {
  return content.find('\0') == std::string::npos && isValidUtf8(content);
}
}  // namespace ckgit
