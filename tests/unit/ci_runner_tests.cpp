// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_runner.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "ckgit/ci_store.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/process.hpp"

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci runner: " + message);
}

class RunnerFixture {
 public:
  RunnerFixture() {
    const char* configured_tmp = std::getenv("TMPDIR");
    require(configured_tmp && *configured_tmp, "TMPDIR must be explicitly selected");
    auto pattern = (std::filesystem::path(configured_tmp) / "ckgit-ci-runner-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    require(mkdtemp(writable.data()) != nullptr, "could not create isolated fixture");
    root = writable.data();
    repo = root / "repo";
    state = root / "state";
    build = root / "build";
    std::filesystem::create_directories(repo);
    std::filesystem::create_directories(state);
    require(chmod(state.c_str(), 0700) == 0, "could not secure fixture state");
    git({"-c", "init.defaultBranch=main", "init", "-q"});
  }
  ~RunnerFixture() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }

  void git(std::initializer_list<std::string> arguments) {
    std::vector<std::string> command{"git", "-C", repo.string()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto result = ckgit::runProcess(command, std::chrono::seconds(20));
    if (result.exit_code != 0 || result.timed_out) {
      throw std::runtime_error("test git failed: " + result.output);
    }
  }

  // Commits `content` at .ckgit/ci.yml (or `path` when given) and returns the commit id.
  std::string commit(const std::string& content, const std::string& path = ".ckgit/ci.yml") {
    const std::filesystem::path file = repo / path;
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file) << content;
    git({"add", "-A"});
    git({"-c", "user.email=t@example.invalid", "-c", "user.name=Test", "commit", "-q", "-m", "workflow"});
    const auto rev = ckgit::runProcess({"git", "-C", repo.string(), "rev-parse", "HEAD"},
                                       std::chrono::seconds(10));
    require(rev.exit_code == 0, "rev-parse failed");
    std::string id = rev.output;
    while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
    return id;
  }

  ckgit::CiRunnerOptions options(const std::string& commit_id) {
    ckgit::CiRunnerOptions opts;
    opts.repository = repo / ".git";
    opts.commit_id = commit_id;
    opts.project_name = "demo";
    opts.ref = "refs/heads/main";
    opts.state_root = state;
    opts.build_root = build;
    opts.timeout_seconds = 30;
    return opts;
  }

  std::filesystem::path stepLog(const ckgit::CiRunRecord& record, int index) const {
    return state / "ci" / "runs" / "demo" / record.run_id / "steps" / (std::to_string(index) + ".log");
  }

  std::filesystem::path root, repo, state, build;
};

std::string readFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The absolute path of this very test binary, so a workflow step can
// re-invoke it (with --loopback-probe; see test_main.cpp) without depending
// on an external tool like `nc` being on the runner's scrubbed PATH.
std::string thisExecutablePath() {
#if defined(__linux__)
  return std::filesystem::canonical("/proc/self/exe").string();
#elif defined(__APPLE__)
  char buffer[4096];
  uint32_t size = sizeof(buffer);
  if (_NSGetExecutablePath(buffer, &size) != 0) throw std::runtime_error("executable path buffer too small");
  return std::filesystem::canonical(buffer).string();
#else
  throw std::runtime_error("thisExecutablePath is not implemented on this platform");
#endif
}

// Prefixes every line of `text` (assumed to already end in a newline) with
// `indent` spaces, so a multi-line shell script can be embedded as a `|`
// block-literal scalar in a workflow string built in C++, without juggling
// nested YAML/shell quoting for a script that itself contains quotes or
// interpolates absolute paths.
std::string indentBlock(const std::string& text, std::size_t indent) {
  const std::string prefix(indent, ' ');
  std::string out;
  std::size_t start = 0;
  while (start < text.size()) {
    const std::size_t newline = text.find('\n', start);
    const std::size_t end = newline == std::string::npos ? text.size() : newline;
    out += prefix;
    out.append(text, start, end - start);
    out += '\n';
    if (newline == std::string::npos) break;
    start = newline + 1;
  }
  return out;
}

void testSuccess() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - name: greet\n"
      "        run: echo hello-from-ci; echo execution 1,windows,x64,lpac,denied,4294967296,64,60\n"
      "      - run: [true]\n");
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id));
  require(record.status == ckgit::CiRunStatus::Success,
          "a passing workflow succeeds (detail=" + record.detail + ")");
  require(record.steps.size() == 2, "both steps recorded");
  require(record.execution && record.execution->memory_bytes == 0 && record.execution->process_limit == 0 &&
      record.execution->timeout_seconds == fixture.options(id).timeout_seconds, "POSIX reports applied step bounds without invented memory/process caps");
#ifdef __APPLE__
  require(record.execution->platform == "macos" && record.execution->isolation == "none" &&
      record.execution->network == "unrestricted", "macOS reports its actual unisolated development execution");
#elif defined(__linux__)
  require(record.execution->platform == "linux" &&
      (record.execution->isolation == "linux-namespaces" ||
       (record.execution->isolation == "none" && record.execution->network == "unrestricted")),
      "Linux reports actual child namespace creation or explicit degraded execution");
#endif
  require(record.steps[0].name == "greet" && record.steps[0].exit_code == 0, "first step ok");
  require(readFile(fixture.stepLog(record, 0)).find("hello-from-ci") != std::string::npos,
          "the step's output is captured to its log");
  const auto runs = ckgit::loadCiRuns(fixture.state, "demo");
  require(runs.size() == 1 && runs[0].status == ckgit::CiRunStatus::Success, "the run is persisted");
  require(runs[0].execution == record.execution, "POSIX execution properties are persisted");
}

void testFailureStops() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: sh -ec 'exit 3'\n"
      "      - run: echo should-not-run\n");
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id));
  require(record.status == ckgit::CiRunStatus::Failure, "a non-zero step fails the run");
  require(record.steps.size() == 1, "the run stops at the first failing step");
  require(record.steps[0].exit_code == 3, "the exit code is recorded");
}

void testTimeout() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: slow\n"
      "    steps:\n"
      "      - run: [sleep, '30']\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.timeout_seconds = 1;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Timeout, "a step over budget times out");
  require(record.steps.size() == 1 && record.steps[0].timed_out, "the timeout is recorded on the step");
  require(record.execution && record.execution->timeout_seconds == 1, "timeout retains the child setup report");
}

void testOutputCap() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: noisy\n"
      "    steps:\n"
      "      - run: sh -ec \"head -c 200000 /dev/zero | tr '\\\\0' x\"\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.max_log_bytes = 4096;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success, "a noisy step still succeeds");
  require(record.steps.size() == 1 && record.steps[0].output_truncated, "the log is marked truncated");
  const auto size = std::filesystem::file_size(fixture.stepLog(record, 0));
  require(size <= opts.max_log_bytes, "the captured log does not exceed the cap");
}

// D2/WP2: even with the LAN denied by default, a step must still reach
// 127.0.0.1/::1 (its own local server, database, or test fixture). Before the
// fix a freshly unshared network namespace left loopback down, so this step
// would fail with status Failure on any host where namespaces are actually
// enforced (Linux with unprivileged user namespaces enabled); in degraded
// mode (macOS, or namespaces unavailable) the step runs unsandboxed and the
// assertion holds trivially. Either way, a real regression shows up as
// CiRunStatus::Failure here, not just as a warning on stderr.
void testLoopbackInsideSandbox() {
  // Skip when this test binary is itself already executing as a CI step:
  // CKGIT_CI is set only by our own runner's buildEnv, so this precisely
  // detects "running nested inside ck-ci-runnerd", not GitHub Actions (which
  // sets CI but not CKGIT_CI) or an ordinary local `make check`. A nested
  // step's own enterSandbox rebinds /mnt to its own scratch, so this
  // process's self-referencing path (resolved under the outer step's /mnt)
  // would no longer exist inside the nested step -- a property of self-
  // reference under a floating bind mount, not of the loopback fix itself.
  // The fix is still exercised for real: the outer step needs working
  // loopback for the other integration scripts (control_socket.sh,
  // dashboard.sh, ...), which run in the outer step's own already-unshared
  // namespace rather than spawning a further nested one.
  if (std::getenv("CKGIT_CI") != nullptr) return;
  RunnerFixture fixture;
  const std::string self = thisExecutablePath();
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [\"" +
      self + "\", \"--loopback-probe\"]\n");
  ckgit::CiSandboxReport sandbox;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id), &sandbox);
  // Some hosted kernels permit the namespace but deny bringing lo up inside
  // it. That platform constraint is reported by the runner; the isolated
  // loopback behavior is exercised only where the capability exists.
  if (sandbox.network_isolated && !sandbox.loopback_available) return;
  require(record.status == ckgit::CiRunStatus::Success,
          "a step reaches loopback with the LAN denied (namespaces_available=" +
              std::string(sandbox.namespaces_available ? "true" : "false") +
              ", loopback_available=" + std::string(sandbox.loopback_available ? "true" : "false") + ")");
}

// D6/WP3: a step must not be able to see or write the service tree directly
// by absolute path — the private state root, the CI build root (other runs'
// scratch), and another project's cache — only its own checkout and its own
// declared cache. Each marker file below is planted outside anything this
// workflow references; if masking works, every `test ! -e` holds and the
// step (and so the run) succeeds, and if D6 regresses, one of them is
// visible again and the run fails. Meaningless without a real mount
// namespace (degraded mode never attempts any masking at all, so the
// markers would trivially still be visible there), so it is skipped rather
// than asserted in that case.
void testServiceTreeMasked() {
  RunnerFixture fixture;
  // Directly under state_root, not under state_root/ci/...: that subtree is
  // the runner's own (spool, runs, projects), which requires every directory
  // in it to be private (0700) -- a marker planted there under an ordinary
  // mkdir would collide with that check rather than testing masking.
  const std::filesystem::path state_marker = fixture.state / "marker";
  { std::ofstream(state_marker) << "secret"; }
  const std::filesystem::path sibling_run = fixture.build / "another-run";
  std::filesystem::create_directories(sibling_run);
  const std::filesystem::path build_marker = sibling_run / "marker";
  { std::ofstream(build_marker) << "secret"; }
  const std::filesystem::path cache_root = fixture.root / "cache";
  const std::filesystem::path other_cache_marker = cache_root / "other-project" / "ccache" / "marker";
  std::filesystem::create_directories(other_cache_marker.parent_path());
  { std::ofstream(other_cache_marker) << "secret"; }

  const std::string script = "test ! -e \"" + state_marker.string() +
                             "\"\n"
                             "test ! -e \"" +
                             build_marker.string() +
                             "\"\n"
                             "test ! -e \"" +
                             other_cache_marker.string() +
                             "\"\n"
                             "test -f .ckgit/ci.yml\n"
                             "echo mask-ok\n";
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - script: |\n" +
      indentBlock(script, 10));
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.cache_root = cache_root;  // exercises the hide list's cache_root entry too
  ckgit::CiSandboxReport sandbox;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts, &sandbox);
  if (!sandbox.namespaces_available) return;  // degraded mode: no masking is attempted at all
  if (!sandbox.filesystem_masked) return;  // host kernel denied the tmpfs masking primitive
  require(record.status == ckgit::CiRunStatus::Success,
          "the service tree is masked inside a step (filesystem_masked=" +
              std::string(sandbox.filesystem_masked ? "true" : "false") + ", detail=" + record.detail + ")");
}

// D6/WP3: a persistent cache must still land at, and be readable back from,
// its real cache_root/<project>/<name> path on the host — proving the bind
// enterSandbox establishes actually carries writes through, not just that
// the fixed CKGIT_CACHE_CCACHE path resolves to *something*. A second,
// separate run then reads the same content back through the same fixed
// path, proving persistence across runs, not merely within one run's scratch.
void testCacheStillPersists() {
  RunnerFixture fixture;
  const std::filesystem::path cache_root = fixture.root / "cache";
  const std::string write_id = fixture.commit(
      "version: 1\n"
      "cache:\n"
      "  - ccache\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - script: |\n" +
      indentBlock("printf ok > \"$CKGIT_CACHE_CCACHE/marker\"\n", 10));
  ckgit::CiRunnerOptions write_opts = fixture.options(write_id);
  write_opts.cache_root = cache_root;
  const ckgit::CiRunRecord first = ckgit::runCiWorkflow(write_opts);
  require(first.status == ckgit::CiRunStatus::Success, "a step can write to its persistent cache");
  const std::filesystem::path persisted = cache_root / "demo" / "ccache" / "marker";
  require(readFile(persisted) == "ok", "the write landed at the real, persistent cache_root path");

  const std::string read_id = fixture.commit(
      "version: 1\n"
      "cache:\n"
      "  - ccache\n"
      "jobs:\n"
      "  - name: check\n"
      "    steps:\n"
      "      - script: |\n" +
      indentBlock("test \"$(cat \"$CKGIT_CACHE_CCACHE/marker\")\" = ok\n", 10));
  ckgit::CiRunnerOptions read_opts = fixture.options(read_id);
  read_opts.cache_root = cache_root;
  const ckgit::CiRunRecord second = ckgit::runCiWorkflow(read_opts);
  require(second.status == ckgit::CiRunStatus::Success,
          "a separate run reads back the same cache content through the same fixed path");
}

void testSkippedWithoutWorkflow() {
  RunnerFixture fixture;
  const std::string id = fixture.commit("just a readme\n", "README.md");
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id));
  require(record.status == ckgit::CiRunStatus::Skipped, "a commit with no workflow is skipped");
  require(!record.execution, "a skipped workflow has no applied execution properties");
}

void testRunIdReusedFromOptions() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.run_id = "00000000000000000777-1a2b3c4d";
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success, "the run still succeeds");
  require(record.run_id == "00000000000000000777-1a2b3c4d",
          "a caller-supplied run_id is reused rather than a fresh one minted");
}

void testCancelledBeforeStart() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: echo should-not-run\n");
  const std::string run_id = "00000000000000000888-deadbeef";
  // Mirrors enqueueCiJob: the dashboard's Pending record (and thus the run
  // directory a cancel marker needs) exists before the runner ever claims the
  // job.
  ckgit::prepareCiRunDirectory(fixture.state, "demo", run_id);
  require(ckgit::requestCiCancel(fixture.state, "demo", run_id), "cancel accepted while still queued");

  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.run_id = run_id;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Cancelled, "a pre-cancelled job records Cancelled");
  require(record.run_id == run_id, "the cancelled record is the same run_id, not a fresh one");
  require(record.steps.empty(), "no step ever ran: the workflow was never parsed or checked out");
  require(!ckgit::isCiCancelRequested(fixture.state, "demo", run_id),
          "the marker is cleared once the run reaches a terminal state");
}

void testBranchTrigger() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "on: { branches: [release] }\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.ref = "refs/heads/main";  // not a trigger branch
  require(ckgit::runCiWorkflow(opts).status == ckgit::CiRunStatus::Skipped,
          "a non-trigger branch is skipped");
  opts.ref = "refs/heads/release";
  require(ckgit::runCiWorkflow(opts).status == ckgit::CiRunStatus::Success, "a trigger branch runs");
}

void testDefaultBranchTrigger() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.ref = "refs/heads/feature";  // not the repository's default branch (main)
  require(ckgit::runCiWorkflow(opts).status == ckgit::CiRunStatus::Skipped,
          "without on:, a non-default branch is skipped");
  opts.ref = "refs/heads/main";
  require(ckgit::runCiWorkflow(opts).status == ckgit::CiRunStatus::Success,
          "without on:, the default branch runs");
}

// A project may list itself as a sister with an explicit ref: that ref's
// tree lands at ../<name> beside the checkout, exported as
// CKGIT_SISTER_<NAME>. Without a ref the run is refused before any step.
void testSelfSister() {
  RunnerFixture fixture;
  fixture.commit("other-branch\n", "marker.txt");
  fixture.git({"branch", "other"});
  const std::string id = fixture.commit(
      "version: 1\n"
      "sisters:\n"
      "  - name: demo\n"
      "    ref: other\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: grep -q other-branch \"$CKGIT_SISTER_DEMO/marker.txt\" && grep -q other-branch ../demo/marker.txt\n");
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id));
  require(record.status == ckgit::CiRunStatus::Success,
          "a self-sister with a ref is materialised beside the checkout (detail=" + record.detail + ")");

  const std::string bare = fixture.commit(
      "version: 1\n"
      "sisters: [demo]\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  const ckgit::CiRunRecord refused = ckgit::runCiWorkflow(fixture.options(bare));
  require(refused.status == ckgit::CiRunStatus::Error &&
              refused.detail.find("can list itself as a sister only with an explicit ref") != std::string::npos,
          "a self-sister without a ref is refused (detail=" + refused.detail + ")");
}

void testArtifacts() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p out && printf hello-artifact > out/file.txt'\n"
      "    artifacts:\n"
      "      name: bundle\n"
      "      paths: [out]\n");
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id));
  require(record.status == ckgit::CiRunStatus::Success, "the run succeeds");
  require(record.artifacts.size() == 1, "one artifact is recorded");
  require(record.artifacts[0].name == "bundle" && record.artifacts[0].note.empty(),
          "the artifact is stored without a note");
  require(record.artifacts[0].bytes > 0 && record.artifacts[0].sha256.size() == 64,
          "the artifact has a size and a checksum");
  require(record.artifacts[0].expires_epoch_seconds > record.artifacts[0].created_epoch_seconds,
          "an ephemeral artifact expires in the future");
  const auto blob = ckgit::readCiArtifact(fixture.state, "demo", record.run_id, "bundle", 1u << 20);
  require(blob.has_value() && !blob->empty(), "the artifact bundle is downloadable");
  const auto runs = ckgit::loadCiRuns(fixture.state, "demo");
  require(runs.size() == 1 && runs[0].artifacts.size() == 1 && runs[0].artifacts[0].name == "bundle",
          "the run loads with its artifact for the dashboard");
}

void testArtifactOverCap() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: big\n"
      "    steps:\n"
      "      - run: sh -ec 'head -c 100000 /dev/zero > big.bin'\n"
      "    artifacts:\n"
      "      paths: [big.bin]\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.artifact_max_bytes = 4096;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success, "the build still succeeds");
  require(record.artifacts.size() == 1 && !record.artifacts[0].note.empty(),
          "an over-cap artifact is recorded with a note");
  require(record.artifacts[0].bytes == 0, "an over-cap artifact stores no bytes");
  require(!ckgit::readCiArtifact(fixture.state, "demo", record.run_id, "big", 1u << 20).has_value(),
          "an over-cap artifact has no downloadable bundle");
}

void testOutputSymlinkBoundaries() {
  for (const std::string attack : {"operand", "nested", "checkout", "staging", "pages"}) {
    RunnerFixture fixture;
    const auto outside = fixture.root / "outside";
    std::filesystem::create_directory(outside);
    std::ofstream(outside / "secret") << "broker-private-sentinel";
    std::ofstream(outside / "index.html") << "broker-private-page";
    const std::string script = attack == "checkout"
        ? "mv \"$PWD\" ../original-src; ln -s \"$OUTSIDE\" ../src"
        : attack == "staging" ? "mkdir out; echo build > out/file; ln -s \"$OUTSIDE\" ../.outputs"
        : attack == "nested" ? "mkdir -p out/sub; echo ok > out/file; ln -s \"$OUTSIDE/secret\" out/sub/link"
        : "ln -s \"$OUTSIDE\" out";
    const auto id = fixture.commit("version: 1\n" +
        std::string(attack == "pages" ? "pages: { path: out }\n" : "") +
        "jobs:\n  - name: build\n    steps:\n      - run: sh -ec '" + script + "'\n" +
        (attack == "pages" ? "" : "    artifacts:\n      name: leak\n      paths: [" +
          std::string(attack == "checkout" ? "secret"
                      : (attack == "staging" || attack == "nested") ? "out"
                      : "out/secret") + "]\n"));
    auto options = fixture.options(id);
    options.extra_env.push_back("OUTSIDE="+outside.string());
    options.pages_root = fixture.root / "pages";
    const auto record = ckgit::runCiWorkflow(options);
    require(record.steps.size() == 1 && record.steps[0].exit_code == 0, "output attack fixture executed");
    require(!ckgit::readCiArtifact(fixture.state,"demo",record.run_id,"leak",1u<<20), "symlink output did not leak broker files");
    require(!ckgit::currentPagesVersion(options.pages_root,"demo"), "symlink Pages root did not publish broker files");
    require(readFile(outside/"secret") == "broker-private-sentinel" && !std::filesystem::exists(outside/"leak.tar"),
            "artifact staging did not write outside the workspace");
  }
}

void testReleaseOnTag() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p dist && printf installer > dist/app.bin'\n"
      "    artifacts:\n"
      "      name: app\n"
      "      paths: [dist]\n");
  fixture.git({"tag", "v1.0.0"});
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.ref = "refs/tags/v1.0.0";
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success, "the tag build succeeds");
  const auto runs = ckgit::loadCiRuns(fixture.state, "demo");
  require(runs.size() == 1 && runs[0].artifacts.empty(),
          "a tag build's run holds no ephemeral artifacts (they became the release)");
  const auto releases = ckgit::loadReleases(fixture.state, "demo");
  require(releases.size() == 1 && releases[0].tag == "v1.0.0", "the release is recorded under its tag");
  require(releases[0].assets.size() == 1 && releases[0].assets[0].name == "app" &&
              releases[0].assets[0].expires_epoch_seconds == 0,
          "the release asset is durable");
  // D1/WP1: this is the exact dashboard-visible contract that a same-named
  // "release" artifact used to break (a release with no visible assets). Bytes
  // and a well-formed sha256 prove the sidecar was written and not silently
  // overwritten by the release record in the same directory.
  const ckgit::CiArtifactRecord& asset = releases[0].assets[0];
  require(asset.bytes > 0, "the release asset records a non-zero byte count");
  require(asset.sha256.size() == 64 &&
              asset.sha256.find_first_not_of("0123456789abcdef") == std::string::npos,
          "the release asset records a 64-hex sha256");
  const auto blob = ckgit::readCiReleaseAsset(fixture.state, "demo", "v1.0.0", "app", 1u << 20);
  require(blob.has_value() && !blob->empty(), "the release asset is downloadable");
  require(blob->size() == asset.bytes, "the downloaded asset size matches its recorded byte count");
}

// D1/WP1: a workflow that names its artifact "release" is rejected by the
// parser before the runner ever executes a step, so a tag build cannot
// silently produce a release with a clobbered record.
void testReleaseArtifactNamedReleaseRejected() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p dist && printf x > dist/app.bin'\n"
      "    artifacts:\n"
      "      name: release\n"
      "      paths: [dist]\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.ref = "refs/tags/v1.0.0";
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Error, "a workflow naming its artifact 'release' errors out");
  require(ckgit::loadReleases(fixture.state, "demo").empty(), "no release is published for the rejected workflow");
}

void testReleaseFailedPublishesNothing() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: sh -ec 'exit 1'\n"
      "    artifacts:\n"
      "      paths: [dist]\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.ref = "refs/tags/v9";
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Failure, "the release build fails");
  require(ckgit::loadReleases(fixture.state, "demo").empty(), "a failed release build publishes nothing");
}

void testPagesPublish() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "pages: { path: public }\n"
      "jobs:\n"
      "  - name: site\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p public && printf site-home > public/index.html'\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.pages_root = fixture.root / "pages";
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success, "the site build succeeds");
  require(ckgit::currentPagesVersion(opts.pages_root, "demo").has_value(), "a site version is published");
  const auto page = ckgit::readCurrentPage(opts.pages_root, "demo", "", 1u << 20);
  require(page.has_value() && page->content == "site-home", "the published site serves index.html");
}

void testPagesNotPublishedOnFeatureBranch() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "on: { branches: [main, feature] }\n"
      "pages: { path: public }\n"
      "jobs:\n"
      "  - name: site\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p public && printf x > public/index.html'\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.pages_root = fixture.root / "pages";
  opts.ref = "refs/heads/feature";  // a trigger, but not the default branch
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success, "the feature build succeeds");
  require(!ckgit::currentPagesVersion(opts.pages_root, "demo").has_value(),
          "only the default branch publishes the site");
}

void testPagesPublishFailureFailsRun() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "pages: { path: public }\n"
      "jobs:\n"
      "  - name: site\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p public && printf x > public/index.html'\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  // A pages_root that is a regular file makes publishing throw (its destination
  // cannot be created), so the otherwise-green default-branch build must fail
  // visibly instead of reporting success while the live site stays stale.
  const std::filesystem::path broken = fixture.root / "pages-not-a-dir";
  std::ofstream(broken) << "x";
  opts.pages_root = broken;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Error, "a failed Pages publish fails the run");
  require(record.detail.find("failed to publish") != std::string::npos,
          "the run detail explains the swallowed publish failure");
  const auto runs = ckgit::loadCiRuns(fixture.state, "demo");
  require(runs.size() == 1 && runs[0].status == ckgit::CiRunStatus::Error,
          "the failed publish is persisted as a failed run");
}


// R2: the main host prepares a job before any runner sees it -- the trigger
// decision is made, the default-branch flag that gates Pages is set, and every
// sister ref is resolved to one commit.
void testPrepareOnMainHost() {
  RunnerFixture fixture;
  fixture.commit("other-branch\n", "marker.txt");
  fixture.git({"branch", "other"});
  const std::string id = fixture.commit(
      "version: 1\n"
      "on: { branches: [main, feature] }\n"
      "sisters:\n"
      "  - name: demo\n"
      "    ref: other\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  ckgit::CiJobRequest job;
  job.job_id = ckgit::generateCiId();
  job.project_name = "demo";
  job.ref = "refs/heads/main";
  job.commit_id = id;
  job.client_id = "test";
  const ckgit::CiPreparation main = ckgit::prepareCiJob(fixture.repo / ".git", job);
  require(main.prepared.has_value(), "a triggering branch is prepared (detail=" + main.detail + ")");
  require(main.prepared->is_default_branch && !main.prepared->is_release, "main is the default branch");
  require(main.prepared->sisters.size() == 1 && main.prepared->sisters[0].name == "demo" &&
              main.prepared->sisters[0].commit.size() == 40 && main.prepared->sisters[0].commit != id,
          "the sister ref is resolved to its own commit");
  require(main.prepared->workflow_text.find("sisters:") != std::string::npos, "the workflow text travels along");

  job.ref = "refs/heads/feature";
  const ckgit::CiPreparation feature = ckgit::prepareCiJob(fixture.repo / ".git", job);
  require(feature.prepared.has_value() && !feature.prepared->is_default_branch,
          "a feature branch runs but may not publish Pages");

  job.ref = "refs/heads/elsewhere";
  const ckgit::CiPreparation skipped = ckgit::prepareCiJob(fixture.repo / ".git", job);
  require(!skipped.prepared.has_value() && skipped.status == ckgit::CiRunStatus::Skipped,
          "a branch that is no trigger is skipped without running anything");

  job.ref = "refs/tags/v2.0";
  const ckgit::CiPreparation tag = ckgit::prepareCiJob(fixture.repo / ".git", job);
  require(!tag.prepared.has_value() && tag.status == ckgit::CiRunStatus::Skipped,
          "a tag the workflow does not list is skipped");
}
// R2a: the checkout is a shallow Git clone of exactly the commit under build,
// as deep as the workflow asks, with the build's ref available.
void testCheckoutIsShallowClone() {
  RunnerFixture fixture;
  fixture.commit("one\n", "a.txt");
  fixture.commit("two\n", "b.txt");
  const std::string shallow = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: test -d .git && test \"$(git rev-list --count HEAD)\" = 1 && "
      "test \"$(git rev-parse HEAD)\" = \"$CKGIT_COMMIT\" && git rev-parse -q --verify origin/main && "
      "test \"$CKGIT_BRANCH\" = main\n");
  const ckgit::CiRunRecord one = ckgit::runCiWorkflow(fixture.options(shallow));
  require(one.status == ckgit::CiRunStatus::Success,
          "the default checkout is a depth-1 clone of the commit with origin/main (detail=" + one.detail + ")");

  const std::string deeper = fixture.commit(
      "version: 1\n"
      "checkout: { depth: 3 }\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: test \"$(git rev-list --count HEAD)\" = 3\n");
  require(ckgit::runCiWorkflow(fixture.options(deeper)).status == ckgit::CiRunStatus::Success,
          "checkout.depth brings exactly that many commits");

  const std::string full = fixture.commit(
      "version: 1\n"
      "checkout: { depth: 0 }\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: test \"$(git rev-list --count HEAD)\" -ge 5 && test ! -f .git/shallow\n");
  require(ckgit::runCiWorkflow(fixture.options(full)).status == ckgit::CiRunStatus::Success,
          "depth 0 brings the full history");

  const std::string archive = fixture.commit(
      "version: 1\n"
      "checkout: { mode: archive }\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: test ! -e .git && test -f a.txt\n");
  require(ckgit::runCiWorkflow(fixture.options(archive)).status == ckgit::CiRunStatus::Success,
          "archive mode leaves a plain tree");
}

// R2a: a tag build sees its own tag (git describe works at depth 1), and a
// sister can bring more of its history than the default single commit.
void testCheckoutTagAndSisterDepth() {
  RunnerFixture fixture;
  fixture.commit("other-1\n", "marker.txt");
  fixture.commit("other-2\n", "marker.txt");
  fixture.git({"branch", "other"});
  const std::string id = fixture.commit(
      "version: 1\n"
      "on: { branches: [main], tags: ['v*'] }\n"
      "sisters:\n"
      "  - name: demo\n"
      "    ref: other\n"
      "    depth: 2\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: test \"$(git describe --tags --exact-match)\" = v3.1 && test \"$CKGIT_TAG\" = v3.1 && "
      "test \"$(git -C ../demo rev-list --count HEAD)\" = 2 && grep -q other-2 ../demo/marker.txt\n");
  fixture.git({"-c", "user.email=t@example.invalid", "-c", "user.name=Test", "tag", "-a", "v3.1", "-m", "notes"});
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.ref = "refs/tags/v3.1";
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Success,
          "a tag build describes its tag and the sister has the requested depth (detail=" + record.detail + ")");
}

}  // namespace

// A runner shutting down mid-run (a restart, or the package upgrade a
// self-deploy performs) hands the job back to the queue instead of recording
// a failure: the run is Pending again and the job is claimable on its next
// attempt. Here the runner notices the stop itself and kills the step.
void testStopHandsJobBack() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [sleep, '30']\n");
  ckgit::CiJobRequest job;
  job.job_id = ckgit::generateCiId();
  job.project_name = "demo";
  job.ref = "refs/heads/main";
  job.commit_id = id;
  job.client_id = "test";
  ckgit::enqueueCiJob(fixture.state, job);
  const std::optional<ckgit::CiClaim> claim = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(claim.has_value(), "the queued job is claimed");

  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.run_id = job.job_id;
  const auto stop_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  opts.stop_requested = [stop_at]() { return std::chrono::steady_clock::now() >= stop_at; };
  const std::string token = claim->lease.token;
  opts.give_back = [&fixture, &job, token]() {
    return ckgit::abandonCiJob(fixture.state, job.job_id, token, ckgit::kCiPrimaryRunnerName);
  };
  const auto started = std::chrono::steady_clock::now();
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(15),
          "the stop ends the running step promptly");
  require(record.status == ckgit::CiRunStatus::Pending && record.detail.find("handed back") != std::string::npos,
          "the run is handed back, not failed (detail=" + record.detail + ")");
  const auto stored = ckgit::loadCiRun(fixture.state, "demo", job.job_id);
  require(stored.has_value() && stored->status == ckgit::CiRunStatus::Pending,
          "the stored run waits in the queue again");
  require(!ckgit::releaseCiClaim(fixture.state, job.job_id, token), "the old lease no longer releases the job");
  const std::optional<ckgit::CiClaim> again = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(again.has_value() && again->job.job_id == job.job_id && again->job.attempt == 2,
          "the job is claimable again on its next attempt");
}

// A finished run is committed under a lease long enough for the commit:
// publishing a large Pages site outlasts an ordinary lease, and a lease that
// lapsed mid-commit let the reaper requeue the job and delete the staged site
// under the commit. The lease is extended once, before the commit; if it is
// already gone, nothing is committed.
void testCommitHoldsTheLease() {
  for (const bool held : {true, false}) {
    RunnerFixture fixture;
    const std::string id = fixture.commit(
        "version: 1\n"
        "jobs:\n"
        "  - name: build\n"
        "    steps:\n"
        "      - run: [true]\n");
    ckgit::CiJobRequest job;
    job.job_id = ckgit::generateCiId();
    job.project_name = "demo";
    job.ref = "refs/heads/main";
    job.commit_id = id;
    job.client_id = "test";
    ckgit::enqueueCiJob(fixture.state, job);
    const std::optional<ckgit::CiClaim> claim = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
    require(claim.has_value(), "the queued job is claimed");
    const std::string token = claim->lease.token;

    ckgit::CiRunnerOptions opts = fixture.options(id);
    opts.run_id = job.job_id;
    int calls = 0;
    std::uint64_t expires = 0;
    opts.hold_for_commit = [&]() {
      ++calls;
      if (!held) return false;
      const bool renewed = ckgit::renewCiLease(fixture.state, job.job_id, token, ckgit::kCiCommitLeaseSeconds);
      if (const auto now_held = ckgit::loadCiClaim(fixture.state, job.job_id)) {
        expires = now_held->lease.expires_epoch_seconds;
      }
      return renewed;
    };
    const auto before = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
    require(calls == 1, "the commit lease is taken exactly once");
    if (held) {
      require(expires >= before + ckgit::kCiCommitLeaseSeconds - 5,
              "the lease covers the commit window before the commit starts");
      require(record.status == ckgit::CiRunStatus::Success, "the held run commits (detail=" + record.detail + ")");
    } else {
      require(record.status == ckgit::CiRunStatus::Error && record.detail.find("lost its lease") != std::string::npos,
              "a run whose lease is gone is not committed (detail=" + record.detail + ")");
      const auto stored = ckgit::loadCiRun(fixture.state, "demo", job.job_id);
      require(!stored.has_value() || stored->status != ckgit::CiRunStatus::Success,
              "no success is recorded for a job this runner no longer holds");
    }
  }
}

// The service manager may signal the step before the runner notices the stop
// (a control-group kill): the step then dies with 143 on its own. That is the
// shutdown's doing, not the build's, so the job is still handed back.
void testStepKilledByShutdownHandsJobBack() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: echo stopping; kill -TERM $$; sleep 30\n");
  ckgit::CiJobRequest job;
  job.job_id = ckgit::generateCiId();
  job.project_name = "demo";
  job.ref = "refs/heads/main";
  job.commit_id = id;
  job.client_id = "test";
  ckgit::enqueueCiJob(fixture.state, job);
  const std::optional<ckgit::CiClaim> claim = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(claim.has_value(), "the queued job is claimed");

  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.run_id = job.job_id;
  const std::filesystem::path log =
      fixture.state / "ci" / "runs" / "demo" / job.job_id / "steps" / "0.log";
  // The stop arrives together with the signal: once the step has said so.
  opts.stop_requested = [log]() { return readFile(log).find("stopping") != std::string::npos; };
  const std::string token = claim->lease.token;
  opts.give_back = [&fixture, &job, token]() {
    return ckgit::abandonCiJob(fixture.state, job.job_id, token, ckgit::kCiPrimaryRunnerName);
  };
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Pending,
          "a step the shutdown killed does not fail the run (detail=" + record.detail + ")");
  const std::optional<ckgit::CiClaim> again = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(again.has_value() && again->job.attempt == 2, "the job runs again");
}

// An operator's cancel still wins over a shutdown: the run is Cancelled, not
// requeued to run once more.
void testCancelDuringShutdownStaysCancelled() {
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [sleep, '30']\n");
  ckgit::CiJobRequest job;
  job.job_id = ckgit::generateCiId();
  job.project_name = "demo";
  job.ref = "refs/heads/main";
  job.commit_id = id;
  job.client_id = "test";
  ckgit::enqueueCiJob(fixture.state, job);
  const std::optional<ckgit::CiClaim> claim = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(claim.has_value(), "the queued job is claimed");

  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.run_id = job.job_id;
  // The cancel arrives together with the stop, once the run is under way.
  opts.stop_requested = [&fixture, &job]() {
    ckgit::requestCiCancel(fixture.state, "demo", job.job_id);
    return true;
  };
  bool gave_back = false;
  opts.give_back = [&gave_back]() {
    gave_back = true;
    return true;
  };
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts);
  require(record.status == ckgit::CiRunStatus::Cancelled, "the cancel is recorded");
  require(!gave_back, "a cancelled run is not handed back");
}

void testUndeclaredCacheMasked() {
  if (!ckgit::ciSandboxCompiledIn() || !ckgit::ciSandboxAvailable()) return;
  RunnerFixture fixture;
  const auto cache_root = fixture.root / "cache";
  const auto secret_cache = cache_root / "demo" / "secret";
  std::filesystem::create_directories(secret_cache);
  std::ofstream(secret_cache / "token.txt") << "undeclared-cache-secret";
  const std::string id = fixture.commit(
      "version: 1\n"
      "cache: [allowed]\n"
      "jobs:\n"
      "  - name: check\n"
      "    steps:\n"
      "      - run: sh -ec 'test ! -e \"$SECRET_FILE\"'\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.cache_root = cache_root;
  opts.extra_env.push_back("SECRET_FILE=" + (secret_cache / "token.txt").string());
  ckgit::CiSandboxReport sandbox;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts, &sandbox);
  if (sandbox.filesystem_masked) {
    require(record.status == ckgit::CiRunStatus::Success,
            "an undeclared cache in the same project is masked inside the sandbox");
  }
}

void testPidNamespaceKillsDetachedDescendant() {
  if (!ckgit::ciSandboxCompiledIn() || !ckgit::ciSandboxAvailable()) return;
  RunnerFixture fixture;
  const auto cache_root = fixture.root / "cache";
  const std::string id = fixture.commit(
      "version: 1\n"
      "cache: [probe]\n"
      "jobs:\n"
      "  - name: detach\n"
      "    steps:\n"
      "      - script: |\n"
      "          if command -v setsid >/dev/null 2>&1; then\n"
      "            setsid sh -c 'sleep 1; printf escaped > \"$CKGIT_CACHE_PROBE/escaped\"' </dev/null >/dev/null 2>&1 &\n"
      "          fi\n");
  ckgit::CiRunnerOptions opts = fixture.options(id);
  opts.cache_root = cache_root;
  ckgit::CiSandboxReport sandbox;
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(opts, &sandbox);
  require(record.status == ckgit::CiRunStatus::Success, "detached-descendant probe step completes");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  require(!std::filesystem::exists(cache_root / "demo" / "probe" / "escaped"),
          "PID namespace kills detached setsid descendants when the step exits");
}

// A step in its own PID namespace must also get that namespace's /proc: with
// the host's /proc, ps/pgrep/pkill list host processes under host PIDs, and
// `pgrep -f PATTERN` even matches itself (its PID there is not getpid()).
// `read` is a shell builtin, so /proc/self/stat describes the shell itself and
// its first field must equal $$. Holds trivially without a PID namespace.
// Skipped when this suite itself runs as a CI step (CKGIT_CI): the nested
// namespace's /proc mount then depends on the outer runner's /proc.
void testStepProcMatchesItsPidNamespace() {
#if defined(__linux__)
  if (std::getenv("CKGIT_CI") != nullptr) return;
  RunnerFixture fixture;
  const std::string id = fixture.commit(
      "version: 1\n"
      "jobs:\n"
      "  - name: proc\n"
      "    steps:\n"
      "      - script: |\n"
      "          read -r proc_pid _ </proc/self/stat\n"
      "          echo \"shell=$$ proc=$proc_pid\"\n"
      "          test \"$proc_pid\" = \"$$\"\n");
  const ckgit::CiRunRecord record = ckgit::runCiWorkflow(fixture.options(id));
  require(record.status == ckgit::CiRunStatus::Success,
          "a step's /proc describes its own PID namespace (detail=" + record.detail + ", log=" +
              readFile(fixture.stepLog(record, 0)) + ")");
#endif
}

// CI-03 & CI-07: executeCiJob forwards should_continue heartbeats/cancel checks
// into source.checkout (main and sister), and catches macOS native supervisor
// errors inside executeStep so sink.finish() settles the run immediately.
void testCheckoutHeartbeatsAndMacNativeErrorSettled() {
  struct RecordingSink final : ckgit::CiResultSink {
    bool cancel = false;
    int ticks = 0;
    bool finished = false;
    std::string step_log;
    void runStarted(const ckgit::CiRunRecord&) override {}
    void stepStarted(const ckgit::CiRunRecord&, std::size_t) override {}
    void appendLog(std::size_t, std::string_view bytes) override { step_log.append(bytes); }
    void stepFinished(const ckgit::CiRunRecord&, std::size_t) override {}
    void heartbeat(const ckgit::CiRunRecord&) override {}
    void tick() override { ++ticks; }
    void progress(const ckgit::CiRunRecord&) override {}
    bool cancelRequested() override { return cancel; }
    bool leaseLost() override { return false; }
    ckgit::CiArtifactRecord putArtifact(const ckgit::CiArtifact&, const std::filesystem::path&,
                                        const std::string&, bool) override {
      return {};
    }
    void putPagesSite(const std::filesystem::path&) override {}
    ckgit::CiRunRecord finish(ckgit::CiRunRecord record) override {
      finished = true;
      return record;
    }
  };
  struct CheckoutingSource final : ckgit::CiSourceProvider {
    bool saw_continue = false;
    bool trigger_cancel = false;
    RecordingSink* sink = nullptr;
    void checkout(const ckgit::CiCheckoutRequest&, const std::filesystem::path&) override {}
    void checkout(const ckgit::CiCheckoutRequest&, const std::filesystem::path&,
                  const std::function<bool()>& should_continue) override {
      saw_continue = static_cast<bool>(should_continue);
      if (should_continue) {
        if (trigger_cancel && sink != nullptr) sink->cancel = true;
        if (!should_continue()) throw std::runtime_error("checkout cancelled");
      }
    }
  };

  RunnerFixture fixture;
  ckgit::CiPreparedJob prepared;
  prepared.job.job_id = ckgit::generateCiId();
  prepared.job.project_name = "demo";
  prepared.job.ref = "refs/heads/main";
  prepared.job.commit_id = std::string(40, 'a');
  prepared.workflow = ckgit::parseCiWorkflow(
      "version: 1\njobs:\n  - name: build\n    steps:\n      - run: [true]\n");

  ckgit::CiExecutionOptions exec;
  exec.runner = "test";
  exec.build_root = fixture.root / "exec-build";

  // CI-03: checkout receives should_continue and honours cancellation cleanly.
  RecordingSink cancel_sink;
  CheckoutingSource cancel_source;
  cancel_source.trigger_cancel = true;
  cancel_source.sink = &cancel_sink;
  const ckgit::CiRunRecord cancelled = ckgit::executeCiJob(prepared, exec, cancel_source, cancel_sink);
  require(cancel_source.saw_continue && cancel_sink.ticks > 0,
          "executeCiJob passes heartbeat/cancel callback into source.checkout");
  require(cancel_sink.finished && cancelled.status == ckgit::CiRunStatus::Cancelled,
          "cancellation during checkout settles immediately as Cancelled");

#ifdef __APPLE__
  // CI-07: macOS native supervisor error is caught in executeStep and settled via sink.finish().
  RecordingSink native_sink;
  CheckoutingSource ok_source;
  exec.macos_native_socket = fixture.root / "no-such-native-supervisor.sock";
  const ckgit::CiRunRecord native_err = ckgit::executeCiJob(prepared, exec, ok_source, native_sink);
  require(native_sink.finished && native_err.status == ckgit::CiRunStatus::Error &&
              native_err.steps.size() == 1 && native_err.steps[0].exit_code == -1 &&
              native_sink.step_log.find("macos-native:") != std::string::npos,
          "macOS native supervisor errors settle immediately instead of escaping executeCiJob");
#endif
}

void testFeat07And08Runner() {
  RunnerFixture fixture;
  ckgit::setProjectCiEnabled(fixture.state, "demo", true);

  // 1. Branch glob trigger + step conditions (on_failure + always).
  const std::string cond_commit = fixture.commit(
      "version: 1\n"
      "on:\n"
      "  branches: ['release/*']\n"
      "  workflow_dispatch: true\n"
      "  schedule:\n"
      "    - cron: '15 3 * * 1'\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - name: fail-step\n"
      "        run: sh -c 'echo primary-fail; exit 7'\n"
      "      - name: skipped-on-fail\n"
      "        run: echo should-not-run\n"
      "      - name: diag\n"
      "        when: on_failure\n"
      "        run: echo diag-ran\n"
      "      - name: cleanup\n"
      "        if: always\n"
      "        run: echo cleanup-ran\n");

  // Non-matching branch is skipped.
  auto skip_opts = fixture.options(cond_commit);
  skip_opts.ref = "refs/heads/wip/foo";
  require(ckgit::runCiWorkflow(skip_opts).status == ckgit::CiRunStatus::Skipped,
          "non-matching branch is skipped with branch glob");

  // Matching release/* branch runs and executes on_failure + always steps while staying Failure.
  auto glob_opts = fixture.options(cond_commit);
  glob_opts.ref = "refs/heads/release/2.0";
  const auto glob_rec = ckgit::runCiWorkflow(glob_opts);
  require(glob_rec.status == ckgit::CiRunStatus::Failure,
          "primary step failure preserved after on_failure/always steps");
  require(glob_rec.steps.size() == 3 &&
              glob_rec.steps[0].name == "fail-step" &&
              glob_rec.steps[1].name == "diag" &&
              glob_rec.steps[2].name == "cleanup",
          "on_failure and always steps ran while on_success step was skipped");

  // 2. Manual workflow_dispatch + scheduled cron trigger + rerun.
  const std::filesystem::path git_dir = fixture.repo / ".git";
  const std::string dispatched_id =
      ckgit::triggerCiWorkflow(fixture.state, git_dir, "demo", "main");
  require(ckgit::isValidCiId(dispatched_id), "triggerCiWorkflow returns valid run id");
  const auto dispatched_claim = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(dispatched_claim.has_value() && dispatched_claim->job.job_id == dispatched_id &&
              dispatched_claim->job.client_id == "workflow-dispatch",
          "dispatched job is queued with workflow-dispatch client_id");
  auto disp_opts = fixture.options(cond_commit);
  disp_opts.run_id = dispatched_claim->job.job_id;
  disp_opts.client_id = dispatched_claim->job.client_id;
  disp_opts.ref = dispatched_claim->job.ref;
  const auto disp_rec = ckgit::runCiWorkflow(disp_opts);
  ckgit::releaseCiClaim(fixture.state, dispatched_claim->job.job_id, dispatched_claim->lease.token);
  require(disp_rec.status == ckgit::CiRunStatus::Failure,
          "workflow_dispatch bypassed branch glob filter on main");

  const std::string rerun_id =
      ckgit::rerunCiWorkflow(fixture.state, git_dir, "demo", dispatched_id);
  require(ckgit::isValidCiId(rerun_id) && rerun_id != dispatched_id, "rerunCiWorkflow queues new run id");
  const auto rerun_claim = ckgit::claimCiJob(fixture.state, ckgit::CiClaimOptions{});
  require(rerun_claim.has_value() && rerun_claim->job.job_id == rerun_id &&
              rerun_claim->job.client_id == "admin-rerun",
          "rerun job queued with admin-rerun client_id");
  ckgit::releaseCiClaim(fixture.state, rerun_claim->job.job_id, rerun_claim->lease.token);

  // Schedule check at 2026-01-05 03:15:00 UTC (Monday) vs 03:16:00 UTC.
  const std::filesystem::path sched_repos = fixture.root / "sched-repos";
  std::filesystem::create_directories(sched_repos);
  const auto clone_res = ckgit::runProcess(
      {"git", "clone", "--bare", "-q", fixture.repo.string(), (sched_repos / "demo.git").string()},
      std::chrono::seconds(20));
  require(clone_res.exit_code == 0, "bare clone for schedule scan");
  const std::uint64_t mon_0315 = 1767582900ULL;
  const auto sched_none = ckgit::enqueueScheduledCiWorkflows(fixture.state, sched_repos, mon_0315 + 60);
  require(sched_none.empty(), "non-matching minute queues no scheduled runs");
  const auto sched_hit = ckgit::enqueueScheduledCiWorkflows(fixture.state, sched_repos, mon_0315);
  require(sched_hit.size() == 1 && sched_hit[0].first == "demo", "matching cron minute queues scheduled run");

  // Idle cron wakeup capping: always wake at the next UTC minute boundary (1..60s)
  // rather than sleeping through rescan (300s), and return 0 if the minute already rolled over.
  const std::uint64_t minute_mark = mon_0315 / 60;
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315, minute_mark) == 60,
          "at exact minute boundary, next cron wakeup is 60s");
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315 + 1, minute_mark) == 59,
          "at +1s into minute, next cron wakeup is 59s");
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315 + 42, minute_mark) == 18,
          "mid-minute, next cron wakeup is 60 - (now % 60)");
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315 + 59, minute_mark) == 1,
          "at +59s into minute, next cron wakeup is 1s");
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315 + 60, minute_mark) == 0,
          "after minute rollover during sweep/claim, cron wakeup is immediate (0s)");
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315 + 125, minute_mark) == 0,
          "multi-minute rollover wakes immediately (0s)");
  require(ckgit::secondsUntilNextCiScheduleMinute(mon_0315 - 15, minute_mark) == 15,
          "backward clock jump still caps wakeup at the next UTC minute boundary");

  // 3. Cross-job needs_artifacts in a v2 workflow.
  const std::string v2_commit = fixture.commit(
      "version: 2\n"
      "jobs:\n"
      "  - name: build\n"
      "    runs_on: [primary]\n"
      "    steps:\n"
      "      - run: sh -ec 'mkdir -p out && printf hello-artifact > out/data.txt'\n"
      "    artifacts:\n"
      "      name: payload\n"
      "      paths: [out]\n"
      "  - name: package\n"
      "    runs_on: [primary]\n"
      "    needs: [build]\n"
      "    needs_artifacts: [build]\n"
      "    steps:\n"
      "      - run: sh -ec 'test \"$(cat \"$CKGIT_NEED_BUILD/out/data.txt\")\" = hello-artifact && test -f \"$CKGIT_NEEDS_DIR/build/out/data.txt\"'\n");

  // Drain any previously queued job before enqueueing the v2 workflow.
  ckgit::CiClaimOptions v2_claim;
  v2_claim.protocol_version = 2;
  while (auto c = ckgit::claimCiJob(fixture.state, v2_claim)) {
    ckgit::releaseCiClaim(fixture.state, c->job.job_id, c->lease.token);
  }
  ckgit::CiJobRequest parent;
  parent.job_id = ckgit::generateCiId();
  parent.project_name = "demo";
  parent.ref = "refs/heads/main";
  parent.commit_id = v2_commit;
  parent.client_id = "test";
  ckgit::enqueueCiWorkflow(fixture.state, git_dir, parent);

  const auto c1 = ckgit::claimCiJob(fixture.state, v2_claim);
  require(c1.has_value() && c1->job.workflow_job == "build", "first claimed v2 job is build");
  auto o1 = fixture.options(v2_commit);
  o1.run_id = c1->job.job_id;
  o1.parent_run_id = c1->job.parent_run_id;
  o1.workflow_job = c1->job.workflow_job;
  const auto r1 = ckgit::runCiWorkflow(o1);
  ckgit::releaseCiClaim(fixture.state, c1->job.job_id, c1->lease.token);
  require(r1.status == ckgit::CiRunStatus::Success, "build job succeeded and stored artifact (detail=" + r1.detail + ")");

  const auto c2 = ckgit::claimCiJob(fixture.state, v2_claim);
  require(c2.has_value() && c2->job.workflow_job == "package", "second claimed v2 job is package");
  auto o2 = fixture.options(v2_commit);
  o2.run_id = c2->job.job_id;
  o2.parent_run_id = c2->job.parent_run_id;
  o2.workflow_job = c2->job.workflow_job;
  o2.needs = c2->job.needs;
  const auto r2 = ckgit::runCiWorkflow(o2);
  ckgit::releaseCiClaim(fixture.state, c2->job.job_id, c2->lease.token);
  require(r2.status == ckgit::CiRunStatus::Success,
          "package job materialized cross-job needs_artifacts via CKGIT_NEED_BUILD (detail=" + r2.detail + ")");

  // 4. Remote/stateless execution of a needs_artifacts job must fail closed rather than silently skip.
  {
    struct NullSink final : ckgit::CiResultSink {
      void runStarted(const ckgit::CiRunRecord&) override {}
      void stepStarted(const ckgit::CiRunRecord&, std::size_t) override {}
      void appendLog(std::size_t, std::string_view) override {}
      void stepFinished(const ckgit::CiRunRecord&, std::size_t) override {}
      void heartbeat(const ckgit::CiRunRecord&) override {}
      void tick() override {}
      void progress(const ckgit::CiRunRecord&) override {}
      bool cancelRequested() override { return false; }
      bool leaseLost() override { return false; }
      ckgit::CiArtifactRecord putArtifact(const ckgit::CiArtifact&, const std::filesystem::path&,
                                          const std::string&, bool) override { return {}; }
      void putPagesSite(const std::filesystem::path&) override {}
      ckgit::CiRunRecord finish(ckgit::CiRunRecord record) override { return record; }
    };
    struct NoopSource final : ckgit::CiSourceProvider {
      void checkout(const ckgit::CiCheckoutRequest&, const std::filesystem::path&) override {}
    };
    ckgit::CiPreparedJob remote_prep;
    remote_prep.job = c2->job;
    remote_prep.workflow = ckgit::selectCiWorkflowJob(
        ckgit::parseCiWorkflow(
            "version: 2\njobs:\n  - name: build\n    runs_on: [primary]\n    steps:\n      - run: [true]\n"
            "    artifacts:\n      name: payload\n      paths: [out]\n"
            "  - name: package\n    runs_on: [primary]\n    needs: [build]\n    needs_artifacts: [build]\n"
            "    steps:\n      - run: [true]\n"),
        "package");
    ckgit::CiExecutionOptions remote_exec;
    remote_exec.runner = "remote-box";
    remote_exec.build_root = fixture.root / "remote-build";
    // Note: state_root intentionally empty (remote runner).
    NoopSource src;
    NullSink snk;
    const auto fail_closed = ckgit::executeCiJob(remote_prep, remote_exec, src, snk);
    require(fail_closed.status == ckgit::CiRunStatus::Error &&
                fail_closed.detail.find("needs_artifacts") != std::string::npos,
            "remote runner fails closed on needs_artifacts instead of silently skipping (detail=" + fail_closed.detail + ")");
  }

  // 5. triggerCiWorkflow preserves auto_cancel=false even when workflow sets auto_cancel: true.
  {
    const std::string ac_commit = fixture.commit(
        "version: 1\nauto_cancel: true\non:\n  branches: [main]\n  workflow_dispatch: true\n"
        "jobs:\n  - name: ok\n    steps:\n      - run: [true]\n");
    ckgit::CiJobRequest push_job;
    push_job.job_id = ckgit::generateCiId();
    push_job.project_name = "demo";
    push_job.ref = "refs/heads/main";
    push_job.commit_id = ac_commit;
    push_job.client_id = "push";
    ckgit::enqueueCiWorkflow(fixture.state, git_dir, push_job);
    const std::string manual_id = ckgit::triggerCiWorkflow(fixture.state, git_dir, "demo", "main");
    const auto prior_status = ckgit::loadCiRun(fixture.state, "demo", push_job.job_id);
    require(prior_status.has_value() && prior_status->status == ckgit::CiRunStatus::Pending,
            "manual workflow_dispatch does not auto-cancel an already queued push run");
    // Drain both queued runs.
    while (auto c = ckgit::claimCiJob(fixture.state, v2_claim)) {
      ckgit::releaseCiClaim(fixture.state, c->job.job_id, c->lease.token);
    }
    (void)manual_id;
  }

  // 6. rerunCiWorkflow(--job) preserves dependency_lock_sha256 so a single-job
  // rerun can never bypass protocol-3 permit-v1 admission.
  {
    const std::string vcpkg_content = "{}\n";
    const std::string input_sha = ckgit::sha256Hex(vcpkg_content);
    const std::string dep_h(64, 'c');
    const std::string dep_lock =
        "version: 1\nplatform: windows\narchitecture: x64\nabi: x64-windows\ninputs:\n"
        "  - path: vcpkg.json\n    sha256: " + input_sha + "\npackages:\n"
        "  - name: pkg\n    version: 1.0\n    registry: vcpkg\n    sha256: " + dep_h +
        "\n    recipe_sha256: " + dep_h + "\n    direct: true\n    needs: []\n";
    {
      std::ofstream(fixture.repo / "vcpkg.json") << vcpkg_content;
      std::ofstream(fixture.repo / "deps.lock") << dep_lock;
    }
    const std::string lock_commit = fixture.commit(
        "version: 2\njobs:\n  - name: locked\n    runs_on: [windows]\n"
        "    dependency_lock: deps.lock\n    steps:\n      - run: [true]\n");
    ckgit::CiRunRecord prior;
    prior.run_id = ckgit::generateCiId();
    prior.project_name = "demo";
    prior.ref = "refs/heads/main";
    prior.commit_id = lock_commit;
    prior.status = ckgit::CiRunStatus::Failure;
    ckgit::prepareCiRunDirectory(fixture.state, "demo", prior.run_id);
    ckgit::writeCiRunRecord(fixture.state, prior);
    (void)ckgit::rerunCiWorkflow(fixture.state, git_dir, "demo", prior.run_id, "locked");
    // Unapproved dependency-locked rerun MUST NOT be claimable on protocol 2 or protocol 3!
    ckgit::CiClaimOptions p2_opts;
    p2_opts.protocol_version = 2;
    p2_opts.labels = {"windows"};
    ckgit::CiClaimOptions p3_opts;
    p3_opts.protocol_version = 3;
    p3_opts.labels = {"windows"};
    require(!ckgit::claimCiJob(fixture.state, p2_opts).has_value() &&
                !ckgit::claimCiJob(fixture.state, p3_opts).has_value(),
            "single-job rerun of dependency-locked job preserves dependency_lock_sha256 and stays held until approved");
  }
}

void testCiRunner() {
  testSuccess();
  testFailureStops();
  testTimeout();
  testOutputCap();
  testLoopbackInsideSandbox();
  testServiceTreeMasked();
  testCacheStillPersists();
  testUndeclaredCacheMasked();
  testPidNamespaceKillsDetachedDescendant();
  testStepProcMatchesItsPidNamespace();
  testSkippedWithoutWorkflow();
  testRunIdReusedFromOptions();
  testCancelledBeforeStart();
  testStopHandsJobBack();
  testStepKilledByShutdownHandsJobBack();
  testCommitHoldsTheLease();
  testCancelDuringShutdownStaysCancelled();
  testBranchTrigger();
  testDefaultBranchTrigger();
  testSelfSister();
  testArtifacts();
  testArtifactOverCap();
  testOutputSymlinkBoundaries();
  testReleaseOnTag();
  testReleaseArtifactNamedReleaseRejected();
  testReleaseFailedPublishesNothing();
  testPagesPublish();
  testPagesNotPublishedOnFeatureBranch();
  testPagesPublishFailureFailsRun();
  testPrepareOnMainHost();
  testCheckoutIsShallowClone();
  testCheckoutTagAndSisterDepth();
  testCheckoutHeartbeatsAndMacNativeErrorSettled();
  testFeat07And08Runner();
}
