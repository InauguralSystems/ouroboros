#!/bin/bash
# When the C stack runs out before the VM's limit of 4096 calls, a compiled program
# ends with the VM's error, not with a crash (#466). That takes a stack that can't
# grow: 4 MB, for frames of more than 20 KB. A much smaller one still has to do for
# a program that needs little, and what the program starts gets the same limit.
set -uo pipefail
cd "$(dirname "$0")/.."
T=$(mktemp -d /tmp/aot_small_stack.XXXXXX)
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: small_stack ($1)"; exit 1; }
build() {
    bash build.sh "$1" "$2" > "$T/build.log" 2>&1 || { tail -3 "$T/build.log"; fail 'BUILD FAIL'; }
}
build test/t1118_deep_big_frames.eigs "$T/bin"
( ulimit -s 4096 && timeout 60 "$T/bin" ) > "$T/out" 2> "$T/err"
rc=$?
if [ "$rc" -ne 1 ] || [ -s "$T/out" ] || ! head -1 "$T/err" | grep -q '^Error .*: call stack overflow$'; then
    fail "rc=$rc, got '$(head -c 160 "$T/out" "$T/err" | tr '\n' '|')'"
fi
cat > "$T/small.eigs" <<'EIGS'
define down(n) as:
    if n == 0:
        return 0
    return 1 + (down of (n - 1))
print of (down of 500)
print of (exec_capture of ["sh", "-c", "ulimit -s"])
EIGS
build "$T/small.eigs" "$T/small"
for kb in 256 2048; do
    got=$( (ulimit -s $kb && timeout 60 "$T/small") 2>&1 | head -c 160)
    [ "$got" = "500
[0, \"$kb\\n\"]" ] || fail "with $kb KB, got '$(echo "$got" | tr '\n' '|')'"
done
# A program without recursion keeps the stack as it is, and so do its threads, which
# start faster that way. A function that starts a thread, waits for one or uses a
# channel doesn't count as recursive.
cat > "$T/threads.eigs" <<'EIGS'
define pass_on(x) as:
    send of [c, x]
    send of [c, x]
    send of [c, x]
    return [recv of c, try_recv of c, recv_timeout of [c, 1000]]
define start(x) as:
    return thread_join of (spawn of [pass_on, x])
c is channel of 3
print of (thread_join of (spawn of [start, 7]))
print of (exec_capture of ["sh", "-c", "grep 'Max stack size' /proc/$PPID/limits"])
EIGS
build "$T/threads.eigs" "$T/threads"
got=$( (ulimit -S -s 4096 && timeout 60 "$T/threads") 2>&1 | head -c 400)
[[ $got == *'[[true, 7], [true, 7], [true, 7]]'*'Max stack size '*' 4194304 '* ]] || fail "threads: $got"
echo 'PASS: small_stack (a stack that runs out is an error, not a crash)'
