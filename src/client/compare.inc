// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace. How each branch and tag of a
// checkout relates to the paired server, computed only from what this device
// has: `status`, `branches`, `sync`, and `update` all decide from this.

// Inspection must describe the stored history. Replacement objects and grafts
// could make diverged commits look like a fast-forward, a status run may
// rewrite the index even for a preview, and in a partial clone a question
// about a missing commit would silently download it.
class HistoryInspection {
 public:
  HistoryInspection() {
    try {
      set("GIT_OPTIONAL_LOCKS", "0");
      set("GIT_NO_REPLACE_OBJECTS", "1");
      set("GIT_NO_LAZY_FETCH", "1");
      set("GIT_GRAFT_FILE", "/dev/null");
      // Git warns even about an empty explicitly selected graft file. Shared
      // audits capture stderr together with porcelain output, so suppress this
      // notice for every Git child, without discarding existing config pairs.
      unsigned count = 0;
      const auto configured = getEnvUtf8("GIT_CONFIG_COUNT");
      if (configured.has_value() && !configured->empty()) {
        const std::string& value = *configured;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), count);
        if (error != std::errc{} || end != value.data() + value.size() || count > 10000) {
          throw std::runtime_error("invalid GIT_CONFIG_COUNT; inspect the Git environment before retrying");
        }
      }
      set("GIT_CONFIG_KEY_" + std::to_string(count), "advice.graftFileDeprecated");
      set("GIT_CONFIG_VALUE_" + std::to_string(count), "false");
      set("GIT_CONFIG_COUNT", std::to_string(count + 1));
    } catch (...) {
      restore();
      throw;
    }
  }
  ~HistoryInspection() { restore(); }
  HistoryInspection(const HistoryInspection&) = delete;
  HistoryInspection& operator=(const HistoryInspection&) = delete;

 private:
  void set(const std::string& name, const std::string& value) {
    environment_.emplace_back(name, getEnvUtf8(name.c_str()));
    if (setenv(name.c_str(), value.c_str(), 1) != 0) throw std::runtime_error("could not configure safe Git inspection");
  }
  void restore() const {
    for (auto entry = environment_.rbegin(); entry != environment_.rend(); ++entry) {
      if (entry->second.has_value()) setenv(entry->first.c_str(), entry->second->c_str(), 1);
      else unsetenv(entry->first.c_str());
    }
  }
  std::vector<std::pair<std::string, std::optional<std::string>>> environment_;
};

constexpr std::chrono::seconds kInspectionTimeout{120};

ckgit::ProcessResult inspectGit(const std::filesystem::path& path, const std::vector<std::string>& arguments) {
  std::vector<std::string> command{"git", "--no-optional-locks", "-C", ckgit::pathToUtf8(path)};
  command.insert(command.end(), arguments.begin(), arguments.end());
  return ckgit::runProcess(command, kInspectionTimeout, kTransferOutputLimit);
}

std::string inspectionOutput(const ckgit::ProcessResult& result, std::string_view operation) {
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
    throw std::runtime_error(std::string(operation) + " (" + describeProcessFailure(result, kInspectionTimeout) + ")");
  }
  auto output = result.output;
  while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
  return output;
}

enum class RefState {
  kEqual,
  kAhead,        // the server has an ancestor: an upload brings it up to date
  kBehind,       // the server has a descendant: a fast-forward brings this up to date
  kDiverged,     // each side has commits the other lacks
  kServerNewer,  // the server's commit is not on this device yet
  kLocalOnly,
  kServerOnly,
  kTagDiffers,
};

const char* refStateName(RefState state) {
  switch (state) {
    case RefState::kEqual: return "equal";
    case RefState::kAhead: return "ahead";
    case RefState::kBehind: return "behind";
    case RefState::kDiverged: return "diverged";
    case RefState::kServerNewer: return "server-newer";
    case RefState::kLocalOnly: return "local-only";
    case RefState::kServerOnly: return "server-only";
    case RefState::kTagDiffers: return "tag-differs";
  }
  return "unknown";
}

struct ComparedRef {
  std::string name;  // full, refs/heads/... or refs/tags/...
  RefState state{RefState::kEqual};
  std::string local_object_id;
  std::string server_object_id;
  // Commits only this side and only the server's side has. For kServerNewer
  // the server's count is unknown, and `ahead` counts the commits that were
  // not on the server when this checkout last heard from it.
  std::size_t ahead{0};
  std::size_t behind{0};
  // For kServerNewer: this device never learned the server's state of the
  // branch, so nothing shows which local commits are already there.
  bool never_fetched{false};

  bool isBranch() const { return name.rfind("refs/heads/", 0) == 0; }
  std::string shortName() const { return name.substr(isBranch() ? 11 : 10); }
  // Neither an upload nor a fast-forward settles it: a person has to look.
  bool needsDecision() const {
    return state == RefState::kDiverged || state == RefState::kTagDiffers ||
           (state == RefState::kServerNewer && (ahead != 0 || never_fetched));
  }
};

struct RefComparison {
  std::vector<ComparedRef> refs;  // sorted by name

  std::size_t count(RefState state) const {
    return static_cast<std::size_t>(
        std::count_if(refs.begin(), refs.end(), [&](const ComparedRef& ref) { return ref.state == state; }));
  }
  bool any(RefState state) const { return count(state) != 0; }
  bool needsDecision() const {
    return std::any_of(refs.begin(), refs.end(), [](const ComparedRef& ref) { return ref.needsDecision(); });
  }
  std::size_t mismatched() const {
    return count(RefState::kAhead) + count(RefState::kBehind) + count(RefState::kDiverged) +
           count(RefState::kServerNewer) + count(RefState::kTagDiffers);
  }
};

// The commits among `ids` this device has, asked with as few processes as the
// command line allows.
std::set<std::string> presentCommits(const std::filesystem::path& path, const std::set<std::string>& ids) {
  constexpr std::size_t kIdsPerProcess = 200;
  std::set<std::string> present;
  for (auto next = ids.begin(); next != ids.end();) {
    std::vector<std::string> arguments{"rev-list", "--no-walk=unsorted", "--ignore-missing"};
    for (std::size_t count = 0; count < kIdsPerProcess && next != ids.end(); ++count) arguments.push_back(*next++);
    std::istringstream lines(inspectionOutput(inspectGit(path, arguments), "could not look up the server's commits"));
    for (std::string line; std::getline(lines, line);) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) present.insert(line);
    }
  }
  return present;
}

// Commits reachable from only one of two commits this device has.
std::pair<std::size_t, std::size_t> countApart(const std::filesystem::path& path, const std::string& left,
                                               const std::string& right) {
  const auto output = inspectionOutput(inspectGit(path, {"rev-list", "--left-right", "--count", left + "..." + right, "--"}),
                                       "could not compare local and server history");
  std::istringstream fields(output);
  std::pair<std::size_t, std::size_t> counts;
  if (!(fields >> counts.first >> counts.second)) throw std::runtime_error("Git returned an invalid commit count");
  return counts;
}

const std::string* trackingTip(const ckgit::RepositoryAudit& audit, const std::string& remote_name,
                               const std::string& branch) {
  const auto name = "refs/remotes/" + remote_name + "/" + branch;
  const auto found = std::find_if(audit.tracking.begin(), audit.tracking.end(),
                                  [&](const ckgit::RefTip& ref) { return ref.name == name; });
  return found == audit.tracking.end() ? nullptr : &found->object_id;
}

// Whether writing this name would write another reference instead, because it
// is only a symbolic one. Git follows it silently, even to a local branch.
bool isSymbolicDestination(const ckgit::RepositoryAudit& audit, const std::string& destination) {
  if (std::find(audit.symbolic_tracking.begin(), audit.symbolic_tracking.end(), destination) !=
      audit.symbolic_tracking.end()) {
    return true;
  }
  const auto direct = [&](const std::vector<ckgit::RefTip>& refs) {
    return std::any_of(refs.begin(), refs.end(), [&](const ckgit::RefTip& ref) { return ref.name == destination; });
  };
  if (direct(audit.tracking)) return false;
  // A ref listing omits a symbolic ref that points at nothing, and Git would
  // create the branch it names. Only a loose ref file can hold one, except in
  // the newer single-file ref storage, where Git has to be asked.
  std::error_code error;
  if (std::filesystem::exists(audit.common_directory / "reftable", error)) {
    const auto result = inspectGit(audit.path, {"symbolic-ref", "--quiet", destination});
    if (result.timed_out || result.output_truncated || (result.exit_code != 0 && result.exit_code != 1)) {
      throw std::runtime_error("could not inspect fetch destination " + destination + " (" +
                               describeProcessFailure(result, kInspectionTimeout) + ")");
    }
    return result.exit_code == 0;
  }
  std::ifstream loose(audit.common_directory / ckgit::pathFromUtf8(destination), std::ios::binary);
  std::string content;
  return loose && std::getline(loose, content) && content.rfind("ref:", 0) == 0;
}

// Compares the checkout with the server's branches and tags. Equal tips cost
// nothing; a differing branch costs one Git process for its commit counts.
RefComparison compareWithServer(const ckgit::RepositoryAudit& audit, const ckgit::ClientConfig& config,
                                const std::vector<ckgit::RefTip>& server_refs) {
  RefComparison comparison;
  std::set<std::string> wanted;
  for (auto& status : ckgit::compareRefTips(localRefTips(audit), server_refs)) {
    ComparedRef ref{std::move(status.name), RefState::kEqual, std::move(status.local_object_id),
                    std::move(status.server_object_id), 0, 0, false};
    switch (status.relation) {
      case ckgit::RefRelation::kEqual: break;
      case ckgit::RefRelation::kLocalOnly: ref.state = RefState::kLocalOnly; break;
      case ckgit::RefRelation::kServerOnly: ref.state = RefState::kServerOnly; break;
      case ckgit::RefRelation::kMismatched:
        ref.state = ref.isBranch() ? RefState::kServerNewer : RefState::kTagDiffers;
        if (ref.isBranch()) wanted.insert(ref.server_object_id);
        break;
    }
    comparison.refs.push_back(std::move(ref));
  }
  if (wanted.empty()) return comparison;
  const auto present = presentCommits(audit.path, wanted);
  for (auto& ref : comparison.refs) {
    if (ref.state != RefState::kServerNewer) continue;
    if (present.contains(ref.server_object_id)) {
      std::tie(ref.ahead, ref.behind) = countApart(audit.path, ref.local_object_id, ref.server_object_id);
      ref.state = ref.behind == 0 ? RefState::kAhead : ref.ahead == 0 ? RefState::kBehind : RefState::kDiverged;
      continue;
    }
    // The server's commit is unknown here, so whether the branches diverged
    // cannot be known either. What the last contact left behind still tells
    // which local commits the server had then.
    const auto* known = trackingTip(audit, config.remote_name, ref.shortName());
    if (known == nullptr) ref.never_fetched = true;
    else if (*known != ref.local_object_id) ref.ahead = countApart(audit.path, ref.local_object_id, *known).first;
  }
  return comparison;
}

std::string counted(std::size_t count, const std::string& singular, const std::string& plural = {}) {
  return std::to_string(count) + " " + (count == 1 ? singular : plural.empty() ? singular + "s" : plural);
}

// How one branch or tag stands, for people: "2 ahead", "diverged (...)".
std::string describeRef(const ComparedRef& ref) {
  switch (ref.state) {
    case RefState::kEqual: return "up to date";
    case RefState::kAhead: return std::to_string(ref.ahead) + " ahead";
    case RefState::kBehind: return std::to_string(ref.behind) + " behind";
    case RefState::kDiverged:
      return "diverged (" + std::to_string(ref.ahead) + " here, " + std::to_string(ref.behind) + " on the server)";
    case RefState::kServerNewer:
      // Nothing of the server's branch was ever here to compare with.
      if (ref.never_fetched) return "differs from the server; ckgit fetch shows by how much";
      return "server has newer commits" +
             (ref.ahead != 0 ? ", " + std::to_string(ref.ahead) + " only here" : std::string{});
    case RefState::kLocalOnly: return "only here";
    case RefState::kServerOnly: return "only on the server";
    case RefState::kTagDiffers: return "tag differs";
  }
  return {};
}
