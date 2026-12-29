#!/bin/bash
# Current trace tapes put a stream id in every L/A record. Prove the audit
# finds the planted name, and that an interleaved stream cannot donate its line.
set -eu
cd "$(dirname "$0")/.."
EIG="${EIGS:-../../EigenScript/src/eigenscript}"

check() {
    local tool=$1 expected=$2 unexpected=$3 out
    if ! out=$("$EIG" "$tool" test/t460_spec_audit.tape test/t460_spec_audit.dump 2>&1); then
        printf 'FAIL: %s did not run successfully\n%s\n' "$tool" "$out" >&2
        return 1
    fi
    grep -q '^# tape: .* (1 A-records, 1 names)$' <<< "$out" || return 1
    grep -Fxq "$expected" <<< "$out" || return 1
    ! grep -q "^$unexpected module planted " <<< "$out"
}

if check tools/spec_audit.eigs 'CONFIRMED module planted kind=double line=7 assigns=1' NOTAPE; then
    echo 'PASS: spec_audit reads v5+ stream-qualified A/L records'
else
    echo 'FAIL: spec_audit did not find the planted current-format name on its own stream line'
    exit 1
fi

# Plant the old parser back into a private copy. This is a product of the
# gate, never an input to a real run; the clean control above passed first.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
python3 - tools/spec_audit.eigs "$tmp/spec_audit.eigs" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1]).read_text()
old = '''            asp is index_of of [arest, " "]
            if asp > 0:
                astream is arest[:asp]
                apayload is arest[asp + 1:]
                eqp is index_of of [apayload, "="]
            else:
                eqp is 0 - 1'''
new = '''            astream is "0"
            apayload is arest
            eqp is index_of of [apayload, "="]'''
if p.count(old) != 1:
    raise SystemExit('fault anchor did not hit exactly one parser site')
Path(sys.argv[2]).write_text(p.replace(old, new))
PY
# The old parser reads "0 planted" as the name. A missing or broken
# program cannot establish that the planted name lost its tape record.
if check "$tmp/spec_audit.eigs" 'NOTAPE module planted kind=double (never assigned in the traced run)' CONFIRMED; then
    echo 'PASS: spec_audit gate rejects planted pre-v5 parser'
else
    echo 'FAIL: expected the pre-v5 parser to report NOTAPE for planted'
    exit 1
fi
