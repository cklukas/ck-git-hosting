// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ckgit {

// Runs one CI step as a process tree of its own: optionally confined in the
// Linux sandbox, always with a wall-clock limit, and always ended completely.
//
// A step ends when its main process ends. Whatever that process left running
// may finish writing the output for a short while (kCiStepOutputGrace) and is
// then ended too, so nothing a step starts outlives it and no background
// process can hold a finished step open until its time-out.

// Where a sandboxed step sees its workspace. /mnt is the FHS temporary-mount
// directory and exists on every supported Linux host.
inline constexpr const char* kCiSandboxRoot = "/mnt";

// How long background processes may keep writing a step's output after its main
// process ended. Processes that no longer hold the output get no such time.
inline constexpr std::chrono::milliseconds kCiStepOutputGrace{2000};

// What the sandbox shows of the host. Every path is a physical host path.
//
// A step runs under the service's own account, so whatever that account may
// read or write it could too. The rule is therefore the other way round: a
// step has a root directory of its own, and in it, read-only, the host's
// installed software (/usr, /etc, /opt, /var/lib and the like, see ci_step.cpp),
// what `visible` names, and nothing else. What is `hidden` is left out even
// there. Of a visible and a hidden directory of which one lies in the other,
// the inner one decides about itself.
//
// The step runs in two nested pairs of user and mount namespaces. The outer
// pair belongs to the runner's supervisor, which arranges every mount below;
// the step itself runs in the inner pair. The kernel locks mounts that a mount
// namespace inherits from one owned by a more privileged user namespace
// (mount_namespaces(7)), so the step, although it is uid 0 with every
// capability in its own namespace, can neither unmount nor move nor remount
// any of them, and can still mount things of its own (bubblewrap, say).
struct CiStepSandbox {
  std::filesystem::path workspace;        // seen at kCiSandboxRoot
  std::filesystem::path private_tmp;      // the job's own /tmp
  std::filesystem::path private_var_tmp;  // the job's own /var/tmp
  // Where the root directory of each step is made. It should be on the disk
  // the job works on: what a step finds at "/" is then a disk of that size and
  // with that much room. Without one, "/" is in memory.
  std::filesystem::path private_root;
  // Persistent caches: the real directory, and the name under
  // kCiSandboxRoot/.cache where the step sees it.
  std::vector<std::pair<std::filesystem::path, std::string>> caches;
  // The service's own places, wherever they are. A path that does not exist
  // stays absent for the step too when it is made while the step runs.
  std::vector<std::filesystem::path> hidden;
  // Directories of the host a step may read besides the installed software.
  std::vector<std::filesystem::path> visible;
  bool allow_network = false;
};

// What to hide so that a file of the service (a key, a configuration, a socket)
// is hidden together with what is kept beside it: its directory, unless that is
// one of the system's own (/etc, /usr/local/etc), then only the file.
std::filesystem::path ciPrivateDirectory(const std::filesystem::path& file);

// What this host lets the sandbox do, found out by building a complete one in
// a short-lived child.
struct CiStepIsolation {
  bool sandbox = false;        // namespaces, workspace, private directories and the view of the host all work
  bool pid_namespace = false;  // a PID namespace with a /proc of its own works too
  bool loopback = false;       // the isolated network namespace has a working loopback
  std::string failure;         // the step that failed when `sandbox` is false
};
CiStepIsolation probeCiStepIsolation(const CiStepSandbox& sandbox);

struct CiStepCommand {
  std::vector<std::string> argv;
  std::filesystem::path cwd;       // as the step sees it
  std::vector<std::string> env;    // the complete environment, KEY=VALUE
  std::optional<CiStepSandbox> sandbox;  // absent: run directly on the host
  CiStepIsolation isolation;       // from probeCiStepIsolation, when `sandbox` is set
  unsigned timeout_seconds = 1800;
  std::size_t max_log_bytes = 1u << 20;
};

struct CiStepHooks {
  std::function<void()> heartbeat;         // about once a second
  std::function<bool()> cancel_requested;  // about once a second; true ends the step
  std::function<void()> tick;              // every few hundred milliseconds at most
};

struct CiStepOutcome {
  int exit_code = 0;  // -1 when the step was ended by the runner
  bool timed_out = false;
  bool cancelled = false;
  bool truncated = false;
  bool spawn_failed = false;
  std::string spawn_detail;    // why the step could not start
  unsigned left_running = 0;   // background processes ended after the step
  bool survivors = false;      // some of them could not be ended
  bool loopback = false;       // the step's own network namespace had loopback
};

// Runs the command, passing its combined output (up to max_log_bytes) to
// `output`. Does not throw for anything the step does.
CiStepOutcome runCiStep(const CiStepCommand& command, const std::function<void(std::string_view)>& output,
                        const CiStepHooks& hooks);

// Removes a directory tree a step wrote, including directories it left without
// owner permissions. Returns false when something remains.
bool removeCiTree(const std::filesystem::path& directory);

}  // namespace ckgit
