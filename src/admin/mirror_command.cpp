// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "mirror_command.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "ckgit/control_rpc.hpp"
#include "ckgit/mirror.hpp"
#include "ckgit/mirror_push.hpp"
#include "ckgit/mirror_report.hpp"
#include "ckgit/mirror_service.hpp"
#include "ckgit/outbox.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace {

namespace fs = std::filesystem;
constexpr int kUsage = 2;

void usage(std::ostream& out) {
  out << "Usage:\n"
         "  ckgit-admin mirror add PROJECT ADDRESS [--branch NAME|PATTERN]... [--no-tags] [--mode push|manual]\n"
         "                         [--host-fingerprint SHA256:...] [--dry-run] [--yes]\n"
         "  ckgit-admin mirror change PROJECT [--address ADDRESS] [--add-branch NAME|PATTERN]... [--remove-branch NAME|PATTERN]...\n"
         "                         [--tags | --no-tags] [--mode push|manual] [--allow-rewrite BRANCH]... [--deny-rewrite BRANCH]...\n"
         "                         [--host-fingerprint SHA256:...] [--dry-run] [--yes]\n"
         "  ckgit-admin mirror push PROJECT [--dry-run] [--no-wait]\n"
         "  ckgit-admin mirror (overwrite | delete) PROJECT REF [--dry-run] [--no-wait] [--yes]\n"
         "  ckgit-admin mirror key PROJECT [--new [--yes]]\n"
         "  ckgit-admin mirror host-key PROJECT [--host-fingerprint SHA256:...] [--yes]\n"
         "  ckgit-admin mirror remove PROJECT [--yes]\n"
         "  ckgit-admin mirror list [--json]\n"
         "  ckgit-admin mirror status [PROJECT] [--json]\n"
         "each with --config FILE, or --repo-root ROOT --state-root ROOT [--control-socket PATH]\n"
         "\n"
         "A mirror copies selected branches and tags of one hosted project to one repository on another server,\n"
         "for example GitHub, over SSH. ADDRESS is user@host:path or ssh://user@host[:port]/path. No project is\n"
         "mirrored unless you add it, and nothing is pushed before the first `mirror push`.\n"
         "add shows what would be published and asks; so does change when it publishes more than before.\n"
         "Without --branch only the default branch is mirrored, with the tags on it.\n"
         "Nothing is ever overwritten or deleted at the destination, except by overwrite and delete, which name\n"
         "one ref, and for branches named with --allow-rewrite.\n"
         "The service ck-outboxd does the pushing. Run these commands as the service account, for example:\n"
         "  sudo -u ckgit ckgit-admin mirror status --config /etc/ck-git-hosting/server.ini\n";
}

struct Options {
  std::vector<std::string> positional;
  ckgit::MirrorPaths paths;
  std::optional<fs::path> config_file, control_socket;
  std::vector<std::string> branches, remove_branches, allow_rewrite, deny_rewrite;
  std::optional<std::string> address, host_fingerprint;
  std::optional<bool> tags;
  std::optional<ckgit::MirrorMode> mode;
  bool dry_run{false}, yes{false}, json{false}, new_key{false}, wait{true};
};

class UsageError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Which options each command takes. Anything else is an error, not ignored:
// an option without effect would let somebody believe it had one.
const std::map<std::string, std::set<std::string>>& allowedOptions() {
  static const std::map<std::string, std::set<std::string>> allowed{
      {"add", {"--branch", "--no-tags", "--mode", "--host-fingerprint", "--dry-run", "--yes"}},
      {"change", {"--address", "--add-branch", "--remove-branch", "--tags", "--no-tags", "--mode", "--allow-rewrite", "--deny-rewrite",
                  "--host-fingerprint", "--dry-run", "--yes"}},
      {"push", {"--dry-run", "--no-wait"}},
      {"overwrite", {"--dry-run", "--no-wait", "--yes"}},
      {"delete", {"--dry-run", "--no-wait", "--yes"}},
      {"key", {"--new", "--yes"}},
      {"host-key", {"--host-fingerprint", "--yes"}},
      {"remove", {"--yes"}},
      {"list", {"--json"}},
      {"status", {"--json"}},
  };
  return allowed;
}

Options parseOptions(int argc, char* argv[], const std::string& action) {
  Options options;
  const auto& allowed = allowedOptions().at(action);
  bool positional_only = false, with_tags = false, without_tags = false;
  for (int index = 3; index < argc; ++index) {
    const std::string argument = argv[index];
    if (positional_only || argument.empty() || argument.front() != '-') {
      options.positional.push_back(argument);
      continue;
    }
    if (argument == "--") {
      positional_only = true;
      continue;
    }
    const bool root = argument == "--config" || argument == "--repo-root" || argument == "--state-root" || argument == "--control-socket";
    if (!root && !allowed.contains(argument)) throw UsageError("unknown mirror " + action + " option: " + argument);
    if (argument == "--dry-run") { options.dry_run = true; continue; }
    if (argument == "--yes") { options.yes = true; continue; }
    if (argument == "--json") { options.json = true; continue; }
    if (argument == "--new") { options.new_key = true; continue; }
    if (argument == "--no-wait") { options.wait = false; continue; }
    if (argument == "--tags") { with_tags = true; continue; }
    if (argument == "--no-tags") { without_tags = true; continue; }
    if (index + 1 == argc) throw UsageError(argument + " requires a value");
    const std::string value = argv[++index];
    if (argument == "--config") options.config_file = value;
    else if (argument == "--repo-root") options.paths.repo_root = value;
    else if (argument == "--state-root") options.paths.state_root = value;
    else if (argument == "--control-socket") options.control_socket = value;
    else if (argument == "--branch" || argument == "--add-branch") options.branches.push_back(value);
    else if (argument == "--remove-branch") options.remove_branches.push_back(value);
    else if (argument == "--allow-rewrite") options.allow_rewrite.push_back(value);
    else if (argument == "--deny-rewrite") options.deny_rewrite.push_back(value);
    else if (argument == "--address") options.address = value;
    else if (argument == "--host-fingerprint") options.host_fingerprint = value;
    else if (argument == "--mode") {
      options.mode = ckgit::parseMirrorMode(value);
      if (!options.mode) throw UsageError("--mode is push or manual, not " + value);
    }
  }
  if (with_tags && without_tags) throw UsageError("--tags and --no-tags exclude each other");
  if (with_tags || without_tags) options.tags = with_tags;
  if (options.config_file) {
    if (!options.paths.repo_root.empty() || !options.paths.state_root.empty())
      throw UsageError("--config cannot be combined with --repo-root or --state-root");
    const auto server = ckgit::loadServerConfig(*options.config_file);
    options.paths.repo_root = server.repo_root;
    options.paths.state_root = server.state_root.value_or(fs::path{});
    if (!options.control_socket && !server.control_socket.empty()) options.control_socket = server.control_socket;
  }
  if (options.paths.repo_root.empty() || options.paths.state_root.empty())
    throw UsageError("mirror requires --config with state_root, or both --repo-root and --state-root");
  options.paths.repo_root = fs::absolute(options.paths.repo_root);
  options.paths.state_root = fs::absolute(options.paths.state_root);
  return options;
}

std::string projectOf(const Options& options, std::size_t arguments, const std::string& synopsis) {
  if (options.positional.size() != arguments) throw UsageError("usage: ckgit-admin mirror " + synopsis);
  const auto& project = options.positional.front();
  if (!ckgit::isValidProjectName(project)) throw UsageError("invalid project name: " + project);
  if (!fs::is_directory(ckgit::bareRepositoryPath(options.paths.repo_root, project)))
    throw std::runtime_error("no hosted project named " + project);
  return project;
}

ckgit::MirrorConfig requireMirror(const Options& options, const std::string& project) {
  auto config = ckgit::loadMirrorConfig(options.paths.state_root, project);
  if (!config) throw std::runtime_error("the project " + project + " has no mirror; `ckgit-admin mirror add` makes one");
  return *config;
}

void noteEvent(const Options& options, const std::string& kind, const std::string& project) {
  try {
    static_cast<void>(ckgit::appendHostedStateEvent(options.paths.repo_root, options.paths.state_root, kind, project, "admin"));
  } catch (const std::exception&) {
    std::cerr << "ckgit-admin: warning: could not record the change in the event log\n";
  }
  if (!options.control_socket) return;
  try {
    ckgit::forwardControlRpc(*options.control_socket, "admin", "refresh", {project}, nullptr, std::chrono::seconds(2));
  } catch (const std::exception&) {
    // The periodic index sweep also notices the change.
  }
}

// True when the plan may be carried out. Without a terminal and without --yes
// the plan was only shown.
bool confirmed(const Options& options, const std::string& question) {
  if (options.yes) return true;
  if (::isatty(STDIN_FILENO) == 0 || ::isatty(STDOUT_FILENO) == 0) {
    std::cout << "Preview only; use --yes to execute this plan.\n";
    return false;
  }
  std::cout << question << " Type yes: " << std::flush;
  std::string answer;
  std::getline(std::cin, answer);
  if (answer == "yes") return true;
  std::cout << "Cancelled; nothing changed.\n";
  return false;
}

std::string bytesText(std::uint64_t bytes) {
  if (bytes < 1024) return std::to_string(bytes) + " bytes";
  const char* units[] = {"KiB", "MiB", "GiB", "TiB"};
  double value = static_cast<double>(bytes) / 1024;
  std::size_t unit = 0;
  while (value >= 1024 && unit < 3) { value /= 1024; ++unit; }
  std::ostringstream out;
  out << std::fixed << std::setprecision(value < 10 ? 1 : 0) << value << " " << units[unit];
  return out.str();
}

std::string listText(const std::vector<std::string>& values, std::size_t maximum) {
  std::string text;
  for (std::size_t index = 0; index < values.size() && index < maximum; ++index) text += (index == 0 ? "" : ", ") + ckgit::mirrorPrintable(values[index]);
  if (values.size() > maximum) text += ", and " + std::to_string(values.size() - maximum) + " more";
  return text.empty() ? "none" : text;
}

std::string commitText(const ckgit::MirrorPreview::Commit& commit) {
  return ckgit::formatUtcTimestamp(commit.epoch_seconds) + "  " + commit.id.substr(0, 10) + "  " + commit.author + ": " + commit.subject;
}

// The history that comes with a branch or tag: what cannot be taken back.
void printCommits(const ckgit::MirrorPreview& preview) {
  std::cout << "  Commits:       " << preview.commits << "\n"
            << "    oldest       " << commitText(*preview.oldest) << "\n"
            << "    newest       " << commitText(*preview.newest) << "\n"
            << "  Size:          " << (preview.bytes ? "about " + bytesText(*preview.bytes) : std::string("unknown")) << "\n"
            << "  Mail addresses in these commits: " << listText(preview.mail_addresses, 20) << "\n";
}

// What the destination will hold. Held-back tags are all named: somebody has
// to notice them.
void printPreview(const ckgit::MirrorConfig& config, const ckgit::MirrorPreview& preview) {
  std::cout << "  Destination:   " << config.address << "\n"
            << "  Selected:      " << listText(config.branches, 100) << (config.tags ? ", and the tags on them" : ", without tags") << "\n"
            << "  Mode:          " << (config.mode == ckgit::MirrorMode::kPush ? "push: after every push to this server"
                                                                               : "manual: only when you run ckgit-admin mirror push") << "\n"
            << "  Branches now:  " << listText(preview.branches, 100) << "\n"
            << "  Tags now:      " << preview.tags.size() << (preview.tags.empty() ? "" : ": " + listText(preview.tags, 20)) << "\n";
  if (!preview.held_back.empty())
    std::cout << "  Held back:     " << listText(preview.held_back, preview.held_back.size()) << "\n"
              << "                 These tags would publish commits that are in no selected branch.\n";
  if (!preview.left_out.empty()) std::cout << "  Left out:      " << preview.left_out << "\n";
  if (preview.commits == 0) std::cout << "  Commits:       none yet\n";
  else printCommits(preview);
}

void printWarning() {
  std::cout << "This server cannot know whether the destination is public. Everybody who can read it will read\n"
               "every commit counted above, with every file that was ever in it. That cannot be taken back.\n";
}

void refuseUsedDestination(const Options& options, const ckgit::MirrorConfig& config) {
  const auto wanted = ckgit::parseMirrorAddress(config.address);
  for (const auto& name : ckgit::listMirrors(options.paths.state_root)) {
    if (name == config.project) continue;
    const auto other = ckgit::loadMirrorConfig(options.paths.state_root, name);
    if (other && ckgit::sameMirrorDestination(wanted, ckgit::parseMirrorAddress(other->address)))
      throw std::runtime_error("the project " + name + " is already mirrored to " + other->address +
                               "; two projects cannot share a destination");
  }
}

void requirePatterns(const std::vector<std::string>& patterns, bool names_only) {
  for (const auto& pattern : patterns) {
    if (!(names_only ? ckgit::isValidBranchName(pattern) : ckgit::isValidMirrorBranchPattern(pattern)))
      throw UsageError("not a branch name" + std::string(names_only ? ": " : " or pattern: ") + pattern);
  }
}

// Shows the host key and has somebody confirm it, by hand or by naming the
// fingerprint in advance. std::nullopt: not confirmed, nothing may change.
std::optional<std::string> confirmHostKey(const Options& options, const ckgit::MirrorAddress& address) {
  const auto keys = ckgit::scanMirrorHostKeys(address);
  if (options.host_fingerprint) {
    for (const auto& key : keys) if (key.fingerprint == *options.host_fingerprint) return key.known_hosts;
    std::string offered;
    for (const auto& key : keys) offered += "\n  " + key.type + "  " + key.fingerprint;
    throw std::runtime_error(address.host + " does not offer a host key with the fingerprint " + *options.host_fingerprint +
                             ". Nothing was changed. It offers now:" + offered);
  }
  const auto& key = keys.front();
  std::cout << "Host key of " << address.knownHostName() << ":\n  " << key.type << "  " << key.fingerprint << "\n"
            << "Compare it with the fingerprint that the provider publishes, character by character. For GitHub look for\n"
               "\"GitHub's SSH key fingerprints\" in its documentation. Do not take it from a mail or a forum.\n";
  if (::isatty(STDIN_FILENO) == 0 || ::isatty(STDOUT_FILENO) == 0 || options.yes) {
    std::cout << "Only a person can compare it. When it is right, repeat the command with\n  --host-fingerprint " << key.fingerprint << "\n";
    return std::nullopt;
  }
  std::cout << "Is it the same? Type yes: " << std::flush;
  std::string answer;
  std::getline(std::cin, answer);
  if (answer == "yes") return key.known_hosts;
  std::cout << "Cancelled; nothing changed.\n";
  return std::nullopt;
}

void printKeyInstructions(const Options& options, const std::string& project) {
  const auto config = requireMirror(options, project);
  const auto address = ckgit::parseMirrorAddress(config.address);
  std::cout << "Public key of this mirror:\n\n" << ckgit::readMirrorPublicKey(options.paths.state_root, project) << "\n\n"
            << "Add it at " << address.host << " to the repository " << address.path << " as a deploy key with write access\n"
               "(GitHub: Settings, Deploy keys, Add deploy key, and tick \"Allow write access\"). It serves this\n"
               "mirror only. The private half stays on this server.\n";
}

void printServiceHint() {
  std::cout << "If this is the first mirror on this server, start the service that pushes:\n"
               "  sudo systemctl restart ck-outbox.service\n";
}

int add(const Options& options) {
  const auto project = projectOf(options, 2, "add PROJECT ADDRESS [OPTIONS]");
  if (ckgit::loadMirrorConfig(options.paths.state_root, project))
    throw std::runtime_error("the project " + project + " already has a mirror; `ckgit-admin mirror change` changes it");
  ckgit::MirrorConfig config;
  config.project = project;
  const auto address = ckgit::parseMirrorAddress(options.positional[1]);
  config.address = address.text();
  config.mode = options.mode.value_or(ckgit::MirrorMode::kPush);
  config.tags = options.tags.value_or(true);
  config.branches = options.branches;
  requirePatterns(config.branches, false);
  if (config.branches.empty()) {
    const auto head = ckgit::readDefaultBranch(options.paths.repo_root, project);
    if (!head.branch) throw std::runtime_error("the project has no default branch; name one with --branch");
    config.branches = {*head.branch};
  }
  refuseUsedDestination(options, config);
  std::cout << "Mirror the project " << project << ":\n\n";
  printPreview(config, ckgit::previewMirror(options.paths, config));
  std::cout << "\n";
  printWarning();
  std::cout << "\n";
  if (options.dry_run) {
    std::cout << "Dry run; nothing changed.\n";
    return 0;
  }
  if (!confirmed(options, "Make this mirror?")) return 0;
  const auto host_key = confirmHostKey(options, address);
  if (!host_key) return 1;
  static_cast<void>(ckgit::createMirror(options.paths, config, *host_key));
  noteEvent(options, "mirror-added", project);
  std::cout << "\nThe mirror is set up. Nothing has been pushed yet.\n\n";
  printKeyInstructions(options, project);
  std::cout << "\n";
  printServiceHint();
  std::cout << "Then publish for the first time with\n  ckgit-admin mirror push " << project << "\n";
  return 0;
}

int change(const Options& options) {
  const auto project = projectOf(options, 1, "change PROJECT [OPTIONS]");
  const auto before = requireMirror(options, project);
  auto config = before;
  requirePatterns(options.branches, false);
  requirePatterns(options.remove_branches, false);
  requirePatterns(options.allow_rewrite, true);
  if (options.address) config.address = ckgit::parseMirrorAddress(*options.address).text();
  if (options.mode) config.mode = *options.mode;
  if (options.tags) config.tags = *options.tags;
  const auto adjust = [](std::vector<std::string>& values, const std::vector<std::string>& more, const std::vector<std::string>& less,
                         const std::string& what) {
    for (const auto& value : less) {
      if (std::erase(values, value) == 0) throw std::runtime_error(value + " is not among the " + what + " of this mirror");
    }
    for (const auto& value : more) if (std::find(values.begin(), values.end(), value) == values.end()) values.push_back(value);
  };
  adjust(config.branches, options.branches, options.remove_branches, "branches");
  adjust(config.rewrite_branches, options.allow_rewrite, options.deny_rewrite, "branches that may be rewritten");
  if (config.branches.empty()) throw std::runtime_error("a mirror needs at least one branch; `ckgit-admin mirror remove` ends it");
  if (ckgit::formatMirrorConfig(config) == ckgit::formatMirrorConfig(before)) {
    std::cout << "Nothing to change.\n";
    return 0;
  }
  const bool moved = config.address != before.address;
  if (options.host_fingerprint && !moved) throw UsageError("--host-fingerprint belongs to --address here; `mirror host-key` replaces a host key");
  if (moved) refuseUsedDestination(options, config);
  // More than before: another reader, another branch, tags, or publishing by
  // itself what was reviewed until now.
  std::vector<std::string> added;
  for (const auto& branch : config.branches) if (std::find(before.branches.begin(), before.branches.end(), branch) == before.branches.end()) added.push_back(branch);
  const bool automatic = config.mode == ckgit::MirrorMode::kPush && before.mode == ckgit::MirrorMode::kManual;
  const bool rewrites = std::any_of(config.rewrite_branches.begin(), config.rewrite_branches.end(), [&](const auto& branch) {
    return std::find(before.rewrite_branches.begin(), before.rewrite_branches.end(), branch) == before.rewrite_branches.end();
  });
  const bool wider = moved || !added.empty() || (config.tags && !before.tags) || automatic;
  if (wider) {
    std::cout << "The mirror of " << project << " would publish more than before:\n\n";
    printPreview(config, ckgit::previewMirror(options.paths, config));
    if (!moved) {
      std::vector<std::string> published;
      for (const auto& [ref, object] : ckgit::selectedMirrorRefs(options.paths, before)) published.push_back(object);
      const auto more = ckgit::previewMirror(options.paths, config, published);
      std::cout << "  Not selected before: " << more.commits << (more.commits == 1 ? " commit" : " commits");
      if (more.oldest) std::cout << ", from\n    " << commitText(*more.oldest) << "\n  to\n    " << commitText(*more.newest);
      std::cout << "\n";
    }
    std::cout << "\n";
    printWarning();
    std::cout << "\n";
  }
  if (rewrites)
    std::cout << "These branches may be overwritten at the destination when they were rewritten here: " << listText(config.rewrite_branches, 100)
              << ".\nCommits that others pushed there are still never overwritten.\n\n";
  if (options.dry_run) {
    std::cout << "Dry run; nothing changed.\n";
    return 0;
  }
  if ((wider || rewrites) && !confirmed(options, "Change the mirror?")) return 0;
  std::optional<std::string> host_key;
  if (moved) {
    host_key = confirmHostKey(options, ckgit::parseMirrorAddress(config.address));
    if (!host_key) return 1;
  }
  ckgit::updateMirror(options.paths, before, config, host_key);
  noteEvent(options, "mirror-changed", project);
  if (moved) {
    std::cout << "\nThe mirror has a new destination and a new key. Nothing has been pushed there yet.\n\n";
    printKeyInstructions(options, project);
    std::cout << "\nRemove the old deploy key at " << ckgit::parseMirrorAddress(before.address).host << "; it is no longer used.\n"
              << "Then publish with\n  ckgit-admin mirror push " << project << "\n";
    return 0;
  }
  if (config.started) ckgit::orderMirrorWork(options.paths.state_root, project);
  std::cout << "Changed the mirror of " << project << ".\n";
  return 0;
}

// Waits until the service has finished an order, showing its progress.
int waitForOrder(const Options& options, const std::string& project, const std::string& order) {
  using Clock = std::chrono::steady_clock;
  using State = ckgit::MirrorOrderState;
  const auto& state_root = options.paths.state_root;
  const auto begin = Clock::now();
  std::string shown;
  bool told = false;
  for (;;) {
    const auto state = ckgit::mirrorOrderState(state_root, project, order);
    if (state == State::kDone) {
      const auto mirror = ckgit::loadMirrorOverview(state_root, project);
      if (!mirror) throw std::runtime_error("the mirror was removed meanwhile");
      std::cout << ckgit::renderMirrorStatusText(*mirror);
      const auto now = static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
      return ckgit::mirrorTrouble(*mirror, now) || !ckgit::loadMirrorStatus(state_root, project).request_note.empty() ? 1 : 0;
    }
    if (state == State::kEnded) {
      std::cout << "The mirror was removed, or starts over with another key or address. The order is not carried out.\n";
      return 1;
    }
    if (state == State::kReplaced) {
      std::cout << "A later order took the place of this one before it was carried out. Look at it with\n  ckgit-admin mirror status " << project << "\n";
      return 1;
    }
    if (state == State::kFailed) {
      std::cout << "The first attempt failed: " << ckgit::loadMirrorStatus(state_root, project).problem_detail
                << "\nThe order stays, and the service tries again by itself. Look at it with\n  ckgit-admin mirror status " << project << "\n";
      return 1;
    }
    if (Clock::now() - begin > std::chrono::seconds(2) && !ckgit::readOutboxStatus(state_root, ckgit::kMirrorQueue).served &&
        !ckgit::MirrorRunLock::isHeld(state_root, project)) {
      std::cout << "The order is recorded, but the service that carries it out is not running. Start it with\n"
                   "  sudo systemctl restart ck-outbox.service\n"
                   "It begins with the order then.\n";
      return 1;
    }
    if (state == State::kWaiting && !told && Clock::now() - begin > std::chrono::seconds(5)) {
      std::cerr << "Another mirror is being pushed; the order waits for its turn. Interrupting this command does not cancel it.\n";
      told = true;
    }
    const auto progress = ckgit::readMirrorProgress(state_root, project);
    if (!progress.empty() && progress != shown) {
      if (shown.empty()) std::cerr << "Interrupting this command does not stop the push; the service continues it.\n";
      std::cerr << "  " << progress << "\n";
      shown = progress;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
}

// Only the last order is kept. One that was not carried out yet must not
// disappear without a word.
void tellReplacedOrder(const Options& options, const std::string& project) {
  try {
    const auto earlier = ckgit::loadMirrorRequest(options.paths.state_root, project);
    if (!earlier || !earlier->replace || earlier->id == ckgit::loadMirrorStatus(options.paths.state_root, project).done_request) return;
    std::cout << "This order takes the place of the one before it, which was not carried out: "
              << (earlier->replace->here.empty() ? "delete " : "overwrite ") << ckgit::mirrorPrintable(ckgit::mirrorRefLabel(earlier->replace->ref)) << "\n";
  } catch (const std::exception&) {
    // A damaged order is replaced as well.
  }
}

int sendOrder(const Options& options, const std::string& project, ckgit::MirrorRequest order) {
  tellReplacedOrder(options, project);
  ckgit::saveMirrorRequest(options.paths.state_root, project, order);
  ckgit::orderMirrorWork(options.paths.state_root, project);
  if (!options.wait) {
    std::cout << "The order is recorded. Look at it with\n  ckgit-admin mirror status " << project << "\n";
    return 0;
  }
  return waitForOrder(options, project, order.id);
}

void printForecast(const ckgit::MirrorConfig& config, const ckgit::MirrorForecast& forecast) {
  if (forecast.pushes.empty()) std::cout << "Nothing would change at " << config.address << ".\n";
  else std::cout << "Would change at " << config.address << ":\n";
  for (const auto& push : forecast.pushes) {
    const auto record = std::find_if(forecast.refs.begin(), forecast.refs.end(), [&](const auto& item) { return item.ref == push.ref; });
    const std::string there = record == forecast.refs.end() || record->there.empty() ? "" : record->there.substr(0, 10);
    std::cout << "  " << ckgit::mirrorRefLabel(push.ref) << "  "
              << (push.object.empty() ? "delete " + there
                  : there.empty()     ? "new, " + push.object.substr(0, 10)
                                      : there + " -> " + push.object.substr(0, 10) + (push.expected ? " (overwritten)" : "")) << "\n";
  }
  ckgit::MirrorStatus status;
  status.last_check_epoch_seconds = 1;
  for (const auto& record : forecast.refs) {
    const bool planned = std::any_of(forecast.pushes.begin(), forecast.pushes.end(), [&](const auto& push) { return push.ref == record.ref; });
    if (!planned) status.refs.push_back(record);
  }
  const auto rest = ckgit::describeMirror(config, status);
  if (!rest.refs.empty()) std::cout << "Would stay as they are:\n";
  for (const auto& ref : rest.refs) std::cout << "  " << ref.name << "  " << ref.text << "\n";
}

int push(const Options& options) {
  const auto project = projectOf(options, 1, "push PROJECT [--dry-run] [--no-wait]");
  const auto config = requireMirror(options, project);
  ckgit::MirrorRequest order;
  if (config.mode == ckgit::MirrorMode::kManual) order.approved = ckgit::selectedMirrorRefs(options.paths, config);
  if (options.dry_run) {
    printForecast(config, ckgit::forecastMirrorRun(options.paths, config, order, {}));
    return 0;
  }
  if (!config.started) {
    auto started = config;
    started.started = true;
    ckgit::updateMirror(options.paths, config, started);
  }
  return sendOrder(options, project, std::move(order));
}

// The full name of a branch or tag as somebody types it.
std::string fullRef(const std::string& text, const ckgit::MirrorForecast& forecast) {
  const auto known = [&](const std::string& ref) {
    return std::any_of(forecast.refs.begin(), forecast.refs.end(), [&](const auto& record) { return record.ref == ref; });
  };
  if (text.starts_with("refs/")) return text;
  if ((text.starts_with("heads/") || text.starts_with("tags/")) && known("refs/" + text)) return "refs/" + text;
  const auto branch = "refs/heads/" + text, tag = "refs/tags/" + text;
  if (known(branch) && known(tag)) throw std::runtime_error(text + " is a branch and a tag; write heads/" + text + " or tags/" + text);
  if (known(branch)) return branch;
  if (known(tag)) return tag;
  throw std::runtime_error("the mirror has no branch or tag named " + text);
}

int replaceRef(const Options& options, bool remove) {
  const auto project = projectOf(options, 2, std::string(remove ? "delete" : "overwrite") + " PROJECT REF");
  const auto config = requireMirror(options, project);
  if (!config.started) throw std::runtime_error("nothing has been pushed yet; the first push is `ckgit-admin mirror push " + project + "`");
  const auto forecast = ckgit::forecastMirrorRun(options.paths, config, {}, {});
  const auto ref = fullRef(options.positional[1], forecast);
  const auto record = std::find_if(forecast.refs.begin(), forecast.refs.end(), [&](const auto& item) { return item.ref == ref; });
  if (record == forecast.refs.end()) throw std::runtime_error("the mirror has no branch or tag named " + options.positional[1]);
  const auto label = ckgit::mirrorRefLabel(ref);
  if (record->there == record->here) throw std::runtime_error(label + " is the same on both sides");
  if (remove && !record->here.empty())
    throw std::runtime_error(label + " still exists on this server. Remove it here first, or take it out of the mirror with `ckgit-admin mirror change`");
  if (!remove && record->here.empty()) throw std::runtime_error(label + " does not exist on this server; `ckgit-admin mirror delete` removes it there");
  // An order replaces a ref. It never adds history to what was selected and
  // shown before: that is the matter of `mirror change` and `mirror push`.
  if (!remove && record->cover == ckgit::MirrorCover::kNowhere)
    throw std::runtime_error("the commit of " + label + " is in no mirrored branch, and the tag would publish it with its whole history. "
                             "First mirror a branch that contains it: `ckgit-admin mirror change " + project +
                             " --add-branch BRANCH` shows what that publishes and asks");
  if (!remove && record->cover == ckgit::MirrorCover::kHere)
    throw std::runtime_error("the commit of " + label + " has not reached the destination with its branch, and a tag must not bring it there. "
                             "First publish the branch with `ckgit-admin mirror push " + project + "`");
  std::cout << (remove ? "Delete " : "Overwrite ") << label << " at " << config.address << ":\n"
            << "  there now:   " << (record->there.empty() ? "nothing" : record->there) << "\n"
            << "  afterwards:  " << (remove ? "nothing" : record->here) << "\n";
  if (!remove && ref.starts_with("refs/heads/")) {
    std::vector<std::string> published;
    for (const auto& item : forecast.refs) if (!item.there.empty()) published.push_back(item.there);
    if (const auto more = ckgit::previewMirrorObject(options.paths, project, record->here, published); more.commits != 0) {
      std::cout << "This publishes commits that no mirrored branch or tag has there yet:\n";
      printCommits(more);
    }
  }
  if (!record->there.empty())
    std::cout << "Commits that only the destination has may be lost there. If it changes before the push, nothing happens.\n";
  if (options.dry_run) {
    std::cout << "Dry run; nothing changed.\n";
    return 0;
  }
  if (!confirmed(options, remove ? "Delete it there?" : "Overwrite it there?")) return 0;
  ckgit::MirrorRequest order;
  order.replace = ckgit::MirrorRequest::Replace{ref, record->there, remove ? std::string() : record->here};
  return sendOrder(options, project, std::move(order));
}

int key(const Options& options) {
  const auto project = projectOf(options, 1, "key PROJECT [--new]");
  static_cast<void>(requireMirror(options, project));
  if (options.new_key) {
    std::cout << "A new key replaces the present one, which stops working at once. The mirror pauses until the new key\n"
                 "is added at the destination and you run `ckgit-admin mirror push " << project << "`.\n";
    if (!confirmed(options, "Make a new key?")) return 0;
    ckgit::renewMirrorKey(options.paths, project);
    noteEvent(options, "mirror-changed", project);
    std::cout << "Remove the old deploy key at the destination.\n\n";
  }
  printKeyInstructions(options, project);
  return 0;
}

int hostKey(const Options& options) {
  const auto project = projectOf(options, 1, "host-key PROJECT [--host-fingerprint SHA256:...]");
  const auto config = requireMirror(options, project);
  const auto address = ckgit::parseMirrorAddress(config.address);
  const auto stored = ckgit::storedMirrorHostKeyFingerprint(options.paths.state_root, project);
  std::cout << "Confirmed before:  " << (stored.empty() ? "none" : stored) << "\n";
  if (!options.host_fingerprint) {
    for (const auto& offered : ckgit::scanMirrorHostKeys(address)) {
      if (offered.fingerprint != stored) continue;
      std::cout << address.host << " still offers this key; there is nothing to change.\n";
      return 0;
    }
  }
  const auto confirmed_key = confirmHostKey(options, address);
  if (!confirmed_key) return 1;
  ckgit::replaceMirrorKnownHosts(options.paths, config, *confirmed_key);
  noteEvent(options, "mirror-changed", project);
  if (config.started) ckgit::orderMirrorWork(options.paths.state_root, project);
  std::cout << "Stored the host key of " << address.host << ".\n";
  return 0;
}

int remove(const Options& options) {
  if (options.positional.size() != 1 || !ckgit::isValidProjectName(options.positional.front()))
    throw UsageError("usage: ckgit-admin mirror remove PROJECT");
  const auto& project = options.positional.front();
  // Damaged records must not keep a mirror alive.
  const auto mirror = ckgit::loadMirrorOverview(options.paths.state_root, project);
  if (!mirror) {
    if (ckgit::removeMirror(options.paths, project)) { std::cout << "Removed what was left of a mirror of " << project << ".\n"; return 0; }
    throw std::runtime_error("the project " + project + " has no mirror");
  }
  const std::string destination = mirror->destination.empty() ? "its destination" : mirror->destination;
  std::cout << "End the mirror of " << project << " to " << destination << ". Its key is deleted here.\n"
            << "What was pushed stays at the destination.\n";
  if (!confirmed(options, "End the mirror?")) return 0;
  static_cast<void>(ckgit::removeMirror(options.paths, project));
  noteEvent(options, "mirror-removed", project);
  std::cout << "Ended the mirror of " << project << ". Now remove its deploy key at the destination as well:\n"
               "until then a copy of the key, for example in an old disk image, could still write there.\n";
  return 0;
}

int show(const Options& options, bool details) {
  if (options.positional.size() > (details ? 1U : 0U)) throw UsageError("usage: ckgit-admin mirror " + std::string(details ? "status [PROJECT] [--json]" : "list [--json]"));
  std::vector<ckgit::MirrorOverview> mirrors;
  if (!options.positional.empty()) {
    const auto project = projectOf(options, 1, "status [PROJECT] [--json]");
    auto mirror = ckgit::loadMirrorOverview(options.paths.state_root, project);
    if (!mirror && !options.json) { std::cout << "The project " << project << " has no mirror.\n"; return 0; }
    if (mirror) mirrors.push_back(std::move(*mirror));
  } else {
    for (const auto& project : ckgit::listMirrors(options.paths.state_root)) {
      if (auto mirror = ckgit::loadMirrorOverview(options.paths.state_root, project)) mirrors.push_back(std::move(*mirror));
    }
  }
  if (options.json) std::cout << ckgit::renderMirrorsJson(mirrors);
  else if (!details || mirrors.empty()) std::cout << ckgit::renderMirrorListText(mirrors);
  else for (std::size_t index = 0; index < mirrors.size(); ++index) std::cout << (index == 0 ? "" : "\n") << ckgit::renderMirrorStatusText(mirrors[index]);
  return 0;
}

}  // namespace

int mirrorCommand(int argc, char* argv[]) {
  const std::string action = argc >= 3 ? argv[2] : "";
  if (!allowedOptions().contains(action)) {
    if (!action.empty()) std::cerr << "ckgit-admin: unknown mirror command: " << action << "\n";
    usage(std::cerr);
    return kUsage;
  }
  try {
    const auto options = parseOptions(argc, argv, action);
    if (action == "add") return add(options);
    if (action == "change") return change(options);
    if (action == "push") return push(options);
    if (action == "overwrite" || action == "delete") return replaceRef(options, action == "delete");
    if (action == "key") return key(options);
    if (action == "host-key") return hostKey(options);
    if (action == "remove") return remove(options);
    return show(options, action == "status");
  } catch (const UsageError& error) {
    std::cerr << "ckgit-admin: " << error.what() << "\n";
    return kUsage;
  } catch (const std::invalid_argument& error) {
    std::cerr << "ckgit-admin: " << error.what() << "\n";
    return kUsage;
  } catch (const ckgit::MirrorTransportError& error) {
    std::cerr << "ckgit-admin: the destination did not answer as expected: " << error.what() << "\n";
    return 1;
  }
}
