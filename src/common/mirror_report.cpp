// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/mirror_report.hpp"

#include <algorithm>
#include <cstdio>
#include <exception>

#include "ckgit/mirror_service.hpp"
#include "ckgit/outbox.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {

std::string shortId(const std::string& object) { return object.empty() ? "nothing" : object.substr(0, 10); }

// A word of a command as it can be pasted into a shell.
std::string commandWord(const std::string& word) {
  const bool plain = !word.empty() && std::all_of(word.begin(), word.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.' ||
           c == '/' || c == '+' || c == '@';
  });
  if (plain) return word;
  std::string quoted = "'";
  for (const char c : word) { if (c == '\'') quoted += "'\\''"; else quoted += c; }
  return quoted + "'";
}

std::string command(const std::string& verb, const std::string& project, const std::string& rest = {}) {
  return "`ckgit-admin mirror " + verb + " " + project + (rest.empty() ? "" : " " + rest) + "`";
}

struct Words {
  std::string text;
  std::string action;
};

Words describeProblem(const MirrorConfig& config, MirrorProblem problem) {
  const auto& project = config.project;
  const std::string again = "Then run " + command("push", project) + ".";
  switch (problem) {
    case MirrorProblem::kNone: return {};
    case MirrorProblem::kNetwork: return {"The destination cannot be reached, or the connection broke.", "The service tries again by itself."};
    case MirrorProblem::kKeyRefused:
      return {"The destination does not accept the key of this mirror.",
              "Add the public key that " + command("key", project) + " prints to the destination repository, as a deploy key with write access. " + again};
    case MirrorProblem::kKeyReadOnly:
      return {"The key of this mirror may read the destination but not write to it.",
              "Remove the deploy key there and add it again with write access allowed. " + again};
    case MirrorProblem::kKeyMissing:
      return {"The private key of this mirror is not on this server; a restored backup does not contain it.",
              "Make a new one with " + command("key", project, "--new") + " and add it at the destination in place of the old one."};
    case MirrorProblem::kHostKeyUnknown:
      return {"The destination's host offers a host key that nobody has confirmed.",
              "Nothing is sent until it is confirmed: " + command("host-key", project) + " shows its fingerprint to compare with the one the provider publishes."};
    case MirrorProblem::kHostKeyChanged:
      return {"The destination's host has another host key than the confirmed one. Either the provider replaced it, or something else answers in its place.",
              "Look for an announcement of the provider first. " + command("host-key", project) + " shows the new fingerprint to compare and asks before it is stored."};
    case MirrorProblem::kRepositoryMissing:
      return {"The destination repository does not exist, or the key does not belong to it.",
              "Create it, or correct the address with " + command("change", project, "--address ADDRESS") + ". " + again};
    case MirrorProblem::kRepositoryReadOnly:
      return {"The destination repository is archived or closed for writing.", "Open it there, or end the mirror with " + command("remove", project) + "."};
    case MirrorProblem::kOtherRepository:
      return {"The hosted repository is not the one this mirror was confirmed for: it was restored, renamed or created again. Nothing is pushed.",
              "If it is the right one, " + command("key", project, "--new") + " binds the mirror to it with a new key. Otherwise end the mirror with " +
                  command("remove", project) + "."};
    case MirrorProblem::kLocal: return {"Git or the disk of this server failed.", "The service tries again by itself. Run `ckgit-admin doctor` if it stays."};
    case MirrorProblem::kBusy:
      return {"The destination did not take a branch or tag, because it changed or was in use there at that moment.", "The service tries again by itself."};
    case MirrorProblem::kUnknown: return {"The push failed for a reason this server does not know.", "The service tries again by itself."};
  }
  return {};
}

std::string describeRefusal(MirrorRefusal refusal) {
  switch (refusal) {
    case MirrorRefusal::kRule: return "a rule at the destination, such as a protected branch, forbids it";
    case MirrorRefusal::kLargeFile: return "a file in the history is larger than the destination allows";
    case MirrorRefusal::kSecret: return "the destination found a password or key in the history";
    case MirrorRefusal::kTooMuchData: return "it is more data than the destination allows";
    default: return "the destination refused it";
  }
}

// What replaces a tag at the destination. An order alone does not when the tag
// would carry commits there that no branch has brought.
std::string replaceTag(const MirrorConfig& config, const MirrorRefRecord& record, const std::string& purpose, const std::string& word) {
  const auto order = command("overwrite", config.project, word);
  if (record.cover == MirrorCover::kThere) return purpose + ": " + order + ".";
  if (record.cover == MirrorCover::kHere) return purpose + ", publish the commits of its branch first, then run " + order + ".";
  return purpose + ", first mirror a branch that contains it: " + command("change", config.project, "--add-branch BRANCH") +
         " shows what that publishes. Then run " + order + ".";
}

Words describeRef(const MirrorConfig& config, const MirrorRefRecord& record) {
  const auto& project = config.project;
  const auto label = mirrorRefLabel(record.ref);
  const auto word = commandWord(label);
  const bool tag = record.ref.starts_with("refs/tags/");
  const std::string outside = tag && record.cover == MirrorCover::kNowhere ? "; its commit is in no mirrored branch" : "";
  switch (record.state) {
    case MirrorRefState::kInSync: return {"in sync", ""};
    case MirrorRefState::kWaiting:
      if (record.here.empty()) return {record.detail.empty() ? "does not exist here" : record.detail, ""};
      if (config.mode == MirrorMode::kManual) return {"waits for an order to push " + shortId(record.here), "Publish it with " + command("push", project) + "."};
      return {"waits to be pushed", ""};
    case MirrorRefState::kHeldBack:
      if (!record.detail.empty()) return {"held back: " + record.detail, ""};
      return {"held back: it would publish commits that are in no mirrored branch",
              "To publish it, mirror a branch that contains it: " + command("change", project, "--add-branch BRANCH") + "."};
    case MirrorRefState::kWaitingForBranch: return {"waits until its branch has reached the destination", ""};
    case MirrorRefState::kDestinationAhead:
      return {"the destination has newer commits (" + shortId(record.there) + "); nothing is missing there",
              "Pull them from the destination and push them here when you want them on this server."};
    case MirrorRefState::kDiverged:
      return {"both sides have commits the other lacks: " + shortId(record.here) + " here, " + shortId(record.there) + " there",
              "Merge the destination's branch in a checkout and push the result here. To discard the commits there instead: " +
                  command("overwrite", project, word) + "."};
    case MirrorRefState::kRewrittenHere:
      return {"was rewritten here: it no longer contains " + shortId(record.there) + ", which is at the destination",
              "To replace it there once: " + command("overwrite", project, word) + ". To allow that always for this branch: " +
                  command("change", project, "--allow-rewrite " + commandWord(label.substr(6))) + "."};
    case MirrorRefState::kTagMovedHere:
      return {"names " + shortId(record.here) + " here, but " + shortId(record.there) + " was mirrored" + outside,
              replaceTag(config, record, "To move it there too", word)};
    case MirrorRefState::kTagDiffers:
      return {"the destination has another tag of this name (" + shortId(record.there) + ")" + outside,
              replaceTag(config, record, "To replace it", word)};
    case MirrorRefState::kGoneHere:
      return {"was removed here and is still at the destination", "To remove it there too: " + command("delete", project, word) + "."};
    case MirrorRefState::kGoneThere:
      return {"was removed at the destination and is not put back" + outside, replaceTag(config, record, "To put it back", word)};
    case MirrorRefState::kNameTaken: {
      const auto other = mirrorRefLabel(record.detail);
      return {"cannot be created: the destination has " + other + ", and Git cannot keep both names",
              "Rename one of them, or remove " + other + " there. If it was mirrored from here and is gone here: " +
                  command("delete", project, commandWord(other)) + "."};
    }
    case MirrorRefState::kRefused: {
      Words words{"refused: " + describeRefusal(record.refusal) + (record.detail.empty() ? "" : " (" + record.detail + ")"), ""};
      if (record.refusal == MirrorRefusal::kRule) {
        words.action = "Change the rule there so that the deploy key may push, then run " + command("push", project) + ".";
      } else if (record.refusal == MirrorRefusal::kSecret) {
        words.action = "Replace that password or key first: it counts as known. Then remove it from the history" +
                       std::string(tag ? "" : ", push the rewritten branch here,") + " and run " + command("push", project) + ".";
      } else if (record.refusal == MirrorRefusal::kLargeFile) {
        words.action = "The file has to leave the history, or the ref has to leave the mirror. Then run " + command("push", project) + ".";
      } else {
        words.action = "It is not sent again until it changes or you run " + command("push", project) + ".";
      }
      return words;
    }
  }
  return {};
}

std::string counted(std::size_t count, const std::string& one, const std::string& many) {
  return std::to_string(count) + " " + (count == 1 ? one : many);
}

std::string jsonText(std::string_view input) {
  std::string out = "\"";
  for (const char character : input) {
    const auto byte = static_cast<unsigned char>(character);
    if (byte == '"' || byte == '\\') { out += '\\'; out += character; }
    else if (byte < 0x20) { char buffer[8]; std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(byte)); out += buffer; }
    else out += character;
  }
  return out + "\"";
}

std::string timeText(std::uint64_t epoch) { return epoch == 0 ? "never" : formatUtcTimestamp(epoch); }

}  // namespace

std::string mirrorRefLabel(std::string_view ref) {
  return std::string(ref.starts_with("refs/") ? ref.substr(5) : ref);
}

std::string_view mirrorHealthName(MirrorHealth health) {
  switch (health) {
    case MirrorHealth::kInSync: return "in-sync";
    case MirrorHealth::kNotStarted: return "not-started";
    case MirrorHealth::kWaiting: return "waiting";
    case MirrorHealth::kReview: return "review";
    case MirrorHealth::kTransferring: return "transferring";
    case MirrorHealth::kRetrying: return "retrying";
    case MirrorHealth::kDecision: return "decision";
    case MirrorHealth::kFailed: return "failed";
    case MirrorHealth::kUnreadable: return "unreadable";
  }
  return "unreadable";
}

MirrorOverview describeMirror(const MirrorConfig& config, const MirrorStatus& status, const std::optional<MirrorRequest>& request,
                              std::string_view progress) {
  MirrorOverview mirror;
  mirror.project = config.project;
  mirror.destination = config.address;
  mirror.mode = config.mode;
  mirror.branches = config.branches;
  mirror.tags = config.tags;
  mirror.last_check_epoch_seconds = status.last_check_epoch_seconds;
  mirror.last_success_epoch_seconds = status.last_success_epoch_seconds;
  mirror.last_push_epoch_seconds = status.last_push_epoch_seconds;
  std::size_t stopped = 0, waiting = 0;
  std::uint64_t stopped_since = 0;
  for (const auto& record : status.refs) {
    if (record.state == MirrorRefState::kInSync) { ++mirror.in_sync; continue; }
    auto words = describeRef(config, record);
    if (mirrorRefStateIsStopped(record.state)) {
      ++stopped;
      if (stopped_since == 0 || record.since_epoch_seconds < stopped_since) stopped_since = record.since_epoch_seconds;
    }
    if ((record.state == MirrorRefState::kWaiting && !record.here.empty()) || record.state == MirrorRefState::kWaitingForBranch) ++waiting;
    mirror.refs.push_back({mirrorRefLabel(record.ref), record.state, std::move(words.text), std::move(words.action), record.here,
                           record.there, record.since_epoch_seconds});
  }
  // What needs somebody first, then what waits, then what is only told.
  std::stable_sort(mirror.refs.begin(), mirror.refs.end(), [](const auto& left, const auto& right) {
    const auto rank = [](MirrorRefState state) { return mirrorRefStateIsStopped(state) ? 0 : state == MirrorRefState::kHeldBack ? 2 : 1; };
    return rank(left.state) < rank(right.state);
  });

  const bool ordered = request && request->id != status.done_request;
  if (!config.started) {
    mirror.health = MirrorHealth::kNotStarted;
    mirror.text = "Nothing has been pushed yet.";
    mirror.action = "Add the public key that " + command("key", config.project) +
                    " prints to the destination repository, as a deploy key with write access. Then run " + command("push", config.project) + ".";
    mirror.since_epoch_seconds = config.created_epoch_seconds;
  } else if (!progress.empty()) {
    mirror.health = MirrorHealth::kTransferring;
    mirror.text = "Pushing now.";
    mirror.detail = progress;
  } else if (status.problem != MirrorProblem::kNone) {
    auto words = describeProblem(config, status.problem);
    mirror.health = mirrorProblemIsPermanent(status.problem) ? MirrorHealth::kFailed : MirrorHealth::kRetrying;
    mirror.text = std::move(words.text);
    mirror.action = std::move(words.action);
    mirror.detail = status.problem_detail;
    mirror.since_epoch_seconds = status.problem_since_epoch_seconds;
  } else if (stopped != 0) {
    mirror.health = MirrorHealth::kDecision;
    mirror.text = counted(stopped, "branch or tag needs", "branches or tags need") + " a decision; everything else is mirrored.";
    mirror.since_epoch_seconds = stopped_since;
  } else if (ordered || (waiting != 0 && config.mode == MirrorMode::kPush) || status.last_check_epoch_seconds == 0) {
    mirror.health = MirrorHealth::kWaiting;
    mirror.text = ordered ? "An order waits for the service." : "Waiting for the service to push.";
  } else if (waiting != 0) {
    mirror.health = MirrorHealth::kReview;
    mirror.text = counted(waiting, "branch or tag waits", "branches or tags wait") + " for your order.";
    mirror.action = "See what would change with " + command("push", config.project, "--dry-run") + ", and publish it with " + command("push", config.project) + ".";
  } else {
    mirror.health = MirrorHealth::kInSync;
    mirror.text = "The destination has everything that is selected.";
  }
  if (!status.left_out.empty()) mirror.detail += (mirror.detail.empty() ? "" : " ") + status.left_out + ".";
  if (!status.request_note.empty() && !ordered)
    mirror.detail += (mirror.detail.empty() ? "" : " ") + std::string("The last order was ") + status.request_note + ".";
  return mirror;
}

namespace {

// The records say how the last run ended. Whatever was pushed here since then
// is only in the queue of the service.
void addQueueState(const std::filesystem::path& state_root, MirrorOverview& mirror) {
  if (mirror.health == MirrorHealth::kNotStarted || mirror.health == MirrorHealth::kTransferring) return;
  const auto queue = readOutboxStatus(state_root, kMirrorQueue);
  const bool waits = std::any_of(queue.waiting.begin(), queue.waiting.end(), [&](const auto& record) { return record.key == mirror.project; });
  if (waits && (mirror.health == MirrorHealth::kInSync || mirror.health == MirrorHealth::kReview)) {
    mirror.health = MirrorHealth::kWaiting;
    mirror.text = "The service has not looked at the last push yet.";
    mirror.action.clear();
  }
  if (!queue.served && (mirror.health == MirrorHealth::kWaiting || mirror.health == MirrorHealth::kRetrying)) {
    mirror.text += " It is not running, so nothing is pushed.";
    mirror.action = "Start it with `sudo systemctl restart ck-outbox.service`.";
  }
}

}  // namespace

std::optional<MirrorOverview> loadMirrorOverview(const std::filesystem::path& state_root, std::string_view project) {
  std::optional<MirrorConfig> config;
  try {
    config = loadMirrorConfig(state_root, project);
    if (!config) return std::nullopt;
    // A process that was killed leaves its last progress behind.
    const auto progress = MirrorRunLock::isHeld(state_root, project) ? readMirrorProgress(state_root, project) : std::string();
    auto mirror = describeMirror(*config, loadMirrorStatus(state_root, project), loadMirrorRequest(state_root, project), progress);
    try {
      addQueueState(state_root, mirror);
    } catch (const std::exception& error) {
      // A damaged queue is not a damaged mirror; the service sets it aside.
      mirror.detail += (mirror.detail.empty() ? "" : " ") + ("The queue of the service cannot be read: " + mirrorPrintable(error.what()));
    }
    return mirror;
  } catch (const std::exception& error) {
    MirrorOverview mirror;
    mirror.project = project;
    if (config) {
      mirror.destination = config->address;
      mirror.mode = config->mode;
      mirror.branches = config->branches;
      mirror.tags = config->tags;
    }
    mirror.text = "The records of this mirror cannot be read. Nothing is pushed.";
    mirror.detail = mirrorPrintable(error.what());
    mirror.action = "End the mirror with " + command("remove", mirror.project) + " and add it again.";
    return mirror;
  }
}

MirrorOrderState mirrorOrderState(const std::filesystem::path& state_root, std::string_view project, std::string_view order) {
  // Nobody carries out an order of a mirror that is gone or starts over, so
  // whoever waits for it has to be told.
  const auto config = loadMirrorConfig(state_root, project);
  if (!config || !config->started) return MirrorOrderState::kEnded;
  // The run that took the order still shows the problem of the one before it.
  // It writes its own before it lets go of the lock, so only what is read
  // after that counts.
  const bool taken = loadMirrorStatus(state_root, project).taken_request == order;
  const bool running = taken && MirrorRunLock::isHeld(state_root, project);
  const auto request = loadMirrorRequest(state_root, project);
  const auto status = loadMirrorStatus(state_root, project);
  if (status.done_request == order) return MirrorOrderState::kDone;
  if (running) return MirrorOrderState::kRunning;
  // Only the last order is kept.
  if (!request || request->id != order) return MirrorOrderState::kReplaced;
  if (!taken) return MirrorOrderState::kWaiting;
  return status.problem == MirrorProblem::kNone ? MirrorOrderState::kRunning : MirrorOrderState::kFailed;
}

std::string renderMirrorListText(const std::vector<MirrorOverview>& mirrors) {
  if (mirrors.empty()) return "No project is mirrored.\n";
  std::string out;
  for (const auto& mirror : mirrors) {
    out += mirror.project + "  " + std::string(mirrorHealthName(mirror.health)) + "  " +
           (mirror.destination.empty() ? "(unknown destination)" : mirror.destination) + "\n    " + mirror.text + "\n";
  }
  return out;
}

std::string renderMirrorStatusText(const MirrorOverview& mirror) {
  std::string selection;
  for (const auto& branch : mirror.branches) selection += (selection.empty() ? "" : ", ") + branch;
  std::string out = mirror.project + " -> " + (mirror.destination.empty() ? "(unknown destination)" : mirror.destination) + "\n";
  out += "  State:         " + std::string(mirrorHealthName(mirror.health)) + ". " + mirror.text + "\n";
  if (!mirror.detail.empty()) out += "                 " + mirror.detail + "\n";
  if (mirror.since_epoch_seconds != 0) out += "  Since:         " + timeText(mirror.since_epoch_seconds) + "\n";
  if (!mirror.action.empty()) out += "  What to do:    " + mirror.action + "\n";
  if (!selection.empty()) out += "  Branches:      " + selection + (mirror.tags ? ", and the tags on them" : ", without tags") + "\n";
  out += "  Mode:          " + std::string(mirror.mode == MirrorMode::kPush ? "push (after every push to this server)"
                                                                         : "manual (only when you run ckgit-admin mirror push)") + "\n";
  out += "  Last compared: " + timeText(mirror.last_check_epoch_seconds) + "\n";
  out += "  Last complete: " + timeText(mirror.last_success_epoch_seconds) + "\n";
  out += "  Last pushed:   " + timeText(mirror.last_push_epoch_seconds) + "\n";
  out += "  In sync:       " + counted(mirror.in_sync, "branch or tag", "branches and tags") + "\n";
  for (const auto& ref : mirror.refs) {
    out += "  " + ref.name + "\n      " + ref.text + "\n";
    if (!ref.action.empty()) out += "      " + ref.action + "\n";
  }
  return out;
}

std::string renderMirrorsJson(const std::vector<MirrorOverview>& mirrors) {
  std::string out = "{\"mirrors\":[";
  for (std::size_t index = 0; index < mirrors.size(); ++index) {
    const auto& mirror = mirrors[index];
    out += std::string(index == 0 ? "" : ",") + "{\"project\":" + jsonText(mirror.project) + ",\"destination\":" + jsonText(mirror.destination) +
           ",\"mode\":" + jsonText(mirrorModeName(mirror.mode)) + ",\"branches\":[";
    for (std::size_t branch = 0; branch < mirror.branches.size(); ++branch) out += (branch == 0 ? "" : ",") + jsonText(mirror.branches[branch]);
    out += std::string("],\"tags\":") + (mirror.tags ? "true" : "false") + ",\"state\":" + jsonText(mirrorHealthName(mirror.health)) +
           ",\"message\":" + jsonText(mirror.text) + ",\"detail\":" + jsonText(mirror.detail) + ",\"action\":" + jsonText(mirror.action) +
           ",\"since\":" + std::to_string(mirror.since_epoch_seconds) + ",\"last_check\":" + std::to_string(mirror.last_check_epoch_seconds) +
           ",\"last_success\":" + std::to_string(mirror.last_success_epoch_seconds) + ",\"last_push\":" + std::to_string(mirror.last_push_epoch_seconds) +
           ",\"in_sync\":" + std::to_string(mirror.in_sync) + ",\"refs\":[";
    for (std::size_t item = 0; item < mirror.refs.size(); ++item) {
      const auto& ref = mirror.refs[item];
      out += std::string(item == 0 ? "" : ",") + "{\"ref\":" + jsonText("refs/" + ref.name) + ",\"state\":" + jsonText(mirrorRefStateName(ref.state)) +
             ",\"message\":" + jsonText(ref.text) + ",\"action\":" + jsonText(ref.action) + ",\"here\":" + jsonText(ref.here) + ",\"there\":" +
             jsonText(ref.there) + ",\"since\":" + std::to_string(ref.since_epoch_seconds) + "}";
    }
    out += "]}";
  }
  return out + "]}\n";
}

std::optional<MirrorTrouble> mirrorTrouble(const MirrorOverview& mirror, std::uint64_t now) {
  switch (mirror.health) {
    case MirrorHealth::kFailed:
    case MirrorHealth::kUnreadable: return MirrorTrouble{mirror.project, mirror.text, mirror.action, mirror.since_epoch_seconds};
    case MirrorHealth::kRetrying:
      if (now < mirror.since_epoch_seconds + kMirrorPatienceSeconds) return std::nullopt;
      return MirrorTrouble{mirror.project, mirror.text, mirror.action, mirror.since_epoch_seconds};
    case MirrorHealth::kDecision: {
      MirrorTrouble trouble{mirror.project, {}, {}, mirror.since_epoch_seconds};
      std::size_t listed = 0, stopped = 0;
      for (const auto& ref : mirror.refs) {
        if (!mirrorRefStateIsStopped(ref.state) || ++stopped > 3) continue;
        ++listed;
        trouble.text += (trouble.text.empty() ? "" : "; ") + ref.name + ": " + ref.text;
        if (trouble.action.empty()) trouble.action = ref.action;
      }
      if (stopped > listed) trouble.text += "; and " + std::to_string(stopped - listed) + " more";
      if (stopped > 1) trouble.action = command("status", mirror.project) + " says what to do for each.";
      return trouble;
    }
    default: return std::nullopt;
  }
}

std::vector<MirrorTrouble> findMirrorTroubles(const std::filesystem::path& state_root, std::uint64_t now) {
  std::vector<MirrorTrouble> troubles;
  for (const auto& project : listMirrors(state_root)) {
    const auto mirror = loadMirrorOverview(state_root, project);
    if (!mirror) continue;
    if (auto trouble = mirrorTrouble(*mirror, now)) troubles.push_back(std::move(*trouble));
  }
  return troubles;
}

std::optional<std::string> mirrorRunEvent(const MirrorConfig& config, const MirrorStatus& before, const MirrorStatus& after,
                                          bool pushed, std::uint64_t now) {
  const bool failed_before = mirrorTrouble(describeMirror(config, before), before.last_run_epoch_seconds).has_value();
  const bool failed_now = mirrorTrouble(describeMirror(config, after), now).has_value();
  if (failed_now && !failed_before) return "mirror-failed";
  if (failed_before && !failed_now && after.problem == MirrorProblem::kNone) return "mirror-recovered";
  if (pushed) return "mirror-pushed";
  return std::nullopt;
}

}  // namespace ckgit
