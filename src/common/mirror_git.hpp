// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// How the mirror code runs Git and ssh. Internal: see ckgit/mirror_push.hpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/mirror_push.hpp"
#include "ckgit/process.hpp"

namespace ckgit {

// A private temporary directory, removed with everything in it.
class MirrorScratch {
 public:
  explicit MirrorScratch(const std::filesystem::path& root);
  ~MirrorScratch();
  MirrorScratch(const MirrorScratch&) = delete;
  MirrorScratch& operator=(const MirrorScratch&) = delete;
  const std::filesystem::path& path() const { return path_; }
  std::filesystem::path file(std::string_view name, const std::vector<std::string>& lines) const;

 private:
  std::filesystem::path path_;
};

// Reads the hosted repository. It never writes to it and takes no lock in it,
// so its refs change while a run is under way: refs() is one picture of them,
// the questions about history are about objects, and stillHolds() compares the
// picture with the present before and while something is sent.
// Every function throws MirrorInterrupted when should_continue says stop.
class MirrorGit {
 public:
  using Environment = std::map<std::string, std::optional<std::string>>;
  MirrorGit(std::filesystem::path repository, std::function<bool()> should_continue,
            const std::filesystem::path& scratch_root);

  MirrorLocalRefs refs();
  bool hasCommit(const std::string& object);
  // True when `older` is `newer` or one of its ancestors.
  bool contains(const std::string& newer, const std::string& older);
  // What every branch and tag names now.
  std::map<std::string, std::string> values();
  // True when the refs still justify these pushes: a branch contains the
  // commit, a tag names the object, and what is deleted there is absent here.
  bool stillHolds(const std::vector<MirrorPlannedPush>& pushes);
  std::set<std::string> tagsIn(const std::map<std::string, MirrorTag>& tags, const std::vector<std::string>& commits);
  // The size of all objects reachable from `wanted` and not from `excluded`,
  // compressed as they are stored; std::nullopt when Git cannot tell.
  std::optional<std::uint64_t> storedBytes(const std::vector<std::string>& wanted,
                                           const std::vector<std::string>& excluded);
  // The first-parent line up to `tip`, oldest first.
  std::vector<std::string> mainLine(const std::string& tip, const std::vector<std::string>& excluded);

  ProcessResult local(std::vector<std::string> arguments, std::size_t limit,
                      const std::vector<std::string>* input = nullptr,
                      const std::function<void(std::string_view)>& on_output = {});
  const std::filesystem::path& repository() const { return repository_; }
  const MirrorScratch& scratch() const { return scratch_; }
  const Environment& environment() const { return environment_; }

 private:
  std::map<std::string, std::string> listRefs(std::vector<std::string> arguments);

  std::filesystem::path repository_;
  std::function<bool()> should_continue_;
  MirrorScratch scratch_;
  Environment environment_;
};

// Talks to the destination of one mirror. Throws MirrorTransportError when it
// cannot, and MirrorInterrupted.
class MirrorRemote {
 public:
  MirrorRemote(MirrorGit& git, const MirrorPaths& paths, const MirrorConfig& config, const MirrorRunOptions& options);

  std::map<std::string, std::string> refs();
  MirrorRelation relation(const std::string& ref, const std::string& here, const std::string& there);
  MirrorPushReport push(const std::vector<MirrorPlannedPush>& pushes,
                        const std::function<void(std::string_view)>& on_progress);

 private:
  std::filesystem::path workspace(std::string_view name);
  ProcessResult run(const std::filesystem::path& workspace, std::vector<std::string> arguments, std::size_t limit,
                    const std::function<void(std::string_view)>& on_output);

  MirrorGit& git_;
  std::string address_;
  const MirrorRunOptions& options_;
  MirrorGit::Environment environment_;
};

}  // namespace ckgit
