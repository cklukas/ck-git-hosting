// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// Paging through histories: every commit is reachable through the Older links,
// exactly once, and the Newer links lead back through the same pages.
#include <algorithm>

#include "web_fixture.hpp"

namespace {
using web_fixture::Repository;
using web_fixture::require;

void requireComplete(const Repository& repository, const std::string& path, bool is_file,
                     const std::vector<std::string>& expected, const std::string& label) {
  const auto tip = repository.git({"rev-parse", "refs/heads/main"});
  const ckgit::WebRepository reader(repository.path());
  std::vector<std::vector<std::string>> pages;
  std::vector<std::string> all;
  std::string cursor;
  for (;;) {
    const auto page = reader.pathCommits(tip, path, is_file, cursor);
    require(!page.incomplete && page.commits.size() <= ckgit::kCommitPageSize, label + ": page is bounded");
    require(page.has_newer == !cursor.empty(), label + ": only the first page has nothing newer");
    std::vector<std::string> ids;
    for (const auto& commit : page.commits) ids.push_back(commit.id);
    all.insert(all.end(), ids.begin(), ids.end());
    pages.push_back(ids);
    require(all.size() <= expected.size(), label + ": pages end with the history");
    if (!page.has_more) break;
    require(page.commits.size() == ckgit::kCommitPageSize, label + ": only the last page may be short");
    cursor = ids.back();
  }
  require(all == expected, label + ": Older reaches every commit once and in order");
  for (std::size_t i = pages.size(); i-- > 1;) {
    const auto page = reader.pathCommits(tip, path, is_file, pages[i].front(), true);
    std::vector<std::string> ids;
    for (const auto& commit : page.commits) ids.push_back(commit.id);
    require(ids == pages[i - 1] && page.has_more && page.has_newer == (i > 1),
            label + ": Newer returns to the page before");
  }
}
}  // namespace

void testWebHistory() {
  const web_fixture::Scratch scratch("web-history");
  Repository repository(scratch, "hist");
  // The file changes in one commit of six, under two names, and on a side
  // branch that is merged, among names Git would read as patterns.
  int number = 0;
  std::string name = "src/old name.txt";
  std::string text;
  for (int line = 0; line < 40; ++line) text += "line " + std::to_string(line) + "\n";
  const auto quoted = [](const std::string& path) { return "\"" + path + "\""; };
  const auto others = [&](const std::string& branch) {
    for (int other = 0; other < 5; ++other, ++number)
      repository.commit(branch, "Other " + std::to_string(number),
                        Repository::file("other.txt", std::to_string(number)) + Repository::file("a.txt", std::to_string(number)));
  };
  const auto touch = [&](const std::string& branch) {
    text += "change " + std::to_string(number) + "\n";
    repository.commit(branch, "Change " + std::to_string(number), Repository::file(quoted(name), text));
  };
  for (int i = 0; i < 70; ++i) { touch("main"); others("main"); }
  repository.commit("main", "Rename", "R " + quoted(name) + " " + quoted("src/new name.txt") + "\n");
  name = "src/new name.txt";
  for (int i = 0; i < 40; ++i) { touch("main"); others("main"); }
  repository.raw("reset refs/heads/side\nfrom refs/heads/main\n\n");
  others("side");
  touch("side");
  others("main");
  repository.commit("main", "Merge side", Repository::file(quoted(name), text), "refs/heads/side");
  repository.commit("main", "Pattern names", Repository::file("*.txt", "star") + Repository::file("\":(top)x\"", "magic"));
  for (int i = 0; i < 20; ++i) { touch("main"); others("main"); }
  repository.write();

  const auto expected = repository.lines({"log", "--follow", "--date-order", "--format=%H", "main", "--", name});
  require(expected.size() > 2 * ckgit::kCommitPageSize, "the followed history spans several pages");
  requireComplete(repository, name, true, expected, "file history across a rename");
  requireComplete(repository, "src", false,
                  repository.lines({"log", "--date-order", "--format=%H", "main", "--", "src"}), "folder history");
  requireComplete(repository, "", false, repository.lines({"rev-list", "--date-order", "main"}), "commit list");
  requireComplete(repository, "*.txt", true, repository.lines({"rev-list", "-1", "main", "--", ":(literal)*.txt"}),
                  "a name with a wildcard is one file");
  requireComplete(repository, ":(top)x", true, repository.lines({"rev-list", "-1", "main", "--", ":(literal):(top)x"}),
                  "a name that looks like Git pathspec magic is one file");

  // The links of the pages themselves, as a reader follows them.
  const auto project = repository.summary();
  const std::string start = "/project/hist/history/heads/main:" + ckgit::encodePathSegment(name);
  std::string address = start;
  std::size_t shown = 0, visited = 0;
  std::string second;
  for (; !address.empty(); ++visited) {
    require(visited < 10, "the Older links come to an end");
    const auto page = repository.page(project, address);
    require(page.status == 200, "history page is served");
    for (std::size_t at = 0; (at = page.body.find("<td class=\"commit-id\">", at)) != std::string::npos; ++at) ++shown;
    if (visited == 1) second = address;
    address = web_fixture::linkTo(page.body, "Older →");
    require(address.empty() == (page.body.find("End of history") != std::string::npos), "the end is named");
  }
  require(shown == expected.size(), "the linked pages show every commit once");
  const auto newer = web_fixture::linkTo(repository.page(project, second).body, "← Newer");
  require(repository.page(project, newer).body.find("href=\"" + second + "\">Older") != std::string::npos,
          "Newer leads back to the page that links here");
  const auto beyond = repository.page(project, start + "/after/" + expected.front());
  require(beyond.status == 302 && beyond.location == start, "asking for commits newer than the newest opens the newest page");
  bool foreign = false;
  try { static_cast<void>(repository.page(project, start + "/before/" + repository.git({"rev-parse", "main~1:src"}))); }
  catch (const ckgit::WebError& error) { foreign = error.status == 404; }
  require(foreign, "an object outside this history is not a page");
}
