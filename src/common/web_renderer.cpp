// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/web_renderer.hpp"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <sstream>
#include "ckgit/http_router.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/server_identity.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_repository.hpp"

namespace {

std::string formatTimestamp(std::uint64_t epoch_seconds) {
  const std::time_t timestamp = static_cast<std::time_t>(epoch_seconds);
  std::tm utc{};
  if (gmtime_r(&timestamp, &utc) == nullptr) {
    return {};
  }
  char buffer[32]{};
  return std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M UTC", &utc) == 0
             ? std::string{}
             : std::string(buffer);
}

// What the device said it holds and the server does not, as of its report.
std::string renderCheckoutWork(const ckgit::CheckoutWorkReport& work) {
  std::string text;
  const auto add = [&](std::uint32_t count, const char* singular, const char* plural) {
    if (count != 0) text += (text.empty() ? "" : ", ") + std::to_string(count) + " " + (count == 1 ? singular : plural);
  };
  add(work.changed, "changed file", "changed files");
  add(work.untracked, "untracked file", "untracked files");
  add(work.stashes, "stash", "stashes");
  add(work.unpublished, "unpublished branch or tag", "unpublished branches and tags");
  add(work.detached_commits, "commit on no branch", "commits on no branch");
  if (work.operation) text += text.empty() ? "an unfinished merge or rebase" : ", an unfinished merge or rebase";
  return text;
}

std::string renderCheckout(const ckgit::CheckoutMetadata& checkout, bool include_timestamp) {
  std::string rendered = "<strong>" + ckgit::htmlEscape(checkout.client_id) + "</strong> · <code>" +
      ckgit::htmlEscape(checkout.reported_path) + "</code>";
  if (checkout.work.has_value() && !checkout.work->empty()) {
    rendered += " <span class=\"warn\">only there: " + renderCheckoutWork(*checkout.work) + "</span>";
  }
  if (include_timestamp) {
    const std::string timestamp = formatTimestamp(checkout.last_seen_epoch_seconds);
    if (!timestamp.empty()) {
      rendered += " <span class=\"muted\">reported ";
      rendered += timestamp;
      rendered += "</span>";
    }
  }
  return rendered;
}

std::string renderLastCommit(const ckgit::ProjectSummary& project) {
  if (project.indexing) return "<span class=\"muted\">Indexing…</span>";
  if (!project.index_error.empty()) return "<span class=\"warn\">Index unavailable</span>";
  const auto epoch = project.last_commit ? project.last_commit->epoch_seconds : project.last_commit_epoch_seconds;
  if (!project.last_commit && !epoch) return "<span class=\"muted\">none</span>";
  std::string out = ckgit::htmlEscape(formatTimestamp(epoch));
  if (project.last_commit) {
    const auto& commit = *project.last_commit;
    out += " · <a href=\"/project/" + ckgit::htmlEscape(project.name) + "/commit/" +
        ckgit::htmlEscape(commit.id) + "\"><code class=\"object-id\">" + ckgit::htmlEscape(commit.id.substr(0, 8)) +
        "</code> · " + ckgit::htmlEscape(commit.subject) + "</a>";
  }
  return out + " <span class=\"muted\" title=\"" + ckgit::htmlEscape(formatTimestamp(epoch)) + "\">(" + ckgit::relativeTime(epoch) + ")</span>";
}

std::string renderCheckoutSummary(const ckgit::ProjectSummary& project) {
  if (project.checkouts.empty()) {
    return "<span class=\"muted\">none</span>";
  }
  const auto& first = project.checkouts.front();
  std::string rendered = renderCheckout(first, false);
  if (first.last_seen_epoch_seconds) {
    const auto timestamp = formatTimestamp(first.last_seen_epoch_seconds);
    rendered += " <span class=\"muted\" title=\"reported " + timestamp + "\">(" +
        ckgit::relativeTime(first.last_seen_epoch_seconds) + ")</span>";
  }
  if (project.checkouts.size() > 1) {
    rendered += " <span class=\"muted\">+ ";
    rendered += std::to_string(project.checkouts.size() - 1);
    rendered += " more</span>";
  }
  return rendered;
}

std::string renderCheckoutList(const ckgit::ProjectSummary& project) {
  if (project.checkouts.empty()) {
    return "<p class=\"muted\">No checkout has reported in.</p>";
  }
  std::string rendered = "<ul>";
  for (const auto& checkout : project.checkouts) {
    rendered += "<li>" + renderCheckout(checkout, true) + "</li>";
  }
  return rendered + "</ul>";
}

std::string renderEventList(const ckgit::ProjectSummary& project) {
  if (project.events.empty()) {
    return "<p class=\"muted\">No recorded events.</p>";
  }
  std::string rendered = "<ol>";
  for (const auto& event : project.events) {
    const std::string label = event.kind == "project-created" ? "Project created"
                            : event.kind == "checkout-registered" ? "Checkout registered"
                            : event.kind == "git-push" ? "Git push"
                            : event.kind == "ci-start" ? "CI run started"
                            : event.kind == "ci-rerun" ? "CI run repeated"
                            : event.kind == "ci-cancel-requested" ? "CI cancel requested"
                            : event.kind == "ci-claimed" ? "CI job claimed by a remote runner"
                            : event.kind == "ci-finished" ? "CI job finished on a remote runner"
                            : event.kind == "ci-requeued" ? "CI job handed back by a remote runner"
                            : event.kind == "branch-deleted" ? "Branch deleted"
                            : event.kind == "branch-restored" ? "Branch restored"
                            : event.kind == "tag-deleted" ? "Tag deleted"
                            : event.kind == "tag-restored" ? "Tag restored"
                            : event.kind == "default-branch-changed" ? "Default branch changed"
                            : event.kind == "mirror-added" ? "Mirror added"
                            : event.kind == "mirror-changed" ? "Mirror changed"
                            : event.kind == "mirror-removed" ? "Mirror removed"
                            : event.kind == "mirror-pushed" ? "Pushed to the mirror"
                            : event.kind == "mirror-failed" ? "Mirror needs attention"
                            : event.kind == "mirror-recovered" ? "Mirror works again"
                                                                      : ckgit::htmlEscape(event.kind);
    rendered += "<li>" + label + " · <strong>" + ckgit::htmlEscape(event.client_id) + "</strong>";
    const std::string timestamp = formatTimestamp(event.epoch_seconds);
    if (!timestamp.empty()) {
      rendered += " <span class=\"muted\">" + timestamp + "</span>";
    }
    rendered += "</li>";
  }
  return rendered + "</ol>";
}

std::string renderCloneInfo(const ckgit::ProjectSummary& project) {
  if (!ckgit::isValidProjectName(project.name)) return {};
  std::string out = "<section class=\"clone-info\"><h2>Clone this project</h2>"
      "<p class=\"muted\">With ckgit, using your configured server:</p><pre><code>ckgit clone " +
      std::string(project.name.front() == '-' ? "-- " : "") +
      ckgit::htmlEscape(project.name) + "</code></pre>";
  if (ckgit::isValidSshCloneTarget(project.ssh_clone_target)) {
    const auto url = ckgit::hostedRepositoryUrl(project.ssh_clone_target, project.name);
    out += "<p class=\"muted\">With Git, using your existing SSH access:</p><pre><code>git clone " +
        ckgit::htmlEscape(url) + "</code></pre>";
  } else {
    out += "<p class=\"muted\">The Git clone address is not configured. The server administrator can set "
        "<code>ssh_clone_target=user@host</code> in <code>/etc/ck-git-hosting/server.ini</code> and restart the service.</p>";
  }
  return out + "</section>";
}

// One pill per run the table shows: each running run, and the newest queued
// run (as "3 pending" when more are queued), else the newest run.
std::string renderLastCi(const ckgit::ProjectSummary& project) {
  if (project.shown_ci_runs.empty()) return "<span class=\"muted\">none</span>";
  std::string cell;
  for (const ckgit::CiRunRecord& run : project.shown_ci_runs) {
    const ckgit::CiRunDisplay display = ckgit::ciRunDisplay(run);
    const std::string timing = ckgit::ciRunTiming(display);
    std::string label(display.name);
    if (run.status == ckgit::CiRunStatus::Pending && project.queued_ci_runs > 1) {
      label = std::to_string(project.queued_ci_runs) + " pending";
    }
    if (!cell.empty()) cell += "<br>";
    cell += "<a class=\"ci-status ci-" + std::string(display.name) + "\" href=\"/project/" +
            ckgit::htmlEscape(project.name) + "/ci/" + ckgit::htmlEscape(run.run_id) +
            "\"><span class=\"ci-icon\" aria-hidden=\"true\">" + std::string(display.icon) + "</span> " + label +
            "</a>";
    if (!timing.empty()) cell += " <span class=\"muted\">(" + ckgit::htmlEscape(timing) + ")</span>";
  }
  return cell;
}

}  // namespace

namespace ckgit {

std::string htmlEscape(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  while (!value.empty()) {
    const auto character = static_cast<unsigned char>(value.front());
    // Names and messages from Git are bytes. What is no character is shown as
    // the replacement character, so a page is always valid UTF-8.
    const std::size_t length = utf8CharacterLength(value);
    if (length != 1) {
      if (length == 0) result += "&#xfffd;";
      else result += value.substr(0, length);
      value.remove_prefix(length == 0 ? 1 : length);
      continue;
    }
    value.remove_prefix(1);
    switch (character) {
      case '&': result += "&amp;"; break;
      case '<': result += "&lt;"; break;
      case '>': result += "&gt;"; break;
      case '"': result += "&quot;"; break;
      case '\'': result += "&#39;"; break;
      default:
        if (character < 0x20 || character == 0x7f) {
          result += "&#xfffd;";
        } else {
          result += static_cast<char>(character);
        }
    }
  }
  return result;
}

bool ciFailing(const std::vector<CiRunRecord>& newest_first) {
  for (const auto& run : newest_first) {
    const auto display = ciRunDisplay(run);
    if (display.active || run.status == CiRunStatus::Pending || run.status == CiRunStatus::Cancelled) continue;
    return run.status != CiRunStatus::Success;
  }
  return false;
}

namespace {
std::string lowerAscii(std::string value) {
  for (char& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  return value;
}

bool matches(const ProjectSummary& project, const std::vector<std::string>& words, const ProjectFilter& filter) {
  if (filter.only_failing && !project.ci_failing) return false;
  const auto name = lowerAscii(project.name);
  return std::all_of(words.begin(), words.end(), [&](const auto& word) { return name.find(word) != std::string::npos; });
}
}  // namespace

std::string renderProjectTable(const std::vector<ProjectSummary>& projects, bool sort_by_name, const ProjectFilter& filter) {
  std::vector<std::string> words;
  std::istringstream input(lowerAscii(filter.words));
  for (std::string word; input >> word;) words.push_back(word);
  const bool filtered = !words.empty() || filter.only_failing;
  std::string query;
  if (filtered) {
    query = "?q=" + encodeRouteToken(filter.words) + (filter.only_failing ? "&ci=failing" : "");
  }
  const std::string here = sort_by_name ? "/by-name" : "/";
  std::string rows;
  bool any_live = false;
  std::size_t found = 0, shown = 0;
  for (const auto& project : projects) {
    if (!matches(project, words, filter)) continue;
    ++found;
    // Far more projects than anybody scrolls through; the note below the table
    // says how to reach the others.
    if (rows.size() > kMaximumPageBytes / 2) continue;
    ++shown;
    for (const ckgit::CiRunRecord& run : project.shown_ci_runs) {
      if (ciRunDisplay(run).active) any_live = true;
    }
    rows += "<tr><td class=\"project-name\"><a href=\"/project/" + htmlEscape(project.name) + "\">" +
            htmlEscape(project.name) + "</a></td><td class=\"project-default " +
            (project.valid_head || project.indexing ? "ok\">" : "warn\">") +
            htmlEscape(!project.default_branch.empty() ? project.default_branch : project.indexing ? "…" : "missing") +
            "</td><td class=\"project-branches\">" +
            "<a href=\"/project/" + htmlEscape(project.name) + "#branches\">" + std::to_string(project.branch_count) + "</a>" +
            "</td><td class=\"project-tags\"><a href=\"/project/" + htmlEscape(project.name) + "#tags\">" + std::to_string(project.tag_count) + "</a>" +
            "</td><td class=\"project-last-commit\">" +
            renderLastCommit(project) + "</td><td class=\"project-ci\">" + renderLastCi(project) +
            "</td><td class=\"project-checkout\">" + renderCheckoutSummary(project) + "</td></tr>";
  }
  std::string html = "<h1>Projects</h1><form class=\"search-form project-filter\" method=\"GET\" action=\"" + here + "\">"
      "<input type=\"search\" name=\"q\" value=\"" + htmlEscape(filter.words) + "\" placeholder=\"Filter by name…\" "
      "aria-label=\"Filter projects by name\"><label><input type=\"checkbox\" name=\"ci\" value=\"failing\"" +
      std::string(filter.only_failing ? " checked" : "") + "> Only failing CI</label><button type=\"submit\">Filter</button></form>"
      "<p class=\"muted\">" + (filtered ? std::to_string(found) + " of " + std::to_string(projects.size()) + " projects · <a href=\"" + here +
      "\">Show all</a> · " : std::string()) + "Sort <a href=\"" + htmlEscape("/" + query) + "\"" +
      std::string(sort_by_name ? "" : " aria-current=\"true\"") + ">by last commit</a> · <a href=\"" + htmlEscape("/by-name" + query) + "\"" +
      std::string(sort_by_name ? " aria-current=\"true\"" : "") + ">by name</a> · <a href=\"/search\">Search code</a></p>"
      "<div class=\"project-table\"><table><thead><tr><th>Project</th><th>Default branch</th><th>Branches</th><th>Tags</th>"
      "<th title=\"Latest commit across every published branch and tag\">Last commit</th>"
      "<th title=\"Runs in progress and the newest queued run, else the newest run: status and how long it took, or has been running\">Last CI</th>"
      "<th>Last reported checkout</th></tr></thead><tbody>" + rows;
  if (found == 0) html += "<tr><td colspan=\"7\">" + std::string(projects.empty() ? "No projects" : "No project matches this filter") + "</td></tr>";
  html += "</tbody></table></div>";
  if (shown < found) {
    html += "<p class=\"notice\">The first " + std::to_string(shown) + " of " + std::to_string(found) +
        " projects are shown. Filter by name to find the others.</p>";
  }
  // Keep the index page live while any project has a run in progress.
  return pageLayout("Projects", html, nullptr, nullptr, any_live ? 5u : 0u);
}

std::string renderProjectDetail(const ProjectSummary& project, const PageContext* requested_context) {
  const std::string default_ref = project.valid_head
      ? (!project.default_branch.empty() ? "heads/" + project.default_branch : project.head_id)
      : std::string{};
  const PageContext default_context{default_ref, project.head_id, "overview", "", 0, 0};
  const auto& context = requested_context ? *requested_context : default_context;
  std::string body = "<h1>" + htmlEscape(project.name) + "</h1>";
  if (project.branch_count || project.tag_count || !context.commit_id.empty()) {
    body += "<div class=\"toolbar\">" + refPicker(project, context.ref, "overview");
    if (!context.ref.empty()) {
      body += renderSearchForm(project.name, context.ref);
    }
    body += "</div>";
  }
  if (isObjectId(context.commit_id))
    body += "<p><a href=\"" + htmlEscape(sourceUrl(project.name, "overview", context.commit_id)) + "\">Permalink</a> · "
            "<a href=\"" + htmlEscape("/project/" + project.name + "/archive/" + encodePathSegment(context.commit_id) + ".tar.gz") +
            "\">Download .tar.gz</a>" +
        (project.valid_head && !project.default_branch.empty() && context.ref != "heads/" + project.default_branch ?
            " · <a href=\"" + htmlEscape(sourceUrl(project.name, "overview", "heads/" + project.default_branch)) + "\">Latest default branch</a>" : "") + "</p>";
  if (project.indexing) {
    // Nothing is known yet: zeros and "missing" would only look like a loss.
    body += "<p class=\"notice\">Indexing this project. Reload shortly.</p>" + renderCloneInfo(project) +
        "<h2>Checkouts</h2>" + renderCheckoutList(project) + "<h2>Recent events</h2>" + renderEventList(project);
    return pageLayout(project.name, body, &project, &context);
  }
  if (!project.index_error.empty()) body += "<p class=\"notice\">Index temporarily unavailable. " + htmlEscape(project.index_error) + " Reload to retry.</p>";
  if (project.index_error.empty() && project.branch_count == 0 && project.tag_count == 0 && !project.valid_head) {
    body += "<section class=\"notice\"><h2>No commits published yet</h2><p>This project exists on the server and is ready for its first commit.</p>"
        "<p>Clone it below, commit your files, then run <code>ckgit publish --yes</code> "
        "from its connected checkout.</p></section>" + renderCloneInfo(project) +
        (project.mirror ? renderMirrorSection(*project.mirror) : "") +
        "<h2>Checkouts</h2>" + renderCheckoutList(project) + "<h2>Recent events</h2>" + renderEventList(project);
    return pageLayout(project.name, body, &project, &context);
  }
  if (!project.valid_head && project.index_error.empty())
    body += "<p class=\"notice\">The default branch is unavailable. Choose an existing branch or tag above to browse its files and history.</p>";
  body += "<dl><dt>Default branch</dt><dd class=\"" + std::string(project.valid_head ? "ok\">" : "warn\">") +
      htmlEscape(project.default_branch.empty() ? "missing" : project.default_branch) +
      "</dd><dt>Branches</dt><dd>" + std::to_string(project.branch_count) + "</dd><dt>Tags</dt><dd>" +
      std::to_string(project.tag_count) + "</dd><dt>" + (requested_context ? std::string("Selected commit") : std::string("Last commit across published refs")) + "</dt><dd>" + renderLastCommit(project) +
      "</dd><dt>Author</dt><dd>" + htmlEscape(project.last_commit ? project.last_commit->author : "none") +
      "</dd><dt>Size</dt><dd>" + formatBytes(project.size_bytes) + " in " + std::to_string(project.object_count) +
      " objects</dd><dt>Indexed</dt><dd><span title=\"" + htmlEscape(formatUtcTimestamp(project.generated_epoch_seconds)) +
      "\">" + htmlEscape(relativeTime(project.generated_epoch_seconds)) + "</span></dd></dl>";
  body += renderCloneInfo(project);
  if (project.mirror) body += renderMirrorSection(*project.mirror);
  if (!project.readme_path.empty() && !project.readme_truncated)
    body += renderReadme(project, context.commit_id, project.readme_path, project.readme_content, context.ref);
  else body += "<p class=\"muted\">" + std::string(project.readme_truncated ? "README exceeds the 512 KiB preview limit." : "No README at this revision.") + "</p>";
  const std::string compare_base =
      project.valid_head && !project.default_branch.empty() ? "heads/" + project.default_branch : std::string{};
  body += "<div class=\"columns\">";
  for (bool tags : {false, true}) {
    body += tags ? "<section id=\"tags\"><h2>Tags</h2><ul>" : "<section id=\"branches\"><h2>Branches</h2><ul>";
    bool found = false;
    for (const auto& ref : project.refs) if (ref.is_tag == tags) {
      found = true;
      const std::string full_ref = (tags ? "tags/" : "heads/") + ref.name;
      if (!ref.is_commit) {
        body += "<li>" + htmlEscape(ref.name) + " <span class=\"muted\">" +
            (ref.epoch_seconds ? formatUtcTimestamp(ref.epoch_seconds) + " · " : "") + "marks a file or folder, not a commit</span></li>";
        continue;
      }
      body += "<li><a href=\"" + htmlEscape(sourceUrl(project.name, "tree", full_ref)) + "\">" + htmlEscape(ref.name) +
          "</a> <span class=\"muted\">" + formatUtcTimestamp(ref.epoch_seconds) + "</span>";
      if (!compare_base.empty() && full_ref != compare_base) {
        const std::string compare_url = "/project/" + project.name + "/compare/" +
            encodePathSegment(compare_base) + "..." + encodePathSegment(full_ref);
        body += " <a class=\"ref-compare\" href=\"" + htmlEscape(compare_url) + "\">Compare</a>";
      }
      body += "</li>";
    }
    if (!found) body += "<li class=\"muted\">none</li>";
    body += "</ul></section>";
  }
  body += "</div>";
  if (project.refs_truncated) body += "<p class=\"notice\">Showing the newest 500 refs.</p>";
  body += "<div class=\"columns\"><section><h2>Checkouts</h2>" + renderCheckoutList(project) +
      "</section><section><h2>Recent events</h2>" + renderEventList(project) + "</section></div>";
  return pageLayout(project.name + (requested_context ? " · " + refLabel(context.ref) : ""), body, &project, &context);
}

}  // namespace ckgit
