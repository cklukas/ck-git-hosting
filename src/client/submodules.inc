// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace. A project with submodules
// only names their commits; whoever clones it needs those commits from
// somewhere. An upload therefore says which of them the server does not have.

struct SubmoduleLink {
  std::string path;
  std::string url;
  std::string commit;
};

// The submodules of the checked-out commit.
std::vector<SubmoduleLink> committedSubmodules(const ckgit::RepositoryAudit& audit) {
  std::error_code error;
  if (audit.head_commit.empty() || !std::filesystem::is_regular_file(audit.path / ".gitmodules", error)) return {};
  const auto configured = inspectGit(audit.path, {"config", "--blob", audit.head_commit + ":.gitmodules", "--null",
                                                  "--get-regexp", "^submodule\\..*\\.(path|url)$"});
  // Not committed yet, or without a usable entry: nothing an upload names.
  if (configured.exit_code != 0 || configured.timed_out || configured.output_truncated) return {};
  std::map<std::string, SubmoduleLink> by_name;
  for (std::size_t start = 0; start < configured.output.size();) {
    const auto end = std::min(configured.output.find('\0', start), configured.output.size());
    const auto entry = configured.output.substr(start, end - start);
    start = end + 1;
    const auto newline = entry.find('\n');
    const auto dot = entry.rfind('.', newline);
    if (newline == std::string::npos || dot == std::string::npos) continue;
    auto& link = by_name[entry.substr(0, dot)];
    (entry.compare(dot, newline - dot, ".path") == 0 ? link.path : link.url) = entry.substr(newline + 1);
  }
  std::vector<SubmoduleLink> links;
  for (auto& [name, link] : by_name) {
    if (!link.path.empty() && links.size() < 200) links.push_back(std::move(link));
  }
  if (links.empty()) return links;
  std::vector<std::string> arguments{"--literal-pathspecs", "ls-tree", "-z", audit.head_commit, "--"};
  for (const auto& link : links) arguments.push_back(link.path);
  const auto tree = inspectionOutput(inspectGit(audit.path, arguments), "could not read the submodule commits");
  for (std::size_t start = 0; start < tree.size();) {
    const auto end = std::min(tree.find('\0', start), tree.size());
    const auto entry = tree.substr(start, end - start);  // 160000 commit <id>\t<path>
    start = end + 1;
    const auto tab = entry.find('\t');
    if (entry.rfind("160000 commit ", 0) != 0 || tab == std::string::npos) continue;
    for (auto& link : links) {
      if (link.path == entry.substr(tab + 1)) link.commit = entry.substr(14, tab - 14);
    }
  }
  std::erase_if(links, [](const SubmoduleLink& link) { return link.commit.empty(); });
  return links;
}

// The hosted project a submodule address leads to, for the server's own
// addresses and for one written relative to the project ("../library.git").
std::optional<std::string> submoduleProject(const ckgit::ClientConfig& config, const std::string& url) {
  std::string name;
  if (url.rfind("../", 0) == 0) {
    name = url.substr(3);
    while (!name.empty() && name.back() == '/') name.pop_back();
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".git") == 0) name.resize(name.size() - 4);
    return ckgit::isValidProjectName(name) ? std::optional<std::string>(name) : std::nullopt;
  }
  return ckgit::projectForConfiguredServerRemote(ckgit::parseRemoteUrl(config.remote_name, url), config);
}

// Branches and tags of the projects that submodules come from; nothing for a
// project the server does not have.
using HostedSubmodules = std::map<std::string, std::optional<std::vector<ckgit::RefTip>>>;

// What is wrong with one submodule for those who will clone the project; empty
// if its commit is on the server.
std::string submoduleProblem(const ckgit::ClientConfig& config, const ckgit::RepositoryAudit& audit,
                             const SubmoduleLink& link, HostedSubmodules* hosted) {
  const auto project = submoduleProject(config, link.url);
  if (!project.has_value()) {
    return "comes from " + ckgit::parseRemoteUrl("submodule", link.url).display_url + ", not from " + config.server +
           "; whoever clones this project needs access to that address";
  }
  if (!hosted->contains(*project)) {
    try {
      hosted->emplace(*project, fetchServerRefs(config, *project));
    } catch (const ControlReplyError&) {
      hosted->emplace(*project, std::nullopt);
    }
  }
  const auto& refs = hosted->at(*project);
  if (!refs.has_value()) return "project " + *project + " is not hosted on " + config.server + "; publish it as well";
  std::set<std::string> tips;
  for (const auto& ref : *refs) tips.insert(ref.object_id);
  if (tips.contains(link.commit)) return {};
  const auto folder = audit.path / ckgit::pathFromUtf8(link.path);
  std::error_code error;
  if (!std::filesystem::exists(folder / ".git", error)) {
    return "whether " + *project + " on " + config.server +
           " has this commit cannot be checked, because the submodule is not checked out here";
  }
  // Reachable from what the server has, as far as this device knows it.
  auto wanted = tips;
  wanted.insert(link.commit);
  auto present = presentCommits(folder, wanted);
  if (present.erase(link.commit) != 0 && !present.empty()) {
    std::vector<std::string> arguments{"rev-list", "--max-count=1", link.commit, "--not"};
    for (const auto& tip : present) {
      if (arguments.size() < 204) arguments.push_back(tip);
    }
    if (inspectionOutput(inspectGit(folder, arguments), "could not compare it with the server").empty()) return {};
  }
  return "this commit is not known to be on " + config.server + " (" + *project + "); sync the submodule as well";
}

// One line per submodule commit the server is not known to have, or that could
// not be checked. They are hints about other repositories: whatever is wrong
// with one of those must not stop this project's upload or hide its result.
std::vector<std::string> submoduleWarnings(const ckgit::ClientConfig& config, const ckgit::RepositoryAudit& audit) {
  std::vector<std::string> warnings;
  try {
    HostedSubmodules hosted;
    for (const auto& link : committedSubmodules(audit)) {
      std::string problem;
      try {
        problem = submoduleProblem(config, audit, link, &hosted);
      } catch (const std::exception& error) {
        problem = std::string("whether ") + config.server + " has this commit could not be checked: " + error.what();
      }
      if (!problem.empty()) warnings.push_back("submodule " + link.path + " at " + link.commit.substr(0, 12) + ": " + problem);
    }
  } catch (const std::exception& error) {
    warnings.push_back(std::string("the submodules could not be checked: ") + error.what());
  }
  return warnings;
}
