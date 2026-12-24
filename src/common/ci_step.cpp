// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_step.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <poll.h>
#include <set>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <fstream>
#include <iterator>
#include <net/if.h>
#include <sstream>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <libproc.h>
#include <sys/event.h>
#include <sys/proc.h>
#endif

extern char** environ;

namespace ckgit {
namespace {

using Clock = std::chrono::steady_clock;

// How long ending a step's processes may take before the runner gives up on
// them. SIGKILL is immediate except for a process stuck in the kernel.
constexpr std::chrono::seconds kEndLimit{10};
// How long the process that closed the output last has to end by itself.
constexpr auto kLastWriterGrace = std::chrono::seconds(1);

class Descriptor {
 public:
  Descriptor() = default;
  explicit Descriptor(int fd) : fd_(fd) {}
  ~Descriptor() { reset(); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  Descriptor(Descriptor&& other) noexcept : fd_(other.release()) {}
  Descriptor& operator=(Descriptor&& other) noexcept {
    reset(other.release());
    return *this;
  }
  int get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }
  int release() {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }
  void reset(int fd = -1) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

struct Pipe {
  Descriptor read;
  Descriptor write;
  // Both ends close on exec: only what a child dup2()s onto its standard
  // descriptors reaches the program it runs.
  bool open() {
    int fds[2];
#if defined(__linux__)
    if (::pipe2(fds, O_CLOEXEC) != 0) return false;
    read.reset(fds[0]);
    write.reset(fds[1]);
    return true;
#else
    if (::pipe(fds) != 0) return false;
    read.reset(fds[0]);
    write.reset(fds[1]);
    return ::fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0 && ::fcntl(fds[1], F_SETFD, FD_CLOEXEC) == 0;
#endif
  }
};

bool writeAll(int fd, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const char*>(data);
  while (size != 0) {
    const ssize_t written = ::write(fd, bytes, size);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) return false;
    bytes += written;
    size -= static_cast<std::size_t>(written);
  }
  return true;
}

bool readAll(int fd, void* data, std::size_t size) {
  auto* bytes = static_cast<char*>(data);
  while (size != 0) {
    const ssize_t received = ::read(fd, bytes, size);
    if (received < 0 && errno == EINTR) continue;
    if (received <= 0) return false;
    bytes += received;
    size -= static_cast<std::size_t>(received);
  }
  return true;
}

int waitFor(pid_t pid) {
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return status;
}

int exitCodeOf(int status) {
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 1;
}

std::optional<pid_t> pidOf(const char* text) {
  const std::size_t length = std::strlen(text);
  pid_t value = 0;
  const auto [end, error] = std::from_chars(text, text + length, value);
  if (error != std::errc{} || end != text + length || value <= 0) return std::nullopt;
  return value;
}

// Which part of starting a step failed; reported with errno, so "could not
// start step" names the cause.
enum StartStage : int {
  kStageNone = 0,
  kStageNamespaces,
  kStageIdMap,
  kStagePrivateMounts,
  kStageHost,
  kStageReadOnly,
  kStageWorkspace,
  kStageCache,
  kStagePrivateDirectory,
  kStageRuntimeDirectory,
  kStageDevices,
  kStageRoot,
  kStagePidInit,
  kStageProc,
  kStageStepNamespaces,
  kStageStepIdMap,
  kStageFork,
  kStageSession,
  kStageWorkdir,
};

const char* stageName(int stage) {
  switch (stage) {
    case kStageNamespaces: return "creating the sandbox namespaces";
    case kStageIdMap: return "mapping the sandbox user";
    case kStagePrivateMounts: return "making the mount namespace private";
    case kStageWorkspace: return "binding the workspace";
    case kStageCache: return "binding a persistent cache";
    case kStagePrivateDirectory: return "binding the job's temporary directories";
    case kStageRuntimeDirectory: return "replacing /run";
    case kStageDevices: return "giving the step its own terminals and shared memory";
    case kStageHost: return "showing the host's software";
    case kStageReadOnly: return "making the host read-only";
    case kStageRoot: return "entering the step's root directory";
    case kStagePidInit: return "starting the PID namespace's first process";
    case kStageProc: return "mounting the step's /proc";
    case kStageStepNamespaces: return "creating the step namespaces";
    case kStageStepIdMap: return "mapping the step's user";
    case kStageFork: return "forking the step";
    case kStageSession: return "starting the step's session";
    case kStageWorkdir: return "entering the step's working directory";
    default: return "starting the step";
  }
}

// What the child side tells the runner, over a close-on-exec pipe that is
// closed before anything the step controls runs.
struct StepReport {
  char kind = 0;      // 'F' could not start, 'S' started, 'E' main process ended, 'D' everything ended
  char loopback = 0;  // with 'S'
  pid_t main = 0;     // with 'S': the main process, as it knows itself
  int stage = kStageNone;  // with 'F'
  int error = 0;           // with 'F': errno
  int status = 0;          // with 'E' and 'D': the main process's wait status
  unsigned left = 0;       // with 'D': processes ended after the main process
};

void sendReport(int fd, const StepReport& report) { static_cast<void>(writeAll(fd, &report, sizeof(report))); }

[[noreturn]] void failStart(int report_fd, int stage, int error) {
  StepReport report;
  report.kind = 'F';
  report.stage = stage;
  report.error = error;
  sendReport(report_fd, report);
  ::_exit(126);
}

void closeDescriptorsFrom(int first) {
#if defined(__linux__) && defined(SYS_close_range)
  if (::syscall(SYS_close_range, static_cast<unsigned>(first), ~0U, 0U) == 0) return;
#endif
#if defined(__linux__)
  const char* const listing = "/proc/self/fd";
#else
  const char* const listing = "/dev/fd";
#endif
  std::vector<int> open;
  if (DIR* directory = ::opendir(listing)) {
    while (const dirent* entry = ::readdir(directory)) {
      const auto fd = pidOf(entry->d_name);
      if (fd && *fd >= first && *fd != ::dirfd(directory)) open.push_back(*fd);
    }
    ::closedir(directory);
  } else {
    for (int fd = first; fd < 4096; ++fd) open.push_back(fd);
  }
  for (const int fd : open) ::close(fd);
}

// Everything the step's main process does between fork and exec that does not
// depend on the platform. The step gets a session of its own -- no controlling
// terminal it could read from or type into -- default signal dispositions (the
// runner ignores SIGPIPE, which exec would pass on), no input, and none of the
// runner's descriptors.
[[noreturn]] void becomeStep(const CiStepCommand& command, char* const* argv, char** env, int output,
                             int report_fd, bool loopback) {
  if (::setsid() < 0) failStart(report_fd, kStageSession, errno);
  for (int number = 1; number < NSIG; ++number) {
    if (number != SIGKILL && number != SIGSTOP) ::signal(number, SIG_DFL);
  }
  sigset_t none;
  sigemptyset(&none);
  ::sigprocmask(SIG_SETMASK, &none, nullptr);
  // Rely on the wall-clock limit and the sandbox for the important bounds; keep
  // rlimits to what cannot break a legitimate parallel build: no core dumps,
  // and a generous single-file size cap so one file cannot fill the disk.
  const rlimit no_core{0, 0};
  ::setrlimit(RLIMIT_CORE, &no_core);
  const rlimit file_size{static_cast<rlim_t>(4) << 30, static_cast<rlim_t>(4) << 30};
  ::setrlimit(RLIMIT_FSIZE, &file_size);
  if (::chdir(command.cwd.c_str()) != 0) failStart(report_fd, kStageWorkdir, errno);
  const int input = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (input >= 0) ::dup2(input, STDIN_FILENO);
  ::dup2(output, STDOUT_FILENO);
  ::dup2(output, STDERR_FILENO);
  StepReport started;
  started.kind = 'S';
  started.loopback = loopback ? 1 : 0;
  started.main = ::getpid();
  sendReport(report_fd, started);
  closeDescriptorsFrom(STDERR_FILENO + 1);
  environ = env;
  ::execvp(argv[0], argv);
  const std::string message = std::string(argv[0]) + ": " + std::strerror(errno) + "\n";
  static_cast<void>(writeAll(STDERR_FILENO, message.data(), message.size()));
  ::_exit(127);
}

#if defined(__linux__)

// --- the sandbox --------------------------------------------------------------

bool writeProcFile(const char* path, std::string_view content, bool may_be_absent = false) {
  const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return may_be_absent && errno == ENOENT;
  const bool written = writeAll(fd, content.data(), content.size());
  const int error = errno;
  ::close(fd);
  errno = error;
  return written;
}

// Maps uid 0 and gid 0 of the calling process's new user namespace to `uid`
// and `gid` of its parent.
bool mapRoot(uid_t uid, gid_t gid) {
  return writeProcFile("/proc/self/setgroups", "deny", /*may_be_absent=*/true) &&
         writeProcFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1\n") &&
         writeProcFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1\n");
}

bool isDirectory(const char* path) {
  struct stat info {};
  return ::lstat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

bool isWithin(const std::filesystem::path& path, const std::filesystem::path& root) {
  auto a = path.begin();
  for (auto b = root.begin(); b != root.end(); ++b, ++a) {
    if (a == path.end() || *a != *b) return false;
  }
  return true;
}

// Binds the directory behind an O_PATH descriptor, which leads to it whatever
// has been mounted over its path since.
bool bindDescriptor(const Descriptor& source, const std::string& target) {
  const std::string path = "/proc/self/fd/" + std::to_string(source.get());
  return ::mount(path.c_str(), target.c_str(), nullptr, MS_BIND | MS_REC, nullptr) == 0;
}

// The host's installed software, with the configuration and the data it reads.
// These are the parts of the host a step sees; a program works wherever its
// package put it. Everything else -- home directories, /srv, /media, logs,
// backups, whatever other directories there are at the top -- a step sees only
// when CiStepSandbox::visible names it.
constexpr const char* kHostSoftware[] = {"/bin", "/sbin", "/usr", "/lib", "/lib32", "/lib64", "/libo32", "/libx32",
                                         "/etc", "/opt", "/nix", "/gnu", "/snap", "/var/cache", "/var/lib", "/sys"};
// What the machine configures and keeps for its programs is root's. An entry
// here that is the runner's own account's belongs to the service.
constexpr const char* kHostData[] = {"/etc", "/var/cache", "/var/lib"};
// Directories the sandbox makes itself; the host's are never shown.
constexpr const char* kOwnDirectories[] = {kCiSandboxRoot, "/tmp", "/var/tmp", "/run", "/proc", "/dev"};

bool isOwnDirectory(const std::filesystem::path& path) {
  return std::any_of(std::begin(kOwnDirectories), std::end(kOwnDirectories),
                     [&path](const char* own) { return isWithin(path, own); });
}

// Where a path of the host really is: symbolic links followed as far as there
// is something, the rest as it is written, for what may be made there later.
// The links on the way are added to `links`.
std::filesystem::path resolvePath(const std::filesystem::path& path, std::vector<std::filesystem::path>* links = nullptr) {
  std::filesystem::path real = "/";
  std::vector<std::filesystem::path> rest(path.begin(), path.end());
  std::reverse(rest.begin(), rest.end());
  for (int followed = 0; !rest.empty();) {
    const auto part = rest.back();
    rest.pop_back();
    if (part.empty() || part == "/" || part == ".") continue;
    if (part == "..") {
      real = real.parent_path();
      continue;
    }
    std::error_code error;
    const auto target = std::filesystem::read_symlink(real / part, error);
    if (error || ++followed > 40) {
      real /= part;
      continue;
    }
    if (links != nullptr) links->push_back(real / part);
    if (target.is_absolute()) real = "/";
    const std::vector<std::filesystem::path> parts(target.begin(), target.end());
    rest.insert(rest.end(), parts.rbegin(), parts.rend());
  }
  return real;
}

// Builds what a step sees of the host at `root`, an empty directory of the
// sandbox's own: what is to be visible is bound into it, and a directory with
// something hidden in it is made anew, with everything else it holds. The
// hidden is thus not covered but absent, and there is nothing underneath. A
// path that does not exist yet stays absent as well when the service makes it
// while the step runs, because the directory it would appear in is not the
// host's.
class HostView {
 public:
  HostView(std::string root, const CiStepSandbox& sandbox, bool own_uid, bool own_gid) : root_(std::move(root)) {
    for (const char* path : kOwnDirectories) hidden_.insert(resolvePath(path).string());
    for (const char* path : kOwnDirectories) hidden_.insert(path);
    for (const auto& path : sandbox.hidden) {
      if (!path.empty()) hidden_.insert(resolvePath(path).string());
    }
    for (const char* data : kHostData) {
      std::error_code error;
      const auto directory = resolvePath(data);
      for (std::filesystem::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error)) {
        struct stat info {};
        if (::lstat(entry->path().c_str(), &info) != 0) continue;
        // In the namespace the account is mapped to 0, and nobody else is.
        if ((own_uid && info.st_uid == 0) || (own_gid && info.st_gid == 0)) hidden_.insert(entry->path().string());
      }
    }
    for (const char* path : kHostSoftware) visible_.insert(resolvePath(path, &links_));
    for (const auto& path : sandbox.visible) visible_.insert(resolvePath(path, &links_));
    // The old names of directories below /run, but not a real one there, which
    // holds the same sockets.
    for (const char* path : {"/var/run", "/var/lock"}) {
      std::error_code error;
      if (std::filesystem::is_symlink(path, error)) links_.emplace_back(path);
    }
  }

  // False, with errno, when something that must be there could not be shown.
  bool build() {
    for (const auto& path : visible_) {  // a directory before everything in it
      struct stat info {};
      if (hidden_.count(path.string()) != 0 || isOwnDirectory(path) || ::stat(path.c_str(), &info) != 0 || contains(path)) continue;
      if (!makeDirectory(path.parent_path()) || !show(path)) return false;
    }
    for (const auto& link : links_) {
      if (!contains(link) && (!makeDirectory(link.parent_path()) || !show(link))) return false;
    }
    for (const char* path : kOwnDirectories) {
      if (!makeDirectory(path)) return false;
    }
    return true;
  }

  bool contains(const std::filesystem::path& path) const {
    struct stat info {};
    return ::lstat((root_ + path.string()).c_str(), &info) == 0;
  }

  // Only ever makes one in the sandbox's own directory: a directory of the
  // host that is shown whole has everything it has there.
  bool makeDirectory(const std::filesystem::path& path) const {
    std::string made = root_;
    for (const auto& part : path.relative_path()) {
      made += "/" + part.string();
      if (::mkdir(made.c_str(), 0755) == 0) ::chmod(made.c_str(), 0755);
      else if (errno != EEXIST) return false;
    }
    return true;
  }

 private:
  bool show(const std::filesystem::path& path) const {
    const std::string target = root_ + path.string();
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) return false;
    if (S_ISLNK(info.st_mode)) {
      std::error_code error;
      const auto leads = std::filesystem::read_symlink(path, error);
      return !error && ::symlink(leads.c_str(), target.c_str()) == 0;
    }
    if (S_ISREG(info.st_mode)) {
      return Descriptor(::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) && bind(path, target);
    }
    if (!S_ISDIR(info.st_mode)) return true;  // sockets and devices are no software
    if (!makeDirectory(path)) return false;
    if (!hidesWithin(path)) return bind(path, target);
    std::error_code error;
    for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error)) {
      if (hidden_.count(entry->path().string()) != 0 || show(entry->path())) continue;
      // Replaced or removed since it was listed, or out of the account's reach.
      static_cast<void>(::remove((root_ + entry->path().string()).c_str()));
    }
    return true;
  }

  static bool bind(const std::filesystem::path& path, const std::string& target) {
    return ::mount(path.c_str(), target.c_str(), nullptr, MS_BIND | MS_REC, nullptr) == 0;
  }

  bool hidesWithin(const std::filesystem::path& directory) const {
    const std::string prefix = directory == "/" ? "/" : directory.string() + "/";
    const auto next = hidden_.lower_bound(prefix);
    return next != hidden_.end() && next->compare(0, prefix.size(), prefix) == 0;
  }

  std::string root_;
  std::set<std::string> hidden_;
  std::set<std::filesystem::path> visible_;
  std::vector<std::filesystem::path> links_;
};

// Makes every mount at and below `root` read-only: whatever the account may
// write on the host -- a control group, a tool's directory, a configuration
// another program reads later -- a step only reads.
bool makeReadOnly(const std::string& root) {
#if defined(SYS_mount_setattr)
  struct {
    std::uint64_t attr_set;
    std::uint64_t attr_clr;
    std::uint64_t propagation;
    std::uint64_t userns_fd;
  } attributes{0x1 /* MOUNT_ATTR_RDONLY */, 0, 0, 0};
  if (::syscall(SYS_mount_setattr, AT_FDCWD, root.c_str(), 0x8000U /* AT_RECURSIVE */, &attributes, sizeof(attributes)) == 0) {
    return true;
  }
#endif
  // Before Linux 5.12 one by one, each with the options it has.
  std::ifstream mounts("/proc/self/mountinfo");
  for (std::string line; std::getline(mounts, line);) {
    std::istringstream fields(line);
    std::string skipped, escaped, options;
    fields >> skipped >> skipped >> skipped >> skipped >> escaped >> options;
    std::string point;  // white space and backslashes are written as \ooo
    for (std::size_t at = 0; at < escaped.size(); ++at) {
      if (escaped[at] == '\\' && at + 3 < escaped.size()) {
        point.push_back(static_cast<char>((escaped[at + 1] - '0') * 64 + (escaped[at + 2] - '0') * 8 + (escaped[at + 3] - '0')));
        at += 3;
      } else {
        point.push_back(escaped[at]);
      }
    }
    if (point != root && point.compare(0, root.size() + 1, root + "/") != 0) continue;
    unsigned long keep = 0;
    std::istringstream names(options);
    for (std::string name; std::getline(names, name, ',');) {
      if (name == "nosuid") keep |= MS_NOSUID;
      else if (name == "nodev") keep |= MS_NODEV;
      else if (name == "noexec") keep |= MS_NOEXEC;
      else if (name == "noatime") keep |= MS_NOATIME;
      else if (name == "nodiratime") keep |= MS_NODIRATIME;
      else if (name == "relatime") keep |= MS_RELATIME;
    }
    if (::mount(nullptr, point.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY | keep, nullptr) != 0 &&
        errno != EACCES && errno != ENOENT) {  // a mount the account cannot reach the step cannot reach either
      return false;
    }
  }
  return mounts.eof();
}

// The step's own /run, empty at first. The host's holds the sockets through
// which the account's other processes can be asked to act outside the sandbox:
// the user and system D-Bus, the systemd user manager, container engines, the
// ck-git control socket. Kept are its top-level symbolic links (they carry no
// access of their own, and some distributions keep their tool paths there) and
// the resolver configuration, when /etc/resolv.conf points into it.
bool makeRuntimeDirectory(const std::string& root, const std::filesystem::path& resolver, const std::string& resolver_text) {
  std::vector<std::pair<std::string, std::string>> links;
  std::error_code error;
  for (std::filesystem::directory_iterator entry("/run", error), end; !error && entry != end; entry.increment(error)) {
    std::error_code link_error;
    if (!entry->is_symlink(link_error)) continue;
    const auto target = std::filesystem::read_symlink(entry->path(), link_error);
    if (!link_error) links.emplace_back(entry->path().filename().string(), target.string());
  }
  const std::string run = root + "/run";
  if (::mount("tmpfs", run.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0) return false;
  for (const auto& [name, target] : links) {
    if (::symlink(target.c_str(), (run + "/" + name).c_str()) != 0) return false;
  }
  const std::string lock = run + "/lock";
  if (::mkdir(lock.c_str(), 01777) == 0) ::chmod(lock.c_str(), 01777);
  if (isWithin(resolver, "/run")) {
    const std::filesystem::path copy = root + resolver.string();
    std::filesystem::create_directories(copy.parent_path(), error);
    std::ofstream(copy, std::ios::binary) << resolver_text;
  }
  return true;
}

// A new, empty directory in `parent`, opened. Its name is not used again: what
// an earlier step's root holds stays out of this one.
Descriptor makeStepDirectory(const std::filesystem::path& parent, const char* name) {
  std::string path = (parent / (std::string(name) + "-XXXXXX")).string();
  if (::mkdtemp(path.data()) == nullptr) return Descriptor();
  Descriptor directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory && ::fchmod(directory.get(), 0755) != 0) directory.reset();
  return directory;
}

// Arranges the whole mount tree the step will see, in the supervisor's own
// mount namespace, and makes it the root directory. `uid` and `gid` are the
// account's outside. Returns the stage that failed (errno set) or kStageNone.
int arrangeMounts(const CiStepSandbox& sandbox, uid_t uid, gid_t gid) {
  // Keep our mount changes from propagating back to the host namespace.
  if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) return kStagePrivateMounts;

  // Open the job's directories before the first mount can cover them.
  constexpr int kSourceFlags = O_PATH | O_DIRECTORY | O_CLOEXEC;
  Descriptor workspace, private_tmp, private_var_tmp, own_root, shelf;
  if (!sandbox.workspace.empty()) {
    workspace.reset(::open(sandbox.workspace.c_str(), kSourceFlags | O_NOFOLLOW));
    if (!workspace) return kStageWorkspace;
  }
  if (!sandbox.private_tmp.empty()) {
    private_tmp.reset(::open(sandbox.private_tmp.c_str(), kSourceFlags | O_NOFOLLOW));
    private_var_tmp.reset(::open(sandbox.private_var_tmp.c_str(), kSourceFlags | O_NOFOLLOW));
    if (!private_tmp || !private_var_tmp) return kStagePrivateDirectory;
  }
  if (!sandbox.private_root.empty()) {
    own_root = makeStepDirectory(sandbox.private_root, "root");
    if (!own_root) return kStagePrivateDirectory;
    if (!sandbox.caches.empty()) shelf = makeStepDirectory(sandbox.private_root, "cache");
    if (!sandbox.caches.empty() && !shelf) return kStagePrivateDirectory;
  }
  std::vector<std::pair<Descriptor, std::string>> caches;
  for (const auto& [real, name] : sandbox.caches) {
    Descriptor cache(::open(real.c_str(), kSourceFlags));
    if (!cache) return kStageCache;
    caches.emplace_back(std::move(cache), name);
  }
  // The name servers are the host's business to say and the step's to know,
  // wherever /etc/resolv.conf leads.
  const auto resolver = resolvePath("/etc/resolv.conf");
  std::string resolver_text;
  if (std::ifstream in(resolver, std::ios::binary); in) {
    resolver_text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }

  // The new root is put together at a directory every host has. What is there
  // on the host is not shown anyway: a step finds its workspace there. It is a
  // directory of the job's disk, because programs ask how large the disk at "/"
  // is and how much room it has.
  const std::string root = kCiSandboxRoot;
  if (own_root ? !bindDescriptor(own_root, root)
               : ::mount("tmpfs", root.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0) {
    return kStageHost;
  }
  HostView view(root, sandbox, uid != 0, gid != 0);
  if (!view.build()) return kStageHost;
  if (!resolver_text.empty() && !isOwnDirectory(resolver) && !view.contains(resolver)) {
    if (!view.makeDirectory(resolver.parent_path())) return kStageHost;
    std::ofstream(root + resolver.string(), std::ios::binary) << resolver_text;
  }
  if (!makeReadOnly(root)) return kStageReadOnly;

  // From here on what a step may write, and what is its own.
  if (workspace) {
    const std::string target = root + kCiSandboxRoot;
    if (!bindDescriptor(workspace, target)) return kStageWorkspace;
    if (!caches.empty()) {
      // The mount points live in a directory of their own rather than in the
      // workspace, which an earlier step could have rearranged.
      const std::string all = target + "/.cache";
      if (shelf ? !bindDescriptor(shelf, all)
                : ::mount("tmpfs", all.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0) {
        return kStageCache;
      }
      for (const auto& [source, name] : caches) {
        const std::string place = all + "/" + name;
        if (::mkdir(place.c_str(), 0755) != 0 || !bindDescriptor(source, place)) return kStageCache;
      }
    }
  }
  for (const auto& [source, name] : {std::pair<const Descriptor&, const char*>{private_tmp, "/tmp"},
                                     std::pair<const Descriptor&, const char*>{private_var_tmp, "/var/tmp"}}) {
    const std::string target = root + name;
    if (source ? !bindDescriptor(source, target)
               : ::mount("tmpfs", target.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") != 0) {
      return kStagePrivateDirectory;
    }
  }
  if (!makeRuntimeDirectory(root, resolver, resolver_text)) return kStageRuntimeDirectory;
  for (const char* directory : {"/proc", "/dev"}) {
    if (::mount(directory, (root + directory).c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) return kStageDevices;
  }
  // The host's terminals and shared-memory objects of this account are not the
  // step's business, and message queues outlive the step that made them.
  if (isDirectory("/dev/pts") && ::mount("devpts", (root + "/dev/pts").c_str(), "devpts", MS_NOSUID | MS_NOEXEC,
                                         "newinstance,ptmxmode=0666,mode=0620") != 0) {
    return kStageDevices;
  }
  if (isDirectory("/dev/shm") &&
      ::mount("tmpfs", (root + "/dev/shm").c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") != 0) {
    return kStageDevices;
  }
  if (isDirectory("/dev/mqueue") &&
      ::mount("tmpfs", (root + "/dev/mqueue").c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY,
              "mode=0700,size=64k") != 0) {
    return kStageDevices;
  }

  // The new root takes the place of the host's, which is then gone from this
  // namespace: with "." for both, the old one lies on top of the new one until
  // it is detached (pivot_root(2)).
  if (::chdir(root.c_str()) != 0 || ::syscall(SYS_pivot_root, ".", ".") != 0 || ::umount2(".", MNT_DETACH) != 0 ||
      ::chdir("/") != 0) {
    return kStageRoot;
  }
  return kStageNone;
}

// Brings the "lo" interface of the calling process's network namespace up. A
// new one starts with loopback down, which would make 127.0.0.1 and ::1
// unreachable for a step's own test servers.
bool bringUpLoopback() {
  const Descriptor fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
  if (!fd) return false;
  ifreq request{};
  std::strncpy(request.ifr_name, "lo", IFNAMSIZ - 1);
  if (::ioctl(fd.get(), SIOCGIFFLAGS, &request) != 0) return false;
  request.ifr_flags |= IFF_UP | IFF_RUNNING;
  return ::ioctl(fd.get(), SIOCSIFFLAGS, &request) == 0;
}

// Keeps the step from signalling processes outside itself -- the runner and the
// daemon run under the same account -- and from reaching abstract Unix sockets
// when it shares the host's network. Needs Landlock with scoping (Linux 6.12);
// on an older kernel a PID namespace gives the first of the two.
void restrictScope() {
  struct {
    std::uint64_t access_fs;
    std::uint64_t access_net;
    std::uint64_t scoped;
  } attributes{0, 0, 0x3 /* abstract Unix sockets, signals */};
  constexpr long kCreateRuleset = 444;  // the same number on every architecture
  constexpr long kRestrictSelf = 446;
  const Descriptor ruleset(static_cast<int>(::syscall(kCreateRuleset, &attributes, sizeof(attributes), 0U)));
  if (ruleset) static_cast<void>(::syscall(kRestrictSelf, ruleset.get(), 0U));
}

// The step's own, inner namespaces. Creating the mount namespace together with
// a new user namespace is what locks every mount arranged above. The network
// namespace is created here too, so the step owns it and can bind any port.
int enterStepNamespaces(bool allow_network, bool& loopback) {
  int flags = CLONE_NEWUSER | CLONE_NEWNS;
  if (!allow_network) flags |= CLONE_NEWNET;
  // System V and POSIX message objects would outlive the step. A unit written
  // for an earlier release does not allow this namespace; do without it there.
  if (::unshare(flags | CLONE_NEWIPC) != 0 && ((errno != EPERM && errno != EINVAL) || ::unshare(flags) != 0)) {
    return kStageStepNamespaces;
  }
  if (!mapRoot(0, 0)) return kStageStepIdMap;
  loopback = allow_network || bringUpLoopback();
  restrictScope();
  // A session keyring of its own, instead of the runner's.
  static_cast<void>(::syscall(SYS_keyctl, 1L /* KEYCTL_JOIN_SESSION_KEYRING */, nullptr));
  return kStageNone;
}

// Which mount a path is on, or -1. The sandbox's own directories are on the one
// at "/"; whatever is shown of the host is on another, also when both are on
// the same disk.
int mountOf(const char* path) {
  const Descriptor at(::open(path, O_PATH | O_CLOEXEC));
  if (!at) return -1;
  std::ifstream info("/proc/self/fdinfo/" + std::to_string(at.get()));
  for (std::string name; info >> name;) {
    if (int id = -1; name == "mnt_id:" && info >> id) return id;
  }
  return -1;
}

// For probeCiStepIsolation, in place of the step: whether what was arranged is
// in effect and stays so. Exit status 0 when it is.
[[noreturn]] void verifySandbox(const CiStepSandbox& sandbox, bool pid_namespace) {
  if (::getuid() != 0) ::_exit(2);
  if (!sandbox.workspace.empty() && ::access(kCiSandboxRoot, R_OK | W_OK | X_OK) != 0) ::_exit(3);
  const int own = mountOf("/");
  struct statvfs options {};
  if (own < 0 || ::statvfs("/", &options) != 0 || (options.f_flag & ST_RDONLY) == 0) ::_exit(4);
  for (const auto& path : sandbox.hidden) {
    // Absent, or a directory made only for something `visible` names in it.
    struct stat info {};
    const auto real = resolvePath(path);
    if (path.empty() || isOwnDirectory(real) || ::stat(real.c_str(), &info) != 0) continue;
    if (!S_ISDIR(info.st_mode) || mountOf(real.c_str()) != own) ::_exit(4);
  }
  for (const char* path : kHostSoftware) {
    if (::statvfs(path, &options) == 0 && (options.f_flag & ST_RDONLY) == 0) ::_exit(4);
  }
  if (::umount2("/run", MNT_DETACH) == 0) ::_exit(5);
  if (pid_namespace) {
    char target[32] = {};
    const ssize_t length = ::readlink("/proc/self", target, sizeof(target) - 1);
    if (length <= 0 || pidOf(target) != ::getpid()) ::_exit(6);
  }
  ::_exit(0);
}

// --- supervision ----------------------------------------------------------------

struct ProcessEntry {
  pid_t pid = 0;
  pid_t parent = 0;
  bool zombie = false;
};

std::optional<ProcessEntry> readProcess(pid_t pid) {
  const std::string path = "/proc/" + std::to_string(pid) + "/stat";
  const Descriptor fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd) return std::nullopt;
  char text[1024];
  const ssize_t length = ::read(fd.get(), text, sizeof(text) - 1);
  if (length <= 0) return std::nullopt;
  text[length] = '\0';
  // The second field is the command name in parentheses, which may itself
  // contain any character, parentheses included.
  const char* after = std::strrchr(text, ')');
  if (after == nullptr || after[1] != ' ') return std::nullopt;
  const char state = after[2];
  ProcessEntry entry;
  entry.pid = pid;
  entry.zombie = state == 'Z' || state == 'X';
  entry.parent = static_cast<pid_t>(std::strtol(after + 3, nullptr, 10));
  return entry;
}

std::vector<ProcessEntry> listProcesses() {
  std::vector<ProcessEntry> entries;
  DIR* directory = ::opendir("/proc");
  if (directory == nullptr) return entries;
  while (const dirent* name = ::readdir(directory)) {
    const auto pid = pidOf(name->d_name);
    if (!pid) continue;
    if (const auto entry = readProcess(*pid)) entries.push_back(*entry);
  }
  ::closedir(directory);
  return entries;
}

// The supervisor of one step: the parent of its main process and the reaper of
// every process the step orphans -- as the first process of the step's PID
// namespace, or as a child subreaper where there is none -- so no descendant
// can leave its reach by detaching.
class Supervisor {
 public:
  Supervisor(bool pid_namespace, int report_fd, int control_fd)
      : pid_namespace_(pid_namespace), report_fd_(report_fd), control_fd_(control_fd) {}

  [[noreturn]] void run(pid_t main) {
    sigset_t child;
    sigemptyset(&child);
    sigaddset(&child, SIGCHLD);
    const int signals = ::signalfd(-1, &child, SFD_CLOEXEC | SFD_NONBLOCK);
    bool main_ended = false;
    bool ending = false;
    StepReport report;
    for (;;) {
      bool none_left = false;
      for (;;) {
        int status = 0;
        const pid_t reaped = ::waitpid(-1, &status, WNOHANG);
        if (reaped < 0 && errno == EINTR) continue;
        if (reaped == 0) break;
        if (reaped < 0) {  // ECHILD: no child, hence no descendant
          none_left = true;
          break;
        }
        if (reaped != main) continue;
        main_ended = true;
        report.status = status;
        // Tell the runner at once: it decides how long the rest may go on.
        report.kind = 'E';
        sendReport(report_fd_, report);
      }
      if (none_left) {
        report.kind = 'D';
        sendReport(report_fd_, report);
        ::_exit(0);
      }
      if (ending) {
        endAll();
      }
      pollfd events[2] = {{control_fd_, POLLIN, 0}, {signals, POLLIN, 0}};
      // While ending, look again soon: a process may have forked just before it
      // was killed. The runner's copy of the control pipe closes when it wants
      // the step ended, or when the runner itself is gone.
      static_cast<void>(::poll(ending ? events + 1 : events, ending ? 1 : 2, ending ? 10 : 1000));
      signalfd_siginfo ignored;
      while (::read(signals, &ignored, sizeof(ignored)) > 0) {
      }
      if (!ending && (events[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        ending = true;
        if (main_ended) report.left = countLeft();
      }
    }
  }

 private:
  std::vector<pid_t> descendants() const {
    const auto all = listProcesses();
    std::set<pid_t> known{::getpid()};
    std::vector<pid_t> found;
    for (bool grew = true; grew;) {
      grew = false;
      for (const auto& entry : all) {
        if (known.count(entry.parent) == 0 || !known.insert(entry.pid).second) continue;
        grew = true;
        if (!entry.zombie) found.push_back(entry.pid);
      }
    }
    return found;
  }

  unsigned countLeft() const { return static_cast<unsigned>(descendants().size()); }

  void endAll() const {
    if (pid_namespace_) {
      ::kill(-1, SIGKILL);  // every process of the namespace but this one
      return;
    }
    for (const pid_t pid : descendants()) ::kill(pid, SIGKILL);
  }

  bool pid_namespace_;
  int report_fd_;
  int control_fd_;
};

// Everything the runner's child does: namespaces, mounts, the step, and its
// supervision. Never returns.
[[noreturn]] void superviseStep(const CiStepCommand& command, char* const* argv, char** env, bool verify_only,
                                int output, int report_fd, int control_fd) {
  // Of the runner's descriptors keep only these three, at fixed places: the
  // others (locks, sockets, the read end of this step's output) must not stay
  // open for as long as the step runs.
  constexpr int kFirst = STDERR_FILENO + 1;
  int kept[] = {report_fd, control_fd, output};
  for (int& fd : kept) {
    if (fd >= 0) fd = ::fcntl(fd, F_DUPFD_CLOEXEC, kFirst + 3);
  }
  for (int index = 0; index < 3; ++index) {
    if (kept[index] >= 0) ::dup3(kept[index], kFirst + index, O_CLOEXEC);
    else ::close(kFirst + index);
  }
  report_fd = kFirst;
  control_fd = kFirst + 1;
  output = kFirst + 2;
  closeDescriptorsFrom(kFirst + 3);
  // A stop aimed at the runner's process group must not take the supervisor
  // down before the step; the runner decides when a step ends.
  sigset_t all;
  sigfillset(&all);
  ::sigprocmask(SIG_SETMASK, &all, nullptr);
  ::signal(SIGCHLD, SIG_DFL);
  ::setpgid(0, 0);
  const bool sandboxed = command.sandbox.has_value();
  const bool pid_namespace = sandboxed && command.isolation.pid_namespace;
  if (sandboxed) {
    const uid_t uid = ::getuid();
    const gid_t gid = ::getgid();
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNS | (pid_namespace ? CLONE_NEWPID : 0)) != 0) {
      failStart(report_fd, kStageNamespaces, errno);
    }
    if (!mapRoot(uid, gid)) failStart(report_fd, kStageIdMap, errno);
    if (const int stage = arrangeMounts(*command.sandbox, uid, gid); stage != kStageNone) failStart(report_fd, stage, errno);
  }
  if (pid_namespace) {
    const pid_t init = ::fork();
    if (init < 0) failStart(report_fd, kStagePidInit, errno);
    if (init != 0) {
      closeDescriptorsFrom(0);
      ::_exit(exitCodeOf(waitFor(init)));
    }
    // The namespace ends with its first process, and that with its parent.
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr) != 0) {
      failStart(report_fd, kStageProc, errno);
    }
  } else if (::prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) {
    failStart(report_fd, kStageFork, errno);
  }
  const pid_t main = ::fork();
  if (main < 0) failStart(report_fd, kStageFork, errno);
  if (main == 0) {
    bool loopback = false;
    if (sandboxed) {
      const int stage = enterStepNamespaces(command.sandbox->allow_network, loopback);
      if (stage != kStageNone) failStart(report_fd, stage, errno);
    }
    if (verify_only) {
      StepReport started;
      started.kind = 'S';
      started.loopback = loopback ? 1 : 0;
      started.main = ::getpid();
      sendReport(report_fd, started);
      verifySandbox(*command.sandbox, pid_namespace);
    }
    becomeStep(command, argv, env, output, report_fd, loopback);
  }
  // Keep only the two pipes to the runner; above all not the step's output,
  // whose end the runner waits for.
  for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, output}) ::close(fd);
  Supervisor(pid_namespace, report_fd, control_fd).run(main);
}

// The user namespace of `pid`, open so its identity cannot be reused.
Descriptor openUserNamespace(pid_t pid) {
  return Descriptor(::open(("/proc/" + std::to_string(pid) + "/ns/user").c_str(), O_RDONLY | O_CLOEXEC));
}

bool sameFile(int a, int b) {
  struct stat first {}, second {};
  return ::fstat(a, &first) == 0 && ::fstat(b, &second) == 0 && first.st_dev == second.st_dev &&
         first.st_ino == second.st_ino;
}

// The processes in the user namespace `root` or one below it. No process can
// leave its user namespace for an outer one, so this finds whatever is left of
// a step even after it ended its own supervisor.
std::vector<pid_t> processesInNamespace(int root) {
  constexpr unsigned long kGetParent = 0xb702;  // NS_GET_PARENT
  std::vector<pid_t> found;
  for (const auto& entry : listProcesses()) {
    if (entry.zombie) continue;
    Descriptor current = openUserNamespace(entry.pid);
    for (int depth = 0; current && depth < 34; ++depth) {
      if (sameFile(current.get(), root)) {
        found.push_back(entry.pid);
        break;
      }
      current.reset(::ioctl(current.get(), kGetParent));
    }
  }
  return found;
}

// The runner's side of a supervised step.
class StepTree {
 public:
  bool start(const CiStepCommand& command, bool verify_only, char* const* argv, char** env, int output,
             CiStepOutcome& outcome) {
    Pipe report, control;
    const auto failed = [&outcome](const char* what) {
      outcome.spawn_failed = true;
      outcome.spawn_detail = std::string(what) + ": " + std::strerror(errno);
      return false;
    };
    if (!report.open() || !control.open()) return failed("creating the step's control pipes");
    pid_namespace_ = command.sandbox.has_value() && command.isolation.pid_namespace;
    supervisor_ = ::fork();
    if (supervisor_ < 0) return failed("forking the step");
    if (supervisor_ == 0) {
      report.read.reset();
      control.write.reset();
      superviseStep(command, argv, env, verify_only, output, report.write.get(), control.read.get());
    }
    report.write.reset();
    control.read.reset();
    report_ = std::move(report.read);
    control_ = std::move(control.write);
    StepReport first;
    const bool reported = readAll(report_.get(), &first, sizeof(first));
    if (!reported || first.kind != 'S') {
      ::kill(supervisor_, SIGKILL);
      waitFor(supervisor_);
      outcome.spawn_failed = true;
      outcome.spawn_detail = reported ? stageName(first.stage) : "the step's setup process exited before reporting";
      if (reported && first.error != 0) outcome.spawn_detail += std::string(": ") + std::strerror(first.error);
      return false;
    }
    outcome.loopback = first.loopback != 0;
    if (!command.sandbox) main_ = first.main;
    else if (!pid_namespace_) namespace_ = openUserNamespace(supervisor_);
    ::fcntl(report_.get(), F_SETFL, O_NONBLOCK);
    return true;
  }

  int events() const { return report_.get(); }
  std::chrono::milliseconds pollInterval() const { return std::chrono::milliseconds(200); }

  // Reads what the supervisor has reported since the last call.
  void service() {
    StepReport report;
    for (;;) {
      const ssize_t received = ::read(report_.get(), &report, sizeof(report));
      if (received < 0 && errno == EINTR) continue;
      if (received < 0) return;  // EAGAIN
      if (received != static_cast<ssize_t>(sizeof(report))) {
        // The supervisor is gone without a final word: something killed it.
        if (!main_ended_) status_ = SIGKILL;
        main_ended_ = finished_ = true;
        return;
      }
      main_ended_ = true;
      status_ = report.status;
      if (report.kind == 'D') {
        left_ = report.left;
        finished_ = supervised_ = true;
        return;
      }
    }
  }

  bool mainEnded() const { return main_ended_; }
  bool finished() const { return finished_; }
  int status() const { return status_; }
  unsigned left() const { return left_; }

  void end() { control_.reset(); }

  // Waits for the supervisor and makes sure nothing of the step remains.
  // Returns false when some process could not be ended.
  bool finish() {
    if (!finished_) ::kill(supervisor_, SIGKILL);
    waitFor(supervisor_);
    if (pid_namespace_) return true;  // the kernel ended it with its first process
    if (!namespace_) {
      // On the host only the supervisor can follow what the step started; if
      // it was killed, the step's own session is what can still be ended.
      if (supervised_) return true;
      ::kill(-main_, SIGKILL);
      return false;
    }
    const auto deadline = Clock::now() + kEndLimit;
    for (bool first = true;; first = false) {
      const auto remaining = processesInNamespace(namespace_.get());
      if (first) left_ += static_cast<unsigned>(remaining.size());
      if (remaining.empty()) return true;
      if (Clock::now() >= deadline) return false;
      for (const pid_t pid : remaining) ::kill(pid, SIGKILL);
      ::usleep(5000);
    }
  }

 private:
  pid_t supervisor_ = -1;
  pid_t main_ = -1;
  bool pid_namespace_ = false;
  bool supervised_ = false;  // the supervisor itself reported that nothing is left
  Descriptor report_;
  Descriptor control_;
  Descriptor namespace_;
  bool main_ended_ = false;
  bool finished_ = false;
  int status_ = 0;
  unsigned left_ = 0;
};

#else

// macOS and other hosts without the Linux sandbox. There is no child subreaper
// here, so the runner follows the step's processes itself.
class StepTree {
 public:
  bool start(const CiStepCommand& command, bool, char* const* argv, char** env, int output, CiStepOutcome& outcome) {
    Pipe report;
    const auto failed = [&outcome](const char* what) {
      outcome.spawn_failed = true;
      outcome.spawn_detail = std::string(what) + ": " + std::strerror(errno);
      return false;
    };
    if (!report.open()) return failed("creating the step's control pipe");
    main_ = ::fork();
    if (main_ < 0) return failed("forking the step");
    if (main_ == 0) becomeStep(command, argv, env, output, report.write.get(), false);
    report.write.reset();
#if defined(__APPLE__)
    events_.reset(::kqueue());
    if (events_) ::fcntl(events_.get(), F_SETFD, FD_CLOEXEC);
    if (const auto identity = identityOf(main_)) follow(main_, *identity);
#endif
    StepReport first;
    const bool reported = readAll(report.read.get(), &first, sizeof(first));
    if (!reported || first.kind != 'S') {
      ::kill(main_, SIGKILL);
      waitFor(main_);
      outcome.spawn_failed = true;
      outcome.spawn_detail = reported ? stageName(first.stage) : "the step's setup process exited before reporting";
      if (reported && first.error != 0) outcome.spawn_detail += std::string(": ") + std::strerror(first.error);
      return false;
    }
    return true;
  }

  int events() const { return events_.get(); }
  std::chrono::milliseconds pollInterval() const {
    return std::chrono::milliseconds(ending_ ? 10 : main_ended_ || scan_due_ ? 20 : 100);
  }

  void service() {
#if defined(__APPLE__)
    // A process of the step forked: look for the child at once, while whoever
    // started it is still there. A build forks thousands of times, so scanning
    // is limited to a small share of the time.
    struct kevent changes[16];
    const timespec now{0, 0};
    while (events_ && ::kevent(events_.get(), nullptr, 0, changes, 16, &now) > 0) scan_due_ = true;
#endif
    if (!main_ended_) {
      int status = 0;
      const pid_t reaped = ::waitpid(main_, &status, WNOHANG);
      if (reaped == main_ || (reaped < 0 && errno == ECHILD)) {
        // One more look before the main process's children lose it as a parent
        // in the process table; they keep it as their recorded origin.
        main_ended_ = true;
        status_ = status;
        scan_due_ = true;
      }
    }
    if (scan_due_ || ending_ || main_ended_ || Clock::now() >= next_scan_) scan();
    if (!main_ended_) return;
    if (living_.empty()) {
      finished_ = true;
      return;
    }
    if (!ending_) return;
    if (left_ == 0 && !ended_early_) left_ = static_cast<unsigned>(living_.size());
    for (const pid_t pid : living_) ::kill(pid, SIGKILL);
  }

  bool mainEnded() const { return main_ended_; }
  bool finished() const { return finished_; }
  int status() const { return status_; }
  unsigned left() const { return left_; }

  void end() {
    ending_ = true;
    if (main_ended_) return;
    ended_early_ = true;
    scan();
    for (const pid_t pid : living_) ::kill(pid, SIGKILL);
    ::kill(-main_, SIGKILL);
    ::kill(main_, SIGKILL);
  }

  bool finish() {
    if (!main_ended_) {
      ::kill(-main_, SIGKILL);
      ::kill(main_, SIGKILL);
      status_ = waitFor(main_);
      main_ended_ = true;
    }
    return finished_;
  }

 private:
#if defined(__APPLE__)
  // A process's unique id and that of the process that started it. Unlike a
  // parent process id, the origin stays what it was when that parent exits.
  struct Identity {
    std::uint8_t executable[16];
    std::uint64_t id;
    std::uint64_t origin;
    std::int32_t version;
    std::int32_t origin_version;
    std::uint64_t reserved[2];
  };
  static std::optional<Identity> identityOf(pid_t pid) {
    constexpr int kUniqueIdentifierInfo = 17;  // PROC_PIDUNIQIDENTIFIERINFO
    Identity identity{};
    if (::proc_pidinfo(pid, kUniqueIdentifierInfo, 0, &identity, sizeof(identity)) != static_cast<int>(sizeof(identity))) {
      return std::nullopt;
    }
    return identity;
  }

  void follow(pid_t pid, const Identity& identity) {
    if (!family_.insert(identity.id).second || !events_) return;
    struct kevent change;
    EV_SET(&change, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_CLEAR, NOTE_FORK | NOTE_EXIT, 0, nullptr);
    static_cast<void>(::kevent(events_.get(), &change, 1, nullptr, 0, nullptr));
  }

  // Collects the step's living processes: those descended from its main
  // process, and those still in its session.
  void scan() {
    const auto started = Clock::now();
    if (!ending_ && !main_ended_ && started < quiet_until_) return;  // stays due
    scan_due_ = false;
    std::vector<pid_t> pids(static_cast<std::size_t>(std::max(::proc_listallpids(nullptr, 0), 0)) + 64);
    const int count = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    pids.resize(static_cast<std::size_t>(std::max(count, 0)));
    std::vector<std::pair<pid_t, Identity>> all;
    all.reserve(pids.size());
    for (const pid_t pid : pids) {
      if (pid <= 0 || pid == ::getpid()) continue;
      if (const auto identity = identityOf(pid)) all.emplace_back(pid, *identity);
    }
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.id < b.second.id; });
    living_.clear();
    // Ids only grow, so one pass in their order sees every parent first.
    for (const auto& [pid, identity] : all) {
      const bool descended = family_.count(identity.id) != 0 || family_.count(identity.origin) != 0;
      if (!descended && ::getsid(pid) != main_) continue;
      follow(pid, identity);
      if (pid != main_ && !isZombie(pid)) living_.push_back(pid);
    }
    const auto finished = Clock::now();
    quiet_until_ = finished + 9 * (finished - started);
    next_scan_ = finished + std::chrono::seconds(1);
  }

  static bool isZombie(pid_t pid) {
    proc_bsdinfo info{};
    return ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != static_cast<int>(sizeof(info)) ||
           info.pbi_status == SZOMB;
  }

  std::set<std::uint64_t> family_;
  Clock::time_point quiet_until_{};
#else
  // Without a way to follow processes, the step's process group is all there is.
  void scan() {
    living_.clear();
    if (main_ended_ && ::kill(-main_, 0) == 0) living_.push_back(-main_);
    next_scan_ = Clock::now() + std::chrono::seconds(1);
  }
#endif

  pid_t main_ = -1;
  Descriptor events_;
  std::vector<pid_t> living_;
  Clock::time_point next_scan_{};
  bool scan_due_ = true;
  bool main_ended_ = false;
  bool ending_ = false;
  bool ended_early_ = false;
  bool finished_ = false;
  int status_ = 0;
  unsigned left_ = 0;
};

#endif

}  // namespace

std::filesystem::path ciPrivateDirectory(const std::filesystem::path& file) {
  const auto parent = file.parent_path();
  const bool of_the_system = std::distance(parent.begin(), parent.end()) <= 2 || *std::next(parent.begin()) == "usr" ||
                             parent == "/var/lib" || parent == "/var/cache";
  return of_the_system ? file : parent;
}

CiStepIsolation probeCiStepIsolation(const CiStepSandbox& sandbox) {
  CiStepIsolation isolation;
#if defined(__linux__)
  CiStepCommand command;
  command.sandbox = sandbox;
  // A PID namespace needs a /proc of its own, which a service under systemd
  // hardening may not mount: the step would then see the service's /proc, whose
  // process ids mean nothing inside, and ps, pgrep or bubblewrap would fail.
  // Such a host runs steps without one.
  for (const bool pid_namespace : {true, false}) {
    command.isolation.pid_namespace = pid_namespace;
    StepTree tree;
    CiStepOutcome outcome;
    if (!tree.start(command, true, nullptr, nullptr, -1, outcome)) {
      isolation.failure = outcome.spawn_detail;
      continue;
    }
    const auto deadline = Clock::now() + kEndLimit;
    while (!tree.finished() && Clock::now() < deadline) {
      pollfd event{tree.events(), POLLIN, 0};
      static_cast<void>(::poll(&event, 1, 200));
      tree.service();
    }
    const bool verified = tree.finished() && tree.status() == 0;
    static_cast<void>(tree.finish());
    if (!verified) {
      isolation.failure = "the sandbox did not take effect (check " + std::to_string(exitCodeOf(tree.status())) + ")";
      continue;
    }
    isolation.sandbox = true;
    isolation.pid_namespace = pid_namespace;
    isolation.loopback = outcome.loopback;
    isolation.failure.clear();
    return isolation;
  }
#else
  static_cast<void>(sandbox);
  isolation.failure = "this is not a Linux host";
#endif
  return isolation;
}

CiStepOutcome runCiStep(const CiStepCommand& command, const std::function<void(std::string_view)>& output,
                        const CiStepHooks& hooks) {
  CiStepOutcome outcome;
  Pipe stream;
  if (command.argv.empty() || !stream.open()) {
    outcome.spawn_failed = true;
    outcome.spawn_detail = command.argv.empty() ? "the step has no command"
                                                : std::string("creating the output pipe: ") + std::strerror(errno);
    return outcome;
  }
  std::vector<char*> argv, env;
  for (const std::string& argument : command.argv) argv.push_back(const_cast<char*>(argument.c_str()));
  argv.push_back(nullptr);
  for (const std::string& assignment : command.env) env.push_back(const_cast<char*>(assignment.c_str()));
  env.push_back(nullptr);

  StepTree tree;
  if (!tree.start(command, false, argv.data(), env.data(), stream.write.get(), outcome)) return outcome;
  stream.write.reset();
  ::fcntl(stream.read.get(), F_SETFL, O_NONBLOCK);

  std::size_t written = 0;
  std::array<char, 65536> buffer;
  // Takes what the pipe holds, up to `limit` bytes so a flood of output cannot
  // keep the clock from being looked at.
  const auto readOutput = [&](std::size_t limit) {
    while (stream.read && limit != 0) {
      const ssize_t received = ::read(stream.read.get(), buffer.data(), std::min(buffer.size(), limit));
      if (received < 0 && errno == EINTR) continue;
      if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      if (received <= 0) {
        stream.read.reset();  // nobody holds the output any more
        return;
      }
      const auto size = static_cast<std::size_t>(received);
      limit -= size;
      const std::size_t take = std::min(size, command.max_log_bytes - written);
      if (take != 0) output(std::string_view(buffer.data(), take));
      written += take;
      if (take < size) outcome.truncated = true;
    }
  };

  const auto deadline = Clock::now() + std::chrono::seconds(command.timeout_seconds);
  auto last_hook = Clock::now();
  std::optional<Clock::time_point> grace_end;
  bool background_output = false;  // the output is still open after the main process
  std::optional<Clock::time_point> give_up;
  const auto end = [&]() {
    tree.end();
    give_up = Clock::now() + kEndLimit;
  };
  const auto step = [&]() {
    const auto now = Clock::now();
    if (!give_up && !tree.mainEnded()) {
      if (now >= deadline) {
        outcome.timed_out = true;
        end();
      } else if (now - last_hook >= std::chrono::seconds(1)) {
        last_hook = now;
        if (hooks.heartbeat) hooks.heartbeat();
        if (hooks.cancel_requested && hooks.cancel_requested()) {
          outcome.cancelled = true;
          end();
        }
      }
    }
    if (!give_up && tree.mainEnded()) {
      // Give background processes a moment to finish the output, but only those
      // that still hold it.
      if (!grace_end) {
        // The main process no longer holds the output: once what it wrote is
        // read, the pipe is still open only if a background process has it.
        readOutput(1u << 20);
        background_output = static_cast<bool>(stream.read);
        grace_end = background_output ? now + kCiStepOutputGrace : now;
      }
      // Whoever wrote the last of it is most likely ending: a process closes its
      // output a moment before it is gone, and was then not left running.
      if (background_output && !stream.read) {
        background_output = false;
        grace_end = std::min(*grace_end, now + kLastWriterGrace);
      }
      if (now >= *grace_end) end();
    }
    if (hooks.tick) hooks.tick();
    pollfd events[2] = {{stream.read.get(), POLLIN, 0}, {tree.events(), POLLIN, 0}};  // a negative fd is ignored
    static_cast<void>(::poll(events, 2, static_cast<int>(tree.pollInterval().count())));
    readOutput(1u << 20);
    tree.service();
  };
  try {
    while (!tree.finished() && !(give_up && Clock::now() >= *give_up)) step();
  } catch (...) {
    // A hook failed. The step must not go on with nobody watching it.
    tree.end();
    for (const auto limit = Clock::now() + kEndLimit; !tree.finished() && Clock::now() < limit; tree.service()) {
      pollfd event{tree.events(), POLLIN, 0};
      static_cast<void>(::poll(&event, 1, static_cast<int>(tree.pollInterval().count())));
    }
    static_cast<void>(tree.finish());
    throw;
  }
  outcome.survivors = !tree.finish();
  // Everything that could write is gone: what the pipe still holds is the rest.
  readOutput(16u << 20);
  outcome.left_running = tree.left();
  outcome.exit_code = outcome.timed_out || outcome.cancelled ? -1 : exitCodeOf(tree.status());
  return outcome;
}

bool removeCiTree(const std::filesystem::path& directory) {
  std::error_code error;
  if (!std::filesystem::exists(std::filesystem::symlink_status(directory, error))) return true;
  std::filesystem::remove_all(directory, error);
  if (!error) return true;
  // A step may leave directories it cannot write itself (a Go module cache
  // does): the owner may still add the permission and remove them.
  std::error_code walk_error;
  std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::add,
                               walk_error);
  for (std::filesystem::recursive_directory_iterator entry(
           directory, std::filesystem::directory_options::skip_permission_denied, walk_error), end;
       !walk_error && entry != end; entry.increment(walk_error)) {
    std::error_code ignored;
    if (entry->is_symlink(ignored) || !entry->is_directory(ignored)) continue;
    std::filesystem::permissions(entry->path(), std::filesystem::perms::owner_all, std::filesystem::perm_options::add,
                                 ignored);
  }
  error.clear();
  std::filesystem::remove_all(directory, error);
  return !error;
}

}  // namespace ckgit
