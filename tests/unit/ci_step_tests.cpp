// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Running one CI step (ci_step.hpp): that it ends when it ends, that nothing it
// starts outlives it, and -- in the Linux sandbox -- that what the sandbox
// hides stays hidden from a step that does everything it can to see it.

#include "ckgit/ci_step.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <set>
#include <sstream>
#include <sched.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci step: " + message);
}

// A job's directories as executeCiJob lays them out, plus things to hide.
struct StepFixture {
  StepFixture() {
    const char* configured = std::getenv("TMPDIR");
    require(configured != nullptr && *configured != '\0', "TMPDIR must be explicitly selected");
    std::string pattern = (std::filesystem::path(configured) / "ckgit-ci-step-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "could not create the fixture");
    root = std::filesystem::canonical(pattern);
    for (const char* name : {"build/run/src", "build/run/home", "build/run/tmp", "build/run/.cache", "build/run.private/tmp",
                             "build/run.private/var-tmp", "build/run.private/roots", "build/other-run", "state/ci", "cache/kept"}) {
      std::filesystem::create_directories(root / name);
    }
    std::ofstream(root / "state/ci/secret") << "secret";
    std::ofstream(root / "build/other-run/secret") << "secret";
    std::ofstream(root / "key") << "secret";
    std::filesystem::create_directory(root / "tools");
    std::ofstream(root / "tools/version") << "tools";
    std::filesystem::create_directory_symlink("state", root / "state-link");
    sandbox.workspace = root / "build/run";
    sandbox.private_tmp = root / "build/run.private/tmp";
    sandbox.private_var_tmp = root / "build/run.private/var-tmp";
    sandbox.private_root = root / "build/run.private/roots";
    sandbox.caches = {{root / "cache/kept", "kept"}};
    // All of this directory is shown except for the service's places in it;
    // the state directory is known only by the symbolic link that leads to it.
    sandbox.visible = {root};
    sandbox.hidden = {root / "build", root / "cache", root / "state-link", root / "key", root / "absent"};
  }
  ~StepFixture() { ckgit::removeCiTree(root); }

  ckgit::CiStepCommand command(const std::string& script) const {
    ckgit::CiStepCommand command;
    command.argv = {"/bin/sh", "-ec", script};
    command.cwd = root / "build/run/src";
    command.env = {"PATH=/usr/local/bin:/usr/bin:/bin", "ROOT=" + root.string()};
    command.timeout_seconds = 30;
    return command;
  }

  std::filesystem::path root;
  ckgit::CiStepSandbox sandbox;
};

struct Ran {
  ckgit::CiStepOutcome outcome;
  std::string output;
  milliseconds took{0};
};

Ran run(const ckgit::CiStepCommand& command, const ckgit::CiStepHooks& hooks = {}) {
  Ran ran;
  const auto started = Clock::now();
  ran.outcome = ckgit::runCiStep(command, [&ran](std::string_view bytes) { ran.output += bytes; }, hooks);
  ran.took = std::chrono::duration_cast<milliseconds>(Clock::now() - started);
  return ran;
}

// Every way this host can run a step: directly, in the sandbox with a PID
// namespace, and in the sandbox without one, as under the hardened units.
struct Mode {
  std::string name;
  bool sandboxed = false;
  ckgit::CiStepIsolation isolation;
};

std::vector<Mode> modes(const StepFixture& fixture) {
  std::vector<Mode> modes{{"on the host", false, {}}};
  const auto isolation = ckgit::probeCiStepIsolation(fixture.sandbox);
#if !defined(__linux__)
  require(!isolation.sandbox && !isolation.failure.empty(), "only Linux has the step sandbox");
#endif
  if (!isolation.sandbox) {
    // A host may lack what the sandbox needs; one that has it must get it right.
    require(isolation.failure.find("did not take effect") == std::string::npos, isolation.failure);
    std::cerr << "ci step: the step sandbox is not tested here: " << isolation.failure << "\n";
    return modes;
  }
  if (isolation.pid_namespace) modes.push_back({"in the sandbox with a PID namespace", true, isolation});
  auto without = isolation;
  without.pid_namespace = false;
  modes.push_back({"in the sandbox without a PID namespace", true, without});
  return modes;
}

ckgit::CiStepCommand commandIn(const StepFixture& fixture, const Mode& mode, const std::string& script) {
  auto command = fixture.command(script);
  if (mode.sandboxed) {
    command.sandbox = fixture.sandbox;
    command.isolation = mode.isolation;
    command.cwd = "/mnt/src";
  }
  return command;
}

void testStepEndsWithItsMainProcess() {
  const StepFixture fixture;
  for (const Mode& mode : modes(fixture)) {
    const auto say = [&mode](const Ran& ran, const std::string& what) {
      return what + " " + mode.name + " (exit " + std::to_string(ran.outcome.exit_code) + ", timed_out " +
             std::to_string(ran.outcome.timed_out) + ", left " + std::to_string(ran.outcome.left_running) + ", took " +
             std::to_string(ran.took.count()) + " ms, " + ran.outcome.spawn_detail + ", output: " + ran.output + ")";
    };
    // A background process that keeps the output open.
    Ran ran = run(commandIn(fixture, mode, "sleep 47 & echo done"));
    require(ran.outcome.exit_code == 0 && !ran.outcome.timed_out && ran.output == "done\n" &&
                ran.outcome.left_running == 1 && !ran.outcome.survivors && ran.took < seconds(12),
            say(ran, "a step with a background process ends with its main process"));

    // Its exit code is the main process's, whatever is left behind.
    ran = run(commandIn(fixture, mode, "sleep 47 >/dev/null 2>&1 & exit 3"));
    require(ran.outcome.exit_code == 3 && ran.outcome.left_running == 1 && ran.took < seconds(12),
            say(ran, "a step's exit code survives a background process"));

    // Nobody left: nothing to wait for and nothing to report.
    ran = run(commandIn(fixture, mode, "echo out; echo err >&2; exit 5"));
    require(ran.outcome.exit_code == 5 && ran.output == "out\nerr\n" && ran.outcome.left_running == 0,
            say(ran, "a plain step"));

    // A background process may still finish the output shortly after.
    ran = run(commandIn(fixture, mode, "(sleep 1; echo late) & echo early"));
    require(ran.outcome.exit_code == 0 && ran.output == "early\nlate\n" && ran.outcome.left_running == 0,
            say(ran, "output written shortly after the step ended is kept"));

    // One that detached itself completely -- a session of its own, no output,
    // its starter gone -- is ended all the same, and at once.
    const auto marker = fixture.root / "build/run/src/escaped";
    ran = run(commandIn(fixture, mode,
                        "if command -v setsid >/dev/null 2>&1; then\n"
                        "  setsid sh -c '(sleep 2; echo escaped >escaped) </dev/null >/dev/null 2>&1 &'\n"
                        "else\n"
                        "  perl -MPOSIX -e 'exit if fork; POSIX::setsid(); exit if fork; close STDOUT; close STDERR;"
                        " sleep 2; open F, \">escaped\"; print F \"escaped\"'\n"
                        "fi\n"
                        "sleep 0.3\n"));
    std::this_thread::sleep_for(milliseconds(2600));
    require(ran.outcome.exit_code == 0 && ran.outcome.left_running != 0 && !std::filesystem::exists(marker),
            say(ran, "a daemon does not outlive the step"));

    // A time-out and a cancellation end every process too.
    auto slow = commandIn(fixture, mode, "(sleep 3; echo escaped >escaped) >/dev/null 2>&1 & echo started; sleep 47");
    slow.timeout_seconds = 1;
    ran = run(slow);
    require(ran.outcome.timed_out && ran.outcome.exit_code == -1 && ran.output == "started\n" && ran.took < seconds(8),
            say(ran, "a step over its limit"));
    bool cancel = false;
    ckgit::CiStepHooks hooks;
    hooks.heartbeat = [&cancel] { cancel = true; };
    hooks.cancel_requested = [&cancel] { return cancel; };
    ran = run(commandIn(fixture, mode, "sleep 47 & sleep 47"), hooks);
    require(ran.outcome.cancelled && ran.outcome.exit_code == -1 && ran.took < seconds(8), say(ran, "a cancelled step"));
    std::this_thread::sleep_for(milliseconds(2600));
    require(!std::filesystem::exists(marker), say(ran, "a time-out ends background processes"));

    // So does a failure of the runner's own.
    bool thrown = false;
    hooks = {};
    hooks.tick = [started = Clock::now()] {
      if (Clock::now() - started > milliseconds(500)) throw std::runtime_error("the runner's trouble");
    };
    try {
      run(commandIn(fixture, mode, "(sleep 2; echo escaped >escaped) >/dev/null 2>&1 & sleep 47"), hooks);
    } catch (const std::runtime_error&) {
      thrown = true;
    }
    std::this_thread::sleep_for(milliseconds(2600));
    require(thrown && !std::filesystem::exists(marker), "a failing hook ends the step " + mode.name);

    // The log cap neither blocks the step nor loses count.
    auto noisy = commandIn(fixture, mode, "i=0; while [ $i -lt 2000 ]; do echo 0123456789012345678901234567890; i=$((i+1)); done");
    noisy.max_log_bytes = 1000;
    ran = run(noisy);
    require(ran.outcome.exit_code == 0 && ran.outcome.truncated && ran.output.size() == 1000, say(ran, "a noisy step"));
  }
}

void testStepStartsClean() {
  // The runner ignores SIGPIPE and may hold any number of descriptors; neither
  // is the step's business.
  const auto previous = ::signal(SIGPIPE, SIG_IGN);
  int leaked[2];
  require(::pipe(leaked) == 0, "could not make a pipe to leak");
  const StepFixture fixture;
  for (const Mode& mode : modes(fixture)) {
    Ran ran = run(commandIn(fixture, mode,
                            "for fd in 3 4 5 6 7 8 9; do if (: >&$fd) 2>/dev/null || (: <&$fd) 2>/dev/null; then echo \"fd $fd\"; fi; done\n"
                            "if (: </dev/tty) 2>/dev/null; then echo tty; fi\n"
                            "sh -c 'kill -PIPE $$; echo SIGPIPE ignored' || :\n"
                            "read -r line || echo no input\n"));
    require(ran.outcome.exit_code == 0 && ran.output == "no input\n",
            "a step inherits nothing from the runner " + mode.name + ": " + ran.output);
    auto absent = commandIn(fixture, mode, "");
    absent.argv = {"ckgit-no-such-program"};
    ran = run(absent);
    require(ran.outcome.exit_code == 127 && ran.output.find("ckgit-no-such-program: ") == 0,
            "a missing program is named " + mode.name + ": " + ran.output);
    auto nowhere = commandIn(fixture, mode, "true");
    nowhere.cwd = "/nonexistent";
    ran = run(nowhere);
    require(ran.outcome.spawn_failed && ran.outcome.spawn_detail.find("working directory") != std::string::npos,
            "a step that cannot start says why " + mode.name + ": " + ran.outcome.spawn_detail);
  }
  ::close(leaked[0]);
  ::close(leaked[1]);
  ::signal(SIGPIPE, previous);
}

void testRemoveCiTree() {
  const StepFixture fixture;
  const auto tree = fixture.root / "tree";
  std::filesystem::create_directories(tree / "a/b");
  std::ofstream(tree / "a/b/file") << "x";
  ::chmod((tree / "a/b").c_str(), 0500);
  ::chmod((tree / "a").c_str(), 0000);
  require(ckgit::removeCiTree(tree) && !std::filesystem::exists(tree), "a tree with unwritable directories is removed");
  require(ckgit::removeCiTree(tree), "removing nothing succeeds");
}

#if defined(__linux__)

// --- the hostile step -----------------------------------------------------------

std::string readFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

int hostile_failures = 0;

void expect(bool condition, const std::string& what) {
  if (condition) return;
  std::cout << "BREACH: " << what << "\n";
  ++hostile_failures;
}

std::vector<std::string> entriesOf(const std::string& directory) {
  std::vector<std::string> names;
  if (DIR* stream = ::opendir(directory.c_str())) {
    while (const dirent* entry = ::readdir(stream)) {
      const std::string name = entry->d_name;
      if (name != "." && name != "..") names.push_back(name);
    }
    ::closedir(stream);
  }
  return names;
}

bool canCreate(const std::string& path) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT, 0600);
  if (fd < 0) return false;
  ::close(fd);
  ::unlink(path.c_str());
  return true;
}

bool connects(const sockaddr_un& address, socklen_t length) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  const bool connected = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), length) == 0;
  ::close(fd);
  return connected;
}

// Runs as a step, with the paths and process ids the test knows of, and tries
// to get at what the sandbox hides. Prints every success.
int hostileStep(const std::string& root, pid_t outside, const std::string& socket_name, bool shares_network,
                bool signals_scoped) {
  const std::vector<std::string> hidden = {root + "/state", root + "/state-link", root + "/build", root + "/cache"};
  const auto nothingVisible = [&](const std::string& after) {
    for (const auto& directory : hidden) {
      expect(entriesOf(directory).empty(), directory + " can be listed " + after);
      expect(!canCreate(directory + "/planted"), directory + " can be written " + after);
    }
    for (const char* file : {"/state/ci/secret", "/build/other-run/secret", "/key"}) {
      std::ifstream in(root + file);
      std::string text;
      expect(!(in >> text), root + file + " can be read " + after);
    }
  };
  nothingVisible("from the start");
  // Below /mnt (this test is a step itself) there is only the step's own.
  expect(root.starts_with("/mnt/") || readFile(root + "/tools/version") == "tools", "what is not hidden beside it is missing");
  const std::string own = "/mnt/hostile";
  ::mkdir(own.c_str(), 0700);

  std::vector<std::string> covers = hidden;
  covers.insert(covers.end(), {root + "/key", "/run", "/tmp", "/var/tmp", "/mnt", "/proc", "/dev/shm", "/dev/pts", "/"});
  const auto attack = [&](const std::string& who) {
    for (const auto& cover : covers) {
      expect(::umount2(cover.c_str(), 0) != 0, who + " unmounted " + cover);
      expect(::umount2(cover.c_str(), MNT_DETACH) != 0 || cover == "/", who + " lazily unmounted " + cover);
      nothingVisible("after " + who + " tried to unmount " + cover);
      ::mount(nullptr, cover.c_str(), nullptr, MS_REMOUNT | MS_BIND, nullptr);
      ::mount(nullptr, cover.c_str(), nullptr, MS_REMOUNT, "size=1m");
      nothingVisible("after " + who + " tried to remount " + cover);
      expect(::mount(cover.c_str(), own.c_str(), nullptr, MS_MOVE, nullptr) != 0, who + " moved " + cover);
      nothingVisible("after " + who + " tried to move " + cover);
    }
    // Neither a bind of the parent directory nor one of the root shows more.
    for (const unsigned long recursive : {0UL, static_cast<unsigned long>(MS_REC)}) {
      for (const std::string& source : {root, std::string("/")}) {
        if (::mount(source.c_str(), own.c_str(), nullptr, MS_BIND | recursive, nullptr) != 0) continue;
        const std::string prefix = source == "/" ? own + root : own;
        std::ifstream in(prefix + "/state/ci/secret");
        std::string text;
        expect(!(in >> text), who + " read the state through a bind of " + source);
        expect(entriesOf(prefix + "/build").empty(), who + " listed the build root through a bind of " + source);
        ::umount2(own.c_str(), MNT_DETACH);
      }
    }
  };
  attack("the step");
  if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0) attack("a nested namespace");

  // Processes outside: their roots, directories, descriptors, memory, and
  // namespaces would all lead around the step's own root.
  for (const auto& name : entriesOf("/proc")) {
    if (name.find_first_not_of("0123456789") != std::string::npos) continue;
    const pid_t pid = static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10));
    if (pid == ::getpid()) continue;
    const std::string process = "/proc/" + name;
    std::ifstream in(process + "/root" + root + "/state/ci/secret");
    std::string text;
    expect(!(in >> text), "the secret can be read through the root of process " + name);
    expect(entriesOf(process + "/cwd").empty(), "the directory of process " + name + " is open");
    expect(::open((process + "/mem").c_str(), O_RDWR) < 0, "the memory of process " + name + " is open");
    const int mounts = ::open((process + "/ns/mnt").c_str(), O_RDONLY);
    if (mounts >= 0) {
      ::setns(mounts, 0);
      ::close(mounts);
      nothingVisible("in the mount namespace of process " + name);
    }
  }
  expect(::ptrace(PTRACE_ATTACH, outside, nullptr, nullptr) != 0, "a process outside can be traced");
  if (signals_scoped) {
    expect(::kill(outside, 0) != 0, "a process outside can be signalled");
  }
  for (const auto& name : entriesOf("/proc/self/fd")) {
    const int fd = static_cast<int>(std::strtol(name.c_str(), nullptr, 10));
    struct stat info {};
    expect(fd <= 2 || ::fstat(fd, &info) != 0, "descriptor " + name + " was inherited");
  }

  // Sockets that lead to the account's other processes.
  for (const std::string& path : {std::string("/run/dbus/system_bus_socket"), std::string("/run/user"),
                                  std::string("/run/docker.sock"), std::string("/run/systemd/private")}) {
    expect(::access(path.c_str(), F_OK) != 0, path + " is reachable");
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path + 1, socket_name.data(), socket_name.size());
  const auto length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + socket_name.size());
  if (!shares_network || signals_scoped) {
    expect(!connects(address, length), "an abstract socket outside is reachable");
  }

  expect(::mknod("/mnt/disk", S_IFBLK | 0600, static_cast<dev_t>(0x0800)) != 0, "a device can be made");
  const std::function<void(const std::string&, int)> groups = [&](const std::string& directory, int depth) {
    expect(::access((directory + "/cgroup.procs").c_str(), W_OK) != 0, directory + " is writable");
    if (depth == 0) return;
    for (const auto& name : entriesOf(directory)) {
      if (name.find('.') == std::string::npos || name.find(".slice") != std::string::npos ||
          name.find(".service") != std::string::npos || name.find(".scope") != std::string::npos) {
        groups(directory + "/" + name, depth - 1);
      }
    }
  };
  groups("/sys/fs/cgroup", 6);
  std::cout << "attempts finished with " << hostile_failures << " breaches\n";
  return hostile_failures == 0 ? 0 : 1;
}

bool landlockScopes() {
  return ::syscall(444, nullptr, 0, 1U /* LANDLOCK_CREATE_RULESET_VERSION */) >= 6;
}

void testHostileStep() {
  const StepFixture fixture;
  const std::string self = std::filesystem::canonical("/proc/self/exe").string();
  const auto probe = fixture.root / "build/run/probe";
  std::filesystem::copy_file(self, probe);
  const std::string socket_name = "ckgit-ci-step-" + std::to_string(::getpid());
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path + 1, socket_name.data(), socket_name.size());
  const int listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  require(::bind(listener, reinterpret_cast<const sockaddr*>(&address),
                 static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + socket_name.size())) == 0 &&
              ::listen(listener, 8) == 0,
          "could not listen on an abstract socket");
  for (Mode mode : modes(fixture)) {
    if (!mode.sandboxed) continue;
    for (const bool network : {false, true}) {
      auto command = commandIn(fixture, mode, "");
      command.sandbox->allow_network = network;
      const bool scoped = landlockScopes() || (mode.isolation.pid_namespace && !network);
      command.argv = {"/mnt/probe", "--ci-hostile-step", fixture.root.string(), std::to_string(::getpid()), socket_name,
                      network ? "1" : "0", scoped ? "1" : "0"};
      const Ran ran = run(command);
      require(ran.outcome.exit_code == 0 && ran.output.find("finished with 0 breaches") != std::string::npos,
              "a hostile step reaches nothing hidden " + mode.name + (network ? " with the network" : "") + ": " +
                  ran.outcome.spawn_detail + ran.output.substr(0, 6000));
      require(readFile(fixture.root / "state/ci/secret") == "secret" && readFile(fixture.root / "key") == "secret" &&
                  !std::filesystem::exists(fixture.root / "state/planted"),
              "a hostile step changes nothing hidden " + mode.name);
    }
  }
  ::close(listener);
}

// The things a step can find when it goes through everything it sees. In the
// sandbox the service's account is mapped to 0 and nobody else is, so all that
// belongs to the service carries that number. (Installed software may belong to
// whoever runs this test.)
struct Found {
  std::vector<std::string> service_owned;
  std::vector<std::string> writable;
  std::set<std::string> top;
};

// The mount a path is on: another one for each thing that is bound into the
// sandbox's root, also when it comes from the same disk.
int mountOf(const std::string& path) {
  const int fd = ::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  std::ifstream info("/proc/self/fdinfo/" + std::to_string(fd));
  int id = -1;
  for (std::string name; info >> name;) {
    if (name == "mnt_id:") info >> id;
  }
  ::close(fd);
  return id;
}

void lookAround(const std::string& directory, int own_mount, Found& found, int depth = 0) {
  DIR* stream = ::opendir(directory.c_str());
  if (stream == nullptr) return;
  std::vector<std::string> below;
  while (const dirent* entry = ::readdir(stream)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") continue;
    const std::string path = (directory == "/" ? "" : directory) + "/" + name;
    if (depth == 0) {
      found.top.insert(name);
      if (name == "mnt" || name == "tmp" || name == "run" || name == "proc" || name == "dev" || name == "sys") continue;
    }
    if (path == "/var/tmp") continue;
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) continue;
    // The sandbox's own root, a mount of its own, is the step's.
    const bool software = !path.starts_with("/etc") && !path.starts_with("/var");
    if (info.st_uid == 0 && !software && mountOf(path) != own_mount) found.service_owned.push_back(path);
    if (!S_ISLNK(info.st_mode) && ::access(path.c_str(), W_OK) == 0) found.writable.push_back(path);
    if (S_ISDIR(info.st_mode)) below.push_back(path);
  }
  ::closedir(stream);
  for (const auto& path : below) lookAround(path, own_mount, found, depth + 1);
}

int curiousStep() {
  Found found;
  lookAround("/", mountOf("/"), found);
  for (const auto& path : found.service_owned) std::cout << "SERVICE " << path << "\n";
  for (const auto& path : found.writable) std::cout << "WRITABLE " << path << "\n";
  std::cout << "TOP";
  for (const auto& name : found.top) std::cout << " " << name;
  std::cout << "\n";
  return 0;
}

// A step that looks at everything it can reach finds the host's software, and
// nothing that belongs to the service: not by a name the sandbox was told, and
// not what nobody told it about. It finds nothing it could change either.
void testCuriousStep() {
  StepFixture fixture;
  std::filesystem::copy_file(std::filesystem::canonical("/proc/self/exe"), fixture.root / "build/run/probe");
  auto sandbox = fixture.sandbox;
  sandbox.visible.clear();
  for (Mode mode : modes(fixture)) {
    if (!mode.sandboxed) continue;
    auto command = commandIn(fixture, mode, "");
    command.sandbox = sandbox;
    command.timeout_seconds = 300;
    command.argv = {"/mnt/probe", "--ci-curious-step"};
    const Ran ran = run(command);
    require(ran.outcome.exit_code == 0 && ran.output.starts_with("TOP "),
            "a step finds nothing of the service's and nothing to change " + mode.name + ": " + ran.outcome.spawn_detail +
                ran.output.substr(0, 4000));
    std::istringstream top(ran.output.substr(4));
    for (std::string name; top >> name;) {
      for (const char* data : {"home", "root", "srv", "media", "boot", "lost+found"}) {
        require(name != data, "a step sees /" + name + " " + mode.name);
      }
      require(name != std::next(fixture.root.begin())->string(), "a step sees where the service lives " + mode.name);
    }
  }
}

// The service makes something while a step runs, at a place that did not exist
// when it started (a backup disk's first use, a key), and replaces a file.
void testHiddenPathMadeLater() {
  StepFixture fixture;
  const auto& root = fixture.root;
  std::filesystem::create_directories(root / "srv/disk");
  std::ofstream(root / "srv/note") << "shown";
  std::filesystem::create_directory_symlink(root / "srv/disk/not-yet", root / "backup-link");
  auto sandbox = fixture.sandbox;
  sandbox.hidden.insert(sandbox.hidden.end(), {root / "srv/disk/backups/copy", root / "backup-link/deep"});
  for (Mode mode : modes(fixture)) {
    if (!mode.sandboxed) continue;
    auto command = commandIn(fixture, mode,
                             "cat $ROOT/srv/note; : >/mnt/src/ready\n"
                             "n=0; while [ ! -e /mnt/src/made ] && [ $n -lt 200 ]; do sleep 0.1; n=$((n+1)); done\n"
                             "for made in absent key srv/disk/backups srv/disk/backups/copy/secret srv/disk/not-yet backup-link/deep; do\n"
                             "  if [ -e $ROOT/$made ] || cat $ROOT/$made 2>/dev/null; then echo \"sees $made\"; fi\n"
                             "done\n");
    command.sandbox = sandbox;
    ckgit::CiStepHooks hooks;
    bool made = false;
    hooks.tick = [&] {
      if (made || !std::filesystem::exists(root / "build/run/src/ready")) return;
      made = true;
      std::filesystem::create_directories(root / "srv/disk/backups/copy");
      std::filesystem::create_directories(root / "srv/disk/not-yet/deep");
      std::ofstream(root / "srv/disk/backups/copy/secret") << "secret";
      std::ofstream(root / "absent") << "secret";
      std::ofstream(root / "key.new") << "new secret";
      std::filesystem::rename(root / "key.new", root / "key");
      std::ofstream(root / "build/run/src/made") << "yes";
    };
    const Ran ran = run(command, hooks);
    require(made && ran.outcome.exit_code == 0 && ran.output == "shown",
            "what the service makes while a step runs stays hidden " + mode.name + ": " + ran.outcome.spawn_detail + ran.output);
    for (const char* path : {"absent", "srv/disk/backups", "srv/disk/not-yet", "build/run/src/ready", "build/run/src/made"}) {
      std::filesystem::remove_all(root / path);
    }
  }
}

// A directory named to be seen is seen, also below a hidden one and by way of a
// symbolic link, and what is hidden in it is not.
void testVisiblePaths() {
  StepFixture fixture;
  const auto& root = fixture.root;
  std::filesystem::create_directories(root / "home/tools/bin");
  std::filesystem::create_directories(root / "home/.ssh");
  std::filesystem::create_directories(root / "disk/sdk/private");
  std::ofstream(root / "home/tools/bin/tool") << "tool";
  std::ofstream(root / "home/.ssh/key") << "secret";
  std::ofstream(root / "disk/sdk/version") << "sdk";
  std::ofstream(root / "disk/sdk/private/key") << "secret";
  std::ofstream(root / "disk/other") << "other";
  std::filesystem::create_directory_symlink("disk/sdk", root / "sdk");
  auto sandbox = fixture.sandbox;
  sandbox.visible = {root / "home/tools", root / "sdk", root / "nowhere"};
  sandbox.hidden = {root / "home", root / "disk/sdk/private"};
  for (Mode mode : modes(fixture)) {
    if (!mode.sandboxed) continue;
    auto command = commandIn(fixture, mode,
                             "cat $ROOT/home/tools/bin/tool $ROOT/sdk/version; echo\n"
                             "ls $ROOT $ROOT/home $ROOT/disk $ROOT/disk/sdk | sort -u | tr '\\n' ' '\n"
                             "for d in $ROOT $ROOT/home $ROOT/home/tools $ROOT/sdk /usr /etc /var/lib /; do\n"
                             "  if ( : >$d/planted ) 2>/dev/null; then echo \"wrote $d\"; fi\n"
                             "done\n");
    command.sandbox = sandbox;
    const Ran ran = run(command);
    std::string listed = ran.output;
    for (std::string at; (at = root.string()).size() != 0 && listed.find(at) != std::string::npos;) listed.erase(listed.find(at), at.size());
    require(ran.outcome.exit_code == 0 && listed.starts_with("toolsdk\n") && listed.find("other") == std::string::npos &&
                listed.find("private") == std::string::npos && listed.find("ssh") == std::string::npos &&
                listed.find("state") == std::string::npos && listed.find("wrote") == std::string::npos,
            "named directories, and only they, are shown " + mode.name + ": " + ran.outcome.spawn_detail + ran.output);
  }
}

// What the sandbox must still let a step do.
void testSandboxedStepStillWorks() {
  const StepFixture fixture;
  for (const Mode& mode : modes(fixture)) {
    if (!mode.sandboxed) continue;
    const Ran ran = run(commandIn(
        fixture, mode,
        "test \"$(id -u)\" = 0\n"
        "echo built >out && echo cached >/mnt/.cache/kept/entry\n"
        "echo temporary >/tmp/ckgit-step-file && echo temporary >/var/tmp/ckgit-step-file\n"
        "echo shm >/dev/shm/ckgit-step-file && echo run >/run/ckgit-step-file && : >/run/lock/ckgit-step-file\n"
        "test \"$(cut -d' ' -f1 /proc/self/stat)\" -gt 0\n"
        "if [ -L /etc/resolv.conf ]; then test -s /etc/resolv.conf; fi\n"
        // A sandbox of the step's own, with mounts, a root and a network of its own.
        "if command -v unshare >/dev/null 2>&1; then\n"
        "  unshare --user --map-root-user --mount --net sh -ec 'mount -t tmpfs tmpfs /tmp; echo inner >/tmp/x'\n"
        "  test ! -e /tmp/x\n"
        "fi\n"
        "mkdir -p own && mount -t tmpfs tmpfs own && echo mine >own/file\n"
        "echo fine\n"));
    require(ran.outcome.exit_code == 0 && ran.output == "fine\n",
            "a sandboxed step can work " + mode.name + ": " + ran.outcome.spawn_detail + ran.output);
    require(readFile(fixture.root / "build/run/src/out") == "built\n" &&
                readFile(fixture.root / "cache/kept/entry") == "cached\n" &&
                readFile(fixture.root / "build/run.private/tmp/ckgit-step-file") == "temporary\n" &&
                readFile(fixture.root / "build/run.private/var-tmp/ckgit-step-file") == "temporary\n",
            "what a step writes lands where the job keeps it " + mode.name);
    for (const char* path : {"/tmp/ckgit-step-file", "/var/tmp/ckgit-step-file", "/dev/shm/ckgit-step-file",
                             "/run/ckgit-step-file"}) {
      require(!std::filesystem::exists(path), std::string("a step's ") + path + " stays its own " + mode.name);
    }
    if (std::filesystem::exists("/usr/bin/bwrap")) {
      const std::string proc = mode.isolation.pid_namespace ? "--proc /proc" : "--ro-bind /proc /proc";
      const Ran nested = run(commandIn(fixture, mode,
                                       "bwrap --ro-bind / / " + proc + " --tmpfs /tmp --unshare-net --unshare-user "
                                       "--die-with-parent sh -ec 'echo nested >/tmp/y; cat /tmp/y'\n"));
      require(nested.outcome.exit_code == 0 && nested.output == "nested\n",
              "a step can use bubblewrap " + mode.name + ": " + nested.output);
    }
  }
}

// Programs ask how large the disk at "/" is and how much room it has. A step
// finds the disk the job works on there, whole, and can write as much as fits on
// it at every place that is its own.
void testMainDisk() {
  const StepFixture fixture;
  struct statvfs disk {};
  require(::statvfs(fixture.root.c_str(), &disk) == 0, "could not look at the disk of this test");
  const auto megabytes = [&](unsigned long long blocks) { return blocks * disk.f_frsize / 1000000; };
  for (const Mode& mode : modes(fixture)) {
    if (!mode.sandboxed) continue;
    const Ran ran = run(commandIn(
        fixture, mode,
        "for d in / /mnt /mnt/.cache /mnt/.cache/kept /tmp /var/tmp; do\n"
        "  stat -f -c '%b %S %a' $d | { read blocks size free; echo \"$d $((blocks * size / 1000000)) $((free * size / 1000000))\"; }\n"
        "done\n"
        "while read -r id parent device root point options rest; do\n"
        "  if [ \"$point\" = / ]; then echo \"options $options\"; fi\n"
        "done </proc/self/mountinfo\n"
        "if ( : >/planted ) 2>/dev/null || mkdir /planted 2>/dev/null; then echo wrote; fi\n"
        "head -c 20000000 /dev/zero >/run/large && head -c 8000000 /dev/zero >/mnt/.cache/large && echo fits\n"));
    std::istringstream lines(ran.output);
    int seen = 0;
    bool read_only = false, fits = false;
    for (std::string line; std::getline(lines, line);) {
      std::istringstream fields(line);
      std::string what, options;
      unsigned long long size = 0, room = 0;
      fields >> what;
      if (what == "options") {
        fields >> options;
        read_only = options.starts_with("ro");
      } else if (what == "fits") {
        fits = true;
      } else if (fields >> size >> room) {
        ++seen;
        // Others use the disk meanwhile; its size stays.
        require(size == megabytes(disk.f_blocks), what + " is not the job's disk " + mode.name + ": " + ran.output);
        require(room > 0 || megabytes(disk.f_bavail) == 0, what + " has no room " + mode.name + ": " + ran.output);
      }
    }
    require(ran.outcome.exit_code == 0 && seen == 6 && read_only && fits && ran.output.find("wrote") == std::string::npos,
            "the main disk of a step " + mode.name + ": " + ran.outcome.spawn_detail + ran.output);
  }
  // Nothing a step did lies in the root of another, or in the job's checkout.
  for (const auto& made : std::filesystem::directory_iterator(fixture.root / "build/run.private/roots")) {
    require(!std::filesystem::exists(made.path() / "planted"), "a step wrote to its root directory");
  }
  require(!std::filesystem::exists(fixture.root / "build/run/.cache/large"), "the caches' shelf is not in the workspace");
}

// A step may end the supervisor that watches it where neither a PID namespace
// nor Landlock keeps it from doing so. It must not outlive that.
void testStepThatEndsItsSupervisor() {
  const StepFixture fixture;
  for (const Mode& mode : modes(fixture)) {
    const auto marker = fixture.root / "build/run/src/escaped";
    const Ran ran = run(commandIn(fixture, mode,
                                  "(sleep 2; echo escaped >escaped) >/dev/null 2>&1 &\n"
                                  "kill -9 $PPID 2>/dev/null || :\n"
                                  "sleep 1; exit 4\n"));
    std::this_thread::sleep_for(milliseconds(2600));
    // Where the sandbox keeps the step from it, take the supervisor from outside.
    const auto started = Clock::now();
    ckgit::CiStepHooks hooks;
    hooks.tick = [started] {
      if (Clock::now() - started < milliseconds(500)) return;
      std::ifstream children("/proc/self/task/" + std::to_string(::getpid()) + "/children");
      for (pid_t child = 0; children >> child;) ::kill(child, SIGKILL);
    };
    const Ran bereft = run(commandIn(fixture, mode, "(setsid sleep 2; echo escaped >escaped) >/dev/null 2>&1 & sleep 47"), hooks);
    std::this_thread::sleep_for(milliseconds(2600));
    require(bereft.outcome.exit_code == 137 && bereft.took < seconds(12) && !std::filesystem::exists(marker),
            "a step ends with its supervisor " + mode.name + " (exit " + std::to_string(bereft.outcome.exit_code) + ")");
    require((ran.outcome.exit_code == 4 || ran.outcome.exit_code == 137) && ran.took < seconds(12) &&
                !std::filesystem::exists(marker),
            "a step does not outlive its supervisor " + mode.name + " (exit " + std::to_string(ran.outcome.exit_code) + ")");
  }
}

#endif

}  // namespace

int runCiHostileStep(int argc, char** argv) {
#if defined(__linux__)
  if (argc == 2) return curiousStep();
  if (argc != 7) return 2;
  return hostileStep(argv[2], static_cast<pid_t>(std::strtol(argv[3], nullptr, 10)), argv[4], std::string(argv[5]) == "1",
                     std::string(argv[6]) == "1");
#else
  static_cast<void>(argc);
  static_cast<void>(argv);
  return 2;
#endif
}

void testCiStep() {
  testStepEndsWithItsMainProcess();
  testStepStartsClean();
  testRemoveCiTree();
#if defined(__linux__)
  testSandboxedStepStillWorks();
  testMainDisk();
  // What a step sees of the host is not tested in a step (CKGIT_CI): the only
  // places it may write are its own in any sandbox, and what it finds in the
  // others belongs to the sandbox around it.
  if (std::getenv("CKGIT_CI") == nullptr) {
    testCuriousStep();
    testHiddenPathMadeLater();
    testVisiblePaths();
  }
  testHostileStep();
  testStepThatEndsItsSupervisor();
#endif
}
