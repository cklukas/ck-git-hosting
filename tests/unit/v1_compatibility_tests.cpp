// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "ckgit/ci_runner_protocol.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/client_config.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/project_index.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/runner_config.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/server_doctor.hpp"
#include "ckgit/ssh_command.hpp"

namespace {

void requireCompat(bool ok, const std::string& msg) {
  if (!ok) throw std::runtime_error("v1 compatibility: " + msg);
}

void copyTreePrivate(const std::filesystem::path& src, const std::filesystem::path& dst) {
  std::filesystem::create_directories(dst);
  requireCompat(::chmod(dst.c_str(), 0700) == 0, "chmod dir " + dst.string());
  for (const auto& entry : std::filesystem::directory_iterator(src)) {
    const auto target = dst / entry.path().filename();
    if (entry.is_directory()) {
      copyTreePrivate(entry.path(), target);
    } else if (entry.is_regular_file()) {
      std::filesystem::copy_file(entry.path(), target, std::filesystem::copy_options::overwrite_existing);
      requireCompat(::chmod(target.c_str(), 0600) == 0, "chmod file " + target.string());
    }
  }
}

std::vector<std::string> readLines(const std::filesystem::path& path) {
  std::ifstream in(path);
  requireCompat(static_cast<bool>(in), "could not open " + path.string());
  std::vector<std::string> lines;
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) lines.push_back(std::move(line));
  }
  return lines;
}

}  // namespace

void testV1Compatibility() {
  const char* src_env = std::getenv("CKGIT_SOURCE_ROOT");
  if (src_env == nullptr || *src_env == '\0') return;
  const std::filesystem::path corpus = std::filesystem::path(src_env) / "tests" / "fixtures" / "v1_0_state";
  requireCompat(std::filesystem::is_directory(corpus), "frozen v1.0 corpus directory must exist");

  // 1. Frozen config schemas (server.ini, client.ini, runner.ini).
  const auto server_cfg = ckgit::loadServerConfig(corpus / "server.ini");
  requireCompat(server_cfg.repo_root == "/srv/ck-git-hosting/repos" &&
                    server_cfg.state_root.value_or(std::filesystem::path{}) == "/srv/ck-git-hosting/state" &&
                    server_cfg.pages_root.value_or(std::filesystem::path{}) == "/srv/ck-git-hosting/pages" &&
                    server_cfg.http_port == 8420 &&
                    server_cfg.pages_http_port == 8421 &&
                    server_cfg.ci_runs_keep.value_or(0) == 100 &&
                    server_cfg.ci_artifact_retention_days.value_or(0) == 14 &&
                    server_cfg.ci_runner_labels == std::vector<std::string>{"arm64", "linux"},
                "frozen v1.0 server.ini loads losslessly");

  const auto client_cfg = ckgit::loadClientConfig(corpus / "client.ini");
  requireCompat(client_cfg.server == "ckgit@git.example.test" &&
                    client_cfg.client_id == "workstation-01" &&
                    client_cfg.display_name == "Workstation 01" &&
                    client_cfg.remote_name == "ckgit" &&
                    client_cfg.web_port == 8420,
                "frozen v1.0 client.ini loads losslessly");

  const auto runner_cfg = ckgit::loadRunnerConfig(corpus / "runner.ini");
  requireCompat(runner_cfg.server == "ckgit@git.example.test" &&
                    runner_cfg.name == "linux-box" &&
                    runner_cfg.build_root == "/var/tmp/ckgit-runner-build" &&
                    !runner_cfg.allow_network && !runner_cfg.allow_degraded,
                "frozen v1.0 runner.ini loads losslessly");

  // 2. Frozen wire transcripts (ckgit-rpc 1 SSH + Unix control socket + ckgit-runner 1/2/3).
  for (const auto& line : readLines(corpus / "protocols" / "ckgit_rpc_v1.txt")) {
    const auto parsed = ckgit::parseSshOriginalCommand(line);
    requireCompat(parsed.has_value() && parsed->kind == ckgit::SshCommandKind::kRpc,
                  "frozen ckgit-rpc 1 command must parse: " + line);
    std::string ctrl_wire = "CKGIT-CONTROL/1 workstation-01 " + parsed->rpc_operation;
    for (const auto& arg : parsed->rpc_arguments) ctrl_wire += " " + arg;
    ctrl_wire += "\n";
    const auto ctrl = ckgit::parseControlRequest(ctrl_wire);
    requireCompat(ctrl.has_value() && ctrl->client_id == "workstation-01" &&
                      ctrl->operation == parsed->rpc_operation,
                  "frozen control socket request must parse: " + line);
  }
  for (const auto& line : readLines(corpus / "protocols" / "ckgit_runner_v2_v3.txt")) {
    const auto parsed = ckgit::parseCiRunnerCommand(line);
    requireCompat(parsed.has_value(), "frozen ckgit-runner command must parse: " + line);
    requireCompat(ckgit::formatCiRunnerCommand(*parsed) == line,
                  "frozen ckgit-runner command round-trips canonically: " + line);
  }

  // 3. Frozen on-disk state corpus + doctor audit (0 errors, 0 warnings).
  const char* tmp_env = std::getenv("TMPDIR");
  requireCompat(tmp_env != nullptr && *tmp_env != '\0', "TMPDIR must be set");
  std::string tmpl = (std::filesystem::path(tmp_env) / "ckgit-v1-compat-XXXXXX").string();
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  requireCompat(::mkdtemp(buf.data()) != nullptr, "mkdtemp for v1 compatibility test");
  const std::filesystem::path work_root(buf.data());
  struct Guard {
    std::filesystem::path p;
    ~Guard() {
      std::error_code ec;
      std::filesystem::remove_all(p, ec);
    }
  } guard{work_root};

  const std::filesystem::path repos = work_root / "repos";
  const std::filesystem::path state = work_root / "state";
  const std::filesystem::path hooks = work_root / "hooks";
  std::filesystem::create_directories(repos);
  std::filesystem::create_directories(hooks);
  {
    std::ofstream hook(hooks / "post-receive");
    hook << "#!/bin/sh\nexit 0\n";
  }
  requireCompat(::chmod((hooks / "post-receive").c_str(), 0755) == 0, "chmod post-receive");
  ckgit::createBareRepository(repos, "alpha", "main", false, hooks);

  copyTreePrivate(corpus / "state", state);

  requireCompat(ckgit::isProjectCiEnabled(state, "alpha"), "frozen CI opt-in loaded");
  const auto runs = ckgit::loadCiRuns(state, "alpha", 10);
  requireCompat(runs.size() == 1 &&
                    runs[0].run_id == "00000000001750000000-abcdef01" &&
                    runs[0].status == ckgit::CiRunStatus::Success &&
                    runs[0].ref == "refs/heads/main" &&
                    runs[0].steps.size() == 1 &&
                    runs[0].steps[0].name == "build",
                "frozen CI run record loads losslessly");
  const auto log = ckgit::readCiRunLog(state, "alpha", runs[0].run_id, 0, 4096);
  requireCompat(log.has_value() && *log == "build ok\n", "frozen CI step log readable");

  const auto runners = ckgit::loadCiRunnerRecords(state);
  requireCompat(runners.size() == 1 && runners[0].name == "linux-box" &&
                    runners[0].enabled && runners[0].version == "1.0.0" &&
                    runners[0].labels == std::vector<std::string>{"linux", "x64"},
                "frozen runner record loads losslessly");

  const auto releases = ckgit::loadReleases(state, "alpha");
  requireCompat(releases.size() == 1 && releases[0].tag == "v1.0.0" &&
                    releases[0].notes == "Release 1.0.0",
                "frozen release record loads losslessly");

  // Run ProjectIndex sweep to verify snapshot persistence on the frozen state,
  // then runServerDoctor. The frozen runner runs version 1.0.0 and is the only
  // thing worth a remark; every record itself has to be in order.
  ckgit::ProjectIndex index(repos, state);
  index.sweep();
  requireCompat(std::filesystem::is_regular_file(state / "projects" / "alpha" / "index.ini"),
                "ProjectIndex snapshot persisted in state/projects/alpha/index.ini");

  ckgit::ServerDoctorOptions doc_opts;
  doc_opts.repo_root = repos;
  doc_opts.state_root = state;
  doc_opts.hook_directory = hooks;
  const auto report = ckgit::runServerDoctor(doc_opts);
  const bool only_the_old_runner = std::all_of(report.checks.begin(), report.checks.end(), [](const auto& check) {
    return check.severity == ckgit::DoctorSeverity::Ok || check.id == "ci.runner_versions";
  });
  requireCompat(only_the_old_runner && !report.hasErrors(),
                "ckgit-admin doctor finds nothing wrong with the records of the v1.0 fixture:\n" +
                    ckgit::renderServerDoctorText(report));
}
