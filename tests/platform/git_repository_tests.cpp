// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/git_repository.hpp"
#include "ckgit/path_utf8.hpp"
#include "ckgit/process.hpp"
#include "ckgit/temp_directory.hpp"
#include "ckgit/windows.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_remote.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }

// Everything that would be lost with the folder is counted, and a branch that
// some working tree still needs is recognized. Leaves the repository as it was.
template <typename Git>
void testLocalWork(const Git& git, const std::filesystem::path& repo, const std::filesystem::path& root) {
  const auto start = ckgit::inspectRepository(repo);
  const auto& none = start.work;
  require(none.changed == 0 && none.untracked == 0 && none.stashes == 0 && none.detached_commits == 0 &&
              none.operation.empty() && !start.shallow && start.head_commit == start.branches.at(0).object_id,
          "a clean checkout holds no local work");
  std::ofstream(repo / "file.txt", std::ios::binary) << "changed\n";
  std::ofstream(repo / ckgit::pathFromUtf8("new \xc3\xbc.txt"), std::ios::binary) << "new\n";
  auto audit = ckgit::inspectRepository(repo);
  require(audit.work.changed == 1 && audit.work.untracked == 1 && audit.changed_entries == 2, "changed and untracked files");
  git({"stash", "push", "--include-untracked"});
  audit = ckgit::inspectRepository(repo);
  require(audit.work.stashes == 1 && audit.changed_entries == 0, "a stash");
  git({"stash", "drop"});

  git({"checkout", "--detach"});
  require(ckgit::inspectRepository(repo).work.detached_commits == 0, "a detached HEAD on a branch loses nothing");
  git({"commit", "--allow-empty", "-m", "Only here"});
  audit = ckgit::inspectRepository(repo);
  require(audit.detached_head && audit.work.detached_commits == 1, "a commit on no branch");
  git({"update-ref", "refs/remotes/ckgit/kept", "HEAD"});
  audit = ckgit::inspectRepository(repo, "ckgit");
  require(audit.work.detached_commits == 0 && audit.tracking.size() == 1 &&
              audit.tracking.at(0).name == "refs/remotes/ckgit/kept",
          "a remote-tracking branch names it as well");
  git({"update-ref", "-d", "refs/remotes/ckgit/kept"});
  git({"checkout", "main"});

  const auto linked = root / "linked";
  git({"worktree", "add", "-b", "topic", ckgit::pathToUtf8(linked)});
  audit = ckgit::inspectRepository(repo);
  require(ckgit::branchInUse(audit, "topic").has_value() && ckgit::branchInUse(audit, "main").has_value() &&
              !ckgit::branchInUse(audit, "other").has_value(),
          "a branch checked out in a linked working tree is in use");
  const auto linked_audit = ckgit::inspectRepository(linked);
  require(linked_audit.linked_worktree && linked_audit.git_directory != linked_audit.common_directory &&
              std::filesystem::equivalent(linked_audit.common_directory, audit.git_directory),
          "a linked working tree has its own metadata");
  // A rebase detaches HEAD, and comes back to its branch when it ends.
  std::filesystem::create_directory(linked_audit.git_directory / "rebase-merge");
  std::ofstream(linked_audit.git_directory / "rebase-merge" / "head-name", std::ios::binary) << "refs/heads/rebased\n";
  require(ckgit::inspectRepository(linked).work.operation == "rebase", "an unfinished rebase");
  require(ckgit::branchInUse(audit, "rebased").has_value(), "the branch being rebased is in use");
  std::filesystem::remove_all(linked_audit.git_directory / "rebase-merge");
  git({"worktree", "remove", "--force", ckgit::pathToUtf8(linked)});
  git({"branch", "-D", "topic"});
}

// A branch can be reached under several names and from several working trees.
// Whoever wants to move it has to learn of every use. Leaves the repository as
// it was.
template <typename Git>
void testBranchNames(const Git& git, const std::filesystem::path& repo, const std::filesystem::path& root) {
  git({"branch", "other"});
  git({"symbolic-ref", "refs/heads/first-alias", "refs/heads/main"});
  git({"symbolic-ref", "refs/heads/second-alias", "refs/heads/first-alias"});
  git({"symbolic-ref", "refs/heads/other-alias", "refs/heads/other"});
  auto audit = ckgit::inspectRepository(repo);
  require(audit.symbolic_branches == std::map<std::string, std::string>{{"first-alias", "refs/heads/main"},
                                                                        {"second-alias", "refs/heads/main"},
                                                                        {"other-alias", "refs/heads/other"}},
          "branches that are only another name");
  require(ckgit::branchInUse(audit, "first-alias").value_or("").ends_with(" as main") &&
              ckgit::branchInUse(audit, "second-alias").has_value() && !ckgit::branchInUse(audit, "other-alias").has_value(),
          "another name for a checked-out branch is in use");

  // Git names one working tree for a branch, and here it is this one.
  require(!ckgit::branchInUse(audit, "main", true).has_value(), "the only working tree of a branch is not elsewhere");
  const auto linked = root / "linked";
  git({"worktree", "add", "--force", ckgit::pathToUtf8(linked), "main"});
  audit = ckgit::inspectRepository(repo);
  require(ckgit::branchInUse(audit, "main", true).value_or("").find("linked") != std::string::npos,
          "the same branch in a second working tree");
  audit = ckgit::inspectRepository(linked);
  const auto elsewhere = ckgit::branchInUse(audit, "main", true);
  require(elsewhere.has_value() && elsewhere->find("linked") == std::string::npos, "and the first one seen from the second");
  git({"worktree", "remove", "--force", ckgit::pathToUtf8(linked)});
  for (const char* alias : {"first-alias", "second-alias", "other-alias"}) {
    git({"symbolic-ref", "--delete", std::string("refs/heads/") + alias});
  }

  git({"config", "core.ignoreCase", "true"});
  audit = ckgit::inspectRepository(repo);
  require(ckgit::branchInUse(audit, "MAIN").has_value() && !ckgit::branchInUse(audit, "OTHER").has_value(),
          "one file holds both spellings on a disk that ignores case");
  audit.current_branch = "Main";  // what HEAD says after `git checkout Main`
  audit.checked_out.clear();
  require(ckgit::branchInUse(audit, "main").value_or("").ends_with(" as Main"), "the branch checked out in other letters");
  git({"config", "core.ignoreCase", "false"});
  require(!ckgit::branchInUse(ckgit::inspectRepository(repo), "MAIN").has_value(), "elsewhere they are two branches");
  git({"config", "--unset", "core.ignoreCase"});
  git({"branch", "-D", "other"});
}

// Where Git connects is computed here instead of asking Git once per remote, so
// Git's own answer has to be the same for every combination of settings.
template <typename Git>
void testRemoteAddresses(const Git& git, const std::filesystem::path& repo) {
  const auto addresses = [](const std::vector<ckgit::RemoteUrl>& remotes) {
    std::string text;
    for (const auto& remote : remotes) text += remote.raw_url + "\n";
    return text;
  };
  const auto compare = [&](const std::string& situation) {
    const auto audit = ckgit::inspectRepository(repo, "ckgit");
    for (const bool push : {false, true}) {
      std::vector<std::string> command{"git", "-C", ckgit::pathToUtf8(repo), "remote", "get-url", "--all"};
      if (push) command.push_back("--push");
      command.push_back("ckgit");
      auto expected = ckgit::runProcess(command).output;
      expected.erase(std::remove(expected.begin(), expected.end(), '\r'), expected.end());
      const auto actual = addresses(push ? audit.push_remotes : audit.remotes);
      if (actual != expected) {
        throw std::runtime_error(situation + (push ? " (push)" : "") + ": Git uses " + expected + "but the audit says " + actual);
      }
    }
    return audit;
  };
  require(!compare("no settings").tracking_mapped_elsewhere, "the ordinary fetch mapping");
  // ckgit@example.invalid:fixture.git is the address of the remote. The settings
  // are written as text, because every Git process takes its time on Windows.
  const std::vector<std::string> settings{
      "[url \"git@mirror.invalid:\"]\n\tpushInsteadOf = ckgit@example.invalid:\n",         // 1
      "[url \"git@longer.invalid:x\"]\n\tpushInsteadOf = ckgit@example.invalid:fix\n",     // 2
      "[url \"git@fetch.invalid:\"]\n\tinsteadOf = ckgit@example.invalid:\n",              // 4
      "[url \"git@later.invalid:\"]\n\tinsteadOf = ckgit@example.invalid:\n",              // 8
      "[remote \"ckgit\"]\n\tpushurl = git@away.invalid:other.git\n",                      // 16
      "[remote \"ckgit\"]\n\tpushurl = ckgit@example.invalid:fixture.git\n",               // 32
      "[remote \"ckgit\"]\n\turl = short:second.git\n",                                    // 64
      "[url \"ssh://ckgit@second.invalid/\"]\n\tinsteadOf = short:\n",                     // 128
  };
  const auto file = repo / ".git" / "config";
  std::ifstream input(file, std::ios::binary);
  const std::string original(std::istreambuf_iterator<char>(input), {});
  input.close();
  for (const unsigned chosen : {1U, 1U + 2U, 4U, 4U + 8U, 1U + 4U, 16U, 1U + 16U + 32U, 4U + 32U, 64U, 1U + 64U, 64U + 128U, 255U}) {
    std::string text;
    for (std::size_t index = 0; index < settings.size(); ++index) {
      if ((chosen >> index & 1U) != 0) text += settings[index];
    }
    std::ofstream(file, std::ios::binary | std::ios::trunc) << original << text;
    compare(text);
  }
  std::ofstream(file, std::ios::binary | std::ios::trunc) << original;
  git({"config", "url.git@mirror.invalid:.pushInsteadOf", "ckgit@example.invalid:"});
  auto audit = compare("a push rule");
  require(ckgit::rewrittenUrl(audit, "ckgit@example.invalid:new.git", true) == "git@mirror.invalid:new.git" &&
              ckgit::rewrittenUrl(audit, "ckgit@example.invalid:new.git", false) == "ckgit@example.invalid:new.git",
          "the address of a remote that does not exist yet");
  git({"config", "--remove-section", "url.git@mirror.invalid:"});
  git({"config", "--add", "remote.ckgit.fetch", "+refs/heads/theirs:refs/heads/main"});
  require(ckgit::inspectRepository(repo, "ckgit").tracking_mapped_elsewhere &&
              !ckgit::inspectRepository(repo, "origin").tracking_mapped_elsewhere,
          "a fetch mapping into the local branches");
  git({"config", "--unset", "remote.ckgit.fetch", "refs/heads/main"});
  require(!ckgit::inspectRepository(repo, "ckgit").tracking_mapped_elsewhere, "the ordinary fetch mapping again");
}

// A submodule at another commit than the recorded one is not an edited file.
// Leaves the repository as it was.
template <typename Git>
void testMovedSubmodule(const Git& git, const std::filesystem::path& repo) {
  const auto before = ckgit::inspectRepository(repo).head_commit;
  git({"commit", "--allow-empty", "-m", "Second"});
  // Any repository will do as a submodule, even another copy of this one.
  git({"-c", "protocol.file.allow=always", "submodule", "add", ckgit::pathToUtf8(repo), "lib"});
  git({"commit", "-m", "With a library"});
  require(ckgit::inspectRepository(repo).changed_entries == 0, "a submodule at the recorded commit");
  const auto moved = ckgit::runProcess({"git", "-C", ckgit::pathToUtf8(repo / "lib"), "checkout", "--detach", "HEAD~1"});
  if (moved.exit_code || moved.timed_out) throw std::runtime_error("Git fixture failed: " + moved.output);
  auto audit = ckgit::inspectRepository(repo);
  require(audit.changed_entries == 1 && audit.moved_submodules == 1, "a submodule at another commit");
  std::ofstream(repo / "lib" / "new.txt", std::ios::binary) << "new\n";
  audit = ckgit::inspectRepository(repo);
  require(audit.changed_entries == 1 && audit.moved_submodules == 0, "a submodule with files of its own");
  git({"submodule", "deinit", "--force", "lib"});
  git({"reset", "--hard", before});
  std::error_code error;
  std::filesystem::remove_all(repo / "lib", error);
  std::ofstream(repo / "file.txt", std::ios::app) << "staged\n";
  git({"add", "file.txt"});
  audit = ckgit::inspectRepository(repo);
  require(audit.changed_entries == 1 && audit.moved_submodules == 0, "a staged file");
  git({"reset", "--hard", before});
}

int run(const std::vector<std::string>& args) {
  if (args.size() > 1 && args[1] == "ssh-shim") {
    std::filesystem::path config;
    std::string job, token;
    unsigned protocol = 1;
    std::size_t i = 2;
    for (; i + 1 < args.size(); i += 2) {
      if (args[i] == "--config") config = ckgit::pathFromUtf8(args[i + 1]);
      else if (args[i] == "--job") job = args[i + 1];
      else if (args[i] == "--token") token = args[i + 1];
      else if (args[i] == "--protocol") protocol = static_cast<unsigned>(std::stoul(args[i + 1]));
      else break;
    }
    return ckgit::runCiSshShim(config, job, token, {args.begin() + static_cast<std::ptrdiff_t>(i), args.end()}, protocol);
  }
  if (args.size() > 1 && args[1] == "-o") {
    const auto command = ckgit::parseCiRunnerCommand(args.back());
    if (!command || command->op != ckgit::CiRunnerOp::kUploadPack || command->protocol_version != 2 ||
        command->job_id != "native-job" || command->token != std::string(32, 'a') || command->project != "fixture") return 2;
    const auto repository = std::getenv("CKGIT_TEST_UPLOAD_REPO");
    if (!repository) return 2;
    return ckgit::execProcess({"git", "upload-pack", repository});
  }
  require(args.size() == 2 || args.size() == 3, "explicit scratch parent required");
  const auto root = ckgit::createTempDirectory(ckgit::pathFromUtf8(args[1]), "git-inspection-");
  struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); } } cleanup{root};
  const auto repo = root / ckgit::pathFromUtf8("repository \xc3\xbc \xf0\x9f\x98\x80");
  const auto empty = root / "empty-template";
  std::filesystem::create_directory(repo);
  std::filesystem::create_directory(empty);
  const auto git = [&](std::initializer_list<std::string> arguments) {
    std::vector<std::string> command{"git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
        "-c", "commit.gpgsign=false", "-c", "core.hooksPath=" + ckgit::pathToUtf8(empty), "-C", ckgit::pathToUtf8(repo)};
    command.insert(command.end(), arguments);
    const auto result = ckgit::runProcess(command);
    if (result.exit_code || result.timed_out) throw std::runtime_error("Git fixture failed: " + result.output);
  };
  git({"init", "--initial-branch=main", "--template=" + ckgit::pathToUtf8(empty)});
  std::ofstream(repo / "file.txt", std::ios::binary) << "initial\n";
  git({"add", "file.txt"});
  git({"commit", "-m", "Initial fixture"});
  git({"remote", "add", "ckgit", "ckgit@example.invalid:fixture.git"});
  auto audit = ckgit::inspectRepository(repo);
  require(std::filesystem::equivalent(audit.path, repo), "Unicode repository path roundtrip");
  require(audit.current_branch == "main" && !audit.detached_head && audit.changed_entries == 0, "clean repository audit");
  testLocalWork(git, repo, root);
  testBranchNames(git, repo, root);
  testRemoteAddresses(git, repo);
  testMovedSubmodule(git, repo);
  audit = ckgit::inspectRepository(repo);
  require(audit.remotes.size() == 1 && !audit.branches.empty(), "remote and ref inspection");
  std::ofstream(repo / "file.txt", std::ios::app) << "changed\n";
  require(ckgit::inspectRepository(repo).changed_entries == 1, "dirty status inspection");
  std::filesystem::create_directory(repo / "nested");
  require(ckgit::hasRepositoryContext(repo / "nested"), "nested repository context");
  require(!ckgit::hasRepositoryContext(empty), "non-repository context");
  const auto shallow = ckgit::discoverImmediateWorkingTrees(root);
  const auto recursive = ckgit::discoverWorkingTrees({root}, {});
  require(shallow.repositories.size() == 1 && recursive.repositories.size() == 1, "working tree discovery");
  const auto linked = root / "linked";
  git({"worktree", "add", "--detach", ckgit::pathToUtf8(linked), "HEAD"});
  const auto linked_audit = ckgit::inspectRepository(linked);
  require(linked_audit.linked_worktree && linked_audit.detached_head, "linked worktree inspection");
  if (args.size() == 3) {
    const auto config = root / ckgit::pathFromUtf8("client config \xc3\xbc.ini");
    const auto cli = [&](std::initializer_list<std::string> arguments, int expected = 0) {
      std::vector<std::string> command{args[2]};
      command.insert(command.end(), arguments);
      const auto result = ckgit::runProcess(command, std::chrono::seconds(30));
      if (result.exit_code != expected || result.timed_out) throw std::runtime_error("CLI fixture failed: " + result.output);
      return result.output;
    };
    cli({"--version"});
    cli({"help", "ci"});
    cli({"setup", "--yes", "--config", ckgit::pathToUtf8(config), "--server", "ckgit@example.invalid",
        "--client-id", "native-test", "--display-name", "Native \xc3\xbc", "--scan-root", ckgit::pathToUtf8(root)});
    const auto shown = cli({"config", "show", "--config", ckgit::pathToUtf8(config)});
    require(shown.find("Native \xc3\xbc") != std::string::npos, "native CLI Unicode configuration");
    const auto scanned = cli({"scan", "--config", ckgit::pathToUtf8(config), "--json"});
    require(scanned.find("repository \\u") != std::string::npos || scanned.find("repository \xc3\xbc") != std::string::npos,
        "native CLI Unicode scan");
    cli({"setup", "--yes", "--config", ckgit::pathToUtf8(config), "--server", "ckgit@different.invalid"}, 2);
    cli({"setup", "--yes", "--overwrite", "--config", ckgit::pathToUtf8(config), "--display-name", "Changed"});
#ifdef _WIN32
    cli({"setup", "--dry-run", "--overwrite", "--config", ckgit::pathToUtf8(config), "--scan-root", "~"});
#endif
  }
  {
    std::ofstream(repo / "newer.txt", std::ios::binary) << "second commit\n";
    git({"add", "newer.txt"});
    git({"commit", "-m", "Second fixture", "--", "newer.txt"});
    const auto head = ckgit::runProcess({"git", "-C", ckgit::pathToUtf8(repo), "rev-parse", "HEAD"});
    require(head.exit_code == 0, "checkout fixture commit");
    auto commit = head.output;
    while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
    ckgit::CiCheckoutRequest request;
    request.project = "fixture";
    request.commit = commit;
    request.ref = "refs/heads/main";
    request.spec.depth = 1;
    const auto generic = repo.generic_u8string();
    std::string url = "file://";
#ifdef _WIN32
    url += '/';
#endif
    url.append(generic.begin(), generic.end());
    const auto checkout = root / ckgit::pathFromUtf8("CI checkout \xc3\xbc");
    unsigned checkout_ticks = 0;
    ckgit::cloneCiCheckout(url, request, checkout, {}, {}, [&] { ++checkout_ticks; return true; });
    require(checkout_ticks > 1, "CI checkout maintains continuation during Git operations");
    bool cancelled_checkout = false;
    try { ckgit::cloneCiCheckout(url, request, root / "cancelled-checkout", {}, {}, [] { return false; }); }
    catch (const std::runtime_error& error) { cancelled_checkout = std::string(error.what()) == "checkout cancelled"; }
    require(cancelled_checkout && !std::filesystem::exists(root / "cancelled-checkout"),
        "cancelled checkout does not start Git");
    const auto count = ckgit::runProcess({"git", "-C", ckgit::pathToUtf8(checkout), "rev-list", "--count", "HEAD"});
    require(count.exit_code == 0 && (count.output == "1\n" || count.output == "1\r\n"), "native CI checkout is shallow");
    require(ckgit::inspectRepository(checkout).detached_head, "native CI checkout is detached");
    std::ifstream contents(checkout / "file.txt", std::ios::binary);
    require(std::string(std::istreambuf_iterator<char>(contents), {}) == "initial\n",
        "CI checkout uses committed bytes without host line-ending conversion");
    request.spec.archive = true;
    const auto archive = root / "archive-checkout";
    ckgit::cloneCiCheckout(url, request, archive);
    require(!std::filesystem::exists(archive / ".git") && std::filesystem::exists(archive / "newer.txt"),
        "native CI archive checkout drops Git metadata");
    ckgit::RunnerConfig runner;
    runner.server = "ckgit@example.invalid";
    runner.name = "native-test";
    runner.build_root = root / "runner-build";
    runner.ssh_program = ckgit::pathFromUtf8(args[0]);
    std::filesystem::create_directory(runner.build_root);
    const auto config = root / ckgit::pathFromUtf8("runner's config \xc3\xbc.ini");
    { std::ofstream output(config, std::ios::binary); output << ckgit::renderRunnerConfig(runner); }
    ckgit::CiRemoteTransport transport(runner, config, 2);
    request.spec.archive = false;
    const auto remote = root / ckgit::pathFromUtf8("remote checkout \xc3\xbc");
    ckgit::cloneCiCheckout(transport.fetchUrl("fixture"), request, remote,
        {"GIT_SSH_COMMAND=" + transport.gitSshCommand("native-job", std::string(32, 'a')),
         "GIT_SSH_VARIANT=ssh", "CKGIT_TEST_UPLOAD_REPO=" + ckgit::pathToUtf8(repo)});
    const auto remote_head = ckgit::runProcess({"git", "-C", ckgit::pathToUtf8(remote), "rev-parse", "HEAD"});
    require(remote_head.exit_code == 0 && remote_head.output.find(commit) == 0,
        "native SSH shim carries Git pack protocol with exact job credentials and Unicode configuration path");
  }
  std::cout << "native Git discovery, CI checkout and Unicode inspection tests passed\n";
  return 0;
}
}
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  try {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
#ifdef _WIN32
      args.push_back(ckgit::wideToUtf8(argv[i]));
#else
      args.emplace_back(argv[i]);
#endif
    }
    return run(args);
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
