// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_runner.hpp"
#include "ckgit/macos_native.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#endif

#include "ckgit/archive.hpp"
#include "ckgit/ci_dependency_commit.hpp"
#include "ckgit/ci_rerun.hpp"
#include "ckgit/ci_results.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/validation.hpp"

extern char** environ;

namespace ckgit {
namespace {

// When the Linux sandbox is active, the per-run scratch tree is bind-mounted
// here, so every step runs under one fixed path no matter where the scratch
// physically lives (a workstation temp dir, a Pi's build root, a CI prefix).
// A build and everything it renders — a checkout at /mnt/src, a tool's TMPDIR
// at /mnt/tmp, a sister at /mnt/<name> — then look identical on every run,
// which keeps generated output such as documentation screenshots reproducible
// without pinning the physical scratch location or its length. /mnt is the
// FHS temporary-mount directory and always exists on the target.
const std::filesystem::path kSandboxRoot = "/mnt";

// D6/WP3: what enterSandbox exposes and hides inside a step's mount
// namespace, beyond the scratch-at-kSandboxRoot bind it always does. Computed
// once per run (not per step, though it is applied fresh in every step's own
// namespace), so a step cannot see or write the CI spool, other projects'
// releases, Pages, other projects' caches, or the bare repositories directly
// — the point of D6: with only the scratch bind, none of that was actually
// true, since a step could still reach every one of those by absolute path.
struct SandboxMounts {
  // Real host path -> path relative to the scratch root where enterSandbox
  // must bind it before the scratch itself is bound to kSandboxRoot, so a
  // persistent cache still appears at the same fixed path
  // (kSandboxRoot/.cache/<name>) on every run regardless of where it
  // physically lives. Only persistent (cache_root-backed) caches need an
  // entry here: an ephemeral cache already lives inside the scratch tree and
  // is carried across by the scratch bind alone.
  std::vector<std::pair<std::filesystem::path, std::filesystem::path>> cache_binds;
  // Absolute host paths to cover with an empty, private tmpfs after the
  // scratch (and cache) binds are established. Order does not matter to the
  // caller; enterSandbox covers the longest paths first so a root nested
  // beneath another configured root is masked before its parent, and a path
  // that does not exist is silently skipped.
  std::vector<std::filesystem::path> hide;
};

std::uint64_t nowEpoch() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

std::string branchOf(const std::string& ref) {
  const std::string prefix = "refs/heads/";
  return ref.rfind(prefix, 0) == 0 ? ref.substr(prefix.size()) : ref;
}

// The repository's default branch, taken from its HEAD symbolic ref (e.g.
// "main"). std::nullopt when HEAD does not name a branch (an unborn or detached
// bare HEAD), in which case the caller runs the workflow rather than guessing.
std::optional<std::string> defaultBranch(const std::filesystem::path& repository) {
  ProcessOptions options;
  options.timeout = std::chrono::seconds(20);
  options.output_limit = 4096;
  const ProcessResult result = runProcess(
      {"git", "--git-dir", repository.string(), "symbolic-ref", "--short", "HEAD"}, options);
  if (result.timed_out || result.exit_code != 0) return std::nullopt;
  std::string branch = result.output;
  while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r')) branch.pop_back();
  if (branch.empty()) return std::nullopt;
  return branch;
}

// A tag trigger pattern matches by exact name or a single trailing-'*' prefix.
bool tagMatches(const std::string& tag, const std::string& pattern) {
  if (!pattern.empty() && pattern.back() == '*') {
    const std::string prefix = pattern.substr(0, pattern.size() - 1);
    return tag.size() >= prefix.size() && tag.compare(0, prefix.size(), prefix) == 0;
  }
  return tag == pattern;
}

bool anyTagMatches(const std::string& tag, const std::vector<std::string>& patterns) {
  for (const std::string& pattern : patterns) {
    if (tagMatches(tag, pattern)) return true;
  }
  return false;
}

// Reads .ckgit/ci.yml from the commit object; std::nullopt means the commit has
// no workflow (a non-CI push), which the caller records as Skipped.
std::optional<std::string> readWorkflowBlob(const std::filesystem::path& repository,
                                            const std::string& commit) {
  ProcessOptions options;
  options.timeout = std::chrono::seconds(20);
  options.output_limit = kMaximumCiWorkflowBytes + 4096;
  const ProcessResult result = runProcess(
      {"git", "--git-dir", repository.string(), "cat-file", "-p", commit + ":.ckgit/ci.yml"}, options);
  if (result.timed_out) throw std::runtime_error("reading .ckgit/ci.yml timed out");
  if (result.exit_code != 0) return std::nullopt;  // path absent in this commit
  return result.output;
}


// Base + workflow + job + caller env, later definitions winning, as KEY=VALUE.
std::vector<std::string> buildEnv(const CiWorkflow& workflow, const CiJob& ci_job, const CiJobRequest& job,
                                  const std::vector<std::string>& extra_env, const std::filesystem::path& home,
                                  const std::filesystem::path& tmp,
                                  const std::vector<std::string>& extra_run_env) {
  std::vector<std::pair<std::string, std::string>> ordered = {
      {"PATH", "/usr/local/bin:/usr/bin:/bin"},
      {"HOME", home.string()},
      {"TMPDIR", tmp.string()},
      {"LANG", "C"},
      {"LC_ALL", "C"},
      {"CKGIT_CI", "1"},
      {"CI", "true"},
      // The commit and ref under build, so a step can stamp a reliable version
      // into the artifacts even from a depth-1 checkout or `mode: archive`.
      {"CKGIT_COMMIT", job.commit_id},
      {"CKGIT_REF", job.ref},
  };
  if (job.ref.rfind("refs/heads/", 0) == 0) ordered.emplace_back("CKGIT_BRANCH", job.ref.substr(11));
  if (job.ref.rfind("refs/tags/", 0) == 0) ordered.emplace_back("CKGIT_TAG", job.ref.substr(10));
  const auto put = [&ordered](const std::string& key, const std::string& value) {
    for (auto& entry : ordered) {
      if (entry.first == key) { entry.second = value; return; }
    }
    ordered.emplace_back(key, value);
  };
  for (const auto& [key, value] : workflow.env) put(key, value);
  for (const auto& [key, value] : ci_job.env) put(key, value);
  for (const std::string& assignment : extra_env) {
    const std::size_t equals = assignment.find('=');
    if (equals != std::string::npos) put(assignment.substr(0, equals), assignment.substr(equals + 1));
  }
  // Runner-provided paths (sisters, caches) last: a workflow cannot shadow the
  // CKGIT_SISTER_<NAME> / CKGIT_CACHE_<NAME> exports or a cache's bound vars.
  for (const std::string& assignment : extra_run_env) {
    const std::size_t equals = assignment.find('=');
    if (equals != std::string::npos) put(assignment.substr(0, equals), assignment.substr(equals + 1));
  }
  std::vector<std::string> env;
  env.reserve(ordered.size());
  for (const auto& [key, value] : ordered) env.push_back(key + "=" + value);
  return env;
}

// Which part of a step's sandbox setup failed, reported (with its errno) from
// the forked child so "could not start step" names the actual cause.
enum SandboxStage : int {
  kSandboxStageNone = 0,
  kSandboxStageUnshare,
  kSandboxStageSetgroups,
  kSandboxStageUidMap,
  kSandboxStageGidMap,
  kSandboxStagePrivateMounts,
  kSandboxStageCacheBind,
  kSandboxStageWorkspaceBind,
  kSandboxStageMask,
  kSandboxStageWorkdir,
  kSandboxStagePidInit,
};

const char* sandboxStageName(int stage) {
  switch (stage) {
    case kSandboxStageUnshare: return "creating the step namespaces";
    case kSandboxStageSetgroups: return "writing /proc/self/setgroups";
    case kSandboxStageUidMap: return "writing /proc/self/uid_map";
    case kSandboxStageGidMap: return "writing /proc/self/gid_map";
    case kSandboxStagePrivateMounts: return "making the mount namespace private";
    case kSandboxStageCacheBind: return "binding a persistent cache";
    case kSandboxStageWorkspaceBind: return "binding the workspace";
    case kSandboxStageMask: return "masking the service tree";
    case kSandboxStageWorkdir: return "entering the step's working directory";
    case kSandboxStagePidInit: return "starting the PID namespace's first process";
    default: return "sandbox setup";
  }
}

struct SandboxEntry {
  bool namespaces = false;
  bool loopback = false;
  bool pid_namespace = false;
  bool setup_failed = false;
  int failed_stage = kSandboxStageNone;
  int error = 0;
};

struct SandboxAck {
  char mode = 0;        // 'H', 'U', 'L', 'D', or 'F' (sandbox setup failed)
  pid_t inner_pid = 0;  // host PID of PID-1 inside CLONE_NEWPID, or 0
  int failed_stage = kSandboxStageNone;  // with 'F': the SandboxStage that failed
  int error = 0;                         // with 'F': errno at that stage
};

bool writeAllFd(int fd, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  std::size_t written = 0;
  while (written < size) {
    const ssize_t n = ::write(fd, bytes + written, size - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    written += static_cast<std::size_t>(n);
  }
  return true;
}

bool readAllFd(int fd, void* data, std::size_t size) {
  auto* bytes = static_cast<unsigned char*>(data);
  std::size_t total = 0;
  while (total < size) {
    const ssize_t n = ::read(fd, bytes + total, size - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    total += static_cast<std::size_t>(n);
  }
  return true;
}

#if defined(__linux__)
bool writeProcFile(const char* path, const std::string& content, bool allow_enoent = false) {
  const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return allow_enoent && errno == ENOENT;
  const bool ok = writeAllFd(fd, content.data(), content.size());
  const int write_error = errno;
  const bool closed = ::close(fd) == 0;
  if (!ok) errno = write_error;  // report the write's errno, not close()'s
  return ok && closed;
}

// Brings the "lo" interface up in the calling process's current network
// namespace. A freshly unshared (CLONE_NEWNET) namespace starts with loopback
// down, which otherwise makes 127.0.0.1/::1 unreachable even though the LAN is
// correctly denied — this is what let a step reach the network at all. Needs no
// host privilege: CLONE_NEWUSER made this process uid 0 inside the user
// namespace that owns the new network namespace, and that is what
// CAP_NET_ADMIN over "lo" is evaluated against.
bool bringUpLoopback() {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return false;
  ifreq request{};
  std::strncpy(request.ifr_name, "lo", IFNAMSIZ - 1);
  if (::ioctl(fd, SIOCGIFFLAGS, &request) != 0) {
    ::close(fd);
    return false;
  }
  request.ifr_flags |= IFF_UP | IFF_RUNNING;
  const bool up = ::ioctl(fd, SIOCSIFFLAGS, &request) == 0;
  ::close(fd);
  return up;
}

// In the freshly forked child: enter unprivileged user, mount, PID (when
// permitted), and (unless allowed) network namespaces, so the step has no
// network, cannot see the host mount table, and cannot leak detached processes
// past exit/timeout/cancel. Every required map and mount is checked; any
// failure sets setup_failed=true so the caller aborts instead of running
// unmasked while claiming isolation.
// The namespace part of a step's sandbox, before any mount: unshare the user,
// mount, PID (when permitted) and (unless allowed) network namespaces, map the
// caller to root inside, and make the mount tree private. Returns the
// SandboxStage that failed (errno still set), or kSandboxStageNone.
//
// probeUserNamespaces runs exactly this, so a host that lets an unprivileged
// user create the namespaces but then refuses the id maps or the private
// remount -- Ubuntu 24.04 with kernel.apparmor_restrict_unprivileged_userns=1,
// as on GitHub-hosted runners, denies every capability inside a new user
// namespace and so fails the uid_map write with EPERM -- is reported as having
// no usable sandbox (the service then requires ci_allow_degraded=true) rather
// than claiming isolation and failing every step at setup.
int enterStepNamespaces(bool allow_network, bool& pid_namespace, bool want_pid = true) {
  const uid_t uid = ::getuid();
  const gid_t gid = ::getgid();
  int base_flags = CLONE_NEWUSER | CLONE_NEWNS;
  if (!allow_network) base_flags |= CLONE_NEWNET;
  pid_namespace = false;
  if (!want_pid) {
    if (::unshare(base_flags) != 0) return kSandboxStageUnshare;
  } else if (::unshare(base_flags | CLONE_NEWPID) == 0) {
    pid_namespace = true;
  } else if ((errno != EPERM && errno != EINVAL) || ::unshare(base_flags) != 0) {
    return kSandboxStageUnshare;
  }
  if (!writeProcFile("/proc/self/setgroups", "deny", /*allow_enoent=*/true)) return kSandboxStageSetgroups;
  if (!writeProcFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1\n")) return kSandboxStageUidMap;
  if (!writeProcFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1\n")) return kSandboxStageGidMap;
  // Keep our mount changes from propagating back to the host namespace.
  if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) return kSandboxStagePrivateMounts;
  return kSandboxStageNone;
}

SandboxEntry enterSandbox(bool allow_network, const std::filesystem::path& bind_source,
                          const SandboxMounts& mounts, bool want_pid) {
  bool pid_namespace = false;
  const int namespace_stage = enterStepNamespaces(allow_network, pid_namespace, want_pid);
  if (namespace_stage == kSandboxStageUnshare) return {};  // no namespaces at all: host mode
  if (namespace_stage != kSandboxStageNone) {
    return {true, false, pid_namespace, true, namespace_stage, errno};
  }
  const bool loopback = allow_network || bringUpLoopback();
  if (!bind_source.empty()) {
    // Bind each persistent cache into the scratch tree at its fixed relative
    // location first, so it is carried into kSandboxRoot by the whole-scratch
    // bind right below — the same fixed path (kSandboxRoot/.cache/<name>) on
    // every run, whether or not the cache is actually persistent.
    for (const auto& [real, relative] : mounts.cache_binds) {
      const std::filesystem::path target = bind_source / relative;
      // Already created by provisionCaches in the parent; defensive here.
      std::error_code error;
      std::filesystem::create_directories(target, error);
      if (error || ::mount(real.c_str(), target.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) {
        return {true, loopback, pid_namespace, true, kSandboxStageCacheBind, error ? error.value() : errno};
      }
    }
    // Present the scratch tree at one fixed path (kSandboxRoot). The bind
    // lives only in this namespace: it never touches the host and is gone
    // when the step exits.
    if (::mount(bind_source.c_str(), kSandboxRoot.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) {
      return {true, loopback, pid_namespace, true, kSandboxStageWorkspaceBind, errno};
    }
  }
  // Cover the service tree — the state root, sibling scratch/cache trees,
  // Pages, SSH control sockets, and bare-repository root — with an empty,
  // private tmpfs (or /dev/null bind for non-directory siblings) at each real
  // absolute path, longest path first.
  std::vector<std::filesystem::path> hide = mounts.hide;
  std::sort(hide.begin(), hide.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.native().size() != b.native().size()) return a.native().size() > b.native().size();
    return a.native() < b.native();
  });
  hide.erase(std::unique(hide.begin(), hide.end()), hide.end());
  for (const std::filesystem::path& path : hide) {
    if (path.empty()) continue;
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) {
      if (errno == ENOENT || errno == ENOTDIR) continue;
      return {true, loopback, pid_namespace, true, kSandboxStageMask, errno};
    }
    if (S_ISDIR(info.st_mode)) {
      if (::mount("tmpfs", path.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0700,size=65536") != 0) {
        return {true, loopback, pid_namespace, true, kSandboxStageMask, errno};
      }
    } else if (!S_ISLNK(info.st_mode)) {
      if (::mount("/dev/null", path.c_str(), nullptr, MS_BIND, nullptr) != 0) {
        return {true, loopback, pid_namespace, true, kSandboxStageMask, errno};
      }
    }
  }
  return {true, loopback, pid_namespace, false, kSandboxStageNone, 0};
}

// Whether a step's PID namespace can have a /proc of its own. A runner service
// under systemd hardening (ck-ci-runner.service, ck-git-runner.service) may not
// mount one: the step then sees the service's /proc, whose PIDs mean nothing
// inside its PID namespace, and tools that read /proc/<pid> for their own
// children fail -- bubblewrap ("open /proc/N/ns/ns failed"), ps, pgrep. Such a
// host runs steps without a PID namespace, as before 2026-11-24, where /proc and
// the step agree. Probed once per process, in the parent, before any step forks.
bool stepPidNamespaceUsable() {
  static const bool usable = [] {
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
      bool pid_namespace = false;
      if (enterStepNamespaces(false, pid_namespace) != kSandboxStageNone || !pid_namespace) _exit(1);
      const pid_t inner = ::fork();  // the PID namespace's first process
      if (inner < 0) _exit(1);
      if (inner == 0) {
        _exit(::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr) == 0 &&
              ::getpid() == 1 && ::access("/proc/1/ns/pid", F_OK) == 0 ? 0 : 1);
      }
      int status = 0;
      while (::waitpid(inner, &status, 0) < 0 && errno == EINTR) {
      }
      _exit(WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
      std::cerr << "ck-ci-runnerd: warning: a step's PID namespace cannot mount its own /proc here; "
                   "steps run without a PID namespace\n";
    }
    return ok;
  }();
  return usable;
}

bool probeUserNamespaces(bool allow_network) {
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    bool pid_namespace = false;
    _exit(enterStepNamespaces(allow_network, pid_namespace) == kSandboxStageNone ? 0 : 1);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Whether the isolated per-step network namespace's loopback interface can be
// brought up on this host, probed directly (its own unshare + bring-up, not a
// whole run) so a systemic failure shows up once in CiSandboxReport rather
// than being discovered only when a step's own loopback traffic silently
// fails. Only meaningful when that namespace is actually created; the caller
// short-circuits this when it is not (allow_network, or namespaces_available
// is already false).
bool probeLoopback() {
  // Read the ids before unshare(CLONE_NEWUSER): inside the new, still unmapped
  // user namespace getuid()/getgid() return the overflow id 65534, and mapping
  // that fails with EPERM, so the probe would always report failure.
  const uid_t uid = ::getuid();
  const gid_t gid = ::getgid();
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) _exit(1);
    if (!writeProcFile("/proc/self/setgroups", "deny", /*allow_enoent=*/true) ||
        !writeProcFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1\n") ||
        !writeProcFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1\n")) {
      _exit(1);
    }
    _exit(bringUpLoopback() ? 0 : 1);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// D6/WP3: whether an unprivileged mount namespace here can actually create a
// tmpfs mount and have it take effect — the mechanism enterSandbox uses to
// cover the service tree. Probed generically (its own throwaway directory,
// not any real run's paths) once per run, the same way probeUserNamespaces
// checks namespace creation and probeLoopback checks loopback: a kernel or
// LSM that silently refuses this would otherwise leave every hide/cache_binds
// mount in enterSandbox a harmless no-op, and a step would see the real,
// unmasked service tree with nothing to say so.
bool probeFilesystemMask() {
  // Read the ids before unshare(CLONE_NEWUSER): inside the new, still unmapped
  // user namespace getuid()/getgid() return the overflow id 65534, and mapping
  // that fails with EPERM, so the probe would always report failure.
  const uid_t uid = ::getuid();
  const gid_t gid = ::getgid();
  char pattern[] = "/tmp/ckgit-mask-probe-XXXXXX";
  if (::mkdtemp(pattern) == nullptr) return false;
  const std::string probe_dir = pattern;
  const std::string sentinel = probe_dir + "/sentinel";
  const int sentinel_fd = ::open(sentinel.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (sentinel_fd >= 0) {
    const ssize_t written = ::write(sentinel_fd, "x", 1);
    ::close(sentinel_fd);
    (void)written;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    std::error_code error;
    std::filesystem::remove_all(probe_dir, error);
    return false;
  }
  if (pid == 0) {
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) _exit(1);
    if (!writeProcFile("/proc/self/setgroups", "deny", /*allow_enoent=*/true) ||
        !writeProcFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1\n") ||
        !writeProcFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1\n")) {
      _exit(1);
    }
    if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) _exit(1);
    if (::mount("tmpfs", probe_dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0700,size=65536") != 0) {
      _exit(1);
    }
    // The mount must actually take effect in this namespace: the sentinel
    // written into probe_dir before the fork must now be hidden.
    struct stat info {};
    _exit(::stat(sentinel.c_str(), &info) == 0 ? 1 : 0);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  // The child's mount lived only in its own (now-exited) mount namespace; the
  // parent's view of probe_dir, including the sentinel, was never touched.
  std::error_code error;
  std::filesystem::remove_all(probe_dir, error);
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// A user/mount namespace alone is not enough to promise the canonical /mnt
// workspace: some hardened Linux hosts (including GitHub-hosted runners) let
// an unprivileged user create the namespace and mount tmpfs, but reject a bind
// of the runner-owned checkout.  Probe the exact operation after the scratch
// exists, so a step can fall back to that physical scratch rather than dying
// at chdir(/mnt/src) with exit 126.  The namespace and service-tree masks stay
// active in that fallback; only the cosmetic fixed workspace path is absent.
bool probeSandboxWorkspace(const std::filesystem::path& source) {
  // Read the ids before unshare(CLONE_NEWUSER): inside the new, still unmapped
  // user namespace getuid()/getgid() return the overflow id 65534, and mapping
  // that fails with EPERM, so the probe would always report failure.
  const uid_t uid = ::getuid();
  const gid_t gid = ::getgid();
  const pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) _exit(1);
    if (!writeProcFile("/proc/self/setgroups", "deny", /*allow_enoent=*/true) ||
        !writeProcFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1\n") ||
        !writeProcFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1\n")) {
      _exit(1);
    }
    if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) _exit(1);
    if (::mount(source.c_str(), kSandboxRoot.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) _exit(1);
    struct stat info {};
    _exit(::stat((kSandboxRoot / "src").c_str(), &info) == 0 && S_ISDIR(info.st_mode) ? 0 : 1);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#else
SandboxEntry enterSandbox(bool, const std::filesystem::path&, const SandboxMounts&, bool) { return {}; }
bool stepPidNamespaceUsable() { return false; }
bool probeUserNamespaces(bool) { return false; }
bool probeLoopback() { return false; }
bool probeFilesystemMask() { return false; }
bool probeSandboxWorkspace(const std::filesystem::path&) { return false; }
#endif

void applyRlimits() {
  // Rely on the wall-clock timeout and the sandbox for the important bounds;
  // keep rlimits to what cannot break a legitimate parallel build. No core
  // dumps, and a generous single-file size cap so a step cannot fill the disk
  // with one enormous file.
  const rlimit no_core{0, 0};
  ::setrlimit(RLIMIT_CORE, &no_core);
  const rlimit file_size{static_cast<rlim_t>(4) << 30, static_cast<rlim_t>(4) << 30};
  ::setrlimit(RLIMIT_FSIZE, &file_size);
}

struct StepOutcome {
  int exit_code = 0;
  bool timed_out = false;
  bool truncated = false;
  bool spawn_failed = false;
  std::string spawn_detail;  // why the step could not start, when known
  bool cancelled = false;
  std::string error_detail;
  std::optional<CiExecutionReport> execution;
};

std::string firstLine(const std::string& text) {
  const std::size_t newline = text.find('\n');
  std::string line = newline == std::string::npos ? text : text.substr(0, newline);
  if (line.size() > kMaximumCiDetailBytes) line.resize(kMaximumCiDetailBytes);
  return line;
}

// Progress callbacks a running step reports through, polled roughly once a
// second between output reads. `heartbeat` advances the run's liveness stamp;
// `cancel_requested` returns true when an operator asked to stop the run, and
// the runner then kills the step's process group. Either may be empty.
struct StepHooks {
  std::function<void()> heartbeat;
  std::function<bool()> cancel_requested;
  std::function<void()> tick;  // every poll round (<= 200 ms): lets the sink flush output
};

// Runs one step in the sandbox, streaming its combined output to the sink (up
// to the log cap) and reporting liveness and cancellation through `hooks`.
StepOutcome executeStep(const std::vector<std::string>& argv, const std::filesystem::path& cwd,
                        const std::vector<std::string>& env, const CiExecutionOptions& options,
                        CiResultSink& sink, std::size_t step_index, const std::filesystem::path& bind_source,
                        const SandboxMounts& mounts, const StepHooks& hooks, bool use_namespaces) {
  StepOutcome outcome;
#ifdef __APPLE__
  if (options.macos_native_socket) {
    auto last_heartbeat = std::chrono::steady_clock::now();
    try {
      const auto result = runMacNative(*options.macos_native_socket, cwd.parent_path(), argv, env,
          options.timeout_seconds, options.max_log_bytes,
          [&](std::string_view bytes) { sink.appendLog(step_index, bytes); }, hooks.cancel_requested,
          [&] {
            if (hooks.tick) hooks.tick();
            if (std::chrono::steady_clock::now() - last_heartbeat >= std::chrono::seconds(1)) {
              last_heartbeat = std::chrono::steady_clock::now();
              if (hooks.heartbeat) hooks.heartbeat();
            }
          });
      outcome.exit_code = result.exit_code; outcome.cancelled = result.cancelled;
      outcome.timed_out = result.timed_out; outcome.truncated = result.truncated;
#if defined(__arm64__) || defined(__aarch64__)
      const std::string architecture = "arm64";
#else
      const std::string architecture = "x64";
#endif
      if (result.exit_code != 126)
        outcome.execution = CiExecutionReport{"macos", architecture, "seatbelt", "denied",
                                              16ull * 1024 * 1024 * 1024, 256, options.timeout_seconds};
      return outcome;
    } catch (const std::exception& error) {
      // Resource limits (e.g. 256 processes / 16 GiB RAM) and supervisor errors
      // arrive as exceptions from runMacNative. Record them as a failed step so
      // executeCiJob settles the run immediately instead of abandoning the lease.
      const std::string message = firstLine(error.what());
      sink.appendLog(step_index, "macos-native: " + message + "\n");
      outcome.exit_code = -1;
      outcome.error_detail = message;
      return outcome;
    }
  }
#endif
  const auto spawnFailed = [&outcome](const std::string& what, int error) {
    outcome.spawn_failed = true;
    outcome.spawn_detail = what + ": " + std::strerror(error);
    return outcome;
  };
  int pipe_fd[2];
  if (::pipe(pipe_fd) != 0) return spawnFailed("creating the output pipe", errno);
  int setup_fd[2];
  if (::pipe(setup_fd) != 0) {
    const int error = errno;
    ::close(pipe_fd[0]); ::close(pipe_fd[1]);
    return spawnFailed("creating the setup pipe", error);
  }
  if (::fcntl(setup_fd[0], F_SETFD, FD_CLOEXEC) != 0 ||
      ::fcntl(setup_fd[1], F_SETFD, FD_CLOEXEC) != 0) {
    const int error = errno;
    ::close(setup_fd[0]); ::close(setup_fd[1]);
    ::close(pipe_fd[0]); ::close(pipe_fd[1]);
    return spawnFailed("protecting the setup pipe", error);
  }
  const bool want_pid = use_namespaces && stepPidNamespaceUsable();  // probed before the fork
  const pid_t pid = ::fork();
  if (pid < 0) {
    const int error = errno;
    ::close(setup_fd[0]); ::close(setup_fd[1]);
    ::close(pipe_fd[0]);
    ::close(pipe_fd[1]);
    return spawnFailed("forking the step", error);
  }
  if (pid == 0) {
    ::close(setup_fd[0]);
    ::close(pipe_fd[0]);
    ::setpgid(0, 0);
    // Host mode when the run's probe found no usable namespaces: entering them
    // would only fail part-way (see enterStepNamespaces).
    const auto applied = use_namespaces ? enterSandbox(options.allow_network, bind_source, mounts, want_pid)
                                        : SandboxEntry{};
    if (applied.setup_failed) {
      const SandboxAck failed{'F', 0, applied.failed_stage, applied.error};
      static_cast<void>(writeAllFd(setup_fd[1], &failed, sizeof(failed)));
      ::close(setup_fd[1]);
      _exit(126);
    }
    applyRlimits();
    const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    ::dup2(pipe_fd[1], STDOUT_FILENO);
    ::dup2(pipe_fd[1], STDERR_FILENO);
    ::close(pipe_fd[1]);
    if (::chdir(cwd.c_str()) != 0) {
      const SandboxAck failed{'F', 0, kSandboxStageWorkdir, errno};
      static_cast<void>(writeAllFd(setup_fd[1], &failed, sizeof(failed)));
      ::close(setup_fd[1]);
      _exit(126);
    }
    std::vector<char*> raw_argv;
    for (const std::string& argument : argv) raw_argv.push_back(const_cast<char*>(argument.c_str()));
    raw_argv.push_back(nullptr);
    static std::vector<char*> raw_env;  // static: outlives the exec setup in this child
    raw_env.clear();
    for (const std::string& assignment : env) raw_env.push_back(const_cast<char*>(assignment.c_str()));
    raw_env.push_back(nullptr);
    environ = raw_env.data();
    // Dedicated, close-on-exec channel owned only by the trusted fork stub.
    // Report the actual namespace/loopback calls, not the earlier host probes.
    // Close it before untrusted code can inherit or forge a report.
    const char mode = !applied.namespaces ? 'H' : options.allow_network ? 'U' : applied.loopback ? 'L' : 'D';
#if defined(__linux__)
    if (applied.pid_namespace) {
      int go_pipe[2];
      if (::pipe(go_pipe) != 0 || ::fcntl(go_pipe[0], F_SETFD, FD_CLOEXEC) != 0 ||
          ::fcntl(go_pipe[1], F_SETFD, FD_CLOEXEC) != 0) {
        const SandboxAck failed{'F', 0, kSandboxStagePidInit, errno};
        static_cast<void>(writeAllFd(setup_fd[1], &failed, sizeof(failed)));
        ::close(setup_fd[1]);
        _exit(126);
      }
      const pid_t inner = ::fork();
      if (inner < 0) {
        const int error = errno;
        ::close(go_pipe[0]);
        ::close(go_pipe[1]);
        const SandboxAck failed{'F', 0, kSandboxStagePidInit, error};
        static_cast<void>(writeAllFd(setup_fd[1], &failed, sizeof(failed)));
        ::close(setup_fd[1]);
        _exit(126);
      }
      if (inner == 0) {
        ::close(setup_fd[1]);
        ::close(go_pipe[1]);
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        // Give the step a /proc of its own PID namespace (this is its PID 1;
        // the mount lives only in the step's private mount namespace).
        // Without it /proc still lists the host's PID namespace: ps, pgrep
        // and pkill then see host processes under host PIDs that mean
        // nothing (or something else) inside -- `pgrep -f PATTERN` even
        // matches its own command line, because its own PID in that
        // listing is not the one getpid() returns. Best effort: a kernel
        // that refuses the mount leaves the step as it ran before.
        static_cast<void>(::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr));
        char go = 0;
        while (::read(go_pipe[0], &go, 1) < 0 && errno == EINTR) {
        }
        ::close(go_pipe[0]);
        ::execvp(raw_argv[0], raw_argv.data());
        _exit(127);
      }
      ::close(go_pipe[0]);
      const SandboxAck ack{mode, inner, kSandboxStageNone, 0};
      const bool ack_written = writeAllFd(setup_fd[1], &ack, sizeof(ack));
      ::close(setup_fd[1]);
      if (!ack_written) {
        ::kill(inner, SIGKILL);
        ::close(go_pipe[1]);
        int ignored = 0;
        while (::waitpid(inner, &ignored, 0) < 0 && errno == EINTR) {
        }
        _exit(126);
      }
      // Release PID 1 inside the namespace and drop our copies of the output
      // pipe so the runner sees EOF as soon as the namespace exits.
      ::close(go_pipe[1]);
      ::close(STDOUT_FILENO);
      ::close(STDERR_FILENO);
      int inner_status = 0;
      while (::waitpid(inner, &inner_status, 0) < 0 && errno == EINTR) {
      }
      if (WIFEXITED(inner_status)) _exit(WEXITSTATUS(inner_status));
      if (WIFSIGNALED(inner_status)) _exit(128 + WTERMSIG(inner_status));
      _exit(1);
    }
#endif
    const SandboxAck ack{mode, 0, kSandboxStageNone, 0};
    const bool ack_written = writeAllFd(setup_fd[1], &ack, sizeof(ack));
    ::close(setup_fd[1]);
    if (!ack_written) _exit(126);
    ::execvp(raw_argv[0], raw_argv.data());
    _exit(127);
  }

  ::close(setup_fd[1]);
  struct SetupReadGuard {
    int fd;
    ~SetupReadGuard() { if (fd >= 0) ::close(fd); }
  } setup_read{setup_fd[0]};
  ::setpgid(pid, pid);
  ::close(pipe_fd[1]);
  SandboxAck ack{};
  const bool ack_ok = readAllFd(setup_fd[0], &ack, sizeof(ack));
  ::close(setup_fd[0]);
  setup_read.fd = -1;
  const auto killStep = [&]() {
    if (ack.inner_pid > 0) ::kill(ack.inner_pid, SIGKILL);
    ::kill(-pid, SIGKILL);
  };
  if (!ack_ok || ack.mode == 'F') {
    killStep();
    ::close(pipe_fd[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    outcome.spawn_failed = true;
    if (!ack_ok) {
      outcome.spawn_detail = "the step's setup process exited before reporting";
    } else {
      outcome.spawn_detail = sandboxStageName(ack.failed_stage);
      if (ack.error != 0) outcome.spawn_detail += std::string(": ") + std::strerror(ack.error);
    }
    return outcome;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(options.timeout_seconds);
  auto last_hook = std::chrono::steady_clock::now();
  std::size_t written = 0;
  bool killed = false;
  char buffer[8192];
  for (;;) {
    if (!killed) {
      const auto remaining = deadline - std::chrono::steady_clock::now();
      if (remaining <= std::chrono::steady_clock::duration::zero()) {
        killStep();
        killed = true;
        outcome.timed_out = true;
      }
    }
    // Roughly once a second, report liveness and honour a cancel request. A
    // cancel kills the whole step process tree (PID namespace + process group),
    // exactly as a timeout does.
    if (!killed && std::chrono::steady_clock::now() - last_hook >= std::chrono::seconds(1)) {
      last_hook = std::chrono::steady_clock::now();
      if (hooks.heartbeat) hooks.heartbeat();
      if (hooks.cancel_requested && hooks.cancel_requested()) {
        killStep();
        killed = true;
        outcome.cancelled = true;
      }
    }
    if (hooks.tick) hooks.tick();
    pollfd descriptor{pipe_fd[0], POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, 200);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ready == 0) continue;  // re-evaluate the deadline
    const ssize_t received = ::read(pipe_fd[0], buffer, sizeof(buffer));
    if (received < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (received == 0) break;  // child closed the pipe
    if (!killed) {
      if (written < options.max_log_bytes) {
        const std::size_t room = options.max_log_bytes - written;
        const std::size_t take = std::min(room, static_cast<std::size_t>(received));
        sink.appendLog(step_index, std::string_view(buffer, take));
        written += take;
        if (static_cast<std::size_t>(received) > take) outcome.truncated = true;
      } else {
        outcome.truncated = true;
      }
    }
  }
  ::close(pipe_fd[0]);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  // Unknown architectures/platforms keep an absent report rather than guessing.
#if defined(__linux__)
  const std::string platform = "linux";
#elif defined(__APPLE__)
  const std::string platform = "macos";
#else
  const std::string platform;
#endif
#if defined(__aarch64__) || defined(__arm64__)
  const std::string architecture = "arm64";
#elif defined(__x86_64__)
  const std::string architecture = "x64";
#elif defined(__i386__)
  const std::string architecture = "x86";
#else
  const std::string architecture;
#endif
  if (ack_ok && !platform.empty() && !architecture.empty() &&
      (ack.mode == 'H' || ack.mode == 'U' || ack.mode == 'L' || ack.mode == 'D')) {
    outcome.execution = CiExecutionReport{platform, architecture, ack.mode == 'H' ? "none" : "linux-namespaces",
        ack.mode == 'L' ? "loopback-only" : ack.mode == 'D' ? "denied" : "unrestricted", 0, 0, options.timeout_seconds};
  }
  if (outcome.timed_out || outcome.cancelled) {
    outcome.exit_code = -1;  // the step was killed, not exited: its code is meaningless
  } else if (WIFEXITED(status)) {
    outcome.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    outcome.exit_code = 128 + WTERMSIG(status);
  }
  return outcome;
}

// Collection runs as the broker after execution. Never let a job redirect
// an output operand (or replace src itself) to a broker-only host directory.
bool safeOutputPath(const std::filesystem::path& root, const std::filesystem::path& relative) {
  std::error_code error;
  if (!std::filesystem::is_directory(std::filesystem::symlink_status(root, error)) || error || relative.is_absolute()) return false;
  auto current = root;
  for (const auto& component : relative) {
    if (component == "..") return false;
    if (component == "." || component.empty()) continue;
    current /= component;
    const auto status = std::filesystem::symlink_status(current,error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::exists(status)) return false;
  }
  return true;
}

// Packs one job's declared artifact from the checkout into `bundle` (an
// uncompressed PAX tar containing strictly regular files and directories —
// rejecting symlinks and special nodes everywhere inside declared paths, matching
// Windows runners and protecting root deploy extraction). Returns an empty string
// on success, or a short note on error (removing any partial bundle).
std::string packArtifact(const CiArtifact& artifact, const std::filesystem::path& work,
                         const std::filesystem::path& bundle, std::size_t max_bytes,
                         const StepHooks& hooks) {
  for (const auto& path : artifact.paths)
    if (!safeOutputPath(work, path)) return "artifact path is missing or traverses a symlink";
  TarPackOptions pack;
  pack.max_bytes = max_bytes;
  pack.timeout = std::chrono::seconds(300);
  pack.skip_non_regular = false;
  auto last_heartbeat = std::chrono::steady_clock::now();
  pack.should_continue = [&]() {
    if (hooks.tick) hooks.tick();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_heartbeat >= std::chrono::seconds(1)) {
      last_heartbeat = now;
      if (hooks.heartbeat) hooks.heartbeat();
    }
    return !(hooks.cancel_requested && hooks.cancel_requested());
  };
  try {
    packRegularTreeTar(work, artifact.paths, bundle, pack);
    return {};
  } catch (const std::exception& error) {
    std::error_code ignored;
    std::filesystem::remove(bundle, ignored);
    const std::string msg = error.what();
    if (msg.find("size") != std::string::npos || msg.find("cap") != std::string::npos ||
        msg.find("limit") != std::string::npos) {
      return "artifact exceeds the size cap";
    }
    if (msg.find("symlink") != std::string::npos || msg.find("regular") != std::string::npos ||
        msg.find("link") != std::string::npos) {
      return "artifact path traverses a symlink or non-regular file";
    }
    return firstLine(msg.empty() ? std::string("packing failed") : msg);
  }
}

// The suffix of a sister's CKGIT_SISTER_<NAME> variable: the project name
// uppercased with every non-alphanumeric byte mapped to '_', so it is a valid
// shell variable name.
std::string sisterEnvName(const std::string& name) {
  std::string out = "CKGIT_SISTER_";
  for (const unsigned char c : name) {
    out.push_back(std::isalnum(c) ? static_cast<char>(std::toupper(c)) : '_');
  }
  return out;
}

// The default variable a cache is exported as: CKGIT_CACHE_<NAME>, the name
// uppercased with non-alphanumeric bytes mapped to '_'.
std::string cacheEnvName(const std::string& name) {
  std::string out = "CKGIT_CACHE_";
  for (const unsigned char c : name) {
    out.push_back(std::isalnum(c) ? static_cast<char>(std::toupper(c)) : '_');
  }
  return out;
}

// The result of provisioning a workflow's declared caches: the environment
// pointing steps at each one, plus (D6/WP3) the real-path -> scratch-relative
// bind that enterSandbox must establish, each step, for a *persistent*
// (cache_root-backed) cache under the Linux sandbox, so it still appears at
// the same fixed path (visible_root/.cache/<name>) as an ephemeral one would.
// Empty in degraded mode (no Linux sandbox at all) and for an ephemeral
// cache, which is already inside the scratch tree the whole-scratch bind
// carries across — see provisionCaches for exactly when an entry is added.
struct CacheProvision {
  std::vector<std::string> env;
  std::vector<std::pair<std::filesystem::path, std::filesystem::path>> mounts;
};

// Provisions each declared build cache. With a configured cache_root a cache
// persists across runs at cache_root/<project>/<name>; without one it falls
// back to a directory inside the scratch (so the workflow still runs, only
// without persistence). Under the Linux sandbox a step always sees it at the
// same fixed path — visible_root/.cache/<name> — so a workflow does not need
// to know whether this server configured persistence; the directory is then,
// together with the scratch checkout itself, the only place a step can write
// (see the hide list built in runCiWorkflow). In degraded mode (no Linux
// sandbox: no bind is available to redirect a fixed path to) a persistent
// cache is exported at its real, persistent path directly instead.
CacheProvision provisionCaches(const CiWorkflow& workflow, const std::string& project,
                               const std::filesystem::path& cache_root,
                               const std::filesystem::path& scratch,
                               const std::filesystem::path& visible_root) {
  // The scratch-at-kSandboxRoot bind (established in enterSandbox, per step)
  // is what makes a fixed visible_root/.cache/<name> path meaningful. Without
  // it -- degraded mode: no Linux sandbox at all, so visible_root is scratch
  // itself -- a step runs directly in the real filesystem and there is no
  // bind to redirect a persistent cache's fixed path to; it must be exported
  // at its real, persistent path instead, exactly as before this cache also
  // supported the fixed-path form.
  const bool sandboxed = visible_root != scratch;
  CacheProvision result;
  for (const CiCache& cache : workflow.caches) {
    if (!isValidCiArtifactName(cache.name)) {
      throw std::runtime_error("invalid cache name '" + cache.name + "'");
    }
    const std::filesystem::path relative = std::filesystem::path(".cache") / cache.name;
    std::filesystem::path visible;
    std::error_code error;
    if (!cache_root.empty()) {
      const std::filesystem::path project_cache_root = (cache_root / project).lexically_normal();
      const std::filesystem::path real = (project_cache_root / cache.name).lexically_normal();
      if (real.parent_path() != project_cache_root) {
        throw std::runtime_error("cache path escapes project cache root: '" + cache.name + "'");
      }
      std::filesystem::create_directories(real, error);
      if (error) throw std::runtime_error("could not create the cache '" + cache.name + "'");
      if (sandboxed) {
        // A mount point for enterSandbox's bind, created empty here; its
        // content comes from `real` only inside each step's own namespace.
        // This is what makes a persistent cache appear at the same fixed
        // path every run, exactly like an ephemeral one below.
        std::filesystem::create_directories(scratch / relative, error);
        if (error) throw std::runtime_error("could not create a mount point for cache '" + cache.name + "'");
        result.mounts.emplace_back(real, relative);
        visible = visible_root / relative;
      } else {
        visible = real;  // no bind is coming; the real path is the only path
      }
    } else {
      std::filesystem::create_directories(scratch / relative, error);  // ephemeral, wiped with the run
      if (error) throw std::runtime_error("could not create the cache '" + cache.name + "'");
      visible = visible_root / relative;  // == scratch/relative in degraded mode: already correct
    }
    const std::string path = visible.string();
    result.env.push_back(cacheEnvName(cache.name) + "=" + path);
    for (const std::string& var : cache.env) result.env.push_back(var + "=" + path);
  }
  return result;
}

}  // namespace

bool ciSandboxAvailable() { return probeUserNamespaces(false); }

bool ciSandboxCompiledIn() {
#if defined(__linux__)
  return true;
#else
  return false;
#endif
}

namespace {

// The part of preparing a job that depends on nothing but its commit and ref:
// the workflow (narrowed to the assigned job) and what the ref publishes.
// Returns the outcome of a job for which that already decides it.
std::optional<CiPreparation> readJobDefinition(const std::filesystem::path& repository, const CiJobRequest& job,
                                               CiPreparedJob& prepared) {
  const auto outcome = [](CiRunStatus status, std::string detail) {
    CiPreparation result;
    result.status = status;
    result.detail = std::move(detail);
    return result;
  };
  prepared.job = job;
  try {
    const std::optional<std::string> text = readWorkflowBlob(repository, job.commit_id);
    if (!text.has_value()) return outcome(CiRunStatus::Skipped, "no .ckgit/ci.yml in this commit");
    prepared.workflow_text = *text;
    prepared.workflow = parseCiWorkflow(*text);
  } catch (const std::exception& error) {
    return outcome(CiRunStatus::Error, std::string("workflow: ") + error.what());
  }
  if (prepared.workflow.version == 2) {
    if (!job.parent_run_id.empty()) {
      if (!isValidCiId(job.parent_run_id) || job.parent_run_id == job.job_id)
        return outcome(CiRunStatus::Error, "invalid workflow parent assignment");
      try { prepared.workflow = selectCiWorkflowJob(std::move(prepared.workflow), job.workflow_job); }
      catch (const std::exception& error) { return outcome(CiRunStatus::Error, error.what()); }
    }
  } else if (!job.parent_run_id.empty() || !job.workflow_job.empty()) {
    return outcome(CiRunStatus::Error, "legacy workflow cannot have a child assignment");
  }
  if (job.ref.rfind("refs/tags/", 0) == 0) {
    prepared.is_release = true;
    prepared.release_tag = job.ref.substr(std::string_view("refs/tags/").size());
  } else {
    // Only the default branch may replace the live Pages site.
    const std::optional<std::string> def = defaultBranch(repository);
    prepared.is_default_branch = def.has_value() && branchOf(job.ref) == *def;
  }
  return std::nullopt;
}

// Resolves every sister the workflow names to one commit.
std::vector<CiQueuedSister> resolveSisters(const std::filesystem::path& repository, const std::string& project,
                                           const CiWorkflow& workflow) {
  std::vector<CiQueuedSister> resolved_sisters;
  const std::filesystem::path repo_root = repository.parent_path();
  for (const CiSister& sister : workflow.sisters) {
    // The project itself is allowed with an explicit ref: another branch's
    // tree beside the checkout (a docs portal rendering two branches, say).
    // Without one it would only repeat the checkout.
    if (sister.name == project && sister.ref.empty()) {
      throw std::runtime_error("a project can list itself as a sister only with an explicit ref: " + sister.name);
    }
    if (sister.name == "src" || sister.name == "home" || sister.name == "tmp") {
      throw std::runtime_error("reserved sister name: " + sister.name);
    }
    const std::filesystem::path sister_repo =
        sister.name == project ? repository : repo_root / (sister.name + ".git");
    if (!std::filesystem::is_directory(sister_repo)) {
      throw std::runtime_error("sister project '" + sister.name + "' is not hosted here");
    }
    const std::string spec = sister.ref.empty() ? "HEAD" : sister.ref;
    ProcessOptions resolve;
    resolve.timeout = std::chrono::seconds(20);
    resolve.output_limit = 256;
    const ProcessResult resolved = runProcess(
        {"git", "--git-dir", sister_repo.string(), "rev-parse", "--verify", "--end-of-options",
         spec + "^{commit}"},
        resolve);
    if (resolved.timed_out || resolved.exit_code != 0) {
      throw std::runtime_error("sister project '" + sister.name + "' has no " +
                               (sister.ref.empty() ? "commits" : "ref '" + sister.ref + "'"));
    }
    std::string commit = resolved.output;
    while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
    if (!isValidObjectId(commit)) throw std::runtime_error("sister project '" + sister.name + "' did not resolve");
    resolved_sisters.push_back(CiQueuedSister{sister.name, commit});
  }
  return resolved_sisters;
}

}  // namespace

CiPreparation prepareCiPublication(const std::filesystem::path& repository, const CiJobRequest& job) {
  CiPreparedJob prepared;
  if (auto outcome = readJobDefinition(repository, job, prepared)) return *outcome;
  CiPreparation result;
  result.prepared = std::move(prepared);
  return result;
}

CiPreparation prepareCiJob(const std::filesystem::path& repository, const CiJobRequest& job,
                            bool allow_workflow_parent) {
  CiPreparation result;
  CiPreparedJob prepared;
  const auto outcome = [&result](CiRunStatus status, std::string detail) {
    result.status = status;
    result.detail = std::move(detail);
    return result;
  };
  if (auto decided = readJobDefinition(repository, job, prepared)) return *decided;
  const CiWorkflow& workflow = prepared.workflow;

  // Decide whether this ref triggers the workflow.
  // Tag pushes match `on.tags`; branch pushes match `on.branches` (supporting
  // glob patterns like `release/*`), or the repository's default branch when
  // the workflow omits `on:` entirely. Manual workflow_dispatch and reruns
  // bypass branch/tag filters when permitted.
  const bool is_dispatch = (job.client_id == "workflow-dispatch" && workflow.workflow_dispatch);
  const bool is_rerun = (job.client_id == "admin-rerun" || !job.rerun_of.empty());
  const bool is_schedule = (job.client_id == "schedule" && !workflow.schedules.empty());
  if (prepared.is_release) {
    const std::string& tag = prepared.release_tag;
    if (!is_dispatch && !is_rerun && !anyTagMatches(tag, workflow.tags))
      return outcome(CiRunStatus::Skipped, "tag " + tag + " is not a trigger");
    if (!isValidReleaseTag(tag)) {
      return outcome(CiRunStatus::Skipped, "tag " + tag + " is not a supported release tag");
    }
  } else if (!is_dispatch && !is_rerun && !is_schedule) {
    const std::string branch = branchOf(job.ref);
    if (workflow.triggers_default_branch) {
      const std::optional<std::string> def = defaultBranch(repository);
      if (def.has_value() && branch != *def) {
        return outcome(CiRunStatus::Skipped, "branch " + branch + " is not the default branch " + *def);
      }
    } else {
      const bool branch_matched = std::any_of(
          workflow.branches.begin(), workflow.branches.end(),
          [&](const std::string& pattern) { return ciPatternMatches(branch, pattern); });
      if (!branch_matched) {
        return outcome(CiRunStatus::Skipped, "branch " + branch + " is not a trigger");
      }
    }
  }

  // Every job and every attempt of a run builds against the same sister
  // source: the commits resolved when it was queued. A job queued by a version
  // that did not record them resolves its own.
  try {
    if (prepared.job.sisters.empty()) prepared.job.sisters = resolveSisters(repository, job.project_name, workflow);
    for (const CiSister& sister : workflow.sisters) {
      const auto queued = std::find_if(prepared.job.sisters.begin(), prepared.job.sisters.end(),
                                       [&](const CiQueuedSister& known) { return known.name == sister.name; });
      if (queued == prepared.job.sisters.end())
        throw std::runtime_error("no commit was recorded for sister project '" + sister.name + "'");
      prepared.sisters.push_back(CiResolvedSister{sister.name, queued->commit, sister.checkout});
    }
  } catch (const std::exception& error) {
    return outcome(CiRunStatus::Error, std::string("sisters: ") + error.what());
  }
  // Trigger and definition errors remain the same for legacy queue entries;
  // only an actually executable distributed parent needs a child assignment.
  if (prepared.workflow.version == 2 && job.parent_run_id.empty() && !allow_workflow_parent)
    return outcome(CiRunStatus::Error, "distributed workflow requires a child assignment");
  result.prepared = std::move(prepared);
  return result;
}

CiRunRecord recordCiOutcome(const std::filesystem::path& state_root, const CiJobRequest& job, CiRunStatus status,
                            const std::string& detail) {
  CiRunRecord record;
  record.run_id = job.job_id;
  record.parent_run_id = job.parent_run_id;
  record.workflow_job = job.workflow_job;
  record.project_name = job.project_name;
  record.ref = job.ref;
  record.commit_id = job.commit_id;
  record.attempt = job.attempt;
  record.status = status;
  record.started_epoch_seconds = nowEpoch();
  record.finished_epoch_seconds = record.started_epoch_seconds;
  record.heartbeat_epoch_seconds = record.started_epoch_seconds;
  record.detail = firstLine(detail);
  if (writeCiRunRecord(state_root, record) != CiRecordWrite::kStored) {
    // The run has its final result, or a later attempt of the job owns it.
    if (auto known = loadCiRun(state_root, job.project_name, job.job_id)) return *known;
  }
  try {
    clearCiCancel(state_root, job.project_name, job.job_id);
  } catch (const std::exception&) {
  }
  return record;
}

CiRunRecord executeCiJob(const CiPreparedJob& prepared, const CiExecutionOptions& options,
                         CiSourceProvider& source, CiResultSink& sink, CiSandboxReport* sandbox) {
  const CiJobRequest& job = prepared.job;
  const CiWorkflow& workflow = prepared.workflow;
  CiRunRecord record;
  record.run_id = job.job_id;
  record.parent_run_id = job.parent_run_id;
  record.workflow_job = job.workflow_job;
  record.project_name = job.project_name;
  record.ref = job.ref;
  record.commit_id = job.commit_id;
  record.runner = options.runner;
  record.attempt = job.attempt;
  record.status = CiRunStatus::Running;
  record.started_epoch_seconds = nowEpoch();

  std::filesystem::path scratch;
  const auto removeScratch = [&]() {
    if (scratch.empty() || options.keep_scratch) return;
    std::error_code error;
    std::filesystem::remove_all(scratch, error);
    scratch.clear();
  };
  struct ScratchGuard {
    const std::function<void()>& cleanup;
    ~ScratchGuard() { cleanup(); }
  };
  const std::function<void()> scratch_cleanup = removeScratch;
  ScratchGuard scratch_guard{scratch_cleanup};
  const auto finish = [&](CiRunStatus status, const std::string& detail) -> CiRunRecord {
    record.status = status;
    record.detail = firstLine(detail);
    record.finished_epoch_seconds = nowEpoch();
    record.heartbeat_epoch_seconds = record.finished_epoch_seconds;
    return sink.finish(record);
  };

  // A queued job can be cancelled while it still sits in the spool, before any
  // runner claims it: the dashboard publishes it as Pending (same run_id) as
  // soon as it is queued, and its Cancel button writes the ordinary marker.
  // Honor that before doing anything else — no sandbox probe, no checkout — so
  // the record goes straight from Pending to Cancelled and never shows Running.
  if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled before it started");

  CiSandboxReport report;
  report.probed = true;
  report.namespaces_available = probeUserNamespaces(options.allow_network);
  report.network_isolated = report.namespaces_available && !options.allow_network;
  // Loopback only needs its own probe when the isolated network namespace is
  // actually created (network_isolated): otherwise a step shares the host's
  // namespace (allow_network, or namespaces unavailable at all in degraded
  // mode) and its loopback trivially works, same as the host's.
  report.loopback_available = !report.network_isolated || probeLoopback();
  // D6/WP3: the tmpfs/bind masking below is Linux-only, exactly like the
  // namespaces it runs inside; there is nothing to probe when they are
  // unavailable, since no masking mount is attempted at all in that case.
  report.filesystem_masked = report.namespaces_available && probeFilesystemMask();
  if (sandbox != nullptr) *sandbox = report;

  auto last_setup_heartbeat = std::chrono::steady_clock::now();
  const auto checkoutContinue = [&]() {
    sink.tick();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_setup_heartbeat >= std::chrono::seconds(1)) {
      last_setup_heartbeat = now;
      sink.heartbeat(record);
    }
    return !sink.leaseLost() && !sink.cancelRequested();
  };

  try {
    // Publish the run as Running before any slow setup (checkout, sisters,
    // caches) so the dashboard shows it immediately.
    record.heartbeat_epoch_seconds = record.started_epoch_seconds;
    sink.runStarted(record);
    std::error_code error;
    std::filesystem::create_directories(options.build_root, error);
    scratch = options.build_root / record.run_id;
    std::filesystem::remove_all(scratch, error);
    std::filesystem::create_directories(scratch / "src", error);
    if (error) throw std::runtime_error("could not create the scratch workspace");
    source.checkout(CiCheckoutRequest{job.project_name, job.commit_id, workflow.checkout, job.ref}, scratch / "src",
                    checkoutContinue);
  } catch (const std::exception& error) {
    removeScratch();
    if (sink.leaseLost()) return finish(CiRunStatus::Error, "lease lost");
    if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled during setup");
    return finish(CiRunStatus::Error, std::string("setup: ") + error.what());
  }
  sink.heartbeat(record);
  if (sink.leaseLost()) {
    removeScratch();
    return finish(CiRunStatus::Error, "lease lost");
  }

  const std::filesystem::path work = scratch / "src";  // physical: host-side packing/publishing

  // Where a running step sees the tree. When the Linux sandbox is active its
  // bind mount presents the scratch at one fixed canonical path (kSandboxRoot),
  // so cwd, HOME, TMPDIR and every sister look identical on every run; without
  // the sandbox the step uses the physical scratch directly. Holding this
  // constant is what keeps a build's rendered paths reproducible.
  const bool sandbox_active = report.namespaces_available && probeSandboxWorkspace(scratch);
  const std::filesystem::path visible_root = sandbox_active ? kSandboxRoot : scratch;
  const std::filesystem::path bind_source = sandbox_active ? scratch : std::filesystem::path{};
  const std::filesystem::path work_visible = visible_root / "src";
  const std::filesystem::path home_visible = visible_root / "home";
  const std::filesystem::path tmp_visible = visible_root / "tmp";
  std::error_code scratch_error;
  std::filesystem::create_directories(scratch / "home", scratch_error);
  std::filesystem::create_directories(scratch / "tmp", scratch_error);

  // Materialise the sister projects this workflow declared before any step
  // runs, at scratch/<name> (reached from the checkout as ../<name>) and
  // exported as CKGIT_SISTER_<NAME> where the step will see it.
  std::vector<std::string> run_env;
  try {
    for (const CiResolvedSister& sister : prepared.sisters) {
      const std::filesystem::path destination = scratch / sister.name;
      std::error_code error;
      std::filesystem::create_directories(destination, error);
      if (error) throw std::runtime_error("could not create the sister workspace for '" + sister.name + "'");
      source.checkout(CiCheckoutRequest{sister.name, sister.commit, sister.checkout, {}}, destination, checkoutContinue);
      run_env.push_back(sisterEnvName(sister.name) + "=" + (visible_root / sister.name).string());
    }
  } catch (const std::exception& error) {
    removeScratch();
    if (sink.leaseLost()) return finish(CiRunStatus::Error, "lease lost");
    if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled during sister checkout");
    return finish(CiRunStatus::Error, std::string("sisters: ") + error.what());
  }
  sink.heartbeat(record);
  // Provision build caches (a warm ccache store, say), which survive across
  // runs when this runner configures a cache root.
  CacheProvision cache_provision;
  try {
    cache_provision = provisionCaches(workflow, job.project_name, options.cache_root, scratch, visible_root);
    run_env.insert(run_env.end(), cache_provision.env.begin(), cache_provision.env.end());
  } catch (const std::exception& error) {
    removeScratch();
    return finish(CiRunStatus::Error, std::string("cache: ") + error.what());
  }

  // Unpack the artifact of each job named by `needs_artifacts:` into
  // scratch/needs/<job>, exported as CKGIT_NEEDS_DIR and CKGIT_NEED_<JOB>.
  try {
    const std::filesystem::path needs_physical = scratch / "needs";
    const std::filesystem::path staging = scratch / "needs.tar";
    std::set<std::string> extracted;
    for (const CiJob& ci_job : workflow.jobs) {
      for (const std::string& needed : ci_job.needs_artifacts) {
        if (!extracted.insert(needed).second) continue;
        if (extracted.size() == 1) {
          std::filesystem::create_directories(needs_physical);
          run_env.push_back("CKGIT_NEEDS_DIR=" + (visible_root / "needs").string());
        }
        TarExtractOptions limits;
        limits.max_archive_bytes = options.artifact_max_bytes;
        limits.max_bytes = options.artifact_max_bytes * 2;
        limits.max_file_bytes = options.artifact_max_bytes;
        extractRegularTreeTar(source.neededArtifact(prepared, needed, staging, checkoutContinue),
                              needs_physical / needed, limits);
        std::filesystem::remove(staging);
        std::string name = "CKGIT_NEED_";
        for (const char ch : needed) {
          if (ch >= 'a' && ch <= 'z') name.push_back(static_cast<char>(ch - 'a' + 'A'));
          else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) name.push_back(ch);
          else name.push_back('_');
        }
        run_env.push_back(name + "=" + (visible_root / "needs" / needed).string());
      }
    }
  } catch (const std::exception& error) {
    removeScratch();
    if (sink.leaseLost()) return finish(CiRunStatus::Error, "lease lost");
    if (sink.cancelRequested()) return finish(CiRunStatus::Cancelled, "cancelled while fetching artifacts");
    return finish(CiRunStatus::Error, std::string("needs_artifacts: ") + error.what());
  }

  // D6/WP3 + SEC-05: the service tree a step must never see or write directly,
  // recomputed right before every step so concurrent sibling runs or caches
  // created mid-job are masked too. Undeclared caches of this same project are
  // masked as well (and the whole cache_root is masked when the workflow
  // declares no persistent caches).
  std::set<std::filesystem::path> declared_caches;
  if (!options.cache_root.empty()) {
    const std::filesystem::path project_cache = (options.cache_root / job.project_name).lexically_normal();
    for (const CiCache& cache : workflow.caches) {
      declared_caches.insert((project_cache / cache.name).lexically_normal());
    }
  }
  const auto buildSandboxMounts = [&]() {
    SandboxMounts mounts;
    mounts.cache_binds = cache_provision.mounts;
    for (const std::filesystem::path& hidden : options.hidden_paths) {
      if (!hidden.empty()) mounts.hide.push_back(hidden);
    }
    const auto hideSiblings = [&](const std::filesystem::path& root,
                                  const std::set<std::filesystem::path>& keep) {
      if (root.empty()) return;
      std::error_code error;
      std::filesystem::directory_iterator iterator(root, error);
      const std::filesystem::directory_iterator end;
      while (!error && iterator != end) {
        const std::filesystem::path child = iterator->path().lexically_normal();
        if (keep.find(child) == keep.end()) mounts.hide.push_back(child);
        iterator.increment(error);
      }
    };
    hideSiblings(options.build_root, {scratch.lexically_normal()});
    if (!options.cache_root.empty()) {
      if (declared_caches.empty()) {
        mounts.hide.push_back(options.cache_root);
      } else {
        const std::filesystem::path project_cache = (options.cache_root / job.project_name).lexically_normal();
        hideSiblings(options.cache_root, {project_cache});
        hideSiblings(project_cache, declared_caches);
      }
    }
    return mounts;
  };

  const StepHooks hooks{[&]() { sink.heartbeat(record); },
                        [&]() { return sink.leaseLost() || sink.cancelRequested(); },
                        [&]() { sink.tick(); }};

  // Packed artifacts wait here, outside the checkout, until the sink takes them.
  const std::filesystem::path outputs = scratch / ".outputs";

  CiRunStatus status = CiRunStatus::Success;
  std::string detail;
  std::size_t step_index = 0;
  bool stop = false;
  bool consistent_execution = true;
  for (const CiJob& ci_job : workflow.jobs) {
    if (stop) break;
    if (sink.cancelRequested()) {
      status = CiRunStatus::Cancelled;
      detail = "run cancelled before job '" + ci_job.name + "'";
      break;
    }
    const std::vector<std::string> env =
        buildEnv(workflow, ci_job, job, options.extra_env, home_visible, tmp_visible, run_env);
    bool job_failed = false;
    for (const CiStep& step : ci_job.steps) {
      // Honor step conditionals (when/if: on_success, on_failure, always).
      const bool should_run =
          step.condition == CiStepCondition::Always ||
          (step.condition == CiStepCondition::OnSuccess && !job_failed) ||
          (step.condition == CiStepCondition::OnFailure && job_failed);
      if (!should_run) continue;
      if (sink.cancelRequested()) {
        status = CiRunStatus::Cancelled;
        detail = "run cancelled before step '" + (step.name.empty() ? ci_job.name : step.name) + "'";
        stop = true;
        break;
      }
      std::vector<std::string> argv;
      if (step.usesShell()) {
        if (step.shell.empty() || step.shell == "sh") argv = {"/bin/sh", "-ec", step.script};
        else argv = {step.shell, "-NoProfile", "-NonInteractive", "-Command",
                     "$ErrorActionPreference='Stop'; $PSNativeCommandUseErrorActionPreference=$true; & {\n" +
                     step.script + "\n}; if (!$?) { exit 1 }; if ($null -ne $LASTEXITCODE) { exit $LASTEXITCODE }"};
      } else {
        argv = step.argv;
      }
      sink.stepStarted(record, step_index);
      const SandboxMounts step_mounts = buildSandboxMounts();
      const StepOutcome outcome =
          executeStep(argv, work_visible, env, options, sink, step_index, bind_source, step_mounts, hooks,
                      report.namespaces_available);
      if (outcome.execution && consistent_execution) {
        if (record.execution && record.execution != outcome.execution) {
          record.execution.reset();
          consistent_execution = false;
        } else record.execution = outcome.execution;
      }
      CiStepResult result;
      result.name = step.name.empty() ? ci_job.name : step.name;
      result.exit_code = outcome.exit_code;
      result.timed_out = outcome.timed_out;
      result.output_truncated = outcome.truncated;
      record.steps.push_back(result);
      sink.stepFinished(record, step_index);  // publish the just-finished step promptly
      ++step_index;
      if (outcome.cancelled) {
        status = CiRunStatus::Cancelled;
        detail = "run cancelled during step '" + result.name + "'";
        stop = true;
        break;
      }
      if (!outcome.error_detail.empty()) {
        if (!job_failed) {
          status = outcome.error_detail.find("limit exceeded") != std::string::npos
                       ? CiRunStatus::Failure
                       : CiRunStatus::Error;
          detail = "step '" + result.name + "': " + outcome.error_detail;
        }
        job_failed = true;
        stop = true;
        continue;
      }
      if (outcome.spawn_failed) {
        if (!job_failed) {
          status = CiRunStatus::Error;
          detail = "could not start step '" + result.name + "'" +
                   (outcome.spawn_detail.empty() ? std::string() : " (" + outcome.spawn_detail + ")");
        }
        job_failed = true;
        stop = true;
        continue;
      }
      if (outcome.timed_out) {
        if (!job_failed) {
          status = CiRunStatus::Timeout;
          detail = "step '" + result.name + "' exceeded its " + std::to_string(options.timeout_seconds) + "s budget";
        }
        job_failed = true;
        stop = true;
        continue;
      }
      if (outcome.exit_code != 0) {
        if (!job_failed) {
          status = CiRunStatus::Failure;
          detail = "step '" + result.name + "' exited " + std::to_string(outcome.exit_code);
        }
        job_failed = true;
        stop = true;
        continue;
      }
    }
    if (!stop && ci_job.artifact.has_value()) {
      try {
        std::error_code error;
        const auto output_status = std::filesystem::symlink_status(outputs,error);
        if (std::filesystem::exists(output_status) && !std::filesystem::is_directory(output_status))
          throw std::runtime_error("artifact staging path is not a real directory");
        error.clear();
        std::filesystem::create_directories(outputs, error);
        const std::filesystem::path bundle = outputs / (ci_job.artifact->name + ".tar");
        const std::string note = packArtifact(*ci_job.artifact, work, bundle, options.artifact_max_bytes, hooks);
        record.artifacts.push_back(sink.putArtifact(*ci_job.artifact, bundle, note, prepared.is_release));
        std::filesystem::remove(bundle, error);
      } catch (const std::exception&) {
        // Artifact collection never fails the build; the run already succeeded.
      }
    }
  }

  if (sink.leaseLost()) {
    // The job was requeued under this run: leave every result to the attempt
    // that claims it next, and only clean up this runner's own scratch.
    removeScratch();
    return finish(CiRunStatus::Error, "lease lost");
  }

  // A successful default-branch build hands its declared Pages directory to
  // the sink, which publishes it as the project's site when the run commits.
  if (status == CiRunStatus::Success && !prepared.is_release && workflow.pages_path.has_value() &&
      prepared.is_default_branch) {
    const std::filesystem::path site = work / *workflow.pages_path;
    std::error_code error;
    if (!safeOutputPath(work,*workflow.pages_path)) {
      status = CiRunStatus::Error;
      detail = "Pages source is missing or traverses a symlink";
    } else if (std::filesystem::is_directory(site, error)) {
      try {
        sink.putPagesSite(site);
      } catch (const std::exception& publish_error) {
        status = sink.cancelRequested() ? CiRunStatus::Cancelled : CiRunStatus::Error;
        detail = status == CiRunStatus::Cancelled ? "cancelled during Pages publication"
            : std::string("steps passed but the Pages site failed to publish: ") + publish_error.what();
      }
    }
  }

  if (status == CiRunStatus::Success) detail = "all steps passed";
  // Commit before the scratch goes: the sink may still read the Pages site.
  const CiRunRecord stored = finish(status, detail);
  removeScratch();
  return stored;
}

// --- the primary's direct path ----------------------------------------------

LocalCiSource::LocalCiSource(std::filesystem::path repository, std::string project_name,
                             std::filesystem::path state_root)
    : repository_(std::move(repository)), project_name_(std::move(project_name)), state_root_(std::move(state_root)) {}

std::filesystem::path LocalCiSource::neededArtifact(const CiPreparedJob& prepared, const std::string& needed,
                                                    const std::filesystem::path&,
                                                    const std::function<bool()>& should_continue) {
  if (state_root_.empty() || prepared.job.parent_run_id.empty())
    throw std::runtime_error("the artifacts of other jobs are only available to a job of a stored workflow run");
  for (const auto& artifact : ciNeededArtifacts(state_root_, prepared.job, prepared.workflow)) {
    if (artifact.job != needed) continue;
    const auto bundle = state_root_ / "ci" / "runs" / prepared.job.project_name / artifact.run_id / "artifacts" /
                        (artifact.name + ".tar");
    const auto checksum = sha256HexOfFile(bundle, [&] { return !should_continue || should_continue(); });
    if (checksum != artifact.sha256) throw std::runtime_error("the artifact of job '" + needed + "' is damaged");
    return bundle;
  }
  throw std::runtime_error("job '" + needed + "' is not one this job may take artifacts from");
}

void LocalCiSource::checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination) {
  checkout(request, destination, {});
}

void LocalCiSource::checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination,
                             const std::function<bool()>& should_continue) {
  if (!isValidProjectName(request.project)) throw std::runtime_error("invalid checkout request");
  const std::filesystem::path repository =
      request.project == project_name_ ? repository_ : repository_.parent_path() / (request.project + ".git");
  // file:// rather than a plain path: only a transport honours --depth. The
  // repository's upload-pack is allowed to serve any reachable commit by hash,
  // so the run gets exactly its commit even after the branch moved on.
  cloneCiCheckout("file://" + std::filesystem::absolute(repository).string(), request, destination, {},
                  "git -c uploadpack.allowAnySHA1InWant=true upload-pack", should_continue);
}

LocalCiSink::LocalCiSink(const CiRunnerOptions& options, const CiPreparedJob& prepared)
    : options_(options), prepared_(prepared) {}

LocalCiSink::~LocalCiSink() {
  if (log_fd_ >= 0) ::close(log_fd_);
}

void LocalCiSink::write(const CiRunRecord& record, bool force) {
  if (lease_lost_) return;
  const std::uint64_t now = nowEpoch();
  if (!force && now - last_write_ < 3) return;  // bound fsync churn on chatty steps
  last_write_ = now;
  CiRunRecord copy = record;
  copy.heartbeat_epoch_seconds = now;
  try {
    // A run that has its final result, or has gone to another attempt, is not
    // this runner's any more.
    if (writeCiRunRecord(options_.state_root, copy) != CiRecordWrite::kStored) lease_lost_ = true;
  } catch (const std::exception&) {
    // A dropped heartbeat only delays liveness; the terminal write is authoritative.
  }
}

void LocalCiSink::keepAlive(bool force) {
  if (lease_lost_ || !options_.keep_alive) return;
  const std::uint64_t now = nowEpoch();
  if (!force && now - last_keep_alive_ < std::max(1u, options_.keep_alive_seconds)) return;
  last_keep_alive_ = now;
  try {
    if (!options_.keep_alive()) lease_lost_ = true;
  } catch (const std::exception&) {
    // A failed renewal is retried at the next heartbeat; only an explicit
    // "lost" answer gives the job up.
  }
}

void LocalCiSink::runStarted(const CiRunRecord& record) {
  prepareCiRunDirectory(options_.state_root, record.project_name, record.run_id);
  last_keep_alive_ = nowEpoch();
  write(record, true);
  if (options_.on_run_started) options_.on_run_started();
}

void LocalCiSink::stepStarted(const CiRunRecord& record, std::size_t index) {
  if (log_fd_ >= 0) ::close(log_fd_);
  log_fd_ = -1;
  if (lease_lost_) return;
  const std::filesystem::path run_dir =
      prepareCiRunDirectory(options_.state_root, record.project_name, record.run_id);
  const std::filesystem::path log_path = run_dir / "steps" / (std::to_string(index) + ".log");
  log_fd_ = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
}

void LocalCiSink::appendLog(std::size_t, std::string_view bytes) {
  if (log_fd_ < 0 || lease_lost_) return;
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t written = ::write(log_fd_, bytes.data() + offset, bytes.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) return;
    offset += static_cast<std::size_t>(written);
  }
}

void LocalCiSink::stepFinished(const CiRunRecord& record, std::size_t) {
  if (log_fd_ >= 0) ::close(log_fd_);
  log_fd_ = -1;
  write(record, true);
}

void LocalCiSink::heartbeat(const CiRunRecord& record) {
  keepAlive(false);
  write(record, false);
}

void LocalCiSink::progress(const CiRunRecord& record) { write(record, true); }

bool LocalCiSink::stopping() const {
  try {
    return options_.stop_requested && options_.stop_requested();
  } catch (const std::exception&) {
    return false;
  }
}

bool LocalCiSink::cancelRequested() {
  if (stopping()) return true;
  try {
    return isCiCancelRequested(options_.state_root, prepared_.job.project_name, prepared_.job.job_id);
  } catch (const std::exception&) {
    return false;
  }
}

bool LocalCiSink::leaseLost() { return lease_lost_; }

CiArtifactRecord LocalCiSink::putArtifact(const CiArtifact& artifact, const std::filesystem::path& bundle,
                                          const std::string& note, bool release) {
  // Staged now, committed at finish: a release asset only if the whole run
  // succeeds, a CI artifact in any case.
  CiDeclaredOutput output{artifact.name, release, artifact.retention_days, note};
  CiArtifactRecord provisional;
  provisional.name = artifact.name;
  provisional.note = note;
  if (note.empty() && !lease_lost_) {
    stageCiFile(options_.state_root, prepared_.job.project_name, prepared_.job.job_id,
                release ? CiUploadKind::kAsset : CiUploadKind::kArtifact, artifact.name, bundle);
    provisional.bytes = std::filesystem::file_size(bundle);
    provisional.sha256 = sha256HexOfFile(bundle);
  }
  outputs_.push_back(std::move(output));
  return provisional;
}

void LocalCiSink::putPagesSite(const std::filesystem::path& site) { site_ = site; }

CiRunRecord LocalCiSink::finish(CiRunRecord record) {
  if (log_fd_ >= 0) ::close(log_fd_);
  log_fd_ = -1;
  if (lease_lost_) {
    record.status = CiRunStatus::Error;
    record.detail = "this runner lost its lease on the job; it was requeued";
    return record;
  }
  bool operator_cancel = false;
  try {
    operator_cancel = isCiCancelRequested(options_.state_root, prepared_.job.project_name, prepared_.job.job_id);
  } catch (const std::exception&) {
  }
  if (stopping() && !operator_cancel && record.status != CiRunStatus::Success && options_.give_back) {
    // Shutting down mid-run: the stop (or the service manager's signal to the
    // step) ended the run, not the build itself. Hand the job back for the
    // next runner instead of committing a cancel or a failure nobody caused;
    // the requeue rewrites the run as Pending, keeps this attempt's step logs
    // aside, and drops anything it staged.
    bool given_back = false;
    try {
      given_back = options_.give_back();
    } catch (const std::exception&) {
    }
    lease_lost_ = true;  // either way this runner no longer owns the job
    record.status = CiRunStatus::Pending;
    record.detail = given_back ? "handed back: the runner is shutting down"
                               : "this runner lost its lease on the job; it was requeued";
    return record;
  }
  if (options_.hold_for_commit) {
    bool held = true;
    try {
      held = options_.hold_for_commit();
    } catch (const std::exception&) {
      // A failed renewal leaves the ordinary lease in place; commit anyway.
    }
    if (!held) {
      lease_lost_ = true;
      record.status = CiRunStatus::Error;
      record.detail = "this runner lost its lease on the job; it was requeued";
      return record;
    }
  }
  CiCommitPolicy policy;
  policy.state_root = options_.state_root;
  policy.repository = options_.repository;
  policy.pages_root = options_.pages_root;
  policy.pages_keep_versions = options_.pages_keep_versions;
  policy.artifact_retention_days = options_.artifact_retention_days;
  policy.artifact_max_retention_days = options_.artifact_max_retention_days;
  policy.artifact_max_bytes = options_.artifact_max_bytes;
  const auto stored = commitCiRun(policy, prepared_, std::move(record), outputs_, site_);
  try {
    finalizeCiParentForChild(policy, prepared_.job);
  } catch (const std::exception& error) {
    std::cerr << "ck-ci-runnerd: workflow publication deferred: " << error.what() << "\n";
  }
  return stored;
}

CiQueuePolicy ciWorkflowQueuePolicy(const std::filesystem::path& repository, const std::string& commit) {
  try {
    if (const std::optional<std::string> text = readWorkflowBlob(repository, commit)) {
      const auto workflow = parseCiWorkflow(*text);
      return {workflow.runs_on, workflow.auto_cancel};
    }
  } catch (const std::exception&) {
  }
  return {};
}

CiJobRequest ciWorkflowChildRequest(const std::filesystem::path& repository, const CiJobRequest& parent,
                                    const CiJob& job, std::string id) {
  CiJobRequest child = parent;
  child.job_id = std::move(id);
  child.parent_run_id = parent.job_id;
  child.workflow_job = job.name;
  child.runs_on = job.runs_on;
  child.optional = job.optional;
  child.needs.clear();
  child.artifact_sources.clear();
  child.reused_results.clear();
  if (!job.dependency_lock.empty())
    child.dependency_lock_sha256 = readCiDependencyCommitLock(repository, parent.commit_id, job.dependency_lock).lock.sha256;
  return child;
}

void enqueueCiWorkflow(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                       CiJobRequest parent) {
  const auto policy = ciWorkflowQueuePolicy(repository, parent.commit_id);
  parent.runs_on = policy.runs_on;
  parent.auto_cancel = parent.auto_cancel && policy.auto_cancel;
  std::optional<CiWorkflow> workflow;
  try {
    const auto text = readWorkflowBlob(repository, parent.commit_id);
    if (text) workflow = parseCiWorkflow(*text);
  } catch (const std::exception&) {
    // Preserve legacy handling of invalid definitions: the queued run gets
    // the ordinary error record when prepared by a runner.
  }
  if (!workflow || workflow->version == 1) {
    try {
      if (workflow) parent.sisters = resolveSisters(repository, parent.project_name, *workflow);
    } catch (const std::exception&) {
      // Resolved again, and reported, when the job is prepared.
    }
    enqueueCiJob(state_root, parent);
    return;
  }
  const auto preparation = prepareCiJob(repository, parent, true);
  if (!preparation.prepared) {
    // Keep the normal queue policy (including superseding older branch runs)
    // for skipped/error outcomes that need no distributed execution.
    enqueueCiJob(state_root, parent);
    return;
  }
  parent.sisters = preparation.prepared->job.sisters;
  std::map<std::string, std::string> ids;
  for (const auto& job : workflow->jobs) ids.emplace(job.name, generateCiId());
  std::vector<CiJobRequest> children;
  for (const auto& job : workflow->jobs) {
    auto child = ciWorkflowChildRequest(repository, parent, job, ids.at(job.name));
    for (const auto& dependency : job.needs) child.needs.push_back(ids.at(dependency));
    for (const auto& needed : job.needs_artifacts) child.artifact_sources.push_back(CiJobRun{needed, ids.at(needed)});
    children.push_back(std::move(child));
  }
  enqueueCiWorkflowJobs(state_root, parent, children);
}

std::string triggerCiWorkflow(const std::filesystem::path& state_root,
                              const std::filesystem::path& repository,
                              std::string_view project_name,
                              std::string_view ref,
                              std::string_view client_id) {
  if (!isValidProjectName(project_name)) throw std::invalid_argument("invalid project name");
  if (!isValidClientId(client_id)) throw std::invalid_argument("invalid client id");
  if (!isProjectCiEnabled(state_root, project_name)) {
    throw std::runtime_error("CI is not enabled for project '" + std::string(project_name) + "'");
  }
  std::string resolved_ref(ref);
  if (resolved_ref.empty()) {
    const auto def = defaultBranch(repository);
    if (!def.has_value()) throw std::runtime_error("repository has no valid default branch");
    resolved_ref = "refs/heads/" + *def;
  } else if (resolved_ref.rfind("refs/", 0) != 0) {
    resolved_ref = "refs/heads/" + resolved_ref;
  }
  const auto rev = runProcess(
      {"git", "--no-optional-locks", "--git-dir", repository.string(),
       "rev-parse", "--verify", "--end-of-options", resolved_ref + "^{commit}"},
      std::chrono::seconds(10), 256);
  if (rev.timed_out || rev.exit_code != 0) {
    throw std::runtime_error("could not resolve ref '" + resolved_ref + "' to a commit");
  }
  std::string commit = rev.output;
  while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
  if (!isValidObjectId(commit)) throw std::runtime_error("resolved commit id is invalid");

  const auto workflow_text = readWorkflowBlob(repository, commit);
  if (!workflow_text.has_value()) throw std::runtime_error("commit has no .ckgit/ci.yml workflow");
  const auto workflow = parseCiWorkflow(*workflow_text);
  if (!workflow.workflow_dispatch) {
    throw std::runtime_error("workflow does not enable on.workflow_dispatch");
  }
  CiJobRequest job;
  job.job_id = generateCiId();
  job.project_name = std::string(project_name);
  job.ref = resolved_ref;
  job.commit_id = commit;
  job.client_id = std::string(client_id);
  job.queued_epoch_seconds = nowEpoch();
  job.auto_cancel = false;
  enqueueCiWorkflow(state_root, repository, job);
  return job.job_id;
}

std::string rerunCiWorkflow(const std::filesystem::path& state_root,
                            const std::filesystem::path& repository,
                            std::string_view project_name,
                            std::string_view run_id,
                            std::string_view job_name,
                            std::string_view client_id) {
  CiRerunRequest request;
  request.project_name = std::string(project_name);
  request.run_id = std::string(run_id);
  request.scope = job_name.empty() ? CiRerunScope::kRun : CiRerunScope::kJob;
  request.job_name = std::string(job_name);
  request.client_id = std::string(client_id);
  return rerunCi(state_root, repository, request).run_id;
}

std::vector<std::pair<std::string, std::string>> enqueueScheduledCiWorkflows(
    const std::filesystem::path& state_root,
    const std::filesystem::path& repo_root,
    std::uint64_t now_epoch_seconds) {
  std::vector<std::pair<std::string, std::string>> queued;
  std::error_code ec;
  if (!std::filesystem::is_directory(repo_root, ec)) return queued;
  for (const auto& entry : std::filesystem::directory_iterator(repo_root, ec)) {
    if (ec) break;
    const auto st = entry.symlink_status(ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_directory(st)) continue;
    const std::string fname = entry.path().filename().string();
    if (fname.size() <= 4 || fname.compare(fname.size() - 4, 4, ".git") != 0) continue;
    const std::string project = fname.substr(0, fname.size() - 4);
    if (!isValidProjectName(project) || !isProjectCiEnabled(state_root, project)) continue;
    const auto def = defaultBranch(entry.path());
    if (!def.has_value()) continue;
    const std::string full_ref = "refs/heads/" + *def;
    const auto rev = runProcess(
        {"git", "--no-optional-locks", "--git-dir", entry.path().string(),
         "rev-parse", "--verify", "--end-of-options", full_ref + "^{commit}"},
        std::chrono::seconds(10), 256);
    if (rev.timed_out || rev.exit_code != 0) continue;
    std::string commit = rev.output;
    while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
    if (!isValidObjectId(commit)) continue;
    try {
      const auto text = readWorkflowBlob(entry.path(), commit);
      if (!text.has_value()) continue;
      const auto wf = parseCiWorkflow(*text);
      bool matched = false;
      for (const auto& cron : wf.schedules) {
        if (ciCronMatches(cron, now_epoch_seconds)) { matched = true; break; }
      }
      if (!matched) continue;
      CiJobRequest job;
      job.job_id = generateCiId();
      job.project_name = project;
      job.ref = full_ref;
      job.commit_id = commit;
      job.client_id = "schedule";
      job.queued_epoch_seconds = now_epoch_seconds;
      job.auto_cancel = false;
      enqueueCiWorkflow(state_root, entry.path(), job);
      queued.emplace_back(project, job.job_id);
    } catch (const std::exception&) {
      // Skip repos with invalid workflows during scheduled scan.
    }
  }
  return queued;
}

std::uint64_t secondsUntilNextCiScheduleMinute(std::uint64_t now_epoch_seconds,
                                               std::uint64_t last_schedule_minute) {
  if (now_epoch_seconds / 60 > last_schedule_minute) return 0;
  return 60 - (now_epoch_seconds % 60);
}

CiRunRecord runCiWorkflow(const CiRunnerOptions& options, CiSandboxReport* sandbox) {
  if (!isValidProjectName(options.project_name)) throw std::runtime_error("ci runner: invalid project name");
  CiJobRequest job;
  job.job_id = options.run_id.empty() ? generateCiId() : options.run_id;
  job.project_name = options.project_name;
  job.ref = options.ref;
  job.commit_id = options.commit_id;
  job.client_id = options.client_id.empty() ? std::string(kCiPrimaryRunnerName) : options.client_id;
  job.queued_epoch_seconds = nowEpoch();
  job.attempt = options.attempt;
  job.parent_run_id = options.parent_run_id;
  job.workflow_job = options.workflow_job;
  job.needs = options.needs;
  // A claimed job carries what was fixed when it was queued: its sister
  // commits, the artifacts it takes, the run it repeats.
  if (!options.run_id.empty() && !options.state_root.empty()) {
    if (const auto claim = loadCiClaim(options.state_root, options.run_id);
        claim && claim->job.project_name == job.project_name && claim->job.commit_id == job.commit_id &&
        claim->job.attempt == job.attempt)
      job = claim->job;
  }

  // A cancel requested while the job was still queued ends it before anything
  // is read: no workflow, no sandbox probe, no checkout.
  try {
    if (isCiCancelRequested(options.state_root, options.project_name, job.job_id)) {
      return recordCiOutcome(options.state_root, job, CiRunStatus::Cancelled, "cancelled before it started");
    }
  } catch (const std::exception&) {
  }
  const CiPreparation preparation = prepareCiJob(options.repository, job);
  if (!preparation.prepared.has_value()) {
    return recordCiOutcome(options.state_root, job, preparation.status, preparation.detail);
  }

  CiExecutionOptions execution;
  execution.runner = kCiPrimaryRunnerName;
  execution.build_root = options.build_root;
  execution.timeout_seconds = options.timeout_seconds;
  execution.max_log_bytes = options.max_log_bytes;
  execution.allow_network = options.allow_network;
  execution.keep_scratch = options.keep_scratch;
  execution.artifact_max_bytes = options.artifact_max_bytes;
  execution.cache_root = options.cache_root;
  execution.extra_env = options.extra_env;
  // The primary's service tree: the private state root (spool, run records,
  // other projects' releases), Pages, and the bare-repository root (every
  // hosted project's real Git data; sisters are the sanctioned, read-only way
  // to reach another one).
  execution.hidden_paths = {options.state_root, options.pages_root};
  if (!options.repository.empty()) execution.hidden_paths.push_back(options.repository.parent_path());

  LocalCiSource source(options.repository, options.project_name, options.state_root);
  LocalCiSink sink(options, *preparation.prepared);
  return executeCiJob(*preparation.prepared, execution, source, sink, sandbox);
}

}  // namespace ckgit
