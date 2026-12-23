// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// The client's uploads and downloads on every platform it is built for. The
// shell tests under tests/integration use the real server, which needs POSIX.
// Here this program also plays the ssh that ckgit and Git start, and answers
// from bare repositories in a scratch folder.
#include "ckgit/path_utf8.hpp"
#include "ckgit/process.hpp"
#include "ckgit/temp_directory.hpp"
#include "ckgit/windows.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
using ckgit::pathFromUtf8;
using ckgit::pathToUtf8;

void require(bool value, const std::string& message) {
  if (!value) throw std::runtime_error(message);
}

std::string environment(const char* name) {
#ifdef _WIN32
  std::wstring value(32768, L'\0');
  value.resize(GetEnvironmentVariableW(ckgit::utf8ToWide(name).c_str(), value.data(), static_cast<DWORD>(value.size())));
  return ckgit::wideToUtf8(value);
#else
  const auto* value = std::getenv(name);
  return value == nullptr ? std::string{} : value;
#endif
}

void setEnvironment(const char* name, const std::string& value) {
#ifdef _WIN32
  require(_wputenv_s(ckgit::utf8ToWide(name).c_str(), ckgit::utf8ToWide(value).c_str()) == 0, "set environment");
#else
  require(setenv(name, value.c_str(), 1) == 0, "set environment");
#endif
}

std::string readFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), {});
}

void writeFile(const std::filesystem::path& path, const std::string& content) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output << content;
  output.close();
  require(static_cast<bool>(output), "write " + pathToUtf8(path));
}

std::string run(const std::vector<std::string>& command) {
  const auto result = ckgit::runProcess(command, std::chrono::seconds(120), 32 * 1024 * 1024);
  if (result.exit_code != 0 || result.timed_out) {
    throw std::runtime_error(command.front() + " " + (command.size() > 3 ? command[3] : "") + " failed: " + result.output);
  }
  return result.output;
}

std::string withoutCarriageReturns(std::string text) {
  text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
  return text;
}

// "refs/heads/main <id>" lines and their number.
std::pair<std::string, std::size_t> refLines(const std::filesystem::path& repository, std::vector<std::string> patterns) {
  std::vector<std::string> command{"git", "-C", pathToUtf8(repository), "for-each-ref", "--format=%(refname) %(objectname)"};
  command.insert(command.end(), patterns.begin(), patterns.end());
  const auto text = withoutCarriageReturns(run(command));
  return {text, static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'))};
}

// --- the other end of the connection ------------------------------------------

int answerRequest(const std::filesystem::path& root, const std::vector<std::string>& words) {
  const auto repositories = root / "repos";
  const auto state = root / ("state-" + environment("CKGIT_TEST_CLIENT"));
  std::filesystem::create_directories(state);
  const auto& operation = words.at(2);
  if (operation == "ping") {
    std::cout << "ok\n";
  } else if (operation == "create") {
    const auto path = repositories / (words.at(3) + ".git");
    if (std::filesystem::exists(path)) {
      std::cout << "error exists a project with this name already exists\n";
      return 1;
    }
    run({"git", "init", "--quiet", "--bare", "--initial-branch=" + words.at(4), pathToUtf8(path)});
    std::cout << "ok created\n";
  } else if (operation == "register" || operation == "replace-checkout" || operation == "report-checkout") {
    writeFile(state / words.at(3), words.at(4) + " 1 " + (operation == "report-checkout" ? words.at(5) : "-"));
    std::cout << "ok registered\n";
  } else if (operation == "checkouts") {
    std::string records;
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(state)) {
      const auto record = readFile(entry.path());
      records += pathToUtf8(entry.path().filename()) + " " + record.substr(0, record.find(' ')) + "\n";
      ++count;
    }
    std::cout << "ok " << count << "\n" << records;
  } else if (operation == "list-projects" || operation == "checkout-refs") {
    std::vector<std::string> names;
    const bool registered = operation == "checkout-refs";
    for (const auto& entry : std::filesystem::directory_iterator(registered ? state : repositories)) {
      names.push_back(pathToUtf8(registered ? entry.path().filename() : entry.path().stem()));
    }
    std::sort(names.begin(), names.end());
    std::cout << "ok " << (registered ? "1 0.0.1 " : "") << names.size() << "\n";
    for (const auto& name : names) {
      if (!registered) {
        std::cout << name << "\n";
        continue;
      }
      const auto [refs, count] = refLines(repositories / (name + ".git"), {"refs/heads/", "refs/tags/"});
      std::cout << "checkout " << name << " " << readFile(state / name) << " " << count << "\n" << refs;
    }
  } else if (operation == "refs") {
    const auto [refs, count] = refLines(repositories / (words.at(3) + ".git"), {"refs/heads/", "refs/tags/"});
    std::cout << "ok " << count << "\n" << refs;
  } else {
    std::cerr << "denied: command is not an allowed ckgit-rpc operation\n";
    return 126;
  }
  return 0;
}

int playSsh(const std::vector<std::string>& arguments) {
  const auto root = pathFromUtf8(environment("CKGIT_TEST_ROOT"));
  std::string line;
  for (std::size_t index = 1; index < arguments.size(); ++index) line += arguments[index] + " ";
  std::ofstream(root / "calls", std::ios::app | std::ios::binary) << line << "\n";
  std::size_t index = 1;
  while (index < arguments.size() && arguments[index].rfind("-", 0) == 0) index += 2;
  require(index + 1 < arguments.size(), "the fake ssh needs a host and a command");
  std::istringstream command(arguments[index + 1]);
  std::vector<std::string> words;
  for (std::string word; command >> word;) words.push_back(word);
#ifdef _WIN32
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  if (words.at(0) == "ckgit-rpc") return answerRequest(root, words);
  require(words.at(0) == "git-upload-pack" || words.at(0) == "git-receive-pack", "an unexpected request: " + line);
  if (std::filesystem::exists(root / "stall")) {
#ifdef _WIN32
    const auto process = std::to_string(GetCurrentProcessId());
#else
    const auto process = std::to_string(getpid());
#endif
    writeFile(root / "stalled.new", process);
    std::filesystem::rename(root / "stalled.new", root / "stalled");
    std::this_thread::sleep_for(std::chrono::seconds(60));
    return 1;
  }
  const auto name = words.at(1).substr(1, words.at(1).size() - 2);
  return ckgit::execProcess({"git", words.at(0).substr(4), pathToUtf8(root / "repos" / name)});
}

// --- a console ----------------------------------------------------------------

#ifdef _WIN32
// Runs a program in a console of its own, as a person's terminal does: it is
// asked questions there, and Ctrl-C reaches it as it would from the keyboard.
class Console {
 public:
  explicit Console(const std::vector<std::string>& arguments) {
    // Looked up by name, because the SDK declares these only for newer targets.
    const auto kernel = GetModuleHandleW(L"kernel32.dll");
    const auto create = reinterpret_cast<HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD, void**)>(
        reinterpret_cast<void*>(GetProcAddress(kernel, "CreatePseudoConsole")));
    close_ = reinterpret_cast<void(WINAPI*)(void*)>(reinterpret_cast<void*>(GetProcAddress(kernel, "ClosePseudoConsole")));
    require(create != nullptr && close_ != nullptr, "this Windows has no pseudo console");
    HANDLE console_input = nullptr;
    HANDLE console_output = nullptr;
    require(CreatePipe(&console_input, &input_, nullptr, 0) && CreatePipe(&output_, &console_output, nullptr, 0),
            "create console pipes");
    const auto created = create(COORD{200, 60}, console_input, console_output, 0, &console_);
    CloseHandle(console_input);
    CloseHandle(console_output);
    require(SUCCEEDED(created), "create a pseudo console");
    reader_ = std::thread([this] {
      char buffer[4096];
      DWORD count = 0;
      while (ReadFile(output_, buffer, sizeof(buffer), &count, nullptr) && count != 0) {
        const std::lock_guard lock(mutex_);
        text_.append(buffer, count);
      }
    });
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    // Without this the program would inherit this test's redirected output.
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    constexpr DWORD_PTR kPseudoConsoleAttribute = 0x00020016;
    require(InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) &&
                UpdateProcThreadAttribute(startup.lpAttributeList, 0, kPseudoConsoleAttribute, console_, sizeof(console_),
                                          nullptr, nullptr),
            "attach a pseudo console");
    std::vector<std::wstring> wide;
    for (const auto& argument : arguments) wide.push_back(ckgit::utf8ToWide(argument));
    auto command = ckgit::windowsCommandLine(wide);
    // A parent that ignores Ctrl-C, such as a service, hands that down.
    SetConsoleCtrlHandler(nullptr, FALSE);
    const auto started = CreateProcessW(wide.front().c_str(), command.data(), nullptr, nullptr, FALSE,
                                        EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process_);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    require(started != 0, "start a program in the pseudo console");
  }
  ~Console() {
    if (process_.hProcess != nullptr) {
      if (WaitForSingleObject(process_.hProcess, 0) != WAIT_OBJECT_0) TerminateProcess(process_.hProcess, 1);
      CloseHandle(process_.hThread);
      CloseHandle(process_.hProcess);
    }
    if (console_ != nullptr) close_(console_);  // ends the output, and with it the reader
    if (reader_.joinable()) reader_.join();
    CloseHandle(input_);
    CloseHandle(output_);
  }
  Console(const Console&) = delete;
  Console& operator=(const Console&) = delete;

  std::string text() {
    const std::lock_guard lock(mutex_);
    return text_;
  }
  void type(const std::string& keys) {
    DWORD written = 0;
    require(WriteFile(input_, keys.data(), static_cast<DWORD>(keys.size()), &written, nullptr) != 0, "type into the console");
  }
  DWORD wait() {
    require(WaitForSingleObject(process_.hProcess, 60000) == WAIT_OBJECT_0, "the program in the console did not end: " + text());
    DWORD code = 0;
    require(GetExitCodeProcess(process_.hProcess, &code) != 0, "read the exit code");
    return code;
  }

 private:
  void(WINAPI* close_)(void*) = nullptr;
  void* console_ = nullptr;
  HANDLE input_ = nullptr;
  HANDLE output_ = nullptr;
  PROCESS_INFORMATION process_{};
  std::mutex mutex_;
  std::string text_;
  std::thread reader_;
};

void waitFor(const std::string& what, const std::function<bool()>& reached) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (!reached()) {
    require(std::chrono::steady_clock::now() < deadline, "waited in vain for " + what);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}
#endif

// --- the journeys ---------------------------------------------------------------

class Fixture {
 public:
  Fixture(const std::filesystem::path& scratch, std::string self, std::string ckgit)
      : root_(ckgit::createTempDirectory(scratch, "client-")), ckgit_(std::move(ckgit)) {
    std::filesystem::create_directory(root_ / "repos");
    // Git and ckgit recognize OpenSSH by its name.
    const auto ssh = root_ / (pathFromUtf8(self).extension() == ".exe" ? "ssh.exe" : "ssh");
    std::filesystem::copy_file(pathFromUtf8(self), ssh);
    // The rest of the user's and the system's Git settings stay in force, as
    // they do for a person: Git for Windows converts line endings, for example.
    writeFile(root_ / "gitconfig", "[user]\n\tname = Test\n\temail = test@example.invalid\n[init]\n\tdefaultBranch = main\n"
                                   "[commit]\n\tgpgSign = false\n[push]\n\tfollowTags = true\n");
    setEnvironment("GIT_CONFIG_GLOBAL", pathToUtf8(root_ / "gitconfig"));
    setEnvironment("CKGIT_TEST_ROOT", pathToUtf8(root_));
    for (const char* device : {"one", "two"}) {
      const auto directory = home(device);
      std::filesystem::create_directory(directory);
      writeFile(directory / "client.ini", "schema_version=1\nclient_id=" + std::string(device) + "\ndisplay_name=" + device +
                                              "\nserver=ckgit@fixture.invalid\nremote_name=ckgit\npublic_path_mode=full\n"
                                              "ssh_program=" + pathToUtf8(ssh) + "\n");
    }
  }
  ~Fixture() {
    std::error_code error;
    // Git marks its objects read-only, which Windows then refuses to delete.
    for (std::filesystem::recursive_directory_iterator entry(root_, error), end; !error && entry != end; entry.increment(error)) {
      std::error_code ignored;
      std::filesystem::permissions(entry->path(), std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ignored);
    }
    std::filesystem::remove_all(root_, error);
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  // A space and letters beyond ASCII, as in many Windows user names.
  std::filesystem::path home(const std::string& device) const { return root_ / pathFromUtf8("home \xc3\xbc " + device); }
  std::filesystem::path root() const { return root_; }
  std::filesystem::path hosted() const { return root_ / "repos" / "alpha.git"; }
  std::string config(const std::string& device) const { return pathToUtf8(home(device) / "client.ini"); }

  std::vector<std::string> command(const std::string& device, const std::vector<std::string>& arguments) const {
    setEnvironment("CKGIT_TEST_CLIENT", device);
    std::vector<std::string> result{ckgit_};
    result.insert(result.end(), arguments.begin(), arguments.end());
    result.insert(result.end(), {"--config", config(device)});
    return result;
  }
  std::string client(const std::string& device, const std::vector<std::string>& arguments, int expected = 0) const {
    const auto result = ckgit::runProcess(command(device, arguments), std::chrono::seconds(120), 8 * 1024 * 1024);
    if (result.exit_code != expected || result.timed_out) {
      throw std::runtime_error("ckgit " + arguments.front() + " ended with " + std::to_string(result.exit_code) +
                               " instead of " + std::to_string(expected) + ": " + result.output);
    }
    return result.output;
  }
  void commit(const std::filesystem::path& repository, const std::string& file, const std::string& content) const {
    writeFile(repository / file, content);
    run({"git", "-C", pathToUtf8(repository), "add", "--", file});
    run({"git", "-C", pathToUtf8(repository), "commit", "--quiet", "-m", "Change " + file});
  }
  // No list of refs, socket, or other working file outlives a command.
  void requireTidy(const std::string& device) const {
    for (const auto& entry : std::filesystem::directory_iterator(home(device))) {
      const auto name = pathToUtf8(entry.path().filename());
      require(name.rfind("transfer-refs", 0) != 0 && name.rfind(".ssh-", 0) != 0, "left behind beside the configuration: " + name);
    }
  }

 private:
  std::filesystem::path root_;
  std::string ckgit_;
};

void requireContains(const std::string& text, const std::string& wanted) {
  require(text.find(wanted) != std::string::npos, "expected '" + wanted + "' in: " + text);
}

void testPublish(const Fixture& fixture, const std::filesystem::path& first) {
  std::filesystem::create_directory(first);
  run({"git", "-C", pathToUtf8(first), "init", "--quiet"});
  fixture.commit(first, "file.txt", "one\ntwo\n");
  run({"git", "-C", pathToUtf8(first), "tag", "-a", "-m", "A release", "v1"});
#ifdef _WIN32
  for (const auto& [answer, published] : {std::pair{std::string("n\r"), false}, std::pair{std::string("y\r"), true}}) {
    Console console(fixture.command("one", {"publish", "--name", "alpha", "--no-tags", pathToUtf8(first)}));
    waitFor("the question of publish", [&] { return console.text().find("[y/N]") != std::string::npos; });
    require(!std::filesystem::exists(fixture.hosted()), "publish acted before it was answered");
    console.type(answer);
    const auto code = console.wait();
    require(code == 0, "publish in a console ended with " + std::to_string(code) + ": " + console.text());
    require(std::filesystem::exists(fixture.hosted()) == published, "publish did not follow the answer: " + console.text());
  }
#else
  requireContains(fixture.client("one", {"publish", "--name", "alpha", "--no-tags", pathToUtf8(first)}), "Run again with --yes");
  fixture.client("one", {"publish", "--yes", "--name", "alpha", "--no-tags", pathToUtf8(first)});
#endif
  require(refLines(fixture.hosted(), {"refs/heads/"}).second == 1, "the branch was not published");
  // push.followTags is set above and must not overrule what the user asked for.
  require(refLines(fixture.hosted(), {"refs/tags/"}).second == 0, "a tag was published in spite of --no-tags");
  requireContains(fixture.client("one", {"sync"}), "uploaded 1 tag (v1)");
  requireContains(fixture.client("one", {"status"}), "in sync");
}

// Windows allows 32767 characters in a command line. These names take more than
// twice that in either direction.
void testManyRefs(const Fixture& fixture, const std::filesystem::path& first, const std::filesystem::path& second) {
  constexpr std::size_t kBranches = 500;
  auto tip = run({"git", "-C", pathToUtf8(first), "rev-parse", "HEAD"});
  while (!tip.empty() && (tip.back() == '\n' || tip.back() == '\r')) tip.pop_back();
  std::string updates;
  for (std::size_t index = 0; index < kBranches; ++index) {
    updates += "create refs/heads/many/" + std::to_string(index) + "-" + std::string(50, 'x') + " " + tip + "\n";
  }
  // Characters that a configuration file gives a meaning to.
  updates += "create refs/heads/many/a#b;c'd=e " + tip + "\n";
#ifndef _WIN32
  updates += "create refs/heads/many/quoted\"name " + tip + "\n";  // no file name on Windows
#endif
  writeFile(fixture.root() / "updates", updates);
  ckgit::ProcessOptions options;
  options.timeout = std::chrono::seconds(120);
  options.input_file = fixture.root() / "updates";
  require(ckgit::runProcess({"git", "-C", pathToUtf8(first), "update-ref", "--stdin"}, options).exit_code == 0, "create many branches");
  const auto wanted = refLines(first, {"refs/heads/"});
  require(wanted.second > kBranches, "the fixture has too few branches");

  requireContains(fixture.client("one", {"sync", "--dry-run"}), "Git preflight: ref updates permitted");
  require(refLines(fixture.hosted(), {"refs/heads/many"}).second == 0, "a preview uploaded something");
  requireContains(fixture.client("one", {"sync"}), "more; use --verbose to show all");
  require(refLines(fixture.hosted(), {"refs/heads/"}) == wanted, "not every branch was uploaded");
  // The next command must not have to ask the server about any of them.
  require(refLines(first, {"refs/remotes/ckgit/"}).second == wanted.second, "the upload did not note what the server has");
  require(run({"git", "-C", pathToUtf8(first), "remote"}).rfind("ckgit", 0) == 0 &&
              readFile(first / ".git" / "config").find("ckgit-upload") == std::string::npos,
          "the upload changed the repository's configuration");
  fixture.requireTidy("one");

  // Far above the number of any process.
  writeFile(fixture.home("two") / "transfer-refs-2147483647", "left behind by an interrupted run\n");
  fixture.client("two", {"fetch", "--project", "alpha"});
  require(refLines(second, {"refs/remotes/ckgit/many"}).second == wanted.second - 1, "not every branch was downloaded");
  fixture.requireTidy("two");
}

void testUpdate(const Fixture& fixture, const std::filesystem::path& first, const std::filesystem::path& second) {
  fixture.commit(first, "file.txt", "one\ntwo\nthree\n");
  fixture.client("one", {"sync"});
  requireContains(fixture.client("two", {"update"}), "Updated main by fast-forward");
  requireContains(readFile(second / "file.txt"), "three");
  // Line ending conversion must not make a fresh update look like a change.
  requireContains(fixture.client("two", {"status"}), "in sync");

  // A file Git ignores is not a change, but it would be overwritten.
  writeFile(second / ".git" / "info" / "exclude", "notes.txt\n");
  writeFile(second / "notes.txt", "mine\n");
  fixture.commit(first, "notes.txt", "theirs\n");
  fixture.client("one", {"sync"});
  requireContains(fixture.client("two", {"update"}, 3), "notes.txt");
  require(readFile(second / "notes.txt") == "mine\n", "update overwrote an ignored file");
  std::filesystem::remove(second / "notes.txt");

  writeFile(second / "file.txt", "unfinished\n");
  requireContains(fixture.client("two", {"update"}, 3), "file.txt");
  require(readFile(second / "file.txt") == "unfinished\n", "update touched unfinished work");
  requireContains(fixture.client("two", {"status"}, 3), "1 changed");
  run({"git", "-C", pathToUtf8(second), "checkout", "--quiet", "--", "file.txt"});
  fixture.client("two", {"update"});
  requireContains(readFile(second / "notes.txt"), "theirs");
}

#ifdef _WIN32
void testInterruption(const Fixture& fixture, const std::filesystem::path& first) {
  fixture.commit(first, "file.txt", "interrupted\n");
  writeFile(fixture.root() / "stall", "");
  {
    Console console(fixture.command("one", {"sync"}));
    waitFor("the upload", [&] { return std::filesystem::exists(fixture.root() / "stalled"); });
    const auto ssh = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(std::stoul(readFile(fixture.root() / "stalled"))));
    require(ssh != nullptr, "observe the upload's ssh");
    console.type("\x03");
    require(console.wait() != 0, "an interrupted sync reported success: " + console.text());
    const auto ended = WaitForSingleObject(ssh, 10000);
    CloseHandle(ssh);
    require(ended == WAIT_OBJECT_0, "an interrupted sync left ssh running");
  }
  std::filesystem::remove(fixture.root() / "stall");
  requireContains(readFile(fixture.root() / "state-one" / "alpha"), ".l1.");
  requireContains(fixture.client("one", {"sync"}), "uploaded 1 branch (main)");
  requireContains(readFile(fixture.root() / "state-one" / "alpha"), ".l0.");
}

// OpenSSH for Windows cannot share a connection, and options that ask for it
// make some versions fail.
void testNoSharedConnection(const Fixture& fixture) {
  const auto calls = readFile(fixture.root() / "calls");
  requireContains(calls, "git-receive-pack");
  require(calls.find("ControlMaster") == std::string::npos && calls.find("ControlPath") == std::string::npos,
          "ssh was asked to share a connection");
}

void testCompletion(const Fixture& fixture, const std::string& ckgit) {
  setEnvironment("CKGIT_TEST_CONFIG", fixture.config("one"));
  setEnvironment("CKGIT_TEST_CLIENT", "one");
  setEnvironment("PATH", pathToUtf8(pathFromUtf8(ckgit).parent_path()) + ";" + environment("PATH"));
  writeFile(fixture.root() / "complete.ps1",
            "$ErrorActionPreference = 'Stop'\n"
            "ckgit completion powershell | Out-String | Invoke-Expression\n"
            "foreach ($line in 'ckgit sy', 'ckgit sync --dr', \"ckgit clone --config '$env:CKGIT_TEST_CONFIG' al\",\n"
            "    \"ckgit clone --config '$env:CKGIT_TEST_CONFIG' \") {\n"
            "  $found = (TabExpansion2 $line $line.Length).CompletionMatches | ForEach-Object { $_.CompletionText }\n"
            "  Write-Output (\"<\" + ($found -join ',') + \">\")\n"
            "}\n");
  const auto powershell = withoutCarriageReturns(run({"powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                                                      "-File", pathToUtf8(fixture.root() / "complete.ps1")}));
  requireContains(powershell, "<sync>\n<--dry-run>\n<alpha>\n<");
  requireContains(powershell.substr(powershell.rfind('<')), "alpha");

  // Git for Windows brings the shell that many of its users type into.
  auto git = withoutCarriageReturns(run({"git", "--exec-path"}));
  while (!git.empty() && git.back() == '\n') git.pop_back();
  std::filesystem::path shell;
  for (auto directory = pathFromUtf8(git); directory.has_relative_path(); directory = directory.parent_path()) {
    if (std::filesystem::exists(directory / "bin" / "bash.exe") && std::filesystem::exists(directory / "usr" / "bin")) {
      shell = directory / "bin" / "bash.exe";
      break;
    }
  }
  require(!shell.empty(), "Git for Windows has no shell beside " + git);
  writeFile(fixture.root() / "complete.sh",
            "source <(ckgit completion bash) || exit 1\n"
            "COMP_WORDS=(ckgit clone --config \"$CKGIT_TEST_CONFIG\" al)\nCOMP_CWORD=4\n_ckgit_complete\n"
            "printf '<%s>' \"${COMPREPLY[@]}\"\n"
            "COMP_WORDS=(ckgit sync --dr)\nCOMP_CWORD=2\n_ckgit_complete\nprintf '<%s>' \"${COMPREPLY[@]}\"\n");
  const auto bash = run({pathToUtf8(shell), pathToUtf8(fixture.root() / "complete.sh")});
  require(bash == "<alpha><--dry-run>", "completion in Git Bash offered: " + bash);
}
#endif

// A checked-out branch can be reached under other names: a symbolic one, one
// that differs only in case, the same one in a second working tree, or what an
// upload updates on the side. None of them may move it under uncommitted work.
void testOtherNames(const Fixture& fixture, const std::filesystem::path& first, const std::filesystem::path& second) {
  const auto git = [](const std::filesystem::path& repository, std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), {"git", "-C", pathToUtf8(repository)});
    auto text = withoutCarriageReturns(run(arguments));
    while (!text.empty() && text.back() == '\n') text.pop_back();
    return text;
  };
  const auto tip = [&](const std::filesystem::path& repository, const std::string& name) {
    return git(repository, {"rev-parse", "--verify", name});
  };
  const auto status = [&](const std::filesystem::path& repository) { return git(repository, {"status", "--porcelain"}); };
  const auto publishNewer = [&](const std::string& content) {
    fixture.commit(first, "file.txt", content);
    git(first, {"branch", "--force", "twin", "main"});
    fixture.client("one", {"sync"});
  };
  publishNewer("before the names\n");
  fixture.client("two", {"update"});

  // A symbolic name, with and without uncommitted work.
  git(second, {"symbolic-ref", "refs/heads/twin", "refs/heads/main"});
  publishNewer("through a symbolic name\n");
  auto main = tip(second, "main");
  writeFile(second / "file.txt", "precious\n");
  auto work = status(second);
  requireContains(fixture.client("two", {"update", "--dry-run"}, 3), "twin would not be updated: it is only another name for main");
  requireContains(fixture.client("two", {"update"}, 3), "twin was not updated: it is only another name for main");
  require(tip(second, "main") == main && status(second) == work && readFile(second / "file.txt") == "precious\n",
          "a symbolic name moved the checked-out branch: " + status(second));
  git(second, {"checkout", "--", "file.txt"});
  requireContains(fixture.client("two", {"update", "--dry-run"}), "twin is another name for main and moves with it");
  requireContains(fixture.client("two", {"update"}), "twin is another name for main and moved with it");
  require(tip(second, "main") == tip(first, "main") && git(second, {"symbolic-ref", "refs/heads/twin"}) == "refs/heads/main" &&
              status(second).empty(),
          "the symbolic name did not follow its branch");
  requireContains(fixture.client("two", {"update"}), "Already up to date");
  git(second, {"symbolic-ref", "--delete", "refs/heads/twin"});

  // The same branch in a second working tree, seen from both.
  const auto tree = fixture.root() / "second-tree";
  git(second, {"worktree", "add", "--force", pathToUtf8(tree), "main"});
  publishNewer("in two working trees\n");
  main = tip(second, "main");
  for (const auto& folder : {second, tree}) {
    requireContains(fixture.client("two", {"update", "--repo", pathToUtf8(folder)}, 3), "main was not updated: it is also checked out in ");
  }
  require(tip(second, "main") == main && status(second).empty() && status(tree).empty(),
          "a branch moved under a second working tree: " + status(tree));
  git(second, {"worktree", "remove", "--force", pathToUtf8(tree)});
  fixture.client("two", {"update"});

  // Two names in one file, where the disk ignores case. HEAD keeps the letters
  // a branch was checked out with.
  if (ckgit::runProcess({"git", "-C", pathToUtf8(second), "config", "--type=bool", "core.ignorecase"}).output.rfind("true", 0) == 0) {
    publishNewer("checked out in other letters\n");
    main = tip(second, "main");
    git(second, {"checkout", "MAIN"});
    require(git(second, {"symbolic-ref", "HEAD"}) == "refs/heads/MAIN", "the fixture's branch is checked out in other letters");
    writeFile(second / "file.txt", "precious\n");
    work = status(second);
    requireContains(fixture.client("two", {"update"}, 3), "main was not updated: it is checked out in ");
    require(tip(second, "HEAD") == main && status(second) == work, "a branch checked out in other letters was moved");
    git(second, {"checkout", "--", "file.txt"});
    git(second, {"checkout", "main"});
    fixture.client("two", {"update"});

    // Packed references keep two names apart until one of them is written.
    main = tip(second, "main");
    git(second, {"pack-refs", "--all"});
    git(second, {"update-ref", "refs/heads/MAIN", main});
    git(second, {"pack-refs", "--all"});
    const auto newer = git(fixture.hosted(), {"-c", "user.name=Test", "-c", "user.email=test@example.invalid", "commit-tree",
                                              main + "^{tree}", "-p", main, "-m", "Under the other name"});
    git(fixture.hosted(), {"pack-refs", "--all"});
    git(fixture.hosted(), {"update-ref", "refs/heads/MAIN", newer});
    git(fixture.hosted(), {"pack-refs", "--all"});
    writeFile(second / "file.txt", "precious\n");
    work = status(second);
    requireContains(fixture.client("two", {"update"}, 3), " as main");
    require(tip(second, "HEAD") == main && status(second) == work, "a name in other letters moved the checked-out branch");
    git(second, {"checkout", "--", "file.txt"});
    for (const auto& repository : {second, fixture.hosted()}) {
      git(repository, {"update-ref", "-d", "refs/heads/MAIN"});
      require(tip(repository, "refs/heads/main") == main, "the fixture lost main");
    }
    std::filesystem::remove(second / ".git" / "refs" / "remotes" / "ckgit" / "MAIN");
  } else {
#ifdef _WIN32
    throw std::runtime_error("this scratch folder is expected to ignore case");
#endif
  }

  // An upload writes the remote-tracking branch, and nothing else that a fetch
  // mapping or a symbolic name puts in its place.
  main = tip(first, "main");
  writeFile(first / "file.txt", "precious\n");
  work = status(first);
  const auto upload = [&](const std::string& branch) {
    const auto commit = git(first, {"commit-tree", main + "^{tree}", "-p", main, "-m", "On " + branch});
    git(first, {"update-ref", "refs/heads/" + branch, commit});
    fixture.client("one", {"sync"});
    require(tip(fixture.hosted(), "refs/heads/" + branch) == commit, branch + " was not uploaded");
    require(tip(first, "main") == main && status(first) == work, "the upload of " + branch + " moved the checked-out branch");
    return commit;
  };
  git(first, {"config", "--add", "remote.ckgit.fetch", "+refs/heads/mapped:refs/heads/main"});
  const auto mapped = upload("mapped");
  require(tip(first, "refs/remotes/ckgit/mapped") == mapped, "the upload did not note what the server has");
  git(first, {"config", "--unset", "remote.ckgit.fetch", "refs/heads/main"});
  git(first, {"symbolic-ref", "refs/remotes/ckgit/pointed", "refs/heads/main"});
  upload("pointed");
  git(first, {"symbolic-ref", "refs/remotes/ckgit/dangling", "refs/heads/unborn"});
  upload("dangling");
  require(ckgit::runProcess({"git", "-C", pathToUtf8(first), "rev-parse", "--verify", "refs/heads/unborn"}).exit_code != 0,
          "the upload created a branch through a symbolic name");
  for (const char* name : {"pointed", "dangling"}) {
    git(first, {"symbolic-ref", "--delete", std::string("refs/remotes/ckgit/") + name});
  }
  const auto ordinary = upload("ordinary");
  require(tip(first, "refs/remotes/ckgit/ordinary") == ordinary, "an ordinary upload did not note what the server has");
  git(first, {"checkout", "--", "file.txt"});
  fixture.client("two", {"update"});
}

int test(const std::vector<std::string>& arguments) {
  require(arguments.size() == 3, "a scratch folder and the ckgit program are required");
  const Fixture fixture(pathFromUtf8(arguments[1]), pathToUtf8(std::filesystem::absolute(pathFromUtf8(arguments[0]))), arguments[2]);
  const auto first = fixture.root() / "first";
  const auto second = fixture.root() / "second";
  testPublish(fixture, first);
  fixture.client("two", {"clone", "alpha", pathToUtf8(second)});
  testManyRefs(fixture, first, second);
  testUpdate(fixture, first, second);
  testOtherNames(fixture, first, second);
#ifdef _WIN32
  testInterruption(fixture, first);
  testNoSharedConnection(fixture);
  testCompletion(fixture, arguments[2]);
#endif
  fixture.requireTidy("one");
  fixture.requireTidy("two");
  std::cout << "client transfer tests passed\n";
  return 0;
}
}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  try {
    std::vector<std::string> arguments;
    for (int index = 0; index < argc; ++index) {
#ifdef _WIN32
      arguments.push_back(ckgit::wideToUtf8(argv[index]));
#else
      arguments.emplace_back(argv[index]);
#endif
    }
    if (arguments.size() > 1 && arguments[1].rfind("-", 0) == 0) return playSsh(arguments);
    return test(arguments);
  } catch (const std::exception& error) {
    std::cerr << error.what() << "\n";
    return 1;
  }
}
