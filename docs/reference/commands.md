---
description: Every ckgit, ckgit-admin, server, runner, and ckdocs command with its options and exit codes.
---
# Command-line reference

For guided examples, start with [client setup](../guides/client-setup.md) or [publishing a project](../guides/publish-and-sync.md).

## Commands

```text
ckgit --help
ckgit help publish
ckgit publish --help
ckgit checkout migrate -h
ckgit --version
ckgit version

ckgit setup [--server USER@HOST] [--client-id ID] [--display-name TEXT] [--scan-root PATH ...] [--remote-name NAME] [--public-path-mode basename|full] [--web-host HOST] [--remote-port PORT] [--git-program PATH] [--ssh-program PATH] [--yes] [--overwrite] [--dry-run]
ckgit doctor [--web-host HOST] [--remote-port PORT] [--timeout SECONDS] [--json]
ckgit projects [--json] [--uncloned] [--filter TEXT]
ckgit scan ROOT [ROOT ...]
ckgit scan --json ROOT [ROOT ...]
ckgit scan
ckgit config show
ckgit status [--repo PATH | --scan] [--verbose] [--json]
ckgit branches [--repo PATH] [--json]
ckgit clone NAME [DESTINATION]
ckgit clone --all --into DIR [--dry-run] [--yes]
ckgit clone --project NAME [--project NAME ...] --into DIR [--dry-run] [--yes]
ckgit fetch [--repo PATH | --project NAME | --all] [--branch NAME ...] [--no-tags] [--dry-run] [--verbose]
ckgit update [--repo PATH | --project NAME | --all] [--no-tags] [--dry-run] [--verbose]
ckgit create NAME [--default-branch BRANCH]
ckgit default-branch [--project NAME] [BRANCH] [--dry-run] [--yes]
ckgit publish [--name NAME] [--branch NAME ...] [--no-tags] [--replace-checkout] [--yes] [--dry-run] [--verbose] [REPOSITORY_OR_FOLDER]
ckgit register [--repo PATH] [--replace-checkout]
ckgit link NAME [REPOSITORY] [--replace-checkout] [--dry-run]
ckgit sync [--repo PATH | --scan] [--replace-checkout] [--dry-run] [--verbose] [--json]
ckgit checkout list [--scan] [--json] [NAME]
ckgit checkout set-canonical NAME PATH
ckgit checkout migrate [--dry-run]
ckgit checkout forget NAME [--dry-run] [--yes]
ckgit web [--config PATH] [--port PORT] [--remote-port PORT] [--project NAME] [--no-open] [ADMIN-HOST]
ckgit open [PATH | --commit REV | --ci | --run RUN] [--repo PATH] [--port PORT] [--remote-port PORT] [--no-open]
ckgit release list PROJECT [--json]
ckgit release download PROJECT [--tag TAG] [--asset NAME] [--into DIR | --output PATH]
ckgit ci status [--project NAME | --all [--enabled]] [--json]
ckgit ci list [--project NAME] [--limit N] [--json]
ckgit ci show RUN [--project NAME] [--job NAME] [--json]
ckgit ci log RUN [STEP] [--project NAME] [--job NAME] [--follow]
ckgit ci watch [RUN] [--project NAME] [--job NAME] [--interval SECONDS]
ckgit ci artifacts RUN [--project NAME] [--job NAME] [--json]
ckgit ci download RUN NAME [--project NAME] [--job NAME] [--into DIR]
ckgit ci cancel RUN [--project NAME] [--dry-run] [--yes]
ckgit ci lint [PATH] [--rev REV]
ckgit completion bash|zsh|fish|powershell

ckgit-admin create NAME --config SERVER-CONFIG [--default-branch BRANCH] [--hook-directory PATH] [--dry-run]
ckgit-admin default-branch NAME [BRANCH] --config SERVER-CONFIG [--dry-run]
ckgit-admin remove-project NAME --config SERVER-CONFIG [--control-socket PATH] [--dry-run] [--yes]
ckgit-admin backup --config SERVER-CONFIG [--verify] [--new-directory] [--trust-clock] [--no-server-config]
ckgit-admin backup status --config SERVER-CONFIG [--json]
ckgit-admin backup --output NEW-DIR --config SERVER-CONFIG [--no-server-config] [--allow-legacy-fsck] [--dry-run] [--yes]
ckgit-admin verify-backup BACKUP [--allow-legacy-fsck]
ckgit-admin restore-backup BACKUP --config SERVER-CONFIG [--allow-legacy-fsck] [--dry-run] [--yes]
ckgit-admin trash list --config SERVER-CONFIG [--json]
ckgit-admin trash purge [ENTRY | --all] [--older-than-days N] --config SERVER-CONFIG [--dry-run] [--yes]
ckgit-admin restore-project TRASH-ENTRY --config SERVER-CONFIG [--name NAME] [--allow-legacy-fsck] [--dry-run] [--yes]
ckgit-admin restore-project PROJECT --from BACKUP --config SERVER-CONFIG [--allow-legacy-fsck] [--dry-run] [--yes]
ckgit-admin delete-ref PROJECT (--branch NAME | --tag NAME) --config SERVER-CONFIG [--dry-run] [--yes]
ckgit-admin deleted-refs PROJECT --config SERVER-CONFIG [--json]
ckgit-admin restore-ref PROJECT (--branch NAME | --tag NAME) [--as NAME] --config SERVER-CONFIG
ckgit-admin check-repositories [PROJECT] --config SERVER-CONFIG [--minutes N]
ckgit-admin adopt-repo-root --config SERVER-CONFIG [--dry-run] [--yes]
ckgit-admin doctor --config SERVER-CONFIG [--json]
ckgit-admin notify test [--target NAME] --config SERVER-CONFIG
ckgit-admin notify status [--json] --config SERVER-CONFIG
ckgit-admin keys list|audit --authorized-keys FILE [--config SERVER-CONFIG] [--json]
ckgit-admin mirror add PROJECT ADDRESS --config SERVER-CONFIG [--branch NAME|PATTERN]... [--no-tags] [--mode push|manual] [--host-fingerprint SHA256:...] [--dry-run] [--yes]
ckgit-admin mirror change PROJECT --config SERVER-CONFIG [--address ADDRESS] [--add-branch NAME|PATTERN]... [--remove-branch NAME|PATTERN]... [--tags | --no-tags] [--mode push|manual] [--allow-rewrite BRANCH]... [--deny-rewrite BRANCH]... [--host-fingerprint SHA256:...] [--dry-run] [--yes]
ckgit-admin mirror push PROJECT --config SERVER-CONFIG [--dry-run] [--no-wait]
ckgit-admin mirror overwrite|delete PROJECT REF --config SERVER-CONFIG [--dry-run] [--no-wait] [--yes]
ckgit-admin mirror key PROJECT --config SERVER-CONFIG [--new [--yes]]
ckgit-admin mirror host-key PROJECT --config SERVER-CONFIG [--host-fingerprint SHA256:...] [--yes]
ckgit-admin mirror remove PROJECT --config SERVER-CONFIG [--yes]
ckgit-admin mirror list --config SERVER-CONFIG [--json]
ckgit-admin mirror status [PROJECT] --config SERVER-CONFIG [--json]
ckgit-admin authorized-key --client-id ID --public-key FILE [--install [--authorized-keys FILE]] [--config FILE] [--shell PATH] [--repo-root ROOT] [--control-socket PATH] [--state-root ROOT] [--runner [--runner-config FILE]]
ckgit-admin ci enable|disable|status NAME --config SERVER-CONFIG
ckgit-admin ci runs NAME --config SERVER-CONFIG [--json]
ckgit-admin ci log NAME RUN [STEP] [--job JOB] [--follow] --config SERVER-CONFIG
ckgit-admin ci cancel NAME RUN --config SERVER-CONFIG
ckgit-admin ci trigger NAME [--ref REF] --config SERVER-CONFIG
ckgit-admin ci rerun NAME RUN [--job JOB | --failed] --config SERVER-CONFIG
ckgit-admin ci prune [PROJECT | --all] [--keep-runs N] [--keep-days D] [--artifacts-only] [--dry-run] [--yes] --config SERVER-CONFIG
ckgit-admin ci dependencies request|check|register|list|approve|reject|revoke PROJECT [ARGS] --config SERVER-CONFIG
ckgit-admin runner add NAME --public-key FILE --config SERVER-CONFIG [--shell PATH] [--labels LABEL[,LABEL...]]
ckgit-admin runner labels NAME LABEL[,LABEL...]|- --config SERVER-CONFIG
ckgit-admin runner list [--json] | enable NAME | disable NAME | remove NAME --config SERVER-CONFIG
ckgit-admin runner macos-native ...
ck-git-hostingd --repo-root ROOT --control-socket PATH [--state-root ROOT] [--hook-directory PATH] [--http-port PORT] [--check]
ck-git-hostingd --config /etc/ck-git-hosting/server.ini [--check]
ck-git-shell --client-id ID --repo-root ROOT --control-socket PATH [--state-root ROOT] [--runner-config FILE [--runner-program PATH]]
ck-ci-runnerd serve --config /etc/ck-git-hosting/server.ini [--once]
ck-ci-runnerd gateway --config SERVER-CONFIG --runner NAME --command 'ckgit-runner 1|2|3 ...'
ck-git-runner serve --remote --config /etc/ck-git-hosting/runner.ini [--once]
ck-ci-runnerd check --config RUNNER.INI  # macOS and Windows runners
ck-git-runner register --server USER@HOST --name NAME [--config RUNNER-CONFIG] [--home DIR] [--account USER] [--force]
ck-pagesd serve --config /etc/ck-git-hosting/server.ini
ck-pagesd check --config /etc/ck-git-hosting/server.ini
ck-outboxd serve --config /etc/ck-git-hosting/server.ini [--once]
ck-outboxd check --config /etc/ck-git-hosting/server.ini

ckdocs build [--root DIR] [--source DIR] [--site-url URL] [--config FILE] [--ref-tree REF=DIR]... [--out DIR] [--clean] [--drafts] [--strict] [--quiet]
ckdocs check [--root DIR] [--source DIR] [--site-url URL] [--config FILE] [--ref-tree REF=DIR]... [--drafts] [--quiet]
ckdocs serve [--root DIR] [--source DIR] [--site-url URL] [--config FILE] [--ref-tree REF=DIR]... [--out DIR] [--port PORT] [--no-watch] [--drafts] [--quiet]
```

`--config` defaults to `~/.config/ck-git-hosting/client.ini` (or the
`XDG_CONFIG_HOME` equivalent) when that file exists, so daily commands need no
options at all. It may appear before or after a command, including `config
show`. Both `--option VALUE` and `--option=VALUE` are accepted. Use `--` before
a positional path that starts with a hyphen.

Every command and nested command supports `--help`, `-h`, and `ckgit help
COMMAND [SUBCOMMAND]`. Help explains its scope, defaults, effects, arguments,
options, examples, and exit codes. Help and `--version` work offline without a
configuration file. Argument errors name the problem and point to the relevant
help page. Completion uses the same command definitions; load it with
`source <(ckgit completion bash)`, after zsh's `compinit` with
`source <(ckgit completion zsh)`, in fish with `ckgit completion fish | source`,
or in PowerShell with
`ckgit completion powershell | Out-String | Invoke-Expression`.

`ckgit status` shows for each project what exists only on this device and what
the server has that the checkout lacks; the
[states and what needs attention](../guides/manage-checkouts.md#inspect-and-select-checkouts)
are part of its stable behaviour. `ckgit branches` lists every branch of one
checkout with the commits it is ahead or behind. Neither fetches or pushes. In
JSON, `relation` compares the exact tips (`equal`, `local-only`, `server-only`,
or `mismatched`), and `state`, `ahead`, and `behind` explain a mismatch; a number
that would need commits the checkout does not have is `null`. `--json` is available on `ckgit status`,
`ckgit branches`, `ckgit checkout list`, `ckgit sync --dry-run`, `ckgit doctor`,
`ckgit projects`, `ckgit scan`, `ckgit release list`, and the read-only
`ckgit ci` inspection subcommands, as well as `ckgit-admin doctor`,
`backup status`, `deleted-refs`, `keys list|audit`, `trash list`, `runner list`,
`notify status`, `mirror list`, `mirror status`, and `ci runs`.
`ckgit release download --output PATH` writes the verified tarball to an exact
destination path (mutually exclusive with `--into DIR`).

`ckgit-admin mirror` copies selected branches and tags of one project to another
Git server, such as GitHub. `status` exits with 0 whatever the state is; `push`,
`overwrite` and `delete` exit with 1 when the order was not carried out or a
branch or tag needs a decision. See
[Mirror a project to GitHub](../operations/mirror-to-github.md).

A project's default branch is the branch its hosted repository's `HEAD`
names: new clones check it out, CI workflows without `on:` build it, and ck-git
Pages publishes only from its builds. `create` and `publish` choose it once;
`ckgit default-branch` shows it for the paired project (or `--project NAME`),
and `ckgit default-branch BRANCH` previews and, after confirmation or `--yes`,
points it at another branch that already exists on the server. On the server,
`ckgit-admin default-branch NAME BRANCH` does the same as the service account.

`ckgit open` opens the dashboard page of the project the current checkout (or
`--repo PATH`) is paired with, through the same tunnel as `ckgit web`: the
overview, `PATH` (a file or folder of the checkout, at the current branch),
`--commit REV`, `--ci`, or `--run RUN`. It warns when a commit is in no
branch of the paired remote that the checkout knows of, since the dashboard
then has no page for it.

`ckgit-admin runner` manages the remote CI runners that share the server's CI
load ([Share CI load with remote runners](../operations/ci-remote-runners.md)):
`add` registers one and prints its restricted `authorized_keys` line, `disable`
drains it, `labels` sets the labels a workflow's `runs_on:` can ask for (`-`
clears them), `list` shows each runner's state, last contact, version, labels
and current job. `ck-git-runner` (from the `ck-git-runner` package) is the runner itself;
`ck-ci-runnerd gateway` is what a runner key's forced command runs on the
server.

`ckgit` exit codes are stable: `0` success, `1` error, `2` usage, `3` partial
result or attention needed, `4` when another sync or publish for the same
configuration holds the lock, and `5` when the run that `ckgit ci watch`
followed finished without success. Checkout selection, registration, linking,
and cloning share that lock when changing the same managed inventory.

An unknown command or option exits `2` and names the closest known one.
