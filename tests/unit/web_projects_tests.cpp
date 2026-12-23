// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// The pages about all projects: the filtered list, the search over all of
// them, and what monitoring is told about the index.
#include <fstream>

#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"
#include "web_fixture.hpp"

namespace {
using web_fixture::Repository;
using web_fixture::Scratch;
using web_fixture::linkTo;
using web_fixture::require;

ckgit::CiRunRecord run(const std::string& id, ckgit::CiRunStatus status) {
  ckgit::CiRunRecord record;
  record.run_id = id;
  record.status = status;
  return record;
}

bool lists(const std::string& html, const std::string& project) {
  return html.find("<td class=\"project-name\"><a href=\"/project/" + project + "\">") != std::string::npos;
}

ckgit::Route routeOf(const std::string& path, const std::string& query) {
  auto route = ckgit::parseHttpRoute(path);
  ckgit::applyRouteQuery(route, query);
  return route;
}

void testFilter() {
  std::vector<ckgit::ProjectSummary> projects;
  for (const auto* name : {"Garden-Notes", "garden-tools", "weather"}) {
    ckgit::ProjectSummary project;
    project.name = name;
    project.default_branch = "main";
    project.valid_head = true;
    projects.push_back(project);
  }
  projects[1].ci_failing = true;
  const auto page = [&](const std::string& path, const std::string& query) {
    const auto route = routeOf(path, query);
    return ckgit::renderProjectTable(projects, route.sort_by_name, {route.query, route.only_failing});
  };
  const auto all = page("/", "");
  require(lists(all, "Garden-Notes") && lists(all, "garden-tools") && lists(all, "weather") && all.find("Show all") == std::string::npos,
          "without a filter every project is listed");
  require(all.find("<form class=\"search-form project-filter\" method=\"GET\" action=\"/\">") != std::string::npos, "the filter is a plain form");
  const auto garden = page("/", "q=GARDEN");
  require(lists(garden, "Garden-Notes") && lists(garden, "garden-tools") && !lists(garden, "weather") &&
              garden.find("2 of 3 projects") != std::string::npos && garden.find("value=\"GARDEN\"") != std::string::npos,
          "a word matches in any case and stays in the form");
  const auto both = page("/", "q=+notes++garden");
  require(lists(both, "Garden-Notes") && !lists(both, "garden-tools"), "every word has to match, in any order");
  require(linkTo(both, "by name") == "/by-name?q=%20notes%20%20garden", "changing the order keeps the filter");
  const auto failing = page("/by-name", "q=&ci=failing");
  require(!lists(failing, "Garden-Notes") && lists(failing, "garden-tools") && failing.find("value=\"failing\" checked") != std::string::npos &&
              failing.find("action=\"/by-name\"") != std::string::npos && linkTo(failing, "Show all") == "/by-name",
          "only failing CI");
  const auto none = page("/", "q=%3Cb%3E%22&ci=other");
  require(none.find("No project matches this filter") != std::string::npos && none.find("&lt;b&gt;&quot;") != std::string::npos &&
              none.find("<b>") == std::string::npos, "no match, and the words are escaped");
  // Following the link of the page leads to the same filter again.
  const auto link = linkTo(page("/", "q=a%26b%3Dc%20%C3%BC&ci=failing"), "by last commit");
  const auto again = routeOf("/", link.substr(link.find('?') + 1));
  require(again.query == "a&b=c ü" && again.only_failing, "a filter survives its own link");

  std::vector<ckgit::ProjectSummary> many(20000, projects[2]);
  for (std::size_t i = 0; i < many.size(); ++i) many[i].name = "project-" + std::to_string(i);
  const auto cut = ckgit::renderProjectTable(many);
  require(cut.size() < ckgit::kMaximumPageBytes && lists(cut, "project-0") && !lists(cut, "project-19999") &&
              cut.find("of 20000 projects are shown") != std::string::npos, "a very long list is cut with a note");
  require(lists(ckgit::renderProjectTable(many, false, {"19999", false}), "project-19999"), "the filter reaches the rest");
}

void testIndexing() {
  ckgit::ProjectSummary project;
  project.name = "fresh";
  project.indexing = true;
  const auto table = ckgit::renderProjectTable({project});
  const auto page = ckgit::renderProjectDetail(project);
  require(table.find("Indexing…") != std::string::npos && table.find(">missing<") == std::string::npos,
          "a project that is still being read misses nothing");
  require(page.find("Indexing this project") != std::string::npos && page.find("missing") == std::string::npos &&
              page.find("years ago") == std::string::npos && page.find("ckgit clone fresh") != std::string::npos,
          "its page says so and shows no made-up facts");
}

void testFailing() {
  using Status = ckgit::CiRunStatus;
  require(!ckgit::ciFailing({}), "no run is no failure");
  require(ckgit::ciFailing({run("b", Status::Failure), run("a", Status::Success)}), "the newest result counts");
  require(!ckgit::ciFailing({run("b", Status::Success), run("a", Status::Failure)}), "an older failure is over");
  require(ckgit::ciFailing({run("c", Status::Pending), run("b", Status::Cancelled), run("a", Status::Timeout)}),
          "runs without a result are passed over");
  auto live = run("b", Status::Running);
  live.heartbeat_epoch_seconds = static_cast<std::uint64_t>(std::time(nullptr));
  live.started_epoch_seconds = live.heartbeat_epoch_seconds;
  require(!ckgit::ciFailing({live, run("a", Status::Success)}), "a run at work is no failure");
  live.heartbeat_epoch_seconds -= 24 * 3600;
  require(ckgit::ciFailing({live, run("a", Status::Success)}), "an interrupted run is one");
}

void testSiteSearch() {
  const Scratch scratch("web-site");
  Repository notes(scratch, "notes"), tools(scratch, "tools"), empty(scratch, "empty");
  std::string lines;
  for (int i = 0; i < 15; ++i) lines += "a Needle <" + std::to_string(i) + ">\n";
  notes.commit("main", "Notes", Repository::file("n.txt", lines));
  notes.write();
  tools.commit("main", "Tools", Repository::file("t.txt", "one needle\n") + Repository::file("src/u.txt", "needle\n"));
  tools.write();
  ckgit::ProjectIndex index(scratch.repositories());
  index.sweep();
  const auto search = [&](const std::string& query, std::chrono::milliseconds limit = ckgit::kSiteSearchTimeLimit) {
    return ckgit::renderSiteSearch(routeOf("/search", query), index.tableSnapshot(), scratch.repositories(), limit).body;
  };
  const auto form = search("");
  require(form.find("action=\"/search\"") != std::string::npos && form.find("search-match") == std::string::npos, "the form alone");
  const auto found = search("q=needle");
  require(found.find("in 2 of the 2 searched projects") != std::string::npos && found.find("<mark>Needle</mark> &lt;0&gt;") != std::string::npos &&
              found.find("/project/tools/source/heads/main:src/u.txt#L1") != std::string::npos, "matches of every project, linked to their lines");
  require(found.find("&lt;9&gt;") != std::string::npos && found.find("&lt;10&gt;") == std::string::npos &&
              linkTo(found, "More matches in notes") == "/project/notes/search/heads/main:needle", "a project with many matches shows the first ones");
  require(found.find("12+ lines contain") != std::string::npos, "the count says that there are more");
  const auto exact = search("q=needle&case=exact");
  require(exact.find("2 lines contain") != std::string::npos && exact.find("in 1 of the 2 searched projects") != std::string::npos, "matching case");
  require(search("q=nowhere-at-all").find("No matching text lines found") != std::string::npos, "no match");
  const auto late = search("q=needle", std::chrono::milliseconds(0));
  require(late.find("Not searched") != std::string::npos && linkTo(late, "notes") == "/project/notes/search" &&
              linkTo(late, "tools") == "/project/tools/search" && linkTo(late, "empty").empty(), "projects that were not reached are named");
  const auto table = index.tableSnapshot();
  std::filesystem::remove_all(tools.path());
  const auto gone = ckgit::renderSiteSearch(routeOf("/search", "q=needle"), table, scratch.repositories()).body;
  require(gone.find("Not searched") != std::string::npos && gone.find("&lt;0&gt;") != std::string::npos, "a project that vanished does not end the search");
  bool refused = false;
  try { static_cast<void>(search("q=" + std::string(300, 'a'))); } catch (const ckgit::WebError& error) { refused = error.status == 400; }
  require(refused, "a query that is too long");
}

void testIndexHealth() {
  const Scratch scratch("web-health");
  Repository repository(scratch, "one");
  repository.commit("main", "One", Repository::file("a.txt", "a\n"));
  repository.write();
  using Health = ckgit::ProjectIndex::Health;
  ckgit::ProjectIndex index(scratch.repositories());
  require(index.health() == Health::kBuilding, "projects that nobody read yet");
  index.sweep();
  require(index.health() == Health::kReady, "all projects are read");
  const auto away = scratch.root() / "away";
  std::filesystem::rename(scratch.repositories(), away);
  try { index.sweep(); } catch (const std::exception&) {}
  require(index.health() == Health::kFailing && index.find("one").has_value(), "the project folder cannot be read");
  std::filesystem::rename(away, scratch.repositories());
  index.sweep();
  require(index.health() == Health::kReady, "it can be read again");
}

}  // namespace

void testWebProjects() {
  testFilter();
  testIndexing();
  testFailing();
  testSiteSearch();
  testIndexHealth();
}
