// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/recovery.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ckgit/durable_file.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_settings.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t kManifestLimit = 64 * 1024 * 1024;
constexpr std::size_t kEntryLimit = 1000000;
// For one Git command. The first copy of a repository of tens of gigabytes on
// a small computer takes hours.
constexpr std::chrono::hours kRecoveryTimeout{12};
constexpr std::string_view kManifestHeader = "CKGIT-BACKUP ";
constexpr std::string_view kManifestHash = "\nHASH SHA256\n";
// In the "server" directory of a backup: one name per line.
constexpr char kCredentialNames[] = "credentials-left-out.txt";

// What belongs to this machine and not to the hosted data: the status of the
// running services, queued work for other machines, and the credentials for
// it, which must not travel with a backup.
bool isMachineState(const fs::path& name) { return name == "runtime" || name == "outbox" || name == "secrets"; }

// The names, never the content, of what is in `secrets`.
std::string credentialNames(const fs::path& state) {
  std::set<std::string> names;
  std::error_code missing;
  for (const auto& entry : fs::directory_iterator(state / "secrets", missing)) {
    const auto name = entry.path().filename().string();
    const bool printable = std::all_of(name.begin(), name.end(), [](unsigned char c) { return c >= 0x20 && c != 0x7f; });
    if (printable && !name.starts_with('.')) names.insert(name);
  }
  std::string result;
  for (const auto& name : names) result += name + "\n";
  return result;
}

class DirectoryLock {
 public:
  // An `inherited` lock is also held by the programs this one starts, and so
  // for as long as any of them still works in the directory.
  explicit DirectoryLock(const fs::path& path, bool inherited = false) {
    fd_ = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | (inherited ? 0 : O_CLOEXEC));
    if (fd_ < 0) throw std::runtime_error("could not open recovery lifecycle lock: " + path.string());
    while (flock(fd_, LOCK_EX) != 0) {
      if (errno == EINTR) continue;
      close(fd_);
      throw std::runtime_error("could not acquire recovery lifecycle lock");
    }
  }
  ~DirectoryLock() { close(fd_); }
  // Nothing when somebody holds it, or the directory is gone.
  static std::unique_ptr<DirectoryLock> ifFree(const fs::path& path) {
    const int descriptor = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor < 0) return nullptr;
    std::unique_ptr<DirectoryLock> lock(new DirectoryLock(descriptor));
    return flock(descriptor, LOCK_EX | LOCK_NB) == 0 ? std::move(lock) : nullptr;
  }
  DirectoryLock(const DirectoryLock&) = delete;
  DirectoryLock& operator=(const DirectoryLock&) = delete;
 private:
  explicit DirectoryLock(int descriptor) : fd_(descriptor) {}
  int fd_{-1};
};

class PrivateMask {
 public:
  PrivateMask() : previous_(umask(0077)) {}
  ~PrivateMask() { umask(previous_); }
 private:
  mode_t previous_;
};

bool entryExists(const fs::path& path) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  if (error == std::errc::no_such_file_or_directory) return false;
  if (error) throw std::runtime_error("cannot inspect " + path.string() + ": " + error.message());
  return status.type() != fs::file_type::not_found;
}

fs::path directory(const fs::path& path) {
  if (!fs::is_directory(fs::symlink_status(path))) {
    throw std::runtime_error("expected an existing non-symlink directory: " + path.string());
  }
  return fs::canonical(path);
}

bool below(const fs::path& child, const fs::path& parent) {
  auto current = child.begin();
  for (const auto& part : parent) {
    if (current == child.end() || *current != part) return false;
    ++current;
  }
  return true;
}

RecoveryPaths validatedPaths(const RecoveryPaths& paths) {
  RecoveryPaths result{validatedRepositoryRoot(paths.repo_root), fs::canonical(validatedMetadataRoot(paths.state_root)), paths.hook_directory};
  if (fs::equivalent(result.repo_root, result.state_root) ||
      below(result.repo_root, result.state_root) || below(result.state_root, result.repo_root)) {
    throw std::runtime_error("repository and metadata roots must be separate, non-overlapping directories");
  }
  if (result.hook_directory.has_value()) {
    result.hook_directory = directory(*result.hook_directory);
    const auto hook = *result.hook_directory / "post-receive";
    if (!fs::is_regular_file(fs::symlink_status(hook)) || access(hook.c_str(), X_OK) != 0) {
      throw std::runtime_error("target hook directory must contain an executable non-symlink post-receive hook");
    }
  }
  return result;
}

constexpr std::string_view kStagePrefix = ".ckgit-recovery-";
// What a failed installation leaves on purpose; nobody but the administrator
// removes it.
constexpr std::string_view kRetainedPrefix = ".ckgit-retained-";

bool isRecoveryData(const fs::path& name) {
  return name.string().starts_with(kStagePrefix) || name.string().starts_with(kRetainedPrefix);
}

// In the stage of a restore, from its first moment: which backup is restored.
// As long as it is there, the restore is to be repeated.
constexpr char kRestoreMark[] = "restoring.txt";

// Everything else goes before the mark: a removal that is interrupted, or that
// fails, must not make a restore look complete.
void removeStage(const fs::path& stage, bool keep_mark = false) {
  std::vector<fs::path> entries;
  for (const auto& entry : fs::directory_iterator(stage)) {
    if (entry.path().filename() != kRestoreMark) entries.push_back(entry.path());
  }
  for (const auto& path : entries) fs::remove_all(path);
  if (keep_mark) return;
  fs::remove(stage / kRestoreMark);
  fs::remove(stage);
}

class Stage {
 public:
  explicit Stage(const fs::path& parent) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned sequence = 0; sequence < 1000; ++sequence) {
      path_ = parent / (std::string(kStagePrefix) + std::to_string(getpid()) + "-" + std::to_string(stamp) + "-" + std::to_string(sequence));
      if (mkdir(path_.c_str(), 0700) == 0) {
        lock_ = std::make_unique<DirectoryLock>(path_, true);  // see removeAbandonedRecoveryStages()
        return;
      }
      if (errno != EEXIST) break;
    }
    throw std::runtime_error("could not create a private directory in " + parent.string() + ": " + std::strerror(errno));
  }
  ~Stage() {
    if (keep_) return;
    try {
      removeStage(path_, keep_mark_);
    } catch (const std::exception&) {
      // removeAbandonedRecoveryStages() tries again.
    }
  }
  Stage(const Stage&) = delete;
  Stage& operator=(const Stage&) = delete;
  const fs::path& path() const { return path_; }
  // Whether its mark stays when everything else is removed.
  void keepMark(bool keep) { keep_mark_ = keep; }
  // It was moved to its destination.
  void published() { keep_ = true; }
  // Leaves it for the administrator.
  void retain() {
    keep_ = true;
    const auto name = path_.parent_path() / (std::string(kRetainedPrefix) + path_.filename().string().substr(kStagePrefix.size()));
    std::error_code error;
    fs::rename(path_, name, error);
    if (!error) path_ = name;
  }
 private:
  fs::path path_;
  std::unique_ptr<DirectoryLock> lock_;
  bool keep_{false};
  bool keep_mark_{false};
};

std::string readFile(const fs::path& path, std::size_t maximum = kManifestLimit) {
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  struct stat status {};
  if (fd < 0 || fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
      static_cast<std::uintmax_t>(status.st_size) > maximum) {
    if (fd >= 0) close(fd);
    throw std::runtime_error("file is unsafe, missing, or too large: " + path.string());
  }
  std::string result;
  std::array<char,65536> buffer{};
  while (true) {
    const auto count = read(fd, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || (count > 0 && result.size() + static_cast<std::size_t>(count) > maximum)) {
      close(fd);
      throw std::runtime_error("could not read bounded recovery file: " + path.string());
    }
    if (count == 0) break;
    result.append(buffer.data(), static_cast<std::size_t>(count));
  }
  close(fd);
  return result;
}

void writeFile(const fs::path& path, const std::string& content) {
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) throw std::runtime_error("could not create " + path.string());
  std::size_t offset = 0;
  while (offset < content.size()) {
    const auto written = write(fd, content.data() + offset, content.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) { close(fd); throw std::runtime_error("could not write " + path.string()); }
    offset += static_cast<std::size_t>(written);
  }
  const int synced = fsync(fd);
  close(fd);
  if (synced != 0) throw std::runtime_error("could not sync " + path.string());
}

void setModeOrThrow(const fs::path& path, mode_t mode) {
  if (chmod(path.c_str(), mode) != 0) {
    throw std::runtime_error("could not set permissions on " + path.string() + ": " + std::strerror(errno));
  }
}

std::vector<fs::path> treeEntries(const fs::path& root) {
  directory(root);
  std::vector<fs::path> result;
  for (auto iterator = fs::recursive_directory_iterator(root);
       iterator != fs::recursive_directory_iterator(); ++iterator) {
    const auto status = iterator->symlink_status();
    if ((!fs::is_regular_file(status) && !fs::is_directory(status)) || iterator->path().string().size() > 8192) {
      throw std::runtime_error("recovery rejects symlinks and special files: " + iterator->path().string());
    }
    result.push_back(iterator->path().lexically_relative(root));
    if (result.size() > kEntryLimit) throw std::runtime_error("recovery file count exceeds its safety limit");
  }
  std::sort(result.begin(), result.end());
  return result;
}

void requirePrivate(const fs::path& path, const struct stat& status) {
  if (status.st_uid != geteuid() || (status.st_mode & 0077) != 0) {
    throw std::runtime_error("private recovery data must be owned by this user with no group or other access: " + path.string());
  }
}

void requirePrivateTree(const fs::path& root) {
  auto entries = treeEntries(root);
  entries.emplace_back();
  for (const auto& relative : entries) {
    struct stat status {};
    const auto path = relative.empty() ? root : root / relative;
    if (lstat(path.c_str(), &status) != 0) throw std::runtime_error("cannot inspect " + path.string());
    requirePrivate(path, status);
  }
}

void privateDirectory(const fs::path& path) {
  if (mkdir(path.c_str(), 0700) != 0) {
    throw std::runtime_error("could not create " + path.string() + ": " + std::strerror(errno));
  }
  setModeOrThrow(path, 0700);
}

void copyTree(const fs::path& source, const fs::path& destination) {
  const auto entries = treeEntries(source);
  privateDirectory(destination);
  for (const auto& relative : entries) {
    const auto from = source / relative, to = destination / relative;
    if (fs::is_directory(fs::symlink_status(from))) privateDirectory(to);
    else copyRegularFile(from, to, 0600, true);
  }
}

std::string git(const fs::path& repository, const std::vector<std::string>& arguments) {
  std::vector<std::string> command{"git", "--no-replace-objects", "--no-optional-locks", "-C", repository.string(),
      "-c", "core.hooksPath=/dev/null", "-c", "maintenance.auto=false", "-c", "gc.auto=0"};
  command.insert(command.end(), arguments.begin(), arguments.end());
  const auto result = runProcess(command, kRecoveryTimeout, 16 * 1024 * 1024);
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
    throw std::runtime_error("Git recovery validation failed for " + repository.string() + ": " + result.output.substr(0, 4096));
  }
  auto output = result.output;
  while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
  return output;
}

std::string safeConfig(std::string_view format) {
  if (format != "sha1" && format != "sha256") throw std::runtime_error("unsupported Git object format");
  return std::string("[core]\n\trepositoryformatversion = ") + (format == "sha256" ? "1" : "0") +
      "\n\tfilemode = true\n\tbare = true\n" + (format == "sha256" ? "[extensions]\n\tobjectFormat = sha256\n" : "") +
      "[receive]\n\tdenyDeletes = true\n\tdenyNonFastForwards = true\n\tadvertisePushOptions = false\n";
}

// Makes a verified copy a hosted repository again.
void configureHosted(const fs::path& repository, const std::optional<fs::path>& hooks) {
  const auto format = git(repository, {"rev-parse", "--show-object-format"});
  fs::remove(repository / "config");
  writeFile(repository / "config", safeConfig(format));
  if (hooks.has_value()) git(repository, {"config", "core.hooksPath", hooks->string()});
  applyRepositorySettings(repository);
}

// Every ref of a repository and its HEAD at one moment.
struct RefSnapshot {
  std::string head;                             // the content of HEAD
  std::map<std::string, std::string> objects;   // ref -> object
  std::map<std::string, std::string> symbolic;  // ref -> ref it stands for
  bool operator==(const RefSnapshot&) const = default;

  // The objects that everything in the repository hangs on.
  std::set<std::string> tips() const {
    std::set<std::string> result;
    for (const auto& [name, object] : objects) result.insert(object);
    // A detached HEAD can be the only thing that holds its commit.
    if (!head.starts_with("ref: ")) result.insert(head.substr(0, head.find('\n')));
    return result;
  }
};

RefSnapshot readRefs(const fs::path& repository) {
  RefSnapshot snapshot;
  snapshot.head = readFile(repository / "HEAD", 4096);
  while (!snapshot.head.empty() && std::isspace(static_cast<unsigned char>(snapshot.head.back())) != 0) snapshot.head.pop_back();
  snapshot.head += '\n';
  if (!snapshot.head.starts_with("ref: refs/") && !isValidObjectId(std::string_view(snapshot.head).substr(0, snapshot.head.size() - 1))) {
    throw std::runtime_error("the HEAD of " + repository.string() + " is neither a branch nor a commit");
  }
  std::istringstream lines(git(repository, {"for-each-ref", "--format=%(refname) %(objectname) %(symref)"}));
  for (std::string line; std::getline(lines, line);) {
    std::istringstream fields(line);
    std::string name, object, target;
    fields >> name >> object >> target;
    // Git leaves a ref out that it cannot read and says so on a line of its
    // own. A copy without that ref would not be a copy.
    if (!name.starts_with("refs/") || !isValidObjectId(object)) {
      throw std::runtime_error("Git cannot read every ref of " + repository.string() + ": " + line.substr(0, 1024));
    }
    if (target.empty()) snapshot.objects.emplace(name, object);
    else snapshot.symbolic.emplace(name, target);
  }
  return snapshot;
}

// Git reads refs one after the other. Two equal readings in a row mean that
// nothing moved while they were read. A repository that is pushed to all the
// time never gets there; every single value is then still one the ref had, and
// all of them are kept by the repository.
RefSnapshot snapshotRefs(const fs::path& repository) {
  auto snapshot = readRefs(repository);
  for (int attempt = 0; attempt < 5; ++attempt) {
    auto again = readRefs(repository);
    if (again == snapshot) break;
    snapshot = std::move(again);
  }
  return snapshot;
}

void requireBare(const fs::path& repository) {
  if (git(repository, {"rev-parse", "--is-bare-repository"}) != "true") {
    throw std::runtime_error("hosted repository must be bare: " + repository.string());
  }
}

// A list of lines handed to Git through a file, which has no length limit.
class GitInput {
 public:
  explicit GitInput(const fs::path& directory)
      : path_(directory / (".git-input-" + std::to_string(getpid()) + "-" + std::to_string(++sequence_))) {}
  ~GitInput() { unlink(path_.c_str()); }
  GitInput(const GitInput&) = delete;
  GitInput& operator=(const GitInput&) = delete;
  std::string run(const fs::path& repository, const std::vector<std::string>& arguments, const std::string& content) {
    unlink(path_.c_str());
    writeFile(path_, content);
    ProcessOptions options;
    options.timeout = kRecoveryTimeout;
    options.output_limit = 64 * 1024 * 1024;
    options.input_file = path_;
    // One thread and little memory: this runs beside a server on a small
    // computer. Finished deltas are taken over from the source as they are.
    std::vector<std::string> command{"git", "--no-replace-objects", "--no-optional-locks", "-C", repository.string(),
                                     "-c", "core.hooksPath=/dev/null", "-c", "pack.threads=1",
                                     "-c", "pack.windowMemory=128m", "-c", "pack.deltaCacheSize=64m",
                                     "-c", "pack.writeReverseIndex=false"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto result = runProcess(command, options);
    if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
      throw std::runtime_error("Git could not copy " + repository.string() + ": " + result.output.substr(0, 4096));
    }
    return result.output;
  }

 private:
  static inline std::atomic<unsigned long> sequence_{0};
  fs::path path_;
};

std::string lines(const std::set<std::string>& items, std::string_view prefix = {}) {
  std::string text;
  for (const auto& item : items) text += std::string(prefix) + item + "\n";
  return text;
}

// Brings everything `wanted` hangs on into `destination`, which already holds
// everything `held` hangs on, and checks what was brought: the hash of every
// new object, and that nothing is missing between the new tips and the old.
void copyObjects(const fs::path& source, const fs::path& destination, const std::set<std::string>& wanted,
                 const std::set<std::string>& held, const fs::path& scratch) {
  std::set<std::string> missing;
  std::set_difference(wanted.begin(), wanted.end(), held.begin(), held.end(), std::inserter(missing, missing.end()));
  if (missing.empty()) return;
  GitInput input(scratch);
  // An object that only the earlier copy still has cannot be named to the
  // source.
  std::set<std::string> common;
  std::istringstream known(input.run(source, {"cat-file", "--batch-check=%(objectname) %(objecttype)"}, lines(held)));
  for (std::string line; std::getline(known, line);) {
    if (!line.ends_with(" missing")) common.insert(line.substr(0, line.find(' ')));
  }
  const auto packs = destination / "objects" / "pack";
  const auto pack = input.run(source, {"pack-objects", "--revs", "--window=0", "--delta-base-offset", "--non-empty", "-q",
                                       (packs / "pack").string()},
                              lines(missing) + lines(common, "^"));
  const auto id = pack.substr(0, pack.find('\n'));
  if (!id.empty()) {
    if (!isValidObjectId(id)) throw std::runtime_error("unexpected answer from git pack-objects: " + pack.substr(0, 1024));
    for (const char* suffix : {".pack", ".idx"}) setModeOrThrow(packs / ("pack-" + id + suffix), 0600);
    git(destination, {"verify-pack", (packs / ("pack-" + id + ".idx")).string()});
  }
  input.run(destination, {"rev-list", "--objects", "--quiet", "--stdin"}, lines(missing) + lines(common, "^"));
}

void writeRefs(const fs::path& repository, const RefSnapshot& snapshot, const fs::path& scratch) {
  fs::remove_all(repository / "refs");
  fs::remove(repository / "packed-refs");
  fs::remove(repository / "HEAD");
  for (const char* name : {"refs", "refs/heads", "refs/tags"}) privateDirectory(repository / name);
  writeFile(repository / "HEAD", snapshot.head);
  std::string commands;
  for (const auto& [name, object] : snapshot.objects) commands += "create " + name + " " + object + "\n";
  if (!commands.empty()) {
    GitInput(scratch).run(repository, {"update-ref", "--stdin"}, commands);
    git(repository, {"pack-refs", "--all"});
  }
  for (const auto& [name, target] : snapshot.symbolic) git(repository, {"symbolic-ref", name, target});
  if (readRefs(repository) != snapshot) throw std::runtime_error("the copied refs of " + repository.string() + " differ from the original");
}

void fsckRepository(const fs::path& repository, bool allow_legacy_fsck) {
  requireBare(repository);
  if (!allow_legacy_fsck) {
    git(repository, {"fsck", "--full", "--strict", "--no-reflogs"});
    return;
  }
  // Flaws in how old or foreign programs wrote a commit, a tag or a tree, and
  // in the content of special files. A damaged or missing object is none of
  // them and stays an error.
  std::vector<std::string> tolerated{
      "zeroPaddedFilemode", "badTimezone", "missingSpaceBeforeDate", "badName", "badEmail", "duplicateEntries",
      "badDate", "badDateOverflow", "zeroPaddedDate", "missingEmail", "missingNameBeforeEmail",
      "missingSpaceBeforeEmail", "multipleAuthors", "treeNotSorted"};
  // Git refuses a name that it does not know.
  if (gitVersionAtLeast(2, 25)) {
    tolerated.insert(tolerated.end(), {"gitmodulesBlob", "gitmodulesParse", "gitmodulesName", "gitmodulesSymlink",
                                       "gitmodulesUrl", "gitmodulesPath", "gitmodulesUpdate", "gitmodulesLarge"});
  }
  std::vector<std::string> arguments;
  for (const auto& name : tolerated) arguments.insert(arguments.end(), {"-c", "fsck." + name + "=warn"});
  arguments.insert(arguments.end(), {"fsck", "--full", "--no-reflogs"});
  git(repository, arguments);
}

// Gives a file of an earlier backup a second name in this one, or copies it
// where the filesystem has no hard links. Nobody writes to either afterwards.
bool linkFile(const fs::path& from, const fs::path& to) {
  if (link(from.c_str(), to.c_str()) == 0) return true;
  if (errno != EXDEV && errno != EPERM && errno != EOPNOTSUPP && errno != EMLINK && errno != ENOTSUP) {
    throw std::runtime_error("could not link " + to.string() + ": " + std::strerror(errno));
  }
  return false;
}

// More packs than this make every later Git command in the copy slower.
constexpr std::size_t kMaximumPacks = 30;

// An independent bare repository in the format every version reads: the exact
// safe configuration, objects in packs, and the refs of `snapshot`.
class RepositoryCopy {
 public:
  // `previous` is the same project in an earlier backup, or empty.
  RepositoryCopy(const fs::path& source, const fs::path& destination, const fs::path& previous, const fs::path& scratch)
      : source_(source), destination_(destination), scratch_(scratch) {
    requireBare(source);
    const auto format = git(source, {"rev-parse", "--show-object-format"});
    privateDirectory(destination);
    // Git takes a directory for a repository only when these are there.
    for (const char* name : {"refs", "objects", "objects/info", "objects/pack"}) privateDirectory(destination / name);
    writeFile(destination / "HEAD", "ref: refs/heads/main\n");
    writeFile(destination / "config", safeConfig(format));
    if (!previous.empty() && fs::is_directory(fs::symlink_status(previous / "objects" / "pack")) &&
        readFile(previous / "config") == safeConfig(format)) {
      previous_ = previous;
      takeOver();
    }
    update(snapshotRefs(source));
  }

  const RefSnapshot& snapshot() const { return snapshot_; }

  // Brings the copy to a later state of the source.
  void update(const RefSnapshot& snapshot) {
    copyObjects(source_, destination_, snapshot.tips(), held_, scratch_);
    writeRefs(destination_, snapshot, scratch_);
    snapshot_ = snapshot;
    held_.merge(snapshot.tips());
  }

  // Joins the small packs that daily backups leave, but not the largest one,
  // which holds almost everything and would have to be written again.
  void consolidate() {
    std::vector<std::pair<std::uintmax_t, std::string>> packs;
    for (const auto& entry : fs::directory_iterator(destination_ / "objects" / "pack")) {
      if (entry.path().extension() == ".pack") packs.emplace_back(entry.file_size(), entry.path().filename().string());
    }
    if (packs.size() <= kMaximumPacks) return;
    const auto largest = std::max_element(packs.begin(), packs.end())->second;
    git(destination_, {"-c", "pack.threads=1", "-c", "pack.windowMemory=128m", "-c", "repack.writeBitmaps=false",
                       "-c", "repack.updateServerInfo=false", "-c", "pack.writeReverseIndex=false",
                       "repack", "-a", "-d", "-q", "--keep-pack=" + largest});
    for (const auto& entry : fs::directory_iterator(destination_ / "objects" / "pack")) setModeOrThrow(entry.path(), 0600);
  }

 private:
  void takeOver() {
    for (const auto& relative : treeEntries(previous_ / "objects")) {
      const auto from = previous_ / "objects" / relative, to = destination_ / "objects" / relative;
      if (fs::is_directory(fs::symlink_status(from))) {
        if (!fs::exists(to)) privateDirectory(to);
        continue;
      }
      // Derived files describe the packs of their own directory only.
      const auto extension = relative.extension();
      if (extension != ".pack" && extension != ".idx" && relative.begin()->string().size() != 2) continue;
      if (!linkFile(from, to)) copyRegularFile(from, to, 0600, true);
    }
    held_ = readRefs(previous_).tips();
  }

  fs::path source_;
  fs::path destination_;
  fs::path scratch_;
  fs::path previous_;
  RefSnapshot snapshot_;
  std::set<std::string> held_;
};

// The server's metadata, copied while the server goes on writing. A first pass
// takes its time without a lock; the last one, which sees a state in which no
// writer is active, only has to look at every file and copy the few that
// changed in between.
//
// The copy is private whatever the modes of the files are. One that cannot be
// read ends the copy, or with `keep_going` is left out and listed.
class StateCopy {
 public:
  // Files of `previous` named in `unlinked` are not taken from there.
  StateCopy(const fs::path& source, const fs::path& destination, const fs::path& previous, std::set<fs::path> unlinked,
            bool keep_going)
      : source_(source), destination_(destination), previous_(previous), unlinked_(std::move(unlinked)), keep_going_(keep_going) {
    privateDirectory(destination);
  }

  // What the last pass could not read, and why.
  const std::map<fs::path, std::string>& failures() const { return failures_; }

  // Puts what the earlier backup has of it in its place, after the last pass.
  void keepEarlierCopies() {
    if (previous_.empty()) return;
    const auto take = [this](const fs::path& relative) {
      const auto from = previous_ / relative, to = destination_ / relative;
      if (entryExists(to)) return;
      if (fs::is_directory(fs::symlink_status(from))) privateDirectory(to);
      else if (!unlinked_.contains(relative) && !linkFile(from, to)) copyRegularFile(from, to, 0600, true);
    };
    for (auto& [relative, reason] : failures_) {
      if (!entryExists(previous_ / relative) || unlinked_.contains(relative)) continue;
      take(relative);
      if (fs::is_directory(fs::symlink_status(previous_ / relative))) {
        for (const auto& child : treeEntries(previous_ / relative)) take(relative / child);
      }
      reason += "; its copy from the previous backup was kept";
    }
  }

  // Walks over everything once and returns the number of files that were new,
  // changed or gone. complete() then says whether anything vanished under it.
  std::size_t pass() {
    std::set<fs::path> seen;
    std::size_t changes = 0;
    complete_ = true;
    failures_.clear();
    for (auto entry = fs::recursive_directory_iterator(source_); entry != fs::recursive_directory_iterator(); ) {
      const auto path = entry->path();
      const auto relative = path.lexically_relative(source_);
      struct stat status {};
      const bool present = lstat(path.c_str(), &status) == 0;
      const bool left_out = isMachineState(relative) || isRecoveryData(relative) || path.filename().string().starts_with(".staging-");
      // Asked for in advance, because a directory that was removed meanwhile
      // gives an error as well when it is read.
      const bool readable = !present || left_out || !S_ISDIR(status.st_mode) || access(path.c_str(), R_OK | X_OK) == 0 || errno == ENOENT;
      const auto reason = readable ? std::string{} : std::string(std::strerror(errno));
      if (left_out || !present || !readable || !S_ISDIR(status.st_mode)) entry.disable_recursion_pending();
      complete_ = complete_ && (present || left_out);
      if (present && !left_out) {
        if (seen.insert(relative).second && seen.size() > kEntryLimit) throw std::runtime_error("recovery file count exceeds its safety limit");
        if (S_ISDIR(status.st_mode)) takeDirectory(relative);
        else if (S_ISREG(status.st_mode)) changes += takeFile(relative, status) ? 1 : 0;
        else if (fail(relative, "it is a symbolic link or a special file, which no backup contains")) seen.erase(relative);
        if (!readable) fail(relative, reason);
      }
      std::error_code error;
      entry.increment(error);
      // A directory that was removed while it was being read ends this pass
      // early; the next one starts again from the top.
      if (error) {
        complete_ = false;
        return changes + 1;
      }
    }
    for (auto item = copied_.rbegin(); item != copied_.rend();) {
      if (seen.contains(item->first)) { ++item; continue; }
      fs::remove_all(destination_ / item->first);
      item = std::make_reverse_iterator(copied_.erase(std::next(item).base()));
      ++changes;
    }
    return changes;
  }

  // The state as it is while the caller keeps its writers away. A running CI
  // job still writes its log and its record, each file for itself; one that is
  // replaced at the wrong moment makes another look necessary.
  void settle() {
    for (int attempt = 0; attempt < 20; ++attempt) {
      pass();
      if (complete_) return;
    }
    throw std::runtime_error("the files in " + source_.string() + " keep disappearing while they are read");
  }

 private:
  struct Stamp {
    ino_t inode{};
    off_t size{};
    std::int64_t modified{};
    std::int64_t changed{};
    bool directory{};
    bool operator==(const Stamp&) const = default;
  };

  static Stamp stampOf(const struct stat& status) {
#ifdef __APPLE__
    const auto modified = status.st_mtimespec, changed = status.st_ctimespec;
#else
    const auto modified = status.st_mtim, changed = status.st_ctim;
#endif
    const auto nanoseconds = [](const struct timespec& time) {
      return static_cast<std::int64_t>(time.tv_sec) * 1000000000 + time.tv_nsec;
    };
    return {status.st_ino, status.st_size, nanoseconds(modified), nanoseconds(changed), S_ISDIR(status.st_mode)};
  }

  void takeDirectory(const fs::path& relative) {
    const auto found = copied_.find(relative);
    if (found != copied_.end() && found->second.directory) return;
    if (found != copied_.end()) fs::remove(destination_ / relative);
    privateDirectory(destination_ / relative);
    Stamp stamp;
    stamp.directory = true;
    copied_[relative] = stamp;
  }

  // Always true.
  bool fail(const fs::path& relative, const std::string& reason) {
    if (!keep_going_) throw std::runtime_error("cannot save " + (source_ / relative).string() + ": " + reason);
    failures_.emplace(relative, reason);
    return true;
  }

  bool takeFile(const fs::path& relative, const struct stat& status) {
    const auto stamp = stampOf(status);
    const auto found = copied_.find(relative);
    if (found != copied_.end() && found->second == stamp) return false;
    const auto to = destination_ / relative;
    if (found != copied_.end()) {
      fs::remove_all(to);
      copied_.erase(found);
    }
    // Same name, same size and the same time to the nanosecond: the file the
    // earlier backup has. Copies keep the time for this comparison.
    struct stat earlier {};
    const bool unchanged = !previous_.empty() && !unlinked_.contains(relative) && lstat((previous_ / relative).c_str(), &earlier) == 0 &&
                           S_ISREG(earlier.st_mode) && earlier.st_size == stamp.size &&
                           stampOf(earlier).modified == stamp.modified;
    if (!unchanged || !linkFile(previous_ / relative, to)) {
      // The clock of a filesystem moves in steps, so a file written a moment
      // ago may change once more without a new time. Its copy gets a time of
      // its own and is not taken for the same file next time.
      const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      try {
        copyRegularFile(source_ / relative, to, 0600, stamp.modified < now - 2000000000);
      } catch (const UnreadableFile& error) {
        fs::remove(to);
        // Another file took its place while it was read, or none did.
        struct stat current {};
        if (lstat((source_ / relative).c_str(), &current) != 0 || stampOf(current) != stamp) {
          complete_ = false;
          return true;
        }
        fail(relative, error.what());
        return false;
      }
    }
    // The stamp from before the copy: a change during it shows as a difference
    // in the next pass.
    copied_[relative] = stamp;
    return true;
  }

  fs::path source_;
  fs::path destination_;
  fs::path previous_;
  std::set<fs::path> unlinked_;
  bool keep_going_;
  std::map<fs::path, Stamp> copied_;
  std::map<fs::path, std::string> failures_;
  bool complete_{false};
};

// Hosted project names. An entry that looks like a repository but cannot be one
// is an error, or is put on a list for the caller to report.
std::vector<std::string> projects(const fs::path& root, std::vector<std::string>* unsafe = nullptr) {
  std::vector<std::string> names;
  for (const auto& entry : fs::directory_iterator(root)) {
    const auto filename = entry.path().filename().string();
    if (!filename.ends_with(".git")) continue;
    const auto name = filename.substr(0, filename.size() - 4);
    if (isValidProjectName(name) && fs::is_directory(entry.symlink_status())) names.push_back(name);
    else if (unsafe != nullptr) unsafe->push_back(filename);
    else throw std::runtime_error("unsafe hosted repository entry: " + filename);
  }
  std::sort(names.begin(), names.end());
  return names;
}

// Checks the metadata of a backup. Its directories are listed by name only
// where their names mean something: a newer server may keep more in here, and a
// backup must not stop working because of that.
void validateState(const fs::path& state, const std::vector<std::string>& names) {
  requirePrivateTree(state);
  for (const auto& entry : fs::directory_iterator(state)) {
    const auto name = entry.path().filename();
    if (isMachineState(name) || !fs::is_directory(entry.symlink_status())) {
      throw std::runtime_error("unsupported metadata entry in recovery: " + name.string());
    }
  }
  for (const auto& project : listProjectMetadataNames(state)) {
    if (std::find(names.begin(), names.end(), project) == names.end()) {
      throw std::runtime_error("metadata has no matching hosted project: " + project);
    }
  }
  if (const auto damage = inspectStateMetadata(state); !damage.event_logs.empty() || !damage.checkout_records.empty()) {
    throw std::runtime_error("damaged metadata in " + state.string() + ": " +
                             (damage.event_logs.empty() ? "checkout report " + damage.checkout_records.front()
                                                        : "event log " + damage.event_logs.front().first));
  }
  const auto checkouts = state / "checkouts";
  if (entryExists(checkouts)) for (const auto& project : fs::directory_iterator(checkouts)) {
    if (!fs::is_directory(project.symlink_status()) || !isValidProjectName(project.path().filename().string())) {
      throw std::runtime_error("unsupported checkout metadata directory");
    }
    for (const auto& record : fs::directory_iterator(project.path())) {
      const auto filename = record.path().filename().string();
      const std::size_t suffix = filename.ends_with(".ini") ? 4 : filename.ends_with(".work") ? 5 : 0;
      if (!fs::is_regular_file(record.symlink_status()) || suffix == 0 ||
          !isValidClientId(filename.substr(0, filename.size() - suffix))) {
        throw std::runtime_error("unsupported checkout metadata record");
      }
    }
  }
  const auto events = state / "events";
  if (entryExists(events)) for (const auto& entry : fs::directory_iterator(events)) {
    const auto name = entry.path().filename().string();
    if (!fs::is_regular_file(entry.symlink_status()) ||
        (name != "events.log" && !(name.starts_with("events.") && name.ends_with(".log")))) {
      throw std::runtime_error("unsupported server event metadata record");
    }
  }
  const auto releases = state / "releases";
  if (entryExists(releases)) for (const auto& project : fs::directory_iterator(releases)) {
    if (!fs::is_directory(project.symlink_status()) || !isValidProjectName(project.path().filename().string())) {
      throw std::runtime_error("unsupported release project directory");
    }
  }
}

// Lists every file with its size and digest. `known` can answer for a file whose
// digest need not be made from what the disk returns.
using KnownDigest = std::function<std::string(const std::string& name, const fs::path& path, const struct stat& status)>;

std::string manifest(const fs::path& root, int format, const KnownDigest& known, BackupSummary* summary) {
  std::string result = std::string(kManifestHeader) + std::to_string(format) + std::string(kManifestHash);
  for (const auto& relative : treeEntries(root)) {
    if (relative == "manifest.sha256") continue;
    const auto path = root / relative;
    const auto name = relative.generic_string();
    struct stat status {};
    if (lstat(path.c_str(), &status) != 0) throw std::runtime_error("cannot inspect " + path.string());
    if (S_ISDIR(status.st_mode)) {
      result += "D " + hexEncode(name) + "\n";
    } else {
      const auto bytes = static_cast<std::uintmax_t>(status.st_size);
      auto digest = known ? known(name, path, status) : std::string{};
      if (digest.empty()) {
        digest = sha256HexOfFile(path);
        summary->new_bytes += bytes;
      }
      result += "F " + hexEncode(name) + " " + std::to_string(bytes) + " " + digest + "\n";
      ++summary->files;
      summary->bytes += bytes;
    }
    if (result.size() > kManifestLimit) throw std::runtime_error("backup manifest exceeds its safety limit");
  }
  summary->bytes += result.size();
  summary->new_bytes += result.size();
  return result;
}

// For a file that is the very file of `previous`, the digest from there is
// carried over: a later check then notices when the shared file has gone bad.
KnownDigest digestsOf(const fs::path& previous) {
  if (previous.empty()) return {};
  auto manifest = std::make_shared<BackupManifest>(readBackupManifest(readFile(previous / "manifest.sha256")));
  return [previous, manifest](const std::string& name, const fs::path&, const struct stat& status) {
    struct stat earlier {};
    const auto carried = manifest->files.find(name);
    const bool same = carried != manifest->files.end() && carried->second.bytes == static_cast<std::uint64_t>(status.st_size) &&
                      lstat((previous / name).c_str(), &earlier) == 0 && earlier.st_dev == status.st_dev &&
                      earlier.st_ino == status.st_ino;
    return same ? carried->second.sha256 : std::string{};
  };
}

void absentDestination(const fs::path& path) {
  if (entryExists(path)) throw std::runtime_error("recovery destination already exists: " + path.string());
}

void publishDirectory(const fs::path& source, const fs::path& destination) {
  // Atomically publish without overwriting an existing entry or exposing a
  // transient empty directory to unlocked readers.
#if defined(__APPLE__)
  if (renamex_np(source.c_str(), destination.c_str(), RENAME_EXCL) != 0) {
    throw std::runtime_error("could not publish verified recovery data: " + destination.string());
  }
#elif defined(__linux__)
  if (renameat2(AT_FDCWD, source.c_str(), AT_FDCWD, destination.c_str(), RENAME_NOREPLACE) == 0) return;
  if (errno != ENOSYS && errno != EINVAL) {
    throw std::runtime_error("could not publish verified recovery data: " + destination.string());
  }
  if (mkdir(destination.c_str(), 0700) != 0) {
    throw std::runtime_error("recovery destination already exists or cannot be reserved: " + destination.string());
  }
  if (rename(source.c_str(), destination.c_str()) != 0) {
    rmdir(destination.c_str());
    throw std::runtime_error("could not publish verified recovery data: " + destination.string());
  }
#else
  if (mkdir(destination.c_str(), 0700) != 0) {
    throw std::runtime_error("recovery destination already exists or cannot be reserved: " + destination.string());
  }
  if (rename(source.c_str(), destination.c_str()) != 0) {
    rmdir(destination.c_str());
    throw std::runtime_error("could not publish verified recovery data: " + destination.string());
  }
#endif
}

void setRestoredRepositoryModes(const fs::path& repository) {
  for (const auto& relative : treeEntries(repository)) {
    const auto path = repository / relative;
    setModeOrThrow(path, fs::is_directory(path) ? 0750 : 0640);
  }
  setModeOrThrow(repository, 0750);
}

void install(const RecoveryPaths& paths, Stage& stage, const fs::path& repositories, const std::vector<std::string>& names,
             const std::optional<fs::path>& metadata, Stage* state_stage = nullptr) {
  std::vector<std::pair<fs::path,fs::path>> installed;
  try {
    for (const auto& name : names) {
      const auto from = repositories / (name + ".git"), to = paths.repo_root / (name + ".git");
      setRestoredRepositoryModes(from);
      publishDirectory(from, to);
      installed.emplace_back(from, to);
    }
    std::vector<fs::path> metadata_entries;
    if (metadata.has_value()) for (const auto& entry : fs::directory_iterator(*metadata)) metadata_entries.push_back(entry.path());
    for (const auto& entry : metadata_entries) {
      const auto to = paths.state_root / entry.filename();
      publishDirectory(entry, to);
      installed.emplace_back(entry, to);
    }
    syncDirectory(paths.repo_root);
    syncDirectory(paths.state_root);
  } catch (const std::exception& error) {
    bool rolled_back = true;
    for (auto iterator = installed.rbegin(); iterator != installed.rend(); ++iterator) {
      std::error_code rollback_error;
      fs::rename(iterator->second, iterator->first, rollback_error);
      rolled_back = rolled_back && !rollback_error;
    }
    // Keep the verified copies on failure: a Git writer might have reached a
    // briefly installed repository before rollback. Only retain state_stage
    // inside state_root if rollback failed; otherwise let ~Stage() clean it so
    // state_root stays empty and a retry can succeed.
    stage.retain();
    std::string retained = stage.path().string();
    if (!rolled_back && state_stage != nullptr) {
      state_stage->retain();
      retained += " and " + state_stage->path().string();
    }
    throw std::runtime_error(std::string(error.what()) +
                             (rolled_back ? "; installation rolled back; recovery data retained at "
                                          : "; rollback needs manual attention; recovery data retained at ") +
                             retained);
  }
}

}  // namespace

BackupManifest readBackupManifest(std::string_view text) {
  BackupManifest manifest;
  for (const int format : {1, 2}) {
    if (text.starts_with(std::string(kManifestHeader) + std::to_string(format) + std::string(kManifestHash))) manifest.format = format;
  }
  if (manifest.format == 0 && text.starts_with(kManifestHeader)) {
    throw std::runtime_error("this backup has a format that this version of ckgit-admin does not know; use a newer one");
  }
  if (manifest.format == 0) throw std::runtime_error("this is not a backup: its manifest has no valid first line");
  // A path here must not lead out of the backup; everything else is compared
  // with what is really there.
  const auto safe = [](const fs::path& path) {
    return path.is_relative() && !path.empty() &&
           std::none_of(path.begin(), path.end(), [](const fs::path& part) { return part == ".." || part == "." || part.empty(); });
  };
  std::istringstream input{std::string(text.substr(text.find(kManifestHash) + kManifestHash.size()))};
  for (std::string line; std::getline(input, line);) {
    std::istringstream fields(line);
    std::string kind, encoded, rest;
    BackupFile file;
    fields >> kind >> encoded;
    const auto name = hexDecode(encoded, 8192);
    const bool valid = name.has_value() && safe(*name) &&
                       (kind == "D" || (kind == "F" && fields >> file.bytes >> file.sha256 && isValidSha256Hex(file.sha256))) &&
                       !(fields >> rest);
    if (!valid) throw std::runtime_error("the manifest of the backup has an invalid line");
    if (kind == "D") manifest.directories.push_back(*name);
    else manifest.files[*name] = file;
  }
  return manifest;
}

std::vector<std::string> damagedBackupFiles(const fs::path& requested) {
  const auto root = directory(requested);
  std::vector<std::string> damaged;
  for (const auto& [name, file] : readBackupManifest(readFile(root / "manifest.sha256")).files) {
    try {
      if (fs::is_regular_file(fs::symlink_status(root / name)) && fs::file_size(root / name) == file.bytes &&
          sha256HexOfFile(root / name) == file.sha256) continue;
    } catch (const std::exception&) {
      // A file that cannot be read is damaged.
    }
    damaged.push_back(name);
  }
  return damaged;
}

void removeBackupDirectory(const fs::path& requested) {
  const auto root = directory(requested);
  const Stage stage(root.parent_path());
  fs::rename(root, stage.path() / "removed");
  syncDirectory(root.parent_path());
  fs::remove_all(stage.path() / "removed");
}

namespace {

// Stages that no process uses any more, locked so that none is removed twice.
using AbandonedStages = std::map<fs::path, std::unique_ptr<DirectoryLock>>;

// Those of interrupted restores are among them only when they are asked for.
AbandonedStages abandonedStages(const fs::path& parent, bool marked) {
  AbandonedStages result;
  for (const auto& entry : fs::directory_iterator(parent)) {
    if (!entry.path().filename().string().starts_with(kStagePrefix) || !fs::is_directory(entry.symlink_status())) continue;
    // Its owner and the Git commands it started hold a lock on it for as long
    // as they run.
    auto lock = DirectoryLock::ifFree(entry.path());
    if (lock != nullptr && (marked || !entryExists(entry.path() / kRestoreMark))) result.emplace(entry.path(), std::move(lock));
  }
  return result;
}

}  // namespace

std::size_t removeAbandonedRecoveryStages(const fs::path& parent, bool marked) {
  const auto abandoned = abandonedStages(parent, marked);
  for (const auto& [path, lock] : abandoned) removeStage(path);
  return abandoned.size();
}

void removeRestoreLeftovers(const fs::path& repo_root, const fs::path& state_root) {
  for (const auto& root : {repo_root, state_root}) {
    AbandonedStages abandoned;
    {
      // Without it, a stage could be taken between its creation and its lock.
      // Nobody has to wait for the removal itself.
      const DirectoryLock lifecycle(root);
      abandoned = abandonedStages(root, false);
    }
    for (const auto& [path, lock] : abandoned) removeStage(path);
  }
}

struct RecoveryScratch::State { Stage stage; };
RecoveryScratch::RecoveryScratch(const fs::path& parent) : state_(new State{Stage(directory(parent))}) {}
RecoveryScratch::~RecoveryScratch() = default;
const fs::path& RecoveryScratch::path() const { return state_->stage.path(); }

void checkRepository(const fs::path& repository, bool allow_legacy_fsck) { fsckRepository(directory(repository), allow_legacy_fsck); }

namespace {

// Every writer of metadata waits for one of these. They are held for the moment
// in which the last changes are collected, never while something large is read.
class MetadataStandstill {
 public:
  explicit MetadataStandstill(const RecoveryPaths& paths) {
    hold(paths.repo_root);
    hold(paths.state_root);
    // Live CI queue and workflow writers, and dependency review writers.
    if (const auto spool = paths.state_root / "ci" / "spool"; fs::is_directory(fs::symlink_status(spool))) hold(spool);
    if (const auto reviews = paths.state_root / "ci" / "dependencies"; fs::is_directory(fs::symlink_status(reviews))) {
      std::set<fs::path> directories;
      for (const auto& entry : fs::directory_iterator(reviews)) {
        if (fs::is_directory(entry.symlink_status())) directories.insert(entry.path());
      }
      for (const auto& path : directories) hold(path);
    }
  }

 private:
  void hold(const fs::path& path) { locks_.push_back(std::make_unique<DirectoryLock>(path)); }
  std::vector<std::unique_ptr<DirectoryLock>> locks_;
};

// Projects that the server or its previous backup knows, that nobody removed,
// and that are not there. In the wrong directory that is every project; a backup
// would record an empty server, and rotation would in the end leave only such
// backups.
std::vector<std::string> missingProjects(const RecoveryPaths& paths, const fs::path& state, const fs::path& previous,
                                         const std::vector<std::string>& names) {
  std::set<std::string> known;
  for (const auto& project : listProjectMetadataNames(state)) known.insert(project);
  if (!previous.empty()) for (const auto& project : projects(previous / "repositories")) known.insert(project);
  std::vector<std::string> missing;
  for (const auto& project : known) {
    if (!std::binary_search(names.begin(), names.end(), project) && !wasProjectRemoved(paths.state_root, project)) missing.push_back(project);
  }
  if (!missing.empty()) {
    const auto identity = inspectRepositoryRoot(paths.repo_root, paths.state_root);
    if (!identity.confirmed) {
      throw std::runtime_error("the repository of " + missing.front() + " is missing, and " + identity.doubt +
                               "; check that the disk with the repositories is mounted");
    }
  }
  return missing;
}

constexpr std::string_view kMissing = "its repository is gone, and nobody removed the project with remove-project; "
                                      "restore it, or confirm the removal with remove-project";

class BackupRun {
 public:
  BackupRun(const RecoveryPaths& paths, const fs::path& stage, const BackupOptions& options)
      : paths_(paths), stage_(stage), options_(options), previous_(options.previous) {
    for (const char* name : {"repositories", "configs"}) privateDirectory(stage_ / name);
    std::set<fs::path> unlinked;
    for (const auto& name : options_.distrusted) {
      const fs::path path(name);
      auto part = path.begin();
      if (part == path.end()) continue;
      if (*part == "state") unlinked.insert(path.lexically_relative("state"));
      if (*part == "repositories" && ++part != path.end()) distrusted_.insert(part->string());
    }
    state_ = std::make_unique<StateCopy>(paths_.state_root, stage_ / "state",
                                         previous_.empty() ? fs::path{} : previous_ / "state", std::move(unlinked), options_.keep_going);
  }

  BackupSummary run() {
    // Everything large, while the server works on.
    std::vector<std::string> unsafe;
    for (const auto& name : list(unsafe)) copyProject(name);
    for (int pass = 0; pass < 3 && state_->pass() > 100; ++pass) {}
    // Then what changed in the meantime. A project that is removed between the
    // two steps of one round leaves a hole; the next round knows about it.
    for (int round = 0; !collect(unsafe); ++round) {
      if (round == 5) throw std::runtime_error("projects were removed again and again while the backup ran");
    }
    std::erase_if(summary_.failures, [this](const auto& failure) { return !std::binary_search(names_.begin(), names_.end(), failure.first); });
    for (const auto& name : summary_.missing) fail(name, std::string(kMissing));
    state_->keepEarlierCopies();
    for (const auto& [path, reason] : state_->failures()) fail((paths_.state_root / path).string(), reason);
    for (const auto& entry : unsafe) fail(entry, "it is not a repository directory with a valid project name");
    finish();
    return std::move(summary_);
  }

 private:
  fs::path source(const std::string& name) const { return paths_.repo_root / (name + ".git"); }
  fs::path target(const std::string& name) const { return stage_ / "repositories" / (name + ".git"); }

  std::vector<std::string> list(std::vector<std::string>& unsafe) const {
    unsafe.clear();
    return projects(paths_.repo_root, options_.keep_going ? &unsafe : nullptr);
  }

  void fail(const std::string& name, const std::string& reason) {
    if (!options_.keep_going) throw std::runtime_error(name + ": " + reason);
    summary_.failures.emplace(name, reason);
  }

  // Returns false when the project no longer exists.
  bool attempt(const std::string& name, const std::function<void()>& action) {
    try {
      action();
    } catch (const std::exception& error) {
      if (!entryExists(source(name))) return false;
      copies_.erase(name);
      fs::remove_all(target(name));
      fail(name, error.what());
    }
    return true;
  }

  bool copyProject(const std::string& name) {
    if (options_.progress) options_.progress("copying " + name);
    return attempt(name, [&] {
      // One bad pack can hide in any object that hangs on it, so nothing of
      // such a repository is taken over.
      auto earlier = previous_.empty() ? fs::path{} : previous_ / "repositories" / (name + ".git");
      if (!earlier.empty() && (distrusted_.contains(name + ".git") || !entryExists(earlier))) earlier.clear();
      if (earlier.empty()) copies_[name] = std::make_unique<RepositoryCopy>(source(name), target(name), earlier, stage_);
      else orAnew(name, [&] { copies_[name] = std::make_unique<RepositoryCopy>(source(name), target(name), earlier, stage_); });
    });
  }

  // What was taken over from the earlier backup may have gone bad there. The
  // repository itself decides: if it can be copied without it, nothing is lost.
  void orAnew(const std::string& name, const std::function<void()>& action) {
    std::string reason;
    try {
      action();
      return;
    } catch (const std::exception& error) {
      reason = error.what();
    }
    copies_.erase(name);
    fs::remove_all(target(name));
    copies_[name] = std::make_unique<RepositoryCopy>(source(name), target(name), fs::path{}, stage_);
    summary_.notes.push_back("the earlier copy of " + name + " could not be used and all of it was copied again; "
                             "check the health of the backup disk: " + reason.substr(0, 500));
  }

  bool collect(std::vector<std::string>& unsafe) {
    std::map<std::string, RefSnapshot> snapshots;
    {
      const MetadataStandstill standstill(paths_);
      names_ = list(unsafe);
      configs_.clear();
      for (const auto& name : names_) {
        const bool exists = attempt(name, [&] {
          configs_[name] = readFile(source(name) / "config");
          const auto copy = copies_.find(name);
          if (copy == copies_.end()) return;
          auto refs = readRefs(source(name));
          if (refs != copy->second->snapshot()) refs = snapshotRefs(source(name));
          snapshots[name] = std::move(refs);
        });
        if (!exists) return false;
      }
      state_->settle();
    }
    summary_.missing = missingProjects(paths_, stage_ / "state", previous_, names_);
    for (const auto& name : names_) {
      if (summary_.failures.contains(name)) continue;
      if (!copies_.contains(name)) {
        if (!copyProject(name)) return false;
      } else if (const auto& snapshot = snapshots.at(name); snapshot != copies_[name]->snapshot()) {
        if (!attempt(name, [&] { orAnew(name, [&] { copies_[name]->update(snapshot); }); })) return false;
      }
    }
    return true;
  }

  void finish() {
    for (auto copy = copies_.begin(); copy != copies_.end();) {
      if (std::binary_search(names_.begin(), names_.end(), copy->first)) {
        copy->second->consolidate();
        ++copy;
      } else {
        fs::remove_all(target(copy->first));
        copy = copies_.erase(copy);
      }
    }
    const auto state = stage_ / "state";
    if (const auto damaged = repairStateMetadata(state); damaged != 0) {
      summary_.notes.push_back(std::to_string(damaged) + " damaged line(s) of the event log were left out");
    }
    for (const auto& record : inspectStateMetadata(state).checkout_records) {
      fs::remove(state / "checkouts" / (record + ".ini"));
      summary_.notes.push_back("the damaged checkout report " + record + " was left out");
    }
    auto names = names_;
    names.insert(names.end(), summary_.missing.begin(), summary_.missing.end());
    std::sort(names.begin(), names.end());
    for (const auto& name : names) {
      if (copies_.contains(name)) {
        writeFile(stage_ / "configs" / (name + ".config"), configs_.at(name));
        summary_.projects.push_back(name);
      } else if (keepEarlierCopy(name)) {
        summary_.projects.push_back(name);
      }
    }
    for (const auto& project : listProjectMetadataNames(state)) {
      if (!std::binary_search(summary_.projects.begin(), summary_.projects.end(), project)) {
        removeProjectMetadata(state, project);
      }
    }
    // The notes of the repair above belong to this run, not to the server.
    fs::remove_all(state / "runtime");
  }

  // A project that cannot be read today is likely to be the one somebody will
  // need from a backup. Its last good copy moves on with every new backup.
  bool keepEarlierCopy(const std::string& name) {
    const auto repository = previous_ / "repositories" / (name + ".git");
    if (previous_.empty() || distrusted_.contains(name + ".git") || !entryExists(repository)) {
      summary_.failures[name] += "; the previous backup has no good copy of it either";
      return false;
    }
    privateDirectory(target(name));
    for (const auto& relative : treeEntries(repository)) {
      const auto from = repository / relative, to = target(name) / relative;
      if (fs::is_directory(fs::symlink_status(from))) privateDirectory(to);
      else if (!linkFile(from, to)) copyRegularFile(from, to, 0600, true);
    }
    const auto config = fs::path("configs") / (name + ".config");
    if (!linkFile(previous_ / config, stage_ / config)) copyRegularFile(previous_ / config, stage_ / config, 0600, true);
    summary_.failures[name] += "; its copy from the previous backup was kept";
    return true;
  }

  const RecoveryPaths& paths_;
  fs::path stage_;
  const BackupOptions& options_;
  fs::path previous_;
  std::unique_ptr<StateCopy> state_;
  std::map<std::string, std::unique_ptr<RepositoryCopy>> copies_;
  std::vector<std::string> names_;
  std::map<std::string, std::string> configs_;
  std::set<std::string> distrusted_;
  BackupSummary summary_;
};

}  // namespace

BackupSummary backupHostedRepositories(const RecoveryPaths& requested, const fs::path& output,
                                       const BackupOptions& options) {
  const auto paths = validatedPaths(requested);
  const auto parent = directory(output.has_parent_path() ? output.parent_path() : fs::path("."));
  if (output.filename().empty() || output.filename() == "." || output.filename() == "..") throw std::runtime_error("backup output must name a new directory");
  const auto destination = parent / output.filename();
  if (below(destination, paths.repo_root) || below(destination, paths.state_root)) throw std::runtime_error("backup output must be outside repository and metadata roots");
  absentDestination(destination);
  if (!options.dry_run) settleRemovalRecords(paths.repo_root, paths.state_root);
  std::vector<std::string> unsafe;
  const auto names = projects(paths.repo_root, options.keep_going ? &unsafe : nullptr);
  if (const auto missing = missingProjects(paths, paths.state_root, options.previous, names); !missing.empty() && !options.keep_going) {
    throw std::runtime_error(missing.front() + ": " + std::string(kMissing));
  }
  if (options.dry_run) {
    if (options.check == BackupCheck::kFull) {
      for (const auto& name : names) fsckRepository(paths.repo_root / (name + ".git"), options.allow_legacy_fsck);
    }
    BackupSummary summary;
    summary.projects = names;
    return summary;
  }
  std::string leftovers;
  try {
    removeRestoreLeftovers(paths.repo_root, paths.state_root);
  } catch (const std::exception& error) {
    leftovers = std::string("what an interrupted restore left behind could not be removed: ") + error.what();
  }
  const PrivateMask mask;
  Stage stage(parent);
  auto summary = BackupRun(paths, stage.path(), options).run();
  if (!leftovers.empty()) summary.notes.push_back(leftovers);
  for (const auto& [name, path] : options.server_files) {
    if (!fs::exists(stage.path() / "server")) privateDirectory(stage.path() / "server");
    copyRegularFile(path, stage.path() / "server" / name, 0600, true);
  }
  if (!options.server_files.empty()) {
    if (const auto left_out = credentialNames(paths.state_root); !left_out.empty()) {
      writeFile(stage.path() / "server" / kCredentialNames, left_out);
    }
  }
  writeFile(stage.path() / "manifest.sha256",
            manifest(stage.path(), options.server_files.empty() ? 1 : 2, digestsOf(options.previous), &summary));
  // On the disk first, so that the check reads what will still be there later.
  syncTree(stage.path());
  if (options.progress) options.progress("checking the backup");
  static_cast<void>(verifyBackup(stage.path(), options.check, options.allow_legacy_fsck));
  publishDirectory(stage.path(), destination);
  stage.published();
  syncDirectory(parent);
  return summary;
}

BackupSummary backupHostedRepositories(const RecoveryPaths& paths, const fs::path& output, bool dry_run,
                                       bool allow_legacy_fsck) {
  BackupOptions options;
  options.dry_run = dry_run;
  options.allow_legacy_fsck = allow_legacy_fsck;
  return backupHostedRepositories(paths, output, options);
}

BackupSummary verifyBackup(const fs::path& requested, bool allow_legacy_fsck) {
  return verifyBackup(requested, BackupCheck::kFull, allow_legacy_fsck);
}

BackupSummary verifyBackup(const fs::path& requested, BackupCheck check, bool allow_legacy_fsck) {
  const auto root = directory(requested);
  requirePrivateTree(root);
  const auto recorded = readFile(root / "manifest.sha256");
  const auto listed = readBackupManifest(recorded);
  const int format = listed.format;
  for (const auto& entry : fs::directory_iterator(root)) {
    const auto name = entry.path().filename().string();
    if (name != "repositories" && name != "configs" && name != "state" && name != "manifest.sha256" &&
        (format < 2 || name != "server")) {
      throw std::runtime_error("unknown backup entry: " + name);
    }
  }
  directory(root / "repositories");
  directory(root / "configs");
  if (format >= 2) directory(root / "server");
  validatedMetadataRoot(root / "state");
  BackupSummary result;
  KnownDigest known;
  if (check == BackupCheck::kInventory) known = [&](const std::string& name, const fs::path&, const struct stat&) {
    const auto found = listed.files.find(name);
    return found == listed.files.end() ? std::string("unknown") : found->second.sha256;
  };
  if (recorded != manifest(root, format, known, &result)) throw std::runtime_error("backup manifest checksum or file inventory does not match");
  result.new_bytes = 0;
  result.projects = projects(root / "repositories");
  if (std::distance(fs::directory_iterator(root / "repositories"), fs::directory_iterator{}) != static_cast<std::ptrdiff_t>(result.projects.size())) throw std::runtime_error("unknown entry in backed-up repositories");
  std::set<std::string> configs;
  for (const auto& entry : fs::directory_iterator(root / "configs")) configs.insert(entry.path().filename().string());
  for (const auto& name : result.projects) {
    if (configs.erase(name + ".config") != 1) throw std::runtime_error("backup lacks original configuration for " + name);
    const auto repository = root / "repositories" / (name + ".git");
    const auto config = readFile(repository / "config");
    // Inspect the exact safe format before invoking Git, so an untrusted
    // backup cannot inject includes, commands, hooks, or external object stores.
    if (config != safeConfig("sha1") && config != safeConfig("sha256")) throw std::runtime_error("backup mirror has unexpected executable Git settings");
    for (const auto* unsafe : {"commondir", "gitdir", "shallow", "objects/info/alternates", "objects/info/http-alternates", "info/grafts"}) {
      if (entryExists(repository / unsafe)) throw std::runtime_error("backup mirror depends on external, shallow, or grafted history");
    }
    static_cast<void>(readRefs(repository));
    if (check == BackupCheck::kFull) fsckRepository(repository, allow_legacy_fsck);
  }
  if (!configs.empty()) throw std::runtime_error("backup contains unmatched original configurations");
  validateState(root / "state", result.projects);
  return result;
}

namespace {

// What the services write into the state directory when they are started for the
// first time, or while they wait for work.
bool isServiceBookkeeping(const fs::path& relative) {
  return relative == "ci/schedule.ini" || relative == "ci/runners/primary.seen";
}

// The first file in a state directory that holds a record, or nothing. Files of
// `installed`, by their path in a backup, do not count as long as they are
// unchanged. A server that was started once has directories, locks and its own
// bookkeeping, and a restore may take their place.
std::optional<fs::path> firstRecord(const fs::path& state, const std::map<std::string, BackupFile>& installed) {
  for (auto entry = fs::recursive_directory_iterator(state); entry != fs::recursive_directory_iterator(); ++entry) {
    const auto relative = entry->path().lexically_relative(state);
    const auto status = entry->symlink_status();
    if (fs::is_directory(status)) {
      if (isMachineState(relative) || relative.string().starts_with(kStagePrefix)) entry.disable_recursion_pending();
      continue;
    }
    if (fs::is_regular_file(status)) {
      if (entry->file_size() == 0 || isServiceBookkeeping(relative)) continue;
      const auto same = installed.find("state/" + relative.generic_string());
      if (same != installed.end() && entry->file_size() == same->second.bytes && sha256HexOfFile(entry->path()) == same->second.sha256) continue;
    }
    return entry->path();
  }
  return std::nullopt;
}

std::string restoreMark(const fs::path& backup) { return "manifest " + sha256Hex(readFile(backup / "manifest.sha256")) + "\n"; }

// Whether a restore of the same backup, or of another one, was killed here.
struct InterruptedRestore {
  bool same{false};
  bool other{false};
};
InterruptedRestore interruptedRestore(const fs::path& repo_root, const std::string& mark) {
  InterruptedRestore result;
  for (const auto& entry : fs::directory_iterator(repo_root)) {
    const auto file = entry.path() / kRestoreMark;
    if (!entry.path().filename().string().starts_with(kStagePrefix) || !fs::is_directory(entry.symlink_status()) || !entryExists(file)) continue;
    const auto text = readFile(file, 4096);
    if (!text.ends_with('\n')) continue;  // killed while it wrote the mark, and so before it installed anything
    (text == mark ? result.same : result.other) = true;
  }
  return result;
}

}  // namespace

std::vector<std::string> credentialsMissingFromBackup(const fs::path& backup) {
  const auto list = backup / "server" / kCredentialNames;
  std::vector<std::string> result;
  if (!entryExists(list)) return result;
  std::istringstream lines(readFile(list));
  for (std::string name; std::getline(lines, name);) if (!name.empty()) result.push_back(name);
  return result;
}

std::vector<std::string> restoreBackup(const RecoveryPaths& requested, const fs::path& backup,
                                       bool dry_run, bool allow_legacy_fsck, BackupCheck preview) {
  // Without a preview only the inventory is looked at here: the copy below is
  // read back completely before any of it is installed.
  const auto summary = verifyBackup(backup, dry_run ? preview : BackupCheck::kInventory, allow_legacy_fsck);
  const auto paths = validatedPaths(requested);
  const auto source = directory(backup);
  if (below(paths.repo_root, source) || below(paths.state_root, source)) {
    throw std::runtime_error("restore destinations must be outside the retained backup directory");
  }
  const DirectoryLock lifecycle(paths.repo_root);
  const DirectoryLock state_lock(paths.state_root);
  const auto mark = restoreMark(source);
  const auto interrupted = interruptedRestore(paths.repo_root, mark);
  const std::string advice = interrupted.other ? "; a restore of another backup was interrupted here, repeat it with that backup" : "";
  const auto listed = readBackupManifest(readFile(source / "manifest.sha256"));
  if (const auto record = firstRecord(paths.state_root, interrupted.same ? listed.files : std::map<std::string, BackupFile>{})) {
    throw std::runtime_error("full restore requires a state directory without records, and existing ones are never overwritten: " +
                             record->string() + (interrupted.same ? " is not from the interrupted restore" : " exists") + advice);
  }
  // What an interrupted restore had installed. It is made again rather than
  // examined for what is missing.
  std::vector<std::string> installed;
  for (const auto& name : summary.projects) {
    const auto repository = paths.repo_root / (name + ".git");
    if (!entryExists(repository)) continue;
    if (!interrupted.same) throw std::runtime_error("recovery destination already exists: " + repository.string() + advice);
    if (readRefs(directory(repository)) != readRefs(source / "repositories" / (name + ".git"))) {
      throw std::runtime_error(repository.string() + " was changed since the restore was interrupted; move it away first");
    }
    installed.push_back(name);
  }
  if (dry_run) return summary.projects;
  const PrivateMask mask;
  Stage stage(paths.repo_root);
  writeFile(stage.path() / kRestoreMark, mark);
  syncDirectory(stage.path());
  syncDirectory(paths.repo_root);
  // What an interrupted restore had installed is still there if this one fails.
  stage.keepMark(interrupted.same);
  // Only now: the mark says for the next attempt what the ones before it left.
  removeAbandonedRecoveryStages(paths.repo_root, true);
  removeAbandonedRecoveryStages(paths.state_root);
  const auto prepared = stage.path() / "backup";
  privateDirectory(prepared);
  for (const char* part : {"repositories", "state", "configs"}) copyTree(source / part, prepared / part);
  if (entryExists(source / "server")) copyTree(source / "server", prepared / "server");
  writeFile(prepared / "manifest.sha256", readFile(source / "manifest.sha256"));
  if (verifyBackup(prepared, BackupCheck::kFull, allow_legacy_fsck).projects != summary.projects) throw std::runtime_error("backup changed while preparing restore; retry verification");
  for (const auto& name : summary.projects) configureHosted(prepared / "repositories" / (name + ".git"), paths.hook_directory);
  syncTree(stage.path());
  // Metadata may reside on a different filesystem from repositories. Its
  // publication must use a same-filesystem staging directory as well.
  Stage state_stage(paths.state_root);
  copyTree(prepared / "state", state_stage.path() / "state");
  syncTree(state_stage.path());
  for (const auto& entry : fs::directory_iterator(paths.state_root)) {
    if (!isMachineState(entry.path().filename()) && !isRecoveryData(entry.path().filename())) fs::remove_all(entry.path());
  }
  if (!installed.empty()) {
    privateDirectory(stage.path() / "replaced");
    for (const auto& name : installed) fs::rename(paths.repo_root / (name + ".git"), stage.path() / "replaced" / (name + ".git"));
  }
  install(paths, stage, prepared / "repositories", summary.projects, state_stage.path() / "state", &state_stage);
  stage.keepMark(false);
  return summary.projects;
}

fs::path restoreProjectFromBackup(const RecoveryPaths& requested, std::string_view project, const fs::path& backup, bool dry_run,
                                  bool allow_legacy_fsck) {
  if (!isValidProjectName(project)) throw std::runtime_error("invalid project name");
  const std::string name(project);
  // The inventory of the whole backup, and every object of this project.
  const auto summary = verifyBackup(backup, BackupCheck::kInventory, allow_legacy_fsck);
  if (!std::binary_search(summary.projects.begin(), summary.projects.end(), name)) {
    throw std::runtime_error("the backup " + backup.string() + " has no project named " + name);
  }
  const auto source = directory(backup) / "repositories" / (name + ".git");
  fsckRepository(source, allow_legacy_fsck);
  const auto paths = validatedPaths(requested);
  const DirectoryLock lifecycle(paths.repo_root);
  const auto destination = paths.repo_root / (name + ".git");
  absentDestination(destination);
  // A new disk is not the place for a single project: the others are missing too.
  static_cast<void>(missingProjects(paths, paths.state_root, {}, projects(paths.repo_root)));
  if (dry_run) return destination;
  removeAbandonedRecoveryStages(paths.repo_root);
  const PrivateMask mask;
  Stage stage(paths.repo_root);
  privateDirectory(stage.path() / "repositories");
  const auto copy = stage.path() / "repositories" / (name + ".git");
  static_cast<void>(RepositoryCopy(source, copy, {}, stage.path()));
  configureHosted(copy, paths.hook_directory);
  syncTree(stage.path());
  install(paths, stage, stage.path() / "repositories", {name}, std::nullopt);
  return destination;
}

std::vector<TrashedRepository> listTrashedRepositories(const RecoveryPaths& requested) {
  const auto paths = validatedPaths(requested);
  const DirectoryLock lifecycle(paths.repo_root);
  const auto trash = paths.repo_root / ".trash";
  if (!entryExists(trash)) return {};
  directory(trash);
  std::vector<TrashedRepository> result;
  for (const auto& entry : fs::directory_iterator(trash)) {
    const auto name = entry.path().filename().string();
    const auto project = trashedProject(name);
    if (!project.has_value() || !fs::is_directory(entry.symlink_status())) throw std::runtime_error("unsafe or unrecognized trash entry: " + name);
    result.push_back({name, *project});
  }
  std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) { return left.entry < right.entry; });
  return result;
}

fs::path restoreTrashedRepository(const RecoveryPaths& requested, std::string_view entry,
                                  const std::optional<std::string>& name, bool dry_run,
                                  bool allow_legacy_fsck) {
  const auto original = trashedProject(entry);
  if (!original.has_value() || (name.has_value() && !isValidProjectName(*name))) throw std::runtime_error("invalid trash entry or restored project name");
  const auto paths = validatedPaths(requested);
  const DirectoryLock lifecycle(paths.repo_root);
  const auto project = name.value_or(*original);
  const auto destination = paths.repo_root / (project + ".git");
  absentDestination(destination);
  const auto source = directory(paths.repo_root / ".trash") / std::string(entry);
  directory(source);
  // This call takes the state reader lock itself, before the exclusive lock.
  const auto existing_metadata = listProjectMetadataNames(paths.state_root);
  if (std::find(existing_metadata.begin(), existing_metadata.end(), project) != existing_metadata.end()) throw std::runtime_error("restored name already has metadata; resolve that collision before restoring Git");
  const DirectoryLock state_lock(paths.state_root);
  fsckRepository(source, allow_legacy_fsck);
  if (dry_run) return destination;
  removeAbandonedRecoveryStages(paths.repo_root);
  const PrivateMask mask;
  Stage stage(paths.repo_root);
  fs::create_directory(stage.path() / "repositories");
  const auto copy = stage.path() / "repositories" / (project + ".git");
  static_cast<void>(RepositoryCopy(source, copy, {}, stage.path()));
  configureHosted(copy, paths.hook_directory);
  syncTree(stage.path());
  install(paths, stage, stage.path() / "repositories", {project}, std::nullopt);
  return destination;
}

}  // namespace ckgit
