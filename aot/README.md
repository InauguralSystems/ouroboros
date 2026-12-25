# EigenScript AOT (ahead-of-time native compiler)

Transpiles EigenScript to C that is compiled and linked against the **existing**
EigenScript runtime, producing a native binary. The bytecode VM stays as the
**differential oracle**: AOT output must match `eigenscript prog.eigs`
byte-for-byte.

The speed doesn't come from making native things native — the builtins already
are. It comes from proving enough about types at compile time that the boxed
machinery *between* the native pieces can be deleted (F-OURO-15/28/29/30).

## Architecture

- **Front-end reuse** — tokenize/parse come from ouroboros's `src/frontend.eigs`
  (vendored from EigenScript's `lib/eigen.eigs`). AOT adds only a backend.
- **Emitter** — `compile.eigs` walks the AST emitting C (one case per node kind,
  mirroring `eigen_eval`'s semantics and ouroboros's `cg_node` structure).
- **Support layer** — `aot_rt.h`: a thin wrapper over the runtime with one rule —
  **operands are consumed, result is owned** (mirrors the stack VM's
  pop-operands/push-result), so generated C is leak-clean by linear value flow.
- **Link** — `build.sh` links the generated C against the runtime SOURCES minus
  `main.c` (the same set `make embed-smoke`/`lsp` use); generated C supplies its
  own `main()`.

## Usage

```bash
bash build.sh program.eigs out_binary   # transpile + compile + link
bash test/run.sh                        # differential harness: native == VM
```

Override the runtime checkout with `EIGS_DIR=` (default `../../EigenScript`).

**Path resolution** (F-OURO-34): the binary resolves `load_file` paths exactly
as the VM would for `eigenscript <original .eigs>` from the same cwd — cwd
first, then the program's source dir, then the runtime's stdlib roots. The
program dir and runtime dir are **baked in at build time**, so moving or
deleting the source tree breaks the binary's `load_file`; rebuild after moving
sources. Code loaded this way runs on the embedded VM, not natively — see
BASELINE.md in EigenMiniSat for what that means for speed.

## Flat-buffer tensor arc (the AOT measuring its own real-world reach)

Pointing the AOT at *verbatim* consumer neural code (not hand-extracted kernels)
exposed a measurement trap and drove a clean, byte-exact optimization across the
whole stack. The scope is in
[`DESIGN_flat_buffer_tensor.md`](DESIGN_flat_buffer_tensor.md); the negative
results are F-OURO-15/16 in [`../FINDINGS.md`](../FINDINGS.md).

**The trap (F-OURO-15).** The AOT compiles Tidepool's exact `policy_forward`
(matmul/add/relu over a dict-stored policy) byte-identically — but only **~1.1×**
over the VM, not the ~90× a buffer-loop *rewrite* shows. Two reasons: the VM's
tensor builtins are already native C, and the workload is **flatten-bound** — both
the VM and the AOT re-flatten the constant nested-list weights every call. The
90× belonged to flat-buffer storage, not to nested-list tensors + builtins. The
verbatim bench corrected the proxy bench.

**The fix.** A tensor backed by a contiguous `double[]` + shape removes the
flatten on both sides:

| stage | where | result |
|---|---|---|
| shaped `VAL_BUFFER` + buffer-native matmul/add/relu | EigenScript #275 | **~11×** on the VM (433→64→32→6 forward) |
| AOT **zero-copy view** over a shaped buffer | ouroboros #42 | **~2.8×** over the now-fast VM, **~28×** over the original nested-list VM |
| output-axis SIMD on the tensor matmul | ouroboros #43 | **doesn't apply** — the matvec is bandwidth-bound; SIMD strides the weights and regresses it (F-OURO-16). The win was fully the zero-copy view. |
| Tidepool **inference** → buffers | Tidepool #7 | **~7×** per forward, byte-identical (0/6 q mismatches) |
| Tidepool **trainer** → all-buffer backprop | Tidepool #8 | **~1.8×**, **bit-identical** weights after 30 steps |
| iLambdaAi | assessed | arc doesn't extend — its generator computes via a ternary/bucket model orthogonal to the tensor builtins |

Every step is gated against the VM as a local oracle (byte-exact, or bit-identical
weights for the trainer). The AOT's role here was as much **a measuring device** —
catching that the headline number was a proxy artifact — as a compiler.
`t37_tensor_forward` (nested-list) and `t38_buffer_tensor` (shaped-buffer view)
pin both representations in the harness.

## Benchmark

A real numeric kernel — a degree-5 Horner-polynomial activation applied
element-wise to a buffer as a reusable buffer-function, run 400× (the shape of an
ML activation layer; `bench/activation_kernel.eigs`):

| 1.64M poly evals (4096 × 400) | time |
|---|---|
| VM (interpreter + JIT) | 9.99s |
| **AOT** | **0.033s** |
| **speedup** | **~303×**, byte-identical |

The full stack compounds: native code (no bytecode dispatch) × unboxed doubles
(no `make_num` per op) × raw buffer pointers (no per-element bounds/`buf_get`) ×
packed SIMD — all preserving no-NaN/Inf: the packed loop clamps per op and tests
each chunk once for a NaN. A NaN chunk goes to the scalar loop, which raises (the
runtime's strict default) or, only under `EIGS_STRICT=0`, stores 0.
Dev box, SSE2 2-wide; cloud AVX2 is wider. (Tighter scalar loops are ~64×; this
kernel's heavier per-element VM overhead makes the gap larger.)

### Transformer forward pass (iLambdaAi)

iLambdaAi's actual model_forward — `input[16] @ hidden_W[16,32] + bias →
leaky_relu → @ output_W[32,54] → logits[54]` — wired as buffer-functions
(`bench/transformer_forward.eigs`), 1000 passes:

| 1000 forward passes (~2240 MACs each) | time |
|---|---|
| VM (interpreter + JIT) | 0.94s |
| **AOT** | **0.049s** |
| **speedup** | **~19×**, byte-identical |

Lower than the activation kernel's 303× *by design*: the dominant compute is the
matvec, a **reduction with a carried dependency** (`s = s + inp[i]·W[…]`), so it
goes native *scalar* — native code + unboxed doubles + raw pointers, but no SIMD.
bias_add vectorizes; leaky_relu is a native conditional. Pointing the AOT at real
transformer code surfaced (and drove the fix for) **cross-function buffer-param
inference** — a param passed *to* another function at a buffer position is now
typed `Value*`, not only when indexed directly.

### Reductions: `dot` and the determinism ⟂ SIMD wall

Vectorizing the reduction *transparently* is unsound here: reassociating the
sum across SIMD lanes reorders the FP add chain, and FP addition isn't
associative, so the result diverges from the VM's strict left-to-right sum
(measured: **42–91% of dot products differ in the low bits**) — which breaks
the byte-exact oracle. And at the transformer's reduction length (16/32) it's a
*loss* anyway (the loop is latency-bound; SIMD only pays at N≥256).

The resolution is an explicit opt-in: the upstream **`dot` builtin** (EigenScript
#272) is specified with **unspecified summation association**, which *licenses*
the AOT to emit a reassociated SIMD reduction (`aot_dot`: AOT_VW partial-sum
lanes + horizontal sum + scalar tail, a per-lane clamp and one NaN test per call:
a NaN raises by default; only under `EIGS_STRICT=0` is the call recomputed with
the soft per-op guard, NaN→0). The
differential harness compares `dot` programs (`*_tol.eigs`) with **tolerance, not
bytes**. `dot of [a,b]` over a 4096-wide buffer, 200k times:

| 4096-wide dot × 200k | time |
|---|---|
| VM (builtin call) | 3.98s |
| **AOT** (`aot_dot` SIMD) | **2.45s** |
| **speedup** | **~1.62×** (dev box SSE2 2-wide; AVX2 cloud wider) |

The matvec itself stays native-scalar (byte-exact ~19×) — its `W[i*nout+j]`
column access is strided, not a contiguous `dot`.

`sum of a` and `norm of a` (L2) are the same association-unspecified family —
`aot_sum` / `aot_norm` are the matching reassociated SIMD reductions (`norm`
squares each lane before the reduce, then `sqrt`s the total). Both compare with
tolerance (`*_tol.eigs`), not bytes.

### Self-attention forward (iLambdaAi)

iLambdaAi's attention is the native fused kernel `ne_fused_attention_forward`
(EigenScript `src/model_infer.c`). Mirrored faithfully in EigenScript
(`bench/attention.eigs`) — Q/K/V projections → scaled dot-product scores →
causal mask → softmax → context → out-proj, `d_model=32`, `seq_len=8` — and
AOT-compiled, 4000 passes:

| 4000 attention passes | time |
|---|---|
| VM | 54.0s |
| **AOT** | **3.6s** |
| **speedup** | **~15×**, byte-identical |

Required adding `exp` to the emitter (`num_guard(exp(x))`, matching the VM's
guarded `exp`); softmax is the only place it appears. Like the matvec, the win
is native+unboxed, not SIMD: every heavy kernel (the four projection matmuls,
the score matmul, the context matmul) is a strided reduction → native-scalar.
The one contiguous-reduction opportunity is `scores[i][j] = dot(Q_row_i,
K_row_j)`. Surfaced a frontend gap (scientific notation), since fixed — `t46_sci_literals`
pins it; the bench still uses the plain-integer mask sentinel.

### Full transformer block (end-to-end + profile)

The whole pre-norm block — `h = x + attention(layernorm(x))`, then `out = h +
ffn(layernorm(h))` at iLambdaAi's dims (d_model=32, d_ff=64, seq_len=8),
`bench/transformer_block.eigs` — exercises everything at once: int-indexed
matmul, layernorm (ranged `sum` for the mean + `sqrt`), attention (slice
score-`dot` + softmax `sum`/`exp`), GELU (tanh via `exp`), and residual adds.
(`sqrt` was added to the emitter; GELU's tanh is computed via `exp` so no new VM
builtin was needed.)

| 2000 blocks | time |
|---|---|
| VM | 52.0s |
| **AOT** | **0.975s** |
| **speedup** | **~53×**, byte-identical |

The cumulative speedup is far above any single kernel's (~15–19×) because the
*entire* block runs as native code — no per-op VM dispatch anywhere in the
pipeline. **Profiling the AOT block** (the point of the exercise — let the real
workload name the next bottleneck):

| component | share of block |
|---|---|
| attention | 49% |
| ffn | 49% |
| layernorm (ranged `sum`) | 3.6% |
| gelu (`exp`) | 1.2% |
| residual adds | ~0% |

Drilling in, a single matmul is 0.12–0.23s while GELU is 0.058s and the ranged
layernorm sums are nearly free — so **~90% of a transformer block is matmul**.
After integer-indexing, the matmul is unambiguously THE bottleneck; the next
lever is vectorizing it (byte-exact output-axis SIMD) and/or eliding the
accumulator `num_guard` (range analysis) — measured, not guessed.

### Ranged reductions over slices

Once the frontend learned to slice flat buffers into rows, the AOT lowers
`dot of [A[sa:ea], B[sb:eb]]`, `sum of A[s:e]`, and `norm of A[s:e]` to
**zero-copy ranged reductions** (`aot_dot_range` / `aot_sum_range` /
`aot_norm_range`): raw-pointer SIMD over the resolved range, no materialized
slice. Bound resolution mirrors the VM's `OP_SLICE_GET` (integer-only,
negatives from `len`, `0≤s≤e≤len`). A param used *only* in a slice is now
inferred a buffer (`find_buffer_use` recognizes `slice` targets).

Measured vs the equivalent explicit indexed scalar reduction (AOT, dev box,
40 reps over 1M dot-elements, `bench/dot_range.eigs`):

| D | scalar | ranged | speedup |
|---|---|---|---|
| 16 | 0.92s | 0.37s | 2.49× |
| 32 | 0.89s | 0.32s | 2.78× |
| 128 | 0.88s | 0.30s | 2.93× |
| 512 | 0.88s | 0.30s | 2.93× |
| 2048 | 0.86s | 0.29s | 2.97× |

**~2.5–3× at *every* D — there is no high-N crossover.** The earlier "SIMD dot
only pays at N≥256" was SIMD vs *optimal C scalar*; the relevant AOT baseline is
the idiomatic indexed loop, which pays a per-element `aot_buf_get` bounds-check
+ a per-op `num_guard`. The ranged form elides both (raw pointer, one batched
guard per vector) *and* vectorizes, so it wins flat across D. (Parity within
tolerance — reassociated.) Caveat: full attention at d_model=512 is
matmul-*dominated* — see integer-typed indexing below.

### Integer-typed index arithmetic (the matmul lever)

Pointing the AOT at a d_model=512 matmul, a microbench A/B (faithfully mirroring
the emitted C) showed the bottleneck is *not* the bounds-check or the value
`num_guard` (eliding those moves <5%) but **double-typed loop counters and index
arithmetic**: computing `i*Din+d` in floating point and converting double→long
on every access. Replacing only that — integer counters *and* dimensions — was
2.1×; raw pointers added nothing.

That is why a counter, an index and a dimension have to be integers in C. Today
*Functions over numbers* below decides it: whatever only ever holds integers is
an `int64_t`, an accumulator included, since its `+` raises on overflow, as on
the VM.

### Packed loops: several passes at once

```
loop while o < Dout:
    s is 0
    d is 0
    loop while d < Din:
        s is s + X[i * Din + d] * W[d * Dout + o]
        d is d + 1
    out[i * Dout + o] is s
    o is o + 1
```

No pass of the outer loop needs what another one has computed, so `AOT_VW` of
them can run side by side, each in one lane of a C vector: four with AVX2, two
with SSE2 (`-march` decides). Each lane does the operations of its pass in the
order of the source. So the numbers are the VM's, bit by bit; adding up *one* sum
in several lanes would give others, which only `dot` and its relatives may do.

`packed_loop` in `compile.eigs` puts that code in front of the ordinary loop's
body. It does passes as long as nothing can go wrong in them: each value has the
expected kind, no integer overflows, each index lies inside its buffer, a buffer
that is filled is none of those that are read at another place, and each float is
finite. Nothing is stored before that is certain for the whole group of passes.
Otherwise the ordinary loop does them. So everything that raises, prints a line
number or sets a flag for `math_flags` is the ordinary code, in both strict modes.
A few passes at the end are done in lanes as well: the last group starts earlier,
if no pass reads what the loop has stored.

What the loop has to look like (F-OURO-55):

- `loop while x < bound` or `<=`, and `x is x + 1` as the last statement; nothing
  in the body changes the bound;
- in the body only `name is …`, `buffer[…] is …`, `buffer[…] += …` with an index
  that grows by one from pass to pass, and loops `loop while d < bound` that count
  `d` up by a whole number, the same in all lanes;
- numbers, variables, elements of buffers, `len of buffer`, `+ - * /`, a leading
  minus, and `// % & | ^` of integers. No `if`, and no calls;
- the observer isn't asked in the function (at the top level: in the program),
  the program doesn't use `math_flags` and doesn't run text that isn't known.

A test program says in a line `# packed loops: 3` how many of its loops have to be
packed, and `test/run.sh` counts them in the generated C: the results are the same
without, so nothing else would tell. `test/cost/packed_product.eigs` has a row in
`call_budget.txt`, because a packed loop could also give up on every pass.

User seconds on a 2.1 GHz Xeon with AVX2. "Before" is `d9a8a8d`, where these loops
ran pass by pass and every number was in a box (#422). All print what the VM prints.

| `bench/` | loops packed | now | before | VM v0.49.0 |
|---|---|---|---|---|
| `matmul` | 1 | 0.25 | 70 | 31 |
| `attention` | 3 | 0.5 | 45 | 17 |
| `transformer_block` | 7 | 0.32 | 43 | 17 |
| `transformer_forward` | 3 | 0.006 | 0.54 | 0.25 |
| `activation_kernel` | 2 | 0.003 | 0.74 | 0.36 |
| `dot_reduction` (its time goes into `dot`) | 1 | 2.1 | 2.1 | 2.3 |

`bench/matmul.eigs` multiplies 8 × 512 by 512 × 512 a hundred times. That is 210
million products added up, with all checks, in a quarter of a second.

### Compiled stdlib module: `lib/checksum.eigs` (#64 — generic params, and their cost)

The #64 forcing function: compile the upstream checksum module **verbatim** —
not a hand-extracted kernel — and match the VM byte-for-byte on the published
vectors (CRC-32 `0xCBF43926`, Adler-32 `0x11E60398`). The module is
string-or-buffer polymorphic end to end (`_blen`/`_byte` dispatch on
`type of x`), which is exactly what the **generic `Value*` param class**
(F-OURO-23) exists for: those params stay boxed and route through the same
runtime calls the VM makes, so any input type the VM accepts flows byte-exact.

Workload: CRC-32 over a 64 KiB buffer × 50 passes, n=5 medians, dev box
(`bench/checksum_generic.eigs` — the verbatim module;
`bench/checksum_mono.eigs` — the same CRC buffer-specialized: `data` a buffer
param, the table a buffer, no type dispatch):

| CRC-32, 64 KiB × 50 | VM | AOT | speedup |
|---|---|---|---|
| `checksum.eigs` verbatim (generic, boxed) | 6.01s | 2.07s | **~2.9×**, byte-identical |
| monomorphic buffer variant | 1.36s | 0.092s | **~14.9×**, byte-identical |

Re-measured 2026-08-16 at the **v0.39.0 pin** (n=5 medians, same dev box,
same workload) after the #100/#103/#107 correctness train and #109's C
block-scope `local` shadows. The earlier table (v0.2x-era pin) read
2.0–2.5× generic / 17× mono from VM 5.34s / AOT 2.14s and 1.37s / 0.08s:
the VM side of the generic workload is ~13% slower at this pin while the
AOT side held, so the generic ratio ROSE to ~2.9×. The mono delta vs the
old 0.08s row is NOT the correctness train's cost — measured directly: a
mono binary built at the pre-train commit (3c4dde8) medians 0.0923s vs
0.0916s at #109's HEAD (n=5 each, same box, statistically identical) —
so the difference from 0.08s is the pin/measurement conditions of the
original row, and the mono ratio at this pin is ~14.9×.

The honest reading: **genericity is where the VM's overhead lives, so keeping
it boxed keeps most of that overhead.** In the verbatim module every byte goes
through `aot_call_name` (env lookup by name → builtin dispatch) for
`buf_get`/`char_at`/`ord`, and the CRC table is an env-stored list indexed
through boxed `aot_index_get` — the AOT wins only the bytecode dispatch,
hence ~3×. The monomorphic variant is the same algorithm with types the
specializer can see (buffer param, buffer table, integer counters) and lands
at ~15× — the specialization ladder above is the multiplier, the generic
class is the **coverage**: real polymorphic library code now compiles at all
(it used to throw at build time), and byte-exactness is preserved either way.
The next envelope lever, when a consumer needs it, is monomorphization by
call-site signature rather than widening to `Value*`.

## spec_audit: replayable profile-guided specialization audit (#65)

HotSpot/.NET PGO optimizes against ephemeral, unauditable samples. Here the
profile is an **EIGS_TRACE tape** — byte-exact, replayable, committable — and
the audit closes the loop between runtime evidence and the AOT's
greatest-fixpoint inference:

```bash
EIGS_TRACE=run.tape eigenscript prog.eigs > /dev/null          # the profile
eigenscript compile.eigs prog.eigs --dump-inference > inf.dump  # the verdicts
eigenscript tools/spec_audit.eigs run.tape inf.dump             # the join
```

`--dump-inference` prints one deterministic record per name (scope, role,
inferred storage kind as the assign path actually dispatches it,
first-assignment line). "As the assign path actually dispatches it" is a
claim the dump has to keep earning: after #126 made the observer gate
PER NAME, three of its sites still read the whole-program `g_observed`
flag and reported `observed-env` for names the emitter had given plain C
doubles. They now call `obs_name`, the emitter's own predicate, and
`test/dump_inference_gate.sh` (a tier of `test/run.sh`) joins the dump
against the C of the same transpile so the two cannot drift apart again
unnoticed; its header states which record fields it adjudicates. The audit joins those against the tape's
`A <stream> name=value` records and ranks by assign count: **MISSED** = inference
boxed it, the tape proves every value was numeric (a specialization the
compiler left on the table); OKBOXED / CONFIRMED / AMBIG / BLIND keep the
report honest (tape `A` records carry locals name-only, so cross-scope
counts aggregate — stability verdicts survive that, attribution doesn't).
Same tape + same dump → byte-identical report.

First evidence set (checksum + the tN corpus): the dominant missed class was
the **for-in boxing cascade** (boxed loop var demotes every accumulator that
reads it), and the top-ranked site was checksum `crc32`'s `c` — 2324 traced
assigns, all numeric, boxed — exactly the variable behind the generic/
monomorphic gap above.

**Follow-on: the last MISSED class fell too.** For-in loop vars over
provably-numeric iterables (range / buffer / numeric list literal) now bind
C doubles instead of env slots. A question about another name, or anywhere
else in the program, doesn't change that (F-OURO-48). Function scope keeps
the VM's post-loop slot semantics, module scope mirrors the VM's loop-scoped
binding: a read after the loop raises 'undefined variable', as there.
Measured n=5: a 2M-iteration module for-in accumulator went 0.75s → 0.55s
(−27%, byte-exact). F-OURO-30 has the full story.

**The loop closed (#65 done).** The fix is the **numeric-or-raise rule**:
ops the VM defines only for numbers (`- * / % & | ^ << >>`) make an
expression numeric REGARDLESS of operand classification (the VM raises on a
non-number, so the AOT's boxed reads go through `aot_num_ck` — loud exactly
where the VM raises, never a silent 0.0); `+` is numeric when either side
provably is (str+str still concatenates); numeric `and`/`or` return the
operand with short-circuit. Re-audit: the probe reports **0 missed**, every
demoted accumulator across the corpus is rescued, and the only remaining
MISSED class is the for-in loop var itself (env-boxed by design — the next
lever, cleanly isolated by the audit). Measured n=5: verbatim checksum
2.70s → **2.14s** (−21%, byte-identical), ~2.5× over the VM.

## Observer system (the founding feature)

EigenScript tracks selected bindings in per-slot windows. Bare predicates (`converged`, `stable`,
`improving`, `oscillating`, `diverging`, `equilibrium`, `chaotic`) read the last-observed
variable's slot. This is fundamentally at odds with the AOT's unboxing: a `double`
in a register has no slot, so it can't be observed. The resolution: a numeric
variable that a question can reach is **kept in the env** (boxed), and its
assignments run through the runtime observer — `aot_observe_num`
mirrors the VM's `OBSERVE_NAME_POST` (store → resolve slot → `observer_slot_update`
→ set the global last-observer), and `aot_predicate` mirrors `CASE(PREDICATE)`
(read the last-observer's slot → `observer_slot_<kind>`). Both call the *same*
runtime functions the VM uses, so the VM stays the byte-exact oracle. The other
variables of such a program stay C numbers.

**What a question costs.** `converged of x` observes `x` alone. A bare `converged`
asks about whichever variable was assigned last, so every assignment of the
function is observed, and so is every function from which such a question can be
asked, directly or through a call; a function that makes closures counts as one.
The others aren't observed: when they assign something they only forget the last
one (`find_last_askers`, #455). An observed store looks its variable up by name,
which the VM doesn't do (#510). Instructions for one pass of a loop with
`x is x * 0.9999` and `steps is steps + 1`:

| | compiled | VM (v0.49.0) |
|---|---|---|
| in a function, no question | 47 | 910 |
| in a function, `converged of x` after the loop | 1,140 | 1,153 |
| in a function, bare `converged` after the loop | 2,486 | 1,418 |
| top level, no question | 380 | 1,007 |
| top level, bare `converged` after the loop | 2,556 | 1,622 |

So ask about a named variable where you can, and keep a hot loop in a function
that nothing asks about. `call_budget.txt` has rows for three of the loops
(`test/cost/asks_named.eigs`, `asks_last.eigs`, `module_loop.eigs`).

`t27_observer` (a diverging trajectory) and `t28_observer_conv` (converging) match
the VM byte-for-byte. This is **slice 1** — the bare predicates over observed
numeric assignments.

`break` / `continue` are emitted (they map straight to C — the recognizers bail
on their loop shapes, so they land in the scalar `while`).

**Observer-loop halting.** A `loop while` whose condition asks a bare predicate
stops after 100 passes in a row in which the last observed variable didn't
change, even while the condition still holds. A condition about a named variable
(`converged of x`) doesn't do that (`eigen_asks_last`, #486). The passes are
counted per call (#496). After each pass the emitted loop calls `aot_loop_step`,
which uses the runtime's own `eigs_loop_stall_step`, so the loop stops at the
same pass as in the VM: `loop while not diverging` over a constant stops at
`steps=100` (`t31_observer_stall`, `t1000_quiet_loops`).

`report of x` — the most-specific predicate of x's slot, as a string — is
recognized (`aot_report` mirrors `CASE(REPORT_NAME)`: resolve the slot →
`observer_slot_report`, else `"equilibrium"`). A program using `report` is marked
observed even without a bare predicate (the query selects x, so x's
trajectory must be tracked); `t32_report` matches the VM byte-for-byte.

**Temporal interrogatives** read the trace tape, a *different* subsystem from the
observer slots. `prev of x` (previous value) and `what is x at L` (value bound at
source line L) are slice 1. The runtime keeps a per-name previous value + (line,
value) history **independent of the env** — so temporal vars stay *unboxed* —
stamping each entry with `g_trace_current_line`, which the emitter sets per
source line (mirroring `OP_LINE`). Only names that something asks about are kept:
`main` announces the program's own questions when it starts, a loaded or imported
file and `eval` text announce theirs when they run (F-OURO-51). The query is polymorphic
— a number on a hit, `null` on a miss (unknown name / no assignment at-or-before
the line) — so `aot_prev_val` / `aot_query_at_val` return a `Value` through the
boxed path (`t33_temporal`, incl. `null` misses, matches the VM byte-for-byte).

**Slice 2** — `where/why/how is x at L` — joins the two subsystems: it needs the
observer *snapshot* (entropy/dH) captured at each assignment, so the var must be
observed (env-boxed, slot-tracked) *and* `g_trace_obs_hist` on. So a where/why/how
program forces `g_observed`, and `aot_observe_num` (after `aot_trace_assign`
creates the line's history entry — order matters) stamps the slot's entropy/dH
onto it via `trace_record_obs`, exactly like `OBSERVE_NAME_POST`. `when is x at L`
(assignment count) also works. `who is x at L` (the binding *name*, a string)
completes the set: the interrogate result routes through `slot_to_value` (like
the VM's `INTERROGATE_NAMED_AT`) rather than assuming a double, so it's
polymorphic — number, string (`who`), or `null` on a miss. `t34_temporal_obs`
(where/why/how/when) and `t35_who` (who + what) match the VM byte-for-byte.
`prev of x at L` parses now too — the frontend's `prev` form was missing the
optional `at <line>` the C grammar allows (it's just `prev` with a line, kind 6
with an `at`), fixed in the self-hosting frontend (byte-exact vs C; bootstrap
holds) so both the ouroboros compiler and the AOT accept it (`t36_prev_at`).
Every temporal interrogative form now compiles.

## Real observer code (dynamics/life.eigs) — byte-exact end to end

The observer/temporal *primitives* above were always byte-exact (t27–t36), but a
[dynamics assessment](../FINDINGS.md) found the AOT was a numeric/buffer **subset
compiler**: real observer code, built from those primitives via strings, lists,
functions, `for`-loops, and observed function-locals, didn't compile. That's no
longer true. `dynamics/life.eigs` — Conway's Life, where scalar `report of
population` *can't* tell a blinker from a block but the temporal signature history
can — now AOT-compiles and runs **byte-identical to the VM, end to end.**

Seven gaps closed it, one byte-exact PR each, with `life.eigs` as the
forcing-function oracle (each fix advanced it exactly one gap): value-context
`not`/`and`/`or` (short-circuit, returns the operand); list/string locals,
returns & `append`; value-context indexing (`aot_index_get`, negative + bounds);
the `unobserved:` block; `for var in iter`; strings/f-strings; and **observed
functions**. The last is the architectural one — observation is now detected
**per function** (a non-observing function emits unboxed C even inside an observed
program — correct *and* faster), with an observing function's params seeded into
the env at entry. Its debugging cascade (segfault → infinite loop → `e-310`
garbage → byte-exact) is recorded as **F-OURO-17**; the emitted env was renamed
`g → __eigs_g` (a user var named `g` had shadowed it), and only buffer-*returning*
functions are buffer-producing (a list return was being indexed as a `double[]`).

`t37`–`t44` pin these. The AOT is still a deliberate subset, but the boundary is
no longer "real observer code." Observing functions can call each other, recurse
and run on threads since each call keeps its observed variables to itself
(F-OURO-48).

## Slices

1. **DONE** — literals, arithmetic + comparison, module-level `x is expr`,
   single-arg named calls (`print of ...`), `if/else`, `loop while`.
   Parity-verified vs the VM (`test/run.sh`).
2. **numeric functions DONE** — a parameter, result or variable that only ever
   holds integers is an `int64_t`, one that only holds floats a `double`, with
   forward prototypes (recursion/mutual recursion). See *Functions over numbers*
   below.
3. **typed numeric buffers DONE** (checked path) — `buffer of N` / `zeros of N`
   become C `Value*`; element read/write via `aot_buf_get`/`aot_buf_set` (integer
   check + negative-index resolve + bounds), `len of buf` via `aot_buf_len`.
   Parity-verified (`test/t7_buffer`); the vectorized path landed too — see
   "Vectorization vs no-NaN/Inf" below.
4. **observer + temporal DONE** — predicates, `report`, observer-loop stall-check,
   `prev`/`what`/`who`/`when`/`where`/`why`/`how` (`t27`–`t36`). See the Observer
   section above.
5. **type specialization** — numeric-scalar spike **DONE** (see Speed below, ~64×).
6. **flat-buffer tensors DONE** — shaped `VAL_BUFFER` (EigenScript #275) + an AOT
   zero-copy view; the matmul/reductions path. See "Flat-buffer tensor arc" above.
7. **value layer + real observer code DONE** — lists/strings/dicts as values
   (locals, returns, indexing, `append`), value-context `not`/`and`/`or`,
   `for var in iter`, the `unobserved:` block, and per-function observation, so a
   complete real observer program (`dynamics/life.eigs`) compiles byte-exact
   (`t37`–`t44`). See "Real observer code" above.

## Vectorization vs no-NaN/Inf (a forge-the-language finding)

The big remaining multiple is SIMD vectorization of element-wise numeric array
loops (`out[i] = f(in[i])`) — the shape of transformer matmuls, physics solvers,
neural nets. But `num_guard` (which enforces EigenScript's no-NaN/Inf guarantee
on every numeric op) **blocks auto-vectorization**, and this holds across every
*sound* formulation tested (gcc `-O3 -march=native`, compute-bound element-wise
map, real semantics):

| guard | vs raw | vectorized? |
|---|---|---|
| branchy `if(x!=x)…` | ~3.4× slower | no |
| branchless ternary | ~3.7× slower | no (gcc re-introduces branches) |
| clamp-only `fmin/fmax` | ~8.8× slower | no (IEEE NaN semantics block `minsd`) |
| **raw (no guard)** | **1.0× (baseline)** | **yes — packed SIMD** |

Only fully-raw vectorizes — and raw is **unsound** (admits NaN/Inf, diverging
from the VM). `-ffast-math` would let the clamp vectorize, but it *is* dropping
the no-NaN/Inf guarantee. So the vectorization win looked like it required
*relaxing* no-NaN/Inf.

**Resolved — it doesn't.** The guarantee is *observable behavior* (the compiler
"as-if" rule), not a per-op branch. The first answer was a branch-free packed guard
with the effect of `num_guard`: `bench/simd_guard.c` and `DESIGN_no_nan_simd.md`
tell that story. Since then the VM keeps infinite and NaN results as IEEE defines
them and notes them for `math_flags`; with `EIGS_STRICT=1` the operation raises. So
a clamp has nothing to do any more. A packed loop (see *Packed loops* above) adds up
`x - x` over the floats that it makes, which is 0 as long as all of them are finite,
and leaves the group to the ordinary loop if it isn't.

## Functions over numbers

`find_kinds` works out from the whole program what each parameter, result and
variable can hold: integers, floats, a buffer, a byte_buffer or anything
(F-OURO-54). Only integers make an `int64_t`, only floats a `double`, and the
rest is a `Value*`. In `test/t1083_number_prototypes`:

| function | its C |
|---|---|
| `fib`, called with integers | `static int64_t (eig_fib)(int64_t eig_n);` |
| `ffib`, called with floats | `static double (eig_ffib)(double eig_x);` |
| `scan`, called with a buffer, an integer and a float | `static int64_t (eig_scan)(Value* eig_xs, int64_t eig_n, double eig_g);` |
| `both`, called with `1` and with `0.5` | `static Value* (eig_both)(Value* eig_a);` |

An operator on two of them is C arithmetic with the VM's rules: an integer that
doesn't fit raises, `//` and `%` round down, and an integer is compared with a
float exactly. A `for` over a `range`, over a list of numbers written in the
program or over a buffer counts in C and doesn't build the list. What comes out
of a box is checked on the way into a C variable, so a wrong kind would stop the
program with an internal error and never give a wrong number.

These stay boxed: the variables at the program's top level, except loop variables
and simple counters (so put a hot loop in a function); the parameters of a
function that is also used as a value, of a nested function and of a lambda;
variables that a nested function shares, that interpreted code or another file
can reach, or that the program observes; and everything read from a list or a
dict. `--dump-inference` prints what each variable became.

`fib(32)` runs **~37× over the VM**. `call_budget.txt` declares what a call, a
scan of a buffer, a `range` loop and a call of a function that could run `eval`
text cost in instructions, and `test/call_cost.py` checks it.

**Buffer params.** Kernels such as `scale(out, src, k)` in `test/t15_buffunc`
receive their buffers as `Value*`. `k` is a C number when every call passes the
same kind of number, and stays boxed otherwise. A packed loop reads a boxed factor
once, before its first pass (`test/t647_rowmap_offsets`).

**Buffer-returning functions + local buffers.** A function may create a local
buffer (`g` is now a file-global `Env*`) and return it — the return type is
inferred `Value*` when the body returns a buffer. So `define make_range(m) as:
out is zeros of m; loop … out[i] is i*i …; return out` compiles to
`static Value* make_range(double)` whose fill **vectorizes**, and the caller
recognizes `sq is make_range of n` as a buffer. `test/t16_bufret`. (Note: call
with `f of x`, not `f(x)` — EigenScript has no paren-call syntax.)

**Module-global reads.** Module-level numeric scalars and buffers are emitted as
**file-scope** `static` vars (not `main` locals), so functions can read them — a
global constant `DT`, a global buffer `G`. A function's params/locals shadow
same-named globals; an assignment to a global name updates the file-global.
`test/t17_globals`. Limits: mixed numeric/buffer returns in one function aren't
type-checked. A `local` with the name of a module global is a C variable with a
name of its own, and so is a variable that a function assigns when only another
file binds the name at module level (F-OURO-49, `test/t1005`–`t1007`). If the
`local` may not have run when the name is used, the name is looked up at run time
(F-OURO-35, `test/t79`). That is refused for a buffer and for a number that is
a C variable, as with `DT is 0.5` (integers aren't).

## Neighbor indexing / stencils

`out[i] is xs[i] - xs[i - 1]`, or a blur: such reads can leave the buffer at the
ends, where a negative index counts from the back and a high one raises. A packed
loop asks for each group whether all its indexes lie inside, so the inner part runs
in lanes and the ordinary loop does the passes at the ends (`test/t13_stencil`,
`test/t14_binop_bound`). `xs[i] is xs[i - 1] + 1` isn't packed: a pass would need
what the one before it has stored (`test/t140_vec_carried_dep`).

## Speed: the specialization spike landed (~64×)

Numeric-scalar specialization is implemented (greatest-fixpoint inference:
assume numeric, demote on evidence). A variable proven to always hold a number
becomes a native C `double` — no `Value`, no env, no refcount; numbers are boxed
only at boundaries (calls, non-numeric contexts).

Measured on a 3M-iteration counting loop (`s += i`), this dev box, JIT-on VM:

| | wall (3M) | iterations/sec |
|---|---|---|
| VM (JIT) | ~1.00s | ~3.1M |
| AOT boxed (slice 1) | ~1.30s | ~2.3M |
| **AOT specialized** | **~0.022s** | **~213M** |

**~64× per-iteration** over the JIT'd VM (~45× on total wall incl. startup) —
right on the ~68× native gap. Output is byte-identical to the VM (the oracle
held). The win is **real native iteration**, verified two ways:

- It **scales linearly** with N (3M→30M: loop time 0.015s→0.141s, 9.4× for 10×
  iterations) — a closed-formed loop would stay flat.
- The **disassembly is a real loop**: `addsd` (native double add) + `ucomisd/jp`
  (`num_guard`'s inlined NaN check) per op.

The specialized loop:

```c
double i = 0, s = 0;
while (i < 3000000) { s = num_guard(s + i); i = num_guard(i + 1); }
print(make_num(s));   /* box only at the boundary */
```

The boxed path (slice 1) stays as the fallback for anything not provably
numeric, and the differential harness lets specialization stay aggressive
without risking correctness.

## `num_guard` elision (bounded-induction analysis)

EigenScript has no NaN/Inf, so every arithmetic result routes through
`num_guard`. A sound interval analysis proves which variables stay in a safe
integer range and emits their `+`/`-` updates **raw** (no guard): a loop counter
bounded by a literal condition (`i < B`, `B ≤ 1e7`), and accumulators whose
per-iteration delta is just the counter or a small constant (never compounding
like `s+s`, never a fractional step that inflates the trip count). The bench
loop becomes pure native C:

```c
while (i < 3000000) { s = (s + i); i = (i + 1); }
```

Soundness is verified by the harness (`test/t5_compounding`, `t6_fracstep`):
anything the analysis can't prove falls back to `num_guard` and matches the VM.

**The scalar gain is marginal (~3% on the sum bench)** — gcc had already turned
the NaN check into a well-predicted branch that hides behind the loop's carried
dependency. The elision's real value is as **groundwork for vectorization**.
Measured (hand-written C with the real `num_guard`), guard → guard-free on an
element-wise loop `out[i] = f(in[i])` (no carried dependency):

| loop shape | speedup | why |
|---|---|---|
| scalar sequential (`s+=i`) | ~1.03× | branch hides behind dependency chain |
| element-wise, memory-bound | ~2× | branch removal; SIMD capped by RAM bandwidth |
| element-wise, compute-bound | **~4.2×** | full packed-SIMD (`mulpd`/`vfmadd231pd`) |

`num_guard`'s branches **block auto-vectorization**; the guard-free loop
vectorizes. That ~2–4× lands on element-wise numeric array loops — exactly the
portfolio's hot code (transformer matmuls, physics solvers, neural nets). Both
things that capture it landed: **typed numeric arrays/buffers** (slice 3, so
there are vectorizable loops to emit) and compiling the *generated* C at
**`-O3 -march=native`** (`build.sh`; the old `-O2` didn't auto-vectorize).
