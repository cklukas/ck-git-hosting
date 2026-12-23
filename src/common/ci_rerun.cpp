// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_rerun.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "ckgit/ci_runner.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

// Everything decided about a re-run before anything is queued.
struct Decision {
  CiRerunPlan plan;
  CiRunRecord prior;
  // Set for a re-run of some jobs; without it the whole workflow is queued.
  std::optional<CiPreparedJob> definition;
  std::set<std::string> repeated;
  std::map<std::string, CiRunRecord> results;  // of the earlier run, by job
  std::vector<CiQueuedSister> sisters;
};

const CiArtifactRecord* declaredArtifact(const CiJob& job, const CiRunRecord& result) {
  if (!job.artifact) return nullptr;
  const auto found = std::find_if(result.artifacts.begin(), result.artifacts.end(), [&](const CiArtifactRecord& item) {
    return item.name == job.artifact->name && item.note.empty();
  });
  return found == result.artifacts.end() ? nullptr : &*found;
}

// Whether the bytes of a job's artifact are still stored.
bool artifactKept(const std::filesystem::path& state_root, const CiJob& job, const CiRunRecord& result) {
  const auto* artifact = declaredArtifact(job, result);
  if (artifact == nullptr) return false;
  const auto file = openCiArtifact(state_root, result.project_name, result.run_id, artifact->name);
  return file && file->size() == artifact->bytes;
}

// Adds every job that needs, directly or not, one of `jobs`.
void addDependents(const CiWorkflow& workflow, std::set<std::string>& jobs) {
  for (bool grown = true; grown;) {
    grown = false;
    for (const CiJob& job : workflow.jobs) {
      if (jobs.count(job.name)) continue;
      if (std::any_of(job.needs.begin(), job.needs.end(), [&](const auto& needed) { return jobs.count(needed) != 0; }))
        grown = jobs.insert(job.name).second;
    }
  }
}

Decision decide(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                const CiRerunRequest& request) {
  if (!isValidProjectName(request.project_name) || !isValidCiId(request.run_id))
    throw std::invalid_argument("invalid project name or run id");
  if (!isValidClientId(request.client_id)) throw std::invalid_argument("invalid client id");
  if (!request.new_run_id.empty() && !isValidCiId(request.new_run_id)) throw std::invalid_argument("invalid new run id");
  const auto prior = loadCiRun(state_root, request.project_name, request.run_id);
  if (!prior) throw std::runtime_error("CI run '" + request.run_id + "' was not found");
  if (!prior->parent_run_id.empty()) {
    throw std::runtime_error("CI run '" + request.run_id + "' is job " + prior->workflow_job + " of run " +
                             prior->parent_run_id + "; run that job of it again");
  }
  if (ciRunStatusIsActive(prior->status))
    throw std::runtime_error("cannot rerun active CI run '" + request.run_id + "'");

  Decision decision;
  decision.prior = *prior;
  decision.plan.original_run_id = prior->rerun_of.empty() ? prior->run_id : prior->rerun_of;
  if (request.scope == CiRerunScope::kRun) return decision;

  CiJobRequest job;
  job.job_id = prior->run_id;
  job.project_name = prior->project_name;
  job.ref = prior->ref;
  job.commit_id = prior->commit_id;
  auto preparation = prepareCiPublication(repository, job);
  if (!preparation.prepared) {
    if (request.scope == CiRerunScope::kJob) throw std::runtime_error(preparation.detail);
    return decision;  // it failed on that; so will the whole run, and say so
  }
  const CiWorkflow& workflow = preparation.prepared->workflow;
  const bool one_job = request.scope == CiRerunScope::kJob;
  if (one_job) {
    if (workflow.version != 2) throw std::runtime_error("--job rerun requires a version 2 multi-job workflow");
    if (std::none_of(workflow.jobs.begin(), workflow.jobs.end(),
                     [&](const CiJob& candidate) { return candidate.name == request.job_name; }))
      throw std::runtime_error("workflow has no job named '" + request.job_name + "'");
  }
  const auto parent = loadCiWorkflowParent(state_root, prior->project_name, prior->run_id);
  if (!parent && !one_job) {
    // One job, or a workflow that ended before its jobs were queued.
    if (prior->status == CiRunStatus::Success)
      throw std::runtime_error("CI run '" + request.run_id + "' succeeded; it has no failed job to run again");
    return decision;
  }
  if (parent) {
    const auto take = [&](const std::string& name, const std::string& id) {
      if (auto result = loadCiRun(state_root, prior->project_name, id)) decision.results.emplace(name, std::move(*result));
    };
    for (const auto& child : loadCiWorkflowJobs(state_root, prior->project_name, prior->run_id))
      take(child.workflow_job, child.job_id);
    for (const auto& reused : parent->reused_results) take(reused.job, reused.run_id);
    decision.sisters = parent->sisters;
  }
  // Results built against sister commits nobody recorded cannot be combined
  // with new ones: these would be built against others.
  const bool combinable = workflow.sisters.empty() || !decision.sisters.empty();

  const auto succeeded = [&](const std::string& name) {
    const auto found = decision.results.find(name);
    return found != decision.results.end() && found->second.status == CiRunStatus::Success;
  };
  const auto jobNamed = [&](const std::string& name) -> const CiJob& {
    return *std::find_if(workflow.jobs.begin(), workflow.jobs.end(), [&](const CiJob& each) { return each.name == name; });
  };
  const auto kept = [&](const std::string& name) {
    return succeeded(name) && artifactKept(state_root, jobNamed(name), decision.results.at(name));
  };
  const bool has_site = !preparation.prepared->is_release && preparation.prepared->is_default_branch &&
                        workflow.pages_path.has_value();
  auto& repeated = decision.repeated;
  std::set<std::string> not_reused;
  if (one_job) {
    repeated.insert(request.job_name);
    not_reused = repeated;
    addDependents(workflow, not_reused);
    if (has_site) not_reused.insert(workflow.pages_job);  // the site itself is not kept
  } else {
    if (!combinable) {
      throw std::runtime_error("CI run '" + request.run_id +
                               "' was queued by an earlier version that did not record the sister commits it built; "
                               "run the whole workflow again");
    }
    for (const auto& [name, result] : decision.results) {
      if (result.status != CiRunStatus::Success) repeated.insert(name);
    }
    if (repeated.empty()) {
      if (prior->status == CiRunStatus::Success)
        throw std::runtime_error("CI run '" + request.run_id + "' succeeded; it has no failed job to run again");
      // Every job succeeded but what they built could not be published: build
      // that again.
      for (const CiJob& each : workflow.jobs) {
        if (decision.results.count(each.name) && (each.artifact || (has_site && each.name == workflow.pages_job)))
          repeated.insert(each.name);
      }
      if (repeated.empty()) return decision;
    }
    if (has_site && decision.results.count(workflow.pages_job)) repeated.insert(workflow.pages_job);
    for (std::size_t before = 0; before != repeated.size();) {
      before = repeated.size();
      addDependents(workflow, repeated);
      for (const CiJob& each : workflow.jobs) {
        if (repeated.count(each.name)) {
          for (const auto& needed : each.needs_artifacts) {
            if (!kept(needed)) repeated.insert(needed);
          }
        } else if (preparation.prepared->is_release && each.artifact && succeeded(each.name) && !kept(each.name)) {
          repeated.insert(each.name);
        }
      }
    }
    not_reused = repeated;
  }

  for (const CiJob& each : workflow.jobs) {
    if (repeated.count(each.name)) {
      decision.plan.jobs.push_back(each.name);
      for (const auto& needed : each.needs_artifacts) {
        if (repeated.count(needed) || kept(needed)) continue;
        throw std::runtime_error("job '" + each.name + "' needs the artifact of job '" + needed + "', which run " +
                                 request.run_id + (succeeded(needed) ? " no longer has" : " did not build") +
                                 "; run the whole workflow again");
      }
    } else if (combinable && !not_reused.count(each.name) && succeeded(each.name) &&
               (!preparation.prepared->is_release || !each.artifact || kept(each.name))) {
      decision.plan.reused.push_back(CiJobRun{each.name, decision.results.at(each.name).run_id});
    } else if (!each.optional) {
      decision.plan.publishes = false;
    }
  }
  decision.definition = std::move(*preparation.prepared);
  return decision;
}

}  // namespace

CiRerunPlan planCiRerun(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                        const CiRerunRequest& request) {
  return decide(state_root, repository, request).plan;
}

CiRerun rerunCi(const std::filesystem::path& state_root, const std::filesystem::path& repository,
                const CiRerunRequest& request) {
  if (isValidProjectName(request.project_name) && !isProjectCiEnabled(state_root, request.project_name))
    throw std::runtime_error("CI is not enabled for project '" + request.project_name + "'");
  auto decision = decide(state_root, repository, request);
  CiJobRequest parent;
  parent.job_id = request.new_run_id.empty() ? nextCiId(state_root) : request.new_run_id;
  parent.project_name = decision.prior.project_name;
  parent.ref = decision.prior.ref;
  parent.commit_id = decision.prior.commit_id;
  parent.client_id = request.client_id;
  parent.queued_epoch_seconds = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  parent.auto_cancel = false;
  parent.rerun_of = decision.plan.original_run_id;
  parent.origin = request.origin;
  CiRerun rerun{parent.job_id, decision.plan};
  if (!decision.definition) {
    enqueueCiWorkflow(state_root, repository, parent);
    return rerun;
  }

  parent.sisters = decision.sisters;
  if (parent.sisters.empty()) {
    const auto preparation = prepareCiJob(repository, parent, true);
    if (!preparation.prepared) throw std::runtime_error(preparation.detail);
    parent.sisters = preparation.prepared->job.sisters;
  }
  parent.reused_results = decision.plan.reused;
  std::map<std::string, std::string> ids;
  const auto new_ids = nextCiIds(state_root, decision.plan.jobs.size());
  for (std::size_t index = 0; index < new_ids.size(); ++index) ids.emplace(decision.plan.jobs[index], new_ids[index]);
  std::vector<CiJobRequest> children;
  for (const CiJob& job : decision.definition->workflow.jobs) {
    if (!decision.repeated.count(job.name)) continue;
    auto child = ciWorkflowChildRequest(repository, parent, job, ids.at(job.name));
    // A job that was asked for by name decides the result even when the
    // workflow marks it optional, and is never skipped.
    if (request.scope == CiRerunScope::kJob) child.optional = false;
    for (const auto& needed : job.needs) {
      if (const auto sibling = ids.find(needed); sibling != ids.end()) child.needs.push_back(sibling->second);
    }
    for (const auto& needed : job.needs_artifacts) {
      const auto sibling = ids.find(needed);
      child.artifact_sources.push_back(
          CiJobRun{needed, sibling != ids.end() ? sibling->second : decision.results.at(needed).run_id});
    }
    children.push_back(std::move(child));
  }
  enqueueCiWorkflowJobs(state_root, parent, children);
  return rerun;
}

std::vector<CiRunRecord> listCiRerunChain(const std::filesystem::path& state_root, std::string_view project,
                                          std::string_view run_id) {
  constexpr std::size_t kScanned = 512;
  const auto run = loadCiRun(state_root, project, run_id);
  if (!run) return {};
  const std::string original = run->rerun_of.empty() ? run->run_id : run->rerun_of;
  auto chain = loadCiRuns(state_root, project, kScanned, true);
  std::erase_if(chain, [&](const CiRunRecord& other) {
    return other.run_id != original && other.run_id != run->run_id && other.rerun_of != original;
  });
  const auto add = [&](const std::string& id) {
    if (std::any_of(chain.begin(), chain.end(), [&](const CiRunRecord& known) { return known.run_id == id; })) return;
    if (auto other = loadCiRun(state_root, project, id)) chain.push_back(std::move(*other));
  };
  add(run->run_id);
  add(original);
  std::sort(chain.begin(), chain.end(),
            [](const CiRunRecord& a, const CiRunRecord& b) { return a.run_id < b.run_id; });
  return chain;
}

}  // namespace ckgit
