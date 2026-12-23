// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <chrono>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "ckgit/ci_runner_protocol.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/ssh_command.hpp"
#include "ckgit/validation.hpp"

namespace {

constexpr int kDenied = 126;
constexpr int kUsage = 2;

struct Options {
  std::string client_id;
  std::filesystem::path repo_root;
  std::filesystem::path control_socket;
  std::optional<std::filesystem::path> state_root;
  std::optional<std::filesystem::path> git_exec_path;
  // Set for a CI runner key (see renderAuthorizedKeyLine): only ckgit-runner
  // operations, handed to the runner gateway.
  std::optional<std::filesystem::path> runner_config;
  std::filesystem::path runner_program{"/usr/bin/ck-ci-runnerd"};
  bool dry_run{false};
};

void usage(std::ostream& output) {
  output << "Usage: ck-git-shell --client-id ID --repo-root ROOT --control-socket PATH [--state-root ROOT]\n"
            "                    [--git-exec-path DIR] [--runner-config FILE [--runner-program PATH]] [--dry-run]\n";
}

bool parseOptions(int argc, char* argv[], Options* options) {
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--dry-run") {
      options->dry_run = true;
      continue;
    }
    if ((argument == "--client-id" || argument == "--repo-root" || argument == "--control-socket" ||
         argument == "--state-root" || argument == "--git-exec-path" ||
         argument == "--runner-config" || argument == "--runner-program") &&
        index + 1 < argc) {
      const std::string value = argv[++index];
      if (argument == "--runner-config") {
        options->runner_config.emplace(value);
      } else if (argument == "--runner-program") {
        options->runner_program = value;
      } else if (argument == "--client-id") {
        options->client_id = value;
      } else if (argument == "--repo-root") {
        options->repo_root = value;
      } else if (argument == "--state-root") {
        options->state_root.emplace(value);
      } else if (argument == "--git-exec-path") {
        options->git_exec_path.emplace(value);
      } else {
        options->control_socket = value;
      }
      continue;
    }
    return false;
  }
  return ckgit::isValidClientId(options->client_id) && !options->repo_root.empty() &&
         !options->control_socket.empty();
}

bool isSafeAbsoluteDirectoryPath(std::string_view raw) {
  if (raw.empty() || raw.size() > 512 || raw.front() != '/') {
    return false;
  }
  for (const unsigned char character : raw) {
    if (character < 0x20 || character == 0x7f) {
      return false;
    }
  }
  const std::filesystem::path candidate(raw);
  for (const auto& part : candidate) {
    if (part == "..") {
      return false;
    }
  }
  std::error_code error;
  return std::filesystem::is_directory(candidate, error) && !error;
}

void appendValidatedTmpDir(std::vector<std::string>& environment_values) {
  const char* temporary_root = std::getenv("TMPDIR");
  if (temporary_root == nullptr) return;
  const std::string_view value(temporary_root);
  if (isSafeAbsoluteDirectoryPath(value)) {
    environment_values.push_back("TMPDIR=" + std::string(value));
  }
}

bool isExecutableFile(const std::filesystem::path& candidate) {
  std::error_code error;
  return std::filesystem::is_regular_file(candidate, error) && !error &&
         ::access(candidate.c_str(), X_OK) == 0;
}

std::filesystem::path resolveGitServiceProgram(
    std::string_view service_name,
    const std::optional<std::filesystem::path>& git_exec_path) {
  if (git_exec_path.has_value()) {
    const std::string configured = git_exec_path->string();
    if (!isSafeAbsoluteDirectoryPath(configured)) {
      throw std::runtime_error("configured --git-exec-path is not a valid absolute directory");
    }
    const std::filesystem::path candidate = *git_exec_path / service_name;
    if (!isExecutableFile(candidate)) {
      throw std::runtime_error("configured --git-exec-path does not contain executable " +
                               std::string(service_name));
    }
    return candidate;
  }
  const std::vector<std::filesystem::path> trusted_directories = {
#ifdef CKGIT_GIT_EXEC_PATH
      std::filesystem::path(CKGIT_GIT_EXEC_PATH),
#endif
      "/usr/bin",
      "/usr/libexec/git-core",
      "/usr/lib/git-core",
      "/opt/homebrew/bin",
      "/usr/local/bin",
  };
  for (const auto& directory : trusted_directories) {
    const std::filesystem::path candidate = directory / service_name;
    if (isExecutableFile(candidate)) {
      return candidate;
    }
  }
  throw std::runtime_error("could not locate executable " + std::string(service_name));
}

std::string minimalPathForProgram(const std::filesystem::path& program) {
  const std::string dir = program.parent_path().string();
  if (!dir.empty() && dir != "/usr/bin" && dir != "/bin") {
    return "PATH=" + dir + ":/usr/bin:/bin";
  }
  return "PATH=/usr/bin:/bin";
}

void requireExistingRepository(const std::filesystem::path& repository) {
  std::error_code error;
  const auto status = std::filesystem::symlink_status(repository, error);
  if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
    throw std::runtime_error("requested repository is unavailable");
  }
}

// Git's protocol negotiation, when sshd passes it through (AcceptEnv).
void appendGitProtocol(std::vector<std::string>& environment_values) {
  if (const char* protocol = std::getenv("GIT_PROTOCOL")) {
    const std::string_view value(protocol);
    if (value.size() < 64 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
          return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '=' || c == ':';
        })) {
      environment_values.push_back("GIT_PROTOCOL=" + std::string(value));
    }
  }
}

[[noreturn]] void execGitService(const std::filesystem::path& program_path,
                                 const std::filesystem::path& repository,
                                 std::string_view client_id,
                                 std::string_view project_name,
                                 const std::optional<std::filesystem::path>& state_root,
                                 const std::filesystem::path& control_socket) {
  const std::string program = program_path.string();
  char* const arguments[] = {const_cast<char*>(program.c_str()),
                             const_cast<char*>(repository.c_str()), nullptr};
  std::vector<std::string> environment_values{minimalPathForProgram(program_path), "LANG=C",
                                               "CKGIT_CLIENT_ID=" + std::string(client_id),
                                               "CKGIT_PROJECT_NAME=" + std::string(project_name)};
  environment_values.push_back("CKGIT_CONTROL_SOCKET=" + control_socket.string());
  environment_values.push_back("CKGIT_REPOSITORY_ROOT=" + repository.parent_path().string());
  appendValidatedTmpDir(environment_values);
  if (state_root.has_value()) {
    environment_values.push_back("CKGIT_STATE_ROOT=" + state_root->string());
  }
  appendGitProtocol(environment_values);
  std::vector<char*> environment;
  environment.reserve(environment_values.size() + 1);
  for (auto& value : environment_values) {
    environment.push_back(value.data());
  }
  environment.push_back(nullptr);
  execve(program.c_str(), arguments, environment.data());
  throw std::runtime_error("could not start Git service: " + std::string(std::strerror(errno)));
}

// A runner key reaches nothing but the gateway: the validated command line is
// handed over whole, with a minimal environment.
int dispatchRunner(const Options& options, const char* original) {
  std::string reason;
  const auto command = ckgit::parseCiRunnerCommand(original, &reason);
  if (!command.has_value()) {
    std::cerr << "ck-git-shell: denied: " << reason << "\n";
    return kDenied;
  }
  if (options.client_id == ckgit::kCiPrimaryRunnerName) {
    std::cerr << "ck-git-shell: denied: reserved runner name\n";
    return kDenied;
  }
  if (options.dry_run) {
    std::cout << "runner " << original << " for " << options.client_id << "\n";
    return 0;
  }
  const std::string program = options.runner_program.string();
  const std::string config = options.runner_config->string();
  std::vector<std::string> arguments{program, "gateway", "--config", config, "--runner", options.client_id,
                                     "--command", original};
  std::vector<std::string> environment_values{"PATH=/usr/bin:/bin", "LANG=C"};
  appendValidatedTmpDir(environment_values);
  appendGitProtocol(environment_values);
  std::vector<char*> argv_raw;
  for (auto& argument : arguments) argv_raw.push_back(argument.data());
  argv_raw.push_back(nullptr);
  std::vector<char*> environment;
  for (auto& value : environment_values) environment.push_back(value.data());
  environment.push_back(nullptr);
  // As the runner of the server itself: what it stores in the state directory
  // belongs to this account alone, whatever mask sshd started this with.
  umask(0077);
  execve(program.c_str(), argv_raw.data(), environment.data());
  throw std::runtime_error("could not start the runner gateway: " + std::string(std::strerror(errno)));
}

int dispatch(const Options& options) {
  const char* original = std::getenv("SSH_ORIGINAL_COMMAND");
  if (original == nullptr) {
    std::cerr << "ck-git-shell: SSH_ORIGINAL_COMMAND is not set\n";
    return kDenied;
  }
  if (options.runner_config.has_value()) return dispatchRunner(options, original);
  std::string reason;
  const auto command = ckgit::parseSshOriginalCommand(original, &reason);
  if (!command.has_value()) {
    std::cerr << "ck-git-shell: denied: " << reason << "\n";
    return kDenied;
  }
  if (command->kind == ckgit::SshCommandKind::kRpc) {
    if (options.dry_run) {
      std::cout << "rpc " << command->rpc_operation;
      for (const auto& argument : command->rpc_arguments) {
        std::cout << " " << argument;
      }
      std::cout << " for " << options.client_id << "\n";
      return 0;
    }
    // The client waits 60 seconds for its answer. Giving up much earlier here
    // would report a failure for something that then succeeds: on a slow or busy
    // disk, creating a project alone can take longer than the usual 10 seconds.
    constexpr std::chrono::seconds kAnswerLimit{50};
    std::string response;
    const bool success = ckgit::forwardControlRpc(options.control_socket, options.client_id,
                                                  command->rpc_operation, command->rpc_arguments,
                                                  &response, kAnswerLimit);
    std::cout << response;
    return success ? 0 : 1;
  }

  const auto root = ckgit::validatedRepositoryRoot(options.repo_root);
  const std::optional<std::filesystem::path> state_root = options.state_root.has_value()
      ? std::optional<std::filesystem::path>(ckgit::validatedMetadataRoot(*options.state_root))
      : std::nullopt;
  const auto repository = ckgit::bareRepositoryPath(root, command->project_name);
  requireExistingRepository(repository);
  const std::string_view service_name = command->kind == ckgit::SshCommandKind::kUploadPack
                                            ? "git-upload-pack"
                                            : "git-receive-pack";
  const auto service_program = resolveGitServiceProgram(service_name, options.git_exec_path);
  if (options.dry_run) {
    std::cout << service_name << " " << repository.string() << " for " << options.client_id << "\n";
    return 0;
  }
  execGitService(service_program, repository, options.client_id, command->project_name, state_root,
                 options.control_socket);
}

}  // namespace

int main(int argc, char* argv[]) {
  try {
    Options options;
    if (!parseOptions(argc, argv, &options)) {
      usage(std::cerr);
      return kUsage;
    }
    return dispatch(options);
  } catch (const std::exception& error) {
    std::cerr << "ck-git-shell: denied: " << error.what() << "\n";
    return kDenied;
  }
}
