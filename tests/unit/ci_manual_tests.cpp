// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Runs started by hand: what a request may say, what the owner of the queue
// makes of it, and that each request is answered exactly once.

#include <atomic>
#include <chrono>
#include <csignal>
#include <ctime>
#include <thread>

#include <sys/resource.h>
#include <sys/stat.h>

#include "ci_lab.hpp"
#include "ckgit/ci_manual.hpp"
#include "ckgit/metadata_store.hpp"

namespace {

using ckgit::CiManualAction;
using ckgit::CiManualRequest;
using ckgit::CiManualState;
using ckgit::CiRunStatus;

void require(bool condition, const std::string& message) { cilab::check(condition, "manual: " + message); }

void requireContains(const std::string& text, const std::string& part, const std::string& message) {
  require(text.find(part) != std::string::npos, message + " (got '" + text + "')");
}

constexpr const char* kSingleJob =
    "version: 1\n"
    "on: { branches: [main], tags: ['*'] }\n"
    "jobs:\n"
    "  - name: build\n"
    "    steps:\n"
    "      - run: [\"true\"]\n";

// `test` needs what `build` made; `after` needs `test`.
constexpr const char* kThreeJobs =
    "version: 2\n"
    "on: { branches: [main], tags: ['v*'] }\n"
    "pages: { job: build, path: out }\n"
    "jobs:\n"
    "  - name: lint\n"
    "    runs_on: [anywhere]\n"
    "    steps:\n"
    "      - run: [\"true\"]\n"
    "  - name: build\n"
    "    runs_on: [anywhere]\n"
    "    steps:\n"
    "      - run: [\"true\"]\n"
    "    artifacts: { name: program, paths: [out] }\n"
    "  - name: test\n"
    "    runs_on: [anywhere]\n"
    "    needs: [build]\n"
    "    needs_artifacts: [build]\n"
    "    steps:\n"
    "      - run: [\"true\"]\n";

// A server with one project "demo" whose default branch is main.
class Server : public cilab::Lab {
 public:
  explicit Server(const std::string& workflow) { head = commit(workflow); }

  std::filesystem::path work() const { return root / "work-demo"; }
  std::string inWork(std::vector<std::string> arguments) const { return git(work(), std::move(arguments)); }
  void pushRef(const std::string& ref) const { inWork({"push", "-q", "-f", "origin", ref}); }

  CiManualRequest start(const std::string& ref) const {
    CiManualRequest request;
    request.key = ckgit::newCiManualKey();
    request.project_name = "demo";
    request.ref = ref;
    return request;
  }
  CiManualRequest repeat(const std::string& run_id, CiManualAction action, const std::string& job = {}) const {
    CiManualRequest request;
    request.key = ckgit::newCiManualKey();
    request.project_name = "demo";
    request.action = action;
    request.run_id = run_id;
    request.job = job;
    return request;
  }
  CiManualRequest submit(const CiManualRequest& request) const {
    const auto stored = ckgit::submitCiManualRequest(state, request);
    require(stored.request.has_value(), "request refused: " + stored.problem);
    return *stored.request;
  }
  // What the reader finds under the request's key after the CI service had its turn.
  CiManualRequest ask(const CiManualRequest& request) const {
    submit(request);
    ckgit::handleCiManualRequests(state, repositories);
    const auto answer = ckgit::loadCiManualRequest(state, request.key);
    require(answer.has_value(), "the answer is missing");
    return *answer;
  }
  std::size_t queuedJobs() const { return ckgit::listCiQueuedJobs(state).size(); }
  // Ends everything that can run; the jobs named `failing` fail.
  void finishJobs(const std::string& failing = {}) const {
    while (const auto job = claim("primary", {"anywhere"}))
      finish(*job, !failing.empty() && job->job.workflow_job == failing ? CiRunStatus::Failure : CiRunStatus::Success);
  }
  ckgit::CiRunPlan plan(const std::string& run_id, CiManualAction action, const std::string& job = {}) const {
    return ckgit::planCiRepeat(state, repository(), run(run_id), action, job);
  }

  std::string head;
};

std::vector<std::string> namesOf(const ckgit::CiRunPlan& plan) {
  std::vector<std::string> names;
  for (const auto& job : plan.jobs) names.push_back(job.name);
  return names;
}

void testStartIsAPush() {
  const Server server(kThreeJobs);
  const std::string commit = server.head;
  const auto plan = ckgit::planCiStart(server.state, server.repository(), "demo", "main");
  require(plan.problem.empty() && plan.ref == "refs/heads/main" && plan.commit_id == commit && plan.distributed &&
              namesOf(plan) == std::vector<std::string>{"lint", "build", "test"} &&
              plan.jobs[1].runs_on == std::vector<std::string>{"anywhere"} && plan.release_tag.empty() &&
              plan.publishes_site,
          "the plan names the ref, the commit, the jobs and the site");
  require(server.queuedJobs() == 0, "planning queues nothing");

  const auto answer = server.ask(server.start("refs/heads/main"));
  require(answer.state == CiManualState::kQueued && answer.message.empty(), "the run is queued: " + answer.message);
  const auto run = ckgit::loadCiRun(server.state, "demo", answer.result_run_id);
  require(run && run->commit_id == commit && run->ref == "refs/heads/main" &&
              run->origin == ckgit::kCiOriginDashboard && run->queued_epoch_seconds != 0,
          "it builds the ref's current commit and says how it was started");
  const auto jobs = ckgit::loadCiWorkflowJobs(server.state, "demo", answer.result_run_id);
  require(jobs.size() == 3 && jobs[2].needs == std::vector<std::string>{jobs[1].job_id} && jobs[0].auto_cancel &&
              jobs[0].client_id == ckgit::kCiDashboardClient,
          "the whole graph is queued under the policy of a push");
  const auto events = ckgit::loadProjectEvents(server.state, "demo", 5);
  require(events.size() == 1 && events[0].kind == "ci-start" && events[0].client_id == ckgit::kCiDashboardClient,
          "the start is recorded");
  server.finishJobs();
  require(server.run(answer.result_run_id).status == CiRunStatus::Success &&
              server.run(answer.result_run_id).origin == ckgit::kCiOriginDashboard,
          "the record keeps how the run was started to its end");
  require(server.run(server.push(server.head)).origin.empty(), "a push has no such note");
}

void testTagsAndNames() {
  const Server server(kSingleJob);
  server.inWork({"tag", "-a", "v1", "-m", "Release notes"});
  server.inWork({"tag", "main"});  // a tag with the name of a branch
  server.pushRef("refs/tags/v1");
  server.pushRef("refs/tags/main");
  const auto plan = ckgit::planCiStart(server.state, server.repository(), "demo", "v1");
  require(plan.problem.empty() && plan.ref == "refs/tags/v1" && plan.release_tag == "v1" &&
              plan.commit_id == server.inWork({"rev-parse", "v1"}) && plan.commit_id != server.head,
          "an annotated tag is queued as the tag object, which holds the release notes");
  require(ckgit::planCiStart(server.state, server.repository(), "demo", "main").ref == "refs/heads/main",
          "a branch comes before a tag of the same name");
  require(ckgit::planCiStart(server.state, server.repository(), "demo", "refs/tags/main").release_tag == "main",
          "the full name still reaches the tag");
  for (const char* name : {"refs/heads/main~0", "main^{commit}", "refs/heads/main@{0}", "--all", "HEAD", "", "a\nb"}) {
    const auto refused = ckgit::planCiStart(server.state, server.repository(), "demo", name);
    require(!refused.problem.empty() && refused.commit_id.empty(), std::string("not a ref name: ") + name);
  }
  const std::string blob = server.inWork({"hash-object", "-w", ".ckgit/ci.yml"});
  server.inWork({"tag", "file", blob});
  server.pushRef("refs/tags/file");
  requireContains(ckgit::planCiStart(server.state, server.repository(), "demo", "file").problem,
                  "does not name a commit", "a tag of a file");
}

void testRefusals() {
  Server server(kSingleJob);
  // A branch the workflow does not build: a push would leave a skipped run, a
  // person is told at once and nothing is queued.
  server.pushRef("main:refs/heads/topic");
  auto answer = server.ask(server.start("refs/heads/topic"));
  require(answer.state == CiManualState::kRefused && server.queuedJobs() == 0, "no job for this branch");
  requireContains(answer.message, "no job for branch topic", "the reason names the branch");
  // Gone between the page and the button.
  const auto late = server.submit(server.start("refs/heads/topic"));
  server.git(server.repository(), {"update-ref", "-d", "refs/heads/topic"});
  ckgit::handleCiManualRequests(server.state, server.repositories);
  requireContains(ckgit::loadCiManualRequest(server.state, late.key)->message, "no branch topic any more", "deleted branch");
  // An unreadable workflow.
  server.commit("version: 1\njobs: 7\n");
  answer = server.ask(server.start("refs/heads/main"));
  require(answer.state == CiManualState::kRefused, "an invalid workflow is refused");
  requireContains(answer.message, "cannot be built", "invalid workflow");
  // CI switched off, and then the project deleted.
  ckgit::setProjectCiEnabled(server.state, "demo", false);
  requireContains(server.ask(server.start("refs/heads/main")).message, "CI is not enabled", "CI off");
  std::filesystem::remove_all(server.repository());
  requireContains(server.ask(server.start("refs/heads/main")).message, "does not exist any more", "deleted project");
  require(server.queuedJobs() == 0, "refusals queue nothing");
}

void testFormsAreUsedOnce() {
  const Server server(kSingleJob);
  const auto request = server.start("refs/heads/main");
  const auto first = server.ask(request);
  const auto again = server.ask(request);
  require(again.state == CiManualState::kQueued && again.result_run_id == first.result_run_id && server.queuedJobs() == 1,
          "a form sent twice leads to the same run");
  // Another form for the same work finds the run that already does it.
  const auto other = server.ask(server.start("refs/heads/main"));
  require(other.state == CiManualState::kActive && other.result_run_id == first.result_run_id && server.queuedJobs() == 1,
          "the same commit is not built twice at once");
  // The key belongs to one wish.
  auto changed = request;
  changed.ref = "refs/heads/other";
  require(!ckgit::submitCiManualRequest(server.state, changed).request, "a used form cannot ask for something else");
  // Cancelled runs do not stand in the way.
  ckgit::requestCiCancel(server.state, "demo", first.result_run_id);
  require(server.ask(server.start("refs/heads/main")).state == CiManualState::kQueued, "a cancelled run is no obstacle");

  // Nor does a run that is over, in the moment before its runner gives up the
  // claim: that moment is restored here.
  server.finishJobs();
  const auto over = server.ask(server.start("refs/heads/main"));
  const auto claim = server.claim("primary", {"anywhere"});
  require(claim && claim->job.job_id == over.result_run_id, "the run is claimed");
  for (const char* part : {"working", "leases"})
    std::filesystem::copy(server.state / "ci" / part, server.root / part, std::filesystem::copy_options::recursive);
  server.finish(*claim);
  for (const char* part : {"working", "leases"}) {
    std::filesystem::remove_all(server.state / "ci" / part);
    std::filesystem::rename(server.root / part, server.state / "ci" / part);
  }
  require(ckgit::listCiClaims(server.state).size() == 1, "the claim is still there");
  require(server.ask(server.start("refs/heads/main")).state == CiManualState::kQueued, "a run that is over is no obstacle");

  // Forms do not live for ever, and only our own keys are accepted.
  const std::uint64_t now = 1800000000;
  require(ckgit::ciManualKeyProblem(ckgit::newCiManualKey(), static_cast<std::uint64_t>(std::time(nullptr))).empty(),
          "a fresh key is valid");
  const std::string key = "00001800000000000000-0123abcd";
  require(ckgit::ciManualKeyProblem(key, now).empty(), "a key carries its time");
  require(!ckgit::ciManualKeyProblem(key, now + ckgit::kCiManualFormSeconds + 1).empty(), "an old page");
  require(!ckgit::ciManualKeyProblem(key, now - 3600).empty(), "a page from the future");
  for (const std::string& bad : {std::string(), std::string("x"), std::string("../../../etc/passwd"), key + "0"})
    require(!ckgit::ciManualKeyProblem(bad, now).empty(), "not a key: " + bad);
}

void testRestarts() {
  const Server server(kThreeJobs);
  // Not looked at before the restart: the file is all it takes.
  const auto request = server.submit(server.start("refs/heads/main"));
  require(request.state == CiManualState::kWaiting && server.queuedJobs() == 0, "nothing happens in the dashboard");
  auto answered = ckgit::handleCiManualRequests(server.state, server.repositories);
  require(answered.size() == 1 && answered[0].state == CiManualState::kQueued, "handled after the restart");
  require(ckgit::handleCiManualRequests(server.state, server.repositories).empty(), "handled once");
  const std::size_t jobs = server.queuedJobs();

  // Interrupted after the run was queued and before the answer was written:
  // the file still says "taken", with the id of the run.
  const auto file = server.state / "ci" / "requests" / (request.key + ".ini");
  std::string content;
  {
    std::ifstream input(file);
    content.assign(std::istreambuf_iterator<char>(input), {});
  }
  const auto rewrite = [&](const std::string& run_id) {
    std::string taken = content;
    taken.replace(taken.find("state=queued"), 12, "state=taken");
    taken.replace(taken.find(answered[0].result_run_id), run_id.size(), run_id);
    std::ofstream(file, std::ios::trunc) << taken;
  };
  const std::string run_id = answered[0].result_run_id;
  rewrite(run_id);
  auto finished = ckgit::handleCiManualRequests(server.state, server.repositories);
  require(finished.size() == 1 && finished[0].state == CiManualState::kQueued && finished[0].result_run_id == run_id &&
              server.queuedJobs() == jobs,
          "a run that was queued is not queued again");

  // Interrupted before it was queued: it gets the id that was chosen.
  for (const auto& job : ckgit::listCiQueuedJobs(server.state)) ckgit::requestCiCancel(server.state, "demo", job.parent_run_id);
  const std::string chosen = ckgit::generateCiId();
  rewrite(chosen);
  finished = ckgit::handleCiManualRequests(server.state, server.repositories);
  require(finished.size() == 1 && finished[0].state == CiManualState::kQueued && finished[0].result_run_id == chosen &&
              ckgit::loadCiRun(server.state, "demo", chosen),
          "a run that was not queued is queued now");

  // Nobody waits for a run that was asked for a day ago.
  const auto forgotten = server.submit(server.start("refs/heads/main"));
  finished = ckgit::handleCiManualRequests(server.state, server.repositories,
                                           forgotten.requested_epoch_seconds + ckgit::kCiManualFormSeconds + 1);
  require(finished.size() == 1 && finished[0].state == CiManualState::kRefused, "a request too old is refused");
  // Answers go away when no form can ask for them any more.
  ckgit::handleCiManualRequests(server.state, server.repositories,
                                forgotten.requested_epoch_seconds + 2 * ckgit::kCiManualAnswerSeconds);
  require(std::filesystem::is_empty(server.state / "ci" / "requests"), "old answers are removed");
}

void testLimits() {
  const Server server(kSingleJob);
  // Requests nobody handles.
  for (std::size_t index = 0; index < ckgit::kMaximumOpenCiManualRequests; ++index)
    server.submit(server.start("refs/heads/main"));
  const auto refused = ckgit::submitCiManualRequest(server.state, server.start("refs/heads/main"));
  require(!refused.request, "too many unanswered requests");
  requireContains(refused.problem, "ck-ci-runner.service", "the reason says where to look");
  ckgit::handleCiManualRequests(server.state, server.repositories);
  require(server.queuedJobs() == 1, "they all lead to one run");

  // Runs nobody executes: every tag is work of its own.
  std::vector<CiManualRequest> answers;
  for (std::size_t index = 0; index < ckgit::kMaximumWaitingCiManualRuns; ++index) {
    const std::string tag = "v" + std::to_string(index);
    server.inWork({"tag", tag});
    server.pushRef("refs/tags/" + tag);
    answers.push_back(server.ask(server.start("refs/tags/" + tag)));
  }
  require(answers.back().state == CiManualState::kRefused && answers.front().state == CiManualState::kQueued &&
              server.queuedJobs() == ckgit::kMaximumWaitingCiManualRuns,
          "the runs that wait are limited");
  requireContains(answers.back().message, "already waiting", "limit of waiting runs");
}

void testRepeats() {
  const Server server(kThreeJobs);
  const auto first = server.ask(server.start("refs/heads/main")).result_run_id;
  requireContains(server.plan(first, CiManualAction::kRerun).problem, "not over yet", "an active run");
  server.finishJobs("test");
  require(server.run(first).status == CiRunStatus::Failure, "the first run failed");

  auto plan = server.plan(first, CiManualAction::kRerun);
  require(plan.problem.empty() && plan.jobs.size() == 3 && plan.reused.empty() && plan.publishes_site &&
              plan.commit_id == server.head,
          "all jobs again: " + plan.problem);
  // The site itself is not kept, so the job that builds it runs again, too.
  plan = server.plan(first, CiManualAction::kRerunFailed);
  require(namesOf(plan) == std::vector<std::string>{"build", "test"} && plan.reused == std::vector<std::string>{"lint"} &&
              plan.publishes_site,
          "the failed jobs, and what they need, again: " + plan.problem);
  plan = server.plan(first, CiManualAction::kRerunJob, "lint");
  require(namesOf(plan) == std::vector<std::string>{"lint"} && !plan.publishes_site, "one job alone publishes nothing");
  requireContains(server.plan(first, CiManualAction::kRerunJob, "deploy").problem, "deploy", "a job that is not there");

  // The new run has the id that was chosen, and both name each other.
  const auto answer = server.ask(server.repeat(first, CiManualAction::kRerunFailed));
  require(answer.state == CiManualState::kQueued, "repeated: " + answer.message);
  const auto second = server.run(answer.result_run_id);
  require(second.rerun_of == first && second.origin == ckgit::kCiOriginDashboard && second.commit_id == server.head,
          "the new run names the old one and how it was started");
  require(ckgit::loadCiWorkflowJobs(server.state, "demo", second.run_id).size() == 2, "it has the two jobs");
  const auto events = ckgit::loadProjectEvents(server.state, "demo", 5);
  require(!events.empty() && events.back().kind == "ci-rerun", "an event is written");
  // While it runs, asking again shows it, for the same or for fewer jobs.
  auto again = server.ask(server.repeat(first, CiManualAction::kRerunFailed));
  require(again.state == CiManualState::kActive && again.result_run_id == second.run_id, "not twice at once");
  again = server.ask(server.repeat(first, CiManualAction::kRerunJob, "test"));
  require(again.state == CiManualState::kActive && again.result_run_id == second.run_id, "nor a part of it");
  server.finishJobs();
  require(server.run(second.run_id).status == CiRunStatus::Success, "the repaired run succeeds");
  requireContains(server.ask(server.repeat(second.run_id, CiManualAction::kRerunFailed)).message, "no failed job",
                  "nothing failed");

  // Interrupted after it was queued: found by its id, not queued again.
  auto taken = server.ask(server.repeat(second.run_id, CiManualAction::kRerun));
  require(taken.state == CiManualState::kQueued && server.run(taken.result_run_id).rerun_of == first,
          "a repetition of a repetition names the first run");
  const auto file = server.ci("requests/" + taken.key + ".ini");
  server.setField(file, "state", "taken");
  const auto jobs = server.queuedJobs();
  const auto finished = ckgit::handleCiManualRequests(server.state, server.repositories);
  require(finished.size() == 1 && finished[0].state == CiManualState::kQueued &&
              finished[0].result_run_id == taken.result_run_id && server.queuedJobs() == jobs,
          "a repetition is queued once");
  server.finishJobs();
}

void testRepeatsRefused() {
  Server server(kThreeJobs);
  server.inWork({"tag", "v1"});
  server.pushRef("refs/tags/v1");
  const auto release = server.ask(server.start("refs/tags/v1")).result_run_id;
  server.finishJobs("lint");
  require(server.plan(release, CiManualAction::kRerun).release_tag == "v1", "a tag's run publishes its release");
  // The tag moved on: the old commit can be built, but it is not that release.
  const auto next = server.commit(kThreeJobs);
  server.tag("v1", next);
  require(server.plan(release, CiManualAction::kRerun).release_tag.empty(), "a tag that moved is not released again");

  // A run that was skipped has nothing to repeat.
  server.pushRef("main:refs/heads/side");
  const auto skipped = server.push(next, "refs/heads/side");
  server.finishJobs();
  require(server.run(skipped).status == CiRunStatus::Skipped, "no job for this branch");
  requireContains(server.plan(skipped, CiManualAction::kRerun).problem, "no job for branch side", "a skipped run");

  // The branch is gone and with it the commit.
  server.commit(kThreeJobs, "demo", "topic");
  server.commit("version: 2\non: { branches: ['*'] }\njobs:\n  - name: only\n    runs_on: [anywhere]\n    steps:\n"
                "      - run: [make]\n", "demo", "topic");
  const auto topic = server.ask(server.start("refs/heads/topic")).result_run_id;
  require(!topic.empty(), "topic runs");
  server.finishJobs("only");
  const auto request = server.submit(server.repeat(topic, CiManualAction::kRerun));
  server.git(server.repository(), {"update-ref", "-d", "refs/heads/topic"});
  server.git(server.repository(), {"-c", "gc.reflogExpire=now", "gc", "-q", "--prune=now"});
  ckgit::handleCiManualRequests(server.state, server.repositories);
  requireContains(ckgit::loadCiManualRequest(server.state, request.key)->message, "not in the repository any more",
                  "a pruned commit");
  requireContains(server.ask(server.repeat(ckgit::generateCiId(), CiManualAction::kRerun)).message, "does not exist",
                  "an unknown run");
  require(server.queuedJobs() == 0, "refusals queue nothing");
}

void testService() {
  const Server server(kSingleJob);
  std::atomic<int> answers{0};
  {
    ckgit::CiManualService service(server.state, server.repositories, [&](const CiManualRequest&) { ++answers; },
                                   [](const std::string&) {});
    const auto request = server.submit(server.start("refs/heads/main"));
    for (int waited = 0; waited < 500; ++waited) {
      if (!ckgit::ciManualRequestIsOpen(*ckgit::loadCiManualRequest(server.state, request.key))) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    require(ckgit::loadCiManualRequest(server.state, request.key)->state == CiManualState::kQueued,
            "a request is answered as it arrives");
  }
  require(answers == 1, "and reported once");
}

// The service writes its answers into the directory it watches. When that
// fails, its own attempt must not be what wakes it for the next one.
void testServiceOnAFullDisk() {
  const Server server(kSingleJob);
  const auto directory = ckgit::ensureCiManualDirectory(server.state);
  server.submit(server.start("refs/heads/main"));
  const auto changed = [&] {
    struct stat status {};
    require(::stat(directory.c_str(), &status) == 0, "stat");
#ifdef __APPLE__
    return std::pair(status.st_mtimespec.tv_sec, status.st_mtimespec.tv_nsec);
#else
    return std::pair(status.st_mtim.tv_sec, status.st_mtim.tv_nsec);
#endif
  };
  // A file-size limit of nothing refuses every write, as a full disk does.
  const auto earlier = std::signal(SIGXFSZ, SIG_IGN);
  rlimit limit{};
  require(::getrlimit(RLIMIT_FSIZE, &limit) == 0, "getrlimit");
  const rlimit nothing{0, limit.rlim_max};
  require(::setrlimit(RLIMIT_FSIZE, &nothing) == 0, "setrlimit");
  int attempts = 0;
  std::atomic<int> failures{0};
  {
    ckgit::CiManualService service(server.state, server.repositories, [](const CiManualRequest&) {},
                                   [&](const std::string&) { ++failures; });
    auto last = changed();
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < end) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      if (const auto now = changed(); now != last) {
        ++attempts;
        last = now;
      }
    }
  }
  const bool restored = ::setrlimit(RLIMIT_FSIZE, &limit) == 0;
  std::signal(SIGXFSZ, earlier);
  require(restored, "setrlimit back");
  require(failures == 1 && attempts <= 4, "a failed pass is followed by a pause, not by the next at once: " +
                                              std::to_string(attempts) + " changes, " + std::to_string(failures) + " reports");
}

void testDamagedRequests() {
  const Server server(kSingleJob);
  const auto directory = ckgit::ensureCiManualDirectory(server.state);
  const auto request = server.submit(server.start("refs/heads/main"));
  const auto good = directory / (request.key + ".ini");
  std::string content;
  {
    std::ifstream input(good);
    content.assign(std::istreambuf_iterator<char>(input), {});
  }
  std::filesystem::remove(good);
  const auto place = [&](const std::string& name, const std::string& text) {
    std::ofstream(directory / name) << text;
    require(chmod((directory / name).c_str(), 0600) == 0, "chmod");
  };
  const auto replaced = [&](const std::string& from, const std::string& to) {
    std::string text = content;
    text.replace(text.find(from), from.size(), to);
    return text;
  };
  place(ckgit::newCiManualKey() + ".ini", content);  // a name that is not its key
  place(ckgit::newCiManualKey() + ".ini", "");
  place("notes.txt", "hello");
  place(request.key + ".ini", replaced("project=demo", "project=../demo"));
  require(ckgit::handleCiManualRequests(server.state, server.repositories).empty(), "nothing of this is a request");
  place(request.key + ".ini", replaced("action=start", "action=delete"));
  require(ckgit::handleCiManualRequests(server.state, server.repositories).empty(), "an unknown action is no request");
  std::filesystem::remove(directory / (request.key + ".ini"));
  std::filesystem::create_symlink("/etc/hosts", directory / (request.key + ".ini"));
  require(ckgit::handleCiManualRequests(server.state, server.repositories).empty() && server.queuedJobs() == 0,
          "a link is not followed");
  const auto unreadable = ckgit::newCiManualKey() + ".ini";
  place(unreadable, content);
  require(chmod((directory / unreadable).c_str(), 0666) == 0, "chmod");
  place(ckgit::newCiManualKey() + ".ini", std::string(64 * 1024, 'x'));
  const auto next = server.submit(server.start("refs/heads/main"));
  require(ckgit::ciManualRequestIsOpen(next) && ckgit::handleCiManualRequests(server.state, server.repositories).size() == 1 &&
              server.queuedJobs() == 1, "damaged files keep nobody from starting a run");
}

}  // namespace

void testCiManual() {
  testStartIsAPush();
  testTagsAndNames();
  testRefusals();
  testFormsAreUsedOnce();
  testRestarts();
  testLimits();
  testRepeats();
  testRepeatsRefused();
  testService();
  testServiceOnAFullDisk();
  testDamagedRequests();
}
