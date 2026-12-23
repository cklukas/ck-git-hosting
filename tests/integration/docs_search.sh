#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The full-text search of a built site, run with Node.js in place of a
# browser: ranking, typing errors, identifiers, accents and scripts without
# spaces on a small fixture, the search box itself, and, on this repository's
# own documentation, that every word of a page finds that page. Skipped where
# there is no Node.js; what the index holds is also a unit test.

set -eu

: "${CKDOCS:?CKDOCS must name the built ckdocs binary}"
[ -x "$CKDOCS" ] || { echo "CKDOCS=$CKDOCS is not executable" >&2; exit 1; }
node=${NODE:-$(command -v node || true)}
if [ -z "$node" ]; then
  echo "docs_search integration test skipped: no Node.js here"
  exit 0
fi

here=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$here/../.." && pwd)
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo "Approved temporary volume is unavailable" >&2; exit 1; }
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckdocs-search.XXXXXX")
trap 'status=$?; rm -rf "$test_root"; exit "$status"' EXIT
trap 'exit 1' HUP INT TERM

docs="$test_root/work/docs"
mkdir -p "$docs"
printf 'version: 1\nsite:\n  title: Fixture\nsearch: true\n' >"$test_root/work/ckdocs.yml"
printf '# Home\n\nThe start. This text names a backup, a backup and a backup.\n' >"$docs/README.md"
printf -- '---\ndescription: Keep a second copy.\n---\n# Backup\n\nRun it nightly.\n\n## Check\n\nThen verify it.\n\n## Restore\n\nA backup restores.\n\n## Four\n\nbackup\n\n## Five\n\nbackup\n' >"$docs/backup.md"
printf '# Rules\n\n## Retention\n\nThirty days. For problems see troubleshooting.\n' >"$docs/heading.md"
printf '# Words\n\nThe retention of things, the retention of others, networking here and networking there.\n' >"$docs/words.md"
printf -- '---\ntags: [Networking]\n---\n# Cables\n\nPlug it in.\n' >"$docs/tagged.md"
printf '# One\n\nThe quick brown fox jumps.\n' >"$docs/phrase.md"
printf '# Two\n\nBrown is quick here. A fox is quick and brown is a fox, the quick one, then brown.\n' >"$docs/scattered.md"
cat >"$docs/code.md" <<'MARKDOWN'
# Reference

The configuration has a site.url, which `--site-url` overrides. In C++ call

```cpp
auto text = readTreeFile(root); int max_item_count = 3; HTTPServer server; sha256(text);
```
MARKDOWN
cat >"$docs/languages.md" <<'MARKDOWN'
# Sprachen

Übersicht der Straße am Café, élève. Donau­dampf<wbr>schiff. Эльф живёт. Είναι εδώ.
東京都のサーバーを設定する。 ภาษาไทยเขียนติดกัน
MARKDOWN
{
  printf '# Long\n\n'
  count=0
  while [ "$count" -lt 80 ]; do printf 'Filler words go on and on here. '; count=$((count + 1)); done
  printf 'Then comes the needle in it. '
  while [ "$count" -lt 160 ]; do printf 'Filler words go on and on here. '; count=$((count + 1)); done
  printf '\n'
} >"$docs/long.md"
# Every way of writing that puts words on a page.
printf 'png' >"$docs/plot.png"
cat >"$docs/syntax.md" <<'MARKDOWN'
Underlined *chapter*
over two lines
====================

Bare https://example.test/bareaddress?query=term and mail@postoffice.test.

Underlined&nbsp;section &copy; Fr&eacute;d&eacute;ric
------------------------------------------------------

![Alternative words](plot.png "Tooltip"){width=300 caption="Captioned *figure* text &amp; more"}

<img src="plot.png" alt="Tagged picture" width="40"> A [reference link][label], [label][] and a note.[^n]

| Column | `piped\|cell` |
|---|---|
| Value | [inside](long.md) |

> [!TIP]
> Alerted reader

::: details Folded title
- [x] Ticked entry
:::

Defined term
: Its meaning, 𠀋𠀍𠀋 and 𐌰𐌱𐌲 beyond the basic plane.

[label]: phrase.md "A title"
[^n]: Footnoted remark.
MARKDOWN
number=1
while [ "$number" -le 60 ]; do
  printf '# Page %s\n\nA common word.\n' "$number" >"$docs/page-$number.md"
  number=$((number + 1))
done
printf -- '---\nsearch: false\n---\n# Quiet\n\nunfindable\n' >"$docs/quiet.md"
printf -- '---\nunlisted: true\n---\n# Hidden\n\nunfindable\n' >"$docs/unlisted.md"

"$CKDOCS" build --quiet --root "$test_root/work" --out "$test_root/site"
"$node" "$repo_root/tests/search/docs_search_test.mjs" cases "$test_root/site"
echo "docs_search fixture check passed"

# Two pages that are left out of the search on purpose.
rm "$test_root/site/quiet.html" "$test_root/site/unlisted.html"
"$CKDOCS" build --quiet --root "$repo_root" --out "$test_root/manual"
"$node" "$repo_root/tests/search/docs_search_test.mjs" coverage "$test_root/manual" "$test_root/site"
echo "docs_search integration test passed"
