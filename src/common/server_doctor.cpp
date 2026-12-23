// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/server_doctor.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include "ckgit/ci_store.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kDiskWarnBytes = 512ULL * 1024 * 1024;   // 512 MiB
constexpr std::uint64_t kDiskErrorBytes = 64ULL * 1024 * 1024;   // 64 MiB

std::string jsonEscape(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 8);
  for (const unsigned char c : input) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

const char* severityName(DoctorSeverity s) {
  switch (s) {
    case DoctorSeverity::Ok: return "ok";
    case DoctorSeverity::Warn: return "warn";
    case DoctorSeverity::Error: return "error";
  }
  return "error";
}

void checkDiskSpace(std::vector<ServerDoctorCheck>& checks, const std::string& id,
                    const fs::path& path, const std::string& label) {
  std::error_code ec;
  const auto info = fs::space(path, ec);
  if (ec) {
    checks.push_back({id, DoctorSeverity::Warn,
                      "Could not query free disk space on " + label + " (" + path.string() + "): " + ec.message(),
                      "Verify filesystem mount health and permissions."});
    return;
  }
  const std::uint64_t avail = static_cast<std::uint64_t>(info.available);
  if (avail < kDiskErrorBytes) {
    checks.push_back({id, DoctorSeverity::Error,
                      label + " has critically low free space: " + formatBytes(avail),
                      "Free disk space or run `ckgit-admin ci prune --all` / `ckgit-admin trash purge`."});
  } else if (avail < kDiskWarnBytes) {
    checks.push_back({id, DoctorSeverity::Warn,
                      label + " free space is low: " + formatBytes(avail),
                      "Consider running `ckgit-admin ci prune --all --dry-run` or `ckgit-admin trash list`."});
  } else {
    checks.push_back({id, DoctorSeverity::Ok,
                      label + " free disk space: " + formatBytes(avail), {}});
  }
}

std::string readTrimmedHead(const fs::path& head_file) {
  std::ifstream in(head_file, std::ios::binary);
  if (!in) return {};
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
  return line;
}

}  // namespace

bool ServerDoctorReport::hasWarnings() const {
  return std::any_of(checks.begin(), checks.end(),
                     [](const ServerDoctorCheck& c) { return c.severity == DoctorSeverity::Warn; });
}

bool ServerDoctorReport::hasErrors() const {
  return std::any_of(checks.begin(), checks.end(),
                     [](const ServerDoctorCheck& c) { return c.severity == DoctorSeverity::Error; });
}

ServerDoctorReport runServerDoctor(const ServerDoctorOptions& options) {
  ServerDoctorReport report;
  auto& checks = report.checks;

  fs::path repo_root = options.repo_root;
  fs::path state_root = options.state_root;
  std::optional<fs::path> pages_root = options.pages_root;
  std::optional<fs::path> hook_dir = options.hook_directory;
  std::optional<fs::path> control_socket = options.control_socket;

  // 1. Optional server.ini validation
  if (options.config_path.has_value() && !options.config_path->empty()) {
    try {
      const ServerConfig cfg = loadServerConfig(*options.config_path);
      checks.push_back({"config", DoctorSeverity::Ok,
                        "Valid server configuration: " + options.config_path->string(), {}});
      if (repo_root.empty()) repo_root = cfg.repo_root;
      if (state_root.empty() && cfg.state_root.has_value()) state_root = *cfg.state_root;
      if (!pages_root.has_value()) pages_root = cfg.pages_root;
      if (!hook_dir.has_value()) hook_dir = cfg.hook_directory;
      if (!control_socket.has_value() && !cfg.control_socket.empty()) control_socket = cfg.control_socket;
    } catch (const std::exception& error) {
      checks.push_back({"config", DoctorSeverity::Error,
                        std::string("Server configuration failed validation: ") + error.what(),
                        "Fix syntax or path errors in " + options.config_path->string()});
      return report;
    }
  }

  // 2. repo_root check
  bool repo_root_ok = false;
  if (repo_root.empty()) {
    checks.push_back({"repo_root", DoctorSeverity::Error, "repo_root is not configured.",
                      "Set repo_root=/path/to/repos in server.ini or pass --repo-root."});
  } else {
    struct stat st {};
    if (::lstat(repo_root.c_str(), &st) != 0) {
      checks.push_back({"repo_root", DoctorSeverity::Error,
                        "repo_root does not exist or cannot be stat'd: " + repo_root.string(),
                        "Create repo_root with `install -d -m 0750 " + repo_root.string() + "`."});
    } else if (!S_ISDIR(st.st_mode)) {
      checks.push_back({"repo_root", DoctorSeverity::Error,
                        "repo_root is not a regular non-symlink directory: " + repo_root.string(),
                        "Point repo_root at a real directory (not a symlink)."});
    } else {
      repo_root_ok = true;
      checks.push_back({"repo_root", DoctorSeverity::Ok,
                        "repo_root is a valid directory: " + repo_root.string(), {}});
      checkDiskSpace(checks, "disk.repo_root", repo_root, "repo_root");
    }
  }

  // 3. state_root ownership & strict mode (0700)
  bool state_root_ok = false;
  if (state_root.empty()) {
    checks.push_back({"state_root", DoctorSeverity::Error, "state_root is not configured.",
                      "Set state_root=/path/to/state in server.ini or pass --state-root."});
  } else {
    struct stat st {};
    if (::lstat(state_root.c_str(), &st) != 0) {
      checks.push_back({"state_root", DoctorSeverity::Error,
                        "state_root does not exist: " + state_root.string(),
                        "Create state_root with `install -d -m 0700 " + state_root.string() + "`."});
    } else if (!S_ISDIR(st.st_mode)) {
      checks.push_back({"state_root", DoctorSeverity::Error,
                        "state_root is not a regular non-symlink directory: " + state_root.string(),
                        "Point state_root at a real private directory."});
    } else if (st.st_uid != ::geteuid()) {
      checks.push_back({"state_root", DoctorSeverity::Error,
                        "state_root is not owned by the current service user (uid " + std::to_string(::geteuid()) + ").",
                        "Run `ckgit-admin doctor` as the service user or fix ownership with `chown`."});
    } else if ((st.st_mode & 0077) != 0) {
      checks.push_back({"state_root.mode", DoctorSeverity::Error,
                        "state_root has overly permissive mode (must be 0700): " + state_root.string(),
                        "Run `chmod 0700 " + state_root.string() + "`."});
    } else {
      state_root_ok = true;
      checks.push_back({"state_root", DoctorSeverity::Ok,
                        "state_root is private (0700) and owned by current user: " + state_root.string(), {}});
      // Verify private subdirectories
      std::vector<std::string> bad_subdirs;
      for (const char* sub : {"checkouts", "projects", "events", "ci", "releases"}) {
        const fs::path sp = state_root / sub;
        struct stat sst {};
        if (::lstat(sp.c_str(), &sst) == 0) {
          if (!S_ISDIR(sst.st_mode) || sst.st_uid != ::geteuid() || (sst.st_mode & 0077) != 0) {
            bad_subdirs.push_back(sub);
          }
        }
      }
      if (!bad_subdirs.empty()) {
        std::string list;
        for (std::size_t i = 0; i < bad_subdirs.size(); ++i) {
          if (i) list += ", ";
          list += bad_subdirs[i];
        }
        checks.push_back({"state_root.subdirs", DoctorSeverity::Error,
                          "Private state subdirectories have invalid mode or ownership: " + list,
                          "Run `chmod 0700` on private directories under " + state_root.string() + "."});
      }
      checkDiskSpace(checks, "disk.state_root", state_root, "state_root");
    }
  }

  // 4. Optional pages_root check
  if (pages_root.has_value() && !pages_root->empty()) {
    struct stat st {};
    if (::lstat(pages_root->c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
      checks.push_back({"pages_root", DoctorSeverity::Warn,
                        "Configured pages_root is missing or not a directory: " + pages_root->string(),
                        "Create pages_root with `install -d -m 0755 " + pages_root->string() + "`."});
    } else {
      checks.push_back({"pages_root", DoctorSeverity::Ok,
                        "pages_root is available: " + pages_root->string(), {}});
      checkDiskSpace(checks, "disk.pages_root", *pages_root, "pages_root");
    }
  }

  // 5. Bare repositories check: valid symbolic HEAD, post-receive hook, metadata consistency
  std::set<std::string> repo_names;
  if (repo_root_ok) {
    std::error_code ec;
    std::size_t repo_count = 0;
    std::vector<std::string> bad_heads;
    std::vector<std::string> missing_hooks;
    for (const auto& entry : fs::directory_iterator(repo_root, ec)) {
      const std::string fname = entry.path().filename().string();
      if (fname == ".trash" || fname.empty() || fname.front() == '.') continue;
      if (!fname.ends_with(".git")) continue;
      const std::string project = fname.substr(0, fname.size() - 4);
      if (!isValidProjectName(project) || !fs::is_directory(entry.symlink_status(ec))) continue;
      ++repo_count;
      repo_names.insert(project);

      // Check HEAD
      const std::string head = readTrimmedHead(entry.path() / "HEAD");
      constexpr std::string_view kSymPrefix = "ref: refs/heads/";
      const bool valid_sym = head.starts_with(kSymPrefix) && isValidBranchName(head.substr(kSymPrefix.size()));
      if (!valid_sym) {
        bad_heads.push_back(project);
      }

      // Check post-receive hook (either core.hooksPath or hooks/post-receive)
      const auto hooks_cfg = runProcess(
          {"git", "--git-dir", entry.path().string(), "config", "--get", "core.hooksPath"},
          std::chrono::seconds(5), 4096);
      fs::path expected_hook;
      if (hooks_cfg.exit_code == 0 && !hooks_cfg.output.empty()) {
        std::string hp = hooks_cfg.output;
        while (!hp.empty() && (hp.back() == '\n' || hp.back() == '\r')) hp.pop_back();
        expected_hook = fs::path(hp) / "post-receive";
      } else {
        expected_hook = entry.path() / "hooks" / "post-receive";
      }
      std::error_code hook_ec;
      const bool has_hook = fs::exists(expected_hook, hook_ec) && !hook_ec && ::access(expected_hook.c_str(), X_OK) == 0;
      if (!has_hook) {
        missing_hooks.push_back(project);
      } else if (hook_dir.has_value() && !hook_dir->empty()) {
        const fs::path expected_dir_hook = *hook_dir / "post-receive";
        if (!fs::exists(expected_dir_hook, hook_ec) || hook_ec || ::access(expected_dir_hook.c_str(), X_OK) != 0) {
          missing_hooks.push_back(project);
        }
      }
    }

    if (bad_heads.empty()) {
      checks.push_back({"repos.head", DoctorSeverity::Ok,
                        "All " + std::to_string(repo_count) + " hosted repositories have a valid symbolic HEAD.", {}});
    } else {
      std::string list;
      for (std::size_t i = 0; i < bad_heads.size(); ++i) {
        if (i) list += ", ";
        list += bad_heads[i];
      }
      checks.push_back({"repos.head", DoctorSeverity::Error,
                        "Repositories with missing or non-symbolic HEAD: " + list,
                        "Run `ckgit-admin default-branch <PROJECT> <BRANCH> --config FILE` to repair HEAD."});
    }

    if (missing_hooks.empty()) {
      checks.push_back({"repos.hooks", DoctorSeverity::Ok,
                        "All " + std::to_string(repo_count) + " hosted repositories have a post-receive hook configured.", {}});
    } else {
      std::string list;
      for (std::size_t i = 0; i < missing_hooks.size(); ++i) {
        if (i) list += ", ";
        list += missing_hooks[i];
      }
      checks.push_back({"repos.hooks", DoctorSeverity::Warn,
                        "Repositories missing an active post-receive hook: " + list,
                        "Configure core.hooksPath or install the post-receive hook symlink."});
    }
  }

  // 6. Metadata consistency, expired CI leases, runners, schema versions
  if (state_root_ok) {
    try {
      const auto meta_projects = listProjectMetadataNames(state_root);
      std::vector<std::string> orphans;
      for (const auto& mp : meta_projects) {
        if (repo_root_ok && !repo_names.count(mp)) orphans.push_back(mp);
      }
      if (orphans.empty()) {
        checks.push_back({"metadata.consistency", DoctorSeverity::Ok,
                          "All state metadata records match existing hosted repositories.", {}});
      } else {
        std::string list;
        for (std::size_t i = 0; i < orphans.size(); ++i) {
          if (i) list += ", ";
          list += orphans[i];
        }
        checks.push_back({"metadata.consistency", DoctorSeverity::Warn,
                          "Orphaned metadata found for missing repositories: " + list,
                          "Restart ck-git-hostingd or run a sweep to clean orphaned metadata."});
      }
    } catch (const std::exception& error) {
      checks.push_back({"metadata.consistency", DoctorSeverity::Error,
                        std::string("Metadata store inspection failed: ") + error.what(),
                        "Inspect state_root permissions and metadata records."});
    }

    // Check active/stale CI leases
    const std::uint64_t now =
        options.now_epoch_seconds != 0 ? options.now_epoch_seconds
                                       : static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
    try {
      const auto claims = listCiClaims(state_root);
      std::size_t expired = 0;
      for (const auto& claim : claims) {
        if (claim.lease.expires_epoch_seconds != 0 && claim.lease.expires_epoch_seconds < now) {
          ++expired;
        }
      }
      if (expired > 0) {
        checks.push_back({"ci.leases", DoctorSeverity::Warn,
                          std::to_string(expired) + " expired CI lease(s) found in state/ci/leases/ (out of " +
                              std::to_string(claims.size()) + " active claim(s)).",
                          "Ensure ck-ci-runnerd is running so expired leases are reaped automatically."});
      } else {
        checks.push_back({"ci.leases", DoctorSeverity::Ok,
                          "No expired CI leases (" + std::to_string(claims.size()) + " active claim(s)).", {}});
      }
    } catch (const std::exception& error) {
      checks.push_back({"ci.leases", DoctorSeverity::Error,
                        std::string("Failed to inspect CI leases: ") + error.what(),
                        "Check state/ci/leases/ permissions and file integrity."});
    }

    // Check registered runners
    try {
      const auto runners = loadCiRunnerRecords(state_root);
      std::size_t enabled = 0;
      for (const auto& r : runners) if (r.enabled) ++enabled;
      checks.push_back({"ci.runners", DoctorSeverity::Ok,
                        std::to_string(runners.size()) + " registered remote runner(s) (" +
                            std::to_string(enabled) + " enabled).", {}});
    } catch (const std::exception& error) {
      checks.push_back({"ci.runners", DoctorSeverity::Error,
                        std::string("Failed to read CI runner records: ") + error.what(),
                        "Inspect state/ci/runners/*.ini records."});
    }
  }

  return report;
}

std::string renderServerDoctorText(const ServerDoctorReport& report) {
  std::ostringstream out;
  for (const auto& check : report.checks) {
    const char* tag = check.severity == DoctorSeverity::Ok ? "[OK]   "
                    : check.severity == DoctorSeverity::Warn ? "[WARN] " : "[ERR]  ";
    out << tag << check.id << ": " << check.message << "\n";
    if (!check.remediation.empty()) {
      out << "       remediation: " << check.remediation << "\n";
    }
  }
  return out.str();
}

std::string renderServerDoctorJson(const ServerDoctorReport& report) {
  std::ostringstream out;
  out << "{\"healthy\":" << (report.healthy() ? "true" : "false")
      << ",\"has_warnings\":" << (report.hasWarnings() ? "true" : "false")
      << ",\"has_errors\":" << (report.hasErrors() ? "true" : "false")
      << ",\"checks\":[";
  for (std::size_t i = 0; i < report.checks.size(); ++i) {
    const auto& c = report.checks[i];
    if (i > 0) out << ",";
    out << "{\"id\":\"" << jsonEscape(c.id)
        << "\",\"severity\":\"" << severityName(c.severity)
        << "\",\"message\":\"" << jsonEscape(c.message) << "\"";
    if (!c.remediation.empty()) {
      out << ",\"remediation\":\"" << jsonEscape(c.remediation) << "\"";
    }
    out << "}";
  }
  out << "]}\n";
  return out.str();
}

namespace {

std::string extractOptionArg(std::string_view cmd, std::string_view flag) {
  const auto pos = cmd.find(flag);
  if (pos == std::string_view::npos) return {};
  std::size_t start = pos + flag.size();
  while (start < cmd.size() && cmd[start] == ' ') ++start;
  if (start >= cmd.size()) return {};
  if (cmd[start] == '\'' || cmd[start] == '"') {
    const char quote = cmd[start++];
    const auto end = cmd.find(quote, start);
    return end == std::string_view::npos ? std::string{} : std::string(cmd.substr(start, end - start));
  }
  const auto end = cmd.find(' ', start);
  return std::string(cmd.substr(start, end == std::string_view::npos ? cmd.size() - start : end - start));
}

}  // namespace

std::vector<AuthorizedKeyEntry> inspectAuthorizedKeysFile(
    const fs::path& path,
    const std::optional<fs::path>& expected_repo_root,
    const std::optional<fs::path>& expected_state_root,
    const std::optional<fs::path>& expected_control_socket) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("cannot open authorized_keys file: " + path.string());
  }
  struct Guard { int fd; ~Guard() { if (fd >= 0) ::close(fd); } } guard{fd};
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    throw std::runtime_error("authorized_keys must be a regular non-symlink file: " + path.string());
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read authorized_keys file: " + path.string());
  std::ostringstream content;
  content << in.rdbuf();
  return inspectAuthorizedKeys(content.str(), expected_repo_root, expected_state_root, expected_control_socket);
}

std::vector<AuthorizedKeyEntry> inspectAuthorizedKeys(
    const std::string& content,
    const std::optional<fs::path>& expected_repo_root,
    const std::optional<fs::path>& expected_state_root,
    const std::optional<fs::path>& expected_control_socket) {
  std::istringstream in(content);
  std::vector<AuthorizedKeyEntry> entries;
  std::size_t line_no = 0;
  for (std::string line; std::getline(in, line);) {
    ++line_no;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    std::string_view sv(line);
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    if (sv.empty() || sv.front() == '#') continue;

    AuthorizedKeyEntry entry;
    entry.line_number = line_no;

    // Parse optional leading OpenSSH options before ssh-ed25519 / ssh-rsa / ecdsa-* / sk-*
    std::string_view options_part;
    std::string_view key_part = sv;
    std::size_t key_pos = std::string_view::npos;
    bool in_quotes = false;
    for (std::size_t i = 0; i < sv.size(); ++i) {
      if (sv[i] == '"' && (i == 0 || sv[i - 1] != '\\')) {
        in_quotes = !in_quotes;
      } else if (!in_quotes && (i == 0 || sv[i - 1] == ' ' || sv[i - 1] == '\t')) {
        const auto rest = sv.substr(i);
        if (rest.starts_with("ssh-") || rest.starts_with("ecdsa-sha2-") || rest.starts_with("sk-")) {
          key_pos = i;
          break;
        }
      }
    }
    if (key_pos != std::string_view::npos && key_pos > 0) {
      options_part = sv.substr(0, key_pos);
      key_part = sv.substr(key_pos);
    }

    // Parse key_type, key_blob, comment
    std::istringstream ks{std::string(key_part)};
    std::string key_blob, comment;
    ks >> entry.key_type >> key_blob;
    std::getline(ks >> std::ws, comment);
    entry.key_data = key_blob;
    if (!key_blob.empty()) {
      entry.key_fingerprint = "sha256:" + sha256Hex(key_blob).substr(0, 16);
    }

    const auto cmd_pos = options_part.find("command=\"");
    if (cmd_pos == std::string_view::npos) {
      entry.role = "unrestricted";
      entry.client_id = comment;
      entry.warnings.push_back("Key has no forced command=\"...\" restriction.");
    } else {
      std::string cmd;
      std::size_t cmd_end = options_part.size();
      for (std::size_t i = cmd_pos + 9; i < options_part.size(); ++i) {
        if (options_part[i] == '\\' && i + 1 < options_part.size()) {
          cmd.push_back(options_part[++i]);
        } else if (options_part[i] == '"') {
          cmd_end = i + 1;
          break;
        } else {
          cmd.push_back(options_part[i]);
        }
      }
      // First token is the shell path (strip optional single quotes).
      std::istringstream cs(cmd);
      cs >> entry.shell_path;
      if (entry.shell_path.size() >= 2 &&
          ((entry.shell_path.front() == '\'' && entry.shell_path.back() == '\'') ||
           (entry.shell_path.front() == '"' && entry.shell_path.back() == '"'))) {
        entry.shell_path = entry.shell_path.substr(1, entry.shell_path.size() - 2);
      }
      entry.client_id = extractOptionArg(cmd, "--client-id");
      if (entry.client_id.empty()) entry.client_id = comment;
      entry.repo_root = extractOptionArg(cmd, "--repo-root");
      entry.state_root = extractOptionArg(cmd, "--state-root");
      entry.control_socket = extractOptionArg(cmd, "--control-socket");
      const bool is_runner = cmd.find("--runner") != std::string::npos;
      entry.role = is_runner ? "runner" : "device";

      // Check OpenSSH options outside command="..." so substrings in the forced
      // command itself never mask missing `restrict` / `no-port-forwarding`.
      const std::string non_cmd_options =
          std::string(options_part.substr(0, cmd_pos)) +
          (cmd_end < options_part.size() ? std::string(options_part.substr(cmd_end)) : std::string{});
      if (non_cmd_options.find("restrict") == std::string::npos &&
          non_cmd_options.find("no-port-forwarding") == std::string::npos) {
        entry.warnings.push_back("Missing `restrict` or `no-port-forwarding` OpenSSH key options.");
      }
      std::error_code sh_ec;
      if (!entry.shell_path.empty() && !fs::exists(entry.shell_path, sh_ec)) {
        entry.warnings.push_back("Forced command binary does not exist: " + entry.shell_path);
      }
      if (!is_runner) {
        if (expected_repo_root.has_value() && !expected_repo_root->empty() &&
            !entry.repo_root.empty() && entry.repo_root != expected_repo_root->string()) {
          entry.warnings.push_back("repo_root mismatch (" + entry.repo_root + " vs " + expected_repo_root->string() + ")");
        }
        if (expected_state_root.has_value() && !expected_state_root->empty() &&
            !entry.state_root.empty() && entry.state_root != expected_state_root->string()) {
          entry.warnings.push_back("state_root mismatch (" + entry.state_root + " vs " + expected_state_root->string() + ")");
        }
        if (expected_control_socket.has_value() && !expected_control_socket->empty() &&
            !entry.control_socket.empty() && entry.control_socket != expected_control_socket->string()) {
          entry.warnings.push_back("control_socket mismatch (" + entry.control_socket + " vs " + expected_control_socket->string() + ")");
        }
      }
    }
    // sshd obeys the first line of a key and never reaches a second one, and a
    // client ID shared by two keys makes their events indistinguishable.
    for (const auto& earlier : entries) {
      if (!entry.key_data.empty() && earlier.key_data == entry.key_data) {
        entry.warnings.push_back("Same key as line " + std::to_string(earlier.line_number) +
                                 "; sshd uses only the first line of a key.");
      }
      if (entry.role != "unrestricted" && earlier.role != "unrestricted" && !entry.client_id.empty() &&
          earlier.client_id == entry.client_id) {
        entry.warnings.push_back("Client ID '" + entry.client_id + "' is also used on line " +
                                 std::to_string(earlier.line_number) + ".");
      }
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

std::string renderAuthorizedKeysText(const std::vector<AuthorizedKeyEntry>& entries, bool audit_mode) {
  if (entries.empty()) return "No SSH keys found.\n";
  std::ostringstream out;
  for (const auto& e : entries) {
    out << "line " << e.line_number << ": " << (e.client_id.empty() ? "<unnamed>" : e.client_id)
        << " [" << e.role << "] " << e.key_type << " " << e.key_fingerprint << "\n";
    if (audit_mode) {
      for (const auto& w : e.warnings) {
        out << "  WARN: " << w << "\n";
      }
    }
  }
  return out.str();
}

std::string renderAuthorizedKeysJson(const std::vector<AuthorizedKeyEntry>& entries, bool audit_mode) {
  std::ostringstream out;
  out << "{\"keys\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const auto& e = entries[i];
    if (i > 0) out << ",";
    out << "{\"line\":" << e.line_number
        << ",\"client_id\":\"" << jsonEscape(e.client_id)
        << "\",\"role\":\"" << jsonEscape(e.role)
        << "\",\"key_type\":\"" << jsonEscape(e.key_type)
        << "\",\"fingerprint\":\"" << jsonEscape(e.key_fingerprint) << "\"";
    if (audit_mode) {
      out << ",\"warnings\":[";
      for (std::size_t w = 0; w < e.warnings.size(); ++w) {
        if (w > 0) out << ",";
        out << "\"" << jsonEscape(e.warnings[w]) << "\"";
      }
      out << "]";
    }
    out << "}";
  }
  out << "]}\n";
  return out.str();
}

}  // namespace ckgit
