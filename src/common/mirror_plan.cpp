// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/mirror_push.hpp"

#include <algorithm>
#include <array>
#include <cctype>

#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::string_view kHeads = "refs/heads/";
constexpr std::string_view kTags = "refs/tags/";

std::string valueOr(const std::map<std::string, std::string>& refs, const std::string& ref) {
  const auto found = refs.find(ref);
  return found == refs.end() ? std::string() : found->second;
}

// The record to continue with: what earlier runs know, with the present
// values. A run that ended between a push and the note about it left the
// attempted value behind; when the destination has exactly that, it was us.
MirrorRefRecord continueRecord(const MirrorPlanInput& input, const std::string& ref, std::string here) {
  MirrorRefRecord record;
  if (const auto* previous = input.previous.find(ref)) record = *previous;
  record.ref = ref;
  // Something changed on one side: whatever happened before was no obstacle.
  if (record.here != here || record.there != valueOr(input.there, ref)) record.raced = 0;
  record.here = std::move(here);
  record.there = valueOr(input.there, ref);
  if (!record.attempt.empty() && record.there == record.attempt) record.pushed = record.there;
  record.attempt.clear();
  record.detail.clear();
  return record;
}

void settle(MirrorRefRecord& record, const MirrorPlanInput& input, MirrorRefState state) {
  const auto* previous = input.previous.find(record.ref);
  if (previous == nullptr || previous->state != state || record.since_epoch_seconds == 0)
    record.since_epoch_seconds = input.now;
  record.state = state;
  if (state != MirrorRefState::kWaiting) record.raced = 0;
  if (state == MirrorRefState::kInSync) record.pushed = record.there;
  if (state == MirrorRefState::kRefused) {
    if (previous != nullptr) record.detail = previous->detail;
  } else if (record.refused != record.here || state == MirrorRefState::kInSync) {
    record.refused.clear();
    record.refusal = MirrorRefusal::kNone;
  }
}

// An order for one ref that still describes both sides exactly as the
// administrator saw them. To delete was confirmed for a ref that was gone here.
const MirrorRequest::Replace* orderFor(const MirrorPlanInput& input, const std::string& ref, const std::string& here,
                                       const std::string& there) {
  if (input.request == nullptr || !input.request->replace) return nullptr;
  const auto& replace = *input.request->replace;
  return replace.ref == ref && replace.there == there && replace.here == here ? &replace : nullptr;
}

const MirrorRequest::Replace* orderFor(const MirrorPlanInput& input, const MirrorRefRecord& record) {
  return orderFor(input, record.ref, record.here, record.there);
}

// The ref at the destination that keeps `ref` from being created there, or
// nothing: Git cannot hold both feature and feature/x. The order being
// carried out may remove it first. Without this look the destination would
// refuse the push after receiving everything, in words of its own that may
// sound like a passing trouble.
std::string nameInTheWay(const MirrorPlanInput& input, const std::string& ref) {
  const auto stays = [&](const std::string& other, const std::string& there) {
    const bool here = input.here.branches.contains(other) || input.here.tags.contains(other);
    return here || orderFor(input, other, {}, there) == nullptr;
  };
  const auto prefix = ref.starts_with(kHeads) ? kHeads.size() : kTags.size();
  for (auto slash = ref.find('/', prefix); slash != std::string::npos; slash = ref.find('/', slash + 1)) {
    const auto found = input.there.find(ref.substr(0, slash));
    if (found != input.there.end() && stays(found->first, found->second)) return found->first;
  }
  const auto below = ref + "/";
  for (auto found = input.there.lower_bound(below); found != input.there.end() && found->first.starts_with(below); ++found)
    if (stays(found->first, found->second)) return found->first;
  return {};
}

// True when the destination refused exactly this object before. It would be
// refused again after sending everything once more. A new order of the
// administrator clears the note, and so does another commit.
bool refusedBefore(const MirrorRefRecord& record) {
  return !record.refused.empty() && record.refused == record.here;
}

// The object that may be pushed for a ref now: what is here, or in manual
// mode only what an order approved.
std::string approvedObject(const MirrorPlanInput& input, const MirrorRefRecord& record) {
  if (input.config.mode == MirrorMode::kPush) return record.here;
  return input.request == nullptr ? std::string() : valueOr(input.request->approved, record.ref);
}

}  // namespace

MirrorPlan planMirrorBranches(const MirrorPlanInput& input, const MirrorHistory& history) {
  MirrorPlan plan;
  // Present branches that are selected, the ones named in the configuration,
  // and those that were mirrored before and are still selected.
  std::set<std::string> names;
  for (const auto& [ref, object] : input.here.branches) {
    if (mirrorSelectsBranch(input.config, std::string_view(ref).substr(kHeads.size()))) names.insert(ref);
  }
  for (const auto& pattern : input.config.branches) {
    if (pattern.find('*') == std::string::npos) names.insert(std::string(kHeads) + pattern);
  }
  for (const auto& record : input.previous.refs) {
    if (record.ref.starts_with(kHeads) &&
        mirrorSelectsBranch(input.config, std::string_view(record.ref).substr(kHeads.size()))) names.insert(record.ref);
  }
  // A branch the administrator orders to delete may have left the selection.
  if (input.request != nullptr && input.request->replace && input.request->replace->here.empty() &&
      input.request->replace->ref.starts_with(kHeads)) names.insert(input.request->replace->ref);

  for (const auto& ref : names) {
    auto record = continueRecord(input, ref, valueOr(input.here.branches, ref));
    const auto* order = orderFor(input, record);
    if (!record.here.empty() && record.there.empty() && (record.pushed.empty() || order != nullptr)) {
      if (auto taken = nameInTheWay(input, ref); !taken.empty()) {
        settle(record, input, MirrorRefState::kNameTaken);
        record.detail = std::move(taken);
        plan.refs.push_back(std::move(record));
        continue;
      }
    }
    if (order != nullptr) {
      if (order->here.empty()) {
        if (!record.there.empty()) plan.pushes.push_back({ref, {}, record.there});
      } else if (record.there.empty()) {
        plan.pushes.push_back({ref, record.here, std::nullopt});
      } else if (record.there != record.here) {
        plan.pushes.push_back({ref, record.here, record.there});
      }
      settle(record, input, record.there == record.here ? MirrorRefState::kInSync : MirrorRefState::kWaiting);
      plan.refs.push_back(std::move(record));
      continue;
    }
    if (record.here.empty()) {
      if (record.pushed.empty()) {
        settle(record, input, MirrorRefState::kWaiting);
        record.detail = "this branch has no commits here yet";
      } else if (record.there.empty()) {
        continue;  // gone on both sides: nothing left to say
      } else {
        settle(record, input, MirrorRefState::kGoneHere);
      }
      plan.refs.push_back(std::move(record));
      continue;
    }
    const std::string object = approvedObject(input, record);
    // In manual mode the approved commit may be older than the branch is now.
    // If the branch no longer contains it, it was taken back after the order.
    const bool may_push = !object.empty() &&
                          (object == record.here || history.relation(ref, object, record.here) == MirrorRelation::kThereNewer);
    if (record.there == record.here) {
      settle(record, input, MirrorRefState::kInSync);
    } else if (record.there.empty()) {
      if (!record.pushed.empty()) {
        // Somebody removed it there, perhaps for a good reason.
        settle(record, input, MirrorRefState::kGoneThere);
      } else if (refusedBefore(record)) {
        settle(record, input, MirrorRefState::kRefused);
      } else {
        settle(record, input, MirrorRefState::kWaiting);
        if (may_push) plan.pushes.push_back({ref, object, std::nullopt});
      }
    } else {
      const auto relation = history.relation(ref, record.here, record.there);
      const bool rewritten = relation != MirrorRelation::kHereNewer && record.there == record.pushed;
      if (relation == MirrorRelation::kHereNewer) {
        // Whoever put it there, it is part of this branch's history.
        record.pushed = record.there;
        if (refusedBefore(record)) {
          settle(record, input, MirrorRefState::kRefused);
        } else {
          settle(record, input, MirrorRefState::kWaiting);
          if (may_push && object != record.there &&
              (object == record.here || history.relation(ref, object, record.there) == MirrorRelation::kHereNewer))
            plan.pushes.push_back({ref, object, std::nullopt});
        }
      } else if (rewritten) {
        const auto& allowed = input.config.rewrite_branches;
        const bool may_rewrite =
            std::find(allowed.begin(), allowed.end(), std::string_view(ref).substr(kHeads.size())) != allowed.end();
        if (may_rewrite && refusedBefore(record)) {
          settle(record, input, MirrorRefState::kRefused);
        } else if (may_rewrite) {
          settle(record, input, MirrorRefState::kWaiting);
          if (may_push) plan.pushes.push_back({ref, object, record.there});
        } else {
          settle(record, input, MirrorRefState::kRewrittenHere);
        }
      } else {
        settle(record, input, relation == MirrorRelation::kThereNewer ? MirrorRefState::kDestinationAhead
                                                                      : MirrorRefState::kDiverged);
      }
    }
    plan.refs.push_back(std::move(record));
  }
  return plan;
}

MirrorPlan planMirrorTags(const MirrorPlanInput& input, const MirrorHistory& history,
                          const std::vector<MirrorRefRecord>& branches) {
  MirrorPlan plan;
  std::set<std::string> names;
  if (input.config.tags) {
    for (const auto& [ref, tag] : input.here.tags) names.insert(ref);
    for (const auto& record : input.previous.refs) if (record.ref.starts_with(kTags)) names.insert(record.ref);
  }
  if (input.request != nullptr && input.request->replace && input.request->replace->ref.starts_with(kTags))
    names.insert(input.request->replace->ref);
  if (names.empty()) return plan;

  // What the destination has of the mirrored branches, and what it will have
  // once every branch gets there. The difference is why a tag waits.
  std::vector<std::string> published, selected;
  for (const auto& record : branches) {
    if (!record.ref.starts_with(kHeads)) continue;
    if (!record.here.empty()) selected.push_back(record.here);
    if (record.state == MirrorRefState::kInSync || record.state == MirrorRefState::kDestinationAhead) {
      published.push_back(record.here);
    } else if (!record.pushed.empty() && record.there == record.pushed) {
      published.push_back(record.pushed);
    }
  }
  const auto unique = [](std::vector<std::string>& values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
  };
  unique(published);
  unique(selected);
  const auto& tags = input.here.tags;
  const auto published_tags = published.empty() ? std::set<std::string>{} : history.tags_in(tags, published);
  const auto selected_tags = selected.empty()         ? std::set<std::string>{}
                             : selected == published ? published_tags
                                                     : history.tags_in(tags, selected);

  for (const auto& ref : names) {
    const auto local = input.here.tags.find(ref);
    auto record = continueRecord(input, ref, local == input.here.tags.end() ? std::string() : local->second.object);
    const bool names_commit = local != input.here.tags.end() && !local->second.commit.empty();
    record.cover = record.here.empty() || (names_commit && published_tags.contains(ref)) ? MirrorCover::kThere
                   : names_commit && selected_tags.contains(ref)                         ? MirrorCover::kHere
                                                                                         : MirrorCover::kNowhere;
    const auto* order = orderFor(input, record);
    if (!record.here.empty() && record.there.empty() && record.cover == MirrorCover::kThere &&
        (record.pushed.empty() || order != nullptr)) {
      if (auto taken = nameInTheWay(input, ref); !taken.empty()) {
        settle(record, input, MirrorRefState::kNameTaken);
        record.detail = std::move(taken);
        plan.refs.push_back(std::move(record));
        continue;
      }
    }
    // An order replaces a tag. It selects no history: that is what adding a
    // branch does, which shows what it publishes. So the rule below holds for
    // an order as well, and the record then says why nothing happened.
    if (order != nullptr && record.cover == MirrorCover::kThere) {
      if (order->here.empty()) {
        if (!record.there.empty()) plan.pushes.push_back({ref, {}, record.there});
      } else if (record.there != record.here) {
        plan.pushes.push_back({ref, record.here,
                               record.there.empty() ? std::optional<std::string>() : std::optional(record.there)});
      }
      settle(record, input, record.there == record.here ? MirrorRefState::kInSync : MirrorRefState::kWaiting);
      plan.refs.push_back(std::move(record));
      continue;
    }
    if (record.here.empty()) {
      if (record.pushed.empty() || record.there.empty()) continue;
      settle(record, input, MirrorRefState::kGoneHere);
    } else if (record.there == record.here) {
      settle(record, input, MirrorRefState::kInSync);
    } else if (!record.there.empty()) {
      settle(record, input, record.there == record.pushed ? MirrorRefState::kTagMovedHere : MirrorRefState::kTagDiffers);
    } else if (!record.pushed.empty()) {
      settle(record, input, MirrorRefState::kGoneThere);
    } else if (!names_commit) {
      settle(record, input, MirrorRefState::kHeldBack);
      record.detail = "it does not name a commit";
    } else if (record.cover == MirrorCover::kNowhere) {
      settle(record, input, MirrorRefState::kHeldBack);
    } else if (record.cover == MirrorCover::kHere) {
      settle(record, input, MirrorRefState::kWaitingForBranch);
    } else if (refusedBefore(record)) {
      settle(record, input, MirrorRefState::kRefused);
    } else {
      settle(record, input, MirrorRefState::kWaiting);
      if (approvedObject(input, record) == record.here) plan.pushes.push_back({ref, record.here, std::nullopt});
    }
    plan.refs.push_back(std::move(record));
  }
  return plan;
}

std::string describeLeftOutRefs(const MirrorConfig& config, const MirrorLocalRefs& here) {
  std::size_t count = 0;
  std::string example;
  for (const auto& ref : here.too_long) {
    if (!(ref.starts_with(kHeads) ? mirrorSelectsBranch(config, std::string_view(ref).substr(kHeads.size())) : config.tags)) continue;
    if (++count == 1) example = mirrorPrintable(std::string_view(ref).substr(std::string_view("refs/").size()), 60);
  }
  if (count == 0) return {};
  return std::to_string(count) + (count == 1 ? " branch or tag has a name" : " branches and tags have names") + " of more than " +
         std::to_string(kMaximumMirrorRefBytes) + " bytes and cannot be mirrored: " + example + (count == 1 ? "" : ", and others");
}

// --- Messages of ssh, Git and the providers

namespace {

bool containsAny(std::string_view text, std::initializer_list<std::string_view> needles) {
  return std::any_of(needles.begin(), needles.end(),
                     [&](std::string_view needle) { return text.find(needle) != std::string_view::npos; });
}

std::string lowered(std::string_view text) {
  std::string result(text);
  std::transform(result.begin(), result.end(), result.begin(),
                 [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
  return result;
}

// Lines end with a newline, or with a carriage return in progress displays.
std::vector<std::string_view> linesOf(std::string_view text) {
  std::vector<std::string_view> lines;
  while (!text.empty()) {
    const auto end = text.find_first_of("\r\n");
    if (end != 0) lines.push_back(text.substr(0, end));
    if (end == std::string_view::npos) break;
    text.remove_prefix(end + 1);
  }
  return lines;
}

struct Pattern {
  MirrorProblem problem;
  std::string_view text;  // lowercase
};

// In this order: the more definite statement first, because Git adds its
// general "could not read from remote repository" to every one of them.
constexpr std::array kPatterns{
    Pattern{MirrorProblem::kHostKeyChanged, "remote host identification has changed"},
    Pattern{MirrorProblem::kHostKeyChanged, "host key for "},
    Pattern{MirrorProblem::kHostKeyUnknown, "no matching host key type found"},
    Pattern{MirrorProblem::kHostKeyUnknown, "host key is known for"},
    Pattern{MirrorProblem::kHostKeyUnknown, "host key verification failed"},
    Pattern{MirrorProblem::kKeyReadOnly, "marked as read only"},
    Pattern{MirrorProblem::kKeyReadOnly, "write access to repository not granted"},
    Pattern{MirrorProblem::kKeyReadOnly, "this deploy key does not have write access"},
    Pattern{MirrorProblem::kRepositoryReadOnly, "repository was archived"},
    Pattern{MirrorProblem::kRepositoryReadOnly, "repository is archived"},
    Pattern{MirrorProblem::kRepositoryReadOnly, "repository has been locked"},
    Pattern{MirrorProblem::kRepositoryMissing, "repository not found"},
    Pattern{MirrorProblem::kRepositoryMissing, "does not appear to be a git repository"},
    Pattern{MirrorProblem::kRepositoryMissing, "project you were looking for could not be found"},
    Pattern{MirrorProblem::kKeyRefused, "permission denied (publickey"},
    Pattern{MirrorProblem::kKeyRefused, "permission denied (hostbased"},
    Pattern{MirrorProblem::kKeyRefused, "too many authentication failures"},
    Pattern{MirrorProblem::kKeyRefused, "no supported authentication methods"},
    Pattern{MirrorProblem::kNetwork, "could not resolve hostname"},
    Pattern{MirrorProblem::kNetwork, "connection refused"},
    Pattern{MirrorProblem::kNetwork, "connection timed out"},
    Pattern{MirrorProblem::kNetwork, "operation timed out"},
    Pattern{MirrorProblem::kNetwork, "network is unreachable"},
    Pattern{MirrorProblem::kNetwork, "no route to host"},
    Pattern{MirrorProblem::kNetwork, "host is down"},
    Pattern{MirrorProblem::kNetwork, "connection reset"},
    Pattern{MirrorProblem::kNetwork, "connection closed"},
    Pattern{MirrorProblem::kNetwork, "connection to "},
    Pattern{MirrorProblem::kNetwork, "not responding"},
    Pattern{MirrorProblem::kNetwork, "broken pipe"},
    Pattern{MirrorProblem::kNetwork, "kex_exchange_identification"},
    Pattern{MirrorProblem::kNetwork, "banner exchange"},
    Pattern{MirrorProblem::kNetwork, "hung up unexpectedly"},
    Pattern{MirrorProblem::kNetwork, "early eof"},
    Pattern{MirrorProblem::kNetwork, "unexpected disconnect"},
    Pattern{MirrorProblem::kNetwork, "connection died"},
};

// The remote part of a line such as "remote: error: GH001: ...".
std::string_view withoutRemotePrefix(std::string_view line) {
  constexpr std::string_view kPrefix = "remote:";
  if (line.starts_with(kPrefix)) line.remove_prefix(kPrefix.size());
  while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
  return line;
}

struct Refusal {
  MirrorRefusal refusal{MirrorRefusal::kOther};
  std::string detail;
};

Refusal classifyRefusal(std::string_view reason, const std::vector<std::string_view>& lines) {
  struct Sign {
    MirrorRefusal refusal;
    std::string_view text;  // lowercase
  };
  constexpr std::array kSigns{
      Sign{MirrorRefusal::kSecret, "push cannot contain secrets"},
      Sign{MirrorRefusal::kSecret, "push protection"},
      Sign{MirrorRefusal::kSecret, "secret detected"},
      Sign{MirrorRefusal::kLargeFile, "exceeds github's file size limit"},
      Sign{MirrorRefusal::kLargeFile, "gh001"},
      Sign{MirrorRefusal::kLargeFile, "file size limit"},
      Sign{MirrorRefusal::kLargeFile, "larger than the allowed"},
      Sign{MirrorRefusal::kTooMuchData, "pack exceeds maximum allowed size"},
      Sign{MirrorRefusal::kTooMuchData, "repository exceeds its size limit"},
      Sign{MirrorRefusal::kTooMuchData, "size quota"},
      Sign{MirrorRefusal::kRule, "gh006"},
      Sign{MirrorRefusal::kRule, "gh013"},
      Sign{MirrorRefusal::kRule, "protected branch"},
      Sign{MirrorRefusal::kRule, "rule violations"},
      Sign{MirrorRefusal::kRule, "hook declined"},
      Sign{MirrorRefusal::kRule, "not allowed"},
      Sign{MirrorRefusal::kRule, "denied by"},
      Sign{MirrorRefusal::kRule, "deny"},
      Sign{MirrorRefusal::kRule, "refusing"},
      Sign{MirrorRefusal::kRule, "prohibited"},
  };
  for (const auto& sign : kSigns) {
    for (const auto line : lines) {
      if (!line.starts_with("remote:")) continue;
      if (lowered(line).find(sign.text) != std::string::npos)
        return {sign.refusal, mirrorPrintable(withoutRemotePrefix(line))};
    }
    if (lowered(reason).find(sign.text) != std::string::npos) return {sign.refusal, mirrorPrintable(reason)};
  }
  return {MirrorRefusal::kOther, mirrorPrintable(reason)};
}

}  // namespace

MirrorFailure classifyMirrorFailure(std::string_view output) {
  const auto lines = linesOf(output);
  for (const auto& pattern : kPatterns) {
    for (const auto line : lines) {
      const auto text = lowered(line);
      if (text.find(pattern.text) == std::string::npos) continue;
      // "Host key for NAME has changed and you have requested strict checking."
      if (pattern.text == "host key for " && text.find("has changed") == std::string::npos) continue;
      return {pattern.problem, mirrorPrintable(withoutRemotePrefix(line))};
    }
  }
  for (const auto line : lines) {
    if (containsAny(lowered(line), {"fatal:", "error:"})) return {MirrorProblem::kUnknown, mirrorPrintable(withoutRemotePrefix(line))};
  }
  return {MirrorProblem::kUnknown, lines.empty() ? "no answer" : mirrorPrintable(withoutRemotePrefix(lines.back()))};
}

MirrorPushReport parseMirrorPushReport(std::string_view output) {
  MirrorPushReport report;
  const auto lines = linesOf(output);
  for (const auto line : lines) {
    // FLAG TAB FROM:TO TAB SUMMARY [ (REASON)]
    if (line.size() < 4 || line[1] != '\t' || std::string_view(" +-*!=").find(line[0]) == std::string_view::npos) continue;
    const auto second = line.find('\t', 2);
    if (second == std::string_view::npos) continue;
    const auto refs = line.substr(2, second - 2);
    const auto summary = line.substr(second + 1);
    const auto colon = refs.find(':');
    if (colon == std::string_view::npos) continue;
    const auto ref = refs.substr(colon + 1);
    if (!ref.starts_with("refs/")) continue;
    MirrorPushReport::Ref result;
    if (line[0] != '!') {
      result.accepted = true;
    } else {
      auto reason = summary;
      if (const auto open = summary.find(" ("); open != std::string_view::npos && summary.ends_with(')'))
        reason = summary.substr(open + 2, summary.size() - open - 3);
      // "[rejected]" is this side's Git, "[remote rejected]" the destination.
      // A lock or an update that lost a race over there is no refusal either,
      // unless it happens again and again: the caller counts.
      if (summary.starts_with("[rejected]") || summary.starts_with("[remote failure]") ||
          containsAny(reason, {"failed to update ref", "cannot lock ref", "failed to lock", "incorrect old value",
                               "reference already exists", "internal server error"})) {
        result.raced = true;
        result.detail = mirrorPrintable(reason);
      } else {
        auto refusal = classifyRefusal(reason, lines);
        result.refusal = refusal.refusal;
        result.detail = std::move(refusal.detail);
      }
    }
    report.refs.insert_or_assign(std::string(ref), std::move(result));
  }
  return report;
}

}  // namespace ckgit
