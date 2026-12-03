// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_workflow.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <ctime>
#include <initializer_list>
#include <map>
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

// A branch trigger pattern: an exact valid branch name or a glob containing '*'
// (for example "release/*", "feat/*"). Forbids leading '-', leading/trailing '/',
// "..", whitespace, and control characters.
bool isValidBranchPattern(std::string_view pattern) {
  if (pattern.find('*') == std::string_view::npos) return isValidBranchName(pattern);
  if (pattern.empty() || pattern.size() > 255 || pattern.front() == '-' ||
      pattern.front() == '/' || pattern.back() == '/' ||
      pattern.find("..") != std::string_view::npos || pattern.find("//") != std::string_view::npos) {
    return false;
  }
  return std::all_of(pattern.begin(), pattern.end(), [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-' || c == '/' || c == '*';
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

CiStepCondition interpretStepCondition(const Node& node) {
  const Node* when_node = findEntry(node, "when");
  const Node* if_node = findEntry(node, "if");
  if (when_node != nullptr && if_node != nullptr) {
    malformed("give either 'when' or 'if' on a step, not both", node.line);
  }
  const Node* cond = when_node ? when_node : if_node;
  if (cond == nullptr) return CiStepCondition::OnSuccess;
  const std::string& val = requireKind(*cond, Node::Kind::Scalar, "step condition to be a scalar").scalar;
  if (val == "on_success" || val == "success") return CiStepCondition::OnSuccess;
  if (val == "on_failure" || val == "failure") return CiStepCondition::OnFailure;
  if (val == "always") return CiStepCondition::Always;
  malformed("step condition must be on_success, on_failure, or always", cond->line);
}

CiStep interpretStep(const Node& node, int version) {
  requireKind(node, Node::Kind::Mapping, "a step to be a mapping");
  if (version == 1) rejectUnknownKeys(node, {"name", "run", "script", "when", "if"});
  else rejectUnknownKeys(node, {"name", "run", "script", "shell", "when", "if"});
  CiStep step;
  step.shell = interpretShell(findEntry(node, "shell"));
  step.condition = interpretStepCondition(node);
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

std::string sanitizeMatrixToken(std::string_view token) {
  std::string out;
  out.reserve(token.size());
  for (const unsigned char c : token) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '.' || c == '_' || c == '-') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('-');
    }
  }
  while (!out.empty() && out.front() == '.') out.erase(out.begin());
  if (out.empty()) out = "v";
  return out;
}

std::vector<CiJob> interpretJob(const Node& node, int version) {
  requireKind(node, Node::Kind::Mapping, "each job to be a mapping");
  if (version == 1) rejectUnknownKeys(node, {"name", "env", "steps", "artifacts", "matrix"});
  else rejectUnknownKeys(node, {"name", "env", "steps", "artifacts", "runs_on", "needs", "needs_artifacts", "shell", "matrix", "dependency_lock", "optional"});
  CiJob job;
  if (const Node* optional = findEntry(node, "optional")) {
    job.optional = interpretBoolean(*optional, "optional must be a boolean");
  }
  if (const Node* dep_lock = findEntry(node, "dependency_lock")) {
    const std::string& val = requireKind(*dep_lock, Node::Kind::Scalar, "dependency_lock to be a relative path").scalar;
    if (!isSafeRelativePath(val)) malformed("unsafe or absolute dependency_lock path '" + val + "'", dep_lock->line);
    job.dependency_lock = val;
  }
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
  if (const Node* needs_art = findEntry(node, "needs_artifacts")) {
    requireKind(*needs_art, Node::Kind::Sequence, "needs_artifacts to be a list of job names");
    if (needs_art->items.size() > kMaximumCiJobs) tooLarge("too many artifact dependencies");
    std::set<std::string> seen;
    for (const Node& item : needs_art->items) {
      const auto& value = requireKind(item, Node::Kind::Scalar, "artifact dependency to be a job name").scalar;
      if (!isValidCiName(value) || !seen.insert(value).second)
        malformed("invalid or duplicate needs_artifacts entry", item.line);
      job.needs_artifacts.push_back(value);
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

  const Node* matrix = findEntry(node, "matrix");
  if (matrix == nullptr) return {std::move(job)};

  requireKind(*matrix, Node::Kind::Mapping, "matrix to be a mapping of axis: [values...]");
  if (matrix->entries.empty()) malformed("matrix is empty", matrix->line);
  if (matrix->entries.size() > 8) tooLarge("matrix has too many axes");
  std::vector<std::pair<std::string, std::vector<std::string>>> axes;
  std::size_t total_combinations = 1;
  for (const auto& entry : matrix->entries) {
    if (!isValidEnvName(entry.key)) malformed("invalid matrix axis name '" + entry.key + "'", matrix->line);
    requireKind(entry.value, Node::Kind::Sequence, "each matrix axis to be a non-empty list");
    if (entry.value.items.empty()) malformed("matrix axis '" + entry.key + "' is empty", entry.value.line);
    if (entry.value.items.size() > kMaximumCiJobs) tooLarge("matrix axis has too many values");
    std::vector<std::string> values;
    for (const Node& item : entry.value.items) {
      const auto& val = requireKind(item, Node::Kind::Scalar, "each matrix value to be a scalar").scalar;
      if (val.empty()) malformed("matrix axis value is empty", item.line);
      values.push_back(val);
    }
    if (total_combinations > kMaximumCiJobs / values.size()) {
      tooLarge("matrix expansion exceeds maximum job count");
    }
    total_combinations *= values.size();
    axes.emplace_back(entry.key, std::move(values));
  }

  std::vector<CiJob> expanded;
  expanded.reserve(total_combinations);
  std::vector<std::size_t> indices(axes.size(), 0);
  for (std::size_t combo = 0; combo < total_combinations; ++combo) {
    CiJob variant = job;
    std::string suffix;
    for (std::size_t a = 0; a < axes.size(); ++a) {
      const auto& [key, vals] = axes[a];
      const std::string& val = vals[indices[a]];
      suffix += "-" + sanitizeMatrixToken(val);
      // Merge matrix axis into env (replacing any job-level default for the same key).
      auto existing = std::find_if(variant.env.begin(), variant.env.end(),
                                   [&](const auto& kv) { return kv.first == key; });
      if (existing != variant.env.end()) existing->second = val;
      else variant.env.emplace_back(key, val);
    }
    variant.name = job.name + suffix;
    if (!isValidCiName(variant.name)) {
      malformed("expanded matrix job name '" + variant.name + "' is invalid or too long", node.line);
    }
    if (variant.artifact.has_value()) {
      variant.artifact->name = job.artifact->name + suffix;
      if (!isValidCiName(variant.artifact->name) || variant.artifact->name == "release") {
        malformed("expanded matrix artifact name '" + variant.artifact->name + "' is invalid", node.line);
      }
    }
    expanded.push_back(std::move(variant));
    for (std::size_t a = axes.size(); a-- > 0;) {
      if (++indices[a] < axes[a].second.size()) break;
      indices[a] = 0;
    }
  }
  return expanded;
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
    rejectUnknownKeys(*on, {"branches", "tags", "workflow_dispatch", "schedule"});
    if (const Node* branches = findEntry(*on, "branches")) {
      requireKind(*branches, Node::Kind::Sequence, "branches to be a list");
      if (branches->items.size() > kMaximumCiBranches) tooLarge("too many branches");
      for (const Node& branch : branches->items) {
        const std::string& value = requireKind(branch, Node::Kind::Scalar, "each branch to be a scalar").scalar;
        if (!isValidBranchPattern(value)) malformed("invalid branch name '" + value + "'", on->line);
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
    if (const Node* dispatch = findEntry(*on, "workflow_dispatch")) {
      if (dispatch->kind == Node::Kind::Mapping) {
        rejectUnknownKeys(*dispatch, {});
        workflow.workflow_dispatch = true;
      } else {
        workflow.workflow_dispatch = interpretBoolean(*dispatch, "workflow_dispatch must be true, false, or {}");
      }
    }
    if (const Node* schedule = findEntry(*on, "schedule")) {
      requireKind(*schedule, Node::Kind::Sequence, "schedule to be a list of cron expressions");
      if (schedule->items.size() > 16) tooLarge("too many scheduled cron triggers");
      for (const Node& item : schedule->items) {
        std::string cron;
        if (item.kind == Node::Kind::Scalar) {
          cron = item.scalar;
        } else if (item.kind == Node::Kind::Mapping) {
          rejectUnknownKeys(item, {"cron"});
          const Node* expr = findEntry(item, "cron");
          if (expr == nullptr) malformed("schedule entry needs a 'cron' field", item.line);
          cron = requireKind(*expr, Node::Kind::Scalar, "cron to be a scalar").scalar;
        } else {
          malformed("each schedule entry must be a cron string or { cron: ... }", item.line);
        }
        if (!isValidCiCron(cron)) malformed("invalid cron expression '" + cron + "'", item.line);
        workflow.schedules.push_back(std::move(cron));
      }
    }
  } else {
    // No `on:` — build the default branch, cut a release on any tag, and allow manual dispatch.
    workflow.triggers_default_branch = true;
    workflow.workflow_dispatch = true;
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
  std::map<std::string, std::vector<std::string>> matrix_groups;
  for (const Node& job_node : jobs->items) {
    const Node* raw_name = findEntry(job_node, "name");
    const std::string base_name = (raw_name && raw_name->kind == Node::Kind::Scalar) ? raw_name->scalar : std::string{};
    auto expanded = interpretJob(job_node, workflow.version);
    if (workflow.jobs.size() + expanded.size() > kMaximumCiJobs) tooLarge("too many jobs after matrix expansion");
    if (!expanded.empty() && !base_name.empty() &&
        (expanded.size() > 1 || expanded.front().name != base_name)) {
      for (const auto& variant : expanded) matrix_groups[base_name].push_back(variant.name);
    }
    for (auto& job : expanded) {
      if (!job_names.insert(job.name).second) malformed("duplicate job name '" + job.name + "'", job_node.line);
      workflow.jobs.push_back(std::move(job));
    }
  }
  // Expand needs / needs_artifacts referencing a matrix job's base name into all its variants.
  for (auto& job : workflow.jobs) {
    const auto expandList = [&](std::vector<std::string>& list) {
      std::vector<std::string> out;
      std::set<std::string> seen;
      for (const auto& dep : list) {
        if (const auto it = matrix_groups.find(dep); it != matrix_groups.end() && !job_names.count(dep)) {
          for (const auto& variant : it->second) {
            if (seen.insert(variant).second) out.push_back(variant);
          }
        } else if (seen.insert(dep).second) {
          out.push_back(dep);
        }
      }
      list = std::move(out);
    };
    expandList(job.needs);
    expandList(job.needs_artifacts);
  }
  if (workflow.version == 2) {
    if (!workflow.pages_job.empty() && !job_names.count(workflow.pages_job))
      malformed("pages names an unknown producing job", jobs->line);
    std::set<std::string> artifacts;
    std::set<std::string> jobs_with_artifacts;
    for (const auto& job : workflow.jobs) {
      if (job.artifact) {
        if (!artifacts.insert(job.artifact->name).second)
          malformed("distributed jobs must use unique artifact names", jobs->line);
        jobs_with_artifacts.insert(job.name);
      }
    }
    for (const auto& job : workflow.jobs) {
      for (const auto& need_art : job.needs_artifacts) {
        if (std::find(job.needs.begin(), job.needs.end(), need_art) == job.needs.end()) {
          malformed("needs_artifacts '" + need_art + "' in job '" + job.name + "' must also appear in needs", jobs->line);
        }
        if (!jobs_with_artifacts.count(need_art)) {
          malformed("needs_artifacts '" + need_art + "' in job '" + job.name + "' does not publish an artifact", jobs->line);
        }
      }
    }
  }
  if (workflow.version == 2) {
    // An optional job may never hold up or decide a required one: a required
    // job cannot need an optional job, and Pages cannot come from one.
    std::set<std::string> optional_jobs;
    for (const auto& job : workflow.jobs) {
      if (job.optional) optional_jobs.insert(job.name);
    }
    for (const auto& job : workflow.jobs) {
      if (job.optional) continue;
      for (const auto& dependency : job.needs) {
        if (optional_jobs.count(dependency))
          malformed("required job '" + job.name + "' cannot need optional job '" + dependency +
                        "' (make it optional too, or drop the dependency)",
                    jobs->line);
      }
    }
    if (optional_jobs.size() == workflow.jobs.size())
      malformed("every job is optional; at least one job must be required", jobs->line);
    if (!workflow.pages_job.empty() && optional_jobs.count(workflow.pages_job))
      malformed("pages job '" + workflow.pages_job + "' cannot be optional", jobs->line);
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

bool ciPatternMatches(std::string_view value, std::string_view pattern) {
  std::size_t vi = 0, pi = 0;
  std::size_t star_pi = std::string_view::npos;
  std::size_t star_vi = 0;
  while (vi < value.size()) {
    if (pi < pattern.size() && pattern[pi] == '*') {
      star_pi = pi++;
      star_vi = vi;
    } else if (pi < pattern.size() && pattern[pi] == value[vi]) {
      ++pi;
      ++vi;
    } else if (star_pi != std::string_view::npos) {
      pi = star_pi + 1;
      vi = ++star_vi;
    } else {
      return false;
    }
  }
  while (pi < pattern.size() && pattern[pi] == '*') ++pi;
  return pi == pattern.size();
}

namespace {

bool parseCronField(std::string_view field, int min_val, int max_val, bool wrap_sunday, int test_value, bool* matched) {
  if (field.empty()) return false;
  bool any_match = false;
  std::size_t pos = 0;
  while (pos <= field.size()) {
    const std::size_t comma = field.find(',', pos);
    const std::string_view part =
        field.substr(pos, comma == std::string_view::npos ? field.size() - pos : comma - pos);
    if (part.empty()) return false;
    const std::size_t slash = part.find('/');
    const std::string_view range_part = slash == std::string_view::npos ? part : part.substr(0, slash);
    int step = 1;
    if (slash != std::string_view::npos) {
      const std::string_view step_sv = part.substr(slash + 1);
      if (step_sv.empty() || part.find('/', slash + 1) != std::string_view::npos) return false;
      const auto [end, ec] = std::from_chars(step_sv.data(), step_sv.data() + step_sv.size(), step);
      if (ec != std::errc{} || end != step_sv.data() + step_sv.size() || step <= 0 || step > max_val - min_val + 1) {
        return false;
      }
    }
    int lo = min_val, hi = max_val;
    if (range_part != "*") {
      const std::size_t dash = range_part.find('-');
      const auto parseNum = [](std::string_view s, int& out) {
        if (s.empty()) return false;
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
        return ec == std::errc{} && end == s.data() + s.size();
      };
      if (dash == std::string_view::npos) {
        if (!parseNum(range_part, lo)) return false;
        hi = slash != std::string_view::npos ? max_val : lo;
      } else {
        if (range_part.find('-', dash + 1) != std::string_view::npos) return false;
        if (!parseNum(range_part.substr(0, dash), lo) || !parseNum(range_part.substr(dash + 1), hi)) return false;
      }
      if (lo < min_val || hi > max_val || lo > hi) return false;
    }
    if (matched) {
      for (int v = lo; v <= hi; v += step) {
        const int normalized = (wrap_sunday && v == 7) ? 0 : v;
        if (normalized == test_value) {
          any_match = true;
          break;
        }
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  if (matched) *matched = any_match;
  return true;
}

bool splitCronFields(std::string_view expr, std::vector<std::string_view>& out) {
  out.clear();
  std::size_t i = 0;
  while (i < expr.size()) {
    while (i < expr.size() && (expr[i] == ' ' || expr[i] == '\t')) ++i;
    if (i >= expr.size()) break;
    const std::size_t start = i;
    while (i < expr.size() && expr[i] != ' ' && expr[i] != '\t') ++i;
    out.push_back(expr.substr(start, i - start));
    if (out.size() > 5) return false;
  }
  return out.size() == 5;
}

}  // namespace

bool isValidCiCron(std::string_view expr) {
  std::vector<std::string_view> fields;
  if (!splitCronFields(expr, fields)) return false;
  return parseCronField(fields[0], 0, 59, false, 0, nullptr) &&
         parseCronField(fields[1], 0, 23, false, 0, nullptr) &&
         parseCronField(fields[2], 1, 31, false, 0, nullptr) &&
         parseCronField(fields[3], 1, 12, false, 0, nullptr) &&
         parseCronField(fields[4], 0, 7, true, 0, nullptr);
}

bool ciCronMatches(std::string_view expr, std::uint64_t epoch_seconds) {
  std::vector<std::string_view> fields;
  if (!splitCronFields(expr, fields)) return false;
  const std::time_t ts = static_cast<std::time_t>(epoch_seconds);
  std::tm utc{};
#ifdef _WIN32
  if (gmtime_s(&utc, &ts) != 0) return false;
#else
  if (gmtime_r(&ts, &utc) == nullptr) return false;
#endif
  bool m0 = false, m1 = false, m2 = false, m3 = false, m4 = false;
  if (!parseCronField(fields[0], 0, 59, false, utc.tm_min, &m0) ||
      !parseCronField(fields[1], 0, 23, false, utc.tm_hour, &m1) ||
      !parseCronField(fields[2], 1, 31, false, utc.tm_mday, &m2) ||
      !parseCronField(fields[3], 1, 12, false, utc.tm_mon + 1, &m3) ||
      !parseCronField(fields[4], 0, 7, true, utc.tm_wday, &m4)) {
    return false;
  }
  return m0 && m1 && m2 && m3 && m4;
}

}  // namespace ckgit
