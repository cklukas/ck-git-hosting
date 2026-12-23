// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "markdown_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>

#include "ckgit/html_entities.hpp"
#include "ckgit/text.hpp"

namespace ckgit::markdown {

std::string_view trim(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
  return value;
}

std::string_view trimLeft(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
  return value;
}

std::size_t indentation(std::string_view line) {
  std::size_t columns = 0;
  for (char byte : line) {
    if (byte == ' ') ++columns;
    else if (byte == '\t') columns += 4 - columns % 4;
    else break;
  }
  return columns;
}

bool punctuation(unsigned char byte) {
  return (byte >= 0x21 && byte <= 0x2f) || (byte >= 0x3a && byte <= 0x40) || (byte >= 0x5b && byte <= 0x60) ||
         (byte >= 0x7b && byte <= 0x7e);
}

bool alphanumeric(unsigned char byte) {
  return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
}

std::string unescape(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (std::size_t index = 0; index < value.size();) {
    if (value[index] == '\\' && index + 1 < value.size() && punctuation(static_cast<unsigned char>(value[index + 1]))) {
      result += value[index + 1];
      index += 2;
      continue;
    }
    if (value[index] == '&') {
      if (const auto reference = characterReference(value.substr(index))) {
        result += reference->characters;
        index += reference->length;
        continue;
      }
    }
    result += value[index++];
  }
  return result;
}

std::string quoted(std::string_view text) {
  constexpr std::size_t kMaximumBytes = 160;
  std::string result(text.substr(0, kMaximumBytes));
  while (!result.empty() && !isValidUtf8(result)) result.pop_back();
  for (char& byte : result) {
    if (static_cast<unsigned char>(byte) < 0x20 || byte == 0x7f) byte = ' ';
  }
  return "'" + result + (result.size() < text.size() ? "...'" : "'");
}

std::optional<Fence> fenceStart(std::string_view line) {
  if (indentation(line) > 3) return {};
  line = trim(line);
  if (line.empty() || (line.front() != '`' && line.front() != '~')) return {};
  std::size_t count = 0;
  while (count < line.size() && line[count] == line.front()) ++count;
  if (count < 3) return {};
  const auto info = trim(line.substr(count));
  if (line.front() == '`' && info.find('`') != std::string_view::npos) return {};
  return Fence{line.front(), count, std::string(info)};
}

bool fenceCloses(const Fence& fence, std::string_view line) {
  if (indentation(line) > 3) return false;
  const auto closing = trim(line);
  std::size_t count = 0;
  while (count < closing.size() && closing[count] == fence.marker) ++count;
  return count >= fence.length && count == closing.size();
}

namespace {

// ---- what a line can start --------------------------------------------------------
// Each of these reads a line from its first non-blank byte; the parser has
// checked that it is indented by at most three columns.

bool thematicBreak(std::string_view line) {
  if (line.empty() || (line.front() != '-' && line.front() != '*' && line.front() != '_')) return false;
  std::size_t count = 0;
  for (const char byte : line) {
    if (byte == line.front()) ++count;
    else if (byte != ' ' && byte != '\t') return false;
  }
  return count >= 3;
}

std::size_t headingLevel(std::string_view line) {
  std::size_t count = 0;
  while (count < line.size() && line[count] == '#') ++count;
  return count >= 1 && count <= 6 && (count == line.size() || line[count] == ' ' || line[count] == '\t') ? count : 0;
}

// A heading's text without the closing sequence of #s it may have.
std::string_view headingText(std::string_view line, std::size_t level) {
  const auto text = trim(line.substr(level));
  std::size_t closing = text.size();
  while (closing > 0 && text[closing - 1] == '#') --closing;
  if (closing < text.size() && (closing == 0 || text[closing - 1] == ' ' || text[closing - 1] == '\t')) {
    return trim(text.substr(0, closing));
  }
  return text;
}

// The underline of a setext heading: its level, or 0.
std::size_t setextLevel(std::string_view line) {
  const auto text = trim(line);
  if (text.empty() || (text.front() != '=' && text.front() != '-')) return 0;
  if (text.find_first_not_of(text.front()) != std::string_view::npos) return 0;
  return text.front() == '=' ? 1 : 2;
}

struct ListMarker {
  bool ordered = false;
  char marker = '-';
  std::string start;
  std::size_t length = 0;
};

std::optional<ListMarker> listMarker(std::string_view line) {
  ListMarker result;
  if (line.empty()) return {};
  if (line.front() == '-' || line.front() == '+' || line.front() == '*') {
    result.marker = line.front();
    result.length = 1;
  } else {
    std::size_t digits = 0;
    while (digits < line.size() && line[digits] >= '0' && line[digits] <= '9') ++digits;
    if (digits == 0 || digits > 9 || digits == line.size() || (line[digits] != '.' && line[digits] != ')')) return {};
    result.ordered = true;
    result.marker = line[digits];
    const auto number = line.substr(0, digits);
    result.start = std::string(number.substr(std::min(number.find_first_not_of('0'), digits - 1)));
    result.length = digits + 1;
  }
  if (result.length < line.size() && line[result.length] != ' ' && line[result.length] != '\t') return {};
  return result;
}

// A `:::` line: the opener of a container (with its kind and the rest of the
// line) or, with an empty kind, a closer. `colons` is the marker's length.
struct ContainerLine {
  std::size_t colons = 0;
  std::string kind;
  std::string title;
  bool open = false;  // `{open}` after a details title
};

constexpr std::array<std::string_view, 10> kContainerKinds{"info",    "note",   "tip",    "important",  "warning",
                                                           "caution", "danger", "details", "code-group", "tabs"};

std::optional<ContainerLine> containerLine(std::string_view line) {
  auto text = trim(line);
  std::size_t colons = 0;
  while (colons < text.size() && text[colons] == ':') ++colons;
  if (colons < 3) return std::nullopt;
  text = trim(text.substr(colons));
  ContainerLine result;
  result.colons = colons;
  if (text.empty()) return result;
  std::size_t end = 0;
  while (end < text.size() && (alphanumeric(static_cast<unsigned char>(text[end])) || text[end] == '-')) ++end;
  auto kind = std::string(text.substr(0, end));
  std::transform(kind.begin(), kind.end(), kind.begin(), [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
  if (std::find(kContainerKinds.begin(), kContainerKinds.end(), kind) == kContainerKinds.end()) return std::nullopt;
  auto rest = text.substr(end);
  if (!rest.empty() && rest.front() == '[') {
    // Docusaurus spells the title right after the kind: `:::tip[Title]`.
    const auto close = rest.rfind(']');
    if (close == std::string_view::npos) return std::nullopt;
    result.title = std::string(trim(rest.substr(1, close - 1)));
    rest = rest.substr(close + 1);
  } else if (!rest.empty() && rest.front() != ' ' && rest.front() != '\t') {
    return std::nullopt;
  }
  rest = trim(rest);
  if (rest.ends_with("{open}")) {
    result.open = true;
    rest = trim(rest.substr(0, rest.size() - 6));
  }
  if (result.title.empty()) result.title = std::string(rest);
  result.kind = std::move(kind);
  return result;
}

// `== Label` starting a tab inside `::: tabs`.
std::optional<std::string_view> tabLabel(std::string_view line) {
  const auto text = trim(line);
  if (!text.starts_with("== ") || trim(text.substr(3)).empty()) return std::nullopt;
  return trim(text.substr(3));
}

// `[^label]: ` at the start of a footnote definition; `content` is where its
// text starts.
std::optional<std::string_view> footnoteDefinition(std::string_view line, std::size_t& content) {
  if (!line.starts_with("[^")) return std::nullopt;
  const auto close = line.substr(0, 2 + 64 + 2).find("]:");
  if (close == std::string_view::npos || close <= 2) return std::nullopt;
  const auto label = line.substr(2, close - 2);
  if (label.find_first_of(" \t[]") != std::string_view::npos) return std::nullopt;
  content = close + 2;
  return label;
}

// `: ` opening a definition in a definition list.
bool definitionMarker(std::string_view line) {
  return line.size() > 2 && line.front() == ':' && (line[1] == ' ' || line[1] == '\t') && !trim(line.substr(1)).empty();
}

// `<<< path…`: a code snippet include.
bool snippetLine(std::string_view line) { return line.starts_with("<<< ") && !trim(line.substr(4)).empty(); }

std::optional<std::string_view> summaryLine(std::string_view line) {
  const auto text = trim(line);
  if (!text.starts_with("<summary>") || !text.ends_with("</summary>") || text.size() < 19) return std::nullopt;
  return trim(text.substr(9, text.size() - 19));
}

// `<details>` or `<details open>` opens a disclosure block. Nothing but its
// summary may follow on the line.
struct DetailsOpener {
  bool open = false;
  std::optional<std::string_view> summary;
};
std::optional<DetailsOpener> detailsOpener(std::string_view line) {
  const auto text = trim(line);
  for (const std::string_view tag : {std::string_view("<details>"), std::string_view("<details open>")}) {
    if (!text.starts_with(tag)) continue;
    const auto rest = trim(text.substr(tag.size()));
    const auto summary = summaryLine(rest);
    if (!rest.empty() && !summary) return std::nullopt;
    return DetailsOpener{tag != "<details>", summary};
  }
  return std::nullopt;
}

bool detailsCloser(std::string_view line) { return trim(line) == "</details>"; }

// GitHub's alerts: a blockquote whose first line is exactly one of these
// markers (case-sensitive, nothing else on the line) and which has content
// below it. Any other first line, or a marker with no body, is a blockquote.
struct AlertKind {
  std::string_view marker;
  std::string_view kind;
};
constexpr std::array<AlertKind, 5> kAlertKinds{{{"[!NOTE]", "note"},
                                                {"[!TIP]", "tip"},
                                                {"[!IMPORTANT]", "important"},
                                                {"[!WARNING]", "warning"},
                                                {"[!CAUTION]", "caution"}}};

const AlertKind* alertKind(std::string_view line) {
  const auto text = trim(line);
  for (const auto& kind : kAlertKinds) {
    if (text == kind.marker) return &kind;
  }
  return nullptr;
}

// ---- tables ------------------------------------------------------------------------

// The cells of a table row. As in GitHub's specification the row is split
// before anything inside a cell is read: every `|` separates, in a code span
// too, unless a backslash is right before it; that backslash is then gone.
std::vector<std::string> tableCells(std::string_view line) {
  line = trim(line);
  if (line.starts_with('|')) line.remove_prefix(1);
  std::vector<std::string> cells;
  std::string cell;
  bool ended = false;  // by a `|` with nothing after it so far
  for (std::size_t index = 0; index < line.size(); ++index) {
    ended = false;
    if (line[index] == '|' && index > 0 && line[index - 1] == '\\') {
      cell.back() = '|';
    } else if (line[index] == '|') {
      cells.emplace_back(trim(cell));
      cell.clear();
      ended = true;
    } else {
      cell += line[index];
    }
  }
  if (!ended) cells.emplace_back(trim(cell));
  return cells;
}

// The alignments a table's delimiter row gives, if the line is one. A row of
// dashes alone is the underline of a heading, so it needs a `|`.
std::vector<std::string> tableAlignment(std::string_view line) {
  if (line.find('|') == std::string_view::npos || line.find_first_not_of(" \t|:-") != std::string_view::npos) return {};
  if (line.starts_with("- ") || line.starts_with("-\t")) return {};  // a list item, as on GitHub
  const auto cells = tableCells(line);
  if (cells.size() > 128) return {};
  std::vector<std::string> alignment;
  for (std::string_view cell : cells) {
    const bool left = cell.starts_with(':');
    if (left) cell.remove_prefix(1);
    const bool right = cell.ends_with(':');
    if (right) cell.remove_suffix(1);
    if (cell.empty() || cell.find_first_not_of('-') != std::string_view::npos) return {};
    alignment.emplace_back(left && right ? "center" : right ? "right" : "left");
  }
  return alignment;
}

// ---- HTML blocks ---------------------------------------------------------------------

constexpr auto kBlockTags = std::to_array<std::string_view>(
    {"address", "article", "aside", "base", "basefont", "blockquote", "body", "caption", "center", "col", "colgroup", "dd",
     "details", "dialog", "dir", "div", "dl", "dt", "fieldset", "figcaption", "figure", "footer", "form", "frame", "frameset",
     "h1", "h2", "h3", "h4", "h5", "h6", "head", "header", "hr", "html", "iframe", "legend", "li", "link", "main", "menu",
     "menuitem", "nav", "noframes", "ol", "optgroup", "option", "p", "param", "search", "section", "summary", "table", "tbody",
     "td", "tfoot", "th", "thead", "title", "tr", "track", "ul"});
constexpr std::array<std::string_view, 4> kRawTextTags{"pre", "script", "style", "textarea"};

std::string lowercase(std::string_view text) {
  std::string result(text);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
  return result;
}

// Which kind of HTML block a line starts, by CommonMark's start conditions.
std::optional<HtmlBlock> htmlBlockStart(std::string_view line, bool in_paragraph) {
  if (!line.starts_with('<')) return std::nullopt;
  if (line.starts_with("<!--")) return HtmlBlock::Comment;
  if (line.starts_with("<?")) return HtmlBlock::Instruction;
  if (line.starts_with("<![CDATA[")) return HtmlBlock::Cdata;
  if (line.size() > 2 && line[1] == '!') {
    return std::isalpha(static_cast<unsigned char>(line[2])) != 0 ? std::optional(HtmlBlock::Declaration) : std::nullopt;
  }
  const bool closing = line.starts_with("</");
  const std::size_t start = closing ? 2 : 1;
  std::size_t end = start;
  while (end < line.size() && end - start < 16 && alphanumeric(static_cast<unsigned char>(line[end]))) ++end;
  const auto name = lowercase(line.substr(start, end - start));
  const bool ends = end == line.size() || line[end] == ' ' || line[end] == '\t' || line[end] == '>';
  if (!closing && ends && std::find(kRawTextTags.begin(), kRawTextTags.end(), name) != kRawTextTags.end()) return HtmlBlock::Raw;
  if ((ends || line.substr(end).starts_with("/>")) && std::find(kBlockTags.begin(), kBlockTags.end(), name) != kBlockTags.end()) {
    return HtmlBlock::Tag;
  }
  if (!in_paragraph && completeTagLine(line)) return HtmlBlock::Tag;
  return std::nullopt;
}

// Whether a line of an HTML block holds what ends it. The kinds that end at
// a blank line are ended by the parser.
bool htmlBlockEnds(HtmlBlock kind, std::string_view line) {
  const auto holds = [&](std::string_view closing) { return line.find(closing) != std::string_view::npos; };
  switch (kind) {
    case HtmlBlock::Comment: return holds("-->");
    case HtmlBlock::Instruction: return holds("?>");
    case HtmlBlock::Declaration: return holds(">");
    case HtmlBlock::Cdata: return holds("]]>");
    case HtmlBlock::Raw: {
      const auto text = lowercase(line);
      return std::any_of(kRawTextTags.begin(), kRawTextTags.end(),
                         [&](std::string_view name) { return text.find("</" + std::string(name) + ">") != std::string::npos; });
    }
    case HtmlBlock::Tag: break;
  }
  return false;
}

// ---- the parser ------------------------------------------------------------------------

// A position in a line, by byte and by column: a tab reaches to the next
// multiple of four, and a container may take part of one.
class Cursor {
 public:
  explicit Cursor(std::string_view line) : line_(line) { find(); }

  std::size_t indent() const { return next_column_ - column_; }  // columns up to the next non-blank byte
  bool blank() const { return next_ == line_.size(); }
  std::string_view rest() const { return line_.substr(next_); }  // from that byte
  bool atBlank() const { return offset_ < line_.size() && (line_[offset_] == ' ' || line_[offset_] == '\t'); }

  // The line from here on, the rest of a partly taken tab as spaces.
  std::string remainder() const {
    if (!split_tab_) return std::string(line_.substr(offset_));
    return std::string(4 - column_ % 4, ' ') + std::string(line_.substr(offset_ + 1));
  }

  void skipIndent() {
    offset_ = next_;
    column_ = next_column_;
    split_tab_ = false;
    find();
  }

  // Past `count` bytes that are neither blanks nor tabs (a marker).
  void skipBytes(std::size_t count) {
    offset_ += count;
    column_ += count;
    split_tab_ = false;
    find();
  }

  void skipColumns(std::size_t count) {
    while (count > 0 && offset_ < line_.size()) {
      if (line_[offset_] == '\t') {
        const std::size_t width = 4 - column_ % 4;
        const std::size_t taken = std::min(count, width);
        split_tab_ = width > count;
        column_ += taken;
        if (!split_tab_) ++offset_;
        count -= taken;
      } else {
        split_tab_ = false;
        ++offset_;
        ++column_;
        --count;
      }
    }
    find();
  }

 private:
  void find() {
    next_ = offset_;
    next_column_ = column_;
    for (; next_ < line_.size(); ++next_) {
      if (line_[next_] == ' ') ++next_column_;
      else if (line_[next_] == '\t') next_column_ += 4 - next_column_ % 4;
      else break;
    }
  }

  std::string_view line_;
  std::size_t offset_ = 0;
  std::size_t column_ = 0;
  std::size_t next_ = 0;
  std::size_t next_column_ = 0;
  bool split_tab_ = false;
};

// CommonMark's block structure algorithm: `open_` is the path of open blocks
// from the document to the block that takes text. Each line first descends
// through the containers it continues, then opens the blocks it starts, and
// what is left of it is text.
class BlockParser {
 public:
  BlockParser(const Lines& lines, const LineNumbers& numbers, const BlockOptions& options, WorkBudget& work)
      : lines_(lines), numbers_(numbers), options_(options), work_(work) {
    tree_.storage.emplace_back(Kind::Document);
    tree_.document = &tree_.storage.back();
    open_.push_back(tree_.document);
  }

  BlockTree parse() {
    while (true) {
      for (; line_ < lines_.size(); ++line_) readLine();
      if (!abandonFormula()) break;
      ++line_;
    }
    while (!open_.empty()) finalize();
    return std::move(tree_);
  }

 private:
  using Kind = Block::Kind;
  enum class Continues { Yes, No, LineTaken };

  const Lines& lines_;
  const LineNumbers& numbers_;
  const BlockOptions& options_;
  WorkBudget& work_;
  BlockTree tree_;
  std::vector<Block*> open_;
  std::size_t matched_ = 1;  // how many of `open_` the current line continues
  std::size_t line_ = 0;
  // A `$$` that starts a formula is only known to once its end is found.
  // Until then this is how to go back: where the line stood before it, the
  // paragraph it interrupted, and, after going back, the line up to which no
  // formula ends.
  struct FormulaStart {
    std::size_t line = 0;
    Cursor cursor{std::string_view()};
    Block* paragraph = nullptr;
  } formula_start_;
  std::size_t no_formula_before_ = 0;

  Block& tip() { return *open_.back(); }
  Block& container() { return *open_[matched_ - 1]; }

  void report(const std::string& message, SourceLine where) const {
    if (options_.report) options_.report(message, where);
  }

  // ---- the tree ----

  static bool holdsBlocks(Kind kind) {
    switch (kind) {
      case Kind::Document:
      case Kind::Quote:
      case Kind::Item:
      case Kind::Container:
      case Kind::Tab:
      case Kind::Details:
      case Kind::Footnote:
      case Kind::Definition: return true;
      default: return false;
    }
  }

  static bool canHold(Kind parent, Kind child) {
    if (child == Kind::Item) return parent == Kind::List;
    if (child == Kind::Term || child == Kind::Definition) return parent == Kind::DefinitionList;
    return holdsBlocks(parent);
  }

  // Closes the open blocks this line does not continue.
  void closeUnmatched() {
    while (open_.size() > matched_) finalize();
  }

  // Opens a block under the innermost one that can hold it.
  Block& add(Kind kind) {
    closeUnmatched();
    while (!canHold(tip().kind, kind)) finalize();
    Block& parent = tip();
    Block& block = tree_.storage.emplace_back(kind);
    block.parent = &parent;
    block.where = numbers_[line_];
    block.first_line = block.last_line = line_;
    parent.children.push_back(&block);
    open_.push_back(&block);
    matched_ = open_.size();
    return block;
  }

  void appendLine(Block& block, std::string_view text) {
    if (!block.numbers.empty()) block.text += '\n';
    block.text += text;
    block.numbers.push_back(numbers_[line_]);
    block.last_line = line_;
  }

  // How many levels of nesting are open: what a list or a definition list
  // adds by itself does not count, its items do.
  std::size_t depth() const {
    return static_cast<std::size_t>(std::count_if(open_.begin() + 1, open_.begin() + static_cast<std::ptrdiff_t>(matched_), [](const Block* block) {
      return holdsBlocks(block->kind) && block->kind != Kind::Tab;
    }));
  }

  // Takes the link definitions at the start of a paragraph out of it.
  void takeDefinitions(Block& paragraph) {
    std::size_t taken = 0;
    while (true) {
      const auto parsed = linkDefinition(std::string_view(paragraph.text).substr(taken));
      if (!parsed) break;
      work_.spend(parsed->length);
      tree_.definitions.try_emplace(parsed->label, parsed->definition);
      taken += parsed->length;
    }
    if (taken == 0) return;
    const auto lines = static_cast<std::size_t>(std::count(paragraph.text.begin(), paragraph.text.begin() + static_cast<std::ptrdiff_t>(taken), '\n'));
    paragraph.numbers.erase(paragraph.numbers.begin(),
                            paragraph.numbers.begin() + static_cast<std::ptrdiff_t>(std::min(lines, paragraph.numbers.size())));
    paragraph.text.erase(0, taken);
    if (paragraph.text.empty()) paragraph.numbers.clear();
  }

  static bool gapBetweenChildren(const Block& block) {
    for (std::size_t index = 1; index < block.children.size(); ++index) {
      if (block.children[index]->first_line > block.children[index - 1]->last_line + 1) return true;
    }
    return false;
  }

  // Closes the innermost open block.
  void finalize() {
    Block& block = tip();
    open_.pop_back();
    matched_ = std::min(matched_, open_.size());
    if (!block.children.empty()) block.last_line = std::max(block.last_line, block.children.back()->last_line);
    switch (block.kind) {
      case Kind::Paragraph: takeDefinitions(block); break;
      case Kind::Code:
        if (!block.fenced) dropBlankEnd(block);
        else if (!block.closed) report("the code block that starts here is never closed, so everything after it is code", block.where);
        break;
      case Kind::Container:
        if (!block.closed) report("the '" + block.name + "' container that starts here is never closed (:::)", block.where);
        break;
      case Kind::Literal: dropBlankEnd(block); break;
      case Kind::Html:
        if (!block.closed && block.html != HtmlBlock::Tag) {
          report(block.html == HtmlBlock::Comment
                     ? "the HTML comment that starts here is never closed (-->), so nothing after it is shown"
                     : "the HTML block that starts here is never closed, so everything after it is shown as its text",
                 block.where);
        }
        break;
      case Kind::Quote:
        if (!block.name.empty() && block.children.empty()) {
          // A marker with nothing below it is an ordinary quote of that text.
          Block& text = tree_.storage.emplace_back(Kind::Paragraph);
          text.parent = &block;
          text.where = block.where;
          text.first_line = text.last_line = block.first_line;
          text.text = block.source;
          text.numbers.push_back(block.where);
          block.children.push_back(&text);
          block.name.clear();
        }
        break;
      case Kind::Details:
        if (!block.closed) unwrapDetails(block);
        break;
      case Kind::List:
        for (std::size_t index = 0; index < block.children.size() && !block.loose; ++index) {
          block.loose = gapBetweenChildren(*block.children[index]);
        }
        block.loose = block.loose || gapBetweenChildren(block);
        break;
      case Kind::Definition: block.loose = block.loose || gapBetweenChildren(block); break;
      default: break;
    }
  }

  // Blank lines at the end of code are the space after it, not part of it.
  static void dropBlankEnd(Block& block) {
    while (block.numbers.size() > 1) {
      const auto newline = block.text.rfind('\n');
      if (newline == std::string::npos || !trim(std::string_view(block.text).substr(newline + 1)).empty()) break;
      block.text.erase(newline);
      block.numbers.pop_back();
      --block.last_line;
    }
  }

  // A <details> without its closing line is text, and what followed it is no
  // longer inside anything.
  void unwrapDetails(Block& details) {
    report("the <details> that starts here has no </details> on a line of its own, so it is shown as text", details.where);
    Block& parent = *details.parent;
    parent.children.pop_back();
    Block& text = tree_.storage.emplace_back(Kind::Paragraph);
    text.parent = &parent;
    text.where = details.where;
    text.first_line = text.last_line = details.first_line;
    text.text = details.source;
    text.numbers.push_back(details.where);
    if (details.has_title) {
      if (!details.title_source.empty()) {
        text.text += "\n" + details.title_source;
        text.numbers.push_back(details.title_where);
      }
      text.last_line = details.title_line;
    }
    parent.children.push_back(&text);
    std::size_t from = 0;
    if (!details.children.empty()) {
      Block& first = *details.children.front();
      if (first.kind == Kind::Paragraph && !first.text.empty() && first.first_line == text.last_line + 1) {
        text.text += "\n" + first.text;
        text.numbers.insert(text.numbers.end(), first.numbers.begin(), first.numbers.end());
        text.last_line = first.last_line;
        from = 1;
      }
    }
    for (; from < details.children.size(); ++from) {
      details.children[from]->parent = &parent;
      parent.children.push_back(details.children[from]);
    }
  }

  // ---- a line ----

  void readLine() {
    Cursor cursor(lines_[line_]);
    work_.spend(lines_[line_].size() + open_.size() + 1);
    matched_ = 1;
    while (matched_ < open_.size()) {
      const auto continues = continueBlock(*open_[matched_], cursor);
      if (continues == Continues::LineTaken) return;
      if (continues == Continues::No) break;
      ++matched_;
    }
    if (matched_ < open_.size() && abandonFormula()) return;
    startBlocks(cursor, false);
  }

  // Whether the line goes on with an open block, whose prefix it then loses.
  Continues continueBlock(Block& block, Cursor& cursor) {
    const auto yes = [](bool continues) { return continues ? Continues::Yes : Continues::No; };
    switch (block.kind) {
      case Kind::Quote:
        if (cursor.indent() > 3 || !cursor.rest().starts_with('>')) return Continues::No;
        quotePrefix(cursor);
        block.last_line = line_;
        return Continues::Yes;
      case Kind::Item:
        if (cursor.blank()) {
          cursor.skipIndent();
          return yes(!block.children.empty());
        }
        if (cursor.indent() < block.indent + block.padding) return Continues::No;
        cursor.skipColumns(block.indent + block.padding);
        return Continues::Yes;
      case Kind::Footnote:
        if (!cursor.blank() && cursor.indent() < 4) return Continues::No;
        cursor.skipColumns(4);
        return Continues::Yes;
      case Kind::Definition:
        if (!cursor.blank() && cursor.indent() < 2) return Continues::No;
        cursor.skipColumns(std::min<std::size_t>(cursor.indent(), 4));
        return Continues::Yes;
      case Kind::Paragraph:
      case Kind::Table: return yes(!cursor.blank());
      case Kind::Formula: return yes(!cursor.blank());
      case Kind::Code:
        if (block.fenced) {
          if (cursor.indent() <= 3 && fenceCloses(block.fence, cursor.rest())) {
            block.last_line = line_;
            block.closed = true;
            finalize();
            return Continues::LineTaken;
          }
          cursor.skipColumns(std::min(cursor.indent(), block.indent));
          return Continues::Yes;
        }
        if (!cursor.blank() && cursor.indent() < 4) return Continues::No;
        cursor.skipColumns(4);
        return Continues::Yes;
      case Kind::Html:
        // HTML that is shown as text must not swallow the lines of a
        // disclosure around or below it.
        if (block.html != HtmlBlock::Tag) return Continues::Yes;
        return yes(!cursor.blank() && (cursor.indent() > 3 || !(detailsOpener(cursor.rest()) || detailsCloser(cursor.rest()))));
      case Kind::Heading:
      case Kind::Rule:
      case Kind::Snippet:
      case Kind::Term: return Continues::No;
      default: return Continues::Yes;
    }
  }

  static void quotePrefix(Cursor& cursor) {
    cursor.skipIndent();
    cursor.skipBytes(1);
    if (cursor.atBlank()) cursor.skipColumns(1);
  }

  // Opens the blocks the rest of the line starts and hands over its text.
  // `opened`: a container was already opened on this line.
  void startBlocks(Cursor& cursor, bool opened) {
    while (true) {
      const Kind kind = container().kind;
      if (matched_ == open_.size() && (kind == Kind::Code || kind == Kind::Html || kind == Kind::Formula || kind == Kind::Literal)) break;
      if (cursor.blank()) break;
      if (!holdsBlocks(kind) && kind != Kind::Paragraph && kind != Kind::Table && kind != Kind::List && kind != Kind::DefinitionList) break;
      if (depth() >= options_.maximum_depth) {
        add(Kind::Literal);
        break;
      }
      if (cursor.indent() >= 4) {
        if (tip().kind != Kind::Paragraph) {
          cursor.skipColumns(4);
          add(Kind::Code);
        }
        break;
      }
      const auto started = startBlock(cursor, opened);
      if (started == Started::Line) return;
      if (started == Started::Nothing) break;
      opened = true;
    }
    addText(cursor);
  }

  enum class Started {
    Nothing,    // the rest of the line is text
    Container,  // a container, and the line goes on inside it
    Line,       // a block that took the whole line
  };

  Started startBlock(Cursor& cursor, bool opened) {
    const auto rest = cursor.rest();
    const bool in_paragraph = container().kind == Kind::Paragraph;
    if (rest.front() == '>') {
      Block& quote = add(Kind::Quote);
      quotePrefix(cursor);
      const auto* alert = cursor.indent() <= 3 ? alertKind(cursor.rest()) : nullptr;
      if (alert == nullptr) return Started::Container;
      quote.name = std::string(alert->kind);
      quote.source = std::string(trim(cursor.rest()));
      return Started::Line;
    }
    if (const auto level = headingLevel(rest)) {
      Block& heading = add(Kind::Heading);
      heading.level = level;
      appendLine(heading, headingText(rest, level));
      return Started::Line;
    }
    if (auto fence = fenceStart(rest)) {
      Block& code = add(Kind::Code);
      code.fenced = true;
      code.indent = cursor.indent();
      code.name = unescape(fence->info);
      code.fence = std::move(*fence);
      return Started::Line;
    }
    if (rest.starts_with(":::")) {
      if (const auto line = containerLine(rest)) {
        if (!line->kind.empty()) {
          Block& block = add(Kind::Container);
          block.name = line->kind;
          block.title = line->title;
          block.level = line->colons;
          block.open = line->open;
          return Started::Line;
        }
        if (!opened && closeContainer(line->colons)) return Started::Line;
      } else if (!in_paragraph) {
        report(quoted(trim(rest)) + " does not start a container, so it is shown as text (the kinds are info, note, tip, "
                                    "important, warning, caution, danger, details, code-group and tabs)",
               numbers_[line_]);
      }
    }
    if (rest.starts_with("==") && !opened) {
      if (const auto label = tabLabel(rest); label && startTab(*label)) return Started::Line;
    }
    if (options_.snippets && snippetLine(rest)) {
      appendLine(add(Kind::Snippet), trim(rest.substr(4)));
      return Started::Line;
    }
    if (rest.starts_with("$$")) {
      if (startFormula(cursor)) return Started::Line;
    }
    if (rest.front() == '<') {
      if (const auto started = startHtml(rest, opened); started != Started::Nothing) return started;
    }
    if (in_paragraph && startTable(rest)) return Started::Line;
    if (in_paragraph) {
      if (const auto level = setextLevel(rest)) {
        takeDefinitions(container());
        if (!container().text.empty()) {
          Block& heading = container();
          heading.kind = Kind::Heading;
          heading.level = level;
          heading.last_line = line_;
          return Started::Line;
        }
      }
    }
    if (thematicBreak(rest)) {
      add(Kind::Rule);
      return Started::Line;
    }
    if (rest.starts_with("[^")) {
      std::size_t content = 0;
      if (const auto label = footnoteDefinition(rest, content)) {
        startFootnote(*label);
        cursor.skipIndent();
        cursor.skipBytes(content);
        cursor.skipIndent();
        return cursor.blank() ? Started::Line : Started::Container;
      }
    }
    if (startItem(cursor, in_paragraph)) return Started::Container;
    if (rest.front() == ':' && definitionMarker(rest) && startDefinition()) {
      cursor.skipIndent();
      cursor.skipBytes(1);
      cursor.skipColumns(1);
      return Started::Container;
    }
    return Started::Nothing;
  }

  // What is left of a line after its containers: text for the open leaf, or
  // the start of a paragraph.
  void addText(const Cursor& cursor) {
    if (open_.size() > matched_ && !cursor.blank() && tip().kind == Kind::Paragraph) {
      appendLine(tip(), cursor.rest());  // a paragraph goes on without its containers' prefixes
      matched_ = open_.size();
      return;
    }
    closeUnmatched();
    Block& block = tip();
    switch (block.kind) {
      case Kind::Paragraph: appendLine(block, cursor.rest()); return;
      case Kind::Table: addRow(block, cursor.rest()); return;
      case Kind::Code:
      case Kind::Literal: appendLine(block, cursor.remainder()); return;
      case Kind::Html:
        appendLine(block, cursor.remainder());
        if (htmlBlockEnds(block.html, cursor.rest())) {
          block.closed = true;
          finalize();
        }
        return;
      case Kind::Formula: {
        const auto line = trim(cursor.rest());
        if (!line.ends_with("$$")) return appendLine(block, cursor.remainder());
        appendLine(block, line.substr(0, line.size() - 2));
        block.closed = true;
        finalize();
        return;
      }
      default: break;
    }
    if (!cursor.blank()) appendLine(add(Kind::Paragraph), cursor.rest());
  }

  // ---- lists ----

  bool startItem(Cursor& cursor, bool in_paragraph) {
    const auto marker = listMarker(cursor.rest());
    if (!marker) return false;
    const bool empty = trim(cursor.rest().substr(marker->length)).empty();
    // Only an item with text, and a list that starts with 1, may interrupt a
    // paragraph: a line of it can well begin with "1986. " or a lone dash.
    if (in_paragraph && (empty || (marker->ordered && marker->start != "1"))) return false;
    closeUnmatched();
    if (tip().kind != Kind::List || tip().ordered != marker->ordered || tip().marker != marker->marker) {
      Block& list = add(Kind::List);
      list.ordered = marker->ordered;
      list.marker = marker->marker;
      list.start = marker->start;
    }
    Block& item = add(Kind::Item);
    item.indent = cursor.indent();
    cursor.skipIndent();
    cursor.skipBytes(marker->length);
    // Up to four columns of white space belong to the marker; with more, the
    // item starts with indented code.
    const std::size_t spaces = empty ? 0 : cursor.indent();
    const std::size_t taken = spaces >= 1 && spaces <= 4 ? spaces : 1;
    item.padding = marker->length + taken;
    cursor.skipColumns(taken);
    return true;
  }

  // ---- extensions ----

  // Closes the innermost `:::` container this line is in, if the marker is
  // long enough; a line inside a quote does not reach the ones around it.
  bool closeContainer(std::size_t colons) {
    for (std::size_t index = matched_; index-- > 1;) {
      const Block& block = *open_[index];
      if (block.kind == Kind::Quote || block.kind == Kind::Footnote) return false;
      if (block.kind != Kind::Container) continue;
      if (colons < block.level) return false;
      closeThrough(index);
      return true;
    }
    return false;
  }

  void closeThrough(std::size_t index) {
    open_[index]->last_line = line_;
    open_[index]->closed = true;
    while (open_.size() > index) finalize();
  }

  bool startTab(std::string_view label) {
    // At the tab set's own level: past the text or list the line ends, not
    // inside an item or a quote.
    std::size_t index = matched_;
    while (index > 1 && !holdsBlocks(open_[index - 1]->kind)) --index;
    if (open_[index - 1]->kind == Kind::Tab) --index;
    const Block& tabs = *open_[index - 1];
    if (tabs.kind != Kind::Container || tabs.name != "tabs") return false;
    matched_ = index;
    Block& tab = add(Kind::Tab);
    tab.title = std::string(label);
    tab.title_where = numbers_[line_];
    return true;
  }

  // A line starting with `$$`: a display formula if it ends on the same line
  // or a later one before a blank line. One that never ends is text.
  bool startFormula(const Cursor& cursor) {
    const auto first = trim(cursor.rest());
    const auto rest = first.substr(2);
    if (const auto closing = rest.find("$$"); closing != std::string_view::npos) {
      // A line holding more than one formula, or text after one, is a
      // paragraph with inline math.
      if (closing + 2 != rest.size() || trim(rest.substr(0, closing)).empty()) return false;
      Block& formula = add(Kind::Formula);
      appendLine(formula, rest.substr(0, closing));
      formula.closed = true;
      finalize();
      return true;
    }
    if (line_ < no_formula_before_) return false;
    formula_start_.line = line_;
    formula_start_.cursor = cursor;
    formula_start_.paragraph = container().kind == Kind::Paragraph ? &container() : nullptr;
    appendLine(add(Kind::Formula), rest);
    return true;
  }

  // Goes back to a `$$` whose formula did not end before the current line,
  // and reads its lines again as what else they are. Each line is read again
  // at most once: up to here, no other formula can end either.
  bool abandonFormula() {
    if (tip().kind != Kind::Formula) return false;
    no_formula_before_ = line_;
    open_.pop_back();
    tip().children.pop_back();
    if (formula_start_.paragraph != nullptr) open_.push_back(formula_start_.paragraph);
    matched_ = open_.size();
    line_ = formula_start_.line;
    Cursor cursor = formula_start_.cursor;
    work_.spend(lines_[line_].size() + 1);
    startBlocks(cursor, true);
    return true;
  }

  Started startHtml(std::string_view rest, bool opened) {
    Block& parent = container();
    if (parent.kind == Kind::Details && parent.children.empty() && !parent.has_title && matched_ == open_.size()) {
      if (const auto summary = summaryLine(rest)) {
        parent.has_title = true;
        parent.title = std::string(*summary);
        parent.title_source = std::string(trim(rest));
        parent.title_where = numbers_[line_];
        parent.title_line = line_;
        return Started::Line;
      }
    }
    if (const auto open = detailsOpener(rest)) {
      Block& details = add(Kind::Details);
      details.open = open->open;
      details.source = std::string(trim(rest));
      if (open->summary) {
        details.has_title = true;
        details.title = std::string(*open->summary);
        details.title_where = numbers_[line_];
        details.title_line = line_;
      }
      return Started::Line;
    }
    if (detailsCloser(rest) && !opened) {
      for (std::size_t index = matched_; index-- > 1;) {
        if (open_[index]->kind == Kind::Quote || open_[index]->kind == Kind::Footnote) break;
        if (open_[index]->kind != Kind::Details) continue;
        closeThrough(index);
        return Started::Line;
      }
    }
    const auto kind = htmlBlockStart(rest, tip().kind == Kind::Paragraph);
    if (!kind) return Started::Nothing;
    add(Kind::Html).html = *kind;
    return Started::Container;
  }

  bool startTable(std::string_view rest) {
    auto alignment = tableAlignment(rest);
    if (alignment.empty()) return false;
    Block& paragraph = container();
    const auto newline = paragraph.text.rfind('\n');
    const auto line = std::string_view(paragraph.text).substr(newline == std::string::npos ? 0 : newline + 1);
    if (line.find('|') == std::string_view::npos) return false;
    TableRow header{tableCells(line), paragraph.numbers.back()};
    work_.spend(line.size());
    if (header.cells.size() != alignment.size()) {
      report("the line below this table header has " + std::to_string(alignment.size()) + " cells but the header has " +
                 std::to_string(header.cells.size()) + ", so it is not shown as a table (write \\| for a | inside a cell)",
             header.where);
      return false;
    }
    if (newline == std::string::npos) {
      open_.pop_back();
      tip().children.pop_back();
      matched_ = open_.size();
    } else {
      paragraph.text.erase(newline);
      paragraph.numbers.pop_back();
      --paragraph.last_line;
    }
    Block& table = add(Kind::Table);
    table.first_line = line_ - 1;
    table.where = header.where;
    table.header = std::move(header);
    table.alignment = std::move(alignment);
    return true;
  }

  void addRow(Block& table, std::string_view line) {
    TableRow row{tableCells(line), numbers_[line_]};
    table.last_line = line_;
    const auto extra = std::find_if(row.cells.begin() + static_cast<std::ptrdiff_t>(std::min(row.cells.size(), table.alignment.size())),
                                    row.cells.end(), [](const std::string& cell) { return !cell.empty(); });
    if (extra != row.cells.end()) {
      report("a table row has " + std::to_string(row.cells.size()) + " cells but the header has " +
                 std::to_string(table.alignment.size()) + ", so the rest is not shown (write \\| for a | inside a cell)",
             row.where);
    }
    row.cells.resize(std::min(row.cells.size(), table.alignment.size()));
    table.rows.push_back(std::move(row));
  }

  void startFootnote(std::string_view label) {
    Block& note = add(Kind::Footnote);
    note.name = footnoteKey(label);
    if (!tree_.footnotes.try_emplace(note.name, &note).second) {
      report("the footnote [^" + std::string(label) + "] is defined more than once; only the first definition is used", note.where);
    }
  }

  // A `: ` line: a definition of the lines above it, which then are terms,
  // or one more definition of the same terms.
  bool startDefinition() {
    if (container().kind == Kind::DefinitionList) {
      closeUnmatched();
      const Block& before = *container().children.back();
      const bool loose = before.loose || line_ > before.last_line + 1;
      add(Kind::Definition).loose = loose;
      return true;
    }
    Block* terms = nullptr;
    bool loose = false;
    if (container().kind == Kind::Paragraph) {
      takeDefinitions(container());
      terms = &container();
    } else if (holdsBlocks(container().kind) && !container().children.empty() && matched_ == open_.size()) {
      // One blank line may stand between the terms and a loose definition.
      Block* last = container().children.back();
      if (last->kind == Kind::Paragraph && last->last_line + 2 == line_) terms = last;
      loose = true;
    }
    if (terms == nullptr || terms->text.empty() || definitionMarker(terms->text)) return false;
    if (&tip() == terms) open_.pop_back();
    matched_ = open_.size();
    tip().children.pop_back();
    if (!tip().children.empty() && tip().children.back()->kind == Kind::DefinitionList) {
      open_.push_back(tip().children.back());  // consecutive groups form one list
      matched_ = open_.size();
    } else {
      add(Kind::DefinitionList).first_line = terms->first_line;
    }
    std::size_t start = 0;
    for (std::size_t index = 0; index < terms->numbers.size(); ++index) {
      const auto newline = terms->text.find('\n', start);
      Block& term = add(Kind::Term);
      term.where = terms->numbers[index];
      term.first_line = term.last_line = terms->first_line + index;
      term.numbers.push_back(term.where);
      term.text = std::string(trim(std::string_view(terms->text).substr(start, newline == std::string::npos ? newline : newline - start)));
      finalize();
      matched_ = open_.size();
      start = newline + 1;
      if (newline == std::string::npos) break;
    }
    add(Kind::Definition).loose = loose;
    return true;
  }
};

// Whether a line of text would start a block of its own.
bool startsBlock(std::string_view line) {
  std::size_t content = 0;
  return line.starts_with('>') || headingLevel(line) != 0 || thematicBreak(line) || fenceStart(line).has_value() ||
         listMarker(line).has_value() || containerLine(line).has_value() || line.starts_with("$$") ||
         detailsOpener(line).has_value() || detailsCloser(line) || footnoteDefinition(line, content).has_value();
}

}  // namespace

std::optional<TaskMarker> taskMarker(std::string_view text) {
  if (text.size() < 5 || text[0] != '[' || text[2] != ']' || (text[3] != ' ' && text[3] != '\t')) return std::nullopt;
  if (text[1] != ' ' && text[1] != 'x' && text[1] != 'X') return std::nullopt;
  const auto line = text.substr(0, text.find('\n'));
  const auto rest = trim(line.substr(4));
  if (rest.empty() || startsBlock(rest)) return std::nullopt;
  return TaskMarker{text[1] != ' ', static_cast<std::size_t>(rest.data() - text.data())};
}

BlockTree parseBlocks(const Lines& lines, const LineNumbers& numbers, const BlockOptions& options, WorkBudget& work) {
  return BlockParser(lines, numbers, options, work).parse();
}

}  // namespace ckgit::markdown
