// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/mirror_push.hpp"

#include <algorithm>
#include <charconv>
#include <ctime>
#include <fstream>
#include <iterator>
#include <sstream>

#include "ckgit/repository_store.hpp"
#include "ckgit/validation.hpp"
#include "mirror_git.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr std::string_view kHeads = "refs/heads/";
// One command line must stay far below the limits of the system.
constexpr std::size_t kTagsPerPush = 200;
// So many runs may lose what looks like a race for the same object; with the
// growing delays of the service that is a quarter of an hour. Nothing changed
// on either side meanwhile, so it is no race, and sending it for ever is no use.
constexpr unsigned kRaces = 5;

std::uint64_t now() { return static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr))); }

std::string shortName(std::string_view ref) {
  for (const std::string_view prefix : {std::string_view("refs/heads/"), std::string_view("refs/tags/")})
    if (ref.starts_with(prefix)) return std::string(ref.substr(prefix.size()));
  return std::string(ref);
}

// The view of this server alone cannot answer a question about the other side.
class NeedConnection : public std::exception {};

// How a branch here relates to the destination's value, from this server's
// history, from what an earlier run found out, or else by asking there.
MirrorRelation relationOf(MirrorGit& git, MirrorRemote* remote, const MirrorStatus& previous, const std::string& ref,
                          const std::string& ours, const std::string& theirs) {
  if (ours == theirs) return MirrorRelation::kSame;
  if (git.hasCommit(theirs)) {
    if (git.contains(ours, theirs)) return MirrorRelation::kHereNewer;
    return git.contains(theirs, ours) ? MirrorRelation::kThereNewer : MirrorRelation::kDiverged;
  }
  if (const auto* known = previous.find(ref); known != nullptr && known->there == theirs) {
    // Mirrored from here and no longer present here: the branch was
    // rewritten and the old commits have been cleaned up.
    if (known->pushed == theirs) return MirrorRelation::kDiverged;
    if (known->here == ours && known->state == MirrorRefState::kDestinationAhead) return MirrorRelation::kThereNewer;
    if (known->here == ours && known->state == MirrorRefState::kDiverged) return MirrorRelation::kDiverged;
  }
  if (remote == nullptr) throw NeedConnection();
  return remote->relation(ref, ours, theirs);
}

MirrorHistory historyOf(MirrorGit& git, MirrorRemote* remote, const MirrorStatus& previous) {
  return {[&git, remote, &previous](const std::string& ref, const std::string& ours, const std::string& theirs) {
            return relationOf(git, remote, previous, ref, ours, theirs);
          },
          [&git](const std::map<std::string, MirrorTag>& tags, const std::vector<std::string>& commits) { return git.tagsIn(tags, commits); }};
}

// A run decides from one picture of the configuration and of the refs, and both
// change while it asks, compares and sends. Before anything is sent this looks
// whether the picture still holds, and again and again while it is sent. So a
// transfer does not begin, or ends within seconds, when the mirror is removed
// or changed, when the project is removed or renamed, and when a branch or tag
// no longer has what is sent. The last one is what somebody does who finds a
// password in the history just in time.
class Watch {
 public:
  Watch(const MirrorPaths& paths, const MirrorConfig& config, std::function<bool()> outer)
      : paths_(paths), config_(config), text_(formatMirrorConfig(config)), outer_(std::move(outer)) {}

  bool operator()() {
    if (changed_ || gone_ || rewritten_) return false;
    if (outer_ && !outer_()) return false;
    if (Clock::now() - last_config_ >= std::chrono::seconds(1) && !sameMirror()) return false;
    if (checking_ || git_ == nullptr || Clock::now() - last_refs_ < std::chrono::seconds(2)) return true;
    try {
      return sameRefs();
    } catch (const MirrorInterrupted&) {
      return false;
    } catch (const std::exception&) {
      rewritten_ = true;  // it cannot be told, so nothing more is sent
      return false;
    }
  }

  // Directly before these are sent; stays with them until sent().
  void sending(MirrorGit& git, const std::vector<MirrorPlannedPush>& pushes) {
    git_ = &git;
    pushes_ = pushes;
    if (!sameMirror() || !sameRefs()) throw MirrorInterrupted();
  }
  void sent() {
    git_ = nullptr;
    pushes_.clear();
  }

  MirrorRunEnd end() const {
    if (gone_) return MirrorRunEnd::kGone;
    return changed_ || rewritten_ ? MirrorRunEnd::kContinue : MirrorRunEnd::kInterrupted;
  }
  void markGone() { gone_ = true; }
  bool outerContinues() const { return !outer_ || outer_(); }

 private:
  bool sameMirror() {
    std::optional<MirrorConfig> current;
    try { current = loadMirrorConfig(paths_.state_root, config_.project); } catch (const std::exception&) {}
    gone_ = !current || current->id != config_.id;
    changed_ = !gone_ && (formatMirrorConfig(*current) != text_ || !mirrorBelongsToRepository(paths_.repo_root, config_));
    last_config_ = Clock::now();
    return !gone_ && !changed_;
  }

  // Runs Git, which asks this object in turn whether to go on.
  bool sameRefs() {
    checking_ = true;
    try {
      rewritten_ = !git_->stillHolds(pushes_);
    } catch (...) {
      checking_ = false;
      throw;
    }
    checking_ = false;
    last_refs_ = Clock::now();
    return !rewritten_;
  }

  const MirrorPaths& paths_;
  const MirrorConfig& config_;
  std::string text_;
  std::function<bool()> outer_;
  MirrorGit* git_{nullptr};
  std::vector<MirrorPlannedPush> pushes_;
  Clock::time_point last_config_{Clock::now()}, last_refs_{};
  bool changed_{false}, gone_{false}, rewritten_{false}, checking_{false};
};

class Run {
 public:
  Run(const MirrorPaths& paths, MirrorConfig config, bool connect, const MirrorRunOptions& options)
      : paths_(paths), config_(std::move(config)), connect_(connect), watch_(paths_, config_, options.should_continue),
        options_(options) {
    options_.should_continue = [this] { return watch_(); };
  }

  MirrorRunResult execute() {
    result_.before = status_ = loadMirrorStatus(paths_.state_root, config_.project);
    writeMirrorProgress(paths_.state_root, config_.project, "");
    if (!config_.started) return finish(MirrorRunEnd::kDone, "the first push has not been ordered yet");
    try {
      work();
    } catch (const MirrorInterrupted&) {
      result_.end = watch_.end();
      result_.reason = result_.end == MirrorRunEnd::kGone          ? "the mirror was removed"
                       : result_.end == MirrorRunEnd::kInterrupted ? "the service was stopped"
                                                                   : "the mirror, a branch or a tag changed meanwhile";
    } catch (const MirrorTransportError& error) {
      problem(error.failure().problem, error.failure().detail);
    } catch (const std::exception& error) {
      // Deliberately not swallowed when the status cannot be saved either:
      // then the caller has to say it.
      problem(MirrorProblem::kLocal, mirrorPrintable(error.what()));
    }
    result_.after = status_;
    return std::move(result_);
  }

 private:
  MirrorRunResult finish(MirrorRunEnd end, std::string reason) {
    result_.end = end;
    result_.reason = std::move(reason);
    result_.after = status_;
    return std::move(result_);
  }

  void save() {
    if (!saveMirrorStatus(paths_.state_root, config_.project, config_.id, status_, [this] { return watch_.outerContinues(); })) {
      if (watch_.outerContinues()) watch_.markGone();
      throw MirrorInterrupted();
    }
  }

  void problem(MirrorProblem kind, const std::string& detail) {
    // The same problem as at the end of the run before goes on, even when this
    // run got further at first: only then does somebody hear of it in the end.
    const auto& before = result_.before;
    status_.problem_since_epoch_seconds =
        before.problem == kind && before.problem_since_epoch_seconds != 0 ? before.problem_since_epoch_seconds : now();
    status_.problem = kind;
    status_.problem_detail = detail;
    status_.last_run_epoch_seconds = now();
    // An order meets a definite end: its author sees the reason and repeats
    // it. It must not be carried out by surprise days later.
    if (mirrorProblemIsPermanent(kind)) finishRequest("");
    result_.end = mirrorProblemIsPermanent(kind) ? MirrorRunEnd::kStopped : MirrorRunEnd::kRetry;
    result_.reason = detail;
    try {
      try {
        save();
      } catch (const MirrorInterrupted&) {
        throw;
      } catch (const std::exception&) {
        // What this run found about the refs cannot be stored. The problem
        // can, with the records that are on the disk already.
        status_.refs = result_.before.refs;
        save();
      }
    } catch (const MirrorInterrupted&) {
      result_.end = watch_.end();
    }
  }

  void finishRequest(const std::string& note) {
    if (!request_) return;
    status_.done_request = request_->id;
    status_.request_note = mirrorPrintable(note, 600);
    request_.reset();
  }

  void work() {
    request_ = loadMirrorRequest(paths_.state_root, config_.project);
    if (request_ && request_->id == status_.done_request) request_.reset();
    if (request_ && status_.taken_request != request_->id) {
      status_.taken_request = request_->id;
      status_.request_note.clear();
      // A new order tries once more what the destination refused, for example
      // after a rule was changed there.
      for (auto& item : status_.refs) {
        if (item.state == MirrorRefState::kRefused) item.state = MirrorRefState::kWaiting;
        item.refused.clear();
        item.refusal = MirrorRefusal::kNone;
        item.raced = 0;
      }
      save();
    }
    if (!mirrorBelongsToRepository(paths_.repo_root, config_)) {
      problem(MirrorProblem::kOtherRepository, "the repository is not the one this mirror was confirmed for");
      return;
    }
    if (!mirrorHasKey(paths_.state_root, config_.project)) {
      problem(MirrorProblem::kKeyMissing, "the private key of this mirror is missing");
      return;
    }
    if (!connect_ && !request_ && mirrorProblemIsPermanent(status_.problem)) {
      result_.end = MirrorRunEnd::kStopped;
      result_.reason = status_.problem_detail;
      return;
    }
    previous_ = status_;
    MirrorGit git(bareRepositoryPath(paths_.repo_root, config_.project), options_.should_continue, options_.scratch_root);
    const auto here = git.refs();
    status_.left_out = describeLeftOutRefs(config_, here);
    if (!connect_ && !request_ && compareLocally(git, here)) return;

    MirrorRemote remote(git, paths_, config_, options_);
    auto there = remote.refs();
    status_.last_check_epoch_seconds = now();
    status_.problem = MirrorProblem::kNone;
    status_.problem_detail.clear();
    status_.problem_since_epoch_seconds = 0;

    const MirrorPlanInput input{config_, previous_, here, there, request_ ? &*request_ : nullptr, now()};
    const auto history = historyOf(git, &remote, previous_);

    auto branches = planMirrorBranches(input, history);
    // The tags are planned after the push; until then their old records stay.
    status_.refs = branches.refs;
    for (const auto& record : previous_.refs) if (!record.ref.starts_with(kHeads)) status_.refs.push_back(record);
    const bool complete = pushBranches(git, remote, branches.pushes, there);
    if (!complete) {
      status_.last_run_epoch_seconds = now();
      save();
      result_.end = MirrorRunEnd::kContinue;
      result_.reason = "a part of a large transfer has arrived";
      return;
    }
    std::vector<MirrorRefRecord> branch_records;
    for (const auto& record : status_.refs) if (record.ref.starts_with(kHeads)) branch_records.push_back(record);
    auto tags = planMirrorTags(input, history, branch_records);
    status_.refs = std::move(branch_records);
    status_.refs.insert(status_.refs.end(), tags.refs.begin(), tags.refs.end());
    std::vector<MirrorPlannedPush> group;
    for (auto& push : tags.pushes) if (push.expected) pushGroup(git, remote, {push}, there);
    for (auto& push : tags.pushes) {
      if (push.expected) continue;
      group.push_back(std::move(push));
      if (group.size() == kTagsPerPush) { pushGroup(git, remote, std::move(group), there); group.clear(); }
    }
    if (!group.empty()) pushGroup(git, remote, std::move(group), there);
    conclude();
  }

  // Without a connection: is there anything to call the destination for?
  bool compareLocally(MirrorGit& git, const MirrorLocalRefs& here) {
    if (status_.last_check_epoch_seconds == 0 || status_.problem != MirrorProblem::kNone) return false;
    std::map<std::string, std::string> there;
    for (const auto& record : status_.refs) {
      if (!record.attempt.empty()) return false;
      if (!record.there.empty()) there.emplace(record.ref, record.there);
    }
    const MirrorPlanInput input{config_, previous_, here, there, nullptr, now()};
    const auto history = historyOf(git, nullptr, previous_);
    try {
      auto branches = planMirrorBranches(input, history);
      if (!branches.pushes.empty()) return false;
      auto tags = planMirrorTags(input, history, branches.refs);
      if (!tags.pushes.empty()) return false;
      status_.refs = std::move(branches.refs);
      status_.refs.insert(status_.refs.end(), tags.refs.begin(), tags.refs.end());
    } catch (const NeedConnection&) {
      return false;
    }
    status_.last_run_epoch_seconds = now();
    save();
    result_.end = MirrorRunEnd::kDone;
    result_.reason = "nothing to push";
    return true;
  }

  MirrorRefRecord& record(const std::string& ref) {
    const auto found = std::find_if(status_.refs.begin(), status_.refs.end(), [&](const auto& item) { return item.ref == ref; });
    if (found != status_.refs.end()) return *found;
    MirrorRefRecord created;
    created.ref = ref;
    status_.refs.push_back(std::move(created));
    return status_.refs.back();
  }

  // Pushes branches up to the size of one part. False when more remains.
  bool pushBranches(MirrorGit& git, MirrorRemote& remote, std::vector<MirrorPlannedPush>& pushes,
                    std::map<std::string, std::string>& there) {
    std::vector<MirrorPlannedPush> group;
    std::uint64_t room = std::max<std::uint64_t>(options_.chunk_bytes, 1);
    bool complete = true;
    for (auto& push : pushes) {
      if (push.expected) { pushGroup(git, remote, {push}, there); continue; }
      if (!complete) continue;
      std::vector<std::string> known;
      for (const auto& [ref, object] : there) known.push_back(object);
      for (const auto& planned : group) known.push_back(planned.object);
      const auto bytes = git.storedBytes({push.object}, known).value_or(0);
      if (bytes <= room) {
        room -= bytes;
        group.push_back(std::move(push));
        continue;
      }
      complete = false;
      if (!group.empty()) continue;
      const auto target = push.object;
      push.object = part(git, push, known, bytes);
      complete = push.object == target;
      group.push_back(std::move(push));
      if (complete) room = 0;
    }
    if (!group.empty()) pushGroup(git, remote, std::move(group), there);
    return complete || !raced_.empty();
  }

  // A commit on the main line of the branch up to which about one part of the
  // data is sent. It has to contain what the destination has, or the push
  // would not be an ordinary one.
  std::string part(MirrorGit& git, const MirrorPlannedPush& push, const std::vector<std::string>& known, std::uint64_t bytes) {
    const auto line = git.mainLine(push.object, known);
    if (line.size() < 2) return push.object;
    std::size_t first = 0;
    if (const auto* before = status_.find(push.ref); before != nullptr && !before->there.empty()) {
      std::size_t low = 0, high = line.size() - 1;
      while (low < high) {
        const auto middle = low + (high - low) / 2;
        if (git.contains(line[middle], before->there)) high = middle; else low = middle + 1;
      }
      first = low;
    }
    const double share = static_cast<double>(options_.chunk_bytes) / static_cast<double>(bytes);
    auto index = std::min(line.size() - 1, static_cast<std::size_t>(share * static_cast<double>(line.size())));
    while (index > first) {
      const auto size = git.storedBytes({line[index]}, known).value_or(0);
      if (size <= options_.chunk_bytes + options_.chunk_bytes / 2) break;
      const double shrink = static_cast<double>(options_.chunk_bytes) / static_cast<double>(size);
      index = std::min(index - 1, static_cast<std::size_t>(shrink * static_cast<double>(index)));
    }
    return line[std::max(index, first)];
  }

  void pushGroup(MirrorGit& git, MirrorRemote& remote, std::vector<MirrorPlannedPush> group, std::map<std::string, std::string>& there) {
    // On the disk before anything is sent: if this process ends in between,
    // the next run recognizes its own work at the destination.
    for (const auto& push : group) record(push.ref).attempt = push.object;
    save();
    auto last_note = Clock::now() - std::chrono::hours(1);
    const auto progress = [&](std::string_view bytes) {
      if (Clock::now() - last_note < std::chrono::seconds(2)) return;
      const auto start = bytes.rfind("Writing objects:");
      if (start == std::string_view::npos) return;
      last_note = Clock::now();
      writeMirrorProgress(paths_.state_root, config_.project,
                          shortName(group.front().ref) + ": " + std::string(bytes.substr(start, bytes.find_first_of("\r\n", start) - start)));
    };
    MirrorPushReport report;
    try {
      // The last step before the transfer: saving may have waited for a lock.
      watch_.sending(git, group);
      report = remote.push(group, progress);
    } catch (...) {
      watch_.sent();
      writeMirrorProgress(paths_.state_root, config_.project, "");
      throw;
    }
    watch_.sent();
    writeMirrorProgress(paths_.state_root, config_.project, "");

    const bool any_accepted = std::any_of(report.refs.begin(), report.refs.end(), [](const auto& item) { return item.second.accepted; });
    std::vector<MirrorPlannedPush> again;
    for (auto& push : group) {
      const auto found = report.refs.find(push.ref);
      if (found != report.refs.end() && found->second.accepted) {
        accept(push, there);
      } else if (found == report.refs.end() || found->second.raced) {
        auto& item = record(push.ref);
        item.attempt.clear();
        item.detail = found == report.refs.end() ? "the destination did not say what it did" : found->second.detail;
        if (++item.raced < kRaces) {
          if (raced_.empty()) raced_ = mirrorPrintable(shortName(push.ref), 100) + ": " + item.detail;
        } else {
          item.raced = 0;
          refuse(push, {false, false, MirrorRefusal::kOther, item.detail});
        }
      } else if (group.size() > 1 && !any_accepted) {
        // A provider refuses the whole push for one bad ref; apart, the
        // others get through.
        record(push.ref).attempt.clear();
        again.push_back(push);
      } else {
        refuse(push, found->second);
      }
    }
    status_.last_run_epoch_seconds = now();
    save();
    if (again.empty()) return;
    const auto half = again.begin() + static_cast<std::ptrdiff_t>((again.size() + 1) / 2);
    std::vector<MirrorPlannedPush> second(std::make_move_iterator(half), std::make_move_iterator(again.end()));
    again.erase(half, again.end());
    pushGroup(git, remote, std::move(again), there);
    if (!second.empty()) pushGroup(git, remote, std::move(second), there);
  }

  void accept(const MirrorPlannedPush& push, std::map<std::string, std::string>& there) {
    result_.pushed.push_back(push.ref);
    status_.last_push_epoch_seconds = now();
    auto& item = record(push.ref);
    item.attempt.clear();
    item.detail.clear();
    item.raced = 0;
    item.refused.clear();
    item.refusal = MirrorRefusal::kNone;
    item.there = push.object;
    if (push.object.empty()) {
      there.erase(push.ref);
      if (item.here.empty()) {
        std::erase_if(status_.refs, [&](const auto& candidate) { return candidate.ref == push.ref; });
        return;
      }
      // Remembered as mirrored once, so that it is not put back by itself.
      if (item.pushed.empty()) item.pushed = *push.expected;
      item.state = MirrorRefState::kGoneThere;
      item.since_epoch_seconds = now();
      return;
    }
    there.insert_or_assign(push.ref, push.object);
    item.pushed = push.object;
    const auto state = item.here == push.object ? MirrorRefState::kInSync : MirrorRefState::kWaiting;
    if (item.state != state) item.since_epoch_seconds = now();
    item.state = state;
  }

  void refuse(const MirrorPlannedPush& push, const MirrorPushReport::Ref& answer) {
    auto& item = record(push.ref);
    if (item.state != MirrorRefState::kRefused) item.since_epoch_seconds = now();
    item.attempt.clear();
    item.state = MirrorRefState::kRefused;
    // A part of a transfer was refused: then so is the whole.
    item.refused = item.here.empty() ? *push.expected : item.here;
    item.refusal = answer.refusal;
    item.detail = answer.detail;
  }

  void conclude() {
    status_.last_run_epoch_seconds = now();
    if (!raced_.empty()) {
      problem(MirrorProblem::kBusy, raced_);
      return;
    }
    if (request_) {
      std::string note;
      if (request_->replace) {
        const auto& order = *request_->replace;
        const auto* item = status_.find(order.ref);
        const bool carried_out = std::find(result_.pushed.begin(), result_.pushed.end(), order.ref) != result_.pushed.end();
        const bool nothing_to_do = order.here.empty() ? item == nullptr || item->there.empty()
                                                      : item != nullptr && item->there == order.here;
        if (!carried_out && !nothing_to_do) note = whyNot(order, item);
      }
      for (const auto& [ref, object] : request_->approved) {
        const auto* item = status_.find(ref);
        if (item != nullptr && item->there == object) continue;
        note += (note.empty() ? "not pushed: " : ", ") + shortName(ref);
        if (note.size() > 300) { note += ", ..."; break; }
      }
      finishRequest(note);
    }
    const bool stopped = std::any_of(status_.refs.begin(), status_.refs.end(),
                                     [](const auto& item) { return mirrorRefStateIsStopped(item.state); });
    if (!stopped) status_.last_success_epoch_seconds = status_.last_check_epoch_seconds;
    save();
    result_.end = MirrorRunEnd::kDone;
    result_.reason = stopped ? "some branches or tags need a decision" : "";
  }

  static std::string whyNot(const MirrorRequest::Replace& order, const MirrorRefRecord* item) {
    const auto name = mirrorPrintable(shortName(order.ref), 200);
    if (item != nullptr && item->state == MirrorRefState::kRefused) return "refused by the destination: " + item->detail;
    if (item != nullptr && item->state == MirrorRefState::kNameTaken)
      return "not carried out: the destination has " + mirrorPrintable(shortName(item->detail), 200) + ", which excludes the name " + name;
    if (item == nullptr || item->here != order.here || item->there != order.there || item->cover == MirrorCover::kThere)
      return "not carried out: " + name + " changed after the command; look at the status again";
    return "not carried out: the commits of the tag " + name +
           (item->cover == MirrorCover::kHere ? " have not reached the destination with their branch" : " are in no mirrored branch");
  }

  MirrorPaths paths_;
  MirrorConfig config_;
  bool connect_;
  Watch watch_;
  MirrorRunOptions options_;
  MirrorStatus status_;
  MirrorStatus previous_;  // what the plans start from
  std::optional<MirrorRequest> request_;
  MirrorRunResult result_;
  std::string raced_;  // the first ref the destination did not take this time
};

}  // namespace

MirrorRunResult runMirror(const MirrorPaths& paths, std::string_view project, bool connect, const MirrorRunOptions& options) {
  MirrorRunResult result;
  auto config = loadMirrorConfig(paths.state_root, project);
  if (!config) {
    result.end = MirrorRunEnd::kGone;
    result.reason = "the project has no mirror";
    return result;
  }
  const auto lock = MirrorRunLock::tryAcquire(paths.state_root, project);
  if (!lock) {
    result.end = MirrorRunEnd::kRetry;
    result.reason = "another process works on this mirror";
    return result;
  }
  // Again, now that no other run is under way: one may just have ended because
  // the mirror was changed.
  config = loadMirrorConfig(paths.state_root, project);
  if (!config) {
    result.end = MirrorRunEnd::kGone;
    result.reason = "the mirror was removed";
    return result;
  }
  return Run(paths, *config, connect, options).execute();
}

MirrorForecast forecastMirrorRun(const MirrorPaths& paths, const MirrorConfig& config, const MirrorRequest& request,
                                 const MirrorRunOptions& options) {
  if (!mirrorBelongsToRepository(paths.repo_root, config))
    throw std::runtime_error("the hosted repository is not the one this mirror was confirmed for");
  if (!mirrorHasKey(paths.state_root, config.project)) throw std::runtime_error("the private key of this mirror is missing");
  auto previous = loadMirrorStatus(paths.state_root, config.project);
  for (auto& item : previous.refs) item.refused.clear();  // an order tries them again
  MirrorGit git(bareRepositoryPath(paths.repo_root, config.project), options.should_continue, options.scratch_root);
  MirrorRemote remote(git, paths, config, options);
  const auto here = git.refs();
  const auto there = remote.refs();
  const MirrorPlanInput input{config, previous, here, there, &request, now()};
  const auto history = historyOf(git, &remote, previous);
  auto branches = planMirrorBranches(input, history);
  // The tags as they will be decided once these branches have arrived.
  auto arrived = branches.refs;
  for (auto& record : arrived) {
    for (const auto& push : branches.pushes) {
      if (push.ref != record.ref || push.object.empty()) continue;
      record.there = record.pushed = push.object;
      record.state = push.object == record.here ? MirrorRefState::kInSync : MirrorRefState::kWaiting;
    }
  }
  auto tags = planMirrorTags(input, history, arrived);
  MirrorForecast forecast{std::move(branches.refs), std::move(branches.pushes)};
  forecast.refs.insert(forecast.refs.end(), tags.refs.begin(), tags.refs.end());
  forecast.pushes.insert(forecast.pushes.end(), tags.pushes.begin(), tags.pushes.end());
  return forecast;
}

std::map<std::string, std::string> selectedMirrorRefs(const MirrorPaths& paths, const MirrorConfig& config, const fs::path& scratch_root) {
  MirrorGit git(bareRepositoryPath(paths.repo_root, config.project), {}, scratch_root);
  const auto here = git.refs();
  std::map<std::string, std::string> selected;
  std::vector<std::string> tips;
  for (const auto& [ref, object] : here.branches) {
    if (!mirrorSelectsBranch(config, shortName(ref))) continue;
    selected.emplace(ref, object);
    tips.push_back(object);
  }
  if (config.tags) {
    for (const auto& ref : git.tagsIn(here.tags, tips)) {
      if (const auto tag = here.tags.find(ref); tag != here.tags.end() && !tag->second.commit.empty()) selected.emplace(ref, tag->second.object);
    }
  }
  return selected;
}

std::map<std::string, std::string> listMirrorDestination(const MirrorPaths& paths, const MirrorConfig& config,
                                                         const MirrorRunOptions& options) {
  MirrorGit git(bareRepositoryPath(paths.repo_root, config.project), options.should_continue, options.scratch_root);
  return MirrorRemote(git, paths, config, options).refs();
}

MirrorLocalRefs readMirrorLocalRefs(const fs::path& repository) {
  return MirrorGit(repository, {}, {}).refs();
}

// --- Host keys

namespace {

MirrorHostKey describeHostKey(const MirrorScratch& scratch, const std::string& line) {
  const auto file = scratch.file("host-key", {line});
  const auto result = runProcess({"ssh-keygen", "-l", "-E", "sha256", "-f", file.string()}, std::chrono::seconds(30), 16 * 1024);
  // 256 SHA256:... name (ED25519)
  std::istringstream in(result.output);
  MirrorHostKey key;
  std::string bits, word;
  in >> bits >> key.fingerprint;
  while (in >> word) key.type = word;
  if (result.exit_code != 0 || !key.fingerprint.starts_with("SHA256:") || key.type.size() < 3 || key.type.front() != '(')
    throw std::runtime_error("ssh-keygen cannot read the host key: " + mirrorPrintable(result.output));
  key.type = key.type.substr(1, key.type.size() - 2);
  key.known_hosts = line + "\n";
  return key;
}

}  // namespace

std::vector<MirrorHostKey> scanMirrorHostKeys(const MirrorAddress& address, const fs::path& scratch_root) {
  const MirrorScratch scratch(scratch_root);
  const auto result = runProcess({"ssh-keyscan", "-T", "20", "-t", "ed25519,ecdsa,rsa", "-p",
                                  std::to_string(address.port.value_or(22)), "--", address.host},
                                 std::chrono::seconds(90), 256 * 1024);
  std::vector<MirrorHostKey> keys;
  std::istringstream lines(result.output);
  for (std::string line; std::getline(lines, line);) {
    // NAME TYPE BASE64: only the name asked for, only the kinds asked for.
    std::istringstream in(line);
    std::string name, type, blob, more;
    in >> name >> type >> blob;
    if (name != address.knownHostName() || blob.empty() || (in >> more) ||
        !(type == "ssh-ed25519" || type == "ssh-rsa" || type.starts_with("ecdsa-sha2-nistp"))) continue;
    keys.push_back(describeHostKey(scratch, name + " " + type + " " + blob));
  }
  if (keys.empty())
    throw std::runtime_error("cannot get the host key of " + address.host + " (port " +
                             std::to_string(address.port.value_or(22)) + "); is it reachable from this server?");
  const auto rank = [](const MirrorHostKey& key) { return key.type == "ED25519" ? 0 : key.type == "ECDSA" ? 1 : 2; };
  std::stable_sort(keys.begin(), keys.end(), [&](const auto& left, const auto& right) { return rank(left) < rank(right); });
  return keys;
}

std::string storedMirrorHostKeyFingerprint(const fs::path& state_root, std::string_view project) {
  std::ifstream in(mirrorDirectory(state_root, project) / "known_hosts", std::ios::binary);
  std::string line;
  if (!in || !std::getline(in, line)) return {};
  const MirrorScratch scratch({});
  return describeHostKey(scratch, line).fingerprint;
}

// --- Preview

namespace {

// Fills in the commits, addresses and sizes of what `tips` and `wanted` add to
// `published`.
void describeHistory(MirrorGit& git, MirrorPreview& preview, const std::vector<std::string>& tips, const std::vector<std::string>& wanted,
                     const std::vector<std::string>& published) {
  auto input = tips;
  for (const auto& object : published) input.push_back("^" + object);
  std::set<std::string> addresses;
  std::string rest;
  const auto line = [&](std::string_view text) {
    // ID TAB TIME TAB AUTHOR-MAIL TAB COMMITTER-MAIL TAB AUTHOR TAB SUBJECT
    std::vector<std::string> fields;
    for (int index = 0; index < 5; ++index) {
      const auto tab = text.find('\t');
      if (tab == std::string_view::npos) return;
      fields.emplace_back(text.substr(0, tab));
      text.remove_prefix(tab + 1);
    }
    MirrorPreview::Commit commit;
    commit.id = fields[0];
    std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), commit.epoch_seconds);
    commit.author = mirrorPrintable(fields[4], 80);
    commit.subject = mirrorPrintable(text, 80);
    ++preview.commits;
    for (const auto index : {2U, 3U}) if (addresses.size() < 10000) addresses.insert(mirrorPrintable(fields[index], 200));
    // Children come first, so of several commits of one second the last is the oldest.
    if (!preview.oldest || commit.epoch_seconds <= preview.oldest->epoch_seconds) preview.oldest = commit;
    if (!preview.newest || commit.epoch_seconds > preview.newest->epoch_seconds) preview.newest = std::move(commit);
  };
  const auto result = git.local({"log", "--no-show-signature", "--no-color", "--encoding=UTF-8", "--ignore-missing", "--stdin",
                                 "--format=%H%x09%ct%x09%ae%x09%ce%x09%an%x09%s"}, 0, &input, [&](std::string_view bytes) {
    rest += bytes;
    std::size_t start = 0;
    for (auto end = rest.find('\n'); end != std::string::npos; end = rest.find('\n', start)) {
      line(std::string_view(rest).substr(start, end - start));
      start = end + 1;
    }
    rest.erase(0, start);
  });
  if (result.exit_code != 0 || result.timed_out) throw std::runtime_error("Git cannot read the history of " + git.repository().string());
  preview.bytes = git.storedBytes(wanted, published);
  preview.mail_addresses.assign(addresses.begin(), addresses.end());
}

}  // namespace

MirrorPreview previewMirror(const MirrorPaths& paths, const MirrorConfig& config, const std::vector<std::string>& published,
                            const fs::path& scratch_root) {
  MirrorGit git(bareRepositoryPath(paths.repo_root, config.project), {}, scratch_root);
  const auto here = git.refs();
  MirrorPreview preview;
  preview.default_branch = here.default_branch;
  std::vector<std::string> tips, wanted;
  for (const auto& [ref, object] : here.branches) {
    const auto name = shortName(ref);
    if (!mirrorSelectsBranch(config, name)) continue;
    preview.branches.push_back(name);
    tips.push_back(object);
  }
  wanted = tips;
  if (config.tags) {
    const auto contained = git.tagsIn(here.tags, tips);
    for (const auto& [ref, tag] : here.tags) {
      if (!tag.commit.empty() && contained.contains(ref)) {
        preview.tags.push_back(shortName(ref));
        wanted.push_back(tag.object);
      } else {
        preview.held_back.push_back(shortName(ref));
      }
    }
  }
  preview.left_out = describeLeftOutRefs(config, here);
  if (!tips.empty()) describeHistory(git, preview, tips, wanted, published);
  return preview;
}

MirrorPreview previewMirrorObject(const MirrorPaths& paths, std::string_view project, const std::string& object,
                                  const std::vector<std::string>& published, const fs::path& scratch_root) {
  MirrorGit git(bareRepositoryPath(paths.repo_root, project), {}, scratch_root);
  MirrorPreview preview;
  describeHistory(git, preview, {object}, {object}, published);
  return preview;
}

}  // namespace ckgit
