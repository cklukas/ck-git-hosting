// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_control.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ckgit/control_rpc.hpp"
#include "ckgit/ci_workflow.hpp"
#include <set>
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

// Decoded bounds for the hex-encoded text fields, matching what the CI store
// itself accepts for each field.
constexpr std::size_t kMaximumRefBytes = 512;
constexpr std::size_t kMaximumStepNameBytes = 256;
constexpr std::size_t kMaximumNoteBytes = 256;
// Counts no real server approaches, bounding a hostile header.
constexpr std::size_t kMaximumProjects = 65536;
constexpr std::size_t kMaximumArtifacts = 4096;
// A reason for waiting, and what may accompany one.
constexpr std::size_t kMaximumReasonBytes = 2048;
constexpr std::size_t kMaximumReasons = 128;  // each needed job is one
constexpr std::size_t kMaximumWaitRunners = 16;

[[noreturn]] void invalid(std::string_view what, std::string_view message) {
  throw std::invalid_argument(std::string(what) + " response " + std::string(message));
}

// Empty text is sent as "-" so every field stays a non-empty token.
std::string encodeText(std::string_view text) {
  return text.empty() ? std::string("-") : hexEncode(text);
}

std::string decodeText(std::string_view field, std::size_t maximum_bytes, std::string_view what) {
  if (field == "-") return {};
  std::optional<std::string> decoded = hexDecode(field, maximum_bytes);
  if (!decoded.has_value() || decoded->empty()) invalid(what, "has an invalid text field");
  return std::move(*decoded);
}

std::uint64_t parseNumber(std::string_view field, std::string_view what) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), value);
  if (field.empty() || error != std::errc{} || end != field.data() + field.size() ||
      (field.size() > 1 && field.front() == '0')) {
    invalid(what, "has an invalid number");
  }
  return value;
}

bool parseFlag(std::string_view field, std::string_view what) {
  if (field != "0" && field != "1") invalid(what, "has an invalid flag");
  return field == "1";
}

// Walks a response's newline-terminated lines after checking its framing: at
// most kMaximumControlResponseBytes, a final newline, no CR or NUL, printable
// ASCII only, and no empty line.
class ResponseLines {
 public:
  ResponseLines(std::string_view response, std::string_view what) : response_(response), what_(what) {
    if (response.empty() || response.size() > kMaximumControlResponseBytes || response.back() != '\n') {
      invalid(what_, "has invalid framing");
    }
    for (const unsigned char character : response) {
      if (character != '\n' && (character < 0x20 || character > 0x7e)) invalid(what_, "contains unsafe bytes");
    }
  }

  bool done() const { return position_ == response_.size(); }

  std::string_view next() {
    if (done()) invalid(what_, "ends before its declared records");
    const std::size_t newline = response_.find('\n', position_);
    const std::string_view line = response_.substr(position_, newline - position_);
    if (line.empty()) invalid(what_, "has an empty line");
    position_ = newline + 1;
    return line;
  }

  // The line's space-separated fields; exactly `count`, none empty, and the
  // first equal to `keyword`.
  std::vector<std::string_view> fields(std::string_view keyword, std::size_t count) {
    const std::string_view line = next();
    std::vector<std::string_view> result;
    std::size_t start = 0;
    while (true) {
      const std::size_t space = line.find(' ', start);
      result.push_back(line.substr(start, space == std::string_view::npos ? std::string_view::npos : space - start));
      if (space == std::string_view::npos) break;
      start = space + 1;
    }
    if (result.size() != count || result.front() != keyword ||
        std::any_of(result.begin(), result.end(), [](std::string_view field) { return field.empty(); })) {
      invalid(what_, "has a malformed " + std::string(keyword) + " record");
    }
    return result;
  }

 private:
  std::string_view response_;
  std::string_view what_;
  std::size_t position_{0};
};

void requireRepresentable(const CiRunRecord& run) {
  if (!isValidCiId(run.run_id) || !isValidObjectId(run.commit_id) || run.ref.size() > kMaximumRefBytes ||
      run.detail.size() > kMaximumCiDetailBytes || run.steps.size() > kMaximumCiSteps) {
    throw std::invalid_argument("a CI run cannot be represented in a control response");
  }
}

std::string runLine(const CiRunRecord& run, std::size_t completed_steps) {
  requireRepresentable(run);
  return "run " + run.run_id + " " + std::string(ciRunStatusName(run.status)) + " " +
         std::to_string(run.started_epoch_seconds) + " " + std::to_string(run.finished_epoch_seconds) + " " +
         std::to_string(run.heartbeat_epoch_seconds) + " " + std::to_string(completed_steps) + " " +
         run.commit_id + " " + encodeText(run.ref) + "\n";
}

// Parses a `run` line into `summary`, validating every field.
CiRunSummary parseRunLine(ResponseLines& lines, std::string_view project_name, std::string_view what) {
  const auto fields = lines.fields("run", 9);
  CiRunSummary summary;
  CiRunRecord& run = summary.run;
  run.run_id = std::string(fields[1]);
  run.project_name = std::string(project_name);
  const auto status = ciRunStatusFromName(fields[2]);
  if (!isValidCiId(run.run_id) || !status.has_value()) invalid(what, "has an invalid run id or status");
  run.status = *status;
  run.started_epoch_seconds = parseNumber(fields[3], what);
  run.finished_epoch_seconds = parseNumber(fields[4], what);
  run.heartbeat_epoch_seconds = parseNumber(fields[5], what);
  const std::uint64_t completed = parseNumber(fields[6], what);
  if (completed > kMaximumCiSteps) invalid(what, "has an invalid step count");
  summary.completed_steps = static_cast<std::size_t>(completed);
  if (!isValidObjectId(fields[7])) invalid(what, "has an invalid commit id");
  run.commit_id = std::string(fields[7]);
  run.ref = decodeText(fields[8], kMaximumRefBytes, what);
  return summary;
}

// Appends `line` unless the response would exceed its bound.
void append(std::string& response, const std::string& line, std::string_view what) {
  if (response.size() + line.size() > kMaximumControlResponseBytes) {
    throw std::length_error(std::string(what) + " exceeds the control response limit");
  }
  response += line;
}

}  // namespace

CiRunSummary summarizeCiRun(const CiRunRecord& run) {
  CiRunSummary summary;
  summary.run.run_id = run.run_id;
  summary.run.project_name = run.project_name;
  summary.run.ref = run.ref;
  summary.run.commit_id = run.commit_id;
  summary.run.status = run.status;
  summary.run.started_epoch_seconds = run.started_epoch_seconds;
  summary.run.finished_epoch_seconds = run.finished_epoch_seconds;
  summary.run.heartbeat_epoch_seconds = run.heartbeat_epoch_seconds;
  summary.completed_steps = run.steps.size();
  return summary;
}

std::string formatCiStatusControlResponse(const CiStatusReport& report) {
  constexpr std::string_view kWhat = "CI status";
  std::string response = "ok " + std::to_string(report.server_epoch_seconds) + " " +
                         std::to_string(report.projects.size()) + "\n";
  for (const auto& project : report.projects) {
    if (!isValidProjectName(project.project_name) || project.runs.size() > kMaximumControlCiRuns) {
      throw std::invalid_argument("a CI project status cannot be represented in a control response");
    }
    append(response,
           "project " + project.project_name + " " + (project.ci_enabled ? "enabled" : "disabled") + " " +
               std::to_string(project.runs.size()) + "\n",
           kWhat);
    for (const auto& summary : project.runs) append(response, runLine(summary.run, summary.completed_steps), kWhat);
  }
  return response;
}

CiStatusReport parseCiStatusControlResponse(std::string_view response) {
  constexpr std::string_view kWhat = "CI status";
  ResponseLines lines(response, kWhat);
  const auto header = lines.fields("ok", 3);
  CiStatusReport report;
  report.server_epoch_seconds = parseNumber(header[1], kWhat);
  const std::uint64_t project_count = parseNumber(header[2], kWhat);
  if (project_count > kMaximumProjects) invalid(kWhat, "has an invalid project count");
  for (std::uint64_t project_index = 0; project_index < project_count; ++project_index) {
    const auto fields = lines.fields("project", 4);
    CiProjectStatus project;
    project.project_name = std::string(fields[1]);
    if (!isValidProjectName(project.project_name) || (fields[2] != "enabled" && fields[2] != "disabled")) {
      invalid(kWhat, "has an invalid project record");
    }
    if (std::any_of(report.projects.begin(), report.projects.end(),
                    [&](const CiProjectStatus& seen) { return seen.project_name == project.project_name; })) {
      invalid(kWhat, "repeats a project");
    }
    project.ci_enabled = fields[2] == "enabled";
    const std::uint64_t run_count = parseNumber(fields[3], kWhat);
    if (run_count > kMaximumControlCiRuns) invalid(kWhat, "has an invalid run count");
    for (std::uint64_t run_index = 0; run_index < run_count; ++run_index) {
      CiRunSummary summary = parseRunLine(lines, project.project_name, kWhat);
      // Run ids sort chronologically, and the listing is newest first.
      if (!project.runs.empty() && !(summary.run.run_id < project.runs.back().run.run_id)) {
        invalid(kWhat, "lists runs out of order or twice");
      }
      project.runs.push_back(std::move(summary));
    }
    report.projects.push_back(std::move(project));
  }
  if (!lines.done()) invalid(kWhat, "has records beyond its declared counts");
  return report;
}

std::string formatCiRunControlResponse(const CiRunReport& report) {
  constexpr std::string_view kWhat = "CI run";
  const CiRunRecord& run = report.run;
  std::string response = "ok " + std::to_string(report.server_epoch_seconds) + " " +
                         std::to_string(run.artifacts.size()) + "\n";
  append(response, runLine(run, run.steps.size()), kWhat);
  std::string detail = run.detail;
  const std::string where = ciPlacementNote({run.runner, run.attempt});
  if (!where.empty()) {
    detail = detail.empty() ? where : detail + " (" + where + ")";
    if (detail.size() > kMaximumCiDetailBytes) detail.resize(kMaximumCiDetailBytes);
  }
  append(response, "detail " + encodeText(detail) + "\n", kWhat);
  for (std::size_t index = 0; index < run.steps.size(); ++index) {
    const CiStepResult& step = run.steps[index];
    if (step.name.size() > kMaximumStepNameBytes) {
      throw std::invalid_argument("a CI step name cannot be represented in a control response");
    }
    append(response,
           "step " + std::to_string(index) + " " + std::to_string(step.exit_code) + " " +
               (step.timed_out ? "1" : "0") + " " + (step.output_truncated ? "1" : "0") + " " +
               encodeText(step.name) + "\n",
           kWhat);
  }
  for (const CiArtifactRecord& artifact : run.artifacts) {
    if (!isValidCiArtifactName(artifact.name) || (!artifact.sha256.empty() && !isValidSha256Hex(artifact.sha256)) ||
        artifact.note.size() > kMaximumNoteBytes) {
      throw std::invalid_argument("a CI artifact cannot be represented in a control response");
    }
    append(response,
           "artifact " + artifact.name + " " + std::to_string(artifact.bytes) + " " +
               (artifact.sha256.empty() ? std::string("-") : artifact.sha256) + " " +
               std::to_string(artifact.created_epoch_seconds) + " " +
               std::to_string(artifact.expires_epoch_seconds) + " " + encodeText(artifact.note) + "\n",
           kWhat);
  }
  return response;
}

CiRunReport parseCiRunControlResponse(std::string_view response, std::string_view project_name) {
  constexpr std::string_view kWhat = "CI run";
  ResponseLines lines(response, kWhat);
  const auto header = lines.fields("ok", 3);
  CiRunReport report;
  report.server_epoch_seconds = parseNumber(header[1], kWhat);
  const std::uint64_t artifact_count = parseNumber(header[2], kWhat);
  if (artifact_count > kMaximumArtifacts) invalid(kWhat, "has an invalid artifact count");
  CiRunSummary summary = parseRunLine(lines, project_name, kWhat);
  report.run = std::move(summary.run);
  report.run.detail = decodeText(lines.fields("detail", 2)[1], kMaximumCiDetailBytes, kWhat);
  for (std::size_t index = 0; index < summary.completed_steps; ++index) {
    const auto fields = lines.fields("step", 6);
    if (parseNumber(fields[1], kWhat) != index) invalid(kWhat, "lists steps out of order");
    CiStepResult step;
    const auto [end, error] = std::from_chars(fields[2].data(), fields[2].data() + fields[2].size(), step.exit_code);
    if (error != std::errc{} || end != fields[2].data() + fields[2].size()) {
      invalid(kWhat, "has an invalid exit code");
    }
    step.timed_out = parseFlag(fields[3], kWhat);
    step.output_truncated = parseFlag(fields[4], kWhat);
    step.name = decodeText(fields[5], kMaximumStepNameBytes, kWhat);
    report.run.steps.push_back(std::move(step));
  }
  for (std::uint64_t index = 0; index < artifact_count; ++index) {
    const auto fields = lines.fields("artifact", 7);
    CiArtifactRecord artifact;
    artifact.name = std::string(fields[1]);
    if (!isValidCiArtifactName(artifact.name) ||
        std::any_of(report.run.artifacts.begin(), report.run.artifacts.end(),
                    [&](const CiArtifactRecord& seen) { return seen.name == artifact.name; })) {
      invalid(kWhat, "has an invalid or repeated artifact name");
    }
    artifact.bytes = parseNumber(fields[2], kWhat);
    if (fields[3] != "-") {
      if (!isValidSha256Hex(fields[3])) invalid(kWhat, "has an invalid artifact checksum");
      artifact.sha256 = std::string(fields[3]);
    }
    artifact.created_epoch_seconds = parseNumber(fields[4], kWhat);
    artifact.expires_epoch_seconds = parseNumber(fields[5], kWhat);
    artifact.note = decodeText(fields[6], kMaximumNoteBytes, kWhat);
    report.run.artifacts.push_back(std::move(artifact));
  }
  if (!lines.done()) invalid(kWhat, "has records beyond its declared counts");
  return report;
}

std::string formatCiInfoControlResponse(const CiInfoReport& report) {
  constexpr std::string_view kWhat = "CI run info";
  const auto orDash = [](const std::string& value) { return value.empty() ? std::string("-") : value; };
  // Reasons are sentences built by the server; one never needs more.
  const auto text = [](const std::string& value) { return encodeText(value.substr(0, kMaximumReasonBytes)); };
  if (report.runs.size() > kMaximumControlCiRuns) throw std::invalid_argument("too many CI runs for one response");
  std::string response =
      "ok " + std::to_string(report.server_epoch_seconds) + " " + std::to_string(report.runs.size()) + "\n";
  for (const auto& run : report.runs) {
    if (!isValidCiId(run.run_id) || (!run.rerun_of.empty() && !isValidCiId(run.rerun_of)) ||
        run.waits.size() > kMaximumCiJobs || run.linked.size() > kMaximumCiRunLinks)
      throw std::invalid_argument("a CI run's info cannot be represented in a control response");
    append(response,
           "info " + run.run_id + " " + std::to_string(run.queued_epoch_seconds) + " " +
               std::to_string(run.idle_seconds) + " " + orDash(run.rerun_of) + " " +
               std::to_string(run.linked.size()) + " " + std::to_string(run.waits.size()) + " " +
               (run.publication ? "1" : "0") + "\n",
           kWhat);
    if (run.publication)
      append(response,
             "publication " + std::to_string(run.publication->attempts) + " " +
                 std::to_string(run.publication->next_epoch_seconds) + " " + text(run.publication->error) + "\n",
             kWhat);
    for (const auto& other : run.linked)
      append(response, "linked " + other.run_id + " " + std::string(ciRunStatusName(other.status)) + "\n", kWhat);
    for (const auto& wait : run.waits) {
      if (wait.reasons.empty() || wait.reasons.size() > kMaximumReasons)
        throw std::invalid_argument("a waiting CI job cannot be represented in a control response");
      append(response,
             "wait " + wait.run_id + " " + orDash(wait.job) + " " + std::to_string(wait.queued_epoch_seconds) + " " +
                 std::to_string(wait.reasons.size()) + "\n",
             kWhat);
      for (const auto& reason : wait.reasons) {
        const auto runners = std::min(reason.runners.size(), kMaximumWaitRunners);
        append(response,
               "reason " + std::string(ciWaitKindName(reason.kind)) + " " + orDash(reason.run_id) + " " +
                   orDash(reason.job) + " " + (reason.labels.empty() ? "-" : formatCiLabelList(reason.labels)) + " " +
                   std::to_string(runners) + " " + text(reason.text) + "\n",
               kWhat);
        for (std::size_t index = 0; index < runners; ++index) {
          const auto& runner = reason.runners[index];
          append(response,
                 "runner " + runner.name + " " + runner.state + " " + std::to_string(runner.since_epoch_seconds) +
                     " " + orDash(runner.busy_with) + "\n",
                 kWhat);
        }
      }
    }
  }
  return response;
}

CiInfoReport parseCiInfoControlResponse(std::string_view response) {
  constexpr std::string_view kWhat = "CI run info";
  ResponseLines lines(response, kWhat);
  const auto runId = [&](std::string_view field, bool optional) {
    if (optional && field == "-") return std::string();
    if (!isValidCiId(field)) invalid(kWhat, "has an invalid run id");
    return std::string(field);
  };
  const auto jobName = [&](std::string_view field) {
    if (field == "-") return std::string();
    if (!isValidCiArtifactName(field)) invalid(kWhat, "has an invalid job name");
    return std::string(field);
  };
  const auto count = [&](std::string_view field, std::size_t maximum) {
    const auto value = parseNumber(field, kWhat);
    if (value > maximum) invalid(kWhat, "has an invalid count");
    return static_cast<std::size_t>(value);
  };
  const auto header = lines.fields("ok", 3);
  CiInfoReport report;
  report.server_epoch_seconds = parseNumber(header[1], kWhat);
  for (auto runs = count(header[2], kMaximumControlCiRuns); runs != 0; --runs) {
    const auto fields = lines.fields("info", 8);
    CiRunInfo run;
    run.run_id = runId(fields[1], false);
    if (findCiRunInfo(report, run.run_id) != nullptr) invalid(kWhat, "repeats a run");
    run.queued_epoch_seconds = parseNumber(fields[2], kWhat);
    run.idle_seconds = parseNumber(fields[3], kWhat);
    run.rerun_of = runId(fields[4], true);
    const auto linked = count(fields[5], kMaximumCiRunLinks);
    const auto waits = count(fields[6], kMaximumCiJobs);
    if (parseFlag(fields[7], kWhat)) {
      const auto state = lines.fields("publication", 4);
      run.publication = CiPublicationState{static_cast<unsigned>(count(state[1], 1000)), parseNumber(state[2], kWhat),
                                           decodeText(state[3], kMaximumReasonBytes, kWhat)};
    }
    for (std::size_t index = 0; index < linked; ++index) {
      const auto link = lines.fields("linked", 3);
      const auto status = ciRunStatusFromName(link[2]);
      if (!status) invalid(kWhat, "has an invalid run status");
      run.linked.push_back({runId(link[1], false), *status});
    }
    for (std::size_t index = 0; index < waits; ++index) {
      const auto item = lines.fields("wait", 5);
      CiJobWait wait;
      wait.run_id = runId(item[1], false);
      wait.job = jobName(item[2]);
      wait.queued_epoch_seconds = parseNumber(item[3], kWhat);
      const auto reasons = count(item[4], kMaximumReasons);
      if (reasons == 0) invalid(kWhat, "has a waiting job without a reason");
      for (std::size_t number = 0; number < reasons; ++number) {
        const auto line = lines.fields("reason", 7);
        CiWait reason;
        const auto kind = ciWaitKindFromName(line[1]);
        const auto labels = parseCiLabelList(line[4] == "-" ? std::string_view{} : line[4]);
        if (!kind || !labels) invalid(kWhat, "has an invalid reason");
        reason.kind = *kind;
        reason.run_id = runId(line[2], true);
        reason.job = jobName(line[3]);
        reason.labels = *labels;
        reason.text = decodeText(line[6], kMaximumReasonBytes, kWhat);
        for (auto runners = count(line[5], kMaximumWaitRunners); runners != 0; --runners) {
          const auto entry = lines.fields("runner", 5);
          if (!isValidClientId(entry[1]) || !isValidCiLabel(entry[2])) invalid(kWhat, "has an invalid runner");
          reason.runners.push_back({std::string(entry[1]), std::string(entry[2]), parseNumber(entry[3], kWhat),
                                    runId(entry[4], true)});
        }
        wait.reasons.push_back(std::move(reason));
      }
      run.waits.push_back(std::move(wait));
    }
    report.runs.push_back(std::move(run));
  }
  if (!lines.done()) invalid(kWhat, "has records beyond its declared counts");
  return report;
}

const CiRunInfo* findCiRunInfo(const CiInfoReport& report, std::string_view run_id) {
  const auto found = std::find_if(report.runs.begin(), report.runs.end(),
                                  [&](const CiRunInfo& run) { return run.run_id == run_id; });
  return found == report.runs.end() ? nullptr : &*found;
}

void applyCiRunInfo(const CiInfoReport& report, CiRunRecord& run) {
  if (const auto* info = findCiRunInfo(report, run.run_id)) {
    run.queued_epoch_seconds = info->queued_epoch_seconds;
    run.idle_seconds = info->idle_seconds;
    run.rerun_of = info->rerun_of;
  }
}

std::string ciPlacementNote(const CiRunPlacement& placement) {
  if ((placement.runner.empty() || placement.runner == kCiPrimaryRunnerName) && placement.attempt <= 1) {
    return std::string();
  }
  std::string where = placement.runner.empty() ? std::string("queued") : "on " + placement.runner;
  if (placement.attempt > 1) where += ", attempt " + std::to_string(placement.attempt);
  return where;
}

std::string strippedCiPlacementDetail(const std::string& detail, const CiRunPlacement& placement) {
  const std::string where = ciPlacementNote(placement);
  if (where.empty()) return detail;
  if (detail == where) return std::string();
  const std::string suffix = " (" + where + ")";
  if (detail.size() > suffix.size() && detail.compare(detail.size() - suffix.size(), suffix.size(), suffix) == 0) {
    return detail.substr(0, detail.size() - suffix.size());
  }
  return detail;  // truncated by the detail cap, or from a server that adds no note
}

std::string formatCiExecutionControlResponse(const CiRunRecord& run) {
  return "ok " + (run.execution ? formatCiExecutionReport(*run.execution) : "-") + "\n";
}

std::optional<CiExecutionReport> parseCiExecutionControlResponse(std::string_view response) {
  if (response == "ok -\n") return std::nullopt;
  if (!response.starts_with("ok ") || !response.ends_with('\n'))
    throw std::invalid_argument("malformed execution response");
  return parseCiExecutionReport(response.substr(3, response.size() - 4));
}

std::string formatCiPlacementControlResponse(const CiRunRecord& run) {
  if ((!run.runner.empty() && !isValidClientId(run.runner)) || run.attempt == 0) {
    throw std::invalid_argument("a CI run's placement cannot be represented in a control response");
  }
  return "ok " + (run.runner.empty() ? std::string("-") : run.runner) + " " + std::to_string(run.attempt) + "\n";
}

CiRunPlacement parseCiPlacementControlResponse(std::string_view response) {
  constexpr std::string_view kWhat = "CI placement";
  ResponseLines lines(response, kWhat);
  const auto fields = lines.fields("ok", 3);
  if (!lines.done()) invalid(kWhat, "has records beyond its declared counts");
  CiRunPlacement placement;
  if (fields[1] != "-") {
    if (!isValidClientId(fields[1])) invalid(kWhat, "names an invalid runner");
    placement.runner = std::string(fields[1]);
  }
  const std::uint64_t attempt = parseNumber(fields[2], kWhat);
  if (attempt == 0 || attempt > std::numeric_limits<unsigned>::max()) invalid(kWhat, "has an invalid attempt");
  placement.attempt = static_cast<unsigned>(attempt);
  return placement;
}

std::string formatCiJobsControlResponse(const CiJobsReport& report, bool with_roles) {
  if (!isValidCiId(report.parent_run_id) || report.jobs.size() > kMaximumCiJobs)
    throw std::invalid_argument("invalid workflow job report");
  std::string response = "ok " + report.parent_run_id + " " + std::to_string(report.jobs.size()) + "\n";
  std::set<std::string> names, ids;
  for (const auto& job : report.jobs) {
    if (!isValidCiArtifactName(job.name) || !isValidCiId(job.run_id) || job.run_id == report.parent_run_id ||
        !names.insert(job.name).second || !ids.insert(job.run_id).second ||
        job.runs_on.size() > kMaximumCiLabels ||
        !std::all_of(job.runs_on.begin(), job.runs_on.end(), [](const auto& label) { return isValidCiLabel(label); }) ||
        (!job.placement.runner.empty() && !isValidClientId(job.placement.runner)) || job.placement.attempt == 0)
      throw std::invalid_argument("invalid workflow job summary");
    append(response, "job " + job.name + " " + job.run_id + " " + std::string(ciRunStatusName(job.status)) +
        " " + (job.placement.runner.empty() ? "-" : job.placement.runner) + " " +
        std::to_string(job.placement.attempt) + " " +
        (job.runs_on.empty() ? "-" : formatCiLabelList(*parseCiLabelList(formatCiLabelList(job.runs_on)))) +
        (with_roles ? (job.optional ? " optional" : " required") : "") + "\n", "CI jobs");
  }
  return response;
}

CiJobsReport parseCiJobsControlResponse(std::string_view response, bool with_roles) {
  constexpr std::string_view what = "CI jobs";
  ResponseLines lines(response, what);
  const auto header = lines.fields("ok", 3);
  CiJobsReport report{std::string(header[1]), {}};
  const auto count = parseNumber(header[2], what);
  if (count > kMaximumCiJobs) invalid(what, "has too many jobs");
  for (std::uint64_t i = 0; i < count; ++i) {
    const auto fields = lines.fields("job", with_roles ? 8 : 7);
    if (with_roles && fields[7] != "optional" && fields[7] != "required") invalid(what, "has an invalid job role");
    const auto status = ciRunStatusFromName(fields[3]);
    const auto labels = parseCiLabelList(fields[6] == "-" ? "" : fields[6]);
    const auto attempt = parseNumber(fields[5], what);
    if (!status || !labels || (fields[6] != "-" && formatCiLabelList(*labels) != fields[6]) ||
        attempt == 0 || attempt > std::numeric_limits<unsigned>::max()) invalid(what, "has invalid job fields");
    report.jobs.push_back({std::string(fields[1]), std::string(fields[2]), *status,
        {fields[4] == "-" ? "" : std::string(fields[4]), static_cast<unsigned>(attempt)}, *labels,
        with_roles && fields[7] == "optional"});
  }
  if (!lines.done()) invalid(what, "has records beyond its declared count");
  (void)formatCiJobsControlResponse(report, with_roles);  // same identity and uniqueness checks in both directions
  return report;
}

std::string formatCiLogControlResponse(const CiLogChunk& chunk) {
  if (chunk.bytes.size() > kMaximumControlLogChunkBytes) {
    throw std::length_error("a CI log chunk exceeds the control response limit");
  }
  std::string response = "ok " + std::string(chunk.complete ? "end" : "more") + " " +
                         std::to_string(chunk.offset) + " " + std::to_string(chunk.bytes.size()) + "\n";
  if (!chunk.bytes.empty()) response += hexEncode(chunk.bytes) + "\n";
  return response;
}

CiLogChunk parseCiLogControlResponse(std::string_view response, std::uint64_t requested_offset) {
  constexpr std::string_view kWhat = "CI log";
  ResponseLines lines(response, kWhat);
  const auto header = lines.fields("ok", 4);
  if (header[1] != "more" && header[1] != "end") invalid(kWhat, "has an invalid state");
  CiLogChunk chunk;
  chunk.complete = header[1] == "end";
  chunk.offset = parseNumber(header[2], kWhat);
  if (chunk.offset != requested_offset) invalid(kWhat, "answers a different offset");
  const std::uint64_t size = parseNumber(header[3], kWhat);
  if (size > kMaximumControlLogChunkBytes) invalid(kWhat, "has an invalid chunk size");
  if (size != 0) {
    std::optional<std::string> bytes = hexDecode(lines.next(), static_cast<std::size_t>(size));
    if (!bytes.has_value() || bytes->size() != size) invalid(kWhat, "has a malformed chunk");
    chunk.bytes = std::move(*bytes);
  }
  if (!lines.done()) invalid(kWhat, "has records beyond its chunk");
  return chunk;
}

}  // namespace ckgit
