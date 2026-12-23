// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// The rules of CommonMark and of GitHub's extensions to it, one small case
// for each: what starts and ends a block, what emphasis and links bind to,
// and where this renderer decides differently on purpose.

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/html_entities.hpp"
#include "ckgit/markdown.hpp"
#include "ckgit/text.hpp"
#include "ckgit/unicode_text.hpp"
#include "ckgit/yaml_subset.hpp"

namespace {

using ckgit::LinkContext;
using ckgit::MarkdownHeading;
using ckgit::renderMarkdown;

void check(bool condition, std::string_view message) {
  if (!condition) throw std::runtime_error("Markdown syntax: " + std::string(message));
}

bool contains(std::string_view value, std::string_view part) { return value.find(part) != std::string_view::npos; }

// Renders with every link target kept as written and the problems collected
// as "line: message".
struct Page {
  std::string html;
  std::vector<std::string> reports;
  std::vector<MarkdownHeading> outline;

  bool reported(std::string_view part) const {
    for (const auto& message : reports) {
      if (contains(message, part)) return true;
    }
    return false;
  }
};

Page page(std::string_view source) {
  Page result;
  LinkContext context;
  context.resolver = [](std::string_view target, bool, std::size_t) { return std::optional<std::string>(target); };
  context.reporter = [&](const std::string& message, std::size_t line) {
    result.reports.push_back(std::to_string(line) + ": " + message);
  };
  result.html = renderMarkdown(source, context, &result.outline);
  return result;
}

struct Case {
  std::string_view source;
  std::string_view html;
};

void checkAll(std::string_view subject, const std::vector<Case>& cases) {
  for (const auto& [source, html] : cases) {
    const auto actual = page(source);
    check(actual.html == html, std::string(subject) + "\n--- source\n" + std::string(source) + "\n--- expected\n" + std::string(html) +
                                   "\n--- actual\n" + actual.html);
  }
}

void testParagraphsAndHeadings() {
  checkAll("paragraphs", {
      {"one\ntwo\n\nthree\n", "<p>one\ntwo</p>\n<p>three</p>\n"},
      {"   one\n         two\n", "<p>one\ntwo</p>\n"},
      {"one\r\ntwo\rthree\n", "<p>one\ntwo\nthree</p>\n"},
      {"a  \nb\\\nc \nd\n", "<p>a<br>\nb<br>\nc\nd</p>\n"},
      {"a\\\n\nb  \n", "<p>a\\</p>\n<p>b</p>\n"},
  });
  checkAll("headings", {
      {"# a #\n## b ##   \n### c \\#\n#d\n####### e\n",
       "<h1 id=\"a\">a</h1>\n<h2 id=\"b\">b</h2>\n<h3 id=\"c\">c #</h3>\n<p>#d\n####### e</p>\n"},
      {"text\n# a\ntext\n", "<p>text</p>\n<h1 id=\"a\">a</h1>\n<p>text</p>\n"},
      {"One\n===\n\nTwo *b*\n---\n", "<h1 id=\"one\">One</h1>\n<h2 id=\"two-b\">Two <em>b</em></h2>\n"},
      {"Two\nlines\n=\n", "<h1 id=\"two-lines\">Two\nlines</h1>\n"},
      {"> quote\n---\n", "<blockquote>\n<p>quote</p>\n</blockquote>\n<hr>\n"},
      {"- item\n---\n", "<ul>\n<li>item\n</li>\n</ul>\n<hr>\n"},
      {"a\n= =\n", "<p>a\n= =</p>\n"},
      {"\n===\n", "<p>===</p>\n"},
  });
  const auto outlined = page("Setext\n======\n\n> Quoted\n> ---\n\nSecond part\n---\n\n# Third\n");
  check(outlined.outline.size() == 3 && outlined.outline[0].level == 1 && outlined.outline[0].id == "setext" &&
            outlined.outline[1].level == 2 && outlined.outline[1].text == "Second part" && outlined.outline[2].id == "third",
        "underlined headings are in the outline like the others");
  checkAll("thematic breaks", {
      {"***\n---\n_ _ _\n", "<hr>\n<hr>\n<hr>\n"},
      {"--\n**\n*-*\n", "<p>--\n**\n<em>-</em></p>\n"},
      {"- a\n* * *\n- b\n", "<ul>\n<li>a\n</li>\n</ul>\n<hr>\n<ul>\n<li>b\n</li>\n</ul>\n"},
      {"- a\n- * * *\n", "<ul>\n<li>a\n</li>\n<li><hr>\n</li>\n</ul>\n"},
      {"text\n***\n", "<p>text</p>\n<hr>\n"},
  });
}

void testCode() {
  checkAll("indented code", {
      {"    a\n\n      b\n\n\nc\n", "<pre><code>a\n\n  b\n</code></pre>\n<p>c</p>\n"},
      {"text\n    not code\n", "<p>text\nnot code</p>\n"},
      {"\tcode\n", "<pre><code>code\n</code></pre>\n"},
      {"- a\n\n      code\n", "<ul>\n<li><p>a</p>\n<pre><code>code\n</code></pre>\n</li>\n</ul>\n"},
      {"-\t\tcode\n", "<ul>\n<li><pre><code>  code\n</code></pre>\n</li>\n</ul>\n"},
  });
  checkAll("fenced code", {
      {"```\n<\n >\n```\n", "<pre><code>&lt;\n &gt;\n</code></pre>\n"},
      {"~~~\n```\n~~~~\n", "<pre><code>```\n</code></pre>\n"},
      {"````\n```\n````\n", "<pre><code>```\n</code></pre>\n"},
      {"  ```\n  a\n    b\n c\n  ```\n", "<pre><code>a\n  b\nc\n</code></pre>\n"},
      {"text\n```\ncode\n```\ntext\n", "<p>text</p>\n<pre><code>code\n</code></pre>\n<p>text</p>\n"},
      {"> ```\n> a\nb\n", "<blockquote>\n<pre><code>a\n</code></pre>\n</blockquote>\n<p>b</p>\n"},
      {"``` a`b\n", "<p>``` a`b</p>\n"},
      {"```\n\n  \n```\n", "<pre><code>\n  \n</code></pre>\n"},
      {"```\n```\n", "<pre><code></code></pre>\n"},
  });
  checkAll("code spans", {
      {"`a` ``b ` c`` ` `` `\n", "<p><code>a</code> <code>b ` c</code> <code>``</code></p>\n"},
      {"` a` `  ` `\na  b\n`\n", "<p><code> a</code> <code>  </code> <code>a  b</code></p>\n"},
      {"`a ``b\n", "<p>`a ``b</p>\n"},
      {"*a `b* c`\n", "<p>*a <code>b* c</code></p>\n"},
      {"[a `](b)`\n", "<p>[a <code>](b)</code></p>\n"},
      {"`\\`\n", "<p><code>\\</code></p>\n"},
      {"`&amp;`\n", "<p><code>&amp;amp;</code></p>\n"},
  });
}

void testQuotesAndLists() {
  checkAll("block quotes", {
      {"> a\nb\n> c\n", "<blockquote>\n<p>a\nb\nc</p>\n</blockquote>\n"},
      {"> a\n\nb\n", "<blockquote>\n<p>a</p>\n</blockquote>\n<p>b</p>\n"},
      {"> a\n- b\n", "<blockquote>\n<p>a</p>\n</blockquote>\n<ul>\n<li>b\n</li>\n</ul>\n"},
      {"> a\n>\n> b\n\n> c\n",
       "<blockquote>\n<p>a</p>\n<p>b</p>\n</blockquote>\n<blockquote>\n<p>c</p>\n</blockquote>\n"},
      {"> > a\nb\n", "<blockquote>\n<blockquote>\n<p>a\nb</p>\n</blockquote>\n</blockquote>\n"},
      {">     code\n\n>    text\n",
       "<blockquote>\n<pre><code>code\n</code></pre>\n</blockquote>\n<blockquote>\n<p>text</p>\n</blockquote>\n"},
      {">\n", "<blockquote>\n</blockquote>\n"},
      {"> 1. > a\nb\n",
       "<blockquote>\n<ol>\n<li><blockquote>\n<p>a\nb</p>\n</blockquote>\n</li>\n</ol>\n</blockquote>\n"},
  });
  checkAll("lists", {
      {"- a\n- b\n", "<ul>\n<li>a\n</li>\n<li>b\n</li>\n</ul>\n"},
      {"- a\n\n- b\n", "<ul>\n<li><p>a</p>\n</li>\n<li><p>b</p>\n</li>\n</ul>\n"},
      {"- a\n- b\n\n  c\n", "<ul>\n<li><p>a</p>\n</li>\n<li><p>b</p>\n<p>c</p>\n</li>\n</ul>\n"},
      {"- a\n  - b\n\n    c\n- d\n",
       "<ul>\n<li>a\n<ul>\n<li><p>b</p>\n<p>c</p>\n</li>\n</ul>\n</li>\n<li>d\n</li>\n</ul>\n"},
      {"- a\n\n\n- b\n\ntext\n", "<ul>\n<li><p>a</p>\n</li>\n<li><p>b</p>\n</li>\n</ul>\n<p>text</p>\n"},
      {"- a\n+ b\n+ c\n", "<ul>\n<li>a\n</li>\n</ul>\n<ul>\n<li>b\n</li>\n<li>c\n</li>\n</ul>\n"},
      {"1. a\n1) b\n", "<ol>\n<li>a\n</li>\n</ol>\n<ol>\n<li>b\n</li>\n</ol>\n"},
      {"0. a\n1. b\n", "<ol start=\"0\">\n<li>a\n</li>\n<li>b\n</li>\n</ol>\n"},
      {"007. a\n", "<ol start=\"7\">\n<li>a\n</li>\n</ol>\n"},
      {"1234567890. a\n", "<p>1234567890. a</p>\n"},
      {"-a\n1.b\n", "<p>-a\n1.b</p>\n"},
      {"-\n- b\n-\n", "<ul>\n<li></li>\n<li>b\n</li>\n<li></li>\n</ul>\n"},
      {"-\n\n  a\n", "<ul>\n<li></li>\n</ul>\n<p>a</p>\n"},
      {"-\n  a\n", "<ul>\n<li>a\n</li>\n</ul>\n"},
      {"10) a\n\n    b\n", "<ol start=\"10\">\n<li><p>a</p>\n<p>b</p>\n</li>\n</ol>\n"},
      {"- a\nb\n", "<ul>\n<li>a\nb\n</li>\n</ul>\n"},
      {" - a\n  - b\n   - c\n", "<ul>\n<li>a\n</li>\n<li>b\n</li>\n<li>c\n</li>\n</ul>\n"},
      {"- - a\n  - b\n", "<ul>\n<li><ul>\n<li>a\n</li>\n<li>b\n</li>\n</ul>\n</li>\n</ul>\n"},
      {"- # a\n- ```\n  b\n\n\n  ```\n",
       "<ul>\n<li><h1 id=\"a\">a</h1>\n</li>\n<li><pre><code>b\n\n\n</code></pre>\n</li>\n</ul>\n"},
      {"- a\n\n  ```\n  b\n  ```\n\n  > c\n\n  d\n",
       "<ul>\n<li><p>a</p>\n<pre><code>b\n</code></pre>\n<blockquote>\n<p>c</p>\n</blockquote>\n<p>d</p>\n</li>\n</ul>\n"},
      {"- [ ] a\n- [x] b\n\n  c\n",
       "<ul class=\"contains-task-list\">\n<li class=\"task-list-item\"><p><input type=\"checkbox\" disabled> a</p>\n</li>\n"
       "<li class=\"task-list-item\"><p><input type=\"checkbox\" disabled checked> b</p>\n<p>c</p>\n</li>\n</ul>\n"},
  });
  // Only an item with text, and a number only when it is 1, ends a paragraph.
  checkAll("what may interrupt a paragraph", {
      {"The year was\n1986. Then came\n2. more\n", "<p>The year was\n1986. Then came\n2. more</p>\n"},
      {"text\n1. a\n", "<p>text</p>\n<ol>\n<li>a\n</li>\n</ol>\n"},
      {"text\n- a\n", "<p>text</p>\n<ul>\n<li>a\n</li>\n</ul>\n"},
      {"text\n+\ntext\n1.\n", "<p>text\n+\ntext\n1.</p>\n"},
      {"- a\n  2. b\n", "<ul>\n<li>a\n2. b\n</li>\n</ul>\n"},
      {"1. a\n2. b\n3. c\n", "<ol>\n<li>a\n</li>\n<li>b\n</li>\n<li>c\n</li>\n</ol>\n"},
  });
}

void testEmphasis() {
  checkAll("emphasis", {
      {"*a **b** c*\n", "<p><em>a <strong>b</strong> c</em></p>\n"},
      {"**a *b* c**\n", "<p><strong>a <em>b</em> c</strong></p>\n"},
      {"***a** b*\n", "<p><em><strong>a</strong> b</em></p>\n"},
      {"***a* b**\n", "<p><strong><em>a</em> b</strong></p>\n"},
      {"***a***\n", "<p><em><strong>a</strong></em></p>\n"},
      {"****a****\n", "<p><strong><strong>a</strong></strong></p>\n"},
      {"*a*b _a_.\n\n__a__b\n\na_b_\n", "<p><em>a</em>b <em>a</em>.</p>\n<p>__a__b</p>\n<p>a_b_</p>\n"},
      {"* a* *b *\n", "<ul>\n<li>a* *b *\n</li>\n</ul>\n"},
      {"x * a * 2 ** 3\n", "<p>x * a * 2 ** 3</p>\n"},
      {"*a**b*\n", "<p><em>a**b</em></p>\n"},
      {"**a*\n", "<p>*<em>a</em></p>\n"},
      {"*a**\n", "<p><em>a</em>*</p>\n"},
      {"*a _b* c_\n", "<p><em>a _b</em> c_</p>\n"},
      {"*(**a**)*\n", "<p><em>(<strong>a</strong>)</em></p>\n"},
      {"**\xe2\x80\x9e" "a\xe2\x80\x9c** \xc3\xa4*b*\n",
       "<p><strong>\xe2\x80\x9e" "a\xe2\x80\x9c</strong> \xc3\xa4<em>b</em></p>\n"},
      {"*a\nb*\n", "<p><em>a\nb</em></p>\n"},
      {"\\*a* **\\***\n", "<p>*a* <strong>*</strong></p>\n"},
      {"*[a*](b)\n", "<p>*<a href=\"b\">a*</a></p>\n"},
      {"*a [b](c) d*\n", "<p><em>a <a href=\"c\">b</a> d</em></p>\n"},
  });
  checkAll("strikethrough", {
      {"~~a **b** c~~\n", "<p><del>a <strong>b</strong> c</del></p>\n"},
      {"*a ~~b~~*\n", "<p><em>a <del>b</del></em></p>\n"},
      {"~a~ ~~~b~~~ ~~ c ~~\n", "<p>~a~ ~~~b~~~ ~~ c ~~</p>\n"},
      {"~~a\n", "<p>~~a</p>\n"},
  });
}

void testLinks() {
  checkAll("inline links", {
      {"[a](b) [a](<b c>) [a](b \"t\") [a](b 't') [a](b (t))\n",
       "<p><a href=\"b\">a</a> <a href=\"b c\">a</a> <a href=\"b\" title=\"t\">a</a> <a href=\"b\" title=\"t\">a</a> "
       "<a href=\"b\" title=\"t\">a</a></p>\n"},
      {"[a](b(c)d) [a](b\\)c) [a](b(c)\n", "<p><a href=\"b(c)d\">a</a> <a href=\"b)c\">a</a> [a](b(c)</p>\n"},
      {"[a [b] c](d) [a] b](d) [a \\] b](d)\n", "<p><a href=\"d\">a [b] c</a> [a] b](d) <a href=\"d\">a ] b</a></p>\n"},
      {"[a](\n  b\n  \"t\nu\"\n)\n", "<p><a href=\"b\" title=\"t\nu\">a</a></p>\n"},
      {"[a](b \"t\\\"u&amp;\")\n", "<p><a href=\"b\" title=\"t&quot;u&amp;\">a</a></p>\n"},
      {"[a] (b) [a](b c) [a](<b\nc>)\n", "<p>[a] (b) [a](b c) [a](&lt;b\nc&gt;)</p>\n"},
      {"[a [b](c) d](e)\n", "<p>[a <a href=\"c\">b</a> d](e)</p>\n"},
      {"[![a](b)](c) ![a [b](c) *d*](e)\n",
       "<p><a href=\"c\"><img src=\"b\" alt=\"a\" loading=\"lazy\"></a> <img src=\"e\" alt=\"a b d\" loading=\"lazy\"></p>\n"},
      {"[*a](b)* \\[a](b) !\\[a](b)\n", "<p><a href=\"b\">*a</a>* [a](b) ![a](b)</p>\n"},
  });
  checkAll("reference links", {
      {"[a][b] [b][] [b] ![c][b]\n\n[b]: u \"t\"\n",
       "<p><a href=\"u\" title=\"t\">a</a> <a href=\"u\" title=\"t\">b</a> <a href=\"u\" title=\"t\">b</a> "
       "<img src=\"u\" title=\"t\" alt=\"c\" loading=\"lazy\"></p>\n"},
      {"[Foo\n  BAR] [STRASSE]\n\n[foo bar]: u\n[stra\xc3\x9f" "e]: v\n",
       "<p><a href=\"u\">Foo\nBAR</a> <a href=\"v\">STRASSE</a></p>\n"},
      {"[a]: first\n[a]: second\n\n[a]\n", "<p><a href=\"first\">a</a></p>\n"},
      {"[a]:\n  <u v>\n  't\n  w'\n\n[a]\n", "<p><a href=\"u v\" title=\"t\nw\">a</a></p>\n"},
      {"[a]: u \"t\" x\n\n[a]\n", "<p>[a]: u &quot;t&quot; x</p>\n<p>[a]</p>\n"},
      {"[a]: u\n\"t\" x\n\n[a]\n", "<p>&quot;t&quot; x</p>\n<p><a href=\"u\">a</a></p>\n"},
      {"text\n[a]: u\n\n[a]\n", "<p>text\n[a]: u</p>\n<p>[a]</p>\n"},
      {"> [a]: u\n\n- [a]\n", "<blockquote>\n</blockquote>\n<ul>\n<li><a href=\"u\">a</a>\n</li>\n</ul>\n"},
      {"[a]: u\n===\n[a]\n", "<p>===\n<a href=\"u\">a</a></p>\n"},
      {"[a](v) [a](not a link) [a]\n\n[a]: u\n",
       "<p><a href=\"v\">a</a> <a href=\"u\">a</a>(not a link) <a href=\"u\">a</a></p>\n"},
      {"[a][x] [x][a]\n\n[a]: u\n", "<p>[a][x] <a href=\"u\">x</a></p>\n"},
      {"[*a*][b]\n\n[b]: u\n", "<p><a href=\"u\"><em>a</em></a></p>\n"},
      {"```\n[a]: u\n```\n[a]\n", "<pre><code>[a]: u\n</code></pre>\n<p>[a]</p>\n"},
  });
  checkAll("addresses in angle brackets", {
      {"<https://a.example/?b=c&d> <a.b+c@d.example>\n",
       "<p><a href=\"https://a.example/?b=c&amp;d\">https://a.example/?b=c&amp;d</a> "
       "<a href=\"mailto:a.b+c@d.example\">a.b+c@d.example</a></p>\n"},
      {"<std::string> <host:port> <a b:c>\n", "<p>&lt;std::string&gt; &lt;host:port&gt; &lt;a b:c&gt;</p>\n"},
  });
  checkAll("bare addresses", {
      {"See https://a.example/b_c_d. Or (http://a.example/(x)), www.a.example!\n",
       "<p>See <a href=\"https://a.example/b_c_d\">https://a.example/b_c_d</a>. Or (<a href=\"http://a.example/(x)\">"
       "http://a.example/(x)</a>), <a href=\"http://www.a.example\">www.a.example</a>!</p>\n"},
      {"https://a.example/?q=a&amp;hl=en https://a.example/?q=a&copy;\n",
       "<p><a href=\"https://a.example/?q=a&amp;hl=en\">https://a.example/?q=a&amp;hl=en</a> "
       "<a href=\"https://a.example/?q=a\">https://a.example/?q=a</a>\xc2\xa9</p>\n"},
      {"https://a.example/b<c **https://a.example/** *www.a.example/x*\n",
       "<p><a href=\"https://a.example/b\">https://a.example/b</a>&lt;c <strong><a href=\"https://a.example/\">https://a.example/</a>"
       "</strong> <em><a href=\"http://www.a.example/x\">www.a.example/x</a></em></p>\n"},
      {"xhttps://a.example www. www.a www.a_b.c_d http:// https://a_b.c\n",
       "<p>xhttps://a.example www. <a href=\"http://www.a\">www.a</a> www.a_b.c_d http:// https://a_b.c</p>\n"},
      {"`https://a.example` [https://a.example](b) [see https://a.example] [c](https://a.example)\n",
       "<p><code>https://a.example</code> <a href=\"b\">https://a.example</a> [see <a href=\"https://a.example\">https://a.example</a>] "
       "<a href=\"https://a.example\">c</a></p>\n"},
      {"Mail a.b-c+d@e-f.example. Not a@b, a@b.c1, a@b_c.d_, \\@x or x\\@y.example\n",
       "<p>Mail <a href=\"mailto:a.b-c+d@e-f.example\">a.b-c+d@e-f.example</a>. Not a@b, a@b.c1, a@b_c.d_, @x or x@y.example</p>\n"},
  });
}

void testCharacterReferences() {
  checkAll("character references", {
      {"&copy; &#169; &#xA9; &nbsp;| &ngE;\n", "<p>\xc2\xa9 \xc2\xa9 \xc2\xa9 \xc2\xa0| \xe2\x89\xa7\xcc\xb8</p>\n"},
      {"&copy &x; &#; &#x; &#87654321; &nosuch;\n",
       "<p>&amp;copy &amp;x; &amp;#; &amp;#x; &amp;#87654321; &amp;nosuch;</p>\n"},
      {"&#0; &#xD800;\n", "<p>\xef\xbf\xbd \xef\xbf\xbd</p>\n"},
      {"&lt;b&gt; &#42;a&#42; &#35; b\n", "<p>&lt;b&gt; *a* # b</p>\n"},
      {"[a](b?c=1&amp;d=2 \"&quot;&ouml;\") [a](&ouml;)\n",
       "<p><a href=\"b?c=1&amp;d=2\" title=\"&quot;\xc3\xb6\">a</a> <a href=\"\xc3\xb6\">a</a></p>\n"},
      {"# A &amp; B\n", "<h1 id=\"a-b\">A &amp; B</h1>\n"},
      {"\\&amp; \\# \\a \\\\\n", "<p>&amp;amp; # \\a \\</p>\n"},
  });
  check(!contains(page("[a](java&#115;cript:x) [a](javascript&colon;x) [a](java\\script:x) [a](&#1;javascript:x)\n").html, "<a "),
        "neither references nor escapes hide a scheme");
  check(ckgit::htmlEntity("ouml") == "\xc3\xb6" && ckgit::htmlEntity("Ouml") == "\xc3\x96" && !ckgit::htmlEntity("OUML") &&
            !ckgit::htmlEntity("") && ckgit::htmlEntity("CounterClockwiseContourIntegral") && ckgit::htmlEntity("zwnj"),
        "entity names are exact");
  check(ckgit::decodeCharacterReferences("a&amp;&#x1F600;&bad;&") == "a&\xf0\x9f\x98\x80&bad;&", "references decode in place");
  std::size_t index = 0;
  check(ckgit::nextCodePoint("\xe2\x82\xac!", index) == U'\u20ac' && index == 3 && ckgit::previousCodePoint("\xe2\x82\xac!", 3) == U'\u20ac',
        "code points are read in both directions");
  index = 0;
  check(ckgit::nextCodePoint("\xff!", index) == U'\ufffd' && index == 1, "a malformed byte is one replacement character");
  check(ckgit::isUnicodePunctuation(U'\u201e') && ckgit::isUnicodePunctuation(U'$') && ckgit::isUnicodePunctuation(U'\u20ac') &&
            !ckgit::isUnicodePunctuation(U'\u00e4') && !ckgit::isUnicodePunctuation(U'7') &&
            ckgit::isUnicodeWhitespace(U'\u00a0') && ckgit::isUnicodeWhitespace(U'\u3000') && !ckgit::isUnicodeWhitespace(U'\u200b'),
        "character classes follow Unicode's general categories");
  check(ckgit::foldCase("STRA\xc3\x9f" "E \xce\x91\xce\xa3") == ckgit::foldCase("strasse \xce\xb1\xcf\x82"), "case folding is the full one");
}

void testHtml() {
  checkAll("HTML blocks", {
      {"<div>\n*a* <kbd>b</kbd> &copy;\n\n*c*\n", "<p>&lt;div&gt;\n*a* <kbd>b</kbd> \xc2\xa9</p>\n<p><em>c</em></p>\n"},
      {"<script>\n\n*a*\n</script>\n*b*\n", "<p>&lt;script&gt;\n\n*a*\n&lt;/script&gt;</p>\n<p><em>b</em></p>\n"},
      {"text\n<div>\n", "<p>text</p>\n<p>&lt;div&gt;</p>\n"},
      {"text\n<span>\n*a*\n", "<p>text\n&lt;span&gt;\n<em>a</em></p>\n"},
      {"<span>\n*a*\n", "<p>&lt;span&gt;\n*a*</p>\n"},
      {"<span>*a*\n", "<p>&lt;span&gt;<em>a</em></p>\n"},
      {"<?php\n\n*a* ?>\n*b*\n", "<p>&lt;?php\n\n*a* ?&gt;</p>\n<p><em>b</em></p>\n"},
      {"<![CDATA[\n\n*a*]]>\n", "<p>&lt;![CDATA[\n\n*a*]]&gt;</p>\n"},
      {"<!DOCTYPE html>\n*b*\n", "<p>&lt;!DOCTYPE html&gt;</p>\n<p><em>b</em></p>\n"},
      {"> <div>\n> *a*\n\nb\n", "<blockquote>\n<p>&lt;div&gt;\n*a*</p>\n</blockquote>\n<p>b</p>\n"},
      {"- <!-- a\n\n  # b\n  -->\n- c\n", "<ul>\n<li></li>\n<li>c\n</li>\n</ul>\n"},
      {"a <b c=\"*d*\"> *e* </b >\n", "<p>a &lt;b c=&quot;*d*&quot;&gt; <em>e</em> &lt;/b &gt;</p>\n"},
  });
  checkAll("comments", {
      {"<!-- a -->\n", ""},
      {"<!-- a\n\n# b\n\n-->\n\nc\n", "<p>c</p>\n"},
      {"<!-- a --> *b*\nc\n", "<p>*b*</p>\n<p>c</p>\n"},
      {"text\n<!-- a\n\n b -->\nmore\n", "<p>text</p>\n<p>more</p>\n"},
      {"a <!-- *b*\nc --> d\n", "<p>a  d</p>\n"},
      {"a<!-->b <!--->c <!-- -- -->d\n", "<p>ab c d</p>\n"},
  });
  // A comment inside a paragraph ends there or is text: it can hide nothing
  // after it.
  const auto inline_comment = page("a <!-- b\n\n# c\n\nd\n");
  check(inline_comment.html == "<p>a &lt;!-- b</p>\n<h1 id=\"c\">c</h1>\n<p>d</p>\n" && inline_comment.reports.empty(),
        "an unclosed comment in a paragraph is text");
  const auto unclosed = page("a\n\n<!-- b\n\n# c\n");
  check(unclosed.html == "<p>a</p>\n" && unclosed.reports.size() == 1 && unclosed.reports[0].starts_with("3: the HTML comment"),
        "a comment that hides the rest of the page is reported where it starts");
  const auto script = page("<style>\n\na\n");
  check(script.reports.size() == 1 && script.reports[0].starts_with("1: the HTML block"), "so is any other unclosed HTML block");
  check(page("<div>\n\na\n").reports.empty(), "a block that a blank line ends needs no closing");
  check(page("> ```\n> a\n\nb\n").reported("1: the code block that starts here is never closed") &&
            page("```\na\n```\n").reports.empty(),
        "a code block without its closing fence is reported");
  check(page("a\n\n::: tip\nb\n").reported("3: the 'tip' container that starts here is never closed") &&
            page("::: tip\nb\n:::\n").reports.empty(),
        "so is a container");
  check(page("::: hint\nb\n:::\n").reported("1: '::: hint' does not start a container"), "an unknown container kind is reported");
  const auto details = page("<details>\n<summary>s</summary>\n\n# a\n");
  check(details.html == "<p>&lt;details&gt;\n&lt;summary&gt;s&lt;/summary&gt;</p>\n<h1 id=\"a\">a</h1>\n" &&
            details.reported("1: the <details>") && details.outline.empty() == false,
        "an unclosed <details> is text and what follows it is not inside anything");
  check(page("<details><summary>s</summary>\n\na\n").html == "<p>&lt;details&gt;&lt;summary&gt;s&lt;/summary&gt;</p>\n<p>a</p>\n",
        "so is one with its summary on the same line");
  // HTML that is shown as text ends where a disclosure starts or ends.
  checkAll("disclosures", {
      {"<details open><summary>*s*</summary>\n<p>\n\n- a\n\n</p>\n</details>\nb\n",
       "<details open><summary><em>s</em></summary>\n<p>&lt;p&gt;</p>\n<ul>\n<li>a\n</li>\n</ul>\n<p>&lt;/p&gt;</p>\n</details>\n<p>b</p>\n"},
      {"<p>\n<details>\n<summary>s</summary>\na\n</details>\n</p>\n",
       "<p>&lt;p&gt;</p>\n<details><summary>s</summary>\n<p>a</p>\n</details>\n<p>&lt;/p&gt;</p>\n"},
      {"<div>\n</details>\na\n", "<p>&lt;div&gt;</p>\n<p>&lt;/details&gt;\na</p>\n"},
      {"<!--\n</details>\n-->\na\n", "<p>a</p>\n"},
  });
}

void testTables() {
  checkAll("tables", {
      {"a | b\n-|-\n1 | 2\n", "<table><thead><tr><th class=\"align-left\">a</th><th class=\"align-left\">b</th></tr></thead><tbody>\n"
                             "<tr><td class=\"align-left\">1</td><td class=\"align-left\">2</td></tr>\n</tbody></table>\n"},
      {"text\n| a |\n|:-:|\n| 1\n> b\n",
       "<p>text</p>\n<table><thead><tr><th class=\"align-center\">a</th></tr></thead><tbody>\n"
       "<tr><td class=\"align-center\">1</td></tr>\n</tbody></table>\n<blockquote>\n<p>b</p>\n</blockquote>\n"},
      {"| a | b |\n|---|\n", "<p>| a | b |\n|---|</p>\n"},
      {"| a |\n|---|\n| `x\\|y` \\| *z* |\n",
       "<table><thead><tr><th class=\"align-left\">a</th></tr></thead><tbody>\n"
       "<tr><td class=\"align-left\"><code>x|y</code> | <em>z</em></td></tr>\n</tbody></table>\n"},
      {"| a |\n|---|\n| `x\\\\|y` |\n",
       "<table><thead><tr><th class=\"align-left\">a</th></tr></thead><tbody>\n"
       "<tr><td class=\"align-left\"><code>x\\|y</code></td></tr>\n</tbody></table>\n"},
      {"| a | b |\n|---|---|\n| ` | 2 |\n| `x | y |\n",
       "<table><thead><tr><th class=\"align-left\">a</th><th class=\"align-left\">b</th></tr></thead><tbody>\n"
       "<tr><td class=\"align-left\">`</td><td class=\"align-left\">2</td></tr>\n"
       "<tr><td class=\"align-left\">`x</td><td class=\"align-left\">y</td></tr>\n</tbody></table>\n"},
      {"- | a |\n  |---|\n  | [b](c) |\n",
       "<ul>\n<li><table><thead><tr><th class=\"align-left\">a</th></tr></thead><tbody>\n"
       "<tr><td class=\"align-left\"><a href=\"c\">b</a></td></tr>\n</tbody></table>\n</li>\n</ul>\n"},
      {"a|b\n- | -\n", "<p>a|b</p>\n<ul>\n<li>| -\n</li>\n</ul>\n"},
  });
  check(page("a\n| `b|c` | d |\n|---|---|\n").reported("2: the line below this table header has 2 cells but the header has 3"),
        "a header and a delimiter row that do not match are reported");
  const auto extra = page("| a | b |\n|---|---|\n| `x|y` | z |\n| 1 | 2 | |\n");
  check(contains(extra.html, "<td class=\"align-left\">`x</td><td class=\"align-left\">y`</td></tr>") && extra.reports.size() == 1 &&
            extra.reports[0].starts_with("3: a table row has 3 cells but the header has 2"),
        "a cell that has no column is reported, an empty one is not");
}

void testTargets() {
  const auto links = page(
      "[t](tel:+49-30-1) [f](ftp://a.example/b) [m](MAILTO:a@b.example?subject=x%20y) [i](irc://a.example/b)\n"
      "[q](b.md?x=1#y) [u](https://a.example/\xc3\xa4?a|b) [s](b.md#a\xc3\xa4)\n");
  check(contains(links.html, "href=\"tel:+49-30-1\"") && contains(links.html, "href=\"ftp://a.example/b\"") &&
            contains(links.html, "href=\"MAILTO:a@b.example?subject=x%20y\"") && contains(links.html, "href=\"irc://a.example/b\"") &&
            contains(links.html, "href=\"b.md?x=1#y\"") && contains(links.html, "href=\"https://a.example/%C3%A4?a%7Cb\"") &&
            contains(links.html, "href=\"b.md#a%C3%A4\"") && links.reports.empty(),
        "telephone, file transfer, mail and chat links work, and a query is kept: " + links.html);
  // The places in a document that links name, for whoever can look them up.
  std::string places;
  LinkContext context;
  context.resolver = [](std::string_view target, bool, std::size_t) {
    return target == "no.md" ? std::nullopt : std::optional<std::string>("/" + std::string(target));
  };
  context.fragment_reporter = [&](const std::string& url, const std::string& fragment, std::size_t line) {
    places += std::to_string(line) + " " + url + " " + fragment + "\n";
  };
  static_cast<void>(renderMarkdown("[a](b.md?x#c%20d) [a](#e)\n[r]\n[a](no.md#f) [a](b.md) ![a](b.png#g) [a](https://b.example/#h)\n\n[r]: r.md#i\n",
                                   context));
  check(places == "1 /b.md c d\n1  e\n2 /r.md i\n", "each place a link names is told with its line: " + places);
  // Everything refused stays visible as written and says why.
  const auto refused = page(
      "[a](javascript:alert)\n[a](JAVASCRIPT:alert)\n[a](data:text/html,x)\n[a](vbscript:x)\n[a](file:///etc/x)\n[a](//b.example)\n"
      "[a](b\\c)\n[a](b%zz)\n[a](b#%zz)\n[a](b%00)\n[a]()\n[a](?q)\n![a](ftp://b.example/c)\n![a](#b)\n<ssh://b.example>\n[a](x:y)\n");
  check(!contains(refused.html, "<a ") && !contains(refused.html, "<img"), "refused targets make no element: " + refused.html);
  check(refused.reports.size() == 16, "each one is reported: " + std::to_string(refused.reports.size()));
  for (std::size_t line = 1; line <= refused.reports.size(); ++line) {
    check(refused.reports[line - 1].starts_with(std::to_string(line) + ": "), "with its line: " + refused.reports[line - 1]);
  }
  check(refused.reports[0] == "1: link target 'javascript:alert' has a scheme that is not allowed (http, https, mailto, tel, sms, ftp, "
                              "ftps, sftp, irc, ircs and xmpp are; a file name with a colon needs ./ before it)",
        "and the reason: " + refused.reports[0]);
  check(contains(page("[a](./b:c.md) [a](b/c:d)\n").html, "<a href=\"./b:c.md\">a</a> <a href=\"b/c:d\">a</a>"),
        "a colon after a slash is no scheme");
  LinkContext dashboard{"example", std::string(40, 'a'), "docs"};
  const auto routed = renderMarkdown("[a](b.md?plain=1#c) ![a](b.png?raw=true) [a](../../b)", dashboard);
  check(contains(routed, "href=\"/project/example/blob/" + std::string(40, 'a') + ":docs/b.md#c\"") &&
            contains(routed, "src=\"/project/example/raw/" + std::string(40, 'a') + ":docs/b.png\"") && contains(routed, "[a](../../b)"),
        "repository routes go without the query: " + routed);
}

void testImages() {
  checkAll("image attributes", {
      {"![a](b){width=300}\n", "<p><img src=\"b\" alt=\"a\" width=\"300\" loading=\"lazy\"></p>\n"},
      {"x ![a](b \"t\"){ width=50% height=\"20px\" } y\n",
       "<p>x <img src=\"b\" title=\"t\" alt=\"a\" width=\"50%\" height=\"20\" loading=\"lazy\"> y</p>\n"},
      {"![a](b){caption=\"A *b* `}` \\\"c\\\"\"}\n",
       "<figure><img src=\"b\" alt=\"a\" loading=\"lazy\"><figcaption>A <em>b</em> <code>}</code> &quot;c&quot;</figcaption></figure>\n"},
      {"[![a][r]{caption='c' width=10}](d)\n\n[r]: b\n",
       "<figure><a href=\"d\"><img src=\"b\" alt=\"a\" width=\"10\" loading=\"lazy\"></a><figcaption>c</figcaption></figure>\n"},
      {"![a](b){#id .class} ![a](b){} ![a](b) {width=1}\n",
       "<p><img src=\"b\" alt=\"a\" loading=\"lazy\">{#id .class} <img src=\"b\" alt=\"a\" loading=\"lazy\">{} "
       "<img src=\"b\" alt=\"a\" loading=\"lazy\"> {width=1}</p>\n"},
      {"[a](b){width=3}\n", "<p><a href=\"b\">a</a>{width=3}</p>\n"},
      {"<img src=\"b\" alt=\"a &amp; c\" width=\"200\" height=10% title='t'/>\n",
       "<p><img src=\"b\" title=\"t\" alt=\"a &amp; c\" width=\"200\" height=\"10%\" loading=\"lazy\"></p>\n"},
      {"x <img src=b> [<img src=b alt=c>](d)\n",
       "<p>x <img src=\"b\" alt=\"\" loading=\"lazy\"> <a href=\"d\"><img src=\"b\" alt=\"c\" loading=\"lazy\"></a></p>\n"},
  });
  for (const std::string_view bad : {"width=0", "width=101%", "width=1em", "width=", "width=100000000000", "height=\"1;x\"", "height=50%", "width=1 width=2",
                                     "width=1 onload=x", "caption=\"\"", "caption=\"a", "width=\f1", "\v width=1", "width=1"}) {
    const std::string braces = "{" + std::string(bad) + (bad == "width=1" ? "" : "}");
    const auto rendered = page("![a](b)" + braces + "\n");
    check(rendered.html.starts_with("<p><img src=\"b\" alt=\"a\" loading=\"lazy\">{") && rendered.reports.size() == 1,
          "attributes that cannot be used are shown and reported: " + rendered.html);
  }
  const auto inside = page("text ![a](b){caption=\"c\" width=3}\n");
  check(inside.html == "<p>text <img src=\"b\" alt=\"a\" width=\"3\" loading=\"lazy\">{caption=&quot;c&quot; width=3}</p>\n" &&
            inside.reported("1: an image has a caption only when it is alone"),
        "a caption needs a paragraph of its own: " + inside.html);
  for (const std::string_view bad : {"<img src=b onerror=x>", "<img src=\"javascript:x\">", "<img src=b style=x>", "<img alt=a>",
                                     "<img src=b width=1em>", "<img src=b src=c>", "<img srcset=b>", "<img src=\"data:image/png,x\">"}) {
    const auto rendered = page("x " + std::string(bad) + "\n");
    check(!contains(rendered.html, "<img") && rendered.reports.size() == 1, "an <img> that is not allowed is text and reported: " + rendered.html);
  }
  check(page("x <IMG src=b> </img> <img> <picture><source srcset=b></picture>\n").html ==
            "<p>x &lt;IMG src=b&gt; &lt;/img&gt; &lt;img&gt; &lt;picture&gt;&lt;source srcset=b&gt;&lt;/picture&gt;</p>\n",
        "every other spelling and tag stays text");
}

void testExtensionsWithBlocks() {
  checkAll("containers with other blocks", {
      {"- a\n\n  ::: tip T\n  b\n  :::\n\n  c\n",
       "<ul>\n<li><p>a</p>\n<div class=\"alert alert-tip\"><p class=\"alert-title\">T</p>\n<p>b</p>\n</div>\n<p>c</p>\n</li>\n</ul>\n"},
      {"::: tip T\n- a\n:::\nb\n",
       "<div class=\"alert alert-tip\"><p class=\"alert-title\">T</p>\n<ul>\n<li>a\n</li>\n</ul>\n</div>\n<p>b</p>\n"},
      {"> [!NOTE]\n> - a\n>\n> b\n\nc\n",
       "<div class=\"alert alert-note\"><p class=\"alert-title\">Note</p>\n<ul>\n<li>a\n</li>\n</ul>\n<p>b</p>\n</div>\n<p>c</p>\n"},
      {"> [!NOTE]\n\na\n", "<blockquote>\n<p>[!NOTE]</p>\n</blockquote>\n<p>a</p>\n"},
      {"a\n: b\n\n  c\n\nd\n: e\n",
       "<dl>\n<dt>a</dt>\n<dd><p>b</p>\n<p>c</p>\n</dd>\n<dt>d</dt>\n<dd>e\n</dd>\n</dl>\n"},
      {"a[^1]\n\n[^1]: b\n\n    - c\n",
       "<p>a<sup class=\"footnote-ref\"><a href=\"#fn:1\" id=\"fnref:1\">1</a></sup></p>\n"
       "<section class=\"footnotes\" aria-label=\"Footnotes\">\n<ol>\n<li id=\"fn:1\">\n<p>b</p>\n<ul>\n<li>c\n</li>\n</ul>\n"
       "<p><a href=\"#fnref:1\" class=\"footnote-backref\" aria-label=\"Back to reference 1\">\xe2\x86\xa9</a></p>\n</li>\n</ol>\n</section>\n"},
      {"$$\na\n\nb\n$$\n", "<p>$$\na</p>\n<p>b\n$$</p>\n"},
  });
  check(page("a[^1] b[^1]\n\n[^1]: c\n[^1]: d\n").reported("4: the footnote [^1] is defined more than once"), "a second definition is reported");
  // Nesting beyond the bound becomes text, never recursion.
  std::string deep;
  for (int level = 0; level < 2000; ++level) deep += "> ";
  check(contains(page(deep + "a\n").html, "<pre>&gt; &gt;"), "quotes nested too deeply end as text");
  std::string emphasis;
  for (int level = 0; level < 20000; ++level) emphasis += "*a ";
  for (int level = 0; level < 20000; ++level) emphasis += "b* ";
  check(contains(page(emphasis).html, "<em>a <em>a "), "emphasis nested thousands deep renders");
}

// Text that has many starts of something and no end must not cost more than
// other text: a page of it renders instead of reaching the work bound.
void testOrdinaryTextIsNeverTooMuch() {
  for (const std::string_view part : {"<", "< ", "<a ", "<!-- ", "<? ", "<!A ", "<![CDATA[", "[", "![", "[a](", "[a](<", "[a](b(", "*a ", "_a ",
                                      "a**b*c__d_", "~~a ", "`a``b```", "$a ", "$$a\n", "$$a\n\n", "&", "\\", ":a", "@", "a@b.", "http://a.b/(",
                                      "www.", "> ", "- ", "- a\n", "[a]: b \"\n", "[a\n", "|a|b\n", "::: tip\n", "<details>\n", "<div>\n",
                                      "```a\n", "a\n: b\n", "a\n\n: b\n\n", "![a](b){width=", "[^a]: b\n", "\t", "\n", "\r"}) {
    std::string source;
    while (source.size() + part.size() <= 64 * 1024) source += part;
    try {
      static_cast<void>(page(source));
    } catch (const std::length_error& error) {
      check(false, "64 KiB of '" + std::string(part) + "' renders: " + error.what());
    }
  }
  std::string paragraph = "a";
  for (int count = 0; count < 150; ++count) paragraph += " if x < y and more text,";
  check(contains(page(paragraph).html, "x &lt; y"), "a paragraph of comparisons renders");
}

void testByteOrderMark() {
  const std::string mark = "\xef\xbb\xbf";
  check(ckgit::withoutByteOrderMark(mark + "a") == "a" && ckgit::withoutByteOrderMark("a" + mark) == "a" + mark &&
            ckgit::withoutByteOrderMark(mark + mark) == mark,
        "only the mark at the very start goes");
  check(page(mark + "# Title\n").html == "<h1 id=\"title\">Title</h1>\n", "a heading after the mark is one");
  const std::string file = mark + "---\ntitle: T\ndraft: true\n---\n# Body\n";
  const auto front = ckgit::splitFrontMatter(file);
  check(front && front->entries.size() == 2 && front->entries[1].first == "draft" && file.substr(front->body_offset) == "# Body\n",
        "front matter after the mark is read, and the body offset counts the mark");
  check(ckgit::markdownBody(file) == "# Body\n" && ckgit::markdownBody(mark + "a") == "a", "the body never starts with the mark");
  LinkContext context;
  context.include_reader = [&](std::string_view target, bool, std::size_t) -> std::optional<ckgit::MarkdownInclude> {
    return ckgit::MarkdownInclude{mark + (target == "a.md" ? "# Part\n" : "code\n"), ""};
  };
  check(renderMarkdown("<!--@include: a.md-->\n\n<<< b.txt\n", context) ==
            "<h1 id=\"part\">Part</h1>\n<pre><code class=\"language-txt\">code\n</code></pre>\n",
        "included files and snippets lose it too");
}

void testTitle() {
  using ckgit::markdownTitle;
  check(markdownTitle("# A *b* [c](d) `e`\n") == "A b c e" && markdownTitle("text\n\nA\nb\n===\n\n# C\n") == "A b",
        "the title is the text of the first level-1 heading, in either form");
  check(markdownTitle("## a\n\n```\n# b\n```\n\n<!--\n# c\n-->\n\n> # d\n\n- # e\n\n# f\n") == "f",
        "code, comments, quotes and lists hold no title");
  check(markdownTitle("a\n\n#\n\n<!-- \n# b\n").empty(), "a page can have none");
}

}  // namespace

void testMarkdownSyntax() {
  testParagraphsAndHeadings();
  testCode();
  testQuotesAndLists();
  testEmphasis();
  testLinks();
  testCharacterReferences();
  testHtml();
  testTables();
  testTargets();
  testImages();
  testExtensionsWithBlocks();
  testOrdinaryTextIsNeverTooMuch();
  testByteOrderMark();
  testTitle();
}
