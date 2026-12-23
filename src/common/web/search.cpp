// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "search.hpp"
#include <algorithm>
#include <chrono>
#include "ckgit/dashboard.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/web_renderer.hpp"
namespace ckgit {
namespace {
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
// Names of projects as a list in a sentence; a long one is cut.
std::string projectNames(const std::vector<std::string>& names) {
  constexpr std::size_t kMaximumNames = 50;
  std::string out;
  for (std::size_t i = 0; i < std::min(names.size(), kMaximumNames); ++i) {
    out += (i == 0 ? "" : ", ") + std::string("<a href=\"/project/") + htmlEscape(names[i]) + "/search\">" + htmlEscape(names[i]) + "</a>";
  }
  if (names.size() > kMaximumNames) out += " and " + std::to_string(names.size() - kMaximumNames) + " more";
  return out;
}
}  // namespace

std::string renderSearchMatches(const std::string& project, const std::string& ref, const std::string& query,
                                bool exact_case, const std::vector<SearchMatch>& matches, std::size_t maximum) {
  std::string out = "<ul class=\"search-results\">";
  for (std::size_t i = 0; i < std::min(maximum, matches.size()); ++i) {
    const auto& match = matches[i];
    // Source view: rendered Markdown has no line numbers to jump to.
    const std::string url = sourceUrl(project, "source", ref, match.path);
    const std::string line = std::to_string(match.line_number);
    const std::string path = htmlEscape(match.path);
    out += "<li class=\"search-match\">";
    if (parseHttpRoute(url).kind == RouteKind::kNotFound) {
      out += path + ":" + line;
    } else {
      out += "<a href=\"" + htmlEscape(url) + "\">" + path + "</a>:<a href=\"" + htmlEscape(url + "#L" + line) + "\">" + line + "</a>";
    }
    out += "<pre><code>" + highlightLiteralMatches(match.text, query, exact_case) + "</code></pre></li>";
  }
  return out + "</ul>";
}

DashboardResponse renderSiteSearch(const Route& route, const std::vector<ProjectSummary>& projects,
                                   const std::filesystem::path& repository_root, std::chrono::milliseconds limit) {
  DashboardResponse response;
  std::string body = "<h1>Search all projects</h1><form class=\"search-form\" method=\"GET\" action=\"/search\">"
      "<input type=\"search\" name=\"q\" value=\"" + htmlEscape(route.query) + "\" placeholder=\"Search all projects…\" "
      "aria-label=\"Search all projects\" maxlength=\"" + std::to_string(kMaximumSearchQueryBytes) + "\" required>"
      "<label><input type=\"checkbox\" name=\"case\" value=\"exact\"" + std::string(route.exact_case ? " checked" : "") +
      "> Match case</label><button type=\"submit\">Search</button></form>";
  if (route.query.empty()) {
    response.body = pageLayout("Search all projects", body +
        "<p class=\"muted\">Finds this exact text, in upper or lower case, in the text files of every default branch. "
        "The projects with the latest commits are searched first.</p>");
    return response;
  }
  if (route.query.size() > kMaximumSearchQueryBytes) throw WebError(400, "Search query exceeds the 256-byte limit.");
  const auto end = std::chrono::steady_clock::now() + limit;
  std::string found;
  std::size_t lines = 0, with_matches = 0, searched = 0;
  bool more = false;
  std::vector<std::string> partly, skipped;
  for (const auto& project : projects) {
    if (!project.valid_head) {
      // Nothing to search in an empty project; one that is still being read
      // may have something.
      if (project.indexing) skipped.push_back(project.name);
      continue;
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
    if (left.count() <= 0 || lines >= kMaximumSiteSearchLines) {
      skipped.push_back(project.name);
      continue;
    }
    SearchResult result;
    try {
      const WebRepository repository(bareRepositoryPath(repository_root, project.name), end);
      result = repository.search(project.head_id, route.query, route.exact_case, std::min(left, kSearchTimeLimit));
    } catch (const WebError&) {  // removed or rewritten since the list was made
      skipped.push_back(project.name);
      continue;
    }
    ++searched;
    if (result.incomplete) partly.push_back(project.name);
    if (result.matches.empty()) continue;
    ++with_matches;
    const auto shown = std::min({result.matches.size(), kMaximumSiteSearchLinesPerProject, kMaximumSiteSearchLines - lines});
    lines += shown;
    const auto ref = project.default_branch.empty() ? project.head_id : "heads/" + project.default_branch;
    found += "<h2><a href=\"/project/" + htmlEscape(project.name) + "\">" + htmlEscape(project.name) + "</a></h2>" +
        renderSearchMatches(project.name, ref, route.query, route.exact_case, result.matches, shown);
    if (shown < result.matches.size() || result.truncated) {
      more = true;
      found += "<p><a href=\"" + htmlEscape("/project/" + project.name + "/search/" + encodePathSegment(ref) + ":" +
          encodeRouteToken(route.query) + (route.exact_case ? "?case=exact" : "")) + "\">More matches in " + htmlEscape(project.name) + "</a></p>";
    }
  }
  more = more || !partly.empty() || !skipped.empty();
  body += "<p class=\"muted\">" + std::to_string(lines) + (more ? "+" : "") + (lines == 1 && !more ? " line contains" : " lines contain") +
      " <code>" + htmlEscape(route.query) + "</code> in " + std::to_string(with_matches) + " of the " + std::to_string(searched) + " searched" +
      (searched == 1 ? " project" : " projects") + (route.exact_case ? ", matching case" : "") + ".</p>";
  if (!skipped.empty()) {
    body += "<p class=\"notice\">Not searched, because the search is limited to " + std::to_string(limit.count() / 1000) + " seconds and " +
        std::to_string(kMaximumSiteSearchLines) + " lines, or because the project is still being indexed or could not be read: " + projectNames(skipped) + ".</p>";
  }
  if (!partly.empty()) body += "<p class=\"notice\">Searched only in part, for lack of time: " + projectNames(partly) + ".</p>";
  response.body = pageLayout("Search all projects", body + (found.empty() ? "<p class=\"muted\">No matching text lines found.</p>" : found));
  return response;
}
}  // namespace ckgit
