// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/integrity_check.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>
#include <vector>

#include "ckgit/backup_status.hpp"
#include "ckgit/recovery.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/system_clock.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {
namespace fs = std::filesystem;

std::vector<std::string> hostedProjects(const fs::path& repo_root) {
  std::vector<std::string> names;
  for (const auto& entry : fs::directory_iterator(repo_root)) {
    const auto name = entry.path().stem().string();
    if (entry.path().extension() == ".git" && isValidProjectName(name) && fs::is_directory(entry.symlink_status())) names.push_back(name);
  }
  std::sort(names.begin(), names.end());
  return names;
}

}  // namespace

IntegritySummary checkRepositories(const IntegrityCheck& check) {
  const auto log = [&](const std::string& text) { if (check.log) check.log(text); };
  const auto now = [&] {
    return check.clock ? check.clock()
                       : static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count());
  };
  const auto root = validatedRepositoryRoot(check.repo_root);
  auto names = hostedProjects(root);
  if (check.project.has_value()) {
    if (!std::binary_search(names.begin(), names.end(), *check.project)) {
      throw std::runtime_error("no hosted project named " + *check.project);
    }
    names = {*check.project};
  }
  try {
    removeRestoreLeftovers(root, check.state_root);
  } catch (const std::exception& error) {
    log(std::string("what an interrupted restore left behind could not be removed: ") + error.what());
  }
  // A clock that is ahead would forget what was deleted yesterday.
  const bool clock_is_right = (check.clock_synchronised ? check.clock_synchronised() : systemClockSynchronised()).value_or(true);
  if (!clock_is_right) log("the clock is not synchronised, so no deleted branch or tag is forgotten for its age");
  for (const auto& name : names) {
    if (!clock_is_right) break;
    try {
      if (const auto expired = expireDeletedRefs(root, name, now()); expired != 0) {
        log(name + ": forgot " + std::to_string(expired) + " branch(es) or tag(s) deleted more than 90 days ago");
      }
    } catch (const std::exception& error) {
      log(name + ": " + error.what());
    }
  }
  {
    auto results = loadIntegrityResults(check.state_root);
    std::stable_sort(names.begin(), names.end(), [&](const std::string& left, const std::string& right) {
      const auto time = [&](const std::string& name) {
        const auto found = results.find(name);
        // A check in the future was made with a wrong clock, whenever that was.
        return found == results.end() || found->second.checked_at > now() + kClockTolerance ? 0 : found->second.checked_at;
      };
      return time(left) < time(right);
    });
  }
  IntegritySummary summary;
  const auto started = std::chrono::steady_clock::now();
  for (const auto& name : names) {
    if (check.budget.count() != 0 && std::chrono::steady_clock::now() - started >= check.budget) {
      ++summary.waiting;
      continue;
    }
    const auto repository = root / (name + ".git");
    IntegrityResult result;
    const auto began = std::chrono::steady_clock::now();
    // A push or a repack can move an object while Git looks for it. Damage is
    // still there the second time.
    for (int attempt = 0; attempt < 2; ++attempt) {
      try {
        checkRepository(repository, true);
        result.intact = true;
        result.detail.clear();
        break;
      } catch (const std::exception& error) {
        result.intact = false;
        result.detail = error.what();
      }
    }
    if (!fs::exists(repository)) continue;  // removed in the meantime
    result.checked_at = now();
    result.seconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count());
    ++summary.checked;
    if (!result.intact) ++summary.damaged;
    log(name + (result.intact ? ": intact" : ": damaged: " + result.detail) + " (" + formatDuration(result.seconds) + ")");
    // Read again: another check may have finished one meanwhile.
    auto results = loadIntegrityResults(check.state_root);
    results[name] = std::move(result);
    std::erase_if(results, [&](const auto& entry) { return !fs::exists(root / (entry.first + ".git")); });
    saveIntegrityResults(check.state_root, results);
  }
  return summary;
}

}  // namespace ckgit
