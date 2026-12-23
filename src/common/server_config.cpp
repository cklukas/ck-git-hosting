// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/server_config.hpp"
#include "ckgit/http_guard.hpp"
#include "ckgit/validation.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include "ckgit/text.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumConfigBytes = 64 * 1024;
constexpr std::size_t kMaximumLineBytes = 2048;
constexpr std::size_t kMaximumPathBytes = 1024;

bool hasOuterWhitespace(std::string_view value) {
  return !value.empty() &&
         (std::isspace(static_cast<unsigned char>(value.front())) != 0 ||
          std::isspace(static_cast<unsigned char>(value.back())) != 0);
}

bool isAbsoluteConfiguredPath(std::string_view value) {
  return !value.empty() && value.size() <= kMaximumPathBytes && value.front() == '/' &&
         isValidUtf8(value) && !hasControlCharacter(value);
}

[[noreturn]] void configError(const std::filesystem::path& path, std::size_t line,
                              std::string_view message) {
  throw std::runtime_error("invalid server configuration " + path.string() + ":" +
                           std::to_string(line) + ": " + std::string(message));
}

// The one way to take a path from the file: it is also remembered as one of the
// server's places (see ServerConfig::paths).
bool takePath(ServerConfig& config, const std::string& value) {
  if (!isAbsoluteConfiguredPath(value)) return false;
  config.paths.emplace_back(value);
  return true;
}

// Reads one backup_* key; returns what is wrong with it, or nothing.
std::string readBackupSetting(ServerConfig& config, const std::string& key, const std::string& value) {
  ServerConfig::Backup& backup = config.backup;
  if (key == "backup_root" || key == "backup_copy_key") {
    if (!takePath(config, value)) return key + " must be an absolute path";
    (key == "backup_root" ? backup.root : backup.copy_key).emplace(value);
    return {};
  }
  if (key == "backup_copy_to") {
    const auto destination = parseBackupCopyDestination(value);
    if (!destination.has_value()) return "backup_copy_to must be an absolute path or USER@HOST:/DIRECTORY";
    if (destination->target.empty()) config.paths.push_back(destination->directory);
    backup.copy_to = value;
    return {};
  }
  struct Range { std::string_view key; unsigned minimum; unsigned maximum; };
  for (const Range& range : {Range{"backup_keep_daily", 1, 366}, Range{"backup_keep_weekly", 0, 520},
                             Range{"backup_verify_days", 1, 366}, Range{"backup_max_age_hours", 1, 8784},
                             Range{"backup_copy_port", 1, 65535}}) {
    if (key != range.key) continue;
    unsigned number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (value.empty() || error != std::errc{} || end != value.data() + value.size() || number < range.minimum ||
        number > range.maximum) {
      return key + " must be " + std::to_string(range.minimum) + " to " + std::to_string(range.maximum);
    }
    if (key == "backup_keep_daily") backup.keep_daily = number;
    else if (key == "backup_keep_weekly") backup.keep_weekly = number;
    else if (key == "backup_verify_days") backup.verify_days = number;
    else if (key == "backup_max_age_hours") backup.max_age_hours = number;
    else backup.copy_port = static_cast<unsigned short>(number);
    return {};
  }
  return "unknown field";
}

std::string renderBackupSettings(const ServerConfig::Backup& backup) {
  if (!backup.root.has_value()) return {};
  std::string rendered = "backup_root=" + backup.root->string() +
                         "\nbackup_keep_daily=" + std::to_string(backup.keep_daily) +
                         "\nbackup_keep_weekly=" + std::to_string(backup.keep_weekly) +
                         "\nbackup_verify_days=" + std::to_string(backup.verify_days) +
                         "\nbackup_max_age_hours=" + std::to_string(backup.max_age_hours) + "\n";
  if (backup.copy_to.has_value()) rendered += "backup_copy_to=" + *backup.copy_to + "\n";
  if (backup.copy_key.has_value()) rendered += "backup_copy_key=" + backup.copy_key->string() + "\n";
  if (backup.copy_port.has_value()) rendered += "backup_copy_port=" + std::to_string(*backup.copy_port) + "\n";
  return rendered;
}

}  // namespace

std::optional<BackupCopyDestination> parseBackupCopyDestination(std::string_view value) {
  BackupCopyDestination result;
  std::string_view directory = value;
  if (const auto colon = value.find(':'); !value.starts_with('/') && colon != std::string_view::npos) {
    if (!isValidSshTarget(value.substr(0, colon))) return std::nullopt;
    result.target = value.substr(0, colon);
    directory = value.substr(colon + 1);
  }
  if (!isAbsoluteConfiguredPath(directory) || directory == "/") return std::nullopt;
  result.directory = directory;
  return result;
}

// A public base URL safe to embed verbatim in an href: an http(s) scheme and no
// whitespace, control characters, or markup-significant bytes.
bool isValidPublicUrl(std::string_view value) {
  if (value.size() < 8 || value.size() > 512) return false;
  if (value.rfind("http://", 0) != 0 && value.rfind("https://", 0) != 0) return false;
  return std::all_of(value.begin(), value.end(), [](unsigned char byte) {
    return byte > 0x20 && byte != '"' && byte != '\'' && byte != '<' && byte != '>' && byte != '`' && byte != '\\';
  });
}

ServerConfig loadServerConfig(const std::filesystem::path& path) {
  std::error_code status_error;
  const auto status = std::filesystem::symlink_status(path, status_error);
  if (status_error || !std::filesystem::is_regular_file(status) ||
      std::filesystem::is_symlink(status)) {
    throw std::runtime_error("server configuration must be a regular non-symlink file: " +
                             path.string());
  }
  const auto size = std::filesystem::file_size(path, status_error);
  if (status_error || size > kMaximumConfigBytes) {
    throw std::runtime_error("server configuration is too large or unavailable: " + path.string());
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    throw std::runtime_error("cannot open server configuration: " + path.string());
  }

  ServerConfig config;
  std::unordered_set<std::string> seen_fields;
  bool has_schema = false;
  std::size_t line_number = 0;
  for (std::string line; std::getline(file, line);) {
    ++line_number;
    if (line.size() > kMaximumLineBytes || (!line.empty() && line.back() == '\r')) {
      configError(path, line_number, "line is too long or uses CRLF");
    }
    if (line.empty() || line.front() == '#') {
      continue;
    }
    const auto equals = line.find('=');
    if (equals == std::string::npos || equals == 0) {
      configError(path, line_number, "expected key=value");
    }
    const std::string key = line.substr(0, equals);
    const std::string value = line.substr(equals + 1);
    if (hasControlCharacter(key) || hasControlCharacter(value) || hasOuterWhitespace(key) ||
        hasOuterWhitespace(value) || key.find('=') != std::string::npos) {
      configError(path, line_number, "keys and values may not contain control or outer whitespace");
    }
    if (!seen_fields.insert(key).second) {
      configError(path, line_number, "duplicate field");
    }
    if (key == "schema_version") {
      if (value != "1") {
        configError(path, line_number, "unsupported schema_version");
      }
      has_schema = true;
    } else if (key == "repo_root" || key == "control_socket" || key == "state_root" ||
               key == "hook_directory" || key == "ci_build_root" || key == "ci_cache_root" ||
               key == "pages_root") {
      if (value.find('=') != std::string::npos || !takePath(config, value)) {
        configError(path, line_number, "expected an absolute path without '='");
      }
      if (key == "repo_root") {
        config.repo_root = value;
      } else if (key == "control_socket") {
        config.control_socket = value;
      } else if (key == "state_root") {
        config.state_root.emplace(value);
      } else if (key == "ci_build_root") {
        config.ci_build_root.emplace(value);
      } else if (key == "ci_cache_root") {
        config.ci_cache_root.emplace(value);
      } else if (key == "pages_root") {
        config.pages_root.emplace(value);
      } else {
        config.hook_directory.emplace(value);
      }
    } else if (key == "ci_timeout_seconds" || key == "ci_poll_seconds" || key == "ci_max_log_bytes" ||
               key == "ci_rescan_seconds" || key == "ci_lease_seconds" || key == "ci_max_attempts" ||
               key == "ci_claim_delay_ms" || key == "ci_queue_timeout_seconds") {
      unsigned long long number = 0;
      const auto [end, parse_error] = std::from_chars(value.data(), value.data() + value.size(), number);
      if (value.empty() || parse_error != std::errc{} || end != value.data() + value.size()) {
        configError(path, line_number, "expected a non-negative integer");
      }
      if (key == "ci_timeout_seconds") {
        if (number < 1 || number > 86400) configError(path, line_number, "ci_timeout_seconds must be 1 to 86400");
        config.ci_timeout_seconds = static_cast<unsigned>(number);
      } else if (key == "ci_poll_seconds") {
        if (number < 1 || number > 3600) configError(path, line_number, "ci_poll_seconds must be 1 to 3600");
        config.ci_poll_seconds = static_cast<unsigned>(number);
      } else if (key == "ci_rescan_seconds") {
        if (number < 10 || number > 3600) configError(path, line_number, "ci_rescan_seconds must be 10 to 3600");
        config.ci_rescan_seconds = static_cast<unsigned>(number);
      } else if (key == "ci_lease_seconds") {
        if (number < 10 || number > 3600) configError(path, line_number, "ci_lease_seconds must be 10 to 3600");
        config.ci_lease_seconds = static_cast<unsigned>(number);
      } else if (key == "ci_claim_delay_ms") {
        if (number > 60000) configError(path, line_number, "ci_claim_delay_ms must be 0 to 60000");
        config.ci_claim_delay_ms = static_cast<unsigned>(number);
      } else if (key == "ci_queue_timeout_seconds") {
        if (number != 0 && (number < 60 || number > 2592000)) {
          configError(path, line_number, "ci_queue_timeout_seconds must be 0 (off) or 60 to 2592000");
        }
        config.ci_queue_timeout_seconds = static_cast<unsigned>(number);
      } else if (key == "ci_max_attempts") {
        if (number < 1 || number > 10) configError(path, line_number, "ci_max_attempts must be 1 to 10");
        config.ci_max_attempts = static_cast<unsigned>(number);
      } else {
        if (number < 1024 || number > (1ull << 30)) {
          configError(path, line_number, "ci_max_log_bytes must be 1024 to 1073741824");
        }
        config.ci_max_log_bytes = number;
      }
    } else if (key == "ci_artifact_retention_days" || key == "ci_artifact_retain_days" ||
               key == "ci_artifact_max_retention_days" ||
               key == "ci_artifact_max_bytes" || key == "ci_artifact_max_project_bytes" ||
               key == "ci_artifact_max_total_bytes" || key == "ci_runs_keep" || key == "ci_retain_runs" ||
               key == "ci_cleanup_interval_seconds" || key == "pages_keep_versions") {
      unsigned long long number = 0;
      const auto [end, parse_error] = std::from_chars(value.data(), value.data() + value.size(), number);
      if (value.empty() || parse_error != std::errc{} || end != value.data() + value.size()) {
        configError(path, line_number, "expected a non-negative integer");
      }
      if (key == "ci_artifact_retention_days" || key == "ci_artifact_retain_days" ||
          key == "ci_artifact_max_retention_days") {
        if (number < 1 || number > 3650) configError(path, line_number, "retention days must be 1 to 3650");
        if (key == "ci_artifact_retention_days" || key == "ci_artifact_retain_days") {
          if (config.ci_artifact_retention_days.has_value()) {
            configError(path, line_number, "duplicate artifact retention days setting");
          }
          config.ci_artifact_retention_days = static_cast<unsigned>(number);
        } else config.ci_artifact_max_retention_days = static_cast<unsigned>(number);
      } else if (key == "ci_artifact_max_bytes") {
        if (number < 1024) configError(path, line_number, "ci_artifact_max_bytes must be at least 1024");
        config.ci_artifact_max_bytes = number;
      } else if (key == "ci_artifact_max_project_bytes") {
        config.ci_artifact_max_project_bytes = number;  // 0 disables the per-project budget
      } else if (key == "ci_artifact_max_total_bytes") {
        config.ci_artifact_max_total_bytes = number;  // 0 disables the global budget
      } else if (key == "ci_runs_keep" || key == "ci_retain_runs") {
        if (number > 1000000) configError(path, line_number, "ci_runs_keep must be 0 to 1000000");
        if (config.ci_runs_keep.has_value()) {
          configError(path, line_number, "duplicate retained runs setting");
        }
        config.ci_runs_keep = static_cast<unsigned>(number);
      } else if (key == "pages_keep_versions") {
        if (number < 1 || number > 1000) configError(path, line_number, "pages_keep_versions must be 1 to 1000");
        config.pages_keep_versions = static_cast<unsigned>(number);
      } else {
        if (number < 60 || number > 86400) {
          configError(path, line_number, "ci_cleanup_interval_seconds must be 60 to 86400");
        }
        config.ci_cleanup_interval_seconds = static_cast<unsigned>(number);
      }
    } else if (key == "ci_allow_network" || key == "ci_allow_degraded" || key == "ci_artifact_keep_latest" ||
               key == "http_public_actions") {
      if (value != "true" && value != "false") {
        configError(path, line_number, std::string(key) + " must be true or false");
      }
      if (key == "ci_allow_network") config.ci_allow_network = value == "true";
      else if (key == "ci_allow_degraded") config.ci_allow_degraded = value == "true";
      else if (key == "http_public_actions") config.http_public_actions = value == "true";
      else config.ci_artifact_keep_latest = value == "true";
    } else if (key == "ci_runner_labels") {
      const auto labels = parseCiLabelList(value);
      if (!labels.has_value()) {
        configError(path, line_number,
                    "ci_runner_labels must be comma-separated labels of lowercase letters, digits, '.', '_', '-'");
      }
      config.ci_runner_labels = *labels;
    } else if (key == "ci_host_paths") {
      auto directories = parseCiHostPaths(value);
      if (!directories.has_value()) configError(path, line_number, std::string("ci_host_paths ") + kCiHostPathsRule);
      config.ci_host_paths = std::move(*directories);
    } else if (key == "ssh_clone_target") {
      if (!isValidSshCloneTarget(value)) {
        configError(path, line_number, "ssh_clone_target must be user@host; use an SSH alias for custom ports or IPv6");
      }
      config.ssh_clone_target = value;
    } else if (key == "pages_public_url") {
      if (!isValidPublicUrl(value)) {
        configError(path, line_number, "pages_public_url must be an http(s):// URL without spaces or control characters");
      }
      config.pages_public_url = value;
    } else if (key.starts_with("backup_")) {
      if (const auto problem = readBackupSetting(config, key, value); !problem.empty()) {
        configError(path, line_number, problem);
      }
    } else if (key == "http_hosts" || key == "pages_http_hosts") {
      auto hosts = parseHttpHostList(value);
      if (!hosts.has_value()) {
        configError(path, line_number, key + " must be comma-separated host names or addresses without scheme or port");
      }
      (key == "http_hosts" ? config.http_hosts : config.pages_http_hosts) = std::move(*hosts);
    } else if (key == "http_port" || key == "pages_http_port") {
      unsigned int port = 0;
      const auto [end, parse_error] = std::from_chars(value.data(), value.data() + value.size(), port);
      if (value.empty() || value.size() > 5 || parse_error != std::errc{} ||
          end != value.data() + value.size() || port > 65535) {
        configError(path, line_number, std::string(key) + " must be 0 to 65535");
      }
      if (key == "http_port") config.http_port = static_cast<unsigned short>(port);
      else config.pages_http_port = static_cast<unsigned short>(port);
    } else {
      configError(path, line_number, "unknown field");
    }
  }
  if (!file.eof()) {
    throw std::runtime_error("could not read server configuration: " + path.string());
  }
  if (!config.backup.root.has_value() && (config.backup.copy_to.has_value() || config.backup.copy_key.has_value() ||
                                          config.backup.copy_port.has_value())) {
    throw std::runtime_error("server configuration sets backup_copy_* without backup_root: " + path.string());
  }
  for (const auto& shared : config.ci_host_paths) {
    for (const auto& place : config.paths) {
      const auto relative = shared.lexically_normal().lexically_relative(place.lexically_normal());
      if (!relative.empty() && *relative.begin() != "..") {
        throw std::runtime_error("ci_host_paths would show build steps a place of the server itself, " + shared.string() +
                                 ": " + path.string());
      }
    }
  }
  if (!has_schema || config.repo_root.empty() || config.control_socket.empty()) {
    throw std::runtime_error("server configuration is missing schema_version, repo_root, or control_socket: " +
                             path.string());
  }
  return config;
}

std::string renderServerConfig(const ServerConfig& config) {
  std::string rendered = "schema_version=1\nrepo_root=" + config.repo_root.string() +
                         "\ncontrol_socket=" + config.control_socket.string() + "\n";
  if (config.state_root.has_value()) {
    rendered += "state_root=" + config.state_root->string() + "\n";
  }
  if (config.hook_directory.has_value()) {
    rendered += "hook_directory=" + config.hook_directory->string() + "\n";
  }
  if (config.http_port.has_value()) {
    rendered += "http_port=" + std::to_string(*config.http_port) + "\n";
  }
  if (!config.http_hosts.empty()) {
    rendered += "http_hosts=" + formatHttpHostList(config.http_hosts) + "\n";
  }
  if (config.http_public_actions) rendered += "http_public_actions=true\n";
  if (config.ssh_clone_target.has_value()) {
    rendered += "ssh_clone_target=" + *config.ssh_clone_target + "\n";
  }
  if (config.ci_build_root.has_value()) {
    rendered += "ci_build_root=" + config.ci_build_root->string() + "\n";
  }
  if (config.ci_cache_root.has_value()) {
    rendered += "ci_cache_root=" + config.ci_cache_root->string() + "\n";
  }
  if (config.ci_timeout_seconds.has_value()) {
    rendered += "ci_timeout_seconds=" + std::to_string(*config.ci_timeout_seconds) + "\n";
  }
  if (config.ci_max_log_bytes.has_value()) {
    rendered += "ci_max_log_bytes=" + std::to_string(*config.ci_max_log_bytes) + "\n";
  }
  if (config.ci_poll_seconds.has_value()) {
    rendered += "ci_poll_seconds=" + std::to_string(*config.ci_poll_seconds) + "\n";
  }
  if (config.ci_rescan_seconds.has_value()) {
    rendered += "ci_rescan_seconds=" + std::to_string(*config.ci_rescan_seconds) + "\n";
  }
  if (config.ci_lease_seconds.has_value()) {
    rendered += "ci_lease_seconds=" + std::to_string(*config.ci_lease_seconds) + "\n";
  }
  if (config.ci_claim_delay_ms.has_value()) {
    rendered += "ci_claim_delay_ms=" + std::to_string(*config.ci_claim_delay_ms) + "\n";
  }
  if (config.ci_queue_timeout_seconds.has_value()) {
    rendered += "ci_queue_timeout_seconds=" + std::to_string(*config.ci_queue_timeout_seconds) + "\n";
  }
  if (!config.ci_runner_labels.empty()) {
    rendered += "ci_runner_labels=" + formatCiLabelList(config.ci_runner_labels) + "\n";
  }
  if (config.ci_max_attempts.has_value()) {
    rendered += "ci_max_attempts=" + std::to_string(*config.ci_max_attempts) + "\n";
  }
  if (config.ci_allow_network) {
    rendered += "ci_allow_network=true\n";
  }
  if (config.ci_allow_degraded) {
    rendered += "ci_allow_degraded=true\n";
  }
  if (!config.ci_host_paths.empty()) {
    rendered += "ci_host_paths=" + formatCiHostPaths(config.ci_host_paths) + "\n";
  }
  if (config.ci_artifact_retention_days.has_value()) {
    rendered += "ci_artifact_retention_days=" + std::to_string(*config.ci_artifact_retention_days) + "\n";
  }
  if (config.ci_artifact_max_retention_days.has_value()) {
    rendered += "ci_artifact_max_retention_days=" + std::to_string(*config.ci_artifact_max_retention_days) + "\n";
  }
  if (config.ci_artifact_max_bytes.has_value()) {
    rendered += "ci_artifact_max_bytes=" + std::to_string(*config.ci_artifact_max_bytes) + "\n";
  }
  if (config.ci_artifact_max_project_bytes.has_value()) {
    rendered += "ci_artifact_max_project_bytes=" + std::to_string(*config.ci_artifact_max_project_bytes) + "\n";
  }
  if (config.ci_artifact_max_total_bytes.has_value()) {
    rendered += "ci_artifact_max_total_bytes=" + std::to_string(*config.ci_artifact_max_total_bytes) + "\n";
  }
  if (config.ci_runs_keep.has_value()) {
    rendered += "ci_runs_keep=" + std::to_string(*config.ci_runs_keep) + "\n";
  }
  if (config.ci_cleanup_interval_seconds.has_value()) {
    rendered += "ci_cleanup_interval_seconds=" + std::to_string(*config.ci_cleanup_interval_seconds) + "\n";
  }
  if (config.ci_artifact_keep_latest.has_value()) {
    rendered += std::string("ci_artifact_keep_latest=") + (*config.ci_artifact_keep_latest ? "true" : "false") + "\n";
  }
  if (config.pages_root.has_value()) {
    rendered += "pages_root=" + config.pages_root->string() + "\n";
  }
  if (config.pages_http_port.has_value()) {
    rendered += "pages_http_port=" + std::to_string(*config.pages_http_port) + "\n";
  }
  if (config.pages_public_url.has_value()) {
    rendered += "pages_public_url=" + *config.pages_public_url + "\n";
  }
  if (!config.pages_http_hosts.empty()) {
    rendered += "pages_http_hosts=" + formatHttpHostList(config.pages_http_hosts) + "\n";
  }
  if (config.pages_keep_versions.has_value()) {
    rendered += "pages_keep_versions=" + std::to_string(*config.pages_keep_versions) + "\n";
  }
  rendered += renderBackupSettings(config.backup);
  return rendered;
}

}  // namespace ckgit
