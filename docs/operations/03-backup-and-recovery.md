---
description: Set up a daily backup with a second copy, check it, and restore a whole server, a project or a deleted branch.
---
# Backup and recovery

A server without a backup loses every project with its disk. This page leads
from nothing to a daily backup with a second copy in another place, and to a
restore that was tried before it was needed.

Every command here runs as the account that owns the hosted repositories,
normally `ckgit`: `sudo -u ckgit ckgit-admin ...`. Every command supports
`--help`.

## Set up the daily backup

1. **Choose a place.** A second disk is right for the first copy: a backup on the
   disk that fails is lost with it. The filesystem must know hard links and
   permissions (ext4, XFS, Btrfs, APFS; not FAT or exFAT). It needs the size of
   all repositories and of the state directory, and some room for the changes of
   the next weeks. Create the directory for the service account:

   ```sh
   sudo install -d -o ckgit -g ckgit -m 0700 /mnt/backup/ck-git-hosting
   ```

2. **Name it in `/etc/ck-git-hosting/server.ini`:**

   ```ini
   backup_root=/mnt/backup/ck-git-hosting
   ```

3. **Make the first backup by hand** and watch it. It copies everything, so it can
   take hours for tens of gigabytes on a Raspberry Pi. The server stays in use:
   pushes wait for a moment at most.

   ```sh
   sudo -u ckgit ckgit-admin backup --config /etc/ck-git-hosting/server.ini
   ```

4. **Let it run every night:**

   ```sh
   sudo systemctl enable --now ck-git-hosting-backup.timer
   ```

5. **[Set up a second copy](#a-second-copy-in-another-place)**, and
   **[try a restore](#try-a-restore)**.

`ckgit-admin doctor` complains when no backup is configured, when the last one
failed or is too old, when it was never read back, and when the only copy is on
the disk with the repositories. `ckgit-admin backup status` shows the last
results and the backups that exist (`--json` for a program).

## What a scheduled backup does

Each backup is a directory named after its UTC time, such as
`20260105T013000Z`, and **complete by itself**: any of them can be read, copied,
checked, restored or deleted without the others. Files that did not change since
the previous backup are hard links to the files there, so a daily backup takes
only the space and time of what is new.

| Setting in `server.ini` | Default | Meaning |
| --- | --- | --- |
| `backup_root` | none | where the backups go; without it there are none |
| `backup_keep_daily` | `7` | the newest backup of this many days is kept |
| `backup_keep_weekly` | `4` | and the newest of this many calendar weeks |
| `backup_verify_days` | `7` | how often a backup is read back completely |
| `backup_max_age_hours` | `48` | the age at which the doctor calls the last backup too old |
| `backup_copy_to` | none | a second copy: a directory, or `USER@HOST:/DIRECTORY` |
| `backup_copy_key` | none | private SSH key for it |
| `backup_copy_port` | `22` | SSH port for it |

A run

- copies each project from one snapshot of its refs, without holding the server
  up, and adds at the end what was pushed meanwhile. The server's locks are held
  only while the last changes of its small files are collected;
- checks every Git object it copies, and that nothing a branch or tag needs is
  missing;
- reads the whole backup back when that is due, every byte and every object. A
  file that went bad on the backup disk is copied again for the new backup, and
  the doctor tells you to look at that disk;
- goes on when a project or a file of the state directory cannot be read: the rest
  is saved, the last good copy of what is missing moves on into the new backup,
  and the run counts as failed until the cause is gone;
- does the same for a project whose repository has
  [disappeared](#a-repository-has-disappeared) although nobody removed it with
  `remove-project`;
- removes expired backups. The newest one always stays;
- refuses to run when the repositories or the backup disk seem to be missing. An
  empty mount point is not taken for a server without projects or for a new
  backup disk. After you replaced the backup disk on purpose, run
  `ckgit-admin backup --config FILE --new-directory` once.

**The clock.** Backups are named after the time and removed for their age, and a
small computer without a battery can start with an old time. While a backup is
dated later than the clock, a run removes none, here or in the second copy; new
ones are made as usual. `ckgit-admin backup status` and the doctor tell you about
it. If the backups were made while the clock was ahead, they get the right dates
as soon as the system reports a synchronised clock. Where it cannot report that,
check the clock and run `ckgit-admin backup --config FILE --trust-clock` once. If
those backups are of more days than have passed since the one before them, they
stay as they are; give them other names by hand, or delete the ones you do not
need.

Only one run is active at a time. An interrupted one leaves nothing that looks
like a backup, and the next run cleans up after it.

`ckgit-admin backup --verify --config FILE` reads the newest backup and its
second copy back at once.

## A second copy in another place

Fire, theft and a broken power supply take both disks. `backup_copy_to` keeps the
same backups in another place: a directory on a further disk, or on another
machine that has an SSH server, a POSIX shell, `tar`, and `sha256sum` or `shasum`,
which includes most network storage devices. Only new files are sent, they are
read back there before the copy counts, and the same number of backups is kept.

For another machine, create a key for this purpose alone, and an account there
that can do nothing else of value:

```sh
sudo -u ckgit ssh-keygen -t ed25519 -N '' -C 'ck-git-hosting backup' -f /var/lib/ck-git-hosting/.ssh/backup_ed25519
# on the other machine, as that account:
mkdir -p ~/.ssh && chmod 0700 ~/.ssh
echo 'restrict ssh-ed25519 AAAA... ck-git-hosting backup' >>~/.ssh/authorized_keys
mkdir -m 0700 /volume1/ckgit-backup
```

Connect once by hand, compare the fingerprint of the host key with the one the
other machine shows, and accept it. The backup itself never accepts an unknown
or changed host key. It uses only the settings below and the known host keys of
the account, not its `~/.ssh/config`: name a machine that is reached through
another port there with `backup_copy_port`.

```sh
sudo -u ckgit ssh -i /var/lib/ck-git-hosting/.ssh/backup_ed25519 backup@nas.example true
```

```ini
backup_copy_to=backup@nas.example:/volume1/ckgit-backup
backup_copy_key=/var/lib/ck-git-hosting/.ssh/backup_ed25519
```

The next backup makes the first copy. Whoever takes over the server can use this
key to delete the second copy as well. If that matters to you, let the other
machine keep snapshots that this account cannot remove.

## What a backup contains, and what not

A backup contains

- `repositories/`: an independent bare repository for each project with every
  branch, tag and other ref and `HEAD`, and all objects they need. Empty
  repositories are included;
- `configs/`: the original Git configuration of each repository, for review;
- `state/`: the checkouts known to the server, the event log, CI definitions,
  runs, logs and artifacts, releases, and the settings of each project;
- `server/`: the configuration of the server itself, as far as the service
  account may read it: `server.ini`, `authorized_keys` and the other files beside
  it, and the sshd drop-in. `--no-server-config` leaves it out;
- `manifest.sha256`: the size and SHA-256 digest of every file. It detects
  damage; it is not a signature that proves who made the backup.

It does **not** contain

- the **host keys** of the server (`/etc/ssh/ssh_host_*`), which only root can
  read. Without them every client is warned after a restore that the server has
  changed. Keep a copy in a safe place, or confirm the new fingerprint once on
  each client;
- **private keys and tokens** of the server: everything in `state/secrets`, such
  as the settings for [messages](messages.md) with their passwords and the keys
  of mirrors, and the key for the second copy. They must not travel with a
  backup, and all of them can be made again. The backup keeps only their names
  (`server/credentials-left-out.txt`), and a restore lists the ones that are
  missing. A key file beside `server.ini` is left out for the same reason;
- published Pages sites and CI caches, which the next CI run makes again;
- the trash of removed projects, reflogs, and Git objects nothing refers to;
- what only describes this machine now, such as the state of running services,
  and work for other machines that still waits in `state/outbox`.

Backups hold everything you host, and configuration files may hold passwords.
They are private to the service account; keep every other copy private too.

The format is version 1 without `server/`, which servers since version 1.0 can
read, and version 2 with it.

## Try a restore

A backup that was never restored is a hope. This restores the newest one into a
scratch directory and touches nothing of the server:

```sh
sudo -u ckgit sh -c '
  set -e
  newest=$(ls -d /mnt/backup/ck-git-hosting/[0-9]*Z | tail -n 1)
  mkdir -m 0700 /mnt/backup/ck-git-hosting/restore-test /mnt/backup/ck-git-hosting/restore-test/state
  mkdir -m 0750 /mnt/backup/ck-git-hosting/restore-test/repos
  ckgit-admin restore-backup "$newest" --yes \
    --repo-root /mnt/backup/ck-git-hosting/restore-test/repos --state-root /mnt/backup/ck-git-hosting/restore-test/state
  git -C /mnt/backup/ck-git-hosting/restore-test/repos/PROJECT.git log -3 --oneline'
```

Remove `restore-test` afterwards.

## Restore a server

1. Install ck-git-hosting on the new machine and stop its services:

   ```sh
   sudo systemctl stop ck-git-hosting ck-ci-runner ck-pages ck-outbox
   ```

2. Bring the newest backup within reach of the `ckgit` account. If only the
   second copy survived, fetch it, for instance to a disk mounted at
   `/mnt/backup`:

   ```sh
   sudo install -d -o ckgit -g ckgit -m 0700 /mnt/backup/fetched
   ssh backup@nas.example 'tar -C /volume1/ckgit-backup -cf - 20260105T013000Z' |
     sudo -u ckgit tar -C /mnt/backup/fetched -xpf -
   ```

3. Compare `server/server.ini` from the backup with the one of the new machine,
   and take over what you need. Then restore:

   ```sh
   sudo -u ckgit ckgit-admin restore-backup /mnt/backup/fetched/20260105T013000Z \
     --config /etc/ck-git-hosting/server.ini --dry-run
   sudo -u ckgit ckgit-admin restore-backup /mnt/backup/fetched/20260105T013000Z \
     --config /etc/ck-git-hosting/server.ini --yes
   ```

4. Let your devices in again and start the services:

   ```sh
   sudo install -o root -g root -m 0644 /mnt/backup/fetched/20260105T013000Z/server/authorized_keys \
     /etc/ck-git-hosting/authorized_keys
   sudo systemctl start ck-git-hosting ck-ci-runner ck-pages ck-outbox
   sudo -u ckgit ckgit-admin doctor --config /etc/ck-git-hosting/server.ini
   ```

5. Put the host keys back, or remove the old one from each client with
   `ssh-keygen -R HOST` and confirm the new one. Set up again what the restore
   listed as missing from `state/secrets`, such as the
   [messages](messages.md#set-it-up). Make a new key for the second copy, and
   [one for each mirror](mirror-to-github.md#the-key).

The state directory must not hold records yet; what a service leaves there when
it runs for the first time does not matter. Otherwise the restore refuses and
names the first file that is in the way. Existing projects are never overwritten. `--dry-run` reads the whole backup and changes nothing. A restore
reads its own copy back completely before anything is installed. If installing
fails, what was installed is moved back out, and the message names where the
prepared data is; do not delete it before the server is back.

Restored repositories get the settings of a new hosted repository and the hooks
of this server. The original Git configuration, its remotes and hooks are not
activated; review `configs/PROJECT.config` if you need any of it. Instead of
`--config`, `--repo-root ROOT --state-root ROOT` names the destinations directly,
and `--hook-directory PATH` selects the hooks. The two roots must be separate
directories outside the backup, and may be on different filesystems.

### When a restore was interrupted

After a power cut or a closed terminal, run the same command with the same backup
again. It replaces what the interrupted run had installed, unless something
changed there since: then it names the project or file, and you decide what to
keep. A backup other than the first one is refused as long as parts of the first
are installed. If the repeated run fails, for example because the disk is full,
it can be repeated in the same way.

If the command says that a project exists already, although the first run was
interrupted, that run had finished its work. What it left behind is removed by
the next backup or check.

To begin from nothing instead, with the services stopped, remove

- the repositories of the backup from the repository root, and every directory
  there whose name begins with `.ckgit-recovery-`;
- everything in the state directory except `runtime`, `outbox` and `secrets`.

Directories named `.ckgit-retained-...` hold what was prepared when installing
failed for another reason. Nothing removes them but you.

## A single backup to a place of your choice

Before a risky change, or for a server without the daily backup:

```sh
sudo -u ckgit ckgit-admin backup --config /etc/ck-git-hosting/server.ini --output /mnt/backup/ck-git-hosting/before-upgrade --dry-run
sudo -u ckgit ckgit-admin backup --config /etc/ck-git-hosting/server.ini --output /mnt/backup/ck-git-hosting/before-upgrade --yes
sudo -u ckgit ckgit-admin verify-backup /mnt/backup/ck-git-hosting/before-upgrade
```

The output directory must not exist and must be outside the repository and state
roots. Without `--yes`, an interactive terminal asks for confirmation; elsewhere
only the plan is printed. `--dry-run` checks every repository without writing.
Such a backup is always read back completely, stops at the first project that
cannot be read, and is never removed by rotation.

Old histories can contain harmless flaws of form that Git reports today, such as
padded file modes. Here they stop the backup, the check and the restore until you
add `--allow-legacy-fsck`. The hash of every object and the links between them are
checked in any case. The scheduled backup always accepts such flaws.

## Is the server's own disk still good?

`ck-git-hosting-check.timer` is enabled by the installation. Each night it reads
some repositories back completely with `git fsck`, at the lowest priority and the
ones first that waited longest, for about an hour and a half. The doctor reports a
damaged repository, and one that was not looked at for a long time. Check at once
with:

```sh
sudo -u ckgit ckgit-admin check-repositories PROJECT --config /etc/ck-git-hosting/server.ini
```

When a repository is damaged, do not repair it in place. The previous backups
still have it: keep them (`sudo systemctl stop ck-git-hosting-backup.timer`), find
the newest good one with `ckgit-admin verify-backup`, look at the disk, and
restore.

## Delete a branch or tag, and get it back

Clients cannot delete anything on the server, so an accident on a laptop cannot
either. The administrator can:

```sh
sudo -u ckgit ckgit-admin delete-ref PROJECT --branch old-idea --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin deleted-refs PROJECT --config /etc/ck-git-hosting/server.ini
sudo -u ckgit ckgit-admin restore-ref PROJECT --branch old-idea --config /etc/ck-git-hosting/server.ini
```

The commits stay on the server for 90 days, hidden from clients, and are in every
backup made in that time. `restore-ref --as NAME` brings them back under another
name. The default branch cannot be deleted. With a tag, its CI release and the
files of that release are deleted, and those do not come back with the tag.
`delete-ref` shows its plan and asks; use `--yes` where there is no terminal.

## Recover a removed project

`remove-project` retains the Git repository in `.trash` and removes its metadata.
Like backup and restore, it previews its plan first and then asks for
confirmation on a terminal or `--yes`; redirected input without `--yes` only
previews. List trashed copies, then restore an entry by the exact displayed
name:

```sh
ckgit-admin trash list --config /etc/ck-git-hosting/server.ini
ckgit-admin restore-project PROJECT.git.TIMESTAMP --config /etc/ck-git-hosting/server.ini --dry-run
ckgit-admin restore-project PROJECT.git.TIMESTAMP --config /etc/ck-git-hosting/server.ini --yes
```

Use `--name OTHER-NAME` to restore under a different unused name. For an entry
whose name begins with a dash, put all options first and add `--` before the
entry. Recovery preserves the trash copy and restores Git only; deleted checkout
registrations and events stay deleted. The restored project uses fresh hosting
settings and the destination hooks, just like full restore. Clients can register
their existing paired checkouts again after confirming the restored project.

## A repository has disappeared

Only `remove-project` removes a project. When a repository is gone for another
reason, such as a stray `rm` or the repair of a file system, the server keeps
what it knows about the project: its checkouts, settings and events. The doctor,
`ckgit-admin backup status` and the [messages](messages.md) name the project, and
every new backup takes over its last good copy, so that it does not expire. Each
of these backups counts as failed until you decide.

Bring the project back from the newest backup that has it:

```sh
sudo -u ckgit ckgit-admin restore-project PROJECT --from /mnt/backup/ck-git-hosting/20260105T013000Z \
  --config /etc/ck-git-hosting/server.ini
```

This restores the Git repository; what the server still knows about the project
applies to it again. Pushes made after that backup are not in it: push them again
from a checkout. If the project was deleted on purpose, say so, and its metadata
and its copy in new backups are given up:

```sh
sudo -u ckgit ckgit-admin remove-project PROJECT --config /etc/ck-git-hosting/server.ini
```

## When the repositories are not where they were

When the disk with the repositories is not mounted, all of them seem to be gone.
The repository directory therefore carries an identity (`.ckgit-root`), and while
that identity is missing or another one, no backup is made and nothing is removed.
The doctor then says so. Mount the disk and everything is as before. If you moved
the repositories on purpose, tell the server:

```sh
sudo -u ckgit ckgit-admin adopt-repo-root --config /etc/ck-git-hosting/server.ini
```

It lists the projects that are missing there, and asks before it changes
anything. It deletes nothing: each missing project then counts as one whose
repository [has disappeared](#a-repository-has-disappeared).

The service units wait for the disks of `/var/lib/ck-git-hosting` and
`/srv/ck-git-hosting/repos`. If your roots or the backup are elsewhere, add their
paths in a drop-in, for instance with
`sudo systemctl edit ck-git-hosting-backup.service`:

```ini
[Unit]
RequiresMountsFor=/mnt/backup
```
