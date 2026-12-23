// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/http_request.hpp"
#include "ckgit/http_router.hpp"
#include "ckgit/markdown.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/web_renderer.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

void check(bool condition, std::string_view message) {
  if (!condition) throw std::runtime_error("Router/Markdown: " + std::string(message));
}

bool contains(std::string_view value, std::string_view part) {
  return value.find(part) != std::string_view::npos;
}

}  // namespace

void testRouterMarkdown() {
  using namespace ckgit;
  const std::string sha(40, 'a');
  const std::string sha256(64, 'b');
  const std::string project = "/project/example/";
  const LinkContext root_context{"example", sha, ""};
  const LinkContext directory_context{"example", sha, "docs/tutorials"};

  const auto about_page = pageLayout("Projects", "<p>Page content</p>");
  check(contains(about_page, "<a class=\"brand\" href=\"/\" aria-label=\"ck-git-hosting\">") &&
        contains(about_page, "<span class=\"brand-monogram\">ck</span>") &&
        contains(about_page, "<span class=\"brand-wordmark\">git<span class=\"brand-caption\">hosting</span></span>"),
        "text logo has a complete accessible product name and requires no image asset");
  check(contains(about_page, "class=\"about-trigger\" popovertarget=\"about-dialog\" popovertargetaction=\"show\" aria-haspopup=\"dialog\">About</button>") &&
        contains(about_page, "id=\"about-dialog\" class=\"about-dialog\" popover=\"auto\" role=\"dialog\" aria-labelledby=\"about-title\""),
        "About uses a labelled native auto-popover dialog and a native opening control");
  check(contains(about_page, "class=\"about-close\" popovertarget=\"about-dialog\" popovertargetaction=\"hide\" autofocus>Close</button>") &&
        !contains(about_page, "aria-modal=\"true\"") && !contains(about_page, "<script") && !contains(about_page, "onclick="),
        "About supports native close, Escape and light dismissal without modal claims or JavaScript");
  check(contains(about_page, "<h2 id=\"about-title\">About ck-git-hosting</h2>") &&
        contains(about_page, "<p class=\"about-version\">Version <code>" + htmlEscape(buildVersion()) + "</code></p>") &&
        contains(about_page, "© 2026 C. Klukas") && contains(about_page, "Licensed under the MIT License."),
        "About identifies the running build and the repository's actual copyright and license");
  const auto about_id = about_page.find("id=\"about-dialog\"");
  check(about_id != std::string::npos && about_page.find("id=\"about-dialog\"", about_id + 1) == std::string::npos &&
        contains(about_page, "<main id=\"main-content\"><p>Page content</p></main>"),
        "shared layout emits one About target while preserving normal page content");

  // A project with a published Pages site gets a header Docs button linking to
  // it on the separate Pages origin; a project without one shows no such button.
  ProjectSummary with_pages{};
  with_pages.name = "demo";
  with_pages.pages_site_url = "http://host.example:8421/demo/";
  const auto pages_page = pageLayout("demo", "<p>x</p>", &with_pages);
  check(contains(pages_page, "class=\"docs-trigger\" href=\"http://host.example:8421/demo/\" target=\"_blank\" rel=\"noopener\">Docs</a>"),
        "a project with a published site gets a header Docs link to the Pages origin");
  ProjectSummary no_pages{};
  no_pages.name = "demo";
  // The stylesheet always defines .docs-trigger, so assert on the button markup.
  check(!contains(pageLayout("demo", "<p>x</p>", &no_pages), ">Docs</a>"),
        "a project without a published site shows no Docs link");

  // WEB-08: non-SSE auto-refresh pages emit a bare <meta refresh> so JS-enabled
  // browsers refresh; pages with an active SSE follow script opt into wrapping
  // the fallback inside <noscript> so it cannot race the script.
  const auto bare_refresh = pageLayout("demo", "<p>x</p>", nullptr, nullptr, 5u);
  check(contains(bare_refresh, "<meta http-equiv=\"refresh\" content=\"5\">") &&
            !contains(bare_refresh, "<noscript><meta http-equiv=\"refresh\""),
        "non-SSE pages emit a bare <meta refresh> active for JS-enabled browsers");
  const auto sse_refresh = pageLayout("demo", "<p>x</p>", nullptr, nullptr, 3u, true);
  check(contains(sse_refresh, "<noscript><meta http-equiv=\"refresh\" content=\"3\"></noscript>"),
        "SSE pages confine their refresh fallback to <noscript>");
  check(!contains(pageLayout("demo", "<p>x</p>"), "http-equiv=\"refresh\""),
        "a page with no refresh interval emits no refresh meta at all");

  check(isObjectId(sha) && isObjectId(sha256), "both full Git object formats are accepted");
  check(!isObjectId("abcdef") && !isObjectId(std::string(40, 'A')) && !isObjectId(std::string(40, 'g')),
        "abbreviated, uppercase, and nonhex object IDs rejected");
  check(isValidUtf8("Gr\xc3\xbc\xc3\x9f\x65/\xf0\x9f\x98\x80"), "valid UTF-8 decoded");
  for (const std::string& invalid : {std::string("\xc0\xaf"), std::string("\xed\xa0\x80"),
      std::string("\xf4\x90\x80\x80"), std::string("\x80"), std::string("\xe2\x82")}) {
    check(!isValidUtf8(invalid), "invalid, overlong, surrogate, truncated UTF-8 rejected");
  }
  // Text is cut between characters, whatever their length and wherever the
  // limit falls.
  const std::string mixed = "a\xc3\xbc\xe2\x82\xac\xf0\x9f\x98\x80z";  // a, ü, €, 😀, z: 11 bytes
  const std::size_t lengths[] = {0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10, 11, 11};
  for (std::size_t limit = 0; limit < std::size(lengths); ++limit) {
    const auto cut = ckgit::utf8Prefix(mixed, limit);
    check(cut.size() == lengths[limit] && isValidUtf8(cut) && mixed.starts_with(cut), "text is never cut inside a character");
  }
  check(ckgit::utf8Prefix("\x80\x80\x80", 2).empty(), "bytes that are no text are cut without reading outside them");
  const std::string filename = "docs/Gr\xc3\xbc\xc3\x9f\x65 image:#?.svg";
  const auto encoded = encodePathSegment(filename);
  check(encoded == "docs/Gr%C3%BC%C3%9Fe%20image%3A%23%3F.svg", "canonical byte encoding keeps slash");
  check(decodePathSegment(encoded) == filename, "canonical encoding round-trips");
  for (const std::string_view invalid : {"%2F", "%2f", "%00", "%0A", "%7F", "%5C", "%41", "%7e",
      "%C0%AF", "%ED%A0%80", "%F4%90%80%80", "%C2%80", "a%", "%G0", "a b", "a:b"}) {
    check(!decodePathSegment(invalid), "noncanonical escapes and unsafe characters rejected");
  }

  check(parseHttpRoute("/").kind == RouteKind::kTable, "project table route");
  check(parseHttpRoute("/by-name").sort_by_name, "project table name sort route");
  check(parseHttpRoute("/project/example").kind == RouteKind::kOverview, "project overview route");
  check(parseHttpRoute(project + "commits/heads/feature/nested").ref == "heads/feature/nested", "slash-bearing explicit branch route");
  check(parseHttpRoute(project + "commits/tags/v1/before/" + sha).cursor == sha, "commit cursor route");
  check(parseHttpRoute(project + "graph/main/before/" + sha).kind == RouteKind::kGraph, "paged graph route");
  check(parseHttpRoute(project + "commit/" + sha256).ref == sha256, "full object commit route");
  check(parseHttpRoute(project + "tree/main:").kind == RouteKind::kTree, "empty root tree path accepted");
  const auto blob = parseHttpRoute(project + "blob/heads/feature/nested:" + encoded);
  check(blob.kind == RouteKind::kBlob && blob.path == filename && blob.ref == "heads/feature/nested",
        "decoded blob route accepts encoded colon inside path");
  check(parseHttpRoute(project + "raw/" + sha + ":diagram.svg").kind == RouteKind::kRaw, "immutable raw route");
  check(parseHttpRoute(project + "calendar/main").month == 0, "current month route");
  const auto month = parseHttpRoute(project + "calendar/heads/feature/nested/2026/09");
  check(month.kind == RouteKind::kCalendar && month.ref == "heads/feature/nested" && month.year == 2026 && month.month == 9,
        "explicit calendar month route");
  const auto day = parseHttpRoute(project + "day/tags/v1/2024-02-29");
  check(day.kind == RouteKind::kDay && day.day == 29 && day.month == 2, "leap date route");
  for (const std::string& ref : {std::string("heads/release/2026/09"), std::string("tags/release/2026/13"),
                                  std::string("heads/release/20ab/11")}) {
    const auto url = sourceUrl("example", "calendar", ref);
    const auto current = parseHttpRoute(url);
    const bool numeric_tail = ref.find("20ab") == std::string::npos;
    check((!numeric_tail || url.ends_with(':')) && current.kind == RouteKind::kCalendar && current.ref == ref && current.year == 0,
          "calendar preserves a complete date-shaped ref with an explicit boundary");
    const auto selected_month = parseHttpRoute(url + "/2024/02");
    check(selected_month.kind == RouteKind::kCalendar && selected_month.ref == ref &&
          selected_month.year == 2024 && selected_month.month == 2,
          "calendar month suffix follows the ref boundary without changing identity");
  }
  for (const auto* kind : {"commits", "graph"}) {
    for (const std::string& ref : {"heads/topic/before/" + sha, std::string("tags/release/before/not-a-cursor")}) {
      const auto url = sourceUrl("example", kind, ref);
      const auto newest = parseHttpRoute(url);
      check(url.ends_with(':') && newest.ref == ref && newest.cursor.empty(),
            "history preserves cursor-shaped ref names");
      const auto older = parseHttpRoute(url + "/before/" + sha256);
      check(older.ref == ref && older.cursor == sha256,
            "paging suffix follows the ref boundary without changing identity");
    }
  }
  check(sourceUrl("example", "calendar", "heads/main") == project + "calendar/heads/main" &&
        sourceUrl("example", "commits", "tags/v1") == project + "commits/tags/v1",
        "common unambiguous route spellings stay compatible");
  for (const auto& suffix : {std::string("calendar/heads/main:/2024/13"),
                            std::string("calendar/heads/main:/2024/02/extra"),
                            std::string("commits/heads/main:/before/not-an-id"),
                            std::string("commits/heads/main::/before/") + sha}) {
    check(parseHttpRoute(project + suffix).kind == RouteKind::kNotFound,
          "explicit ref boundaries do not admit malformed route suffixes");
  }
  for (const auto& suffix : std::vector<std::string>{"tree/main:a/../b", "tree/main:./b", "tree/main:a//b", "tree/main:a/",
      "tree/-main:a", "tree/heads/-main:a", "tree/.hidden:a", "tree/main:a:b", "tree/main:a%2Fb", "tree/main:a%00b",
      "blob/main:", "raw/main:a", "commit/abc123", "commit/" + std::string(40, 'A'), "commits/main/before/abc123",
      "day/main/2023-02-29", "day/main/2100-02-29", "day/main/2026-13-01", "calendar/main/2026/13",
      "tree/main:" + std::string(300, 'x'), "tree/" + std::string(300, 'x') + ":a", "tree/main:a?b", "tree/main:a#b"}) {
    check(parseHttpRoute(project + suffix).kind == RouteKind::kNotFound, "invalid route rejected: " + suffix);
  }
  for (const std::string_view invalid : {"/project/%65xample", "/project/../tree/main:", "/project/example/", "/unknown", "//"}) {
    check(parseHttpRoute(invalid).kind == RouteKind::kNotFound, "invalid project route rejected");
  }
  std::string deep_path;
  for (std::size_t index = 0; index < kMaximumRoutePathDepth; ++index) deep_path += (index == 0 ? "a" : "/a");
  check(parseHttpRoute(project + "tree/main:" + deep_path).kind == RouteKind::kTree, "maximum tree depth accepted");
  check(parseHttpRoute(project + "tree/main:" + deep_path + "/a").kind == RouteKind::kNotFound, "excess tree depth rejected");
  check(parseReadOnlyHttpRequest("GET " + project + "blob/main:" + encoded + " HTTP/1.1\r\nHost: localhost\r\n\r\n").has_value(),
        "HTTP accepts valid escaped browsing route");
  check(!parseReadOnlyHttpRequest("GET " + project + "blob/main:a%2Fb HTTP/1.1\r\nHost: localhost\r\n\r\n"),
        "HTTP rejects noncanonical escaped route");

  // FEAT-01..FEAT-04 routes: history, blame, compare, bidirectional /after/<oid>, search
  {
    const auto hist = parseHttpRoute(project + "history/main:src/app.cpp");
    check(hist.kind == RouteKind::kHistory && hist.ref == "main" && hist.path == "src/app.cpp" && hist.cursor.empty(),
          "file history route parses ref and path");
    const auto hist_before = parseHttpRoute(project + "history/main:src/app.cpp/before/" + sha);
    check(hist_before.kind == RouteKind::kHistory && hist_before.path == "src/app.cpp" &&
          hist_before.cursor == sha && !hist_before.cursor_after,
          "file history /before/<oid> route parses cursor");
    const auto hist_after = parseHttpRoute(project + "history/main:src/app.cpp/after/" + sha256);
    check(hist_after.kind == RouteKind::kHistory && hist_after.path == "src/app.cpp" &&
          hist_after.cursor == sha256 && hist_after.cursor_after,
          "file history /after/<oid> route parses forward cursor");
    check(parseHttpRoute(project + "history/main:a/../b").kind == RouteKind::kNotFound &&
          parseHttpRoute(project + "history/-bad:src/app.cpp").kind == RouteKind::kNotFound,
          "history route rejects path traversal and invalid refs");

    const auto blame = parseHttpRoute(project + "blame/heads/main:src/app.cpp");
    check(blame.kind == RouteKind::kBlame && blame.ref == "heads/main" && blame.path == "src/app.cpp",
          "blame route parses ref and path");
    check(parseHttpRoute(project + "blame/main:").kind == RouteKind::kNotFound &&
          parseHttpRoute(project + "blame/main:../secret").kind == RouteKind::kNotFound,
          "blame route rejects empty path and traversal");

    const auto cmp1 = parseHttpRoute(project + "compare/v1.0.0...main");
    check(cmp1.kind == RouteKind::kCompare && cmp1.ref == "v1.0.0" && cmp1.cursor == "main",
          "compare route parses base and head refs");
    const auto cmp2 = parseHttpRoute(project + "compare/feature%2Ftest...heads/main");
    check(cmp2.kind == RouteKind::kCompare && cmp2.ref == "feature/test" && cmp2.cursor == "heads/main",
          "compare route accepts encoded slash-bearing branch names");
    check(parseHttpRoute(project + "compare/...main").kind == RouteKind::kNotFound &&
          parseHttpRoute(project + "compare/main...").kind == RouteKind::kNotFound &&
          parseHttpRoute(project + "compare/a...b...c").kind == RouteKind::kNotFound,
          "compare route rejects malformed ranges");

    const auto commits_after = parseHttpRoute(project + "commits/heads/main/after/" + sha);
    check(commits_after.kind == RouteKind::kCommits && commits_after.ref == "heads/main" &&
          commits_after.cursor == sha && commits_after.cursor_after,
          "commits /after/<oid> parses forward paging cursor");
    const auto commits_colon_after = parseHttpRoute(project + "commits/heads/topic/after/" + sha + ":/after/" + sha256);
    check(commits_colon_after.kind == RouteKind::kCommits && commits_colon_after.ref == "heads/topic/after/" + sha &&
          commits_colon_after.cursor == sha256 && commits_colon_after.cursor_after,
          "explicit ref boundary preserves /after/-shaped branch names");

    const auto search_bare = parseHttpRoute(project + "search");
    check(search_bare.kind == RouteKind::kSearch && search_bare.ref.empty() && search_bare.query.empty(),
          "bare search endpoint parses");
    const auto search_q = parseHttpRoute(project + "search/heads/main:" + encodeRouteToken("-e foo/bar:baz"));
    check(search_q.kind == RouteKind::kSearch && search_q.ref == "heads/main" && search_q.query == "-e foo/bar:baz",
          "canonical search route decodes literal query containing flags, spaces, slashes, and colons");
    const auto req_search = parseReadOnlyHttpRequest("GET " + project + "search?ref=heads%2Fmain&q=hello+world HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(req_search.has_value() && req_search->target == project + "search" &&
          parseQueryParameter(req_search->query_string, "ref") == "heads/main" &&
          parseQueryParameter(req_search->query_string, "q") == "hello world",
          "HTTP request preserves query string for search form redirect");

    // FEAT-05: archive route, HTTP byte range parsing, keep-alive detection
    const auto arch_gz = parseHttpRoute(project + "archive/heads/main.tar.gz");
    check(arch_gz.kind == RouteKind::kArchive && arch_gz.ref == "heads/main" && arch_gz.path == "tar.gz",
          "archive .tar.gz route parses ref and format");
    const auto arch_tar = parseHttpRoute(project + "archive/" + sha + ".tar");
    check(arch_tar.kind == RouteKind::kArchive && arch_tar.ref == sha && arch_tar.path == "tar",
          "archive .tar route parses commit OID and format");
    check(parseHttpRoute(project + "archive/main.zip").kind == RouteKind::kNotFound &&
          parseHttpRoute(project + "archive/.tar.gz").kind == RouteKind::kNotFound,
          "unsupported archive formats and empty refs rejected");

    const auto r1 = parseHttpByteRange("bytes=0-9", 100);
    check(r1.has_value() && r1->satisfiable && r1->start == 0 && r1->end == 9, "basic byte range");
    const auto r2 = parseHttpByteRange("bytes=50-", 100);
    check(r2.has_value() && r2->satisfiable && r2->start == 50 && r2->end == 99, "open-ended byte range");
    const auto r3 = parseHttpByteRange("bytes=-10", 100);
    check(r3.has_value() && r3->satisfiable && r3->start == 90 && r3->end == 99, "suffix byte range");
    const auto r4 = parseHttpByteRange("bytes=90-500", 100);
    check(r4.has_value() && r4->satisfiable && r4->start == 90 && r4->end == 99, "clamped end byte range");
    const auto r5 = parseHttpByteRange("bytes=100-110", 100);
    check(r5.has_value() && !r5->satisfiable, "out-of-bounds byte range is unsatisfiable (416)");
    const auto r6 = parseHttpByteRange("bytes=0-1, 4-5", 100);
    check(!r6.has_value(), "multi-range falls back to full 200 OK");
    const auto r7 = parseHttpByteRange("bytes=abc-def", 0);
    check(!r7.has_value(), "malformed range on 0-byte file falls back to 200 OK instead of 416");
    const auto r8 = parseHttpByteRange("bytes=10-5", 100);
    check(!r8.has_value(), "inverted range falls back to 200 OK");
    const auto r9 = parseHttpByteRange("bytes=0-0", 0);
    check(r9.has_value() && !r9->satisfiable, "valid range on 0-byte file is unsatisfiable (416)");
    const auto req_ka = parseReadOnlyHttpRequest("GET / HTTP/1.1\r\nHost: localhost\r\nRange: bytes=0-4\r\n\r\n");
    check(req_ka.has_value() && req_ka->range == "bytes=0-4" && httpKeepAliveRequested(*req_ka),
          "HTTP/1.1 defaults to keep-alive and captures Range header");
    const auto req_close = parseReadOnlyHttpRequest("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    check(req_close.has_value() && !httpKeepAliveRequested(*req_close), "Connection: close disables keep-alive");
  }

  const auto formatting = renderMarkdown("# Hello, world!\n\nA *small* **bold** ***both*** and `a < b` paragraph.  \nNext\\\nline.\n\n---\n\n# Hello, world!\n", root_context);
  check(contains(formatting, "<h1 id=\"hello-world\">Hello, world!</h1>") && contains(formatting, "id=\"hello-world-1\""),
        "headings have stable distinct anchors");
  const auto colliding_headings = renderMarkdown("# Intro\n# Intro\n# Intro-1\n# Intro\n# Intro-2\n", root_context);
  for (const auto* anchor : {"intro", "intro-1", "intro-1-1", "intro-2", "intro-2-1"}) {
    const std::string attribute = std::string("id=\"") + anchor + "\"";
    const auto first = colliding_headings.find(attribute);
    check(first != std::string::npos && colliding_headings.find(attribute, first + attribute.size()) == std::string::npos,
          "generated suffixes cannot collide with later literal heading names");
  }
  check(contains(renderMarkdown("# Intro-1\n# Intro\n# Intro\n", root_context), "id=\"intro-2\""),
        "heading suffixes skip IDs already occupied by earlier literal names");
  const auto linked_headings = renderMarkdown(
      "## [Install](setup.md)\n## **Read** `the code`\n## ![Build status](badge.svg)\n## A & B\n", root_context);
  check(contains(linked_headings, "id=\"install\"") && !contains(linked_headings, "id=\"installsetupmd\"") &&
        contains(linked_headings, "id=\"read-the-code\"") && contains(linked_headings, "id=\"build-status\"") &&
        contains(linked_headings, "id=\"a-b\""),
        "heading anchors use visible link labels, code, image alternative text, and decoded entities");
  check(contains(formatting, "<em>small</em>") && contains(formatting, "<strong>bold</strong>") &&
        contains(formatting, "<em><strong>both</strong></em>") && contains(formatting, "<code>a &lt; b</code>"),
        "inline emphasis and code supported");
  check(contains(formatting, "paragraph.<br>\nNext<br>\nline.") && contains(formatting, "<hr>"), "both hard break forms and thematic break");
  check(contains(renderMarkdown("**bold *inside*** and *italic **inside***", root_context),
        "<strong>bold <em>inside</em></strong> and <em>italic <strong>inside</strong></em>"), "nested emphasis delimiters");
  check(contains(renderMarkdown("foo_bar_baz", root_context), "foo_bar_baz"), "intraword underscores stay literal");
  check(contains(renderMarkdown("`` a ` b ``", root_context), "<code>a ` b</code>"), "multi-backtick inline code");

  const auto code = renderMarkdown("```cpp\n<script>\n  two\n```\n\n~~~evil\"attr\n&hello\n~~~\n\n    a\n    b\n", root_context);
  check(contains(code, "<pre><code class=\"language-cpp\">&lt;script&gt;\n  two\n</code></pre>"), "fenced code keeps newlines and indentation");
  check(renderMarkdown("```cpp\nint x = 1; // c\n```\n", root_context) ==
            "<pre><code class=\"language-cpp\"><span class=\"hl-k\">int</span> x = <span class=\"hl-n\">1</span>; <span class=\"hl-c\">// c</span>\n</code></pre>\n",
        "a fence whose info string names a language is highlighted");
  check(renderMarkdown("```cobol\nMOVE 1 TO X.\n```\n", root_context) ==
            "<pre><code class=\"language-cobol\">MOVE 1 TO X.\n</code></pre>\n",
        "a fence naming an unknown language stays plain");
  check(renderMarkdown("```yaml\n# c\nkey: \"v\"\n```\n", root_context) ==
            "<pre><code class=\"language-yaml\"><span class=\"hl-c\"># c</span>\n<span class=\"hl-a\">key</span>: <span class=\"hl-s\">&quot;v&quot;</span>\n</code></pre>\n",
        "YAML fences are highlighted with escaped quotes");
  check(!contains(code, "class=\"language-evil") && contains(code, "&amp;hello"), "unsafe fence info ignored");
  check(contains(code, "<pre><code>a\nb\n</code></pre>"), "indented code block");
  const auto quote = renderMarkdown("> quoted **word**  \n> next\n>\n> - a\n> - b\n", root_context);
  check(contains(quote, "<blockquote>") && contains(quote, "<strong>word</strong><br>") && contains(quote, "<ul>"), "nested quoted blocks and hard breaks");
  const auto lists = renderMarkdown("3. three\n4. four\n   - nested\n     - deep\n", root_context);
  check(contains(lists, "<ol start=\"3\">") && std::count(lists.begin(), lists.end(), '<') >= 12 && contains(lists, "deep"), "ordered and nested unordered lists");

  const auto safe = renderMarkdown("<script>alert('x')</script>\n\n<img src=x onerror=evil>\n\n[bad](javascript:alert(1)) ![bad](data:image/svg+xml,x)\n[bad](JaVaScRiPt:alert)\n[good](https://example.test/?a=1&b=2 \"title\")\n<https://example.test/> <person@example.test>\n", root_context);
  check(!contains(safe, "<script>") && !contains(safe, "<img src=x") && contains(safe, "&lt;script&gt;"), "raw HTML is text");
  check(!contains(safe, "href=\"javascript:") && !contains(safe, "href=\"JaVa") && !contains(safe, "src=\"data:"), "active URL schemes blocked");

  // The attribute-free HTML allow-list: inline tags balance within their
  // paragraph, anything with attributes or another name stays text, and a
  // <details> block wraps Markdown until its closing line.
  const auto tags = renderMarkdown("Press <kbd>Ctrl</kbd>+<kbd>C</kbd>, H<sub>2</sub>O, x<sup>2</sup>, <mark>hot</mark>,\n"
                                   "<ins>new</ins> <small>fine</small> a<br>b<br/>c<br />d<wbr>e\n\n"
                                   "<kbd class=\"x\">k</kbd> <KBD>u</KBD> <span>s</span> </sub> <kbd>open\n\nafter\n",
                                   root_context);
  check(contains(tags, "<kbd>Ctrl</kbd>+<kbd>C</kbd>") && contains(tags, "H<sub>2</sub>O") && contains(tags, "x<sup>2</sup>") &&
            contains(tags, "<mark>hot</mark>") && contains(tags, "<ins>new</ins>") && contains(tags, "<small>fine</small>") &&
            contains(tags, "a<br>b<br>c<br>d<wbr>e"),
        "allowed inline tags render");
  check(contains(tags, "&lt;kbd class=&quot;x&quot;&gt;k") && contains(tags, "&lt;KBD&gt;u&lt;/KBD&gt;") &&
            contains(tags, "&lt;span&gt;s&lt;/span&gt;") && contains(tags, "&lt;/sub&gt;"),
        "attributes, other spellings, other tags, and stray closers stay text");
  check(contains(tags, "<kbd>open</kbd></p>") && contains(tags, "<p>after</p>"), "an open tag is closed at the end of its paragraph");
  const auto details = renderMarkdown("<details>\n<summary>More <kbd>x</kbd></summary>\n\nInside **bold**.\n\n"
                                      "<details open>\n\n```text\n</details>\n```\n\n</details>\n</details>\n\nOutside\n",
                                      root_context);
  check(details == "<details><summary>More <kbd>x</kbd></summary>\n<p>Inside <strong>bold</strong>.</p>\n"
                   "<details open>\n<pre><code class=\"language-text\">&lt;/details&gt;\n</code></pre>\n</details>\n</details>\n"
                   "<p>Outside</p>\n",
        "details nest, take a summary, and skip fenced closers: " + details);
  const auto unclosed = renderMarkdown("<details>\n\ntext\n", root_context);
  check(contains(unclosed, "&lt;details&gt;") && !contains(unclosed, "<details>"), "an unclosed details stays text");
  check(contains(renderMarkdown("<details onclick=x>\n\n</details>\n", root_context), "&lt;details onclick=x&gt;"),
        "a details opener with attributes stays text");
  check(contains(safe, "href=\"https://example.test/?a=1&amp;b=2\" title=\"title\"") &&
        contains(safe, "href=\"mailto:person@example.test\""), "safe links, titles, and autolinks");
  check(renderMarkdown("<!-- header comment -->\n\nbefore <!-- hidden -->after", root_context) ==
            "<p>before after</p>\n", "HTML comments disappear without creating empty paragraphs");
  const auto comment_blocks = renderMarkdown(
      "<!-- hidden\n\n# hidden heading\n\n```\nhidden fence\n\n--> recovered\n\n# End\n",
      root_context);
  check(contains(comment_blocks, "recovered") &&
        contains(comment_blocks, "id=\"end\"") && !contains(comment_blocks, "hidden") &&
        !contains(comment_blocks, "<pre>"), "multiline comments suppress Markdown-looking blocks until closing");
  check(renderMarkdown("before <!-- not closed\n\n# shown", root_context) ==
            "<p>before &lt;!-- not closed</p>\n<h1 id=\"shown\">shown</h1>\n",
        "a comment that does not end in its paragraph is text and hides nothing after it");
  const auto comment_code = renderMarkdown(
      "`<!-- inline -->` and ``a ` <!-- long --> b``\n\n"
      "```html\n<!-- fenced -->\n```\n\n"
      "    <!-- indented -->\n\n"
      "> ```\n> <!-- nested fence -->\n> ```\n\n"
      "\\<!-- escaped -->\n\n<script>still escaped</script>", root_context);
  for (const auto* marker : {"inline", "long", "fenced", "indented", "nested fence", "escaped"})
    check(contains(comment_code, std::string("&lt;!-- ") + marker + " --&gt;"),
          "comments inside code and escaped comment syntax remain visible");
  check(contains(comment_code, "&lt;script&gt;still escaped&lt;/script&gt;") &&
        !contains(comment_code, "<script>"), "comment hiding does not enable raw HTML");
  check(contains(renderMarkdown("# Install <!-- hidden -->\n\n[Install](#install)", root_context),
                 "id=\"install\""), "hidden heading comments do not alter heading anchors");
  check(renderMarkdown("<!--" + std::string(kMaximumMarkdownInputBytes - 4, 'x'), root_context).empty(),
        "maximum-size unterminated comment stays within the existing work and output bounds");
  const auto relative = renderMarkdown("[guide](../guide.md#install) ![Diagram](../img/flow.svg) [root](/README.md) [folder](../) [anchor](#a%20b) [escape](../../../secret) [quoted](<space name.md>)", directory_context);
  check(contains(relative, "/blob/" + sha + ":docs/guide.md#install"), "relative link uses resolved commit and README directory");
  check(contains(relative, "src=\"/project/example/raw/" + sha + ":docs/img/flow.svg\""), "SVG stays an img using the raw route");
  check(contains(relative, "/blob/" + sha + ":README.md") && contains(relative, "/tree/" + sha + ":docs"), "root-relative and directory links rewritten");
  check(contains(relative, "href=\"#a%20b\"") && contains(relative, "space%20name.md"), "fragment and filename escaping");
  check(!contains(relative, "href=\"/project/example/blob/" + sha + ":secret"), "relative links cannot traverse above repository root");
  const LinkContext branch_context{"example", sha, "docs/tutorials", "heads/feature/guide"};
  const auto branch_links = renderMarkdown("[guide](../guide.md#install) [folder](../) ![Diagram](../img/flow.svg)", branch_context);
  check(contains(branch_links, "href=\"/project/example/blob/heads/feature/guide:docs/guide.md#install\"") &&
        contains(branch_links, "href=\"/project/example/tree/heads/feature/guide:docs\""),
        "relative document and folder links retain the selected branch identity");
  check(contains(branch_links, "src=\"/project/example/raw/" + sha + ":docs/img/flow.svg\""),
        "images stay at the immutable content snapshot when document links retain their branch");
  const LinkContext tag_context{"example", sha, "", "tags/release/v1"};
  check(contains(renderMarkdown("[guide](docs/guide.md#install)", tag_context),
                 "href=\"/project/example/blob/tags/release/v1:docs/guide.md#install\""),
        "relative documentation links preserve an explicit tag identity and heading fragment");
  check(!contains(renderMarkdown("[bad](//evil.test/a) [bad](?b=c)", root_context), "<a "), "a target with no path of its own remains text");
  check(contains(renderMarkdown("[page](a.md?plain=1#b)", root_context), "href=\"/project/example/blob/" + sha + ":a.md#b\""),
        "a file of the repository is linked without the query it was written with");
  const auto table = renderMarkdown("| Name | Value |\n| :--- | ---: |\n| **one** | `x\\|y` |\n| a\\|b | 2 |\n", root_context);
  check(contains(table, "<table><thead>") && contains(table, "class=\"align-right\"") &&
        contains(table, "<code>x|y</code>") && contains(table, "a|b"), "pipe table cells, alignment, code and escaped pipes");

  std::string nested;
  for (std::size_t index = 0; index < kMaximumMarkdownDepth + 4; ++index) nested += "> ";
  nested += "<script>deep</script>";
  const auto bounded = renderMarkdown(nested, root_context);
  check(!contains(bounded, "<script>") && contains(bounded, "&lt;script&gt;deep"), "excess nesting becomes escaped text");
  bool input_limited = false;
  try { static_cast<void>(renderMarkdown(std::string(kMaximumMarkdownInputBytes + 1, 'a'), root_context)); }
  catch (const std::length_error&) { input_limited = true; }
  check(input_limited, "input size cap is enforced");
  bool output_limited = false;
  std::string large_output;
  while (large_output.size() + 2 <= kMaximumMarkdownInputBytes) large_output += "#\n";
  try { static_cast<void>(renderMarkdown(large_output, root_context)); }
  catch (const std::length_error&) { output_limited = true; }
  check(output_limited, "output size cap is enforced");
  check(renderMarkdown(std::string(10000, '['), root_context) == "<p>" + std::string(10000, '[') + "</p>\n",
        "delimiters that never match cost no more than other text");
  check(renderMarkdown(std::string(kMaximumMarkdownInputBytes, 'a'), root_context).size() <= kMaximumMarkdownOutputBytes,
        "maximum-size ordinary Markdown remains renderable");
}

// GitHub-flavoured extensions: alerts, task lists, strikethrough, the heading
// outline, and front matter.
void testMarkdownExtensions() {
  using namespace ckgit;
  const LinkContext ctx{"example", std::string(40, 'a'), ""};

  struct Alert { const char* marker; const char* kind; const char* title; };
  for (const Alert& alert : {Alert{"NOTE", "note", "Note"}, Alert{"TIP", "tip", "Tip"},
                             Alert{"IMPORTANT", "important", "Important"}, Alert{"WARNING", "warning", "Warning"},
                             Alert{"CAUTION", "caution", "Caution"}}) {
    const auto html = renderMarkdown(std::string("> [!") + alert.marker + "]\n> Body **text**\n", ctx);
    check(html == std::string("<div class=\"alert alert-") + alert.kind + "\"><p class=\"alert-title\">" + alert.title +
                      "</p>\n<p>Body <strong>text</strong></p>\n</div>\n",
          std::string("alert kind ") + alert.marker);
  }
  check(renderMarkdown("> [!NOTE] extra\n> more\n", ctx) == "<blockquote>\n<p>[!NOTE] extra\nmore</p>\n</blockquote>\n",
        "a marker with text after it on the same line is an ordinary blockquote");
  check(renderMarkdown("> [!note]\n> body\n", ctx) == "<blockquote>\n<p>[!note]\nbody</p>\n</blockquote>\n",
        "a lowercase marker is an ordinary blockquote");
  check(renderMarkdown("> [!NOTE]\n", ctx) == "<blockquote>\n<p>[!NOTE]</p>\n</blockquote>\n",
        "a marker with nothing below it is an ordinary blockquote");
  check(renderMarkdown("> [!TIP]\n> > inner\n", ctx) ==
            "<div class=\"alert alert-tip\"><p class=\"alert-title\">Tip</p>\n<blockquote>\n<p>inner</p>\n</blockquote>\n</div>\n",
        "a quote nests inside an alert as a plain blockquote");
  check(renderMarkdown("> [!WARNING]  \n>\n> - a\n> - b\n", ctx) ==
            "<div class=\"alert alert-warning\"><p class=\"alert-title\">Warning</p>\n<ul>\n<li>a\n</li>\n<li>b\n</li>\n</ul>\n</div>\n",
        "trailing spaces after the marker and a blank quoted line are fine");

  check(renderMarkdown("- [ ] open\n- [x] done\n- [X] also\n- plain\n", ctx) ==
            "<ul class=\"contains-task-list\">\n"
            "<li class=\"task-list-item\"><input type=\"checkbox\" disabled> open\n</li>\n"
            "<li class=\"task-list-item\"><input type=\"checkbox\" disabled checked> done\n</li>\n"
            "<li class=\"task-list-item\"><input type=\"checkbox\" disabled checked> also\n</li>\n"
            "<li>plain\n</li>\n</ul>\n",
        "task items unchecked, checked either way, mixed with a plain item");
  check(renderMarkdown("- [ ] a\n\n  second\n", ctx) ==
            "<ul class=\"contains-task-list\">\n<li class=\"task-list-item\"><p><input type=\"checkbox\" disabled> a</p>\n<p>second</p>\n</li>\n</ul>\n",
        "a loose task item keeps its checkbox inside the first paragraph");
  check(renderMarkdown("- [ ] first\n  second\n", ctx) ==
            "<ul class=\"contains-task-list\">\n<li class=\"task-list-item\"><input type=\"checkbox\" disabled> first\nsecond\n</li>\n</ul>\n",
        "a task item's paragraph may continue on the next line");
  check(renderMarkdown("- [ ] parent\n  - [x] child\n", ctx) ==
            "<ul class=\"contains-task-list\">\n<li class=\"task-list-item\"><input type=\"checkbox\" disabled> parent\n"
            "<ul class=\"contains-task-list\">\n<li class=\"task-list-item\"><input type=\"checkbox\" disabled checked> child\n</li>\n</ul>\n"
            "</li>\n</ul>\n",
        "task lists nest");
  check(contains(renderMarkdown("1. [ ] one\n2. [x] two\n", ctx), "<ol class=\"contains-task-list\">\n<li class=\"task-list-item\">"),
        "ordered lists carry task items too");
  const auto literal = renderMarkdown("- [ ]\n- [ ]x\n- text [ ] mid\n- [ ] # not a heading\n- [y] no\n", ctx);
  check(!contains(literal, "checkbox") && !contains(literal, "contains-task-list") && contains(literal, "<li>[ ]\n</li>") &&
            contains(literal, "<li>[ ]x\n</li>") && contains(literal, "text [ ] mid") &&
            contains(literal, "<li>[ ] # not a heading\n</li>") && contains(literal, "<li>[y] no\n</li>"),
        "brackets that are not a task marker followed by text stay literal");

  check(renderMarkdown("~~gone~~ and ~~ a~~ and ~a~ and ~~x~~~", ctx) ==
            "<p><del>gone</del> and ~~ a~~ and ~a~ and ~~x~~~</p>\n",
        "double tildes strike through; whitespace inside, single and triple tildes stay text");
  check(renderMarkdown("~~[link](https://example.test/)~~ **~~x~~** `~~code~~` \\~~no~~", ctx) ==
            "<p><del><a href=\"https://example.test/\">link</a></del> <strong><del>x</del></strong> <code>~~code~~</code> ~~no~~</p>\n",
        "strikethrough wraps links, nests in emphasis, and yields to code spans and escapes");

  std::vector<MarkdownHeading> outline{{9, "stale", "stale"}};
  const auto outlined = renderMarkdown(
      "# Top\n\n## **Read** `the code`\n\n> ### Quoted\n\n- ### Listed\n\n> [!NOTE]\n> #### Alerted\n\n## Top\n\n## A & B <!-- c -->\n",
      ctx, &outline);
  check(outline.size() == 4, "the outline is replaced and lists top-level headings only");
  check(outline[0].level == 1 && outline[0].id == "top" && outline[0].text == "Top", "outline entry 1");
  check(outline[1].level == 2 && outline[1].id == "read-the-code" && outline[1].text == "Read the code",
        "outline text is the heading's plain text");
  check(outline[2].level == 2 && outline[2].id == "top-1" && outline[2].text == "Top", "outline ids are the deduplicated HTML ids");
  check(outline[3].level == 2 && outline[3].id == "a-b" && outline[3].text == "A & B", "outline text has entities decoded and comments removed");
  check(contains(outlined, "id=\"quoted\"") && contains(outlined, "id=\"listed\"") && contains(outlined, "id=\"alerted\""),
        "nested headings still get ids in the HTML");

  const std::string doc =
      "---\ntitle: \"A \\\"quoted\\\" title\"\ndescription: 'it''s'  # comment\nnav_order: 3\n\n# a comment line\n"
      "tags:\n  - a\nnav_exclude: true\n---\n# Body\n";
  const auto front = splitFrontMatter(doc);
  check(front.has_value() && front->error.empty(), "a valid block splits without an error");
  check(front->entries.size() == 4 && front->entries[0].first == "title" && front->entries[0].second == "A \"quoted\" title" &&
            front->entries[1].first == "description" && front->entries[1].second == "it's" &&
            front->entries[2].first == "nav_order" && front->entries[2].second == "3" &&
            front->entries[3].first == "nav_exclude" && front->entries[3].second == "true",
        "scalar entries in file order, quoting and escapes decoded, a list-valued key left out");
  check(front->body_offset == doc.find("# Body") && markdownBody(doc) == "# Body\n" &&
            renderMarkdown(markdownBody(doc), ctx) == "<h1 id=\"body\">Body</h1>\n",
        "the body starts after the closing fence");
  check(markdownBody("---\nk: v\n...\nbody") == "body", "a `...` line closes front matter");
  check(markdownBody("---\r\nk: v\r\n---\r\nbody") == "body" && splitFrontMatter("---\r\nk: v\r\n---\r\n")->entries[0].second == "v",
        "CRLF line endings are accepted");
  const auto empty = splitFrontMatter("---\n---\nbody");
  check(empty && empty->entries.empty() && empty->error.empty() && empty->body_offset == 8, "an empty block is front matter");
  check(!splitFrontMatter("---\nk: v\n") && !splitFrontMatter("---\nk: v") && !splitFrontMatter("---") &&
            !splitFrontMatter("\n---\nk: v\n---\n") && !splitFrontMatter(" ---\nk: v\n---\n") && !splitFrontMatter("plain"),
        "no closing fence, or no opening fence on line 1, means no front matter");
  check(!splitFrontMatter("---\n\nSome text\n\n---\n") && contains(renderMarkdown(markdownBody("---\n\nSome text\n\n---\n"), ctx), "<hr>"),
        "a document that merely starts with a thematic break is all body");
  std::string many = "---\n";
  for (std::size_t index = 0; index < kMaximumFrontMatterLines; ++index) many += "k" + std::to_string(index) + ": v\n";
  const auto at_limit = splitFrontMatter(many + "---\n");
  check(at_limit && at_limit->error.empty() && at_limit->entries.size() == kMaximumFrontMatterLines,
        "a block of exactly the maximum number of lines is front matter");
  check(!splitFrontMatter(many + "extra: v\n---\n"), "one line more is not front matter");
  std::string big = "---\n";
  for (int index = 0; index < 200; ++index) big += "k" + std::to_string(index) + ": " + std::string(200, 'x') + "\n";
  check(!splitFrontMatter(big + "---\n"), "a block over 32 KiB is not front matter");
  const auto duplicate = splitFrontMatter("---\na: 1\na: 2\n---\nbody");
  check(duplicate && duplicate->entries.empty() && duplicate->error == "front matter: duplicate key 'a' (line 3)" &&
            markdownBody("---\na: 1\na: 2\n---\nbody") == "body",
        "a duplicate key is reported with the file's line number and the block still splits");
  const auto missing = splitFrontMatter("---\ntitle:\n---\n");
  check(missing && missing->error == "front matter: 'title' has no value (line 2)", "a key without a value is reported");
  check(splitFrontMatter("---\ntitle:\nx: 1\n---\n")->error == "front matter: 'title' has no value (line 2)",
        "a key without a value followed by another key is reported");
  check(splitFrontMatter("---\nk: 'open\n---\n")->error == "front matter: unterminated single-quoted scalar (line 2)",
        "YAML errors carry the front matter prefix and the file line");
  const auto long_value = splitFrontMatter("---\nk: " + std::string(kMaximumFrontMatterValueBytes + 1, 'v') + "\n---\n");
  check(long_value && long_value->entries.empty() && !long_value->error.empty(), "a value over its bound is an error");
  const auto long_key = splitFrontMatter("---\n" + std::string(kMaximumFrontMatterKeyBytes + 1, 'k') + ": v\n---\n");
  check(long_key && long_key->entries.empty() && contains(long_key->error, "a key is empty or too long (line 2)"),
        "a key over its bound is an error");
  check(isValidFrontMatterKey("nav_order") && isValidFrontMatterKey("pdf.theme-2") && isValidFrontMatterKey(std::string(kMaximumFrontMatterKeyBytes, 'k')) &&
            !isValidFrontMatterKey("") && !isValidFrontMatterKey(std::string(kMaximumFrontMatterKeyBytes + 1, 'k')) &&
            !isValidFrontMatterKey("a b") && !isValidFrontMatterKey("a:b") && !isValidFrontMatterKey("Grüße"),
        "a valid front matter key: 1 to 64 ASCII letters, digits, '.', '_' or '-'");
  check(splitFrontMatter("---\n- a\n- b\n---\n")->error == "front matter: a block mapping has no entries (line 2)",
        "a top-level list is an error, not body text");
  check(markdownBody("plain") == "plain", "a file without front matter is all body");

  // A pluggable resolver takes over relative targets (a static site maps
  // them itself); everything else is untouched.
  std::vector<std::pair<std::string, bool>> seen;
  LinkContext resolving{"example", std::string(40, 'a'), "docs"};
  resolving.resolver = [&seen](std::string_view target, bool image, std::size_t) -> std::optional<std::string> {
    seen.emplace_back(std::string(target), image);
    if (target == "missing.md") return std::nullopt;
    std::string upper(target);
    for (auto& byte : upper) byte = static_cast<char>(std::toupper(static_cast<unsigned char>(byte)));
    return upper;
  };
  const auto resolved = renderMarkdown(
      "[x](a/b.md#sec) ![i](img/p%20q.png \"t\") [m](missing.md) [h](https://example.test/x) [f](#only) "
      "[bad](a\\b) [q](a?b) [s](//x) ![g](#frag) <https://auto.test/> [e](mailto:a@example.test) [j](javascript:x)",
      resolving);
  check(contains(resolved, "href=\"A/B.MD#sec\""),
        "the resolver receives the decoded path without its fragment, which is appended to its answer");
  check(contains(resolved, "src=\"IMG/P Q.PNG\" title=\"t\" alt=\"i\""), "images reach the resolver decoded, flagged as images");
  check(contains(resolved, "[m](missing.md)") && !contains(resolved, "MISSING"), "nullopt from the resolver leaves the link as text");
  check(contains(resolved, "href=\"https://example.test/x\"") && contains(resolved, "href=\"#only\"") &&
            contains(resolved, "href=\"https://auto.test/\"") && contains(resolved, "href=\"mailto:a@example.test\""),
        "absolute URLs, pure fragments, autolinks and mail links bypass the resolver");
  check(contains(resolved, "[bad](a\\b)") && contains(resolved, "[s](//x)") &&
            contains(resolved, "![g](#frag)") && contains(resolved, "[j](javascript:x)"),
        "unsafe targets are rejected before the resolver sees them");
  check(contains(resolved, "<a href=\"A?b\">q</a>"), "a query is kept behind the resolver's answer");
  check(seen.size() == 4 && seen[0] == std::pair<std::string, bool>{"a/b.md", false} &&
            seen[1] == std::pair<std::string, bool>{"img/p q.png", true} && seen[2] == std::pair<std::string, bool>{"missing.md", false} &&
            seen[3] == std::pair<std::string, bool>{"a", false},
        "exactly the sanitised relative targets reach the resolver, in order");
  LinkContext standalone{};
  standalone.resolver = [](std::string_view target, bool, std::size_t) -> std::optional<std::string> {
    return std::string(target) + ".html";
  };
  check(renderMarkdown("[g](guide.md#top)", standalone) == "<p><a href=\"guide.md.html#top\">g</a></p>\n",
        "a resolver needs no project or commit identity");
  // An image may be a link's label: both targets resolve, the image keeps its
  // title and alternative text, and only the outer link is a link.
  check(renderMarkdown("[![tsp](assets/tsp.svg \"Tour\")](examples/tsp.md)", standalone) ==
            "<p><a href=\"examples/tsp.md.html\"><img src=\"assets/tsp.svg.html\" title=\"Tour\" alt=\"tsp\" loading=\"lazy\"></a></p>\n",
        "a linked image renders as an img inside the link");
  check(renderMarkdown("x [![a](i.svg)](p.md) y", standalone) ==
            "<p>x <a href=\"p.md.html\"><img src=\"i.svg.html\" alt=\"a\" loading=\"lazy\"></a> y</p>\n",
        "a linked image without a title sits inside running text");
  check(contains(renderMarkdown("| A | B |\n|---|---|\n| [![a](i.svg \"t\")](p.md)<br><small>note</small> | z |\n", standalone),
                 "<td class=\"align-left\"><a href=\"p.md.html\"><img src=\"i.svg.html\" title=\"t\" alt=\"a\" loading=\"lazy\"></a><br><small>note</small></td>"),
        "a linked image works in a table cell beside other inline markup");
  check(contains(renderMarkdown("[**see** ![a](i.svg)](p.md)", standalone),
                 "<a href=\"p.md.html\"><strong>see</strong> <img src=\"i.svg.html\" alt=\"a\" loading=\"lazy\"></a>"),
        "a label may mix text and an image");
  const auto unsafe_linked = renderMarkdown(
      "[![a](javascript:x)](p.md) [![b](i.svg)](javascript:y) [![c\"><script>](i.svg \"q\\\"><b>\")](p.md) "
      "[[inner](q.md)](p.md) [<https://auto.test/>](p.md)", standalone);
  check(contains(unsafe_linked, "<a href=\"p.md.html\">![a](javascript:x)</a>"),
        "an image with an unsafe source stays text inside the link");
  check(contains(unsafe_linked, "[![b](i.svg)](javascript:y)") && !contains(unsafe_linked, "href=\"javascript"),
        "an unsafe link around an image stays text, image included");
  check(contains(unsafe_linked, "title=\"q&quot;&gt;&lt;b&gt;\" alt=\"c&quot;&gt;&lt;script&gt;\"") && !contains(unsafe_linked, "<script>"),
        "a linked image's title and alternative text are escaped");
  check(contains(unsafe_linked, "[<a href=\"q.md.html\">inner</a>](p.md) <a href=\"p.md.html\">https://auto.test/</a>"),
        "links do not nest: an inner link wins over the one around it, an address in a label is its text");
  check(contains(renderMarkdown("# [![Logo](logo.svg)](index.md) Home\n", standalone), "<h1 id=\"logo-home\">"),
        "a heading's id uses a linked image's alternative text");
  check(contains(renderMarkdown("[g](guide.md)", ctx), "href=\"/project/example/blob/" + std::string(40, 'a') + ":guide.md\""),
        "without a resolver relative links are dashboard routes as before");

  // The resolver learns the source line each link is written on: inside a
  // paragraph spanning lines, a list item, a quote, a table row, a heading,
  // and counted from `first_line` when the text starts further down a file.
  std::vector<std::pair<std::string, std::size_t>> lines_seen;
  LinkContext locating{};
  locating.resolver = [&lines_seen](std::string_view target, bool, std::size_t line) -> std::optional<std::string> {
    lines_seen.emplace_back(std::string(target), line);
    return std::nullopt;
  };
  static_cast<void>(renderMarkdown("# Title [h](head.md)\n"
                                   "\n"
                                   "Some text\n"
                                   "then [p1](p1.md) and\n"
                                   "later [p2](p2.md) [p3](p3.md).\n"
                                   "\n"
                                   "- item\n"
                                   "  continued [li](li.md)\n"
                                   "\n"
                                   "> quoted\n"
                                   "> [q](q.md)\n"
                                   "\n"
                                   "| a | b |\n"
                                   "|---|---|\n"
                                   "| [t](t.md) | x |\n"
                                   "\n"
                                   "[p1](p1.md) again\n",
                                   locating));
  const std::vector<std::pair<std::string, std::size_t>> expected_lines{
      {"head.md", 1}, {"p1.md", 4}, {"p2.md", 5}, {"p3.md", 5}, {"li.md", 8},
      {"q.md", 11},   {"t.md", 15}, {"p1.md", 17}};
  check(lines_seen == expected_lines, "every link reaches the resolver with its source line");
  lines_seen.clear();
  locating.first_line = 4;
  static_cast<void>(renderMarkdown("a\n[l](l.md)\n", locating));
  check(lines_seen.size() == 1 && lines_seen[0].second == 5, "lines count from first_line");

  // WEB-14, WEB-20, WEB-21 regressions.
  const auto non_numeric_cal = parseHttpRoute("/project/example/calendar/feature/docs/en");
  check(non_numeric_cal.kind == RouteKind::kCalendar && non_numeric_cal.ref == "feature/docs/en" &&
            non_numeric_cal.year == 0 && non_numeric_cal.month == 0,
        "WEB-14: non-numeric /XXXX/YY branch works in calendar route");
  check(renderMarkdown("`foo\\` and *a `*` b* and ~~c `~~` d~~", standalone) ==
            "<p><code>foo\\</code> and <em>a <code>*</code> b</em> and <del>c <code>~~</code> d</del></p>\n",
        "WEB-20: CommonMark verbatim code spans and delimiter skipping");
  check(contains(renderMarkdown("[`a]` b](guide.md)", standalone), "<a href=\"guide.md.html\"><code>a]</code> b</a>"),
        "WEB-20: link label skips ] inside code span");
  const auto nested_container = renderMarkdown(":::: note Outer\n::: tip Inner\nInside\n:::\nStill outer\n::::\n", standalone);
  check(contains(nested_container, "Still outer") && contains(nested_container, "alert-tip"),
        "WEB-21: inner ::: does not prematurely close outer ::::");
  const auto tab_no_link = renderMarkdown("::: tabs\n== [click](guide.md)\nBody\n:::\n", standalone);
  check(contains(tab_no_link, "<label class=\"tab-label\"") && !contains(tab_no_link, "<a href="),
        "WEB-21: ::: tabs label does not nest <a> inside <label>");
  const auto unclosed_title = renderMarkdown("::: note Title <!-- unclosed\nBody stays visible\n:::\n", standalone);
  check(contains(unclosed_title, "Body stays visible"),
        "WEB-20: unclosed comment in container title does not swallow body");
}
