// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/metadata_store.hpp"
#include "ckgit/mirror.hpp"
#include "ckgit/mirror_push.hpp"
#include "ckgit/mirror_report.hpp"
#include "ckgit/mirror_service.hpp"
#include "ckgit/outbox.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/server_doctor.hpp"
#include "ckgit/temp_directory.hpp"
#include "ckgit/web_renderer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

namespace fs = std::filesystem;
using ckgit::MirrorRefState;
using ckgit::MirrorRelation;
using ckgit::MirrorProblem;
using ckgit::MirrorRefusal;
using ckgit::MirrorRunEnd;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("mirror: " + message);
}

template <typename Action>
std::string refusalOf(Action action) {
  try { action(); } catch (const std::exception& error) { return error.what(); }
  return {};
}

std::string readFile(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void writeFile(const fs::path& path, const std::string& content, mode_t mode = 0600) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output << content;
  output.close();
  require(static_cast<bool>(output) && ::chmod(path.c_str(), mode) == 0, "cannot write a test file");
}

// --- Addresses and names

void testAddresses() {
  const auto scp = ckgit::parseMirrorAddress("git@github.com:owner/project.git");
  require(scp.user == "git" && scp.host == "github.com" && scp.path == "owner/project.git" && !scp.port, "scp form");
  require(scp.text() == "git@github.com:owner/project.git" && scp.knownHostName() == "github.com", "scp form is kept");
  const auto url = ckgit::parseMirrorAddress("ssh://git@example.org:2222/srv/git/x.git");
  require(url.text() == "ssh://git@example.org:2222/srv/git/x.git" && url.port == 2222, "URL form");
  require(url.knownHostName() == "[example.org]:2222", "known_hosts name with a port");
  for (const std::string refused : {
           "", "github.com:owner/x.git", "https://github.com/owner/x.git", "http://h/x", "git://h/x", "file:///srv/x",
           "/srv/x.git", "../x.git", "ext::sh -c id", "git@h::x", "ssh://h/x", "ssh://git@h", "ssh://git@h:0/x",
           "ssh://git@h:70000/x", "ssh://git@h:22x/x", "ssh://git@-oProxyCommand=id/x", "-oProxyCommand=id@h:x",
           "git@-h:x", "git@h:-x", "git@h:a/-x", "git@h:../x", "git@h:a/../x", "git@h:a//x", "git@h:~root/x",
           "git@h:x y", "git@h:x;id", "git@h:$(id)", "git@h:`id`", "git@h:x'y", "git@h:x\"y", "git@h:x\ny", "git@h:",
           "git@h:/", "git@a..b:x", "git@.a:x", "git:secret@h:x", "ssh://git:secret@h/x", "git@[::1]:x", "git@h%h:x",
           "git@h:x\\y", "git@h:x*", "gi t@h:x"}) {
    require(!refusalOf([&] { static_cast<void>(ckgit::parseMirrorAddress(refused)); }).empty(), "accepted the address " + refused);
  }
  const auto same = [](const char* left, const char* right) {
    return ckgit::sameMirrorDestination(ckgit::parseMirrorAddress(left), ckgit::parseMirrorAddress(right));
  };
  require(same("git@GitHub.com:Owner/X.git", "ssh://git@github.com/owner/x"), "one repository in two spellings");
  require(same("git@h:x", "ssh://git@h:22/x.git/"), "the standard port");
  require(!same("git@h:x", "git@h:y") && !same("git@h:x", "ssh://git@h:23/x"), "different repositories");
}

void testPatterns() {
  using ckgit::mirrorPatternMatches;
  require(mirrorPatternMatches("main", "main") && !mirrorPatternMatches("main", "main2"), "a name matches itself only");
  require(mirrorPatternMatches("release/*", "release/1") && !mirrorPatternMatches("release/*", "release"), "a pattern");
  require(mirrorPatternMatches("*", "a/b") && mirrorPatternMatches("a*b*c", "a1b2b3c") && !mirrorPatternMatches("a*b*c", "a1c2b"), "stars");
  require(!mirrorPatternMatches("a*a*a*a*a*a*a*a*b", std::string(4000, 'a')), "no match in a long name ends soon");
  for (const auto* valid : {"main", "release/*", "*", "v*-fixes"}) require(ckgit::isValidMirrorBranchPattern(valid), valid);
  for (const auto* invalid : {"", "-x", "a..b", "a b", "a?", "[a]", "a^", "refs/../x", "a:b", "a.lock"})
    require(!ckgit::isValidMirrorBranchPattern(invalid), std::string("accepted the pattern ") + invalid);
}

void testRecords() {
  ckgit::MirrorConfig config;
  config.project = "demo";
  config.id = std::string(32, 'a');
  config.address = "git@github.com:o/demo.git";
  config.mode = ckgit::MirrorMode::kManual;
  config.branches = {"main", "release/*"};
  config.rewrite_branches = {"pages"};
  config.tags = false;
  config.created_epoch_seconds = 7;
  const auto text = ckgit::formatMirrorConfig(config);
  require(ckgit::formatMirrorConfig(ckgit::parseMirrorConfig(text, "demo")) == text, "the configuration is read as written");
  require(!refusalOf([&] { static_cast<void>(ckgit::parseMirrorConfig(text, "other")); }).empty(), "a record of another project");
  for (const auto& damage : {text.substr(0, text.size() - 3), text + "branch=zz\n", text + "new_field=1\n", text + "mode=push\n",
                             std::string("schema_version=2\n") + text.substr(17), std::string()})
    require(!refusalOf([&] { static_cast<void>(ckgit::parseMirrorConfig(damage, "demo")); }).empty(), "a damaged configuration is refused");

  ckgit::MirrorStatus status;
  status.last_check_epoch_seconds = 5;
  status.problem = MirrorProblem::kKeyRefused;
  status.problem_detail = "Permission denied\xC3\xA4";
  status.request_note = "note";
  ckgit::MirrorRefRecord record;
  record.ref = "refs/heads/main";
  record.state = MirrorRefState::kRefused;
  record.here = std::string(40, '1');
  record.refused = std::string(64, '2');
  record.refusal = MirrorRefusal::kLargeFile;
  record.detail = "too large";
  record.cover = ckgit::MirrorCover::kNowhere;
  record.raced = 3;
  status.refs.push_back(record);
  status.left_out = "1 branch";
  const auto status_text = ckgit::formatMirrorStatus(status);
  require(ckgit::formatMirrorStatus(ckgit::parseMirrorStatus(status_text)) == status_text, "the status is read as written");
  const auto read = ckgit::parseMirrorStatus(status_text);
  require(read.refs[0].cover == ckgit::MirrorCover::kNowhere && read.refs[0].raced == 3 && read.left_out == "1 branch", "with every field");

  ckgit::MirrorRequest request;
  request.id = std::string(32, 'b');
  request.approved["refs/heads/main"] = std::string(40, '3');
  request.replace = ckgit::MirrorRequest::Replace{"refs/tags/v1", std::string(40, '4'), ""};
  const auto request_text = ckgit::formatMirrorRequest(request);
  require(ckgit::formatMirrorRequest(ckgit::parseMirrorRequest(request_text)) == request_text, "the order is read as written");

  require(ckgit::mirrorPrintable("a\x1b[31m\tb\r\nc ") == "a [31m b c", "control characters are removed");
  require(ckgit::mirrorPrintable(std::string(400, 'x')).size() == 300, "long text is cut");
}

// --- Decisions

struct Plan {
  ckgit::MirrorConfig config;
  ckgit::MirrorStatus previous;
  ckgit::MirrorLocalRefs here;
  std::map<std::string, std::string> there;
  std::optional<ckgit::MirrorRequest> request;
  // Commits are letters in a line of history: a < b < c; x, y are elsewhere.
  std::map<std::string, std::set<std::string>> ancestors;

  Plan() {
    config.branches = {"main"};
    here.default_branch = "main";
    ancestors = {{"a", {"a"}}, {"b", {"a", "b"}}, {"c", {"a", "b", "c"}}, {"x", {"a", "x"}}, {"y", {"y"}}};
  }
  ckgit::MirrorPlan branches() const { return ckgit::planMirrorBranches(input(), history()); }
  ckgit::MirrorPlan tags(const std::vector<ckgit::MirrorRefRecord>& records) const {
    return ckgit::planMirrorTags(input(), history(), records);
  }
  ckgit::MirrorPlanInput input() const { return {config, previous, here, there, request ? &*request : nullptr, 100}; }
  ckgit::MirrorHistory history() const {
    return {[this](const std::string&, const std::string& ours, const std::string& theirs) {
              if (ours == theirs) return MirrorRelation::kSame;
              if (ancestors.at(ours).contains(theirs)) return MirrorRelation::kHereNewer;
              return ancestors.at(theirs).contains(ours) ? MirrorRelation::kThereNewer : MirrorRelation::kDiverged;
            },
            [this](const std::map<std::string, ckgit::MirrorTag>& tags, const std::vector<std::string>& commits) {
              std::set<std::string> result;
              for (const auto& [ref, tag] : tags) {
                for (const auto& commit : commits) if (ancestors.at(commit).contains(tag.commit)) result.insert(ref);
              }
              return result;
            }};
  }
  ckgit::MirrorRefRecord& remember(const std::string& ref, const std::string& pushed, MirrorRefState state = MirrorRefState::kInSync) {
    ckgit::MirrorRefRecord record;
    record.ref = ref;
    record.state = state;
    record.pushed = record.there = record.here = pushed;
    record.since_epoch_seconds = 50;
    previous.refs.push_back(record);
    there[ref] = pushed;
    return previous.refs.back();
  }
};

void testBranchPlan() {
  const std::string main = "refs/heads/main";
  {
    Plan plan;
    plan.here.branches = {{main, "b"}, {"refs/heads/private", "c"}};
    const auto result = plan.branches();
    require(result.pushes.size() == 1 && result.pushes[0].ref == main && result.pushes[0].object == "b" && !result.pushes[0].expected,
            "only the selected branch is pushed, without force");
    require(result.refs.size() == 1 && result.refs[0].state == MirrorRefState::kWaiting, "the other branch is not even recorded");
  }
  {
    Plan plan;
    plan.here.branches = {{main, "c"}};
    plan.there = {{main, "a"}};
    require(plan.branches().pushes.size() == 1, "new commits are pushed");
    plan.there = {{main, "c"}};
    auto same = plan.branches();
    require(same.pushes.empty() && same.refs[0].state == MirrorRefState::kInSync && same.refs[0].pushed == "c", "in sync");
  }
  {
    Plan plan;
    plan.here.branches = {{main, "b"}};
    plan.remember(main, "b");
    plan.there[main] = "c";
    auto ahead = plan.branches();
    require(ahead.pushes.empty() && ahead.refs[0].state == MirrorRefState::kDestinationAhead, "the destination is ahead");
    plan.there[main] = "x";
    plan.here.branches[main] = "c";
    auto diverged = plan.branches();
    require(diverged.pushes.empty() && diverged.refs[0].state == MirrorRefState::kDiverged && diverged.refs[0].there == "x" &&
                diverged.refs[0].here == "c", "a divergence names both commits");
    // Rewriting is allowed only over a value that came from here.
    plan.config.rewrite_branches = {"main"};
    require(plan.branches().pushes.empty(), "commits of others are never overwritten by the setting");
  }
  {
    Plan plan;
    plan.here.branches = {{main, "x"}};
    plan.remember(main, "c");
    auto rewritten = plan.branches();
    require(rewritten.pushes.empty() && rewritten.refs[0].state == MirrorRefState::kRewrittenHere, "a rewritten branch stops");
    plan.config.rewrite_branches = {"main"};
    auto allowed = plan.branches();
    require(allowed.pushes.size() == 1 && allowed.pushes[0].expected == "c", "an allowed rewrite expects the value mirrored last");
    // Taken back to an older commit: also a rewrite.
    plan.config.rewrite_branches.clear();
    plan.here.branches[main] = "a";
    require(plan.branches().refs[0].state == MirrorRefState::kRewrittenHere, "a branch set back");
    plan.request = ckgit::MirrorRequest{};
    plan.request->replace = ckgit::MirrorRequest::Replace{main, "c", "a"};
    auto ordered = plan.branches();
    require(ordered.pushes.size() == 1 && ordered.pushes[0].expected == "c" && ordered.pushes[0].object == "a", "a confirmed overwrite");
    plan.request->replace->there = "b";
    require(plan.branches().pushes.empty(), "an order for another value is void");
    plan.request->replace->there = "c";
    plan.request->replace->here = "b";
    require(plan.branches().pushes.empty(), "an order for another commit is void");
  }
  {
    Plan plan;
    plan.here.branches = {{main, "b"}};
    plan.remember(main, "b");
    plan.there.clear();
    auto gone = plan.branches();
    require(gone.pushes.empty() && gone.refs[0].state == MirrorRefState::kGoneThere, "a branch removed there is not put back");
    plan.request = ckgit::MirrorRequest{};
    plan.request->replace = ckgit::MirrorRequest::Replace{main, "", "b"};
    require(plan.branches().pushes.size() == 1, "... except by an order");
  }
  {
    Plan plan;
    plan.config.branches = {"main", "release/*"};
    plan.here.branches = {{main, "b"}};
    plan.remember("refs/heads/release/1", "a");
    auto deleted = plan.branches();
    require(deleted.pushes.size() == 1 && deleted.pushes[0].ref == main, "nothing is deleted there");
    require(deleted.refs[1].state == MirrorRefState::kGoneHere, "a branch deleted here is reported");
    plan.request = ckgit::MirrorRequest{};
    plan.request->replace = ckgit::MirrorRequest::Replace{"refs/heads/release/1", "a", ""};
    auto ordered = plan.branches();
    require(std::any_of(ordered.pushes.begin(), ordered.pushes.end(), [](const auto& push) {
              return push.ref == "refs/heads/release/1" && push.object.empty() && push.expected == "a";
            }), "a deletion is an order with the value seen there");
    // Made again here after the order: nobody confirmed to delete that.
    plan.here.branches["refs/heads/release/1"] = "b";
    const auto again = plan.branches();
    require(std::none_of(again.pushes.begin(), again.pushes.end(), [](const auto& push) { return push.object.empty(); }),
            "an order to delete is void when the branch exists here again");
  }
  {
    // The service ended between the push and the note about it.
    Plan plan;
    plan.here.branches = {{main, "x"}};
    plan.remember(main, "a").attempt = "c";
    plan.there[main] = "c";
    const auto result = plan.branches();
    require(result.refs[0].state == MirrorRefState::kRewrittenHere && result.refs[0].pushed == "c", "an attempt that arrived is our own work");
  }
  {
    Plan plan;
    plan.config.mode = ckgit::MirrorMode::kManual;
    plan.here.branches = {{main, "c"}};
    plan.there = {{main, "a"}};
    require(plan.branches().pushes.empty() && plan.branches().refs[0].state == MirrorRefState::kWaiting, "manual mode waits");
    plan.request = ckgit::MirrorRequest{};
    plan.request->approved = {{main, "b"}};
    const auto approved = plan.branches();
    require(approved.pushes.size() == 1 && approved.pushes[0].object == "b", "only the approved commit is pushed, not newer ones");
    plan.here.branches = {{main, "x"}};
    require(plan.branches().pushes.empty(), "an approved commit that was taken back stays here");
  }
  {
    Plan plan;
    plan.here.branches = {{main, "c"}};
    auto& record = plan.remember(main, "a", MirrorRefState::kRefused);
    record.here = record.refused = "c";
    record.refusal = MirrorRefusal::kLargeFile;
    const auto again = plan.branches();
    require(again.pushes.empty() && again.refs[0].state == MirrorRefState::kRefused && again.refs[0].since_epoch_seconds == 50,
            "a refused commit is not sent again");
    plan.previous.refs[0].refused = "b";
    require(plan.branches().pushes.size() == 1, "a new commit is tried");
  }
  {
    // Lost races count for one object at one value there.
    Plan plan;
    plan.here.branches = {{main, "c"}};
    auto& record = plan.remember(main, "a", MirrorRefState::kWaiting);
    record.here = "c";
    record.raced = 4;
    require(plan.branches().refs[0].raced == 4, "nothing changed: it goes on counting");
    plan.there[main] = "b";
    require(plan.branches().refs[0].raced == 0, "the destination did change");
    plan.there[main] = "a";
    plan.here.branches[main] = "b";
    require(plan.branches().refs[0].raced == 0, "another commit begins anew");
  }
  {
    // Git holds either feature or feature/x.
    Plan plan;
    plan.config.branches = {"main", "feature*"};
    plan.here.branches = {{main, "b"}, {"refs/heads/feature/x", "b"}};
    plan.remember("refs/heads/feature", "a");
    const auto pushes = [&](const std::string& ref) {
      const auto result = plan.branches();
      return std::count_if(result.pushes.begin(), result.pushes.end(), [&](const auto& push) { return push.ref == ref; });
    };
    const auto recordOf = [&](const std::string& ref) {
      for (const auto& record : plan.branches().refs) if (record.ref == ref) return record;
      throw std::runtime_error("mirror: no record of " + ref);
    };
    require(pushes("refs/heads/feature/x") == 0 && pushes(main) == 1, "a name that is taken there is not tried");
    require(recordOf("refs/heads/feature/x").state == MirrorRefState::kNameTaken && recordOf("refs/heads/feature/x").detail == "refs/heads/feature",
            "the ref in the way is named");
    plan.request = ckgit::MirrorRequest{};
    plan.request->replace = ckgit::MirrorRequest::Replace{"refs/heads/feature", "a", ""};
    const auto ordered = plan.branches();
    require(ordered.pushes.size() == 3 && ordered.pushes[0].object.empty() && ordered.pushes[1].ref == "refs/heads/feature/x",
            "the order that removes it makes room in the same run");
    plan.request.reset();
    plan.previous.refs.clear();
    plan.there = {{"refs/heads/feature/x/y", "a"}};
    require(pushes("refs/heads/feature/x") == 0 && recordOf("refs/heads/feature/x").detail == "refs/heads/feature/x/y", "a longer name is in the way too");
    plan.there = {{"refs/heads/feature/x-y", "a"}, {"refs/heads/feat", "a"}, {"refs/tags/feature", "a"}};
    require(pushes("refs/heads/feature/x") == 1, "a similar name is not");
  }
}

void testTagPlan() {
  const std::string main = "refs/heads/main";
  const auto synced = [&](const std::string& object, MirrorRefState state = MirrorRefState::kInSync) {
    ckgit::MirrorRefRecord record;
    record.ref = main;
    record.here = record.pushed = record.there = object;
    record.state = state;
    return std::vector{record};
  };
  Plan plan;
  plan.here.branches = {{main, "b"}, {"refs/heads/private", "c"}};
  plan.here.tags = {{"refs/tags/v1", {"t1", "a"}}, {"refs/tags/secret", {"c", "c"}}, {"refs/tags/blob", {"z", ""}}};
  const auto result = plan.tags(synced("b"));
  require(result.pushes.size() == 1 && result.pushes[0].ref == "refs/tags/v1" && result.pushes[0].object == "t1",
          "only a tag inside the mirrored branch is pushed");
  const auto state = [](const ckgit::MirrorPlan& tags, const std::string& ref) {
    for (const auto& record : tags.refs) if (record.ref == ref) return record.state;
    throw std::runtime_error("mirror: no record of " + ref);
  };
  require(state(result, "refs/tags/secret") == MirrorRefState::kHeldBack, "a tag with unpublished commits is held back");
  require(state(result, "refs/tags/blob") == MirrorRefState::kHeldBack, "a tag without a commit is held back");
  {
    // The branch did not get there: its tag must not carry the commits over.
    auto waiting = synced("a", MirrorRefState::kWaiting);
    waiting[0].here = "b";
    plan.here.tags["refs/tags/v2"] = {"b", "b"};
    const auto tags = plan.tags(waiting);
    require(state(tags, "refs/tags/v2") == MirrorRefState::kWaitingForBranch, "a tag waits for its branch");
    require(tags.pushes.size() == 1 && tags.pushes[0].ref == "refs/tags/v1", "a tag on published commits does not");
    // A rewritten branch publishes nothing new either.
    auto rewritten = synced("a", MirrorRefState::kRewrittenHere);
    rewritten[0].here = "x";
    plan.here.tags["refs/tags/v3"] = {"x", "x"};
    require(state(plan.tags(rewritten), "refs/tags/v3") == MirrorRefState::kWaitingForBranch, "a tag of a stopped branch waits");
    auto diverged = synced("a", MirrorRefState::kDiverged);
    diverged[0].here = "b";
    diverged[0].there = "x";
    require(plan.tags(diverged).pushes.empty(), "a diverged branch publishes no tags");
  }
  {
    Plan moved;
    moved.here.tags = {{"refs/tags/v1", {"b", "b"}}};
    moved.remember("refs/tags/v1", "a");
    auto tags = moved.tags(synced("b"));
    require(tags.pushes.empty() && tags.refs[0].state == MirrorRefState::kTagMovedHere, "a moved tag stops");
    moved.there["refs/tags/v1"] = "x";
    require(moved.tags(synced("b")).refs[0].state == MirrorRefState::kTagDiffers, "another tag of this name there");
    moved.there.clear();
    require(moved.tags(synced("b")).refs[0].state == MirrorRefState::kGoneThere, "a tag removed there is not put back");
    moved.here.tags.clear();
    moved.there["refs/tags/v1"] = "a";
    tags = moved.tags(synced("b"));
    require(tags.pushes.empty() && tags.refs[0].state == MirrorRefState::kGoneHere, "a tag removed here is not deleted there");
    moved.config.tags = false;
    require(moved.tags(synced("b")).refs.empty(), "tags can be left out");
  }
  {
    // An order replaces a tag. It does not publish what no branch published.
    using ckgit::MirrorCover;
    Plan ordered;
    ordered.remember("refs/tags/v1", "a");
    const auto order = [&](const std::string& object, const std::vector<ckgit::MirrorRefRecord>& branches) {
      ordered.here.tags = {{"refs/tags/v1", {object, object == "z" ? "" : object}}};
      ordered.request = ckgit::MirrorRequest{};
      ordered.request->replace = ckgit::MirrorRequest::Replace{"refs/tags/v1", "a", object};
      return ordered.tags(branches);
    };
    auto tags = order("b", synced("b"));
    require(tags.pushes.size() == 1 && tags.pushes[0].object == "b" && tags.pushes[0].expected == "a" && tags.refs[0].cover == MirrorCover::kThere,
            "a tag inside a published branch is replaced");
    tags = order("c", synced("b"));
    require(tags.pushes.empty() && tags.refs[0].state == MirrorRefState::kTagMovedHere && tags.refs[0].cover == MirrorCover::kNowhere,
            "a tag outside every mirrored branch is not");
    auto behind = synced("b", MirrorRefState::kWaiting);
    behind[0].here = "c";
    tags = order("c", behind);
    require(tags.pushes.empty() && tags.refs[0].cover == MirrorCover::kHere, "nor one whose branch did not get there");
    tags = order("z", synced("b"));
    require(tags.pushes.empty() && tags.refs[0].cover == MirrorCover::kNowhere, "nor one that names no commit");
    // The same for one that was removed there, or was never there.
    ordered.there.clear();
    ordered.here.tags = {{"refs/tags/v1", {"c", "c"}}};
    ordered.request->replace = ckgit::MirrorRequest::Replace{"refs/tags/v1", "", "c"};
    require(ordered.tags(synced("b")).pushes.empty() && ordered.tags(synced("b")).refs[0].state == MirrorRefState::kGoneThere, "nor one removed there");
    ordered.previous.refs.clear();
    require(ordered.tags(synced("b")).pushes.empty() && ordered.tags(synced("b")).refs[0].state == MirrorRefState::kHeldBack, "nor one held back");
    ordered.there = {{"refs/tags/v1/x", "a"}};
    ordered.request.reset();
    ordered.here.tags = {{"refs/tags/v1", {"b", "b"}}};
    require(ordered.tags(synced("b")).pushes.empty() && ordered.tags(synced("b")).refs[0].state == MirrorRefState::kNameTaken, "a taken name of a tag");
  }
}

void testMessages() {
  const auto problem = [](const char* text) { return ckgit::classifyMirrorFailure(text).problem; };
  const std::string tail = "fatal: Could not read from remote repository.\n\nPlease make sure you have the correct access rights\n";
  const auto with_tail = [&](const char* text) { return problem((text + tail).c_str()); };
  require(with_tail("git@github.com: Permission denied (publickey).\n") == MirrorProblem::kKeyRefused, "key refused");
  require(with_tail("ERROR: Repository not found.\n") == MirrorProblem::kRepositoryMissing, "repository missing");
  require(with_tail("fatal: '/x.git' does not appear to be a git repository\n") == MirrorProblem::kRepositoryMissing, "no repository");
  require(with_tail("ERROR: The key you are authenticating with has been marked as read only.\n") == MirrorProblem::kKeyReadOnly, "read-only key");
  require(with_tail("ERROR: This repository was archived so it is read-only.\n") == MirrorProblem::kRepositoryReadOnly, "archived");
  require(with_tail("@@@@@\r\n@    WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!     @\r\nHost key verification failed.\r\n") ==
              MirrorProblem::kHostKeyChanged, "changed host key");
  require(with_tail("No ED25519 host key is known for h and you have requested strict checking.\r\nHost key verification failed.\r\n") ==
              MirrorProblem::kHostKeyUnknown, "unknown host key");
  for (const auto* text : {"ssh: Could not resolve hostname h: nodename nor servname provided\n",
                           "ssh: connect to host h port 22: Connection refused\n", "ssh: connect to host h port 22: Operation timed out\n",
                           "Connection to h closed by remote host.\n", "client_loop: send disconnect: Broken pipe\n",
                           "kex_exchange_identification: read: Connection reset by peer\n", "Timeout, server h not responding.\n",
                           "fatal: the remote end hung up unexpectedly\n"})
    require(with_tail(text) == MirrorProblem::kNetwork, text);
  require(problem("something new\n") == MirrorProblem::kUnknown && problem("") == MirrorProblem::kUnknown, "unknown text");

  const auto report = ckgit::parseMirrorPushReport(
      "To github.com:o/x.git\n"
      "remote: error: Trace: 0123456789\n"
      "remote: error: See https://gh.io/lfs for more information.\n"
      "remote: error: File big.bin is 143.00 MB; this exceeds GitHub's file size limit of 100.00 MB\n"
      "remote: error: GH001: Large files detected. You may want to try Git Large File Storage.\n"
      " \t1:refs/heads/ok\t1234567..89abcde\n"
      "*\t1:refs/tags/new\t[new tag]\n"
      "!\t1:refs/heads/big\t[remote rejected] (pre-receive hook declined)\n"
      "!\t1:refs/heads/late\t[rejected] (fetch first)\n"
      "!\t1:refs/heads/lease\t[rejected] (stale info)\n"
      "Done\n");
  require(report.refs.size() == 5 && report.refs.at("refs/heads/ok").accepted && report.refs.at("refs/tags/new").accepted, "accepted refs");
  const auto& big = report.refs.at("refs/heads/big");
  require(!big.accepted && !big.raced && big.refusal == MirrorRefusal::kLargeFile && big.detail.find("143.00 MB") != std::string::npos,
          "the refusal names the file");
  require(report.refs.at("refs/heads/late").raced && report.refs.at("refs/heads/lease").raced, "a race is no refusal");
  const auto refusal = [](const std::string& lines, const std::string& reason) {
    return ckgit::parseMirrorPushReport(lines + "!\t1:refs/heads/m\t[remote rejected] (" + reason + ")\n").refs.at("refs/heads/m").refusal;
  };
  require(refusal("remote: error: GH013: Repository rule violations found for refs/heads/m.\nremote: - Push cannot contain secrets\n",
                  "push declined due to repository rule violations") == MirrorRefusal::kSecret, "push protection");
  require(refusal("remote: error: GH006: Protected branch update failed for refs/heads/m.\n", "protected branch hook declined") ==
              MirrorRefusal::kRule, "protected branch");
  require(refusal("remote: fatal: pack exceeds maximum allowed size (2.00 GiB)\n", "unpacker error") == MirrorRefusal::kTooMuchData, "too much");
  require(refusal("", "deny updating a hidden ref") == MirrorRefusal::kRule, "denied");
}

// --- Whole runs, with a program in place of ssh that runs the command here

class World {
 public:
  explicit World(const std::string& project = "demo") : project_(project) {
    root_ = fs::canonical(ckgit::createTempDirectory(fs::temp_directory_path(), "ckm-"));
    paths_ = {root_ / "repos", root_ / "state"};
    for (const auto& directory : {paths_.repo_root, paths_.state_root, root_ / "dest", root_ / "home"}) {
      fs::create_directories(directory);
      require(::chmod(directory.c_str(), 0700) == 0, "cannot prepare a test directory");
    }
    writeFile(root_ / "ssh", "#!/bin/sh\n"
              "# Stands in for ssh: notes its arguments and runs the command on this machine.\n"
              "here=$(dirname \"$0\")\n"
              "printf '%s\\n' \"$*\" >> \"$here/calls\"\n"
              "if [ -s \"$here/fail\" ]; then cat \"$here/fail\" >&2; exit 255; fi\n"
              "while [ $# -gt 0 ]; do case $1 in -F|-o|-p) shift 2;; -*) shift;; *) break;; esac; done\n"
              "shift\n"
              "if [ -s \"$here/before\" ]; then . \"$here/before\"; fi\n"
              "exec sh -c \"$*\"\n", 0700);
    addProject(project_);
    git({"init", "--quiet", "--bare", "--initial-branch=main", destination().string()});
    options_.ssh_program = (root_ / "ssh").string();
    options_.scratch_root = root_ / "scratch";
    fs::create_directories(options_.scratch_root);
  }
  ~World() {
    std::error_code ignored;
    fs::remove_all(root_, ignored);
  }
  World(const World&) = delete;
  World& operator=(const World&) = delete;

  std::string git(std::vector<std::string> arguments, bool may_fail = false) {
    arguments.insert(arguments.begin(), "git");
    ckgit::ProcessOptions options;
    options.timeout = std::chrono::minutes(2);
    options.environment = {{"HOME", (root_ / "home").string()}, {"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_AUTHOR_NAME", "A"},
                           {"GIT_AUTHOR_EMAIL", "author@example.org"}, {"GIT_COMMITTER_NAME", "C"},
                           {"GIT_COMMITTER_EMAIL", "committer@example.org"}, {"GIT_TERMINAL_PROMPT", "0"}};
    const auto result = ckgit::runProcess(arguments, options);
    if (result.exit_code != 0 && !may_fail) throw std::runtime_error("mirror test: git failed: " + result.output);
    auto output = result.output;
    while (!output.empty() && output.back() == '\n') output.pop_back();
    return output;
  }
  std::string work(std::vector<std::string> arguments, const std::string& project = {}) {
    arguments.insert(arguments.begin(), {"-C", (root_ / ("work-" + (project.empty() ? project_ : project))).string()});
    return git(std::move(arguments));
  }
  void addProject(const std::string& name) {
    static_cast<void>(ckgit::createBareRepository(paths_.repo_root, name, "main"));
    // The tests rewrite and delete on purpose.
    for (const auto* setting : {"receive.denyDeletes", "receive.denyNonFastForwards"})
      git({"--git-dir", repository(name).string(), "config", setting, "false"});
    git({"init", "--quiet", "--initial-branch=main", (root_ / ("work-" + name)).string()});
    work({"remote", "add", "origin", repository(name).string()}, name);
  }
  std::string commit(const std::string& message, const std::string& project = {}) {
    work({"commit", "--quiet", "--allow-empty", "-m", message}, project);
    return work({"rev-parse", "HEAD"}, project);
  }
  void push(const std::vector<std::string>& refs, const std::string& project = {}) {
    std::vector<std::string> arguments{"push", "--quiet", "--force", "origin"};
    arguments.insert(arguments.end(), refs.begin(), refs.end());
    work(arguments, project);
  }
  ckgit::MirrorConfig mirror(ckgit::MirrorConfig config = {}) {
    if (config.project.empty()) config.project = project_;
    if (config.address.empty()) config.address = address();
    if (config.branches.empty()) config.branches = {"main"};
    config = ckgit::createMirror(paths_, config, "example.invalid ssh-ed25519 AAAA\n");
    auto started = config;
    started.started = true;
    ckgit::updateMirror(paths_, config, started);
    return started;
  }
  ckgit::MirrorRunResult run(bool connect = true, const std::string& project = {}) {
    return ckgit::runMirror(paths_, project.empty() ? project_ : project, connect, options_);
  }
  ckgit::MirrorRunResult order(ckgit::MirrorRequest request = {}) {
    ckgit::saveMirrorRequest(paths_.state_root, project_, request);
    return run();
  }
  bool has(const fs::path& repository, const std::string& object) {
    return ckgit::runProcess({"git", "--git-dir", repository.string(), "cat-file", "-e", object}).exit_code == 0;
  }
  std::string there(const std::string& ref) {
    return git({"--git-dir", destination().string(), "rev-parse", "--quiet", "--verify", ref}, true);
  }
  MirrorRefState state(const std::string& ref) {
    const auto status = ckgit::loadMirrorStatus(paths_.state_root, project_);
    const auto* record = status.find(ref);
    require(record != nullptr, "no record of " + ref);
    return record->state;
  }
  // Does something here while the first connection for `command` is open: before
  // the answer when `release`, otherwise the connection stands still for a while.
  void during(const std::string& command, std::function<void()> action, bool release = true) {
    for (const auto* file : {"open", "go"}) fs::remove(root_ / file);
    writeFile(root_ / "before", "case \"$*\" in *" + command + "*) if [ ! -e \"$here/open\" ]; then : > \"$here/open\"; count=0\n"
              "while [ ! -e \"$here/go\" ] && [ $count -lt 100 ]; do sleep 0.1; count=$((count + 1)); done; fi;; esac\n");
    // Shared: every run has a copy of this function.
    options_.should_continue = [this, action = std::move(action), release, done = std::make_shared<bool>(false)] {
      if (!*done && fs::exists(root_ / "open")) {
        *done = true;
        action();
        if (release) writeFile(root_ / "go", "");
      }
      return true;
    };
  }
  // Runs as the service does: again at once while a run asks for it.
  ckgit::MirrorRunResult settle() {
    for (int count = 0;; ++count) {
      require(count < 6, "the runs come to an end");
      auto result = run();
      if (result.end != MirrorRunEnd::kContinue) return result;
    }
  }
  std::string address() const { return "ssh://git@example.invalid" + destination().string(); }
  fs::path destination() const { return root_ / "dest" / "demo.git"; }
  fs::path repository(const std::string& name) const { return paths_.repo_root / (name + ".git"); }
  const fs::path& root() const { return root_; }
  const ckgit::MirrorPaths& paths() const { return paths_; }
  ckgit::MirrorRunOptions& options() { return options_; }

 private:
  std::string project_;
  fs::path root_;
  ckgit::MirrorPaths paths_;
  ckgit::MirrorRunOptions options_;
};

void requireDone(const ckgit::MirrorRunResult& result, const std::string& what) {
  require(result.end == MirrorRunEnd::kDone && result.after.problem == MirrorProblem::kNone,
          what + ": " + result.reason + " / " + result.after.problem_detail);
}

void testFirstPushAndTags() {
  World world;
  const auto first = world.commit("first");
  world.work({"tag", "-a", "-m", "one", "v1"});
  const auto second = world.commit("second");
  world.work({"tag", "light"});
  world.work({"branch", "private"});
  world.work({"checkout", "--quiet", "private"});
  world.commit("not for the public");
  world.work({"tag", "secret"});
  world.work({"tag", "-a", "-m", "nested", "nested", "v1"});
  world.push({"main", "private", "--tags"});

  ckgit::MirrorConfig config;
  config.project = "demo";
  config.branches = {"main"};
  const auto preview = ckgit::previewMirror(world.paths(), config);
  require(preview.branches == std::vector<std::string>{"main"} && preview.commits == 2, "the preview counts what is selected");
  require(preview.tags == std::vector<std::string>{"light", "nested", "v1"} && preview.held_back == std::vector<std::string>{"secret"},
          "the preview names the tag that is held back");
  require(preview.oldest && preview.oldest->id == first && preview.newest && preview.newest->subject == "second", "the oldest and newest commit");
  require(preview.mail_addresses == std::vector<std::string>{"author@example.org", "committer@example.org"}, "the addresses in the history");
  require(preview.bytes && *preview.bytes > 0, "the size");

  const auto created = ckgit::createMirror(world.paths(), [&] { auto c = config; c.address = world.address(); return c; }(),
                                           "example.invalid ssh-ed25519 AAAA\n");
  require(!created.started && world.run().reason.find("not been ordered") != std::string::npos, "nothing happens before the first order");
  require(!fs::exists(world.root() / "calls"), "... not even a connection");
  auto started = created;
  started.started = true;
  ckgit::updateMirror(world.paths(), created, started);
  requireDone(world.run(), "first push");
  require(world.there("refs/heads/main") == second, "the branch arrived");
  require(!world.there("refs/tags/v1").empty() && !world.there("refs/tags/light").empty() && !world.there("refs/tags/nested").empty(), "its tags arrived");
  require(world.there("refs/heads/private").empty() && world.there("refs/tags/secret").empty(), "nothing else arrived");
  require(world.has(world.destination(), second) && !world.has(world.destination(), world.work({"rev-parse", "private"})),
          "the private commit is not among the objects there");
  require(world.state("refs/tags/secret") == MirrorRefState::kHeldBack, "the tag is named as held back");

  const auto calls = readFile(world.root() / "calls");
  for (const auto* option : {"StrictHostKeyChecking=yes", "IdentitiesOnly=yes", "IdentityAgent=none", "BatchMode=yes", "-F /dev/null",
                             "ForwardAgent=no", "ProxyCommand=none", "GlobalKnownHostsFile=/dev/null"})
    require(calls.find(option) != std::string::npos, std::string("ssh is called with ") + option);

  // Nothing new: no call at all.
  fs::remove(world.root() / "calls");
  requireDone(world.run(false), "nothing to do");
  require(!fs::exists(world.root() / "calls"), "an unchanged project is not worth a connection");
  world.push({"private"});
  requireDone(world.run(false), "another branch");
  require(!fs::exists(world.root() / "calls"), "a branch that is not selected causes no connection");

  world.work({"checkout", "--quiet", "main"});
  std::string last;
  for (int index = 0; index < 10; ++index) { last = world.commit("quick " + std::to_string(index)); world.push({"main"}); }
  requireDone(world.run(false), "ten pushes");
  require(world.there("refs/heads/main") == last, "one run brings all of them");
  require(world.run(true).pushed.empty(), "a repeated run changes nothing");
}

void testStoppedRefs() {
  World world;
  world.commit("one");
  const auto two = world.commit("two");
  world.work({"tag", "v1"});
  world.push({"main", "--tags"});
  world.mirror();
  requireDone(world.run(), "first push");

  // Rewritten here.
  world.work({"reset", "--quiet", "--hard", "HEAD~1"});
  const auto other = world.commit("two, again");
  world.work({"tag", "--force", "v1"});
  world.push({"main", "--tags"});
  requireDone(world.run(), "rewritten");
  require(world.there("refs/heads/main") == two && world.there("refs/tags/v1") == two, "nothing is overwritten");
  require(world.state("refs/heads/main") == MirrorRefState::kRewrittenHere && world.state("refs/tags/v1") == MirrorRefState::kTagMovedHere,
          "both are stopped");
  // A stale order does nothing, the right one does exactly its ref.
  ckgit::MirrorRequest order;
  order.replace = ckgit::MirrorRequest::Replace{"refs/heads/main", other, other};
  const auto stale = world.order(order);
  require(world.there("refs/heads/main") == two && !stale.after.request_note.empty(), "a stale order is void and says so");
  order.replace = ckgit::MirrorRequest::Replace{"refs/heads/main", two, other};
  requireDone(world.order(order), "overwrite");
  require(world.there("refs/heads/main") == other && world.there("refs/tags/v1") == two, "only the confirmed ref is overwritten");
  require(world.state("refs/heads/main") == MirrorRefState::kInSync, "in sync after the order");

  // The destination gets a commit of its own.
  const auto clone = world.root() / "clone";
  world.git({"clone", "--quiet", world.destination().string(), clone.string()});
  world.git({"-C", clone.string(), "commit", "--quiet", "--allow-empty", "-m", "release job"});
  world.git({"-C", clone.string(), "push", "--quiet", "origin", "main"});
  const auto release = world.there("refs/heads/main");
  requireDone(world.run(), "ahead");
  require(world.state("refs/heads/main") == MirrorRefState::kDestinationAhead && world.there("refs/heads/main") == release, "the destination is ahead");
  require(!world.has(world.repository("demo"), release), "nothing was pulled");
  const auto mine = world.commit("meanwhile here");
  world.push({"main"});
  requireDone(world.run(), "diverged");
  const auto status = ckgit::loadMirrorStatus(world.paths().state_root, "demo");
  const auto* record = status.find("refs/heads/main");
  require(record->state == MirrorRefState::kDiverged && record->here == mine && record->there == release, "a divergence names both commits");

  // Merged here: an ordinary push again.
  world.work({"fetch", "--quiet", world.destination().string(), "main"});
  world.work({"merge", "--quiet", "--no-edit", "FETCH_HEAD"});
  world.push({"main"});
  requireDone(world.run(), "merged");
  require(world.state("refs/heads/main") == MirrorRefState::kInSync, "a merge ends the divergence");

  // Deleted at the destination, then here.
  world.git({"--git-dir", world.destination().string(), "update-ref", "-d", "refs/tags/v1"});
  requireDone(world.run(), "tag gone there");
  require(world.state("refs/tags/v1") == MirrorRefState::kGoneThere && world.there("refs/tags/v1").empty(), "a removed tag is not put back");
}

void testDeletionAndRewriteSetting() {
  World world;
  const auto one = world.commit("one");
  world.work({"branch", "release/1"});
  world.push({"main", "release/1"});
  ckgit::MirrorConfig config;
  config.branches = {"main", "release/*"};
  config = world.mirror(config);
  requireDone(world.run(), "first push");
  world.push({":release/1"});
  requireDone(world.run(), "deleted here");
  require(world.there("refs/heads/release/1") == one && world.state("refs/heads/release/1") == MirrorRefState::kGoneHere, "no deletion by itself");
  ckgit::MirrorRequest order;
  order.replace = ckgit::MirrorRequest::Replace{"refs/heads/release/1", one, ""};
  requireDone(world.order(order), "delete");
  require(world.there("refs/heads/release/1").empty(), "deleted by an order");

  auto allowed = config;
  allowed.rewrite_branches = {"main"};
  ckgit::updateMirror(world.paths(), config, allowed);
  world.work({"commit", "--quiet", "--amend", "--allow-empty", "-m", "amended"});
  world.push({"main"});
  requireDone(world.run(), "allowed rewrite");
  require(world.there("refs/heads/main") == world.work({"rev-parse", "main"}), "an allowed branch is rewritten");
  // But never over somebody else's commit.
  const auto clone = world.root() / "clone";
  world.git({"clone", "--quiet", world.destination().string(), clone.string()});
  world.git({"-C", clone.string(), "commit", "--quiet", "--allow-empty", "-m", "theirs"});
  world.git({"-C", clone.string(), "push", "--quiet", "origin", "main"});
  const auto theirs = world.there("refs/heads/main");
  world.work({"commit", "--quiet", "--amend", "--allow-empty", "-m", "amended again"});
  world.push({"main"});
  requireDone(world.run(), "rewrite over a foreign commit");
  require(world.there("refs/heads/main") == theirs && world.state("refs/heads/main") == MirrorRefState::kDiverged, "a foreign commit stays");
}

void testManualMode() {
  World world;
  const auto one = world.commit("one");
  world.push({"main"});
  ckgit::MirrorConfig config;
  config.mode = ckgit::MirrorMode::kManual;
  world.mirror(config);
  requireDone(world.run(), "comparison only");
  require(world.there("refs/heads/main").empty() && world.state("refs/heads/main") == MirrorRefState::kWaiting, "manual mode waits");
  ckgit::MirrorRequest order;
  order.approved["refs/heads/main"] = one;
  // Pushed between the look and the order.
  world.commit("not reviewed yet");
  world.push({"main"});
  requireDone(world.order(order), "approved");
  require(world.there("refs/heads/main") == one && world.state("refs/heads/main") == MirrorRefState::kWaiting, "only what was approved is published");
  requireDone(world.run(), "comparison again");
  require(world.there("refs/heads/main") == one, "an order is carried out once");
}

void testProblems() {
  World world;
  const auto one = world.commit("one");
  world.push({"main"});
  world.mirror();
  const auto failing = [&](const std::string& text) { writeFile(world.root() / "fail", text); return world.run(); };
  auto result = failing("ssh: connect to host example.invalid port 22: Connection refused\n");
  require(result.end == MirrorRunEnd::kRetry && result.after.problem == MirrorProblem::kNetwork, "unreachable: again later");
  result = failing("git@example.invalid: Permission denied (publickey).\n");
  require(result.end == MirrorRunEnd::kStopped && result.after.problem == MirrorProblem::kKeyRefused, "a refused key needs a person");
  fs::remove(world.root() / "calls");
  require(world.run(false).end == MirrorRunEnd::kStopped && !fs::exists(world.root() / "calls"), "a push here does not try a refused key again");
  result = failing("Host key verification failed.\n");
  require(result.end == MirrorRunEnd::kStopped && result.after.problem == MirrorProblem::kHostKeyUnknown, "an unknown host key stops");
  fs::remove(world.root() / "fail");
  requireDone(world.run(), "recovered");
  require(world.there("refs/heads/main") == one, "pushed after the trouble");

  // A rule at the destination refuses one branch; the others get through.
  world.work({"branch", "good"});
  const auto two = world.commit("two");
  world.push({"main", "good"});
  const auto config = *ckgit::loadMirrorConfig(world.paths().state_root, "demo");
  auto wider = config;
  wider.branches = {"main", "good"};
  ckgit::updateMirror(world.paths(), config, wider);
  const auto hook = world.destination() / "hooks" / "pre-receive";
  fs::create_directories(hook.parent_path());
  writeFile(hook, "#!/bin/sh\nwhile read -r old new ref; do case $ref in refs/heads/main) echo 'error: GH006: Protected branch update failed for refs/heads/main.' >&2; exit 1;; esac; done\n", 0700);
  requireDone(world.run(), "refused by a rule");
  require(world.there("refs/heads/main") == one && world.there("refs/heads/good") == one, "a refused branch does not stop the others");
  const auto refused_status = ckgit::loadMirrorStatus(world.paths().state_root, "demo");
  const auto* record = refused_status.find("refs/heads/main");
  require(record->state == MirrorRefState::kRefused && record->refusal == MirrorRefusal::kRule && record->detail.find("GH006") != std::string::npos,
          "the refusal and its reason are kept");
  fs::remove(world.root() / "calls");
  requireDone(world.run(), "refused before");
  require(readFile(world.root() / "calls").find("receive-pack") == std::string::npos, "the refused commit is not sent again");
  fs::remove(hook);
  requireDone(world.order(), "tried again by an order");
  require(world.there("refs/heads/main") == two, "an order tries again");

  // The repository is another one: a new project of the same name.
  ckgit::MirrorPaths paths = world.paths();
  fs::rename(world.repository("demo"), world.root() / "moved.git");
  static_cast<void>(ckgit::createBareRepository(paths.repo_root, "demo", "main"));
  world.work({"push", "--quiet", "origin", "main:main"});
  world.commit("of the new project");
  world.work({"push", "--quiet", "origin", "main:main"});
  result = world.run();
  require(result.after.problem == MirrorProblem::kOtherRepository && world.there("refs/heads/main") == two, "a new repository inherits no mirror");
}

void testInterruptions() {
  World world;
  world.commit("one");
  world.push({"main"});
  world.mirror();
  requireDone(world.run(), "first push");
  const auto two = world.commit("two");
  world.push({"main"});
  // The destination accepts, and then the connection breaks.
  writeFile(world.root() / "before", "case \"$*\" in *receive-pack*) sh -c \"$*\"; echo 'client_loop: send disconnect: Broken pipe' >&2; exit 255;; esac\n");
  auto result = world.run();
  fs::remove(world.root() / "before");
  require(result.end == MirrorRunEnd::kDone || result.end == MirrorRunEnd::kRetry, "a broken connection");
  requireDone(world.run(), "after the broken connection");
  require(world.there("refs/heads/main") == two && world.state("refs/heads/main") == MirrorRefState::kInSync, "the lost answer does no harm");

  // Stopped in the middle, as when the service is restarted.
  const auto three = world.commit("three");
  world.push({"main"});
  writeFile(world.root() / "before", "case \"$*\" in *receive-pack*) sleep 30;; esac\n");
  const auto start = std::chrono::steady_clock::now();
  world.options().should_continue = [&] { return std::chrono::steady_clock::now() - start < std::chrono::seconds(2); };
  result = world.run();
  require(result.end == MirrorRunEnd::kInterrupted && std::chrono::steady_clock::now() - start < std::chrono::seconds(10), "a stop ends the transfer soon");
  world.options().should_continue = {};
  // Standing still.
  world.options().progress_limit = std::chrono::seconds(1);
  result = world.run();
  require(result.end == MirrorRunEnd::kRetry && result.after.problem == MirrorProblem::kNetwork, "a transfer that stands still ends");
  world.options().progress_limit = std::chrono::minutes(5);
  // Removed in the middle.
  world.options().should_continue = [&, removed = false]() mutable {
    if (!removed && fs::exists(world.root() / "sending")) { removed = true; fs::remove(ckgit::mirrorDirectory(world.paths().state_root, "demo") / "mirror.ini"); }
    return true;
  };
  writeFile(world.root() / "before", "case \"$*\" in *receive-pack*) : > \"$here/sending\"; sleep 30;; esac\n");
  result = world.run();
  require(result.end == MirrorRunEnd::kGone && world.there("refs/heads/main") == two, "removing the mirror ends the transfer");
  static_cast<void>(three);
}

void testTakenBack() {
  World world;
  world.commit("one");
  world.push({"main"});
  world.mirror();
  requireDone(world.run(), "first push");
  world.commit("password inside");
  world.push({"main"});
  writeFile(world.root() / "before", "case \"$*\" in *receive-pack*) : > \"$here/sending\"; sleep 60;; esac\n");
  bool taken_back = false;
  world.options().should_continue = [&] {
    if (!taken_back && fs::exists(world.root() / "sending")) {
      taken_back = true;
      world.work({"reset", "--quiet", "--hard", "HEAD~1"});
      world.push({"main"});
    }
    return true;
  };
  const auto result = world.run();
  require(result.end == MirrorRunEnd::kContinue && result.pushed.empty(), "a commit taken back during the transfer is not published");
  require(world.there("refs/heads/main") == world.work({"rev-parse", "HEAD"}), "the destination keeps what it had");
}

void testParts() {
  World world;
  // Random contents do not compress: 12 commits of 200 kB.
  for (int index = 0; index < 12; ++index) {
    std::string block(200 * 1024, '\0');
    unsigned value = 12345U + static_cast<unsigned>(index);
    for (auto& byte : block) { value = value * 1103515245U + 12345U; byte = static_cast<char>((value >> 16U) & 0xffU); }
    writeFile(world.root() / "work-demo" / ("file" + std::to_string(index)), block);
    world.work({"add", "."});
    world.commit("part " + std::to_string(index));
  }
  world.work({"tag", "v1"});
  world.push({"main", "--tags"});
  world.mirror();
  world.options().chunk_bytes = 600 * 1024;
  int runs = 0;
  std::set<std::string> values;
  for (;; ++runs) {
    require(runs < 12, "a large push comes to an end");
    const auto result = world.run(false);
    values.insert(world.there("refs/heads/main"));
    if (result.end == MirrorRunEnd::kDone) { requireDone(result, "parts"); break; }
    require(result.end == MirrorRunEnd::kContinue && world.there("refs/tags/v1").empty(), "the tag waits for the last part");
  }
  require(runs >= 3 && values.size() >= 4, "the push was cut into parts");
  require(world.there("refs/heads/main") == world.work({"rev-parse", "main"}) && !world.there("refs/tags/v1").empty(), "everything arrived");
}

void testStore() {
  World world;
  world.commit("one");
  world.push({"main"});
  auto config = world.mirror();
  const auto state = world.paths().state_root;
  const auto key = ckgit::mirrorKeyPath(state, "demo");
  struct stat status {};
  require(::stat(key.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600, "the key is private");
  require(readFile(key).find("PRIVATE KEY") != std::string::npos, "it is a private key");
  const auto first_public = ckgit::readMirrorPublicKey(state, "demo");
  require(first_public.starts_with("ssh-ed25519 ") && first_public.find("demo") != std::string::npos, "the public key names the project");
  for (const auto& entry : fs::recursive_directory_iterator(ckgit::mirrorDirectory(state, "demo")))
    require(readFile(entry.path()).find("PRIVATE KEY") == std::string::npos, "the private key is in one place only");
  require(ckgit::listMirrors(state) == std::vector<std::string>{"demo"}, "one mirror");
  require(!refusalOf([&] { world.mirror(); }).empty(), "a second mirror is refused");

  // A new address: another key, not started, nothing remembered.
  requireDone(world.run(), "first push");
  auto moved = config;
  moved.address = "git@example.org:other/demo.git";
  require(!refusalOf([&] { ckgit::updateMirror(world.paths(), config, moved); }).empty(), "a new address needs a host key");
  ckgit::updateMirror(world.paths(), config, moved, "example.org ssh-ed25519 BBBB\n");
  const auto after = *ckgit::loadMirrorConfig(state, "demo");
  require(after.id != config.id && !after.started && ckgit::loadMirrorStatus(state, "demo").refs.empty(), "a new address starts over");
  require(ckgit::readMirrorPublicKey(state, "demo") != first_public, "with another key");
  require(!refusalOf([&] { ckgit::updateMirror(world.paths(), config, config); }).empty(), "a stale change is refused");
  require(!refusalOf([&] { ckgit::replaceMirrorKnownHosts(world.paths(), config, "example.invalid ssh-ed25519 CCCC\n"); }).empty(),
          "a host key confirmed for the old address is not stored for the new one");
  // Two commands at the same time: what one took out, the other must not put
  // back, only because it asked somebody in between.
  auto wide = after, narrow = after, manual = after;
  wide.branches = {"main", "internal"};
  ckgit::updateMirror(world.paths(), after, wide);
  ckgit::updateMirror(world.paths(), wide, narrow);
  manual = wide;
  manual.mode = ckgit::MirrorMode::kManual;
  require(!refusalOf([&] { ckgit::updateMirror(world.paths(), wide, manual); }).empty() &&
              ckgit::loadMirrorConfig(state, "demo")->branches == std::vector<std::string>{"main"}, "a change made from an older selection is refused");
  require(!ckgit::saveMirrorStatus(state, "demo", config.id, {}), "a run of the old mirror cannot write any more");

  const auto before_renewal = ckgit::readMirrorPublicKey(state, "demo");
  ckgit::renewMirrorKey(world.paths(), "demo");
  require(ckgit::readMirrorPublicKey(state, "demo") != before_renewal, "a new key");
  require(ckgit::mirrorBelongsToRepository(world.paths().repo_root, *ckgit::loadMirrorConfig(state, "demo")), "still bound");

  {
    const auto lock = ckgit::MirrorRunLock::tryAcquire(state, "demo");
    require(static_cast<bool>(lock) && !ckgit::MirrorRunLock::tryAcquire(state, "demo"), "one run at a time");
    require(world.run().end == MirrorRunEnd::kRetry, "a second run steps back");
  }
  require(ckgit::removeMirror(world.paths(), "demo") && !fs::exists(key) && !fs::exists(ckgit::mirrorDirectory(state, "demo")), "removed with its key");
  require(!ckgit::removeMirror(world.paths(), "demo") && ckgit::listMirrors(state).empty(), "gone");
  require(world.run().end == MirrorRunEnd::kGone, "no mirror, no run");

  // A repository renamed by hand does not take its mirror along, and what is
  // left under the old name pushes nothing.
  world.mirror();
  world.commit("two");
  world.push({"main"});
  fs::rename(world.repository("demo"), world.repository("renamed"));
  require(world.run(true, "renamed").end == MirrorRunEnd::kGone, "the new name has no mirror");
  require(world.run().after.problem != MirrorProblem::kNone, "the old name says that its repository is missing");
  fs::rename(world.repository("renamed"), world.repository("demo"));
  requireDone(world.run(), "back under its name");

  // Removing the project removes the key as well.
  require(fs::exists(key), "a new mirror");
  static_cast<void>(ckgit::removeProject(world.paths().repo_root, state, "demo"));
  require(!fs::exists(key) && ckgit::listMirrors(state).empty(), "a removed project leaves no key behind");
  static_cast<void>(ckgit::createBareRepository(world.paths().repo_root, "demo", "main"));
  require(world.run().end == MirrorRunEnd::kGone, "a new project of the same name has no mirror");
}

void testEmptyAndDefaultBranch() {
  World world;
  world.mirror();
  requireDone(world.run(), "an empty project");
  require(world.git({"--git-dir", world.destination().string(), "for-each-ref"}).empty(), "nothing to push yet");
  const auto one = world.commit("one");
  world.push({"main"});
  requireDone(world.run(false), "the first commit");
  require(world.there("refs/heads/main") == one, "arrives");
  // Another default branch is not published by that alone.
  world.work({"checkout", "--quiet", "-b", "next"});
  world.commit("internal");
  world.push({"next"});
  static_cast<void>(ckgit::setDefaultBranch(world.paths().repo_root, "demo", "next"));
  requireDone(world.run(), "another default branch");
  require(world.there("refs/heads/next").empty(), "a new default branch is not published without a question");
}

void testTwoMirrors() {
  World world;
  world.addProject("other");
  const auto one = world.commit("one");
  world.push({"main"});
  const auto two = world.commit("other project", "other");
  world.push({"main"}, "other");
  world.mirror();
  ckgit::MirrorConfig config;
  config.project = "other";
  const auto destination = world.root() / "dest" / "other.git";
  world.git({"init", "--quiet", "--bare", "--initial-branch=main", destination.string()});
  config.address = "ssh://git@example.invalid" + destination.string();
  world.mirror(config);
  requireDone(world.run(), "one");
  requireDone(world.run(true, "other"), "two");
  require(world.there("refs/heads/main") == one, "the first has its commits");
  require(world.git({"--git-dir", destination.string(), "rev-parse", "refs/heads/main"}) == two, "the second has its own");
  require(readFile(ckgit::mirrorKeyPath(world.paths().state_root, "demo")) != readFile(ckgit::mirrorKeyPath(world.paths().state_root, "other")),
          "every mirror has a key of its own");
}

void testHostileEnvironment() {
  // Settings of the account and of the hosted repository must not redirect
  // a mirror or add a program to it.
  World world;
  const auto one = world.commit("one");
  world.push({"main"});
  world.mirror();
  world.git({"--git-dir", world.repository("demo").string(), "config", "url./nowhere/.insteadOf", "ssh://"});
  world.git({"--git-dir", world.repository("demo").string(), "config", "core.sshCommand", "false"});
  const auto hook = world.repository("demo") / "hooks" / "pre-push";
  fs::create_directories(hook.parent_path());
  writeFile(hook, "#!/bin/sh\nexit 1\n", 0700);
  const std::map<std::string, std::string> variables{{"GIT_SSH_COMMAND", "false"}, {"GIT_DIR", "/nowhere"}, {"GIT_CONFIG_COUNT", "1"},
                                                     {"GIT_CONFIG_KEY_0", "url./nowhere/.insteadOf"}, {"GIT_CONFIG_VALUE_0", "ssh://"},
                                                     {"SSH_AUTH_SOCK", "/nowhere"}};
  for (const auto& [name, value] : variables) ::setenv(name.c_str(), value.c_str(), 1);
  std::string failure;
  try { requireDone(world.run(), "hostile settings"); } catch (const std::exception& error) { failure = error.what(); }
  for (const auto& [name, value] : variables) ::unsetenv(name.c_str());
  require(failure.empty(), failure);
  require(world.there("refs/heads/main") == one, "the push went to the confirmed address");
}

// --- What people are told

void testReport() {
  ckgit::MirrorConfig config;
  config.project = "demo";
  config.id = std::string(32, 'a');
  config.address = "git@github.com:o/demo.git";
  config.branches = {"main"};
  using ckgit::MirrorHealth;
  const auto health = [&](const ckgit::MirrorStatus& status) { return ckgit::describeMirror(config, status).health; };
  const std::uint64_t now = 1000000;
  require(health({}) == MirrorHealth::kNotStarted, "not started");
  require(ckgit::describeMirror(config, {}).action.find("mirror push demo") != std::string::npos, "the next step is named");
  config.started = true;
  require(health({}) == MirrorHealth::kWaiting, "nothing compared yet");
  ckgit::MirrorStatus status;
  status.last_check_epoch_seconds = now;
  ckgit::MirrorRefRecord main;
  main.ref = "refs/heads/main";
  main.here = main.there = main.pushed = std::string(40, '1');
  main.state = MirrorRefState::kInSync;
  status.refs = {main};
  const auto good = status;
  require(health(status) == MirrorHealth::kInSync && !ckgit::mirrorTrouble(ckgit::describeMirror(config, status), now), "in sync");

  // Every problem and every state says what is the case; the ones that need
  // somebody say what to do.
  for (const auto problem : {MirrorProblem::kNetwork, MirrorProblem::kKeyRefused, MirrorProblem::kKeyReadOnly, MirrorProblem::kKeyMissing,
                             MirrorProblem::kHostKeyUnknown, MirrorProblem::kHostKeyChanged, MirrorProblem::kRepositoryMissing,
                             MirrorProblem::kRepositoryReadOnly, MirrorProblem::kOtherRepository, MirrorProblem::kLocal, MirrorProblem::kBusy,
                             MirrorProblem::kUnknown}) {
    auto failed = good;
    failed.problem = problem;
    failed.problem_since_epoch_seconds = now - 60;
    const auto mirror = ckgit::describeMirror(config, failed);
    const std::string name(ckgit::mirrorProblemName(problem));
    require(!mirror.text.empty() && !mirror.action.empty(), "words for " + name);
    const bool permanent = ckgit::mirrorProblemIsPermanent(problem);
    require(mirror.health == (permanent ? MirrorHealth::kFailed : MirrorHealth::kRetrying), "state of " + name);
    require(ckgit::mirrorTrouble(mirror, now).has_value() == permanent, "only what cannot pass by itself is trouble at once: " + name);
    require(ckgit::mirrorTrouble(mirror, now + ckgit::kMirrorPatienceSeconds).has_value(), "trouble after hours: " + name);
  }
  for (const auto state : {MirrorRefState::kHeldBack, MirrorRefState::kDestinationAhead, MirrorRefState::kDiverged, MirrorRefState::kRewrittenHere,
                           MirrorRefState::kTagMovedHere, MirrorRefState::kTagDiffers, MirrorRefState::kGoneHere, MirrorRefState::kGoneThere,
                           MirrorRefState::kNameTaken, MirrorRefState::kRefused}) {
    auto stopped = good;
    ckgit::MirrorRefRecord record;
    record.ref = "refs/heads/it's";
    record.state = state;
    record.here = std::string(40, '2');
    record.there = std::string(40, '3');
    stopped.refs.push_back(record);
    const auto mirror = ckgit::describeMirror(config, stopped);
    const std::string name(ckgit::mirrorRefStateName(state));
    require(mirror.refs.size() == 1 && !mirror.refs[0].text.empty() && !mirror.refs[0].action.empty(), "words for " + name);
    require((mirror.health == MirrorHealth::kDecision) == ckgit::mirrorRefStateIsStopped(state), "state of " + name);
    require(mirror.refs[0].action.find("heads/it's") == std::string::npos, "a name with a quote is quoted in " + name);
  }
  {
    // No advice that the service would not follow.
    auto outside = good;
    outside.refs[0].ref = "refs/tags/v1";
    for (const auto state : {MirrorRefState::kTagMovedHere, MirrorRefState::kTagDiffers, MirrorRefState::kGoneThere}) {
      outside.refs[0].state = state;
      outside.refs[0].cover = ckgit::MirrorCover::kNowhere;
      const auto words = ckgit::describeMirror(config, outside).refs[0];
      require(words.text.find("in no mirrored branch") != std::string::npos && words.action.find("--add-branch") != std::string::npos,
              "a tag outside the mirror needs a branch first: " + std::string(ckgit::mirrorRefStateName(state)));
    }
    outside.left_out = "1 branch or tag";
    require(ckgit::describeMirror(config, outside).detail.find("1 branch or tag") != std::string::npos, "what is left out is said");
  }
  {
    auto ahead = good;
    ahead.refs[0].state = MirrorRefState::kDestinationAhead;
    require(!ckgit::mirrorTrouble(ckgit::describeMirror(config, ahead), now), "newer commits there are no trouble");
  }
  config.mode = ckgit::MirrorMode::kManual;
  auto review = good;
  review.refs[0].state = MirrorRefState::kWaiting;
  require(health(review) == MirrorHealth::kReview, "manual mode waits for an order");
  config.mode = ckgit::MirrorMode::kPush;

  // Events: only when something begins or ends.
  auto refused = good;
  refused.problem = MirrorProblem::kKeyRefused;
  refused.last_run_epoch_seconds = now;
  using Event = std::optional<std::string>;
  require(ckgit::mirrorRunEvent(config, good, refused, false, now) == Event("mirror-failed"), "the failure begins");
  require(!ckgit::mirrorRunEvent(config, refused, refused, false, now), "it goes on");
  require(ckgit::mirrorRunEvent(config, refused, good, true, now) == Event("mirror-recovered"), "it ends");
  require(ckgit::mirrorRunEvent(config, good, good, true, now) == Event("mirror-pushed") && !ckgit::mirrorRunEvent(config, good, good, false, now), "a push");
  auto offline = good;
  offline.problem = MirrorProblem::kNetwork;
  offline.problem_since_epoch_seconds = now;
  offline.last_run_epoch_seconds = now;
  require(!ckgit::mirrorRunEvent(config, good, offline, false, now), "a short outage is no event");
  require(ckgit::mirrorRunEvent(config, offline, offline, false, now + ckgit::kMirrorPatienceSeconds) == Event("mirror-failed"), "a long one is");

  // Text from the other side reaches no page or terminal unescaped.
  auto hostile = good;
  hostile.refs[0].state = MirrorRefState::kRefused;
  hostile.refs[0].detail = "<script>\"x\"</script>";
  const auto mirror = ckgit::describeMirror(config, hostile);
  require(ckgit::renderMirrorSection(mirror).find("<script>") == std::string::npos, "the page escapes");
  require(ckgit::renderMirrorSection(mirror).find("<code>ckgit-admin mirror push demo</code>") != std::string::npos, "commands are shown as code");
  require(ckgit::renderMirrorsJson({mirror}).find("\\\"x\\\"") != std::string::npos, "JSON is quoted");
  require(ckgit::renderMirrorStatusText(mirror).find("heads/main") != std::string::npos, "the text names the ref");
}

// --- Inside the service

void testService() {
  World world;
  const auto state = world.paths().state_root;
  ckgit::noteMirrorWork(state, "demo");
  require(!fs::exists(state / "outbox"), "a project without a mirror costs nothing");
  ckgit::noteMirrorWork(state / "missing", "demo");  // must not throw

  world.commit("one");
  world.push({"main"});
  // The service runs the real ssh: against a port of this machine where
  // nothing listens.
  ckgit::MirrorConfig closed;
  closed.address = "ssh://git@127.0.0.1:1/nowhere.git";
  auto config = world.mirror(closed);
  ckgit::noteMirrorWork(state, "demo");
  ckgit::noteMirrorWork(state, "demo");
  auto queue = ckgit::readOutboxStatus(state, ckgit::kMirrorQueue);
  require(queue.waiting.size() == 1 && queue.waiting[0].payload == "look", "many pushes are one piece of work");
  ckgit::orderMirrorWork(state, "demo");
  ckgit::noteMirrorWork(state, "demo");
  queue = ckgit::readOutboxStatus(state, ckgit::kMirrorQueue);
  require(queue.waiting.size() == 1 && queue.waiting[0].payload == "compare", "an order is not lost among pushes");

  ckgit::OutboxParts parts;
  ckgit::MirrorServiceOptions options;
  options.repo_root = world.paths().repo_root;
  options.state_root = state;
  ckgit::addMirrorParts(parts, options);
  require(parts.lanes.size() == 1 && parts.lanes[0].threads == 1 && parts.jobs.size() == 1, "one lane and one job");
  const ckgit::StopSignal stop;
  {
    ckgit::OutboxWorker worker(state, parts.lanes[0]);
    require(worker.step(stop), "the work is taken");
  }
  queue = ckgit::readOutboxStatus(state, ckgit::kMirrorQueue);
  const auto status = ckgit::loadMirrorStatus(state, "demo");
  require(status.problem == MirrorProblem::kNetwork && queue.waiting.size() == 1 && queue.waiting[0].attempts == 1, "an unreachable host is tried again");

  // Somebody waits for an order. The run that took it still shows the failure
  // of the one before, which is not the answer to this order.
  auto ordered = status;
  using ckgit::MirrorOrderState;
  ckgit::MirrorRequest request;
  ckgit::saveMirrorRequest(state, "demo", request);
  require(ckgit::mirrorOrderState(state, "demo", request.id) == MirrorOrderState::kWaiting, "an order nobody took");
  require(ckgit::mirrorOrderState(state, "demo", std::string(32, 'c')) == MirrorOrderState::kReplaced, "an order that another one replaced");
  ordered.taken_request = request.id;
  require(ckgit::saveMirrorStatus(state, "demo", config.id, ordered), "status saved");
  {
    const auto lock = ckgit::MirrorRunLock::tryAcquire(state, "demo");
    require(ckgit::mirrorOrderState(state, "demo", ordered.taken_request) == MirrorOrderState::kRunning, "an order that is being carried out");
  }
  require(ckgit::mirrorOrderState(state, "demo", ordered.taken_request) == MirrorOrderState::kFailed, "an attempt that failed");
  ordered.done_request = ordered.taken_request;
  require(ckgit::saveMirrorStatus(state, "demo", config.id, ordered), "status saved");
  require(ckgit::mirrorOrderState(state, "demo", ordered.taken_request) == MirrorOrderState::kDone, "an order that was carried out");

  // The daily comparison finds a mirror that nobody told it about.
  ckgit::forgetOutboxKey(state, ckgit::kMirrorQueue, "demo");
  auto old = status;
  old.problem = MirrorProblem::kNone;
  old.last_check_epoch_seconds = 1;
  require(ckgit::saveMirrorStatus(state, "demo", config.id, old), "status saved");
  static_cast<void>(parts.jobs[0].run(stop));
  queue = ckgit::readOutboxStatus(state, ckgit::kMirrorQueue);
  require(queue.waiting.size() == 1 && queue.waiting[0].payload == "compare", "an old comparison is repeated");
  ckgit::saveMirrorRequest(state, "demo", request);
  auto paused = config;
  paused.started = false;
  ckgit::updateMirror(world.paths(), config, paused);
  ckgit::forgetOutboxKey(state, ckgit::kMirrorQueue, "demo");
  static_cast<void>(parts.jobs[0].run(stop));
  require(ckgit::readOutboxStatus(state, ckgit::kMirrorQueue).waiting.empty(), "a mirror that was not started is left alone");
  require(ckgit::mirrorOrderState(state, "demo", request.id) == MirrorOrderState::kEnded, "nobody waits for the order of a mirror that starts over");
  ckgit::updateMirror(world.paths(), paused, config);
  require(ckgit::mirrorOrderState(state, "demo", request.id) == MirrorOrderState::kWaiting, "started again");
  require(ckgit::removeMirror(world.paths(), "demo") && ckgit::mirrorOrderState(state, "demo", request.id) == MirrorOrderState::kEnded,
          "nor of one that was removed");
}

void testDoctorAndDamage() {
  World world;
  world.commit("one");
  world.push({"main"});
  auto config = world.mirror();
  requireDone(world.run(), "first push");
  const auto findings = [&] {
    ckgit::ServerDoctorOptions options;
    options.repo_root = world.paths().repo_root;
    options.state_root = world.paths().state_root;
    std::map<std::string, ckgit::ServerDoctorCheck> found;
    for (const auto& check : ckgit::runServerDoctor(options).checks) if (check.id.starts_with("mirror")) found.emplace(check.id, check);
    return found;
  };
  const auto& state = world.paths().state_root;
  // A push that the service has not seen is not "in sync", and a service that
  // does not run is said wherever somebody looks.
  require(ckgit::loadMirrorOverview(state, "demo")->health == ckgit::MirrorHealth::kInSync, "in sync");
  ckgit::noteMirrorWork(state, "demo");
  auto overview = ckgit::loadMirrorOverview(state, "demo");
  require(overview->health == ckgit::MirrorHealth::kWaiting && overview->action.find("ck-outbox.service") != std::string::npos, "the service is missed");
  require(findings().contains("mirror") && findings().at("mirror").severity == ckgit::DoctorSeverity::Warn, "by the doctor too");
  ckgit::OutboxParts parts;
  ckgit::addMirrorParts(parts, {world.paths().repo_root, state, std::nullopt});
  const ckgit::OutboxWorker service(state, parts.lanes[0]);
  overview = ckgit::loadMirrorOverview(state, "demo");
  require(overview->health == ckgit::MirrorHealth::kWaiting && overview->action.empty(), "a running service gets to it");
  ckgit::forgetOutboxKey(state, ckgit::kMirrorQueue, "demo");
  require(findings().contains("mirror") && findings().at("mirror").severity == ckgit::DoctorSeverity::Ok, "the doctor counts healthy mirrors");
  writeFile(world.root() / "fail", "git@example.invalid: Permission denied (publickey).\n");
  static_cast<void>(world.run());
  auto found = findings();
  require(found.contains("mirror.demo") && found.at("mirror.demo").severity == ckgit::DoctorSeverity::Warn &&
              found.at("mirror.demo").remediation.find("mirror key demo") != std::string::npos, "the doctor names a failing mirror and the way out");
  fs::remove(world.root() / "fail");
  requireDone(world.run(), "recovered");

  // A damaged status: nothing is pushed on a guess, everybody is told, and
  // the mirror can still be removed.
  const auto directory = ckgit::mirrorDirectory(world.paths().state_root, "demo");
  writeFile(directory / "status.ini", "schema_version=1\nref=zz\n");
  world.commit("two");
  world.push({"main"});
  require(!refusalOf([&] { static_cast<void>(world.run()); }).empty(), "a damaged status stops the run");
  const auto damaged = ckgit::loadMirrorOverview(world.paths().state_root, "demo");
  require(damaged && damaged->health == ckgit::MirrorHealth::kUnreadable && findings().contains("mirror.demo"), "damage is shown");
  writeFile(directory / "mirror.ini", "nonsense\n");
  require(ckgit::loadMirrorOverview(world.paths().state_root, "demo")->health == ckgit::MirrorHealth::kUnreadable, "a damaged configuration is shown");
  require(ckgit::removeMirror(world.paths(), "demo") && !fs::exists(ckgit::mirrorKeyPath(world.paths().state_root, "demo")), "and can be removed with its key");
}

void testForecast() {
  World world;
  world.commit("one");
  world.work({"tag", "v1"});
  world.push({"main", "--tags"});
  ckgit::MirrorConfig config;
  config.mode = ckgit::MirrorMode::kManual;
  config = world.mirror(config);
  ckgit::MirrorRequest request;
  request.approved = ckgit::selectedMirrorRefs(world.paths(), config);
  require(request.approved.size() == 2, "a branch and its tag");
  auto forecast = ckgit::forecastMirrorRun(world.paths(), config, request, world.options());
  require(forecast.pushes.size() == 2, "both would be pushed");
  require(world.there("refs/heads/main").empty() && ckgit::loadMirrorStatus(world.paths().state_root, "demo").refs.empty(), "nothing was");
  requireDone(world.order(request), "order");
  require(!world.there("refs/heads/main").empty() && !world.there("refs/tags/v1").empty(), "the order does what was shown");
  forecast = ckgit::forecastMirrorRun(world.paths(), config, request, world.options());
  require(forecast.pushes.empty(), "nothing more to do");
}


// --- What changes here while a run is under way

void testTagMovedDuringRun() {
  World world;
  world.commit("one");
  world.push({"main"});
  world.mirror();
  requireDone(world.run(), "first push");
  world.work({"checkout", "--quiet", "-b", "private"});
  const auto secret = world.commit("not for the public");
  world.work({"tag", "v1"});
  world.work({"checkout", "--quiet", "main"});
  const auto two = world.commit("two");
  world.push({"main", "private", "v1"});
  world.during("receive-pack", [&] {
    world.work({"tag", "--force", "v1", "main"});
    world.push({"v1"});
  });
  requireDone(world.settle(), "a tag moved during the push");
  require(!world.has(world.destination(), secret), "what the tag named before is not published");
  // The hook tells the service about the push of the tag.
  requireDone(world.run(false), "the look after it");
  require(world.there("refs/tags/v1") == two && world.there("refs/heads/main") == two, "what it names now is");
}

void testTakenBackBeforePush() {
  World world;
  const auto one = world.commit("one");
  world.push({"main"});
  world.mirror();
  requireDone(world.run(), "first push");
  // Taken back while the run asks the destination, before anything is sent.
  const auto password = world.commit("password inside");
  world.push({"main"});
  world.during("upload-pack", [&] {
    world.work({"reset", "--quiet", "--hard", "HEAD~1"});
    world.push({"main"});
  });
  requireDone(world.settle(), "a branch taken back before the push");
  require(!world.has(world.destination(), password) && world.there("refs/heads/main") == one, "the commit taken back stays here");

  world.work({"tag", "-a", "-m", "password in the message", "v1"});
  world.push({"v1"});
  world.during("upload-pack", [&] { world.push({":refs/tags/v1"}); });
  requireDone(world.settle(), "a tag taken back before the push");
  require(world.there("refs/tags/v1").empty(), "the tag taken back stays here");
  world.push({"v1"});
  world.during("receive-pack", [&] { world.push({":refs/tags/v1"}); }, false);
  requireDone(world.settle(), "a tag taken back during the push");
  require(world.there("refs/tags/v1").empty(), "the transfer of a tag taken back is stopped");
}

void testSelectionNarrowedDuringRun() {
  World world;
  world.commit("one");
  world.push({"main"});
  world.work({"checkout", "--quiet", "-b", "other"});
  const auto other = world.commit("deselected in time");
  world.push({"other"});
  ckgit::MirrorConfig config;
  config.branches = {"main", "other"};
  config = world.mirror(config);
  world.during("upload-pack", [&] {
    auto narrowed = config;
    narrowed.branches = {"main"};
    ckgit::updateMirror(world.paths(), config, narrowed);
  });
  requireDone(world.settle(), "a branch taken out of the mirror");
  require(!world.has(world.destination(), other) && !world.there("refs/heads/main").empty(), "only what is still selected is published");
}

// --- Orders publish nothing that was never selected

void testOrderedTag() {
  World world;
  const auto one = world.commit("one");
  world.work({"tag", "v1"});
  world.push({"main", "v1"});
  const auto config = world.mirror();
  requireDone(world.run(), "first push");
  world.work({"checkout", "--quiet", "-b", "private"});
  const auto secret = world.commit("not for the public");
  world.work({"tag", "--force", "v1"});
  world.push({"private", "v1"});
  ckgit::MirrorRequest order;
  order.replace = ckgit::MirrorRequest::Replace{"refs/tags/v1", one, secret};
  auto result = world.order(order);
  requireDone(result, "an order for a tag outside the mirror");
  require(!world.has(world.destination(), secret) && world.there("refs/tags/v1") == one, "an order does not publish unselected commits");
  require(result.after.request_note.find("in no mirrored branch") != std::string::npos, "it says why: " + result.after.request_note);
  // Selecting a branch is what publishes them, and then the order is good.
  auto wider = config;
  wider.branches = {"main", "private"};
  ckgit::updateMirror(world.paths(), config, wider);
  result = world.order(order);
  requireDone(result, "the same order with the branch");
  require(world.there("refs/heads/private") == secret && world.there("refs/tags/v1") == secret && result.after.request_note.empty(), "the tag follows its branch");
}

// --- Names and answers that do not fit

void testLongNames() {
  World world;
  const auto one = world.commit("one");
  world.push({"main"});
  ckgit::MirrorConfig config;
  config.mode = ckgit::MirrorMode::kManual;
  config.branches = {"main", "release/*"};
  config = world.mirror(config);
  const auto& state = world.paths().state_root;
  const auto approve = [&] {
    ckgit::MirrorRequest order;
    order.approved = ckgit::selectedMirrorRefs(world.paths(), config);
    return order;
  };
  requireDone(world.order(approve()), "first push");
  // Written into the file of packed refs: not every system can have such a
  // name as a path, but one that can makes it from an ordinary push.
  world.git({"--git-dir", world.repository("demo").string(), "pack-refs", "--all"});
  const auto packed = world.repository("demo") / "packed-refs";
  const auto ordinary = readFile(packed);
  const std::string longest(ckgit::kMaximumMirrorRefBytes - std::string("refs/tags/").size(), 'y');
  const auto with_long_names = ordinary + one + " refs/heads/release/" + std::string(1100, 'r') + "\n" + one + " refs/tags/" + longest + "\n" + one +
                               " refs/tags/z" + std::string(1100, 'z') + "\n";
  writeFile(packed, with_long_names);
  const auto two = world.commit("two");
  world.push({"main"});
  const auto preview = ckgit::previewMirror(world.paths(), config);
  require(preview.tags.size() == 1 && preview.left_out.starts_with("2 "), "the preview names what is left out: " + preview.left_out);
  const auto order = approve();
  require(order.approved.size() == 2 && order.approved.contains("refs/tags/" + longest), "an order holds every name up to the limit");
  // A held-back tag of the greatest length is a record that can be read again,
  // and longer ones are none.
  auto no_order = world.run();
  requireDone(no_order, "names that are too long");
  requireDone(world.run(), "and once more");
  require(world.state("refs/tags/" + longest) == MirrorRefState::kWaiting && ckgit::loadMirrorStatus(state, "demo").refs.size() == 2, "the others are recorded");
  require(ckgit::loadMirrorOverview(state, "demo")->detail.find("more than 1024 bytes") != std::string::npos, "somebody is told");

  // More than the records can hold: a definite problem, and the records of
  // before stay.
  std::string many = ordinary;
  for (int index = 10000; index < 30000; ++index) many += one + " refs/tags/" + std::to_string(index) + std::string(990, 'x') + "\n";
  writeFile(packed, many);
  auto result = world.run();
  require(result.end == MirrorRunEnd::kRetry && result.after.problem == MirrorProblem::kLocal, "too many refs");
  require(ckgit::loadMirrorOverview(state, "demo")->health == ckgit::MirrorHealth::kRetrying, "are a problem somebody hears of");
  writeFile(packed, ordinary);
  requireDone(world.order(approve()), "back to normal");
  require(world.there("refs/heads/main") == two, "and mirrored");

  // Never written at all: what could not be read again.
  auto status = ckgit::loadMirrorStatus(state, "demo");
  status.refs[0].ref = "refs/heads/" + std::string(1100, 'x');
  require(!refusalOf([&] { static_cast<void>(ckgit::saveMirrorStatus(state, "demo", config.id, status)); }).empty(), "an unreadable status is refused");
  require(ckgit::loadMirrorStatus(state, "demo").refs.size() == 1, "and the one before it stays");
}

// The destination cannot take a branch and says so in the words it has for a
// lost race.
void testBusyDestination() {
  World world;
  world.commit("one");
  world.push({"main"});
  const auto config = world.mirror();
  requireDone(world.run(), "first push");
  const auto& state = world.paths().state_root;
  const auto lock = world.destination() / "refs" / "heads" / "main.lock";
  writeFile(lock, "");
  const auto two = world.commit("two");
  world.push({"main"});
  ckgit::MirrorRequest order;
  ckgit::saveMirrorRequest(state, "demo", order);
  auto result = world.run();
  require(result.end == MirrorRunEnd::kRetry && result.after.problem == MirrorProblem::kBusy &&
              result.after.problem_detail.find("main") != std::string::npos, "once it is a race: " + result.after.problem_detail);
  require(ckgit::mirrorOrderState(state, "demo", order.id) == ckgit::MirrorOrderState::kFailed, "whoever waits for the order is told");
  // A race that ends is forgotten.
  fs::remove(lock);
  requireDone(world.run(), "the lock is gone");
  require(world.there("refs/heads/main") == two && ckgit::mirrorOrderState(state, "demo", order.id) == ckgit::MirrorOrderState::kDone, "pushed");

  writeFile(lock, "");
  const auto three = world.commit("three");
  world.push({"main"});
  int runs = 1;
  for (result = world.run(); result.end == MirrorRunEnd::kRetry && runs < 20; ++runs) result = world.run();
  require(result.end == MirrorRunEnd::kDone && runs == 5, "after some runs it is no race: " + std::to_string(runs));
  const auto* record = result.after.find("refs/heads/main");
  require(record->state == MirrorRefState::kRefused && !record->detail.empty(), "but a refusal with its reason");
  require(ckgit::mirrorTrouble(ckgit::describeMirror(config, result.after), 0).has_value(), "somebody hears of it");
  fs::remove(world.root() / "calls");
  requireDone(world.run(), "refused");
  require(readFile(world.root() / "calls").find("receive-pack") == std::string::npos, "nothing is sent any more");
  fs::remove(lock);
  requireDone(world.order(), "after the repair");
  require(world.there("refs/heads/main") == three, "an order tries again");
}

void testNameTaken() {
  World world;
  const auto one = world.commit("one");
  world.work({"branch", "feature"});
  world.push({"main", "feature"});
  ckgit::MirrorConfig config;
  config.branches = {"main", "feature*"};
  world.mirror(config);
  requireDone(world.run(), "first push");
  world.push({":feature"});
  world.push({"main:refs/heads/feature/x"});
  fs::remove(world.root() / "calls");
  requireDone(world.run(), "a branch whose name is taken by another one");
  require(world.state("refs/heads/feature/x") == MirrorRefState::kNameTaken && world.state("refs/heads/feature") == MirrorRefState::kGoneHere, "both are told");
  require(readFile(world.root() / "calls").find("receive-pack") == std::string::npos, "it is not sent in vain");
  ckgit::MirrorRequest order;
  order.replace = ckgit::MirrorRequest::Replace{"refs/heads/feature", one, ""};
  requireDone(world.order(order), "remove the one in the way");
  require(world.there("refs/heads/feature/x") == one && world.there("refs/heads/feature").empty(), "the other one follows in the same run");
}

// A push that breaks every time after the destination answered is one problem
// that goes on, not a new one each time.
void testLastingProblem() {
  World world;
  world.commit("one");
  world.push({"main"});
  const auto config = world.mirror();
  requireDone(world.run(), "first push");
  world.commit("two");
  world.push({"main"});
  writeFile(world.root() / "before", "case \"$*\" in *receive-pack*) echo 'client_loop: send disconnect: Broken pipe' >&2; exit 255;; esac\n");
  auto status = world.run().after;
  require(status.problem == MirrorProblem::kNetwork && status.last_check_epoch_seconds != 0, "the push breaks");
  status.problem_since_epoch_seconds = 1000;
  require(ckgit::saveMirrorStatus(world.paths().state_root, "demo", config.id, status), "status saved");
  require(world.run().after.problem_since_epoch_seconds == 1000, "the same problem keeps its beginning");
  fs::remove(world.root() / "before");
  const auto recovered = world.run();
  requireDone(recovered, "the line holds");
  require(recovered.after.problem_since_epoch_seconds == 0, "it is over");
}

}  // namespace

void testMirror() {
  testAddresses();
  testPatterns();
  testRecords();
  testBranchPlan();
  testTagPlan();
  testMessages();
  testReport();
  testStore();
  testService();
  testDoctorAndDamage();
  testForecast();
  testFirstPushAndTags();
  testStoppedRefs();
  testDeletionAndRewriteSetting();
  testManualMode();
  testProblems();
  testInterruptions();
  testTakenBack();
  testParts();
  testEmptyAndDefaultBranch();
  testTwoMirrors();
  testHostileEnvironment();
  testTagMovedDuringRun();
  testTakenBackBeforePush();
  testSelectionNarrowedDuringRun();
  testOrderedTag();
  testLongNames();
  testBusyDestination();
  testNameTaken();
  testLastingProblem();
}
