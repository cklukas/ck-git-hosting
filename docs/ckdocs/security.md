---
description: What ckdocs guarantees when it builds content others control — it reads only the repository's own files, publishes only those Git tracks, never follows a symbolic link, deletes only what it wrote, and is bounded everywhere.
---
# Security

ckdocs is built to be run on content you do not fully trust: a cloned
repository, a pull request, a CI job anyone with push access can change.
Building a site never reads anything outside the repository, and never runs
anything from it.

## Only the repository's own files

Everything a site takes from disk is a regular file inside the repository:
its pages, includes and `<<<` snippets, the configs, logos, favicons,
stylesheets, and every file a page links to or shows. ckdocs enforces this
for every file it reads, not just for some features:

- **`..` stops at the repository root.** `<!--@include: ../../../etc/passwd-->`
  is refused as leaving the repository.
- **A leading `/` means the repository root**, not the file system's:
  `<!--@include: /etc/passwd-->` names `<repository>/etc/passwd`, which does
  not exist.
- **Symbolic links are never followed**, whether the link is the file itself
  or a directory on the way to it. A link committed as `docs/system -> /etc`
  does not make `<!--@include: system/passwd-->`, `<<< system/hosts` or
  `![](system/passwd)` work. Every directory on the path and the file itself
  are opened without following links, so nothing can swap a part of the path
  between the check and the read.
- **Hidden files and directories** (a name starting with `.`) are never
  pages, includes or snippets.
- **Page discovery** walks the tree without entering linked directories, and
  in a Git work tree takes only files Git tracks. The work tree is found the
  way Git finds it: `--root` may be a directory inside it, a linked work tree
  or a submodule.

A path that cannot be read this way is reported as a broken reference, with
the page and line, and `ckdocs check` fails on it. The directive or link
stays visible as text; nothing from behind it reaches the site.

The one path that may go through a link is the root itself: the directory
`--root` names, or the current directory. You chose that one.

## What may be published

A page can show or link to any file of the repository, and what it names is
copied into the site. One rule decides whether a file may go there, for links,
images, the logo, favicon, stylesheet and icons alike:

| File | Published |
|---|---|
| tracked by Git (its submodules' files too) | yes |
| not tracked by Git, ignored or merely not added yet | no |
| hidden: its name or a directory's begins with `.`, such as `.env` | no |
| inside `.git` | never |
| part of a site ckdocs wrote | never |
| Markdown that is no page of the site: under `exclude`, a draft, outside `source` | no |

A file that is refused is reported with the page and line, and `ckdocs check`
fails: an image you forgot to `git add` is found before CI finds it, and a
link to `.env` does not put your passwords online. To publish a file the rule
refuses, name it under [`publish`](configuration.md#patterns) in `ckdocs.yml`:

```yaml
publish:
  - .well-known/security.txt
  - build/screenshots
```

Outside a Git work tree (a release archive, a CI checkout without `.git`)
nothing says which files belong to the project, so every file does that is not
hidden. A directory the surrounding repository ignores as a whole, such as
generated documentation in a build folder, is treated the same way.

## Only its own output is replaced

A build writes into a private directory beside `--out` and puts the finished
site in place at the end, so a failed or stopped build leaves the old site as
it was. The site's marker, `.ckdocs`, records every file of the build, and
`--clean` removes exactly those. Whatever else is in the directory stays and is
named in the build's output: the `.git` of a `gh-pages` checkout, `CNAME`,
`.nojekyll`, or a file you put there. A build that would have to overwrite such
a file stops and names it.

## The preview is private

`ckdocs serve` listens on `127.0.0.1` only and answers only requests for
`localhost`, a name below `.localhost`, `127.0.0.1` or `[::1]`. Another host
name is refused with status 421, so a web page you visit cannot read your
drafts by letting its own name lead to your machine.

## Nothing runs

A build executes nothing from the repository: there are no plugins, no
build hooks and no build-time scripts. Site-configured `site.script` and
front-matter `script` / `scripts` assets are never executed during builds or
rendered on the `ckgit` dashboard; they are copied as static `.js` / `.mjs`
files under the same repository-only, no-symlink, Git-tracked/`publish` rules
as `site.stylesheet`. Mermaid diagrams and TeX math are rendered by
ckdocs itself, at build time. Markdown may carry only a few attribute-free
inline HTML tags and plain `<img>` tags, whose source is checked like any
image's ([the list](markdown.md)); any other HTML is shown as text, so a page
cannot bring inline scripts, styles or event handlers of its own.

## Bounded everywhere

Every input has a bound — page and include size, nesting, the number of
pages, diagrams and includes, formula size, the output's total size — so a
hostile page cannot make a build run away. [Limits](limits.md) lists them.
