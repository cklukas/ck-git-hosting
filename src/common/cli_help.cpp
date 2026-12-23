// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/cli_help.hpp"

#include "ckgit/ci_store.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

#ifndef CKGIT_BUILD_VERSION
#define CKGIT_BUILD_VERSION "development"
#endif

#ifdef _WIN32
#define CKGIT_CONFIG_DISPLAY "%LOCALAPPDATA%\\ck-git-hosting\\client.ini"
#else
#define CKGIT_CONFIG_DISPLAY "~/.config/ck-git-hosting/client.ini"
#endif

namespace ckgit {
namespace {

enum class ValueKind {
  kFlag, kText, kPath, kProject, kBranch, kPort, kHost, kShell,
  kNumber,    // a decimal within the option's or argument's NumberRange
  kRunId,     // a CI run id, as `ckgit ci list` prints it
  kArtifact,  // a CI artifact name
  kRevision,  // a Git revision expression for the local repository
};

// The inclusive bounds of a kNumber value.
struct NumberRange {
  std::uint64_t minimum{0};
  std::uint64_t maximum{0};
};

struct Option {
  std::string name;
  std::string value_name;
  std::string description;
  ValueKind kind{ValueKind::kFlag};
  bool repeatable{false};
  // Still parsed and validated like any other option; only omitted from the
  // synopsis, the detailed help block, and shell completion. For test-only
  // seams that a normal user has no reason to discover.
  bool hidden{false};
  NumberRange range{};
};

struct Argument {
  std::string name;
  std::string description;
  ValueKind kind{ValueKind::kText};
  bool required{false};
  bool repeatable{false};
  NumberRange range{};
};

struct Command {
  std::vector<std::string> path;
  std::string purpose;
  std::string scope;
  std::string effects;
  std::vector<Option> options;
  std::vector<Argument> arguments;
  std::vector<std::string> examples;
  bool uses_config{true};
};

const Option kConfig{"--config", "PATH",
                     "Client configuration (default: " CKGIT_CONFIG_DISPLAY ").",
                     ValueKind::kPath};
const Option kRepo{"--repo", "PATH", "Select one checkout explicitly; use --repo . for this repository.",
                   ValueKind::kPath};
const Option kDryRun{"--dry-run", "", "Show the concrete plan without changing files, refs, or management."};
const Option kReplace{"--replace-checkout", "",
                      "Make the selected folder this device's main checkout, replacing its previous selection."};
const Option kVerbose{"--verbose", "", "Expand the plan to show every affected, unchanged, and excluded ref."};
const Option kCiProject{"--project", "NAME",
                        "Hosted project (default: the project paired with the current repository).",
                        ValueKind::kProject};
const Option kCiJob{"--job", "NAME", "Select a named job of the workflow run.", ValueKind::kArtifact};
const Option kJson{"--json", "", "Print a versioned JSON report instead of text."};
const Argument kRun{"RUN", "CI run id, as ckgit ci list prints it.", ValueKind::kRunId, true};

const std::vector<Command>& commands() {
  static const std::vector<Command> definitions{
      {{"setup"}, "Configure this device with a guided setup.",
       "Create the client configuration at --config PATH or the default location. Interactive setup asks for missing settings; command-line values also support automation.",
       "Preview the settings before saving a private configuration file. Existing files require --overwrite. Setup does not install the server, authorize SSH keys, or publish projects; run doctor to check the connection.",
       {{"--server", "USER@HOST", "Restricted Git SSH target, for example ckgit@rpi4.", ValueKind::kHost},
        {"--client-id", "ID", "Device identity matching its authorized SSH key.", ValueKind::kText},
        {"--display-name", "TEXT", "Friendly device name.", ValueKind::kText},
        {"--scan-root", "PATH", "Local discovery root; repeat for several roots.", ValueKind::kPath, true},
        {"--remote-name", "NAME", "Git remote name (default: ckgit).", ValueKind::kText},
        {"--public-path-mode", "MODE", "Reported checkout paths: basename (default) or full.", ValueKind::kText},
        {"--web-host", "HOST", "Ordinary SSH login for dashboard forwarding.", ValueKind::kHost},
        {"--remote-port", "PORT", "Dashboard port on the server (default: 8420).", ValueKind::kPort},
        {"--git-program", "PATH", "Select a Git executable (including portable Git).", ValueKind::kPath},
        {"--ssh-program", "PATH", "Select OpenSSH for direct connections and Git transport.", ValueKind::kPath},
        {"--yes", "", "Save the displayed configuration without prompting."},
        {"--overwrite", "", "Allow replacing an existing configuration; retains settings not overridden."}, kDryRun}, {},
       {"ckgit setup", "ckgit setup --server ckgit@rpi4 --client-id laptop --web-host rpi4 --yes", "ckgit setup --overwrite --dry-run"}},
      {{"doctor"}, "Diagnose configuration, SSH access, and dashboard connectivity.",
       "Inspect this configuration and its restricted Git target, then test dashboard forwarding through the configured ordinary SSH login.",
       "Read-only: sends a control ping and opens a short-lived loopback tunnel for an HTTP probe. No browser is opened or project data changed. SSH host keys must already be trusted. Failures include the next repair step and return nonzero.",
       {{"--web-host", "HOST", "Override the dashboard SSH login.", ValueKind::kHost},
        {"--remote-port", "PORT", "Override the remote dashboard port.", ValueKind::kPort},
        {"--timeout", "SECONDS", "Timeout per connection check, 1–60 seconds (default: 10).", ValueKind::kNumber, false, false, {1, 60}},
        kJson}, {},
       {"ckgit doctor", "ckgit doctor --json", "ckgit doctor --web-host admin@server --timeout 15"}},
      {{"version"}, "Show this CLI's version and the versions running on the server.",
       "Print this ckgit build, then query the configured server for the running versions of the host daemon and its CI-runner and Pages services, so all four are visible at once.",
       "Read-only: sends one control query over the restricted SSH transport, and says when this client or the server is the older one. With no configured or reachable server it prints only the local build. `ckgit --version` prints just the local build without contacting the server.",
       {}, {},
       {"ckgit version"}},
      {{"projects"}, "Discover projects hosted on the configured server.",
       "List hosted projects with this device's management state and selected checkout path. Missing and legacy unresolved selections remain visible.",
       "Read-only. Unmanaged means no selection or registration on this device; it does not scan all local folders for ordinary Git clones.",
       {{"--json", "", "Print a versioned JSON report with project names, state, checkout, and clone URL."},
        {"--uncloned", "", "Show only projects not managed on this device."},
        {"--filter", "TEXT", "Show project names containing this text (case-sensitive).", ValueKind::kText}}, {},
       {"ckgit projects", "ckgit projects --uncloned", "ckgit projects --json"}},
      {{"fetch"}, "Download hosted branches and tags without changing working files.",
       "Use all managed main checkouts by default, or select --repo PATH or --project NAME. --all explicitly selects the default scope.",
       "Fetch hosted heads into the configured remote-tracking namespace and fetch new tags. Does not change local branches, working files, or delete refs. A branch that was rewritten on the server is followed; its previous commits stay available under refs/ckgit/replaced and are named. A tag that differs is reported and left alone while everything else is fetched. Dry-run compares remote tips without downloading objects.",
       {kRepo, {"--project", "NAME", "Select one managed project.", ValueKind::kProject}, {"--all", "", "Use all managed projects."},
        {"--branch", "NAME", "Fetch this hosted branch; repeat to select several (default: all).", ValueKind::kBranch, true},
        {"--no-tags", "", "Exclude tags from this fetch."}, kDryRun, kVerbose}, {},
       {"ckgit fetch --dry-run", "ckgit fetch", "ckgit fetch --repo . --branch main"}},
      {{"update"}, "Fast-forward local branches from the server.",
       "Use all managed main checkouts by default, or select --repo PATH or --project NAME. --all explicitly selects the default scope.",
       "Fetch new commits for every local branch the server has, and new tags, then fast-forward each branch that is only behind. The checked-out branch moves only in a clean working tree; the others move without touching any file. Never switches branches, rebases, creates a merge commit, or discards local changes. What cannot move - a dirty tree, a diverged branch, a branch in use by another working tree, a differing tag - is named with the way out, needs attention, and does not hold back the rest. Dry-run makes no changes and explains when ancestry requires a fetch.",
       {kRepo, {"--project", "NAME", "Select one managed project.", ValueKind::kProject}, {"--all", "", "Use all managed projects."},
        {"--no-tags", "", "Neither fetch nor compare tags."}, kDryRun, kVerbose}, {},
       {"ckgit update --dry-run", "ckgit update --repo .", "ckgit update --all"}},
      {{"publish"}, "Publish committed local branches and tags.",
       "Inside a Git working tree, use that repository (or the explicit path). Outside Git, inspect only immediate child folders and list unpublished repositories; already published projects are skipped.",
       "Shows the plan and asks for confirmation on a terminal; --yes publishes without asking, and without a terminal the plan is only shown. Publishing creates the hosted project if needed, adds its configured remote, uploads selected committed refs, and makes the checkout managed on this device. New projects use the current committed branch as their default when it is selected; otherwise the first --branch becomes the default. Existing project identity comes from its configured remote. Uploads never force-update or delete server refs. A name the server already has is refused; ckgit link pairs a copy of an existing project instead. Submodule commits the server does not have are named. Uncommitted files and remote-tracking branches (such as origin/main) are excluded. Earlier --branch and --no-tags choices are not a saved policy.",
       {{"--name", "NAME", "Hosted name for a new project (default: folder name); must agree with an existing remote. Repository mode only.", ValueKind::kProject},
        {"--branch", "NAME", "Upload this local branch; repeat for multiple branches (default: all local branches).", ValueKind::kBranch, true},
        {"--no-tags", "", "Exclude local tags (default: include all local tags)."},
        kReplace, {"--yes", "", "Execute the displayed plan without a confirmation prompt."}, kDryRun, kVerbose},
       {{"REPOSITORY-OR-FOLDER", "Repository or parent folder to publish (default: current directory).", ValueKind::kPath}},
       {"ckgit publish", "ckgit publish --dry-run --verbose", "ckgit publish --yes", "ckgit publish /path/to/projects", "ckgit publish --branch main --no-tags --yes"}},
      {{"sync"}, "Upload committed changes from managed checkouts to the server.",
       "By default, use the private managed-project inventory for this configuration and device, with one main checkout per project. --repo selects one checkout; --scan explicitly discovers paired repositories under configured scan roots.",
       "Upload every local branch and tag that is new or ahead of the server, never by force. A diverged branch or a differing tag is named with the way out and left alone, while the others are uploaded; a branch that is only behind is left to ckgit update. This does not fetch, pull, merge, copy uncommitted files, or upload remote-tracking branches. Earlier publish --branch/--no-tags choices do not limit sync. The server also learns how much uncommitted work stays behind (counts only). --dry-run shows the same plan, checked by Git with the server, without changing either side.",
       {kRepo, {"--scan", "", "Discover paired checkouts under configured scan roots; use each project's effective main selection."},
        kReplace, kDryRun, kVerbose, kJson}, {},
       {"ckgit sync --dry-run", "ckgit sync --dry-run --json", "ckgit sync", "ckgit sync --repo . --dry-run --verbose", "ckgit sync --repo /path/to/moved-project --replace-checkout"}},
      {{"status"}, "Show what is only on this device, and how managed projects compare with the server.",
       "By default, report the same managed projects and main checkout selections as sync, including missing folders, as one table row each: in sync, behind (ckgit update downloads), unpublished (ckgit sync uploads), or marked ! when it needs attention, then a summary. Use --repo . for the current repository in full, or --scan to inspect additional discovered checkouts.",
       "Read-only. Reports uncommitted and untracked files, stashes, an unfinished merge or rebase, and commits on no branch, and for each branch how many commits are only here or only on the server, as far as this device knows them without downloading. Exit 3 means that something needs attention because neither sync nor update settles it: such work, a diverged branch, a differing tag, a missing folder, an unresolved legacy registration, or an unreachable server. Unpublished and behind projects, and branches that exist only on the server, exit 0.",
       {kRepo, {"--scan", "", "Inspect repositories under configured scan roots instead of the managed inventory."},
        {"--verbose", "", "Show each checkout as a detailed block (paired remote and every ref count) instead of the table."},
        kJson}, {},
       {"ckgit status", "ckgit status --json", "ckgit status --verbose", "ckgit status --repo .", "ckgit status --scan"}},
      {{"branches"}, "Show local and hosted branches for a paired checkout.",
       "Inspect the current repository (or --repo PATH) and compare its local branches with the hosted branches on the configured server.",
       "Read-only: queries the hosted project's refs over SSH and prints each branch with its relation: up to date, ahead, behind, diverged, only here, or only on the server. Does not fetch, push, or modify any ref.",
       {kRepo, kJson}, {},
       {"ckgit branches", "ckgit branches --json", "ckgit branches --repo /path/to/project"}},
      {{"clone"}, "Download a hosted project into a new local folder.",
       "Clone NAME from the configured server. DESTINATION defaults to NAME and must not already exist. For bulk clone, choose --all or repeated --project NAME, plus --into DIR; omit positional arguments. Already managed projects are skipped. Missing selections or destination collisions need attention and are never overwritten. Bulk clone previews and prompts on a terminal; --yes executes without prompting.",
       "Creates a Git working tree with the configured remote name. If this device has no other main checkout for the project, the new checkout joins ordinary status and sync automatically. If another main checkout exists, keep that selection and explain how to select the new copy. Cloning does not recurse into submodules.",
       {{"--all", "", "Clone every hosted project not yet managed on this device."},
        {"--project", "NAME", "Select a hosted project for bulk clone; repeat for several.", ValueKind::kProject, true},
        {"--into", "DIR", "Existing parent directory for bulk clone; each project gets its own subfolder.", ValueKind::kPath},
        {"--yes", "", "Execute the bulk plan without prompting."}, kDryRun},
       {{"NAME", "Hosted project name, without .git; omit in bulk mode.", ValueKind::kProject, true},
            {"DESTINATION", "New local folder (default: NAME). Its parent must already exist.", ValueKind::kPath}},
       {"ckgit clone my-project", "ckgit clone my-project /path/to/work-copy", "ckgit clone --all --into /path/to/projects --dry-run", "ckgit clone --all --into /path/to/projects --yes", "ckgit clone --project first --project second --into /path/to/projects"}},
      {{"scan"}, "Discover and inspect local Git working trees.",
       "Recursively inspect ROOT arguments, or configured scan_root entries when no roots are given. Configured exclusions apply. Explicit roots can be used without a configuration file.",
       "Read-only local discovery: shows branches, tags, remotes, and working-tree state. It does not register, publish, or upload projects, and it does not query the server. Discovery warnings return exit 3.",
       {{"--json", "", "Print the versioned JSON discovery report instead of text."}},
       {{"ROOT", "Directory to scan recursively; repeat to inspect several roots.", ValueKind::kPath, false, true}},
       {"ckgit scan /path/to/projects", "ckgit scan --json /path/to/projects", "ckgit scan"}},
      {{"web"}, "Open the web dashboard through an SSH tunnel.",
       "Use ADMIN-HOST when supplied, otherwise configured web_host, falling back to the host part of server with your normal SSH login. This login must allow port forwarding; the restricted ckgit Git account does not.",
       "Starts a loopback-only local tunnel, checks the dashboard, prints its URL, and opens a browser. Keep this command running while browsing. Ctrl+C closes the tunnel. Supplying ADMIN-HOST allows use without client configuration.",
       {{"--port", "PORT", "Local port (default: 8420 if free, otherwise an available port).", ValueKind::kPort},
        {"--remote-port", "PORT", "Dashboard port on the server (default: configured web_port, otherwise 8420).", ValueKind::kPort},
        {"--project", "NAME", "Open this hosted project's overview directly.", ValueKind::kProject},
        {"--no-open", "", "Print the dashboard URL without opening a browser."}},
       {{"ADMIN-HOST", "SSH host alias or user@host with forwarding permission.", ValueKind::kHost}},
       {"ckgit web", "ckgit web --no-open", "ckgit web --project my-project", "ckgit web --port 8421 --remote-port 8420 admin@server"}},
      {{"open"}, "Open this checkout's project, a file, a commit, or its CI in the web dashboard.",
       "The hosted project the current repository (or --repo PATH) is paired with. Without arguments, its overview; PATH shows a file or folder of the checkout at the current branch (at the commit, with a detached HEAD); --commit REV that commit; --ci the project's CI runs; --run RUN one run.",
       "Starts the same loopback-only SSH tunnel as ckgit web, prints the page's URL, and opens a browser. Keep this command running while browsing; Ctrl+C closes the tunnel. The dashboard shows only what reached the server, so a page for an unpublished commit or branch is missing; open says so for a commit no remote branch contains.",
       {kRepo,
        {"--commit", "REV", "Open this commit's page (for example HEAD or a branch name).", ValueKind::kRevision},
        {"--ci", "", "Open the project's CI runs."},
        {"--run", "RUN", "Open this CI run, as ckgit ci list prints it.", ValueKind::kRunId},
        {"--port", "PORT", "Local port (default: 8420 if free, otherwise an available port).", ValueKind::kPort},
        {"--remote-port", "PORT", "Dashboard port on the server (default: configured web_port, otherwise 8420).", ValueKind::kPort},
        {"--no-open", "", "Print the page's URL without opening a browser."}},
       {{"PATH", "A file or folder of the checkout, relative to the current directory.", ValueKind::kPath}},
       {"ckgit open", "ckgit open README.md", "ckgit open src/", "ckgit open --commit HEAD", "ckgit open --ci", "ckgit open --repo /path/to/project --no-open"}},
      {{"release"}, "Inspect and download a project's durable, tag-triggered releases.",
       "A release is created on the server by a `.ckgit/ci.yml` package step running against a pushed tag; it is kept until the tag is deleted.",
       "Use list to see a project's releases and their assets, or download to fetch one asset.",
       {}, {}, {"ckgit release list my-project", "ckgit release download my-project --asset packages --into /tmp"}},
      {{"release", "list"}, "List a hosted project's durable releases.",
       "Query PROJECT over the restricted SSH control channel used by refs and refresh.",
       "Read-only. Shows each release's tag, commit, creation time, and assets (name, size, sha256), newest first, bounded to the 64 most recent releases.",
       {{"--json", "", "Print a versioned JSON report instead of text."}},
       {{"PROJECT", "Hosted project to list releases for.", ValueKind::kProject, true}},
       {"ckgit release list my-project", "ckgit release list my-project --json"}},
      {{"release", "download"}, "Download one release asset.",
       "List PROJECT's releases over SSH, then choose the newest release or --tag, and its sole asset or --asset.",
       "Opens a short-lived loopback tunnel like web (the same ordinary SSH login; the restricted ckgit Git account cannot forward ports), downloads the asset into --into (default: the current directory) as NAME.tar, verifies its size and sha256 against the SSH listing, then closes the tunnel. Requires http_port configured and the dashboard reachable on the server.",
       {{"--tag", "TAG", "Release to download from (default: the newest).", ValueKind::kText},
        {"--asset", "NAME", "Asset to download (default: the release's only asset).", ValueKind::kText},
        {"--into", "DIR", "Directory to write NAME.tar into (default: the current directory).", ValueKind::kPath},
        {"--output", "PATH", "Exact destination file path to write the asset tarball to (mutually exclusive with --into).", ValueKind::kPath},
        {"--dashboard-url", "URL", "Test seam: fetch from this base URL instead of opening an SSH tunnel.",
         ValueKind::kText, false, true}},
       {{"PROJECT", "Hosted project to download a release asset from.", ValueKind::kProject, true}},
       {"ckgit release download my-project --asset packages", "ckgit release download my-project --tag v1.2.0 --asset packages --output ./packages.tar"}},
      {{"ci"}, "Inspect, follow, and cancel a hosted project's CI runs.",
       "Every command but lint queries the configured server over the restricted SSH control channel. The project defaults to the hosted project paired with the current repository; --project NAME selects another. lint checks a workflow locally without the server.",
       "Read-only, except cancel, which previews the run and asks before it requests a stop. Enabling or disabling CI and managing runners stay administrator-only: ckgit-admin on the server. download fetches through a short-lived dashboard tunnel like release download.",
       {}, {}, {"ckgit ci status", "ckgit ci list --limit 5", "ckgit ci watch", "ckgit ci log RUN --follow", "ckgit ci lint"}},
      {{"ci", "status"}, "Show whether CI is enabled and a project's latest and active runs.",
       "One project, or every hosted project with --all. With --all, projects that have CI disabled and no runs are named together on one closing line; --enabled leaves them and every other CI-disabled project out, also from --json.",
       "Read-only. Times and states are judged by the server's clock with the dashboard's rules: a running run whose runner has not reported for 90 seconds shows as interrupted, a queued run as pending.",
       {kCiProject, {"--all", "", "Report every hosted project."},
        {"--enabled", "", "With --all, report only the projects that have CI enabled."}, kJson}, {},
       {"ckgit ci status", "ckgit ci status --project my-project", "ckgit ci status --all --enabled", "ckgit ci status --all --json"}},
      {{"ci", "list"}, "List a project's CI runs, newest first.",
       "The project's newest workflow runs, at most 64. Distributed children are listed by ci show.",
       "Read-only. Shows each run's status, ref, short commit, start time, duration, and run id.",
       {kCiProject, {"--limit", "N", "Show at most N runs, 1-64 (default: 20).", ValueKind::kNumber, false, false, {1, kMaximumControlCiRuns}}, kJson}, {},
       {"ckgit ci list", "ckgit ci list --limit 5", "ckgit ci list --project my-project --json"}},
      {{"ci", "show"}, "Show one CI run with its steps and artifacts.",
       "RUN of the selected project.",
       "Read-only. Shows the status, ref, commit, timestamps, detail, every completed step (exit code, timeout, truncated log), the running step, and the run's artifacts.",
       {kCiProject, kCiJob, kJson}, {kRun}, {"ckgit ci show RUN", "ckgit ci show RUN --json"}},
      {{"ci", "log"}, "Print a CI step's log.",
       "STEP of RUN, counted from 0 (default: the running step, otherwise the one that failed, otherwise the last). Of a run with several jobs, the job that is running, otherwise the one that failed; --job NAME selects another.",
       "Read-only. Writes the step's raw log to standard output; which job and step it is goes to standard error. When several jobs are running, or several failed, it lists them instead. --follow keeps reading while the step runs and, without STEP, continues with each following step and job until the run finishes.",
       {kCiProject, kCiJob, {"--follow", "", "Keep reading until the step, and without STEP the run, finishes."}},
       {kRun, {"STEP", "Step index, as ckgit ci show lists it.", ValueKind::kNumber, false, false, {0, kMaximumCiSteps}}},
       {"ckgit ci log RUN", "ckgit ci log RUN 2", "ckgit ci log RUN --follow"}},
      {{"ci", "watch"}, "Wait for a CI run to finish and report its steps.",
       "RUN, or the project's newest active run, otherwise its newest run.",
       "Read-only. Polls the run, prints each step or job as it completes and what a waiting one waits for, and exits 0 when the run succeeded or 5 when it finished otherwise (failure, timeout, error, skipped, cancelled, or interrupted). Ctrl+C stops watching without affecting the run.",
       {kCiProject, kCiJob, {"--interval", "SECONDS", "Seconds between polls, 1-3600 (default: 5).", ValueKind::kNumber, false, false, {1, 3600}}},
       {{"RUN", "CI run id (default: the newest active run, otherwise the newest run).", ValueKind::kRunId}},
       {"ckgit ci watch", "ckgit ci watch RUN", "ckgit ci watch RUN --job linux", "ckgit ci watch --project my-project --interval 10"}},
      {{"ci", "artifacts"}, "List a CI run's artifacts.",
       "RUN of the selected project.",
       "Read-only. Shows each artifact's name, size, sha256, and expiry, or the note that says why it was not stored.",
       {kCiProject, kCiJob, kJson}, {kRun}, {"ckgit ci artifacts RUN", "ckgit ci artifacts RUN --json"}},
      {{"ci", "download"}, "Download one CI artifact.",
       "Artifact NAME of RUN, listed over SSH like artifacts.",
       "Opens a short-lived loopback tunnel like release download (the ordinary SSH login; the restricted ckgit account cannot forward ports), downloads the bundle into --into (default: the current directory) as NAME.tar, verifies its size and sha256 against the listing, then closes the tunnel. Requires http_port configured and the dashboard reachable on the server.",
       {kCiProject, kCiJob, {"--into", "DIR", "Directory to write NAME.tar into (default: the current directory).", ValueKind::kPath},
        {"--dashboard-url", "URL", "Test seam: fetch from this base URL instead of opening an SSH tunnel.",
         ValueKind::kText, false, true}},
       {kRun, {"NAME", "Artifact name, as ckgit ci artifacts lists it.", ValueKind::kArtifact, true}},
       {"ckgit ci download RUN build", "ckgit ci download RUN build --into /tmp"}},
      {{"ci", "lint"}, "Check a .ckgit/ci.yml workflow locally.",
       "PATH is a workflow file, or a repository whose .ckgit/ci.yml is checked (default: the current repository). --rev reads the workflow committed at REV instead of the working tree.",
       "Offline and read-only: parses the workflow exactly as the runner does and summarizes its triggers and jobs, or reports the first error with its line. It cannot resolve the server's default branch for workflows without on:, check that sister projects exist, or apply the server's limits (step timeout, log and artifact sizes, retention caps, network policy).",
       {{"--rev", "REV", "Check the workflow committed at this revision.", ValueKind::kRevision}},
       {{"PATH", "Workflow file or repository (default: the current repository).", ValueKind::kPath}},
       {"ckgit ci lint", "ckgit ci lint --rev HEAD", "ckgit ci lint path/to/ci.yml"}},
      {{"ci", "cancel"}, "Cancel a pending or running CI run.",
       "RUN of the selected project.",
       "Previews the run, then asks for confirmation on a terminal; --yes confirms without prompting and --dry-run only previews. What no runner has started ends at once; a runner stops the current step at its next check. A run whose results could not be published yet is given up. A finished run is left unchanged. Any device paired with the server may cancel any project's run.",
       {kCiProject, {"--yes", "", "Cancel without a confirmation prompt."}, kDryRun}, {kRun},
       {"ckgit ci cancel RUN --dry-run", "ckgit ci cancel RUN", "ckgit ci cancel RUN --yes"}},
      {{"checkout"}, "Inspect and select this device's managed checkouts.",
       "One main checkout is used per project and device. Full local paths are stored privately; the server receives only the path information allowed by public_path_mode.",
       "Use list to inspect the inventory, set-canonical to select the main folder, migrate to resolve legacy server-only registrations, or forget to stop managing a checkout while retaining its files.",
       {}, {}, {"ckgit checkout list", "ckgit checkout set-canonical my-project /path/to/project", "ckgit checkout migrate --dry-run"}},
      {{"checkout", "list"}, "List managed projects and their main checkouts on this device.",
       "Use the same inventory as status and sync, optionally filtered to NAME. Missing or unresolved folders remain listed. --scan additionally exposes discovered copies.",
       "Read-only. Displays the effective main checkout selection; listing another copy does not make it participate in ordinary sync.",
       {{"--scan", "", "Include additional paired copies found under configured scan roots."}, kJson},
       {{"NAME", "Show only this hosted project.", ValueKind::kProject}},
       {"ckgit checkout list", "ckgit checkout list --json", "ckgit checkout list my-project", "ckgit checkout list --scan"}},
      {{"checkout", "set-canonical"}, "Select a project's main checkout on this device.",
       "Select PATH for hosted project NAME. The folder must already be a Git checkout with a matching configured remote.",
       "Updates the private local selection and server registration used by status, publish, and sync. The command name is retained for compatibility; canonical means main checkout on this device. No commits are uploaded and no other folder is deleted.",
       {}, {{"NAME", "Hosted project to select.", ValueKind::kProject, true},
            {"PATH", "Existing checkout to use as this device's main folder.", ValueKind::kPath, true}},
       {"ckgit checkout set-canonical my-project /path/to/project"}},
      {{"checkout", "migrate"}, "Resolve legacy checkout registrations into the private local inventory.",
       "Inspect this device's legacy server registrations and configured scan roots. Match checkouts by their validated server remote and reported folder identity.",
       "Adopts only uniquely matched checkouts into local management. Ambiguous matches and missing folders stay unresolved, with instructions to select a folder explicitly. This does not upload commits or require public_path_mode=full.",
       {kDryRun}, {}, {"ckgit checkout migrate --dry-run", "ckgit checkout migrate", "ckgit checkout set-canonical my-project /path/to/project"}},
      {{"checkout", "forget"}, "Stop managing a checkout without deleting its files.",
       "Forget hosted project NAME on this device, including missing or unresolved checkout selections.",
       "Preview and confirm removal of the private main selection and this device's server registration. Requires a server connection. Files, remotes, commits, the hosted project, and other devices remain intact. Ordinary managed commands stop using this checkout. Use register to manage it again; an explicit sync --scan can also rediscover it.",
       {{"--yes", "", "Execute without a confirmation prompt."}, kDryRun},
       {{"NAME", "Hosted project to forget on this device.", ValueKind::kProject, true}},
       {"ckgit checkout forget my-project --dry-run", "ckgit checkout forget my-project", "ckgit checkout forget my-project --yes"}},
      {{"link"}, "Pair an existing clone with a project already on the server.",
       "Use the current repository, or REPOSITORY: a clone that came from elsewhere, for example from GitHub, of a project NAME that is already hosted here.",
       "Checks that both histories share a commit, downloading the server's branches if needed, then adds the configured Git remote and makes the checkout managed on this device. Unrelated histories are refused and leave no trace. Other remotes stay as they are, and nothing is uploaded or merged: afterwards ckgit status shows the differences.",
       {kReplace, kDryRun},
       {{"NAME", "Hosted project to pair with.", ValueKind::kProject, true},
        {"REPOSITORY", "Local clone of the project (default: current directory).", ValueKind::kPath}},
       {"ckgit link my-project", "ckgit link my-project /path/to/clone --dry-run"}},
      {{"register"}, "Make an existing paired checkout managed on this device.",
       "Use the current repository, or --repo PATH. The configured remote must identify a project on the configured server.",
       "Records the checkout privately and reports it with the configured path privacy. Does not create projects or upload commits. Another existing main checkout is protected unless --replace-checkout is supplied.",
       {kRepo, kReplace}, {}, {"ckgit register", "ckgit register --repo /path/to/project --replace-checkout"}},
      {{"create"}, "Create an empty hosted project.",
       "Create NAME on the configured server. For an existing local repository, publish usually completes the whole workflow in one command.",
       "Creates the empty remote project with its chosen default branch. Does not create a local checkout, add a remote, register a folder, or upload commits.",
       {{"--default-branch", "BRANCH", "Initial default branch (default: main).", ValueKind::kBranch}},
       {{"NAME", "New hosted project name, without .git.", ValueKind::kProject, true}},
       {"ckgit create my-project", "ckgit create my-project --default-branch develop"}},
      {{"default-branch"}, "Show or change a hosted project's default branch.",
       "The project defaults to the hosted project paired with the current repository; --project NAME selects another. Without BRANCH, print the current default branch. BRANCH must already exist on the server.",
       "Read-only without BRANCH. With BRANCH, previews the change and asks for confirmation on a terminal; --yes confirms without prompting and --dry-run only previews. The server points the project's HEAD at BRANCH: new clones check it out, CI workflows without on: build it, and ck-git Pages publishes only from its builds. No branch, commit, or checkout is changed, and the change is recorded in the project's events. Any device paired with the server may change it. Branch names containing '/' must be set on the server with ckgit-admin default-branch.",
       {kCiProject, {"--yes", "", "Change the default branch without a confirmation prompt."}, kDryRun},
       {{"BRANCH", "Existing hosted branch to make the default (omit to show the current one).", ValueKind::kBranch}},
       {"ckgit default-branch", "ckgit default-branch --project my-project", "ckgit default-branch develop --dry-run",
        "ckgit default-branch develop --yes"}},
      {{"config"}, "Inspect the client configuration.",
       "Use --config PATH or " CKGIT_CONFIG_DISPLAY ".",
       "Use show to inspect effective values. This command does not change configuration.",
       {}, {}, {"ckgit config show", "ckgit config show --config /path/to/client.ini"}},
      {{"config", "show"}, "Show effective client configuration values.",
       "Read --config PATH, or " CKGIT_CONFIG_DISPLAY " when --config is omitted.",
       "Read-only and local: displays the device identity, target server, remote name, scan roots, exclusions, and path privacy. Does not contact the server.",
       {}, {}, {"ckgit config show", "ckgit --config /path/to/client.ini config show"}},
      {{"completion"}, "Print shell completion definitions.",
       "Generate completion for bash, zsh, fish, or powershell from the same command and option definitions used by help and argument parsing.",
       "Writes shell code to stdout without reading configuration or contacting the server. Load it into the named shell; it completes commands, options, local paths, project names, branches, CI runs, and CI jobs. Names from the server are kept briefly beside the client configuration, and nothing is offered, without a message, when it cannot be reached.",
       {}, {{"SHELL", "Shell to generate for: bash, zsh, fish, or powershell.", ValueKind::kShell, true}},
       {"source <(ckgit completion bash)", "source <(ckgit completion zsh)", "ckgit completion fish | source", "ckgit completion powershell | Out-String | Invoke-Expression"}, false},
  };
  return definitions;
}

std::string join(const std::vector<std::string>& values, std::string_view separator = " ") {
  std::string result;
  for (const auto& value : values) {
    if (!result.empty()) result += separator;
    result += value;
  }
  return result;
}

const Command* findCommand(const std::vector<std::string>& path) {
  const auto& definitions = commands();
  const auto found = std::find_if(definitions.begin(), definitions.end(),
                                [&](const Command& command) { return command.path == path; });
  return found == definitions.end() ? nullptr : &*found;
}

std::vector<const Command*> children(const std::vector<std::string>& path) {
  std::vector<const Command*> result;
  for (const auto& command : commands()) {
    if (command.path.size() == path.size() + 1 &&
        std::equal(path.begin(), path.end(), command.path.begin())) result.push_back(&command);
  }
  return result;
}

const Option* findOption(const Command& command, const std::string& name) {
  if (command.uses_config && name == kConfig.name) return &kConfig;
  const auto found = std::find_if(command.options.begin(), command.options.end(),
                                [&](const Option& option) { return option.name == name; });
  return found == command.options.end() ? nullptr : &*found;
}

std::pair<std::string, std::optional<std::string>> splitOption(const std::string& token) {
  const auto equals = token.find('=');
  if (equals == std::string::npos) return {token, std::nullopt};
  return {token.substr(0, equals), token.substr(equals + 1)};
}

bool looksLikeOption(const std::string& value) {
  return value.size() > 1 && value.front() == '-';
}

std::string valueError(ValueKind kind, const std::string& value, NumberRange range = {}) {
  if (value.empty()) return "must not be empty";
  if (kind == ValueKind::kProject) return projectNameError(value);
  if (kind == ValueKind::kNumber) {
    std::uint64_t number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size() || number < range.minimum ||
        number > range.maximum)
      return "must be a number from " + std::to_string(range.minimum) + " to " + std::to_string(range.maximum);
  }
  if (kind == ValueKind::kRunId && !isValidCiId(value)) return "must be a CI run id as ckgit ci list prints it";
  if (kind == ValueKind::kArtifact && !isValidCiArtifactName(value))
    return "must be an artifact name of letters, digits, '.', '_', or '-'";
  if (kind == ValueKind::kRevision &&
      (value.front() == '-' || value.size() > 255 ||
       std::any_of(value.begin(), value.end(), [](unsigned char character) {
         return character <= 0x20 || character == 0x7f;
       })))
    return "must be a Git revision without a leading '-', spaces, or control characters";
  if (kind == ValueKind::kBranch && !isValidBranchName(value)) return "must be a valid local Git branch name";
  if (kind == ValueKind::kPort) {
    unsigned int port = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), port);
    if (error != std::errc{} || end != value.data() + value.size() || port == 0 || port > 65535)
      return "must be a port between 1 and 65535";
  }
  if (kind == ValueKind::kShell && value != "bash" && value != "zsh" && value != "fish" && value != "powershell")
    return "must be bash, zsh, fish, or powershell";
  if (kind == ValueKind::kHost && !isValidSshTarget(value)) {
    return "must be an SSH host alias or user@host";
  }
  return {};
}

CliInvocation failure(const std::vector<std::string>& path, const std::string& message) {
  CliInvocation result;
  result.exit_code = 2;
  result.standard_error = "ckgit: " + message + "\nTry 'ckgit help" +
                          (path.empty() ? std::string{} : " " + join(path)) + "'.\n";
  return result;
}

// "; did you mean 'ckgit sync'?" for a word that is none of the commands below
// `path`: another tool's name for the same thing, a name one level down, or a
// close spelling. Empty when there is nothing sensible to suggest.
std::string commandSuggestion(const std::vector<std::string>& path, const std::string& word) {
  static const std::vector<std::pair<std::string, std::string>> kAliases{
      {"push", "sync"}, {"upload", "sync"}, {"pull", "update"}, {"download", "fetch"}, {"diff", "status"},
      {"list", "projects"}, {"ls", "projects"}, {"repos", "projects"}, {"init", "publish"}, {"add", "publish"},
      {"pair", "link"}, {"connect", "link"}, {"login", "setup"}, {"forget", "checkout forget"},
      {"remove", "checkout forget"}, {"dashboard", "web"}, {"browse", "web"}, {"branch", "branches"},
      {"log", "ci log"}, {"logs", "ci log"}, {"runs", "ci list"}, {"ci runs", "ci list"}, {"ci tail", "ci log"},
      {"ci stop", "ci cancel"}, {"ci abort", "ci cancel"}, {"ci check", "ci lint"}};
  const auto prefix = path.empty() ? std::string{} : join(path) + " ";
  std::string suggested;
  for (const auto& [alias, meant] : kAliases) {
    if (alias == prefix + word) suggested = meant;
  }
  if (suggested.empty() && path.empty()) {
    std::size_t matches = 0;
    for (const auto& command : commands()) {
      if (command.path.size() != 2 || command.path.back() != word) continue;
      suggested = join(command.path);
      ++matches;
    }
    if (matches != 1) suggested.clear();
  }
  if (suggested.empty()) {
    std::vector<std::string> choices;
    for (const auto* child : children(path)) choices.push_back(child->path.back());
    if (path.empty()) choices.push_back("help");
    const auto close = closestMatch(word, choices);
    if (!close.empty()) suggested = prefix + close;
  }
  return suggested.empty() ? suggested : "; did you mean 'ckgit " + suggested + "'?";
}

std::string optionSuggestion(const Command* command, const std::string& name) {
  std::vector<std::string> choices{"--help"};
  if (command == nullptr) choices.push_back("--version");
  if (command == nullptr || command->uses_config) choices.push_back(kConfig.name);
  if (command != nullptr) {
    for (const auto& option : command->options)
      if (!option.hidden) choices.push_back(option.name);
  }
  const auto close = closestMatch(name, choices);
  return close.empty() ? close : "; did you mean '" + close + "'?";
}

CliInvocation success(std::string output) {
  CliInvocation result;
  result.exit_code = 0;
  result.standard_output = std::move(output);
  return result;
}

std::string synopsis(const Command& command) {
  if (command.path == std::vector<std::string>{"clone"}) {
    return "ckgit clone [--config PATH] NAME [DESTINATION]\n"
           "       ckgit clone [--config PATH] --all --into DIR [--dry-run] [--yes]\n"
           "       ckgit clone [--config PATH] --project NAME [--project NAME ...] --into DIR [--dry-run] [--yes]";
  }
  std::string result = "ckgit " + join(command.path);
  if (!children(command.path).empty()) result += " COMMAND";
  if (command.uses_config) result += " [--config PATH]";
  for (const auto& option : command.options) {
    if (option.hidden) continue;
    result += " [" + option.name;
    if (!option.value_name.empty()) result += " " + option.value_name;
    if (option.repeatable) result += " ...";
    result += "]";
  }
  for (const auto& argument : command.arguments) {
    result += " ";
    if (!argument.required) result += "[";
    result += argument.name;
    if (argument.repeatable) result += " ...";
    if (!argument.required) result += "]";
  }
  return result;
}

void optionHelp(std::ostream& output, const Option& option) {
  output << "  " << option.name;
  if (!option.value_name.empty()) output << " " << option.value_name;
  output << "\n      " << option.description << "\n";
}

std::vector<std::string> completionChoices(const std::vector<std::string>& path) {
  std::vector<std::string> choices{"--help", "-h"};
  if (path.empty()) {
    choices.insert(choices.end(), {"--version", "--config", "help"});
  } else if (const auto* command = findCommand(path)) {
    if (command->uses_config) choices.push_back("--config");
    for (const auto& option : command->options)
      if (!option.hidden) choices.push_back(option.name);
    if (path == std::vector<std::string>{"completion"}) choices.insert(choices.end(), {"bash", "zsh", "fish", "powershell"});
  }
  for (const auto* child : children(path)) choices.push_back(child->path.back());
  return choices;
}

// The names that can be completed for a value, if any. A name for something
// that does not exist yet is not one of them.
CompletionRequest::Kind completionKind(const Command& command, const std::string& value_name, ValueKind kind) {
  using Kind = CompletionRequest::Kind;
  if (value_name == "--job") return Kind::kJobs;
  if (value_name == "--name" || command.path.front() == "create") return Kind::kNone;
  if (kind == ValueKind::kProject) return Kind::kProjects;
  if (kind == ValueKind::kBranch) return Kind::kBranches;
  if (kind == ValueKind::kRunId) return Kind::kRuns;
  return Kind::kNone;
}

bool completesNames(const Command& command) {
  return std::any_of(command.options.begin(), command.options.end(), [&](const Option& option) {
           return completionKind(command, option.name, option.kind) != CompletionRequest::Kind::kNone;
         }) ||
         std::any_of(command.arguments.begin(), command.arguments.end(), [&](const Argument& argument) {
           return completionKind(command, argument.name, argument.kind) != CompletionRequest::Kind::kNone;
         });
}

std::string shellCompletion(const std::string& shell) {
  // All interpolated strings below come from the fixed command schema, never
  // from configuration, user paths, branch names, or server responses.
  std::set<std::string> value_options{kConfig.name};
  for (const auto& command : commands())
    for (const auto& option : command.options)
      if (option.kind != ValueKind::kFlag && !option.hidden) value_options.insert(option.name);
  const std::vector<std::string> valued(value_options.begin(), value_options.end());
  // The commands for which asking ckgit itself can find a name.
  std::vector<std::string> naming;
  for (const auto& command : commands())
    if (completesNames(command)) naming.push_back("'" + join(command.path) + "'");
  std::ostringstream output;
  if (shell == "bash") {
    output << "# Generated by ckgit completion bash.\n"
              "_ckgit_complete() {\n"
              "  local cur=${COMP_WORDS[COMP_CWORD]} context='' word candidate choices index skip=0 in_help=0 named=0\n"
              "  COMPREPLY=()\n"
              "  for ((index=1; index<COMP_CWORD; ++index)); do\n"
              "    word=${COMP_WORDS[index]}\n"
              "    if ((skip)); then skip=0; continue; fi\n"
              "    case $word in\n"
           << "      " << join(valued, "|") << ") skip=1; continue ;;\n"
              "      -*) continue ;;\n"
              "    esac\n"
              "    candidate=${context:+$context }$word\n"
              "    case $candidate in\n";
    for (const auto& command : commands()) output << "      '" << join(command.path) << "') context=$candidate ;;\n";
    std::vector<std::string> top_commands;
    for (const auto* child : children({})) top_commands.push_back(child->path.back());
    output << "      help) context=''; in_help=1 ;;\n"
              "    esac\n"
              "  done\n"
              "  case $context in\n"
           << "    '') if ((in_help)); then choices='" << join(top_commands)
           << "'; else choices='" << join(completionChoices({})) << "'; fi ;;\n";
    for (const auto& command : commands()) {
      std::vector<std::string> sub_only;
      for (const auto* child : children(command.path)) sub_only.push_back(child->path.back());
      output << "    '" << join(command.path) << "') if ((in_help)); then choices='" << join(sub_only)
             << "'; else choices='" << join(completionChoices(command.path)) << "'; fi ;;\n";
    }
    output << "  esac\n"
              "  if [[ $cur == -* || $skip == 0 ]]; then\n"
              "    while IFS= read -r word; do COMPREPLY+=(\"$word\"); done < <(compgen -W \"$choices\" -- \"$cur\")\n"
              "  fi\n"
              "  if [[ $cur != -* && $in_help == 0 ]]; then\n"
              "    case $context in\n"
              "      " << join(naming, "|") << ")\n"
              "        while IFS= read -r word; do COMPREPLY+=(\"$word\"); named=1; done < <(\n"
              "          command ckgit __complete \"--prefix=$cur\" \"${COMP_WORDS[@]:1:COMP_CWORD-1}\" 2>/dev/null) ;;\n"
              "    esac\n"
              "    if ((!named)); then\n"
              "      while IFS= read -r word; do COMPREPLY+=(\"$word\"); done < <(compgen -f -- \"$cur\")\n"
              "    fi\n"
              "  fi\n"
              "}\n"
              "complete -o filenames -F _ckgit_complete ckgit\n";
  } else if (shell == "zsh") {
    output << "#compdef ckgit\n# Generated by ckgit completion zsh.\n"
              "_ckgit_complete() {\n"
              "  local context='' word candidate index skip=0 in_help=0\n"
              "  local -a choices names\n"
              "  for ((index=2; index<CURRENT; ++index)); do\n"
              "    word=$words[index]\n"
              "    if ((skip)); then skip=0; continue; fi\n"
              "    case $word in\n"
           << "      " << join(valued, "|") << ") skip=1; continue ;;\n"
              "      -*) continue ;;\n"
              "    esac\n"
              "    candidate=${context:+$context }$word\n"
              "    case $candidate in\n";
    for (const auto& command : commands()) output << "      '" << join(command.path) << "') context=$candidate ;;\n";
    std::vector<std::string> top_commands;
    for (const auto* child : children({})) top_commands.push_back(child->path.back());
    output << "      help) context=''; in_help=1 ;;\n"
              "    esac\n"
              "  done\n"
              "  case $context in\n"
           << "    '') if ((in_help)); then choices=(" << join(top_commands)
           << "); else choices=(" << join(completionChoices({})) << "); fi ;;\n";
    for (const auto& command : commands()) {
      std::vector<std::string> sub_only;
      for (const auto* child : children(command.path)) sub_only.push_back(child->path.back());
      output << "    '" << join(command.path) << "') if ((in_help)); then choices=(" << join(sub_only)
             << "); else choices=(" << join(completionChoices(command.path)) << "); fi ;;\n";
    }
    output << "  esac\n"
              "  if ((!skip)); then compadd -- $choices; fi\n"
              "  if [[ $PREFIX != -* && $in_help == 0 ]]; then\n"
              "    case $context in\n"
              "      " << join(naming, "|") << ")\n"
              "        names=(${(f)\"$(command ckgit __complete \"--prefix=$PREFIX\" \"${(@)words[2,CURRENT-1]}\" 2>/dev/null)\"}) ;;\n"
              "    esac\n"
              "    if (($#names)); then compadd -- $names; else _files; fi\n"
              "  fi\n"
              "}\n"
              "compdef _ckgit_complete ckgit\n";
  } else if (shell == "fish") {
    const std::string names = "-a '(command ckgit __complete --prefix=(commandline -ct) (commandline -opc)[2..] 2>/dev/null)'";
    output << "# Generated by ckgit completion fish.\n";
    for (const auto* child : children({})) {
      output << "complete -c ckgit -f -n '__fish_use_subcommand' -a '" << child->path.front()
             << "' -d '" << child->purpose << "'\n";
    }
    output << "complete -c ckgit -f -n '__fish_use_subcommand' -a 'help' -d 'Show command help'\n"
              "complete -c ckgit -l help -s h -d 'Show help'\n"
              "complete -c ckgit -l version -d 'Show client build version'\n"
              "complete -c ckgit -l config -r -F -d 'Client configuration path'\n";
    for (const auto& command : commands()) {
      std::string cond;
      if (command.path.size() == 1) {
        cond = "__fish_seen_subcommand_from " + command.path[0];
        const auto subs = children(command.path);
        if (!subs.empty()) {
          std::vector<std::string> sub_names;
          for (const auto* sub : subs) sub_names.push_back(sub->path.back());
          cond += "; and not __fish_seen_subcommand_from " + join(sub_names);
        }
      } else {
        cond = "__fish_seen_subcommand_from " + command.path[0] + "; and __fish_seen_subcommand_from " + command.path[1];
      }
      for (const auto* sub : children(command.path)) {
        output << "complete -c ckgit -f -n '" << cond << "' -a '" << sub->path.back() << "'\n";
      }
      if (command.path == std::vector<std::string>{"completion"}) {
        output << "complete -c ckgit -f -n '" << cond << "' -a 'bash zsh fish powershell'\n";
      }
      if (std::any_of(command.arguments.begin(), command.arguments.end(), [&](const Argument& argument) {
            return completionKind(command, argument.name, argument.kind) != CompletionRequest::Kind::kNone;
          })) {
        output << "complete -c ckgit -n '" << cond << "' " << names << "\n";
      }
      for (const auto& option : command.options) {
        if (option.hidden) continue;
        const std::string opt_name = option.name.rfind("--", 0) == 0 ? option.name.substr(2) : option.name;
        output << "complete -c ckgit -n '" << cond << "' -l '" << opt_name << "'";
        if (completionKind(command, option.name, option.kind) != CompletionRequest::Kind::kNone)
          output << " -r -f " << names;
        else if (option.kind == ValueKind::kPath) output << " -r -F";
        else if (option.kind != ValueKind::kFlag) output << " -r";
        output << "\n";
      }
    }
  } else if (shell == "powershell") {
    output << "# Generated by ckgit completion powershell.\n"
              "Register-ArgumentCompleter -Native -CommandName ckgit -ScriptBlock {\n"
              "  param($wordToComplete, $commandAst, $cursorPosition)\n"
              "  $tokens = @($commandAst.CommandElements | Select-Object -Skip 1 | ForEach-Object {\n"
              "    if ($_ -is [System.Management.Automation.Language.StringConstantExpressionAst]) { $_.Value } else { $_.Extent.Text }\n"
              "  })\n"
              "  if ($wordToComplete -ne '' -and $tokens.Count -gt 0 -and $tokens[-1] -eq $wordToComplete) {\n"
              "    if ($tokens.Count -gt 1) { $tokens = $tokens[0..($tokens.Count - 2)] } else { $tokens = @() }\n"
              "  }\n"
              "  $valued = @(";
    for (std::size_t i = 0; i < valued.size(); ++i) output << (i ? ", " : "") << "'" << valued[i] << "'";
    output << ")\n"
              "  $context = ''\n"
              "  $skip = $false\n"
              "  foreach ($t in $tokens) {\n"
              "    if ($skip) { $skip = $false; continue }\n"
              "    if ($valued -contains $t) { $skip = $true; continue }\n"
              "    if ($t.StartsWith('-')) { continue }\n"
              "    $cand = if ($context -eq '') { $t } else { \"$context $t\" }\n"
              "    switch ($cand) {\n";
    for (const auto& command : commands()) {
      output << "      '" << join(command.path) << "' { $context = $cand }\n";
    }
    output << "    }\n"
              "  }\n"
              "  $choices = switch ($context) {\n"
              "    '' { @(";
    const auto root_choices = completionChoices({});
    for (std::size_t i = 0; i < root_choices.size(); ++i) output << (i ? ", " : "") << "'" << root_choices[i] << "'";
    output << ") }\n";
    for (const auto& command : commands()) {
      const auto ch = completionChoices(command.path);
      output << "    '" << join(command.path) << "' { @(";
      for (std::size_t i = 0; i < ch.size(); ++i) output << (i ? ", " : "") << "'" << ch[i] << "'";
      output << ") }\n";
    }
    output << "    default { @() }\n"
              "  }\n"
              "  if (-not $skip) {\n"
              "    $choices | Where-Object { $_ -like \"$wordToComplete*\" } | ForEach-Object {\n"
              "      [System.Management.Automation.CompletionResult]::new($_, $_, 'ParameterValue', $_)\n"
              "    }\n"
              "  }\n"
              "  if (-not $wordToComplete.StartsWith('-') -and @(" << join(naming, ", ") << ") -contains $context) {\n"
              "    & ckgit __complete \"--prefix=$wordToComplete\" @tokens 2>$null | ForEach-Object {\n"
              "      [System.Management.Automation.CompletionResult]::new($_, $_, 'ParameterValue', $_)\n"
              "    }\n"
              "  }\n"
              "}\n";
  }
  return output.str();
}

}  // namespace

std::string buildVersion() { return CKGIT_BUILD_VERSION; }

std::string versionLine(const std::string& program) { return program + " " + buildVersion() + "\n"; }

std::string clientVersion() { return versionLine("ckgit"); }

std::string clientHelp(const std::vector<std::string>& command_path) {
  std::ostringstream output;
  if (command_path.empty()) {
    output << "ckgit — publish Git projects and browse their history.\n\n"
              "Usage: ckgit [--config PATH] COMMAND [OPTIONS] [ARGUMENTS]\n"
              "       ckgit help [COMMAND [SUBCOMMAND]]\n\n"
              "Commands:\n";
    for (const auto* command : children({})) {
      output << "  " << command->path.front() << "\n      " << command->purpose << "\n";
    }
    output << "\nStart here:\n"
              "  ckgit setup                 Configure a new device.\n"
              "  ckgit doctor                Check SSH and dashboard access.\n"
              "  ckgit projects              Discover hosted projects to clone.\n"
              "  ckgit publish --dry-run     Preview this repository, or unpublished child repositories.\n"
              "  ckgit publish --yes         Publish the displayed scope.\n"
              "  ckgit link NAME             Pair a clone from elsewhere with a hosted project.\n"
              "  ckgit status                Inspect managed projects on this device.\n"
              "  ckgit sync --dry-run        Preview uploading committed branches and tags.\n"
              "  ckgit ci status             Check CI for this repository's hosted project.\n"
              "  ckgit web                   Open the dashboard.\n"
              "  ckgit open README.md        Open this checkout's file in the dashboard.\n\n"
              "Defaults and scope:\n"
              "  Configuration: " CKGIT_CONFIG_DISPLAY "; override with --config PATH.\n"
              "  The configuration selects the target server, device identity, and remote name.\n"
              "  status, sync, and checkout list share a private managed-checkout inventory.\n"
              "  Use --repo . for the current repository; scan discovers additional folders.\n"
              "  sync uploads committed local branches and tags; it does not download or merge.\n\n"
              "  fetch downloads refs; update also fast-forwards local branches.\n\n"
              "Help and conventions:\n"
              "  ckgit help publish, ckgit publish --help, and ckgit publish -h are equivalent.\n"
              "  Help and --version work offline without configuration.\n"
              "  --config may appear before or after the command. --option=value is accepted.\n"
              "  Use -- before positional paths that start with a hyphen.\n"
              "  --version prints the client build identifier.\n";
  } else {
    const auto* command = findCommand(command_path);
    if (!command) return {};
    output << "ckgit " << join(command->path) << " — " << command->purpose << "\n\n"
           << "Usage: " << synopsis(*command) << "\n\n"
           << "Scope and defaults:\n  " << command->scope << "\n\n"
           << "Effects:\n  " << command->effects << "\n";
    const auto subcommands = children(command_path);
    if (!subcommands.empty()) {
      output << "\nCommands:\n";
      for (const auto* child : subcommands) output << "  " << child->path.back() << "\n      " << child->purpose << "\n";
    }
    if (!command->arguments.empty()) {
      output << "\nArguments:\n";
      for (const auto& argument : command->arguments) output << "  " << argument.name << "\n      " << argument.description << "\n";
    }
    output << "\nOptions:\n";
    for (const auto& option : command->options)
      if (!option.hidden) optionHelp(output, option);
    if (command->uses_config) {
      optionHelp(output, kConfig);
      output << "      Its server, device identity, and remote name determine the target.\n";
    }
    output << "  -h, --help\n      Show this help without reading configuration or contacting the server.\n";
    output << "\nExamples:\n";
    for (const auto& example : command->examples) output << "  " << example << "\n";
  }
  output << "\nExit codes:\n"
            "  0  Completed, already current, previewed, or cancelled before publishing.\n"
            "  1  Operation failed; read the reported cause before retrying.\n"
            "  2  Invalid arguments; use the command's help.\n"
            "  3  Partial result or attention needed; inspect skipped/failed projects.\n"
            "  4  Another operation holds this configuration's lock; retry after it finishes.\n"
            "  5  The watched CI run finished without success; its status is reported (ci watch).\n";
  return output.str();
}

CompletionRequest completionRequest(const std::vector<std::string>& arguments) {
  CompletionRequest request;
  constexpr std::string_view kPrefixOption{"--prefix="};
  std::size_t index = 0;
  if (!arguments.empty() && arguments.front().rfind(kPrefixOption, 0) == 0) {
    request.prefix = arguments.front().substr(kPrefixOption.size());
    ++index;
  }
  std::vector<std::string> path;
  const Command* command = nullptr;
  std::string pending;  // an option whose value is at the cursor
  std::vector<std::string> positionals;
  for (; index < arguments.size(); ++index) {
    auto [name, value] = splitOption(arguments[index]);
    if (!looksLikeOption(arguments[index])) {
      auto deeper = path;
      deeper.push_back(arguments[index]);
      if (const auto* found = findCommand(deeper); found != nullptr && positionals.empty()) {
        command = found;
        path = std::move(deeper);
      } else {
        positionals.push_back(arguments[index]);
      }
      continue;
    }
    const Option* option = command != nullptr ? findOption(*command, name) : name == kConfig.name ? &kConfig : nullptr;
    if (option == nullptr || option->kind == ValueKind::kFlag) continue;
    if (!value.has_value()) {
      if (index + 1 == arguments.size()) {
        pending = name;
        break;
      }
      value = arguments[++index];
    }
    if (name == "--config") request.config_path = *value;
    if (name == "--project") request.project = *value;
    if (name == "--repo") request.repository = *value;
  }
  if (command == nullptr) return request;
  if (!pending.empty()) {
    const auto* option = findOption(*command, pending);
    if (option != nullptr) request.kind = completionKind(*command, pending, option->kind);
  } else {
    const auto position = std::min(positionals.size(), command->arguments.empty() ? 0 : command->arguments.size() - 1);
    if (position < command->arguments.size() &&
        (positionals.size() == position || command->arguments[position].repeatable)) {
      request.kind = completionKind(*command, command->arguments[position].name, command->arguments[position].kind);
    }
  }
  for (std::size_t argument = 0; argument < std::min(command->arguments.size(), positionals.size()); ++argument) {
    if (command->arguments[argument].kind == ValueKind::kRunId) request.run = positionals[argument];
    if (command->arguments[argument].kind == ValueKind::kProject) request.project = positionals[argument];
  }
  return request;
}

CliInvocation prepareClientInvocation(const std::vector<std::string>& input) {
  if (input.empty()) return failure({}, "a command is required");
  std::vector<std::string> global_arguments;
  std::size_t offset = 0;
  while (offset < input.size()) {
    const auto [name, attached] = splitOption(input[offset]);
    if (name != "--config") break;
    std::string value;
    if (attached) value = *attached;
    else if (++offset < input.size() && !looksLikeOption(input[offset])) value = input[offset];
    else return failure({}, "--config requires PATH (use --config=PATH for a value beginning with '-')");
    if (value.empty()) return failure({}, "--config requires a non-empty PATH");
    global_arguments.insert(global_arguments.end(), {"--config", value});
    ++offset;
  }
  if (offset == input.size()) return failure({}, "a command is required after --config");
  const auto& first = input[offset];
  if (first == "--version") {
    if (offset + 1 != input.size()) return failure({}, "--version does not accept additional arguments");
    return success(clientVersion());
  }
  if (first == "help" || first == "--help" || first == "-h") {
    std::vector<std::string> path(input.begin() + static_cast<std::ptrdiff_t>(offset + 1), input.end());
    if (path.empty() || findCommand(path)) return success(clientHelp(path));
    const std::vector<std::string> parent(path.begin(), path.end() - 1);
    return failure({}, "unknown help topic '" + join(path) + "'" +
                           (parent.empty() || findCommand(parent) ? commandSuggestion(parent, path.back()) : std::string{}));
  }
  std::vector<std::string> path{first};
  const Command* command = findCommand(path);
  if (first == "__complete") {
    // The generated completion scripts ask for names this way; see completionRequest.
    CliInvocation result;
    result.command = first;
    result.arguments.assign(input.begin() + static_cast<std::ptrdiff_t>(offset + 1), input.end());
    return result;
  }
  if (!command) {
    return looksLikeOption(first)
               ? failure({}, "unknown option '" + first + "'" + optionSuggestion(nullptr, splitOption(first).first))
               : failure({}, "unknown command '" + first + "'" + commandSuggestion({}, first));
  }
  std::vector<std::string> arguments = global_arguments;
  arguments.insert(arguments.end(), input.begin() + static_cast<std::ptrdiff_t>(offset + 1), input.end());

  // Locate a nested command while allowing its options (including --config)
  // before the subcommand. Values cannot accidentally become command names.
  const auto subcommands = children(path);
  if (!subcommands.empty()) {
    std::optional<std::size_t> subcommand_index;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      const auto [name, attached] = splitOption(arguments[index]);
      const Option* option = findOption(*command, name);
      if (!option) {
        for (const auto* child : subcommands) {
          if ((option = findOption(*child, name))) break;
        }
      }
      if (option && option->kind != ValueKind::kFlag && !attached) {
        if (index + 1 < arguments.size() && !looksLikeOption(arguments[index + 1])) {
          const auto next_is_sub = std::any_of(subcommands.begin(), subcommands.end(), [&](const Command* child) {
            return child->path.back() == arguments[index + 1];
          });
          // If the next token is itself a subcommand and no other subcommand
          // follows, do not swallow it as the option's value (e.g. `ci --project status`).
          if (next_is_sub && index + 2 == arguments.size()) continue;
          ++index;
        }
        continue;
      }
      if (looksLikeOption(arguments[index])) {
        if (!option && name != "--help" && name != "-h" && name != "--")
          return failure(path, "unknown option '" + name + "' for " + join(path) + optionSuggestion(command, name));
        continue;
      }
      subcommand_index = index;
      break;
    }
    if (subcommand_index) {
      path.push_back(arguments[*subcommand_index]);
      const auto* selected = findCommand(path);
      if (!selected) {
        return failure(command->path, "unknown " + first + " command '" + path.back() + "'" +
                                          commandSuggestion(command->path, path.back()));
      }
      command = selected;
      arguments.erase(arguments.begin() + static_cast<std::ptrdiff_t>(*subcommand_index));
    }
  }

  CliInvocation result;
  result.command = first;
  if (path.size() > 1) result.arguments.assign(path.begin() + 1, path.end());
  std::vector<std::string> positionals;
  std::set<std::string> present_options;
  std::set<std::pair<std::string, std::string>> repeated_values;
  bool positional_only = false;
  bool help = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto& token = arguments[index];
    if (!positional_only && token == "--") { positional_only = true; continue; }
    if (!positional_only && (token == "--help" || token == "-h")) { help = true; continue; }
    if (!positional_only && looksLikeOption(token)) {
      const auto [name, attached] = splitOption(token);
      const auto* option = findOption(*command, name);
      if (!option)
        return failure(path, "unknown option '" + name + "' for " + join(path) + optionSuggestion(command, name));
      const bool first_occurrence = present_options.insert(name).second;
      if (option->kind == ValueKind::kFlag) {
        if (attached) return failure(path, name + " does not take a value");
        if (first_occurrence) result.arguments.push_back(name);
        continue;
      }
      if (!first_occurrence && !option->repeatable) {
        return failure(path, name + " may be given only once");
      }
      std::string value;
      if (attached) value = *attached;
      else if (index + 1 < arguments.size() && !looksLikeOption(arguments[index + 1])) value = arguments[++index];
      else return failure(path, name + " requires " + option->value_name + " (use " + name + "=VALUE for a value beginning with '-')");
      const auto error = valueError(option->kind, value, option->range);
      if (!error.empty()) return failure(path, name + " " + error + ": '" + value + "'");
      if (!option->repeatable || repeated_values.emplace(name, value).second)
        result.arguments.insert(result.arguments.end(), {name, value});
      continue;
    }
    positionals.push_back(token);
  }
  if (help) return success(clientHelp(path));
  if (!children(path).empty()) return failure(path, "a " + first + " subcommand is required");
  if (path == std::vector<std::string>{"ci", "status"} && present_options.contains("--project") &&
      present_options.contains("--all"))
    return failure(path, "choose --project NAME or --all");
  if (present_options.contains("--repo") && present_options.contains("--scan"))
    return failure(path, "--repo and --scan select different scopes; choose one");
  if (first == "sync" && present_options.contains("--replace-checkout") && !present_options.contains("--repo"))
    return failure(path, "--replace-checkout requires --repo PATH");
  if (first == "sync" && present_options.contains("--json") && !present_options.contains("--dry-run"))
    return failure(path, "--json on sync requires --dry-run");
  if (path == std::vector<std::string>{"release", "download"} &&
      present_options.contains("--into") && present_options.contains("--output"))
    return failure(path, "choose --into DIR or --output PATH, not both");
  const bool bulk_clone = first == "clone" &&
      (present_options.contains("--all") || present_options.contains("--project"));
  if (bulk_clone && (present_options.contains("--all") && present_options.contains("--project")))
    return failure(path, "choose --all or --project NAME");
  if (bulk_clone && (!positionals.empty() || !present_options.contains("--into")))
    return failure(path, "bulk clone requires --into DIR and no positional arguments");
  if (first == "clone" && !bulk_clone &&
      (present_options.contains("--into") || present_options.contains("--yes") || present_options.contains("--dry-run")))
    return failure(path, "--into, --yes, and --dry-run apply to bulk clone; select --all or --project NAME");
  if ((first == "fetch" || first == "update") &&
      (static_cast<int>(present_options.contains("--repo")) + static_cast<int>(present_options.contains("--project")) +
       static_cast<int>(present_options.contains("--all")) > 1))
    return failure(path, "choose one scope: --repo PATH, --project NAME, or --all");
  // Project names, CI run ids, and artifact names may begin with '-'. Keep a
  // '--' boundary before positionals whenever any non-path positional begins
  // with '-', so handlers never mistake a project literally named '--config'
  // or '--json' for an option.
  bool needs_positional_boundary = false;
  for (std::size_t arg_index = 0, pos_index = 0;
       arg_index < command->arguments.size() && pos_index < positionals.size(); ++arg_index) {
    const auto& argument = command->arguments[arg_index];
    do {
      if (argument.kind != ValueKind::kPath && !positionals[pos_index].empty() &&
          positionals[pos_index].front() == '-') {
        needs_positional_boundary = true;
      }
      ++pos_index;
    } while (argument.repeatable && pos_index < positionals.size());
  }
  if (needs_positional_boundary) result.arguments.push_back("--");
  std::size_t positional_index = 0;
  for (const auto& argument : command->arguments) {
    if (positional_index == positionals.size()) {
      if (argument.required && !bulk_clone) return failure(path, "missing required argument " + argument.name);
      continue;
    }
    do {
      auto value = positionals[positional_index++];
      const auto error = valueError(argument.kind, value, argument.range);
      if (!error.empty()) return failure(path, argument.name + " " + error + ": '" + value + "'");
      // Handlers accept normalized options and positionals. Prefixing a relative
      // path preserves its meaning while preventing old handlers or Git from
      // interpreting a path after '--' as another option.
      if (argument.kind == ValueKind::kPath && value.front() == '-') value.insert(0, "./");
      result.arguments.push_back(std::move(value));
    } while (argument.repeatable && positional_index < positionals.size());
  }
  if (positional_index < positionals.size())
    return failure(path, "unexpected argument '" + positionals[positional_index] + "'");
  if (first == "completion") return success(shellCompletion(positionals.front()));
  return result;
}

}  // namespace ckgit
