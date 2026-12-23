// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// Browsing what is unusual but legal: very large folders and commits, names
// that are no text, tags that are no commits. Whatever a page links to exists.
#include <algorithm>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"
#include "web_fixture.hpp"

namespace {
using web_fixture::Repository;
using web_fixture::Scratch;
using web_fixture::linkTo;
using web_fixture::require;

std::vector<std::string> addresses(const std::string& html) {
  std::vector<std::string> found;
  for (const std::string_view attribute : {" href=\"", " src=\""}) {
    for (std::size_t at = 0; (at = html.find(attribute, at)) != std::string::npos;) {
      at += attribute.size();
      auto address = html.substr(at, html.find('"', at) - at);
      for (std::size_t amp; (amp = address.find("&amp;")) != std::string::npos;) address.erase(amp + 1, 4);
      found.push_back(address);
    }
  }
  return found;
}

int statusOf(const std::function<void()>& open) {
  try { open(); } catch (const ckgit::WebError& error) { return error.status; }
  return 200;
}

// Follows every link of the project from its overview. Each has to lead to a
// page, and each #part to something on that page.
void crawl(const Repository& repository, const std::string& name) {
  const auto project = repository.summary();
  std::map<std::string, std::string> pages;
  std::deque<std::string> queue{"/project/" + name};
  std::set<std::string> seen{queue.front()};
  std::vector<std::pair<std::string, std::string>> fragments;
  while (!queue.empty()) {
    const auto address = queue.front();
    queue.pop_front();
    require(pages.size() < 3000, "the fixture has a bounded number of pages");
    ckgit::DashboardResponse response;
    try {
      response = repository.page(project, address);
    } catch (const std::exception& error) {
      require(false, "a link leads nowhere: " + address + ": " + error.what());
    }
    require(response.status == 200 || response.status == 302, "a link is answered: " + address);
    if (response.raw) continue;
    require(ckgit::isValidUtf8(response.body), "a page is valid UTF-8: " + address);
    pages[address] = response.body;
    auto next = addresses(response.body);
    if (response.status == 302) next.push_back(response.location);
    for (const auto& link : next) {
      const auto hash = link.find('#');
      const auto target = hash == 0 ? address : link.substr(0, hash);
      if (hash != std::string::npos && hash + 1 < link.size()) fragments.emplace_back(target, link.substr(hash + 1));
      // The CI, release and front pages come from elsewhere. The form for one
      // month leads to all others.
      if (!target.starts_with("/project/" + name) || target.ends_with("/ci") || target.ends_with("/releases") ||
          target.find("/calendar/") != std::string::npos || target.find("/archive/") != std::string::npos) continue;
      if (seen.insert(target).second) queue.push_back(target);
    }
  }
  for (const auto& [address, id] : fragments) {
    if (const auto found = pages.find(address); found != pages.end()) {
      require(found->second.find("id=\"" + id + "\"") != std::string::npos, "a part of a page exists: " + address + "#" + id);
    }
  }
}

void testUnusualNames() {
  const Scratch scratch("web-names");
  Repository repository(scratch, "names");
  // As fast-import quotes them, and as bytes.
  const std::vector<std::pair<std::string, std::string>> names{
      {"\"\\377\\376latin.txt\"", "\377\376latin.txt"}, {"\"back\\\\slash.txt\"", "back\\slash.txt"},
      {"\"tab\\there.md\"", "tab\there.md"}, {"\"new\\nline.cpp\"", "new\nline.cpp"}, {"\"quote\\\"<b>.txt\"", "quote\"<b>.txt"},
      {"\"dir\\351\\\\/x\\177y.txt\"", "dir\351\\/x\177y.txt"}, {"\"\\302\\205c1.txt\"", "\302\205c1.txt"},
      {"plain/%41 #?.txt", "plain/%41 #?.txt"}, {"\"*\"", "*"}, {"\":(top)x\"", ":(top)x"}};
  std::string changes = Repository::file("README.md", "# Names\n");
  for (const auto& [quoted, name] : names) changes += Repository::file(quoted, "content of " + std::to_string(name.size()) + "\nneedle\n");
  repository.commit("main", "Unusual names", changes);
  repository.commit("main", "Change one", Repository::file(names[0].first, "changed\nneedle\n"));
  repository.write();
  const auto tip = repository.git({"rev-parse", "refs/heads/main"});
  const auto project = repository.summary();
  const ckgit::WebRepository reader(repository.path());
  for (const auto& [quoted, name] : names) {
    for (const auto* kind : {"blob", "source", "blame", "history", "raw"}) {
      const auto address = ckgit::sourceUrl("names", kind, tip, name);
      const auto route = ckgit::parseHttpRoute(address);
      require(route.path == name, std::string(kind) + " address keeps every byte of " + quoted);
      require(repository.page(project, address).status == 200, std::string(kind) + " opens " + quoted);
    }
  }
  require(repository.page(project, ckgit::sourceUrl("names", "raw", tip, names[0].second)).body == "changed\nneedle\n", "raw content");
  std::set<std::string> found;
  for (const auto& match : reader.search(tip, "needle").matches) found.insert(match.path);
  require(found.size() == names.size() && found.contains(names[3].second) && found.contains(names[0].second), "search names every file");
  for (const auto* bad : {"a%00b", "a%2Fb", "%2e%2e", "../x", "a//b", "%ff"}) {
    require(ckgit::parseHttpRoute("/project/names/blob/main:" + std::string(bad)).kind == ckgit::RouteKind::kNotFound,
            std::string("not a path: ") + bad);
  }
  crawl(repository, "names");
}

void testLargeFolder() {
  const Scratch scratch("web-folder");
  Repository repository(scratch, "wide");
  constexpr int kFiles = 11000;
  std::ostringstream changes;
  changes << "M 100644 inline big/README.md\ndata 14\n# Many files\n\n";
  for (int i = 0; i < kFiles; ++i) {
    changes << "M 100644 inline big/f" << 10000 + i << ".txt\ndata 2\nx\n\n";
  }
  for (int i = 0; i < 30; ++i) changes << "M 100644 inline big/sub" << i << "/a.txt\ndata 2\ny\n\n";
  repository.commit("main", "Wide", changes.str());
  repository.write();
  const auto tip = repository.git({"rev-parse", "refs/heads/main"});
  const auto project = repository.summary();
  const std::string prefix = "/project/wide/blob/" + tip + ":big/";
  const auto files = [&](const std::string& html) {
    std::set<std::string> result;
    for (const auto& link : addresses(html)) if (link.starts_with(prefix)) result.insert(link.substr(prefix.size()));
    return result;
  };
  std::set<std::string> all;
  std::size_t pages = 0;
  for (std::string address = "/project/wide/tree/" + tip + ":big"; !address.empty();) {
    const auto body = repository.page(project, address).body;
    require(body.size() < 2 * 1024 * 1024, "a page of a large folder is small");
    require(body.find("Many files") != std::string::npos, "every page shows the README of the folder");
    for (const auto& name : files(body)) require(all.insert(name).second || name == "README.md", "no file is listed twice: " + name);
    if (++pages == 1) require(body.find("sub29") != std::string::npos, "folders come first");
    require(pages < 100, "the pages end");
    address = linkTo(body, "Next →");
  }
  require(all.size() == kFiles + 1 && pages > 1, "every file of a large folder can be reached");

  const auto file = repository.page(project, prefix + "f15432.txt").body;
  const auto around = files(file);
  require(around.contains("f15432.txt") && around.contains("f15433.txt") && around.size() < 1000, "a file is shown among its neighbours");
  require(repository.page(project, "/project/wide/tree/" + tip + ":big?page=99999").body.find("Page ") != std::string::npos,
          "a page past the end is the last one");
  const ckgit::WebRepository reader(repository.path());
  require(reader.entry(tip, "big/f20999.txt").size == 2 && reader.entry(tip, "big").type == "tree", "an entry is looked up directly");
  require(statusOf([&] { static_cast<void>(reader.entry(tip, "big/f")); }) == 404, "an entry that is not there");
  // The index reads the README of a wide root as well.
  Repository root(scratch, "wideroot");
  std::ostringstream wide;
  wide << "M 100644 inline README.md\ndata 7\n# Root\n\n";
  for (int i = 0; i < 30000; ++i) wide << "M 100644 inline " << std::string(120, 'n') << i << "\ndata 2\nx\n\n";
  root.commit("main", "Wide root", wide.str());
  root.write();
  require(root.summary().readme_content == "# Root\n", "a wide root keeps its README on the overview");
}

void testLargeCommit() {
  const Scratch scratch("web-commit");
  Repository repository(scratch, "large");
  std::string changes;
  for (int i = 0; i < 300; ++i) changes += Repository::file("src/file" + std::to_string(i) + ".txt", std::string(60, 'a') + "\n" + std::string(4000, 'b') + "\n");
  repository.commit("main", "Many files", changes);
  repository.commit("main", "One more", Repository::file("last.txt", "end\n"));
  repository.write();
  const auto project = repository.summary();
  const auto first = repository.git({"rev-parse", "refs/heads/main^"});
  const auto body = repository.page(project, "/project/large/commit/" + first).body;
  std::size_t linked = 0;
  for (const auto& address : addresses(body)) {
    if (!address.starts_with("#diff-file-")) continue;
    ++linked;
    require(body.find("id=\"" + address.substr(1) + "\"") != std::string::npos, "a changed file links to its diff: " + address);
  }
  require(linked > 10 && linked < 300, "only files with a diff on the page are linked: " + std::to_string(linked));
  require(body.find("src/file299.txt") != std::string::npos && body.find("Diff truncated") != std::string::npos, "all changed files are named");

  const auto shortened = repository.page(project, "/project/large/commit/" + first.substr(0, 9));
  require(shortened.status == 302 && shortened.location == "/project/large/commit/" + first, "a short name leads to the commit");
  require(ckgit::isLocalAddress(shortened.location), "the redirect is an address of this site");
  const std::string unknown = first.substr(0, 7) == "0000000" ? "1111111" : "0000000";
  require(statusOf([&] { static_cast<void>(repository.page(project, "/project/large/commit/" + unknown)); }) == 404, "an unknown short name");
  const auto blob = repository.git({"rev-parse", first + ":src/file0.txt"});
  require(statusOf([&] { static_cast<void>(repository.page(project, "/project/large/commit/" + blob.substr(0, 12))); }) == 404,
          "a short name of a file is no commit");
  require(ckgit::parseHttpRoute("/project/large/commit/abc123").kind == ckgit::RouteKind::kNotFound, "six digits are too few");
}

void testTags() {
  const Scratch scratch("web-tags");
  Repository repository(scratch, "tags");
  repository.commit("main", "First", Repository::file("key.txt", "public key\n") + Repository::file("src/a.txt", "a\n"));
  repository.write();
  repository.git({"tag", "v1", "main"});
  repository.git({"tag", "the-key", "main:key.txt"});
  repository.git({"tag", "the-folder", "main:src"});
  repository.git({"-c", "user.name=T", "-c", "user.email=t@example.test", "tag", "-a", "-m", "signed", "key-note", "main:key.txt"});
  const auto check = [&](const ckgit::ProjectSummary& project, const std::string& label) {
    std::map<std::string, bool> kinds;
    for (const auto& ref : project.refs) kinds[ref.name] = ref.is_commit;
    require(kinds.size() == 5 && kinds["main"] && kinds["v1"] && !kinds["the-key"] && !kinds["the-folder"] && !kinds["key-note"],
            label + ": tags on files and folders are told apart");
    const auto body = repository.page(project, "/project/tags").body;
    require(body.find("the-key") != std::string::npos && body.find("/tags/the-key") == std::string::npos &&
                body.find("/tags/key-note") == std::string::npos && body.find("/tags/v1") != std::string::npos,
            label + ": a tag that is no commit is listed without links");
  };
  check(repository.summary(), "fresh index");
  crawl(repository, "tags");

  // A snapshot written by an earlier version did not record the difference. It
  // is shown at once and replaced by the first sweep.
  const auto state = scratch.root() / "state";
  std::filesystem::create_directory(state);
  std::filesystem::permissions(state, std::filesystem::perms::owner_all);
  const auto saved = state / "projects/tags/index.ini";
  { ckgit::ProjectIndex index(scratch.repositories(), state); index.sweep(); check(*index.find("tags"), "saved index"); }
  { ckgit::ProjectIndex index(scratch.repositories(), state); check(*index.find("tags"), "loaded index"); }
  std::ostringstream text;
  text << std::ifstream(saved, std::ios::binary).rdbuf();
  auto old = text.str();
  const auto replace = [&](const std::string& from, const std::string& to) {
    const auto at = old.find(from);
    require(at != std::string::npos, "the snapshot has " + from);
    old.replace(at, from.size(), to);
  };
  replace("schema_version=2", "schema_version=1");
  for (std::size_t at; (at = old.find("=O")) != std::string::npos;) old[at + 1] = 'T';
  { std::ofstream(saved, std::ios::binary) << old; }
  ckgit::ProjectIndex index(scratch.repositories(), state);
  require(index.find("tags") && index.find("tags")->valid_head, "an old snapshot is still shown");
  index.sweep();
  check(*index.find("tags"), "upgraded index");
}

void testSearch() {
  const Scratch scratch("web-search");
  Repository repository(scratch, "search");
  repository.commit("main", "Words", Repository::file("a.txt", "Alpha beta\nALPHA\nnothing\n") + Repository::file("b.txt", "alpha\n"));
  repository.write();
  const auto tip = repository.git({"rev-parse", "refs/heads/main"});
  const auto project = repository.summary();
  const ckgit::WebRepository reader(repository.path());
  require(reader.search(tip, "alpha", false).matches.size() == 3 && reader.search(tip, "alpha", true).matches.size() == 1,
          "case matters only when asked for");
  const auto any = repository.page(project, "/project/search/search/main:alpha").body;
  require(any.find("<mark>ALPHA</mark>") != std::string::npos && any.find("<mark>Alpha</mark>") != std::string::npos,
          "the match is marked as it is written");
  const auto exact = repository.page(project, "/project/search/search/main:alpha?case=exact").body;
  require(exact.find("<mark>alpha</mark>") != std::string::npos && exact.find("ALPHA") == std::string::npos &&
              exact.find("value=\"exact\" checked") != std::string::npos, "the choice is kept in the form");
  const auto cut = reader.search(tip, "alpha", false, std::chrono::milliseconds(0));
  require(cut.incomplete && cut.matches.size() <= 3, "a search that runs out of time keeps what it has");
  crawl(repository, "search");
}

}  // namespace

void testWebBrowse() {
  testUnusualNames();
  testLargeFolder();
  testLargeCommit();
  testTags();
  testSearch();
}
