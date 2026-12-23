// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cctype>
#include <cstring>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <sys/ucred.h>
#endif

#include "ckgit/ci_control.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/dashboard.hpp"
#include "ckgit/project_index.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/process.hpp"
#include "ckgit/git_repository.hpp"
#include "ckgit/http_request.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/project_summary.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/web_renderer.hpp"

namespace {

constexpr std::size_t kMaximumResponseBytes = ckgit::kMaximumControlResponseBytes;
// A repository with many tags produces far more than the process helper's
// default capture; refs are listed from a bounded but generous buffer.
constexpr std::size_t kRefListingBytes = 8 * 1024 * 1024;
// A lock-free atomic is safe in the signal handler and shared by all workers.
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stop_requested{false};

struct Options {
  std::optional<std::filesystem::path> config_file;
  bool check_only{false};
  std::filesystem::path repo_root;
  std::filesystem::path control_socket;
  std::optional<std::filesystem::path> state_root;
  std::optional<std::filesystem::path> hook_directory;
  std::optional<unsigned short> http_port;
  std::optional<std::string> ssh_clone_target;
  // Read from the shared config so the dashboard can link a project's published
  // Pages site: pages_root to tell whether a site exists, pages_http_port to
  // build the link on ck-pagesd's separate origin.
  std::optional<std::filesystem::path> pages_root;
  std::optional<unsigned short> pages_http_port;
  std::optional<std::string> pages_public_url;
  std::vector<std::string> ci_runner_labels;  // the primary runner's, shown on the runners page
};

void requestStop(int) {
  stop_requested.store(true, std::memory_order_relaxed);
}

void installSignalHandlers() {
  std::signal(SIGPIPE, SIG_IGN);
  struct sigaction action {};
  action.sa_handler = requestStop;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;  // Leave accept() interruptible for prompt shutdown.
  if (sigaction(SIGINT, &action, nullptr) != 0 || sigaction(SIGTERM, &action, nullptr) != 0) {
    throw std::runtime_error("could not install signal handlers");
  }
}

void usage(std::ostream& output) {
  output << "Usage: ck-git-hostingd --repo-root ROOT --control-socket PATH [--state-root ROOT] [--hook-directory PATH] [--http-port PORT] [--ssh-clone-target USER@HOST] [--check]\n"
         << "       ck-git-hostingd --config FILE [--check]\n"
         << "\n--config reads the strict server.ini instead of individual path options.\n"
         << "--check prints the effective configuration without opening a socket or path.\n"
         << "--http-port binds the read-only dashboard to 127.0.0.1.\n"
         << "--ssh-clone-target advertises the SSH destination for dashboard clone commands.\n";
}

bool parseOptions(int argc, char* argv[], Options* options) {
  bool explicit_paths = false;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--check") {
      options->check_only = true;
    } else if ((argument == "--repo-root" || argument == "--control-socket" || argument == "--state-root" ||
                argument == "--hook-directory" || argument == "--http-port" || argument == "--ssh-clone-target" || argument == "--config") &&
               index + 1 < argc) {
      const std::string value = argv[++index];
      if (argument == "--config") {
        if (options->config_file.has_value()) {
          return false;
        }
        options->config_file.emplace(value);
        continue;
      }
      explicit_paths = true;
      if (argument == "--repo-root") {
        options->repo_root = value;
      } else if (argument == "--control-socket") {
        options->control_socket = value;
      } else if (argument == "--state-root") {
        options->state_root.emplace(value);
      } else if (argument == "--hook-directory") {
        options->hook_directory.emplace(value);
      } else if (argument == "--ssh-clone-target") {
        if (!ckgit::isValidSshCloneTarget(value)) return false;
        options->ssh_clone_target = value;
      } else {
        unsigned int port = 0;
        const auto [end, parse_error] = std::from_chars(value.data(), value.data() + value.size(), port);
        if (parse_error != std::errc{} || end != value.data() + value.size() || port > 65535) {
          return false;
        }
        options->http_port = static_cast<unsigned short>(port);
      }
    } else {
      return false;
    }
  }
  if (options->config_file.has_value()) {
    // A configuration file is the single source of truth: mixing it with
    // individual path options would hide which value is effective.
    return !explicit_paths;
  }
  return !options->repo_root.empty() && !options->control_socket.empty();
}

void applyServerConfig(Options* options) {
  if (!options->config_file.has_value()) {
    return;
  }
  const ckgit::ServerConfig config = ckgit::loadServerConfig(*options->config_file);
  options->repo_root = config.repo_root;
  options->control_socket = config.control_socket;
  options->state_root = config.state_root;
  options->hook_directory = config.hook_directory;
  options->http_port = config.http_port;
  options->ssh_clone_target = config.ssh_clone_target;
  options->pages_root = config.pages_root;
  options->pages_http_port = config.pages_http_port;
  options->pages_public_url = config.pages_public_url;
  options->ci_runner_labels = config.ci_runner_labels;
}

ckgit::ServerConfig effectiveConfig(const Options& options) {
  ckgit::ServerConfig config;
  config.repo_root = options.repo_root;
  config.control_socket = options.control_socket;
  config.state_root = options.state_root;
  config.hook_directory = options.hook_directory;
  config.http_port = options.http_port;
  config.ssh_clone_target = options.ssh_clone_target;
  config.pages_root = options.pages_root;
  config.pages_http_port = options.pages_http_port;
  config.pages_public_url = options.pages_public_url;
  config.ci_runner_labels = options.ci_runner_labels;
  return config;
}

void sendAll(int descriptor, std::string_view response) {
  std::size_t sent_total = 0;
  while (sent_total < response.size()) {
    const ssize_t sent = send(descriptor, response.data() + sent_total,
                              response.size() - sent_total, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent <= 0) {
      return;
    }
    sent_total += static_cast<std::size_t>(sent);
  }
}

void sendError(int descriptor, std::string_view code, std::string_view message) {
  sendAll(descriptor, "error " + std::string(code) + " " + std::string(message) + "\n");
}

void recordStateEvent(const std::filesystem::path& repository_root, const std::optional<std::filesystem::path>& state_root,
                      std::string_view kind, std::string_view project, std::string_view client_id) {
  if (!state_root.has_value()) {
    return;
  }
  try {
    static_cast<void>(ckgit::appendHostedStateEvent(repository_root, *state_root, kind, project, client_id));
  } catch (const std::exception&) {
    // Events are observability data: a failed append must not undo a successful
    // repository creation or metadata registration.
    std::cerr << "ck-git-hostingd: warning: could not append server event\n";
  }
}

bool sameUserPeer(int descriptor) {
#ifdef __APPLE__
  uid_t peer_uid = 0;
  gid_t peer_gid = 0;
  return getpeereid(descriptor, &peer_uid, &peer_gid) == 0 && peer_uid == geteuid();
#else
  ucred credentials{};
  socklen_t size = sizeof(credentials);
  return getsockopt(descriptor, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0 &&
         size == sizeof(credentials) && credentials.uid == geteuid();
#endif
}

std::vector<std::string> listProjects(const std::filesystem::path& root) {
  std::vector<std::string> projects;
  std::error_code error;
  std::filesystem::directory_iterator iterator(root, std::filesystem::directory_options::skip_permission_denied,
                                               error);
  if (error) {
    throw std::runtime_error("could not list repository root");
  }
  const std::filesystem::directory_iterator end;
  while (iterator != end) {
    const auto entry = *iterator;
    const auto status = entry.symlink_status(error);
    if (!error && std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status)) {
      const std::string filename = entry.path().filename().string();
      constexpr std::string_view suffix{".git"};
      if (filename.size() > suffix.size() &&
          std::string_view(filename).substr(filename.size() - suffix.size()) == suffix) {
        const std::string project = filename.substr(0, filename.size() - suffix.size());
        if (ckgit::isValidProjectName(project)) {
          projects.push_back(project);
        }
      }
    }
    error.clear();
    iterator.increment(error);
    if (error) {
      break;
    }
  }
  std::sort(projects.begin(), projects.end());
  return projects;
}

std::string listResponse(const std::filesystem::path& root) {
  const auto projects = listProjects(root);
  std::string response = "ok " + std::to_string(projects.size()) + "\n";
  for (const auto& project : projects) {
    if (response.size() + project.size() + 1 > kMaximumResponseBytes) {
      throw std::runtime_error("project list exceeds control response limit");
    }
    response += project;
    response += '\n';
  }
  return response;
}

// A request the daemon understood but cannot satisfy, for a reason the client
// may know: it is answered with this stable code and message. Any other
// failure is answered "internal", because its text may hold paths.
class RequestRefusal : public std::runtime_error {
 public:
  RequestRefusal(std::string code, const std::string& message) : std::runtime_error(message), code_(std::move(code)) {}
  const std::string& code() const { return code_; }

 private:
  std::string code_;
};

// True when `project` names an existing, non-symlink hosted repository, so a
// query about a mistyped or removed project is refused rather than answered
// as an empty one.
bool isHostedProject(const std::filesystem::path& root, std::string_view project) {
  std::error_code error;
  const auto status = std::filesystem::symlink_status(ckgit::bareRepositoryPath(root, project), error);
  return !error && std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status);
}

void requireHostedProject(const std::filesystem::path& root, std::string_view project) {
  if (!isHostedProject(root, project)) throw RequestRefusal("noproject", "no such project");
}

std::vector<ckgit::RefTip> hostedRefs(const std::filesystem::path& root, std::string_view project,
                                      std::chrono::milliseconds timeout) {
  const auto repository = ckgit::bareRepositoryPath(root, project);
  const auto result = ckgit::runProcess(
      {"git", "--git-dir", repository.string(), "for-each-ref",
       "--format=%(refname)%09%(objectname)", "refs/heads", "refs/tags"},
      timeout, kRefListingBytes);
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
    throw std::runtime_error("could not inspect repository refs");
  }
  std::vector<ckgit::RefTip> refs;
  std::size_t start = 0;
  while (start < result.output.size()) {
    const std::size_t newline = result.output.find('\n', start);
    const std::size_t end = newline == std::string::npos ? result.output.size() : newline;
    const std::string_view line(result.output.data() + start, end - start);
    if (!line.empty()) {
      const std::size_t tab = line.find('\t');
      if (tab == std::string_view::npos || tab == 0 || tab + 1 == line.size()) {
        throw std::runtime_error("repository returned malformed ref data");
      }
      const std::string_view name = line.substr(0, tab);
      const std::string_view object_id = line.substr(tab + 1);
      const bool allowed_namespace = name.rfind("refs/heads/", 0) == 0 ||
                                     name.rfind("refs/tags/", 0) == 0;
      const bool hex_id = (object_id.size() == 40 || object_id.size() == 64) &&
                          std::all_of(object_id.begin(), object_id.end(), [](unsigned char character) {
                            return std::isxdigit(character) != 0;
                          });
      if (!allowed_namespace || !hex_id || name.find_first_of(" \t\r\n") != std::string_view::npos) {
        throw std::runtime_error("repository returned unsafe ref data");
      }
      refs.push_back(ckgit::RefTip{std::string(name), std::string(object_id)});
    }
    if (newline == std::string::npos) {
      break;
    }
    start = newline + 1;
  }
  return refs;
}

std::string refsResponse(const std::filesystem::path& root, std::string_view project) {
  requireHostedProject(root, project);
  const auto refs = hostedRefs(root, project, std::chrono::seconds(30));
  std::string response = "ok " + std::to_string(refs.size()) + "\n";
  for (const auto& ref : refs) {
    if (response.size() + ref.name.size() + ref.object_id.size() + 2 > kMaximumResponseBytes) {
      throw RequestRefusal("toolarge", "the project has more branches and tags than one reply can list");
    }
    response += ref.name;
    response += ' ';
    response += ref.object_id;
    response += '\n';
  }
  return response;
}

// The requesting host's own registrations, as `project path-hex` lines.
std::string checkoutsResponse(const std::filesystem::path& state_root, std::string_view client_id) {
  const auto checkouts = ckgit::loadClientCheckouts(state_root, client_id);
  std::string response = "ok " + std::to_string(checkouts.size()) + "\n";
  for (const auto& checkout : checkouts) {
    const std::string line = checkout.project_name + " " + ckgit::encodeCheckoutPath(checkout.reported_path) + "\n";
    if (response.size() + line.size() > kMaximumResponseBytes) {
      throw std::runtime_error("checkout list exceeds control response limit");
    }
    response += line;
  }
  return response;
}

std::uint64_t currentEpochSeconds() {
  return static_cast<std::uint64_t>(std::time(nullptr));
}

// Everything `ckgit status`, `sync`, `fetch`, and `update` need to know about
// the requesting device's projects, in one reply: its registrations with what
// it last reported, and each project's branches and tags. A project whose refs
// do not fit the reply, or that would take the daemon's one control thread too
// long, is marked "-" for the client to ask with `refs`.
std::string checkoutRefsResponse(const std::filesystem::path& root, const std::filesystem::path& state_root,
                                 std::string_view client_id) {
  constexpr std::chrono::seconds kBudget{5};
  const auto deadline = std::chrono::steady_clock::now() + kBudget;
  const auto checkouts = ckgit::loadClientCheckouts(state_root, client_id);
  std::string response = "ok " + std::to_string(currentEpochSeconds()) + " " + ckgit::buildVersion() + " " +
                         std::to_string(checkouts.size()) + "\n";
  std::vector<std::string> records;
  std::size_t committed = response.size();
  for (const auto& checkout : checkouts) {
    records.push_back("checkout " + checkout.project_name + " " + ckgit::encodeCheckoutPath(checkout.reported_path) +
                      " " + std::to_string(checkout.last_seen_epoch_seconds) + " " +
                      (checkout.work.has_value() ? ckgit::encodeCheckoutWork(*checkout.work) : "-") + " ");
    // The longest ending is a count of five digits and the line break.
    committed += records.back().size() + 6;
  }
  if (committed > kMaximumResponseBytes) throw std::runtime_error("checkout list exceeds control response limit");
  for (std::size_t index = 0; index < checkouts.size(); ++index) {
    response += records[index];
    const std::string& project = checkouts[index].project_name;
    if (!isHostedProject(root, project)) {
      response += "gone\n";
      continue;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    std::string lines;
    std::size_t count = 0;
    bool listed = remaining > std::chrono::milliseconds(0);
    if (listed) {
      try {
        for (const auto& ref : hostedRefs(root, project, remaining)) {
          lines += ref.name + " " + ref.object_id + "\n";
          ++count;
        }
      } catch (const std::exception&) {
        listed = false;  // The client's own `refs` request reports the failure.
      }
    }
    if (!listed || count > ckgit::kMaximumControlRefs || committed + lines.size() > kMaximumResponseBytes) {
      response += "-\n";
      continue;
    }
    committed += lines.size();
    response += std::to_string(count) + "\n" + lines;
  }
  return response;
}

// `ci-status`: one project's opt-in and its newest runs, newest first.
std::string ciStatusResponse(const std::filesystem::path& state_root, std::string_view project) {
  ckgit::CiStatusReport report;
  report.server_epoch_seconds = currentEpochSeconds();
  ckgit::CiProjectStatus status{std::string(project), ckgit::isProjectCiEnabled(state_root, project), {}};
  for (const auto& run : ckgit::loadCiRuns(state_root, project, ckgit::kMaximumControlCiRuns, true)) {
    status.runs.push_back(ckgit::summarizeCiRun(run));
  }
  report.projects.push_back(std::move(status));
  return ckgit::formatCiStatusControlResponse(report);
}

// `ci-overview`: every hosted project's opt-in, its newest run, and -- when
// that run is no longer active -- the newest run still pending or running
// among its kControlCiOverviewScanRuns newest.
std::string ciOverviewResponse(const std::filesystem::path& root, const std::filesystem::path& state_root) {
  ckgit::CiStatusReport report;
  report.server_epoch_seconds = currentEpochSeconds();
  for (const auto& project : listProjects(root)) {
    ckgit::CiProjectStatus status{project, ckgit::isProjectCiEnabled(state_root, project), {}};
    const auto runs = ckgit::loadCiRuns(state_root, project, ckgit::kControlCiOverviewScanRuns, true);
    if (!runs.empty()) {
      status.runs.push_back(ckgit::summarizeCiRun(runs.front()));
      if (!ckgit::ciRunStatusIsActive(runs.front().status)) {
        const auto active = std::find_if(runs.begin(), runs.end(), [](const ckgit::CiRunRecord& run) {
          return ckgit::ciRunStatusIsActive(run.status);
        });
        if (active != runs.end()) status.runs.push_back(ckgit::summarizeCiRun(*active));
      }
    }
    report.projects.push_back(std::move(status));
  }
  return ckgit::formatCiStatusControlResponse(report);
}

// `ci-status-info`: what `ci-status` leaves out about the same runs.
std::string ciStatusInfoResponse(const std::filesystem::path& state_root, std::string_view project) {
  ckgit::CiInfoReport report;
  report.server_epoch_seconds = currentEpochSeconds();
  const auto queue = ckgit::loadCiQueueSnapshot(state_root);
  for (const auto& run : ckgit::loadCiRuns(state_root, project, ckgit::kMaximumControlCiRuns, true))
    report.runs.push_back(ckgit::loadCiRunInfo(state_root, queue, run, false));
  return ckgit::formatCiInfoControlResponse(report);
}

// Parses a step index or byte offset the shared request grammar has already
// validated as a canonical decimal in range.
std::uint64_t validatedNumber(const std::string& token) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
  if (error != std::errc{} || end != token.data() + token.size()) {
    throw std::invalid_argument("a validated control number did not parse");
  }
  return value;
}

// `ci-log`: the next chunk of one step's log. The run record is read before
// the log: the runner writes a step's whole log before recording its result,
// so a step the record shows finished (or a run that is no longer live) has
// nothing left to append once the chunk reaches the end of the file.
void answerCiLog(int client, const std::filesystem::path& state_root, const std::string& project,
                 const std::string& run_id, std::size_t step, std::uint64_t offset) {
  const auto run = ckgit::loadCiRun(state_root, project, run_id);
  if (!run.has_value()) {
    sendError(client, "norun", "no such CI run");
    return;
  }
  const bool live = ckgit::ciRunDisplayAt(*run, currentEpochSeconds()).active;
  const bool may_still_write = live && step >= run->steps.size();
  const auto bytes = ckgit::readCiRunLogChunk(state_root, project, run_id, step, offset,
                                              ckgit::kMaximumControlLogChunkBytes);
  if (!bytes.has_value() && !may_still_write) {
    sendError(client, "nolog", "no log for this CI step");
    return;
  }
  ckgit::CiLogChunk chunk;
  chunk.offset = offset;
  chunk.bytes = bytes.value_or(std::string{});
  chunk.complete = !may_still_write && chunk.bytes.size() < ckgit::kMaximumControlLogChunkBytes;
  sendAll(client, ckgit::formatCiLogControlResponse(chunk));
}

// A project's durable releases (see ckgit::loadReleases), newest first, as one
// `release tag commit created_epoch` line per release followed by one
// `asset tag name bytes sha256` line per stored asset -- the leading tag on
// each asset line lets a client that only scans asset lines still know which
// release it belongs to without tracking the preceding release line.
std::string releasesResponse(const std::filesystem::path& state_root, std::string_view project) {
  const auto releases = ckgit::loadReleases(state_root, project);
  std::string response = "ok " + std::to_string(releases.size()) + "\n";
  for (const auto& release : releases) {
    const std::string line = "release " + release.tag + " " + release.commit_id + " " +
        std::to_string(release.created_epoch_seconds) + "\n";
    if (response.size() + line.size() > kMaximumResponseBytes) {
      throw std::runtime_error("release list exceeds control response limit");
    }
    response += line;
    for (const auto& asset : release.assets) {
      const std::string sha = asset.sha256.empty() ? "-" : asset.sha256;
      const std::string asset_line =
          "asset " + release.tag + " " + asset.name + " " + std::to_string(asset.bytes) + " " + sha + "\n";
      if (response.size() + asset_line.size() > kMaximumResponseBytes) {
        throw std::runtime_error("release list exceeds control response limit");
      }
      response += asset_line;
    }
  }
  return response;
}

// The suite's four versions come from one build, but a running process can lag
// an install that did not restart it, so this reports the recorded version and
// liveness of every daemon that has registered under the state root. The
// hosting daemon knows its own running version in-process, authoritatively.
std::string versionsResponse(const std::optional<std::filesystem::path>& state_root) {
  std::vector<ckgit::RuntimeComponent> components =
      state_root.has_value() ? ckgit::readRuntimeComponents(*state_root) : std::vector<ckgit::RuntimeComponent>{};
  bool have_host = false;
  for (auto& component : components) {
    if (component.name == "ck-git-hostingd") {
      component.version = ckgit::buildVersion();
      component.running = true;
      have_host = true;
    }
  }
  if (!have_host) {
    ckgit::RuntimeComponent host;
    host.name = "ck-git-hostingd";
    host.version = ckgit::buildVersion();
    host.running = true;
    components.insert(components.begin(), std::move(host));
  }
  std::string response = "ok versions\n";
  for (const auto& component : components) {
    response += component.name + " " + (component.version.empty() ? "unknown" : component.version) + " " +
                (component.running ? "running" : "stopped") + " " +
                std::to_string(component.started_epoch_seconds) + "\n";
  }
  return response;
}

// The operations on one run of a hosted project: its full record, the runner
// and attempt it is on, why it waits, or a cancel request for a run that is not
// over. A cancel writes the marker the runner polls and ends at once whatever
// no runner has started; it is attributed in the event log.
void answerCiRunRequest(int client, const ckgit::ControlRequest& request, const std::filesystem::path& repository_root,
                        const std::filesystem::path& state_root, ckgit::ProjectIndex& index) {
  const std::string& project = request.arguments[0];
  const auto run = ckgit::loadCiRun(state_root, project, request.arguments[1]);
  if (!run.has_value()) {
    sendError(client, "norun", "no such CI run");
  } else if (request.operation == "ci-run") {
    sendAll(client, ckgit::formatCiRunControlResponse({currentEpochSeconds(), *run}));
  } else if (request.operation == "ci-placement") {
    sendAll(client, ckgit::formatCiPlacementControlResponse(*run));
  } else if (request.operation == "ci-execution") {
    sendAll(client, ckgit::formatCiExecutionControlResponse(*run));
  } else if (request.operation == "ci-jobs" || request.operation == "ci-jobs2") {
    sendAll(client, ckgit::formatCiJobsControlResponse(ckgit::loadCiJobsReport(state_root, project, run->run_id),
                                                       request.operation == "ci-jobs2"));
  } else if (request.operation == "ci-run-info") {
    sendAll(client, ckgit::formatCiInfoControlResponse(
        {currentEpochSeconds(), {ckgit::loadCiRunInfo(state_root, ckgit::loadCiQueueSnapshot(state_root), *run, true)}}));
  } else if (!ckgit::ciRunStatusIsActive(run->status) && !ckgit::isCiRunUnpublished(state_root, run->run_id)) {
    sendError(client, "finished", "the CI run already finished");
  } else if (!ckgit::cancelCiRun(state_root, project, run->run_id)) {
    sendError(client, "norun", "no such CI run");
  } else {
    recordStateEvent(repository_root, state_root, "ci-cancel-requested", project, request.client_id);
    index.refresh(project);
    index.refreshMetadata(project);
    sendAll(client, "ok cancelling\n");
  }
}

// `default-branch` reports a project's default branch as
// `ok <branch> <present|unborn>`; `set-default-branch` points HEAD at an
// existing branch and answers `ok changed <previous|->` or `ok unchanged`.
// Every paired device may change it: it is weaker than push, which can already
// rewrite what the default branch contains, and the change is attributed in the
// event log and reversible with the same command.
void answerDefaultBranchRequest(int client, const ckgit::ControlRequest& request,
                                const std::filesystem::path& repository_root,
                                const std::optional<std::filesystem::path>& state_root, ckgit::ProjectIndex& index) {
  const std::string& project = request.arguments[0];
  try {
    if (request.operation == "default-branch") {
      const auto status = ckgit::readDefaultBranch(repository_root, project);
      if (!status.branch.has_value()) {
        sendError(client, "nohead", "the project's HEAD does not name a branch");
        return;
      }
      sendAll(client, "ok " + *status.branch + (status.exists ? " present\n" : " unborn\n"));
      return;
    }
    const auto change = ckgit::setDefaultBranch(repository_root, project, request.arguments[1]);
    if (!change.changed) {
      sendAll(client, "ok unchanged\n");
      return;
    }
    recordStateEvent(repository_root, state_root, "default-branch-changed", project, request.client_id);
    index.refresh(project);
    index.refreshMetadata(project);
    sendAll(client, "ok changed " + change.previous.value_or("-") + "\n");
  } catch (const ckgit::DefaultBranchError& error) {
    sendError(client, error.code(), error.code() == "noproject" ? "no such project" : "no such branch on the server");
  }
}

// Answers one request the shared operation table accepted. Every operation has
// its own branch; one this daemon does not implement is refused explicitly
// rather than falling through to another operation.
void answerControlRequest(int client, const ckgit::ControlRequest& request,
                          const std::filesystem::path& repository_root,
                          const std::optional<std::filesystem::path>& state_root,
                          const std::optional<std::filesystem::path>& hook_directory, ckgit::ProjectIndex& index) {
  const std::string& operation = request.operation;
  const auto& arguments = request.arguments;
  const auto requireState = [&]() -> const std::filesystem::path& {
    if (!state_root.has_value()) {
      throw RequestRefusal("nostate", "the server has no state_root configured, which this request needs");
    }
    return *state_root;
  };
  if (operation == "ping") {
    sendAll(client, "ok\n");
  } else if (operation == "version") {
    sendAll(client, "ok " + ckgit::buildVersion() + "\n");
  } else if (operation == "versions") {
    sendAll(client, versionsResponse(state_root));
  } else if (operation == "list-projects") {
    sendAll(client, listResponse(repository_root));
  } else if (operation == "refs") {
    sendAll(client, refsResponse(repository_root, arguments[0]));
  } else if (operation == "refresh") {
    index.refresh(arguments[0]);
    sendAll(client, "ok refreshed\n");
  } else if (operation == "create") {
    try {
      static_cast<void>(
          ckgit::createBareRepository(repository_root, arguments[0], arguments[1], false, hook_directory));
    } catch (const ckgit::RepositoryExistsError&) {
      throw RequestRefusal("exists", "a project with this name already exists");
    }
    recordStateEvent(repository_root, state_root, "project-created", arguments[0], request.client_id);
    index.refresh(arguments[0]);
    index.refreshMetadata(arguments[0]);
    sendAll(client, "ok created\n");
  } else if (operation == "default-branch" || operation == "set-default-branch") {
    answerDefaultBranchRequest(client, request, repository_root, state_root, index);
  } else if (operation == "register" || operation == "replace-checkout" || operation == "report-checkout") {
    const auto& state = requireState();
    requireHostedProject(repository_root, arguments[0]);
    try {
      ckgit::registerHostedCheckout(repository_root, state, arguments[0], request.client_id, arguments[1],
                                    operation == "replace-checkout",
                                    operation == "report-checkout" ? ckgit::decodeCheckoutWork(arguments[2])
                                                                   : std::nullopt);
    } catch (const ckgit::CheckoutConflict&) {
      sendError(client, "conflict", "this host already registered a different checkout; use replace-checkout");
      return;
    }
    index.refreshMetadata(arguments[0]);
    // A routine report changes no ref; only a registration may precede one.
    if (operation != "report-checkout") index.refresh(arguments[0]);
    sendAll(client, "ok registered\n");
  } else if (operation == "forget-checkout") {
    ckgit::forgetHostedCheckout(repository_root, requireState(), arguments[0], request.client_id);
    index.refreshMetadata(arguments[0]);
    sendAll(client, "ok forgotten\n");
  } else if (operation == "checkouts") {
    sendAll(client, checkoutsResponse(requireState(), request.client_id));
  } else if (operation == "checkout-refs") {
    sendAll(client, checkoutRefsResponse(repository_root, requireState(), request.client_id));
  } else if (operation == "releases") {
    sendAll(client, releasesResponse(requireState(), arguments[0]));
  } else if (operation == "ci-overview") {
    sendAll(client, ciOverviewResponse(repository_root, requireState()));
  } else if (operation.starts_with("ci-")) {
    const auto& state = requireState();
    const std::string& project = arguments[0];
    if (!isHostedProject(repository_root, project)) {
      sendError(client, "noproject", "no such project");
    } else if (operation == "ci-status") {
      sendAll(client, ciStatusResponse(state, project));
    } else if (operation == "ci-status-info") {
      sendAll(client, ciStatusInfoResponse(state, project));
    } else if (operation == "ci-log") {
      answerCiLog(client, state, project, arguments[1], static_cast<std::size_t>(validatedNumber(arguments[2])),
                  validatedNumber(arguments[3]));
    } else {
      answerCiRunRequest(client, request, repository_root, state, index);
    }
  } else {
    sendError(client, "request", "unsupported control operation");
  }
}

std::string readRequest(int descriptor) {
  std::array<char, 128> buffer{};
  std::string request;
  while (true) {
    const ssize_t received = recv(descriptor, buffer.data(), buffer.size(), 0);
    if (received == 0) {
      return request;
    }
    if (received < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::runtime_error("could not read control request after " + std::to_string(request.size()) +
                               " bytes: " + std::strerror(errno));
    }
    if (request.size() + static_cast<std::size_t>(received) > ckgit::kMaximumControlRequestBytes) {
      throw std::runtime_error("control request exceeds limit");
    }
    request.append(buffer.data(), static_cast<std::size_t>(received));
  }
}

void setSocketTimeouts(int descriptor) {
  timeval timeout{};
  timeout.tv_sec = 2;
  if (setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
      setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
    throw std::runtime_error("could not configure control socket timeout");
  }
}

int bindSocket(const std::filesystem::path& requested_path) {
  const std::filesystem::path parent = requested_path.parent_path();
  if (requested_path.filename().empty() || requested_path.filename() == "." ||
      requested_path.filename() == "..") {
    throw std::invalid_argument("control socket must have a filename");
  }
  static_cast<void>(ckgit::validatedRepositoryRoot(parent));
  const std::string path = requested_path.string();
  sockaddr_un address{};
  if (path.size() >= sizeof(address.sun_path)) {
    throw std::invalid_argument("control socket path is too long");
  }
  struct stat existing {};
  if (lstat(path.c_str(), &existing) == 0) {
    if (!S_ISSOCK(existing.st_mode)) {
      throw std::runtime_error("control socket path exists and is not a socket");
    }
    if (unlink(path.c_str()) != 0) {
      throw std::runtime_error("could not remove stale control socket");
    }
  } else if (errno != ENOENT) {
    throw std::runtime_error("could not inspect control socket path");
  }

  const int descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
  if (descriptor < 0) {
    throw std::runtime_error("could not create control socket");
  }
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.data(), path.size());
  const mode_t old_mask = umask(0077);
  const int bind_result = bind(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
  umask(old_mask);
  if (bind_result != 0) {
    close(descriptor);
    throw std::runtime_error("could not bind control socket");
  }
  // bind() above already created the socket under umask 0077, so group/other
  // already have no access either way; every accepted connection is also
  // independently verified same-uid (see sameUserPeer), so this chmod only
  // tightens the owner's own (otherwise meaningless, for a socket) execute
  // bit. Best-effort: some filesystems (this project's Lima dev VM's
  // virtiofs mount, confirmed by a standalone probe) reject chmod() on a
  // socket special file outright (EINVAL), which must not be fatal here.
  static_cast<void>(chmod(path.c_str(), 0600));
  if (listen(descriptor, 16) != 0) {
    close(descriptor);
    throw std::runtime_error("could not activate control socket");
  }
  return descriptor;
}

int bindHttpSocket(unsigned short port, unsigned short* bound_port) {
  const int descriptor = socket(AF_INET, SOCK_STREAM, 0);
  if (descriptor < 0) {
    throw std::runtime_error("could not create HTTP socket");
  }
  const int enabled = 1;
  if (setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0) {
    close(descriptor);
    throw std::runtime_error("could not configure HTTP socket");
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(port);
  if (bind(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(descriptor, 16) != 0) {
    close(descriptor);
    throw std::runtime_error("could not bind loopback HTTP socket");
  }
  sockaddr_in bound{};
  socklen_t bound_size = sizeof(bound);
  if (getsockname(descriptor, reinterpret_cast<sockaddr*>(&bound), &bound_size) != 0 ||
      bound_size != sizeof(bound)) {
    close(descriptor);
    throw std::runtime_error("could not read bound HTTP port");
  }
  fcntl(descriptor, F_SETFD, FD_CLOEXEC);
  *bound_port = ntohs(bound.sin_port);
  return descriptor;
}

using Deadline = std::chrono::steady_clock::time_point;

bool waitHttp(int descriptor, short events, Deadline deadline) {
  while (!stop_requested) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) return false;
    pollfd ready{descriptor, events, 0};
    const int result = poll(&ready, 1, static_cast<int>(std::min<std::int64_t>(remaining.count(), 250)));
    if (result > 0) return (ready.revents & events) != 0;
    if (result < 0 && errno != EINTR) return false;
  }
  return false;
}
bool sendHttpBytes(int descriptor, std::string_view bytes, Deadline deadline) {
  while (!bytes.empty()) {
    if (!waitHttp(descriptor, POLLOUT, deadline)) return false;
    const auto sent = send(descriptor, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent > 0) bytes.remove_prefix(static_cast<std::size_t>(sent));
    else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
    else return false;
  }
  return true;
}
void sendHttp(int descriptor, const ckgit::DashboardResponse& response, bool head_only, Deadline deadline,
              const ckgit::CiStoredFile* file = nullptr, std::string_view range_header = {}) {
  // A large transfer has a separate total deadline and progress deadline. Limit
  // the number of long-lived workers so downloads cannot starve the dashboard.
  static std::atomic<unsigned> downloads{0};
  struct Slot { std::atomic<unsigned>* count = nullptr; ~Slot() { if (count) --*count; } } slot;
  if (file && !head_only) {
    if (downloads.fetch_add(1) >= 3) {
      --downloads;
      ckgit::DashboardResponse busy; busy.status = 503; busy.body = "Too many downloads.";
      sendHttp(descriptor, busy, false, deadline);
      return;
    }
    slot.count = &downloads;
    deadline = std::chrono::steady_clock::now() + std::chrono::hours(4);
  }
  int effective_status = response.status;
  const std::uint64_t total_length = file ? file->size() : response.body.size();
  std::uint64_t send_offset = 0;
  std::uint64_t send_length = total_length;
  std::string content_range;
  const bool range_capable = (file != nullptr || response.raw) && response.status == 200;
  if (range_capable && !range_header.empty()) {
    const auto parsed_range = ckgit::parseHttpByteRange(range_header, total_length);
    if (parsed_range.has_value()) {
      if (!parsed_range->satisfiable) {
        effective_status = 416;
        content_range = "bytes */" + std::to_string(total_length);
        send_length = 0;
      } else {
        effective_status = 206;
        send_offset = parsed_range->start;
        send_length = parsed_range->end - parsed_range->start + 1;
        content_range = "bytes " + std::to_string(parsed_range->start) + "-" +
                        std::to_string(parsed_range->end) + "/" + std::to_string(total_length);
      }
    }
  }
  const auto reason = effective_status == 200 ? "OK" : effective_status == 206 ? "Partial Content" :
      effective_status == 302 ? "Found" : effective_status == 303 ? "See Other" :
      effective_status == 304 ? "Not Modified" : effective_status == 400 ? "Bad Request" : effective_status == 403 ? "Forbidden" :
      effective_status == 404 ? "Not Found" : effective_status == 405 ? "Method Not Allowed" : effective_status == 409 ? "Conflict" :
      effective_status == 413 ? "Content Too Large" : effective_status == 415 ? "Unsupported Media Type" :
      effective_status == 416 ? "Range Not Satisfiable" : "Service Unavailable";
  std::string policy;
  if (!response.csp.empty()) {
    policy = response.csp;  // a page (the log follow view) that needs a scoped relaxation
  } else {
    policy = "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'";
    if (response.raw) policy += "; sandbox";
    else if (response.body.find("<img ") != std::string::npos) policy += "; img-src 'self'";
  }
  std::string headers = "HTTP/1.1 " + std::to_string(effective_status) + " " + reason + "\r\nContent-Type: " +
      response.content_type + "\r\nContent-Security-Policy: " + policy;
  headers += "\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\n";
  if (!response.etag.empty()) headers += "ETag: " + response.etag + "\r\n";
  if (range_capable) headers += "Accept-Ranges: bytes\r\n";
  if (!content_range.empty()) headers += "Content-Range: " + content_range + "\r\n";
  if (response.raw) {
    std::string filename;
    for (const unsigned char c : response.filename) {
      if (filename.size() == 150) break;
      filename += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ? c : '_';
    }
    if (filename.empty()) filename = "download";
    headers += "Content-Disposition: attachment; filename=\"" + filename + "\"\r\n";
    headers += response.mutable_raw ? "Cache-Control: private, no-cache\r\n"
                                    : "Cache-Control: public, max-age=31536000, immutable\r\n";
  } else if (!response.etag.empty()) {
    headers += "Cache-Control: private, no-cache\r\n";
  } else {
    headers += "Cache-Control: no-store\r\n";
  }
  // Redirects are generated by the dashboard from canonical local routes;
  // validate again at the header boundary to exclude external URLs and CRLF.
  if ((effective_status == 302 || effective_status == 303) && !response.raw && !response.location.empty() &&
      ckgit::parseHttpRoute(response.location).kind != ckgit::RouteKind::kNotFound) {
    headers += "Location: " + response.location + "\r\n";
  }
  if (effective_status == 405 && !response.allow.empty()) {
    headers += "Allow: " + response.allow + "\r\n";
  }
  headers += "Connection: close\r\n";
  if (effective_status != 304) {
    headers += "Content-Length: " + std::to_string(send_length) + "\r\n";
  }
  headers += "\r\n";
  auto idleDeadline = [&] { return std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(30)); };
  if (!sendHttpBytes(descriptor, headers, file ? idleDeadline() : deadline) || head_only ||
      effective_status == 304 || effective_status == 416) return;
  if (!file) {
    sendHttpBytes(descriptor,
                  std::string_view(response.body).substr(static_cast<std::size_t>(send_offset),
                                                         static_cast<std::size_t>(send_length)),
                  deadline);
    return;
  }
  if (send_offset > 0 && ::lseek(file->descriptor(), static_cast<off_t>(send_offset), SEEK_SET) < 0) return;
  std::array<char, 64 * 1024> chunk{};
  std::uint64_t remaining = send_length;
  while (remaining && !stop_requested) {
    const auto count = ::read(file->descriptor(), chunk.data(), static_cast<std::size_t>(std::min<std::uint64_t>(remaining, chunk.size())));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0 || !sendHttpBytes(descriptor, std::string_view(chunk.data(), static_cast<std::size_t>(count)), idleDeadline())) return;
    remaining -= static_cast<std::uint64_t>(count);
  }
}
// Live log streams occupy a worker for their whole duration, so cap how many run
// at once; the fixed worker pool always keeps headroom for ordinary requests.
std::atomic<int> g_active_log_streams{0};
constexpr int kMaxLogStreams = 4;

// A 96-bit hex token for a per-response CSP script nonce.
std::string generateNonce() {
  std::random_device device;
  static constexpr char hex[] = "0123456789abcdef";
  std::string nonce;
  nonce.reserve(24);
  for (int i = 0; i < 24; ++i) nonce += hex[device() & 0x0f];
  return nonce;
}

// Streams one CI step's captured log to the client as Server-Sent Events: it
// tails only the newly appended bytes (from `start_offset`, which a reconnecting
// client supplies via Last-Event-ID) while that step is the run's currently
// executing one, and ends with an `event: done` once the step completes or the
// run reaches a terminal state. Each event carries an `id:` byte offset so a
// reconnect resumes exactly where it left off — no replay, no duplicates. Runs
// inline on the calling worker (bounded by kMaxLogStreams) and never throws.
void streamCiLog(int descriptor, ckgit::ProjectIndex& index, const std::string& project,
                 const std::string& run_id, std::size_t step, std::uint64_t start_offset) noexcept {
  if (g_active_log_streams.fetch_add(1, std::memory_order_relaxed) >= kMaxLogStreams) {
    g_active_log_streams.fetch_sub(1, std::memory_order_relaxed);
    const std::string busy =
        "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain\r\nCache-Control: no-store\r\n"
        "Connection: close\r\nContent-Length: 22\r\n\r\ntoo many live streams\n";
    sendHttpBytes(descriptor, busy, std::chrono::steady_clock::now() + std::chrono::seconds(5));
    return;
  }
  struct Release {
    ~Release() { g_active_log_streams.fetch_sub(1, std::memory_order_relaxed); }
  } release;

  const Deadline deadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
  // `retry` sets the client's reconnect backoff; the opening comment flushes headers.
  if (!sendHttpBytes(descriptor,
                     "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\nX-Accel-Buffering: no\r\nConnection: close\r\n\r\n"
                     "retry: 2000\n: stream open\n\n",
                     deadline)) {
    return;
  }

  const auto clean = [](std::string_view line) {
    std::string out;  // one SSE event per log line; no stray CR/LF can split a frame
    out.reserve(line.size());
    for (const char c : line) {
      if (c != '\r' && c != '\n') out += c;
    }
    return out;
  };

  constexpr std::size_t kChunkBytes = 256 * 1024;
  constexpr std::size_t kMaxPendingLineBytes = 8192;
  std::uint64_t offset = start_offset;   // next unread byte in the log file
  std::uint64_t emitted = start_offset;  // bytes emitted as whole lines (the resume point)
  std::string pending;                   // bytes read but not yet emitted

  // Appends the log's growth since `offset` into `pending`; returns the number of
  // bytes read (0 when caught up, the step has not started writing, or on error).
  const auto pull = [&]() -> std::size_t {
    const auto chunk = index.readCiLogChunk(project, run_id, step, offset, kChunkBytes);
    if (!chunk || chunk->empty()) return 0;
    offset += chunk->size();
    pending += *chunk;
    return chunk->size();
  };
  // Moves complete lines (and bounded CR-only / oversized partial lines) out of
  // `pending` in O(N) using a read cursor instead of repeated erase(0, ...).
  const auto drainLines = [&](std::string& out) {
    std::size_t pos = 0;
    while (pos < pending.size()) {
      const std::size_t newline = pending.find('\n', pos);
      if (newline != std::string::npos) {
        const std::size_t len = newline - pos;
        emitted += len + 1;
        out += "id: " + std::to_string(emitted) + "\ndata: " +
               clean(std::string_view(pending).substr(pos, len)) + "\n\n";
        pos = newline + 1;
        continue;
      }
      const std::size_t remaining = pending.size() - pos;
      if (remaining < kMaxPendingLineBytes) break;
      // Flush oversized CR-only or newline-free output so RAM stays bounded.
      std::size_t cut = kMaxPendingLineBytes;
      const std::size_t cr = pending.rfind('\r', pos + kMaxPendingLineBytes - 1);
      if (cr != std::string::npos && cr >= pos) cut = cr - pos + 1;
      emitted += cut;
      out += "id: " + std::to_string(emitted) + "\ndata: " +
             clean(std::string_view(pending).substr(pos, cut)) + "\n\n";
      pos += cut;
    }
    if (pos > 0) pending.erase(0, pos);
  };

  int since_status = 0;
  int idle_ticks = 0;
  // A run is requeued when the runner holding it was lost: it drops back from
  // Running to Pending and its next attempt starts over with fresh step logs,
  // so a stream following the lost attempt ends and the page reloads onto the
  // new one.
  bool saw_running = false;
  unsigned attempt = 0;
  for (;;) {
    if (stop_requested) return;
    bool wrote = false;
    try {
      pull();
      std::string batch;
      drainLines(batch);
      if (!batch.empty()) {
        if (!sendHttpBytes(descriptor, batch, deadline)) return;
        wrote = true;
        idle_ticks = 0;
      }
      // The run status is heavier to read, so check it about once a second while
      // the log itself is tailed several times faster.
      if (++since_status >= 4) {
        since_status = 0;
        const auto record = index.readCiRun(project, run_id);
        if (record && record->status == ckgit::CiRunStatus::Running) saw_running = true;
        if (record && attempt == 0) attempt = record->attempt;
        const bool requeued = record && ((saw_running && record->status == ckgit::CiRunStatus::Pending) ||
                                         record->attempt != attempt);
        const bool active = record && !requeued && ckgit::ciRunStatusIsActive(record->status) &&
                            step == record->steps.size();
        if (!active) {
          // The step's whole log is on disk before its result is recorded, so
          // stream until caught up — no trailing bytes are lost or truncated.
          while (!stop_requested && std::chrono::steady_clock::now() < deadline && pull() != 0) {
            std::string final_batch;
            drainLines(final_batch);
            if (!final_batch.empty() && !sendHttpBytes(descriptor, final_batch, deadline)) return;
          }
          if (!pending.empty()) {  // a final line with no trailing newline
            emitted += pending.size();
            const std::string tail = "id: " + std::to_string(emitted) + "\ndata: " + clean(pending) + "\n\n";
            pending.clear();
            if (!sendHttpBytes(descriptor, tail, deadline)) return;
          }
          sendHttpBytes(descriptor, "event: done\ndata: end\n\n", deadline);
          return;
        }
      }
    } catch (const std::exception&) {
      return;  // a read failure ends the stream rather than spinning on the error
    }
    // When idle, send a keep-alive comment every ~10 seconds (40 × 250 ms)
    // to hold the connection and detect a closed client without chatty traffic.
    if (!wrote && ++idle_ticks >= 40) {
      idle_ticks = 0;
      if (!sendHttpBytes(descriptor, ": ping\n\n", deadline)) return;
    }
    if (std::chrono::steady_clock::now() >= deadline) return;
    for (int tick = 0; tick < 5 && !stop_requested; ++tick) {  // ~250 ms, shutdown-responsive
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
}

void refreshAboutComponentsCached(const std::optional<std::filesystem::path>& state_root) {
  static std::mutex cache_mutex;
  static std::chrono::steady_clock::time_point last_refresh{};
  static std::filesystem::path last_root;
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(cache_mutex);
  const auto current_root = state_root.value_or(std::filesystem::path{});
  if (last_refresh.time_since_epoch().count() != 0 && current_root == last_root &&
      now - last_refresh < std::chrono::seconds(2)) {
    return;
  }
  ckgit::setAboutServerComponents(state_root.has_value() ? ckgit::readRuntimeComponents(*state_root)
                                                         : std::vector<ckgit::RuntimeComponent>{});
  last_root = current_root;
  last_refresh = now;
}

void handleHttpClient(int descriptor, const std::filesystem::path& root, ckgit::ProjectIndex& index, Deadline deadline,
                      const std::string& ssh_clone_target, const std::optional<std::filesystem::path>& state_root,
                      const std::optional<std::filesystem::path>& pages_root,
                      const std::optional<unsigned short>& pages_http_port,
                      const std::optional<std::string>& pages_public_url,
                      const std::vector<std::string>& primary_labels) {
  refreshAboutComponentsCached(state_root);
  std::string request;
  std::array<char, 1024> buffer{};
  const auto header_deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(5));
  while (request.size() < 16384 && request.find("\r\n\r\n") == std::string::npos) {
    if (!waitHttp(descriptor, POLLIN, header_deadline)) return;
    const std::size_t room = std::min(buffer.size(), static_cast<std::size_t>(16384) - request.size());
    const ssize_t received = recv(descriptor, buffer.data(), room, MSG_DONTWAIT);
    if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (received <= 0) return;
    request.append(buffer.data(), static_cast<std::size_t>(received));
  }
  const auto parsed = ckgit::parseReadOnlyHttpRequest(request);
  ckgit::DashboardResponse response;
  std::optional<ckgit::CiStoredFile> download;
  if (!parsed) {
    response.status = 400; response.body = ckgit::pageLayout("Bad Request", "<h1>Bad Request</h1>");
    sendHttp(descriptor, response, false, deadline); return;
  }
  const bool is_head = parsed->method == ckgit::HttpMethod::kHead;
  const bool is_post = parsed->method == ckgit::HttpMethod::kPost;
  ckgit::Route route;
  std::optional<ckgit::ProjectSummary> project;
  try {
    route = ckgit::parseHttpRoute(parsed->target);
    // The dashboard is read-only apart from the CI cancel endpoint; a POST to
    // anything else is refused rather than silently treated as a GET.
    if (is_post && route.kind != ckgit::RouteKind::kCiCancel) {
      throw ckgit::WebError(405, "This resource is read-only.");
    }
    if (route.kind == ckgit::RouteKind::kTable) {
      auto projects = index.tableSnapshot();
      if (route.sort_by_name) std::sort(projects.begin(), projects.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
      response.body = ckgit::renderProjectTable(projects, route.sort_by_name);
    } else if (route.kind == ckgit::RouteKind::kCiRunners) {
      std::vector<ckgit::CiRunnerRecord> runners;
      std::vector<ckgit::CiClaim> claims;
      if (state_root.has_value()) {
        runners = ckgit::loadCiRunnerRecords(*state_root);
        claims = ckgit::listCiClaims(*state_root);
      }
      response.body = ckgit::pageLayout(
          "CI runners",
          ckgit::renderCiRunners(runners, claims, static_cast<std::uint64_t>(std::time(nullptr)), primary_labels));
    } else {
      project = index.find(route.project);
      if (route.kind == ckgit::RouteKind::kNotFound || !project) throw ckgit::WebError(404, "Page was not found.");
      project->ssh_clone_target = ssh_clone_target;
      // Link the project's published Pages site when one exists. It lives on the
      // separate ck-pagesd origin (a distinct port, often a distinct public
      // name). Prefer the configured public Pages URL; otherwise derive the
      // origin from the advertised clone host (a LAN name that also serves
      // Pages) and pages_http_port, since the request Host is usually a loopback
      // tunnel to the dashboard that cannot reach the Pages port; fall back to
      // the request Host only when neither is configured.
      if (pages_root.has_value()) {
        std::error_code pages_ec;
        if (std::filesystem::exists(*pages_root / route.project / "current", pages_ec)) {
          if (pages_public_url.has_value() && !pages_public_url->empty()) {
            std::string base = *pages_public_url;
            while (!base.empty() && base.back() == '/') base.pop_back();
            project->pages_site_url = base + "/" + route.project + "/";
          } else if (pages_http_port.has_value()) {
            std::string host;
            if (!ssh_clone_target.empty()) {
              const auto at = ssh_clone_target.rfind('@');
              host = at == std::string::npos ? ssh_clone_target : ssh_clone_target.substr(at + 1);
            }
            if (host.empty()) host = parsed->host;
            if (!host.empty()) {
              std::size_t port_colon;
              if (host.front() == '[') {  // [IPv6]:port
                const auto bracket = host.find(']');
                port_colon = bracket == std::string::npos ? std::string::npos : host.find(':', bracket);
              } else {
                port_colon = host.rfind(':');
              }
              if (port_colon != std::string::npos) host.erase(port_colon);
              project->pages_site_url = "http://" + host + ":" + std::to_string(*pages_http_port) + "/" + route.project + "/";
            }
          }
        }
      }
      // A hand-deleted repository is hidden immediately, even before the sweep.
      const auto repository = ckgit::bareRepositoryPath(root, route.project);
      const auto status = std::filesystem::symlink_status(repository);
      if (!std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) throw ckgit::WebError(404, "Repository was not found.");
      if (route.kind == ckgit::RouteKind::kCiLogStream) {
        // A live Server-Sent-Events tail of one step's log. GET only; verify the
        // run exists, then stream directly (the stream writes its own response)
        // and return without the buffered sendHttp path.
        const auto run = index.readCiRun(route.project, route.run_id);
        if (!run) throw ckgit::WebError(404, "CI run was not found.");
        if (is_head) {
          response.content_type = "text/event-stream";
        } else {
          // A reconnecting EventSource resumes from the byte offset it last saw.
          std::uint64_t start_offset = 0;
          if (!parsed->last_event_id.empty()) {
            const auto& id = parsed->last_event_id;
            const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), start_offset);
            if (error != std::errc{} || end != id.data() + id.size()) start_offset = 0;
          }
          streamCiLog(descriptor, index, route.project, route.run_id,
                      static_cast<std::size_t>(std::max(0, route.step)), start_offset);
          return;
        }
      } else if (route.kind == ckgit::RouteKind::kCiCancel) {
        // The single mutating endpoint: POST only, same-origin only. It drops a
        // cancel marker (via the index) that the runner honours; the browser is
        // sent back to the live run page, which shows the result.
        if (!is_post) throw ckgit::WebError(405, "Cancelling a run requires a POST request.");
        // Reject a request that declares a foreign origin. An absent or opaque
        // ("null", which some embedded and privacy-mode browsers send for a
        // same-origin form post) Origin is allowed: this endpoint is loopback-
        // only and carries no credentials, so a run's unguessable id is the real
        // barrier to a cross-site cancel.
        if (!parsed->origin.empty() && parsed->origin != "null" &&
            !ckgit::isSameLoopbackOrigin(parsed->origin, parsed->host)) {
          throw ckgit::WebError(403, "Cross-origin request refused.");
        }
        const auto existing = index.readCiRun(route.project, route.run_id);
        if (!existing) throw ckgit::WebError(404, "CI run was not found.");
        if (ckgit::ciRunStatusIsActive(existing->status) ||
            (state_root && ckgit::isCiRunUnpublished(*state_root, route.run_id))) {
          if (!index.cancelCiRun(route.project, route.run_id)) {
            throw ckgit::WebError(409, "CI run could not be cancelled.");
          }
          index.refreshMetadata(route.project);
        }
        response.status = 303;
        response.location = "/project/" + route.project + "/ci/" + route.run_id;
        response.body = ckgit::pageLayout("Cancelling", "<h1>Cancelling\xe2\x80\xa6</h1><p><a href=\"" +
            ckgit::htmlEscape(response.location) + "\">Return to the run</a></p>", &*project);
      } else if (route.kind == ckgit::RouteKind::kCiRuns && state_root) {
        std::map<std::string, ckgit::CiRunRow> rows;
        const auto queue = ckgit::loadCiQueueSnapshot(*state_root);
        for (const auto& run : project->ci_runs) {
          auto& row = rows[run.run_id];
          row.jobs = index.readCiJobs(project->name, run.run_id);
          if (ckgit::ciRunStatusIsActive(run.status))
            row.waiting = ckgit::summarizeCiRunWait(*state_root, queue, project->name, run.run_id);
        }
        ckgit::PageContext ci_context{{}, {}, "ci", {}, 0, 0};
        response.body = ckgit::pageLayout(project->name + " \xc2\xb7 CI", ckgit::renderCiRuns(*project, rows), &*project,
                                          &ci_context, ckgit::ciAnyActiveRun(project->ci_runs) ? 3u : 0u);
      } else if (route.kind == ckgit::RouteKind::kCiRun) {
        // The live status page reads the run fresh from disk (not the cached
        // snapshot) plus the running step's log tail. While active it carries
        // a nonce'd follow script (see renderCiRunDetail) and a lightweight
        // meta-refresh as a no-JS fallback in case that script never runs.
        const auto run = index.readCiRun(route.project, route.run_id);
        if (!run) throw ckgit::WebError(404, "CI run was not found.");
        const ckgit::CiRunDisplay display = ckgit::ciRunDisplay(*run);
        ckgit::CiRunPage page;
        page.jobs = index.readCiJobs(project->name, run->run_id);
        if (state_root) {
          page.info = ckgit::loadCiRunInfo(*state_root, ckgit::loadCiQueueSnapshot(*state_root), *run, true);
          page.failures = ckgit::loadCiFailures(*state_root, *run);
          page.cancel_requested = ckgit::isCiCancelRequested(*state_root, route.project, route.run_id);
        }
        // Only the end of the running step's log is shown (and the live
        // stream follows from there), so read just that: a step log may be
        // far larger than a whole-file read allows.
        page.live_step = run->steps.size();
        if (display.active && page.jobs.empty()) {
          if (const auto tail = index.readCiLogTail(route.project, route.run_id, page.live_step, 64 * 1024)) {
            page.live_log = tail->bytes;
          }
        }
        const bool has_sse_script = page.live_log.has_value();
        if (has_sse_script) page.nonce = generateNonce();
        ckgit::PageContext ci_context{{}, {}, "ci", {}, 0, 0};
        response.body = ckgit::pageLayout(project->name + " \xc2\xb7 CI run",
            ckgit::renderCiRunDetail(*project, *run, page), &*project, &ci_context,
            display.active || page.info.publication ? 3u : 0u, has_sse_script);
        if (has_sse_script) {
          // Scope the relaxation to this page only, matching the per-step log
          // page: a nonce'd follow script and a same-origin EventSource.
          response.csp = "default-src 'none'; style-src 'unsafe-inline'; script-src 'nonce-" + page.nonce +
                         "'; connect-src 'self'; form-action 'self'";
        }
      } else if (route.kind == ckgit::RouteKind::kCiArtifact) {
        if (state_root) download = ckgit::openCiArtifact(*state_root, route.project, route.run_id, route.path);
        if (!download) throw ckgit::WebError(404, "Artifact was not found.");
        response.raw = true;
        response.content_type = "application/x-tar";
        response.filename = route.path + ".tar";
      } else if (route.kind == ckgit::RouteKind::kReleaseAsset) {
        if (state_root) download = ckgit::openCiReleaseAsset(*state_root, route.project, route.run_id, route.path);
        if (!download) throw ckgit::WebError(404, "Release asset was not found.");
        response.raw = true;
        response.content_type = "application/x-tar";
        response.filename = route.path + ".tar";
      } else if (route.kind == ckgit::RouteKind::kCiLog) {
        const int step = std::max(0, route.step);
        // A step log can exceed what one page holds (up to ci_max_log_bytes);
        // show its last part, and say how much was left out.
        const auto tail =
            index.readCiLogTail(route.project, route.run_id, static_cast<std::size_t>(step), ckgit::kProjectIndexCiLogLimit);
        if (!tail) throw ckgit::WebError(404, "CI log was not found.");
        std::optional<std::string> log = tail->bytes;
        if (tail->total > tail->bytes.size()) {
          const std::size_t newline = log->find('\n');
          if (newline != std::string::npos) log->erase(0, newline + 1);  // start at a whole line
          log->insert(0, "[earlier output omitted: showing the last " + std::to_string(log->size() >> 10) +
                             " KiB of " + std::to_string(tail->total >> 10) + " KiB]\n");
        }
        const std::string nonce = generateNonce();
        ckgit::PageContext ci_context{{}, {}, "ci", {}, 0, 0};
        response.body = ckgit::pageLayout(project->name + " \xc2\xb7 CI log",
            ckgit::renderCiLogView(*project, route.run_id, step, *log, nonce), &*project, &ci_context);
        // Scope the relaxation to this page only: its nonce'd follow script and a
        // same-origin EventSource; every other page keeps the strict default.
        response.csp = "default-src 'none'; style-src 'unsafe-inline'; script-src 'nonce-" + nonce +
                       "'; connect-src 'self'";
      } else if (route.kind == ckgit::RouteKind::kArchive) {
        ckgit::WebRepository repo(repository, deadline);
        const auto resolved = repo.resolve(route.ref);
        const std::string short_id = resolved.id.substr(0, 12);
        response.etag = "\"archive-" + resolved.id + "-" + route.path + "\"";
        if (ckgit::httpEtagMatches(parsed->if_none_match, response.etag)) {
          response.status = 304;
        } else {
          constexpr std::size_t kMaximumArchiveBytes = 64 * 1024 * 1024;
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
          if (remaining.count() <= 0) throw ckgit::WebError(503, "Archive request exceeded its time limit.");
          const auto archived = ckgit::runProcess(
              {"git", "--no-optional-locks", "--git-dir", repository.string(),
               "archive", "--format=" + route.path,
               "--prefix=" + route.project + "-" + short_id + "/",
               resolved.id},
              std::min(remaining, std::chrono::milliseconds(20000)), kMaximumArchiveBytes);
          if (archived.timed_out) throw ckgit::WebError(503, "Archive generation exceeded the time limit.");
          if (archived.output_truncated) throw ckgit::WebError(413, "Archive exceeds the 64 MiB download limit.");
          if (archived.exit_code != 0) throw ckgit::WebError(503, "Archive could not be generated.");
          response.raw = true;
          response.mutable_raw = !ckgit::isObjectId(route.ref);
          response.content_type = route.path == "tar.gz" ? "application/gzip" : "application/x-tar";
          response.filename = route.project + "-" + short_id + "." + route.path;
          response.body = archived.output;
        }
      } else if (route.kind == ckgit::RouteKind::kSearch && route.ref.empty() && !parsed->query_string.empty()) {
        const auto q_param = ckgit::parseQueryParameter(parsed->query_string, "q");
        if (q_param.has_value() && !q_param->empty()) {
          if (q_param->size() > ckgit::kMaximumSearchQueryBytes) {
            throw ckgit::WebError(400, "Search query exceeds the 256-byte limit.");
          }
          const auto ref_param = ckgit::parseQueryParameter(parsed->query_string, "ref");
          std::string target_ref = ref_param.value_or(std::string{});
          if (target_ref.empty() && project->valid_head) {
            target_ref = !project->default_branch.empty() ? "heads/" + project->default_branch : project->head_id;
          }
          const std::string destination = "/project/" + route.project + "/search/" +
              ckgit::encodePathSegment(target_ref) + ":" + ckgit::encodeRouteToken(*q_param);
          if (ckgit::parseHttpRoute(destination).kind != ckgit::RouteKind::kSearch) {
            throw ckgit::WebError(400, "Invalid search parameters.");
          }
          response.status = 303;
          response.location = destination;
          response.body = ckgit::pageLayout("Search", "<p><a href=\"" + ckgit::htmlEscape(destination) +
              "\">View search results</a></p>", &*project);
        } else {
          response = ckgit::renderDashboard(route, *project, repository, deadline, parsed->if_none_match);
        }
      } else {
        response = ckgit::renderDashboard(route, *project, repository, deadline, parsed->if_none_match);
        if (response.status == 302 && (response.raw || response.location.empty() ||
            ckgit::parseHttpRoute(response.location).kind == ckgit::RouteKind::kNotFound)) {
          throw ckgit::WebError(503, "The destination could not be prepared. Try again shortly.");
        }
      }
    }
  } catch (const ckgit::WebError& error) {
    download.reset();
    if (project.has_value()) {
      response = ckgit::renderDashboardError(route, *project, error.status, error.what());
    } else {
      response.status = error.status;
      response.body = ckgit::pageLayout("Repository view unavailable", "<h1>Repository view unavailable</h1><p>" + ckgit::htmlEscape(error.what()) + "</p>");
    }
    if (error.status == 405) {
      response.allow = route.kind == ckgit::RouteKind::kCiCancel ? "POST" : "GET, HEAD";
    }
  } catch (const std::exception&) {
    download.reset();
    const std::string message = "Repository data exceeded a limit or could not be read. Try again shortly.";
    if (project.has_value()) {
      response = ckgit::renderDashboardError(route, *project, 503, message);
    } else {
      response.status = 503;
      response.body = ckgit::pageLayout("View unavailable", "<h1>View unavailable</h1><p>" + message + "</p>");
    }
  }
  sendHttp(descriptor, response, is_head, deadline, download ? &*download : nullptr, parsed->range);
}

void serveHttp(int listener, const std::filesystem::path& root, ckgit::ProjectIndex& index,
                const std::string& ssh_clone_target, std::optional<std::filesystem::path> state_root,
                std::optional<std::filesystem::path> pages_root, std::optional<unsigned short> pages_http_port,
                std::optional<std::string> pages_public_url, std::vector<std::string> primary_labels) {
  // Live log streams (SSE) hold a worker for their duration, bounded by
  // kMaxLogStreams; the extra workers keep ordinary requests responsive.
  constexpr std::size_t kHttpWorkerCount = 8;
  constexpr std::size_t kMaximumQueuedHttpClients = 12;
  struct Client { int descriptor; Deadline deadline; };
  std::deque<Client> queue;
  std::mutex mutex;
  std::condition_variable ready;
  bool stopping = false;
  std::vector<std::thread> workers;
  for (std::size_t i = 0; i < kHttpWorkerCount; ++i) workers.emplace_back([&] {
    while (true) {
      Client client;
      {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&] { return stopping || !queue.empty(); });
        if (stopping) return;
        client = queue.front(); queue.pop_front();
      }
      try { handleHttpClient(client.descriptor, root, index, client.deadline, ssh_clone_target, state_root, pages_root, pages_http_port, pages_public_url, primary_labels); } catch (...) {}
      close(client.descriptor);
    }
  });
  while (!stop_requested) {
    pollfd pending{listener, POLLIN, 0};
    if (poll(&pending, 1, 250) <= 0) continue;
    const int client = accept(listener, nullptr, nullptr);
    if (client < 0) continue;
    fcntl(client, F_SETFD, FD_CLOEXEC);
    {
      std::lock_guard lock(mutex);
      if (queue.size() >= kMaximumQueuedHttpClients) { close(client); continue; }
      queue.push_back({client, std::chrono::steady_clock::now() + std::chrono::seconds(30)});
    }
    ready.notify_one();
  }
  {
    std::lock_guard lock(mutex); stopping = true;
    for (const auto& client : queue) close(client.descriptor);
    queue.clear();
  }
  ready.notify_all();
  for (auto& worker : workers) worker.join();
  close(listener);
}

int serve(const Options& options) {
  const auto repository_root = ckgit::validatedRepositoryRoot(options.repo_root);
  const std::optional<std::filesystem::path> state_root = options.state_root.has_value()
      ? std::optional<std::filesystem::path>(ckgit::validatedMetadataRoot(*options.state_root))
      : std::nullopt;
  if (state_root.has_value()) ckgit::recordRuntimeComponent(*state_root, "ck-git-hostingd", ckgit::buildVersion());
  ckgit::ProjectIndex index(repository_root, state_root);
  index.start();
  const int listener = bindSocket(options.control_socket);
  fcntl(listener, F_SETFD, FD_CLOEXEC);
  unsigned short bound_http_port = 0;
  const int http_listener = options.http_port.has_value() ? bindHttpSocket(*options.http_port, &bound_http_port) : -1;
  std::cout << "ck-git-hostingd: control socket ready\n" << std::flush;
  std::thread http_thread;
  if (http_listener >= 0) {
    std::cout << "ck-git-hostingd: loopback HTTP ready on " << bound_http_port << "\n" << std::flush;
    http_thread = std::thread(serveHttp, http_listener, repository_root, std::ref(index), options.ssh_clone_target.value_or(""), state_root, options.pages_root, options.pages_http_port, options.pages_public_url, options.ci_runner_labels);
  }
  while (!stop_requested) {
    pollfd ready{listener, POLLIN, 0};
    if (poll(&ready, 1, 250) <= 0) continue;
    const int client = accept(listener, nullptr, nullptr);
    if (client < 0) {
      if (errno == EINTR) {
        continue;
      }
      close(listener);
      throw std::runtime_error("could not accept control connection");
    }
    fcntl(client, F_SETFD, FD_CLOEXEC);
    try {
      setSocketTimeouts(client);
      if (!sameUserPeer(client)) {
        sendError(client, "peer", "untrusted local peer");
      } else {
        const auto request = ckgit::parseControlRequest(readRequest(client));
        if (!request.has_value()) {
          sendError(client, "request", "invalid control request");
        } else {
          answerControlRequest(client, *request, repository_root, state_root, options.hook_directory, index);
        }
      }
    } catch (const RequestRefusal& refusal) {
      sendError(client, refusal.code(), refusal.what());
    } catch (const std::exception& error) {
      // The client only ever sees the generic "internal" code below -- sending
      // the real reason back over the control protocol would leak repository
      // paths and Git error text to whatever asked. Log it here instead, or a
      // transient failure is unrecoverable noise with no way to diagnose it.
      std::cerr << "ck-git-hostingd: warning: control operation failed: " << error.what() << "\n" << std::flush;
      sendError(client, "internal", "control operation failed");
    }
    close(client);
  }
  close(listener);
  if (http_thread.joinable()) {
    http_thread.join();
  }
  return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
  try {
    if (argc >= 2 && (std::string(argv[1]) == "--version" || std::string(argv[1]) == "-V")) {
      std::cout << ckgit::versionLine("ck-git-hostingd");
      return 0;
    }
    Options options;
    if (!parseOptions(argc, argv, &options)) {
      usage(std::cerr);
      return 2;
    }
    applyServerConfig(&options);
    if (options.check_only) {
      std::cout << ckgit::renderServerConfig(effectiveConfig(options));
      return 0;
    }
    installSignalHandlers();
    return serve(options);
  } catch (const std::exception& error) {
    std::cerr << "ck-git-hostingd: " << error.what() << "\n";
    return 1;
  }
}
