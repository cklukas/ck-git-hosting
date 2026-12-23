---
description: Let the server tell you when a CI run fails, a backup is too old, or a disk fills up, through a program, ntfy, Slack, Discord, Mattermost or mail.
---
# Messages when something is wrong

The server can tell you when something needs attention, so you do not have to
look at the dashboard to find out:

- a CI run failed, and later that CI works again;
- a CI run is stuck or has waited for a long time, and why;
- a CI runner is away while jobs wait for it, or the results of a run could not
  be published;
- everything `ckgit-admin doctor` calls a warning or an error: a backup that
  failed or is too old, a disk that is nearly full, a service that does not
  answer, a weak power supply, damaged records, and so on.

You get **one** message when a problem starts, **one** when it is over, and a
reminder once a day while it lasts. Problems that are found together arrive in
one message. When you switch messages on, the problems that exist already come
in one summary, not one by one.

Nothing is sent until you configure it. Messages leave through a service of
their own, `ck-outboxd`: the dashboard service keeps its restriction to this
machine and never opens a connection to another one.

## What leaves your house

A message contains only this:

- what kind of problem it is, in a fixed sentence;
- the names of the project, the branch or tag, the job and the step, or of the
  CI runner that is away;
- when it began and when it ended;
- a link to the page of the CI run, if you set `dashboard_url`.

Log lines, commit messages, file names, mail addresses and the texts of errors
stay on the server, because those can hold anything. For such details use the
link or run `ckgit-admin doctor` on the server.

> [!WARNING]
> The setting `log_lines` changes that: it adds the last lines of a failed
> step's log to the message. A log can contain passwords, tokens and source
> code. Use it only when you trust everybody who can read the messages,
> including the company that delivers them.

Who learns what depends on the target you choose:

| Target | Who can read the message |
|---|---|
| a program of your own | whoever that program tells |
| ntfy on your own server | whoever can reach that server and knows the topic name or has the token |
| ntfy.sh | the operators of ntfy.sh, and **everybody who knows or guesses the topic name** |
| Slack, Discord | that company and all members of the channel |
| Mattermost | the operator of that server and all members of the channel |
| mail | the mail providers of the sender and of the recipient |

Project, branch, job and step names are part of every message. If such a name is
confidential, use a target in your own network or [mute the project](#settings).

## Set it up

### 1. Create the file

Addresses and tokens for messages work as passwords: whoever has them can write
to your channel or read your topic. They live in one file that only the service
account can read, `notify.ini` in the `secrets` directory of the server's state.
CI builds cannot see this directory, and it is not part of a backup.

```sh
sudo install -m 0600 -o ckgit -g ckgit /dev/null /var/lib/ck-git-hosting/state/secrets/notify.ini
sudoedit /var/lib/ck-git-hosting/state/secrets/notify.ini
```

If others can read the file, the server refuses it and says how to close it.

> [!NOTE]
> CI builds run as the same account as the service. Their sandbox hides the
> file. With `ci_allow_degraded=true` a build can run without the sandbox, and
> then it can read everything the service can, this file included.

### 2. Enter one target

Choose one of these. The name after `target` is yours; it appears in the
status and in error messages.

**ntfy** delivers to an app on your phone. Install the app, subscribe to a topic
with a long random name, and enter its address:

```ini
schema_version=1

[target phone]
type=ntfy
url=https://ntfy.sh/a-long-random-name-nobody-can-guess
```

For a topic with access control add a line `token=tk_...`. An ntfy server in
your own network works as well, for example `url=http://192.168.1.20:8090/git`.

**Slack**: create an app for your workspace, switch on *Incoming Webhooks*, add
one for a channel, and copy its address:

```ini
schema_version=1

[target team]
type=slack
url=https://hooks.slack.com/services/...
```

**Discord**: in the settings of a channel open *Integrations*, *Webhooks*,
create one and copy its address. Use `type=discord`. **Mattermost** has incoming
webhooks under *Integrations* too; use `type=mattermost`.

**Mail** goes through a mail program on the server. The server writes a complete
mail to its standard input; the program knows your mail account. `msmtp` is a
small one (`sudo apt install msmtp`):

```ini
schema_version=1

[target mail]
type=mail
command=/usr/bin/msmtp
argument=--file=/var/lib/ck-git-hosting/state/secrets/msmtprc
argument=--read-recipients
from=git@example.org
to=you@example.org
```

Put its configuration, with the password of the mail account, into the same
protected directory, with the same owner and mode as `notify.ini`. A
`sendmail` that relies on setuid or setgid, as Postfix and Exim do, cannot work
here: the service gives up the right to change its account.

**A program of your own** gets the message as [JSON](#the-json-message) on its
standard input:

```ini
schema_version=1

[target own]
type=command
command=/usr/local/bin/tell-me
argument=--loud
```

It runs as the service account, without a shell. It has 30 seconds and reports
success with exit status 0; what it leaves running in the background is not
waited for. What it prints is thrown away. Every user of the server can see the
arguments of a running program, so a password does not belong into an `argument`
but into a file that only `ckgit` can read.

The program has the rights of the service. It can write to a private `/tmp`,
which is emptied when the service stops, and to the records the service keeps
below `/var/lib/ck-git-hosting/state`: its queues (`outbox`), the settings and
the state of the mirrors (`projects`), the event log (`events`) and the version
that runs (`runtime`). Everything else is read-only for it, the repositories
too. Leave those records alone, and use only a program that you trust with them.
One that has to remember something needs a directory of its own that belongs to
`ckgit`; allow it with `sudo systemctl edit ck-outbox`:

```ini
[Service]
ReadWritePaths=/var/lib/tell-me
```

**Anything else on the web**: `type=json` sends the same JSON with `POST` to
`url`; `token=...` becomes the header `Authorization: Bearer ...`.

You can have up to 16 targets in one file. Every message goes to each of them.

### 3. Start the service and send a test

```sh
sudo systemctl restart ck-outbox
sudo -u ckgit ckgit-admin notify test --config /etc/ck-git-hosting/server.ini
```

The command waits for the result and prints one line per target:

```text
phone: delivered
team: failed: it answered with HTTP status 404 and refused the message
```

`ck-outbox.service` is enabled by the installation and stays off as long as
there is neither a `notify.ini` nor a [mirror](mirror-to-github.md). After the first start it reads the file again for
every message, so later corrections need no restart.

## Settings

Settings for all targets go into a section `[messages]` of `notify.ini`. All of
them are optional; `server.ini` has none for messages.

```ini
[messages]
dashboard_url=https://git.example.lan
ci_branches=default
mute_projects=playground,old-site
```

| Setting | Default | Meaning |
|---|---|---|
| `dashboard_url` | none | the address of your dashboard; adds links to messages |
| `ci_branches` | `default` | `default` reports failed runs of the default branch, of tags, and scheduled runs; `all` reports every branch |
| `mute_projects` | none | projects whose CI is not reported, separated by commas; damage to their repositories still is |
| `ignore` | none | [kinds of problems](#kinds-of-problems) that are not reported, separated by commas |
| `remind_hours` | `24` | hours between reminders, at least 24; `0` switches them off |
| `waiting_minutes` | `60` | how long a CI run may wait or stand still before it is reported; `0` never reports it |
| `check_minutes` | `10` | how often the server looks at itself |
| `log_lines` | `0` | lines of a failed step's log in the message, at most 50; read the [warning](#what-leaves-your-house) first |

If a problem is a decision of yours, for example a server without a backup, put
its kind into `ignore`; otherwise you are reminded of it every day.

A failed CI run is told at once. Everything else has to last for two minutes
first, so a restart of a service is no problem, and has to stay away for a
quarter of an hour before it counts as over. If it keeps coming back, that time
doubles, so that you do not get a message for every turn.

Cancelled and superseded runs are not failures. A branch that keeps failing is
one problem, however many runs fail.

### Kinds of problems

These are the names for `ignore`, and `kind` in the [JSON message](#the-json-message):

| Kind | Problem |
|---|---|
| `ci-failed` | the newest finished run of a branch, or of the tags of a project, failed |
| `ci-stuck` | the runner of a job no longer reports, and no other one takes the job |
| `ci-waiting` | a run has waited longer than `waiting_minutes` |
| `ci-publish` | the results of a run could not be published |
| `runner-offline` | a runner is offline or disabled, and jobs wait for it |
| `runner-version` | a runner is older than the server |
| `ci-state`, `damaged-ci-records` | the records of the CI cannot be read, or damaged ones were set aside |
| `backup`, `backup-copy`, `backup-check` | the backup, its second copy, or the complete check of a backup failed or is too old |
| `backup-clock` | the dates of the backups and the clock contradict each other, so none is removed |
| `backup-disk`, `backup-disk-full` | the backup is on the same disk as the projects or its disk is missing; its disk is nearly full |
| `disk` | a disk of the server is nearly full |
| `power`, `clock` | low voltage or too much heat; a clock that is not synchronised |
| `daemon`, `runner`, `pages`, `services` | a service of the server does not run or runs an old version |
| `damaged-repository`, `integrity` | Git found damage in a repository; the repositories were not checked for a long time |
| `default-branch`, `hooks`, `durability`, `repository-config` | a repository with an unusable default branch, a missing hook, or missing settings |
| `repositories`, `missing-repositories`, `state`, `damaged-records`, `config` | the directories, records or settings of the server cannot be used |
| `mirror` | a project could not be copied to its mirror |
| `messages` | one of the targets cannot be reached |

## When messages do not arrive

```sh
sudo -u ckgit ckgit-admin notify status --config /etc/ck-git-hosting/server.ini
```

shows for each target when a message was delivered last, what is waiting and
why, and which problems are open. `--json` prints the same for programs.

A message that cannot be delivered is tried again, first after half a minute,
then with growing pauses up to an hour, for about three days. What comes up
meanwhile joins it: when the target is back, it gets one message that says how
things are. The three days begin again with whatever joins, so a new problem
never depends on the last few attempts for an old one. When they end without
success, the message is dropped, and the next daily reminder tells you what
still lasts. After you corrected `notify.ini`, everything that waits is tried
again at once.

`ckgit-admin doctor` reports a target that has failed for more than 15 minutes,
and so do the messages to your other targets. A second target of another kind
therefore also tells you when the first one breaks.

The errors never show an address or a token, so you can pass them on.

- **`it answered with HTTP status 404 and refused the message`**: the address is
  wrong or the webhook was deleted.
- **`it answered with HTTP status 307, a redirect`**: enter the address it
  redirects to. Redirects are not followed, because the message and the token
  would go to a server you did not name.
- **`an address outside the private network needs https://`**: a message is sent
  without encryption only to this machine and to private networks.
- **`its certificate is not trusted`**: install the certificate authority of
  your server with `update-ca-certificates`.
- **`its command ended with status N`**: run the program by hand, as the service
  account, to see what it prints: `sudo -u ckgit /path/to/program </dev/null`.

## The JSON message

Programs and `type=json` get one object per message:

```json
{
  "schema_version": 1,
  "source": "ck-git-hosting",
  "title": "CI failed for demo on main",
  "text": "Job build, step unit tests\nSince 2026-12-23 10:00 CET",
  "priority": "high",
  "time": "2026-12-23T09:00:04Z",
  "events": [
    {
      "change": "started",
      "kind": "ci-failed",
      "severity": "error",
      "title": "CI failed for demo on main",
      "detail": "Job build, step unit tests",
      "project": "demo",
      "branch": "main",
      "job": "build",
      "step": "unit tests",
      "link": "https://git.example.lan/project/demo/ci/...",
      "since": "2026-12-23T09:00:00Z"
    }
  ]
}
```

`title` and `text` are ready to show. `priority` is `high` for a new error, `low`
when everything in the message is over, else `default`. `change` is `started`,
`existing` (it was there before you added the target), `reminder`, `over` or
`test`. Fields without a value are left out; `until` appears when a problem is
over, `tag` in place of `branch` for a tag. New fields and new kinds can be added
in later versions.

In rare cases, when the power fails at the wrong moment, a message arrives
twice. None is lost that way.
