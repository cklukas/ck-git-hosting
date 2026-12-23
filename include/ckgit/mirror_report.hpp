// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/mirror.hpp"

namespace ckgit {

// What a mirror's records mean for a person: the same words for
// `ckgit-admin mirror status`, the project page, the doctor and the messages.
// Nothing here contains the private key or the path to it.

enum class MirrorHealth {
  kInSync,        // the destination has everything that belongs there
  kNotStarted,    // the first push has not been ordered
  kWaiting,       // the service will push, or an order is due
  kReview,        // manual mode: something waits for an order
  kTransferring,  // being pushed now
  kRetrying,      // a passing problem; the service tries again by itself
  kDecision,      // some refs need a decision, the rest works
  kFailed,        // nothing gets through until somebody acts
  kUnreadable     // the records are damaged or from another version
};
std::string_view mirrorHealthName(MirrorHealth health);

struct MirrorRefOverview {
  std::string name;  // heads/NAME or tags/NAME
  MirrorRefState state{MirrorRefState::kWaiting};
  std::string text;    // what is the case
  std::string action;  // what to do, empty when nothing
  std::string here;
  std::string there;
  std::uint64_t since_epoch_seconds{};
};

struct MirrorOverview {
  std::string project;
  std::string destination;
  MirrorMode mode{MirrorMode::kPush};
  std::vector<std::string> branches;
  bool tags{true};
  MirrorHealth health{MirrorHealth::kUnreadable};
  std::string text;
  std::string action;
  std::string detail;  // what the other side said, or what became of an order
  std::uint64_t since_epoch_seconds{};
  std::uint64_t last_check_epoch_seconds{};
  std::uint64_t last_success_epoch_seconds{};
  std::uint64_t last_push_epoch_seconds{};
  std::size_t in_sync{};
  std::vector<MirrorRefOverview> refs;  // all that are not in sync
};

MirrorOverview describeMirror(const MirrorConfig& config, const MirrorStatus& status,
                              const std::optional<MirrorRequest>& request = std::nullopt, std::string_view progress = {});
// The same with what the queue of the service adds: work it has not begun, and
// whether it runs at all. std::nullopt when the project has no mirror. Damaged
// records do not throw: they are a state of the mirror like any other.
std::optional<MirrorOverview> loadMirrorOverview(const std::filesystem::path& state_root, std::string_view project);

// How far the service is with an order.
enum class MirrorOrderState {
  kWaiting,  // not begun
  kRunning,  // begun, no attempt has ended yet
  kFailed,   // an attempt ended with a passing problem; the service tries again
  kDone,     // carried out, or ended for good; the status says which
  kReplaced, // a later order took its place before it was carried out
  kEnded     // the mirror was removed, or starts over with another key
};
MirrorOrderState mirrorOrderState(const std::filesystem::path& state_root, std::string_view project, std::string_view order);

std::string renderMirrorListText(const std::vector<MirrorOverview>& mirrors);
std::string renderMirrorStatusText(const MirrorOverview& mirror);
std::string renderMirrorsJson(const std::vector<MirrorOverview>& mirrors);
// The section of the project page: what is the case, without any action. The
// commands to run are shown as text.
std::string renderMirrorSection(const MirrorOverview& mirror);

// What needs somebody's attention: at once when only a person can help, and
// after some hours of failing when it might still pass by itself.
struct MirrorTrouble {
  std::string project;
  std::string text;
  std::string action;
  std::uint64_t since_epoch_seconds{};
};
inline constexpr std::uint64_t kMirrorPatienceSeconds = 6 * 3600;
std::optional<MirrorTrouble> mirrorTrouble(const MirrorOverview& mirror, std::uint64_t now);
std::vector<MirrorTrouble> findMirrorTroubles(const std::filesystem::path& state_root, std::uint64_t now);

// The event a run is worth, if any: "mirror-failed" and "mirror-recovered"
// when that changed, "mirror-pushed" when something arrived.
std::optional<std::string> mirrorRunEvent(const MirrorConfig& config, const MirrorStatus& before,
                                          const MirrorStatus& after, bool pushed, std::uint64_t now);

// heads/NAME or tags/NAME of a full ref name.
std::string mirrorRefLabel(std::string_view ref);

}  // namespace ckgit
