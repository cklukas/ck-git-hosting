---
description: "What the dashboard shows and how it behaves: the project table, revisions, Markdown and source views, limits, and the SSH tunnel."
---
# Dashboard behavior and limits

For a visual introduction, see the [dashboard tour](../operations/08-web-dashboard.md).

## Projects and revisions

The project table sorts by the newest commit, with a link to sort by name. Its
filter keeps the projects whose name contains every given word, in any case,
and with **Only failing CI** those whose newest finished CI run did not succeed;
cancelled, queued, and running runs do not count. The filter is a plain form
(`/?q=<words>&ci=failing`), so it can be bookmarked, and it stays in place when
the page refreshes itself or the order changes. On a narrow screen a project
takes two lines: its name and CI result, and its last commit.
Each overview shows the last commit and author, repository size, dated branch
and tag lists (with **Compare** links against the default branch), ref archive
download links, a repository search box, checkout registrations, recent events,
the state of the project's [mirror](../operations/mirror-to-github.md) when it
has one, and the default branch's README. The in-memory index supplies the table and
default overview without spawning Git during a request. Computed summaries and
cached READMEs are also persisted atomically under
`<state_root>/projects/<name>/index.ini` (and `readme.md`), so a cold daemon
restart preloads complete project rows immediately and falls back cleanly to a
background rebuild if a snapshot is absent, corrupt, or from a future schema.
Selecting a revision on the overview loads that revision's commit and README.
Push notifications queue a refresh; a 60-second fingerprint sweep discovers
administrative pushes and deleted projects without spawning Git for unchanged
repositories.

Every page includes the text logo and an About dialog with the running build
version, copyright, and license. Native browser controls open and dismiss it.

The Files view has a classic expandable tree with connector lines, folder and
file-type icons, a branch/tag picker, and a preview. Folder controls expand
inline without JavaScript; folder names open the directory preview. The current
path opens automatically, and only the selected item is highlighted. On desktop
the tree panel fills the available screen height, with a 32rem minimum.
Branch, tag, and commit labels distinguish a moving named revision from an
immutable snapshot. Files, breadcrumbs, section navigation, and pagination keep
the selected revision; Permalink pins it, and Latest default branch explicitly
returns to the default revision. Calendar branch/tag choices preserve the month.

READMEs render as Markdown in the overview and in directories.
Other Markdown files also open rendered, with a Source mode and heading links.
GitHub-flavoured tables, alerts (`> [!NOTE]`), task lists, and strikethrough
render as on GitHub, and YAML front matter is kept out of the rendered view.
Raw HTML is escaped except for a short attribute-free allow-list (`<kbd>`,
`<sub>`, `<sup>`, `<mark>`, `<ins>`, `<small>`, `<br>`, `<wbr>`, and
`<details>`/`<summary>` disclosures) and `<img>` with a source, a text and a
size (see [ckdocs Markdown](../ckdocs/markdown.md)), comments outside code are
hidden, and relative document links retain the selected branch or tag. Directory links also work without a
trailing slash. Images, including SVG, load through an immutable protected raw
route. Source views have line numbers, highlighted line links, optional
wrapping, **Blame** (`/project/<id>/blame/<ref>:<path>`) and **History**
(`/project/<id>/history/<ref>:<path>`) links alongside **Raw**, and server-side
syntax highlighting for 73 languages — including C/C++, Python, shell, YAML,
JSON, Rust, Go, TypeScript, and SQL (fenced code blocks in Markdown get the same; see [ckdocs code blocks](../ckdocs/code.md)), with no JavaScript.
Blame views run `git blame --porcelain` on text files up to the 512 KiB preview
limit (refusing binary blobs and symlinks with `415`), group contiguous lines by
commit with author, date, commit link, and highlighted code, and emit strong
`ETag` headers on immutable commit-OID URLs.
Per-file history views run bounded `git log --follow` (preserving rename history
for files) and reuse the same 50-commit bidirectional pagination.
On narrow screens, file navigation is collapsed behind Show files,
and project/commit rows rearrange for reading. Empty projects explain how to
start; missing files retain the project, revision picker, and parent links.
Text and README source previews are limited to 512 KiB. The file preview
embeds images up to 4 MiB; README image references use the raw route's 16 MiB
limit, which also bounds downloads; larger files remain available through Git.
See [Downloads](#downloads) for ref archives and large files. The sidebar preloads trees up to 5000 entries and 32 path
components in one bounded Git read. Larger trees fall back to loading the
current directory and its ancestors; opening another folder loads its contents.
A folder of any size can be browsed: it is listed in pages of up to 500 entries,
folders first (`?page=<n>`), and an open file is shown among its neighbours. Its README
appears on every one of these pages. A rendered page is limited to 8 MiB of
HTML; a longer source file or diff is cut with a note.

File names are shown and linked whatever bytes they contain: spaces, quotes,
backslashes, line breaks, and names that are not UTF-8 keep their own address.
A tag that marks a file or a folder instead of a commit is listed without links
and left out of the branch/tag picker. The first seven or more digits of a
commit are enough in `/project/<id>/commit/<digits>`; the address redirects to
the full one.

Commits, per-file History, and Graph show 50 commits per page with a
server-rendered SVG graph on the Graph view. Lane lines span each row and remain
connected when commit text wraps. Bidirectional paging steps both forward and
backward (`Newest`, `← Newer` via `/after/<oid>`, and `Older →` via
`/before/<oid>`) while retaining the selected revision and preserving merged
histories; locating a cursor scans a bounded traversal, so deep paging costs
more than a single page of work. Commit pages and ref comparison pages
(`/project/<id>/compare/<base>...<head>`, showing ahead/behind counts and up to
200 commits between refs) include the message or commit list, every changed file,
and a diff capped at 512 KiB with old and new line-number columns, per-file
headers, server-side syntax highlighting, and a **Side-by-side diff** toggle
that pairs removed and added lines across two columns on wide viewports without
JavaScript. Files past that cap are named without a link. Immutable object-ID routes (`/raw/<oid>:…`, `/blob/<oid>:…`,
`/source/<oid>:…`, `/blame/<oid>:…`, and `/commit/<oid>`) emit strong `ETag`
headers, archives a weak one, and all answer
matching `If-None-Match` requests with `304 Not Modified`. Calendar views show UTC commit activity, and day
pages list up to 200 commits with a link to the tree at the end of that day.
Commit lists and per-file histories show 50 commits a page; **Older** and
**Newer** reach every commit exactly once, also across renames and merges, and
a page's address keeps working because it names the commit it starts at. Each
page is one walk through the history with a 10-second limit; if a rarely
changed file in a very long history does not fill a page in that time, the
commits found so far are shown with a note. Activity counts cover the newest
200000 commits. Limit notices identify abbreviated output. An error page says
what kind of failure it is: a permanent limit is a `413` and names the way
around it, and only what is worth trying again is a `503`.

Every page works without JavaScript and shares one layout with inline CSS;
active single-job CI run pages additionally attach a small nonce-scoped inline
script for live SSE log tailing (falling back to meta-refresh when scripting is
disabled). Browsing routes accept only `GET` and `HEAD`; the only HTTP writes
are the `POST` routes that start, repeat, and cancel [CI runs](#ci-actions)
(guarded by a per-process CSRF token and `Origin`/`Sec-Fetch-Site` validation;
see [Host names and actions](#host-names-and-actions)). There is no
SQLite database; standard bare Git repositories remain the source of truth,
with disposable per-project index snapshots cached under
`<state_root>/projects/<name>/index.ini` for fast daemon restarts.

## Search

The search form of a project looks for the exact text, in upper or lower case,
in the text files of the selected revision; **Match case** makes it literal.
`GET /project/<id>/search?ref=...&q=...` redirects (`303 See Other`) to
`/project/<id>/search/<ref>:<query>`, with `?case=exact` for the latter. It runs
`git grep -I -n --fixed-strings` with a 256-byte query cap, a 5-second limit, up
to 20 matches per file, and 100 matches in all, each linked to its line. When
the time runs out, the matches found so far are shown with a note that not every
file was searched.

`/search?q=<text>` (**Search code** on the project list) does the same in the
default branch of every project, those with the latest commits first. It shows up
to 10 lines per project and 200 in all, with a link to the full result of each
project, and ends after 15 seconds. The projects it did not reach, or only in
part, are named on the page. At most two such searches run at a time; a further
one is answered with `503` and `Retry-After`.

## Downloads

Raw files, ref archives (`/project/<id>/archive/<ref>.tar.gz` and `.tar`), CI
artifacts, and release assets follow the same rules, whatever their size:

- An answer above 4 MiB may take up to four hours, and a page or small file 30
  seconds plus one second for every 4 KiB. Either ends when the client takes no
  data for 30 seconds. A slow line therefore never cuts a file that is still
  making progress.
- At most three archives, artifacts, release assets, and raw files above 4 MiB
  are sent at a time, so that pages stay quick. A further one is answered with
  `503` and `Retry-After`, as is everything else that is worth trying again;
  a permanent limit is a `413`.
- Archives have no size limit. `git archive` writes straight to the client in
  small pieces and stops with it. Its length is not known in advance, so the
  archive is sent in chunks. When Git fails halfway, the transfer breaks off
  visibly instead of leaving a file that looks complete; the reason is in the
  daemon's log.
- Raw files, artifacts, and release assets can be continued: they support
  RFC 9110 single-range `Range` requests (`206 Partial Content` / `416 Range
  Not Satisfiable`). With `If-Range`, the part is sent only if the strong `ETag`
  still matches; any other value, including a date, yields the whole file.
  Archives are created anew each time and cannot be continued.

## Host names and actions

Every request passes one check before anything is read or changed.

The `Host` of a request must be a name of this server: `localhost` (and names
below it), `127.x.x.x`, `[::1]`, or a name listed in `http_hosts` in
`server.ini`. The port does not matter, because `ckgit web` uses whatever local
port is free. Any other name is answered with `421 Misdirected Request` and a
line of plain text that names the key to set; the daemon's log says the same,
once per name. This keeps a web page from reading the dashboard through a
domain name of its own that points to your computer.

```text
# /etc/ck-git-hosting/server.ini: comma-separated, without scheme or port
http_hosts=git.example.lan
```

An action, that is a request that changes something, is accepted only when all
of this is true, otherwise the answer is `403` and nothing changes:

- it is a `POST` of at most 4 KiB from a form (`GET` on such an address is
  `405`);
- it came through a loopback name. Requests through a name in `http_hosts`, or
  through a proxy that adds `Forwarded`, `Via`, `X-Real-IP`, or an
  `X-Forwarded-…` header, can read but not act, and their pages show a note in
  place of the button, unless `http_public_actions=true` is set (see below);
- `Sec-Fetch-Site`, when the browser sends it, is `same-origin`;
- `Origin`, when sent, is exactly the address of the request. `null` counts
  only together with `Sec-Fetch-Site: same-origin`;
- the form carries the token of the running daemon. It is new after every
  start, so a page that was open during a restart has to be reloaded once.

Pages are sent with `Referrer-Policy: same-origin`: other sites learn nothing
about the addresses you visit, and browsers still name the origin of the
dashboard's own forms.

### Actions through a reverse proxy

The dashboard has no login of its own. On the loopback address that is enough:
who reaches it has an account on the server or a paired device, and could start
the same CI run with a push. Behind a reverse proxy, everybody who can open the
page could also start builds, so the buttons are off there.

`http_public_actions=true` in `server.ini` turns them on for the names in
`http_hosts`. Set it only when the proxy asks everybody for a login (basic
authentication, client certificates, or single sign-on) before it passes a
request on, and let the proxy pass `POST` requests, which the examples in
`deploy/` refuse. The proxy must forward the public `Host`: if it sends the
loopback address instead and adds no forwarding header, the dashboard cannot
tell its requests from local ones. All other checks above stay in force.

## CI actions

| Request | Effect |
| --- | --- |
| `GET /project/<id>/ci/new?ref=<full ref>` | the choice of a branch or tag, and what its workflow would build and publish now |
| `POST /project/<id>/ci/start` (`ref`, `key`) | asks for a run of that ref's current commit |
| `POST /project/<id>/ci/<run>/rerun` (`scope`, `job`, `key`) | asks for a repetition: `scope` is `all`, `failed`, or `job` |
| `POST /project/<id>/ci/<run>/cancel` | requests the end of a run |
| `GET /ci/requests/<key>` | what became of a start or a repetition |

A successful `POST` is answered with `303`. `GET` and `HEAD` never start,
repeat, or cancel anything.

The dashboard never queues a run itself. It stores a request of less than 8 KiB
as `<state_root>/ci/requests/<key>.ini`, and the CI service
(`ck-ci-runner.service`), which owns the queue, checks it against the repository
and the queue as they are at that moment, writes its answer into the file, and
queues the run. This takes a fraction of a second, also while the service
executes a job; the reader is then sent on to the run. Otherwise the page says
that it waits, or why nothing was started: the project, branch, commit, or run
is gone, CI is off, or the workflow is invalid or has no job for this ref.

- **Once.** Every form carries a key of its own. Pressing the button twice,
  reloading, or going back leads to the first answer. A form is valid for 24
  hours, and answers are kept for three days.
- **Restarts.** A request is kept when either service restarts. The CI service
  chooses the id of the run, and stores it, before it queues the run, so that
  after an interruption it finishes the request instead of repeating it. A
  request that found no CI service for 24 hours is refused.
- **Limits.** At most 8 requests of a project wait for the CI service, and at
  most 5 of its runs that were started here wait for a runner. When the same
  commit of the same ref is already waiting or running with all of the jobs
  asked for, no second run is started and the reader sees that one.
- **Records.** The run says that it was started from the dashboard, and when,
  and links the run it repeats; that run links back. The project's recent events
  show `CI run started` or `CI run repeated`.

## Monitoring

`GET /healthz` answers in plain text, without reading a repository and without
naming anything that is stored on the server:

```text
status: ok
index: ok
control: ok
```

| Line | Meaning |
| --- | --- |
| `status` | `ok` with HTTP `200`, or `failing` with `503` when one of the others is |
| `index` | `ok`; `building` while projects are read for the first time (still `200`); `failing` when the repository folder cannot be read or indexing has made no progress for four minutes |
| `control` | `ok`, or `failing` when the control socket that `ckgit`, hooks, and the CI runner use does not answer a `ping` within three seconds; asked at most every five seconds |

The request needs one of the [host names](#host-names-and-actions) the server
answers to, as every other one: `curl -fsS http://127.0.0.1:<http_port>/healthz`
works on the server itself. No answer at all means that the daemon is not
running.

## Dashboard tunnel

`ckgit web` opens the server's loopback dashboard through an SSH tunnel: it
picks a free local port (8420 when available), starts `ssh -N -L` without a
shell using the administrator's own login on the server host (the restricted
`ckgit` account allows no forwarding), waits until the dashboard answers,
prints the URL, opens the browser, and closes the tunnel again on Ctrl+C.
The configured `web_host` chooses the forwarding login and `web_port` chooses
the dashboard port; explicit `ADMIN-HOST` and `--remote-port` override them.
The remote port must match `http_port` in the server's `server.ini`.
`--project NAME` opens that hosted project's overview directly instead of the
project index.
