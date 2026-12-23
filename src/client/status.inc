// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace. `ckgit status` and
// `ckgit branches`: what exists only on this device, and how every branch and
// tag compares with the paired server.

// One checkout's place in `ckgit status`. The states are ordered by urgency,
// and a checkout has the most urgent one that applies. A state needs attention
// when neither `ckgit sync` nor `ckgit update` settles it.
struct PairedStatus {
  enum class State {
    kInSync,       // every local branch and tag is on the server, nothing else is only here
    kBehind,       // the server has newer commits; an update fast-forwards
    kUnpublished,  // commits, branches, or tags a sync will upload
    kUncommitted,  // work no upload can carry: uncommitted, stashed, detached, unfinished
    kDiffers,      // a branch diverged or a tag differs
    kUnpaired,
    kProblem,
  };
  std::filesystem::path path;
  std::string project;  // empty when the checkout is not paired with one project
  std::string remote_url;
  State state{State::kProblem};
  RefComparison refs;
  ckgit::CheckoutWork work;
  bool work_truncated{false};
  std::string problem;  // why the refs could not be compared, or an upload is blocked
  bool unreachable{false};  // because the server could not be reached at all
  bool attention{false};
};

const char* pairedStateName(PairedStatus::State state) {
  switch (state) {
    case PairedStatus::State::kInSync: return "in-sync";
    case PairedStatus::State::kBehind: return "behind";
    case PairedStatus::State::kUnpublished: return "unpublished";
    case PairedStatus::State::kUncommitted: return "uncommitted";
    case PairedStatus::State::kDiffers: return "differs";
    case PairedStatus::State::kUnpaired: return "unpaired";
    case PairedStatus::State::kProblem: return "unavailable";
  }
  return "unavailable";
}

bool hasLocalWork(const ckgit::CheckoutWork& work) {
  return work.changed != 0 || work.untracked != 0 || work.stashes != 0 || work.detached_commits != 0 ||
         !work.operation.empty();
}

// "3 changed, 1 untracked, 2 stashes, a rebase in progress"; empty for none.
std::string describeWork(const ckgit::CheckoutWork& work, bool truncated) {
  std::string text;
  const auto add = [&](const std::string& part) { text += (text.empty() ? "" : ", ") + part; };
  const std::string at_least = truncated ? "at least " : "";
  if (!work.operation.empty()) add(ckgit::describeOperation(work.operation) + " in progress");
  if (work.changed != 0) {
    add(at_least + std::to_string(work.changed) + " changed" +
        (work.conflicted == 0 ? "" : " (" + std::to_string(work.conflicted) + " in conflict)"));
  }
  if (work.untracked != 0) add(at_least + std::to_string(work.untracked) + " untracked");
  if (work.stashes != 0) add(counted(work.stashes, "stash", "stashes"));
  if (work.detached_commits != 0) add(counted(work.detached_commits, "commit") + " on no branch");
  return text;
}

PairedStatus::State pairedState(const RefComparison& refs, const ckgit::CheckoutWork& work) {
  if (refs.needsDecision()) return PairedStatus::State::kDiffers;
  if (hasLocalWork(work)) return PairedStatus::State::kUncommitted;
  if (refs.any(RefState::kAhead) || refs.any(RefState::kLocalOnly)) return PairedStatus::State::kUnpublished;
  if (refs.any(RefState::kBehind) || refs.any(RefState::kServerNewer)) return PairedStatus::State::kBehind;
  return PairedStatus::State::kInSync;
}

PairedStatus collectPairedStatus(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config,
                                 const ServerState* server) {
  PairedStatus status;
  status.path = audit.path;
  status.work = audit.work;
  status.work_truncated = audit.changed_entries_truncated;
  std::map<std::string, std::string> projects;
  bool configured_remote_seen = false;
  for (const auto& remote : audit.remotes) {
    if (remote.remote_name != config.remote_name) {
      continue;
    }
    configured_remote_seen = true;
    const auto project = ckgit::projectForConfiguredServerRemote(remote, config);
    if (project.has_value()) {
      projects.emplace(*project, remote.display_url);
    }
  }
  if (projects.size() != 1) {
    status.state = PairedStatus::State::kUnpaired;
    status.problem = projects.size() > 1      ? "ambiguous configured remote URLs"
                     : configured_remote_seen ? "configured remote does not match paired server"
                                              : "not configured";
    status.attention = configured_remote_seen;
    return status;
  }

  std::tie(status.project, status.remote_url) = *projects.begin();
  try {
    status.refs = compareWithServer(audit, config, projectRefs(config, status.project, server));
    status.state = pairedState(status.refs, status.work);
    status.attention = status.state == PairedStatus::State::kDiffers || status.state == PairedStatus::State::kUncommitted;
    if (status.refs.any(RefState::kAhead) || status.refs.any(RefState::kLocalOnly)) {
      if (const auto redirected = uploadRedirected(audit, config, status.project)) {
        status.problem = *redirected;
        status.attention = true;
      }
    }
  } catch (const std::exception& error) {
    status.state = PairedStatus::State::kProblem;
    status.problem = error.what();
    status.unreachable = dynamic_cast<const ServerUnreachableError*>(&error) != nullptr;
    status.attention = true;
  }
  return status;
}

// The short form of all differences for one table cell: what needs a decision
// first, then work only here, then what sync and update will move.
std::string summarizeDifferences(const PairedStatus& status) {
  std::string text;
  const auto add = [&](const std::string& part) {
    if (!part.empty()) text += (text.empty() ? "" : ", ") + part;
  };
  // Up to two branches by name; more only by number.
  const auto named = [&](RefState state, bool decision, const std::string& many) {
    std::vector<const ComparedRef*> found;
    for (const auto& ref : status.refs.refs) {
      if (ref.state == state && ref.needsDecision() == decision) found.push_back(&ref);
    }
    if (found.size() > 2) {
      add(std::to_string(found.size()) + " " + many);
      return;
    }
    for (const auto* ref : found) {
      if (state == RefState::kTagDiffers) {
        add("tag " + ref->shortName() + " differs");
      } else if (state == RefState::kServerNewer) {
        add(ref->shortName() +
            (ref->never_fetched ? " differs from the server, not fetched yet"
                                : " has newer commits on the server" +
                                      (decision ? " and " + std::to_string(ref->ahead) + " only here" : std::string{})));
      } else {
        add(ref->shortName() + " " + describeRef(*ref));
      }
    }
  };
  named(RefState::kDiverged, true, "branches diverged");
  named(RefState::kServerNewer, true, "branches changed here and on the server");
  named(RefState::kTagDiffers, true, "tags differ");
  add(describeWork(status.work, status.work_truncated));
  named(RefState::kAhead, false, "branches ahead");
  std::size_t new_branches = 0;
  std::size_t new_tags = 0;
  for (const auto& ref : status.refs.refs) {
    if (ref.state == RefState::kLocalOnly) ++(ref.isBranch() ? new_branches : new_tags);
  }
  if (new_branches != 0) add(counted(new_branches, "branch", "branches") + " only here");
  if (new_tags != 0) add(counted(new_tags, "tag") + " only here");
  named(RefState::kBehind, false, "branches behind");
  named(RefState::kServerNewer, false, "branches with newer commits on the server");
  return text;
}

// The detailed form: one block per checkout (--repo, and --verbose).
void printPairedStatusBlock(const PairedStatus& status, bool verbose) {
  std::cout << ckgit::pathToUtf8(status.path) << "\n";
  const auto work = describeWork(status.work, status.work_truncated);
  if (status.project.empty() || status.state == PairedStatus::State::kProblem) {
    std::cout << "  pairing: " << status.problem << "\n";
    if (!work.empty()) std::cout << "  only on this device: " << work << "\n";
    return;
  }
  const auto& refs = status.refs;
  std::cout << "  project: " << status.project << "\n"
            << "  paired remote: " << status.remote_url << "\n"
            << "  state: " << pairedStateName(status.state) << (status.attention ? " (needs attention)" : "") << "\n"
            << "  refs: " << refs.count(RefState::kEqual) << " equal, " << refs.count(RefState::kLocalOnly)
            << " local-only, " << refs.count(RefState::kServerOnly) << " server-only, " << refs.mismatched()
            << " mismatched\n"
            << "  working tree: " << (work.empty() ? "clean" : work) << "\n";
  if (!status.problem.empty()) std::cout << "  upload blocked: " << status.problem << "\n";
  std::size_t shown = 0;
  std::size_t omitted = 0;
  for (const auto& ref : refs.refs) {
    if (ref.state == RefState::kEqual || (ref.state == RefState::kServerOnly && !verbose)) continue;
    if (!verbose && shown == 12) {
      ++omitted;
      continue;
    }
    ++shown;
    std::cout << "  " << (ref.isBranch() ? "branch " : "tag ") << ref.shortName() << ": ";
    if (ref.state == RefState::kTagDiffers) {
      std::cout << "differs (" << ref.local_object_id.substr(0, 12) << " here, " << ref.server_object_id.substr(0, 12)
                << " on the server)";
    } else {
      std::cout << describeRef(ref);
    }
    std::cout << "\n";
  }
  if (omitted != 0) std::cout << "  " << omitted << " more; --verbose to show all\n";
}

// One row of the compact table: a project (or, for an unpaired checkout,
// its folder name), its state, what differs, and the checkout.
struct StatusTableRow {
  std::string name;
  PairedStatus::State kind{PairedStatus::State::kProblem};
  std::string state;
  std::string details;
  std::string checkout;
  bool attention{false};
};

StatusTableRow statusTableRow(const PairedStatus& status, const std::string& fallback_name) {
  StatusTableRow row;
  row.name = status.project.empty() ? fallback_name : status.project;
  row.kind = status.state;
  row.checkout = ckgit::pathToUtf8(status.path);
  row.attention = status.attention;
  switch (status.state) {
    case PairedStatus::State::kInSync: row.state = "✓ in sync"; break;
    case PairedStatus::State::kBehind: row.state = "↓ behind"; break;
    case PairedStatus::State::kUnpublished: row.state = "↑ unpublished"; break;
    case PairedStatus::State::kUncommitted: row.state = "! uncommitted"; break;
    case PairedStatus::State::kDiffers: row.state = "! differs"; break;
    case PairedStatus::State::kUnpaired: row.state = status.attention ? "! unpaired" : "- unpaired"; break;
    case PairedStatus::State::kProblem: row.state = "! unavailable"; break;
  }
  row.details = summarizeDifferences(status);
  if (status.state == PairedStatus::State::kUnpaired || status.state == PairedStatus::State::kProblem) {
    // The reason was printed once above the table; it is the same for all.
    row.details = (status.unreachable ? "server not reachable" : status.problem) +
                  (row.details.empty() ? "" : "; " + row.details);
  } else if (!status.problem.empty()) {
    row.details += ", uploads go to another address";
  }
  if (row.details.empty()) row.details = "-";
  return row;
}

// Display width of UTF-8 text, counting code points (the table's marks are
// single-width).
std::size_t displayWidth(const std::string& text) {
  return static_cast<std::size_t>(std::count_if(text.begin(), text.end(), [](char character) {
    return (static_cast<unsigned char>(character) & 0xc0) != 0x80;
  }));
}

// `text` followed by spaces up to `width`, plus a two-space column gap.
std::string paddedTo(const std::string& text, std::size_t width) {
  const std::size_t shown = displayWidth(text);
  return text + std::string((shown >= width ? 0 : width - shown) + 2, ' ');
}

// The compact form: one line per project, attention rows emphasized on a
// terminal, then a one-line summary and what to run next.
void printStatusTable(const std::vector<StatusTableRow>& rows) {
  if (rows.empty()) return;
  std::size_t name_width = 7;  // "PROJECT"
  std::size_t state_width = 5;
  std::size_t details_width = 7;
  std::map<PairedStatus::State, std::size_t> states;
  std::size_t attention = 0;
  for (const auto& row : rows) {
    name_width = std::max(name_width, displayWidth(row.name));
    state_width = std::max(state_width, displayWidth(row.state));
    // A long explanation runs on instead of widening every row.
    if (displayWidth(row.details) <= 60) details_width = std::max(details_width, displayWidth(row.details));
    if (row.attention) ++attention;
    else ++states[row.kind];
  }
  const bool color = isatty(STDOUT_FILENO) != 0 && !getEnvUtf8("NO_COLOR").has_value();
  std::cout << paddedTo("PROJECT", name_width) << paddedTo("STATE", state_width) << paddedTo("DETAILS", details_width)
            << "CHECKOUT\n";
  for (const auto& row : rows) {
    const std::string line = paddedTo(row.name, name_width) + paddedTo(row.state, state_width) +
                             paddedTo(row.details, details_width) + row.checkout;
    std::cout << (row.attention && color ? "\033[1;33m" + line + "\033[0m" : line) << "\n";
  }
  const auto unpublished = states[PairedStatus::State::kUnpublished];
  const auto behind = states[PairedStatus::State::kBehind];
  std::cout << rows.size() << " checkout(s): " << states[PairedStatus::State::kInSync] << " in sync";
  if (unpublished != 0) std::cout << ", " << unpublished << " unpublished";
  if (behind != 0) std::cout << ", " << behind << " behind";
  std::cout << ", " << attention << " need attention";
  if (attention != 0) std::cout << " (!); ckgit status --repo PATH shows one in full";
  std::cout << "\n";
  if (unpublished != 0) std::cout << "ckgit sync uploads what is unpublished.\n";
  if (behind != 0) std::cout << "ckgit update downloads what is behind.\n";
}

// The comparison and local work of one checkout as JSON members, shared by
// `status --json` and `sync --dry-run --json`. The four counts compare exact
// tips; everything newer explains them.
std::string statusDetailsJson(const PairedStatus& status) {
  const auto& refs = status.refs;
  std::ostringstream out;
  out << "\"equal\":" << refs.count(RefState::kEqual) << ",\"local_only\":" << refs.count(RefState::kLocalOnly)
      << ",\"server_only\":" << refs.count(RefState::kServerOnly) << ",\"mismatched\":" << refs.mismatched()
      << ",\"problem\":\"" << jsonEscape(status.problem) << "\""
      << ",\"ahead\":" << refs.count(RefState::kAhead) << ",\"behind\":" << refs.count(RefState::kBehind)
      << ",\"diverged\":" << refs.count(RefState::kDiverged) << ",\"server_newer\":" << refs.count(RefState::kServerNewer)
      << ",\"tags_differ\":" << refs.count(RefState::kTagDiffers) << ",\"work\":{\"changed\":" << status.work.changed
      << ",\"conflicted\":" << status.work.conflicted << ",\"untracked\":" << status.work.untracked
      << ",\"truncated\":" << (status.work_truncated ? "true" : "false") << ",\"stashes\":" << status.work.stashes
      << ",\"detached_commits\":" << status.work.detached_commits << ",\"operation\":";
  if (status.work.operation.empty()) out << "null";
  else out << "\"" << status.work.operation << "\"";
  out << "},\"refs\":[";
  bool first = true;
  for (const auto& ref : refs.refs) {
    if (ref.state == RefState::kEqual) continue;
    out << (first ? "" : ",") << "{\"name\":\"" << jsonEscape(ref.name) << "\",\"state\":\"" << refStateName(ref.state)
        << "\"";
    if (ref.state == RefState::kAhead || ref.state == RefState::kBehind || ref.state == RefState::kDiverged) {
      out << ",\"ahead\":" << ref.ahead << ",\"behind\":" << ref.behind;
    } else if (ref.state == RefState::kServerNewer) {
      // The server's commits are not here to be counted.
      out << ",\"ahead\":" << (ref.never_fetched ? "null" : std::to_string(ref.ahead)) << ",\"behind\":null";
    }
    out << "}";
    first = false;
  }
  out << "]";
  return out.str();
}

int statusCommand(const std::vector<std::string>& arguments) {
  std::optional<std::filesystem::path> config_path;
  std::optional<std::filesystem::path> repository_path;
  bool scan = false;
  bool verbose = false;
  bool json = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if ((arguments[index] == "--config" || arguments[index] == "--repo") && index + 1 < arguments.size()) {
      const auto option = arguments[index++];
      (option == "--config" ? config_path : repository_path) = ckgit::pathFromUtf8(arguments[index]);
    } else if (arguments[index] == "--scan") {
      scan = true;
    } else if (arguments[index] == "--verbose") {
      verbose = true;
    } else if (arguments[index] == "--json") {
      json = true;
    } else {
      std::cerr << "ckgit: invalid status option; see ckgit status --help\n";
      return kUsage;
    }
  }
  if (scan && repository_path.has_value()) {
    std::cerr << "ckgit: --scan and --repo are mutually exclusive\n";
    return kUsage;
  }
  const auto config = loadConfiguredClient(resolveConfigPath(config_path));
  const HistoryInspection inspection;
  const ServerAttempt attempt;
  // A single requested repository is always shown in full.
  const bool detailed = verbose || repository_path.has_value();
  bool attention = false;
  std::vector<StatusTableRow> rows;
  std::vector<std::string> entries;
  const auto addEntry = [&](const std::string& name, const char* state, const PairedStatus& status) {
    entries.push_back("{\"project\":\"" + jsonEscape(name) + "\",\"state\":\"" + state + "\",\"attention\":" +
                      (status.attention ? "true" : "false") + ",\"path\":\"" +
                      jsonEscape(ckgit::pathToUtf8(status.path)) + "\",\"remote_url\":\"" +
                      jsonEscape(status.remote_url) + "\"," + statusDetailsJson(status) + "}");
  };
  const auto add = [&](const PairedStatus& status, const std::string& fallback_name, bool legacy) {
    attention = status.attention || attention;
    if (json) {
      addEntry(status.project.empty() ? fallback_name : status.project, pairedStateName(status.state), status);
    } else if (detailed) {
      printPairedStatusBlock(status, verbose);
    } else {
      rows.push_back(statusTableRow(status, fallback_name));
      if (legacy) rows.back().checkout += " (legacy registration)";
    }
  };
  const auto finish = [&](const char* scope) {
    if (json) {
      std::cout << "{\"schema_version\":1,\"scope\":\"" << scope << "\",\"server\":\"" << jsonEscape(config.server)
                << "\",\"attention\":" << (attention ? "true" : "false") << ",\"checkouts\":[";
      for (std::size_t index = 0; index < entries.size(); ++index) std::cout << (index == 0 ? "" : ",") << entries[index];
      std::cout << "]}\n";
    } else {
      printStatusTable(rows);
    }
    return attention ? kPartial : 0;
  };

  if (!scan && !repository_path.has_value()) {
    const auto inventory = managedInventory(config, InventoryScope{true, std::nullopt});
    if (!json) printManagedScope(inventory, config);
    attention = inventory.attention;
    for (const auto& [project, checkout] : inventory.projects) {
      if (!checkout.audit.has_value()) {
        PairedStatus missing;
        missing.path = checkout.path;
        missing.problem = checkout.problem;
        missing.attention = true;
        if (json) {
          addEntry(project, "missing", missing);
        } else if (verbose) {
          printUnavailableCheckout(project, checkout);
        } else {
          rows.push_back({project, PairedStatus::State::kProblem, "! missing", checkout.problem,
                          ckgit::pathToUtf8(checkout.path), true});
        }
        continue;
      }
      if (detailed && !json) {
        std::cout << "Main checkout on this device" << (checkout.legacy ? " (legacy registration)" : "") << ":\n";
      }
      add(collectPairedStatus(*checkout.audit, config, &inventory.server), project, checkout.legacy);
    }
    return finish("managed");
  }

  if (!json) {
    std::cout << "Scope: " << (scan ? "discovered repositories under configured scan roots" : "requested repository")
              << " on " << config.display_name << " → " << config.server << "\n";
  }
  std::vector<std::filesystem::path> paths;
  std::optional<ServerState> server;
  if (repository_path.has_value()) {
    paths.push_back(*repository_path);
  } else {
    const auto discovery = ckgit::discoverWorkingTrees(config.scan_roots, config.exclusions);
    paths = discovery.repositories;
    for (const auto& warning : discovery.warnings) {
      if (!json) std::cerr << "warning: " << warning << "\n";
      attention = true;
    }
    if (!paths.empty()) {
      try {
        server = fetchServerState(config);
      } catch (const std::exception& error) {
        if (!json) std::cerr << "ckgit: warning: " << error.what() << "\n";
      }
    }
  }
  for (const auto& path : paths) {
    try {
      const auto audit = repository_path.has_value() ? ckgit::inspectRepository(path, config.remote_name)
                                                     : ckgit::inspectDiscoveredRepository(path, config.remote_name);
      add(collectPairedStatus(audit, config, server.has_value() ? &*server : nullptr),
          ckgit::pathToUtf8(audit.path.filename()), false);
    } catch (const std::exception& error) {
      attention = true;
      if (json) {
        PairedStatus failed;
        failed.path = path;
        failed.problem = error.what();
        failed.attention = true;
        addEntry(ckgit::pathToUtf8(path.filename()), "unavailable", failed);
      } else {
        std::cerr << "ckgit: " << ckgit::pathToUtf8(path) << ": " << error.what() << "\n";
      }
    }
  }
  if (!json && paths.empty()) std::cout << "No repositories found in this scope.\n";
  return finish(scan ? "scan" : "repo");
}

int branchesCommand(const std::vector<std::string>& arguments) {
  std::optional<std::filesystem::path> config_path;
  std::filesystem::path repository_path = ".";
  bool json = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if ((arguments[index] == "--config" || arguments[index] == "--repo") && index + 1 < arguments.size()) {
      const auto option = arguments[index++];
      if (option == "--config") config_path = ckgit::pathFromUtf8(arguments[index]);
      else repository_path = ckgit::pathFromUtf8(arguments[index]);
    } else if (arguments[index] == "--json") {
      json = true;
    } else {
      std::cerr << "ckgit: invalid branches option; see ckgit branches --help\n";
      return kUsage;
    }
  }
  const auto config = loadConfiguredClient(resolveConfigPath(config_path));
  const HistoryInspection inspection;
  const auto audit = ckgit::inspectRepository(repository_path, config.remote_name);
  bool invalid = false;
  const auto project = pairedProjectForAudit(audit, config, &invalid);
  if (!project.has_value()) {
    std::cerr << "ckgit: repository " << ckgit::pathToUtf8(audit.path)
              << " is not paired with configured server " << config.server << "\n";
    return 1;
  }
  const auto comparison = compareWithServer(audit, config, projectRefs(config, *project, nullptr));
  // The relation compares exact tips and keeps its four values; `state` and
  // the commit counts say more.
  const auto relationName = [](RefState state) -> const char* {
    return state == RefState::kEqual        ? "equal"
           : state == RefState::kLocalOnly  ? "local-only"
           : state == RefState::kServerOnly ? "server-only"
                                            : "mismatched";
  };
  std::vector<const ComparedRef*> branches;
  for (const auto& ref : comparison.refs) {
    if (ref.isBranch()) branches.push_back(&ref);
  }
  const auto isCurrent = [&](const ComparedRef& ref) {
    return !audit.detached_head && audit.current_branch == ref.shortName();
  };
  if (json) {
    std::cout << "{\"schema_version\":1,\"project\":\"" << jsonEscape(*project)
              << "\",\"path\":\"" << jsonEscape(ckgit::pathToUtf8(audit.path))
              << "\",\"current_branch\":\"" << jsonEscape(audit.current_branch)
              << "\",\"branches\":[";
    for (std::size_t index = 0; index < branches.size(); ++index) {
      const auto& ref = *branches[index];
      const bool both = !ref.local_object_id.empty() && !ref.server_object_id.empty();
      std::cout << (index == 0 ? "" : ",") << "{\"name\":\"" << jsonEscape(ref.shortName())
                << "\",\"current\":" << (isCurrent(ref) ? "true" : "false")
                << ",\"relation\":\"" << relationName(ref.state)
                << "\",\"local_oid\":\"" << jsonEscape(ref.local_object_id)
                << "\",\"server_oid\":\"" << jsonEscape(ref.server_object_id)
                << "\",\"state\":\"" << refStateName(ref.state) << "\",\"ahead\":"
                << (both && !ref.never_fetched ? std::to_string(ref.ahead) : "null") << ",\"behind\":"
                << (both && ref.state != RefState::kServerNewer ? std::to_string(ref.behind) : "null") << "}";
    }
    std::cout << "]}\n";
    return 0;
  }
  std::cout << "Project: " << *project << " (" << ckgit::pathToUtf8(audit.path) << ")\n";
  if (branches.empty()) {
    std::cout << "No branches found.\n";
    return 0;
  }
  for (const auto* ref : branches) {
    const auto& object_id = ref->local_object_id.empty() ? ref->server_object_id : ref->local_object_id;
    std::cout << (isCurrent(*ref) ? "* " : "  ") << ref->shortName() << "\t" << describeRef(*ref) << "\t"
              << object_id.substr(0, 8) << "\n";
  }
  return 0;
}
