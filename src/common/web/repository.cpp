// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/web_repository.hpp"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <ctime>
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
    if (commit.parents.size() > kMaximumCommitParents) throw WebError(503, "Commit exceeds the 128-parent viewing limit.");
    for (const auto& parent : commit.parents) if (!isObjectId(parent)) throw WebError(503, "Invalid parent.");
    commit.author = fields[2]; commit.epoch = number(fields[3]); commit.subject = fields[4];
    commit.committer = fields[5]; commit.author_epoch = number(fields[6]); commit.message = fields[7];
    result.push_back(std::move(commit));
  }
  return result;
}
const std::string kFormat = "--format=%H%x00%P%x00%an%x00%ct%x00%s%x00%cn%x00%at%x00%B%x00";
std::string lower(std::string s) {
  for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return s;
}
}  // namespace

WebRepository::WebRepository(std::filesystem::path repository, std::chrono::steady_clock::time_point deadline)
    : repository_(std::move(repository)), deadline_(deadline) {
  std::error_code error;
  auto status = std::filesystem::symlink_status(repository_, error);
  if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status))
    throw WebError(404, "Repository is no longer available.");
}
ProcessResult WebRepository::git(std::vector<std::string> arguments, std::size_t limit,
                                 bool allow_failure, bool allow_truncation) const {
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now());
  if (remaining.count() <= 0) throw WebError(503, "Repository request exceeded its time limit.");
  std::vector<std::string> command{"git", "--no-optional-locks", "--git-dir", repository_.string(),
      "-c", "core.quotePath=false", "-c", "log.showSignature=false"};
  command.insert(command.end(), arguments.begin(), arguments.end());
  auto result = runProcess(command, std::min(remaining, std::chrono::milliseconds(10000)), limit);
  if (result.timed_out || (result.output_truncated && !allow_truncation))
    throw WebError(503, "Repository data exceeded the time or output limit.");
  if (result.exit_code != 0 && !allow_failure) throw WebError(503, "Repository data could not be read.");
  return result;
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
std::vector<TreeEntry> WebRepository::tree(const std::string& id, const std::string& path) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  auto result = git({"ls-tree", "-z", "--long", id + ":" + path}, 4 * 1024 * 1024, true);
  if (result.exit_code != 0) throw WebError(404, "Directory was not found.");
  std::vector<TreeEntry> entries;
  for (const auto& line : split(result.output, '\0')) {
    auto tab = line.find('\t');
    if (tab == std::string::npos) throw WebError(503, "Invalid tree data.");
    TreeEntry entry;
    std::string size;
    std::istringstream fields(line.substr(0, tab));
    fields >> entry.mode >> entry.type >> entry.id >> size;
    if (!isObjectId(entry.id) || size.empty()) throw WebError(503, "Invalid tree entry.");
    entry.name = line.substr(tab + 1);
    entry.size = size == "-" ? 0 : static_cast<std::uint64_t>(number(size));
    entries.push_back(std::move(entry));
    if (entries.size() > kMaximumTreeEntries) throw WebError(503, "Directory exceeds the 5000-entry limit.");
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    if ((a.type == "tree") != (b.type == "tree")) return a.type == "tree";
    return a.name < b.name;
  });
  return entries;
}
std::vector<TreeEntry> WebRepository::fileTree(const std::string& id) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  const auto result = git({"ls-tree", "-r", "-t", "-z", id}, 4 * 1024 * 1024, false, true);
  if (result.output_truncated) throw TreeLimitError("File tree exceeds the sidebar output limit.");
  std::vector<TreeEntry> entries;
  for (const auto& line : split(result.output, '\0')) {
    const auto tab = line.find('\t');
    if (tab == std::string::npos) throw WebError(503, "Invalid tree data.");
    TreeEntry entry;
    std::istringstream fields(line.substr(0, tab));
    fields >> entry.mode >> entry.type >> entry.id;
    if (!isObjectId(entry.id) || entry.mode.empty() ||
        (entry.type != "tree" && entry.type != "blob" && entry.type != "commit"))
      throw WebError(503, "Invalid tree entry.");
    entry.name = line.substr(tab + 1);
    if (static_cast<std::size_t>(std::count(entry.name.begin(), entry.name.end(), '/')) + 1 > kMaximumTreeDepth)
      throw TreeLimitError("File tree exceeds the 32-level sidebar limit.");
    entries.push_back(std::move(entry));
    if (entries.size() > kMaximumTreeEntries) throw TreeLimitError("File tree exceeds the 5000-entry sidebar limit.");
  }
  return entries;
}
TreeEntry WebRepository::entry(const std::string& id, const std::string& path) const {
  const auto slash = path.rfind('/');
  auto entries = tree(id, slash == std::string::npos ? "" : path.substr(0, slash));
  const auto name = slash == std::string::npos ? path : path.substr(slash + 1);
  auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.name == name; });
  if (found == entries.end()) throw WebError(404, "File was not found.");
  return *found;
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
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  const bool has_path = !path.empty();
  const bool follow = has_path && is_file;
  std::size_t skip = 0;
  std::size_t page_limit = kCommitPageSize;
  bool known_has_more = false;
  if (!cursor.empty()) {
    // Stream the pinned tip's bounded date-order traversal and stop as soon as
    // the cursor is located rather than walking all 200k commits on every click.
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline_ - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) throw WebError(503, "Repository request exceeded its time limit.");
    std::vector<std::string> command{"git", "--no-optional-locks", "--git-dir", repository_.string(),
        "-c", "core.quotePath=false", "-c", "log.showSignature=false"};
    if (has_path) {
      command.push_back("log");
      command.push_back("--date-order");
      command.push_back("--no-notes");
      if (follow) command.push_back("--follow");
      command.push_back("--format=%H");
      command.push_back("--max-count=" + std::to_string(kHistoryLimit + 1));
      command.push_back("--end-of-options");
      command.push_back(id);
      command.push_back("--");
      command.push_back(path);
    } else {
      command.push_back("rev-list");
      command.push_back("--date-order");
      command.push_back("--max-count=" + std::to_string(kHistoryLimit + 1));
      command.push_back(id);
      command.push_back("--");
    }
    std::size_t count = 0;
    std::optional<std::size_t> found_index;
    std::string line_buf;
    ProcessOptions opts;
    opts.timeout = std::min(remaining, std::chrono::milliseconds(10000));
    opts.output_limit = 0;
    opts.on_output = [&](std::string_view chunk) {
      if (found_index.has_value()) return;
      line_buf.append(chunk.data(), chunk.size());
      std::size_t pos = 0;
      while (pos < line_buf.size()) {
        const auto nl = line_buf.find('\n', pos);
        if (nl == std::string::npos) break;
        const std::string_view oid(line_buf.data() + pos, nl - pos);
        if (oid == cursor) {
          found_index = count;
          break;
        }
        ++count;
        pos = nl + 1;
      }
      if (pos > 0) line_buf.erase(0, pos);
    };
    opts.should_continue = [&]() { return !found_index.has_value(); };
    const auto result = runProcess(command, opts);
    if (!found_index.has_value() && !line_buf.empty() && line_buf == cursor) found_index = count;
    if (!found_index.has_value()) {
      if (result.timed_out) throw WebError(503, "Repository data exceeded the time or output limit.");
      if (result.exit_code != 0) throw WebError(503, "Repository data could not be read.");
      throw WebError(404, "Paging cursor is not in this history.");
    }
    if (*found_index >= kHistoryLimit)
      throw WebError(503, "History exceeds the 200000-commit paging limit.");
    if (after) {
      if (*found_index == 0) {
        return {{}, true, false};
      }
      skip = *found_index > kCommitPageSize ? (*found_index - kCommitPageSize) : 0;
      page_limit = *found_index - skip;
      known_has_more = true;
    } else {
      skip = *found_index + 1;
    }
  }
  if (skip >= kHistoryLimit) throw WebError(503, "History exceeds the 200000-commit paging limit.");
  const std::size_t remaining_budget = kHistoryLimit - skip;
  page_limit = std::min(page_limit, remaining_budget);
  const std::size_t fetch_limit = known_has_more ? page_limit : std::min(page_limit + 1, remaining_budget);
  std::vector<std::string> log_args{"log", "--date-order", "--no-notes"};
  if (follow) log_args.push_back("--follow");
  log_args.push_back("-n");
  log_args.push_back(std::to_string(fetch_limit));
  if (skip > 0) log_args.push_back("--skip=" + std::to_string(skip));
  log_args.push_back(kFormat);
  log_args.push_back("--end-of-options");
  log_args.push_back(id);
  log_args.push_back("--");
  if (has_path) log_args.push_back(path);
  auto rows = parseCommits(git(std::move(log_args), 1024 * 1024).output);
  const bool more = known_has_more || rows.size() > page_limit;
  if (rows.size() > page_limit) rows.resize(page_limit);
  return {std::move(rows), more, skip > 0};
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
                                kFormat, "--end-of-options", range, "--"}, 2 * 1024 * 1024).output);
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
SearchResult WebRepository::search(const std::string& id, const std::string& query) const {
  if (!isObjectId(id)) throw WebError(404, "Invalid commit.");
  if (query.empty() || query.size() > kMaximumSearchQueryBytes) {
    throw WebError(400, "Search query must be between 1 and 256 bytes.");
  }
  for (const unsigned char c : query) {
    if (c < 0x20 || c == 0x7f) throw WebError(400, "Search query contains invalid control characters.");
  }
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline_ - std::chrono::steady_clock::now());
  if (remaining.count() <= 0) throw WebError(503, "Repository request exceeded its time limit.");
  std::vector<std::string> command{"git", "--no-optional-locks", "--git-dir", repository_.string(),
      "-c", "core.quotePath=false", "grep", "-I", "-n", "-z", "--fixed-strings",
      "--max-count=20", "-e", query, id, "--"};
  const auto result = runProcess(command, std::min(remaining, std::chrono::milliseconds(2000)), 512 * 1024);
  if (result.timed_out) throw WebError(503, "Repository search exceeded the 2-second time limit.");
  if (result.exit_code != 0 && result.exit_code != 1) {
    throw WebError(503, "Repository search could not be completed.");
  }
  SearchResult out;
  out.truncated = result.output_truncated;
  if (result.exit_code == 1) return out;
  const std::string prefix = id + ":";
  std::string_view text(result.output);
  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto nl = text.find('\n', pos);
    const std::string_view line = text.substr(pos, nl == std::string_view::npos ? text.size() - pos : nl - pos);
    if (nl == std::string_view::npos) {
      if (result.output_truncated) break;
      pos = text.size();
    } else {
      pos = nl + 1;
    }
    if (!line.starts_with(prefix)) continue;
    const std::string_view rest = line.substr(prefix.size());
    const auto nul1 = rest.find('\0');
    if (nul1 == std::string_view::npos) continue;
    const auto nul2 = rest.find('\0', nul1 + 1);
    if (nul2 == std::string_view::npos) continue;
    const std::string_view path_sv = rest.substr(0, nul1);
    const std::string_view num_sv = rest.substr(nul1 + 1, nul2 - nul1 - 1);
    const std::string_view snippet_sv = rest.substr(nul2 + 1);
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
      "--until=" + date + "T23:59:59Z", "-n", "201", kFormat, "--end-of-options", id, "--"}, 4 * 1024 * 1024).output);
  const bool more = rows.size() > kMaximumDayCommits;
  if (more) rows.resize(kMaximumDayCommits);
  return {std::move(rows), more};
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
std::string chooseReadme(const std::vector<TreeEntry>& entries) {
  for (auto name : {"readme.md", "readme.markdown", "readme", "readme.txt"})
    for (const auto& entry : entries)
      if (entry.type == "blob" && entry.mode != "120000" && lower(entry.name) == name) return entry.name;
  return {};
}
}  // namespace ckgit
