---
description: See which local checkout each project uses, read the status table, and select, move, or forget checkouts.
---
# Manage local checkouts

## Main checkout

Every device has one main checkout per managed project. Its absolute local
path is stored privately in mode-`0600` `canonical.ini` beside `client.ini`.
The server receives only the path information allowed by `public_path_mode`;
the default `basename` mode works with ordinary sync and never needs to be
changed to `full` just to find this device's folders. Publishing or explicitly
syncing another folder is refused with a message naming the main one unless
`--replace-checkout` is supplied. `publish`, `sync --repo`, and `register` with
that flag update the same main selection as `checkout set-canonical`. The
inventory and lock are shared by configurations in the same directory. Keep
configurations for different servers or device identities in separate
directories; server reports are separate for each client ID.

## Inspect and select checkouts

`status`, default `sync`, and `checkout list` show the same managed project set
and effective main selection. Their output begins with the scope, device, and
server. `--repo .` explicitly selects the current repository for status or sync.
`status` prints one row per project, then a summary line:

```text
PROJECT         STATE          DETAILS                                    CHECKOUT
ck-git-hosting  ✓ in sync      -                                          /Users/me/git/ck-git-hosting
notes           ↑ unpublished  main 2 ahead, 1 tag only here              /Users/me/git/notes
recipes         ↓ behind       main 4 behind                              /Users/me/git/recipes
thesis          ! uncommitted  3 changed, 1 untracked, 1 stash            /Users/me/git/thesis
website         ! differs      main diverged (1 here, 2 on the server)    /Users/me/git/website
5 checkout(s): 1 in sync, 1 unpublished, 1 behind, 2 need attention (!); ckgit status --repo PATH shows one in full
ckgit sync uploads what is unpublished.
ckgit update downloads what is behind.
```

A checkout has the first of these states that applies:

| State | Meaning | Needs attention |
| --- | --- | --- |
| `! unavailable`, `! missing`, `! unpaired` | The folder, its remote, or the server cannot be compared | yes |
| `! differs` | A branch has commits here and others on the server, or a tag names another object | yes: merge, rebase, or decide on the tag |
| `! uncommitted` | Work that no upload carries: changed or untracked files, stashes, commits on no branch, or an unfinished merge, rebase, cherry-pick, revert, or bisect | yes: commit it, or decide to drop it |
| `↑ unpublished` | Commits, branches, or tags the server lacks | no: `ckgit sync` uploads them |
| `↓ behind` | The server has newer commits | no: `ckgit update` downloads them |
| `✓ in sync` | Nothing exists only here, and every branch here is current | no |

The command exits `3` whenever a row needs attention and `0` otherwise, so a
script can rely on `0` meaning that `sync` and `update` settle everything.
Branches and tags that exist only on the server are normal, for example after
a fresh clone; `--verbose` and `ckgit branches` list them.

`status` never downloads commits. When the server's commits are not in the
checkout yet, they cannot be counted, and the row says that the server has
newer commits; `ckgit fetch` makes the numbers exact. `--verbose` shows every
checkout in the detailed form that `--repo` uses for one repository. `--json`
adds the counts, the uncommitted work, and each differing branch and tag.

`sync` also tells the server, as numbers only, what stays behind in a
checkout. The dashboard shows it beside the device's name, so unfinished work
on another computer is visible before you travel without it.

Discovery stays explicit: `status --scan` inspects configured roots;
`checkout list --scan` also lists additional paired copies without selecting
them. `sync --scan` discovers paired checkouts under those roots and obeys
the same main selection as ordinary sync. If no selection exists, it uses a
single discovered checkout; duplicates require an explicit choice. A selected
checkout that is absent from the discovery result is skipped, with no fallback
to a different copy.
`ckgit checkout set-canonical NAME PATH` verifies that `PATH` is a working tree
connected to `NAME`, then updates the server report and private main selection.
The command spelling is retained for compatibility: "canonical" means the
main checkout on this device. It does not upload commits or remove another copy.

For checkouts registered by an older client, run `ckgit checkout migrate
--dry-run`, then `ckgit checkout migrate`. Existing absolute reports can be
adopted directly after validation. Basename-only reports are matched against
configured `scan_root` directories using the folder name and validated remote.
Only a unique match is adopted. Missing or ambiguous matches remain unresolved
and list how to select a folder with `checkout set-canonical`. Migration never
uploads refs or changes the path privacy setting.

## Pair a clone that came from elsewhere

A clone of the same project from GitHub or another computer has no remote for
your server yet. Connect it to the hosted project:

```sh
cd ~/code/my-project
ckgit link my-project --dry-run
ckgit link my-project
```

`ckgit link` first checks that the repository and the hosted project have
history in common. It then adds the configured remote, downloads the hosted
branches into the remote-tracking namespace, and registers the folder. Other
remotes such as `origin`, your branches, tags, and files stay as they are. If
this device already has a main checkout of the project, the folder becomes a
secondary copy unless `--replace-checkout` is given. Afterwards `ckgit status`
shows what differs, `ckgit update` downloads, and `ckgit sync` uploads. Two
repositories without a common commit are refused: publish such a repository
under another name.

`ckgit register` is for a checkout that already has the remote.

## Stop managing a checkout

`ckgit checkout forget NAME` previews removal of this device's local selection
and server registration, then asks for confirmation (`--yes` for automation).
It also works when the checkout folder is missing. Files, remotes, commits,
the hosted repository, and other devices' records remain intact. The server
must be reachable; a failed remote removal preserves the local selection.
Use `register` to manage the checkout again. Deliberately running `sync --scan`
can also rediscover paired copies.
