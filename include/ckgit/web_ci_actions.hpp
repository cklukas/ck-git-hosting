// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <string>

#include "ckgit/ci_manual.hpp"
#include "ckgit/project_summary.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {

// The buttons that start CI runs. Every one is a plain form that posts to a
// route of this server, so all of them work without JavaScript. Pages for a
// reader who may not act (see setPageActions) say so instead of offering them.

// The page behind "Start a run": the list of branches and tags, and for the
// chosen one what would be built and published, then the button. `active_run`
// is the run that already does this work, if any. An empty plan asks for a
// choice only.
std::string renderCiStartPage(const ProjectSummary& project, const CiRunPlan& plan, const std::string& active_run);

// What became of a request that is not answered with a run: still waiting, or
// refused and why.
std::string renderCiRequestPage(const CiManualRequest& request);

// "Run again" on the page of a finished run: what it does, what it publishes,
// the buttons, and the equivalent command.
std::string renderCiRunAgain(const ProjectSummary& project, const CiRunRecord& run, const CiRunPage& page);
// The button for one row of a finished run's table of jobs.
std::string renderCiJobAgain(const ProjectSummary& project, const CiRunRecord& run, const std::string& job);

}  // namespace ckgit
