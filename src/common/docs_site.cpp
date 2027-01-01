// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_site.hpp"
#include "ckgit/archive.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <cstdlib>
#include <functional>
#include <set>

#include <cerrno>
#include "ckgit/tree_file.hpp"
#include "ckgit/temp_directory.hpp"

#include "ckgit/ci_workflow.hpp"
#include "ckgit/cli_help.hpp"
#include "ckgit/docs_article.hpp"
#include "ckgit/docs_files.hpp"
#include "ckgit/docs_history.hpp"
#include "ckgit/docs_i18n.hpp"
#include "ckgit/docs_html.hpp"
#include "ckgit/docs_icons.hpp"
#include "ckgit/docs_markdown.hpp"
#include "ckgit/docs_output.hpp"
#include "ckgit/docs_paths.hpp"
#include "ckgit/docs_search.hpp"
#include "ckgit/docs_search_script.hpp"
#include "ckgit/emoji.hpp"
#include "ckgit/docs_theme.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/http_router.hpp"
#include "ckgit/markdown.hpp"
#include "ckgit/markdown_styles.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/path_utf8.hpp"
#include "ckgit/process.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/yaml_subset.hpp"

namespace ckgit {
namespace {

namespace fs = std::filesystem;
using namespace docs;
using Node = YamlNode;

// The config shares the workflow's syntax bounds; only the names differ.
constexpr YamlDialect kDocsConfigDialect{kCiWorkflowYamlBounds, "ckdocs.yml", "the config"};
static_assert(kCiWorkflowYamlBounds.document_bytes == kMaximumDocsConfigBytes);

[[noreturn]] void malformed(const std::string& message, std::size_t line) {
  yamlMalformed(kDocsConfigDialect, message, line);
}

[[noreturn]] void tooLarge(const std::string& message) { yamlTooLarge(kDocsConfigDialect, message); }

[[noreturn]] void siteError(const std::string& message) { throw std::runtime_error("ckdocs: " + message); }

const Node& requireKind(const Node& node, Node::Kind kind, const char* what) {
  return yamlRequireKind(kDocsConfigDialect, node, kind, what);
}

const Node* findEntry(const Node& mapping, std::string_view key) { return yamlFindEntry(mapping, key); }

void rejectUnknownKeys(const Node& mapping, std::initializer_list<std::string_view> allowed) {
  yamlRejectUnknownKeys(kDocsConfigDialect, mapping, allowed);
}

bool printable(std::string_view value) {
  return std::none_of(value.begin(), value.end(),
                      [](unsigned char byte) { return byte < 0x20 || byte == 0x7f; });
}

bool isValidDocsTitle(std::string_view value) {
  return !value.empty() && value.size() <= kMaximumDocsTitleBytes && isValidUtf8(value) && printable(value);
}

bool isValidDocsText(std::string_view value) {
  return value.size() <= kMaximumDocsTextBytes && isValidUtf8(value) && printable(value);
}

bool isValidLinkUrl(std::string_view url) {
  if (url.empty() || url.size() > kMaximumDocsUrlBytes || !printable(url)) return false;
  if (url.find_first_of(" \"<>") != std::string_view::npos) return false;
  const auto lowered = lowerAscii(url.substr(0, 8));
  return lowered.starts_with("http://") || lowered.starts_with("https://") || lowered.starts_with("mailto:");
}

std::string scalarOf(const Node& node, const char* what) {
  return requireKind(node, Node::Kind::Scalar, what).scalar;
}

std::string pathOf(const Node& node, const char* what) {
  const auto value = scalarOf(node, what);
  if (!isSafeRelativePath(value)) {
    malformed(std::string(what) + " must be a relative path inside the repository, not '" + value + "'", node.line);
  }
  return value;
}

// A path pattern of `exclude` or `publish`. Only what can match is accepted:
// a pattern that silently matches nothing leaves a page where nobody wants it.
std::string patternOf(const Node& node, const char* key) {
  const auto pattern = scalarOf(node, "each pattern to be a scalar");
  if (const auto problem = docsPatternProblem(pattern); !problem.empty()) {
    malformed(std::string(key) + " pattern '" + pattern + "' " + problem, node.line);
  }
  return pattern;
}

std::string titleOf(const Node& node, const char* what) {
  const auto value = scalarOf(node, what);
  if (!isValidDocsTitle(value)) malformed(std::string(what) + " is empty, longer than 128 bytes, or has control characters", node.line);
  return value;
}

// `depth` is the depth of the entries in this list: tabs are 1. A group at
// depth d holds entries at d + 1, so groups stop at depth 3 and pages at 4.
void parseNavEntries(const Node& sequence, std::vector<DocsNavEntry>& out, std::size_t depth, std::size_t& count) {
  requireKind(sequence, Node::Kind::Sequence, "nav entries to be a list");
  if (sequence.items.empty()) malformed("a nav list is empty", sequence.line);
  for (const Node& item : sequence.items) {
    if (++count > kMaximumDocsNavEntries) tooLarge("nav has too many entries");
    DocsNavEntry entry;
    if (item.kind == Node::Kind::Scalar) {
      entry.page = pathOf(item, "a nav page");
    } else if (item.kind == Node::Kind::Mapping) {
      rejectUnknownKeys(item, {"title", "page", "pages", "url"});
      if (const Node* title = findEntry(item, "title")) entry.title = titleOf(*title, "a nav title");
      const Node* page = findEntry(item, "page");
      const Node* pages = findEntry(item, "pages");
      if (const Node* url = findEntry(item, "url")) {
        if (page != nullptr || pages != nullptr) malformed("a nav entry with a 'url' has no 'page' or 'pages'", item.line);
        if (entry.title.empty()) malformed("a nav entry with a 'url' needs a 'title'", item.line);
        entry.url = scalarOf(*url, "a nav url");
        if (!isValidLinkUrl(entry.url)) malformed("nav url '" + entry.url + "' must be http(s) or mailto", url->line);
        out.push_back(std::move(entry));
        continue;
      }
      if (page == nullptr && pages == nullptr) malformed("a nav entry needs a 'page', 'pages' or both, or a 'url'", item.line);
      if (page != nullptr) entry.page = pathOf(*page, "a nav page");
      if (pages != nullptr) {
        // A group with a page of its own takes that page's title by default.
        if (entry.title.empty() && page == nullptr) malformed("a nav group needs a 'title' or a 'page'", item.line);
        if (depth >= kMaximumDocsNavDepth) malformed("nav is nested more than 4 levels deep", item.line);
        parseNavEntries(*pages, entry.pages, depth + 1, count);
      }
    } else {
      malformed("each nav entry to be a page path, or a mapping with 'title' and 'page' or 'pages'", item.line);
    }
    if (!entry.page.empty() && !hasMarkdownExtension(entry.page)) {
      malformed("nav page '" + entry.page + "' is not a Markdown file", item.line);
    }
    out.push_back(std::move(entry));
  }
}

// The familiar data-only home layout also lets existing VitePress content
// retain its hero, calls to action and feature cards during a migration.
DocsHome parseHome(const Node& front) {
  DocsHome home;
  const auto text = [](const Node& node, const char* key) {
    // A `|` or `>` block's line breaks become spaces: one line of text.
    std::string value;
    for (const char byte : scalarOf(node, key)) {
      if (byte != '\n') value += byte;
      else if (!value.empty() && value.back() != ' ') value += ' ';
    }
    while (!value.empty() && value.back() == ' ') value.pop_back();
    if (!isValidDocsText(value)) malformed(std::string(key) + " is too long or has control characters", node.line);
    return value;
  };
  if (const Node* hero = findEntry(front, "hero")) {
    requireKind(*hero, Node::Kind::Mapping, "hero to be a mapping");
    rejectUnknownKeys(*hero, {"name", "text", "tagline", "image", "actions"});
    if (const Node* n = findEntry(*hero, "name")) home.name = text(*n, "hero.name");
    if (const Node* n = findEntry(*hero, "text")) home.text = text(*n, "hero.text");
    if (const Node* n = findEntry(*hero, "tagline")) home.tagline = text(*n, "hero.tagline");
    if (const Node* image = findEntry(*hero, "image"); image != nullptr && image->kind == Node::Kind::Scalar) {
      home.image_light = text(*image, "hero.image");  // a path alone: one image for both themes, no alternative text
    } else if (image != nullptr) {
      requireKind(*image, Node::Kind::Mapping, "hero.image to be a path or a mapping");
      rejectUnknownKeys(*image, {"src", "alt", "light", "dark"});
      const auto variant = [&](const Node& node) {
        requireKind(node, Node::Kind::Mapping, "an image variant to be a mapping");
        rejectUnknownKeys(node, {"src", "alt"});
        const Node* src = findEntry(node, "src");
        if (!src) malformed("hero image needs src", node.line);
        if (const Node* alt = findEntry(node, "alt")) home.image_alt = text(*alt, "hero.image.alt");
        return text(*src, "hero.image.src");
      };
      if (findEntry(*image, "src")) {
        if (findEntry(*image, "light") || findEntry(*image, "dark")) malformed("hero.image cannot mix src and variants", image->line);
        home.image_light = variant(*image);
      } else {
        const Node* light = findEntry(*image, "light");
        const Node* dark = findEntry(*image, "dark");
        if (!light) malformed("hero.image needs src or a light variant", image->line);
        home.image_light = variant(*light);
        const std::string light_alt = home.image_alt;
        if (dark) home.image_dark = variant(*dark);
        home.image_alt = light_alt;
        if (const Node* alt = findEntry(*image, "alt")) home.image_alt = text(*alt, "hero.image.alt");
      }
    }
    if (const Node* actions = findEntry(*hero, "actions")) {
      requireKind(*actions, Node::Kind::Sequence, "hero.actions to be a list");
      if (actions->items.size() > kMaximumDocsHeroActions) malformed("hero.actions has more than 8 entries", actions->line);
      for (const Node& action : actions->items) {
        requireKind(action, Node::Kind::Mapping, "a hero action to be a mapping");
        rejectUnknownKeys(action, {"text", "link", "theme"});
        const Node* label = findEntry(action, "text");
        const Node* link = findEntry(action, "link");
        if (!label || !link) malformed("a hero action needs text and link", action.line);
        DocsHomeAction out{text(*label, "action.text"), text(*link, "action.link"), "alt"};
        if (const Node* theme = findEntry(action, "theme")) out.theme = scalarOf(*theme, "action.theme");
        if (out.theme != "alt" && out.theme != "brand") malformed("action.theme must be brand or alt", action.line);
        home.actions.push_back(std::move(out));
      }
    }
  }
  if (const Node* features = findEntry(front, "features")) {
    requireKind(*features, Node::Kind::Sequence, "features to be a list");
    if (features->items.size() > kMaximumDocsFeatures) malformed("features has more than 16 entries", features->line);
    for (const Node& feature : features->items) {
      requireKind(feature, Node::Kind::Mapping, "a feature to be a mapping");
      rejectUnknownKeys(feature, {"title", "details", "icon", "link"});
      const Node* title = findEntry(feature, "title");
      const Node* details = findEntry(feature, "details");
      if (!title || !details) malformed("a feature needs title and details", feature.line);
      DocsHomeFeature out{text(*title, "feature.title"), text(*details, "feature.details"), {}, {}};
      if (const Node* icon = findEntry(feature, "icon")) {
        // A short text or emoji; a `:shortcode:` is spelled out, as in Markdown.
        out.icon = text(*icon, "feature.icon");
        if (out.icon.size() > 64) malformed("feature.icon is longer than 64 bytes", icon->line);
        if (out.icon.size() > 2 && out.icon.front() == ':' && out.icon.back() == ':') {
          if (const auto emoji = emojiForShortcode(std::string_view(out.icon).substr(1, out.icon.size() - 2))) out.icon = *emoji;
        }
      }
      if (const Node* link = findEntry(feature, "link")) out.link = text(*link, "feature.link");
      home.features.push_back(std::move(out));
    }
  }
  return home;
}

// The front matter keys ckdocs reads itself; no project may declare one
// foreign (`redirect_from`, which came later, still may be: a site that
// declared it keeps it). Several are the names other generators use for the same thing
// (Docusaurus's `sidebar_position`, `hide_table_of_contents`,
// `pagination_prev`; VitePress's `outline`), so pages written for them carry over.
constexpr std::array<std::string_view, 31> kDocsFrontMatterKeys{
    "title",          "description",           "nav_order",
    "nav_exclude",    "author",                "date",
    "slug",           "tags",                  "keywords",
    "layout",         "sidebar",               "sidebar_label",
    "sidebar_position", "toc",                 "hide_table_of_contents",
    "toc_min_heading_level", "toc_max_heading_level", "outline",
    "pager",          "prev",                  "next",
    "pagination_prev", "pagination_next",      "search",
    "draft",          "page_class",            "lang",
    "hide_title",     "hero",                  "features",
    "unlisted"};

// `front_matter: { foreign_keys: [...] }`.
std::vector<std::string> parseForeignFrontMatterKeys(const Node& front_matter) {
  requireKind(front_matter, Node::Kind::Mapping, "front_matter to be a mapping");
  rejectUnknownKeys(front_matter, {"foreign_keys"});
  const Node* list = findEntry(front_matter, "foreign_keys");
  if (list == nullptr) malformed("front_matter needs 'foreign_keys'", front_matter.line);
  requireKind(*list, Node::Kind::Sequence, "front_matter.foreign_keys to be a list");
  if (list->items.empty()) malformed("front_matter.foreign_keys is empty", list->line);
  if (list->items.size() > kMaximumDocsForeignFrontMatterKeys) tooLarge("front_matter.foreign_keys has more than 32 keys");
  std::vector<std::string> keys;
  for (const Node& item : list->items) {
    auto key = scalarOf(item, "each foreign front matter key to be a scalar");
    if (!isValidFrontMatterKey(key)) {
      malformed("foreign front matter key '" + key + "' must be 1 to 64 ASCII letters, digits, '.', '_' or '-'", item.line);
    }
    if (std::find(kDocsFrontMatterKeys.begin(), kDocsFrontMatterKeys.end(), key) != kDocsFrontMatterKeys.end()) {
      malformed("front matter key '" + key + "' is read by ckdocs itself and cannot be foreign", item.line);
    }
    if (std::find(keys.begin(), keys.end(), key) != keys.end()) {
      malformed("foreign front matter key '" + key + "' is listed twice", item.line);
    }
    keys.push_back(std::move(key));
  }
  return keys;
}

bool booleanOf(const Node& node, const std::string& what) {
  const auto value = scalarOf(node, (what + " to be true or false").c_str());
  if (value != "true" && value != "false") malformed(what + " must be true or false", node.line);
  return value == "true";
}

// `ui: {key: text, ...}`: interface text overrides, checked against the keys
// DocsUiText has.
std::vector<std::pair<std::string, std::string>> parseUiText(const Node& mapping, const std::string& where) {
  requireKind(mapping, Node::Kind::Mapping, (where + " to be a mapping of interface texts").c_str());
  std::vector<std::pair<std::string, std::string>> texts;
  const auto& keys = docsUiKeys();
  for (const auto& [key, value] : mapping.entries) {
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      malformed(where + " has no interface text '" + key + "'", value.line);
    }
    const auto text = scalarOf(value, "an interface text to be a scalar");
    if (text.empty() || !isValidDocsText(text)) malformed(where + "." + key + " is empty, longer than 1024 bytes, or has control characters", value.line);
    texts.emplace_back(key, text);
  }
  return texts;
}

std::string languageOf(const Node& node, const char* what) {
  const auto value = scalarOf(node, what);
  if (!isValidDocsLanguageTag(value)) {
    malformed(std::string(what) + " '" + value + "' is not a language tag such as en, de or pt-BR", node.line);
  }
  return value;
}

// `i18n: {label, locales: [...]}`.
void parseI18n(const Node& i18n, DocsConfig& config) {
  requireKind(i18n, Node::Kind::Mapping, "i18n to be a mapping");
  rejectUnknownKeys(i18n, {"label", "locales"});
  if (const Node* label = findEntry(i18n, "label")) config.language_label = titleOf(*label, "i18n.label");
  const Node* locales = findEntry(i18n, "locales");
  if (locales == nullptr) malformed("i18n needs 'locales'", i18n.line);
  requireKind(*locales, Node::Kind::Sequence, "i18n.locales to be a list");
  if (locales->items.empty()) malformed("i18n.locales is empty", locales->line);
  if (locales->items.size() > kMaximumDocsLocales) tooLarge("i18n.locales has more than 16 languages");
  for (const Node& item : locales->items) {
    requireKind(item, Node::Kind::Mapping, "each locale to be a mapping with 'lang'");
    rejectUnknownKeys(item, {"lang", "label", "source", "title", "description", "nav", "nav_titles", "fallback", "ui"});
    DocsLocaleEntry locale;
    const Node* lang = findEntry(item, "lang");
    if (lang == nullptr) malformed("a locale needs 'lang'", item.line);
    locale.lang = languageOf(*lang, "a locale's lang");
    for (const auto& existing : config.locales) {
      if (lowerAscii(existing.lang) == lowerAscii(locale.lang)) malformed("locale '" + locale.lang + "' is listed twice", lang->line);
    }
    if (const Node* label = findEntry(item, "label")) locale.label = titleOf(*label, "a locale's label");
    if (const Node* source = findEntry(item, "source")) locale.source = pathOf(*source, "a locale's source");
    if (const Node* title = findEntry(item, "title")) locale.title = titleOf(*title, "a locale's title");
    if (const Node* description = findEntry(item, "description")) {
      locale.description = scalarOf(*description, "a locale's description");
      if (!isValidDocsText(locale.description)) malformed("a locale's description is longer than 1024 bytes or has control characters", description->line);
    }
    if (const Node* nav = findEntry(item, "nav")) {
      std::size_t count = 0;
      parseNavEntries(*nav, locale.nav, 1, count);
    }
    if (const Node* titles = findEntry(item, "nav_titles")) {
      requireKind(*titles, Node::Kind::Mapping, "nav_titles to be a mapping from a title to its translation");
      for (const auto& [from, to] : titles->entries) locale.nav_titles.emplace(from, titleOf(to, "a translated nav title"));
    }
    if (const Node* fallback = findEntry(item, "fallback")) locale.fallback = booleanOf(*fallback, "fallback");
    if (const Node* ui = findEntry(item, "ui")) locale.ui = parseUiText(*ui, "locale '" + locale.lang + "' ui");
    config.locales.push_back(std::move(locale));
  }
}

// `toc: {min_level, max_level}`.
void parseToc(const Node& toc, DocsConfig& config) {
  requireKind(toc, Node::Kind::Mapping, "toc to be a mapping");
  rejectUnknownKeys(toc, {"min_level", "max_level"});
  for (const auto* key : {"min_level", "max_level"}) {
    const Node* level = findEntry(toc, key);
    if (level == nullptr) continue;
    const auto text = scalarOf(*level, "a heading level to be a number");
    if (text.size() != 1 || text[0] < '1' || text[0] > '6') malformed(std::string("toc.") + key + " must be a heading level from 1 to 6", level->line);
    (std::string_view(key) == "min_level" ? config.toc_min_level : config.toc_max_level) = text[0] - '0';
  }
  if (config.toc_min_level > config.toc_max_level) malformed("toc.min_level is greater than toc.max_level", toc.line);
}

// A portal site's id: its output directory and the name it is reported under.
bool isValidSiteId(std::string_view id) {
  if (id.empty() || id.size() > kMaximumDocsSiteIdBytes || id.front() == '-') return false;
  return std::all_of(id.begin(), id.end(), [](unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-';
  });
}

// A site's Git ref: a branch, tag, or commit id, held to the same rule as a
// CI sister's ref -- never a git option (no leading '-'), never outside the
// object namespace (no '..', no leading '/').
bool isValidSiteRef(std::string_view ref) {
  if (ref.empty() || ref.size() > 255 || ref.front() == '-' || ref.front() == '/' || ref.find("..") != std::string_view::npos) {
    return false;
  }
  return std::all_of(ref.begin(), ref.end(), [](unsigned char byte) {
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '.' ||
           byte == '_' || byte == '-' || byte == '/';
  });
}

// `sites: [...]`, a portal's documentation sites.
std::vector<DocsSiteEntry> parseSiteEntries(const Node& sequence) {
  requireKind(sequence, Node::Kind::Sequence, "sites to be a list");
  if (sequence.items.empty()) malformed("sites is empty", sequence.line);
  if (sequence.items.size() > kMaximumDocsSites) tooLarge("sites has more than 8 entries");
  std::vector<DocsSiteEntry> entries;
  bool redirecting = false;
  for (const Node& item : sequence.items) {
    requireKind(item, Node::Kind::Mapping, "each site to be a mapping with 'id' and 'title'");
    rejectUnknownKeys(item, {"id", "title", "description", "config", "ref", "icon", "redirect_from_root"});
    const Node* id = findEntry(item, "id");
    const Node* title = findEntry(item, "title");
    if (id == nullptr || title == nullptr) malformed("a site needs both 'id' and 'title'", item.line);
    DocsSiteEntry entry;
    entry.id = scalarOf(*id, "a site id to be a scalar");
    if (!isValidSiteId(entry.id)) {
      malformed("site id '" + entry.id + "' must be 1 to 32 lowercase letters, digits or '-', not starting with '-'", id->line);
    }
    for (const auto& existing : entries) {
      if (existing.id == entry.id) malformed("site id '" + entry.id + "' is listed twice", id->line);
    }
    entry.title = titleOf(*title, "a site title");
    if (const Node* description = findEntry(item, "description")) {
      entry.description = scalarOf(*description, "a site description to be a scalar");
      if (!isValidDocsText(entry.description)) {
        malformed("a site description is longer than 1024 bytes or has control characters", description->line);
      }
    }
    if (const Node* config = findEntry(item, "config")) entry.config = pathOf(*config, "a site config");
    if (const Node* ref = findEntry(item, "ref")) {
      entry.ref = scalarOf(*ref, "a site ref to be a scalar");
      if (!isValidSiteRef(entry.ref)) malformed("invalid site ref '" + entry.ref + "'", ref->line);
    }
    if (const Node* icon = findEntry(item, "icon")) entry.icon = pathOf(*icon, "a site icon");
    if (const Node* redirect = findEntry(item, "redirect_from_root")) {
      const auto value = scalarOf(*redirect, "redirect_from_root to be true or false");
      if (value != "true" && value != "false") malformed("redirect_from_root must be true or false", redirect->line);
      entry.redirect_from_root = value == "true";
      if (entry.redirect_from_root && redirecting) malformed("only one site may set redirect_from_root", redirect->line);
      redirecting = redirecting || entry.redirect_from_root;
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

// The output path of an address a page had before: `guide/old.html` as it is,
// a source file as what it was built to, a directory as its index page, and a
// bare name as a page. `directory` is where a path without a leading `/`
// starts. Nothing for what cannot have been a page of a site.
std::optional<std::string> formerOutput(std::string_view from, std::string_view directory) {
  if (from.empty() || from.size() > kMaximumDocsUrlBytes || !isValidUtf8(from) || !printable(from) ||
      from.find_first_of("\\:*?\"<>|#%") != std::string_view::npos) {
    return std::nullopt;
  }
  const bool index = from.back() == '/';
  auto path = normalizePath(from.front() == '/' ? std::string(from.substr(1)) : joinPath(directory, from));
  if (!path || docsPathIsHidden(*path) || path->starts_with(kDocsReservedPrefix)) return std::nullopt;
  if (index || path->empty()) return joinPath(*path, "index.html");
  const auto base = basenameOf(*path);
  if (hasMarkdownExtension(base)) {
    const auto stem = lowerAscii(stemOf(base));
    return joinPath(directoryOf(*path), stem == "readme" || stem == "index" ? std::string("index.html") : std::string(stemOf(base)) + ".html");
  }
  const auto lowered = lowerAscii(*path);
  return lowered.ends_with(".html") || lowered.ends_with(".htm") ? *path : *path + ".html";
}

// `redirects: [{from, to}]`.
std::vector<DocsRedirectEntry> parseRedirects(const Node& list) {
  requireKind(list, Node::Kind::Sequence, "redirects to be a list");
  if (list.items.size() > kMaximumDocsRedirects) tooLarge("redirects has more than 4096 entries");
  std::vector<DocsRedirectEntry> entries;
  for (const Node& item : list.items) {
    requireKind(item, Node::Kind::Mapping, "each redirect to be a mapping with 'from' and 'to'");
    rejectUnknownKeys(item, {"from", "to"});
    const Node* from = findEntry(item, "from");
    const Node* to = findEntry(item, "to");
    if (from == nullptr || to == nullptr) malformed("a redirect needs both 'from' and 'to'", item.line);
    DocsRedirectEntry entry;
    entry.line = item.line;
    const auto former = scalarOf(*from, "a redirect's from");
    const auto output = formerOutput(former, "");
    if (!output || *output == "index.html") {
      malformed("a redirect cannot start from '" + former + "'; it must be the path of a former page, such as guide/old.html", from->line);
    }
    entry.from = *output;
    entry.to = scalarOf(*to, "a redirect's to");
    const auto lowered = lowerAscii(entry.to.substr(0, 8));
    if (lowered.starts_with("http://") || lowered.starts_with("https://")) {
      if (!isValidLinkUrl(entry.to)) malformed("a redirect leads to '" + entry.to + "', which is no URL", to->line);
    } else {
      if (const auto hash = entry.to.find('#'); hash != std::string::npos) {
        entry.fragment = entry.to.substr(hash + 1);
        entry.to.resize(hash);
      }
      if (!isSafeRelativePath(entry.to) || !hasMarkdownExtension(entry.to)) {
        malformed("a redirect leads to '" + entry.to + "'; it must be a page's path in the repository, or an http(s) URL", to->line);
      }
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

DocsSelectorConfig parseSelector(const Node& selector) {
  requireKind(selector, Node::Kind::Mapping, "site.selector to be a mapping");
  rejectUnknownKeys(selector, {"icon_size", "links"});
  DocsSelectorConfig config;
  if (const Node* icon_size = findEntry(selector, "icon_size")) {
    const auto text = scalarOf(*icon_size, "site.selector.icon_size to be a number");
    std::size_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < kMinimumDocsSelectorIconSize ||
        value > kMaximumDocsSelectorIconSize) {
      malformed("site.selector.icon_size must be a number from 12 to 48", icon_size->line);
    }
    config.icon_size = value;
  }
  if (const Node* links = findEntry(selector, "links")) {
    requireKind(*links, Node::Kind::Sequence, "site.selector.links to be a list");
    if (links->items.size() > kMaximumDocsLinks) tooLarge("site.selector has too many links");
    for (const Node& item : links->items) {
      requireKind(item, Node::Kind::Mapping, "each site.selector link to be a mapping with 'title' and 'url'");
      rejectUnknownKeys(item, {"title", "url", "icon"});
      const Node* title = findEntry(item, "title");
      const Node* url = findEntry(item, "url");
      if (title == nullptr || url == nullptr) malformed("a site.selector link needs both 'title' and 'url'", item.line);
      DocsSelectorLink link;
      link.title = titleOf(*title, "a site.selector link title");
      link.url = scalarOf(*url, "a site.selector link url");
      const auto lowered = lowerAscii(link.url.substr(0, 8));
      if (!isValidLinkUrl(link.url) || (!lowered.starts_with("http://") && !lowered.starts_with("https://"))) {
        malformed("site.selector link url '" + link.url + "' must be http(s)", url->line);
      }
      if (const Node* icon = findEntry(item, "icon")) link.icon = pathOf(*icon, "a site.selector link icon");
      config.links.push_back(std::move(link));
    }
  }
  return config;
}

// A strict ISO 8601 calendar date, YYYY-MM-DD, that exists in the proleptic
// Gregorian calendar.
bool isCalendarDate(std::string_view value) {
  if (value.size() != 10 || value[4] != '-' || value[7] != '-') return false;
  const auto digits = [value](std::size_t at, std::size_t length) -> std::optional<int> {
    int result = 0;
    for (const char byte : value.substr(at, length)) {
      if (byte < '0' || byte > '9') return std::nullopt;
      result = result * 10 + (byte - '0');
    }
    return result;
  };
  const auto year = digits(0, 4);
  const auto month = digits(5, 2);
  const auto day = digits(8, 2);
  if (!year || !month || !day || *month < 1 || *month > 12 || *day < 1) return false;
  constexpr std::array<int, 12> kDays{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (*year % 4 == 0 && *year % 100 != 0) || *year % 400 == 0;
  return *day <= kDays[static_cast<std::size_t>(*month - 1)] + (*month == 2 && leap ? 1 : 0);
}

// ---- page enumeration ------------------------------------------------------

bool isIndexName(std::string_view base) {
  const auto stem = lowerAscii(stemOf(base));
  return stem == "readme" || stem == "index";
}

bool excluded(const std::vector<std::string>& patterns, std::string_view root_relative, std::string_view source) {
  std::string_view source_relative;
  if (!source.empty() && root_relative.size() > source.size() && root_relative.starts_with(source) &&
      root_relative[source.size()] == '/') {
    source_relative = root_relative.substr(source.size() + 1);
  }
  for (const auto& pattern : patterns) {
    if (docsPatternMatches(pattern, root_relative)) return true;
    if (!source_relative.empty() && docsPatternMatches(pattern, source_relative)) return true;
  }
  return false;
}

// ---- reading the tree's files ---------------------------------------------
//
// Every file a site takes from its tree -- a page, an include or snippet, a
// config, a logo, an asset -- is opened through treeFile, never by a plain
// path: each directory on the way and the file itself are opened without
// following a symbolic link. A link committed to the repository
// (`docs/system -> /etc`) therefore cannot lead outside it, not even as an
// intermediate directory, and nothing can swap a component between the check
// and the read. Only the root itself may be reached through a link (`/tmp` on
// macOS is one); it is where the user pointed ckdocs.

using platform::TreeFile;
using platform::TreeFileStatus;
TreeFile treeFile(const fs::path& root, std::string_view relative, std::uintmax_t limit, bool read) {
  const auto normalized = normalizePath(relative);
  if (!normalized || normalized->empty()) return {};
  std::vector<std::string> parts;
  for (const auto part : splitPath(*normalized)) parts.emplace_back(part);
  return platform::readTreeFile(root, parts, limit, read, true);
}

// Whether `relative` is a regular file of the tree, reached without links.
bool isTreeFile(const fs::path& root, std::string_view relative) {
  return treeFile(root, relative, std::numeric_limits<std::uintmax_t>::max(), false).status == TreeFileStatus::Ok;
}

// Its content, when it is a regular file of the tree of at most `limit` bytes.
std::optional<std::string> readTreeFile(const fs::path& root, std::string_view relative, std::uintmax_t limit) {
  auto file = treeFile(root, relative, limit, true);
  if (file.status != TreeFileStatus::Ok) return std::nullopt;
  return std::move(file.content);
}

// Why a file that a page or the configuration names cannot become part of the
// site, as the end of a sentence about it; empty when it can. Every file that
// enters a site besides its pages passes here.
std::string unpublishable(const fs::path& root, const DocsTree& files, const std::vector<std::string>& publish,
                          const std::string& path, std::uintmax_t limit) {
  if (docsPathIsGitInternal(path)) return files.refusal(path, publish);
  const auto file = treeFile(root, path, limit, false);
  switch (file.status) {
    case TreeFileStatus::Ok: return files.refusal(path, publish);
    case TreeFileStatus::Missing: return "does not exist";
    case TreeFileStatus::NotRegular: return "is not a regular file (a symbolic link, or a path through one, is never followed)";
    case TreeFileStatus::TooLarge:
      return limit == kMaximumMarkdownInputBytes ? "exceeds the 512 KiB include limit" : "exceeds the file size limit";
    case TreeFileStatus::Unreadable: break;
  }
  return "cannot be read";
}

bool hasPartialComponent(std::string_view path) {
  for (const auto part : splitPath(path)) {
    if (!part.empty() && part.front() == '_') return true;
  }
  return false;
}

// ---- page metadata ---------------------------------------------------------

// The text of the body's first level-1 heading, as an outline entry would
// have it. A body past the renderer's bounds has none here; rendering the page
// says what is wrong with it.
std::string firstHeading(std::string_view body) {
  try {
    return markdownTitle(body);
  } catch (const std::length_error&) {
    return {};
  }
}

struct OrderKey {
  bool ordered = false;
  int order = 0;
  std::string name;
  bool operator<(const OrderKey& other) const {
    if (ordered != other.ordered) return ordered;
    if (ordered && order != other.order) return order < other.order;
    return name < other.name;
  }
};

OrderKey keyFor(const DocsPage& page, std::string name) {
  return OrderKey{page.nav_order.has_value(), page.nav_order.value_or(0), std::move(name)};
}

// The derived navigation tree: one node per directory of the source.
struct DirNode {
  std::string name;
  std::optional<std::size_t> index_page;  // its README/index page
  std::vector<std::size_t> pages;
  std::vector<DirNode> children;

  DirNode& child(std::string_view component) {
    for (auto& existing : children) {
      if (existing.name == component) return existing;
    }
    children.push_back(DirNode{std::string(component), std::nullopt, {}, {}});
    return children.back();
  }
};

void flattenInto(const DocsNavItem& item, std::vector<DocsNavItem>& out) {
  if (item.page) out.push_back(DocsNavItem{item.title, item.page, {}, {}});
  for (const auto& child : item.children) flattenInto(child, out);
}

// A page's title in navigation: its `sidebar_label`, else its title.
const std::string& navTitle(const DocsPage& page) { return page.nav_title.empty() ? page.title : page.nav_title; }

DocsNavItem convertNode(const DirNode& node, const std::vector<DocsPage>& pages, std::size_t depth) {
  DocsNavItem item;
  item.title = node.index_page ? navTitle(pages[*node.index_page]) : docsTitleFromFilename(node.name);
  item.page = node.index_page;
  struct Child {
    OrderKey key;
    DocsNavItem item;
  };
  std::vector<Child> children;
  for (const auto index : node.pages) {
    children.push_back({keyFor(pages[index], std::string(basenameOf(pages[index].source))),
                        DocsNavItem{navTitle(pages[index]), index, {}, {}}});
  }
  for (const auto& child : node.children) {
    OrderKey key{false, 0, child.name};
    if (child.index_page) key = keyFor(pages[*child.index_page], child.name);
    children.push_back({key, convertNode(child, pages, depth + 1)});
  }
  std::stable_sort(children.begin(), children.end(), [](const Child& a, const Child& b) { return a.key < b.key; });
  for (auto& child : children) {
    // A tab is depth 1 and groups stop at depth 3, as for a configured nav;
    // a directory that would be deeper is listed flat inside its parent.
    if (!child.item.children.empty() && depth + 1 >= kMaximumDocsNavDepth) flattenInto(child.item, item.children);
    else item.children.push_back(std::move(child.item));
  }
  return item;
}

void collectReadingOrder(const DocsNavItem& item, std::vector<std::size_t>& out) {
  if (item.page) out.push_back(*item.page);
  for (const auto& child : item.children) collectReadingOrder(child, out);
}

void resolveNav(const std::vector<DocsNavEntry>& entries, std::vector<DocsNavItem>& out,
                const std::map<std::string, std::size_t>& by_source, const std::vector<DocsPage>& pages,
                const std::map<std::string, std::string>& skipped, std::vector<bool>& mentioned,
                const std::function<void(std::string)>& warn) {
  for (const auto& entry : entries) {
    DocsNavItem item;
    item.title = entry.title;
    item.url = entry.url;
    // A page left out of the site was already reported as such.
    if (!entry.page.empty() && skipped.count(entry.page) == 0) {
      const auto found = by_source.find(entry.page);
      if (found == by_source.end()) siteError("nav names '" + entry.page + "', which is not a page of the site");
      if (item.title.empty()) item.title = navTitle(pages[found->second]);
      if (mentioned[found->second]) {
        if (warn) warn(entry.page + ": named more than once in nav; ignoring duplicate entry");
      } else {
        item.page = found->second;
        mentioned[found->second] = true;
      }
    }
    if (item.title.empty()) item.title = docsTitleFromFilename(entry.page);
    resolveNav(entry.pages, item.children, by_source, pages, skipped, mentioned, warn);
    if (!item.page && item.url.empty() && item.children.empty()) continue;  // nothing of it is left
    out.push_back(std::move(item));
  }
}

}  // namespace

std::string docsTitleFromFilename(std::string_view name) {
  auto base = basenameOf(name);
  if (hasMarkdownExtension(base)) base = stemOf(base);
  std::size_t digits = 0;
  while (digits < base.size() && std::isdigit(static_cast<unsigned char>(base[digits])) != 0) ++digits;
  if (digits > 0 && digits + 1 < base.size() && (base[digits] == '-' || base[digits] == '_')) base.remove_prefix(digits + 1);
  std::string title;
  for (const char byte : base) title.push_back(byte == '-' || byte == '_' ? ' ' : byte);
  while (!title.empty() && title.back() == ' ') title.pop_back();
  while (!title.empty() && title.front() == ' ') title.erase(title.begin());
  if (title.empty()) title = std::string(base);
  if (!title.empty() && title.front() >= 'a' && title.front() <= 'z') title.front() = static_cast<char>(title.front() - 'a' + 'A');
  return title;
}

DocsConfig parseDocsConfig(std::string_view yaml) {
  const Node root = parseYamlSubset(yaml, kDocsConfigDialect);
  const Node* sites = findEntry(root, "sites");
  if (sites != nullptr) {
    // A portal: the page-tree keys describe one site, so they live in that
    // site's own config instead.
    for (const auto* key : {"source", "nav", "search", "exclude", "front_matter", "toc", "markdown", "i18n", "redirects"}) {
      if (const Node* misplaced = findEntry(root, key)) {
        malformed(std::string("'") + key + "' belongs to a site's own config when 'sites' is given", misplaced->line);
      }
    }
  }
  rejectUnknownKeys(root, {"version", "site", "source", "home", "exclude", "nav", "search", "llms", "front_matter", "sites", "i18n",
                           "ui", "toc", "markdown", "publish", "redirects"});
  const Node* version = findEntry(root, "version");
  if (version == nullptr) malformed("the config is missing 'version'", root.line);
  const auto& version_text = scalarOf(*version, "version to be a number");
  int version_value = 0;
  const auto [end, error] = std::from_chars(version_text.data(), version_text.data() + version_text.size(), version_value);
  if (error != std::errc{} || end != version_text.data() + version_text.size() || version_value != 1) {
    malformed("version must be 1", root.line);
  }

  DocsConfig config;
  const Node* site = findEntry(root, "site");
  if (site == nullptr) malformed("the config is missing 'site'", root.line);
  requireKind(*site, Node::Kind::Mapping, "site to be a mapping");
  rejectUnknownKeys(*site, {"title", "brand", "logo", "favicon", "description", "footer", "links", "selector", "stylesheet", "script",
                            "url", "lang", "image", "edit_url", "last_changed"});
  if (const Node* lang = findEntry(*site, "lang")) config.lang = languageOf(*lang, "site.lang");
  if (const Node* url = findEntry(*site, "url")) {
    config.url = scalarOf(*url, "site.url");
    const auto lowered = lowerAscii(config.url.substr(0, 8));
    if (!isValidLinkUrl(config.url) || (!lowered.starts_with("http://") && !lowered.starts_with("https://")) ||
        config.url.find_first_of("?#") != std::string::npos) {
      malformed("site.url must be an absolute http(s) URL without a query or fragment", url->line);
    }
    if (config.url.back() != '/') config.url += '/';
  }
  const Node* title = findEntry(*site, "title");
  if (title == nullptr) malformed("site needs a 'title'", site->line);
  config.title = titleOf(*title, "site.title");
  if (const Node* brand = findEntry(*site, "brand")) config.brand = titleOf(*brand, "site.brand");
  if (const Node* logo = findEntry(*site, "logo")) config.logo = pathOf(*logo, "site.logo");
  if (const Node* favicon = findEntry(*site, "favicon")) config.favicon = pathOf(*favicon, "site.favicon");
  if (const Node* stylesheet = findEntry(*site, "stylesheet")) config.stylesheet = pathOf(*stylesheet, "site.stylesheet");
  if (const Node* script = findEntry(*site, "script")) {
    config.script = pathOf(*script, "site.script");
    const auto lowered = lowerAscii(config.script);
    if (!(lowered.size() > 3 && lowered.ends_with(".js")) && !(lowered.size() > 4 && lowered.ends_with(".mjs"))) {
      malformed("site.script must name a .js or .mjs file", script->line);
    }
  }
  if (const Node* image = findEntry(*site, "image")) config.image = pathOf(*image, "site.image");
  if (sites != nullptr) {
    for (const auto* key : {"edit_url", "last_changed"}) {
      if (const Node* misplaced = findEntry(*site, key)) {
        malformed(std::string("site.") + key + " belongs to a site's own config when 'sites' is given", misplaced->line);
      }
    }
  }
  if (const Node* edit = findEntry(*site, "edit_url")) {
    config.edit_url = scalarOf(*edit, "site.edit_url");
    const auto lowered = lowerAscii(config.edit_url.substr(0, 8));
    if (!isValidLinkUrl(config.edit_url) || (!lowered.starts_with("http://") && !lowered.starts_with("https://")) ||
        config.edit_url.find("{path}") == std::string::npos) {
      malformed("site.edit_url must be an http(s) URL with {path} where the page's path in the repository goes", edit->line);
    }
  }
  if (const Node* changed = findEntry(*site, "last_changed")) config.last_changed = booleanOf(*changed, "site.last_changed");
  for (const auto* key : {"description", "footer"}) {
    if (const Node* text = findEntry(*site, key)) {
      const auto value = scalarOf(*text, key);
      if (!isValidDocsText(value)) malformed(std::string("site.") + key + " is longer than 1024 bytes or has control characters", text->line);
      (std::string_view(key) == "description" ? config.description : config.footer) = value;
    }
  }
  if (const Node* links = findEntry(*site, "links")) {
    requireKind(*links, Node::Kind::Sequence, "site.links to be a list");
    if (links->items.size() > kMaximumDocsLinks) tooLarge("site has too many links");
    for (const Node& item : links->items) {
      requireKind(item, Node::Kind::Mapping, "each link to be a mapping with 'title' and 'url'");
      rejectUnknownKeys(item, {"title", "url", "icon"});
      const Node* link_title = findEntry(item, "title");
      const Node* url = findEntry(item, "url");
      if (link_title == nullptr || url == nullptr) malformed("a link needs both 'title' and 'url'", item.line);
      DocsLink link;
      link.title = titleOf(*link_title, "a link title");
      link.url = scalarOf(*url, "a link url");
      if (!isValidLinkUrl(link.url)) malformed("link url '" + link.url + "' must be http(s) or mailto", url->line);
      if (const Node* icon = findEntry(item, "icon")) {
        link.icon = scalarOf(*icon, "a link icon");
        if (link.icon != "github") malformed("link icon must be github", icon->line);
      }
      config.links.push_back(std::move(link));
    }
  }
  if (const Node* selector = findEntry(*site, "selector")) config.selector = parseSelector(*selector);

  if (const Node* source = findEntry(root, "source")) config.source = pathOf(*source, "source");
  if (const Node* home = findEntry(root, "home")) {
    config.home = pathOf(*home, "home");
    if (!hasMarkdownExtension(config.home)) malformed("home must be a Markdown page", home->line);
  }
  if (const Node* exclude = findEntry(root, "exclude")) {
    requireKind(*exclude, Node::Kind::Sequence, "exclude to be a list");
    if (exclude->items.size() > kMaximumDocsExcludes) tooLarge("too many exclude patterns");
    for (const Node& item : exclude->items) config.exclude.push_back(patternOf(item, "exclude"));
  }
  if (const Node* publish = findEntry(root, "publish")) {
    requireKind(*publish, Node::Kind::Sequence, "publish to be a list");
    if (publish->items.size() > kMaximumDocsPublished) tooLarge("too many publish patterns");
    for (const Node& item : publish->items) {
      config.publish.push_back(patternOf(item, "publish"));
      if (docsPathIsGitInternal(config.publish.back())) malformed("publish cannot name a Git directory", item.line);
    }
  }
  if (const Node* nav = findEntry(root, "nav")) {
    std::size_t count = 0;
    parseNavEntries(*nav, config.nav, 1, count);
  }
  if (const Node* redirects = findEntry(root, "redirects")) config.redirects = parseRedirects(*redirects);
  if (const Node* search = findEntry(root, "search")) {
    const auto value = scalarOf(*search, "search to be true or false");
    if (value != "true" && value != "false") malformed("search must be true or false", search->line);
    config.search = value == "true";
  }
  if (const Node* llms = findEntry(root, "llms")) {
    const auto value = scalarOf(*llms, "llms to be true or false");
    if (value != "true" && value != "false") malformed("llms must be true or false", llms->line);
    config.llms = value == "true";
  }
  if (const Node* front_matter = findEntry(root, "front_matter")) {
    config.foreign_front_matter_keys = parseForeignFrontMatterKeys(*front_matter);
  }
  if (const Node* ui = findEntry(root, "ui")) config.ui = parseUiText(*ui, "ui");
  if (const Node* toc = findEntry(root, "toc")) parseToc(*toc, config);
  if (const Node* markdown = findEntry(root, "markdown")) {
    requireKind(*markdown, Node::Kind::Mapping, "markdown to be a mapping");
    rejectUnknownKeys(*markdown, {"line_numbers"});
    if (const Node* numbers = findEntry(*markdown, "line_numbers")) config.line_numbers = booleanOf(*numbers, "markdown.line_numbers");
  }
  if (const Node* i18n = findEntry(root, "i18n")) {
    parseI18n(*i18n, config);
    for (const auto& locale : config.locales) {
      if (lowerAscii(locale.lang) == lowerAscii(config.lang.empty() ? "en" : config.lang)) {
        malformed("locale '" + locale.lang + "' is the site's own language (site.lang)", i18n->line);
      }
    }
  }
  if (sites != nullptr) config.sites = parseSiteEntries(*sites);
  return config;
}

DocsConfig readDocsConfig(const fs::path& root) {
  const auto file = treeFile(root, "ckdocs.yml", kMaximumDocsConfigBytes + 1, true);
  if (file.status == TreeFileStatus::Missing) return DocsConfig{};
  if (file.status == TreeFileStatus::NotRegular) siteError("ckdocs.yml is not a regular file");
  if (file.status != TreeFileStatus::Ok) siteError("cannot read ckdocs.yml");
  return parseDocsConfig(file.content);
}

namespace {

using Warn = std::function<void(const std::string&)>;

// A front matter `slug`: a path of letters, digits, `.`, `_`, `~` and `-`
// components, optionally rooted with `/` or ending in `/`.
bool isValidSlug(std::string_view slug) {
  if (slug.empty() || slug.size() > 256) return false;
  if (slug == "/") return true;
  const auto body = slug.substr(slug.front() == '/' ? 1 : 0);
  if (body.empty()) return false;
  for (const auto part : splitPath(body.back() == '/' ? body.substr(0, body.size() - 1) : body)) {
    if (part.empty() || part == "." || part == ".." || part.front() == '.') return false;
    if (!std::all_of(part.begin(), part.end(), [](unsigned char byte) {
          return std::isalnum(byte) != 0 || byte == '.' || byte == '_' || byte == '~' || byte == '-';
        })) {
      return false;
    }
  }
  return body.find("//") == std::string_view::npos;
}

// The output path a slug gives a page whose own output directory is `directory`.
std::string slugOutput(std::string_view slug, std::string_view directory) {
  std::string path;
  if (slug.front() == '/') path = std::string(slug.substr(1));
  else path = directory.empty() ? std::string(slug) : std::string(directory) + "/" + std::string(slug);
  if (path.empty() || path.back() == '/') return path + "index.html";
  if (lowerAscii(path).ends_with(".html")) return path;
  return path + ".html";
}

// Reads one page's front matter into `page`. A value ckdocs cannot use is
// reported and ignored; `draft` receives `draft: true`.
class FrontMatterReader {
 public:
  FrontMatterReader(DocsPage& page, const DocsConfig& config, const Warn& warn, const std::string& file)
      : page_(page), config_(config), warn_(warn), file_(file) {}

  void read(const YamlNode& data, bool& draft) {
    for (const auto& [key, value] : data.entries) apply(key, value, draft);
    if (page_.toc_min_level > page_.toc_max_level) {
      problem("toc_min_heading_level is greater than toc_max_heading_level; the site's levels are used");
      page_.toc_min_level = config_.toc_min_level;
      page_.toc_max_level = config_.toc_max_level;
    }
  }

 private:
  DocsPage& page_;
  const DocsConfig& config_;
  const Warn& warn_;
  const std::string& file_;

  void problem(const std::string& message) { warn_(file_ + ": " + message); }

  std::optional<std::string> scalar(const std::string& key, const YamlNode& value) {
    if (value.kind == YamlNode::Kind::Scalar) return value.scalar;
    problem("front matter " + key + " must be a single value; ignored");
    return std::nullopt;
  }

  std::optional<bool> boolean(const std::string& key, const YamlNode& value) {
    const auto text = scalar(key, value);
    if (!text) return std::nullopt;
    if (*text == "true" || *text == "false") return *text == "true";
    problem(key + " '" + *text + "' is not true or false; ignored");
    return std::nullopt;
  }

  std::optional<int> level(const std::string& key, const std::string& text) {
    if (text.size() == 1 && text[0] >= '1' && text[0] <= '6') return text[0] - '0';
    problem(key + " '" + text + "' is not a heading level from 1 to 6; ignored");
    return std::nullopt;
  }

  // A one-line text. A `|` or `>` block's line breaks become spaces, so a
  // long description may be wrapped in the file.
  std::optional<std::string> text(const std::string& key, const YamlNode& value, std::size_t limit, bool required) {
    auto result = scalar(key, value);
    if (!result) return std::nullopt;
    if (result->find('\n') != std::string::npos) {
      std::string joined;
      for (const char byte : *result) {
        if (byte == '\n') {
          if (!joined.empty() && joined.back() != ' ') joined += ' ';
        } else {
          joined += byte;
        }
      }
      while (!joined.empty() && joined.back() == ' ') joined.pop_back();
      result = std::move(joined);
    }
    if ((required && result->empty()) || result->size() > limit || !isValidUtf8(*result) || !printable(*result)) {
      problem("front matter " + key + (required ? " is empty, too long, or has control characters; ignored"
                                                 : " is too long or has control characters; ignored"));
      return std::nullopt;
    }
    return result;
  }

  // A list of short labels: a sequence, or one value.
  std::vector<std::string> labels(const std::string& key, const YamlNode& value) {
    std::vector<const YamlNode*> items;
    if (value.kind == YamlNode::Kind::Sequence) {
      for (const auto& item : value.items) items.push_back(&item);
    } else if (value.kind == YamlNode::Kind::Scalar) {
      items.push_back(&value);
    } else {
      problem("front matter " + key + " must be a list; ignored");
      return {};
    }
    std::vector<std::string> result;
    for (const YamlNode* item : items) {
      if (item->kind != YamlNode::Kind::Scalar || item->scalar.empty() || item->scalar.size() > kMaximumDocsTagBytes ||
          !isValidUtf8(item->scalar) || !printable(item->scalar)) {
        problem("a " + key + " entry is not a single line of 1 to 64 bytes; ignored");
        continue;
      }
      if (result.size() >= kMaximumDocsPageTags) {
        problem(key + " has more than 32 entries; the rest are ignored");
        break;
      }
      if (std::find(result.begin(), result.end(), item->scalar) == result.end()) result.push_back(item->scalar);
    }
    return result;
  }

  void pagerLink(const std::string& key, const YamlNode& value, DocsPagerLink& link) {
    if (value.kind == YamlNode::Kind::Scalar) {
      if (value.scalar == "false" || value.scalar == "null" || value.scalar == "~" || value.scalar.empty()) {
        link.hidden = true;
      } else if (isSafeLinkTarget(value.scalar)) {
        link.target = value.scalar;
      } else {
        problem(key + " '" + value.scalar + "' is not a page path; ignored");
      }
      return;
    }
    if (value.kind != YamlNode::Kind::Mapping) {
      problem(key + " must be false, a page, or {text, link}; ignored");
      return;
    }
    for (const auto& [name, item] : value.entries) {
      if (name == "text") {
        if (auto label = text(key + ".text", item, kMaximumDocsTitleBytes, true)) link.text = *label;
      } else if (name == "link") {
        if (item.kind == YamlNode::Kind::Scalar && isSafeLinkTarget(item.scalar)) link.target = item.scalar;
        else problem(key + ".link is not a page path; ignored");
      } else {
        problem(key + " has no '" + name + "'; ignored");
      }
    }
  }

  bool foreign(const std::string& key) const {
    const auto& keys = config_.foreign_front_matter_keys;
    return std::find(keys.begin(), keys.end(), key) != keys.end();
  }

  static bool isSafeLinkTarget(std::string_view target) {
    return !target.empty() && target.size() <= kMaximumDocsUrlBytes && printable(target) &&
           target.find_first_of(" \"<>\\") == std::string_view::npos;
  }

  void apply(const std::string& key, const YamlNode& value, bool& draft) {
    if (key == "title") {
      if (auto line = text(key, value, kMaximumDocsTitleBytes, true)) {
        page_.title = *line;
        page_.title_given = true;
      }
    } else if (key == "description") {
      if (auto line = text(key, value, kMaximumDocsTextBytes, false)) page_.description = *line;
    } else if (key == "author") {
      if (auto line = text(key, value, kMaximumDocsTitleBytes, true)) page_.author = *line;
    } else if (key == "sidebar_label") {
      if (auto line = text(key, value, kMaximumDocsTitleBytes, true)) page_.nav_title = *line;
    } else if (key == "nav_order" || key == "sidebar_position") {
      if (const auto number = scalar(key, value)) {
        int order = 0;
        const auto [end, parse_error] = std::from_chars(number->data(), number->data() + number->size(), order);
        if (parse_error == std::errc{} && end == number->data() + number->size()) page_.nav_order = order;
        else problem(key + " '" + *number + "' is not an integer; ignored");
      }
    } else if (key == "nav_exclude") {
      if (const auto flag = boolean(key, value)) page_.nav_exclude = *flag;
    } else if (key == "unlisted") {
      if (const auto flag = boolean(key, value); flag && *flag) {
        page_.unlisted = true;
        page_.nav_exclude = true;
        page_.search = false;
      }
    } else if (key == "date") {
      if (const auto day = scalar(key, value)) {
        if (isCalendarDate(*day)) page_.date = *day;
        else problem("date '" + *day + "' is not a YYYY-MM-DD calendar date; ignored");
      }
    } else if (key == "slug") {
      if (const auto slug = scalar(key, value)) {
        if (isValidSlug(*slug)) page_.slug = *slug;
        else problem("slug '" + *slug + "' must be a path of letters, digits, '.', '_', '~' and '-'; ignored");
      }
    } else if (key == "tags") {
      page_.tags = labels(key, value);
    } else if (key == "keywords") {
      page_.keywords = labels(key, value);
    } else if (key == "layout") {
      if (const auto layout = scalar(key, value)) {
        if (*layout == "doc" || *layout == "page" || *layout == "home") page_.layout = *layout;
        else problem("layout '" + *layout + "' is not doc, page or home; ignored");
      }
    } else if (key == "sidebar") {
      if (const auto flag = boolean(key, value)) page_.sidebar = *flag;
    } else if (key == "toc") {
      if (const auto flag = boolean(key, value)) page_.toc = *flag;
    } else if (key == "hide_table_of_contents") {
      if (const auto flag = boolean(key, value)) page_.toc = !*flag;
    } else if (key == "toc_min_heading_level" || key == "toc_max_heading_level") {
      if (const auto number = scalar(key, value)) {
        if (const auto found = level(key, *number)) (key == "toc_min_heading_level" ? page_.toc_min_level : page_.toc_max_level) = *found;
      }
    } else if (key == "outline") {
      // VitePress's form: false, one level, [min, max], or deep (2 to 6).
      if (value.kind == YamlNode::Kind::Sequence && value.items.size() == 2 && value.items[0].kind == YamlNode::Kind::Scalar &&
          value.items[1].kind == YamlNode::Kind::Scalar) {
        const auto first = level(key, value.items[0].scalar);
        const auto last = level(key, value.items[1].scalar);
        if (first && last) {
          page_.toc_min_level = *first;
          page_.toc_max_level = *last;
        }
      } else if (const auto setting = scalar(key, value)) {
        if (*setting == "false") page_.toc = false;
        else if (*setting == "deep") page_.toc_min_level = 2, page_.toc_max_level = 6;
        else if (const auto found = level(key, *setting)) page_.toc_min_level = page_.toc_max_level = *found;
      }
    } else if (key == "pager") {
      if (const auto flag = boolean(key, value)) page_.pager = *flag;
    } else if (key == "prev" || key == "pagination_prev") {
      pagerLink(key, value, page_.prev);
    } else if (key == "next" || key == "pagination_next") {
      pagerLink(key, value, page_.next);
    } else if (key == "search") {
      if (const auto flag = boolean(key, value)) page_.search = *flag;
    } else if (key == "draft") {
      if (const auto flag = boolean(key, value)) draft = *flag;
    } else if (key == "hide_title") {
      if (const auto flag = boolean(key, value)) page_.hide_title = *flag;
    } else if (key == "page_class") {
      if (const auto classes = scalar(key, value)) {
        const bool valid = !classes->empty() && classes->size() <= 128 &&
                           std::all_of(classes->begin(), classes->end(), [](unsigned char byte) {
                             return std::isalnum(byte) != 0 || byte == '-' || byte == '_' || byte == ' ';
                           });
        if (valid) page_.page_class = *classes;
        else problem("page_class must be class names of letters, digits, '-' and '_'; ignored");
      }
    } else if (key == "lang") {
      if (const auto lang = scalar(key, value)) {
        if (isValidDocsLanguageTag(*lang)) page_.lang = *lang;
        else problem("lang '" + *lang + "' is not a language tag such as en, de or pt-BR; ignored");
      }
    } else if ((key == "script" || key == "scripts") && !foreign(key)) {
      std::vector<const YamlNode*> items;
      if (value.kind == YamlNode::Kind::Sequence) {
        for (const auto& item : value.items) items.push_back(&item);
      } else {
        items.push_back(&value);
      }
      for (const YamlNode* item : items) {
        if (page_.scripts.size() >= kMaximumDocsPageScripts) {
          problem(key + " has more than " + std::to_string(kMaximumDocsPageScripts) + " entries; the rest are ignored");
          break;
        }
        if (item->kind != YamlNode::Kind::Scalar || item->scalar.empty() || !isValidDocsText(item->scalar)) {
          problem("a " + key + " entry is not a valid path; ignored");
          continue;
        }
        const auto lowered = lowerAscii(item->scalar);
        if (!(lowered.size() > 3 && lowered.ends_with(".js")) && !(lowered.size() > 4 && lowered.ends_with(".mjs"))) {
          problem(key + " entry '" + item->scalar + "' must name a .js or .mjs file; ignored");
          continue;
        }
        page_.scripts.push_back(item->scalar);
      }
    } else if (key == "redirect_from" && !foreign(key)) {
      std::vector<const YamlNode*> items;
      if (value.kind == YamlNode::Kind::Sequence) {
        for (const auto& item : value.items) items.push_back(&item);
      } else {
        items.push_back(&value);
      }
      if (items.size() > kMaximumDocsPageRedirects) {
        problem("redirect_from has more than 32 entries; the rest are ignored");
        items.resize(kMaximumDocsPageRedirects);
      }
      for (const YamlNode* item : items) {
        if (item->kind == YamlNode::Kind::Scalar && !item->scalar.empty()) page_.redirect_from.push_back(item->scalar);
        else problem("a redirect_from entry is not a path; ignored");
      }
    } else if (key == "hero" || key == "features") {
      // Read by parseHome when the page's layout is `home`.
    } else if (foreign(key)) {
      // Another tool's key: accepted silently, and carried when it fits a meta tag.
      if (value.kind == YamlNode::Kind::Scalar && isValidDocsText(value.scalar)) page_.foreign_front_matter.emplace_back(key, value.scalar);
    } else {
      problem("unknown front matter key '" + key + "' ignored; list it under front_matter.foreign_keys in ckdocs.yml if another tool reads it");
    }
  }
};

// The page tree a config names: `source`, else `docs/` when it exists, else the root.
std::string effectiveSource(const fs::path& root, const DocsConfig& config) {
  std::error_code error;
  if (!config.source.empty()) {
    std::string source = config.source;
    while (source.size() > 1 && source.back() == '/') source.pop_back();
    return source;
  }
  return fs::is_directory(root / "docs", error) ? std::string("docs") : std::string();
}

std::string treeRelative(const std::string& file, const std::string& source) {
  if (source.empty()) return file;
  if (file.size() > source.size() && file.starts_with(source) && file[source.size()] == '/') return file.substr(source.size() + 1);
  return file;
}

// One language's site: the default language's (`original` null) or a
// translation of it (`locale` set), which takes over the pages it lacks
// from `original` unless its fallback is off.
DocsSiteModel loadTree(const fs::path& root, const DocsConfig& config, const std::shared_ptr<const DocsTree>& files,
                       std::vector<std::string>* warnings, const DocsSiteModel* original, const DocsLocaleEntry* locale) {
  const Warn warn = [warnings](const std::string& message) {
    if (warnings != nullptr) warnings->push_back(message);
  };
  DocsSiteModel model;
  model.root = root;
  model.files = files;
  model.config = config;
  std::error_code error;

  // The page tree.
  if (!config.source.empty() && !fs::is_directory(root / config.source, error)) {
    siteError("source directory '" + config.source + "' does not exist");
  }
  model.source = effectiveSource(root, config);
  model.title = config.title.empty() ? fs::absolute(root).lexically_normal().filename().string() : config.title;
  if (model.title.empty() || model.title == "/" || model.title == ".") model.title = "Documentation";
  model.lang = config.lang.empty() ? std::string("en") : config.lang;
  model.language_label = locale != nullptr ? locale->label : config.language_label;
  if (model.language_label.empty()) model.language_label = docsLanguageName(model.lang);
  model.ui = docsUiTextFor(model.lang);
  for (const auto& [key, text] : config.ui) setDocsUiText(model.ui, key, text);

  std::vector<std::string> candidates;
  for (const auto& file : files->pageFiles(model.source)) {
    if (!hasMarkdownExtension(file) || !isSafeRelativePath(file)) continue;
    if (excluded(config.exclude, file, model.source)) continue;
    // A file or directory whose name starts with `_` holds partials: parts
    // pages include, never pages of their own.
    if (hasPartialComponent(treeRelative(file, model.source))) continue;
    if (!isTreeFile(root, file)) {
      if (files->repository() && !fs::exists(root / file, error)) warn(file + ": tracked but missing on disk; skipped");
      continue;
    }
    candidates.push_back(file);
  }

  const auto has = [&candidates](std::string_view file) {
    return std::find(candidates.begin(), candidates.end(), file) != candidates.end();
  };
  // The home page: configured; else the source tree's own README/index (a
  // documentation tree's landing page); else the repository's README -- but
  // a translation never takes the repository's README, which is in the
  // default language; it falls back to the default home instead.
  std::string home;
  if (!config.home.empty()) {
    if (!has(config.home)) {
      siteError("home page '" + config.home + "' is not a page of the site (missing, excluded, or outside the source)");
    }
    home = config.home;
  } else {
    for (const auto* name : {"README.md", "index.md"}) {
      const auto candidate = joinPath(model.source, name);
      if (has(candidate)) {
        home = candidate;
        break;
      }
    }
    if (home.empty() && !model.source.empty() && original == nullptr && has("README.md")) home = "README.md";
  }
  const bool root_outside_source = !model.source.empty();
  std::vector<std::string> selected;
  for (const auto& file : candidates) {
    const bool inside = !root_outside_source || file.starts_with(model.source + "/");
    if (inside || file == home) selected.push_back(file);
  }
  if (selected.empty() && original == nullptr) {
    siteError("no Markdown pages found under '" + (model.source.empty() ? std::string(".") : model.source) + "'" +
              (files->repository() ? "; inside a Git repository only files Git tracks are pages (git add)" : ""));
  }
  if (selected.size() > kMaximumDocsPages) siteError("the site has more than 4096 pages");
  if (home.empty() && original == nullptr) home = selected.front();

  // Each page's metadata and output path.
  std::map<std::string, std::size_t> by_output;
  const auto place = [&](DocsPage page) {
    const auto [existing, inserted] = by_output.try_emplace(page.output, model.pages.size());
    if (!inserted) {
      siteError("'" + model.pages[existing->second].source + "' and '" + page.source + "' would both be written to '" +
                page.output + "'; exclude or rename one of them");
    }
    model.pages.push_back(std::move(page));
  };
  for (const auto& file : selected) {
    DocsPage page;
    page.source = file;
    page.home = file == home;
    page.toc_min_level = config.toc_min_level;
    page.toc_max_level = config.toc_max_level;
    auto file_read = treeFile(root, file, kMaximumMarkdownInputBytes, true);
    std::optional<std::string> content;
    if (file_read.status == TreeFileStatus::Ok) content = std::move(file_read.content);
    std::string unusable;
    if (!content) {
      unusable = file_read.status == TreeFileStatus::TooLarge ? "exceeds the 512 KiB page limit" : "cannot be read";
    } else if (!isValidUtf8(*content)) {
      unusable = "is not valid UTF-8";
    }
    if (!unusable.empty()) {
      // One such file must not stop the whole site; the home page must exist.
      if (page.home) siteError("the home page '" + file + "' " + unusable);
      warn(file + ": " + unusable + "; left out of the site (split it, or list it under exclude in ckdocs.yml)");
      model.skipped.emplace(file, unusable);
      continue;
    }
    std::string body = *content;
    bool draft = false;
    if (const auto front = splitFrontMatter(*content)) {
      body = content->substr(front->body_offset);
      if (!front->error.empty()) {
        page.front_matter_error = front->error;
        warn(file + ": " + front->error);
      }
      FrontMatterReader(page, config, warn, file).read(front->structured, draft);
      // The landing page's banner and cards: on the home page only.
      if (front->error.empty() && page.layout == "home") {
        try {
          if (!page.home) throw std::runtime_error("layout: home is only valid on the home page");
          page.landing = parseHome(front->structured);
          if (page.title.empty() && !page.landing->name.empty()) page.title = page.landing->name;
          if (page.description.empty()) page.description = page.landing->tagline;
        } catch (const std::exception& failure) {
          std::string message = failure.what();
          if (message.starts_with("ckdocs.yml: ")) message.erase(0, 12);
          warn(file + ": landing page: " + message);
          page.layout = "doc";
        }
      }
    }
    if (draft && !config.drafts) {
      if (page.home) siteError("the home page '" + file + "' is a draft (draft: true)");
      model.skipped.emplace(file, "is a draft (draft: true)");
      continue;
    }
    if (page.title.empty()) page.title = firstHeading(body);
    if (page.title.empty()) {
      const auto base = basenameOf(file);
      if (isIndexName(base)) {
        const auto directory = directoryOf(file);
        page.title = page.home || directory.empty() ? model.title : docsTitleFromFilename(basenameOf(directory));
      } else {
        page.title = docsTitleFromFilename(base);
      }
    }
    page.counterpart = page.home ? std::string() : treeRelative(file, model.source);
    if (page.counterpart == "404.md") {
      page.not_found = page.unlisted = page.nav_exclude = true;
      page.search = page.pager = false;
    }
    if (original != nullptr) {
      page.alias = page.home ? original->pages[original->home].source : joinPath(original->source, page.counterpart);
    }
    if (page.home) {
      page.output = "index.html";
    } else {
      const auto& relative = page.counterpart;
      const auto directory = directoryOf(relative);
      const auto base = basenameOf(relative);
      const std::string prefix = directory.empty() ? std::string() : std::string(directory) + "/";
      page.output = !page.slug.empty() ? slugOutput(page.slug, directory)
                    : isIndexName(base) ? prefix + "index.html"
                                        : prefix + std::string(stemOf(base)) + ".html";
      if (!page.slug.empty() && page.output == "index.html") {
        siteError("'" + file + "' would replace the home page: its slug names the site root");
      }
    }
    place(std::move(page));
  }

  // A translation takes over every page it does not have from the default
  // language, at the same place, marked so the reader learns why.
  if (original != nullptr && locale != nullptr && locale->fallback) {
    std::set<std::string> translated;
    for (const auto& page : model.pages) translated.insert(page.counterpart);
    for (const auto& page : original->pages) {
      if (translated.count(page.counterpart) != 0 || page.not_found) continue;
      DocsPage stand_in = page;
      stand_in.fallback = true;
      // (The default language's home page may lie outside its tree.)
      stand_in.alias = joinPath(model.source, page.home ? treeRelative(page.source, original->source) : page.counterpart);
      if (by_output.count(stand_in.output) != 0) continue;  // a translated page took its place under a slug
      place(std::move(stand_in));
    }
    for (const auto& [file, reason] : original->skipped) model.skipped.emplace(file, reason);
  }
  if (model.pages.empty()) siteError("no Markdown pages found under '" + (model.source.empty() ? std::string(".") : model.source) + "'");
  bool has_home = false;
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    if (model.pages[index].home) {
      model.home = index;
      has_home = true;
    }
  }
  if (!has_home) siteError("'" + model.source + "' has no README.md or index.md to be its home page, and fallback is off");

  // Pager overrides: `prev` and `next` name pages like a link does.
  std::map<std::string, std::size_t> by_source;
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    by_source.emplace(model.pages[index].source, index);
    if (!model.pages[index].alias.empty()) by_source.emplace(model.pages[index].alias, index);
  }
  for (auto& page : model.pages) {
    for (DocsPagerLink* link : {&page.prev, &page.next}) {
      if (link->target.empty()) continue;
      const auto target = link->target.front() == '/' ? std::optional<std::string>(link->target.substr(1))
                                                      : normalizePath(joinPath(directoryOf(page.source), link->target));
      const auto found = target ? by_source.find(*target) : by_source.end();
      if (found == by_source.end()) warn(page.source + ": prev/next '" + link->target + "' is not a page of the site; ignored");
      else link->page = found->second;
    }
  }

  // The addresses pages had before. One that a page has now is that page's: a
  // translation may still be where the default language's page was.
  std::map<std::string, DocsRedirect> redirects;
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    const auto& page = model.pages[index];
    for (const auto& former : page.redirect_from) {
      const auto output = formerOutput(former, directoryOf(page.counterpart));
      const auto ignore = [&](const std::string& reason) {
        if (!page.fallback) warn(page.source + ": redirect_from '" + former + "' " + reason + "; ignored");
      };
      if (!output) {
        ignore("is not the path of a former page");
      } else if (const auto taken = by_output.find(*output); taken != by_output.end()) {
        if (taken->second != index) ignore("is where '" + model.pages[taken->second].source + "' is written");
      } else if (const auto [other, inserted] = redirects.try_emplace(*output, DocsRedirect{*output, index, {}, {}, page.source, 0});
                 !inserted && other->second.page != index) {
        ignore("already leads to '" + model.pages[*other->second.page].source + "'");
      }
    }
  }
  for (const auto& entry : config.redirects) {
    const auto where = "redirects: '" + entry.from + "' ";
    DocsRedirect redirect{entry.from, std::nullopt, {}, entry.fragment, "ckdocs.yml", entry.line};
    if (!hasMarkdownExtension(entry.to) || entry.to.find("://") != std::string::npos) {
      redirect.url = entry.to;
    } else if (const auto found = by_source.find(entry.to); found != by_source.end()) {
      redirect.page = found->second;
    } else {
      if (original != nullptr) continue;  // not translated, and no fallback
      const auto left_out = model.skipped.find(entry.to);
      siteError(where + "leads to '" + entry.to + "', which " +
                (left_out == model.skipped.end() ? "is not a page of the site" : "was left out of the site: it " + left_out->second));
    }
    if (const auto taken = by_output.find(entry.from); taken != by_output.end()) {
      if (original != nullptr) continue;
      siteError(where + "is where '" + model.pages[taken->second].source + "' is written");
    }
    if (!redirects.emplace(entry.from, std::move(redirect)).second && original == nullptr) {
      siteError(where + "is named twice, in redirects or by a page's redirect_from");
    }
  }
  for (auto& [output, redirect] : redirects) model.redirects.push_back(std::move(redirect));

  // Tags, each with its pages in title order.
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    if (model.pages[index].unlisted) continue;
    for (const auto& tag : model.pages[index].tags) model.tags[tag].push_back(index);
  }
  for (auto& [tag, pages] : model.tags) {
    std::stable_sort(pages.begin(), pages.end(), [&](std::size_t a, std::size_t b) { return model.pages[a].title < model.pages[b].title; });
  }

  // Navigation.
  std::vector<bool> listed(model.pages.size(), false);
  const auto translateTitles = [&](auto&& self, std::vector<DocsNavItem>& items) -> void {
    if (locale == nullptr || locale->nav_titles.empty()) return;
    for (auto& item : items) {
      if (const auto found = locale->nav_titles.find(item.title); found != locale->nav_titles.end()) item.title = found->second;
      self(self, item.children);
    }
  };
  // A translation without a nav of its own follows the default language's,
  // each page swapped for its translation (or its fallback). When fallback is
  // disabled, untranslated pages (and sections left empty) are pruned instead
  // of causing a fatal missing-page error.
  std::vector<DocsNavEntry> nav = config.nav;
  if (original != nullptr && nav.empty() && !original->config.nav.empty()) {
    const bool prune_untranslated = locale != nullptr && !locale->fallback;
    const auto map = [&](auto&& self, std::vector<DocsNavEntry>& entries) -> void {
      std::vector<DocsNavEntry> kept;
      kept.reserve(entries.size());
      for (auto& entry : entries) {
        if (!entry.page.empty()) {
          const auto translation = joinPath(model.source, treeRelative(entry.page, original->source));
          const bool is_home = entry.page == original->pages[original->home].source;
          if (is_home) entry.page = model.pages[model.home].source;
          else if (by_source.count(translation) != 0) entry.page = model.pages[by_source[translation]].source;
          else if (by_source.count(entry.page) != 0) {}
          else if (prune_untranslated) {
            // A group outlives its own page: keep the name that page gave it.
            if (entry.title.empty() && !entry.pages.empty()) {
              for (const auto& page : original->pages) {
                if (page.source == entry.page) entry.title = navTitle(page);
              }
            }
            entry.page.clear();
          }
          else entry.page = translation;  // reported below as missing
        }
        self(self, entry.pages);
        if (!prune_untranslated || !entry.page.empty() || !entry.pages.empty() || !entry.url.empty()) {
          kept.push_back(std::move(entry));
        }
      }
      entries = std::move(kept);
    };
    nav = original->config.nav;
    map(map, nav);
  }
  if (!nav.empty()) {
    std::map<std::string, std::size_t> nav_sources;
    for (std::size_t index = 0; index < model.pages.size(); ++index) nav_sources.emplace(model.pages[index].source, index);
    resolveNav(nav, model.nav, nav_sources, model.pages, model.skipped, listed, warn);
  } else {
    model.nav.push_back(DocsNavItem{model.ui.home, model.home, {}, {}});
    listed[model.home] = true;
    DirNode tree;
    for (std::size_t index = 0; index < model.pages.size(); ++index) {
      const auto& page = model.pages[index];
      if (page.home || page.nav_exclude) continue;
      DirNode* node = &tree;
      std::string_view rest = page.counterpart;
      while (true) {
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos) break;
        node = &node->child(rest.substr(0, slash));
        rest = rest.substr(slash + 1);
      }
      if (isIndexName(rest) && node != &tree) node->index_page = index;
      else node->pages.push_back(index);
      listed[index] = true;
    }
    DocsNavItem top = convertNode(tree, model.pages, 0);
    for (auto& child : top.children) model.nav.push_back(std::move(child));
  }
  translateTitles(translateTitles, model.nav);
  for (const auto& tab : model.nav) collectReadingOrder(tab, model.reading_order);
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    if (listed[index]) continue;
    if (!nav.empty() && index != model.home && !model.pages[index].nav_exclude && !model.pages[index].fallback) {
      warn(model.pages[index].source + ": not named by nav; reachable from the site index only");
    }
    model.unlisted.push_back(index);
  }
  return model;
}

// Gives every page of the site, in all its languages, the day its source last
// changed (site.last_changed). A date a clone cannot know is left out, never
// guessed, and a note says so: it is the clone that lacks something, not the
// documentation.
void addLastChanged(DocsSiteModel& model) {
  const auto note = [&](const std::string& text) { model.notes.push_back("site.last_changed: " + text); };
  const auto& origin = model.files->origin();
  if (!origin) return note("there is no Git history here, so no page shows when it last changed");
  std::vector<DocsPage*> pages;
  std::set<std::string> sources;
  const auto collect = [&](DocsSiteModel& site) {
    for (auto& page : site.pages) {
      pages.push_back(&page);
      sources.insert(page.source);
    }
  };
  collect(model);
  for (auto& translation : model.translations) collect(translation);
  const auto history = docsLastChanged(*origin, sources);
  if (!history.error.empty()) return note(history.error);
  for (auto* page : pages) {
    if (const auto found = history.dates.find(page->source); found != history.dates.end()) page->last_changed = found->second;
  }
  if (history.unknown.empty()) return;
  note(std::to_string(history.unknown.size()) + " of " + std::to_string(sources.size()) +
       " pages show no date, because this clone holds only a part of the history; fetch all of it (in CI: fetch-depth: 0)");
}

}  // namespace

DocsSiteModel loadDocsSite(const fs::path& root, const DocsConfig& config, std::vector<std::string>* warnings,
                           std::shared_ptr<const DocsTree> files) {
  if (!config.sites.empty()) siteError("the config lists 'sites', so it describes a portal of several sites, not one site");
  std::error_code error;
  if (!fs::is_directory(root, error)) siteError("'" + root.string() + "' is not a directory");
  if (!files) files = DocsTree::open(root);
  // Each translation's tree stays out of the default language's pages.
  const std::string source = effectiveSource(root, config);
  DocsConfig base = config;
  std::vector<std::string> locale_sources;
  for (const auto& locale : config.locales) {
    locale_sources.push_back(locale.source.empty() ? joinPath(source, locale.lang) : locale.source);
    base.exclude.push_back(locale_sources.back());
  }
  DocsSiteModel model = loadTree(root, base, files, warnings, nullptr, nullptr);
  for (std::size_t index = 0; index < config.locales.size(); ++index) {
    const auto& locale = config.locales[index];
    const std::string& tree = locale_sources[index];
    if (!fs::is_directory(root / tree, error)) {
      siteError("locale '" + locale.lang + "': source directory '" + tree + "' does not exist");
    }
    for (const auto& page : model.pages) {
      if (page.output.starts_with(locale.lang + "/")) {
        siteError("'" + page.source + "' would be written to '" + page.output + "', inside the '" + locale.lang +
                  "/' directory of that translation; rename the page or move it out of the way");
      }
    }
    DocsConfig translation = config;
    translation.source = tree;
    translation.home.clear();
    translation.nav = locale.nav;
    translation.locales.clear();
    translation.lang = locale.lang;
    translation.ui = locale.ui;
    if (!locale.title.empty()) translation.title = locale.title;
    if (!locale.description.empty()) translation.description = locale.description;
    // Another translation's tree nested inside this one stays out of it too.
    for (std::size_t other = 0; other < locale_sources.size(); ++other) {
      if (other != index) translation.exclude.push_back(locale_sources[other]);
    }
    std::vector<std::string> translation_warnings;
    try {
      model.translations.push_back(loadTree(root, translation, files, &translation_warnings, &model, &locale));
    } catch (const std::exception& failure) {
      std::string message = failure.what();
      if (message.starts_with("ckdocs: ")) message.erase(0, 8);
      siteError("locale '" + locale.lang + "': " + message);
    }
    if (warnings != nullptr) {
      for (auto& warning : translation_warnings) warnings->push_back(locale.lang + ": " + warning);
    }
  }
  if (config.last_changed) addLastChanged(model);
  return model;
}

// ---- building ----------------------------------------------------------------

namespace {

// A page's broken links, one finding per target and reason however often the
// page repeats the link, with the source lines it is written on.
class LinkFindings {
 public:
  void add(const std::string& page, const std::string& message, std::size_t line) {
    const auto [at, inserted] = index_.try_emplace({page, message}, findings_.size());
    if (inserted) findings_.push_back({page, message, {}, 0});
    Finding& finding = findings_[at->second];
    ++finding.count;
    if (line != 0 && std::find(finding.lines.begin(), finding.lines.end(), line) == finding.lines.end()) {
      finding.lines.push_back(line);
    }
  }

  // "<page>:<first line>: <message>", plus " (<n> links; also line(s) ...)"
  // for a repeated one, in the order the findings were first met.
  void appendTo(std::vector<std::string>& out) const {
    constexpr std::size_t kListedLines = 8;
    for (const Finding& finding : findings_) {
      std::string text = finding.page;
      if (!finding.lines.empty()) text += ":" + std::to_string(finding.lines.front());
      text += ": " + finding.message;
      if (finding.count > 1) {
        text += " (" + std::to_string(finding.count) + " links";
        if (finding.lines.size() > 1) {
          text += finding.lines.size() == 2 ? "; also line " : "; also lines ";
          for (std::size_t at = 1; at < finding.lines.size() && at <= kListedLines; ++at) {
            text += (at == 1 ? "" : ", ") + std::to_string(finding.lines[at]);
          }
          if (finding.lines.size() > kListedLines + 1) text += ", ...";
        }
        text += ")";
      }
      out.push_back(std::move(text));
    }
  }

 private:
  struct Finding {
    std::string page;
    std::string message;
    std::vector<std::size_t> lines;
    std::size_t count;
  };
  std::vector<Finding> findings_;
  std::map<std::pair<std::string, std::string>, std::size_t> index_;
};

// The source line a page's body starts on, after its front matter.
std::size_t bodyFirstLine(std::string_view content) {
  const std::string_view body = markdownBody(content);
  const auto offset = static_cast<std::size_t>(body.data() - content.data());
  return 1 + static_cast<std::size_t>(std::count(content.begin(), content.begin() + static_cast<std::ptrdiff_t>(offset), '\n'));
}

// The URL from a page in `from_dir` (site-relative directory, "" at the
// root) to the site-relative file `target`, percent-encoded per component. A
// page that is read under any address has no directory; its `from_dir` is the
// path the root is served under, with a slash at both ends, and its URLs begin
// at the server's root.
std::string relativeUrl(std::string_view from_dir, std::string_view target) {
  if (from_dir.starts_with('/')) return std::string(from_dir) + encodePathSegment(std::string(target));
  const auto from = splitPath(from_dir);
  const auto to = splitPath(target);
  std::size_t common = 0;
  while (common < from.size() && common + 1 < to.size() && from[common] == to[common]) ++common;
  std::string result;
  for (std::size_t index = common; index < from.size(); ++index) result += "../";
  for (std::size_t index = common; index < to.size(); ++index) {
    if (index > common) result += '/';
    result += encodePathSegment(std::string(to[index]));
  }
  return result;
}

std::optional<std::size_t> firstPageOf(const DocsNavItem& item) {
  if (item.page) return item.page;
  for (const auto& child : item.children) {
    if (const auto found = firstPageOf(child)) return found;
  }
  return std::nullopt;
}

// The chain of nav items from a tab down to the item showing `page`.
bool findTrail(const std::vector<DocsNavItem>& items, std::size_t page, std::vector<const DocsNavItem*>& trail) {
  for (const auto& item : items) {
    trail.push_back(&item);
    if (item.page == page || findTrail(item.children, page, trail)) return true;
    trail.pop_back();
  }
  return false;
}

// What a site's pages need from the portal around them; absent in a
// single-site build. Paths are portal-relative (from the output root).
struct PortalShell {
  const DocsPortalModel* portal = nullptr;
  std::optional<std::size_t> current;  // the site being rendered; none on the welcome page
  std::string logo_output;             // the portal's copied logo, or ""
  std::string favicon_output;          // the portal's copied browser icon, or ""
  std::string stylesheet_output;       // the portal's copied stylesheet, or ""
  std::string script_output;           // the portal's copied script, or ""
  DocsUiText ui;                       // the portal's own interface text (its welcome page, its selector)
};

// Everything the page shell needs that does not change per page.
struct SiteContext {
  const DocsSiteModel* model = nullptr;
  std::string version;
  std::string logo_output;        // site-relative path of the copied logo, or ""
  std::string favicon_output;     // site-relative path of the copied browser icon, or ""
  std::string stylesheet_output;  // site-relative path of the copied stylesheet, or ""
  std::string script_output;      // site-relative path of the copied site.script, or ""
  std::vector<std::vector<std::string>> page_script_outputs;  // per page, copied front-matter script outputs
  std::vector<std::string> selector_link_icons;  // standalone site.selector.links[].icon outputs
  std::vector<std::vector<MarkdownHeading>> outlines;  // per page, filled while rendering
  std::string prefix;                   // where the site sits in the output: "" or "<id>/" (and "<lang>/" for a translation)
  const PortalShell* portal = nullptr;  // set when the site is one of a portal's
  // The default-language site whose translations make up the language menu,
  // and where it sits in the output; null when the site has no translations.
  const DocsSiteModel* languages = nullptr;
  std::string languages_prefix;
  std::map<std::string, std::string> tag_outputs;  // each tag's page, site-relative
  std::string url;           // where the whole output is published, or ""
  std::string served_under;  // the path of that, or ""
  std::string image_output;  // the copied site.image, output-root-relative, or ""
};

// The portal's site selector: a native <details> dropdown, so it needs no
// script, listing every site's home with the current one marked, followed by
// any configured external destinations.
// `from_dir` is the page's portal-relative directory.
std::string renderSiteSelector(const DocsPortalModel& portal, std::optional<std::size_t> current, std::string_view from_dir,
                               const DocsUiText& ui);

// A standalone site can still expose related published sites in the same
// left-side selector.  Unlike a portal selector these entries are all
// external, so there is no current site entry or generated-site separator.
std::string renderStandaloneSiteSelector(const DocsConfig& config, const std::vector<std::string>& icon_outputs,
                                         std::string_view from_dir, const DocsUiText& ui);

// Header links, as configured.
std::string renderHeaderLinks(const std::vector<DocsLink>& links, const DocsUiText& ui);

constexpr std::string_view kNavChevron =
    "<svg class=\"nav-chevron\" viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"m9 6 6 6-6 6\"/></svg>";

// The control that opens a category's list. With a page of its own the
// category's name is a link beside it, so the control is the chevron alone;
// otherwise the whole name is the control.
std::string navSummary(std::string_view title, bool has_page) {
  return has_page ? "<summary aria-label=\"" + escapeHtml(title) + "\">" + std::string(kNavChevron) + "</summary>"
                  : "<summary><span>" + escapeHtml(title) + "</span>" + std::string(kNavChevron) + "</summary>";
}

// Keep the category's landing page reachable without repeating its name as
// both a disclosure heading and its first link. This only changes navigation
// labels; the page title, breadcrumbs and reading order remain intact.
std::vector<DocsNavItem> menuChildren(const DocsNavItem& item, const DocsSiteModel& model) {
  auto children = item.children;
  if (item.page) {
    children.insert(children.begin(), DocsNavItem{model.ui.overview, item.page, {}, {}});
  } else if (!children.empty()) {
    auto& first = children.front();
    if (first.page && first.children.empty() && first.title == item.title) {
      const auto name = basenameOf(model.pages[*first.page].source);
      if (name == "index.md" || name == "README.md") first.title = model.ui.overview;
    }
  }
  return children;
}

// A nav entry that leads out of the site.
std::string externalLink(const DocsNavItem& item, std::string_view css_class) {
  return "<a" + (css_class.empty() ? std::string() : " class=\"" + std::string(css_class) + "\"") + " href=\"" + escapeHtml(item.url) +
         "\" rel=\"noopener\">" + escapeHtml(item.title) + "</a>";
}

// How much of the navigation a menu shows.
enum class MenuDetail {
  Full,    // every entry, groups folded
  Trail,   // the groups the page is in; any other is a link to its first page
  Direct,  // no groups at all: each is a link to its first page
};

std::size_t navEntries(const std::vector<DocsNavItem>& items) {
  std::size_t count = items.size();
  for (const auto& item : items) count += navEntries(item.children);
  return count;
}

void renderSidebarItems(std::string& out, const std::vector<DocsNavItem>& items, const DocsSiteModel& model,
                        std::size_t current, std::string_view from_dir, MenuDetail detail) {
  // Of a list too long to show, the part around the page; the site index has
  // the rest.
  std::size_t begin = 0, end = items.size();
  if (detail != MenuDetail::Full && items.size() > kDocsFullMenuEntries) {
    std::vector<const DocsNavItem*> ignored;
    const auto here = std::find_if(items.begin(), items.end(), [&](const DocsNavItem& item) {
      return item.page == current || findTrail(item.children, current, ignored);
    });
    const auto at = here == items.end() ? std::size_t{0} : static_cast<std::size_t>(here - items.begin());
    begin = std::min(at - std::min(at, kDocsFullMenuEntries / 2), items.size() - kDocsFullMenuEntries);
    end = begin + kDocsFullMenuEntries;
  }
  const auto rest = [&](bool shown) {
    if (!shown) return;
    out += "<li><a class=\"nav-rest\" href=\"" + escapeHtml(relativeUrl(from_dir, kDocsSiteIndexPage)) + "\">\xe2\x80\xa6 " +
           escapeHtml(model.ui.site_index) + "</a></li>";
  };
  out += "<ul>";
  rest(begin > 0);
  for (std::size_t index = begin; index < end; ++index) {
    const auto& item = items[index];
    out += "<li>";
    const auto link = [&](std::string_view title, std::optional<std::size_t> page) {
      if (!page && !item.url.empty()) return externalLink(item, "");
      if (!page) return escapeHtml(title);
      const bool active = *page == current;
      return "<a href=\"" + escapeHtml(relativeUrl(from_dir, model.pages[*page].output)) + "\"" +
             (active ? " aria-current=\"page\"" : "") + ">" + escapeHtml(title) + "</a>";
    };
    std::vector<const DocsNavItem*> trail;
    const bool active = !item.children.empty() && (item.page == current || findTrail(item.children, current, trail));
    if (item.children.empty()) {
      out += link(item.title, item.page);
    } else if (detail == MenuDetail::Direct || (detail == MenuDetail::Trail && !active)) {
      const auto first = firstPageOf(item);
      out += first ? "<a class=\"nav-more" + std::string(active ? " is-active" : "") + "\" href=\"" +
                         escapeHtml(relativeUrl(from_dir, model.pages[*first].output)) + "\">" + escapeHtml(item.title) + "</a>"
                   : escapeHtml(item.title);
    } else {
      if (item.page) out += "<div class=\"nav-split\">" + link(item.title, item.page);
      out += std::string("<details class=\"nav-group\"") + (active ? " open" : "") + ">" +
             navSummary(item.title, item.page.has_value());
      renderSidebarItems(out, item.page ? item.children : menuChildren(item, model), model, current, from_dir, detail);
      out += item.page ? "</details></div>" : "</details>";
    }
    out += "</li>";
  }
  rest(end < items.size());
  out += "</ul>";
}

// The headings from `min_level` to `max_level` as nested lists, each deeper
// heading inside the list of the shallower one before it. A heading deeper
// than the level just above it by more than one still nests one level only.
std::string renderOutline(const std::vector<MarkdownHeading>& outline, int min_level, int max_level) {
  std::string out;
  std::vector<int> open;  // the levels of the lists currently open
  bool item_open = false;
  for (const auto& heading : outline) {
    if (heading.level < min_level || heading.level > max_level) continue;
    if (open.empty()) {
      out += "<ul>";
      open.push_back(heading.level);
    } else if (heading.level > open.back()) {
      out += "<ul>";
      open.push_back(heading.level);
      item_open = false;
    } else {
      if (item_open) out += "</li>";
      while (open.size() > 1 && heading.level < open.back()) {
        out += "</ul></li>";
        open.pop_back();
      }
    }
    out += "<li><a href=\"#" + escapeHtml(encodePathSegment(heading.id)) + "\">" + escapeHtml(heading.text) + "</a>";
    item_open = true;
  }
  if (open.empty()) return out;
  out += "</li>";
  for (std::size_t index = 1; index < open.size(); ++index) out += "</ul></li>";
  return out + "</ul>";
}

// The page's author and date as a byline, placed right under the article's
// leading `<h1>` -- or first, when the article does not open with one.
std::string withByline(std::string article, const DocsPage& page) {
  if (page.author.empty() && page.date.empty()) return article;
  std::string byline = "<p class=\"byline\">";
  if (!page.author.empty()) byline += "<span class=\"author\">" + escapeHtml(page.author) + "</span>";
  if (!page.author.empty() && !page.date.empty()) byline += " · ";
  if (!page.date.empty()) byline += "<time datetime=\"" + escapeHtml(page.date) + "\">" + escapeHtml(page.date) + "</time>";
  byline += "</p>\n";
  std::size_t at = 0;
  if (article.starts_with("<h1")) {
    constexpr std::string_view kClose = "</h1>";
    if (const auto close = article.find(kClose); close != std::string::npos) {
      at = close + kClose.size();
      if (at < article.size() && article[at] == '\n') ++at;
    }
  }
  article.insert(at, byline);
  return article;
}

// `destination` gives the final URL of a link or an image, or nothing when it
// leads nowhere (and says so itself).
std::string renderHome(const DocsHome& home, const std::function<std::optional<std::string>(const std::string&, bool)>& destination,
                       const std::string& features_label) {
  std::string out = "<section class=\"home-hero\"><div class=\"home-copy\"><h1>";
  if (!home.name.empty()) out += "<span class=\"home-name\">" + escapeHtml(home.name) + "</span>";
  out += escapeHtml(home.text) + "</h1>";
  if (!home.tagline.empty()) out += "<p class=\"home-tagline\">" + escapeHtml(home.tagline) + "</p>";
  out += "<div class=\"home-actions\">";
  for (const auto& action : home.actions) {
    if (const auto url = destination(action.link, false))
      out += "<a class=\"home-action " + action.theme + "\" href=\"" + escapeHtml(*url) + "\">" + escapeHtml(action.text) + "</a>";
    else out += "<span>" + escapeHtml(action.text) + "</span>";
  }
  out += "</div></div>";
  if (!home.image_light.empty()) {
    const auto light = destination(home.image_light, true);
    const auto dark = home.image_dark.empty() ? std::optional<std::string>{} : destination(home.image_dark, true);
    if (light) {
      out += "<picture class=\"home-image\">";
      if (dark) out += "<source media=\"(prefers-color-scheme: dark)\" srcset=\"" + escapeHtml(*dark) + "\">";
      out += "<img src=\"" + escapeHtml(*light) + "\" alt=\"" + escapeHtml(home.image_alt) + "\"></picture>";
    }
  }
  out += "</section>";
  if (!home.features.empty()) {
    out += "<section class=\"home-features\" aria-label=\"" + escapeHtml(features_label) + "\">";
    for (const auto& feature : home.features) {
      std::string card;
      if (!feature.icon.empty()) card += "<span class=\"home-feature-icon\" aria-hidden=\"true\">" + escapeHtml(feature.icon) + "</span>";
      card += "<h2>" + escapeHtml(feature.title) + "</h2><p>" + escapeHtml(feature.details) + "</p>";
      // A card with a link is the link: the whole card is the target.
      const auto href = feature.link.empty() ? std::nullopt : destination(feature.link, false);
      out += href ? "<a class=\"home-feature\" href=\"" + escapeHtml(*href) + "\">" + card + "</a>"
                  : "<div class=\"home-feature\">" + card + "</div>";
    }
    out += "</section>";
  }
  return out;
}

// v2 permits an appended .md suffix. Relative URLs work on file:// and under
// any hosting prefix; portal pages all point at the portal's root index.
std::string llmsDiscovery(std::string_view from, std::string_view page) {
  return "<link rel=\"describedby\" href=\"" + escapeHtml(relativeUrl(from, kDocsLlmsFile)) +
         "\" type=\"text/plain\"><link rel=\"alternate\" type=\"text/markdown\" href=\"" +
         escapeHtml(relativeUrl(directoryOf(page), std::string(page) + ".md")) + "\">";
}

// Each tag's page, site-relative.
std::map<std::string, std::string> tagOutputs(const DocsSiteModel& model);

// What the parts of one build share, whether it holds one site or several.
struct Build {
  Build(DocsOutput& tree, const DocsBuildOptions& build_options, DocsBuildReport& build_report)
      : output(tree), options(build_options), report(build_report) {}

  DocsOutput& output;
  const DocsBuildOptions& options;
  DocsBuildReport& report;
  // Every page that has a Markdown version, output-root-relative.
  std::set<std::string> markdown_pages;
  // What comes before the name of a file in a finding: a portal site's "<id>: ".
  std::string label;
  // Where the output is published (site.url), and the path its root is then
  // served under; empty when that is not known.
  std::string url;
  std::string served_under;

  void publishedAt(const std::string& site_url) {
    url = site_url;
    served_under = options.served_under;
    if (served_under.empty() && !url.empty()) served_under = url.substr(url.find('/', url.find("://") + 3));
  }

  // The places a document of the site offers to links: its ids.
  void addAnchors(const std::string& path, const std::string& source, std::set<std::string> ids) {
    anchors_.insert_or_assign(path, Anchors{source, std::move(ids)});
  }

  // Notes a link from `source` to a place in the document written to `path`
  // (output-root-relative), for checkAnchors.
  void useAnchor(const std::string& source, std::size_t line, const std::string& path, const std::string& fragment) {
    uses_.push_back({label + source, line, path, fragment});
  }
  // The same for a URL as it stands in the page at `from`.
  void useAnchorAt(const std::string& source, std::size_t line, const std::string& from, const std::string& address,
                   const std::string& fragment) {
    if (address.empty()) return useAnchor(source, line, from, fragment);
    const bool rooted = address.starts_with('/');  // of a page without a directory of its own
    const auto decoded = decodePathSegment(address.substr(rooted ? served_under.size() : 0, address.find('?')));
    if (const auto path = decoded ? normalizePath(rooted ? *decoded : joinPath(directoryOf(from), *decoded)) : std::nullopt) {
      useAnchor(source, line, *path, fragment);
    }
  }

  // Once every document is rendered: each fragment must name a place in the
  // document it leads to. Those of other files (a PDF's `#page=3`) are theirs.
  void checkAnchors() {
    LinkFindings findings;
    for (const auto& use : uses_) {
      const auto target = anchors_.find(use.path);
      if (target == anchors_.end() || target->second.ids.count(use.fragment) != 0) continue;
      // Every page has a top, and `#:~:text=` names text, not a place.
      if (lowerAscii(use.fragment) == "top" || use.fragment.starts_with(":~:")) continue;
      findings.add(use.source, "'#" + use.fragment + "' names no heading on " + target->second.source, use.line);
    }
    findings.appendTo(report.broken_anchors);
  }

  // Notes a file the build took something from.
  void read(const fs::path& file) {
    if (inputs_.insert(file).second) report.inputs.push_back(file);
  }

  void warn(const std::string& message) { report.warnings.push_back(label + message); }

  void addNotes(const DocsSiteModel& model) {
    for (const auto& note : model.notes) report.notes.push_back(label + note);
  }

  void continueOrStop() const {
    if (options.should_continue && !options.should_continue()) siteError("the build was stopped");
  }

  void addMarkdownPages(const DocsSiteModel& model, const std::string& prefix) {
    for (const auto& page : model.pages) {
      if (!page.not_found) markdown_pages.insert(prefix + page.output);
    }
    markdown_pages.insert(prefix + std::string(kDocsSiteIndexPage));
    if (!model.tags.empty()) markdown_pages.insert(prefix + "tags/index.html");
    for (const auto& [tag, output_path] : tagOutputs(model)) markdown_pages.insert(prefix + output_path);
    for (const auto& translation : model.translations) addMarkdownPages(translation, prefix + translation.lang + "/");
  }

  // Writes the Markdown version of the page at `path` (output-root-relative),
  // whose links lead to the other pages' Markdown versions. `source` names
  // the page in an error.
  void writeMarkdown(const std::string& path, const std::string& source, std::string_view html) {
    const std::string from(directoryOf(path));
    try {
      output.write(path + ".md", docsMarkdownPage(html, [&](const std::string& href) {
        const auto rest = href.find_first_of("?#");  // a query or a fragment stays behind the other path
        const auto decoded = decodePathSegment(href.substr(0, rest));
        const auto target = decoded && !decoded->empty() ? normalizePath(joinPath(from, *decoded)) : std::nullopt;
        if (!target || markdown_pages.count(*target) == 0) return href;
        return href.substr(0, rest) + ".md" + (rest == std::string::npos ? "" : href.substr(rest));
      }));
    } catch (const std::runtime_error& failure) {
      const std::string_view message = failure.what();
      if (message.starts_with("ckdocs: ")) throw;
      siteError("'" + source + "': " + std::string(message));
    }
  }

 private:
  struct Anchors {
    std::string source;
    std::set<std::string> ids;
  };
  struct AnchorUse {
    std::string source;
    std::size_t line = 0;
    std::string path;
    std::string fragment;
  };
  std::set<fs::path> inputs_;
  std::map<std::string, Anchors> anchors_;
  std::vector<AnchorUse> uses_;
};

// The Mermaid diagrams of one site, each rendered once however many of its
// pages show it, below `prefix` in the output.
class Diagrams {
 public:
  static constexpr std::size_t kPerPage = 128;
  static constexpr std::size_t kPerSite = 1024;

  Diagrams(Build& build, std::string prefix) : build_(build), prefix_(std::move(prefix)) {}

  // The figure showing `source` on a page in `from_dir`; nothing when it cannot
  // be drawn (`problem` is told why), and the source stays a code block.
  std::optional<std::string> figure(std::string_view source, const std::string& from_dir, const DocsUiText& ui,
                                    const std::function<void(const std::string&)>& problem) {
    const Rendered* rendered = find(source);
    if (rendered == nullptr) {
      problem("exceeds the limit of " + std::to_string(kPerSite) + " distinct diagrams per site");
      return std::nullopt;
    }
    if (!rendered->error.empty()) {
      problem(rendered->error);
      return std::nullopt;
    }
    for (const auto& warning : rendered->warnings) problem(warning);
    ++build_.report.diagrams_rendered;
    const std::string light = escapeHtml(relativeUrl(from_dir, rendered->light_path));
    const std::string dark = escapeHtml(relativeUrl(from_dir, rendered->dark_path));
    const std::string open = escapeHtml(ui.diagram_open);
    return "<figure class=\"mermaid\"><picture><source media=\"(prefers-color-scheme: dark)\" srcset=\"" + dark +
           "\"><img src=\"" + light + "\" alt=\"" + escapeHtml(rendered->alternative_text) +
           "\" loading=\"lazy\"></picture><div class=\"diagram-tools\"><a class=\"icon-button diagram-open\" href=\"" + light +
           "\" aria-label=\"" + open + "\" title=\"" + open +
           "\"><svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M14 3h7v7m0-7L11 13M10 5H5a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h12a2 2 "
           "0 0 0 2-2v-5\"/></svg></a></div></figure>\n";
  }

 private:
  struct Rendered {
    std::string light_path, dark_path, alternative_text, error;
    std::vector<std::string> warnings;
  };

  const Rendered* find(std::string_view source) {
    const std::string key = sha256Hex(source);
    if (const auto known = rendered_.find(key); known != rendered_.end()) return &known->second;
    if (rendered_.size() >= kPerSite) return nullptr;
    Rendered rendered;
    std::optional<DocsDiagram> diagram;
    DocsDiagramCache* const cache = build_.options.diagram_cache;
    if (cache != nullptr) {
      if (const auto cached = cache->diagrams.find(key); cached != cache->diagrams.end()) diagram = cached->second;
    }
    if (!diagram) {
      try {
        diagram = build_.options.mermaid_renderer(source);
        if (cache != nullptr) {
          if (cache->diagrams.size() >= kMaximumDocsCachedDiagrams) cache->diagrams.clear();
          cache->diagrams.emplace(key, *diagram);
        }
      } catch (const std::exception& failure) {
        rendered.error = failure.what();
      }
    }
    // Filesystem/output-limit failures must abort the atomic build, never
    // masquerade as a source error and publish a partially written SVG.
    if (diagram) {
      rendered.light_path = write(diagram->light_svg);
      rendered.dark_path = write(diagram->dark_svg);
      rendered.alternative_text = std::move(diagram->alternative_text);
      rendered.warnings = std::move(diagram->warnings);
    }
    return &rendered_.emplace(key, std::move(rendered)).first->second;
  }

  std::string write(const std::string& svg) {
    if (svg.empty() || svg.size() > kMaximumPagesFileBytes) siteError("Mermaid SVG exceeds the file size limit or is empty");
    const std::string path = prefix_ + std::string(kDocsReservedPrefix) + "mermaid/" + sha256Hex(svg) + ".svg";
    if (written_.insert(path).second) {
      ++build_.report.assets_generated;
      build_.output.write(path, svg);
    }
    return path;
  }

  Build& build_;
  std::string prefix_;
  std::map<std::string, Rendered> rendered_;
  std::set<std::string> written_;
};

// The words renderMarkdown writes itself, in the site's language.
MarkdownLabels markdownLabels(const DocsUiText& ui);

// The directory `to` as seen from the directory `from`.
std::string relativeDirectory(std::string_view from, std::string_view to);

// Where a link leads: a URL, or why there is none, as the end of a sentence
// about the target.
struct Resolved {
  std::string url;
  std::string problem;
};
using Resolver = std::function<Resolved(std::string_view target, bool image)>;

// One Markdown document of the tree with the page that shows it. Every
// document of a site is rendered here -- its pages and a portal's intro -- so
// that all of them can do the same and report the same problems.
class Document {
 public:
  struct Place {
    const fs::path& root;
    const DocsTree& files;
    const std::vector<std::string>& publish;
    const DocsUiText& ui;
    bool line_numbers = false;
    std::string source;     // root-relative
    std::string path;       // of its page, output-root-relative
    std::string from_dir;   // where that page's URLs start (relativeUrl)
    bool anchors = true;    // whether its links' fragments are checked
  };

  // Reads the document; throws when it cannot be read.
  Document(Build& build, Diagrams& diagrams, Place place, Resolver resolver)
      : build_(build), diagrams_(diagrams), place_(std::move(place)), resolver_(std::move(resolver)) {
    build_.read(place_.root / pathFromUtf8(place_.source));
    auto content = readTreeFile(place_.root, place_.source, kMaximumMarkdownInputBytes);
    if (!content) siteError("cannot read '" + place_.source + "', or it exceeds the 512 KiB page limit");
    if (!isValidUtf8(*content)) siteError("'" + place_.source + "' is not valid UTF-8");
    content_ = std::move(*content);
    const std::string directory(directoryOf(place_.source));
    context_.first_line = bodyFirstLine(content_);
    context_.labels = markdownLabels(place_.ui);
    context_.line_numbers = place_.line_numbers;
    context_.resolver = [this](std::string_view target, bool image, std::size_t line) { return link(target, image, line); };
    context_.reporter = [this](const std::string& message, std::size_t line) {
      if (!quiet_) build_.warn(place_.source + (line != 0 ? ":" + std::to_string(line) : std::string()) + ": " + message);
    };
    context_.fragment_reporter = [this](const std::string& url, const std::string& fragment, std::size_t line) {
      if (!quiet_ && place_.anchors) build_.useAnchorAt(place_.source, line, place_.path, url, fragment);
    };
    // `<<<` snippets and `<!--@include:-->` parts: files of the repository,
    // found like a link's target, never hidden ones.
    context_.include_reader = [this, directory](std::string_view target, bool markdown, std::size_t line) {
      return include(directory, target, markdown, line);
    };
  }
  Document(const Document&) = delete;
  Document& operator=(const Document&) = delete;

  // The article's HTML.
  std::string render(std::vector<MarkdownHeading>* outline) {
    std::size_t number = 0;
    const MarkdownCodeRenderer diagram = [&](std::string_view language, std::string_view source) -> std::optional<std::string> {
      if (!build_.options.mermaid_renderer || language != "mermaid") return std::nullopt;
      const std::string location = place_.source + ": Mermaid diagram " + std::to_string(++number) + ": ";
      const auto problem = [&](const std::string& message) { build_.warn(location + message); };
      if (number > Diagrams::kPerPage) {
        problem("exceeds the limit of " + std::to_string(Diagrams::kPerPage) + " diagrams per page");
        return std::nullopt;
      }
      auto figure = diagrams_.figure(source, place_.from_dir, place_.ui, problem);
      drew_ = drew_ || figure.has_value();
      return figure;
    };
    return bounded([&] { return renderMarkdown(markdownBody(content_), context_, outline, diagram); });
  }

  // The same with every diagram as its source, for the Markdown version;
  // nothing when that is no different. What it reports was reported before.
  std::optional<std::string> renderPlain() {
    if (!drew_) return std::nullopt;
    quiet_ = true;
    auto html = bounded([&] { return renderMarkdown(markdownBody(content_), context_); });
    quiet_ = false;
    return html;
  }

  // A home page's banner and cards.
  std::string banner(const DocsHome& home) {
    return renderHome(home, [this](const std::string& target, bool image) { return destination(target, image); }, place_.ui.features);
  }

  // Reports what is broken, once everything is rendered.
  void finish() const { findings_.appendTo(build_.report.broken_links); }

 private:
  template <typename Render>
  std::string bounded(const Render& render) const {
    try {
      return render();
    } catch (const std::length_error& bound) {
      siteError("'" + place_.source + "' exceeds a rendering bound: " + bound.what());
    }
  }

  void broken(std::string_view kind, std::string_view target, const std::string& reason, std::size_t line) {
    if (!quiet_) findings_.add(build_.label + place_.source, std::string(kind) + " '" + std::string(target) + "' " + reason, line);
  }

  std::optional<std::string> link(std::string_view target, bool image, std::size_t line) {
    const auto resolved = resolver_(target, image);
    if (resolved.problem.empty()) return resolved.url;
    broken(image ? "image target" : "link target", target, resolved.problem, line);
    return std::nullopt;
  }

  // A destination of the banner, which front matter holds without a line.
  std::optional<std::string> destination(const std::string& target, bool image) {
    if (isValidLinkUrl(target) && !image) return target;
    if (target.empty() || target.starts_with("//") || target.find(':') != std::string::npos ||
        target.find_first_of("\\\r\n") != std::string::npos) {
      build_.warn(place_.source + ": unsafe landing page destination");
      return std::nullopt;
    }
    const auto hash = target.find('#');
    const auto path = target.substr(0, hash);
    const auto fragment = hash == std::string::npos ? std::string() : target.substr(hash + 1);
    std::optional<std::string> url;
    if (path.empty() && !image) url = std::string();
    else url = link(path, image, 0);
    if (!url) return std::nullopt;
    if (!image && !fragment.empty()) context_.fragment_reporter(*url, decodePathSegment(fragment).value_or(fragment), 0);
    return *url + (hash == std::string::npos ? std::string() : target.substr(hash));
  }

  std::optional<MarkdownInclude> include(const std::string& directory, std::string_view target, bool markdown, std::size_t line) {
    const auto refuse = [&](const std::string& reason) {
      broken(markdown ? "include" : "snippet", target, reason, line);
      return std::optional<MarkdownInclude>{};
    };
    const auto normalized = normalizePath(target.starts_with('/') ? std::string(target.substr(1)) : joinPath(directory, target));
    if (!normalized || normalized->empty()) return refuse("leaves the repository");
    build_.read(place_.root / pathFromUtf8(*normalized));
    if (const auto problem = unpublishable(place_.root, place_.files, place_.publish, *normalized, kMaximumMarkdownInputBytes);
        !problem.empty()) {
      return refuse(problem);
    }
    auto file = treeFile(place_.root, *normalized, kMaximumMarkdownInputBytes, true);
    if (file.status != TreeFileStatus::Ok) return refuse("cannot be read");
    if (!isValidUtf8(file.content)) return refuse("is not valid UTF-8 text");
    return MarkdownInclude{std::move(file.content), relativeDirectory(directory, directoryOf(*normalized))};
  }

  Build& build_;
  Diagrams& diagrams_;
  Place place_;
  Resolver resolver_;
  std::string content_;
  LinkContext context_;
  LinkFindings findings_;
  bool drew_ = false;
  bool quiet_ = false;
};

// The article without its leading `<h1>` (front matter `hide_title`).
std::string withoutTitle(std::string article) {
  if (!article.starts_with("<h1")) return article;
  constexpr std::string_view kClose = "</h1>";
  const auto close = article.find(kClose);
  if (close == std::string::npos) return article;
  auto end = close + kClose.size();
  if (end < article.size() && article[end] == '\n') ++end;
  return article.substr(end);
}

struct ShellInput {
  std::string title;        // the page title
  std::string description;  // meta description, may be empty
  std::string output;       // the page's site-relative output path
  std::string article;      // rendered body HTML
  const std::vector<MarkdownHeading>* outline = nullptr;
  std::optional<std::size_t> page;  // the model page, when this is one
  bool not_found = false;           // shown for any address without a page
};

// The page carrying `counterpart` in `site`, or its home when it has none.
const DocsPage& counterpartIn(const DocsSiteModel& site, const std::string& counterpart, bool* translated = nullptr) {
  for (const auto& page : site.pages) {
    if (page.counterpart == counterpart) {
      if (translated != nullptr) *translated = !page.fallback;
      return page;
    }
  }
  if (translated != nullptr) *translated = false;
  return site.pages[site.home];
}

// The language menu: every language of the site, each linking to this
// page's counterpart there (or that language's home), the current one marked.
std::string renderLanguageMenu(const SiteContext& context, const std::string& counterpart, std::string_view portal_dir) {
  const DocsSiteModel& root = *context.languages;
  std::string out = "<details class=\"lang-select\"><summary><span aria-hidden=\"true\">\xf0\x9f\x8c\x90</span> " +
                    escapeHtml(context.model->language_label) + "</summary><nav aria-label=\"" +
                    escapeHtml(context.model->ui.languages) + "\"><ul>";
  const auto entry = [&](const DocsSiteModel& site, const std::string& prefix) {
    const DocsPage& target = counterpartIn(site, counterpart);
    out += "<li><a href=\"" + escapeHtml(relativeUrl(portal_dir, prefix + target.output)) + "\" hreflang=\"" + escapeHtml(site.lang) +
           "\" lang=\"" + escapeHtml(site.lang) + "\"" + (&site == context.model ? " aria-current=\"true\"" : "") + ">" +
           escapeHtml(site.language_label) + "</a></li>";
  };
  entry(root, context.languages_prefix);
  for (const auto& translation : root.translations) entry(translation, context.languages_prefix + translation.lang + "/");
  return out + "</ul></nav></details>";
}

// `<link rel="alternate" hreflang>` for each language this page exists in
// (translated, not standing in), plus x-default for the default language.
std::string renderAlternates(const SiteContext& context, const std::string& counterpart, std::string_view portal_dir) {
  const DocsSiteModel& root = *context.languages;
  const std::string& base = context.portal != nullptr ? context.portal->portal->config.url : root.config.url;
  std::string out;
  const auto link = [&](const DocsSiteModel& site, const std::string& prefix, std::string_view hreflang) {
    bool translated = false;
    const DocsPage& target = counterpartIn(site, counterpart, &translated);
    if (!translated || target.counterpart != counterpart) return;
    const std::string path = prefix + target.output;
    const std::string href = base.empty() ? relativeUrl(portal_dir, path) : base + encodePathSegment(path);
    out += "<link rel=\"alternate\" hreflang=\"" + escapeHtml(hreflang) + "\" href=\"" + escapeHtml(href) + "\">";
  };
  link(root, context.languages_prefix, root.lang);
  for (const auto& translation : root.translations) link(translation, context.languages_prefix + translation.lang + "/", translation.lang);
  link(root, context.languages_prefix, "x-default");
  return out;
}

// The colour theme picker: hidden until kDocsUiScript reveals it, so a
// visitor without scripting never sees a control that does nothing.
std::string renderThemePicker(const DocsUiText& ui) {
  constexpr std::string_view kSystem =
      "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><rect x=\"3\" y=\"4\" width=\"18\" height=\"13\" rx=\"2\"/><path d=\"M8 21h8m-4-4v4\"/></svg>";
  constexpr std::string_view kLight =
      "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><circle cx=\"12\" cy=\"12\" r=\"4\"/><path d=\"M12 2v2m0 16v2M2 12h2m16 0h2M5 5l1.4 "
      "1.4m11.2 11.2L19 19M5 19l1.4-1.4M17.6 6.4L19 5\"/></svg>";
  constexpr std::string_view kDark =
      "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M20.5 14A8.5 8.5 0 0 1 10 3.5 8.5 8.5 0 1 0 20.5 14Z\"/></svg>";
  const std::string theme = escapeHtml(ui.theme);
  const auto option = [](std::string_view choice, const std::string& label, std::string_view icon, bool pressed) {
    const std::string text = escapeHtml(label);
    return "<button type=\"button\" class=\"theme-toggle\" data-theme-choice=\"" + std::string(choice) + "\" aria-label=\"" + text +
           "\" title=\"" + text + "\" aria-pressed=\"" + (pressed ? "true" : "false") + "\">" + std::string(icon) + "</button>";
  };
  return "<details class=\"theme-picker\" hidden data-label=\"" + theme + "\"><summary class=\"theme-trigger\" aria-label=\"" + theme +
         "\" title=\"" + theme + "\">" + std::string(kSystem) + "</summary><div class=\"theme-options\" role=\"group\" aria-label=\"" +
         theme + "\">" + option("system", ui.theme_system, kSystem, true) + option("light", ui.theme_light, kLight, false) +
         option("dark", ui.theme_dark, kDark, false) + "</div></details>";
}

// The scripts as a page carries them: without the indentation and the comments
// their source has.
std::string pageScript(std::initializer_list<std::string_view> scripts) {
  std::string out;
  for (auto script : scripts) {
    while (!script.empty()) {
      const auto end = std::min(script.find('\n'), script.size());
      auto line = script.substr(0, end);
      script.remove_prefix(std::min(end + 1, script.size()));
      line.remove_prefix(std::min(line.find_first_not_of(' '), line.size()));
      if (!line.empty() && !line.starts_with("//")) out.append(line).append("\n");
    }
  }
  return out;
}

const std::string& searchScript() {
  static const std::string script = pageScript({kDocsSearchEngineScript, kDocsSearchScript});
  return script;
}

// What a published page says about itself to search engines and to whoever
// previews a link to it: its one address, and the title, summary and picture
// to show. All of it needs absolute URLs, so there is none without `base`
// (site.url).
std::string renderPreview(const std::string& base, const std::string& path, const std::string& title, const std::string& description,
                          const std::string& site, const std::string& image, bool home) {
  if (base.empty()) return {};
  const auto property = [](std::string_view name, const std::string& content) {
    return "<meta property=\"og:" + std::string(name) + "\" content=\"" + escapeHtml(content) + "\">";
  };
  const std::string address = base + encodePathSegment(path);
  std::string out = "<link rel=\"canonical\" href=\"" + escapeHtml(address) + "\">" + property("type", home ? "website" : "article") +
                    property("title", title) + property("url", address) + property("site_name", site);
  if (!description.empty()) out += property("description", description);
  if (!image.empty()) out += property("image", base + encodePathSegment(image));
  // The other services read the same properties; this one asks how large.
  return out + "<meta name=\"twitter:card\" content=\"" + (image.empty() ? "summary" : "summary_large_image") + "\">";
}

// Below a page's text: the way to its source (site.edit_url) and when that
// last changed (site.last_changed).
std::string renderSourceLine(const DocsSiteModel& model, const DocsPage& page) {
  std::string out;
  if (!model.config.edit_url.empty()) {
    const auto& origin = model.files->origin();
    const std::string path = encodePathSegment((origin ? origin->prefix : std::string()) + page.source);
    std::string url = model.config.edit_url;
    for (auto at = url.find("{path}"); at != std::string::npos; at = url.find("{path}", at + path.size())) url.replace(at, 6, path);
    out += "<a class=\"edit-page\" href=\"" + escapeHtml(url) + "\" rel=\"noopener\">" + escapeHtml(model.ui.edit_page) + "</a>";
  }
  if (!page.last_changed.empty()) {
    out += "<span class=\"last-changed\">" +
           fillDocsUiText(escapeHtml(model.ui.last_changed),
                          {{"date", "<time datetime=\"" + page.last_changed + "\">" + page.last_changed + "</time>"}}) +
           "</span>";
  }
  return out.empty() ? out : "<p class=\"page-source\">" + out + "</p>";
}

// The interface text the page's script needs, as attributes of `<body>`.
std::string scriptLabels(const DocsUiText& ui) {
  const std::pair<const char*, const std::string&> labels[] = {
      {"copy-label", ui.copy_code},
      {"copied-label", ui.copied},
      {"diagram-expand", ui.diagram_expand},
      {"diagram-close", ui.diagram_close},
      {"diagram-zoom-out", ui.diagram_zoom_out},
      {"diagram-zoom-reset", ui.diagram_zoom_reset},
      {"diagram-zoom-in", ui.diagram_zoom_in},
  };
  std::string out;
  for (const auto& [name, text] : labels) out += std::string(" data-") + name + "=\"" + escapeHtml(text) + "\"";
  return out;
}

std::string renderShell(const SiteContext& context, const ShellInput& in) {
  const DocsSiteModel& model = *context.model;
  const DocsUiText& ui = model.ui;
  const DocsPage* page = in.page ? &model.pages[*in.page] : nullptr;
  // The page for addresses without one starts at the server's root, wherever
  // it is read.
  const bool rooted = in.not_found && !context.served_under.empty();
  const std::string from_dir = rooted ? context.served_under + context.prefix : std::string(directoryOf(in.output));
  const auto url = [&](std::string_view target) { return escapeHtml(relativeUrl(from_dir, target)); };
  // A portal-relative target (the portal's welcome page, logo, stylesheet,
  // another site), from this page's place in the whole output.
  const std::string portal_dir = rooted ? context.served_under : context.prefix + from_dir;
  const auto portalUrl = [&](std::string_view target) { return escapeHtml(relativeUrl(portal_dir, target)); };
  const PortalShell* portal = context.portal;
  std::vector<const DocsNavItem*> trail;
  if (in.page) findTrail(model.nav, *in.page, trail);
  const DocsNavItem* tab = trail.empty() ? nullptr : trail.front();
  const std::string layout = page != nullptr ? page->layout : std::string("doc");
  const bool doc = layout == "doc";
  const std::string lang = page != nullptr && !page->lang.empty() ? page->lang : model.lang;

  std::string out = "<!doctype html><html lang=\"" + escapeHtml(lang) + "\"" +
                    (docsLanguageIsRightToLeft(lang) ? " dir=\"rtl\"" : "") +
                    "><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
  out += "<title>" + escapeHtml(in.title == model.title ? in.title : in.title + " · " + model.title) + "</title>";
  if (!in.description.empty()) out += "<meta name=\"description\" content=\"" + escapeHtml(in.description) + "\">";
  if (page != nullptr) {
    const auto meta = [&out](std::string_view name, std::string_view content) {
      out += "<meta name=\"" + escapeHtml(name) + "\" content=\"" + escapeHtml(content) + "\">";
    };
    if (!page->author.empty()) meta("author", page->author);
    if (!page->date.empty()) meta("date", page->date);
    if (!page->keywords.empty()) {
      std::string keywords;
      for (const auto& keyword : page->keywords) keywords += (keywords.empty() ? "" : ", ") + keyword;
      meta("keywords", keywords);
    }
    for (const auto& [key, value] : page->foreign_front_matter) meta(std::string(kDocsForeignMetaPrefix) + key, value);
    if (page->unlisted) meta("robots", "noindex");
    if (!in.not_found && context.languages != nullptr) out += renderAlternates(context, page->counterpart, portal_dir);
  }
  if (in.not_found && page == nullptr) out += "<meta name=\"robots\" content=\"noindex\">";
  if (!in.not_found) {
    // A page shown in place of its translation is the original's text again.
    std::string path = context.prefix + in.output;
    if (page != nullptr && page->fallback && context.languages != nullptr) {
      path = context.languages_prefix + counterpartIn(*context.languages, page->counterpart).output;
    }
    out += renderPreview(context.url, path, in.title, in.description, model.title, context.image_output, page != nullptr && page->home);
  }
  out += "<meta name=\"generator\" content=\"ckdocs " + escapeHtml(context.version) + "\">";
  const bool llms = !in.not_found && (portal != nullptr ? portal->portal->config.llms : model.config.llms);
  if (llms) out += llmsDiscovery(portal_dir, in.output);
  if (!context.favicon_output.empty()) {
    out += "<link rel=\"icon\" href=\"" + url(context.favicon_output) + "\">";
  } else if (portal != nullptr && !portal->favicon_output.empty()) {
    out += "<link rel=\"icon\" href=\"" + portalUrl(portal->favicon_output) + "\">";
  }
  out += "<style>";
  out += kDocsStyles;
  out += kMarkdownStyles;
  out += "</style>";
  if (!context.stylesheet_output.empty()) {
    out += "<link rel=\"stylesheet\" href=\"" + url(context.stylesheet_output) + "\">";
  } else if (portal != nullptr && !portal->stylesheet_output.empty()) {
    out += "<link rel=\"stylesheet\" href=\"" + portalUrl(portal->stylesheet_output) + "\">";
  }
  const bool landing = page != nullptr && page->landing.has_value();
  std::string body_class = "layout-" + layout;
  if (page != nullptr && !page->page_class.empty()) body_class += " " + page->page_class;
  out += "</head><body class=\"" + escapeHtml(body_class) + "\"" + scriptLabels(ui) +
         "><a class=\"skip-link\" href=\"#main-content\">" + escapeHtml(ui.skip_to_content) + "</a>";

  // Header: brand (the portal's, in a portal), the site selector, tabs, links.
  if (portal != nullptr) {
    const DocsConfig& portal_config = portal->portal->config;
    // The brand leads to the welcome page; a site's own logo and brand,
    // when it names them, show which site the reader is in.
    out += "<header class=\"site\"><a class=\"brand\" href=\"" + portalUrl("index.html") + "\">";
    if (!context.logo_output.empty()) out += "<img src=\"" + url(context.logo_output) + "\" alt=\"\">";
    else if (!portal->logo_output.empty()) out += "<img src=\"" + portalUrl(portal->logo_output) + "\" alt=\"\">";
    out += escapeHtml(!model.config.brand.empty() ? model.config.brand
                      : portal_config.brand.empty() ? portal_config.title : portal_config.brand) + "</a>";
    out += renderSiteSelector(*portal->portal, portal->current, portal_dir, ui);
  } else {
    out += "<header class=\"site\"><a class=\"brand\" href=\"" + url(model.pages[model.home].output) + "\">";
    if (!context.logo_output.empty()) out += "<img src=\"" + url(context.logo_output) + "\" alt=\"\">";
    out += escapeHtml(model.config.brand.empty() ? model.title : model.config.brand) + "</a>";
    if (!model.config.selector.links.empty()) {
      out += renderStandaloneSiteSelector(model.config, context.selector_link_icons, from_dir, ui);
    }
  }
  // The tabs' menus: every page of the site, or else what stands directly in
  // each tab, or else none. The sidebar of the page a tab leads to has the
  // tab's pages.
  std::size_t direct = 0;
  for (const auto& item : model.nav) direct += item.children.size();
  const bool full = navEntries(model.nav) <= kDocsFullMenuEntries;
  const bool menus = full || direct <= kDocsFullMenuEntries;
  out += "<nav class=\"tabs\" aria-label=\"" + escapeHtml(ui.sections) + "\">";
  for (const auto& item : model.nav) {
    const auto first = firstPageOf(item);
    if (!first && item.url.empty() && item.children.empty()) continue;
    out += "<div class=\"tab-group\">";
    if (!item.url.empty()) {
      out += externalLink(item, "tab-link");
    } else if (!item.children.empty() && (menus || !first)) {
      const std::string active = tab == &item ? " is-active" : "";
      if (item.page) {
        out += "<a class=\"tab-link" + active + "\" href=\"" + url(model.pages[*item.page].output) + "\"" +
               (in.page == item.page ? " aria-current=\"page\"" : "") + ">" + escapeHtml(item.title) + "</a>";
      }
      out += "<details class=\"tab-menu" + active + "\">" + navSummary(item.title, item.page.has_value());
      renderSidebarItems(out, item.page ? item.children : menuChildren(item, model), model,
                         in.page.value_or(model.pages.size()), from_dir, full ? MenuDetail::Full : MenuDetail::Direct);
      out += "</details>";
    } else {
      out += "<a class=\"tab-link" + std::string(tab == &item && !item.children.empty() ? " is-active" : "") + "\" href=\"" +
             url(model.pages[*first].output) + "\"" + (tab == &item && (item.children.empty() || in.page == first) ? " aria-current=\"page\"" : "") + ">" + escapeHtml(item.title) + "</a>";
    }
    out += "</div>";
  }
  out += "</nav>";
  if (model.config.search) {
    // Only the script reveals the button, so a visitor without scripting
    // sees the way to the site index and never a box that does nothing. The
    // panel lies over the page, below the header, which keeps its height.
    const auto label = [](std::string_view name, const std::string& text) {
      return " data-" + std::string(name) + "-label=\"" + escapeHtml(text) + "\"";
    };
    out += "<form class=\"search\" role=\"search\" onsubmit=\"return false\">"
           "<button type=\"button\" class=\"icon-button header-icon search-toggle\" aria-label=\"" + escapeHtml(ui.search_open) +
           "\" title=\"" + escapeHtml(ui.search) + " (\xe2\x8c\x98/Ctrl+K)\"" + label("open", ui.search_open) +
           label("close", ui.search_close) +
           " aria-expanded=\"false\" aria-controls=\"ckdocs-search-panel\" hidden><svg viewBox=\"0 0 24 24\" aria-hidden=\"true\">"
           "<circle cx=\"10.5\" cy=\"10.5\" r=\"6.5\"/><path d=\"m16 16 5 5\"/></svg></button>"
           "<div class=\"search-panel\" id=\"ckdocs-search-panel\" hidden>"
           "<input type=\"search\" id=\"ckdocs-search\" name=\"q\" placeholder=\"" + escapeHtml(ui.search) +
           "\" aria-label=\"" + escapeHtml(ui.search_label) + "\" autocomplete=\"off\" spellcheck=\"false\" role=\"combobox\""
           " aria-autocomplete=\"list\" aria-expanded=\"false\" aria-controls=\"ckdocs-search-results\"" +
           label("one", ui.page_count_one) + label("count", ui.page_count) + label("some", ui.search_some_words) +
           label("empty", ui.search_no_results) + label("error", ui.search_unavailable) + " data-index=\"" +
           url(std::string(kDocsSearchIndexFile)) + "\">"
           "<p class=\"search-status\" role=\"status\"></p>"
           "<div id=\"ckdocs-search-results\" class=\"search-results\" role=\"listbox\" aria-label=\"" + escapeHtml(ui.search_label) +
           "\" hidden></div>"
           "<button type=\"button\" class=\"search-more\" hidden>" + escapeHtml(ui.search_more) + "</button></div>"
           "<noscript><a href=\"" + url(std::string(kDocsSiteIndexPage)) + "\">" + escapeHtml(ui.site_index) + "</a></noscript>"
           "</form><script>" + searchScript() + "</script>";
  }
  // A portal site without links of its own shows the portal's.
  out += renderHeaderLinks(!model.config.links.empty() || portal == nullptr ? model.config.links : portal->portal->config.links, ui);
  if (context.languages != nullptr) out += renderLanguageMenu(context, page != nullptr ? page->counterpart : std::string(), portal_dir);
  out += renderThemePicker(ui);
  out += "</header>";

  // Sidebar: the active tab's pages, then this page's outline -- in the doc
  // layout, as far as the page keeps them.
  std::string sidebar;
  const auto current = in.page.value_or(model.pages.size());
  if (doc && tab != nullptr && (page == nullptr || page->sidebar)) {
    sidebar += "<nav aria-label=\"" + escapeHtml(ui.pages) + "\"><p class=\"side-title\">";
    if (tab->page) {
      sidebar += "<a href=\"" + url(model.pages[*tab->page].output) + "\"" +
                 (*tab->page == current ? " aria-current=\"page\"" : "") + ">" + escapeHtml(tab->title) + "</a>";
    } else {
      sidebar += escapeHtml(tab->title);
    }
    sidebar += "</p>";
    if (!tab->children.empty()) {
      renderSidebarItems(sidebar, menuChildren(*tab, model), model, current, from_dir,
                         navEntries(tab->children) <= kDocsFullMenuEntries ? MenuDetail::Full : MenuDetail::Trail);
    }
    sidebar += "</nav>";
  }
  if (doc && in.outline != nullptr && (page == nullptr || page->toc)) {
    const int min_level = page != nullptr ? page->toc_min_level : model.config.toc_min_level;
    const int max_level = page != nullptr ? page->toc_max_level : model.config.toc_max_level;
    const std::string outline = renderOutline(*in.outline, min_level, max_level);
    if (!outline.empty()) {
      sidebar += "<nav class=\"outline\" aria-label=\"" + escapeHtml(ui.on_this_page) + "\"><p class=\"side-title\">" +
                 escapeHtml(ui.on_this_page) + "</p>" + outline + "</nav>";
    }
  }
  if (sidebar.empty()) {
    out += std::string("<div class=\"page ") + (landing ? "landing" : "no-sidebar") + "\"><main id=\"main-content\">";
  } else {
    out += "<div class=\"page\"><input class=\"nav-switch\" id=\"nav-toggle\" type=\"checkbox\">"
           "<label class=\"nav-toggle\" for=\"nav-toggle\">" + escapeHtml(ui.menu) + "</label><aside class=\"sidebar\">" +
           sidebar + "</aside><main id=\"main-content\">";
  }

  // Breadcrumbs, the fallback notice, the article, its tags, previous/next.
  if (doc && trail.size() > 1) {
    out += "<nav class=\"crumbs\" aria-label=\"" + escapeHtml(ui.breadcrumb) + "\"><ol>";
    for (std::size_t index = 0; index < trail.size(); ++index) {
      const auto* item = trail[index];
      const bool last = index + 1 == trail.size();
      if (last) {
        out += "<li aria-current=\"page\">" + escapeHtml(item->title) + "</li>";
      } else if (const auto first = firstPageOf(*item)) {
        out += "<li><a href=\"" + url(model.pages[*first].output) + "\">" + escapeHtml(item->title) + "</a></li>";
      } else {
        out += "<li>" + escapeHtml(item->title) + "</li>";
      }
    }
    out += "</ol></nav>";
  }
  std::string article_lang;
  if (page != nullptr && page->fallback && context.languages != nullptr) {
    const DocsSiteModel& root = *context.languages;
    article_lang = root.lang;
    out += "<p class=\"fallback-notice\" role=\"note\">" +
           escapeHtml(fillDocsUiText(ui.not_translated, {{"language", model.language_label}, {"default", root.language_label}})) +
           "</p>";
  }
  out += article_lang.empty() ? "<article>" : "<article lang=\"" + escapeHtml(article_lang) + "\"" +
                                                  (docsLanguageIsRightToLeft(article_lang) ? " dir=\"rtl\"" : " dir=\"ltr\"") + ">";
  out += in.article + "</article>";
  if (page != nullptr && !page->tags.empty()) {
    out += "<nav class=\"page-tags\" aria-label=\"" + escapeHtml(ui.tags) + "\"><span>" + escapeHtml(ui.tags) + "</span><ul>";
    for (const auto& tag : page->tags) {
      const auto found = context.tag_outputs.find(tag);
      out += "<li>" + (found == context.tag_outputs.end() ? escapeHtml(tag)
                                                          : "<a href=\"" + url(found->second) + "\">" + escapeHtml(tag) + "</a>") +
             "</li>";
    }
    out += "</ul></nav>";
  }
  if (page != nullptr && !landing && !in.not_found) out += renderSourceLine(model, *page);
  if (page != nullptr && doc && page->pager) {
    const auto& order = model.reading_order;
    const auto position = std::find(order.begin(), order.end(), *in.page);
    // The neighbours in reading order, unless front matter says otherwise;
    // `none` stands for no link.
    const std::size_t none = model.pages.size();
    std::size_t previous = none;
    std::size_t next = none;
    if (position != order.end() && position != order.begin()) previous = *(position - 1);
    if (position != order.end() && position + 1 != order.end()) next = *(position + 1);
    if (page->prev.hidden) previous = none;
    else if (page->prev.page) previous = *page->prev.page;
    if (page->next.hidden) next = none;
    else if (page->next.page) next = *page->next.page;
    std::string pager;
    if (previous != none) {
      const auto& target = model.pages[previous];
      const std::string& label = page->prev.text.empty() ? target.title : page->prev.text;
      pager += "<a class=\"previous\" rel=\"prev\" href=\"" + url(target.output) + "\"><small>" + escapeHtml(ui.previous) +
               "</small>\xe2\x86\x90 " + escapeHtml(label) + "</a>";
    }
    if (next != none) {
      const auto& target = model.pages[next];
      const std::string& label = page->next.text.empty() ? target.title : page->next.text;
      pager += "<a class=\"next\" rel=\"next\" href=\"" + url(target.output) + "\"><small>" + escapeHtml(ui.next) + "</small>" +
               escapeHtml(label) + " \xe2\x86\x92</a>";
    }
    if (!pager.empty()) out += "<nav class=\"pager\" aria-label=\"" + escapeHtml(ui.previous_next) + "\">" + pager + "</nav>";
  }
  out += "</main></div>";

  // Footer.
  out += "<footer class=\"site\">";
  const std::string& footer = !model.config.footer.empty() || portal == nullptr ? model.config.footer : portal->portal->config.footer;
  if (!footer.empty()) out += "<span>" + escapeHtml(footer) + "</span>";
  out += "<span>" + escapeHtml(fillDocsUiText(ui.built_with, {{"generator", "ckdocs " + context.version}})) + "</span>";
  out += "<a href=\"" + url(std::string(kDocsSiteIndexPage)) + "\">" + escapeHtml(ui.site_index) + "</a>";
  if (llms) {
    out += "<a href=\"" + url(in.output + ".md") + "\" title=\"" + escapeHtml(ui.markdown_version) + "\">Markdown</a>";
    // The site index also leads to the covering llms.txt: the one at the
    // output's root, for a portal's sites and for translations alike.
    if (in.output == kDocsSiteIndexPage)
      out += "<a href=\"" + portalUrl(kDocsLlmsFile) + "\" title=\"" + escapeHtml(ui.llms_index) + "\">llms.txt</a>";
  }
  // The copy buttons' script, only where there is code to copy.
  out += "</footer><script>";
  out += pageScript({kDocsUiScript, in.article.find("<pre") != std::string::npos ? kDocsCodeScript : std::string_view()});
  out += "</script>";
  const auto emitExternalScript = [&](const std::string& href, std::string_view output_path) {
    const auto lowered = lowerAscii(output_path);
    const bool is_module = lowered.size() > 4 && lowered.ends_with(".mjs");
    out += is_module ? "<script type=\"module\" src=\"" + href + "\"></script>"
                     : "<script defer src=\"" + href + "\"></script>";
  };
  if (!context.script_output.empty()) {
    emitExternalScript(url(context.script_output), context.script_output);
  } else if (portal != nullptr && !portal->script_output.empty()) {
    emitExternalScript(portalUrl(portal->script_output), portal->script_output);
  }
  if (in.page && *in.page < context.page_script_outputs.size()) {
    for (const auto& script_out : context.page_script_outputs[*in.page]) {
      emitExternalScript(url(script_out), script_out);
    }
  }
  return out + "</body></html>";
}

std::string renderSiteSelector(const DocsPortalModel& portal, std::optional<std::size_t> current, std::string_view from_dir,
                               const DocsUiText& ui) {
  const auto icon = [from_dir](std::string_view path) {
    if (path.empty()) return std::string();
    return "<img class=\"site-select-icon\" src=\"" + escapeHtml(relativeUrl(from_dir, path)) + "\" alt=\"\" aria-hidden=\"true\">";
  };
  std::string out = "<details class=\"site-select\" style=\"--site-select-icon-size:" +
                    std::to_string(portal.config.selector.icon_size) + "px\"><summary>";
  if (current) out += icon(portal.sites[*current].entry.icon);
  out += current ? escapeHtml(portal.sites[*current].entry.title) : escapeHtml(ui.sites);
  out += "</summary><nav aria-label=\"" + escapeHtml(ui.documentation_sites) + "\"><ul>";
  for (std::size_t index = 0; index < portal.sites.size(); ++index) {
    const auto& site = portal.sites[index];
    out += "<li><a href=\"" + escapeHtml(relativeUrl(from_dir, site.entry.id + "/" + site.model.pages[site.model.home].output)) + "\"" +
           (current == index ? " aria-current=\"true\"" : "") + ">" + icon(site.entry.icon) + escapeHtml(site.entry.title) + "</a></li>";
  }
  if (!portal.config.selector.links.empty()) {
    out += "<li class=\"site-select-separator\" role=\"separator\"></li>";
    for (const auto& link : portal.config.selector.links) {
      out += "<li><a href=\"" + escapeHtml(link.url) + "\" rel=\"noopener\">" + icon(link.icon) + escapeHtml(link.title) + "</a></li>";
    }
  }
  return out + "</ul></nav></details>";
}

std::string renderStandaloneSiteSelector(const DocsConfig& config, const std::vector<std::string>& icon_outputs,
                                         std::string_view from_dir, const DocsUiText& ui) {
  std::string out = "<details class=\"site-select\" style=\"--site-select-icon-size:" +
                    std::to_string(config.selector.icon_size) + "px\"><summary>" +
                    escapeHtml(config.brand.empty() ? config.title : config.brand) +
                    "</summary><nav aria-label=\"" + escapeHtml(ui.documentation_sites) + "\"><ul>";
  for (std::size_t index = 0; index < config.selector.links.size(); ++index) {
    const auto& link = config.selector.links[index];
    const std::string& placed = index < icon_outputs.size() ? icon_outputs[index] : std::string();
    const std::string icon = placed.empty()
                                 ? std::string()
                                 : "<img class=\"site-select-icon\" src=\"" + escapeHtml(relativeUrl(from_dir, placed)) +
                                       "\" alt=\"\" aria-hidden=\"true\">";
    out += "<li><a href=\"" + escapeHtml(link.url) + "\" rel=\"noopener\">" + icon +
           escapeHtml(link.title) + "</a></li>";
  }
  return out + "</ul></nav></details>";
}

std::string renderHeaderLinks(const std::vector<DocsLink>& links, const DocsUiText& ui) {
  if (links.empty()) return {};
  std::string out = "<nav class=\"links\" aria-label=\"" + escapeHtml(ui.links) + "\">";
  for (const auto& link : links) {
    if (link.icon == "github") {
      out += "<a class=\"icon-button header-icon github-link\" href=\"" + escapeHtml(link.url) +
             "\" rel=\"noopener\" aria-label=\"" + escapeHtml(link.title) + "\" title=\"" + escapeHtml(link.title) + "\">" +
             std::string(kDocsGithubIcon) + "</a>";
    } else {
      out += "<a href=\"" + escapeHtml(link.url) + "\" rel=\"noopener\">" + escapeHtml(link.title) + "</a>";
    }
  }
  return out + "</nav>";
}

// Where an asset lands: like a page, relative to the source when inside it.
std::string assetOutputPath(const DocsSiteModel& model, std::string_view root_relative) {
  if (!model.source.empty() && root_relative.size() > model.source.size() && root_relative.starts_with(model.source) &&
      root_relative[model.source.size()] == '/') {
    return std::string(root_relative.substr(model.source.size() + 1));
  }
  return std::string(root_relative);
}

// A tag's file name: letters and digits lowercased, every other run of ASCII
// characters one `-`; other scripts are kept (and percent-encoded in links).
std::string tagSlug(std::string_view tag) {
  std::string slug;
  bool dash = false;
  for (const unsigned char byte : tag) {
    if (std::isalnum(byte) != 0 || byte >= 0x80) {
      if (dash && !slug.empty()) slug += '-';
      slug += static_cast<char>(std::tolower(byte));
      dash = false;
    } else {
      dash = true;
    }
  }
  return slug.empty() ? std::string("tag") : slug;
}

std::map<std::string, std::string> tagOutputs(const DocsSiteModel& model) {
  std::map<std::string, std::string> outputs;
  std::set<std::string> slugs{"index"};  // the page that lists the tags
  for (const auto& [tag, pages] : model.tags) {
    const std::string base = tagSlug(tag);
    std::string slug = base;
    for (std::size_t number = 2; !slugs.insert(slug).second; ++number) slug = base + "-" + std::to_string(number);
    outputs.emplace(tag, "tags/" + slug + ".html");
  }
  return outputs;
}

MarkdownLabels markdownLabels(const DocsUiText& ui) {
  MarkdownLabels labels;
  labels.note = ui.note;
  labels.tip = ui.tip;
  labels.important = ui.important;
  labels.warning = ui.warning;
  labels.caution = ui.caution;
  labels.info = ui.info;
  labels.danger = ui.danger;
  labels.details = ui.details;
  labels.footnotes = ui.footnotes;
  labels.back_to_reference = ui.back_to_reference;
  return labels;
}

// The directory `to` as seen from the directory `from` (both repository-
// relative): "" when they are the same, else a path with `..` as needed.
std::string relativeDirectory(std::string_view from, std::string_view to) {
  const auto source = splitPath(from);
  const auto target = splitPath(to);
  std::size_t common = 0;
  while (common < source.size() && common < target.size() && source[common] == target[common]) ++common;
  std::string result;
  for (std::size_t index = common; index < source.size(); ++index) result += result.empty() ? ".." : "/..";
  for (std::size_t index = common; index < target.size(); ++index) {
    if (!result.empty()) result += '/';
    result += target[index];
  }
  return result;
}

// The output-root-relative path of the page `root_relative` names in another
// site of `portal`, in any of its languages, that is read from the same tree
// as `model` (a site from another Git ref has its own files): the file itself,
// or a directory's README.md / index.md.
std::optional<std::string> otherSitePage(const DocsPortalModel& portal, const DocsSiteModel& model, const std::string& root_relative,
                                         bool directory) {
  const auto among = [&](const DocsSiteModel& site, const std::string& prefix) -> std::optional<std::string> {
    if (&site == &model) return std::nullopt;
    for (const auto& page : site.pages) {
      if (page.fallback) continue;
      const bool match = (!directory && page.source == root_relative) ||
                         page.source == joinPath(root_relative, "README.md") || page.source == joinPath(root_relative, "index.md");
      if (match) return prefix + page.output;
    }
    return std::nullopt;
  };
  for (const auto& site : portal.sites) {
    if (site.model.root != model.root) continue;
    if (auto found = among(site.model, site.entry.id + "/")) return found;
    for (const auto& translation : site.model.translations) {
      if (auto found = among(translation, site.entry.id + "/" + translation.lang + "/")) return found;
    }
  }
  return std::nullopt;
}

// Which page a file of the tree is, for the links of one language's pages:
// the output-root-relative path by root-relative source.
//
// A page written for its language reaches the page a link names, in whichever
// language that is: `../guide.md` from docs/de/ is the English page. A page
// that stands in for a missing translation was written for the default
// language and is shown in another, so there a link leads to this language's
// page of the same place.
struct PageLinks {
  std::map<std::string, std::string> own;       // for the pages of this language's tree
  std::map<std::string, std::string> stand_in;  // for the pages taken over from the default language
};

PageLinks pageLinks(const DocsSiteModel& model, const std::string& prefix, const DocsSiteModel* languages,
                    const std::string& languages_prefix) {
  PageLinks links;
  const auto add = [](std::map<std::string, std::string>& to, const std::string& source, const std::string& path) {
    if (!source.empty()) to.emplace(source, path);
  };
  for (const auto& page : model.pages) {
    const std::string path = prefix + page.output;
    add(links.own, page.fallback ? page.alias : page.source, path);
    add(links.stand_in, page.fallback ? page.source : page.alias, path);
  }
  for (const auto& page : model.pages) add(links.stand_in, page.fallback ? page.alias : page.source, prefix + page.output);
  // Then the other languages, each page under the name its own tree gives it.
  const auto addOthers = [&](const DocsSiteModel& other, const std::string& other_prefix) {
    if (&other == &model) return;
    for (const auto& page : other.pages) {
      add(links.own, page.fallback ? page.alias : page.source, other_prefix + page.output);
      add(links.stand_in, page.fallback ? page.alias : page.source, other_prefix + page.output);
    }
  };
  if (languages != nullptr) {
    addOthers(*languages, languages_prefix);
    for (const auto& translation : languages->translations) addOthers(translation, languages_prefix + translation.lang + "/");
  }
  return links;
}

// Whether the site has another file where a redirect should stand, which is
// that file only on this disk: `Setup.html` beside the page `setup.html` where
// the case of letters is ignored. A page that was renamed in nothing but case
// has such an old address. The file stays, since a redirect in its place would
// lead to itself, and the address leads to it anyway.
bool standsUnderOtherName(Build& build, const std::string& path, const std::string& named_by) {
  const auto other = build.output.present(path);
  if (!other || *other == path || other->ends_with('/')) return false;
  build.report.notes.push_back(build.label + named_by + ": no redirect is written at '" + path + "', which is the same file as '" +
                               *other + "' on this disk");
  return true;
}

// Whether an output path lies in one of ckdocs' own directories.
bool reservedOutput(std::string_view path) { return path.starts_with(kDocsReservedPrefix); }

// A small page standing at an address a page had before: an immediate refresh
// to the new place, its canonical link, and a visible link for anything that
// does not follow the refresh. A refresh drops the place in the page the old
// address named, so a script goes there first, with it.
void writeRedirect(Build& build, const std::string& path, const std::string& target, const std::string& fragment,
                   const std::string& title, bool page, const std::string& canonical, bool llms, const DocsSiteModel& site) {
  const std::string place = fragment.empty() ? std::string() : "#" + encodePathSegment(fragment);
  const auto href = escapeHtml(target + place);
  const auto address = page && !build.url.empty() ? escapeHtml(build.url + encodePathSegment(canonical)) : escapeHtml(target);
  build.output.write(path, "<!doctype html><html lang=\"" + escapeHtml(site.lang) + "\"" + (docsLanguageIsRightToLeft(site.lang) ? " dir=\"rtl\"" : "") +
         "><head><meta charset=\"utf-8\"><title>" + escapeHtml(title) +
         "</title><meta http-equiv=\"refresh\" content=\"0; url=" + href + "\"><link rel=\"canonical\" href=\"" + address +
         "\"><meta name=\"robots\" content=\"noindex\">" + (llms ? llmsDiscovery(directoryOf(path), path) : "") +
         "<script>(function(){var to=document.querySelector('meta[http-equiv]').content.slice(7);"
         "if(location.hash&&to.indexOf('#')<0)location.replace(to+location.hash)})()</script></head><body><p>" +
         escapeHtml(site.ui.moved) + " <a href=\"" + href + "\">" + escapeHtml(title) + "</a>.</p></body></html>\n");
  if (llms) {
    build.output.write(path + ".md", "# " + docsMarkdownText(title) + "\n\n" + docsMarkdownText(site.ui.moved) + " [" + docsMarkdownText(title) +
                       "](<" + target + (page ? ".md" : "") + place + ">).\n");
  }
  ++build.report.redirects_written;
}

// The text of the generated page for addresses without one.
std::string renderNotFound(const DocsUiText& ui, const std::string& home, const std::string& site_index) {
  return "<h1>" + escapeHtml(ui.not_found) + "</h1><p>" + escapeHtml(ui.not_found_text) + "</p><ul><li><a href=\"" + escapeHtml(home) +
         "\">" + escapeHtml(ui.home) + "</a></li>" +
         (site_index.empty() ? std::string() : "<li><a href=\"" + escapeHtml(site_index) + "\">" + escapeHtml(ui.site_index) + "</a></li>") + "</ul>";
}

// The opening sentence a listing shows for a page without a description.
constexpr std::size_t kLeadBytes = 200;

// Renders one site's pages, site index, search index and assets into the
// build's output below `prefix` ("" for a single site, "<id>/" in a portal).
//
// `leads`, when given, receives each page's opening text (docsArticleLead),
// indexed
// like model.pages, for llms.txt entries of pages without a description.
//
// `languages` is the default-language site when `model` is it or one of its
// translations (null when there are none), at `languages_prefix`; each
// translation is rendered below `<prefix><lang>/` after the site itself.
void renderSite(const DocsSiteModel& model, Build& build, const std::string& prefix, const PortalShell* portal,
                std::vector<std::string>* leads = nullptr,
                const DocsSiteModel* languages = nullptr, const std::string& languages_prefix = {}) {
  DocsOutput& tree = build.output;
  DocsBuildReport& result = build.report;
  std::error_code error;
  SiteContext context;
  context.model = &model;
  context.version = buildVersion();
  context.outlines.resize(model.pages.size());
  context.prefix = prefix;
  context.portal = portal;
  if (languages == nullptr && !model.translations.empty()) languages = &model;
  context.languages = languages;
  context.languages_prefix = languages == &model ? prefix : languages_prefix;
  context.url = build.url;
  context.served_under = build.served_under;

  // Site-relative outputs and their sources: pages, assets, the logo and
  // stylesheet.
  const PageLinks page_links = pageLinks(model, prefix, languages, context.languages_prefix);
  std::map<std::string, std::size_t> page_by_output;
  for (std::size_t index = 0; index < model.pages.size(); ++index) page_by_output.emplace(model.pages[index].output, index);
  const bool llms_enabled = portal != nullptr ? portal->portal->config.llms : model.config.llms;
  std::set<std::string> markdown_outputs;
  if (llms_enabled) {
    for (const auto& page : model.pages) {
      if (!page.not_found) markdown_outputs.insert(page.output + ".md");
    }
    markdown_outputs.insert(std::string(kDocsSiteIndexPage) + ".md");
  }
  if (const auto collision = page_by_output.find(std::string(kDocsSiteIndexPage)); collision != page_by_output.end()) {
    siteError("page '" + model.pages[collision->second].source + "' is written to '" + std::string(kDocsSiteIndexPage) +
              "', which is reserved for the generated site index");
  }
  // Tag pages: one per tag under tags/, plus tags/index.html.
  if (!model.tags.empty()) {
    for (const auto& [output, index] : page_by_output) {
      if (output.starts_with("tags/")) {
        siteError("page '" + model.pages[index].source + "' is written to '" + output +
                  "', where the tag pages go; rename it, or remove the site's tags");
      }
    }
    context.tag_outputs = tagOutputs(model);
  }
  std::map<std::string, std::string> assets;  // output path -> root-relative source
  for (const auto& [output, index] : page_by_output) {
    if (!reservedOutput(output)) continue;
    siteError("page '" + model.pages[index].source + "' would be written to '" + output + "'; names beginning with '" +
              std::string(kDocsReservedPrefix) + "' are reserved for what ckdocs generates");
  }
  // Copies a root-relative file into the site: its output path, or why it
  // cannot be copied (empty `output`).
  const auto placeAsset = [&](const std::string& root_relative, std::string& output) -> std::string {
    build.read(model.root / pathFromUtf8(root_relative));
    if (auto problem = unpublishable(model.root, *model.files, model.config.publish, root_relative, kMaximumPagesFileBytes);
        !problem.empty()) {
      return problem;
    }
    const std::string public_prefix = model.source.empty() ? "public/" : model.source + "/public/";
    const auto path = root_relative.starts_with(public_prefix) ? root_relative.substr(public_prefix.size())
                                                              : assetOutputPath(model, root_relative);
    if (reservedOutput(path)) {
      return "would be written to '" + path + "'; names beginning with '" + std::string(kDocsReservedPrefix) +
             "' are reserved for what ckdocs generates";
    }
    if (page_by_output.count(path) != 0) return "would overwrite the page '" + path + "'";
    if (markdown_outputs.count(path) != 0) return "would overwrite the generated Markdown page '" + path + "'";
    if (path == kDocsSiteIndexPage ||
        (prefix.empty() && (path == kDocsSitemapFile || (llms_enabled && path == kDocsLlmsFile)))) {
      return "would overwrite the generated '" + path + "'";
    }
    if (!model.tags.empty() && path.starts_with("tags/")) return "would be written among the tag pages under tags/";
    const auto [existing, inserted] = assets.try_emplace(path, root_relative);
    if (!inserted && existing->second != root_relative) {
      return "would be written to '" + path + "', like '" + existing->second + "'";
    }
    output = path;
    return {};
  };
  // The logo and stylesheet the configuration names must be copied.
  const auto addAsset = [&](const std::string& root_relative, const char* what) {
    std::string output;
    const std::string problem = placeAsset(root_relative, output);
    if (!problem.empty()) siteError(std::string(what) + " '" + root_relative + "' " + problem);
    return output;
  };
  // A site's own logo and favicon; in a portal they replace the portal's on
  // the site's pages, so each site can carry its own mark.
  if (!model.config.logo.empty()) context.logo_output = addAsset(model.config.logo, "site.logo");
  if (!model.config.favicon.empty()) context.favicon_output = addAsset(model.config.favicon, "site.favicon");
  if (!model.config.stylesheet.empty()) context.stylesheet_output = addAsset(model.config.stylesheet, "site.stylesheet");
  if (!model.config.script.empty()) context.script_output = addAsset(model.config.script, "site.script");
  context.page_script_outputs.resize(model.pages.size());
  if (!model.config.image.empty()) context.image_output = prefix + addAsset(model.config.image, "site.image");
  else if (portal != nullptr) context.image_output = portal->portal->config.image;
  if (portal == nullptr && !model.config.selector.links.empty()) {
    context.selector_link_icons.reserve(model.config.selector.links.size());
    for (const auto& link : model.config.selector.links) {
      context.selector_link_icons.push_back(
          link.icon.empty() ? std::string() : addAsset(link.icon, "site.selector.links[].icon"));
    }
  }

  const auto writeFile = [&](const std::string& site_path, const std::string& content) { tree.write(prefix + site_path, content); };

  // What the configuration publishes besides, named or not by any page. The
  // pages among them are written as pages anyway.
  std::set<std::string> published;
  for (const auto& file : model.files->publishedFiles(model.config.publish)) {
    if (page_links.own.count(file) != 0) continue;
    published.insert(file);
    std::string output;
    if (const auto problem = placeAsset(file, output); !problem.empty()) siteError("publish: '" + file + "' " + problem);
  }

  // Where the URLs of the page `page` start.
  const auto startOf = [&](const DocsPage& page) {
    return page.not_found && !build.served_under.empty() ? build.served_under : prefix + std::string(directoryOf(page.output));
  };
  // Where a link of the page `page` leads.
  const auto resolve = [&](const DocsPage& page, std::string_view target, bool image) -> Resolved {
    const auto& by_source = page.fallback ? page_links.stand_in : page_links.own;
    const std::string page_dir(directoryOf(page.source));
    const std::string out_dir = startOf(page);
    const auto broken = [](std::string reason) { return Resolved{{}, std::move(reason)}; };
    const auto to = [&](std::string_view path) { return Resolved{relativeUrl(out_dir, path), {}}; };
    // A Markdown file that is no page of the site has been kept out of it, by
    // `exclude`, as a draft, or by lying elsewhere. A link does not put its
    // source online, whichever way it is written; only `publish` does.
    const auto noPage = [&](const std::string& root_relative) {
      return broken(excluded(model.config.exclude, root_relative, model.source) ? "is not a page of this site: exclude in ckdocs.yml names it"
                                                                               : "is not a page of this site");
    };
    const auto asset = [&](const std::string& root_relative) {
      if (hasMarkdownExtension(root_relative) && published.count(root_relative) == 0) return noPage(root_relative);
      std::string output;
      auto problem = placeAsset(root_relative, output);
      return problem.empty() ? to(prefix + output) : broken(std::move(problem));
    };
    const auto normalized = normalizePath(target.starts_with('/') ? std::string(target.substr(1)) : joinPath(page_dir, target));
    if (!normalized) return broken("leaves the repository");
    const bool directory_target = target.ends_with('/') || target == "." || target == ".." || target.ends_with("/.") ||
                                  target.ends_with("/..");
    if (!directory_target) {
      if (const auto found = by_source.find(*normalized); found != by_source.end()) return to(found->second);
    }
    for (const auto* name : {"README.md", "index.md"}) {
      if (const auto found = by_source.find(joinPath(*normalized, name)); found != by_source.end()) return to(found->second);
    }
    // In a portal, a page of another site read from the same tree is
    // reached in that site's directory: the sites link to each other the
    // way their files do.
    if (portal != nullptr) {
      if (const auto other = otherSitePage(*portal->portal, model, *normalized, directory_target)) return to(*other);
    }
    // The source-relative clean URL lookup below also handles directories.
    if (const auto left_out = model.skipped.find(*normalized); left_out != model.skipped.end() && published.count(*normalized) == 0) {
      return broken("was left out of the site: it " + left_out->second);
    }
    // A real repository file takes precedence over a clean page alias,
    // including the existing asset/page collision check.
    // (Anything else at that path -- a link, or a path through one -- is
    // refused by placeAsset, not mistaken for a missing file.)
    const auto original_file = model.root / pathFromUtf8(*normalized);
    if (fs::is_regular_file(original_file, error) || fs::is_symlink(original_file, error)) return asset(*normalized);
    // Clean URLs from documentation tools: /guide, /guide.html and
    // /section/ are interpreted against the source tree only after the
    // existing repository-relative lookup has had first refusal.
    std::vector<std::string> candidates{*normalized};
    if (target.starts_with('/') && !model.source.empty()) candidates.push_back(joinPath(model.source, *normalized));
    for (const auto& candidate : candidates) {
      if (const auto found = by_source.find(candidate); found != by_source.end()) return to(found->second);
      if (!image && !hasMarkdownExtension(candidate)) {
        std::string clean = candidate;
        if (clean.ends_with(".html")) clean.resize(clean.size() - 5);
        if (const auto found = by_source.find(clean + ".md"); found != by_source.end()) return to(found->second);
      }
      for (const auto* name : {"README.md", "index.md"}) {
        if (const auto found = by_source.find(candidate + "/" + name); found != by_source.end()) return to(found->second);
      }
    }
    if (target == "/") return to(prefix + model.pages[model.home].output);
    if (target.starts_with('/') && !model.source.empty()) {
      const auto public_file = model.source + "/public/" + *normalized;
      if (const auto found = by_source.find(public_file); found != by_source.end()) return to(found->second);
      if (isTreeFile(model.root, public_file)) return asset(public_file);
    }
    if (directory_target || normalized->empty()) return broken("is a directory without an index page");
    if (hasMarkdownExtension(*normalized)) return noPage(*normalized);
    build.read(original_file);  // it may appear while somebody watches
    return broken("does not exist");
  };

  // Render and write every page.
  Diagrams diagrams(build, prefix);
  DocsSearchIndex search_index;
  for (std::size_t index = 0; index < model.pages.size(); ++index) {
    build.continueOrStop();
    const DocsPage& page = model.pages[index];
    auto& outline = context.outlines[index];
    // A fallback page's fragments are checked in its own language; the
    // translations it links to here may name their headings differently.
    Document document(build, diagrams,
                      {model.root, *model.files, model.config.publish, model.ui, model.config.line_numbers, page.source,
                       prefix + page.output, startOf(page), !page.fallback},
                      [&](std::string_view target, bool image) { return resolve(page, target, image); });
    std::string article = document.render(&outline);
    // The page's title stands above its text: the text's own, or else the one
    // front matter gives, unless the page wants none.
    const bool untitled = page.title_given && !page.hide_title && !page.landing &&
                          std::none_of(outline.begin(), outline.end(), [](const MarkdownHeading& heading) { return heading.level == 1; });
    const auto withTitle = [&](std::string html) {
      if (page.hide_title) return withoutTitle(std::move(html));
      return untitled ? "<h1>" + escapeHtml(page.title) + "</h1>\n" + html : html;
    };
    const std::string banner = page.landing ? document.banner(*page.landing) : std::string();  // a home page's hero and features
    const std::string& description = page.description.empty() && page.home ? model.config.description : page.description;
    const auto sections = docsArticleSections(page.hide_title ? withoutTitle(article) : article, outline);
    if (leads != nullptr) {
      leads->resize(model.pages.size());
      (*leads)[index] = docsArticleLead(sections, kLeadBytes);
    }
    if (model.config.search && page.search) {
      DocsSearchPage entry;
      entry.title = page.title;
      entry.url = encodePathSegment(page.output);
      entry.description = description;
      entry.author = page.author;
      entry.tags = page.tags;
      entry.keywords = page.keywords;
      entry.sections = sections;
      // What a landing page shows above its text is found with the page.
      if (!banner.empty()) entry.sections.front().text = docsArticleText(banner) + " " + entry.sections.front().text;
      search_index.add(entry);
    }
    ShellInput input;
    input.title = page.title;
    input.description = description;
    input.output = page.output;
    input.article = banner + withByline(withTitle(std::move(article)), page);
    input.outline = &outline;
    input.page = index;
    input.not_found = page.not_found;
    if (page.not_found && build.served_under.empty()) {
      build.warn(page.source + ": without site.url its links work only for a missing address at the top level of the site");
    }
    auto anchors = docsArticleAnchors(input.article);
    anchors.insert("main-content");
    build.addAnchors(prefix + page.output, page.source, std::move(anchors));
    if (llms_enabled && !page.not_found) {
      const auto plain = document.renderPlain();
      build.writeMarkdown(prefix + page.output, page.source,
                          plain ? banner + withByline(withTitle(*plain), page) : input.article);
    }
    document.finish();
    if (!page.scripts.empty()) {
      const std::string page_dir(directoryOf(page.source));
      auto& outs = context.page_script_outputs[index];
      for (const auto& raw : page.scripts) {
        const auto normalized = normalizePath(raw.starts_with('/') ? raw.substr(1) : joinPath(page_dir, raw));
        if (!normalized) {
          build.warn(page.source + ": script '" + raw + "' leaves the repository");
          continue;
        }
        std::string target_file;
        const auto direct = model.root / pathFromUtf8(*normalized);
        std::error_code fs_err;
        if (fs::is_regular_file(direct, fs_err) || fs::is_symlink(direct, fs_err)) {
          target_file = *normalized;
        } else if (raw.starts_with('/') && !model.source.empty()) {
          const auto public_file = model.source + "/public/" + *normalized;
          const auto pub_path = model.root / pathFromUtf8(public_file);
          if (fs::is_regular_file(pub_path, fs_err) || fs::is_symlink(pub_path, fs_err)) target_file = public_file;
        }
        if (target_file.empty()) {
          build.read(direct);
          build.warn(page.source + ": script '" + raw + "' does not exist");
          continue;
        }
        std::string output;
        if (const auto problem = placeAsset(target_file, output); !problem.empty()) {
          build.warn(page.source + ": script '" + raw + "' " + problem);
          continue;
        }
        if (output == context.script_output) continue;
        if (std::find(outs.begin(), outs.end(), output) == outs.end()) outs.push_back(std::move(output));
      }
    }
    writeFile(page.output, renderShell(context, input));
    ++result.pages_written;
  }

  if (model.config.search) {
    for (const auto& [path, content] : search_index.files()) {
      writeFile(path, content);
      ++result.assets_generated;
    }
  }

  // The site index: every tab, page, and h2/h3, as plain nested lists.
  {
    std::string body = "<h1>" + escapeHtml(model.ui.site_index) + "</h1>";
    const std::string from_dir;  // the index page sits at the site root
    const auto pageEntry = [&](std::size_t index) {
      const auto& page = model.pages[index];
      std::string entry = "<a href=\"" + escapeHtml(relativeUrl(from_dir, page.output)) + "\">" + escapeHtml(page.title) + "</a>";
      // The page's front matter description, as a one-line summary under its link.
      const std::string& summary = page.description.empty() && page.home ? model.config.description : page.description;
      if (!summary.empty()) entry += "<p class=\"index-description\">" + escapeHtml(summary) + "</p>";
      std::string headings;
      for (const auto& heading : context.outlines[index]) {
        if (heading.level != 2 && heading.level != 3) continue;
        headings += "<li><a href=\"" + escapeHtml(relativeUrl(from_dir, page.output)) + "#" + escapeHtml(encodePathSegment(heading.id)) + "\">" +
                    escapeHtml(heading.text) + "</a></li>";
      }
      if (!headings.empty()) entry += "<ul class=\"index-headings\">" + headings + "</ul>";
      return entry;
    };
    const std::function<void(const std::vector<DocsNavItem>&)> renderItems = [&](const std::vector<DocsNavItem>& items) {
      body += "<ul>";
      for (const auto& item : items) {
        body += "<li>";
        body += item.page ? pageEntry(*item.page) : !item.url.empty() ? externalLink(item, "") : escapeHtml(item.title);
        if (!item.children.empty()) renderItems(item.children);
        body += "</li>";
      }
      body += "</ul>";
    };
    for (const auto& tab : model.nav) {
      if (!tab.url.empty()) {
        body += "<h2>" + externalLink(tab, "") + "</h2>";
        continue;
      }
      body += "<h2>" + escapeHtml(tab.title) + "</h2>";
      if (tab.page && tab.children.empty()) body += "<ul><li>" + pageEntry(*tab.page) + "</li></ul>";
      else if (tab.page) body += "<ul><li>" + pageEntry(*tab.page) + "</li></ul>", renderItems(tab.children);
      else renderItems(tab.children);
    }
    std::string others;
    for (const auto index : model.unlisted) {
      if (!model.pages[index].not_found) others += "<li>" + pageEntry(index) + "</li>";
    }
    if (!others.empty()) body += "<h2>" + escapeHtml(model.ui.other_pages) + "</h2><ul>" + others + "</ul>";
    ShellInput input;
    input.title = model.ui.site_index;
    input.output = std::string(kDocsSiteIndexPage);
    input.article = "<div class=\"site-index\">" + body + "</div>";
    if (llms_enabled) build.writeMarkdown(prefix + input.output, input.output, input.article);
    writeFile(input.output, renderShell(context, input));
  }

  // The tag pages: every tag with its count, and each tag's pages.
  if (!model.tags.empty()) {
    const auto countText = [&](std::size_t count) {
      return count == 1 ? model.ui.page_count_one : fillDocsUiText(model.ui.page_count, {{"count", std::to_string(count)}});
    };
    std::string index_body = "<h1>" + escapeHtml(model.ui.tags) + "</h1><ul class=\"tag-list\">";
    for (const auto& [tag, pages] : model.tags) {
      const std::string& output = context.tag_outputs.at(tag);
      index_body += "<li><a href=\"" + escapeHtml(relativeUrl("tags", output)) + "\">" + escapeHtml(tag) + "</a> <span class=\"tag-count\">" +
                    escapeHtml(countText(pages.size())) + "</span></li>";
      const std::string title = fillDocsUiText(model.ui.tagged, {{"tag", tag}});
      std::string body = "<h1>" + escapeHtml(title) + "</h1><ul class=\"tagged-pages\">";
      for (const auto page_index : pages) {
        const DocsPage& page = model.pages[page_index];
        body += "<li><a href=\"" + escapeHtml(relativeUrl("tags", page.output)) + "\">" + escapeHtml(page.title) + "</a>";
        if (!page.description.empty()) body += "<p class=\"index-description\">" + escapeHtml(page.description) + "</p>";
        body += "</li>";
      }
      body += "</ul><p class=\"all-tags\"><a href=\"index.html\">" + escapeHtml(model.ui.tags) + "</a></p>";
      ShellInput input;
      input.title = title;
      input.output = output;
      input.article = "<div class=\"tag-page\">" + body + "</div>";
      if (llms_enabled) build.writeMarkdown(prefix + output, output, input.article);
      writeFile(output, renderShell(context, input));
      ++result.pages_written;
    }
    index_body += "</ul>";
    ShellInput input;
    input.title = model.ui.tags;
    input.output = "tags/index.html";
    input.article = "<div class=\"tag-page\">" + index_body + "</div>";
    if (llms_enabled) build.writeMarkdown(prefix + input.output, input.output, input.article);
    writeFile(input.output, renderShell(context, input));
    ++result.pages_written;
  }

  // The page for addresses without one, unless the site has its own. In a
  // portal it is the portal's.
  if (prefix.empty() && !build.served_under.empty() && !tree.written(std::string(kDocsNotFoundPage)) &&
      assets.count(std::string(kDocsNotFoundPage)) == 0) {
    ShellInput input;
    input.title = model.ui.not_found;
    input.output = std::string(kDocsNotFoundPage);
    input.article = renderNotFound(model.ui, relativeUrl(build.served_under, model.pages[model.home].output),
                                   relativeUrl(build.served_under, kDocsSiteIndexPage));
    input.not_found = true;
    writeFile(input.output, renderShell(context, input));
  }

  // Assets.
  for (const auto& [output, source] : assets) {
    build.continueOrStop();
    const auto asset = readTreeFile(model.root, source, kMaximumPagesFileBytes);
    if (!asset) siteError("cannot read '" + source + "'");
    writeFile(output, *asset);
    ++result.assets_copied;
  }

  // The addresses pages had before.
  for (const auto& redirect : model.redirects) {
    if (standsUnderOtherName(build, prefix + redirect.output, redirect.named_by)) continue;
    if (tree.written(prefix + redirect.output) || (llms_enabled && tree.written(prefix + redirect.output + ".md"))) {
      siteError(redirect.named_by + ": the redirect from '" + redirect.output + "' would overwrite another output of the site");
    }
    const DocsPage* page = redirect.page ? &model.pages[*redirect.page] : nullptr;
    const std::string target = page == nullptr ? redirect.url : relativeUrl(directoryOf(redirect.output), page->output);
    // A translation's headings have other names; without the one named, its
    // reader arrives at the top of the page.
    if (page != nullptr && !redirect.fragment.empty() && (languages == nullptr || languages == &model)) {
      build.useAnchor(redirect.named_by, redirect.line, prefix + page->output, redirect.fragment);
    }
    writeRedirect(build, prefix + redirect.output, target, redirect.fragment, page == nullptr ? redirect.url : page->title,
                  page != nullptr, page == nullptr ? redirect.url : prefix + page->output, llms_enabled, model);
  }

  // The translations, each below its language's directory.
  for (const auto& translation : model.translations) {
    renderSite(translation, build, prefix + translation.lang + "/", portal, nullptr, languages,
               context.languages_prefix);
  }
}

// One site's pages as sitemap.xml and llms.txt list them, below `prefix`
// ("" or "<id>/"): a section per tab in nav order, then the pages outside the
// nav under "Optional".
struct ListingPage {
  std::string title;
  std::string path;  // output-root-relative
  std::string description;
  std::string date;
};
struct ListingSection {
  std::string title;
  std::vector<ListingPage> pages;
};

// The day a page last changed, for the sitemap: as Git knows it, or else the
// date the page gives itself.
const std::string& changedOn(const DocsPage& page) { return page.last_changed.empty() ? page.date : page.last_changed; }

// Pages without a description fall back to their opening text, `leads`.
std::vector<ListingSection> siteListing(const DocsSiteModel& model, const std::string& prefix,
                                        const std::string& title_prefix, bool with_unlisted,
                                        const std::vector<std::string>& leads) {
  std::vector<ListingSection> sections;
  const auto entry = [&](std::size_t index) {
    const DocsPage& page = model.pages[index];
    std::string summary = page.description.empty() && page.home ? model.config.description : page.description;
    if (summary.empty() && index < leads.size()) summary = leads[index];
    return ListingPage{page.title, prefix + page.output, summary, changedOn(page)};
  };
  for (const auto& tab : model.nav) {
    std::vector<std::size_t> order;
    collectReadingOrder(tab, order);
    ListingSection section{title_prefix + tab.title, {}};
    for (const auto index : order) {
      if (!model.pages[index].unlisted) section.pages.push_back(entry(index));
    }
    if (!section.pages.empty()) sections.push_back(std::move(section));
  }
  if (with_unlisted && !model.unlisted.empty()) {
    ListingSection optional{"Optional", {}};
    for (const auto index : model.unlisted) {
      if (!model.pages[index].unlisted) optional.pages.push_back(entry(index));
    }
    if (!optional.pages.empty()) sections.push_back(std::move(optional));
  }
  return sections;
}

// The translations' own pages, in their reading order, below `prefix`.
std::vector<ListingPage> translatedListing(const DocsSiteModel& model, const std::string& prefix) {
  std::vector<ListingPage> pages;
  for (const auto& translation : model.translations) {
    const auto entry = [&](std::size_t index) {
      const DocsPage& page = translation.pages[index];
      if (!page.fallback && !page.unlisted) pages.push_back({page.title, prefix + translation.lang + "/" + page.output, page.description, changedOn(page)});
    };
    for (const auto index : translation.reading_order) entry(index);
    for (const auto index : translation.unlisted) entry(index);
  }
  return pages;
}

std::string escapeXml(std::string_view value) {
  std::string out;
  for (const char byte : value) {
    switch (byte) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out += byte;
    }
  }
  return out;
}

// Markdown link text and descriptions on one line, with the characters that
// would end a link label escaped.
std::string llmsText(std::string_view value) {
  std::string out;
  for (const char byte : value) {
    if (byte == '\n' || byte == '\r') {
      out += ' ';
    } else {
      if (byte == '[' || byte == ']' || byte == '\\') out += '\\';
      out += byte;
    }
  }
  return out;
}

// sitemap.xml (only with a base URL) and llms.txt at the output root.
// `translated` lists the translations' own pages (not fallbacks), which the
// sitemap holds too; llms.txt keeps to the default language.
void writeListings(DocsOutput& tree, const std::string& title, const std::string& description, const std::string& base_url,
                   const std::vector<ListingSection>& sections, bool llms_enabled,
                   const std::vector<ListingPage>& translated = {}) {
  const auto href = [&](const std::string& path) {
    const std::string encoded = encodePathSegment(path);
    return base_url.empty() ? encoded : base_url + encoded;
  };
  for (const std::string_view name : {kDocsSitemapFile, kDocsLlmsFile}) {
    if (name == kDocsLlmsFile && !llms_enabled) continue;
    if (tree.written(std::string(name))) siteError("'" + std::string(name) + "' would overwrite another output");
  }
  if (!base_url.empty()) {
    std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">\n";
    std::set<std::string> listed;
    for (const auto& section : sections) {
      for (const auto& page : section.pages) {
        if (!listed.insert(page.path).second) continue;
        xml += "  <url><loc>" + escapeXml(href(page.path)) + "</loc>";
        if (!page.date.empty()) xml += "<lastmod>" + page.date + "</lastmod>";
        xml += "</url>\n";
      }
    }
    for (const auto& page : translated) {
      if (!listed.insert(page.path).second) continue;
      xml += "  <url><loc>" + escapeXml(href(page.path)) + "</loc>";
      if (!page.date.empty()) xml += "<lastmod>" + page.date + "</lastmod>";
      xml += "</url>\n";
    }
    xml += "</urlset>\n";
    tree.write(std::string(kDocsSitemapFile), xml);
  }
  if (!llms_enabled) return;
  std::string text = "# " + llmsText(title) + "\n";
  if (!description.empty()) text += "\n> " + llmsText(description) + "\n";
  for (const auto& section : sections) {
    text += "\n## " + llmsText(section.title) + "\n\n";
    for (const auto& page : section.pages) {
      text += "- [" + llmsText(page.title) + "](" + href(page.path + ".md") + ")";
      if (!page.description.empty()) text += ": " + llmsText(page.description);
      text += "\n";
    }
  }
  tree.write(std::string(kDocsLlmsFile), text);
}

void finish(Build& build) {
  DocsOutput& tree = build.output;
  DocsBuildReport& result = build.report;
  build.checkAnchors();
  tree.commit(buildVersion(), result.pages_written);
  result.bytes_written = tree.bytes();
  result.kept = tree.kept();
}

}  // namespace

void buildDocsSite(const DocsSiteModel& model, const fs::path& out_path, const DocsBuildOptions& options,
                   DocsBuildReport* report) {
  DocsBuildReport local_report;
  DocsBuildReport& result = report != nullptr ? *report : local_report;
  result = DocsBuildReport{};
  if (model.pages.empty()) siteError("the site has no pages");
  DocsOutput tree(out_path, options.clean);
  std::vector<std::string> leads;
  Build build(tree, options, result);
  build.publishedAt(model.config.url);
  build.addNotes(model);
  build.addMarkdownPages(model, "");
  renderSite(model, build, "", nullptr, &leads);
  writeListings(tree, model.title, model.config.description, model.config.url, siteListing(model, "", "", true, leads),
                model.config.llms, translatedListing(model, ""));
  finish(build);
}


// ---- several sites in one build (a portal) ----------------------------------

namespace {

// A failure inside one site, restated with the site's id.
[[noreturn]] void rethrowForSite(const std::string& id, const std::exception& failure) {
  std::string message = failure.what();
  if (message.starts_with("ckdocs: ")) message.erase(0, 8);
  siteError("site '" + id + "': " + message);
}

std::string trimmedOutput(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '\0')) text.pop_back();
  return text;
}

// The committed tree of `entry.ref` -- or of `origin/<ref>`, the form a
// CI clone that fetched the branch holds -- extracted with `git archive`
// into a fresh directory below the portal's private scratch directory.
struct RefTree {
  fs::path directory;
  std::optional<DocsTree::Origin> origin;  // unknown for a --ref-tree directory
};
RefTree extractRef(const fs::path& root, const DocsTree& files, const DocsSiteEntry& entry, std::shared_ptr<const fs::path>& scratch,
                    std::size_t number) {
  const auto unavailable = [&]() {
    siteError("site '" + entry.id + "': ref '" + entry.ref +
              "' is not available (no Git repository here, or a clone without that branch); fetch it, or pass --ref-tree " +
              entry.ref + "=DIR");
  };
  if (!files.repository()) unavailable();
  ProcessOptions resolve = docsGitOptions();
  resolve.output_limit = 256;
  std::string commit;
  for (const auto& candidate : {entry.ref, "origin/" + entry.ref}) {
    const auto resolved = runProcess({"git", "-C", root.string(), "rev-parse", "--verify", "--quiet", "--end-of-options",
                                      candidate + "^{commit}"},
                                     resolve);
    if (resolved.exit_code == 0 && !resolved.timed_out) {
      commit = trimmedOutput(resolved.output);
      break;
    }
  }
  if (commit.empty() || !std::all_of(commit.begin(), commit.end(), [](unsigned char byte) { return std::isxdigit(byte) != 0; })) {
    unavailable();
  }
  if (!scratch) {
    const auto temporary = createTempDirectory(fs::temp_directory_path(), "ckdocs-refs-");
    scratch = std::shared_ptr<const fs::path>(new fs::path(temporary), [](const fs::path* path) {
      std::error_code ignored;
      fs::remove_all(*path, ignored);
      delete path;
    });
  }
  const fs::path tree = *scratch / ("tree-" + std::to_string(number));
  const fs::path archive = *scratch / ("tree-" + std::to_string(number) + ".tar");
  ProcessOptions extract = docsGitOptions();
  extract.timeout = std::chrono::seconds(120);
  extract.output_limit = 64 * 1024;
  // --output writes the archive itself; runProcess merges stdout and stderr,
  // so the tar stream never passes through it.
  const auto archived =
      runProcess({"git", "-C", root.string(), "archive", "--format=tar", "--output=" + archive.string(), commit}, extract);
  if (archived.exit_code != 0 || archived.timed_out) {
    siteError("site '" + entry.id + "': git archive of ref '" + entry.ref + "' failed: " + trimmedOutput(archived.output));
  }
  TarExtractOptions limits;
  limits.max_archive_bytes = kMaximumPagesSiteBytes;
  limits.max_bytes = kMaximumPagesSiteBytes;
  limits.max_file_bytes = kMaximumPagesFileBytes;
  limits.max_entries = kMaximumPagesEntries;
  // The site reader ignores links; do not materialize them from a Git tree.
  limits.skip_non_regular = true;
  try { extractRegularTreeTar(archive, tree, limits); }
  catch (const std::exception& failure) {
    siteError("site '" + entry.id + "': unpacking ref '" + entry.ref + "' failed: " + failure.what());
  }
  std::error_code error;
  fs::remove(archive, error);
  // `git archive` packs the directory it runs in: the tree starts where
  // `root` lies in the repository.
  return {tree, DocsTree::Origin{root, commit, files.origin()->prefix, files.origin()->shallow}};
}

// A page of the portal itself -- the welcome page, and the one for addresses
// without a page: the portal's own shell (brand, a selector with no current
// site, the portal's links; no tabs, sidebar or search) around `article`.
struct PortalPage {
  std::string title;
  std::string description;
  std::string article;
  std::string from_dir;  // see relativeUrl
  bool not_found = false;
};
std::string renderPortalPage(const DocsPortalModel& portal, const PortalShell& shell, const std::string& version, const PortalPage& page) {
  const DocsConfig& config = portal.config;
  const DocsUiText& ui = shell.ui;
  const auto url = [&](std::string_view target) { return escapeHtml(relativeUrl(page.from_dir, target)); };
  const bool llms = config.llms && !page.not_found;
  const std::string lang = config.lang.empty() ? std::string("en") : config.lang;
  std::string out = "<!doctype html><html lang=\"" + escapeHtml(lang) + "\"" + (docsLanguageIsRightToLeft(lang) ? " dir=\"rtl\"" : "") +
                    "><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
  out += "<title>" + escapeHtml(page.title == config.title ? page.title : page.title + " · " + config.title) + "</title>";
  if (!page.description.empty()) out += "<meta name=\"description\" content=\"" + escapeHtml(page.description) + "\">";
  if (page.not_found) out += "<meta name=\"robots\" content=\"noindex\">";
  else out += renderPreview(config.url, "index.html", page.title, page.description, config.title, config.image, true);
  out += "<meta name=\"generator\" content=\"ckdocs " + escapeHtml(version) + "\">";
  if (llms) out += llmsDiscovery("", "index.html");
  if (!shell.favicon_output.empty()) out += "<link rel=\"icon\" href=\"" + url(shell.favicon_output) + "\">";
  out += "<style>";
  out += kDocsStyles;
  out += kMarkdownStyles;
  out += "</style>";
  if (!shell.stylesheet_output.empty()) out += "<link rel=\"stylesheet\" href=\"" + url(shell.stylesheet_output) + "\">";
  const bool has_code = page.article.find("<pre") != std::string::npos;
  out += "</head><body" + scriptLabels(ui) + "><a class=\"skip-link\" href=\"#main-content\">" + escapeHtml(ui.skip_to_content) + "</a>";
  out += "<header class=\"site\"><a class=\"brand\" href=\"" + url("index.html") + "\">";
  if (!shell.logo_output.empty()) out += "<img src=\"" + url(shell.logo_output) + "\" alt=\"\">";
  out += escapeHtml(config.brand.empty() ? config.title : config.brand) + "</a>";
  out += renderSiteSelector(portal, std::nullopt, page.from_dir, ui);
  out += renderHeaderLinks(config.links, ui);
  out += renderThemePicker(ui);
  out += "</header><div class=\"page portal\"><main id=\"main-content\"><article>" + page.article +
         "</article></main></div><footer class=\"site\">";
  if (!config.footer.empty()) out += "<span>" + escapeHtml(config.footer) + "</span>";
  out += "<span>" + escapeHtml(fillDocsUiText(ui.built_with, {{"generator", "ckdocs " + version}})) + "</span>";
  if (llms) out += "<a href=\"index.html.md\" title=\"" + escapeHtml(ui.markdown_version) + "\">Markdown</a>";
  out += "</footer><script>";
  out += pageScript({kDocsUiScript, has_code ? kDocsCodeScript : std::string_view()});
  out += "</script>";
  if (!shell.script_output.empty()) {
    const auto lowered = lowerAscii(shell.script_output);
    const bool is_module = lowered.size() > 4 && lowered.ends_with(".mjs");
    out += is_module ? "<script type=\"module\" src=\"" + url(shell.script_output) + "\"></script>"
                     : "<script defer src=\"" + url(shell.script_output) + "\"></script>";
  }
  return out + "</body></html>";
}

}  // namespace

DocsPortalModel loadDocsPortal(const fs::path& root, const DocsConfig& config, const DocsPortalOptions& options,
                               std::vector<std::string>* warnings) {
  if (config.sites.empty()) siteError("the config lists no 'sites'");
  std::error_code error;
  if (!fs::is_directory(root, error)) siteError("'" + root.string() + "' is not a directory");
  DocsPortalModel portal;
  portal.root = root;
  portal.files = DocsTree::open(root);
  portal.config = config;
  if (!config.home.empty()) {
    if (const auto problem = unpublishable(root, *portal.files, config.publish, config.home, kMaximumMarkdownInputBytes);
        !problem.empty()) {
      siteError("home page '" + config.home + "' (the welcome page's intro) " + problem);
    }
  }

  std::map<std::string, RefTree> trees;  // by ref
  std::map<fs::path, std::shared_ptr<const DocsTree>> files{{root, portal.files}};
  for (const DocsSiteEntry& entry : config.sites) {
    RefTree tree{root, std::nullopt};
    if (!entry.ref.empty()) {
      if (const auto known = trees.find(entry.ref); known != trees.end()) {
        tree = known->second;
      } else if (const auto given = options.ref_trees.find(entry.ref); given != options.ref_trees.end()) {
        tree.directory = fs::absolute(given->second, error);
        if (error || !fs::is_directory(tree.directory, error)) {
          siteError("site '" + entry.id + "': --ref-tree " + entry.ref + "=" + given->second.string() + " is not a directory");
        }
      } else {
        tree = extractRef(root, *portal.files, entry, portal.extracted, trees.size());
      }
      trees.emplace(entry.ref, tree);
    }
    const fs::path& site_root = tree.directory;
    // The tree of a ref is complete as it is; a repository it may lie in (a
    // scratch directory of the work tree) says nothing about it.
    auto& site_files = files[site_root];
    if (!site_files) site_files = DocsTree::open(site_root, true, tree.origin);

    // The site's own config, relative to its root.
    const std::string config_path = entry.config.empty() ? std::string("ckdocs.yml") : entry.config;
    const std::string where = entry.ref.empty() ? std::string() : " in ref '" + entry.ref + "'";
    DocsConfig site_config;
    const auto file = treeFile(site_root, config_path, kMaximumDocsConfigBytes + 1, true);
    if (file.status != TreeFileStatus::Missing) {
      if (file.status == TreeFileStatus::NotRegular) {
        siteError("site '" + entry.id + "': config '" + config_path + "'" + where + " is not a regular file");
      }
      if (file.status != TreeFileStatus::Ok) siteError("site '" + entry.id + "': cannot read config '" + config_path + "'" + where);
      try {
        site_config = parseDocsConfig(file.content);
      } catch (const std::exception& failure) {
        siteError("site '" + entry.id + "': config '" + config_path + "'" + where + ": " + failure.what());
      }
      if (!site_config.sites.empty()) {
        siteError("site '" + entry.id + "': config '" + config_path + "'" + where +
                  " lists 'sites' itself; a site needs an ordinary single-site config (set 'config' to one)");
      }
    } else if (!entry.config.empty()) {
      siteError("site '" + entry.id + "': config '" + config_path + "'" + where + " does not exist");
    }
    if (site_config.title.empty()) site_config.title = entry.title;
    site_config.drafts = options.drafts;

    std::vector<std::string> site_warnings;
    DocsPortalSite site;
    site.entry = entry;
    try {
      site.model = loadDocsSite(site_root, site_config, &site_warnings, site_files);
    } catch (const std::exception& failure) {
      rethrowForSite(entry.id, failure);
    }
    if (warnings != nullptr) {
      for (const auto& warning : site_warnings) warnings->push_back(entry.id + ": " + warning);
    }
    portal.sites.push_back(std::move(site));
  }
  return portal;
}

void buildDocsPortal(const DocsPortalModel& portal, const fs::path& out_path, const DocsBuildOptions& options,
                     DocsBuildReport* report) {
  DocsBuildReport local_report;
  DocsBuildReport& result = report != nullptr ? *report : local_report;
  result = DocsBuildReport{};
  if (portal.sites.empty()) siteError("the portal has no sites");
  for (const auto& site : portal.sites) {
    if (site.model.pages.empty()) siteError("site '" + site.entry.id + "': the site has no pages");
  }
  DocsOutput tree(out_path, options.clean);
  const std::string version = buildVersion();

  // The portal's own files (logo, stylesheet, what the intro references)
  // land at their root-relative path, which must stay out of every site's
  // directory.
  std::set<std::string> portal_assets;
  const auto siteOwning = [&portal](std::string_view path) -> const DocsPortalSite* {
    const auto first = path.substr(0, path.find('/'));
    for (const auto& site : portal.sites) {
      if (site.entry.id == first) return &site;
    }
    return nullptr;
  };
  const auto addPortalAsset = [&](const std::string& root_relative, const std::string& what) {
    if (const auto problem = unpublishable(portal.root, *portal.files, portal.config.publish, root_relative, kMaximumPagesFileBytes);
        !problem.empty()) {
      siteError(what + " '" + root_relative + "' " + problem);
    }
    if (const auto* owner = siteOwning(root_relative)) {
      siteError(what + " '" + root_relative + "' would be written inside site '" + owner->entry.id + "'s directory");
    }
    portal_assets.insert(root_relative);
    return root_relative;
  };
  PortalShell shell;
  shell.portal = &portal;
  shell.ui = docsUiTextFor(portal.config.lang.empty() ? std::string("en") : portal.config.lang);
  for (const auto& [key, text] : portal.config.ui) setDocsUiText(shell.ui, key, text);
  if (!portal.config.logo.empty()) shell.logo_output = addPortalAsset(portal.config.logo, "site.logo");
  if (!portal.config.favicon.empty()) shell.favicon_output = addPortalAsset(portal.config.favicon, "site.favicon");
  if (!portal.config.stylesheet.empty()) shell.stylesheet_output = addPortalAsset(portal.config.stylesheet, "site.stylesheet");
  if (!portal.config.script.empty()) shell.script_output = addPortalAsset(portal.config.script, "site.script");
  if (!portal.config.image.empty()) addPortalAsset(portal.config.image, "site.image");
  for (const auto& site : portal.sites) {
    if (!site.entry.icon.empty()) addPortalAsset(site.entry.icon, "site icon");
  }
  for (const auto& link : portal.config.selector.links) {
    if (!link.icon.empty()) addPortalAsset(link.icon, "site.selector link icon");
  }
  for (const auto& file : portal.files->publishedFiles(portal.config.publish)) {
    if (file != portal.config.home) addPortalAsset(file, "published file");
  }

  // Every site below its id, its findings prefixed with it.
  Build build(tree, options, result);
  build.publishedAt(portal.config.url);
  build.markdown_pages.insert("index.html");
  for (const auto& site : portal.sites) build.addMarkdownPages(site.model, site.entry.id + "/");
  std::vector<std::vector<std::string>> site_leads(portal.sites.size());
  for (std::size_t index = 0; index < portal.sites.size(); ++index) {
    const auto& site = portal.sites[index];
    shell.current = index;
    build.label = site.entry.id + ": ";
    build.addNotes(site.model);
    try {
      renderSite(site.model, build, site.entry.id + "/", &shell, &site_leads[index]);
    } catch (const std::exception& failure) {
      rethrowForSite(site.entry.id, failure);
    }
  }

  build.label.clear();

  // The welcome page, with the optional intro: a document like any page's.
  // Its links resolve within the work tree root (a file there is copied like
  // any page's asset) or to a page of one of the sites, as `<id>/<page>.html`.
  std::string intro;
  std::optional<std::string> plain_intro;  // without diagrams, when it has any
  Diagrams diagrams(build, "");
  if (!portal.config.home.empty()) {
    const std::string& source = portal.config.home;
    const std::string page_dir(directoryOf(source));
    const auto resolve = [&](std::string_view target, bool) -> Resolved {
      const auto broken = [](std::string reason) { return Resolved{{}, std::move(reason)}; };
      const auto normalized = normalizePath(target.starts_with('/') ? std::string(target.substr(1)) : joinPath(page_dir, target));
      if (!normalized) return broken("leaves the repository");
      if (const auto* owner = siteOwning(*normalized)) {
        const auto rest = normalized->size() > owner->entry.id.size() ? normalized->substr(owner->entry.id.size() + 1) : std::string();
        const std::string page = rest.empty() ? std::string("index.html") : rest;
        // A page of the site, in any of its languages.
        const auto holds = [&page](const DocsSiteModel& site, const std::string& prefix) {
          return std::any_of(site.pages.begin(), site.pages.end(),
                             [&](const DocsPage& candidate) { return prefix + candidate.output == page; });
        };
        bool found = holds(owner->model, "");
        for (const auto& translation : owner->model.translations) found = found || holds(translation, translation.lang + "/");
        if (found) return Resolved{relativeUrl("", owner->entry.id + "/" + page), {}};
        return broken("is not a page of site '" + owner->entry.id + "'");
      }
      if (normalized->empty() || target.ends_with('/')) return broken("is a directory");
      if (hasMarkdownExtension(*normalized)) return broken("is a Markdown file; link to a site's page as <id>/<page>.html");
      if (reservedOutput(*normalized)) return broken("has a name reserved for what ckdocs generates");
      if (auto problem = unpublishable(portal.root, *portal.files, portal.config.publish, *normalized, kMaximumPagesFileBytes);
          !problem.empty()) {
        build.read(portal.root / pathFromUtf8(*normalized));
        return broken(std::move(problem));
      }
      return Resolved{relativeUrl("", addPortalAsset(*normalized, "file")), {}};
    };
    Document document(build, diagrams,
                      {portal.root, *portal.files, portal.config.publish, shell.ui, false, source, "index.html", "", true}, resolve);
    intro = document.render(nullptr);
    if (portal.config.llms) plain_intro = document.renderPlain();
    document.finish();
    auto anchors = docsArticleAnchors(intro);
    anchors.insert("main-content");
    build.addAnchors("index.html", source, std::move(anchors));
  }
  if (portal.config.llms) {
    std::string clean = "<h1>" + escapeHtml(portal.config.title) + "</h1>";
    if (!portal.config.description.empty()) clean += "<p>" + escapeHtml(portal.config.description) + "</p>";
    clean += plain_intro.value_or(intro) + "<ul>";
    for (const auto& site : portal.sites) {
      clean += "<li><a href=\"" + escapeHtml(site.entry.id + "/" + site.model.pages[site.model.home].output) + "\">" +
               escapeHtml(site.entry.title) + "</a>";
      if (!site.entry.description.empty()) clean += "<p>" + escapeHtml(site.entry.description) + "</p>";
      clean += "</li>";
    }
    clean += "</ul>";
    build.writeMarkdown("index.html", portal.config.home.empty() ? "index.html" : portal.config.home, clean);
  }
  // The portal's title, description and intro, then a card per site.
  PortalPage welcome;
  welcome.title = portal.config.title;
  welcome.description = portal.config.description;
  welcome.article = "<h1>" + escapeHtml(portal.config.title) + "</h1>";
  if (!portal.config.description.empty()) {
    welcome.article += "<p class=\"portal-description\">" + escapeHtml(portal.config.description) + "</p>";
  }
  welcome.article += intro + "<ul class=\"site-cards\">";
  for (const auto& site : portal.sites) {
    welcome.article += "<li><a href=\"" + escapeHtml(relativeUrl("", site.entry.id + "/" + site.model.pages[site.model.home].output)) + "\">" +
                       escapeHtml(site.entry.title) + "</a>";
    if (!site.entry.description.empty()) welcome.article += "<p>" + escapeHtml(site.entry.description) + "</p>";
    welcome.article += "</li>";
  }
  welcome.article += "</ul>";
  tree.write("index.html", renderPortalPage(portal, shell, version, welcome));
  ++result.pages_written;
  if (!build.served_under.empty() && portal_assets.count(std::string(kDocsNotFoundPage)) == 0) {
    PortalPage missing;
    missing.title = shell.ui.not_found;
    missing.article = renderNotFound(shell.ui, relativeUrl(build.served_under, "index.html"), "");
    missing.from_dir = build.served_under;
    missing.not_found = true;
    tree.write(std::string(kDocsNotFoundPage), renderPortalPage(portal, shell, version, missing));
  }
  for (const auto& asset : portal_assets) {
    if (tree.written(asset)) siteError("'" + asset + "' would overwrite another output of the portal");
    build.read(portal.root / pathFromUtf8(asset));
    const auto content = readTreeFile(portal.root, asset, kMaximumPagesFileBytes);
    if (!content) siteError("cannot read '" + asset + "'");
    tree.write(asset, *content);
    ++result.assets_copied;
  }

  // Old root-level URLs of the site that used to be the whole build: of its
  // pages in every language, and of those that had moved within it before.
  for (const auto& site : portal.sites) {
    if (!site.entry.redirect_from_root) continue;
    const auto redirect = [&](const DocsSiteModel& model, const std::string& output, const std::string& target,
                              const std::string& fragment, const std::string& title, bool page) {
      const auto fail = [&](const std::string& reason) {
        siteError("site '" + site.entry.id + "': redirect_from_root would write '" + output + "', " + reason +
                  "; rename the page or drop redirect_from_root");
      };
      if (const auto* owner = siteOwning(output)) fail("inside site '" + owner->entry.id + "'s directory");
      if (standsUnderOtherName(build, output, "site '" + site.entry.id + "': redirect_from_root")) return;
      if (tree.written(output)) fail("which another output of the portal already uses");
      if (portal.config.llms && tree.written(output + ".md")) fail("which another Markdown output of the portal already uses");
      writeRedirect(build, output, page ? relativeUrl(directoryOf(output), target) : target, fragment, title, page, target,
                    portal.config.llms, model);
    };
    const auto redirectAll = [&](const DocsSiteModel& model, const std::string& prefix) {
      const std::string place = site.entry.id + "/" + prefix;
      for (const auto& page : model.pages) {
        // The portal's welcome page, and its page for what is missing, stand
        // there now.
        if (page.not_found || (prefix.empty() && page.output == "index.html")) continue;
        redirect(model, prefix + page.output, place + page.output, "", page.title, true);
      }
      for (const auto& moved : model.redirects) {
        if (moved.page) redirect(model, prefix + moved.output, place + model.pages[*moved.page].output, moved.fragment, model.pages[*moved.page].title, true);
        else redirect(model, prefix + moved.output, moved.url, "", moved.url, false);
      }
    };
    redirectAll(site.model, "");
    for (const auto& translation : site.model.translations) redirectAll(translation, translation.lang + "/");
  }
  std::vector<ListingSection> sections;
  sections.push_back({"Overview", {{portal.config.title, "index.html", portal.config.description, ""}}});
  for (std::size_t index = 0; index < portal.sites.size(); ++index) {
    const auto& site = portal.sites[index];
    // Each site's pages outside its nav join one "Optional" section below.
    for (auto& section : siteListing(site.model, site.entry.id + "/", site.entry.title + ": ", false, site_leads[index])) {
      sections.push_back(std::move(section));
    }
  }
  ListingSection optional{"Optional", {}};
  for (std::size_t site_index = 0; site_index < portal.sites.size(); ++site_index) {
    const auto& site = portal.sites[site_index];
    for (const auto index : site.model.unlisted) {
      const DocsPage& page = site.model.pages[index];
      if (page.unlisted) continue;
      const auto& leads = site_leads[site_index];
      const std::string summary = !page.description.empty() ? page.description : index < leads.size() ? leads[index] : "";
      optional.pages.push_back({site.entry.title + ": " + page.title, site.entry.id + "/" + page.output, summary, changedOn(page)});
    }
  }
  if (!optional.pages.empty()) sections.push_back(std::move(optional));
  std::vector<ListingPage> translated;
  for (const auto& site : portal.sites) {
    for (auto& page : translatedListing(site.model, site.entry.id + "/")) translated.push_back(std::move(page));
  }
  writeListings(tree, portal.config.title, portal.config.description, portal.config.url, sections, portal.config.llms, translated);
  finish(build);
}

}  // namespace ckgit
