---
description: End-to-end walkthrough from a fresh Linux host to paired SSH access, your first published project, the web dashboard, CI, and later updates.
---
# Quickstart

This guide takes you from a fresh Linux server (such as a Raspberry Pi running
Debian or Raspberry Pi OS) to pushing your first repository and opening the
dashboard. It uses these names; replace them with yours:

| In this guide | Meaning |
|---|---|
| `192.168.1.50` | the server's address |
| `admin` | your ordinary login on the server, which may use `sudo` |
| `git-server` | a short name for the server, used on your workstation only |
| `laptop` | the client ID of your workstation: one per device, never shared |

## 1. Install the server

The packages run on Debian 12 or newer, Ubuntu 24.04 or newer, and Raspberry Pi
OS based on them, on `arm64` and `amd64`. Download `ck-git-hosting`, `ckgit`,
and `ckdocs` for your architecture (`dpkg --print-architecture`) from the
[release page](https://github.com/cklukas/ck-git-hosting/releases). For other
systems, see [Server installation](../operations/01-installation.md).

On the server:

```sh
sudo apt install ./ck-git-hosting_<version>_<arch>.deb
```

The package creates the `ckgit` account, `/srv/ck-git-hosting/repos`,
`/var/lib/ck-git-hosting/state`, and `/etc/ck-git-hosting/server.ini`, and
starts the services. Open `/etc/ck-git-hosting/server.ini` with `sudo` and an
editor, and set these two lines, which are there with a `#` in front:

```ini
http_port=8420
ssh_clone_target=ckgit@git-server
```

The first turns on the dashboard, which only the server itself can reach; the
second makes it show ready-to-paste clone commands. Check the file and restart
the daemon. On the server:

```sh
sudo ck-git-hostingd --config /etc/ck-git-hosting/server.ini --check
sudo systemctl restart ck-git-hosting.service
sudo systemctl status ck-git-hosting.service ck-ci-runner.service
```

## 2. Install `ckgit` on your workstation

- **macOS (Homebrew):**
  ```sh
  brew tap cklukas/ck-git-hosting https://github.com/cklukas/ck-git-hosting
  brew install ckgit
  ```
- **Debian/Ubuntu:** `sudo apt install ./ckgit_<version>_<arch>.deb`
- **Windows:** run `ckgit-<version>-windows-x64-setup.exe` from the release assets.

## 3. Pair your device's SSH key

`ckgit` never waits for a password or a passphrase, so it needs a key that SSH
can use on its own: one without a passphrase, or one held by your SSH agent.
Create a key for this device and copy its public half to the server. On your
workstation:

```sh
ssh-keygen -t ed25519 -N "" -C laptop -f ~/.ssh/id_ed25519_ckgit
scp ~/.ssh/id_ed25519_ckgit.pub admin@192.168.1.50:laptop.pub
```

Register the key. On the server, in the home directory of `admin`:

```sh
sudo ckgit-admin authorized-key --client-id laptop --public-key laptop.pub --install
```

The command adds the key, restricted to Git and `ckgit`, to the file SSH reads
for the `ckgit` account, and prints its fingerprint. `ssh-keygen -lf
~/.ssh/id_ed25519_ckgit.pub` on the workstation prints the same one.

Add a host entry to `~/.ssh/config` on your workstation:

```sshconfig
Host git-server
  HostName 192.168.1.50
  User ckgit
  IdentityFile ~/.ssh/id_ed25519_ckgit
  IdentitiesOnly yes
```

Now connect once. SSH may ask whether you trust the server's host key; compare
the fingerprint before you answer `yes`, because `ckgit` itself refuses a server
SSH does not know. On your workstation:

```sh
ssh git-server 'ckgit-rpc 1 ping'
```

It prints `ok`. If it says `Permission denied`, see
[Troubleshooting](troubleshooting.md#ssh-authentication-and-host-key-errors).

## 4. Configure and verify the client

The dashboard is reached through your ordinary login on the server, not through
the restricted `ckgit` account. That login must work without a password too;
`ssh-copy-id admin@192.168.1.50` sets it up if it does not. On your workstation:

```sh
ckgit setup --server ckgit@git-server --client-id laptop --web-host admin@192.168.1.50 --yes
ckgit doctor
```

`ckgit doctor` checks SSH connectivity to the restricted `ckgit` control
channel and verifies that your administrator login (`--web-host`) can reach the
loopback dashboard over an SSH tunnel.

## 5. Publish your first repository

On your workstation:

```sh
cd ~/code/my-project
ckgit publish --dry-run
ckgit publish --yes
```

`ckgit publish` creates the hosted bare repository on the server, adds the
`ckgit` remote, pushes your committed branches and tags, and registers the
local checkout. From any other paired device, run `ckgit projects` and
`ckgit clone my-project`.

## 6. Open the dashboard and enable CI

Open the dashboard over a temporary SSH tunnel; Ctrl+C closes it. On your
workstation:

```sh
ckgit web
```

To run CI on pushes, add a `.ckgit/ci.yml` file (see
[CI/CD setup](../operations/04-ci-cd.md)) and enable CI for the project. On the
server:

```sh
sudo -u ckgit ckgit-admin ci enable my-project --config /etc/ck-git-hosting/server.ini
```

After pushing a commit containing `.ckgit/ci.yml`, follow the run from your
workstation with `ckgit ci watch` or `ckgit open --ci`.

## Update later

Update the server first, then runners, then clients. Each step is the
installation again with the new files; settings, keys, and repositories stay:

| What | How |
|---|---|
| Server | `sudo apt install ./ck-git-hosting_<version>_<arch>.deb` |
| Linux runner | `sudo apt install ./ck-git-runner_<version>_<arch>.deb` |
| Client, macOS | `brew update && brew upgrade ckgit` |
| Client, Debian/Ubuntu | `sudo apt install ./ckgit_<version>_<arch>.deb` |
| Client, Windows | run the new `ckgit-<version>-windows-x64-setup.exe` |

`ckgit version` shows the version of the client and of every service on the
server. All 1.x versions work together; the
[update guide](../operations/01-installation.md#update) has the details.

## Next steps

- [Troubleshooting](troubleshooting.md)
- [Publish and sync](publish-and-sync.md)
- [Publish a project website (Pages)](../operations/pages-hosting.md)
- [Backup and recovery](../operations/03-backup-and-recovery.md)
