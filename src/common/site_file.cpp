// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/pages_store.hpp"
#include "ckgit/tree_file.hpp"
#include <vector>
namespace ckgit {
namespace fs = std::filesystem;
namespace {
// A single request path component that is safe to resolve within a site.
bool safeComponent(std::string_view component) {
  if (component.empty() || component == "." || component == "..") return false;
  for (const unsigned char byte : component) {
    if (byte < 0x20 || byte == 0x7f || byte == '/' || byte == '\\') return false;
  }
  return true;
}

std::optional<std::vector<std::string>> splitSiteComponents(std::string_view path) {
  std::vector<std::string> components;
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::string_view part =
        path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
    if (!part.empty()) {
      if (!safeComponent(part)) return std::nullopt;
      components.emplace_back(part);
    }
    if (slash == std::string_view::npos) break;
    start = slash + 1;
  }
  if (components.empty() || (!path.empty() && path.back() == '/')) components.emplace_back("index.html");
  return components;
}

std::string makeSiteEtag(std::string_view version_tag, std::uintmax_t size) {
  if (version_tag.empty()) return {};
  return "\"" + std::string(version_tag) + "-" + std::to_string(size) + "\"";
}

}
std::string pagesContentType(std::string_view name) {
  const auto dot = name.rfind('.');
  const std::string_view raw_ext = dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1);
  std::string ext;
  ext.reserve(raw_ext.size());
  for (const unsigned char ch : raw_ext) {
    ext.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch));
  }
  if (ext == "html" || ext == "htm") return "text/html; charset=utf-8";
  if (ext == "css") return "text/css; charset=utf-8";
  if (ext == "js" || ext == "mjs") return "text/javascript; charset=utf-8";
  if (ext == "json" || ext == "map") return "application/json";
  if (ext == "svg") return "image/svg+xml";
  if (ext == "png") return "image/png";
  if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
  if (ext == "gif") return "image/gif";
  if (ext == "webp") return "image/webp";
  if (ext == "ico") return "image/x-icon";
  if (ext == "txt" || ext == "md") return "text/plain; charset=utf-8";
  if (ext == "xml") return "application/xml";
  if (ext == "pdf") return "application/pdf";
  if (ext == "wasm") return "application/wasm";
  if (ext == "woff2") return "font/woff2";
  if (ext == "woff") return "font/woff";
  if (ext == "ttf") return "font/ttf";
  return "application/octet-stream";
}

std::optional<PageFile> readSiteFile(const fs::path& site, std::string_view path, std::size_t cap) {
  const auto components = splitSiteComponents(path);
  if (!components.has_value()) return std::nullopt;

  const auto file = platform::readTreeFile(site, *components, cap, true, false);
  if (file.status != platform::TreeFileStatus::Ok) return std::nullopt;
  return PageFile{file.content, pagesContentType(components->back())};
}

std::optional<PageFileMeta> inspectSiteFile(const fs::path& site, std::string_view path,
                                            std::uintmax_t cap, std::string_view version_tag) {
  const auto components = splitSiteComponents(path);
  if (!components.has_value()) return std::nullopt;

  const auto file = platform::readTreeFile(site, *components, cap, false, false);
  if (file.status != platform::TreeFileStatus::Ok) return std::nullopt;
  return PageFileMeta{file.size, pagesContentType(components->back()), makeSiteEtag(version_tag, file.size)};
}

bool streamSiteFile(const fs::path& site, std::string_view path, std::uintmax_t cap,
                    std::string_view version_tag,
                    const std::function<bool(const PageFileMeta&)>& begin,
                    const std::function<bool(std::string_view)>& chunk) {
  return streamSiteFileRange(
      site, path, cap, version_tag,
      [&](const PageFileMeta& meta, std::uintmax_t*, std::uintmax_t*) {
        return !begin || begin(meta);
      },
      chunk);
}

bool streamSiteFileRange(
    const fs::path& site, std::string_view path, std::uintmax_t cap,
    std::string_view version_tag,
    const std::function<bool(const PageFileMeta&, std::uintmax_t* offset, std::uintmax_t* length)>& begin,
    const std::function<bool(std::string_view)>& chunk) {
  const auto components = splitSiteComponents(path);
  if (!components.has_value()) return false;
  const std::string content_type = pagesContentType(components->back());
  struct AbortStream {};
  try {
    platform::TreeFileSink sink;
    sink.begin_range = [&](std::uintmax_t size, std::uintmax_t* offset, std::uintmax_t* length) -> bool {
      *offset = 0;
      *length = size;
      const PageFileMeta meta{size, content_type, makeSiteEtag(version_tag, size)};
      if (begin && !begin(meta, offset, length)) return false;
      return true;
    };
    sink.chunk = [&](std::string_view bytes) {
      if (chunk && !chunk(bytes)) throw AbortStream{};
    };
    const auto file = platform::streamTreeFile(site, *components, cap, false, sink);
    return file.status == platform::TreeFileStatus::Ok;
  } catch (const AbortStream&) {
    return false;
  }
}

namespace {

int hexNibble(unsigned char character) {
  if (character >= '0' && character <= '9') return character - '0';
  if (character >= 'a' && character <= 'f') return character - 'a' + 10;
  if (character >= 'A' && character <= 'F') return character - 'A' + 10;
  return -1;
}

}  // namespace

std::optional<std::string> decodeRequestPath(std::string_view target) {
  std::string out;
  for (std::size_t index = 0; index < target.size(); ++index) {
    if (target[index] == '%') {
      if (index + 2 >= target.size()) return std::nullopt;
      const int high = hexNibble(static_cast<unsigned char>(target[index + 1]));
      const int low = hexNibble(static_cast<unsigned char>(target[index + 2]));
      if (high < 0 || low < 0) return std::nullopt;
      const unsigned char byte = static_cast<unsigned char>((high << 4) | low);
      if (byte < 0x20 || byte == 0x7f) return std::nullopt;
      out.push_back(static_cast<char>(byte));
      index += 2;
    } else {
      out.push_back(target[index]);
    }
  }
  return out;
}

}
