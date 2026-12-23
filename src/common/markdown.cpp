// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/markdown.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/highlight.hpp"
#include "ckgit/math.hpp"
#include "ckgit/http_router.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/yaml_subset.hpp"
#include "markdown_internal.hpp"

namespace ckgit {
namespace {

using namespace markdown;

constexpr std::size_t kMaximumIncludeDepth = 4;     // an include inside an include inside ...
constexpr std::size_t kMaximumIncludes = 256;       // includes of every kind in one document
constexpr std::size_t kMaximumTabs = 16;            // tabs in one code group or tab set
constexpr std::size_t kMaximumHighlightRanges = 64;  // `{1,3-5,…}` ranges on one code block
constexpr std::size_t kMaximumInlineDepth = 24;      // elements inside one another in a paragraph

void append(std::string& output, std::string_view value) {
  if (value.size() > kMaximumMarkdownOutputBytes - output.size()) {
    throw std::length_error("Markdown output exceeds 4 MiB");
  }
  output.append(value);
}

void escape(std::string& output, std::string_view value) {
  for (const unsigned char byte : value) {
    switch (byte) {
      case '&': append(output, "&amp;"); break;
      case '<': append(output, "&lt;"); break;
      case '>': append(output, "&gt;"); break;
      case '"': append(output, "&quot;"); break;
      case '\'': append(output, "&#39;"); break;
      default:
        if ((byte < 0x20 && byte != '\n' && byte != '\t') || byte == 0x7f) append(output, "\xef\xbf\xbd");
        else append(output, std::string_view(reinterpret_cast<const char*>(&byte), 1));
    }
  }
}

std::string escaped(std::string_view value) {
  std::string output;
  escape(output, value);
  return output;
}

std::optional<std::string> decodeUrl(std::string_view value) {
  auto hex = [](unsigned char byte) -> int {
    if (byte >= '0' && byte <= '9') return byte - '0';
    if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
    if (byte >= 'A' && byte <= 'F') return byte - 'A' + 10;
    return -1;
  };
  std::string result;
  for (std::size_t index = 0; index < value.size(); ++index) {
    unsigned char byte = value[index];
    if (byte == '%') {
      if (index + 2 >= value.size() || hex(value[index + 1]) < 0 || hex(value[index + 2]) < 0) return {};
      byte = static_cast<unsigned char>(hex(value[index + 1]) * 16 + hex(value[index + 2]));
      index += 2;
    }
    if (byte < 0x20 || byte == 0x7f || byte == '\\') return {};
    result += static_cast<char>(byte);
  }
  if (!isValidUtf8(result)) return {};
  return result;
}

// `value` with every byte a URL cannot hold percent-encoded; the escapes and
// separators it already has stay as they are.
std::string encodeUrl(std::string_view value) {
  std::string result;
  for (const char byte : value) {
    if (alphanumeric(static_cast<unsigned char>(byte)) || std::string_view("-_.~!*'();:@&=+$,/?#[]%").find(byte) != std::string_view::npos) {
      result += byte;
    } else {
      result += encodePathSegment(std::string_view(&byte, 1));
    }
  }
  return result;
}

// The schemes a link may have: those that lead to a page, a file, a message
// or a call. Everything else is refused, above all what a browser would run
// (`javascript:`, `data:`) or hand to a program on the reader's computer.
constexpr std::array<std::string_view, 11> kLinkSchemes{"http", "https", "mailto", "tel", "sms", "ftp", "ftps", "sftp", "irc", "ircs", "xmpp"};
constexpr std::array<std::string_view, 2> kImageSchemes{"http", "https"};

template <std::size_t Count>
std::string joined(const std::array<std::string_view, Count>& names) {
  std::string result;
  for (std::size_t index = 0; index < Count; ++index) {
    if (index > 0) result += index + 1 == Count ? " and " : ", ";
    result += names[index];
  }
  return result;
}

// Where a link leads, or why it leads nowhere. Without either, the resolver
// refused the target and has reported it.
struct LinkTarget {
  std::optional<std::string> url;
  std::string problem;
};

LinkTarget refused(std::string problem) { return {std::nullopt, std::move(problem)}; }

// `destination` is decoded: neither backslash escapes nor character
// references hide a scheme from the checks here. `directory` is where the
// text holding the link lives relative to the document ("" for the document
// itself, else an included part's directory); a relative target is taken
// from there.
LinkTarget linkTarget(std::string_view destination, bool image, const LinkContext& context, std::size_t line,
                      std::string_view directory = {}) {
  const auto value = trim(destination);
  if (value.empty()) return refused("is empty");
  if (std::any_of(value.begin(), value.end(), [](unsigned char byte) { return byte < 0x20 || byte == 0x7f; })) {
    return refused("holds a control character");
  }
  const auto colon = value.find(':');
  if (colon != std::string_view::npos && colon < value.find_first_of("/#?")) {
    std::string scheme(value.substr(0, colon));
    std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char byte) {
      return static_cast<char>(std::tolower(byte));
    });
    const bool allowed = image ? std::find(kImageSchemes.begin(), kImageSchemes.end(), scheme) != kImageSchemes.end()
                               : std::find(kLinkSchemes.begin(), kLinkSchemes.end(), scheme) != kLinkSchemes.end();
    if (allowed) return {encodeUrl(value), {}};
    return refused("has a scheme that is not allowed (" + (image ? joined(kImageSchemes) : joined(kLinkSchemes)) +
                   " are; a file name with a colon needs ./ before it)");
  }
  if (value.find('\\') != std::string_view::npos) return refused("holds a backslash");
  if (value.starts_with("//")) return refused("starts with //; write the scheme too, as in https://");
  const auto hash = value.find('#');
  std::string fragment, place;
  if (hash != std::string_view::npos) {
    const auto decoded = decodeUrl(value.substr(hash + 1));
    if (!decoded) return refused("holds an invalid % escape");
    place = *decoded;
    fragment = "#" + encodePathSegment(place);
  }
  const auto reportPlace = [&](const std::string& url) {
    if (!image && !place.empty() && context.fragment_reporter) context.fragment_reporter(url, place, line);
  };
  if (hash == 0 && !image) {
    reportPlace({});
    return {fragment, {}};
  }
  const auto path_and_query = value.substr(0, hash);
  const auto question = path_and_query.find('?');
  auto decoded = decodeUrl(path_and_query.substr(0, question));
  if (!decoded) return refused("holds an invalid % escape");
  if (decoded->empty()) return refused("names no file");
  if (!directory.empty() && decoded->front() != '/') *decoded = std::string(directory) + "/" + *decoded;
  if (context.resolver) {
    const auto resolved = context.resolver(*decoded, image, line);
    if (!resolved) return {};
    reportPlace(*resolved);
    return {*resolved + (question == std::string_view::npos ? std::string() : encodeUrl(path_and_query.substr(question))) + fragment, {}};
  }
  if (!isValidProjectName(context.project) || !isObjectId(context.commit_id)) return refused("cannot be resolved here");
  std::string path = decoded->front() == '/' ? decoded->substr(1) :
      (context.directory.empty() ? "" : context.directory + "/") + *decoded;
  std::vector<std::string> components;
  for (std::size_t start = 0; start <= path.size();) {
    const auto slash = path.find('/', start);
    const auto component = path.substr(start, slash == std::string::npos ? path.size() - start : slash - start);
    if (component == "..") {
      if (components.empty()) return refused("leaves the repository");
      components.pop_back();
    } else if (!component.empty() && component != ".") components.push_back(component);
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  path.clear();
  for (const auto& component : components) {
    if (!path.empty()) path += '/';
    path += component;
  }
  const bool tree = path.empty() || decoded->back() == '/' || *decoded == "." || *decoded == ".." ||
                    decoded->ends_with("/.") || decoded->ends_with("/..");
  const auto route = image ? "/raw/" : tree ? "/tree/" : "/blob/";
  const auto& ref = !image && !context.ref.empty() ? context.ref : context.commit_id;
  auto result = "/project/" + context.project + route + encodePathSegment(ref) + ":" + encodePathSegment(path);
  if (parseHttpRoute(result).kind == RouteKind::kNotFound) return refused("names no file");
  // A query means nothing to a file of the repository (it is there for
  // another host, as in `logo.png?raw=true`), so the route goes without it.
  return {result + fragment, {}};
}

// What a fence's info string (or a `<<<` snippet's `{…}`) says about the
// code: the language that names its highlighter and class, a title
// (`title="…"` or `[…]`), the lines to highlight (`{1,3-5}`), and whether to
// number the lines (`:line-numbers[=N]` / `showLineNumbers[=N]`, or
// `:no-line-numbers`). Anything else in the info string is ignored, as
// CommonMark leaves it to the application.
struct CodeInfo {
  std::string language;
  std::string title;
  std::vector<std::pair<std::size_t, std::size_t>> highlight;  // 1-based, inclusive
  std::optional<bool> line_numbers;
  std::size_t first_number = 1;
};

bool languageByte(unsigned char byte) {
  return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '-' ||
         byte == '_' || byte == '+' || byte == '#' || byte == '.';
}

std::optional<std::size_t> smallNumber(std::string_view text) {
  if (text.empty() || text.size() > 7) return std::nullopt;
  std::size_t value = 0;
  for (const char byte : text) {
    if (byte < '0' || byte > '9') return std::nullopt;
    value = value * 10 + static_cast<std::size_t>(byte - '0');
  }
  return value;
}

// `1,3-5, 9` into ranges; nothing when the text is anything else.
std::optional<std::vector<std::pair<std::size_t, std::size_t>>> lineRanges(std::string_view text) {
  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  for (std::size_t start = 0; start <= text.size();) {
    const auto comma = text.find(',', start);
    const auto part = trim(text.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
    const auto dash = part.find('-');
    const auto first = smallNumber(trim(part.substr(0, dash)));
    const auto last = dash == std::string_view::npos ? first : smallNumber(trim(part.substr(dash + 1)));
    if (!first || !last || *first == 0 || *last < *first || ranges.size() >= kMaximumHighlightRanges) return std::nullopt;
    ranges.emplace_back(*first, *last);
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return ranges;
}

void applyLineNumbersOption(CodeInfo& info, std::string_view value, bool on) {
  info.line_numbers = on;
  if (on && !value.empty()) {
    if (const auto first = smallNumber(value)) info.first_number = std::max<std::size_t>(*first, 1);
  }
}

CodeInfo parseCodeInfo(std::string_view text) {
  CodeInfo info;
  text = trim(text);
  // The first word names the language -- up to a space or the start of an
  // option (`ts{1}`, `js:line-numbers`, `sh[npm]`) -- and only when every
  // byte of it could be one; anything else names no language at all.
  std::size_t index = std::min(text.find_first_of(" \t{[:"), text.size());
  const auto word = text.substr(0, index);
  if (word.size() <= 32 && std::all_of(word.begin(), word.end(), [](unsigned char byte) { return languageByte(byte); })) {
    info.language = std::string(word);
  }
  while (index < text.size()) {
    const char byte = text[index];
    if (byte == ' ' || byte == '\t') {
      ++index;
    } else if (byte == '{') {
      const auto close = text.find('}', index);
      if (close == std::string_view::npos) break;
      if (auto ranges = lineRanges(text.substr(index + 1, close - index - 1))) info.highlight = std::move(*ranges);
      index = close + 1;
    } else if (byte == '[') {
      const auto close = text.find(']', index);
      if (close == std::string_view::npos) break;
      info.title = std::string(trim(text.substr(index + 1, close - index - 1)));
      index = close + 1;
    } else {
      auto end = text.find_first_of(" \t{[", index);
      if (end == std::string_view::npos) end = text.size();
      auto option = text.substr(index, end - index);
      if (option.starts_with("title=") && option.size() > 6 && (option[6] == '"' || option[6] == '\'')) {
        // A quoted title may hold spaces: it runs to its closing quote.
        const auto close = text.find(option[6], index + 7);
        if (close == std::string_view::npos) break;
        info.title = std::string(text.substr(index + 7, close - index - 7));
        end = close + 1;
      } else {
        const auto equals = option.find('=');
        const auto name = option.substr(0, equals);
        const auto value = equals == std::string_view::npos ? std::string_view() : option.substr(equals + 1);
        if (name == ":line-numbers" || name == "showLineNumbers") applyLineNumbersOption(info, value, true);
        else if (name == ":no-line-numbers") applyLineNumbersOption(info, value, false);
      }
      index = end;
    }
  }
  return info;
}

// ---- marked lines inside code ----------------------------------------------

// How a line of code is marked: from the block's `{…}` ranges, or from a
// marker comment on or before the line.
struct CodeLine {
  std::string text;
  bool highlighted = false;
  bool added = false;
  bool removed = false;
  bool focused = false;
  bool warning = false;
  bool error = false;
};

// The comment openers a marker may follow and the closers that may follow it.
constexpr std::array<std::string_view, 9> kMarkerOpeners{"<!--", "//", "/*", "--", "#", ";", "%", "'", "REM"};
constexpr std::array<std::string_view, 2> kMarkerClosers{"-->", "*/"};

// `text` with a trailing comment opener (and the spaces before it) removed.
std::string_view withoutTrailingOpener(std::string_view text) {
  text = trim(text);
  for (const auto opener : kMarkerOpeners) {
    if (text.ends_with(opener)) {
      text.remove_suffix(opener.size());
      return trim(text);
    }
  }
  return text;
}

std::string_view withoutLeadingCloser(std::string_view text) {
  text = trim(text);
  for (const auto closer : kMarkerClosers) {
    if (text.starts_with(closer)) return trim(text.substr(closer.size()));
  }
  return text;
}

// A line that is nothing but a comment holding `word` (Docusaurus's magic
// comments: `// highlight-next-line`, `# highlight-start`, `<!-- highlight-end -->`).
bool magicComment(std::string_view line, std::string_view word) {
  const auto content = trim(line);
  const auto at = content.find(word);
  if (at == std::string_view::npos) return false;
  const auto before = trim(content.substr(0, at));
  if (before.empty() || withoutTrailingOpener(before).size() != 0) return false;
  return withoutLeadingCloser(content.substr(at + word.size())).empty();
}

// Applies the markers a block's lines carry -- VitePress's `[!code …]` at the
// end of a line, Docusaurus's highlight comments on lines of their own -- and
// the block's highlighted ranges, removing the marker comments themselves.
std::vector<CodeLine> markCodeLines(std::string_view code, const CodeInfo& info) {
  std::vector<CodeLine> lines;
  bool next_highlighted = false;
  bool in_highlight = false;
  std::size_t pending_highlight = 0;  // from `[!code highlight:N]`, lines still to mark
  std::size_t pending_focus = 0;
  for (std::size_t start = 0; start < code.size();) {
    const auto newline = code.find('\n', start);
    const auto raw = code.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start);
    start = newline == std::string_view::npos ? code.size() : newline + 1;
    if (magicComment(raw, "highlight-next-line")) { next_highlighted = true; continue; }
    if (magicComment(raw, "highlight-start")) { in_highlight = true; continue; }
    if (magicComment(raw, "highlight-end")) { in_highlight = false; continue; }
    CodeLine line;
    line.text = std::string(raw);
    line.highlighted = next_highlighted || in_highlight;
    next_highlighted = false;
    // `[!code kind]` or `[!code kind:N]`, possibly several, at the line's end.
    for (std::size_t guard = 0; guard < 4; ++guard) {
      const auto at = line.text.rfind("[!code ");
      if (at == std::string::npos) break;
      const auto close = line.text.find(']', at);
      if (close == std::string::npos || !trim(withoutLeadingCloser(std::string_view(line.text).substr(close + 1))).empty()) break;
      const auto spec = std::string_view(line.text).substr(at + 7, close - at - 7);
      const auto colon = spec.find(':');
      const auto kind = spec.substr(0, colon);
      std::size_t count = 1;
      if (colon != std::string_view::npos) {
        const auto parsed = smallNumber(spec.substr(colon + 1));
        if (!parsed || *parsed == 0) break;
        count = *parsed;
      }
      if (kind == "highlight" || kind == "hl") pending_highlight = std::max(pending_highlight, count);
      else if (kind == "focus") pending_focus = std::max(pending_focus, count);
      else if (kind == "++") line.added = true;
      else if (kind == "--") line.removed = true;
      else if (kind == "warning") line.warning = true;
      else if (kind == "error") line.error = true;
      else break;
      // The comment that held only this marker goes with it.
      line.text = std::string(withoutTrailingOpener(std::string_view(line.text).substr(0, at)));
      const auto indent = raw.substr(0, raw.size() - trimLeft(raw).size());
      if (!line.text.starts_with(indent)) line.text = std::string(indent) + line.text;
    }
    if (pending_highlight > 0) { line.highlighted = true; --pending_highlight; }
    if (pending_focus > 0) { line.focused = true; --pending_focus; }
    lines.push_back(std::move(line));
  }
  for (const auto& [first, last] : info.highlight) {
    for (std::size_t number = first; number <= last && number <= lines.size(); ++number) lines[number - 1].highlighted = true;
  }
  return lines;
}

// ---- regions and line ranges of included files -------------------------------

// A line that marks a region: `#region name` / `#endregion [name]` inside
// whatever comment the file's language uses (`// #region a`, `# region` is
// not one, `<!-- #endregion -->`). `name` receives the name, possibly empty.
std::optional<bool> regionMarker(std::string_view line, std::string& name) {
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
  const auto content = trim(line);
  for (const bool start : {true, false}) {
    const std::string_view word = start ? "#region" : "#endregion";
    const auto at = content.find(word);
    if (at == std::string_view::npos) continue;
    const auto before = content.substr(0, at);
    if (!std::all_of(before.begin(), before.end(), [](char byte) {
          return byte == ' ' || byte == '\t' || std::string_view("/*<!-#;%'").find(byte) != std::string_view::npos;
        })) continue;
    auto rest = content.substr(at + word.size());
    if (!rest.empty() && rest.front() != ' ' && rest.front() != '\t' && rest.front() != '-' && rest.front() != '*') continue;
    rest = trim(rest);
    for (const auto closer : kMarkerClosers) {
      if (rest.ends_with(closer)) rest = trim(rest.substr(0, rest.size() - closer.size()));
    }
    name = std::string(rest);
    return start;
  }
  return std::nullopt;
}

// The lines between `#region name` and its `#endregion`, without any region
// markers inside; nothing when the region does not exist.
std::optional<std::string> extractRegion(std::string_view content, std::string_view wanted) {
  std::string result;
  bool inside = false;
  std::size_t nested = 0;
  for (std::size_t start = 0; start < content.size();) {
    const auto newline = content.find('\n', start);
    const auto line = content.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start + 1);
    start = newline == std::string_view::npos ? content.size() : newline + 1;
    std::string name;
    const auto marker = regionMarker(line, name);
    if (!inside) {
      if (marker == true && name == wanted) inside = true;
      continue;
    }
    if (marker.has_value()) {
      if (*marker) {
        ++nested;
      } else if (nested > 0) {
        --nested;
      } else {
        return result;
      }
      continue;
    }
    result.append(line);
  }
  return inside ? std::optional<std::string>(result) : std::nullopt;
}

// Lines `first` to `last` (1-based, inclusive; 0 = from the start / to the end).
std::string lineRange(std::string_view content, std::size_t first, std::size_t last) {
  std::string result;
  std::size_t number = 0;
  for (std::size_t start = 0; start < content.size();) {
    const auto newline = content.find('\n', start);
    const auto line = content.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start + 1);
    start = newline == std::string_view::npos ? content.size() : newline + 1;
    ++number;
    if ((first == 0 || number >= first) && (last == 0 || number <= last)) result.append(line);
  }
  return result;
}

// Removes the indentation every non-blank line shares, so a region taken from
// inside a function reads as a block of its own.
std::string dedent(std::string_view content) {
  std::optional<std::string_view> common;
  for (std::size_t start = 0; start < content.size();) {
    const auto newline = content.find('\n', start);
    auto line = content.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start);
    start = newline == std::string_view::npos ? content.size() : newline + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (trim(line).empty()) continue;
    const auto indent = line.substr(0, line.size() - trimLeft(line).size());
    if (!common) {
      common = indent;
    } else {
      std::size_t shared = 0;
      while (shared < common->size() && shared < indent.size() && (*common)[shared] == indent[shared]) ++shared;
      common = common->substr(0, shared);
    }
  }
  if (!common || common->empty()) return std::string(content);
  std::string result;
  for (std::size_t start = 0; start < content.size();) {
    const auto newline = content.find('\n', start);
    const auto line = content.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start + 1);
    start = newline == std::string_view::npos ? content.size() : newline + 1;
    result.append(line.starts_with(*common) ? line.substr(common->size()) : trimLeft(line));
  }
  return result;
}

// `<!--@include: target-->` alone on a line: the target as written.
std::optional<std::string_view> markdownIncludeLine(std::string_view line) {
  if (indentation(line) > 3) return std::nullopt;
  auto text = trim(line);
  if (!text.starts_with("<!--") || !text.ends_with("-->") || text.size() < 7) return std::nullopt;
  text = trim(text.substr(4, text.size() - 7));
  if (!text.starts_with("@include:")) return std::nullopt;
  text = trim(text.substr(9));
  if (text.empty()) return std::nullopt;
  return text;
}

// Whether one UTF-8 sequence is a pictograph or symbol a heading id leaves
// out: emoji and their joiners, selectors and tags, arrows, technical and
// geometric symbols, dingbats, and the other emoji-presentation symbols.
bool symbolSequence(std::string_view sequence) {
  std::uint32_t code = 0;
  const auto lead = static_cast<unsigned char>(sequence.front());
  if (sequence.size() == 2) code = lead & 0x1fu;
  else if (sequence.size() == 3) code = lead & 0x0fu;
  else if (sequence.size() == 4) code = lead & 0x07u;
  else return false;
  for (std::size_t at = 1; at < sequence.size(); ++at) code = (code << 6) | (static_cast<unsigned char>(sequence[at]) & 0x3fu);
  return code == 0xa9 || code == 0xae || code == 0x200d || code == 0x203c || code == 0x2049 || code == 0x20e3 ||
         code == 0x2122 || code == 0x2139 || (code >= 0x2190 && code <= 0x21ff) || (code >= 0x2300 && code <= 0x23ff) ||
         (code >= 0x24c2 && code <= 0x24c2) || (code >= 0x25a0 && code <= 0x27bf) || (code >= 0x2900 && code <= 0x297f) ||
         (code >= 0x2b00 && code <= 0x2bff) || code == 0x3030 || code == 0x303d || code == 0x3297 || code == 0x3299 ||
         (code >= 0xfe00 && code <= 0xfe0f) || (code >= 0x1f000 && code <= 0x1faff) || (code >= 0xe0000 && code <= 0xe007f);
}

// Calls `take` with every line of `text`: they end with a line feed, a
// carriage return, or both.
template <typename Take>
void forEachLine(std::string_view text, Take take) {
  for (std::size_t start = 0; start < text.size();) {
    const auto end = text.find_first_of("\r\n", start);
    take(text.substr(start, end == std::string_view::npos ? end : end - start));
    if (end == std::string_view::npos) break;
    start = end + (text.substr(end).starts_with("\r\n") ? 2 : 1);
  }
}

bool blank(std::string_view text) { return text.find_first_not_of(" \t\n") == std::string_view::npos; }

// `text` without the white space around it.
std::string_view stripped(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n')) text.remove_suffix(1);
  return text;
}

// Finds the source line of a place in a block's text. Links are met in
// order, so counting goes on from the last place asked for.
class LineFinder {
 public:
  LineFinder(std::string_view text, const LineNumbers& numbers) : text_(text), numbers_(numbers) {}

  SourceLine at(std::size_t offset) {
    if (numbers_.empty()) return {};
    if (offset < counted_) counted_ = newlines_ = 0;
    newlines_ += static_cast<std::size_t>(std::count(text_.begin() + static_cast<std::ptrdiff_t>(counted_),
                                                     text_.begin() + static_cast<std::ptrdiff_t>(offset), '\n'));
    counted_ = offset;
    return numbers_[std::min(newlines_, numbers_.size() - 1)];
  }

 private:
  std::string_view text_;
  const LineNumbers& numbers_;
  std::size_t counted_ = 0;
  std::size_t newlines_ = 0;
};

class Renderer {
 public:
  Renderer(const LinkContext& context, std::size_t input_size, std::vector<MarkdownHeading>* outline,
           const MarkdownCodeRenderer& code_renderer)
      : context_(context), work_(input_size * 64 + 4096), outline_(outline), code_renderer_(code_renderer) {}

  // The whole document: its includes spliced in, its blocks, and the
  // footnotes it references.
  std::string render(Lines lines, LineNumbers numbers) {
    parse(std::move(lines), std::move(numbers));
    std::string output = children(*tree_.document, false);
    append(output, footnoteSection());
    return output;
  }

  // The text of the first level-1 heading outside every container.
  std::string title(Lines lines, LineNumbers numbers) {
    parse(std::move(lines), std::move(numbers));
    for (const Block* block : tree_.document->children) {
      if (block->kind == Block::Kind::Heading && block->level == 1) {
        auto text = headingId(inlineHtml(stripped(block->text), block->numbers)).second;
        if (!text.empty()) return text;
      }
    }
    return {};
  }

 private:
  const LinkContext& context_;
  WorkBudget work_;
  std::vector<MarkdownHeading>* outline_;
  const MarkdownCodeRenderer& code_renderer_;
  BlockTree tree_;
  std::map<std::string, std::size_t> heading_counts_;
  std::set<std::string> heading_ids_;

  // Includes: the directory of each spliced-in part relative to the document
  // (index 0 is the document itself), and how many files were included.
  std::vector<std::string> include_directories_{std::string()};
  std::size_t includes_{0};
  std::size_t included_bytes_{0};
  std::size_t tab_sets_{0};
  // Footnotes are numbered in the order of their first reference.
  struct FootnoteUse {
    std::size_t number = 0;  // 0 until first referenced
    std::size_t references = 0;
  };
  std::map<std::string, FootnoteUse> footnotes_;
  std::vector<std::string> footnote_order_;

  void parse(Lines lines, LineNumbers numbers) {
    if (context_.include_reader) expandIncludes(lines, numbers, 0, {});
    BlockOptions options;
    options.snippets = static_cast<bool>(context_.include_reader);
    options.maximum_depth = kMaximumMarkdownDepth;
    options.report = [this](const std::string& message, SourceLine where) { report(message, where); };
    tree_ = parseBlocks(lines, numbers, options, work_);
  }

  void report(const std::string& message, SourceLine where) const {
    if (context_.reporter) context_.reporter(message, where.line);
  }

  // The words an alert or container of `kind` is titled with by default.
  const std::string& label(std::string_view kind) const {
    const auto& labels = context_.labels;
    if (kind == "note") return labels.note;
    if (kind == "tip") return labels.tip;
    if (kind == "important") return labels.important;
    if (kind == "warning") return labels.warning;
    if (kind == "caution") return labels.caution;
    if (kind == "danger") return labels.danger;
    if (kind == "details") return labels.details;
    return labels.info;
  }

  // ---- includes ----

  // The path an include names, as the reader takes it: relative to the
  // document. `@/x` is the repository root's `x`, like `/x`; a relative path
  // written inside an included part is relative to that part.
  std::string includeTarget(std::string_view written, SourceLine where) const {
    if (written.starts_with("@/")) return "/" + std::string(written.substr(2));
    const auto& directory = include_directories_[where.origin];
    if (written.starts_with('/') || directory.empty()) return std::string(written);
    return directory + "/" + std::string(written);
  }

  // Keeps an include's budget: how many there are and how much they add.
  bool admitInclude(std::size_t bytes, SourceLine where) {
    if (++includes_ > kMaximumIncludes) {
      report("more than " + std::to_string(kMaximumIncludes) + " includes; the rest are left as text", where);
      return false;
    }
    if (bytes > kMaximumMarkdownInputBytes - std::min(included_bytes_, kMaximumMarkdownInputBytes)) {
      throw std::length_error("included content exceeds 512 KiB");
    }
    included_bytes_ += bytes;
    work_.add(bytes * 64);
    return true;
  }

  // Splices `<!--@include: path[#region][{from,to}]-->` lines (outside fenced
  // code) into `lines`, recursively, each included line carrying the
  // directive's line and its part's directory. An include that cannot be
  // made stays visible as text, with the problem reported.
  void expandIncludes(Lines& lines, LineNumbers& numbers, std::size_t depth, std::vector<std::string> chain) {
    std::optional<Fence> fence;
    for (std::size_t index = 0; index < lines.size(); ++index) {
      work_.spend(lines[index].size() + 1);
      if (fence) {
        if (fenceCloses(*fence, lines[index])) fence.reset();
        continue;
      }
      if ((fence = fenceStart(lines[index]))) continue;
      const auto written = markdownIncludeLine(lines[index]);
      if (!written) continue;
      const SourceLine where = numbers[index];
      const auto visible = [&](const std::string& problem) {
        report(problem, where);
        lines[index] = "\\" + std::string(trim(lines[index]));
      };
      std::string_view spec = *written;
      std::size_t from = 0, to = 0;
      if (spec.ends_with('}')) {
        const auto open = spec.rfind('{');
        const auto comma = open == std::string_view::npos ? std::string_view::npos : spec.find(',', open);
        if (comma == std::string_view::npos) { visible("include '" + std::string(*written) + "': a line range is written {from,to}"); continue; }
        const auto first = trim(spec.substr(open + 1, comma - open - 1));
        const auto last = trim(spec.substr(comma + 1, spec.size() - comma - 2));
        const auto first_number = first.empty() ? std::optional<std::size_t>(0) : smallNumber(first);
        const auto last_number = last.empty() ? std::optional<std::size_t>(0) : smallNumber(last);
        if (!first_number || !last_number || (*last_number != 0 && *last_number < *first_number)) {
          visible("include '" + std::string(*written) + "': invalid line range");
          continue;
        }
        from = *first_number;
        to = *last_number;
        spec = trim(spec.substr(0, open));
      }
      std::string region;
      if (const auto hash = spec.find('#'); hash != std::string_view::npos) {
        region = std::string(trim(spec.substr(hash + 1)));
        spec = trim(spec.substr(0, hash));
      }
      if (depth >= kMaximumIncludeDepth) { visible("include '" + std::string(spec) + "' is nested more than 4 levels deep"); continue; }
      const auto target = includeTarget(spec, where);
      if (std::find(chain.begin(), chain.end(), target) != chain.end()) {
        visible("include '" + std::string(spec) + "' would include itself (directly or through other includes)");
        continue;
      }
      const auto included = context_.include_reader(target, true, where.line);
      if (!included) { lines[index] = "\\" + std::string(trim(lines[index])); continue; }
      std::string content(markdownBody(included->content));
      if (!region.empty()) {
        auto part = extractRegion(content, region);
        if (!part) { visible("include '" + std::string(spec) + "' has no region '" + region + "'"); continue; }
        content = std::move(*part);
      }
      if (from != 0 || to != 0) content = lineRange(content, from, to);
      if (!admitInclude(content.size(), where)) { lines[index] = "\\" + std::string(trim(lines[index])); continue; }
      include_directories_.push_back(included->directory);
      const std::size_t origin = include_directories_.size() - 1;
      Lines part;
      LineNumbers part_numbers;
      forEachLine(content, [&](std::string_view line) {
        part.emplace_back(line);
        part_numbers.push_back({where.line, origin});
      });
      auto inner_chain = chain;
      inner_chain.push_back(target);
      expandIncludes(part, part_numbers, depth + 1, std::move(inner_chain));
      const auto at = static_cast<std::ptrdiff_t>(index);
      lines.erase(lines.begin() + at);
      numbers.erase(numbers.begin() + at);
      lines.insert(lines.begin() + at, part.begin(), part.end());
      numbers.insert(numbers.begin() + at, part_numbers.begin(), part_numbers.end());
      index += part.size();
      --index;  // the loop's ++ moves past the spliced part
    }
  }

  // `<<< path[#region|#Lfrom-Lto][{lines lang[:line-numbers]}][ [title]]`:
  // the file (or part of it) as a code block. `chrome` adds the title bar.
  std::string snippet(std::string_view spec, SourceLine where, bool chrome, CodeInfo* parsed = nullptr) {
    const std::string written(trim(spec));
    const auto asText = [&](const std::string& problem) {
      if (!problem.empty()) report(problem, where);
      return "<p>" + escaped("<<< " + written) + "</p>\n";
    };
    std::string_view rest = written;
    std::string title;
    if (rest.ends_with(']')) {
      const auto open = rest.rfind(" [");
      if (open != std::string_view::npos) {
        title = std::string(trim(rest.substr(open + 2, rest.size() - open - 3)));
        rest = trim(rest.substr(0, open));
      }
    }
    std::string meta;
    if (rest.ends_with('}')) {
      const auto open = rest.rfind('{');
      if (open == std::string_view::npos) return asText("snippet '" + written + "': unbalanced {");
      meta = std::string(trim(rest.substr(open + 1, rest.size() - open - 2)));
      rest = trim(rest.substr(0, open));
    }
    std::string region;
    if (const auto hash = rest.find('#'); hash != std::string_view::npos) {
      region = std::string(rest.substr(hash + 1));
      rest = rest.substr(0, hash);
    }
    const std::string path(trim(rest));
    if (path.empty()) return asText("snippet '" + written + "' names no file");
    // The braces hold line ranges and/or a language with options, in either
    // order: `{1,3}`, `{js}`, `{2-4 ts:line-numbers}`.
    std::string language;
    std::string options;
    std::string ranges;
    for (std::size_t start = 0; start < meta.size();) {
      auto end = meta.find_first_of(" \t", start);
      if (end == std::string::npos) end = meta.size();
      const auto word = std::string_view(meta).substr(start, end - start);
      if (!word.empty()) {
        if (lineRanges(word)) ranges = std::string(word);
        else if (word.starts_with(':')) options += " " + std::string(word);
        else {
          const auto colon = word.find(':');
          language = std::string(word.substr(0, colon));
          if (colon != std::string_view::npos) options += " " + std::string(word.substr(colon));
        }
      }
      start = end + 1;
    }
    if (includes_ >= kMaximumIncludes) return asText("more than " + std::to_string(kMaximumIncludes) + " includes");
    const auto included = context_.include_reader(includeTarget(path, where), false, where.line);
    if (!included) return asText({});
    std::string code(withoutByteOrderMark(included->content));
    if (!region.empty()) {
      std::size_t first = 0, last = 0;
      if (region.size() > 1 && region.front() == 'L') {
        // GitHub's line anchors: #L10 or #L10-L20.
        const auto dash = region.find('-');
        const auto first_number = smallNumber(std::string_view(region).substr(1, dash == std::string::npos ? std::string::npos : dash - 1));
        std::optional<std::size_t> last_number = first_number;
        if (dash != std::string::npos) {
          const auto end = std::string_view(region).substr(dash + 1);
          last_number = end.starts_with('L') ? smallNumber(end.substr(1)) : std::nullopt;
        }
        if (!first_number || !last_number || *first_number == 0 || *last_number < *first_number) {
          return asText("snippet '" + written + "': invalid line range '#" + region + "'");
        }
        first = *first_number;
        last = *last_number;
        code = dedent(lineRange(code, first, last));
      } else {
        auto part = extractRegion(code, region);
        if (!part) return asText("snippet '" + path + "' has no region '" + region + "'");
        code = dedent(*part);
      }
    }
    if (!isValidUtf8(code)) return asText("snippet '" + path + "' is not valid UTF-8 text");
    if (!admitInclude(code.size(), where)) return asText({});
    if (!code.empty() && code.back() != '\n') code.push_back('\n');
    CodeInfo info = parseCodeInfo((language.empty() ? std::string() : language) + options +
                                  (ranges.empty() ? std::string() : " {" + ranges + "}"));
    info.title = title;
    const auto slash = path.rfind('/');
    const auto dot = path.rfind('.');
    if (info.language.empty() && dot != std::string::npos && (slash == std::string::npos || dot > slash + 1)) {
      info.language = path.substr(dot + 1);
      if (!std::all_of(info.language.begin(), info.language.end(), [](unsigned char byte) { return languageByte(byte); })) {
        info.language.clear();
      }
    }
    const Language highlighter = language.empty() ? detectLanguage(path, code) : languageForName(language);
    if (parsed != nullptr) {
      *parsed = info;
      if (parsed->title.empty()) parsed->title = path.substr(slash == std::string::npos ? 0 : slash + 1);
    }
    return codeBlock(info, code, highlighter, where, chrome);
  }

  // ---- math ----

  // A formula as MathML; what the converter could not understand is marked
  // in place and reported.
  std::string math(std::string_view tex, bool display, SourceLine where) {
    work_.spend(tex.size() * 8 + 64);
    auto rendered = renderTexMath(tex, display);
    for (const auto& error : rendered.errors) report("math: " + error, where);
    return std::move(rendered.html);
  }

  // ---- code blocks ----

  // A fenced or included block of code: what the application's renderer makes
  // of it (a diagram), else highlighted code with the info string's title,
  // marked lines and line numbers. `chrome` adds the title bar; a tab of a
  // code group shows its title as the tab's label instead.
  std::string codeBlock(const CodeInfo& info, std::string_view code, Language language, SourceLine where, bool chrome) {
    if (code_renderer_) {
      if (const auto rendered = code_renderer_(info.language, code)) return *rendered;
    }
    if (info.language == "math") return math(code, true, where) + "\n";
    const auto lines = markCodeLines(code, info);
    const bool numbered = info.line_numbers.value_or(context_.line_numbers);
    bool highlighted = false, diff = false, focus = false, flagged = false;
    std::string kept;
    for (const auto& line : lines) {
      highlighted = highlighted || line.highlighted;
      diff = diff || line.added || line.removed;
      focus = focus || line.focused;
      flagged = flagged || line.warning || line.error;
      append(kept, line.text);
      append(kept, "\n");
    }
    std::string html = highlightHtml(kept, language);
    if (html.size() > kMaximumMarkdownOutputBytes / 2) html = escaped(kept);
    std::string pre = "<pre";
    const bool per_line = numbered || highlighted || diff || focus || flagged;
    if (per_line) {
      pre += " class=\"code-lines";
      if (numbered) pre += " line-numbers";
      if (highlighted) pre += " has-highlighted";
      if (diff) pre += " has-diff";
      if (focus) pre += " has-focused";
      pre += "\"";
    }
    pre += "><code";
    if (!info.language.empty()) pre += " class=\"language-" + escaped(info.language) + "\"";
    pre += ">";
    if (!per_line) {
      append(pre, html);
    } else {
      std::size_t number = 0;
      for (std::size_t start = 0; start < html.size() && number < lines.size(); ++number) {
        const auto newline = html.find('\n', start);
        const auto content = std::string_view(html).substr(start, newline == std::string::npos ? std::string::npos : newline - start);
        start = newline == std::string::npos ? html.size() : newline + 1;
        const auto& line = lines[number];
        std::string classes = "line";
        if (line.highlighted) classes += " highlighted";
        if (line.added) classes += " diff add";
        if (line.removed) classes += " diff remove";
        if (line.focused) classes += " focused";
        if (line.warning) classes += " warning";
        if (line.error) classes += " error";
        append(pre, "<span class=\"" + classes + "\">");
        if (numbered) {
          append(pre, "<span class=\"line-number\" aria-hidden=\"true\">" + std::to_string(info.first_number + number) + "</span>");
        }
        append(pre, content);
        append(pre, "</span>\n");
      }
    }
    pre += "</code></pre>\n";
    if (!chrome || info.title.empty()) return pre;
    return "<div class=\"code-block\"><div class=\"code-title\">" + escaped(info.title) + "</div>" + pre + "</div>\n";
  }

  // ---- blocks ----

  // The blocks inside `parent`. `tight`: paragraphs of a list without blank
  // lines go without <p>. `lead` is HTML placed at the start of the first
  // block, a paragraph whose first `skip` bytes it stands for (the checkbox
  // of a task-list item).
  std::string children(const Block& parent, bool tight, std::string_view lead = {}, std::size_t skip = 0) {
    std::string output;
    for (const Block* child : parent.children) {
      append(output, lead.empty() ? block(*child, tight) : paragraph(*child, tight, lead, skip));
      lead = {};
    }
    return output;
  }

  std::string block(const Block& block, bool tight) {
    using Kind = Block::Kind;
    switch (block.kind) {
      case Kind::Paragraph: return paragraph(block, tight);
      case Kind::Heading: return heading(block);
      case Kind::Rule: return "<hr>\n";
      case Kind::Code: {
        const std::string code = block.numbers.empty() ? std::string() : block.text + "\n";
        if (!block.fenced) return "<pre><code>" + escaped(code) + "</code></pre>\n";
        const CodeInfo info = parseCodeInfo(block.name);
        return codeBlock(info, code, languageForName(info.language), block.where, true);
      }
      case Kind::Literal: return "<pre>" + escaped(block.text) + "\n</pre>\n";
      case Kind::Html: return htmlBlock(block, tight);
      case Kind::Formula: return math(block.text, true, block.where) + "\n";
      case Kind::Snippet: return snippet(block.text, block.where, true);
      case Kind::Table: return table(block);
      case Kind::Quote:
        if (!block.name.empty()) return callout(block.name, escaped(label(block.name)), block);
        return "<blockquote>\n" + children(block, false) + "</blockquote>\n";
      case Kind::List: return list(block);
      case Kind::DefinitionList: return definitionList(block);
      case Kind::Details:
        return std::string(block.open ? "<details open>" : "<details>") +
               (block.title.empty() ? "" : "<summary>" + title(block, {}) + "</summary>") + "\n" + children(block, false) +
               "</details>\n";
      case Kind::Container: return container(block);
      default: return {};  // a footnote is shown at the end; the rest only occurs inside the blocks above
    }
  }

  std::string paragraph(const Block& block, bool tight, std::string_view lead = {}, std::size_t skip = 0) {
    const auto text = stripped(std::string_view(block.text).substr(skip));
    const InlineTree tree = parseInlines(text, inlineOptions(), work_);
    LineFinder lines(text, block.numbers);
    // An image with a caption, alone in its paragraph, is a figure.
    const std::uint32_t figure = lead.empty() ? captionedImage(tree) : 0;
    bool shown = false;
    const std::string html = inlineHtml(tree, lines, true, figure, &shown);
    if (shown) {
      const auto& caption = tree.links[tree.nodes[figure].link].caption;
      return "<figure>" + html + "<figcaption>" + inlineHtml(caption, {block.where}) + "</figcaption></figure>\n";
    }
    if (blank(html) && lead.empty()) return {};
    return (tight ? "" : "<p>") + std::string(lead) + html + (tight ? "\n" : "</p>\n");
  }

  std::string heading(const Block& block) {
    const auto rendered = inlineHtml(stripped(block.text), block.numbers);
    const auto [id, plain] = headingId(rendered);
    if (outline_ != nullptr && block.parent == tree_.document) outline_->push_back({static_cast<int>(block.level), id, plain});
    const std::string level = std::to_string(block.level);
    return "<h" + level + " id=\"" + escaped(id) + "\">" + rendered + "</h" + level + ">\n";
  }

  // HTML is shown as text, apart from the few tags that are allowed anywhere
  // and comments, which are not shown at all. As in HTML itself, nothing in
  // it is Markdown.
  std::string htmlBlock(const Block& block, bool tight) {
    std::string html;
    if (block.html == HtmlBlock::Tag || (block.html == HtmlBlock::Comment && block.closed)) {
      html = inlineHtml(stripped(block.text), block.numbers, true, false);
    } else if (block.html != HtmlBlock::Comment) {
      html = escaped(stripped(block.text));
    }
    html = std::string(stripped(html));
    if (html.empty()) return {};
    return (tight ? "" : "<p>") + html + (tight ? "\n" : "</p>\n");
  }

  std::string list(const Block& block) {
    std::string items;
    bool tasks = false;
    for (const Block* item : block.children) {
      std::string_view checkbox;
      std::size_t skip = 0;
      if (!item->children.empty() && item->children.front()->kind == Block::Kind::Paragraph) {
        if (const auto task = taskMarker(item->children.front()->text)) {
          checkbox = task->checked ? "<input type=\"checkbox\" disabled checked> " : "<input type=\"checkbox\" disabled> ";
          skip = task->length;
          tasks = true;
        }
      }
      append(items, checkbox.empty() ? "<li>" : "<li class=\"task-list-item\">");
      append(items, children(*item, !block.loose, checkbox, skip));
      append(items, "</li>\n");
    }
    const std::string tag = block.ordered ? "ol" : "ul";
    return "<" + tag + (tasks ? " class=\"contains-task-list\"" : "") +
           (block.ordered && block.start != "1" ? " start=\"" + block.start + "\"" : "") + ">\n" + items + "</" + tag + ">\n";
  }

  std::string definitionList(const Block& block) {
    std::string output = "<dl>\n";
    for (const Block* child : block.children) {
      if (child->kind == Block::Kind::Term) append(output, "<dt>" + inlineHtml(child->text, child->numbers) + "</dt>\n");
      else append(output, "<dd>" + children(*child, !child->loose) + "</dd>\n");
    }
    append(output, "</dl>\n");
    return output;
  }

  std::string table(const Block& block) {
    std::string output = "<table><thead><tr>";
    tableRow(output, block.header, block.alignment, "th");
    append(output, "</tr></thead><tbody>\n");
    for (const auto& row : block.rows) {
      append(output, "<tr>");
      tableRow(output, row, block.alignment, "td");
      append(output, "</tr>\n");
    }
    append(output, "</tbody></table>\n");
    return output;
  }

  void tableRow(std::string& output, const TableRow& row, const std::vector<std::string>& alignment, const std::string& tag) {
    for (std::size_t index = 0; index < alignment.size(); ++index) {
      append(output, "<" + tag + " class=\"align-" + alignment[index] + "\">");
      if (index < row.cells.size()) append(output, inlineHtml(row.cells[index], {row.where}));
      append(output, "</" + tag + ">");
    }
  }

  // ---- containers ----

  // A container's or tab's title as HTML, or `fallback` when it has none.
  std::string title(const Block& block, std::string_view fallback) {
    if (block.title.empty()) return escaped(fallback);
    return inlineHtml(block.title, {block.title_where.line != 0 ? block.title_where : block.where});
  }

  std::string callout(std::string_view kind, const std::string& title, const Block& block) {
    return "<div class=\"alert alert-" + std::string(kind) + "\"><p class=\"alert-title\">" + title + "</p>\n" +
           children(block, false) + "</div>\n";
  }

  // Radio inputs and labels, then the panels: CSS shows the panel of the
  // checked input, so the tabs work without a script (and on the dashboard,
  // whose policy allows none).
  std::string tabSet(std::size_t number, std::string_view kind, const std::vector<std::string>& labels,
                     const std::vector<std::string>& panels) {
    const std::string id = "tabs:" + std::to_string(number);
    std::string out = "<div class=\"tabbed " + std::string(kind) + "\">";
    for (std::size_t index = 0; index < labels.size(); ++index) {
      const std::string input = id + ":" + std::to_string(index + 1);
      out += "<input type=\"radio\" class=\"tab-input\" name=\"" + id + "\" id=\"" + input + "\"" + (index == 0 ? " checked" : "") +
             "><label class=\"tab-label\" for=\"" + input + "\">" + labels[index] + "</label>";
    }
    out += "<div class=\"tab-panels\">";
    for (const auto& panel : panels) out += "<div class=\"tab-panel\">" + panel + "</div>";
    out += "</div></div>\n";
    return out;
  }

  std::string container(const Block& block) {
    if (block.name == "details") {
      return std::string(block.open ? "<details class=\"details-container\" open>" : "<details class=\"details-container\">") +
             "<summary>" + title(block, label("details")) + "</summary>\n" + children(block, false) + "</details>\n";
    }
    if (block.name != "code-group" && block.name != "tabs") return callout(block.name, title(block, label(block.name)), block);
    // A tab set is numbered before its panels render, so ids follow the
    // document's order even when sets nest.
    const std::size_t number = ++tab_sets_;
    const bool code_group = block.name == "code-group";
    std::string before;
    std::vector<std::string> labels, panels;
    for (const Block* child : block.children) {
      if (code_group && child->kind == Block::Kind::Code && child->fenced) {
        // Every fenced block or `<<<` snippet starts a tab; anything else
        // joins the tab before it.
        const std::string code = child->numbers.empty() ? std::string() : child->text + "\n";
        const CodeInfo info = parseCodeInfo(child->name);
        labels.push_back(escaped(!info.title.empty()      ? info.title
                                 : !info.language.empty() ? info.language
                                                          : std::to_string(labels.size() + 1)));
        panels.push_back(codeBlock(info, code, languageForName(info.language), child->where, false));
      } else if (code_group && child->kind == Block::Kind::Snippet) {
        CodeInfo info;
        panels.push_back(snippet(child->text, child->where, false, &info));
        labels.push_back(escaped(!info.title.empty() ? info.title : std::to_string(labels.size() + 1)));
      } else if (child->kind == Block::Kind::Tab) {
        // A label is a control, so nothing in it can be a link.
        labels.push_back(inlineHtml(child->title, {child->title_where}, false));
        panels.push_back(children(*child, false));
      } else {
        append(panels.empty() ? before : panels.back(), this->block(*child, false));
      }
    }
    return before + tabsOrPanels(number, code_group ? "code-group" : "tab-set", labels, panels, block.where);
  }

  // A tab set, or -- with more tabs than the stylesheet can switch -- the
  // panels one after the other under their labels, reported.
  std::string tabsOrPanels(std::size_t number, std::string_view kind, const std::vector<std::string>& labels,
                           const std::vector<std::string>& panels, SourceLine where) {
    if (labels.empty()) return {};
    if (labels.size() <= kMaximumTabs) return tabSet(number, kind, labels, panels);
    report("a tab set has more than " + std::to_string(kMaximumTabs) + " tabs; they are shown one after another", where);
    std::string out;
    for (std::size_t index = 0; index < labels.size(); ++index) {
      out += "<p class=\"tab-label\">" + labels[index] + "</p>\n" + panels[index];
    }
    return out;
  }

  // ---- footnotes ----

  // A reference to a defined footnote: the next number, or the one the note
  // already has.
  std::string footnoteReference(const std::string& key) {
    FootnoteUse& note = footnotes_[key];
    if (note.number == 0) {
      footnote_order_.push_back(key);
      note.number = footnote_order_.size();
    }
    ++note.references;
    const std::string number = std::to_string(note.number);
    const std::string id = "fnref:" + number + (note.references > 1 ? ":" + std::to_string(note.references) : "");
    return "<sup class=\"footnote-ref\"><a href=\"#fn:" + number + "\" id=\"" + id + "\">" + number + "</a></sup>";
  }

  // The referenced footnotes in order of first reference, each with links
  // back to every reference. A footnote may reference another, so the list
  // can grow while it is rendered.
  std::string footnoteSection() {
    if (footnote_order_.empty()) return {};
    std::vector<std::string> bodies;
    for (std::size_t index = 0; index < footnote_order_.size(); ++index) {
      bodies.push_back(children(*tree_.footnotes.at(footnote_order_[index]), false));
    }
    std::string out = "<section class=\"footnotes\" aria-label=\"" + escaped(context_.labels.footnotes) + "\">\n<ol>\n";
    for (std::size_t index = 0; index < footnote_order_.size(); ++index) {
      const FootnoteUse& note = footnotes_[footnote_order_[index]];
      const std::string number = std::to_string(note.number);
      std::string backrefs;
      for (std::size_t reference = 1; reference <= note.references; ++reference) {
        const std::string suffix = reference > 1 ? ":" + std::to_string(reference) : "";
        backrefs += " <a href=\"#fnref:" + number + suffix + "\" class=\"footnote-backref\" aria-label=\"" +
                    escaped(context_.labels.back_to_reference + " " + number + (reference > 1 ? "-" + std::to_string(reference) : "")) +
                    "\">\xe2\x86\xa9</a>";
      }
      std::string& body = bodies[index];
      constexpr std::string_view kParagraphEnd = "</p>\n";
      if (body.ends_with(kParagraphEnd)) body.insert(body.size() - kParagraphEnd.size(), backrefs);
      else body += "<p>" + backrefs.substr(1) + "</p>\n";
      append(out, "<li id=\"fn:" + number + "\">\n" + body + "</li>\n");
    }
    append(out, "</ol>\n</section>\n");
    return out;
  }

  // ---- inline elements ----

  InlineOptions inlineOptions(bool markdown = true) const { return {&tree_.definitions, &tree_.footnotes, markdown}; }

  // The markup of a text that lies in the lines `numbers`. `links`: whether
  // it may hold links; without, they show as their text. `markdown` is false
  // for HTML, where only tags, comments and character references count.
  std::string inlineHtml(std::string_view text, const LineNumbers& numbers, bool links = true, bool markdown = true) {
    const InlineTree tree = parseInlines(text, inlineOptions(markdown), work_);
    LineFinder lines(text, numbers);
    return inlineHtml(tree, lines, links);
  }

  // The image that makes its paragraph a figure: it has a caption and is all
  // there is, by itself or as the label of a link. 0 when there is none.
  static std::uint32_t captionedImage(const InlineTree& tree) {
    std::uint32_t index = tree.nodes[0].first;
    while (index != 0 && tree.nodes[index].next == 0) {
      const InlineNode& node = tree.nodes[index];
      if (node.kind == InlineNode::Kind::Image) return tree.links[node.link].has_caption ? index : 0;
      if (node.kind != InlineNode::Kind::Link) return 0;
      index = node.first;
    }
    return 0;
  }

  // An open element while the tree is written, without recursion: how deep
  // emphasis nests is up to the document.
  struct Frame {
    std::uint32_t next = 0;    // the element to write next
    std::string closing;       // what ends this one
    std::size_t tags = 0;      // the allowed tags open where it started
    bool linked = false;       // inside a link, where no other can be
  };

  std::string inlineHtml(const InlineTree& tree, LineFinder& lines, bool links, std::uint32_t figure = 0, bool* figure_shown = nullptr) {
    using Kind = InlineNode::Kind;
    std::string output;
    std::vector<Frame> frames{{tree.nodes[0].first, {}, 0, !links}};
    // The allowed tags open at this point. One still open where the element
    // around it ends is closed there, so none leaks into the rest of the page.
    std::vector<std::string_view> tags;
    while (!frames.empty()) {
      Frame& frame = frames.back();
      if (frame.next == 0) {
        for (; tags.size() > frame.tags; tags.pop_back()) append(output, "</" + std::string(tags.back()) + ">");
        append(output, frame.closing);
        frames.pop_back();
        continue;
      }
      const InlineNode& node = tree.nodes[frame.next];
      const bool is_figure = frame.next == figure;
      const bool linked = frame.linked;
      const bool deep = frames.size() + tags.size() >= kMaximumInlineDepth;
      frame.next = node.next;
      work_.spend(1);
      const auto enter = [&](std::string_view opening, std::string closing, bool in_link) {
        append(output, opening);
        frames.push_back({node.first, std::move(closing), tags.size(), in_link});
      };
      const auto emphasis = [&](std::string_view tag, std::size_t markers) {
        const std::string written(markers, node.delimiter);
        if (deep) enter(written, written, linked);
        else enter("<" + std::string(tag) + ">", "</" + std::string(tag) + ">", linked);
      };
      switch (node.kind) {
        case Kind::Text: {
          std::string text(tree.text(node));
          for (; frame.next != 0 && tree.nodes[frame.next].kind == Kind::Text; frame.next = tree.nodes[frame.next].next) {
            text += tree.text(tree.nodes[frame.next]);
          }
          writeText(output, text, linked);
          break;
        }
        case Kind::Verbatim: escape(output, tree.range(node)); break;
        case Kind::SoftBreak: append(output, "\n"); break;
        case Kind::HardBreak: append(output, "<br>\n"); break;
        case Kind::Code: append(output, "<code>" + escaped(tree.text(node)) + "</code>"); break;
        case Kind::Formula: append(output, math(tree.range(node), node.flag, lines.at(node.begin))); break;
        case Kind::Tag: {
          const auto name = tree.text(node);
          if (name == "br" || name == "wbr") {
            append(output, "<" + std::string(name) + ">");
          } else if (!node.flag && !deep) {
            append(output, "<" + std::string(name) + ">");
            tags.push_back(name);
          } else if (node.flag && tags.size() > frame.tags && tags.back() == name) {
            append(output, "</" + std::string(name) + ">");
            tags.pop_back();
          } else {
            escape(output, tree.range(node));  // closes nothing that is open here
          }
          break;
        }
        case Kind::Emphasis: emphasis("em", 1); break;
        case Kind::Strong: emphasis("strong", 2); break;
        case Kind::Strike: emphasis("del", 2); break;
        case Kind::Footnote:
          if (linked) escape(output, tree.range(node));
          else append(output, footnoteReference(std::string(tree.text(node))));
          break;
        case Kind::Autolink: {
          const auto text = tree.text(node);
          if (linked) {
            escape(output, text);
            break;
          }
          const std::string destination = (node.flag ? "mailto:" : text.starts_with("www.") ? "http://" : "") + std::string(text);
          const auto target = linkTarget(destination, false, context_, lines.at(node.begin).line);
          if (target.url) {
            append(output, "<a href=\"" + escaped(*target.url) + "\">" + escaped(text) + "</a>");
          } else {
            escape(output, node.angle ? tree.range(node) : text);
            // `<key:value>` has the form of an autolink but is a placeholder
            // more often than not; `<scheme://…>` is meant as a link.
            if (node.angle && text.find("://") != std::string_view::npos) reportLink(text, false, target, lines.at(node.begin));
          }
          break;
        }
        case Kind::Link: {
          if (linked) {
            enter({}, {}, true);
            break;
          }
          const InlineLink& link = tree.links[node.link];
          const auto url = deep ? std::nullopt : resolve(link, false, lines.at(node.begin));
          if (!url) {
            escape(output, tree.range(node));  // as written: a visible gap is better than a link to nowhere
            break;
          }
          enter("<a href=\"" + escaped(*url) + "\"" + (link.has_title ? " title=\"" + escaped(link.title) + "\"" : "") + ">", "</a>", true);
          break;
        }
        case Kind::Image: {
          const InlineLink& link = tree.links[node.link];
          const SourceLine where = lines.at(node.begin);
          if (!link.problem.empty()) report(link.problem, where);
          const auto url = link.tag && !link.problem.empty() ? std::nullopt : resolve(link, true, where);
          if (!url) {
            escape(output, tree.range(node));
            break;
          }
          append(output, "<img src=\"" + escaped(*url) + "\"" + (link.has_title ? " title=\"" + escaped(link.title) + "\"" : "") +
                             " alt=\"" + escaped(plainText(tree, node)) + "\"" +
                             (link.width.empty() ? "" : " width=\"" + link.width + "\"") +
                             (link.height.empty() ? "" : " height=\"" + link.height + "\"") + " loading=\"lazy\">");
          if (is_figure) {
            if (figure_shown != nullptr) *figure_shown = true;
          } else if (link.has_caption) {
            report("an image has a caption only when it is alone in its paragraph", where);
            escape(output, tree.source.substr(link.attributes, node.end - link.attributes));
          }
          break;
        }
      }
    }
    return output;
  }

  // Text, with the e-mail addresses in it linked as on GitHub: letters,
  // digits and `.+-_`, an `@`, and a host name with a dot in it that ends
  // with a letter.
  void writeText(std::string& output, std::string_view text, bool linked) {
    std::size_t written = 0;
    for (auto at = linked ? std::string_view::npos : text.find('@'); at != std::string_view::npos; at = text.find('@', at + 1)) {
      const auto in = [&](std::size_t index, std::string_view others) {
        return alphanumeric(static_cast<unsigned char>(text[index])) || others.find(text[index]) != std::string_view::npos;
      };
      std::size_t begin = at;
      while (begin > written && in(begin - 1, ".+-_")) --begin;
      std::size_t end = at + 1;
      std::size_t dots = 0;
      for (; end < text.size(); ++end) {
        if (text[end] == '.') {
          if (end + 1 >= text.size() || !in(end + 1, {})) break;
          ++dots;
        } else if (!in(end, "-_")) {
          break;
        }
      }
      if (begin == at || dots == 0 || (end < text.size() && text[end] == '@') ||
          std::isalpha(static_cast<unsigned char>(text[end - 1])) == 0) continue;
      escape(output, text.substr(written, begin - written));
      const std::string address(text.substr(begin, end - begin));
      append(output, "<a href=\"mailto:" + address + "\">" + address + "</a>");
      written = end;
      at = end - 1;
    }
    escape(output, text.substr(written));
  }

  // A link's href or an image's src, resolved from where its text came from.
  // What cannot be one is reported.
  std::optional<std::string> resolve(const InlineLink& link, bool image, SourceLine where) const {
    const auto target = linkTarget(link.destination, image, context_, where.line, include_directories_[where.origin]);
    if (!target.url) reportLink(link.destination, image, target, where);
    return target.url;
  }

  void reportLink(std::string_view destination, bool image, const LinkTarget& target, SourceLine where) const {
    if (target.problem.empty()) return;  // the resolver has reported it
    report(std::string(image ? "image" : "link") + " target " + quoted(destination) + " " + target.problem, where);
  }

  // The heading's unique id and its plain text (for an outline).
  std::pair<std::string, std::string> headingId(std::string_view rendered) {
    // Slugs follow the heading's displayed text, so links contribute their
    // label and images their alternative text rather than their destinations.
    // Only markup generated by inlineHtml is stripped; escaped raw HTML stays
    // visible, just as it does in the heading itself.
    std::string text;
    for (std::size_t index = 0; index < rendered.size();) {
      work_.spend(1);
      if (rendered[index] == '<') {
        const auto end = rendered.find('>', index + 1);
        if (end == std::string_view::npos) break;
        const auto tag = rendered.substr(index, end + 1 - index);
        // A formula contributes what it shows, not its TeX annotation; a
        // footnote reference contributes nothing.
        const auto skipTo = [&](std::string_view closing) {
          const auto stop = rendered.find(closing, end);
          return stop == std::string_view::npos ? rendered.size() : stop + closing.size();
        };
        if (tag.starts_with("<annotation")) {
          work_.spend(end - index);
          index = skipTo("</annotation>");
          continue;
        }
        if (tag.starts_with("<sup class=\"footnote-ref\">")) {
          work_.spend(end - index);
          index = skipTo("</sup>");
          continue;
        }
        if (tag.starts_with("<img ")) {
          const auto alt = tag.find(" alt=\"");
          if (alt != std::string_view::npos) {
            const auto finish = tag.find('"', alt + 6);
            if (finish != std::string_view::npos) append(text, tag.substr(alt + 6, finish - alt - 6));
          }
        } else if (tag == "<br>") append(text, " ");
        work_.spend(end - index);
        index = end + 1;
      } else append(text, rendered.substr(index++, 1));
    }
    std::string plain;
    for (std::size_t index = 0; index < text.size();) {
      work_.spend(1);
      const auto rest = std::string_view(text).substr(index);
      bool decoded = false;
      for (const auto& [entity, character] :
           {std::pair<std::string_view, char>{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'},
            {"&quot;", '"'}, {"&#39;", '\''}}) {
        if (rest.starts_with(entity)) {
          plain += character;
          index += entity.size();
          decoded = true;
          break;
        }
      }
      if (!decoded) plain += text[index++];
    }
    std::string result;
    bool space = false;
    for (std::size_t at = 0; at < plain.size(); ++at) {
      const auto byte = static_cast<unsigned char>(plain[at]);
      if (byte >= 0x80) {
        // Letters of any script stay; emoji and other pictographs, arrows
        // and dingbats do not, as on GitHub.
        const std::size_t length = byte >= 0xf0 ? 4 : byte >= 0xe0 ? 3 : byte >= 0xc0 ? 2 : 1;
        const auto sequence = std::string_view(plain).substr(at, length);
        if (!symbolSequence(sequence)) {
          if (space) result += '-';
          result += sequence;
          space = false;
        }
        at += sequence.size() - 1;
        continue;
      }
      if (byte == ' ' || byte == '\t' || byte == '\n') space = !result.empty();
      else if ((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-' || byte == '_') {
        if (space) result += '-';
        result += static_cast<char>(byte);
        space = false;
      } else if (byte >= 'A' && byte <= 'Z') {
        if (space) result += '-';
        result += static_cast<char>(byte - 'A' + 'a');
        space = false;
      }
    }
    if (result.empty()) result = "section";
    auto& count = heading_counts_[result];
    std::string candidate;
    do {
      candidate = result + (count == 0 ? "" : "-" + std::to_string(count));
      ++count;
    } while (!heading_ids_.insert(candidate).second);
    // A heading may span lines; its text is one.
    std::replace(plain.begin(), plain.end(), '\n', ' ');
    return {candidate, std::string(trim(plain))};
  }
};

// Front matter is read with the shared YAML subset. The block handed to the
// parser starts with a blank line standing in for the opening fence, so the
// line numbers in its messages are the file's own.
constexpr YamlBounds kFrontMatterYamlBounds{
    kMaximumFrontMatterBytes + 2,
    4096,
    kMaximumFrontMatterLines + 2,
    kMaximumFrontMatterKeyBytes,
    kMaximumFrontMatterValueBytes,
    4 * kMaximumFrontMatterValueBytes,
    64,
    kMaximumFrontMatterLines,
    kMaximumFrontMatterLines,
    8,
};
constexpr YamlDialect kFrontMatterYamlDialect{kFrontMatterYamlBounds, "front matter", "the front matter"};

bool fenceLine(std::string_view line, std::string_view marker) {
  return line.starts_with(marker) && trim(line.substr(marker.size())).empty();
}

bool hasOnlyFrontMatterKeyBytes(std::string_view key) {
  return std::all_of(key.begin(), key.end(), [](char character) {
    const auto byte = static_cast<unsigned char>(character);
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '.' ||
           byte == '_' || byte == '-';
  });
}

// The `key` of a flat `key: value` line, or empty when the line has no such
// shape. `rest` receives what follows the colon.
std::string_view frontMatterKey(std::string_view line, std::string_view& rest) {
  const auto colon = line.find(':');
  if (colon == std::string_view::npos || colon == 0) return {};
  if (colon + 1 < line.size() && line[colon + 1] != ' ') return {};
  const auto key = line.substr(0, colon);
  if (!hasOnlyFrontMatterKeyBytes(key)) return {};
  rest = trim(line.substr(colon + 1));
  return key;
}

// A document's lines and where each one is from.
void readLines(std::string_view source, std::size_t first_line, Lines& lines, LineNumbers& numbers) {
  if (source.size() > kMaximumMarkdownInputBytes) throw std::length_error("Markdown input exceeds 512 KiB");
  forEachLine(withoutByteOrderMark(source), [&](std::string_view line) {
    lines.emplace_back(line);
    numbers.push_back({first_line + numbers.size(), 0});
  });
}

}  // namespace

std::string renderMarkdown(std::string_view source, const LinkContext& context,
                           std::vector<MarkdownHeading>* outline, const MarkdownCodeRenderer& code_renderer) {
  if (outline != nullptr) outline->clear();
  Lines lines;
  LineNumbers numbers;
  readLines(source, context.first_line, lines, numbers);
  return Renderer(context, source.size(), outline, code_renderer).render(std::move(lines), std::move(numbers));
}

std::string markdownTitle(std::string_view source) {
  LinkContext context;
  context.resolver = [](std::string_view target, bool, std::size_t) { return std::optional<std::string>(target); };
  Lines lines;
  LineNumbers numbers;
  readLines(source, 1, lines, numbers);
  const MarkdownCodeRenderer no_renderer;
  return Renderer(context, source.size(), nullptr, no_renderer).title(std::move(lines), std::move(numbers));
}

bool isValidFrontMatterKey(std::string_view key) {
  return !key.empty() && key.size() <= kMaximumFrontMatterKeyBytes && hasOnlyFrontMatterKeyBytes(key);
}

std::optional<FrontMatter> splitFrontMatter(std::string_view file) {
  // A byte order mark, which some editors put first, is not part of line 1.
  const auto source = withoutByteOrderMark(file);
  // Physical lines up to the closing fence, without newlines or a trailing CR;
  // lines[0] is the opening fence.
  std::vector<std::string_view> lines;
  std::size_t body_offset = std::string_view::npos;
  for (std::size_t start = 0; start <= source.size();) {
    const auto newline = source.find('\n', start);
    const auto end = newline == std::string_view::npos ? source.size() : newline;
    auto line = source.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (lines.empty()) {
      if (!fenceLine(line, "---")) return {};
    } else {
      if (end > kMaximumFrontMatterBytes) return {};
      if (fenceLine(line, "---") || fenceLine(line, "...")) {
        body_offset = newline == std::string_view::npos ? source.size() : newline + 1;
        break;
      }
      if (lines.size() > kMaximumFrontMatterLines) return {};
    }
    lines.push_back(line);
    if (newline == std::string_view::npos) break;
    start = newline + 1;
  }
  if (body_offset == std::string_view::npos) return {};

  // Every line must look like YAML (a flat entry, an indented continuation, a
  // list item, a comment, or blank), or this is a document that merely starts
  // with a thematic break.
  FrontMatter result;
  result.body_offset = body_offset + (file.size() - source.size());
  std::string block = "\n";
  std::string_view pending_key;  // a `key:` with nothing after it, awaiting its block
  std::size_t pending_line = 0;
  bool any = false;
  for (std::size_t number = 1; number < lines.size(); ++number) {
    const auto line = lines[number];
    block.append(line);
    block.push_back('\n');
    const auto content = trim(line);
    if (content.empty() || content.front() == '#') continue;
    any = true;
    const bool continuation = line.front() == ' ' || line.front() == '\t' || line.starts_with("- ") || line == "-";
    if (!pending_key.empty() && !continuation && result.error.empty()) {
      result.error = "front matter: '" + std::string(pending_key) + "' has no value (line " +
                     std::to_string(pending_line + 1) + ")";
    }
    pending_key = {};
    if (continuation) continue;
    std::string_view rest;
    const auto key = frontMatterKey(line, rest);
    if (key.empty()) return {};
    if (rest.empty()) {
      pending_key = key;
      pending_line = number;
    }
  }
  if (!pending_key.empty() && result.error.empty()) {
    result.error = "front matter: '" + std::string(pending_key) + "' has no value (line " +
                   std::to_string(pending_line + 1) + ")";
  }
  if (!result.error.empty() || !any) return result;
  try {
    result.structured = parseYamlSubset(block, kFrontMatterYamlDialect);
    for (const auto& [key, value] : result.structured.entries) {
      if (value.kind == YamlNode::Kind::Scalar) result.entries.emplace_back(key, value.scalar);
    }
  } catch (const std::exception& error) {
    result.error = error.what();
  }
  return result;
}

std::string_view markdownBody(std::string_view source) {
  const auto front = splitFrontMatter(source);
  return front ? source.substr(front->body_offset) : withoutByteOrderMark(source);
}

}  // namespace ckgit
