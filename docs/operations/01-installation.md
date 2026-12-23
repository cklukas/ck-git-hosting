---
description: Install the ck-git-hosting server on Debian, Ubuntu or a Raspberry Pi, pair devices, update server, runners and clients, and uninstall without losing repositories.
---
# Server installation and pairing

This guide covers the `ck-git-hosting` server on a Linux host with systemd:
installing it from source or a release archive, pairing device keys, updating,
and removing the product again without losing a repository.

On Debian 12 or newer, Ubuntu 24.04 or newer, and Raspberry Pi OS based on them,
[install the package](02-packages-and-releases.md#debian-and-raspberry-pi)
instead: it does what this installer does, and `apt` updates and removes it.
Everything from [Pair a device](#pair-a-device) on applies to both. Use one or
the other: the installer refuses to run while the package is installed.

## What the installer changes

`packaging/install.sh` prints every change first and applies nothing until
`--yes` is given or an interactive confirmation is answered. `--dry-run`
stops after the list.

| Path | Owner and mode | Purpose |
|---|---|---|
| `ckgit` system account | locked password, shell `/bin/sh` | runs the daemon, Git services, and the hook |
| `/usr/bin/ck-git-hostingd`, `ck-git-shell`, `ckgit-admin`, `ck-ci-runnerd`, `ck-pagesd`, `ck-outboxd`, `ck-git-hosting-deploy` | `root:root 0755` | server binaries |
| `/usr/lib/ck-git-hosting/hooks/post-receive` | `root:root 0755` | shared compiled receive hook |
| `/etc/ck-git-hosting/server.ini` | `root:ckgit 0640` | daemon configuration; kept on reinstall |
| `/etc/ck-git-hosting/authorized_keys` | `root:root 0644` | paired device keys; kept on reinstall |
| `/srv/ck-git-hosting/repos` | `ckgit:ckgit 0750` | bare repositories |
| `/var/lib/ck-git-hosting` | `ckgit:ckgit 0750` | service home |
| `/var/lib/ck-git-hosting/state` | `ckgit:ckgit 0700` | private checkout metadata, event log, and CI run records |
| `/var/lib/ck-git-hosting/state/outbox` | `ckgit:ckgit 0700` | queues of work that reaches other machines, and what came of it |
| `/var/lib/ck-git-hosting/state/secrets` | `ckgit:ckgit 0700` | addresses, tokens and mirror keys for other machines; hidden from CI builds and never part of a backup |
| `/var/lib/ck-git-hosting/ci-build` | `ckgit:ckgit 0700` | per-run CI scratch build root |
| `/var/lib/ck-git-hosting/ci-cache` | `ckgit:ckgit 0700` | persistent per-project build caches (see [04-ci-cd.md](04-ci-cd.md)) |
| `/var/lib/ck-git-hosting/pages` | `ckgit:ckgit 0700` | published Pages sites |
| `/etc/systemd/system/ck-git-hosting.service` | `root:root 0644` | hardened daemon unit |
| `/etc/systemd/system/ck-ci-runner.service` | `root:root 0644` | hardened CI runner unit (started only when CI is used) |
| `/etc/systemd/system/ck-pages.service` | `root:root 0644` | hardened Pages server unit; enabled like the other two, but stays inactive until `pages_http_port` is also set |
| `/etc/systemd/system/ck-outbox.service` | `root:root 0644` | hardened unit for outgoing work, the only server process that may open connections to other machines; enabled like the others, but stays inactive until something is configured that sends anything |
| `/etc/systemd/system/ck-git-hosting-check.service`, `.timer` | `root:root 0644` | reads the repositories back in turns, at night and with low priority; the timer is enabled |
| `/etc/systemd/system/ck-git-hosting-backup.service`, `.timer` | `root:root 0644` | the daily [backup](03-backup-and-recovery.md); the timer is not enabled, because the backup needs a place first |
| `/etc/ssh/sshd_config.d/ck-git-hosting.conf` | `root:root 0644` | `Match User ckgit` block |
| `/run/ck-git-hosting/control.sock` | created by the unit | same-user control socket |

The account keeps `/bin/sh` deliberately: sshd runs a forced command through
the account's shell, so `nologin` would break Git. The forced command and the
`restrict` option in every `authorized_keys` entry are what deny a shell, a
PTY, forwarding, and any command other than the documented Git and RPC forms.

The sshd drop-in moves the account's `AuthorizedKeysFile` to the root-owned
`/etc/ck-git-hosting/authorized_keys`, so a compromised daemon cannot add a
device key. The installer writes the drop-in only when `/etc/ssh/sshd_config`
includes `sshd_config.d`, validates the complete configuration with `sshd -t`,
takes the drop-in back if validation fails, and checks that SSH then reads that
file for the account. `--no-sshd` skips this step; add the `Match User ckgit`
block by hand in that case.

Every new file is first written beside the one it replaces. Only when all are
there, and the new daemon accepts the existing `server.ini`, are they renamed
into place and the services restarted. If anything fails, including a service
that does not stay up, the previous files are put back and the services
restarted with them.

## Install

Build on the target or copy a build directory for the same architecture:

```text
make BUILD_DIR=/path/to/build all
sudo sh packaging/install.sh --build-dir /path/to/build --dry-run
sudo sh packaging/install.sh --build-dir /path/to/build --yes
```

Options:

- `--http-port PORT` writes `http_port=PORT` into a new `server.ini`; the
  dashboard binds `127.0.0.1` only.
- `--no-service` installs the units without enabling, starting, or restarting
  them.
- `--staging DIR` lays out the same tree beneath `DIR` and skips the account,
  systemd, and sshd steps. The test suite uses this on a workstation.

The unit starts `ck-git-hostingd --config /etc/ck-git-hosting/server.ini`.
Check the effective configuration without opening a socket; the file is
readable only by root and the service account, so use `sudo`:

```text
sudo ck-git-hostingd --config /etc/ck-git-hosting/server.ini --check
```

`server.ini` is strict: `schema_version=1`, absolute `repo_root` and
`control_socket`, optional absolute `state_root` and `hook_directory`, and an
optional `http_port`, `http_hosts` (the names a reverse proxy forwards),
`http_public_actions` (`true` lets the CI buttons work through those names; the
proxy must then ask for a login) and `ssh_clone_target=user@host`. Unknown keys, relative paths, and duplicates are
rejected, and the daemon refuses to combine `--config` with individual path
options.

The CI runner and Pages server read further optional keys from the same file;
`--check` validates and echoes the daemon, Pages, and runner-label keys. A
fresh install sets `ci_build_root`. See the full key table, including
`pages_public_url`, in [Configure the runner](ci-runner.md#configure-the-runner).

`server.ini` has no keys for messages about failures. Their addresses and tokens
are secrets, so everything about them is in a file of its own that only the
service account can read: see [Messages when something is wrong](messages.md).

Validate the hardening profile on the target before relying on it:

```text
systemd-analyze verify /etc/systemd/system/ck-git-hosting.service
systemd-analyze security ck-git-hosting.service
journalctl -u ck-git-hosting.service -b
sudo -u ckgit ckgit-admin doctor --config /etc/ck-git-hosting/server.ini
```

`ckgit-admin doctor` looks for everything that can end or endanger the server and
says for each finding what to do:

- the configuration, ownership and private modes (`0700`/`0750`) of the
  directories, and whether the repositories are where the server expects them;
- whether the daemon, the CI runner and the Pages server answer and run the
  installed version;
- the last backup, its last complete check and its second copy
  ([Backup and recovery](03-backup-and-recovery.md));
- free space on every disk involved, in bytes, in percent and in files;
- each repository: a default branch that exists, the `post-receive` hook, the
  settings that bring a push to the disk before it is confirmed, and the result
  of its last integrity check;
- damaged records and projects without a repository;
- CI runs whose results cannot be published, that are stuck, or that have waited
  for more than an hour, runners that are away while a job waits for them, and
  runners older than the server;
- messages that cannot be sent;
- on a Raspberry Pi, too little power or throttling, now or since the last start,
  and on every Linux system a clock that is not synchronised.

The server can run this check by itself and
[tell you what it finds](messages.md).

It changes nothing and is quick, so it can run every few minutes. The exit code
is `0` when everything is fine, `1` when there are warnings, `3` when there are
errors, and `2` for wrong arguments. `--json` prints the findings for a program;
each has an `id` that stays the same between versions, a `severity` (`ok`,
`warn`, `error`), the `project` it is about if it is about one, a `message` and a
`remediation`.

The unit denies every address except localhost. If you front the dashboard or
Pages with HTTPS on a LAN or VPN, start from the hardened reverse-proxy
templates in `deploy/caddy/Caddyfile.example` or
`deploy/nginx/ck-git-hosting.conf.example` (which keep the dashboard and Pages
on separate origins, disable buffering on live CI SSE streams, and block public
`POST` requests). Add the dashboard's public name to `http_hosts` in
`server.ini`, or every request through the proxy is answered with `421`. To use
the CI buttons through the proxy, see
[Actions through a reverse proxy](../reference/dashboard.md#actions-through-a-reverse-proxy).
If a
LAN read-only dashboard is ever enabled directly without
a local proxy, adjust `IPAddressAllow` together with the daemon bind address in
the same change.

## Pair a device

On the device, create a dedicated key. Git and `ckgit` cannot ask for a
passphrase, so give it none or keep it in an SSH agent:

```sh
ssh-keygen -t ed25519 -N "" -C mac-studio -f ~/.ssh/ckgit
```

Copy `~/.ssh/ckgit.pub`, never the file without `.pub`, to the server as
`mac-studio.pub`, and register it there:

```sh
sudo ckgit-admin authorized-key --client-id mac-studio --public-key mac-studio.pub --install
```

This adds one restricted line to `/etc/ck-git-hosting/authorized_keys` and
prints where, with the key's fingerprint. It takes the paths in that line from
`/etc/ck-git-hosting/server.ini` (or another `--config FILE`), and replaces the
file in one step with its owner and mode kept. Registering the same key again
changes nothing; a key or client ID that another line already uses is refused.
Use one key per device; a client ID identifies the device in every event.

Without `--install` the command only prints the line, for scripts and other
setups, and never changes a file; `--authorized-keys FILE` names another file to
install into. The generated line is:

```text
restrict,command="/usr/bin/ck-git-shell --client-id mac-studio --repo-root /srv/ck-git-hosting/repos --control-socket /run/ck-git-hosting/control.sock --state-root /var/lib/ck-git-hosting/state" ssh-ed25519 AAAA... mac-studio
```

`ckgit-admin` accepts only a complete, plain, single-line public key of a
supported type, replaces the key comment with the client ID, and refuses a path
that could not be embedded verbatim inside the quoted command. To replace a
device's key, or to lock a device out, delete its line with an editor; the next
connection already obeys the change.

Verify from the device:

```text
ssh -i ~/.ssh/ckgit ckgit@server 'ckgit-rpc 1 ping'
ssh -i ~/.ssh/ckgit ckgit@server
```

The first command prints `ok`; the second must be denied because no shell is
allowed. Then configure the client with `server=ckgit@server` and the same
`client_id`.

To inspect or audit installed SSH keys against `/etc/ck-git-hosting/server.ini`
(checking `restrict`, forced command paths, duplicate client IDs, and runner
entries), run:

```text
sudo ckgit-admin keys list --authorized-keys /etc/ck-git-hosting/authorized_keys
sudo ckgit-admin keys audit --authorized-keys /etc/ck-git-hosting/authorized_keys \
  --config /etc/ck-git-hosting/server.ini
```

Both subcommands also accept `--json`; `keys audit` exits `1` when any warning
is reported. When reclaiming disk space from deleted projects, inspect and purge
retained trash entries with `ckgit-admin trash list` and
`ckgit-admin trash purge` (see [Manage projects](manage-projects.md) and
[Command-line reference](../reference/commands.md)).

## Open the dashboard

On a new workstation, `ckgit setup` guides configuration of the paired Git
account and a separate ordinary SSH login for the dashboard. The client ID
must match the ID used when authorizing that device's public key. For example:

```text
ckgit setup --server ckgit@main-host --client-id laptop --web-host main-host --yes
ckgit doctor
ckgit projects
mkdir -p ~/projects
ckgit clone --all --into ~/projects
```

Setup does not create or authorize keys. Doctor checks the restricted SSH
control connection and a real HTTP request through a temporary dashboard
tunnel, reporting connection failures separately. `setup --overwrite` is
required to edit an existing configuration; add `--dry-run` to preview it.

The dashboard is off until `server.ini` sets `http_port`, for example
`http_port=8420` (the installer writes it for `--http-port 8420`), and listens on
the server's loopback address only. Restart `ck-git-hosting.service` after
changing it. From a paired
workstation with a client configuration in place, one command opens it:

```text
ckgit web
```

It tunnels through your own administrator SSH login on the server host
(`web_host` in `client.ini`, falling back to the host part of `server=`, or an
explicit `ckgit web admin@host`),
prints `http://127.0.0.1:8420/`, opens the browser, and closes the tunnel when
you press Ctrl+C. Pass `--no-open` to only print the URL, `--port` to choose
the local port, and configure `web_port` or pass `--remote-port` when
`http_port` in `server.ini` is not 8420. The equivalent manual command is
`ssh -N -L 8420:127.0.0.1:8420 admin@host`.

The overview shows a brief **Clone this project** section. To display the normal
Git command beside `ckgit clone PROJECT`, configure the SSH destination that
visitors use in `/etc/ck-git-hosting/server.ini`, for example:

```ini
ssh_clone_target=ckgit@main-host
```

Restart the service after changing this value. The example produces
`git clone ckgit@main-host:PROJECT.git`; visitors need their SSH access and the `main-host`
alias configured already. A DNS hostname or IPv4 address also works. Use an SSH
alias for a custom port or IPv6 address. The daemon's equivalent explicit option
is `--ssh-clone-target ckgit@main-host`. The setting is optional: without it, the
overview shows setup guidance instead of guessing a Git URL from the browser's
HTTP address or a loopback tunnel.

## Update

Update the server first, then remote runners, then clients. `server.ini`,
`authorized_keys`, `runner.ini`, repositories, and state are kept, and a service
you disabled stays disabled. Back up first, as described in
[Backup and recovery](03-backup-and-recovery.md): an older version may not read
what a newer one has written.

| What | How |
|---|---|
| Server, package | `sudo apt install ./ck-git-hosting_<version>_<arch>.deb` |
| Server, source or release archive | build or unpack the new version and run `sudo sh packaging/install.sh --build-dir DIR --yes` again |
| Server, from its own releases | [`ck-git-hosting-deploy`](05-releases-and-deploy.md), by hand or on a timer, with automatic rollback |
| Linux runner | `sudo apt install ./ck-git-runner_<version>_<arch>.deb` |
| Windows runner | run the new `ck-git-runner-<version>-windows-x64-setup.exe` |
| Client, macOS | `brew update && brew upgrade ckgit` |
| Client, Debian/Ubuntu | `sudo apt install ./ckgit_<version>_<arch>.deb` |
| Client, Windows | run the new `ckgit-<version>-windows-x64-setup.exe` |
| Client, from your own server | `sh packaging/update-cli.sh` builds the newest release found there |
| `ckdocs` | comes with the Homebrew and Windows clients; on Debian/Ubuntu `sudo apt install ./ckdocs_<version>_<arch>.deb` |

All of these restart what they replace. A runner finishes or hands back its
current job when it is stopped. Afterwards, compare the versions:

```sh
ckgit version
```

It prints the client's version and, for the configured server, those of the
daemon and of the CI runner and Pages server if they run. On the server itself,
`ck-git-hostingd --version` and `dpkg -l 'ck*'` work too.

### Which versions work together

| Combination | Works |
|---|---|
| client and server, both 1.x | in any combination. A command the server is too old for fails with a message that says so; nothing else is affected |
| Linux or macOS runner and server, both 1.x | in any combination. A newer runner falls back to the older protocol of the server |
| Windows runner and server | with any server from 0.11 on; the runner refuses to take jobs from an older one, so update the server first |
| `ckdocs` | independent of all of them |
| server 1.x data opened by a newer 1.x server | yes; files of 1.0 are part of the tests |
| server data opened by an older server | not guaranteed; restore the backup made before the update |

## Uninstall

```text
sudo sh packaging/uninstall.sh --dry-run
sudo sh packaging/uninstall.sh --yes
```

By default this stops and removes the service, the binaries, the hook
directory, and the sshd drop-in, then validates and reloads sshd. Bare
repositories, `/etc/ck-git-hosting`, `/var/lib/ck-git-hosting`, and the
account stay in place and every repository remains usable with plain Git.
Removal of the remaining pieces requires an explicit flag each:
`--remove-state`, `--remove-repositories`, and `--remove-account`. The
configuration of a remote runner on the same machine is never removed.

A server installed from the package is removed with
`sudo apt remove ck-git-hosting`, which keeps the same things, or
`sudo apt purge ck-git-hosting`, which also deletes its configuration and state
but never a repository.
