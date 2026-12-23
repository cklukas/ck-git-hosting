---
description: Create projects on your server, publish existing repositories, and keep their branches and tags in sync without force pushes.
---
# Publish and sync projects

## Publish a project

```sh
cd ~/code/my-project
ckgit publish --dry-run
ckgit publish
```

`ckgit create` requests a validated empty bare repository from the paired
server. It does not alter a local checkout; use `ckgit clone` after creation.
Creation and a project's first publish choose its default branch; change it
later with `ckgit default-branch BRANCH` (see
[Manage hosted projects](../operations/manage-projects.md#change-the-default-branch)).

Inside a Git repository, `ckgit publish` shows its plan and asks before it
creates or uploads anything. `--yes` answers in advance, `--dry-run` only shows
the plan, and without a terminal the command stops after the plan unless
`--yes` is given. It creates the paired project only when the configured remote
name is absent, adds only that remote, and pushes local branches and tags in
one atomic push without force or deletion refspecs. `--branch NAME` (repeatable) limits the
push to those local branches, and `--no-tags` leaves tags out. Repeated branch
names are counted once. Existing project identity comes from the validated
configured remote, so a custom publication name or clone destination keeps
working. `--name` must agree with that identity; an incompatible server remote
causes a failure without being overwritten. When the name is already taken by a
hosted project, nothing is created; use
[`ckgit link`](manage-checkouts.md#pair-a-clone-that-came-from-elsewhere) if
the repository is another clone of that project.

A shallow clone cannot be published, because its older commits are missing;
`git fetch --unshallow` completes it. Submodules are separate projects:
`publish` and `sync` warn when a submodule's project is not hosted or when the
recorded commit is not known to be on the server, since a clone made elsewhere
could not check it out. This is only a hint: an upload never pushes a submodule,
whatever `submodule.recurse` says, and never fails because of one.

The preview of `publish` and `sync` shows the project and server, the source
folder, the default branch for creation, which refs are new, updated, unchanged,
or left out, which are newer on the server or cannot be uploaded and why, the
server-only refs that are kept, uncommitted entries left behind, and the proposed
main checkout and server path report. `--verbose` expands every ref name in long
lists. When there is something to upload, a preview also asks Git and the server
whether they would accept it. `--dry-run` changes neither refs nor checkout
management. When nothing needs uploading, only the management records are
refreshed.

Outside a Git repository, `ckgit publish` checks the current folder's immediate
subdirectories, lists unpublished projects in name order, and asks for one
confirmation before publishing them. An explicit folder argument does the same:

```text
ckgit publish /path/to/projects
ckgit publish /path/to/projects --dry-run
ckgit publish /path/to/projects --yes
```

It does not recurse, follow symbolic links, or publish bare repositories.
Already paired projects and names already present on the server are skipped;
use `ckgit sync` to update previously registered projects. `--branch` and
`--no-tags` apply to each candidate, and a project missing a requested branch
is reported and skipped. `--name` and `--replace-checkout` require a single repository.
`--dry-run` always previews without publishing, even with `--yes`. Without a
terminal, omit `--yes` to preview or supply it to publish without a prompt.

## Sync committed changes

```sh
ckgit sync --repo . --dry-run
ckgit sync --repo .
```

`ckgit sync` uploads every local branch and tag that has something the server
lacks. It has no force or deletion refspecs, never writes a commit, and reports
uncommitted files without transferring them. It does not fetch, pull, or merge
changes from another device.

One branch does not hold back the others. A branch that is only behind the server
is skipped, since there is nothing to upload; `ckgit update` downloads it. A
branch that has diverged and a tag that names another object on the server are
not uploaded either: `sync` names each with the way to resolve it, uploads the
rest, and exits `3`. What is uploaded goes in one atomic push, so the server
never holds half of it. With nothing to upload, no transfer is started.

What `sync` and `publish` upload goes to the paired server or nowhere. If Git is
configured to push the remote to another address (`remote.NAME.pushurl`,
`url.BASE.pushInsteadOf`, or `url.BASE.insteadOf`), nothing is uploaded and the
message names that address; see
[An upload would go to another address](troubleshooting.md#an-upload-would-go-to-another-address).

`--dry-run --json` reports the same plan for scripts: `push` and `held_back` list
the refs, `preflight` is `ok`, `rejected`, or `not-needed`, and `ready` says
whether everything is or can be on the server.

By default, it uses the private managed-project inventory, supplemented by
legacy server reports. It requires no scan roots for managed folders. Missing
folders, stale repository roots, incompatible remotes, and unresolved legacy
paths remain visible and are skipped with recovery advice. Other projects
continue when one needs attention.
To add branches and tags omitted by an earlier publish across all registered
projects, run `ckgit sync --dry-run` to preview, then `ckgit sync`. Each sync
includes all local branches and tags; earlier `publish --branch` or
`--no-tags` choices are not retained. Remote-tracking branches such as
`origin/feature` are not local branches and are not published.

Every `sync` and confirmed `publish` holds an advisory lock on `sync.lock`
beside `client.ini`. A second run for the same configuration exits with code
`4` immediately instead of queueing behind an unknown transfer.
