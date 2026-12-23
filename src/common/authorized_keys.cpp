// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/authorized_keys.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "ckgit/hash.hpp"
#include "ckgit/server_doctor.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {

constexpr std::size_t kMaximumKeyBytes = 8 * 1024;
constexpr std::size_t kMaximumPathBytes = 256;
constexpr std::size_t kMaximumAuthorizedKeysBytes = 1024 * 1024;

// `fields` counts the length-prefixed strings of the key data, its first one
// being the type again (RFC 4253 and 5656, and OpenSSH's PROTOCOL.u2f).
struct KeyType {
  std::string_view name;
  std::size_t fields;
};
constexpr std::array<KeyType, 7> kSupportedKeyTypes{{
    {"ssh-ed25519", 2},                         // key
    {"sk-ssh-ed25519@openssh.com", 3},          // key, application
    {"ecdsa-sha2-nistp256", 3},                 // curve, point
    {"ecdsa-sha2-nistp384", 3},                 // curve, point
    {"ecdsa-sha2-nistp521", 3},                 // curve, point
    {"sk-ecdsa-sha2-nistp256@openssh.com", 4},  // curve, point, application
    {"ssh-rsa", 3},                             // exponent, modulus
}};

bool isBase64Body(std::string_view value) {
  if (value.size() < 16 || value.size() % 4 != 0) {
    return false;
  }
  std::size_t end = value.size();
  while (end > 0 && value[end - 1] == '=') {
    --end;
  }
  if (value.size() - end > 2) {
    return false;
  }
  return std::all_of(value.begin(), value.begin() + static_cast<std::ptrdiff_t>(end),
                     [](unsigned char character) {
                       return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
                              (character >= '0' && character <= '9') || character == '+' || character == '/';
                     });
}

constexpr std::string_view kBase64Digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Decodes what isBase64Body accepted.
std::string base64Decode(std::string_view value) {
  std::string bytes;
  std::uint32_t bits = 0;
  int count = 0;
  for (const char character : value) {
    if (character == '=') break;
    bits = (bits << 6) | static_cast<std::uint32_t>(kBase64Digits.find(character));
    count += 6;
    if (count >= 8) {
      count -= 8;
      bytes.push_back(static_cast<char>((bits >> count) & 0xff));
    }
  }
  return bytes;
}

// A key cut off while it was copied is still valid base64; its length fields
// then no longer add up, and sshd would refuse the device without a word.
bool isCompleteKeyData(std::string_view key_data, const KeyType& type) {
  const std::string blob = base64Decode(key_data);
  std::string_view rest(blob);
  for (std::size_t field = 0; field < type.fields; ++field) {
    if (rest.size() < 4) return false;
    std::size_t length = 0;
    for (int index = 0; index < 4; ++index) {
      length = (length << 8) | static_cast<unsigned char>(rest[static_cast<std::size_t>(index)]);
    }
    rest.remove_prefix(4);
    if (length == 0 || length > rest.size() || (field == 0 && rest.substr(0, length) != type.name)) return false;
    rest.remove_prefix(length);
  }
  return rest.empty();
}

// OpenSSH's own notation: the SHA-256 of the key data in unpadded base64.
std::string openSshFingerprint(std::string_view key_data) {
  const std::string hex = sha256Hex(base64Decode(key_data));
  std::string result = "SHA256:";
  std::uint32_t bits = 0;
  int count = 0;
  for (const char digit : hex) {
    bits = (bits << 4) | static_cast<std::uint32_t>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
    count += 4;
    if (count >= 6) {
      count -= 6;
      result.push_back(kBase64Digits[(bits >> count) & 0x3f]);
    }
  }
  if (count > 0) result.push_back(kBase64Digits[(bits << (6 - count)) & 0x3f]);
  return result;
}

struct Descriptor {
  int fd = -1;
  Descriptor() = default;
  explicit Descriptor(int value) : fd(value) {}
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  ~Descriptor() {
    if (fd >= 0) ::close(fd);
  }
};

[[noreturn]] void fileError(const std::string& what, const std::filesystem::path& path, int error) {
  std::string message = what + " " + path.string() + ": " + std::strerror(error);
  if (error == EACCES || error == EPERM) message += " (run this as root, for example with sudo)";
  throw std::runtime_error(message);
}

std::string readAll(int fd, const std::filesystem::path& path) {
  std::string content;
  char buffer[4096];
  for (;;) {
    const ssize_t received = ::read(fd, buffer, sizeof(buffer));
    if (received < 0 && errno == EINTR) continue;
    if (received < 0) fileError("cannot read", path, errno);
    if (received == 0) return content;
    content.append(buffer, static_cast<std::size_t>(received));
    if (content.size() > kMaximumAuthorizedKeysBytes) throw std::runtime_error("file is too large: " + path.string());
  }
}

// The forced command is written inside double quotes.  Instead of escaping,
// only a narrow portable character set is accepted so the printed line means
// exactly what sshd will parse.
std::string embeddablePath(const std::filesystem::path& path, std::string_view description) {
  const std::string value = path.string();
  if (value.empty() || value.size() > kMaximumPathBytes || value.front() != '/' ||
      !std::all_of(value.begin(), value.end(), [](unsigned char character) {
        return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
               (character >= '0' && character <= '9') || character == '/' || character == '.' ||
               character == '_' || character == '-';
      }) ||
      value.find("/../") != std::string::npos || value.find("/./") != std::string::npos) {
    throw std::invalid_argument(std::string(description) +
                                " must be an absolute path using only letters, digits, '/', '.', '_', and '-'");
  }
  return value;
}

}  // namespace

std::string renderAuthorizedKeyLine(std::string_view client_id, std::string_view public_key,
                                    const ForcedCommandLayout& layout) {
  if (!isValidClientId(client_id)) {
    throw std::invalid_argument("client ID must use only letters, digits, '-', and '_'");
  }
  if (public_key.empty() || public_key.size() > kMaximumKeyBytes) {
    throw std::invalid_argument("public key file is empty or exceeds its limit");
  }
  std::string_view line = public_key;
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  if (line.empty() || line.find('\n') != std::string_view::npos ||
      std::any_of(line.begin(), line.end(), [](unsigned char character) {
        return character < 0x20 || character > 0x7e;
      })) {
    throw std::invalid_argument("public key file must contain exactly one printable ASCII line");
  }
  const std::size_t first_space = line.find(' ');
  if (first_space == std::string_view::npos) {
    throw std::invalid_argument("public key line must contain a key type and key data");
  }
  const std::string_view key_type = line.substr(0, first_space);
  const auto known_type = std::find_if(kSupportedKeyTypes.begin(), kSupportedKeyTypes.end(),
                                       [&](const KeyType& type) { return type.name == key_type; });
  if (known_type == kSupportedKeyTypes.end()) {
    throw std::invalid_argument("public key type is unsupported; the line must begin with a plain key type, not options");
  }
  std::string_view remainder = line.substr(first_space + 1);
  const std::size_t second_space = remainder.find(' ');
  const std::string_view key_data = remainder.substr(0, second_space);
  if (!isBase64Body(key_data)) {
    throw std::invalid_argument("public key data is not valid base64");
  }
  if (!isCompleteKeyData(key_data, *known_type)) {
    throw std::invalid_argument("public key data is incomplete or does not match its key type; copy the whole .pub file");
  }
  const std::string command = embeddablePath(layout.shell, "dispatcher path") + " --client-id " +
                              std::string(client_id) + " --repo-root " +
                              embeddablePath(layout.repo_root, "repository root") + " --control-socket " +
                              embeddablePath(layout.control_socket, "control socket") + " --state-root " +
                              embeddablePath(layout.state_root, "state root") +
                              (layout.runner_config.empty()
                                   ? std::string()
                                   : " --runner-config " + embeddablePath(layout.runner_config, "runner config"));
  return "restrict,command=\"" + command + "\" " + std::string(key_type) + " " + std::string(key_data) + " " +
         std::string(client_id) + "\n";
}

AuthorizedKeyInstallation installAuthorizedKeyLine(const std::filesystem::path& file, const std::string& line) {
  const auto parsed = inspectAuthorizedKeys(line);
  if (parsed.size() != 1 || parsed[0].key_data.empty() || parsed[0].client_id.empty() || line.back() != '\n') {
    throw std::invalid_argument("not one complete authorized_keys line");
  }
  const AuthorizedKeyEntry& wanted = parsed[0];
  AuthorizedKeyInstallation result;
  result.fingerprint = openSshFingerprint(wanted.key_data);

  const std::filesystem::path directory = file.has_parent_path() ? file.parent_path() : std::filesystem::path(".");
  const Descriptor lock(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (lock.fd < 0) fileError("cannot open the directory", directory, errno);
  while (::flock(lock.fd, LOCK_EX) != 0) {
    if (errno != EINTR) fileError("cannot lock", directory, errno);
  }

  std::string content;
  struct stat previous {};
  bool exists = false;
  mode_t mode = 0644;
  const Descriptor current(::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (current.fd >= 0) {
    if (::fstat(current.fd, &previous) != 0 || !S_ISREG(previous.st_mode)) {
      throw std::runtime_error("not a regular file: " + file.string());
    }
    exists = true;
    content = readAll(current.fd, file);
    if (previous.st_uid != 0) mode = previous.st_mode & 0755;
  } else if (errno == ELOOP) {
    throw std::runtime_error("refusing to replace a symbolic link: " + file.string());
  } else if (errno != ENOENT) {
    fileError("cannot open", file, errno);
  }

  // A last line without its newline would otherwise swallow the new one.
  if (!content.empty() && content.back() != '\n') content.push_back('\n');
  for (const auto& entry : inspectAuthorizedKeys(content)) {
    const std::string where = " on line " + std::to_string(entry.line_number) + " of " + file.string();
    if (entry.key_data == wanted.key_data) {
      std::size_t start = 0;
      for (std::size_t number = 1; number < entry.line_number; ++number) start = content.find('\n', start) + 1;
      if (content.compare(start, line.size(), line) == 0) {
        result.line_number = entry.line_number;
        return result;
      }
      throw std::runtime_error("this key is already registered" + where +
                               (entry.client_id.empty() ? std::string() : " for '" + entry.client_id + "'") +
                               ", with another client ID, other paths, or other options; delete that line first to "
                               "register it again");
    }
    if (entry.role != "unrestricted" && entry.client_id == wanted.client_id) {
      throw std::runtime_error("client ID '" + wanted.client_id + "' is already registered with another key" + where +
                               "; delete that line first to replace the key, or choose another client ID");
    }
  }
  result.added = true;
  result.line_number = static_cast<std::size_t>(std::count(content.begin(), content.end(), '\n')) + 1;
  content += line;

  const std::string pattern = (directory / ("." + file.filename().string() + ".XXXXXX")).string();
  std::vector<char> temporary(pattern.begin(), pattern.end());
  temporary.push_back('\0');
  const Descriptor replacement(::mkostemp(temporary.data(), O_CLOEXEC));
  if (replacement.fd < 0) fileError("cannot write in", directory, errno);
  const std::filesystem::path replacement_path(temporary.data());
  try {
    std::size_t offset = 0;
    while (offset < content.size()) {
      const ssize_t written = ::write(replacement.fd, content.data() + offset, content.size() - offset);
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) fileError("cannot write", replacement_path, written < 0 ? errno : ENOSPC);
      offset += static_cast<std::size_t>(written);
    }
    struct stat created {};
    if (exists && (::fstat(replacement.fd, &created) != 0 ||
                   ((created.st_uid != previous.st_uid || created.st_gid != previous.st_gid) &&
                    ::fchown(replacement.fd, previous.st_uid, previous.st_gid) != 0))) {
      fileError("cannot keep the owner of", file, errno);
    }
    if (::fchmod(replacement.fd, mode) != 0) fileError("cannot set the mode of", replacement_path, errno);
    if (::fsync(replacement.fd) != 0) fileError("cannot save", replacement_path, errno);
    if (::rename(replacement_path.c_str(), file.c_str()) != 0) fileError("cannot replace", file, errno);
  } catch (...) {
    ::unlink(replacement_path.c_str());
    throw;
  }
  // Some file systems cannot sync a directory; the file itself is complete.
  static_cast<void>(::fsync(lock.fd));
  return result;
}

}  // namespace ckgit
