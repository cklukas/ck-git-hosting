// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
//
// ckdocs turns a repository's Markdown (a README and a docs/ tree) into a
// self-contained static documentation site: relative links between pages, a
// pull model for referenced images and files, and no JavaScript beyond the
// small inline scripts of search and code-copy buttons where a page has them. It is a
// separate, dependency-free binary so it can run wherever a docs build step
// runs -- inside the server's sandboxed CI runner, on a developer's machine,
// or on a GitHub Actions runner -- without the sync client or the server
// being installed. See include/ckgit/docs_site.hpp for the model and
// rendering it drives.

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ckgit/temp_directory.hpp"
#ifdef _WIN32
#include "ckgit/windows.hpp"
#include <windows.h>
#include <atomic>
#endif

#include "ckgit/cli_help.hpp"
#include "ckgit/docs_output.hpp"
#include "ckgit/docs_site.hpp"
#include "mermaid.hpp"
#include "serve.hpp"

namespace {

namespace fs = std::filesystem;

constexpr int kOk = 0;
constexpr int kFailed = 1;
constexpr int kUsage = 2;
constexpr int kWarnings = 3;
constexpr unsigned short kDefaultServePort = 8422;

void usage(std::ostream& out) {
  out << "Usage:\n"
         "  ckdocs build [--root DIR] [--source DIR] [--site-url URL] [--config FILE] [--ref-tree REF=DIR]...\n"
         "               [--out DIR] [--clean] [--drafts] [--strict] [--quiet]\n"
         "  ckdocs check [--root DIR] [--source DIR] [--site-url URL] [--config FILE] [--ref-tree REF=DIR]...\n"
         "               [--drafts] [--quiet]\n"
         "  ckdocs serve [--root DIR] [--source DIR] [--site-url URL] [--config FILE] [--ref-tree REF=DIR]...\n"
         "               [--out DIR] [--port PORT] [--no-watch] [--drafts] [--quiet]\n"
         "  ckdocs --version\n"
         "  ckdocs --help\n"
         "\n"
         "Scope and defaults:\n"
         "  --root defaults to the current directory. --config defaults to <root>/ckdocs.yml\n"
         "  when that file exists, else the site uses its built-in defaults (the repository's\n"
         "  own title, docs/ when present else the root as the page source). --source, when\n"
         "  given, overrides the source tree the configuration or the default would pick,\n"
         "  relative to --root. build's --out defaults to <root>/public; serve's --out\n"
         "  defaults to a private directory removed when it exits, and its --port to 8422.\n"
         "\n"
         "Effects:\n"
         "  Mermaid fences render to local SVG images, with light and dark variants.\n"
         "  build renders every Markdown page under the source tree into a self-contained\n"
         "  static site at --out. Pages come only from what Git tracks in a work tree (a\n"
         "  gitignored planning directory, for example, is never read) or, outside a work\n"
         "  tree, from a walk that skips dotfiles, dot-directories, and symlinks. Links\n"
         "  between pages stay relative, so the result works from file:// and under any URL\n"
         "  prefix; images and files are copied only when a page references them, and only\n"
         "  those Git tracks, never hidden ones, unless publish: in the configuration names\n"
         "  them; a link to another file is reported. --out and its parents may\n"
         "  be absent, empty, or a site this tool wrote before (its .ckdocs marker), which\n"
         "  --clean replaces: exactly the files recorded there go, and anything else -- the\n"
         "  .git of a gh-pages checkout, CNAME, .nojekyll -- stays and is named. A directory\n"
         "  with other files is refused untouched. A link or heading fragment that resolves to nothing stays\n"
         "  visible text and is reported rather than stopping the build, unless --strict asks\n"
         "  for it to fail instead. check builds into a private temporary directory that is\n"
         "  always removed, implies --strict, and prints the same report -- use it in CI or\n"
         "  before publishing, when only the outcome matters. serve builds like build --out\n"
         "  is given (replacing a previous ckdocs site there the way --clean would), or into\n"
         "  a private directory removed on exit otherwise, then serves it on 127.0.0.1:--port\n"
         "  the same way a published Pages site is served, until Ctrl+C. While it serves, it\n"
         "  watches the configuration, the pages, the files they include, and the source\n"
         "  tree, and rebuilds the site in place as soon as a change settles. Open pages\n"
         "  update themselves: a page whose output changed swaps in its new content and keeps\n"
         "  its scroll position, and changed images and stylesheets reload; a rebuild that\n"
         "  fails keeps the last good site and shows its error over the open pages. Inside a\n"
         "  Git work tree a new page appears once Git tracks it (git add). --no-watch serves\n"
         "  the first build only. Only requests for localhost or 127.0.0.1 are answered. Pages\n"
         "  marked draft: true are left out unless --drafts.\n"
         "\n"
         "Several sites:\n"
         "  A configuration with a sites: list builds a portal: a welcome page at the output\n"
         "  root and each site under <out>/<id>/, every page with a site selector beside the\n"
         "  brand. Each site has its own configuration, read relative to its root: --root,\n"
         "  or for a site with ref: the tree of that Git ref -- the directory --ref-tree\n"
         "  REF=DIR names, else <ref> or origin/<ref> extracted from --root's repository\n"
         "  into a private directory removed afterwards. Findings are prefixed with the\n"
         "  site's id. --source does not apply to a portal.\n"
         "\n"
         "Options:\n"
         "  --root DIR      The repository to read (default: the current directory).\n"
         "  --source DIR    Override the page source tree, relative to --root.\n"
         "  --site-url URL  Override site.url for this publishing host (also for portals).\n"
         "  --config FILE   Read this file instead of <root>/ckdocs.yml.\n"
         "  --ref-tree REF=DIR\n"
         "                  Use DIR (relative to the current directory) as the tree of the\n"
         "                  Git ref REF for the portal sites that name it, instead of\n"
         "                  extracting it from the repository. Repeatable; portal only.\n"
         "  --out DIR       Where to write the site (default: <root>/public for build, a\n"
         "                  removed-on-exit directory for serve). build, serve.\n"
         "  --clean         Replace the site already at --out: the files ckdocs wrote there,\n"
         "                  nothing else. build only.\n"
         "  --port PORT     Loopback port to serve on (default: 8422). serve only.\n"
         "  --no-watch      Do not rebuild when the sources change. serve only.\n"
         "  --drafts        Build pages whose front matter says draft: true, which are\n"
         "                  otherwise left out of the site.\n"
         "  --strict        Fail (exit 1) on any warning: a broken link, heading fragment,\n"
         "                  include or code snippet (reported as page:line), a formula or\n"
         "                  diagram that does not parse, a front matter key that is neither\n"
         "                  ckdocs's own nor listed in front_matter.foreign_keys, an\n"
         "                  unusable front matter value or landing page, a page an explicit\n"
         "                  nav does not mention, or a Markdown file left out of the site\n"
         "                  (over the 512 KiB page limit, unreadable, or not UTF-8). build\n"
         "                  only (check always implies it).\n"
         "  --quiet         Print only errors: no summary line, no warning list.\n"
         "  -h, --help      Show this help.\n"
         "  --version       Print the build version.\n"
         "\n"
         "Examples:\n"
         "  ckdocs build\n"
         "  ckdocs build --root /srv/checkout --out /srv/checkout/public --strict\n"
         "  ckdocs check --root .\n"
         "  ckdocs serve --root .\n"
         "  ckdocs serve --drafts --port 9000\n"
         "  ckdocs build --ref-tree main=../project-main --clean\n"
         "\n"
         "Exit codes:\n"
         "  0  Built (or checked) with nothing to report; serve exits 0 after Ctrl+C.\n"
         "  1  Failed to build, or a warning became a failure under --strict.\n"
         "  2  Invalid arguments; see the usage above.\n"
         "  3  Built with warnings (build only, without --strict); read the report.\n"
         "  128 and a signal's number (130 for Ctrl+C): stopped; the output is unchanged.\n";
}

enum class Command { kBuild, kCheck, kServe };

struct Options {
  fs::path root = ".";
  std::optional<fs::path> source;
  std::optional<std::string> site_url;
  std::optional<fs::path> config;
  std::optional<fs::path> out;
  std::map<std::string, fs::path> ref_trees;
  std::optional<unsigned short> port;
  bool clean = false;
  bool strict = false;
  bool quiet = false;
  bool no_watch = false;
  bool drafts = false;
};

// Parses the options for `command`, starting at argv[start]. Each option is
// only valid for the command(s) noted in --help above; anything else is
// rejected the same way an unrecognised option is. Returns false and sets
// `error` on the first problem.
bool parseOptions(int argc, char** argv, int start, Command command, Options& options, std::string& error) {
  const bool allow_out = command != Command::kCheck;
  for (int index = start; index < argc; ++index) {
    const std::string argument = argv[index];
    const auto next = [&]() -> std::optional<std::string> {
      if (index + 1 >= argc) return std::nullopt;
      return std::string(argv[++index]);
    };
    if (argument == "--root") {
      const auto value = next();
      if (!value) { error = "--root requires a value"; return false; }
      options.root = *value;
    } else if (argument == "--source") {
      const auto value = next();
      if (!value) { error = "--source requires a value"; return false; }
      options.source = *value;
    } else if (argument == "--site-url") {
      const auto value = next();
      if (!value) { error = "--site-url requires a value"; return false; }
      // Use the configuration's URL validation and trailing-slash policy.
      std::string quoted = "'";
      for (const char byte : *value) quoted += byte == '\'' ? "''" : std::string(1, byte);
      quoted += "'";
      try {
        options.site_url = ckgit::parseDocsConfig("version: 1\nsite:\n  title: URL\n  url: " + quoted + "\n").url;
      } catch (const std::exception& failure) {
        error = "--site-url: " + std::string(failure.what());
        return false;
      }
    } else if (argument == "--config") {
      const auto value = next();
      if (!value) { error = "--config requires a value"; return false; }
      options.config = *value;
    } else if (argument == "--ref-tree") {
      const auto value = next();
      const auto equals = value ? value->find('=') : std::string::npos;
      if (!value || equals == 0 || equals == std::string::npos || equals + 1 == value->size()) {
        error = "--ref-tree requires a value of the form REF=DIR";
        return false;
      }
      if (!options.ref_trees.emplace(value->substr(0, equals), value->substr(equals + 1)).second) {
        error = "--ref-tree names ref '" + value->substr(0, equals) + "' twice";
        return false;
      }
    } else if (argument == "--out") {
      if (!allow_out) { error = "--out is not valid for check"; return false; }
      const auto value = next();
      if (!value) { error = "--out requires a value"; return false; }
      options.out = *value;
    } else if (argument == "--clean") {
      if (command != Command::kBuild) { error = "--clean is only valid for build"; return false; }
      options.clean = true;
    } else if (argument == "--port") {
      if (command != Command::kServe) { error = "--port is only valid for serve"; return false; }
      const auto value = next();
      unsigned long parsed = 0;
      if (!value || value->empty() || !std::all_of(value->begin(), value->end(), [](unsigned char byte) { return std::isdigit(byte) != 0; }) ||
          (parsed = std::strtoul(value->c_str(), nullptr, 10)) > 65535) {
        error = "--port requires a value from 0 to 65535";
        return false;
      }
      options.port = static_cast<unsigned short>(parsed);
    } else if (argument == "--no-watch") {
      if (command != Command::kServe) { error = "--no-watch is only valid for serve"; return false; }
      options.no_watch = true;
    } else if (argument == "--drafts") {
      options.drafts = true;
    } else if (argument == "--strict") {
      if (command != Command::kBuild) { error = "--strict is only valid for build"; return false; }
      options.strict = true;
    } else if (argument == "--quiet") {
      options.quiet = true;
    } else {
      error = "unknown option '" + argument + "'";
      return false;
    }
  }
  return true;
}

// Reads a whole file into a string. A size well beyond ckdocs.yml's own bound
// (kMaximumDocsConfigBytes) is refused here so a huge file gets a clear
// message instead of a slow, pointless read; the exact bound is enforced by
// parseDocsConfig itself, with its own wording.
std::string readWholeFile(const fs::path& path) {
  std::error_code error;
  const auto size = fs::file_size(path, error);
  if (error) throw std::runtime_error("cannot read '" + path.string() + "': " + error.message());
  if (size > 8 * ckgit::kMaximumDocsConfigBytes) {
    throw std::runtime_error("'" + path.string() + "' is far larger than a ckdocs configuration file should be");
  }
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (!in) throw std::runtime_error("cannot read '" + path.string() + "'");
  return buffer.str();
}

// Removes its directory on destruction, regardless of what happened inside
// it. check never leaves anything behind, on success or failure.
struct ScopedTempDirectory {
  fs::path path;

  explicit ScopedTempDirectory(std::string_view prefix) {
    path = ckgit::createTempDirectory(fs::temp_directory_path(), std::string(prefix) + "-");
  }
  ~ScopedTempDirectory() {
    std::error_code error;
    fs::remove_all(path, error);
  }
  ScopedTempDirectory(const ScopedTempDirectory&) = delete;
  ScopedTempDirectory& operator=(const ScopedTempDirectory&) = delete;
};

// ---- stopping ---------------------------------------------------------------
//
// Ctrl+C or a CI job's end must not leave a half-written directory beside the
// output: the build notices between two files and undoes what it did. A
// second signal ends the process at once.

#ifdef _WIN32
std::atomic_int g_stop_signal = 0;
BOOL WINAPI onConsoleStop(DWORD event) {
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT &&
      event != CTRL_LOGOFF_EVENT && event != CTRL_SHUTDOWN_EVENT) return FALSE;
  if (g_stop_signal != 0) return FALSE;
  g_stop_signal = SIGINT;
  // Returning from a close/shutdown handler lets Windows terminate the
  // process immediately. Give the main thread its allotted cleanup window:
  // it closes the listener, removes the private directory and exits normally.
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) Sleep(5000);
  return TRUE;
}
#else
volatile std::sig_atomic_t g_stop_signal = 0;
#endif
void onStop(int signal) {
#ifdef _WIN32
  g_stop_signal = signal;
#else
  g_stop_signal = static_cast<std::sig_atomic_t>(signal);
#endif
}

void watchForStop() {
#ifdef _WIN32
  std::signal(SIGTERM, onStop);
  if (!SetConsoleCtrlHandler(onConsoleStop, TRUE)) throw std::runtime_error("could not install the shutdown handler");
#else
  struct sigaction action {};
  action.sa_handler = onStop;
  action.sa_flags = SA_RESETHAND;
  for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
    struct sigaction before {};
    // One that is ignored (nohup) stays ignored.
    if (::sigaction(signal, nullptr, &before) == 0 && before.sa_handler != SIG_IGN) ::sigaction(signal, &action, nullptr);
  }
#endif
}

bool stopped() { return g_stop_signal != 0; }

int run(const std::string& command_name, int argc, char** argv) {
  const Command command = command_name == "build"   ? Command::kBuild
                          : command_name == "check" ? Command::kCheck
                                                     : Command::kServe;
  Options options;
  std::string parse_error;
  if (!parseOptions(argc, argv, 2, command, options, parse_error)) {
    std::cerr << "ckdocs: " << parse_error << "\n";
    usage(std::cerr);
    return kUsage;
  }

  std::error_code error;
  const auto root = fs::absolute(options.root, error);
  if (error) { std::cerr << "ckdocs: cannot resolve '" << options.root.string() << "'\n"; return kFailed; }
  std::map<std::string, fs::path> ref_trees;
  for (const auto& [ref, directory] : options.ref_trees) {
    ref_trees.emplace(ref, fs::absolute(directory, error));
    if (error) { std::cerr << "ckdocs: cannot resolve '" << directory.string() << "'\n"; return kFailed; }
  }

  watchForStop();
  const bool strict = options.strict || command == Command::kCheck;  // check always implies --strict
  std::optional<ScopedTempDirectory> scratch;
  fs::path target;
  ckgit::DocsBuildOptions build_options;
  build_options.mermaid_renderer = ckgit::renderMermaid;
  build_options.should_continue = [] { return !stopped(); };
  // serve rebuilds the same site again and again; diagrams it has drawn
  // once are reused until their source changes.
  ckgit::DocsDiagramCache diagram_cache;
  if (command == Command::kServe) build_options.diagram_cache = &diagram_cache;
  if (command == Command::kCheck) {
    scratch.emplace("ckdocs-check");
    target = scratch->path;
  } else if (command == Command::kServe && !options.out) {
    // "into a temporary directory when --out is absent": unlike build, serve
    // without --out never touches <root>/public.
    scratch.emplace("ckdocs-serve");
    target = scratch->path;
  } else {
    target = options.out ? fs::absolute(*options.out, error) : root / "public";
    // serve with an explicit --out always behaves as if --clean were given
    // too (there is no flag for it): it rebuilds the site --out holds on
    // every change, and a second run must be able to replace it as well.
    build_options.clean = options.clean || command == Command::kServe;
  }
  if (command == Command::kServe) {
    build_options.clean = true;  // rebuilds replace the served site
    build_options.served_under = "/";
  }

  // One complete build: configuration, model, site, report. Throws on
  // anything that must stop a build; returns the exit status otherwise and
  // records what a rebuild must watch.
  ckdocs::WatchSet watch;
  const auto buildOnce = [&](bool rebuilding) -> int {
    // What a killed build left goes before the tree is read: outside Git its
    // pages would pass for sources.
    ckgit::settleDocsOutput(target);
    const fs::path config_path = options.config ? fs::absolute(*options.config) : root / "ckdocs.yml";
    ckgit::DocsConfig config =
        options.config ? ckgit::parseDocsConfig(readWholeFile(*options.config)) : ckgit::readDocsConfig(root);
    const bool several = !config.sites.empty();
    if (several && options.source) {
      std::cerr << "ckdocs: --source does not apply to a configuration with sites; set source in each site's own configuration\n";
      return kUsage;
    }
    if (!several && !options.ref_trees.empty()) {
      std::cerr << "ckdocs: --ref-tree only applies to a configuration with sites\n";
      return kUsage;
    }
    if (options.source) config.source = options.source->generic_string();
    if (options.site_url) config.url = *options.site_url;
    config.drafts = options.drafts;

    std::vector<std::string> problems;
    std::optional<ckgit::DocsSiteModel> model;
    std::optional<ckgit::DocsPortalModel> portal;
    watch.files = {config_path};
    watch.trees.clear();
    // `git add` makes a file publishable without touching it.
    const auto watchIndex = [&](const ckgit::DocsTree& files) {
      for (const auto& file : files.watchedFiles()) watch.files.push_back(file);
    };
    if (several) {
      ckgit::DocsPortalOptions portal_options;
      portal_options.ref_trees = ref_trees;
      portal_options.drafts = options.drafts;
      portal = ckgit::loadDocsPortal(root, config, portal_options, &problems);
      watch.trees.push_back(root);  // every site's tree and configuration lives below it
      for (const auto& [ref, directory] : ref_trees) watch.trees.push_back(directory);
      watchIndex(*portal->files);
    } else {
      model = ckgit::loadDocsSite(root, config, &problems);
      watchIndex(*model->files);
      watch.trees.push_back(model->source.empty() ? root : root / model->source);
      for (const auto& locale : config.locales) {
        if (!locale.source.empty()) watch.trees.push_back(root / locale.source);
      }
      for (const auto& page : model->pages) watch.files.push_back(root / page.source);
      for (const auto& translation : model->translations) {
        for (const auto& page : translation.pages) watch.files.push_back(root / page.source);
      }
    }

    ckgit::DocsBuildReport report;
    const auto started = std::chrono::steady_clock::now();
    if (portal) {
      ckgit::buildDocsPortal(*portal, target, build_options, &report);
    } else {
      ckgit::buildDocsSite(*model, target, build_options, &report);
    }
    for (const auto& input : report.inputs) watch.files.push_back(input);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    // Extracted ref trees are only read while building; serve must not keep them.
    const std::size_t sites = portal ? portal->sites.size() : 0;
    portal.reset();
    for (const auto& broken : report.broken_links) problems.push_back(broken);
    for (const auto& broken : report.broken_anchors) problems.push_back(broken);
    for (const auto& warning : report.warnings) problems.push_back(warning);

    if (!problems.empty() && strict) {
      for (const auto& problem : problems) std::cerr << "ckdocs: " << problem << "\n";
      std::cerr << "ckdocs: " << problems.size() << " warning(s) failed under --strict\n";
      return kFailed;
    }
    if (!options.quiet) {
      for (const auto& note : report.notes) std::cout << "note: " << note << "\n";
      for (const auto& problem : problems) std::cout << "warning: " << problem << "\n";
      const std::string in_sites = sites > 0 ? " in " + std::to_string(sites) + " site(s)" : std::string();
      if (command == Command::kCheck) {
        std::cout << "Checked " << report.pages_written << " page(s)" << in_sites << ": nothing to report.\n";
      } else {
        std::cout << (rebuilding ? "Rebuilt " : "Built ") << report.pages_written << " page(s)" << in_sites << ", "
                  << report.assets_copied + report.assets_generated << " asset(s), ";
        if (report.redirects_written > 0) std::cout << report.redirects_written << " redirect(s), ";
        std::cout << report.bytes_written << " byte(s) to " << target.string();
        if (rebuilding) std::cout << " in " << elapsed << " ms";
        std::cout << ".\n";
        if (!report.kept.empty() && !rebuilding) {
          constexpr std::size_t kNamed = 8;
          std::cout << "Kept what ckdocs did not write there: ";
          for (std::size_t at = 0; at < report.kept.size() && at < kNamed; ++at) std::cout << (at ? ", " : "") << report.kept[at];
          if (report.kept.size() > kNamed) std::cout << " and " << report.kept.size() - kNamed << " more";
          std::cout << ".\n";
        }
      }
      std::cout << std::flush;
    }
    return problems.empty() ? kOk : kWarnings;
  };

  const int status = buildOnce(false);
  if (command != Command::kServe) return status;
  if (status == kUsage || status == kFailed) return status;
  std::function<std::string()> rebuild;
  if (!options.no_watch) {
    rebuild = [&]() -> std::string {
      // A failed rebuild keeps serving the last good site and says why --
      // here and over every open page.
      try {
        const int rebuilt = buildOnce(true);
        if (rebuilt == kFailed || rebuilt == kUsage) return "the rebuild failed; see the terminal running ckdocs serve";
        return {};
      } catch (const std::exception& failure) {
        std::string text = failure.what();
        if (text.starts_with("ckdocs: ")) text.erase(0, 8);
        std::cerr << "ckdocs: " << text << "; still serving the last build\n";
        return text;
      }
    };
  }
  ckdocs::serve(target, options.port.value_or(kDefaultServePort), rebuild, watch, stopped);
  return kOk;
}

}  // namespace

int ckdocsMain(int argc, char* argv[]) {
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--help" || argument == "-h" || (index == 1 && argument == "help")) {
      usage(std::cout);
      return kOk;
    }
    if (argument == "--version") {
      std::cout << ckgit::versionLine("ckdocs");
      return kOk;
    }
  }
  if (argc < 2) {
    usage(std::cerr);
    return kUsage;
  }
  const std::string command = argv[1];
  if (command != "build" && command != "check" && command != "serve") {
    std::cerr << "ckdocs: unknown command '" << command << "'\n";
    usage(std::cerr);
    return kUsage;
  }
  try {
    return run(command, argc, argv);
  } catch (const std::exception& error) {
    if (stopped()) {
      std::cerr << "ckdocs: stopped; the output is as it was before\n";
      return 128 + static_cast<int>(g_stop_signal);
    }
    // Library errors carry the "ckdocs: " prefix already.
    const std::string_view text = error.what();
    std::cerr << (text.starts_with("ckdocs: ") ? "" : "ckdocs: ") << text << "\n";
    return kFailed;
  }
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  try {
    std::vector<std::string> values;
    for (int i = 0; i < argc; ++i) values.push_back(ckgit::wideToUtf8(argv[i]));
    std::vector<char*> arguments;
    for (auto& value : values) arguments.push_back(value.data());
    arguments.push_back(nullptr);
    return ckdocsMain(argc, arguments.data());
  } catch (const std::exception& error) {
    std::cerr << "ckdocs: " << error.what() << '\n';
    return 1;
  }
}
#else
int main(int argc, char** argv) { return ckdocsMain(argc, argv); }
#endif
