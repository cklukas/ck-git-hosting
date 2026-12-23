// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_markdown.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <stdexcept>
#include <vector>

#include "ckgit/docs_html.hpp"

namespace ckgit {
namespace {

using docs::htmlAttribute;
using docs::htmlHasClass;
using docs::unescapeHtml;

struct Element {
  std::string_view tag, opening, text;
  std::vector<Element> children;
};

// Deeper than any nesting the renderer allows; the writer below recurses.
constexpr std::size_t kMaximumDepth = 512;

[[noreturn]] void unreadable(const std::string& what) {
  throw std::runtime_error("its rendered text cannot be written as Markdown: " + what);
}

Element parseFragment(std::string_view html) {
  Element root;
  std::vector<Element*> stack{&root};
  for (std::size_t at = 0; at < html.size();) {
    if (html[at] != '<') {
      const auto end = std::min(html.find('<', at), html.size());
      stack.back()->children.push_back({{}, {}, html.substr(at, end - at), {}});
      at = end;
      continue;
    }
    const auto end = html.find('>', at);
    if (end == std::string_view::npos) unreadable("a tag is not closed");
    const auto opening = html.substr(at, end + 1 - at);
    const bool closing = opening.starts_with("</");
    const std::size_t name_at = closing ? 2 : 1;
    const auto name_end = opening.find_first_of(" />", name_at);
    const auto tag = opening.substr(name_at, name_end - name_at);
    if (closing) {
      if (stack.size() == 1 || stack.back()->tag != tag) {
        unreadable("</" + std::string(tag) + "> closes " + (stack.size() == 1 ? "nothing" : "<" + std::string(stack.back()->tag) + ">"));
      }
      stack.pop_back();
    } else {
      stack.back()->children.push_back({tag, opening, {}, {}});
      if (!isHtmlVoidElement(tag) && !opening.ends_with("/>")) {
        if (stack.size() == kMaximumDepth) unreadable("its elements are nested too deeply");
        stack.push_back(&stack.back()->children.back());
      }
    }
    at = end + 1;
  }
  if (stack.size() != 1) unreadable("<" + std::string(stack.back()->tag) + "> is never closed");
  return root;
}

}  // namespace

std::string docsMarkdownText(std::string_view text, bool in_cell) {
  std::string out;
  for (const char byte : text) {
    if (std::string_view("\\`*_[]<>|#!&~").find(byte) != std::string_view::npos && !(in_cell && byte == '|')) out += '\\';
    out += byte;
  }
  return out;
}

std::string docsMarkdownDestination(std::string_view href) {
  std::string out;
  for (const char byte : href) {
    if (byte == '<') out += "%3C";
    else if (byte == '>') out += "%3E";
    else if (byte == ' ') out += "%20";
    else if (byte == '\\') out += "%5C";
    else out += byte;
  }
  return out;
}

std::string docsMarkdownPage(std::string_view html, const std::function<std::string(const std::string& href)>& link) {
  const Element root = parseFragment(html);
  const auto hasClass = [](const Element& element, std::string_view name) { return htmlHasClass(element.opening, name); };
  // Text as written: a code line's number is the page's decoration, not code.
  const std::function<std::string(const Element&)> plain = [&](const Element& element) {
    if (hasClass(element, "line-number")) return std::string();
    std::string out = unescapeHtml(element.text);
    for (const auto& child : element.children) out += plain(child);
    return out;
  };
  // A formula's TeX source, from the annotation MathML carries.
  const std::function<std::string(const Element&)> texOf = [&](const Element& element) -> std::string {
    if (element.tag == "annotation") return plain(element);
    for (const auto& child : element.children) {
      if (auto tex = texOf(child); !tex.empty()) return tex;
    }
    return {};
  };
  const auto trimText = [](std::string text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return std::string();
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
  };
  const auto indent = [](const std::string& text, const std::string& first, const std::string& rest) {
    const bool blank = rest.find_first_not_of(' ') == std::string::npos;  // an empty line needs no spaces
    std::string out = first;
    for (std::size_t at = 0; at < text.size(); ++at) {
      out += text[at];
      if (text[at] == '\n' && at + 1 < text.size() && !(blank && text[at + 1] == '\n')) out += rest;
    }
    return out;
  };
  const auto codeFence = [](const std::string& text, std::size_t minimum) {
    std::size_t longest = 0, run = 0;
    for (const char byte : text) { run = byte == '`' ? run + 1 : 0; longest = std::max(longest, run); }
    return std::string(std::max(minimum, longest + 1), '`');
  };
  bool in_cell = false;  // of a table, which escapes the pipes of all it holds
  const std::function<std::string(const Element&)> render = [&](const Element& element) -> std::string {
    if (element.tag.empty() && !element.text.empty()) {
      std::string text = unescapeHtml(element.text), collapsed;
      for (const unsigned char byte : text) {
        if (byte == '\r' || byte == '\n' || byte == '\t' || byte == ' ') {
          if (collapsed.empty() || collapsed.back() != ' ') collapsed += ' ';
        } else collapsed += static_cast<char>(byte);
      }
      return docsMarkdownText(collapsed, in_cell);
    }
    const auto& tag = element.tag;
    if (tag == "math") {
      const auto tex = trimText(texOf(element));
      return element.opening.find("display=\"block\"") != std::string_view::npos ? "\n\n$$\n" + tex + "\n$$\n\n" : "$" + tex + "$";
    }
    if (tag == "sup" && hasClass(element, "footnote-ref")) return "[^" + trimText(plain(element)) + "]";
    if (tag == "a" && hasClass(element, "footnote-backref")) return {};
    if (tag == "section" && hasClass(element, "footnotes")) {
      std::string out = "\n\n";
      const std::function<void(const Element&)> notes = [&](const Element& node) {
        if (node.tag == "li") {
          auto id = htmlAttribute(node.opening, "id");
          if (id.starts_with("fn:")) id.erase(0, 3);
          out += indent(trimText(render(node)), "[^" + id + "]: ", "    ") + "\n";
          return;
        }
        for (const auto& child : node.children) notes(child);
      };
      notes(element);
      return out + "\n";
    }
    if (tag == "dl") {
      std::string out = "\n\n";
      for (const auto& child : element.children) {
        if (child.tag == "dt") out += trimText(render(child)) + "\n";
        else if (child.tag == "dd") out += indent(trimText(render(child)), ": ", "  ") + "\n";
      }
      return out + "\n";
    }
    if (tag == "div" && hasClass(element, "tabbed")) {
      // Tabs read in order: each label in bold, then its panel.
      std::vector<std::string> labels;
      std::string out;
      for (const auto& child : element.children) {
        if (child.tag == "label") labels.push_back(trimText(render(child)));
        if (child.tag != "div") continue;
        std::size_t index = 0;
        for (const auto& panel : child.children) {
          if (panel.tag != "div") continue;
          out += "\n\n**" + (index < labels.size() ? labels[index] : std::to_string(index + 1)) + "**\n\n" + trimText(render(panel));
          ++index;
        }
      }
      return out + "\n\n";
    }
    if (tag == "input" && htmlAttribute(element.opening, "type") == "radio") return {};
    if (tag == "div" && hasClass(element, "code-title")) return "\n\n**" + trimText(plain(element)) + "**\n\n";
    if (tag == "a" && hasClass(element, "home-feature")) {
      std::string title, details;
      for (const auto& child : element.children) {
        if (child.tag == "h2") title = trimText(render(child));
        if (child.tag == "p") details = trimText(render(child));
      }
      return "\n\n## [" + title + "](<" + docsMarkdownDestination(link(htmlAttribute(element.opening, "href"))) + ">)\n\n" + details + "\n\n";
    }
    if (tag == "span" && hasClass(element, "home-feature-icon")) return {};
    if (tag == "pre") {
      const std::string text = plain(element), fence = codeFence(text, 3);
      std::string language;
      if (!element.children.empty()) {
        const auto classes = htmlAttribute(element.children.front().opening, "class");
        if (classes.starts_with("language-")) language = classes.substr(9);
      }
      return "\n\n" + fence + language + "\n" + text + (text.ends_with('\n') ? "" : "\n") + fence + "\n\n";
    }
    if (tag == "code") {
      const std::string text = plain(element), fence = codeFence(text, 1);
      const bool pad = text.starts_with('`') || text.ends_with('`') ||
                       (text.starts_with(' ') && text.ends_with(' ') && text.find_first_not_of(' ') != std::string::npos);
      return fence + (pad ? " " : "") + text + (pad ? " " : "") + fence;
    }
    if (tag == "img") {
      return "![" + docsMarkdownText(htmlAttribute(element.opening, "alt"), in_cell) + "](<" +
             docsMarkdownDestination(htmlAttribute(element.opening, "src")) + ">)";
    }
    if (tag == "input") return element.opening.find(" checked") != std::string_view::npos ? "[x]" : "[ ]";  // the text brings its own space
    if (tag == "br") return "  \n";
    if (tag == "wbr") return {};
    if (tag == "hr") return "\n\n---\n\n";
    if (tag == "ul" || tag == "ol") {
      std::string out = "\n\n";
      unsigned number = 1;
      const auto start = htmlAttribute(element.opening, "start");
      if (!start.empty()) std::from_chars(start.data(), start.data() + start.size(), number);
      for (const auto& child : element.children) {
        if (child.tag != "li") continue;
        const std::string marker = tag == "ol" ? std::to_string(number++) + ". " : "- ";
        out += indent(trimText(render(child)), marker, std::string(marker.size(), ' ')) + "\n";
      }
      return out + "\n";
    }
    if (tag == "table") {
      std::vector<const Element*> rows;
      const std::function<void(const Element&)> findRows = [&](const Element& node) {
        if (node.tag == "tr") rows.push_back(&node);
        else for (const auto& child : node.children) findRows(child);
      };
      findRows(element);
      std::string out = "\n\n";
      for (std::size_t row = 0; row < rows.size(); ++row) {
        std::size_t cells = 0;
        out += '|';
        for (const auto& cell : rows[row]->children) {
          if (cell.tag != "th" && cell.tag != "td") continue;
          in_cell = true;
          std::string text = trimText(render(cell));
          in_cell = false;
          std::replace(text.begin(), text.end(), '\n', ' ');
          // A row is split at every pipe without a backslash right before it,
          // in code too, and that backslash is taken away; so each pipe gets
          // one, whatever already is before it.
          out += ' ';
          for (std::size_t at = 0; at < text.size(); ++at) {
            if (text[at] == '|') out += '\\';
            out += text[at];
          }
          out += " |";
          ++cells;
        }
        out += '\n';
        if (row == 0) {
          out += '|';
          for (std::size_t cell = 0; cell < cells; ++cell) out += " --- |";
          out += '\n';
        }
      }
      return out + "\n";
    }
    if (tag == "div" && htmlAttribute(element.opening, "class") == "home-actions") {
      std::string out = "\n\n";
      for (const auto& child : element.children) {
        const auto text = trimText(render(child));
        if (!text.empty()) out += "- " + text + "\n";
      }
      return out + "\n";
    }
    if (tag == "div" && htmlAttribute(element.opening, "class").starts_with("alert alert-")) {
      std::string kind = htmlAttribute(element.opening, "class").substr(12), body;
      // GitHub knows five alert kinds; the containers' others map onto them.
      if (kind == "info") kind = "note";
      if (kind == "danger") kind = "caution";
      std::transform(kind.begin(), kind.end(), kind.begin(), [](unsigned char byte) { return static_cast<char>(std::toupper(byte)); });
      for (const auto& child : element.children) {
        if (htmlAttribute(child.opening, "class") != "alert-title") body += render(child);
      }
      return "\n\n> [!" + kind + "]\n" + indent(trimText(body), "> ", "> ") + "\n\n";
    }
    const auto block = [](std::string_view name) {
      return name == "p" || name == "pre" || name == "blockquote" || name == "ul" || name == "ol" ||
             name == "table" || name == "div" || name == "section" || name == "details" || name == "picture" ||
             name == "figure" || name == "figcaption" || name == "hr" || (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6');
    };
    std::string inner;
    for (std::size_t index = 0; index < element.children.size(); ++index) {
      const auto& child = element.children[index];
      if (child.tag.empty() && trimText(std::string(child.text)).empty() &&
          (tag.empty() || (index > 0 && block(element.children[index - 1].tag)) ||
                          (index + 1 < element.children.size() && block(element.children[index + 1].tag)))) continue;
      auto part = render(child);
      // A list inside an item follows its text without a blank line, unless
      // its number would read as more of that text.
      if (tag == "li" && (child.tag == "ul" || child.tag == "ol") && htmlAttribute(child.opening, "start").empty()) part.erase(0, 1);
      // Join block separators without modifying blank lines inside code.
      if (part.starts_with('\n')) while (!inner.empty() && (inner.back() == '\n' || inner.back() == ' ')) inner.pop_back();
      inner += part;
    }
    if (tag == "a") return "[" + inner + "](<" + docsMarkdownDestination(link(htmlAttribute(element.opening, "href"))) + ">)";
    if (tag == "em") return "*" + inner + "*";
    if (tag == "strong" || tag == "summary") return "**" + inner + "**";
    if (tag == "del") return "~~" + inner + "~~";
    // Markdown has no form of its own for these but keeps the tags: `x<sup>2</sup>` must not become `x2`.
    if (tag == "sub" || tag == "sup" || tag == "kbd" || tag == "mark" || tag == "ins" || tag == "small") {
      return "<" + std::string(tag) + ">" + inner + "</" + std::string(tag) + ">";
    }
    if (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6')
      return "\n\n" + std::string(static_cast<std::size_t>(tag[1] - '0'), '#') + " " + trimText(inner) + "\n\n";
    if (tag == "blockquote") return "\n\n" + indent(trimText(inner), "> ", "> ") + "\n\n";
    if (tag == "span" && htmlAttribute(element.opening, "class") == "home-name") return inner + " ";
    if (tag == "p") {
      inner = trimText(inner);
      if (inner.starts_with('-') || inner.starts_with('+')) inner.insert(0, "\\");
      std::size_t digits = 0;
      while (digits < inner.size() && inner[digits] >= '0' && inner[digits] <= '9') ++digits;
      if (digits > 0 && digits + 1 < inner.size() && (inner[digits] == '.' || inner[digits] == ')') && inner[digits + 1] == ' ')
        inner.insert(digits, "\\");
      return "\n\n" + inner + "\n\n";
    }
    if (tag == "div" || tag == "section" || tag == "details" || tag == "picture" || tag == "figure" || tag == "figcaption") return "\n\n" + trimText(inner) + "\n\n";
    return inner;
  };
  return trimText(render(root)) + "\n";
}

}  // namespace ckgit
