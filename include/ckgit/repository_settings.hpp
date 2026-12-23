// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// Settings every hosted repository needs beyond the ones that say what a push
// may do. New and restored repositories get them at once; the daemon adds them
// to repositories that older versions created.
//
// core.fsync: a push is confirmed to its sender, who may then delete the only
// other copy. Git's own default leaves small pushes (loose objects) and refs to
// the kernel, which writes them up to half a minute later; a power cut in
// between loses a confirmed commit or leaves an empty object file behind. Git
// before 2.36 does not know the setting and gets core.fsyncObjectFiles instead.
//
// transfer.hideRefs: refs/ckgit/ holds what the administrator deleted, for a
// while. Clients neither see nor write it.
//
// receive.fsckObjects is deliberately not among them. Git already recomputes
// the hash of every object it receives and refuses a push with a missing one,
// so nothing damaged on the way gets in. The setting would additionally refuse
// flaws of form that old but intact histories have (padded file modes, odd time
// zones), and a server that people move their old projects to must take those.
// The scheduled integrity check looks at everything that is stored.
inline constexpr std::string_view kDeletedRefPrefix = "refs/ckgit/deleted/";

// The values of one repository's own config file, by lower-case
// "section.key" or "section.subsection.key". Includes are not followed and no
// process is started, so it is cheap enough for a check that runs every few
// minutes. Throws when the file cannot be read.
std::map<std::string, std::vector<std::string>> readRepositoryConfig(const std::filesystem::path& repository);

// The keys of the settings above that this repository lacks.
std::vector<std::string> missingRepositorySettings(const std::filesystem::path& repository);

// Adds what is missing through Git, which replaces the config file atomically,
// so a push that runs at the same time is not disturbed. Returns whether
// anything changed.
bool applyRepositorySettings(const std::filesystem::path& repository);

// Whether the installed Git is at least MAJOR.MINOR.
bool gitVersionAtLeast(int major, int minor);

// The settings above bring the content of a push to the disk, but Git never
// asks for the directory entries that lead to it. post-receive does, before the
// client is told that the push was accepted. `refs` are the full names of the
// updated refs.
void syncReceivedPush(const std::filesystem::path& repository, const std::vector<std::string>& refs);

}  // namespace ckgit
