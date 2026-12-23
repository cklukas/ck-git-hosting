// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "maintenance_commands.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

#include "ckgit/backup_schedule.hpp"
#include "ckgit/backup_status.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/integrity_check.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/mirror_service.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace {
namespace fs = std::filesystem;

constexpr int kUsage = 2;

// A command line that cannot be understood, as opposed to one that failed.
class UsageError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct Arguments {
  std::vector<std::string> names;
  std::map<std::string, std::string> values;
  std::set<std::string> flags;

  bool has(const std::string& flag) const { return flags.contains(flag); }
  const std::string* value(const std::string& option) const {
    const auto found = values.find(option);
    return found == values.end() ? nullptr : &found->second;
  }
};

Arguments parse(int argc, char* argv[], int start, const std::string& command, const std::set<std::string>& options,
                const std::set<std::string>& flags) {
  Arguments result;
  bool only_names = false;
  for (int index = start; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!only_names && argument == "--") only_names = true;
    else if (only_names || !argument.starts_with('-')) result.names.push_back(argument);
    else if (flags.contains(argument)) result.flags.insert(argument);
    else if (!options.contains(argument)) throw UsageError("unknown " + command + " option: " + argument);
    else if (index + 1 == argc) throw UsageError(argument + " requires a value");
    else result.values[argument] = argv[++index];
  }
  return result;
}

ckgit::ServerConfig serverConfig(const Arguments& arguments, const std::string& command) {
  const auto* path = arguments.value("--config");
  if (path == nullptr) throw UsageError(command + " requires --config FILE");
  auto config = ckgit::loadServerConfig(*path);
  if (!config.state_root.has_value()) throw std::runtime_error("state_root is not set in " + *path);
  return config;
}

std::uint64_t now() { return static_cast<std::uint64_t>(std::time(nullptr)); }

std::string timeText(std::uint64_t epoch_seconds) {
  if (epoch_seconds == 0) return "never";
  const auto time = static_cast<std::time_t>(epoch_seconds);
  std::tm parts{};
  char text[40];
  if (localtime_r(&time, &parts) == nullptr || std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &parts) == 0) return "unknown";
  return text;
}

// Asks on a terminal; elsewhere only --yes lets a change happen.
bool confirmed(const Arguments& arguments) {
  if (arguments.has("--dry-run")) { std::cout << "Preview only; nothing changed.\n"; return false; }
  if (arguments.has("--yes")) return true;
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    std::cout << "Preview only; use --yes to execute this plan.\n";
    return false;
  }
  std::cout << "Execute this plan? Type yes: " << std::flush;
  std::string answer;
  std::getline(std::cin, answer);
  if (answer == "yes") return true;
  std::cout << "Cancelled; nothing changed.\n";
  return false;
}

void refresh(const ckgit::ServerConfig& config, const std::string& project) {
  if (config.control_socket.empty()) return;
  try {
    ckgit::forwardControlRpc(config.control_socket, "admin", "refresh", {project}, nullptr, std::chrono::seconds(2));
  } catch (const std::exception&) {
    // The periodic index sweep finds the change as well.
  }
}

void record(const ckgit::ServerConfig& config, const std::string& kind, const std::string& project) {
  try {
    static_cast<void>(ckgit::appendHostedStateEvent(config.repo_root, *config.state_root, kind, project, "admin"));
  } catch (const std::exception& error) {
    std::cerr << "ckgit-admin: warning: the change is not in the event log: " << error.what() << "\n";
  }
}

ckgit::BackupSchedule backupSchedule(const Arguments& arguments) {
  const auto config = serverConfig(arguments, "backup");
  if (!config.backup.root.has_value()) {
    throw std::runtime_error("backup_root is not set in " + *arguments.value("--config") +
                             "; set it, or make a single backup with --output DIRECTORY");
  }
  ckgit::BackupSchedule schedule;
  schedule.paths = {config.repo_root, *config.state_root, std::nullopt};
  schedule.settings = config.backup;
  schedule.new_directory = arguments.has("--new-directory");
  schedule.trust_clock = arguments.has("--trust-clock");
  if (!arguments.has("--no-server-config")) schedule.server_files = ckgit::serverConfigurationFiles(*arguments.value("--config"));
  schedule.log = [](const std::string& text) { std::cout << text << std::endl; };
  return schedule;
}

std::string outcomeJson(const ckgit::BackupOutcome& outcome) {
  return "{\"success_epoch_seconds\":" + std::to_string(outcome.success_at) + ",\"seconds\":" + std::to_string(outcome.success_seconds) +
         ",\"bytes\":" + std::to_string(outcome.success_bytes) + ",\"new_bytes\":" + std::to_string(outcome.success_new_bytes) +
         ",\"backup\":\"" + ckgit::escapeJson(outcome.success_set) + "\",\"failing\":" + (outcome.failing() ? "true" : "false") +
         ",\"failure_epoch_seconds\":" + std::to_string(outcome.failure_at) + ",\"failure\":\"" + ckgit::escapeJson(outcome.failure) + "\"}";
}

void printOutcome(const std::string& name, const ckgit::BackupOutcome& outcome) {
  std::cout << name << ": " << timeText(outcome.success_at);
  if (outcome.success_at != 0) {
    std::cout << " (" << outcome.success_set << ", " << ckgit::formatBytes(outcome.success_bytes) << ", "
              << ckgit::formatBytes(outcome.success_new_bytes) << " of it new, took " << ckgit::formatDuration(outcome.success_seconds) << ")";
  }
  std::cout << "\n";
  if (outcome.failing()) std::cout << "  failed " << timeText(outcome.failure_at) << ": " << outcome.failure << "\n";
}

int backupStatus(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 3, "backup status", {"--config"}, {"--json"});
  if (!arguments.names.empty()) throw UsageError("backup status takes no names");
  const auto config = serverConfig(arguments, "backup status");
  const auto status = ckgit::loadBackupStatus(*config.state_root);
  std::vector<ckgit::BackupSet> sets;
  std::string unreadable;
  if (config.backup.root.has_value()) {
    try {
      sets = ckgit::listBackupSets(*config.backup.root);
    } catch (const std::exception& error) {
      unreadable = error.what();
    }
  }
  const bool failing = status.backup.failing() || (config.backup.copy_to.has_value() && status.copy.failing()) || !unreadable.empty();
  if (arguments.has("--json")) {
    std::cout << "{\"schema_version\":1,\"configured\":" << (config.backup.root.has_value() ? "true" : "false")
              << ",\"running_since_epoch_seconds\":" << status.running_since << ",\"backup\":" << outcomeJson(status.backup)
              << ",\"copy\":" << outcomeJson(status.copy) << ",\"verified_epoch_seconds\":" << status.verified_at << ",\"verified_backup\":\""
              << ckgit::escapeJson(status.verified_set) << "\",\"note\":\"" << ckgit::escapeJson(status.note) << "\",\"clock_doubt\":\""
              << ckgit::escapeJson(status.clock_doubt) << "\",\"missing_projects\":[";
    for (std::size_t index = 0; index < status.missing.size(); ++index) std::cout << (index ? "," : "") << "\"" << status.missing[index] << "\"";
    std::cout << "],\"backups\":[";
    for (std::size_t index = 0; index < sets.size(); ++index) std::cout << (index ? "," : "") << "\"" << sets[index].name << "\"";
    std::cout << "]}\n";
    return failing ? 1 : 0;
  }
  if (!config.backup.root.has_value()) {
    std::cout << "No scheduled backup: backup_root is not set.\n";
    return 0;
  }
  if (status.running_since != 0) std::cout << "Running since " << timeText(status.running_since) << " (process " << status.running_pid << ")\n";
  printOutcome("Last backup", status.backup);
  if (config.backup.copy_to.has_value()) printOutcome("Last second copy to " + *config.backup.copy_to, status.copy);
  std::cout << "Last complete check: " << timeText(status.verified_at) << (status.verified_set.empty() ? "" : " (" + status.verified_set + ")") << "\n";
  if (!status.note.empty()) std::cout << "Note: " << status.note << "\n";
  if (!status.clock_doubt.empty()) {
    std::cout << "No backup is removed for its age: " << status.clock_doubt
              << ". If the clock is right, run the backup once with --trust-clock.\n";
  }
  if (!status.missing.empty()) {
    std::cout << "These projects are gone, although nobody removed them. Bring them back with\n"
              << "`ckgit-admin restore-project PROJECT --from BACKUP`, or confirm it with `ckgit-admin remove-project PROJECT`:\n";
    for (const auto& project : status.missing) std::cout << "  " << project << "\n";
  }
  if (!unreadable.empty()) std::cout << "backup_root cannot be read: " << unreadable << "\n";
  std::cout << "Backups in " << config.backup.root->string() << ":\n";
  for (const auto& set : sets) std::cout << "  " << set.name << "\n";
  return failing ? 1 : 0;
}

int scheduledBackup(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 2, "backup", {"--config"}, {"--verify", "--new-directory", "--trust-clock", "--no-server-config"});
  if (!arguments.names.empty()) throw UsageError("backup takes no names; see ckgit-admin --help");
  const auto schedule = backupSchedule(arguments);
  return (arguments.has("--verify") ? ckgit::verifyNewestBackup(schedule) : ckgit::runScheduledBackup(schedule)) ? 0 : 1;
}

int checkRepositoriesCommand(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 2, "check-repositories", {"--config", "--minutes"}, {});
  if (arguments.names.size() > 1) throw UsageError("check-repositories takes at most one project");
  const auto config = serverConfig(arguments, "check-repositories");
  ckgit::IntegrityCheck check;
  check.repo_root = config.repo_root;
  check.state_root = *config.state_root;
  if (!arguments.names.empty()) check.project = arguments.names.front();
  if (const auto* minutes = arguments.value("--minutes")) {
    unsigned number = 0;
    const auto [end, error] = std::from_chars(minutes->data(), minutes->data() + minutes->size(), number);
    if (error != std::errc{} || end != minutes->data() + minutes->size() || number == 0 || number > 10080) {
      throw UsageError("--minutes must be 1 to 10080");
    }
    check.budget = std::chrono::minutes(number);
  }
  check.log = [](const std::string& text) { std::cout << text << std::endl; };
  const auto summary = ckgit::checkRepositories(check);
  std::cout << "Checked: " << summary.checked << ", damaged: " << summary.damaged;
  if (summary.waiting != 0) std::cout << ", left for the next run: " << summary.waiting;
  std::cout << "\n";
  return summary.damaged == 0 ? 0 : 1;
}

// PROJECT and one of --branch NAME, --tag NAME, as a full ref name.
std::string refArgument(const Arguments& arguments, const std::string& command) {
  const auto *branch = arguments.value("--branch"), *tag = arguments.value("--tag");
  if (arguments.names.size() != 1 || (branch == nullptr) == (tag == nullptr)) {
    throw UsageError("usage: ckgit-admin " + command + " PROJECT (--branch NAME | --tag NAME) --config FILE");
  }
  return branch != nullptr ? "refs/heads/" + *branch : "refs/tags/" + *tag;
}

int deleteRef(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 2, "delete-ref", {"--config", "--branch", "--tag"}, {"--dry-run", "--yes"});
  const auto ref = refArgument(arguments, "delete-ref");
  const auto config = serverConfig(arguments, "delete-ref");
  const auto& project = arguments.names.front();
  const bool tag = ref.starts_with("refs/tags/");
  const std::string name = *arguments.value(tag ? "--tag" : "--branch");
  const auto plan = ckgit::deleteHostedRef(config.repo_root, project, ref, now(), true);
  std::cout << "Would delete the " << (tag ? "tag " : "branch ") << name << " of " << project << ", now at " << plan.object << ".\n"
            << "Its commits are kept for 90 days; until then `ckgit-admin restore-ref` brings it back.\n";
  const bool release = tag && ckgit::isValidReleaseTag(name) && fs::exists(*config.state_root / "releases" / project / name);
  if (release) std::cout << "The release of this tag and its files are deleted for good.\n";
  if (!confirmed(arguments)) return 0;
  const auto deleted = ckgit::deleteHostedRef(config.repo_root, project, ref, now());
  if (release) ckgit::removeCiRelease(*config.state_root, project, name);
  record(config, tag ? "tag-deleted" : "branch-deleted", project);
  ckgit::noteMirrorWork(*config.state_root, project);
  refresh(config, project);
  std::cout << "Deleted " << name << " (was " << deleted.object << ").\n";
  return 0;
}

int deletedRefs(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 2, "deleted-refs", {"--config"}, {"--json"});
  if (arguments.names.size() != 1) throw UsageError("usage: ckgit-admin deleted-refs PROJECT --config FILE [--json]");
  const auto config = serverConfig(arguments, "deleted-refs");
  const auto all = ckgit::listDeletedRefs(config.repo_root, arguments.names.front());
  if (arguments.has("--json")) {
    std::cout << "{\"schema_version\":1,\"deleted\":[";
    for (std::size_t index = 0; index < all.size(); ++index) {
      std::cout << (index ? "," : "") << "{\"ref\":\"" << ckgit::escapeJson(all[index].ref) << "\",\"object\":\"" << all[index].object
                << "\",\"deleted_epoch_seconds\":" << all[index].deleted_at << "}";
    }
    std::cout << "]}\n";
    return 0;
  }
  if (all.empty()) std::cout << "No deleted branch or tag is kept.\n";
  for (const auto& deleted : all) {
    const bool tag = deleted.ref.starts_with("refs/tags/");
    std::cout << timeText(deleted.deleted_at) << "  " << (tag ? "tag     " : "branch  ") << deleted.object << "  "
              << deleted.ref.substr(deleted.ref.find('/', 5) + 1) << "\n";
  }
  return 0;
}

int restoreRef(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 2, "restore-ref", {"--config", "--branch", "--tag", "--as"}, {});
  const auto ref = refArgument(arguments, "restore-ref");
  const auto config = serverConfig(arguments, "restore-ref");
  const auto& project = arguments.names.front();
  const bool tag = ref.starts_with("refs/tags/");
  const auto* target = arguments.value("--as");
  const auto restored = ckgit::restoreDeletedRef(config.repo_root, project, ref,
                                                 target == nullptr ? std::string{} : (tag ? "refs/tags/" : "refs/heads/") + *target);
  record(config, tag ? "tag-restored" : "branch-restored", project);
  ckgit::noteMirrorWork(*config.state_root, project);
  refresh(config, project);
  std::cout << "Restored " << restored.ref << " at " << restored.object << ".\n";
  return 0;
}

int adoptRepoRoot(int argc, char* argv[]) {
  const auto arguments = parse(argc, argv, 2, "adopt-repo-root", {"--config"}, {"--dry-run", "--yes"});
  if (!arguments.names.empty()) throw UsageError("adopt-repo-root takes no names");
  const auto config = serverConfig(arguments, "adopt-repo-root");
  const auto identity = ckgit::inspectRepositoryRoot(config.repo_root, *config.state_root);
  if (identity.confirmed) {
    std::cout << config.repo_root.string() << " is already known as the repository root of this server.\n";
    return 0;
  }
  std::vector<std::string> missing;
  for (const auto& project : ckgit::listProjectMetadataNames(*config.state_root)) {
    if (!fs::exists(fs::symlink_status(config.repo_root / (project + ".git")))) missing.push_back(project);
  }
  std::cout << "Would accept " << config.repo_root.string() << " as the repository root of this server: " << identity.doubt << ".\n";
  if (missing.empty()) {
    std::cout << "Every project this server knows is there.\n";
  } else {
    std::cout << "These projects are not there. What the server knows about them is kept until you bring them back with\n"
              << "`ckgit-admin restore-project` or give them up with `ckgit-admin remove-project`:\n";
    for (const auto& project : missing) std::cout << "  " << project << "\n";
  }
  if (!confirmed(arguments)) return 0;
  ckgit::adoptRepositoryRoot(config.repo_root, *config.state_root);
  std::cout << "Accepted.\n";
  return 0;
}

}  // namespace

void maintenanceUsage(std::ostream& output) {
  output << "  ckgit-admin backup --config FILE [--verify] [--new-directory] [--trust-clock] [--no-server-config]\n"
         << "  ckgit-admin backup status --config FILE [--json]\n"
         << "  ckgit-admin check-repositories [PROJECT] --config FILE [--minutes N]\n"
         << "  ckgit-admin delete-ref PROJECT (--branch NAME | --tag NAME) --config FILE [--dry-run] [--yes]\n"
         << "  ckgit-admin deleted-refs PROJECT --config FILE [--json]\n"
         << "  ckgit-admin restore-ref PROJECT (--branch NAME | --tag NAME) [--as NAME] --config FILE\n"
         << "  ckgit-admin adopt-repo-root --config FILE [--dry-run] [--yes]\n";
}

std::optional<int> maintenanceCommand(int argc, char* argv[]) {
  if (argc < 2) return std::nullopt;
  const std::string verb = argv[1];
  using Command = int (*)(int, char*[]);
  Command command = nullptr;
  if (verb == "backup") {
    // With --output it is a single backup to a place of the user's choice.
    if (argc > 2 && std::string_view(argv[2]) == "status") command = backupStatus;
    else if (std::none_of(argv + 2, argv + argc, [](const char* argument) { return std::string_view(argument) == "--output"; })) command = scheduledBackup;
  }
  if (verb == "check-repositories") command = checkRepositoriesCommand;
  if (verb == "delete-ref") command = deleteRef;
  if (verb == "deleted-refs") command = deletedRefs;
  if (verb == "restore-ref") command = restoreRef;
  if (verb == "adopt-repo-root") command = adoptRepoRoot;
  if (command == nullptr) return std::nullopt;
  try {
    return command(argc, argv);
  } catch (const UsageError& error) {
    std::cerr << "ckgit-admin: " << error.what() << "\n";
    return kUsage;
  }
}
