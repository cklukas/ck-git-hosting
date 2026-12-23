// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_store.hpp"
#include "ckgit/ci_control.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#include "ckgit/control_rpc.hpp"
#include "ckgit/ci_dependency_store.hpp"
#include "ckgit/ci_workflow.hpp"
#include "ckgit/ci_wait.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

// The CI store keeps the same private-directory invariant the checkout metadata
// store enforces: every directory is 0700, every file 0600, both owned by the
// running user, and nothing is opened through a symlink. These helpers are a
// small, self-contained mirror of that discipline so the two stores stay
// independent modules.
constexpr mode_t kPrivateDirectoryMode = 0700;
constexpr mode_t kPrivateFileMode = 0600;

class Descriptor {
 public:
  explicit Descriptor(int value) : value_(value) {}
  ~Descriptor() { if (value_ >= 0) ::close(value_); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  operator int() const { return value_; }
  int release() { const int held = value_; value_ = -1; return held; }
 private:
  int value_;
};

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error("ci store: " + message); }

// A file that can never be read as what its place promises: not private, not a
// regular file, too large, or malformed. An I/O error (a full disk, too many
// open files) is not this: it says nothing about the file, passes, and must
// never lead to setting a good file aside.
class DamagedRecord : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

[[noreturn]] void damaged(const std::string& message) { throw DamagedRecord("ci store: " + message); }

// Runs a parser over bytes already read: whatever it objects to is damage.
template <typename Parse>
auto parseStored(std::string_view content, Parse parse) -> decltype(parse(content)) {
  try {
    return parse(content);
  } catch (const std::exception& error) {
    throw DamagedRecord(error.what());
  }
}

void verifyPrivate(int descriptor, bool directory) {
  struct stat status {};
  if (fstat(descriptor, &status) != 0 || status.st_uid != geteuid() || (status.st_mode & 0077) != 0 ||
      (directory ? !S_ISDIR(status.st_mode) : !S_ISREG(status.st_mode))) {
    fail("a CI state path is not private and owned by this user");
  }
}

int openDir(const std::filesystem::path& path) {
  const int descriptor = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) fail("could not open the CI state directory");
  verifyPrivate(descriptor, true);
  return descriptor;
}

int ensureDirAt(int parent, const std::string& name) {
  if (::mkdirat(parent, name.c_str(), kPrivateDirectoryMode) != 0 && errno != EEXIST) {
    fail("could not create a CI state directory");
  }
  const int descriptor = ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) fail("could not open a CI state directory");
  verifyPrivate(descriptor, true);
  return descriptor;
}

// Opens an existing directory, reporting absence rather than throwing.
int openDirAt(int parent, const std::string& name, bool* missing) {
  *missing = false;
  const int descriptor = ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    if (errno == ENOENT) { *missing = true; return -1; }
    fail("could not open a CI state directory");
  }
  verifyPrivate(descriptor, true);
  return descriptor;
}

void lockExclusive(int descriptor) {
  while (::flock(descriptor, LOCK_EX) != 0) {
    if (errno != EINTR) fail("could not lock the CI spool");
  }
}

// False when somebody else holds the lock.
bool tryLockExclusive(int descriptor) {
  while (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) return false;
    if (errno != EINTR) fail("could not lock the CI spool");
  }
  return true;
}

void lockShared(int descriptor) {
  while (::flock(descriptor, LOCK_SH) != 0) {
    if (errno != EINTR) fail("could not share-lock CI state");
  }
}

void writeAll(int descriptor, std::string_view content) {
  std::size_t offset = 0;
  while (offset < content.size()) {
    const ssize_t written = ::write(descriptor, content.data() + offset, content.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) fail("could not write a CI record");
    offset += static_cast<std::size_t>(written);
  }
}

// Same-directory staged, fsynced, atomically renamed write.
void atomicWriteAt(int directory, const std::string& final_name, std::string_view content) {
  std::random_device device;
  const std::string staging = ".staging-" + std::to_string(::getpid()) + "-" + std::to_string(device());
  const int raw = ::openat(directory, staging.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, kPrivateFileMode);
  if (raw < 0) fail("could not stage a CI record");
  try {
    Descriptor file(raw);
    writeAll(file, content);
    if (::fsync(file) != 0) fail("could not flush a CI record");
  } catch (...) {
    ::unlinkat(directory, staging.c_str(), 0);
    throw;
  }
  if (::renameat(directory, staging.c_str(), directory, final_name.c_str()) != 0 ||
      ::fsync(directory) != 0) {
    ::unlinkat(directory, staging.c_str(), 0);
    fail("could not commit a CI record");
  }
}

std::string readCappedAt(int directory, const std::string& name, std::size_t cap, bool* missing) {
  *missing = false;
  const int raw = ::openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (raw < 0) {
    if (errno == ENOENT) { *missing = true; return {}; }
    // A symlink, or a mode that keeps its own owner out.
    if (errno == ELOOP || errno == EACCES || errno == EPERM) damaged("a CI record cannot be opened safely");
    fail("could not open a CI record");
  }
  Descriptor file(raw);
  struct stat status {};
  if (::fstat(file, &status) != 0) fail("could not inspect a CI record");
  if (!S_ISREG(status.st_mode) || status.st_uid != geteuid() || (status.st_mode & 0077) != 0 ||
      status.st_size < 0 || static_cast<std::size_t>(status.st_size) > cap) {
    damaged("a CI record is unsafe or exceeds its size limit");
  }
  std::string content;
  content.resize(static_cast<std::size_t>(status.st_size));
  std::size_t offset = 0;
  while (offset < content.size()) {
    const ssize_t received = ::read(file, content.data() + offset, content.size() - offset);
    if (received < 0 && errno == EINTR) continue;
    if (received <= 0) fail("could not read a CI record");
    offset += static_cast<std::size_t>(received);
  }
  return content;
}

std::vector<std::string> listNames(int descriptor) {
  // dup would share the directory cursor: recovery and scheduling may scan
  // the same locked directory several times in one operation.
  const int copy = ::openat(descriptor, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  DIR* directory = copy < 0 ? nullptr : ::fdopendir(copy);
  if (directory == nullptr) {
    if (copy >= 0) ::close(copy);
    fail("could not list a CI directory");
  }
  std::vector<std::string> names;
  errno = 0;
  while (dirent* entry = ::readdir(directory)) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..") names.emplace_back(name);
    errno = 0;
  }
  const int scan_error = errno;
  ::closedir(directory);
  if (scan_error != 0) fail("could not list a CI directory");
  return names;
}

// A problem met again on every pass over the queue is worth one line, not one
// per second.
void reportOnce(const std::string& problem) {
  static std::set<std::string> reported;
  static std::mutex guard;
  const std::lock_guard<std::mutex> lock(guard);
  if (reported.size() < 1000 && reported.insert(problem).second) std::cerr << "ci store: " << problem << "\n";
}

// Removes a directory whose files mean something together: a run, a release,
// all runs of a project. It first gets a name nobody looks for. A removal that
// is interrupted then leaves something to be thrown away, which
// clearRemovedDirectories() does, and never a part that reads as the whole: a
// run without its marker of publication, say, is one that still has work to do.
// Like everything called .staging-, it is not part of the state or a backup.
constexpr std::string_view kRemovedPrefix = ".staging-removed-";
bool removeWhole(const std::filesystem::path& directory) {
  const auto aside = directory.parent_path() / (std::string(kRemovedPrefix) + directory.filename().string());
  std::error_code error;
  std::filesystem::remove_all(aside, error);
  if (::rename(directory.c_str(), aside.c_str()) != 0) return false;
  // The new name reaches the disk before the first file is gone. If that cannot
  // be had now, the files are left to a later call.
  Descriptor parent(::open(directory.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (parent >= 0 && ::fsync(parent) == 0) std::filesystem::remove_all(aside, error);
  return true;
}

void clearRemovedDirectories(const std::filesystem::path& parent) {
  std::error_code error;
  std::vector<std::filesystem::path> leftovers;
  for (std::filesystem::directory_iterator entry(parent, error), end; !error && entry != end; entry.increment(error)) {
    if (entry->path().filename().string().starts_with(kRemovedPrefix)) leftovers.push_back(entry->path());
  }
  for (const auto& leftover : leftovers) std::filesystem::remove_all(leftover, error);
}

// Moves a damaged file out of the way as `<name>.rejected`: kept for
// inspection, never read again, and so reported exactly once.
void setAside(int directory, const std::string& name, const std::string& where, const std::string& reason) {
  const std::string rejected = name + ".rejected";
  if (::renameat(directory, name.c_str(), directory, rejected.c_str()) != 0) {
    if (errno == ENOENT) return;
    fail("could not set aside a damaged CI file");
  }
  // Retention counts from now, not from when the file was last written.
  static_cast<void>(::utimensat(directory, rejected.c_str(), nullptr, AT_SYMLINK_NOFOLLOW));
  static_cast<void>(::fsync(directory));
  std::cerr << "ci store: set aside damaged " << where << "/" << name << ": " << reason << "\n";
}

std::string fromHex(std::string_view token, std::size_t byte_cap) {
  std::optional<std::string> decoded = hexDecode(token, byte_cap);
  if (!decoded.has_value()) fail("a CI field is not valid hex");
  return std::move(*decoded);
}

std::uint64_t parseEpoch(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) fail("a CI timestamp is malformed");
  return value;
}

std::vector<std::string_view> frame(std::string_view content) {
  if (content.empty() || content.back() != '\n') fail("a CI record has invalid framing");
  std::vector<std::string_view> lines;
  std::size_t start = 0;
  while (start < content.size()) {
    const std::size_t newline = content.find('\n', start);
    lines.push_back(content.substr(start, newline - start));
    start = newline + 1;
  }
  return lines;
}

std::string_view expectField(std::string_view line, std::string_view key) {
  if (line.rfind(key, 0) != 0) fail("a CI record field is out of order or missing");
  return line.substr(key.size());
}

bool validJobMembership(std::string_view id, std::string_view parent, std::string_view name) {
  return (parent.empty() && name.empty()) ||
         (isValidCiId(parent) && parent != id && isValidCiArtifactName(name));
}

bool validDependencies(const CiJobRequest& job) {
  if (!validJobMembership(job.job_id, job.parent_run_id, job.workflow_job) ||
      (!job.dependency_lock_sha256.empty() && !isValidSha256Hex(job.dependency_lock_sha256)) ||
      job.needs.size() > kMaximumCiJobs || (job.parent_run_id.empty() && !job.needs.empty()) ||
      (job.parent_run_id.empty() && job.optional) || job.sisters.size() > kMaximumCiSisters ||
      job.artifact_sources.size() > kMaximumCiJobs ||
      (job.parent_run_id.empty() ? !job.artifact_sources.empty() : !job.reused_results.empty()) ||
      job.reused_results.size() > kMaximumCiJobs ||
      (!job.rerun_of.empty() && (!isValidCiId(job.rerun_of) || job.rerun_of == job.job_id)) ||
      (!job.origin.empty() && !isValidClientId(job.origin))) return false;
  std::set<std::string> names;
  for (const auto& sister : job.sisters) {
    if (!isValidProjectName(sister.name) || !isValidObjectId(sister.commit) || !names.insert(sister.name).second)
      return false;
  }
  for (const auto* list : {&job.artifact_sources, &job.reused_results}) {
    names.clear();
    for (const auto& source : *list) {
      if (!isValidCiArtifactName(source.job) || !isValidCiId(source.run_id) || source.run_id == job.job_id ||
          !names.insert(source.job).second) return false;
    }
  }
  std::set<std::string> seen;
  for (const auto& id : job.needs) {
    if (!isValidCiId(id) || id == job.job_id || id == job.parent_run_id || !seen.insert(id).second) return false;
  }
  return true;
}

std::string dependencyList(const std::vector<std::string>& ids) {
  std::string out;
  for (const auto& id : ids) { if (!out.empty()) out += ','; out += id; }
  return out;
}

std::vector<std::string> parseDependencies(std::string_view text) {
  std::vector<std::string> out;
  while (!text.empty()) {
    const auto comma = text.find(',');
    const auto id = text.substr(0, comma);
    if (!isValidCiId(id) || out.size() >= kMaximumCiJobs) fail("invalid dependency IDs");
    out.emplace_back(id);
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
    if (text.empty()) fail("empty dependency ID");
  }
  return out;
}

// `name:value` pairs separated by commas. Project names, job names, commits
// and run ids contain neither character.
template <typename Item>
std::vector<Item> parsePairs(std::string_view text, std::size_t maximum) {
  std::vector<Item> out;
  while (!text.empty()) {
    const auto comma = text.find(',');
    const auto item = text.substr(0, comma);
    const auto colon = item.find(':');
    if (colon == std::string_view::npos || out.size() >= maximum) fail("invalid list of pairs");
    out.push_back(Item{std::string(item.substr(0, colon)), std::string(item.substr(colon + 1))});
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
    if (text.empty()) fail("empty pair");
  }
  if (out.empty()) fail("empty list of pairs");
  return out;
}

// The lines a job record carries only when they say something, after its fixed
// part and in this order, so that every other record keeps its exact bytes.
std::string serializeJobExtras(const CiJobRequest& job) {
  std::string out;
  if (job.optional) out += "optional=true\n";
  if (!job.sisters.empty()) {
    out += "sisters=";
    for (const auto& sister : job.sisters)
      out += (&sister == &job.sisters.front() ? "" : ",") + sister.name + ":" + sister.commit;
    out += "\n";
  }
  const auto pairs = [&out](const char* key, const std::vector<CiJobRun>& runs) {
    if (runs.empty()) return;
    out += key;
    for (const auto& run : runs) out += (&run == &runs.front() ? "" : ",") + run.job + ":" + run.run_id;
    out += "\n";
  };
  pairs("artifact_sources=", job.artifact_sources);
  pairs("reused_results=", job.reused_results);
  if (!job.rerun_of.empty()) out += "rerun_of=" + job.rerun_of + "\n";
  if (!job.origin.empty()) out += "origin=" + job.origin + "\n";
  return out;
}

// Reads those lines from `next` on; anything else there is malformed.
void parseJobExtras(const std::vector<std::string_view>& lines, std::size_t next, CiJobRequest& job) {
  const auto take = [&](std::string_view key) -> std::optional<std::string_view> {
    if (next >= lines.size() || lines[next].rfind(key, 0) != 0) return std::nullopt;
    return lines[next++].substr(key.size());
  };
  if (const auto flag = take("optional=")) {
    if (*flag != "true") fail("invalid optional flag");
    job.optional = true;
  }
  if (const auto list = take("sisters=")) job.sisters = parsePairs<CiQueuedSister>(*list, kMaximumCiSisters);
  if (const auto list = take("artifact_sources="))
    job.artifact_sources = parsePairs<CiJobRun>(*list, kMaximumCiJobs);
  if (const auto list = take("reused_results="))
    job.reused_results = parsePairs<CiJobRun>(*list, kMaximumCiJobs);
  if (const auto id = take("rerun_of=")) {
    if (id->empty()) fail("invalid original run");
    job.rerun_of = std::string(*id);
  }
  if (const auto name = take("origin=")) {
    if (name->empty()) fail("invalid origin");
    job.origin = std::string(*name);
  }
  if (next != lines.size()) fail("a CI job record has the wrong shape");
}

// Versions 2/3/4 add attempts, runner labels, and auto_cancel respectively.
// Version 5 adds distributed parent membership and dependency IDs.
// Earlier spool records remain readable; their cancellation policy defaults on.
std::string serializeJob(const CiJobRequest& job) {
  return std::string(job.dependency_lock_sha256.empty() ? "schema_version=5\n" : "schema_version=6\n") +
         "job_id=" + job.job_id + "\n"
         "project=" + job.project_name + "\n"
         "ref_hex=" + hexEncode(job.ref) + "\n"
         "commit=" + job.commit_id + "\n"
         "client_id=" + job.client_id + "\n"
         "queued_epoch=" + std::to_string(job.queued_epoch_seconds) + "\n"
         "attempt=" + std::to_string(job.attempt) + "\n"
         "runs_on=" + formatCiLabelList(job.runs_on) + "\n" +
         "auto_cancel=" + (job.auto_cancel ? "true\n" : "false\n") +
         "parent_run_id=" + job.parent_run_id + "\n" +
         "workflow_job=" + job.workflow_job + "\n" +
         "needs=" + dependencyList(job.needs) + "\n" +
         (job.dependency_lock_sha256.empty() ? std::string() : "dependency_lock_sha256=" + job.dependency_lock_sha256 + "\n") +
         serializeJobExtras(job);
}

CiJobRequest parseJob(std::string_view content) {
  const std::vector<std::string_view> lines = frame(content);
  if (lines.empty()) fail("a CI job record has the wrong shape");
  const bool v6 = lines[0] == "schema_version=6";
  const bool v5 = v6 || lines[0] == "schema_version=5";
  const bool v4 = v5 || lines[0] == "schema_version=4";
  const bool v3 = v4 || lines[0] == "schema_version=3";
  const bool v2 = v3 || lines[0] == "schema_version=2";
  if (!v2 && lines[0] != "schema_version=1") fail("a CI job record has the wrong shape");
  const std::size_t fixed = v6 ? 14 : v5 ? 13 : v4 ? 10 : v3 ? 9 : v2 ? 8 : 7;
  // Only version 5 and 6 records can carry more lines than their fixed part.
  if (lines.size() < fixed || (!v5 && lines.size() != fixed)) fail("a CI job record has the wrong shape");
  CiJobRequest job;
  job.job_id = std::string(expectField(lines[1], "job_id="));
  job.project_name = std::string(expectField(lines[2], "project="));
  job.ref = fromHex(expectField(lines[3], "ref_hex="), 512);
  job.commit_id = std::string(expectField(lines[4], "commit="));
  job.client_id = std::string(expectField(lines[5], "client_id="));
  job.queued_epoch_seconds = parseEpoch(expectField(lines[6], "queued_epoch="));
  if (v2) {
    const std::uint64_t attempt = parseEpoch(expectField(lines[7], "attempt="));
    if (attempt < 1 || attempt > 1000) fail("a CI job record has an invalid attempt");
    job.attempt = static_cast<unsigned>(attempt);
  }
  if (v3) {
    std::optional<std::vector<std::string>> runs_on = parseCiLabelList(expectField(lines[8], "runs_on="));
    if (!runs_on.has_value()) fail("a CI job record has invalid runs_on labels");
    job.runs_on = std::move(*runs_on);
  }
  if (v4) {
    const auto flag = expectField(lines[9], "auto_cancel=");
    if (flag != "true" && flag != "false") fail("invalid auto_cancel policy");
    job.auto_cancel = flag == "true";
  }
  if (v5) {
    job.parent_run_id = std::string(expectField(lines[10], "parent_run_id="));
    job.workflow_job = std::string(expectField(lines[11], "workflow_job="));
    job.needs = parseDependencies(expectField(lines[12], "needs="));
  }
  if (v6) {
    job.dependency_lock_sha256 = std::string(expectField(lines[13], "dependency_lock_sha256="));
    if (!isValidSha256Hex(job.dependency_lock_sha256)) fail("invalid dependency lock identity");
  }
  if (v5) parseJobExtras(lines, fixed, job);
  if (!validDependencies(job) || !isValidCiId(job.job_id) || !isValidProjectName(job.project_name) ||
      !isValidClientId(job.client_id) || !isValidObjectId(job.commit_id)) {
    fail("a CI job record contains invalid data");
  }
  return job;
}

std::string serializeRun(const CiRunRecord& run) {
  // schema_version 2 added heartbeat_epoch after finished_epoch, and 3 adds
  // runner and attempt after it; version 4 adds distributed membership.
  // Version 5 adds an optional execution report. Version 6 adds the queue time,
  // the time spent waiting between jobs, the run this one repeats, and how it
  // was started, and carries each of these (and the report) only when it is
  // known; a record that knows none of them stays v4 or v5. parseRun still reads
  // every earlier layout, so an upgrade never discards a project's run history.
  const bool v6 = run.queued_epoch_seconds != 0 || run.idle_seconds != 0 || !run.rerun_of.empty() || !run.origin.empty();
  std::string out =
      (v6 ? "schema_version=6\n" : run.execution ? "schema_version=5\n" : "schema_version=4\n") +
      std::string("run_id=") + run.run_id + "\n"
      "project=" + run.project_name + "\n"
      "ref_hex=" + hexEncode(run.ref) + "\n"
      "commit=" + run.commit_id + "\n"
      "status=" + std::string(ciRunStatusName(run.status)) + "\n"
      "started_epoch=" + std::to_string(run.started_epoch_seconds) + "\n"
      "finished_epoch=" + std::to_string(run.finished_epoch_seconds) + "\n"
      "heartbeat_epoch=" + std::to_string(run.heartbeat_epoch_seconds) + "\n"
      "runner=" + (run.runner.empty() ? std::string("-") : run.runner) + "\n"
      "attempt=" + std::to_string(run.attempt) + "\n"
      "parent_run_id=" + run.parent_run_id + "\n"
      "workflow_job=" + run.workflow_job + "\n"
      "detail_hex=" + hexEncode(run.detail) + "\n" +
      (run.execution ? "execution=" + formatCiExecutionReport(*run.execution) + "\n" : "") +
      (run.queued_epoch_seconds != 0 ? "queued_epoch=" + std::to_string(run.queued_epoch_seconds) + "\n" : "") +
      (run.idle_seconds != 0 ? "idle_seconds=" + std::to_string(run.idle_seconds) + "\n" : "") +
      (!run.rerun_of.empty() ? "rerun_of=" + run.rerun_of + "\n" : "") +
      (!run.origin.empty() ? "origin=" + run.origin + "\n" : "") +
      "step_count=" + std::to_string(run.steps.size()) + "\n";
  for (const CiStepResult& step : run.steps) {
    out += "step=" + std::to_string(step.exit_code) + "," + (step.timed_out ? "1" : "0") + "," +
           (step.output_truncated ? "1" : "0") + "," + hexEncode(step.name) + "\n";
  }
  return out;
}

CiRunRecord parseRun(std::string_view content) {
  const std::vector<std::string_view> lines = frame(content);
  if (lines.empty()) fail("a CI run record has the wrong shape");
  // Version 1 has no heartbeat line and version 2 no runner and attempt lines,
  // so their headers are shorter and the later fields sit earlier.
  const bool v6 = lines[0] == "schema_version=6";
  const bool v5 = lines[0] == "schema_version=5";
  const bool v4 = v5 || v6 || lines[0] == "schema_version=4";
  const bool v3 = v4 || lines[0] == "schema_version=3";
  const bool v2 = v3 || lines[0] == "schema_version=2";
  if (!v2 && lines[0] != "schema_version=1") fail("a CI run record has the wrong shape");
  std::size_t header = v5 ? 16 : v4 ? 15 : v3 ? 13 : v2 ? 11 : 10;
  if (lines.size() < header) fail("a CI run record has the wrong shape");
  CiRunRecord run;
  run.run_id = std::string(expectField(lines[1], "run_id="));
  run.project_name = std::string(expectField(lines[2], "project="));
  run.ref = fromHex(expectField(lines[3], "ref_hex="), 512);
  run.commit_id = std::string(expectField(lines[4], "commit="));
  const std::optional<CiRunStatus> status = ciRunStatusFromName(expectField(lines[5], "status="));
  if (!status.has_value()) fail("a CI run record has an unknown status");
  run.status = *status;
  run.started_epoch_seconds = parseEpoch(expectField(lines[6], "started_epoch="));
  run.finished_epoch_seconds = parseEpoch(expectField(lines[7], "finished_epoch="));
  std::size_t next = 8;
  if (v2) run.heartbeat_epoch_seconds = parseEpoch(expectField(lines[next++], "heartbeat_epoch="));
  if (v3) {
    const std::string_view runner = expectField(lines[next++], "runner=");
    if (runner != "-") {
      if (!isValidClientId(runner)) fail("a CI run record names an invalid runner");
      run.runner = std::string(runner);
    }
    const std::uint64_t attempt = parseEpoch(expectField(lines[next++], "attempt="));
    if (attempt < 1 || attempt > 1000) fail("a CI run record has an invalid attempt");
    run.attempt = static_cast<unsigned>(attempt);
  }
  if (v4) {
    run.parent_run_id = std::string(expectField(lines[next++], "parent_run_id="));
    run.workflow_job = std::string(expectField(lines[next++], "workflow_job="));
  }
  if (!validJobMembership(run.run_id, run.parent_run_id, run.workflow_job)) fail("invalid run membership");
  run.detail = fromHex(expectField(lines[next++], "detail_hex="), kMaximumCiDetailBytes);
  if (v5) run.execution = parseCiExecutionReport(expectField(lines[next++], "execution="));
  if (v6) {
    const auto take = [&](std::string_view key) -> std::optional<std::string_view> {
      if (next >= lines.size() || lines[next].rfind(key, 0) != 0) return std::nullopt;
      return lines[next++].substr(key.size());
    };
    if (const auto text = take("execution=")) run.execution = parseCiExecutionReport(*text);
    if (const auto text = take("queued_epoch=")) run.queued_epoch_seconds = parseEpoch(*text);
    if (const auto text = take("idle_seconds=")) run.idle_seconds = parseEpoch(*text);
    if (const auto text = take("rerun_of=")) {
      if (!isValidCiId(*text) || *text == run.run_id) fail("a CI run record names an invalid original run");
      run.rerun_of = std::string(*text);
    }
    if (const auto text = take("origin=")) {
      if (!isValidClientId(*text)) fail("a CI run record has an invalid origin");
      run.origin = std::string(*text);
    }
    if (next >= lines.size()) fail("a CI run record has the wrong shape");
    header = next + 1;
  }
  const std::string_view count_text = expectField(lines[next], "step_count=");
  std::size_t count = 0;
  const auto [end, error] = std::from_chars(count_text.data(), count_text.data() + count_text.size(), count);
  if (error != std::errc{} || end != count_text.data() + count_text.size()) fail("a CI step count is malformed");
  if (count > kMaximumCiSteps || lines.size() != header + count) fail("a CI run record has a mismatched step count");
  for (std::size_t index = 0; index < count; ++index) {
    const std::string_view step_line = expectField(lines[header + index], "step=");
    CiStepResult step;
    const std::size_t c1 = step_line.find(',');
    const std::size_t c2 = c1 == std::string_view::npos ? c1 : step_line.find(',', c1 + 1);
    const std::size_t c3 = c2 == std::string_view::npos ? c2 : step_line.find(',', c2 + 1);
    if (c1 == std::string_view::npos || c2 == std::string_view::npos || c3 == std::string_view::npos) {
      fail("a CI step line is malformed");
    }
    const std::string_view exit_text = step_line.substr(0, c1);
    const auto [exit_end, exit_error] =
        std::from_chars(exit_text.data(), exit_text.data() + exit_text.size(), step.exit_code);
    if (exit_error != std::errc{} || exit_end != exit_text.data() + exit_text.size()) fail("a CI step exit code is malformed");
    step.timed_out = step_line.substr(c1 + 1, c2 - c1 - 1) == "1";
    step.output_truncated = step_line.substr(c2 + 1, c3 - c2 - 1) == "1";
    step.name = fromHex(step_line.substr(c3 + 1), 256);
    run.steps.push_back(std::move(step));
  }
  if (!isValidCiId(run.run_id) || !isValidProjectName(run.project_name) || !isValidObjectId(run.commit_id)) {
    fail("a CI run record contains invalid data");
  }
  return run;
}

bool endsWith(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string serializeArtifact(const CiArtifactRecord& artifact) {
  return "schema_version=1\n"
         "name=" + artifact.name + "\n"
         "bytes=" + std::to_string(artifact.bytes) + "\n"
         "sha256=" + artifact.sha256 + "\n"
         "created_epoch=" + std::to_string(artifact.created_epoch_seconds) + "\n"
         "expires_epoch=" + std::to_string(artifact.expires_epoch_seconds) + "\n"
         "note_hex=" + hexEncode(artifact.note) + "\n";
}

CiArtifactRecord parseArtifact(std::string_view content) {
  const std::vector<std::string_view> lines = frame(content);
  if (lines.size() != 7 || lines[0] != "schema_version=1") fail("a CI artifact record has the wrong shape");
  CiArtifactRecord artifact;
  artifact.name = std::string(expectField(lines[1], "name="));
  artifact.bytes = parseEpoch(expectField(lines[2], "bytes="));
  const std::string_view sha = expectField(lines[3], "sha256=");
  if (!sha.empty() && !isValidSha256Hex(sha)) fail("a CI artifact sha256 is malformed");
  artifact.sha256 = std::string(sha);
  artifact.created_epoch_seconds = parseEpoch(expectField(lines[4], "created_epoch="));
  artifact.expires_epoch_seconds = parseEpoch(expectField(lines[5], "expires_epoch="));
  artifact.note = fromHex(expectField(lines[6], "note_hex="), 256);
  if (!isValidCiArtifactName(artifact.name)) fail("a CI artifact record has an invalid name");
  return artifact;
}

std::string serializeRelease(const CiReleaseRecord& release) {
  return "schema_version=1\n"
         "tag=" + release.tag + "\n"
         "commit=" + release.commit_id + "\n"
         "created_epoch=" + std::to_string(release.created_epoch_seconds) + "\n"
         "notes_hex=" + hexEncode(release.notes) + "\n";
}

CiReleaseRecord parseRelease(std::string_view content) {
  const std::vector<std::string_view> lines = frame(content);
  if (lines.size() != 5 || lines[0] != "schema_version=1") fail("a release record has the wrong shape");
  CiReleaseRecord release;
  release.tag = std::string(expectField(lines[1], "tag="));
  release.commit_id = std::string(expectField(lines[2], "commit="));
  release.created_epoch_seconds = parseEpoch(expectField(lines[3], "created_epoch="));
  release.notes = fromHex(expectField(lines[4], "notes_hex="), kMaximumReleaseNotesBytes);
  if (!isValidReleaseTag(release.tag) || !isValidObjectId(release.commit_id)) {
    fail("a release record contains invalid data");
  }
  return release;
}

}  // namespace

namespace {

std::int64_t microsecondsNow() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string idAt(std::int64_t microseconds) {
  std::random_device device;
  const std::uint32_t noise = device();
  char buffer[40];
  std::snprintf(buffer, sizeof(buffer), "%020lld-%08x", static_cast<long long>(microseconds),
                static_cast<unsigned>(noise));
  return std::string(buffer);
}

// The time in the last id given out; 0 when there is none that can be read.
std::int64_t lastIdTime(int ci) {
  bool missing = false;
  std::string content;
  try {
    content = readCappedAt(ci, "last-id", 64, &missing);
  } catch (const DamagedRecord& error) {
    reportOnce(std::string("ci/last-id: ") + error.what());
    return 0;
  }
  std::int64_t time = 0;
  const auto [end, error] = std::from_chars(content.data(), content.data() + content.size(), time);
  // Beyond this an id would need another digit, or the count overflow.
  constexpr std::int64_t kLatest = 9'000'000'000'000'000'000;
  if (error != std::errc{} || std::string_view(end, content.data() + content.size() - end) != "\n" || time < 0 ||
      time > kLatest) {
    if (!missing) reportOnce("ci/last-id is damaged and starts again from the clock");
    return 0;
  }
  return time;
}

}  // namespace

std::string generateCiId() { return idAt(microsecondsNow()); }

std::vector<std::string> nextCiIds(const std::filesystem::path& state_root, std::size_t count) {
  std::vector<std::string> ids;
  if (count == 0) return ids;
  Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor lock(::openat(ci_fd, "last-id.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, kPrivateFileMode));
  if (lock < 0) fail("could not open the lock of the run numbers");
  verifyPrivate(lock, false);
  lockExclusive(lock);
  std::int64_t time = std::max(microsecondsNow(), lastIdTime(ci_fd) + 1);
  for (std::size_t index = 0; index < count; ++index) ids.push_back(idAt(time++));
  atomicWriteAt(ci_fd, "last-id", std::to_string(time - 1) + "\n");
  return ids;
}

std::string nextCiId(const std::filesystem::path& state_root) { return nextCiIds(state_root, 1).front(); }

namespace {
void supersedeCiJobs(const std::filesystem::path& root, int spool, int working, const CiJobRequest& request);
void reconcileWorkflowGroups(const std::filesystem::path& root, int ci, int spool, int working);
int openRunDir(const std::filesystem::path& state_root, std::string_view project_name,
               std::string_view run_id, bool* missing);
CiRunRecord queuedRecord(const CiJobRequest& job);
bool outputsCommitted(int run_fd);
}

void enqueueCiJob(const std::filesystem::path& state_root, const CiJobRequest& request) {
  if (!validDependencies(request) || !isValidCiId(request.job_id) || !isValidProjectName(request.project_name) ||
      !isValidClientId(request.client_id) || !isValidObjectId(request.commit_id) ||
      request.runs_on.size() > kMaximumCiLabels ||
      !std::all_of(request.runs_on.begin(), request.runs_on.end(), [](const std::string& label) { return isValidCiLabel(label); })) {
    fail("refusing to queue an invalid CI job");
  }
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  lockExclusive(spool_fd);
  atomicWriteAt(spool_fd, request.job_id + ".ini", serializeJob(request));

  // Publish the run as Pending immediately, reusing the job id as the run id
  // (the runner reuses it too — see CiRunnerOptions::run_id), so the dashboard
  // lists it and its Cancel button works from the moment it is queued rather
  // than only once a runner claims it. Best-effort: the job is already
  // durably queued above and must run whether or not this preview record can
  // be written.
  try {
    CiRunRecord pending = queuedRecord(request);
    if (!request.runs_on.empty()) {
      pending.detail = "waiting for a runner labelled " + formatCiLabelList(request.runs_on);
    }
    prepareCiRunDirectory(state_root, request.project_name, request.job_id);
    writeCiRunRecord(state_root, pending);
  } catch (const std::exception&) {
  }
  Descriptor working_fd(ensureDirAt(ci_fd, "working"));
  supersedeCiJobs(state_root, spool_fd, working_fd, request);
}

CiQueuePaths ensureCiQueueDirectories(const std::filesystem::path& state_root) {
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor working_fd(ensureDirAt(ci_fd, "working"));
  return CiQueuePaths{root / "ci" / "spool", root / "ci" / "working"};
}

std::optional<CiJobRequest> claimNextCiJob(const std::filesystem::path& state_root) {
  // The plain FIFO claim: no per-ref serialization and no delay.
  CiClaimOptions options;
  options.one_per_ref = false;
  const std::optional<CiClaim> claim = claimCiJob(state_root, options);
  if (!claim.has_value()) return std::nullopt;
  return claim->job;
}

namespace {

std::uint64_t currentEpoch() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

std::string generateLeaseToken() {
  std::random_device device;
  static constexpr char hex[] = "0123456789abcdef";
  std::string token;
  token.reserve(32);
  for (int index = 0; index < 32; ++index) token += hex[device() & 0x0f];
  return token;
}

bool isValidLeaseToken(std::string_view token) {
  return token.size() == 32 && std::all_of(token.begin(), token.end(), [](unsigned char character) {
           return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
         });
}

std::string serializeLease(const CiLease& lease) {
  return "schema_version=1\n"
         "runner=" + lease.runner + "\n"
         "token=" + lease.token + "\n"
         "expires_epoch=" + std::to_string(lease.expires_epoch_seconds) + "\n";
}

CiLease parseLease(std::string_view content) {
  const std::vector<std::string_view> lines = frame(content);
  if (lines.size() != 4 || lines[0] != "schema_version=1") fail("a CI lease has the wrong shape");
  CiLease lease;
  lease.runner = std::string(expectField(lines[1], "runner="));
  lease.token = std::string(expectField(lines[2], "token="));
  lease.expires_epoch_seconds = parseEpoch(expectField(lines[3], "expires_epoch="));
  if (!isValidClientId(lease.runner) || !isValidLeaseToken(lease.token)) fail("a CI lease contains invalid data");
  return lease;
}

// The queue's directories, opened once for an operation that holds the spool
// lock across all of them.
struct QueueDirs {
  std::filesystem::path root;
  int ci = -1;
  int spool = -1;
  int working = -1;
  int leases = -1;
};

std::optional<CiLease> readLeaseAt(int leases_fd, const std::string& job_id) {
  try {
    bool missing = false;
    const std::string content = readCappedAt(leases_fd, job_id + ".ini", 4096, &missing);
    if (missing) return std::nullopt;
    return parseStored(content, parseLease);
  } catch (const DamagedRecord&) {
    return std::nullopt;  // a damaged lease is treated like a missing one: lapsed
  }
}

std::optional<CiJobRequest> readJobAt(int directory_fd, const std::string& name) {
  try {
    bool missing = false;
    const std::string content = readCappedAt(directory_fd, name, kMaximumCiRunRecordBytes, &missing);
    if (missing) return std::nullopt;
    return parseStored(content, parseJob);
  } catch (const DamagedRecord&) {
    return std::nullopt;
  }
}

// The project whose run history holds run `id`: how a run is found when the
// queue file that named its project cannot be read.
std::optional<std::string> projectOfRun(int ci, const std::string& id) {
  bool missing = false;
  Descriptor runs(openDirAt(ci, "runs", &missing));
  if (missing) return std::nullopt;
  for (const auto& project : listNames(runs)) {
    if (!isValidProjectName(project)) continue;
    struct stat status {};
    if (::fstatat(runs, (project + "/" + id).c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(status.st_mode))
      return project;
  }
  return std::nullopt;
}

// Gives an unfinished run its final result because nothing is left that could:
// no runner holds it and it is not queued. It ended when it was last heard of.
void settleRun(const std::filesystem::path& root, CiRunRecord record, CiRunStatus status, const std::string& detail) {
  record.status = status;
  record.detail = detail.substr(0, kMaximumCiDetailBytes);
  record.finished_epoch_seconds = std::max(record.heartbeat_epoch_seconds, record.started_epoch_seconds);
  if (record.finished_epoch_seconds == 0) record.finished_epoch_seconds = currentEpoch();
  writeCiRunRecord(root, record);
}

// Sets a damaged queue file aside. Its run would wait for ever, so it ends with
// an error here; a job of a workflow whose journal still holds its definition
// is queued again from there instead.
void setAsideJob(const std::filesystem::path& root, int ci, int directory, const std::string& name,
                 const std::string& where) {
  std::string reason = "malformed";
  try {
    bool missing = false;
    const std::string content = readCappedAt(directory, name, kMaximumCiRunRecordBytes, &missing);
    if (missing) return;
    static_cast<void>(parseStored(content, parseJob));
  } catch (const DamagedRecord& error) {
    reason = error.what();
  }
  setAside(directory, name, where, reason);
  const std::string id = name.substr(0, name.size() - 4);
  if (!isValidCiId(id)) return;
  const auto project = projectOfRun(ci, id);
  if (!project) return;
  const auto run = loadCiRun(root, *project, id);
  if (run && run->parent_run_id.empty() && ciRunStatusIsActive(run->status))
    settleRun(root, *run, CiRunStatus::Error, "the queue record of this run was damaged; run it again");
}

// Caller holds the spool lock: a queued job cannot be claimed between its
// terminal record and removal. Claimed jobs retain their lease/ref exclusion
// until their runner observes the existing cancellation protocol and exits.
void cancelQueuedJob(const std::filesystem::path& root, int spool, const CiJobRequest& job,
                     const std::string& detail, CiRunStatus terminal = CiRunStatus::Cancelled) {
  CiRunRecord record;
  if (const auto old = loadCiRun(root, job.project_name, job.job_id)) record = *old;
  record.run_id = job.job_id;
  record.parent_run_id = job.parent_run_id;
  record.workflow_job = job.workflow_job;
  record.project_name = job.project_name;
  record.ref = job.ref;
  record.commit_id = job.commit_id;
  record.attempt = job.attempt;
  record.queued_epoch_seconds = job.queued_epoch_seconds;
  record.rerun_of = job.rerun_of;
  record.origin = job.origin;
  record.status = terminal;
  record.finished_epoch_seconds = currentEpoch();
  record.heartbeat_epoch_seconds = record.finished_epoch_seconds;
  record.detail = detail;
  prepareCiRunDirectory(root, job.project_name, job.job_id);
  writeCiRunRecord(root, record);
  if (::unlinkat(spool, (job.job_id + ".ini").c_str(), 0) != 0 && errno != ENOENT)
    fail("could not remove a superseded CI job");
  if (::fsync(spool) != 0) fail("could not commit CI cancellation");
  clearCiCancel(root, job.project_name, job.job_id);  // it never outlives the run it targeted
}

// The primary runner has no registry record (the registry holds remote
// runners only), so it leaves its own trace at ci/runners/primary.seen: when
// it last asked for work or finished a job, and the labels it claims with.
// The name is not a `.ini` record (the registry never lists it) and "primary"
// can never be a remote runner's name. The optional-job decision in
// reconcileWorkflowGroups and the reason a run waits (ci_wait.hpp) read it.
constexpr const char* kPrimaryRunnerSeenName = "primary.seen";

std::optional<CiPrimaryRunner> readPrimaryRunnerSeen(int ci) {
  try {
    bool missing = false;
    Descriptor runners(openDirAt(ci, "runners", &missing));
    if (missing) return std::nullopt;
    const std::string content = readCappedAt(runners, kPrimaryRunnerSeenName, 4096, &missing);
    if (missing) return std::nullopt;
    const auto lines = frame(content);
    if (lines.size() != 3 || lines[0] != "schema_version=1") return std::nullopt;
    CiPrimaryRunner seen;
    seen.last_seen_epoch_seconds = parseEpoch(expectField(lines[1], "last_seen_epoch="));
    auto labels = parseCiLabelList(expectField(lines[2], "labels="));
    if (!labels) return std::nullopt;
    seen.labels = std::move(*labels);
    return seen;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

// How exact a runner's last-seen time is kept. A runner asks for work every
// few seconds; writing (and syncing) each of those times would only wear the
// disk, and nothing distinguishes times this close.
constexpr std::uint64_t kLastSeenPrecisionSeconds = 30;

bool lastSeenIsCurrent(std::uint64_t seen, std::uint64_t now) {
  return seen <= now && now - seen < kLastSeenPrecisionSeconds;
}

// Best effort: a lost trace only makes an optional job's wait shorter.
// `labels` null keeps the labels last recorded.
void notePrimaryRunnerSeen(int ci, const std::vector<std::string>* labels) {
  try {
    const auto known = readPrimaryRunnerSeen(ci);
    const std::uint64_t now = currentEpoch();
    if (known && lastSeenIsCurrent(known->last_seen_epoch_seconds, now) &&
        (labels == nullptr || *labels == known->labels)) return;
    CiPrimaryRunner seen = known.value_or(CiPrimaryRunner{});
    seen.last_seen_epoch_seconds = now;
    if (labels != nullptr) seen.labels = *labels;
    Descriptor runners(ensureDirAt(ci, "runners"));
    atomicWriteAt(runners, kPrimaryRunnerSeenName,
                  "schema_version=1\nlast_seen_epoch=" + std::to_string(seen.last_seen_epoch_seconds) +
                      "\nlabels=" + formatCiLabelList(seen.labels) + "\n");
  } catch (const std::exception&) {
  }
}

// True when some runner that could take a job with these labels is live: an
// enabled registered runner carrying all of them, or the primary when its own
// labels match, that was seen within kCiOptionalRunnerLiveSeconds or holds an
// unexpired lease right now (it is busy, and will ask again when done).
bool matchingCiRunnerLive(const std::filesystem::path& root, int ci, const std::vector<std::string>& runs_on) {
  const std::uint64_t now = currentEpoch();
  const auto recent = [&](std::uint64_t seen) { return seen + kCiOptionalRunnerLiveSeconds >= now; };
  std::set<std::string> leased;
  try {
    bool missing = false;
    Descriptor leases(openDirAt(ci, "leases", &missing));
    if (!missing) {
      for (const std::string& name : listNames(leases)) {
        if (!endsWith(name, ".ini")) continue;
        const auto lease = readLeaseAt(leases, name.substr(0, name.size() - 4));
        if (lease && lease->expires_epoch_seconds >= now) leased.insert(lease->runner);
      }
    }
  } catch (const std::exception&) {
  }
  if (const auto primary = readPrimaryRunnerSeen(ci)) {
    if (ciRunnerMatches(kCiPrimaryRunnerName, primary->labels, runs_on) &&
        (recent(primary->last_seen_epoch_seconds) || leased.count(kCiPrimaryRunnerName)))
      return true;
  }
  for (const auto& runner : loadCiRunnerRecords(root)) {
    if (runner.enabled && ciRunnerMatches(runner.name, runner.labels, runs_on) &&
        (recent(runner.last_seen_epoch_seconds) || leased.count(runner.name)))
      return true;
  }
  return false;
}

void supersedeCiJobsBatch(const std::filesystem::path& root, int spool, int working,
                          const std::vector<CiJobRequest>& requests) {
  if (requests.empty()) return;
  const auto& first = requests.front();
  if (first.ref.rfind("refs/heads/", 0) != 0) return;
  const std::string new_group = first.parent_run_id.empty() ? first.job_id : first.parent_run_id;
  if (first.auto_cancel) {
    for (const auto& parent : listCiUnpublishedWorkflows(root)) {
      if (parent.project_name == first.project_name && parent.ref == first.ref && parent.job_id < new_group)
        requestCiCancel(root, parent.project_name, parent.job_id);
    }
  }
  bool superseded_by_newer = false;
  std::string newer_id;
  for (const int directory : {spool, working}) {
    for (const auto& name : listNames(directory)) {
      if (!endsWith(name, ".ini")) continue;
      const auto old = readJobAt(directory, name);
      if (!old || old->project_name != first.project_name || old->ref != first.ref) continue;
      // A slower receive hook may enqueue an older id after a newer hook.
      const auto& old_group = old->parent_run_id.empty() ? old->job_id : old->parent_run_id;
      if (old_group == new_group) continue;
      if (first.auto_cancel && old_group < new_group && !old->parent_run_id.empty())
        requestCiCancel(root, old->project_name, old->parent_run_id);
      if (old_group > new_group) {
        if (old->auto_cancel && !superseded_by_newer) {
          superseded_by_newer = true;
          newer_id = old->job_id;
        }
        continue;
      }
      if (!first.auto_cancel) continue;
      if (directory == spool) {
        cancelQueuedJob(root, spool, *old, "superseded by run " + first.job_id);
      } else {
        const auto record = loadCiRun(root, old->project_name, old->job_id);
        if (!record || record->status == CiRunStatus::Pending || record->status == CiRunStatus::Running)
          requestCiCancel(root, old->project_name, old->job_id);
      }
    }
  }
  if (superseded_by_newer) {
    for (const auto& request : requests) {
      if (readJobAt(spool, request.job_id + ".ini"))
        cancelQueuedJob(root, spool, request, "superseded by run " + newer_id);
    }
  }
}

void supersedeCiJobs(const std::filesystem::path& root, int spool, int working,
                     const CiJobRequest& request) {
  supersedeCiJobsBatch(root, spool, working, {request});
}

// Returns a lost attempt's run to Pending so the dashboard shows it waiting
// again: its step logs move aside to attempt-<n>/ (kept for diagnosis), a
// partial artifact or upload set is dropped, and the record is rewritten with
// no steps. Best-effort: the job itself is requeued whether or not this works.
void resetRunForRequeue(const std::filesystem::path& state_root, const CiJobRequest& job, unsigned lost_attempt,
                        const std::string& detail) {
  try {
    const std::filesystem::path run_dir = prepareCiRunDirectory(state_root, job.project_name, job.job_id);
    std::error_code error;
    const std::filesystem::path aside = run_dir / ("attempt-" + std::to_string(lost_attempt));
    std::filesystem::remove_all(aside, error);
    std::filesystem::rename(run_dir / "steps", aside, error);
    std::filesystem::remove_all(run_dir / "artifacts", error);
    std::filesystem::remove_all(run_dir / "incoming", error);
    prepareCiRunDirectory(state_root, job.project_name, job.job_id);  // a fresh, empty steps/
    CiRunRecord pending = queuedRecord(job);
    pending.detail = detail.substr(0, kMaximumCiDetailBytes);
    writeCiRunRecord(state_root, pending);
  } catch (const std::exception&) {
  }
}

enum class RequeueOutcome { kRequeued, kFailed, kCancelled, kGone };
// Puts a claimed job back into the spool (or, past the attempt limit, records
// its run as an error). The caller holds the spool lock.
RequeueOutcome requeueLocked(const QueueDirs& dirs, const std::string& job_id, const std::string& runner,
                             bool enforce_limit, unsigned max_attempts) {
  const std::string name = job_id + ".ini";
  std::optional<CiJobRequest> job = readJobAt(dirs.working, name);
  if (!job.has_value()) {
    setAsideJob(dirs.root, dirs.ci, dirs.working, name, "ci/working");
    ::unlinkat(dirs.leases, name.c_str(), 0);
    return RequeueOutcome::kGone;
  }
  const auto known = loadCiRun(dirs.root, job->project_name, job->job_id);
  if (known && !ciRunStatusIsActive(known->status)) {
    // The run was recorded before its runner disappeared: never execute its
    // completed steps a second time, only retire what it still holds.
    for (const int directory : {dirs.spool, dirs.working, dirs.leases}) {
      if (::unlinkat(directory, name.c_str(), 0) != 0 && errno != ENOENT)
        fail("could not retire a completed job's lease");
      if (::fsync(directory) != 0) fail("could not persist a completed job's retirement");
    }
    return RequeueOutcome::kGone;
  }
  if (isCiCancelRequested(dirs.root, job->project_name, job->job_id)) {
    cancelQueuedJob(dirs.root, dirs.spool, *job, "cancelled before its runner returned");
    ::unlinkat(dirs.working, name.c_str(), 0);
    ::unlinkat(dirs.leases, name.c_str(), 0);
    ::fsync(dirs.working);
    return RequeueOutcome::kCancelled;
  }
  const unsigned lost_attempt = job->attempt;
  const std::string who = runner.empty() ? std::string("its runner") : "runner " + runner;
  if (enforce_limit && lost_attempt >= max_attempts) {
    try {
      CiRunRecord record = known.value_or(queuedRecord(*job));
      record.status = CiRunStatus::Error;
      record.finished_epoch_seconds = currentEpoch();
      record.heartbeat_epoch_seconds = record.finished_epoch_seconds;
      record.detail = (who + " was lost; gave up after " + std::to_string(lost_attempt) + " attempt" +
                       (lost_attempt == 1 ? "" : "s")).substr(0, kMaximumCiDetailBytes);
      writeCiRunRecord(dirs.root, record);
    } catch (const std::exception&) {
    }
    ::unlinkat(dirs.working, name.c_str(), 0);
    ::unlinkat(dirs.leases, name.c_str(), 0);
    ::fsync(dirs.working);
    return RequeueOutcome::kFailed;
  }
  job->attempt = lost_attempt + 1;
  resetRunForRequeue(dirs.root, *job,
                     lost_attempt,
                     "requeued: " + who + (enforce_limit ? " was lost" : " gave the job back") + " (attempt " +
                         std::to_string(job->attempt) + ")");
  // Into the spool first, then out of working/: a crash in between leaves the
  // job queued twice under one id, never lost; the second claim of it finds the
  // working copy and simply replaces it.
  atomicWriteAt(dirs.spool, name, serializeJob(*job));
  ::unlinkat(dirs.working, name.c_str(), 0);
  ::unlinkat(dirs.leases, name.c_str(), 0);
  ::fsync(dirs.working);
  return RequeueOutcome::kRequeued;
}

}  // namespace

std::optional<CiClaim> claimCiJob(const std::filesystem::path& state_root, const CiClaimOptions& options,
                                  std::optional<std::chrono::milliseconds>* retry_in) {
  if (retry_in != nullptr) retry_in->reset();
  if (!isValidClientId(options.runner) || options.lease_seconds == 0) fail("invalid CI claim options");
  if ((!options.isolation.empty() && options.isolation != "lpac" && options.isolation != "hyperv-hcs") ||
      !ciIsolationLabelsMatch(options.runner, options.labels, options.isolation)) return std::nullopt;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return std::nullopt;
  Descriptor spool_fd(openDirAt(ci_fd, "spool", &missing));
  if (missing) return std::nullopt;
  Descriptor working_fd(ensureDirAt(ci_fd, "working"));
  Descriptor leases_fd(ensureDirAt(ci_fd, "leases"));

  lockExclusive(spool_fd);
  if (options.runner == kCiPrimaryRunnerName) notePrimaryRunnerSeen(ci_fd, &options.labels);
  reconcileWorkflowGroups(root, ci_fd, spool_fd, working_fd);
  std::vector<std::string> names;
  for (std::string& name : listNames(spool_fd)) {
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".ini") == 0) names.push_back(std::move(name));
  }
  std::sort(names.begin(), names.end());

  // The project/ref pairs that already have a run in progress.
  std::map<std::pair<std::string, std::string>, std::set<std::string>> busy;
  if (options.one_per_ref) {
    for (const std::string& name : listNames(working_fd)) {
      if (!endsWith(name, ".ini")) continue;
      if (const auto running = readJobAt(working_fd, name)) {
        busy[{running->project_name, running->ref}].insert(
            running->parent_run_id.empty() ? running->job_id : running->parent_run_id);
      }
    }
  }
  // A workflow still owns its place between steps even when no child is
  // currently leased (for example its next job waits for an offline runner).
  std::map<std::pair<std::string, std::string>, std::set<std::string>> pending_groups;
  if (options.one_per_ref) {
    for (const auto& name : names) {
      const auto queued = readJobAt(spool_fd, name);
      if (queued && !queued->parent_run_id.empty())
        pending_groups[{queued->project_name, queued->ref}].insert(queued->parent_run_id);
    }
  }
  if (options.one_per_ref) {
    for (const auto& parent : listCiUnpublishedWorkflows(root))
      pending_groups[{parent.project_name, parent.ref}].insert(parent.job_id);
  }
  const auto now = std::chrono::system_clock::now();
  // Takes this job if the runner may have it now.
  const auto take = [&](const std::string& name) -> std::optional<CiClaim> {
    const std::optional<CiJobRequest> queued = readJobAt(spool_fd, name);
    if (!queued.has_value()) {
      // An unreadable, unsafe, or malformed job is set aside, never executed.
      setAsideJob(root, ci_fd, spool_fd, name, "ci/spool");
      return std::nullopt;
    }
    if (isCiCancelRequested(root, queued->project_name, queued->job_id)) {
      cancelQueuedJob(root, spool_fd, *queued, "cancelled before it started");
      return std::nullopt;
    }
    // Dependency-gated jobs require protocol >= 3 AND a completely approved
    // dependency review recorded for this exact commit before claiming.
    if (!queued->dependency_lock_sha256.empty() &&
        (options.protocol_version < 3 ||
         !ciDependencyApprovedFor(root, queued->project_name, queued->dependency_lock_sha256, queued->commit_id)))
      return std::nullopt;
    bool waiting = false;
    bool failed_dependency = false;
    for (const auto& dependency : queued->needs) {
      const auto result = loadCiRun(root, queued->project_name, dependency);
      if (!result) { waiting = true; return std::nullopt; }
      if (result->parent_run_id != queued->parent_run_id || result->commit_id != queued->commit_id ||
          result->ref != queued->ref) { failed_dependency = true; break; }
      if (ciRunStatusIsActive(result->status)) waiting = true;
      else if (result->status != CiRunStatus::Success) failed_dependency = true;
    }
    if (failed_dependency) {
      cancelQueuedJob(root, spool_fd, *queued, "skipped: a required job did not succeed", CiRunStatus::Skipped);
      return std::nullopt;
    }
    if (waiting) return std::nullopt;
    if (!ciIsolationLabelsMatch({}, queued->runs_on, options.isolation)) return std::nullopt;
    if (!ciRunnerMatches(options.runner, options.labels, queued->runs_on)) return std::nullopt;  // another runner's job
    if (!queued->parent_run_id.empty() && options.protocol_version < 2) return std::nullopt;
    if (!queued->artifact_sources.empty() && !options.artifact_fetch && options.runner != kCiPrimaryRunnerName)
      return std::nullopt;
    if (options.one_per_ref) {
      const auto active = busy.find({queued->project_name, queued->ref});
      const auto& group = queued->parent_run_id.empty() ? queued->job_id : queued->parent_run_id;
      if (active != busy.end() && (active->second.size() != 1 || active->second.count(group) == 0)) return std::nullopt;
      const auto pending = pending_groups.find({queued->project_name, queued->ref});
      if (pending != pending_groups.end() && *pending->second.begin() < group) return std::nullopt;
    }
    if (options.min_age.count() > 0) {
      struct stat status {};
      if (::fstatat(spool_fd, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) {
#if defined(__APPLE__)
        const auto modified = std::chrono::seconds(status.st_mtimespec.tv_sec) +
                              std::chrono::nanoseconds(status.st_mtimespec.tv_nsec);
#else
        const auto modified =
            std::chrono::seconds(status.st_mtim.tv_sec) + std::chrono::nanoseconds(status.st_mtim.tv_nsec);
#endif
        const std::chrono::system_clock::time_point queued_at(
            std::chrono::duration_cast<std::chrono::system_clock::duration>(modified));
        const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - queued_at);
        if (age < options.min_age) {
          const auto wait = options.min_age - age;
          if (retry_in != nullptr && (!retry_in->has_value() || wait < **retry_in)) *retry_in = wait;
          return std::nullopt;
        }
      }
    }
    if (::renameat(spool_fd, name.c_str(), working_fd, name.c_str()) != 0) {
      if (errno == ENOENT) return std::nullopt;  // claimed by another runner
      fail("could not claim a CI job");
    }
    if (::fsync(working_fd) != 0) fail("could not commit a CI claim");
    CiJobRequest job = *queued;
    CiLease lease;
    lease.runner = options.runner;
    lease.token = generateLeaseToken();
    lease.expires_epoch_seconds = currentEpoch() + options.lease_seconds;
    atomicWriteAt(leases_fd, name, serializeLease(lease));
    if (!job.parent_run_id.empty()) reconcileWorkflowGroups(root, ci_fd, spool_fd, working_fd);
    return CiClaim{std::move(job), std::move(lease)};
  };
  for (const std::string& name : names) {
    try {
      if (auto claim = take(name)) return claim;
    } catch (const std::exception& error) {
      // One job that cannot be handled now must not keep the others waiting.
      reportOnce("ci/spool/" + name + ": " + error.what());
    }
  }
  return std::nullopt;
}

bool renewCiLease(const std::filesystem::path& state_root, std::string_view job_id, std::string_view token,
                  unsigned lease_seconds) {
  if (!isValidCiId(job_id) || !isValidLeaseToken(token)) return false;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return false;
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor working_fd(ensureDirAt(ci_fd, "working"));
  Descriptor leases_fd(ensureDirAt(ci_fd, "leases"));
  lockExclusive(spool_fd);
  const std::string id(job_id);
  struct stat status {};
  if (::fstatat(working_fd, (id + ".ini").c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0) return false;
  std::optional<CiLease> lease = readLeaseAt(leases_fd, id);
  if (!lease.has_value() || lease->token != token) return false;
  lease->expires_epoch_seconds = currentEpoch() + lease_seconds;
  atomicWriteAt(leases_fd, id + ".ini", serializeLease(*lease));
  return true;
}

std::optional<CiClaim> loadCiClaim(const std::filesystem::path& state_root, std::string_view job_id) {
  if (!isValidCiId(job_id)) return std::nullopt;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
    if (missing) return std::nullopt;
    Descriptor leases_fd(openDirAt(ci_fd, "leases", &missing));
    if (missing) return std::nullopt;
    const std::string id(job_id);
    std::optional<CiJobRequest> job = readJobAt(working_fd, id + ".ini");
    std::optional<CiLease> lease = readLeaseAt(leases_fd, id);
    if (!job.has_value() || !lease.has_value()) return std::nullopt;
    return CiClaim{std::move(*job), std::move(*lease)};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool withLiveCiClaim(const std::filesystem::path& state_root, std::string_view job_id,
                     std::string_view runner, std::string_view token,
                     const std::function<void(const CiClaim&)>& transaction) {
  if (!isValidCiId(job_id) || !isValidClientId(runner) || !isValidLeaseToken(token) || !transaction) return false;
  const auto root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return false;
  Descriptor spool_fd(openDirAt(ci_fd, "spool", &missing));
  if (missing) return false;
  lockExclusive(spool_fd);
  Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
  if (missing) return false;
  Descriptor leases_fd(openDirAt(ci_fd, "leases", &missing));
  if (missing) return false;
  const std::string id(job_id);
  auto job = readJobAt(working_fd, id + ".ini");
  auto lease = readLeaseAt(leases_fd, id);
  if (!job || !lease || job->job_id != id || lease->runner != runner || lease->token != token ||
      lease->expires_epoch_seconds <= currentEpoch()) return false;
  const CiClaim claim{std::move(*job), std::move(*lease)};
  transaction(claim);
  return true;
}

namespace {

// When a queued job was first seen waiting for a runner that is not there.
constexpr char kWaitingSinceName[] = "waiting-since";

// Ends the queued jobs that no runner could have taken for `limit` seconds. A
// job that waits for anything else, or for a runner that is only busy, starts
// counting anew when that is over.
void expireQueuedJobs(const QueueDirs& dirs, std::uint64_t limit, std::uint64_t now, CiReapResult& result) {
  auto queue = loadCiQueueSnapshot(dirs.root);
  queue.now_epoch_seconds = now;
  for (const auto& job : queue.queued) {
    try {
      const auto reasons = explainCiWait(dirs.root, queue, job);
      bool missing = false;
      Descriptor run_fd(openRunDir(dirs.root, job.project_name, job.job_id, &missing));
      if (missing) continue;
      std::uint64_t since = 0;
      try {
        const auto content = readCappedAt(run_fd, kWaitingSinceName, 64, &missing);
        if (!missing) since = parseStored(content, [](std::string_view text) {
          const auto lines = frame(text);
          if (lines.size() != 1) fail("invalid time");
          return parseEpoch(lines[0]);
        });
      } catch (const DamagedRecord&) {
        since = 0;  // written anew below
      }
      if (!ciWaitsForAbsentRunner(reasons)) {
        if (!missing && ::unlinkat(run_fd, kWaitingSinceName, 0) != 0 && errno != ENOENT)
          fail("could not reset a queue time-out");
        continue;
      }
      if (since == 0 || since > now) {
        atomicWriteAt(run_fd, kWaitingSinceName, std::to_string(now) + "\n");
        continue;
      }
      if (now - since < limit) continue;
      cancelQueuedJob(dirs.root, dirs.spool, job,
                      "gave up after waiting " + std::to_string((now - since) / 60) + " minutes for a runner: " +
                          describeCiWait(reasons),
                      CiRunStatus::Error);
      result.timed_out.push_back(job.job_id);
    } catch (const std::exception& error) {
      reportOnce("ci/spool/" + job.job_id + ".ini: " + error.what());
    }
  }
  if (!result.timed_out.empty()) reconcileWorkflowGroups(dirs.root, dirs.ci, dirs.spool, dirs.working);
}

}  // namespace

CiReapResult reapCiLeases(const std::filesystem::path& state_root, const CiReapOptions& options) {
  CiReapResult result;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return result;
  Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
  if (missing) return result;
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor leases_fd(ensureDirAt(ci_fd, "leases"));
  lockExclusive(spool_fd);
  const QueueDirs dirs{root, ci_fd, spool_fd, working_fd, leases_fd};
  const std::uint64_t now = options.now_epoch_seconds != 0 ? options.now_epoch_seconds : currentEpoch();
  for (const std::string& name : listNames(working_fd)) {
    if (!endsWith(name, ".ini")) continue;
    const std::string job_id = name.substr(0, name.size() - 4);
    if (!isValidCiId(job_id)) continue;
    try {
      const std::optional<CiLease> lease = readLeaseAt(leases_fd, job_id);
      if (!lease && ::faccessat(leases_fd, name.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0)
        setAside(leases_fd, name, "ci/leases", "malformed");
      const bool lapsed = !lease.has_value() || lease->expires_epoch_seconds <= now ||
                          (!options.restarted_runner.empty() && lease->runner == options.restarted_runner);
      if (!lapsed) {
        if (!result.next_expiry_epoch_seconds.has_value() ||
            lease->expires_epoch_seconds < *result.next_expiry_epoch_seconds) {
          result.next_expiry_epoch_seconds = lease->expires_epoch_seconds;
        }
        continue;
      }
      switch (requeueLocked(dirs, job_id, lease.has_value() ? lease->runner : std::string(), true,
                            options.max_attempts == 0 ? 1 : options.max_attempts)) {
        case RequeueOutcome::kRequeued: result.requeued.push_back(job_id); break;
        case RequeueOutcome::kFailed: result.failed.push_back(job_id); break;
        case RequeueOutcome::kCancelled: result.cancelled.push_back(job_id); break;
        case RequeueOutcome::kGone: break;
      }
    } catch (const std::exception& error) {
      // One job that cannot be handled now must not keep the others waiting.
      reportOnce("ci/working/" + name + ": " + error.what());
    }
  }
  if (options.queue_timeout_seconds != 0) expireQueuedJobs(dirs, options.queue_timeout_seconds, now, result);
  return result;
}

bool abandonCiJob(const std::filesystem::path& state_root, std::string_view job_id, std::string_view token,
                  std::string_view runner) {
  if (!isValidCiId(job_id) || !isValidLeaseToken(token)) return false;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return false;
  Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
  if (missing) return false;
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor leases_fd(ensureDirAt(ci_fd, "leases"));
  lockExclusive(spool_fd);
  const std::string id(job_id);
  const std::optional<CiLease> lease = readLeaseAt(leases_fd, id);
  if (!lease.has_value() || lease->token != token) return false;
  const QueueDirs dirs{root, ci_fd, spool_fd, working_fd, leases_fd};
  return requeueLocked(dirs, id, std::string(runner), false, 0) == RequeueOutcome::kRequeued;
}

bool releaseCiClaim(const std::filesystem::path& state_root, std::string_view job_id, std::string_view token) {
  if (!isValidCiId(job_id) || !isValidLeaseToken(token)) return false;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return false;
  Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
  if (missing) return false;
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor leases_fd(ensureDirAt(ci_fd, "leases"));
  lockExclusive(spool_fd);
  const std::string id(job_id);
  const std::optional<CiLease> lease = readLeaseAt(leases_fd, id);
  if (!lease.has_value() || lease->token != token) return false;
  // The runner is about to ask for its next job: it stays live for any
  // optional job the reconciliation below would otherwise skip, even when it
  // last reported in before a long job.
  if (lease->runner == kCiPrimaryRunnerName) notePrimaryRunnerSeen(ci_fd, nullptr);
  else noteCiRunnerSeen(root, lease->runner, {});
  const std::string name = id + ".ini";
  if (::unlinkat(working_fd, name.c_str(), 0) != 0 && errno != ENOENT) fail("could not release a CI job");
  if (::unlinkat(leases_fd, name.c_str(), 0) != 0 && errno != ENOENT) fail("could not release a CI lease");
  if (::fsync(working_fd) != 0 || ::fsync(leases_fd) != 0) fail("could not commit CI release");
  reconcileWorkflowGroups(root, ci_fd, spool_fd, working_fd);
  return true;
}

void releaseCiJob(const std::filesystem::path& state_root, std::string_view job_id) {
  if (!isValidCiId(job_id)) fail("refusing to release an invalid CI job id");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return;
  Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
  if (missing) return;
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor leases_fd(ensureDirAt(ci_fd, "leases"));
  lockExclusive(spool_fd);
  const std::string name = std::string(job_id) + ".ini";
  if (::unlinkat(working_fd, name.c_str(), 0) != 0 && errno != ENOENT) fail("could not release a CI job");
  if (::unlinkat(leases_fd, name.c_str(), 0) != 0 && errno != ENOENT) fail("could not release a CI lease");
  if (::fsync(working_fd) != 0 || ::fsync(leases_fd) != 0) fail("could not commit CI release");
  reconcileWorkflowGroups(root, ci_fd, spool_fd, working_fd);
}

std::filesystem::path prepareCiRunDirectory(const std::filesystem::path& state_root,
                                            std::string_view project_name, std::string_view run_id) {
  if (!isValidProjectName(project_name)) fail("invalid project name for a CI run");
  if (!isValidCiId(run_id)) fail("invalid CI run id");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor runs_fd(ensureDirAt(ci_fd, "runs"));
  Descriptor project_fd(ensureDirAt(runs_fd, std::string(project_name)));
  Descriptor run_fd(ensureDirAt(project_fd, std::string(run_id)));
  Descriptor steps_fd(ensureDirAt(run_fd, "steps"));
  return root / "ci" / "runs" / std::string(project_name) / std::string(run_id);
}

std::filesystem::path prepareCiIncomingDirectory(const std::filesystem::path& state_root,
                                                 std::string_view project_name, std::string_view run_id) {
  if (!isValidProjectName(project_name)) fail("invalid project name for CI staging");
  if (!isValidCiId(run_id)) fail("invalid CI run id");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor runs_fd(ensureDirAt(ci_fd, "runs"));
  Descriptor project_fd(ensureDirAt(runs_fd, std::string(project_name)));
  Descriptor run_fd(ensureDirAt(project_fd, std::string(run_id)));
  Descriptor incoming_fd(ensureDirAt(run_fd, "incoming"));
  return root / "ci" / "runs" / std::string(project_name) / std::string(run_id) / "incoming";
}

namespace {

enum class RecordWriter { kRun, kPublication };

// Written before the final record, so that no crash can lose it.
void noteFinished(int ci, const std::string& project, const std::string& run_id) {
  Descriptor finished(ensureDirAt(ci, "finished"));
  atomicWriteAt(finished, run_id + ".ini", "schema_version=1\nproject=" + project + "\n");
}

CiRecordWrite storeRunRecord(const std::filesystem::path& state_root, CiRunRecord record, bool create,
                             RecordWriter writer) {
  if (!validJobMembership(record.run_id, record.parent_run_id, record.workflow_job) || !isValidCiId(record.run_id) || !isValidProjectName(record.project_name) ||
      !isValidObjectId(record.commit_id)) {
    fail("refusing to write an invalid CI run record");
  }
  if (record.detail.size() > kMaximumCiDetailBytes) fail("a CI run detail exceeds its size limit");
  if (serializeRun(record).size() > kMaximumCiRunRecordBytes) fail("a CI run record exceeds its size limit");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  const auto directory = [&](int parent, const std::string& name) {
    return create ? ensureDirAt(parent, name) : openDirAt(parent, name, &missing);
  };
  Descriptor ci_fd(directory(root_fd, "ci"));
  if (missing) return CiRecordWrite::kGone;
  Descriptor runs_fd(directory(ci_fd, "runs"));
  if (missing) return CiRecordWrite::kGone;
  Descriptor project_fd(directory(runs_fd, record.project_name));
  if (missing) return CiRecordWrite::kGone;
  // Reading the old record, judging the change and writing the new one are one
  // step for every process. This lock is taken last and nothing is locked
  // under it: a caller may hold the queue lock or the run's publication lock.
  lockExclusive(project_fd);
  Descriptor run_fd(directory(project_fd, record.run_id));
  if (missing) return CiRecordWrite::kGone;
  bool absent = false;
  std::string stored;
  std::optional<CiRunRecord> known;
  try {
    stored = readCappedAt(run_fd, "run.ini", kMaximumCiRunRecordBytes, &absent);
    if (!absent) known = parseStored(stored, parseRun);
  } catch (const DamagedRecord& error) {
    setAside(run_fd, "run.ini", "ci/runs/" + record.project_name + "/" + record.run_id, error.what());
    stored.clear();
  }
  if (!known && absent && !create) return CiRecordWrite::kGone;
  if (known) {
    if (known->attempt > record.attempt) return CiRecordWrite::kNewerAttempt;
    // Facts from when the run was queued stay with it; a runner's own record
    // of its work does not repeat them.
    if (record.queued_epoch_seconds == 0) record.queued_epoch_seconds = known->queued_epoch_seconds;
    if (record.rerun_of.empty()) record.rerun_of = known->rerun_of;
    if (record.origin.empty()) record.origin = known->origin;
  }
  const std::string content = serializeRun(record);
  if (known && content == stored) return CiRecordWrite::kStored;
  if (known && !ciRunStatusIsActive(known->status) && writer != RecordWriter::kPublication)
    return CiRecordWrite::kFinal;
  // A workflow's own result is not final before its outputs are published.
  if (writer == RecordWriter::kRun && record.parent_run_id.empty() && !ciRunStatusIsActive(record.status) &&
      ::faccessat(run_fd, "workflow.ini", F_OK, AT_SYMLINK_NOFOLLOW) != 0)
    noteFinished(ci_fd, record.project_name, record.run_id);
  atomicWriteAt(run_fd, "run.ini", content);
  return CiRecordWrite::kStored;
}

}  // namespace

CiRecordWrite writeCiRunRecord(const std::filesystem::path& state_root, const CiRunRecord& record) {
  return storeRunRecord(state_root, record, true, RecordWriter::kRun);
}

CiRecordWrite updateCiRunRecord(const std::filesystem::path& state_root, const CiRunRecord& record) {
  return storeRunRecord(state_root, record, false, RecordWriter::kRun);
}

CiRecordWrite publishCiRunRecord(const std::filesystem::path& state_root, const CiRunRecord& record) {
  return storeRunRecord(state_root, record, true, RecordWriter::kPublication);
}

std::vector<CiRunRecord> listCiFinishedRuns(const std::filesystem::path& state_root) {
  std::vector<CiRunRecord> runs;
  const auto root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return runs;
  Descriptor finished(openDirAt(ci_fd, "finished", &missing));
  if (missing) return runs;
  auto names = listNames(finished);
  std::sort(names.begin(), names.end());
  for (const auto& name : names) {
    if (!endsWith(name, ".ini")) continue;
    const std::string id = name.substr(0, name.size() - 4);
    if (!isValidCiId(id)) continue;
    try {
      const auto content = readCappedAt(finished, name, 256, &missing);
      if (missing) continue;
      const auto lines = frame(content);
      if (lines.size() != 2 || lines[0] != "schema_version=1") continue;
      const std::string project(expectField(lines[1], "project="));
      if (!isValidProjectName(project)) continue;
      auto run = loadCiRun(root, project, id);
      // Noted, but not written yet (or, after a crash, never): the run goes on
      // and is noted again when it really ends.
      if (!run || ciRunStatusIsActive(run->status)) continue;
      Descriptor run_fd(openRunDir(root, project, id, &missing));
      if (missing) continue;
      if (::faccessat(run_fd, "workflow.ini", F_OK, AT_SYMLINK_NOFOLLOW) == 0 && !outputsCommitted(run_fd)) continue;
      runs.push_back(std::move(*run));
    } catch (const std::exception& error) {
      reportOnce("ci/finished/" + name + ": " + error.what());
    }
  }
  return runs;
}

void acknowledgeCiFinishedRun(const std::filesystem::path& state_root, std::string_view run_id) {
  if (!isValidCiId(run_id)) return;
  Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return;
  Descriptor finished(openDirAt(ci_fd, "finished", &missing));
  if (missing) return;
  if (::unlinkat(finished, (std::string(run_id) + ".ini").c_str(), 0) != 0 && errno != ENOENT)
    fail("could not acknowledge a finished run");
}

void completeCiPublication(const std::filesystem::path& state_root, const CiRunRecord& record) {
  const auto root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  noteFinished(ci_fd, record.project_name, record.run_id);
  publishCiRunRecord(root, record);
  bool missing = false;
  Descriptor run_fd(openRunDir(root, record.project_name, record.run_id, &missing));
  if (missing) fail("the run of a finished workflow is gone");
  atomicWriteAt(run_fd, "outputs-committed", record.commit_id + "\n");
  for (const char* name : {"outputs-pending", "publication.ini", "cancel"}) ::unlinkat(run_fd, name, 0);
  Descriptor groups(openDirAt(ci_fd, "groups", &missing));
  if (missing) return;
  // Reconciliation drops the marker of a published workflow when this fails.
  ::unlinkat(groups, (record.run_id + ".unpublished").c_str(), 0);
}

bool abandonCiPublication(const std::filesystem::path& state_root, std::string_view project_name,
                          std::string_view run_id, CiRunStatus status, const std::string& reason, bool wait) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) fail("invalid run to give up publishing");
  bool missing = false;
  Descriptor run_fd(openRunDir(state_root, project_name, run_id, &missing));
  if (missing) return false;
  if (wait) lockExclusive(run_fd);
  else if (!tryLockExclusive(run_fd)) return false;
  if (outputsCommitted(run_fd)) return false;
  auto record = loadCiRun(state_root, project_name, run_id);
  if (!record || !record->parent_run_id.empty() || ciRunStatusIsActive(record->status)) return false;
  if (record->status == CiRunStatus::Success) {
    record->status = status;
    record->detail = reason;
  } else if (status != CiRunStatus::Cancelled) {
    record->detail += "; " + reason;
  }
  if (record->detail.size() > kMaximumCiDetailBytes) record->detail.resize(kMaximumCiDetailBytes);
  completeCiPublication(state_root, *record);
  return true;
}

std::filesystem::path prepareCiArtifactDirectory(const std::filesystem::path& state_root,
                                                 std::string_view project_name, std::string_view run_id) {
  if (!isValidProjectName(project_name)) fail("invalid project name for a CI artifact");
  if (!isValidCiId(run_id)) fail("invalid CI run id");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor runs_fd(ensureDirAt(ci_fd, "runs"));
  Descriptor project_fd(ensureDirAt(runs_fd, std::string(project_name)));
  Descriptor run_fd(ensureDirAt(project_fd, std::string(run_id)));
  Descriptor artifacts_fd(ensureDirAt(run_fd, "artifacts"));
  return root / "ci" / "runs" / std::string(project_name) / std::string(run_id) / "artifacts";
}

void writeCiArtifactRecord(const std::filesystem::path& state_root, std::string_view project_name,
                           std::string_view run_id, const CiArtifactRecord& record) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id) || !isValidCiArtifactName(record.name)) {
    fail("refusing to write an invalid CI artifact record");
  }
  const std::string content = serializeArtifact(record);
  if (content.size() > kMaximumCiArtifactRecordBytes) fail("a CI artifact record exceeds its size limit");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor runs_fd(ensureDirAt(ci_fd, "runs"));
  Descriptor project_fd(ensureDirAt(runs_fd, std::string(project_name)));
  Descriptor run_fd(ensureDirAt(project_fd, std::string(run_id)));
  Descriptor artifacts_fd(ensureDirAt(run_fd, "artifacts"));
  atomicWriteAt(artifacts_fd, record.name + ".ini", content);
}

// Loads a run's artifact sidecars from an already-open run directory descriptor.
// Never throws: a malformed sidecar is skipped so the dashboard still renders.
static std::vector<CiArtifactRecord> loadArtifactsFor(int run_fd) {
  std::vector<CiArtifactRecord> artifacts;
  try {
    bool missing = false;
    Descriptor artifacts_fd(openDirAt(run_fd, "artifacts", &missing));
    if (missing) return artifacts;
    std::vector<std::string> names;
    for (std::string& name : listNames(artifacts_fd)) {
      if (endsWith(name, ".ini")) names.push_back(std::move(name));
    }
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
      try {
        bool record_missing = false;
        const std::string content = readCappedAt(artifacts_fd, name, kMaximumCiArtifactRecordBytes, &record_missing);
        if (record_missing) continue;
        artifacts.push_back(parseArtifact(content));
      } catch (const std::exception&) {
      }
    }
  } catch (const std::exception&) {
  }
  return artifacts;
}

std::vector<CiRunRecord> ciRunsToShow(const std::vector<CiRunRecord>& newest_first, std::size_t* queued) {
  std::vector<CiRunRecord> shown;
  std::size_t pending = 0;
  const CiRunRecord* newest_pending = nullptr;
  for (const CiRunRecord& run : newest_first) {
    if (run.status == CiRunStatus::Running) {
      shown.push_back(run);
    } else if (run.status == CiRunStatus::Pending) {
      if (newest_pending == nullptr) newest_pending = &run;
      ++pending;
    }
  }
  if (newest_pending != nullptr) shown.push_back(*newest_pending);
  if (shown.empty() && !newest_first.empty()) shown.push_back(newest_first.front());
  if (queued != nullptr) *queued = pending;
  return shown;
}

std::vector<CiRunRecord> loadCiRuns(const std::filesystem::path& state_root,
                                    std::string_view project_name, std::size_t maximum, bool workflows_only) {
  std::vector<CiRunRecord> runs;
  if (maximum == 0 || !isValidProjectName(project_name)) return runs;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return runs;
  Descriptor runs_fd(openDirAt(ci_fd, "runs", &missing));
  if (missing) return runs;
  Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &missing));
  if (missing) return runs;

  std::vector<std::string> ids;
  for (std::string& name : listNames(project_fd)) {
    if (isValidCiId(name)) ids.push_back(std::move(name));
  }
  std::sort(ids.begin(), ids.end(), std::greater<>());
  for (const std::string& id : ids) {
    if (runs.size() >= maximum) break;
    try {
      bool run_missing = false;
      Descriptor run_fd(openDirAt(project_fd, id, &run_missing));
      if (run_missing) continue;
      bool record_missing = false;
      const std::string content = readCappedAt(run_fd, "run.ini", kMaximumCiRunRecordBytes, &record_missing);
      if (record_missing) continue;
      CiRunRecord run = parseRun(content);
      if (workflows_only && !run.parent_run_id.empty()) continue;
      run.artifacts = loadArtifactsFor(run_fd);
      runs.push_back(std::move(run));
    } catch (const std::exception&) {
      // A run that cannot be read is skipped rather than failing the dashboard.
    }
  }
  return runs;
}

std::optional<CiRunRecord> loadCiRun(const std::filesystem::path& state_root,
                                     std::string_view project_name, std::string_view run_id) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) return std::nullopt;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor runs_fd(openDirAt(ci_fd, "runs", &missing));
    if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &missing));
    if (missing) return std::nullopt;
    Descriptor run_fd(openDirAt(project_fd, std::string(run_id), &missing));
    if (missing) return std::nullopt;
    bool record_missing = false;
    const std::string content = readCappedAt(run_fd, "run.ini", kMaximumCiRunRecordBytes, &record_missing);
    if (record_missing) return std::nullopt;
    CiRunRecord run = parseRun(content);
    run.artifacts = loadArtifactsFor(run_fd);
    return run;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<std::string> readCiRunLog(const std::filesystem::path& state_root,
                                        std::string_view project_name, std::string_view run_id,
                                        std::size_t step_index, std::size_t cap) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) return std::nullopt;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor runs_fd(openDirAt(ci_fd, "runs", &missing));
    if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &missing));
    if (missing) return std::nullopt;
    Descriptor run_fd(openDirAt(project_fd, std::string(run_id), &missing));
    if (missing) return std::nullopt;
    Descriptor steps_fd(openDirAt(run_fd, "steps", &missing));
    if (missing) return std::nullopt;
    bool log_missing = false;
    const std::string content = readCappedAt(steps_fd, std::to_string(step_index) + ".log", cap, &log_missing);
    if (log_missing) return std::nullopt;
    return content;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<CiLogTail> readCiRunLogTail(const std::filesystem::path& state_root, std::string_view project_name,
                                          std::string_view run_id, std::size_t step_index, std::size_t max_bytes) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) return std::nullopt;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor runs_fd(openDirAt(ci_fd, "runs", &missing));
    if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &missing));
    if (missing) return std::nullopt;
    Descriptor run_fd(openDirAt(project_fd, std::string(run_id), &missing));
    if (missing) return std::nullopt;
    Descriptor steps_fd(openDirAt(run_fd, "steps", &missing));
    if (missing) return std::nullopt;
    const std::string name = std::to_string(step_index) + ".log";
    const int raw = ::openat(steps_fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (raw < 0) return std::nullopt;
    Descriptor file(raw);
    struct stat status {};
    if (::fstat(file, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != geteuid() ||
        (status.st_mode & 0077) != 0 || status.st_size < 0) {
      return std::nullopt;
    }
    CiLogTail tail;
    tail.total = static_cast<std::uint64_t>(status.st_size);
    const std::uint64_t start = tail.total > max_bytes ? tail.total - max_bytes : 0;
    tail.bytes.resize(static_cast<std::size_t>(tail.total - start));
    std::size_t got = 0;
    while (got < tail.bytes.size()) {
      const ssize_t received =
          ::pread(file, tail.bytes.data() + got, tail.bytes.size() - got, static_cast<off_t>(start + got));
      if (received < 0 && errno == EINTR) continue;
      if (received <= 0) break;
      got += static_cast<std::size_t>(received);
    }
    tail.bytes.resize(got);
    return tail;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<std::string> readCiRunLogChunk(const std::filesystem::path& state_root,
                                             std::string_view project_name, std::string_view run_id,
                                             std::size_t step_index, std::uint64_t offset, std::size_t cap) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id) || cap == 0) return std::nullopt;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor runs_fd(openDirAt(ci_fd, "runs", &missing));
    if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &missing));
    if (missing) return std::nullopt;
    Descriptor run_fd(openDirAt(project_fd, std::string(run_id), &missing));
    if (missing) return std::nullopt;
    Descriptor steps_fd(openDirAt(run_fd, "steps", &missing));
    if (missing) return std::nullopt;
    const std::string name = std::to_string(step_index) + ".log";
    const int raw = ::openat(steps_fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (raw < 0) {
      if (errno == ENOENT) return std::nullopt;  // the step has not begun writing
      fail("could not open a CI step log");
    }
    Descriptor file(raw);
    struct stat status {};
    if (::fstat(file, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != geteuid() ||
        (status.st_mode & 0077) != 0 || status.st_size < 0) {
      fail("a CI step log is unsafe");
    }
    const std::uint64_t size = static_cast<std::uint64_t>(status.st_size);
    if (offset >= size) return std::string{};  // present, but nothing new past the offset
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(size - offset, cap));
    std::string content(want, '\0');
    std::size_t got = 0;
    while (got < want) {
      const ssize_t received =
          ::pread(file, content.data() + got, want - got, static_cast<off_t>(offset + got));
      if (received < 0 && errno == EINTR) continue;
      if (received <= 0) break;  // a short read returns what is available so far
      got += static_cast<std::size_t>(received);
    }
    content.resize(got);
    return content;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

CiStoredFile::~CiStoredFile() { if (descriptor_ >= 0) ::close(descriptor_); }
CiStoredFile::CiStoredFile(CiStoredFile&& other) noexcept
    : descriptor_(other.descriptor_), size_(other.size_) { other.descriptor_ = -1; }
CiStoredFile& CiStoredFile::operator=(CiStoredFile&& other) noexcept {
  if (this != &other) {
    if (descriptor_ >= 0) ::close(descriptor_);
    descriptor_ = other.descriptor_; size_ = other.size_; other.descriptor_ = -1;
  }
  return *this;
}

namespace {
std::optional<CiStoredFile> openStoredFileAt(int directory, const std::string& name) {
  const int raw = ::openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (raw < 0) return std::nullopt;
  Descriptor file(raw);
  struct stat status {};
  if (::fstat(file, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != geteuid() ||
      (status.st_mode & 0077) != 0 || status.st_size < 0) return std::nullopt;
  return CiStoredFile(file.release(), static_cast<std::uint64_t>(status.st_size));
}
}

std::optional<CiStoredFile> openCiArtifact(const std::filesystem::path& state_root,
                                           std::string_view project, std::string_view run,
                                           std::string_view name) {
  if (!isValidProjectName(project) || !isValidCiId(run) || !isValidCiArtifactName(name)) return std::nullopt;
  try {
    Descriptor root(openDir(validatedMetadataRoot(state_root)));
    bool missing = false;
    Descriptor ci(openDirAt(root, "ci", &missing)); if (missing) return std::nullopt;
    Descriptor runs(openDirAt(ci, "runs", &missing)); if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(runs, std::string(project), &missing)); if (missing) return std::nullopt;
    Descriptor run_fd(openDirAt(project_fd, std::string(run), &missing)); if (missing) return std::nullopt;
    Descriptor artifacts(openDirAt(run_fd, "artifacts", &missing)); if (missing) return std::nullopt;
    return openStoredFileAt(artifacts, std::string(name) + ".tar");
  } catch (const std::exception&) { return std::nullopt; }
}

std::optional<std::string> readCiArtifact(const std::filesystem::path& state_root,
                                          std::string_view project_name, std::string_view run_id,
                                          std::string_view artifact_name, std::size_t cap) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id) || !isValidCiArtifactName(artifact_name)) {
    return std::nullopt;
  }
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor runs_fd(openDirAt(ci_fd, "runs", &missing));
    if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &missing));
    if (missing) return std::nullopt;
    Descriptor run_fd(openDirAt(project_fd, std::string(run_id), &missing));
    if (missing) return std::nullopt;
    Descriptor artifacts_fd(openDirAt(run_fd, "artifacts", &missing));
    if (missing) return std::nullopt;
    bool blob_missing = false;
    const std::string content =
        readCappedAt(artifacts_fd, std::string(artifact_name) + ".tar", cap, &blob_missing);
    if (blob_missing) return std::nullopt;
    return content;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

namespace {

// Opens an existing ci/runs/<project>/<run> directory, reporting absence via
// `missing` rather than throwing. Returns -1 (and sets missing) when any parent
// or the run directory itself is absent; the caller owns the returned fd.
int openRunDir(const std::filesystem::path& state_root, std::string_view project_name,
               std::string_view run_id, bool* missing) {
  *missing = true;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool absent = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &absent));
  if (absent) return -1;
  Descriptor runs_fd(openDirAt(ci_fd, "runs", &absent));
  if (absent) return -1;
  Descriptor project_fd(openDirAt(runs_fd, std::string(project_name), &absent));
  if (absent) return -1;
  const int run_fd = openDirAt(project_fd, std::string(run_id), &absent);
  if (absent) return -1;
  *missing = false;
  return run_fd;
}

constexpr char kCancelMarkerName[] = "cancel";

}  // namespace

bool requestCiCancel(const std::filesystem::path& state_root, std::string_view project_name,
                     std::string_view run_id) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) {
    fail("refusing to cancel an invalid CI run");
  }
  bool missing = false;
  Descriptor run_fd(openRunDir(state_root, project_name, run_id, &missing));
  if (missing) return false;
  // Without the run's own lock: a publication holds that one for as long as it
  // takes to store a release or to unpack a site, and most callers hold the
  // queue, which must not wait for it. The publication writes its marker and
  // then removes this one; here it is the other way round. So whichever comes
  // second sees the other, and nothing is left of a request that came too late.
  if (outputsCommitted(run_fd)) return true;
  // The marker says all it can say once it exists. A superseded workflow is
  // asked to stop on every pass over the queue until it has.
  struct stat status {};
  if (::fstatat(run_fd, kCancelMarkerName, &status, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(status.st_mode)) return true;
  atomicWriteAt(run_fd, kCancelMarkerName, "cancel\n");
  if (outputsCommitted(run_fd)) ::unlinkat(run_fd, kCancelMarkerName, 0);
  return true;
}

bool cancelCiRun(const std::filesystem::path& state_root, std::string_view project_name, std::string_view run_id) {
  if (!requestCiCancel(state_root, project_name, run_id)) return false;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  Descriptor working_fd(ensureDirAt(ci_fd, "working"));
  lockExclusive(spool_fd);
  // A job still in the queue ends here; one a runner holds ends when that
  // runner sees the request, or when its lease lapses.
  if (const auto queued = readJobAt(spool_fd, std::string(run_id) + ".ini");
      queued && queued->project_name == project_name && !readJobAt(working_fd, std::string(run_id) + ".ini"))
    cancelQueuedJob(root, spool_fd, *queued, "cancelled before it started");
  reconcileWorkflowGroups(root, ci_fd, spool_fd, working_fd);
  // A workflow that is over but not published has nothing left that would see
  // the request; what remains is not to publish it. One that is being published
  // at this moment decides for itself.
  for (const auto& parent : listCiUnpublishedWorkflows(root)) {
    if (parent.job_id == run_id && parent.project_name == project_name)
      abandonCiPublication(root, project_name, run_id, CiRunStatus::Cancelled, "cancelled before publishing results",
                           /*wait=*/false);
  }
  return true;
}

bool isCiCancelRequested(const std::filesystem::path& state_root, std::string_view project_name,
                         std::string_view run_id) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) return false;
  try {
    bool missing = false;
    Descriptor run_fd(openRunDir(state_root, project_name, run_id, &missing));
    if (missing) return false;
    bool marker_missing = false;
    static_cast<void>(readCappedAt(run_fd, kCancelMarkerName, 64, &marker_missing));
    if (!marker_missing) return true;
    // Read exactly one parent marker, never recurse through untrusted records.
    const auto run = loadCiRun(state_root, project_name, run_id);
    if (!run || run->parent_run_id.empty()) return false;
    Descriptor parent_fd(openRunDir(state_root, project_name, run->parent_run_id, &missing));
    if (missing) return false;
    static_cast<void>(readCappedAt(parent_fd, kCancelMarkerName, 64, &marker_missing));
    return !marker_missing;
  } catch (const std::exception&) {
    return false;
  }
}

void clearCiCancel(const std::filesystem::path& state_root, std::string_view project_name,
                   std::string_view run_id) {
  if (!isValidProjectName(project_name) || !isValidCiId(run_id)) return;
  try {
    bool missing = false;
    Descriptor run_fd(openRunDir(state_root, project_name, run_id, &missing));
    if (missing) return;
    if (::unlinkat(run_fd, kCancelMarkerName, 0) != 0 && errno != ENOENT) {
      fail("could not clear a CI cancel marker");
    }
  } catch (const std::exception&) {
    // Best effort: a leftover marker only affects the run that requested it,
    // and run ids are never reused.
  }
}

namespace {
// The largest graph the parser allows (64 jobs that all need each other's
// artifacts, 16 sisters each) stays well below this.
constexpr std::size_t kMaximumWorkflowGroupBytes = 4 * 1024 * 1024;
struct WorkflowGroup {
  CiJobRequest parent;
  std::vector<CiJobRequest> children;
};

void validateWorkflowGroup(const WorkflowGroup& group) {
  const auto& parent = group.parent;
  // Re-use the strict record parser for bounded field validation.
  (void)parseJob(serializeJob(parent));
  if (!parent.parent_run_id.empty() || group.children.empty() || group.children.size() > kMaximumCiJobs)
    fail("invalid distributed workflow parent or child count");
  std::set<std::string> ids, names;
  for (const auto& child : group.children) {
    (void)parseJob(serializeJob(child));
    if (child.parent_run_id != parent.job_id || child.project_name != parent.project_name ||
        child.commit_id != parent.commit_id || child.ref != parent.ref || child.client_id != parent.client_id ||
        child.auto_cancel != parent.auto_cancel || child.attempt != 1 ||
        child.sisters != parent.sisters || child.rerun_of != parent.rerun_of ||
        std::any_of(parent.reused_results.begin(), parent.reused_results.end(),
                    [&](const CiJobRun& reused) { return reused.job == child.workflow_job; }) ||
        !ids.insert(child.job_id).second || !names.insert(child.workflow_job).second)
      fail("inconsistent distributed workflow child");
  }
  for (const auto& child : group.children)
    for (const auto& dependency : child.needs)
      if (!ids.count(dependency)) fail("distributed dependency is not a sibling");
  std::set<std::string> ready;
  while (ready.size() != ids.size()) {
    const auto before = ready.size();
    for (const auto& child : group.children)
      if (std::all_of(child.needs.begin(), child.needs.end(), [&](const auto& id) { return ready.count(id); }))
        ready.insert(child.job_id);
    if (ready.size() == before) fail("distributed workflow contains a dependency cycle");
  }
}

std::string serializeWorkflowGroup(const WorkflowGroup& group) {
  std::string bytes = "schema_version=1\nparent_hex=" + hexEncode(serializeJob(group.parent)) + "\n";
  for (const auto& child : group.children) bytes += "child_hex=" + hexEncode(serializeJob(child)) + "\n";
  if (bytes.size() > kMaximumWorkflowGroupBytes) fail("distributed workflow exceeds its record limit");
  return bytes;
}

WorkflowGroup parseWorkflowGroup(std::string_view bytes) {
  const auto lines = frame(bytes);
  if (lines.size() < 3 || lines.size() > kMaximumCiJobs + 2 || lines[0] != "schema_version=1")
    fail("invalid distributed workflow record");
  WorkflowGroup group;
  group.parent = parseJob(fromHex(expectField(lines[1], "parent_hex="), kMaximumCiRunRecordBytes));
  for (std::size_t i = 2; i < lines.size(); ++i)
    group.children.push_back(parseJob(fromHex(expectField(lines[i], "child_hex="), kMaximumCiRunRecordBytes)));
  validateWorkflowGroup(group);
  return group;
}

CiRunRecord queuedRecord(const CiJobRequest& job) {
  CiRunRecord record;
  record.run_id = job.job_id;
  record.project_name = job.project_name;
  record.ref = job.ref;
  record.commit_id = job.commit_id;
  record.parent_run_id = job.parent_run_id;
  record.workflow_job = job.workflow_job;
  record.attempt = job.attempt;
  record.queued_epoch_seconds = job.queued_epoch_seconds;
  record.rerun_of = job.rerun_of;
  record.origin = job.origin;
  record.status = CiRunStatus::Pending;
  return record;
}

// Where files are set aside, besides the run directories themselves.
constexpr const char* kSetAsideDirectories[] = {"spool", "working", "leases", "groups", "runners"};

constexpr std::string_view kJournalSuffix = ".ini";
constexpr std::string_view kUnpublishedSuffix = ".unpublished";

// The directories reconciliation works on. The caller holds the spool lock.
struct GroupDirs {
  std::filesystem::path root;
  int ci = -1;
  int spool = -1;
  int working = -1;
  int groups = -1;
};

// A run's record, or nothing when it is missing or damaged. A damaged one is
// set aside, so that whoever writes the run next starts afresh.
std::optional<CiRunRecord> readRunOrSetAside(const std::filesystem::path& root, const std::string& project,
                                             const std::string& id, bool* was_damaged) {
  *was_damaged = false;
  bool missing = false;
  Descriptor run_fd(openRunDir(root, project, id, &missing));
  if (missing) return std::nullopt;
  const auto read = [&]() -> std::optional<CiRunRecord> {
    const std::string content = readCappedAt(run_fd, "run.ini", kMaximumCiRunRecordBytes, &missing);
    if (missing) return std::nullopt;
    return parseStored(content, parseRun);
  };
  try {
    return read();
  } catch (const DamagedRecord&) {
  }
  // Look again under the record lock: a writer may have replaced it meanwhile.
  Descriptor project_fd(openDirAt(run_fd, "..", &missing));
  if (missing) return std::nullopt;
  lockExclusive(project_fd);
  try {
    return read();
  } catch (const DamagedRecord& error) {
    setAside(run_fd, "run.ini", "ci/runs/" + project + "/" + id, error.what());
    *was_damaged = true;
    return std::nullopt;
  }
}

// The workflow definition a run directory keeps for its whole life: the same
// bytes as the journal, and so its second copy.
std::optional<WorkflowGroup> readRunWorkflow(const std::filesystem::path& root, const std::string& project,
                                             const std::string& id, std::string* bytes = nullptr) {
  bool missing = false;
  Descriptor run_fd(openRunDir(root, project, id, &missing));
  if (missing) return std::nullopt;
  try {
    std::string content = readCappedAt(run_fd, "workflow.ini", kMaximumWorkflowGroupBytes, &missing);
    if (missing) return std::nullopt;
    auto group = parseStored(content, parseWorkflowGroup);
    if (group.parent.job_id != id || group.parent.project_name != project) return std::nullopt;
    if (bytes != nullptr) *bytes = std::move(content);
    return group;
  } catch (const DamagedRecord&) {
    return std::nullopt;
  }
}

bool outputsCommitted(int run_fd) {
  bool missing = false;
  static_cast<void>(readCappedAt(run_fd, "outputs-committed", 128, &missing));
  return !missing;
}

// Ends a workflow whose definition is lost for good: neither its journal nor
// its run directory still has a readable copy. Queued jobs end, jobs that run
// are asked to stop, and the run says what happened. It publishes nothing.
void failDamagedWorkflow(const GroupDirs& dirs, const std::string& id) {
  std::optional<std::string> project = projectOfRun(dirs.ci, id);
  bool active = false;
  for (const int directory : {dirs.spool, dirs.working}) {
    for (const auto& name : listNames(directory)) {
      if (!endsWith(name, kJournalSuffix)) continue;
      const auto job = readJobAt(directory, name);
      if (!job || job->parent_run_id != id) continue;
      if (!project) project = job->project_name;
      if (directory == dirs.spool)
        cancelQueuedJob(dirs.root, dirs.spool, *job, "not started: the record of its workflow was damaged",
                        CiRunStatus::Error);
      else active = true;
    }
  }
  if (!project) return;
  if (active) requestCiCancel(dirs.root, *project, id);
  bool was_damaged = false;
  auto parent = readRunOrSetAside(dirs.root, *project, id, &was_damaged);
  if (!parent) return;
  const std::string reason = "the record of this workflow was damaged and nothing was published; run it again";
  if (ciRunStatusIsActive(parent->status)) {
    parent->finished_epoch_seconds = currentEpoch();
    parent->status = CiRunStatus::Error;
    parent->detail = reason;
    completeCiPublication(dirs.root, *parent);
  } else {
    abandonCiPublication(dirs.root, *project, id, CiRunStatus::Error, reason, /*wait=*/false);
  }
}

// Reads groups/<file>, falling back to the copy in the run directory when it is
// damaged. nullopt: there is nothing (more) to do for this file.
std::optional<WorkflowGroup> loadJournal(const GroupDirs& dirs, const std::string& file, std::string* bytes) {
  const std::string id = file.substr(0, file.size() - kJournalSuffix.size());
  std::string reason;
  try {
    bool missing = false;
    *bytes = readCappedAt(dirs.groups, file, kMaximumWorkflowGroupBytes, &missing);
    if (missing) return std::nullopt;
    auto group = parseStored(*bytes, parseWorkflowGroup);
    if (group.parent.job_id == id) return group;
    reason = "it describes another run";
  } catch (const DamagedRecord& error) {
    reason = error.what();
  }
  setAside(dirs.groups, file, "ci/groups", reason);
  if (!isValidCiId(id)) return std::nullopt;
  if (const auto project = projectOfRun(dirs.ci, id)) {
    if (auto group = readRunWorkflow(dirs.root, *project, id, bytes)) {
      atomicWriteAt(dirs.groups, file, *bytes);
      return group;
    }
  }
  failDamagedWorkflow(dirs, id);
  return std::nullopt;
}

// Whether some required job accounts for a workflow's result, in this run or
// taken over from an earlier one. If none does, the optional ones do.
bool anyRequired(const WorkflowGroup& group) {
  return !group.parent.reused_results.empty() ||
         std::any_of(group.children.begin(), group.children.end(), [](const CiJobRequest& job) { return !job.optional; });
}

// Whether a job decides its workflow's result.
bool childCounts(const WorkflowGroup& group, const CiJobRequest& child) {
  return !child.optional || !anyRequired(group);
}

// A finished job of a finished workflow whose own final record is gone (a late
// progress report of an earlier version overwrote it, or the file is damaged).
// The workflow's status was computed from the final records of all its jobs, so
// it still says what this one's was, unless another job accounts for it.
CiRunStatus impliedChildStatus(const std::filesystem::path& root, const WorkflowGroup& group,
                               const CiJobRequest& child, CiRunStatus workflow) {
  if (workflow == CiRunStatus::Cancelled) return CiRunStatus::Cancelled;
  if (!childCounts(group, child)) return CiRunStatus::Error;
  if (workflow == CiRunStatus::Success) return CiRunStatus::Success;
  for (const auto& other : group.children) {
    if (other.job_id == child.job_id || !childCounts(group, other)) continue;
    const auto record = loadCiRun(root, other.project_name, other.job_id);
    if (record && record->status == workflow) return CiRunStatus::Error;
  }
  return workflow;
}

// Settles the jobs of a finished workflow that still look unfinished although
// nothing runs or queues them. Without this the workflow would wait for them
// for ever, and with it every later run of its branch.
void settleFinishedChildren(const GroupDirs& dirs, const WorkflowGroup& group, const CiRunRecord& parent) {
  for (const auto& child : group.children) {
    bool was_damaged = false;
    auto record = readRunOrSetAside(dirs.root, child.project_name, child.job_id, &was_damaged);
    if (record && !ciRunStatusIsActive(record->status)) continue;
    if (!record && !was_damaged) continue;  // removed; publication reports it
    const std::string name = child.job_id + ".ini";
    if (readJobAt(dirs.working, name) || readJobAt(dirs.spool, name)) continue;  // still held: it will report
    if (!record) {
      record = queuedRecord(child);
      record->started_epoch_seconds = parent.started_epoch_seconds;
      record->heartbeat_epoch_seconds = parent.finished_epoch_seconds;
    }
    const auto status = impliedChildStatus(dirs.root, group, child, parent.status);
    settleRun(dirs.root, *record, status,
              status == CiRunStatus::Error ? "this job ended, but its result was lost"
                                           : "this job ended; its result is taken from the workflow's");
  }
}

// How many seconds of a run's span no job was running. `until` is the end of a
// finished run; for one in progress the current gap is not counted before the
// next job starts, because it may still turn out to be the end.
std::uint64_t idleSeconds(std::vector<std::pair<std::uint64_t, std::uint64_t>> busy, std::uint64_t until) {
  std::sort(busy.begin(), busy.end());
  std::uint64_t idle = 0;
  std::uint64_t covered = 0;
  for (const auto& [start, end] : busy) {
    if (covered != 0 && start > covered) idle += start - covered;
    covered = std::max(covered, end);
  }
  if (covered != 0 && until > covered) idle += until - covered;
  return idle;
}

// Ends the queued jobs whose needed jobs did not succeed, and those behind them
// in turn, whatever order they are declared in. Done here and not when a runner
// next asks for work, so that a workflow is over as soon as its last job is.
void skipJobsBehindFailures(const GroupDirs& dirs, const WorkflowGroup& group) {
  if (std::all_of(group.children.begin(), group.children.end(), [](const auto& child) { return child.needs.empty(); }))
    return;
  std::map<std::string, CiRunRecord> records;
  for (const auto& child : group.children) {
    if (auto record = loadCiRun(dirs.root, child.project_name, child.job_id))
      records.emplace(child.job_id, std::move(*record));
  }
  const auto failed = [&](const std::string& id) {
    const auto found = records.find(id);
    return found != records.end() && !ciRunStatusIsActive(found->second.status) &&
           found->second.status != CiRunStatus::Success;
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (const auto& child : group.children) {
      const auto own = records.find(child.job_id);
      if (own == records.end() || own->second.status != CiRunStatus::Pending ||
          std::none_of(child.needs.begin(), child.needs.end(), failed) ||
          isCiCancelRequested(dirs.root, child.project_name, child.job_id) ||
          readJobAt(dirs.working, child.job_id + ".ini"))
        continue;
      auto queued = child;
      queued.attempt = own->second.attempt;
      cancelQueuedJob(dirs.root, dirs.spool, queued, "skipped: a required job did not succeed", CiRunStatus::Skipped);
      own->second.status = CiRunStatus::Skipped;
      changed = true;
    }
  }
}

void reconcileActiveGroup(const GroupDirs& dirs, const std::string& file) {
  std::string bytes;
  const auto loaded = loadJournal(dirs, file, &bytes);
  if (!loaded) return;
  const WorkflowGroup& group = *loaded;
  const auto& parent = group.parent;
  const auto& root = dirs.root;
  prepareCiRunDirectory(root, parent.project_name, parent.job_id);
  bool missing = false;
  Descriptor parent_dir(openRunDir(root, parent.project_name, parent.job_id, &missing));
  {
    // The journal is the commit point; the run directory's copy of the same
    // immutable bytes is written after it and restored from it.
    std::string reason;
    try {
      const auto existing = readCappedAt(parent_dir, "workflow.ini", kMaximumWorkflowGroupBytes, &missing);
      if (!missing && existing != bytes) reason = "it differs from the workflow's journal";
    } catch (const DamagedRecord& error) {
      reason = error.what();
    }
    if (!reason.empty())
      setAside(parent_dir, "workflow.ini", "ci/runs/" + parent.project_name + "/" + parent.job_id, reason);
    if (missing || !reason.empty()) atomicWriteAt(parent_dir, "workflow.ini", bytes);
  }
  bool was_damaged = false;
  if (!readRunOrSetAside(root, parent.project_name, parent.job_id, &was_damaged))
    writeCiRunRecord(root, queuedRecord(parent));
  skipJobsBehindFailures(dirs, group);
  CiRunRecord summary = queuedRecord(parent);
  std::size_t done = 0;
  bool running = false;
  CiRunStatus terminal = CiRunStatus::Success;
  // Per child: its current status, and whether it is still unstarted
  // (queued, held by no runner). Optional children never set `terminal`.
  struct ChildState {
    const CiJobRequest* request;
    CiRunStatus status;
    bool unstarted;
  };
  std::vector<ChildState> states;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> busy;
  const bool any_required = anyRequired(group);
  const auto counts = [&](const CiJobRequest& child) { return !child.optional || !any_required; };
  const auto priority = [](CiRunStatus status) {
    switch (status) {
      case CiRunStatus::Error: return 6;
      case CiRunStatus::Timeout: return 5;
      case CiRunStatus::Failure: return 4;
      case CiRunStatus::Cancelled: return 3;
      case CiRunStatus::Skipped: return 2;
      default: return 0;
    }
  };
  for (const auto& child : group.children) {
    const std::string name = child.job_id + ".ini";
    auto record = readRunOrSetAside(root, child.project_name, child.job_id, &was_damaged);
    if (record && (record->parent_run_id != parent.job_id || record->workflow_job != child.workflow_job ||
                   record->commit_id != child.commit_id || record->ref != child.ref)) {
      Descriptor child_dir(openRunDir(root, child.project_name, child.job_id, &missing));
      if (!missing)
        setAside(child_dir, "run.ini", "ci/runs/" + child.project_name + "/" + child.job_id,
                 "it describes another run");
      record.reset();
      was_damaged = true;
    }
    const auto held = readJobAt(dirs.working, name);
    const bool queued = readJobAt(dirs.spool, name).has_value();
    if (!record) {
      record = queuedRecord(child);
      if (held) {
        // Its runner goes on reporting into this record.
        record->attempt = held->attempt;
        record->status = CiRunStatus::Running;
        record->started_epoch_seconds = record->heartbeat_epoch_seconds = currentEpoch();
      }
      writeCiRunRecord(root, *record);
      if (was_damaged && !held && !queued) {
        // It is neither waiting nor running, so it had ended: running it again
        // could repeat what it did, and how it ended is not known any more.
        settleRun(root, *record, CiRunStatus::Error, "the record of this job was damaged; run it again");
      }
      record = loadCiRun(root, child.project_name, child.job_id);
    }
    if (record && ciRunStatusIsActive(record->status) && !held) {
      if (isCiCancelRequested(root, child.project_name, child.job_id)) {
        auto queued_child = child;
        queued_child.attempt = record->attempt;
        cancelQueuedJob(root, dirs.spool, queued_child, "workflow cancelled before job started");
        record = loadCiRun(root, child.project_name, child.job_id);
      } else if (!queued && record->status == CiRunStatus::Running) {
        // Its runner let go of the job and left no result: a job goes back to
        // the queue by way of its queue file, never without one.
        settleRun(root, *record, CiRunStatus::Error, "its runner gave no result for this job; run it again");
        record = loadCiRun(root, child.project_name, child.job_id);
      } else if (!queued) {
        auto recovered = child;
        recovered.attempt = record->attempt;
        atomicWriteAt(dirs.spool, name, serializeJob(recovered));
      }
    }
    if (!record) fail("distributed child record disappeared");
    if (!ciRunStatusIsActive(record->status)) {
      if (!held && queued && ::unlinkat(dirs.spool, name.c_str(), 0) != 0 && errno != ENOENT)
        fail("could not retire terminal child queue entry");
      ++done;
      if (counts(child) && priority(record->status) > priority(terminal)) terminal = record->status;
    }
    running = running || held.has_value() || record->status == CiRunStatus::Running;
    states.push_back({&child, record->status,
                      ciRunStatusIsActive(record->status) && !held && record->status != CiRunStatus::Running});
    if (record->started_epoch_seconds) {
      if (!summary.started_epoch_seconds || record->started_epoch_seconds < summary.started_epoch_seconds)
        summary.started_epoch_seconds = record->started_epoch_seconds;
      busy.emplace_back(record->started_epoch_seconds,
                        ciRunStatusIsActive(record->status) ? std::numeric_limits<std::uint64_t>::max()
                                                            : record->finished_epoch_seconds);
    }
    summary.heartbeat_epoch_seconds = std::max(summary.heartbeat_epoch_seconds, record->heartbeat_epoch_seconds);
    summary.finished_epoch_seconds = std::max(summary.finished_epoch_seconds, record->finished_epoch_seconds);
  }
  supersedeCiJobsBatch(root, dirs.spool, dirs.working, group.children);
  // Once every required job is finished, an optional job no runner has
  // started is skipped unless a runner that could take it is live: a busy
  // or briefly idle matching runner still gets to build it, an absent one
  // never holds the run open. A started optional job is waited for.
  const bool required_done = std::none_of(states.begin(), states.end(), [&](const ChildState& state) {
    return counts(*state.request) && ciRunStatusIsActive(state.status);
  });
  std::vector<std::string> waiting_for;
  if (required_done && any_required) {
    std::map<std::vector<std::string>, bool> live;  // runs_on -> a matching runner is live
    for (auto& state : states) {
      if (!state.request->optional || !state.unstarted) continue;
      // A requeued or recovered job may sit in a supersede or cancel path
      // that already ended it; only a still-queued child is skipped here.
      const auto current = loadCiRun(root, state.request->project_name, state.request->job_id);
      if (!current || !ciRunStatusIsActive(current->status)) continue;
      auto found = live.find(state.request->runs_on);
      if (found == live.end())
        found = live.emplace(state.request->runs_on, matchingCiRunnerLive(root, dirs.ci, state.request->runs_on)).first;
      if (found->second) {
        waiting_for.push_back(state.request->workflow_job);
        continue;
      }
      cancelQueuedJob(root, dirs.spool, *state.request,
                      "optional job not started: no runner took it before the required jobs finished",
                      CiRunStatus::Skipped);
      state.status = CiRunStatus::Skipped;
      state.unstarted = false;
      ++done;
      summary.finished_epoch_seconds = std::max(summary.finished_epoch_seconds, currentEpoch());
    }
  }
  summary.status = done == group.children.size() ? terminal : (running ? CiRunStatus::Running : CiRunStatus::Pending);
  if (ciRunStatusIsActive(summary.status)) summary.finished_epoch_seconds = 0;
  else if (!summary.finished_epoch_seconds) summary.finished_epoch_seconds = currentEpoch();
  summary.idle_seconds = idleSeconds(std::move(busy), summary.finished_epoch_seconds);
  summary.detail = std::to_string(done) + "/" + std::to_string(group.children.size()) + " jobs completed";
  if (const auto reused = parent.reused_results.size(); reused != 0)
    summary.detail += ", " + std::to_string(reused) + " taken over from an earlier run";
  {
    // Say which optional jobs did not succeed (or are still awaited), so a
    // green run with a failed optional job never reads as a clean one.
    std::string notes;
    std::size_t noted = 0;
    for (const auto& state : states) {
      if (!state.request->optional || !any_required || ciRunStatusIsActive(state.status) ||
          state.status == CiRunStatus::Success)
        continue;
      const char* word = state.status == CiRunStatus::Failure   ? "failed"
                         : state.status == CiRunStatus::Timeout ? "timed out"
                         : state.status == CiRunStatus::Error   ? "errored"
                         : state.status == CiRunStatus::Skipped ? "skipped"
                                                                : "cancelled";
      notes += ", optional " + state.request->workflow_job + " " + word;
      ++noted;
    }
    for (const auto& name : waiting_for) {
      notes += ", waiting for optional " + name + " (a matching runner is online)";
      ++noted;
    }
    if (summary.detail.size() + notes.size() > 200)
      notes = ", " + std::to_string(noted) + " optional jobs not succeeded or still awaited";
    summary.detail += notes;
  }
  writeCiRunRecord(root, summary);
  if (!ciRunStatusIsActive(summary.status)) {
    if (!outputsCommitted(parent_dir))
      atomicWriteAt(dirs.groups, parent.job_id + std::string(kUnpublishedSuffix), serializeJob(parent));
    if (::unlinkat(dirs.groups, file.c_str(), 0) != 0 && errno != ENOENT) fail("could not retire workflow journal");
    if (::fsync(dirs.groups) != 0) fail("could not commit workflow completion");
  }
}

// A finished workflow whose outputs are still to be published: makes sure that
// publication can go ahead (every job has a final record) or never will.
void reconcileUnpublishedGroup(const GroupDirs& dirs, const std::string& file) {
  const std::string id = file.substr(0, file.size() - kUnpublishedSuffix.size());
  const auto drop = [&] {
    if (::unlinkat(dirs.groups, file.c_str(), 0) != 0 && errno != ENOENT)
      fail("could not retire a workflow's publication marker");
    if (::fsync(dirs.groups) != 0) fail("could not commit a workflow's publication marker");
  };
  bool missing = false;
  std::optional<std::string> project;
  std::string reason;
  try {
    const auto content = readCappedAt(dirs.groups, file, kMaximumCiRunRecordBytes, &missing);
    if (missing) return;
    const auto marker = parseStored(content, parseJob);
    if (marker.job_id == id) project = marker.project_name;
    else reason = "it names another run";
  } catch (const DamagedRecord& error) {
    reason = error.what();
  }
  if (!reason.empty()) {
    setAside(dirs.groups, file, "ci/groups", reason);
    if (!isValidCiId(id)) return;
    project = projectOfRun(dirs.ci, id);
    if (!project) return;
  }
  Descriptor run_fd(openRunDir(dirs.root, *project, id, &missing));
  if (missing || outputsCommitted(run_fd)) { drop(); return; }
  std::string bytes;
  const auto group = readRunWorkflow(dirs.root, *project, id, &bytes);
  if (!group) {
    failDamagedWorkflow(dirs, id);
    drop();
    return;
  }
  bool was_damaged = false;
  const auto parent = readRunOrSetAside(dirs.root, *project, id, &was_damaged);
  if (!parent || ciRunStatusIsActive(parent->status) || parent->commit_id != group->parent.commit_id ||
      parent->ref != group->parent.ref || !parent->parent_run_id.empty()) {
    if (!parent && !was_damaged) { drop(); return; }
    // The summary is derived from the jobs; derive it again.
    atomicWriteAt(dirs.groups, id + std::string(kJournalSuffix), bytes);
    drop();
    return;
  }
  if (!reason.empty()) atomicWriteAt(dirs.groups, file, serializeJob(group->parent));
  settleFinishedChildren(dirs, *group, *parent);
}

// Brings every workflow's records in line with its jobs. One workflow that
// cannot be handled never keeps the others from being.
void reconcileWorkflowGroups(const std::filesystem::path& root, int ci, int spool, int working) {
  bool missing = false;
  Descriptor groups(openDirAt(ci, "groups", &missing));
  if (missing) return;
  const GroupDirs dirs{root, ci, spool, working, groups};
  auto files = listNames(groups);
  std::sort(files.begin(), files.end());
  for (const auto& file : files) {
    try {
      if (endsWith(file, kJournalSuffix)) reconcileActiveGroup(dirs, file);
      else if (endsWith(file, kUnpublishedSuffix)) reconcileUnpublishedGroup(dirs, file);
    } catch (const std::exception& error) {
      reportOnce("ci/groups/" + file + ": " + error.what());
    }
  }
}
}  // namespace

void enqueueCiWorkflowJobs(const std::filesystem::path& state_root, const CiJobRequest& parent,
                           const std::vector<CiJobRequest>& children) {
  const WorkflowGroup group{parent, children};
  validateWorkflowGroup(group);
  const auto bytes = serializeWorkflowGroup(group);
  const auto root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci(ensureDirAt(root_fd, "ci"));
  Descriptor spool(ensureDirAt(ci, "spool"));
  Descriptor working(ensureDirAt(ci, "working"));
  Descriptor groups(ensureDirAt(ci, "groups"));
  lockExclusive(spool);
  bool missing = false;
  Descriptor parent_dir(openRunDir(root, parent.project_name, parent.job_id, &missing));
  if (!missing) {
    const auto old = readCappedAt(parent_dir, "workflow.ini", kMaximumWorkflowGroupBytes, &missing);
    if (!missing) {
      if (old != bytes) fail("refusing to replace an existing workflow graph");
      reconcileWorkflowGroups(root, ci, spool, working);
      return;
    }
    if (loadCiRun(root, parent.project_name, parent.job_id)) fail("parent ID already belongs to a run");
  }
  const auto existing = readCappedAt(groups, parent.job_id + ".ini", kMaximumWorkflowGroupBytes, &missing);
  if (!missing && existing != bytes) fail("refusing to replace a workflow journal");
  if (missing) {
    for (const auto& child : children)
      if (loadCiRun(root, child.project_name, child.job_id) || readJobAt(spool, child.job_id + ".ini") ||
          readJobAt(working, child.job_id + ".ini")) fail("child ID already belongs to a job");
    // The journal is the commit point. Recovery writes every child from these
    // immutable bytes before claim selection, even after process termination.
    atomicWriteAt(groups, parent.job_id + ".ini", bytes);
  }
  reconcileWorkflowGroups(root, ci, spool, working);
}

std::optional<CiJobRequest> loadCiWorkflowParent(const std::filesystem::path& state_root,
                                                 std::string_view project, std::string_view parent_run_id) {
  if (!isValidProjectName(project) || !isValidCiId(parent_run_id)) return std::nullopt;
  auto group = readRunWorkflow(state_root, std::string(project), std::string(parent_run_id));
  if (!group) return std::nullopt;
  return std::move(group->parent);
}

std::vector<CiJobRequest> loadCiWorkflowJobs(const std::filesystem::path& state_root,
                                          std::string_view project, std::string_view parent_run_id) {
  if (!isValidProjectName(project) || !isValidCiId(parent_run_id)) return {};
  bool missing = false;
  Descriptor run(openRunDir(state_root, project, parent_run_id, &missing));
  if (missing) return {};
  const auto bytes = readCappedAt(run, "workflow.ini", kMaximumWorkflowGroupBytes, &missing);
  if (missing) return {};
  auto group = parseWorkflowGroup(bytes);
  if (group.parent.project_name != project || group.parent.job_id != parent_run_id)
    fail("distributed workflow identity mismatch");
  return std::move(group.children);
}

CiJobsReport loadCiJobsReport(const std::filesystem::path& state_root,
    std::string_view project, std::string_view parent_run_id) {
  CiJobsReport report{std::string(parent_run_id), {}};
  for (const auto& job : loadCiWorkflowJobs(state_root, project, parent_run_id)) {
    CiWorkflowJobSummary summary{job.workflow_job, job.job_id, CiRunStatus::Error, {}, job.runs_on, job.optional};
    // A job whose record is damaged is shown as an error rather than hiding
    // all the others.
    if (const auto child = loadCiRun(state_root, project, job.job_id);
        child && child->parent_run_id == parent_run_id && child->workflow_job == job.workflow_job) {
      summary.status = child->status;
      summary.placement = {child->runner, child->attempt};
    }
    report.jobs.push_back(std::move(summary));
  }
  return report;
}

void refreshCiWorkflowGroups(const std::filesystem::path& state_root) {
  const auto root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci(ensureDirAt(root_fd, "ci"));
  Descriptor spool(ensureDirAt(ci, "spool"));
  Descriptor working(ensureDirAt(ci, "working"));
  lockExclusive(spool);
  reconcileWorkflowGroups(root, ci, spool, working);
}

bool isCiRunUnpublished(const std::filesystem::path& state_root, std::string_view run_id) {
  if (!isValidCiId(run_id)) return false;
  struct stat status {};
  const auto marker = state_root / "ci" / "groups" / (std::string(run_id) + std::string(kUnpublishedSuffix));
  return ::lstat(marker.c_str(), &status) == 0 && S_ISREG(status.st_mode);
}

std::vector<CiJobRequest> listCiUnpublishedWorkflows(const std::filesystem::path& state_root) {
  std::vector<CiJobRequest> pending;
  const auto root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci(openDirAt(root_fd, "ci", &missing));
  if (missing) return pending;
  Descriptor groups(openDirAt(ci, "groups", &missing));
  if (missing) return pending;
  // Read-only: reconcileWorkflowGroups, under the queue lock, repairs or retires
  // whatever is skipped here.
  for (const auto& file : listNames(groups)) {
    if (!endsWith(file, kUnpublishedSuffix)) continue;
    const std::string id = file.substr(0, file.size() - kUnpublishedSuffix.size());
    if (!isValidCiId(id)) continue;
    try {
      const auto marker = readJobAt(groups, file);
      if (!marker || marker->job_id != id) continue;
      const auto record = loadCiRun(root, marker->project_name, id);
      if (!record || !record->parent_run_id.empty() || ciRunStatusIsActive(record->status)) continue;
      Descriptor run(openRunDir(root, marker->project_name, id, &missing));
      if (missing || outputsCommitted(run)) continue;
      auto group = readRunWorkflow(root, marker->project_name, id);
      if (!group || group->parent.commit_id != record->commit_id || group->parent.ref != record->ref) continue;
      pending.push_back(std::move(group->parent));
    } catch (const std::exception& error) {
      reportOnce("ci/groups/" + file + ": " + error.what());
    }
  }
  return pending;
}

namespace {

std::string serializeRunnerRecord(const CiRunnerRecord& record) {
  return "schema_version=2\n"
         "enabled=" + std::string(record.enabled ? "true" : "false") + "\n"
         "last_seen_epoch=" + std::to_string(record.last_seen_epoch_seconds) + "\n"
         "version_hex=" + hexEncode(record.version) + "\n"
         "labels=" + formatCiLabelList(record.labels) + "\n";
}

CiRunnerRecord parseRunnerRecord(std::string_view name, std::string_view content) {
  const std::vector<std::string_view> lines = frame(content);
  const bool v2 = lines.size() == 5 && lines[0] == "schema_version=2";
  if (!v2 && (lines.size() != 4 || lines[0] != "schema_version=1")) fail("a runner record has the wrong shape");
  CiRunnerRecord record;
  record.name = std::string(name);
  const std::string_view enabled = expectField(lines[1], "enabled=");
  if (enabled != "true" && enabled != "false") fail("a runner record has an invalid flag");
  record.enabled = enabled == "true";
  record.last_seen_epoch_seconds = parseEpoch(expectField(lines[2], "last_seen_epoch="));
  record.version = fromHex(expectField(lines[3], "version_hex="), 128);
  if (v2) {
    std::optional<std::vector<std::string>> labels = parseCiLabelList(expectField(lines[4], "labels="));
    if (!labels.has_value()) fail("a runner record has invalid labels");
    record.labels = std::move(*labels);
  }
  return record;
}

// A damaged record reads as a disabled runner: whether the owner had disabled
// it, and which labels it may serve, is no longer known, and an absent record
// would let it register itself anew as an enabled one.
std::optional<CiRunnerRecord> readRunnerRecordAt(int runners_fd, std::string_view name, bool* was_damaged = nullptr) {
  bool absent = false;
  try {
    const std::string content = readCappedAt(runners_fd, std::string(name) + ".ini", 4096, &absent);
    if (absent) return std::nullopt;
    return parseStored(content, [&](std::string_view bytes) { return parseRunnerRecord(name, bytes); });
  } catch (const DamagedRecord&) {
    if (was_damaged != nullptr) *was_damaged = true;
    CiRunnerRecord record;
    record.name = std::string(name);
    record.enabled = false;
    return record;
  }
}

const char kArtifactFetchSuffix[] = ".artifact-fetch";

}  // namespace

void writeCiRunnerRecord(const std::filesystem::path& state_root, const CiRunnerRecord& record) {
  if (!isValidClientId(record.name) || record.name == kCiPrimaryRunnerName || record.version.size() > 128) {
    fail("refusing to write an invalid runner record");
  }
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor runners_fd(ensureDirAt(ci_fd, "runners"));
  lockExclusive(runners_fd);
  atomicWriteAt(runners_fd, record.name + ".ini", serializeRunnerRecord(record));
}

bool updateCiRunnerRecord(const std::filesystem::path& state_root, std::string_view name,
                          const std::function<bool(std::optional<CiRunnerRecord>&)>& mutate) {
  if (!isValidClientId(name) || name == kCiPrimaryRunnerName) {
    fail("refusing to update an invalid runner record");
  }
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor runners_fd(ensureDirAt(ci_fd, "runners"));
  lockExclusive(runners_fd);
  bool was_damaged = false;
  std::optional<CiRunnerRecord> record = readRunnerRecordAt(runners_fd, name, &was_damaged);
  if (was_damaged) {
    setAside(runners_fd, std::string(name) + ".ini", "ci/runners",
             "malformed; the runner is disabled until it is enabled again");
    atomicWriteAt(runners_fd, std::string(name) + ".ini", serializeRunnerRecord(*record));
  }
  if (!mutate(record) || !record.has_value()) return false;
  if (record->name != name || record->version.size() > 128) {
    fail("refusing to write an invalid runner record");
  }
  atomicWriteAt(runners_fd, record->name + ".ini", serializeRunnerRecord(*record));
  return true;
}

std::optional<CiRunnerRecord> loadCiRunnerRecord(const std::filesystem::path& state_root, std::string_view name) {
  if (!isValidClientId(name)) return std::nullopt;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    Descriptor runners_fd(openDirAt(ci_fd, "runners", &missing));
    if (missing) return std::nullopt;
    lockShared(runners_fd);
    return readRunnerRecordAt(runners_fd, name);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::vector<CiRunnerRecord> loadCiRunnerRecords(const std::filesystem::path& state_root) {
  std::vector<CiRunnerRecord> records;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return records;
    Descriptor runners_fd(openDirAt(ci_fd, "runners", &missing));
    if (missing) return records;
    lockShared(runners_fd);
    for (const std::string& file : listNames(runners_fd)) {
      if (!endsWith(file, ".ini")) continue;
      const std::string name = file.substr(0, file.size() - 4);
      if (std::optional<CiRunnerRecord> record = readRunnerRecordAt(runners_fd, name)) records.push_back(*record);
    }
  } catch (const std::exception&) {
  }
  std::sort(records.begin(), records.end(),
            [](const CiRunnerRecord& a, const CiRunnerRecord& b) { return a.name < b.name; });
  return records;
}

bool removeCiRunnerRecord(const std::filesystem::path& state_root, std::string_view name) {
  if (!isValidClientId(name)) return false;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return false;
  Descriptor runners_fd(openDirAt(ci_fd, "runners", &missing));
  if (missing) return false;
  lockExclusive(runners_fd);
  const std::string filename = std::string(name) + ".ini";
  if (::unlinkat(runners_fd, filename.c_str(), 0) != 0) {
    if (errno == ENOENT) return false;
    fail("could not remove a runner record");
  }
  ::unlinkat(runners_fd, (std::string(name) + kArtifactFetchSuffix).c_str(), 0);
  if (::fsync(runners_fd) != 0) fail("could not commit runner removal");
  return true;
}

void noteCiRunnerSeen(const std::filesystem::path& state_root, std::string_view name, std::string_view version) {
  try {
    updateCiRunnerRecord(state_root, name, [&](std::optional<CiRunnerRecord>& existing) {
      CiRunnerRecord record = existing.value_or(CiRunnerRecord{});
      const std::uint64_t now = currentEpoch();
      const std::string reported(version.substr(0, 128));
      if (existing && lastSeenIsCurrent(record.last_seen_epoch_seconds, now) &&
          (reported.empty() || reported == record.version)) return false;
      record.name = std::string(name);
      record.last_seen_epoch_seconds = now;
      if (!reported.empty()) record.version = reported;
      existing = std::move(record);
      return true;
    });
  } catch (const std::exception&) {
  }
}

void noteCiRunnerArtifactFetch(const std::filesystem::path& state_root, std::string_view name, bool supported) {
  if (!isValidClientId(name) || name == kCiPrimaryRunnerName) return;
  try {
    Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
    Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
    Descriptor runners_fd(ensureDirAt(ci_fd, "runners"));
    const std::string file = std::string(name) + kArtifactFetchSuffix;
    const bool noted = ::faccessat(runners_fd, file.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0;
    if (noted == supported) return;
    if (supported) atomicWriteAt(runners_fd, file, "true\n");
    else ::unlinkat(runners_fd, file.c_str(), 0);
  } catch (const std::exception&) {
  }
}

bool ciRunnerFetchesArtifacts(const std::filesystem::path& state_root, std::string_view name) {
  if (name == kCiPrimaryRunnerName) return true;
  if (!isValidClientId(name)) return false;
  try {
    Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return false;
    Descriptor runners_fd(openDirAt(ci_fd, "runners", &missing));
    if (missing) return false;
    return ::faccessat(runners_fd, (std::string(name) + kArtifactFetchSuffix).c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0;
  } catch (const std::exception&) {
    return false;
  }
}

std::optional<CiPrimaryRunner> loadCiPrimaryRunner(const std::filesystem::path& state_root) {
  try {
    Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return std::nullopt;
    return readPrimaryRunnerSeen(ci_fd);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::vector<CiJobRequest> listCiQueuedJobs(const std::filesystem::path& state_root) {
  std::vector<CiJobRequest> jobs;
  try {
    Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return jobs;
    Descriptor spool_fd(openDirAt(ci_fd, "spool", &missing));
    if (missing) return jobs;
    for (const auto& file : listNames(spool_fd)) {
      if (!endsWith(file, ".ini")) continue;
      try {
        if (auto job = readJobAt(spool_fd, file)) jobs.push_back(std::move(*job));
      } catch (const std::exception&) {
        // One entry that cannot be read now does not hide the others.
      }
    }
  } catch (const std::exception&) {
  }
  std::sort(jobs.begin(), jobs.end(),
            [](const CiJobRequest& a, const CiJobRequest& b) { return a.job_id < b.job_id; });
  return jobs;
}

std::size_t countCiSetAsideFiles(const std::filesystem::path& state_root) {
  std::size_t count = 0;
  Descriptor root_fd(openDir(validatedMetadataRoot(state_root)));
  bool missing = false;
  Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
  if (missing) return 0;
  const auto countIn = [&](int directory) {
    for (const auto& name : listNames(directory)) count += endsWith(name, ".rejected");
  };
  for (const char* name : kSetAsideDirectories) {
    Descriptor directory(openDirAt(ci_fd, name, &missing));
    if (!missing) countIn(directory);
  }
  Descriptor runs(openDirAt(ci_fd, "runs", &missing));
  if (missing) return count;
  for (const auto& project : listNames(runs)) {
    if (!isValidProjectName(project)) continue;
    Descriptor project_fd(openDirAt(runs, project, &missing));
    if (missing) continue;
    for (const auto& id : listNames(project_fd)) {
      if (!isValidCiId(id)) continue;
      Descriptor run_fd(openDirAt(project_fd, id, &missing));
      if (!missing) countIn(run_fd);
    }
  }
  return count;
}

std::vector<CiClaim> listCiClaims(const std::filesystem::path& state_root) {
  std::vector<CiClaim> claims;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return claims;
    Descriptor working_fd(openDirAt(ci_fd, "working", &missing));
    if (missing) return claims;
    for (const std::string& file : listNames(working_fd)) {
      if (!endsWith(file, ".ini")) continue;
      if (std::optional<CiClaim> claim = loadCiClaim(state_root, file.substr(0, file.size() - 4))) {
        claims.push_back(std::move(*claim));
      }
    }
  } catch (const std::exception&) {
  }
  std::sort(claims.begin(), claims.end(),
            [](const CiClaim& a, const CiClaim& b) { return a.job.job_id < b.job.job_id; });
  return claims;
}

void setProjectCiEnabled(const std::filesystem::path& state_root, std::string_view project_name,
                         bool enabled) {
  if (!isValidProjectName(project_name)) fail("invalid project name for CI opt-in");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor projects_fd(ensureDirAt(ci_fd, "projects"));
  const std::string content =
      std::string("schema_version=1\nci_enabled=") + (enabled ? "true" : "false") + "\n";
  atomicWriteAt(projects_fd, std::string(project_name) + ".ini", content);
}

bool isProjectCiEnabled(const std::filesystem::path& state_root, std::string_view project_name) {
  if (!isValidProjectName(project_name)) return false;
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor ci_fd(openDirAt(root_fd, "ci", &missing));
    if (missing) return false;
    Descriptor projects_fd(openDirAt(ci_fd, "projects", &missing));
    if (missing) return false;
    bool record_missing = false;
    const std::string content =
        readCappedAt(projects_fd, std::string(project_name) + ".ini", 4096, &record_missing);
    if (record_missing) return false;
    const std::vector<std::string_view> lines = frame(content);
    if (lines.size() != 2 || lines[0] != "schema_version=1") return false;
    return expectField(lines[1], "ci_enabled=") == "true";
  } catch (const std::exception&) {
    return false;  // absent or malformed configuration reads as disabled
  }
}

namespace {

// A run whose record says it is not over although nothing is left that could
// end it: not queued, held by no runner, and part of no workflow that is still
// being worked on. Left behind by an interrupted removal of its queue file or
// by an earlier version; it would be shown as running, and be kept, for ever.
void settleOrphanRun(const std::filesystem::path& root, int ci, const std::string& project, const std::string& id,
                     bool queued, std::uint64_t now) {
  try {
    const auto record = loadCiRun(root, project, id);
    if (!record || queued) return;
    bool missing = false;
    const auto exists = [](int directory, const std::string& name) {
      return ::faccessat(directory, name.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0;
    };
    Descriptor run_fd(openRunDir(root, project, id, &missing));
    if (missing) return;
    if (exists(run_fd, "workflow.ini")) {
      // A workflow without its journal, or over without its publication
      // marker: put back what reconciliation works from.
      if (outputsCommitted(run_fd) && !ciRunStatusIsActive(record->status)) return;
      Descriptor groups(ensureDirAt(ci, "groups"));
      if (exists(groups, id + ".ini") || exists(groups, id + ".unpublished")) return;
      std::string bytes;
      if (readRunWorkflow(root, project, id, &bytes)) atomicWriteAt(groups, id + ".ini", bytes);
      return;
    }
    if (!ciRunStatusIsActive(record->status)) return;
    if (!record->parent_run_id.empty()) {
      Descriptor groups(ensureDirAt(ci, "groups"));
      if (exists(groups, record->parent_run_id + ".ini") || exists(groups, record->parent_run_id + ".unpublished"))
        return;  // reconciliation settles it
      // Its workflow lost its journal and gets it back in this same sweep,
      // whichever of the two is looked at first.
      Descriptor parent_fd(openRunDir(root, project, record->parent_run_id, &missing));
      if (!missing && exists(parent_fd, "workflow.ini")) {
        const auto parent = loadCiRun(root, project, record->parent_run_id);
        if (!outputsCommitted(parent_fd) || (parent && ciRunStatusIsActive(parent->status))) return;
      }
    } else if (record->status == CiRunStatus::Running) {
      // `ck-ci-runnerd run` executes a job without queueing it, and a runner
      // that publishes a large result reports nothing for as long as its lease
      // allows.
      const auto heard = std::max(record->heartbeat_epoch_seconds, record->started_epoch_seconds);
      if (now == 0 || heard + kCiCommitLeaseSeconds > now) return;
    }
    settleRun(root, *record, CiRunStatus::Error,
              record->status == CiRunStatus::Running ? "its runner gave no result for this job; run it again"
                                                     : "this job is no longer in the queue; run it again");
  } catch (const std::exception& error) {
    reportOnce("ci/runs/" + project + "/" + id + ": " + error.what());
  }
}

}  // namespace

namespace {

// The runs whose results a workflow in progress stands on, besides its own
// jobs: a re-run of some jobs takes over what the others built earlier.
std::vector<std::string> runsNeededBy(const std::filesystem::path& root, const std::string& project,
                                      const std::string& group) {
  std::vector<std::string> needed;
  std::optional<WorkflowGroup> workflow;
  try {
    workflow = readRunWorkflow(root, project, group);
  } catch (const std::exception& error) {
    reportOnce("ci/runs/" + project + "/" + group + ": " + error.what());
  }
  if (!workflow) return needed;
  for (const auto& reused : workflow->parent.reused_results) needed.push_back(reused.run_id);
  for (const auto& child : workflow->children) {
    for (const auto& source : child.artifact_sources) needed.push_back(source.run_id);
  }
  return needed;
}

}  // namespace

std::size_t sweepCiArtifacts(const std::filesystem::path& state_root,
                             const CiArtifactSweepOptions& options) {
  std::size_t removed = 0;
  std::filesystem::path root;
  try {
    root = validatedMetadataRoot(state_root);
  } catch (const std::exception&) {
    return 0;
  }
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  lockExclusive(spool_fd);  // do not prune a graph while its children are materialized

  bool working_missing = false;
  Descriptor working_fd(openDirAt(ci_fd, "working", &working_missing));
  // Files set aside, and final states nobody asked for, are kept for a while.
  const auto pruneOld = [&](int dir_fd, std::string_view suffix) {
    if (options.now_epoch_seconds == 0 || options.rejected_max_age_seconds == 0) return;
    for (const auto& name : listNames(dir_fd)) {
      if (!endsWith(name, suffix)) continue;
      struct stat st {};
      if (::fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
      const auto mtime = st.st_mtime > 0 ? static_cast<std::uint64_t>(st.st_mtime) : 0;
      if (mtime + options.rejected_max_age_seconds > options.now_epoch_seconds) continue;
      ::unlinkat(dir_fd, name.c_str(), S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0);
    }
  };
  for (const char* name : kSetAsideDirectories) {
    bool absent = false;
    Descriptor directory(openDirAt(ci_fd, name, &absent));
    if (!absent) pruneOld(directory, ".rejected");
  }
  {
    bool absent = false;
    Descriptor finished(openDirAt(ci_fd, "finished", &absent));
    if (!absent) pruneOld(finished, ".ini");
  }

  // Optional CI cache pruning (TTL and/or total byte budget).
  if (!options.cache_root.empty() &&
      (options.cache_max_total_bytes != 0 ||
       (options.now_epoch_seconds != 0 && options.cache_max_age_seconds != 0))) {
    std::error_code cache_ec;
    if (std::filesystem::is_directory(options.cache_root, cache_ec) &&
        !std::filesystem::is_symlink(options.cache_root, cache_ec)) {
      struct CacheEntry {
        std::filesystem::path path;
        std::uint64_t bytes = 0;
        std::uint64_t mtime = 0;
        bool evicted = false;
      };
      std::vector<CacheEntry> caches;
      const auto statEpoch = [](const std::filesystem::path& p) -> std::uint64_t {
        struct stat st {};
        if (::lstat(p.c_str(), &st) != 0 || st.st_mtime <= 0) return 0;
        return static_cast<std::uint64_t>(st.st_mtime);
      };
      for (const auto& proj_entry : std::filesystem::directory_iterator(options.cache_root, cache_ec)) {
        std::error_code entry_ec;
        if (proj_entry.is_symlink(entry_ec) || !proj_entry.is_directory(entry_ec)) continue;
        for (const auto& cache_entry : std::filesystem::directory_iterator(proj_entry.path(), entry_ec)) {
          std::error_code item_ec;
          if (cache_entry.is_symlink(item_ec) || !cache_entry.is_directory(item_ec)) continue;
          CacheEntry ce;
          ce.path = cache_entry.path();
          ce.mtime = statEpoch(ce.path);
          std::error_code walk_ec;
          for (std::filesystem::recursive_directory_iterator it(
                   ce.path, std::filesystem::directory_options::skip_permission_denied, walk_ec),
               end;
               it != end && !walk_ec; it.increment(walk_ec)) {
            std::error_code file_ec;
            ce.mtime = std::max(ce.mtime, statEpoch(it->path()));
            if (!it->is_symlink(file_ec) && it->is_regular_file(file_ec)) {
              const auto sz = it->file_size(file_ec);
              if (!file_ec) ce.bytes += sz;
            }
          }
          caches.push_back(std::move(ce));
        }
      }
      if (options.now_epoch_seconds != 0 && options.cache_max_age_seconds != 0) {
        for (auto& ce : caches) {
          if (ce.mtime + options.cache_max_age_seconds <= options.now_epoch_seconds) {
            std::error_code rm_ec;
            std::filesystem::remove_all(ce.path, rm_ec);
            if (!rm_ec) ce.evicted = true;
          }
        }
      }
      if (options.cache_max_total_bytes != 0) {
        std::sort(caches.begin(), caches.end(), [](const CacheEntry& a, const CacheEntry& b) {
          return a.mtime != b.mtime ? a.mtime < b.mtime : a.path < b.path;
        });
        std::uint64_t total = 0;
        for (const auto& ce : caches) {
          if (!ce.evicted) total += ce.bytes;
        }
        for (auto& ce : caches) {
          if (total <= options.cache_max_total_bytes) break;
          if (ce.evicted) continue;
          std::error_code rm_ec;
          std::filesystem::remove_all(ce.path, rm_ec);
          if (!rm_ec) {
            ce.evicted = true;
            total = total >= ce.bytes ? total - ce.bytes : 0;
          }
        }
      }
    }
  }

  const std::filesystem::path runs_root = root / "ci" / "runs";
  // What an interrupted removal left, of projects, runs and releases.
  std::error_code ec;
  for (const auto& tree : {runs_root, root / "releases"}) {
    clearRemovedDirectories(tree);
    for (std::filesystem::directory_iterator entry(tree, ec), end; !ec && entry != end; entry.increment(ec)) {
      std::error_code entry_ec;
      if (entry->is_directory(entry_ec) && !entry->is_symlink(entry_ec)) clearRemovedDirectories(entry->path());
    }
  }
  ec.clear();
  if (!std::filesystem::is_directory(runs_root, ec)) return 0;

  const auto queueHolds = [&](const std::string& id) {
    const std::string name = id + ".ini";
    return ::faccessat(spool_fd, name.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0 ||
           (!working_missing && ::faccessat(working_fd, name.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0);
  };

  struct Entry {
    std::filesystem::path dir;  // the run's artifacts directory
    std::string project;
    std::string run_id;
    std::string name;
    std::uint64_t bytes = 0;
    std::uint64_t created = 0;
    std::uint64_t expires = 0;
    std::pair<dev_t, ino_t> file{};  // the bundle's bytes: shared by its hard links
    std::uint64_t links = 0;         // how many names the bytes have in all
    bool kept = false;      // protected: the newest run's, or still needed by a run in progress
    bool evicted = false;   // already removed this sweep
  };
  std::vector<Entry> entries;
  // project -> whether it succeeded, and the id, of the run whose artifacts
  // `keep_latest` protects. The newest success goes before any newer failure:
  // the logs that a failed run keeps must not cost the last good build.
  std::map<std::string, std::pair<bool, std::string>> newest_run;

  for (const auto& project_entry : std::filesystem::directory_iterator(runs_root, ec)) {
    if (!project_entry.is_directory(ec)) continue;
    const std::string project = project_entry.path().filename().string();
    if (!isValidProjectName(project)) continue;

    std::vector<std::string> ids;
    std::error_code list_ec;
    for (const auto& run_entry : std::filesystem::directory_iterator(project_entry.path(), list_ec)) {
      const std::string id = run_entry.path().filename().string();
      if (run_entry.is_directory(list_ec) && isValidCiId(id)) ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end(), std::greater<>());  // newest first

    // Never prune a run referenced by a durable release under state/releases/<project>/.
    std::set<std::pair<std::string, std::string>> release_tag_commits;
    for (const auto& rel : loadReleases(root, project, 10000)) {
      if (!rel.tag.empty() && !rel.commit_id.empty()) {
        release_tag_commits.emplace("refs/tags/" + rel.tag, rel.commit_id);
      }
    }

    // Retention counts pushes, not their child jobs. Keep a workflow intact,
    // and never remove an active run (including completed siblings it needs)
    // or a run backing a durable release.
    std::map<std::string, std::vector<std::string>, std::greater<>> groups;
    std::map<std::string, std::string> group_of;
    std::set<std::string> active_groups;
    std::set<std::string> release_groups;
    std::set<std::string> good_groups;
    // One run that cannot be read (its directory has another owner or mode, say)
    // keeps everything it has and is reported. It must not keep the rest.
    const auto report = [&project](const std::string& id, const std::exception& error) {
      reportOnce("ci/runs/" + project + "/" + id + ": " + error.what());
    };
    for (const auto& id : ids) {
      settleOrphanRun(root, ci_fd, project, id, queueHolds(id), options.now_epoch_seconds);
      try {
        bool absent = false;
        Descriptor run_fd(openRunDir(root, project, id, &absent));
        if (!absent) pruneOld(run_fd, ".rejected");
      } catch (const std::exception& error) {
        report(id, error);
      }
      const auto record = loadCiRun(root, project, id);
      const std::string group = record && !record->parent_run_id.empty() ? record->parent_run_id : id;
      groups[group].push_back(id);
      group_of[id] = group;
      if (record && group == id && record->status == CiRunStatus::Success) good_groups.insert(group);
      if (record && release_tag_commits.count({record->ref, record->commit_id})) release_groups.insert(group);
      if (!record || ciRunStatusIsActive(record->status)) active_groups.insert(group);
      const auto parent_dir = project_entry.path() / group;
      std::error_code exists_ec;
      if (std::filesystem::exists(parent_dir / "workflow.ini", exists_ec) &&
          !std::filesystem::exists(parent_dir / "outputs-committed", exists_ec)) active_groups.insert(group);
    }
    for (const auto& group : std::set<std::string>(active_groups)) {
      for (const auto& id : runsNeededBy(root, project, group)) {
        if (const auto owner = group_of.find(id); owner != group_of.end()) active_groups.insert(owner->second);
      }
    }
    if (options.runs_keep > 0) {
      std::set<std::string> removed_ids;
      std::size_t index = 0;
      for (const auto& [group, members] : groups) {
        const bool retain = index++ < options.runs_keep || active_groups.count(group) || release_groups.count(group);
        if (retain) continue;
        for (const auto& id : members) {
          if (!removeWhole(project_entry.path() / id)) continue;
          std::error_code permit_ec;
          std::filesystem::remove(root / "ci" / "permits" / (id + ".ini"), permit_ec);
          removed_ids.insert(id);
        }
      }
      ids.erase(std::remove_if(ids.begin(), ids.end(), [&](const auto& id) { return removed_ids.count(id); }), ids.end());
    }

    for (const std::string& id : ids) try {
      // Staging left behind by a run that has ended (a crash between upload
      // and commit) is never committed any more.
      const std::filesystem::path incoming = project_entry.path() / id / "incoming";
      std::error_code incoming_ec;
      if (std::filesystem::is_directory(incoming, incoming_ec)) {
        const std::optional<CiRunRecord> run = loadCiRun(root, project, id);
        bool parent_needs_results = false;
        if (run && !run->parent_run_id.empty()) {
          bool parent_missing = false;
          Descriptor parent(openRunDir(root, project, run->parent_run_id, &parent_missing));
          if (!parent_missing) {
            bool committed_missing = false;
            (void)readCappedAt(parent, "outputs-committed", 128, &committed_missing);
            parent_needs_results = committed_missing;
          }
        }
        if ((!run.has_value() || !ciRunStatusIsActive(run->status)) && !parent_needs_results) {
          std::filesystem::remove_all(incoming, incoming_ec);
        }
      }
      // Prune old retry diagnostic directories (attempt-<n>/), keeping newest attempts_keep.
      {
        std::vector<std::pair<unsigned long long, std::filesystem::path>> attempts;
        std::error_code att_ec;
        for (const auto& sub : std::filesystem::directory_iterator(project_entry.path() / id, att_ec)) {
          std::error_code sub_ec;
          if (sub.is_symlink(sub_ec) || !sub.is_directory(sub_ec)) continue;
          const std::string name = sub.path().filename().string();
          if (name.rfind("attempt-", 0) != 0 || name.size() <= 8) continue;
          const std::string num_str = name.substr(8);
          if (!std::all_of(num_str.begin(), num_str.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
            continue;
          try {
            attempts.emplace_back(std::stoull(num_str), sub.path());
          } catch (const std::exception&) {
          }
        }
        if (attempts.size() > options.attempts_keep) {
          std::sort(attempts.begin(), attempts.end(),
                    [](const auto& a, const auto& b) { return a.first > b.first; });
          const bool active = active_groups.count(group_of.at(id)) != 0;
          const std::size_t keep = active && options.attempts_keep == 0 ? 1 : options.attempts_keep;
          for (std::size_t i = keep; i < attempts.size(); ++i) {
            std::error_code rm_ec;
            std::filesystem::remove_all(attempts[i].second, rm_ec);
          }
        }
      }
      const std::filesystem::path art_dir = project_entry.path() / id / "artifacts";
      std::error_code art_ec;
      if (!std::filesystem::is_directory(art_dir, art_ec)) continue;
      std::set<std::string> tars;
      std::set<std::string> inis;
      for (const auto& file : std::filesystem::directory_iterator(art_dir, art_ec)) {
        const std::string name = file.path().filename().string();
        if (endsWith(name, ".tar")) tars.insert(name.substr(0, name.size() - 4));
        else if (endsWith(name, ".ini")) inis.insert(name.substr(0, name.size() - 4));
      }
      for (const std::string& base : inis) {
        const std::filesystem::path ini_path = art_dir / (base + ".ini");
        std::error_code size_ec;
        const auto size = std::filesystem::file_size(ini_path, size_ec);
        if (size_ec || size > kMaximumCiArtifactRecordBytes) continue;
        std::ifstream in(ini_path, std::ios::binary);
        if (!in) continue;
        const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        try {
          const CiArtifactRecord record = parseArtifact(content);
          // Durable artifacts (a release asset, expires 0) are not this sweep's
          // concern; only ephemeral CI artifacts expire or are evicted.
          if (record.expires_epoch_seconds == 0) continue;
          Entry entry;
          entry.dir = art_dir;
          entry.project = project;
          entry.run_id = group_of.at(id);
          entry.name = record.name;
          entry.bytes = record.bytes;
          entry.created = record.created_epoch_seconds;
          entry.expires = record.expires_epoch_seconds;
          struct stat st {};
          if (::lstat((art_dir / (base + ".tar")).c_str(), &st) == 0) {
            entry.file = {st.st_dev, st.st_ino};
            entry.links = static_cast<std::uint64_t>(st.st_nlink);
          }
          // Jobs of a run in progress may still fetch it, and its publication
          // collects it.
          entry.kept = active_groups.count(entry.run_id) != 0;
          const std::pair candidate(good_groups.count(entry.run_id) != 0, entry.run_id);
          const auto protected_run = newest_run.try_emplace(project, candidate).first;
          protected_run->second = std::max(protected_run->second, candidate);
          entries.push_back(std::move(entry));
        } catch (const std::exception&) {
        }
      }
      // A bundle with no sidecar is a crash leftover; drop it.
      for (const std::string& base : tars) {
        if (inis.find(base) == inis.end()) {
          std::error_code remove_ec;
          if (std::filesystem::remove(art_dir / (base + ".tar"), remove_ec)) ++removed;
        }
      }
    } catch (const std::exception& error) {
      report(id, error);
    }
  }

  if (options.keep_latest) {
    for (Entry& entry : entries) {
      const auto newest = newest_run.find(entry.project);
      if (newest != newest_run.end() && entry.run_id == newest->second.second) entry.kept = true;
    }
  }

  const auto deleteEntry = [&removed](Entry& entry) {
    std::error_code tar_ec, ini_ec;
    std::filesystem::remove(entry.dir / (entry.name + ".tar"), tar_ec);
    std::filesystem::remove(entry.dir / (entry.name + ".ini"), ini_ec);
    entry.evicted = true;
    ++removed;
  };

  // Timer expiry for ephemeral artifacts (durable ones have expires 0).
  for (Entry& entry : entries) {
    const bool expired = entry.expires != 0 && options.now_epoch_seconds != 0 &&
                         entry.expires <= options.now_epoch_seconds;
    if (expired && !entry.kept) deleteEntry(entry);
  }

  // Budget eviction, oldest first, protected artifacts never evicted. Sorted
  // before anything points at an entry.
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    if (a.created != b.created) return a.created < b.created;
    return a.run_id < b.run_id;
  });

  // The names of one bundle (a job's artifact and its workflow's are the same
  // file) count once and go together. Bytes that a release also holds are not
  // part of the budget: removing them here would free nothing.
  std::map<std::pair<dev_t, ino_t>, std::vector<Entry*>> names_of;
  for (Entry& entry : entries) {
    if (!entry.evicted && entry.links > 1) names_of[entry.file].push_back(&entry);
  }
  for (auto& [file, names] : names_of) {
    const bool held_elsewhere = names.front()->links > names.size();
    const bool kept = std::any_of(names.begin(), names.end(), [](const Entry* entry) { return entry->kept; });
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (i != 0 || held_elsewhere) names[i]->bytes = 0;
      names[i]->kept = names[i]->kept || kept || held_elsewhere;
    }
  }
  const auto evict = [&](Entry& entry) {
    const auto names = names_of.find(entry.file);
    if (entry.links <= 1 || names == names_of.end()) return deleteEntry(entry);
    for (Entry* other : names->second) deleteEntry(*other);
  };

  const auto liveTotal = [&entries](const std::string* project) {
    std::uint64_t total = 0;
    for (const Entry& entry : entries) {
      if (entry.evicted) continue;
      if (project != nullptr && entry.project != *project) continue;
      total += entry.bytes;
    }
    return total;
  };
  if (options.max_total_bytes != 0) {
    for (Entry& entry : entries) {
      if (liveTotal(nullptr) <= options.max_total_bytes) break;
      if (!entry.evicted && !entry.kept) evict(entry);
    }
  }
  if (options.max_project_bytes != 0) {
    std::set<std::string> projects;
    for (const Entry& entry : entries) projects.insert(entry.project);
    for (const std::string& project : projects) {
      for (Entry& entry : entries) {
        if (liveTotal(&project) <= options.max_project_bytes) break;
        if (!entry.evicted && !entry.kept && entry.project == project) evict(entry);
      }
    }
  }
  return removed;
}

std::filesystem::path prepareCiReleaseDirectory(const std::filesystem::path& state_root,
                                                std::string_view project_name, std::string_view tag) {
  if (!isValidProjectName(project_name)) fail("invalid project name for a release");
  if (!isValidReleaseTag(tag)) fail("invalid release tag");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor releases_fd(ensureDirAt(root_fd, "releases"));
  Descriptor project_fd(ensureDirAt(releases_fd, std::string(project_name)));
  Descriptor tag_fd(ensureDirAt(project_fd, std::string(tag)));
  return root / "releases" / std::string(project_name) / std::string(tag);
}

void writeCiReleaseArtifactRecord(const std::filesystem::path& state_root, std::string_view project_name,
                                  std::string_view tag, const CiArtifactRecord& record) {
  if (!isValidProjectName(project_name) || !isValidReleaseTag(tag) || !isValidCiArtifactName(record.name)) {
    fail("refusing to write an invalid release asset record");
  }
  // "release" is reserved for release.ini itself (written by
  // writeCiReleaseRecord in the same directory); the workflow parser already
  // rejects the name, but a direct caller (a test, or future code) must not
  // be able to silently overwrite the release record with an asset sidecar.
  if (record.name == "release") fail("artifact name 'release' is reserved for the release record");
  const std::string content = serializeArtifact(record);
  if (content.size() > kMaximumCiArtifactRecordBytes) fail("a release asset record exceeds its size limit");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor releases_fd(ensureDirAt(root_fd, "releases"));
  Descriptor project_fd(ensureDirAt(releases_fd, std::string(project_name)));
  Descriptor tag_fd(ensureDirAt(project_fd, std::string(tag)));
  atomicWriteAt(tag_fd, record.name + ".ini", content);
}

void writeCiReleaseRecord(const std::filesystem::path& state_root, std::string_view project_name,
                          const CiReleaseRecord& record) {
  if (!isValidProjectName(project_name) || !isValidReleaseTag(record.tag) ||
      !isValidObjectId(record.commit_id)) {
    fail("refusing to write an invalid release record");
  }
  if (record.notes.size() > kMaximumReleaseNotesBytes) fail("release notes exceed the size limit");
  const std::string content = serializeRelease(record);
  if (content.size() > kMaximumReleaseRecordBytes) fail("a release record exceeds its size limit");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor releases_fd(ensureDirAt(root_fd, "releases"));
  Descriptor project_fd(ensureDirAt(releases_fd, std::string(project_name)));
  Descriptor tag_fd(ensureDirAt(project_fd, record.tag));
  atomicWriteAt(tag_fd, "release.ini", content);
}

std::vector<CiReleaseRecord> loadReleases(const std::filesystem::path& state_root,
                                          std::string_view project_name, std::size_t maximum) {
  std::vector<CiReleaseRecord> releases;
  if (maximum == 0 || !isValidProjectName(project_name)) return releases;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor releases_fd(openDirAt(root_fd, "releases", &missing));
  if (missing) return releases;
  Descriptor project_fd(openDirAt(releases_fd, std::string(project_name), &missing));
  if (missing) return releases;

  for (const std::string& tag : listNames(project_fd)) {
    if (!isValidReleaseTag(tag)) continue;
    bool tag_missing = false;
    Descriptor tag_fd(openDirAt(project_fd, tag, &tag_missing));
    if (tag_missing) continue;
    bool record_missing = false;
    try {
      const std::string content = readCappedAt(tag_fd, "release.ini", kMaximumReleaseRecordBytes, &record_missing);
      if (record_missing) continue;
      CiReleaseRecord release = parseRelease(content);
      for (const std::string& name : listNames(tag_fd)) {
        if (!endsWith(name, ".ini") || name == "release.ini") continue;
        try {
          bool asset_missing = false;
          const std::string asset = readCappedAt(tag_fd, name, kMaximumCiArtifactRecordBytes, &asset_missing);
          if (!asset_missing) release.assets.push_back(parseArtifact(asset));
        } catch (const std::exception&) {
        }
      }
      std::sort(release.assets.begin(), release.assets.end(),
                [](const CiArtifactRecord& a, const CiArtifactRecord& b) { return a.name < b.name; });
      releases.push_back(std::move(release));
    } catch (const std::exception&) {
      // A malformed release is skipped rather than failing the dashboard.
    }
  }
  std::sort(releases.begin(), releases.end(), [](const CiReleaseRecord& a, const CiReleaseRecord& b) {
    if (a.created_epoch_seconds != b.created_epoch_seconds) {
      return a.created_epoch_seconds > b.created_epoch_seconds;
    }
    return a.tag > b.tag;
  });
  if (releases.size() > maximum) releases.resize(maximum);
  return releases;
}

std::optional<CiStoredFile> openCiReleaseAsset(const std::filesystem::path& state_root,
                                               std::string_view project, std::string_view tag,
                                               std::string_view name) {
  if (!isValidProjectName(project) || !isValidReleaseTag(tag) || !isValidCiArtifactName(name)) return std::nullopt;
  try {
    Descriptor root(openDir(validatedMetadataRoot(state_root)));
    bool missing = false;
    Descriptor releases(openDirAt(root, "releases", &missing)); if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(releases, std::string(project), &missing)); if (missing) return std::nullopt;
    Descriptor tag_fd(openDirAt(project_fd, std::string(tag), &missing)); if (missing) return std::nullopt;
    const auto release = readCappedAt(tag_fd, "release.ini", kMaximumReleaseRecordBytes, &missing);
    if (missing || parseRelease(release).tag != tag) return std::nullopt;
    return openStoredFileAt(tag_fd, std::string(name) + ".tar");
  } catch (const std::exception&) { return std::nullopt; }
}

std::optional<std::string> readCiReleaseAsset(const std::filesystem::path& state_root,
                                              std::string_view project_name, std::string_view tag,
                                              std::string_view asset_name, std::size_t cap) {
  if (!isValidProjectName(project_name) || !isValidReleaseTag(tag) || !isValidCiArtifactName(asset_name)) {
    return std::nullopt;
  }
  try {
    const std::filesystem::path root = validatedMetadataRoot(state_root);
    Descriptor root_fd(openDir(root));
    bool missing = false;
    Descriptor releases_fd(openDirAt(root_fd, "releases", &missing));
    if (missing) return std::nullopt;
    Descriptor project_fd(openDirAt(releases_fd, std::string(project_name), &missing));
    if (missing) return std::nullopt;
    Descriptor tag_fd(openDirAt(project_fd, std::string(tag), &missing));
    if (missing) return std::nullopt;
    bool release_missing = false;
    const auto release = readCappedAt(tag_fd, "release.ini", kMaximumReleaseRecordBytes, &release_missing);
    if (release_missing || parseRelease(release).tag != tag) return std::nullopt;
    bool blob_missing = false;
    const std::string content = readCappedAt(tag_fd, std::string(asset_name) + ".tar", cap, &blob_missing);
    if (blob_missing) return std::nullopt;
    return content;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

namespace {

// Two directories trade places in one step where the system can do that.
bool exchangeAt(int first_dir, const std::string& first, int second_dir, const std::string& second) {
#if defined(__APPLE__)
  return ::renameatx_np(first_dir, first.c_str(), second_dir, second.c_str(), RENAME_SWAP) == 0;
#elif defined(SYS_renameat2)
  constexpr unsigned kExchange = 2;  // RENAME_EXCHANGE, absent from older headers
  return ::syscall(SYS_renameat2, first_dir, first.c_str(), second_dir, second.c_str(), kExchange) == 0;
#else
  static_cast<void>(first_dir), static_cast<void>(first), static_cast<void>(second_dir), static_cast<void>(second);
  return false;
#endif
}

void syncFileAt(int directory, const std::string& name) {
  Descriptor file(::openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (file < 0 || ::fsync(file) != 0) fail("could not make a release asset durable");
}

}  // namespace

bool publishCiRelease(const std::filesystem::path& state_root, std::string_view project_name,
                      const CiReleaseRecord& release, const std::filesystem::path& bundles,
                      const std::function<bool()>& still_wanted) {
  if (!isValidProjectName(project_name) || !isValidReleaseTag(release.tag) || !isValidObjectId(release.commit_id) ||
      release.notes.size() > kMaximumReleaseNotesBytes)
    fail("refusing to publish an invalid release");
  Descriptor staged(openDir(bundles));
  for (const auto& asset : release.assets) {
    if (!isValidCiArtifactName(asset.name) || asset.name == "release") fail("refusing to publish an invalid asset");
    if (asset.note.empty()) syncFileAt(staged, asset.name + ".tar");
    atomicWriteAt(staged, asset.name + ".ini", serializeArtifact(asset));
  }
  atomicWriteAt(staged, "release.ini", serializeRelease(release));  // syncs the directory, too
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor releases_fd(ensureDirAt(root_fd, "releases"));
  Descriptor project_fd(ensureDirAt(releases_fd, std::string(project_name)));
  lockExclusive(project_fd);
  if (still_wanted && !still_wanted()) return false;
  Descriptor parent(openDir(bundles.parent_path()));
  const std::string name = bundles.filename().string();
  if (::faccessat(project_fd, release.tag.c_str(), F_OK, AT_SYMLINK_NOFOLLOW) == 0) {
    // The previous release takes the staging directory's place and goes with it.
    if (!exchangeAt(parent, name, project_fd, release.tag)) {
      const std::string previous = name + ".previous";
      std::error_code error;
      std::filesystem::remove_all(bundles.parent_path() / previous, error);
      if (::renameat(project_fd, release.tag.c_str(), parent, previous.c_str()) != 0)
        fail("could not replace the previous release");
      if (::renameat(parent, name.c_str(), project_fd, release.tag.c_str()) != 0) {
        ::renameat(parent, previous.c_str(), project_fd, release.tag.c_str());
        fail("could not put the release in place");
      }
      std::filesystem::remove_all(bundles.parent_path() / previous, error);
    }
  } else if (::renameat(parent, name.c_str(), project_fd, release.tag.c_str()) != 0) {
    fail("could not put the release in place");
  }
  if (::fsync(project_fd) != 0) fail("could not make the release durable");
  std::error_code error;
  std::filesystem::remove_all(bundles, error);
  return true;
}

bool removeCiReleaseIf(const std::filesystem::path& state_root, std::string_view project_name, std::string_view tag,
                       const std::function<bool(const CiReleaseRecord&)>& condition) {
  if (!isValidProjectName(project_name) || !isValidReleaseTag(tag)) fail("invalid release for removal");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  bool missing = false;
  Descriptor releases_fd(openDirAt(root_fd, "releases", &missing));
  if (missing) return false;
  Descriptor project_fd(openDirAt(releases_fd, std::string(project_name), &missing));
  if (missing) return false;
  lockExclusive(project_fd);
  if (condition) {
    Descriptor tag_fd(openDirAt(project_fd, std::string(tag), &missing));
    if (missing) return false;
    CiReleaseRecord release;
    try {
      const auto content = readCappedAt(tag_fd, "release.ini", kMaximumReleaseRecordBytes, &missing);
      if (missing) return false;
      release = parseStored(content, parseRelease);
    } catch (const DamagedRecord&) {
      return false;  // it is not shown, and what it was is not known
    }
    if (!condition(release)) return false;
  }
  return removeWhole(root / "releases" / std::string(project_name) / std::string(tag));
}

void removeCiRelease(const std::filesystem::path& state_root, std::string_view project_name,
                     std::string_view tag) {
  removeCiReleaseIf(state_root, project_name, tag, {});
}

void removeProjectCi(const std::filesystem::path& state_root, std::string_view project_name) {
  if (!isValidProjectName(project_name)) fail("invalid project name for CI removal");
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  lockExclusive(spool_fd);
  Descriptor working(ensureDirAt(ci_fd, "working"));
  Descriptor leases(ensureDirAt(ci_fd, "leases"));
  bool missing = false;
  Descriptor groups(openDirAt(ci_fd, "groups", &missing));
  if (!missing) {
    for (const auto& file : listNames(groups)) {
      if (endsWith(file, ".unpublished")) {
        const auto job = readJobAt(groups, file);
        if (job && job->project_name == project_name) {
          if (::unlinkat(groups, file.c_str(), 0) != 0 && errno != ENOENT)
            fail("could not remove deleted project's unpublished workflow marker");
        }
        continue;
      }
      if (!endsWith(file, ".ini")) continue;
      const std::string id = file.substr(0, file.size() - 4);
      std::optional<WorkflowGroup> group;
      try {
        const auto bytes = readCappedAt(groups, file, kMaximumWorkflowGroupBytes, &missing);
        if (missing) continue;
        group = parseStored(bytes, parseWorkflowGroup);
      } catch (const DamagedRecord&) {
        // The project's own copy says what was queued; without one the files
        // below name the project themselves.
        group = readRunWorkflow(root, std::string(project_name), id);
      }
      if (!group || group->parent.project_name != project_name) continue;
      for (const auto& child : group->children) {
        // Revocation makes a running child stop at its next heartbeat and
        // prevents it from publishing after the project has been deleted.
        for (const int directory : {static_cast<int>(working), static_cast<int>(leases)}) {
          if (::unlinkat(directory, (child.job_id + ".ini").c_str(), 0) != 0 && errno != ENOENT)
            fail("could not revoke deleted project's child lease");
        }
        if (::unlinkat(spool_fd, (child.job_id + ".ini").c_str(), 0) != 0 && errno != ENOENT)
          fail("could not remove deleted project's queued child");
      }
      if (::unlinkat(groups, file.c_str(), 0) != 0 && errno != ENOENT)
        fail("could not remove deleted project's workflow journal");
    }
    if (::fsync(groups) != 0) fail("could not commit workflow removal");
  }
  // Also purge standalone (v1) queued and active jobs and revoke their leases.
  for (const auto& file : listNames(spool_fd)) {
    if (!endsWith(file, ".ini")) continue;
    const auto job = readJobAt(spool_fd, file);
    if (!job || job->project_name != project_name) continue;
    if (::unlinkat(spool_fd, file.c_str(), 0) != 0 && errno != ENOENT)
      fail("could not remove deleted project's queued job");
    if (::unlinkat(leases, file.c_str(), 0) != 0 && errno != ENOENT)
      fail("could not remove deleted project's lease");
  }
  for (const auto& file : listNames(working)) {
    if (!endsWith(file, ".ini")) continue;
    const auto job = readJobAt(working, file);
    if (!job || job->project_name != project_name) continue;
    if (::unlinkat(leases, file.c_str(), 0) != 0 && errno != ENOENT)
      fail("could not revoke deleted project's active lease");
    if (::unlinkat(working, file.c_str(), 0) != 0 && errno != ENOENT)
      fail("could not remove deleted project's active job");
  }
  if (::fsync(leases) != 0 || ::fsync(working) != 0 || ::fsync(spool_fd) != 0)
    fail("could not commit CI queue removal");
  std::error_code error;
  removeWhole(root / "ci" / "runs" / std::string(project_name));
  std::filesystem::remove(root / "ci" / "projects" / (std::string(project_name) + ".ini"), error);
  removeWhole(root / "releases" / std::string(project_name));
  // Remove any per-project CI dependency review records under lock.
  bool deps_missing = false;
  Descriptor deps(openDirAt(ci_fd, "dependencies", &deps_missing));
  if (!deps_missing) {
    bool proj_deps_missing = false;
    Descriptor proj_deps(openDirAt(deps, std::string(project_name), &proj_deps_missing));
    if (!proj_deps_missing) {
      lockExclusive(proj_deps);
      std::filesystem::remove_all(root / "ci" / "dependencies" / std::string(project_name), error);
    }
  }
}

CiPruneResult pruneCiRuns(const std::filesystem::path& state_root,
                          std::optional<std::string_view> project_name,
                          const CiPruneOptions& options) {
  if (project_name.has_value() && !isValidProjectName(*project_name)) {
    throw std::invalid_argument("invalid project name for CI prune");
  }
  CiPruneResult result;
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  const std::uint64_t now =
      options.now_epoch_seconds != 0 ? options.now_epoch_seconds
                                     : static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
  const std::uint64_t age_cutoff =
      (options.keep_days.has_value() && *options.keep_days > 0 && *options.keep_days < now / 86400ULL)
          ? (now - (*options.keep_days) * 86400ULL)
          : 0ULL;

  Descriptor root_fd(openDir(root));
  Descriptor ci_fd(ensureDirAt(root_fd, "ci"));
  Descriptor spool_fd(ensureDirAt(ci_fd, "spool"));
  lockExclusive(spool_fd);

  const std::filesystem::path runs_root = root / "ci" / "runs";
  std::error_code ec;
  if (!std::filesystem::is_directory(runs_root, ec)) return result;

  std::vector<std::string> target_projects;
  if (project_name.has_value()) {
    if (std::filesystem::is_directory(runs_root / std::string(*project_name), ec)) {
      target_projects.emplace_back(*project_name);
    }
  } else {
    for (const auto& entry : std::filesystem::directory_iterator(runs_root, ec)) {
      const std::string name = entry.path().filename().string();
      if (entry.is_directory(ec) && !entry.is_symlink(ec) && isValidProjectName(name)) {
        target_projects.push_back(name);
      }
    }
    std::sort(target_projects.begin(), target_projects.end());
  }

  // Bytes count when their last name goes: one bundle can be a job's artifact,
  // its workflow's and a release's at once.
  struct Names {
    std::uint64_t all = 0;   // when first met, before anything was removed
    std::uint64_t gone = 0;
  };
  std::map<std::pair<dev_t, ino_t>, Names> bundles;
  const auto freedBy = [&bundles](const std::filesystem::path& file) -> std::uint64_t {
    struct stat st {};
    if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    auto& names = bundles[{st.st_dev, st.st_ino}];
    if (names.all == 0) names.all = static_cast<std::uint64_t>(st.st_nlink);
    return ++names.gone == names.all ? static_cast<std::uint64_t>(st.st_size) : 0;
  };
  const auto treeSize = [&freedBy](const std::filesystem::path& dir) -> std::uint64_t {
    std::uint64_t total = 0;
    std::error_code walk_ec;
    for (std::filesystem::recursive_directory_iterator it(
             dir, std::filesystem::directory_options::skip_permission_denied, walk_ec),
         end;
         it != end && !walk_ec; it.increment(walk_ec)) {
      total += freedBy(it->path());
    }
    return total;
  };

  for (const auto& project : target_projects) {
    const std::filesystem::path proj_runs = runs_root / project;
    std::vector<std::string> ids;
    std::error_code list_ec;
    for (const auto& run_entry : std::filesystem::directory_iterator(proj_runs, list_ec)) {
      const std::string id = run_entry.path().filename().string();
      if (run_entry.is_directory(list_ec) && !run_entry.is_symlink(list_ec) && isValidCiId(id)) {
        ids.push_back(id);
      }
    }
    std::sort(ids.begin(), ids.end(), std::greater<>());

    std::set<std::pair<std::string, std::string>> release_tag_commits;
    for (const auto& rel : loadReleases(root, project, 10000)) {
      if (!rel.tag.empty() && !rel.commit_id.empty()) {
        release_tag_commits.emplace("refs/tags/" + rel.tag, rel.commit_id);
      }
    }

    std::map<std::string, std::vector<std::string>, std::greater<>> groups;
    std::map<std::string, std::uint64_t> group_epoch;
    std::set<std::string> active_groups;
    std::set<std::string> release_groups;

    for (const auto& id : ids) {
      const auto record = loadCiRun(root, project, id);
      const std::string group = record && !record->parent_run_id.empty() ? record->parent_run_id : id;
      groups[group].push_back(id);
      if (record) {
        const std::uint64_t ts = record->finished_epoch_seconds != 0 ? record->finished_epoch_seconds
                               : record->started_epoch_seconds != 0 ? record->started_epoch_seconds
                                                                    : record->heartbeat_epoch_seconds;
        group_epoch[group] = std::max(group_epoch[group], ts);
      }
      if (record && release_tag_commits.count({record->ref, record->commit_id})) release_groups.insert(group);
      if (!record || ciRunStatusIsActive(record->status)) active_groups.insert(group);
      const auto parent_dir = proj_runs / group;
      if (std::filesystem::exists(parent_dir / "workflow.ini", ec) &&
          !std::filesystem::exists(parent_dir / "outputs-committed", ec)) {
        active_groups.insert(group);
      }
    }
    for (const auto& group : std::set<std::string>(active_groups)) {
      for (const auto& needed : runsNeededBy(root, project, group)) {
        for (const auto& [owner, members] : groups) {
          if (std::find(members.begin(), members.end(), needed) != members.end()) active_groups.insert(owner);
        }
      }
    }

    std::size_t terminal_rank = 0;
    for (const auto& [group, members] : groups) {
      if (active_groups.count(group)) {
        ++result.preserved_active;
        continue;
      }
      if (release_groups.count(group)) {
        ++result.preserved_release;
        continue;
      }
      const std::size_t rank = terminal_rank++;
      const bool exceeds_keep_runs = options.keep_runs.has_value() && rank >= *options.keep_runs;
      const bool exceeds_keep_days =
          options.keep_days.has_value() &&
          (*options.keep_days == 0 || (age_cutoff != 0 && group_epoch[group] != 0 && group_epoch[group] < age_cutoff));
      if (!exceeds_keep_runs && !exceeds_keep_days) continue;

      if (options.artifacts_only) {
        for (const auto& id : members) {
          const auto art_dir = proj_runs / id / "artifacts";
          std::error_code art_ec;
          if (!std::filesystem::is_directory(art_dir, art_ec)) continue;
          bool any_in_run = false;
          for (const auto& file : std::filesystem::directory_iterator(art_dir, art_ec)) {
            const std::string fname = file.path().filename().string();
            if (!endsWith(fname, ".ini")) continue;
            const std::string base = fname.substr(0, fname.size() - 4);
            std::ifstream in(file.path(), std::ios::binary);
            if (!in) continue;
            const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            try {
              const CiArtifactRecord rec = parseArtifact(content);
              if (rec.expires_epoch_seconds == 0) continue;  // durable artifact
            } catch (const std::exception&) {
            }
            const auto tar_path = art_dir / (base + ".tar");
            std::error_code sz_ec;
            const std::uint64_t tar_sz = freedBy(tar_path);
            const std::uint64_t ini_sz = std::filesystem::file_size(file.path(), sz_ec);
            if (!options.dry_run) {
              std::error_code rm_ec;
              std::filesystem::remove(tar_path, rm_ec);
              std::filesystem::remove(file.path(), rm_ec);
            }
            ++result.artifacts_removed;
            result.bytes_reclaimed += tar_sz + ini_sz;
            any_in_run = true;
          }
          if (any_in_run) result.affected_runs.push_back(project + "/" + id);
        }
      } else {
        for (const auto& id : members) {
          const auto run_dir = proj_runs / id;
          const std::uint64_t bytes = treeSize(run_dir);
          if (!options.dry_run) {
            if (!removeWhole(run_dir)) continue;
            std::error_code permit_ec;
            std::filesystem::remove(root / "ci" / "permits" / (id + ".ini"), permit_ec);
          }
          ++result.runs_removed;
          result.bytes_reclaimed += bytes;
          result.affected_runs.push_back(project + "/" + id);
        }
        if (!options.dry_run) {
          std::error_code grp_ec;
          std::filesystem::remove(root / "ci" / "groups" / (group + ".ini"), grp_ec);
        }
      }
    }
  }
  return result;
}

}  // namespace ckgit
