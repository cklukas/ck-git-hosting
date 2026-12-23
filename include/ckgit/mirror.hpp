// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// A ref with a longer name is left out of every mirror and named as such. The
// records hold names up to this length, for writing as for reading.
inline constexpr std::size_t kMaximumMirrorRefBytes = 1024;

// A mirror copies selected branches and tags of one hosted project to one
// repository on another server, over SSH. What reaches a public repository
// cannot be taken back, so everything here errs on the side of not pushing:
// a mirror exists only for a project it was added for, publishes only the refs
// that were confirmed, never overwrites or deletes on its own, and is bound to
// the one repository it was made for (see MirrorConfig::id).
//
// Files of a mirror, all private, in STATE_ROOT/projects/PROJECT/mirror:
//   mirror.ini   what was confirmed (this structure: MirrorConfig)
//   status.ini   what the service knows about each ref (MirrorStatus)
//   request.ini  the last order of the administrator (MirrorRequest)
//   progress     the transfer in progress, for display only
//   key.pub, known_hosts   the public key, and the confirmed key of the host
//   run.lock     held by the one process that talks to the destination
// The private key is a file in STATE_ROOT/secrets. The directory belongs to the
// project's metadata, so removing a project removes its mirror and the key.

// Where a mirror pushes to: user@host:path or ssh://user@host[:port]/path.
struct MirrorAddress {
  std::string user;
  std::string host;
  std::optional<unsigned short> port;
  std::string path;
  bool url_form{false};

  // The address as Git receives it.
  std::string text() const;
  // host, or [host]:port for a port other than 22: the name in known_hosts.
  std::string knownHostName() const;
};

// Accepts only the two SSH forms above, from a narrow character set: no other
// transport, no option-like user, host or path, nothing a shell or SSH would
// expand. Throws std::invalid_argument saying what is wrong.
MirrorAddress parseMirrorAddress(std::string_view text);

// True when both addresses name the same repository: the host without regard
// to case, and the path without a leading '/' or a trailing ".git".
bool sameMirrorDestination(const MirrorAddress& left, const MirrorAddress& right);

// kPush publishes after every accepted push. kManual publishes only what
// `ckgit-admin mirror push` ordered, for projects reviewed here first.
enum class MirrorMode { kPush, kManual };
std::string_view mirrorModeName(MirrorMode mode);
std::optional<MirrorMode> parseMirrorMode(std::string_view name);

struct MirrorConfig {
  std::string project;
  // 32 hexadecimal digits, also stored inside the bare repository. A
  // repository without the same id (a new project of the same name, a
  // restored or renamed one) is not the one that was confirmed.
  std::string id;
  std::string address;
  MirrorMode mode{MirrorMode::kPush};
  // Branch names, or patterns in which '*' stands for any characters. The
  // default branch is stored by name: selecting another default branch later
  // must not publish that one without a question.
  std::vector<std::string> branches;
  // Tags that name a commit contained in a mirrored branch.
  bool tags{true};
  // Branches (names, no patterns) that may be rewritten at the destination
  // when they were rewritten here.
  std::vector<std::string> rewrite_branches;
  // False until the administrator orders the first push: the key has to be
  // added at the destination first, and nothing is tried before that.
  bool started{false};
  std::uint64_t created_epoch_seconds{};
};

// A branch name, or a pattern that is a valid branch name with every '*'
// replaced by a letter.
bool isValidMirrorBranchPattern(std::string_view pattern);
bool mirrorPatternMatches(std::string_view pattern, std::string_view branch);
bool mirrorSelectsBranch(const MirrorConfig& config, std::string_view branch);

// Why a mirror as a whole does not get through.
enum class MirrorProblem {
  kNone,
  kNetwork,             // unreachable, connection lost: tried again by itself
  kKeyRefused,          // the destination does not know the key
  kKeyReadOnly,         // the key may read but not write
  kKeyMissing,          // no private key here (a restored backup has none)
  kHostKeyUnknown,      // the host offers a key of a kind never confirmed
  kHostKeyChanged,      // the host offers another key than the confirmed one
  kRepositoryMissing,   // no such repository, or the key does not belong to it
  kRepositoryReadOnly,  // archived or otherwise closed for writing
  kOtherRepository,     // the hosted repository is not the confirmed one
  kLocal,               // Git or the disk failed on this server
  kBusy,                // a ref changed there or was in use during the push
  kUnknown              // tried again by itself, like kNetwork
};
std::string_view mirrorProblemName(MirrorProblem problem);
std::optional<MirrorProblem> parseMirrorProblem(std::string_view name);
// True for problems that only a person can end. They are tried again after a
// command of the administrator and with the daily comparison, not in between.
bool mirrorProblemIsPermanent(MirrorProblem problem);

enum class MirrorRefState {
  kInSync,            // the destination has what this server has
  kWaiting,           // to be pushed (in manual mode: after an order)
  kHeldBack,          // tag: would publish commits of no mirrored branch
  kWaitingForBranch,  // tag: its branch did not get there yet
  kDestinationAhead,  // branch: the destination has newer commits
  kDiverged,          // branch: each side has commits the other lacks
  kRewrittenHere,     // branch: no longer contains what was mirrored
  kTagMovedHere,      // tag: names something else here than what was mirrored
  kTagDiffers,        // tag: the destination has another one of this name
  kGoneHere,          // mirrored, but no longer present on this server
  kGoneThere,         // mirrored, but removed at the destination
  kNameTaken,         // the destination has a ref that excludes this name
  kRefused            // the destination refused exactly this object
};
std::string_view mirrorRefStateName(MirrorRefState state);
std::optional<MirrorRefState> parseMirrorRefState(std::string_view name);
// True when something from here does not get there until somebody decides. A
// destination with newer commits, and a ref removed on one side, are told but
// are no trouble: nothing is left to push.
bool mirrorRefStateIsStopped(MirrorRefState state);

// Why the destination refused one ref.
enum class MirrorRefusal { kNone, kRule, kLargeFile, kSecret, kTooMuchData, kOther };
std::string_view mirrorRefusalName(MirrorRefusal refusal);
std::optional<MirrorRefusal> parseMirrorRefusal(std::string_view name);

// Where the commit of a tag is, seen from the mirrored branches. A tag carries
// its whole history along, so it may be sent only when the destination has
// that history already, whoever asks for it.
enum class MirrorCover {
  kThere,   // in what the destination has of a mirrored branch
  kHere,    // in a mirrored branch, but not at the destination yet
  kNowhere  // in no mirrored branch, or it names no commit
};
std::string_view mirrorCoverName(MirrorCover cover);
std::optional<MirrorCover> parseMirrorCover(std::string_view name);

struct MirrorRefRecord {
  std::string ref;  // full name: refs/heads/... or refs/tags/...
  MirrorRefState state{MirrorRefState::kWaiting};
  std::string here;     // this server's object id, empty when absent
  std::string pushed;   // the last value this server knows it put (or found) there
  std::string there;    // the destination's value at the last comparison
  std::string attempt;  // written before a push: what the destination may have now
  std::string refused;  // the object the destination refused
  MirrorRefusal refusal{MirrorRefusal::kNone};
  MirrorCover cover{MirrorCover::kThere};  // of a tag; without meaning for a branch
  // Runs in a row that sent exactly this object and got an answer that sounds
  // like a race, with nothing changed on either side in between.
  unsigned raced{};
  std::uint64_t since_epoch_seconds{};  // when the state began
  std::string detail;                   // one printable line, may be empty
};

struct MirrorStatus {
  std::uint64_t last_check_epoch_seconds{};    // the destination answered
  std::uint64_t last_success_epoch_seconds{};  // ... and nothing was left to push
  std::uint64_t last_push_epoch_seconds{};     // a ref changed there
  std::uint64_t last_run_epoch_seconds{};
  MirrorProblem problem{MirrorProblem::kNone};
  std::string problem_detail;
  std::uint64_t problem_since_epoch_seconds{};
  std::string taken_request;  // id of the order a run has started on
  std::string done_request;   // id of the last order that is finished
  std::string request_note;   // what became of it, when not simply done
  std::string left_out;       // refs that cannot be mirrored, may be empty
  std::vector<MirrorRefRecord> refs;  // sorted: branches, then tags

  const MirrorRefRecord* find(std::string_view ref) const;
};

// What the administrator ordered. A push order in manual mode names the exact
// objects that were approved: commits pushed here later are not part of it,
// even when the order is carried out late because the network was down.
struct MirrorRequest {
  std::string id;
  std::uint64_t epoch_seconds{};
  // Refs and the objects approved for them. Used in manual mode only.
  std::map<std::string, std::string> approved;
  // One ref to overwrite or to delete, with the value the administrator saw at
  // the destination and here; an order for any other values is void. An empty
  // `there` recreates a ref that was removed there; an empty `here` deletes one
  // that no longer exists here. A tag whose commit is not at the destination
  // with a mirrored branch stays here in spite of an order.
  struct Replace {
    std::string ref;
    std::string there;
    std::string here;
  };
  std::optional<Replace> replace;
};

// --- Store. Every function validates names, refuses symlinks and files that
// are not private, and throws std::runtime_error on unreadable data. Nothing
// here ever creates the mirror directory except createMirror(): a late write
// for a removed mirror fails instead of bringing it back.

struct MirrorPaths {
  std::filesystem::path repo_root;
  std::filesystem::path state_root;
};

std::filesystem::path mirrorDirectory(const std::filesystem::path& state_root, std::string_view project);
// Where the private key is, for ssh -i. Nothing else ever opens it.
std::filesystem::path mirrorKeyPath(const std::filesystem::path& state_root, std::string_view project);
// The names of all projects with a mirror, sorted.
std::vector<std::string> listMirrors(const std::filesystem::path& state_root);
std::optional<MirrorConfig> loadMirrorConfig(const std::filesystem::path& state_root, std::string_view project);
MirrorStatus loadMirrorStatus(const std::filesystem::path& state_root, std::string_view project);
std::optional<MirrorRequest> loadMirrorRequest(const std::filesystem::path& state_root, std::string_view project);
std::string readMirrorProgress(const std::filesystem::path& state_root, std::string_view project);
// The public half of the key ("ssh-ed25519 AAAA... comment"), or empty.
std::string readMirrorPublicKey(const std::filesystem::path& state_root, std::string_view project);
bool mirrorHasKey(const std::filesystem::path& state_root, std::string_view project);

// Creates the mirror with a new key pair and binds it to the repository.
// `known_hosts` is the confirmed host key line. Assigns config.id.
MirrorConfig createMirror(const MirrorPaths& paths, MirrorConfig config, std::string_view known_hosts);
// Replaces the configuration `before` of an existing mirror, and only that one:
// what somebody confirmed was made from it, and must not undo what another
// command changed meanwhile. A new address starts over: a new key pair (a
// deploy key serves one repository), the given host key, no remembered refs,
// and not started.
void updateMirror(const MirrorPaths& paths, const MirrorConfig& before, const MirrorConfig& config,
                  const std::optional<std::string>& known_hosts = std::nullopt);
// Makes a new key pair and binds the mirror to the present repository of this
// name (after a restore). The mirror is not started afterwards.
void renewMirrorKey(const MirrorPaths& paths, std::string_view project);
// For the mirror whose host key was confirmed, not for one made since.
void replaceMirrorKnownHosts(const MirrorPaths& paths, const MirrorConfig& mirror, std::string_view known_hosts);
// Ends the mirror, waits for a running transfer to stop, and deletes the key.
// Returns false when there was none.
bool removeMirror(const MirrorPaths& paths, std::string_view project);
// For the removal of a project, which removes the mirror directory with the
// other metadata: deletes the private key. The caller holds the state lock;
// `state_root` is the open state directory.
void removeMirrorKey(int state_root, std::string_view project);
// True when the hosted repository carries the id of this configuration.
bool mirrorBelongsToRepository(const std::filesystem::path& repo_root, const MirrorConfig& config);

// Saves what a run found, only while the mirror still has the id the run
// started with. `should_continue` bounds the wait for the state lock, which a
// backup may hold for a long time. Returns false when the mirror is gone or
// another one, or when should_continue asked to stop. A status that could not
// be read again is refused, and the one before it stays.
bool saveMirrorStatus(const std::filesystem::path& state_root, std::string_view project, std::string_view mirror_id,
                      const MirrorStatus& status, const std::function<bool()>& should_continue = {});
void saveMirrorRequest(const std::filesystem::path& state_root, std::string_view project, MirrorRequest& request);
void writeMirrorProgress(const std::filesystem::path& state_root, std::string_view project, std::string_view text);

// The lock of the one process that may talk to the destination of a mirror.
class MirrorRunLock {
 public:
  MirrorRunLock() = default;
  ~MirrorRunLock();
  MirrorRunLock(MirrorRunLock&& other) noexcept;
  MirrorRunLock& operator=(MirrorRunLock&& other) noexcept;
  // An empty lock when another process holds it or the mirror is gone.
  static MirrorRunLock tryAcquire(const std::filesystem::path& state_root, std::string_view project);
  // True while some process holds it.
  static bool isHeld(const std::filesystem::path& state_root, std::string_view project);
  explicit operator bool() const { return descriptor_ >= 0; }

 private:
  explicit MirrorRunLock(int descriptor) : descriptor_(descriptor) {}
  int descriptor_{-1};
};

// The record formats, exposed for tests. Parsing is strict: a record this
// version does not fully understand must not be acted on.
std::string formatMirrorConfig(const MirrorConfig& config);
MirrorConfig parseMirrorConfig(std::string_view text, std::string_view project);
std::string formatMirrorStatus(const MirrorStatus& status);
MirrorStatus parseMirrorStatus(std::string_view text);
std::string formatMirrorRequest(const MirrorRequest& request);
MirrorRequest parseMirrorRequest(std::string_view text);

// One line of remote output for people: control characters and invalid UTF-8
// replaced, spaces collapsed, at most `maximum` bytes.
std::string mirrorPrintable(std::string_view text, std::size_t maximum = 300);

}  // namespace ckgit
