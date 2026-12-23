---
description: How ckdocs finds pages, names and orders them, and builds the tabs, sidebar, and site index.
---
# Pages and navigation

## How pages are found, named, and ordered

- **Which files.** Every `.md`/`.markdown` file under the *source tree* —
  `source:` in `ckdocs.yml`, else `docs/` when it exists, else the
  repository root. Inside a Git work tree, only files Git actually tracks
  are considered, exactly like `git ls-files`: a gitignored directory (this
  repository's own `docs/planning/`, for instance) is never read,
  even though it exists on disk, so nothing you deliberately excluded from
  the repository leaks into a published site by accident. Outside a work
  tree (a release tarball, a CI sandbox's checkout), a plain directory walk
  is used instead, skipping dotfiles, dot-directories, symlinks, and any site
  ckdocs wrote (a directory with a `.ckdocs` marker).
  [`exclude:` patterns](configuration.md) remove further candidates before anything
  else happens.
- **Partials and drafts.** A file or directory whose name starts with `_`
  (`_parts/intro.md`) holds pieces other pages
  [include](markdown.md#including-files); it is never a page of its own. A
  page whose front matter says `draft: true` is left out of the site unless
  the build is given `--drafts`, and a link to it is reported.
- **Files that cannot be pages.** A Markdown file over the 512 KiB page
  limit, one that cannot be read, or one that is not valid UTF-8 is left out
  of the site with a warning, and the build goes on; a `nav:` entry naming
  it is dropped, and a link to it is reported with the reason. Split such a
  file or list it under `exclude:`. Only the home page must be usable: a
  home page that is not stops the build.
- **The home page.** `home:` in the config; else the source tree's own
  `README.md`/`index.md`; else the repository root's `README.md`; else the
  first page in path order. The home page always becomes the site's root
  `index.html`; two pages that would land on the same output path (most
  often two candidate home pages) is a build error naming both.
- **Output paths.** Every other page keeps its path relative to the source
  tree with `.md`/`.markdown` replaced by `.html`; a directory's own
  `README.md`/`index.md` becomes that directory's `index.html`. So
  `docs/operations/01-installation.md` is served as
  `operations/01-installation.html`. A page's front matter
  [`slug`](front-matter.md#front-matter) gives it another address; the
  generated tag pages take `tags/` once any page has a tag, and each
  [translation](translations.md) its language's directory.
- **Titles.** Front matter `title:` (shown above the text if the page has no
  `#` heading of its own); else the page's first `#` heading,
  rendered to plain text (a link keeps its label, an image its alternative
  text, code its content — never text found inside a fenced code block);
  else the filename with a leading run of digits and the `-`/`_` right
  after it removed, remaining `-`/`_` turned into spaces, and only the
  first letter capitalized (`01-getting-started.md` → "Getting started";
  `ci-yml-reference.md` → "Ci yml reference" — write `title:` when a
  filename does not capitalize the way you want). A directory that has no
  explicit `nav:` title takes its own `README.md`/`index.md`'s title the
  same way, else its own directory name.
- **Order.** Front matter `nav_order` (an integer, ascending; a directory's
  own is its `README.md`/`index.md`'s), then filename — so this
  repository's `01-`, `02-`, … prefixes order themselves with no
  configuration. `nav_exclude: true` keeps a page out of the sidebar and
  tabs while still building it and listing it on the site index (a
  changelog you link to directly is the usual case).
- **Navigation**, when `ckdocs.yml` has no `nav:`: a **Home** tab, then one
  tab per first-level directory of the source (titled as above) or
  top-level page (a one-page tab), each in the order just described;
  subdirectories become nested groups the same way, up to 4 levels deep
  overall (a tab, then up to two levels of group, then pages) — a
  directory that would sit deeper is folded flat into its parent instead of
  being silently dropped. An explicit [`nav:`](configuration.md) names tabs and groups
  directly; every page it does not mention is still built and reachable
  from the generated site index, so nothing tracked ever silently
  disappears.
- **Menus of large sites.** Up to 256 entries, every page's menus hold the
  whole navigation. In a larger site they hold what leads on from the page:
  the header's menus list what stands directly in each tab, a group as a link
  to its first page (if that is still more than 256 entries, the tabs are links
  without menus); the sidebar shows the tab's pages, and in a tab of more than
  256 entries only the groups the page is in are unfolded. Of a single list
  longer than that, the part around the page is shown, with a link to the site
  index for the rest. Every page stays reachable without scripting, and the
  size of the site grows with its pages, not with their square.
- **Markdown versions.** By default, every HTML page also has a clean `.html.md` version. Use the **Markdown** footer link to read its unrendered text. The [llms publishing setting](search.md#llmstxt-and-markdown-versions) controls these versions and discovery links together.
- **Outline and heading anchors.** On wide desktop viewports (`1180px` and wider), a page's "On this page" outline docks into a sticky third column beside the article and highlights the active section as you scroll; hovering a section heading reveals a `#` permalink anchor.
- **The site index.** `site-index.html` lists every tab, page, and second-
  and third-level heading as plain nested lists, with each page's
  [`description`](front-matter.md#page-descriptions) as a short line under
  its link.

## Moved pages

A page that gets a new file name, directory or [`slug`](front-matter.md#front-matter)
leaves its old address behind, in bookmarks and in other people's links. Name
the old address in the page, and ckdocs writes a small page there that leads
on:

```yaml
---
redirect_from:
  - setup.md               # the file it was, beside this one
  - /guide/first-steps.html  # or the address, from the site root
  - /start/                # or a directory's index page
---
```

For a page that no longer exists, or for a part of one, say where its readers
should go in `ckdocs.yml`:

```yaml
redirects:
  - from: guide/linux.html
    to: docs/install.md#linux
  - from: chat.html
    to: https://chat.example.org/
```

`to` is a page's path in the repository, as in `nav`, with an optional heading,
or a URL. `from` is an address of the site: `guide/linux.md` and `guide/linux`
mean `guide/linux.html`.

The page written there leads on at once, keeps the heading an old link named
(`old.html#part` leads to `new.html#part`), and shows a link for a browser that
does not follow. It works on any web server and from the disk, and it asks
search engines to use the new address. With [translations](translations.md),
an entry in `ckdocs.yml` holds for every language.

An old address that a page of the site has now, or that is named twice, stops
the build if `ckdocs.yml` names it; in a page's front matter it is ignored with
a warning. One that differs from a page's address in upper and lower case only
(`Setup.html` after the file became `setup.md`) can be written on Linux. On
macOS and Windows both names are the same file, so the page stays there and the
build's output has a note. A `#heading` that does not exist is reported like that of any link.
