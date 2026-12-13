# Self-contained dev/CI image for ouroboros.
#
# ouroboros is the self-hosting EigenScript compiler — written in EigenScript,
# run against the runtime. This image builds EigenScript at a pinned tag and
# puts it on PATH, so the tag below IS the version pin — bump EIGS_REF to move
# the runtime under the compiler.
#
# The same image backs Codespaces AND CI (.github/workflows/tests.yml runs the
# suite inside it via devcontainers/ci), so "green in my Codespace" and "green
# in CI" can't drift. Building from source (rather than FROM a published
# runtime image) keeps this working for a private repo with no cross-repo
# package-pull credentials.
FROM debian:stable-slim

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        git \
        python3 \
 && rm -rf /var/lib/apt/lists/*

# Build + install EigenScript at the pinned ref onto /usr/local (binary on
# PATH, stdlib at /usr/local/lib/eigenscript — found relative to the binary).
# EIGS_REF may be a tag, branch, or commit SHA (fetched directly, so an
# immutable tag/SHA stays reproducible). The compilers mirror this release's
# call rule: a bare literal list after 'of' is always an argument list at every
# count (#405, v0.27.0), parens still pass one argument (#355, v0.24.0); plus
# statement terminator (#326), full-postfix prev/at + question-word fallbacks
# (#328), out-of-range OP_SET_LOCAL raises (#348), and integer-only hex
# lexed-not-strtod (v0.25.0). Bump this ARG and the frontend/codegen together
# (the deferred-mirror rule).
#
# v0.35.2: the release that fixes upstream #830 — #827 had narrowed assignment
# history to an armed-name set only src/compiler.c could populate, so the AOT
# (which emits C and never runs the bytecode compiler) got null from every
# `prev of` / `at`-qualified read. #832 re-based the filter on chunk
# provenance (EigsChunk.compiler_scanned) and made trace_assign the
# unconditional producer-facing entry point, which is what aot_rt.h already
# calls — so there is nothing to mirror on this side.
#
# v0.43.0 tag (stamp a6c50fb): three upstream changes this side mirrors (ouroboros#147).
# #1106 (EigenScript#1056): load_file/import resolve from the CONTAINING
# FILE's directory -> eigs_modules walk -> nearest eigs.json project root ->
# stdlib roots; the process cwd is no longer a step, which is what made the
# AOT's build-time splicing of literal load_file targets sound (the splicer
# now mirrors that chain statically). #1110 (EigenScript#1102): `report` and
# `report_value` are reserved observer forms -- parse error E005 as a binding
# or value or over a non-identifier operand -- mirrored in src/frontend.eigs
# (own token kind, every p_report_error arm) and pinned by test/run.sh's
# reject_one cases. #1113: embed observer gate default -- no mirror needed.
#
# v0.44.0: the mirrors land in the same PR as this bump (ouroboros#243/#262).
# EigenScript#1105: a function-scope `for` binder is loop-scoped and its
# owned value unwinds on exit. EigenScript#1057: module namespaces are live
# views, not import-time snapshots. EigenScript#1361: the strict default at
# every AOT-owned stand-in.
# EigenScript main at the #1647 merge (#1637, the boolean type): a distinct
# `bool` with `true`/`false` keywords; comparisons, `not` and predicate
# builtins return it; arithmetic, ordering and bool-vs-num ==/!= raise;
# OP_TRUE/OP_FALSE (95/96) appended; trace tape v6; the Value number member is
# data.num_ (read through VAL_NUM_RAW on a type-proven path). Released as
# v0.45.1 (v0.45.0 plus the #1661 use-after-free fix).
# v0.46.0 (#1665 arm D): list items and dict values are NaN-boxed EigsSlot
# storage read through src/container.h (numbers are immediates), and the
# bump arena (Value.arena, arena_mark/arena_reset) is removed.
# v0.48.0: back on a release tag after the temporary main-commit pin c5630ffb
# (ouroboros#309), which let ouroboros#308 mirror EigenScript#2108 (#1641, an
# unknown string escape is a lexer error) ahead of the tag; v0.48.0 contains it.
# The tag adds EigenScript#2150 (#2136): out-of-range index, slice and dispatch
# messages name the SUPPLIED value in `print of` spelling, not the clamped C
# int -- mirrored in aot_rt.h (aot_raise_index_range/aot_raise_slice_range,
# ouroboros#334).
# Pin the integer/float runtime, byte and scalar escapes (#2861), and strict
# UTF-8 conversion and JSON encoding (#2862) from EigenScript.
# EigenScript#2906 checks hex magnitudes in the lexer and num (#2692).
# EigenScript#2423 checks the required argument count before function entry.
# EigenScript#2935 accepts the first default slot in bytecode descriptors.
ARG EIGS_REF=81a9e3ade15a802f56b2354a09986167c4c6964d
RUN mkdir -p /opt/eigenscript-src && cd /opt/eigenscript-src && git init -q \
 && git remote add origin https://github.com/InauguralSystems/EigenScript.git \
 && git fetch -q --depth 1 origin "${EIGS_REF}" && git checkout -q FETCH_HEAD \
 && make install PREFIX=/usr/local CC=gcc

# Keep the runtime SOURCE (not just the installed binary): the AOT toolchain
# (aot/build.sh) compiles a static lib from the runtime .c files and uses its
# headers, so the AOT harness can run in CI and in a Codespace. EIGS_DIR points
# build.sh at it; the on-PATH `eigenscript` binary (same ref) is the transpiler.
ENV EIGS_DIR=/opt/eigenscript-src

WORKDIR /workspaces/ouroboros
