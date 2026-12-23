// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace, after the shared client
// helpers. Incoming transfers deliberately bypass configured fetch refspecs:
// those may write local branches or prune tags, neither of which is authorized.

struct IncomingOptions {
  std::optional<std::filesystem::path> config_path;
  std::optional<std::filesystem::path> repository;
  std::optional<std::string> project;
  std::vector<std::string> branches;
  bool all{false};
  bool tags{true};
  bool dry_run{false};
  bool verbose{false};
};

// Retain directory handles across the network transfer. Comparing their device
// and inode catches a moved/replaced checkout, including a replaced .git folder
// at the same spelling. Re-auditing also checks the selected project and HEAD.
class IncomingIdentity {
 public:
  explicit IncomingIdentity(const ckgit::RepositoryAudit& audit)
      : path_(audit.path), git_path_(audit.git_directory), common_path_(audit.common_directory), root_identity_(path_),
        git_identity_(git_path_), common_identity_(common_path_) {}
  IncomingIdentity(const IncomingIdentity&) = delete;
  IncomingIdentity& operator=(const IncomingIdentity&) = delete;

  // Inspects the checkout again, and only returns if it is still this one and
  // still paired with the project.
  ckgit::RepositoryAudit recheck(const ckgit::ClientConfig& config, const std::string& project) const {
    auto audit = ckgit::inspectDiscoveredRepository(path_, config.remote_name);
    if (!root_identity_.matches(path_) || !git_identity_.matches(git_path_) || !common_identity_.matches(common_path_) ||
        audit.git_directory != git_path_ || audit.common_directory != common_path_) {
      throw std::runtime_error("checkout identity changed during the operation; inspect its location and retry");
    }
    bool invalid = false;
    const auto paired = pairedProjectForAudit(audit, config, &invalid);
    if (invalid || !paired.has_value() || *paired != project) {
      throw std::runtime_error("checkout is not paired with " + project + " on " + config.server +
                               "; inspect remote " + config.remote_name + " before retrying");
    }
    return audit;
  }

 private:
  std::filesystem::path path_;
  std::filesystem::path git_path_;
  std::filesystem::path common_path_;
  ckgit::DirectoryIdentity root_identity_, git_identity_, common_identity_;
};

// The files that make a working tree dirty, named for a message.
std::string describeDirtyFiles(const ckgit::RepositoryAudit& audit) {
  constexpr std::size_t kNamed = 5;
  const auto output = inspectionOutput(
      inspectGit(audit.path, {"status", "--porcelain=v1", "-z", "--no-renames", "--untracked-files=normal"}),
      "could not list the changed files");
  std::vector<std::string> names;
  for (std::size_t start = 0; start < output.size();) {
    const auto end = std::min(output.find('\0', start), output.size());
    if (end - start > 3) {
      const bool untracked = output.compare(start, 2, "??") == 0;
      names.push_back(ckgit::pathToUtf8(ckgit::pathFromUtf8(output.substr(start + 3, end - start - 3))) +
                      (untracked ? " (untracked)" : ""));
    }
    start = end + 1;
  }
  std::string text;
  for (std::size_t index = 0; index < std::min(names.size(), kNamed); ++index) text += (index == 0 ? "" : ", ") + names[index];
  if (names.size() > kNamed) text += ", and " + std::to_string(names.size() - kNamed) + " more";
  for (auto& character : text) {
    if (static_cast<unsigned char>(character) < 0x20 || character == 0x7f) character = '?';
  }
  return text;
}

// Why ancestry computed in this checkout cannot be trusted, if so.
std::optional<std::string> alteredHistory(const ckgit::RepositoryAudit& audit) {
  const auto grafts = audit.common_directory / "info" / "grafts";
  std::error_code error;
  if (!std::filesystem::exists(grafts, error) && !error) return std::nullopt;
  if (error || std::filesystem::file_size(grafts, error) != 0 || error) {
    return "legacy Git grafts alter this checkout's history; inspect and remove them yourself before updating";
  }
  return std::nullopt;
}

// The submodules whose checked-out commit is not the recorded one while
// nothing else about them changed.
struct MovedSubmodule {
  std::string path;
  // The recorded commit is the newer one, so only the submodule's own checkout
  // stayed behind. False when it holds commits that nothing here records.
  bool behind{false};
};

std::vector<MovedSubmodule> movedSubmodules(const ckgit::RepositoryAudit& audit) {
  const auto output = inspectionOutput(
      inspectGit(audit.path, {"status", "--porcelain=v2", "-z", "--no-renames", "--untracked-files=no"}),
      "could not list the changed submodules");
  std::vector<MovedSubmodule> submodules;
  for (std::size_t start = 0; start < output.size();) {
    const auto end = std::min(output.find('\0', start), output.size());
    // 1 .M SC.. <mode HEAD> <mode index> <mode here> <commit HEAD> <commit index> <path>
    std::istringstream fields(output.substr(start, end - start));
    start = end + 1;
    std::string kind, change, state, mode, recorded, path;
    fields >> kind >> change >> state >> mode >> mode >> mode >> recorded >> recorded;
    if (kind != "1" || change != ".M" || state != "SC.." || !std::getline(fields.ignore(), path)) continue;
    const auto folder = audit.path / ckgit::pathFromUtf8(path);
    const auto older = inspectGit(folder, {"merge-base", "--is-ancestor", "HEAD", recorded});
    bool behind = older.exit_code == 0 && !older.timed_out;
    if (!behind && older.exit_code != 1) {
      // The recorded commit is not here yet. A commit that came from a remote
      // is then the one recorded before; any other one is the user's own.
      const auto known = inspectGit(folder, {"for-each-ref", "--count=1", "--format=%(refname)", "--contains", "HEAD",
                                             "refs/remotes", "refs/tags"});
      behind = known.exit_code == 0 && !known.timed_out && known.output.rfind("refs/", 0) == 0;
    }
    submodules.push_back({std::move(path), behind});
  }
  return submodules;
}

// "submodule lib is" or "submodules lib, tools are"; empty for none.
std::string describeSubmodules(const std::vector<MovedSubmodule>& submodules, bool behind) {
  constexpr std::size_t kNamed = 5;
  std::string text;
  std::size_t count = 0;
  for (const auto& submodule : submodules) {
    if (submodule.behind == behind && ++count <= kNamed) text += (count == 1 ? "" : ", ") + submodule.path;
  }
  if (count > kNamed) text += ", and " + std::to_string(count - kNamed) + " more";
  for (auto& character : text) {
    if (static_cast<unsigned char>(character) < 0x20 || character == 0x7f) character = '?';
  }
  return text.empty() ? text : count == 1 ? "submodule " + text + " is" : "submodules " + text + " are";
}

// What to do when nothing but submodules keeps the working tree from being
// clean. Committing one that stayed behind would record its old commit again.
std::string submoduleAdvice(const ckgit::RepositoryAudit& audit) {
  const auto submodules = movedSubmodules(audit);
  const auto behind = describeSubmodules(submodules, true);
  const auto own = describeSubmodules(submodules, false);
  std::string text;
  if (!behind.empty()) {
    text = behind + " still at an older commit than the one recorded here; run git submodule update, then retry";
  }
  if (!own.empty()) {
    text += (text.empty() ? "" : ". ") + own + " at a commit that is not recorded here; commit that change if it is "
            "intended, or return to the recorded commit with git submodule update";
  }
  return text;
}

// Said right after an update that moved what is recorded for a submodule. The
// update is done by then, so a submodule that cannot be read changes nothing.
void printSubmodulesLeftBehind(const ckgit::RepositoryAudit& audit) {
  std::error_code error;
  if (!std::filesystem::exists(audit.path / ".gitmodules", error)) return;
  try {
    const auto behind = describeSubmodules(movedSubmodules(audit), true);
    if (behind.empty()) return;
    std::cout << "  Now " << behind << " at an older commit than the one recorded here; git submodule update brings the "
              << "files along.\n";
  } catch (const std::exception& failure) {
    std::cout << "  The submodules could not be checked: " << failure.what() << "\n";
  }
}

// Why the checked-out branch cannot be moved right now, if so. Moving it
// changes working files, so it needs a branch and a clean tree, and no other
// working tree that would be left with files of the old commit.
std::optional<std::string> currentBranchBlocker(const ckgit::RepositoryAudit& audit) {
  if (!audit.work.operation.empty()) {
    return ckgit::describeOperation(audit.work.operation) +
           " is in progress; finish or abort it yourself before updating";
  }
  if (audit.detached_head || audit.current_branch.empty()) {
    return "detached HEAD; switch to the local branch you want to update, then retry";
  }
  if (audit.changed_entries != 0 && audit.changed_entries == audit.moved_submodules && !audit.changed_entries_truncated) {
    if (const auto advice = submoduleAdvice(audit); !advice.empty()) return advice;
  }
  if (audit.changed_entries != 0 || audit.changed_entries_truncated) {
    return "working tree is not clean: " + describeDirtyFiles(audit) +
           "; commit or stash tracked, staged, and untracked changes yourself before updating "
           "(ckgit does not stash files)";
  }
  if (const auto user = ckgit::branchInUse(audit, audit.current_branch, true)) {
    return "it is also " + *user + ", and would move there without its files; finish what is going on there, or switch one "
           "of the two working trees to another branch, then retry";
  }
  return std::nullopt;
}

struct IncomingRef {
  std::string source;
  std::string destination;
  std::string object_id;
  std::string previous;  // what the destination names before the transfer
};

// One checkout's download, decided before anything is transferred.
struct IncomingPlan {
  std::string project;
  std::optional<ckgit::RepositoryAudit> audit;
  std::vector<IncomingRef> transfer;
  // update: local branches the server has newer commits for, and those that
  // are ahead of the server. The checked-out branch comes first.
  std::vector<ComparedRef> candidates;
  // Among them, branches that are only another name for something else. They
  // are never moved: they follow, or the user has to decide.
  std::vector<ComparedRef> aliases;
  std::vector<std::string> ahead;
  std::size_t equal{0};
  std::vector<std::string> attention;  // each needs the user; none stops the others
};

std::string symbolicDestinationText(const std::string& destination) {
  return "fetch destination " + destination +
         " is a symbolic reference; inspect and repair it yourself. Local branches were not changed";
}

IncomingPlan planIncoming(const ckgit::RepositoryAudit& audit, const std::string& project,
                          const ckgit::ClientConfig& config, const ServerState* server, const IncomingOptions& options,
                          bool update) {
  IncomingPlan plan;
  plan.project = project;
  plan.audit = audit;
  const auto hosted = projectRefs(config, project, server);
  std::map<std::string, std::string> hosted_branches;
  for (const auto& ref : hosted) {
    if (ref.name.rfind("refs/heads/", 0) == 0) hosted_branches.emplace(ref.name.substr(11), ref.object_id);
  }
  const auto transferBranch = [&](const std::string& branch, const std::string& object_id) {
    const auto destination = "refs/remotes/" + config.remote_name + "/" + branch;
    const auto* known = trackingTip(audit, config.remote_name, branch);
    if (known != nullptr && *known == object_id) return true;
    if (isSymbolicDestination(audit, destination)) {
      plan.attention.push_back(symbolicDestinationText(destination));
      return false;
    }
    plan.transfer.push_back({"refs/heads/" + branch, destination, object_id, known == nullptr ? std::string{} : *known});
    return true;
  };

  if (!update) {
    for (const auto& branch : options.branches) {
      if (!hosted_branches.contains(branch)) {
        throw std::runtime_error("hosted branch " + branch + " is missing; publish it from its source checkout, "
                                 "or select a branch that exists on the server");
      }
    }
    for (const auto& [branch, object_id] : hosted_branches) {
      if (options.branches.empty() ||
          std::find(options.branches.begin(), options.branches.end(), branch) != options.branches.end()) {
        static_cast<void>(transferBranch(branch, object_id));
      }
    }
  } else {
    if (const auto altered = alteredHistory(audit)) throw std::runtime_error(*altered);
    if (audit.work.operation.empty() && !audit.detached_head && !hosted_branches.contains(audit.current_branch)) {
      plan.attention.push_back("hosted branch " + audit.current_branch + " is missing; ckgit sync uploads it, "
                               "or switch to a branch that exists on the server");
    }
    const auto comparison = compareWithServer(audit, config, hosted);
    for (const auto& ref : comparison.refs) {
      if (!ref.isBranch()) continue;
      const auto branch = ref.shortName();
      switch (ref.state) {
        case RefState::kEqual: ++plan.equal; break;
        case RefState::kAhead: plan.ahead.push_back(branch); break;
        case RefState::kBehind:
        case RefState::kDiverged:
        case RefState::kServerNewer:
          if (audit.symbolic_branches.contains(branch)) plan.aliases.push_back(ref);
          else if (branch == audit.current_branch) plan.candidates.insert(plan.candidates.begin(), ref);
          else plan.candidates.push_back(ref);
          break;
        default: break;
      }
    }
    // A checked-out branch that cannot move leaves everything about it alone,
    // including what is known of the server's side; `ckgit fetch` is for that.
    if (const auto blocker = currentBranchBlocker(audit)) {
      const bool wanted = !plan.candidates.empty() && plan.candidates.front().shortName() == audit.current_branch;
      if (wanted) plan.candidates.erase(plan.candidates.begin());
      if (wanted || audit.detached_head) {
        plan.attention.push_back((wanted ? audit.current_branch + " was not updated: " : std::string{}) + *blocker);
      }
    }
    for (auto* branches : {&plan.candidates, &plan.aliases}) {
      std::erase_if(*branches, [&](const ComparedRef& ref) {
        return !transferBranch(ref.shortName(), ref.server_object_id);
      });
    }
  }

  if (options.tags) {
    std::map<std::string, std::string> local_tags;
    for (const auto& tag : audit.tags) local_tags.emplace(tag.name, tag.object_id);
    for (const auto& ref : hosted) {
      if (ref.name.rfind("refs/tags/", 0) != 0) continue;
      const auto local = local_tags.find(ref.name);
      if (local == local_tags.end()) {
        if (isSymbolicDestination(audit, ref.name)) {
          plan.attention.push_back(symbolicDestinationText(ref.name));
        } else {
          plan.transfer.push_back({ref.name, ref.name, ref.object_id, {}});
        }
      } else if (local->second != ref.object_id) {
        const ComparedRef differing{ref.name, RefState::kTagDiffers, local->second, ref.object_id, 0, 0, false};
        plan.attention.push_back("tag " + ref.name.substr(10) + " differs (" + local->second.substr(0, 12) + " here, " +
                                 ref.object_id.substr(0, 12) + " on the server) and was left alone; " +
                                 adviceFor(differing, config.remote_name) + "; --no-tags skips tags");
      }
    }
  }
  return plan;
}

void printTransfer(const IncomingPlan& plan, bool verbose, bool dry_run) {
  std::cout << "  " << (dry_run ? "Would fetch " : "Fetch ") << counted(plan.transfer.size(), "hosted reference") << ":\n";
  const std::size_t shown = verbose ? plan.transfer.size() : std::min<std::size_t>(plan.transfer.size(), 12);
  for (std::size_t index = 0; index < shown; ++index) {
    const auto& ref = plan.transfer[index];
    std::cout << "    " << ref.source << " @ " << ref.object_id.substr(0, 12) << " → " << ref.destination << "\n";
  }
  if (shown < plan.transfer.size()) {
    std::cout << "    " << plan.transfer.size() - shown << " more; --verbose to show all\n";
  }
}

// Fetches exactly the given refs, and writes exactly the given names: a
// symbolic one, or an address that leads elsewhere, ends the transfer before it
// starts. Remote-tracking branches follow the server wherever it went; a tag is
// only ever created. Explicit URL and destination refspecs avoid
// remote.<name>.fetch and remote-specific pruning settings, and the empty
// refmap also suppresses opportunistic updates from any configured fetch
// mappings. The refspecs travel on standard input, because a project may have
// more refs than a command line can hold.
void fetchRefs(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const std::string& project,
               const std::vector<IncomingRef>& refs) {
  if (const auto elsewhere = redirectedTo(audit, config, project, false)) {
    throw std::runtime_error("nothing was fetched: an insteadOf setting makes Git read " + project + " from " + *elsewhere +
                             " instead of " + config.server + "; remove it before retrying");
  }
  for (const auto& ref : refs) {
    if (isSymbolicDestination(audit, ref.destination)) throw std::runtime_error(symbolicDestinationText(ref.destination));
  }
  std::vector<std::string> command{"git", "-C", ckgit::pathToUtf8(audit.path), "-c", "fetch.prune=false",
      "-c", "fetch.pruneTags=false", "-c", "core.logAllRefUpdates=true", "fetch", "--atomic", "--no-tags", "--no-prune",
      "--no-prune-tags", "--no-recurse-submodules", "--no-auto-maintenance", "--refmap=", "--stdin"};
  if (isatty(STDERR_FILENO) != 0) command.push_back("--progress");
  command.push_back("--");
  command.push_back(ckgit::hostedRepositoryUrl(config.server, project));
  std::string refspecs;
  for (const auto& ref : refs) {
    refspecs += (ref.destination.rfind("refs/tags/", 0) == 0 ? "" : "+") + ref.source + ":" + ref.destination + "\n";
  }
  const TransferInput input(config, refspecs);
  auto options = transferOptions(audit.ssh_command_configured);
  options.input_file = input.path();
  const auto result = runTransfer(config, command, options);
  if (result.exit_code != 0 || result.timed_out) {
    throw std::runtime_error("fetch failed; working files and local branches were not updated (" +
                             describeProcessFailure(result, kTransferTimeout) + ")");
  }
}

bool isAncestor(const std::filesystem::path& path, const std::string& ancestor, const std::string& descendant) {
  const auto result = inspectGit(path, {"merge-base", "--is-ancestor", ancestor, descendant});
  if (!result.timed_out && !result.output_truncated && (result.exit_code == 0 || result.exit_code == 1)) {
    return result.exit_code == 0;
  }
  throw std::runtime_error("could not verify commit ancestry; inspect local history before updating (" +
                           describeProcessFailure(result, kInspectionTimeout) + ")");
}

// Says which branches were rewritten on the server, and keeps a name for what
// each of them was before, so that nothing seen here once can disappear.
void reportRewrittenBranches(const ckgit::RepositoryAudit& fresh, const ckgit::ClientConfig& config,
                             const std::vector<IncomingRef>& fetched) {
  for (const auto& ref : fetched) {
    if (ref.previous.empty() || ref.source.rfind("refs/heads/", 0) != 0) continue;
    const auto branch = ref.source.substr(11);
    const auto* now = trackingTip(fresh, config.remote_name, branch);
    if (now == nullptr || *now == ref.previous || isAncestor(fresh.path, ref.previous, *now)) continue;
    const auto kept = "refs/ckgit/replaced/" + branch + "/" + ref.previous.substr(0, 12);
    const auto result = inspectGit(fresh.path, {"update-ref", "--no-deref", "-m", "ckgit: rewritten on the server", kept,
                                                ref.previous});
    std::cout << "  " << branch << " was rewritten on the server: " << ref.previous.substr(0, 12) << " → "
              << now->substr(0, 12) << "; "
              << (result.exit_code == 0 && !result.timed_out ? "the previous commits stay available as " + kept
                                                             : "the previous commit was " + ref.previous)
              << "\n";
  }
}

// What to do about a branch with commits on both sides. When all of its own
// commits came from the server, which has since rewritten the branch, there is
// nothing to reconcile and following the server is enough.
std::string divergedText(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const ComparedRef& ref) {
  const auto branch = ref.shortName();
  std::string text = "local and hosted branches " + branch + " have diverged (" + std::to_string(ref.ahead) + " here, " +
                     std::to_string(ref.behind) + " on the server); ";
  const auto known = inspectGit(audit.path, {"for-each-ref", "--count=1", "--format=%(refname)", "--contains",
                                             ref.local_object_id, "refs/ckgit/replaced/" + branch + "/"});
  if (known.exit_code == 0 && !known.timed_out && known.output.rfind("refs/", 0) == 0) {
    const auto target = config.remote_name + "/" + branch;
    text += "the server rewrote it and none of the commits here are your own, so to follow the server run " +
            (branch == audit.current_branch ? "git reset --keep " + target : "git branch --force " + branch + " " + target);
  } else {
    text += adviceFor(ref, config.remote_name);
  }
  return text + ". No merge or rebase was performed";
}

// What a branch that is only another name stands for; nearly always a branch.
std::string aliasTarget(const ckgit::RepositoryAudit& audit, const std::string& branch) {
  const auto& target = audit.symbolic_branches.at(branch);
  return target.rfind("refs/heads/", 0) == 0 ? target.substr(11) : target;
}

// Why a branch that is only another name was left alone.
std::string aliasText(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const std::string& branch) {
  const auto target = aliasTarget(audit, branch);
  return "it is only another name for " + target + " here (a symbolic reference), and moving it would move " + target +
         ". To give it commits of its own: git symbolic-ref --delete refs/heads/" + branch + ", then git branch " + branch +
         " " + config.remote_name + "/" + branch;
}

// Moves one local branch forward to the server's commit, or throws the reason
// why not. The checked-out branch takes its working files along through Git's
// own merge; any other branch only changes its name's commit, and nothing that
// name might lead to.
void fastForward(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config, const ComparedRef& ref) {
  const auto branch = ref.shortName();
  if (audit.symbolic_branches.contains(branch)) {
    throw std::runtime_error(branch + " was not updated: " + aliasText(audit, config, branch));
  }
  const auto& target = ref.server_object_id;
  if (audit.detached_head || branch != audit.current_branch) {
    if (const auto user = ckgit::branchInUse(audit, branch)) {
      throw std::runtime_error(branch + " was not updated: it is " + *user);
    }
    const auto result = inspectGit(audit.path, {"update-ref", "--no-deref", "--create-reflog", "-m",
                                                "ckgit update: Fast-forward", "refs/heads/" + branch, target,
                                                ref.local_object_id});
    if (result.exit_code != 0 || result.timed_out) {
      throw std::runtime_error(branch + " was not updated (" + describeProcessFailure(result, kInspectionTimeout) + ")");
    }
    return;
  }
  auto options = serverGitOptions(audit.ssh_command_configured);
  options.timeout = kInspectionTimeout;
  const auto result = ckgit::runProcess(
      {"git", "-C", ckgit::pathToUtf8(audit.path), "-c", "core.hooksPath=/dev/null", "-c", "merge.autoStash=false", "-c",
       "submodule.recurse=false", "-c", "branch." + branch + ".mergeOptions=", "merge", "--ff-only", "--no-edit",
       "--no-autostash", "--no-overwrite-ignore", target},
      options);
  if (result.exit_code == 0 && !result.timed_out) return;
  const bool in_the_way = result.output.find("would be overwritten by merge") != std::string::npos;
  throw std::runtime_error(branch + " was not updated: " +
                           (in_the_way ? "local files are in the way of the server's; move or rename them, then retry ("
                                       : "Git could not finish the fast-forward; inspect git status before retrying (") +
                           describeProcessFailure(result, kInspectionTimeout) + ")");
}

// Compares a candidate with the server's commit as it was just fetched, which
// may be newer than the one the plan saw.
ComparedRef compareFetched(const ckgit::RepositoryAudit& fresh, const ckgit::ClientConfig& config, const ComparedRef& planned) {
  const auto local = std::find_if(fresh.branches.begin(), fresh.branches.end(),
                                  [&](const ckgit::RefTip& tip) { return tip.name == planned.name; });
  if (local == fresh.branches.end() || local->object_id != planned.local_object_id) {
    throw std::runtime_error(planned.shortName() + " changed during the update and was left alone; review it and retry");
  }
  const auto* target = trackingTip(fresh, config.remote_name, planned.shortName());
  if (target == nullptr) throw std::runtime_error("could not read the fetched branch " + planned.shortName());
  ComparedRef ref = planned;
  ref.server_object_id = *target;
  if (ref.local_object_id == *target) {
    ref.state = RefState::kEqual;
    ref.ahead = ref.behind = 0;
    return ref;
  }
  std::tie(ref.ahead, ref.behind) = countApart(fresh.path, ref.local_object_id, *target);
  ref.state = ref.behind == 0 ? RefState::kAhead : ref.ahead == 0 ? RefState::kBehind : RefState::kDiverged;
  return ref;
}

void previewUpdate(const IncomingPlan& plan, const ckgit::ClientConfig& config, std::vector<std::string>* attention) {
  std::map<std::string, std::string> moved;
  for (const auto& ref : plan.candidates) {
    const auto branch = ref.shortName();
    if (ref.state == RefState::kDiverged) {
      attention->push_back(divergedText(*plan.audit, config, ref));
      continue;
    }
    if (branch != plan.audit->current_branch) {
      if (const auto user = ckgit::branchInUse(*plan.audit, branch)) {
        attention->push_back(branch + " would not be updated: it is " + *user);
        continue;
      }
    }
    moved.emplace(ref.name, ref.server_object_id);
    std::cout << "  Would update " << ref.name << " @ " << ref.local_object_id.substr(0, 12) << " to "
              << ref.server_object_id.substr(0, 12) << " by fast-forward"
              << (branch == plan.audit->current_branch ? " (checked out)" : "") << ".\n    "
              << (ref.state == RefState::kBehind
                      ? "Fast-forward verified for the advertised commit.\n"
                      : "Ancestry will be checked after fetch; the hosted commit is not available locally yet.\n");
  }
  for (const auto& ref : plan.aliases) {
    const auto target = moved.find(plan.audit->symbolic_branches.at(ref.shortName()));
    if (target != moved.end() && target->second == ref.server_object_id) {
      std::cout << "  " << ref.shortName() << " is another name for " << aliasTarget(*plan.audit, ref.shortName())
                << " and moves with it.\n";
    } else {
      attention->push_back(ref.shortName() + " would not be updated: " + aliasText(*plan.audit, config, ref.shortName()));
    }
  }
}

int runIncoming(const IncomingPlan& plan, const ckgit::ClientConfig& config, const IncomingOptions& options, bool update) {
  std::cout << "Project " << plan.project << " ← " << config.server << "\n  checkout: "
            << ckgit::pathToUtf8(plan.audit->path) << "\n";
  auto attention = plan.attention;
  try {
    if (!plan.transfer.empty()) printTransfer(plan, options.verbose, options.dry_run);
    if (options.dry_run) {
      if (update) previewUpdate(plan, config, &attention);
      if (plan.transfer.empty() && plan.candidates.empty() && plan.aliases.empty()) std::cout << "  Nothing to download.\n";
      std::cout << "  Preview only; nothing fetched or updated.\n";
    } else {
      const IncomingIdentity identity(*plan.audit);
      ckgit::RepositoryAudit fresh = *plan.audit;
      if (!plan.transfer.empty()) {
        // The plan of a sweep over many projects may be minutes old by now.
        fresh = identity.recheck(config, plan.project);
        std::cout << "  Downloading from server ...\n" << std::flush;
        fetchRefs(fresh, config, plan.project, plan.transfer);
        fresh = identity.recheck(config, plan.project);
        reportRewrittenBranches(fresh, config, plan.transfer);
      }
      std::vector<std::string> ahead = plan.ahead;
      std::size_t updated = 0;
      for (const auto& planned : plan.candidates) {
        try {
          const auto ref = compareFetched(fresh, config, planned);
          const auto branch = ref.shortName();
          if (ref.state == RefState::kDiverged) {
            attention.push_back(divergedText(fresh, config, ref));
          } else if (ref.state == RefState::kAhead) {
            ahead.push_back(branch);
          } else if (ref.state == RefState::kBehind) {
            // Repeat all checks immediately before Git's own locked move. Git
            // still protects files that change after this.
            fresh = identity.recheck(config, plan.project);
            if (const auto altered = alteredHistory(fresh)) throw std::runtime_error(*altered);
            if (branch == plan.audit->current_branch) {
              if (const auto blocker = currentBranchBlocker(fresh)) {
                throw std::runtime_error(branch + " was not updated: " + *blocker);
              }
              if (fresh.current_branch != branch || fresh.head_commit != ref.local_object_id) {
                throw std::runtime_error("current branch changed before fast-forward; review it and retry");
              }
            }
            fastForward(fresh, config, ref);
            ++updated;
            std::cout << "  Updated " << branch << " by fast-forward: " << ref.local_object_id.substr(0, 12) << " → "
                      << ref.server_object_id.substr(0, 12) << " (" << counted(ref.behind, "commit") << ").\n";
            if (branch == fresh.current_branch) printSubmodulesLeftBehind(fresh);
          }
        } catch (const std::exception& error) {
          attention.push_back(error.what());
        }
      }
      if (!plan.aliases.empty()) fresh = identity.recheck(config, plan.project);
      for (const auto& planned : plan.aliases) {
        // By now it shows what became of the branch it stands for.
        const auto branch = planned.shortName();
        const auto* target = trackingTip(fresh, config.remote_name, branch);
        const auto local = std::find_if(fresh.branches.begin(), fresh.branches.end(),
                                        [&](const ckgit::RefTip& tip) { return tip.name == planned.name; });
        if (target == nullptr || local == fresh.branches.end() || !fresh.symbolic_branches.contains(branch)) {
          attention.push_back(branch + " changed during the update and was left alone; review it and retry");
        } else if (!isAncestor(fresh.path, *target, local->object_id)) {
          attention.push_back(branch + " was not updated: " + aliasText(fresh, config, branch));
        } else if (local->object_id != planned.local_object_id) {
          std::cout << "  " << branch << " is another name for " << aliasTarget(fresh, branch) << " and moved with it.\n";
        }
      }
      if (update) {
        for (const auto& branch : ahead) {
          std::cout << "  Local branch is ahead: " << branch << "; its commits were kept. Use ckgit sync to upload them.\n";
        }
        if (updated == 0 && attention.empty()) {
          std::cout << "  Already up to date" << (plan.audit->current_branch.empty() ? "" : ": " + plan.audit->current_branch)
                    << ".\n";
        }
      } else {
        std::cout << "  Fetched " << plan.project << (plan.transfer.empty() ? ": nothing new" : "")
                  << "; local branches and working files unchanged.\n";
      }
    }
  } catch (const std::exception& error) {
    attention.push_back(error.what());
  }
  std::cout << std::flush;
  for (const auto& text : attention) std::cerr << "ckgit: " << plan.project << ": " << text << "\n";
  return attention.empty() ? 0 : kPartial;
}

int incomingCommand(const std::vector<std::string>& arguments, bool update) {
  IncomingOptions options;
  const std::string verb = update ? "update" : "fetch";
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto argument = arguments[index];
    if ((argument == "--config" || argument == "--repo" || argument == "--project" ||
         (!update && argument == "--branch")) && index + 1 < arguments.size()) {
      const auto value = arguments[++index];
      if (argument == "--config") options.config_path = ckgit::pathFromUtf8(value);
      else if (argument == "--repo") options.repository = ckgit::pathFromUtf8(value);
      else if (argument == "--project" && ckgit::isValidProjectName(value)) options.project = value;
      else if (argument == "--branch" && ckgit::isValidBranchName(value)) options.branches.push_back(value);
      else {
        std::cerr << "ckgit: invalid " << argument << "; try ckgit help " << verb << "\n";
        return kUsage;
      }
    } else if (argument == "--dry-run") options.dry_run = true;
    else if (argument == "--verbose") options.verbose = true;
    else if (argument == "--all") options.all = true;
    else if (argument == "--no-tags") options.tags = false;
    else {
      std::cerr << "ckgit: invalid or incomplete " << argument << "; try ckgit help " << verb << "\n";
      return kUsage;
    }
  }
  if (static_cast<int>(options.repository.has_value()) + static_cast<int>(options.project.has_value()) +
          static_cast<int>(options.all) > 1) {
    std::cerr << "ckgit: --repo, --project, and --all are mutually exclusive\n";
    return kUsage;
  }
  const auto config = loadConfiguredClient(resolveConfigPath(options.config_path));
  std::optional<ckgit::SyncLock> lock;
  if (!options.dry_run) {
    lock = acquireSyncLock(config, verb);
    if (!lock.has_value()) return kBusy;
  }
  const HistoryInspection inspection;
  const ServerAttempt attempt;

  std::vector<IncomingPlan> plans;
  bool partial = false;
  // A project that cannot even be planned must not stop the others.
  const auto add = [&](const ckgit::RepositoryAudit& audit, const std::string& project, const ServerState* server) {
    try {
      plans.push_back(planIncoming(audit, project, config, server, options, update));
    } catch (const std::exception& error) {
      std::cerr << "ckgit: " << project << ": " << error.what() << "\n";
      partial = true;
    }
  };
  if (options.repository.has_value()) {
    try {
      const auto audit = ckgit::inspectRepository(*options.repository, config.remote_name);
      bool invalid = false;
      const auto project = pairedProjectForAudit(audit, config, &invalid);
      if (invalid || !project.has_value()) {
        throw std::runtime_error("repository is not paired with this configured server; " +
                                 (invalid ? "inspect its " + config.remote_name + " remote"
                                          : "ckgit link NAME pairs it with a hosted project"));
      }
      std::cout << "Scope: requested repository on " << config.display_name << " ← " << config.server << "\n";
      add(audit, *project, nullptr);
    } catch (const std::exception& error) {
      std::cerr << "ckgit: cannot " << verb << " requested repository: " << error.what() << "\n";
      return kPartial;
    }
  } else {
    const auto inventory = managedInventory(config, InventoryScope{true, options.project});
    printManagedScope(inventory, config);
    if (options.project.has_value() && !inventory.projects.contains(*options.project)) {
      std::cerr << "ckgit: " << *options.project << " is not managed on this device; clone it or select an existing checkout with --repo PATH\n";
      return kPartial;
    }
    partial = !inventory.server_available;
    if (ServerAttempt::knownFailure() != nullptr) {
      std::cerr << "ckgit: nothing was " << (update ? "updated" : "fetched") << "; retry when the server is reachable\n";
      return kPartial;
    }
    for (const auto& [project, checkout] : inventory.projects) {
      if (options.project.has_value() && project != *options.project) continue;
      if (!checkout.audit.has_value()) {
        printUnavailableCheckout(project, checkout);
        partial = true;
        continue;
      }
      add(*checkout.audit, project, &inventory.server);
    }
  }
  const auto transfers = static_cast<std::size_t>(
      std::count_if(plans.begin(), plans.end(), [](const IncomingPlan& plan) { return !plan.transfer.empty(); }));
  const SharedConnection connection(config, options.dry_run ? 0 : transfers);
  for (const auto& plan : plans) partial = runIncoming(plan, config, options, update) != 0 || partial;
  return partial ? kPartial : 0;
}

int fetchCommand(const std::vector<std::string>& arguments) { return incomingCommand(arguments, false); }
int updateCommand(const std::vector<std::string>& arguments) { return incomingCommand(arguments, true); }
