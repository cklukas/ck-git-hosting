// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_workflow.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <initializer_list>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/validation.hpp"
#include "ckgit/yaml_subset.hpp"

namespace ckgit {
namespace {

// The syntax lives in yaml_subset.cpp; this file interprets the parsed tree
// against the workflow schema. The wrappers keep every error in the same
// "ci workflow: ..." wording the reference document quotes.
using Node = YamlNode;

[[noreturn]] void malformed(const std::string& message, std::size_t line) {
  yamlMalformed(kCiWorkflowYamlDialect, message, line);
}

[[noreturn]] void tooLarge(const std::string& message) {
  yamlTooLarge(kCiWorkflowYamlDialect, message);
}

const Node& requireKind(const Node& node, Node::Kind kind, const char* what) {
  return yamlRequireKind(kCiWorkflowYamlDialect, node, kind, what);
}

const Node* findEntry(const Node& mapping, std::string_view key) {
  return yamlFindEntry(mapping, key);
}

void rejectUnknownKeys(const Node& mapping, std::initializer_list<std::string_view> allowed) {
  yamlRejectUnknownKeys(kCiWorkflowYamlDialect, mapping, allowed);
}

bool isValidEnvName(std::string_view name) {
  if (name.empty() || name.size() > kMaximumCiKeyBytes) return false;
  const unsigned char first = name.front();
  const bool first_ok = (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_';
  if (!first_ok) return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char character) {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '_';
  });
}

// A tag trigger pattern: an exact name or a single trailing '*' wildcard, over
// the same safe characters release tags are stored under (no '/').
bool isValidTagPattern(std::string_view pattern) {
  if (pattern.empty() || pattern.size() > 128) return false;
  std::string_view body = pattern;
  if (body.back() == '*') body.remove_suffix(1);  // one trailing wildcard is allowed
  return std::all_of(body.begin(), body.end(), [](unsigned char character) {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '.' || character == '_' ||
           character == '-';
  });
}

// A pinned sister ref: a branch, tag, or commit id. Validated so it cannot be
// taken for a git option (no leading '-') or escape the object namespace (no
// '..', no leading '/'), and restricted to the characters those names use.
bool isValidSisterRef(std::string_view ref) {
  if (ref.empty() || ref.size() > 255 || ref.front() == '-' || ref.front() == '/' ||
      ref.find("..") != std::string_view::npos) {
    return false;
  }
  return std::all_of(ref.begin(), ref.end(), [](unsigned char character) {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '.' || character == '_' ||
           character == '-' || character == '/';
  });
}

bool isValidCiName(std::string_view name) {
  return !name.empty() && name.size() <= kMaximumCiNameBytes && name.front() != '.' &&
         name != "." && name != ".." &&
         std::all_of(name.begin(), name.end(), [](unsigned char character) {
           return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
                  (character >= '0' && character <= '9') || character == '.' || character == '_' ||
                  character == '-';
         });
}

// A YYYY-MM-DD calendar date, as git --shallow-since takes it.
bool isValidIsoDate(std::string_view value) {
  if (value.size() != 10 || value[4] != '-' || value[7] != '-') return false;
  for (const std::size_t index : {0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u}) {
    if (value[index] < '0' || value[index] > '9') return false;
  }
  const int month = (value[5] - '0') * 10 + (value[6] - '0');
  const int day = (value[8] - '0') * 10 + (value[9] - '0');
  return month >= 1 && month <= 12 && day >= 1 && day <= 31;
}

bool interpretBoolean(const Node& node, const char* what) {
  const std::string& value = requireKind(node, Node::Kind::Scalar, what).scalar;
  if (value == "true") return true;
  if (value == "false") return false;
  malformed(std::string(what) + " (true or false)", node.line);
}

// The history keys shared by `checkout:` and a sister mapping: depth, since,
// and tags. `depth` and `since` are two ways to say how deep, so only one may
// be given.
void interpretHistory(const Node& mapping, CiCheckout* checkout) {
  const Node* depth = findEntry(mapping, "depth");
  const Node* since = findEntry(mapping, "since");
  if (depth != nullptr && since != nullptr) malformed("give either 'depth' or 'since', not both", mapping.line);
  if (depth != nullptr) {
    const std::string& text = requireKind(*depth, Node::Kind::Scalar, "depth to be a number").scalar;
    unsigned value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size() ||
        value > kMaximumCiCheckoutDepth) {
      malformed("depth must be 0 (full history) to " + std::to_string(kMaximumCiCheckoutDepth), mapping.line);
    }
    checkout->depth = value;
  }
  if (since != nullptr) {
    const std::string& text = requireKind(*since, Node::Kind::Scalar, "since to be a date").scalar;
    if (!isValidIsoDate(text)) malformed("since must be a date like 2026-01-31", mapping.line);
    checkout->since = text;
  }
  if (const Node* tags = findEntry(mapping, "tags")) checkout->tags = interpretBoolean(*tags, "tags must be a boolean");
}

CiCheckout interpretCheckout(const Node& node) {
  requireKind(node, Node::Kind::Mapping, "checkout to be a mapping");
  rejectUnknownKeys(node, {"depth", "since", "tags", "mode"});
  CiCheckout checkout;
  interpretHistory(node, &checkout);
  if (const Node* mode = findEntry(node, "mode")) {
    const std::string& value = requireKind(*mode, Node::Kind::Scalar, "checkout mode to be a scalar").scalar;
    if (value == "archive") {
      checkout.archive = true;
    } else if (value != "git") {
      malformed("checkout mode must be 'git' or 'archive'", node.line);
    }
  }
  return checkout;
}

CiEnv interpretEnv(const Node& node) {
  requireKind(node, Node::Kind::Mapping, "env to be a mapping of name: value");
  if (node.entries.size() > kMaximumCiEnvEntries) tooLarge("env has too many entries");
  CiEnv env;
  for (const auto& entry : node.entries) {
    if (!isValidEnvName(entry.key)) malformed("invalid environment name '" + entry.key + "'", node.line);
    const Node& value = requireKind(entry.value, Node::Kind::Scalar, "an env value to be a scalar");
    env.emplace_back(entry.key, value.scalar);
  }
  return env;
}

// Artifact and pages paths use the shared safe-relative-path rule
// (validation.hpp); the workflow's own path bound is the same number.
static_assert(kMaximumCiPathBytes == kMaximumSafeRelativePathBytes);

CiArtifact interpretArtifact(const Node& node, const std::string& job_name) {
  requireKind(node, Node::Kind::Mapping, "artifacts to be a mapping");
  rejectUnknownKeys(node, {"paths", "name", "retention_days"});
  CiArtifact artifact;
  artifact.name = job_name;
  if (const Node* name = findEntry(node, "name")) {
    artifact.name = requireKind(*name, Node::Kind::Scalar, "an artifact name to be a scalar").scalar;
    if (!isValidCiName(artifact.name)) malformed("invalid artifact name '" + artifact.name + "'", node.line);
  }
  // "release" is reserved: a tag build's release record is stored as
  // release.ini beside each asset's own <name>.ini sidecar in the same
  // directory (see writeCiReleaseRecord/writeCiReleaseArtifactRecord), so an
  // artifact named "release" would silently overwrite the release record
  // instead of getting its own sidecar. Caught here (whether the name came
  // from an explicit `name:` or defaulted from the job name) rather than
  // discovered later as a release with no visible assets.
  if (artifact.name == "release") {
    malformed("artifact name 'release' is reserved for the release record", node.line);
  }
  const Node* paths = findEntry(node, "paths");
  if (paths == nullptr) malformed("artifacts needs a 'paths' list", node.line);
  requireKind(*paths, Node::Kind::Sequence, "artifact paths to be a list");
  if (paths->items.empty()) malformed("artifact paths is empty", node.line);
  if (paths->items.size() > kMaximumCiArtifactPaths) tooLarge("too many artifact paths");
  for (const Node& item : paths->items) {
    const std::string& value = requireKind(item, Node::Kind::Scalar, "each artifact path to be a scalar").scalar;
    if (!isSafeRelativePath(value)) malformed("unsafe or absolute artifact path '" + value + "'", node.line);
    artifact.paths.push_back(value);
  }
  if (const Node* retention = findEntry(node, "retention_days")) {
    const std::string& text =
        requireKind(*retention, Node::Kind::Scalar, "retention_days to be a number").scalar;
    unsigned value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value == 0 ||
        value > kMaximumCiRetentionDaysCap) {
      malformed("retention_days must be a positive number of days", node.line);
    }
    artifact.retention_days = value;
  }
  return artifact;
}

std::vector<std::string> interpretLabels(const Node* runs_on) {
  if (runs_on != nullptr) {
    std::vector<std::string> labels;
    if (runs_on->kind == Node::Kind::Scalar) {
      labels.push_back(runs_on->scalar);
    } else {
      requireKind(*runs_on, Node::Kind::Sequence, "runs_on to be a label or a list of labels");
      if (runs_on->items.size() > kMaximumCiLabels) tooLarge("too many runs_on labels");
      for (const Node& item : runs_on->items) {
        labels.push_back(requireKind(item, Node::Kind::Scalar, "each runs_on label to be a scalar").scalar);
      }
    }
    for (const auto& label : labels) {
      if (!isValidCiLabel(label)) {
        malformed("invalid runs_on label '" + label + "' (lowercase letters, digits, '.', '_', '-'; at most 32)", runs_on->line);
      }
    }
    std::sort(labels.begin(), labels.end());
    labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
    return labels;
  }
  return {};
}

std::string interpretShell(const Node* node) {
  if (node == nullptr) return {};
  const auto& shell = requireKind(*node, Node::Kind::Scalar, "shell to be a name").scalar;
  if (shell != "sh" && shell != "powershell" && shell != "pwsh")
    malformed("shell must be sh, powershell, or pwsh", node->line);
  return shell;
}

CiStep interpretStep(const Node& node, int version) {
  requireKind(node, Node::Kind::Mapping, "a step to be a mapping");
  if (version == 1) rejectUnknownKeys(node, {"name", "run", "script"});
  else rejectUnknownKeys(node, {"name", "run", "script", "shell"});
  CiStep step;
  step.shell = interpretShell(findEntry(node, "shell"));
  if (const Node* name = findEntry(node, "name")) {
    step.name = requireKind(*name, Node::Kind::Scalar, "a step name to be a scalar").scalar;
    if (step.name.empty() || step.name.size() > kMaximumCiNameBytes) {
      malformed("a step name is empty or too long", node.line);
    }
  }
  const Node* run = findEntry(node, "run");
  const Node* script = findEntry(node, "script");
  if ((run != nullptr) == (script != nullptr)) {
    malformed("a step needs exactly one of 'run' or 'script'", node.line);
  }
  if (script != nullptr) {
    step.script = requireKind(*script, Node::Kind::Scalar, "script to be text").scalar;
    if (step.script.empty()) malformed("a script is empty", node.line);
    if (step.script.size() > kMaximumCiScriptBytes) tooLarge("a script exceeds its length limit");
    return step;
  }
  if (run->kind == Node::Kind::Scalar) {
    step.script = run->scalar;  // scalar run: is a shell command line
    if (step.script.empty()) malformed("a run command is empty", node.line);
    return step;
  }
  if (!step.shell.empty()) malformed("shell cannot be combined with an argv list", node.line);
  requireKind(*run, Node::Kind::Sequence, "run to be a command line or an argv list");
  if (run->items.empty()) malformed("a run argv list is empty", node.line);
  if (run->items.size() > kMaximumCiArgvItems) tooLarge("a run argv list is too long");
  for (const Node& item : run->items) {
    const Node& argument = requireKind(item, Node::Kind::Scalar, "each argv item to be a scalar");
    if (argument.scalar.empty()) malformed("an argv item is empty", node.line);
    step.argv.push_back(argument.scalar);
  }
  return step;
}

CiJob interpretJob(const Node& node, int version) {
  requireKind(node, Node::Kind::Mapping, "each job to be a mapping");
  if (version == 1) rejectUnknownKeys(node, {"name", "env", "steps", "artifacts"});
  else rejectUnknownKeys(node, {"name", "env", "steps", "artifacts", "runs_on", "needs", "shell"});
  CiJob job;
  const auto shell = interpretShell(findEntry(node, "shell"));
  job.runs_on = interpretLabels(findEntry(node, "runs_on"));
  if (const Node* needs = findEntry(node, "needs")) {
    requireKind(*needs, Node::Kind::Sequence, "needs to be a list of job names");
    if (needs->items.size() > kMaximumCiJobs) tooLarge("too many job dependencies");
    std::set<std::string> seen;
    for (const Node& item : needs->items) {
      const auto& value = requireKind(item, Node::Kind::Scalar, "dependency to be a job name").scalar;
      if (!isValidCiName(value) || !seen.insert(value).second)
        malformed("invalid or duplicate job dependency", item.line);
      job.needs.push_back(value);
    }
  }
  const Node* name = findEntry(node, "name");
  if (name == nullptr) malformed("a job is missing 'name'", node.line);
  job.name = requireKind(*name, Node::Kind::Scalar, "a job name to be a scalar").scalar;
  if (!isValidCiName(job.name)) malformed("invalid job name '" + job.name + "'", node.line);
  if (version == 2 && job.runs_on.empty())
    malformed("version 2 job '" + job.name + "' requires non-empty runs_on labels", node.line);
  if (const Node* env = findEntry(node, "env")) job.env = interpretEnv(*env);
  const Node* steps = findEntry(node, "steps");
  if (steps == nullptr) malformed("job '" + job.name + "' has no steps", node.line);
  requireKind(*steps, Node::Kind::Sequence, "steps to be a list");
  if (steps->items.empty()) malformed("job '" + job.name + "' has no steps", node.line);
  if (steps->items.size() > kMaximumCiStepsPerJob) tooLarge("a job has too many steps");
  for (const Node& step : steps->items) {
    auto parsed = interpretStep(step, version);
    // Resolve inheritance once so local and remote execution use the same
    // effective shell; exact argv steps never acquire a shell implicitly.
    if (parsed.usesShell() && parsed.shell.empty()) parsed.shell = shell;
    job.steps.push_back(std::move(parsed));
  }
  if (const Node* artifacts = findEntry(node, "artifacts")) job.artifact = interpretArtifact(*artifacts, job.name);
  return job;
}

CiWorkflow interpret(const Node& root) {
  requireKind(root, Node::Kind::Mapping, "the workflow to be a mapping");
  rejectUnknownKeys(root, {"version", "on", "env", "sisters", "checkout", "runs_on", "cache", "jobs", "pages", "auto_cancel"});

  const Node* version = findEntry(root, "version");
  if (version == nullptr) malformed("the workflow is missing 'version'", root.line);
  const std::string& version_text = requireKind(*version, Node::Kind::Scalar, "version to be a number").scalar;
  int version_value = 0;
  const auto [end, error] = std::from_chars(version_text.data(), version_text.data() + version_text.size(), version_value);
  if (error != std::errc{} || end != version_text.data() + version_text.size() || (version_value != 1 && version_value != 2)) {
    malformed("version must be 1 or 2", root.line);
  }

  CiWorkflow workflow;
  if (const Node* value = findEntry(root, "auto_cancel")) {
    workflow.auto_cancel = interpretBoolean(*value, "auto_cancel must be a boolean");
  }
  workflow.version = version_value;

  if (const Node* on = findEntry(root, "on")) {
    requireKind(*on, Node::Kind::Mapping, "'on' to be a mapping");
    rejectUnknownKeys(*on, {"branches", "tags"});
    if (const Node* branches = findEntry(*on, "branches")) {
      requireKind(*branches, Node::Kind::Sequence, "branches to be a list");
      if (branches->items.size() > kMaximumCiBranches) tooLarge("too many branches");
      for (const Node& branch : branches->items) {
        const std::string& value = requireKind(branch, Node::Kind::Scalar, "each branch to be a scalar").scalar;
        if (!isValidBranchName(value)) malformed("invalid branch name '" + value + "'", on->line);
        workflow.branches.push_back(value);
      }
    }
    if (const Node* tags = findEntry(*on, "tags")) {
      requireKind(*tags, Node::Kind::Sequence, "tags to be a list");
      if (tags->items.size() > kMaximumCiBranches) tooLarge("too many tags");
      for (const Node& tag : tags->items) {
        const std::string& value = requireKind(tag, Node::Kind::Scalar, "each tag to be a scalar").scalar;
        if (!isValidTagPattern(value)) malformed("invalid tag pattern '" + value + "'", on->line);
        workflow.tags.push_back(value);
      }
    }
  } else {
    // No `on:` — build the default branch and cut a release on any tag.
    workflow.triggers_default_branch = true;
    workflow.tags.push_back("*");
  }

  if (const Node* env = findEntry(root, "env")) workflow.env = interpretEnv(*env);

  if (const Node* sisters = findEntry(root, "sisters")) {
    requireKind(*sisters, Node::Kind::Sequence, "sisters to be a list");
    if (sisters->items.size() > kMaximumCiSisters) tooLarge("too many sisters");
    std::set<std::string> seen;
    for (const Node& item : sisters->items) {
      // A sister is either a bare project name, or a { name, ref } mapping that
      // pins it to a branch, tag, or commit.
      CiSister sister;
      if (item.kind == Node::Kind::Scalar) {
        sister.name = item.scalar;
      } else if (item.kind == Node::Kind::Mapping) {
        rejectUnknownKeys(item, {"name", "ref", "depth", "since", "tags"});
        const Node* name = findEntry(item, "name");
        if (name == nullptr) malformed("a sister needs a 'name'", item.line);
        sister.name = requireKind(*name, Node::Kind::Scalar, "a sister name to be a scalar").scalar;
        if (const Node* ref = findEntry(item, "ref")) {
          sister.ref = requireKind(*ref, Node::Kind::Scalar, "a sister ref to be a scalar").scalar;
          if (!isValidSisterRef(sister.ref)) malformed("invalid sister ref '" + sister.ref + "'", item.line);
        }
        interpretHistory(item, &sister.checkout);
      } else {
        malformed("each sister to be a name or a { name, ref } mapping", item.line);
      }
      if (!isValidProjectName(sister.name)) malformed("invalid sister project name '" + sister.name + "'", sisters->line);
      if (!seen.insert(sister.name).second) malformed("duplicate sister project '" + sister.name + "'", sisters->line);
      workflow.sisters.push_back(std::move(sister));
    }
  }

  if (const Node* checkout = findEntry(root, "checkout")) workflow.checkout = interpretCheckout(*checkout);

  if (workflow.version == 2 && findEntry(root, "runs_on") != nullptr)
    malformed("version 2 requires runs_on on each job, not at workflow level", root.line);
  workflow.runs_on = interpretLabels(findEntry(root, "runs_on"));

  if (const Node* caches = findEntry(root, "cache")) {
    requireKind(*caches, Node::Kind::Sequence, "cache to be a list");
    if (caches->items.size() > kMaximumCiCaches) tooLarge("too many caches");
    std::set<std::string> seen;
    for (const Node& item : caches->items) {
      // A cache is either a bare name, or a { name, env } mapping that also
      // binds environment variables (e.g. CCACHE_DIR) to the cache directory.
      CiCache cache;
      if (item.kind == Node::Kind::Scalar) {
        cache.name = item.scalar;
      } else if (item.kind == Node::Kind::Mapping) {
        rejectUnknownKeys(item, {"name", "env"});
        const Node* name = findEntry(item, "name");
        if (name == nullptr) malformed("a cache needs a 'name'", item.line);
        cache.name = requireKind(*name, Node::Kind::Scalar, "a cache name to be a scalar").scalar;
        if (const Node* env = findEntry(item, "env")) {
          requireKind(*env, Node::Kind::Sequence, "cache env to be a list");
          if (env->items.size() > kMaximumCiCacheEnv) tooLarge("a cache has too many env bindings");
          for (const Node& var : env->items) {
            const std::string& value = requireKind(var, Node::Kind::Scalar, "a cache env name to be a scalar").scalar;
            if (!isValidEnvName(value)) malformed("invalid cache env name '" + value + "'", item.line);
            cache.env.push_back(value);
          }
        }
      } else {
        malformed("each cache to be a name or a { name, env } mapping", item.line);
      }
      if (!isValidCiName(cache.name)) malformed("invalid cache name '" + cache.name + "'", caches->line);
      if (!seen.insert(cache.name).second) malformed("duplicate cache '" + cache.name + "'", caches->line);
      workflow.caches.push_back(std::move(cache));
    }
  }

  if (const Node* pages = findEntry(root, "pages")) {
    requireKind(*pages, Node::Kind::Mapping, "pages to be a mapping");
    if (workflow.version == 1) rejectUnknownKeys(*pages, {"path"});
    else rejectUnknownKeys(*pages, {"path", "job"});
    if (workflow.version == 2) {
      const Node* job = findEntry(*pages, "job");
      if (!job) malformed("version-2 pages requires its producing job", pages->line);
      workflow.pages_job = requireKind(*job, Node::Kind::Scalar, "pages job to be a name").scalar;
      if (!isValidCiName(workflow.pages_job)) malformed("invalid pages job name", pages->line);
    }
    const Node* path = findEntry(*pages, "path");
    if (path == nullptr) malformed("pages needs a 'path'", pages->line);
    const std::string& value = requireKind(*path, Node::Kind::Scalar, "pages path to be a scalar").scalar;
    if (!isSafeRelativePath(value)) malformed("unsafe or absolute pages path '" + value + "'", pages->line);
    workflow.pages_path = value;
  }

  const Node* jobs = findEntry(root, "jobs");
  if (jobs == nullptr) malformed("the workflow is missing 'jobs'", root.line);
  requireKind(*jobs, Node::Kind::Sequence, "jobs to be a list");
  if (jobs->items.empty()) malformed("the workflow has no jobs", root.line);
  if (jobs->items.size() > kMaximumCiJobs) tooLarge("too many jobs");
  std::set<std::string> job_names;
  for (const Node& job_node : jobs->items) {
    CiJob job = interpretJob(job_node, workflow.version);
    if (!job_names.insert(job.name).second) malformed("duplicate job name '" + job.name + "'", job_node.line);
    workflow.jobs.push_back(std::move(job));
  }
  if (workflow.version == 2) {
    if (!workflow.pages_job.empty() && !job_names.count(workflow.pages_job))
      malformed("pages names an unknown producing job", jobs->line);
    std::set<std::string> artifacts;
    for (const auto& job : workflow.jobs)
      if (job.artifact && !artifacts.insert(job.artifact->name).second)
        malformed("distributed jobs must use unique artifact names", jobs->line);
  }
  // Resolve the full graph after all names are known; forward references are legal.
  // Kahn's algorithm is bounded by the schema's 64 jobs, without recursion.
  std::set<std::string> completed;
  for (const auto& job : workflow.jobs) {
    for (const auto& dependency : job.needs) {
      if (dependency == job.name || !job_names.count(dependency))
        malformed("unknown or self dependency '" + dependency + "' in job '" + job.name + "'", jobs->line);
    }
  }
  while (completed.size() < workflow.jobs.size()) {
    const auto before = completed.size();
    for (const auto& job : workflow.jobs) {
      if (std::all_of(job.needs.begin(), job.needs.end(), [&](const auto& name) { return completed.count(name); }))
        completed.insert(job.name);
    }
    if (completed.size() == before) malformed("job dependencies contain a cycle", jobs->line);
  }
  return workflow;
}

}  // namespace

CiWorkflow parseCiWorkflow(std::string_view content) {
  return interpret(parseYamlSubset(content, kCiWorkflowYamlDialect));
}

CiWorkflow selectCiWorkflowJob(CiWorkflow workflow, std::string_view name) {
  if (workflow.version != 2) throw std::invalid_argument("job selection requires workflow version 2");
  const auto found = std::find_if(workflow.jobs.begin(), workflow.jobs.end(),
                                  [&](const auto& job) { return job.name == name; });
  if (found == workflow.jobs.end()) throw std::invalid_argument("assigned workflow job does not exist");
  CiJob selected = *found;
  if (workflow.pages_job != name) workflow.pages_path.reset();
  workflow.runs_on = selected.runs_on;
  workflow.jobs = {std::move(selected)};
  return workflow;
}

}  // namespace ckgit
