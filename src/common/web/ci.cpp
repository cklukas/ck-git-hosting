// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <ctime>
#include <optional>
#include <string>

#include "ckgit/ci_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {

std::string branchLabel(const std::string& ref) {
  if (ref.rfind("refs/heads/", 0) == 0) return ref.substr(11);
  if (ref.rfind("refs/tags/", 0) == 0) return ref.substr(10);
  return ref;
}

std::string shortId(const std::string& id) {
  return id.substr(0, std::min<std::size_t>(id.size(), 12));
}

// Icon + name badge, linking to the run's live status page so it is an obvious
// place to open progress and (while active) cancel.
std::string statusBadge(const std::string& project, const CiRunRecord& run, const CiRunDisplay& display) {
  return "<a class=\"ci-status ci-" + std::string(display.name) + "\" href=\"/project/" + htmlEscape(project) +
         "/ci/" + htmlEscape(run.run_id) + "\"><span class=\"ci-icon\" aria-hidden=\"true\">" +
         std::string(display.icon) + "</span> " + std::string(display.name) + "</a>";
}

// The completed step's own glyph, from its exit disposition.
std::string_view stepIcon(const CiStepResult& step) {
  if (step.timed_out) return ciRunStatusIcon(CiRunStatus::Timeout);
  return step.exit_code == 0 ? ciRunStatusIcon(CiRunStatus::Success) : ciRunStatusIcon(CiRunStatus::Failure);
}

}  // namespace

// " on uconsole · attempt 2" after a status badge: where the run executes.
std::string runnerNote(const CiRunRecord& run) {
  std::string note;
  if (!run.runner.empty()) note += " on " + htmlEscape(run.runner);
  if (run.attempt > 1) note += (note.empty() ? " attempt " : " \xc2\xb7 attempt ") + std::to_string(run.attempt);
  return note.empty() ? note : "<span class=\"muted\">" + note + "</span>";
}

std::string renderCiRuns(const ProjectSummary& project) {
  std::string out = "<h1>Continuous integration</h1><p class=\"muted\"><a href=\"/ci/runners\">Runners</a></p>";
  out += "<section><h2>Dependency requests</h2>"
         "<p class=\"muted\">Review status only. Approval does not yet provision tools or enforce CI access. "
         "Dependency decisions are made through the administrator CLI.</p>";
  if (!project.dependency_error.empty()) out += "<p class=\"notice\">" + htmlEscape(project.dependency_error) + "</p>";
  else if (project.dependency_requests.empty()) out += "<p>No dependency requests recorded.</p>";
  for (std::size_t i = 0; i < std::min<std::size_t>(project.dependency_requests.size(), 16); ++i) {
    const auto& request = project.dependency_requests[i];
    out += "<h3>Lock <code>" + htmlEscape(request.lock.sha256) + "</code></h3><p>" +
           htmlEscape(request.lock.platform) + " / " + htmlEscape(request.lock.architecture) + " / " +
           htmlEscape(request.lock.abi) + " &middot; " + std::string(ciDependencyApprovalStatus(request)) + "</p>";
    if (!request.commits.empty()) {
      out += "<p>Requested by commit ";
      for (std::size_t j = 0; j < request.commits.size(); ++j) {
        if (j) out += ", ";
        out += "<code>" + htmlEscape(request.commits[j]) + "</code>";
      }
      out += "</p>";
    }
    out += "<ul>";
    for (const auto& input : request.lock.inputs)
      out += "<li>" + htmlEscape(input.path) + " <code>" + htmlEscape(input.sha256) + "</code></li>";
    out += "</ul><table><thead><tr><th>Package</th><th>Version</th><th>Registry</th>"
           "<th>Content SHA-256</th><th>Recipe SHA-256</th><th>Kind</th><th>Requires</th>"
           "<th>Review</th></tr></thead><tbody>";
    for (std::size_t j = 0; j < std::min<std::size_t>(request.lock.packages.size(), 128); ++j) {
      const auto& package = request.lock.packages[j];
      std::string status = "pending";
      for (const auto& event : request.history) if (event.package == package.name) status = event.action;
      std::string needs;
      for (const auto& name : package.needs) { if (!needs.empty()) needs += ", "; needs += name; }
      out += "<tr><td>" + htmlEscape(package.name) + "</td><td>" + htmlEscape(package.version) +
             "</td><td>" + htmlEscape(package.registry) + "</td><td><code>" + htmlEscape(package.sha256) +
             "</code></td><td><code>" + htmlEscape(package.recipe_sha256) + "</code></td><td>" +
             (package.direct ? "direct" : "transitive") + "</td><td>" + htmlEscape(needs) + "</td><td>" +
             htmlEscape(status) + "</td></tr>";
    }
    out += "</tbody></table>";
    if (request.lock.packages.size() > 128) out += "<p>Additional packages are available in the administrator CLI.</p>";
  }
  if (project.dependency_requests_truncated || project.dependency_requests.size() > 16)
    out += "<p>Additional requests are available in the administrator CLI.</p>";
  out += "<h3>Available dependencies</h3><p>Provisioned dependency inventory is not available yet.</p></section>";
  if (project.ci_runs.empty()) {
    return out +
           "<p class=\"empty\">No CI runs recorded yet. A push to a CI-enabled branch queues a run "
           "of the repository's <code>.ckgit/ci.yml</code>.</p>";
  }
  out += "<table class=\"ci-runs\"><thead><tr><th>Status</th><th>Ref</th><th>Commit</th><th>When</th>"
         "<th>Steps</th></tr></thead><tbody>";
  for (const CiRunRecord& run : project.ci_runs) {
    const CiRunDisplay display = ciRunDisplay(run);
    out += "<tr><td>" + statusBadge(project.name, run, display) + runnerNote(run) + "</td>";
    out += "<td>" + htmlEscape(branchLabel(run.ref)) + "</td>";
    out += "<td><a href=\"/project/" + htmlEscape(project.name) + "/commit/" + htmlEscape(run.commit_id) +
           "\"><code>" + htmlEscape(shortId(run.commit_id)) + "</code></a></td>";
    const std::string timing = ciRunTiming(display);
    const std::string when = run.started_epoch_seconds
        ? "<span title=\"" + htmlEscape(formatUtcTimestamp(run.started_epoch_seconds)) + "\">" +
              htmlEscape(relativeTime(run.started_epoch_seconds)) + "</span>" +
              (timing.empty() ? std::string() : " · " + htmlEscape(timing))
        : std::string("&mdash;");
    out += "<td>" + when + "</td><td>";
    for (std::size_t index = 0; index < run.steps.size(); ++index) {
      if (index > 0) out += " \xe2\x86\x92 ";  // → between steps
      const CiStepResult& step = run.steps[index];
      const std::string label = step.name.empty() ? ("step " + std::to_string(index)) : step.name;
      const std::string url = "/project/" + project.name + "/ci/" + run.run_id + "/" +
                              std::to_string(index) + ".log";
      const std::string state = step.timed_out ? "timeout" : ("exit " + std::to_string(step.exit_code));
      out += "<a href=\"" + htmlEscape(url) + "\">" + htmlEscape(label) + "</a> (" + htmlEscape(state) +
             (step.output_truncated ? ", log truncated" : "") + ")";
    }
    out += "</td></tr>";
    // The per-run detail line is intentionally omitted here: the status and
    // step columns already convey it for runs that ran steps, and the reason a
    // step-less run was skipped or errored is shown on the run's own page.
    if (!run.artifacts.empty()) {
      out += "<tr class=\"ci-artifacts\"><td colspan=\"5\"><span class=\"muted\">Artifacts:</span> ";
      for (const CiArtifactRecord& artifact : run.artifacts) {
        if (!artifact.note.empty()) {
          out += htmlEscape(artifact.name) + " (" + htmlEscape(artifact.note) + ") ";
          continue;
        }
        const std::string url =
            "/project/" + project.name + "/ci/" + run.run_id + "/artifacts/" + artifact.name;
        out += "<a href=\"" + htmlEscape(url) + "\">" + htmlEscape(artifact.name) + ".tar</a> (" +
               htmlEscape(formatBytes(artifact.bytes));
        if (artifact.expires_epoch_seconds == 0) {
          out += ", kept";
        } else {
          out += ", expires " + htmlEscape(formatUtcTimestamp(artifact.expires_epoch_seconds));
        }
        out += ") ";
      }
      out += "</td></tr>";
    }
  }
  out += "</tbody></table>";
  return out;
}

std::string renderCiRunDetail(const ProjectSummary& project, const CiRunRecord& run,
                              const std::optional<std::string>& live_log, std::size_t live_step,
                              const std::string& nonce, const std::vector<CiWorkflowJobSummary>& jobs,
                              bool cancel_requested) {
  const CiRunDisplay display = ciRunDisplay(run);
  const std::string project_url = "/project/" + htmlEscape(project.name);
  std::string out = "<p><a href=\"" + project_url + "/ci\">\xe2\x86\x90 Back to CI</a></p>";
  out += "<h1 class=\"ci-run-head\"><span class=\"ci-icon-lg\" aria-hidden=\"true\">" + std::string(display.icon) +
         "</span> <span class=\"ci-status ci-" + std::string(display.name) + "\">" + std::string(display.name) +
         "</span></h1>";

  out += "<dl class=\"ci-run-meta\"><dt>Ref</dt><dd>" + htmlEscape(branchLabel(run.ref)) + "</dd>";
  out += "<dt>Commit</dt><dd><a href=\"" + project_url + "/commit/" + htmlEscape(run.commit_id) + "\"><code>" +
         htmlEscape(shortId(run.commit_id)) + "</code></a></dd>";
  if (run.started_epoch_seconds) {
    out += "<dt>Started</dt><dd><span title=\"" + htmlEscape(formatUtcTimestamp(run.started_epoch_seconds)) +
           "\">" + htmlEscape(relativeTime(run.started_epoch_seconds)) + "</span></dd>";
  }
  const std::string timing = ciRunTiming(display);
  if (!timing.empty()) {
    out += "<dt>" + std::string(display.active ? "Elapsed" : "Duration") + "</dt><dd>" + htmlEscape(timing) + "</dd>";
  }
  if (!run.runner.empty()) {
    out += "<dt>Runner</dt><dd><a href=\"/ci/runners\">" + htmlEscape(run.runner) + "</a>" +
           (run.runner == kCiPrimaryRunnerName ? std::string(" <span class=\"muted\">(this server)</span>") : "") +
           "</dd>";
  }
  if (run.attempt > 1) {
    out += "<dt>Attempt</dt><dd>" + std::to_string(run.attempt) +
           " <span class=\"muted\">(an earlier runner was lost; its logs are kept on the server)</span></dd>";
  }
  if (run.execution) {
    const auto& execution = *run.execution;
    out += "<dt>Execution (runner-reported)</dt><dd>" + htmlEscape(execution.platform) + "/" +
        htmlEscape(execution.architecture) + "; isolation " + htmlEscape(execution.isolation) +
        "; network " + htmlEscape(execution.network) + "</dd>";
    out += "<dt>Limits per step</dt><dd>Memory: " +
        (execution.memory_bytes ? htmlEscape(formatBytes(execution.memory_bytes)) : "not configured") +
        "; processes: " + (execution.process_limit ? std::to_string(execution.process_limit) : "not configured") +
        "; timeout: " + (execution.timeout_seconds ? std::to_string(execution.timeout_seconds) + "s" : "not configured") + "</dd>";
  }
  if (!run.detail.empty()) out += "<dt>Detail</dt><dd>" + htmlEscape(run.detail) + "</dd>";
  out += "</dl>";

  // Cancel affordances, mirrored across channels: a loopback POST button and the
  // equivalent client command (which drops the same cancel marker through the
  // restricted SSH control channel).
  // The marker is honored by the runner even before it claims the job (see
  // runCiWorkflow), so this same button also cancels a run still Pending.
  if (display.active) {
    if (cancel_requested) {
      out += "<p class=\"notice\">Cancellation requested \xe2\x80\x94 waiting for the runner to stop.</p>";
    } else if (display.name == "pending") {
      out += "<p class=\"notice\">Queued \xe2\x80\x94 waiting for a runner.</p>";
    }
    out += "<div class=\"ci-cancel\"><form method=\"post\" action=\"" + project_url + "/ci/" +
           htmlEscape(run.run_id) + "/cancel\"><button type=\"submit\" class=\"ci-cancel-button\"" +
           (cancel_requested ? " disabled>Cancellation requested" : ">\xe2\x9b\x94 Cancel run") +
           "</button></form>";
    out += "<details class=\"ci-cancel-cli\"><summary>Cancel from the command line</summary><pre><code>"
           "ckgit ci cancel " + htmlEscape(run.run_id) + " --project " + htmlEscape(project.name) +
           "</code></pre></details></div>";
  } else if (display.name == "interrupted") {
    out += "<p class=\"notice\">This run stopped reporting progress; its runner may have been interrupted. "
           "The recorded status settles at the next runner sweep.</p>";
  }

  if (!run.parent_run_id.empty()) {
    out += "<p>Job <strong>" + htmlEscape(run.workflow_job) + "</strong> of <a href=\"" + project_url +
           "/ci/" + htmlEscape(run.parent_run_id) + "\">workflow " + htmlEscape(run.parent_run_id) + "</a></p>";
  }
  if (!jobs.empty()) {
    out += "<h2>Jobs</h2><table><thead><tr><th>Job</th><th>Status</th><th>Requested labels</th>"
           "<th>Runner</th><th>Attempt</th></tr></thead><tbody>";
    for (const auto& job : jobs) {
      out += "<tr><td><a href=\"" + project_url + "/ci/" + htmlEscape(job.run_id) + "\">" + htmlEscape(job.name) +
             "</a>" + (job.optional ? std::string(" <span class=\"muted\">(optional)</span>") : std::string()) +
             "</td><td>" + htmlEscape(ciRunStatusName(job.status)) + "</td><td>" +
             htmlEscape(formatCiLabelList(job.runs_on)) + "</td><td>" +
             (!job.placement.runner.empty()          ? htmlEscape(job.placement.runner)
              : ciRunStatusIsActive(job.status) ? std::string("Waiting for matching labels")
                                                : std::string("Not started")) +
             "</td><td>" + std::to_string(job.placement.attempt) + "</td></tr>";
    }
    out += "</tbody></table>";
  }
  if (jobs.empty()) out += "<h2>Steps</h2><ol class=\"ci-steps\">";
  if (jobs.empty()) for (std::size_t index = 0; index < run.steps.size(); ++index) {
    const CiStepResult& step = run.steps[index];
    const std::string label = step.name.empty() ? ("step " + std::to_string(index)) : step.name;
    const std::string url = project_url + "/ci/" + htmlEscape(run.run_id) + "/" + std::to_string(index) + ".log";
    const std::string state = step.timed_out ? "timeout" : ("exit " + std::to_string(step.exit_code));
    out += "<li><span class=\"ci-icon\" aria-hidden=\"true\">" + std::string(stepIcon(step)) + "</span> <a href=\"" +
           url + "\">" + htmlEscape(label) + "</a> <span class=\"muted\">(" + htmlEscape(state) +
           (step.output_truncated ? ", log truncated" : "") + ")</span></li>";
  }
  const bool show_live = jobs.empty() && display.active && live_log.has_value();
  if (show_live) {
    out += "<li class=\"ci-step-running\"><span class=\"ci-icon\" aria-hidden=\"true\">" +
           std::string(ciRunStatusIcon(CiRunStatus::Running)) + "</span> <a href=\"" + project_url + "/ci/" +
           htmlEscape(run.run_id) + "/" + std::to_string(live_step) + ".log\">step " + std::to_string(live_step) +
           "</a> <span class=\"muted\">(running\xe2\x80\xa6)</span></li>";
  }
  if (jobs.empty()) out += "</ol>";

  if (show_live) {
    // project.name and run.run_id are validated tokens ([A-Za-z0-9._-] etc.), so
    // this URL carries no character that could escape the data attribute or the
    // script below; the follow script reads it from the attribute and
    // interpolates nothing itself.
    const std::string stream_url =
        project_url + "/ci/" + htmlEscape(run.run_id) + "/" + std::to_string(live_step) + ".stream";
    out += "<h2>Live output <span class=\"muted\">\xc2\xb7 step " + std::to_string(live_step) + "</span></h2>";
    out += "<div class=\"ci-log-controls\"><button type=\"button\" id=\"ci-live-btn\" data-stream=\"" +
           htmlEscape(stream_url) + "\">Stop</button> <span id=\"ci-live-note\" class=\"muted\"></span></div>";
    constexpr std::size_t kTailBytes = 16 * 1024;
    std::string_view view(*live_log);
    const bool trimmed = view.size() > kTailBytes;
    if (trimmed) view = view.substr(view.size() - kTailBytes);
    out += "<pre class=\"ci-log ci-log-live\" id=\"ci-live-log\">";
    if (trimmed) {
      out += "<span class=\"muted\">\xe2\x80\xa6 showing the last 16 KiB; open the step log for the full "
             "output\n</span>";
    }
    out += escapePre(view);
    out += "</pre>";
    out += "<noscript><p class=\"muted\">This page refreshes automatically while the run is active.</p>"
           "</noscript>";
    // A nonce-scoped follow script mirroring renderCiLogView's below: same
    // atBottom()-gated auto-scroll so new output never yanks a reader back up,
    // same Last-Event-ID resume on a dropped connection. Two differences: it
    // starts following immediately (this block only renders while the run is
    // active, so there is nothing to opt into), and instead of relying on the
    // page's own meta-refresh (inert here — see pageLayout's <noscript> wrap,
    // since this script's whole premise is that scripting is enabled), it
    // reloads once when the step's "done" event arrives, so the Steps list
    // and overall status catch up without a recurring whole-page reload.
    out += "<script nonce=\"" + nonce + "\">";
    out += "(function(){"
           "var b=document.getElementById('ci-live-btn'),"
           "n=document.getElementById('ci-live-note'),"
           "x=document.getElementById('ci-live-log'),"
           "u=b.getAttribute('data-stream'),e=null;"
           // The log box scrolls itself (max-height + overflow:auto in the
           // stylesheet) rather than growing the page, so "at the bottom" is
           // measured against the box's own scroll position, not the window's.
           "function atBottom(){return x.scrollTop+x.clientHeight>=x.scrollHeight-24;}"
           "function stop(m){if(e){e.close();e=null;}b.textContent='Resume';if(m)n.textContent=m;}"
           "function start(){b.textContent='Stop';n.textContent='Connecting\\u2026';x.textContent='';e=new EventSource(u);"
           "e.onopen=function(){n.textContent='Following live\\u2026';};"
           "e.onmessage=function(ev){var s=atBottom();x.appendChild(document.createTextNode(ev.data+'\\n'));"
           "if(x.childNodes.length>20000)x.removeChild(x.firstChild);if(s)x.scrollTop=x.scrollHeight;};"
           "e.addEventListener('done',function(){n.textContent='Step finished \\u2014 reloading\\u2026';"
           "if(e){e.close();e=null;}setTimeout(function(){location.reload();},600);});"
           "e.onerror=function(){if(e&&e.readyState===2){stop('Connection closed.');}else{n.textContent='Reconnecting\\u2026';}};}"
           "b.addEventListener('click',function(){e?stop('Paused.'):start();});"
           "start();"
           "})();";
    out += "</script>";
  }

  if (!run.artifacts.empty()) {
    out += "<h2>Artifacts</h2><ul class=\"ci-artifacts\">";
    for (const CiArtifactRecord& artifact : run.artifacts) {
      if (!artifact.note.empty()) {
        out += "<li>" + htmlEscape(artifact.name) + " <span class=\"muted\">(" + htmlEscape(artifact.note) +
               ")</span></li>";
        continue;
      }
      out += "<li><a href=\"" + project_url + "/ci/" + htmlEscape(run.run_id) + "/artifacts/" +
             htmlEscape(artifact.name) + "\">" + htmlEscape(artifact.name) + ".tar</a> <span class=\"muted\">(" +
             htmlEscape(formatBytes(artifact.bytes)) + ")</span></li>";
    }
    out += "</ul>";
  }
  return out;
}

std::string renderCiLogView(const ProjectSummary& project, const std::string& run_id, int step,
                            const std::string& log, const std::string& nonce) {
  const std::string project_url = "/project/" + htmlEscape(project.name) + "/ci";
  // project.name, run_id and step are all validated tokens ([A-Za-z0-9._-] etc.),
  // so this URL carries no character that could escape the data attribute or the
  // script; the follow script reads it from the attribute and interpolates
  // nothing itself.
  const std::string stream_url =
      "/project/" + project.name + "/ci/" + run_id + "/" + std::to_string(step) + ".stream";

  std::string out = "<p><a href=\"" + project_url + "\">\xe2\x86\x90 Back to CI</a> \xc2\xb7 <a href=\"" +
      project_url + "/" + htmlEscape(run_id) + "\">run</a></p>";
  out += "<div class=\"ci-log-controls\"><button type=\"button\" id=\"ci-follow-btn\" data-stream=\"" +
      htmlEscape(stream_url) + "\">Follow live</button> <span id=\"ci-follow-note\" class=\"muted\"></span></div>";
  out += "<pre class=\"ci-log\" id=\"ci-log\">" + escapePre(log) + "</pre>";
  // A static, self-contained follow script: it reads the SSE endpoint from the
  // button's data attribute, so nothing is interpolated into the script body.
  out += "<script nonce=\"" + nonce + "\">";
  out += "(function(){"
         "var b=document.getElementById('ci-follow-btn'),"
         "n=document.getElementById('ci-follow-note'),"
         "x=document.getElementById('ci-log'),"
         "u=b.getAttribute('data-stream'),e=null;"
         // The log box scrolls itself (max-height + overflow:auto in the
         // stylesheet) rather than growing the page, so "at the bottom" is
         // measured against the box's own scroll position, not the window's.
         "function atBottom(){return x.scrollTop+x.clientHeight>=x.scrollHeight-24;}"
         "function stop(m){if(e){e.close();e=null;}b.textContent='Follow live';if(m)n.textContent=m;}"
         // Clear the static snapshot once when following begins; a later reconnect
         // resumes from Last-Event-ID and appends, so it must not clear.
         "function start(){b.textContent='Stop';n.textContent='Connecting\\u2026';x.textContent='';e=new EventSource(u);"
         "e.onopen=function(){n.textContent='Following live\\u2026';};"
         "e.onmessage=function(ev){var s=atBottom();x.appendChild(document.createTextNode(ev.data+'\\n'));"
         "if(x.childNodes.length>20000)x.removeChild(x.firstChild);if(s)x.scrollTop=x.scrollHeight;};"
         "e.addEventListener('done',function(){stop('Run finished.');});"
         "e.onerror=function(){if(e&&e.readyState===2){stop('Connection closed.');}else{n.textContent='Reconnecting\\u2026';}};}"
         "b.addEventListener('click',function(){e?stop(''):start();});"
         "})();";
  out += "</script>";
  return out;
}

std::string renderReleases(const ProjectSummary& project) {
  std::string out = "<h1>Releases</h1>";
  if (project.releases.empty()) {
    return out +
           "<p class=\"empty\">No releases yet. Push a tag whose build declares an "
           "<code>artifacts:</code> bundle to publish one; it is kept until the tag is deleted.</p>";
  }
  for (const CiReleaseRecord& release : project.releases) {
    out += "<section class=\"release\"><h2><a href=\"/project/" + htmlEscape(project.name) + "/tree/tags/" +
           htmlEscape(release.tag) + "\">" + htmlEscape(release.tag) + "</a></h2>";
    out += "<p class=\"muted\"><a href=\"/project/" + htmlEscape(project.name) + "/commit/" +
           htmlEscape(release.commit_id) + "\"><code>" + htmlEscape(shortId(release.commit_id)) + "</code></a>";
    if (release.created_epoch_seconds != 0) {
      out += " · <span title=\"" + htmlEscape(formatUtcTimestamp(release.created_epoch_seconds)) + "\">" +
             htmlEscape(relativeTime(release.created_epoch_seconds)) + "</span>";
    }
    out += "</p>";
    if (!release.notes.empty()) {
      out += "<pre class=\"release-notes\">" + escapePre(release.notes) + "</pre>";
    }
    if (release.assets.empty()) {
      out += "<p class=\"empty\">No assets.</p>";
    } else {
      out += "<ul class=\"release-assets\">";
      for (const CiArtifactRecord& asset : release.assets) {
        if (!asset.note.empty()) {
          out += "<li>" + htmlEscape(asset.name) + " (" + htmlEscape(asset.note) + ")</li>";
          continue;
        }
        const std::string url =
            "/project/" + project.name + "/releases/" + release.tag + "/" + asset.name;
        out += "<li><a href=\"" + htmlEscape(url) + "\">" + htmlEscape(asset.name) + ".tar</a> (" +
               htmlEscape(formatBytes(asset.bytes)) + ")";
        if (!asset.sha256.empty()) {
          out += " <code class=\"muted\">" + htmlEscape(asset.sha256.substr(0, 12)) + "</code>";
        }
        out += "</li>";
      }
      out += "</ul>";
    }
    out += "</section>";
  }
  return out;
}

std::string renderCiRunners(const std::vector<CiRunnerRecord>& runners, const std::vector<CiClaim>& claims,
                            std::uint64_t now, const std::vector<std::string>& primary_labels) {
  std::string out = "<h1>CI runners</h1><p class=\"muted\">The server runs a queued job itself when no remote "
                    "runner takes it within a second; remote runners pull jobs while they are online. A workflow's "
                    "<code>runs_on:</code> sends its jobs only to runners carrying every label it names.</p>";
  out += "<table class=\"ci-runners\"><thead><tr><th>Runner</th><th>State</th><th>Last seen</th><th>Version</th>"
         "<th>Labels</th><th>Working on</th></tr></thead><tbody>";
  std::vector<std::string> names = {kCiPrimaryRunnerName};
  for (const CiRunnerRecord& runner : runners) {
    if (std::find(names.begin(), names.end(), runner.name) == names.end()) names.push_back(runner.name);
  }
  for (const CiClaim& claim : claims) {
    if (std::find(names.begin(), names.end(), claim.lease.runner) == names.end()) names.push_back(claim.lease.runner);
  }
  for (const std::string& name : names) {
    const auto record = std::find_if(runners.begin(), runners.end(),
                                     [&](const CiRunnerRecord& runner) { return runner.name == name; });
    out += "<tr><td><strong>" + htmlEscape(name) + "</strong>";
    if (name == kCiPrimaryRunnerName) out += " <span class=\"muted\">(this server)</span>";
    out += "</td><td>";
    if (name == kCiPrimaryRunnerName) {
      out += "built in";
    } else if (record == runners.end()) {
      out += "not registered";
    } else {
      out += record->enabled ? "enabled" : "disabled (draining)";
    }
    out += "</td><td>";
    if (record != runners.end() && record->last_seen_epoch_seconds != 0) {
      const std::uint64_t seen = record->last_seen_epoch_seconds;
      out += "<span title=\"" + htmlEscape(formatUtcTimestamp(seen)) + "\">" + htmlEscape(relativeTime(seen)) + "</span>";
      if (now > seen + 180) out += " <span class=\"muted\">(offline?)</span>";
    } else {
      out += "&mdash;";
    }
    out += "</td><td>" + (record != runners.end() ? htmlEscape(record->version) : std::string()) + "</td><td>";
    // A runner's name is always one of its labels; runs_on: may ask for any of them.
    const std::vector<std::string>& labels =
        name == kCiPrimaryRunnerName ? primary_labels : record != runners.end() ? record->labels : primary_labels;
    out += "<code>" + htmlEscape(name) + "</code>";
    if (name == kCiPrimaryRunnerName || record != runners.end()) {
      for (const auto& label : labels) out += " <code>" + htmlEscape(label) + "</code>";
    }
    out += "</td><td>";
    bool any = false;
    for (const CiClaim& claim : claims) {
      if (claim.lease.runner != name) continue;
      if (any) out += "<br>";
      any = true;
      out += "<a href=\"/project/" + htmlEscape(claim.job.project_name) + "/ci/" + htmlEscape(claim.job.job_id) +
             "\">" + htmlEscape(claim.job.project_name) + " " + htmlEscape(branchLabel(claim.job.ref)) + "</a>";
      if (claim.job.attempt > 1) out += " <span class=\"muted\">attempt " + std::to_string(claim.job.attempt) + "</span>";
    }
    if (!any) out += "<span class=\"muted\">idle</span>";
    out += "</td></tr>";
  }
  out += "</tbody></table>";
  return out;
}

}  // namespace ckgit
