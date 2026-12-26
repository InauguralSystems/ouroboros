#!/usr/bin/env bash
# ouroboros behavioral-parity oracle.
#
# For every sample program, compile+run it with the self-hosted compiler
# (ouroboros.eigs) and run the same source through the C eigenscript directly.
# The two stdouts must be byte-identical — proof that the EigenScript-emitted
# bytecode means the same thing on the real VM as the C compiler's output.
set -uo pipefail
cd "$(dirname "$0")/.."
EIGS="${EIGS:-./eigs}"

# The oracle compares two stdouts. If the interpreter is missing, both are
# EMPTY and every comparison passes — 57 PASS lines on a fresh clone, because
# `./eigs` is a gitignored dev symlink. A parity suite that proves self-hosting
# by diffing silence against silence is the one failure mode that discredits
# every other number here, so make a missing interpreter a hard stop rather
# than a green run. (EigenScript has the upstream twin of this guard: test
# [99d], the #681 binary-fingerprint check.)
if ! command -v "$EIGS" >/dev/null 2>&1 && ! [ -x "$EIGS" ]; then
    echo "FATAL: EIGS is not executable: $EIGS" >&2
    echo "  ./eigs is a gitignored dev symlink; on a fresh clone either create it" >&2
    echo "  (ln -s ../EigenScript/src/eigenscript eigs) or run: EIGS=eigenscript $0" >&2
    exit 2
fi

fail=0
n=0
# Per-run temp dir: fixed /tmp/ouro_* paths collided when two runs overlapped
# (a stop gate in one worktree, a manual run in another) -- one run's rm -f
# deleted the other's reject case mid-flight.
OURO_TMP=$(mktemp -d "${TMPDIR:-/tmp}/ouro-run.XXXXXX") || { echo "FATAL: mktemp failed" >&2; exit 2; }
trap 'rm -rf "$OURO_TMP"' EXIT

# Parity contract (#101): the string compare alone is vacuous when the
# reference run itself dies — a program that errors on BOTH sides degrades to
# diffing pre-error stdout (or silence against silence) and stays green across
# pin bumps that break it. So the reference must exit 0 with nonempty stdout,
# and ouroboros must exit 0 too. Opt-out: an `_err.eigs` filename suffix
# declares the program errors at the current pin ON PURPOSE (same convention
# as aot/test/run.sh); there the contract inverts — both sides must DIE, and a
# reference that starts exiting 0 fails loudly so the exemption can't go stale.
echo "--- behavioral parity (self-hosted vs C evaluator) ---"
for prog in test/programs/*.eigs; do
  n=$((n+1))
  name="$(basename "$prog")"
  ref="$(timeout 120 "$EIGS" "$prog" 2>/dev/null)"; ref_rc=$?
  got="$(timeout 120 "$EIGS" ouroboros.eigs "$prog" 2>/dev/null)"; got_rc=$?
  # 124/137 = timeout kill; a HANG on either side fails by name (see
  # reject_one's incident: rc 124 is nonzero and read as a pass)
  if [ "$ref_rc" -eq 124 ] || [ "$ref_rc" -eq 137 ] || [ "$got_rc" -eq 124 ] || [ "$got_rc" -eq 137 ]; then
    echo "FAIL: $name HUNG (ref=$ref_rc got=$got_rc)"; fail=1; continue
  fi
  case "$name" in
    *_err.eigs)
      if [ "$ref_rc" -eq 0 ]; then
        echo "FAIL: $name (_err program but the C oracle exits 0 — the opt-out is stale; drop the suffix)"; fail=1; continue
      fi
      if [ "$got_rc" -eq 0 ]; then
        echo "FAIL: $name (C oracle errors rc=$ref_rc, ouroboros exits 0 — runs past the error)"; fail=1; continue
      fi
      ;;
    *)
      if [ "$ref_rc" -ne 0 ] || [ -z "$ref" ]; then
        echo "FAIL: $name (vacuous reference: rc=$ref_rc, stdout ${#ref} bytes — a parity claim needs a clean, nonempty reference; rename to *_err.eigs if it errors on purpose)"; fail=1; continue
      fi
      if [ "$got_rc" -ne 0 ]; then
        echo "FAIL: $name (reference exits 0, ouroboros rc=$got_rc)"; fail=1; continue
      fi
      ;;
  esac
  if [ "$ref" = "$got" ]; then
    echo "PASS: $name"
  else
    echo "FAIL: $name"
    echo "  C:         $(printf '%s' "$ref" | tr '\n' '|')"
    echo "  ouroboros: $(printf '%s' "$got" | tr '\n' '|')"
    fail=1
  fi
done

# Negative cases: the front-end must REJECT (not silently skip) input the C
# parser/lexer also rejects. (`+=`/bitwise `& | ^ ~ << >>` USED to be here, but
# they are now fully supported — see test/programs/bitwise_ops.eigs parity.)
# Both sides are checked: the C oracle must reject too, so a reject case can't
# silently rot into a valid program the front-end wrongly refuses.
echo "--- reject (front-end raises where the C parser/lexer raises) ---"
reject_one() {
  printf '%s\n' "$1" > "$OURO_TMP"/ouro_reject.eigs
  # timeout on BOTH invocations: a reject case that HANGS a parser must fail
  # the tier, not the suite. Round 49 found the frontend spinning forever on a
  # match block holding a non-case statement (the C parser's no-progress guard
  # was never mirrored) -- and this tier could not have registered that case
  # without hanging itself.
  # rc 124/137 is a TIMEOUT KILL, and it is nonzero -- the first version of
  # this timeout let a HANGING parser fall into the else-branch as "PASS:
  # rejected", so the hang case's own regression gate was green with the
  # no-progress guard reverted (proven by plant). A hang must FAIL BY NAME on
  # either arm; "rejected" means exited nonzero under its own power.
  timeout 20 "$EIGS" "$OURO_TMP"/ouro_reject.eigs >"$OURO_TMP"/reject-vm.log 2>&1; c_rc=$?
  timeout 20 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_reject.eigs >"$OURO_TMP"/reject-frontend.log 2>&1; f_rc=$?
  if [ "$c_rc" -eq 124 ] || [ "$c_rc" -eq 137 ]; then
    echo "FAIL: C oracle HUNG on [$(printf '%s' "$1" | tr '\n' ';')]"; fail=1
  elif [ "$f_rc" -eq 124 ] || [ "$f_rc" -eq 137 ]; then
    echo "FAIL: frontend HUNG on [$(printf '%s' "$1" | tr '\n' ';')]"; fail=1
  elif [ "$c_rc" -eq 0 ]; then
    echo "FAIL: C oracle accepted [$(printf '%s' "$1" | tr '\n' ';')] (reject case is stale)"; fail=1
  elif [ "$f_rc" -eq 0 ]; then
    echo "FAIL: accepted [$(printf '%s' "$1" | tr '\n' ';')] (should reject)"; fail=1
  elif [ "$#" -ge 2 ] && {
    ! head -n 1 "$OURO_TMP"/reject-vm.log | grep -Eq "line $2(:|$)" ||
    ! head -n 1 "$OURO_TMP"/reject-frontend.log | grep -Eq "line $2(:|$)"
  }; then
    echo "FAIL: expected rejection at line $2"
    head -n 1 "$OURO_TMP"/reject-vm.log "$OURO_TMP"/reject-frontend.log
    fail=1
  elif [ "$#" -ge 3 ] && {
    ! head -n 1 "$OURO_TMP"/reject-vm.log | grep -Fq "$3" ||
    ! head -n 1 "$OURO_TMP"/reject-frontend.log | grep -Fq "$3"
  }; then
    echo "FAIL: expected diagnostic containing '$3'"
    head -n 1 "$OURO_TMP"/reject-vm.log "$OURO_TMP"/reject-frontend.log
    fail=1
  else
    echo "PASS: rejected [$(printf '%s' "$1" | tr '\n' ';')]"
  fi
  rm -f "$OURO_TMP"/ouro_reject.eigs
}
# Round 47: the C lexer measures indent as spaces, then tabs, then trailing
# spaces, and STOPS (lexer.c:252-256) -- a tab after that run is inline
# whitespace, so TAB-SPACE-TAB indentation followed by a 9-space line is an
# "unexpected indent" to the oracle. The frontend counted space/tab in any
# order and silently ACCEPTED this program (rc 0, ran it), the exact
# over-acceptance rot this tier exists to catch -- and the tier only catches
# it now because the case is registered.
# Round 48: parser.c requires an indent after EVERY colon header; the
# frontend's "single-line block" arm parsed the NEXT LINE as the body instead,
# so both of these ran (rc 0) where the oracle dies "expected indent". The
# second is the worst shape: a SAME-INDENT line swallowed as the body of the
# `if` above it.
# Round 49: the no-progress guard (parser.c parse()/parse_block) -- a match
# block holding a non-case statement leaked a dedent nobody consumed, and the
# frontend spun FOREVER where the oracle exits rc 1. Registered only after
# reject_one grew its timeout; without one this line would hang the suite.
reject_one 'match 1:
	print of 1'
reject_one 'if 1 == 1:
print of 3'
reject_one 'if 1 == 1:
	if 1 == 1:
	print of 1'
reject_one 'if 1 == 1:
	 	print of 1
         print of 2
print of 3'
reject_one 'print of (3 @ 4)'
reject_one 'print of (3 ` 4)'
reject_one 'x is $5'
# v0.25.0 (upstream #378): hex is INTEGER-only and the prefix is decisive —
# hex-float forms and a bare 0x are loud parse errors on both sides.
reject_one 'x is 0x1p4'
reject_one 'x is 0x.8'
reject_one 'x is 0x'
# EigenScript#2692: report the literal at its original source location.
for literal in 0x10000000000000000 0x12345678901234567 0x1FFFFFFFFFFFFFFFF 0X00010000000000000000; do
    reject_one "x is $literal" 1:6 "hex integer exceeds 64 bits: $literal"
done
reject_one 'x is "ok"
print of f"{0x10000000000000000}"' 2:13 'hex integer exceeds 64 bits: 0x10000000000000000'
# Dot-postfix on num/str/list literals: the C parser rejects these at parse
# time (only [idx] postfix is allowed there); the front-end used to accept
# them and fail at runtime -- a silent parse-acceptance divergence (#57).
reject_one 'z is [10,20].x'
reject_one 'z is "ab".foo'
reject_one 'z is 5 .foo'
# Statement terminator (#326, v0.23.0 pin): leftover tokens after a simple
# statement are a parse error — "one statement per line".
reject_one 'x is 2 x is 3'
# v0.24.0: upstream #351 closed the dot-/index-assign terminator gap — these
# were the stmt_terminator_gap.eigs matched-bug canary until the pin moved.
reject_one 'd is {"k": 1}
d.k is 2 3'
reject_one 'l is [1]
l[0] is 8 9'
reject_one 'l is [1]
l[0] += 1 4'
# v0.43.0 pin (upstream #1102/#1110): `report` / `report_value` are RESERVED
# observer forms -- parse error E005 in every binding position and as a
# value, and `report of <non-identifier>` is E005 too. The frontend lexes
# them as their own token kind and mirrors parser.c's p_report_error arms.
# `define report(v)` was the observer_report_shadowed.eigs matched-bug canary
# (the half-shadow wart filed as EigenScript#1102); the pin decided the
# contract, so the canary became this reject case in the same bump.
reject_one 'define report(v) as:
    return "mine"'
reject_one 'report is 5' 1 'never as a binding'
reject_one 'report_value is 5'
reject_one 'report += 1'
reject_one 'local report is 1'
reject_one 'print of report'
reject_one 'define f(report) as:
    return 1'
reject_one 'f is (report_value) => 1'
reject_one 'for report in [1]:
    print of 1'
reject_one 'try:
    x is 1
catch report:
    print of 1'
reject_one '[report, b] is [1, 2]'
reject_one 'import report'
reject_one 'x is 1
print of (report of (x + 0))' 2 'requires a variable name operand'
reject_one 'x is 1
print of (report_value of 5)' 2 'requires a variable name operand'
reject_one 'd is {"a": 1}
print of (report of d.a)' 2 'requires a variable name operand'
# #1637 (EigenScript#1647): `true`/`false` are keywords -- never a binding
# name, and like `null` a literal primary that takes no postfix.
reject_one 'true is 5'
reject_one 'local false is 3'
reject_one 'define true as:
    return 1'
reject_one 'for false in [1]:
    print of 1'
reject_one 'print of true[0]'
reject_one 'x is true.y'
reject_one 'print of (report of converged)'
# Unknown escapes, including a backslash immediately followed by a newline,
# are lexer errors (EigenScript#2108).
reject_one 'print of "plain\q"'
reject_one 'print of "plain\u"'
reject_one 'print of "plain\
continued"'
reject_one 'print of f"fstr\q"'
reject_one 'print of f"fstr\u"'
reject_one 'print of f"fstr\
continued"'
# Byte escapes require two hex digits and Unicode escapes a scalar.
for escape in '\x4' '\xg0' '\u{}' '\u{D800}' '\u{DFFF}' '\u{110000}' '\u{123' '\u{ffg}'; do
    reject_one "print of \"$escape\""
    reject_one "print of f\"$escape\""
done
# Preserve the outer source position through both levels of interpolation.
# The preceding multibyte character makes a character-based column wrong.
reject_one 'x is "ok"
print of f"é{f"code {len of "\x0"}"}"' 2:31
# EigenScript#1908: every source binder reserves __name__ forms as E006.
reject_one 'f is (__lambda__) => __lambda__'
reject_one 'x is [v for __comp__ in [1]]'
reject_one 'define __function__ as:
    return 1'
reject_one 'define f(__parameter__) as:
    return __parameter__'
reject_one 'try:
    print of 1
catch __error__:
    print of 2'
reject_one 'for __item__ in [1]:
    print of 1'
reject_one 'import __module__'
reject_one '[__first__, second] is [1, 2]'
reject_one '__plain__ is 1'
reject_one '__compound__ += 1'
reject_one 'local __local__ is 1'

# The C parser's limits (#469). test/programs/parser_limits.eigs has the largest
# programs that are accepted.
ps="$(seq -s ', ' -f 'p%.0f' 0 16)"
reject_one "define f($ps) as:
    return p0" 1 "function exceeds 16 parameters"
reject_one "f is ($ps) => p0" 1 "lambda exceeds 16 parameters"
reject_one "match 1:
$(for k in $(seq 65); do printf '    case %d:\n        print of 1\n' "$k"; done)" 130 "match exceeds 64 cases"
reject_one "$(for k in $(seq 0 64); do printf "%${k}sif 1:\n" ''; done)
$(printf '%65s' '')print of 1" 65 "Syntax error line 65: indent too deep"
reject_one "$(for k in $(seq 0 8); do printf "%${k}stry:\n" ''; done)
$(printf '%9s' '')print of 1
$(for k in $(seq 8 -1 0); do printf "%${k}scatch e:\n%${k}s print of 2\n" '' ''; done)" 9 "'try' nested more than 8 deep"
reject_one "[$(seq -s ', ' -f 'p%.0f' 0 64)] is [1]" 1 "destructuring pattern exceeds 64 names"
reject_one "x is 1
if x == 0:
    print of 0
$(for k in $(seq 1024); do printf 'elif x == %d:\n    print of 1\n' "$k"; done)" 2050 "too many elif branches"

# Inverse-direction rejects (#101): reject_one's population is parse/lex-time
# errors the FRONT-END must refuse. This tier is the complement — programs the
# C oracle rejects at RUN time, where a miscompile shows up as ouroboros
# quietly accepting (running past the error, the silent-wrong-answer class).
# Both directions are still asserted (a case the C oracle starts accepting is
# stale), plus pre-death stdout parity, so a partial run-past can't hide.
# #99's fixes (unterminated strings, orphan dedents, ...) will grow this list —
# only cases BOTH sides reject today belong here.
echo "--- must_reject (both sides must die at run time) ---"
must_reject() {
  printf '%s\n' "$1" > "$OURO_TMP"/ouro_must_reject.eigs
  c_out="$(timeout 20 "$EIGS" "$OURO_TMP"/ouro_must_reject.eigs 2>/dev/null)"; c_rc=$?
  o_out="$(timeout 20 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_must_reject.eigs 2>/dev/null)"; o_rc=$?
  # 124/137 = timeout kill: a HANG must fail by name (see reject_one -- its
  # first timeout let rc 124 read as a pass)
  if [ "$c_rc" -eq 124 ] || [ "$c_rc" -eq 137 ] || [ "$o_rc" -eq 124 ] || [ "$o_rc" -eq 137 ]; then
    echo "FAIL: must_reject HUNG [$(printf '%s' "$1" | tr '\n' ';')] (c=$c_rc o=$o_rc)"; fail=1
  elif [ "$c_rc" -eq 0 ]; then
    echo "FAIL: must_reject case is stale — C oracle ACCEPTS [$(printf '%s' "$1" | tr '\n' ';')]"; fail=1
  elif [ "$o_rc" -eq 0 ]; then
    echo "FAIL: must_reject: ouroboros ACCEPTS [$(printf '%s' "$1" | tr '\n' ';')] (C oracle rejects, rc=$c_rc)"; fail=1
  elif [ "$c_out" != "$o_out" ]; then
    echo "FAIL: must_reject: pre-death stdout diverges [$(printf '%s' "$1" | tr '\n' ';')]"
    echo "  C:         $(printf '%s' "$c_out" | tr '\n' '|')"
    echo "  ouroboros: $(printf '%s' "$o_out" | tr '\n' '|')"
    fail=1
  else
    echo "PASS: must_reject [$(printf '%s' "$1" | tr '\n' ';')]"
  fi
  rm -f "$OURO_TMP"/ouro_must_reject.eigs
}
must_reject 'print of undefined_var_xyz'
# #106: a DISCARDED bare interrogative statement (one that is not the last
# statement of its block) is a compile error on both sides; a trailing one is
# the block's value and runs (test/programs/observer_interrogative_last.eigs).
must_reject 'x is 1
what is x
print of x'
# v0.39.0 pin (upstream #898 / ouroboros #98): reading a field off null raises.
must_reject 'n is null
print of n.f'
# #99 item 4: a string/f-string still open at end-of-source must die loudly on
# both sides — the front-end used to emit the buffer at EOF, silently
# SWALLOWING every following line (the print of 99 here vanished at rc=0).
must_reject 'x is "abc
print of 99'
must_reject 'x is f"abc {1}
print of 99'
must_reject 'x is f"abc {1 + 2'
# #99 item 5: a dedent matching no outer indent level is a lexer error
# (lexer.c "indentation does not match any outer level"); the front-end used
# to accept it and silently change block structure.
must_reject 'if 1:
        print of 1
    print of 2
print of 3'
# #99 item 6 (#634): `prev of` requires a variable name — a literal operand
# has no assignment history and used to print null at rc=0.
must_reject 'print of (prev of 5)'
# #99 item 8: exact-keyword expects — `for x of` is not `for x in`; the
# front-end accepted ANY keyword where the C parser expects TOK_IN.
must_reject 'for x of [1, 2]:
    print of x'

# A jump has 16 bits. The C compiler refuses a loop or branch that is longer;
# the self-hosted one used to keep the low 16 bits and jumped somewhere else.
echo "--- blocks too long for a jump (both compilers must refuse them) ---"
long_block() {   # long_block HEAD_LINE STATEMENTS runs|refused
  { printf 'define f(n) as:\n    s is 0\n    %s\n' "$1"
    for ((k = 0; k < $2; k++)); do echo '        s is s + n'; done
    printf '    return s\nprint of (f of 1)\n'; } > "$OURO_TMP"/ouro_long.eigs
  c_out="$(timeout 60 "$EIGS" "$OURO_TMP"/ouro_long.eigs 2>/dev/null)"; c_rc=$?
  o_out="$(timeout 60 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_long.eigs 2>"$OURO_TMP"/ouro_long.err)"; o_rc=$?
  if [ "$3" = runs ]; then
    if [ "$c_rc" -eq 0 ] && [ "$o_rc" -eq 0 ] && [ -n "$c_out" ] && [ "$c_out" = "$o_out" ]; then
      echo "PASS: $1 with $2 statements runs"
    else
      echo "FAIL: $1 with $2 statements (C: rc=$c_rc '$c_out', ouroboros: rc=$o_rc '$o_out')"; fail=1
    fi
  elif [ "$c_rc" -eq 1 ] && [ "$o_rc" -eq 1 ] && [ -z "$c_out$o_out" ] &&
       grep -q "too long for a jump" "$OURO_TMP"/ouro_long.err; then
    echo "PASS: $1 with $2 statements is refused"
  else
    echo "FAIL: $1 with $2 statements must be refused (C: rc=$c_rc '$c_out', ouroboros: rc=$o_rc '$o_out')"; fail=1
  fi
  rm -f "$OURO_TMP"/ouro_long.eigs "$OURO_TMP"/ouro_long.err
}
long_block 'for i in [1, 2, 3]:' 1000 runs
long_block 'for i in [1, 2, 3]:' 5000 refused
long_block 'loop while s < 5:' 5000 refused
long_block 'if n == 1:' 5000 refused

# `dispatch` with a list of three is one instruction, except in a program that
# binds the name itself (compiler.c, scan_dispatch_rebind). One binding would
# hide the others, so each has a program of its own.
echo "--- a program that binds dispatch ---"
binds_dispatch() {   # binds_dispatch PROGRAM
  printf '%s\n' 'define zero(x) as:
    return ["zero", x]
define one(x) as:
    return ["one", x]
table is [zero, one]
define mine(list) as:
    return ["mine", len of list]' "$1" > "$OURO_TMP"/ouro_binds.eigs
  c_out="$(timeout 20 "$EIGS" "$OURO_TMP"/ouro_binds.eigs 2>&1)"; c_rc=$?
  o_out="$(timeout 20 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_binds.eigs 2>&1)"; o_rc=$?
  if [ "$c_rc" -eq 0 ] && [ "$o_rc" -eq 0 ] && [ -n "$c_out" ] && [ "$c_out" = "$o_out" ]; then
    echo "PASS: binds dispatch [$(printf '%s' "$1" | tr '\n' ';')]"
  else
    echo "FAIL: binds dispatch [$(printf '%s' "$1" | tr '\n' ';')] (C: rc=$c_rc '$c_out', ouroboros: rc=$o_rc '$o_out')"; fail=1
  fi
  rm -f "$OURO_TMP"/ouro_binds.eigs
}
binds_dispatch 'dispatch is mine
print of (dispatch of [table, 1, 5])'
binds_dispatch 'define f() as:
    return dispatch of [table, 1, 5]
print of (f of [])
dispatch is mine
print of (f of [])'
binds_dispatch 'define f(a) as:
    if a:
        dispatch is mine
    return dispatch of [table, 1, 5]
print of [f of 0, f of 1, f of 0]'
binds_dispatch 'define f(x) as:
    local dispatch is mine
    return dispatch of [table, 1, x]
print of [f of 5, dispatch of [table, 0, 6]]'
binds_dispatch 'define f(dispatch) as:
    return dispatch of [table, 1, 5]
print of [f of mine, dispatch of [table, 0, 6]]'
binds_dispatch 'define f(a, dispatch is mine) as:
    return dispatch of [table, 1, a]
print of [f of 1, dispatch of [table, 0, 6]]'
binds_dispatch 'f is (dispatch) => dispatch of [table, 1, 5]
print of [f of mine, dispatch of [table, 0, 6]]'
binds_dispatch 'define dispatch(a, b, c) as:
    return ["defined", b, c]
print of (dispatch of [table, 1, 5])'
binds_dispatch 'define f(x) as:
    define dispatch(a) as:
        return ["nested", a[1:]]
    return dispatch of [table, 1, x]
print of [f of 5, dispatch of [table, 0, 6]]'
binds_dispatch 'for dispatch in [mine]:
    print of (dispatch of [table, 1, 5])
print of (dispatch of [table, 0, 6])'
binds_dispatch 'print of [dispatch of [table, 1, 5] for dispatch in [mine]]
print of (dispatch of [table, 0, 6])'
binds_dispatch 'try:
    throw of mine
catch dispatch:
    print of (dispatch of [table, 1, 5])
print of (dispatch of [table, 0, 6])'
binds_dispatch '[dispatch, b] is [mine, 2]
print of (dispatch of [table, 1, 5])'
binds_dispatch 'eval of ("dispatch is " + "mine")
print of (dispatch of [table, 1, 5])'

# Programs that the C evaluator runs and that a descriptor can't express
# (F-OURO-53). A refusal by name is right here, a wrong answer isn't.
echo "--- refused by name (the C evaluator runs them) ---"
refused_by_name() {   # refused_by_name PROGRAM MESSAGE
  printf '%s\n' "$1" > "$OURO_TMP"/ouro_refused.eigs
  timeout 20 "$EIGS" "$OURO_TMP"/ouro_refused.eigs >/dev/null 2>&1; c_rc=$?
  o_out="$(timeout 20 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_refused.eigs 2>"$OURO_TMP"/ouro_refused.err)"; o_rc=$?
  if [ "$c_rc" -ne 0 ]; then
    echo "FAIL: refused_by_name: the C evaluator doesn't run [$(printf '%s' "$1" | tr '\n' ';')] (rc=$c_rc)"; fail=1
  elif [ "$o_rc" -ne 1 ] || [ -n "$o_out" ] || ! grep -Fq "$2" "$OURO_TMP"/ouro_refused.err; then
    echo "FAIL: refused_by_name [$(printf '%s' "$1" | tr '\n' ';')] (want '$2'; rc=$o_rc, $(head -n 1 "$OURO_TMP"/ouro_refused.err))"; fail=1
  else
    echo "PASS: refused by name [$(printf '%s' "$1" | tr '\n' ';')]"
  fi
  rm -f "$OURO_TMP"/ouro_refused.eigs "$OURO_TMP"/ouro_refused.err
}
refused_by_name 'define f(p) as:
    p is p + 1
    g is (z) => (when is p)
    return g of 0
define h(p) as:
    return prev of p
print of [(f of 1), (h of 2)]' "a closure or a default asks how often 'p' has been assigned"
refused_by_name 'define f(n, p is 3, q is (when is p)) as:
    return q
define h(p) as:
    return prev of p
print of [(f of 1), (h of 2)]' "a closure or a default asks how often 'p' has been assigned"
refused_by_name 'define f(p) as:
    p is p + 1
    define g(a, b is (when is p)) as:
        return b
    return g of 5
define h(p) as:
    return prev of p
print of [(f of 1), (h of 2)]' "a closure or a default asks how often 'p' has been assigned"
refused_by_name 'define f(p) as:
    p is p + 1
    define g(z) as:
        p is 5
        return when is p
    return g of 1
define h(p) as:
    return prev of p
print of [(f of 1), (h of 2)]' "a closure or a default asks how often 'p' has been assigned"
refused_by_name 'n is 3
loop while n > 0:
    n is n - 1
print of (when is __loop_iterations__)' "only its value can be asked of __loop_iterations__"
# Eight handlers are open, and the variable of the loop has no name in the
# environment for the function that would have to ask.
refused_by_name "define f(xs) as:
    for x in xs:
$(for k in $(seq 8 15); do printf "%${k}stry:\n" ''; done)
                print of (report of x)
$(for k in $(seq 15 -1 8); do printf "%${k}scatch e:\n%${k}s print of e\n" '' ''; done)
f of ([1, 2])" "a question to the observer about 'x' inside 8 'try' is not supported here (line 11)"
# Where a variable was at a line, asked while this one has no record, but another
# one of its name (here the module's) has one there.
refused_by_name 'p is 5
define f(p) as:
    return where is p at 1
print of (f of 1)' "observer state of p is unrecorded"

echo "--- driver-input tier (missing/dir/empty vs the C oracle) ---"
# Round 53 planted the file_exists guard out and BOTH suites stayed green: the
# round-45/51/52/53 driver-input adjudications lived only in comments. Probes
# with exit codes against the oracle's contract -- and each side needs a
# want-rc-0 CANARY: round 54 planted a compile.eigs that could not run at all
# and the tier stayed green, because a parse error supplies rc 1 to a
# want-rc-1 probe for the wrong reason. An earlier version of this comment
# also said "three probes per driver" when it was 3+2 -- the comment-vs-
# mechanism class this tier exists to prosecute. (The
# non-regular-file class -- /dev/null, fifos -- is a stated residual pending
# upstream is_file, EigenScript#1058; not probed here because the drivers
# cannot pass it yet.)
di_fail=0
: > "$OURO_TMP"/ouro_di_empty.eigs
timeout 20 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_di_missing_$$.eigs >/dev/null 2>&1; [ $? -eq 1 ] || { echo "FAIL: driver-input self-host missing (want rc 1)"; di_fail=1; }
timeout 20 "$EIGS" ouroboros.eigs /tmp >/dev/null 2>&1; [ $? -eq 1 ] || { echo "FAIL: driver-input self-host dir (want rc 1)"; di_fail=1; }
timeout 20 "$EIGS" ouroboros.eigs "$OURO_TMP"/ouro_di_empty.eigs >/dev/null 2>&1; [ $? -eq 0 ] || { echo "FAIL: driver-input self-host empty (want rc 0 -- the oracle runs an empty file)"; di_fail=1; }
timeout 60 "$EIGS" aot/compile.eigs "$OURO_TMP"/ouro_di_missing_$$.eigs . >/dev/null 2>&1; [ $? -eq 1 ] || { echo "FAIL: driver-input aot missing (want rc 1)"; di_fail=1; }
timeout 60 "$EIGS" aot/compile.eigs /tmp . >/dev/null 2>&1; [ $? -eq 1 ] || { echo "FAIL: driver-input aot dir (want rc 1)"; di_fail=1; }
# the aot side's want-rc-0 canary: transpiling an EMPTY file must SUCCEED
# (round-51 adjudication: an empty file is a valid program). This is also the
# probe that catches a driver too broken to run -- without it, a compile.eigs
# with a parse error on line 1 passes both rc-1 probes above.
timeout 60 "$EIGS" aot/compile.eigs "$OURO_TMP"/ouro_di_empty.eigs . >/dev/null 2>&1; [ $? -eq 0 ] || { echo "FAIL: driver-input aot empty (want rc 0 -- an empty file is a valid program)"; di_fail=1; }
rm -f "$OURO_TMP"/ouro_di_empty.eigs
if [ "$di_fail" -eq 0 ]; then echo "PASS: driver-input tier (6 probes)"; else fail=1; fi

# Bootstrap: byte-exact fixed point AND the self-compiled program must RUN
# (#101). bootstrap.eigs lets the self-compiled compiler compile both halves and
# a test program, compares that with what the C-hosted one makes, and runs the
# program between markers; here we diff that block against the C evaluator
# running the same file directly.
echo "--- bootstrap (full self-host: front-end + codegen, byte-exact fixed point) ---"
# timeout + hang-fails-by-name, the same discipline the parity and reject
# tiers got one round earlier; this was the last frontend invocation without it
boot_out="$(timeout 300 "$EIGS" test/bootstrap.eigs 2>/dev/null)"; boot_rc=$?
prog_ref="$(timeout 120 "$EIGS" test/bootstrap_prog.eigs 2>/dev/null)"; prog_rc=$?
if [ "$boot_rc" -eq 124 ] || [ "$boot_rc" -eq 137 ] || [ "$prog_rc" -eq 124 ] || [ "$prog_rc" -eq 137 ]; then
  echo "FAIL: bootstrap HUNG (boot=$boot_rc prog=$prog_rc)"; fail=1
fi
prog_got="$(printf '%s\n' "$boot_out" \
  | sed -n '/^== bootstrap-prog-begin ==$/,/^== bootstrap-prog-end ==$/p' | sed '1d;$d')"
if [ "$boot_rc" -ne 0 ] || ! printf '%s\n' "$boot_out" | grep -q "PASS"; then
  echo "FAIL: bootstrap (rc=$boot_rc)"
  printf '%s\n' "$boot_out" | sed 's/^/  /'
  fail=1
elif [ "$prog_rc" -ne 0 ] || [ -z "$prog_ref" ]; then
  echo "FAIL: bootstrap reference is vacuous (test/bootstrap_prog.eigs: rc=$prog_rc, stdout ${#prog_ref} bytes)"; fail=1
elif [ "$prog_got" != "$prog_ref" ]; then
  echo "FAIL: bootstrap — self-compiled program output != C evaluator"
  echo "  C:         $(printf '%s' "$prog_ref" | tr '\n' '|')"
  echo "  self-host: $(printf '%s' "$prog_got" | tr '\n' '|')"
  fail=1
else
  echo "PASS: bootstrap fixed point (and the self-compiled program runs)"
fi

echo "---"
if [ "$fail" -eq 0 ]; then echo "ALL PASSED ($n programs + bootstrap)"; else echo "SOME FAILED"; fi
exit "$fail"
