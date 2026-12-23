---
description: Copy selected branches and tags of one hosted project to GitHub or another Git server over SSH, safely and by explicit choice.
---
# Mirror a project to GitHub

A mirror copies branches and tags of one hosted project to one repository on
another server, over SSH. This page uses GitHub; any server that accepts Git
over SSH works the same way.

Mirroring is off for every project. It starts only for a project you name, only
with the branches you confirm, and only after you order the first push. No
switch turns it on for all projects.

## Before you mirror

What reaches a public repository cannot be taken back. Deleting it there does
not help: others may have copied it, and the provider may keep it. Check first:

- **Old commits.** Every commit of a mirrored branch is published, with every
  file it ever contained. A file you deleted years ago is still in the history.
- **Passwords and keys.** Search the history, not only the present files, for
  example with `git log -p -S'PASSWORD'`. Replace every password or key that was
  ever committed, whatever you do about the history.
- **Names and mail addresses.** Commits carry the name and address of their
  author and committer. `mirror add` lists the addresses it finds.
- **Tags.** A tag is mirrored only when its commit is in a mirrored branch. Any
  other tag would publish more than you confirmed; it is held back and named.
  No command makes an exception. To publish such a tag, add a branch that
  contains it: `mirror change` shows what that publishes and asks.
- **Workflows.** A push to GitHub starts GitHub Actions when the project
  contains `.github/workflows`. Such a job can publish packages or commit to the
  branch. Switch Actions off in the repository settings if you do not want that,
  at least for the first push: a large one arrives in parts, and each part can
  start them.
- **License.** Without a license file, others may read but not use the code.

This server cannot know whether the destination is public. A repository that is
private today can be made public later.

If you review work on this server before it may become public, use manual mode:
add `--mode manual`. Then nothing is published until you run `mirror push`.

## Set up the first mirror

Run the commands on the server, as the service account. Shorten them for this
session:

```sh
mirror() { sudo -u ckgit ckgit-admin mirror "$@" --config /etc/ck-git-hosting/server.ini; }
```

1. Create an **empty** repository on GitHub: no README, no license, no
   `.gitignore`. Those would be commits that this server does not have.

2. Look at what would be published:

   ```sh
   mirror add PROJECT git@github.com:OWNER/REPOSITORY.git --dry-run
   ```

   Read the branches, the number of commits, the oldest one, the size and the
   mail addresses. The default branch is selected, and the tags on it. Add
   `--branch NAME` for each branch when you want others; `'release/*'` selects
   by pattern, and `--no-tags` leaves tags out. What is selected stays selected:
   later commits, new tags on them, and new branches that match a pattern are
   published without asking again.

3. Run it again without `--dry-run` and answer the two questions. The second
   shows the fingerprint of GitHub's host key. Compare it with the one on
   [GitHub's page of SSH key fingerprints](https://docs.github.com/en/authentication/keeping-your-account-and-data-secure/githubs-ssh-key-fingerprints).
   If they differ, something else answers in GitHub's place: stop.

4. The command prints a public key. On GitHub open the repository's
   **Settings**, **Deploy keys**, **Add deploy key**. Paste the key and tick
   **Allow write access**.

5. Start the service that pushes. This is needed for the first mirror only:

   ```sh
   sudo systemctl restart ck-outbox.service
   ```

6. Publish:

   ```sh
   mirror push PROJECT --dry-run
   mirror push PROJECT
   ```

   The command waits and shows the progress. You can interrupt it; the service
   continues. A large project is sent in parts, so a broken connection costs one
   part and not everything.

From now on every push to this server is copied within seconds. Several pushes
in a short time are copied together. In manual mode you run `mirror push PROJECT`
whenever something may be published.

## See how it is

```sh
mirror list
mirror status PROJECT
```

`status` says what is the case for the mirror and for each branch or tag that is
not in sync, and which command helps. `--json` prints the same for programs. The
project page of the dashboard shows it too, without any buttons.
`ckgit-admin doctor` warns when a mirror needs attention. Network trouble is
reported only after six hours, because it usually ends by itself: the service
tries again after one minute, then at growing intervals up to one hour. Once a
day it compares every mirror with its destination, even if nothing was pushed.

| State | Meaning |
| --- | --- |
| `in-sync` | The destination has everything that is selected. |
| `not-started` | Waiting for the key at the destination and the first `mirror push`. |
| `waiting`, `transferring` | The service will push, or is pushing now. |
| `review` | Manual mode: something waits for your order. |
| `retrying` | The destination cannot be reached or was busy; the service tries again. |
| `decision` | Some branches or tags are stopped, see below. The rest works. |
| `failed` | Nothing gets through until you act, for example because the key was refused. |
| `unreadable` | The records of the mirror are damaged. Nothing is pushed. |

## When a branch or tag stops

A mirror never overwrites or deletes anything on its own. Only the affected
branch or tag stops.

**The destination has newer commits.** A release job on GitHub may commit to the
main branch, for example. This is not an error, and nothing is pulled by itself.
Bring the commits here when you want them:

```sh
git pull git@github.com:OWNER/REPOSITORY.git main
git push
```

**Both sides have commits the other lacks.** Merge them with the same commands.
Then this server's branch contains both, and the mirror continues.

**A branch was rewritten here, or a tag moved.** Compare both sides, then replace
the one at the destination once:

```sh
mirror overwrite PROJECT heads/NAME
```

It shows the commit there and the commit here, lists the commits this would
newly publish, and asks. If either side changes in between, nothing happens. A
tag that now names a commit outside the mirrored branches is refused; mirror a
branch that contains it first. For a branch that is rewritten regularly,
such as a generated one, allow it for good:

```sh
mirror change PROJECT --allow-rewrite NAME
```

Commits that others pushed to that branch are still never overwritten.

**A branch or tag was deleted here.** It stays at the destination.
`mirror delete PROJECT heads/NAME` removes it there. Until then no branch below
that name can be created there: Git cannot keep both `feature` and `feature/x`.
The status names the one in the way.

**The destination refused it.** The status repeats the reason: a protected
branch, a file above the size limit, or a password found in the history. The
same commit is not sent again until you run `mirror push PROJECT`. If the
destination only says that it could not update the branch, the service tries five
times, over a quarter of an hour, before it counts as refused.

**The name is too long.** A branch or tag with a name of more than 1024 bytes is
left out, and `mirror status` says so. The others are mirrored.

## If you published too much

Take it back here at once: reset or delete the branch or tag on this server. A
transfer that is under way looks every two seconds whether this server still has
what is being sent, and stops otherwise. What has already arrived stays at the
destination; replace every password in it, and delete it there by hand.

## Change or end a mirror

```sh
mirror change PROJECT --add-branch 'release/*'
mirror change PROJECT --address git@github.com:OWNER/OTHER.git
mirror change PROJECT --mode manual
```

When the change publishes more than before, the command shows what and asks. A
new address starts over: with a new key, a confirmed host key, and a first push
that you order.

The default branch is stored by name when you add the mirror. If you choose
another default branch later, it is not published until you add it.

```sh
mirror remove PROJECT
```

ends the mirror and deletes its key here. Remove the deploy key on GitHub as
well. What was pushed stays there. Removing the project from this server ends
its mirror in the same way. A new project of the same name has no mirror.

## The key

Each mirror has a key pair of its own, because GitHub accepts a deploy key for
one repository only. The private key stays in `state/secrets`, readable by the
service account alone. No command shows it.

- `mirror key PROJECT` prints the public key again.
- `mirror key PROJECT --new` replaces the pair, for example after a leak.
- `mirror host-key PROJECT` shows a changed host key of the destination and asks
  before it is trusted. Until then nothing is sent.

Backups contain the settings of a mirror but not its private key. A stolen
backup therefore cannot write to your repository, and a restored server does
not start publishing. After a restore run `mirror key PROJECT --new`, exchange
the deploy key, and run `mirror push PROJECT`.

## Move back

To work on GitHub alone, run `mirror remove PROJECT` and point your clones there
with `git remote set-url origin git@github.com:OWNER/REPOSITORY.git`.

To leave GitHub, first bring over what only GitHub has, as described above, then
remove the mirror and archive or delete the repository there. Issues, pull
requests and releases on GitHub are not part of a mirror and are not copied.
