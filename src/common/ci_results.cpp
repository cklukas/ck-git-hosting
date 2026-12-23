// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_results.hpp"
#include "ckgit/archive.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

#include "ckgit/hash.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error("ci results: " + message); }

std::uint64_t nowEpoch() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

bool isValidUploadName(CiUploadKind kind, std::string_view name) {
  if (kind == CiUploadKind::kPages) return name == kCiPagesUploadName;
  return isValidCiArtifactName(name) && name != "release";
}

std::string stem(CiUploadKind kind, std::string_view name) {
  return std::string(ciUploadKindName(kind)) + "-" + std::string(name);
}

// The run's staging directory, without creating anything.
std::filesystem::path incomingPath(const std::filesystem::path& state_root, std::string_view project,
                                   std::string_view run_id) {
  if (!isValidProjectName(project) || !isValidCiId(run_id)) fail("invalid project or run id");
  return validatedMetadataRoot(state_root) / "ci" / "runs" / std::string(project) / std::string(run_id) /
         "incoming";
}

std::string serializeMeta(const CiStagedUpload& upload) {
  return "schema_version=1\n"
         "kind=" + std::string(ciUploadKindName(upload.kind)) + "\n"
         "name=" + upload.name + "\n"
         "total=" + std::to_string(upload.total) + "\n"
         "sha256=" + upload.sha256 + "\n";
}

std::optional<std::uint64_t> parseNumber(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
  return value;
}

std::optional<CiStagedUpload> readMeta(const std::filesystem::path& file) {
  std::error_code error;
  const auto size = std::filesystem::file_size(file, error);
  if (error || size > 4096 || std::filesystem::is_symlink(std::filesystem::symlink_status(file, error))) {
    return std::nullopt;
  }
  std::ifstream in(file, std::ios::binary);
  std::string line;
  std::vector<std::string> lines;
  while (std::getline(in, line)) lines.push_back(line);
  if (lines.size() != 5 || lines[0] != "schema_version=1") return std::nullopt;
  const auto field = [&lines](std::size_t index, std::string_view key) -> std::optional<std::string> {
    if (lines[index].rfind(key, 0) != 0) return std::nullopt;
    return lines[index].substr(key.size());
  };
  const auto kind_text = field(1, "kind=");
  const auto name = field(2, "name=");
  const auto total_text = field(3, "total=");
  const auto sha = field(4, "sha256=");
  if (!kind_text || !name || !total_text || !sha) return std::nullopt;
  const auto kind = ciUploadKindFromName(*kind_text);
  const auto total = parseNumber(*total_text);
  if (!kind || !total || !isValidUploadName(*kind, *name) || !isValidSha256Hex(*sha)) return std::nullopt;
  CiStagedUpload upload;
  upload.kind = *kind;
  upload.name = *name;
  upload.total = *total;
  upload.sha256 = *sha;
  const std::filesystem::path part = file.parent_path() / (stem(*kind, *name) + ".part");
  const auto held = std::filesystem::file_size(part, error);
  upload.held = error ? 0 : held;
  return upload;
}

void writeFileAtomic(const std::filesystem::path& file, const std::string& content) {
  std::random_device device;
  const std::filesystem::path staging =
      file.parent_path() / (".staging-" + std::to_string(::getpid()) + "-" + std::to_string(device()));
  const int fd = ::open(staging.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) fail("could not stage an upload record");
  std::size_t offset = 0;
  while (offset < content.size()) {
    const ssize_t written = ::write(fd, content.data() + offset, content.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) {
      ::close(fd);
      ::unlink(staging.c_str());
      fail("could not write an upload record");
    }
    offset += static_cast<std::size_t>(written);
  }
  if (::fsync(fd) != 0) {
    ::close(fd);
    ::unlink(staging.c_str());
    fail("could not persist an upload record");
  }
  ::close(fd);
  if (::rename(staging.c_str(), file.c_str()) != 0) {
    ::unlink(staging.c_str());
    fail("could not commit an upload record");
  }
  const int parent = ::open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (parent < 0) fail("could not open upload record directory");
  const int persisted = ::fsync(parent);
  ::close(parent);
  if (persisted != 0) fail("could not persist upload record directory");
}

void syncPath(const std::filesystem::path& path, bool directory) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (directory ? O_DIRECTORY : 0));
  if (fd < 0) fail("could not open a stored output");
  const int persisted = ::fsync(fd);
  ::close(fd);
  if (persisted != 0) fail("could not make a stored output durable");
}

// Takes a complete, verified staged upload into `destination`. Returns an
// empty string on success, else the note to record instead of the bytes. The
// bytes, and then their name, are on the disk before the caller writes the
// record that vouches for them.
std::string takeStaged(const std::map<std::string, CiStagedUpload>& staged, const std::filesystem::path& incoming,
                       CiUploadKind kind, const std::string& name, const std::filesystem::path& destination,
                       std::uint64_t* bytes, std::string* sha256) {
  const auto found = staged.find(stem(kind, name));
  if (found == staged.end()) return "the output was never uploaded";
  const CiStagedUpload& upload = found->second;
  if (upload.held != upload.total) return "the upload was incomplete";
  const std::filesystem::path part = incoming / (stem(kind, name) + ".part");
  const std::string actual = sha256HexOfFile(part);
  if (actual != upload.sha256) return "the upload failed its checksum";
  syncPath(part, false);
  std::error_code error;
  std::filesystem::rename(part, destination, error);
  if (error) return "the upload could not be stored";
  ::chmod(destination.c_str(), 0600);
  syncPath(destination.parent_path(), true);
  *bytes = upload.total;
  *sha256 = actual;
  return {};
}

std::string firstLine(const std::string& text) {
  const std::size_t newline = text.find('\n');
  std::string line = newline == std::string::npos ? text : text.substr(0, newline);
  if (line.size() > kMaximumCiDetailBytes) line.resize(kMaximumCiDetailBytes);
  return line;
}

// What a ref names now: the object itself and, for a tag object, its commit.
// Empty when the ref does not exist.
std::vector<std::string> refTargets(const std::filesystem::path& repository, const std::string& ref) {
  std::vector<std::string> targets;
  ProcessOptions options;
  options.timeout = std::chrono::seconds(10);
  options.output_limit = 4096;
  for (const std::string& suffix : {std::string(), std::string("^{commit}")}) {
    const ProcessResult found = runProcess({"git", "--no-optional-locks", "--git-dir", repository.string(), "rev-parse",
                                            "--verify", "--quiet", "--end-of-options", ref + suffix}, options);
    if (found.timed_out) fail("reading " + ref + " took too long");
    if (found.exit_code != 0) continue;
    std::string id = found.output.substr(0, found.output.find('\n'));
    if (isValidObjectId(id)) targets.push_back(std::move(id));
  }
  return targets;
}

// Whether a tag still names the commit a run built. Only then may the run
// decide what the tag's release is: the tag may have moved on, or be gone.
bool tagStillAt(const CiCommitPolicy& policy, const std::string& tag, const std::string& commit) {
  if (policy.repository.empty()) return true;  // nothing to compare with
  const auto now = refTargets(policy.repository, "refs/tags/" + tag);
  return std::find(now.begin(), now.end(), commit) != now.end();
}

// The run whose turn a run's site takes: a re-run publishes in place of the run
// it repeats, so it never replaces the site of a run that came after that one.
std::string siteRank(const std::filesystem::path& state_root, const std::string& project, const std::string& run_id) {
  const auto run = loadCiRun(state_root, project, run_id);
  return run && !run->rerun_of.empty() ? run->rerun_of : run_id;
}

// The message of an annotated tag object, for release notes. Empty for a
// lightweight tag or on any error.
std::string readTagNotes(const std::filesystem::path& repository, const std::string& id) {
  if (repository.empty()) return {};
  ProcessOptions options;
  options.timeout = std::chrono::seconds(10);
  options.output_limit = 64 * 1024;
  const ProcessResult type = runProcess({"git", "--git-dir", repository.string(), "cat-file", "-t", id}, options);
  if (type.exit_code != 0 || type.timed_out) return {};
  std::string kind = type.output;
  while (!kind.empty() && (kind.back() == '\n' || kind.back() == '\r')) kind.pop_back();
  if (kind != "tag") return {};
  const ProcessResult object = runProcess({"git", "--git-dir", repository.string(), "cat-file", "-p", id}, options);
  if (object.exit_code != 0 || object.timed_out) return {};
  const std::size_t blank = object.output.find("\n\n");
  if (blank == std::string::npos) return {};
  std::string notes = object.output.substr(blank + 2);
  while (!notes.empty() && notes.back() == '\n') notes.pop_back();
  if (notes.size() > kMaximumReleaseNotesBytes) notes.resize(kMaximumReleaseNotesBytes);
  return notes;
}

}  // namespace

std::uint64_t appendCiStagedUpload(const std::filesystem::path& state_root, std::string_view project,
                                   std::string_view run_id, CiUploadKind kind, std::string_view name,
                                   std::uint64_t total, std::string_view sha256, std::uint64_t offset,
                                   std::string_view bytes, std::uint64_t max_total) {
  if (!isValidUploadName(kind, name) || !isValidSha256Hex(sha256)) fail("invalid upload name or checksum");
  if (total > max_total) fail("the upload exceeds the size cap");
  if (bytes.size() > kMaximumCiUploadChunkBytes) fail("an upload chunk is too large");
  if (offset > total || bytes.size() > total - offset) fail("an upload chunk runs past the announced size");
  const std::filesystem::path incoming = prepareCiIncomingDirectory(state_root, project, run_id);
  const std::string base = stem(kind, name);
  const std::filesystem::path meta_path = incoming / (base + ".ini");
  const std::filesystem::path part = incoming / (base + ".part");
  std::optional<CiStagedUpload> meta = readMeta(meta_path);
  const bool same = meta.has_value() && meta->total == total && meta->sha256 == sha256;
  if (!same) {
    // A new upload (or a fresh one replacing an earlier attempt) starts at 0.
    if (offset != 0) fail("an upload must start at offset 0");
    std::error_code error;
    std::filesystem::remove(part, error);
    CiStagedUpload fresh;
    fresh.kind = kind;
    fresh.name = std::string(name);
    fresh.total = total;
    fresh.sha256 = std::string(sha256);
    writeFileAtomic(meta_path, serializeMeta(fresh));
    meta = fresh;
    meta->held = 0;
  }
  // A chunk the server already holds (a retry after a lost reply) is ignored;
  // the caller continues from the returned offset.
  if (offset < meta->held) return meta->held;
  if (offset > meta->held) fail("an upload chunk skips bytes the server does not hold");
  if (bytes.empty()) return meta->held;
  const int fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) fail("could not open a staged upload");
  std::size_t written_total = 0;
  while (written_total < bytes.size()) {
    const ssize_t written = ::write(fd, bytes.data() + written_total, bytes.size() - written_total);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) {
      ::close(fd);
      fail("could not write a staged upload");
    }
    written_total += static_cast<std::size_t>(written);
  }
  ::close(fd);
  return meta->held + bytes.size();
}

void stageCiFile(const std::filesystem::path& state_root, std::string_view project, std::string_view run_id,
                 CiUploadKind kind, std::string_view name, const std::filesystem::path& file, bool share) {
  if (!isValidUploadName(kind, name)) fail("invalid upload name");
  const std::filesystem::path incoming = prepareCiIncomingDirectory(state_root, project, run_id);
  const std::string base = stem(kind, name);
  const std::filesystem::path part = incoming / (base + ".part");
  // Never write into what an earlier attempt staged: it may be a second name of
  // a stored bundle.
  std::error_code error;
  std::filesystem::remove(part, error);
  if (!share || ::link(file.c_str(), part.c_str()) != 0) {
    std::filesystem::copy_file(file, part, std::filesystem::copy_options::overwrite_existing);
    ::chmod(part.c_str(), 0600);
  }
  CiStagedUpload upload;
  upload.kind = kind;
  upload.name = std::string(name);
  upload.total = std::filesystem::file_size(part);
  upload.sha256 = sha256HexOfFile(part);
  writeFileAtomic(incoming / (base + ".ini"), serializeMeta(upload));
}

std::vector<CiStagedUpload> listCiStagedUploads(const std::filesystem::path& state_root, std::string_view project,
                                                std::string_view run_id) {
  std::vector<CiStagedUpload> uploads;
  const std::filesystem::path incoming = incomingPath(state_root, project, run_id);
  std::error_code error;
  if (!std::filesystem::is_directory(incoming, error)) return uploads;
  for (const auto& entry : std::filesystem::directory_iterator(incoming, error)) {
    const std::string file = entry.path().filename().string();
    if (file.size() <= 4 || file.compare(file.size() - 4, 4, ".ini") != 0) continue;
    if (std::optional<CiStagedUpload> upload = readMeta(entry.path())) uploads.push_back(std::move(*upload));
  }
  std::sort(uploads.begin(), uploads.end(), [](const CiStagedUpload& a, const CiStagedUpload& b) {
    return std::make_pair(a.kind, a.name) < std::make_pair(b.kind, b.name);
  });
  return uploads;
}

// The job itself failed, as opposed to being cancelled or never having run.
static bool isFailedJob(CiRunStatus status) {
  return status == CiRunStatus::Failure || status == CiRunStatus::Timeout;
}

void discardCiStagedUploads(const std::filesystem::path& state_root, std::string_view project,
                            std::string_view run_id) {
  std::error_code error;
  std::filesystem::remove_all(incomingPath(state_root, project, run_id), error);
}

std::vector<CiNeededArtifact> ciNeededArtifacts(const std::filesystem::path& state_root, const CiJobRequest& job,
                                                const CiWorkflow& workflow) {
  // Queued by a version that did not record the sources: they are among the
  // jobs this one waited for.
  std::map<std::string, std::string> sources;
  for (const auto& source : job.artifact_sources) sources[source.job] = source.run_id;
  if (sources.empty()) {
    for (const auto& id : job.needs)
      if (const auto needed = loadCiRun(state_root, job.project_name, id)) sources[needed->workflow_job] = id;
  }
  std::vector<CiNeededArtifact> artifacts;
  std::set<std::string> listed;
  for (const CiJob& declared : workflow.jobs) {
    for (const std::string& needed : declared.needs_artifacts) {
      if (!listed.insert(needed).second) continue;
      const auto source = sources.find(needed);
      const auto run = source == sources.end() ? std::nullopt : loadCiRun(state_root, job.project_name, source->second);
      if (!run || run->workflow_job != needed) throw std::runtime_error("the run of job '" + needed + "' is not known");
      const auto artifact = std::find_if(run->artifacts.begin(), run->artifacts.end(),
                                         [](const CiArtifactRecord& item) { return item.note.empty(); });
      if (artifact == run->artifacts.end()) {
        const auto why = run->artifacts.empty() ? std::string("it stored none") : run->artifacts.front().note;
        throw std::runtime_error("job '" + needed + "' has no artifact to take: " + why);
      }
      artifacts.push_back({needed, run->run_id, artifact->name, artifact->bytes, artifact->sha256});
    }
  }
  return artifacts;
}

CiRunRecord commitCiRun(const CiCommitPolicy& policy, const CiPreparedJob& prepared, CiRunRecord record,
                        const std::vector<CiDeclaredOutput>& outputs,
                        const std::optional<std::filesystem::path>& site_dir) {
  const std::string& project = prepared.job.project_name;
  const std::string& run_id = prepared.job.job_id;
  const bool child = !prepared.job.parent_run_id.empty();
  // A workflow is committed when all its jobs have been: its record has the
  // result already, and this adds what publishing it led to.
  const bool publication = prepared.workflow.version == 2 && !child;
  if (!publication) {
    // The first final result stands. Nothing of a later one is stored.
    const auto known = loadCiRun(policy.state_root, project, run_id);
    if (known && !ciRunStatusIsActive(known->status)) {
      discardCiStagedUploads(policy.state_root, project, run_id);
      return *known;
    }
  }
  if (child) {
    const auto parent_dir = prepareCiRunDirectory(policy.state_root, project, prepared.job.parent_run_id);
    if (std::filesystem::exists(parent_dir / "outputs-committed")) fail("workflow outputs are already finalized");
    writeFileAtomic(parent_dir / "outputs-pending", "pending\n");
  }
  record.parent_run_id = prepared.job.parent_run_id;
  record.workflow_job = prepared.job.workflow_job;
  if (child && (prepared.workflow.version != 2 || prepared.workflow.jobs.size() != 1 ||
                prepared.workflow.jobs.front().name != prepared.job.workflow_job))
    fail("child result must belong to exactly one assigned workflow job");
  const std::filesystem::path incoming = incomingPath(policy.state_root, project, run_id);
  // A local child's source tree disappears when its job ends. Preserve its
  // site as the same staged archive a remote runner uploads, for the parent.
  if (child && record.status == CiRunStatus::Success && site_dir && prepared.workflow.pages_path &&
      !prepared.is_release && prepared.is_default_branch) {
    prepareCiIncomingDirectory(policy.state_root, project, run_id);
    const auto archive = incoming / "site-local.tar";
    TarPackOptions options;
    options.timeout = std::chrono::seconds(600);
    options.max_bytes = kMaximumPagesSiteBytes;
    options.max_entries = kMaximumPagesEntries + 1;  // include TAR's root directory
    options.skip_non_regular = true;
    options.should_continue = [&] { return !isCiCancelRequested(policy.state_root, project, run_id); };
    try {
      packRegularTreeTar(*site_dir, {"."}, archive, options);
      if (!isCiCancelRequested(policy.state_root, project, run_id))
        stageCiFile(policy.state_root, project, run_id, CiUploadKind::kPages, kCiPagesUploadName, archive);
    } catch (...) {
      std::error_code ignored;
      std::filesystem::remove(archive, ignored);
      if (!isCiCancelRequested(policy.state_root, project, run_id)) throw;
      // Continue to the cancellation finalization below, without a site.
    }
    std::error_code ignored;
    std::filesystem::remove(archive, ignored);
  }
  std::map<std::string, CiStagedUpload> staged;
  for (CiStagedUpload& upload : listCiStagedUploads(policy.state_root, project, run_id)) {
    const std::string key = stem(upload.kind, upload.name);
    staged.emplace(key, std::move(upload));
  }
  // Honour a cancellation received after the last step, including remote
  // runners that report success before receiving their next heartbeat reply.
  // A workflow that did not succeed keeps its result: it publishes nothing that
  // a cancellation could still prevent.
  if ((!publication || record.status == CiRunStatus::Success) &&
      isCiCancelRequested(policy.state_root, project, run_id)) {
    record.status = CiRunStatus::Cancelled;
    record.detail = "cancelled before publishing results";
  }
  const bool success = record.status == CiRunStatus::Success;
  record.artifacts.clear();

  // CI artifacts: each was the output of a job that ended the way its artifact
  // is kept for, so it is kept whatever a later job did. What a failed job left
  // is never part of a release.
  const bool failed = isFailedJob(record.status);
  for (const CiDeclaredOutput& output : outputs) {
    if ((output.release && !child) || (child && !success && !failed) ||
        !isValidCiArtifactName(output.name) || output.name == "release") continue;
    if (child) {
      const auto& artifact = prepared.workflow.jobs.front().artifact;
      // A failed job's output that the workflow does not keep, or that claims
      // to be a release asset, is left out; its result still counts.
      if (failed && (!artifact || !ciConditionHolds(artifact->condition, failed) || output.release)) continue;
      if (!artifact || artifact->name != output.name || output.release != (prepared.is_release && !failed))
        fail("child reported an undeclared output");
    }
    try {
      CiArtifactRecord stored;
      stored.name = output.name;
      stored.created_epoch_seconds = nowEpoch();
      unsigned days = output.retention_days == 0 ? policy.artifact_retention_days : output.retention_days;
      if (policy.artifact_max_retention_days != 0 && days > policy.artifact_max_retention_days) {
        days = policy.artifact_max_retention_days;
      }
      // A job's copy of a release asset expires like any artifact; the release
      // holds the bytes in its own right.
      stored.expires_epoch_seconds = stored.created_epoch_seconds + static_cast<std::uint64_t>(days) * 86400ull;
      stored.note = output.note;
      if (stored.note.empty()) {
        const std::filesystem::path dir = prepareCiArtifactDirectory(policy.state_root, project, run_id);
        stored.note = takeStaged(staged, incoming, output.release ? CiUploadKind::kAsset : CiUploadKind::kArtifact, output.name,
                                 dir / (output.name + ".tar"), &stored.bytes, &stored.sha256);
      }
      writeCiArtifactRecord(policy.state_root, project, run_id, stored);
      record.artifacts.push_back(stored);
    } catch (const std::exception&) {
      // A failed artifact never fails the run; it simply is not listed.
    }
  }

  // A successful tag build publishes the tag's release, whole or not at all. One
  // that did not succeed publishes nothing, and removes only a release that the
  // tag has outgrown: one of another commit, when the tag now names this one.
  if (prepared.is_release && !child) {
    const auto& tag = prepared.release_tag;
    const auto& commit = prepared.job.commit_id;
    if (success) {
      try {
        const auto staging = prepareCiRunDirectory(policy.state_root, project, run_id) / "release-staging";
        std::error_code error;
        std::filesystem::remove_all(staging, error);
        if (!std::filesystem::create_directory(staging, error)) fail("could not stage the release");
        std::filesystem::permissions(staging, std::filesystem::perms::owner_all);
        struct Cleanup {
          const std::filesystem::path& path;
          ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
        } cleanup{staging};
        CiReleaseRecord release;
        release.tag = tag;
        release.commit_id = commit;
        for (const CiDeclaredOutput& output : outputs) {
          if (!output.release || !isValidCiArtifactName(output.name) || output.name == "release") continue;
          CiArtifactRecord stored;
          stored.name = output.name;
          stored.created_epoch_seconds = nowEpoch();
          stored.expires_epoch_seconds = 0;  // durable
          stored.note = output.note;
          if (stored.note.empty()) {
            stored.note = takeStaged(staged, incoming, CiUploadKind::kAsset, output.name,
                                     staging / (output.name + ".tar"), &stored.bytes, &stored.sha256);
          }
          if (publication && !stored.note.empty()) fail("incomplete release: " + stored.note);
          release.assets.push_back(stored);
        }
        release.created_epoch_seconds = nowEpoch();
        release.notes = readTagNotes(policy.repository, commit);
        if (publishCiRelease(policy.state_root, project, release, staging,
                             [&] { return tagStillAt(policy, tag, commit); })) {
          for (const auto& asset : release.assets) record.artifacts.push_back(asset);
        } else {
          record.detail = firstLine(record.detail + " (no release: the tag " + tag +
                                    " no longer points at this commit)");
        }
      } catch (const std::exception& publish_error) {
        if (publication) throw;  // tried again, a limited number of times
        record.status = CiRunStatus::Error;
        record.detail = firstLine(std::string("steps passed but the release could not be published: ") +
                                  publish_error.what());
      }
    } else {
      try {
        removeCiReleaseIf(policy.state_root, project, tag, [&](const CiReleaseRecord& release) {
          return release.commit_id != commit && !policy.repository.empty() && tagStillAt(policy, tag, commit);
        });
      } catch (const std::exception&) {
        // Tried again by the next build of the tag.
      }
    }
  }

  // The Pages site of a successful default-branch build.
  if (success && !child && !prepared.is_release && prepared.is_default_branch && prepared.workflow.pages_path.has_value() &&
      !policy.pages_root.empty()) {
    try {
      std::optional<std::filesystem::path> site = site_dir;
      if (!site.has_value() && staged.count(stem(CiUploadKind::kPages, kCiPagesUploadName)) != 0) {
        // A remote runner's site arrives as one tar: verify and unpack it
        // inside the private staging directory, then publish from there.
        const std::filesystem::path bundle = incoming / "site.tar";
        std::uint64_t bytes = 0;
        std::string sha;
        const std::string note = takeStaged(staged, incoming, CiUploadKind::kPages, kCiPagesUploadName, bundle,
                                            &bytes, &sha);
        if (!note.empty()) throw std::runtime_error(note);
        const std::filesystem::path tree = incoming / "site";
        std::error_code error;
        std::filesystem::remove_all(tree, error);
        TarExtractOptions options;
        options.max_archive_bytes = kMaximumPagesSiteBytes;
        options.max_bytes = kMaximumPagesSiteBytes;
        options.max_file_bytes = kMaximumPagesFileBytes;
        options.max_entries = kMaximumPagesEntries + 1;  // TAR root entry
        options.timeout = std::chrono::seconds(600);
        extractRegularTreeTar(bundle, tree, options);
        site = tree;
      }
      if (site.has_value()) {
        // A newer run's site is already live: a slow, requeued or repeated
        // older run must never roll the site back. Run ids sort by queue time.
        const std::optional<std::string> current = currentPagesVersion(policy.pages_root, project);
        if (current.has_value() && siteRank(policy.state_root, project, *current) >
                                       siteRank(policy.state_root, project, run_id)) {
          record.detail = firstLine(record.detail + " (a newer Pages site is already live)");
        } else {
          publishPagesSite(policy.pages_root, project, run_id, *site, policy.pages_keep_versions);
        }
      }
    } catch (const std::exception& publish_error) {
      // A build whose steps all passed but whose site failed to publish would
      // otherwise report success while the live site silently stayed on its
      // previous version. Fail the run so the broken publish is never hidden.
      record.status = CiRunStatus::Error;
      record.detail =
          firstLine(std::string("steps passed but the Pages site failed to publish: ") + publish_error.what());
    }
  }

  if (!child || !success || prepared.is_release || !prepared.workflow.pages_path)
    discardCiStagedUploads(policy.state_root, project, run_id);
  if (publication) {
    completeCiPublication(policy.state_root, record);
    return record;
  }
  if (writeCiRunRecord(policy.state_root, record) != CiRecordWrite::kStored) {
    if (auto known = loadCiRun(policy.state_root, project, run_id)) return *known;
  }
  // A cancel marker never outlives the run it targeted.
  try {
    clearCiCancel(policy.state_root, project, run_id);
  } catch (const std::exception&) {
  }
  return record;
}

namespace {

// A stored workflow whose parts contradict each other, or the commit's
// definition. Trying again cannot help.
class UnpublishableWorkflow : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

[[noreturn]] void contradiction(const std::string& message) {
  throw UnpublishableWorkflow("ci results: " + message);
}

constexpr char kPublicationStateName[] = "publication.ini";

std::uint64_t pauseBeforeAttempt(unsigned next_attempt) {
  // Attempts 2 to 6; together they span about 18 minutes, during which later
  // runs of the branch wait.
  constexpr std::uint64_t kPauses[] = {10, 30, 120, 300, 600};
  static_assert(std::size(kPauses) + 1 == kMaximumCiPublicationAttempts);
  return kPauses[std::min<std::size_t>(next_attempt - 2, std::size(kPauses) - 1)];
}

// One attempt at publishing a finished workflow, when one is due. Returns the
// stored record once the workflow is settled, published or not; nothing while
// a job is still running or the next attempt is still to come. `problem` says
// what went wrong in this attempt.
std::optional<CiRunRecord> publishWorkflow(const CiCommitPolicy& policy, const CiJobRequest& parent,
                                           std::string* problem) {
  const auto& project = parent.project_name;
  const auto& id = parent.job_id;
  refreshCiWorkflowGroups(policy.state_root);
  const auto summary = loadCiRun(policy.state_root, project, id);
  if (!summary || ciRunStatusIsActive(summary->status)) return std::nullopt;
  const bool cancelled = isCiCancelRequested(policy.state_root, project, id);
  const auto state = loadCiPublicationState(policy.state_root, project, id);
  const std::uint64_t now = nowEpoch();
  // A time further ahead than any pause was written under another clock.
  if (state && !cancelled && state->next_epoch_seconds > now &&
      state->next_epoch_seconds - now <= pauseBeforeAttempt(kMaximumCiPublicationAttempts))
    return std::nullopt;
  bool lasting = false;
  try {
    const auto prepared = prepareCiPublication(policy.repository, parent);
    if (!prepared.prepared) fail(prepared.detail);
    return finalizeCiWorkflowResults(policy, *prepared.prepared);
  } catch (const UnpublishableWorkflow& error) {
    lasting = true;
    *problem = firstLine(error.what());
  } catch (const std::exception& error) {
    *problem = firstLine(error.what());
  }
  if (cancelled) {
    abandonCiPublication(policy.state_root, project, id, CiRunStatus::Cancelled, "cancelled before publishing results");
    return loadCiRun(policy.state_root, project, id);
  }
  const unsigned attempts = (state ? state->attempts : 0) + 1;
  if (lasting || attempts >= kMaximumCiPublicationAttempts) {
    abandonCiPublication(policy.state_root, project, id, CiRunStatus::Error,
                         "the results could not be published: " + *problem);
    *problem = "gave up publishing: " + *problem;
    return loadCiRun(policy.state_root, project, id);
  }
  writeFileAtomic(prepareCiRunDirectory(policy.state_root, project, id) / kPublicationStateName,
                  "schema_version=1\nattempts=" + std::to_string(attempts) +
                      "\nnext_epoch=" + std::to_string(now + pauseBeforeAttempt(attempts + 1)) +
                      "\nerror_hex=" + hexEncode(*problem) + "\n");
  return std::nullopt;
}

}  // namespace

std::optional<CiPublicationState> loadCiPublicationState(const std::filesystem::path& state_root,
                                                         std::string_view project, std::string_view run_id) {
  if (!isValidProjectName(project) || !isValidCiId(run_id)) return std::nullopt;
  const auto file = validatedMetadataRoot(state_root) / "ci" / "runs" / std::string(project) / std::string(run_id) /
                    kPublicationStateName;
  std::error_code error;
  const auto size = std::filesystem::file_size(file, error);
  if (error || size > 4096 || std::filesystem::is_symlink(std::filesystem::symlink_status(file, error)))
    return std::nullopt;
  std::ifstream in(file, std::ios::binary);
  std::string line;
  std::vector<std::string> lines;
  while (std::getline(in, line)) lines.push_back(line);
  if (lines.size() != 4 || lines[0] != "schema_version=1" || lines[1].rfind("attempts=", 0) != 0 ||
      lines[2].rfind("next_epoch=", 0) != 0 || lines[3].rfind("error_hex=", 0) != 0) return std::nullopt;
  const auto attempts = parseNumber(std::string_view(lines[1]).substr(9));
  const auto next = parseNumber(std::string_view(lines[2]).substr(11));
  const auto text = hexDecode(std::string_view(lines[3]).substr(10), kMaximumCiDetailBytes);
  if (!attempts || *attempts == 0 || *attempts > kMaximumCiPublicationAttempts || !next || !text) return std::nullopt;
  CiPublicationState state;
  state.attempts = static_cast<unsigned>(*attempts);
  state.next_epoch_seconds = *next;
  state.error = *text;
  return state;
}

std::optional<std::uint64_t> nextCiPublicationAttempt(const std::filesystem::path& state_root) {
  std::optional<std::uint64_t> next;
  for (const auto& parent : listCiUnpublishedWorkflows(state_root)) {
    const auto state = loadCiPublicationState(state_root, parent.project_name, parent.job_id);
    if (state && (!next || state->next_epoch_seconds < *next)) next = state->next_epoch_seconds;
  }
  return next;
}

std::optional<CiRunRecord> finalizeCiWorkflowResults(const CiCommitPolicy& policy,
                                                    const CiPreparedJob& prepared) {
  if (prepared.workflow.version != 2 || !prepared.job.parent_run_id.empty())
    contradiction("only a distributed parent can finalize its graph");
  refreshCiWorkflowGroups(policy.state_root);
  CiPreparedJob parent = prepared;
  const auto& project = parent.job.project_name;
  const auto& id = parent.job.job_id;
  const auto directory = prepareCiRunDirectory(policy.state_root, project, id);
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) fail("could not open workflow result lock");
  struct Close { int fd; ~Close() { ::close(fd); } } close{fd};
  if (::flock(fd, LOCK_EX) != 0) fail("could not lock workflow publication");
  auto summary = loadCiRun(policy.state_root, project, id);
  if (!summary || summary->commit_id != parent.job.commit_id || summary->ref != parent.job.ref)
    contradiction("workflow parent identity mismatch");
  if (std::filesystem::exists(directory / "outputs-committed")) return summary;
  const auto children = loadCiWorkflowJobs(policy.state_root, project, id);
  if (children.empty()) contradiction("the workflow has no jobs");
  const auto declared = [&](const std::string& name) {
    return std::any_of(parent.workflow.jobs.begin(), parent.workflow.jobs.end(),
                       [&](const CiJob& job) { return job.name == name; });
  };
  std::map<std::string, CiRunRecord> results;
  for (const auto& child : children) {
    if (!declared(child.workflow_job)) contradiction("the workflow does not define job " + child.workflow_job);
    const auto result = loadCiRun(policy.state_root, project, child.job_id);
    if (!result) fail("the record of job " + child.workflow_job + " cannot be read");
    if (result->commit_id != parent.job.commit_id || result->ref != parent.job.ref || result->parent_run_id != id || result->workflow_job != child.workflow_job)
      contradiction("workflow child identity mismatch");
    if (ciRunStatusIsActive(result->status)) return std::nullopt;
    if (!results.emplace(child.workflow_job, *result).second) contradiction("duplicate workflow child");
  }
  if (ciRunStatusIsActive(summary->status)) return std::nullopt;
  const auto inputFailure = [&](const std::string& detail) {
    if (summary->status == CiRunStatus::Success) {
      summary->status = CiRunStatus::Error;
      summary->detail = firstLine(detail);
    }
  };
  // A re-run of some jobs stands on the earlier results of the others.
  for (const auto& reused : loadCiWorkflowParent(policy.state_root, project, id).value_or(parent.job).reused_results) {
    if (!declared(reused.job)) contradiction("the workflow does not define job " + reused.job);
    const auto result = loadCiRun(policy.state_root, project, reused.run_id);
    if (!result || result->commit_id != parent.job.commit_id || result->ref != parent.job.ref ||
        result->workflow_job != reused.job || result->status != CiRunStatus::Success) {
      inputFailure("the earlier result of job " + reused.job + " is gone; run the whole workflow again");
      continue;
    }
    if (!results.emplace(reused.job, *result).second) contradiction("duplicate workflow job");
  }
  // Without a result for every required job this is a part of the workflow. A
  // part keeps its artifacts, but is never published as the whole.
  const bool whole = std::all_of(parent.workflow.jobs.begin(), parent.workflow.jobs.end(), [&](const CiJob& job) {
    return job.optional || results.count(job.name) != 0;
  });
  if (!whole) {
    const char* kept_back = parent.is_release ? "release"
                            : parent.is_default_branch && parent.workflow.pages_path ? "Pages site" : nullptr;
    if (kept_back != nullptr && summary->status == CiRunStatus::Success)
      summary->detail = firstLine(summary->detail + "; no " + kept_back +
                                  " is published: this run has only some of the workflow's jobs");
    parent.is_release = false;
    parent.release_tag.clear();
    parent.workflow.pages_path.reset();
  }
  std::vector<CiDeclaredOutput> outputs;
  for (const auto& job : parent.workflow.jobs) {
    const auto found = results.find(job.name);
    if (found == results.end()) continue;
    const auto& child = found->second;
    const bool failed = isFailedJob(child.status);
    if (!job.artifact || (child.status != CiRunStatus::Success && !failed) ||
        !ciConditionHolds(job.artifact->condition, failed)) continue;
    CiDeclaredOutput output;
    output.name = job.artifact->name;
    output.release = parent.is_release && !failed;
    output.retention_days = job.artifact->retention_days;
    const auto artifact = std::find_if(child.artifacts.begin(), child.artifacts.end(),
                                     [&](const auto& item) { return item.name == output.name; });
    // A job that failed may well have failed before there was anything to keep.
    if (failed && artifact == child.artifacts.end()) continue;
    if (artifact == child.artifacts.end()) output.note = "child did not produce its declared artifact";
    else if (!artifact->note.empty()) output.note = artifact->note;
    else {
      try {
        if (artifact->bytes > policy.artifact_max_bytes) fail("child artifact exceeds the server cap");
        const auto source = directory.parent_path() / child.run_id / "artifacts" / (output.name + ".tar");
        if (std::filesystem::file_size(source) != artifact->bytes)
          fail("child artifact no longer matches its recorded size");
        // The same file under a second name: the bytes exist once however many
        // records list them, and go when the last of these does.
        stageCiFile(policy.state_root, project, id,
                    output.release ? CiUploadKind::kAsset : CiUploadKind::kArtifact, output.name, source, true);
        const auto staged = listCiStagedUploads(policy.state_root, project, id);
        const auto copy = std::find_if(staged.begin(), staged.end(), [&](const auto& item) { return item.name == output.name; });
        if (copy == staged.end() || copy->sha256 != artifact->sha256 || copy->held != artifact->bytes)
          fail("child artifact no longer matches its recorded checksum");
      } catch (const std::exception& error) { output.note = firstLine(error.what()); }
    }
    // An optional job never blocks the release: its output joins it when it
    // can be collected intact and is left out (not listed) when it cannot.
    // Nor does an earlier artifact that has expired where nothing needs it.
    if (!output.note.empty() && (job.optional || (!parent.is_release && child.parent_run_id != id))) continue;
    if (output.release && !output.note.empty()) inputFailure("incomplete release: " + output.note);
    outputs.push_back(std::move(output));
  }
  if (!parent.is_release && parent.is_default_branch && parent.workflow.pages_path &&
      summary->status == CiRunStatus::Success) {
    try {
      const auto producer = results.find(parent.workflow.pages_job);
      if (producer == results.end()) fail("missing Pages producer");
      const auto staged = listCiStagedUploads(policy.state_root, project, producer->second.run_id);
      const auto site = std::find_if(staged.begin(), staged.end(), [](const auto& item) { return item.kind == CiUploadKind::kPages; });
      if (site == staged.end() || site->held != site->total) fail("Pages producer did not supply a complete site");
      const auto source = incomingPath(policy.state_root, project, producer->second.run_id) / "pages-site.part";
      if (sha256HexOfFile(source) != site->sha256) fail("Pages output failed its checksum");
      stageCiFile(policy.state_root, project, id, CiUploadKind::kPages, kCiPagesUploadName, source, true);
    } catch (const std::exception& error) { inputFailure(error.what()); }
  }
  auto stored = commitCiRun(policy, parent, *summary, outputs);
  for (const auto& child : children) discardCiStagedUploads(policy.state_root, project, child.job_id);
  return stored;
}

std::optional<CiRunRecord> finalizeCiParentForChild(const CiCommitPolicy& policy, const CiJobRequest& child) {
  if (child.parent_run_id.empty() || policy.repository.empty()) return std::nullopt;
  const auto parent = loadCiWorkflowParent(policy.state_root, child.project_name, child.parent_run_id);
  if (!parent) return std::nullopt;  // reconciliation restores or ends it
  std::string problem;
  auto stored = publishWorkflow(policy, *parent, &problem);
  if (!problem.empty() && !stored) fail("workflow publication: " + problem);
  return stored;
}

std::vector<std::string> recoverCiWorkflowResults(const CiCommitPolicy& defaults,
                                                const std::filesystem::path& repository_root) {
  std::vector<std::string> errors;
  refreshCiWorkflowGroups(defaults.state_root);
  // Without the repositories as a whole (their disk is not mounted, say)
  // nothing can be said about any single one.
  std::error_code error;
  if (!std::filesystem::is_directory(repository_root, error)) return errors;
  for (const auto& parent : listCiUnpublishedWorkflows(defaults.state_root)) {
    std::string problem;
    try {
      auto policy = defaults;
      policy.repository = repository_root / (parent.project_name + ".git");
      publishWorkflow(policy, parent, &problem);
    } catch (const std::exception& failure) {
      problem = firstLine(failure.what());
    }
    if (!problem.empty()) errors.push_back(parent.project_name + "/" + parent.job_id + ": " + problem);
  }
  return errors;
}

}  // namespace ckgit
