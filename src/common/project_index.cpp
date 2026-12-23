// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/project_index.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_settings.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"

namespace ckgit {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kSweepInterval = std::chrono::seconds(60);
constexpr auto kProjectDeadline = std::chrono::seconds(60);
// Between two results lie at most one interval and one project.
constexpr auto kStalledAfter = 2 * (kSweepInterval + kProjectDeadline);
constexpr std::size_t kRefOutputLimit = 8 * 1024 * 1024;
constexpr std::size_t kRecordLimit = 64 * 1024;
constexpr std::size_t kActivityOutputLimit = (kProjectIndexCommitLimit + 1) * 24;
constexpr std::size_t kCommitListingOutputLimit = (kProjectIndexCommitLimit + 1) * 90;
// Hooks get prompt service without starving startup or sweep progress when
// a busy project receives pushes continuously.
constexpr std::size_t kUrgentRefreshBurst = 4;

std::uint64_t unsignedNumber(std::string_view value) {
  std::uint64_t number{};
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
  return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() ? number : 0;
}

std::string trimNewlines(std::string value) {
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
    value.pop_back();
  }
  return value;
}

std::vector<std::string_view> split(std::string_view value, char delimiter) {
  std::vector<std::string_view> fields;
  for (std::size_t start = 0; start <= value.size();) {
    const auto end = value.find(delimiter, start);
    fields.push_back(value.substr(start, end == value.npos ? end : end - start));
    if (end == value.npos) {
      break;
    }
    start = end + 1;
  }
  return fields;
}

bool isObjectId(std::string_view value) {
  return (value.size() == 40 || value.size() == 64) &&
         std::all_of(value.begin(), value.end(), [](char character) {
           return (character >= '0' && character <= '9') ||
                  (character >= 'a' && character <= 'f');
         });
}

bool isPlainDirectory(const std::filesystem::path& path) {
  std::error_code error;
  return std::filesystem::is_directory(std::filesystem::symlink_status(path, error)) && !error;
}

bool isRepositoryDirectory(const std::filesystem::path& path) {
  if (!isPlainDirectory(path) || !isPlainDirectory(path / "objects")) {
    return false;
  }
  std::error_code error;
  return std::filesystem::is_regular_file(std::filesystem::symlink_status(path / "HEAD", error)) &&
         !error;
}

std::set<std::string> inventory(const std::filesystem::path& root) {
  std::set<std::string> names;
  std::error_code error;
  std::filesystem::directory_iterator iterator(
      root, std::filesystem::directory_options::skip_permission_denied, error);
  if (error) {
    throw std::runtime_error("cannot inspect hosted project root");
  }
  const std::filesystem::directory_iterator end;
  while (iterator != end) {
    const auto path = iterator->path();
    const auto filename = path.filename().string();
    if (filename.size() > 4 && filename.ends_with(".git")) {
      const auto name = filename.substr(0, filename.size() - 4);
      if (isValidProjectName(name) && isRepositoryDirectory(path)) {
        names.insert(name);
      }
    }
    iterator.increment(error);
    if (error) {
      // Never interpret a partial inventory as permission to delete records
      // (or their on-disk metadata).
      throw std::runtime_error("cannot complete hosted project inventory");
    }
  }
  return names;
}

std::string readHead(const std::filesystem::path& path) {
  const int descriptor = open((path / "HEAD").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    throw std::runtime_error("cannot read repository HEAD");
  }
  struct stat status {};
  std::array<char, 4097> buffer{};
  const bool regular = fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode);
  const auto count = regular ? read(descriptor, buffer.data(), buffer.size()) : -1;
  close(descriptor);
  if (count < 0 || static_cast<std::size_t>(count) == buffer.size()) {
    throw std::runtime_error("invalid repository HEAD");
  }
  return trimNewlines(std::string(buffer.data(), static_cast<std::size_t>(count)));
}

std::uint64_t fingerprint(std::string_view refs, std::string_view head) {
  std::uint64_t hash = 14695981039346656037ULL;
  const auto append = [&hash](std::string_view bytes) {
    for (const unsigned char byte : bytes) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
  };
  append(refs);
  append(std::string_view("\0", 1));
  append(head);
  return hash;
}

std::uint64_t nowEpoch() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}

std::string utcDay(std::uint64_t epoch) {
  if (epoch > static_cast<std::uint64_t>(std::numeric_limits<time_t>::max())) {
    return {};
  }
  const auto time = static_cast<time_t>(epoch);
  std::tm broken_down{};
  if (gmtime_r(&time, &broken_down) == nullptr || broken_down.tm_year < -1900 ||
      broken_down.tm_year > 8099) {
    return {};
  }
  std::array<char, 11> formatted{};
  if (std::strftime(formatted.data(), formatted.size(), "%Y-%m-%d", &broken_down) == 0) {
    return {};
  }
  return formatted.data();
}

class Inspection {
 public:
  explicit Inspection(std::filesystem::path repository)
      : repository_(std::move(repository)), deadline_(Clock::now() + kProjectDeadline) {}

  ProcessResult git(const std::vector<std::string>& arguments, std::size_t limit) const {
    ProcessOptions options;
    options.output_limit = limit;
    return run(arguments, options);
  }

  ProcessResult run(const std::vector<std::string>& arguments, ProcessOptions options) const {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - Clock::now());
    if (remaining.count() <= 0) {
      throw std::runtime_error("project indexing exceeded 60 seconds");
    }
    std::vector<std::string> command{"git", "--no-optional-locks", "--no-pager", "--git-dir",
                                     repository_.string(), "-c", "log.showSignature=false", "-c",
                                     "core.commitGraph=false"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    options.timeout = remaining;
    const auto result = runProcess(command, options);
    if (result.timed_out) {
      throw std::runtime_error("project indexing exceeded 60 seconds");
    }
    return result;
  }

  // For listings without a useful bound: hands over one NUL-terminated record
  // at a time and keeps nothing.
  void records(const std::vector<std::string>& arguments, const std::function<void(std::string_view)>& record) const {
    std::string pending;
    ProcessOptions options;
    options.output_limit = 0;
    options.inherit_stderr = true;
    options.on_output = [&](std::string_view chunk) {
      for (std::size_t end; (end = chunk.find('\0')) != std::string_view::npos; chunk.remove_prefix(end + 1)) {
        pending.append(chunk.substr(0, end));
        record(pending);
        pending.clear();
      }
      if (pending.size() + chunk.size() > kRecordLimit) throw std::runtime_error("project indexing output limit exceeded");
      pending.append(chunk);
    };
    if (run(arguments, options).exit_code != 0) throw std::runtime_error("Git could not inspect repository");
  }

  std::string require(std::initializer_list<std::string> arguments, std::size_t limit) const {
    const auto result = git(arguments, limit);
    if (result.exit_code != 0 || result.output_truncated) {
      throw std::runtime_error(result.output_truncated ? "project indexing output limit exceeded"
                                                       : "Git could not inspect repository");
    }
    return result.output;
  }

 private:
  std::filesystem::path repository_;
  Clock::time_point deadline_;
};

void readRefs(ProjectSummary& summary, const std::string& listing) {
  std::vector<ProjectRef> branches;
  std::vector<ProjectRef> tags;
  for (const auto line : split(listing, '\n')) {
    if (line.empty()) {
      continue;
    }
    const auto fields = split(line, '\t');
    if (fields.size() != 6 || !isObjectId(fields[1])) {
      throw std::runtime_error("Git returned an invalid ref record");
    }
    ProjectRef ref;
    if (fields[0].starts_with("refs/heads/")) {
      ++summary.branch_count;
      ref.name = fields[0].substr(11);
    } else if (fields[0].starts_with("refs/tags/")) {
      ++summary.tag_count;
      ref.name = fields[0].substr(10);
      ref.is_tag = true;
    } else {
      continue;
    }
    // A commit's peeled ID is used for browsing; an annotated tag's own
    // creation (tagger) date is kept distinct from the commit it points at.
    ref.id = isObjectId(fields[2]) ? fields[2] : fields[1];
    ref.epoch_seconds = unsignedNumber(fields[3]);
    // A tag of a tag may be named here instead of what the inner one points
    // at; only a file or folder is certain not to be a commit.
    const auto& type = fields[5].empty() ? fields[4] : fields[5];
    ref.is_commit = type != "blob" && type != "tree";
    if (ref.is_tag) tags.push_back(std::move(ref));
    else branches.push_back(std::move(ref));
  }
  const auto refOrder = [](const ProjectRef& left, const ProjectRef& right) {
    if (left.epoch_seconds != right.epoch_seconds) {
      return left.epoch_seconds > right.epoch_seconds;
    }
    return left.name != right.name ? left.name < right.name : left.is_tag < right.is_tag;
  };
  std::sort(branches.begin(), branches.end(), refOrder);
  std::sort(tags.begin(), tags.end(), refOrder);
  summary.refs_truncated = branches.size() + tags.size() > kProjectIndexRefLimit;
  // Reserve capacity for branches (always retaining default_branch) separately
  // from tags so >500 recent tags can never evict the default branch or other
  // active branches from the dashboard ref picker.
  if (branches.size() > kProjectIndexRefLimit) {
    std::vector<ProjectRef> kept;
    kept.reserve(kProjectIndexRefLimit);
    if (!summary.default_branch.empty()) {
      const auto def = std::find_if(branches.begin(), branches.end(), [&](const ProjectRef& r) {
        return r.name == summary.default_branch;
      });
      if (def != branches.end()) {
        kept.push_back(*def);
        branches.erase(def);
      }
    }
    for (std::size_t i = 0; i < branches.size() && kept.size() < kProjectIndexRefLimit; ++i) {
      kept.push_back(std::move(branches[i]));
    }
    branches = std::move(kept);
  }
  const std::size_t tag_cap = branches.size() < kProjectIndexRefLimit ? kProjectIndexRefLimit - branches.size() : 0;
  if (tags.size() > tag_cap) tags.resize(tag_cap);
  summary.refs.reserve(branches.size() + tags.size());
  for (auto& b : branches) summary.refs.push_back(std::move(b));
  for (auto& t : tags) summary.refs.push_back(std::move(t));
  std::sort(summary.refs.begin(), summary.refs.end(), refOrder);
}

void readLastCommit(ProjectSummary& summary, const Inspection& inspection) {
  // Committer timestamps need not increase along a branch. A one-commit
  // log only examines tips and can miss a later-dated ancestor, so choose
  // the maximum timestamp over a bounded walk of advertised refs (matching
  // fingerprint(): refs/heads and refs/tags, plus detached HEAD when valid).
  std::vector<std::string> args{"log", "--branches", "--tags"};
  if (summary.valid_head) args.push_back(summary.head_id);
  args.push_back("--format=%ct%x09%H");
  args.push_back("--max-count=" + std::to_string(kProjectIndexCommitLimit + 1));
  const auto listing = inspection.git(std::move(args), kCommitListingOutputLimit);
  if (listing.output_truncated) {
    throw std::runtime_error("commit index output limit exceeded");
  }
  if (listing.exit_code != 0) {
    if (summary.branch_count != 0 || summary.valid_head) {
      throw std::runtime_error("Git could not read the last commit");
    }
    return;
  }
  if (listing.output.empty()) {
    // Valid for an empty repo or a tag-only repo whose tags point solely to
    // non-commit objects (blobs/trees).
    return;
  }
  std::string newest_id;
  std::uint64_t newest_epoch{};
  std::size_t count{};
  for (const auto line : split(listing.output, '\n')) {
    if (line.empty()) {
      continue;
    }
    if (count++ == kProjectIndexCommitLimit) {
      break;
    }
    const auto fields = split(line, '\t');
    if (fields.size() != 2 || !isObjectId(fields[1])) {
      throw std::runtime_error("Git returned an invalid commit record");
    }
    const auto epoch = unsignedNumber(fields[0]);
    if (newest_id.empty() || epoch > newest_epoch) {
      newest_id = fields[1];
      newest_epoch = epoch;
    }
  }
  if (newest_id.empty()) {
    return;
  }
  // Put the bounded subject last so a huge commit message cannot hide its ID
  // or time. Names and subjects are escaped only by the HTML page builder.
  const auto result = inspection.git({"show", "--no-patch", "--format=%H%x00%ct%x00%an%x00%s", newest_id, "--"},
                                     16 * 1024);
  if (result.exit_code != 0 || result.output.empty()) {
    if (summary.branch_count != 0 || summary.tag_count != 0) {
      throw std::runtime_error("Git could not read the last commit");
    }
    return;
  }
  const auto fields = split(result.output, '\0');
  if (fields.size() < 4 || !isObjectId(fields[0])) {
    throw std::runtime_error("Git returned an invalid commit record");
  }
  CommitSummary commit;
  commit.id = fields[0];
  commit.epoch_seconds = unsignedNumber(fields[1]);
  commit.author = fields[2].substr(0, 1024);
  commit.subject = trimNewlines(std::string(fields[3].substr(0, 4096)));
  summary.last_commit_epoch_seconds = commit.epoch_seconds;
  summary.last_commit = std::move(commit);
}

void readSize(ProjectSummary& summary, const Inspection& inspection) {
  const auto output = inspection.require({"count-objects", "-v"}, 64 * 1024);
  for (const auto line : split(output, '\n')) {
    const auto separator = line.find(": ");
    if (separator == line.npos) {
      continue;
    }
    const auto key = line.substr(0, separator);
    const auto value = unsignedNumber(line.substr(separator + 2));
    if (key == "count" || key == "in-pack") {
      summary.object_count += value;
    } else if (key == "size" || key == "size-pack") {
      summary.size_bytes += value * 1024;
    }
  }
}

void readActivity(ProjectSummary& summary, const Inspection& inspection) {
  if (!summary.valid_head) {
    return;
  }
  const auto output = inspection.require(
      {"log", "--format=%ct", "--max-count=" + std::to_string(kProjectIndexCommitLimit + 1),
       summary.head_id, "--"}, kActivityOutputLimit);
  std::size_t count = 0;
  for (const auto line : split(output, '\n')) {
    if (line.empty()) {
      continue;
    }
    if (count++ == kProjectIndexCommitLimit) {
      summary.history_truncated = true;
      break;
    }
    const auto day = utcDay(unsignedNumber(line));
    if (!day.empty()) {
      ++summary.activity[day];
    }
  }
}

void readReadme(ProjectSummary& summary, const Inspection& inspection) {
  if (!summary.valid_head) {
    return;
  }
  constexpr std::array<std::string_view, 4> candidates{"readme.md", "readme.markdown", "readme", "readme.txt"};
  std::size_t best = candidates.size();
  std::string object_id;
  inspection.records({"ls-tree", "-z", summary.head_id}, [&](std::string_view record) {
    const auto tab = record.find('\t');
    if (tab == record.npos) {
      return;
    }
    const auto info = split(record.substr(0, tab), ' ');
    if (info.size() != 3 || info[1] != "blob" || info[0] == "120000" || !isObjectId(info[2])) {
      return;
    }
    const auto name = record.substr(tab + 1);
    std::string lower(name);
    for (char& character : lower) {
      if (character >= 'A' && character <= 'Z') {
        character = static_cast<char>(character + ('a' - 'A'));
      }
    }
    const auto found = std::find(candidates.begin(), candidates.end(), lower);
    const auto rank = static_cast<std::size_t>(found - candidates.begin());
    if (rank < best) {
      best = rank;
      summary.readme_path = name;
      object_id = info[2];
    }
  });
  if (!object_id.empty()) {
    const auto content = inspection.git({"cat-file", "blob", object_id}, kProjectIndexReadmeLimit);
    if (content.exit_code != 0) {
      throw std::runtime_error("Git could not read README");
    }
    summary.readme_content = content.output;
    summary.readme_truncated = content.output_truncated;
  }
}

// Fast filesystem ref fingerprint (HEAD + packed-refs + loose refs/heads & refs/tags)
// so steady sweeps and cold restarts skip spawning git when refs have not changed.
// Returns 0 when the repository uses a non-files ref backend (e.g. reftable) or
// cannot be read directly, forcing the standard git for-each-ref check.
std::uint64_t fsRefsFingerprint(const std::filesystem::path& repository) {
  std::error_code ec;
  if (std::filesystem::exists(repository / "reftable", ec)) {
    return 0;
  }
  std::uint64_t hash = 14695981039346656037ULL;
  const auto mix = [&hash](std::string_view bytes) {
    for (const unsigned char b : bytes) {
      hash ^= b;
      hash *= 1099511628211ULL;
    }
  };
  const auto readSmallFile = [](const std::filesystem::path& p, std::size_t cap, bool& ok) -> std::string {
    ok = false;
    const int fd = ::open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::size_t>(st.st_size) > cap) {
      ::close(fd);
      return {};
    }
    std::string out(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t done = 0;
    while (done < out.size()) {
      const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { ::close(fd); return {}; }
      done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    ok = true;
    return out;
  };

  bool head_ok = false;
  const std::string head = readSmallFile(repository / "HEAD", 4096, head_ok);
  if (!head_ok) return 0;
  mix("HEAD"); mix(std::string_view("\0", 1)); mix(head); mix(std::string_view("\0", 1));

  const auto packed_path = repository / "packed-refs";
  if (std::filesystem::exists(packed_path, ec)) {
    bool packed_ok = false;
    const std::string packed = readSmallFile(packed_path, 8 * 1024 * 1024, packed_ok);
    if (!packed_ok) return 0;
    mix("packed-refs"); mix(std::string_view("\0", 1)); mix(packed); mix(std::string_view("\0", 1));
  }

  std::vector<std::pair<std::string, std::filesystem::path>> loose;
  for (const char* sub : {"heads", "tags"}) {
    const auto base = repository / "refs" / sub;
    if (!std::filesystem::is_directory(base, ec)) continue;
    for (std::filesystem::recursive_directory_iterator it(base, ec), end; it != end && !ec; it.increment(ec)) {
      std::error_code st_ec;
      const auto status = it->symlink_status(st_ec);
      if (st_ec || std::filesystem::is_symlink(status)) return 0;
      if (!std::filesystem::is_regular_file(status)) continue;
      const auto rel = std::filesystem::relative(it->path(), repository, st_ec);
      if (st_ec || rel.empty()) return 0;
      loose.emplace_back(rel.generic_string(), it->path());
    }
    if (ec) return 0;
  }
  std::sort(loose.begin(), loose.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (const auto& [rel, full] : loose) {
    bool ok = false;
    const std::string val = readSmallFile(full, 1024, ok);
    if (!ok) return 0;
    mix(rel); mix(std::string_view("\0", 1)); mix(val); mix(std::string_view("\0", 1));
  }
  return hash == 0 ? 1ULL : hash;
}

std::string escapeIniValue(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out += c;
  }
  return out;
}

std::optional<std::string> unescapeIniValue(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '\\') {
      if (i + 1 >= value.size()) return std::nullopt;
      const char next = value[++i];
      if (next == '\\') out += '\\';
      else if (next == 'n') out += '\n';
      else if (next == 'r') out += '\r';
      else if (next == 't') out += '\t';
      else return std::nullopt;
    } else {
      out += value[i];
    }
  }
  return out;
}

bool ensurePrivateDir(const std::filesystem::path& path) {
  if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) return false;
  if ((st.st_mode & 0077) != 0) {
    if (::chmod(path.c_str(), 0700) != 0) return false;
  }
  return true;
}

bool atomicWritePrivateFile(const std::filesystem::path& dir, const std::string& filename, std::string_view content) {
  const int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir_fd < 0) return false;
  struct DirGuard {
    int fd;
    ~DirGuard() { if (fd >= 0) ::close(fd); }
  } dg{dir_fd};
  std::random_device rd;
  const std::string tmp_name = "." + filename + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(rd());
  const int fd = ::openat(dir_fd, tmp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  bool ok = (::fchmod(fd, 0600) == 0);
  std::size_t done = 0;
  while (ok && done < content.size()) {
    const ssize_t n = ::write(fd, content.data() + done, content.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { ok = false; break; }
    done += static_cast<std::size_t>(n);
  }
  if (ok && ::fsync(fd) != 0) ok = false;
  if (::close(fd) != 0) ok = false;
  if (ok && ::renameat(dir_fd, tmp_name.c_str(), dir_fd, filename.c_str()) != 0) ok = false;
  if (!ok) {
    ::unlinkat(dir_fd, tmp_name.c_str(), 0);
    return false;
  }
  ::fsync(dir_fd);
  return true;
}

std::optional<std::string> readPrivateFileCapped(const std::filesystem::path& path, std::size_t cap) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  struct Guard {
    int fd;
    ~Guard() { if (fd >= 0) ::close(fd); }
  } g{fd};
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
      (st.st_mode & 0077) != 0 || st.st_size < 0 || static_cast<std::size_t>(st.st_size) > cap) {
    return std::nullopt;
  }
  std::string out(static_cast<std::size_t>(st.st_size), '\0');
  std::size_t done = 0;
  while (done < out.size()) {
    const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return std::nullopt;
    done += static_cast<std::size_t>(n);
  }
  return out;
}

void savePersistedSnapshot(const std::filesystem::path& state_root, const ProjectSummary& summary,
                           std::uint64_t fs_fp) {
  if (!isValidProjectName(summary.name)) return;
  const auto projects_dir = state_root / "projects";
  const auto proj_dir = projects_dir / summary.name;
  if (!ensurePrivateDir(projects_dir) || !ensurePrivateDir(proj_dir)) return;

  std::string ini;
  ini.reserve(2048);
  ini += "schema_version=2\n";
  ini += "fingerprint=" + std::to_string(summary.fingerprint) + "\n";
  ini += "fs_fingerprint=" + std::to_string(fs_fp) + "\n";
  ini += "generated_epoch_seconds=" + std::to_string(summary.generated_epoch_seconds) + "\n";
  ini += "default_branch=" + escapeIniValue(summary.default_branch) + "\n";
  ini += std::string("valid_head=") + (summary.valid_head ? "1\n" : "0\n");
  ini += "head_id=" + summary.head_id + "\n";
  ini += "branch_count=" + std::to_string(summary.branch_count) + "\n";
  ini += "tag_count=" + std::to_string(summary.tag_count) + "\n";
  ini += "size_bytes=" + std::to_string(summary.size_bytes) + "\n";
  ini += "object_count=" + std::to_string(summary.object_count) + "\n";
  ini += "last_commit_epoch_seconds=" + std::to_string(summary.last_commit_epoch_seconds) + "\n";
  if (summary.last_commit.has_value()) {
    ini += "last_commit_id=" + summary.last_commit->id + "\n";
    ini += "last_commit_author=" + escapeIniValue(summary.last_commit->author) + "\n";
    ini += "last_commit_subject=" + escapeIniValue(summary.last_commit->subject) + "\n";
    ini += "last_commit_epoch=" + std::to_string(summary.last_commit->epoch_seconds) + "\n";
  }
  ini += "readme_path=" + escapeIniValue(summary.readme_path) + "\n";
  ini += std::string("readme_truncated=") + (summary.readme_truncated ? "1\n" : "0\n");
  ini += std::string("refs_truncated=") + (summary.refs_truncated ? "1\n" : "0\n");
  ini += std::string("history_truncated=") + (summary.history_truncated ? "1\n" : "0\n");
  for (const auto& ref : summary.refs) {
    ini += std::string("ref=") + (!ref.is_commit ? "O\t" : ref.is_tag ? "T\t" : "H\t") + std::to_string(ref.epoch_seconds) + "\t" +
           ref.id + "\t" + escapeIniValue(ref.name) + "\n";
  }
  for (const auto& [day, count] : summary.activity) {
    ini += "activity=" + day + "\t" + std::to_string(count) + "\n";
  }

  if (!summary.readme_path.empty() && !summary.readme_truncated) {
    atomicWritePrivateFile(proj_dir, "readme.md", summary.readme_content);
  } else {
    std::error_code ec;
    std::filesystem::remove(proj_dir / "readme.md", ec);
  }
  atomicWritePrivateFile(proj_dir, "index.ini", ini);
}

struct LoadedSnapshot {
  ProjectSummary summary;
  std::uint64_t fs_fingerprint{};
  // Written by an earlier version: good to show, but read the refs again.
  bool outdated{false};
};

std::optional<LoadedSnapshot> loadPersistedSnapshot(const std::filesystem::path& state_root,
                                                    const std::string& project_name) {
  if (!isValidProjectName(project_name)) return std::nullopt;
  const auto proj_dir = state_root / "projects" / project_name;
  const auto ini = readPrivateFileCapped(proj_dir / "index.ini", 4 * 1024 * 1024);
  if (!ini.has_value()) return std::nullopt;

  LoadedSnapshot loaded;
  loaded.summary.name = project_name;
  loaded.summary.indexing = false;
  bool has_schema = false;
  std::string lc_id, lc_author, lc_subject;
  std::uint64_t lc_epoch = 0;
  bool has_lc = false;

  std::size_t pos = 0;
  while (pos < ini->size()) {
    const auto nl = ini->find('\n', pos);
    const std::string_view line(ini->data() + pos, (nl == std::string::npos ? ini->size() : nl) - pos);
    pos = (nl == std::string::npos) ? ini->size() : nl + 1;
    if (line.empty()) continue;
    const auto eq = line.find('=');
    if (eq == std::string_view::npos || eq == 0) return std::nullopt;
    const auto key = line.substr(0, eq);
    const auto val = line.substr(eq + 1);
    if (key == "schema_version") {
      // Version 1 does not tell a tag on a file from a tag on a commit.
      if (val != "1" && val != "2") return std::nullopt;
      loaded.outdated = val == "1";
      has_schema = true;
    } else if (key == "fingerprint") {
      loaded.summary.fingerprint = unsignedNumber(val);
    } else if (key == "fs_fingerprint") {
      loaded.fs_fingerprint = unsignedNumber(val);
    } else if (key == "generated_epoch_seconds") {
      loaded.summary.generated_epoch_seconds = unsignedNumber(val);
    } else if (key == "default_branch") {
      const auto decoded = unescapeIniValue(val);
      if (!decoded) return std::nullopt;
      loaded.summary.default_branch = *decoded;
    } else if (key == "valid_head") {
      if (val != "0" && val != "1") return std::nullopt;
      loaded.summary.valid_head = (val == "1");
    } else if (key == "head_id") {
      if (!val.empty() && !isObjectId(val)) return std::nullopt;
      loaded.summary.head_id = std::string(val);
    } else if (key == "branch_count") {
      loaded.summary.branch_count = static_cast<std::size_t>(unsignedNumber(val));
    } else if (key == "tag_count") {
      loaded.summary.tag_count = static_cast<std::size_t>(unsignedNumber(val));
    } else if (key == "size_bytes") {
      loaded.summary.size_bytes = unsignedNumber(val);
    } else if (key == "object_count") {
      loaded.summary.object_count = unsignedNumber(val);
    } else if (key == "last_commit_epoch_seconds") {
      loaded.summary.last_commit_epoch_seconds = unsignedNumber(val);
    } else if (key == "last_commit_id") {
      if (!isObjectId(val)) return std::nullopt;
      lc_id = std::string(val);
      has_lc = true;
    } else if (key == "last_commit_author") {
      const auto decoded = unescapeIniValue(val);
      if (!decoded) return std::nullopt;
      lc_author = *decoded;
    } else if (key == "last_commit_subject") {
      const auto decoded = unescapeIniValue(val);
      if (!decoded) return std::nullopt;
      lc_subject = *decoded;
    } else if (key == "last_commit_epoch") {
      lc_epoch = unsignedNumber(val);
    } else if (key == "readme_path") {
      const auto decoded = unescapeIniValue(val);
      if (!decoded) return std::nullopt;
      loaded.summary.readme_path = *decoded;
    } else if (key == "readme_truncated") {
      if (val != "0" && val != "1") return std::nullopt;
      loaded.summary.readme_truncated = (val == "1");
    } else if (key == "refs_truncated") {
      if (val != "0" && val != "1") return std::nullopt;
      loaded.summary.refs_truncated = (val == "1");
    } else if (key == "history_truncated") {
      if (val != "0" && val != "1") return std::nullopt;
      loaded.summary.history_truncated = (val == "1");
    } else if (key == "ref") {
      const auto fields = split(val, '\t');
      if (fields.size() != 4 || (fields[0] != "H" && fields[0] != "T" && fields[0] != "O") || !isObjectId(fields[2])) {
        return std::nullopt;
      }
      const auto decoded_name = unescapeIniValue(fields[3]);
      if (!decoded_name || decoded_name->empty()) return std::nullopt;
      ProjectRef ref;
      ref.is_tag = fields[0] != "H";
      ref.is_commit = fields[0] != "O";
      ref.epoch_seconds = unsignedNumber(fields[1]);
      ref.id = std::string(fields[2]);
      ref.name = *decoded_name;
      loaded.summary.refs.push_back(std::move(ref));
    } else if (key == "activity") {
      const auto fields = split(val, '\t');
      if (fields.size() != 2 || fields[0].size() != 10) return std::nullopt;
      loaded.summary.activity[std::string(fields[0])] = static_cast<std::size_t>(unsignedNumber(fields[1]));
    } else {
      return std::nullopt;
    }
  }
  if (!has_schema) return std::nullopt;
  if (has_lc) {
    loaded.summary.last_commit = CommitSummary{lc_id, lc_author, lc_subject, lc_epoch};
  }
  if (!loaded.summary.readme_path.empty() && !loaded.summary.readme_truncated) {
    const auto readme = readPrivateFileCapped(proj_dir / "readme.md", kProjectIndexReadmeLimit);
    if (!readme.has_value()) return std::nullopt;
    loaded.summary.readme_content = *readme;
  }
  return loaded;
}

}  // namespace

class ProjectIndex::Impl {
 public:
  Impl(const std::filesystem::path& repo_root,
       const std::optional<std::filesystem::path>& state_root)
      : root_(validatedRepositoryRoot(repo_root)) {
    if (state_root) {
      state_root_ = validatedMetadataRoot(*state_root);
    }
    for (const auto& name : inventory(root_)) {
      if (state_root_) {
        if (auto loaded = loadPersistedSnapshot(*state_root_, name)) {
          try {
            metadata(loaded->summary);
          } catch (const std::exception&) {
          }
          const auto current_fs_fp = fsRefsFingerprint(root_ / (name + ".git"));
          // A fingerprint of 0 makes the next sweep look at the repository.
          fs_fingerprints_[name] = loaded->outdated ? 0 : loaded->fs_fingerprint;
          if (loaded->outdated) loaded->summary.fingerprint = 0;
          records_.emplace(name, std::move(loaded->summary));
          if (loaded->outdated || current_fs_fp == 0 || loaded->fs_fingerprint != current_fs_fp) {
            pending_.insert(name);
          }
          continue;
        }
      }
      ProjectSummary placeholder;
      placeholder.name = name;
      placeholder.indexing = true;
      records_.emplace(name, std::move(placeholder));
      pending_.insert(name);
    }
  }

  ~Impl() { stop(); }

  void start() {
    std::lock_guard lock(mutex_);
    if (worker_.joinable()) {
      return;
    }
    stopping_ = false;
    last_progress_ = Clock::now();
    worker_ = std::thread([this] { run(); });
  }

  void stop() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  void refresh(std::string_view name) {
    if (!isValidProjectName(name)) {
      throw std::invalid_argument("invalid project name for index refresh");
    }
    const bool exists = isRepositoryDirectory(root_ / (std::string(name) + ".git"));
    {
      std::lock_guard lock(mutex_);
      if (exists && !records_.contains(std::string(name))) {
        ProjectSummary placeholder;
        placeholder.name = name;
        placeholder.indexing = true;
        records_.emplace(std::string(name), std::move(placeholder));
      }
      pending_.erase(std::string(name));
      if (urgent_.insert(std::string(name)).second) {
        urgent_order_.emplace_back(name);
      }
    }
    wake_.notify_one();
  }

  void refreshMetadata(std::string_view name) {
    if (!isValidProjectName(name)) {
      throw std::invalid_argument("invalid project name for metadata refresh");
    }
    ProjectSummary updated;
    updated.name = name;
    std::string error;
    try {
      metadata(updated);
    } catch (const std::exception& failure) {
      // This cache refresh follows a successful create/register operation.
      // A derived read error must never turn that success into a failed RPC.
      error = failure.what();
    }
    const bool exists = isRepositoryDirectory(root_ / (std::string(name) + ".git"));
    std::lock_guard lock(mutex_);
    if (exists && !records_.contains(std::string(name))) {
      ProjectSummary placeholder;
      placeholder.name = name;
      placeholder.indexing = true;
      records_.emplace(std::string(name), std::move(placeholder));
    }
    const auto found = records_.find(std::string(name));
    if (found != records_.end()) {
      if (error.empty()) {
        found->second.checkouts = std::move(updated.checkouts);
        found->second.events = std::move(updated.events);
        found->second.ci_runs = std::move(updated.ci_runs);
        found->second.dependency_requests = std::move(updated.dependency_requests);
        found->second.dependency_requests_truncated = updated.dependency_requests_truncated;
        found->second.dependency_error = std::move(updated.dependency_error);
        found->second.releases = std::move(updated.releases);
        found->second.mirror = std::move(updated.mirror);
        found->second.index_error.clear();
      } else {
        found->second.index_error = std::move(error);
      }
      ++metadata_revisions_[std::string(name)];
    }
  }

  void erase(std::string_view name) {
    std::lock_guard lock(mutex_);
    records_.erase(std::string(name));
    fs_fingerprints_.erase(std::string(name));
    pending_.erase(std::string(name));
    urgent_.erase(std::string(name));
    std::erase(urgent_order_, std::string(name));
    metadata_revisions_.erase(std::string(name));
  }

  std::vector<ProjectSummary> snapshot(bool table_only = false) const {
    std::vector<ProjectSummary> records;
    {
      std::lock_guard lock(mutex_);
      records.reserve(records_.size());
      for (const auto& [name, record] : records_) {
        static_cast<void>(name);
        if (!table_only) {
          records.push_back(record);
          continue;
        }
        ProjectSummary row;
        row.name = record.name;
        row.default_branch = record.default_branch;
        row.valid_head = record.valid_head;
        row.branch_count = record.branch_count;
        row.tag_count = record.tag_count;
        row.last_commit_epoch_seconds = record.last_commit_epoch_seconds;
        row.checkouts = record.checkouts;
        row.last_commit = record.last_commit;
        row.head_id = record.head_id;
        row.size_bytes = record.size_bytes;
        row.object_count = record.object_count;
        row.fingerprint = record.fingerprint;
        row.generated_epoch_seconds = record.generated_epoch_seconds;
        row.indexing = record.indexing;
        row.index_error = record.index_error;
        // Carry only the runs the index page shows (running ones and the
        // newest queued one), not every run's steps in every row.
        row.shown_ci_runs = ciRunsToShow(record.ci_runs, &row.queued_ci_runs);
        row.ci_failing = ciFailing(record.ci_runs);
        records.push_back(std::move(row));
      }
    }
    std::sort(records.begin(), records.end(), [](const ProjectSummary& left, const ProjectSummary& right) {
      return left.last_commit_epoch_seconds != right.last_commit_epoch_seconds
                 ? left.last_commit_epoch_seconds > right.last_commit_epoch_seconds
                 : left.name < right.name;
    });
    return records;
  }

  std::optional<ProjectSummary> find(std::string_view name) const {
    std::lock_guard lock(mutex_);
    const auto found = records_.find(std::string(name));
    return found == records_.end() ? std::nullopt : std::optional<ProjectSummary>(found->second);
  }

  Health health() const {
    std::lock_guard lock(mutex_);
    if (sweep_failed_ || Clock::now() - last_progress_ > kStalledAfter) return Health::kFailing;
    const bool building = std::any_of(records_.begin(), records_.end(), [](const auto& record) { return record.second.indexing; });
    return building ? Health::kBuilding : Health::kReady;
  }

  std::optional<std::string> readCiLog(std::string_view project, std::string_view run_id,
                                       std::size_t step) const {
    if (!state_root_ || !isValidProjectName(project)) return std::nullopt;
    return readCiRunLog(*state_root_, project, run_id, step, kProjectIndexCiLogLimit);
  }

  std::optional<CiLogTail> readCiLogTail(std::string_view project, std::string_view run_id, std::size_t step,
                                         std::size_t max_bytes) const {
    if (!state_root_ || !isValidProjectName(project)) return std::nullopt;
    return readCiRunLogTail(*state_root_, project, run_id, step, max_bytes);
  }

  // Reads only the bytes appended past `offset`, for live SSE tailing.
  std::optional<std::string> readCiLogChunk(std::string_view project, std::string_view run_id,
                                            std::size_t step, std::uint64_t offset, std::size_t cap) const {
    if (!state_root_ || !isValidProjectName(project)) return std::nullopt;
    return readCiRunLogChunk(*state_root_, project, run_id, step, offset, cap);
  }

  // Reads one run fresh from disk (bypassing the cached snapshot) so the live
  // status view sees the current heartbeat, step count, and status.
  std::vector<CiWorkflowJobSummary> readCiJobs(std::string_view project, std::string_view run_id) const {
    if (!state_root_ || !isValidProjectName(project) || !isValidCiId(run_id)) return {};
    return loadCiJobsReport(*state_root_, project, run_id).jobs;
  }

  std::optional<CiRunRecord> readCiRun(std::string_view project, std::string_view run_id) const {
    if (!state_root_ || !isValidProjectName(project)) return std::nullopt;
    return ckgit::loadCiRun(*state_root_, project, run_id);
  }

  // Cancels a run: what no runner has started ends at once, a runner stops the
  // rest. Returns false when there is no such run to cancel.
  bool cancelCiRun(std::string_view project, std::string_view run_id) const {
    if (!state_root_ || !isValidProjectName(project) || !isValidCiId(run_id)) return false;
    try {
      return ckgit::cancelCiRun(*state_root_, project, run_id);
    } catch (const std::exception&) {
      return false;
    }
  }

  std::optional<std::string> readCiArtifact(std::string_view project, std::string_view run_id,
                                            std::string_view artifact_name) const {
    if (!state_root_ || !isValidProjectName(project)) return std::nullopt;
    return ckgit::readCiArtifact(*state_root_, project, run_id, artifact_name, kProjectIndexCiArtifactLimit);
  }

  std::optional<std::string> readReleaseAsset(std::string_view project, std::string_view tag,
                                              std::string_view asset_name) const {
    if (!state_root_ || !isValidProjectName(project)) return std::nullopt;
    return ckgit::readCiReleaseAsset(*state_root_, project, tag, asset_name, kProjectIndexCiArtifactLimit);
  }

  void sweep(bool background = false) {
    try {
      sweepProjects(background);
    } catch (const std::exception&) {
      sweepFinished(false);
      throw;
    }
    sweepFinished(true);
  }

 private:
  void sweepFinished(bool success) {
    std::lock_guard lock(mutex_);
    sweep_failed_ = !success;
    last_progress_ = Clock::now();
  }

  void sweepProjects(bool background) {
    std::lock_guard work_lock(work_mutex_);
    const auto names = inventory(root_);
    {
      std::lock_guard lock(mutex_);
      for (auto iterator = records_.begin(); iterator != records_.end();) {
        if (!names.contains(iterator->first)) {
          settled_.erase(iterator->first);
          fs_fingerprints_.erase(iterator->first);
          metadata_revisions_.erase(iterator->first);
          iterator = records_.erase(iterator);
        } else {
          ++iterator;
        }
      }
      for (const auto& name : names) {
        if (!records_.contains(name)) {
          ProjectSummary placeholder;
          placeholder.name = name;
          placeholder.indexing = true;
          records_.emplace(name, std::move(placeholder));
        }
      }
    }
    if (state_root_) {
      const auto swept = sweepOrphanProjectMetadata(root_, *state_root_);
      for (const auto& name : swept.removed) {
        std::cerr << "ckgit: removed the metadata of " << name << ", which was removed with remove-project\n";
      }
      // Once per change, not once per minute.
      if (swept.doubt != sweep_doubt_ || swept.kept != missing_) {
        sweep_doubt_ = swept.doubt;
        missing_ = swept.kept;
        if (!swept.doubt.empty()) {
          std::cerr << "ckgit: " << swept.kept.size() << " project(s) have metadata but no repository, and "
                    << swept.doubt << "; nothing was removed. Check that the disk with the repositories is mounted, "
                    << "then see ckgit-admin doctor\n";
        } else {
          for (const auto& name : swept.kept) {
            std::cerr << "ckgit: the repository of " << name << " is gone, and nobody removed the project with "
                      << "remove-project; its metadata is kept, see ckgit-admin doctor\n";
          }
        }
      }
    }
    for (const auto& name : names) {
      if (background && stopping()) {
        return;
      }
      // A sweep can span many repositories. Serve bounded hook work between
      // projects instead of making a fresh push wait for the full inventory.
      drainUrgent(background);
      if (background && stopping()) {
        return;
      }
      {
        std::lock_guard lock(mutex_);
        pending_.erase(name);
      }
      rebuild(name, false);
    }
  }

  // Caller holds mutex_. FIFO order ensures a repeatedly refreshed name
  // cannot jump ahead of another project's already-queued hook.
  std::string takeUrgent() {
    if (urgent_order_.empty()) {
      return {};
    }
    auto name = std::move(urgent_order_.front());
    urgent_order_.pop_front();
    urgent_.erase(name);
    return name;
  }

  // Caller holds work_mutex_, but never mutex_ while rebuilding.
  void drainUrgent(bool honor_stop) {
    for (std::size_t count = 0; count < kUrgentRefreshBurst; ++count) {
      std::string name;
      {
        std::lock_guard lock(mutex_);
        if (honor_stop && stopping_) {
          return;
        }
        name = takeUrgent();
      }
      if (name.empty()) {
        return;
      }
      rebuild(name, true);
    }
  }

  bool stopping() const {
    std::lock_guard lock(mutex_);
    return stopping_;
  }

  void metadata(ProjectSummary& summary) const {
    if (state_root_) {
      summary.checkouts = loadCheckoutMetadata(*state_root_, summary.name);
      summary.events = loadProjectEvents(*state_root_, summary.name);
      summary.ci_runs = loadCiRuns(*state_root_, summary.name, 16, true);
      try {
        summary.dependency_requests = listCiDependencyRequests(*state_root_, summary.name, 16,
                                                                &summary.dependency_requests_truncated);
      } catch (const std::exception&) {
        summary.dependency_error = "Dependency review records are unavailable or invalid.";
      }
      summary.releases = loadReleases(*state_root_, summary.name);
      summary.mirror = loadMirrorOverview(*state_root_, summary.name);
    }
  }

  // Brings what an older or interrupted server left on the disk up to date, once
  // per process and before anything is read from it. Caller holds work_mutex_.
  // A failure must not keep a project from being served; it is said once.
  void settle(const std::string& name, const std::filesystem::path& repository) {
    if (!settled_.insert(name).second) return;
    try {
      if (state_root_ && !state_settled_) {
        state_settled_ = true;
        if (const auto damaged = repairStateMetadata(*state_root_); damaged != 0) {
          std::cerr << "ckgit: repaired " << damaged << " damaged line(s) in the server event log; the originals are in "
                    << (*state_root_ / "runtime" / "event-log-repairs.log").string() << "\n";
        }
      }
      if (applyRepositorySettings(repository)) {
        std::cerr << "ckgit: updated the repository settings of " << name << "\n";
      }
    } catch (const std::exception& error) {
      std::cerr << "ckgit: could not update " << name << ": " << error.what() << "\n";
    }
  }

  // Caller holds work_mutex_. Git work never holds the snapshot mutex.
  void rebuild(const std::string& name, bool force) {
    const auto repository = root_ / (name + ".git");
    if (!isRepositoryDirectory(repository)) {
      erase(name);
      return;
    }
    settle(name, repository);
    ProjectSummary summary;
    summary.name = name;
    std::uint64_t metadata_revision{};
    std::uint64_t old_fs_fp{};
    std::optional<ProjectSummary> old;
    {
      std::lock_guard lock(mutex_);
      metadata_revision = metadata_revisions_[name];
      if (const auto fp_it = fs_fingerprints_.find(name); fp_it != fs_fingerprints_.end()) {
        old_fs_fp = fp_it->second;
      }
      if (const auto rec_it = records_.find(name); rec_it != records_.end()) {
        old = rec_it->second;
      }
    }
    const std::uint64_t current_fs_fp = fsRefsFingerprint(repository);
    bool did_full_rebuild = false;
    try {
      if (!force && current_fs_fp != 0 && old_fs_fp != 0 && old_fs_fp == current_fs_fp &&
          old && !old->indexing && old->index_error.empty()) {
        // Fast path: HEAD, packed-refs, and loose refs are byte-identical to
        // the last indexed snapshot. Refresh non-Git metadata without spawning
        // any git subprocesses at all.
        summary = *old;
        metadata(summary);
      } else {
        const Inspection inspection(repository);
        const auto refs = inspection.require(
            {"for-each-ref", "--format=%(refname)%09%(objectname)%09%(*objectname)%09%(creatordate:unix)"
                             "%09%(objecttype)%09%(*objecttype)",
             "refs/heads", "refs/tags"}, kRefOutputLimit);
        const auto head = readHead(repository);
        summary.fingerprint = fingerprint(refs, head);
        if (!force && old && !old->indexing && old->index_error.empty() &&
            old->fingerprint == summary.fingerprint) {
          // Metadata can change without Git refs (e.g. checkout registration).
          // A no-op sweep preserves the generation time and all Git-derived data
          // without spawning git rev-parse / log / count-objects / ls-tree / cat-file.
          summary = *old;
          metadata(summary);
        } else {
          constexpr std::string_view prefix = "ref: refs/heads/";
          if (head.starts_with(prefix) && isValidBranchName(std::string_view(head).substr(prefix.size()))) {
            summary.default_branch = head.substr(prefix.size());
          }
          readRefs(summary, refs);
          const auto resolved = inspection.git({"rev-parse", "--verify", "--end-of-options", "HEAD^{commit}"}, 4096);
          if (resolved.exit_code == 0 && !resolved.output_truncated) {
            summary.head_id = trimNewlines(resolved.output);
            summary.valid_head = isObjectId(summary.head_id);
          }
          readLastCommit(summary, inspection);
          readSize(summary, inspection);
          readActivity(summary, inspection);
          readReadme(summary, inspection);
          metadata(summary);
          summary.generated_epoch_seconds = nowEpoch();
          did_full_rebuild = true;
        }
      }
    } catch (const std::exception& error) {
      // Keep a previous usable snapshot during transient errors. The error
      // forces another attempt at the next sweep, even if refs did not move.
      if (const auto old = find(name); old && !old->indexing) {
        summary = *old;
      }
      summary.index_error = error.what();
      summary.indexing = false;
    }
    // Do not resurrect an entry removed while Git was running.
    if (!isRepositoryDirectory(repository)) {
      erase(name);
      return;
    }
    if (state_root_ && did_full_rebuild && summary.index_error.empty()) {
      savePersistedSnapshot(*state_root_, summary, current_fs_fp);
    }
    std::lock_guard lock(mutex_);
    if (summary.index_error.empty()) {
      fs_fingerprints_[name] = current_fs_fp;
    }
    // An immediate registration update wins over a rebuild that started
    // earlier and read metadata before that registration was committed.
    if (metadata_revisions_[name] != metadata_revision) {
      if (const auto found = records_.find(name); found != records_.end()) {
        summary.checkouts = found->second.checkouts;
        summary.events = found->second.events;
        summary.ci_runs = found->second.ci_runs;
        summary.dependency_requests = found->second.dependency_requests;
        summary.dependency_requests_truncated = found->second.dependency_requests_truncated;
        summary.dependency_error = found->second.dependency_error;
        summary.releases = found->second.releases;
        summary.mirror = found->second.mirror;
      }
    }
    records_[name] = std::move(summary);
    last_progress_ = Clock::now();
  }

  void run() {
    auto next_sweep = Clock::now() + kSweepInterval;
    std::size_t urgent_burst = 0;
    for (;;) {
      std::string name;
      {
        std::unique_lock lock(mutex_);
        wake_.wait_until(lock, next_sweep, [this] {
          return stopping_ || !urgent_.empty() || !pending_.empty();
        });
        if (stopping_) {
          return;
        }
        if (Clock::now() < next_sweep) {
          if (!urgent_.empty() && (urgent_burst < kUrgentRefreshBurst || pending_.empty())) {
            name = takeUrgent();
            ++urgent_burst;
          } else if (!pending_.empty()) {
            const auto first = pending_.begin();
            name = *first;
            pending_.erase(first);
            urgent_burst = 0;
          }
        }
      }
      try {
        if (!name.empty()) {
          std::lock_guard work_lock(work_mutex_);
          rebuild(name, true);
        } else {
          sweep(true);
          urgent_burst = 0;
          next_sweep = Clock::now() + kSweepInterval;
        }
      } catch (const std::exception&) {
        // A temporarily unreadable root must not terminate the daemon or
        // remove valid records. Retry on the next scheduled sweep.
        next_sweep = Clock::now() + kSweepInterval;
      }
    }
  }

  std::filesystem::path root_;
  std::optional<std::filesystem::path> state_root_;
  mutable std::mutex mutex_;
  std::mutex work_mutex_;
  std::condition_variable wake_;
  std::map<std::string, ProjectSummary> records_;
  std::map<std::string, std::uint64_t> fs_fingerprints_;
  std::map<std::string, std::uint64_t> metadata_revisions_;
  std::set<std::string> pending_;
  std::set<std::string> urgent_;
  std::deque<std::string> urgent_order_;
  bool stopping_{false};
  // Guarded by work_mutex_.
  std::set<std::string> settled_;
  bool state_settled_{false};
  std::string sweep_doubt_;
  std::vector<std::string> missing_;
  // For health(); guarded by mutex_.
  bool sweep_failed_{false};
  Clock::time_point last_progress_{Clock::now()};
  std::thread worker_;
};

ProjectIndex::ProjectIndex(const std::filesystem::path& repo_root,
                         const std::optional<std::filesystem::path>& state_root)
    : impl_(std::make_unique<Impl>(repo_root, state_root)) {}
ProjectIndex::~ProjectIndex() = default;
void ProjectIndex::start() { impl_->start(); }
void ProjectIndex::stop() { impl_->stop(); }
void ProjectIndex::refresh(std::string_view name) { impl_->refresh(name); }
void ProjectIndex::refreshMetadata(std::string_view name) { impl_->refreshMetadata(name); }
void ProjectIndex::sweep() { impl_->sweep(); }
void ProjectIndex::erase(std::string_view name) { impl_->erase(name); }
std::vector<ProjectSummary> ProjectIndex::snapshot() const { return impl_->snapshot(); }
std::vector<ProjectSummary> ProjectIndex::tableSnapshot() const { return impl_->snapshot(true); }
std::optional<ProjectSummary> ProjectIndex::find(std::string_view name) const { return impl_->find(name); }
ProjectIndex::Health ProjectIndex::health() const { return impl_->health(); }
std::optional<std::string> ProjectIndex::readCiLog(std::string_view project, std::string_view run_id,
                                                   std::size_t step_index) const {
  return impl_->readCiLog(project, run_id, step_index);
}
std::optional<CiLogTail> ProjectIndex::readCiLogTail(std::string_view project, std::string_view run_id,
                                                     std::size_t step_index, std::size_t max_bytes) const {
  return impl_->readCiLogTail(project, run_id, step_index, max_bytes);
}
std::vector<CiWorkflowJobSummary> ProjectIndex::readCiJobs(std::string_view project, std::string_view run_id) const {
  return impl_->readCiJobs(project, run_id);
}
std::optional<CiRunRecord> ProjectIndex::readCiRun(std::string_view project,
                                                   std::string_view run_id) const {
  return impl_->readCiRun(project, run_id);
}
std::optional<std::string> ProjectIndex::readCiLogChunk(std::string_view project, std::string_view run_id,
                                                        std::size_t step, std::uint64_t offset,
                                                        std::size_t cap) const {
  return impl_->readCiLogChunk(project, run_id, step, offset, cap);
}
bool ProjectIndex::cancelCiRun(std::string_view project, std::string_view run_id) const {
  return impl_->cancelCiRun(project, run_id);
}
std::optional<std::string> ProjectIndex::readCiArtifact(std::string_view project, std::string_view run_id,
                                                        std::string_view artifact_name) const {
  return impl_->readCiArtifact(project, run_id, artifact_name);
}
std::optional<std::string> ProjectIndex::readReleaseAsset(std::string_view project, std::string_view tag,
                                                          std::string_view asset_name) const {
  return impl_->readReleaseAsset(project, tag, asset_name);
}

}  // namespace ckgit
