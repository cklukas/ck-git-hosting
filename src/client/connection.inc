// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace, before every command. How
// ckgit reaches its one server: control requests, Git's own transfers, one SSH
// connection shared by several of them, and what a failed attempt means.

// Why a child failed, in one safe line: the timeout, or the exit code with what
// Git or ssh said. Git names the refused refs ("! ref [rejected] (reason)") or
// the files in the way on lines of their own, and ends with a generic summary,
// so the specific lines win.
std::string describeProcessFailure(const ckgit::ProcessResult& result, std::chrono::milliseconds timeout) {
  if (result.timed_out) {
    return "timed out after " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(timeout).count()) +
           " s";
  }
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < result.output.size()) {
    const std::size_t end = std::min(result.output.find('\n', start), result.output.size());
    std::string line = result.output.substr(start, end - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
    // Progress lines overwrite each other; only the last state is a line.
    if (const auto overwritten = line.rfind('\r'); overwritten != std::string::npos) line.erase(0, overwritten + 1);
    if (!line.empty()) lines.push_back(std::move(line));
    start = end + 1;
  }
  const auto startsWith = [](const std::string& line, std::string_view prefix) { return line.rfind(prefix, 0) == 0; };
  std::string chosen;
  // Refused refs, except those refused only because another one was.
  std::size_t refused = 0;
  for (const auto& line : lines) {
    if (!startsWith(line, "!") || line.find("atomic push failed") != std::string::npos) continue;
    if (++refused <= 3) chosen += (chosen.empty() ? "" : "; ") + line;
  }
  if (refused > 3) chosen += "; and " + std::to_string(refused - 3) + " more";
  const auto prefer = [&](auto predicate) {
    if (!chosen.empty()) return;
    for (std::size_t index = 0; index < lines.size(); ++index) {
      if (!predicate(lines[index])) continue;
      chosen = lines[index];
      // Git lists the files or branches it means indented below the message.
      std::size_t listed = 0;
      for (std::size_t next = index + 1; next < lines.size() && lines[next].front() == '\t'; ++next) {
        if (++listed <= 5) chosen += (listed == 1 ? " " : ", ") + lines[next].substr(1);
      }
      if (listed > 5) chosen += ", and " + std::to_string(listed - 5) + " more";
      return;
    }
  };
  prefer([&](const std::string& line) { return startsWith(line, "!"); });
  prefer([&](const std::string& line) { return startsWith(line, "remote: ") && line.size() > 8; });
  prefer([&](const std::string& line) {
    return startsWith(line, "ssh: ") || line.find("Permission denied (") != std::string::npos ||
           startsWith(line, "Host key verification failed");
  });
  prefer([&](const std::string& line) { return startsWith(line, "fatal: "); });
  prefer([&](const std::string& line) {
    return startsWith(line, "error: ") && !startsWith(line, "error: failed to push some refs");
  });
  if (chosen.empty()) {
    // Git ends a refused push with a generic summary; the line before it, for
    // example a local pre-push hook's own message, is the useful one.
    for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
      if (!startsWith(*line, "error: failed to push some refs")) {
        chosen = *line;
        break;
      }
    }
  }
  if (chosen.empty() && !lines.empty()) chosen = lines.back();
  for (auto& character : chosen) {
    if (static_cast<unsigned char>(character) < 0x20 || character == 0x7f) character = ' ';
  }
  if (chosen.size() > 600) {
    chosen.resize(600);
    while (!chosen.empty() && !ckgit::isValidUtf8(chosen)) chosen.pop_back();
  }
  return "exit code " + std::to_string(result.exit_code) + (chosen.empty() ? "" : ": " + chosen);
}

// While one of these lives, the first proof that the server cannot be reached
// answers every later request too: a command over many projects waits for one
// connection attempt, not for one per project. Commands that poll and expect
// to recover, such as `ckgit ci watch`, do not create one.
class ServerAttempt {
 public:
  ServerAttempt() : outer_(current_) { current_ = this; }
  ~ServerAttempt() { current_ = outer_; }
  ServerAttempt(const ServerAttempt&) = delete;
  ServerAttempt& operator=(const ServerAttempt&) = delete;

  static const ckgit::ProcessResult* knownFailure() {
    return current_ != nullptr && current_->failure_.has_value() ? &*current_->failure_ : nullptr;
  }
  static bool active() { return current_ != nullptr; }
  static void record(const ckgit::ProcessResult& result) {
    if (current_ != nullptr && !current_->failure_.has_value()) current_->failure_ = result;
  }

 private:
  static inline ServerAttempt* current_ = nullptr;
  ServerAttempt* outer_;
  std::optional<ckgit::ProcessResult> failure_;
};

// ssh reserves exit status 255 for its own failures: no route, refused, a
// changed host key, or a rejected key. The server's programs never use it.
bool isConnectionFailure(const ckgit::ProcessResult& result) { return result.timed_out || result.exit_code == 255; }

// One SSH connection carrying several requests and transfers. Only OpenSSH on
// POSIX systems can share one; everywhere else, and whenever sharing cannot be
// set up, each request connects by itself as before.
class SharedConnection {
 public:
  // Opens the connection when `requests` more of them are expected and that
  // saves connecting again.
  SharedConnection(const ckgit::ClientConfig& config, std::size_t requests) {
#ifndef _WIN32
    if (requests < 2 || active_ != nullptr || ServerAttempt::knownFailure() != nullptr) return;
    const auto socket = config.config_directory / (".ssh-" + std::to_string(getpid()));
    // ssh creates the socket under a longer temporary name; Unix socket
    // paths are limited to about a hundred bytes.
    if (socket.native().size() + 18 > 103) return;
    path_ = ckgit::pathToUtf8(socket);
    server_ = config.server;
    std::error_code error;
    // Only a crash can have left one of this process's number behind.
    std::filesystem::remove(socket, error);
    // The connection stays in the background, detached from our pipes because
    // it logs to a file, and ends itself soon after its last use even if this
    // process is killed before it can close it.
    const auto opened = ckgit::runProcess(
        {"ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "RequestTTY=no", "-o", "ClearAllForwardings=yes",
         "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=3", "-o", "ControlMaster=yes",
         "-o", "ControlPersist=20", "-o", "ControlPath=" + escapedPath(), "-E", "/dev/null", server_, "ckgit-rpc 1 ping"},
        std::chrono::seconds(20), 4096);
    opened_ = std::filesystem::is_socket(std::filesystem::symlink_status(socket, error));
    if (opened_ && opened.exit_code == 0 && !opened.timed_out) active_ = this;
#else
    static_cast<void>(config);
    static_cast<void>(requests);
#endif
  }
  ~SharedConnection() {
    if (active_ == this) active_ = nullptr;
    if (!opened_) return;
    try {
      static_cast<void>(ckgit::runProcess({"ssh", "-o", "ControlPath=" + escapedPath(), "-O", "exit", server_},
                                          std::chrono::seconds(5), 4096));
    } catch (const std::exception&) {
      // It ends by itself.
    }
    std::error_code error;
    std::filesystem::remove(ckgit::pathFromUtf8(path_), error);
  }
  SharedConnection(const SharedConnection&) = delete;
  SharedConnection& operator=(const SharedConnection&) = delete;

  // Options that send an ssh process through the shared connection, if any.
  static std::vector<std::string> options() {
    if (active_ == nullptr) return {};
    return {"-o", "ControlMaster=no", "-o", "ControlPath=" + active_->escapedPath()};
  }

 private:
  // ssh expands % sequences in the path.
  std::string escapedPath() const {
    std::string escaped;
    for (const char character : path_) escaped += character == '%' ? "%%" : std::string(1, character);
    return escaped;
  }

  static inline SharedConnection* active_ = nullptr;
  std::string path_;
  std::string server_;
  bool opened_{false};
};

// Git's transport ssh gets the same non-interactive, keepalive settings as
// the control channel unless the user already configured a command; a dead
// connection then fails within minutes instead of holding the lock for hours.
// Resolving the absolute ssh executable ensures Git (including Git for Windows
// with MSYS2) invokes the same OpenSSH binary and agent as controlRpc/doctor.
constexpr const char* kTransferSshOptions =
    " -o BatchMode=yes -o ConnectTimeout=15 -o ServerAliveInterval=30 -o ServerAliveCountMax=6";

std::string buildTransferSshCommand() {
  std::string executable = "ssh";
  try {
    executable = ckgit::resolveProcessExecutable("ssh");
  } catch (const std::exception&) {
    executable = "ssh";
  }
#ifdef _WIN32
  std::replace(executable.begin(), executable.end(), '\\', '/');
#endif
  std::string command = (executable == "ssh" ? executable : posixShellQuote(executable)) + kTransferSshOptions;
  for (const auto& option : SharedConnection::options()) command += " " + posixShellQuote(option);
  return command;
}

// False only when there is certainly no such process on this device.
bool processMayRun(const std::string& number) {
  unsigned long process = 0;
  const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), process);
  if (error != std::errc{} || end != number.data() + number.size() || process == 0 || process > 0x7fffffff) {
    return true;
  }
#ifdef _WIN32
  const auto handle = OpenProcess(SYNCHRONIZE, FALSE, process);
  if (handle == nullptr) return GetLastError() != ERROR_INVALID_PARAMETER;
  const bool running = WaitForSingleObject(handle, 0) == WAIT_TIMEOUT;
  CloseHandle(handle);
  return running;
#else
  return kill(static_cast<pid_t>(process), 0) == 0 || errno != ESRCH;
#endif
}

// A private file that lives as long as one Git command reads it, for lists that
// a command line cannot hold. It is named after this process, so that the next
// transfer can remove what an interrupted one left behind.
class TransferInput {
 public:
  TransferInput(const ckgit::ClientConfig& config, const std::string& content) {
    std::error_code error;
    for (std::filesystem::directory_iterator entry(config.config_directory, error), end; !error && entry != end;
         entry.increment(error)) {
      const auto name = ckgit::pathToUtf8(entry->path().filename());
      std::error_code ignored;
      if (name.rfind(kPrefix, 0) == 0 && !processMayRun(name.substr(kPrefix.size()))) {
        std::filesystem::remove(entry->path(), ignored);
      }
    }
#ifdef _WIN32
    const auto process = std::to_string(GetCurrentProcessId());
#else
    const auto process = std::to_string(getpid());
#endif
    path_ = std::filesystem::absolute(config.config_directory / (kPrefix + process));
    std::ofstream output(path_, std::ios::binary | std::ios::trunc);
    output << content;
    output.close();
    if (!output) {
      std::filesystem::remove(path_, error);
      throw std::runtime_error("could not write " + ckgit::pathToUtf8(path_));
    }
  }
  ~TransferInput() {
    std::error_code error;
    std::filesystem::remove(path_, error);
  }
  TransferInput(const TransferInput&) = delete;
  TransferInput& operator=(const TransferInput&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  static inline const std::string kPrefix = "transfer-refs-";
  std::filesystem::path path_;
};

// Options for a Git command that talks to the server. `ssh_configured` says
// that the user chose core.sshCommand, which then stays in charge, as does an
// SSH command from the environment.
ckgit::ProcessOptions serverGitOptions(bool ssh_configured) {
  ckgit::ProcessOptions options;
  options.timeout = kTransferTimeout;
  options.output_limit = kTransferOutputLimit;
  // A partial clone may complete itself during a transfer, unlike during the
  // inspections around it.
  options.environment["GIT_NO_LAZY_FETCH"] = std::nullopt;
  if (!ssh_configured && !getEnvUtf8("GIT_SSH_COMMAND").has_value() && !getEnvUtf8("GIT_SSH").has_value()) {
    options.environment["GIT_SSH_COMMAND"] = buildTransferSshCommand();
  }
  return options;
}

// Interactive runs show Git's own transfer progress on the terminal; scheduled
// runs keep everything captured.
ckgit::ProcessOptions transferOptions(bool ssh_configured) {
  auto options = serverGitOptions(ssh_configured);
  options.inherit_stderr = isatty(STDERR_FILENO) != 0;
  return options;
}

// The server that answered a control request in this run.
std::optional<ckgit::ClientConfig> reached_server;
// Its version, once a reply has named it.
std::string seen_server_version;

// Runs one control operation over SSH and returns its bounded reply. The
// request is checked against the same operation table the server applies, so
// a malformed request fails here instead of as an opaque remote denial.
ckgit::ProcessResult controlRpc(const ckgit::ClientConfig& config, std::string_view operation,
                                const std::vector<std::string>& arguments = {}) {
  if (!ckgit::isValidControlOperation(operation, arguments)) {
    throw std::invalid_argument("invalid control request for " + std::string(operation));
  }
  if (const auto* failure = ServerAttempt::knownFailure()) return *failure;
  std::string request = "ckgit-rpc 1 " + std::string(operation);
  for (const auto& argument : arguments) request += " " + argument;
  std::vector<std::string> command{"ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "RequestTTY=no",
                                   "-o", "ClearAllForwardings=yes"};
  const auto shared = SharedConnection::options();
  command.insert(command.end(), shared.begin(), shared.end());
  command.insert(command.end(), {config.server, request});
  auto result = ckgit::runProcess(command, kControlTimeout, ckgit::kMaximumControlResponseBytes + 4096);
  if (isConnectionFailure(result)) ServerAttempt::record(result);
  else if (result.exit_code == 0) reached_server = config;
  return result;
}

// Runs a Git command that transfers something to or from the server, unless
// the server is already known to be out of reach. A failed transfer may mean
// this project's problem or a server that went away. One control request tells
// them apart, so that the projects after this one are not each tried in vain.
ckgit::ProcessResult runTransfer(const ckgit::ClientConfig& config, const std::vector<std::string>& command,
                                 const ckgit::ProcessOptions& options) {
  if (const auto* failure = ServerAttempt::knownFailure()) {
    auto result = *failure;
    if (result.timed_out) {
      // How long that request waited is not how long this one did.
      result.timed_out = false;
      result.exit_code = 255;
      result.output = "ssh: the server stopped answering";
    }
    return result;
  }
  auto result = ckgit::runProcess(command, options);
  if ((result.exit_code != 0 || result.timed_out) && ServerAttempt::active()) {
    static_cast<void>(controlRpc(config, "ping"));
  }
  return result;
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

// The server could not be reached: not the project's fault, and no other
// request would fare better.
class ServerUnreachableError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// What the server calls "internal" is a failure whose text stays in its own
// log, because it may name paths; say where the reason is instead.
std::string controlErrorText(const std::string& code, const std::string& message) {
  if (code == "internal") {
    return "the server could not complete the request; its log has the reason "
           "(journalctl -u ck-git-hosting on the server)";
  }
  std::string safe = message;
  for (auto& character : safe) {
    if (static_cast<unsigned char>(character) < 0x20 || static_cast<unsigned char>(character) > 0x7e) character = '?';
  }
  return safe;
}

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
    const auto code = line.substr(6, space == std::string::npos ? std::string::npos : space - 6);
    throw ControlReplyError(code, controlErrorText(code, space == std::string::npos ? line : line.substr(space + 1)));
  }
  if (result.output.find("denied: command is not an allowed") != std::string::npos) {
    throw UnsupportedOperationError("the server at " + config.server + " does not offer " + std::string(operation) +
                                    "; upgrade ck-git-hosting on the server to this client's version");
  }
  if (isConnectionFailure(result)) {
    throw ServerUnreachableError("could not reach " + config.server + " (" +
                                 describeProcessFailure(result, kControlTimeout) + ")");
  }
  throw std::runtime_error("could not " + std::string(action) + " on " + config.server + " (" +
                           describeProcessFailure(result, kControlTimeout) + ")");
}
