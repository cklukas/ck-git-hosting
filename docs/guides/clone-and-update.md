---
description: List hosted projects, clone them onto another device, and fetch or fast-forward local checkouts.
---
# Clone and update projects

## Find projects

```sh
ckgit projects
ckgit projects --uncloned
```

`ckgit projects` lists hosted projects and their local management state.
`--uncloned` selects projects absent from this device's management records; it
does not search the disk for ordinary Git clones. JSON includes a stable schema
version, project state, selected path, and SSH clone URL.

To populate an existing folder, use `ckgit clone --all --into /path/to/projects`.
The command displays its scope and asks for confirmation on a terminal;
`--dry-run` previews and `--yes` executes without prompting. Repeated
`--project NAME` selects a smaller set. Already managed projects are skipped,
existing folders are never overwritten, and failures do not stop other clones.
Missing or unresolved management records remain visible: repair the selection
with `checkout set-canonical` or `migrate`, or `forget` it before cloning anew.

`ckgit clone` uses only the configured `user@host` plus a validated project
name, creates the destination only when it does not already exist, and names
the resulting remote from `remote_name` (normally `ckgit`). If this device has
no other main checkout for that project, the clone joins ordinary `status` and
`sync` automatically, including with a custom destination name. If another
main checkout already exists, the new folder is a secondary copy; the result
names the main folder and prints the exact command to select the new copy.

## Fetch and update

```sh
ckgit fetch --project my-project
ckgit update --project my-project
```

`ckgit fetch` downloads all hosted branches into the configured remote-tracking
namespace and downloads tags, without changing local branches or working files.
`ckgit update` does the same for the branches that also exist locally, and then
fast-forwards every one of them that is only behind, including branches that
are not checked out. It never switches branches, rebases, or creates a merge
commit. `--no-tags` leaves tags out of either command; `--branch NAME` limits
`fetch`. Both use managed checkouts by default, accept `--repo PATH` or
`--project NAME`, and offer a read-only `--dry-run`. When incoming commits are
not in the checkout, a preview explains that comparing them requires a fetch.
`sync` uploads committed local refs only.

`update` leaves these alone, says why, and exits `3`. Everything else in the
project, and every other project, still moves:

- the checked-out branch while files are changed or untracked, or while a
  merge, rebase, or similar operation is unfinished; the files are named;
- a branch checked out in another working tree of the repository;
- a branch that has commits here and others on the server: merge or rebase it;
- a tag that names another object here than on the server.

When a local file that Git ignores is in the way of an incoming one, Git
refuses the update and the message names the file. Move it away and run
`ckgit update` again.

A branch checked out in a second working tree is left alone as well, since the
files there would stay at the old commit. A branch that is only another name for
one of your branches (`git symbolic-ref`) is never moved by itself. It follows
the branch it stands for; if the server has something else under that name, the
message gives the commands that make it a branch of its own.

An update does not touch submodules. When it moved the commit recorded for one,
`update` says so, and `git submodule update` brings its files along. Do this
before the next change or update: until then Git shows the submodule as changed,
and committing that would record the old commit again.

An update interrupted with Ctrl+C or by a lost connection leaves branches and
files as they were; run it again.

## When a branch was rewritten on the server

An administrator can replace a hosted branch by one with other commits. The
remote-tracking branch then follows the server, and `fetch` and `update` say
which branch was rewritten. The replaced commit stays in the checkout as
`refs/ckgit/replaced/BRANCH/COMMIT`, so nothing is lost to garbage collection:

```sh
git log refs/ckgit/replaced/main/0123456789ab
git update-ref -d refs/ckgit/replaced/main/0123456789ab
```

The second command removes the name once you no longer need it. Your local
branch is not moved. If it holds no commits of your own, the message gives the
command that sets it to the server's version; otherwise rebase your commits.
