// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/mirror_report.hpp"
#include "ckgit/web_renderer.hpp"

#include <algorithm>
#include <cstddef>
#include <string>

namespace ckgit {
namespace {

constexpr std::size_t kMaximumListedRefs = 50;

// `command` in a text becomes code; everything else is escaped.
std::string withCode(const std::string& text) {
  std::string out;
  bool code = false;
  for (std::size_t start = 0;;) {
    const auto tick = text.find('`', start);
    if (tick == std::string::npos) return out + htmlEscape(text.substr(start)) + (code ? "</code>" : "");
    out += htmlEscape(text.substr(start, tick - start)) + (code ? "</code>" : "<code>");
    code = !code;
    start = tick + 1;
  }
}

std::string timeCell(std::uint64_t epoch) {
  if (epoch == 0) return "never";
  return "<span title=\"" + htmlEscape(formatUtcTimestamp(epoch)) + "\">" + htmlEscape(relativeTime(epoch)) + "</span>";
}

}  // namespace

std::string renderMirrorSection(const MirrorOverview& mirror) {
  const bool good = mirror.health == MirrorHealth::kInSync || mirror.health == MirrorHealth::kTransferring;
  const bool bad = mirror.health == MirrorHealth::kFailed || mirror.health == MirrorHealth::kDecision || mirror.health == MirrorHealth::kUnreadable;
  std::string out = "<section id=\"mirror\"><h2>Mirror</h2>";
  out += std::string(bad ? "<p class=\"notice\">" : good ? "<p class=\"ok\">" : "<p>") + "<strong>" + htmlEscape(mirror.text) + "</strong>";
  if (!mirror.detail.empty()) out += "<br>" + htmlEscape(mirror.detail);
  if (!mirror.action.empty()) out += "<br>" + withCode(mirror.action);
  out += "</p><dl><dt>Destination</dt><dd>" + htmlEscape(mirror.destination.empty() ? "unknown" : mirror.destination) + "</dd><dt>Branches</dt><dd>";
  for (std::size_t index = 0; index < mirror.branches.size(); ++index) out += (index == 0 ? "" : ", ") + htmlEscape(mirror.branches[index]);
  out += std::string(mirror.branches.empty() ? "unknown" : mirror.tags ? ", and the tags on them" : ", without tags") + "</dd><dt>Mode</dt><dd>" +
         (mirror.mode == MirrorMode::kPush ? "after every push" : "only when ordered") + "</dd><dt>Last compared</dt><dd>" +
         timeCell(mirror.last_check_epoch_seconds) + "</dd><dt>Last complete</dt><dd>" + timeCell(mirror.last_success_epoch_seconds) +
         "</dd><dt>In sync</dt><dd>" + std::to_string(mirror.in_sync) + (mirror.in_sync == 1 ? " branch or tag" : " branches and tags") + "</dd></dl>";
  if (!mirror.refs.empty()) {
    out += "<ul>";
    for (std::size_t index = 0; index < std::min(mirror.refs.size(), kMaximumListedRefs); ++index) {
      const auto& ref = mirror.refs[index];
      out += "<li><strong>" + htmlEscape(ref.name) + "</strong> " + htmlEscape(ref.text);
      if (!ref.action.empty()) out += "<br><span class=\"muted\">" + withCode(ref.action) + "</span>";
      out += "</li>";
    }
    out += "</ul>";
    if (mirror.refs.size() > kMaximumListedRefs)
      out += "<p class=\"muted\">And " + std::to_string(mirror.refs.size() - kMaximumListedRefs) + " more.</p>";
  }
  return out + "</section>";
}

}  // namespace ckgit
