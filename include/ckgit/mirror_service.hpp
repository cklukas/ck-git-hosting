// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <optional>
#include <string_view>

#include "ckgit/outbox.hpp"

namespace ckgit {

// Mirroring inside ck-outboxd. The queue "mirror" holds at most one waiting
// record per project, which says "look at this mirror": what to push is
// decided when the work is done, from the refs as they are then. So ten pushes
// in a second are one push there, and doing the work twice is harmless.

inline constexpr std::string_view kMirrorQueue = "mirror";

// For the receive hook, after an accepted push. A project without a mirror
// costs one look at a file name. Never throws: the push is accepted already,
// and the daily comparison finds what could not be noted.
void noteMirrorWork(const std::filesystem::path& state_root, std::string_view project) noexcept;

// For the administrator's commands: due now, even while an earlier failure
// makes the mirror wait.
void orderMirrorWork(const std::filesystem::path& state_root, std::string_view project);

struct MirrorServiceOptions {
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
  // The dashboard's control socket, told about every change of a mirror.
  std::optional<std::filesystem::path> control_socket;
};

// Adds the lane that pushes and the job that compares every mirror with its
// destination once a day.
void addMirrorParts(OutboxParts& parts, const MirrorServiceOptions& options);

}  // namespace ckgit
