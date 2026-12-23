// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

struct ServerConfig {
  std::filesystem::path repo_root;
  std::filesystem::path control_socket;
  std::optional<std::filesystem::path> state_root;
  std::optional<std::filesystem::path> hook_directory;
  std::optional<unsigned short> http_port;
  // Names besides the loopback ones the dashboard answers to, such as the
  // public name of a reverse proxy; a request for any other name is refused.
  std::vector<std::string> http_hosts;
  // Whether the dashboard's buttons (starting, repeating and cancelling CI runs)
  // also work through those names. The dashboard has no login of its own, so the
  // proxy must then ask for one. Off: they work on the loopback address only.
  bool http_public_actions = false;
  // Public SSH destination used in copyable dashboard clone commands. It is
  // deliberately independent of the loopback HTTP listener or request Host.
  std::optional<std::string> ssh_clone_target{};

  // CI runner settings, read by ck-ci-runnerd (the daemon ignores them). The
  // build root is where each run's throwaway checkout is created; the rest tune
  // the per-step budgets and the spool poll cadence. Network is denied to steps
  // unless ci_allow_network is set.
  std::optional<std::filesystem::path> ci_build_root;
  // Persistent build caches (ccache stores, etc.) live under this root, one
  // subtree per project, surviving across runs. Empty makes declared caches
  // ephemeral.
  std::optional<std::filesystem::path> ci_cache_root;
  std::optional<unsigned> ci_timeout_seconds;
  std::optional<unsigned long long> ci_max_log_bytes;
  // Deprecated and ignored since the runner is notified of spool changes
  // (inotify) instead of polling; still accepted so older configurations load.
  std::optional<unsigned> ci_poll_seconds;
  // A safety rescan of the spool behind the notifications, in case one was
  // missed (default 300 s).
  std::optional<unsigned> ci_rescan_seconds;
  // How long a runner's claim on a job lasts without renewal, and how many
  // times a job whose runner was lost is attempted before it is recorded as
  // an error (see reapCiLeases).
  std::optional<unsigned> ci_lease_seconds;
  std::optional<unsigned> ci_max_attempts;
  // Ends a queued job when no runner that could take it was there for this
  // long; absent or 0 lets it wait.
  std::optional<unsigned> ci_queue_timeout_seconds;
  // How long the primary runner leaves a newly queued job for a free secondary
  // runner before it claims the job itself (default 1000 ms).
  std::optional<unsigned> ci_claim_delay_ms;
  // The primary runner's labels besides its name "primary" (comma-separated
  // in the file), matched against a workflow's `runs_on:`.
  std::vector<std::string> ci_runner_labels;
  bool ci_allow_network = false;
  // Allow the primary runner to execute steps without Linux namespaces when
  // namespaces are unavailable on the host (default: false, fail closed).
  bool ci_allow_degraded = false;
  // Directories of the host a build step may read besides the installed
  // software (comma-separated in the file).
  std::vector<std::filesystem::path> ci_host_paths;

  // Artifact retention, enforced by the runner's periodic sweep. Days default
  // and cap bound how long an ephemeral CI artifact is kept; the byte budgets
  // trigger oldest-first eviction; runs_keep bounds how many run directories a
  // project retains; keep_latest protects the artifacts of each project's newest
  // successful run (of its newest run while none has succeeded).
  std::optional<unsigned> ci_artifact_retention_days;
  std::optional<unsigned> ci_artifact_max_retention_days;
  std::optional<unsigned long long> ci_artifact_max_bytes;
  std::optional<unsigned long long> ci_artifact_max_project_bytes;
  std::optional<unsigned long long> ci_artifact_max_total_bytes;
  std::optional<unsigned> ci_runs_keep;
  std::optional<unsigned> ci_cleanup_interval_seconds;
  std::optional<bool> ci_artifact_keep_latest;

  // Pages hosting. The runner publishes sites under pages_root; the separate
  // ck-pagesd serves them on pages_http_port (LAN-exposable, a distinct origin
  // from the dashboard). pages_keep_versions bounds the rollback history.
  std::optional<std::filesystem::path> pages_root;
  std::optional<unsigned short> pages_http_port;
  std::optional<unsigned> pages_keep_versions;
  // Public base URL of the Pages origin as reached from a browser (e.g.
  // https://pages.example.org or http://host:8421), used verbatim to build the
  // dashboard's per-project "Docs" link. Empty falls back to the advertised
  // clone host and pages_http_port, then to the request Host.
  std::optional<std::string> pages_public_url;
  // Further public names ck-pagesd answers to; addresses, private network names
  // and the host of pages_public_url need no entry.
  std::vector<std::string> pages_http_hosts;

  // Scheduled backup, read by `ckgit-admin backup` and the doctor. Without
  // backup_root there is none. See docs/operations/03-backup-and-recovery.md.
  struct Backup {
    std::optional<std::filesystem::path> root;
    unsigned keep_daily = 7;
    unsigned keep_weekly = 4;
    // Every backup is checked as it is made; this often the newest one is also
    // read back completely, file by file and object by object.
    unsigned verify_days = 7;
    // The doctor calls a backup older than this too old.
    unsigned max_age_hours = 48;
    // A second copy: a directory on another disk, or USER@HOST:/DIRECTORY.
    std::optional<std::string> copy_to;
    std::optional<std::filesystem::path> copy_key;  // private SSH key for it
    std::optional<unsigned short> copy_port;
  } backup;

  // Every path the file names, except ci_host_paths, in its order: the server's
  // own places, which no build step may see. The parser fills it, so that a new
  // setting with a path is hidden without anybody having to think of it.
  std::vector<std::filesystem::path> paths;
};

// The two parts of a second copy's USER@HOST:/DIRECTORY; `target` is empty for
// a directory on this machine. std::nullopt when the value is neither.
struct BackupCopyDestination {
  std::string target;
  std::filesystem::path directory;
};
std::optional<BackupCopyDestination> parseBackupCopyDestination(std::string_view value);

// Loads the strict, bounded version-1 daemon configuration.  Every path must
// be absolute; unknown fields, duplicate fields, invalid UTF-8, and malformed
// values fail closed.  No path is opened here: the daemon validates each one
// when it starts serving, and `--check` reports the parsed values only.
ServerConfig loadServerConfig(const std::filesystem::path& path);

// Accepts a shell-safe user@host destination. SSH aliases can supply ports,
// IPv6 addresses, keys, and other transport settings in the user's SSH config.
bool isValidSshCloneTarget(std::string_view value);

// Renders the effective configuration in the same key=value form.
std::string renderServerConfig(const ServerConfig& config);

}  // namespace ckgit
