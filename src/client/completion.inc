// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace, after ci.inc. Answers the
// generated shell completion scripts: names that belong at the cursor, one per
// line. A key press must neither wait nor print an error, so branches come
// from the repository, the server's names are kept for a while beside the
// configuration, and every failure means offering nothing.

// Names of one kind, remembered for `lifetime`. An old answer is better than
// none, so it is used when the server does not answer, and then the server is
// left alone for the same time.
std::vector<std::string> rememberedNames(const ckgit::ClientConfig& config, const std::string& key,
                                         std::chrono::seconds lifetime,
                                         const std::function<std::vector<std::string>()>& ask) {
  const auto directory = config.config_directory / "completion";
  const auto file = directory / key;
  std::vector<std::string> names;
  std::error_code error;
  const auto written = std::filesystem::last_write_time(file, error);
  const bool known = !error;
  if (known) {
    std::ifstream input(file, std::ios::binary);
    for (std::string line; names.size() < 20000 && std::getline(input, line);) names.push_back(line);
    const auto age = std::filesystem::file_time_type::clock::now() - written;
    if (age >= std::filesystem::file_time_type::duration::zero() && age < lifetime) return names;
  }
  try {
    names = ask();
  } catch (const std::exception&) {
    // Offline: keep the old names.
  }
  std::filesystem::create_directory(directory, error);
  const auto fresh = directory / (key + ".new-" + std::to_string(std::random_device{}()));
  {
    std::ofstream output(fresh, std::ios::binary | std::ios::trunc);
    for (const auto& name : names) output << name << "\n";
  }
  std::filesystem::rename(fresh, file, error);
  if (error) std::filesystem::remove(fresh, error);
  return names;
}

std::vector<std::string> namesFor(const ckgit::CompletionRequest& request, const ckgit::ClientConfig& config) {
  using Kind = ckgit::CompletionRequest::Kind;
  // The control channel's own timeouts are made for commands, not for a key
  // press.
  const auto ask = [&](std::string_view operation, const std::vector<std::string>& arguments) {
    if (!ckgit::isValidControlOperation(operation, arguments)) throw std::invalid_argument("not a server name");
    std::string line = "ckgit-rpc 1 " + std::string(operation);
    for (const auto& argument : arguments) line += " " + argument;
    const auto result = ckgit::runProcess({"ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=2", "-o", "RequestTTY=no",
                                           "-o", "ClearAllForwardings=yes", config.server, line},
                                          std::chrono::seconds(3), ckgit::kMaximumControlResponseBytes + 4096);
    if (result.exit_code != 0 || result.timed_out || result.output_truncated) throw std::runtime_error("no answer");
    return result.output;
  };
  const auto lines = [](const std::string& reply) {
    std::vector<std::string> records;
    std::istringstream input(reply);
    for (std::string line; std::getline(input, line);) records.push_back(line);
    if (!records.empty()) records.erase(records.begin());  // the "ok ..." line
    return records;
  };
  const auto pairedProject = [&]() -> std::string {
    if (request.project.has_value()) return *request.project;
    const auto audit = ckgit::inspectRepository(ckgit::pathFromUtf8(request.repository.value_or(".")));
    bool invalid = false;
    return pairedProjectForAudit(audit, config, &invalid).value_or("");
  };
  if (request.kind == Kind::kProjects) {
    return rememberedNames(config, "projects", std::chrono::minutes(5), [&] { return lines(ask("list-projects", {})); });
  }
  if (request.kind == Kind::kBranches) {
    std::vector<std::string> names;
    const auto tracking = "refs/remotes/" + config.remote_name + "/";
    const auto listed = ckgit::runProcess({"git", "-C", request.repository.value_or("."), "for-each-ref",
                                           "--format=%(refname)", "refs/heads/", tracking},
                                          std::chrono::seconds(5));  // somebody waits at the prompt
    if (listed.exit_code != 0 || listed.timed_out) return names;
    std::istringstream input(listed.output);
    for (std::string line; std::getline(input, line);) {
      const auto name = line.rfind(tracking, 0) == 0 ? line.substr(tracking.size())
                        : line.rfind("refs/heads/", 0) == 0 ? line.substr(11) : std::string{};
      if (!name.empty() && name != "HEAD") names.push_back(name);
    }
    return names;
  }
  const auto project = pairedProject();
  if (!ckgit::isValidProjectName(project)) return {};
  if (request.kind == Kind::kRuns) {
    return rememberedNames(config, "runs-" + project, std::chrono::seconds(15), [&] {
      std::vector<std::string> names;
      const auto report = ckgit::parseCiStatusControlResponse(ask("ci-status", {project}));
      for (const auto& summary : report.projects.at(0).runs) names.push_back(summary.run.run_id);
      return names;
    });
  }
  if (request.kind == Kind::kJobs && request.run.has_value() && ckgit::isValidCiId(*request.run)) {
    return rememberedNames(config, "jobs-" + *request.run, std::chrono::minutes(5), [&] {
      std::vector<std::string> names;
      for (const auto& job : ckgit::parseCiJobsControlResponse(ask("ci-jobs", {project, *request.run})).jobs) {
        names.push_back(job.name);
      }
      return names;
    });
  }
  return {};
}

int completeCommand(const std::vector<std::string>& arguments) {
  try {
    const auto request = ckgit::completionRequest(arguments);
    if (request.kind == ckgit::CompletionRequest::Kind::kNone) return 0;
    const auto config = loadConfiguredClient(resolveConfigPath(
        request.config_path.has_value() ? std::optional(ckgit::pathFromUtf8(*request.config_path)) : std::nullopt));
    const auto found = namesFor(request, config);
    // Some shells insert the text as it is, so only names without a meaning to
    // any shell are offered.
    const auto plain = [](const std::string& name) {
      return !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char character) {
        return std::isalnum(character) != 0 || character == '.' || character == '_' || character == '-' ||
               character == '/' || character == '+';
      });
    };
    for (const auto& name : std::set<std::string>(found.begin(), found.end())) {
      if (plain(name) && name.rfind(request.prefix, 0) == 0) std::cout << name << "\n";
    }
  } catch (const std::exception&) {
    // Nothing to offer.
  }
  return 0;
}
