#!/bin/bash
# Filesystem paths are data in AOT_SCRIPT_DIR, never C syntax. Exercise both
# the executable punctuation from the original attack and ordinary pathname
# bytes that need escaping, then force runtime load_file resolution through
# the exact baked script directory by running each binary from /.
set -uo pipefail
cd "$(dirname "$0")/.."
T=$(mktemp -d /tmp/aot_path_macro.XXXXXX)
trap 'rm -rf "$T"' EXIT
fail=0

check_path() {
    local label="$1" dir="$2" bin="$T/$1.bin" log="$T/$1.build.log" got rc
    mkdir -p "$dir"
    printf 'eval of "load_file of \\"peer.eigs\\""\n' > "$dir/prog.eigs"
    printf 'print of "SAFE-PATH"\n' > "$dir/peer.eigs"
    if ! bash build.sh "$dir/prog.eigs" "$bin" >"$log" 2>&1; then
        echo "FAIL: path_macro_escape $label (BUILD FAIL)"
        tail -3 "$log"
        fail=1
        return
    fi
    got=$(cd / && timeout 60 "$bin" 2>&1); rc=$?
    if [ "$rc" -ne 0 ] || [ "$got" != "SAFE-PATH" ]; then
        echo "FAIL: path_macro_escape $label (rc=$rc, got '$(printf '%s' "$got" | tr '\n' '|')')"
        fail=1
    fi
}

attack_dir="$T/"'quote",system("printf AOT_PATH_INJECTED")," comma()'
odd_dir="$T/"$'quote" backslash\\ tab\t newline\n comma, parentheses()'
check_path attack "$attack_dir"
check_path odd-bytes "$odd_dir"

if [ "$fail" -eq 0 ]; then
    echo "PASS: path_macro_escape (C punctuation inert, escaped pathname bytes preserved)"
fi
exit "$fail"
