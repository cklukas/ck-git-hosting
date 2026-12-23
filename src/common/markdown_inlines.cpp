// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "markdown_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>

#include "ckgit/emoji.hpp"
#include "ckgit/html_entities.hpp"
#include "ckgit/unicode_text.hpp"

namespace ckgit::markdown {
namespace {

constexpr std::size_t kNone = std::string_view::npos;
constexpr std::size_t kMaximumLabelBytes = 999;         // CommonMark's bound on a link label
constexpr std::size_t kMaximumFootnoteLabelBytes = 64;
constexpr std::size_t kMaximumParentheses = 32;         // nested in a destination without <>
constexpr std::size_t kMaximumAttributeBytes = 2048;    // `{…}` after an image
constexpr std::size_t kMaximumHostBytes = 253;          // of a bare address, as in the DNS

// The raw HTML a document may write: a few attribute-free inline tags.
// Without attributes none of them can carry a URL, a style, or a script, so
// they are as safe on the dashboard's origin as on a docs site; every other
// tag stays visible text. The one tag with attributes is <img>, which becomes
// the same element `![…](…)` makes, its source checked the same way.
constexpr std::array<std::string_view, 6> kInlineTags{"kbd", "sub", "sup", "mark", "ins", "small"};
constexpr std::array<std::string_view, 2> kVoidTags{"br", "wbr"};
constexpr std::array<std::string_view, 4> kRawTextTags{"pre", "script", "style", "textarea"};

template <std::size_t Count>
bool contains(const std::array<std::string_view, Count>& names, std::string_view name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

bool letter(unsigned char byte) { return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z'); }
bool digit(unsigned char byte) { return byte >= '0' && byte <= '9'; }
bool space(unsigned char byte) { return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\f' || byte == '\v'; }
bool control(unsigned char byte) { return byte < 0x20 || byte == 0x7f; }

std::size_t skipSpace(std::string_view text, std::size_t at) {
  while (at < text.size() && space(static_cast<unsigned char>(text[at]))) ++at;
  return at;
}

std::size_t skipBlanks(std::string_view text, std::size_t at) {
  while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at;
  return at;
}

bool startsWithIgnoringCase(std::string_view text, std::string_view lowercase) {
  if (text.size() < lowercase.size()) return false;
  for (std::size_t at = 0; at < lowercase.size(); ++at) {
    if (std::tolower(static_cast<unsigned char>(text[at])) != lowercase[at]) return false;
  }
  return true;
}

// ---- the parts of links ----------------------------------------------------------

// The end of the `[label]` starting at text[at]: past its `]`, or kNone. A
// label holds no unescaped bracket and something other than white space.
std::size_t labelEnd(std::string_view text, std::size_t at) {
  bool visible = false;
  for (std::size_t index = at + 1; index < text.size() && index - at <= kMaximumLabelBytes + 1; ++index) {
    const char byte = text[index];
    if (byte == ']') return visible ? index + 1 : kNone;
    if (byte == '[') return kNone;
    if (!space(static_cast<unsigned char>(byte))) visible = true;
    if (byte == '\\' && index + 1 < text.size() && punctuation(static_cast<unsigned char>(text[index + 1]))) ++index;
  }
  return kNone;
}

// Labels match without regard to case and to how their white space is written.
std::string normalizedLabel(std::string_view label) {
  std::string collapsed;
  collapsed.reserve(label.size());
  for (const char byte : label) {
    if (!space(static_cast<unsigned char>(byte))) collapsed += byte;
    else if (!collapsed.empty() && collapsed.back() != ' ') collapsed += ' ';
  }
  if (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
  return foldCase(collapsed);
}

struct Part {
  std::string_view text;
  std::size_t end = 0;
};

// A link destination at text[at]: `<…>` on one line, or a run without spaces
// or control characters whose parentheses balance.
std::optional<Part> linkDestination(std::string_view text, std::size_t at) {
  if (at < text.size() && text[at] == '<') {
    for (std::size_t index = at + 1; index < text.size(); ++index) {
      const char byte = text[index];
      if (byte == '>') return Part{text.substr(at + 1, index - at - 1), index + 1};
      if (byte == '<' || byte == '\n') return std::nullopt;
      if (byte == '\\' && index + 1 < text.size() && punctuation(static_cast<unsigned char>(text[index + 1]))) ++index;
    }
    return std::nullopt;
  }
  std::size_t nested = 0;
  std::size_t index = at;
  for (; index < text.size(); ++index) {
    const char byte = text[index];
    if (byte == '\\' && index + 1 < text.size() && punctuation(static_cast<unsigned char>(text[index + 1]))) {
      ++index;
    } else if (byte == '(') {
      if (++nested > kMaximumParentheses) return std::nullopt;
    } else if (byte == ')') {
      if (nested == 0) break;
      --nested;
    } else if (byte == ' ' || control(static_cast<unsigned char>(byte))) {
      break;
    }
  }
  if (nested != 0) return std::nullopt;
  return Part{text.substr(at, index - at), index};
}

// A title at text[at]: in double quotes, single quotes or parentheses.
std::optional<Part> linkTitle(std::string_view text, std::size_t at) {
  if (at >= text.size() || (text[at] != '"' && text[at] != '\'' && text[at] != '(')) return std::nullopt;
  const char closing = text[at] == '(' ? ')' : text[at];
  for (std::size_t index = at + 1; index < text.size(); ++index) {
    const char byte = text[index];
    if (byte == closing) return Part{text.substr(at + 1, index - at - 1), index + 1};
    if (byte == '(' && closing == ')') return std::nullopt;
    if (byte == '\\' && index + 1 < text.size() && punctuation(static_cast<unsigned char>(text[index + 1]))) ++index;
  }
  return std::nullopt;
}

// ---- raw HTML --------------------------------------------------------------------

struct HtmlAttribute {
  std::string_view name;
  std::string_view value;
};

struct HtmlTag {
  std::string_view name;
  bool closing = false;
  bool self_closing = false;
  std::vector<HtmlAttribute> attributes;
  std::size_t end = 0;
};

// A complete opening or closing tag at text[at], as CommonMark defines one.
// `index` is left where reading stopped, tag or not.
std::optional<HtmlTag> htmlTag(std::string_view text, std::size_t at, std::size_t& index) {
  HtmlTag tag;
  index = at + 1;
  if (index < text.size() && text[index] == '/') {
    tag.closing = true;
    ++index;
  }
  const std::size_t name = index;
  if (index >= text.size() || !letter(static_cast<unsigned char>(text[index]))) return std::nullopt;
  while (index < text.size() && (alphanumeric(static_cast<unsigned char>(text[index])) || text[index] == '-')) ++index;
  tag.name = text.substr(name, index - name);
  while (true) {
    const std::size_t next = skipSpace(text, index);
    if (next >= text.size()) return std::nullopt;
    if (text[next] == '>') {
      tag.end = next + 1;
      return tag;
    }
    if (tag.closing) return std::nullopt;
    if (text[next] == '/') {
      if (next + 1 >= text.size() || text[next + 1] != '>') return std::nullopt;
      tag.self_closing = true;
      tag.end = next + 2;
      return tag;
    }
    // An attribute, separated by white space from what is before it.
    if (next == index) return std::nullopt;
    index = next;
    const auto first = static_cast<unsigned char>(text[index]);
    if (!letter(first) && first != '_' && first != ':') return std::nullopt;
    const std::size_t start = index;
    while (index < text.size() && (alphanumeric(static_cast<unsigned char>(text[index])) || text[index] == '_' ||
                                   text[index] == ':' || text[index] == '.' || text[index] == '-')) {
      ++index;
    }
    HtmlAttribute attribute{text.substr(start, index - start), {}};
    const std::size_t equals = skipSpace(text, index);
    if (equals < text.size() && text[equals] == '=') {
      index = skipSpace(text, equals + 1);
      if (index >= text.size()) return std::nullopt;
      if (text[index] == '"' || text[index] == '\'') {
        const auto close = text.find(text[index], index + 1);
        if (close == kNone) return std::nullopt;
        attribute.value = text.substr(index + 1, close - index - 1);
        index = close + 1;
      } else {
        const std::size_t value = index;
        while (index < text.size() && !space(static_cast<unsigned char>(text[index])) &&
               std::string_view("\"'=<>`").find(text[index]) == kNone) {
          ++index;
        }
        if (index == value) return std::nullopt;
        attribute.value = text.substr(value, index - value);
      }
    }
    tag.attributes.push_back(attribute);
  }
}

// A width or height: pixels ("300", "300px") or a percentage ("50%"), as the
// HTML attributes take them; nothing else is a size.
std::optional<std::string> imageSize(std::string_view value) {
  std::size_t digits = 0;
  while (digits < value.size() && digit(static_cast<unsigned char>(value[digits]))) ++digits;
  if (digits == 0 || digits > 5) return std::nullopt;
  std::size_t number = 0;
  for (const char byte : value.substr(0, digits)) number = number * 10 + static_cast<std::size_t>(byte - '0');
  const auto unit = value.substr(digits);
  if (number == 0 || (unit != "" && unit != "px" && unit != "%") || (unit == "%" && number > 100)) return std::nullopt;
  return std::to_string(number) + (unit == "%" ? "%" : "");
}

// Reads `{name=value …}` after an image into `link`. Braces that name none of
// the attributes are text, whatever they are meant for; braces that name one
// but cannot be used are text too, and `link.problem` says why.
std::size_t imageAttributes(std::string_view text, std::size_t at, InlineLink& link) {
  text = text.substr(0, at + kMaximumAttributeBytes);
  InlineLink read;
  bool known = false;
  std::string problem;
  const auto fail = [&](const std::string& reason) {
    if (problem.empty()) problem = reason;
  };
  // Each round takes at least a byte: blanks were skipped before it, a line
  // end or a } leaves the loop, and an `=` is passed even without a name.
  const auto wordEnds = [](char byte) { return byte == ' ' || byte == '\t' || byte == '\n' || byte == '}'; };
  std::size_t index = at + 1;
  while (true) {
    index = skipBlanks(text, index);
    if (index >= text.size() || text[index] == '\n') {
      if (known) link.problem = "image attributes are not closed by } on the same line";
      return kNone;
    }
    if (text[index] == '}') break;
    const std::size_t start = index;
    while (index < text.size() && text[index] != '=' && !wordEnds(text[index])) ++index;
    const auto name = text.substr(start, index - start);
    const bool named = name == "width" || name == "height" || name == "caption";
    known = known || named;
    std::string_view value;
    bool has_value = false;
    if (index < text.size() && text[index] == '=') {
      has_value = true;
      ++index;
      if (index < text.size() && (text[index] == '"' || text[index] == '\'')) {
        std::size_t close = index + 1;
        while (close < text.size() && text[close] != text[index] && text[close] != '\n') {
          close += text[close] == '\\' && close + 1 < text.size() ? 2 : 1;
        }
        if (close >= text.size() || text[close] != text[index]) {
          if (known) link.problem = "the value of the image attribute " + quoted(name) + " has no closing quote";
          return kNone;
        }
        value = text.substr(index + 1, close - index - 1);
        index = close + 1;
      } else {
        const std::size_t first = index;
        while (index < text.size() && !wordEnds(text[index])) ++index;
        value = text.substr(first, index - first);
      }
    }
    if (!named) {
      fail(quoted(name) + " is not an image attribute (width, height and caption are)");
    } else if (name == "caption") {
      if (!has_value || trim(value).empty()) fail("the image attribute 'caption' is empty");
      if (read.has_caption) fail("the image attribute 'caption' is given twice");
      read.caption = std::string(trim(value));
      read.has_caption = true;
    } else {
      auto size = imageSize(value);
      auto& target = name == "width" ? read.width : read.height;
      // A percentage of the height would be one of nothing: the text has none.
      if (name == "height" && size && size->ends_with('%')) size.reset();
      if (!size) fail("the image " + std::string(name) + " " + quoted(value) + (name == "width" ? " is neither pixels (300) nor a percentage (50%)" : " is not a number of pixels (300)"));
      if (!target.empty()) fail("the image attribute '" + std::string(name) + "' is given twice");
      if (size) target = *size;
    }
  }
  if (!known) return kNone;
  if (!problem.empty()) {
    link.problem = problem;
    return kNone;
  }
  link.width = std::move(read.width);
  link.height = std::move(read.height);
  link.caption = std::move(read.caption);
  link.has_caption = read.has_caption;
  link.attributes = static_cast<std::uint32_t>(at);
  return index + 1;
}

// ---- the parser --------------------------------------------------------------------

class InlineParser {
 public:
  InlineParser(std::string_view source, const InlineOptions& options, WorkBudget& work)
      : source_(source), options_(options), work_(work) {
    tree_.source = source;
    tree_.nodes.emplace_back();
    tree_.values.emplace_back();
    tree_.links.emplace_back();
  }

  InlineTree parse() {
    while (at_ < source_.size()) step();
    processEmphasis(-1);
    return std::move(tree_);
  }

 private:
  using Kind = InlineNode::Kind;

  // An emphasis delimiter run, in a list linked by index: the vector only
  // grows, so a smaller index is always an earlier run.
  struct Delimiter {
    std::uint32_t node = 0;
    char marker = '*';
    std::uint32_t count = 0;
    std::uint32_t original = 0;
    bool can_open = false;
    bool can_close = false;
    int previous = -1;
    int next = -1;
  };

  struct Bracket {
    std::uint32_t node = 0;
    std::size_t begin = 0;     // of the `[` or `![`
    std::size_t content = 0;   // past it
    bool image = false;
    bool active = true;        // a link's label cannot hold the start of another link
    bool nested = false;       // a bracket was opened after it, so its text is no label
    int delimiter = -1;        // the last delimiter before it
  };

  std::string_view source_;
  const InlineOptions& options_;
  WorkBudget& work_;
  InlineTree tree_;
  std::size_t at_ = 0;
  std::vector<Delimiter> delimiters_;
  int first_delimiter_ = -1;
  int last_delimiter_ = -1;
  std::vector<Bracket> brackets_;
  // Where every run of backticks starts, by its length; filled at the first
  // backtick, so finding the end of a code span is a lookup.
  std::map<std::size_t, std::vector<std::size_t>> backticks_;
  bool backticks_known_ = false;
  // Set when a search for the construct's end failed: it would fail again
  // from every later start.
  bool no_comment_end_ = false;
  bool no_instruction_end_ = false;
  bool no_declaration_end_ = false;
  bool no_cdata_end_ = false;

  // ---- nodes ----

  InlineNode& node(std::uint32_t index) { return tree_.nodes[index]; }

  std::uint32_t create(Kind kind, std::size_t begin, std::size_t end) {
    InlineNode created;
    created.kind = kind;
    created.begin = static_cast<std::uint32_t>(begin);
    created.end = static_cast<std::uint32_t>(end);
    tree_.nodes.push_back(created);
    return static_cast<std::uint32_t>(tree_.nodes.size() - 1);
  }

  std::uint32_t append(Kind kind, std::size_t begin, std::size_t end) {
    const auto index = create(kind, begin, end);
    const auto last = node(0).last;
    node(index).previous = last;
    if (last != 0) node(last).next = index;
    else node(0).first = index;
    node(0).last = index;
    return index;
  }

  std::uint32_t append(Kind kind, std::size_t begin, std::size_t end, std::string value) {
    const auto index = append(kind, begin, end);
    tree_.values.push_back(std::move(value));
    node(index).value = static_cast<std::uint32_t>(tree_.values.size() - 1);
    return index;
  }

  void text(std::size_t begin, std::size_t end) {
    if (begin < end) append(Kind::Text, begin, end);
  }

  void unlink(std::uint32_t index) {
    const auto before = node(index).previous;
    const auto after = node(index).next;
    if (before != 0) node(before).next = after;
    else node(0).first = after;
    if (after != 0) node(after).previous = before;
    else node(0).last = before;
  }

  // Makes the elements strictly between `before` and `after` (0: the end of
  // the list) children of `parent`, which takes their place.
  void enclose(std::uint32_t before, std::uint32_t after, std::uint32_t parent) {
    const auto first = node(before).next;
    const auto last = after != 0 ? node(after).previous : node(0).last;
    if (first != after) {
      node(parent).first = first;
      node(parent).last = last;
      node(first).previous = 0;
      node(last).next = 0;
    }
    node(parent).previous = before;
    node(parent).next = after;
    node(before).next = parent;
    if (after != 0) node(after).previous = parent;
    else node(0).last = parent;
  }

  // ---- one step ----

  void step() {
    work_.spend(1);
    const char byte = source_[at_];
    if (byte == '\n') return lineBreak();
    if (byte == '<') return angle();
    if (byte == '&') return reference();
    if (options_.markdown) {
      switch (byte) {
        case '\\': return backslash();
        case '`': return codeSpan();
        case '*':
        case '_':
        case '~': return delimiterRun();
        case '[': return openBracket(false);
        case ']': return closeBracket();
        case '$': return formula();
        case ':': return shortcode();
        case '!':
          if (at_ + 1 < source_.size() && source_[at_ + 1] == '[' && !footnoteAt(at_ + 1)) return openBracket(true);
          break;
        default: break;
      }
    }
    plainRun();
  }

  bool special(char byte) const {
    if (byte == '\n' || byte == '<' || byte == '&') return true;
    return options_.markdown && std::string_view("\\`*_~[]$:!").find(byte) != kNone;
  }

  // Everything up to the next byte that may mean something, or to a bare web
  // address.
  void plainRun() {
    const std::size_t begin = at_;
    std::size_t link = kNone;
    do {
      if (options_.markdown && (link = bareLinkEnd(at_)) != kNone) break;
      ++at_;
    } while (at_ < source_.size() && !special(source_[at_]));
    work_.spend(at_ - begin);
    std::size_t end = at_;
    if (at_ < source_.size() && source_[at_] == '\n') {
      while (end > begin && (source_[end - 1] == ' ' || source_[end - 1] == '\t')) --end;
    }
    text(begin, end);
    if (link != kNone) {
      append(Kind::Autolink, at_, link, unescape(source_.substr(at_, link - at_)));
      at_ = link;
    }
  }

  void lineBreak() {
    const bool hard = options_.markdown && at_ >= 2 && source_[at_ - 1] == ' ' && source_[at_ - 2] == ' ';
    append(hard ? Kind::HardBreak : Kind::SoftBreak, at_, at_ + 1);
    at_ = skipBlanks(source_, at_ + 1);
  }

  void backslash() {
    if (at_ + 1 < source_.size()) {
      const char next = source_[at_ + 1];
      if (next == '\n') {
        append(Kind::HardBreak, at_, at_ + 2);
        at_ = skipBlanks(source_, at_ + 2);
        return;
      }
      if (punctuation(static_cast<unsigned char>(next))) {
        // An escaped @ keeps what is around it from being an address.
        append(next == '@' ? Kind::Verbatim : Kind::Text, at_ + 1, at_ + 2);
        at_ += 2;
        return;
      }
    }
    text(at_, at_ + 1);
    ++at_;
  }

  void reference() {
    if (const auto found = characterReference(source_.substr(at_))) {
      append(Kind::Text, at_, at_ + found->length, found->characters);
      at_ += found->length;
      return;
    }
    text(at_, at_ + 1);
    ++at_;
  }

  // ---- code, formulas, emoji ----

  void codeSpan() {
    if (!backticks_known_) {
      backticks_known_ = true;
      for (std::size_t index = at_; index < source_.size();) {
        if (source_[index] != '`') {
          ++index;
          continue;
        }
        const std::size_t start = index;
        while (index < source_.size() && source_[index] == '`') ++index;
        backticks_[index - start].push_back(start);
      }
      work_.spend(source_.size() - at_);
    }
    std::size_t content = at_;
    while (content < source_.size() && source_[content] == '`') ++content;
    const auto runs = backticks_.find(content - at_);
    if (runs != backticks_.end()) {
      const auto closing = std::lower_bound(runs->second.begin(), runs->second.end(), content);
      if (closing != runs->second.end()) {
        std::string code(source_.substr(content, *closing - content));
        std::replace(code.begin(), code.end(), '\n', ' ');
        if (code.size() >= 2 && code.front() == ' ' && code.back() == ' ' && code.find_first_not_of(' ') != std::string::npos) {
          code = code.substr(1, code.size() - 2);
        }
        const std::size_t end = *closing + (content - at_);
        append(Kind::Code, at_, end, std::move(code));
        at_ = end;
        return;
      }
    }
    text(at_, content);
    at_ = content;
  }

  // An inline formula (`$…$`, or `$$…$$` shown as a display). As on GitHub
  // and in Pandoc, dollar signs that are not math stay text: the opening `$`
  // is followed by a non-space, the closing one follows a non-space and is
  // not followed by a digit, and the formula holds no other unescaped `$` --
  // so `$5 and $10` is text, and each search ends at the next dollar sign.
  void formula() {
    const bool display = at_ + 1 < source_.size() && source_[at_ + 1] == '$';
    const std::size_t begin = at_ + (display ? 2 : 1);
    const auto end = [&]() -> std::size_t {
      if (begin >= source_.size() || space(static_cast<unsigned char>(source_[begin]))) return kNone;
      for (std::size_t index = begin; index < source_.size(); ++index) {
        work_.spend(1);
        if (source_[index] == '\\' && index + 1 < source_.size()) {
          ++index;
        } else if (source_[index] == '$') {
          if (display) return index + 1 < source_.size() && source_[index + 1] == '$' ? index : kNone;
          if (space(static_cast<unsigned char>(source_[index - 1]))) return kNone;
          return index + 1 < source_.size() && digit(static_cast<unsigned char>(source_[index + 1])) ? kNone : index;
        }
      }
      return kNone;
    }();
    if (end == kNone) {
      text(at_, at_ + 1);
      ++at_;
      return;
    }
    node(append(Kind::Formula, begin, end)).flag = display;
    at_ = end + (display ? 2 : 1);
  }

  // An emoji shortcode: `:name:` with nothing alphanumeric right before it.
  void shortcode() {
    if (at_ == 0 || !alphanumeric(static_cast<unsigned char>(source_[at_ - 1]))) {
      std::size_t end = at_ + 1;
      while (end < source_.size() && end - at_ <= kMaximumEmojiShortcodeBytes &&
             (alphanumeric(static_cast<unsigned char>(source_[end])) || source_[end] == '_' || source_[end] == '+' ||
              source_[end] == '-')) {
        ++end;
      }
      if (end < source_.size() && source_[end] == ':' && end > at_ + 1) {
        if (const auto emoji = emojiForShortcode(source_.substr(at_ + 1, end - at_ - 1))) {
          append(Kind::Text, at_, end + 1, std::string(*emoji));
          at_ = end + 1;
          return;
        }
      }
    }
    text(at_, at_ + 1);
    ++at_;
  }

  // ---- angle brackets ----

  void angle() {
    if (options_.markdown && autolink()) return;
    if (markup()) return;
    text(at_, at_ + 1);
    ++at_;
  }

  // `<https://…>` or `<name@example.org>`.
  bool autolink() {
    std::size_t index = at_ + 1;
    if (index < source_.size() && letter(static_cast<unsigned char>(source_[index]))) {
      while (index < source_.size() && (alphanumeric(static_cast<unsigned char>(source_[index])) || source_[index] == '+' ||
                                        source_[index] == '.' || source_[index] == '-')) {
        ++index;
      }
      const std::size_t scheme = index - at_ - 1;
      if (index < source_.size() && source_[index] == ':' && scheme >= 2 && scheme <= 32) {
        while (index < source_.size() && source_[index] != '<' && source_[index] != '>' && source_[index] != ' ' &&
               !control(static_cast<unsigned char>(source_[index]))) {
          ++index;
        }
        if (index >= source_.size() || source_[index] != '>') return false;
        const auto link = append(Kind::Autolink, at_, index + 1, decodeCharacterReferences(source_.substr(at_ + 1, index - at_ - 1)));
        node(link).angle = true;
        at_ = index + 1;
        return true;
      }
    }
    index = at_ + 1;
    while (index < source_.size() && (alphanumeric(static_cast<unsigned char>(source_[index])) ||
                                      std::string_view(".!#$%&'*+/=?^_`{|}~-").find(source_[index]) != kNone)) {
      ++index;
    }
    if (index == at_ + 1 || index >= source_.size() || source_[index] != '@') return false;
    do {
      const std::size_t label = ++index;
      while (index < source_.size() && (alphanumeric(static_cast<unsigned char>(source_[index])) || source_[index] == '-')) ++index;
      if (index == label || index - label > 63 || source_[label] == '-' || source_[index - 1] == '-') return false;
    } while (index < source_.size() && source_[index] == '.');
    if (index >= source_.size() || source_[index] != '>') return false;
    const auto link = append(Kind::Autolink, at_, index + 1, std::string(source_.substr(at_ + 1, index - at_ - 1)));
    node(link).angle = true;
    node(link).flag = true;
    at_ = index + 1;
    return true;
  }

  // The end of a construct that runs to `closing`, searched from `from`.
  std::size_t endAfter(std::string_view closing, std::size_t from, bool& missing) {
    if (missing) return kNone;
    const auto found = source_.find(closing, from);
    work_.spend((found == kNone ? source_.size() : found) - std::min(from, source_.size()));
    if (found == kNone) {
      missing = true;
      return kNone;
    }
    return found + closing.size();
  }

  // Raw HTML: a comment leaves nothing behind, an allowed tag becomes an
  // element, and anything else is shown as written.
  bool markup() {
    const auto rest = source_.substr(at_);
    if (rest.starts_with("<!--")) {
      const std::size_t end = rest.starts_with("<!-->")    ? at_ + 5
                              : rest.starts_with("<!--->") ? at_ + 6
                                                           : endAfter("-->", at_ + 4, no_comment_end_);
      if (end == kNone) return false;
      at_ = end;
      return true;
    }
    std::size_t end = kNone;
    if (rest.starts_with("<?")) {
      end = endAfter("?>", at_ + 2, no_instruction_end_);
    } else if (rest.starts_with("<![CDATA[")) {
      end = endAfter("]]>", at_ + 9, no_cdata_end_);
    } else if (rest.size() > 2 && rest[1] == '!' && letter(static_cast<unsigned char>(rest[2]))) {
      end = endAfter(">", at_ + 2, no_declaration_end_);
    } else {
      std::size_t read = at_;
      const auto tag = htmlTag(source_, at_, read);
      work_.spend(read - at_);
      if (tag) {
        if (allowedTag(*tag)) return true;
        end = tag->end;
      }
    }
    if (end == kNone) return false;
    append(Kind::Verbatim, at_, end);
    at_ = end;
    return true;
  }

  bool allowedTag(const HtmlTag& tag) {
    if (!tag.attributes.empty()) return tag.name == "img" && !tag.closing && imageTag(tag);
    const bool empty = contains(kVoidTags, tag.name);
    if (empty ? tag.closing : (tag.self_closing || !contains(kInlineTags, tag.name))) return false;
    node(append(Kind::Tag, at_, tag.end, std::string(tag.name))).flag = tag.closing;
    at_ = tag.end;
    return true;
  }

  // <img src="…" alt="…" title="…" width="…" height="…">: every attribute has
  // to be one of these and usable, or the tag stays text, so nothing that is
  // written is dropped without a trace.
  bool imageTag(const HtmlTag& tag) {
    InlineLink link;
    link.tag = true;
    std::vector<std::string_view> seen;
    for (const auto& attribute : tag.attributes) {
      if (std::find(seen.begin(), seen.end(), attribute.name) != seen.end()) return refusedImage(tag, "the attribute " + quoted(attribute.name) + " is given twice");
      seen.push_back(attribute.name);
      std::string value = decodeCharacterReferences(attribute.value);
      if (attribute.name == "src") {
        link.destination = std::string(trim(value));
      } else if (attribute.name == "alt") {
        link.alternative = std::move(value);
      } else if (attribute.name == "title") {
        link.title = std::move(value);
        link.has_title = true;
      } else if (attribute.name == "width" || attribute.name == "height") {
        const auto size = imageSize(trim(value));
        if (!size) return refusedImage(tag, "the " + std::string(attribute.name) + " " + quoted(value) + " is neither pixels (300) nor a percentage (50%)");
        (attribute.name == "width" ? link.width : link.height) = *size;
      } else if (attribute.name != "loading") {  // every image is loaded lazily
        return refusedImage(tag, "the attribute " + quoted(attribute.name) + " is not supported (src, alt, title, width and height are)");
      }
    }
    if (link.destination.empty()) return refusedImage(tag, "it has no src");
    addImage(tag, std::move(link));
    return true;
  }

  void addImage(const HtmlTag& tag, InlineLink link) {
    const auto image = append(Kind::Image, at_, tag.end);
    tree_.links.push_back(std::move(link));
    node(image).link = static_cast<std::uint32_t>(tree_.links.size() - 1);
    at_ = tag.end;
  }

  // An <img> that stays text still says why, so a page's author learns it.
  bool refusedImage(const HtmlTag& tag, const std::string& reason) {
    InlineLink link;
    link.tag = true;
    link.problem = "<img> is shown as text: " + reason;
    addImage(tag, std::move(link));
    return true;
  }

  // ---- bare web addresses ----

  // Whether the character at source_[index] can be part of a host name;
  // `index` moves past it when it can.
  bool hostCharacter(std::size_t& index) const {
    const auto byte = static_cast<unsigned char>(source_[index]);
    if (byte < 0x80) {
      if (!alphanumeric(byte) && byte != '-' && byte != '_') return false;
      ++index;
      return true;
    }
    std::size_t next = index;
    const char32_t character = nextCodePoint(source_, next);
    if (isUnicodeWhitespace(character) || isUnicodePunctuation(character)) return false;
    index = next;
    return true;
  }

  // GitHub's rules for an address without angle brackets: `www.` or a web
  // scheme, a host name with no underscore in its last two parts, then
  // everything up to white space or `<`, less the punctuation that ends the
  // sentence around it. Inside brackets it ends at the bracket.
  std::size_t bareLinkEnd(std::size_t at) const {
    const char initial = source_[at];
    if (initial != 'h' && initial != 'w' && initial != 'f' && initial != 'H' && initial != 'F') return kNone;
    const auto rest = source_.substr(at);
    const auto before = at == 0 ? ' ' : source_[at - 1];
    std::size_t host = 0;
    bool needs_dot = false;
    if (rest.starts_with("www.")) {
      if (!space(static_cast<unsigned char>(before)) && std::string_view("*_~(").find(before) == kNone) return kNone;
      host = at;
      needs_dot = true;
    } else {
      if (alphanumeric(static_cast<unsigned char>(before))) return kNone;
      for (const std::string_view scheme : {"https://", "http://", "ftp://"}) {
        if (startsWithIgnoringCase(rest, scheme)) host = at + scheme.size();
      }
      if (host == 0) return kNone;
    }
    std::size_t index = host;
    std::size_t dots = 0, underscores = 0, underscores_before = 0;
    while (index < source_.size() && index - host <= kMaximumHostBytes) {
      if (source_[index] == '.') {
        std::size_t next = index + 1;
        if (index == host || next >= source_.size() || !hostCharacter(next)) break;
        ++dots;
        underscores_before = underscores;
        underscores = 0;
        ++index;
        continue;
      }
      if (source_[index] == '_') ++underscores;
      if (!hostCharacter(index)) break;
    }
    if (index == host || index - host > kMaximumHostBytes || underscores + underscores_before > 0 || (needs_dot && dots == 0)) return kNone;
    std::size_t brackets = 0;
    std::size_t opening = 0, closing = 0;
    for (; index < source_.size() && !space(static_cast<unsigned char>(source_[index])) && source_[index] != '<'; ++index) {
      if (source_[index] == '[') {
        ++brackets;
      } else if (source_[index] == ']' && !brackets_.empty()) {
        if (brackets == 0) break;
        --brackets;
      } else if (source_[index] == '(') {
        ++opening;
      } else if (source_[index] == ')') {
        ++closing;
      }
    }
    while (index > host) {
      const char last = source_[index - 1];
      if (last == ')') {
        if (closing <= opening) break;
        --closing;
      } else if (last == ';') {
        // `&copy;` right before the end is a character, not part of the address.
        std::size_t name = index - 1;
        while (name > host && alphanumeric(static_cast<unsigned char>(source_[name - 1]))) --name;
        if (name < index - 1 && source_[name - 1] == '&') index = name;
      } else if (std::string_view("?!.,:*_~'\"").find(last) == kNone) {
        break;
      }
      --index;
    }
    return index > host ? index : kNone;
  }

  // ---- emphasis ----

  void delimiterRun() {
    const char marker = source_[at_];
    const std::size_t begin = at_;
    while (at_ < source_.size() && source_[at_] == marker) ++at_;
    const std::size_t count = at_ - begin;
    // Strikethrough is exactly two tildes; any other number of them is text.
    if (marker == '~' && count != 2) return text(begin, at_);
    const char32_t before = begin == 0 ? U'\n' : previousCodePoint(source_, begin);
    std::size_t next = at_;
    const char32_t after = at_ >= source_.size() ? U'\n' : nextCodePoint(source_, next);
    const bool space_before = isUnicodeWhitespace(before), space_after = isUnicodeWhitespace(after);
    const bool punctuation_before = isUnicodePunctuation(before), punctuation_after = isUnicodePunctuation(after);
    const bool left = !space_after && (!punctuation_after || space_before || punctuation_before);
    const bool right = !space_before && (!punctuation_before || space_after || punctuation_after);
    Delimiter delimiter;
    delimiter.node = append(Kind::Text, begin, at_);
    delimiter.marker = marker;
    delimiter.count = delimiter.original = static_cast<std::uint32_t>(count);
    delimiter.can_open = marker == '_' ? left && (!right || punctuation_before) : left;
    delimiter.can_close = marker == '_' ? right && (!left || punctuation_after) : right;
    if (!delimiter.can_open && !delimiter.can_close) return;
    delimiter.previous = last_delimiter_;
    const int index = static_cast<int>(delimiters_.size());
    delimiters_.push_back(delimiter);
    if (last_delimiter_ >= 0) delimiters_[static_cast<std::size_t>(last_delimiter_)].next = index;
    else first_delimiter_ = index;
    last_delimiter_ = index;
  }

  Delimiter& delimiter(int index) { return delimiters_[static_cast<std::size_t>(index)]; }

  void removeDelimiter(int index) {
    const int before = delimiter(index).previous, after = delimiter(index).next;
    if (before >= 0) delimiter(before).next = after;
    else first_delimiter_ = after;
    if (after >= 0) delimiter(after).previous = before;
    else last_delimiter_ = before;
  }

  // CommonMark's "process emphasis": pairs every run that can close with the
  // nearest earlier one it matches, for the runs after `bottom` (-1: all),
  // and then drops them.
  void processEmphasis(int bottom) {
    // For each kind of closing run, the last run already known not to open
    // it: without this, runs that never match are searched again and again.
    std::array<int, 13> floor;
    floor.fill(bottom);
    int closer = bottom < 0 ? first_delimiter_ : delimiter(bottom).next;
    while (closer >= 0) {
      work_.spend(1);
      if (!delimiter(closer).can_close) {
        closer = delimiter(closer).next;
        continue;
      }
      const Delimiter closing = delimiter(closer);
      const std::size_t kind = closing.marker == '~' ? 12
                                                     : (closing.marker == '_' ? 6U : 0U) + (closing.can_open ? 3U : 0U) + closing.original % 3;
      int opener = closing.previous;
      bool found = false;
      for (; opener > floor[kind]; opener = delimiter(opener).previous) {
        work_.spend(1);
        const Delimiter& candidate = delimiter(opener);
        if (!candidate.can_open || candidate.marker != closing.marker) continue;
        // The "multiple of 3" rule keeps `*foo**bar*` from pairing halves.
        if ((candidate.can_close || closing.can_open) && closing.original % 3 != 0 &&
            (candidate.original + closing.original) % 3 == 0) continue;
        found = true;
        break;
      }
      if (found) {
        closer = emphasize(opener, closer);
        continue;
      }
      floor[kind] = closing.previous;
      const int next = closing.next;
      if (!closing.can_open) removeDelimiter(closer);
      closer = next;
    }
    last_delimiter_ = bottom;
    if (bottom < 0) first_delimiter_ = -1;
    else delimiter(bottom).next = -1;
  }

  // Encloses what is between the two runs; returns the run to go on with.
  int emphasize(int opener, int closer) {
    const std::uint32_t use = delimiter(opener).count >= 2 && delimiter(closer).count >= 2 ? 2 : 1;
    const std::uint32_t open_node = delimiter(opener).node, close_node = delimiter(closer).node;
    const char marker = delimiter(opener).marker;
    // The delimiters between them did not match anything and are text.
    delimiter(opener).next = closer;
    delimiter(closer).previous = opener;
    node(open_node).end -= use;
    node(close_node).begin += use;
    const auto element = create(marker == '~' ? Kind::Strike : use == 2 ? Kind::Strong : Kind::Emphasis, node(open_node).end,
                                node(close_node).begin);
    node(element).delimiter = marker;
    enclose(open_node, close_node, element);
    if ((delimiter(opener).count -= use) == 0) {
      unlink(open_node);
      removeDelimiter(opener);
    }
    if ((delimiter(closer).count -= use) == 0) {
      unlink(close_node);
      const int next = delimiter(closer).next;
      removeDelimiter(closer);
      return next;
    }
    return closer;
  }

  // ---- links and images ----

  // `[^label]` at source_[index] with a definition: where it ends, else 0.
  std::size_t footnoteAt(std::size_t index) const {
    if (options_.footnotes == nullptr || index + 1 >= source_.size() || source_[index + 1] != '^') return 0;
    const std::size_t begin = index + 2;
    std::size_t end = begin;
    while (end < source_.size() && end - begin <= kMaximumFootnoteLabelBytes && source_[end] != ']' && source_[end] != '[' &&
           !space(static_cast<unsigned char>(source_[end]))) {
      ++end;
    }
    if (end == begin || end >= source_.size() || source_[end] != ']') return 0;
    return options_.footnotes->count(footnoteKey(source_.substr(begin, end - begin))) != 0 ? end + 1 : 0;
  }

  void openBracket(bool image) {
    if (!image) {
      if (const std::size_t end = footnoteAt(at_); end != 0) {
        append(Kind::Footnote, at_, end, footnoteKey(source_.substr(at_ + 2, end - at_ - 3)));
        at_ = end;
        return;
      }
    }
    if (!brackets_.empty()) brackets_.back().nested = true;
    Bracket bracket;
    bracket.begin = at_;
    bracket.content = at_ + (image ? 2 : 1);
    bracket.image = image;
    bracket.node = append(Kind::Text, bracket.begin, bracket.content);
    bracket.delimiter = last_delimiter_;
    brackets_.push_back(bracket);
    at_ = bracket.content;
  }

  // `(destination "title")` right after a label.
  std::size_t inlineTail(std::size_t at, InlineLink& link) {
    if (at >= source_.size() || source_[at] != '(') return kNone;
    const auto destination = linkDestination(source_, skipSpace(source_, at + 1));
    if (!destination) return kNone;
    std::size_t index = skipSpace(source_, destination->end);
    std::optional<Part> title;
    if (index > destination->end) {
      title = linkTitle(source_, index);
      if (title) index = skipSpace(source_, title->end);
    }
    work_.spend(index - at);
    if (index >= source_.size() || source_[index] != ')') return kNone;
    link.destination = unescape(destination->text);
    if (title) {
      link.title = unescape(title->text);
      link.has_title = !title->text.empty();
    }
    return index + 1;
  }

  // `[label]`, `[]` or nothing after a label, naming a definition.
  std::size_t referenceTail(const Bracket& bracket, std::size_t at, InlineLink& link) {
    if (options_.definitions == nullptr || options_.definitions->empty()) return kNone;
    std::string_view label;
    std::size_t end = at;
    if (at < source_.size() && source_[at] == '[' && footnoteAt(at) == 0) {
      if (at + 1 < source_.size() && source_[at + 1] == ']') {
        end = at + 2;
      } else if (const auto closing = labelEnd(source_, at); closing != kNone) {
        label = source_.substr(at + 1, closing - at - 2);
        end = closing;
      }
    }
    if (label.empty()) {
      if (bracket.nested || at - 1 - bracket.content > kMaximumLabelBytes) return kNone;
      label = source_.substr(bracket.content, at - 1 - bracket.content);
    }
    work_.spend(label.size() + 1);
    const auto found = options_.definitions->find(normalizedLabel(label));
    if (found == options_.definitions->end()) return kNone;
    link.destination = found->second.destination;
    link.title = found->second.title;
    link.has_title = !link.title.empty();
    return end;
  }

  void closeBracket() {
    const std::size_t closing = at_++;
    if (brackets_.empty()) return text(closing, at_);
    const Bracket bracket = brackets_.back();
    brackets_.pop_back();
    if (!bracket.active) return text(closing, at_);
    InlineLink link;
    std::size_t end = inlineTail(at_, link);
    if (end == kNone) end = referenceTail(bracket, at_, link);
    if (end == kNone) return text(closing, at_);
    if (bracket.image && end < source_.size() && source_[end] == '{') {
      const std::size_t after = imageAttributes(source_, end, link);
      if (after != kNone) end = after;
    }
    // The label's own emphasis pairs up before anything outside can.
    processEmphasis(bracket.delimiter);
    const auto element = create(bracket.image ? Kind::Image : Kind::Link, bracket.begin, end);
    tree_.links.push_back(std::move(link));
    node(element).link = static_cast<std::uint32_t>(tree_.links.size() - 1);
    enclose(bracket.node, 0, element);
    unlink(bracket.node);
    at_ = end;
    if (bracket.image) return;
    for (auto earlier = brackets_.rbegin(); earlier != brackets_.rend(); ++earlier) {
      if (earlier->image) continue;
      if (!earlier->active) break;
      earlier->active = false;
    }
  }
};

}  // namespace

InlineTree parseInlines(std::string_view source, const InlineOptions& options, WorkBudget& work) {
  return InlineParser(source, options, work).parse();
}

std::string plainText(const InlineTree& tree, const InlineNode& node) {
  using Kind = InlineNode::Kind;
  if (tree.links[node.link].tag) return tree.links[node.link].alternative;
  std::string result;
  std::vector<std::uint32_t> pending{node.first};
  while (!pending.empty()) {
    const auto index = pending.back();
    pending.pop_back();
    if (index == 0) continue;
    const auto& child = tree.nodes[index];
    pending.push_back(child.next);
    switch (child.kind) {
      case Kind::SoftBreak:
      case Kind::HardBreak: result += ' '; break;
      case Kind::Tag: break;
      case Kind::Emphasis:
      case Kind::Strong:
      case Kind::Strike:
      case Kind::Link: pending.push_back(child.first); break;
      case Kind::Image:
        if (tree.links[child.link].tag) result += tree.links[child.link].alternative;
        else pending.push_back(child.first);
        break;
      default: result += tree.text(child);
    }
  }
  return result;
}

std::optional<ParsedDefinition> linkDefinition(std::string_view text) {
  if (!text.starts_with('[') || text.starts_with("[^")) return std::nullopt;
  const std::size_t label = labelEnd(text, 0);
  if (label == kNone || label >= text.size() || text[label] != ':') return std::nullopt;
  const std::size_t start = skipSpace(text, label + 1);
  if (start >= text.size()) return std::nullopt;
  const auto destination = linkDestination(text, start);
  if (!destination || destination->end == start) return std::nullopt;
  ParsedDefinition result;
  result.label = normalizedLabel(text.substr(1, label - 2));
  result.definition.destination = unescape(destination->text);
  const auto lineEnds = [&](std::size_t at) { return at >= text.size() || text[at] == '\n'; };
  std::size_t end = skipBlanks(text, destination->end);
  const bool alone = lineEnds(end);
  // A title belongs to the definition only when nothing follows it on its
  // line; otherwise a definition whose line already ended stands without it.
  const std::size_t quote = skipSpace(text, destination->end);
  if (const auto title = quote > destination->end ? linkTitle(text, quote) : std::nullopt) {
    const std::size_t after = skipBlanks(text, title->end);
    if (lineEnds(after)) {
      result.definition.title = unescape(title->text);
      result.length = std::min(after + 1, text.size());
      return result;
    }
  }
  if (!alone) return std::nullopt;
  result.length = std::min(end + 1, text.size());
  return result;
}

std::string footnoteKey(std::string_view label) { return foldCase(label); }

bool completeTagLine(std::string_view line) {
  if (!line.starts_with('<')) return false;
  std::size_t read = 0;
  const auto tag = htmlTag(line, 0, read);
  if (!tag || !trim(line.substr(tag->end)).empty()) return false;
  // The tags of the first kind only start a block in the way it says.
  std::string name(tag->name);
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
  return tag->closing || !contains(kRawTextTags, name);
}

}  // namespace ckgit::markdown
