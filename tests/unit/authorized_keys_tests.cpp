// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Registering a device key: what lands in the authorized_keys file, what is
// refused, and that a refusal or a failure never changes the file.

#include "ckgit/authorized_keys.hpp"
#include "ckgit/server_doctor.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("authorized keys: " + message);
}

std::string read(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write(const std::filesystem::path& path, const std::string& content) {
  std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
}

mode_t modeOf(const std::filesystem::path& path) {
  struct stat status {};
  require(::stat(path.c_str(), &status) == 0, "cannot stat " + path.string());
  return status.st_mode & 07777;
}

std::size_t entriesIn(const std::filesystem::path& directory) {
  return static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(directory), {}));
}

struct Fixture {
  std::filesystem::path root;
  Fixture() {
    const char* temporary = std::getenv("TMPDIR");
    require(temporary != nullptr && *temporary != '\0', "TMPDIR must be explicitly selected");
    std::string pattern = (std::filesystem::path(temporary) / "authkeys-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "fixture creation failed");
    root = pattern;
  }
  ~Fixture() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};

// Real keys made by ssh-keygen, with the fingerprints it prints for them.
const std::string kFirst =
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIIFDV+dCNEqDZVwYyffKjNjQ7pokRyBBglQ2G10KGSMR user@example.test\n";
const std::string kFirstPrint = "SHA256:toHc4w5BqsO9xnMyUNuBgZD6GYWvre6y01QmjQW/f9Y";
const std::string kSecond =
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIB1l+MUNbE7OdfIIhifFejAdjQnXhAv0qAsKzriy4xZ6 user@example.test\n";
const std::string kEcdsa =
    "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBAz0bKP2aZ0MNclAqO75SYFUAxPr"
    "VVhGF4ERG1bm0Jn9cZDIZMJRlkNhmui39/NCv/Hg5C9UNfi6pC3CyVUGTP0= user@example.test"
    "\n";
const std::string kRsa =
    "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQC/fHSa3US7ISAGdCG/sSWKzHB3i2zob1kPPHtlR2l3eGiCAAQzawuijl1iDDaw"
    "bLam5oDDAj3ZOkIUZb5Vh3DLbB9hF6kJQd8hQSLqfpJ2CSxVRFN388CVxuj/ZVZsLHyXNuCW3vKXoc6hqSAQ683Ipsg+CTClHVmk"
    "SfTpzU6JtqIRsyz7N8Ba6o6V145DFyM1DlsjInz+fnyrjXF37BK1up+Oul6NzUZx7Ed9q0BJSFIJvGrEH/BlfHoeNmgJSU9ynEIM"
    "eUvUutSwMuahk72wFCsHSjedJEUqoNIsl351yXFmvjv98pI/WKK+KqBlk4wGVFbdrBBSiISE8xi3R4mB user@example.test"
    "\n";

const ckgit::ForcedCommandLayout kLayout{"/usr/bin/ck-git-shell", "/srv/ck-git-hosting/repos",
                                         "/run/ck-git-hosting/control.sock", "/var/lib/ck-git-hosting/state"};

std::string line(const std::string& client, const std::string& key) {
  return ckgit::renderAuthorizedKeyLine(client, key, kLayout);
}

// The message of the refusal, which must leave the file and its directory alone.
std::string refusal(const std::filesystem::path& file, const std::string& new_line, const std::string& message) {
  const bool existed = std::filesystem::exists(file);
  const std::string before = existed ? read(file) : std::string();
  std::string reason;
  try {
    static_cast<void>(ckgit::installAuthorizedKeyLine(file, new_line));
  } catch (const std::exception& error) {
    reason = error.what();
  }
  require(!reason.empty(), message);
  require(std::filesystem::exists(file) == existed && (!existed || read(file) == before),
          message + ": the file changed all the same");
  if (existed) {
    for (const auto& entry : std::filesystem::directory_iterator(file.parent_path())) {
      require(entry.path().filename().string().front() != '.', message + ": a temporary file was left behind");
    }
  }
  return reason;
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void testKeyData() {
  for (const auto& key : {kFirst, kSecond, kEcdsa, kRsa}) {
    require(contains(line("laptop", key), key.substr(0, key.rfind(' '))), "a real key is taken over unchanged");
  }
  const auto rejected = [](const std::string& key) {
    try {
      static_cast<void>(line("laptop", key));
    } catch (const std::exception&) {
      return true;
    }
    return false;
  };
  // Cut off in multiples of four characters it is valid base64, but no key.
  const std::string data = kFirst.substr(0, kFirst.rfind(' '));
  for (std::size_t cut = 4; cut <= 40; cut += 4) {
    require(rejected(data.substr(0, data.size() - cut) + "\n"), "a cut-off key is refused");
  }
  require(rejected(data + "AAAA\n"), "a key with trailing data is refused");
  require(rejected("ssh-rsa" + data.substr(data.find(' ')) + "\n"), "a key under another type's name is refused");
}

void testInstall() {
  Fixture fixture;
  const auto file = fixture.root / "authorized_keys";

  // The first key creates the file, readable by the account sshd checks.
  const ::mode_t old_mask = ::umask(0077);
  auto result = ckgit::installAuthorizedKeyLine(file, line("laptop", kFirst));
  ::umask(old_mask);
  require(result.added && result.line_number == 1 && read(file) == line("laptop", kFirst), "the first key is written");
  require(result.fingerprint == kFirstPrint, "the fingerprint is ssh-keygen's: " + result.fingerprint);
  require(modeOf(file) == 0644, "a new file can be read by the service account whatever the umask");

  // The same request again changes nothing and is no error.
  result = ckgit::installAuthorizedKeyLine(file, line("laptop", kFirst));
  require(!result.added && result.line_number == 1 && read(file) == line("laptop", kFirst), "repeating is harmless");

  // Comments, foreign entries and a last line without its newline survive.
  const std::string kept = "# kept by the administrator\n\n" + line("laptop", kFirst);
  write(file, kept.substr(0, kept.size() - 1));
  ::chmod(file.c_str(), 0664);
  result = ckgit::installAuthorizedKeyLine(file, line("desktop", kSecond));
  require(result.added && result.line_number == 4 && read(file) == kept + line("desktop", kSecond),
          "a file without a final newline does not swallow the new entry");
  require((modeOf(file) & 0022) == 0, "sshd ignores a file others can write, so that permission is dropped");
  require(ckgit::inspectAuthorizedKeysFile(file).size() == 2, "both devices are listed");

  // Neither a key nor a client ID may be used twice.
  std::string reason = refusal(file, line("tablet", kSecond), "a key registered for another device is refused");
  require(contains(reason, "line 4") && contains(reason, "desktop"), "the refusal names the entry: " + reason);
  reason = refusal(file, line("laptop", kEcdsa), "a client ID with another key is refused");
  require(contains(reason, "line 3") && contains(reason, "laptop"), "the refusal names the entry: " + reason);
  auto moved = kLayout;
  moved.repo_root = "/mnt/disk/repos";
  static_cast<void>(refusal(file, ckgit::renderAuthorizedKeyLine("laptop", kFirst, moved),
                            "the same device with other paths is refused rather than registered twice"));
  // The restriction an administrator added by hand is not dropped silently.
  write(file, "from=\"192.168.1.0/24\"," + line("laptop", kFirst));
  static_cast<void>(refusal(file, line("laptop", kFirst), "an entry with further options is left alone"));

  // Only one complete line can be installed.
  for (const std::string& bad : {std::string(), std::string("# comment\n"), line("laptop", kFirst) + line("b", kSecond),
                                 line("tablet", kEcdsa).substr(0, 40)}) {
    static_cast<void>(refusal(file, bad, "anything but one line is refused"));
  }
}

void testUnsafeTargets() {
  Fixture fixture;
  const std::string added = line("laptop", kFirst);
  std::string reason = refusal(fixture.root / "absent" / "authorized_keys", added, "a missing directory is refused");
  require(contains(reason, "absent"), "the message names the directory: " + reason);

  const auto real = fixture.root / "real";
  write(real, "");
  const auto link = fixture.root / "link";
  std::filesystem::create_symlink(real, link);
  static_cast<void>(refusal(link, added, "a symbolic link is refused"));
  require(read(real).empty() && std::filesystem::is_symlink(link), "the link and its target are untouched");

  std::filesystem::create_directory(fixture.root / "folder");
  bool rejected = false;
  try {
    static_cast<void>(ckgit::installAuthorizedKeyLine(fixture.root / "folder", added));
  } catch (const std::exception&) {
    rejected = true;
  }
  require(rejected, "a directory is refused");

  if (::geteuid() != 0) {
    const auto locked = fixture.root / "locked";
    std::filesystem::create_directory(locked);
    write(locked / "authorized_keys", "# root's\n");
    ::chmod(locked.c_str(), 0555);
    try {
      reason = refusal(locked / "authorized_keys", added, "a directory without write permission is refused");
    } catch (...) {
      ::chmod(locked.c_str(), 0755);
      throw;
    }
    ::chmod(locked.c_str(), 0755);
    require(contains(reason, "sudo"), "the message says how to get the permission: " + reason);
  }
}

// Every one of several registrations at the same time must survive.
void testConcurrentInstalls() {
  Fixture fixture;
  const auto file = fixture.root / "authorized_keys";
  const std::vector<std::string> keys{kFirst, kSecond, kEcdsa, kRsa};
  std::vector<std::thread> threads;
  std::vector<std::string> failures(keys.size());
  for (std::size_t index = 0; index < keys.size(); ++index) {
    threads.emplace_back([&, index] {
      try {
        static_cast<void>(ckgit::installAuthorizedKeyLine(file, line("device-" + std::to_string(index), keys[index])));
      } catch (const std::exception& error) {
        failures[index] = error.what();
      }
    });
  }
  for (auto& thread : threads) thread.join();
  for (const auto& failure : failures) require(failure.empty(), "a concurrent registration failed: " + failure);
  require(ckgit::inspectAuthorizedKeysFile(file).size() == keys.size(), "no concurrent registration is lost");
  require(entriesIn(fixture.root) == 1, "no temporary file is left behind");
}

void testAuditFindsDuplicates() {
  const auto warnings = [](const std::string& content) {
    std::string all;
    for (const auto& entry : ckgit::inspectAuthorizedKeys(content)) {
      for (const auto& warning : entry.warnings) {
        if (!contains(warning, "does not exist")) all += warning + "\n";
      }
    }
    return all;
  };
  require(warnings(line("a", kFirst) + line("b", kSecond)).empty(), "distinct devices give no warning");
  require(contains(warnings(line("a", kFirst) + line("a", kSecond)), "Client ID 'a' is also used on line 1"),
          "the audit reports a client ID used twice");
  require(contains(warnings(line("a", kFirst) + line("b", kFirst)), "Same key as line 1"),
          "the audit reports a key used twice");
}

}  // namespace

void testAuthorizedKeyInstallation() {
  testKeyData();
  testInstall();
  testUnsafeTargets();
  testConcurrentInstalls();
  testAuditFindsDuplicates();
}
