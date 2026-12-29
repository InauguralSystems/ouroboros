# CLAUDE.md — ouroboros working guide

Two compilers live here, both written in EigenScript, both judged by the
same rule: **the bytecode VM is the byte-exact oracle.** A divergence is
resolved by matching the VM — reproduce it minimally, fix at the root, add
a differential test. The single worst outcome is a silent wrong number; a
loud throw always beats a coercing guess.

**But the oracle is not the authority on what the language SHOULD do.**
A divergence is a bug in this repo except in one specific and recurring
case: when the AOT cannot compile a construct because the VM's rule is not
a property of the source. Then the finding is a LANGUAGE finding, and it goes upstream.

Every other consumer repo stresses the language by USING it; the AOT
stresses it by having to know what a construct means before running it.
That catches a different class — rules that are perfectly well-defined
dynamically and undefined statically — and pre-v1 with no external
consumers, the answer to that class may be to change the VM.

Bought over 14 blind-critic rounds on the import/splice roads (#141/#146,
upstream EigenScript#1056). The tell is that the same file means different
things depending on how it was REACHED. Measured: `for q in range of 2: /
inner is 5 / print of inner` prints 5 as a main program, prints 5 when
`load_file`d, and dies "undefined variable" when `import`ed; top-level
`return` has three meanings on the same three roads. Fourteen rounds
resolved every finding by matching or refusing, and never once asked
whether the rule being matched was right.

So: match the VM by default, and it stays the oracle for every ordinary
divergence. But when matching it forces a REFUSAL — when the honest answer
is "this cannot be compiled, only interpreted" — that is the signal to
write the upstream issue instead of only the guard.

## Layout

| Path | Role |
|---|---|
| `src/frontend.eigs` | The **second parser** (lexer+parser shared by both compilers) — must match `EigenScript/src/parser.c` exactly |
| `src/codegen.eigs` | Self-hosting compiler: AST → the C VM's bytecode (`vm_run_bytecode` runs it) |
| `src/evaluator.eigs` | The interpreter that came with the front-end (`eigen_run`). Tests use it; no compiler loads it |
| `aot/compile.eigs` | AOT compiler: AST → C, linked against the runtime (`aot/aot_rt.h` helpers) |
| `aot/build.sh` | `eigenscript compile.eigs PROG > gen.c && gcc gen.c libeigsrt.a` (`EIGS_DIR` defaults to `../../EigenScript`) |
| `test/run.sh` | Self-host suite: `test/programs/*.eigs` parity (`*_err.eigs` = both sides must die) + `reject_one` (both parsers reject) + `must_reject` (C rejects at runtime, ouroboros must too) + the **byte-exact bootstrap fixed point, which also EXECUTES the self-compiled program** and diffs its stdout vs the C evaluator (#102) |
| `aot/test/run.sh` | AOT parity suite: every `tN_*.eigs` diffed byte-for-byte vs the VM (`*_tol` = FP tolerance; `*_err` = both die with the same report, apart from the VM's source excerpt, and **equal death codes**). Exit codes are part of every class's contract |
| `aot/k_oracle.sh` | **The speed oracle.** Measures K (host instructions retired per emulated cycle) for DMG at a pinned window and diffs it against the DECLARED budget in `aot/k_budget.txt`. `--origins` adds exact per-symbol attribution via callgrind; `--selftest` runs its plants |
| `aot/k_budget.txt` | What the AOT *declares* DMG should cost, per origin, each row with a written basis. Hand-declared, never regenerated |
| `aot/fuzzdiff.py` | Differential fuzzer across the edge classes (`--count`, `--seed`); VM-rejected programs are error-class cases (AOT must refuse or die matching), never skipped |
| `FINDINGS.md` | The F-OURO-NN ledger — BUG/GAP/CONSTRAINT/BY-DESIGN conventions; read before re-investigating anything |
| `.devcontainer/Dockerfile` | `ARG EIGS_REF=vX.Y.Z` — **the pin**; CI builds this runtime and runs both suites against it |

## Run / test

```bash
bash test/run.sh                    # self-host parity + rejects + bootstrap
bash aot/test/run.sh                # AOT byte-exact parity
cd aot && bash build.sh P.eigs out  # one program; diff <(eigenscript P.eigs) <(./out)
python3 aot/fuzzdiff.py             # differential fuzzing
bash aot/k_oracle.sh                # DMG: measured K vs the declared budget
bash aot/k_oracle.sh --origins      # ... split by origin, exact (callgrind, ~30x)
K_SELFTEST_SLOW=1 \
  bash aot/k_oracle.sh --selftest   # the 11 plants that prove it can go red
```

Run all seven tiers against a clean runtime worktree at the Dockerfile pin:

```bash
AOT_REPO="$PWD" \
EIGS_CO=/path/to/pinned-EigenScript \
DMG_DIR=/path/to/DMG \
GATE_LOG=/tmp/ouroboros-seven-tiers.log bash aot/gate_tiers.sh
```

The driver resolves the pin to its commit and exports all runtime tier paths.
It requires the tracked DMG canary reference to be nonempty before any tier runs.
Exit 0 requires every tier to succeed; completed attempts end with the seven
exit codes and `TIERS_DONE`. Setup refusals exit 2 without that completion marker.
The AOT suite first runs `python3 aot/test/test_gate_tiers.py`'s lightweight
stub checks; the same command runs those checks alone from the repository root.

## Hard-won rules

- **Run differential tools against the PINNED VM, not local main.** Build
  the pin from a worktree (`git -C ../EigenScript worktree add DIR vX.Y.Z
  && make -C DIR`) and pass `EIGS=DIR/src/eigenscript` (+ `EIGS_DIR=DIR`
  for the AOT lib). Local main ahead of the pin flags unreleased language
  features as false "drift". A frontend change that needs an unreleased
  feature lands **with** the `EIGS_REF` bump, never ahead of it (the
  deferred-mirror pattern: #326/#328 at v0.21.2–v0.23.0, #355/#351 at
  v0.24.0).
- **Matched-bug canaries police the pin.** When the pinned oracle has a
  confirmed bug the frontend must MATCH (the oracle wins even when wrong),
  encode it as a `test/programs/*_gap.eigs` canary naming the upstream
  issue. It fails the moment a future pin closes the gap — that failure IS
  the reminder to drop the exemption in the same bump (worked exactly as
  designed for #351 at the v0.24.0 bump). `reject_one` asserts the C
  oracle ALSO rejects, so reject cases can't rot into over-rejections.
- **`frontend.eigs` drifts silently — mirror `parser.c` precisely.**
  Verified pain points: `of` binds unary-or-tighter; numeric lexing must
  match the pinned oracle (scientific + leading-dot with lookahead
  guards; hex is INTEGER-only, lexed not strtod — the 0x
  prefix is decisive and hex-float forms are loud parse errors);
  f-string desugaring parenthesized as one primary;
  postfix is per-primary; the full precedence chain
  `or→and→cmp→bitor→bitxor→bitand→shift→add→mul→unary→call→primary`.
  A parenthesized literal list carries a 3rd marker slot
  (`["list", elems, 1]`) and never spreads (#355).
- **AOT return-type metadata considers EVERY return** (`collect_return_
  nodes`); mixed-type returns are generic `Value*`. When declared type
  and emission can't share one inference, coerce at the boundary
  (`g_ret_type`) — value-preserving keeps byte-exactness.
- **The AOT envelope is deliberately partial** — what it cannot compile
  exactly, it refuses at build time and says why, rather than guessing.
  Most refusals have a program in `aot/test/refuse/`; the messages
  without one are internal checks or known gaps. The ones you meet
  most: `task_spawn` (F-OURO-41); a lambda that captures a function's own
  variable, and a nested function that assigns one (F-OURO-45); a name
  whose variable only the program's order decides (the function's own or
  the one outside), if the function also asks about it, loops over it or
  has a nested function that reads it (F-OURO-49/50; everything else is
  looked up at run time, F-OURO-35); `load_file` of a computed path, and
  code in `eval` text or a file loaded at run time that would replace a
  compiled function (F-OURO-51); and plain fn-body writes to builtin names
  (F-OURO-31/32). Full semantics parity is proven at the self-host tier;
  the AOT proves the subset it claims.
- **Opcode numbers are an ABI** — new opcodes append at the enum end
  (hand-built bytecode in upstream tests hardcodes them). **So is every
  operand's WIDTH**, and that half has no upstream number-guard. v0.33.0
  widened `OP_LINE` 16→32 bits (#630) with no opcode renumbering, so nothing
  upstream failed; our `cg_emit_u16` then left the VM reading the next
  instruction's first two bytes as the line number's high half and resuming
  misaligned. Every chunk we produced ran as garbage — empty output, exit 0,
  all 44 parity programs — while `bootstrap fixed point` still PASSED, because
  back then self-host-compiling ourselves compared bytes and never executed
  the result. That exact hole is closed (#102: the self-compiled compiler signs
  its work, and the program it compiled is executed and diffed), but the lesson
  stands:
  **a green check that never executes its subject is not evidence.** At every pin bump,
  diff `src/vm.h`'s enum comments for operand-width changes, and treat an
  emitter change as landing WITH the `EIGS_REF` bump (the deferred-mirror
  pattern above), never before it.
- **A performance oracle declares a VALUE and diffs it; a threshold is
  satisfied forever once crossed.** The bar for DMG used to be "at least as
  fast as a real Game Boy", and DMG passed it long ago at 17.3 MHz against
  hardware's 4.19 — after which the oracle could not distinguish 4× from
  25×, and in fact the binary sits at ~18% of what the worst-case target
  (ASUS X540NA, 2-core Celeron N3350, 4 GB) can run. The
  replacement declares K, per origin, in `aot/k_budget.txt`, and fails a row
  that moves. Declare in **K, not MHz**: K is machine-independent for a
  given binary (perf on a Goldmont gave 254, cachegrind on a Xeon 255.9),
  MHz is not, so MHz cannot be declared once and checked anywhere. Quote K
  only with its window — the same binary reads 255.9 at 200k cycles and
  219.4 at 2M as startup amortizes. And note what is NOT an independent
  check: predicted MHz is `(dIr/dt)/K_declared` while observed is
  `dcycles/dt`, so their ratio is exactly `K_measured/K_declared`. The MHz
  line is the K line in wall units, not a second witness agreeing with it.
- **A fast path needs a check that it is still taken.** It prints what the slow
  path prints, so parity can't tell. Once the runtime told integers from floats,
  every number went through a box (#422) and most loops over buffers lost their
  vector code (#508). Nothing went red, while `aot/bench/matmul.eigs` took twice
  as long as on the VM. Now a test says in a line `# packed loops: N` how many of
  its loops do several passes at once, and `aot/call_budget.txt` declares what
  calls and loops cost in instructions. A new fast path needs such a check, and a
  change to what the compiler knows about types has to be looked at with both.
- **`aot/compile.eigs` must not make the VM observe it.** If a program asks the
  observer something, mentions `eval`, or uses a question word as a name, the VM
  follows every assignment in the program. The compiler did the last two without
  need, and took twice as long (F-OURO-56). `why is "dict"` inside a function
  isn't even an assignment: it asks a question and changes nothing
  (EigenScript#3316). `aot/test/compiler_unobserved.sh` checks this.
- **`aot/build.sh` is NOT safe to run twice concurrently — the build dir is
  shared and the stamp makes it thrash.** `BDIR` is the fixed path
  `aot/build` (only `AOT_SAN=asan` moves it), and the `.libsrc` stamp is the
  runtime's IDENTITY — resolved source path, flags, and a content hash over
  every runtime `.c` and `.h`. That is exactly right for sequential use: it
  is what stops a lib built from an old tag being silently reused (#96/#101).
  Run two builders with DIFFERENT `EIGS_DIR` at once and each sees the
  other's stamp, so each rebuilds the whole lib, for every program, forever
  — and they race on `ar rcs` into the same archive.
  Measured 2026-09-19: an `aot/test/run.sh` against the v0.43.0 pin and a DMG
  build against local `main`, started together. Symptoms were not obviously
  a race — the parity suite crawled, and `t50_soft_postfix` failed with
  "dumped core" although that program contains **no dict literals at all**,
  while an unrelated hand-link died on `undefined reference to
  handle_lookup_slot` out of `task.o`. Both were half-written archives.
  One builder at a time; if two are genuinely needed, give one its own
  checkout. A green from a run that shared the build dir with another
  builder is not evidence.
- **Deep procedure lives in the `aot-differential` skill** (and the
  eigenscript-aot-compiler-engineer skill); this file is the orientation.

## One-line test

Does the output equal `eigenscript PROG.eigs` byte-for-byte, do BOTH
harnesses pass against the PINNED oracle, and — if the frontend changed —
does it still match the canonical C parser?

## This design is pre-v1 and mostly written by older models — question it

**90% or more of this code was designed by Claude sessions running models
many generations old.** Newer models keep arriving that are substantially
stronger, the project is **pre-v1**, and there are no external consumers to
break. So a decision you find in the tree carries **no authority from
seniority** — it is a hypothesis an earlier session committed, and it is
fair game.

The tell is writing, or thinking, *"X must be true because the design does
Y."* Stop there and ask whether Y is a **law** — language semantics, a
physical constant, an external contract — or a **decision**. If it is a
decision, price the alternative before designing around it.

Bought 2026-08-28 (ouroboros#127 / DMG). The situation below was later fixed
(static loads are resolved; DMG compiles whole, with no interpreter frames
in a `perf record`). It is kept because the reasoning is the lesson, not the
state — its numbers are historical. At the time: the AOT compiled the main
file to C but emitted `load_file` as a runtime call, so loaded modules were
parsed and interpreted by the linked VM. A real bug lived in that seam and was found,
minimised, fixed and verified. It was also reported as "unlocking the AOT
multiplier for DMG" — until the design itself was questioned. Measured:
DMG is 3,288 lines, of which 818 are compiled and 2,470 interpreted,
including the 837-line, 128-function opcode dispatch. Every emulated
instruction dispatches into interpreted code, so the fix makes DMG *run*
and cannot make it meaningfully *faster*.

An entire investigation cycle had treated "loaded modules are interpreted"
as terrain, including rejecting the alternative as unbuildable. The
capability to do it the other way already existed elsewhere in the same
tree (`obs_gate_resolve_static_loads`, used by the #915 observer gate).
**When a design looks forced, check whether the alternative is already
implemented somewhere else for another purpose.**
