// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/mirror.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kConfigFile = "mirror.ini";
constexpr std::string_view kStatusFile = "status.ini";
constexpr std::string_view kRequestFile = "request.ini";
constexpr std::string_view kProgressFile = "progress";
constexpr std::string_view kPublicKeyFile = "key.pub";
constexpr std::string_view kKnownHostsFile = "known_hosts";
constexpr std::string_view kLockFile = "run.lock";
// Every write holds the state lock, so one fixed staging name is enough and a
// crash leaves at most one file, which the next write reuses.
constexpr std::string_view kStagingFile = ".staging";
constexpr std::string_view kDirectory = "mirror";
constexpr std::string_view kNewDirectory = "mirror-new";
constexpr std::string_view kSecretsDirectory = "secrets";
// Inside the bare repository: the id of the mirror made for it.
constexpr std::string_view kBindingFile = "ckgit-mirror-id";

constexpr std::size_t kMaximumConfigBytes = 64 * 1024;
constexpr std::size_t kMaximumStatusBytes = 32 * 1024 * 1024;
constexpr std::size_t kMaximumRequestBytes = 32 * 1024 * 1024;
constexpr std::size_t kMaximumSmallFileBytes = 16 * 1024;
constexpr std::size_t kMaximumDetailBytes = 1024;
constexpr std::size_t kMaximumBranchPatterns = 256;
constexpr std::size_t kProgressBytes = 256;  // padded with spaces

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error("mirror: " + message); }

class Descriptor {
 public:
  explicit Descriptor(int value = -1) : value_(value) {}
  ~Descriptor() { if (value_ >= 0) ::close(value_); }
  Descriptor(Descriptor&& other) noexcept : value_(other.release()) {}
  Descriptor& operator=(Descriptor&& other) noexcept {
    if (this != &other) {
      if (value_ >= 0) ::close(value_);
      value_ = other.release();
    }
    return *this;
  }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  int get() const { return value_; }
  int release() { const int value = value_; value_ = -1; return value; }
  explicit operator bool() const { return value_ >= 0; }

 private:
  int value_;
};

void requireName(std::string_view project) {
  if (!isValidProjectName(project)) throw std::invalid_argument("invalid project name: " + std::string(project));
}

void requirePrivateDirectory(int descriptor) {
  struct stat status {};
  if (::fstat(descriptor, &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != ::geteuid() ||
      (status.st_mode & 0077) != 0) {
    fail("a state directory is not private and owned by this user; run the command as the service account");
  }
}

Descriptor openStateRoot(const fs::path& state_root) {
  Descriptor root(::open(state_root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!root) fail("cannot open the state directory " + state_root.string() + ": " + std::strerror(errno));
  requirePrivateDirectory(root.get());
  return root;
}

// An empty descriptor when the directory does not exist.
Descriptor openDirectoryAt(int parent, std::string_view name) {
  Descriptor directory(::openat(parent, std::string(name).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!directory) {
    if (errno == ENOENT) return directory;
    fail("cannot open the state directory " + std::string(name) + ": " + std::strerror(errno));
  }
  requirePrivateDirectory(directory.get());
  return directory;
}

Descriptor ensureDirectoryAt(int parent, std::string_view name) {
  if (::mkdirat(parent, std::string(name).c_str(), 0700) != 0 && errno != EEXIST)
    fail("cannot create the state directory " + std::string(name) + ": " + std::strerror(errno));
  Descriptor directory = openDirectoryAt(parent, name);
  if (!directory) fail("cannot open the state directory " + std::string(name));
  return directory;
}

Descriptor openProjectDirectory(int root, std::string_view project) {
  const Descriptor projects = openDirectoryAt(root, "projects");
  return projects ? openDirectoryAt(projects.get(), project) : Descriptor();
}

Descriptor openMirrorDirectory(int root, std::string_view project) {
  const Descriptor directory = openProjectDirectory(root, project);
  return directory ? openDirectoryAt(directory.get(), kDirectory) : Descriptor();
}

Descriptor openMirrorDirectory(const fs::path& state_root, std::string_view project) {
  requireName(project);
  return openMirrorDirectory(openStateRoot(state_root).get(), project);
}

bool lockDescriptor(int descriptor, const std::function<bool()>& should_continue) {
  for (;;) {
    // Without a stop condition the caller is a command that may wait.
    if (::flock(descriptor, should_continue ? LOCK_EX | LOCK_NB : LOCK_EX) == 0) return true;
    if (errno == EINTR) continue;
    if (errno != EWOULDBLOCK) fail(std::string("cannot lock the state directory: ") + std::strerror(errno));
    if (!should_continue()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

// Order of the locks, as everywhere in this project: the repository root
// (creation and removal of projects), then the state root.
Descriptor lockRepositoryRoot(const fs::path& repo_root) {
  Descriptor root(::open(repo_root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!root) fail("cannot open the repository root " + repo_root.string() + ": " + std::strerror(errno));
  lockDescriptor(root.get(), {});
  return root;
}

Descriptor lockStateRoot(const fs::path& state_root) {
  Descriptor root = openStateRoot(state_root);
  lockDescriptor(root.get(), {});
  return root;
}

std::optional<std::string> readFileAt(int directory, std::string_view name, std::size_t maximum) {
  const Descriptor file(::openat(directory, std::string(name).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!file) {
    if (errno == ENOENT) return std::nullopt;
    fail("cannot open " + std::string(name) + ": " + std::strerror(errno));
  }
  struct stat status {};
  if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != ::geteuid() ||
      (status.st_mode & 0077) != 0 || status.st_size < 0 || static_cast<std::uintmax_t>(status.st_size) > maximum) {
    fail(std::string(name) + " is not a private regular file of a sensible size");
  }
  std::string content;
  std::array<char, 16384> buffer{};
  for (;;) {
    const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) fail("cannot read " + std::string(name) + ": " + std::strerror(errno));
    if (count == 0) return content;
    content.append(buffer.data(), static_cast<std::size_t>(count));
    if (content.size() > maximum) fail(std::string(name) + " is too large");
  }
}

void writeAll(int descriptor, std::string_view content, std::string_view name) {
  while (!content.empty()) {
    const ssize_t count = ::write(descriptor, content.data(), content.size());
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) fail("cannot write " + std::string(name) + ": " + std::strerror(errno));
    content.remove_prefix(static_cast<std::size_t>(count));
  }
}

// The caller holds the state lock. The old content or the complete new one is
// on the disk, whatever happens in between.
void replaceFileAt(int directory, std::string_view name, std::string_view content, mode_t mode = 0600) {
  const std::string staging(kStagingFile);
  Descriptor file(::openat(directory, staging.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode));
  if (!file) fail("cannot create " + std::string(name) + ": " + std::strerror(errno));
  try {
    writeAll(file.get(), content, name);
    if (::fchmod(file.get(), mode) != 0 || ::fsync(file.get()) != 0)
      fail("cannot store " + std::string(name) + ": " + std::strerror(errno));
    if (::renameat(directory, staging.c_str(), directory, std::string(name).c_str()) != 0 || ::fsync(directory) != 0)
      fail("cannot store " + std::string(name) + ": " + std::strerror(errno));
  } catch (...) {
    ::unlinkat(directory, staging.c_str(), 0);
    throw;
  }
}

std::vector<std::string> entriesOf(int directory) {
  const int copy = ::openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  DIR* stream = copy < 0 ? nullptr : ::fdopendir(copy);
  if (stream == nullptr) {
    if (copy >= 0) ::close(copy);
    fail(std::string("cannot list a state directory: ") + std::strerror(errno));
  }
  std::vector<std::string> names;
  while (const dirent* entry = ::readdir(stream)) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..") names.emplace_back(name);
  }
  ::closedir(stream);
  std::sort(names.begin(), names.end());
  return names;
}

// Removes a mirror directory. It holds plain files only; anything else makes
// the final rmdir fail, which is reported.
void removeDirectoryAt(int parent, std::string_view name) {
  const Descriptor directory = openDirectoryAt(parent, name);
  if (!directory) return;
  for (const auto& entry : entriesOf(directory.get())) {
    if (::unlinkat(directory.get(), entry.c_str(), 0) != 0 && errno != ENOENT)
      fail("cannot remove " + entry + ": " + std::strerror(errno));
  }
  if (::unlinkat(parent, std::string(name).c_str(), AT_REMOVEDIR) != 0 || ::fsync(parent) != 0)
    fail("cannot remove the mirror directory: " + std::string(std::strerror(errno)));
}

std::uint64_t now() {
  return static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
}

std::string randomId() {
  std::random_device device;
  std::array<unsigned char, 16> bytes{};
  for (auto& byte : bytes) byte = static_cast<unsigned char>(device() & 0xffU);
  return hexEncode(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

bool isId(std::string_view value) {
  return value.size() == 32 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

// The open directory of the hosted repository, or empty when there is none.
Descriptor openRepository(const fs::path& repo_root, std::string_view project) {
  const auto repository = bareRepositoryPath(repo_root, project);
  Descriptor directory(::open(repository.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!directory && errno != ENOENT) fail("cannot open " + repository.string() + ": " + std::strerror(errno));
  return directory;
}

std::string readBinding(int repository) {
  const Descriptor file(::openat(repository, std::string(kBindingFile).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!file) return {};
  std::array<char, 64> buffer{};
  const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
  if (count != 33 || buffer[32] != '\n') return {};
  const std::string id(buffer.data(), 32);
  return isId(id) ? id : std::string();
}

std::string keyFileName(std::string_view project) { return "mirror-" + std::string(project) + ".key"; }

// Makes a new key pair, puts the private half among the secrets, replacing an
// older one of this project, and returns the public half.
std::string makeKeyPair(const fs::path& state_root, int root, std::string_view project) {
  const Descriptor secrets = ensureDirectoryAt(root, kSecretsDirectory);
  const std::string name = keyFileName(project), staging = "." + name + ".new";
  // ssh-keygen asks a question on a terminal before it overwrites a file.
  for (const auto& file : {staging, staging + ".pub"}) ::unlinkat(secrets.get(), file.c_str(), 0);
  // The comment is what the provider shows next to the key.
  const auto result = runProcess({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C",
                                  "ck-git-hosting mirror of " + std::string(project), "-f",
                                  (state_root / kSecretsDirectory / staging).string()},
                                 std::chrono::seconds(60), 16 * 1024);
  if (result.exit_code != 0 || result.timed_out)
    fail("ssh-keygen could not create a key pair: " + mirrorPrintable(result.output));
  std::string public_key;
  {
    const Descriptor file(::openat(secrets.get(), (staging + ".pub").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (file && ::fchmod(file.get(), 0600) == 0)
      public_key = readFileAt(secrets.get(), staging + ".pub", kMaximumSmallFileBytes).value_or("");
    ::unlinkat(secrets.get(), (staging + ".pub").c_str(), 0);
  }
  const Descriptor file(::openat(secrets.get(), staging.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (public_key.empty() || !file || ::fchmod(file.get(), 0600) != 0 || ::fsync(file.get()) != 0 ||
      ::renameat(secrets.get(), staging.c_str(), secrets.get(), name.c_str()) != 0 || ::fsync(secrets.get()) != 0) {
    const std::string reason = std::strerror(errno);
    ::unlinkat(secrets.get(), staging.c_str(), 0);
    fail("cannot store the key pair: " + reason);
  }
  return public_key;
}

void requireKnownHosts(std::string_view known_hosts) {
  if (known_hosts.empty() || known_hosts.size() > kMaximumSmallFileBytes || known_hosts.back() != '\n')
    throw std::invalid_argument("mirror: the confirmed host key is missing");
}

void requireConfig(const MirrorConfig& config) {
  // The parser is the one place that knows what a valid configuration is.
  static_cast<void>(parseMirrorConfig(formatMirrorConfig(config), config.project));
}

std::uint64_t parseNumber(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size()) fail("a record has an invalid number");
  return value;
}

bool parseBoolean(std::string_view text) {
  if (text == "yes") return true;
  if (text == "no") return false;
  fail("a record has an invalid yes/no value");
}

std::string parseText(std::string_view hex, std::size_t maximum) {
  const auto decoded = hexDecode(hex, maximum);
  if (!decoded || hasControlCharacter(*decoded)) fail("a record has an invalid text");
  return *decoded;
}

std::string parseObject(std::string_view text) {
  if (text.empty() || text == "-") return {};
  if (!isValidObjectId(text)) fail("a record has an invalid object id");
  return std::string(text);
}

std::string parseRef(std::string_view hex) {
  std::string ref = parseText(hex, kMaximumMirrorRefBytes);
  if (!ref.starts_with("refs/heads/") && !ref.starts_with("refs/tags/")) fail("a record names an invalid ref");
  return ref;
}

template <typename Handler>
void forEachLine(std::string_view text, Handler handler) {
  bool first = true;
  while (!text.empty()) {
    const auto newline = text.find('\n');
    if (newline == std::string_view::npos) fail("a record is incomplete");
    const auto line = text.substr(0, newline);
    text.remove_prefix(newline + 1);
    const auto equals = line.find('=');
    if (equals == std::string_view::npos) fail("a record has an invalid line");
    const auto key = line.substr(0, equals), value = line.substr(equals + 1);
    if (first) {
      if (key != "schema_version" || value != "1")
        fail("a record was written by another version of ck-git-hosting");
      first = false;
      continue;
    }
    if (!handler(key, value)) fail("a record has an unknown field: " + mirrorPrintable(key, 64));
  }
  if (first) fail("a record is empty");
}

std::vector<std::string_view> fieldsOf(std::string_view value, std::size_t expected) {
  std::vector<std::string_view> fields;
  for (;;) {
    const auto tab = value.find('\t');
    fields.push_back(value.substr(0, tab));
    if (tab == std::string_view::npos) break;
    value.remove_prefix(tab + 1);
  }
  if (fields.size() != expected) fail("a record has an invalid number of fields");
  return fields;
}

std::string orDash(const std::string& value) { return value.empty() ? "-" : value; }

template <typename Value, std::size_t Size>
std::string_view nameOf(const std::array<std::pair<Value, std::string_view>, Size>& names, Value value) {
  for (const auto& [candidate, name] : names) if (candidate == value) return name;
  return "unknown";
}

template <typename Value, std::size_t Size>
std::optional<Value> valueOf(const std::array<std::pair<Value, std::string_view>, Size>& names, std::string_view name) {
  for (const auto& [value, candidate] : names) if (candidate == name) return value;
  return std::nullopt;
}

using enum MirrorProblem;
constexpr std::array<std::pair<MirrorProblem, std::string_view>, 13> kProblems{{
    {kNone, "none"},
    {kNetwork, "network"},
    {kKeyRefused, "key-refused"},
    {kKeyReadOnly, "key-read-only"},
    {kKeyMissing, "key-missing"},
    {kHostKeyUnknown, "host-key-unknown"},
    {kHostKeyChanged, "host-key-changed"},
    {kRepositoryMissing, "repository-missing"},
    {kRepositoryReadOnly, "repository-read-only"},
    {kOtherRepository, "other-repository"},
    {kLocal, "local"},
    {kBusy, "busy"},
    {kUnknown, "unknown"},
}};

constexpr std::array<std::pair<MirrorRefState, std::string_view>, 13> kRefStates{{
    {MirrorRefState::kInSync, "in-sync"},
    {MirrorRefState::kWaiting, "waiting"},
    {MirrorRefState::kHeldBack, "held-back"},
    {MirrorRefState::kWaitingForBranch, "waiting-for-branch"},
    {MirrorRefState::kDestinationAhead, "destination-ahead"},
    {MirrorRefState::kDiverged, "diverged"},
    {MirrorRefState::kRewrittenHere, "rewritten-here"},
    {MirrorRefState::kTagMovedHere, "tag-moved-here"},
    {MirrorRefState::kTagDiffers, "tag-differs"},
    {MirrorRefState::kGoneHere, "gone-here"},
    {MirrorRefState::kGoneThere, "gone-there"},
    {MirrorRefState::kNameTaken, "name-taken"},
    {MirrorRefState::kRefused, "refused"},
}};

constexpr std::array<std::pair<MirrorCover, std::string_view>, 3> kCovers{{
    {MirrorCover::kThere, "there"},
    {MirrorCover::kHere, "here"},
    {MirrorCover::kNowhere, "nowhere"},
}};

constexpr std::array<std::pair<MirrorRefusal, std::string_view>, 6> kRefusals{{
    {MirrorRefusal::kNone, "none"},
    {MirrorRefusal::kRule, "rule"},
    {MirrorRefusal::kLargeFile, "large-file"},
    {MirrorRefusal::kSecret, "secret"},
    {MirrorRefusal::kTooMuchData, "too-much-data"},
    {MirrorRefusal::kOther, "other"},
}};

}  // namespace

// --- Addresses

namespace {

bool isAlphanumeric(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

[[noreturn]] void refuseAddress(const std::string& reason) {
  throw std::invalid_argument("the mirror address " + reason +
                              "; use user@host:path or ssh://user@host[:port]/path, for example "
                              "git@github.com:OWNER/REPOSITORY.git");
}

void requireUser(std::string_view user) {
  if (user.empty()) refuseAddress("needs a user name");
  if (user.size() > 64 || !(isAlphanumeric(static_cast<unsigned char>(user.front())) || user.front() == '_') ||
      !std::all_of(user.begin(), user.end(), [](unsigned char c) {
        return isAlphanumeric(c) || c == '_' || c == '-' || c == '.';
      })) refuseAddress("has an invalid user name (a password or token never belongs in it)");
}

void requireHost(std::string_view host) {
  if (host.empty() || host.size() > 253 || host.front() == '-' || host.front() == '.' || host.back() == '.' ||
      host.find("..") != std::string_view::npos ||
      !std::all_of(host.begin(), host.end(), [](unsigned char c) {
        return isAlphanumeric(c) || c == '-' || c == '.';
      })) refuseAddress("has an invalid host name");
}

void requirePath(std::string_view path) {
  std::string_view rest = path;
  if (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);
  while (rest.size() > 1 && rest.back() == '/') rest.remove_suffix(1);
  if (rest.empty() || path.size() > 1024) refuseAddress("names no repository");
  for (std::size_t start = 0; start <= rest.size();) {
    const auto slash = rest.find('/', start);
    const auto part = rest.substr(start, slash == std::string_view::npos ? slash : slash - start);
    // '~user' would be expanded by the other side, '-x' taken as an option.
    if (part.empty() || part == "." || part == ".." || part.front() == '-' ||
        !std::all_of(part.begin(), part.end(), [](unsigned char c) {
          return isAlphanumeric(c) || c == '_' || c == '-' || c == '.' || c == '+' || c == '@';
        })) refuseAddress("has an invalid repository path");
    if (slash == std::string_view::npos) break;
    start = slash + 1;
  }
}

std::string comparablePath(std::string_view path) {
  while (!path.empty() && path.front() == '/') path.remove_prefix(1);
  while (!path.empty() && path.back() == '/') path.remove_suffix(1);
  if (path.ends_with(".git")) path.remove_suffix(4);
  std::string result(path);
  // GitHub and most providers do not distinguish case; two mirrors that
  // differ only in it are refused rather than fighting over one repository.
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
    return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  });
  return result;
}

}  // namespace

std::string MirrorAddress::text() const {
  if (!url_form) return user + "@" + host + ":" + path;
  return "ssh://" + user + "@" + host + (port ? ":" + std::to_string(*port) : std::string()) + path;
}

std::string MirrorAddress::knownHostName() const {
  return port && *port != 22 ? "[" + host + "]:" + std::to_string(*port) : host;
}

MirrorAddress parseMirrorAddress(std::string_view text) {
  if (text.size() > 2048 || hasControlCharacter(text)) refuseAddress("is not printable text");
  MirrorAddress address;
  constexpr std::string_view kScheme = "ssh://";
  if (text.starts_with("https://") || text.starts_with("http://"))
    refuseAddress("is a web address, but mirrors use SSH with a key of their own");
  if (text.starts_with(kScheme)) {
    address.url_form = true;
    const auto rest = text.substr(kScheme.size());
    const auto slash = rest.find('/');
    if (slash == std::string_view::npos) refuseAddress("names no repository");
    auto authority = rest.substr(0, slash);
    address.path = rest.substr(slash);
    const auto at = authority.find('@');
    if (at == std::string_view::npos) refuseAddress("needs a user name");
    address.user = authority.substr(0, at);
    authority.remove_prefix(at + 1);
    const auto colon = authority.find(':');
    address.host = authority.substr(0, colon);
    if (colon != std::string_view::npos) {
      const auto digits = authority.substr(colon + 1);
      unsigned port = 0;
      const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), port);
      if (digits.empty() || error != std::errc{} || end != digits.data() + digits.size() || port == 0 || port > 65535)
        refuseAddress("has an invalid port");
      address.port = static_cast<unsigned short>(port);
    }
  } else {
    if (text.find("::") != std::string_view::npos || text.find("://") != std::string_view::npos)
      refuseAddress("uses a transport other than SSH");
    const auto colon = text.find(':');
    const auto at = text.find('@');
    if (colon == std::string_view::npos || at == std::string_view::npos || at > colon)
      refuseAddress("is not an SSH address with a user name");
    address.user = text.substr(0, at);
    address.host = text.substr(at + 1, colon - at - 1);
    address.path = text.substr(colon + 1);
  }
  requireUser(address.user);
  requireHost(address.host);
  requirePath(address.path);
  return address;
}

bool sameMirrorDestination(const MirrorAddress& left, const MirrorAddress& right) {
  return comparablePath(left.host) == comparablePath(right.host) &&
         left.port.value_or(22) == right.port.value_or(22) &&
         comparablePath(left.path) == comparablePath(right.path);
}

// --- Names

std::string_view mirrorModeName(MirrorMode mode) { return mode == MirrorMode::kPush ? "push" : "manual"; }

std::optional<MirrorMode> parseMirrorMode(std::string_view name) {
  if (name == "push") return MirrorMode::kPush;
  if (name == "manual") return MirrorMode::kManual;
  return std::nullopt;
}

std::string_view mirrorProblemName(MirrorProblem problem) { return nameOf(kProblems, problem); }
std::optional<MirrorProblem> parseMirrorProblem(std::string_view name) { return valueOf(kProblems, name); }

bool mirrorProblemIsPermanent(MirrorProblem problem) {
  return problem != kNone && problem != kNetwork && problem != kUnknown && problem != kLocal && problem != kBusy;
}

std::string_view mirrorRefStateName(MirrorRefState state) { return nameOf(kRefStates, state); }
std::optional<MirrorRefState> parseMirrorRefState(std::string_view name) { return valueOf(kRefStates, name); }

bool mirrorRefStateIsStopped(MirrorRefState state) {
  switch (state) {
    case MirrorRefState::kDiverged:
    case MirrorRefState::kRewrittenHere:
    case MirrorRefState::kTagMovedHere:
    case MirrorRefState::kTagDiffers:
    case MirrorRefState::kNameTaken:
    case MirrorRefState::kRefused: return true;
    default: return false;
  }
}

std::string_view mirrorRefusalName(MirrorRefusal refusal) { return nameOf(kRefusals, refusal); }
std::optional<MirrorRefusal> parseMirrorRefusal(std::string_view name) { return valueOf(kRefusals, name); }

std::string_view mirrorCoverName(MirrorCover cover) { return nameOf(kCovers, cover); }
std::optional<MirrorCover> parseMirrorCover(std::string_view name) { return valueOf(kCovers, name); }

bool isValidMirrorBranchPattern(std::string_view pattern) {
  std::string name(pattern);
  std::replace(name.begin(), name.end(), '*', 'x');
  return isValidBranchName(name) && isValidUtf8(name);
}

bool mirrorPatternMatches(std::string_view pattern, std::string_view branch) {
  // Greedy matching with one step back to the last '*': linear in practice
  // and never exponential, unlike a recursive matcher.
  std::size_t p = 0, b = 0, star = std::string_view::npos, resume = 0;
  while (b < branch.size()) {
    if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      resume = b;
    } else if (p < pattern.size() && pattern[p] == branch[b]) {
      ++p;
      ++b;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      b = ++resume;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

bool mirrorSelectsBranch(const MirrorConfig& config, std::string_view branch) {
  return std::any_of(config.branches.begin(), config.branches.end(),
                     [&](const std::string& pattern) { return mirrorPatternMatches(pattern, branch); });
}

const MirrorRefRecord* MirrorStatus::find(std::string_view ref) const {
  const auto found = std::find_if(refs.begin(), refs.end(), [&](const auto& record) { return record.ref == ref; });
  return found == refs.end() ? nullptr : &*found;
}

std::string mirrorPrintable(std::string_view text, std::size_t maximum) {
  std::string result;
  bool space = false;
  for (const char character : text) {
    const auto byte = static_cast<unsigned char>(character);
    if (byte <= 0x20 || byte == 0x7f) {
      space = !result.empty();
      continue;
    }
    if (space) result += ' ';
    space = false;
    result += character;
  }
  if (!isValidUtf8(result)) {
    for (char& character : result) if (static_cast<unsigned char>(character) >= 0x80) character = '?';
  }
  if (result.size() > maximum) {
    result.resize(maximum > 3 ? maximum - 3 : maximum);
    // Do not end inside a character.
    while (!result.empty() && !isValidUtf8(result)) result.pop_back();
    result += "...";
  }
  return result;
}

// --- Record formats

std::string formatMirrorConfig(const MirrorConfig& config) {
  std::string text = "schema_version=1\nproject=" + config.project + "\nid=" + config.id + "\naddress=" + config.address +
                     "\nmode=" + std::string(mirrorModeName(config.mode)) + "\ntags=" + (config.tags ? "yes" : "no") +
                     "\nstarted=" + (config.started ? "yes" : "no") +
                     "\ncreated_epoch=" + std::to_string(config.created_epoch_seconds) + "\n";
  for (const auto& branch : config.branches) text += "branch=" + hexEncode(branch) + "\n";
  for (const auto& branch : config.rewrite_branches) text += "rewrite_branch=" + hexEncode(branch) + "\n";
  return text;
}

MirrorConfig parseMirrorConfig(std::string_view text, std::string_view project) {
  MirrorConfig config;
  std::set<std::string> seen;
  forEachLine(text, [&](std::string_view key, std::string_view value) {
    if (key != "branch" && key != "rewrite_branch" && !seen.insert(std::string(key)).second)
      fail("a record repeats the field " + std::string(key));
    if (key == "project") config.project = value;
    else if (key == "id") config.id = value;
    else if (key == "address") config.address = parseMirrorAddress(value).text();
    else if (key == "mode") {
      const auto mode = parseMirrorMode(value);
      if (!mode) fail("a record has an unknown mode");
      config.mode = *mode;
    } else if (key == "tags") config.tags = parseBoolean(value);
    else if (key == "started") config.started = parseBoolean(value);
    else if (key == "created_epoch") config.created_epoch_seconds = parseNumber(value);
    else if (key == "branch") config.branches.push_back(parseText(value, 255));
    else if (key == "rewrite_branch") config.rewrite_branches.push_back(parseText(value, 255));
    else return false;
    return true;
  });
  if (seen.size() != 7 || config.project != project || !isId(config.id)) fail("the configuration is incomplete");
  if (config.branches.empty() || config.branches.size() > kMaximumBranchPatterns ||
      config.rewrite_branches.size() > kMaximumBranchPatterns ||
      !std::all_of(config.branches.begin(), config.branches.end(), isValidMirrorBranchPattern) ||
      !std::all_of(config.rewrite_branches.begin(), config.rewrite_branches.end(), isValidBranchName))
    fail("the configuration has an invalid selection of branches");
  return config;
}

std::string formatMirrorStatus(const MirrorStatus& status) {
  std::string text = "schema_version=1\nlast_check_epoch=" + std::to_string(status.last_check_epoch_seconds) +
                     "\nlast_success_epoch=" + std::to_string(status.last_success_epoch_seconds) +
                     "\nlast_push_epoch=" + std::to_string(status.last_push_epoch_seconds) +
                     "\nlast_run_epoch=" + std::to_string(status.last_run_epoch_seconds) +
                     "\nproblem=" + std::string(mirrorProblemName(status.problem)) +
                     "\nproblem_detail=" + hexEncode(status.problem_detail) +
                     "\nproblem_since_epoch=" + std::to_string(status.problem_since_epoch_seconds) +
                     "\ntaken_request=" + status.taken_request + "\ndone_request=" + status.done_request +
                     "\nrequest_note=" + hexEncode(status.request_note) + "\nleft_out=" + hexEncode(status.left_out) + "\n";
  for (const auto& record : status.refs) {
    text += "ref=" + hexEncode(record.ref) + "\t" + std::string(mirrorRefStateName(record.state)) + "\t" +
            orDash(record.here) + "\t" + orDash(record.pushed) + "\t" + orDash(record.there) + "\t" +
            orDash(record.attempt) + "\t" + orDash(record.refused) + "\t" + std::string(mirrorRefusalName(record.refusal)) +
            "\t" + std::string(mirrorCoverName(record.cover)) + "\t" + std::to_string(record.raced) + "\t" +
            std::to_string(record.since_epoch_seconds) + "\t" + hexEncode(record.detail) + "\n";
  }
  return text;
}

MirrorStatus parseMirrorStatus(std::string_view text) {
  MirrorStatus status;
  const auto id = [](std::string_view value) {
    if (!value.empty() && !isId(value)) fail("the status names an invalid request");
    return std::string(value);
  };
  forEachLine(text, [&](std::string_view key, std::string_view value) {
    if (key == "last_check_epoch") status.last_check_epoch_seconds = parseNumber(value);
    else if (key == "last_success_epoch") status.last_success_epoch_seconds = parseNumber(value);
    else if (key == "last_push_epoch") status.last_push_epoch_seconds = parseNumber(value);
    else if (key == "last_run_epoch") status.last_run_epoch_seconds = parseNumber(value);
    else if (key == "problem") {
      const auto problem = parseMirrorProblem(value);
      if (!problem) fail("the status has an unknown problem");
      status.problem = *problem;
    } else if (key == "problem_detail") status.problem_detail = parseText(value, kMaximumDetailBytes);
    else if (key == "problem_since_epoch") status.problem_since_epoch_seconds = parseNumber(value);
    else if (key == "taken_request") status.taken_request = id(value);
    else if (key == "done_request") status.done_request = id(value);
    else if (key == "request_note") status.request_note = parseText(value, kMaximumDetailBytes);
    else if (key == "left_out") status.left_out = parseText(value, kMaximumDetailBytes);
    else if (key == "ref") {
      const auto fields = fieldsOf(value, 12);
      MirrorRefRecord record;
      record.ref = parseRef(fields[0]);
      const auto state = parseMirrorRefState(fields[1]);
      const auto refusal = parseMirrorRefusal(fields[7]);
      const auto cover = parseMirrorCover(fields[8]);
      const auto raced = parseNumber(fields[9]);
      if (!state || !refusal || !cover || raced > 1000) fail("the status has an unknown state");
      record.state = *state;
      record.here = parseObject(fields[2]);
      record.pushed = parseObject(fields[3]);
      record.there = parseObject(fields[4]);
      record.attempt = parseObject(fields[5]);
      record.refused = parseObject(fields[6]);
      record.refusal = *refusal;
      record.cover = *cover;
      record.raced = static_cast<unsigned>(raced);
      record.since_epoch_seconds = parseNumber(fields[10]);
      record.detail = parseText(fields[11], kMaximumDetailBytes);
      status.refs.push_back(std::move(record));
    } else return false;
    return true;
  });
  return status;
}

std::string formatMirrorRequest(const MirrorRequest& request) {
  std::string text = "schema_version=1\nid=" + request.id + "\nepoch=" + std::to_string(request.epoch_seconds) + "\n";
  for (const auto& [ref, object] : request.approved) text += "approved=" + hexEncode(ref) + "\t" + object + "\n";
  if (request.replace)
    text += "replace=" + hexEncode(request.replace->ref) + "\t" + orDash(request.replace->there) + "\t" +
            orDash(request.replace->here) + "\n";
  return text;
}

MirrorRequest parseMirrorRequest(std::string_view text) {
  MirrorRequest request;
  forEachLine(text, [&](std::string_view key, std::string_view value) {
    if (key == "id") request.id = value;
    else if (key == "epoch") request.epoch_seconds = parseNumber(value);
    else if (key == "approved") {
      const auto fields = fieldsOf(value, 2);
      auto object = parseObject(fields[1]);
      if (object.empty()) fail("an order approves nothing");
      request.approved.insert_or_assign(parseRef(fields[0]), std::move(object));
    } else if (key == "replace" && !request.replace) {
      const auto fields = fieldsOf(value, 3);
      request.replace = MirrorRequest::Replace{parseRef(fields[0]), parseObject(fields[1]), parseObject(fields[2])};
    } else return false;
    return true;
  });
  if (!isId(request.id)) fail("an order has no id");
  return request;
}

// --- Files

fs::path mirrorDirectory(const fs::path& state_root, std::string_view project) {
  requireName(project);
  return state_root / "projects" / std::string(project) / kDirectory;
}

std::vector<std::string> listMirrors(const fs::path& state_root) {
  std::vector<std::string> result;
  const Descriptor root = openStateRoot(state_root);
  const Descriptor projects = openDirectoryAt(root.get(), "projects");
  if (!projects) return result;
  for (const auto& name : entriesOf(projects.get())) {
    if (!isValidProjectName(name)) continue;
    struct stat status {};
    const std::string relative = name + "/" + std::string(kDirectory) + "/" + std::string(kConfigFile);
    if (::fstatat(projects.get(), relative.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) result.push_back(name);
  }
  return result;
}

std::optional<MirrorConfig> loadMirrorConfig(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  if (!directory) return std::nullopt;
  const auto text = readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes);
  if (!text) return std::nullopt;
  return parseMirrorConfig(*text, project);
}

MirrorStatus loadMirrorStatus(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  const auto text = directory ? readFileAt(directory.get(), kStatusFile, kMaximumStatusBytes) : std::nullopt;
  return text ? parseMirrorStatus(*text) : MirrorStatus{};
}

std::optional<MirrorRequest> loadMirrorRequest(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  const auto text = directory ? readFileAt(directory.get(), kRequestFile, kMaximumRequestBytes) : std::nullopt;
  if (!text) return std::nullopt;
  return parseMirrorRequest(*text);
}

std::string readMirrorProgress(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  return directory ? mirrorPrintable(readFileAt(directory.get(), kProgressFile, 4096).value_or("")) : std::string();
}

std::string readMirrorPublicKey(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  return directory ? mirrorPrintable(readFileAt(directory.get(), kPublicKeyFile, kMaximumSmallFileBytes).value_or(""), 4096)
                   : std::string();
}

fs::path mirrorKeyPath(const fs::path& state_root, std::string_view project) {
  requireName(project);
  return state_root / kSecretsDirectory / keyFileName(project);
}

bool mirrorHasKey(const fs::path& state_root, std::string_view project) {
  requireName(project);
  const Descriptor secrets = openDirectoryAt(openStateRoot(state_root).get(), kSecretsDirectory);
  struct stat status {};
  return secrets && ::fstatat(secrets.get(), keyFileName(project).c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 &&
         S_ISREG(status.st_mode) && status.st_uid == ::geteuid() && (status.st_mode & 0077) == 0;
}

namespace {

// Builds the complete directory of a new mirror beside the final name and
// moves it into place in one step, so that no half-made mirror is ever seen.
// The caller holds both locks; `project` is the open metadata directory.
void installMirror(const MirrorPaths& paths, int root, int repository, int project, const MirrorConfig& config,
                   std::string_view known_hosts) {
  removeDirectoryAt(project, kNewDirectory);
  // Before the new key replaces the old one: a crash in between must not
  // leave the old destination with a key it does not know.
  removeDirectoryAt(project, kDirectory);
  {
    const Descriptor directory = ensureDirectoryAt(project, kNewDirectory);
    replaceFileAt(directory.get(), kPublicKeyFile, makeKeyPair(paths.state_root, root, config.project));
    replaceFileAt(directory.get(), kKnownHostsFile, known_hosts);
    replaceFileAt(directory.get(), kProgressFile, std::string(kProgressBytes, ' '));
    replaceFileAt(directory.get(), kLockFile, "");
    replaceFileAt(directory.get(), kStatusFile, formatMirrorStatus({}));
    replaceFileAt(directory.get(), kConfigFile, formatMirrorConfig(config));
  }
  replaceFileAt(repository, kBindingFile, config.id + "\n", 0640);
  if (::renameat(project, std::string(kNewDirectory).c_str(), project, std::string(kDirectory).c_str()) != 0 ||
      ::fsync(project) != 0) fail("cannot install the mirror: " + std::string(std::strerror(errno)));
}

Descriptor requireRepository(const fs::path& repo_root, std::string_view project) {
  Descriptor repository = openRepository(repo_root, project);
  if (!repository) fail("no hosted project named " + std::string(project));
  return repository;
}

Descriptor requireMirror(int root, std::string_view project) {
  Descriptor directory = openMirrorDirectory(root, project);
  if (!directory || !readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes))
    fail("the project " + std::string(project) + " has no mirror");
  return directory;
}

}  // namespace

MirrorConfig createMirror(const MirrorPaths& paths, MirrorConfig config, std::string_view known_hosts) {
  requireName(config.project);
  requireKnownHosts(known_hosts);
  config.id = randomId();
  config.started = false;
  config.created_epoch_seconds = now();
  requireConfig(config);
  const Descriptor lifecycle = lockRepositoryRoot(validatedRepositoryRoot(paths.repo_root));
  const Descriptor repository = requireRepository(paths.repo_root, config.project);
  const Descriptor root = lockStateRoot(paths.state_root);
  const Descriptor projects = ensureDirectoryAt(root.get(), "projects");
  const Descriptor project = ensureDirectoryAt(projects.get(), config.project);
  if (const Descriptor existing = openDirectoryAt(project.get(), kDirectory);
      existing && readFileAt(existing.get(), kConfigFile, kMaximumConfigBytes))
    fail("the project " + config.project + " already has a mirror; `ckgit-admin mirror change` changes it");
  installMirror(paths, root.get(), repository.get(), project.get(), config, known_hosts);
  return config;
}

void updateMirror(const MirrorPaths& paths, const MirrorConfig& before, const MirrorConfig& requested,
                  const std::optional<std::string>& known_hosts) {
  requireConfig(requested);
  MirrorConfig config = requested;
  const Descriptor lifecycle = lockRepositoryRoot(validatedRepositoryRoot(paths.repo_root));
  const Descriptor repository = requireRepository(paths.repo_root, config.project);
  const Descriptor root = lockStateRoot(paths.state_root);
  const Descriptor directory = requireMirror(root.get(), config.project);
  const auto current = parseMirrorConfig(*readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes), config.project);
  if (current.id != config.id || formatMirrorConfig(current) != formatMirrorConfig(before))
    fail("the mirror was changed at the same time, and nothing was changed now; repeat the command");
  if (current.address != config.address) {
    if (!known_hosts) throw std::invalid_argument("mirror: a new address needs a confirmed host key");
    requireKnownHosts(*known_hosts);
    config.id = randomId();
    config.started = false;
    config.created_epoch_seconds = now();
    const Descriptor project = openProjectDirectory(root.get(), config.project);
    installMirror(paths, root.get(), repository.get(), project.get(), config, *known_hosts);
    return;
  }
  if (known_hosts) replaceFileAt(directory.get(), kKnownHostsFile, *known_hosts);
  replaceFileAt(directory.get(), kConfigFile, formatMirrorConfig(config));
}

void renewMirrorKey(const MirrorPaths& paths, std::string_view project) {
  requireName(project);
  const Descriptor lifecycle = lockRepositoryRoot(validatedRepositoryRoot(paths.repo_root));
  const Descriptor repository = requireRepository(paths.repo_root, project);
  const Descriptor root = lockStateRoot(paths.state_root);
  const Descriptor directory = requireMirror(root.get(), project);
  auto config = parseMirrorConfig(*readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes), project);
  // Another id first: a run that still uses the old key ends itself, and a
  // crash in between leaves a mirror that is not started.
  config.id = randomId();
  config.started = false;
  replaceFileAt(directory.get(), kConfigFile, formatMirrorConfig(config));
  replaceFileAt(directory.get(), kPublicKeyFile, makeKeyPair(paths.state_root, root.get(), project));
  // Files a restored backup may lack.
  struct stat status {};
  if (::fstatat(directory.get(), std::string(kLockFile).c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0)
    replaceFileAt(directory.get(), kLockFile, "");
  replaceFileAt(repository.get(), kBindingFile, config.id + "\n", 0640);
}

void replaceMirrorKnownHosts(const MirrorPaths& paths, const MirrorConfig& mirror, std::string_view known_hosts) {
  requireName(mirror.project);
  requireKnownHosts(known_hosts);
  const Descriptor root = lockStateRoot(paths.state_root);
  const Descriptor directory = requireMirror(root.get(), mirror.project);
  // Another id: perhaps with another address, whose host nobody confirmed.
  if (parseMirrorConfig(*readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes), mirror.project).id != mirror.id)
    fail("the mirror was changed at the same time, and nothing was changed now; repeat the command");
  replaceFileAt(directory.get(), kKnownHostsFile, known_hosts);
}

bool removeMirror(const MirrorPaths& paths, std::string_view project) {
  requireName(project);
  std::string id;
  {
    const Descriptor lifecycle = lockRepositoryRoot(validatedRepositoryRoot(paths.repo_root));
    const Descriptor root = lockStateRoot(paths.state_root);
    const Descriptor directory = openMirrorDirectory(root.get(), project);
    if (!directory) return false;
    if (const auto text = readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes)) {
      try { id = parseMirrorConfig(*text, project).id; } catch (const std::exception&) { /* removed all the same */ }
    }
    // Without its configuration the mirror no longer exists for anybody, and
    // a transfer in progress ends itself within a second or two.
    if (::unlinkat(directory.get(), std::string(kConfigFile).c_str(), 0) != 0 && errno != ENOENT)
      fail("cannot remove the configuration: " + std::string(std::strerror(errno)));
    if (::fsync(directory.get()) != 0) fail("cannot store the removal of the mirror");
    removeMirrorKey(root.get(), project);
    if (const Descriptor repository = openRepository(paths.repo_root, project);
        repository && !id.empty() && readBinding(repository.get()) == id)
      ::unlinkat(repository.get(), std::string(kBindingFile).c_str(), 0);
  }
  for (unsigned attempt = 0;; ++attempt) {
    const Descriptor directory = openMirrorDirectory(paths.state_root, project);
    if (!directory) return true;
    const Descriptor lock(::openat(directory.get(), std::string(kLockFile).c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC));
    if (!lock || ::flock(lock.get(), LOCK_EX | LOCK_NB) == 0) break;
    if (attempt == 300) fail("the mirror is switched off, but its transfer did not stop within 30 seconds; "
                             "repeat the command to remove the rest");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  const Descriptor root = lockStateRoot(paths.state_root);
  const Descriptor directory = openProjectDirectory(root.get(), project);
  if (!directory) return true;
  // Another command may have made a new mirror meanwhile; that one stays.
  if (const Descriptor mirror = openDirectoryAt(directory.get(), kDirectory);
      mirror && !readFileAt(mirror.get(), kConfigFile, kMaximumConfigBytes))
    removeDirectoryAt(directory.get(), kDirectory);
  return true;
}

void removeMirrorKey(int state_root, std::string_view project) {
  requireName(project);
  const Descriptor secrets = openDirectoryAt(state_root, kSecretsDirectory);
  if (!secrets) return;
  if (::unlinkat(secrets.get(), keyFileName(project).c_str(), 0) != 0) {
    if (errno == ENOENT) return;
    fail("cannot remove the private key: " + std::string(std::strerror(errno)));
  }
  if (::fsync(secrets.get()) != 0) fail("cannot store the removal of the private key");
}

bool mirrorBelongsToRepository(const fs::path& repo_root, const MirrorConfig& config) {
  const Descriptor repository = openRepository(repo_root, config.project);
  return repository && readBinding(repository.get()) == config.id;
}

bool saveMirrorStatus(const fs::path& state_root, std::string_view project, std::string_view mirror_id,
                      const MirrorStatus& status, const std::function<bool()>& should_continue) {
  requireName(project);
  const std::string text = formatMirrorStatus(status);
  if (text.size() > kMaximumStatusBytes) fail("the project has too many refs for a mirror");
  // The parser is the one place that knows what can be read again. A status
  // that cannot would switch the mirror off for good.
  static_cast<void>(parseMirrorStatus(text));
  const Descriptor root = openStateRoot(state_root);
  if (!lockDescriptor(root.get(), should_continue)) return false;
  const Descriptor directory = openMirrorDirectory(root.get(), project);
  if (!directory) return false;
  const auto config = readFileAt(directory.get(), kConfigFile, kMaximumConfigBytes);
  if (!config || parseMirrorConfig(*config, project).id != mirror_id) return false;
  replaceFileAt(directory.get(), kStatusFile, text);
  return true;
}

void saveMirrorRequest(const fs::path& state_root, std::string_view project, MirrorRequest& request) {
  requireName(project);
  request.id = randomId();
  request.epoch_seconds = now();
  const std::string text = formatMirrorRequest(request);
  static_cast<void>(parseMirrorRequest(text));
  const Descriptor root = lockStateRoot(state_root);
  replaceFileAt(requireMirror(root.get(), project).get(), kRequestFile, text);
}

void writeMirrorProgress(const fs::path& state_root, std::string_view project, std::string_view text) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  if (!directory) return;
  // In place and never created: see createMirror() and the backup, which
  // copies files that must not disappear meanwhile.
  const Descriptor file(::openat(directory.get(), std::string(kProgressFile).c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!file) return;
  std::string line = mirrorPrintable(text, kProgressBytes);
  line.resize(kProgressBytes, ' ');
  static_cast<void>(::pwrite(file.get(), line.data(), line.size(), 0) == static_cast<ssize_t>(line.size()));
}

// --- Run lock

MirrorRunLock::~MirrorRunLock() { if (descriptor_ >= 0) ::close(descriptor_); }
MirrorRunLock::MirrorRunLock(MirrorRunLock&& other) noexcept : descriptor_(other.descriptor_) { other.descriptor_ = -1; }
MirrorRunLock& MirrorRunLock::operator=(MirrorRunLock&& other) noexcept {
  if (this != &other) {
    if (descriptor_ >= 0) ::close(descriptor_);
    descriptor_ = other.descriptor_;
    other.descriptor_ = -1;
  }
  return *this;
}

MirrorRunLock MirrorRunLock::tryAcquire(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  if (!directory) return {};
  Descriptor file(::openat(directory.get(), std::string(kLockFile).c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC));
  if (!file) return {};
  // isHeld() of a reader takes the lock for a moment, so one failure says little.
  for (unsigned attempt = 0; ::flock(file.get(), LOCK_EX | LOCK_NB) != 0; ++attempt) {
    if ((errno != EINTR && errno != EWOULDBLOCK) || attempt == 20) return {};
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return MirrorRunLock(file.release());
}

bool MirrorRunLock::isHeld(const fs::path& state_root, std::string_view project) {
  const Descriptor directory = openMirrorDirectory(state_root, project);
  if (!directory) return false;
  const Descriptor file(::openat(directory.get(), std::string(kLockFile).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  return file && ::flock(file.get(), LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
}

}  // namespace ckgit
