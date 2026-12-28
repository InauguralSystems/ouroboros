# ouroboros — EigenScript findings

Language behaviors surfaced by writing a self-hosting compiler in EigenScript.
Classified: **BUG** (defect, fix upstream), **GAP** (missing primitive the
workload needs), **CONSTRAINT** (real limit with a clean in-language
workaround), **BY-DESIGN** (behaves as intended; recorded to prevent false
alarms).

---

## F-OURO-1 — no way to run an EigenScript-built chunk — GAP → FIXED upstream (PR #251)

`EigsChunk` is an in-memory C struct reachable only from C, with no
serialization and no execution entry point exposed to EigenScript. A compiler
written in EigenScript could produce bytecode but had no way to *run* it.

Added `vm_run_bytecode of [code, constants]` (PR #251): assembles a chunk from a
byte-int list + constant pool and runs it on the same `vm_execute` the C
compiler's output uses. This is the single primitive the whole bootstrap rests
on. The fifth primitive driven into the language by a consumer project (after
tidelog's #248/#249/#250).

Probe that proved feasibility before committing: hand-assembled `print of (2+3)`
ran; then `compile_ast`'s exact 44-byte `if/else` chunk was replayed and took
both jump directions (driven only by swapping the constant pool).

---

## F-OURO-2 — emitted chunks need not be byte-identical to compile_ast — BY-DESIGN (leverage)

Because `vm_run_bytecode` runs on the real VM, the back-end only has to emit
*semantically correct* bytecode, not a byte-for-byte copy of `compile_ast`'s
output. The codegen is free to choose its own constant ordering, slot
allocation, and instruction selection as long as the VM computes the right
result. This makes the behavioral oracle (stdout parity vs the C evaluator) the
right target and byte-identical chunks merely a stretch goal. `max_stack` is
likewise only a hint — the VM runs on a global value stack — so a hand-built
chunk can leave it unset.

---

## F-OURO-3 — observer assignment is separable from correctness (slice 1) — BY-DESIGN

`compile_ast` emits `OP_OBSERVE_ASSIGN` before `OP_SET_NAME` for every `is`
assignment (the entropy/dH observer update). Slice 1 omits it: a program that
doesn't query observer predicates computes identical results without it, so
stdout parity holds. This cleanly separates the conventional language (done) from
the signature observer/temporal subsystem (the deep slice still to come). When
ouroboros emits `OBSERVE_ASSIGN` / `INTERROGATE` / `PREDICATE` and matches the C
runtime's entropy semantics, parity will extend to observer programs — and any
divergence there is a sharp finding (meta gap, or a C bug).

---

## F-OURO-4 — reserved keywords can't be codegen identifiers — CONSTRAINT

Writing the compiler in EigenScript means its own variable names collide with the
language's reserved words. A jump-patch helper using `at` as a local
(`local at is len of c.code`) failed to parse — `at` is a temporal interrogative
keyword (`what is x at <line>`). Renamed to `hole`. A self-referential gotcha
unique to self-hosting: the metalanguage and object language are the same, so the
reserved set (temporal `at`/`prev`, predicates, interrogatives, `unobserved`,
etc.) is off-limits for compiler internals. No defect — recorded so later slices
avoid it. (Caught instantly because load_file now raises parse errors, PR #245.)

## F-OURO-5 — break/continue are compile-time jumps, not opcodes — BY-DESIGN

`OP_BREAK`/`OP_CONTINUE` exist in the enum, but `compile_ast` does *not* emit them
for ordinary loops: `continue` lowers to a `JUMP_BACK` to the loop header and
`break` to a forward `JUMP` to the loop exit, resolved at compile time. ouroboros
matches this with a loop-context stack (header offset + a list of break holes
back-patched at the exit). Emitting the opcodes instead left the loop running
(they rely on a loop mechanism the simple-loop path doesn't establish) — the
jump lowering is the correct model. A `for`-loop `continue` jumps straight to the
header, skipping `LOOP_ENV_END`; the VM tolerates this (the C compiler does the
same), so per-iteration env balancing is not required on the continue path.

---

## Slice 2 (control flow) — DONE

if/elif/else, `loop while`, `for`-in, `break`/`continue`, and short-circuit
`and`/`or`, via forward jumps (back-patched) and backward jumps, plus the #247
`LOOP_CAP_CHECK` safety cap. 12/12 programs at byte-identical stdout parity,
including nested loops. No new upstream primitive needed.

## F-OURO-6 — the bridge needs nested chunks + slot/name metadata — GAP → FIXED upstream (PR #251 follow-up)

Functions compile to *nested* chunks: `OP_CLOSURE [fn_idx]` references the parent
chunk's `functions[]` array, params/locals live in numbered slots
(`GET_LOCAL`/`SET_LOCAL`), the call frame is sized to `local_count`, and
`OP_CLOSURE` reads param names from the chunk's `local_names`. The flat
`[code, constants]` bridge couldn't express any of that. Extended
`vm_run_bytecode` to a recursive chunk descriptor:

    [ code, constants, functions?, param_count?, name?, local_names? ]

`functions` is a list of descriptors (recursive), `local_names` (slot order)
sizes the frame and supplies `OP_CLOSURE`'s param names. The 2-element form still
works. Same suite (2072/2072), ASan-clean.

## F-OURO-7 — EigenScript's calling convention spreads list-literal args — BY-DESIGN

`f of [a, b]` is a *multi-argument* call: compile_ast pushes `a`, `b` and emits
`CALL 2`, binding them to the callee's two param slots — `f of x` is `CALL 1`.
ouroboros matches: a call whose argument is a list literal spreads its elements
into positional args; any other argument is a single `CALL 1`.

## F-OURO-8 — function scope: `is` is local-or-outward by name resolution — BY-DESIGN

Inside a function, `name is expr` resolves like compile_ast's
`emit_assign_for_tos`: an existing local slot → `SET_LOCAL`; a name bound at
module scope → `SET_NAME` (mutate the outer binding); otherwise → a fresh local
slot. Reads are `GET_LOCAL` for known locals, else `GET_NAME`. ouroboros
pre-scans the module for top-level assigns/defines to seed the module-name set,
which is what makes `counter is counter + 1` inside a function mutate the module
`counter` while a function's own temporaries stay local.

**Two silent miscompiles here, both FIXED (the upstream re-review caught them; the
32-program suite missed them because no sample hit either case):**
- **for-loop variable vs. a local slot.** The `for` codegen unconditionally
  emitted `SET_NAME_LOCAL` for the loop var, but if that name already owned a
  local slot (a parameter, or an earlier assignment) the body read the slot via
  `GET_LOCAL` and never saw the iteration value (`define f(i) as: for i in
  [10,20]: …` → C 30, ouroboros 0). Now: a loop var that already owns a slot is
  written with `SET_LOCAL` to that slot, matching the slot-reading body and the C
  runtime (incl. the value persisting after the loop).
- **module name first bound inside a block.** `cg_scan_module_names` only walked
  *direct* top-level assigns/defines, so a global first created inside a
  module-scope `if`/`loop`/`for`/`try` was absent from the module-name set — an
  inner function then shadowed it with a fresh local instead of mutating it
  (`if 1==1: counter is 0` then `define inc()…counter…` → C 2, ouroboros 0). The
  scan now descends into those block bodies (not into function bodies — those are
  function scope). Reduced reproducers: `test/programs/for_var_slot_collision.eigs`,
  `test/programs/module_name_in_block.eigs`. (The `local` keyword is now tokenized
  by the front-end.)

---

## Slice 3 (functions and locals) — DONE

define, parameters, `return`, slot-allocated local variables, the `f of [..]`
arg-spread calling convention, module-variable read/mutate from inside functions,
and recursion. 17/17 programs at byte-identical stdout parity (incl. fact, fib,
loops-in-functions). Extended the bridge to nested chunks (F-OURO-6).

## F-OURO-9 — ouroboros over-spread single-element list args — BUG (in ouroboros; the differential oracle caught it)

A parity divergence first looked like a C runtime bug — a program that errored
in the C evaluator (`cannot index dict for assignment`) but ran in ouroboros:

    define f(xs) as:
        d is {}
        for w in xs:
            d[w] is 1
        return d
    print of ((f of [["x", "y"]])["x"])

Root-causing it (not the VM — the **calling convention**) flipped the verdict:
the defect was in *ouroboros*, not C. `compile_ast`'s rule is that a list-literal
argument spreads into positional args only when it has **>1** elements
(`f of [a, b]` → `f(a, b)`); a **1-element** literal does *not* spread —
`f of [x]` passes the one-element list `[x]` itself (and `f of []` is a zero-arg
call). ouroboros was spreading *every* list literal, so `f of [["x","y"]]`
unwrapped the inner list instead of passing `[["x","y"]]`. The C "error" was the
correct, intended behavior; ouroboros was wrong.

Confirmed decisively: making the C compiler spread 1-element literals too broke
**81** of the 2072 suite tests — the non-spread of `count==1` is load-bearing
across the stdlib. So C was reverted untouched and ouroboros's call codegen fixed
to match (`count != 1` list literals spread; `count == 1` and non-list args pass
a single value). A `call_convention` parity test now locks it.

The lesson is the oracle working *as designed*: a behavioral divergence is a
neutral signal, not proof of which side is right. Here it caught a self-hosting
codegen bug — which is exactly as valuable as catching an upstream one, and a
reminder not to assume the reference is the buggy party. No upstream change.

---

## Slice 4 (dicts, indexing, comprehensions) — DONE

dict literals, index get/set (`d[k]`, `xs[i] is v`), dot get/set (`d.f`,
`d.f is v`), nested indexing, and list comprehensions with optional filters
(`LISTCOMP_BEGIN`/`LISTCOMP_APPEND` + iterator + filter `JUMP_IF_FALSE`). 22/22
programs at byte-identical stdout parity with the C evaluator. No new upstream
primitive needed. The differential oracle caught a calling-convention bug in
ouroboros's own codegen (F-OURO-9), now fixed and locked by a parity test.

## Slice 5 (observer opcodes) — DONE

The distinctive EigenScript surface — where the self-hosted compiler stops being
conventional:

- **OBSERVE_ASSIGN / OBSERVE_ASSIGN_LOCAL** now precede every `is` store (the
  matching observe op with the same slot/name arg), so the observer state
  (entropy + dH window) is tracked on each assigned value and the last-observed
  variable is set. Resolves F-OURO-3 (slice 1 had omitted it).
- **PREDICATE <kind>** for the bare predicates `converged`/`stable`/`improving`/
  `oscillating`/`diverging`/`equilibrium` (kinds 0–5; the vendored front-end's
  `_predicates` order matches the VM's exactly). Verified firing: a converging,
  a Fibonacci-growth, and a constant sequence produce real `1`s
  (`diverging`/`improving`/`equilibrium`) — byte-identical to the C evaluator.
- **Loop-stall classifier (#247, correctness-critical):** a `loop while`
  condition that references a predicate compiles to `OP_LOOP_STALL_CHECK`
  (opt-in convergence auto-halt); a plain condition to `OP_LOOP_CAP_CHECK`. The
  classifier mirrors `cond_is_observer_based` (recurse unary/binop, predicate ⇒
  observer-based, everything else opaque). Both opcodes confirmed emitted for the
  right loops; halting behavior matches C.

25/25 programs at byte-identical stdout parity, including six firing predicates
over full 10-sample observer windows. No new upstream primitive needed.

### Out of scope (front-end / C grammar mismatch)

The **interrogatives** (`what`/`who`/`when`/`where`/`why`/`how`) and **temporal**
forms (`prev of x`, `what is x at <line>`) can't be parity-tested: the vendored
`eigen.eigs` front-end accepts `what of x` / treats `prev`,`at` as identifiers,
but the C grammar rejects `what of x` as an expression (`undefined variable
'what'`) and has its own `prev of` / `... at <line>` syntax the front-end doesn't
tokenize. So these diverge at the *parser*, not codegen — a front-end limitation,
not a back-end gap. (cf. F-TEMPORAL-1 in tidelog: the temporal system is its own
axis.) A future slice could extend the vendored front-end to match.

## F-OURO-11 — node-type coverage is necessary but not sufficient — METHOD

The pre-bootstrap audit asked "can ouroboros compile its own source?" and got a
false-positive from a node-type scan: both `codegen.eigs` and (after adding
`try`) `frontend.eigs` "compiled OK". But *compiling* a chunk only proves every
AST node type is handled — not that the bytecode is correct. The bootstrap smoke
test (actually *running* the self-compiled compiler) immediately exposed what the
scan missed: a `local` keyword the vendored front-end didn't tokenize, which it
silently misparsed into a stray `local` identifier reference (`undefined variable
'local'` at runtime). Lesson: coverage audits for a compiler must *run* the
output, not just compile it.

## F-OURO-12 — bootstrap fixed point (codegen) achieved — MILESTONE

Two real gaps closed for self-hosting:
- **`try`/`catch`** added to the codegen (`TRY_BEGIN`/`TRY_END` + catch handler).
- **`local`** added to the vendored front-end (tokenize + parse `local NAME is
  expr`); ouroboros already allocates a function-local slot for non-module names,
  so a plain assign node suffices.

With those, **ouroboros compiles its own `codegen.eigs`, and the resulting
self-hosted compiler produces byte-identical bytecode to the C-hosted original**
for a broad test program (fib, comprehensions-with-filter, dict build in a loop,
try/catch, `local`). Locked by `test/bootstrap.eigs` as a fixed-point oracle
(`ouro_compile(P)` before vs after self-compilation must be `==`).

## F-OURO-13 — full self-host achieved; the "front-end self-host bug" was a test artifact — MILESTONE / METHOD

The first attempt at self-hosting the *front-end* too appeared to fail
(`undefined variable 'a'`). Chasing it the same way as F-OURO-9 — isolate, don't
assume — every reproduction passed: the self-hosted front-end tokenized,
*parsed* (identical AST), and *compiled* both source files byte-identically. The
"bug" was an **unescaped quote in the throwaway test harness**: the test program
string contained `["a", "b"]` instead of `[\"a\", \"b\"]`, so the EigenScript
string literal terminated early and `a` became a stray identifier at the test
file's module scope. The compiler was never wrong. (Second time this slice a
divergence pointed away from the real cause — F-OURO-9 blamed C, this blamed the
self-hosted parser; both were elsewhere. The discipline that pays off: reproduce
minimally before believing the diagnosis.)

With a correctly-escaped harness, **the full both-halves bootstrap is a byte-exact
fixed point**: ouroboros self-compiles its front-end *and* codegen, and the fully
self-hosted compiler reproduces the bytecode of its front-end, its codegen, and a
test program byte-for-byte — verified by `test/bootstrap.eigs`. The language
reproduces its entire toolchain.

*Correction:* until F-OURO-53 the test compared the C-hosted compiler with
itself. What a descriptor defines ends with it, so the calls after the two
self-compiled halves reached the original again. Now the self-compiled compiler
does the work inside its own unit and signs it.

## Slice 6 (interrogatives + temporal) — DONE

Closed the front-end grammar mismatch with C. The vendored front-end's old
`<kw> of x` interrogative syntax (which C rejects) is replaced with C's real
grammar, and codegen + a small upstream primitive complete the loop:

- **Front-end:** parse `<kw> is x [at <line>]` (what/who/when/where/why/how) and
  `prev of x`; reserve `prev` and `at`. Node `["interrogate", kind, expr,
  at_expr]`, kinds 0–6 (6 = prev).
- **Codegen:** three-way opcode selection mirroring `compile_ast` —
  `INTERROGATE_NAMED_AT` for the `at` form on an ident, `INTERROGATE_NAMED` for
  who/when/prev on an ident, `INTERROGATE` (value-based) otherwise.
- **OP_LINE:** ouroboros now emits `OP_LINE` per statement (from `_line`
  wrappers) — needed because `... at <line>` reads per-line history; also fixes
  error-message line numbers. Behavior-neutral for stdout, so the bootstrap fixed
  point and all parity tests still hold.

### F-OURO-14 — temporal queries need runtime history; the bytecode bridge didn't carry the signal — GAP → FIXED upstream

`prev of x` and the `at` forms read per-assignment history, which the C compiler
enables as a compile-time side effect (`g_trace_hist`, plus `g_trace_obs_hist`
for the observer-state forms `where/why/how is x at <line>`). The bytecode alone
doesn't carry that signal, so a self-hosted program's temporal queries returned
`null`. Added the upstream builtin **`record_history of flag`** (sets both
history flags); ouroboros's codegen tracks `USES_HISTORY` and `ouro_run` calls
`record_history of 1` before running such a program — mirroring how the C
compiler auto-enables it. All interrogative and temporal forms now match the C
evaluator byte-for-byte.

*Superseded:* the runtime now finds the questions in the bytecode it is given
(`chunk_arm_temporal`), so `USES_HISTORY`, `ouro_run` and that call are gone.

## AOT tensor-value layer + the flatten-bound finding

The AOT now compiles **verbatim** tensor-builtin neural code — Tidepool's exact
`policy_forward(policy, obs)` (a 3-layer MLP built from the `matmul`/`add`/`relu`
builtins over a dict-stored `policy`) compiles and is **byte-identical** to the
VM at full dims (433→64→32→6). This needed an `AotTensor` handle (flat
row-major `double*`) bridging the runtime's nested-list tensor Values, kernels
byte-exact vs `builtins_tensor.c` (raw i-k-j matmul, guarded elementwise add,
clamp relu), dict-field access, tensor params/returns, and list/dict literals.

### F-OURO-15 — the AOT's speedup lives where the VM INTERPRETS, not where it already calls native builtins

Measuring the verbatim policy forward: **VM 2.91s → AOT 2.65s over 4000 forwards
= ~1.1×**, NOT the ~90× a buffer-loop *rewrite* of the same math shows. Two
reasons, both load-bearing for "where is the AOT useful":

1. **The VM's `matmul`/`add`/`relu` are already native C** (`ne_matmul_buf` &c).
   The 90× only appears when the same math runs as *interpreted element loops*.
   Where the VM dispatches to a native builtin, it is already near-native and the
   AOT has almost nothing to take.
2. **The workload is flatten-bound.** Each call flattens the 27,712-element
   nested-list `w1` (≈110M boxed reads / 4000 calls) — a cost **both** the VM and
   the AOT pay. The matmul flops are cheap by comparison. Isolated single-matmul:
   VM 2.69s vs AOT 2.46s = 1.09×. The AOT's only edge is skipping intermediate
   *rebuilds* (small here).

The weights are loop-invariant, so caching the flatten would win — but that's
unsound in general (training mutates weights in place; a pointer-cache goes
stale). **So the dramatic AOT speedups belong to FLAT-BUFFER storage + explicit
loops, not to nested-list tensors + builtins.** The tensor layer is a real
capability gain (consumer code compiles byte-exact; mixed code still gets the big
multiple on its interpreted-scalar parts), but the honest rule is: the AOT
accelerates code the VM *interprets*. The verbatim bench corrected the proxy
bench — the measurement-is-the-moat trap, caught in the act.

### F-OURO-16 — the flat-buffer matvec is bandwidth-bound; output-axis SIMD regresses it

Phase 2b set out to add output-axis SIMD + guard elision to `aot_tensor_matmul`.
Neither applied:

- **No guard to elide.** `ne_matmul_buf` (the VM kernel the AOT matches) is
  *already raw* — the matmul accumulation never calls `num_guard` (the downstream
  `add` guards). So the AOT matmul is unguarded by construction; there is no
  `num_guard` to remove (unlike the user-written buffer-loop matmul of #31).

- **SIMD made it slower.** A hand-rolled output-axis SIMD (vectorize the output
  column `j`, accumulate across `k` in registers) measured **0.144s vs 0.100s**
  for the 433→64→32→6 forward (4000×, SSE2). Reason: it puts `k` innermost, which
  **strides `b` by `cols`**. The plain i-k-j form keeps `j` (the output column)
  innermost — a *contiguous* axpy `o[i,:] += a[i,k]*b[k,:]` that the compiler
  auto-vectorizes and that sweeps `b` linearly, cache-perfectly. For a batch-1
  matvec the kernel is bound by streaming the weight matrix, not by SIMD compute,
  so the contiguous form already wins.

The matmul was therefore left as the contiguous i-k-j (with a comment recording
this so it isn't "optimized" back into a strided SIMD regression). **The Phase-2
speedup was fully captured by the zero-copy view (2a): ~2.8× over the VM, ~28×
over the original nested-list VM** — removing the per-call flatten and the
builtin-dispatch/refcount overhead, not the matmul inner loop.

### F-OURO-17 — the AOT now compiles a full real observer program (dynamics/life.eigs), byte-exact

The earlier dynamics assessment concluded the AOT was a numeric/buffer **subset
compiler**: the observer *primitives* were byte-exact (the t27–t36 harness), but
*real* observer code — built from those primitives via strings, lists, functions,
for-loops, and observed function-locals — didn't compile. That verdict no longer
holds. `dynamics/life.eigs` (Conway's Life: scalar `report` vs the temporal
signature that actually distinguishes a blinker from a block) now AOT-compiles
and runs **byte-identical to the VM, end to end.**

Seven gaps were closed, one byte-exact PR each, with `life.eigs` as the
forcing-function oracle (each fix advanced it exactly one gap):

| gap | what it took |
|---|---|
| value-context `not`/`and`/`or` | `and`/`or` short-circuit returning the operand, not a bool |
| list/string locals, returns, `append` | non-numeric local/return typing + the `append` direct-borrow ref |
| value-context indexing `x[i]` | `aot_index_get` mirroring `vm_index_get` (negative/bounds) |
| `unobserved:` block | bracket the body with the runtime depth counter |
| `for var in iter` | materialize + walk; `collect_assigns` descends for-bodies |
| strings (f-strings, `==`, concat) | already worked; 3 surrounding typing fixes |
| observed functions | per-function observation + env-param seeding |

The observed-function gap was the architectural one and surfaced a debugging
cascade — segfault → infinite loop → `e-310` garbage → byte-exact — each step
localized from the generated C plus a minimal repro:

- A user variable named `g` (life's loop counter) shadowed the emitted global
  `Env* g`, passing a `long` where the Env was expected. The emitted Env was
  renamed to a reserved `__eigs_g`.
- An observed loop var was int-typed, so the *read* used the bare C name (a stuck
  spurious local) while the *write* went to the env — a non-incrementing counter.
  Observed functions no longer int-type their locals.
- A **list**-returning function was treated as buffer-producing, so its result was
  indexed as a `double[]` → garbage. Only buffer-*returning* functions are now
  buffer-producing (`retbuf`); a boxed-list index in numeric context reads via
  `aot_index_get`.

The AOT is still a deliberate subset, but "real observer code doesn't compile"
is no longer the boundary. (*Nested* observed functions were refused until
F-OURO-48 gave every call an environment of its own.)

### F-OURO-18 — AOT soft-keyword frontend support is ready but PIN-GATED — DONE (re-landed at the v0.21.2 bump; #328 postfix alignment landed with v0.23.0 — t49/t50 pin both)

`fuzzdiff.py` found real second-parser drift: the canonical EigenScript parser
(`parser.c`, on EigenScript **main** / `[Unreleased]`) now binds the soft
keywords `prev`/`at` and the six question words as ordinary identifiers in
binding positions, but the AOT frontend (`src/frontend.eigs`) still rejected
them (`unexpected token kw 'at'`). Commit **2adcb31** fixes this — mirrors the
canonical rule in `frontend.eigs`, adds `aot/test/t49_soft_keyword_idents.eigs`,
and isolates the fuzzer's soft-keyword generator from the separate compound-assign
gap (`at += N` → `at is at + N`). It passed locally (full AOT parity + self-host
bootstrap; fuzzdiff clean).

It was **reverted** (d359dec) because the feature is NOT in the pinned VM:
`.devcontainer/Dockerfile` pins `EIGS_REF=v0.19.0`, whose VM rejects soft-keyword
identifiers, so the patched AOT *over-accepts* relative to its oracle and t49
diverged in CI. Per policy, the AOT must byte-match the **pinned** VM, not main.

ACTION (do this with the next `EIGS_REF` bump): when `EIGS_REF` moves to a release
that includes the soft-keyword feature, `git cherry-pick 2adcb31` to re-land the
frontend fix + t49. The cherry-pick also restores the `at += N` → `at is at + N`
generator isolation in `fuzzdiff.py` — **keep it**, or the fuzzer will conflate
"soft keywords accepted" with "compound assignment unsupported" (a separate,
still-open AOT emitter gap). Run `fuzzdiff.py` with `EIGS` pointed at the pinned
VM, never local main.

---

## F-OURO-19 — front-end silently SKIPPED unknown characters → silent-wrong; now RAISES — FIXED

The lexer's catch-all `else: # Unknown character — skip` (frontend.eigs) dropped
any byte it didn't tokenize and advanced — so a construct built from an
unsupported character lexed to a *different, valid-looking* token stream and
compiled to a silently-WRONG program instead of erroring:
- `x += 3` lexed as `x`, `+`, `3` (the `=` skipped) → the expression `x + 3` was
  computed and discarded; `x` never changed.
- `~5` lexed as `5` (the `~` skipped) → printed `5`, not `-6`.
- bitwise `& | ^` were skipped likewise.

The C lexer *rejects* these characters (`unexpected character`); the AOT emitter
genuinely does not yet support compound-assignment / bitwise operators, but the
front-end must FAIL LOUD rather than miscompile. The catch-all now
`throw`s `ouroboros: unexpected character '<c>' at line N`, matching the C
lexer's reject behavior. These can't be **parity** cases (the C VM *compiles*
`+=`/bitwise), so they live as **reject** cases in `test/run.sh` (ouroboros must
exit non-zero). Implementing the operators is the remaining follow-up; this
closes the silent-wrong half. Validated against the pinned v0.19.0 VM: 34
parity + 3 reject + bootstrap fixed point all green.

## F-OURO-20 — front-end OVER-ACCEPTED `true`/`false` as boolean literals → silent-wrong; now plain identifiers — FIXED

The front-end lexed `true`→literal `1` and `false`→literal `0` (a keyword-token
pair, plus parser primaries returning `["num", 1]`/`["num", 0]`). **EigenScript
has no boolean keywords** — the C lexer has no `true`/`false` token; they are
ordinary identifiers and the language uses `1`/`0`. So ouroboros diverged from
the C oracle three ways:
- `print of true` → C: `Error: undefined variable 'true'`; ouroboros: `1`.
- `x is true` → C: error; ouroboros: `x = 1` (silent miscompile).
- `true is 5` (a valid assignment to the name `true` in C) → C: `5`; ouroboros:
  `parse error: unexpected token kw 'is'` (a keyword can't be an lvalue).

Fix: drop `true`/`false` entirely (no back-compat) — removed from `_keywords`,
the lexer's literal-emission elifs, and the parser's primary handling. They now
fall through to the `ident` path and behave as plain names, byte-for-byte with
the C evaluator (undefined unless bound; assignable like any identifier). The
front-end never used them itself, so the bootstrap fixed point is unaffected.
Permanent positive parity case: `test/programs/true_false_are_identifiers.eigs`
(uses them as bound names). Validated against the pinned v0.19.0 VM: 35 parity +
3 reject + bootstrap fixed point all green. (Same silent-wrong class as
F-OURO-19; F-OURO-13: the premise was reproduced minimally before fixing.)

**Superseded at the EigenScript#1647 pin (#1637, the boolean type).** The
language now HAS `true`/`false`: keywords in the C lexer's TOK_IS..TOK_LOCAL
run (so `d.true` is still a dot key), parsed as a postfix-free literal of type
`bool`, compiled to OP_TRUE/OP_FALSE (95/96). The front-end mirrors that
(`["bool", 1|0]`); `true is 5` is a parse error on both sides (reject_one), and
the parity case became `test/programs/true_false_literals.eigs`. The rule this
finding enforced -- mirror the pinned C lexer exactly -- is unchanged; the
pinned lexer moved.

## F-OURO-21 — `+=`/bitwise operators IMPLEMENTED (were reject-only) — DONE

The C VM compiles compound assignment (`+= -= *= /= &= |= ^= <<= >>=`) and the
bitwise operators (`& | ^ ~ << >>`), but ouroboros only *rejected* them
(F-OURO-19 made the front-end fail loud on the unknown characters rather than
silently miscompile). That left a real coverage gap: ouroboros did not cover the
full language the C VM accepts. Now implemented end to end:

- **Lexer** (frontend.eigs): tokenizes `& | ^ ~ << >>`, the two-char compound
  ops `+= -= *= /= &= |= ^=`, and the three-char `<<= >>=` (a new longest-match
  three-char pass precedes the two-char checks).
- **Parser** (frontend.eigs): four new left-associative precedence levels
  inserted between `comparison` and `add` — `bitor | -> bitxor ^ -> bitand & ->
  shift << >>` — mirroring the C chain (src/parser.c). EigenScript's precedence
  is NOT C's: bitwise binds *tighter* than comparison (`4 | 1 == 5` is
  `(4|1)==5` = 1), and shift is looser than `+` (`1 << 2 + 1` = `1 << 3` = 8).
  Unary `~` added alongside `-`. Compound assignment desugars `x += e` ->
  `x is x + e` (AST `["assign", name, ["binop", base, ["ident", name], e]]`),
  matching C's compound_to_op — so it needs NO new codegen.
- **Codegen** (codegen.eigs): `OP_BAND/BOR/BXOR/SHL/SHR` (9-13) in
  cg_binop_code, `OP_BNOT` (16) for unary `~`.

The three former reject cases (`~5`, `6 & 3`, `x += 3`) became the parity
program test/programs/bitwise_ops.eigs (full op set + precedence + bitwise
compound assign), byte-exact vs the C VM. The reject section now uses
genuinely-unknown characters (`@`, backtick, `$`) that both the C lexer and
ouroboros still error on — preserving the F-OURO-19 fail-loud guarantee.
Validated: 36 parity + 3 reject + bootstrap fixed point all green. The bootstrap
fixed point holding is the key check — the front-end+codegen, extended with the
new operators, still reproduce their own bytecode byte-for-byte (self-host
preserved). ouroboros now covers the operator surface of the C VM.

## F-OURO-22 — frontend drift vs the canonical parser closed (pin-safe subset of #57) — FIXED

A differential pass (issue #57) found two silent-class diverges and four
over-rejections in src/frontend.eigs vs the canonical C parser at the
EIGS_REF pin v0.21.2. All six pin-safe items are now implemented:

- **Hex literals** (silent-wrong): the number lexer now mirrors strtod's hex
  acceptance — `0x/0X` + hex digits, hex fractions (`0x10.f` = 16.9375, digits
  a-f count), lone trailing dot (`0x2.` -> 2), binary exponent `p/P` with the
  same lookahead guard as `e` (`0x1p` -> 1 + ident `p`), and `0x` with no hex
  digit lexing as `0` + ident, exactly like strtod.
- **Dot-postfix on literals** (silent parse-acceptance divergence): postfix
  now lives per-primary inside _p_parse_primary, mirroring parse_primary's
  per-kind loops — idents/parens (incl. desugared f-strings)/dicts take
  `.field`+`[idx]`; num/str/list literals and the question-word fallback take
  `[idx]` only; listcomps/null/predicates and the prev/at fallback take NONE;
  a call result (`f of x`) takes no postfix (C's parse_relation returns it
  directly). `[10,20].x` / `"ab".foo` are now parse-rejected like C, and
  `[x for x in l][0]` splits like C (the `[0]` is a discarded statement).
- **Compound assignment on dot/index targets**: `d.m *= 4` desugars re-reading
  the target (C clones the subtree — evaluated twice); `l[i] += e` carries the
  base op as a 5th index_assign element and codegen lowers it via OP_DUP2 →
  INDEX_GET → rhs → binop → INDEX_SET, so target/index evaluate ONCE (proved
  by a side-effecting-index parity case). The AOT emitter throws LOUDLY on the
  compound form (not yet lowered there).
- **F-OURO-18 re-land** (2adcb31, prev/at + question words in binding
  position): cherry-picked now that the pin (v0.21.2) contains the v0.20.0
  soft-keyword change. One deliberate correction to the original: the
  dot/index-assignment lookahead stays gated on plain idents (C gates it on
  TOK_IDENT), and the prev/at identifier fallback takes NO postfix — at the
  pin `prev[0]` splits into `prev` + a discarded `[0]` (upstream #328 changes
  this on main; that alignment waits for the next EIGS_REF bump).
- **Destructuring** `[a, b] is rhs`: statement-level bracket-count scan
  committed on `] is`, identifiers-only pattern (C rejects soft keywords,
  index/field targets, trailing commas), exact-length runtime check via
  OP_DESTRUCTURE_UNPACK + per-name stores. Over-long rhs errors like C
  (a naive desugar to indexed reads would have silently accepted it).
- **Parameter defaults** `define f(x, k is 2)`: parsed like C (trailing-only,
  required-after-default is a parse error), fires only for MISSING args
  (explicit null stays null), default expr evaluated at call time in the
  callee env. Codegen emits the same OP_DEFAULT_PARAM prologue as the C
  compiler. **Runtime gotcha discovered:** the pinned VM pre-allocates env
  slots only when local_count > param_count, and OP_SET_LOCAL *silently
  drops* writes to slots >= env->count — so a defaults prologue in a function
  with no body locals wrote into a nonexistent slot on an underfed call.
  codegen pads one never-read local slot ("__defaults_pad") to force the
  reserve. The AOT emitter throws loudly on defaults (its calling convention
  has no argc).

NOT implemented at the v0.21.2 pin (deliberately): statement-terminator
enforcement (upstream #326) — unreleased at that pin; enforcing it then would
have over-rejected vs the pinned oracle. Landed with the v0.23.0 bump below.

New parity programs: hex_literals, compound_index_dot, destructuring,
param_defaults, soft_keyword_binding (41 programs + bootstrap green); three
new reject cases (`[10,20].x`, `"ab".foo`, `5 .foo`); AOT harness 49/49 green
against the pinned runtime. The bootstrap fixed point holding again proves the
extended front-end+codegen still reproduce their own bytecode byte-for-byte.

**Pin bump to v0.23.0 (follow-up):** EIGS_REF moved v0.21.2 → v0.23.0 and the
two mirrors deferred above landed:

- **Statement terminator (upstream #326)**: `_p_end_statement` now runs at
  the simple-statement return points (assign, compound assign, destructure,
  local, return, break, continue, import, expression statement) — leftover
  tokens are a parse error, "one statement per line". Block statements
  (if/for/loop/define/try/match/unobserved) consume their own DEDENT and
  deliberately do NOT get the check. New reject case `x is 2 x is 3`;
  reject_one now also asserts the C oracle rejects, so a reject case can't
  rot into a valid program the front-end wrongly refuses.
  **Upstream #326 gap found (surface upstream):** the C parser's DOT-/INDEX-
  assign paths return WITHOUT the terminator check — `d.k is 2 3`,
  `d.k += 5 6`, `l[0] is 8 9`, `l[0] += 1 4` all silently DISCARD the
  trailing token at v0.23.0 (verified vs the oracle; parser.c's member-
  assignment lookahead has no p_end_statement). The frontend mirrors the gap
  (oracle wins — enforcing there would over-reject) and locks it in with
  parity program stmt_terminator_gap.eigs, which doubles as a canary: it
  starts failing the moment a future pin closes the gap.
  **Closure:** the canary fired at the v0.24.0 pin bump — upstream #351 closed
  the dot-/index-assign gap, so stmt_terminator_gap.eigs was retired and the
  cases now live as reject_one entries in test/run.sh (which assert the C
  oracle also rejects).
- **Soft-keyword postfix (upstream #328)**: the prev/at identifier fallbacks
  take the FULL dot+bracket postfix chain, and the question-word fallback is
  full postfix too (dot AND bracket — verified vs the oracle: `how.k` works
  in a `for how in [{"k":1}]:` loop). Consequence, verified vs the oracle:
  `prev[0] is 9` at statement level is a PARSE error at v0.23.0 (the fallback
  takes the postfix as an expression; the leftover `is` hits #326) — the
  dot/index-assign lookahead stays gated on plain idents. New parity programs
  soft_keyword_postfix.eigs + aot/test/t50_soft_postfix.eigs;
  soft_keyword_binding.eigs's old "fallback takes no postfix" tail updated.
- **`__defaults_pad` STAYS** (upstream #348 chose runtime-error over
  auto-reserve): out-of-range OP_SET_LOCAL now raises "SET_LOCAL slot N out
  of range" instead of silently dropping, so the pad is the legitimate slot
  reservation — without it the defaults prologue would raise on every
  underfed call. Comment updated; defaults verified against the new oracle.

## F-OURO-23 — AOT lacks a whole-list user-fn param class; #355 paren args throw LOUDLY — FIXED (#64 inc. 2)

The v0.24.0 bump mirrors upstream #355 (parens always mean one argument) in
`frontend.eigs` (a parenthesized literal list carries a 3rd marker slot) and
`codegen.eigs` (marked lists never spread) — the self-host tier proves full
parity (`test/programs/paren_no_spread.eigs`). The AOT emitter honors the
marker at both user-fn call sites, but its param specialization has no
generic "whole list" class (`func_ptypes`: num default / dict / tensor /
buf from body usage), so `f of ([a, b])` to a user function emits
`emit_num(list)` → **loud build-time throw** ("emit_num on non-numeric node
list"). That failure mode is correct per the contract (loud beats silent
spread, which is what pre-mirror emission would have produced — a silent
semantics divergence from the v0.24.0 oracle). Lifting the limit means a
generic `Value*` param class inferred when call sites pass non-numeric
wholes; do it when a real AOT consumer needs it. No AOT-tier test can pin
the new semantics in-envelope (whole-list args, defaulted params, and
under-arity calls are all unsupported there — each throws loudly), so the
self-host program IS the parity proof for this bump; the existing tN suite
pins that bare spread is unchanged.

**v0.27.0 bump update (upstream #405, one call rule):** a bare literal list
after `of` is now ALWAYS an argument list at every count, so `f of [x]`
passes ONE arg (the element) and is **in-envelope** — the AOT's dedicated
1-element throw ("call f of (x), not [x], for a single arg") was removed
from `emit_args`, and `codegen.eigs` dropped its count!=1 no-spread guard
(mirroring the dropped count>1 guard in the canonical `compiler.c`).
Whole-list args to user fns now arise only via the #355 paren form
`f of ([x])`, which still hits the `emit_num(list)` loud build-time throw
described above — the TRACKING status (no generic `Value*` param class) is
unchanged. `test/programs/call_convention.eigs` pins the new rule at the
self-host tier.

**#64 inc. 2 update — the generic `Value*` param class lands (FIXED):**
`func_ptypes` gains class `"gen"`: a param whose body dispatches on
`type of x` (checked before the buffer rules — `len of x` beside a type
dispatch used to classify buf and die on string input at aot_buf_len's
runtime guard), or that is passed onward at an already-analyzed function's
gen position (`find_gen_param_use`, one-pass in definition order like the
buf propagation; a miss stays num and fails loudly at the call site). A
gen param is a C `Value*` kept BOXED: reads route through the existing
value machinery (emit_val hands out an incref'd name; builtin calls go
through `aot_call_name`, indexing through `aot_index_get`, arithmetic
through the binfn value ops), so any runtime type the VM accepts flows
byte-exact — string-or-buffer polymorphism costs nothing new. A gen name
in a PURE-numeric C context joins the buf/dict/tensor loud build throw
(the VM raises there for non-numbers; a number reaching it is
conservatively rejected too — loud beats aot_num's silent 0.0), and
REBINDING a gen param throws (the env-set fallback would leave the C name
stale — a silent-divergence class). `return`ing a gen param whole makes
the function `Value*`-returning (`return_node_is_boxed`). With this, the
whole checksum surface — `_blen`/`_byte` type dispatch, str AND buffer
args to user fns, `ord`/`char_at`/`buf_get`/`buf_len` on generic
operands, the #355 paren whole-list form — compiles and matches the VM
byte-for-byte (CRC-32/Adler-32/sum8 on the pinned vectors), plus 150
fuzzdiff programs with 0 divergences / 0 gaps. `aot/test/
t54_generic_params.eigs` pins the class, the propagation, and the paren
whole-list arg. The README bench (n=5 medians, same PR) closes #64's
acceptance: verbatim checksum ~2.0× (the boxed generic path keeps the
VM's dispatch overhead), buffer-monomorphic variant ~17× — the generic
class buys COVERAGE (real polymorphic stdlib code compiles at all), the
specialization ladder stays the multiplier.

## F-OURO-24 — hex literals became a LEXED form upstream (#378); frontend follows at the next pin bump — FIXED (v0.25.0 bump)

EigenScript #378 (merged to main 2026-07-03, UNRELEASED — not in the
v0.24.0 pin) ends the strtod delegation for hex: the canonical lexer now
consumes `0x`/`0X` + hex digits itself, on every profile, and the
accidentally-accepted hex-FLOAT forms (`0x10.f`, `0x1p4`) are loud parse
errors instead of numbers. (Found by EigenOS M12: the freestanding
mini_strtod has no hex path, so `0xFF` parsed hosted and lexed as `0` +
ident `xFF` on bare metal.)

`frontend.eigs` today mirrors the v0.24.0 oracle exactly — hex ints AND
hex fractions AND p/P binary exponents (the lookahead-guarded block near
line 312) — so per the pin rule there is NOTHING to change yet: switching
early would flag false drift against the pinned VM. When `EIGS_REF` moves
past #378, in the SAME bump:
- drop the hex-fraction and p-exponent paths (hex digits only; `0x` alone
  still lexes as `0` + ident `x`, which #378 keeps);
- add parity programs: hex-int forms (case, adjacency, `0xFF+1`) plus
  `reject_one` cases for `0x1p4` / `0xA.8` (the C oracle now rejects them
  too, so reject parity is assertable);
- re-run both harnesses against the new pinned oracle.

EXECUTED with the v0.25.0 bump (2026-07-04): frontend.eigs lexes hex
integers itself (digit accumulate via _hex_val — `num of "0x…"` no
longer involved, so the value path is profile-independent too); the
fraction/p-exponent paths are deleted; the decisive-prefix behavior
(`0x`/`0x.8` → `0` + stray ident, loud) falls out of the plain-number
fallthrough with no special case. Frontend review during the flip also
CAUGHT AN UPSTREAM RESIDUE: #378's first cut still let glibc strtod see
`0x.8` (hosted 0.5, freestanding parse error) — fixed upstream in the
same release (decisive-prefix in lexer.c; suite [50b] gained rejects
for 0x1p4/0x.8/0x), so the reject_one cases here assert against a
genuinely closed oracle. hex_literals.eigs re-cut to the integer-only
contract; reject_one gains the three forms.

## F-OURO-25 — for-in loop vars were unreadable in numeric contexts; `f of null` emitted zero-arg calls — FIXED (#69, #70)

Both found while building the #67 keyword test; both were LOUD build
breaks, not silent divergence.

**#70 (loop var):** the `for` emitter binds the loop var in the env
(`aot_set` each step), but `emit_num`'s ident case emitted a bare C name
for every unobserved ident — valid only for names declared as C doubles
(module globals in `nm`, numeric params/locals in `fnm`). A numeric-context
read of a loop var (buffer index, `index_assign` RHS) emitted an
undeclared identifier. Fix: `emit_num` idents not in `nm` read boxed via
`aot_num(aot_get(...))`, mirroring `emit_val`'s ident path. Fixing that
unmasked the value-context half: `emit_val`'s index case routed EVERY
target through the env, so a C-local buffer indexed by a boxed numeric
(`t + u[j]`) fetched null — now a `bt` ident target reads elementwise via
`make_num(aot_buf_get(...))` (same VM index semantics, loud on error).

**#69 (null call):** every user fn has >= 1 param — a zero-param
`define f()` gets an implicit unused `n` from BOTH parsers (parser.c and
frontend.eigs agree) — yet `emit_args` lowered a `null` argument to zero
C args, so `f of null` (the only way to call the zero-param idiom) was
always invalid C ("too few arguments" vs the `(double n)` signature). Fix:
when the single param is never read in the body (`nullok`, computed at
registration), the call site passes a dummy 0; a callee that READS its
param rejects `of null` with a loud build-time throw (the VM binds null,
which has no C numeric equivalent — guessing 0 would be the silent-wrong
outcome this repo forbids).

`aot/test/t51_nullcall.eigs` + `t52_forvar_numctx.eigs` pin both. Bench
note while validating: a stale `aot/build/libeigsrt.a` compiled from local
main (7 commits past the pin, incl. upstream #465 observer changes) made
t32_report diverge — false drift, gone once the lib was rebuilt from the
pinned worktree. The lib cache is mtime-keyed, and a freshly-added
worktree has OLDER mtimes than a lib built minutes before, so switching
`EIGS_DIR` does NOT auto-rebuild: `rm aot/build/libeigsrt.a` when moving
between runtimes.

## F-OURO-26 — bitwise operators land in the AOT (#64 increment 1); two silent-wrong classes made loud/correct on the way — FIXED (#73, #74)

The checksum forcing function (#64) drove four connected changes:

**Bitwise infix + unary (~).** `& | ^ << >>` emit the VM's INT_BINOP
exactly: int64 two's-complement over the numeric value, shift counts
masked to 0..63, and the final `(double)` cast is the VM's own last step
(always finite → no num_guard, byte-exact by construction). Unary `~` is
OP_BNOT. #73 was the pre-existing silent-wrong here: emit_num's unary
case treated every non-`-` op as logical not, so `print of (~5)` gave VM
-6 / AOT 0 — emit_num and emit_val now dispatch unary ops explicitly and
throw on anything unknown. `t53_bitops.eigs` pins the semantics
(masking, negative operands, precedence, boxed loop-var operands, the
CRC-32 inner loop).

**#74 — one signature authority.** The forward proto typed params from
registration-time `iparams` (index-forced only) while the definition
used `infer_int` (also int-by-assignment, e.g. the shadowing `local n is
0`) — gcc "conflicting types" on `_crc_init`. emit_function now records
its computed sig in `g_fsigs`; definitions are emitted first (into a
buffer) and protos are DERIVED from the recorded sigs, so the two can
never disagree. `iparams` is gone.

**Value-typed C names vs the env.** A buffer/dict/tensor param or local
is a C variable, NOT an env binding — but emit_val's ident case read the
env for every name (silent null: `type of x` on a buf param always took
the string branch), and after the #70 boxed fallback emit_num would have
done the same (aot_num(null) = 0.0, a wrong number). Now: emit_val hands
out the C name (increfed; tensors serialize via aot_tensor_to_value);
emit_num THROWS for Value-typed names in a numeric context (the VM
raises there). This is what turned the checksum probe from
compiles-and-prints-garbage into a loud build error at `_byte`.

**Buffer class guards.** The buf param class is inferred from usage, so
an out-of-envelope input (string reaching a buf param — checksum's
polymorphic `_blen`) misread the value union silently. A str/num literal
to a buf param now throws at BUILD time (no longer: the function can have a
branch for it, F-OURO-54, `t1398`); the aot_buf_* helpers type-check
at runtime (cold, predictable branch — in-envelope programs never take
it): `h of s` with s a string global now dies "buffer op on a non-buffer
value" instead of printing union garbage.

Zero-arg calls: `f of []` (the #405 one-call rule, checksum's
`_crc_init of []`) joins `f of null` in the #69 lowering, and nullok is
now `param_unread` — the incoming value is dead if the body rebinds the
param (straight-line prefix scan) before any read, which is exactly the
`_crc_init` idiom. Branch-local first assignments deliberately don't
count (conservative → loud).

Still open for #64: the generic Value* param class (string-or-buffer
polymorphic params — `_blen`/`_byte` dispatch on `type of x`), `ord`/
`char_at`/`buf_get`/`buf_len` builtins on generic operands, and str args
to user fns. The probe now fails loudly at the first of these.

Negative cases (zero-arg-to-reading-callee, str-literal-to-buf-param,
runtime non-buffer guard) are verified manually — the AOT harness has no
reject tier yet; worth adding one when the envelope work continues.

## F-OURO-27 — builtin call sites didn't mirror the one call rule: a 1-element bare list passed a 1-wrapper, a SILENT wrong value — FIXED (#64 inc. 2)

The v0.27.0 bump (#68) mirrored upstream #405 at USER-fn call sites
(`emit_args`) but not at builtin call sites: `emit_val`'s fallback emitted
`aot_call_name(name, <literal list>)` for any bare literal list. The VM
packs builtin args as: 1 arg → the raw value, 0 or >1 → a list — so for 0
and >1 elements the literal-list emit is coincidentally equivalent, but a
1-element bare list diverged: `buf_from_list of [[49, …]]` handed the
builtin `[[49…]]` (a 1-wrapper) where the VM hands it the inner list. The
checksum probe caught it as compiles-and-prints-wrong-numbers — the exact
worst-outcome class this repo forbids — CRC/Adler/sum8 of a buffer built
that way were all wrong while the string paths were byte-exact. The fix
lowers a 1-element bare literal list to its ELEMENT at the
`aot_call_name` emission site (paren-marked #355 lists still pass whole,
matching the VM). Pinned by t54's `buf_from_list` construction; the
zero-arg builtin case (`f of []` → empty list on both sides) was already
equivalent and unchanged.

## F-OURO-28 — spec_audit lands: the tape names the AOT's missed specializations, with evidence instead of guesses (#65 inc. 1)

PGO against ephemeral samples is the incumbent move; ours is auditable —
an EIGS_TRACE tape is byte-exact, replayable, committable profile
evidence. Increment 1 is the instrument: `compile.eigs --dump-inference`
prints one deterministic record per name (scope, role, inferred storage
kind mirroring the ASSIGN path's actual dispatch, first-assignment line),
and `aot/tools/spec_audit.eigs` joins that dump against a tape's
`A name=value` records: a name inference boxed whose every traced value
was numeric is a MISSED site, ranked by assign count (the profile
weight). Both stages are byte-for-byte deterministic on the same inputs
(verified by double-run diff).

**Tape discovery en route:** docs/TRACE.md says `A` records track
top-level bindings, but function locals ALSO land on the tape — by name
only, no scope qualifier (checksum probe: `c` ×2324 aggregating
`_crc_init.c` + `crc32.c`). Counts therefore aggregate across same-named
scopes, but numeric-STABILITY survives aggregation (all values numeric ⇒
each scope's values numeric), so function-scope verdicts are sound and
reported as MISSEDLOCAL with the aggregation caveat; mixed-type
aggregates are AMBIG (no attribution), never guessed. Upstream doc drift
to surface.

**First evidence set (checksum probe + the full tN corpus):** the
dominant missed class is the for-in boxing cascade — the loop var is
env-boxed by design and every accumulator whose RHS reads it (or an
env-boxed list index, or a value-semantics and/or) is demoted too, while
the tape proves them stably numeric (t42: 10 sites; t47/t52: 4 each;
t49/t53: 2 each; t39: 3; everything else fully specialized — also useful:
the audit CONFIRMS full specialization on 40+ programs). Top-ranked site:
**crc32's `c` (line 53, 2324 assigns)** — precisely the variable behind
the checksum bench's 2.0× generic vs 17× monomorphic gap, now named by
runtime evidence. That demotion chain (`is_num_expr` rejects
boxed-target index reads → the accumulator goes env-boxed) is #65
increment 2: fix it, prove n=5, close the acceptance loop.

## F-OURO-29 — the numeric-or-raise rule: spec_audit's top finding fixed, measured, and the loop closed (#65 inc. 2, DONE)

The fix for F-OURO-28's top-ranked site is a CLASSIFIER upgrade, not a
special case. `is_num_expr` now claims a binop under any op the VM defines
ONLY for numbers (`- * / % & | ^ << >>` — oracle-verified: no string/list
repeat, no coercion, every non-numeric operand raises "cannot apply")
REGARDLESS of operand classification; `+` (polymorphic: str+str concat)
is claimed when EITHER side is provably numeric; `and`/`or` with both
sides numeric return the operand via a short-circuit C ternary. The
greatest-fixpoint pass therefore stops demoting accumulators whose RHS
reads a boxed name — the for-in cascade and crc32's env-list table read.

Soundness hinges on LOUD boxed reads: a boxed operand now emits through
`aot_num_ck` (error+exit where the VM raises) instead of `aot_num`'s
silent 0.0 — the boxed-ident (#70) and boxed-index paths were upgraded
too, converting a pre-existing silent-tolerance into a faithful loud
failure (planted fault: `[1,"a"]` element through `*` dies at the same
point on both tiers, exit 1, after identical prior output). The AOT has
no try/catch, so a VM-catchable raise can't diverge. `emit_num` gained
the generic boxed-call fallback (`aot_num_ck(emit_val(call))`, reusing
the one-call-rule arg packing) for builtins in numeric contexts.

Two regressions caught in-increment by the harness, one latent: the rule
pulled `len of xs - 1` (xs a boxed LIST) into `is_int_expr`'s
unconditional len-of claim → `aot_buf_len` on an undeclared C name
(t45 BUILD FAIL). is_int_expr/emit_int now gate len-of on a new g_btmap
scope mirror (they read globals, unlike the bt-threaded emitters); the
dot/sum/norm/len emit_num fast paths got the same bt gates, with
is_num_expr's dot claim tightened to match exactly (a wider claim than
the emitter intercepts = infinite recursion through the fallback).

Results: probe re-audit **1 → 0 missed** (crc32's c is a C double);
corpus re-audit rescues every demoted accumulator (t39 3→0, t42 10→5,
t47 4→2, t52 4→2, t49 2→1, t53 2→1) — every survivor is the for-in
loop var itself (boxed by design; the next lever, now cleanly isolated).
Measured n=5 medians: verbatim checksum 2.70s → 2.14s (−21%,
byte-identical), ~2.5× over the VM. Both harnesses + 150 fuzzdiff
programs green against the pin. t55 pins the rule (cascade accumulator,
env-list-element arithmetic, boxed len shapes, numeric and/or operand
semantics, str+str unaffected). #65's acceptance is complete: tool on
2+ real programs, top site fixed with an n=5 win, byte-deterministic
audit.

## F-OURO-30 — for-in loop vars unbox to C doubles; two pre-existing post-loop divergences surfaced by the oracle probes — FIXED (spec_audit follow-on)

The last MISSED class the audit isolated (boxed-env-for) is gone for
unobserved/untraced programs: when the iterable provably yields numbers
(the range builtin un-shadowed, a C buffer, or an all-numeric list
literal), the loop var binds a C double per iteration — the env
write/read round-trip disappears from the loop. The materialization is
KEPT (aot_iter_len/aot_iter_get over the built Value), so range's exact
semantics (fractional/negative args) ride the runtime's own builtin; a
buffer iterable reads elementwise via aot_buf_get_i; list elements take
aot_num_ck (never fires in-envelope — the recognizer proved them
numeric). A name bound by both an eligible and an ineligible loop is
POISONED and stays boxed everywhere (two loops sharing a name must agree
on storage); a for-var naming a BOXED module global stays boxed (the VM
mutates it via SET_NAME — a local C double would silently shadow); and
observed/traced programs keep the boxed path (slots and history must see
the bindings — t49's `prev of x` makes its numeric `what` loop var
correctly stay boxed, and the audit now reports that honestly rather
than as a missed win).

Scope semantics are ASYMMETRIC in the VM, which the oracle probes pinned
down (and shipped main got wrong in one case):
- FUNCTION scope: the var owns a slot; post-loop reads see the last
  iterate. Unboxed vars get a function-top C decl — byte-exact (t56's
  last_of/reuse), including a param reused as the loop var.
- MODULE scope: the VM LOOP-SCOPES the binding — a post-loop read raises
  'undefined variable' even after a non-empty loop. The boxed emission
  silently served the stale last value (a pre-existing silent divergence
  on main, found by probing during this work). Unboxed module vars are
  declared INSIDE the loop's C block, so a post-loop read is an
  out-of-scope name — a loud BUILD error where the VM raises at runtime.
  Unrecognized (still-boxed) module loops keep the old silent behavior —
  narrower now, noted here rather than silently tolerated.
- Pre-existing and UNCHANGED: reading a function for-var after a
  ZERO-iteration loop gives VM null vs AOT 0 (the boxed path already
  diverged the same way via aot_num(env-miss)). Pathological shape; on
  the ledger, not worth a Value-typed loop var.

Audit re-run: t42/t47/t52/t53 all report zero missed; the only corpus
survivor is t49 (traced — correctly boxed). Measured n=5 medians on a
2M-iteration module for-in accumulator: AOT 0.75s → 0.55s (−27% vs the
boxed emission, byte-exact both ways), VM 1.09s → the AOT is now ~2.0×
there. Residual cost is the materialized range list + per-element
incref/decref — open-coding range iteration is the next lever if a
consumer needs it. t56 pins the shapes (range/list/buffer iterables,
the poisoned mixed-name case, post-loop function reads, param reuse,
nested loops); the module post-loop build-refusal is verified manually
(no reject tier yet, same note as F-OURO-26).

## F-OURO-31 — first full adversarial review of the self-host tier: 8 silent-wrong/silent-accept miscompiles vs the v0.39.0 oracle — FIXED (#99); the still-unsupported envelope is now named

External review + differential probes (#99) found eight live divergences,
all in the repo's named worst-outcome class (silent wrong values or silent
acceptance, none previously on this ledger). All eight are fixed by
mirroring the pinned parser.c/lexer.c, each with a case that fails on
pre-fix main:

1. `not` sat between `and` and comparison; parse_unary_body puts it at
   UNARY tightness. `not x + 1` was `not (x+1)` — silent wrong values in
   BOTH compilers (shared frontend). test/programs/not_unary.eigs +
   aot/test/t63_not_unary.eigs.
2. The `local` qualifier was dropped to a plain assign, so a `local`
   shadowing a module name MUTATED the module binding. The assign node now
   carries a 4th local_only element; cg_store_name mirrors
   emit_assign_for_tos (existing slot wins; a no-slot `local` on a module
   name binds by NAME in the frame env via OP_SET_FN_NAME_LOCAL — exactly
   C's route, so nested closures and `prev of` see the shadow; module
   scope emits SET_NAME_LOCAL). The AOT refuses a module-shadowing
   `local` loudly (its plain-assign path writes the file-scope C global);
   non-shadowing `local` is unchanged-correct.
   test/programs/local_shadow.eigs.
3. The catch variable ignored an existing local slot (F-OURO-8's class):
   catch bound by name while reads went via GET_LOCAL — stale value.
   Fixed twice over: the slot-check from the `for` emitter for param
   names, plus the env-bound pre-scan (below) which keeps non-param catch
   names off the slot path entirely, so `prev of e` reads real history.
   test/programs/catch_slot.eigs.
4. Unterminated string/f-string/brace-expression at EOF lexed silently,
   swallowing every following line at rc=0; now loud like lexer.c
   ("unterminated string"). must_reject cases.
5. A dedent matching no outer indent level was accepted (block structure
   silently changed); now loud like lexer.c. must_reject case.
6. Interrogative/temporal drift: operands and at/when qualifiers are full
   parse_expression (was primary — `who is y + 1` over-rejected); the
   #868 `when <N>` qualifier is mirrored (OP_INTERROGATE_NAMED_WHEN 93;
   vm_run_bytecode's chunk_arm_temporal arms the occurrence ring itself,
   #831); `prev of <literal>` raises "'prev of' requires a variable name"
   (#634) instead of silent null. test/programs/interrogative_expr_when.eigs
   + must_reject.
7. F-string brace bodies with leading whitespace spliced a stray indent
   token; the sub-lex now drops indent/dedent like the C lexer (#334).
   test/programs/fstring_brace_ws.eigs.
8. Token-class drift: `for`/listcomp expected ANY keyword where C expects
   TOK_IN exactly (`for x of` was accepted — must_reject now), catch
   expects the `catch` keyword; lambda params take the full
   tok_is_ident_like set (soft keywords — `(prev) => prev + 1` was
   over-rejected); `%=` lexes and desugars end to end.
   test/programs/lambda_soft_params.eigs + compound_mod_assign.eigs.

ROUND 2 (blind-critic review of PR #105): the first cut mirrored only the
SLOT arm of emit_assign_for_tos and missed its escape pre-scan — the C
compiler keeps three name classes OFF the slot path and binds them via
OP_SET_FN_NAME_LOCAL (frame env, skipping loop envs), because slot-locals
are anonymous at runtime: invisible to the name-keyed history/observer
opcodes (INTERROGATE_NAMED/_AT/_WHEN) and to nested closures' GET_NAME.
Four oracle-backed divergences fell out (`when` on a fn local → null; a
nested define reading a `local` shadow → module value; `prev of` a local
shadow → null; `prev of` a catch name → null). cg_func now runs
cg_scan_name_bound (the mirror of scan_for_captures +
scan_for_interrogated + scan_for_env_bound): names referenced by nested
define/lambda bodies (minus their own params), ident operands of any
interrogate form (every kind incl. prev), and catch/listcomp names bind
by name; params keep slots (they ARE name-visible in the VM call env —
resolve_local wins first in C too); everything else stays slot-fast.
This also fixed `prev of` on ANY plain function local (round 1 had it
down as a pre-existing tail). Pinned by
test/programs/interrogate_fn_scope.eigs, lambda_capture.eigs and the
round-2 sections of local_shadow.eigs / catch_slot.eigs — each fails on
the pre-scan-less first cut. The lambda arm (OP_CLOSURE descriptor,
expression body) now supports captures through the pre-scan; its loud
guard remains only for the theoretically-unreachable non-param-slot
escape.

ROUND 3 (blind-critic review of the round-2 cut) finished the mirror —
two more misses, both critic-confirmed against the pin:
(a) the in_outer arm was absent: a nested define writing an ENCLOSING
function's name allocated its own fresh local (silent wrong; on pre-#99
main the read side was a loud undefined-variable — round 2's pre-scan
alone had converted loud to silent). cg_new now carries the lexical
`enclosing` chain and cg_name_in_enclosing mirrors name_in_enclosing
(each enclosing FUNCTION's slot locals + name-bound set; the walk stops
at module scope). cg_store_name's function-scope arbitration is now
emit_assign_for_tos's, in order: (1) existing SLOT wins (C resolves
locals before every escape check); (2) pre-scanned NAME-BOUND →
OP_SET_FN_NAME_LOCAL; (3) not in_outer, not in_module AND not in_globals
→ local-eligible, fresh anonymous slot (`local` included); (4)
ineligible + `local` → OP_SET_FN_NAME_LOCAL (the explicit shadow); (5)
ineligible plain assign → OP_SET_NAME (outward mutation of the
enclosing, module or GLOBAL binding). The in_globals term landed in
round 5 (critic round 4): C consults the compile-time global env —
which for a main-program compile is the BUILTIN registry — so
`define f as: len is 5` really clobbers the global `len` (VM-verified;
the mirror had fresh-slotted it, a pre-existing silent-wrong on main).
cg_is_builtin probes the runtime registry via a cached
type-of-eval check; ouro_compile is never behind a load_file/import
module boundary, so C's g_compile_module_boundary disable never applies.
test/programs/builtin_name_write.eigs pins the plain-write, nested-write
and local-shadow shapes; builtin_name_clobber_err.eigs pins the
acceptance shape (both sides die "cannot call num" after the clobber) —
both failing at the round-3 cut.
test/programs/enclosing_scope.eigs pins read-modify-write,
write-only, two-level nesting, sibling isolation, param shadow, and
local-shadow + nested write — all byte-exact, failing at the round-2
cut.
(b) the unified pre-scan walker descended into listcomps for the
interrogated class, but C's scan_for_interrogated has an explicit
AST_LISTCOMP no-op — an interrogate operand appearing ONLY inside a
listcomp body must NOT name-bind the outer variable, and the VM really
answers null there (`[prev of y for v in xs]` on a slot-local y). The
walker now carries the boundary (captures and env-bound still descend,
matching scan_for_captures / scan_for_env_bound).
test/programs/listcomp_interr_boundary.eigs pins the null AND the
arming-interplay contrast (an outer interrogate name-binds y, after
which the inside query answers) — oracle-verified, failing at the
round-2 cut.
Superseded: since EigenScript#1075 a question inside a comprehension is the
function's own, the VM answers it, and the fixture pins that (F-OURO-53).

STILL-UNSUPPORTED envelope at the self-host tier, previously untracked:
`match` (OP_MATCH), `import` (OP_IMPORT) and `unobserved:` (the signature
perf lever, EigenScript#915) throw LOUDLY at compile; predicate-of value
forms (`converged of x`) die LOUDLY at runtime ("cannot call num" — the
VM's OP_PREDICATE_NAME path is not emitted); of the appended observer
opcode family (PREDICATE_SLOT/NAME 87/88, OBSERVE_VALUE_SLOT/NAME 84/85,
REPORT_*, TRAJECTORY_*) only INTERROGATE_NAMED_WHEN 93 is emitted.
CAUTION — one form is NOT loud: `report of x` compiles as a plain builtin
call and SILENTLY answers "equilibrium" where the VM classifies for real
(pre-existing, reproduces on pre-#99 main) — that, plus bare
interrogative statements being accepted where C compile-errors, is
tracked in #106. The AOT additionally refuses, loudly at build time:
`when` (no occurrence-ring seam), module-shadowing `local`, and — round
6 — a plain function-body write to a BUILTIN name (the in_globals class:
VM semantics clobber the global binding, the AOT's plain-assign path
would make a C local — a silent wrong value on pre-#99 main; `local
<builtin>` shadows, params named after builtins, and builtin reads keep
working). aot/test/run.sh still has no reject tier (F-OURO-26's note),
so the three refusals are verified manually per change; the exact
refusal lines are recorded in PR #105. Growing any of these is new
work, not a bug; this entry is the ledger naming them.
Superseded: at the self-host tier `match`, `import`, `converged of x`, `report of
x` and the other questions to the observer compile and answer like the VM
(F-OURO-53). Only `unobserved:` is still refused there, at compile time (#250).

## F-OURO-32 — the AOT silent-wrong family falls: full VM comparison semantics, per-call envs for boxed locals, builtin-return typing, loud negation/observed reads, clean uncaught-error death, tensor shape guards — FIXED (#100, #103)

The 2026-08-16 adversarial review (#100) named a connected family of
missed branches in the loud-throw discipline; all landed in one pass,
byte-exact-beats-loud-beats-silent:

1. **AOT_CMP is the VM's NUM_CMP now.** num/num compare, str/str
   byte-wise strcmp with the operator applied to the strcmp result, and
   the VM's exact `cannot compare X and Y with 'op'` (EK_TYPE) on any
   other pair — the old macro answered 0 for EVERY non-num/num pair
   (`"a" < "b"` → 0 silently; `1 < "a"` ran past a VM stop). Type names
   mirror slot_type_name: null now reports "null" (#370) on each
   path (literal, dict miss, list element). t64 (parity) + t65 (_err).

2. **Boxed function locals get a per-call env.** String/list/dict/null
   locals and still-boxed for-in vars lived in the ONE global env:
   recursion clobbered outer frames (`f(2)` printed inner0/inner0/inner0
   for inner0/1/2) and locals leaked into module scope (`print of msg`
   after the call printed the value where the VM raises). Each function
   with boxed locals now allocates `Env* __eigs_l = env_new(NULL)` per
   invocation, freed on every return path (emit_return wraps returns;
   the value is computed into a temp BEFORE the env dies). Read tiers
   mirror the VM's opcodes: __eigs_l misses are GET_LOCAL null (unset
   slot — branch-conditional first assignment); __eigs_g reads go
   through aot_get_named, which raises the VM's `undefined variable`
   (GET_NAME) instead of the old silent make_null. Module-bound names
   (any gnm/gbt key) deliberately stay global — a plain fn assign to one
   is the VM's outward mutation. Observed/temporal functions keep Part
   2a global routing (their existing guard rejects the nesting/recursion
   that clobbers). `local` shadowing ANY module binding (boxed globals
   included now, not just numeric/buffer) refuses loudly at build. This
   unblocks #86's dpll_rec class. t67 (parity) + t68 (_err).

3. **func_ret_type sees builtin returns and string concatenation.**
   is_boxed_node now consults BOXED_RET_BUILTINS (`return trim of v`
   declared double, aot_num returned 0 where the VM returns "hi") and
   claims `+` chains carrying a string literal (the fuzz seed-6 shape:
   `tag is "a" + (str of n); return tag` — same silent 0 through the
   local's rhss). What still reaches the double-return coercion dies
   loudly via aot_num_ck_at, never aot_num's silent 0. t69.

4. **Observed-mode ident reads are checked** (the one branch F-OURO-29
   missed): `aot_num(aot_get(...))` → `aot_num_ck_at(env_read(...))`.
   A string reaching arithmetic in an observed program dies where the VM
   raises `cannot apply` (AOT message text differs — verified manually,
   same point, same rc, like F-OURO-29's planted faults).

5. **emit_val unary `-` is OP_NEG**: aot_neg negates a number or raises
   the VM's exact `cannot negate non-numeric`; the old aot_num coercion
   printed 0 for `-s` on a string. t66 (_err).

6. **Uncaught-error death is a clean exit(1) (#103).** Root cause
   verified by inspection: rt_error's uncaught print path calls
   vm_print_stack_trace whose first read is `(*eigs_current->vm)
   .frame_count` — a native binary never attaches a VM, ->vm is NULL,
   so every error-class death printed the message then SIGSEGV'd
   (rc 139, core dumps). aot_boot now elevates g_try_depth to 1 for the
   whole process (rt_error records, never prints, never touches the
   NULL VM); the AOT prints g_error_msg itself and exits 1 — the VM's
   uncaught-error code — at every error seam: the rt_error macro wrap
   in aot_rt.h, and a g_has_error check after builtin/fn dispatch in
   aot_call_name (a raising BUILTIN used to hand back null and the
   program ran on — the run-past sibling). Two builtin flag protocols
   surfaced by the check: `exit of N` unwinds via g_has_error TOO — the
   AOT used to run straight past it (printed the post-exit line, exited
   0); it now honors g_exit_requested/g_exit_code (t73). An uncaught
   `throw of` (builtin_throw — same NULL-VM print path) now dies
   cleanly at rc 1 with the VM's message (t74). Both AOT-tier gates now
   compare _err death codes for EQUALITY (aot/test/run.sh + fuzzdiff;
   test/run.sh's must_reject deliberately checks nonzero-both, not
   rc equality).

7. **Seven dead #86-era inference walkers deleted** (find_str_builtin_use,
   find_numeric_use, find_for_iter_use, find_value_pos_use,
   find_str_concat_use, find_append_use, find_dict_param_use — each
   referenced only by its own recursion, superseded by widen_ptypes;
   ~190 lines). chain_has_str and find_numeric_use_direct stay (live).

8. **Tensor runtime-dim guards** (the dict-field dims path, t18/t37
   shape): matmul mismatch raises the VM's #512 error verbatim
   (`matmul: incompatible shapes (1x2 · 3x2)`, EK_VALUE) instead of a
   silent null tensor serializing to `[]`; add mirrors the VM where the
   flat kernel can (equal shape; equal COUNT for buffer/buffer — the
   VM's fast path keys on count; min-count for 1-D/1-D lists — the VM
   truncates to the shorter) and REFUSES loudly at runtime on the
   remaining broadcast/mixed-kind shapes, where the old kernel read
   b.data past its end (OOB heap read, printed garbage). t70 (_err) +
   t71 (parity).

Follow-on found by the fuzz seeds: the boxed-index NUMERIC path forced
the index through emit_num, so `d["a"] + 5` (string key in a numeric
context) refused to build; the index is emitted as a VALUE now and
aot_index_get dispatches like the VM. t72.

STILL LOUD-REFUSED after this PR (the envelope): everything in
F-OURO-31's list (match/import/unobserved/when, module-shadowing
`local` — now including boxed module globals — builtin-name clobber,
defaults, under/over-arity, whole-list args), tensor `add` broadcast
and mixed buffer/list shapes (VM broadcasts or collapses to scalar 0.0
— the flat kernel refuses), and observed/temporal functions calling
observed/temporal functions (per-call env Part 2b). Known-remaining
silent divergence, pre-existing and narrower than before: a still-boxed
MODULE-scope for-var read after its loop serves the stale last value
where the VM loop-scopes (F-OURO-30's residual); `report of x` answering
"equilibrium" (#106).

## F-OURO-33 — numeric `local` shadows of module globals compile to C block-scope locals; the bench corpus is gated — FIXED (#109)

*Since F-OURO-49 such a `local` has a private name instead, and the code
described here is gone.*

The #105/#107 module-shadowing-`local` refusal (correct: the plain-assign
path wrote the file-scope C global the VM shadows) had swallowed both #64
checksum benches, and nothing covered `bench/` so the loss was invisible.

**What changed.** A `local NAME` shadowing a NUMERIC module global now
declares a fresh C local (`double`/`long`) AT THE `local` STATEMENT'S
SITE — C block scoping from that point on IS the VM's chain-walk shadow,
oracle-probed at v0.39.0: reads/writes before the `local` line hit the
module binding (probe: read-before → module value; plain-write-before →
module mutated); everything after hits the shadow; a self-referencing
decl RHS reads the module value (staged through a C temp — in C a
declared name is in scope in its own initializer, in the VM the RHS
evaluates before binding); recursion gets a fresh shadow per call.
A `local` of a PARAM name (previously refused when the name was also
module-bound) is the VM's existing-slot-wins rebind — the C param
already shadows the file-scope var, so plain emission is exact.
aot/test/t75_module_local_shadow.eigs pins all of it (refused-to-build
on pre-#109 main). Both checksum benches build and run byte-exact again.

**What C block scope canNOT reproduce — validated and refused loudly**
(sh_validate_block/sh_container_ok in compile.eigs): the VM shadow
OUTLIVES its block (probe: nested-in-loop `local k`, read after the
loop — VM answers the shadow's last value, a C local would answer the
global), and iteration carry (an occurrence before the decl inside the
decl's own loop reads the previous iteration's shadow). So a nested decl
must DOMINATE every occurrence of the name; a depth-0 (function-body
top-level) decl additionally admits occurrences before it (they run
exactly once, pre-binding — and the name's int typing is dropped so the
pre-decl global reads go through double). Also refused: a nested
define/lambda referencing the name (probe: the VM's nested fn sees the
encloser's LIVE shadow; a lifted C fn reads the file-scope global and a
capbind capture is a stale snapshot), more than one `local NAME` per
function (C would collide or layer where the VM rebinds one binding),
observed/temporal functions (history/env state is keyed by NAME), and
any non-numeric assignment to the shadow (the seeded fnm would keep it
on the numeric path — the silent-wrong class).

ROUND 2 (blind-critic review of PR #110) — a BINDER occurrence of the
shadow name is not a chain-walk write, and the first cut treated it as a
benign post-decl touch: `local n is 55` then `for n in range of 3` —
VM prints 0/1/2 then 55 (the for-var is a fresh LOOP-SCOPED binding,
the shadow keeps 55), the round-1 emitter wrote the loop var through
the shadow's C name and printed 2 (silent wrong; pre-train this shape
was loud-refused). sh_binds now refuses for-var, catch-var and
comprehension-var re-bindings of the shadow name anywhere in the body —
role-based, so the guard holds even where today's envelope refuses
catch/listcomp for other reasons (probe: the comprehension var LEAKS in
the VM — `[n * 2 for n in [1, 2]]` after `local n is 5` leaves n == 2 —
a third distinct role semantics, confirming refusal over per-role
emission). The critic also found the PRE-EXISTING module-scope twin —
module-level `for n` over an EXISTING module global serves the global
all four prints where the VM loop-scopes (0/1/2 then 100) — filed as
#111 (reproduces at cef9522; not part of this train).

**STILL LOUD-REFUSED (unchanged from #107):** `local` shadows of BOXED
(string/list/dict) and BUFFER module globals, and everything else in
F-OURO-31/32's envelope list.

**Bench gate (part 2).** aot/test/run.sh grew a transpile-check tier:
every `bench/*.eigs` must build rc=0 (FAIL names the program); zero glob
matches is itself a FAIL (no vacuous pass). Planted-fault proven both
ways: a bench program using `match` → suite rc=1 naming it; `bench/`
moved aside → "examined ZERO programs" FAIL. Running the benches stays
out of the gate (minutes of wall time).

**Re-measured #64 numbers** (v0.39.0 pin, n=5 medians): generic
6.01s VM / 2.07s AOT = ~2.9× (was 2.0–2.5×; the VM side slowed ~13%
across pins), mono 1.36s / 0.092s = ~14.9× (was 17×). The round-1 guess
that the #107 seams cost the mono ~15% was REFUTED by measurement
(round 2): a mono binary built at the pre-train commit 3c4dde8 medians
0.0923s vs 0.0916s at HEAD — statistically identical — so the delta vs
the old 0.08s row is the original row's pin/measurement conditions, not
the correctness train. aot/README.md's table updated accordingly.

## F-OURO-34 — AOT binaries never set the resolution anchors: load_file/import's non-cwd chain was dead — FIXED (#86 endgame)

**BUG (fixed).** `resolve_eigenscript_file_from_ex`'s candidate chain is
anchored on two EigsState dirs that only the CLI's `main.c` sets:
`g_script_dir` (dirname of argv[1]) and `g_exe_dir` (dirname of
/proc/self/exe, whose `../lib` is the stdlib in a source checkout).
`eigs_open` leaves both at the `"."` default and `aot_boot` never touched
them, so in a native binary every step of the chain except bare
cwd-relative was dead: `load_file of "lib/int_vector.eigs"` failed
anywhere the cwd didn't happen to contain the file. This was the #86
frontier after #107 unblocked the EigenMiniSat transpile — the built
minisat died at `load_file: cannot read 'lib/int_vector.eigs'`.

**Measured VM order (v0.39.0 probe, 2026-08-16, conflicting candidates
planted at each anchor):** (a) cwd-relative wins first, then (b) the
script's own dir, script parent, and (c) the exe-dir stdlib roots
(`g_exe_dir/../<path>`, `g_exe_dir/../lib/eigenscript/<path>`, lib/-
stripped variant, `~/.local/lib/eigenscript`). Matches the source chain
in `builtins_host.c:resolve_eigenscript_file_from_ex`.

**THE RULE:** the AOT binary resolves exactly the files the VM would
resolve for `eigenscript <original .eigs>` run from the same cwd. Both
anchors are baked at BUILD time (`build.sh` → `PDEFS` →
`AOT_SCRIPT_DIR`/`AOT_EXE_DIR` → `aot_boot` snprintf): the absolutized
dirname of the compiled program, and the absolutized `$EIGS_DIR/src` of
the runtime it linked — NOT the native binary's own runtime location,
because the binary is a stand-in for the original program and its
imports live next to the SOURCE and that runtime's stdlib. The
cwd-relative first step stays runtime-dependent, identically on both
sides. Documented consequence: moving/deleting the source tree breaks
the binary's load_file exactly the way it breaks the VM invocation it
mirrors. The defines ride PDEFS on the gen.c compile only — DEFS is
hashed into the cached-lib stamp, and a per-program define there would
rebuild the runtime lib on every target change.

**Test:** `aot/test/t76_load_file_paths.eigs` loads a sibling-dir lib
(`test/data/`, invisible to the flat harness glob — script-dir step) and
stdlib `lib/int_vector.eigs` (exe-dir step), with the harness running
both sides from `aot/` — a different cwd than the program's dir. Proven
failing at origin/main cd86040: AOT died `load_file: cannot read
'data/t76_lib.eigs'` rc=1 while the VM printed all four lines rc=0.

**Runtime-tier note for consumers — MEASURED:** load_file'd modules
execute on the embedded bytecode VM inside the native binary
(builtin_load_file compiles and `vm_execute`s at runtime) — the AOT
compiles only the entry program's own statements. A load_file-structured
consumer like EigenMiniSat therefore runs its core at VM speed under
AOT. Measured (v0.39.0 pin, --cdcl, n=5 medians, taskset -c 0, SSE2
devbox): AOT-EMS is **0.93–0.96x of VM-EMS** across Tseitin 3x3–3x7
(e.g. 3x7: VM 49.94s vs AOT 52.52s), counters byte-exact on all five
plus a 36-run fixtures/corpus sweep (18 files x default+--cdcl, zero
divergences). Whole-program native compilation of multi-file consumers
is the next frontier; probing it with a concatenated single-file EMS
hits a LOUD envelope refusal — `AOT: \`local cdcl_opts\` shadowing a
module binding is not supported` (lib/solver.eigs's dict-valued opts
shadow, the boxed-module-global `local` class F-OURO-33 left refused).

## F-OURO-35 — boxed (string/list/dict) `local` shadows of module globals: per-call-env bindings with RUNTIME chain dispatch — FIXED (#86 increment)

*Since F-OURO-49 this lookup is only for a `local` that may not have run when
the name is used; every other one has a private name. Since F-OURO-50 it also
serves names that a function assigns before the module does, and it works for
names that the module has as a number, a buffer or a matrix.*

The `AOT: \`local cdcl_opts\` shadowing a module binding is not supported`
refusal (F-OURO-32/33's boxed leftover) was the concrete blocker for
compiling the concatenated single-file EigenMiniSat.

**The design.** Where #109's numeric class maps the VM shadow onto C
block scope (decl-at-site, with the sh_validate_block occurrence
discipline that refuses whatever block scope cannot reproduce), a BOXED
shadow reuses #107's per-call env `__eigs_l` and moves the chain walk
to RUNTIME: `aot_get_sh`/`aot_getb_sh`/`aot_set_sh` (aot_rt.h) dispatch
on `__eigs_l` binding presence — bound → the shadow; unbound → the
module binding in `__eigs_g` (loud GET_NAME reads, SET_NAME-style
writes). The `local` decl itself is a plain `aot_set(__eigs_l, ...)`,
and env_get returns C NULL only for "unbound" (a bound null is a
VAL_NULL Value), so binding presence IS the VM's frame-vs-module
resolution. Consequence: NO occurrence discipline is needed — every
dynamic shape the numeric class had to refuse is exact by construction,
each oracle-probed at v0.39.0 and pinned in t77–t79 (all three proven
refused at origin/main aaaa916):

- pre-decl reads AND field/plain writes hit the module binding
  (`print of d["k"]` then `d.k is 2` before the decl);
- iteration carry: an occurrence before the decl inside the decl's own
  loop reads the previous iteration's shadow (VM probe: 0/10/11 then 12);
- a nested decl OUTLIVES its block (decl in an `if`, read+dot-write
  after it);
- two `local NAME` decls rebind the ONE frame binding;
- recursion gets a fresh shadow per call (freed on every return path by
  the existing #107 machinery; a returned shadow is computed into a temp
  before `env_decref(__eigs_l)`);
- a numeric re-assign of a boxed shadow rebinds it (`opts is 5` then
  `opts + 1` — the RHS boxes through the aot_set_sh fallback; the
  shadow name is force-stripped from fnm/g_int so an all-numeric-assign
  shadow can't drift onto the C-double path);
- `local x is <call returning boxed>`, two boxed shadows per fn, and a
  boxed + numeric (#109) shadow in one fn (t78).

**STILL LOUD-REFUSED** (verified manually per F-OURO-26's no-reject-tier
note): a nested define/lambda reading the shadow name (a lifted C fn
sees only `__eigs_g`; a capbind capture is a stale snapshot — same as
the numeric class), #110's binder rule (for/catch/comprehension-var
re-binding of the shadow name — the VM loop-scopes a binder OVER the
shadow), observed/temporal functions (Part 2a keys env/history state by
NAME), shadows the inference classifies buffer/tensor (their storage is
a C variable the env cannot see, e.g. `local d is buffer of 4`), and
`local` of a module BUFFER global. A boxed-RHS `local` over a NUMERIC
module global stays refused too, on the #109 path — loudly but with the
generic `emit_num on non-numeric node` message (pre-existing; the
seeded lnm keeps a numeric-global name numeric, so the "non-numeric
assignment" branch never fires for it).

**Concat-EMS outcome (the acceptance probe).** Single-file EMS =
stdlib int_vector + dimacs + solver + text_builder + bench + minisat,
load_file lines stripped, in execution order. (1) The shadow refusal is
GONE. (2) Next build-time stop: `AOT: \`negative is ...\` inside a
function writes the GLOBAL builtin binding` — EigenMiniSat
lib/bench.eigs:655 plain-assigns the builtin name `negative`
(F-OURO-31 round 6 refusal, correct; consumer-fixable with one
`local`). (3) With that one line patched, the whole 4,459-line program
**transpiles, compiles and links, rc=0**. (4) At runtime it dies LOUDLY
(rc=1, the F-OURO-32 discipline) at the known element-class frontier:
default mode `non-numeric value in a numeric context at
propagate_units: name clause (type list)`; `--cdcl`
`non-numeric element in \`watches\`[0] (list)` — the indexable-boxed
vs indexable-numeric split already named in #86's history. Two
trivially-UNSAT --cdcl fixtures (unit_unsat, satlib_trailer_unsat)
already run byte-exact end-to-end. No full solve → no timing number
yet; the next #86 increment is the element-class split, not shadows.

Gates: aot/test/run.sh (t77–t79 added) + test/run.sh green at the
v0.39.0 pin; fuzzdiff 40 programs seed 42 → 0 divergences / 0
run-pasts / 0 gaps.

## F-OURO-36 — the element-class frontier falls: concat-EMS runs byte-exact native, both modes — FIXED (#86 increment)

The concatenated single-file EigenMiniSat (F-OURO-35's acceptance probe:
stdlib int_vector + EMS dimacs + solver + stdlib text_builder + bench +
minisat, load_file lines stripped, one `local negative` consumer patch)
built rc=0 but died runtime-loud in both modes. Three distinct inference
gaps, each minimized to a ~10-line repro proven failing at origin/main
fbfd517 and fixed at the root (the F-OURO-17 one-gap-per-fix pattern
held exactly — each fix advanced the consumer to the next stop):

1. **For-in loop vars over a boxed-class PARAM are invisible to
   call-site widening** (t80, `non-numeric value in a numeric context at
   propagate_units: name clause (type list)`, default DPLL). local_gen_map
   marked loop vars gen only when the iterable was a boxed LOCAL —
   `for clause in clauses` with clauses a gen param left `clause`
   unmarked, so callee params (clause_satisfied/unit_lit's `clause`)
   defaulted num. Fix: widen_ptypes seeds each function's caller-locals
   map with its gen/dict params (classes whose elements are boxed;
   buf/tensor deliberately NOT seeded — their elements are numeric and a
   gen mark would route C-double values onto the env path). The memo
   cache key now includes the seed's name list
   (local_gen_map_for_seeded) — seeds grow monotonically with ptypes, so
   a map cached under an earlier smaller seed must not serve a later
   round.

2. **`x[i]` proves indexable, never numeric-element** (t81,
   `non-numeric element in \`watches\`[0] (list)`, --cdcl). The buf class
   assumed numeric elements; EigenMiniSat stores LISTS in lists (watch
   buckets). elem_is_boxed_use (the buf→gen demotion) now also counts
   the element uses that are VM errors on a number: `x[i]` as append's
   in-place TARGET (the appended-VALUE position stays non-evidence —
   numbers are appended all the time), `x[i][j]` and `x[i][j] is v`,
   `for y in x[i]`, `x[i].f` / `x[i].f is v`, and `len of x[i]`.

3. **Dict/tensor callee positions are pass-through evidence** (t82,
   `non-numeric value in a numeric context at cdcl_step: .store (type
   dict)`, --cdcl conflict path). find_gen_param_use counted only "gen"
   positions, so a param whose ONLY use is flowing into a callee's dict
   param (should_compact_deleted_clauses's `store` →
   clause_store_len) stayed num, and the caller emitted `session.store`
   through the numeric dot read. Now gen|dict|tensor positions all
   count.

**Still loud, by design:** returning an element field whole
(`return recs[i].name`) stays runtime-loud — the field's class is
statically unknown, and the numeric-default-plus-checked-read contract
(F-OURO-32) already makes it a sited error, never a silent 0.

**Correctness:** concat-EMS AOT vs the VM running the SAME concat file
(load_file semantics out of the frame): all 7 tests/fixtures + all 8
tests/corpus CNFs x {default DPLL, --cdcl} = 30 runs, stdout byte-exact
(only in-band `ms=` normalized), exit codes equal, zero divergences.

**THE FIRST NATIVE NUMBER** (whole-solver native, no embedded-VM
confound — v0.39.0 pin, --cdcl, n=5 medians, taskset -c 0, SSE2 devbox,
VM = same concat file):

| instance | VM-concat | AOT-concat | VM/AOT |
|---|---|---|---|
| tseitin 3x3 | 1.63 s | 0.31 s | **5.26x** |
| tseitin 3x5 | 13.95 s | 1.74 s | **8.02x** |

(3x3 runs: VM 1.63/1.65/1.71/1.63/1.63, AOT 0.43/0.30/0.31/0.30/0.31;
3x5 runs: VM 13.98/13.95/13.90/14.01/13.91, AOT 1.74 x5. Outputs
byte-exact on every timed run's first sample.) The ratio grows with
instance size as fixed startup amortizes, converging on the measured
8.5x observer-elision ceiling (EigenScript#915) — consistent with the
#86-thread attribution that the bulk of AOT's win on an
assignment-heavy solver is observer elision by construction, with
native codegen taking the residue. Contrast F-OURO-35's
load_file-structured build at **0.93–0.96x** (solver core on the
embedded VM): whole-program native compilation is what unlocked the
number. EigenMiniSat#88's ~8x threshold for reopening the 5x6 ladder
rung is met at 3x5 scale.

Gates: aot/test/run.sh (t80–t82 added) + test/run.sh (57 programs +
bootstrap) green at the v0.39.0 pin; fuzzdiff 40 programs seed 42 → 0
divergences / 0 run-pasts / 0 gaps.

## F-OURO-37 — static `load_file` splicing is sound at the v0.43.0 pin: the VM's chain is file-relative and the splicer mirrors it — FIXED-by-pin + mirror (#147, EigenScript#1056/#1106)

**BUG (upstream, fixed by the pin; AOT mirror landed with the bump).**
`splice_static_loads` (#129) resolves a literal `load_file` target at build
time as `dirname(source) + path`, while the c1684bc VM resolved **cwd
first**. The issue's layout, reproduced exactly (2026-09-06, both rc 0 —
the silent-wrong class):

```
A/inc.eigs  print of "SCRIPTDIR-COPY"    B/inc.eigs  print of "CWD-COPY"
A/prog.eigs load_file of "inc.eigs"
cd B && eigenscript(c1684bc) ../A/prog.eigs   -> CWD-COPY
cd B && ./prog_compiled_from_A (AOT @61f8319) -> SCRIPTDIR-COPY
```

**The rule now (v0.43.0 = a6c50fb, #1106; docs/SPEC.md "Modules",
docs/LANGUAGE_CONTRACT.md "One file, three roads").** `load_file` and
`import` share ONE chain, anchored on the directory of the **file
containing the call** (nested loads use the loaded file's directory; a
function's `eval` uses its defining file's): (1) an absolute path as-is;
(2) `<containing dir>/<path>`, symlinks and `..` canonicalized; (3) the
`eigs_modules` walk — bare `<name>.eigs` only, `<dir>/eigs_modules/<name>/
<name>.eigs` at each level up to the project root; (4) `<project root>/
<path>`, the project root being the nearest ancestor of the containing
directory (itself included) holding `eigs.json` — skipped when none; (5)
the stdlib roots `<exe>/../<path>`, `<exe>/../lib/eigenscript/<path>` (and
lib/-stripped), then `$HOME/.local/lib/eigenscript/` likewise. **There is
no process-cwd step** and no containing-dir-parent fallback (that is why
this repo's own `eigs.json` landed in 61f8319: `aot/compile.eigs` reaches
`src/frontend.eigs` through step 4 now). `import name` requests
`name.eigs` then `lib/name.eigs` through the same chain. Measured on the
pin: `cd B && eigenscript ../A/prog.eigs` prints SCRIPTDIR-COPY from both
cwds.

**Does the splicer match it, case by case?** Before this bump it answered
step 2 only and left everything else to a runtime call into the linked VM,
which resolves from the binary's BAKED `g_script_dir` (F-OURO-34) — the
main program's directory. That is the VM's base for the main file but not
for a spliced child, so:

| case | VM (v0.43.0) | splicer before | now |
|---|---|---|---|
| sibling `inc.eigs` | step 2 | spliced | spliced (`_lf_resolve` step 2) |
| subdir `sub/x.eigs` | step 2 | spliced | spliced |
| child's own sibling (nested load) | child's dir | spliced (base = child path) | spliced |
| project-root-relative from a subdir file | step 4 | **runtime call, interpreted** — dies "undefined variable" if it calls a compiled fn (the #127 class) | spliced (step 4, eigs.json walk) |
| `eigs_modules/<n>/<n>.eigs` | step 3 | runtime call, interpreted | spliced (step 3) |
| absolute literal | step 1 | `dir//abs` unreadable → runtime call | spliced (step 1) |
| stdlib `lib/int_vector.eigs`, main file | step 5 | runtime call (t76) | runtime call, literal as written (the baked base is the VM's; F-OURO-34's tier) |
| stdlib reached from a SPLICED child (`sub/child.eigs` → `lib/bcd.eigs`, main dir holds its own `lib/bcd.eigs`) | step 5 from the child's dir — the main dir's copy is never consulted | runtime call — the linked VM re-runs the chain from the baked MAIN dir, whose **step 2 answers first**: `MAIN-DIR-BCD-SHADOW` then `undefined variable 'from_bcd'` rc 1 (both rc 0 when the child calls nothing — silent wrong) | runtime call, literal as written; it starts in the folder of the file with the call (`AOT_SOURCE`) (`t307`) |
| stdlib-tier hit the transpiler cannot check (no `$EIGS_DIR`), spliced child | step 5 | runtime call | runtime call, literal as written; it starts in the folder of the file with the call (`AOT_SOURCE`) |
| nested-POSITION literal in a spliced child (branch/try/function) | resolved from the CHILD's dir at run time | runtime call from the MAIN dir — wrong base | runtime call, literal as written; it starts in the folder of the file with the call (`AOT_SOURCE`) (`t1222`) |
| unresolvable, main file | io error from the main dir | runtime call → same error | unchanged |
| unresolvable, spliced child | io error from the child's dir | runtime call from the main dir — can resolve where the VM raises | runtime call; it raises where the VM does (`t1228`) |

`_lf_resolve` (aot/compile.eigs) answers steps 1–4 statically, from the real
folder of the file with the load, and step 5 against `G_STDLIB` = `$EIGS_DIR`
(== `<exe>/..` for the baked exe dir) and the two `lib/eigenscript` roots. What
steps 1–4 find is spliced where the load is a top-level statement. What step 5
finds, or nobody, stays a call, which follows the same chain when it runs.
`splice_module` and `code_run_later` use the same resolver; for an `import`,
`<name>.eigs` comes before `lib/<name>.eigs`, except that an installed library's
`<name>.eigs` comes after it (`load_file_shadow.sh`). A folder with the file's name
ends the search, as in the VM (`t1258`).

Until F-OURO-51 such a call started in the main program's folder, which could be
the wrong one for a loaded file. So the splicer rewrote the literals of loaded files
to absolute paths and refused what it couldn't resolve, and in an imported module the
call could run the wrong file, rc 0. Now every running call names its file
(`AOT_SOURCE`), and the runtime starts in that file's folder, as in the VM; no
load is refused for its folder (`t1222`, `t1228`).

**Links.** The VM searches from the folder of the file's real path, and names
loaded files in errors by that path. So does the compiler, for a file, a folder or a
program that is a symbolic link (`t1233`, `t1234`); `build.sh` follows the links of
the program itself. The path in `load_file` and the messages about the main program
keep their spelling.

**Names.** `load_file` can be a name of the program: a function, parameter, loop
variable and so on (`t1224`, `t1239`, `t1240`). `mark_own_names` marks each use that
certainly means the program's own function, variable or binder with `"own"` in the
tree, and the passes that look for loads (`meant_builtin`) skip it; the same for
`eval`, `spawn` and the other names in `LOOKED_FOR` (`t1241`–`t1243`, `t1266`). In an
imported module that can use such a name before it binds it, the name counts as the
builtin's (`bound_before_use`, `t1315`). A
name whose builtin the program also uses as a value isn't marked, nor one that
something can use before the program has given it a value, a loaded file included
(`t1267`, `t1268`, `t1278`, `t1279`). A text or a file that runs earlier can bind
`load_file` too; then a load after it isn't spliced but stays a call by name
(`bound_before`, `t1244`, `t1245`). Computed text can do the same, and there the
compiler still assumes that it doesn't (#484).

**Files that load themselves.** A spliced file or module counts as being loaded while
its statements run, as in the VM: `aot_file_enter` and `aot_file_leave` tell the
runtime. So loading it again from there raises "circular dependency" (`t1235`);
before, the program ran the file once more.

**What such a file sees (#127).** The interpreter runs a file that is loaded in a
function or branch, or by a text or another such file. It finds the program's
functions if they are bound in the environment (`G_SHOWN_FUNCTIONS`); that holds now
for every file that a load or a constant text can reach, however many steps away
(`code_run_later`, `t1250`), not only for the one that the program names itself.
With `load_file` or `eval` as a value anything can be loaded, so all functions of the
program itself are bound (`t1276`, `t1295`, `t1296`), and whatever the program does is
recorded for the questions that such code can ask. It doesn't matter where the program
has the value from: an imported module can hand it out, or a file or text that the
interpreter runs, or a module that such a file imports (`hands_out`,
`t1300`–`t1303`). Files of the standard library
are such files too: they call the program's function if it has the name of one of
theirs (`t1294`; the silent half of #494). A function that such a file can call takes
its arguments in boxes, since they can be anything.

A file that isn't there when the program is built is looked for when it runs. It
finds the program's functions and variables too (`load_file_shadow.sh`, 10 and 11). It can
ask the observer about anything, so everything is recorded, as in the VM, and it can
call the functions with anything, so their arguments stay in boxes. A loop over numbers
takes about ten times as long then: in a function that is still less than before #422, at the
top level two to three times as much. A loop over buffers that could be packed
(F-OURO-55) takes more than a hundred times as long, about as long as in the VM, and a
call that makes a closure twice as long as in the VM. If the file is
there when the program is built, none of that happens. `eval` text that is put together
at run time can't call the functions, but it can give the program's variables and
`buffer` another meaning, so loops are as slow in such a program. What a
`define` binds is noted only once the VM keeps a history of the name: from the start
if the program itself asks about its past, otherwise from the first text or file that
does. For all names it does so from `record_history of 1`, from a question in a text
about something that isn't a name (`what is xs[0] at 3`), and from the first `spawn` if
the program asks about the past of any name. So a `define` that runs before all of
these, and before any code that the compiler doesn't know, isn't noted
(`records_definition`, `starts_history`, `t1331`, `t1337`–`t1339`) and doesn't make the
function a value with arguments in boxes.

Such a file can also call a function before the program has given a variable its
value, and so can what `load_file` or `eval` gets as a value, or a computed text
(`unknown_code_from`). A read of the variable raises the VM's error then, and so does
a call of a function that is defined further down. A name that the function assigns is
a variable of the call until the program binds it, so the function looks it up when it
runs (`t1299`). Two kinds of early calls stop the program instead, with a message that
starts with "AOT:". One is a function that also asks about the name, uses it in a
closure, binds it in a loop or runs a text: it checks before its first assignment that
the program has bound the name (`rtrefuse/unknown_text_assigns_early`,
`rtrefuse/unknown_file_nested_unpacks`). The other is a
use of a function further down whose name means something else until then, a builtin or
what such a file has defined (`rtrefuse/unknown_text_uses_early`). Looking each of these
up would slow down all calls of the program's functions, also long after the `define`
(`early_calls` in `aot/call_budget.txt`).

Each function is bound where its `define` stands. They were all bound at the start, so a
program was refused if it could load the file before that (`t1259`).
Module variables are in the environment anyway, except the C variables: buffers,
matrices, and names that only get numbers like `0.5`. These were copied there when the
load ran, so after `buf is buffer of 8` or `rate is 0.75` further down the file's
functions still saw the old value: a wrong answer without an error.
Every assignment copies the new one now if a reachable file names the variable
(`share_later`, `t1251`, `t1324`).

**Imports that the VM refuses or remarks on.** A package can ask for a version or a
part of the runtime in its `eigs.json`; the compiler used one whose needs aren't met
as if they were. It asks the runtime now (`eigenscript --pkg check`), and the program
raises the VM's error where the `import` stands (`import_refused`, `t1269`,
`t1282`). The search for a module also ends at a folder with its file's name, which
can't be read (`t1283`); it went on to the library. A module that interpreted code
has loaded before doesn't run again, so its own imports don't fail again (`t1284`).
If a module of the project has the name of one of the library's, the program prints
the VM's warning, also once (`G_SHADOWS`, `load_file_shadow.sh`).

A compiled program names the version of the runtime it is built with, so interpreted
code in it can import packages that ask for one (`t1286`); it called itself "aot".
Three things are still different. The library has no graphics or sound (#349): a
package that asks for `gfx` or `audio` can be compiled in, and is refused if
interpreted code imports it. The runtime's warning about a hidden library module
comes once more if interpreted code imports the module that the program has already
warned about. And if a module raised halfway while interpreted code imported it, a
later `import` in the program gets it from the cache, as in the VM, but the modules
that it would have imported after that place run all the same.

**Files that can't be parsed.** The refusal names the file and the place that loads
it (`parse_file`, `aot/test/refuse/broken_file.eigs`); it only had the parser's
message with a line number. In a function or a branch it isn't refused, because the
VM raises there only when the load runs (`t1225`).

**Fixtures.** `aot/test/t306_load_file_project_root.eigs` (+ `test/data/
lf147_*`): sibling, nested-sibling and project-root loads, each proven
SPLICED by the loaded file calling a function defined in the main file
(an interpreted load cannot see it). `aot/test/t307_load_file_stdlib_from_
child.eigs` (round 2): `data/lf147_sub/stdlib_child.eigs` loads
`lib/bcd.eigs` — from its directory the chain ends at the stdlib — while
`aot/test/lib/bcd.eigs` is a decoy at the MAIN file's step 2 that prints
and defines nothing; the child calls `from_bcd`. `aot/test/load_file_
shadow.sh`, an arm of `aot/test/run.sh`: the issue's A/B layout under a
temp dir with the subdir and project-root steps shadowed too, seven
assertions — the shadow is live on the VM (a B/control.eigs prints
CWD-COPY), the VM from B prints the A copies, the binary from B is
byte-identical, and (4, round 2) the critic's exact no-eigs.json layout
(`C/lib/test.eigs` decoy, `C/sub/child.eigs` → `lib/test.eigs` +
`assert_eq`, run from C itself) is byte-identical VM vs AOT with the decoy
proven live by `C/control.eigs`, and (5) `import list` doesn't find the
`list.eigs` of a library installed in `$HOME`, which has other functions, and (6)
a program called as `<link>/../prog.eigs` loads from its own folder (`cd -P` in
`build.sh`), and (7) the warning about a hidden library module is printed once.
Planted: the splicer made cwd-first
(`getcwd + path` tried before step 2) → the arm goes red on assertion 3
(AOT prints `CWD-COPY|CWD-SUB|undefined variable 'helper'` — it spliced
B's copies, which define nothing); the shadow deleted → red on assertion
1; the main program's folder for every file (`source_table`) → `t307` FAILs
(`MAIN-DIR-BCD-SHADOW` / `undefined variable 'from_bcd'` rc 1 vs the VM's
`26` rc 0) and the arm goes red on assertion 4 by name; the C decoy not
written → red on assertion 4's control. Four more plants, each red by name: the frontend's `report`
lexer arm reverted → `report is 5` accepted by the self-host driver (the
reject tier's case goes red); the codegen `report_value` arm removed →
`report_reserved_forms.eigs` dies "undefined variable 'report_value'";
the `for` exemption restored → `for_body_fresh_binding.eigs` ACCEPTED. The three
conditions that end the search beside a package: `aot/test/refuse/package_*.eigs`.

**Bump fallout mirrored in the same commit (the deferred-mirror rule):**

- **#1110 / EigenScript#1102 — `report` and `report_value` are reserved
  observer forms (E005).** `src/frontend.eigs` lexes them as their own
  token kind and mirrors every `p_report_error` arm of parser.c: any
  binding position (assign, compound, `local`, `define` name and params,
  lambda params, `for`/listcomp binder, `catch` name, destructuring,
  `import`), any value use, and a non-identifier operand (`report of
  (x + 0)`, `report of d.a`, `report of 5`, `report of converged`); still
  admitted: `report of (x)` (parens return the ident node, as in C), the
  soft-keyword identifier fallbacks as operands, and `d.report` as a dot
  key. Probed on the oracle: 20 programs, rc agrees on all 20 for both the
  self-host driver and the AOT transpiler. The frontend's own
  `_env_set_local of [env, "report", report]` was the first casualty —
  every self-host program and every AOT build died on it. The evaluator's
  call arm now refuses the two forms by name (it keeps no history).
  Pinned by 16 `reject_one` cases in test/run.sh; the
  `observer_report_shadowed.eigs` matched-bug canary (`define report(v)`
  half-shadow, EigenScript#1102) flipped as designed and became one of
  them. New parity program `test/programs/report_reserved_forms.eigs`.
- **Self-host codegen had no `report_value of <ident>` arm** (fell to a
  plain call → "undefined variable 'report_value'": the form is an opcode
  pair with no builtin behind it). Latent while no parity program used it;
  the pin made it the only way to write the word. Mirrored from
  compile_node_inner (OP_REPORT_VALUE_SLOT/NAME = 89/90), and
  `trajectory of <ident>` alongside (91/92), same shape.
- **#1106's for-body scoping on the import road.** Self-host codegen: no
  mirror needed — it compiles the main road only (`import` is the VM's
  OP), and for the main road compiler.c's new `lev_has` arm still emits
  OP_SET_NAME. AOT: t100 went red — the VM's `keys of M` now carries
  `floop` from a module-level `for qv in range of 2: floop is 5`, the AOT's
  static dict did not (`M.floop` null, a wrong VALUE). Measured on the pin
  (`a is 1 / <body> / b is 2` imported, `keys of M`): a fresh `is` in a
  `for` body, in a nested `for`, and in an `if` inside a `for` all reach
  the module dict; only the loop BINDER stays loop-scoped (`i is 9` in the
  body updates the loop-local, `M.i` absent); and the key is ABSENT when
  the body did not run (`for i in []:`, a `break` before the assignment).
  So a `for` body is an `if` body for the snapshot: `collect_cond_binds`'
  measured-table exemption ("a `for` body has its own env") — the c1684bc
  row the pin flipped, invariant 16's axis case — is dropped; a fresh
  for-body binding is refused like a fresh `if` binding (#141's message),
  with the binder excluded via a copy of `bound`. t100's `floop` shape
  became `test/refuse/for_body_fresh_binding.eigs` (the VM runs it rc 0,
  `["a", "floop", "b"]`); `_t100mod` keeps the accepted forms (re-assign
  of a top-level name, write to the binder) and t100 prints `M.qv` (null on
  both sides). t95–t99 unchanged.
- `build.sh` gained `AOT_TRANSPILE_CWD` (paths absolutized, transpiler run
  from that directory) so the shadow arm can drive the transpiler from B;
  the default path is unchanged.
- **#1113** (embed observer gate default): no mirror.
- Pin recorded in two places (`.devcontainer/Dockerfile` `EIGS_REF`,
  `.github/workflows/aot-avx2-bench.yml`'s checkout SHA — invariant 30).

Gates at a6c50fb (`EIGS=<v0.43.0 checkout>/src/eigenscript
EIGS_DIR=<v0.43.0 checkout>`): `bash test/run.sh` → `ALL PASSED (63
programs + bootstrap)` (`PASS: bootstrap fixed point (and the
self-compiled program runs)` — the fixed point holds with the frontend
change); `bash aot/test/run.sh` → 369 PASS lines, `PASS: load_file_shadow
(A/B layout from the shadowing cwd, 3 assertions)`, `--- bench tier: 12
program(s) build-checked ---`, `--- refusal tier: 56 guard(s) exercised
---`, `--- runtime-refusal tier: 1 residual(s) exercised ---`, `--- all
AOT parity tests passed ---`; `aot/core_check.sh` → `build.sh CORE matches
upstream SOURCES minus CLI_ONLY (20 TUs)`.

## F-OURO-38 — #139 census closure: 5 of the original 9 compile at HEAD, the temp-pool drain freed a caller's argument under a nested call — FIXED; the v0.43.0 oracle cannot run the compiler at all (pin, #147)

**The instrument, run three ways (HEAD 61f8319, 2026-09-06).**

1. **Against the v0.43.0 release oracle, as the brief asked:
   `transpiles: 0 / refused: 116`** — every row the same first refusal,
   `Parse error line 2300:39: 'report' is a reserved observer form ...
   [E005]` in `src/frontend.eigs` (`_env_set_local of [env, "report",
   report]`). That is the COMPILER failing to parse, not the consumers:
   EigenScript#1102 (v0.43.0) reserved `report`/`report_value`, and the
   frontend binds the word. Nothing about the envelope can be measured on
   that oracle until the pin moves (#147, in flight); the number is
   recorded so nobody reads a 0/116 as an envelope collapse.
2. **Against the PINNED oracle c1684bc (the `EIGS_REF` in
   `.devcontainer/Dockerfile`, 60 s transpile budget):
   `transpiles: 85 / refused: 29 / timeout: 2 (total 116)`.** The total
   is 116, not the 120 of the 2026-09-05 rows, because this box has no
   `legibility-experiment` checkout; the discovery roots are the same.
3. **The two timeouts re-run with a 600 s budget:** `EigenMiniSat/
   minisat.eigs` transpiles (41 s alone, >60 s under a loaded box);
   `Tidepool/tidepool.eigs` is a REFUSAL after 122 s (`function
   'predators_for_tier' assigns module name 'n' whose first module-level
   binding does not provably precede` — the order guard). So the honest
   split is **86 transpile / 30 refused / 0 timeout**.

First-refusal histogram over the 30 (messages normalized):

| n | first refusal |
|---|---|
| 10 | function assigns module name whose first module-level binding is later (order guard; Tidepool x7 incl. tidepool.eigs, dynamics/life, train) |
| 9 | task_spawn — cooperative tasks are pumped by the VM run loop (#188, design; liferaft x4, eddy x4, cross_lab) |
| 4 | `local X` shadowing a module binding is not supported here (tidelog, dynamics/orbit, predicate_calibration, predicate_fit) |
| 2 | nested define assigns enclosing name (outward; token_train, phugoid/swarm) |
| 2 | cannot emit statement node (`import` in module_scope_lab, `binop` in transformer_eval_sequence_v2) |
| 1 | zero-arg call binds the parameter null and the callee reads it (polymethod) |
| 1 | a local of an OBSERVED function (gauntlet) |
| 1 | temporal interrogative without `at` only supports `prev` (observer_lab) |

**The original nine, BUILT (transpile + gcc link) and RUN against the
c1684bc VM** — "compiles" here means the binary links; the run column is
the program's own headless mode:

| program | build | run vs VM |
|---|---|---|
| DMG/dmg.eigs | COMPILES (41 s) | `roms/cpu_instrs.gb --cycles 500000`: byte-exact modulo the two wall-clock lines (`Time:`/`Speed:`), rc 0 |
| EigenMiniSat/minisat.eigs | COMPILES (71 s) | `--cdcl simple_sat.cnf`, `simple_sat.cnf` (DPLL), `--cdcl pigeonhole_3_2.cnf`: byte-exact modulo `ms=`, rc 0 — every counter identical |
| EigenRegex/regex.eigs | COMPILES (4 s) | a package: standalone prints nothing both sides (rc 0). Driven through `import regex` by its own stage suites (copied beside the package so the AOT's beside-the-program import resolution finds it): **s1 (20 checks) and s8 (48 checks) DIED rc 1 on the first check** before this entry, byte-exact after — see the bug below |
| liferaft/liferaft.eigs | REFUSED | `task_spawn` (#188, design) |
| tidelog/tidelog.eigs | REFUSED | `` `local buf` shadowing a module binding `` (buffer-classified shadow) |
| dynamics/dynamics.eigs | COMPILES (1 s) | a package: prints nothing both sides (rc 0); `dynamics/solve.eigs` byte-exact (14 lines), `logistic.eigs` byte-exact |
| eddy/explorer.eigs | COMPILES (1 s) | a module fragment (loaded by explorer_main, which is refused on `task_spawn`): standalone defines only, prints nothing both sides (rc 0); no headless driver reaches it under the AOT |
| polymethod/polymethod.eigs | REFUSED | zero-arg call to `main` — the callee reads its parameter (`main()` then `local n is 12` inside a branch, so the implicit `n` is not provably dead) |
| Tidepool/eval_policy.eigs | REFUSED | `_unflatten_weights` assigns module name `policy` (order guard) |

**5 of 9 compile** (DMG, EigenMiniSat, EigenRegex, dynamics, eddy);
newly admitted since the issue's first table: EigenMiniSat, EigenRegex,
dynamics, eddy. Consumer-derived fixtures per admitted program:
EigenMiniSat t77/t80/t81/t82/t108/t210; EigenRegex t187 (its callback
convention) and now **t309**; dynamics t303/t304/t305; eddy had NONE —
**t308** added (its `on_scrub` shape: a two-parameter callback stored into
a widget field the library initialised null, fired through the field
behind a `!= null` guard, mutating module dict state). Exit condition
(≥5 of 9 compile AND a fixture per admitted program): **MET**.

**The bug the census paid for (BUG, FIXED here, t309).** Round 171 made
every statement that owns argument temporaries end with
`aot_tmp_drain()` — the WHOLE pool. A user call nested in an argument
list (`check of ["a matches a", regex.re_match of [prog, "a"], 1]`)
evaluates its sequenced arguments into the pool (`_sqa0` = the label)
and then runs the callee, whose statements drain the pool under the
caller: the label is freed, its memory reused, and `label + " OK"` dies
`cannot apply '+' to ? and str` (rc 1) where the VM prints — or, with a
luckier allocator, prints garbage. 14-line repro
(`check of ["x", g of 1, 1]` where g's body makes any call with a
list-literal argument). Fix: drains are RELATIVE — `emit_stmts` declares
`int _tmsN = aot_tmp_mark();` before a temp-owning statement and drains
to it after; `emit_return` drains to the same mark. The per-iteration
release in loops is unchanged (each body statement has its own mark),
and a callee's leftovers are released by the caller's own drain-to.
Planted: reverting the two drain sites in place turns t309 red (rc 1,
the original message); emitting `make_null()` for a function-as-value
turns t308 red (the callback never fires).

**Residuals.** (a) `import` resolves beside the program then the stdlib
only — EigenRegex's real suites (`tests/test_s1_literals.eigs` importing
the package at the repo root) refuse at build time, `import 'regex' not
found`; the VM at c1684bc resolves via cwd and at v0.43.0 via the
`eigs.json` project root (EigenScript#1056) — the pin bump is where that
road should be matched. (b) The census counts acceptance, not runs: this
entry is the second time a "compiles" row died on its first real driver
(F-OURO-36 was the first) — `CENSUS_BUILD=1` plus a per-repo headless
command is the next instrument. (c) The order guard is now the largest
class (10), all Tidepool-shaped (`new_game` assigning `game`); #218 lifts
one form of it.

Gates at c1684bc: aot/test/run.sh and test/run.sh — see the commit body.

## F-OURO-39 — the all-or-nothing `g_observed` gate was the larger half of the AOT's observer overhead; the PER-NAME gate is landed — FIXED (#126)

Ledger of record for ouroboros#126 (a measurement, not a defect: no
silent-wrong was involved — every observed program was byte-exact
already, it was only slower than it needed to be). Recorded against HEAD
61f8319 on 2026-09-06; re-RAN vs re-READ is marked per item. **FIXED
2026-09-07** — the threading round below is landed; the closing
measurement and what it cost are at the end of the entry.

*Since F-OURO-48 every call keeps its observed variables in an environment of
its own, so what this entry says about "Part 2a", and about names that leak into
or race for the module's environment, describes the state before that.*

**The finding.** One observer read anywhere in a unit sets `g_observed`
for the WHOLE unit, and under it every module-scope scalar is demoted
from a C variable to a name-keyed env slot: a loop counter nobody ever
asks about becomes `aot_observe_num(__eigs_g, "i", …)` on write and
`aot_get_num_named_ic(__eigs_g, "i", …)` on every read — a hash lookup
plus a type check per access. `unobserved:` is the WRONG lever for this
cost: it makes `aot_observe_num` return early from the entropy walk, but
the name-keyed store and lookup are already emitted (upstream it is the
right lever — 8.51x on EigenMiniSat, EigenScript#915 — because there the
cost IS the walk).

**Executed evidence — the bench triple** (`aot/bench/obs_gate_a_unobserved`
/ `_b_gate_only` / `_c_full.eigs`, committed by #125: identical
arithmetic, ranged-dot kernel D=256 M=512 x30; A no observer, B one
`report` at the end with the hot loops inside `unobserved:`, C the same
without the wrap; `aot/test/run.sh`'s bench tier build-checks them,
run.sh:161-184). The invariant that makes the arms comparable is that
all three print the same checksum — re-RAN: the three AOT binaries
print `checksum 0.018599999999997712`, the three VM runs
`0.018600000000004294`; the arms agree with each other (the invariant),
and the AOT-vs-VM tail difference is the `dot` lane-reassociation
tolerance class (`_tol`, by the dot spec; build.sh is `-march=native`
and this host is AVX-512), not a divergence.

| arm | at filing 2026-08-28 (dev box, median) | round-191 tree 2026-09-05 (dev box, n=5 sorted) | per-name DRAFT (dev box) | HEAD 61f8319, 2026-09-06, THIS host, two n=5 runs (sorted) |
|---|---|---|---|---|
| A unobserved | 28 | 27 27 **28** 32 42 | 27 29 **31** 32 34 | 13 13 **14** 14 14 / 13 13 **13** 13 14 |
| B gate only | 85 | 49 49 **51** 54 55 | 34 34 **38** 39 40 | 22 23 **23** 24 36 / 22 23 **23** 23 23 |
| C full | 102 | 67 69 **70** 70 105 | 34 35 **36** 36 41 | 29 30 **30** 31 32 / 30 31 **31** 31 33 |

The dev-box columns are re-READ from the issue (the per-name draft is
not in the tree). The last column is re-RAN here: Xeon @ 2.80 GHz
(AVX-512), 4 vCPUs shared with ~5 other agents (load ~4.6), pinned
c1684bc oracle as `EIGS`/`EIGS_DIR`; absolute ms are this host's and
NOT comparable to the dev box, the ratios are. Gate share
(B−A)/(C−A): 57/74 = **77%** at filing; 23/42 = 55% on the round-191
tree; 9–10/16–17 = **56–59%** at HEAD here. B = 1.8x A (round 191),
1.7x A (HEAD here). Rounds 126→191 cut the gate from 57 ms to 23 ms on
the dev box; it is still the larger half of the overhead. VM on the same
kernel here, n=5 sorted: A 51 51 52 52 52, B 46 48 48 48 48, C 55 55 56
56 57 — so the AOT is 3.8x the VM unobserved and only ~2x observed; the
gate is where the AOT's own multiplier goes.

**Mechanism, re-RAN in the generated C** (compile.eigs on the two arms;
`gen_a.c` / `gen_b.c`): arm A carries 0 `aot_observe_num` and 0
name-keyed reads; arm B carries 12 `aot_observe_num` stores and 23
`aot_get_num_named_ic` reads, the module loop `i` among them
(`aot_observe_num(__eigs_g, "i", 0)` then every read of `i` in the
loop condition and the two buffer writes a named lookup). `aot_dot_range`
(the SIMD dot) is present once in BOTH — the gate is not about
vectorised builtins.

**Why per-name gating is SOUND: verdicts are suffix-determined.** The
issue's second comment measured four trajectory shapes over 60
assignments (converging / oscillating / diverging / drift) against
suffixes 11, 12, 15 of the same sequence, all six predicates plus
`report`: byte-identical on every verdict — **11 assignments suffice**
(the `OBSERVER_WINDOW_N` window plus one seed). That table is re-READ.
The source-level reason is re-RAN against the v0.43.0 runtime
(`/home/user/wt/eigs-pin/src`): `OBSERVER_WINDOW_N` is 10
(eigenscript.h:361); the six classifiers
`observer_slot_{converged,equilibrium,improving,diverging,oscillating,stable}`
(eigenscript.c:965–1031) contain **zero** references to `obs_age`, the
slot's only cumulative field; `obs_age` is read only as the
first-observation test (eigenscript.c:592) and is SYNTHESISED from the
window counts by `observer_slot_from_trajectory` (eigenscript.c:1208,
the comment at 1262: "a full slot re-fed through the classifiers needs
obs_age > 0 so the partial-window fallbacks behave like a live slot's")
— the runtime already contains, as working code, the proof that a
classifiable slot is reconstructible from bounded state. Consequences
for an untraced program: (1) unqueried slots need NO maintenance — that
is the gate cost, and those are the loop counters; (2) queried slots
need only their last 11 assignments, and the naive split (keep today's
machinery for queried names, plain C locals for the rest) captures
essentially the whole win because the queried slot in the kernel takes
2 assignments while the counters take millions. This costs no
exactness: values stay byte-exact, verdicts are what programs print, so
a verdict-exact AOT is byte-identical at the output and the existing
differential validates it unchanged. `g_traced` stays a SEPARATE gate
(per-assignment entropy is genuinely observable on the tape). The
enabler is #125's NAMED predicate form: a bare predicate reads
`g_last_obs_slot_*`, a runtime alias that can reach any slot, so only
`diverging of a` / `report of x` give a statically knowable query set.

**The per-name draft (2026-09-05, not landed) and what blocked it.** A
program-wide census of every name an observer read can name
(predicate / report / report_value / trajectory / observe operands,
every interrogative) with an ALL fallback for a bare predicate, a
non-ident operand, or any builtin that runs interpreted code (#1027),
applied as `obs_name(n)` at the module declaration, the numeric read
and the four observe-on-write sites: module-level observer fixtures
matched (t27_observer, t108_genp_rebind_c_name,
t119_interrogated_set_per_scope, t218_interrogated_binder_kinds,
t244_param_binder_string_list — all present at HEAD, re-RAN `ls`) and
three new fixtures covered the fallbacks (draft numbers t297 per-name,
t298 bare-predicate ALL, t299 eval ALL — NOT in the tree; t297–t299
are still free but t300–t305 have since been taken, so the draft's
fixtures must be renumbered on landing). It BROKE the FUNCTION-scope
storage model: a function's numeric map is seeded from the module map
only when the program is unobserved (`emit_function`, compile.eigs:8590;
the `g_mod_observed == 1 and g_observed == 0` seed at 8657), so a
function reading a module numeric fell to the env-read arm
(`total is total + 1` inside `check`: `undefined variable 'total'` in
test_entropy_reference_stop / test_entropy_types / test_observer_slots),
and a boxed call argument in an observed function read its local from
the env (t107 `g of m`; t202 `limit`). The whole-program flag is
consulted on 61 lines of compile.eigs at HEAD (`grep -c g_observed`;
the draft counted ~40 sites — same job, the tree has grown). The
per-name rule has to be threaded, each site classified name-specific vs
genuinely global, through: the function seeding (emit_function /
`g_mod_observed`), the boxed read arms, boundness (`G_BOUND_SO_FAR`,
3160), the loop-binder kinds (the loop-scoped shadow arm, ~3938) and
the outward-write regime (`g_outward_obs`, 3291/3365 — the
aot-differential skill's invariant 14: an effect lands in the regime of
the NAME it targets), with
fixtures across module / function / outward-write scopes. That is its
own round.

## The threading round, landed 2026-09-07

**The mechanism.** A program-wide CENSUS (`g_obs_names` / `g_obs_all`,
`collect_obs_names`) of every name an observer read can NAME:
predicate / `report` / `report_value` / `trajectory` / `observe`
operands and every interrogative subject. It is program-wide, not
per-scope, because Part 2a routes an observed function's locals through
the GLOBAL env by name — a `report of total` anywhere names `total`
everywhere. `g_obs_all` is the fallback for a bare predicate (it reads
the runtime's last-observed-slot alias, which can reach any name), a
non-identifier operand, and any builtin that can read observer state
under a name the walk cannot see — `eval`, `sandbox_run`,
`vm_run_bytecode`, a nested `load_file`, a residual `import`,
`classify`, `state_at`, `get_observer_thresholds`, `record_history`,
MIRRORED from the VM's own gate (chunk.c `const_pool_names_observer` +
`SANDBOX_ALLOW`'s observer-READ group) rather than re-derived.

Two predicates consume it: `obs_name(n)` (the current scope's regime,
the drop-in for `g_observed == 1` wherever a NAME's storage is decided)
and `obs_mod_name(n)` (the module's regime — invariant 14b, an effect
lands in the regime of the NAME it targets). Both are strictly narrower
than the flag: `obs_name(n) == 1` implies `g_observed == 1`, so no site
can start observing where the flag did not, and the un-named half
compiles exactly as an unobserved program does.

**Sites converted (name in hand, storage-deciding), 23 in all:** the
module decl loop; `emit_function`'s module-numeric seed (the
`g_mod_observed`/`g_observed` pair that broke the draft — an OBSERVING
function reading an UN-NAMED module numeric now gets the C-static seed,
so `total is total + 1` inside `check` reads the static the decl loop
emitted, and `undefined variable 'total'` is gone); `emit_num`'s ident
read; the four observe-on-write arms (numeric, demoted-numeric, boxed,
buffer); the interrogated call-local arm; the boxed-call-argument arm
(t107's lesson one gate finer); boundness (`bound_bit_of`,
`bound_bit_common`, the `prev of` env-membership arm); `borrowable_cvar`;
the for-binder kinds (save/restore kind, the loop-scoped refusal, the
numeric-parameter binder, the module-numeric binder); Part 2a's
parameter env seed and the #123 shadow refusal gated on that seed's own
condition; the per-call observer-slot reset (#217); and both
outward-observe marks.

**Sites deliberately KEPT on the whole-program flag, each for a stated
reason** (the conservative direction — they cost some perf and change
no verdict): the nested-observed-function refusal, the genp-rebind
refusal, the interrogated-call-local eligibility scan, the
`local`-shadow and boxed-shadow refusals, int-typing (`infer_int`),
for-in unboxing, the per-call local env, parameter defaults, the
kind-flip refusal, and — the one that is NOT merely conservative —
**the MODULE for-binder rename**. That rename is what keeps a module
binder out of the surviving module slot, and module-scope for-unboxing
is still gated on the whole-program flag, so an un-named binder in an
observed module is STILL env-resident and would leak the same phantom
binding. Making it per-name needs the module for-unbox gate per-name
first; the comment at the site says so.

**The loop safepoint went with it.** A non-predicate loop's
`eigs_loop_cap_step` is itself a NAMED env write: vm.c's helper stores
`__loop_iterations__` and, on a cap exit, `__loop_exit__`; tests
`g_sandbox_loop_max`, which only `sandbox_run` sets and which cannot
wrap a compiled main; and runs the SIGUSR1 observe-safepoint. The first
is gated by `g_loopexit_gate` — the program-wide test for a use of
either name — and the other two are exactly what every UNOBSERVED
binary already elides at the plain-`while` arm. So an observed program
whose loop condition holds no predicate and whose `g_loopexit_gate` is
closed now drops the per-iteration call on the same warrant, one regime
over. A PREDICATE condition keeps its stall step (auto-halt is observer
SEMANTICS, not bookkeeping) and so does `g_obs_all` (an eval'd string
can name `__loop_iterations__` where `uses_ident` cannot see it).

**Closing measurement** (this host, 4 vCPUs shared with ~8 agents, load
average 8.2 — **under load, PROVISIONAL** per the fleet's timing rule;
interleaved base-vs-new, n=25 per arm per binary, same `-march=native`
build both sides, pinned v0.43.0 oracle):

| arm | base median | per-name median | base min | per-name min |
|---|---|---|---|---|
| A unobserved | 27 | 24 | 14 | 12 |
| B gate only | 39 | **30** | 19 | **13** |
| C full | 52 | **31** | 24 | **15** |

Medians: B falls from 1.44x A to **1.25x A**, C from 1.93x A to
**1.29x A**. Mins: B 1.36x → 1.08x, C 1.71x → 1.25x. All six binaries
print the same checksum (`0.018599999999997712`), which is the
invariant that makes the arms comparable at all.

**Mechanism, re-RAN in the generated C.** Arm B carried 12
`aot_observe_num` stores and 23 `aot_get_num_named_ic` reads before;
it now carries **2** stores (both on `ch`, the one named channel) and
**0** named reads, and `grep` for any env operation on `i` / `r` / `j` /
`acc` returns nothing — they are `static double`s. `eigs_loop_cap_step`
count goes 3 → 0 in B and C.

**Inert where nothing is observed, proven byte-exactly:** DMG's
`dmg.eigs` transpiles to a gen.c that is BYTE-IDENTICAL between the
base tree and this one (8,168 lines, `cmp` clean).

**A refusal became an implementation.** `test_convergence_oracle.eigs`
was ledgered REFUSE in `aot/test/canary/corpus_expected.txt` on the
loop-scoped-binder-in-an-OBSERVED-program guard (`'i' is a loop-scoped
for binder ... observed reads resolve through the env`); `i` is named by
no observer read, so the guard no longer applies and the program now
compiles and MATCHES the VM. That is the only ledger row that moved —
230 programs examined, one improvement, zero regressions — and the
baseline is updated: `aot/corpus_diff.sh` then reports
`157 / 230 programs match the VM byte-for-byte; the rest match the
ledger (2 NONDET excluded)`, exit 0. The envelope census is unchanged at 81 transpiles
of 130 (zero row changes outside the fleet's own scratch worktrees).

**SIX PRE-EXISTING divergences the new fixtures surfaced**, all measured
on the base compiler first so none is a per-name regression. Five are
closed here; the sixth is recorded and left open.

*Closed by the per-name arms themselves* — each a silent wrong number in
an OBSERVED function, each invisible to the whole suite because every
observer fixture in it put its binder on the terminal env arm
(invariant 22: a fixtured path with no DISCRIMINATING fixture):

1. A numeric PARAMETER used as a for BINDER read the last ITERABLE
   element after the loop: `f of 4.0` VM `["moving", 4, 25]`, base AOT
   `["moving", 9, 25]`, both rc 0 (`t333_obs_param_for_binder`).
2. A numeric LOCAL used as a for BINDER, the same one storage class
   over: VM `["moving", 1, 14]`, base AOT `["moving", 9, 14]`
   (`t334_obs_local_for_binder`).
3. A binder over a name BOUND BEFORE the loop kept the binder's last
   value instead of restoring the pre-loop binding: VM
   `["moving", 100, 3.5]`, base AOT `["moving", 2, 3.5]`
   (`t335_obs_prebound_for_binder`). All three were the observed
   regime's "old persisting path" (#198), right for a NAMED binder and
   wrong for every other one.
4. **The Part-2a PARAMETER LEAK (#124's known residual) closes for
   un-named parameters.** The seed keys a numeric parameter into the
   GLOBAL env by name and there is no env-removal API, so the binding
   survived the return: `define f(v) as: … / f of 8.0 / print of v`
   printed `8` rc 0 where the VM dies `undefined variable 'v'` rc 1.
   Per-name the seed is emitted only for parameters a read NAMES, so an
   un-named one is never keyed into the module env and there is nothing
   to leak (`t336_obs_param_leaks_after_call_err`). #124 stayed open for
   the NAMED half until F-OURO-48 gave each call its environment.

*Closed by an extra fix in the same commit:*

5. An observed function's numeric PARAMETER kept its observer slot
   across calls — #217's rule for locals, never applied to parameters,
   because Part 2a's `aot_set` does not touch the slot.
   `probe of 10.0 / probe of 4.0 / probe of 1.0` answered VM
   improving/improving/improving, AOT improving/moving/oscillating,
   both rc 0. Fixed with an `aot_obs_reset_name` before the seed;
   `t327_obs_report_of_param` is the regression.

*Recorded here, fixed by F-OURO-51* (literal text is parsed at build time,
and only text that may ask the observer opens the gate, so `classify` costs
nothing):

6. *`eval` does not open the AOT's whole-program observer gate.* The
   VM's gate lists `eval` (const_pool_names_observer); the AOT's
   `uses_observer` counts only predicates and the four special forms, so
   an UNOBSERVED program whose only observer read is inside an eval'd
   string compiles its names to C statics and the eval'd read dies:
   `x is 100.0 ... eval of "report of c"` → `Error line 1: undefined
   variable 'c'` where the VM answers `diverging`. The obvious fix was
   to widen `uses_observer` to the VM's reader-name
   set, and that set includes `classify`, which four existing fixtures
   (t43, t94, t203, t206) and `test/programs/match.eigs` use as an
   ordinary `match` helper; widening would turn every one of them into
   an observed (boxed, unvectorised) program. Out of scope for the
   per-name round, recorded here as the next question. `t325_obs_eval_all`
   pins the ALL fallback in a program that IS observed, which is the
   half this round owns.

**Pinned by:** sixteen new fixtures — `t297_obs_per_name_module` (a
named channel beside un-named counters at module scope),
`t298_obs_per_name_function` (a function reading a module numeric, a
boxed call argument, an outward write from an observed function),
`t299_obs_per_name_outward` (invariant 14b: one non-observing helper
writing one named and one un-named module name),
`t324_obs_bare_predicate_all`, `t325_obs_eval_all`,
`t326_obs_per_name_interrogatives` (`prev of` / `where is _ at` /
`why is _ at` / `what is _ at` beside an un-named counter),
`t327_obs_report_of_param`, `t328_obs_fn_called_from_unobserved`,
`t329_obs_per_name_fn_for_binder`, `t330_obs_module_for_binder` (the
arm deliberately left on the flag), `t331_obs_named_written_in_fn`,
`t332_obs_observe_and_trajectory` (the census's naming set is the VM's
reader set, not just `report`), `t333`/`t334`/`t335` (the three binder
discriminators) and `t336_obs_param_leaks_after_call_err` — plus the
pre-existing observed set (t27, t107, t108, t119, t202, t203, t206,
t218, t244, t305) and the bench tier.

**Planted faults, each red for its own reason** (revert-in-place on the
tree being committed, rebuild, `git checkout -- .`): dropping the
`report`/`observe` operand from the census reddens six fixtures
including t202 and t305; treating ONE named channel as un-named reddens
t297 (`undefined variable 'ch'`) and, on the other channel's name, t331;
deleting the bare-predicate ALL fallback reddens t324 AND t27; removing
`eval` from the opaque set reddens t325; reverting the module-numeric
seed reddens t202/t299/t328; reverting the boxed-call-argument arm
reddens t107/t298; reverting the outward-observe marks reddens t299;
reverting the three binder arms reddens t333/t334/t335; reverting the
ident read + module decl loop reddens fifteen. The parameter env seed
was the ONE conversion no existing fixture discriminated — reverting it
left the whole tier green — which is what sent the search for
`t336`; with t336 present the revert is red.

**Status: FIXED.** `bash aot/test/run.sh` 402 PASS / 0 FAIL (64 refusal
guards still exercised), `bash test/run.sh` 63 programs + bootstrap
fixed point, both against the pinned v0.43.0 oracle.

**Follow-up (2026-09-07): the compiler's own storage report was left
STALE by this round, and is now gated.** `--dump-inference` (#65) prints
one record per name saying which storage class the emitter picked; three
of its sites still keyed the reported `kind` off the whole-program
`g_observed` flag, so `compile.eigs test/t297_obs_per_name_module.eigs
--dump-inference` called `total` and `i` `observed-env` while the same
transpile emitted `static double eig_total` / `static double eig_i` with
no `aot_observe_num` or `aot_get_num_named_ic` on either — the parameter
and function-local records were wrong the same way. No value, verdict or
exit code moved; what was wrong was the instrument, which is the class of
a comment that overclaims. All three now call `obs_name`, the predicate
the emitter itself consults (a sweep of every `g_observed` read inside a
`--dump-inference` producer found exactly those three; the `for`-binder
records already read `g_forunbox`, which IS what the emitter reads). And
the dump had no test at all, which is why it could drift: the new
`aot/test/dump_inference_gate.sh` (wired into `aot/test/run.sh`) joins
the dump against the C the SAME transpile emits for t297 and t298 — a
name reported `double`/`long` must carry no observer storage call and
must be declared at that C type, a name reported `observed-env` must
carry one — and its header states which dump fields it does NOT
adjudicate. Reverting any one of the three sites reddens it by name.

## F-OURO-40 — struct lowering of statically-shaped dicts: re-scoped from "~2.8x, the gap to real-time" to ~10% of DMG's runtime; do the numeric-dispatch calling convention first — BY-DESIGN / not-now (#133; recorded, not scheduled)

Ledger of record for ouroboros#133 (split from #130). Nothing here is a
divergence: field access through the inline caches is byte-exact and
gated (t88_dispatch, t92_field_fastpath_hot). It is a sizing record so
the next session does not start from the premise in the old title.

**The estimate history — the finding worth keeping.** #130's title
claimed struct lowering was worth ~2.8x and was "the remaining gap to
Game Boy real-time". Both halves were wrong: the gap was closed WITHOUT
it (ouroboros#129 stopped interpreting loaded modules, #130 added inline
caches on dict fields and env names, unboxed comparison against a
numeric operand, borrowed field/index access and a stack argument vector
for `dispatch` — DMG at 135.8% of hardware, AOT 5.6977 MHz vs VM 1.3010
MHz, `cpu_instrs.gb --cycles 1500000` n=7, dev box, re-READ from
DMG/CLAUDE.md); and the ~2.8x came from SUMMING the profile's dict-access
rows, which assumes the cost is the OPERATION when it was the LOOKUP —
far cheaper to remove. #133's body then sized the residue at ~13% (the
three field helpers, fully cached: `aot_dot_get_tb_ic` 5.8%,
`aot_dot_set_num_tb_ic` 4.7%, `aot_dot_num_tb_ic` 3.5%). PR #137 took the
cheap half and re-measured: the three helpers plus `aot_index_get_ib`
were 20.8% across 968 call sites, every one a plain out-of-line `static`
— a real call for what is, on a hit, a bounds check, a pointer compare
and an array index. Splitting each into an inlinable fast path plus a
`noinline` slow path (semantics unchanged by construction: every non-hit
case falls through to the untouched original) bought **1.062x** and cut
the helpers 16.7% → **9.8%**; boxing + refcount (`make_num` /
`free_value` / `val_*`) went 20.9% → 27.4% of the remainder;
machinery:work 4.36:1 → 3.87:1. So struct lowering now targets ~10% of
runtime directly plus whatever share of the boxing is attributable to
dict-held numbers: best case ~1.1–1.15x. (Profile percentages re-READ
from the #133 thread; they need the DMG ROM run under `perf` on the dev
box to re-run.)

**Verified at HEAD (re-RAN):** the #137 split is in the tree —
`aot/aot_rt.h:424–481` holds the four `static inline` fast paths
(`aot_dot_get_tb_ic`, `aot_dot_num_tb_ic`, `aot_dot_set_num_tb_ic`,
`aot_index_get_ib`), their slow paths are `__attribute__((noinline))` at
1923 / 2352 / 2366 / 2381 (merge 70f78bf). DMG transpiled at HEAD with
the pinned c1684bc compiler (`compile.eigs /home/user/DMG/dmg.eigs`, rc 0,
27 s, 8,163 lines of C): `aot_dot_num_tb_ic` 352 sites,
`aot_dot_set_num_tb_ic` 248, `aot_dot_get_tb_ic` 24, `aot_index_get_ib`
49 — 673 in total, against #137's 968 on its own tree (rounds 138–191
rewrote element and field access — round 170's borrowed field/element
arguments and numeric element class among them — so this is the tree's
count, not a measured reduction of the same sites). The generated C also
shows the shape the lowering would target: 805 function-static
`AotNameIC` caches and 898 dict-field IC pairs (`static int __icN = -1;
static const char *__ickN`).

**Why the boxing is not dict-shaped** (attributed with a frame-pointer
build after three guesses were wrong — re-READ): `run_headless_loop`
directly 2.47%, opcode-handler wrappers via `aot_dispatch` 2.46%,
`fetch8` 1.20%, `handle_interrupts` 0.95%; no dominant source, and the
largest single one is `__wrap__op_*` boxing a `double` return the caller
immediately unboxes — which a **numeric-dispatch calling convention**
fixes, not struct lowering. Hypotheses killed by counting before any
code: interning literal constants (268 of 523 `make_num(` sites are
literals, only 18 in hot functions); `mem.data[addr]` boxing dominating
(45 static sites index a buffer through a dict field; most
`aot_index_get_ib` calls index a LIST to reach a dict, `ctx[0].pc`, and
allocate nothing); box-then-collapse on assignment
(`aot_lv_set(&slot, make_num(...))` appears 0 times — #132's
numeric-write inference already catches those).

**Recommendation, unchanged:** size any struct-lowering work against the
~10%, not the old estimate, and do the numeric-dispatch calling
convention first — smaller, safer, and it targets the larger measured
cost. This is the second time on this axis that an estimate built by
summing profile rows came out wrong; the next one needs a
frame-pointer attribution before a design.

**What a SOUND bail-out would need** (the hard part is the bail-out, not
the lowering — a dict is a first-class value and the failure mode is a
silent wrong number, the class this repo exists to eliminate): a
whole-program escape analysis that refuses lowering for any dict that
is printed or formatted, passed to a builtin, returned or stored into a
generic context (a list element, another dict's field, a function
value's capture), indexed by a computed string, aliased through a
container (`ctx[0].pc` is the common DMG shape), compared or hashed by
identity, or can gain, lose or retype a key at runtime — and it must be
conservative in the direction of NOT lowering, with a differential
fixture per escape class (the F-OURO-32 rule: a refused shape must be
loud, never coerced). Without that analysis in hand the lowering is not
buildable safely; with it, the ceiling is the ~10% above.

**Status: recorded, not scheduled.** Reopen as an issue when the
numeric-dispatch convention has landed and the residue is re-measured;
if the helpers are still ~10% then, this entry is the sizing.

## F-OURO-41 — concurrency under the AOT: `task_spawn` has no run loop — CONSTRAINT (#188; arm A open and refused by name; arm B, `spawn` with questions, and arm C, shared emitter globals, FIXED)

Ledger of record for ouroboros#188 (blind-critic round 108). One root —
concurrency builtins were admitted through generic dispatch with no
execution basis — three arms. Arm A is loud (build-time refusal or named
runtime death), and what remains of it is design work; arms B and C are
fixed. The text was verified at HEAD 61f8319, 2026-09-06, against the then
pinned c1684bc oracle; each item marked re-RAN or re-READ is of that day.

**Arm A — `task_spawn`: the task never runs.** `task_spawn` accepts the
AOT's `make_builtin` wrapper and enqueues the task, but the cooperative
scheduler is pumped only by the VM dispatch loop (vm.c `CASE(CALL)`:
`g_task_suspend_request` honoured at `base_frame == 0` →
`vm_suspend_halt`); `task_join` sets the request and returns its
placeholder `make_null()`, and native `main()` is plain C with no run
loop. Same root for the `task_sleep` racers (VM `["a", "b"]`, AOT `[]`)
and `task_recv` (VM `hello`, AOT `null`). Shipped: (1) round 108's
BUILD-TIME refusal by name (`mentions_any` in `emit_program`): every mention of
the builtin counts, wherever it stands, because a function value can reach it
through any variable. A parameter, a variable or a function inside a function that
has this name, and a name of an imported module, is something else and doesn't
count (`t1214`). A name `task_spawn` at the top level of the main file or of a file
it loads is still refused: before its assignment has run, it is the builtin;
(2) round 189's BOOT REBIND for the seam the AST walk cannot see —
`aot_replace_builtins` (`aot_rt.h`, called from `main`) binds `task_spawn` in the
builtin env, where an interpreted module looks too, to
`aot_task_spawn_no_loop`, which raises `AOT: task_spawn -- no run loop …
(ouroboros#188)` at the call line, the same shape the VM uses for
sandbox-blocked builtins. A computed-path `load_file` is refused at build
time since #127 (`aot/test/refuse/load_file_computed_path.eigs`), so the
residual shapes are an `eval` string and a literal `load_file` the
static pass cannot resolve (test_supervise was one, `load_file of
"lib/supervise.eigs"` from `tests/`; it is refused when it is built now).
Re-RAN the issue's repro (`define worker(x) … w is task_spawn of
[worker, 21] / print of task_join of w`): VM `42` rc 0; AOT build
refused with the round-108 text. Re-RAN the rtrefuse fixture
(`aot/test/rtrefuse/task_spawn_runtime_load.eigs`, the eval shape): VM
prints `spawned` rc 0; the binary BUILDS and dies `Error line 3: AOT:
task_spawn -- no run loop: …` rc 1 (the run.sh arm at 271–300 requires
exactly that: VM rc 0, AOT builds, binary nonzero with the `# EXPECT:`
text; rc 0 fails as "still silent"; planted at round 189 by removing the
rebind line — the binary printed `spawned` at rc 0).
*To lift:* a native task substrate. A compiled worker is a C function,
so it cannot be suspended at `task_sleep` / `task_recv` without a
coroutine mechanism (ucontext, per-task C stacks, or threads with a
baton). That is a runtime design decision, not a patch — and the VM's
scheduler contract ("a task suspends only at base_frame 0, never inside
a nested evaluation") is itself a VM-shaped rule worth questioning
before mirroring (CLAUDE.md: match the VM by default, but a refusal
forced by a rule that is not a property of the source is a LANGUAGE
finding).

**Arm B — `spawn` with an observed/temporal function: SIGSEGV rc 139 or
silent wrong counts.** *Fixed by F-OURO-48: observed variables belong to the
call, and both refusals and their fixtures are gone (`t1002_spawn_questions`).
What follows is the state before that.* Part 2a routes every local of an observed
function through the PROCESS-GLOBAL env by name
(`aot_observe_num(__eigs_g, "seen", …)`, `aot_set(__eigs_g, "i", …)`);
two OS threads race one slot while first-observation grows the obs
array: `undefined variable 'seen'` then rc 139 where the VM prints
`4000 / 4000`, and LOWER contention is worse — an unobserved worker
calling an observed helper printed `6397 / 6223` at rc 0. The axis is
exactly `func_observed` (compile.eigs:5933): unobserved workers, traced
programs, and module-scope observation while workers run are byte-exact.
Shipped: round 108's program-wide refusal — `spawn` mentioned anywhere
AND any function in the unit observed (compile.eigs:11145–11150, keyed on
any observed function, not on `spawn`'s argument, because the function
value can flow dynamically). Pinned by
`aot/test/refuse/spawn_with_observed_fn.eigs` (the direct shape) and
`spawn_observed_helper.eigs` (the unobserved-worker-calls-observed-helper
shape). Re-RAN the issue's repro: VM `4000 / 4000` rc 0; AOT refused
naming `'reader'`. Re-RAN the control (same program, no `report`): VM
and AOT both `4000 / 4000` rc 0, byte-exact — the refusal is on the
axis and not wider.
*To lift:* per-call envs for observed functions — the observer slot must
be FRAME-owned, not name-keyed on the global env. This is the same Part
2a design gap #123/#124 (locals leaking into module scope), #126 /
F-OURO-39 (the gate — now PER-NAME, which removes the cost for names no
read can name but leaves the name-keying itself in place for the ones it
does) and #217 (round 196, t305: a function's observed locals — and,
since #126, its observed numeric PARAMETERS — get
`aot_obs_reset_name(__eigs_g, …)` at entry so the slot is fresh per call
— a reset ON the global slot, which is exactly what two threads cannot
share) all name from different sides. F-OURO-32/35's
per-call env `__eigs_l` already exists for boxed locals; the observer
store has to move with it. Inherited design, pre-v1 — question it rather
than design around it.

**Arm C — compiled threads share mutable emitter globals**
(test_spawn_parallel). *Fixed: the name caches are off while a thread runs, and the
temporaries of a statement, the scopes and the list of running calls belong to a
thread. `test_spawn_parallel` and `test_spawn_gc` matched in 100 of 100 runs each,
half of them on one core, and left the ledger (#352). What follows is the state
before that.* Corpus round 170 (1eabb16): the program built
under the AOT and re-run three times against the VM gave mismatch (w9
1719 for 1675, w10 1775 for 1725; 7/12 passed), SIGSEGV, mismatch — it
had matched once inside the gate by luck. Its ledger row is **NONDET**
(`aot/test/canary/corpus_expected.txt:56`, re-RAN `grep`; test_spawn_gc
at :55 carries the same class), a class `aot/corpus_diff.sh` (68–105)
excludes from BOTH sides of the comparison so a lucky run cannot read as
an improvement and the kept observed set carries the row forward
(8dc140f). Root: spawned compiled code shares the emitter's per-program
statics — the inline caches (`static AotNameIC __nNN` and the dict-field
`ic`/`ick` pairs are function-static in the generated C: 805 and 898 of
them in DMG's unit at HEAD), the dispatch tables, and
`g_trace_current_line`. Rule already in force: any NEW per-program
runtime state is thread-local from day one — round 171's temporary stack
is `__thread` (aot_rt.h:2017, re-RAN). *To lift:* make the existing
emitter globals thread-local or per-thread-arena (the ICs are the bulk:
a `__thread` IC costs a TLS indirection on every cached access, so this
wants measuring on the DMG canary before it is the default), then the
row leaves the ledger when the outcome is MATCH on every run.

**Corpus rows now:** test_task_osr, test_task_sleep_order and
test_supervise, all REFUSE (`native-task-scheduler`, #345); test_obs_mt_race,
test_spawn_parallel and test_spawn_gc match and have left the ledger.
Reach beyond tests (re-READ): `lib/supervise.eigs`,
`lib/sync.eigs`, `lib/concurrent.eigs`, liferaft's `cluster.eigs`, eddy's
`dst_core` / `txn_dst` / `rw_dst`, EigenGauntlet's `concurrent_lab` /
`cross_lab`, EigenOS demos, three `examples/task_*.eigs` — every
task-using consumer previously compiled to a binary whose tasks silently
never executed; they now refuse loudly.

**Status: arm A is open, arms B and C are fixed.** A native task substrate is a
design decision of its own. The refusals of arm A and its rtrefuse programs are the
contract until then — a lift must delete the refusal it replaces, not widen it.

---

## F-OURO-42 — writes to an existing module binding and its history (#218, #387)

EigenScript#2474 changed the routing described below. A plain write to
an existing outer binding updates it even when the function interrogates
the name or an inner function reads it. A local declaration and a
loop-scoped binder still create separate bindings. If the module's
conditional assignment never ran, there is no outer binding to update: the
write then makes a variable of the call, as F-OURO-50 describes for names that
the module assigns only later.

**Historical behavior on the v0.43.0 pin**


**The VM's rule (v0.43.0, `compiler.c` `emit_assign_for_tos` +
`scan_for_interrogated`).** Inside a function, a plain assign to a name
the SAME function interrogates (`prev of`, `what/when is .. at`, the
observer interrogatives) is never slot-eligible and never outward: it
compiles to `OP_SET_FN_NAME_LOCAL`, a fresh binding in the frame env. So
the write never reaches a same-named module binding, a read BEFORE the
first write in the call still walks the chain to the module binding, the
frame binding dies with the call, and `prev of` / `what is .. at` read the
process-global name-keyed tape, module writes included. Round 197 refused
the whole class by name (silent-wrong before that: the AOT wrote the
module static). Measured on the pin, every row rc 0 unless said:

| shape | VM | AOT before | AOT now |
|---|---|---|---|
| the issue's program: `z is 1.0`; `u`: `z is 0.25 / return prev of z`; `u2` same without the interrogative | `1 1 0.25 0.25` | build refusal (round 197); silent `1 0.25 0.25 0.25` before it | `1 1 0.25 0.25` (t310) |
| read / `prev of` before the write, then after; a sibling fn reading `z` during the call; second call (module `z` written twice: 1.0 then 2.0) | `2 1 0.25 2 2 2` on call one (the pre-write read and the sibling both see the module 2, the tape's `prev` is 1 then 2), module still 2, then `2 2 0.25 2 0.25 2` | refusal | match (t311) |
| write in an if/else arm, in a `loop while` body, compound `+=`, an int-class module name (`m is 1`), `z is z + 1` (reads the module 1 each call) | call-local each time, module untouched | refusal | match (t312) |
| for-binder over the name (round 182 loop scope) with a plain write before / after / only inside the loop | binder loop-scoped; post-loop read = the call-local if written, else the module; `prev of z` = last binder value | refusal (only the binder-only form was excluded) | match (t313) |
| `what is z at L` / `when is z at L` from the function and from module scope | tape reads see the call-local's writes | refusal | match (t314) |
| module-OBSERVED program (`report of z` / `stable of z` at module scope), non-observing function | the module slot's answers are those of the control without the writes; module value unchanged | refusal | match (t315) |
| module `z` conditionally UNBOUND (a boundness bit); `u` writes and reads `prev of z` twice; module read after | `null`, `0.25`, then `undefined variable 'z'` rc 1 | refusal | match incl. the death (t316, `_err`) |
| recursion (`z is n` then `print of (u of (n - 1))` inside `u`, `u of 2`) | each frame its own `z`; the tape carries 1.0/2/1/0 so every `prev of z` answers 1 and the module stays 1 (`1 1 1 1`) | Part 2a's own refusal ("observed/temporal function calls another observed/temporal function") | unchanged — that refusal predates this round and is not this class; the pair itself would be exact, C stack storage gives a frame its own copy |

**Mechanism.** `g_cur_interloc` (per function; `aot/compile.eigs`): a
plain (unmarked) assign anywhere in the body, the name in THIS function's
interrogated set (`g_cur_interrogated`), not a parameter, a module NUMERIC
binding (`gnm`; the round-133 demotion already takes any name a function
writes a boxed value into off that map) whose every writer in this body is
numeric under the post-merge maps, the function not observed, and no
nested define/lambda reading the name. Members get round 151's shadow pair
(`double eig_z$loc; int eig_z$isloc`): every write stores into the pair
and traces under the name (`aot_trace_assign`, observing nothing); every
read — `emit_num`'s and `emit_val`'s ident arms — dispatches
`(eig_z$isloc ? eig_z$loc : <this regime's module read>)`, the fallback
computed by re-entering the arm with the mark cleared, so the bit-guarded
static, the int-cast static and the env read (module-observed regime) all
stay exactly what they were. `prev of z` under a module boundness bit
accepts the pair's flag as bound-in-scope. C stack storage makes recursion
exact for free; the pair is suppressed while a loop-scoped for-body over
the same name is emitted (the block-local IS the binding there, EigenScript
#1074), and `g_int` drops the name so no `long` read bypasses the pair. The
round-151 shadow (`g_cur_shadowbit`, writes routed on the module bit) is
pruned of members: their writes are unconditionally call-local.

**CONSTRAINT — still refused by name, each with its own reason in the
message and a `test/refuse/` fixture (the VM runs every one rc 0):**

- **boxed module binding** (`z is "a"`; `interrogated_module_write_boxed`)
  and a **numeric binding written a non-numeric value**
  (`interrogated_module_write_nonnum`): the pair is a C double; a `Value*`
  pair under the owned-read convention (env reads hand out a new ref, the
  pair would have to as well, and release at every exit as the generic-
  parameter rebind does) is not emitted. VM: `a a` / `1 1`.
- **an RHS this pass cannot TYPE**
  (`interrogated_module_write_boxed_rhs`): `z is k` with `k` a plain `for`
  binder in a traced program is an env-boxed read (`g_forunbox` only fires
  untraced), so `is_num_expr` says no even though the value IS a number at
  run time. The VM binds `z` function-local regardless (prev 1, module 1);
  the pair is a C double and an unconditional unbox would die where the VM
  does not, so the name leaves the class and the refusal says exactly that
  ("not PROVABLY numeric here"). The same reason arm covers the genuinely
  non-numeric writer above — one message, both causes named.
- **observed function** (`converged of z` in the body;
  `interrogated_module_write_observed`): Part 2a keys its locals into
  `__eigs_g` by NAME, where the module binding already lives; the VM gives
  the frame binding its own observer slot (`0`, prev 0.25, module 1). The
  per-call env (Part 2b, #123/#124 lineage) lifts it.
- **nested define/lambda reading the name**
  (`interrogated_module_write_nested_ref`): the VM's chain walk from the
  nested frame meets the encloser's call-local (`g of 1` = 1.25); a lifted
  C function reads the module static (2).
- **the bare `what is z` / `when is z`** (no `at`) are a PRE-EXISTING
  program-wide refusal ("temporal interrogative without `at` only supports
  `prev`"), not this shape's; t314 pins the `at` forms.

**The refusal advertised a DEAD EXIT, and the message is corrected**
(residual review 2026-09-07; found by the #218 critic on the boxed member,
measured here across all five). The message said "Mark it `local` to make the
VM's binding explicit, or rename the module binding". `local` is not an exit
for ANY member of this class, and it cannot be, by construction: a function
that interrogates a name is traced, and BOTH `local`-shadow guards
(`g_locshadow`'s numeric one and `g_boxshadow`'s boxed one) test
`(g_observed == 1) or (g_traced == 1)` first. Measured — each refuse fixture
rewritten with `local` on the write, then transpiled against the v0.43.0 pin:

| fixture | with `local` | with the module binding renamed |
|---|---|---|
| `interrogated_module_write_boxed` | refused: ``` `local z` shadowing a module binding is not supported here (observed/temporal function …) ``` | transpiles |
| `interrogated_module_write_boxed_rhs` | same refusal | transpiles |
| `interrogated_module_write_nested_ref` | same refusal | transpiles |
| `interrogated_module_write_nonnum` | same refusal | transpiles |
| `interrogated_module_write_observed` | same refusal | transpiles |

5 of 5 dead, 5 of 5 reachable. The message now names the RENAME exit and says
plainly that `local` is not one here and why. `interrogated_module_write_
boxed.eigs`'s `# EXPECT:` line was moved off "assigns module name 'z' that it
also interrogates" onto the exit sentence itself, so the wording cannot rot
back: restoring the old message leaves the transpile refusing (rc 1) but
makes the refuse tier fail "refused, but not for the stated reason" —
verified by planting the old string. A refusal may only name exits reachable
for the shape it refuses; that is now pinned rather than reviewed.

**Not this class, found while checking the flagship program (residual,
needs its own issue).** `dynamics/physics.eigs`'s `frame-velocity` line
still diverges (VM `-0.38236…`, AOT `0`) — but `x` there is NOT a module
name (every `x is state[0]` sits in a function body), so the round-195
attribution to #218 was wrong. Reduced to one cause
(`scratchpad r2_phys_shape.eigs`): a NON-parameter, non-interrogating
function's plain local is a frame SLOT on the pin, and EigenScript#1063
records a slot's writes only in a chunk that interrogates the name
(`local_traced`); the AOT's `traced_name` applies that rule to parameters
only and tapes every other local's writes. `define stp(st) as: x is st[0] /
x is x + 1 / return [x]` then `fv`: `x is st[0] / st is stp of [st] / x is
st[0] / return x - (prev of x)` prints 1 on the VM (fv's two writes on the
tape) and 0 under the AOT (stp's writes taped too, so `prev` is the value
just re-written). Name-routed locals still tape on both sides (`local w`
over a module name, a plain write to a module name before its binding
exists: VM 6 = AOT's rule) — the mirror is `local_eligible`'s predicate
(slot iff not captured / interrogated / env-bound / outer / module-named),
not "every non-parameter".

Also pre-existing, met by t312's first draft: a module variable named `n`
makes every zero-argument call refuse "passes a 0-element literal list to
its single parameter" (`n is 1 / define bumpn() as: return n / print of
(bumpn of [])`; the base compiler refuses it too) — a name clash inside
the compiler's own arity bookkeeping; t312 uses `m`.

Gates (oracle `/home/user/wt/eigs-pin`, the v0.43.0 pin): `aot/test/run.sh`
→ `381 PASS / 0 FAIL`, `--- bench tier: 12 program(s) build-checked ---`,
`PASS: load_file_shadow (A/B layout from the shadowing cwd + stdlib-from-child
layout, 4 assertions)`, `--- refusal tier: 60 guard(s) exercised ---`,
`--- runtime-refusal tier: 1 residual(s) exercised ---`, `--- all AOT parity
tests passed ---`; `test/run.sh` → `ALL PASSED (63 programs + bootstrap)`.
Planted faults: re-emitting the outward write flips t310 (`print of z`
1 → 0.25) and t311; forcing the read dispatch to the module fallback flips
t311 and t312. `aot/tools/envelope_census.sh` (transpile tier,
CENSUS_TIMEOUT=120, over a symlink root of the 26 ecosystem repos — the
default root under `/home/user` also sweeps the throwaway `wt/` worktrees,
whose population changes mid-run and makes two runs incomparable): base
8fb02d6 and this branch both `transpiles: 81   refused: 35   timeout: 0
(total 116)`, and the per-program verdicts are byte-identical. The class is
absent from the ecosystem corpus, so the count neither rises nor falls —
the envelope gain is measured by the fixtures, not by this instrument.

## F-OURO-43 — module namespacing is the whole answer to splice collisions: the guard is gone, the renamer covers every free write at every depth, recursively — FIXED (#141)

**BUG (in ouroboros; the class the issue was opened on).** `import` (#121)
SPLICES a module's top-level statements into the program, which merges the
two scopes. Three silent divergences followed, each rc 0 with an empty build
log: a program binding a module's private name at depth (`define reset() as:
counter is 999` → VM `0, 1`, AOT `999, 1000`); two modules sharing a
top-level name (`ma.state`/`mb.state` merged — the dict snapshots stayed
right while the FUNCTIONS went wrong); a program reading a module-private
name it never bound (`import mymod; print of counter` → VM `undefined
variable`, AOT `0`, a default-initialised C global). The first answer was a
name-comparison GUARD; four blind-critic rounds found four holes in it, and
round 7's measurement ended it: `is` is outward-mutable, so a bare `ctr is
99` inside ANY module function writes the merged scope — 66 of 77 stdlib
modules do it (892 distinct names, median 10, 56 modules with names as
common as `i`/`n`/`key`). A sound guard refuses nearly every program that
imports anything; a precise one has holes.

**The fix (on the tree since the #121 follow-on rounds; this entry closes the
issue against its bar at the v0.43.0 pin, and fixes what re-checking it
found).** `splice_module` renames a module under its own prefix: every
top-level binding AND every free assignment target at any depth
(`module_bindings` ∪ `collect_free_assigns`) becomes `<M>__<name>`; every
binder — parameter, `for` variable, `try` name, listcomp variable — becomes
`<M>__bnd__<name>` with occurrence-scoped shadowing (`rename_ast`); a
module's own `import` recurses, so a transitively imported module is renamed
under ITS prefix and bound in the importer's namespace as `<outer>__<inner>`
→ `__moddict_<inner>`, the VM's cache identity. The issue body's spec
("rename top-level bindings") is insufficient and the first comment's
correction is what is implemented — arm B is the planted fault below.

**Two boundaries the renamer must NOT cross, both now fixtured.**

- A free **READ** of a name **that is not in the rename set** is left alone.
  The criterion is membership of `module_bindings ∪ collect_free_assigns`,
  NOT "the module binds it" — an earlier version of this sentence said the
  latter and was false, which is the whole of F-OURO-44 below: `_pmix` never
  binds `gx` at its top level, yet a free `gx is 5` inside a function body
  puts `gx` in the set, and the READ on the line above it was renamed with
  the write and answered `null` where the VM resolves outward. What is true,
  and what t322 pins, is the case where nothing in the module writes the name
  at all: the VM resolves reads and calls dynamically across the module
  boundary; only WRITES stop at its edge (`docs/LANGUAGE_CONTRACT.md`,
  Modules; EigenScript#373/#1056). Measured on the pin, `_xread.readg` → 42
  and `_xread.callg` → 6, VM = AOT (t322). The overlap — in the set AND read
  before its first write — was refused by name from F-OURO-44 on and compiles
  since F-OURO-50 (t323, t1052, t1055).
- A module `local` is not renamed either; it is handled by the emitter's
  `g_locshadow`/`g_boxshadow` layer. That covers the one case the issue's
  first comment flagged as maybe needing a refusal by name — `lib/tensor.
  eigs`'s `scale` (a top-level function plus `local scale is …` in two other
  functions), measured there as 1 of 77 modules. It needs no refusal, over a
  top-level function AND over a top-level number: t321 is byte-exact
  (`7/11/110/12/100/1/2`), and `import tensor` still refuses — for the
  unrelated reason that `tensor__linear` is used as a value and takes a
  tensor parameter.

**What re-checking the closure fixed in the renamer itself.** `G_MODPFX` —
the binder prefix — was never restored after the recursive splice of a
module's own `import`, so every binder of THAT module after its `import`
line carried the INNERMOST module's prefix.

**The two `ctr` counts in the first version of this paragraph were wrong and
are corrected here** (found by the #141 critic, re-measured 2026-09-07 with
`grep -oE '\b<sym>\b' | wc -l` on the transpile of
`t320_import_chain_three.eigs` against the v0.43.0 pin — the metric is
occurrences of the exact C identifier; `grep -c`, which counts LINES and
also matches the `_b` boundness twin, reads 6 for the same symbol, which is
the number the critic reported):

| symbol | base (restore removed) | head (restore in place) |
|---|---|---|
| `eig_ch_leaf__bnd__ctr` | **4** (was written "18x") | 0 |
| `eig_ch_leaf__bnd__n`   | 18 ✓ | 4 ✓ |
| `eig_ch_mid__bnd__n`    | 0 | 6 ✓ |
| `eig_ch_top__bnd__ctr`  | 0 | **4** (was written "18x") |
| `eig_ch_top__bnd__n`    | 0 | 8 ✓ |

The 18 belongs to `__bnd__n`, and had been copied onto `__bnd__ctr` on both
sides. Every other count reproduced exactly, and the CLAIM is unharmed and
sharper for the correction: on base, `ch_mid`'s and `ch_top`'s binders do not
appear under their own names AT ALL (0 occurrences each) because all three
modules' binders carry `ch_leaf`'s prefix; on head each module's binders
carry its own.

**No output divergence was found for it, and that is stated rather than
dressed up.** A binder is a C BLOCK-local in the emitted code (the file-scope
`static long eig_<M>__bnd__<v>` beside it is never written by the loop), so
two modules sharing one binder name still read their own values: with the
restore removed, t318 and t320 both stay GREEN, and so does a probe crossing
a numeric module-level `for` binder in one module with a string one in
another. It is fixed as a construction bug — the point of a per-module prefix
is that two modules cannot share a name — and its evidence is the symbol
census above, not a red fixture. Restoring once at the end of the branch is
enough; a second restore after each recursion is dead (the inner call's own
restore puts back what it found — emitted C byte-identical with and without
it), so it was removed rather than kept as decoration. `module_shadow_names`,
the last unreferenced limb of the deleted guard, went with it.

**A second bug, found by the census and costing it seven honest rows:
`aot_is_builtin_name`'s `eval of name` probe printed E005 to stderr for
`report`.** Since v0.43.0 (EigenScript#1102) `report` is a reserved observer
FORM, never a value, so `eval of "report"` on the pin PRINTS `Parse error
line 1:1: 'report' is a reserved observer form; use it with 'of variable',
never as a binding [E005]` before throwing into the catch below it. That line
then became the FIRST stderr line of every transpile of a program that
mentions `report` — which is exactly what `aot/tools/envelope_census.sh`
reports as the refusal reason. Measured on
`aot/test/t127_obs_outward_writer.eigs`: base 8fb02d6 prints the E005 line on
a SUCCESSFUL transpile (rc 0), this branch prints nothing.
`report`/`report_value` are answered `0` before the probe, and seven census
rows recovered their real reason (below).

**A third, in the instrument: `envelope_census.sh` silently truncated its own
table.** Under `set -Eeuo pipefail`, a refusal that printed NOTHING to stderr
made the `why=$(grep …)` assignment exit non-zero, which aborted the run
mid-table — no summary line, no remaining rows, and exit 1 against the
script's own documented "Exit: 0 always" contract, so a caller redirecting to
a file is left with a partial table that looks whole. Two runs here stopped
at row 40 of 116 and were read as "stalled" until the exit path was traced;
reproduced deterministically with a fake `EIGS` that exits 3 silently (the
unpatched script stops after the header, rc 1; patched it tables both rows
and summarises, rc 0). The `(no diagnostic)` fallback already written for
this case could never run. Now `|| true`, and the fallback names the exit
code.

**Fixtures** (all byte-exact vs `/home/user/wt/eigs-pin/src/eigenscript`,
v0.43.0): `t96` (body repro 1, importer binds the module's name at depth),
`t97` (repro 2, two modules one name), `t98`/`t99` (the guard's exemption
hole / binder shadowing), and new here: `t317_module_private_read_err`
(repro 3 — both die `undefined variable 'counter'` at line 16, rc 1 both,
`_err` class); `t318_import_transitive` (arm A — `8 / 50 / 1`, and `keys of
_arm_outer` omits `_arm_inner` per the #142 privacy rule);
`t319_module_nested_free_assign` (arm B — `99 / 1`);
`t320_import_chain_three` (`ch_top` → `ch_mid` → `ch_leaf` under
`test/eigs_modules/<n>/<n>.eigs`, the one import fixture that resolves
through the `eigs_modules` step of the VM's chain; `112 / 127 / 127 / 15 / 3
/ 1000` with snapshots `100 / 10 / 1`);
`t321_module_local_shadows_own_fn`; `t322_module_free_read_crosses`.
(This paragraph named them `t308`–`t313` when it was written — the files have
always been `t317`–`t322`, as the planted-fault paragraph below and the
G_MODPFX one above both say. Corrected in the residual review.)

**Planted fault:** delete the `collect_free_assigns` line from
`splice_module` — i.e. build exactly the issue body's spec, top-level rename
only — and t319 goes AOT `99 / 99` against VM `99 / 1`, rc 0 both, empty
build log: red on output, in the silent-wrong class. t96 (repro 1), t318 and
t320 all stay GREEN under the same plant, which is why arm B is the gate and
repro 1 is not.

**The guard is gone.** `grep -n 'collid\|collision' aot/compile.eigs` leaves
comment mentions, the #165 nested-define guard and the kind-flip guard
("colliding pair") — no name-comparison refusal between a module and the
program — and `aot/test/refuse/` holds no fixture on it (its three became
t96–t98).

**The two road guards (the issue's second comment; EigenScript#1056 landed in
v0.43.0).** Both KEPT, both reclassified: neither is a road-dependence any
more, both are AOT lowering gaps, and each was re-measured on the pin here.

- *Conditional top-level binding* (`module_cond_binds`;
  `refuse/module_conditional_binding.eigs`,
  `refuse/for_body_fresh_binding.eigs`). #1056 made the `for` body uniform,
  so the road-dependent `for` exemption is already gone (it went with the
  #147 bump). What is left is not a road question but a RUN question: on one
  road, one file, `keys of M` is `["a", "t"]` when the `if` ran and `["a"]`
  when it did not, and the AOT builds that dict statically with no boundness
  bit on a C global — including the key invents one the VM lacks, omitting it
  drops one it has. Cost: `test_runner`, 1 of 77 stdlib modules.
- *Top-level `return`* (`module_has_toplevel_return`;
  `refuse/module_toplevel_return.eigs`,
  `refuse/loadfile_toplevel_return.eigs`). #1056 made the rule uniform —
  "ends the current FILE and yields its value" — and the roads now differ
  only in what the caller does with it (measured on the pin, one file `a is 1
  / return 7 / b is 2`: import → `keys of M` `["a"]`, `M.a` 1; `load_file` →
  7; as a main program → rc 0). The splice has no file boundary: a module's
  `return` inside main ends the program. Lowering it needs a per-file
  boundary (a `goto` past the spliced statements, or the module body as its
  own C function) — not built under this issue. Cost: 0 of 77 stdlib modules.

**Measured** (2026-09-07, under load — `uptime` load average 11–13 on a
4-core box shared with ~8 agents; these are COUNTS, not timings, so load
affects only how long they took):

- **Stdlib sweep**, `import M` for each of the 77 `lib/*.eigs` in the pin,
  through the transpiler: **71 transpile, 6 refuse**, and NONE of the six is
  a collision — `concurrent` (nested define captures `concurrent__item`,
  which the encloser rebinds), `eigen` (`lambda`), `observer` (rebinding the
  generic parameter `observer__bnd__val` in an observed program), `supervise`
  (`task_spawn`, ouroboros#188), `tensor` (`tensor__linear` used as a value
  takes a tensor parameter), `test_runner` (the conditional-binding guard
  above). The renamed names in those messages are themselves evidence the
  renamer ran.
  (Residual review, 2026-09-07: this becomes **70 transpile, 7 refuse** with
  F-OURO-44's guard in — `ui_w_special` is the one module it costs, and one
  `bnote is 0` line upstream restores it. `eigen` also changes WHICH refusal
  it hits first, `lambda` → the new guard; it refuses either way.)

- **Envelope census** (`aot/tools/envelope_census.sh` over a symlink farm of
  the 16 consumer repos, `EIGS`/`EIGS_DIR` = the v0.43.0 checkout,
  `CENSUS_TIMEOUT=240`, the patched script on BOTH sides so the only variable
  is `compile.eigs`): base 8fb02d6 **transpiles: 81 refused: 35 timeout: 0
  (total 116)**; this branch **transpiles: 81 refused: 35 timeout: 0 (total
  116)**. No regression, and **seven rows recovered their true refusal
  reason** from the `report` misattribution: `EigenGauntlet/src/cross_lab`
  (really `task_spawn`), `EigenGauntlet/src/observer_lab` (a temporal
  interrogative without `at`), `dynamics/life` (a function assigning a module
  name), `dynamics/orbit`, `dynamics/predicate_calibration`,
  `dynamics/predicate_fit` (`local` shadows of module bindings) and
  `iLambdaAi/scripts/generate_transformer` (`lambda`).
- **phugoid: 8 of 9 both before and after**, the recovery the issue's first
  comment demanded (it had fallen to 3/9 under the sound guard). The one
  refusal, `swarm.eigs`, is the unrelated nested-define outward-write guard.
- The issue comment's "census 85 → 79" is not directly comparable to these
  totals: discovery and the corpus have both changed since (116 rows now).
  What is comparable is the ratio's direction and phugoid's 9 rows, and both
  are recovered.

**An `import` cycle.** The VM raises `import: circular dependency — 'cyc_a' is
already being loaded`. So does the compiled program now, at the same `import`
(`import_refused`, `t1270`); it was refused with an unrelated message. The
`G_IMPORTED[mname] is 1` mark placed BEFORE the recursion is what terminates the
walk; `G_OPEN_FILES` says which files are still being read, by their real paths and
with those that `load_file` compiles in, because a circle can go through one of them
(`t1285`).

Gates at a6c50fb (`EIGS=/home/user/wt/eigs-pin/src/eigenscript
EIGS_DIR=/home/user/wt/eigs-pin`): `bash aot/test/run.sh` → 376 PASS lines,
`--- bench tier: 12 program(s) build-checked ---`, `--- refusal tier: 56
guard(s) exercised ---`, `--- runtime-refusal tier: 1 residual(s) exercised
---`, `--- all AOT parity tests passed ---`, rc 0; `bash test/run.sh` → `ALL
PASSED (63 programs + bootstrap)` incl. `PASS: bootstrap fixed point (and the
self-compiled program runs)`, rc 0.

## F-OURO-44 — a module's free READ that can run before its first free WRITE was renamed with the write and answered `null`; refused by name — BUG (fixed as a CONSTRAINT; #141 residual)

*Lifted by F-OURO-50. A name that a module only assigns inside functions belongs
to the function that assigns it: a read above the assignment, and one in another
function, looks outside the module. The guard described here and its fixtures are
gone; their programs are `t1052_module_free_names` now.*

**BUG, silent-wrong, pre-existing.** The splice renamer's set is
`module_bindings ∪ collect_free_assigns` (F-OURO-43): every top-level binding
of a module PLUS every free assignment target at any depth. For a top-level
binding that is exactly right. For a name the module only free-ASSIGNS inside
a body it is right for the write and wrong for a read that can run first.

```
_pmix.eigs                     p_readwrite.eigs
  define f() as:                 gx is 42
      print of gx                import _pmix
      gx is 5                    print of (_pmix.f of null)
      return gx                  print of gx

VM  (v0.43.0 pin, a6c50fb):  42 / 5 / 42   rc 0
AOT (93b6e42, and identical emitted C at its parent 8f4127b — this is NOT a
     #141 regression):       null / 5 / 42 rc 0, build rc 0, EMPTY build log
```

Found by #141's blind critic; F-OURO-43's own text described the boundary as
"a free READ of a name the module never binds is left alone", which this is a
counter-example to (the criterion is set MEMBERSHIP, not "the module binds
it"). That sentence is corrected in place.

**The VM's two rules are not mirror images, and both were measured before
anything was designed** (all on the pin):

- a **READ** of a name the module never bound at its top level resolves
  OUTWARD into the IMPORTER (`_xread.readg` → the program's 42, t322), and
  raises `undefined variable 'gx'` **at the read** when the importer has none;
- the **WRITE** is CALL-LOCAL. It does not reach the module scope either:
  calling `f` twice prints `42 / 5` BOTH times, and a `setit`/`getit` pair
  across two functions gives `0 / 42 / 42` — never 5. (Contrast PROGRAM scope,
  where the same three lines print `42 / 5 / 5`: the write IS outward there.)
  When the module DOES bind the name at its top level, the write goes to that
  binding and the importer's stays untouched (`7 → 5`, importer 42).

**Why not a correct compile.** The read's answer is per-call dynamic state
(has THIS call written the name yet?), the fallback is an outward lookup that
must be able to raise AT THE READ (not at entry — a body that only writes the
name must not die when the importer lacks it), and the emitted storage is a C
local with no boundness notion on the boxed path (`EigsSlot … = slot_null()`,
which is where the `null` comes from; the numeric path has `$b` but raises
instead of falling back). That is a storage-regime change across every read
arm, not a cheap proof. Refused by name instead — the same answer the
PROGRAM-scope member of this order class already got ("…does not provably
precede…").

**The guard** (`module_freeread_name` / `fr_scan` / `fr_func` / `fr_reads`,
called from `splice_module` right after `rset` is built). For each name in
`rset` that is NOT in `module_bindings`, a definite-assignment walk of the
module's statements: an `assign` counts only after its RHS is scanned (`x is
x + 1` with no earlier binding is a read-before-write); an `if` counts only
when BOTH arms assign; a loop body is never assigned on entry and never
assigns after; a `try` body never assigns; `unobserved:` does; a `func`
statement BINDS its name and its body is scanned INHERITING the enclosing
state (a closure can only run after its `define` statement — this is what
keeps `lib/ui_w_dialog`'s `file_dialog`/`_fd_on_select` in the envelope);
parameters, `local` declarations and `for`/`try` binders shadow the name and
skip the body, using `collect_local_decls`, the same whole-body approximation
`collect_free_assigns` itself uses.

**Sibling shapes, all measured VM vs the parent commit's AOT** (the
`p_readwrite` importer, `f` called once):

| module shape | VM | AOT at 93b6e42 | now |
|---|---|---|---|
| read at body depth 0, then write (`_pmix`) | `42 / 5 / 42` | `null / 5 / 42` **silent** | refused |
| read behind an `if`, write after | `42 / 5 / 42` | `null / 5 / 42` **silent** | refused |
| read in a doubly-nested block, write after | `42 / 5 / 42` | `null / 5 / 42` **silent** | refused |
| read then write inside a `for` body | `42 / 42 / 1 / 42` | `null / 0 / 1 / 42` **silent, 2 lines** | refused |
| write in one function, read in another | `0 / 42 / 42` | rc 1, `undefined variable '_frbw_split__gx'` (loud, at run time) | refused at build |
| write behind an `if` INSIDE a loop, read after it in the body | `null / 7 / 0 / 42` | same — MATCHES | refused (the conservative cost, below) |
| write at body depth 0, then read | `5 / 5 / 42` | match | accepted |
| BOTH `if` arms write, then read | `1 / 42` | match | accepted |
| nested `define nm` then `return nm` | — | match | accepted |
| write only, never read | `0 / 42` | match | accepted |
| read only, no write anywhere in the module (t322) | `42 / 42` | match | accepted |

The population was split between a SILENT member and a LOUD one; it is now
one build-time refusal for the whole order class.

**COST, measured, not estimated.** Stdlib sweep (`import M` for each of the
pin's 77 `lib/*.eigs`): **71 transpile / 6 refuse → 70 / 7**. The one module
is `ui_w_special` (`bnote`, written in five `elif` arms and read under a
correlated `has_black == 1` guard — sound analysis cannot accept it), and
**one `bnote is 0` line before the chain restores it** (verified: rc 1 → rc
0). `ui_w_dialog` was a second until the nested-`define` inheritance rule
above; `eigen` changes which refusal it hits first (`lambda` → this one) and
refuses either way. Envelope census over the 16-repo symlink farm at
`CENSUS_TIMEOUT=240`: base `transpiles: 81 refused: 35 timeout: 0 (total
116)`, this branch the same — and the tables are BYTE-IDENTICAL row for row,
verdict column and refusal reason alike, so the guard fires on none of the
116 consumer entry points.

**Fixtures.** `refuse/module_free_read_before_write.eigs` (the silent member,
with `_frbw_mix`), `refuse/module_free_read_no_write_in_fn.eigs` (the member
that was loud at run time, `_frbw_split`),
`refuse/module_free_read_in_loop_body.eigs` (the loop arm — two silent lines
on the parent, `_frbw_loop`), `refuse/module_free_read_loop_write_first.eigs`
(the control that rules out the cheap "first mention is a write" test AND the
honest record of the over-refusal, `_frbw_lexfirst`), and the parity fixture
`t323_module_free_write_before_read.eigs` (`_frok`) with one instance per arm
the scan branches on plus the never-written control.

**Planted faults.** (1) The pre-fix compiler (93b6e42's `compile.eigs`, run
from `aot/`) ACCEPTS all four refuse fixtures, rc 0 — the proof they detect
this change and not something else. (2) Deleting `fr_scan`'s two binding arms
(`func` binds its name, `assign` binds after its RHS) turns t323 into a build
refusal on `_frok`'s `a`. (3) Making `fr_func` restart at `[0, 0]` instead of
inheriting turns t323 red on `_frok`'s `d` AND evicts `lib/ui_w_dialog`
again — the arm has its own plant.

**Gates** at a6c50fb (`EIGS=/home/user/wt/eigs-pin/src/eigenscript
EIGS_DIR=/home/user/wt/eigs-pin`): `bash aot/test/run.sh` → 394 PASS lines, 0
FAIL, `--- bench tier: 12 program(s) build-checked ---`, `--- refusal tier: 64
guard(s) exercised ---` (60 → 64), `--- runtime-refusal tier: 1 residual(s)
exercised ---`, `--- all AOT parity tests passed ---`, rc 0; `bash
test/run.sh` → `ALL PASSED (63 programs + bootstrap)` including `PASS:
bootstrap fixed point (and the self-compiled program runs)`, rc 0. (Measured
under load — `uptime` 7–13 on a 4-core box shared with ~8 agents; these are
counts, not timings.)

**Residual (upstream, not fixed here).** `lib/ui_w_special.eigs`'s
`draw_piano` writes `bnote` in five `elif` arms and reads it under a
correlated guard; the module leaves the AOT envelope until one unconditional
`bnote is 0` lands upstream in EigenScript. The AOT is the only consumer that
has to know what the construct means before running it, which is why it is
the one that noticed.

## F-OURO-45 — nested functions: a closure belongs to the scope its `define` ran in, and a use whose meaning depends on run order is refused — FIXED + CONSTRAINT (#423, #424, #426, #430, #432, #443, #448)

**BUG, silent-wrong and crashes.** The lift (#86) gave each run of a nested
`define` an environment with its captures, but compiled code reached it through
one thread-local pointer, `aot_active_closure`: the closure defined last, or the
one being called through its value. Any other live closure read the wrong
captures or died on `undefined variable '__cap…'`:

```
define mk(k) as:
    define key(i) as:
        return i * k
    return key
up is mk of 1
down is mk of -1
print of (sort_by of [[2, 3, 1], up])     VM [1, 2, 3]   AOT [3, 2, 1], rc 0
```

The name leaked as well: a nested `max` replaced the builtin in every function
of the program.

**What a definition belongs to.** Measured on v0.49.0:

| construct in a function | its own scope? |
|---|---|
| `if`, `match`, `loop while`, `unobserved`, `try` | no: a `define` in it lasts until the call returns |
| `catch e` | yes, for `e` and for functions defined in it; a plain `is` in it writes the enclosing variable |
| comprehension | yes, for its variable, filter and element; the list it walks is evaluated outside |
| `for v` | when a closure in the body mentions any name but its own parameters; if `v` is not a parameter, also when a closure anywhere in the function mentions it, the function asks about it or its source file binds it at module level |
| `for v` in a nested function | the same if `v` is one of its parameters, otherwise always |

The compiler mirrors this (`nst_for_scope`). A source file also binds the names that
a loop or handler at its top level assigns in its own body, though they are gone
afterwards (`file_counts`, `t1314`). Each scope that has definitions
holds a list of their closures. A closure is a record of its captures, handed
to the C function as a hidden first argument, so nothing is looked up by name
and nothing is shared between calls or threads. The design is described where
it lives: "nested functions: scopes and private names" in `compile.eigs` and
"Nested functions" in `aot_rt.h`. Programs without closures are built without
that code (`AOT_CLOSURES`).

**What a parameter default sees.** A default runs inside the call it belongs
to. It sees the enclosing function's parameters and nested functions. It sees
another variable of that function only when the VM keeps the variable by name
instead of in a slot (`nst_no_slot`, `file_binds`):

- the body of some closure in the function mentions it, or the function asks
  about it;
- a loop, `catch`, comprehension, `import` or `define` in the function binds
  the name too;
- an arm of an `if` assigns it before a statement of the function's own body
  does;
- the function's source file binds the name at module level. In the main file a
  builtin's name counts as well.

Otherwise the name means what it means outside the function (`t938`, `t946`).

**Language findings.** Whether a function defined in a loop exists after it
depends on what that function's body happens to mention (EigenScript#3304), and
so does what a default sees (EigenScript#3306). Both are matched;
`t925_nested_vm_canary` fails when a pin changes either. In a loop over one of
the function's own parameters, a closure in the body makes the variable mean the
parameter (EigenScript#3311), and in a loop without a scope of its own over the
variable of the `catch` around it the name means the caught value
(EigenScript#3305). Only closures in the body see the loop's element. Compiled
code gives such a loop a variable of its own, which those closures use
(`check_loop_names`, `t990`). An assignment to a loop's variable from a loop or
`catch` inside that loop is lost at the end of the inner scope, when the inner
one has a scope (EigenScript#3317). Compiled code gives that scope a variable of
its own, set from the outer one on every pass (`inner_variables`, `t981`). The
outer one is that of the nearest loop over the name; a loop further out can use
it too (`scope_of_slot`, `t1377`), also if the name is a parameter's (`t1397`).
A refusal that rests on a VM bug lists the VM's output in `# VM:` lines, which the
refusal tier compares, so a pin that fixes the bug fails there.

**Refused, each with a program in `aot/test/refuse/`:**

| refused | program |
|---|---|
| two definitions of one name in one scope | `nested_defined_twice` |
| one name for a nested function and a variable | `nested_name_also_variable` |
| a use that can run before the definition, when the name means something else until then | `nested_use_before_definition`, `nested_conditional_hides_builtin`, `nested_define_shadows_toplevel`, `nested_module_early_use` |
| a use after the loop whose pass the definition belongs to | `loopdef_referenced_after_loop` |
| `when` of a nested function; the history or a predicate of a captured variable | `nested_when`, `nested_capture_history`, `nested_predicate_of_captured` |
| a captured name the enclosing function assigns afterwards: the capture is a copy | `capture_rebind`, `backward_*_rebind*`, `*_case_rebind`, `sibling_block_rebind`, `nested_function_before_local`, `nested_default_before_local` |
| assigning an enclosing name, or another nested function's | `nested_write_only`, `nested_assigns_function` |
| a `local` that may not have run before the name is used | `nested_conditional_local`, `nested_local_*`, `nested_match_before_local` |
| a captured name assigned without `local`, when the module may or may not have bound it by then | `nested_maybe_module_name`, `function_called_by_loaded_file` |
| a question about the variable of a loop that means a parameter or a caught value there (EigenScript#3311, #3305) | `loop_over_parameter_asked`, `loop_over_caught_asked` |
| in a nested function, a loop over the name that the `catch` around it binds, when that is a parameter of the nested function and a variable of the enclosing one | `nested_loop_over_caught` |
| assigning the variable of a loop in a loop or `catch` inside it that has a scope, when the program asks about its history or the function uses the observer | `inner_assignment_asked`, `inner_assignment_observed` |
| a `local` over a module variable that may not have run, when a nested function reads the name | `local_maybe_read_by_nested` |
| a lambda that captures a variable of its function (#324, #337) | `nested_module_lambda_capture`, `t436_lambda_function_capture`, `lambda_other_file_variable` |
| a nested function inside a nested function | `nested_two_levels` |
| `eval` text that names something of the function or lambda it is in, if the VM lets the text see it (EigenScript#3315): compiled code runs the text at module level. An `import` in the text names what it binds, and a text in the text finds the same names (`eval_inner_texts`). A function of the text that declares the name before it uses it has a variable of its own (`owned_first`, `t1320`) | `eval_own_name`, `eval_nested_name`, `eval_captured_name`, `eval_nested_local`, `eval_list_text`, `eval_function_loop_name`, `eval_lambda_parameter`, `eval_imports_own_name`, `eval_text_in_text`, `eval_text_in_text_function`, `eval_text_reads_first` |

**`nested_maybe_module_name` refuses some programs that used to be right.** In

```
if verbose > 0:
    x is 1
define f(v) as:
    x is v                 # the module's `x`, or a variable of this call?
    define g(d) as:
        return x + d
    return g
h is f of 5
x is 100
print of (h of 0)          VM 5 without `verbose`, 100 with it
```

the old compiler always printed 5. Binding `x` before the `if`, or using
another name in `f`, compiles.

**Lambdas are closures of the same kind** when they capture something or use a
nested function (`lift_lambdas`, `aot_lambda`). They can capture the variable of
a module-level loop or of a `catch` and the parameters of the lambda around them
(`t964`). Each closure used to be an interpreted function over an environment
with a one-element list per variable, and that list belonged to the thread that
made it, so a lambda made in a loop could not run on another one (#442). Such a
list, the cell, is now needed only for a variable that its loop pass or handler
assigns. A lambda on another thread runs while the pass goes on, so in a program that
can start threads a lambda looks at the cell at every read (`aot_cell_now`, `t1366`).
It read it once, on entry. What a read finds stays until its statement ends, or its pass
of a comprehension (`G_LIVE_CELLS`, `t1378`), because it can be the argument of a call
that is still running (`t1373`, `t1376`). An error on the way releases it too (`l28`).
Making a lambda that captures the cell looks into it as well, under the lock (`l29`).

**A loop variable that observer questions read** gets an environment of its own
when the loop has a scope (`emit_observed_loop`), emptied for each pass like the
VM's, so what was observed in one pass doesn't count in the next. In a loop
without a scope the variable shares the place, and the observations, of a
parameter or an earlier variable of that name, and only the value comes back
after the loop. `when is` counts from 1 in each pass, except in a loop over a
parameter, whose count goes on (#362). An element is recorded under the line of
the `for`. Before the loop and after it `when is` raises like the other questions.
The place holds the element during the pass, because the entropy that a question
computes is that of the value there. `t969`, `t970`, `t1353`, `t1385` and `t1389`
cover this.

An error that leaves a loop and is caught in the same function also puts the old
value back (`t977`–`t979`, `t989`, `t991`). The VM leaves the loop's value only
when the loop has no scope of its own and the name already has a slot: it is a
parameter, or the variable of a loop around this one that has no scope either. A
caught value always comes back. The owner record of the loop does it
(`AotForOwned`, `AotEnvSaved`), because no code of the loop runs on that way out.
Where the function keeps the variable as a C number, the loop gets a slot of its
own. What the observer knows about a loop's variable is in F-OURO-48.

**Known differences.** A nested function that captures a `local` whose statement
never ran raises `undefined variable`, also where the VM would go on to find a
builtin of that name.

A weak reference to a nested function, or to something it captured, can answer
null once the enclosing call has returned, where the VM still finds the value.
The VM keeps a finished call's variables to reuse their storage; compiled code
frees them.

**A default is an assignment** on the line of its `define`: it is in the name's
history, `when` counts it, and an error in it names that line (#448), also in
functions that ask observer questions. Its value belongs to the call
(`aot_default`); it used to leak (#443). A default can ask about a parameter too.
Nothing has observed one at that point, so the answer is fixed
(`default_observed`, `t1158`).

**A `define` is in the name's history too.** `prev of x` and `what is x at N`
read one history per name for the whole program, and the VM adds a function to
it when its `define` runs (`record_definition`, `t937`). `when is f` counts the
bindings of the name: a top-level function has one (#440, `t994`).

**Lifetime (#426, #430, #432).** A compiled function returns a counted
reference; a builtin may return one of its arguments. The two were told apart by
comparing the result with every element of the argument list, so `len of xs`
took time proportional to `xs` (#430) and a callback that returned its argument
leaked it (#432). Now the callback settles that itself (`aot_settle_owned`) and
the comparison stops at the runtime's own `VM_BORROW_SCAN_CAP`. A closure and
its scope can hold each other; `aot_scope_end` and `aot_define` drop the
closures nothing else uses, and the cycle collector handles the rest. A chain of
closures, each holding the one before, goes to the collector as well: freeing it
directly would recurse once per link (`t936`). In the VM every nested definition
is in a cycle with the scope that names it, so nothing else can free it.
Compiled closures get such a cycle where the one before can be in a captured
list or dict, and at every 500th link of functions captured directly
(`aot_rec_link`). A first version only left the chain with the collector as a
candidate. A collection that found it in use ended that, and dropping it later
crashed.

**Threads.** The runtime can hand a dropped reference to the collector by
setting `gc_buffered` without lowering the count, so `aot_held` subtracts the
two, and it has to read the flag first. In the other order it could free a
closure that another thread was running. ThreadSanitizer does not see that; a
timer that interrupted every thread each 100 µs made 2 of 25 runs crash, and
none after the fix.

A module variable is found and counted in one hold of the runtime's lock
(`aot_get_shared`), because a rebind drops the old value inside that lock
(EigenScript#607, #1171). Compiled code found it first and counted it afterwards,
so a thread that called a function, or read a string, while another thread
rebound the name could use freed memory (`t949`). While threads run, a value
that is only borrowed is kept until its statement ends, and the per-site name
caches, which all threads share, are left alone.

A list, dict, buffer or text builder belongs to the thread that made it. The VM
raises when another thread reads it from a shared variable, also after the owner
has ended, and hands out a view of a handle or a module. Captured variables
(`aot_cap_check`, `t957`) and module variables (`aot_reader`, `t966`) do the same
(#478), also when it is read as `m.x` of an imported module (`aot_module_slot`,
`t984`), and so do questions about a variable, whose answer depends on the value it
has now (`AOT_ASKED`, `t1321`). A module-level `buffer` is the exception: it is a C variable, and a read
of it is not checked (#490). The check is compiled only into programs that can
start a thread (`AOT_SPAWNS`): those that mention `spawn`, use `eval` or load a
file while they run. It looks only after `spawn` has been called (`aot_spawn`,
`t983`, `t985`). The VM makes a new view for every read of a captured
handle and compiled code one per call, so a field that the call adds to the view
stays visible until the call returns.

An error that ends a worker is raised again by `thread_join`, with the line and
the frames of the join unless something in the worker had caught errors
(`t967`).

**Files loaded while the program runs** by a function (`nested_load_binds`)
are interpreted against the environment of the module that the function belongs
to. In the main program's, compiled code keeps copies of the
buffers and matrices that such a file names (F-OURO-37); a name that only a
function of the file binds for itself is none of the program's. For an imported
module it is the module's own environment, which both sides use (`t993`). Its
private names (`_name`) are there too if such a file or a text names them
(`names_used_by`, `t1262`); the others are C variables.

**Fixtures.** Parity `t905`–`t925`, `t932`–`t958`, `t964`–`t970`,
`t977`–`t991`, `t993`–`t995` and `t1366`; leaks `l9`–`l15`, `l18` and `l19`; memory
`t943`; the cost of a call with a big list, `t924_list_argument_cost`. The
compiler before this fix fails all of `t905`–`t925` but `t918`.

**Planted faults.** Runtime faults against `l9` (allowance 4): record kept
twice 250,001 allocations; lambda's record kept 13,204; replaced definition kept
66,185; dropped record still counted 101,036; ended scope still counted 17,610;
enclosing scope still counted 8,804; boxed capture not dropped 2,204; record of
a running call not dropped 250. Scope never closed, or the unused test always
true: abort. The unused test always false, or a scope that ends without taking
its closures apart: `l9` stays at 4, and `t943` reports 85 MB. Against `l10`
(allowance 1): result not settled 22,005; comparison without the cap 4,401. The
old compiler leaked 39,605 in the first version of `l10`; in the present one it
overflows the stack.

## F-OURO-46 — a variable named like a top-level function: the function gets a private name and every use is given to one of the two — FIXED + CONSTRAINT (#441, #434)

**BUG, silent-wrong and build failures.** The compiler keys functions by name,
program-wide, so a `local`, `for` or `catch` variable of that name was mixed up
with the function: calling the variable failed in gcc, and
`local total is total of xs` gave a C variable that hid the function it called.

```
define total(xs) as:
    return sum of xs
define g(xs) as:
    local total is total of xs
    return total / (len of xs)
print of (g of [[1, 2, 3]])                VM 2   AOT: gcc error
```

**What the name means, measured on v0.49.0.** A `local` hides the function from
the moment its statement has run until the call returns. A `for` or `catch`
variable hides it only inside that body. In any other place, also earlier in the
same function, the name still means the function.

`set_functions_aside` applies that before any other analysis: such a function is
called `@fn<N>_<name>` inside the compiler and exactly the uses that mean it are
renamed. Where a `local` may not have run yet, the variable starts out as the
function. That is no assignment: the history doesn't have it, and the observer doesn't
see it (`G_START_COPY`, `t1360`). Messages, `who is` and the function's printed form
keep the source name.

**Refused, each with a program in `aot/test/refuse/`:** a plain write that can
run before the `local`, since that one rebinds the function
(`function_name_written_before_local`); any question that such a function itself asks
about a variable that may start out as the program's function
(`function_name_history`); destructuring onto a function's or a builtin's name, which had
no effect (#434, `function_name_destructured`, `builtin_name_destructured`), like the
plain assignment of #162 (`function_name_in_nested_reader`).

**`observe of x` and `trajectory of x` are never calls** when `x` is a bare name,
whatever the program defines as `observe`: the VM compiles them to an opcode. The
renaming passes leave them alone (`observer_question`). An imported module's own
`observe` was called instead, silently.

**Destructuring is an assignment.** Several of the compiler's lists of assigned
names left out `[a, b] is …`. In a function it did not reach a module number,
raised for a value of another type, and an argument read from the variable could
be freed by the call that got it; a loop over the name afterwards lost the value
(`t962`). In an observed program it left a module-level loop (`t963`).

**Fixtures.** Parity `t928`–`t930`, `t962`, `t963`, `t972` and `t1360`, and the refusals
named above. The compiler before this fix does not build `t928` to `t930`, stops
in `t962`, and gives a wrong answer in `t963`.

## F-OURO-47 — a `catch` variable was one variable per name for the whole program — FIXED + CONSTRAINT (#433)

**BUG, silent-wrong and build failures.** A handler stored what it caught in the
module's environment (or the call's, when there was one) under the bare name:

```
e is "module"
define f(n) as:
    try:
        throw of n
    catch e:
        return e
f of 1
print of e                       VM module   AOT 1
```

**What the VM does, measured on v0.49.0.** A handler runs in an environment of
its own, new for each run, where the name is bound. The binding is in the name's
history under the line of the `catch` (EigenScript#1381), `when` counts it, and
the observer does not see it. Any other name assigned in a handler belongs to
the scope around it.

`emit_handler` gives the variable a C slot for one run, which leaving the handler
in any way releases. An observed one gets an environment, and so does every one
whose body can run text (`runs_text`): the text runs in that environment, so it
sees the value, can assign it, and can declare names there, also from a function
or lambda made there (`AotHandler`, `t973`, `t992`). Compiled code in such a
handler looks every name of the module up there first (`aot_text_env`), because
the text may have declared one. Closures capture the
variable like any local; one that the handler assigns and a lambda reads is in a
cell (F-OURO-45). The census of
assignments leaves the variable out (`without_caught`), so nothing known about
an outer variable of that name is applied to it.

**Refused** (`refuse/eval_function_loop_name`): `eval` text that names the variable
of a loop if one of the function's parameters has that name (`define f(v) as: for v in
...`) and no function in the loop's body uses a name besides its own parameters. There
the loop uses the parameter itself. In a loop with a scope of its own the text finds the
variable (F-OURO-51); in other loops it doesn't, in the VM either.

**Language finding.** In a top-level function, `for e in …` inside `catch e` reads
the caught value on every pass, unless something gives the loop a scope of its
own (EigenScript#3305). At module level and in nested functions it reads the loop
variable. Compiled code does the same (`t990`). In such a handler the name of a
parameter no longer means the parameter, so a loop over it has a scope of its own under
the same conditions as one over another name (`mark_caught_loops`, `t1351`,
`refuse/define_in_loop_over_caught_name`).

**Fixtures.** Parity `t959`–`t961`, `t973`–`t976`, `t992`, `t996`, `t1092` and `t1351`, self-hosted `catch_line`,
leaks `l16`–`l18`, and the refusals named above. The compiler before this fix builds none of `t959` and
`t960`, stops in `t961`, and passes `t1092`: a `return` at the end of the program has to leave the
handlers and loops around it as well.

## F-OURO-48 — a question about any variable changed where every function keeps its variables — FIXED + CONSTRAINT (#454, #455, #486, #487, #495, #496, #438)

**BUG, silent-wrong.** One question word anywhere in a program (`prev of`, `what
is … at`, and so on) moved the variables of all functions into the module's
environment, with one place per name. A recursive call, or any function with a
variable of the same name, overwrote the caller's:

```
define fib(n) as:
    if n < 2:
        return n
    local a is fib of (n - 1)
    local b is fib of (n - 2)
    return a + b
print of (fib of 10)
y is 1
print of (prev of y)                       VM 55   AOT 5
```

Functions that observe had the same design. There the compiler refused calls
between two of them, and `spawn` (F-OURO-41, Arm B), because it could not keep
the calls apart.

**What decides now.**

- *`import` and a module's `define` bind a name without the observer.* A bare
  predicate afterwards still asks about the variable that was assigned before
  (`binds_quietly`, `t1206`).
- *A question word only adds records.* A variable stays where it would be without
  the question, and an assignment to it is recorded where the VM records it: a
  variable the VM keeps by name always, one in a slot only if its own function
  asks about that name (`traced_name`; `vm_trace_local_slot`,
  `stamp_local_traced`).
- *What the observer knows belongs to the call.* A function that observes gets an
  environment per call for the variables that questions name (`aot_call_env`,
  registered like loops and scopes, so an error releases it too). Calls can nest,
  recurse and run on threads.
- *A bare predicate asks about the last observed variable, whoever assigned it*
  (#455). `find_last_askers` finds the functions from which one can be asked;
  those observe. A predicate can't ask about an assignment in any other function
  later, because its variable is gone when the call returns. The VM then answers
  false, so all it has to do is forget the last one (`aot_last_gone`). A function that
  observes for another reason does so too when it assigns a parameter that is an integer
  in C, which the observer doesn't see (`keeps_last`, `t1361`). A function that a text
  or a file makes can ask as well, about a variable of the compiled function that calls
  it. So if such code asks a bare predicate, each function counts that calls something
  the compiler doesn't know (`makes_askers`, `t1365`). It can also be called by the name
  of a builtin (`G_REBOUND`, `t1375`), or call a function of the program that asks one
  (`t1374`).
- *A loop or `catch` that assigns the variable of a loop around it* has a variable of its
  own (EigenScript#3317). It starts with the outer value, which is no assignment, and is
  gone when its scope ends (`emit_inner_variable`, `t1372`). A bare predicate asked about
  the start value, and about the variable after the end.
- *Questions about the past do reach it.* The history keeps the observer's
  numbers with the entry of the assignment. If the program asks for `where`,
  `why` or `how is d` at a line or an occurrence, every function whose assignments
  to a `d` make entries observes it (`own_past_asked`), and the numbers go to the
  entry that this assignment made, not to the newest of the name (`aot_record_slot`).
  An assignment to a parameter makes one only if the function itself asks about that
  name, one to an ordinary variable of a function if the VM keeps that by name
  (`t1391`). Observing it for nothing costs time that grows with the value
  (`cost/past_of_another`).
- *A parameter isn't the module's variable of that name*, whatever it holds. A
  dictionary, a buffer or a matrix that the function only reads or writes into isn't in
  the environment of the call. So questions about it looked further out and answered for
  the module's variable; they get the VM's answer for a value that nothing has observed
  (`only_passed`, `t1386`). If the function assigns the parameter, that didn't count as
  an assignment of its own. The history lost the observer's numbers for it, and `when is`
  of the module's variable counted it (`own_past_asked`, `trace_fn`, `t1387`).
- *A value that isn't a number and that only an `unobserved:` block assigns* has an empty
  place with the observer. `trajectory of` it gives its entropy and 0 for `since`. An
  environment that is used again also has empty places, and for those it gives nothing;
  a mark tells the two apart (`aot_mark_sample`, `t1390`).
- *A loop stops after 100 quiet passes only if its condition asks a bare
  predicate* (`eigen_asks_last`, also in the self-hosted compiler), not for
  `converged of x` (#486). The count belongs to the call (`_quiet`). An ordinary
  call starts with none; one through `dispatch`, or made by a builtin that runs
  code (`sort_by`, `eval`, `load_file`), goes on with the caller's (#496,
  `aot_quiet_begin`, `AOT_MAY_GO_ON`).
- *`__loop_iterations__` and `__loop_exit__` belong to the scope the loop runs in*
  and start at 0 for each loop (#495, `G_LOOP_HOMES`). Where a text can run they are
  in the environment that the text starts in, so it finds them, and so does a function
  that a text has left behind (`t1346`, `t1348`, `t1352`, `t1355`). Any text that is put
  together at run time could name them, also inside of its own loops (`t1358`), and a
  file that is loaded while the program runs can too (`t1357`), so in such a program every
  loop stores them that runs where one can look. What a loop leaves in a `catch`, or in a
  `for` that has a scope of its own, isn't stored if no text runs there: nothing can find
  it, and in the scope around that would be the wrong place (`t1354`). A `for` without a
  scope of its own leaves it to the function, where a later text finds it. The history of
  `__loop_exit__` has an entry for every loop whose condition became false, whatever scope
  that ran in (`aot_note_loop_end`, `t1356`). It is filed under the line that the condition
  leaves: if that stands on several lines, the one of the part that decided
  (`G_LEAVES_LINE`, `t1363`; for a part without an operator see F-OURO-52).
- *A loop variable has observations of its own* (#487). They go on from pass to
  pass, and when the same loop runs again in the call; where the VM gives the
  body a scope, as at module level always, every pass starts with none
  (`emit_observed_loop`).
- *A function keeps the scope it was made in.* After a call or a pass that made
  a closure, a bare predicate can still ask about a variable there, because the
  environment lives on (`aot_closure_in`, `aot_env_hold`, `held_env`). A nested
  function that is used as a value does the same (`t1404`). It holds
  the scopes around that one as well, also those of loops over the same name
  (`t1392`) and that of a comprehension with its variable (`aot_env_item`, `t1405`).
  What `eval` text assigns in a call is in an environment of its own here.
  For the VM the two are one scope, so a closure that keeps one of them keeps the
  other, whether compiled code or the text made it (`aot_text_call_keep`, `t1393`).
  A closure in a parameter's default holds the call's environment too, although it is
  made before the call has one (`t1394`). Parameters are C variables, but the
  environment also holds the lists, dicts and functions in them: the closure can be in
  one of these, and in the VM that is a cycle (`aot_env_param`, `t1395`, `t1406`, for
  closures that a text makes `t1402`). The caller can let go of an argument while the
  call still runs, so such a call holds its arguments itself; without that the
  environment took a freed value, and a number in another list changed
  (`aot_param_ref`, `t1409`). So a function that makes a closure has an environment even
  if it assigns nothing (`t1403`). `[a, b] is list` reads the elements without a second
  reference to the list: that would leave the list, and a closure in it, to the collector
  (`G_TAKEN_APART`, `t1401`).
- *A variable that only a module-level `unobserved:` block of the main file
  uses*, and the block makes no call, is a slot in the VM. It has no history, no
  other file sees it, and it is null once, when the program starts: a loop around
  the block finds the value of the pass before (`hide_quiet_variables`).

**Refused, each with a program in `aot/test/refuse/`:** a nested function that
reads the names of a loop which runs in the scope around it, unless that scope runs a
text (`loop_exit_in_nested_function`), and a lambda in a parameter's default that reads
those of the function's own loop (`loop_exit_in_default`); other lambdas may read them.
A lambda
that asks about the past of a variable it captures (`lambda_asks_history`), and
observing the variable of a comprehension (`listcomp_observes_binder`).
`task_spawn` stays refused (F-OURO-41, Arm A).

**Still different.** If the code itself isn't known, a function that it makes gets
`false` for a bare predicate about a variable of the compiled function that calls it,
as before. To observe for this case would make every call of such a function in a
program with unknown code up to twice as expensive, and a loop over numbers in it ten
times.

One shape of a closure still keeps too little, so that the answer is `false` earlier
than in the VM: one that is made while a nested function or another lambda runs, such as
the inner one of `(a) => (b) => b`. It holds the scope of that call, but not the one that
the function around it was made in.

The VM frees such a scope when its collector next runs, which depends on everything
else the program made. Compiled code runs the same collector, but not at the same
moment (#487). Two answers of the VM depend on how it reuses memory, and compiled code
gives the one that doesn't: the first call that makes and runs a lambda leaves its
variables behind, later ones don't (EigenScript#3320); and a module-level loop over a
name that was bound before keeps the observations from pass to pass, if the question
isn't in its body (EigenScript#3321).

`since` and `entropy` in the trajectory of a variable that nothing has observed: in the
VM they depend on whether another variable of the call was observed before, or one of an
earlier call whose memory is used again (EigenScript#3319). Compiled code gives the same
if the program asks about that other variable too. If not, it isn't observed here, and
the answers are null and 0. All other fields agree.

**Cost,** in instructions of a small program that does little else: calls of a
function that observes one local take 20% more, for the environment. A program
that only has a question word somewhere takes 30% fewer, because its variables
stay in C. With a bare predicate anywhere, a function that makes closures
observes the variables that it assigns, and each closure holds the environment of its
call. A million such calls take 0.9 s, against 1.4 s on the VM and 0.14 s when nothing
asks, and each closure that the program keeps takes 1.2 KB more: with 100,000 of them it
needs 276 MB, against 152 MB when nothing asks and 130 MB on the VM. If the lambda is a parameter's default, or the function can also run `eval` text, a
call takes up to twice as long as on the VM. If a text or a file that the compiler can
read asks one, every function observes that calls something the compiler doesn't know.

**Fixtures.** Parity `t997`–`t1004`, `t1027`, `t1036`–`t1046`, `t1056`,
`t1089`–`t1091`, `t1206`, `t1312`, `t1346`, `t1348`, `t1352`, `t1354`–`t1358`,
`t1361`, `t1363`, `t1365`, `t1372`, `t1374`, `t1375`, `t1386`–`t1388`, `t1390`–`t1395`, `t1401`–`t1406` and `t1409`; `t1054` and `leak/l21_loop_names_error` for memory; `test/programs/loop_counting`.
The compiler before this fix gives wrong answers in `t999`, `t1003` and `t1004`, crashes
in the last, and refuses the others up to there.

## F-OURO-49 — one variable per name for all files, and `local` over a name that exists outside — FIXED + CONSTRAINT (#453, #446)

**BUG, silent-wrong.** The files of a program are compiled as one, and the
compiler knew one set of module variables for all of them. In the VM an
assignment in a function reaches a module variable only if the function's *own
file* binds the name at module level. Otherwise it makes a variable of the
function, as `local` does (`emit_assign_for_tos`, `in_module`):

```
total is 100                       # lib.eigs
load_file of "lib.eigs"            define sum_to(n) as:
print of (sum_to of 5)                 total is 0
print of total                         for i in range of n:
                                           total is total + i
VM 10 100   AOT 10 10                  return total
```

193 programs of the consumer repositories have 1,643 functions' variables like
that.

**What decides now.** `keep_files_apart` runs before any analysis and gives the
function's variable a private name (`@own<N>_<name>`) wherever that is certain:

- *Only another file binds the name* (`own_variable`). A variable that the VM
  keeps in a slot has the new name after its first assignment in the text, also
  where that one may not have run; closures can't see a slot and keep the outer
  meaning. One that it keeps by name gets it when an assignment certainly runs
  before every use.
- *The function says `local`, over a name of its own file or a builtin*
  (`own_local`): from the `local` on, when it certainly runs before every later
  use. So a nested function can read it, a loop or `catch` can use the name, and
  it can be a buffer or have another type than the module's. That replaces the
  separate handling of numbers (F-OURO-33) and most uses of the run-time lookup
  (F-OURO-35).
- *Otherwise the name is looked up at run time* (F-OURO-35), and the module's
  variable is kept where that can find it (`look_up`, `any_type`). In an imported
  module the function's variable goes by the name of the outside one for that. A
  pattern that assigns such a name becomes plain assignments (`split_pattern`).

The history files a variable under its name in the source (`history_key`), so
`prev of x` finds the assignments of every file.

The names in a list of parameters or targets are no code, although one that starts with
`call`, `dict` or `interrogate` looks like a piece of the syntax tree. The compiler walked
into such a list and stopped with an internal error (`walk_parts`, `t1343`).

**Refused, each with a program in `aot/test/refuse/`:** a name that has to be
looked up while the function runs, when a nested function or lambda reads it
(`local_maybe_read_by_nested`, `other_file_name_in_pattern`) or the function asks
about it (`local_maybe_asked`, `other_file_name_asked`).

**Fixtures.** Parity `t1005`–`t1007`, `t1014`, `t1015`, `t1047`, `t1053`,
`t1069`, `t1070` and `t1343`. The compiler before this fix refuses the first three; with the
refused parts left out it prints 10 for the module's 100 above.

## F-OURO-50 — a variable before its assignment has run — FIXED + CONSTRAINT (#503, #498, #436, #500, #257)

**BUG, silent-wrong.** In the VM a variable that a function keeps in a slot
exists from its first assignment in the text on, and is null until one runs. A
read further up means the name outside, on every pass of a loop:

```
last is 9
define f(xs) as:                   # another file binds `last`
    for x in xs:
        last is x
    return last
print of (f of [])                 VM null   AOT 9, or "undefined variable"
```

A program's own order got the same kind of answer from C. Its numbers are C
variables and exist from the start, so an early use read 0, or one type had been
fixed from the first assignment in the text. The compiler refused what it could
not order (a function called before the module assigned its variable, a loop
variable read after its loop, F-OURO-44), and those guards refused programs whose
order was fine.

**What decides now.**

- *A slot variable starts as null* unless an assignment certainly runs before
  every use (`start_as_null`). That store is not an assignment: nothing records,
  counts or observes it. A function that asks about the variable with a question
  word gets "undefined variable" instead, as in the VM (EigenScript#3312).
- *A name above its first assignment is the one outside* (`read_above`).
- *A write by name makes a variable of the call when none exists yet*
  (`store_where_bound`, `G_RUNS_EARLY`), as when a function runs before the
  module has assigned the variable.
- *The same where the module binds the name in a block that may not have run*
  (`g_cond_env`; a number has a second C variable for the call's own,
  `g_cur_shadowbit`). A buffer had one C variable for both, so what the function
  made stayed behind as the module's, for the next call and for the module itself
  (`G_OWN_OR_OUTSIDE`, `t1307`), and so did a number that the program observes
  (`t1308`). `when is x` counts each of the two (`t1306`). A plain assignment above
  the function's own `local x` is to the module's variable only if that is bound by
  then. Unless a statement certainly binds it before anything can call the function
  (`G_SURELY_BOUND`), the name is looked up (`t1310`), or refused if the function
  asks about it (`refuse/plain_then_local_counted`). What a loop, a handler or a
  nested function above the `local` assigns is another variable (`t1326`).
- *An early use at module level is checked when it runs* (`G_USED_EARLY`): it
  raises, or reads the variable that is there. Loop variables are gone after
  their loop, so no guard is needed for them.
- *A module variable has one C type or none* (`infer_buffers`, `infer_tensors`,
  `only_module_uses`): one that a function writes, or that also holds something
  else, is an ordinary value everywhere. Before, each function could decide for
  itself. What a function assigns to it doesn't make it a number there either
  (`written_outside`, `t1071`), and what it holds says nothing about a loop's
  variable of the same name (`loop_copies`, `t1072`): `v is 0.5`, then
  `for v in [1, 2]: q is v` made `q` a C double and printed 1.0.
- *In an imported module* a name that only functions assign belongs to the
  function that assigns it; the others look outside the module. One name is one
  variable per function there too: a loop, a handler and an assignment used to
  give it different ones when another function assigned it as well. A name that
  the module binds only in a pattern inside a block may never get a value, so
  functions look it up when they run (`G_MAYBE_BOUND`, `t1095`). Until the module
  has assigned a variable with a builtin's name, an assignment in a function
  makes one of the call (`aot_home_sh`, `t1096`): the VM never lets a module
  replace a builtin. And `mod.max is min` from outside gives the module a `max`
  that its functions call from then on (`module_census_binders`, `t1097`).
- *A parameter's default runs before the body*, so a name in it means the one
  outside, whatever the body does with that name. Like the body, it can run
  before the module has assigned that one (`t1074`: 0.0, or a crash for the
  element of a buffer). Defaults run one after the other: a parameter that has
  no value yet reads as null, also in its own default, and each value is filed
  under the line of its default (`t1087`), which is the line of the outermost
  operator, `of`, field or bracket (`t1103`). The VM has one exception, copied
  here (EigenScript#3322, `t1115_default_line_gap`): the second of two defaults
  on one line has no line of its own when the caller gives the first one. Until
  its first call, jump or loop it belongs to the line of the call (`t1129`). One
  that goes on over several lines keeps the caller's line until a part on another
  line begins (`_p_spans`, `t1146`). A question to the observer is no call (`t1161`).
  This is about the line of an error. In the list of calls the function waits on the
  line of the default while that calls something (`aot_waits_at`, `t1371`).
- *A function has its name once its `define` has run* (#439, `defined_check`).
  A use before that raises "undefined variable", as in the VM, and so does a
  question like `report of f` (`t1125`). It counts when the use runs, not where it
  stands: a function further up can use the name later (`t1123`), or have a
  variable of that name in one of its branches (`t1124`). Such a variable starts
  out as what the name means outside; as long as that is nothing, it stays unset
  (`bound_by_now`, `t1280`). If the name is also a
  builtin's, it means the builtin until then (`look_up_above`, `t1126`), and if
  interpreted code can define it, it means that until then (`t1260`, `t1261`). A
  function that assigns it there is refused, because after the `define` that would
  replace the function (`refuse/function_writes_later_function`). A nested function
  of that name keeps it to itself (`t1263`).
- *A builtin's name means the builtin* until the program's own variable is there
  (`t1291`; #473, #485),
  so a module variable of that name that can be read earlier stays in the
  environment (`read_by_early_function`), where the builtin is found. In a
  function, a loop's variable of that name is known in the loop only
  (`own_loop_names`), and the `local` of a nested function from its assignment on
  (`own_nested_names`), unless the function around it has the name there too.
- *A nested function's `local` that may not have run* is looked up where the name
  means the module's variable until then. If the function around it assigns that
  variable without `local`, it doesn't have one of its own (`names_bound` gives such a
  name 2); taking it for one made the nested `local` write the module's variable,
  without an error (`t1328`). Where that function does have the name, the `local`
  starts out with its value. That is no assignment of the program, so it isn't in the
  history of the name (`t1336`). Only a question in the nested function itself would
  show it, so that is refused (`refuse/nested_local_asked`).
- *A `for` holds what it walks*, so the loop's body can give the variable a new
  value, and `return` out of the loop releases it. Its variable is its own when
  the function uses the name for a buffer, a matrix or a dictionary as well
  (`t1075`, `t1292`, #472), or when the name is a builtin's and the loop walks numbers
  (`t1100`). Two loops over one name share it if neither has a scope of its own,
  which shows when an error leaves the inner one (`t1086`).
- *A loop that runs with vectors looks at its operands first*: the compact forms
  of a loop over buffers skipped the checks, so one that read a buffer or number
  before it had a value took 0, or stopped the program. Now the ordinary loop
  does it then, which raises (`t1084`, `t1150`; F-OURO-55 has the whole design).

**Refused, each with a program in `aot/test/refuse/`:** a function that can run
before the module's assignment and assigns the name, when it asks about the name with a
question word (`what is x`, `when is x`, `prev of x` and so on; `early_function_asks`),
loops over the name and asks anything (`early_function_loop_name`) or a nested function
reads it
(`early_function_nested_reads`); a lambda in a
parameter's default that reads a variable of the body
(`default_lambda_reads_body`, `default_lambda_reads_nested_body`, #337); a
nested function whose own `local` may not have run when it reads a name of the
function around it (`module_nested_local_late`); a function with more than 512
variables when the program asks about the past of a later one, which the VM keeps
by name (`too_many_variables_asked`). Code that isn't known when the program is built
can get a wrong answer about such a variable.

**Fixtures.** Parity `t1011`–`t1020`, `t1028`, `t1048`–`t1053`, `t1055`,
`t1057`–`t1060`, `t1062`–`t1064`, `t1067`, `t1068`, `t1071`–`t1078`,
`t1084`–`t1088`, `t1093`–`t1100`, `t1103`, `t1106`, `t1107`, `t1115`,
`t1123`–`t1126`, `t1129`, `t1146`, `t1150`, `t1158`, `t1161`, `t1177`, `t1201`,
`t1280`, `t1291`–`t1293`, `t1306`–`t1308`, `t1310`, `t1313` and `t1328` (#427, #493,
#505);
`leak/l20_for_left_early`,
`leak/l22_unset_and_looked_up` and `leak/l23_buffer_locals` (#452);
`gen_several_files` in `aot/fuzzdiff.py`. The programs of twenty refusal fixtures
are in `t1048`–`t1053`. Up to `t1078`, the compiler before this fix crashes in
`t1016` and `t1074`, hands gcc code that doesn't compile in `t1017` and `t1063`,
passes `t1077`, and refuses or gets wrong the others.

## F-OURO-51 — code that the interpreter runs didn't share the compiled code's variables and history — FIXED + CONSTRAINT (#502, #471, #458, #437, #507, #270)

**BUG, silent-wrong.** `eval` text, and a file loaded while the program runs, go
through the interpreter. It found a module variable only if that variable
happened to be in the environment, and it had a history of its own:

```
x is 1
x is 2
print of (eval of "prev of x")     VM 1   AOT null
eval of "x is 5"
print of (prev of x)               VM 2   AOT 1
```

**What decides now.**

- *Literal text and literal paths are parsed at build time* (`interpreted_code`).
  The names in them, and the questions they ask, count as the program's own: the
  variable is kept in the environment, observed if the text observes, recorded if
  the text asks. Text that is put together while the program runs can do all of
  that with any name, so then every module variable is.
- *One history.* Compiled stores go into the runtime's own history
  (`AOT_RECORD`), under the same key, and only for names that something asks
  about, from the moment it does. So values are no longer kept for a name that is
  only counted (`when is x`). The runtime's key is the copy of the name that
  belongs to the thread which compiled the code: the program's on the first
  thread, and for text the thread that runs it. So on a worker compiled code and
  text each have a history of their own, in the VM too (`aot_know_history_names`).
- *A file's questions count from when it is loaded* (`questions_by_file`): the VM
  compiles them then, and doesn't know what was assigned before. That is an open
  question for the language (EigenScript#3318), and `t1061` shows it if a pin
  changes the answer.
- *A count belongs to the variable, a history to the name* (#458): two variables
  called `x` share the past of `x`, but each has its own number of assignments.
  A builtin's own binding counts as the first one of the program's variable with
  that name (`t1065`).
- *A question in a function of an imported module* asks where a read of the name
  would look: the function's own `local` once there is one, else the module's
  variable (`t1066`). An assignment to it from outside (`mod.x is v`) counts, but
  is not in the history (`t1117`).
- *What a module does counts for the whole program*, whatever its names are called
  inside the compiler (`mentions_builtin`): threads, `eval`, `load_file`,
  `state_at`. With a module used as a value (`kept is [mod]`) they went unnoticed
  (`t1111`–`t1114`).
- *`state_at` sees every name* (#437), so a program that mentions it records all.
- *A loaded file that assigns the program's variables* assigns the ones that
  compiled code uses.
- *What text makes in a function belongs to that call* (#507): the function finds
  it from then on, a closure made there keeps it, and no other call sees it
  (`aot_text_begin`, `text_env_of`). It used to end up in the program's or the
  imported module's environment. An assignment in text to a caught variable counts
  for `when is e` (`t1140`).
- *A nested function that assigns such a name* changes the text's variable
  (`look_up` in `lift_nested_fn`, `t1144`, `t1145`), also if it asks about the name
  (`t1151`, `t1152`). A function with a loop over the name finds it again after the
  loop (`loop_names_outside`, `t1153`). It doesn't matter whether the text assigns
  the name, imports it or loads a file that does (`note_code_names`, `t1154`,
  `t1155`). A file that the compiler doesn't know can bind any name, also if a
  function loads it (`runs_anything`, `t1304`). Finding the variable means looking
  through environments, so a call remembers where it was (`g_found_at`).
- *A variable that a branch or pattern of a function may not have assigned* means
  the one outside until then, also if only a text or a loaded file has made that.
  Such a function looks it up (`look_up_made`, `t1316`), also to answer a question about
  it (`t1407`), after a loop that assigns its own variable of that name (`t1410`), and if
  the program also uses the function's name for a loop or `catch` (`t1408`). It stopped with
  "undefined variable", and still does if the function runs a text itself or has a nested
  function that reads the variable (#484). Assigned
  directly in the body of a loop, a `try` or a `case`, the variable reads as null until
  then, in the VM too, unless the program's source binds the name outside.
- *A comprehension has a scope of its own for a text*, as `catch` has
  (`emit_text_loop`, `open_text_scope`), and so has a `for` whose body has one in the
  VM (`nst_for_scope`): at the top level always, in a function under the conditions in
  the table of F-OURO-45. The text finds the variable there, and what it declares,
  defines or imports is gone afterwards (`t1332`, `t1333`, `t1340`, `t1345`). Such
  text was refused, or got the program's variable of that name. In the VM all passes
  of a loop share one environment, which is emptied before each, unless the loop's
  body contains a `define` or lambda itself (one in the pattern of a `match` doesn't
  count, `t1347`); then every pass gets a new one. A function that a text makes in the
  body keeps this environment, so that decides what it finds later (`t1334`,
  EigenScript#3329). The passes of a comprehension share one that isn't emptied.
  Compiled code does the same, with one exception: a loop at the top level whose body
  gives new values only to variables that exist already, and that runs its text
  through a value (`run is eval`). There the VM doesn't empty the environment either,
  against its own SPEC.md, and compiled code does.
- *What an inner loop or `catch` in a function assigns to the variable of a loop
  around it* makes a variable of the inner scope in the VM, if both have a scope of
  their own (EigenScript#3317). Otherwise, and at the top level, it changes the outer
  one. If a text in the inner scope can use the name, both variables are in
  environments, where the text finds the right one (`open_inner_names`, `t1344`,
  `t1349`). Otherwise the inner one is a C variable that starts with the outer value
  (`t1350`). Either way a function beside the inner scope reads the outer one, and what
  the inner scope assigns is no reason to refuse either function (`assigns_around`,
  `t1384`).
- *Text that is put together at run time can use any name*, but most variables of a
  function are C variables, where a text can't find them. It used the program's variable
  of that name then, without an error, or raised "undefined variable". Now the
  environment in which the texts of a call start has a list of these names
  (`note_hidden`, `AotHidden`). The program looks at a text before it runs it, and stops
  with a message if the text uses one of them (`aot_eval`, `aot_check_text`,
  `rtrefuse/text_*`): a text of the call, one that such a text runs, or one of a function
  that it has left behind, also after the call has ended. A text that binds the name
  itself first, as a parameter, `for` or `catch` does, is fine (`t1335`, `t1342`).
- *A program can get `eval` itself from code that isn't known*: a text, a file or a
  module that these import. Then any call of a value can turn out to run a text, so
  the compiler prepares each for one, as it does if the program itself uses `eval` as
  a value (`g_runner_values`, `t1359`, `rtrefuse/eval_from_text_as_argument`). A name
  counts as a value if the program assigns it, or a text or file that is known
  (`variables_of`, `t1362`). Calls of other builtins aren't prepared. If a text that isn't
  known gives `eval` the name of one (`str is eval`), such a call stops the program where
  the text would miss a variable: in a function that runs no other text, and in a loop,
  comprehension or `catch` that has no environment (`G_UNSEEN`, `aot_call_builtin`,
  `rtrefuse/text_renames_builtin*`).
- *Which functions can run text* depends on what they call: also a parameter or a
  caught value, whatever its name, once the program has `eval` as a value
  (`calls_value`, `t1139`). Most of their calls don't run any, so the environment
  is made when something needs it (`aot_text_home`); `aot/call_budget.txt` says
  what such a call may cost.
- *The code of a file that is compiled in counts as a call*, as in the VM: inside
  a file that another one loads or imports, recursion reaches the limit of 4096
  calls earlier. Compiled code didn't count it, and then crashed at the limit in a
  function that runs text (`aot_file_enter`, `t1156`, `t1157`).
- *What the interpreter runs can import modules*, and these others. They have
  variables of their own, but can ask what the whole program shares: the history
  of a name, the variable that was observed last, `math_flags`. The compiler looked
  at the text itself only, so nothing was kept for such a question
  (`interpreted_code`, `t1199`, `t1203`).
- *All running calls are in one list, the VM's* (#482, #504, #431). Compiled
  code notes its own calls cheaply: name, file, line. Before it calls something
  that can run interpreted code or that raises, `aot_frames_enter` adds those to
  the VM's list that aren't there yet, so such a call costs the same from a deep
  recursion (`text_deep` in `aot/call_budget.txt`). Everything that the VM does
  with that list is then right without more code: `e.frames`, also of an error
  that interpreted code catches itself, and the report of one that nobody
  catches (`t956`, `t1208`–`t1213`, `t1215`, `t1218`, `t1229`–`t1231`,
  `t1236`–`t1238`, `t1247`, `t1249`); the limit of 4096 calls, whichever of the two
  kinds they are (`t1220`); the folder in which `import` and `load_file` start, in
  text (`t1207`) and in a module (`t1222`); the status of a program that interpreted
  code ends with `exit` (`t1216`, `t1217`). An error that ends a thread is printed
  (`t967`, `t1219`), and one that ends the main thread waits for the others
  (`aot_end_of_main`, `t1309`, #467). A wrong number of arguments raises at the
  `spawn` and not on the worker; for that, `aot_spawn` has a list of the compiled
  functions (`AotArity`, `t1319`). `throw` asks the VM for a handler, and the VM looks through its
  list for one, so the top frame says whether compiled code has a `try` (`t1257`,
  `throw_deep` in the budget).
  For all this the suite compares the whole report of an error.

**Refused, each with a program in `aot/test/refuse/`:** text that names a
compiled function (#270) or a variable that belongs to a function, also one that
only exists in a call that comes before the module's assignment
(`early_function_eval_text`).
A text that runs before the function has bound its variable means the one outside,
as in `local x is eval of "x + 1"`, and is compiled if it only reads the name (`own.unbound`
in `eval_compiled_refusal_scan`, `t1327`). The default of a parameter is such a place for
everything that the body binds (`t1367`). It isn't if a loop runs it again, or if
it leaves a function behind that uses the name (`eval_text_next_pass`,
`eval_text_leaves_function`).
If the module binds the name only in a block that may not run, or only code that the
compiler doesn't know calls the function, nobody can say at build time whose variable
a plain assignment makes. The assignment looks when it runs, and if the variable is the
call's own, it goes where a text in that call looks first (`own_env`, `aot_text_own`),
so the text finds it, also one that is put together at run time (`t1329`, `t1325`). The
text used the module's name in that case too: a wrong value without an error. What a
loop or `catch` gives its own variable isn't the function's. One form is left where the
program stops with a message: only a `catch` of the program assigns that name in its
body (`rtrefuse/text_names_own_variable`).

**Functions defined again (`hold_redefined`, `t1264`, `t1265`).** A file loaded
in a function or block can give one of the program's functions another definition
or value; loading the function's own file once more does so too. Compiled calls
went on to the old function, or the program stopped at the load. Such a function
now has a name of its own, and its name in the program is a variable that holds
it: what an imported module has for each of its public functions. The compiler
finds these names in the files and texts that it can see, those of the standard
library included (`names_given`, `t1281`). What counts is when the code can run, not
where it stands: a `load_file` in a lambda, on a thread or in a function that a file
or a text leaves behind can come after a `define` that is further down (`t1277`).
Only if everything that defines the name has run before the program's own `define`,
and nothing asks about its history, is the function compiled as usual. A definition
that comes from text put together at run time, from a file that isn't there when the
program is built, or from `load_file` or `eval` used as a value, isn't noticed
(below).

**Still different.** Nothing checks the bytecode that `vm_run_bytecode` runs in a
function: for the name of a variable of the call it finds the program's variable, or
none. What a loop, comprehension or `catch` binds, it finds (`t1341`). A function that
assigns a name only in one of its branches doesn't find what a text or a loaded file made
of it if the function uses the name in a closure or runs a text itself. A nested function doesn't find what a file made that a text put
together at run time loads. When such text gives the name of a compiled function another
value, or a file that is loaded through `load_file` as a value or that the program only
writes while it runs, calls of that name still run the compiled function (all #484). The
frame of a file that imports another one has the line of the `import` here, and in the
VM that of the last call before it (EigenScript#3326, `t1202`). The VM doesn't count a
call of a function that only computes one expression of its parameters, such as
`return x + 1`; compiled code does, so it can reach the limit one call earlier. With the
JIT on, a list of calls can have a wrong line for an interpreted function that runs as
native code (EigenScript#3327); here that happens when it calls a compiled function.

**Fixtures.** Parity `t1021`–`t1025`, `t1029`–`t1035`, `t1061`, `t1065`,
`t1066`, `t1101`, `t1111`–`t1114`, `t1117`, `t1127`, `t1128`, `t1139`, `t1140`,
`t1144`, `t1145`, `t1151`–`t1157`, `t1172`–`t1174`, `t1178`, `t1199`, `t1200`,
`t1202`, `t1203`, `t1207`–`t1213`, `t1215`–`t1222`, `t1225`–`t1227`,
`t1229`–`t1231`, `t1235`–`t1238`, `t1246`–`t1249`, `t1257`, `t1315`–`t1317`, `t1325`,
`t1327`, `t1329`, `t1332`–`t1335`, `t1340`–`t1342`, `t1344`, `t1345`, `t1347`,
`t1349`, `t1350`, `t1359`, `t1362`, `t1367`, `t1368`, `t1383`, `t1384`, `t1407`, `t1408` and
`t1410`. Up to
`t1101`, the compiler before this fix gives wrong answers in `t1024`, `t1025`, `t1031`,
`t1033`, `t1061` and `t1066`, stops with an error in `t1029`, passes `t1101` and refuses
the others.

## F-OURO-52 — an error in a `case` was filed under another line — FIXED

**BUG.** An error in a pattern, or in comparing the subject with it (`true` with
`1`), belongs to the line of the `case`. Both compilers used the line that ran
last: the `match`, or whatever the subject had called. `src/frontend.eigs` now
keeps the line in the case (`[pattern, body, line]`).

**Expressions over several lines** (part of #481). The VM notes the line of every
part that starts on another one, and the statement's again before it stores the
value. The tree has lines only for operators: their own, the one that is in force after
them, and for `and` and `or` the one that stays when the left side decides
and the one where the right side begins (`_p_operator`, `_p_followed`). For a
comprehension it has those of the bracket, the expression and the filter. Compiled
code goes back to these lines after an operand (`AOT_BINARY_LINE`, `restore_line`,
`before_store`), also for operators on C numbers.

Which line a part leaves, the parser works out like the VM's compiler: it is that of
the piece that the VM evaluates last, and that isn't always the last word. A
comprehension goes back to its bracket, a pipe evaluates the function first, and
`report of x` is one instruction; so are `a.f` and `a[0]` if `a` has a slot in the
function (`t1379`). After an `and` or `or` it can depend on the side that decided. The
tree has 0 then, and compiled code leaves the line as that side has left it (`t1364`,
`t1369`). A call has the line of its `of` if its function or its arguments end on another
one, and the list of calls gives that line while the function runs (`AOT_CALLED_AT`,
`t1380`–`t1382`). After `continue` a condition is on the line of its loop again (`t1370`).

Open: a part without a binary operator (a `-` or `not`, an index, a field, an argument,
a list element, an f-string) on a line of its own has none, and an f-string with a line
break inside its `{…}` leaves the last line in there. For `b[` with the number on the
next line or `b` with `.f` there, the parser knows only whether a parameter has a slot,
or the variable of a comprehension or `catch`. For another name in a function it takes
the lines of the number and of the field: wrong for a local's number, and for the field
of a module variable or of a local that a question asks about. In `x |> f` with an `f`
over several lines, an error in `x` gets the last of them. The self-hosted compiler files
every error in such an expression under the line of the statement (F-OURO-53).

**Fixtures.** `t1026_match_error_line`, `test/programs/match_case_line`; `t1122`,
`t1136`, `t1137`, `t1147`–`t1149`, `t1162`, `t1175`, `t1176`, `t1232`, `t1364`, `t1369`,
`t1370` and `t1379`–`t1382` for split expressions. Each place in the compiler that
goes back to a line was switched off once, and a test failed.

## F-OURO-53 — loops, history and observer questions in the self-hosted compiler — FIXED

**BUG, silent-wrong**, in `src/codegen.eigs`. `break` and `continue` left a `for`
or a `try` without the instructions that end them:

```
define look() as:
    return later
for i in [1, 2, 3]:
    if i == 2:
        break
local later is 7
print of (look of [])              VM 7   self-hosted "undefined variable 'later'"
```

The loop's environment stayed, with the loop's variable and every `local` after
the loop, and a handler that a `break` jumped out of caught later errors. Other cases in
which a loop differed from the VM's: random programs with loops in loops found
them, and most are older than the change that added the first tests here.

**What it does now**, the same as `compiler.c`:

- *Where the variable is* (`passes`). A `for` in a function has no environment if
  its variable has a slot, or is known nowhere else, and no closure in its body
  mentions a name from outside. Otherwise it has one environment for all passes,
  or one per pass if its body makes a closure. The variable then goes there, also
  when a parameter has that name, and so does what the body assigns to it
  (`loop_names`). Before, every loop in a function had an environment, and a name
  with a slot kept its value there.
- *Which names have no slot*: the three sets that `compiler.c` collects before it
  compiles a function (`captured`, `asked`, `binders`). There was one mixed set,
  without the variables of loops. A variable whose assignment a loop had skipped
  read as null; it is undefined.
- *Leaving a pass* ends the handlers and environments in between
  (`cg_leave_pass`).
- *Each `loop while` counts* on the operand stack (`cg_loop_count`). There was one
  count for all, and `__loop_iterations__` was wrong after an inner loop, or
  undefined after one in a `for`.
- *Every pass starts on the loop's line*, so the variable is filed there, and an
  error in the condition names it. A parameter's default is filed under its own.
- *A store into a slot is history only if its own function asks* about the name
  (`cg_set_slot`), and giving a variable its old value back after a loop never
  is. A program that only calls `state_at` has a history too. A question inside a
  comprehension is the function's own (EigenScript#1075).
- *A question about a variable without a record* (`report of n` or `how is n` for a
  parameter that nothing has assigned yet) has a fixed answer in the VM, but the
  runtime gives it only to code that its own compiler made, and raises here. So
  the function used to observe the argument when it started (#421), and after
  `n is n + 1` there was one record too many: "moving" where the VM says
  "equilibrium". Asked with `how`, `why` or `where`, or about a loop's variable,
  the program stopped. Now the code catches the runtime's error and answers
  itself (`cg_or_answer`).
- *`observe of x`* asks about the variable, like the other questions. It was a call
  of the builtin with the value, which always answers the same.

- *Such a question needs an error handler*, and a call has eight. When the program
  uses all eight, the question is asked from a function made for it
  (`cg_ask_elsewhere`). That one finds a variable only by its name, so a variable
  that is asked about there isn't kept in a slot (`cg_scan_asked`).
- *A question about the past* (`where`, `why` or `how is x at LINE`, `when N`)
  looks the value up first: without one the answer is null (`cg_ask_past`).
- *A closure sees names where `compiler.c` looks for them* (`cg_scan_captures`):
  not in conditions, the list of a `for`, the subject of a `match` or a question.
  Nothing looks into the patterns of a `case` (`cg_parts_but_patterns`, a gap of
  the VM: EigenScript#3323).
- *Parameters and the names of a pattern are not nodes* (`cg_parts`): a variable
  called `func` or `lambda` used to stop the compiler or hide what followed.
- *The name of an import is a variable of its own*, not one that a function
  assigns to.
- *`dispatch of [table, key, x]`* is one instruction unless the file binds the
  name, so what another file makes of it changes nothing. The AOT compiler has the
  same rule (`fix_dispatch`, `t1119`, `t1121`). Where the name can have a new
  value it calls what the name holds then (`t1131`). For a loaded file that is
  decided when it is loaded, and an imported module always gets the instruction
  (`t1141`–`t1143`, `t1159`, `t1160`).
- *A default's line* is the one described in F-OURO-50, with its exception
  (`test/programs/default_lambda_lines`, `default_two_lines`,
  `default_operator_two_lines`); an error in a lambda names the lambda's line.
- *A loop over a parameter that the function asks about* gives the assignments in
  its body to the parameter by name when the body has an environment of its own
  (`loop_over_parameter_asked`).
- *A loop or branch over 65535 bytes* is refused with its line.
- *The front-end's limits* are the parser's (#469): 16 parameters, 64 cases, 64
  names in a pattern, 1024 arms of an `if`, 63 nested levels, 8 nested `try`.
  Still missing are the depth of an expression and the length of a literal (#509).

**Refused:**

- A question about `__loop_iterations__` other than its value. The VM counts its
  assignments, which this compiler makes at other places.
- A closure or default that asks how often a variable of the function around it was
  assigned (`when is x`), in a program that also asks about the past of that name,
  if the function itself doesn't: only a store that isn't recorded would keep the
  history right, and that one leaves the count alone.
- A question about the variable of a `for` inside eight `try`, where the loop has no
  environment of its own: the variable has no name there.

**Not the same yet:**

- The line of an error in an expression over several lines is the statement's (the
  VM has the operator's). Of two defaults on one line, when the caller gives the
  first, the second one's errors belong to the line of the call until an operator
  stands on another line. In the VM an index or a field on another line ends that
  too; the AOT compiler doesn't know their lines either (#481).
- The program runs inside a call of `vm_run_bytecode`, below the compiler's own
  variables. So the file of an error is `<native>`, its frames include the
  compiler's, an undefined name that the compiler defines (`cg_...`) isn't
  undefined, `load_file` starts at the compiler's folder and its file doesn't see
  the program's variables, and `task_join` can't wait. All of it needs a way to
  run a program from bytecode as the main one (EigenScript#3324).
- In text that `eval` runs, a question about the past of a variable that the
  program itself never asks about: null in the VM. Here every assignment is
  recorded once something asks about any past: the runtime can't tell which names
  a descriptor asks about, so it keeps them all.
- `where`, `why` or `how is x at LINE` stops with "observer state of x is
  unrecorded" when the value in the history belongs to another call or to another
  variable of that name.
- Calling a missing field says "cannot call null", without the field's name.

**Fixtures.** `test/programs/leaving_loops`, `nested_loop_counts`,
`loop_variables`, `loop_rules_upstream` (the four programs of #497),
`listcomp_interr_boundary`, `slot_or_name`, `default_lines`,
`parameter_questions`, `observer_questions`, `closure_questions`, `node_names`,
`questions_in_try`, `questions_in_try_locals`, `counts_in_closures`,
`default_counts`, `default_question_lines`, `default_lambda_lines`,
`default_two_lines`, `default_operator_two_lines`, `loop_over_parameter_asked`,
`state_at_parameters`, `default_comprehension_lines`, `default_fstring_line`,
`dispatch_fixed` and `parser_limits`; the gaps `default_line_gap` and `case_questions_gap`; and the tiers "blocks too long
for a jump" and "refused by name" in `test/run.sh`.

## F-OURO-54 — almost every number was a box on the heap — FIXED (#422)

**BUG.** While every number was a double, a parameter that got numbers was a C
`double`. Since the runtime tells integers from floats (#393), that is wrong
above 2^53, and such parameters went back to `Value*`: each argument, local and
`n - 1` was allocated. `fib of 27` took 922 million instructions, before that
149 million. The suites compare output, so nothing went red.

**Now.** `find_kinds` works out for each parameter, result, local and module
variable what it can hold: "int", "float", "buf", "bytes", "num" (now one kind
of number, now the other) or "any". It goes over all stores, returns, loops and
calls of the program until nothing changes and starts from "nothing arrives
here", so that a recursive function doesn't stand in its own way. Where nothing has
arrived at the end, in a function that nobody calls, it can be "any", and so can the
variables of that function that get it (`t1399`, `t1411`). What becomes "any" that way
isn't passed on to other functions, results or module variables: the function never runs,
and the numbers of the others would go into boxes for it (`cost/uncalled`). A value that
it has without a call, such as `1.5`, `null` or a list, does count, although it never runs
either. A name that
something else can reach is "any": a function used as a value, a captured
variable, a module's public name, a name in interpreted text. A parameter,
result, local or loop variable with "int" becomes an `int64_t`, with "float" a
`double`; `emit_native_int` and `emit_native_float` emit the operators with the
VM's rules (`aot_i64_add` and its siblings raise). `fib of 27` takes 53 million
instructions.

**A wrong kind stays loud.** Everything stored in such a C variable is native
code of the same kind or goes through `aot_unbox_i64_owned` or
`aot_unbox_f64_owned`, which check the box. The loops read what they walk without
a box: `number_loop_source` decides by what is walked, not by the kind of the
element. That a function indexes a parameter in arithmetic makes it a C pointer, not a
buffer. A loop over it takes numbers if every call gives a buffer (`iter_yields_nums`,
`t1400`). Often the compiler can't see that: the value is a field, an element, a slice or
the result of a builtin, or the function is called through a value. Then the loop is there
twice, once for buffers with C numbers and once for everything else, and the value decides
(`emit_if_buffers`, `t1412`, `cost/buffer_field`). A number that a call gives is boxed for
such a parameter (`borrowed_name`, `t1398`). A loop over a byte_buffer checks once, before its first pass, that it is one
(`aot_bytes_len`), and then reads the bytes directly; in a loop over a buffer every
read checks the type and the bounds (`aot_buf_get_i`). (An early version took every
other integer source for a byte_buffer; DMG ran into it, 400 random programs hadn't.)
A loop over the name of a `double` only uses that variable if it walks floats, and the
loops over this name in its body do too. Otherwise, as in `local q is 0.5`, then
`for q in range of 4`, it has one of its own (`loop_yields_nums`, `t1396`, `t1399`).

**What it doesn't reach.** Variables of the program's top level stay in the
environment, except loop variables and simple counters, although their kind is
known: a hot loop belongs in a function. Elements of lists and fields of dicts
have no kind: one would have to prove it for every store in the program. DMG
keeps its state in a dict, so its K stays far above `aot/k_budget.txt` (#333).

**Order.** Native operators and checked unboxings can raise, and C leaves the
order of a call's arguments open. `order_weight` says for each operand whether
it runs code or can raise; two such operands are put in temporaries, in the
order of the source. Two differences are left on purpose, both in functions and only
when the index is a constant: the VM looks up the element of `xs[0].a is value` after
it has evaluated the value (EigenScript#3325), and it says that it can't index a
string or buffer when `xs[0]` has no field `a` (EigenScript#3352).

**Fixtures.** `t1079_number_kinds`, `t1080_number_loops`,
`t1081_range_unknown_bounds`, `t1318_range_of_one_argument`,
`t1102_kind_learned_late`, `t1104_callee_order`,
`t1105_builtin_name_bound`, `t1108_index_kinds`, `t1109_field_kinds`,
`t1120_no_result`, `t1130_field_from_own_name`, `t1133_operand_order`,
`t1138_index_of_field`, `t1134_field_kinds_unknown`, `t1396_loop_over_a_float_variable`,
`t1398_float_variable_to_an_indexed_parameter`, `t1399_loops_of_other_kinds_inside`,
`t1400_list_in_an_indexed_parameter`, `t1411_least_of_nothing`,
`t1412_loops_over_indexed_parameters`, `t1290_copies_keep_their_kind`
(#457, #489, #499), `t1083_number_prototypes` with `number_kind_emission.py`,
which reads the emitted C, and `call_cost.py` with `aot/call_budget.txt`, which
counts instructions.

## F-OURO-55 — most loops over buffers had lost their vectors, and nothing said so — FIXED (#508)

**BUG.** Four recognizers (`vec_loop`, `outvec_loop`, `matmul_loop`,
`rowmap_loop`) turned a loop over buffers into C with vectors. Each knew one
shape of loop and wanted C doubles for its sums, offsets and lengths. Since the
runtime tells integers from floats (#393), a sum that starts with `0` and a
length from `len` aren't that any more, so most loops didn't match:
`bench/matmul.eigs` took 35 times as long as before. The numbers stayed right and
the suites compare output, so nothing went red. The loops that still matched
missed results that were too small, which `math_flags` tells about. When #422
made C numbers of the variables again, loops matched that these checks weren't
written for, and there one buffer under two names, a sum after an error and an
integer that overflowed gave wrong numbers. (A review found that before it was
merged.) One wrong answer was older, from #322, and nobody had noticed: `vec_loop`
didn't look at the operator of a compound store, so `out[i] += xs[i]` stored `xs[i]`
(#511). It came to light when a test for the new code was run on the old one.

**Now.** There is one recognizer, `packed_loop`, and it doesn't compare shapes. It
evaluates a pass of the loop with values that stand for `AOT_VW` passes at once
(`pk_eval`): the same in all of them, an integer that grows by a fixed step, or a
float in each lane of a vector. A loop with something else in it stays as it is.
Where the compiler doesn't know whether a variable holds an integer, a float or a
buffer, the C code finds out before it starts.

**Why the numbers are the same.**

- A lane does the operations of its pass in the order of the source. A sum over
  the passes of the packed loop itself would be added up in another order, so
  such a loop isn't packed; one over the passes of a loop in its body is.
- The packed code stands in front of a pass of the ordinary loop. It stores
  nothing before it is certain that the whole group of passes goes through: every
  index lies in its buffer, no integer overflows, every float is finite.
  Otherwise the ordinary loop does these passes. So packed code raises no error,
  sets no flag and knows no lines.
- Only the first lane's integers are computed. They have to be far from the
  limits (2^52 at most), so the other lanes' can't overflow either, and a double
  holds them exactly.
- Infinity and NaN go through `+`, `-` and `*`, and `aot_lane_div` makes NaN of a
  quotient with such a divisor. So it is enough to look at what is stored, and at
  a variable before it gets another value. An error in a loop of the body is seen
  after 4096 passes of such loops at the latest (`aot_lane_stop`), so a loop that
  fails at once and has billions of passes to go ends as fast as in the VM.
  A loop inside another one in the body has a copy without these looks, for when it
  ends before the next one is due (`aot_lane_fits`): with passes as few as two or
  three they took a third of the time.
- Each buffer has memory of its own, so two names mean the same buffer exactly if
  the pointers are equal. A loop that also reads the buffer which it fills is
  packed only if it reads the place that it stores in.
- After the last group the variables of the body get the values of the last pass.
  The stores before that are left out only where nobody can tell: not if the
  program asks about the variable's past or how often it was assigned, if a file
  that is loaded later asks for the count (`G_COUNTED_LATER`, `t1330`), or if `eval`
  text could.

**What it doesn't reach.** `for` loops, as the loop or in its body; a counter that
is a float, counts down or is increased before the last statement; indexes that
grow by something else than 1 from pass to pass (`w[o * n]`); `if` and builtins in
the body; `// % & | ^` with the counter (`x % 2`); an index `base + d` when nothing
is known about `base`; buffers in dicts and lists; a loop in a function that asks
the observer something, and every loop of a program that asks `math_flags`.

**Fixtures.** A test or a benchmark says how many packed loops it has in a line
`# packed loops: N`, and `aot/test/run.sh` counts them in the emitted C. A packed
loop that always gives up prints the same, so the programs `packed_*.eigs` and
`late_error_strict.eigs` in `aot/test/cost/` count instructions. `t1163` to `t1171`,
`t1179` to `t1198`, `t1204`, `t1214` and `t1256` are about what can go wrong: each
condition in `packed_loop` was switched off in turn, and every one that can change a
result is noticed by one of these.

## F-OURO-56 — the VM followed every assignment of the AOT compiler — FIXED (#488)

**GAP.** The VM keeps the observer's records only for a program that can ask for
them. It decides that when it compiles the program, for all files of it together.
The AOT compiler never asks, but three things in its files count as asking:

- `why is "dict"` in two functions, meant to change a variable named `why`. Inside
  a function that is the question "why is ...", its answer is thrown away, and
  nothing complains (EigenScript#3316). So two messages gave the wrong reason:
  `report of 7` was refused with "never as a binding" instead of "requires a
  variable name operand".
- `eval of name`, to find out whether a name is a builtin.
- The interpreter in `src/frontend.eigs`, which no compiler uses. It asks
  questions, and it has `load_file` as a value.

The records cost more than the compiling: DMG takes 17 s with them and 8 s without.
(Before, it was 23 s; the passes also walked the program more often.) The generated
C is the same. A list or dict that is assigned to a variable is worst, because the
VM looks at all its elements (`local cache is G_LGM_CACHE[0]`).

**Now.** The interpreter has its own file, `src/evaluator.eigs`. The compiler
takes the builtins' names from `eigenscript --api`, and it asks for one name of
each extension whether the runtime was built with that.
`aot/test/compiler_unobserved.sh` reads the VM's verdict on the compiler's files.

The self-hosted compiler stays observed. It asks on purpose how the VM answers
about a variable that was never assigned, and the program that it runs in the same
VM may ask as well.

**Files that the program loads.** The compiler also reads the files that a program
loads while it runs, those of the standard library included (F-OURO-50). They can be
longer than the program: DMG's debugger loads `lib/ui.eigs` and with it 19 more, 2.7
times as much text as DMG itself. So each file is read and walked once
(`file_words`), and it is looked at again only for a question about a word that it
has. DMG takes 1 s more for them, and a program of a few lines that loads
`lib/ui.eigs` takes 1.3 s instead of 0.1.

## F-OURO-57 — a matrix belonged to the call that computed it, and all threads shared one list of them — FIXED

**BUG, crash.** Compiled code put the result of each matrix operation into one
list for the whole program and released it when the function returned that had
computed it. Nothing protected the list from other threads. Two threads that
computed matrices at the same time released one twice, and the program died
("double free or corruption"). No test had matrices in threads. (Since #393.)

**GAP.** The top level never returns, so a loop there kept the matrices of all its
passes: 60,000 passes with matrices of 32 by 32 took 752 MB, the VM 13 MB. A
function with such a loop kept them until it returned. A matrix that was passed to a
function was kept as long, once for each call. And a function that was called with a
buffer and with a matrix stopped with "undefined variable".

**Now** a matrix is held like a buffer. The variable that gets it owns it, and
gives back the one that it had (`bt_rebind`). Which one that is gets looked up after
the new one is computed, since that can call a function which assigns the variable
too: `b is buffer of (f of n)` released the old buffer twice then and crashed. A
result that no variable gets goes with the statement's other temporary values
(`aot_tmp`), and a parameter borrows its value (`emit_args`). There is no list any more,
and nothing to do when a function is entered or left. An operand can be any
expression now; calls, elements and comprehensions were refused with "cannot emit
tensor node" (part of #354). An error releases what the statement had computed
before it goes on to its handler (`aot_try_tmp_n`), except for a list that was half
built, such as the operands in `return add of [a, f of b]` (#444). A result belongs
to the thread that made it (`aot_make_buffer`): a worker that used its own was told
that it is the main thread's.

A variable takes a result as it is (`emit_own_tensor`), and `return q` gives the
variable's reference away. With one more reference, taken and dropped, every matrix
became a candidate of the cycle collector, and functions with small matrices were 25%
slower than before.

**The names (#435, #492).** `add`, `matmul`, `relu` and `buffer` are ordinary names,
but `r is add of [a, b]` was compiled as the builtin whatever the program called
`add`: a parameter, a `local`, a loop variable. `mark_fast_calls` marks the calls
that certainly mean the builtin, and only those are compiled in the fast way. A name
that any function, statement or known text gives a value counts as the program's in
that place, so the call looks it up when it runs. In a text that can also be a
function: a plain assignment there finds the builtin outside (`names_code_sets`,
`t1297`). The same goes for `range`, `len` and other builtins whose results have a
known kind. A call without exactly two
operands written out, `add of m` or `add of [a, b, c]`, runs the builtin too, with
its errors; three operands lost the last one without an error.

**Fixtures.** `t1271` measures memory, `t1272` has threads, `t1273` and `t1288`
operands of every kind, `t1287` and `t1297` the names, `t1298` returned matrices;
leaks `l26`, `l27`. `t1289` has loops
whose variable has the name of such a parameter: the variable's values can be of
any kind, so the parameter has no type of its own there. `t1305` has loops *over* a
parameter that can be anything and that the function gives a buffer, as in `if xs ==
null: xs is buffer of 3`. That assignment made it count as a buffer, so the loop took
every element for a float: `1` came out as `1.0`, and a text stopped the program. Each
element is an ordinary value there now, which takes about as long as in the VM, ten
passes over a buffer of a million numbers 0.4 s. That is about as long as before if the
loop only adds them up. With a dozen operations on each element it takes up to three times as
long as before, and up to six times if it stores the results in a buffer. The compiler would
have to know what all callers pass, or need fewer boxes for such values (#333).
