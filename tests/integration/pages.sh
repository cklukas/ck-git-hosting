#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# End-to-end Pages: a CI-enabled push builds a static site, the runner publishes
# it, and the separate ck-pagesd serves it on its own port with traversal denied.

set -eu
. "$(dirname "$0")/stop_process.sh"

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckpages.XXXXXX")
pages_pid=''
cleanup() {
  stop_process "$pages_pid" || true
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM
fail() { echo "$1" >&2; exit 1; }

: "${CKGIT_ADMIN:?CKGIT_ADMIN must point at ckgit-admin}"
: "${CK_CI_RUNNER:?CK_CI_RUNNER must point at ck-ci-runnerd}"
: "${CK_PAGES:?CK_PAGES must point at ck-pagesd}"
: "${CKGIT_POST_RECEIVE:?CKGIT_POST_RECEIVE must point at the post-receive hook}"

repos="$test_root/repos"; state="$test_root/state"; build="$test_root/build"
pages="$test_root/pages"; work="$test_root/work"
mkdir -p "$repos" "$build" "$pages"
mkdir -p "$state"; chmod 700 "$state"

git -c init.defaultBranch=main init -q "$work"
mkdir -p "$work/.ckgit"
cat > "$work/.ckgit/ci.yml" <<'YML'
version: 1
pages: { path: public }
jobs:
  - name: site
    steps:
      - run: mkdir -p public/sub public/_ckdocs-mermaid && printf hello-pages > public/index.html && printf 'custom-missing-page' > public/404.html && printf body-css > public/style.css && printf sub-page > public/sub/index.html && printf '<svg/>' > public/_ckdocs-mermaid/deadbeef.svg && printf pngdata > 'public/photo (1).PNG' && printf cafe > 'public/café.html'
YML
git -C "$work" add -A
git -C "$work" -c user.email=t@example.invalid -c user.name=Test commit -q -m site
commit=$(git -C "$work" rev-parse HEAD)
git -C "$repos" -c init.defaultBranch=main init --bare -q demo.git
git -C "$work" push -q "$repos/demo.git" main

cat > "$test_root/server.ini" <<INI
schema_version=1
repo_root=$repos
control_socket=$test_root/control.sock
state_root=$state
ci_build_root=$build
ci_allow_degraded=true
pages_root=$pages
pages_http_port=0
INI

"$CKGIT_ADMIN" ci enable demo --config "$test_root/server.ini" >/dev/null || fail "ci enable failed"
printf '%s %s refs/heads/main\n' "$(printf '0%.0s' $(seq 1 40))" "$commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=demo \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "post-receive hook failed"
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once >/dev/null 2>&1 || fail "serve failed"
[ -f "$pages/demo/current" ] || fail "the site was not published"

"$CK_PAGES" serve --config "$test_root/server.ini" > "$test_root/pages.log" 2>&1 &
pages_pid=$!
attempt=0; port=''
while [ -z "$port" ]; do
  kill -0 "$pages_pid" 2>/dev/null || { cat "$test_root/pages.log" >&2; fail "ck-pagesd exited"; }
  # The log exists only once the background job opened it; under set -e a
  # failed read here would end the test silently.
  port=$(sed -n 's/^ck-pagesd: pages ready on \([0-9][0-9]*\)$/\1/p' "$test_root/pages.log" 2>/dev/null || true)
  attempt=$((attempt + 1)); [ "$attempt" -lt 100 ] || fail "ck-pagesd never became ready"
  [ -n "$port" ] || sleep .1
done
base="http://127.0.0.1:$port"

curl --path-as-is --max-time 4 --silent -o "$test_root/home.html" "$base/demo/" || fail "curl home"
grep -q "hello-pages" "$test_root/home.html" || { cat "$test_root/home.html"; fail "index.html was not served"; }
curl --path-as-is --max-time 4 --silent -o "$test_root/style.css" "$base/demo/style.css" || fail "curl css"
grep -q "body-css" "$test_root/style.css" || fail "a nested asset was not served"

code=$(curl --path-as-is --max-time 4 --silent -o /dev/null -w '%{http_code}' "$base/demo/../../../etc/hostname" || true)
[ "$code" = "404" ] || fail "a traversal request was not refused (got $code)"
code=$(curl --path-as-is --max-time 4 --silent -o /dev/null -w '%{http_code}' "$base/absent/" || true)
[ "$code" = "404" ] || fail "an unknown project was not a 404 (got $code)"

# WEB-03: trailing-slash redirects for /<project> and /<project>/sub.
curl --path-as-is --max-time 4 --silent -D "$test_root/redir1.hdr" -o /dev/null "$base/demo" || fail "curl redir1"
grep -q '^HTTP/1.1 308 ' "$test_root/redir1.hdr" || { cat "$test_root/redir1.hdr"; fail "/demo did not 308 redirect"; }
grep -iq '^Location: /demo/' "$test_root/redir1.hdr" || { cat "$test_root/redir1.hdr"; fail "/demo Location wrong"; }
curl --path-as-is --max-time 4 --silent -D "$test_root/redir2.hdr" -o /dev/null "$base/demo/sub" || fail "curl redir2"
grep -q '^HTTP/1.1 308 ' "$test_root/redir2.hdr" || { cat "$test_root/redir2.hdr"; fail "/demo/sub did not 308 redirect"; }
grep -iq '^Location: /demo/sub/' "$test_root/redir2.hdr" || { cat "$test_root/redir2.hdr"; fail "/demo/sub Location wrong"; }
curl --path-as-is --max-time 4 --silent -o "$test_root/sub.html" "$base/demo/sub/" || fail "curl sub"
grep -q "sub-page" "$test_root/sub.html" || fail "sub/index.html not served"

# WEB-02 & WEB-05: lowercase percent-encoding, sub-delims, and case-insensitive MIME.
curl --path-as-is --max-time 4 --silent -D "$test_root/png.hdr" -o "$test_root/png.bin" "$base/demo/photo%20(1).PNG" || fail "curl png"
grep -q '^HTTP/1.1 200 OK' "$test_root/png.hdr" || { cat "$test_root/png.hdr"; fail "percent-encoded sub-delim URL failed"; }
grep -iq '^Content-Type: image/png' "$test_root/png.hdr" || { cat "$test_root/png.hdr"; fail "uppercase .PNG MIME wrong"; }
curl --path-as-is --max-time 4 --silent -D "$test_root/utf8.hdr" -o "$test_root/utf8.html" "$base/demo/caf%c3%a9.html" || fail "curl utf8"
grep -q '^HTTP/1.1 200 OK' "$test_root/utf8.hdr" || { cat "$test_root/utf8.hdr"; fail "lowercase hex UTF-8 URL failed"; }
grep -q "cafe" "$test_root/utf8.html" || fail "lowercase hex UTF-8 body wrong"

# WEB-04: ckdocs Mermaid SVGs get immutable cache control.
curl --path-as-is --max-time 4 --silent -D "$test_root/svg.hdr" -o /dev/null "$base/demo/_ckdocs-mermaid/deadbeef.svg" || fail "curl svg"
grep -iq '^Cache-Control: public, max-age=31536000, immutable' "$test_root/svg.hdr" || { cat "$test_root/svg.hdr"; fail "mermaid SVG missing immutable cache header"; }

# WEB-07: RFC 9110 weak ETag 304, Allow on 405, and HTTP/1.0 support.
etag=$(awk -F': ' 'tolower($1)=="etag"{gsub(/\r/,"",$2); print $2}' "$test_root/svg.hdr")
[ -n "$etag" ] || fail "missing ETag header"
code=$(curl --path-as-is --max-time 4 --silent -H "If-None-Match: \"other\", W/$etag" -o /dev/null -w '%{http_code}' "$base/demo/_ckdocs-mermaid/deadbeef.svg" || true)
[ "$code" = "304" ] || fail "weak/list If-None-Match did not return 304 (got $code)"
curl --path-as-is --max-time 4 --silent -X POST -D "$test_root/post.hdr" -o /dev/null "$base/demo/" || true
grep -q '^HTTP/1.1 405 ' "$test_root/post.hdr" || { cat "$test_root/post.hdr"; fail "POST did not return 405"; }
grep -iq '^Allow: GET, HEAD' "$test_root/post.hdr" || { cat "$test_root/post.hdr"; fail "405 missing Allow header"; }
grep -iq '^Connection: close' "$test_root/post.hdr" || { cat "$test_root/post.hdr"; fail "405 did not force Connection: close"; }
post_then_get=$(curl --path-as-is --max-time 4 --silent -X POST -w '%{http_code}:%{num_connects} ' -o /dev/null "$base/demo/" --next -w '%{http_code}:%{num_connects}' -o "$test_root/after_post.html" "$base/demo/")
[ "$post_then_get" = "405:1 200:1" ] || fail "POST 405 reused keep-alive connection or broke following GET (got '$post_then_get')"
grep -q "hello-pages" "$test_root/after_post.html" || fail "GET after POST 405 returned wrong body"
code=$(curl --http1.0 --path-as-is --max-time 4 --silent -o /dev/null -w '%{http_code}' "$base/demo/" || true)
[ "$code" = "200" ] || fail "HTTP/1.0 request was rejected (got $code)"

# FEAT-05: HTTP Range (206 Partial Content / 416 Range Not Satisfiable), keep-alive, and custom 404.html.
curl --path-as-is --max-time 4 --silent -H 'Range: bytes=0-4' -D "$test_root/range206.hdr" -o "$test_root/range206.body" "$base/demo/" || fail "curl range 206"
grep -q '^HTTP/1.1 206 Partial Content' "$test_root/range206.hdr" || { cat "$test_root/range206.hdr"; fail "Range did not return 206"; }
grep -iq '^Content-Range: bytes 0-4/11' "$test_root/range206.hdr" || { cat "$test_root/range206.hdr"; fail "206 Content-Range wrong"; }
grep -iq '^Accept-Ranges: bytes' "$test_root/range206.hdr" || { cat "$test_root/range206.hdr"; fail "206 missing Accept-Ranges"; }
[ "$(cat "$test_root/range206.body")" = "hello" ] || fail "206 body wrong: $(cat "$test_root/range206.body")"

curl --path-as-is --max-time 4 --silent -H 'Range: bytes=99-120' -D "$test_root/range416.hdr" -o /dev/null "$base/demo/" || true
grep -q '^HTTP/1.1 416 Range Not Satisfiable' "$test_root/range416.hdr" || { cat "$test_root/range416.hdr"; fail "out-of-bounds Range did not return 416"; }
grep -iq '^Content-Range: bytes \*/11' "$test_root/range416.hdr" || { cat "$test_root/range416.hdr"; fail "416 Content-Range wrong"; }

curl --path-as-is --max-time 4 --silent -D "$test_root/c404.hdr" -o "$test_root/c404.body" "$base/demo/does-not-exist.html" || true
grep -q '^HTTP/1.1 404 Not Found' "$test_root/c404.hdr" || { cat "$test_root/c404.hdr"; fail "custom 404.html did not keep 404 status"; }
grep -q 'custom-missing-page' "$test_root/c404.body" || { cat "$test_root/c404.body"; fail "custom 404.html body not served"; }

# Keep-alive: two requests served over a single TCP connection (1 connect for the first, 0 new connects for the second).
ka_conn=$(curl --path-as-is --max-time 4 --silent -w '%{num_connects} ' -o /dev/null "$base/demo/" -o /dev/null "$base/demo/style.css")
[ "$ka_conn" = "1 0 " ] || fail "keep-alive did not reuse TCP connection (connects='$ka_conn')"

echo "pages integration OK"
