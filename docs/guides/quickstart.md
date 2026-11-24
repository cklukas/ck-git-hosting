---
description: End-to-end walkthrough from a fresh Linux host to paired SSH access, your first published project, the web dashboard, and CI.
---
# Quickstart

This guide takes you from a fresh Linux server (such as a Raspberry Pi running
Debian or Raspberry Pi OS) to pushing your first repository and opening the
dashboard.

## 1. Install the server

On Debian, Ubuntu, or Raspberry Pi OS, install the release `.deb` (see
[Packages and releases](../operations/02-packages-and-releases.md) or
[Server installation](../operations/01-installation.md)):

```sh
sudo apt install ./ck-git-hosting_<version>_<arch>.deb
sudo ck-git-hostingd --config /etc/ck-git-hosting/server.ini --check
sudo systemctl status ck-git-hosting.service ck-ci-runner.service
```

The package creates the `ckgit` account, `/srv/ck-git-hosting/repos`,
`/var/lib/ck-git-hosting/state`, and `/etc/ck-git-hosting/server.ini`.

Set `ssh_clone_target=ckgit@<server-host>` in `/etc/ck-git-hosting/server.ini`
so the dashboard displays ready-to-paste clone URLs, then restart the daemon:

```sh
sudo systemctl restart ck-git-hosting.service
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

Create a dedicated SSH key on your workstation (or reuse an existing one) and
add a host entry in `~/.ssh/config` so `ckgit` and Git reach the server cleanly:

```sshconfig
Host git-server
  HostName 192.168.1.50
  User ckgit
  IdentityFile ~/.ssh/id_ed25519_ckgit
  IdentitiesOnly yes
```

Copy `~/.ssh/id_ed25519_ckgit.pub` to the server and register it with
`ckgit-admin` (replace `laptop` with a unique client ID for this device):

```sh
sudo -u ckgit ckgit-admin authorized-key \
  --client-id laptop \
  --public-key /tmp/laptop.pub \
  --config /etc/ck-git-hosting/server.ini \
  | sudo tee -a /home/ckgit/.ssh/authorized_keys >/dev/null
```

Ensure the server's SSH host key is trusted on your workstation (`ssh-keyscan`
or an initial admin SSH login).

## 4. Configure and verify the client

```sh
ckgit setup --server ckgit@git-server --client-id laptop --web-host admin@192.168.1.50
ckgit doctor
```

`ckgit doctor` checks SSH connectivity to the restricted `ckgit` control
channel and verifies that your administrator login (`--web-host`) can reach the
loopback dashboard over an SSH tunnel.

## 5. Publish your first repository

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

Open the dashboard locally over a temporary SSH tunnel:

```sh
ckgit web
```

To run CI on pushes, enable CI for the project on the server and add a
`.ckgit/ci.yml` file (see [CI/CD setup](../operations/04-ci-cd.md)):

```sh
sudo -u ckgit ckgit-admin ci enable my-project --config /etc/ck-git-hosting/server.ini
```

After pushing a commit containing `.ckgit/ci.yml`, follow the run from your
workstation with `ckgit ci watch` or `ckgit open --ci`.

## Next steps

- [Troubleshooting](troubleshooting.md)
- [Publish and sync](publish-and-sync.md)
- [Publish a project website (Pages)](../operations/pages-hosting.md)
- [Backup and recovery](../operations/03-backup-and-recovery.md)
