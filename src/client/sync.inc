// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace. `ckgit sync`: uploads what
// each checkout has and the server lacks. The preview, its JSON form, and the
// upload itself all follow one plan.

ckgit::CheckoutWorkReport workReport(const ckgit::RepositoryAudit& audit, std::size_t unpublished) {
  const auto bounded = [](std::size_t count) { return static_cast<std::uint32_t>(std::min<std::size_t>(count, 999999)); };
  ckgit::CheckoutWorkReport report;
  report.changed = bounded(audit.work.changed);
  report.untracked = bounded(audit.work.untracked);
  report.stashes = bounded(audit.work.stashes);
  report.unpublished = bounded(unpublished);
  report.detached_commits = bounded(audit.work.detached_commits);
  report.operation = !audit.work.operation.empty();
  return report;
}

// Tells the server which folder this project is uploaded from and what stays
// behind in it, and remembers the folder privately. An older server only knows
// the registration itself.
bool recordCheckout(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const std::string& project,
                    const ServerState& server, bool replace, const ckgit::CheckoutWorkReport& work,
                    std::string* failure_reason) {
  if (!server.accepts_reports || replace) {
    if (!registerRemoteCheckout(audit, config, project, failure_reason, replace)) return false;
    if (!server.accepts_reports) return true;
  }
  try {
    static_cast<void>(checkedControlReply(config, "report-checkout",
                                          {project, ckgit::encodeCheckoutPath(reportedPathForRegistration(audit, config)),
                                           ckgit::encodeCheckoutWork(work)},
                                          "report this checkout"));
    rememberMainCheckout(config, project, audit.path);
    return true;
  } catch (const ControlReplyError& error) {
    *failure_reason = error.code() == "conflict" ? registrationConflictText(project) : error.what();
  } catch (const std::exception& error) {
    *failure_reason = error.what();
  }
  return false;
}

// Whether the server's record of this checkout is missing, wrong, or old. An
// unchanged one is refreshed once a day, so that "last seen" stays useful
// without a request for every project on every run.
bool recordOutdated(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const std::string& project,
                    const ServerState& server, const ckgit::CheckoutWorkReport& work) {
  constexpr std::uint64_t kRefreshAfterSeconds = 24 * 60 * 60;
  const auto known = server.hosted.find(project);
  if (!server.accepts_reports || known == server.hosted.end()) return true;
  const auto& record = known->second;
  if (record.reported_path != reportedPathForRegistration(audit, config) || record.work != work) return true;
  if (server.epoch_seconds >= record.last_seen_epoch_seconds &&
      server.epoch_seconds - record.last_seen_epoch_seconds >= kRefreshAfterSeconds) {
    return true;
  }
  const auto local = ckgit::loadCanonicalCheckouts(canonicalSelectionPath(config));
  const auto selected = local.find(project);
  return selected == local.end() || !samePath(selected->second, audit.path);
}

struct SyncOptions {
  bool dry_run{false};
  bool replace_checkout{false};
  bool verbose{false};
  bool json{false};
};

enum class Preflight { kNotNeeded, kOk, kRejected };

// One checkout's upload: planned first, then either previewed or carried out.
struct SyncItem {
  std::string name;
  std::filesystem::path path;
  std::string state;
  PairedStatus status;
  std::optional<ckgit::RepositoryAudit> audit;
  UploadPlan plan;
  Preflight preflight{Preflight::kNotNeeded};
  std::string problem;  // why nothing of this checkout can be uploaded
  int exit_code{0};
};

SyncItem unavailableItem(const std::string& name, const std::filesystem::path& path, const char* state,
                         const std::string& problem) {
  SyncItem item;
  item.name = name;
  item.path = path;
  item.state = state;
  item.problem = problem;
  item.exit_code = kPartial;
  return item;
}

SyncItem planSync(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const std::string& fallback_name,
                  const ServerState& server, const SyncOptions& options) {
  SyncItem item;
  item.path = audit.path;
  item.audit = audit;
  item.status = collectPairedStatus(audit, config, &server);
  item.name = item.status.project.empty() ? fallback_name : item.status.project;
  item.state = pairedStateName(item.status.state);
  if (item.status.project.empty()) {
    item.problem = item.status.attention ? "configured remote has an unrecognized or ambiguous URL"
                                         : "sync requires an exactly matched configured remote";
    item.exit_code = 1;
    return item;
  }
  if (item.status.state == PairedStatus::State::kProblem) {
    item.problem = "could not prepare upload plan: " + item.status.problem;
    item.exit_code = kPartial;
    return item;
  }
  item.plan = planUpload(item.status.refs);
  const auto conflict = mainCheckoutConflict(config, item.name, audit, options.replace_checkout, server.registered);
  if (conflict.has_value()) {
    item.problem = *conflict;
    item.exit_code = 1;
  } else if (const auto redirected = uploadRedirected(audit, config, item.name);
             redirected.has_value() && !item.plan.nothingToPush()) {
    item.problem = "nothing was uploaded: " + *redirected;
    item.exit_code = kPartial;
  } else if (!item.plan.held.empty()) {
    item.exit_code = kPartial;
  }
  return item;
}

// Asks Git and the server, without changing anything, whether the planned
// upload would be accepted.
void checkUpload(SyncItem* item, const ckgit::ClientConfig& config) {
  if (!item->problem.empty() || item->plan.nothingToPush()) return;
  const auto result = runTransfer(config, PushCommand(config, *item->audit, item->name, true, item->plan).arguments(),
                                  serverGitOptions(item->audit->ssh_command_configured));
  if (result.exit_code == 0 && !result.timed_out && !result.output_truncated) {
    item->preflight = Preflight::kOk;
    return;
  }
  item->preflight = Preflight::kRejected;
  item->problem = "Git preflight rejected the upload (" + describeProcessFailure(result, kTransferTimeout) + ")";
  item->exit_code = kPartial;
}

void printHeldBack(const SyncItem& item, const std::string& remote_name) {
  for (const auto& ref : item.plan.held) {
    std::cerr << "ckgit: " << item.name << ": " << (ref.isBranch() ? "branch " : "tag ") << ref.shortName()
              << " was not uploaded: " << describeRef(ref) << "; " << adviceFor(ref, remote_name) << "\n";
  }
}

void previewSync(const SyncItem& item, const ckgit::ClientConfig& config, const ServerState& server,
                 const SyncOptions& options) {
  if (item.audit.has_value() && !item.status.project.empty() && item.status.state != PairedStatus::State::kProblem) {
    printTransferPlan(config, *item.audit, item.name, item.plan, false, {}, options.replace_checkout, options.verbose,
                      server.registered);
  }
  if (!item.problem.empty()) {
    std::cerr << "ckgit: " << ckgit::pathToUtf8(item.path) << ": " << item.problem << "\n";
    return;
  }
  if (!item.plan.nothingToPush()) {
    for (const auto& warning : submoduleWarnings(config, *item.audit)) std::cout << "  " << warning << "\n";
  }
  std::cout << (item.preflight == Preflight::kOk
                    ? "  Git preflight: ref updates permitted without force; server hooks run on upload.\n"
                    : "  Git preflight: not needed; there is nothing to upload.\n")
            << "Preview only for " << ckgit::pathToUtf8(item.path) << "; no refs or checkout management changed.\n";
}

// "2 branches and 1 tag (main, topic, v2)"
std::string describeUpload(const UploadPlan& plan, bool verbose) {
  std::vector<std::string> names;
  std::size_t branches = 0;
  std::size_t tags = 0;
  for (const auto* group : {&plan.updated_refs, &plan.new_refs}) {
    for (const auto& name : *group) {
      const bool branch = name.rfind("refs/heads/", 0) == 0;
      ++(branch ? branches : tags);
      names.push_back(name.substr(branch ? 11 : 10));
    }
  }
  std::string text = branches != 0 ? counted(branches, "branch", "branches") : std::string{};
  if (tags != 0) text += (text.empty() ? "" : " and ") + counted(tags, "tag");
  return text + " (" + describeRefList(names, verbose) + ")";
}

void uploadSync(SyncItem* item, const ckgit::ClientConfig& config, const ServerState& server, const SyncOptions& options) {
  if (!item->problem.empty()) {
    std::cerr << "ckgit: " << ckgit::pathToUtf8(item->path) << ": " << item->problem << "\n";
    return;
  }
  const auto& audit = *item->audit;
  const auto fail = [&](const std::string& text) {
    std::cerr << "ckgit: " << ckgit::pathToUtf8(item->path) << ": " << text << "\n";
    item->problem = text;
    item->exit_code = kPartial;
  };
  const auto left_behind = item->plan.held.size();
  const auto after = workReport(audit, left_behind);
  std::string reason;
  if (item->plan.nothingToPush()) {
    if ((options.replace_checkout || recordOutdated(audit, config, item->name, server, after)) &&
        !recordCheckout(audit, config, item->name, server, options.replace_checkout, after, &reason)) {
      fail("checkout registration failed; there was nothing to upload: " + reason);
      return;
    }
    std::cout << "Synced " << ckgit::pathToUtf8(item->path) << ": nothing to upload"
              << (item->plan.behind.empty() ? "" : "; the server has newer commits, ckgit update downloads them") << "\n";
    printHeldBack(*item, config.remote_name);
    return;
  }
  // The record names the source of what the server is about to receive, so it
  // comes first; without it nothing is uploaded. It counts the upload as still
  // missing, which stays true if the upload fails or is interrupted.
  const auto before = workReport(audit, left_behind + item->plan.new_refs.size() + item->plan.updated_refs.size());
  if (!recordCheckout(audit, config, item->name, server, options.replace_checkout, before, &reason)) {
    fail("checkout registration failed; no refs were pushed: " + reason);
    return;
  }
  const auto result = runTransfer(config, PushCommand(config, audit, item->name, false, item->plan).arguments(),
                                  transferOptions(audit.ssh_command_configured));
  if (result.exit_code != 0 || result.timed_out) {
    fail("upload failed (" + describeProcessFailure(result, kTransferTimeout) + "); no force push was attempted");
    return;
  }
  // Should this fail, the next sync sees the difference and tries again.
  if (server.accepts_reports) static_cast<void>(recordCheckout(audit, config, item->name, server, false, after, &reason));
  std::cout << "Synced " << ckgit::pathToUtf8(item->path) << ": uploaded " << describeUpload(item->plan, options.verbose)
            << "\n";
  for (const auto& warning : submoduleWarnings(config, audit)) std::cout << "  " << warning << "\n";
  printHeldBack(*item, config.remote_name);
}

void printSyncJson(const std::vector<SyncItem>& items, const char* scope, const ckgit::ClientConfig& config, bool partial) {
  const auto names = [](const std::vector<std::string>& refs) {
    std::string text = "[";
    for (std::size_t index = 0; index < refs.size(); ++index) {
      text += (index == 0 ? "\"" : ",\"") + jsonEscape(refs[index]) + "\"";
    }
    return text + "]";
  };
  std::cout << "{\"schema_version\":1,\"dry_run\":true,\"scope\":\"" << scope << "\",\"server\":\""
            << jsonEscape(config.server) << "\",\"partial\":" << (partial ? "true" : "false") << ",\"projects\":[";
  for (std::size_t index = 0; index < items.size(); ++index) {
    const auto& item = items[index];
    auto status = item.status;
    status.problem = item.problem;
    auto push = item.plan.updated_refs;
    push.insert(push.end(), item.plan.new_refs.begin(), item.plan.new_refs.end());
    std::vector<std::string> held;
    for (const auto& ref : item.plan.held) held.push_back(ref.name);
    std::cout << (index == 0 ? "" : ",") << "{\"project\":\"" << jsonEscape(item.name) << "\",\"path\":\""
              << jsonEscape(ckgit::pathToUtf8(item.path)) << "\",\"state\":\"" << item.state
              << "\",\"ready\":" << (item.exit_code == 0 ? "true" : "false") << "," << statusDetailsJson(status)
              << ",\"push\":" << names(push) << ",\"held_back\":" << names(held) << ",\"preflight\":\""
              << (item.preflight == Preflight::kOk         ? "ok"
                  : item.preflight == Preflight::kRejected ? "rejected"
                                                           : "not-needed")
              << "\"}";
  }
  std::cout << "]}\n";
}

int syncCommand(const std::vector<std::string>& arguments) {
  std::optional<std::filesystem::path> config_path;
  std::optional<std::filesystem::path> repository_path;
  SyncOptions options;
  bool scan = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if ((arguments[index] == "--config" || arguments[index] == "--repo") && index + 1 < arguments.size()) {
      const std::string value = arguments[++index];
      if (arguments[index - 1] == "--config") {
        config_path = ckgit::pathFromUtf8(value);
      } else {
        repository_path = ckgit::pathFromUtf8(value);
      }
    } else if (arguments[index] == "--dry-run") {
      options.dry_run = true;
    } else if (arguments[index] == "--verbose") {
      options.verbose = true;
    } else if (arguments[index] == "--scan") {
      scan = true;
    } else if (arguments[index] == "--replace-checkout") {
      options.replace_checkout = true;
    } else if (arguments[index] == "--json") {
      options.json = true;
    } else {
      std::cerr << "ckgit: invalid sync option; see ckgit sync --help\n";
      return kUsage;
    }
  }
  if (scan && repository_path.has_value()) {
    std::cerr << "ckgit: --scan and --repo are mutually exclusive\n";
    return kUsage;
  }
  if (options.replace_checkout && !repository_path.has_value()) {
    std::cerr << "ckgit: --replace-checkout needs --repo PATH to name the new main checkout\n";
    return kUsage;
  }
  if (options.json && !options.dry_run) {
    std::cerr << "ckgit: --json on sync requires --dry-run\n";
    return kUsage;
  }
  const auto config = loadConfiguredClient(resolveConfigPath(config_path));
  std::optional<ckgit::SyncLock> lock;
  if (!options.dry_run) {
    lock = acquireSyncLock(config, "sync");
    if (!lock.has_value()) return kBusy;
  }
  const HistoryInspection inspection;
  const ServerAttempt attempt;

  // First decide what every checkout in scope would upload.
  std::vector<SyncItem> items;
  ServerState server;
  bool partial = false;
  if (repository_path.has_value()) {
    ckgit::RepositoryAudit audit;
    try {
      audit = ckgit::inspectRepository(*repository_path, config.remote_name);
    } catch (const std::exception& error) {
      if (!options.json) {
        std::cerr << "ckgit: cannot inspect repository to sync: " << error.what() << "\n";
        return 1;
      }
      items.push_back(unavailableItem(ckgit::pathToUtf8(repository_path->filename()), *repository_path, "unavailable",
                                      error.what()));
    }
    if (items.empty()) {
      if (!options.json) {
        std::cout << "Scope: requested repository on " << config.display_name << " → " << config.server << "\n";
      }
      server = serverStateOrWarn(config);
      items.push_back(planSync(audit, config, ckgit::pathToUtf8(audit.path.filename()), server, options));
    }
  } else if (!scan) {
    const auto inventory = managedInventory(config, InventoryScope{true, std::nullopt});
    if (!options.json) printManagedScope(inventory, config);
    partial = inventory.attention;
    server = inventory.server;
    for (const auto& [project, checkout] : inventory.projects) {
      items.push_back(checkout.audit.has_value()
                          ? planSync(*checkout.audit, config, project, server, options)
                          : unavailableItem(project, checkout.path, "missing", checkout.problem));
    }
  } else {
    if (!options.json) {
      std::cout << "Scope: discovered paired repositories under configured scan roots on " << config.display_name
                << " → " << config.server << "\n";
    }
    const auto discovery = ckgit::discoverWorkingTrees(config.scan_roots, config.exclusions);
    for (const auto& warning : discovery.warnings) {
      std::cerr << "warning: " << warning << "\n";
      partial = true;
    }
    std::vector<ckgit::RepositoryAudit> audits;
    for (const auto& path : discovery.repositories) {
      try {
        audits.push_back(ckgit::inspectDiscoveredRepository(path, config.remote_name));
      } catch (const std::exception& error) {
        std::cerr << "warning: " << ckgit::pathToUtf8(path) << ": " << error.what() << "\n";
        partial = true;
      }
    }
    try {
      server = fetchServerState(config);
    } catch (const std::exception& error) {
      std::cerr << "ckgit: warning: " << error.what() << "\n";
      partial = true;
    }
    auto selections = ckgit::loadCanonicalCheckouts(canonicalSelectionPath(config));
    for (const auto& [project, path] : server.registered) {
      // A legacy absolute registration is the same effective main selected by
      // ordinary sync. Basename records remain unresolved until explicit discovery.
      if (path.is_absolute()) selections.try_emplace(project, path);
    }
    const auto groups = groupPairedCheckouts(audits, config, &partial);
    for (const auto& [project, checkouts] : groups) {
      std::string reason;
      const auto* chosen = chooseAutomaticCheckout(project, checkouts, selections, &reason);
      items.push_back(chosen != nullptr ? planSync(*chosen, config, project, server, options)
                                        : unavailableItem(project, checkouts.front()->path, "duplicate", reason));
    }
  }

  // The reason was printed above; it is the same for every checkout.
  if (!options.json && ServerAttempt::knownFailure() != nullptr) {
    std::cerr << "ckgit: nothing was uploaded; retry when the server is reachable\n";
    return kPartial;
  }

  // Then preview or upload, over one connection when several will be needed.
  std::size_t connections = 0;
  for (const auto& item : items) {
    if (item.problem.empty() && !item.plan.nothingToPush()) connections += options.dry_run ? 1 : 3;
  }
  const SharedConnection connection(config, connections);
  std::size_t succeeded = 0;
  std::size_t unavailable = 0;
  for (auto& item : items) {
    if (!item.audit.has_value()) {
      ++unavailable;
      if (options.json) continue;
      if (item.state == "missing") {
        std::cout << item.name << "\n  main checkout on this device: " << ckgit::pathToUtf8(item.path)
                  << "\n  unavailable: " << item.problem << "\n";
      } else {
        std::cerr << "ckgit: " << item.name << ": " << item.problem << "\n";
      }
      continue;
    }
    try {
      if (options.dry_run) {
        checkUpload(&item, config);
        if (!options.json) previewSync(item, config, server, options);
      } else {
        uploadSync(&item, config, server, options);
      }
    } catch (const std::exception& error) {
      // One project's failure is its own; the others still get their turn.
      item.problem = error.what();
      item.exit_code = kPartial;
      if (!options.json) std::cerr << "ckgit: " << ckgit::pathToUtf8(item.path) << ": " << item.problem << "\n";
    }
    if (item.problem.empty()) ++succeeded;
  }
  for (const auto& item : items) partial = partial || item.exit_code != 0;
  if (options.json) {
    printSyncJson(items, repository_path.has_value() ? "repo" : scan ? "scan" : "managed", config, partial);
    return partial ? kPartial : 0;
  }
  if (repository_path.has_value()) return items.front().exit_code;
  std::cout << (options.dry_run ? "Checked " : "Synced ") << succeeded << " of " << items.size()
            << (scan ? " discovered" : " managed") << " project(s); " << unavailable << " unavailable.\n";
  return partial ? kPartial : 0;
}
