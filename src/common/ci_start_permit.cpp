// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/ci_start_permit.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ckgit/ci_dependency_store.hpp"
#include "ckgit/ci_store.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

struct Fd {
  int fd = -1;
  explicit Fd(int v) : fd(v) {}
  ~Fd() {
    if (fd >= 0) ::close(fd);
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
};

[[noreturn]] void fail(const std::string& msg) { throw std::runtime_error("ci start permit: " + msg); }

std::uint64_t effectiveNow(std::uint64_t supplied) {
  if (supplied != 0) return supplied;
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

void lockDir(int fd, int op) {
  while (::flock(fd, op) != 0) {
    if (errno == EINTR) continue;
    fail("could not lock permits directory");
  }
}

int openOrCreatePrivateDir(int parent, const char* name) {
  if (::mkdirat(parent, name, 0700) != 0 && errno != EEXIST) {
    fail(std::string("could not create directory ") + name);
  }
  const int fd = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) fail(std::string("could not open directory ") + name);
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 0077) != 0) {
    ::close(fd);
    fail(std::string("directory permissions invalid for ") + name);
  }
  return fd;
}

std::string randomNonce32() {
  Fd urandom(::open("/dev/urandom", O_RDONLY | O_CLOEXEC));
  if (urandom.fd < 0) fail("could not open /dev/urandom");
  unsigned char bytes[16] = {};
  std::size_t got = 0;
  while (got < sizeof(bytes)) {
    const ssize_t n = ::read(urandom.fd, bytes + got, sizeof(bytes) - got);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) fail("could not read random nonce");
    got += static_cast<std::size_t>(n);
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (unsigned char b : bytes) {
    out.push_back(kHex[(b >> 4) & 0x0f]);
    out.push_back(kHex[b & 0x0f]);
  }
  return out;
}

std::optional<std::string> readPrivateFileAt(int dir_fd, const std::string& name) {
  Fd file(::openat(dir_fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (file.fd < 0) {
    if (errno == ENOENT) return std::nullopt;
    fail("could not open permit record");
  }
  struct stat st {};
  if (::fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
      (st.st_mode & 0077) != 0 || st.st_size < 0 || st.st_size > 8192) {
    fail("permit record is invalid");
  }
  std::string out(static_cast<std::size_t>(st.st_size), '\0');
  std::size_t off = 0;
  while (off < out.size()) {
    const ssize_t n = ::read(file.fd, out.data() + off, out.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) fail("could not read permit record");
    off += static_cast<std::size_t>(n);
  }
  return out;
}

void writePrivateFileAtomicAt(int dir_fd, const std::string& name, std::string_view content) {
  const std::string tmp = "." + name + ".tmp." + std::to_string(::getpid());
  Fd file(::openat(dir_fd, tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (file.fd < 0) fail("could not create temporary permit file");
  std::size_t off = 0;
  while (off < content.size()) {
    const ssize_t n = ::write(file.fd, content.data() + off, content.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      ::unlinkat(dir_fd, tmp.c_str(), 0);
      fail("could not write permit file");
    }
    off += static_cast<std::size_t>(n);
  }
  if (::fchmod(file.fd, 0600) != 0 || ::fsync(file.fd) != 0) {
    ::unlinkat(dir_fd, tmp.c_str(), 0);
    fail("could not sync permit file");
  }
  ::close(file.fd);
  file.fd = -1;
  if (::renameat(dir_fd, tmp.c_str(), dir_fd, name.c_str()) != 0) {
    ::unlinkat(dir_fd, tmp.c_str(), 0);
    fail("could not commit permit file");
  }
  (void)::fsync(dir_fd);
}

std::map<std::string, std::string> parseKeyValues(std::string_view text) {
  std::map<std::string, std::string> kv;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line =
        nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? text.size() : nl + 1;
    if (line.empty()) continue;
    const std::size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    kv[std::string(line.substr(0, eq))] = std::string(line.substr(eq + 1));
  }
  return kv;
}

std::string serializePermitRecord(const CiDependencyStartPermit& permit, bool consumed) {
  std::ostringstream out;
  out << "schema_version=1\n"
      << "consumed=" << (consumed ? "1" : "0") << "\n"
      << formatCiDependencyStartPermit(permit);
  return out.str();
}

}  // namespace

CiDependencyStartPermit issueCiDependencyStartPermit(
    const std::filesystem::path& state_root,
    std::string_view runner,
    std::string_view job_id,
    std::string_view lease_token,
    std::string_view inventory_sha256,
    std::string_view platform,
    std::string_view architecture,
    std::uint64_t now_epoch_seconds,
    std::uint64_t lifetime_seconds) {
  if (!isValidClientId(runner) || !isValidCiId(job_id) || !isValidSha256Hex(inventory_sha256)) {
    fail("invalid runner, job id, or inventory digest");
  }
  if (lease_token.size() != 32) fail("invalid lease token");
  for (unsigned char c : lease_token) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) fail("invalid lease token");
  }
  if ((platform != "windows" && platform != "macos" && platform != "linux") ||
      (architecture != "x64" && architecture != "arm64")) {
    fail("invalid platform or architecture");
  }
  if (lifetime_seconds == 0 || lifetime_seconds > kMaximumCiDependencyPermitLifetimeSeconds) {
    fail("invalid permit lifetime");
  }

  const std::uint64_t now = effectiveNow(now_epoch_seconds);
  const std::string lease_sha = sha256Hex(lease_token);
  CiDependencyStartPermit permit;

  // Validate active lease atomically, then enter the dependency review lock so
  // issuance is linearized with any concurrent approval revocation.
  const bool leased = withLiveCiClaim(
      state_root, job_id, runner, lease_token,
      [&](const CiClaim& claim) {
        if (claim.job.dependency_lock_sha256.empty()) {
          fail("job does not declare a dependency lock");
        }
        withApprovedCiDependencyReview(
            state_root, claim.job.project_name, claim.job.dependency_lock_sha256,
            claim.job.commit_id, platform, architecture,
            [&](const CiDependencyRequest& review) {
              const std::filesystem::path root = validatedMetadataRoot(state_root);
              Fd root_fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
              if (root_fd.fd < 0) fail("could not open state root");
              Fd ci_fd(openOrCreatePrivateDir(root_fd.fd, "ci"));
              Fd permits_fd(openOrCreatePrivateDir(ci_fd.fd, "permits"));
              lockDir(permits_fd.fd, LOCK_EX);

              const std::string filename = std::string(job_id) + ".ini";
              if (const auto existing = readPrivateFileAt(permits_fd.fd, filename)) {
                const auto kv = parseKeyValues(*existing);
                const auto it_attempt = kv.find("attempt");
                const auto it_lease = kv.find("lease_sha256");
                if (it_attempt != kv.end() && it_lease != kv.end() &&
                    it_attempt->second == std::to_string(claim.job.attempt) &&
                    it_lease->second == lease_sha) {
                  fail("permit already issued for this lease and attempt");
                }
              }

              permit.project = claim.job.project_name;
              permit.commit = claim.job.commit_id;
              permit.lock_sha256 = claim.job.dependency_lock_sha256;
              permit.inventory_sha256 = std::string(inventory_sha256);
              permit.platform = review.lock.platform;
              permit.architecture = review.lock.architecture;
              permit.abi = review.lock.abi;
              permit.job_id = claim.job.job_id;
              permit.lease_sha256 = lease_sha;
              permit.nonce = randomNonce32();
              permit.attempt = claim.job.attempt;
              permit.issued_epoch = now;
              permit.expires_epoch = now + lifetime_seconds;

              writePrivateFileAtomicAt(permits_fd.fd, filename, serializePermitRecord(permit, false));
            });
      });
  if (!leased) fail("active lease not held by runner");
  return permit;
}

void consumeCiDependencyStartPermit(
    const std::filesystem::path& state_root,
    const CiDependencyStartPermit& permit,
    std::uint64_t now_epoch_seconds) {
  const std::uint64_t now = effectiveNow(now_epoch_seconds);
  if (!ciDependencyStartPermitValidAt(permit, now)) {
    fail("permit is invalid or expired");
  }
  // Linearize consumption against the review lock so a revocation committed
  // before consumption always blocks execution.
  withApprovedCiDependencyReview(
      state_root, permit.project, permit.lock_sha256, permit.commit,
      permit.platform, permit.architecture,
      [&](const CiDependencyRequest& review) {
        if (review.lock.abi != permit.abi) fail("permit ABI mismatch");
        const std::filesystem::path root = validatedMetadataRoot(state_root);
        Fd root_fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (root_fd.fd < 0) fail("could not open state root");
        Fd ci_fd(openOrCreatePrivateDir(root_fd.fd, "ci"));
        Fd permits_fd(openOrCreatePrivateDir(ci_fd.fd, "permits"));
        lockDir(permits_fd.fd, LOCK_EX);

        const std::string filename = permit.job_id + ".ini";
        const auto raw = readPrivateFileAt(permits_fd.fd, filename);
        if (!raw.has_value()) fail("permit record not found");
        const auto kv = parseKeyValues(*raw);
        auto get = [&](const char* key) -> std::string {
          const auto it = kv.find(key);
          return it == kv.end() ? std::string() : it->second;
        };
        if (get("schema_version") != "1") fail("unsupported permit record schema");
        if (get("consumed") != "0") fail("dependency start permit already consumed");
        if (get("project") != permit.project ||
            get("commit") != permit.commit ||
            get("lock_sha256") != permit.lock_sha256 ||
            get("inventory_sha256") != permit.inventory_sha256 ||
            get("platform") != permit.platform ||
            get("architecture") != permit.architecture ||
            get("abi") != permit.abi ||
            get("job_id") != permit.job_id ||
            get("lease_sha256") != permit.lease_sha256 ||
            get("nonce") != permit.nonce ||
            get("attempt") != std::to_string(permit.attempt) ||
            get("issued") != std::to_string(permit.issued_epoch) ||
            get("expires") != std::to_string(permit.expires_epoch)) {
          fail("permit contents do not match server record");
        }
        writePrivateFileAtomicAt(permits_fd.fd, filename, serializePermitRecord(permit, true));
      });
}

void verifyConsumedCiDependencyStartPermit(
    const std::filesystem::path& state_root,
    std::string_view job_id,
    std::string_view lease_token,
    unsigned attempt,
    std::string_view expected_lock_sha256) {
  if (!isValidCiId(job_id) || !isValidSha256Hex(expected_lock_sha256)) {
    fail("invalid job id or dependency lock digest");
  }
  if (lease_token.size() != 32) fail("invalid lease token");
  for (unsigned char c : lease_token) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) fail("invalid lease token");
  }
  const std::string lease_sha = sha256Hex(lease_token);
  const std::filesystem::path root = validatedMetadataRoot(state_root);
  Fd root_fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (root_fd.fd < 0) fail("could not open state root");
  Fd ci_fd(openOrCreatePrivateDir(root_fd.fd, "ci"));
  Fd permits_fd(openOrCreatePrivateDir(ci_fd.fd, "permits"));
  lockDir(permits_fd.fd, LOCK_SH);

  const std::string filename = std::string(job_id) + ".ini";
  const auto raw = readPrivateFileAt(permits_fd.fd, filename);
  if (!raw.has_value()) fail("missing dependency start permit for job");
  const auto kv = parseKeyValues(*raw);
  auto get = [&](const char* key) -> std::string {
    const auto it = kv.find(key);
    return it == kv.end() ? std::string() : it->second;
  };
  if (get("schema_version") != "1") fail("unsupported permit record schema");
  if (get("consumed") != "1") fail("dependency start permit was not consumed");
  if (get("job_id") != job_id ||
      get("lease_sha256") != lease_sha ||
      get("attempt") != std::to_string(attempt) ||
      get("lock_sha256") != expected_lock_sha256) {
    fail("consumed dependency start permit does not match active job lease");
  }
}

}  // namespace ckgit
