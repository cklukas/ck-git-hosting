---
description: Turn a tag build into a durable release with downloadable packages, and list or download releases.
---
# Create and download releases

## Releases

Pushing a **tag** turns a build into a durable release — this is where v1
installers live. When a tag build's job declares `artifacts:`, those bundles are
stored under the tag and kept until the tag is deleted; they never expire and the
retention sweep never touches them. A tag triggers a release when it matches
`on: { tags: [...] }`, or always when the workflow omits `on:`.

- The **Releases** tab lists each tag newest-first, using the annotated tag's
  message as the release notes, with every asset's size, checksum, and a
  download link.
- A failed tag build publishes nothing.
- Deleting the tag on the server removes its release and every asset; deleting the project
  removes them too. Because hosted repositories enforce `receive.denyDeletes=true` to prevent
  accidental remote deletion over SSH, tag deletion is an administrator action on the server.

For an annotated tag, the release listing currently identifies the tag object
in its `commit` field; peel it with `git rev-parse TAG^{commit}` when the
underlying commit ID is needed.

```sh
git tag -a v1.0.0 -m 'Release 1.0'      # annotate for release notes
git push ckgit v1.0.0                   # build and publish the release (or: ckgit sync)
```

To remove a release tag on the server, with its release and every asset:

```sh
sudo -u ckgit ckgit-admin delete-ref myproject --tag v1.0.0 --config /etc/ck-git-hosting/server.ini
```

The tag itself can be brought back for 90 days with `ckgit-admin restore-ref`; the
release and its files cannot.

Download a release asset the same way as a CI artifact, on the server itself or
through the tunnel that `ckgit web` opens:

```text
curl -O http://127.0.0.1:<http_port>/project/myproject/releases/<tag>/<name>
```

Or from any paired device, without `curl` or a known `http_port`:

```text
ckgit release list myproject                       # tag, commit, assets, newest first
ckgit release list myproject --json                 # the same, as a versioned report
ckgit release download myproject --asset NAME        # newest release's asset -> ./NAME.tar
ckgit release download myproject --tag v1.0.0 --asset NAME --into /tmp
```

`release list` queries the same restricted SSH control channel as `refs` and
`refresh`. `release download` lists the same way, then opens a tunnel exactly
like `ckgit web` (the administrator's own SSH login; the restricted `ckgit`
transport account allows no forwarding) to fetch the asset, verifies its size
and checksum against the listing before writing anything, and closes the
tunnel. `--asset` is optional only when the release has exactly one asset.
`packaging/update-cli.sh` is a worked example: it updates a device's own
`ckgit` from this project's own self-hosted release, with no SSH login or
sudo access on the server at all.

### Deploying ck-git-hosting's own release

This project builds and packages itself through its own CI (`.ckgit/ci.yml`
at the repository root): a successful tag push combines the Linux `packages`
asset, which contains the server `.deb`, and the Windows
`windows-installers` asset, which contains the native installers and portable
ZIP. A release is published only after both jobs succeed. The packaged
`ck-git-hosting-deploy` command installs the server package and restarts its
services, with a health check and automatic rollback to the last healthy package:

```text
sudo ck-git-hosting-deploy --dry-run   # preview the newest release
sudo ck-git-hosting-deploy             # install it
sudo ck-git-hosting-deploy --tag v0.1.1
sudo ck-git-hosting-deploy --help      # every option, including --services,
                                        # --deploy-dir, --wait, --no-rollback
```

It reads `state_root`, `http_port`, and `pages_http_port` from
`/etc/ck-git-hosting/server.ini` (override with `--config`), verifies the
release asset's checksum from its own sidecar before installing anything,
refuses to run while a CI build is in progress (`--wait SECONDS` polls
instead of refusing immediately), and confirms every daemon reports the
release's commit before declaring success — not just that the services
restarted. The packaged deployment timer is disabled by default; enabling it
trusts tag publishers to trigger deployment. See
[Releases and deployment](05-releases-and-deploy.md) for deployment workflow
and rollback details, and [Packages, continuous integration, and releases](02-packages-and-releases.md)
for how the packages are built.
