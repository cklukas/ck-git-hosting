// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/dashboard.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include "ckgit/cli_help.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/highlight.hpp"
#include "ckgit/http_request.hpp"
#include "ckgit/markdown.hpp"
#include "ckgit/web_renderer.hpp"
#include "tree.hpp"
namespace ckgit {
namespace {
void bounded(const std::string& out) {
  if (out.size() > kMaximumPageBytes) throw WebError(413, "Page exceeds the 8 MiB rendered output limit.");
}
std::string parentPath(const std::string& path) {
  const auto pos = path.rfind('/'); return pos == std::string::npos ? "" : path.substr(0, pos);
}
std::string joinPath(const std::string& dir, const std::string& name) { return dir.empty() ? name : dir + "/" + name; }
std::string link(const std::string& url, const std::string& text) {
  return "<a href=\"" + htmlEscape(url) + "\">" + htmlEscape(text) + "</a>";
}
std::string breadcrumbs(const ProjectSummary& p, const std::string& id, const std::string& path) {
  auto out = link(sourceUrl(p.name, "tree", id), p.name);
  for (std::size_t start = 0; start < path.size();) {
    auto end = path.find('/', start); if (end == std::string::npos) end = path.size();
    out += " / " + (end == path.size() ? htmlEscape(path.substr(start)) :
        link(sourceUrl(p.name, "tree", id, path.substr(0, end)), path.substr(start, end - start)));
    start = end + 1;
  }
  return "<p>" + out + "</p>";
}
// Highlighted text keeps one raw newline per source line and no span crosses
// one, so its lines wrap exactly like the plain escaped lines do. Markup can
// make very short lines many times larger: what exceeds `budget` is left out,
// with a note, rather than failing the whole page.
std::string sourceLines(const std::string& content, Language language, std::size_t budget) {
  std::string out = "<input class=\"source-wrap\" id=\"wrap-lines\" type=\"checkbox\"><label for=\"wrap-lines\">Wrap lines</label><pre class=\"source\"><code>";
  const bool highlighted = language != Language::None;
  const std::string html = highlighted ? highlightHtml(content, language) : std::string();
  const std::string_view text = highlighted ? std::string_view(html) : std::string_view(content);
  std::size_t line = 1;
  for (std::size_t start = 0; start < text.size();) {
    auto end = text.find('\n', start); if (end == std::string::npos) end = text.size();
    auto n = std::to_string(line++);
    const auto segment = text.substr(start, end - start);
    out += "<span class=\"line\" id=\"L" + n + "\"><a href=\"#L" + n + "\" aria-label=\"Line " + n + "\">" + n +
        "</a><span class=\"line-text\">" + (highlighted ? std::string(segment) : escapePre(segment)) + "</span></span>";
    start = end + 1;
    if (out.size() > budget && start < text.size())
      return out + "</code></pre><p class=\"notice\">Only the first " + n + " lines are shown. Download the raw file for the rest.</p>";
  }
  return out + "</code></pre>";
}
std::string filePreview(WebRepository& repo, const ProjectSummary& p, const std::string& id,
                         const std::string& ref, const std::string& path, const TreeEntry& e, bool source, std::size_t budget) {
  auto out = "<h1>" + htmlEscape(e.name) + "</h1><p class=\"muted\">" + formatBytes(e.size);
  if (e.type == "commit") return out + " · submodule</p><code>" + htmlEscape(e.id) + "</code>";
  if (e.type != "blob") throw WebError(404, "This path is a directory; open it in Files.");
  const auto raw = sourceUrl(p.name, "raw", id, path);
  const auto history_url = sourceUrl(p.name, "history", ref, path);
  const auto blame_url = sourceUrl(p.name, "blame", ref, path);
  const auto content_type = rawContentType(path);
  out += " · " + htmlEscape(e.mode == "120000" ? "symlink (target is never followed)" : content_type) + "</p>";
  const bool can_text_preview = e.mode != "120000" && !isImageType(content_type) && e.size <= kMaximumPreviewBytes;
  std::string content;
  bool text_blob = false;
  if (can_text_preview) {
    content = repo.blob(e, kMaximumPreviewBytes);
    text_blob = isTextBlob(content);
  }
  std::string actions;
  if (e.size <= kMaximumRawBytes) actions += link(raw, "Download raw file");
  if (text_blob) {
    if (!actions.empty()) actions += " · ";
    actions += link(blame_url, "Blame");
  }
  if (!actions.empty()) actions += " · ";
  actions += link(history_url, "History");
  actions += " · " + link(sourceUrl(p.name, "commits", ref), "Commit history");
  out += "<p class=\"file-actions\">" + actions + "</p>";
  if (e.size > kMaximumRawBytes)
    out += "<p class=\"notice\">File exceeds the 16 MiB download limit. Use Git to retrieve it.</p>";
  if (e.mode != "120000" && isImageType(content_type)) {
    if (e.size <= kMaximumInlineImageBytes)
      out += "<img src=\"" + htmlEscape(raw) + "\" alt=\"" + htmlEscape(e.name) + "\">";
    else out += "<p class=\"notice\">Image exceeds the 4 MiB inline preview limit.</p>";
  } else if (e.size <= kMaximumPreviewBytes) {
    if (!can_text_preview) {
      content = repo.blob(e, kMaximumPreviewBytes);
      text_blob = isTextBlob(content);
    }
    if (text_blob) {
      auto lower = path;
      for (auto& c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      const bool markdown = e.mode != "120000" && (lower.ends_with(".md") || lower.ends_with(".markdown"));
      if (markdown) {
        out += "<nav class=\"view-mode\" aria-label=\"File view\"><a href=\"" +
            htmlEscape(sourceUrl(p.name, "blob", ref, path)) + "\"" + (source ? "" : " aria-current=\"page\"") + ">Rendered</a><a href=\"" +
            htmlEscape(sourceUrl(p.name, "source", ref, path)) + "\"" + (source ? " aria-current=\"page\"" : "") + ">Source</a><a href=\"" +
            htmlEscape(blame_url) + "\">Blame</a><a href=\"" + htmlEscape(history_url) + "\">History</a></nav>";
      }
      if (markdown && !source)
        out += "<section class=\"readme\">" + renderMarkdown(markdownBody(content), LinkContext{p.name, id, parentPath(path), ref}) + "</section>";
      else out += sourceLines(content, e.mode == "120000" ? Language::None : detectLanguage(path, content), budget);
    }
    else out += "<p class=\"muted\">Binary file; preview unavailable.</p>";
  } else out += "<p class=\"notice\">File exceeds the 512 KiB text preview limit.</p>";
  return out;
}
std::pair<std::size_t, std::size_t> parseHunkStart(std::string_view line) {
  std::size_t old_start = 1, new_start = 1;
  const auto minus = line.find('-');
  const auto plus = line.find('+', minus == std::string_view::npos ? 0 : minus);
  auto parseNum = [](std::string_view s) -> std::size_t {
    std::size_t v = 0;
    for (char c : s) {
      if (c < '0' || c > '9') break;
      v = v * 10 + static_cast<std::size_t>(c - '0');
    }
    return v;
  };
  if (minus != std::string_view::npos) old_start = parseNum(line.substr(minus + 1));
  if (plus != std::string_view::npos) new_start = parseNum(line.substr(plus + 1));
  return {old_start, new_start};
}
bool etagMatches(std::string_view header, std::string_view etag) {
  return httpEtagMatches(header, etag);
}
constexpr std::size_t kMaximumRenderedDiffBytes = 6 * 1024 * 1024;
struct RenderedDiff {
  std::string html;
  std::size_t files = 0;  // sections #diff-file-0 to #diff-file-<files - 1>
};
RenderedDiff renderDiff(const ProcessResult& diff) {
  bool cut = false;
  std::string out;
  out += "<input class=\"diff-split\" id=\"diff-split\" type=\"checkbox\"><label class=\"diff-split-label\" for=\"diff-split\">Side-by-side diff</label>"
         "<div class=\"diff-wrap\"><table class=\"diff\"><tbody>";
  auto text = std::string_view(diff.output);
  if (diff.output_truncated) { auto newline = text.rfind('\n'); text = text.substr(0, newline == std::string_view::npos ? 0 : newline + 1); }
  // Split lines per file/hunk so contiguous old/new lines can be highlighted
  // together (preserving multi-line comments and strings across diff lines).
  struct DiffLine {
    std::string_view raw;
    char prefix = '\0';  // '+', '-', ' ', or '\0' for header/meta
    std::size_t old_num = 0;
    std::size_t new_num = 0;
  };
  const auto splitHtmlLines = [](const std::string& html) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= html.size()) {
      const auto nl = html.find('\n', start);
      if (nl == std::string::npos) {
        lines.emplace_back(html.substr(start));
        break;
      }
      lines.emplace_back(html.substr(start, nl - start));
      start = nl + 1;
    }
    return lines;
  };
  std::size_t file_index = 0, old_line = 0, new_line = 0;
  bool in_hunk = false;
  enum class GroupState { Normal, DeltaRemove, DeltaAdd };
  GroupState group = GroupState::Normal;
  auto setGroup = [&](GroupState next) {
    if (group == next) return;
    if (next == GroupState::Normal) {
      out += "</tbody><tbody>";
    } else if (group == GroupState::Normal || (group == GroupState::DeltaAdd && next == GroupState::DeltaRemove)) {
      out += "</tbody><tbody class=\"diff-delta\">";
    }
    group = next;
  };
  Language lang = Language::None;
  std::vector<DiffLine> hunk_lines;
  const auto flushHunk = [&]() {
    if (hunk_lines.empty()) return;
    std::vector<std::string> old_hl, new_hl;
    if (lang != Language::None) {
      std::string old_src, new_src;
      for (const auto& dl : hunk_lines) {
        if (dl.prefix == ' ' || dl.prefix == '-') { old_src.append(dl.raw.substr(1)); old_src.push_back('\n'); }
        if (dl.prefix == ' ' || dl.prefix == '+') { new_src.append(dl.raw.substr(1)); new_src.push_back('\n'); }
      }
      if (!old_src.empty()) { old_src.pop_back(); old_hl = splitHtmlLines(highlightHtml(old_src, lang)); }
      if (!new_src.empty()) { new_src.pop_back(); new_hl = splitHtmlLines(highlightHtml(new_src, lang)); }
    }
    std::size_t oi = 0, ni = 0;
    for (const auto& dl : hunk_lines) {
      std::string old_col, new_col, code_cell;
      const char* kind = "context";
      if (dl.prefix == '+') {
        setGroup(GroupState::DeltaAdd);
        kind = "add";
        new_col = std::to_string(dl.new_num);
        code_cell = "<span class=\"diff-sign\">+</span>" + (lang != Language::None && ni < new_hl.size() ? new_hl[ni] : escapePre(dl.raw.substr(1)));
        ++ni;
      } else if (dl.prefix == '-') {
        setGroup(GroupState::DeltaRemove);
        kind = "remove";
        old_col = std::to_string(dl.old_num);
        code_cell = "<span class=\"diff-sign\">-</span>" + (lang != Language::None && oi < old_hl.size() ? old_hl[oi] : escapePre(dl.raw.substr(1)));
        ++oi;
      } else if (dl.prefix == ' ') {
        setGroup(GroupState::Normal);
        old_col = std::to_string(dl.old_num);
        new_col = std::to_string(dl.new_num);
        code_cell = "<span class=\"diff-sign\"> </span>" + (lang != Language::None && ni < new_hl.size() ? new_hl[ni] : escapePre(dl.raw.substr(1)));
        ++oi;
        ++ni;
      } else {
        setGroup(GroupState::Normal);
        kind = dl.raw.starts_with("+") ? "add" : dl.raw.starts_with("-") ? "remove" : "context";
        code_cell = escapePre(dl.raw);
      }
      out += "<tr class=\"" + std::string(kind) + "\"><td class=\"diff-num\">" + old_col + "</td><td class=\"diff-num\">" + new_col +
             "</td><td class=\"diff-code\">" + code_cell + "</td></tr>";
      if (out.size() > kMaximumRenderedDiffBytes) { cut = true; break; }
    }
    hunk_lines.clear();
  };
  while (!text.empty() && !cut) {
    auto end = text.find('\n'); if (end == std::string_view::npos) end = text.size();
    const auto line = text.substr(0, end);
    if (line.starts_with("diff --git ")) {
      flushHunk();
      setGroup(GroupState::Normal);
      in_hunk = false;
      old_line = 0;
      new_line = 0;
      const auto b_pos = line.rfind(" b/");
      lang = b_pos != std::string_view::npos ? detectLanguage(std::string(line.substr(b_pos + 3)), "") : Language::None;
      out += "<tr class=\"diff-file-header\" id=\"diff-file-" + std::to_string(file_index++) +
             "\"><td class=\"diff-num\" colspan=\"2\"></td><td class=\"diff-code\">" + escapePre(line) + "</td></tr>";
    } else if (line.starts_with("@@")) {
      flushHunk();
      setGroup(GroupState::Normal);
      const auto [o, n] = parseHunkStart(line);
      old_line = o;
      new_line = n;
      in_hunk = true;
      out += "<tr class=\"hunk\"><td class=\"diff-num\">…</td><td class=\"diff-num\">…</td><td class=\"diff-code\">" + escapePre(line) + "</td></tr>";
    } else if (in_hunk && line.starts_with("+")) {
      hunk_lines.push_back({line, '+', 0, new_line++});
    } else if (in_hunk && line.starts_with("-")) {
      hunk_lines.push_back({line, '-', old_line++, 0});
    } else if (in_hunk && line.starts_with(" ")) {
      hunk_lines.push_back({line, ' ', old_line++, new_line++});
    } else {
      flushHunk();
      setGroup(GroupState::Normal);
      const char* kind = line.starts_with("+") ? "add" : line.starts_with("-") ? "remove" : "context";
      out += "<tr class=\"" + std::string(kind) + "\"><td class=\"diff-num\"></td><td class=\"diff-num\"></td><td class=\"diff-code\">" +
             escapePre(line) + "</td></tr>";
    }
    text.remove_prefix(std::min(end + 1, text.size()));
    cut = cut || out.size() > kMaximumRenderedDiffBytes;
  }
  flushHunk();
  std::string notice;
  if (cut) notice = "<p class=\"notice\">Diff truncated: its lines are too many for one page.</p>";
  else if (diff.output_truncated) notice = "<p class=\"notice\">Diff truncated at 512 KiB.</p>";
  return {notice + out + "</tbody></table></div>", file_index};
}
// Stat and patch output list files in the same tree order, so each stat line
// links to its diff section by position rather than re-parsing a renamed path.
// Files past the end of a truncated diff have no section and get no link.
std::string renderChangedFiles(const ProcessResult& stat, std::size_t diff_files) {
  std::string out;
  if (stat.output_truncated) out += "<p class=\"notice\">Changed-file list truncated at 128 KiB.</p>";
  out += "<pre>";
  std::size_t file_index = 0;
  std::string_view text(stat.output);
  while (!text.empty()) {
    auto end = text.find('\n'); if (end == std::string_view::npos) end = text.size();
    const auto line = text.substr(0, end);
    const auto separator = line.rfind(" | ");
    if (separator != std::string_view::npos && file_index < diff_files)
      out += link("#diff-file-" + std::to_string(file_index++), std::string(line.substr(0, separator))) + escapePre(line.substr(separator));
    else out += escapePre(line);
    out += "\n";
    bounded(out);
    text.remove_prefix(std::min(end + 1, text.size()));
  }
  return out + "</pre>";
}
std::string dateForRoute(const Route& route) {
  char buffer[16]{}; std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d", route.year, route.month, route.day); return buffer;
}
std::string sectionForRoute(const Route& route) {
  switch (route.kind) {
    case RouteKind::kOverview: return "overview";
    case RouteKind::kTree: return "tree";
    case RouteKind::kBlob: return "blob";
    case RouteKind::kSource: return "source";
    case RouteKind::kHistory: return "history";
    case RouteKind::kBlame: return "blame";
    case RouteKind::kCompare: return "compare";
    case RouteKind::kSearch: return "search";
    case RouteKind::kCommits: return "commits";
    case RouteKind::kGraph: return "graph";
    case RouteKind::kCalendar: return "calendar";
    case RouteKind::kDay: return "day";
    case RouteKind::kCiRuns: return "ci";
    case RouteKind::kReleases: return "releases";
    default: return "commit";
  }
}
std::string highlightLiteralMatches(std::string_view text, std::string_view query, bool exact_case) {
  if (query.empty()) return escapePre(text);
  // ASCII letters only, as Git compares them here; lengths stay the same.
  const auto fold = [&](std::string_view value) {
    std::string folded(value);
    if (!exact_case) for (char& c : folded) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return folded;
  };
  const std::string haystack = fold(text), needle = fold(query);
  std::string out;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto found = haystack.find(needle, pos);
    if (found == std::string::npos) {
      out += escapePre(text.substr(pos));
      break;
    }
    out += escapePre(text.substr(pos, found - pos));
    out += "<mark>" + escapePre(text.substr(found, query.size())) + "</mark>";
    pos = found + query.size();
  }
  return out;
}
std::string renderBlameTable(const ProjectSummary& project, const std::string& path, const BlamePage& blame) {
  if (blame.lines.empty()) {
    return "<p class=\"muted\">Empty file.</p>";
  }
  std::string joined;
  for (std::size_t i = 0; i < blame.lines.size(); ++i) {
    if (i > 0) joined.push_back('\n');
    joined += blame.lines[i].content;
  }
  const Language lang = detectLanguage(path, joined);
  std::vector<std::string> highlighted;
  if (lang != Language::None) {
    const std::string html = highlightHtml(joined, lang);
    std::size_t start = 0;
    while (start <= html.size()) {
      const auto nl = html.find('\n', start);
      if (nl == std::string::npos) {
        highlighted.emplace_back(html.substr(start));
        break;
      }
      highlighted.emplace_back(html.substr(start, nl - start));
      start = nl + 1;
    }
  }
  std::string out;
  if (blame.truncated) {
    out += "<p class=\"notice\">Blame view truncated at " + std::to_string(kMaximumBlameLines) + " lines.</p>";
  }
  out += "<div class=\"blame-wrap\"><table class=\"blame-table\"><tbody>";
  for (std::size_t i = 0; i < blame.lines.size();) {
    std::size_t end = i + 1;
    while (end < blame.lines.size() && blame.lines[end].commit_id == blame.lines[i].commit_id) {
      ++end;
    }
    const std::size_t span = end - i;
    const auto& head = blame.lines[i];
    const auto clamped_epoch = static_cast<std::uint64_t>(std::max<std::int64_t>(0, head.author_epoch));
    const std::string date = utcDate(head.author_epoch);
    const std::string commit_url = sourceUrl(project.name, "commit", head.commit_id);
    for (std::size_t row = i; row < end; ++row) {
      const auto& bl = blame.lines[row];
      const std::string ln = std::to_string(bl.line_number);
      const std::string code_html =
          (lang != Language::None && row < highlighted.size()) ? highlighted[row] : escapePre(bl.content);
      out += "<tr class=\"blame-row";
      if (row == i) out += " blame-group-start";
      out += "\">";
      if (row == i) {
        out += "<td class=\"blame-meta\" rowspan=\"" + std::to_string(span) + "\" title=\"" +
               htmlEscape(head.summary) + "\"><a href=\"" + htmlEscape(commit_url) + "\"><code>" +
               htmlEscape(head.commit_id.substr(0, 8)) + "</code></a> <span class=\"muted\">" +
               htmlEscape(date.empty() ? formatUtcTimestamp(clamped_epoch) : date) +
               "</span><span class=\"blame-author\">" + htmlEscape(head.author) + "</span></td>";
      }
      out += "<td class=\"blame-num\" id=\"L" + ln + "\"><a href=\"#L" + ln + "\" aria-label=\"Line " + ln + "\">" +
             ln + "</a></td><td class=\"blame-code\">" + code_html + "</td></tr>";
      bounded(out);
    }
    i = end;
  }
  return out + "</tbody></table></div>";
}
// The commit in the address stays part of the links even when the page has no
// rows of its own, so neither end of the history is a dead end.
std::string renderPagination(const std::string& base_url, const CommitPage& page, const Route& route) {
  const auto newest = page.commits.empty() ? route.cursor : page.commits.front().id;
  const auto oldest = page.commits.empty() ? route.cursor : page.commits.back().id;
  std::string out;
  if (page.incomplete) {
    out += "<p class=\"notice\">The history is long, and the search for older changes stopped at the time limit. "
           "There may be older commits than the ones listed here.</p>";
  }
  out += "<div class=\"pagination\"><span>" + link(base_url, "Newest");
  if (page.has_newer && !newest.empty()) out += " · " + link(base_url + "/after/" + newest, "← Newer");
  out += "</span><span>";
  if (page.has_more && !oldest.empty()) out += link(base_url + "/before/" + oldest, "Older →");
  else if (!page.incomplete) out += "End of history";
  out += "</span></div>";
  return out;
}
// "Newer" was asked for from the newest commit itself.
bool nothingNewer(const Route& route, const CommitPage& page) {
  return route.cursor_after && !route.cursor.empty() && page.commits.empty();
}
std::string latestLink(const ProjectSummary& project, const std::string& ref) {
  if (!project.valid_head || project.default_branch.empty() || ref == "heads/" + project.default_branch) return {};
  return "<p>" + link(sourceUrl(project.name, "overview", "heads/" + project.default_branch), "Latest default branch") + "</p>";
}
}  // namespace
DashboardResponse renderDashboard(const Route& route, const ProjectSummary& project,
                                   const std::filesystem::path& repository, std::chrono::steady_clock::time_point deadline,
                                   std::string_view if_none_match) {
  DashboardResponse response;
  if (route.kind == RouteKind::kCiRuns) {
    PageContext ci_context{{}, {}, "ci", {}, 0, 0};
    const unsigned refresh = ciAnyActiveRun(project.ci_runs) ? 3u : 0u;
    response.body = pageLayout(project.name + " \xc2\xb7 CI", renderCiRuns(project), &project, &ci_context, refresh);
    return response;
  }
  if (route.kind == RouteKind::kReleases) {
    PageContext releases_context{{}, {}, "releases", {}, 0, 0};
    response.body = pageLayout(project.name + " \xc2\xb7 Releases", renderReleases(project), &project,
                               &releases_context);
    return response;
  }
  const bool empty = !project.indexing && project.index_error.empty() && !project.valid_head &&
      !project.branch_count && !project.tag_count;
  if (route.kind == RouteKind::kOverview && route.ref.empty()) {
    response.body = renderProjectDetail(project); return response;
  }
  if (route.kind != RouteKind::kRaw && (empty || (project.indexing && project.head_id.empty()))) {
    if (project.indexing && project.head_id.empty()) {
      response.status = 503;
    } else if (route.kind == RouteKind::kBlob || route.kind == RouteKind::kSource ||
               route.kind == RouteKind::kBlame || route.kind == RouteKind::kHistory ||
               route.kind == RouteKind::kCompare || route.kind == RouteKind::kSearch ||
               route.kind == RouteKind::kCommit || route.kind == RouteKind::kDay ||
               (route.kind == RouteKind::kTree && !route.path.empty())) {
      response.status = 404;
    }
    response.body = renderProjectDetail(project);
    return response;
  }
  WebRepository repo(repository, deadline);
  if (route.kind == RouteKind::kCommit && !isObjectId(route.ref)) {
    const auto id = repo.commitByPrefix(route.ref);
    const PageContext context{id, id, "commit", {}, 0, 0};
    response.status = 302;
    response.location = sourceUrl(project.name, "commit", id);
    response.body = pageLayout(project.name, "<p>" + link(response.location, "Open commit") + "</p>", &project, &context);
    return response;
  }
  if (route.kind == RouteKind::kCompare) {
    const auto cmp = repo.compare(route.ref, route.cursor);
    const bool immutable_compare = isObjectId(route.ref) && isObjectId(route.cursor);
    if (immutable_compare) {
      std::string key = "compare";
      key.push_back('\0'); key += cmp.base.id;
      key.push_back('\0'); key += cmp.head.id;
      key.push_back('\0'); key += project.head_id;
      key.push_back('\0'); key += project.pages_site_url;
      key.push_back('\0'); key += buildVersion();
      response.etag = "\"compare-" + sha256Hex(key).substr(0, 32) + "\"";
      if (etagMatches(if_none_match, response.etag)) {
        response.status = 304;
        return response;
      }
    }
    PageContext cmp_context{cmp.head.name, cmp.head.id, "compare", {}, 0, 0};
    const std::string swap_url = "/project/" + project.name + "/compare/" +
        encodePathSegment(cmp.head.name) + "..." + encodePathSegment(cmp.base.name);
    const std::string ahead_label = std::to_string(cmp.ahead) + (cmp.ahead == 1 ? " commit ahead" : " commits ahead");
    const std::string behind_label = std::to_string(cmp.behind) + (cmp.behind == 1 ? " commit behind" : " commits behind");
    std::string body = "<h1>Compare " + htmlEscape(refLabel(cmp.base.name)) + " … " + htmlEscape(refLabel(cmp.head.name)) + "</h1>";
    body += "<p class=\"compare-summary\"><span><strong>" + htmlEscape(ahead_label) + "</strong>, " +
            htmlEscape(behind_label) + "</span> · " +
            link(sourceUrl(project.name, "commit", cmp.base.id), cmp.base.id.substr(0, 8)) + " … " +
            link(sourceUrl(project.name, "commit", cmp.head.id), cmp.head.id.substr(0, 8)) + " · " +
            link(swap_url, "Swap base & head") + "</p>";
    if (cmp.commits.empty()) {
      body += "<p class=\"muted\">No commits in " + htmlEscape(refLabel(cmp.head.name)) +
              " that are not already in " + htmlEscape(refLabel(cmp.base.name)) + ".</p>";
    } else {
      body += "<h2>Commits (" + std::to_string(cmp.commits.size()) + (cmp.commits_truncated ? "+" : "") + ")</h2>";
      if (cmp.commits_truncated) {
        body += "<p class=\"notice\">Showing the newest " + std::to_string(kMaximumCompareCommits) + " commits.</p>";
      }
      body += renderCommitRows(project.name, cmp.commits);
    }
    if (cmp.diff.output.empty()) {
      body += "<h2>Diff</h2><p class=\"muted\">No file differences between these revisions.</p>";
    } else {
      const auto diff = renderDiff(cmp.diff);
      body += "<h2>Changed files</h2>" + renderChangedFiles(cmp.stat, diff.files) + "<h2>Diff</h2>" + diff.html;
    }
    response.body = pageLayout(project.name + " · Compare", body, &project, &cmp_context);
    return response;
  }
  if (route.kind == RouteKind::kSearch && route.ref.empty()) {
    const std::string default_ref = project.valid_head
        ? (!project.default_branch.empty() ? "heads/" + project.default_branch : project.head_id)
        : std::string{};
    PageContext search_context{default_ref, project.head_id, "search", {}, 0, 0};
    std::string body = "<h1>Search " + htmlEscape(project.name) + "</h1>";
    if (default_ref.empty()) {
      body += "<p class=\"muted\">No default branch is available to search.</p>";
    } else {
      body += renderSearchForm(project.name, default_ref);
      body += "<p class=\"muted\">Finds this exact text, in upper or lower case, in the text files of the selected revision (up to 100 lines).</p>";
    }
    response.body = pageLayout(project.name + " · Search", body, &project, &search_context);
    return response;
  }
  const bool indexed_calendar = route.kind == RouteKind::kCalendar && !project.indexing && project.index_error.empty() &&
      !project.head_id.empty() &&
      (route.ref == project.head_id ||
       (!project.default_branch.empty() && route.ref == "heads/" + project.default_branch));
  const auto resolved = indexed_calendar ? ResolvedRef{project.head_id, route.ref, false} : repo.resolve(route.ref);
  const auto& id = resolved.id;
  const auto& ref = resolved.name;
  const bool immutable_ref = isObjectId(route.ref);
  PageContext context{ref, id, sectionForRoute(route), route.path, route.year, route.month};
  const auto redirect = [&](const std::string& target, const char* label) {
    DashboardResponse moved;
    moved.status = 302;
    moved.location = target;
    moved.body = pageLayout(project.name, "<p>" + link(target, label) + "</p>", &project, &context);
    return moved;
  };
  if (route.kind == RouteKind::kRaw) {
    const auto e = repo.entry(id, route.path);
    response.raw = true; response.content_type = rawContentType(route.path);
    response.filename = e.name;
    if (immutable_ref) {
      response.etag = "\"raw-" + e.id + "-" + std::to_string(e.size) + "\"";
      if (etagMatches(if_none_match, response.etag)) {
        response.status = 304;
        return response;
      }
    }
    response.body = repo.blob(e, kMaximumRawBytes);
    return response;
  }
  if (route.kind == RouteKind::kOverview) {
    auto selected = project;
    const auto commit = repo.commit(id);
    selected.last_commit = CommitSummary{id, commit.author, commit.subject, static_cast<std::uint64_t>(std::max<std::int64_t>(0, commit.epoch))};
    selected.last_commit_epoch_seconds = selected.last_commit->epoch_seconds;
    selected.readme_path.clear(); selected.readme_content.clear(); selected.readme_truncated = false;
    if (const auto readme = repo.readme(id, "")) {
      selected.readme_path = readme->name;
      selected.readme_truncated = readme->size > kMaximumPreviewBytes;
      if (!selected.readme_truncated) selected.readme_content = repo.blob(*readme, kMaximumPreviewBytes);
    }
    response.body = renderProjectDetail(selected, &context);
    return response;
  }
  std::string body;
  if (resolved.ambiguous) body += "<p class=\"notice\">A branch and a tag share this name. Showing the branch. " +
      link(sourceUrl(project.name, route.kind == RouteKind::kDay ? "calendar" : context.section,
          "tags/" + route.ref, route.path), "View tag") + "</p>";
  body += latestLink(project, ref);
  if (route.kind == RouteKind::kTree || route.kind == RouteKind::kBlob || route.kind == RouteKind::kSource) {
    const bool is_tree = route.kind == RouteKind::kTree;
    TreeEntry entry;
    if (is_tree && !route.path.empty()) {
      const auto target_entry = repo.entry(id, route.path);
      if (target_entry.type != "tree") {
        return redirect(sourceUrl(project.name, "blob", ref, route.path), "Open file");
      }
    }
    if (!is_tree) {
      entry = repo.entry(id, route.path);
      if (entry.type == "tree") return redirect(sourceUrl(project.name, "tree", ref, route.path), "Open directory");
      if (immutable_ref) {
        std::string key;
        key += (route.kind == RouteKind::kSource ? "source" : "blob");
        key.push_back('\0');
        key += id;
        key.push_back('\0');
        key += entry.id;
        key.push_back('\0');
        key += route.path;
        key.push_back('\0');
        key += project.head_id;
        key.push_back('\0');
        key += project.pages_site_url;
        key.push_back('\0');
        key += buildVersion();
        response.etag = std::string("\"") + (route.kind == RouteKind::kSource ? "source-" : "blob-") +
            sha256Hex(key).substr(0, 32) + "\"";
        if (etagMatches(if_none_match, response.etag)) {
          response.status = 304;
          return response;
        }
      }
    }
    const auto directory = is_tree ? route.path : parentPath(route.path);
    body += "<div class=\"toolbar\">" + refPicker(project, ref, context.section, route.path) +
        renderSearchForm(project.name, ref) +
        "<span class=\"muted\">" + link(sourceUrl(project.name, context.section, id, route.path), "Permalink") + " · " +
        link(sourceUrl(project.name, "history", ref, route.path), "History") + " · " +
        link("/project/" + project.name + "/archive/" + encodePathSegment(id) + ".tar.gz", "Download .tar.gz") + " · " +
        link(sourceUrl(project.name, "commit", id), id.substr(0, 8)) + "</span></div>" +
        breadcrumbs(project, ref, route.path) + "<p>" + link("#file-preview", "Jump to file") + "</p><div class=\"browser\">"
        "<input class=\"tree-switch\" type=\"checkbox\" id=\"show-files\"" + std::string(route.page ? " checked" : "") + "><label class=\"tree-toggle\" for=\"show-files\">"
        "<span class=\"show-files\">Show files</span><span class=\"hide-files\">Hide files</span></label>" +
        renderFileTree(repo, project, id, ref, directory, route.path, route.page) + "<section class=\"preview\" id=\"file-preview\">";
    if (is_tree) {
      if (const auto readme = repo.readme(id, route.path)) {
        if (readme->size <= kMaximumPreviewBytes) body += renderReadme(project, id, joinPath(route.path, readme->name), repo.blob(*readme, kMaximumPreviewBytes), ref);
        else body += "<p class=\"notice\">README exceeds the 512 KiB preview limit.</p>";
      } else body += "<h2>" + htmlEscape(route.path.empty() ? project.name : route.path) + "</h2><p class=\"muted\">No README in this directory. Select a file to preview it.</p>";
    } else body += filePreview(repo, project, id, ref, route.path, entry, route.kind == RouteKind::kSource,
        kMaximumPageBytes - std::min(body.size() + 256 * 1024, kMaximumPageBytes));
    body += "</section></div>";
  } else if (route.kind == RouteKind::kBlame) {
    const auto entry = repo.entry(id, route.path);
    if (entry.type == "tree") return redirect(sourceUrl(project.name, "tree", ref, route.path), "Open directory");
    if (immutable_ref) {
      std::string key = "blame";
      key.push_back('\0'); key += id;
      key.push_back('\0'); key += entry.id;
      key.push_back('\0'); key += route.path;
      key.push_back('\0'); key += project.head_id;
      key.push_back('\0'); key += project.pages_site_url;
      key.push_back('\0'); key += buildVersion();
      response.etag = "\"blame-" + sha256Hex(key).substr(0, 32) + "\"";
      if (etagMatches(if_none_match, response.etag)) {
        response.status = 304;
        return response;
      }
    }
    const auto blame = repo.blame(id, route.path, entry);
    body += "<div class=\"toolbar\">" + refPicker(project, ref, "blame", route.path) +
        "<span class=\"muted\">" + link(sourceUrl(project.name, "blame", id, route.path), "Permalink") + " · " +
        link(sourceUrl(project.name, "commit", id), id.substr(0, 8)) + "</span></div>" +
        breadcrumbs(project, ref, route.path) +
        "<h1>Blame · " + htmlEscape(entry.name) + "</h1><p class=\"file-actions\">" +
        link(sourceUrl(project.name, "blob", ref, route.path), "Blob") + " · " +
        link(sourceUrl(project.name, "source", ref, route.path), "Source") + " · " +
        link(sourceUrl(project.name, "history", ref, route.path), "History") + " · " +
        link(sourceUrl(project.name, "raw", id, route.path), "Raw") + "</p>" +
        renderBlameTable(project, route.path, blame);
  } else if (route.kind == RouteKind::kHistory) {
    bool is_file = false;
    if (!route.path.empty()) {
      const auto entry = repo.entry(id, route.path);
      is_file = entry.type == "blob";
    }
    const auto page = repo.pathCommits(id, route.path, is_file, route.cursor, route.cursor_after);
    const std::string base_url = sourceUrl(project.name, "history", ref, route.path);
    if (nothingNewer(route, page)) return redirect(base_url, "Newest commits");
    const std::string back_url = route.path.empty()
        ? sourceUrl(project.name, "tree", ref)
        : sourceUrl(project.name, is_file ? "blob" : "tree", ref, route.path);
    body += "<div class=\"toolbar\">" + refPicker(project, ref, "history", route.path) +
        "<span class=\"muted\">" + link(back_url, is_file ? "View file" : "View directory") + " · " +
        link(sourceUrl(project.name, "commits", ref), "Full repository history") + "</span></div>" +
        breadcrumbs(project, ref, route.path) +
        "<h1>History · " + htmlEscape(route.path.empty() ? project.name : route.path) + "</h1>" +
        renderCommitRows(project.name, page.commits) +
        renderPagination(base_url, page, route);
  } else if (route.kind == RouteKind::kSearch) {
    const auto results = repo.search(id, route.query, route.exact_case);
    body += "<h1>Search results</h1><div class=\"toolbar\">" + refPicker(project, ref, "tree") +
        renderSearchForm(project.name, ref, route.query, route.exact_case) + "</div>";
    const bool more = results.truncated || results.incomplete;
    body += "<p class=\"muted\">" + std::to_string(results.matches.size()) + (more ? "+" : "") +
            (results.matches.size() == 1 && !more ? " line contains" : " lines contain") + " <code>" + htmlEscape(route.query) + "</code> in " +
            htmlEscape(refLabel(ref)) + (route.exact_case ? ", matching case" : "") + ".</p>";
    if (results.incomplete) {
      body += "<p class=\"notice\">The search stopped after " + std::to_string(kSearchTimeLimit.count() / 1000) +
          " seconds, so not every file was searched. There may be more matches than the ones listed here.</p>";
    } else if (results.truncated) {
      body += "<p class=\"notice\">Showing the first " + std::to_string(kMaximumSearchMatches) + " matches (up to 20 per file).</p>";
    }
    if (results.matches.empty()) {
      body += "<p class=\"muted\">No matching text lines found.</p>";
    } else {
      body += "<ul class=\"search-results\">";
      for (const auto& match : results.matches) {
        // Source view: rendered Markdown has no line numbers to jump to.
        const std::string url = sourceUrl(project.name, "source", ref, match.path);
        const std::string line = std::to_string(match.line_number);
        const bool linked = parseHttpRoute(url).kind != RouteKind::kNotFound;
        body += "<li class=\"search-match\">" + (linked ? link(url, match.path) + ":" + link(url + "#L" + line, line)
                                                       : htmlEscape(match.path) + ":" + line) +
                "<pre><code>" + highlightLiteralMatches(match.text, route.query, route.exact_case) + "</code></pre></li>";
        bounded(body);
      }
      body += "</ul>";
    }
  } else if (route.kind == RouteKind::kCommits || route.kind == RouteKind::kGraph) {
    // Both routes render the same commit table with its graph column; only
    // Commits is offered from navigation, but an existing /graph/... link
    // keeps working with its own consistent pagination and heading.
    const auto page = repo.commits(id, route.cursor, route.cursor_after);
    const std::string base_url = sourceUrl(project.name, context.section, ref);
    if (nothingNewer(route, page)) return redirect(base_url, "Newest commits");
    body += "<h1>" + std::string(route.kind == RouteKind::kGraph ? "Commit graph" : "Commits") + "</h1>" +
        refPicker(project, ref, context.section) + renderCommitRows(project.name, page.commits) +
        renderPagination(base_url, page, route);
  } else if (route.kind == RouteKind::kCommit) {
    if (immutable_ref) {
      std::string key = "commit";
      key.push_back('\0');
      key += id;
      key.push_back('\0');
      key += project.head_id;
      key.push_back('\0');
      key += project.pages_site_url;
      key.push_back('\0');
      key += buildVersion();
      response.etag = "\"commit-" + sha256Hex(key).substr(0, 32) + "\"";
      if (etagMatches(if_none_match, response.etag)) {
        response.status = 304;
        return response;
      }
    }
    const auto c = repo.commit(id);
    body += "<h1>" + htmlEscape(c.subject) + "</h1><p class=\"ref-context\">" + htmlEscape(refLabel(ref)) + "</p><p><code class=\"full-object-id\">" + htmlEscape(id) + "</code> · " +
        link(sourceUrl(project.name, "tree", id), "Browse files") + "</p><dl><dt>Author</dt><dd>" + htmlEscape(c.author) +
        " · " + formatUtcTimestamp(static_cast<std::uint64_t>(std::max<std::int64_t>(0, c.author_epoch))) + "</dd><dt>Committer</dt><dd>" + htmlEscape(c.committer) + " · " +
        formatUtcTimestamp(static_cast<std::uint64_t>(std::max<std::int64_t>(0, c.epoch))) + "</dd><dt>Parents</dt><dd>";
    if (c.parents.empty()) body += "Root commit";
    for (const auto& parent : c.parents) body += link(sourceUrl(project.name, "commit", parent), parent.substr(0, 8)) + " ";
    const auto diff = renderDiff(repo.diff(c, false));
    body += "</dd></dl><pre>" + escapePre(c.message) + "</pre><h2>Changed files</h2>" + renderChangedFiles(repo.diff(c, true), diff.files) + "<h2>Diff</h2>";
    if (c.parents.size() > 1) body += "<p class=\"muted\">Changes compared with the first parent.</p>";
    body += diff.html;
  } else if (route.kind == RouteKind::kCalendar) {
    const ActivityData activity = id == project.head_id && !project.indexing && project.index_error.empty()
        ? ActivityData{project.activity, project.history_truncated} : repo.activity(id);
    int y = route.year, m = route.month;
    if (!y) {
      // Open on this ref's own most recent activity rather than today's real-
      // world month, which is usually empty for a dormant project or branch.
      bool found_latest = false;
      for (auto it = activity.counts.rbegin(); it != activity.counts.rend(); ++it) {
        if (it->first.size() >= 10) {
          y = std::atoi(it->first.substr(0, 4).c_str());
          m = std::atoi(it->first.substr(5, 2).c_str());
          found_latest = true;
          break;
        }
      }
      if (!found_latest) {
        using namespace std::chrono;
        const year_month_day now{floor<days>(system_clock::now())}; y = int(now.year()); m = int(unsigned(now.month()));
      }
    }
    context.year = y; context.month = m;
    body += "<h1>Calendar</h1>" + refPicker(project, ref, "calendar", "", y, m) + renderCalendarGrid(project.name, ref, y, m, activity);
    if (!activity.counts.empty()) {
      body += "<p>Active years: ";
      std::string last;
      for (const auto& [date, count] : activity.counts) {
        static_cast<void>(count);
        if (date.size() < 10) continue;
        auto year = date.substr(0, 4);
        // Land on this year's own first active month rather than an
        // unconditional January, which is often empty for that year.
        if (year != last) { body += link(sourceUrl(project.name, "calendar", ref) + "/" + year + "/" + date.substr(5, 2), year) + " "; last = year; }
      }
      body += "</p>";
    }
  } else if (route.kind == RouteKind::kDay) {
    const auto date = dateForRoute(route); const auto commits = repo.day(id, date); const auto asof = repo.asOf(id, date);
    static const char* month_names[]{"", "January", "February", "March", "April", "May", "June", "July",
                                     "August", "September", "October", "November", "December"};
    const auto human_date = std::to_string(route.day) + " " + month_names[route.month] + " " + std::to_string(route.year);
    const auto count = commits.commits.size();
    const auto count_label = std::to_string(count) + (commits.has_more ? "+" : "") + (count == 1 && !commits.has_more ? " commit" : " commits");
    body += "<h1>" + htmlEscape(count_label + " · " + refLabel(ref) + " · " + human_date + " · UTC") + "</h1>" +
        refPicker(project, ref, "calendar", "", route.year, route.month) + "<p>" + link(sourceUrl(project.name, "calendar", ref) + "/" + date.substr(0, 4) + "/" + date.substr(5, 2), "Back to calendar") + "</p>";
    if (!asof.empty()) body += "<p>" + link(sourceUrl(project.name, "tree", asof), "Browse the tree as of this day") + "</p>";
    else body += "<p class=\"muted\">No tree existed on this branch by the end of this day.</p>";
    if (commits.has_more) body += "<p class=\"notice\">Showing the first 200 commits on this day. " + link(sourceUrl(project.name, "commits", ref), "Browse full history") + "</p>";
    body += renderCommitRows(project.name, commits.commits);
  } else throw WebError(404, "Page was not found.");
  response.body = pageLayout(project.name + " · " + refLabel(ref), body, &project, &context);
  return response;
}
namespace {
const char* errorHeading(int status) {
  switch (status) {
    case 400: return "Bad request";
    case 403: return "Forbidden";
    case 404: return "Page not found";
    case 405: return "Method not allowed";
    case 409: return "Conflict";
    case 413: return "Too large to show here";
    case 415: return "Unsupported media type";
    default: return "Temporarily unavailable";
  }
}
}  // namespace

DashboardResponse renderError(int status, const std::string& message) {
  DashboardResponse response;
  response.status = status;
  response.body = pageLayout(errorHeading(status), "<h1>" + std::string(errorHeading(status)) + "</h1><p class=\"notice\">" +
      htmlEscape(message) + "</p><p>" + link("/", "All projects") + "</p>");
  return response;
}

DashboardResponse renderDashboardError(const Route& route, const ProjectSummary& project, int status, const std::string& message) {
  DashboardResponse response; response.status = status;
  const std::string fallback_ref = project.valid_head
      ? (!project.default_branch.empty() ? "heads/" + project.default_branch : project.head_id)
      : std::string{};
  // What cannot be opened must not be offered again: a branch that is gone or
  // a shortened commit name leads back to the default branch.
  const bool known = isObjectId(route.ref) || project.refs_truncated ||
      std::any_of(project.refs.begin(), project.refs.end(), [&](const ProjectRef& candidate) {
        return candidate.is_commit && (route.ref == candidate.name || route.ref == (candidate.is_tag ? "tags/" : "heads/") + candidate.name);
      });
  const auto ref = known && !route.ref.empty() ? route.ref : fallback_ref;
  PageContext context{ref, isObjectId(ref) ? ref : "", sectionForRoute(route), route.path, route.year, route.month};
  const char* heading = errorHeading(status);
  std::string body = "<h1>" + std::string(heading) + "</h1>";
  body += "<p class=\"notice\">" + htmlEscape(message) + "</p>";
  if (!route.path.empty()) body += "<p>Requested file or directory: <code>" + htmlEscape(route.path) + "</code></p>";
  body += refPicker(project, ref, route.path.empty() ? "tree" : "blob", route.path);
  body += "<p>" + link("/project/" + project.name, "Project overview");
  if (!ref.empty()) {
    body += " · " + link(sourceUrl(project.name, "tree", ref), "Repository root");
    if (!route.path.empty()) body += " · " + link(sourceUrl(project.name, "tree", ref, parentPath(route.path)), "Parent directory");
  }
  // Only a passing problem is worth a second try: a limit is met every time.
  body += "</p>";
  if (status == 503) body += "<p>Reload this page to retry, or choose another branch or tag.</p>";
  else if (status == 413) body += "<p>Reloading does not change this. Clone the repository to see all of it.</p>";
  else if (status == 404) body += "<p>Choose another branch or tag, or return to a parent directory to find the file.</p>";
  body += latestLink(project, ref);
  response.body = pageLayout(project.name + " · " + heading, body, &project, &context);
  return response;
}
}  // namespace ckgit
