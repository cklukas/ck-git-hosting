// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace. `ckgit link`: pairs a clone
// that came from somewhere else with a project already on the server.

// Whether one of the server's commits shares history with one of the local
// branches or tags.
bool sharesHistory(const std::filesystem::path& path, const std::set<std::string>& server_tips,
                   const std::vector<ckgit::RefTip>& local) {
  constexpr std::size_t kTipsPerProcess = 200;
  std::set<std::string> local_tips;
  for (const auto& ref : local) local_tips.insert(ref.object_id);
  for (const auto& tip : server_tips) {
    if (local_tips.contains(tip)) return true;
    for (auto next = local_tips.begin(); next != local_tips.end();) {
      // The common ancestors of one commit and a merge of all the others.
      std::vector<std::string> arguments{"merge-base", tip};
      for (std::size_t count = 0; count < kTipsPerProcess && next != local_tips.end(); ++count) arguments.push_back(*next++);
      const auto result = inspectGit(path, arguments);
      if (result.exit_code == 0 && !result.timed_out) return true;
      if (result.exit_code != 1 || result.timed_out) {
        throw std::runtime_error("could not compare the two histories (" +
                                 describeProcessFailure(result, kInspectionTimeout) + ")");
      }
    }
  }
  return false;
}

// Downloads the server's branches under a private name while it is not known
// whether they belong here, and removes those names again whatever happens.
class CandidateHistory {
 public:
  CandidateHistory(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const std::string& project,
                   const std::vector<ckgit::RefTip>& server_branches)
      : path_(audit.path) {
    std::vector<IncomingRef> refs;
    for (const auto& ref : server_branches) {
      const auto name = "refs/ckgit/link/" + ref.name.substr(11);
      names_.push_back(name);
      refs.push_back({ref.name, name, ref.object_id, {}});
    }
    try {
      fetchRefs(audit, config, project, refs);
    } catch (...) {
      remove();
      throw;
    }
  }
  ~CandidateHistory() { remove(); }
  CandidateHistory(const CandidateHistory&) = delete;
  CandidateHistory& operator=(const CandidateHistory&) = delete;

 private:
  void remove() noexcept {
    try {
      for (const auto& name : names_) static_cast<void>(inspectGit(path_, {"update-ref", "--no-deref", "-d", name}));
    } catch (const std::exception&) {
      // Left-over names below refs/ckgit/link are replaced by the next link.
    }
  }
  std::filesystem::path path_;
  std::vector<std::string> names_;
};

int linkCommand(const std::vector<std::string>& arguments) {
  std::optional<std::filesystem::path> config_path;
  std::vector<std::string> positional;
  bool replace_checkout = false;
  bool dry_run = false;
  bool positional_only = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto& argument = arguments[index];
    if (!positional_only && argument == "--") positional_only = true;
    else if (!positional_only && argument == "--config" && index + 1 < arguments.size()) {
      config_path = ckgit::pathFromUtf8(arguments[++index]);
    } else if (!positional_only && argument == "--replace-checkout") replace_checkout = true;
    else if (!positional_only && argument == "--dry-run") dry_run = true;
    else positional.push_back(argument);
  }
  if (positional.empty() || positional.size() > 2 || !ckgit::isValidProjectName(positional.front())) {
    std::cerr << "ckgit: usage: ckgit link [--config PATH] [--replace-checkout] [--dry-run] NAME [REPOSITORY]\n";
    return kUsage;
  }
  const auto& project = positional.front();
  const auto config = loadConfiguredClient(resolveConfigPath(config_path));
  std::optional<ckgit::SyncLock> lock;
  if (!dry_run) {
    lock = acquireSyncLock(config, "link");
    if (!lock.has_value()) return kBusy;
  }
  const HistoryInspection inspection;
  const ServerAttempt attempt;
  auto audit = ckgit::inspectRepository(positional.size() == 2 ? ckgit::pathFromUtf8(positional[1]) : std::filesystem::path("."),
                                        config.remote_name);
  const auto shown_path = ckgit::pathToUtf8(audit.path);
  bool invalid = false;
  const auto paired = pairedProjectForAudit(audit, config, &invalid);
  if (invalid) {
    std::cerr << "ckgit: " << shown_path << " already has a remote named " << config.remote_name
              << " that leads elsewhere; rename or remove it first (git remote rename " << config.remote_name
              << " NEW), nothing was changed\n";
    return 1;
  }
  if (paired.has_value() && *paired != project) {
    std::cerr << "ckgit: " << shown_path << " is already linked with " << *paired << "; nothing was changed\n";
    return 1;
  }
  const auto server = serverStateOrWarn(config);
  std::vector<ckgit::RefTip> refs;
  try {
    refs = projectRefs(config, project, &server);
  } catch (const ControlReplyError& error) {
    if (error.code() == "noproject" || !fetchPublishedProjects(config).contains(project)) {
      std::cerr << "ckgit: there is no project " << project << " on " << config.server
                << "; ckgit publish --name " << project << " creates it from this folder\n";
      return 1;
    }
    throw;
  }
  std::vector<ckgit::RefTip> branches;
  std::set<std::string> tips;
  for (const auto& ref : refs) {
    if (ref.name.rfind("refs/heads/", 0) != 0) continue;
    branches.push_back(ref);
    tips.insert(ref.object_id);
  }

  // Two projects with nothing in common must never be paired: every later
  // sync and update would treat them as one.
  const auto local = localRefTips(audit);
  const SharedConnection connection(config, 3);
  std::optional<CandidateHistory> candidate;
  if (paired.has_value()) {
    std::cout << shown_path << " is already linked with " << project << ".\n";
  } else if (!tips.empty() && !local.empty()) {
    bool related = sharesHistory(audit.path, presentCommits(audit.path, tips), local);
    if (!related && dry_run) {
      std::cout << "Would download the branches of " << project << " to compare the histories; "
                << "unrelated ones are refused. Nothing was changed.\n";
      return 0;
    }
    if (!related) {
      candidate.emplace(audit, config, project, branches);
      related = sharesHistory(audit.path, tips, local);
    }
    if (!related) {
      std::cerr << "ckgit: " << shown_path << " and " << project << " on " << config.server
                << " have no commit in common; nothing was linked. "
                << (audit.shallow ? "This is a shallow clone: complete it with git fetch --unshallow and try again"
                                  : "To publish this folder as a new project: ckgit publish --name NAME")
                << "\n";
      return 1;
    }
  }
  const auto conflict = mainCheckoutConflict(config, project, audit, replace_checkout, server.registered);
  if (dry_run) {
    std::cout << "Would " << (paired.has_value() ? "keep" : "add") << " remote " << config.remote_name << " "
              << ckgit::hostedRepositoryUrl(config.server, project) << " in " << shown_path << "\n"
              << (conflict.has_value() ? "Would leave the main checkout of this device as it is.\n"
                                       : "Would make it the main checkout of this device.\n")
              << "Preview only; nothing changed.\n";
    return 0;
  }
  if (!paired.has_value()) {
    const auto added = ckgit::runProcess({"git", "-C", shown_path, "remote", "add", config.remote_name,
                                          ckgit::hostedRepositoryUrl(config.server, project)});
    if (added.exit_code != 0 || added.timed_out) {
      std::cerr << "ckgit: could not add the remote " << config.remote_name << " ("
                << describeProcessFailure(added, std::chrono::seconds(5)) << ")\n";
      return 1;
    }
    std::cout << "Linked " << shown_path << " with " << project << " on " << config.server << " (remote "
              << config.remote_name << ").\n";
  }
  // What was downloaded for the comparison becomes the ordinary view of the
  // server's branches.
  std::vector<IncomingRef> tracking;
  bool attention = false;
  for (const auto& ref : branches) {
    const auto branch = ref.name.substr(11);
    const auto destination = "refs/remotes/" + config.remote_name + "/" + branch;
    if (isSymbolicDestination(audit, destination)) {
      std::cerr << "ckgit: " << symbolicDestinationText(destination) << "\n";
      attention = true;
      continue;
    }
    const auto* known = trackingTip(audit, config.remote_name, branch);
    if (known == nullptr || *known != ref.object_id) tracking.push_back({ref.name, destination, ref.object_id, {}});
  }
  if (!tracking.empty()) fetchRefs(audit, config, project, tracking);
  audit = ckgit::inspectDiscoveredRepository(audit.path, config.remote_name);

  const auto comparison = compareWithServer(audit, config, refs);
  if (conflict.has_value()) {
    std::cout << "It is a secondary copy: " << *conflict << "\n";
  } else {
    std::string reason;
    if (!recordCheckout(audit, config, project, server, replace_checkout,
                        workReport(audit, comparison.count(RefState::kLocalOnly) + comparison.count(RefState::kAhead) +
                                              planUpload(comparison).held.size()),
                        &reason)) {
      std::cerr << "ckgit: the folder is linked, but it could not be registered: " << reason
                << ". Retry with ckgit register --repo " << shellQuote(shown_path) << "\n";
      return kPartial;
    }
    std::cout << "Registered as the main checkout on this device.\n";
  }
  PairedStatus status;
  status.refs = comparison;
  status.work = audit.work;
  status.work_truncated = audit.changed_entries_truncated;
  const auto differences = summarizeDifferences(status);
  std::cout << "Compared with the server: " << (differences.empty() ? "everything is on both sides" : differences) << ".\n"
            << "Nothing was uploaded or merged. ckgit sync uploads, ckgit update downloads.\n";
  return attention ? kPartial : 0;
}
