#!/bin/bash
# When the C stack runs out before the VM's limit of 4096 calls, a compiled program
# ends with the VM's error, not with a crash (#466). That takes a stack that can't
# grow: 4 MB, for frames of more than 20 KB.
set -uo pipefail
cd "$(dirname "$0")/.."
T=$(mktemp -d /tmp/aot_small_stack.XXXXXX)
trap 'rm -rf "$T"' EXIT
if ! bash build.sh test/t1118_deep_big_frames.eigs "$T/bin" > "$T/build.log" 2>&1; then
    echo 'FAIL: small_stack (BUILD FAIL)'
    tail -3 "$T/build.log"
    exit 1
fi
( ulimit -s 4096 && timeout 60 "$T/bin" ) > "$T/out" 2> "$T/err"
rc=$?
if [ "$rc" -ne 1 ] || [ -s "$T/out" ] || ! head -1 "$T/err" | grep -q '^Error .*: call stack overflow$'; then
    echo "FAIL: small_stack (rc=$rc, got '$(head -c 160 "$T/out" "$T/err" | tr '\n' '|')')"
    exit 1
fi
echo 'PASS: small_stack (a stack that runs out is an error, not a crash)'
