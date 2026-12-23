// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_store.hpp"
#include "ckgit/ci_workflow.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("ci workflow: " + message);
}

bool rejected(const std::string& text) {
  try {
    ckgit::parseCiWorkflow(text);
    return false;
  } catch (const std::exception&) {
    return true;
  }
}

void testAutoCancelPolicy() {
  const std::string base = "version: 1\njobs:\n  - name: build\n    steps:\n      - run: true\n";
  require(ckgit::parseCiWorkflow(base).auto_cancel, "auto cancellation defaults on");
  require(ckgit::parseCiWorkflow(base + "auto_cancel: true\n").auto_cancel, "explicit true");
  require(!ckgit::parseCiWorkflow(base + "auto_cancel: false\n").auto_cancel, "existing YAML can opt out");
  for (const auto& value : {"yes", "0", "[]", "{}", "", "null"})
    require(rejected(base + "auto_cancel: " + value + "\n"), "invalid policy rejected");
  require(rejected(base + "auto_cancel: true\nauto_cancel: false\n"), "duplicate policy rejected");
}

void testDistributedWorkflow() {
  const std::string text =
      "version: 2\njobs:\n"
      "  - name: publish\n    runs_on: linux\n    needs: [linux, windows]\n    steps:\n      - run: [publish]\n"
      "  - name: linux\n    runs_on: linux\n    steps:\n      - run: make\n        shell: sh\n"
      "  - name: windows\n    runs_on: [windows, x64, windows]\n"
      "    steps:\n      - run: cmake --build build\n        shell: powershell\n";
  const auto workflow = ckgit::parseCiWorkflow(text);
  require(workflow.version == 2, "distributed version");
  require(workflow.jobs[0].needs == std::vector<std::string>{"linux", "windows"}, "forward dependencies");
  require(workflow.jobs[1].runs_on == std::vector<std::string>{"linux"}, "explicit Linux runner labels");
  require(workflow.jobs[2].runs_on == std::vector<std::string>{"windows", "x64"}, "explicit Windows labels are deduplicated");
  require(workflow.jobs[2].steps[0].shell == "powershell", "explicit Windows shell");
  const auto single = [](const std::string& extra, const std::string& step) {
    return std::string("version: 2\njobs:\n  - name: build\n") +
        (extra.find("runs_on:") == std::string::npos ? "    runs_on: linux\n" : "") +
        extra + "    steps:\n      - " + step + "\n";
  };
  const auto label_error = [](const std::string& yaml, const std::string& message) {
    try { (void)ckgit::parseCiWorkflow(yaml); }
    catch (const std::exception& error) { return std::string(error.what()).find(message) != std::string::npos; }
    return false;
  };
  require(label_error("version: 2\njobs:\n  - name: build\n    steps:\n      - run: [make]\n",
                      "requires non-empty runs_on"), "v2 rejects missing job labels with a useful error");
  require(label_error(single("    runs_on: []\n", "run: [make]"), "requires non-empty runs_on"),
          "an explicit empty label list cannot request an arbitrary runner");
  require(label_error("runs_on: linux\n" + single("", "run: [make]"), "not at workflow level"),
          "v2 rejects ambiguous workflow-level routing");
  require(rejected(single("    needs: [missing]\n", "run: make")), "unknown dependency");
  require(rejected(single("    needs: [build]\n", "run: make")), "self dependency");
  require(rejected(single("    needs: [other, other]\n", "run: make")), "duplicate dependency");
  require(rejected(single("    needs: build\n", "run: make")), "needs must be a list");
  require(rejected(single("    runs_on: Windows\n", "run: make")), "invalid job runner label");
  require(rejected(single("", "run: [make]\n        shell: sh")), "argv cannot select shell");
  require(rejected(single("", "run: make\n        shell: cmd")), "unsupported shell rejected");
  const auto shells = ckgit::parseCiWorkflow(single("    shell: pwsh\n",
      "run: build\n      - script: test\n      - run: [compiler, input.cpp]\n"
      "      - run: legacy\n        shell: powershell"));
  require(shells.jobs[0].steps[0].shell == "pwsh" && shells.jobs[0].steps[1].shell == "pwsh",
          "job shell applies to both scalar run and script steps");
  require(shells.jobs[0].steps[2].shell.empty() && !shells.jobs[0].steps[2].usesShell(),
          "job shell does not change exact argv execution");
  require(shells.jobs[0].steps[3].shell == "powershell", "explicit step shell overrides job shell");
  require(rejected(single("    shell: cmd\n", "run: build")), "unsupported job shell rejected");
  require(rejected(single("    shell: [pwsh]\n", "run: build")), "job shell must be scalar");
  require(rejected("version: 2\njobs:\n"
                   "  - name: a\n    runs_on: linux\n    needs: [b]\n    steps:\n      - run: a\n"
                   "  - name: b\n    runs_on: linux\n    needs: [c]\n    steps:\n      - run: b\n"
                   "  - name: c\n    runs_on: linux\n    needs: [a]\n    steps:\n      - run: c\n"), "dependency cycle");
  for (const auto& extra : {"runs_on: windows", "needs: []", "shell: pwsh"})
    require(rejected("version: 1\njobs:\n  - name: build\n    " + std::string(extra) +
                     "\n    steps:\n      - run: make\n"), "v1 rejects job scheduling keys");
  require(rejected("version: 1\njobs:\n  - name: build\n    steps:\n      - run: make\n        shell: sh\n"),
          "v1 rejects explicit shell");
}

void testValidWorkflow() {
  const std::string text =
      "version: 1\n"
      "on: { branches: [main, release] }\n"
      "env: { BUILD_ROOT: /tmp/ck, CC: clang }\n"
      "jobs:\n"
      "  - name: build\n"
      "    env: { PROFILE: release }\n"
      "    steps:\n"
      "      - run: [make, all]\n"
      "      - name: tests\n"
      "        run: make check\n"
      "      - script: |\n"
      "          make docs\n"
      "          echo done\n"
      "  - name: lint\n"
      "    steps:\n"
      "      - run: [make, lint]\n";
  const ckgit::CiWorkflow workflow = ckgit::parseCiWorkflow(text);
  require(workflow.version == 1, "version parsed");
  require(workflow.branches.size() == 2 && workflow.branches[0] == "main" && workflow.branches[1] == "release",
          "branches parsed");
  require(workflow.env.size() == 2 && workflow.env[0].first == "BUILD_ROOT" &&
              workflow.env[0].second == "/tmp/ck" && workflow.env[1].first == "CC",
          "top-level env parsed in order");
  require(workflow.jobs.size() == 2, "two jobs");

  const ckgit::CiJob& build = workflow.jobs[0];
  require(build.name == "build", "job name");
  require(build.env.size() == 1 && build.env[0].first == "PROFILE" && build.env[0].second == "release",
          "per-job env");
  require(build.steps.size() == 3, "three steps");

  require(!build.steps[0].usesShell() && build.steps[0].argv.size() == 2 &&
              build.steps[0].argv[0] == "make" && build.steps[0].argv[1] == "all",
          "argv step is exec form");
  require(build.steps[1].name == "tests" && build.steps[1].usesShell() &&
              build.steps[1].script == "make check",
          "scalar run is a shell command");
  require(build.steps[2].usesShell() && build.steps[2].script == "make docs\necho done\n",
          "block script preserved with trailing newline");

  require(workflow.jobs[1].name == "lint" && workflow.jobs[1].steps.size() == 1, "second job");
}

void testBlockStyleAndComments() {
  const std::string text =
      "# a leading comment\n"
      "version: 1   # trailing comment\n"
      "on:\n"
      "  branches:\n"
      "    - main\n"
      "jobs:\n"
      "  - name: only\n"
      "    steps:\n"
      "      - run: [echo, hi]  # inline note\n";
  const ckgit::CiWorkflow workflow = ckgit::parseCiWorkflow(text);
  require(workflow.branches.size() == 1 && workflow.branches[0] == "main", "block branches list");
  require(workflow.jobs.size() == 1 && workflow.jobs[0].steps.size() == 1, "block job");
  require(workflow.jobs[0].steps[0].argv.size() == 2 && workflow.jobs[0].steps[0].argv[1] == "hi",
          "trailing comment stripped from a flow list");
}

// A script reaches its shell as it is written: what starts with `#` in it is
// the script's, be it a shebang, a comment, or a line of a here-document.
void testScriptText() {
  const auto script = [](const std::string& text) {
    return ckgit::parseCiWorkflow("version: 1\njobs:\n  - name: s\n    steps:\n      - script: " + text).jobs.at(0).steps.at(0).script;
  };
  require(script("|\n"
                 "          #!/bin/sh\n"
                 "          # a program\n"
                 "          cat > a.c <<'EOF'\n"
                 "          #include <stdio.h>\n"
                 "\n"
                 "            #define A 1\n"
                 "          EOF\n"
                 "          printf 'all:\\n' > Makefile; cat >> Makefile <<'EOF'\n"
                 "          \tcc a.c\n"
                 "          EOF\n"
                 "  # a comment of the workflow\n"
                 "  - name: t\n    steps:\n      - run: [make]\n") ==
              "#!/bin/sh\n# a program\ncat > a.c <<'EOF'\n#include <stdio.h>\n\n  #define A 1\nEOF\n"
              "printf 'all:\\n' > Makefile; cat >> Makefile <<'EOF'\n\tcc a.c\nEOF\n",
          "a block script keeps every line");
  require(script("|2-\n            indented\n          less\n") == "  indented\nless", "an indentation number counts from the key");
  std::string message;
  try {
    (void)script("|\n          # one\n          two\n        env: {}\n");
  } catch (const std::exception& error) {
    message = error.what();
  }
  require(message.find("unknown key 'env' (line 8)") != std::string::npos, "an error after a script names its own line: " + message);
}

void testQuoting() {
  const std::string text =
      "version: 1\n"
      "env: { GREETING: \"a # b\", LITERAL: 'it''s' }\n"
      "jobs:\n"
      "  - name: q\n"
      "    steps:\n"
      "      - run: \"echo hi\"\n";
  const ckgit::CiWorkflow workflow = ckgit::parseCiWorkflow(text);
  require(workflow.env.size() == 2 && workflow.env[0].second == "a # b", "double quotes keep the hash");
  require(workflow.env[1].second == "it's", "single-quote doubling");
  require(workflow.jobs[0].steps[0].usesShell() && workflow.jobs[0].steps[0].script == "echo hi",
          "quoted scalar run");
}

void testRejections() {
  require(rejected(""), "empty file");
  require(rejected("jobs:\n  - name: a\n    steps:\n      - run: [x]\n"), "missing version");
  require(rejected("version: 3\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"), "wrong version");
  require(rejected("version: 2\njobs:\n  - name: mac\n    runs_on: [macos-vm, arm64]\n"
                   "    toolchain: { profile: orthomap, lock_sha256: abc }\n    steps:\n      - run: [x]\n"),
          "unimplemented toolchain approval cannot be silently ignored");
  require(rejected("version: 2\ndependencies: [OpenMVS]\njobs:\n  - name: mac\n"
                   "    runs_on: [macos-vm, arm64]\n    steps:\n      - run: [x]\n"),
          "unimplemented dependency requests cannot be silently ignored");
  require(rejected("version: 1\n"), "missing jobs");
  require(rejected("version: 1\njobs: []\n"), "empty jobs");
  require(rejected("version: 1\njobs:\n  - steps:\n      - run: [x]\n"), "job without a name");
  require(rejected("version: 1\njobs:\n  - name: a\n"), "job without steps");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps: []\n"), "empty steps");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps:\n      - name: only\n"),
          "step with neither run nor script");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps:\n      - run: make\n        script: |\n          x\n"),
          "step with both run and script");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps:\n      - run: []\n"), "empty argv list");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n  - name: a\n    steps:\n      - run: [y]\n"),
          "duplicate job name");
  require(rejected("version: 1\nversion: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"),
          "duplicate top-level key");
  require(rejected("version: 1\nsurprise: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"),
          "unknown top-level key");
  require(rejected("version: 1\nenv: { 1bad: x }\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"),
          "invalid env name");
  require(rejected("version: 1\non: { branches: ['bad branch'] }\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"),
          "invalid branch name");
  require(rejected("version: 1\njobs:\n\t- name: a\n    steps:\n      - run: [x]\n"), "tab indentation");
  require(ckgit::parseCiWorkflow("version: 1\r\njobs:\r\n  - name: a\r\n    steps:\r\n      - run: [x]\r\n").jobs.size() == 1,
          "Windows CRLF workflow is accepted");
  require(rejected(std::string("version: 1\nenv: { X: \"") + std::string(3, static_cast<char>(0xff)) + "\" }\n"),
          "invalid utf-8");
}

void testBounds() {
  bool threw_length = false;
  try {
    ckgit::parseCiWorkflow(std::string(ckgit::kMaximumCiWorkflowBytes + 1, 'x'));
  } catch (const std::length_error&) {
    threw_length = true;
  } catch (const std::exception&) {
  }
  require(threw_length, "oversize file throws length_error");

  std::string many = "version: 1\njobs:\n";
  for (std::size_t index = 0; index <= ckgit::kMaximumCiJobs; ++index) {
    many += "  - name: j" + std::to_string(index) + "\n    steps:\n      - run: [x]\n";
  }
  require(rejected(many), "too many jobs");
}

void testArtifacts() {
  const std::string text =
      "version: 1\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [make, all]\n"
      "    artifacts:\n"
      "      name: linux\n"
      "      paths: [dist/, build/app.bin]\n"
      "      retention_days: 14\n"
      "  - name: nokeep\n"
      "    steps:\n"
      "      - run: [true]\n";
  const ckgit::CiWorkflow workflow = ckgit::parseCiWorkflow(text);
  require(workflow.jobs.size() == 2, "two jobs");
  require(workflow.jobs[0].artifact.has_value(), "first job declares an artifact");
  const ckgit::CiArtifact& artifact = *workflow.jobs[0].artifact;
  require(artifact.name == "linux", "artifact name parsed");
  require(artifact.paths.size() == 2 && artifact.paths[0] == "dist/" && artifact.paths[1] == "build/app.bin",
          "artifact paths parsed in order");
  require(artifact.retention_days == 14, "retention_days parsed");
  require(!workflow.jobs[1].artifact.has_value(), "a job without artifacts has none");

  // The artifact name defaults to the job name when omitted.
  const ckgit::CiWorkflow defaulted = ckgit::parseCiWorkflow(
      "version: 1\njobs:\n  - name: pack\n    steps:\n      - run: [true]\n    artifacts:\n      paths: [out]\n");
  require(defaulted.jobs[0].artifact.has_value() && defaulted.jobs[0].artifact->name == "pack",
          "artifact name defaults to the job name");

  // Unsafe paths and bad shapes are rejected.
  const std::string base = "version: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n    artifacts:\n";
  require(rejected(base + "      paths: ['../escape']\n"), "parent traversal path");
  require(rejected(base + "      paths: ['/etc/passwd']\n"), "absolute path");
  require(rejected(base + "      paths: []\n"), "empty paths list");
  require(rejected(base + "      name: bad name\n      paths: [out]\n"), "invalid artifact name");
  require(rejected(base + "      paths: [out]\n      retention_days: 0\n"), "zero retention");
  require(rejected(base + "      paths: [out]\n      surprise: 1\n"), "unknown artifact key");
  require(rejected(base + "      retention_days: 3\n"), "artifacts without paths");

  // "release" is reserved: it would collide with the tag build's own
  // release.ini record written beside each asset's sidecar (D1/WP1).
  require(rejected(base + "      name: release\n      paths: [out]\n"), "explicit artifact name 'release' rejected");
  require(rejected(
              "version: 1\njobs:\n  - name: release\n    steps:\n      - run: [x]\n    artifacts:\n      paths: "
              "[out]\n"),
          "artifact name defaulted from a job named 'release' is also rejected");
  // Any other name, including one that merely contains "release", is fine.
  const ckgit::CiWorkflow renamed =
      ckgit::parseCiWorkflow(base + "      name: packages\n      paths: [out]\n");
  require(renamed.jobs[0].artifact->name == "packages", "a non-reserved artifact name parses");
  const ckgit::CiWorkflow substring =
      ckgit::parseCiWorkflow(base + "      name: release-notes\n      paths: [out]\n");
  require(substring.jobs[0].artifact->name == "release-notes",
          "a name merely containing 'release' is not reserved");
}

void testTagTriggers() {
  const ckgit::CiWorkflow none =
      ckgit::parseCiWorkflow("version: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n");
  require(none.triggers_default_branch, "no on: triggers the default branch");
  require(none.branches.empty(), "no on: lists no explicit branches");
  require(none.tags.size() == 1 && none.tags[0] == "*", "no on: releases on any tag");

  const ckgit::CiWorkflow tags = ckgit::parseCiWorkflow(
      "version: 1\non: { tags: [v*, release-1] }\njobs:\n  - name: a\n    steps:\n      - run: [x]\n");
  require(!tags.triggers_default_branch, "an explicit on: does not add the default branch");
  require(tags.branches.empty(), "tags-only lists no branches");
  require(tags.tags.size() == 2 && tags.tags[0] == "v*" && tags.tags[1] == "release-1", "tag patterns parse");

  const ckgit::CiWorkflow branch = ckgit::parseCiWorkflow(
      "version: 1\non: { branches: [main] }\njobs:\n  - name: a\n    steps:\n      - run: [x]\n");
  require(branch.branches.size() == 1 && branch.tags.empty() && !branch.triggers_default_branch,
          "branches-only triggers no tags");

  require(rejected("version: 1\non: { tags: ['bad tag'] }\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"),
          "an invalid tag pattern is rejected");
}

void testPagesWorkflow() {
  const ckgit::CiWorkflow with = ckgit::parseCiWorkflow(
      "version: 1\npages: { path: public }\njobs:\n  - name: a\n    steps:\n      - run: [x]\n");
  require(with.pages_path.has_value() && *with.pages_path == "public", "pages path parses");
  const ckgit::CiWorkflow without =
      ckgit::parseCiWorkflow("version: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n");
  require(!without.pages_path.has_value(), "no pages by default");
  const std::string base = "version: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n";
  require(rejected("version: 1\npages: { path: '../x' }\n" + base.substr(11)), "unsafe pages path rejected");
  require(rejected("version: 1\npages: { path: /abs }\n" + base.substr(11)), "absolute pages path rejected");
  require(rejected("version: 1\npages: { path: public, extra: 1 }\n" + base.substr(11)), "unknown pages key rejected");
  require(rejected("version: 1\npages: {}\n" + base.substr(11)), "pages without a path rejected");
}

void testDistributedOutputs() {
  const std::string jobs =
      "jobs:\n  - name: linux\n    runs_on: linux\n    steps:\n      - run: [make]\n"
      "    artifacts: {name: linux-package, paths: [out]}\n"
      "  - name: windows\n    runs_on: windows\n    steps:\n      - run: [cmake, --build, build]\n"
      "    artifacts: {name: windows-package, paths: [out]}\n";
  const auto workflow = ckgit::parseCiWorkflow("version: 2\npages: {path: public, job: linux}\n" + jobs);
  require(ckgit::selectCiWorkflowJob(workflow, "linux").pages_path == "public", "Pages producer retains site output");
  require(!ckgit::selectCiWorkflowJob(workflow, "windows").pages_path, "other jobs cannot publish the Pages site");
  require(rejected("version: 2\npages: {path: public}\n" + jobs), "distributed Pages requires an owner");
  require(rejected("version: 2\npages: {path: public, job: absent}\n" + jobs), "unknown Pages owner rejected");
  require(rejected("version: 1\npages: {path: public, job: linux}\n" + jobs), "v1 schema remains unchanged");
  auto collision = jobs;
  collision.replace(collision.find("windows-package"), std::string("windows-package").size(), "linux-package");
  require(rejected("version: 2\n" + collision), "two platforms cannot overwrite the same artifact name");
}

void testSisters() {
  const std::string base = "\njobs:\n  - name: a\n    steps:\n      - run: [x]\n";
  // A flow list of bare project names.
  const ckgit::CiWorkflow flow = ckgit::parseCiWorkflow("version: 1\nsisters: [ckmath, cgrapher]" + base);
  require(flow.sisters.size() == 2, "two sisters parse");
  require(flow.sisters[0].name == "ckmath" && flow.sisters[0].ref.empty(), "a bare sister has no ref");
  require(flow.sisters[1].name == "cgrapher", "second sister name");
  // A block list mixing a bare name and a pinned { name, ref } mapping.
  const ckgit::CiWorkflow pinned = ckgit::parseCiWorkflow(
      "version: 1\n"
      "sisters:\n"
      "  - ckmath\n"
      "  - name: cgrapher\n"
      "    ref: v1.2.0\n" +
      base);
  require(pinned.sisters.size() == 2, "mixed sisters parse");
  require(pinned.sisters[0].name == "ckmath" && pinned.sisters[0].ref.empty(), "unpinned sister");
  require(pinned.sisters[1].name == "cgrapher" && pinned.sisters[1].ref == "v1.2.0", "pinned sister ref");
  // A commit hash and a branch name are both accepted refs.
  const ckgit::CiWorkflow refs = ckgit::parseCiWorkflow(
      "version: 1\n"
      "sisters:\n"
      "  - name: ckmath\n"
      "    ref: 0123abcd\n"
      "  - name: cgrapher\n"
      "    ref: feature/x\n" +
      base);
  require(refs.sisters[0].ref == "0123abcd" && refs.sisters[1].ref == "feature/x", "hash and branch refs");
  require(ckgit::parseCiWorkflow("version: 1" + base).sisters.empty(), "no sisters by default");
  require(rejected("version: 1\nsisters: [ '../evil' ]" + base), "unsafe sister name rejected");
  require(rejected("version: 1\nsisters: [ ckmath, ckmath ]" + base), "duplicate sister rejected");
  require(rejected("version: 1\nsisters:\n  - ref: v1\n" + base), "sister without a name rejected");
  require(rejected("version: 1\nsisters:\n  - name: ckmath\n    bogus: 1\n" + base), "unknown sister key rejected");
  require(rejected("version: 1\nsisters:\n  - name: ckmath\n    ref: '-x'\n" + base), "option-like ref rejected");
  require(rejected("version: 1\nsisters:\n  - name: ckmath\n    ref: 'a..b'\n" + base), "range ref rejected");
}

// R2a: how much history a checkout and each sister carry.
void testCheckoutOptions() {
  const std::string base = "\njobs:\n  - name: a\n    steps:\n      - run: [x]\n";
  const ckgit::CiWorkflow plain = ckgit::parseCiWorkflow("version: 1" + base);
  require(plain.checkout.depth == 1 && plain.checkout.since.empty() && !plain.checkout.tags &&
              !plain.checkout.archive,
          "the default checkout is a depth-1 Git clone without tags");
  const ckgit::CiWorkflow deep =
      ckgit::parseCiWorkflow("version: 1\ncheckout:\n  depth: 50\n  tags: true\n" + base);
  require(deep.checkout.depth == 50 && deep.checkout.tags, "depth and tags parse");
  require(ckgit::parseCiWorkflow("version: 1\ncheckout: { depth: 0 }" + base).checkout.depth == 0,
          "depth 0 asks for the full history");
  const ckgit::CiWorkflow since = ckgit::parseCiWorkflow("version: 1\ncheckout: { since: 2026-01-31 }" + base);
  require(since.checkout.since == "2026-01-31", "since parses");
  require(ckgit::parseCiWorkflow("version: 1\ncheckout: { mode: archive }" + base).checkout.archive,
          "archive mode parses");
  const ckgit::CiWorkflow sister = ckgit::parseCiWorkflow(
      "version: 1\nsisters:\n  - libx\n  - name: liby\n    ref: v1\n    depth: 200\n    tags: true\n" + base);
  require(sister.sisters[0].checkout.depth == 1, "a bare sister is a depth-1 clone");
  require(sister.sisters[1].checkout.depth == 200 && sister.sisters[1].checkout.tags && sister.sisters[1].ref == "v1",
          "a sister can ask for more history of its commit");
  require(rejected("version: 1\ncheckout: { depth: 5, since: 2026-01-01 }" + base), "depth and since together rejected");
  require(rejected("version: 1\ncheckout: { depth: -1 }" + base), "negative depth rejected");
  require(rejected("version: 1\ncheckout: { depth: 100001 }" + base), "depth over the bound rejected");
  require(rejected("version: 1\ncheckout: { since: yesterday }" + base), "non-date since rejected");
  require(rejected("version: 1\ncheckout: { since: 2026-13-01 }" + base), "impossible month rejected");
  require(rejected("version: 1\ncheckout: { tags: yes }" + base), "non-boolean tags rejected");
  require(rejected("version: 1\ncheckout: { mode: svn }" + base), "unknown mode rejected");
  require(rejected("version: 1\ncheckout: { submodules: true }" + base), "unknown checkout key rejected");
  require(rejected("version: 1\nsisters:\n  - name: liby\n    mode: archive\n" + base),
          "a sister has no archive mode");
}

// runs_on: one label or a list, validated, sorted and deduplicated.
void testRunsOn() {
  const std::string base = "\njobs:\n  - name: a\n    steps:\n      - run: [x]\n";
  require(ckgit::parseCiWorkflow("version: 1" + base).runs_on.empty(), "no runs_on: any runner");
  require(ckgit::parseCiWorkflow("version: 1\nruns_on: macos" + base).runs_on == std::vector<std::string>{"macos"},
          "a single label");
  require(ckgit::parseCiWorkflow("version: 1\nruns_on: [x86_64, macos, macos]" + base).runs_on ==
              std::vector<std::string>{"macos", "x86_64"},
          "a list is sorted and deduplicated");
  require(rejected("version: 1\nruns_on: MacOS" + base), "uppercase rejected");
  require(rejected("version: 1\nruns_on: [a b]" + base), "a space rejected");
  require(rejected("version: 1\nruns_on: { os: mac }" + base), "a mapping rejected");
  require(rejected("version: 1\nruns_on: " + std::string(33, 'a') + base), "an overlong label rejected");
  std::string many = "version: 1\nruns_on: [";
  for (int i = 0; i < 17; ++i) many += (i ? ", l" : "l") + std::to_string(i);
  require(rejected(many + "]" + base), "more than 16 labels rejected");
}

void testCaches() {
  const std::string base = "\njobs:\n  - name: a\n    steps:\n      - run: [x]\n";
  // A flow list of bare cache names.
  const ckgit::CiWorkflow flow = ckgit::parseCiWorkflow("version: 1\ncache: [ccache, pip]" + base);
  require(flow.caches.size() == 2, "two caches parse");
  require(flow.caches[0].name == "ccache" && flow.caches[0].env.empty(), "a bare cache binds no env");
  // A block list mixing a bare name and a { name, env } mapping.
  const ckgit::CiWorkflow bound = ckgit::parseCiWorkflow(
      "version: 1\n"
      "cache:\n"
      "  - ccache\n"
      "  - name: pip\n"
      "    env: [PIP_CACHE_DIR, XDG_CACHE_HOME]\n" +
      base);
  require(bound.caches.size() == 2, "mixed caches parse");
  require(bound.caches[1].name == "pip" && bound.caches[1].env.size() == 2, "cache env bindings parse");
  require(bound.caches[1].env[0] == "PIP_CACHE_DIR", "first bound variable");
  require(ckgit::parseCiWorkflow("version: 1" + base).caches.empty(), "no caches by default");
  require(rejected("version: 1\ncache: [ '../bad' ]" + base), "unsafe cache name rejected");
  require(rejected("version: 1\ncache: [ '.' ]" + base), "dot cache name rejected");
  require(rejected("version: 1\ncache: [ '..' ]" + base), "dot-dot cache name rejected");
  require(rejected("version: 1\ncache: [ '.hidden' ]" + base), "leading-dot cache name rejected");
  require(rejected("version: 1\njobs:\n  - name: '..'\n    steps:\n      - run: [x]\n"),
          "dot-dot job name rejected");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps:\n      - run: [x]\n"
                   "    artifacts:\n      name: '..'\n      paths: [dist]\n"),
          "dot-dot artifact name rejected");
  require(!ckgit::isValidCiArtifactName(".") && !ckgit::isValidCiArtifactName("..") &&
              !ckgit::isValidCiArtifactName(".hidden"),
          "isValidCiArtifactName rejects dot and leading-dot names");
  require(rejected("version: 1\ncache: [ ccache, ccache ]" + base), "duplicate cache rejected");
  require(rejected("version: 1\ncache:\n  - name: x\n    env: [ '1bad' ]\n" + base), "invalid env name rejected");
  require(rejected("version: 1\ncache:\n  - env: [X]\n" + base), "cache without a name rejected");
  require(rejected("version: 1\ncache:\n  - name: x\n    bogus: 1\n" + base), "unknown cache key rejected");
}

// The workflow and runtime references document bounds and exported variables
// by hand; this only catches those documents
// silently falling out of sync with the source, not that its prose is
// correct. Skips when CKGIT_SOURCE_ROOT (set by the Makefile) is unset, so
// this test is a no-op for anyone invoking the binary directly outside make.
void testReferenceDocMatchesConstants() {
  const char* source_root = std::getenv("CKGIT_SOURCE_ROOT");
  if (source_root == nullptr || *source_root == '\0') return;
  const auto read_doc = [&](const char* relative_path) {
    const auto path = std::filesystem::path(source_root) / relative_path;
    std::ifstream file(path);
    require(static_cast<bool>(file), "could not open " + path.string());
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
  };
  const auto doc = read_doc("docs/operations/06-ci-yml-reference.md");
  const auto runtime = read_doc("docs/reference/ci-runtime.md");

  for (const char* bound : {"65536", "4096", "64", "128", "16384", "1024", "16", "8", "3650", "100000"}) {
    require(doc.find(bound) != std::string::npos,
            "reference doc is missing bound value " + std::string(bound));
  }
  for (const char* variable :
       {"PATH", "HOME", "TMPDIR", "LANG", "LC_ALL", "CI", "CKGIT_CI", "CKGIT_COMMIT", "CKGIT_REF",
        "CKGIT_BRANCH", "CKGIT_TAG", "CKGIT_SISTER", "CKGIT_CACHE"}) {
    require(runtime.find(variable) != std::string::npos,
            "reference doc is missing exported variable " + std::string(variable));
  }
}

void testFeat07TriggersAndSchedule() {
  require(ckgit::ciPatternMatches("release/1.0", "release/*"), "glob matches slash suffix");
  require(ckgit::ciPatternMatches("release/1.0/rc1", "release/*"), "glob matches nested suffix");
  require(!ckgit::ciPatternMatches("main", "release/*"), "glob does not match unrelated branch");
  require(ckgit::ciPatternMatches("v1.2.3", "v*.3"), "glob matches middle star");

  const auto wf = ckgit::parseCiWorkflow(
      "version: 1\n"
      "on:\n"
      "  branches: [main, 'release/*']\n"
      "  workflow_dispatch: true\n"
      "  schedule:\n"
      "    - cron: '15 3 * * 1-5'\n"
      "    - '0 */6 * * *'\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  require(wf.workflow_dispatch, "workflow_dispatch parsed as true");
  require(wf.branches.size() == 2 && wf.branches[1] == "release/*", "branch glob preserved");
  require(wf.schedules.size() == 2 && wf.schedules[0] == "15 3 * * 1-5" && wf.schedules[1] == "0 */6 * * *",
          "schedule cron entries parsed");

  const auto disabled_dispatch = ckgit::parseCiWorkflow(
      "version: 1\n"
      "on:\n"
      "  branches: [main]\n"
      "  workflow_dispatch: false\n"
      "jobs:\n"
      "  - name: build\n"
      "    steps:\n"
      "      - run: [true]\n");
  require(!disabled_dispatch.workflow_dispatch, "workflow_dispatch can be disabled");

  // 2026-01-05 03:15:00 UTC is Monday (wday=1)
  const std::uint64_t mon_0315 = 1767582900ULL;
  require(ckgit::isValidCiCron("15 3 * * 1-5"), "weekday cron valid");
  require(ckgit::ciCronMatches("15 3 * * 1-5", mon_0315), "weekday cron matches Monday 03:15 UTC");
  require(!ckgit::ciCronMatches("16 3 * * 1-5", mon_0315), "wrong minute does not match");
  require(!ckgit::ciCronMatches("15 3 * * 0", mon_0315), "Sunday does not match Monday");
  // 2026-01-04 00:00:00 UTC is Sunday (wday=0, also 7)
  const std::uint64_t sun_0000 = 1767484800ULL;
  require(ckgit::ciCronMatches("0 0 * * 7", sun_0000), "weekday 7 matches Sunday");
  require(ckgit::ciCronMatches("0 */6 * * *", sun_0000), "step cron matches midnight");
  require(!ckgit::isValidCiCron("60 0 * * *"), "minute 60 rejected");
  require(!ckgit::isValidCiCron("* * * *"), "4-field cron rejected");
  require(rejected("version: 1\non:\n  schedule: ['bad cron']\njobs:\n  - name: a\n    steps:\n      - run: [true]\n"),
          "invalid cron in workflow rejected");
}

void testFeat08MatrixConditionsAndNeedsArtifacts() {
  const auto wf = ckgit::parseCiWorkflow(
      "version: 2\n"
      "jobs:\n"
      "  - name: build\n"
      "    runs_on: [linux]\n"
      "    matrix:\n"
      "      arch: [arm64, x86_64]\n"
      "      mode: [debug, release]\n"
      "    steps:\n"
      "      - run: [echo, build]\n"
      "      - name: diag\n"
      "        when: on_failure\n"
      "        run: [echo, failed]\n"
      "      - name: cleanup\n"
      "        if: always\n"
      "        run: [echo, done]\n"
      "    artifacts:\n"
      "      name: bin\n"
      "      paths: [out]\n"
      "  - name: package\n"
      "    runs_on: [linux]\n"
      "    needs: [build]\n"
      "    needs_artifacts: [build]\n"
      "    steps:\n"
      "      - run: [echo, pack]\n");
  require(wf.jobs.size() == 5, "2x2 matrix expands to 4 build jobs + 1 package job");
  require(wf.jobs[0].name == "build-arm64-debug" && wf.jobs[3].name == "build-x86_64-release",
          "matrix job names expanded deterministically");
  require(wf.jobs[0].steps.size() == 3 &&
              wf.jobs[0].steps[0].condition == ckgit::CiStepCondition::OnSuccess &&
              wf.jobs[0].steps[1].condition == ckgit::CiStepCondition::OnFailure &&
              wf.jobs[0].steps[2].condition == ckgit::CiStepCondition::Always,
          "step conditions parsed");
  require(wf.jobs[0].artifact.has_value() && wf.jobs[0].artifact->name == "bin-arm64-debug",
          "matrix artifact names suffixed to remain unique");
  require(wf.jobs[4].name == "package" && wf.jobs[4].needs.size() == 4 && wf.jobs[4].needs_artifacts.size() == 4,
          "downstream job fans in all expanded matrix jobs in needs and needs_artifacts");

  require(rejected("version: 2\njobs:\n  - name: a\n    runs_on: [linux]\n    steps:\n      - run: [true]\n"
                   "  - name: b\n    runs_on: [linux]\n    needs: [a]\n    needs_artifacts: [a]\n    steps:\n      - run: [true]\n"),
          "needs_artifacts referencing job without artifacts rejected");
  require(rejected("version: 2\njobs:\n  - name: a\n    runs_on: [linux]\n    steps:\n      - run: [true]\n    artifacts:\n      name: out\n      paths: [x]\n"
                   "  - name: b\n    runs_on: [linux]\n    needs_artifacts: [a]\n    steps:\n      - run: [true]\n"),
          "needs_artifacts referencing job not in needs rejected");
  require(rejected("version: 1\njobs:\n  - name: a\n    steps:\n      - when: bogus\n        run: [true]\n"),
          "unknown step condition rejected");
  require(rejected("version: 1\njobs:\n  - name: a\n    dependency_lock: deps.lock\n    steps:\n      - run: [true]\n"),
          "dependency_lock rejected on version 1 workflows (requires version 2)");

  // Single-element matrix still renames the job to <base>-<val> and must fan in to downstream needs.
  const auto single_mat = ckgit::parseCiWorkflow(
      "version: 2\n"
      "jobs:\n"
      "  - name: build\n"
      "    runs_on: [linux]\n"
      "    matrix:\n"
      "      arch: [arm64]\n"
      "    steps:\n"
      "      - run: [true]\n"
      "  - name: pack\n"
      "    runs_on: [linux]\n"
      "    needs: [build]\n"
      "    steps:\n"
      "      - run: [true]\n");
  require(single_mat.jobs.size() == 2 && single_mat.jobs[0].name == "build-arm64" &&
              single_mat.jobs[1].needs == std::vector<std::string>{"build-arm64"},
          "single-element matrix expands downstream needs reference cleanly");
}

// `optional: true` (version 2 only): accepted with a boolean, false by
// default, inherited by matrix variants; a required job may not need an
// optional one, the Pages job may not be optional, and at least one job must
// stay required.
void testOptionalJobs() {
  const std::string build = "  - name: build\n    runs_on: [linux]\n    steps:\n      - run: [make]\n";
  const auto wf = ckgit::parseCiWorkflow(
      "version: 2\njobs:\n" + build +
      "  - name: windows-installers\n    runs_on: [windows, x64]\n    optional: true\n"
      "    steps:\n      - run: [cmake.exe]\n"
      "  - name: lint\n    runs_on: [linux]\n    optional: false\n    steps:\n      - run: [true]\n"
      "  - name: sign\n    runs_on: [windows]\n    optional: true\n    needs: [windows-installers, build]\n"
      "    steps:\n      - run: [true]\n");
  require(wf.jobs.size() == 4 && !wf.jobs[0].optional && wf.jobs[1].optional && !wf.jobs[2].optional &&
              wf.jobs[3].optional,
          "optional parsed per job; absent and false mean required");
  require(wf.jobs[3].needs == std::vector<std::string>{"windows-installers", "build"},
          "an optional job may need optional and required jobs");
  const auto selected = ckgit::selectCiWorkflowJob(wf, "windows-installers");
  require(selected.jobs.size() == 1 && selected.jobs[0].optional, "job selection keeps the optional flag");

  const auto matrix = ckgit::parseCiWorkflow(
      "version: 2\njobs:\n" + build +
      "  - name: extra\n    runs_on: [linux]\n    optional: true\n    matrix:\n      arch: [arm64, x86_64]\n"
      "    steps:\n      - run: [true]\n");
  require(matrix.jobs.size() == 3 && matrix.jobs[1].optional && matrix.jobs[2].optional,
          "matrix variants inherit optional");

  require(rejected("version: 1\njobs:\n  - name: a\n    optional: true\n    steps:\n      - run: [true]\n"),
          "optional is rejected on version 1");
  require(rejected("version: 2\njobs:\n" + build +
                   "  - name: b\n    runs_on: [linux]\n    optional: yes-please\n    steps:\n      - run: [true]\n"),
          "optional must be a boolean");
  bool named = false;
  try {
    ckgit::parseCiWorkflow("version: 2\njobs:\n" + build +
                           "  - name: win\n    runs_on: [windows]\n    optional: true\n    steps:\n      - run: [true]\n"
                           "  - name: publish\n    runs_on: [linux]\n    needs: [build, win]\n    steps:\n      - run: [true]\n");
  } catch (const std::exception& error) {
    named = std::string(error.what()).find("required job 'publish' cannot need optional job 'win'") != std::string::npos;
  }
  require(named, "a required job needing an optional job is rejected with a clear message");
  require(rejected("version: 2\njobs:\n" + build +
                   "  - name: extra\n    runs_on: [linux]\n    optional: true\n    matrix:\n      arch: [a, b]\n"
                   "    steps:\n      - run: [true]\n"
                   "  - name: publish\n    runs_on: [linux]\n    needs: [extra]\n    steps:\n      - run: [true]\n"),
          "a required job needing an optional matrix job is rejected");
  require(rejected("version: 2\njobs:\n" + build +
                   "  - name: site\n    runs_on: [linux]\n    optional: true\n    steps:\n      - run: [true]\n"
                   "pages:\n  path: public\n  job: site\n"),
          "the Pages job cannot be optional");
  require(!rejected("version: 2\njobs:\n" + build +
                    "  - name: site\n    runs_on: [linux]\n    optional: true\n    steps:\n      - run: [true]\n"
                    "pages:\n  path: public\n  job: build\n"),
          "an optional job beside a required Pages job is fine");
  require(rejected("version: 2\njobs:\n  - name: a\n    runs_on: [linux]\n    optional: true\n    steps:\n      - run: [true]\n"),
          "a workflow whose every job is optional is rejected");
}

}  // namespace

void testCiWorkflow() {
  testAutoCancelPolicy();
  testDistributedWorkflow();
  testValidWorkflow();
  testBlockStyleAndComments();
  testScriptText();
  testQuoting();
  testArtifacts();
  testTagTriggers();
  testPagesWorkflow();
  testDistributedOutputs();
  testSisters();
  testCaches();
  testCheckoutOptions();
  testRunsOn();
  testRejections();
  testBounds();
  testReferenceDocMatchesConstants();
  testFeat07TriggersAndSchedule();
  testFeat08MatrixConditionsAndNeedsArtifacts();
  testOptionalJobs();
}
