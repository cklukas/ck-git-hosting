// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace, after the shared client
// helpers. `ckgit ci`: read-only CI inspection and run cancellation over the
// restricted SSH control channel (docs/protocol/01-ssh-and-control-v1.md), and
// offline workflow linting. Enabling CI, reruns, triggers, and secrets stay
// with ckgit-admin on the server.

constexpr std::size_t kCiListDefaultLimit = 20;
constexpr std::chrono::seconds kCiWatchDefaultInterval{5};
constexpr std::chrono::seconds kCiLogFollowInterval{2};
// A watch survives this many consecutive failed polls (a brief network or
// server hiccup) before it gives up.
constexpr int kCiWatchPollAttempts = 3;

// The options and positionals of one `ckgit ci` subcommand, already validated
// and normalized by the shared command schema.
struct CiOptions {
  std::optional<std::filesystem::path> config_path;
  std::optional<std::string> project;
  std::optional<std::string> job;
  std::optional<std::string> rev;
  std::optional<std::string> dashboard_url;
  std::filesystem::path into{"."};
  std::size_t limit{kCiListDefaultLimit};
  std::chrono::seconds interval{kCiWatchDefaultInterval};
  bool all{false};
  bool enabled_only{false};
  bool json{false};
  bool follow{false};
  bool yes{false};
  bool dry_run{false};
  std::vector<std::string> positional;
};

// A number the command schema has already checked, including its range.
std::uint64_t schemaNumber(const std::string& text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) throw std::invalid_argument("invalid number " + text);
  return value;
}

CiOptions parseCiOptions(const std::vector<std::string>& arguments) {
  CiOptions options;
  bool positional_only = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const std::string& argument = arguments[index];
    const bool has_value = index + 1 < arguments.size();
    if (positional_only) {
      options.positional.push_back(argument);
    } else if (argument == "--") {
      positional_only = true;
    } else if (argument == "--config" && has_value) {
      options.config_path = ckgit::pathFromUtf8(arguments[++index]);
    } else if (argument == "--project" && has_value) {
      options.project = arguments[++index];
    } else if (argument == "--job" && has_value) {
      options.job = arguments[++index];
    } else if (argument == "--rev" && has_value) {
      options.rev = arguments[++index];
    } else if (argument == "--dashboard-url" && has_value) {
      options.dashboard_url = arguments[++index];
    } else if (argument == "--into" && has_value) {
      options.into = ckgit::pathFromUtf8(arguments[++index]);
    } else if (argument == "--limit" && has_value) {
      options.limit = static_cast<std::size_t>(schemaNumber(arguments[++index]));
    } else if (argument == "--interval" && has_value) {
      options.interval = std::chrono::seconds(schemaNumber(arguments[++index]));
    } else if (argument == "--all") {
      options.all = true;
    } else if (argument == "--enabled") {
      options.enabled_only = true;
    } else if (argument == "--json") {
      options.json = true;
    } else if (argument == "--follow") {
      options.follow = true;
    } else if (argument == "--yes") {
      options.yes = true;
    } else if (argument == "--dry-run") {
      options.dry_run = true;
    } else {
      options.positional.push_back(argument);
    }
  }
  return options;
}

// A failure the server reported as `error <code> <message>`.
class ControlReplyError : public std::runtime_error {
 public:
  ControlReplyError(std::string code, const std::string& message) : std::runtime_error(message), code_(std::move(code)) {}
  const std::string& code() const { return code_; }

 private:
  std::string code_;
};

// An older server that does not know the operation at all.
class UnsupportedOperationError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Runs one control operation and returns its `ok` reply. A daemon error is
// raised as ControlReplyError; a refusal by an older server's SSH dispatcher,
// which does not know the operation, is raised as UnsupportedOperationError
// and says so instead of an opaque denial. `action` completes "could not ..."
// for any other failure.
std::string checkedControlReply(const ckgit::ClientConfig& config, std::string_view operation,
                                const std::vector<std::string>& arguments, std::string_view action) {
  const auto result = controlRpc(config, operation, arguments);
  if (result.exit_code == 0 && !result.timed_out && !result.output_truncated) return result.output;
  if (!result.timed_out && !result.output_truncated && result.output.rfind("error ", 0) == 0) {
    const std::string line = result.output.substr(0, result.output.find('\n'));
    const std::size_t space = line.find(' ', 6);
    throw ControlReplyError(line.substr(6, space == std::string::npos ? std::string::npos : space - 6),
                       space == std::string::npos ? line : line.substr(space + 1));
  }
  if (result.output.find("denied: command is not an allowed") != std::string::npos) {
    throw UnsupportedOperationError("the server at " + config.server + " does not offer " + std::string(operation) +
                                    "; upgrade ck-git-hosting on the server to this client's version");
  }
  throw std::runtime_error("could not " + std::string(action) + " on " + config.server + " (" +
                           describeProcessFailure(result, kControlTimeout) + ")");
}

std::string ciControlReply(const ckgit::ClientConfig& config, std::string_view operation,
                           const std::vector<std::string>& arguments) {
  return checkedControlReply(config, operation, arguments, "query CI");
}

// Server-supplied text (refs, details, step names, notes) reaches a terminal:
// control characters, C1 controls, and the non-ASCII bytes of text that is not
// valid UTF-8 are shown as '?', so no escape sequence is passed through.
std::string terminalText(std::string_view text) {
  const bool utf8 = ckgit::isValidUtf8(text);
  std::string shown;
  shown.reserve(text.size());
  for (std::size_t index = 0; index < text.size(); ++index) {
    const auto byte = static_cast<unsigned char>(text[index]);
    const bool c1_control = utf8 && byte == 0xc2 && index + 1 < text.size() &&
                            static_cast<unsigned char>(text[index + 1]) <= 0x9f;
    if (c1_control) {
      shown += '?';
      ++index;
    } else if (byte < 0x20 || byte == 0x7f || (!utf8 && byte >= 0x80)) {
      shown += '?';
    } else {
      shown += static_cast<char>(byte);
    }
  }
  return shown;
}

// The same text as a JSON string body: escaped, and valid UTF-8.
std::string jsonText(std::string_view text) {
  if (ckgit::isValidUtf8(text)) return jsonEscape(std::string(text));
  std::string ascii(text);
  for (auto& character : ascii) {
    if (static_cast<unsigned char>(character) >= 0x80) character = '?';
  }
  return jsonEscape(ascii);
}

std::string ciRefLabel(const std::string& ref) {
  if (ref.rfind("refs/heads/", 0) == 0) return ref.substr(11);
  if (ref.rfind("refs/tags/", 0) == 0) return ref.substr(10);
  return ref;
}

std::string ciStepLabel(const ckgit::CiStepResult& step, std::size_t index) {
  return step.name.empty() ? "step " + std::to_string(index) : terminalText(step.name);
}

std::string ciStepOutcome(const ckgit::CiStepResult& step) {
  return (step.timed_out ? std::string("timed out") : "exit " + std::to_string(step.exit_code)) +
         (step.output_truncated ? ", log truncated" : "");
}

std::string_view ciStepIcon(const ckgit::CiStepResult& step) {
  if (step.timed_out) return ckgit::ciRunStatusIcon(ckgit::CiRunStatus::Timeout);
  return ckgit::ciRunStatusIcon(step.exit_code == 0 ? ckgit::CiRunStatus::Success : ckgit::CiRunStatus::Failure);
}

std::string padded(std::string text, std::size_t width) {
  if (text.size() < width) text.append(width - text.size(), ' ');
  return text;
}

// Selects the hosted project: --project, or the project the current
// repository's configured remote pairs with. std::nullopt after explaining
// what to pass instead.
std::optional<std::string> resolveCiProject(const ckgit::ClientConfig& config, const CiOptions& options) {
  if (options.project.has_value()) return options.project;
  std::optional<ckgit::RepositoryAudit> audit;
  try {
    audit = ckgit::inspectRepository(".");
  } catch (const std::exception&) {
    std::cerr << "ckgit: not inside a Git repository; pass --project NAME\n";
    return std::nullopt;
  }
  bool invalid = false;
  const auto project = pairedProjectForAudit(*audit, config, &invalid);
  if (!project.has_value()) {
    std::cerr << "ckgit: " << ckgit::pathToUtf8(audit->path) << " is not paired with a project on " << config.server
              << (invalid ? " (its " + config.remote_name + " remote is unsafe or ambiguous)" : "")
              << "; pass --project NAME\n";
  }
  return project;
}

// Explains a CI reply error in terms of the request and returns exit 1.
int reportControlReplyError(const ControlReplyError& error, const std::string& project, const std::string& run) {
  if (error.code() == "noproject") {
    std::cerr << "ckgit: " << project << " is not a hosted project\n";
  } else if (error.code() == "norun") {
    std::cerr << "ckgit: " << project << " has no CI run " << run << "\n";
  } else {
    std::cerr << "ckgit: the server refused the request: " << terminalText(error.what()) << "\n";
  }
  return 1;
}

ckgit::CiStatusReport fetchCiStatus(const ckgit::ClientConfig& config, const std::string& project) {
  auto report = ckgit::parseCiStatusControlResponse(ciControlReply(config, "ci-status", {project}));
  if (report.projects.size() != 1 || report.projects.front().project_name != project) {
    throw std::runtime_error("CI status response names a different project");
  }
  return report;
}

ckgit::CiRunReport fetchCiRun(const ckgit::ClientConfig& config, const std::string& project,
                              const std::string& run_id) {
  auto report = ckgit::parseCiRunControlResponse(ciControlReply(config, "ci-run", {project, run_id}), project);
  if (report.run.run_id != run_id) throw std::runtime_error("CI run response describes a different run");
  return report;
}

// The runner and attempt of a run, or nothing from a server older than the
// `ci-placement` operation; the run's detail line then keeps the placement
// note that server folds into it.
std::optional<ckgit::CiRunPlacement> fetchCiPlacement(const ckgit::ClientConfig& config, const std::string& project,
                                                      const std::string& run_id) {
  try {
    return ckgit::parseCiPlacementControlResponse(ciControlReply(config, "ci-placement", {project, run_id}));
  } catch (const UnsupportedOperationError&) {
    return std::nullopt;
  }
}

std::optional<ckgit::CiJobsReport> fetchCiJobs(const ckgit::ClientConfig& config,
    const std::string& project, const std::string& run_id) {
  try {
    // `ci-jobs2` also says which jobs are optional; a server older than it
    // answers `ci-jobs`, whose jobs then all read as required.
    std::optional<ckgit::CiJobsReport> report;
    try {
      report = ckgit::parseCiJobsControlResponse(ciControlReply(config, "ci-jobs2", {project, run_id}), true);
    } catch (const UnsupportedOperationError&) {
      report = ckgit::parseCiJobsControlResponse(ciControlReply(config, "ci-jobs", {project, run_id}));
    }
    if (report->parent_run_id != run_id) throw std::runtime_error("CI jobs response describes a different workflow");
    return report;
  } catch (const UnsupportedOperationError&) { return std::nullopt; }
}

// Why runs wait, how their publication stands, and what they repeat
// (`ci-run-info`, `ci-status-info`); empty from a server older than these.
ckgit::CiInfoReport fetchCiInfo(const ckgit::ClientConfig& config, std::string_view operation,
                                const std::vector<std::string>& arguments) {
  try {
    return ckgit::parseCiInfoControlResponse(ciControlReply(config, operation, arguments));
  } catch (const UnsupportedOperationError&) {
    return {};
  }
}

// Why this job (or this run of a single job) has not started.
std::string ciWaitText(const ckgit::CiRunInfo* info, const std::string& run_id) {
  if (info != nullptr) {
    for (const auto& wait : info->waits)
      if (wait.run_id == run_id) return terminalText(ckgit::describeCiWait(wait.reasons));
  }
  return "waiting for a runner";
}

// One line for a whole run that does not go on: the first of its jobs that
// waits for something else than another job of the run. Empty when one of them
// is running, or the server does not say.
std::string ciRunWaitText(const ckgit::CiRunRecord& run, const ckgit::CiRunInfo* info) {
  if (info == nullptr || run.status != ckgit::CiRunStatus::Pending) return {};
  for (const auto& wait : info->waits) {
    if (wait.reasons.front().kind == ckgit::CiWaitKind::kNeededJob) continue;
    return (wait.job.empty() ? std::string() : wait.job + ": ") + terminalText(ckgit::describeCiWait(wait.reasons));
  }
  return {};
}

std::string ciPublicationText(const ckgit::CiPublicationState& publication) {
  if (publication.attempts == 0) return "the results are being published";
  return "attempt " + std::to_string(publication.attempts) + " of " +
         std::to_string(ckgit::kMaximumCiPublicationAttempts) + " to publish the results failed: " +
         terminalText(publication.error) + "; the next one follows at " +
         ckgit::formatUtcTimestamp(publication.next_epoch_seconds);
}

// Where a workflow job is, for `ci show`: its runner, or why it has none.
std::string ciJobPlacementText(const ckgit::CiWorkflowJobSummary& job, const ckgit::CiRunInfo* info) {
  if (job.status == ckgit::CiRunStatus::Pending) return ciWaitText(info, job.run_id);
  if (!job.placement.runner.empty()) return job.placement.runner;
  return "not started";
}

// --- text and JSON renderings ------------------------------------------------

std::string ciWaitsJson(const std::vector<ckgit::CiJobWait>& waits) {
  std::string json = "[";
  for (std::size_t i = 0; i < waits.size(); ++i) {
    const auto& wait = waits[i];
    json += std::string(i == 0 ? "" : ",") + "{\"run_id\":\"" + wait.run_id + "\",\"job\":" +
            (wait.job.empty() ? std::string("null") : "\"" + wait.job + "\"") + ",\"queued_epoch\":" +
            std::to_string(wait.queued_epoch_seconds) + ",\"reasons\":[";
    for (std::size_t j = 0; j < wait.reasons.size(); ++j) {
      const auto& reason = wait.reasons[j];
      json += std::string(j == 0 ? "" : ",") + "{\"kind\":\"" + std::string(ckgit::ciWaitKindName(reason.kind)) +
              "\",\"text\":\"" + jsonText(reason.text) + "\",\"run_id\":" +
              (reason.run_id.empty() ? std::string("null") : "\"" + reason.run_id + "\"") + ",\"job\":" +
              (reason.job.empty() ? std::string("null") : "\"" + reason.job + "\"") + ",\"labels\":[";
      for (std::size_t k = 0; k < reason.labels.size(); ++k)
        json += std::string(k == 0 ? "" : ",") + "\"" + reason.labels[k] + "\"";
      json += "],\"runners\":[";
      for (std::size_t k = 0; k < reason.runners.size(); ++k) {
        const auto& runner = reason.runners[k];
        json += std::string(k == 0 ? "" : ",") + "{\"name\":\"" + runner.name + "\",\"state\":\"" + runner.state +
                "\",\"since_epoch\":" + std::to_string(runner.since_epoch_seconds) + ",\"busy_with\":" +
                (runner.busy_with.empty() ? std::string("null") : "\"" + runner.busy_with + "\"") + "}";
      }
      json += "]}";
    }
    json += "]}";
  }
  return json + "]";
}

// `info` is null when the server does not report it; its members are then null.
std::string ciRunJson(const ckgit::CiRunRecord& run, std::size_t completed_steps, std::uint64_t now,
                      const ckgit::CiRunInfo* info) {
  const auto display = ckgit::ciRunDisplayAt(run, now);
  return "{\"run_id\":\"" + run.run_id + "\",\"status\":\"" + std::string(ckgit::ciRunStatusName(run.status)) +
         "\",\"display_status\":\"" + std::string(display.name) + "\",\"active\":" +
         (display.active ? "true" : "false") + ",\"ref\":\"" + jsonText(run.ref) + "\",\"commit\":\"" +
         run.commit_id + "\",\"started_epoch\":" + std::to_string(run.started_epoch_seconds) +
         ",\"finished_epoch\":" + std::to_string(run.finished_epoch_seconds) +
         ",\"heartbeat_epoch\":" + std::to_string(run.heartbeat_epoch_seconds) +
         ",\"duration_seconds\":" + std::to_string(display.seconds) +
         ",\"completed_steps\":" + std::to_string(completed_steps) +
         ",\"queued_epoch\":" + (info ? std::to_string(run.queued_epoch_seconds) : "null") +
         ",\"waited_seconds\":" + (info ? std::to_string(display.waited_seconds) : "null") +
         ",\"rerun_of\":" + (info && !run.rerun_of.empty() ? "\"" + run.rerun_of + "\"" : "null") +
         ",\"waiting\":" + (info ? ciWaitsJson(info->waits) : "null") + "}";
}

// One run as a status or list line: icon and display status, ref, commit,
// start, timing, and id, judged at the server's time `now`.
std::string ciRunLine(const ckgit::CiRunRecord& run, std::uint64_t now) {
  const auto display = ckgit::ciRunDisplayAt(run, now);
  const std::string timing = ckgit::ciRunTiming(display);
  const std::string started =
      run.started_epoch_seconds != 0 ? ckgit::relativeTimeAt(run.started_epoch_seconds, now) : "-";
  std::string line = std::string(display.icon) + " " + padded(std::string(display.name), 12) +
                     padded(terminalText(ciRefLabel(run.ref)), 18) + padded(run.commit_id.substr(0, 12), 14) +
                     padded(started, 17) + padded(timing.empty() ? "-" : timing, 12) + run.run_id;
  // Summary records do not distinguish workflow parents from executable jobs.
  // A completed-step count therefore cannot identify a currently running step.
  return line;
}

// The runs `ci status` reports: the newest, and the newest still live (pending,
// or running with a fresh heartbeat), which may be the same run.
std::pair<const ckgit::CiRunSummary*, const ckgit::CiRunSummary*> ciLatestAndActive(
    const ckgit::CiProjectStatus& project, std::uint64_t now) {
  const ckgit::CiRunSummary* latest = project.runs.empty() ? nullptr : &project.runs.front();
  const auto active = std::find_if(project.runs.begin(), project.runs.end(), [&](const ckgit::CiRunSummary& summary) {
    return ckgit::ciRunDisplayAt(summary.run, now).active;
  });
  return {latest, active == project.runs.end() ? nullptr : &*active};
}

int ciStatusCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  ckgit::CiStatusReport report;
  std::map<std::string, ckgit::CiInfoReport> infos;
  const auto infoOf = [&](const std::string& name, const ckgit::CiRunRecord& run) -> const ckgit::CiRunInfo* {
    const auto found = infos.find(name);
    return found == infos.end() ? nullptr : ckgit::findCiRunInfo(found->second, run.run_id);
  };
  std::string project;
  if (options.enabled_only && !options.all) {
    std::cerr << "ckgit: --enabled selects among every hosted project; combine it with --all\n";
    return kUsage;
  }
  if (!options.all) {
    const auto selected = resolveCiProject(config, options);
    if (!selected.has_value()) return kUsage;
    project = *selected;
  }
  try {
    report = options.all ? ckgit::parseCiStatusControlResponse(ciControlReply(config, "ci-overview", {}))
                         : fetchCiStatus(config, project);
    // Across all projects only those with a run that is not over are asked.
    for (auto& status : report.projects) {
      const bool active = std::any_of(status.runs.begin(), status.runs.end(), [](const ckgit::CiRunSummary& summary) {
        return ckgit::ciRunStatusIsActive(summary.run.status);
      });
      if (options.all && !active) continue;
      auto info = fetchCiInfo(config, "ci-status-info", {status.project_name});
      for (auto& summary : status.runs) ckgit::applyCiRunInfo(info, summary.run);
      infos.emplace(status.project_name, std::move(info));
    }
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, project, {});
  }
  const std::uint64_t now = report.server_epoch_seconds;
  if (options.enabled_only) {
    std::erase_if(report.projects, [](const ckgit::CiProjectStatus& status) { return !status.ci_enabled; });
  }
  if (options.json) {
    std::cout << "{\"schema_version\":1,\"server_epoch\":" << now << ",\"projects\":[";
    for (std::size_t index = 0; index < report.projects.size(); ++index) {
      const auto& status = report.projects[index];
      const auto [latest, active] = ciLatestAndActive(status, now);
      std::cout << (index == 0 ? "" : ",") << "\n    {\"name\":\"" << status.project_name
                << "\",\"ci_enabled\":" << (status.ci_enabled ? "true" : "false") << ",\"latest\":"
                << (latest ? ciRunJson(latest->run, latest->completed_steps, now, infoOf(status.project_name, latest->run))
                            : "null") << ",\"active\":"
                << (active ? ciRunJson(active->run, active->completed_steps, now, infoOf(status.project_name, active->run))
                            : "null") << "}";
    }
    std::cout << "\n  ]}\n";
    return 0;
  }
  // Across every project, one without CI and without any run has nothing to
  // report beyond its name: those names share one closing line instead.
  std::vector<std::string> quiet;
  for (const auto& status : report.projects) {
    if (options.all && !status.ci_enabled && status.runs.empty()) {
      quiet.push_back(status.project_name);
      continue;
    }
    std::cout << status.project_name << ": CI " << (status.ci_enabled ? "enabled" : "disabled")
              << (status.ci_enabled || options.all ? "" : " (an administrator enables it with ckgit-admin on the server)")
              << "\n";
    const auto [latest, active] = ciLatestAndActive(status, now);
    if (latest == nullptr) {
      std::cout << "  no runs recorded\n";
      continue;
    }
    const auto print = [&](const char* label, const ckgit::CiRunRecord& run) {
      std::cout << label << ciRunLine(run, now) << "\n";
      const auto* info = infoOf(status.project_name, run);
      if (const auto waiting = ciRunWaitText(run, info); !waiting.empty()) std::cout << "          " << waiting << "\n";
      if (info != nullptr && info->publication)
        std::cout << "          " << ciPublicationText(*info->publication) << "\n";
    };
    print("  latest  ", latest->run);
    if (active != nullptr && active != latest) print("  active  ", active->run);
  }
  if (!quiet.empty()) {
    std::cout << "CI disabled, no runs (" << quiet.size() << "):";
    std::size_t column = 80;  // wrap the names like a paragraph
    for (std::size_t index = 0; index < quiet.size(); ++index) {
      const std::string name = quiet[index] + (index + 1 < quiet.size() ? "," : "");
      if (column + 1 + name.size() > 78) {
        std::cout << "\n ";
        column = 1;
      }
      std::cout << " " << name;
      column += 1 + name.size();
    }
    std::cout << "\n";
  }
  if (report.projects.empty()) {
    std::cout << (options.enabled_only ? "No hosted project has CI enabled on " : "No hosted projects on ")
              << config.server << ".\n";
  }
  return 0;
}

int ciListCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  ckgit::CiStatusReport report;
  ckgit::CiInfoReport info;
  try {
    report = fetchCiStatus(config, *project);
    info = fetchCiInfo(config, "ci-status-info", {*project});
    for (auto& summary : report.projects.front().runs) ckgit::applyCiRunInfo(info, summary.run);
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, *project, {});
  }
  const std::uint64_t now = report.server_epoch_seconds;
  auto runs = report.projects.front().runs;
  if (runs.size() > options.limit) runs.resize(options.limit);
  if (options.json) {
    std::cout << "{\"schema_version\":1,\"project\":\"" << *project << "\",\"ci_enabled\":"
              << (report.projects.front().ci_enabled ? "true" : "false") << ",\"server_epoch\":" << now
              << ",\"runs\":[";
    for (std::size_t index = 0; index < runs.size(); ++index) {
      std::cout << (index == 0 ? "" : ",") << "\n    " << ciRunJson(runs[index].run, runs[index].completed_steps, now,
                                                                       ckgit::findCiRunInfo(info, runs[index].run.run_id));
    }
    std::cout << "\n  ]}\n";
    return 0;
  }
  if (runs.empty()) {
    std::cout << "No CI runs recorded for " << *project << ".\n";
    return 0;
  }
  std::cout << "   " << padded("STATUS", 12) << padded("REF", 18) << padded("COMMIT", 14) << padded("STARTED", 17)
            << padded("DURATION", 12) << "RUN\n";
  for (const auto& summary : runs) std::cout << ciRunLine(summary.run, now) << "\n";
  return 0;
}

void printCiArtifacts(const std::vector<ckgit::CiArtifactRecord>& artifacts) {
  for (const auto& artifact : artifacts) {
    std::cout << "  " << padded(artifact.name, 20);
    if (!artifact.note.empty()) {
      std::cout << "not stored: " << terminalText(artifact.note) << "\n";
      continue;
    }
    const std::string expiry = artifact.expires_epoch_seconds == 0
                                   ? "kept"
                                   : "expires " + ckgit::formatUtcTimestamp(artifact.expires_epoch_seconds);
    std::cout << padded(ckgit::formatBytes(artifact.bytes), 12) << "sha256 "
              << (artifact.sha256.empty() ? "unknown" : artifact.sha256) << "  " << expiry << "\n";
  }
}

std::string ciArtifactsJson(const std::vector<ckgit::CiArtifactRecord>& artifacts) {
  std::string json = "[";
  for (std::size_t index = 0; index < artifacts.size(); ++index) {
    const auto& artifact = artifacts[index];
    json += std::string(index == 0 ? "" : ",") + "{\"name\":\"" + artifact.name + "\",\"bytes\":" +
            std::to_string(artifact.bytes) + ",\"sha256\":" +
            (artifact.sha256.empty() ? std::string("null") : "\"" + artifact.sha256 + "\"") +
            ",\"created_epoch\":" + std::to_string(artifact.created_epoch_seconds) + ",\"expires_epoch\":" +
            (artifact.expires_epoch_seconds == 0 ? std::string("null")
                                                 : std::to_string(artifact.expires_epoch_seconds)) +
            ",\"note\":\"" + jsonText(artifact.note) + "\"}";
  }
  return json + "]";
}

int ciShowCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  const std::string& run_id = options.positional.at(0);
  ckgit::CiRunReport report;
  std::optional<ckgit::CiRunPlacement> placement;
  std::optional<ckgit::CiJobsReport> jobs;
  ckgit::CiInfoReport infos;
  try {
    report = fetchCiRun(config, *project, run_id);
    infos = fetchCiInfo(config, "ci-run-info", {*project, run_id});
    ckgit::applyCiRunInfo(infos, report.run);
    placement = fetchCiPlacement(config, *project, run_id);
    jobs = fetchCiJobs(config, *project, run_id);
    try {
      report.run.execution = ckgit::parseCiExecutionControlResponse(ciControlReply(config, "ci-execution", {*project, run_id}));
    } catch (const UnsupportedOperationError&) { /* older server: unknown */ }
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, *project, run_id);
  }
  if (placement.has_value()) report.run.detail = ckgit::strippedCiPlacementDetail(report.run.detail, *placement);
  const auto& run = report.run;
  const auto* info = ckgit::findCiRunInfo(infos, run_id);
  const std::uint64_t now = report.server_epoch_seconds;
  const auto display = ckgit::ciRunDisplayAt(run, now);
  const bool workflow = jobs && !jobs->jobs.empty();
  const bool running_step = display.name == "running" && !workflow;
  if (options.json) {
    std::cout << "{\"schema_version\":1,\"project\":\"" << *project << "\",\"server_epoch\":" << now
              << ",\"run\":" << ciRunJson(run, run.steps.size(), now, info) << ",\"detail\":\"" << jsonText(run.detail)
              << "\",\"runner\":"
              << (placement.has_value() && !placement->runner.empty() ? "\"" + placement->runner + "\"" : "null")
              << ",\"attempt\":" << (placement.has_value() ? std::to_string(placement->attempt) : "null")
              << ",\"steps\":[";
    for (std::size_t index = 0; index < run.steps.size(); ++index) {
      const auto& step = run.steps[index];
      std::cout << (index == 0 ? "" : ",") << "\n    {\"index\":" << index << ",\"name\":\"" << jsonText(step.name)
                << "\",\"exit_code\":" << step.exit_code << ",\"timed_out\":" << (step.timed_out ? "true" : "false")
                << ",\"output_truncated\":" << (step.output_truncated ? "true" : "false") << ",\"running\":false}";
    }
    if (running_step) {
      std::cout << (run.steps.empty() ? "" : ",") << "\n    {\"index\":" << run.steps.size()
                << ",\"name\":null,\"exit_code\":null,\"timed_out\":false,\"output_truncated\":false,\"running\":true}";
    }
    std::cout << "\n  ],\"execution\":";
    if (run.execution) {
      const auto& execution = *run.execution;
      std::cout << "{\"source\":\"runner\",\"platform\":\"" << execution.platform
                << "\",\"architecture\":\"" << execution.architecture << "\",\"isolation\":\"" << execution.isolation
                << "\",\"network\":\"" << execution.network << "\",\"memory_bytes\":" << execution.memory_bytes
                << ",\"process_limit\":" << execution.process_limit << ",\"step_timeout_seconds\":" << execution.timeout_seconds << "}";
    } else std::cout << "null";
    std::cout << ",\"artifacts\":" << ciArtifactsJson(run.artifacts) << ",\"jobs\":[";
    if (jobs) for (std::size_t i = 0; i < jobs->jobs.size(); ++i) {
      const auto& job = jobs->jobs[i];
      std::cout << (i ? "," : "") << "{\"name\":\"" << job.name << "\",\"optional\":" << (job.optional ? "true" : "false")
                << ",\"run_id\":\"" << job.run_id
                << "\",\"status\":\"" << ckgit::ciRunStatusName(job.status) << "\",\"runner\":"
                << (job.placement.runner.empty() ? "null" : "\"" + job.placement.runner + "\"")
                << ",\"attempt\":" << job.placement.attempt << ",\"runs_on\":[";
      for (std::size_t j = 0; j < job.runs_on.size(); ++j)
        std::cout << (j ? "," : "") << "\"" << job.runs_on[j] << "\"";
      std::cout << "]}";
    }
    std::cout << "],\"publication\":";
    if (info != nullptr && info->publication) {
      std::cout << "{\"attempts\":" << info->publication->attempts << ",\"next_epoch\":"
                << info->publication->next_epoch_seconds << ",\"error\":\"" << jsonText(info->publication->error) << "\"}";
    } else {
      std::cout << "null";
    }
    std::cout << ",\"linked_runs\":[";
    for (std::size_t i = 0; info != nullptr && i < info->linked.size(); ++i)
      std::cout << (i ? "," : "") << "{\"run_id\":\"" << info->linked[i].run_id << "\",\"status\":\""
                << ckgit::ciRunStatusName(info->linked[i].status) << "\"}";
    std::cout << "]}\n";
    return 0;
  }
  const std::string timing = ckgit::ciRunTiming(display);
  std::cout << "Run " << run.run_id << " of " << *project << "\n"
            << "  status:    " << display.icon << " " << display.name << "\n"
            << "  ref:       " << terminalText(run.ref) << "\n"
            << "  commit:    " << run.commit_id << "\n";
  if (run.queued_epoch_seconds != 0 && run.started_epoch_seconds == 0) {
    std::cout << "  queued:    " << ckgit::formatUtcTimestamp(run.queued_epoch_seconds) << " ("
              << ckgit::relativeTimeAt(run.queued_epoch_seconds, now) << ")\n";
  }
  if (run.started_epoch_seconds != 0) {
    std::cout << "  started:   " << ckgit::formatUtcTimestamp(run.started_epoch_seconds) << " ("
              << ckgit::relativeTimeAt(run.started_epoch_seconds, now) << ")\n";
  }
  if (!display.active && run.finished_epoch_seconds != 0) {
    std::cout << "  finished:  " << ckgit::formatUtcTimestamp(run.finished_epoch_seconds) << "\n";
  }
  if (!timing.empty()) std::cout << "  " << (display.active ? "elapsed:   " : "duration:  ") << timing << "\n";
  if (const auto waited = ckgit::ciRunWaitTiming(display); !waited.empty())
    std::cout << "  waited:    " << waited << "\n";
  if (!workflow && run.status == ckgit::CiRunStatus::Pending)
    std::cout << "  waiting:   " << ciWaitText(info, run_id) << "\n";
  if (info != nullptr && info->publication) std::cout << "  results:   " << ciPublicationText(*info->publication) << "\n";
  if (!run.rerun_of.empty()) std::cout << "  repeats:   run " << run.rerun_of << "\n";
  if (info != nullptr) {
    for (const auto& other : info->linked) {
      if (other.run_id != run.rerun_of)
        std::cout << "  " << (run.rerun_of.empty() ? "repeated by " : "see also    ") << "run " << other.run_id << " ("
                  << ckgit::ciRunStatusName(other.status) << ")\n";
    }
  }
  if (placement.has_value() && !workflow) {
    std::cout << "  runner:    "
              << (placement->runner.empty() ? std::string("not yet claimed")
                  : placement->runner == ckgit::kCiPrimaryRunnerName ? std::string("primary (the server's own runner)")
                                                                     : placement->runner)
              << (placement->attempt > 1 ? ", attempt " + std::to_string(placement->attempt) : std::string()) << "\n";
  }
  if (run.execution) {
    const auto& execution = *run.execution;
    std::cout << "  execution: " << execution.platform << "/" << execution.architecture << ", " << execution.isolation
              << ", network " << execution.network << " (runner-reported)\n"
              << "  limits:    memory " << (execution.memory_bytes ? ckgit::formatBytes(execution.memory_bytes) : "not configured")
              << ", processes " << (execution.process_limit ? std::to_string(execution.process_limit) : "not configured")
              << ", step timeout " << (execution.timeout_seconds ? std::to_string(execution.timeout_seconds) + "s" : "not configured") << "\n";
  }
  if (!run.detail.empty()) std::cout << "  detail:    " << terminalText(run.detail) << "\n";
  if (display.name == "interrupted") {
    std::cout << "  note:      the runner stopped reporting progress; the next runner sweep settles the status\n";
  }
  if (workflow) {
    std::cout << "Jobs:\n";
    for (const auto& job : jobs->jobs)
      std::cout << "  " << job.name << (job.optional ? " [optional]" : "") << "  "
                << ckgit::ciRunStatusName(job.status) << "  [" << ckgit::formatCiLabelList(job.runs_on) << "]  "
                << ciJobPlacementText(job, info) << "  attempt " << job.placement.attempt << "  " << job.run_id << "\n";
    if (!run.artifacts.empty()) { std::cout << "Artifacts:\n"; printCiArtifacts(run.artifacts); }
    return 0;
  }
  std::cout << "Steps:\n";
  for (std::size_t index = 0; index < run.steps.size(); ++index) {
    const auto& step = run.steps[index];
    std::cout << "  " << padded(std::to_string(index), 4) << ciStepIcon(step) << " "
              << padded(ciStepLabel(step, index), 24) << ciStepOutcome(step) << "\n";
  }
  if (running_step) {
    std::cout << "  " << padded(std::to_string(run.steps.size()), 4)
              << ckgit::ciRunStatusIcon(ckgit::CiRunStatus::Running) << " running\n";
  } else if (run.steps.empty()) {
    std::cout << "  none" << (display.name == "pending" ? " yet" : "") << "\n";
  }
  if (!run.artifacts.empty()) {
    std::cout << "Artifacts:\n";
    printCiArtifacts(run.artifacts);
  }
  return 0;
}

int ciArtifactsCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  const std::string& run_id = options.positional.at(0);
  ckgit::CiRunReport report;
  try {
    report = fetchCiRun(config, *project, run_id);
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, *project, run_id);
  }
  if (options.json) {
    std::cout << "{\"schema_version\":1,\"project\":\"" << *project << "\",\"run_id\":\"" << run_id
              << "\",\"artifacts\":" << ciArtifactsJson(report.run.artifacts) << "}\n";
    return 0;
  }
  if (report.run.artifacts.empty()) {
    std::cout << "Run " << run_id << " of " << *project << " has no artifacts.\n";
    return 0;
  }
  printCiArtifacts(report.run.artifacts);
  return 0;
}

int ciDownloadCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  const std::string& run_id = options.positional.at(0);
  const std::string& name = options.positional.at(1);
  std::error_code directory_error;
  if (!std::filesystem::is_directory(options.into, directory_error)) {
    std::cerr << "ckgit: --into " << ckgit::pathToUtf8(options.into) << " is not a directory\n";
    return 1;
  }
  ckgit::CiRunReport report;
  try {
    report = fetchCiRun(config, *project, run_id);
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, *project, run_id);
  }
  const auto& artifacts = report.run.artifacts;
  const auto artifact = std::find_if(artifacts.begin(), artifacts.end(),
                                     [&](const ckgit::CiArtifactRecord& candidate) { return candidate.name == name; });
  if (artifact == artifacts.end()) {
    std::cerr << "ckgit: run " << run_id << " has no artifact named " << name;
    if (!artifacts.empty()) {
      std::cerr << "; it has:";
      for (const auto& candidate : artifacts) std::cerr << " " << candidate.name;
    }
    std::cerr << "\n";
    return 1;
  }
  if (!artifact->note.empty()) {
    std::cerr << "ckgit: artifact " << name << " was not stored: " << terminalText(artifact->note) << "\n";
    return 1;
  }
  const auto destination = downloadVerifiedDashboardAsset(
      config, options.dashboard_url, "/project/" + *project + "/ci/" + run_id + "/artifacts/" + name,
      artifact->bytes, options.into, name + ".tar", artifact->sha256, "run " + run_id + " artifact " + name);
  if (!destination.has_value()) return 1;
  std::cout << "Downloaded " << name << " of run " << run_id << " to " << ckgit::pathToUtf8(*destination) << " ("
            << artifact->bytes << " bytes, sha256 " << (artifact->sha256.empty() ? "unverified" : "verified") << ").\n";
  return 0;
}

// Fetches one chunk of a step's log. Errors are ControlReplyError as for any query.
ckgit::CiLogChunk fetchCiLogChunk(const ckgit::ClientConfig& config, const std::string& project,
                                  const std::string& run_id, std::size_t step, std::uint64_t offset) {
  return ckgit::parseCiLogControlResponse(
      ciControlReply(config, "ci-log", {project, run_id, std::to_string(step), std::to_string(offset)}), offset);
}

bool ciStatusFailed(ckgit::CiRunStatus status) {
  return status == ckgit::CiRunStatus::Failure || status == ckgit::CiRunStatus::Timeout ||
         status == ckgit::CiRunStatus::Error;
}

// Prints the log of a run of a single job, or of one job of a workflow.
int printCiLog(const ckgit::ClientConfig& config, const CiOptions& options, const std::string& project_name,
               const std::string& run_id) {
  const std::string* const project = &project_name;
  const bool explicit_step = options.positional.size() > 1;
  try {
    auto report = fetchCiRun(config, *project, run_id);
    // The default is the running step, which follows the completed ones; of a
    // finished run the step that failed (steps for cleaning up may follow it),
    // otherwise the last one.
    const bool recorded_active = ckgit::ciRunStatusIsActive(report.run.status);
    if (!explicit_step && !recorded_active && report.run.steps.empty()) {
      std::cerr << "ckgit: run " << run_id << " ran no steps (" << ckgit::ciRunStatusName(report.run.status)
                << (report.run.detail.empty() ? "" : ": " + terminalText(report.run.detail)) << ")\n";
      return 1;
    }
    std::size_t step = report.run.steps.size() - (recorded_active ? 0 : 1);
    for (std::size_t index = report.run.steps.size(); !recorded_active && index-- > 0;) {
      if (report.run.steps[index].exit_code == 0 && !report.run.steps[index].timed_out) continue;
      step = index;
      break;
    }
    if (explicit_step) step = static_cast<std::size_t>(schemaNumber(options.positional[1]));
    const auto heading = [&] {
      std::cerr << "--- step " << step
                << (step < report.run.steps.size() ? " (" + ciStepLabel(report.run.steps[step], step) + ")" : "")
                << " ---\n";
    };
    if (!explicit_step && (recorded_active || report.run.steps.size() > 1)) heading();
    std::uint64_t offset = 0;
    bool ended = false;
    while (true) {
      ckgit::CiLogChunk chunk;
      try {
        chunk = fetchCiLogChunk(config, *project, run_id, step, offset);
      } catch (const ControlReplyError& error) {
        if (options.follow && error.code() == "nolog") {
          report = fetchCiRun(config, *project, run_id);
          const bool live = ckgit::ciRunDisplayAt(report.run, report.server_epoch_seconds).active;
          if (live && step == report.run.steps.size()) {
            std::this_thread::sleep_for(kCiLogFollowInterval);
            continue;
          }
          if (!explicit_step && !live && report.run.steps.empty()) {
            std::cerr << "ckgit: run " << run_id << " ran no steps (" << ckgit::ciRunStatusName(report.run.status)
                      << (report.run.detail.empty() ? "" : ": " + terminalText(report.run.detail)) << ")\n";
            return 1;
          }
        }
        throw;
      }
      std::cout.write(chunk.bytes.data(), static_cast<std::streamsize>(chunk.bytes.size()));
      std::cout.flush();
      offset += chunk.bytes.size();
      ended = chunk.complete;
      if (chunk.complete) {
        if (!options.follow || explicit_step) break;
        // Advance to the next step while the run has one: completed already,
        // or about to run because the run is still live.
        report = fetchCiRun(config, *project, run_id);
        const bool live = ckgit::ciRunDisplayAt(report.run, report.server_epoch_seconds).active;
        if (step + 1 >= report.run.steps.size() && !(live && step + 1 == report.run.steps.size())) break;
        ++step;
        offset = 0;
        heading();
        continue;
      }
      if (chunk.bytes.size() == ckgit::kMaximumControlLogChunkBytes) continue;  // more is already written
      if (!options.follow) break;
      std::this_thread::sleep_for(kCiLogFollowInterval);
    }
    if (offset == 0 && !ended) {
      std::cerr << "ckgit: step " << step << " of run " << run_id << " has not written any output yet\n";
    }
    if (options.follow) {
      report = fetchCiRun(config, *project, run_id);
      const auto display = ckgit::ciRunDisplayAt(report.run, report.server_epoch_seconds);
      if (display.name == "interrupted") {
        std::cerr << "ckgit: run " << run_id << " stopped reporting progress (interrupted)\n";
      }
    }
    return 0;
  } catch (const ControlReplyError& error) {
    if (error.code() == "nolog") {
      std::cerr << "ckgit: run " << run_id << " has no log for that step\n";
      return 1;
    }
    return reportControlReplyError(error, *project, run_id);
  }
}

// The jobs of a workflow and how to choose one, for a command that needs one.
void printCiJobChoice(const std::vector<ckgit::CiWorkflowJobSummary>& jobs, const std::string& run_id,
                      const CiOptions& options, const std::string& project) {
  std::cerr << "ckgit: run " << run_id << " has several jobs; choose one with --job NAME:\n";
  for (const auto& job : jobs)
    std::cerr << "  " << ckgit::ciRunStatusIcon(job.status) << " " << padded(job.name, 24) << " "
              << ckgit::ciRunStatusName(job.status) << (job.optional ? " (optional)" : "") << "\n";
  std::cerr << "for example: ckgit ci log " << run_id << " --job " << jobs.front().name
            << (options.project.has_value() ? " --project " + project : "") << (options.follow ? " --follow" : "") << "\n";
}

int ciLogCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  const std::string& run_id = options.positional.at(0);
  const bool explicit_step = options.positional.size() > 1;
  try {
    auto jobs = options.job ? std::nullopt : fetchCiJobs(config, *project, run_id);
    if (!jobs || jobs->jobs.empty()) return printCiLog(config, options, *project, run_id);
    // A workflow has no steps of its own. The job that matters is the one that
    // is running, or else the one that failed.
    const auto with = [&](auto wanted) {
      std::vector<ckgit::CiWorkflowJobSummary> found;
      std::copy_if(jobs->jobs.begin(), jobs->jobs.end(), std::back_inserter(found), wanted);
      return found;
    };
    const auto announce = [&](const ckgit::CiWorkflowJobSummary& job) {
      std::cerr << "--- job " << job.name << " (" << ckgit::ciRunStatusName(job.status) << ") ---\n";
    };
    if (options.follow && !explicit_step) {
      // Follow one job after the other until the workflow is over. Of several
      // that run at the same time, the first is followed and the rest named.
      std::set<std::string> shown;
      std::string waiting;
      while (true) {
        const auto running = with([&](const auto& job) {
          return job.status == ckgit::CiRunStatus::Running && !shown.count(job.name);
        });
        if (!running.empty()) {
          announce(running.front());
          for (std::size_t i = 1; i < running.size(); ++i)
            std::cerr << "ckgit: job " << running[i].name << " is running, too; follow it with --job " << running[i].name
                      << "\n";
          shown.insert(running.front().name);
          printCiLog(config, options, *project, running.front().run_id);
          waiting.clear();
        } else {
          const auto report = fetchCiRun(config, *project, run_id);
          if (!ckgit::ciRunStatusIsActive(report.run.status)) break;
          const auto infos = fetchCiInfo(config, "ci-run-info", {*project, run_id});
          auto text = ciRunWaitText(report.run, ckgit::findCiRunInfo(infos, run_id));
          if (text.empty()) text = "waiting for the next job";
          if (text != waiting) std::cerr << "ckgit: " << text << "\n";
          waiting = std::move(text);
          std::this_thread::sleep_for(kCiLogFollowInterval);
        }
        jobs = fetchCiJobs(config, *project, run_id);
        if (!jobs) throw std::runtime_error("the server no longer reports the jobs of run " + run_id);
      }
      // What failed while another job was followed.
      for (const auto& job : with([&](const auto& item) { return ciStatusFailed(item.status) && !shown.count(item.name); })) {
        announce(job);
        printCiLog(config, options, *project, job.run_id);
        shown.insert(job.name);
      }
      if (shown.empty()) {
        printCiJobChoice(jobs->jobs, run_id, options, *project);
        return 1;
      }
      return 0;
    }
    auto relevant = with([](const auto& job) { return job.status == ckgit::CiRunStatus::Running; });
    if (relevant.empty())
      relevant = with([](const auto& job) { return ciStatusFailed(job.status) && !job.optional; });
    if (relevant.empty()) relevant = with([](const auto& job) { return ciStatusFailed(job.status); });
    if (jobs->jobs.size() == 1) relevant = jobs->jobs;
    if (relevant.size() != 1) {
      printCiJobChoice(relevant.empty() ? jobs->jobs : relevant, run_id, options, *project);
      return 1;
    }
    announce(relevant.front());
    return printCiLog(config, options, *project, relevant.front().run_id);
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, *project, run_id);
  }
}

// The run `ci watch` means when it is given none: the newest active one,
// otherwise the newest. Nothing when the project has no runs.
std::optional<std::string> defaultCiRun(const ckgit::ClientConfig& config, const std::string& project) {
  const auto status = fetchCiStatus(config, project);
  const auto [latest, active] = ciLatestAndActive(status.projects.front(), status.server_epoch_seconds);
  if (latest == nullptr) {
    std::cerr << "ckgit: " << project << " has no CI runs to watch\n";
    return std::nullopt;
  }
  return (active != nullptr ? active : latest)->run.run_id;
}

int ciWatchCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  std::string run_id;
  try {
    if (!options.positional.empty()) {
      run_id = options.positional.front();
    } else {
      const auto selected = defaultCiRun(config, *project);
      if (!selected) return 1;
      run_id = *selected;
    }
    auto report = fetchCiRun(config, *project, run_id);
    auto infos = fetchCiInfo(config, "ci-run-info", {*project, run_id});
    ckgit::applyCiRunInfo(infos, report.run);
    std::cout << "Watching run " << run_id << " of " << *project << " (" << terminalText(ciRefLabel(report.run.ref))
              << " " << report.run.commit_id.substr(0, 12) << ")\n" << std::flush;
    auto jobs = fetchCiJobs(config, *project, run_id);
    std::size_t printed_steps = 0;
    std::string last_jobs;
    std::string last_state;
    int failed_polls = 0;
    while (true) {
      const auto& run = report.run;
      const auto display = ckgit::ciRunDisplayAt(run, report.server_epoch_seconds);
      for (; printed_steps < run.steps.size(); ++printed_steps) {
        const auto& step = run.steps[printed_steps];
        std::cout << "  " << ciStepIcon(step) << " step " << printed_steps << " " << ciStepLabel(step, printed_steps)
                  << ": " << ciStepOutcome(step) << "\n";
      }
      const bool workflow = jobs && !jobs->jobs.empty();
      if (workflow) {
        std::string current_jobs;
        for (const auto& job : jobs->jobs) {
          current_jobs += "  job " + job.name + (job.optional ? " [optional]" : "") + ": " +
                          std::string(ckgit::ciRunStatusName(job.status));
          if (!job.placement.runner.empty()) current_jobs += " on " + job.placement.runner;
          else if (job.status == ckgit::CiRunStatus::Pending && !infos.runs.empty())
            current_jobs += ", " + ciWaitText(ckgit::findCiRunInfo(infos, run_id), job.run_id);
          current_jobs += " (attempt " + std::to_string(job.placement.attempt) + ")\n";
        }
        if (current_jobs != last_jobs) {
          std::cout << current_jobs;
          last_jobs = std::move(current_jobs);
        }
      }
      if (!display.active) {
        const std::string timing = ckgit::ciRunTiming(display);
        const std::string waited = ckgit::ciRunWaitTiming(display);
        std::cout << display.icon << " Run " << run_id << " " << display.name
                  << (timing.empty() ? "" : " after " + timing)
                  << (waited.empty() ? "" : " (and " + waited + " of waiting)")
                  << (run.detail.empty() ? "" : ": " + terminalText(run.detail)) << "\n";
        return run.status == ckgit::CiRunStatus::Success && display.name == "success" ? 0 : kRunUnsuccessful;
      }
      const std::string state = workflow ? "waiting for workflow jobs"
          : display.name == "pending" ? "queued, " + ciWaitText(ckgit::findCiRunInfo(infos, run_id), run_id)
          : jobs ? "running step " + std::to_string(run.steps.size()) : "running";
      if (state != last_state) {
        std::cout << "  " << display.icon << " " << state << "\n";
        last_state = state;
      }
      std::cout.flush();
      std::this_thread::sleep_for(options.interval);
      try {
        report = fetchCiRun(config, *project, run_id);
        infos = fetchCiInfo(config, "ci-run-info", {*project, run_id});
        ckgit::applyCiRunInfo(infos, report.run);
        if (workflow) jobs = fetchCiJobs(config, *project, run_id);
        failed_polls = 0;
      } catch (const ControlReplyError&) {
        throw;
      } catch (const std::exception& error) {
        if (++failed_polls >= kCiWatchPollAttempts) throw;
        std::cerr << "ckgit: warning: " << error.what() << "; retrying\n";
      }
    }
  } catch (const ControlReplyError& error) {
    return reportControlReplyError(error, *project, run_id);
  }
}

int ciCancelCommand(const ckgit::ClientConfig& config, const CiOptions& options) {
  const auto project = resolveCiProject(config, options);
  if (!project.has_value()) return kUsage;
  const std::string& run_id = options.positional.at(0);
  try {
    const auto report = fetchCiRun(config, *project, run_id);
    const auto& run = report.run;
    const auto display = ckgit::ciRunDisplayAt(run, report.server_epoch_seconds);
    const auto infos = fetchCiInfo(config, "ci-run-info", {*project, run_id});
    const auto* info = ckgit::findCiRunInfo(infos, run_id);
    const bool unpublished = info != nullptr && info->publication.has_value();
    if (!ckgit::ciRunStatusIsActive(run.status) && !unpublished) {
      std::cout << "Run " << run_id << " of " << *project << " already finished ("
                << ckgit::ciRunStatusName(run.status) << "); nothing to cancel.\n";
      return 0;
    }
    const auto jobs = fetchCiJobs(config, *project, run_id);
    std::cout << "Cancel run " << run_id << " of " << *project << " on " << config.server << ":\n"
              << "  status: " << display.icon << " " << display.name;
    std::size_t running = 0, waiting = 0;
    if (jobs && !jobs->jobs.empty()) {
      std::cout << "\n";
      for (const auto& job : jobs->jobs) {
        running += job.status == ckgit::CiRunStatus::Running;
        waiting += job.status == ckgit::CiRunStatus::Pending;
        std::cout << "  job:    " << ckgit::ciRunStatusIcon(job.status) << " " << job.name << " "
                  << ckgit::ciRunStatusName(job.status)
                  << (job.status == ckgit::CiRunStatus::Running && !job.placement.runner.empty()
                          ? " on " + job.placement.runner : std::string())
                  << "\n";
      }
    } else if (run.status == ckgit::CiRunStatus::Pending) {
      ++waiting;
      std::cout << " (" << ciWaitText(info, run_id) << ")\n";
    } else {
      ++running;
      std::cout << ", step " << run.steps.size() << " running\n";
    }
    std::cout << "  ref:    " << terminalText(ciRefLabel(run.ref)) << "\n  commit: " << run.commit_id << "\n";
    if (unpublished) {
      std::cout << "  Its jobs are over; " << ciPublicationText(*info->publication)
                << ".\n  Cancelling gives up publishing them.\n";
    }
    const bool workflow = jobs && !jobs->jobs.empty();
    if (running != 0)
      std::cout << (workflow ? "  Running jobs stop" : "  The runner stops the current step")
                << (workflow ? " at their runners' next check and are" : " at its next check and records the run as")
                << (workflow ? " recorded as cancelled.\n" : " cancelled.\n");
    if (waiting != 0)
      std::cout << (workflow ? "  Jobs no runner has started end at once.\n" : "  No runner has started it; it ends at once.\n");
    if (options.dry_run) {
      std::cout << "Preview only; nothing was cancelled.\n";
      return 0;
    }
    if (!confirmManagementPlan(options.yes, "Cancel this run?")) return 0;
    if (ciControlReply(config, "ci-cancel", {*project, run_id}) != "ok cancelling\n") {
      throw std::runtime_error("unexpected reply to the cancellation request");
    }
    std::cout << "Requested cancellation of run " << run_id << ". Follow it with ckgit ci watch " << run_id
              << (options.project.has_value() ? " --project " + *project : "") << ".\n";
    return 0;
  } catch (const ControlReplyError& error) {
    if (error.code() == "finished") {
      std::cout << "Run " << run_id << " finished before the cancellation arrived; nothing was cancelled.\n";
      return 0;
    }
    return reportControlReplyError(error, *project, run_id);
  }
}

// --- ci lint -------------------------------------------------------------------

// Reads the workflow to lint: the file PATH, PATH's (or the current
// repository's) .ckgit/ci.yml, or with --rev the blob committed there.
// Returns the content and names its source; throws with a readable reason.
std::pair<std::string, std::string> readLintWorkflow(const CiOptions& options) {
  const std::optional<std::filesystem::path> path =
      options.positional.empty()
          ? std::nullopt
          : std::optional<std::filesystem::path>(ckgit::pathFromUtf8(options.positional.front()));
  std::error_code error;
  if (path.has_value() && !std::filesystem::is_directory(*path, error)) {
    if (options.rev.has_value()) throw std::invalid_argument("--rev needs PATH to be a repository directory");
    std::ifstream file(*path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot read " + ckgit::pathToUtf8(*path));
    std::string content(ckgit::kMaximumCiWorkflowBytes + 1, '\0');
    file.read(content.data(), static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<std::size_t>(file.gcount()));
    return {content, ckgit::pathToUtf8(*path)};
  }
  const std::filesystem::path directory = path.value_or(".");
  const auto top = ckgit::runProcess({"git", "-C", ckgit::pathToUtf8(directory), "rev-parse", "--show-toplevel"});
  if (top.exit_code != 0 || top.timed_out || top.output.empty()) {
    throw std::runtime_error(ckgit::pathToUtf8(directory) + " is not inside a Git repository; pass a workflow file");
  }
  std::string top_line = top.output.substr(0, top.output.find('\n'));
  while (!top_line.empty() && top_line.back() == '\r') top_line.pop_back();
  const std::filesystem::path repository = ckgit::pathFromUtf8(top_line);
  const auto stripCr = [](std::string text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
      out.push_back(text[i]);
    }
    return out;
  };
  if (!options.rev.has_value()) {
    const std::filesystem::path workflow = repository / ".ckgit" / "ci.yml";
    std::ifstream file(workflow, std::ios::binary);
    if (!file) throw std::runtime_error(ckgit::pathToUtf8(workflow) + " does not exist; CI runs need .ckgit/ci.yml");
    std::string content(ckgit::kMaximumCiWorkflowBytes + 1, '\0');
    file.read(content.data(), static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<std::size_t>(file.gcount()));
    return {stripCr(std::move(content)), ckgit::pathToUtf8(workflow)};
  }
  const auto commit = ckgit::runProcess(
      {"git", "-C", ckgit::pathToUtf8(repository), "rev-parse", "--verify", "--quiet", *options.rev + "^{commit}"});
  std::string commit_id = commit.output.substr(0, commit.output.find('\n'));
  while (!commit_id.empty() && commit_id.back() == '\r') commit_id.pop_back();
  if (commit.exit_code != 0 || commit.timed_out || !ckgit::isValidObjectId(commit_id)) {
    throw std::runtime_error(*options.rev + " is not a commit in " + ckgit::pathToUtf8(repository));
  }
  ckgit::ProcessOptions blob_options;
  blob_options.timeout = std::chrono::seconds(20);
  blob_options.output_limit = ckgit::kMaximumCiWorkflowBytes + 1;
  const auto blob = ckgit::runProcess(
      {"git", "-C", ckgit::pathToUtf8(repository), "cat-file", "blob", commit_id + ":.ckgit/ci.yml"}, blob_options);
  if (blob.timed_out) {
    throw std::runtime_error("reading .ckgit/ci.yml at " + *options.rev + " timed out");
  }
  if (blob.exit_code != 0 && !blob.output_truncated) {
    throw std::runtime_error("commit " + commit_id.substr(0, 12) + " (" + *options.rev +
                             ") has no .ckgit/ci.yml; a push of it would be recorded as skipped");
  }
  return {stripCr(blob.output), ".ckgit/ci.yml at " + *options.rev + " (" + commit_id.substr(0, 12) + ")"};
}

// Shows the lines around a parse error that names one, `(line N)`.
void printLintContext(const std::string& content, const std::string& message) {
  const std::size_t marker = message.rfind("(line ");
  if (marker == std::string::npos) return;
  std::size_t line_number = 0;
  const auto [end, error] = std::from_chars(message.data() + marker + 6, message.data() + message.size(), line_number);
  if (error != std::errc{} || *end != ')' || line_number == 0) return;
  std::size_t current = 1;
  std::size_t start = 0;
  while (start <= content.size() && current <= line_number + 1) {
    const std::size_t newline = content.find('\n', start);
    const std::string_view line(content.data() + start,
                                (newline == std::string::npos ? content.size() : newline) - start);
    if (current + 1 >= line_number) {
      std::string shown;
      for (const char character : line) shown += character == '\t' ? std::string("\\t") : std::string(1, character);
      std::cerr << (current == line_number ? "> " : "  ") << padded(std::to_string(current), 5) << "| "
                << terminalText(shown) << "\n";
    }
    if (newline == std::string::npos) break;
    start = newline + 1;
    ++current;
  }
}

std::string joined(const std::vector<std::string>& values) {
  std::string text;
  for (const auto& value : values) text += (text.empty() ? "" : ", ") + value;
  return text;
}

// "2026-12-24 03:15" of an epoch time, in UTC as schedules are.
std::string scheduleTime(std::uint64_t epoch_seconds) {
  const std::chrono::sys_seconds time{std::chrono::seconds(epoch_seconds)};
  const auto day = std::chrono::floor<std::chrono::days>(time);
  const std::chrono::year_month_day date(day);
  const std::chrono::hh_mm_ss clock(time - day);
  char text[64];
  std::snprintf(text, sizeof(text), "%04d-%02u-%02u %02d:%02d", static_cast<int>(date.year()),
                static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()),
                static_cast<int>(clock.hours().count()), static_cast<int>(clock.minutes().count()));
  return text;
}

int ciLintCommand(const CiOptions& options) {
  std::string content;
  std::string source;
  try {
    std::tie(content, source) = readLintWorkflow(options);
  } catch (const std::invalid_argument& error) {
    std::cerr << "ckgit: " << error.what() << "\n";
    return kUsage;
  } catch (const std::exception& error) {
    std::cerr << "ckgit: " << error.what() << "\n";
    return 1;
  }
  ckgit::CiWorkflow workflow;
  try {
    workflow = ckgit::parseCiWorkflow(content);
  } catch (const std::exception& error) {
    std::cerr << source << ": invalid: " << terminalText(error.what()) << "\n";
    printLintContext(content, error.what());
    return 1;
  }
  std::cout << source << ": valid (version " << workflow.version << ")\n";
  std::string triggers;
  if (workflow.triggers_default_branch) triggers = "the repository's default branch";
  else if (!workflow.branches.empty()) triggers = "branches " + joined(workflow.branches);
  else triggers = "no branches";
  triggers += workflow.tags.empty() ? "; no tags"
              : workflow.tags == std::vector<std::string>{"*"} ? "; every tag (a release)"
                                                              : "; tags " + joined(workflow.tags) + " (releases)";
  std::cout << "  triggers: " << terminalText(triggers) << "\n";
  const auto now = static_cast<std::uint64_t>(std::time(nullptr));
  for (const auto& expression : workflow.schedules) {
    std::vector<std::string> times;
    for (const auto time : ckgit::CiCron::parse(expression)->next(now, 3)) times.push_back(scheduleTime(time));
    std::cout << "  schedule: " << terminalText(expression) << " (next: "
              << (times.empty() ? "never; no such date exists" : joined(times) + " UTC") << ")\n";
  }
  if (!workflow.runs_on.empty()) {
    std::cout << "  runs on: a runner labelled " << ckgit::formatCiLabelList(workflow.runs_on) << "\n";
  }
  std::cout << "  jobs: " << workflow.jobs.size() << "\n";
  for (const auto& job : workflow.jobs) {
    std::cout << "    " << terminalText(job.name) << (job.optional ? " [optional]" : "") << ": " << job.steps.size()
              << (job.steps.size() == 1 ? " step" : " steps");
    if (job.timeout_minutes != 0) std::cout << ", at most " << job.timeout_minutes << " min";
    if (job.artifact.has_value()) {
      const unsigned days = job.artifact->retention_days;
      std::cout << "; artifact " << terminalText(job.artifact->name) << " ("
                << terminalText(joined(job.artifact->paths)) << (days != 0 ? "; " + std::to_string(days) + " days" : "")
                << (job.artifact->condition == ckgit::CiStepCondition::OnFailure ? "; when the job failed"
                    : job.artifact->condition == ckgit::CiStepCondition::Always ? "; also when the job failed"
                                                                                : "")
                << ")";
    }
    std::cout << "\n";
  }
  if (!workflow.sisters.empty()) {
    std::vector<std::string> sisters;
    for (const auto& sister : workflow.sisters) {
      sisters.push_back(sister.ref.empty() ? sister.name : sister.name + " @ " + sister.ref);
    }
    std::cout << "  sisters: " << terminalText(joined(sisters)) << "\n";
  }
  if (!workflow.caches.empty()) {
    std::vector<std::string> caches;
    for (const auto& cache : workflow.caches) {
      caches.push_back(cache.env.empty() ? cache.name : cache.name + " (" + joined(cache.env) + ")");
    }
    std::cout << "  caches: " << terminalText(joined(caches)) << "\n";
  }
  if (workflow.pages_path.has_value()) {
    std::cout << "  pages: " << terminalText(*workflow.pages_path) << " (published by default-branch builds)\n";
  }
  // What only the server knows, named for this workflow.
  std::vector<std::string> unchecked;
  if (workflow.triggers_default_branch || workflow.pages_path.has_value()) {
    unchecked.push_back("which branch is the repository's default branch on the server");
  }
  if (!workflow.sisters.empty()) unchecked.push_back("whether the sister projects exist on the server");
  if (!workflow.runs_on.empty()) unchecked.push_back("whether a registered runner carries those labels");
  unchecked.push_back("the server's limits (step timeout, log and artifact sizes, retention cap, network policy)");
  std::cout << "Not checked locally: " << joined(unchecked) << ".\n";
  return 0;
}

int ciCommand(const std::vector<std::string>& arguments) {
  if (arguments.empty()) {
    printUsage(std::cerr);
    return kUsage;
  }
  const std::string& subcommand = arguments.front();
  CiOptions options = parseCiOptions(std::vector<std::string>(arguments.begin() + 1, arguments.end()));
  if (subcommand == "lint") {
    // Lint stays usable without a server configuration, but an explicit or
    // existing default configuration still selects the local Git executable.
    const auto path = options.config_path ? *options.config_path : defaultClientConfigPath();
    std::error_code error;
    if (options.config_path || std::filesystem::is_regular_file(path, error))
      (void)loadConfiguredClient(path);
    return ciLintCommand(options);
  }
  const auto config = loadConfiguredClient(resolveConfigPath(options.config_path));
  try {
    if (options.job) {
      const auto project = resolveCiProject(config, options);
      if (!project) return kUsage;
      if (options.positional.empty()) {  // `ci watch --job NAME`
        const auto run_id = defaultCiRun(config, *project);
        if (!run_id) return 1;
        options.positional.push_back(*run_id);
      }
      const auto jobs = fetchCiJobs(config, *project, options.positional.at(0));
      if (!jobs) throw std::runtime_error("the server does not support workflow job selection; upgrade the server");
      const auto selected = std::find_if(jobs->jobs.begin(), jobs->jobs.end(),
          [&](const auto& job) { return job.name == *options.job; });
      if (selected == jobs->jobs.end()) throw std::runtime_error("workflow has no job named " + *options.job);
      options.project = *project;
      options.positional[0] = selected->run_id;
    }
    if (subcommand == "status") return ciStatusCommand(config, options);
    if (subcommand == "list") return ciListCommand(config, options);
    if (subcommand == "show") return ciShowCommand(config, options);
    if (subcommand == "log") return ciLogCommand(config, options);
    if (subcommand == "watch") return ciWatchCommand(config, options);
    if (subcommand == "artifacts") return ciArtifactsCommand(config, options);
    if (subcommand == "download") return ciDownloadCommand(config, options);
    if (subcommand == "cancel") return ciCancelCommand(config, options);
  } catch (const std::exception& error) {
    std::cerr << "ckgit: " << error.what() << "\n";
    return 1;
  }
  printUsage(std::cerr);
  return kUsage;
}
