// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace ckgit {

struct ForcedCommandLayout {
  std::filesystem::path shell;
  std::filesystem::path repo_root;
  std::filesystem::path control_socket;
  std::filesystem::path state_root;
  // Set for a CI runner key: the server configuration the gateway reads. Such
  // a key may run only `ckgit-runner 1 ...` operations -- no Git and no
  // ckgit-rpc -- and a device key may run none of them.
  std::filesystem::path runner_config{};
};

// Builds one complete OpenSSH authorized_keys line that pairs a device public
// key with the restricted dispatcher.  `public_key` is the content of a
// single-line OpenSSH public key file; its comment is replaced by the client
// ID so a device is named by the administrator, not by the key file.  Any
// unsupported key type, malformed or cut-off key data, option prefix, or path
// that cannot be embedded verbatim in a quoted forced command is rejected.
std::string renderAuthorizedKeyLine(std::string_view client_id,
                                    std::string_view public_key,
                                    const ForcedCommandLayout& layout);

struct AuthorizedKeyInstallation {
  bool added = false;           // false: exactly this line was already there
  std::size_t line_number = 0;  // where the line is, counted from 1
  std::string fingerprint;      // SHA256:..., as `ssh-keygen -lf KEY.pub` prints it
};

// Adds one line made by renderAuthorizedKeyLine to an authorized_keys file and
// creates the file when its directory exists.  A key or a client ID that the
// file already uses in another line is refused: sshd obeys only the first line
// of a key, and a client ID names one device in every event.
//
// The file is replaced in one step (a complete new file, synced, then renamed
// over the old one), under a lock on its directory, so sshd never reads half a
// file and two administrators cannot overwrite each other's line.  sshd reads
// it as the target account and ignores a file that others can write: a
// root-owned file therefore always gets mode 0644, any other file keeps its
// owner and its mode without write permission for group and others.
AuthorizedKeyInstallation installAuthorizedKeyLine(const std::filesystem::path& file,
                                                   const std::string& line);

}  // namespace ckgit
