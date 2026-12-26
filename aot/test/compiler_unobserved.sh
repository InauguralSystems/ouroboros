#!/bin/bash
# If a program asks the observer something, the VM follows every assignment in it.
# Mentioning `eval` is enough for that, and so is a question word used as a name
# (`why is "dict"`). The compiler did both without need, and that doubled its time
# (F-OURO-56). So the VM has to call each file of the compiler unobserved. A copy
# that does mention `eval` shows that this can fail.
set -uo pipefail
cd "$(dirname "$0")/.."
EIG="${EIGS:-../../EigenScript/src/eigenscript}"
T=$(mktemp -d /tmp/aot_unobserved.XXXXXX)
trap 'rm -rf "$T"' EXIT
echo 'print of 1' > "$T/one.eigs"
# What the VM says about the files it loads, each verdict once: "observed", "unobserved".
verdicts() {
    if ! EIGS_OBS_GATE_STATS=1 "$EIG" "$1" "$T/one.eigs" >/dev/null 2>"$T/said"; then
        echo "FAIL: compiler_unobserved ($EIG $1 in $PWD didn't work)" >&2
        grep -v '^obs-gate: ' "$T/said" | tail -5 >&2
        exit 1
    fi
    sed -n 's/^obs-gate: \([a-z]*\) <.*/\1/p' "$T/said" | sort -u | tr '\n' ' '
}
got=$(verdicts compile.eigs) || exit 1
if [ "$got" != "unobserved " ]; then
    echo "FAIL: compiler_unobserved (the VM's verdict on the compiler's files: '${got:-none}')"
    exit 1
fi
mkdir "$T/aot" && cp -r ../eigs.json ../src "$T/" &&
    { cat compile.eigs; printf 'define planted(x) as:\n    return eval of x\n'; } > "$T/aot/compile.eigs" || exit 1
got=$(verdicts "$T/aot/compile.eigs") || exit 1
if [ "$got" != "observed " ]; then
    echo "FAIL: compiler_unobserved (with an \`eval\` planted in the compiler: '${got:-none}')"
    exit 1
fi
echo "PASS: the compiler runs with the observer off"
