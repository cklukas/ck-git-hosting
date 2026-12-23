#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# What a remote CI runner stores on the server is private to the service
# account, whatever file mask the SSH server gives to a login.

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in "$test_root_parent"/*) ;; *) echo 'Explicit approved TMPDIR required' >&2; exit 1 ;; esac
: "${CK_GIT_SHELL:?CK_GIT_SHELL must point at ck-git-shell}"
test_root=$(mktemp -d "$test_root_parent/ckgw.XXXXXX")
trap 'rm -rf "$test_root"' EXIT HUP INT TERM

# Stands in for the gateway and says with which mask it was started.
printf '#!/bin/sh\numask\n' >"$test_root/gateway"
chmod 0755 "$test_root/gateway"
printf 'schema_version=1\n' >"$test_root/server.ini"
umask 0022
mask=$(SSH_ORIGINAL_COMMAND='ckgit-runner 1 hello 312e30' "$CK_GIT_SHELL" --client-id builder --repo-root "$test_root" \
  --control-socket "$test_root/s" --runner-config "$test_root/server.ini" --runner-program "$test_root/gateway")
case "$mask" in
  077 | 0077) ;;
  *) echo "runner gateway: started with the file mask $mask" >&2; exit 1 ;;
esac
echo 'runner gateway: all checks passed'
