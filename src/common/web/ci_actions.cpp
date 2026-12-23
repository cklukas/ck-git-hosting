// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/web_ci_actions.hpp"

#include <algorithm>
#include <cctype>

#include "ckgit/ci_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {

std::string projectUrl(const std::string& project) { return "/project/" + htmlEscape(project); }

std::string runUrl(const std::string& project, const std::string& run_id) {
  return projectUrl(project) + "/ci/" + htmlEscape(run_id);
}

std::string ago(std::uint64_t epoch) {
  return "<span title=\"" + htmlEscape(formatUtcTimestamp(epoch)) + "\">" + htmlEscape(relativeTime(epoch)) + "</span>";
}

// "Branch main" or "Tag v1" for a full ref name.
std::string fullRefLabel(const std::string& ref) {
  return refLabel(ref.starts_with("refs/") ? ref.substr(5) : ref);
}

std::string refOption(const std::string& ref, const std::string& name, const std::string& note, bool selected) {
  return "<option value=\"" + htmlEscape(ref) + "\"" + (selected ? " selected" : "") + ">" + htmlEscape(name) + note +
         "</option>";
}

// Every branch and tag the index knows, the default branch first and the others
// from the newest to the oldest. A native list can be searched by typing on a
// desktop and scrolled with a thumb on a phone, whatever its length.
std::string refSelect(const ProjectSummary& project, const std::string& selected) {
  std::string branches, tags;
  bool listed = false;
  for (const ProjectRef& ref : project.refs) {
    const std::string full = (ref.is_tag ? "refs/tags/" : "refs/heads/") + ref.name;
    const bool is_default = !ref.is_tag && ref.name == project.default_branch;
    listed = listed || full == selected;
    const auto option = refOption(full, ref.name, is_default ? " (default)" : "", full == selected);
    if (is_default) branches.insert(0, option);
    else (ref.is_tag ? tags : branches) += option;
  }
  std::string out = "<select id=\"ci-ref\" name=\"ref\">";
  // The chosen one is not among them when the index is behind or cut short.
  if (!listed && !selected.empty()) out += refOption(selected, fullRefLabel(selected), "", true);
  if (!branches.empty()) out += "<optgroup label=\"Branches\">" + branches + "</optgroup>";
  if (!tags.empty()) out += "<optgroup label=\"Tags\">" + tags + "</optgroup>";
  return out + "</select>";
}

// What a successful run makes public, as sentences; empty when it is nothing.
std::string publicationNote(const ProjectSummary& project, const CiRunPlan& plan, bool repeats) {
  std::string note;
  if (!plan.release_tag.empty()) {
    const bool exists = std::any_of(project.releases.begin(), project.releases.end(),
                                    [&](const CiReleaseRecord& release) { return release.tag == plan.release_tag; });
    note = "If it succeeds, it publishes the release <strong>" + htmlEscape(plan.release_tag) + "</strong>" +
           (exists ? ", in place of the one that exists" : "") + ".";
  } else if (plan.publishes_site) {
    note = "If it succeeds, it publishes this project\xe2\x80\x99s " +
           (project.pages_site_url.empty()
                ? std::string("site")
                : "<a href=\"" + htmlEscape(project.pages_site_url) + "\" target=\"_blank\" rel=\"noopener\">site</a>") +
           ".";
  }
  if (!note.empty() && repeats) note += " What a newer run has published since stays as it is.";
  return note;
}

std::string jobList(const CiRunPlan& plan) {
  std::string out;
  for (const CiPlannedJob& job : plan.jobs) {
    std::string labels;
    for (const auto& label : job.runs_on) labels += (labels.empty() ? " on " : ", ") + htmlEscape(label);
    out += "<li>" + (job.name.empty() ? std::string("The whole workflow") : htmlEscape(job.name)) +
           "<span class=\"muted\">" + labels + (job.optional ? " (optional)" : "") + "</span></li>";
  }
  return "<ul class=\"ci-plan-jobs\">" + out + "</ul>";
}

std::vector<std::string> namesOf(const CiRunPlan& plan) {
  std::vector<std::string> names;
  for (const CiPlannedJob& job : plan.jobs) names.push_back(job.name);
  return names;
}

// "a", "a and b", "a, b and c".
std::string inWords(const std::vector<std::string>& names) {
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i)
    out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + ("<strong>" + htmlEscape(names[i]) + "</strong>");
  return out;
}

std::string hidden(std::string_view name, std::string_view value) {
  return "<input type=\"hidden\" name=\"" + htmlEscape(name) + "\" value=\"" + htmlEscape(value) + "\">";
}

// A form that asks for a run once: its key makes a second press of the button,
// a reload, or the Back button find the first answer.
std::string requestForm(const std::string& address, const std::string& fields, const std::string& label,
                        std::string_view css_class) {
  return actionForm(address, hidden("key", newCiManualKey()) + fields + "<button type=\"submit\" class=\"" +
                                 std::string(css_class) + "\">" + label + "</button>");
}

// The command of the server that does the same; its details element is left open.
std::string commandHelp(std::string_view summary, const std::string& command) {
  return "<details class=\"ci-cancel-cli\"><summary>" + std::string(summary) + "</summary>"
         "<p class=\"muted\">On the server:</p><pre><code>sudo -u ckgit ckgit-admin ci " + htmlEscape(command) +
         " --config /etc/ck-git-hosting/server.ini</code></pre>";
}

// A ref as one word of a shell command.
std::string quoted(const std::string& ref) {
  const bool plain = std::all_of(ref.begin(), ref.end(), [](unsigned char byte) {
    return std::isalnum(byte) != 0 || byte == '/' || byte == '-' || byte == '_' || byte == '.';
  });
  if (plain) return ref;
  std::string out = "'";
  for (const char byte : ref) out += byte == '\'' ? std::string("'\\''") : std::string(1, byte);
  return out + "'";
}

}  // namespace

std::string renderCiStartPage(const ProjectSummary& project, const CiRunPlan& plan, const std::string& active_run) {
  std::string out = "<p><a href=\"" + projectUrl(project.name) + "/ci\">\xe2\x86\x90 Back to CI</a></p><h1>Start a run</h1>";
  if (!pageActionsOffered()) return out + actionForm({}, {});
  if (project.refs.empty() && plan.ref.empty())
    return out + "<p class=\"empty\">" + htmlEscape(plan.problem.empty() ? std::string("This project has no branches or tags yet.")
                                                                          : plan.problem) + "</p>";
  out += "<p class=\"muted\">A run builds the current commit of a branch or tag, as a push of it would.</p>"
         "<form method=\"get\" action=\"" + projectUrl(project.name) + "/ci/new\" class=\"ci-start-form\">"
         "<label for=\"ci-ref\">Branch or tag</label>" + refSelect(project, plan.ref);
  if (project.refs_truncated) {
    out += "<label for=\"ci-name\">or its name, when it is not listed</label>"
           "<input type=\"text\" id=\"ci-name\" name=\"name\" maxlength=\"500\" autocomplete=\"off\" "
           "autocapitalize=\"none\" spellcheck=\"false\">";
  }
  out += "<button type=\"submit\" class=\"ci-button\">Show what it builds</button></form>";
  if (plan.ref.empty() && plan.problem.empty()) return out;

  out += "<section aria-labelledby=\"ci-plan\"><h2 id=\"ci-plan\">" +
         htmlEscape(plan.ref.empty() ? std::string("No run") : fullRefLabel(plan.ref)) + "</h2>";
  if (!plan.problem.empty()) return out + "<p class=\"notice\">" + htmlEscape(plan.problem) + "</p></section>";
  const std::string publishes = publicationNote(project, plan, false);
  out += "<dl class=\"ci-run-meta\"><dt>Commit</dt><dd><a href=\"" + projectUrl(project.name) + "/commit/" +
         htmlEscape(plan.commit_id) + "\"><code>" + htmlEscape(plan.commit_id.substr(0, 12)) + "</code></a></dd>" +
         "<dt>Jobs</dt><dd>" + jobList(plan) + "</dd><dt>Publishes</dt><dd>" +
         (publishes.empty() ? "Nothing." : publishes) + "</dd></dl>";
  if (!active_run.empty()) {
    return out + "<p class=\"notice\">This commit is already waiting or running: <a href=\"" +
           runUrl(project.name, active_run) + "\">show that run</a>.</p></section>";
  }
  return out + "<div class=\"ci-actions\">" +
         requestForm("/project/" + project.name + "/ci/start", hidden("ref", plan.ref), "Start the run",
                     "ci-button ci-button-main") +
         "</div>" + commandHelp("Start it from the command line", "trigger " + project.name + " --ref " + quoted(plan.ref)) +
         "<p class=\"muted\">This command needs <code>workflow_dispatch</code> under <code>on:</code> in the workflow.</p>"
         "</details></section>";
}

std::string renderCiRequestPage(const CiManualRequest& request) {
  const std::string back = "<p><a href=\"" + projectUrl(request.project_name) + "/ci\">\xe2\x86\x90 CI of " +
                           htmlEscape(request.project_name) + "</a></p>";
  const bool starts = request.action == CiManualAction::kStart;
  std::string what = starts ? "Start a run for " + fullRefLabel(request.ref) : "Run again";
  if (request.action == CiManualAction::kRerunFailed) what = "Run failed jobs again";
  if (request.action == CiManualAction::kRerunJob) what = "Run job " + request.job + " again";
  std::string out = back + "<h1>" + htmlEscape(what) + "</h1>";
  if (ciManualRequestIsOpen(request)) {
    return out + "<p class=\"notice\" role=\"status\">Waiting for the CI service, requested " +
           ago(request.requested_epoch_seconds) +
           ". This page continues by itself, and the request is kept when the server restarts.</p>"
           "<p class=\"muted\">If nothing happens for more than a minute, the CI service "
           "(<code>ck-ci-runner.service</code>) may be stopped or busy storing the results of a large build.</p>";
  }
  if (request.state == CiManualState::kRefused) {
    out += "<p class=\"notice\" role=\"alert\"><strong>Nothing was started.</strong> " + htmlEscape(request.message) + "</p>";
    if (!starts) out += "<p><a href=\"" + runUrl(request.project_name, request.run_id) + "\">Back to the run</a></p>";
    return out;
  }
  return out + "<p><a href=\"" + runUrl(request.project_name, request.result_run_id) + "\">Show the run</a></p>";
}

std::string renderCiJobAgain(const ProjectSummary& project, const CiRunRecord& run, const std::string& job) {
  return requestForm("/project/" + project.name + "/ci/" + run.run_id + "/rerun", hidden("scope", "job") + hidden("job", job),
                     "Run again<span class=\"visually-hidden\">: job " + htmlEscape(job) + "</span>",
                     "ci-button ci-button-small");
}

std::string renderCiRunAgain(const ProjectSummary& project, const CiRunRecord& run, const CiRunPage& page) {
  const bool is_job = !run.parent_run_id.empty();
  const std::string& top = is_job ? run.parent_run_id : run.run_id;
  const std::string address = "/project/" + project.name + "/ci/" + top + "/rerun";
  std::string out = "<section aria-labelledby=\"ci-again\"><h2 id=\"ci-again\">Run again</h2>";
  if (!pageActionsOffered()) {
    out += actionForm({}, {});
  } else if (!page.again || !page.again->problem.empty()) {
    out += "<p class=\"notice\">" +
           htmlEscape(page.again ? page.again->problem : std::string("The run this job belongs to does not exist any more.")) +
           "</p>";
  } else {
    // Only worth a button of its own when it keeps something.
    const bool offers_failed = page.failed_again && page.failed_again->problem.empty() && !page.failed_again->reused.empty();
    const std::string publishes = publicationNote(project, *page.again, true);
    out += "<p>A new run builds the same commit and is linked with this one." + (publishes.empty() ? "" : " " + publishes);
    // Which one job does is decided when it is asked for: it depends on what
    // is still stored of all the others.
    if (!publishes.empty() && !is_job && !page.jobs.empty())
      out += " A single job, repeated below, publishes it only if the results of all other jobs can be kept.";
    out += "</p>";
    if (offers_failed) {
      const std::string own = publicationNote(project, *page.failed_again, true);
      out += "<p>The failed jobs only: this repeats " + inWords(namesOf(*page.failed_again)) + " and keeps the results of " +
             inWords(page.failed_again->reused) + "." + (own.empty() && !publishes.empty() ? " It publishes nothing." : "") +
             "</p>";
    }
    out += "<div class=\"ci-actions\">";
    if (offers_failed) out += requestForm(address, hidden("scope", "failed"), "Run failed jobs again", "ci-button ci-button-main");
    out += (is_job ? requestForm(address, hidden("scope", "job") + hidden("job", run.workflow_job), "Run this job again",
                                 "ci-button ci-button-main")
                   : requestForm(address, hidden("scope", "all"), page.jobs.empty() ? "Run again" : "Run all jobs again",
                                 offers_failed ? "ci-button" : "ci-button ci-button-main")) +
           "</div>";
  }
  std::string command = "rerun " + project.name + " " + top;
  if (is_job) command += " --job " + run.workflow_job;
  out += commandHelp("Run again from the command line", command);
  if (page.failed_again && page.failed_again->problem.empty())
    out += "<p class=\"muted\">Add <code>--failed</code> to run only the failed jobs, or <code>--job NAME</code> for one.</p>";
  return out + "</details></section>";
}

}  // namespace ckgit
