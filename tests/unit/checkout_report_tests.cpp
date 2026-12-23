// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// What a device reports about its checkouts, the one reply that carries every
// project's refs, and the command line's suggestions and completions.

#include "ckgit/cli_help.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/ref_status.hpp"
#include "ckgit/text.hpp"
#include "ckgit/web_renderer.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("checkout reports: " + message);
}

void refuse(const std::string& response, const std::string& message) {
  try {
    static_cast<void>(ckgit::parseCheckoutRefsControlResponse(response));
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error("checkout reports: accepted " + message);
}

void testWorkToken() {
  ckgit::CheckoutWorkReport work;
  require(work.empty() && ckgit::encodeCheckoutWork(work) == "c0.u0.s0.l0.d0.o0", "the token of a clean checkout");
  work.changed = 3;
  work.untracked = 1;
  work.unpublished = 2;
  work.operation = true;
  const auto token = ckgit::encodeCheckoutWork(work);
  require(token == "c3.u1.s0.l2.d0.o1" && ckgit::decodeCheckoutWork(token) == work, "a report survives its token");
  work.stashes = 5'000'000;
  require(ckgit::decodeCheckoutWork(ckgit::encodeCheckoutWork(work))->stashes == 999999, "counts are bounded");
  for (const auto* bad : {"", "c3", "c3.u1.s0.l2.d0", "c3.u1.s0.l2.d0.o0.x1", "u1.c3.s0.l2.d0.o0", "c03.u1.s0.l2.d0.o0",
                          "c-3.u1.s0.l2.d0.o0", "c1000000.u1.s0.l2.d0.o0", "c3.u1.s0.l2.d0.o2", "c3.u1.s0.l2.d0.o0 "}) {
    require(!ckgit::decodeCheckoutWork(bad).has_value(), std::string("refuses the token '") + bad + "'");
  }
  const auto path = ckgit::encodeCheckoutPath("work");
  require(ckgit::isValidControlOperation("report-checkout", {"alpha", path, token}), "the operation takes a report");
  require(!ckgit::isValidControlOperation("report-checkout", {"alpha", path}), "a report is required");
  require(!ckgit::isValidControlOperation("report-checkout", {"alpha", path, "c3"}), "a damaged report is refused");
  require(!ckgit::isValidControlOperation("checkout-refs", {"alpha"}), "checkout-refs takes no argument");
}

void testCheckoutRefsResponse() {
  const std::string id(40, 'a');
  const std::string other(40, 'b');
  const auto path = ckgit::encodeCheckoutPath("/work/alpha");
  const std::string good = "ok 1000 1.2.3+gabc 3\n"
                           "checkout alpha " + path + " 900 c1.u0.s0.l0.d0.o0 2\n"
                           "refs/heads/main " + id + "\nrefs/tags/v1 " + other + "\n"
                           "checkout beta " + path + " 800 - -\n"
                           "checkout gamma " + path + " 700 - gone\n";
  const auto report = ckgit::parseCheckoutRefsControlResponse(good);
  require(report.server_epoch_seconds == 1000 && report.server_version == "1.2.3+gabc" && report.checkouts.size() == 3,
          "the header names time, version, and count");
  const auto& alpha = report.checkouts[0];
  require(alpha.project_name == "alpha" && alpha.reported_path == "/work/alpha" && alpha.last_seen_epoch_seconds == 900 &&
              alpha.work.has_value() && alpha.work->changed == 1 && alpha.hosted && alpha.refs->size() == 2 &&
              alpha.refs->at(1).name == "refs/tags/v1" && alpha.refs->at(1).object_id == other,
          "a complete record");
  require(report.checkouts[1].hosted && !report.checkouts[1].refs.has_value() && !report.checkouts[1].work.has_value(),
          "refs that did not fit are absent, not empty");
  require(!report.checkouts[2].hosted, "a project that is gone is said to be gone");
  refuse("", "an empty reply");
  refuse(good.substr(0, good.size() - 1), "a reply without its last line break");
  refuse("ok 1000 1.2.3 1\n", "fewer records than announced");
  refuse(good + "checkout delta " + path + " 700 - gone\n", "more records than announced");
  refuse("ok 1000 1.2.3 2\ncheckout a " + path + " 1 - 0\ncheckout a " + path + " 1 - 0\n", "a project twice");
  refuse("ok 1000 1.2.3 1\ncheckout ../a " + path + " 1 - 0\n", "an unsafe project name");
  refuse("ok 1000 1.2.3 1\ncheckout a zz 1 - 0\n", "an unsafe path");
  refuse("ok 1000 1.2.3 1\ncheckout a " + path + " 1 c9 0\n", "a damaged work report");
  refuse("ok 1000 1.2.3 1\ncheckout a " + path + " 1 - 2\nrefs/heads/main " + id + "\n", "fewer refs than announced");
  refuse("ok 1000 1.2.3 1\ncheckout a " + path + " 1 - 1\nrefs/remotes/x " + id + "\n", "a ref of another kind");
  refuse("ok 1000 1.2.3 1\ncheckout a " + path + " 1 - 2\nrefs/heads/m " + id + "\nrefs/heads/m " + id + "\n", "a ref twice");
}

void testStoredReports() {
  const char* temporary = std::getenv("TMPDIR");
  require(temporary != nullptr && *temporary != '\0', "TMPDIR must be explicitly selected");
  auto pattern = (std::filesystem::path(temporary) / "ckgit-reports-XXXXXX").string();
  require(mkdtemp(pattern.data()) != nullptr, "could not create a fixture");
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  } cleanup{pattern};
  const auto state = std::filesystem::path(pattern) / "state";
  std::filesystem::create_directory(state);
  std::filesystem::permissions(state, std::filesystem::perms::owner_all);
  const auto path = ckgit::encodeCheckoutPath("/work/alpha");
  ckgit::CheckoutWorkReport work;
  work.changed = 4;
  require(ckgit::registerCheckout(state, "alpha", "mac", path, false, work), "a first registration is new");
  require(!ckgit::registerCheckout(state, "alpha", "mac", path, false, work), "a repeated one is not");
  auto stored = ckgit::loadCheckoutMetadata(state, "alpha");
  require(stored.size() == 1 && stored[0].work == work, "the report is stored with the registration");
  require(ckgit::loadClientCheckouts(state, "mac").at(0).work == work, "and returned to its device");

  // An older client registers without a report; the last one would be stale.
  ckgit::registerCheckout(state, "alpha", "mac", path);
  require(!ckgit::loadCheckoutMetadata(state, "alpha").at(0).work.has_value(), "an old report does not outlive it");

  // A damaged report must not take the registration down with it.
  ckgit::registerCheckout(state, "alpha", "mac", path, false, work);
  std::filesystem::path file;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(state)) {
    if (entry.path().extension() == ".work") file = entry.path();
  }
  require(!file.empty(), "a report has its own file");
  std::ofstream(file, std::ios::trunc) << "schema_version=1\nwork=c4.u\n";
  stored = ckgit::loadCheckoutMetadata(state, "alpha");
  require(stored.size() == 1 && stored[0].reported_path == "/work/alpha" && !stored[0].work.has_value(),
          "a damaged report is ignored");
  require(!ckgit::registerCheckout(state, "alpha", "mac", path, false, work) &&
              ckgit::loadCheckoutMetadata(state, "alpha").at(0).work == work,
          "and replaced by the next one");
  require(ckgit::forgetCheckout(state, "alpha", "mac") && !std::filesystem::exists(file), "forgetting removes the report");
}

void testDashboard() {
  ckgit::ProjectSummary project{"alpha", "main", true, 1, 0, 0, {}, {}};
  project.checkouts.push_back(ckgit::CheckoutMetadata{"mac", "work", 1700000000});
  require(ckgit::renderProjectDetail(project).find("only there:") == std::string::npos, "nothing is said without a report");
  ckgit::CheckoutWorkReport work;
  project.checkouts[0].work = work;
  require(ckgit::renderProjectDetail(project).find("only there:") == std::string::npos, "nor about a clean checkout");
  work.changed = 2;
  work.untracked = 1;
  work.unpublished = 1;
  project.checkouts[0].work = work;
  require(ckgit::renderProjectDetail(project).find("only there: 2 changed files, 1 untracked file, 1 unpublished branch or tag") !=
              std::string::npos,
          "work that exists on one device only is shown");
}

void testSuggestions() {
  const std::vector<std::string> words{"status", "sync", "scan", "setup", "publish", "projects", "log", "list"};
  require(ckgit::closestMatch("statsu", words) == "status", "swapped letters");
  require(ckgit::closestMatch("logs", words) == "log", "one letter too many");
  require(ckgit::closestMatch("publsh", words) == "publish", "a missing letter");
  require(ckgit::closestMatch("proj", words) == "projects", "an abbreviation");
  require(ckgit::closestMatch("s", words).empty() && ckgit::closestMatch("zzzzzz", words).empty(), "no guess from nothing");
  require(ckgit::closestMatch("ca", {"cb", "cd"}).empty(), "no guess between equals");

  const auto error = [](const std::vector<std::string>& arguments) {
    const auto result = ckgit::prepareClientInvocation(arguments);
    require(result.exit_code == 2, "an unknown word stays a usage error");
    return result.standard_error;
  };
  const auto suggests = [&](const std::vector<std::string>& arguments, const std::string& expected) {
    const auto text = error(arguments);
    require(text.find("did you mean '" + expected + "'?") != std::string::npos, "expected '" + expected + "' in: " + text);
  };
  suggests({"statsu"}, "ckgit status");
  suggests({"push"}, "ckgit sync");
  suggests({"pull"}, "ckgit update");
  suggests({"ci", "logs"}, "ckgit ci log");
  suggests({"logs"}, "ckgit ci log");
  suggests({"watch"}, "ckgit ci watch");
  suggests({"checkout", "lst"}, "ckgit checkout list");
  suggests({"help", "statsu"}, "ckgit status");
  suggests({"sync", "--dryrun"}, "--dry-run");
  suggests({"--verison"}, "--version");
  require(error({"frobnicate"}).find("did you mean") == std::string::npos, "nothing close, nothing suggested");
}

void testCompletionRequests() {
  using Kind = ckgit::CompletionRequest::Kind;
  const auto kind = [](const std::vector<std::string>& words) { return ckgit::completionRequest(words).kind; };
  require(kind({}) == Kind::kNone && kind({"--prefix=x"}) == Kind::kNone, "nothing typed yet");
  require(kind({"--prefix=al", "clone"}) == Kind::kProjects && ckgit::completionRequest({"--prefix=al", "clone"}).prefix == "al",
          "a project argument");
  require(kind({"clone", "alpha"}) == Kind::kNone, "a destination folder is not a name");
  require(kind({"create"}) == Kind::kNone && kind({"publish", "--name"}) == Kind::kNone, "a new name cannot be completed");
  require(kind({"update", "--project"}) == Kind::kProjects, "a project option");
  require(kind({"fetch", "--branch"}) == Kind::kBranches && kind({"default-branch"}) == Kind::kBranches, "branches");
  require(kind({"ci", "log"}) == Kind::kRuns && kind({"open", "--run"}) == Kind::kRuns, "runs");
  const auto job = ckgit::completionRequest({"ci", "log", "--config", "c.ini", "--project", "alpha", "RUN", "--job"});
  require(job.kind == Kind::kJobs && job.run == "RUN" && job.project == "alpha" && job.config_path == "c.ini",
          "a job is one of its run");
  require(kind({"nonsense", "--project"}) == Kind::kNone, "an unknown command");
}

}  // namespace

void testCheckoutReports() {
  testWorkToken();
  testCheckoutRefsResponse();
  testStoredReports();
  testDashboard();
  testSuggestions();
  testCompletionRequests();
}
