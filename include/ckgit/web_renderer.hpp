// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/project_summary.hpp"
#include "ckgit/ci_control.hpp"
#include "ckgit/ci_manual.hpp"

namespace ckgit {

struct PageContext {
  // Named identity is kept independently from the immutable commit used to
  // read this page. A commit ID must never be relabelled as an arbitrary ref.
  std::string ref;
  std::string commit_id;
  std::string section;
  std::string path;
  int year{0};
  int month{0};
};

std::string htmlEscape(std::string_view value);
// The rows of the project list to show: every word has to occur in the name.
struct ProjectFilter {
  std::string words;
  bool only_failing = false;
};
std::string renderProjectTable(const std::vector<ProjectSummary>& projects, bool sort_by_name = false,
                               const ProjectFilter& filter = {});
std::string renderProjectDetail(const ProjectSummary& project, const PageContext* context = nullptr);
// What the list of runs shows beside a run's own record.
struct CiRunRow {
  std::vector<CiWorkflowJobSummary> jobs;  // empty for a run of a single job
  std::string waiting;                     // why the run does not go on; empty when it does
};
// The read-only CI page body: the project's recent runs, each with its jobs or
// steps and links to their logs. Wrapped by pageLayout by the caller. `rows`
// is keyed by run id; a run without an entry shows what its record says.
std::string renderCiRuns(const ProjectSummary& project, const std::map<std::string, CiRunRow>& rows = {});
// The runners page: the server's own runner, every registered remote runner
// (state, last contact, version), and what each is working on now.
std::string renderCiRunners(const std::vector<CiRunnerRecord>& runners, const std::vector<CiClaim>& claims,
                            std::uint64_t now, const std::vector<std::string>& primary_labels = {});
// What a run's page shows beside its record. Everything is optional.
struct CiRunPage {
  std::vector<CiWorkflowJobSummary> jobs;
  CiRunInfo info;                    // why it waits, its publication, its re-runs
  std::vector<CiFailure> failures;   // see loadCiFailures
  bool cancel_requested = false;
  // The running step's captured output while the run is active, and that
  // step's index. The log tail carries the same "Stop"/follow control as the
  // step-log page (see below); `nonce` authorizes its inline script.
  std::optional<std::string> live_log;
  std::size_t live_step = 0;
  std::string nonce;
  // What running a finished run again would do (planCiRepeat): all of it, or
  // the one job the page is about; and, when it failed, only its failed jobs.
  std::optional<CiRunPlan> again;
  std::optional<CiRunPlan> failed_again;
  std::string notice;  // why the reader was sent here, if that needs saying
};
// The live status page for one run: overall status with building and waiting
// time, what failed or what it waits for, its jobs or steps, the running step's
// log tail, artifacts, and the cancel affordances.
std::string renderCiRunDetail(const ProjectSummary& project, const CiRunRecord& run, const CiRunPage& page = {});
// The step-log page body: the captured output, plus a "Follow live" control that
// tails the running step over Server-Sent Events. Progressive enhancement — the
// static log is the whole page without JavaScript. `nonce` authorizes the small
// inline follow script under the page's scoped CSP; the SSE endpoint is the
// step's `.stream` sibling, carried in a data attribute so the script stays
// static (no interpolation).
std::string renderCiLogView(const ProjectSummary& project, const std::string& run_id, int step,
                            const std::string& log, const std::string& nonce);
std::string renderReleases(const ProjectSummary& project);

// Presentation-ready view of a run at render time, shared by the index table,
// the CI list, and the run page so they agree. A Running record whose heartbeat
// has aged past kCiRunStaleSeconds is reported as interrupted (not live), and
// `seconds` is the elapsed time while active or the total once finished.
struct CiRunDisplay {
  std::string_view icon;
  std::string_view name;   // "running", "success", "interrupted", …
  std::uint64_t seconds;   // building: elapsed (active) or total (finished); 0 = unknown
  bool active;             // still live: a running run with a fresh heartbeat
  // Waiting, which `seconds` leaves out: before the run started, and between
  // jobs when none of them was running. 0 = unknown or none.
  std::uint64_t waited_seconds = 0;
};
CiRunDisplay ciRunDisplay(const CiRunRecord& run);
// The same view evaluated at an explicit time: the CLI judges a run with the
// server's clock (reported in each CI control response), so a skewed client
// clock can neither hide an interrupted run nor invent one.
CiRunDisplay ciRunDisplayAt(const CiRunRecord& run, std::uint64_t now_epoch_seconds);
// True when any run is still live (drives whether a page auto-refreshes).
bool ciAnyActiveRun(const std::vector<CiRunRecord>& runs);
// True when the newest run that came to a result did not succeed. Runs that
// wait, are at work, or were cancelled say nothing about that.
bool ciFailing(const std::vector<CiRunRecord>& newest_first);
// A run's elapsed/total time rendered as "M:SS min" (or "H:MM:SS" past an
// hour); empty when the time is unknown.
std::string ciRunTiming(const CiRunDisplay& display);
// The waiting time in the same form; empty when there was none worth telling
// (less than ten seconds).
std::string ciRunWaitTiming(const CiRunDisplay& display);

}  // namespace ckgit

namespace ckgit {
struct RuntimeComponent;  // ckgit/runtime_status.hpp
// Sets the running server-component versions the About dialog lists on the
// current thread's next rendered page. The hosting daemon calls this per
// request; other callers of pageLayout leave it empty and the dialog shows only
// this process's own build.
void setAboutServerComponents(std::vector<RuntimeComponent> components);
// Whether the pages rendered next on this thread offer actions: the token
// their forms carry (see RequestGuard), or std::nullopt for a reader who may
// not act. The hosting daemon calls this per request.
void setPageActions(std::optional<std::string> form_token);
bool pageActionsOffered();
// A form that posts to an action route, complete with the token; `fields` is
// its HTML content including the button. A reader who may not act sees a note
// where actions are available instead.
std::string actionForm(std::string_view action, std::string_view fields);
std::string pageLayout(std::string_view title, std::string_view body, const ProjectSummary* project = nullptr,
                       const PageContext* context = nullptr, unsigned refresh_seconds = 0,
                       bool noscript_refresh = false);
std::string formatUtcTimestamp(std::uint64_t epoch);
std::string relativeTime(std::uint64_t epoch);
// relativeTime measured against an explicit clock, for a caller that renders
// server timestamps against the server's own time rather than the local one.
std::string relativeTimeAt(std::uint64_t epoch, std::uint64_t now);
std::string formatBytes(std::uint64_t bytes);
std::string escapePre(std::string_view value);
std::string sourceUrl(const std::string& project, const std::string& kind,
                      const std::string& ref, const std::string& path = {});
// The search box of one revision; `query` fills in what was searched for.
std::string renderSearchForm(const std::string& project, const std::string& ref, const std::string& query = {},
                             bool exact_case = false);
std::string refPicker(const ProjectSummary& project, const std::string& selected,
                      const std::string& kind, const std::string& path = {}, int year = 0, int month = 0);
std::string refLabel(const std::string& ref);
std::string renderReadme(const ProjectSummary& project, const std::string& id,
                         const std::string& path, const std::string& content, const std::string& ref = {});
}
