// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Path arithmetic the parts of ckdocs share. Every path here is relative to a
// tree's root and uses `/`, on every platform.
namespace ckgit::docs {

inline std::string lowerAscii(std::string_view value) {
  std::string result(value);
  for (char& byte : result) byte = static_cast<char>(std::tolower(static_cast<unsigned char>(byte)));
  return result;
}

inline bool hasMarkdownExtension(std::string_view path) {
  const auto lowered = lowerAscii(path);
  return lowered.ends_with(".md") || lowered.ends_with(".markdown");
}

inline std::string_view directoryOf(std::string_view path) {
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
}

inline std::string_view basenameOf(std::string_view path) {
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

inline std::string_view stemOf(std::string_view base) {
  const auto dot = base.rfind('.');
  return dot == std::string_view::npos || dot == 0 ? base : base.substr(0, dot);
}

// The name of a file below `root` as a site uses it: with `/` between the
// directories, also where the system writes a backslash there.
inline std::string treePath(const std::filesystem::path& file, const std::filesystem::path& root) {
  const auto bytes = file.lexically_relative(root).generic_u8string();
  return std::string(bytes.begin(), bytes.end());
}

// The components, empty ones left out.
inline std::vector<std::string_view> splitPath(std::string_view path) {
  std::vector<std::string_view> parts;
  for (std::size_t start = 0; start <= path.size();) {
    const auto slash = path.find('/', start);
    const auto part = path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
    if (!part.empty()) parts.push_back(part);
    if (slash == std::string_view::npos) break;
    start = slash + 1;
  }
  return parts;
}

// `..` and `.` resolved; nullopt when the path would leave the root.
inline std::optional<std::string> normalizePath(std::string_view path) {
  std::vector<std::string_view> parts;
  for (const auto part : splitPath(path)) {
    if (part == ".") continue;
    if (part == "..") {
      if (parts.empty()) return std::nullopt;
      parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }
  std::string result;
  for (const auto part : parts) {
    if (!result.empty()) result += '/';
    result += part;
  }
  return result;
}

inline std::string joinPath(std::string_view directory, std::string_view name) {
  if (directory.empty()) return std::string(name);
  return std::string(directory) + "/" + std::string(name);
}

// Whether `path` lies below `directory` ("" is the root, which holds all).
inline bool isBelow(std::string_view path, std::string_view directory) {
  return directory.empty() ||
         (path.size() > directory.size() && path.starts_with(directory) && path[directory.size()] == '/');
}

}  // namespace ckgit::docs
