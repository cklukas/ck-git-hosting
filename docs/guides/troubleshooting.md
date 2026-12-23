---
description: Common issues and fixes for SSH pairing, pushes, tags, dashboard tunnels, CI sandboxes, Pages, and local ckdocs search.
---
# Troubleshooting

## SSH authentication and host-key errors

- **`Permission denied (publickey)` from `ckgit doctor` or `ssh`:** The server
  does not find the key your device offers. The keys of the `ckgit` account are
  in `/etc/ck-git-hosting/authorized_keys`, owned by `root`; SSH does not look
  in a `.ssh` directory for this account. On the server, check that the key is
  there and that SSH reads that file:

  ```sh
  sudo ckgit-admin keys audit --authorized-keys /etc/ck-git-hosting/authorized_keys --config /etc/ck-git-hosting/server.ini
  sudo sshd -T -C user=ckgit,host=localhost,addr=127.0.0.1 | grep -i authorizedkeysfile
  ```

  A missing key is registered with
  [`ckgit-admin authorized-key --install`](../operations/01-installation.md#pair-a-device).
  If the second command names another file, the drop-in
  `/etc/ssh/sshd_config.d/ck-git-hosting.conf` is missing (look for a
  `.disabled` one beside it) or `/etc/ssh/sshd_config` does not include that
  directory. `journalctl -u ssh -n 50` shows why SSH refused a key; the usual
  reason is a file that others may write. If your workstation offers another key
  than you think, `ssh -v git-server` lists them.
- **Host key verification failed:** `ckgit` invokes SSH in batch mode and never
  auto-accepts unknown host keys. Trust the server key once in
  `~/.ssh/known_hosts` (for example with `ssh-keyscan <host> >> ~/.ssh/known_hosts`,
  verifying the fingerprint against the server).
- **Dashboard tunnel fails while Git works:** `ckgit web` and `ckgit doctor`
  open an SSH port forward using `web_host` (your normal admin SSH account,
  **not** the restricted `ckgit` account, which forbids port forwarding). Confirm
  `ssh -N -L 8420:127.0.0.1:8420 <web_host>` works and matches `http_port` in
  `/etc/ck-git-hosting/server.ini`.

## Remote tag or branch deletion refused (`receive.denyDeletes`)

Every hosted repository sets `receive.denyDeletes=true` and
`receive.denyNonFastForwards=true` by default so an accidental `git push --delete`
or force-push cannot erase server history or releases.

- To delete a tag or branch intentionally, use the administrator command on the
  server. It keeps the commits for 90 days, so a mistake can be undone:

  ```sh
  sudo -u ckgit ckgit-admin delete-ref PROJECT --branch NAME --config /etc/ck-git-hosting/server.ini
  sudo -u ckgit ckgit-admin restore-ref PROJECT --branch NAME --config /etc/ck-git-hosting/server.ini
  ```

  `--tag NAME` instead of `--branch NAME` deletes a tag together with its CI
  release. Do not delete refs with Git itself in the hosted repository: nothing
  would keep the commits, and the event log and the releases would not know. See
  [Delete a branch or tag](../operations/03-backup-and-recovery.md#delete-a-branch-or-tag-and-get-it-back).
- For diverged local branches during `ckgit sync`, rebase or merge locally
  first (`ckgit fetch`, inspect `git log --oneline --graph --all`, resolve the
  divergence, then run `ckgit sync` again).

## `ck-pages.service` is inactive or refuses to start

`ck-pagesd` stays inactive until both `pages_root` and `pages_http_port` are
configured in `/etc/ck-git-hosting/server.ini` and the service is enabled:

```sh
sudo ck-pagesd check --config /etc/ck-git-hosting/server.ini
sudo systemctl enable --now ck-pages.service
```

Check `journalctl -u ck-pages.service -n 50` if it still fails to bind — common
causes are a port conflict or wrong ownership/mode on `pages_root` (must be
owned by `ckgit`).

## `ck-outbox.service` is inactive

`ck-outboxd` does the server's work that reaches other machines. It stays
inactive until something is configured that sends anything, and says what it
found:

```sh
sudo -u ckgit ck-outboxd check --config /etc/ck-git-hosting/server.ini
sudo systemctl restart ck-outbox.service
```

Today that is `notify.ini`, the file that switches messages on. If it runs and
nothing arrives, see
[When messages do not arrive](../operations/messages.md#when-messages-do-not-arrive).

## CI runs report degraded mode or stay `Pending`

- **Degraded mode warning in CI logs:** Unprivileged Linux user namespaces are
  disabled or blocked by an LSM (`kernel.unprivileged_userns_clone=0` or
  AppArmor userns restriction). See
  [The sandbox and its requirements](../operations/ci-runner.md#the-sandbox-and-its-requirements).
- **Run stays `Pending` indefinitely:** Check that `ck-ci-runner.service` is
  active (`systemctl status ck-ci-runner.service`) and, for `version: 2`
  workflows with `runs_on:`, confirm a registered runner advertises every
  requested label (`ckgit-admin runner list --config /etc/ck-git-hosting/server.ini`).
  Unlabelled v1 workflows run only on POSIX/Linux runners, never Windows or
  macOS runners.
- **Step fails on network access:** CI sandboxes isolate networking to loopback
  by default. Either vendor/cache the inputs or enable `ci_allow_network=true`
  for trusted workloads (see [CI execution environment](../reference/ci-runtime.md#filesystem)).

## `ckdocs` search shows "Search index unavailable" over `file://`

When you open a built `public/index.html` directly from disk via `file://`,
browsers block `fetch("search-index.json")` under same-origin CORS rules. Use
either:

- `ckdocs serve --root .` for local preview with full search and live reload, or
- the **Site index** (`site-index.html`, linked in every page footer), which
  works offline over `file://` with zero JavaScript.
