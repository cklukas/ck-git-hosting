---
description: "A tour of the web dashboard: projects, source browsing, commit history, and CI runs, and how to open it with ckgit web or ckgit open."
---
# Web dashboard tour

The dashboard is a small web view of the Git repositories hosted by
ck-git-hosting. It shows project activity, source files, commit history, and
continuous integration without a separate database or web application.

Run `ckgit web` to open it through an SSH tunnel. From inside a published
checkout, `ckgit open` goes straight to that project's page:

```sh
ckgit open                  # the project's overview
ckgit open src/main.cpp     # a file or folder, at the current branch
ckgit open --commit HEAD    # a commit
ckgit open --ci             # the project's CI runs
```

Keep the command running while you browse; Ctrl+C closes the tunnel. The
dashboard only shows what reached the server, so publish a commit or branch
before you open it.

## Projects at a glance

The project list shows the default branch, most recent commit, and latest CI
result for each hosted repository. Filter it by name, or tick **Only failing CI**
to see what needs attention; both work without JavaScript, and the address can be
bookmarked. **Search code** looks for a text in the default branches of all
projects. Per-project index snapshots are persisted
under `<state_root>/projects/<name>/index.ini` (with cached `readme.md`), so
restarting `ck-git-hostingd` serves the full project table immediately without
placeholder rows while steady sweeps skip unchanged repositories.

![Project list with two example repositories and their CI results](../images/web-projects.png)

## Project overview

Open a project to see its branches, latest commit, clone commands, ref archive
downloads (`/project/<id>/archive/<ref>.tar.gz` and `.tar`), branch/tag
**Compare** links (`/project/<id>/compare/<base>...<head>`), repository search
box, and rendered README.

![Overview of the Garden Notes example project](../images/web-project.png)

## Browse source, history, blame, compare, and search

The Files view has a navigable tree alongside the selected file. Markdown files
render in place; source files open with line numbers, syntax highlighting, and
quick actions for **Source**, **Blame** (`/project/<id>/blame/<ref>:<path>`),
**History** (`/project/<id>/history/<ref>:<path>`, following renames), and
**Raw**. Commit and compare pages (`/project/<id>/compare/<base>...<head>`) show
syntax-highlighted diffs with both unified and side-by-side views.

Commit lists and per-file history pages support bidirectional pagination
(`Newest`, `← Newer` via `/after/<oid>`, and `Older →` via `/before/<oid>`).
The search form finds an exact text in the selected revision, in upper or lower
case unless **Match case** is ticked; see
[Search](../reference/dashboard.md#search). Folders of any size are listed in
pages. Raw files, CI artifacts, and
release assets can be continued with HTTP `Range` requests; ref archives of any
size are passed on while Git writes them. See
[Downloads](../reference/dashboard.md#downloads).

![File browser showing the Garden Notes README and repository tree](../images/web-files.png)

## Follow a CI run

A run page shows the branch, commit, result of each workflow step, and artifacts.
Each step links to its captured log.

![Successful CI run with build and test steps and a downloadable artifact](../images/web-ci.png)

The dashboard binds to loopback by default. To view your own projects through
an SSH tunnel, see [Open the dashboard](01-installation.md#open-the-dashboard).
For every route, cap, and caching rule, see
[Dashboard behavior and limits](../reference/dashboard.md).
