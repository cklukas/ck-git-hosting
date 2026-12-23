---
description: Publish a static site from a project's CI build and serve it to your LAN with ck-git Pages.
---
# Host project sites with Pages

## Pages

A build can publish a static site that anyone on the LAN can browse. Add a
top-level `pages:` block naming the directory to publish:

```text
version: 1
pages: { path: public }
jobs:
  - name: site
    steps:
      - run: make site        # writes ./public
```

The site is published from a **successful build of the repository's default
branch** — feature-branch and tag builds never replace it. Each publish is a new
versioned copy, and the newest `pages_keep_versions` are kept. A build never
replaces the site of a run that was queued after it, and a repeated run counts
as old as the one it repeats, so re-running an old build is safe for the live
site. To take back a bad deploy, revert the commit and push. Deleting the
project removes its sites.

> [!NOTE]
> To publish from another branch, make it the default branch with
> `ckgit default-branch BRANCH` (or `ckgit-admin default-branch NAME BRANCH` on
> the server). The live site stays as it is until the next successful build of
> the new default branch, so push to that branch afterwards.

If the steps pass but publishing the site fails — for example the site exceeds
the 8 GiB site limit — the **run is marked failed** (with the reason in its
detail) rather than reporting success while the live site silently stays on the
previous version. Keep generated caches (a Sphinx `.doctrees` directory, say)
out of the published directory so they do not count against the size limit.

Any tool that writes a plain directory of files works here. For a
Markdown-only project, `ckdocs` — this project's own dependency-free
documentation-site generator, which is what publishes this very site — needs
nothing beyond that directory and a `--strict` flag; see [Documentation sites
from Markdown](07-docs-sites.md) for the full guide and this repository's own
`.ckgit/ci.yml` for a complete worked step.

### Serving it on the intranet

Sites are served by a **separate process, `ck-pagesd`, on its own port** — a
different origin from the dashboard on purpose, because a site's own JavaScript
must never run on the dashboard's origin (that is exactly why GitHub uses
`github.io` and GitLab `*.gitlab.io`). Turn serving on:

1. Set `pages_root` and `pages_http_port` in `server.ini` (a fresh install
   already sets `pages_root`; just uncomment `pages_http_port`).
2. `sudo systemctl enable --now ck-pages.service`.

Then browse `http://<server>:<pages_http_port>/<project>/`. For a friendly name
with no DNS server, enable mDNS on the host (`sudo apt install avahi-daemon`)
and use `http://<host>.local:<pages_http_port>/<project>/` — that works on
macOS, Linux, and Windows 10+ (Android browsers are unreliable over mDNS; use
the IP there). `ck-pagesd` answers under every address and every name that only
your own network can define: IP addresses, names without a dot, and names under
`.local`, `.lan`, `.home`, `.home.arpa`, `.internal`, `.intranet`, `.corp`,
`.localdomain`, `.test`, and `.localhost`. It also answers under the name in
`pages_public_url`. Any other public domain name is refused with `421
Misdirected Request`, because anybody could point one at your server and read
the sites through the browser of someone in your network. If your router gives
the server such a name, list it:

```text
# /etc/ck-git-hosting/server.ini: comma-separated, without scheme or port
pages_http_hosts=rpi4.fritz.box,docs.example.org
```

True per-project subdomains (`http://<project>.pages.<host>/`)
need a LAN resolver with a wildcard entry, such as `dnsmasq`, and are a later
option — the port form needs no DNS at all.

`ck-pagesd` serves read-only static files across a 16-worker bounded thread
pool with HTTP/1.1 persistent connections (`keep-alive`, up to 64 requests per
connection with a 3-second idle timeout), 64 KiB chunked streaming, zero-copy
`HEAD` inspection, RFC 9110 single-range HTTP `Range` requests (`206 Partial
Content` / `416 Range Not Satisfiable` with `Accept-Ranges: bytes` for PDF
seeking and resumable downloads, and `If-Range`), strong `ETag` and `If-None-Match` (`304 Not
Modified`) revalidation, and immutable cache headers for content-hashed diagram
SVGs. If a project publishes a `404.html` file in its site root (up to 4 MiB),
`ck-pagesd` serves it with a `404 Not Found` status for missing paths under that
project. `POST` requests are refused with `405 Method Not Allowed`,
`Allow: GET, HEAD`, and `Connection: close`. It resolves each path without
following symlinks, and runs under a tight sandbox with no write access and no
access to the control socket, the repositories, or the metadata store. Firewall
`pages_http_port` to the intended subnet.

### Reverse-proxy TLS and LAN exposure

Keep `ck-git-hostingd` bound to `127.0.0.1` (accessed over `ckgit web` SSH
tunnels) unless you front it with an authenticating TLS reverse proxy on your
LAN/VPN; do **not** expose `ck-git-hostingd` directly on a public interface.

Hardened, ready-to-adapt reverse-proxy templates for both the dashboard
(`127.0.0.1:8420`, including unbuffered SSE log streaming and blocked public
`POST`) and Pages (`127.0.0.1:8421` on a separate origin) ship in the
repository at:

- `deploy/caddy/Caddyfile.example`
- `deploy/nginx/ck-git-hosting.conf.example`

The dashboard answers only to loopback names and to those in `http_hosts`. Both
templates forward the public name, so add it, then restart
`ck-git-hosting.service`:

```text
# /etc/ck-git-hosting/server.ini
http_hosts=git.example.lan
```

Readers who come through the proxy can browse everything but change nothing;
see [Host names and actions](../reference/dashboard.md#host-names-and-actions).

For HTTPS access to published Pages sites, terminate TLS in Caddy or nginx on
the server and proxy to `ck-pagesd`, then set `pages_public_url` in
`/etc/ck-git-hosting/server.ini` so dashboard links point at the HTTPS origin:

```text
# /etc/ck-git-hosting/server.ini
pages_http_port=8421
pages_public_url=https://pages.example.lan
```

Example Caddy site block:

```caddyfile
pages.example.lan {
  reverse_proxy 127.0.0.1:8421
}
```

Example nginx `location` block:

```nginx
server {
  listen 443 ssl http2;
  server_name pages.example.lan;
  location / {
    proxy_pass http://127.0.0.1:8421;
    proxy_set_header Host $host;
    proxy_set_header X-Forwarded-Proto $scheme;
  }
}
```

**Trust note:** a site's JavaScript is as trusted as whoever can push to the
project — it runs in the visitor's browser, the same property GitHub Pages has.
Serving it on its own origin protects the dashboard; it does not vet the site's
content. On a trusted-committer LAN this is the accepted trade.
