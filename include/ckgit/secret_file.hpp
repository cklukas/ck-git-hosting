// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace ckgit {

// Credentials the server needs to reach other machines (addresses that work as
// a password, tokens, deploy keys) live in <state_root>/secrets, each file
// owned by the service account and closed to everybody else.
//
// They belong below the state root and nowhere else: CI builds run as the same
// account, and the state root is what their sandbox hides from them. A file in
// /etc that the service can read, every build could read too.

// The path of the secret `name`, for a program that takes a file name (ssh -i).
// std::nullopt when the file does not exist. Throws std::runtime_error, naming
// the file and what is wrong but never its content, when the file or its
// directory is open to others, belongs to another account, or is not a plain
// file.
std::optional<std::filesystem::path> secretFilePath(const std::filesystem::path& state_root, std::string_view name);

// The content of the secret `name`, under the same conditions.
std::optional<std::string> readSecretFile(const std::filesystem::path& state_root, std::string_view name,
                                          std::size_t maximum = 64 * 1024);

}  // namespace ckgit
