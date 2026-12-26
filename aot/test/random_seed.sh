#!/bin/bash
# EIGS_SEED_RANDOM=<integer> seeds the random numbers before a program starts, in the
# VM and in a compiled program. `corpus_diff.sh` needs that for programs that draw
# random numbers without a seed of their own (#340).
set -uo pipefail
cd "$(dirname "$0")/.."
EIG="${EIGS:-../../EigenScript/src/eigenscript}"
T=$(mktemp -d /tmp/aot_random_seed.XXXXXX)
trap 'rm -rf "$T"' EXIT
cat > "$T/draw.eigs" <<'EOF'
print of (random of null)
print of (random_int of [1, 1000000])
seed_random of 5
print of (random_int of [1, 1000000])
EOF
if ! bash build.sh "$T/draw.eigs" "$T/draw" > "$T/build.log" 2>&1; then
    echo "FAIL: random_seed (BUILD FAIL)"; tail -3 "$T/build.log"; exit 1
fi
# What a program prints with this seed, and its exit status.
draws() { local seed=$1; shift; EIGS_SEED_RANDOM=$seed timeout 60 "$@" 2>&1; echo "rc $?"; }
line() { printf '%s' "$1" | tr '\n' '|'; }
count=0
for seed in 1 42 -7 " 3" +4 4294967297 9223372036854775807 9223372036854775808 1x x; do
    vm=$(draws "$seed" "$EIG" "$T/draw.eigs"); aot=$(draws "$seed" "$T/draw"); count=$((count + 1))
    if [ "$vm" != "$aot" ]; then
        echo "FAIL: random_seed (EIGS_SEED_RANDOM='$seed': VM '$(line "$vm")' AOT '$(line "$aot")')"; exit 1
    fi
done
# The comparison says nothing if every seed draws the same numbers.
if [ "$(draws 1 "$T/draw")" = "$(draws 42 "$T/draw")" ]; then
    echo "FAIL: random_seed (1 and 42 draw the same numbers)"; exit 1
fi
# An empty value is no seed. What the program seeds itself stays the same.
vm=$(draws "" "$EIG" "$T/draw.eigs" | tail -2); aot=$(draws "" "$T/draw" | tail -2)
if [ "$vm" != "$aot" ]; then
    echo "FAIL: random_seed (empty EIGS_SEED_RANDOM: VM '$(line "$vm")' AOT '$(line "$aot")')"; exit 1
fi
echo "PASS: random_seed ($count values of EIGS_SEED_RANDOM)"
