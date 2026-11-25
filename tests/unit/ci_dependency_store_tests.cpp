// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "ckgit/ci_dependency_store.hpp"
#include "ckgit/ci_gateway.hpp"
#include "ckgit/ci_runner_protocol.hpp"
#include "ckgit/ci_start_permit.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/server_config.hpp"

namespace {
void require(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(why);
}
struct Fixture {
  std::filesystem::path root;
  Fixture() {
    const char* tmp = std::getenv("TMPDIR");
    require(tmp && *tmp, "dependency store test needs TMPDIR");
    std::string pattern = (std::filesystem::path(tmp) / "dependency-store-XXXXXX").string();
    std::vector<char> bytes(pattern.begin(), pattern.end());
    bytes.push_back('\0');
    require(mkdtemp(bytes.data()), "dependency store fixture");
    root = bytes.data();
  }
  ~Fixture() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};
std::string lockText() {
  std::string hash(64, 'a');
  return "version: 1\nplatform: windows\narchitecture: x64\nabi: x64-windows\ninputs:\n"
         "  - path: vcpkg.json\n    sha256: " +
         hash +
         "\npackages:\n"
         "  - name: foo\n    version: 1.0\n    registry: vcpkg\n    sha256: " +
         hash + "\n    recipe_sha256: " + hash + "\n    direct: true\n    needs: []\n";
}
template <class F>
bool rejects(F fn) {
  try {
    fn();
    return false;
  } catch (const std::exception&) {
    return true;
  }
}
}  // namespace
void testCiDependencyStore() {
  Fixture f;
  require(ckgit::listCiDependencyRequests(f.root, "project").empty(), "empty dependency store");
  const auto text = lockText();
  const auto id = ckgit::registerCiDependencyRequest(f.root, "project", text);
  require(!ckgit::getCiDependencyRequest(f.root, "project", std::string(64, 'c')),
          "an unknown exact request is absent");
  require(rejects([&] { (void)ckgit::getCiDependencyRequest(f.root, "project", "bad"); }),
          "an invalid exact request digest is rejected");
  require(id == ckgit::registerCiDependencyRequest(f.root, "project", text), "idempotent request");
  const std::string commit(40, 'b');
  require(id == ckgit::registerCiDependencyRequest(f.root, "project", text, commit), "commit request");
  require(id == ckgit::registerCiDependencyRequest(f.root, "project", text, commit), "idempotent commit");
  require(rejects([&] { ckgit::registerCiDependencyRequest(f.root, "project", text, "../bad"); }),
          "invalid commit rejected");
  require(rejects([&] { ckgit::decideCiDependency(f.root, "project", id, "other", "approve"); }),
          "unknown dependency");
  require(rejects([&] { ckgit::decideCiDependency(f.root, "project", id, "foo", "publish"); }),
          "invalid action");
  require(rejects([&] { ckgit::registerCiDependencyRequest(f.root, "../escape", text); }), "unsafe project");
  ckgit::decideCiDependency(f.root, "project", id, "foo", "approve");
  bool admitted = false;
  const auto transaction = [&](const ckgit::CiDependencyRequest&) { admitted = true; };
  require(rejects([&] { ckgit::withApprovedCiDependencyReview(f.root, "project", id, std::string(40, 'c'),
                                                              "windows", "x64", transaction); }) && !admitted,
          "unrequested commits cannot enter the review transaction");
  require(rejects([&] { ckgit::withApprovedCiDependencyReview(f.root, "project", id, commit,
                                                              "macos", "arm64", transaction); }) && !admitted,
          "a different target cannot enter the review transaction");
  int start_pipe[2], done_pipe[2];
  require(pipe(start_pipe) == 0 && pipe(done_pipe) == 0, "review transaction pipes");
  const pid_t revoker = fork();
  require(revoker >= 0, "fork concurrent revocation");
  if (!revoker) {
    close(start_pipe[1]); close(done_pipe[0]);
    char byte = 0;
    if (read(start_pipe[0], &byte, 1) != 1) _exit(2);
    try {
      if (write(done_pipe[1], "r", 1) != 1) _exit(3);
      ckgit::decideCiDependency(f.root, "project", id, "foo", "revoke");
      if (write(done_pipe[1], "d", 1) != 1) _exit(3);
      _exit(0);
    } catch (...) { _exit(4); }
  }
  close(start_pipe[0]); close(done_pipe[1]);
  ckgit::withApprovedCiDependencyReview(f.root, "project", id, commit, "windows", "x64",
      [&](const ckgit::CiDependencyRequest&) {
        require(write(start_pipe[1], "s", 1) == 1, "start concurrent revocation");
        char ready = 0;
        require(read(done_pipe[0], &ready, 1) == 1 && ready == 'r', "revocation process is ready");
        pollfd done{done_pipe[0], POLLIN, 0};
        require(poll(&done, 1, 200) == 0, "revocation waits for the review transaction");
        admitted = true;
      });
  close(start_pipe[1]);
  char done = 0;
  require(read(done_pipe[0], &done, 1) == 1 && done == 'd', "revocation completes after transaction");
  close(done_pipe[0]);
  int revoke_status = 0;
  require(waitpid(revoker, &revoke_status, 0) == revoker && WIFEXITED(revoke_status) &&
              WEXITSTATUS(revoke_status) == 0 && admitted, "review transaction and revocation complete");
  admitted = false;
  require(rejects([&] { ckgit::withApprovedCiDependencyReview(f.root, "project", id, commit,
                                                              "windows", "x64", transaction); }) && !admitted,
          "revocation prevents later review transactions");
  ckgit::decideCiDependency(f.root, "project", id, "foo", "approve");
  const auto exact = ckgit::getCiDependencyRequest(f.root, "project", id);
  require(exact && exact->commits.size() == 1 && exact->commits[0] == commit &&
              ckgit::ciDependencyApprovalStatus(*exact) == "approved", "exact review lookup returns commit and approval");
  require(ckgit::ciDependencyApprovalStatus(ckgit::listCiDependencyRequests(f.root, "project")[0]) == "approved",
          "exact package approval is reported");
  ckgit::decideCiDependency(f.root, "project", id, "foo", "revoke");
  require(ckgit::ciDependencyApprovalStatus(*ckgit::getCiDependencyRequest(f.root, "project", id)) == "pending",
          "exact lookup observes revocation");
  require(ckgit::ciDependencyApprovalStatus(ckgit::listCiDependencyRequests(f.root, "project")[0]) == "pending",
          "revocation removes approval");
  std::vector<pid_t> children;
  for (int i = 0; i < 4; ++i) {
    const pid_t child = fork();
    require(child >= 0, "fork approval writer");
    if (!child) {
      try {
        ckgit::decideCiDependency(f.root, "project", id, "foo", "approve");
        _exit(0);
      } catch (...) {
        _exit(1);
      }
    }
    children.push_back(child);
  }
  for (pid_t child : children) {
    int status = 0;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "concurrent approval writer");
  }
  const auto requests = ckgit::listCiDependencyRequests(f.root, "project");
  require(requests.size() == 1 && requests[0].lock.sha256 == id && requests[0].commits.size() == 1 &&
              requests[0].commits[0] == commit && requests[0].history.size() == 8 &&
              requests[0].history[0].action == "approve" && requests[0].history[1].action == "revoke" &&
              requests[0].history[1].sequence == 2,
          "durable ordered decisions");
  auto second_text = text;
  const auto dependency_position = second_text.find("needs: []");
  require(dependency_position != std::string::npos, "dependency test shape");
  second_text.replace(dependency_position, std::string("needs: []").size(), "needs: [bar]");
  const std::string hash(64, 'a');
  second_text += "  - name: bar\n    version: 2\n    registry: vcpkg\n    sha256: " + hash +
                 "\n    recipe_sha256: " + hash + "\n    direct: false\n    needs: []\n";
  const auto second_id = ckgit::registerCiDependencyRequest(f.root, "second", second_text);
  ckgit::registerCiDependencyRequest(f.root, "project", second_text);
  bool truncated = false;
  require(ckgit::listCiDependencyRequests(f.root, "project", 1, &truncated).size() == 1 && truncated,
          "bounded request list reports omitted entries");
  require(ckgit::listCiDependencyRequests(f.root, "project", 2, &truncated).size() == 2 && !truncated,
          "complete request list clears truncation");
  require(ckgit::listCiDependencyRequests(f.root, "project", 0, &truncated).empty() && truncated,
          "zero-sized request list reports omitted entries");
  ckgit::decideCiDependency(f.root, "second", second_id, "foo", "approve");
  require(ckgit::ciDependencyApprovalStatus(ckgit::listCiDependencyRequests(f.root, "second")[0]) == "pending",
          "partial approval remains pending");
  ckgit::decideCiDependency(f.root, "second", second_id, "bar", "approve");
  require(ckgit::ciDependencyApprovalStatus(ckgit::listCiDependencyRequests(f.root, "second")[0]) == "approved",
          "complete approval is reported");
  ckgit::decideCiDependency(f.root, "second", second_id, "bar", "reject");
  require(ckgit::ciDependencyApprovalStatus(ckgit::listCiDependencyRequests(f.root, "second")[0]) == "rejected",
          "rejected transitive dependency blocks review");
  auto file = f.root / "ci" / "dependencies" / "project" / id / "lock.yml";
  std::ofstream(file, std::ios::app) << "# tamper\n";
  require(rejects([&] { (void)ckgit::getCiDependencyRequest(f.root, "project", id); }),
          "exact lookup rejects a changed lock");
  require(rejects([&] { (void)ckgit::listCiDependencyRequests(f.root, "project"); }),
          "changed lock rejected");
  const auto link = f.root / "ci" / "dependencies" / "linked";
  require(symlink((f.root / "ci" / "dependencies" / "project").c_str(), link.c_str()) == 0,
          "fixture symlink");
  require(rejects([&] { (void)ckgit::listCiDependencyRequests(f.root, "linked"); }),
          "symlink project rejected");

  // WP8: end-to-end permit-v1 admission (hold -> approve -> claim v3 -> issue -> consume -> replay/revocation rejected).
  {
    Fixture pf;
    const auto state = pf.root / "state";
    std::filesystem::create_directories(state);
    require(chmod(state.c_str(), 0700) == 0, "chmod permit fixture state");
    const std::string lock_yaml = lockText();
    const std::string commit_id(40, 'd');
    const std::string lock_sha = ckgit::registerCiDependencyRequest(state, "demo", lock_yaml, commit_id);

    ckgit::CiJobRequest job;
    job.job_id = ckgit::generateCiId();
    job.project_name = "demo";
    job.ref = "refs/heads/main";
    job.commit_id = commit_id;
    job.client_id = "test";
    job.queued_epoch_seconds = 1700000000;
    job.auto_cancel = false;
    job.dependency_lock_sha256 = lock_sha;
    ckgit::enqueueCiJob(state, job);

    // Unapproved lock is held even on protocol 3.
    ckgit::CiClaimOptions opts;
    opts.runner = "win-runner";
    opts.protocol_version = 3;
    require(!ckgit::claimCiJob(state, opts).has_value(), "unapproved lock held on protocol 3");

    // Approve all packages -> protocol 2 still holds, protocol 3 claims.
    ckgit::decideCiDependency(state, "demo", lock_sha, "foo", "approve");
    opts.protocol_version = 2;
    require(!ckgit::claimCiJob(state, opts).has_value(), "protocol 2 cannot claim dependency-gated job");
    opts.protocol_version = 3;
    const auto claimed = ckgit::claimCiJob(state, opts);
    require(claimed.has_value() && claimed->job.job_id == job.job_id,
            "approved lock is claimable on protocol 3");

    const std::string inv_sha(64, 'e');
    const std::uint64_t t0 = 1750000000;
    const auto permit = ckgit::issueCiDependencyStartPermit(
        state, "win-runner", job.job_id, claimed->lease.token, inv_sha, "windows", "x64", t0, 60);
    require(permit.project == "demo" && permit.commit == commit_id && permit.lock_sha256 == lock_sha &&
                permit.inventory_sha256 == inv_sha && permit.lease_sha256 == ckgit::sha256Hex(claimed->lease.token) &&
                permit.nonce.size() == 32 && permit.expires_epoch == t0 + 60,
            "issued permit carries exact identity, nonce, and hashed lease");
    require(rejects([&] {
              (void)ckgit::issueCiDependencyStartPermit(
                  state, "win-runner", job.job_id, claimed->lease.token, inv_sha, "windows", "x64", t0 + 1, 60);
            }),
            "duplicate permit issuance for same lease/attempt is rejected");

    // Revocation before consumption blocks consumption.
    ckgit::decideCiDependency(state, "demo", lock_sha, "foo", "revoke");
    require(rejects([&] { ckgit::consumeCiDependencyStartPermit(state, permit, t0 + 5); }),
            "revocation blocks permit consumption");

    // Re-approve -> expired timestamp rejected, valid timestamp succeeds once, replay fails.
    ckgit::decideCiDependency(state, "demo", lock_sha, "foo", "approve");
    require(rejects([&] { ckgit::consumeCiDependencyStartPermit(state, permit, t0 + 60); }),
            "expired permit rejected");
    ckgit::consumeCiDependencyStartPermit(state, permit, t0 + 10);
    require(rejects([&] { ckgit::consumeCiDependencyStartPermit(state, permit, t0 + 11); }),
            "permit replay rejected");

    // Protocol-3 gateway hello advertises permit-v1.
    ckgit::ServerConfig cfg;
    cfg.repo_root = pf.root / "repos";
    cfg.state_root = state;
    const auto parsed_hello = ckgit::parseCiRunnerCommand("ckgit-runner 3 hello 74657374");
    require(parsed_hello.has_value() && parsed_hello->protocol_version == 3, "parse protocol-3 hello");
    int in_p[2], out_p[2];
    require(pipe(in_p) == 0 && pipe(out_p) == 0, "gateway pipes");
    close(in_p[1]);
    const int rc = ckgit::runCiGateway(cfg, "win-runner", *parsed_hello, in_p[0], out_p[1]);
    close(in_p[0]);
    close(out_p[1]);
    std::string hello_out;
    char buf[512];
    ssize_t n = 0;
    while ((n = read(out_p[0], buf, sizeof(buf))) > 0) hello_out.append(buf, static_cast<std::size_t>(n));
    close(out_p[0]);
    require(rc == 0 && ckgit::ciServerAdvertisesDependencyPermitV1(hello_out, 3),
            "protocol-3 gateway hello advertises dependency_admission=permit-v1");

    // Verify gateway fail-closed enforcement: a protocol-3 job with a dependency
    // lock cannot upload outputs (`put`) or report Success (`finish`) without a
    // durably consumed start permit for its active lease/attempt.
    ckgit::releaseCiClaim(state, job.job_id, claimed->lease.token);
    ckgit::CiJobRequest job2;
    job2.job_id = ckgit::generateCiId();
    job2.project_name = "demo";
    job2.ref = "refs/heads/main";
    job2.commit_id = commit_id;
    job2.client_id = "test";
    job2.queued_epoch_seconds = 1750000100;
    job2.auto_cancel = false;
    job2.dependency_lock_sha256 = lock_sha;
    ckgit::enqueueCiJob(state, job2);

    const auto claimed2 = ckgit::claimCiJob(state, opts);
    require(claimed2.has_value() && claimed2->job.job_id == job2.job_id,
            "second dependency-locked job claimed on protocol 3");
    require(rejects([&] {
              ckgit::verifyConsumedCiDependencyStartPermit(
                  state, job2.job_id, claimed2->lease.token, claimed2->job.attempt, lock_sha);
            }),
            "unpermitted job fails verifyConsumedCiDependencyStartPermit");

    const auto runGatewayCmd = [&](const std::string& cmd_line, const std::string& stdin_data) -> std::string {
      const auto parsed = ckgit::parseCiRunnerCommand(cmd_line);
      require(parsed.has_value(), "parse gateway cmd");
      int ip[2], op[2];
      require(pipe(ip) == 0 && pipe(op) == 0, "gateway pipes");
      if (!stdin_data.empty()) {
        const ssize_t w = write(ip[1], stdin_data.data(), stdin_data.size());
        require(w == static_cast<ssize_t>(stdin_data.size()), "write gateway stdin");
      }
      close(ip[1]);
      (void)ckgit::runCiGateway(cfg, "win-runner", *parsed, ip[0], op[1]);
      close(ip[0]);
      close(op[1]);
      std::string out;
      char b[512];
      ssize_t r = 0;
      while ((r = read(op[0], b, sizeof(b))) > 0) out.append(b, static_cast<std::size_t>(r));
      close(op[0]);
      return out;
    };

    const std::string finish_payload =
        "status=success\nstarted_epoch=1750000101\ndetail_hex=6f6b\n";
    const std::string refused_finish = runGatewayCmd(
        "ckgit-runner 3 finish " + job2.job_id + " " + claimed2->lease.token, finish_payload);
    require(refused_finish.rfind("error ", 0) == 0 &&
                refused_finish.find("permit") != std::string::npos,
            "gateway finish(Success) refuses dependency-locked job without consumed permit");

    // Issue permit without consuming yet -> still refused.
    const std::string issued_out = runGatewayCmd(
        "ckgit-runner 3 start-permit " + job2.job_id + " " + claimed2->lease.token + " " +
            inv_sha + " windows x64",
        {});
    require(issued_out.rfind("ok\n", 0) == 0, "gateway start-permit issues permit");
    const std::string permit_block = issued_out.substr(3);
    const std::string refused_unconsumed = runGatewayCmd(
        "ckgit-runner 3 finish " + job2.job_id + " " + claimed2->lease.token, finish_payload);
    require(refused_unconsumed.rfind("error ", 0) == 0,
            "gateway finish(Success) refuses unconsumed permit");

    // Consume permit via gateway -> verify passes.
    const std::string consumed_out = runGatewayCmd(
        "ckgit-runner 3 consume-permit " + job2.job_id + " " + claimed2->lease.token, permit_block);
    require(consumed_out == "ok\n", "gateway consume-permit succeeds");
    ckgit::verifyConsumedCiDependencyStartPermit(
        state, job2.job_id, claimed2->lease.token, claimed2->job.attempt, lock_sha);
    ckgit::releaseCiClaim(state, job2.job_id, claimed2->lease.token);
  }
}
