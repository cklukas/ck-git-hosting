// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/markdown.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

[[noreturn]] void fail(const char* problem, std::string_view html) {
  std::fprintf(stderr, "%s\n%.*s\n", problem, static_cast<int>(std::min<std::size_t>(html.size(), 4000)), html.data());
  std::abort();
}

// Everything the renderer may ever write, outside MathML: an element or
// attribute that is not here did not come from the renderer.
constexpr std::string_view kElements[] = {
    "a", "blockquote", "br", "code", "dd", "del", "details", "div", "dl", "dt", "em", "figcaption", "figure", "h1", "h2", "h3", "h4", "h5",
    "h6", "hr", "img", "input", "ins", "kbd", "label", "li", "mark", "ol", "p", "pre", "section", "small", "span", "strong", "sub", "summary",
    "sup", "table", "tbody", "td", "th", "thead", "tr", "ul", "wbr"};
constexpr std::string_view kEmpty[] = {"br", "hr", "img", "input", "wbr"};
constexpr std::string_view kAttributes[] = {"alt", "aria-hidden", "aria-label", "checked", "class", "disabled", "for", "height", "href", "id",
                                            "loading", "name", "open", "src", "start", "title", "type", "width"};
constexpr std::string_view kTargets[] = {"http://", "https://", "mailto:", "tel:", "sms:", "ftp://", "ftp:", "ftps:", "sftp:", "irc:", "ircs:",
                                         "xmpp:", "http:", "https:", "#", "/project/example/"};

template <std::size_t Count>
bool among(const std::string_view (&names)[Count], std::string_view name) {
  return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

bool startsWithTarget(std::string_view value) {
  std::string lowered(value.substr(0, 20));
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char byte) {
    return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte - 'A' + 'a' : byte);
  });
  return std::any_of(std::begin(kTargets), std::end(kTargets), [&](std::string_view target) { return lowered.starts_with(target); });
}

// The output is balanced HTML of known elements, with quoted known
// attributes, and every link leads somewhere allowed.
void checkHtml(std::string_view html) {
  std::vector<std::string_view> open;
  std::size_t math = 0;
  for (std::size_t at = html.find('<'); at != std::string_view::npos; at = html.find('<', at)) {
    std::size_t index = at + 1;
    const bool closing = index < html.size() && html[index] == '/';
    if (closing) ++index;
    const std::size_t start = index;
    while (index < html.size() && html[index] != '>' && html[index] != ' ' && html[index] != '/') ++index;
    const auto name = html.substr(start, index - start);
    if (name == "math" || math > 0) {
      if (name == "math") closing ? --math : ++math;
      at = html.find('>', at);
      if (at == std::string_view::npos) fail("unterminated MathML tag", html);
      continue;
    }
    if (!among(kElements, name)) fail("unexpected element", html.substr(at));
    if (closing) {
      if (open.empty() || open.back() != name) fail("unbalanced element", html.substr(at));
      open.pop_back();
    }
    while (index < html.size() && html[index] == ' ') {
      const std::size_t first = ++index;
      while (index < html.size() && html[index] != '=' && html[index] != '>' && html[index] != ' ') ++index;
      const auto attribute = html.substr(first, index - first);
      if (closing || !among(kAttributes, attribute)) fail("unexpected attribute", html.substr(at));
      if (index < html.size() && html[index] == '=') {
        if (index + 1 >= html.size() || html[index + 1] != '"') fail("unquoted attribute", html.substr(at));
        const auto end = html.find('"', index + 2);
        if (end == std::string_view::npos) fail("unterminated attribute", html.substr(at));
        const auto value = html.substr(index + 2, end - index - 2);
        if ((attribute == "href" || attribute == "src") && !startsWithTarget(value)) fail("unexpected link target", html.substr(at));
        if (value.find('<') != std::string_view::npos) fail("markup in an attribute", html.substr(at));
        index = end + 1;
      }
    }
    if (index >= html.size() || html[index] != '>') fail("malformed tag", html.substr(at));
    if (!closing && !among(kEmpty, name)) open.push_back(name);
    at = index;
  }
  if (!open.empty() || math != 0) fail("unclosed element", html);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  ckgit::LinkContext context{"example", std::string(40, 'a'), "docs"};
  const std::string_view input(reinterpret_cast<const char*>(data), size);
  // Front matter splitting never throws; the entries it returns stay within
  // their documented bounds.
  if (const auto front = ckgit::splitFrontMatter(input)) {
    if (front->body_offset > size || front->entries.size() > ckgit::kMaximumFrontMatterLines) std::abort();
    for (const auto& [key, value] : front->entries) {
      if (key.size() > ckgit::kMaximumFrontMatterKeyBytes || value.size() > ckgit::kMaximumFrontMatterValueBytes) std::abort();
    }
  }
  const auto body = ckgit::markdownBody(input);
  try {
    std::vector<ckgit::MarkdownHeading> outline;
    const auto html = ckgit::renderMarkdown(body, context, &outline);
    if (html.size() > ckgit::kMaximumMarkdownOutputBytes) std::abort();
    checkHtml(html);
    for (const auto& heading : outline) {
      if (heading.level < 1 || heading.level > 6 || heading.id.empty()) std::abort();
    }
    static_cast<void>(ckgit::markdownTitle(body));
    // As ckdocs renders a page: with includes (here of the page itself, once)
    // and a reporter, whose lines are lines of the page.
    const auto lines = static_cast<std::size_t>(std::count_if(body.begin(), body.end(), [](char byte) { return byte == '\n' || byte == '\r'; })) + 1;
    context.include_reader = [&](std::string_view, bool, std::size_t) {
      return std::optional<ckgit::MarkdownInclude>(ckgit::MarkdownInclude{std::string(body.substr(0, 256)), "parts"});
    };
    context.reporter = [&](const std::string& message, std::size_t line) {
      if (message.empty() || line == 0 || line > lines) std::abort();
    };
    checkHtml(ckgit::renderMarkdown(body, context));
  } catch (const std::length_error&) {
    // Exceeding a documented input, output or work cap is an expected result.
  }
  return 0;
}
