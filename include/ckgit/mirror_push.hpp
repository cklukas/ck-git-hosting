// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/mirror.hpp"

namespace ckgit {

// --- What is on this server

struct MirrorTag {
  std::string object;  // what the ref names: a commit or an annotated tag
  std::string commit;  // the commit behind it, empty when it names none
};

struct MirrorLocalRefs {
  std::map<std::string, std::string> branches;  // refs/heads/... -> commit
  std::map<std::string, MirrorTag> tags;        // refs/tags/...
  std::string default_branch;                   // short name, may be unborn
  std::vector<std::string> too_long;            // refs beyond kMaximumMirrorRefBytes
};

MirrorLocalRefs readMirrorLocalRefs(const std::filesystem::path& repository);
// Says which selected refs have a name too long to be mirrored; empty for none.
std::string describeLeftOutRefs(const MirrorConfig& config, const MirrorLocalRefs& here);

// --- What to do about each ref: pure decisions, without Git or network

enum class MirrorRelation { kSame, kHereNewer, kThereNewer, kDiverged };

// The questions about history a plan has to ask. Every one is about objects,
// never about what a ref names at the moment of the question: the repository
// changes while a run is under way, and an answer about another object than
// the one that is sent would be worthless.
struct MirrorHistory {
  // How two commits relate, asked for a branch. The second one may be known
  // only at the destination.
  std::function<MirrorRelation(const std::string& ref, const std::string& here, const std::string& there)> relation;
  // The names of those of `tags` whose commit is contained in one of `commits`.
  std::function<std::set<std::string>(const std::map<std::string, MirrorTag>& tags, const std::vector<std::string>& commits)> tags_in;
};

struct MirrorPlannedPush {
  std::string ref;
  std::string object;  // empty: delete
  // Overwrites or deletes, and only while the destination still has exactly
  // this value. Without it the push is an ordinary one, which Git and the
  // destination refuse when it would discard anything.
  std::optional<std::string> expected;
};

struct MirrorPlan {
  std::vector<MirrorRefRecord> refs;
  std::vector<MirrorPlannedPush> pushes;
};

struct MirrorPlanInput {
  const MirrorConfig& config;
  const MirrorStatus& previous;
  const MirrorLocalRefs& here;
  const std::map<std::string, std::string>& there;
  // The order being carried out, if any.
  const MirrorRequest* request{nullptr};
  std::uint64_t now{};
};

// Branches first; tags only after the branches were pushed, because a tag may
// publish only what a mirrored branch has published already. `branches` are
// the records after that push.
MirrorPlan planMirrorBranches(const MirrorPlanInput& input, const MirrorHistory& history);
MirrorPlan planMirrorTags(const MirrorPlanInput& input, const MirrorHistory& history,
                          const std::vector<MirrorRefRecord>& branches);

// --- What the other side said

struct MirrorFailure {
  MirrorProblem problem{MirrorProblem::kUnknown};
  std::string detail;  // the line that says it, printable
};
// Why a connection failed, from the output of ssh and Git (in LC_ALL=C).
MirrorFailure classifyMirrorFailure(std::string_view output);

struct MirrorPushReport {
  struct Ref {
    bool accepted{false};
    // The destination or Git found another value than expected: look again.
    bool raced{false};
    MirrorRefusal refusal{MirrorRefusal::kNone};
    std::string detail;
  };
  std::map<std::string, Ref> refs;
};
// Reads the output of `git push --porcelain`.
MirrorPushReport parseMirrorPushReport(std::string_view output);

class MirrorTransportError : public std::runtime_error {
 public:
  explicit MirrorTransportError(MirrorFailure failure)
      : std::runtime_error(failure.detail), failure_(std::move(failure)) {}
  const MirrorFailure& failure() const { return failure_; }

 private:
  MirrorFailure failure_;
};

// should_continue asked to stop, or the mirror was changed or removed.
class MirrorInterrupted : public std::runtime_error {
 public:
  MirrorInterrupted() : std::runtime_error("interrupted") {}
};

// --- Talking to the destination

struct MirrorRunOptions {
  // Asked several times a second while a program runs.
  std::function<bool()> should_continue;
  // A transfer may take as long as it needs, but not stand still for longer.
  std::chrono::milliseconds progress_limit{std::chrono::minutes(15)};
  // A push of more than this is cut into several along the history of the
  // branch: what arrived stays when the line breaks, other mirrors get their
  // turn, and providers limit the size of one push (GitHub: 2 GiB).
  std::uint64_t chunk_bytes{512ULL * 1024 * 1024};
  std::string ssh_program{"ssh"};
  // Where a run keeps its empty working repository; the temporary directory
  // of the process when empty.
  std::filesystem::path scratch_root{};
};

// The destination's branches and tags. Throws MirrorTransportError.
std::map<std::string, std::string> listMirrorDestination(const MirrorPaths& paths, const MirrorConfig& config,
                                                         const MirrorRunOptions& options);

enum class MirrorRunEnd {
  kDone,         // compared, and everything that may be pushed is there
  kContinue,     // a part of a large transfer arrived; run again soon
  kRetry,        // a passing problem; run again later
  kStopped,      // a problem that needs a person
  kInterrupted,  // asked to stop; run again
  kGone          // the mirror does not exist (any more)
};

struct MirrorRunResult {
  MirrorRunEnd end{MirrorRunEnd::kDone};
  std::string reason;  // printable, for the journal
  std::vector<std::string> pushed;  // refs changed at the destination
  // Before and after, to notice what began and what ended.
  MirrorStatus before, after;
};

// Compares one mirror with its destination and pushes what may be pushed,
// saving the status as it goes. `connect` false only looks at this server:
// when nothing differs from what was mirrored, or in manual mode without an
// order, there is no reason to call. Repeating a run is always safe.
MirrorRunResult runMirror(const MirrorPaths& paths, std::string_view project, bool connect,
                          const MirrorRunOptions& options);

// What a run would do now, without doing it: for --dry-run, and to show both
// sides before an order that overwrites or deletes. Talks to the destination.
struct MirrorForecast {
  std::vector<MirrorRefRecord> refs;
  std::vector<MirrorPlannedPush> pushes;
};
MirrorForecast forecastMirrorRun(const MirrorPaths& paths, const MirrorConfig& config, const MirrorRequest& request,
                                 const MirrorRunOptions& options);
// Everything the selection of a mirror allows to publish now, for an order in
// manual mode: refs with the objects they name at this moment.
std::map<std::string, std::string> selectedMirrorRefs(const MirrorPaths& paths, const MirrorConfig& config,
                                                      const std::filesystem::path& scratch_root = {});

// --- Before a mirror exists

struct MirrorHostKey {
  std::string type;         // ED25519, ECDSA, RSA
  std::string fingerprint;  // SHA256:...
  std::string known_hosts;  // the line to store, with its newline
};
// The keys the host offers now, the best kind first. Nobody has confirmed
// them: a person has to compare the fingerprint with the published one.
std::vector<MirrorHostKey> scanMirrorHostKeys(const MirrorAddress& address,
                                              const std::filesystem::path& scratch_root = {});
// The fingerprint of the stored, confirmed key.
std::string storedMirrorHostKeyFingerprint(const std::filesystem::path& state_root, std::string_view project);

struct MirrorPreview {
  struct Commit {
    std::string id;
    std::uint64_t epoch_seconds{};
    std::string author;
    std::string subject;
  };
  std::vector<std::string> branches;   // short names
  std::vector<std::string> tags;       // short names
  std::vector<std::string> held_back;  // tags that would publish other commits
  std::string left_out;                // names too long to be mirrored
  std::uint64_t commits{};
  std::optional<Commit> oldest, newest;
  std::optional<std::uint64_t> bytes;       // compressed, as stored here
  std::vector<std::string> mail_addresses;  // of authors and committers, sorted
  std::string default_branch;
};
// Exactly what a mirror with this selection would publish now. Commits
// contained in `published` are left out of the counts.
MirrorPreview previewMirror(const MirrorPaths& paths, const MirrorConfig& config,
                            const std::vector<std::string>& published = {},
                            const std::filesystem::path& scratch_root = {});
// The commits, sizes and addresses alone: what `object` adds to `published`.
MirrorPreview previewMirrorObject(const MirrorPaths& paths, std::string_view project, const std::string& object,
                                  const std::vector<std::string>& published, const std::filesystem::path& scratch_root = {});

}  // namespace ckgit
