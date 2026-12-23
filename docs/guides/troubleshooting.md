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
- **`421 Misdirected Request` in the browser:** the server does not answer to the
  name in the address. If it should, for example behind a reverse proxy, add the
  name to the key the answer shows (`http_hosts` for the dashboard,
  `pages_http_hosts` for Pages) in `/etc/ck-git-hosting/server.ini` and restart
  the service.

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
- For a diverged local branch during `ckgit sync`, rebase or merge locally
  first (`ckgit fetch`, inspect `git log --oneline --graph --all`, resolve the
  divergence, then run `ckgit sync` again). Other branches and tags are uploaded
  meanwhile.
- A tag that names another object here than on the server is never replaced in
  either direction. If the server's tag is right, delete the local one
  (`git tag -d NAME`) and run `ckgit fetch`; otherwise publish yours under a new
  name.

## The server cannot be reached

`ckgit status`, `sync`, `fetch`, and `update` try to connect once, not once per
project, and then stop with the reason SSH gave. `status` still shows
uncommitted work on this device. Nothing is changed. Run `ckgit doctor`; when it
succeeds, run the command again. When the server disappears during a run, the
remaining projects are reported as not transferred without waiting for each.

## An upload would go to another address

Git can use one address for downloads and another for uploads. `ckgit` refuses to
upload then, because the server would not receive what `sync` reports as
uploaded; `ckgit status` shows it as soon as there is something to upload. Find
the setting, and remove it if it is not meant for this remote:

```sh
git config --show-origin --get-regexp 'pushurl|insteadof'
git config --unset-all remote.ckgit.pushurl
```

To upload to a second server as well, give it a remote of its own
(`git remote add mirror URL`) and push there with Git. `ckgit fetch` and
`ckgit update` keep working with a separate upload address.

## A project with this name already exists

`ckgit publish` never adds a repository to an existing project by itself. If the
folder is another clone of that project, for example from GitHub, run
`ckgit link NAME`; otherwise choose another name with `--name`. See
[Pair a clone that came from elsewhere](manage-checkouts.md#pair-a-clone-that-came-from-elsewhere).

## The client and the server have different versions

`ckgit doctor` and `ckgit version` say when the two releases differ. When the
client is older, other commands mention it at most once a day, on a terminal
only. The version comes from your own server; no other host is contacted. Older
clients and servers keep working together, but some commands need more
connections, and newer features are missing. [Install the current
package](../operations/02-packages-and-releases.md) to end the notice.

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

Two things need it: `notify.ini`, the file that switches messages on, and
[mirrors](../operations/mirror-to-github.md). If the service runs and a message
does not arrive, see
[When messages do not arrive](../operations/messages.md#when-messages-do-not-arrive).
For a mirror, `ckgit-admin mirror status PROJECT` says why and what to do.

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

## `ckdocs` search shows "Search index unavailable"

The page could not load the files in the site's `_ckdocs-search/` directory.
Check that:

- the whole output was published, that directory included (some hosts leave out
  names that begin with `_`; GitHub Pages does unless the site holds a
  `.nojekyll` file);
- a content security policy the web server sends allows `connect-src 'self'`;
- a page opened from the disk (`file://`) still has the site's other files
  beside it.

Until then, use:

- `ckdocs serve --root .` for a local preview with live reload, or
- the **Site index** (`site-index.html`, linked in every page footer), which
  works offline over `file://` with zero JavaScript.
