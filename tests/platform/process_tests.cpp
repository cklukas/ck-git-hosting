// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/process.hpp"
#include "ckgit/windows.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/ci_runner_protocol.hpp"
#include "ckgit/ci_remote.hpp"
#include "ckgit/temp_directory.hpp"
#include "ckgit/path_utf8.hpp"
#include <fstream>
#include <cstdlib>
#include <sstream>
#include "ckgit/web_renderer.hpp"
#include "../hang_guard.hpp"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <map>
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <io.h>
#include <fcntl.h>
#else
#include "ckgit/descriptors.hpp"
#include <cerrno>
#include <netinet/in.h>
#include <sys/wait.h>
#endif

namespace {
void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}
#ifndef _WIN32
bool closesOnExec(int fd) { return (::fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0; }

void testDescriptors(const std::string& self) {
  int ends[2] = {-1, -1};
  char byte = 0;
  require(ckgit::openPipe(ends) && closesOnExec(ends[0]) && closesOnExec(ends[1]), "a pipe closes on exec");
  require(::write(ends[1], "p", 1) == 1 && ::read(ends[0], &byte, 1) == 1 && byte == 'p', "the second end is written to");
  for (const int fd : ends) ::close(fd);
  require(ckgit::openSocketPair(ends) && closesOnExec(ends[0]) && closesOnExec(ends[1]), "a socket pair closes on exec");
  for (const int fd : ends) ::close(fd);

  const int listener = ckgit::openSocket(AF_INET, SOCK_STREAM);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  require(closesOnExec(listener) && ::bind(listener, reinterpret_cast<sockaddr*>(&address), size) == 0 && ::listen(listener, 1) == 0 &&
              ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0,
          "a socket closes on exec");
  const int client = ckgit::openSocket(AF_INET, SOCK_STREAM);
  require(::connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0, "connect to the fixture");
  const int accepted = ckgit::acceptConnection(listener);
  require(accepted >= 0 && closesOnExec(accepted), "an accepted connection closes on exec");
  for (const int fd : {accepted, client, listener}) ::close(fd);
  errno = 0;
  require(ckgit::acceptConnection(-1) == -1 && errno == EBADF && ckgit::openSocket(-1, SOCK_STREAM) == -1, "a failure keeps its reason");

  // Open and not marked, as a library or a std::ifstream in another thread
  // leaves it.
#if defined(__GLIBC__)
#if !__GLIBC_PREREQ(2, 34)
  return;
#endif
#elif !defined(__APPLE__)
  return;
#endif
  const int unmarked = ::open("/dev/null", O_RDONLY);
  require(unmarked > 2 && !closesOnExec(unmarked), "open an unmarked descriptor");
  const auto captured = ckgit::runProcess({self, "descriptors"}, kHangGuard);
  require(captured.exit_code == 0, captured.output.c_str());
  const std::string message = "gets only its standard descriptors";
  const auto deadline = std::chrono::steady_clock::now() + kHangGuard;
  {
    ckgit::ProcessStream stream({self, "descriptors"});
    ckgit::ManagedProcess background({self, "descriptors"});
    while ((!stream.poll() || !background.poll()) && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(stream.poll() == 0, ("a stream process " + message).c_str());
    require(background.poll() == 0, ("a background process " + message).c_str());
  }
  int status = -1;
  const pid_t attached = ckgit::spawnAttachedProcess({self, "descriptors"});
  while (::waitpid(attached, &status, 0) < 0 && errno == EINTR) {}
  require(WIFEXITED(status) && WEXITSTATUS(status) == 0, ("an attached process " + message).c_str());
  ::close(unmarked);
}
#endif

int run(const std::vector<std::string>& args) {
  if (args.size() > 1) {
#ifdef _WIN32
    if ((args[1] == "close-console" || args[1] == "interrupt-console") && args.size() == 3) {
      const auto pid = static_cast<DWORD>(std::stoul(args[2]));
      FreeConsole();
      require(AttachConsole(pid) != FALSE, "attach only the fixture runner console");
      DWORD clients[16]{};
      const auto count = GetConsoleProcessList(clients, 16);
      std::map<DWORD, DWORD> parents;
      if (args[1] == "interrupt-console") {
        const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        require(snapshot != INVALID_HANDLE_VALUE, "snapshot fixture process ancestry");
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (Process32FirstW(snapshot, &entry)) {
          do { parents.emplace(entry.th32ProcessID, entry.th32ParentProcessID); }
          while (Process32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
      }
      const auto owned = [&](DWORD client) {
        if (client == GetCurrentProcessId() || client == pid) return true;
        // Ctrl+C also reaches SSH descendants sharing this private console.
        // Never signal a console containing an unrelated process or ancestor.
        for (unsigned depth = 0; depth < 32 && parents.contains(client); ++depth) {
          client = parents.at(client);
          if (client == pid) return true;
        }
        return false;
      };
      bool private_console = count > 0 && count <= 16;
      for (DWORD i = 0; i < std::min<DWORD>(count, 16); ++i)
        private_console = private_console && owned(clients[i]);
      if (!private_console) { FreeConsole(); throw std::runtime_error("refusing to close a shared console"); }
      if (args[1] == "interrupt-console") {
        require(SetConsoleCtrlHandler(nullptr, TRUE) != FALSE, "ignore Ctrl+C in sender");
        require(GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0) != FALSE, "interrupt fixture console");
      } else {
        const auto window = GetConsoleWindow();
        require(window != nullptr, "fixture runner must have its own console window");
        require(PostMessageW(window, WM_CLOSE, 0, 0) != FALSE, "close fixture console");
      }
      FreeConsole();
      return 0;
    }
#endif
    if (args[1] == "bridge") {
      std::vector<std::string> command{args[0]};
      command.insert(command.end(), args.begin() + 2, args.end());
      return ckgit::execProcess(command);
    }
    if (args[1] == "environment") {
      const auto value = std::getenv("CKGIT_PROCESS_TEST_ENV");
      if (value) std::cout << value;
      return value ? 0 : 3;
    }
    if (args[1] == "-o") {
      if (args.back().find("git-upload-pack") != std::string::npos) {
        std::cerr << "selected SSH transport reached\n";
        for (const auto& argument : args)
          if (argument == "OwnOption=yes") std::cerr << "with the option of its caller\n";
        return 1;
      }
#ifdef _WIN32
      _setmode(_fileno(stdin), _O_BINARY);
      _setmode(_fileno(stdout), _O_BINARY);
#endif
      const auto command = ckgit::parseCiRunnerCommand(args.back());
      if (!command) return 2;
      if (command->job_id == "waiting-finish" || command->job_id == "waiting-drain" ||
          command->job_id == "waiting-abandon") {
        if (command->op == ckgit::CiRunnerOp::kAbandon && command->job_id != "waiting-abandon") {
          std::cout << "ok\n";
          return 0;
        }
        if (command->op == ckgit::CiRunnerOp::kStream) std::cout << "ready\n" << std::flush;
        std::this_thread::sleep_for(std::chrono::seconds(30));
        return 0;
      }
      if (command->job_id == "waiting-transport") {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        return 0;
      }
      if (const auto waiting = std::getenv("CKGIT_TEST_RUNNER_WAIT")) {
        const bool matched = (std::string_view(waiting) == "hello" && command->op == ckgit::CiRunnerOp::kHello) ||
                             (std::string_view(waiting) == "claim" && command->op == ckgit::CiRunnerOp::kClaim);
        if (matched) {
          if (const auto marker = std::getenv("CKGIT_TEST_RUNNER_READY")) {
            std::ofstream ready(ckgit::pathFromUtf8(marker));
#ifdef _WIN32
            ready << GetCurrentProcessId();
#else
            ready << "ready";
#endif
          }
          std::this_thread::sleep_for(std::chrono::seconds(30));
          return 1;
        }
      }
      if (command->job_id == "sink-job" || command->job_id == "sink-job-delay") {
        if (command->protocol_version != 2 || command->token != std::string(32, 'b')) return 2;
        if (command->op == ckgit::CiRunnerOp::kStream) {
          if (command->job_id == "sink-job-delay") std::this_thread::sleep_for(std::chrono::milliseconds(700));
          std::cout << "ready\n" << std::flush;
          std::uint64_t held = 0;
          bool execution_seen = false;
          for (std::string line; std::getline(std::cin, line);) {
            std::istringstream fields(line);
            std::string operation;
            fields >> operation;
            if (operation == "execution") {
              std::string encoded; fields >> encoded;
              execution_seen = ckgit::parseCiExecutionReport(encoded).isolation == "lpac";
            } else if (operation == "log") {
              std::size_t index = 0, length = 0;
              std::uint64_t offset = 0;
              fields >> index >> offset >> length;
              if (!fields || index != 0 || offset != held || length > ckgit::kMaximumCiLogFrameBytes) return 2;
              std::string bytes(length, '\0');
              std::cin.read(bytes.data(), static_cast<std::streamsize>(length));
              if (!std::cin || bytes != std::string(length, 'x')) return 2;
              held += length;
              std::cout << "ack 0 " << held << '\n' << std::flush;
            }
          }
          return held == 200000 && execution_seen ? 0 : 2;
        }
        const std::string body(std::istreambuf_iterator<char>(std::cin), {});
        if (command->op == ckgit::CiRunnerOp::kPut) {
          if (command->offset != 0 || command->total != body.size() || command->sha256 != ckgit::sha256Hex(body)) return 2;
          std::cout << "ok " << body.size() << '\n';
          return 0;
        }
        if (command->op == ckgit::CiRunnerOp::kFinish) {
          const auto report = ckgit::parseCiFinishReport(body);
          if (report.status != ckgit::CiRunStatus::Success || report.steps.size() != 1 ||
              report.steps[0].name != "compile" || report.outputs.size() != 1 || report.outputs[0].name != "build" ||
              !report.outputs[0].note.empty() || !report.execution || report.execution->memory_bytes != 4294967296ULL) return 2;
          std::cout << "ok success\n";
          return 0;
        }
        return 2;
      }
      if (command->op == ckgit::CiRunnerOp::kHello) {
        if (std::getenv("CKGIT_TEST_LEGACY_RUNNER_SERVER") && command->protocol_version > 1) return 1;
        std::cout << "ok\nprotocol=" << command->protocol_version << "\n";
        if (!std::getenv("CKGIT_TEST_LEGACY_RUNNER_SERVER")) {
          std::cout << "execution_report=1\n";
          if (!std::getenv("CKGIT_TEST_UNCHECKED_RUNNER_SERVER")) std::cout << "isolation_claim=1\n";
        }
      } else if (command->op == ckgit::CiRunnerOp::kClaim) {
        if (std::getenv("CKGIT_TEST_REQUIRE_LPAC_CLAIM") && command->isolation != "lpac") {
          std::cerr << "runner did not declare LPAC in its claim\n";
          return 1;
        }
        if (std::getenv("CKGIT_TEST_ISOLATION_MISMATCH")) {
          std::cout << "error runner isolation does not match its registered labels\n";
          return 1;
        }
        std::cout << "none\n";
      } else if (command->op == ckgit::CiRunnerOp::kStream || command->op == ckgit::CiRunnerOp::kPut) {
        if (command->op == ckgit::CiRunnerOp::kStream) std::cout << "ready\n" << std::flush;
        std::cout << std::cin.rdbuf();
      } else return 2;
      return 0;
    }
    if (args[1] == "input") {
#ifdef _WIN32
      _setmode(_fileno(stdin), _O_BINARY);
      _setmode(_fileno(stdout), _O_BINARY);
#endif
      // Fill stdout before reading stdin: a pipe writer must not deadlock
      // the parent while the child waits for its output to be drained.
      std::cout << std::string(1024 * 1024, 'o');
      std::cout << std::cin.rdbuf();
      return 0;
    }
    if (args[1] == "echo") {
      for (std::size_t i = 2; i < args.size(); ++i) std::cout << args[i].size() << ':' << args[i] << '\n';
      return 0;
    }
    if (args[1] == "large") { std::cout << std::string(1024 * 1024, 'x'); return 0; }
    if (args[1] == "sleep") { std::this_thread::sleep_for(std::chrono::seconds(10)); return 0; }
    if (args[1] == "exit") return 37;
#ifndef _WIN32
    if (args[1] == "descriptors") {
      std::string more;
      for (int fd = 3; fd < 1024; ++fd) if (::fcntl(fd, F_GETFD) >= 0) more += " " + std::to_string(fd);
      if (!more.empty()) std::cerr << "started with more than its standard descriptors:" << more << "\n";
      return more.empty() ? 0 : 1;
    }
#endif
#ifdef _WIN32
    if (args[1] == "tree") {
      const auto child = ckgit::spawnAttachedProcess({args[0], "sleep"});
      std::cout << child << std::endl;
      std::this_thread::sleep_for(std::chrono::seconds(10));
      return 0;
    }
    if (args[1] == "handle") {
      const auto handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::stoull(args.at(2))));
      return !SetEvent(handle) && GetLastError() == ERROR_INVALID_HANDLE ? 0 : 1;
    }
#endif
    return 99;
  }
  require(ckgit::windowsCommandLine({L"tool", L"", L"a\\\"b", L"a b\\"}) ==
          L"\"tool\" \"\" \"a\\\\\\\"b\" \"a b\\\\\"", "Windows argument encoding");
  require(ckgit::sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "hash");
  const std::string path = "V:\\project with spaces\\Gr\xc3\xbc\xc3\x9f";
  require(ckgit::decodeCheckoutPathToken(ckgit::encodeCheckoutPath(path)) == path, "opaque checkout path");
  require(ckgit::sameReportedCheckout("V:\\project\\repo\\", "repo"), "Windows full path and private basename");
  require(ckgit::sameReportedCheckout("V:\\project\\repo", "V:/project/repo"), "Windows separators in reported paths");
  require(!ckgit::sameReportedCheckout("/project/name\\repo", "repo"), "POSIX backslash remains literal");
  require(ckgit::parseReleasesControlResponse("ok 0\n").empty(), "portable release reply parser");
  require(ckgit::formatUtcTimestamp(0) == "1970-01-01 00:00 UTC", "portable UTC formatting");
  require(ckgit::formatBytes(1024) == "1.0 KiB", "portable size formatting");
  require(ckgit::parseControlRequest("CKGIT-CONTROL/1 test ping\n").has_value(), "portable control grammar");
  require(!ckgit::parseControlRequest("CKGIT-CONTROL/1 test ping\r\n"), "wire CRLF remains invalid");
  require(ckgit::parseCiWorkflow("version: 1\njobs:\n  - name: test\n    steps:\n      - run: [echo, hello]\n").jobs.size() == 1, "workflow parser");
  {
    ckgit::CiPreparedJob prepared;
    prepared.job.job_id = "child-windows";
    prepared.job.parent_run_id = "parent-workflow";
    prepared.job.workflow_job = "windows";
    prepared.job.project_name = "demo";
    prepared.job.ref = "refs/heads/main";
    prepared.job.commit_id = std::string(40, 'a');
    prepared.workflow_text = "version: 2\njobs:\n"
        "  - name: linux\n    runs_on: [linux]\n    steps:\n      - run: [echo, linux]\n"
        "  - name: windows\n    runs_on: [windows]\n    steps:\n      - run: [cl.exe, /help]\n";
    ckgit::CiLease lease;
    lease.token = std::string(32, 'b');
    const auto wire = ckgit::formatCiClaimResponse(prepared, lease, {}, 2);
    const auto remote = ckgit::parseCiClaimResponse(wire);
    require(remote && remote->prepared.workflow.jobs.size() == 1 &&
        remote->prepared.workflow.jobs.front().name == "windows" &&
        remote->prepared.job.parent_run_id == "parent-workflow", "native distributed claim selects only assigned job");
    ckgit::CiRunnerCommand upload;
    upload.protocol_version = 2;
    upload.op = ckgit::CiRunnerOp::kPut;
    upload.job_id = prepared.job.job_id;
    upload.token = lease.token;
    upload.kind = "asset";
    upload.name = "windows-x64";
    upload.total = 3;
    upload.sha256 = ckgit::sha256Hex("abc");
    const auto parsed_upload = ckgit::parseCiRunnerCommand(ckgit::formatCiRunnerCommand(upload));
    require(parsed_upload && parsed_upload->protocol_version == 2 && parsed_upload->total == 3,
        "native runner artifact upload grammar");
    ckgit::CiFinishReport report;
    report.status = ckgit::CiRunStatus::Success;
    report.detail = "Windows build \xc3\xbc";
    const auto finished = ckgit::parseCiFinishReport(ckgit::formatCiFinishReport(report));
    require(finished.status == report.status && finished.detail == report.detail, "native runner finish report");
    bool refused = false;
    try { ckgit::formatCiClaimResponse(prepared, lease, {}, 1); }
    catch (const std::invalid_argument&) { refused = true; }
    require(refused, "distributed claim cannot be downgraded to protocol 1");
  }
  std::vector<std::string> command{args[0], "echo", "", "space value", "quote\"value", "trailing\\", "\xc3\xbc\xf0\x9f\x98\x80", "&|<>%^$()"};
  std::string expected;
  for (std::size_t i = 2; i < command.size(); ++i) expected += std::to_string(command[i].size()) + ':' + command[i] + '\n';
  auto result = ckgit::runProcess(command);
#ifdef _WIN32
  // The helper's CRT stdout translates LF; process capture preserves bytes.
  std::string windows_expected;
  for (const auto c : expected) { if (c == '\n') windows_expected += '\r'; windows_expected += c; }
  expected = windows_expected;
#endif
  require(result.exit_code == 0 && result.output == expected, "literal UTF-8 argument roundtrip");
  auto bridged_command = command;
  bridged_command.insert(bridged_command.begin() + 1, "bridge");
  result = ckgit::runProcess(bridged_command);
  require(result.exit_code == 0 && result.output == expected, "inherited-I/O shim preserves literal arguments");
  require(ckgit::runProcess({args[0], "bridge", "exit"}).exit_code == 37, "inherited-I/O shim preserves exit code");
  require(ckgit::runProcess({args[0], "bridge", "sleep"}, std::chrono::milliseconds(100)).timed_out,
      "timeout terminates shim and child together");
  {
    ckgit::ProcessOptions options;
    options.environment["CKGIT_PROCESS_TEST_ENV"] = "literal spaces & $ characters";
    const auto child = ckgit::runProcess({args[0], "environment"}, options);
    require(child.exit_code == 0 && child.output == *options.environment["CKGIT_PROCESS_TEST_ENV"],
        "per-child environment is literal");
    options.environment["CKGIT_PROCESS_TEST_ENV"] = std::nullopt;
    require(ckgit::runProcess({args[0], "environment"}, options).exit_code == 3,
        "per-child environment can remove a variable");
  }
  {
    const char* temporary = std::getenv("TMPDIR");
    require(temporary && *temporary, "explicit TMPDIR required for process input tests");
    const auto root = ckgit::createTempDirectory(ckgit::pathFromUtf8(temporary), "process-input-");
    struct Cleanup {
      std::filesystem::path path;
      ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); }
    } cleanup{root};
    const auto copied_program = root / ckgit::pathFromUtf8("program's space \xc3\xbc.exe");
    std::filesystem::copy_file(ckgit::pathFromUtf8(args[0]), copied_program);
    const auto resolved = ckgit::resolveProcessExecutable(ckgit::pathToUtf8(copied_program));
    require(ckgit::pathFromUtf8(resolved).is_absolute() &&
        std::filesystem::equivalent(ckgit::pathFromUtf8(resolved), copied_program),
        "resolve executable preserves spaces and Unicode");
    require(ckgit::runProcess({resolved, "exit"}).exit_code == 37,
        "reported executable is runnable");
    {
      ckgit::ProcessToolScope selected(resolved, resolved);
      require(ckgit::resolveProcessExecutable("git") == resolved &&
          ckgit::runProcess({"git", "exit"}).exit_code == 37 &&
          ckgit::runProcess({"ssh", "exit"}).exit_code == 37,
          "selected Git and SSH are used for direct process calls");
      bool other_thread_default = false;
      std::thread worker([&] { other_thread_default = ckgit::resolveProcessExecutable("git") != resolved; });
      worker.join();
      require(other_thread_default, "tool selection is confined to the caller thread");
      { ckgit::ProcessToolScope defaults({}, {});
        require(ckgit::resolveProcessExecutable("git") != resolved, "nested scope can restore PATH lookup"); }
      require(ckgit::resolveProcessExecutable("git") == resolved, "nested scope restores outer selection");
      ckgit::ManagedProcess ssh({"ssh", "exit"});
      std::optional<int> exit;
      for (int attempt = 0; attempt < 100 && !(exit = ssh.poll()); ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      require(exit && *exit == 37, "managed SSH uses selected executable");
    }
    require(ckgit::resolveProcessExecutable("git") != resolved, "tool scope does not leak after destruction");
    {
      ckgit::ProcessToolScope transport({}, resolved);
      ckgit::ProcessOptions options;
      options.environment["GIT_SSH_COMMAND"] = "deliberately-unavailable-ssh";
      const auto fetched = ckgit::runProcess({"git", "-c", "core.sshCommand=deliberately-unavailable-ssh",
          "ls-remote", "ssh://fixture.invalid/repository.git"}, options);
      require(fetched.exit_code != 0 && fetched.output.find("selected SSH transport reached") != std::string::npos,
          "real Git invokes selected SSH with literal Unicode, spaces and apostrophe, overriding other selections");
      std::string quoted;
      for (const char character : resolved) {
        if (character == '\'') quoted += "'\\''";
#ifdef _WIN32
        else if (character == '\\') quoted += '/';
#endif
        else quoted += character;
      }
      options.environment["GIT_SSH_COMMAND"] = "'" + quoted + "' -o OwnOption=yes";
      const auto composed = ckgit::runProcess({"git", "ls-remote", "ssh://fixture.invalid/repository.git"}, options);
      require(composed.output.find("with the option of its caller") != std::string::npos,
          "a command that already runs the selected SSH keeps its options");
    }
    for (const auto& invalid : {std::string{}, std::string("bad\0name", 8),
                               ckgit::pathToUtf8(root / "missing.exe")}) {
      bool rejected = false;
      try { (void)ckgit::resolveProcessExecutable(invalid); }
      catch (const std::exception&) { rejected = true; }
      require(rejected, "invalid or missing executable is rejected");
    }
    const auto file = root / ckgit::pathFromUtf8("payload \xc3\xbc.bin");
    std::string payload(1024 * 1024, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i % 256);
    { std::ofstream stream(file, std::ios::binary); stream.write(payload.data(), payload.size()); }
    {
      unsigned checks = 0;
      bool interrupted = false;
      try { (void)ckgit::sha256HexOfFile(file, [&] { return ++checks < 4; }); }
      catch (const std::runtime_error& error) { interrupted = std::string_view(error.what()) == "checksum interrupted"; }
      require(interrupted && checks == 4, "file hashing stops between chunks");
      checks = 0;
      require(ckgit::sha256HexOfFile(file, [&] { ++checks; return true; }) == ckgit::sha256Hex(payload) && checks > 4,
          "continued file hashing preserves the complete digest");
      bool propagated = false;
      try { (void)ckgit::sha256HexOfFile(file, [&]() -> bool {
        if (++checks > 20) throw std::runtime_error("callback failure");
        return true;
      }); }
      catch (const std::runtime_error& error) { propagated = std::string_view(error.what()) == "callback failure"; }
      require(propagated, "hash callback errors propagate");
      // Windows refuses this rename if an interrupted hash leaked its handle.
      const auto renamed = root / "renamed-payload";
      std::filesystem::rename(file, renamed);
      std::filesystem::rename(renamed, file);
    }
    {
      ckgit::RunnerConfig config;
      config.server = "runner@example.test";
      config.name = "native-test";
      config.build_root = root;
      config.ssh_program = ckgit::pathFromUtf8(args[0]);
      config.known_hosts = root / ckgit::pathFromUtf8("known hosts \xc3\xbc");
      ckgit::CiRemoteTransport transport(config, root / "runner's config.ini");
      require(transport.negotiate("31") && transport.protocolVersion() == 2 && transport.supportsExecutionReport(), "native SSH transport negotiates v2 and execution reports");
      const auto shim = transport.gitSshCommand("job-test", std::string(32, 'a'));
      require(shim.find("runner'\\''s config.ini") != std::string::npos, "Git shim quotes paths for the Git shell");
      ckgit::CiRunnerCommand request;
      request.op = ckgit::CiRunnerOp::kClaim;
      const auto claimed = transport.run(request, {}, kHangGuard);
      require(claimed.exit_code == 0 && claimed.output == "none\n", "native SSH transport receives claim response");
      request.op = ckgit::CiRunnerOp::kPut;
      request.job_id = "job-test";
      request.token = std::string(32, 'a');
      request.kind = "artifact";
      request.name = "binary";
      const std::string input("abc\0def", 7);
      request.total = input.size();
      request.sha256 = ckgit::sha256Hex(input);
      const auto uploaded = transport.run(request, input, kHangGuard);
      require(uploaded.exit_code == 0 && uploaded.output == input, "native SSH transport preserves binary payload");
      auto waiting = request;
      waiting.job_id = "waiting-transport";
      const auto wait_started = std::chrono::steady_clock::now();
      const auto stopped = transport.run(waiting, input, std::chrono::seconds(30), [&] {
        return std::chrono::steady_clock::now() - wait_started < std::chrono::milliseconds(200);
      });
      require(stopped.cancelled && !stopped.timed_out && stopped.exit_code != 0 &&
                  std::chrono::steady_clock::now() - wait_started < std::chrono::seconds(5),
              "remote transport must interrupt a silent request and stop its process tree");
      require(!transport.negotiate("31", [] { return false; }), "cancelled negotiation cannot continue through protocol fallback");
      require(transport.negotiate("31"), "transport can negotiate again after cancellation");
      request.op = ckgit::CiRunnerOp::kStream;
      auto session = transport.open(request);
      require(session->write("heartbeat\n") == 10, "native SSH transport accepts stream frames");
      std::string output;
      const auto deadline = std::chrono::steady_clock::now() + kHangGuard;
      while (std::chrono::steady_clock::now() < deadline) {
        session->closeInput();
        char buffer[128];
        const auto count = session->read(buffer, sizeof(buffer));
        if (count < 0) break;
        if (count > 0) output.append(buffer, static_cast<std::size_t>(count));
        else std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      require(output == "ready\nheartbeat\n", "native SSH transport carries bidirectional stream frames");
      ckgit::CiRemoteTransport::close(session);
      require(!session, "native SSH transport closes session ownership");
      for (const auto* mode : {"sink-job", "sink-job-delay"}) {
        ckgit::CiRemoteJob job;
        job.prepared.job.job_id = mode;
        job.token = std::string(32, 'b');
        ckgit::RemoteCiSink sink(transport, job, root / "relay", nullptr);
        ckgit::CiRunRecord record;
        record.started_epoch_seconds = 1;
        record.status = ckgit::CiRunStatus::Running;
        sink.runStarted(record);
        sink.stepStarted(record, 0);
        sink.appendLog(0, std::string(200000, 'x'));
        ckgit::CiStepResult step;
        step.name = "compile";
        step.exit_code = 0;
        record.execution = ckgit::CiExecutionReport{"windows", "x64", "lpac", "denied", 4294967296ULL, 64, 60};
        record.steps.push_back(step);
        sink.stepFinished(record, 0);
        ckgit::CiArtifact artifact;
        artifact.name = "build";
        const auto uploaded_artifact = sink.putArtifact(artifact, file, {}, false);
        require(uploaded_artifact.bytes == payload.size() && uploaded_artifact.note.empty(),
            "native result sink uploads verified artifact bytes");
        const auto site = root / ckgit::pathFromUtf8("Pages \xc3\xbc");
        std::filesystem::create_directory(site);
        std::ofstream(site / "index.html", std::ios::binary) << "native Pages fixture";
        sink.putPagesSite(site);
        record.status = ckgit::CiRunStatus::Success;
        require(sink.finish(record).status == ckgit::CiRunStatus::Success, "native sink commits logs and declared outputs");
      }
      require(!std::filesystem::exists(root / "relay"), "native sink removes its relay staging directory");
      std::filesystem::create_directory(root / "relay");
      {
        ckgit::CiRemoteJob job;
        job.prepared.job.job_id = "preexisting-relay";
        ckgit::RemoteCiSink sink(transport, job, root / "relay", nullptr);
      }
      require(std::filesystem::is_empty(root / "relay"), "native sink preserves a preexisting relay directory");
      // What a stop must not wait for are timeouts of 30 seconds and more. The
      // bound is well below them and well above what a loaded machine adds.
      constexpr auto kPrompt = std::chrono::seconds(15);
      for (const auto* mode : {"waiting-finish", "waiting-drain", "waiting-abandon"}) {
        ckgit::CiRemoteJob job;
        job.prepared.job.job_id = mode;
        job.token = std::string(32, 'b');
        auto stop_at = std::chrono::steady_clock::time_point::max();
        ckgit::RemoteCiSink sink(transport, job, root / "relay", [&] {
          return std::chrono::steady_clock::now() >= stop_at;
        });
        ckgit::CiRunRecord record;
        record.started_epoch_seconds = 1;
        record.status = ckgit::CiRunStatus::Success;
        if (std::string_view(mode) == "waiting-drain") {
          sink.runStarted(record);
          sink.stepStarted(record, 0);
          sink.appendLog(0, "log awaiting acknowledgement");
        }
        const auto began = std::chrono::steady_clock::now();
        stop_at = began + std::chrono::milliseconds(200);
        const auto finished = sink.finish(record);
        const bool acknowledged = std::string_view(mode) != "waiting-abandon";
        require(sink.abandoned() == acknowledged &&
                    finished.status == (acknowledged ? ckgit::CiRunStatus::Pending : ckgit::CiRunStatus::Error),
            "shutdown only reports hand-back when host acknowledged it");
        require(std::chrono::steady_clock::now() - began < kPrompt,
            "shutdown bounds log drain, silent finish and hand-back requests");
      }
      {
        ckgit::CiRemoteJob job;
        job.prepared.job.job_id = "waiting-transport";
        job.token = std::string(32, 'b');
        ckgit::RemoteCiSink sink(transport, job, root / "relay", nullptr);
        ckgit::CiRunRecord record;
        record.started_epoch_seconds = 1;
        const auto began = std::chrono::steady_clock::now();
        sink.runStarted(record);
        for (unsigned n = 0; n != 20; ++n) {
          sink.tick();
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(std::chrono::steady_clock::now() - began < kPrompt,
            "a silent stream greeting must not block guest acknowledgement polling");
      }
      for (const bool greeting : {true, false}) {
        ckgit::CiRemoteJob job;
        job.prepared.job.job_id = "waiting-transport";
        job.token = std::string(32, 'b');
        const auto began = std::chrono::steady_clock::now();
        ckgit::RemoteCiSink sink(transport, job, root / "relay", [&] {
          return std::chrono::steady_clock::now() - began >= std::chrono::milliseconds(200);
        });
        if (greeting) {
          ckgit::CiRunRecord record;
          record.started_epoch_seconds = 1;
          sink.runStarted(record);
        } else {
          ckgit::CiArtifact artifact;
          artifact.name = "build";
          const auto interrupted = sink.putArtifact(artifact, file, {}, false);
          require(interrupted.bytes == 0 && interrupted.note == "runner upload interrupted",
              "stopped upload is not reported as a successful artifact");
        }
        require(std::chrono::steady_clock::now() - began < kPrompt,
            "shutdown interrupts silent stream greeting and artifact upload promptly");
      }
    }
    ckgit::ProcessOptions options;
    options.input_file = file;
    options.output_limit = 3 * 1024 * 1024;
    result = ckgit::runProcess({args[0], "input"}, options);
    require(result.exit_code == 0 && result.output == std::string(1024 * 1024, 'o') + payload,
        "binary stdin and output larger than pipe buffers survive without deadlock");
    options.output_limit = 127;
    result = ckgit::runProcess({args[0], "input"}, options);
    require(result.exit_code == 0 && result.output.size() == 127 && result.output_truncated,
        "file input preserves bounded output draining");
    options.timeout = std::chrono::milliseconds(100);
    result = ckgit::runProcess({args[0], "sleep"}, options);
    require(result.timed_out, "file input preserves process timeout");
    for (const auto& invalid : {std::filesystem::path("relative"), root}) {
      options.input_file = invalid;
      bool refused = false;
      try { ckgit::runProcess({args[0], "input"}, options); }
      catch (const std::exception&) { refused = true; }
      require(refused, "non-regular or relative process input refused");
    }
    {
      ckgit::ProcessOptions discarding;
      discarding.timeout = kHangGuard;
      discarding.discard_output = true;
      auto discarded = ckgit::runProcess({args[0], "large"}, discarding);
      require(discarded.exit_code == 0 && discarded.output.empty() && !discarded.output_truncated, "discarded output goes nowhere");
      require(ckgit::runProcess({args[0], "exit"}, discarding).exit_code == 37, "the exit status counts without any output");
      discarding.timeout = std::chrono::milliseconds(200);
      discarded = ckgit::runProcess({args[0], "sleep"}, discarding);
      require(discarded.timed_out && !discarded.cancelled, "the time limit holds without any output");
    }
    {
      ckgit::ProcessStream stream({args[0], "input"});
      std::size_t sent = 0;
      std::string received;
      bool closed = false;
      const auto deadline = std::chrono::steady_clock::now() + kHangGuard;
      while (std::chrono::steady_clock::now() < deadline) {
        if (sent < payload.size()) {
          const auto count = stream.write(std::string_view(payload).substr(sent));
          require(count >= 0, "stream stays open while transmitting binary input");
          sent += static_cast<std::size_t>(count);
        } else stream.closeInput();
        char buffer[16384];
        const auto count = stream.read(buffer, sizeof(buffer));
        if (count > 0) received.append(buffer, static_cast<std::size_t>(count));
        if (count < 0) closed = true;
        if (closed && stream.poll()) break;
        if (!count) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      require(closed && stream.poll() == 0 && sent == payload.size(), "stream completes bidirectional transfer");
      require(received == std::string(1024 * 1024, 'o') + payload, "stream preserves binary data under backpressure");
    }
    {
      ckgit::ProcessStream stream({args[0], "sleep"});
      std::size_t accepted = 0;
      bool blocked = false;
      while (accepted < 4 * 1024 * 1024) {
        const auto count = stream.write(payload);
        require(count >= 0, "live sleeper stream accepts input");
        if (!count) { blocked = true; break; }
        accepted += static_cast<std::size_t>(count);
      }
      require(blocked, "stream input is bounded when child does not read");
      const auto before = std::chrono::steady_clock::now();
      stream.stop();
      require(std::chrono::steady_clock::now() - before < std::chrono::seconds(3), "pending stream write cancels promptly");
      require(stream.poll().has_value() && stream.poll() != 0, "stopped stream has terminal status");
      require(stream.write("late") < 0, "closed stream refuses more input");
    }
  }
  result = ckgit::runProcess({args[0], "large"}, kHangGuard, 127);
  require(result.exit_code == 0 && result.output.size() == 127 && result.output_truncated, "bounded pipe drain");
  result = ckgit::runProcess({args[0], "sleep"}, std::chrono::milliseconds(100));
  require(result.timed_out && result.exit_code != 0, "timeout");
  require(ckgit::runProcess({args[0], "exit"}).exit_code == 37, "exit status");
  {
    ckgit::ProcessOptions options;
    options.output_limit = 7;
    std::string streamed;
    options.on_output = [&](std::string_view bytes) { streamed.append(bytes); };
    result = ckgit::runProcess(command, options);
    require(result.exit_code == 0 && result.output_truncated && streamed == expected,
        "live output is complete beyond capture limit");
    options.on_output = {};
    const auto start = std::chrono::steady_clock::now();
    options.should_continue = [&] { return std::chrono::steady_clock::now() - start < std::chrono::milliseconds(150); };
    result = ckgit::runProcess({args[0], "sleep"}, options);
    require(result.cancelled && !result.timed_out && result.exit_code != 0,
        "silent child can be cancelled independently of timeout");
    require(std::chrono::steady_clock::now() - start < std::chrono::seconds(3), "cancellation is prompt");
    options.should_continue = []() -> bool { throw std::runtime_error("callback failure"); };
    bool propagated = false;
    try { ckgit::runProcess({args[0], "sleep"}, options); }
    catch (const std::runtime_error& error) { propagated = std::string(error.what()) == "callback failure"; }
    require(propagated, "callback exceptions propagate after child cleanup");
  }

  {
    ckgit::ManagedProcess child({args[0], "exit"});
    const auto deadline = std::chrono::steady_clock::now() + kHangGuard;
    while (!child.poll() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    require(child.poll() == 37, "managed exit status");
    child.stop();
    require(child.poll() == 37, "managed repeated polling preserves exit status");
  }
  {
    ckgit::ManagedProcess child({args[0], "sleep"});
    require(!child.poll(), "managed child starts live");
    child.stop();
    require(child.poll().has_value() && child.poll() != 0, "managed child stop is observed");
  }
#ifdef _WIN32
  result = ckgit::runProcess({args[0], "tree"}, std::chrono::milliseconds(500));
  require(result.timed_out && !result.output.empty(), "descendant test started");
  const auto child_id = static_cast<DWORD>(std::stoul(result.output));
  const auto descendant = OpenProcess(SYNCHRONIZE, FALSE, child_id);
  if (descendant) {
    const auto waited = WaitForSingleObject(descendant, 2000);
    CloseHandle(descendant);
    require(waited == WAIT_OBJECT_0, "timeout terminates descendants");
  } else require(GetLastError() == ERROR_INVALID_PARAMETER, "descendant termination observable");
  for (bool throw_from_output : {false, true}) {
    ckgit::ProcessOptions options;
    std::string child_output;
    options.on_output = [&](std::string_view bytes) {
      child_output.append(bytes);
      if (throw_from_output) throw std::runtime_error("log sink failed");
    };
    options.should_continue = [&] { return child_output.empty(); };
    bool threw = false;
    try {
      const auto stopped = ckgit::runProcess({args[0], "tree"}, options);
      require(stopped.cancelled && !stopped.timed_out, "monitor cancels process tree");
    } catch (const std::runtime_error& error) {
      threw = std::string(error.what()) == "log sink failed";
      if (!threw) throw;
    }
    require(threw == throw_from_output && !child_output.empty(), "tree monitor observed descendant");
    const auto descendant_id = static_cast<DWORD>(std::stoul(child_output));
    const auto handle = OpenProcess(SYNCHRONIZE, FALSE, descendant_id);
    if (handle) {
      const auto stopped = WaitForSingleObject(handle, 2000);
      CloseHandle(handle);
      require(stopped == WAIT_OBJECT_0, "monitor failure or cancellation terminates descendants");
    } else require(GetLastError() == ERROR_INVALID_PARAMETER, "monitor descendant termination observable");
  }
  SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
  const auto event = CreateEventW(&security, TRUE, FALSE, nullptr);
  require(event != nullptr, "create inherited-handle fixture");
  result = ckgit::runProcess({args[0], "handle", std::to_string(reinterpret_cast<std::uintptr_t>(event))});
  {
    ckgit::ProcessStream stream({args[0], "handle", std::to_string(reinterpret_cast<std::uintptr_t>(event))});
    const auto deadline = std::chrono::steady_clock::now() + kHangGuard;
    while (!stream.poll() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    require(stream.poll() == 0, "stream does not inherit unlisted handles");
    require(stream.write("after-exit") < 0, "stream detects closed child input");
  }
  const auto event_status = WaitForSingleObject(event, 0);
  CloseHandle(event);
  require(result.exit_code == 0 && event_status == WAIT_TIMEOUT, "unlisted handle not inherited");
#endif
#ifndef _WIN32
  testDescriptors(args[0]);
#endif
  bool rejected = false;
  try { ckgit::runProcess({}); } catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "empty command");
  std::cout << "process and portable protocol tests passed\n";
  return 0;
}
}
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  try {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
#ifdef _WIN32
      args.push_back(ckgit::wideToUtf8(argv[i]));
#else
      args.emplace_back(argv[i]);
#endif
    }
    return run(args);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
