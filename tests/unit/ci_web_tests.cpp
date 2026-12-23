// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_store.hpp"
#include "ckgit/http_router.hpp"
#include "ckgit/project_summary.hpp"
#include "ckgit/web_renderer.hpp"

#include <cstdint>
#include <ctime>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci web: " + message);
}

void testRoutes() {
  const auto list = ckgit::parseHttpRoute("/project/demo/ci");
  require(list.kind == ckgit::RouteKind::kCiRuns && list.project == "demo", "the CI list route parses");
  const auto run = ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd");
  require(run.kind == ckgit::RouteKind::kCiRun && run.project == "demo" &&
              run.run_id == "00000000000000000001-abcdabcd",
          "the live run status route parses");
  const auto cancel = ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/cancel");
  require(cancel.kind == ckgit::RouteKind::kCiCancel && cancel.project == "demo" &&
              cancel.run_id == "00000000000000000001-abcdabcd",
          "the cancel route parses");
  const auto stream = ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/2.stream");
  require(stream.kind == ckgit::RouteKind::kCiLogStream && stream.project == "demo" &&
              stream.run_id == "00000000000000000001-abcdabcd" && stream.step == 2,
          "the log stream (SSE) route parses");
  require(ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/cancel/x").kind ==
              ckgit::RouteKind::kNotFound,
          "a route past cancel is rejected");

  const auto log = ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/2.log");
  require(log.kind == ckgit::RouteKind::kCiLog && log.project == "demo" &&
              log.run_id == "00000000000000000001-abcdabcd" && log.step == 2,
          "the CI log route parses run id and step");

  require(ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/2.txt").kind ==
              ckgit::RouteKind::kNotFound,
          "a non-.log tail is rejected");
  require(ckgit::parseHttpRoute("/project/demo/ci/../secret/0.log").kind == ckgit::RouteKind::kNotFound,
          "a traversal run id is rejected");
  require(ckgit::parseHttpRoute("/project/demo/ci/run/x.log").kind == ckgit::RouteKind::kNotFound,
          "a non-numeric step is rejected");

  const auto artifact = ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/artifacts/bundle");
  require(artifact.kind == ckgit::RouteKind::kCiArtifact && artifact.project == "demo" &&
              artifact.run_id == "00000000000000000001-abcdabcd" && artifact.path == "bundle",
          "the CI artifact route parses the run id and name");
  require(ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/artifacts/../x").kind ==
              ckgit::RouteKind::kNotFound,
          "a slashed traversal artifact name is rejected");
  require(ckgit::parseHttpRoute("/project/demo/ci/00000000000000000001-abcdabcd/artifacts/").kind ==
              ckgit::RouteKind::kNotFound,
          "an empty artifact name is rejected");
}

void testRender() {
  ckgit::ProjectSummary empty;
  empty.name = "demo";
  require(ckgit::renderCiRuns(empty).find("No CI runs") != std::string::npos, "empty state renders");

  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::CiRunRecord run;
  run.run_id = "00000000000000000001-abcdabcd";
  run.project_name = "demo";
  run.ref = "refs/heads/main";
  run.commit_id = std::string(40, 'a');
  run.status = ckgit::CiRunStatus::Failure;
  run.detail = "step 'tests' failed";
  run.steps.push_back({"build", 0, false, false});
  run.steps.push_back({"tests", 2, false, true});
  ckgit::CiArtifactRecord artifact;
  artifact.name = "bundle";
  artifact.bytes = 2048;
  artifact.expires_epoch_seconds = 2000;
  run.artifacts.push_back(artifact);
  project.ci_runs.push_back(run);
  const std::string html = ckgit::renderCiRuns(project);
  require(html.find("failure") != std::string::npos, "shows the run status");
  require(html.find("main") != std::string::npos, "shows the branch");
  require(html.find("/project/demo/ci/00000000000000000001-abcdabcd/1.log") != std::string::npos,
          "links each step to its log");
  require(html.find("\xe2\x86\x92") != std::string::npos, "separates steps with an arrow");
  require(html.find("step &#39;tests&#39; failed") == std::string::npos,
          "the redundant per-run detail line is omitted from the list (it is on the run's own page)");
  require(html.find("/project/demo/ci/00000000000000000001-abcdabcd/artifacts/bundle") != std::string::npos,
          "links the artifact bundle for download");
  require(html.find("bundle.tar") != std::string::npos, "shows the artifact filename");

  ckgit::ProjectSummary hostile;
  hostile.name = "demo";
  ckgit::CiRunRecord evil;
  evil.run_id = "00000000000000000002-abcdabcd";
  evil.project_name = "demo";
  evil.commit_id = std::string(40, 'b');
  evil.status = ckgit::CiRunStatus::Error;
  evil.detail = "<script>alert(1)</script>";
  evil.steps.push_back({"<img src=x>", 1, false, false});
  hostile.ci_runs.push_back(evil);
  const std::string escaped = ckgit::renderCiRuns(hostile);
  require(escaped.find("<script>") == std::string::npos && escaped.find("<img src=x>") == std::string::npos,
          "run detail and step names are HTML-escaped");
}

void testReleaseRoutes() {
  require(ckgit::parseHttpRoute("/project/demo/releases").kind == ckgit::RouteKind::kReleases,
          "the releases list route parses");
  const auto asset = ckgit::parseHttpRoute("/project/demo/releases/v1.0.0/app");
  require(asset.kind == ckgit::RouteKind::kReleaseAsset && asset.project == "demo" &&
              asset.run_id == "v1.0.0" && asset.path == "app",
          "the release asset route parses the tag and name");
  require(ckgit::parseHttpRoute("/project/demo/releases/../secret/app").kind == ckgit::RouteKind::kNotFound,
          "a traversal tag is rejected");
  require(ckgit::parseHttpRoute("/project/demo/releases/v1/a/b").kind == ckgit::RouteKind::kNotFound,
          "a slashed asset name is rejected");
}

void testReleaseRender() {
  ckgit::ProjectSummary empty;
  empty.name = "demo";
  require(ckgit::renderReleases(empty).find("No releases") != std::string::npos, "empty state renders");

  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::CiReleaseRecord release;
  release.tag = "v1.0.0";
  release.commit_id = std::string(40, 'a');
  release.created_epoch_seconds = 1700000000;
  release.notes = "<b>notes</b>";
  ckgit::CiArtifactRecord asset;
  asset.name = "app";
  asset.bytes = 2048;
  asset.sha256 = std::string(64, 'a');
  release.assets.push_back(asset);
  project.releases.push_back(release);
  const std::string html = ckgit::renderReleases(project);
  require(html.find("v1.0.0") != std::string::npos, "shows the tag");
  require(html.find("/project/demo/releases/v1.0.0/app") != std::string::npos, "links the asset download");
  require(html.find("app.tar") != std::string::npos, "shows the asset filename");
  const auto heading = html.find("<h2><a href=\"") + 13;
  const auto files = ckgit::parseHttpRoute(html.substr(heading, html.find('"', heading) - heading));
  require(files.kind == ckgit::RouteKind::kTree && files.project == "demo" && files.ref == "tags/v1.0.0",
          "the heading leads to the files of the tag");
  require(html.find("<b>notes</b>") == std::string::npos && html.find("&lt;b&gt;notes&lt;/b&gt;") != std::string::npos,
          "release notes are HTML-escaped");
}

}  // namespace

void testRunDetailAndDisplay() {
  const std::uint64_t now = static_cast<std::uint64_t>(std::time(nullptr));

  ckgit::CiRunRecord done;
  done.run_id = "00000000000000000001-abcdabcd";
  done.project_name = "demo";
  done.ref = "refs/heads/main";
  done.commit_id = std::string(40, 'a');
  done.status = ckgit::CiRunStatus::Success;
  done.started_epoch_seconds = 1700000000;
  done.finished_epoch_seconds = 1700000000 + 200;  // 3:20
  const auto done_display = ckgit::ciRunDisplay(done);
  require(!done_display.active, "a finished run is not active");
  require(ckgit::ciRunTiming(done_display) == "3:20 min", "finished timing renders as M:SS min");

  ckgit::CiRunRecord live;
  live.run_id = "00000000000000000002-abcdabcd";
  live.project_name = "demo";
  live.ref = "refs/heads/main";
  live.commit_id = std::string(40, 'b');
  live.status = ckgit::CiRunStatus::Running;
  live.started_epoch_seconds = now - 5;
  live.heartbeat_epoch_seconds = now;
  const auto live_display = ckgit::ciRunDisplay(live);
  require(live_display.active && live_display.name == "running", "a fresh running run is active");

  ckgit::CiRunRecord stale = live;
  stale.started_epoch_seconds = now - (ckgit::kCiRunStaleSeconds + 60);
  stale.heartbeat_epoch_seconds = now - (ckgit::kCiRunStaleSeconds + 30);
  const auto stale_display = ckgit::ciRunDisplay(stale);
  require(!stale_display.active && stale_display.name == "interrupted",
          "a running run with a dead heartbeat is interrupted, not live");

  // An explicit clock decides staleness, so the CLI can judge a run with the
  // server's time: the same record is live at its heartbeat and interrupted
  // once that clock passes the staleness bound.
  ckgit::CiRunRecord pinned = live;
  pinned.started_epoch_seconds = 1700000000;
  pinned.heartbeat_epoch_seconds = 1700000030;
  const auto pinned_live = ckgit::ciRunDisplayAt(pinned, 1700000030 + ckgit::kCiRunStaleSeconds);
  require(pinned_live.active && pinned_live.seconds == 30 + ckgit::kCiRunStaleSeconds,
          "a run is live up to the staleness bound on the given clock");
  const auto pinned_stale = ckgit::ciRunDisplayAt(pinned, 1700000031 + ckgit::kCiRunStaleSeconds);
  require(!pinned_stale.active && pinned_stale.name == "interrupted" && pinned_stale.seconds == 30,
          "a run is interrupted past the staleness bound on the given clock");
  require(ckgit::relativeTimeAt(1700000000, 1700000000 + 7200) == "2 hours ago" &&
              ckgit::relativeTimeAt(1700000100, 1700000000) == "in the future",
          "relative times can be measured against an explicit clock");

  require(ckgit::ciAnyActiveRun({done, live}), "ciAnyActiveRun sees a live run");
  require(!ckgit::ciAnyActiveRun({done, stale}), "ciAnyActiveRun ignores interrupted runs");

  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::setPageActions(std::nullopt);
  require(ckgit::renderCiRunDetail(project, live).find("method=\"post\"") == std::string::npos,
          "a reader who may not act is offered no cancel form");
  ckgit::setPageActions("form-token");
  ckgit::CiRunPage live_page;
  live_page.live_log = "integ-live-output";
  live_page.nonce = "test-nonce";
  const std::string detail = ckgit::renderCiRunDetail(project, live, live_page);
  require(detail.find("/project/demo/ci/00000000000000000002-abcdabcd/cancel") != std::string::npos,
          "the live run page posts to the cancel endpoint");
  require(detail.find("method=\"post\"") != std::string::npos, "cancel is a POST form");
  require(detail.find("name=\"token\" value=\"form-token\"") != std::string::npos, "the cancel form carries the token");
  require(detail.find("ckgit ci cancel 00000000000000000002-abcdabcd --project demo") != std::string::npos,
          "the live run page shows the client's cancel command");
  require(detail.find("integ-live-output") != std::string::npos,
          "the live run page shows the running step's output");
  require(detail.find("script nonce=\"test-nonce\"") != std::string::npos,
          "the live run page carries the nonce'd follow script");
  require(detail.find("00000000000000000002-abcdabcd/0.stream") != std::string::npos,
          "the follow script targets the running step's SSE endpoint");

  const std::string done_detail = ckgit::renderCiRunDetail(project, done);
  require(done_detail.find("/cancel") == std::string::npos, "a finished run offers no cancel");
  require(done_detail.find("3:20 min") != std::string::npos, "a finished run shows its total duration");
}

void testPendingRunRender() {
  ckgit::CiRunRecord pending;
  pending.run_id = "00000000000000000003-abcdabcd";
  pending.project_name = "demo";
  pending.ref = "refs/heads/main";
  pending.commit_id = std::string(40, 'c');
  pending.status = ckgit::CiRunStatus::Pending;
  const auto display = ckgit::ciRunDisplay(pending);
  require(display.active && display.name == "pending", "a queued run is active and named pending");
  require(ckgit::ciRunTiming(display).empty(), "a queued run shows no elapsed/duration timing");

  ckgit::ProjectSummary project;
  project.name = "demo";
  project.ci_runs.push_back(pending);
  const std::string list = ckgit::renderCiRuns(project);
  require(list.find("pending") != std::string::npos, "the run list shows a queued job as pending");
  require(list.find("/project/demo/ci/00000000000000000003-abcdabcd") != std::string::npos,
          "the queued job links to its (already existing) run page");

  const std::string detail = ckgit::renderCiRunDetail(project, pending);
  require(detail.find("/project/demo/ci/00000000000000000003-abcdabcd/cancel") != std::string::npos,
          "a queued run can be cancelled the same way a running one can");
  require(detail.find("Queued") != std::string::npos, "a queued run explains that it is waiting for a runner");
  require(detail.find("Live output") == std::string::npos,
          "a queued run has nothing to stream yet, so no live-output section renders");
}

void testLogView() {
  ckgit::ProjectSummary project;
  project.name = "demo";
  const std::string html =
      ckgit::renderCiLogView(project, "00000000000000000001-abcdabcd", 0, "line one\nline two", "abc123deadbeefnonce00000");
  require(html.find("line one") != std::string::npos && html.find("line two") != std::string::npos,
          "the static log is present without JavaScript");
  require(html.find("id=\"ci-follow-btn\"") != std::string::npos, "renders the follow button");
  require(html.find("data-stream=\"/project/demo/ci/00000000000000000001-abcdabcd/0.stream\"") != std::string::npos,
          "wires the SSE endpoint via a data attribute");
  require(html.find("<script nonce=\"abc123deadbeefnonce00000\">") != std::string::npos,
          "the follow script carries the CSP nonce");
  require(html.find("EventSource") != std::string::npos, "the follow script uses Server-Sent Events");
}

void testDistributedJobDetail() {
  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::CiRunRecord parent;
  parent.run_id = "00000000001727000000-abcd1234";
  parent.status = ckgit::CiRunStatus::Pending;
  const std::vector<ckgit::CiWorkflowJobSummary> jobs{
    {"windows", "00000000001727000001-abcd1234", ckgit::CiRunStatus::Pending, {"", 2}, {"windows", "x64"}}};
  ckgit::CiRunPage page;
  page.jobs = jobs;
  page.live_log = "not a parent log";
  page.nonce = "nonce";
  auto html = ckgit::renderCiRunDetail(project, parent, page);
  require(html.find("<h2>Jobs</h2>") != std::string::npos && html.find("windows,x64") != std::string::npos &&
      html.find("waiting for a runner") != std::string::npos && html.find("<td>2</td>") != std::string::npos,
      "workflow displays child placement and attempt");
  require(html.find("<h2>Steps</h2>") == std::string::npos && html.find("not a parent log") == std::string::npos,
      "parent never pretends to execute a step");
  ckgit::CiRunPage hostile;
  hostile.jobs = jobs;
  hostile.jobs[0].name = "<script>";
  html = ckgit::renderCiRunDetail(project, parent, hostile);
  require(html.find("&lt;script&gt;") != std::string::npos && html.find("<script>") == std::string::npos,
      "job names are escaped");
  auto child = parent;
  child.run_id = jobs[0].run_id; child.parent_run_id = parent.run_id; child.workflow_job = "windows";
  html = ckgit::renderCiRunDetail(project, child);
  require(html.find("run " + parent.run_id) != std::string::npos, "child links to its workflow");
}

ckgit::CiWait waitFor(const std::string& text) {
  ckgit::CiWait wait;
  wait.kind = ckgit::CiWaitKind::kNoRunner;
  wait.text = text;
  return wait;
}

void testRunsComeFirst() {
  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::CiRunRecord run;
  run.run_id = "00000000001727000000-abcd1234";
  run.ref = "refs/heads/main";
  run.commit_id = std::string(40, 'a');
  run.status = ckgit::CiRunStatus::Pending;
  run.queued_epoch_seconds = 1700000000;
  project.ci_runs.push_back(run);
  std::map<std::string, ckgit::CiRunRow> rows;
  rows[run.run_id].jobs = {
      {"linux", "00000000001727000001-abcd1234", ckgit::CiRunStatus::Success, {"primary", 1}, {}},
      {"windows", "00000000001727000002-abcd1234", ckgit::CiRunStatus::Pending, {"", 1}, {"windows"}}};
  rows[run.run_id].waiting = "windows: no registered runner has the labels <windows>";
  auto html = ckgit::renderCiRuns(project, rows);
  require(html.find("ependenc") == std::string::npos, "a project without dependency requests does not mention them");
  require(html.find("/project/demo/ci/00000000001727000002-abcd1234\">windows</a>") != std::string::npos &&
              html.find("(success)") != std::string::npos,
          "a workflow's row shows each job with its state");
  require(html.find("no registered runner has the labels &lt;windows&gt;") != std::string::npos,
          "a waiting run says why, escaped");
  require(html.find("queued <span") != std::string::npos, "a run that has not started shows since when it is queued");
  require(html.find("class=\"ci-run-ref\">main</td>") != std::string::npos, "the branch has a cell that does not break");

  ckgit::CiDependencyRequest request;
  request.lock.sha256 = std::string(64, 'a');
  project.dependency_requests.push_back(request);
  html = ckgit::renderCiRuns(project, rows);
  require(html.find("<table class=\"ci-runs\">") < html.find("Dependency requests"), "the runs come before them");
}

void testFailedRunPage() {
  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::CiRunRecord run;
  run.run_id = "00000000001727000000-abcd1234";
  run.status = ckgit::CiRunStatus::Failure;
  run.commit_id = std::string(40, 'a');
  ckgit::CiRunPage page;
  ckgit::CiFailure failure;
  failure.run_id = "00000000001727000002-abcd1234";
  failure.job = "windows";
  failure.step = 3;
  failure.step_name = "unit <tests>";
  failure.exit_code = 9;
  failure.log_tail = "expected <1>\n";
  page.failures.push_back(failure);
  auto html = ckgit::renderCiRunDetail(project, run, page);
  const auto section = html.find("<section class=\"ci-fault\">");
  require(section != std::string::npos && section < html.find("<dl class"), "the failure comes first");
  require(html.find(">windows</a> failed in step <a href=\"/project/demo/ci/00000000001727000002-abcd1234/3.log\">"
                    "unit &lt;tests&gt;</a>") != std::string::npos,
          "it names the job and the step");
  require(html.find("exit 9") != std::string::npos && html.find("expected &lt;1&gt;") != std::string::npos &&
              html.find("open the full log") != std::string::npos,
          "it shows the end of the log and links the rest");
  require(html.find("<script") == std::string::npos, "it needs no script");

  page.failures.front().step.reset();
  page.failures.front().detail = "could not fetch <sister>";
  html = ckgit::renderCiRunDetail(project, run, page);
  require(html.find("could not be completed") != std::string::npos &&
              html.find("could not fetch &lt;sister&gt;") != std::string::npos,
          "a job that broke down outside of its steps shows its detail");
}

void testWaitingAndUnpublishedRunPage() {
  ckgit::ProjectSummary project;
  project.name = "demo";
  ckgit::CiRunRecord run;
  run.run_id = "00000000001727000000-abcd1234";
  run.commit_id = std::string(40, 'a');
  run.status = ckgit::CiRunStatus::Pending;
  ckgit::CiRunPage page;
  page.info.waits.push_back({run.run_id, "", 1700000000, {waitFor("no registered runner has the labels gpu")}});
  auto html = ckgit::renderCiRunDetail(project, run, page);
  require(html.find("Queued: no registered runner has the labels gpu.") != std::string::npos,
          "a waiting run says what it waits for");

  run.status = ckgit::CiRunStatus::Success;
  run.started_epoch_seconds = 1700000000;
  run.finished_epoch_seconds = 1700000100;
  page = {};
  page.info.publication = ckgit::CiPublicationState{};
  page.info.publication->attempts = 2;
  page.info.publication->error = "branch <gone>";
  page.info.publication->next_epoch_seconds = 1700000200;
  page.info.rerun_of = "00000000001726000000-abcd1234";
  page.info.linked = {{page.info.rerun_of, ckgit::CiRunStatus::Failure}};
  ckgit::setPageActions(std::nullopt);
  html = ckgit::renderCiRunDetail(project, run, page);
  require(html.find("Attempt 2 of 6 failed: branch &lt;gone&gt;") != std::string::npos,
          "a run whose results cannot be published says so and why");
  require(html.find("/cancel\"") == std::string::npos, "only a reader who may act can cancel it");
  ckgit::setPageActions("form-token");
  html = ckgit::renderCiRunDetail(project, run, page);
  ckgit::setPageActions(std::nullopt);
  require(html.find("/cancel\"") != std::string::npos, "and can still be cancelled");
  require(html.find("<dt>Repeats</dt><dd><a href=\"/project/demo/ci/00000000001726000000-abcd1234\">") !=
              std::string::npos,
          "a repeated run links to the original");
}

void testCiWeb() {
  testRunsComeFirst();
  testFailedRunPage();
  testWaitingAndUnpublishedRunPage();
  ckgit::ProjectSummary dependency_project;
  dependency_project.name = "demo";
  ckgit::CiDependencyRequest dependency_request;
  dependency_request.lock.sha256 = std::string(64, 'a');
  dependency_request.lock.platform = "windows";
  dependency_request.lock.architecture = "x64";
  dependency_request.lock.abi = "x64-windows";
  dependency_request.lock.packages.push_back({"<script>", "1", "registry", std::string(64, 'b'),
                                               std::string(64, 'c'), true, {}});
  dependency_project.dependency_requests.push_back(dependency_request);
  const auto dependency_html = ckgit::renderCiRuns(dependency_project);
  require(dependency_html.find("Dependency requests") != std::string::npos &&
              dependency_html.find("&lt;script&gt;") != std::string::npos &&
              dependency_html.find("<script>") == std::string::npos &&
              dependency_html.find("<form") == std::string::npos &&
              dependency_html.find("does not yet provision") != std::string::npos,
          "dependency reporting is escaped and read-only, without claiming enforcement");
  dependency_project.dependency_requests_truncated = true;
  require(ckgit::renderCiRuns(dependency_project).find("Additional requests are available") != std::string::npos,
          "bounded dependency list reports omitted requests");
  dependency_project.dependency_requests.clear();
  dependency_project.dependency_error = "Dependency review records are unavailable or invalid.";
  const auto invalid_html = ckgit::renderCiRuns(dependency_project);
  require(invalid_html.find("records are unavailable or invalid") != std::string::npos &&
              invalid_html.find("No dependency requests recorded") == std::string::npos,
          "corrupt review state is not presented as an empty request list");
  testDistributedJobDetail();
  testRoutes();
  testRender();
  testRunDetailAndDisplay();
  testPendingRunRender();
  testLogView();
  testReleaseRoutes();
  testReleaseRender();
}
