// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/mirror_service.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/repository_settings.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/validation.hpp"

namespace {

// One push may update every branch and tag of a large history at once; the
// bounds only need to exclude absurd input, not a real first publish.
constexpr std::size_t kMaximumInputBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaximumRefUpdates = 200000;

bool isValidUtf8(std::string_view value) {
  std::size_t index = 0;
  while (index < value.size()) {
    const auto lead = static_cast<unsigned char>(value[index]);
    if (lead < 0x80) {
      ++index;
      continue;
    }
    std::size_t length = 0;
    std::uint32_t codepoint = 0;
    std::uint32_t min_codepoint = 0;
    if ((lead & 0xe0) == 0xc0) {
      length = 2;
      codepoint = lead & 0x1f;
      min_codepoint = 0x80;
    } else if ((lead & 0xf0) == 0xe0) {
      length = 3;
      codepoint = lead & 0x0f;
      min_codepoint = 0x800;
    } else if ((lead & 0xf8) == 0xf0) {
      length = 4;
      codepoint = lead & 0x07;
      min_codepoint = 0x10000;
    } else {
      return false;
    }
    if (index + length > value.size()) return false;
    for (std::size_t offset = 1; offset < length; ++offset) {
      const auto cont = static_cast<unsigned char>(value[index + offset]);
      if ((cont & 0xc0) != 0x80) return false;
      codepoint = (codepoint << 6) | (cont & 0x3f);
    }
    if (codepoint < min_codepoint || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
      return false;
    }
    index += length;
  }
  return true;
}

bool isValidReceiveRef(std::string_view value) {
  if (value.rfind("refs/", 0) != 0 || value.size() <= 5 || value.size() > 512 || !isValidUtf8(value)) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](unsigned char character) {
    return character >= 0x21 && character != 0x7f && character != '\\';
  });
}

std::string readUpdates() {
  std::array<char, 1024> buffer{};
  std::string input;
  while (true) {
    const ssize_t received = read(STDIN_FILENO, buffer.data(), buffer.size());
    if (received == 0) {
      return input;
    }
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received < 0 || input.size() + static_cast<std::size_t>(received) > kMaximumInputBytes) {
      throw std::runtime_error("post-receive input is invalid or exceeds its limit");
    }
    input.append(buffer.data(), static_cast<std::size_t>(received));
  }
}

// Returns the names of the updated refs.
std::vector<std::string> validateUpdates(std::string_view input) {
  std::vector<std::string> refs;
  if (input.empty()) {
    return refs;
  }
  if (input.back() != '\n') {
    throw std::runtime_error("post-receive input has invalid framing");
  }
  std::size_t updates = 0;
  std::size_t start = 0;
  while (start < input.size()) {
    const std::size_t newline = input.find('\n', start);
    if (newline == std::string_view::npos || newline == start || ++updates > kMaximumRefUpdates) {
      throw std::runtime_error("post-receive input has too many or malformed updates");
    }
    const std::string_view line = input.substr(start, newline - start);
    const std::size_t first_space = line.find(' ');
    const std::size_t second_space = first_space == std::string_view::npos ? std::string_view::npos :
        line.find(' ', first_space + 1);
    if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
        line.find(' ', second_space + 1) != std::string_view::npos) {
      throw std::runtime_error("post-receive input has invalid update fields");
    }
    const std::string_view old_id = line.substr(0, first_space);
    const std::string_view new_id = line.substr(first_space + 1, second_space - first_space - 1);
    const std::string_view ref_name = line.substr(second_space + 1);
    if (!ckgit::isValidObjectId(old_id) || !ckgit::isValidObjectId(new_id) || old_id.size() != new_id.size() ||
        !isValidReceiveRef(ref_name)) {
      throw std::runtime_error("post-receive input contains unsafe ref data");
    }
    refs.emplace_back(ref_name);
    start = newline + 1;
  }
  return refs;
}

// A CI-enabled push queues one job per updated branch head or tag for the
// separate runner (the runner decides whether a tag build is a release). A
// deleted tag instead drops that tag's release and its assets. Like a dashboard
// event, a failure here must never fail an already-accepted push.
void enqueueCiJobs(const char* state_root, const std::string& project, const std::string& client_id,
                   std::string_view updates, const std::filesystem::path& repository) {
  if (state_root == nullptr) return;
  const bool ci_enabled = ckgit::isProjectCiEnabled(state_root, project);
  const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  std::size_t start = 0;
  while (start < updates.size()) {
    const std::size_t newline = updates.find('\n', start);
    const std::string_view line = updates.substr(start, newline - start);
    start = newline + 1;
    const std::size_t first = line.find(' ');
    const std::size_t second = line.find(' ', first + 1);
    const std::string_view new_id = line.substr(first + 1, second - first - 1);
    const std::string_view ref = line.substr(second + 1);
    const bool is_head = ref.rfind("refs/heads/", 0) == 0;
    const bool is_tag = ref.rfind("refs/tags/", 0) == 0;
    if (!is_head && !is_tag) continue;                                      // branches and tags only
    const bool deletion = new_id.find_first_not_of('0') == std::string_view::npos;
    if (is_tag && deletion) {
      const std::string_view tag = ref.substr(std::string_view("refs/tags/").size());
      if (ckgit::isValidReleaseTag(tag)) {
        try {
          ckgit::removeCiRelease(state_root, project, std::string(tag));
        } catch (const std::exception& error) {
          std::cerr << "ckgit post-receive: release cleanup failed for " << tag << ": " << error.what() << "\n";
        }
      }
      continue;
    }
    if (!ci_enabled || deletion) continue;                                  // disabled CI or branch deletion queues nothing
    ckgit::CiJobRequest job;
    job.project_name = project;
    job.ref = std::string(ref);
    job.commit_id = std::string(new_id);
    job.client_id = client_id;
    job.queued_epoch_seconds = now;
    try {
      job.job_id = ckgit::nextCiId(state_root);
      ckgit::enqueueCiWorkflow(state_root, repository, job);
    } catch (const std::exception& error) {
      std::cerr << "ckgit post-receive: CI enqueue failed for " << ref << ": " << error.what() << "\n";
    }
  }
}

int run() {
  const char* state_root = std::getenv("CKGIT_STATE_ROOT");
  const char* client_id = std::getenv("CKGIT_CLIENT_ID");
  const char* project_name = std::getenv("CKGIT_PROJECT_NAME");
  const char* control_socket = std::getenv("CKGIT_CONTROL_SOCKET");
  const char* repository_root = std::getenv("CKGIT_REPOSITORY_ROOT");
  if (state_root == nullptr && client_id == nullptr && project_name == nullptr) {
    return 0;  // A local administrative push has no authenticated SSH identity to record.
  }
  if (client_id == nullptr || project_name == nullptr ||
      !ckgit::isValidClientId(client_id) || !ckgit::isValidProjectName(project_name)) {
    throw std::runtime_error("post-receive environment is incomplete or unsafe");
  }
  const std::string updates = readUpdates();
  const auto refs = validateUpdates(updates);
  if (!updates.empty()) {
    // The hosted repository, or the one the hook runs inside.
    const std::filesystem::path repository = repository_root != nullptr
                                                 ? std::filesystem::path(repository_root) / (std::string(project_name) + ".git")
                                                 : std::filesystem::path(".");
    std::exception_ptr event_failure;
    try {
      ckgit::syncReceivedPush(repository, refs);
    } catch (const std::exception& error) {
      std::cerr << "ckgit post-receive: the push was accepted, but it is not certain that it is on the disk: "
                << error.what() << "\n";
    }
    if (state_root != nullptr) {
      try {
        if (repository_root != nullptr) {
          ckgit::appendHostedStateEvent(repository_root, ckgit::validatedMetadataRoot(state_root),
                                         "git-push", project_name, client_id);
        } else {
          ckgit::appendStateEvent(ckgit::validatedMetadataRoot(state_root), "git-push", project_name, client_id);
        }
      } catch (...) {
        event_failure = std::current_exception();
      }
    }
    try {
      enqueueCiJobs(state_root, project_name, client_id, updates, repository);
    } catch (const std::exception& error) {
      std::cerr << "ckgit post-receive: CI enqueue failed: " << error.what() << "\n";
    }
    if (state_root != nullptr) ckgit::noteMirrorWork(state_root, project_name);
    if (control_socket != nullptr) {
      try {
        // After enqueueCiJobs above, so a freshly queued job's Pending record
        // is already on disk for this same refresh to pick up.
        ckgit::forwardControlRpc(control_socket, client_id, "refresh", {project_name}, nullptr,
                                 std::chrono::seconds(2));
      } catch (const std::exception&) {
        // Index availability must never delay or fail an already accepted push.
      }
    }
    if (event_failure) std::rethrow_exception(event_failure);
  }
  return 0;
}

}  // namespace

int main() {
  try {
    return run();
  } catch (const std::exception& error) {
    std::cerr << "ckgit post-receive: " << error.what() << "\n";
    return 1;
  }
}
