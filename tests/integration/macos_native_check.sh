#!/bin/sh
# Unprivileged failure cases: check must not execute jobs or clean workspaces.
set -eu
[ "$#" = 1 ] || { echo 'Usage: macos_native_check.sh RUNNER' >&2; exit 1; }
runner=$1
: "${TMPDIR:?select an isolated test directory}"
task=$(mktemp -d "${TMPDIR%/}/ckgit-native-check.XXXXXXXX")
mkdir -m 700 "$task/work" "$task/tmp"
export TMPDIR="$task/tmp"
printf sentinel > "$task/work/sentinel"
cat > "$task/runner.ini" <<EOF
schema_version=1
server=diagnostic@example.invalid
name=check-test
ci_build_root=$task/work
ssh_program=/usr/bin/false
ci_allow_network=false
EOF
if "$runner" check --config "$task/runner.ini" >"$task/non-native.log" 2>&1; then
  echo 'check unexpectedly accepted non-native config' >&2; exit 1
fi
grep -q 'requires native macOS supervisor and protected SDK' "$task/non-native.log"
printf 'ci_macos_native_socket=%s\n' "$task/missing.sock" >> "$task/runner.ini"
if "$runner" check --config "$task/runner.ini" >"$task/no-sdk.log" 2>&1; then
  echo 'check unexpectedly accepted missing SDK guard' >&2; exit 1
fi
grep -q 'requires native macOS supervisor and protected SDK' "$task/no-sdk.log"
cat >> "$task/runner.ini" <<EOF
ci_macos_sdk_mount=/not-mounted
ci_macos_sdk_image=/not-an-image
ci_macos_sdk_sha256=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
EOF
if "$runner" check --config "$task/runner.ini" >"$task/unprotected.log" 2>&1; then
  echo 'check unexpectedly accepted unprotected guard config' >&2; exit 1
fi
grep -q 'configuration and ancestors must be root-owned and protected' "$task/unprotected.log"
# The service waits for what is missing, says so once, and ends when told to.
"$runner" serve --remote --config "$task/runner.ini" >"$task/serve.log" 2>&1 &
service=$!
tries=0
until grep -q 'not ready, waiting: .*root-owned and protected' "$task/serve.log"; do
  tries=$((tries + 1))
  if [ "$tries" -gt 600 ] || ! kill -0 "$service" 2>/dev/null; then
    cat "$task/serve.log" >&2; echo 'serve did not wait for what is missing' >&2; exit 1
  fi
  sleep 0.1
done
kill -TERM "$service"
wait "$service" || { cat "$task/serve.log" >&2; echo 'serve did not end cleanly while waiting' >&2; exit 1; }
[ "$(wc -l <"$task/serve.log")" -eq 1 ] || { cat "$task/serve.log" >&2; echo 'serve repeated its reason' >&2; exit 1; }
if "$runner" serve --remote --once --config "$task/runner.ini" >"$task/once.log" 2>&1; then
  echo 'serve --once unexpectedly accepted unprotected guard config' >&2; exit 1
fi
if "$runner" check >"$task/arguments.log" 2>&1; then
  echo 'check unexpectedly accepted missing arguments' >&2; exit 1
fi
[ "$(cat "$task/work/sentinel")" = sentinel ] || { echo 'check changed workspace' >&2; exit 1; }
echo 'PASS: native check rejects incomplete configurations without touching workspace'
