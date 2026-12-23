// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/metadata_store.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

#include "ckgit/mirror.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumRecordBytes = 2048;
constexpr std::size_t kMaximumEventLogBytes = 64 * 1024;
constexpr std::size_t kMaximumEventLineBytes = 256;
constexpr mode_t kPrivateDirectoryMode = 0700;
constexpr mode_t kPrivateFileMode = 0600;

bool isValidEventKind(std::string_view kind) {
  return !kind.empty() && kind.size() <= 48 &&
         std::all_of(kind.begin(), kind.end(), [](unsigned char character) {
           return (character >= 'a' && character <= 'z') || character == '-';
         });
}

int openPrivateDirectory(const std::filesystem::path& path) {
  const int descriptor = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    throw std::runtime_error("could not open metadata state directory");
  }
  struct stat status {};
  if (fstat(descriptor, &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != geteuid() ||
      (status.st_mode & 0077) != 0) {
    close(descriptor);
    throw std::runtime_error("metadata state directory is not private and daemon-owned");
  }
  return descriptor;
}

int ensurePrivateDirectoryAt(int parent, std::string_view name) {
  const std::string directory_name(name);
  if (mkdirat(parent, directory_name.c_str(), kPrivateDirectoryMode) == 0) {
    // The entry in the parent must survive a power cut as surely as the
    // records that are written below it.
    if (fsync(parent) != 0) throw std::runtime_error("could not sync metadata directory");
  } else if (errno != EEXIST) {
    throw std::runtime_error("could not create metadata directory");
  }
  const int descriptor = openat(parent, directory_name.c_str(),
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    throw std::runtime_error("could not open metadata directory");
  }
  struct stat status {};
  if (fstat(descriptor, &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != geteuid() ||
      (status.st_mode & 0077) != 0) {
    close(descriptor);
    throw std::runtime_error("metadata directory is not private and daemon-owned");
  }
  return descriptor;
}

int openPrivateDirectoryAt(int parent, std::string_view name, bool* missing) {
  *missing = false;
  const std::string directory_name(name);
  const int descriptor = openat(parent, directory_name.c_str(),
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    if (errno == ENOENT) {
      *missing = true;
      return -1;
    }
    throw std::runtime_error("could not open metadata directory");
  }
  struct stat status {};
  if (fstat(descriptor, &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != geteuid() ||
      (status.st_mode & 0077) != 0) {
    close(descriptor);
    throw std::runtime_error("metadata directory is not private and daemon-owned");
  }
  return descriptor;
}

void writeAll(int descriptor, std::string_view content) {
  std::size_t offset = 0;
  while (offset < content.size()) {
    const ssize_t written = write(descriptor, content.data() + offset, content.size() - offset);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      throw std::runtime_error("could not write checkout metadata");
    }
    offset += static_cast<std::size_t>(written);
  }
}

std::string readRecordAt(int directory, std::string_view name) {
  const std::string filename(name);
  const int descriptor = openat(directory, filename.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    throw std::runtime_error("could not open checkout metadata record");
  }
  try {
    struct stat status {};
    if (fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != geteuid() ||
        (status.st_mode & 0077) != 0 || status.st_size < 0 ||
        static_cast<std::size_t>(status.st_size) > kMaximumRecordBytes) {
      throw std::runtime_error("checkout metadata record is unsafe");
    }
    std::string content;
    content.resize(static_cast<std::size_t>(status.st_size));
    std::size_t offset = 0;
    while (offset < content.size()) {
      const ssize_t received = read(descriptor, content.data() + offset, content.size() - offset);
      if (received < 0 && errno == EINTR) {
        continue;
      }
      if (received <= 0) {
        throw std::runtime_error("could not read checkout metadata record");
      }
      offset += static_cast<std::size_t>(received);
    }
    close(descriptor);
    return content;
  } catch (...) {
    close(descriptor);
    throw;
  }
}

// The content of a checkout record is damaged. The file itself is ours and
// private, so the record is left out and reported instead of taking the whole
// project page (or every later registration of this client) down with it.
class DamagedRecord : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

CheckoutMetadata parseRecord(std::string_view content, std::string_view project,
                             std::string_view expected_client) {
  std::array<std::string_view, 5> lines{};
  std::size_t start = 0;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::size_t newline = content.find('\n', start);
    if (newline == std::string_view::npos) {
      throw DamagedRecord("checkout metadata record has invalid framing");
    }
    lines[index] = content.substr(start, newline - start);
    start = newline + 1;
  }
  if (start != content.size() || lines[0] != "schema_version=1" ||
      lines[1].rfind("client_id=", 0) != 0 || lines[2].rfind("project=", 0) != 0 ||
      lines[3].rfind("path_hex=", 0) != 0 || lines[4].rfind("last_seen_epoch=", 0) != 0) {
    throw DamagedRecord("checkout metadata record has invalid schema");
  }
  const std::string_view client = lines[1].substr(std::string_view("client_id=").size());
  const std::string_view stored_project = lines[2].substr(std::string_view("project=").size());
  const std::string_view encoded_path = lines[3].substr(std::string_view("path_hex=").size());
  const std::string_view epoch_text = lines[4].substr(std::string_view("last_seen_epoch=").size());
  const auto decoded_path = decodeCheckoutPathToken(encoded_path);
  std::uint64_t epoch = 0;
  const auto [end, parse_error] = std::from_chars(epoch_text.data(), epoch_text.data() + epoch_text.size(), epoch);
  if (!isValidClientId(client) || client != expected_client || stored_project != project ||
      !decoded_path.has_value() || parse_error != std::errc{} || end != epoch_text.data() + epoch_text.size()) {
    throw DamagedRecord("checkout metadata record contains invalid data");
  }
  return CheckoutMetadata{std::string(client), *decoded_path, epoch, std::nullopt};
}

std::uint64_t currentEpochSeconds() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now).count();
  if (seconds < 0) {
    throw std::runtime_error("system clock is before the Unix epoch");
  }
  return static_cast<std::uint64_t>(seconds);
}

void verifyPrivateRegularFile(int descriptor, std::size_t maximum_size, std::string_view description) {
  struct stat status {};
  if (fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != geteuid() ||
      (status.st_mode & 0077) != 0 || status.st_size < 0 ||
      static_cast<std::size_t>(status.st_size) > maximum_size) {
    throw std::runtime_error(std::string(description) + " is unsafe");
  }
}

std::string readPrivateFileAt(int directory, std::string_view filename,
                              std::size_t maximum_size, std::string_view description) {
  const std::string name(filename);
  const int descriptor = openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (descriptor < 0) {
    throw std::runtime_error("could not open " + std::string(description));
  }
  try {
    verifyPrivateRegularFile(descriptor, maximum_size, description);
    struct stat status {};
    if (fstat(descriptor, &status) != 0) {
      throw std::runtime_error("could not inspect " + std::string(description));
    }
    std::string content(static_cast<std::size_t>(status.st_size), '\0');
    std::size_t offset = 0;
    while (offset < content.size()) {
      const ssize_t received = read(descriptor, content.data() + offset, content.size() - offset);
      if (received < 0 && errno == EINTR) {
        continue;
      }
      if (received <= 0) {
        throw std::runtime_error("could not read " + std::string(description));
      }
      offset += static_cast<std::size_t>(received);
    }
    close(descriptor);
    return content;
  } catch (...) {
    close(descriptor);
    throw;
  }
}

class Descriptor {
 public:
  explicit Descriptor(int value) : value_(value) {}
  ~Descriptor() { if (value_ >= 0) close(value_); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  operator int() const { return value_; }
 private:
  int value_;
};

constexpr std::string_view kWorkReportHeader{"schema_version=1\nwork="};

// The work report lives beside the registration instead of inside it: the
// registration's strict record stays readable for every version, and a damaged
// report costs only the report.
std::optional<CheckoutWorkReport> loadWorkReportAt(int project, std::string_view client_id) {
  try {
    const auto content = readRecordAt(project, std::string(client_id) + ".work");
    if (content.rfind(kWorkReportHeader, 0) != 0 || content.back() != '\n') return std::nullopt;
    return decodeCheckoutWork(std::string_view(content).substr(
        kWorkReportHeader.size(), content.size() - kWorkReportHeader.size() - 1));
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void removeWorkReportAt(int project, std::string_view client_id) {
  const auto filename = std::string(client_id) + ".work";
  if (unlinkat(project, filename.c_str(), 0) != 0 && errno != ENOENT) {
    throw std::runtime_error("could not remove the checkout's work report");
  }
}

bool isFullReportedPath(std::string_view path) {
  return path.find('/') != std::string_view::npos || path.find('\\') != std::string_view::npos;
}

std::vector<CheckoutMetadata> loadCheckoutMetadataLocked(int root, std::string_view project_name,
                                                         std::vector<std::string>* damaged = nullptr) {
  bool missing = false;
  const Descriptor checkouts(openPrivateDirectoryAt(root, "checkouts", &missing));
  if (missing) return {};
  const Descriptor project(openPrivateDirectoryAt(checkouts, project_name, &missing));
  if (missing) return {};
  const int scan_descriptor = openat(project, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  DIR* entries = scan_descriptor < 0 ? nullptr : fdopendir(scan_descriptor);
  if (entries == nullptr) {
    if (scan_descriptor >= 0) close(scan_descriptor);
    throw std::runtime_error("could not scan checkout metadata");
  }
  std::vector<CheckoutMetadata> records;
  try {
    while (dirent* entry = readdir(entries)) {
      const std::string_view filename(entry->d_name);
      constexpr std::string_view suffix{".ini"};
      if (filename.size() <= suffix.size() || filename.substr(filename.size() - suffix.size()) != suffix) {
        continue;
      }
      const std::string_view client = filename.substr(0, filename.size() - suffix.size());
      if (!isValidClientId(client)) {
        throw std::runtime_error("checkout metadata filename is invalid");
      }
      try {
        records.push_back(parseRecord(readRecordAt(project, filename), project_name, client));
        records.back().work = loadWorkReportAt(project, client);
      } catch (const DamagedRecord&) {
        if (damaged != nullptr) damaged->emplace_back(client);
      }
    }
    closedir(entries);
  } catch (...) {
    closedir(entries);
    throw;
  }
  std::sort(records.begin(), records.end(), [](const CheckoutMetadata& left, const CheckoutMetadata& right) {
    return left.client_id < right.client_id;
  });
  return records;
}

void atomicReplacePrivateFileAt(int directory, std::string_view filename, std::string_view content,
                                std::string_view description) {
  int temporary = -1;
  std::string temporary_name;
  try {
    for (unsigned int attempt = 0; attempt < 64; ++attempt) {
      temporary_name = ".staging-" + std::to_string(getpid()) + "-" + std::to_string(attempt);
      temporary = openat(directory, temporary_name.c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, kPrivateFileMode);
      if (temporary >= 0) break;
      if (errno != EEXIST) {
        throw std::runtime_error("could not create staging file for " + std::string(description));
      }
    }
    if (temporary < 0) {
      throw std::runtime_error("could not allocate staging file for " + std::string(description));
    }
    writeAll(temporary, content);
    if (fsync(temporary) != 0) {
      throw std::runtime_error("could not sync staging file for " + std::string(description));
    }
    if (close(temporary) != 0) {
      temporary = -1;
      throw std::runtime_error("could not close staging file for " + std::string(description));
    }
    temporary = -1;
    const std::string target(filename);
    if (renameat(directory, temporary_name.c_str(), directory, target.c_str()) != 0 || fsync(directory) != 0) {
      throw std::runtime_error("could not atomically publish " + std::string(description));
    }
  } catch (...) {
    if (temporary >= 0) close(temporary);
    if (!temporary_name.empty()) unlinkat(directory, temporary_name.c_str(), 0);
    throw;
  }
}

void lockMetadata(int descriptor, int operation) {
  while (flock(descriptor, operation) != 0) {
    if (errno != EINTR) throw std::runtime_error("could not lock metadata state");
  }
}

std::vector<std::string> directoryNames(int descriptor) {
  // Opened anew: a duplicate would share the read position, and a second scan
  // of the same directory would then find it empty.
  const int copy = openat(descriptor, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  DIR* directory = copy < 0 ? nullptr : fdopendir(copy);
  if (directory == nullptr) {
    if (copy >= 0) close(copy);
    throw std::runtime_error("could not list metadata directory");
  }
  std::vector<std::string> result;
  errno = 0;
  while (dirent* entry = readdir(directory)) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..") result.emplace_back(name);
    errno = 0;
  }
  const int scan_error = errno;
  closedir(directory);
  if (scan_error != 0) throw std::runtime_error("could not list metadata directory");
  return result;
}

bool sameFile(const struct stat& left, const struct stat& right) {
  return left.st_dev == right.st_dev && left.st_ino == right.st_ino;
}

// Every event log, oldest first. After a crash in the middle of a rotation the
// live log and its new archive can be two names of one file; it is listed once,
// as the archive.
std::vector<std::string> eventLogNames(int events) {
  std::vector<std::string> names;
  struct stat live {};
  const bool has_live = fstatat(events, "events.log", &live, AT_SYMLINK_NOFOLLOW) == 0 && live.st_nlink > 1;
  bool live_is_archived = false;
  for (auto& name : directoryNames(events)) {
    if (name == "events.log" || (name.starts_with("events.") && name.ends_with(".log"))) {
      struct stat status {};
      if (fstatat(events, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0 ||
          !S_ISREG(status.st_mode) || status.st_uid != geteuid() || (status.st_mode & 0077) != 0) {
        throw std::runtime_error("server event archive is unsafe");
      }
      if (has_live && name != "events.log" && sameFile(live, status)) live_is_archived = true;
      names.push_back(std::move(name));
    }
  }
  if (live_is_archived) std::erase(names, "events.log");
  // Fixed-width sequence suffixes sort after the first archive of a month;
  // the live log is always newest, including after a system-clock adjustment.
  const auto key = [](const std::string& name) {
    if (name == "events.log") return std::string("~");
    if (name.size() == std::string_view("events.2026-09.log").size()) {
      return name.substr(0, name.size() - 4) + ".000000.log";
    }
    return name;
  };
  std::sort(names.begin(), names.end(), [&](const auto& a, const auto& b) { return key(a) < key(b); });
  return names;
}

// Ten digits last until the year 2286. A longer number is two records run
// together, not a time.
constexpr std::size_t kMaximumEpochDigits = 10;

std::optional<StateEvent> parseEvent(std::string_view line) {
  if (line.empty() || line.size() > kMaximumEventLineBytes) return std::nullopt;
  std::array<std::string_view, 4> fields{};
  std::size_t start = 0;
  for (std::size_t index = 0; index + 1 < fields.size(); ++index) {
    const auto tab = line.find('\t', start);
    if (tab == std::string_view::npos) return std::nullopt;
    fields[index] = line.substr(start, tab - start);
    start = tab + 1;
  }
  fields[3] = line.substr(start);
  const auto [epoch_text, kind, project, client] = fields;
  std::uint64_t epoch = 0;
  const auto [end, error] = std::from_chars(epoch_text.data(), epoch_text.data() + epoch_text.size(), epoch);
  if (epoch_text.size() > kMaximumEpochDigits || error != std::errc{} ||
      end != epoch_text.data() + epoch_text.size() || !isValidEventKind(kind) || !isValidProjectName(project) ||
      !isValidClientId(client)) {
    return std::nullopt;
  }
  return StateEvent{epoch, std::string(kind), std::string(project), std::string(client)};
}

// Servers up to 1.1 appended the next record straight behind an unfinished
// one. What such a line ends with is a complete record that was confirmed; what
// it begins with never was. A record's time has had ten digits since 2001, so
// the last ten digits before the last three tabs are where the good one starts.
std::optional<StateEvent> recordAtEndOf(std::string_view line) {
  std::size_t tab = line.size();
  for (int count = 0; count < 3; ++count) {
    if (tab == 0) return std::nullopt;
    tab = line.rfind('\t', tab - 1);
    if (tab == std::string_view::npos) return std::nullopt;
  }
  if (tab < kMaximumEpochDigits) return std::nullopt;
  return parseEvent(line.substr(tab - kMaximumEpochDigits));
}

struct EventLogContent {
  std::vector<StateEvent> events;
  std::vector<std::string> damaged;  // complete lines that are not one record
  std::size_t finished_bytes{};      // everything up to the last line's end
};

// Reads what can be read. A damaged line costs that line, never the log.
EventLogContent readEvents(std::string_view content) {
  EventLogContent result;
  while (result.finished_bytes < content.size()) {
    const auto newline = content.find('\n', result.finished_bytes);
    // The rest is an append that never finished and was never confirmed.
    if (newline == std::string_view::npos) break;
    const auto line = content.substr(result.finished_bytes, newline - result.finished_bytes);
    result.finished_bytes = newline + 1;
    auto event = parseEvent(line);
    if (!event.has_value()) {
      result.damaged.emplace_back(line);
      event = recordAtEndOf(line);
    }
    if (event.has_value()) result.events.push_back(std::move(*event));
  }
  return result;
}

std::vector<StateEvent> parseEvents(std::string_view content) { return readEvents(content).events; }

std::string serializeEvent(const StateEvent& event) {
  return std::to_string(event.epoch_seconds) + "\t" + event.kind + "\t" +
      event.project_name + "\t" + event.client_id + "\n";
}

void rotateEvents(int events) {
  const auto now = static_cast<std::time_t>(currentEpochSeconds());
  std::tm date {};
  char month[8]{};
  if (gmtime_r(&now, &date) == nullptr || std::strftime(month, sizeof(month), "%Y-%m", &date) == 0) {
    throw std::runtime_error("could not determine event archive month");
  }
  const std::string prefix = "events." + std::string(month);
  for (unsigned int sequence = 0; sequence < 1000000; ++sequence) {
    std::string suffix;
    if (sequence != 0) {
      suffix = std::to_string(sequence);
      suffix = "." + std::string(6 - suffix.size(), '0') + suffix;
    }
    const std::string archive = prefix + suffix + ".log";
    struct stat existing {};
    if (fstatat(events, archive.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) continue;
    if (errno != ENOENT) throw std::runtime_error("could not inspect server event archive");
    // Every writer holds the exclusive state lock, so the free name stays free
    // and one rename moves the log: there is no moment with two copies or none.
    if (renameat(events, "events.log", events, archive.c_str()) != 0 || fsync(events) != 0) {
      throw std::runtime_error("could not archive server event log");
    }
    return;
  }
  throw std::runtime_error("server event archive sequence exhausted");
}

constexpr std::string_view kEventRepairs = "event-log-repairs.log";
constexpr std::size_t kMaximumRepairBytes = 64 * 1024;

// Keeps what a repair took out of a log: time, log, and the line in hex. The
// file lies in runtime/, which holds no hosted data and is not backed up.
void recordEventRepair(int root, const std::string& log, const std::vector<std::string>& damaged) {
  const Descriptor runtime(ensurePrivateDirectoryAt(root, "runtime"));
  std::string content;
  struct stat status {};
  if (fstatat(runtime, std::string(kEventRepairs).c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) {
    content = readPrivateFileAt(runtime, kEventRepairs, kMaximumRepairBytes, "event log repair record");
  }
  const auto now = std::to_string(currentEpochSeconds());
  for (const auto& line : damaged) {
    content += now + "\t" + log + "\t" + hexEncode(std::string_view(line).substr(0, 2 * kMaximumEventLineBytes)) + "\n";
  }
  while (content.size() > kMaximumRepairBytes) content.erase(0, content.find('\n') + 1);
  atomicReplacePrivateFileAt(runtime, kEventRepairs, content, "event log repair record");
}

// Settles one log so that every line is one record again and the next append
// starts on a line of its own. The caller holds the exclusive state lock.
// Returns the number of damaged lines that were taken apart.
std::size_t repairEventLog(int root, int events, const std::string& name) {
  const auto content = readPrivateFileAt(events, name, kMaximumEventLogBytes, "server event log");
  const auto log = readEvents(content);
  if (log.damaged.empty() && log.finished_bytes == content.size()) return 0;
  std::string repaired;
  for (const auto& event : log.events) repaired += serializeEvent(event);
  if (!log.damaged.empty()) recordEventRepair(root, name, log.damaged);
  atomicReplacePrivateFileAt(events, name, repaired, "server event log");
  return log.damaged.size();
}

// A rotation of an older version that stopped halfway left the full log under
// both names. The archive is the name that stays.
void finishEventRotation(int events) {
  struct stat live {};
  if (fstatat(events, "events.log", &live, AT_SYMLINK_NOFOLLOW) != 0 || live.st_nlink < 2) return;
  for (const auto& name : directoryNames(events)) {
    struct stat status {};
    if (name == "events.log" || !name.starts_with("events.") || !name.ends_with(".log") ||
        fstatat(events, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(live, status)) {
      continue;
    }
    if (unlinkat(events, "events.log", 0) != 0 || fsync(events) != 0) {
      throw std::runtime_error("could not finish server event rotation");
    }
    return;
  }
}

// Files a crashed writer left in a directory whose writers all hold the
// exclusive state lock, which the caller has now: nobody will finish them.
void removeStagingFiles(int directory) {
  for (const auto& name : directoryNames(directory)) {
    if (name.starts_with(".staging-")) unlinkat(directory, name.c_str(), 0);
  }
}

void removeEntryAt(int parent, const std::string& name, bool dry_run, unsigned depth = 0) {
  struct stat status {};
  if (fstatat(parent, name.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno == ENOENT) return;
    throw std::runtime_error("could not inspect project metadata for removal");
  }
  if (S_ISDIR(status.st_mode)) {
    if (depth > 64) throw std::runtime_error("project metadata exceeds maximum directory depth");
    bool missing = false;
    const Descriptor directory(openPrivateDirectoryAt(parent, name, &missing));
    if (missing) return;
    for (const auto& child : directoryNames(directory)) removeEntryAt(directory, child, dry_run, depth + 1);
    if (!dry_run && unlinkat(parent, name.c_str(), AT_REMOVEDIR) != 0) {
      throw std::runtime_error("could not remove project metadata directory");
    }
  } else if (!dry_run && unlinkat(parent, name.c_str(), 0) != 0) {
    // Symlinks themselves are unlinked; their destinations are never opened.
    throw std::runtime_error("could not remove project metadata entry");
  }
}

}  // namespace

std::filesystem::path validatedMetadataRoot(const std::filesystem::path& requested_root) {
  if (requested_root.empty()) {
    throw std::invalid_argument("metadata state root is required");
  }
  const int descriptor = openPrivateDirectory(requested_root);
  close(descriptor);
  return requested_root;
}

bool forgetCheckout(const std::filesystem::path& state_root, std::string_view project_name,
                    std::string_view client_id) {
  if (!isValidProjectName(project_name) || !isValidClientId(client_id))
    throw std::invalid_argument("invalid checkout identity");
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_EX);
  bool missing = false;
  const Descriptor checkouts(openPrivateDirectoryAt(root, "checkouts", &missing));
  if (missing) return false;
  const Descriptor project(openPrivateDirectoryAt(checkouts, project_name, &missing));
  if (missing) return false;
  const auto filename = std::string(client_id) + ".ini";
  struct stat status {};
  if (fstatat(project, filename.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno == ENOENT) return false;
    throw std::runtime_error("could not inspect checkout report");
  }
  if (!S_ISREG(status.st_mode) || status.st_uid != geteuid() || (status.st_mode & 0077) != 0)
    throw std::runtime_error("checkout report is not a private regular file owned by this user");
  removeWorkReportAt(project, client_id);
  if (unlinkat(project, filename.c_str(), 0) != 0 || fsync(project) != 0)
    throw std::runtime_error("could not remove checkout report");
  // Leave an empty metadata directory in place: another client may register
  // here immediately, and the lifecycle sweep owns project-level removal.
  return true;
}

bool registerCheckout(const std::filesystem::path& state_root, std::string_view project_name,
                      std::string_view client_id, std::string_view encoded_path, bool replace,
                      const std::optional<CheckoutWorkReport>& work) {
  if (!isValidProjectName(project_name) || !isValidClientId(client_id) ||
      !isValidCheckoutPathToken(encoded_path)) {
    throw std::invalid_argument("invalid checkout metadata");
  }
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_EX);
  std::string stored_path(encoded_path);
  const auto requested = decodeCheckoutPathToken(encoded_path);
  bool changed = true;
  for (const auto& existing : loadCheckoutMetadataLocked(root, project_name)) {
    if (existing.client_id != client_id || !requested.has_value()) {
      continue;
    }
    if (sameReportedCheckout(existing.reported_path, *requested)) {
      changed = false;
    } else if (!replace) {
      throw CheckoutConflict("this host already registered a different checkout for " +
                             std::string(project_name));
    }
    // A name-only report of the same folder must not erase a full path the
    // host reported earlier (POSIX or Windows); the more specific form is kept.
    if (!replace && !isFullReportedPath(*requested) && isFullReportedPath(existing.reported_path)) {
      stored_path = encodeCheckoutPath(existing.reported_path);
    }
  }
  const Descriptor checkouts(ensurePrivateDirectoryAt(root, "checkouts"));
  const Descriptor project(ensurePrivateDirectoryAt(checkouts, project_name));
  const std::string client_filename = std::string(client_id) + ".ini";
  const std::string record = "schema_version=1\nclient_id=" + std::string(client_id) + "\nproject=" +
      std::string(project_name) + "\npath_hex=" + stored_path + "\nlast_seen_epoch=" +
      std::to_string(currentEpochSeconds()) + "\n";
  if (!work.has_value()) removeWorkReportAt(project, client_id);
  atomicReplacePrivateFileAt(project, client_filename, record, "checkout metadata");
  if (work.has_value()) {
    atomicReplacePrivateFileAt(project, std::string(client_id) + ".work",
                               std::string(kWorkReportHeader) + encodeCheckoutWork(*work) + "\n",
                               "checkout work report");
  }
  return changed;
}

std::vector<CheckoutMetadata> loadCheckoutMetadata(const std::filesystem::path& state_root,
                                                    std::string_view project_name) {
  if (!isValidProjectName(project_name)) {
    throw std::invalid_argument("invalid project name for checkout metadata");
  }
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_SH);
  return loadCheckoutMetadataLocked(root, project_name);
}

std::vector<RegisteredCheckout> loadClientCheckouts(const std::filesystem::path& state_root,
                                                    std::string_view client_id) {
  if (!isValidClientId(client_id)) {
    throw std::invalid_argument("invalid client for checkout metadata");
  }
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_SH);
  bool missing = false;
  const Descriptor checkouts(openPrivateDirectoryAt(root, "checkouts", &missing));
  if (missing) return {};
  auto projects = directoryNames(checkouts);
  for (const auto& name : projects) {
    if (!isValidProjectName(name)) {
      throw std::runtime_error("checkout metadata directory name is invalid");
    }
  }
  std::sort(projects.begin(), projects.end());
  std::vector<RegisteredCheckout> records;
  for (const auto& project : projects) {
    for (const auto& checkout : loadCheckoutMetadataLocked(root, project)) {
      if (checkout.client_id == client_id) {
        records.push_back(RegisteredCheckout{project, checkout.reported_path, checkout.last_seen_epoch_seconds,
                                             checkout.work});
      }
    }
  }
  return records;
}

void appendStateEvent(const std::filesystem::path& state_root, std::string_view kind,
                      std::string_view project_name, std::string_view client_id) {
  if (!isValidEventKind(kind) || !isValidProjectName(project_name) || !isValidClientId(client_id)) {
    throw std::invalid_argument("invalid server event");
  }
  const std::string record = serializeEvent({currentEpochSeconds(), std::string(kind),
                                             std::string(project_name), std::string(client_id)});
  if (record.size() > kMaximumEventLineBytes) {
    throw std::invalid_argument("server event is too large");
  }
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_EX);
  const Descriptor events(ensurePrivateDirectoryAt(root, "events"));
  finishEventRotation(events);
  struct stat status {};
  if (fstatat(events, "events.log", &status, AT_SYMLINK_NOFOLLOW) == 0) {
    repairEventLog(root, events, "events.log");
    if (fstatat(events, "events.log", &status, AT_SYMLINK_NOFOLLOW) != 0) {
      throw std::runtime_error("could not inspect server event log");
    }
    if (static_cast<std::size_t>(status.st_size) + record.size() > kMaximumEventLogBytes) rotateEvents(events);
  } else if (errno != ENOENT) {
    throw std::runtime_error("could not inspect server event log");
  }
  const Descriptor log(openat(events, "events.log", O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                              kPrivateFileMode));
  if (log < 0) throw std::runtime_error("could not open server event log");
  verifyPrivateRegularFile(log, kMaximumEventLogBytes, "server event log");
  // The lock makes this the only writer, so the end stays where it is.
  if (fstat(log, &status) != 0 || lseek(log, status.st_size, SEEK_SET) != status.st_size) {
    throw std::runtime_error("could not inspect server event log");
  }
  try {
    writeAll(log, record);
    if (fsync(log) != 0 || fsync(events) != 0) throw std::runtime_error("could not sync server event log");
  } catch (...) {
    // All or nothing: the caller is told that the event was not recorded, so
    // no part of it may stay. Should even this fail, the next append cuts the
    // unfinished line off before it writes.
    if (ftruncate(log, status.st_size) == 0) fsync(log);
    throw;
  }
}

std::vector<StateEvent> loadProjectEvents(const std::filesystem::path& state_root,
                                          std::string_view project_name, std::size_t maximum) {
  if (!isValidProjectName(project_name) || maximum > 128) {
    throw std::invalid_argument("invalid project event request");
  }
  if (maximum == 0) return {};
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_SH);
  bool missing = false;
  const Descriptor events(openPrivateDirectoryAt(root, "events", &missing));
  if (missing) return {};
  auto names = eventLogNames(events);
  if (names.size() > 2) names.erase(names.begin(), names.end() - 2);
  std::vector<StateEvent> result;
  for (const auto& name : names) {
    for (auto& event : parseEvents(readPrivateFileAt(events, name, kMaximumEventLogBytes, "server event log"))) {
      if (event.project_name == project_name) result.push_back(std::move(event));
    }
  }
  if (result.size() > maximum) result.erase(result.begin(), result.end() - static_cast<std::ptrdiff_t>(maximum));
  return result;
}

std::vector<std::string> listProjectMetadataNames(const std::filesystem::path& state_root) {
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_SH);
  std::set<std::string> names;
  for (const auto directory_name : {"checkouts", "projects"}) {
    bool missing = false;
    const Descriptor directory(openPrivateDirectoryAt(root, directory_name, &missing));
    if (missing) continue;
    for (const auto& name : directoryNames(directory)) {
      if (!isValidProjectName(name)) throw std::runtime_error("project metadata directory name is invalid");
      names.insert(name);
    }
  }
  bool missing = false;
  const Descriptor events(openPrivateDirectoryAt(root, "events", &missing));
  if (!missing) {
    for (const auto& name : eventLogNames(events)) {
      for (const auto& event : parseEvents(readPrivateFileAt(events, name, kMaximumEventLogBytes, "server event log"))) {
        names.insert(event.project_name);
      }
    }
  }
  return {names.begin(), names.end()};
}

void removeProjectMetadata(const std::filesystem::path& state_root,
                           std::string_view project_name, bool dry_run) {
  if (!isValidProjectName(project_name)) throw std::invalid_argument("invalid project name for metadata removal");
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, dry_run ? LOCK_SH : LOCK_EX);
  bool missing = false;
  const Descriptor events(openPrivateDirectoryAt(root, "events", &missing));
  std::vector<std::string> replacements;
  if (!missing) {
    if (!dry_run) {
      finishEventRotation(events);
      // Settled first, so that rewriting a log below drops this project's
      // events and nothing that a repair would have kept a record of.
      for (const auto& name : eventLogNames(events)) repairEventLog(root, events, name);
    }
    // Validate every archive before making any destructive change.
    for (const auto& name : eventLogNames(events)) {
      const auto content = readPrivateFileAt(events, name, kMaximumEventLogBytes, "server event log");
      bool found = false;
      for (const auto& event : parseEvents(content)) {
        if (event.project_name == project_name) found = true;
      }
      if (found) replacements.push_back(name);
    }
  }
  for (const auto directory_name : {"checkouts", "projects"}) {
    bool absent = false;
    const Descriptor directory(openPrivateDirectoryAt(root, directory_name, &absent));
    if (absent) continue;
    removeEntryAt(directory, std::string(project_name), true);
  }
  if (dry_run) return;
  // Before the metadata: if this stops halfway, the next sweep still finds the
  // project by its metadata and completes the removal.
  removeMirrorKey(root, project_name);
  for (const auto directory_name : {"checkouts", "projects"}) {
    bool absent = false;
    const Descriptor directory(openPrivateDirectoryAt(root, directory_name, &absent));
    if (absent) continue;
    removeEntryAt(directory, std::string(project_name), false);
    if (fsync(directory) != 0) throw std::runtime_error("could not sync removed project metadata");
  }
  for (const auto& name : replacements) {
    std::string retained;
    for (const auto& event : parseEvents(readPrivateFileAt(events, name, kMaximumEventLogBytes, "server event log"))) {
      if (event.project_name != project_name) retained += serializeEvent(event);
    }
    // Atomically stage and rename so a crash mid-scrub never leaves a
    // half-truncated event log behind.
    atomicReplacePrivateFileAt(events, name, retained, "server event log");
  }
  if (events >= 0 && fsync(events) != 0) throw std::runtime_error("could not sync project event cleanup");
  if (fsync(root) != 0) throw std::runtime_error("could not sync project metadata cleanup");
}

std::size_t repairStateMetadata(const std::filesystem::path& state_root) {
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_EX);
  bool missing = false;
  std::size_t damaged = 0;
  const Descriptor events(openPrivateDirectoryAt(root, "events", &missing));
  if (!missing) {
    removeStagingFiles(events);
    finishEventRotation(events);
    for (const auto& name : eventLogNames(events)) damaged += repairEventLog(root, events, name);
  }
  const Descriptor checkouts(openPrivateDirectoryAt(root, "checkouts", &missing));
  if (!missing) {
    for (const auto& name : directoryNames(checkouts)) {
      if (!isValidProjectName(name)) continue;
      bool gone = false;
      const Descriptor project(openPrivateDirectoryAt(checkouts, name, &gone));
      if (!gone) removeStagingFiles(project);
    }
  }
  return damaged;
}

MetadataDamage inspectStateMetadata(const std::filesystem::path& state_root) {
  const Descriptor root(openPrivateDirectory(validatedMetadataRoot(state_root)));
  lockMetadata(root, LOCK_SH);
  MetadataDamage result;
  bool missing = false;
  const Descriptor events(openPrivateDirectoryAt(root, "events", &missing));
  if (!missing) {
    for (const auto& name : eventLogNames(events)) {
      const auto lines = readEvents(readPrivateFileAt(events, name, kMaximumEventLogBytes, "server event log")).damaged;
      if (!lines.empty()) result.event_logs.emplace_back(name, lines.size());
    }
  }
  const Descriptor runtime(openPrivateDirectoryAt(root, "runtime", &missing));
  struct stat status {};
  if (!missing && fstatat(runtime, std::string(kEventRepairs).c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) {
    const auto content = readPrivateFileAt(runtime, kEventRepairs, kMaximumRepairBytes, "event log repair record");
    result.repaired_event_lines = static_cast<std::size_t>(std::count(content.begin(), content.end(), '\n'));
  }
  const Descriptor checkouts(openPrivateDirectoryAt(root, "checkouts", &missing));
  if (!missing) {
    for (const auto& name : directoryNames(checkouts)) {
      if (!isValidProjectName(name)) continue;
      std::vector<std::string> damaged;
      static_cast<void>(loadCheckoutMetadataLocked(root, name, &damaged));
      for (const auto& client : damaged) result.checkout_records.push_back(name + "/" + client);
    }
  }
  std::sort(result.checkout_records.begin(), result.checkout_records.end());
  return result;
}

}  // namespace ckgit
