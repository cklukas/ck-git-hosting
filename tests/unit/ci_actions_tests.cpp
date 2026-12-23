// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// The buttons that start and repeat CI runs: their addresses, who is offered
// them, and what the pages say before and after one is pressed.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "ckgit/http_guard.hpp"
#include "ckgit/http_router.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/web_ci_actions.hpp"
#include "ckgit/web_renderer.hpp"

namespace {

using ckgit::RouteKind;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci actions: " + message);
}
void has(const std::string& page, const std::string& part, const std::string& message) {
  require(page.find(part) != std::string::npos, message + ": no '" + part + "' in\n" + page);
}
void lacks(const std::string& page, const std::string& part, const std::string& message) {
  require(page.find(part) == std::string::npos, message + ": '" + part + "' in\n" + page);
}
std::size_t count(const std::string& page, const std::string& part) {
  std::size_t found = 0;
  for (auto at = page.find(part); at != std::string::npos; at = page.find(part, at + part.size())) ++found;
  return found;
}

const std::string kCommit(40, 'a');
const std::string kRun = "01790000000000000000-0123abcd";

ckgit::ProjectSummary demo() {
  ckgit::ProjectSummary project;
  project.name = "demo";
  project.default_branch = "main";
  const auto add = [&](const std::string& name, bool is_tag) {
    ckgit::ProjectRef ref;
    ref.name = name;
    ref.is_tag = is_tag;
    project.refs.push_back(ref);
  };
  for (int index = 0; index < 300; ++index) add("topic/" + std::to_string(index), false);
  add("main", false);
  add("v1", true);
  return project;
}

ckgit::CiRunPlan plan(std::vector<std::string> jobs, std::vector<std::string> reused = {}) {
  ckgit::CiRunPlan result;
  result.ref = "refs/heads/main";
  result.commit_id = kCommit;
  result.reused = std::move(reused);
  for (auto& name : jobs) result.jobs.push_back({std::move(name), {"linux"}, false});
  return result;
}

ckgit::CiRunRecord finishedRun(ckgit::CiRunStatus status) {
  ckgit::CiRunRecord run;
  run.run_id = kRun;
  run.project_name = "demo";
  run.ref = "refs/heads/main";
  run.commit_id = kCommit;
  run.status = status;
  run.queued_epoch_seconds = 1790000000;
  run.started_epoch_seconds = 1790000001;
  run.finished_epoch_seconds = 1790000060;
  return run;
}

void testRoutes() {
  auto route = ckgit::parseHttpRoute("/project/demo/ci/new");
  require(route.kind == RouteKind::kCiNew && route.project == "demo" && !ckgit::isActionRoute(route.kind),
          "choosing changes nothing");
  route = ckgit::parseHttpRoute("/project/demo/ci/start");
  require(route.kind == RouteKind::kCiStart && ckgit::isActionRoute(route.kind), "starting is an action");
  route = ckgit::parseHttpRoute("/project/demo/ci/" + kRun + "/rerun");
  require(route.kind == RouteKind::kCiRerun && route.run_id == kRun && ckgit::isActionRoute(route.kind),
          "repeating is an action");
  route = ckgit::parseHttpRoute("/ci/requests/" + kRun);
  require(route.kind == RouteKind::kCiRequest && route.run_id == kRun && !ckgit::isActionRoute(route.kind),
          "the answer is a page");
  for (const std::string bad : {"/ci/requests/", "/ci/requests/..", "/ci/requests/a/b", "/ci/requests/a.ini",
                                "/project/demo/ci/new/rerun/x", "/project/demo/ci//rerun"})
    require(ckgit::parseHttpRoute(bad).kind == RouteKind::kNotFound, "no route: " + bad);
}

void testStartPage() {
  const auto project = demo();
  ckgit::setPageActions(std::nullopt);
  auto page = ckgit::renderCiStartPage(project, {}, {});
  lacks(page, "<form", "a reader who may not act gets no form");
  has(page, "ckgit web", "but is told where actions are available");
  lacks(ckgit::renderCiRuns(project), "/ci/new", "nor the link to it");

  ckgit::setPageActions("form-token");
  has(ckgit::renderCiRuns(project), "href=\"/project/demo/ci/new\"", "the CI page leads to it");
  page = ckgit::renderCiStartPage(project, plan({"build", "test"}), {});
  has(page, "<optgroup label=\"Branches\"><option value=\"refs/heads/main\" selected>main (default)</option>",
      "the default branch comes first");
  has(page, "<optgroup label=\"Tags\"><option value=\"refs/tags/v1\">v1</option>", "tags have a group");
  require(count(page, "<option ") == 302, "every ref can be chosen");
  has(page, "<label for=\"ci-ref\">", "the list has a label");
  has(page, "method=\"get\" action=\"/project/demo/ci/new\"", "choosing is not an action");
  has(page, "method=\"post\" action=\"/project/demo/ci/start\"", "starting is one");
  has(page, "name=\"token\" value=\"form-token\"", "the form carries the token");
  has(page, "name=\"ref\" value=\"refs/heads/main\"", "and the ref by its full name");
  has(page, ">Nothing.<", "it says that nothing is published");
  has(page, "ckgit-admin ci trigger demo --ref refs/heads/main", "the command is shown");
  lacks(page, "id=\"ci-name\"", "a complete list needs no field");
  lacks(page, "<script", "all of it works without JavaScript");
  require(page != ckgit::renderCiStartPage(project, plan({"build", "test"}), {}), "every form has a key of its own");

  auto release = plan({"build"});
  release.ref = "refs/tags/v1";
  release.release_tag = "v1";
  has(ckgit::renderCiStartPage(project, release, {}), "publishes the release <strong>v1</strong>.", "a new release is announced");
  auto released = project;
  released.releases.push_back({});
  released.releases.back().tag = "v1";
  has(ckgit::renderCiStartPage(released, release, {}), "in place of the one that exists", "and so is a replaced one");
  auto site = plan({"build"});
  site.publishes_site = true;
  has(ckgit::renderCiStartPage(project, site, {}), "publishes this project", "and a site");

  page = ckgit::renderCiStartPage(project, plan({"build"}), kRun);
  has(page, "/project/demo/ci/" + kRun, "a run that is under way is linked");
  lacks(page, "method=\"post\"", "and no second one offered");
  ckgit::CiRunPlan refused;
  refused.ref = "refs/heads/<b>";
  refused.problem = "The workflow has no job for branch <b>.";
  page = ckgit::renderCiStartPage(project, refused, {});
  has(page, "no job for branch &lt;b&gt;", "the reason is shown, escaped");
  lacks(page, "<b>", "names are escaped");
  lacks(page, "method=\"post\"", "nothing to start");
  auto truncated = project;
  truncated.refs_truncated = true;
  has(ckgit::renderCiStartPage(truncated, plan({"build"}), {}), "<label for=\"ci-name\">", "a cut list has a field for the name");
}

void testRequestPage() {
  ckgit::CiManualRequest request;
  request.key = kRun;
  request.project_name = "demo";
  request.ref = "refs/heads/main";
  request.requested_epoch_seconds = 1790000000;
  has(ckgit::renderCiRequestPage(request), "Waiting for the CI service", "waiting");
  request.state = ckgit::CiManualState::kRefused;
  request.message = "There is no branch <main> any more.";
  auto page = ckgit::renderCiRequestPage(request);
  has(page, "role=\"alert\"><strong>Nothing was started.</strong> There is no branch &lt;main&gt; any more.", "refused");
  request.action = ckgit::CiManualAction::kRerunJob;
  request.ref.clear();
  request.run_id = kRun;
  request.job = "test";
  page = ckgit::renderCiRequestPage(request);
  has(page, "Run job test again", "the job is named");
  has(page, "href=\"/project/demo/ci/" + kRun + "\">Back to the run", "the way back");
}

void testRunPage() {
  const auto project = demo();
  auto run = finishedRun(ckgit::CiRunStatus::Failure);
  run.origin = ckgit::kCiOriginDashboard;
  ckgit::CiRunPage page;
  for (const auto& [name, status] : {std::pair{"build", ckgit::CiRunStatus::Success}, std::pair{"test", ckgit::CiRunStatus::Failure}}) {
    ckgit::CiWorkflowJobSummary job;
    job.name = name;
    job.run_id = kRun + "0";
    job.status = status;
    page.jobs.push_back(job);
  }
  page.again = plan({"build", "test"});
  page.failed_again = plan({"test"}, {"build"});
  page.failed_again->publishes_site = page.again->publishes_site = true;
  ckgit::setPageActions("form-token");
  std::string html = ckgit::renderCiRunDetail(project, run, page);
  const std::string address = "method=\"post\" action=\"/project/demo/ci/" + kRun + "/rerun\"";
  require(count(html, address) == 4, "all jobs, the failed ones, and each job can run again");
  has(html, ">Run failed jobs again<", "failed jobs");
  has(html, ">Run all jobs again<", "all jobs");
  has(html, "this repeats <strong>test</strong> and keeps the results of <strong>build</strong>.", "what is kept is said");
  has(html, "publishes this project", "and what is published");
  has(html, "Run again<span class=\"visually-hidden\">: job test</span>", "each button names its job to a screen reader");
  has(html, "Started from the dashboard", "how it was started");
  has(html, "ckgit-admin ci rerun demo " + kRun, "the command");
  has(html, "<code>--failed</code>", "and its option for the failed jobs");

  page.failed_again->reused.clear();
  lacks(ckgit::renderCiRunDetail(project, run, page), ">Run failed jobs again<", "nothing to keep: one button is enough");
  page.again->problem = "The commit of this run is not in the repository any more.";
  html = ckgit::renderCiRunDetail(project, run, page);
  has(html, "not in the repository any more", "the reason it cannot run again");
  lacks(html, address, "and no button that would be refused");
  ckgit::setPageActions(std::nullopt);
  page.again = plan({"build", "test"});
  html = ckgit::renderCiRunDetail(project, run, page);
  lacks(html, "method=\"post\"", "a reader who may not act is offered no button");
  has(html, "ckgit-admin ci rerun demo", "but still sees the command");

  ckgit::setPageActions("form-token");
  auto job = finishedRun(ckgit::CiRunStatus::Success);
  job.parent_run_id = "01790000000000000000-00000000";
  job.workflow_job = "test";
  ckgit::CiRunPage job_page;
  job_page.again = plan({"test"});
  html = ckgit::renderCiRunDetail(project, job, job_page);
  has(html, "action=\"/project/demo/ci/" + job.parent_run_id + "/rerun\"", "a job is repeated through its run");
  has(html, ">Run this job again<", "with one button");
  has(html, "--job test", "and its command");

  auto active = finishedRun(ckgit::CiRunStatus::Pending);
  active.started_epoch_seconds = active.finished_epoch_seconds = 0;
  ckgit::CiRunPage waiting;
  waiting.notice = "This commit was already waiting or running, so no second run was started. This is that run.";
  html = ckgit::renderCiRunDetail(project, active, waiting);
  lacks(html, "/rerun", "an active run is not repeated");
  has(html, "role=\"status\">This commit was already waiting", "why the reader is here");
  ckgit::setPageActions(std::nullopt);
}

// Behind a reverse proxy the buttons are off until the operator says that the
// proxy knows who is asking.
void testPublicActions() {
  const char* parent = std::getenv("TMPDIR");
  require(parent != nullptr && *parent != '\0', "TMPDIR must be explicitly selected");
  const auto file = std::filesystem::path(parent) / "ci-actions-server.ini";
  const auto load = [&](const std::string& line) {
    std::ofstream(file, std::ios::trunc) << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/c.sock\n" << line;
    return ckgit::loadServerConfig(file);
  };
  require(!load("").http_public_actions && !load("http_public_actions=false\n").http_public_actions, "off by default");
  const auto on = load("http_public_actions=true\n");
  require(on.http_public_actions && ckgit::renderServerConfig(on).find("\nhttp_public_actions=true\n") != std::string::npos,
          "the setting is read and echoed");
  bool refused = false;
  try {
    load("http_public_actions=yes\n");
  } catch (const std::exception&) {
    refused = true;
  }
  std::filesystem::remove(file);
  require(refused, "anything but true and false is a mistake");

  for (const bool allowed : {false, true}) {
    const ckgit::RequestGuard guard(ckgit::HttpHostPolicy({"git.example.org"}), allowed);
    ckgit::HttpRequest request;
    request.method = ckgit::HttpMethod::kPost;
    request.host = "git.example.org";
    request.origin = "https://git.example.org";
    request.fetch_site = "same-origin";
    const std::string form = "token=" + guard.formToken();
    for (const std::string address : {"/project/demo/ci/start", "/project/demo/ci/run-1/rerun", "/project/demo/ci/run-1/cancel"}) {
      const auto route = ckgit::parseHttpRoute(address);
      require(guard.admit(request, route, form).action == allowed, "public name: " + address);
      auto local = request;
      local.host = "127.0.0.1:8420";
      local.origin = "http://127.0.0.1:8420";
      require(guard.admit(local, route, form).action, "loopback: " + address);
      require(!guard.admit(local, route, "token=").action, "without the token: " + address);
      request.origin = "https://evil.example";
      require(!guard.admit(request, route, form).action, "another origin: " + address);
      request.origin = "https://git.example.org";
    }
  }
}

}  // namespace

void testCiActions() {
  testPublicActions();
  testRoutes();
  testStartPage();
  testRequestPage();
  testRunPage();
}
