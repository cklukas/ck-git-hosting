---
description: "Every ckdocs.yml setting: site details, branding and language, page tree and navigation, search, llms.txt, outline levels, code, interface text, translations and portals."
---
# Configuration

## `ckdocs.yml` reference

`ckdocs.yml` is optional. Without it, ckdocs uses the defaults below and
[derives navigation from your files](pages.md). When the file is present,
`version` and `site.title` are required. Unknown top-level, `site.`, and
`front_matter.` keys are build errors. A `sites:` list builds several sites
at once instead — see [Several sites in one build](portals.md). The command
line can override two settings for one run: `--source` (the page tree) and
`--site-url` (`site.url`); see [Command line](cli.md).

| Key | Type | Default | Notes |
|---|---|---|---|
| `version` | integer | — (required) | Must be `1`. |
| `site.title` | string, ≤ 128 bytes | — (required once the file exists) | The site's name: header brand text, `<title>` suffix, and the default for `site.brand`. |
| `site.brand` | string, ≤ 128 bytes | `site.title` | Header wordmark, when it should differ from the title. |
| `site.logo` | path | none | An image shown before the brand; copied into the site. |
| `site.favicon` | path | none | A browser tab icon (PNG, SVG, or ICO), copied into the site and linked from every page, including the generated site index. It can reuse `site.logo`; shared assets are copied once. Paths are repository-root-relative. |
| `site.description` | string, ≤ 1024 bytes | none | The home page's `<meta name="description">`. |
| `site.footer` | string, ≤ 1024 bytes | none | Footer text, alongside "Built with ckdocs `<version>`". |
| `site.links` | list of `{title, url, icon?}` | none | Up to 8 header links; `url` must be `http://`, `https://`, or `mailto:`. Optional `icon: github` displays a circular GitHub icon link; `title` supplies its accessible name and tooltip. Omit `icon` for a text link. |
| `site.selector.icon_size` | integer, 12–48 | `20` | Size in CSS pixels for icons in the site selector. |
| `site.selector.links` | list of `{title, url, icon?}` | none | External destinations in the left-side site selector; up to 8, with absolute `http://` or `https://` URLs and optional icons. In a portal these follow the generated sites; in a standalone site they are the selector's entries. See [Portals](portals.md#the-header-of-a-sites-pages). |
| `site.stylesheet` | path | none | An extra stylesheet, copied as-is and linked after the built-in one. |
| `site.script` | path | none | An extra `.js` (linked with `defer`) or `.mjs` (`type="module"`) script, copied as-is from the repository and loaded on every page. |
| `site.image` | path | none | The picture a link preview shows for every page of the site, copied into it. Used with `site.url`; see [Search engines and link previews](publishing.md#search-engines-and-link-previews). |
| `site.edit_url` | `http://` or `https://` URL with `{path}` | none | Adds "Edit this page" below every page; `{path}` is the page's path in the repository. See [The source of a page](publishing.md#the-source-of-a-page). |
| `site.last_changed` | `true`/`false` | `false` | Shows below every page the day its file last changed, as Git's history has it. See [The source of a page](publishing.md#the-source-of-a-page). |
| `site.lang` | language tag | `en` | The pages' language: `<html lang>`, the [interface text](#interface-text), and right-to-left layout for Arabic, Hebrew, Persian and Urdu. |
| `site.url` | absolute `http://` or `https://` URL | none | Where the site is published, such as `https://example.github.io/project/`; a missing trailing `/` is added. With it, the build also writes `sitemap.xml` and [`404.html`](publishing.md#the-page-for-a-missing-address), gives every page a [canonical link and preview tags](publishing.md#search-engines-and-link-previews), and makes `llms.txt` links absolute. See [sitemap.xml](search.md#sitemapxml). |
| `source` | path | `docs/` if it exists, else the repository root | The page tree, relative to the repository root. |
| `home` | path to a Markdown page | see [page discovery](pages.md#how-pages-are-found-named-and-ordered) | Overrides which page becomes the site's `index.html`. |
| `exclude` | list of [patterns](#patterns) | none | Files that are not pages; a link to one is reported. Matched against both the repository-relative and the source-relative form of every candidate, so `docs/drafts` and, with `source: docs`, plain `drafts` both work. Up to 64 entries. |
| `publish` | list of [patterns](#patterns) | none | Files a page may show or link to although Git does not track them, or although they are hidden: generated images, `.well-known/security.txt`. See [What may be published](security.md#what-may-be-published). Relative to the repository root; up to 64 entries. |
| `nav` | list of entries (below) | derived from pages | Names the tabs and groups explicitly. Nesting is bounded to 4 levels; every path named must be a page the site would otherwise build. |
| `redirects` | list of `{from, to}` | none | Old addresses that lead to where the content is now; see [Moved pages](pages.md#moved-pages). Up to 4,096 entries. |
| `search` | `true`/`false` | `false` | Adds client-side search — see [Search](search.md#search). |
| `llms` | `true`/`false` | `true` | Generates llms.txt and Markdown page versions, adds v2 discovery links and a footer Markdown link. Set `false` to disable all four together. In a portal this setting belongs to the portal and overrides each child site. See [llms.txt and Markdown versions](search.md#llmstxt-and-markdown-versions). |
| `toc.min_level`, `toc.max_level` | 1–6 | 2, 3 | The heading levels "On this page" lists; a page's [front matter](front-matter.md#front-matter) may choose others. |
| `markdown.line_numbers` | `true`/`false` | `false` | Numbers the lines of every code block; a block's `:no-line-numbers` opts out. See [Code blocks](code.md). |
| `ui` | mapping | none | Interface text overrides for `site.lang`; see [Interface text](#interface-text). |
| `i18n` | mapping | none | Translations of the site, each built under its own language directory; see [Translations](translations.md). |
| `front_matter.foreign_keys` | list of keys | none | Front matter keys another tool reads, accepted silently and carried as `front-matter:<key>` meta tags — see [Front matter](front-matter.md#front-matter). Up to 32 entries, each 1–64 ASCII letters, digits, `.`, `_`, or `-`, listed once, and none of the keys ckdocs reads itself (see [Page metadata](front-matter.md#front-matter)); `front_matter:` takes no other key. |
| `sites` | list | none | Makes the file a portal of several sites; see [Several sites in one build](portals.md). |

A `nav:` entry is one of:

```yaml
nav:
  - docs/quick-start.md              # a bare page path: a one-page tab, titled by the page
  - page: README.md                  # the same, spelled out
    title: Home                      # ... with an explicit tab title
  - title: Operations                # a group: a tab or, nested, a sub-group
    pages:
      - docs/operations/01-a.md
      - docs/operations/02-b.md
      - title: Continuous delivery   # a nested group
        pages:
          - docs/operations/04-ci-cd.md
  - page: docs/reference/index.md    # a group with a page of its own
    title: Reference                 # optional here: the page names the group
    pages:
      - docs/reference/cli.md
  - title: Forum                     # a link out of the site
    url: https://forum.example.org/
```

In a menu, the name of a group with a page of its own opens that page, and the
arrow beside the name opens the group's list. Do not list the page again under
`pages`. In automatic navigation, a directory's `index.md` or `README.md` is
its group's page.

An entry with a `url` (`http://`, `https://` or `mailto:`) and a `title` may
stand anywhere a page may, also inside a group. It is shown in the tabs, the
sidebar and the site index, and nowhere else: it is not a page of the site, so
search, the pager and the sitemap pass over it.

Every path is repository-root-relative and must name an existing page.
Nesting depth counts a tab as level 1: a group may nest to level 3, so its
pages can sit at level 4. The same limit applies to automatic navigation.

## Patterns

`exclude` and `publish` take patterns in the form `.gitignore` made familiar:

| Pattern | Matches |
|---|---|
| `docs/drafts`, `docs/drafts/` | that file, or that directory and everything below it |
| `docs/draft-*` | names beginning with `draft-` in `docs/`, and what lies below them |
| `*.draft.md`, `**/internal` | the name at any depth: a pattern that begins with a wildcard and has no `/`, or `**/` |
| `docs/**/old` | `old` in `docs/` or in any directory below it |
| `page-?.md`, `part-[a-c].md` | one character; one of a range, or with `[!...]` one outside it |

`*`, `?` and `[...]` stay within one name; `**` stands for any number of whole
directories. A pattern without a wildcard is a path from the root, not a name
to look for everywhere. A pattern that could never match, or not mean what it
seems to, is a configuration error that says why: one that begins with `/`,
`./` or `!`, contains `..`, `\` or `{a,b}`, or matches everything.

In `publish`, a wildcard matches a hidden name only where the pattern spells
out its dot (`.well-known/*`), and a pattern that begins with a wildcard finds
tracked files only: name the directory of generated files, `build/images`.

## Interface text

The words ckdocs writes around the content — "On this page", "Previous",
"Next", the search box, "Site index", the footer, the titles of alerts and
containers, the copy button — follow `site.lang`. They are built in for
English, Arabic, Chinese (simplified and traditional), Czech, Danish, Dutch,
Finnish, French, German, Hebrew, Italian, Japanese, Korean, Norwegian, Polish,
Portuguese, Russian, Spanish, Swedish, Turkish and Ukrainian; a regional tag
such as `de-CH` uses its language's text, and any other language starts from
English. `ui:` replaces single texts:

```yaml
site:
  title: Handbuch
  lang: de
ui:
  site_index: Inhaltsverzeichnis
  built_with: Gebaut mit {generator}
```

| Keys | Where |
|---|---|
| `skip_to_content`, `menu`, `home`, `sections`, `pages`, `breadcrumb`, `links` | The skip link, the small-screen menu button, the derived navigation's first tab, and the accessible names of the navigation regions. |
| `on_this_page`, `previous`, `next`, `previous_next` | The outline's heading and the pager. |
| `search`, `search_label`, `site_index`, `other_pages` | The search box, the site index and its section of pages outside the navigation. |
| `built_with` | The footer; `{generator}` is "ckdocs" and its version. |
| `tags`, `tagged`, `page_count`, `page_count_one` | Tag lists and pages; `{tag}` and `{count}` are filled in. |
| `copy_code`, `copied` | The copy button and its confirmation. |
| `note`, `tip`, `important`, `warning`, `caution`, `info`, `danger`, `details`, `footnotes`, `back_to_reference` | Default titles of alerts and containers, the footnotes' accessible name and their back links. |
| `edit_page`, `last_changed` | The lines below a page: the link to its source, and when that last changed (`{date}`). |
| `not_found`, `not_found_text` | The title and text of the page for a missing address. |
| `languages`, `not_translated`, `sites`, `documentation_sites`, `moved` | The language menu, a translation's fallback notice (`{language}`, `{default}`), a portal's site selector, and its redirect pages. |
| `overview`, `features` | The label of a category's own page in its menu, and the accessible name of a landing page's feature cards. |
| `search_open`, `search_close` | The search button's accessible names. |
| `search_no_results`, `search_some_words`, `search_more`, `search_unavailable` | What the search says when no page matches, when none has every word, on the button for further results, and when its index cannot be loaded. |
| `theme`, `theme_system`, `theme_light`, `theme_dark` | The colour theme picker and its three choices. |
| `diagram_open`, `diagram_expand`, `diagram_close` | A diagram's buttons: open its SVG, show it full size, close that view. |
| `markdown_version`, `llms_index` | The titles of the footer's links to the page's Markdown version and, on the site index, to `llms.txt`. |

A key ckdocs does not know, or an empty text, is a configuration error.
