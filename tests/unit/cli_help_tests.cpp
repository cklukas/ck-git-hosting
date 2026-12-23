// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/cli_help.hpp"
#include "ckgit/process.hpp"
#include "ckgit/validation.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("CLI help: " + message);
}

void expectHelp(const std::vector<std::string>& arguments, const std::string& topic) {
  const auto result = ckgit::prepareClientInvocation(arguments);
  require(result.exit_code == 0, "help should exit successfully: " + topic);
  require(result.standard_error.empty(), "help should not write stderr: " + topic);
  require(result.standard_output.find("Usage:") != std::string::npos, "help should include usage: " + topic);
  require(result.standard_output.find("Examples:") != std::string::npos, "help should include examples: " + topic);
  require(result.standard_output.find("Scope and defaults:") != std::string::npos, "help should explain scope: " + topic);
  require(result.standard_output.find("Effects:") != std::string::npos, "help should explain consequences: " + topic);
  require(result.standard_output.find("Exit codes:") != std::string::npos, "help should explain recovery: " + topic);
}

void expectError(const std::vector<std::string>& arguments, const std::string& detail,
                 const std::string& help_topic) {
  const auto result = ckgit::prepareClientInvocation(arguments);
  require(result.exit_code == 2, "bad arguments should exit 2: " + detail);
  require(result.standard_output.empty(), "bad arguments should not write stdout: " + detail);
  require(result.standard_error.find(detail) != std::string::npos, "error should identify " + detail);
  require(result.standard_error.find("Try 'ckgit help" + help_topic + "'.") != std::string::npos,
          "error should point to relevant help: " + help_topic);
}

// docs/reference/commands.md shows each command with its options; the help
// text is generated from the parser's own table, so it decides what exists.
void expectReferenceIsComplete(const std::vector<std::vector<std::string>>& command_paths) {
  const char* source = std::getenv("CKGIT_SOURCE_ROOT");
  const auto root = source != nullptr && *source != '\0' ? std::filesystem::path(source) : std::filesystem::current_path();
  std::ifstream input(root / "docs" / "reference" / "commands.md");
  require(input.good(), "docs/reference/commands.md is readable");
  std::vector<std::string> lines;
  for (std::string line; std::getline(input, line);) lines.push_back(line + " ");
  for (const auto& path : command_paths) {
    std::string prefix = "ckgit";
    for (const auto& word : path) prefix += " " + word;
    prefix += " ";
    std::string shown;
    for (const auto& line : lines) {
      if (line.starts_with(prefix)) shown += line;
    }
    auto arguments = path;
    arguments.push_back("--help");
    const auto help = ckgit::prepareClientInvocation(arguments).standard_output;
    // A command with subcommands is shown through them.
    if (help.find("\nCommands:\n") != std::string::npos) continue;
    require(!shown.empty(), "the reference lacks the command '" + prefix + "'");
    std::size_t line_start = help.find("\nOptions:\n");
    while (line_start != std::string::npos) {
      ++line_start;
      if (help.compare(line_start, 4, "  --") == 0) {
        const auto option = help.substr(line_start + 2, help.find_first_of(" ,\n", line_start + 2) - line_start - 2);
        require(option == "--config" || option == "--help" || shown.find(option) != std::string::npos,
                "the reference lacks " + option + " of '" + prefix + "'");
      }
      line_start = help.find('\n', line_start);
    }
  }
}

}  // namespace

void testCliHelp() {
  const std::vector<std::vector<std::string>> command_paths{
      {"setup"}, {"doctor"}, {"projects"}, {"fetch"}, {"update"}, {"checkout", "forget"},
      {"publish"}, {"sync"}, {"status"}, {"branches"}, {"clone"}, {"scan"}, {"web"}, {"open"},
      {"release"}, {"release", "list"}, {"release", "download"},
      {"checkout"}, {"checkout", "list"}, {"checkout", "set-canonical"},
      {"checkout", "migrate"}, {"register"}, {"link"}, {"create"}, {"default-branch"}, {"config"},
      {"config", "show"}, {"completion"}, {"version"},
      {"ci"}, {"ci", "status"}, {"ci", "list"}, {"ci", "show"}, {"ci", "log"}, {"ci", "watch"},
      {"ci", "artifacts"}, {"ci", "download"}, {"ci", "lint"}, {"ci", "cancel"}};
  for (const auto& path : command_paths) {
    const auto topic = path.front();
    auto long_help = path;
    long_help.push_back("--help");
    expectHelp(long_help, topic);
    auto short_help = path;
    short_help.push_back("-h");
    expectHelp(short_help, topic);
    auto help_command = path;
    help_command.insert(help_command.begin(), "help");
    expectHelp(help_command, topic);
    require(ckgit::prepareClientInvocation(long_help).standard_output ==
                ckgit::prepareClientInvocation(short_help).standard_output &&
            ckgit::prepareClientInvocation(long_help).standard_output ==
                ckgit::prepareClientInvocation(help_command).standard_output,
            "all help spellings should share a definition");
  }
  expectReferenceIsComplete(command_paths);
  const auto global = ckgit::prepareClientInvocation({"--help"});
  require(global.exit_code == 0 && global.standard_error.empty(), "global help should use stdout");
  require(global.standard_output == ckgit::prepareClientInvocation({"-h"}).standard_output &&
              global.standard_output == ckgit::prepareClientInvocation({"help"}).standard_output,
          "global aliases should agree");
  require(global.standard_output.find("[--config PATH]") != std::string::npos,
          "configuration should be shown as optional");
  require(global.standard_output.find("private managed-checkout inventory") != std::string::npos,
          "global help should describe shared management");
  require(ckgit::prepareClientInvocation({"publish", "--config", "/nonexistent/config", "--help"}).exit_code == 0,
          "help must never load even an explicit configuration path");
  require(ckgit::prepareClientInvocation({"checkout", "--config", "/nonexistent/config", "list", "-h"}).exit_code == 0,
          "nested help should allow options before the subcommand");
  const auto version = ckgit::prepareClientInvocation({"--version"});
  require(version.exit_code == 0 && version.standard_output.rfind("ckgit ", 0) == 0 &&
              version.standard_output.size() > 7 && version.standard_error.empty(),
          "version should identify the build on stdout");
  const auto build = ckgit::buildVersion();
  require(!build.empty() && build.find_first_of("\r\n") == std::string::npos && !build.starts_with("ckgit "),
          "shared build identifier should omit the CLI product prefix and line terminator");
  require(version.standard_output == "ckgit " + build + "\n" &&
              ckgit::clientVersion() == version.standard_output,
          "CLI and dashboard should use the same running build identifier");
  // Every daemon prints "<program> <build>\n" from the same helper, so the four
  // suite versions the operator sees are all rooted in one build identifier.
  require(ckgit::versionLine("ck-ci-runnerd") == "ck-ci-runnerd " + build + "\n" &&
              ckgit::versionLine("ckgit") == ckgit::clientVersion(),
          "daemon --version lines should share the CLI's build identifier");

  expectError({}, "a command is required", "");
  expectError({"puslish"}, "unknown command 'puslish'", "");
  expectError({"--unknown"}, "unknown option '--unknown'", "");
  expectError({"help", "unknown"}, "unknown help topic", "");
  expectError({"checkout", "unknown"}, "unknown checkout command", " checkout");
  expectError({"checkout"}, "subcommand is required", " checkout");
  expectError({"publish", "--wat"}, "unknown option '--wat'", " publish");
  expectError({"sync", "--repo"}, "--repo requires PATH", " sync");
  expectError({"sync", "--repo", "--dry-run"}, "--repo requires PATH", " sync");
  expectError({"publish", "--branch="}, "--branch must not be empty", " publish");
  expectError({"publish", "--branch=bad..name"}, "valid local Git branch name", " publish");
  expectError({"create", "project.git"}, "NAME must not end in .git", " create");
  expectError({"clone"}, "missing required argument NAME", " clone");
  expectError({"clone", "--all"}, "requires --into DIR", " clone");
  expectError({"clone", "--all", "--project", "one", "--into", "."}, "choose --all or --project", " clone");
  expectError({"clone", "--all", "--into", ".", "one"}, "no positional arguments", " clone");
  expectError({"clone", "one", "--dry-run"}, "apply to bulk clone", " clone");
  expectError({"fetch", "--all", "--repo", "."}, "choose one scope", " fetch");
  expectError({"update", "--project", "one", "--repo", "."}, "choose one scope", " update");
  require(!ckgit::prepareClientInvocation({"clone", "--all", "--into", ".", "--yes"}).exit_code,
          "bulk clone omits the single-project positional argument");
  const auto selected_clone = ckgit::prepareClientInvocation({"clone", "--project=one", "--project", "one", "--project", "two", "--into", "."});
  require(!selected_clone.exit_code && selected_clone.arguments ==
              std::vector<std::string>{"--project", "one", "--project", "two", "--into", "."},
          "bulk selection is repeatable and deduplicated");
  const auto dash_forget = ckgit::prepareClientInvocation({"checkout", "forget", "--yes", "--", "--config"});
  require(!dash_forget.exit_code && dash_forget.arguments ==
              std::vector<std::string>{"forget", "--yes", "--", "--config"},
          "forget preserves a project name that looks like an option");
  expectError({"clone", "project", "folder", "extra"}, "unexpected argument 'extra'", " clone");
  expectError({"web", "--port", "65536"}, "--port must be a port between 1 and 65535", " web");
  expectError({"web", "--remote-port=0"}, "--remote-port must be a port", " web");
  expectError({"web", "bad@@host"}, "ADMIN-HOST must be an SSH host", " web");
  expectError({"open", "--run", "bad/run"}, "--run", " open");
  expectError({"open", "a", "b"}, "unexpected argument 'b'", " open");
  const auto opened = ckgit::prepareClientInvocation({"open", "--commit", "HEAD~1", "--no-open"});
  require(!opened.exit_code && opened.command == "open", "ckgit open accepts a revision");
  expectError({"publish", "--yes=false"}, "--yes does not take a value", " publish");
  expectError({"sync", "--repo", ".", "--scan"}, "--repo and --scan", " sync");
  expectError({"status", "--repo", ".", "--scan"}, "--repo and --scan", " status");
  expectError({"sync", "--replace-checkout"}, "--replace-checkout requires --repo PATH", " sync");
  expectError({"completion", "tcsh"}, "SHELL must be bash, zsh, fish, or powershell", " completion");
  expectError({"release"}, "a release subcommand is required", " release");
  expectError({"release", "list"}, "missing required argument PROJECT", " release list");
  expectError({"release", "download", "demo", "--bogus"}, "unknown option '--bogus'", " release download");
  const auto release_download = ckgit::prepareClientInvocation(
      {"release", "download", "--tag", "v1", "--asset", "packages", "--dashboard-url", "http://127.0.0.1:9",
       "--into", ".", "demo"});
  require(!release_download.exit_code &&
              release_download.arguments ==
                  std::vector<std::string>{"download",  "--tag", "v1",  "--asset", "packages", "--dashboard-url",
                                            "http://127.0.0.1:9", "--into", ".",       "demo"},
          "release download accepts its hidden test option alongside its documented ones");

  const std::string run = "00000000001727000000-abcd1234";
  expectError({"ci"}, "a ci subcommand is required", " ci");
  expectError({"ci", "rerun", run}, "unknown ci command 'rerun'", " ci");
  expectError({"ci", "enable"}, "unknown ci command 'enable'", " ci");
  expectError({"ci", "show"}, "missing required argument RUN", " ci show");
  expectError({"ci", "show", "bad/run"}, "RUN must be a CI run id", " ci show");
  expectError({"ci", "log", run, "4097"}, "STEP must be a number from 0 to 4096", " ci log");
  expectError({"ci", "log", run, "two"}, "STEP must be a number", " ci log");
  expectError({"ci", "list", "--limit", "65"}, "--limit must be a number from 1 to 64", " ci list");
  expectError({"ci", "watch", "--interval", "0"}, "--interval must be a number from 1 to 3600", " ci watch");
  expectError({"ci", "status", "--project", "one", "--all"}, "choose --project NAME or --all", " ci status");
  expectError({"ci", "download", run}, "missing required argument NAME", " ci download");
  expectError({"ci", "download", run, "bad/name"}, "NAME must be an artifact name", " ci download");
  expectError({"ci", "lint", "--rev", "--all"}, "--rev requires REV", " ci lint");
  expectError({"ci", "lint", "--rev=-x"}, "--rev must be a Git revision", " ci lint");
  expectError({"ci", "cancel", run, "--force"}, "unknown option '--force'", " ci cancel");
  expectError({"ci", "list", "extra"}, "unexpected argument 'extra'", " ci list");
  expectError({"default-branch", "bad..branch"}, "BRANCH must be a valid local Git branch name", " default-branch");
  expectError({"default-branch", "main", "extra"}, "unexpected argument 'extra'", " default-branch");
  expectError({"default-branch", "--force"}, "unknown option '--force'", " default-branch");
  const auto default_branch = ckgit::prepareClientInvocation(
      {"default-branch", "develop", "--project", "demo", "--yes", "--dry-run"});
  require(!default_branch.exit_code && default_branch.command == "default-branch" &&
              default_branch.arguments == std::vector<std::string>{"--project", "demo", "--yes", "--dry-run", "develop"},
          "default-branch normalizes its options and BRANCH");
  const auto ci_log = ckgit::prepareClientInvocation(
      {"ci", "--project", "demo", "log", "--follow", run, "2", "--config", "/path/to/client.ini"});
  require(!ci_log.exit_code && ci_log.command == "ci" &&
              ci_log.arguments == std::vector<std::string>{"log", "--project", "demo", "--follow", "--config",
                                                           "/path/to/client.ini", run, "2"},
          "ci subcommands accept options before and after the subcommand");
  const auto dash_run = ckgit::prepareClientInvocation({"ci", "download", "--", "-run", "-name"});
  require(!dash_run.exit_code && dash_run.arguments == std::vector<std::string>{"download", "--", "-run", "-name"},
          "ci keeps the positional boundary for run ids and names that begin with '-'");
  require(!ckgit::prepareClientInvocation({"ci", "lint", "--rev", "HEAD~1"}).exit_code,
          "ci lint takes a revision expression");
  require(ckgit::clientHelp({"ci", "watch"}).find("  5  The watched CI run finished without success") !=
              std::string::npos,
          "the exit-code help documents the unsuccessful-run code");

  const auto normalized = ckgit::prepareClientInvocation(
      {"--config=/path/to/client.ini", "publish", "--branch=main", "--branch", "main", "--branch", "topic", "--yes", "--yes", "--", "-folder"});
  require(!normalized.exit_code && normalized.command == "publish", "valid arguments should continue to dispatch");
  require(normalized.arguments == std::vector<std::string>{"--config", "/path/to/client.ini", "--branch", "main", "--branch", "topic", "--yes", "./-folder"},
          "normalization should preserve scope, deduplicate repeated selectors, and protect positional paths");
  const auto nested = ckgit::prepareClientInvocation(
      {"--config", "/path/to/client.ini", "checkout", "--scan", "list", "project"});
  require(!nested.exit_code && nested.command == "checkout" &&
              nested.arguments == std::vector<std::string>{"list", "--config", "/path/to/client.ini", "--scan", "project"},
          "nested commands should normalize options consistently");
  const auto show = ckgit::prepareClientInvocation({"config", "show"});
  require(!show.exit_code && show.arguments == std::vector<std::string>{"show"},
          "config show must permit the default configuration");
  const auto scan = ckgit::prepareClientInvocation({"scan", "--", "-one", "-two"});
  require(!scan.exit_code && scan.arguments == std::vector<std::string>{"./-one", "./-two"},
          "repeatable path positionals should preserve -- semantics");
  const auto dash_clone = ckgit::prepareClientInvocation({"clone", "--config", "/path/to/client.ini", "--", "--config", "-folder"});
  require(!dash_clone.exit_code && dash_clone.arguments ==
              std::vector<std::string>{"--config", "/path/to/client.ini", "--", "--config", "./-folder"},
          "clone retains the project argument boundary even when a project is named after an option");
  const auto dash_create = ckgit::prepareClientInvocation({"create", "--config", "/path/to/client.ini", "--", "--config"});
  require(!dash_create.exit_code && dash_create.arguments ==
              std::vector<std::string>{"--config", "/path/to/client.ini", "--", "--config"},
          "create retains the positional boundary for option-like project names");
  const auto dash_release_list = ckgit::prepareClientInvocation({"release", "list", "--json", "--", "--json"});
  require(!dash_release_list.exit_code && dash_release_list.arguments ==
              std::vector<std::string>{"list", "--json", "--", "--json"},
          "release list retains the positional boundary for option-like project names");
  const auto dash_checkout_list = ckgit::prepareClientInvocation({"checkout", "list", "--", "--scan"});
  require(!dash_checkout_list.exit_code && dash_checkout_list.arguments ==
              std::vector<std::string>{"list", "--", "--scan"},
          "checkout list retains the positional boundary for option-like project names");
  require(!ckgit::prepareClientInvocation({"checkout", "migrate", "--dry-run"}).exit_code,
          "migration should be documented and accepted by the same schema");
  require(!ckgit::prepareClientInvocation({"publish", "--verbose", "--dry-run"}).exit_code &&
              !ckgit::prepareClientInvocation({"sync", "--verbose", "--dry-run"}).exit_code,
          "both ref plans should offer explicit expansion");
  for (const auto* shell : {"bash", "zsh", "fish", "powershell"}) {
    const auto completion = ckgit::prepareClientInvocation({"completion", shell});
    require(completion.exit_code == 0 && completion.standard_error.empty(), "completion should work offline");
    for (const auto& path : command_paths) {
      require(completion.standard_output.find(path.back()) != std::string::npos,
              "completion should include all declared commands");
    }
    for (const auto* option : {"--verbose", "--dry-run", "--remote-port", "--no-tags", "--replace-checkout",
                               "--follow", "--interval", "--limit", "--rev"}) {
      const std::string opt_needle = std::string(shell) == "fish" ? std::string(option).substr(2) : std::string(option);
      require(completion.standard_output.find(opt_needle) != std::string::npos,
              "completion should share current option definitions");
    }
    require(completion.standard_output.find("--dashboard-url") == std::string::npos,
            "a hidden option should not appear in completion");
  }
  require(!ckgit::prepareClientInvocation({"status", "--json"}).exit_code, "status accepts --json");
  require(!ckgit::prepareClientInvocation({"checkout", "list", "--json"}).exit_code, "checkout list accepts --json");
  require(!ckgit::prepareClientInvocation({"sync", "--dry-run", "--json"}).exit_code, "sync --dry-run accepts --json");
  expectError({"sync", "--json"}, "--json on sync requires --dry-run", " sync");
  require(!ckgit::prepareClientInvocation({"doctor", "--json"}).exit_code, "doctor accepts --json");
  require(!ckgit::prepareClientInvocation({"branches", "--json", "--repo", "."}).exit_code, "branches accepts --json and --repo");
  require(!ckgit::prepareClientInvocation({"release", "download", "demo", "--output", "out.tar"}).exit_code,
          "release download accepts --output");
  expectError({"release", "download", "demo", "--into", ".", "--output", "out.tar"},
              "choose --into DIR or --output PATH", " release download");

  // CLI-12: doctor --timeout validation, duplicate single-value options, ci help accuracy, zsh _files guard.
  expectError({"doctor", "--timeout", "0"}, "--timeout must be a number from 1 to 60", " doctor");
  expectError({"doctor", "--timeout", "61"}, "--timeout must be a number from 1 to 60", " doctor");
  require(!ckgit::prepareClientInvocation({"doctor", "--timeout", "15"}).exit_code,
          "doctor --timeout should accept values between 1 and 60");
  expectError({"publish", "--config", "/tmp/a", "--config", "/tmp/b"},
              "--config may be given only once", " publish");
  const auto ci_help = ckgit::clientHelp({"ci"});
  require(ci_help.find("rerun") == std::string::npos &&
              ci_help.find("trigger") == std::string::npos &&
              ci_help.find("secrets") == std::string::npos,
          "ci help must not advertise nonexistent commands");
  const auto missing_sub = ckgit::prepareClientInvocation({"ci", "--project", "status"});
  require(missing_sub.exit_code == 2 &&
              missing_sub.standard_error.find("--project requires NAME") != std::string::npos,
          "ci --project status should report missing option value rather than treating status as value");
  const auto zsh_comp = ckgit::prepareClientInvocation({"completion", "zsh"});
  require(zsh_comp.standard_output.find("if ((in_help)); then") != std::string::npos &&
              zsh_comp.standard_output.find("if [[ $PREFIX != -* && $in_help == 0 ]]; then") != std::string::npos &&
              zsh_comp.standard_output.find("else _files; fi") != std::string::npos,
          "zsh completion should restrict help completion to subcommands and guard _files");

  // CLI-13: branch validation & shared SSH target validator.
  require(!ckgit::isValidBranchName("@"), "bare @ is not a valid branch name");
  require(!ckgit::isValidBranchName(".hidden"), "leading-dot branch component is invalid");
  require(!ckgit::isValidBranchName("a/.hidden"), "nested leading-dot branch component is invalid");
  require(ckgit::isValidBranchName("feature/v1.0"), "normal slash-bearing branch is valid");
  require(ckgit::isValidSshTarget("git@example.com") && ckgit::isValidSshTarget("my-host") &&
              ckgit::isValidSshTarget("admin@192.168.1.10"),
          "valid SSH targets should be accepted");
  require(!ckgit::isValidSshTarget("-bad") && !ckgit::isValidSshTarget("user@-bad") &&
              !ckgit::isValidSshTarget("a@@b") && !ckgit::isValidSshTarget("host/path") &&
              !ckgit::isValidSshTarget(".leading") && !ckgit::isValidSshTarget("trailing."),
          "malformed or option-like SSH targets should be rejected");

  // CLI-14: runProcess rejects embedded NUL bytes.
  bool rejected_nul = false;
  try {
    std::string bad = "echo";
    bad.push_back('\0');
    bad += "x";
    (void)ckgit::runProcess({bad}, std::chrono::milliseconds(1000), 1024);
  } catch (const std::invalid_argument&) {
    rejected_nul = true;
  }
  require(rejected_nul, "runProcess should reject embedded NUL bytes in arguments");
}
