// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <chrono>
#include <charconv>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <exception>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <sys/stat.h>
#include <vector>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/mount.h>
#endif

#include "ckgit/authorized_keys.hpp"
#include "ckgit/backup_schedule.hpp"
#include "ckgit/ci_control.hpp"
#include "ckgit/ci_rerun.hpp"
#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_dependency_store.hpp"
#include "ckgit/ci_dependency_commit.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/web_renderer.hpp"
#include "ckgit/install_layout.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/notify.hpp"
#include "ckgit/recovery.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/server_doctor.hpp"
#include "ckgit/process.hpp"
#include "ckgit/text.hpp"
#include "maintenance_commands.hpp"
#include "mirror_command.hpp"

namespace {

constexpr int kUsage = 2;
constexpr std::size_t kMaximumKeyFileBytes = 8 * 1024;

std::string adminJsonEscape(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 8);
  for (const unsigned char c : input) {
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
      out += buf;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

void usage(std::ostream& output) {
  output << "Usage:\n"
         << "  ckgit-admin create NAME (--config FILE | --repo-root ROOT) [--default-branch BRANCH] [--hook-directory PATH] [--dry-run]\n"
         << "  ckgit-admin default-branch NAME [BRANCH] (--config FILE | --repo-root ROOT [--state-root ROOT])\n"
         << "                             [--control-socket PATH] [--dry-run]\n"
         << "  ckgit-admin remove-project NAME (--config FILE | --repo-root ROOT --state-root ROOT [--pages-root ROOT])\n"
         << "                             [--control-socket PATH] [--dry-run] [--yes]\n"
         << "  ckgit-admin authorized-key --client-id ID --public-key FILE [--install [--authorized-keys FILE]]\n"
         << "                             [--config FILE] [--shell PATH] [--repo-root ROOT] [--control-socket PATH]\n"
         << "                             [--state-root ROOT] [--runner [--runner-config FILE]]\n"
         << "  ckgit-admin backup --output DIR [ROOT OPTIONS] [--no-server-config] [--allow-legacy-fsck] [--dry-run] [--yes]\n"
         << "  ckgit-admin verify-backup BACKUP [--allow-legacy-fsck]\n"
         << "  ckgit-admin restore-backup BACKUP [ROOT OPTIONS] [--allow-legacy-fsck] [--dry-run] [--yes]\n"
         << "  ckgit-admin trash list [ROOT OPTIONS] [--json]\n"
         << "  ckgit-admin trash purge [ENTRY | --all] [--older-than-days N] (--config FILE | --repo-root ROOT) [--dry-run] [--yes]\n"
         << "  ckgit-admin restore-project (ENTRY [--name NAME] | PROJECT --from BACKUP) [ROOT OPTIONS]\n"
         << "                             [--allow-legacy-fsck] [--dry-run] [--yes]\n"
         << "  ckgit-admin doctor (--config FILE | --repo-root ROOT --state-root ROOT) [--json]\n"
         << "  ckgit-admin notify test [--target NAME] --config FILE\n"
         << "  ckgit-admin notify status [--json] --config FILE\n"
         << "  ckgit-admin keys (list|audit) --authorized-keys FILE [--config FILE] [--json]\n"
         << "  ckgit-admin mirror (add|change|push|overwrite|delete|key|host-key|remove|list|status) [PROJECT] [ARGS]\n"
         << "                     (--config FILE | --repo-root ROOT --state-root ROOT); ckgit-admin mirror shows all of them\n"
         << "  ckgit-admin ci (enable|disable|status) NAME (--config FILE | --state-root ROOT)\n"
         << "  ckgit-admin ci runs NAME (--config FILE | --state-root ROOT) [--json]\n"
         << "  ckgit-admin ci log NAME RUN [STEP] [--job JOB] [--follow] (--config FILE | --state-root ROOT)\n"
         << "  ckgit-admin ci cancel NAME RUN (--config FILE | --state-root ROOT)\n"
         << "  ckgit-admin ci trigger NAME [--ref REF] (--config FILE | --repo-root ROOT --state-root ROOT)\n"
         << "  ckgit-admin ci rerun NAME RUN [--job JOB | --failed] (--config FILE | --repo-root ROOT --state-root ROOT)\n"
         << "  ckgit-admin ci prune [PROJECT | --all] [--keep-runs N] [--keep-days D] [--artifacts-only] [--dry-run] [--yes] (--config FILE | --state-root ROOT)\n"
         << "  ckgit-admin ci dependencies (request|check|register|list|approve|reject|revoke) PROJECT [ARGS] (--config FILE | --state-root ROOT)\n"
         << "  ckgit-admin runner add NAME --public-key FILE (--config FILE | --state-root ROOT) [--shell PATH]\n"
         << "                     [--labels LABEL[,LABEL...]]\n"
         << "  ckgit-admin runner labels NAME LABEL[,LABEL...]|- (--config FILE | --state-root ROOT)\n"
         << "  ckgit-admin runner (list [--json] | enable NAME | disable NAME | remove NAME) (--config FILE | --state-root ROOT)\n"
#ifdef __APPLE__
         << "  ckgit-admin runner macos-native setup --config RUNNER.INI --broker-user USER --work-root DIR [--toolchain DIR] [--dry-run]\n"
#ifdef CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM
         << "  ckgit-admin runner macos-vm restore-info\n"
         << "  ckgit-admin runner macos-vm install RESTORE-IPSW NEW-BASE DISK-GIB\n"
         << "  ckgit-admin runner macos-vm prepare-share NEW-DIRECTORY\n"
         << "  ckgit-admin runner macos-vm setup VM-BUNDLE [--provision-password-file FILE] [--setup-share DIR]\n"
         << "  ckgit-admin runner macos-vm validate VM-BUNDLE EXCHANGE-DIRECTORY\n"
         << "  ckgit-admin runner macos-vm status --config RUNNER.INI\n"
         << "  ckgit-admin runner macos-vm configure --config RUNNER.INI --base DIR --work-root DIR [--min-free-gib N]\n"
#endif
#endif
         ;
  maintenanceUsage(output);
  output << "\n"
         << "ROOT OPTIONS: --config FILE or --repo-root ROOT --state-root ROOT;\n"
         << "              optionally --hook-directory PATH to select destination post-receive hooks.\n"
         << "Recovery changes and remove-project first show their plan. Confirm on a terminal, or use --yes;\n"
         << "--dry-run validates without writing. Existing destinations are never overwritten.\n"
         << "backup saves reachable Git history, all refs/HEAD, original config for review, and private metadata.\n"
         << "verify-backup checks the SHA-256 inventory, Git objects, and metadata without restoring.\n"
         << "restore-backup requires a state directory without records; fresh hosting settings replace original Git config.\n"
         << "restore-project recovers Git from a retained trash entry, or from a backup with --from; it keeps that copy\n"
         << "and recreates no metadata.\n"
         << "ci commands read and write the private state root, so run them as the service account that owns\n"
         << "it, for example: sudo -u ckgit ckgit-admin ci enable NAME --config /etc/ck-git-hosting/server.ini\n"
         << "Paired devices inspect runs and cancel them with ckgit ci; enabling CI stays here.\n"
         << "runner add registers a remote CI runner and prints its restricted authorized_keys line (it may only\n"
         << "claim and run CI jobs); disable drains a runner: it finishes its job but claims no new one.\n"
         << "runner labels sets the labels a workflow's runs_on: can ask for (- clears them); a runner's name\n"
         << "is always one of its labels, and the primary's come from ci_runner_labels in the server config.\n"
         << "default-branch shows NAME's default branch, or points it at BRANCH, which must already exist on\n"
         << "the server. CI workflows without on: and ck-git Pages follow the default branch. Run it as the\n"
         << "service account too: sudo -u ckgit ckgit-admin default-branch NAME BRANCH --config FILE\n"
         << "Reflogs, unreachable objects, server OS settings, credentials, and SSH keys need separate backups.\n\n"
         << "authorized-key --install pairs a device: it adds the key, restricted to Git and ckgit, to the file\n"
         << "sshd reads for the ckgit account (" << ckgit::kInstalledAuthorizedKeys << "). Run it as root:\n"
         << "sudo ckgit-admin authorized-key --client-id laptop --public-key laptop.pub --install\n"
         << "It takes the paths from --config, or from " << ckgit::kInstalledServerConfig << " when that\n"
         << "exists, and refuses a key or client ID that is already in use. Without --install the command only\n"
         << "prints the line and changes nothing.\n";
}

int trashPurgeCommand(int argc, char* argv[]) {
  std::optional<std::filesystem::path> config;
  std::filesystem::path repo_root;
  std::optional<std::string> entry_name;
  bool all = false, dry_run = false, yes = false, positional_only = false;
  std::optional<std::uint64_t> older_than_days;
  for (int i = 3; i < argc; ++i) {
    const std::string arg = argv[i];
    if (!positional_only && arg == "--") positional_only = true;
    else if (positional_only) {
      if (entry_name.has_value()) { std::cerr << "ckgit-admin: unexpected trash purge argument\n"; return kUsage; }
      entry_name = arg;
    } else if (arg == "--all") all = true;
    else if (arg == "--dry-run") dry_run = true;
    else if (arg == "--yes") yes = true;
    else if ((arg == "--config" || arg == "--repo-root" || arg == "--older-than-days") && i + 1 < argc) {
      const std::string val = argv[++i];
      if (arg == "--config") config = val;
      else if (arg == "--repo-root") repo_root = val;
      else {
        std::uint64_t days = 0;
        const auto [end, ec] = std::from_chars(val.data(), val.data() + val.size(), days);
        if (val.empty() || ec != std::errc{} || end != val.data() + val.size()) {
          std::cerr << "ckgit-admin: --older-than-days must be a non-negative integer\n";
          return kUsage;
        }
        older_than_days = days;
      }
    } else if (!arg.empty() && arg.front() != '-' && !entry_name.has_value()) {
      entry_name = arg;
    } else {
      std::cerr << "ckgit-admin: invalid trash purge option: " << arg << "\n";
      return kUsage;
    }
  }
  if (all == entry_name.has_value()) {
    std::cerr << "ckgit-admin: trash purge requires either ENTRY or --all\n";
    return kUsage;
  }
  if (config.has_value() && !repo_root.empty()) {
    std::cerr << "ckgit-admin: --config cannot be combined with --repo-root\n";
    return kUsage;
  }
  if (config.has_value()) repo_root = ckgit::loadServerConfig(*config).repo_root;
  if (repo_root.empty()) {
    std::cerr << "ckgit-admin: trash purge requires --config or --repo-root\n";
    return kUsage;
  }
  const auto validated_root = ckgit::validatedRepositoryRoot(repo_root);
  const auto trash_dir = validated_root / ".trash";
  std::error_code ec;
  if (!std::filesystem::exists(trash_dir, ec)) {
    std::cout << "No retained repository trash to purge.\n";
    return 0;
  }
  if (std::filesystem::is_symlink(trash_dir, ec) || !std::filesystem::is_directory(trash_dir, ec)) {
    throw std::runtime_error("trash root is not a real directory");
  }
  const std::uint64_t now = static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
  const std::uint64_t cutoff =
      (older_than_days.has_value() && *older_than_days > 0 && *older_than_days < now / 86400ULL)
          ? (now - (*older_than_days) * 86400ULL)
          : 0ULL;
  std::vector<std::filesystem::path> targets;
  if (entry_name.has_value()) {
    if (entry_name->empty() || *entry_name == "." || *entry_name == ".." ||
        entry_name->find('/') != std::string::npos || entry_name->find('\\') != std::string::npos) {
      throw std::invalid_argument("invalid trash entry name");
    }
    const auto candidate = trash_dir / *entry_name;
    const auto st = std::filesystem::symlink_status(candidate, ec);
    if (ec || !std::filesystem::is_directory(st) || std::filesystem::is_symlink(st)) {
      throw std::runtime_error("trash entry not found: " + *entry_name);
    }
    targets.push_back(candidate);
  } else {
    for (const auto& item : std::filesystem::directory_iterator(trash_dir, ec)) {
      const auto st = item.symlink_status(ec);
      if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_directory(st)) continue;
      if (older_than_days.has_value() && *older_than_days > 0) {
        struct stat pst {};
        if (::lstat(item.path().c_str(), &pst) == 0 && pst.st_mtime > 0 &&
            static_cast<std::uint64_t>(pst.st_mtime) >= cutoff) {
          continue;
        }
      }
      targets.push_back(item.path());
    }
    std::sort(targets.begin(), targets.end());
  }
  if (targets.empty()) {
    std::cout << "No matching trash entries to purge.\n";
    return 0;
  }
  std::cout << (dry_run ? "Would permanently purge " : "Permanently purge ") << targets.size()
            << " trash entr" << (targets.size() == 1 ? "y" : "ies") << ":\n";
  for (const auto& t : targets) std::cout << "  " << t.filename().string() << "\n";
  if (dry_run) return 0;
  if (!yes) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
      std::cout << "Preview only; use --yes to execute this purge.\n";
      return 0;
    }
    std::cout << "Execute this purge? Type yes: " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    if (answer != "yes") { std::cout << "Cancelled; nothing changed.\n"; return 0; }
  }
  for (const auto& t : targets) {
    std::filesystem::remove_all(t, ec);
    if (ec) throw std::runtime_error("could not remove trash entry " + t.filename().string() + ": " + ec.message());
  }
  std::cout << "Purged " << targets.size() << " trash entr" << (targets.size() == 1 ? "y" : "ies") << ".\n";
  return 0;
}

int doctorCommand(int argc, char* argv[]) {
  ckgit::ServerDoctorOptions opts;
  bool json = false;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--json") json = true;
    else if ((arg == "--config" || arg == "--repo-root" || arg == "--state-root" ||
              arg == "--pages-root" || arg == "--hook-directory") && i + 1 < argc) {
      const std::string val = argv[++i];
      if (arg == "--config") opts.config_path = val;
      else if (arg == "--repo-root") opts.repo_root = val;
      else if (arg == "--state-root") opts.state_root = val;
      else if (arg == "--pages-root") opts.pages_root = val;
      else opts.hook_directory = val;
    } else {
      std::cerr << "ckgit-admin: invalid doctor option: " << arg << "\n";
      return kUsage;
    }
  }
  if (!opts.config_path.has_value() && (opts.repo_root.empty() || opts.state_root.empty())) {
    std::cerr << "ckgit-admin: doctor requires --config FILE or both --repo-root and --state-root\n";
    return kUsage;
  }
  if (opts.config_path.has_value() && (!opts.repo_root.empty() || !opts.state_root.empty())) {
    std::cerr << "ckgit-admin: --config cannot be combined with --repo-root or --state-root\n";
    return kUsage;
  }
  const auto report = ckgit::runServerDoctor(opts);
  std::cout << (json ? ckgit::renderServerDoctorJson(report) : ckgit::renderServerDoctorText(report));
  // 2 is a usage error in this program, so monitoring can tell all four apart.
  return report.hasErrors() ? 3 : report.hasWarnings() ? 1 : 0;
}

int keysCommand(int argc, char* argv[]) {
  if (argc < 3) {
    std::cerr << "ckgit-admin: usage: ckgit-admin keys (list|audit) --authorized-keys FILE [--config FILE] [--json]\n";
    return kUsage;
  }
  const std::string action = argv[2];
  if (action != "list" && action != "audit") {
    std::cerr << "ckgit-admin: keys action must be list or audit\n";
    return kUsage;
  }
  std::optional<std::filesystem::path> auth_keys;
  std::optional<std::filesystem::path> config;
  bool json = false;
  for (int i = 3; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--json") json = true;
    else if ((arg == "--authorized-keys" || arg == "--config") && i + 1 < argc) {
      if (arg == "--authorized-keys") auth_keys = argv[++i];
      else config = argv[++i];
    } else {
      std::cerr << "ckgit-admin: invalid keys option: " << arg << "\n";
      return kUsage;
    }
  }
  if (!auth_keys.has_value()) {
    std::cerr << "ckgit-admin: keys " << action << " requires --authorized-keys FILE\n";
    return kUsage;
  }
  std::optional<std::filesystem::path> exp_repo, exp_state, exp_sock;
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    exp_repo = server.repo_root;
    exp_state = server.state_root;
    if (!server.control_socket.empty()) exp_sock = server.control_socket;
  }
  const bool audit = (action == "audit");
  const auto entries = ckgit::inspectAuthorizedKeysFile(*auth_keys, exp_repo, exp_state, exp_sock);
  std::cout << (json ? ckgit::renderAuthorizedKeysJson(entries, audit)
                     : ckgit::renderAuthorizedKeysText(entries, audit));
  if (audit) {
    for (const auto& e : entries) {
      if (!e.warnings.empty()) return 1;
    }
  }
  return 0;
}

int ciPruneCommand(int argc, char* argv[]) {
  std::optional<std::filesystem::path> config;
  std::filesystem::path state_root;
  std::optional<std::string> project;
  bool all = false, dry_run = false, yes = false, artifacts_only = false, positional_only = false;
  std::optional<std::size_t> keep_runs;
  std::optional<std::uint64_t> keep_days;
  for (int i = 3; i < argc; ++i) {
    const std::string arg = argv[i];
    if (!positional_only && arg == "--") positional_only = true;
    else if (positional_only) {
      if (project.has_value()) { std::cerr << "ckgit-admin: unexpected ci prune argument\n"; return kUsage; }
      project = arg;
    } else if (arg == "--all") all = true;
    else if (arg == "--dry-run") dry_run = true;
    else if (arg == "--yes") yes = true;
    else if (arg == "--artifacts-only") artifacts_only = true;
    else if ((arg == "--config" || arg == "--state-root" || arg == "--keep-runs" || arg == "--keep-days") &&
             i + 1 < argc) {
      const std::string val = argv[++i];
      if (arg == "--config") config = val;
      else if (arg == "--state-root") state_root = val;
      else if (arg == "--keep-runs") {
        std::size_t n = 0;
        const auto [end, ec] = std::from_chars(val.data(), val.data() + val.size(), n);
        if (val.empty() || ec != std::errc{} || end != val.data() + val.size()) {
          std::cerr << "ckgit-admin: --keep-runs must be a non-negative integer\n";
          return kUsage;
        }
        keep_runs = n;
      } else {
        std::uint64_t d = 0;
        const auto [end, ec] = std::from_chars(val.data(), val.data() + val.size(), d);
        if (val.empty() || ec != std::errc{} || end != val.data() + val.size()) {
          std::cerr << "ckgit-admin: --keep-days must be a non-negative integer\n";
          return kUsage;
        }
        keep_days = d;
      }
    } else if (!arg.empty() && arg.front() != '-' && !project.has_value()) {
      project = arg;
    } else {
      std::cerr << "ckgit-admin: invalid ci prune option: " << arg << "\n";
      return kUsage;
    }
  }
  if (all == project.has_value()) {
    std::cerr << "ckgit-admin: ci prune requires either PROJECT or --all\n";
    return kUsage;
  }
  if (config.has_value() && !state_root.empty()) {
    std::cerr << "ckgit-admin: --config cannot be combined with --state-root\n";
    return kUsage;
  }
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    state_root = server.state_root.value_or(std::filesystem::path{});
  }
  if (state_root.empty()) {
    std::cerr << "ckgit-admin: ci prune requires --config with state_root or --state-root\n";
    return kUsage;
  }
  ckgit::CiPruneOptions opts;
  opts.keep_runs = keep_runs.has_value() ? keep_runs : (keep_days.has_value() ? std::nullopt : std::optional<std::size_t>(50));
  opts.keep_days = keep_days;
  opts.artifacts_only = artifacts_only;
  opts.dry_run = true;
  const std::optional<std::string_view> target = project ? std::optional<std::string_view>(*project) : std::nullopt;
  const auto preview = ckgit::pruneCiRuns(state_root, target, opts);
  if (dry_run || (preview.runs_removed == 0 && preview.artifacts_removed == 0)) {
    std::cout << (dry_run ? "Dry run: would remove " : "Nothing to prune: ")
              << preview.runs_removed << " run(s), " << preview.artifacts_removed << " artifact(s), reclaiming "
              << ckgit::formatBytes(preview.bytes_reclaimed)
              << " (preserved: " << preview.preserved_active << " active, " << preview.preserved_release
              << " release-backed).\n";
    return 0;
  }
  std::cout << "Will remove " << preview.runs_removed << " run(s), " << preview.artifacts_removed
            << " artifact(s), reclaiming " << ckgit::formatBytes(preview.bytes_reclaimed)
            << " (preserving " << preview.preserved_active << " active and " << preview.preserved_release
            << " release-backed).\n";
  if (!yes) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
      std::cout << "Preview only; use --yes to execute this prune.\n";
      return 0;
    }
    std::cout << "Execute this prune? Type yes: " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    if (answer != "yes") { std::cout << "Cancelled; nothing changed.\n"; return 0; }
  }
  opts.dry_run = false;
  const auto done = ckgit::pruneCiRuns(state_root, target, opts);
  std::cout << "Pruned " << done.runs_removed << " run(s), " << done.artifacts_removed
            << " artifact(s), reclaimed " << ckgit::formatBytes(done.bytes_reclaimed) << ".\n";
  return 0;
}

int recoveryCommand(int argc, char* argv[]) {
  const std::string verb = argv[1];
  if (verb == "verify-backup") {
    bool allow_legacy_fsck = false;
    std::optional<std::string> target;
    bool positional_only = false;
    for (int index = 2; index < argc; ++index) {
      const std::string argument = argv[index];
      if (!positional_only && argument == "--") positional_only = true;
      else if (!positional_only && argument == "--allow-legacy-fsck") allow_legacy_fsck = true;
      else if (!positional_only && !argument.empty() && argument.front() == '-') {
        std::cerr << "ckgit-admin: unknown verify-backup option: " << argument << "\n";
        return kUsage;
      } else if (!target.has_value()) {
        target = argument;
      } else {
        std::cerr << "ckgit-admin: verify-backup requires one backup directory\n";
        return kUsage;
      }
    }
    if (!target.has_value()) { std::cerr << "ckgit-admin: verify-backup requires one backup directory\n"; return kUsage; }
    if (allow_legacy_fsck) {
      std::cerr << "ckgit-admin: warning: --allow-legacy-fsck enabled; legacy git fsck quirks are downgraded to warnings\n";
    }
    const auto summary = ckgit::verifyBackup(*target, allow_legacy_fsck);
    std::cout << "Verified " << *target << ": " << summary.projects.size() << " project(s), "
              << summary.files << " files, " << summary.bytes << " bytes.\n";
    return 0;
  }
  std::optional<std::filesystem::path> config;
  std::optional<std::filesystem::path> hooks;
  std::optional<std::filesystem::path> output;
  std::optional<std::string> name;
  std::optional<std::filesystem::path> from;
  std::vector<std::string> positional;
  ckgit::RecoveryPaths paths;
  bool dry_run = false, yes = false, allow_legacy_fsck = false, json = false, positional_only = false;
  bool server_config = true;
  int start = 2;
  if (verb == "trash") {
    if (argc >= 3 && std::string(argv[2]) == "purge") return trashPurgeCommand(argc, argv);
    if (argc < 3 || std::string(argv[2]) != "list") { std::cerr << "ckgit-admin: usage: ckgit-admin trash (list|purge) [OPTIONS]\n"; return kUsage; }
    start = 3;
  }
  for (int index = start; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!positional_only && argument == "--") positional_only = true;
    else if (positional_only) positional.push_back(argument);
    else if (argument == "--dry-run") dry_run = true;
    else if (argument == "--yes") yes = true;
    else if (verb == "backup" && argument == "--no-server-config") server_config = false;
    else if (verb == "trash" && argument == "--json") json = true;
    else if (verb != "trash" && argument == "--allow-legacy-fsck") allow_legacy_fsck = true;
    else if (argument == "--config" || argument == "--repo-root" || argument == "--state-root" ||
             argument == "--hook-directory" || (verb == "backup" && argument == "--output") ||
             (verb == "restore-project" && (argument == "--name" || argument == "--from"))) {
      if (index + 1 == argc) { std::cerr << "ckgit-admin: " << argument << " requires a value\n"; return kUsage; }
      const std::string value = argv[++index];
      if (argument == "--config") config = value;
      else if (argument == "--repo-root") paths.repo_root = value;
      else if (argument == "--state-root") paths.state_root = value;
      else if (argument == "--hook-directory") hooks = value;
      else if (argument == "--output") output = value;
      else if (argument == "--from") from = value;
      else name = value;
    } else if (!argument.empty() && argument.front() != '-') positional.push_back(argument);
    else { std::cerr << "ckgit-admin: unknown " << verb << " option: " << argument << "\n"; return kUsage; }
  }
  if (config.has_value() && (!paths.repo_root.empty() || !paths.state_root.empty())) {
    std::cerr << "ckgit-admin: --config cannot be combined with --repo-root or --state-root\n";
    return kUsage;
  }
  std::optional<std::filesystem::path> control_socket;
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    paths.repo_root = server.repo_root;
    paths.state_root = server.state_root.value_or(std::filesystem::path{});
    paths.hook_directory = server.hook_directory;
    control_socket = server.control_socket;
  }
  if (hooks.has_value()) paths.hook_directory = hooks;
  if (paths.repo_root.empty() || paths.state_root.empty()) {
    std::cerr << "ckgit-admin: recovery requires --config with state_root, or both --repo-root and --state-root\n";
    return kUsage;
  }
  if ((verb == "backup" && (!output.has_value() || !positional.empty())) ||
      ((verb == "restore-backup" || verb == "restore-project") && positional.size() != 1) ||
      (from.has_value() && name.has_value()) || (verb == "trash" && (!positional.empty() || dry_run || yes))) {
    std::cerr << "ckgit-admin: invalid " << verb << " arguments; use ckgit-admin --help\n";
    return kUsage;
  }
  if (verb == "trash") {
    const auto entries = ckgit::listTrashedRepositories(paths);
    if (json) {
      std::cout << "{\"schema_version\":1,\"entries\":[";
      for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i) std::cout << ",";
        std::cout << "{\"entry\":\"" << adminJsonEscape(entries[i].entry)
                  << "\",\"project\":\"" << adminJsonEscape(entries[i].project) << "\"}";
      }
      std::cout << "]}\n";
    } else if (entries.empty()) {
      std::cout << "No retained repository trash.\n";
    } else {
      std::cout << "Entry\tProject\n";
      for (const auto& entry : entries) std::cout << entry.entry << "\t" << entry.project << "\n";
    }
    return 0;
  }
  if (allow_legacy_fsck) {
    std::cerr << "ckgit-admin: warning: --allow-legacy-fsck enabled; legacy git fsck quirks are downgraded to warnings\n";
  }
  std::vector<std::string> affected;
  if (verb == "backup") {
    // The backup itself checks what it copies; only a preview that is asked
    // for reads every repository twice.
    ckgit::BackupOptions preview;
    preview.dry_run = true;
    preview.allow_legacy_fsck = allow_legacy_fsck;
    preview.check = dry_run ? ckgit::BackupCheck::kFull : ckgit::BackupCheck::kInventory;
    const auto summary = ckgit::backupHostedRepositories(paths, *output, preview);
    affected = summary.projects;
    std::cout << "Would back up " << affected.size() << " project(s) from " << paths.repo_root.string()
              << " and private metadata from " << paths.state_root.string() << " to " << output->string() << ".\n";
  } else if (verb == "restore-backup") {
    affected = ckgit::restoreBackup(paths, positional.front(), true, allow_legacy_fsck,
                                    dry_run ? ckgit::BackupCheck::kFull : ckgit::BackupCheck::kInventory);
    std::cout << "Would restore " << affected.size() << " project(s) to " << paths.repo_root.string()
              << " and metadata to " << paths.state_root.string() << ".\n";
  } else if (from.has_value()) {
    const auto destination = ckgit::restoreProjectFromBackup(paths, positional.front(), *from, true, allow_legacy_fsck);
    affected.push_back(positional.front());
    std::cout << "Would restore Git from " << from->string() << " to " << destination.string()
              << "; keep the backup and change no metadata.\n";
  } else {
    const auto destination = ckgit::restoreTrashedRepository(paths, positional.front(), name, true, allow_legacy_fsck);
    affected.push_back(destination.stem().string());
    std::cout << "Would restore Git to " << destination.string() << "; keep the trash copy and recreate no metadata.\n";
  }
  for (const auto& project : affected) std::cout << "  " << project << "\n";
  if (verb != "backup") {
    std::cout << "Fresh hosting safety settings will be installed. Original Git config stays in the "
              << (verb == "restore-project" && !from.has_value() ? "retained trash copy" : "backup") << " for review.\n"
              << "Destination hooks: " << (paths.hook_directory.has_value() ? paths.hook_directory->string() : "none configured") << "\n";
  }
  if (dry_run) { std::cout << "Preview only; nothing changed.\n"; return 0; }
  if (!yes) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
      std::cout << "Preview only; use --yes to execute this plan.\n";
      return 0;
    }
    std::cout << "Execute this plan? Type yes: " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    if (answer != "yes") { std::cout << "Cancelled; nothing changed.\n"; return 0; }
  }
  if (verb == "backup") {
    ckgit::BackupOptions options;
    options.allow_legacy_fsck = allow_legacy_fsck;
    if (config.has_value() && server_config) options.server_files = ckgit::serverConfigurationFiles(*config);
    const auto summary = ckgit::backupHostedRepositories(paths, *output, options);
    for (const auto& note : summary.notes) std::cout << "Note: " << note << "\n";
    std::cout << "Backup verified and saved to " << output->string() << " (" << summary.files << " files).\n";
  } else if (verb == "restore-backup") {
    affected = ckgit::restoreBackup(paths, positional.front(), false, allow_legacy_fsck);
    std::cout << "Restored " << affected.size() << " project(s) and their private metadata.\n";
    if (const auto saved = std::filesystem::path(positional.front()) / "server"; std::filesystem::is_directory(saved)) {
      std::cout << "The configuration files of the old server are in " << saved.string()
                << "; compare them with those of this one. Nothing outside the two roots was changed.\n";
    }
    std::string credentials;
    for (const auto& name : ckgit::credentialsMissingFromBackup(positional.front())) {
      if (!std::filesystem::exists(paths.state_root / "secrets" / name)) credentials += "  " + name + "\n";
    }
    if (!credentials.empty()) {
      std::cout << "Keys and tokens are never in a backup. The old server had these in its state/secrets, and what needs\n"
                << "them does not work before you set them up again:\n" << credentials;
    }
  } else if (from.has_value()) {
    const auto restored = ckgit::restoreProjectFromBackup(paths, positional.front(), *from, false, allow_legacy_fsck);
    std::cout << "Restored Git to " << restored.string() << "; the backup was kept, and no metadata was changed.\n";
  } else {
    const auto restored = ckgit::restoreTrashedRepository(paths, positional.front(), name, false, allow_legacy_fsck);
    std::cout << "Restored Git to " << restored.string() << "; retained trash copy, no metadata recreated.\n";
  }
  if (verb != "backup" && control_socket.has_value()) {
    for (const auto& project : affected) {
      try { ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {project}, nullptr, std::chrono::seconds(2)); }
      catch (const std::exception&) { /* The index sweep also discovers restored repositories. */ }
    }
  }
  return 0;
}

int create(int argc, char* argv[]) {
  if (argc < 3) {
    usage(std::cerr);
    return kUsage;
  }
  std::optional<std::string> name;
  std::optional<std::filesystem::path> config;
  std::filesystem::path root;
  std::optional<std::filesystem::path> hook_directory;
  std::string branch{"main"};
  bool dry_run = false;
  int start = 2;
  bool has_double_dash = false;
  for (int index = 2; index < argc; ++index) {
    if (std::string_view(argv[index]) == "--") {
      has_double_dash = true;
      break;
    }
  }
  if (!has_double_dash) {
    name = argv[2];
    start = 3;
  }
  bool positional_only = false;
  for (int index = start; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!positional_only && argument == "--") {
      positional_only = true;
      continue;
    }
    if (positional_only) {
      if (name.has_value()) {
        std::cerr << "ckgit-admin: unexpected create argument: " << argument << "\n";
        return kUsage;
      }
      name = argument;
      continue;
    }
    if (argument == "--repo-root" || argument == "--config" || argument == "--default-branch" ||
        argument == "--hook-directory") {
      if (index + 1 == argc) {
        std::cerr << "ckgit-admin: " << argument << " requires a value\n";
        return kUsage;
      }
      const std::string value = argv[++index];
      if (argument == "--repo-root") {
        root = value;
      } else if (argument == "--config") {
        config = value;
      } else if (argument == "--hook-directory") {
        hook_directory.emplace(value);
      } else {
        branch = value;
      }
    } else if (argument == "--dry-run") {
      dry_run = true;
    } else if (!argument.empty() && argument.front() != '-' && !name.has_value()) {
      name = argument;
    } else {
      std::cerr << "ckgit-admin: unknown option: " << argument << "\n";
      return kUsage;
    }
  }
  if (!name.has_value()) {
    usage(std::cerr);
    return kUsage;
  }
  if (config.has_value() && !root.empty()) {
    std::cerr << "ckgit-admin: --config cannot be combined with --repo-root\n";
    return kUsage;
  }
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    root = server.repo_root;
    if (!hook_directory.has_value()) hook_directory = server.hook_directory;
  }
  if (root.empty()) {
    std::cerr << "ckgit-admin: create requires --config or --repo-root\n";
    return kUsage;
  }
  const auto repository = ckgit::createBareRepository(root, *name, branch, dry_run, hook_directory);
  std::cout << (dry_run ? "Would create " : "Created ") << repository.string() << "\n";
  return 0;
}

// `ckgit-admin default-branch NAME [BRANCH]`: the server-side form of
// `ckgit default-branch`, sharing its core (setDefaultBranch). With a state
// root the change is recorded as an event; with a control socket the running
// daemon is asked to reindex the project at once instead of at its next sweep.
int defaultBranch(int argc, char* argv[]) {
  std::optional<std::filesystem::path> config;
  std::filesystem::path repo_root;
  std::optional<std::filesystem::path> state_root;
  std::optional<std::filesystem::path> control_socket;
  std::vector<std::string> positional;
  bool dry_run = false;
  bool positional_only = false;
  for (int index = 2; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!positional_only && argument == "--") {
      positional_only = true;
    } else if (positional_only) {
      positional.push_back(argument);
    } else if (argument == "--dry-run") {
      dry_run = true;
    } else if (argument == "--config" || argument == "--repo-root" || argument == "--state-root" ||
               argument == "--control-socket") {
      if (index + 1 == argc) {
        std::cerr << "ckgit-admin: " << argument << " requires a value\n";
        return kUsage;
      }
      const std::string value = argv[++index];
      if (argument == "--config") config = value;
      else if (argument == "--repo-root") repo_root = value;
      else if (argument == "--state-root") state_root = value;
      else control_socket = value;
    } else if (!argument.empty() && argument.front() != '-') {
      positional.push_back(argument);
    } else {
      std::cerr << "ckgit-admin: unknown default-branch option: " << argument << "\n";
      return kUsage;
    }
  }
  if (positional.empty() || positional.size() > 2) {
    std::cerr << "ckgit-admin: usage: ckgit-admin default-branch NAME [BRANCH] (--config FILE | --repo-root ROOT)\n";
    return kUsage;
  }
  if (config.has_value() && (!repo_root.empty() || state_root.has_value())) {
    std::cerr << "ckgit-admin: --config cannot be combined with --repo-root or --state-root\n";
    return kUsage;
  }
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    repo_root = server.repo_root;
    state_root = server.state_root;
    if (!control_socket.has_value() && !server.control_socket.empty()) control_socket = server.control_socket;
  }
  if (repo_root.empty()) {
    std::cerr << "ckgit-admin: default-branch requires --config or --repo-root\n";
    return kUsage;
  }
  const std::string& name = positional.front();
  try {
    if (positional.size() == 1) {
      if (dry_run) {
        std::cerr << "ckgit-admin: --dry-run needs BRANCH; without it default-branch only reads\n";
        return kUsage;
      }
      const auto status = ckgit::readDefaultBranch(repo_root, name);
      if (!status.branch.has_value()) {
        std::cout << name << ": HEAD does not name a branch\n";
        return 1;
      }
      std::cout << *status.branch << (status.exists ? "" : " (no commits yet)") << "\n";
      return 0;
    }
    const std::string& branch = positional[1];
    const auto change = ckgit::setDefaultBranch(repo_root, name, branch, dry_run);
    if (!change.changed) {
      std::cout << branch << " is already the default branch of " << name << "; nothing changed.\n";
      return 0;
    }
    const std::string previous = change.previous.value_or("(none)");
    if (dry_run) {
      std::cout << "Would change the default branch of " << name << " from " << previous << " to " << branch << "\n";
      return 0;
    }
    if (state_root.has_value()) {
      try {
        static_cast<void>(ckgit::appendHostedStateEvent(repo_root, *state_root, "default-branch-changed", name, "admin"));
      } catch (const std::exception&) {
        std::cerr << "ckgit-admin: warning: could not record the change in the event log\n";
      }
    }
    if (control_socket.has_value()) {
      try {
        ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {name}, nullptr, std::chrono::seconds(2));
      } catch (const std::exception&) {
        // The periodic index sweep also notices the changed HEAD.
      }
    }
    std::cout << "Changed the default branch of " << name << " from " << previous << " to " << branch << "\n";
    return 0;
  } catch (const ckgit::DefaultBranchError& error) {
    std::cerr << "ckgit-admin: " << error.what() << "\n";
    return 1;
  }
}

int removeProject(int argc, char* argv[]) {
  if (argc < 3) {
    usage(std::cerr);
    return kUsage;
  }
  std::optional<std::string> name;
  std::optional<std::filesystem::path> config;
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
  std::filesystem::path pages_root;
  std::optional<std::filesystem::path> control_socket;
  bool dry_run = false, yes = false;
  int start = 2;
  bool has_double_dash = false;
  for (int index = 2; index < argc; ++index) {
    if (std::string_view(argv[index]) == "--") {
      has_double_dash = true;
      break;
    }
  }
  if (!has_double_dash) {
    name = argv[2];
    start = 3;
  }
  bool positional_only = false;
  for (int index = start; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!positional_only && argument == "--") {
      positional_only = true;
    } else if (positional_only) {
      if (name.has_value()) {
        std::cerr << "ckgit-admin: unexpected remove-project argument: " << argument << "\n";
        return kUsage;
      }
      name = argument;
    } else if (argument == "--dry-run") {
      dry_run = true;
    } else if (argument == "--yes") {
      yes = true;
    } else if ((argument == "--config" || argument == "--repo-root" || argument == "--state-root" ||
                argument == "--pages-root" || argument == "--control-socket") &&
               index + 1 < argc) {
      const std::string value = argv[++index];
      if (argument == "--config") config = value;
      else if (argument == "--repo-root") repo_root = value;
      else if (argument == "--state-root") state_root = value;
      else if (argument == "--pages-root") pages_root = value;
      else control_socket = value;
    } else if (!argument.empty() && argument.front() != '-' && !name.has_value()) {
      name = argument;
    } else {
      std::cerr << "ckgit-admin: invalid remove-project option: " << argument << "\n";
      return kUsage;
    }
  }
  if (!name.has_value()) {
    usage(std::cerr);
    return kUsage;
  }
  if (config.has_value() && (!repo_root.empty() || !state_root.empty() || !pages_root.empty())) {
    std::cerr << "ckgit-admin: --config cannot be combined with --repo-root, --state-root, or --pages-root\n";
    return kUsage;
  }
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    repo_root = server.repo_root;
    state_root = server.state_root.value_or(std::filesystem::path{});
    if (!control_socket.has_value() && !server.control_socket.empty()) control_socket = server.control_socket;
    pages_root = server.pages_root.value_or(std::filesystem::path{});
  }
  if (repo_root.empty() || state_root.empty()) {
    std::cerr << "ckgit-admin: remove-project requires --config with state_root, or both --repo-root and --state-root\n";
    return kUsage;
  }
  // Validate project name and repository existence before printing a plan or
  // prompting for interactive confirmation.
  const auto preview_destination = ckgit::removeProject(repo_root, state_root, *name, true);
  const bool missing = preview_destination.empty();
  if (dry_run && missing) {
    std::cout << "The repository of " << *name << " is gone already. Would remove what the server still knows about the project\n";
    return 0;
  }
  if (dry_run) {
    std::cout << "Would move repository to " << preview_destination.string() << " and remove its metadata\n";
    return 0;
  }
  // The exact trash destination is computed at execution time (its suffix is
  // derived from that moment), so the plan describes the operation rather
  // than promising a path that an interactive confirmation delay could miss.
  if (missing) {
    std::cout << "Remove hosted project " << *name << ": its repository is gone already, so nothing can be moved into the trash.\n"
              << "Clears its checkout registrations, derived metadata, and event-archive entries. New backups no longer keep\n"
              << "its last copy; to bring the project back, use ckgit-admin restore-project PROJECT --from BACKUP instead.\n";
  } else std::cout << "Remove hosted project " << *name << ": moves its Git repository into "
            << (repo_root / ".trash").string()
            << " and clears its checkout registrations, derived metadata, and event-archive entries.\n"
               "The repository stays recoverable with ckgit-admin trash list / restore-project.\n";
  if (!yes) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
      std::cout << "Preview only; use --yes to execute this plan.\n";
      return 0;
    }
    std::cout << "Execute this plan? Type yes: " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    if (answer != "yes") { std::cout << "Cancelled; nothing changed.\n"; return 0; }
  }
  const auto destination = ckgit::removeProject(repo_root, state_root, *name, false);
  const std::string done = missing ? "metadata removed" : "repository moved to " + destination.string();
  bool cleanup_failed = false;
  try {
    ckgit::removeProjectCi(state_root, *name);
  } catch (const std::exception& error) {
    cleanup_failed = true;
    std::cerr << "ckgit-admin: warning: " << done
              << ", but CI cleanup failed: " << error.what() << "\n";
  }
  if (!pages_root.empty()) {
    try {
      ckgit::removeProjectPages(pages_root, *name);
    } catch (const std::exception& error) {
      cleanup_failed = true;
      std::cerr << "ckgit-admin: warning: " << done
                << ", but Pages cleanup failed: " << error.what() << "\n";
    }
  }
  if (control_socket.has_value()) {
    try {
      ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {*name}, nullptr,
                               std::chrono::seconds(2));
    } catch (const std::exception&) {
      // The periodic index sweep also discovers the removed repository.
    }
  }
  if (missing) std::cout << "Removed the metadata of " << *name << "\n";
  else std::cout << "Moved repository to " << destination.string() << " and removed its metadata\n";
  return cleanup_failed ? 1 : 0;
}

std::string readPublicKeyFile(const std::filesystem::path& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ELOOP) {
      throw std::runtime_error("public key must be a regular non-symlink file: " + path.string());
    }
    throw std::runtime_error("cannot open public key file: " + path.string() + ": " + std::strerror(errno));
  }
  struct CloseGuard {
    int fd;
    ~CloseGuard() {
      if (fd >= 0) ::close(fd);
    }
  } close_guard{fd};
  struct stat status {};
  if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
    throw std::runtime_error("public key must be a regular non-symlink file: " + path.string());
  }
  if (status.st_size < 0 || static_cast<std::uint64_t>(status.st_size) > kMaximumKeyFileBytes) {
    throw std::runtime_error("public key file is too large or unavailable: " + path.string());
  }
  std::string content;
  content.reserve(static_cast<std::size_t>(status.st_size));
  char buffer[4096];
  for (;;) {
    const ssize_t received = ::read(fd, buffer, sizeof(buffer));
    if (received < 0 && errno == EINTR) continue;
    if (received < 0) {
      throw std::runtime_error("cannot read public key file: " + path.string());
    }
    if (received == 0) break;
    if (content.size() + static_cast<std::size_t>(received) > kMaximumKeyFileBytes) {
      throw std::runtime_error("public key file is too large or unavailable: " + path.string());
    }
    content.append(buffer, static_cast<std::size_t>(received));
  }
  return content;
}

std::uint64_t ciNowEpoch() { return static_cast<std::uint64_t>(std::time(nullptr)); }

std::string ciRefLabel(const std::string& ref) {
  if (ref.rfind("refs/heads/", 0) == 0) return ref.substr(11);
  if (ref.rfind("refs/tags/", 0) == 0) return ref.substr(10);
  return ref;
}

// Elapsed time for a running run, total for a finished one, rendered as M:SS,
// without the time it waited.
std::string ciTiming(const ckgit::CiRunRecord& run) {
  if (run.status == ckgit::CiRunStatus::Pending) return "-";
  const std::uint64_t seconds = ckgit::ciRunDisplayAt(run, ciNowEpoch()).seconds;
  return seconds != 0 ? ckgit::formatDuration(seconds) : "-";
}

int ciRunsList(const std::filesystem::path& state_root, const std::string& name, bool json = false) {
  const auto runs = ckgit::loadCiRuns(state_root, name, 20);
  if (json) {
    std::cout << "{\"schema_version\":1,\"project\":\"" << adminJsonEscape(name) << "\",\"runs\":[";
    for (std::size_t i = 0; i < runs.size(); ++i) {
      if (i) std::cout << ",";
      const auto& r = runs[i];
      std::cout << "{\"run_id\":\"" << adminJsonEscape(r.run_id)
                << "\",\"status\":\"" << adminJsonEscape(ckgit::ciRunStatusName(r.status))
                << "\",\"ref\":\"" << adminJsonEscape(r.ref)
                << "\",\"commit\":\"" << adminJsonEscape(r.commit_id)
                << "\",\"started_epoch\":" << r.started_epoch_seconds
                << ",\"finished_epoch\":" << r.finished_epoch_seconds
                << ",\"attempt\":" << r.attempt
                << ",\"runner\":\"" << adminJsonEscape(r.runner)
                << "\",\"detail\":\"" << adminJsonEscape(r.detail) << "\"}";
    }
    std::cout << "]}\n";
    return 0;
  }
  if (runs.empty()) {
    std::cout << "No CI runs recorded for " << name << ".\n";
    return 0;
  }
  std::cout << std::left << std::setw(12) << "STATUS" << std::setw(10) << "TIME" << std::setw(18) << "REF"
            << std::setw(11) << "COMMIT" << "RUN\n";
  for (const auto& run : runs) {
    std::cout << std::string(ckgit::ciRunStatusIcon(run.status)) << " " << std::left << std::setw(10)
              << std::string(ckgit::ciRunStatusName(run.status)) << std::setw(10) << ciTiming(run)
              << std::setw(18) << ciRefLabel(run.ref) << std::setw(11) << run.commit_id.substr(0, 8) << run.run_id
              << "\n";
  }
  return 0;
}

int ciCancelRun(const std::filesystem::path& state_root, const std::string& name, const std::string& run,
                const std::optional<std::filesystem::path>& control_socket) {
  const auto before = ckgit::loadCiRun(state_root, name, run);
  if (!before.has_value()) {
    std::cerr << "ckgit-admin: no such CI run " << run << " for project " << name << "\n";
    return 1;
  }
  if (!ckgit::ciRunStatusIsActive(before->status) && !ckgit::isCiRunUnpublished(state_root, run)) {
    std::cout << "Run " << run << " of project " << name << " is already over ("
              << ckgit::ciRunStatusName(before->status) << "); nothing to cancel.\n";
    return 0;
  }
  ckgit::cancelCiRun(state_root, name, run);
  if (control_socket.has_value()) {
    try {
      ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {name}, nullptr, std::chrono::seconds(2));
    } catch (const std::exception&) {
      // The runner acts on the marker regardless; the nudge only speeds the dashboard.
    }
  }
  // Whatever no runner held is over already; the rest ends with its runner.
  const auto after = ckgit::loadCiRun(state_root, name, run);
  if (after.has_value() && !ckgit::ciRunStatusIsActive(after->status)) {
    std::cout << "Cancelled run " << run << " for project " << name << ".\n";
  } else {
    std::cout << "Requested cancellation of run " << run << " for project " << name
              << ". The runner stops it at its next check.\n";
  }
  return 0;
}

int ciLog(const std::filesystem::path& state_root, const std::string& name, const std::string& run,
          std::optional<std::size_t> step, bool follow) {
  constexpr std::size_t kCap = 1u << 20;
  if (!follow) {
    auto record = ckgit::loadCiRun(state_root, name, run);
    if (!record.has_value()) { std::cerr << "ckgit-admin: no such CI run " << run << "\n"; return 1; }
    std::size_t which = 0;
    std::optional<std::string> log;
    if (step.has_value()) {
      which = *step;
      log = ckgit::readCiRunLog(state_root, name, run, which, kCap);
    } else if (ckgit::ciRunStatusIsActive(record->status)) {
      which = record->steps.size();
      log = ckgit::readCiRunLog(state_root, name, run, which, kCap);
      if (!log.has_value() && !record->steps.empty()) {
        which = record->steps.size() - 1;
        log = ckgit::readCiRunLog(state_root, name, run, which, kCap);
      }
    } else {
      // The step that failed, which steps for cleaning up may follow; without
      // one the last.
      which = record->steps.empty() ? 0 : record->steps.size() - 1;
      for (std::size_t index = record->steps.size(); index-- > 0;) {
        if (record->steps[index].exit_code == 0 && !record->steps[index].timed_out) continue;
        which = index;
        break;
      }
      log = ckgit::readCiRunLog(state_root, name, run, which, kCap);
    }
    if (!log.has_value()) { std::cerr << "ckgit-admin: no log for step " << which << " of run " << run << "\n"; return 1; }
    std::cout << *log;
    if (!log->empty() && log->back() != '\n') std::cout << "\n";
    return 0;
  }
  // Follow: drain each step to EOF before advancing to the next step that has
  // started, and never rewind/reprint when the run transitions to terminal.
  std::size_t current = step.value_or(0);
  std::size_t shown = 0;
  const auto drain_current = [&]() {
    const auto log = ckgit::readCiRunLog(state_root, name, run, current, kCap);
    if (log.has_value() && log->size() > shown) {
      std::cout << log->substr(shown) << std::flush;
      shown = log->size();
    }
  };
  for (;;) {
    const auto record = ckgit::loadCiRun(state_root, name, run);
    if (!record.has_value()) { std::cerr << "ckgit-admin: no such CI run " << run << "\n"; return 1; }
    const bool active = ckgit::ciRunStatusIsActive(record->status);
    drain_current();
    if (!step.has_value()) {
      const std::size_t max_target =
          active ? record->steps.size() : (record->steps.empty() ? 0 : record->steps.size() - 1);
      while (current < max_target) {
        const std::size_t next = current + 1;
        const bool next_ready =
            next < record->steps.size() || ckgit::readCiRunLog(state_root, name, run, next, kCap).has_value();
        if (!next_ready) break;
        // Drain one final time before switching away from the completed step.
        drain_current();
        current = next;
        shown = 0;
        std::cout << "\n--- step " << current << " ---\n" << std::flush;
        drain_current();
      }
    }
    if (!active) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  std::cout << "\n";
  return 0;
}

// A workflow has no steps of its own: the log shown is that of the named job,
// of the only one that is running, or of the only one that failed.
int ciLogOfRun(const std::filesystem::path& state_root, const std::string& name, const std::string& run,
               const std::optional<std::string>& wanted, std::optional<std::size_t> step, bool follow) {
  const auto jobs = ckgit::loadCiJobsReport(state_root, name, run).jobs;
  if (jobs.empty()) {
    if (wanted.has_value()) {
      std::cerr << "ckgit-admin: run " << run << " has no separate jobs\n";
      return 1;
    }
    return ciLog(state_root, name, run, step, follow);
  }
  std::vector<ckgit::CiWorkflowJobSummary> relevant;
  const auto select = [&](auto matches) {
    if (relevant.empty()) std::copy_if(jobs.begin(), jobs.end(), std::back_inserter(relevant), matches);
  };
  if (wanted.has_value()) {
    select([&](const auto& job) { return job.name == *wanted; });
    if (relevant.empty()) {
      std::cerr << "ckgit-admin: run " << run << " has no job named " << *wanted << "\n";
      return 1;
    }
  }
  if (jobs.size() == 1) relevant = jobs;
  select([](const auto& job) { return job.status == ckgit::CiRunStatus::Running; });
  select([](const auto& job) {
    return job.status == ckgit::CiRunStatus::Failure || job.status == ckgit::CiRunStatus::Timeout ||
           job.status == ckgit::CiRunStatus::Error;
  });
  if (relevant.size() == 1) {
    std::cerr << "--- job " << relevant.front().name << " ---\n";
    return ciLog(state_root, name, relevant.front().run_id, step, follow);
  }
  std::cerr << "ckgit-admin: run " << run << " has several jobs; choose one with --job NAME:\n";
  for (const auto& job : relevant.empty() ? jobs : relevant)
    std::cerr << "  " << job.name << "  " << ckgit::ciRunStatusName(job.status) << "\n";
  return 1;
}

// Formats an age like "42s ago" / "7m ago" / "3h ago" / "2d ago".
std::string ageText(std::uint64_t then) {
  if (then == 0) return "never";
  const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  const std::uint64_t age = now > then ? now - then : 0;
  if (age < 120) return std::to_string(age) + "s ago";
  if (age < 7200) return std::to_string(age / 60) + "m ago";
  if (age < 172800) return std::to_string(age / 3600) + "h ago";
  return std::to_string(age / 86400) + "d ago";
}

// ckgit-admin runner ...: the main host's registry of remote CI runners.
#if defined(__APPLE__) && defined(CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM)
void prepareMacosVmShare(const std::filesystem::path& bin, const std::filesystem::path& destination) {
  namespace fs = std::filesystem;
  if (!destination.is_absolute() || destination != destination.lexically_normal() || destination == destination.root_path())
    throw std::runtime_error("setup share must be a new absolute directory without relative components");
  const auto parent = destination.parent_path();
  if (fs::canonical(parent) != parent) throw std::runtime_error("setup share parent may not contain symlinks");
  auto it = parent.begin();
  if (it != parent.end() && *it == "/" && ++it != parent.end() && *it == "Volumes" && ++it != parent.end()) {
    const auto expected = fs::path("/Volumes") / *it;
    struct statfs mount {};
    if (::statfs(parent.c_str(), &mount) != 0 || fs::path(mount.f_mntonname) != expected)
      throw std::runtime_error("the selected setup-share volume is not mounted at its expected path");
  }
  const fs::path sources[] = {bin / "ckgit-macos-vm-guest",
                              bin.parent_path() / "share/ck-git-hosting/macos/install-vm-guest.sh"};
  const char* names[] = {"ckgit-macos-vm-guest", "install-vm-guest.sh"};
  int inputs[] = {-1, -1};
  int dir = -1;
  bool created = false;
  try {
    for (int i = 0; i < 2; ++i) {
      inputs[i] = ::open(sources[i].c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
      struct stat st {};
      if (inputs[i] < 0 || ::fstat(inputs[i], &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
          (st.st_uid != 0 && st.st_uid != ::geteuid()) || (st.st_mode & 0022) || st.st_size <= 0 ||
          st.st_size > 128 * 1024 * 1024)
        throw std::runtime_error("installed guest and setup script must be protected regular files; install the macos-vm-runner component first");
    }
    if (::mkdir(destination.c_str(), 0700) != 0) throw std::runtime_error("cannot create new setup-share directory");
    created = true;
    dir = ::open(destination.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) throw std::runtime_error("cannot open new setup-share directory");
    for (int i = 0; i < 2; ++i) {
      int out = ::openat(dir, names[i], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0700);
      if (out < 0) throw std::runtime_error("cannot create setup-share file");
      try {
        char buffer[65536];
        for (;;) {
          const auto n = ::read(inputs[i], buffer, sizeof(buffer));
          if (n < 0 && errno == EINTR) continue;
          if (n < 0) throw std::runtime_error("cannot read installed guest file");
          if (n == 0) break;
          for (ssize_t offset = 0; offset < n;) {
            const auto written = ::write(out, buffer + offset, static_cast<std::size_t>(n - offset));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::runtime_error("cannot write setup-share file");
            offset += written;
          }
        }
        if (::fsync(out) != 0) throw std::runtime_error("cannot sync setup-share file");
        ::close(out); out = -1;
      } catch (...) { if (out >= 0) ::close(out); throw; }
    }
    if (::fsync(dir) != 0) throw std::runtime_error("cannot sync setup-share directory");
    ::close(dir); dir = -1;
    for (int& fd : inputs) { ::close(fd); fd = -1; }
  } catch (...) {
    for (int fd : inputs) if (fd >= 0) ::close(fd);
    if (dir >= 0) { for (const char* name : names) ::unlinkat(dir, name, 0); ::close(dir); }
    if (created) ::rmdir(destination.c_str());
    throw;
  }
  std::cout << "Prepared setup-share contents in " << destination << "; the VM mounts the share read-only.\n";
}
#endif
int runnerCommand(int argc, char* argv[]) {
  if (argc < 3) { usage(std::cerr); return kUsage; }
  const std::string action = argv[2];
#ifdef __APPLE__
  if (action == "macos-native") {
    char self[4096]; uint32_t size = sizeof(self);
    if (_NSGetExecutablePath(self, &size) != 0) throw std::runtime_error("cannot locate admin executable");
    std::vector<std::string> command{(std::filesystem::canonical(self).parent_path() / "ckgit-macos-native").string()};
    for (int i=3; i<argc; ++i) command.emplace_back(argv[i]);
    return ckgit::execProcess(command);
  }
  if (action == "macos-vm") {
#ifndef CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM
    std::cerr << "ckgit-admin: experimental macos-vm runner is disabled in default builds; "
                 "use 'runner macos-native' or rebuild with -DCKGIT_ENABLE_EXPERIMENTAL_MACOS_VM=ON\n";
    return 1;
#else
    if (argc < 4) { usage(std::cerr); return kUsage; }
    const std::string subcommand = argv[3];
    if (subcommand != "restore-info" && subcommand != "install" && subcommand != "prepare-share" && subcommand != "setup" && subcommand != "configure" && subcommand != "validate" && subcommand != "status") {
      std::cerr << "ckgit-admin: macos-vm action must be restore-info, install, prepare-share, setup, configure, validate, or status\n";
      return kUsage;
    }
    char self[4096];
    uint32_t size = sizeof(self);
    if (_NSGetExecutablePath(self, &size) != 0) throw std::runtime_error("cannot locate ckgit-admin executable");
    const auto directory = std::filesystem::canonical(self).parent_path();
    if (subcommand == "prepare-share") {
      if (argc != 5) throw std::runtime_error("prepare-share requires one new absolute directory");
      prepareMacosVmShare(directory, argv[4]);
      return 0;
    }
    const bool runner_action = subcommand == "configure" || subcommand == "status";
    std::vector<std::string> command{(directory / (runner_action ? "ck-ci-runnerd" : "ckgit-macos-vm")).string(),
                                     subcommand == "configure" ? "configure-macos-vm" :
                                     subcommand == "status" ? "status-macos-vm" : subcommand};
    for (int i = 4; i < argc; ++i) command.emplace_back(argv[i]);
    return ckgit::execProcess(command);
#endif
  }
#endif
  if (action != "add" && action != "list" && action != "enable" && action != "disable" && action != "remove" &&
      action != "labels") {
    std::cerr << "ckgit-admin: runner action must be add, list, labels, enable, disable, or remove\n";
    return kUsage;
  }
  std::optional<std::filesystem::path> config;
  std::filesystem::path state_root;
  std::optional<std::filesystem::path> public_key;
  std::filesystem::path shell(ckgit::kInstalledShellPath);
  bool shell_set = false;
  bool json = false;
  std::optional<std::string> labels_text;
  std::vector<std::string> positional;
  bool positional_only = false;
  for (int index = 3; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!positional_only && argument == "--") {
      positional_only = true;
    } else if (positional_only) {
      positional.push_back(argument);
    } else if ((argument == "--config" || argument == "--state-root" || argument == "--public-key" ||
                argument == "--shell" || argument == "--labels") &&
               index + 1 < argc) {
      const std::string value = argv[++index];
      if (argument == "--config") config = value;
      else if (argument == "--state-root") state_root = value;
      else if (argument == "--public-key") public_key = value;
      else if (argument == "--labels") labels_text = value;
      else { shell = value; shell_set = true; }
    } else if (argument == "--json" && action == "list") {
      json = true;
    } else if (argument == "-" && action == "labels") {
      positional.push_back(argument);
    } else if (!argument.empty() && argument.front() != '-') {
      positional.push_back(argument);
    } else {
      std::cerr << "ckgit-admin: invalid runner option: " << argument << "\n";
      return kUsage;
    }
  }
  if (action != "add" && (public_key.has_value() || shell_set || labels_text.has_value())) {
    if (labels_text.has_value()) {
      std::cerr << "ckgit-admin: --labels belongs to runner add; use runner labels NAME LABELS to change them\n";
    } else {
      std::cerr << "ckgit-admin: --public-key and --shell belong only to runner add\n";
    }
    return kUsage;
  }
  std::optional<ckgit::ServerConfig> server;
  if (config.has_value()) {
    if (!state_root.empty()) {
      std::cerr << "ckgit-admin: --config cannot be combined with --state-root\n";
      return kUsage;
    }
    server = ckgit::loadServerConfig(*config);
    state_root = server->state_root.value_or(std::filesystem::path{});
  }
  if (state_root.empty()) {
    std::cerr << "ckgit-admin: runner requires --config with state_root, or --state-root\n";
    return kUsage;
  }
  if (action == "list") {
    if (!positional.empty()) {
      std::cerr << "ckgit-admin: runner list takes no positional arguments\n";
      return kUsage;
    }
    const auto records = ckgit::loadCiRunnerRecords(state_root);
    const auto claims = ckgit::listCiClaims(state_root);
    std::vector<std::string> names;
    for (const auto& record : records) names.push_back(record.name);
    for (const auto& claim : claims) {
      if (std::find(names.begin(), names.end(), claim.lease.runner) == names.end()) names.push_back(claim.lease.runner);
    }
    std::sort(names.begin(), names.end());
    if (json) {
      std::cout << "{\"schema_version\":1,\"runners\":[";
      for (std::size_t i = 0; i < names.size(); ++i) {
        if (i) std::cout << ",";
        const std::string& name = names[i];
        const auto record = std::find_if(records.begin(), records.end(),
                                         [&](const ckgit::CiRunnerRecord& r) { return r.name == name; });
        const bool is_primary = (name == ckgit::kCiPrimaryRunnerName);
        const bool registered = (record != records.end());
        const bool enabled = is_primary || (registered && record->enabled);
        const std::vector<std::string>& rlabels =
            (is_primary && server.has_value()) ? server->ci_runner_labels
            : (registered ? record->labels : std::vector<std::string>{});
        std::cout << "{\"name\":\"" << adminJsonEscape(name)
                  << "\",\"primary\":" << (is_primary ? "true" : "false")
                  << ",\"registered\":" << (registered ? "true" : "false")
                  << ",\"enabled\":" << (enabled ? "true" : "false")
                  << ",\"last_seen_epoch\":" << (registered ? record->last_seen_epoch_seconds : 0)
                  << ",\"version\":\"" << adminJsonEscape(registered ? record->version : std::string{})
                  << "\",\"labels\":[";
        for (std::size_t li = 0; li < rlabels.size(); ++li) {
          if (li) std::cout << ",";
          std::cout << "\"" << adminJsonEscape(rlabels[li]) << "\"";
        }
        std::cout << "],\"active_jobs\":[";
        bool first_job = true;
        for (const auto& claim : claims) {
          if (claim.lease.runner != name) continue;
          if (!first_job) std::cout << ",";
          first_job = false;
          std::cout << "{\"project\":\"" << adminJsonEscape(claim.job.project_name)
                    << "\",\"job_id\":\"" << adminJsonEscape(claim.job.job_id)
                    << "\",\"attempt\":" << claim.job.attempt << "}";
        }
        std::cout << "]}";
      }
      std::cout << "]}\n";
      return 0;
    }
    if (names.empty()) std::cout << "No CI runners registered; the primary runs every job.\n";
    for (const std::string& name : names) {
      const auto record = std::find_if(records.begin(), records.end(),
                                       [&](const ckgit::CiRunnerRecord& r) { return r.name == name; });
      std::cout << name;
      if (name == ckgit::kCiPrimaryRunnerName) {
        std::cout << "  (the server's own runner)";
        if (server.has_value() && !server->ci_runner_labels.empty()) {
          std::cout << ", labels " << ckgit::formatCiLabelList(server->ci_runner_labels);
        }
      } else if (record != records.end()) {
        std::cout << "  " << (record->enabled ? "enabled" : "disabled") << ", last seen "
                  << ageText(record->last_seen_epoch_seconds);
        if (!record->version.empty()) std::cout << ", " << record->version;
        if (!record->labels.empty()) std::cout << ", labels " << ckgit::formatCiLabelList(record->labels);
      } else {
        std::cout << "  (not registered)";
      }
      for (const auto& claim : claims) {
        if (claim.lease.runner == name) {
          std::cout << "\n    running " << claim.job.project_name << " " << claim.job.job_id << " (attempt "
                    << claim.job.attempt << ")";
        }
      }
      std::cout << "\n";
    }
    return 0;
  }
  if (labels_text.has_value() && action != "add") {
    std::cerr << "ckgit-admin: --labels belongs to runner add; use runner labels NAME LABELS to change them\n";
    return kUsage;
  }
  if (action == "labels") {
    if (positional.size() != 2) {
      std::cerr << "ckgit-admin: runner labels requires a runner name and LABEL[,LABEL...] or -\n";
      return kUsage;
    }
    labels_text = positional[1] == "-" ? std::string() : positional[1];
    positional.pop_back();
  }
  std::vector<std::string> labels;
  if (labels_text.has_value()) {
    const auto parsed = ckgit::parseCiLabelList(*labels_text);
    if (!parsed.has_value()) {
      std::cerr << "ckgit-admin: labels must be up to " << ckgit::kMaximumCiLabels
                << " comma-separated names of lowercase letters, digits, '.', '_', '-' (at most "
                << ckgit::kMaximumCiLabelBytes << " each)\n";
      return kUsage;
    }
    labels = *parsed;
  }
  if (positional.size() != 1) {
    std::cerr << "ckgit-admin: runner " << action << " requires one runner name\n";
    return kUsage;
  }
  const std::string& name = positional[0];
  if (!ckgit::isValidClientId(name) || name == ckgit::kCiPrimaryRunnerName) {
    std::cerr << "ckgit-admin: invalid runner name: " << name << "\n";
    return kUsage;
  }
  if (action == "add") {
    if (!public_key.has_value()) {
      std::cerr << "ckgit-admin: runner add requires --public-key FILE\n";
      return kUsage;
    }
    ckgit::ForcedCommandLayout layout{shell, std::filesystem::path(ckgit::kInstalledRepositoryRoot),
                                      std::filesystem::path(ckgit::kInstalledControlSocket), state_root};
    layout.runner_config = config.has_value() ? *config : std::filesystem::path(ckgit::kInstalledServerConfig);
    if (server.has_value()) {
      layout.repo_root = server->repo_root;
      if (!server->control_socket.empty()) layout.control_socket = server->control_socket;
    }
    const std::string line = ckgit::renderAuthorizedKeyLine(name, readPublicKeyFile(*public_key), layout);
    ckgit::updateCiRunnerRecord(state_root, name, [&](std::optional<ckgit::CiRunnerRecord>& existing) {
      ckgit::CiRunnerRecord record = existing.value_or(ckgit::CiRunnerRecord{});
      record.name = name;
      record.enabled = true;
      if (labels_text.has_value()) record.labels = labels;
      existing = std::move(record);
      return true;
    });
    std::cout << line;
    std::cerr << "ckgit-admin: registered runner " << name
              << ". The line above admits its key; add it as root with\n  ckgit-admin authorized-key --runner --client-id "
              << name << " --public-key " << public_key->string() << " --install\n";
    return 0;
  }
  if (action == "labels") {
    const bool updated = ckgit::updateCiRunnerRecord(state_root, name, [&](std::optional<ckgit::CiRunnerRecord>& existing) {
      if (!existing.has_value()) return false;
      existing->labels = labels;
      return true;
    });
    if (!updated) {
      std::cerr << "ckgit-admin: no runner named " << name << "; register it with runner add first\n";
      return 1;
    }
    std::cout << name << ": labels " << (labels.empty() ? std::string("none") : ckgit::formatCiLabelList(labels))
              << " (and its name)\n";
    return 0;
  }
  if (action == "remove") {
    if (!ckgit::removeCiRunnerRecord(state_root, name)) {
      std::cerr << "ckgit-admin: no runner named " << name << "\n";
      return 1;
    }
    std::cout << "removed runner " << name << "; delete its line from authorized_keys to revoke its key\n";
    return 0;
  }
  const bool enable = action == "enable";
  const bool updated = ckgit::updateCiRunnerRecord(state_root, name, [&](std::optional<ckgit::CiRunnerRecord>& existing) {
    if (!existing.has_value()) return false;
    existing->enabled = enable;
    return true;
  });
  if (!updated) {
    std::cerr << "ckgit-admin: no runner named " << name << "; register it with runner add first\n";
    return 1;
  }
  std::cout << name << ": " << (enable ? "enabled" : "disabled (finishes its current job, claims no new one)")
            << "\n";
  return 0;
}

int ciDependencyCommand(int argc, char* argv[]) {
  if (argc < 5) { usage(std::cerr); return kUsage; }
  const std::string action = argv[3];
  if (action != "request" && action != "check" && action != "register" && action != "list" && action != "approve" && action != "reject" && action != "revoke") {
    std::cerr << "ckgit-admin: invalid dependency action\n";
    return kUsage;
  }
  std::optional<std::filesystem::path> config;
  std::optional<std::filesystem::path> control_socket;
  std::filesystem::path state_root;
  std::filesystem::path repo_root;
  std::vector<std::string> args;
  bool positional_only = false;
  for (int i = 4; i < argc; ++i) {
    const std::string arg = argv[i];
    if (!positional_only && arg == "--") positional_only = true;
    else if (positional_only) args.push_back(arg);
    else if ((arg == "--config" || arg == "--state-root") && i + 1 < argc) {
      if (arg == "--config") config = argv[++i];
      else state_root = argv[++i];
    } else if (!arg.empty() && arg.front() != '-') args.push_back(arg);
    else { std::cerr << "ckgit-admin: invalid dependency option\n"; return kUsage; }
  }
  const std::size_t expected = action == "list" ? 1 : action == "register" ? 2 : 3;
  if (args.size() != expected || (config && !state_root.empty())) {
    std::cerr << "ckgit-admin: dependency arguments: list PROJECT; request|check PROJECT COMMIT LOCKPATH; register PROJECT LOCKFILE; "
                 "approve|reject|revoke PROJECT LOCK_SHA256 PACKAGE\n";
    return kUsage;
  }
  if (config) {
    const auto server = ckgit::loadServerConfig(*config);
    state_root = server.state_root.value_or(std::filesystem::path{});
    repo_root = server.repo_root;
    if (!server.control_socket.empty()) control_socket = server.control_socket;
  }
  if (state_root.empty()) { std::cerr << "ckgit-admin: dependency review requires a state root\n"; return kUsage; }
  if (action == "request" || action == "check") {
    if (repo_root.empty() || !ckgit::isValidProjectName(args[0]) || !ckgit::isValidObjectId(args[1]) ||
        !ckgit::isSafeRelativePath(args[2]))
      throw std::runtime_error("dependency request/check requires --config, a project, an exact commit and a safe lock path");
    const auto repository = repo_root / (args[0] + ".git");
    const auto committed = ckgit::readCiDependencyCommitLock(repository, args[1], args[2]);
    if (action == "request") {
      std::cout << "Requested " << ckgit::registerCiDependencyRequest(state_root, args[0], committed.bytes, args[1])
                << " from commit " << args[1] << "\n";
    } else {
      const auto reviewed = ckgit::getCiDependencyRequest(state_root, args[0], committed.lock.sha256);
      const bool requested = reviewed && std::find(reviewed->commits.begin(), reviewed->commits.end(), args[1]) != reviewed->commits.end();
      const auto status = requested ? ckgit::ciDependencyApprovalStatus(*reviewed) : std::string_view("not-requested");
      std::cout << "Lock " << committed.lock.sha256 << " for commit " << args[1] << ": " << status << "\n"
                   "Review snapshot only: no provisioning or CI enforcement is enabled yet.\n";
      return status == "approved" ? 0 : 1;
    }
  } else if (action == "register") {
    const int fd = ::open(args[1].c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) throw std::runtime_error("cannot open dependency lock");
    struct Close { int fd; ~Close() { ::close(fd); } } close{fd};
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 256 * 1024)
      throw std::runtime_error("dependency lock must be a bounded regular file");
    std::string bytes(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto n = ::read(fd, bytes.data() + offset, bytes.size() - offset);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) throw std::runtime_error("cannot read dependency lock");
      offset += static_cast<std::size_t>(n);
    }
    std::cout << "Registered " << ckgit::registerCiDependencyRequest(state_root, args[0], bytes) << "\n";
  } else if (action == "list") {
    for (const auto& request : ckgit::listCiDependencyRequests(state_root, args[0])) {
      std::cout << request.lock.sha256 << " " << ckgit::ciDependencyApprovalStatus(request) << " "
                << request.lock.platform << "/" << request.lock.architecture << " " << request.lock.abi << "\n";
      for (const auto& commit : request.commits) std::cout << "  commit " << commit << "\n";
      for (const auto& input : request.lock.inputs)
        std::cout << "  input " << input.path << " sha256=" << input.sha256 << "\n";
      for (const auto& package : request.lock.packages) {
        std::string status = "pending";
        for (const auto& decision : request.history) if (decision.package == package.name) status = decision.action;
        std::cout << "  " << package.name << " " << package.version << " registry=" << package.registry
                  << " sha256=" << package.sha256 << " recipe_sha256=" << package.recipe_sha256
                  << " " << (package.direct ? "direct" : "transitive") << " review=" << status << " needs=";
        for (std::size_t i = 0; i < package.needs.size(); ++i)
          std::cout << (i ? "," : "") << package.needs[i];
        std::cout << "\n";
      }
    }
  } else {
    const auto requests = ckgit::listCiDependencyRequests(state_root, args[0]);
    const auto found = std::find_if(requests.begin(), requests.end(), [&](const auto& r) { return r.lock.sha256 == args[1]; });
    if (found == requests.end()) throw std::runtime_error("dependency request not found");
    const auto package = std::find_if(found->lock.packages.begin(), found->lock.packages.end(),
                                      [&](const auto& p) { return p.name == args[2]; });
    if (package == found->lock.packages.end()) throw std::runtime_error("dependency package not found");
    std::cout << action << " " << package->name << " " << package->version << " registry=" << package->registry
              << " sha256=" << package->sha256 << " recipe_sha256=" << package->recipe_sha256
              << " target=" << found->lock.platform << "/" << found->lock.architecture << "/" << found->lock.abi
              << " lock=" << found->lock.sha256 << "\n";
    ckgit::decideCiDependency(state_root, args[0], args[1], args[2], action);
  }
  if (action != "list" && control_socket) {
    try {
      ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {args[0]}, nullptr, std::chrono::seconds(2));
    } catch (const std::exception&) {
      // The periodic index sweep will pick up the changed review records.
    }
  }
  std::cout << "Review records only: no provisioning or CI enforcement is enabled yet.\n";
  return 0;
}

std::optional<std::size_t> parseStrictStepIndex(std::string_view value) {
  if (value.empty() || value.front() < '0' || value.front() > '9') return std::nullopt;
  std::size_t parsed = 0;
  const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (ec != std::errc{} || end != value.data() + value.size()) return std::nullopt;
  return parsed;
}

// Names what was typed, and what was probably meant.
int unknownWord(const std::string& word, const std::string& prefix, const std::vector<std::string>& choices) {
  std::cerr << "ckgit-admin: unknown command '" << prefix.substr(std::string("ckgit-admin ").size()) << word << "'";
  const auto suggestion = ckgit::closestMatch(word, choices);
  if (!suggestion.empty()) std::cerr << "; did you mean '" << prefix << suggestion << "'?";
  std::cerr << "\nRun 'ckgit-admin --help' for every command.\n";
  return kUsage;
}

int ciCommand(int argc, char* argv[]) {
  if (argc < 3) { usage(std::cerr); return kUsage; }
  const std::string action = argv[2];
  if (action == "dependencies") return ciDependencyCommand(argc, argv);
  if (action == "prune") return ciPruneCommand(argc, argv);
  if (action != "enable" && action != "disable" && action != "status" && action != "runs" &&
      action != "log" && action != "cancel" && action != "trigger" && action != "rerun") {
    return unknownWord(action, "ckgit-admin ci ", {"enable", "disable", "status", "runs", "log", "cancel", "trigger", "rerun",
                                                  "prune", "dependencies"});
  }
  std::optional<std::filesystem::path> config;
  std::filesystem::path state_root;
  std::optional<std::filesystem::path> repo_root;
  std::optional<std::filesystem::path> control_socket;
  std::optional<std::string> ref_opt;
  std::optional<std::string> job_opt;
  bool failed_only = false;
  std::vector<std::string> positional;
  bool follow = false;
  bool json = false;
  bool positional_only = false;
  for (int index = 3; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!positional_only && argument == "--") {
      positional_only = true;
    } else if (positional_only) {
      positional.push_back(argument);
    } else if ((argument == "--config" || argument == "--state-root" || argument == "--repo-root" ||
                argument == "--control-socket" ||
                (argument == "--ref" && action == "trigger") ||
                (argument == "--job" && (action == "rerun" || action == "log"))) &&
               index + 1 < argc) {
      const std::string value = argv[++index];
      if (argument == "--config") config = value;
      else if (argument == "--state-root") state_root = value;
      else if (argument == "--repo-root") repo_root = value;
      else if (argument == "--ref") ref_opt = value;
      else if (argument == "--job") job_opt = value;
      else control_socket = value;
    } else if (argument == "--follow" && action == "log") {
      follow = true;
    } else if (argument == "--failed" && action == "rerun") {
      failed_only = true;
    } else if (argument == "--json" && action == "runs") {
      json = true;
    } else if (!argument.empty() && argument.front() != '-') {
      positional.push_back(argument);
    } else {
      std::cerr << "ckgit-admin: invalid ci option: " << argument << "\n";
      return kUsage;
    }
  }
  if (positional.empty()) { std::cerr << "ckgit-admin: ci " << action << " requires a project name\n"; return kUsage; }
  if ((action == "enable" || action == "disable" || action == "status" || action == "runs" || action == "trigger") &&
      positional.size() != 1) {
    std::cerr << "ckgit-admin: ci " << action << " takes exactly one project name\n";
    return kUsage;
  }
  if ((action == "cancel" || action == "rerun") && positional.size() != 2) {
    std::cerr << "ckgit-admin: ci " << action << " requires a project name and a run id\n";
    return kUsage;
  }
  if (action == "log" && (positional.size() < 2 || positional.size() > 3)) {
    std::cerr << "ckgit-admin: ci log requires a project name, a run id, and an optional step index\n";
    return kUsage;
  }
  const std::string& name = positional[0];
  if (config.has_value() && (!state_root.empty() || repo_root.has_value())) {
    std::cerr << "ckgit-admin: --config cannot be combined with --state-root or --repo-root\n";
    return kUsage;
  }
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    state_root = server.state_root.value_or(std::filesystem::path{});
    repo_root = server.repo_root;
    if (!control_socket.has_value() && !server.control_socket.empty()) control_socket = server.control_socket;
  }
  if (state_root.empty()) {
    std::cerr << "ckgit-admin: ci requires --config with state_root, or --state-root\n";
    return kUsage;
  }
  if (action == "status") {
    std::cout << name << ": CI " << (ckgit::isProjectCiEnabled(state_root, name) ? "enabled" : "disabled") << "\n";
    return 0;
  }
  if (action == "runs") return ciRunsList(state_root, name, json);
  if (action == "cancel") {
    return ciCancelRun(state_root, name, positional[1], control_socket);
  }
  if (action == "trigger" || action == "rerun") {
    if (!repo_root.has_value() || repo_root->empty()) {
      std::cerr << "ckgit-admin: ci " << action << " requires --config or both --repo-root and --state-root\n";
      return kUsage;
    }
    const auto validated_root = ckgit::validatedRepositoryRoot(*repo_root);
    const auto repository = ckgit::bareRepositoryPath(validated_root, name);
    std::string queued_id;
    std::string note;
    if (action == "trigger") {
      queued_id = ckgit::triggerCiWorkflow(state_root, repository, name, ref_opt.value_or(std::string{}));
    } else {
      if (failed_only && job_opt.has_value()) {
        std::cerr << "ckgit-admin: ci rerun takes --job or --failed, not both\n";
        return kUsage;
      }
      ckgit::CiRerunRequest request;
      request.project_name = name;
      request.run_id = positional[1];
      request.scope = failed_only ? ckgit::CiRerunScope::kFailedJobs
                      : job_opt   ? ckgit::CiRerunScope::kJob
                                  : ckgit::CiRerunScope::kRun;
      request.job_name = job_opt.value_or(std::string{});
      const auto rerun = ckgit::rerunCi(state_root, repository, request);
      queued_id = rerun.run_id;
      const auto listed = [](const std::vector<std::string>& names) {
        std::string out;
        for (const auto& item : names) out += (out.empty() ? "" : ", ") + item;
        return out;
      };
      if (!rerun.plan.jobs.empty()) note += "Jobs to run: " + listed(rerun.plan.jobs) + "\n";
      if (!rerun.plan.reused.empty()) {
        std::vector<std::string> names;
        for (const auto& reused : rerun.plan.reused) names.push_back(reused.job);
        note += "Results taken over: " + listed(names) + "\n";
      }
      if (!rerun.plan.publishes)
        note += "This is not the whole workflow: it keeps its artifacts and publishes no release and no Pages site.\n";
    }
    if (control_socket.has_value()) {
      try {
        ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {name}, nullptr, std::chrono::seconds(2));
      } catch (const std::exception&) {
      }
    }
    std::cout << (action == "trigger" ? "Triggered CI run " : "Queued CI rerun ") << queued_id
              << " for project " << name << "\n" << note;
    return 0;
  }
  if (action == "log") {
    std::optional<std::size_t> step;
    if (positional.size() == 3) {
      step = parseStrictStepIndex(positional[2]);
      if (!step.has_value()) {
        std::cerr << "ckgit-admin: ci log step must be a non-negative integer\n";
        return kUsage;
      }
    }
    return ciLogOfRun(state_root, name, positional[1], job_opt, step, follow);
  }
  if (!ckgit::isValidProjectName(name)) {
    std::cerr << "ckgit-admin: invalid project name: " << name << "\n";
    return kUsage;
  }
  if (repo_root.has_value()) {
    const auto validated_root = ckgit::validatedRepositoryRoot(*repo_root);
    const auto repository = ckgit::bareRepositoryPath(validated_root, name);
    std::error_code error;
    const auto status = std::filesystem::symlink_status(repository, error);
    if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
      std::cerr << "ckgit-admin: no hosted project named " << name << "\n";
      return 1;
    }
  }
  ckgit::setProjectCiEnabled(state_root, name, action == "enable");
  if (control_socket.has_value()) {
    try {
      ckgit::forwardControlRpc(*control_socket, "admin", "refresh", {name}, nullptr, std::chrono::seconds(2));
    } catch (const std::exception&) {
      // The periodic index sweep also picks up the updated CI opt-in state.
    }
  }
  std::cout << "CI " << (action == "enable" ? "enabled" : "disabled") << " for project " << name << "\n";
  return 0;
}

int authorizedKey(int argc, char* argv[]) {
  std::string client_id;
  std::optional<std::filesystem::path> public_key, config, authorized_keys, runner_config;
  std::optional<std::filesystem::path> shell, repo_root, control_socket, state_root;
  bool install = false;
  bool runner = false;
  for (int index = 2; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--runner") {
      // A CI runner key: its forced command reaches only the runner gateway.
      runner = true;
      continue;
    }
    if (argument == "--install") {
      install = true;
      continue;
    }
    std::optional<std::filesystem::path>* const path =
        argument == "--public-key"        ? &public_key
        : argument == "--config"          ? &config
        : argument == "--authorized-keys" ? &authorized_keys
        : argument == "--shell"           ? &shell
        : argument == "--repo-root"       ? &repo_root
        : argument == "--control-socket"  ? &control_socket
        : argument == "--state-root"      ? &state_root
        : argument == "--runner-config"   ? &runner_config
                                          : nullptr;
    if (path == nullptr && argument != "--client-id") {
      std::cerr << "ckgit-admin: unknown option: " << argument << "\n";
      return kUsage;
    }
    if (index + 1 == argc) {
      std::cerr << "ckgit-admin: " << argument << " requires a value\n";
      return kUsage;
    }
    const std::string value = argv[++index];
    if (path == nullptr) client_id = value;
    else path->emplace(value);
  }
  if (client_id.empty() || !public_key.has_value()) {
    std::cerr << "ckgit-admin: authorized-key requires --client-id and --public-key\n";
    return kUsage;
  }
  if (authorized_keys.has_value() && !install) {
    std::cerr << "ckgit-admin: --authorized-keys belongs to --install\n";
    return kUsage;
  }
  runner = runner || runner_config.has_value();
  if (runner && client_id == ckgit::kCiPrimaryRunnerName) {
    std::cerr << "ckgit-admin: '" << client_id << "' is reserved for the server's own runner\n";
    return kUsage;
  }
  // A device is of no use when its forced command names other paths than the
  // daemon's, so an installation follows the server's configuration without
  // being told to.
  std::error_code absent;
  if (install && !config.has_value() && std::filesystem::exists(ckgit::kInstalledServerConfig, absent)) {
    config.emplace(ckgit::kInstalledServerConfig);
  }
  ckgit::ForcedCommandLayout layout{ckgit::kInstalledShellPath, ckgit::kInstalledRepositoryRoot,
                                    ckgit::kInstalledControlSocket, ckgit::kInstalledStateRoot};
  if (config.has_value()) {
    const auto server = ckgit::loadServerConfig(*config);
    layout.repo_root = server.repo_root;
    if (!server.control_socket.empty()) layout.control_socket = server.control_socket;
    if (server.state_root.has_value()) layout.state_root = *server.state_root;
    else if (!state_root.has_value()) {
      std::cerr << "ckgit-admin: " << config->string() << " sets no state_root; add it there or pass --state-root\n";
      return 1;
    }
  }
  if (shell.has_value()) layout.shell = *shell;
  if (repo_root.has_value()) layout.repo_root = *repo_root;
  if (control_socket.has_value()) layout.control_socket = *control_socket;
  if (state_root.has_value()) layout.state_root = *state_root;
  if (runner) {
    layout.runner_config = runner_config.has_value() ? *runner_config
                           : config.has_value()      ? *config
                                                     : std::filesystem::path(ckgit::kInstalledServerConfig);
  }
  const std::string line = ckgit::renderAuthorizedKeyLine(client_id, readPublicKeyFile(*public_key), layout);
  if (!install) {
    std::cout << line;
    return 0;
  }
  const std::filesystem::path file =
      authorized_keys.value_or(std::filesystem::path(ckgit::kInstalledAuthorizedKeys));
  const auto installed = ckgit::installAuthorizedKeyLine(file, line);
  std::cout << (runner ? "Runner '" : "Device '") << client_id << "' "
            << (installed.added ? "is now registered" : "was already registered") << " on line "
            << installed.line_number << " of " << file.string() << "\n"
            << "  key:          " << installed.fingerprint << "\n"
            << "  repositories: " << layout.repo_root.string() << "\n";
  return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
  try {
    ckgit::installChildTerminationForwarding();
    // As in the units of the services: what Git does to the repositories does
    // not depend on the settings of whoever runs a command by hand. Root keeps
    // them, because Git may need its safe.directory there.
    if (geteuid() != 0) setenv("GIT_CONFIG_GLOBAL", "/dev/null", 0);
    if (argc >= 2) {
      const std::string first = argv[1];
      if (first == "--help" || first == "-h" || first == "help") {
        usage(std::cout);
        return 0;
      }
      if (first == "--version" || first == "-V") {
        std::cout << ckgit::versionLine("ckgit-admin");
        return 0;
      }
      const bool delegated_runner =
          first == "runner" && argc >= 3 &&
          (std::string_view(argv[2]) == "macos-native" || std::string_view(argv[2]) == "macos-vm");
      if (!delegated_runner) {
        for (int index = 2; index < argc; ++index) {
          const std::string_view argument = argv[index];
          if (argument == "--") break;
          if (argument == "--help" || argument == "-h") {
            usage(std::cout);
            return 0;
          }
        }
      }
    }
    if (const auto result = maintenanceCommand(argc, argv)) return *result;
    if (argc >= 2) {
      const std::string verb = argv[1];
      if (verb == "backup" || verb == "verify-backup" || verb == "restore-backup" || verb == "trash" || verb == "restore-project") {
        return recoveryCommand(argc, argv);
      }
    }
    if (argc >= 2 && std::string(argv[1]) == "create") {
      return create(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "authorized-key") {
      return authorizedKey(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "default-branch") {
      return defaultBranch(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "remove-project") {
      return removeProject(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "doctor") {
      return doctorCommand(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "notify") {
      return ckgit::notifyCommand({argv + 2, argv + argc}, std::cout, std::cerr);
    }
    if (argc >= 2 && std::string(argv[1]) == "keys") {
      return keysCommand(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "mirror") {
      return mirrorCommand(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "ci") {
      return ciCommand(argc, argv);
    }
    if (argc >= 2 && std::string(argv[1]) == "runner") {
      return runnerCommand(argc, argv);
    }
    if (argc >= 2) {
      return unknownWord(argv[1], "ckgit-admin ",
                         {"create", "default-branch", "remove-project", "authorized-key", "backup", "verify-backup",
                          "restore-backup", "trash", "restore-project", "doctor", "keys", "ci", "runner"});
    }
    usage(std::cerr);
    return kUsage;
  } catch (const std::exception& error) {
    std::cerr << "ckgit-admin: " << error.what() << "\n";
    return 1;
  }
}
