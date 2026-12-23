---
description: Publish a ckdocs site on ck-git Pages and GitHub Pages from the same source.
---
# Publish a documentation site

## Publishing on ck-git Pages and GitHub Pages

This repository publishes its documentation to both ck-git Pages and GitHub
Pages using the same source and configuration.

| | ck-git Pages (the LAN) | GitHub Pages |
|---|---|---|
| Where the build runs | this project's own sandboxed CI, on push | a GitHub Actions workflow, on push to `master` |
| How `ckdocs` gets there | compiled by that CI run's own `make … all` | compiled by that workflow's own `make … all` — no dependency on a released package |
| What publishes it | a top-level `pages: { path: public }` in `.ckgit/ci.yml`, read by [`ck-pagesd`](../operations/pages-hosting.md#pages) | `actions/upload-pages-artifact` + `actions/deploy-pages` in `.github/workflows/pages.yml` |
| Reached at | `http://<server>:<pages_http_port>/ck-git-hosting/`, and the dashboard's **Docs** button | `https://cklukas.github.io/ck-git-hosting/` |

Both publish only a successful build of the repository's own default
branch — a tag build never touches either (see [Pages](../operations/pages-hosting.md#pages)
for the LAN side's exact rule; `ckgit default-branch BRANCH` changes which
branch that is on the LAN side). This repository's own `.ckgit/ci.yml` and
`.github/workflows/pages.yml` are the worked example: the docs build runs
[`scripts/docs-web-screenshots.sh`](../../scripts/docs-web-screenshots.sh), then
`ckdocs build --strict`. A failed screenshot capture or broken documentation
link stops publication. The [`docs_site.sh`](../../tests/integration/docs_site.sh)
integration test checks the documentation links against this `ckdocs.yml` on
every push.

## Any other host, or a branch of its own

The site is a directory of plain files: copy it to any web server. For a host
that publishes a branch (`gh-pages`), check that branch out beside the project
and build into it; ckdocs replaces its own files and keeps the branch's `.git`,
`CNAME` and `.nojekyll`. See [The output
directory](cli.md#the-output-directory).

## Search engines and link previews

Tell ckdocs where the site is published, with
[`site.url`](configuration.md#ckdocsyml-reference) or for one build with
`--site-url`, and every page says so:

- a **canonical link** gives the page's one address, the same one as in
  [`sitemap.xml`](search.md#sitemapxml), so that a copy of the site, or
  `/docs/` next to `/docs/index.html`, does not compete with it. A page shown
  in place of a missing translation names the original;
- **preview tags** (Open Graph, which chat programs and social networks read)
  give the page's title, its [description](front-matter.md#page-descriptions),
  the site's name, and the picture `site.image` names, if there is one. A
  picture of 1200 by 630 pixels suits all of them.

Without `site.url` both are left out, because they need absolute addresses.

## The page for a missing address

With `site.url` set, the build writes `404.html`: "Page not found", with the
site's tabs, its search and links to the home page and the site index. GitHub
Pages, ck-git Pages and most other hosts show that file for an address that
does not exist; elsewhere, name it in the web server's configuration
(`error_page 404 /docs/404.html;` for nginx).

Such a page is shown under any address, however deep, so its links cannot be
relative. They begin with the path of `site.url`, which therefore has to be
right. `ckdocs serve` shows the page as well.

To write it yourself, put a `404.md` into the top level of the page tree. It is
a page like any other, but no menu, search or index lists it. A
[portal](portals.md) has one page for all of its sites.

## The source of a page

```yaml
site:
  title: My project
  edit_url: https://github.com/me/project/edit/main/{path}
  last_changed: true
```

`edit_url` puts a link "Edit this page" below every page. `{path}` stands for
the page's path in the repository; the rest is up to the host, for example
`https://gitlab.com/me/project/-/edit/main/{path}`.

`last_changed` adds the day the page's file last changed, by the author's date
of the last commit that touched it, not counting merges; the
[sitemap](search.md#sitemapxml) then has the same date. Every build of a
commit shows the same dates.

The dates need the repository's history. CI systems often fetch only the
newest commit, and that says nothing about older files. Fetch everything, with
GitHub Actions in the checkout step:

```yaml
- uses: actions/checkout@v4
  with:
    fetch-depth: 0
```

and with ck-git CI in `.ckgit/ci.yml`
([Checkout and history](../operations/06-ci-yml-reference.md#checkout-and-history)):

```yaml
checkout:
  depth: 0
```

Where the history does not reach back to a page's last change, the page shows
no date rather than a wrong one, and the build prints a note. That is not a
warning: `--strict` does not fail for it, because the same documentation is
fine in a full clone.

## Several sites from several branches

A [portal configuration](portals.md) can
render a site from another branch with `ref:`. The build then needs that
branch's tree. In a full clone with the branch fetched, ckdocs extracts it
by itself; a CI checkout usually has neither, so give it the branch one of
these two ways.

**GitHub Actions.** `actions/checkout` fetches only the built commit by
default. Fetch the other branch as a remote-tracking branch before the
build; ckdocs resolves `origin/<ref>` when `<ref>` is not a local branch:

```yaml
steps:
  - uses: actions/checkout@v4
  - name: Fetch the branch the portal also renders
    run: git fetch --depth=1 origin main:refs/remotes/origin/main
  - name: Build the documentation
    run: ckdocs build --out public --strict
```

**ck-git CI.** The CI checkout holds the commit under build and no other
branch, so ckdocs cannot extract a ref there. Instead, list the project
itself as a [sister](../operations/06-ci-yml-reference.md) with the branch
as its `ref`. Its tree is placed at `../<name>` and exported as
`CKGIT_SISTER_<NAME>`; pass that directory to ckdocs with `--ref-tree`:

```yaml
version: 1
sisters:
  - name: paglets
    ref: main
pages:
  path: public
jobs:
  - name: docs
    steps:
      - run: ckdocs build --ref-tree main="$CKGIT_SISTER_PAGLETS" --out public --strict
```

A project may list itself as a sister only with an explicit `ref`, so the
sister is always a pinned branch, tag, or commit rather than a second copy
of the checkout.
