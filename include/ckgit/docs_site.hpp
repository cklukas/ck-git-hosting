// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ckgit/docs_files.hpp"
#include "ckgit/docs_i18n.hpp"

namespace ckgit {

// The model behind a `ckdocs` documentation site: which Markdown files of a
// repository are pages, what each is called, how they are ordered and
// grouped into tabs, and where each lands in the output. Rendering (WP5)
// builds on this without touching the disk here; loadDocsSite only reads.

inline constexpr std::size_t kMaximumDocsPages = 4096;
inline constexpr std::size_t kMaximumDocsNavDepth = 4;     // tab = 1, groups below it
inline constexpr std::size_t kMaximumDocsNavEntries = 4096;
inline constexpr std::size_t kMaximumDocsLinks = 8;
inline constexpr std::size_t kMaximumDocsExcludes = 64;
inline constexpr std::size_t kMaximumDocsPublished = 64;
inline constexpr std::size_t kMaximumDocsForeignFrontMatterKeys = 32;
inline constexpr std::size_t kMaximumDocsConfigBytes = 64 * 1024;
inline constexpr std::size_t kMaximumDocsTitleBytes = 128;
inline constexpr std::size_t kMaximumDocsTextBytes = 1024;  // description, footer, a foreign front matter value
inline constexpr std::size_t kMaximumDocsUrlBytes = 1024;
inline constexpr std::size_t kMaximumDocsSites = 8;
inline constexpr std::size_t kMaximumDocsSiteIdBytes = 32;
inline constexpr std::size_t kMinimumDocsSelectorIconSize = 12;
inline constexpr std::size_t kMaximumDocsSelectorIconSize = 48;
inline constexpr std::size_t kMaximumDocsLocales = 16;
inline constexpr std::size_t kMaximumDocsPageTags = 32;      // tags (and keywords) on one page
inline constexpr std::size_t kMaximumDocsTagBytes = 64;
inline constexpr std::size_t kMaximumDocsHeroActions = 8;   // buttons in a landing page's hero
inline constexpr std::size_t kMaximumDocsRedirects = 4096;   // of a site, in ckdocs.yml
inline constexpr std::size_t kMaximumDocsPageRedirects = 32;  // redirect_from of one page
inline constexpr std::size_t kMaximumDocsPageScripts = 16;    // script / scripts of one page
// A page's menus list every page of the site up to this many entries. Beyond
// it they are cut down to what leads on from the page, or else the menus of a
// site of n pages would hold n * n links.
inline constexpr std::size_t kDocsFullMenuEntries = 256;
inline constexpr std::size_t kMaximumDocsFeatures = 16;      // cards on a landing page

struct DocsLink {
  std::string title;
  std::string url;  // http(s) or mailto
  std::string icon = {};  // optional built-in icon: github; title remains the accessible name
};

struct DocsSelectorLink {
  std::string title;
  std::string url;   // absolute http(s) URL
  std::string icon;  // optional portal-root-relative image asset
};

struct DocsSelectorConfig {
  std::size_t icon_size = 20;  // CSS pixels; applies to every selector icon
  std::vector<DocsSelectorLink> links;
};

// One `nav:` entry as configured: a page (`page` set; `title` optional and
// otherwise the page's own), a group (`title` and `pages`), a group with a
// page of its own (`page` and `pages`; `title` optional), or a link out of the
// site (`title` and `url`). The file form:
//
//   nav:
//     - page: README.md                       # a tab showing one page
//     - title: Operations                     # a tab with pages and groups
//       pages:
//         - docs/operations/01-installation.md
//         - title: Continuous delivery
//           pages: [docs/operations/04-ci-cd.md]
//     - title: Forum
//       url: https://forum.example.org/
//
// (`- Title: path` is not used because the YAML subset keeps keys plain.)
struct DocsNavEntry {
  std::string title;
  std::string page;
  std::string url;
  std::vector<DocsNavEntry> pages;
};

// One `sites:` entry of a portal config: a documentation site built into
// `<out>/<id>/` from its own, ordinary single-site config. The file form:
//
//   sites:
//     - id: cpp                      # [a-z0-9][a-z0-9-]*, at most 32 bytes
//       title: C++ edition
//       description: The native port # optional, shown on the welcome page
//       config: docs/ckdocs.yml      # optional, default ckdocs.yml, site-root-relative
//       ref: main                    # optional: the site's root is this Git ref's tree
//       icon: docs/images/cpp.svg    # optional selector icon, portal-root-relative
//       redirect_from_root: true     # optional, at most one site
struct DocsSiteEntry {
  std::string id;
  std::string title;
  std::string description;
  std::string config;  // relative to the site's root; empty = ckdocs.yml
  std::string ref;     // a branch, tag, or commit; empty = the work tree root itself
  std::string icon;    // relative to the portal's root; empty = no selector icon
  bool redirect_from_root = false;
};

// One `i18n.locales` entry: a translation of the site, built from its own
// page tree into `<lang>/` beside the default language. The file form:
//
//   site:
//     lang: en                     # the default language (default: en)
//   i18n:
//     label: English               # the default language's name in the menu
//     locales:
//       - lang: de                 # a BCP 47 tag; also the output directory
//         label: Deutsch           # its name in the language menu
//         source: docs/de          # its page tree (default: <source>/<lang>)
//         title: …                 # optional site title and description
//         description: …
//         nav: [...]               # optional; else the default nav, mapped
//         nav_titles: {Guides: Anleitungen}   # titles for the mapped nav
//         fallback: true           # untranslated pages fall back (default)
//         ui: {on_this_page: …}    # interface text overrides
struct DocsLocaleEntry {
  std::string lang;
  std::string label;   // empty = the language's own name
  std::string source;  // empty = <default source>/<lang>
  std::string title;
  std::string description;
  std::vector<DocsNavEntry> nav;
  std::map<std::string, std::string> nav_titles;
  bool fallback = true;
  std::vector<std::pair<std::string, std::string>> ui;
};

// One `redirects:` entry: an address the site had before, and what stands
// there now.
//
//   redirects:
//     - from: guide/setup.html        # or guide/setup.md, or guide/old/
//       to: docs/install.md#linux     # a page of the site, or an http(s) URL
struct DocsRedirectEntry {
  std::string from;  // the output path, site-relative
  std::string to;    // a page's root-relative source, or a URL
  std::string fragment;
  std::size_t line = 0;
};

// `ckdocs.yml` at the repository root. Every path is repository-relative
// and must be a safe relative path (no leading `/`, no `.`/`..` component,
// no backslash). Unknown keys are rejected: this file is ours.
struct DocsConfig {
  std::string title;  // site.title; empty when there is no config file
  // site.url: where the site is published, an absolute http(s) URL ending in
  // `/` (one is added). With it, a build also writes sitemap.xml and uses
  // absolute links in llms.txt; without it, llms.txt links stay relative.
  std::string url;
  std::string brand;  // header wordmark; empty = title
  std::string logo;   // an image file shown before the brand
  std::string favicon;  // optional browser tab icon, copied into the site
  std::string description;
  std::string footer;
  std::vector<DocsLink> links;  // header links
  DocsSelectorConfig selector; // portal site-selector appearance and external links
  std::string stylesheet;       // an extra stylesheet, copied as-is
  std::string script;           // an extra script (.js/.mjs), copied as-is
  std::string image;            // the picture link previews show, copied into the site
  // Where a page's source can be edited, with `{path}` for its path in the
  // repository; empty = no link.
  std::string edit_url;
  bool last_changed = false;  // show when Git last saw a page's source change
  std::string source;           // the page tree; empty = `docs/` when present, else the root
  std::string home;             // the home page; empty = the source's README.md/index.md, else README.md at the root
  std::vector<std::string> exclude;  // patterns (docsPatternMatches), root- or source-relative
  // Patterns, root-relative, of files that belong on the site although they
  // are hidden or Git does not track them (DocsTree); they are copied whether
  // or not a page links them.
  std::vector<std::string> publish;
  std::vector<DocsNavEntry> nav;     // empty = derived from the tree
  std::vector<DocsRedirectEntry> redirects;
  bool search = false;
  bool llms = true;  // llms.txt, Markdown versions, discovery and footer links; portal-wide
  // front_matter.foreign_keys: page front matter keys that belong to other
  // tools. ckdocs never interprets them; a page carrying one is not warned
  // about, and its value is passed through as a `front-matter:<key>` meta tag.
  std::vector<std::string> foreign_front_matter_keys;
  // `sites:` makes this a portal config: one build holding several sites
  // and a generated welcome page. Then only `site`, `home` (the welcome
  // page's Markdown intro), `publish` and `ui` may sit beside it; source, nav, search,
  // exclude, front_matter, toc, markdown and i18n belong to each site's own
  // config.
  std::vector<DocsSiteEntry> sites;
  std::string lang;            // site.lang: the pages' language; empty = "en"
  std::string language_label;  // i18n.label: the default language's name in the language menu
  std::vector<DocsLocaleEntry> locales;  // i18n.locales
  // `ui:` -- interface text for site.lang, overriding the built-in set
  // (docs_i18n.hpp; keys as docsUiKeys() lists them).
  std::vector<std::pair<std::string, std::string>> ui;
  // `toc:` -- the heading levels "On this page" lists by default (2 and 3);
  // a page's front matter may choose others.
  int toc_min_level = 2;
  int toc_max_level = 3;
  bool line_numbers = false;  // markdown.line_numbers: number every code block's lines
  // Not read from the file: build pages whose front matter says
  // `draft: true` (ckdocs serve --drafts) instead of leaving them out.
  bool drafts = false;
};

// The meta-tag name a foreign front matter key is carried under. Namespaced
// so a key meant for another tool can never act as a standard meta name
// (`robots`, `referrer`, `viewport`, ...) or shadow one ckdocs writes itself.
inline constexpr std::string_view kDocsForeignMetaPrefix = "front-matter:";

// Parses the file's content. Throws std::length_error when a bound is
// exceeded and std::runtime_error ("ckdocs.yml: ... (line N)") otherwise.
DocsConfig parseDocsConfig(std::string_view yaml);
// The root's `ckdocs.yml`, or defaults when there is none.
DocsConfig readDocsConfig(const std::filesystem::path& root);

// An optional, data-only landing page (`layout: home` on the home page):
// a banner from front matter `hero` and cards from `features`. Text is
// escaped, destinations go through the normal site resolver; no raw HTML or
// executable metadata.
struct DocsHomeAction {
  std::string text, link, theme;  // theme: brand or alt
};
struct DocsHomeFeature {
  std::string title, details;
  std::string icon;  // optional short text or emoji (a `:shortcode:` is spelled out) above the title
  std::string link;  // optional; the whole card links there
};
struct DocsHome {
  std::string name, text, tagline;
  std::string image_light, image_dark, image_alt;
  std::vector<DocsHomeAction> actions;
  std::vector<DocsHomeFeature> features;
};

// Front matter `prev` / `next`: hidden (`false`), or another page in place
// of the reading order's, optionally with its own label.
struct DocsPagerLink {
  bool hidden = false;
  std::string target;  // the page as written (relative to the page, or `/`-rooted)
  std::string text;
  std::optional<std::size_t> page;  // resolved by loadDocsSite
};

struct DocsPage {
  std::string source;  // repository-relative, `/` separators
  std::string output;  // site-relative output path, e.g. "operations/01-installation.html"
  std::string title;
  bool title_given = false;  // by front matter: the page shows it when its text has no title of its own
  std::string description;
  std::string author;  // front matter `author`, shown in the byline
  std::string date;    // front matter `date`, a validated YYYY-MM-DD calendar date
  std::optional<int> nav_order;  // front matter `nav_order` (or `sidebar_position`)
  bool nav_exclude = false;
  // front matter `unlisted: true`: published, and reached by whoever knows its
  // address, but named by nothing a search engine or a reader looks through
  // (sitemap.xml, llms.txt, tag pages, search), and marked noindex.
  bool unlisted = false;
  bool home = false;
  std::string nav_title;  // front matter `sidebar_label`: the page's title in navigation
  std::string slug;       // front matter `slug`, as written; `output` already follows it
  // Front matter `redirect_from`: addresses the page had before, as written.
  std::vector<std::string> redirect_from;
  // Front matter `script` / `scripts`: page-owned .js/.mjs assets, as written.
  std::vector<std::string> scripts;
  // The page a web server shows for an address without one (404.md): it is
  // read under any address, so its links begin at the server's root.
  bool not_found = false;
  std::string last_changed;  // YYYY-MM-DD, with site.last_changed and where Git knows
  std::vector<std::string> tags;
  std::vector<std::string> keywords;
  std::string layout = "doc";  // `doc`, `page` (no sidebar, outline or pager) or `home` (the landing page)
  bool sidebar = true;
  bool toc = true;            // `toc: false`, `hide_table_of_contents: true` or `outline: false` turn it off
  int toc_min_level = 2;      // from the config unless the page says otherwise
  int toc_max_level = 3;
  bool pager = true;
  DocsPagerLink prev;
  DocsPagerLink next;
  bool search = true;         // `search: false` keeps the page out of the search index
  bool hide_title = false;    // `hide_title: true` drops the page's leading `#` heading
  std::string page_class;     // `page_class`: extra classes on the page's <body>
  std::string lang;           // `lang`: this page's language when it differs from the site's
  std::optional<DocsHome> landing;  // layout: home, hero and features in front matter
  // Where the page sits in its language's page tree (its source relative to
  // that tree; "" for the home page), shared by a page and its translations.
  std::string counterpart;
  // The same page's path in the other tree -- for a translation the default
  // language's, for a fallback the translation's -- so that a link reaches it
  // from a page whose own tree is that other one.
  std::string alias;
  // A default-language page standing in for a translation that does not exist yet.
  bool fallback = false;
  // The config's foreign keys this page carries with a single-line value of
  // at most kMaximumDocsTextBytes, in file order, values exactly as parsed.
  std::vector<std::pair<std::string, std::string>> foreign_front_matter;
  std::string front_matter_error;  // when the page's front matter did not parse
};

struct DocsNavItem {
  std::string title;
  std::optional<std::size_t> page;  // index into DocsSiteModel::pages; a group may have one (configured, or its README)
  std::string url = {};             // a link out of the site, instead of a page
  std::vector<DocsNavItem> children;
};

// An address that leads on to another: to a page of the site or to a URL.
struct DocsRedirect {
  std::string output;  // the old address as a site-relative output path
  std::optional<std::size_t> page;
  std::string url;
  std::string fragment;
  std::string named_by;  // the file that asks for it, for errors
  std::size_t line = 0;
};

struct DocsSiteModel {
  std::filesystem::path root;
  std::shared_ptr<const DocsTree> files;  // which of the root's files may be published
  std::string source;  // the effective page tree, root-relative; empty is the root itself
  std::string title;   // the site title: config, else the root directory's name
  DocsConfig config;
  std::vector<DocsPage> pages;  // sorted by source path
  std::size_t home = 0;         // index of the home page
  std::vector<DocsNavItem> nav;  // the tabs, the Home tab first
  std::vector<std::size_t> reading_order;  // page indices depth-first through nav, for previous/next
  std::vector<std::size_t> unlisted;       // pages outside nav: nav_exclude, or not named by an explicit nav
  // Markdown files left out because they cannot be pages (over the 512 KiB
  // page limit, unreadable, not UTF-8, or a draft), each with the reason;
  // links to them are reported with it.
  std::map<std::string, std::string> skipped;
  // What is worth knowing but no fault of the documentation.
  std::vector<std::string> notes;
  std::string lang;            // the pages' language
  std::string language_label;  // its name in the language menu
  DocsUiText ui;               // the interface text in that language
  std::vector<DocsRedirect> redirects;  // sorted by output
  // Each tag with the pages carrying it, in title order.
  std::map<std::string, std::vector<std::size_t>> tags;
  // The translations (i18n.locales), each a site of its own rendered under
  // `<lang>/`; empty on a translation itself.
  std::vector<DocsSiteModel> translations;
};

// Enumerates pages (the files Git tracks inside a work tree, so nothing
// untracked is ever published; a directory walk that skips symlinks and
// dot-names otherwise: DocsTree, opened for `root` unless given), reads each page's front matter and first heading,
// derives output paths and the navigation, and checks the bounds; then does
// the same for each translation in config.locales, adding a fallback page
// for every page a translation lacks (unless its `fallback` is off). Throws
// std::runtime_error ("ckdocs: ...") on anything that must stop a build;
// appends advisory findings (front-matter keys neither ckdocs nor the
// config's foreign keys name, front-matter values ckdocs cannot use, pages an
// explicit nav does not mention, front matter that did not parse, and pages
// left out because they exceed the page limit, cannot be read, or are not
// UTF-8 -- unless that page is the home page, which stops the build) to
// `warnings`. A nav entry naming a left-out page is dropped with it.
DocsSiteModel loadDocsSite(const std::filesystem::path& root, const DocsConfig& config,
                           std::vector<std::string>* warnings, std::shared_ptr<const DocsTree> files = nullptr);

// "01-getting-started.md" -> "Getting started".
std::string docsTitleFromFilename(std::string_view name);

// ---- building ----------------------------------------------------------------

// The file every site carries at its root, so a later build can tell an
// output directory it wrote from one it must not touch, and the files it
// wrote there from everybody else's (docs_output.hpp).
inline constexpr std::string_view kDocsSiteMarker = ".ckdocs";
inline constexpr std::string_view kDocsSiteIndexPage = "site-index.html";
// Generated at the output root for crawlers and AI tools: a sitemap of every
// page (only with site.url, since a sitemap needs absolute URLs) and an
// llms.txt index (llmstxt.org, unless llms: false): the title, the description, and each tab's
// pages as Markdown links with their descriptions, pages outside the nav
// under "Optional". Index entries target clean .html.md page versions.
// In a portal one of each covers every site.
inline constexpr std::string_view kDocsSitemapFile = "sitemap.xml";
inline constexpr std::string_view kDocsLlmsFile = "llms.txt";

// Everything ckdocs generates besides pages lies in a directory of its own
// whose name begins with this: `_ckdocs-mermaid/` holds the diagrams,
// `_ckdocs-search/` the index of the opt-in search (docs_search.hpp). No page
// or asset may be written there.
inline constexpr std::string_view kDocsReservedPrefix = "_ckdocs-";

struct DocsDiagram {
  std::string light_svg;
  std::string dark_svg;
  std::string alternative_text;
  std::vector<std::string> warnings;
};

// Internal application callback: SVG bytes must come from a trusted renderer.
// Keeping the callback here lets the other binaries omit the diagram engine.
using DocsDiagramRenderer = std::function<DocsDiagram(std::string_view source)>;

// Diagrams rendered by an earlier build, by their source's SHA-256, for a
// caller that builds the same site again and again (ckdocs serve): a rebuild
// then renders only the diagrams that changed. Holds at most
// kMaximumDocsCachedDiagrams entries; beyond that it is cleared.
inline constexpr std::size_t kMaximumDocsCachedDiagrams = 4096;
struct DocsDiagramCache {
  std::map<std::string, DocsDiagram> diagrams;
};

// The page a web server shows for an address without one, written with
// site.url; a page 404.md of the page tree takes its place.
inline constexpr std::string_view kDocsNotFoundPage = "404.html";

struct DocsBuildOptions {
  bool clean = false;  // replace an existing output directory that carries the marker
  // The path the site's root is served under ("/docs/"), where that is not
  // what site.url says: a preview.
  std::string served_under{};
  DocsDiagramRenderer mermaid_renderer{};
  DocsDiagramCache* diagram_cache = nullptr;
  // Asked between two files; false ends the build with an exception, and the
  // output stays as it was.
  std::function<bool()> should_continue{};
};

struct DocsBuildReport {
  std::size_t pages_written = 0;
  std::size_t assets_copied = 0;
  std::size_t diagrams_rendered = 0;
  std::size_t assets_generated = 0;
  std::size_t bytes_written = 0;
  std::size_t redirects_written = 0;        // moved pages, and a portal's redirect_from_root pages
  // "<page>:<line>: link target '<target>' <reason>", one entry for every
  // link of a page to the same target with the same reason; repeats add
  // " (<n> links; also line(s) ...)".
  std::vector<std::string> broken_links;
  // "<page>:<line>: '#<fragment>' names no heading on <target page>", grouped
  // like broken_links.
  std::vector<std::string> broken_anchors;
  std::vector<std::string> warnings;        // other build-time findings, e.g. a formula that does not parse
  // What is worth knowing but no fault of the documentation, such as a clone
  // without the history site.last_changed asks for. Not a reason to fail.
  std::vector<std::string> notes;
  // Every file the build read besides the pages (assets, snippets, included
  // parts, the welcome page's intro), for a watcher.
  std::vector<std::filesystem::path> inputs;
  // What `out` holds besides the site and was left as it is (`.git/`, CNAME).
  std::vector<std::string> kept;
};

// Renders every page of the model into `out`: the site's HTML (each page
// with the embedded stylesheet, its front matter's description, author, date
// and foreign keys as meta tags, an author/date byline under its leading
// heading, header tabs, the active tab's sidebar,
// "On this page", breadcrumbs, previous/next, footer), the site index page,
// the marker, and every asset a page references (regular files only,
// mirrored at their source-relative path — or root-relative outside the
// source). Relative links between pages become relative links between their
// output files, so the site works from `file://` as well as under any URL
// prefix. Everything is written to a fresh sibling temporary directory and
// put into place at the end (docs_output.hpp): `out` may be absent, empty, or
// a site with the marker when `clean` is set, whose files -- and no others --
// are replaced; anything else is refused and left alone. Throws std::runtime_error
// ("ckdocs: …") on failure; broken links and anchors are reported, not fatal.
void buildDocsSite(const DocsSiteModel& model, const std::filesystem::path& out, const DocsBuildOptions& options,
                   DocsBuildReport* report);

// ---- several sites in one build (a portal) ----------------------------------

struct DocsPortalSite {
  DocsSiteEntry entry;
  DocsSiteModel model;  // rooted at the work tree, an extracted ref tree, or a --ref-tree directory
};

struct DocsPortalModel {
  std::filesystem::path root;  // the work tree root: the portal's logo, stylesheet and intro live here
  std::shared_ptr<const DocsTree> files;  // which of its files may be published
  DocsConfig config;           // the portal config itself
  std::vector<DocsPortalSite> sites;
  // The private directory ref trees were extracted into, if any; removed when
  // the last copy of the model goes, so it outlives the build that reads it.
  std::shared_ptr<const std::filesystem::path> extracted;
};

struct DocsPortalOptions {
  // `--ref-tree REF=DIR`: a directory that already holds REF's tree, used
  // instead of extracting the ref from the work tree's Git repository.
  std::map<std::string, std::filesystem::path> ref_trees;
  bool drafts = false;  // every site builds its draft pages too (DocsConfig::drafts)
};

// Loads every site of a portal config (`config.sites` non-empty). A site
// with a `ref` is rooted at options.ref_trees[ref] when given; else, inside
// a Git work tree, at the committed tree of `<ref>` or `origin/<ref>`,
// extracted with `git archive` into a private temporary directory; else the
// load fails naming the ref. Each site's config is read relative to its own
// root and must not list `sites` itself; one without a title takes its
// entry's. Problems are those of loadDocsSite, prefixed "site '<id>': ";
// warnings are prefixed "<id>: ".
DocsPortalModel loadDocsPortal(const std::filesystem::path& root, const DocsConfig& config,
                               const DocsPortalOptions& options, std::vector<std::string>* warnings);

// Builds a portal into `out` with the same refusal, temporary-tree and atomic
// swap rules as buildDocsSite, and one marker: the welcome page at
// `index.html` (the portal title, description, the optional `home` intro,
// then a card per site), every site under `<id>/` exactly as buildDocsSite
// would lay it out there (with a site selector after the brand in its
// header), and, for the site with redirect_from_root, a small redirect page
// at each of its page paths but its home. The report covers all of it;
// each site's broken links, anchors and warnings are prefixed "<id>: ".
void buildDocsPortal(const DocsPortalModel& portal, const std::filesystem::path& out, const DocsBuildOptions& options,
                     DocsBuildReport* report);

}  // namespace ckgit
