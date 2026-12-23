// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <optional>
#include <string>
#include <vector>

namespace ckgit {

// Parsing, help, and shell completion use the same command definitions. This
// entry point does not inspect configuration, Git, the filesystem, or the network.
// Pass argv without the executable name. A populated exit_code means the caller
// should print the supplied streams and exit; otherwise dispatch command with
// arguments. Normalized arguments retain nested command names for their handler.
struct CliInvocation {
  std::string command;
  std::vector<std::string> arguments;
  std::optional<int> exit_code;
  std::string standard_output;
  std::string standard_error;
};

CliInvocation prepareClientInvocation(const std::vector<std::string>& arguments);

// The names a shell asks for while the user types: which kind belongs at the
// cursor, and what was already typed that narrows it. Unlike the rest of the
// command line these come from the device and the server, so the generated
// completion scripts ask for them with
// `ckgit __complete [--prefix=TYPED] [WORD ...]`, WORDs being the complete
// words between `ckgit` and the cursor. Incomplete and invalid lines are normal
// here and never an error: they have kind kNone.
struct CompletionRequest {
  enum class Kind { kNone, kProjects, kBranches, kRuns, kJobs };
  Kind kind{Kind::kNone};
  std::string prefix;
  std::optional<std::string> config_path;
  std::optional<std::string> project;
  std::optional<std::string> repository;
  std::optional<std::string> run;
};
CompletionRequest completionRequest(const std::vector<std::string>& arguments);

// Empty command_path selects the global page. Unknown paths are rejected by
// prepareClientInvocation rather than being passed here.
std::string clientHelp(const std::vector<std::string>& command_path = {});
// The running binary's build identifier, shared by CLI version output and the
// dashboard. Contains neither a product prefix nor a trailing newline.
std::string buildVersion();
std::string clientVersion();
// A single "<program> <build-version>\n" line, the common --version output for
// every daemon and tool in the suite (they are all built from one buildVersion).
std::string versionLine(const std::string& program);

}  // namespace ckgit
