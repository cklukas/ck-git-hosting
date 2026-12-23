// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

// The two parsers behind renderMarkdown, following CommonMark's own two
// phases. markdown_blocks.cpp reads the lines into a tree of blocks (a stack
// of open containers, one line at a time); markdown_inlines.cpp reads the
// text of one block into a tree of inline elements (a stack of brackets and
// a stack of emphasis delimiters). Neither writes HTML or resolves a link:
// markdown.cpp walks the trees and does both. Every loop here is bounded by
// the length of its input times a small constant, so ordinary text never
// comes near the work budget, which only guards against a mistake.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ckgit::markdown {

// Where one line of the text being rendered came from: its 1-based line in
// the document and, for a line spliced in by `<!--@include:-->`, the include
// it belongs to (0 is the document itself). An included line carries the line
// of its directive, so a finding inside a part still points at a line of the
// page.
struct SourceLine {
  std::size_t line = 0;
  std::size_t origin = 0;
};

using Lines = std::vector<std::string>;
using LineNumbers = std::vector<SourceLine>;

// How much work one document may cause, over all phases.
class WorkBudget {
 public:
  explicit WorkBudget(std::size_t units) : left_(units) {}
  void add(std::size_t units) { left_ += units; }
  void spend(std::size_t units) {
    if (units > left_) throw std::length_error("Markdown parsing work limit exceeded");
    left_ -= units;
  }

 private:
  std::size_t left_;
};

// ---- characters and lines ----------------------------------------------------

std::string_view trim(std::string_view value);       // spaces and tabs
std::string_view trimLeft(std::string_view value);
std::size_t indentation(std::string_view line);      // in columns, a tab stops at every fourth
bool punctuation(unsigned char byte);                // ASCII punctuation, what a backslash escapes
bool alphanumeric(unsigned char byte);               // ASCII letters and digits
// Backslash escapes and character references replaced by what they stand for.
std::string unescape(std::string_view value);
// `text` in quotes as a message shows it: on one line and not too long.
std::string quoted(std::string_view text);

struct Fence {
  char marker = '`';
  std::size_t length = 3;
  std::string info;
};
std::optional<Fence> fenceStart(std::string_view line);
// The line that closes `fence`: its marker, at least as long, and nothing else.
bool fenceCloses(const Fence& fence, std::string_view line);

// A task-list marker at the start of a list item's text: `[ ]`, `[x]` or
// `[X]`, white space, then text that is not the start of another block. The
// answer's `length` is where that text starts.
struct TaskMarker {
  bool checked = false;
  std::size_t length = 0;
};
std::optional<TaskMarker> taskMarker(std::string_view text);

// ---- blocks --------------------------------------------------------------------

enum class HtmlBlock {
  Raw,          // <script>, <pre>, <style>, <textarea>: to the closing tag
  Comment,      // <!-- to -->
  Instruction,  // <? to ?>
  Declaration,  // <!X to >
  Cdata,        // <![CDATA[ to ]]>
  Tag,          // a tag at the start of a line: to the next blank line
};

struct TableRow {
  std::vector<std::string> cells;
  SourceLine where;
};

struct Block {
  enum class Kind {
    Document,
    Quote,           // `alert` names its kind when it opened with [!NOTE] and the like
    List,
    Item,
    Container,       // ::: kind title
    Tab,             // == Label inside ::: tabs
    Details,         // <details> ... </details>
    Footnote,        // [^label]: ...
    DefinitionList,
    Term,
    Definition,
    Paragraph,
    Heading,
    Code,
    Html,
    Formula,         // $$ ... $$
    Table,
    Rule,
    Snippet,         // <<< path
    Literal,         // nested too deeply: the lines as written
  };

  explicit Block(Kind block_kind) : kind(block_kind) {}

  Kind kind;
  Block* parent = nullptr;
  std::vector<Block*> children;
  // A leaf's text, its lines joined by newlines, and where each one is from.
  std::string text;
  LineNumbers numbers;
  SourceLine where;
  // First and last line, as indices into the document's lines: what decides
  // whether a blank line separates two blocks, and so whether a list is loose.
  std::size_t first_line = 0;
  std::size_t last_line = 0;

  std::size_t level = 0;        // Heading: 1 to 6; Container: its colons
  std::string name;             // Quote: alert kind; Container: kind; Footnote: key; Code: info string
  std::string title;            // Container, Tab, Details: the title or summary, not yet parsed
  SourceLine title_where;
  bool has_title = false;       // Details: a <summary> line was read
  // Details and alerts turn back into text when the rest of them is missing:
  // their opening line and summary line as written.
  std::string source;
  std::string title_source;
  std::size_t title_line = 0;
  bool open = false;            // Container details and <details>: starts open
  bool closed = false;          // the construct's closing line was seen
  bool loose = false;           // List, Definition: its paragraphs are <p>
  // Code
  bool fenced = false;
  Fence fence;
  std::size_t indent = 0;       // Code: the fence's indentation; Item: the marker's
  // List and Item
  bool ordered = false;
  char marker = '-';            // the bullet, or the byte after the number
  std::string start;            // the first number, without leading zeros
  std::size_t padding = 0;      // Item: from the marker to its content
  HtmlBlock html = HtmlBlock::Tag;
  TableRow header;
  std::vector<std::string> alignment;
  std::vector<TableRow> rows;
};

// `[label]: destination "title"`, decoded.
struct LinkDefinition {
  std::string destination;
  std::string title;
};

struct BlockTree {
  std::deque<Block> storage;
  Block* document = nullptr;
  std::map<std::string, LinkDefinition> definitions;  // by normalised label; the first one wins
  std::map<std::string, const Block*> footnotes;      // by key; the first one wins
};

using ProblemReport = std::function<void(const std::string& message, SourceLine where)>;

struct BlockOptions {
  bool snippets = false;  // `<<< path` is a construct, not text
  std::size_t maximum_depth = 8;
  ProblemReport report;
};

BlockTree parseBlocks(const Lines& lines, const LineNumbers& numbers, const BlockOptions& options, WorkBudget& work);

// ---- inline elements -----------------------------------------------------------

struct InlineNode {
  enum class Kind : std::uint8_t {
    Text,       // `value` or the source range, shown as text
    Verbatim,   // the source range, shown as text and never linked (a tag that is not allowed)
    SoftBreak,
    HardBreak,
    Code,       // `value`
    Formula,    // the source range is the TeX; `flag`: a display
    Tag,        // an allowed tag: `value` is its name; `flag`: a closing tag
    Emphasis,
    Strong,
    Strike,
    Link,       // `link`; the children are its label
    Image,      // `link`; the children are its alternative text
    Autolink,   // `value` is what it shows and links; `flag`: an e-mail address
    Footnote,   // `value` is the key
  };
  Kind kind = Kind::Text;
  bool flag = false;
  char delimiter = 0;              // Emphasis and the like: the marker it was written with
  bool angle = false;              // Autolink: written in angle brackets
  std::uint32_t begin = 0;         // the source range of the whole element
  std::uint32_t end = 0;
  std::uint32_t first = 0;         // children; 0 is "none", as node 0 is the root
  std::uint32_t last = 0;
  std::uint32_t next = 0;
  std::uint32_t previous = 0;
  std::uint32_t value = 0;         // index into InlineTree::values, 0 for none
  std::uint32_t link = 0;          // index into InlineTree::links
};

struct InlineLink {
  std::string destination;  // decoded, not yet checked
  std::string title;
  bool has_title = false;
  // An image's attributes, from `{width=... height=... caption="..."}` or an
  // <img> tag. Sizes are pixels ("300") or a percentage ("50%").
  std::string width;
  std::string height;
  std::string caption;
  bool has_caption = false;
  std::string alternative;           // an <img> tag's alt text
  bool tag = false;                  // written as an <img> tag
  std::uint32_t attributes = 0;      // where the braces start, 0 for none
  std::string problem;               // why braces after the image are not attributes
};

struct InlineTree {
  std::string_view source;
  std::vector<InlineNode> nodes;       // nodes[0] is the root
  std::vector<std::string> values;     // values[0] is unused
  std::vector<InlineLink> links;

  std::string_view range(const InlineNode& node) const { return source.substr(node.begin, node.end - node.begin); }
  std::string_view text(const InlineNode& node) const {
    return node.value != 0 ? std::string_view(values[node.value]) : range(node);
  }
};

struct InlineOptions {
  // What `[label]` and `[^label]` may refer to; null for none.
  const std::map<std::string, LinkDefinition>* definitions = nullptr;
  const std::map<std::string, const Block*>* footnotes = nullptr;
  bool markdown = true;  // false inside an HTML block: only tags, comments and character references
};

// Parses `source`, which must outlive the tree.
InlineTree parseInlines(std::string_view source, const InlineOptions& options, WorkBudget& work);

// The text an element shows, without markup: an image's alternative text.
std::string plainText(const InlineTree& tree, const InlineNode& node);

// A link reference definition at the start of `text`: its normalised label,
// the definition, and how many bytes it takes, its line's newline included.
struct ParsedDefinition {
  std::string label;
  LinkDefinition definition;
  std::size_t length = 0;
};
std::optional<ParsedDefinition> linkDefinition(std::string_view text);

// The key a footnote label is found under: labels ignore case.
std::string footnoteKey(std::string_view label);

// Whether `line` starts with a complete tag followed by nothing but white
// space (CommonMark's seventh kind of HTML block).
bool completeTagLine(std::string_view line);

}  // namespace ckgit::markdown
