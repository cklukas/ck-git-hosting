---
description: How readers and machines find their way through a ckdocs site — search, the site index, sitemap.xml, llms.txt, and the Markdown version of every page.
---
# Search and AI tools

## Search

Without `search: true`, the [generated site index](pages.md#how-pages-are-found-named-and-ordered)
is the answer to "how do I find something" — every page and heading, one
plain list, no script needed. `search: true` adds a round search button to
the header and an index of every word of every page.

The button, or Cmd/Ctrl+K, opens a panel below the header with the input and,
as you type, the results. The arrow keys choose one, Enter opens it (the first
one if none is chosen), Escape closes the panel and returns the focus to the
button. The first twenty pages are listed; **More results**, or the down key at
the end of the list, brings the next twenty. A screen reader hears the number of
pages found and each chosen result.

### What it finds

- **Every word**, wherever on a page it stands: in the text, code, tables,
  image descriptions, footnotes, and what [snippets and
  includes](markdown.md) bring in; also a page's title,
  [description](front-matter.md#page-descriptions),
  [tags](front-matter.md#tags), keywords and author.
- **Pages with all words of the query**, not necessarily in one section. If no
  page has them all, those with the most of them, and the panel says so.
- **Beginnings of words**: `config` finds "configuration".
- **Small typing errors**, when nothing matches as written: one wrong, missing,
  additional or swapped letter in a word of four letters or more, two from
  eight letters on. Letters inside a word are then found as well.
- **Names in code**, whole or in part: `readTreeFile` is found by its full
  name in any letter case, and by `tree`, `file` or `tree file`;
  `max_item_count` by `item`; `sha256` by `sha`; `C++` and `C#` by themselves.
- **Letters with accents**, with or without them: `ubersicht`, `uebersicht` and
  `Übersicht` are one word, as are `strasse` and `Straße`.
- **Chinese, Japanese, Thai** and other languages that put no spaces between
  words, by any part of a sentence.

Results are ordered by where the words stand (title first, then headings and
tags, the description, the text), how often, how rare they are in the site, and
whether they stand next to each other as in the query. A page appears once with
its best place, and up to two more below it; each leads straight to its heading
and shows the text around the words, which are marked.

A page whose front matter says `search: false` (or `unlisted: true`) is left
out. Each [translation](translations.md) and each site of a
[portal](portals.md) has an index of its own.

### How it works

The build writes the index to `_ckdocs-search/`, in parts of about 32 KiB: a
table of contents, the words in alphabetical order with the places they stand,
and the text of the pages. Nothing of it is loaded before the search is opened;
a query then loads the table of contents, the part or two its words are in, and
the text of the pages it shows. The index of this manual, for example, takes
about 170 KiB for its 41 pages, and a first search loads about 140 KiB of it,
most of that the text of the pages it shows (half of it, if the web server
compresses). There is no limit on the size of
the site: more pages make more parts, not larger ones.

The script that reads it is part of each page, never fetched from anywhere
else. It works on any web server, under any address, and also for a page opened
from the disk (`file://`), where the parts are loaded as scripts because
browsers refuse to read them as data. A site served with a content security
policy needs `script-src 'unsafe-inline'` for the scripts in its pages, and
`connect-src 'self'` for the index.

Without scripting, the page shows a link to the site index in place of the
button.

## The site index

Every build writes `site-index.html`, linked from every page's footer: every
tab, page and second- and third-level heading as plain nested lists, with
each page's [description](front-matter.md#page-descriptions) as a short line
under its link, and the pages outside the navigation under their own heading.
It needs no script, so it is the way to find something with scripting
switched off.

## sitemap.xml

With [`site.url`](configuration.md#ckdocsyml-reference) set, the build also
writes `sitemap.xml`: every page's absolute URL in navigation order, with the
day a page last changed as its `<lastmod>` (from Git with
[`site.last_changed`](publishing.md#the-source-of-a-page), else its front matter
`date`), and every
[translated](translations.md) page (fallbacks are not listed, nor are
[`unlisted`](front-matter.md#front-matter) pages). A sitemap needs
absolute URLs, so without `site.url` there is none; `--site-url` sets it for
one build. A portal writes one covering every site.

## llms.txt and Markdown versions

By default, every build writes `llms.txt` at the output root: a plain-text index of the
site for AI tools, in the [llms.txt](https://llmstxt.org/) format. It holds
the site title, `site.description` as a quote, one section per tab with each
page as a Markdown link and its front matter
[`description`](front-matter.md#page-descriptions), and the pages outside
the navigation under an `Optional` section. A page without a description
gets the first sentence of its text instead (at most 200 bytes), so no
entry is a bare link. Explicit descriptions are better, because they also
appear in the site index and in search results.

```text
# ck-git-hosting

> Private Git hosting, continuous integration, and documentation for your server.

## Guides

- [Set up the client](https://cklukas.github.io/ck-git-hosting/hosting/guides/client-setup.html.md): Install ckgit on a device and pair it with your server.
```

With the default `llms: true`, each HTML content page has a clean Markdown
version at the same URL with `.md` appended: `guide.html.md`, or
`index.html.md` for a directory home. The generated site index, portal welcome
page, and legacy redirect pages have Markdown versions too. Markdown contains
the article (including landing-page content and bylines), with working links
to published Markdown pages and copied assets. Code blocks and Mermaid source
remain fenced code. Front matter and the navigation, search, theme controls,
and other site chrome are omitted.

Every HTML page includes relative discovery links, following the
[llms.txt v2 proposal](https://llmstxt.org/changes.html):

```html
<link rel="describedby" href="../llms.txt" type="text/plain">
<link rel="alternate" type="text/markdown" href="guide.html.md">
```

A subtle **Markdown** footer link opens the current page's unrendered text.
The generated **Site index** page also has an **llms.txt** link beside it,
pointing to the covering documentation index (the root index in a portal or
a translation).
The built-in server and ck-git Pages serve `.md` as UTF-8 plain text, so the
browser can display it directly. Other hosts choose their own response MIME
type. The `alternate` link identifies the content as Markdown for agents.
No server-specific HTTP `Link` headers are required: discovery works from
the static HTML files, under any URL prefix. A portal uses one covering
`llms.txt` at its root; child pages link back to that file.

To disable the whole feature:

```yaml
version: 1
site:
  title: My docs
llms: false
```

This removes generated `llms.txt` and `*.html.md` files, the discovery links,
and both footer links. Rebuild with `--clean` to replace an earlier output.
The setting is independent of search and the sitemap. For portals, only the
portal's `llms` setting controls output; child settings do not override it.

When the same source is published to more than one host, override `site.url`
for that build instead of changing its configuration:

```sh
ckdocs build --site-url http://main-host:8421/my-project/ --strict
```

The override applies to single sites and portals, and is also available for
`check` and `serve`. It uses the same URL validation as `site.url`; relative
HTML discovery and footer links remain portable between hosts.

Without `site.url`, `llms.txt` links stay relative to the site root. They
target the Markdown page versions, while the sitemap targets the HTML pages.
A portal writes one `llms.txt` at its root, covering every site. A linked file
that would be copied to one of the generated names (`llms.txt`,
`sitemap.xml`, `site-index.html`, anything in a directory whose name begins
with `_ckdocs-`, or a page's `.md` version) is reported as a broken link instead.
