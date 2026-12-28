#ifndef AOT_RT_H
#define AOT_RT_H
/* AOT runtime support (slice 1).
 *
 * Transpiled EigenScript calls the EXISTING runtime through this thin layer.
 * Discipline: OPERANDS ARE CONSUMED, RESULT IS OWNED — mirroring the stack VM
 * (pop operands, push result), so generated C is leak-clean by linear value
 * flow. Each aot_* op adopts its argument refs and returns one new ref.
 *
 * The handful of ops inlined in vm.c's dispatch loop (arith/compare) are
 * mirrored here so the VM hot path stays untouched and the VM remains the
 * differential oracle. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE      /* pthread_setattr_default_np */
#endif
#include "eigs_embed.h"
#include "builtins_internal.h"
#include "eigenscript.h"
#include "value_slot.h"
#include "trace.h"
#include "vm.h"          /* round 144, #191: g_vm.current_line for VM-running builtins */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>      /* round 153: try/catch handlers */
#include <sys/mman.h>
#include <sys/resource.h>
/* A thread keeps the address of its current line, and no function runs on two
 * threads: gcc asks once per function. aot_boot comes before the first use. */
int *trace_current_line_addr(void) __attribute__((const));

/* ---- THE raw number readers ----
 * Numeric contexts that explicitly require a C double (buffers, tensors)
 * promote integers here. General operators keep the original kind and go
 * through eigs_op_binary/unary. No other AOT code reads a payload directly. */
static void __attribute__((noinline, cold, noreturn)) aot_unproven_number(const char *what, int type) {
    fprintf(stderr, "AOT internal error: %s read as a number holds type %d\n", what, type);
    exit(1);
}
/* The compiler has worked out that this value is an integer (a float). */
static inline int64_t aot_unbox_i64_owned(Value *v) {
    int64_t n;
    if (v && v->type == VAL_INT && !v->handle_kind) { n = VAL_I64_RAW(v); val_decref(v); return n; }
    aot_unproven_number("an integer", v ? (int)v->type : -1);
}
static inline double aot_unbox_f64_owned(Value *v) {
    double d;
    if (v && v->type == VAL_FLOAT) { d = VAL_F64_RAW(v); val_decref(v); return d; }
    aot_unproven_number("a float", v ? (int)v->type : -1);
}
static inline int aot_num_if(const Value *v, double *out) {
    if (v && v->type == VAL_FLOAT) { *out = VAL_F64_RAW(v); return 1; }
    if (v && v->type == VAL_INT) { *out = (double)VAL_I64_RAW(v); return 1; }
    return 0;
}
static inline double aot_num_proven(const Value *v) {
    double d;
    if (aot_num_if(v, &d)) return d;
    aot_unproven_number("a value", v ? (int)v->type : -1);
}
static inline void aot_num_put(Value *v, double d) {
    if (v && v->type == VAL_FLOAT) { VAL_F64_RAW(v) = d; return; }
    aot_unproven_number("a float store target", v ? (int)v->type : -1);
}

static inline int aot_int_pair(const Value *a, const Value *b, int64_t *x, int64_t *y) {
    if (a && a->type == VAL_INT && b && b->type == VAL_INT) { *x = VAL_I64_RAW(a); *y = VAL_I64_RAW(b); return 1; }
    return 0;
}
/* An integer for the result of an operator on `a`, an owned integer. Its box
 * will do if nobody else has it. A handle's box is marked as one: the result
 * is a plain number. */
static inline Value *aot_int_reuse(Value *a, int64_t n) {
    if (a->type == VAL_INT && !a->handle_kind && __atomic_load_n(&a->refcount, __ATOMIC_ACQUIRE) == 1) { VAL_I64_RAW(a) = n; return a; }
    val_decref(a);
    return make_int(n);
}

static inline void aot_num_init(Value *v, double d) { v->type = VAL_FLOAT; VAL_F64_RAW(v) = d; }
static inline int aot_slot_num_if(EigsSlot s, double *out) {
    if (slot_f64_value(s, out)) return 1;
    int64_t i;
    if (slot_int_value(s, &i)) { *out = (double)i; return 1; }
    return 0;
}
static inline double aot_slot_num_proven(EigsSlot s) {
    double d;
    if (aot_slot_num_if(s, &d)) return d;
    aot_unproven_number("a slot", -2);
}
#undef VAL_F64_RAW
#undef VAL_I64_RAW
#undef SLOT_F64_RAW
#define VAL_F64_RAW(v) aot_raw_number_read_outside_the_reader_block
#define VAL_I64_RAW(v) aot_raw_number_read_outside_the_reader_block
#define SLOT_F64_RAW(s) aot_raw_number_read_outside_the_reader_block
#define f64_ aot_raw_float_member_outside_the_reader_block
#define i64_ aot_raw_int_member_outside_the_reader_block
#define d_   aot_raw_slot_member_outside_the_reader_block
/* ---- end of the raw number readers ---- */

/* ---- errors, and the calls that are running (#103, #482, #504) -----------
 * The runtime's rt_error records an error and returns. Compiled code then goes
 * to aot_error_exit, which jumps to the innermost handler: a `try` of compiled
 * code, or the end of the AotCallback through which the interpreter called it,
 * where the error is the interpreter's again. An error that nothing catches is
 * reported right there, as in the VM, and ends the program with exit code 1.
 *
 * Owned temporaries that are live at the jump are leaked (#444). A function
 * whose body contains a `try` is compiled at -O0 (an attribute on its
 * signature), so that its C locals keep their values across the longjmp, which
 * the C standard guarantees only for volatile ones.
 *
 * The VM lists the running calls in g_vm.frames, compiled code lists its own
 * in aot_error_frames, and the two share one numbering: a compiled function
 * that interpreted code calls gets the number after its caller's
 * (aot_run_callback), and compiled code that enters the interpreter fills in
 * its own calls there first (aot_frames_enter). So the VM knows every running
 * call. The calls of an error, the report, the folder in which `load_file`
 * starts and the limit on nested calls are its own work, and right. */
enum { AOT_TRY_MAX = 64 };
enum { AOT_FRAMES_MAX = VM_DEFAULT_FRAMES };
struct AotHandler;
/* A source file, as the VM knows it. `load_file` and `import` in its code
 * start in `folder`. NULL is the folder of the program. */
#define AOT_SOURCE(path, folder) {.refcount = 1 << 28, .text = "", .file = path, .resolve_dir = folder}
static EigsSrcBuf aot_no_source = AOT_SOURCE("<embed>", NULL);
/* `listed`: g_vm.frames has this call, and all that it was called from
 * (aot_frames_enter). */
typedef struct AotErrorFrame {
    const char *name; EigsSrcBuf *src; int line, listed; Env *module;
#ifdef AOT_TEXT_CHECKS
    struct AotHandler *texts;           /* of a function that can run a text */
#endif
} AotErrorFrame;
/* Native call frames, catch targets and cleanup records point into the
 * running worker's C stack. Each spawned worker owns its unwind state. */
static _Thread_local AotErrorFrame aot_error_frames[AOT_FRAMES_MAX];
static _Thread_local int aot_error_frame_n = 0;
static inline const char *aot_current_file(void) {
    return aot_error_frame_n ? aot_error_frames[aot_error_frame_n - 1].src->file : "<embed>";
}
/* Where code that the running function gives to the interpreter starts to look
 * for names. An odd address is an AotHandler's: see aot_text_home. */
static Env *aot_text_home(struct AotHandler *h);
static inline Env *aot_code_env(void) {
    Env *module = aot_error_frame_n ? aot_error_frames[aot_error_frame_n - 1].module : NULL;
    if ((uintptr_t)module & 1) return aot_text_home((struct AotHandler *)((uintptr_t)module - 1));
    return module ? module : g_global_env;
}
/* Goes before a call that doesn't return, in functions that are inlined. gcc
 * joins such calls into one block, and there it takes the variables of every
 * place that leads to it to be in use at once. None of them share stack space
 * then, and deep recursion runs out of it (#466). It joins no asm statements. */
#define AOT_APART() __asm__ volatile("")
#if defined(__GNUC__) && defined(__x86_64__)
register uintptr_t aot_stack_pointer __asm__("rsp");
#else
#define aot_stack_pointer ((uintptr_t)__builtin_frame_address(0))
#endif
/* The limit is the VM's default one, which counts the program's own code too.
 * The C stack can run out first, with frames bigger than aot_deep_stacks makes
 * room for or less room than it asks for. So a recursive program
 * (AOT_RECURSES) looks at that as well: aot_stack_floor is the lowest address
 * at which a call may start, 0 if it isn't known. Like on the VM, the error
 * belongs to the caller. */
static _Thread_local uintptr_t aot_stack_floor = 0;
static void aot_depth_overflow(void);
static void aot_enter_scope(const char *name, EigsSrcBuf *src, Env *module) {
    if (__builtin_expect(aot_error_frame_n == AOT_FRAMES_MAX, 0)) { AOT_APART(); aot_depth_overflow(); }
#ifdef AOT_RECURSES
    if (__builtin_expect(aot_stack_pointer < aot_stack_floor, 0)) { AOT_APART(); aot_depth_overflow(); }
#endif
    aot_error_frames[aot_error_frame_n++] = (AotErrorFrame){name, src, g_trace_current_line, 0, module};
}
static void aot_frame_enter(const char *name, EigsSrcBuf *src) { aot_enter_scope(name, src, NULL); }
static void aot_frame_leave(int *unused) { (void)unused; if (aot_error_frame_n > 0) aot_error_frame_n--; }
/* The line that the list of calls gives for this one while it is waiting for another. */
static inline void aot_waits_at(int line) {
    if (aot_error_frame_n > 0) aot_error_frames[aot_error_frame_n - 1].line = line;
}
static void aot_set_line(int line) {
    g_trace_current_line = line;
    aot_waits_at(line);
}
/* A call whose arguments have left another line than that of its `of`, `line`. An
 * error in the call itself names the line they left. */
#define AOT_CALLED_AT(line, call) ({                                        \
    aot_waits_at(line);                                                     \
    __auto_type _aot_ca_result = (call);                                    \
    aot_waits_at(g_trace_current_line);                                     \
    _aot_ca_result;                                                         \
})

/* Match the VM's OP_BINARY_LINE / OP_BINARY_LINE_END pair: operands are
 * evaluated by the caller first, then only the operator itself is filed at
 * its token line.  A raise leaves that line installed; success restores the
 * enclosing expression's line. */
#define AOT_BINARY_LINE(line, restore_line, expr) ({                                      \
    int _aot_bl_prev = g_trace_current_line; int _aot_bl_stmt = __aot_ln;                \
    aot_set_line(line);                                                     \
    __auto_type _aot_bl_result = (expr);                                    \
    int _aot_bl_restore = g_trace_enabled ? _aot_bl_stmt : _aot_bl_prev;     \
    aot_set_line(_aot_bl_restore);                                          \
    __aot_ln = _aot_bl_restore;                                               \
    _aot_bl_result;                                                         \
})
#define AOT_RESTORE_LINE(line, expr) ({                                     \
    __auto_type _aot_rl_result = (expr);                                    \
    aot_set_line(line);                                                     \
    __aot_ln = (line);                                                       \
    _aot_rl_result;                                                         \
})
typedef struct AotErrorSilence {
    VM *saved_vm;
    int frame_count;
    int current_line;
} AotErrorSilence;
/* (round 171, #204 half 2) STATEMENT-SCOPED TEMPORARIES. An owned Value
 * built for a compiled callee's borrowed parameter -- a call result, a
 * literal, an element or field the emitter could not prove borrowable --
 * is pushed here and released when the statement that built it ends (or
 * when a loop condition has been tested, or before a return's value is
 * handed back). The callee stores what it keeps with its own incref, so
 * the release is exact. Before this the temporary was simply never
 * released: a refcount that only grew, invisible to RSS, LSan and the
 * leak tier. An error skips the end of the statements that it leaves, so
 * aot_error_exit releases what they have pushed. */
static __thread Value **aot_tmp_v = NULL; static __thread int aot_tmp_n = 0, aot_tmp_cap = 0;
static inline Value *aot_tmp(Value *v) {
    if (aot_tmp_n == aot_tmp_cap) {
        aot_tmp_cap = aot_tmp_cap ? aot_tmp_cap * 2 : 16;
        aot_tmp_v = (Value **)xrealloc(aot_tmp_v, (size_t)aot_tmp_cap * sizeof(Value *));
    }
    aot_tmp_v[aot_tmp_n++] = v;
    return v;
}
static inline void aot_tmp_drain(void) {
    while (aot_tmp_n > 0) { Value *v = aot_tmp_v[--aot_tmp_n]; if (v) val_decref(v); }
}
static inline int aot_tmp_mark(void) { return aot_tmp_n; }
static inline void aot_tmp_free(void) {
    if (aot_tmp_n) return;
    free(aot_tmp_v);
    aot_tmp_v = NULL;
    aot_tmp_cap = 0;
}
static __attribute__((noinline)) void aot_tmp_drain_slow(int m) {
    while (aot_tmp_n > m) { Value *v = aot_tmp_v[--aot_tmp_n]; if (v) val_decref(v); }
}
/* The common statement pushed nothing: one compare, inline. */
static inline __attribute__((always_inline)) void aot_tmp_drain_to(int m) {
    if (__builtin_expect(aot_tmp_n > m, 0)) aot_tmp_drain_slow(m);
}
/* Kept here rather than in the function that has the `try`: that one is
 * compiled at -O0, where no two buffers share stack space, and recursion runs
 * out of stack much sooner (#466). */
static _Thread_local jmp_buf aot_try_bufs[AOT_TRY_MAX];
static _Thread_local int aot_try_frame_n[AOT_TRY_MAX];
static _Thread_local int aot_try_unobs_depth[AOT_TRY_MAX];
static _Thread_local int aot_try_tmp_n[AOT_TRY_MAX];
static _Thread_local int aot_try_n = 0;
/* Stack records own boxed references that span a potentially raising step,
 * including loop binders and the left operand of a binary operation.
 * Dispose before longjmp, while the registered stack slots are still live. */
typedef struct AotForOwned {
    struct AotForOwned *prev;
    int handler_depth;
    EigsSlot *slot;
    Value *saved;
} AotForOwned;
static _Thread_local AotForOwned *aot_for_owned_top = NULL;
/* The compiler defines these when the program needs them: AOT_CLOSURES for
 * nested functions and lambdas that capture something, AOT_ENV_OWNERS for
 * AotHandler and AotEnvSaved below. Without them gcc drops the code, so that
 * small programs build faster. */
#ifndef AOT_CLOSURES
#define AOT_CLOSURES 0
#endif
#ifndef AOT_ENV_OWNERS
#define AOT_ENV_OWNERS 0
#endif
/* The nested functions of one activation, loop iteration or catch body (see
 * "nested functions" below), owned through the same chain so that an error
 * passing by releases them too. The mark's address tags such an entry. */
typedef struct AotScope { AotForOwned own; Value *defs; } AotScope;
static EigsSlot aot_scope_mark;
static void aot_scope_end(Value *defs);
/* The body of a `catch` whose variable lives in an environment, because the
 * observer or `eval` text looks for it by name; or a call of a function that
 * runs such text, which can make names of its own. Until it ends, `eval`
 * starts from there (aot_call_vm_builtin). */
typedef struct AotHandler {
    AotForOwned own; Env *env, *outer; int frame;
    int defines;                        /* the call has defined a function */
    int nparams;                        /* of `params`, those of the call (aot_env_param) */
    const struct AotParam { const char *as; Value *value; } *params;
#ifdef AOT_TEXT_CHECKS
    const struct AotHidden *hidden;     /* what its texts don't find: see aot_eval */
    Env *vars;                          /* the environment of these, if they have one */
    const struct AotTextCall *call;     /* which is running one */
#endif
} AotHandler;
static EigsSlot aot_handler_mark;
/* A `for` over a variable that lives in an environment. own.saved is the value
 * it had, which comes back. */
typedef struct AotEnvSaved { AotForOwned own; Env *env; const char *name; } AotEnvSaved;
static EigsSlot aot_env_mark;
static void aot_env_owner_drop(AotForOwned *r);
/* The variables that a call, or a loop body with a scope of its own, keeps by
 * name (aot_call_env), in the same chain and for the same reason. */
typedef struct AotCallEnv { AotForOwned own; Env *env; } AotCallEnv;
static EigsSlot aot_call_env_mark;
static EigsSlot aot_text_call_mark;         /* for aot_text_call_keep */
static void aot_call_env_end(Env *e);
static inline void aot_for_owned_begin(AotForOwned *r, EigsSlot *slot, Value *saved) {
    *r = (AotForOwned){aot_for_owned_top, aot_try_n, slot, saved};
    aot_for_owned_top = r;
}
static inline void aot_for_owned_drop(void) {
    AotForOwned *r = aot_for_owned_top;
    aot_for_owned_top = r->prev;
    if (AOT_CLOSURES && r->slot == &aot_scope_mark) {
        AotScope *scope = (AotScope *)r;
        Value *defs = scope->defs;
        scope->defs = NULL;
        aot_scope_end(defs);
    } else if (AOT_ENV_OWNERS && (r->slot == &aot_handler_mark || r->slot == &aot_env_mark || r->slot == &aot_text_call_mark)) {
        aot_env_owner_drop(r);
    } else if (r->slot == &aot_call_env_mark) {
        aot_call_env_end(((AotCallEnv *)r)->env);
    } else if (r->slot) {
        slot_decref(*r->slot);
        *r->slot = r->saved ? slot_from_value(r->saved) : slot_null();
        r->saved = NULL;
    }
    val_decref(r->saved);
    r->prev = NULL; r->slot = NULL; r->saved = NULL;
}
static void __attribute__((noinline, cold, noreturn)) aot_owned_error(const char *what) {
    fprintf(stderr, "AOT loop ownership %s error\n", what);
    abort();
}
/* A macro, because it has to be inline everywhere, and at -O0 each parameter
 * of an inlined function takes stack space of its own. */
#define aot_for_owned_end(r) ({ \
    if (aot_for_owned_top != (r)) { AOT_APART(); aot_owned_error("order"); } \
    aot_for_owned_drop(); \
})
/* A parameter's default value. The callee made it, so the callee lets go of
 * it: when it returns, or when an error passes by (then the cleanup has
 * nothing left to do). */
static inline Value *aot_default(AotForOwned *r, Value *v) {
    aot_for_owned_begin(r, NULL, v);
    return v;
}
/* Cleanup attribute: does nothing when a return or an error got there first. */
static inline void aot_owned_close(AotForOwned *r) {
    if (r->slot || r->saved) aot_for_owned_end(r);
}
/* The variables of one call that are kept by name. No other thread sees them.
 * An environment takes several allocations, so a thread keeps a few for its
 * next calls (the VM: vm_park_call_env). */
#define AOT_SPARE_ENVS 4
static _Thread_local Env *aot_spare_envs[AOT_SPARE_ENVS];
static _Thread_local int aot_spare_env_n;
static Env *aot_call_env(void) {
    if (aot_spare_env_n) return aot_spare_envs[--aot_spare_env_n];
    Env *e = env_new(NULL);
    e->mt_shared = 0;
    return e;
}
static inline void aot_call_env_keep(AotCallEnv *c, Env *e) {
    c->env = e;
    aot_for_owned_begin(&c->own, &aot_call_env_mark, NULL);
}
/* The same for a block in the function. */
static inline Env *aot_block_env(AotCallEnv *c) {
    Env *e = aot_call_env();
    aot_call_env_keep(c, e);
    return e;
}
static inline void aot_block_env_close(AotCallEnv *c) { aot_owned_close(&c->own); }
/* Nothing but the call refers to it: no closure, on any thread, holds it
 * (aot_env_hold), and using it again needs no lock. */
static inline int aot_env_alone(Env *e) {
    if (!e) __builtin_unreachable();        /* gcc's warning says otherwise */
    return __atomic_load_n(&e->env_refcount, __ATOMIC_ACQUIRE) == 1 && !e->mt_shared;
}
static void aot_call_env_end(Env *e) {
    if (!aot_env_alone(e) || aot_spare_env_n == AOT_SPARE_ENVS || e->count > 32) { env_decref(e); return; }
    env_clear(e);
    observer_slot_reset_bounded(e, 40);
    aot_spare_envs[aot_spare_env_n++] = e;
}
static void aot_drop_spare_envs(void) {
    while (aot_spare_env_n) env_decref(aot_spare_envs[--aot_spare_env_n]);
}
/* The next pass of a loop body with a scope of its own starts afresh. */
static Env *aot_block_env_next(AotCallEnv *c) {
    if (!aot_env_alone(c->env)) {
        env_decref(c->env);
        c->env = aot_call_env();
    } else {
        env_clear(c->env);
        observer_slot_reset(c->env);
    }
    return c->env;
}
/* In the VM a closure holds the scope that made it, and a nested definition is
 * a cycle with its scope. So after the call a bare predicate can still ask
 * about the variable that was observed there last. A compiled closure holds
 * only what it uses. Where a predicate could tell (held_env in compile.eigs),
 * `by` gets a reference to `e` too: a function whose closure is `e`. */
static void aot_env_hold(Env *by, const char *as, Env *e) {
    if (env_has_local_unlocked(by, as)) return;
    env_mark_captured(e);
    env_set_local_owned(by, as, make_fn("", NULL, 0, e));
}
/* `inner` is a scope in `outer`. */
static inline Env *aot_env_within(Env *inner, Env *outer) {
    aot_env_hold(inner, "__aot_around", outer);
    return inner;
}
static inline void aot_env_defines(Env *e) { aot_env_hold(e, "__aot_defined", e); }
/* `v` is a parameter of the call whose scope is `e`, and a C variable there. If it
 * has a closure that holds `e`, or gets one, the two are a cycle in the VM. (The
 * implicit parameter of a function that doesn't use it is NULL.) */
static inline Env *aot_env_param(Env *e, const char *as, Value *v) {
    if (!v || (v->type != VAL_LIST && v->type != VAL_DICT && v->type != VAL_FN)) return e;
    if (env_has_local_unlocked(e, as)) return e;
    val_incref(v);
    env_set_local_owned(e, as, v);
    return e;
}
/* Such a parameter is held for the length of the call, as in the VM. The caller may
 * only lend it (emit_borrow_arg), and the function can drop what holds it. */
static inline Value *aot_param_ref(Value *v) {
    if (!v) return make_null();
    val_incref(v);
    return v;
}
/* The variable of a comprehension, whose scope is `e`, has this value now. */
static inline void aot_env_item(Env *e, EigsSlot item) {
    Value *v = slot_is_heap(item) ? slot_as_ptr(item) : NULL;
    if (v && v->type != VAL_LIST && v->type != VAL_DICT && v->type != VAL_FN) v = NULL;
    if (v) val_incref(v);
    else if (env_has_local_unlocked(e, "__aot_item")) v = make_null();
    if (v) env_set_local_owned(e, "__aot_item", v);
}
/* A closure's own environment only serves its forwarder, which finds all it
 * needs there, so its parent can be the scope. */
static inline Value *aot_closure_in(Env *e, Value *fn) {
    Env *own = fn->data.fn.closure, *before = own->parent;
    if (before == e) return fn;
    env_mark_captured(e);
    env_incref(e);
    own->parent = e;
    env_decref(before);
    return fn;
}
/* A call has assigned a variable that isn't observed, because nothing can ask
 * a bare predicate before the call returns. On the VM the predicate would then
 * be about a variable that is gone, and answers false. */
static inline void aot_last_gone(void) {
    if (g_unobserved_depth) return;
    g_last_obs_slot_env = NULL;
    g_last_obs_slot_idx = -1;
}
static inline void aot_value_close(Value **v) { val_decref(*v); }
static inline void aot_for_owned_drain_to(AotForOwned *mark) {
    while (aot_for_owned_top != mark) {
        if (!aot_for_owned_top) { AOT_APART(); aot_owned_error("frame"); }
        aot_for_owned_drop();
    }
}
static inline void aot_for_owned_unwind(int handler_depth) {
    while (aot_for_owned_top && aot_for_owned_top->handler_depth >= handler_depth)
        aot_for_owned_drop();
}

/* Runtime builtins own cleanup between a callback return and propagation of
 * its pending error. A callback must return across that ABI before a native
 * catch in the builtin's caller can take control. */
typedef struct AotCallback {
    struct AotCallback *prev;
    int single_list;
    jmp_buf handler;
    int try_depth;
    AotForOwned *loop_mark;
} AotCallback;
static _Thread_local AotCallback *aot_callback_top;

/* A loop that waits for a bare predicate stops after 100 quiet passes, in
 * which nothing changed. The VM counts them per call (vm_callframe_init): a
 * call starts at 0, but a function that a builtin runs, `eval` text and a
 * loaded file go on with the count of the call that they run in.
 *
 * Compiled code keeps the count of the running call in a C variable, _quiet.
 * g_loop_stall_count is only what the next callee starts with: 0, except
 * around a builtin that runs code. An error can leave it at something else, so
 * a handler sets it back to 0. */
static inline int aot_quiet_begin(void) {
    int count = g_loop_stall_count;
    g_loop_stall_count = 0;
    return count;
}
#define AOT_GOES_ON(...) ({                                                 \
    g_loop_stall_count = _quiet;                                            \
    __auto_type _aot_go_result = ({ __VA_ARGS__; });                        \
    g_loop_stall_count = 0;                                                 \
    _aot_go_result;                                                         \
})
/* The same for a callee that is only known now. */
#define AOT_MAY_GO_ON(fn, ...) ({                                           \
    if (aot_runs_code(fn)) g_loop_stall_count = _quiet;                     \
    __auto_type _aot_go_result = ({ __VA_ARGS__; });                        \
    g_loop_stall_count = 0;                                                 \
    _aot_go_result;                                                         \
})
/* EigenScript b8c610ea/9e6d1541: each while loop owns its counter.  The
 * exported runtime step still uses the publication global, so bracket it with
 * the loop's native counter; nested/called loops can no longer contaminate it.
 * `quiet` is NULL for a loop that no predicate can stop. */
static inline int aot_loop_step(Env *e, long long *counter, int *quiet) {
    long long saved = g_loop_iterations;
    g_loop_iterations = *counter;
    int stop;
    if (quiet) {
        g_loop_stall_count = *quiet;
        stop = eigs_loop_stall_step(e);
        *quiet = aot_quiet_begin();
    } else stop = eigs_loop_cap_step(e);
    *counter = g_loop_iterations;
    g_loop_iterations = saved;
    return stop;
}
static jmp_buf *aot_try_push(void) {
    if (aot_try_n >= AOT_TRY_MAX) { fprintf(stderr, "Error: 'try' nested more than %d deep\n", AOT_TRY_MAX); exit(1); }
    aot_try_frame_n[aot_try_n] = aot_error_frame_n;
    aot_try_unobs_depth[aot_try_n] = g_unobserved_depth;
    aot_try_tmp_n[aot_try_n] = aot_tmp_mark();
    return &aot_try_bufs[aot_try_n++];
}
static void aot_try_pop(void) { if (aot_try_n > 0) aot_try_n--; }
static void aot_try_pop_to(int n) { if (n >= 0 && n < aot_try_n) aot_try_n = n; }
/* What the handler gets. It is there since the error was raised. */
static Value *aot_take_error_value(void) {
    Value *v = g_error_value;
    g_error_value = NULL;
    return v ? v : make_null();
}
/* (#1361 r5/r6) Every AOT-owned raise names g_trace_current_line, the last
 * statement stamp, and so does a runtime builtin's raise (line 0 -> the
 * stamp). Code a call runs stamps that global too, so `(side of "B") +
 * (sqrt of (n - 5))` reported side's last line where the VM reports its
 * frame's line. The invariant: NO CALL MADE FROM COMPILED CODE CHANGES THE
 * LINE. Two mechanisms, one per kind of callee:
 *  - a direct call of a compiled function expands through AOT_RESTAMP (the
 *    emitter defines `eig_f(...)` as this macro beside every compiled
 *    function's prototype; the definitions spell `(eig_f)(`). Each emitted
 *    C function keeps its stamp in a local, __aot_ln (a constant after gcc's
 *    propagation), so the restore is one immediate store, dead and removed
 *    when the next statement's stamp follows it. A __wrap_* entry (a
 *    compiled function called by the runtime) sets __aot_ln from the line
 *    it was entered at and calls through the macro. LOAD-BEARING (#1361
 *    r8): the AOT_FOREIGN restore below runs only after the whole builtin
 *    returns, and a builtin can call a compiled callback and then raise on
 *    its own first (sort_by: "key function must return a number"). That
 *    raise reads this global, so without the __wrap_ restore it names the
 *    callback's last line (t370's cbsort rows; r7 removed it on the belief
 *    that AOT_FOREIGN subsumed it).
 *  - every other call leaves compiled code through this header: into the
 *    runtime (call_eigs_fn, a builtin's function pointer, a named builtin_*,
 *    which may run interpreted code -- eval, load_file's children,
 *    dispatch, sort_by, an eval-defined function) or through a shadow
 *    table's function pointer. Each of those call tokens sits inside
 *    AOT_FOREIGN, which saves the line before the call and writes it back
 *    after. aot/test/run.sh has gcc enumerate these calls (its call graph
 *    of this header) and fails on one outside AOT_FOREIGN (or on zero). */
#define AOT_FOREIGN(call) ({ const int __aot_fl = g_trace_current_line; __auto_type __aot_fr = (call); g_trace_current_line = __aot_fl; __aot_fr; })
/* #1637: every runtime builtin call passes the bool gate (eigs_bool_gate:
 * a bool where the builtin's declared policy takes none raises, and the
 * builtin is not called), exactly as the VM's eigs_call_builtin does. Spelled
 * here rather than calling that header inline so the indirect call sits
 * inside this file's AOT_FOREIGN, where test/run.sh's call-graph gate sees it. */
#define AOT_GATED_VM(fn, arg) (eigs_bool_gate((fn), (arg)) ? NULL : (fn)(arg))
#define AOT_GATED(fn, arg) ({ AotErrorSilence __es; aot_error_silence_begin(&__es); Value *__gr = AOT_GATED_VM(fn, arg); aot_error_silence_end(&__es); __gr; })
/* Any other call that can run code in the interpreter. If it raises an error
 * that nothing catches, it doesn't return. */
#define AOT_ENTERED(call) ({ AotErrorSilence __es; aot_frames_enter(&__es); Value *__er = (call); aot_frames_leave(&__es); __er; })
/* A builtin that can call `eval` or `load_file`, as in
 * `dispatch of [[eval], 0, text]`. */
#define AOT_FROM_HERE(call) ({ \
    Env *__outer = g_builtin_call_env; \
    if (AOT_SPAWNS) g_builtin_call_env = aot_code_env(); \
    Value *__here = (call); \
    if (AOT_SPAWNS) g_builtin_call_env = __outer; \
    __here; \
})
#define AOT_RESTAMP(call) ({ __auto_type __aot_r = (call); g_trace_current_line = __aot_ln; __aot_r; })
#define AOT_RESTAMP_V(call) ({ (call); g_trace_current_line = __aot_ln; })
/* ---- the VM's list of calls ---- */
/* Compiled code runs without a VM. A call into the runtime gives it one: 13 MB
 * of which a call touches a few pages, so it is mapped by the first such call
 * that a thread makes. `calls` stand in for the code of compiled functions. */
typedef struct AotVM { VM vm; EigsChunk calls[AOT_FRAMES_MAX]; } AotVM;
static __thread AotVM *aot_vm;
static pthread_key_t aot_vm_key;
static pthread_once_t aot_vm_once = PTHREAD_ONCE_INIT;
static void aot_vm_free(void *vm) { munmap(vm, sizeof(AotVM)); }
static void aot_vm_make_key(void) {
    if (pthread_key_create(&aot_vm_key, aot_vm_free) != 0) abort();
}
static __attribute__((noinline)) void aot_vm_alloc(void) {
    pthread_once(&aot_vm_once, aot_vm_make_key);
    void *vm = mmap(NULL, sizeof(AotVM), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (vm == MAP_FAILED || pthread_setspecific(aot_vm_key, vm) != 0) {
        fputs("AOT: out of memory\n", stderr);
        abort();
    }
    aot_vm = vm;
    aot_vm->vm.frame_capacity = VM_DEFAULT_FRAMES;      /* what vm_init does */
    aot_vm->vm.slot_capacity = VM_DEFAULT_SLOTS;
    if (!eigs_current->loop_exit_reason) eigs_current->loop_exit_reason = "normal";
}
static inline void aot_silence_open(AotErrorSilence *s) {
    s->saved_vm = eigs_current->vm;
    if (!eigs_current->vm) {
        if (__builtin_expect(!aot_vm, 0)) aot_vm_alloc();
        /* Only occupied stack and frame entries are live. Reinitializing
         * their full reserved capacity on every boxed operator is wasteful. */
        VM *vm = &aot_vm->vm;
        vm->sp = 0;
        vm->frame_count = 0;
        vm->execute_depth = 0;
        vm->current_line = 0;
        vm->binary_prev_line = 0;
        vm->binary_prev_trace_line = 0;
        vm->owner = eigs_current;
        eigs_current->vm = vm;
    }
    s->frame_count = g_vm.frame_count;
    s->current_line = g_vm.current_line;
}
/* The runtime is called, but nothing in the interpreter: one frame for the calls
 * of compiled functions, with a handler, so that an error is only recorded.
 * aot_settle_error completes it. */
static uint8_t aot_silence_code[1];
static EigsChunk aot_silence_chunk = {.name = "<module>", .code = aot_silence_code};
static inline void aot_silence_frame(CallFrame *f) {
    memset(f, 0, sizeof *f);
    f->chunk = &aot_silence_chunk;
    f->ip = aot_silence_code;
    f->try_count = 1;
}
static void aot_error_silence_begin(AotErrorSilence *s) {
    aot_silence_open(s);
    /* Runtime builtins have no source token and raise at line 0.  The VM
     * attributes those raises to its current bytecode line; the equivalent
     * AOT call site is the statement stamp. */
    g_vm.current_line = g_trace_current_line;
    if (g_vm.frame_count < VM_FRAMES_MAX) aot_silence_frame(&g_vm.frames[g_vm.frame_count++]);
}
static void aot_error_silence_end(const AotErrorSilence *s) {
    g_vm.frame_count = s->frame_count;
    g_vm.current_line = s->current_line;
    eigs_current->vm = s->saved_vm;
}
/* From here on the VM lists every running call. Those that interpreted code
 * was called from are there already (`from` of them), and so are calls that were
 * running the last time, except where a silence has used their place since: that
 * is at `from`. If the function that interpreted code calls hasn't started yet,
 * there is nothing to add. */
static uint8_t aot_call_code[2];
static void aot_list_call(int at) {
    AotErrorFrame *call = &aot_error_frames[at];
    EigsChunk *code = &aot_vm->calls[at];
    CallFrame *f = &g_vm.frames[at];
    memset(f, 0, sizeof *f);
    f->chunk = code;
    f->ip = aot_call_code + 1;
    f->bp = g_vm.sp;
    code->refcount = 1 << 28;
    code->name = (char *)call->name;
    code->src = call->src;
    code->code = aot_call_code;
    code->lines = &call->line;
    code->lines_len = 1;
    call->listed = 1;
}
static void aot_frames_enter(AotErrorSilence *s) {
    aot_silence_open(s);
    if (__builtin_expect(!aot_vm, 0)) aot_vm_alloc();
    int from = g_vm.frame_count, n = aot_error_frame_n, at = n;
#ifdef __SANITIZE_ADDRESS__
    if (from && g_vm.frames[from - 1].chunk == &aot_silence_chunk) {
        fputs("AOT: a silence is open where the running calls are listed\n", stderr);
        abort();
    }
#endif
    if (from >= n) return;
    while (at > from && !aot_error_frames[at - 1].listed) at--;
    for (int i = from; i < at && g_vm.frames[i].chunk != &aot_vm->calls[i]; i++) aot_list_call(i);
    for (; at < n; at++) aot_list_call(at);
#ifdef __SANITIZE_ADDRESS__
    for (int i = from; i < n; i++)
        if (g_vm.frames[i].chunk != &aot_vm->calls[i] || aot_vm->calls[i].name != aot_error_frames[i].name
            || aot_vm->calls[i].src != aot_error_frames[i].src || g_vm.frames[i].try_count) {
            fprintf(stderr, "AOT: call %d of %d isn't listed\n", i, n);
            abort();
        }
#endif
    g_vm.frame_count = n;
    /* One call has the handler for all of them, until aot_frames_end. The VM
     * looks for one from the top down (vm_error_has_handler). */
    g_vm.frames[n - 1].try_count = aot_try_n > 0;
    g_vm.current_line = g_trace_current_line;
}
static void aot_frames_end(const AotErrorSilence *s) {
    if (s->frame_count < aot_error_frame_n) g_vm.frames[aot_error_frame_n - 1].try_count = 0;
    aot_error_silence_end(s);
}
/* There is an error, and the VM lists every running call. If something catches
 * the error, make the value that its handler gets, as the calls end on the way
 * there. Otherwise report it, unless the interpreter has done so (`raised` is 0
 * for an error that comes out of it) or it is sandbox_run's. */
Value *vm_task_take_error(void);
static _Thread_local int aot_error_reported;            /* this worker ends */
/* An error that nothing catches on the main thread ends the program. Like the VM,
 * it waits for its workers first: they go on, and print, until they are done. */
static void aot_end_of_main(void) {
    handle_table_drain(eigs_current->state);
    exit(1);
}
static void aot_settle_error(int raised) {
    if (g_exit_requested) exit(g_exit_code);
    if (!g_error_file[0] || strcmp(g_error_file, "<native>") == 0) {
        snprintf(g_error_file, sizeof g_error_file, "%s", vm_current_file());
        if (snprintf(g_error_msg, sizeof g_error_msg, "Error %s:%d: %s", g_error_file, g_error_line, g_error_raw) < 0) abort();
    }
    if (vm_error_has_handler()) {
        if (!g_error_value) g_error_value = vm_task_take_error();
        return;
    }
    if (g_sandbox_active) return;
    if (raised || g_error_print_pending) {              /* vm_error_flush_pending */
        g_error_print_pending = 0;
        if (!vm_print_error_chain(stderr, g_error_value)) {
            fprintf(stderr, "%s\n", g_error_msg);
            vm_print_stack_trace(stderr);
        }
    }
    if (!value_owner()) aot_end_of_main();
    aot_error_reported = 1;
}
static void aot_frames_leave(const AotErrorSilence *s) {
    if (__builtin_expect(g_has_error, 0)) aot_settle_error(0);
    aot_frames_end(s);
}
static void aot_error_exit(void) {
    AotCallback *cb = aot_callback_top;
    if (!aot_error_reported) {
        AotErrorSilence s;
        aot_frames_enter(&s);
        aot_settle_error(1);
        aot_frames_end(&s);
    }
    if (cb && aot_try_n == cb->try_depth) {
        aot_for_owned_drain_to(cb->loop_mark);
        longjmp(cb->handler, 1);
    }
    aot_for_owned_unwind(aot_try_n);
    if (aot_try_n == 0) aot_end_of_main();
    /* No call into the runtime is open here: an error in a function that the
     * runtime has called goes to aot_run_callback, which returns to it. */
    aot_error_frame_n = aot_try_frame_n[aot_try_n - 1];
#ifdef AOT_TEXT_CHECKS
    if (aot_error_frame_n && aot_error_frames[aot_error_frame_n - 1].texts)
        aot_error_frames[aot_error_frame_n - 1].texts->call = NULL;
#endif
    g_unobserved_depth = aot_try_unobs_depth[aot_try_n - 1];
    aot_tmp_drain_to(aot_try_tmp_n[aot_try_n - 1]);
    longjmp(aot_try_bufs[aot_try_n - 1], 1);
}
static Value *aot_call_eigs_fn(Value *fn, Value *arg) {
    return AOT_FOREIGN(AOT_ENTERED(call_eigs_fn(fn, arg)));
}
#define aot_error_exit() do { AOT_APART(); aot_error_exit(); } while (0)
/* Painting the name blue: the macro's inner rt_error is the real function;
 * every call site in this header and in generated C dies cleanly after it. */
/* An error that ends with the number it got, written as the VM writes numbers:
 * "index must be an integer, got 1.9000000000000001". */
static void aot_got_float(const char *expected, double x) {
    rt_error_got_float(EK_VALUE, g_trace_current_line, expected, isnan(x) ? fabs(x) : x);
}
#define rt_error(...) do { AotErrorSilence __es; aot_error_silence_begin(&__es); rt_error(__VA_ARGS__); aot_error_silence_end(&__es); aot_error_exit(); } while (0)
#define aot_refuse_float(expected, x) do { AotErrorSilence __es; aot_error_silence_begin(&__es); aot_got_float(expected, x); aot_error_silence_end(&__es); aot_error_exit(); } while (0)

/* Validate a list-pattern RHS before any target is written.  The bytecode VM's
 * DESTRUCTURE_UNPACK performs this check atomically, then exposes the elements
 * to the ordinary assignment opcodes; the emitter follows the same ordering. */
static inline void aot_destructure_check(Value *v, int n) {
    if (!v || v->type != VAL_LIST)
        rt_error(EK_TYPE, g_trace_current_line,
                 "destructuring requires a list, got %s",
                 v ? val_type_name(v->type) : "null");
    if (v->data.list.count != n)
        rt_error(EK_VALUE, g_trace_current_line,
                 "destructuring expected list of length %d, got %d",
                 n, v->data.list.count);
}

/* (round 154) below the macro on purpose: the first cut sat above it, so
 * its rt_error was the plain VM function -- the error went PENDING and the
 * program ran on (`down of 100000` printed 100000, then the message at
 * exit; the unbounded probe overflowed the C stack). */
static void __attribute__((noinline, cold)) aot_depth_overflow(void) {
    rt_error(EK_LIMIT, g_trace_current_line, "call stack overflow");
}
/* Match IMPORT's cache identity, separately from source-path resolution.
 * Compute once before initialization and keep the same key for publication:
 * initializer code can change filesystem state. The VM uses the resolved
 * spelling only when realpath fails (vm.c IMPORT, abs_path[8192]). */
enum { AOT_MODULE_CACHE_KEY_CAP = 8192 };
static void aot_module_cache_key(const char *path, char key[AOT_MODULE_CACHE_KEY_CAP]) {
    if (!realpath(path, key))
        snprintf(key, AOT_MODULE_CACHE_KEY_CAP, "%s", path);
}
/* An import that the VM refuses, for a reason known when the program is
 * compiled (import_refused). */
static void __attribute__((noinline, cold)) aot_import_fails(const char *why) {
    rt_error(EK_IO, g_trace_current_line, "%s", why);
}
/* The code of a file has a frame, so it counts as a call, as on the VM. Until it
 * ends, this thread can't load the file again: that is a circular dependency. */
static void aot_file_enter(EigsSrcBuf *src, Env *module) {
    char key[AOT_MODULE_CACHE_KEY_CAP];
    aot_enter_scope("<module>", src, module);
    aot_module_cache_key(src->file, key);
    eigs_loading_enter(key);
}
static void aot_file_leave(int *unused) {
    const EigsThread *th = eigs_current;
    eigs_loading_leave(th->loading_stack[th->loading_count - 1]);
    aot_frame_leave(unused);
}
/* The same if the module that imports another one is being run, and wasn't in the cache. */
static void __attribute__((unused)) aot_import_leave(int *running) { if (*running) aot_file_leave(running); }

/* The runtime reports arithmetic flags and applies the per-state IEEE trap.
 * A pending exception must immediately enter the generated catch handler. */
static inline double aot_result_named(double x, const char *who) {
    if (__builtin_expect(isfinite(x), 1)) return x;
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    double result = eigs_math_result_named(x, who);
    aot_error_silence_end(&silence);
    if (g_has_error) aot_error_exit();
    return result;
}
#define num_guard(x) aot_result_named((x), NULL)

/* The VM knows one NaN only, whatever bits the buffer holds (slot_from_f64). */
static inline double aot_buffer_read_num(const Value *buffer, int64_t index) {
    double x = buffer->data.buffer.data[index];
    return __builtin_expect(x == x, 1) ? x : (double)NAN;
}
/* A NaN reached a packed (SIMD) computation: raise under strict, return
 * under EIGS_STRICT=0 so the caller recomputes with the soft guard. */
static void __attribute__((noinline, cold)) aot_vnan(void) { (void)num_guard(NAN); }
/* `sqrt of <provably numeric>` (emit_num's intrinsic). The VM's op_sqrt
 * (builtins_tensor.c) answers a negative argument with 0 + EIGS_MATH_INVALID
 * and, under strict, raises this EK_VALUE text; the old num_guard(sqrt(x))
 * got the soft half right and, under strict, would name "arithmetic". */
static double __attribute__((noinline, cold)) aot_sqrt_domain(void) {
    if (g_strict_arithmetic)
        rt_error(EK_VALUE, g_trace_current_line, "sqrt: argument out of domain (negative)");
    g_math_flags |= EIGS_MATH_INVALID;
    return NAN;
}
static inline double aot_sqrt(double x) {
    if (__builtin_expect(x < 0, 0)) return aot_sqrt_domain();
    return num_guard(sqrt(x));
}

/* Packed float arithmetic uses the VM's IEEE result. Each nonfinite lane
 * passes through the runtime arithmetic policy for flags and traps. */
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#if defined(__AVX2__)
typedef __m256d aot_vec;
#define AOT_VW 4
#define aot_vset   _mm256_set1_pd
#define aot_vload  _mm256_loadu_pd
#define aot_vstore _mm256_storeu_pd
#define aot_vmul   _mm256_mul_pd
#define aot_vadd   _mm256_add_pd
#define aot_vsub   _mm256_sub_pd
static inline aot_vec aot_vguard(aot_vec x) {
    aot_vec absx = _mm256_andnot_pd(_mm256_set1_pd(-0.0), x);
    if (__builtin_expect(_mm256_movemask_pd(_mm256_cmp_pd(absx, _mm256_set1_pd(INFINITY), _CMP_NLT_UQ)) != 0, 0)) {
        double lane[AOT_VW];
        aot_vstore(lane, x);
        for (int i = 0; i < AOT_VW; ++i) lane[i] = num_guard(lane[i]);
        return aot_vload(lane);
    }
    return x;
}
static inline int aot_vnanany(aot_vec x){ return _mm256_movemask_pd(_mm256_cmp_pd(x, x, _CMP_UNORD_Q)) != 0; }
static inline aot_vec aot_vread(aot_vec x){ return _mm256_blendv_pd(x, _mm256_set1_pd(NAN), _mm256_cmp_pd(x, x, _CMP_UNORD_Q)); }
static inline aot_vec aot_viota(void){ return _mm256_set_pd(3.0,2.0,1.0,0.0); }
#define aot_vquot  _mm256_div_pd
static inline double aot_vhsum(aot_vec x){
    __m128d lo = _mm256_castpd256_pd128(x), hi = _mm256_extractf128_pd(x, 1);
    __m128d s = _mm_add_pd(lo, hi);
    return _mm_cvtsd_f64(_mm_add_pd(s, _mm_unpackhi_pd(s, s)));
}
#elif defined(__SSE2__)
typedef __m128d aot_vec;
#define AOT_VW 2
#define aot_vset   _mm_set1_pd
#define aot_vload  _mm_loadu_pd
#define aot_vstore _mm_storeu_pd
#define aot_vmul   _mm_mul_pd
#define aot_vadd   _mm_add_pd
#define aot_vsub   _mm_sub_pd
static inline aot_vec aot_vguard(aot_vec x) {
    aot_vec absx = _mm_andnot_pd(_mm_set1_pd(-0.0), x);
    if (__builtin_expect(_mm_movemask_pd(_mm_cmpnlt_pd(absx, _mm_set1_pd(INFINITY))) != 0, 0)) {
        double lane[AOT_VW];
        aot_vstore(lane, x);
        for (int i = 0; i < AOT_VW; ++i) lane[i] = num_guard(lane[i]);
        return aot_vload(lane);
    }
    return x;
}
static inline int aot_vnanany(aot_vec x){ return _mm_movemask_pd(_mm_cmpunord_pd(x, x)) != 0; }
static inline aot_vec aot_vread(aot_vec x){
    aot_vec nan = _mm_cmpunord_pd(x, x);
    return _mm_or_pd(_mm_andnot_pd(nan, x), _mm_and_pd(nan, _mm_set1_pd(NAN)));
}
static inline aot_vec aot_viota(void){ return _mm_set_pd(1.0,0.0); }
#define aot_vquot  _mm_div_pd
static inline double aot_vhsum(aot_vec x){ return _mm_cvtsd_f64(_mm_add_pd(x, _mm_unpackhi_pd(x, x))); }
#else
typedef double aot_vec;
#define AOT_VW 1
#define aot_vset(s)     (s)
#define aot_vload(p)    (*(p))
#define aot_vstore(p,v) (*(p) = (v))
#define aot_vmul(a,b)   ((a)*(b))
#define aot_vadd(a,b)   ((a)+(b))
#define aot_vsub(a,b)   ((a)-(b))
static inline aot_vec aot_vguard(aot_vec x){ return num_guard(x); }
static inline aot_vec aot_vread(aot_vec x){ return x == x ? x : (double)NAN; }
static inline aot_vec aot_viota(void){ return 0.0; }
static inline double aot_vhsum(aot_vec x){ return x; }
#define aot_vquot(a, b)  ((a) / (b))
#define aot_vnanany(x)   ((x) != (x))
#endif

/* ---- Packed loops ----
 * What packed_loop (compile.eigs) uses to do several passes of a loop at once:
 * each lane of an aot_vec is a pass. Nothing here raises or touches
 * math_flags. A function that returns an int returns 1 if the ordinary loop has
 * to do these passes. */
#define AOT_LANE_MAX (INT64_C(1) << 52)     /* and somewhat above, a double holds every integer */
static inline int aot_lane_far(int64_t n) { return n > AOT_LANE_MAX || n < -AOT_LANE_MAX; }
/* The first number from which on `x < bound` (more = 0) or `x <= bound` (1) no
 * longer holds, or a lower one. */
static inline int aot_lane_end_int(int64_t bound, int more, int64_t *end) {
    if (bound < -AOT_LANE_MAX) return 1;
    *end = (bound > AOT_LANE_MAX ? AOT_LANE_MAX : bound) + more;
    return 0;
}
static inline int aot_lane_end(double bound, int more, int64_t *end) {
    if (!(bound >= -(double)AOT_LANE_MAX)) return 1;            /* also NaN */
    if (bound > (double)AOT_LANE_MAX) bound = (double)AOT_LANE_MAX;
    *end = more ? (int64_t)floor(bound) + 1 : (int64_t)ceil(bound);
    return 0;
}
/* The passes of a loop in the body are done on trial. An error that would have
 * stopped the first of them is seen when the program looks for one: when the
 * group ends, and after every AOT_LANE_LOOK passes of such loops. `left` are
 * those until the next look. aot_lane_fits: does this loop end before that?
 * Then its passes are counted. aot_lane_stop: how far it goes until then. */
#define AOT_LANE_LOOK (INT64_C(1) << 12)
static inline int aot_lane_fits(int64_t at, int64_t to, int64_t step, int64_t *left) {
    if (to < at) return 1;
    uint64_t more = ((uint64_t)to - (uint64_t)at) / (uint64_t)step;     /* than one pass */
    if (more >= (uint64_t)*left) return 0;
    *left -= (int64_t)more + 1;
    return 1;
}
static inline int64_t aot_lane_stop(int64_t at, int64_t to, int64_t step, int64_t *left) {
    if (aot_lane_fits(at, to, step, left)) return to;
    to = (int64_t)((uint64_t)at + (uint64_t)*left * (uint64_t)step);
    *left = 0;
    return to;
}
/* The place of the element `at` of a buffer; a negative index counts from the
 * end. */
static inline int aot_lane_place(int64_t at, int64_t count, int64_t *place) {
    uint64_t i = (uint64_t)at;
    if (__builtin_expect(i >= (uint64_t)count, 0)) i += (uint64_t)count;
    *place = (int64_t)i;
    return i >= (uint64_t)count;
}
static inline aot_vec aot_lane_steps(int64_t first, int64_t step) {
    return aot_vadd(aot_vset((double)first), aot_vmul(aot_vset((double)step), aot_viota()));
}
/* A quotient by infinity would be 0, and nobody would see that the divisor
 * wasn't finite. The sum is NaN then, and the divisor otherwise. */
static inline double aot_lane_ratio(double a, double b) { return a / (b + (b - b)); }
static inline aot_vec aot_lane_div(aot_vec a, aot_vec b) { return aot_vquot(a, aot_vadd(b, aot_vsub(b, b))); }
static inline double aot_lane_last(aot_vec x) {
    double lanes[AOT_VW];
    aot_vstore(lanes, aot_vread(x));
    return lanes[AOT_VW - 1];
}
static inline EigsSlot aot_lane_box(Value *v) { return v ? slot_from_heap(v) : slot_null(); }     /* borrowed */
static inline int aot_lane_buffer(EigsSlot s, double **data, int64_t *count) {
    const Value *v = slot_is_ptr(s) ? slot_as_ptr(s) : NULL;
    if (!v || v->type != VAL_BUFFER) return 0;
    *data = v->data.buffer.data;
    *count = v->data.buffer.count;
    return 1;
}

/* The VM limits how many calls can be open, not what their variables take. The
 * C frame of a function with hundreds of them has several KB, and 4096 of those
 * don't fit into the 8 MB of stack that a process usually gets (#466). This
 * makes room for 24 KB a call, 97 MB in all: Linux keeps 128 MB free for the
 * stack of a program. Only the pages that are used take memory, but all of them
 * count where the address space is limited (`ulimit -v`): there the workers
 * keep the usual size, so that as many as before can start. A program without
 * recursion (AOT_RECURSES) doesn't need this, and its workers start faster
 * without: glibc keeps stacks for the next ones, but no more than 40 MB. Where
 * closures hold their scopes (AOT_SCOPES_HELD), these can form a chain, and to
 * free that takes about 130 bytes for each. So the program gets the 97 MB there
 * as well, but a worker only 16. */
#define AOT_STACK_ROOM ((size_t)AOT_FRAMES_MAX * (24 << 10) + (1 << 20))
#ifdef AOT_RECURSES
#define AOT_WORKER_ROOM AOT_STACK_ROOM
#else
#define AOT_WORKER_ROOM ((size_t)16 << 20)
#endif
/* What stays free of a stack: for the runtime, and to raise the error. */
#define AOT_STACK_LEFT(size) ((size) / 4 < 256 << 10 ? (size) / 4 : 256 << 10)
extern char **environ;
static void aot_know_stack(int worker) {
#ifdef __linux__
    if (!worker) {
        /* The strings of the environment lie above everything else. */
        uintptr_t top = (uintptr_t)&worker;
        struct rlimit limit;
        for (char **e = environ; e && *e; e++)
            if ((uintptr_t)*e > top) top = (uintptr_t)*e + strlen(*e);
        if (getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < top)
            aot_stack_floor = top - limit.rlim_cur + AOT_STACK_LEFT(limit.rlim_cur);
        return;
    }
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
    void *lowest; size_t size, guard;
    if (pthread_attr_getstack(&attr, &lowest, &size) == 0 && pthread_attr_getguardsize(&attr, &guard) == 0)
        aot_stack_floor = (uintptr_t)lowest + guard + AOT_STACK_LEFT(size);
    pthread_attr_destroy(&attr);
#else
    (void)worker;
#endif
}
/* A program that this one starts (exec_capture) gets the limit from before. */
static struct rlimit aot_stack_before;
static void aot_child_stack(void) { setrlimit(RLIMIT_STACK, &aot_stack_before); }
static void aot_deep_stacks(void) {
    const rlim_t room = AOT_STACK_ROOM;
    struct rlimit limit;
    if (getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < room) {
        aot_stack_before = limit;
        limit.rlim_cur = limit.rlim_max == RLIM_INFINITY || limit.rlim_max > room ? room : limit.rlim_max;
        if (setrlimit(RLIMIT_STACK, &limit) == 0)   /* Linux looks when the stack grows */
            pthread_atfork(NULL, NULL, aot_child_stack);
    }
#ifdef __GLIBC__
    pthread_attr_t attr;                    /* for the threads that `spawn` makes */
    size_t usual;
    if (getrlimit(RLIMIT_AS, &limit) == 0 && limit.rlim_cur == RLIM_INFINITY && pthread_getattr_default_np(&attr) == 0) {
        if (pthread_attr_getstacksize(&attr, &usual) == 0 && usual < AOT_WORKER_ROOM && pthread_attr_setstacksize(&attr, AOT_WORKER_ROOM) == 0)
            pthread_setattr_default_np(&attr);
        pthread_attr_destroy(&attr);
    }
#endif
    aot_know_stack(0);
}

/* ---- lifecycle ---- */
/* EIGS_SEED_RANDOM=<integer> seeds the random numbers before the program's first
 * statement. In the interpreter that is in its own main(), not in the runtime. */
static void aot_seed_random(void) {
    const char *text = getenv("EIGS_SEED_RANDOM");
    if (!text || !*text) return;
    char *end = NULL;
    errno = 0;
    int64_t seed = strtoll(text, &end, 10);
    if (errno == ERANGE || end == text || *end) {
        fprintf(stderr, "EIGS_SEED_RANDOM: invalid integer: %s\n", text);
        exit(2);
    }
    eigs_seed_random(seed);
}
static Env *aot_boot(EigsSrcBuf *main_file) {
    aot_seed_random();
#if defined(AOT_RECURSES) || defined(AOT_SCOPES_HELD)
    aot_deep_stacks();
#endif
    EigsState *st = eigs_open();           /* new + attach + init runtime + builtins */
    if (!st) { fprintf(stderr, "aot: eigs_open failed\n"); exit(1); }
    aot_frame_enter("<module>", main_file);
    /* #915 (EigenScript v0.41.0): the runtime's observer gate is per-state
     * and armed by compile_ast — which an AOT binary never runs. Left at 0,
     * the LINKED bookkeeping (observer_slot_update et al.) returns early via
     * eigs_obs_gate_open() and every predicate silently answers from an
     * empty window: t27_observer read all-zeros against the VM's impr=1,
     * the exact silent-wrong the gate's own header forbids. Arm it here,
     * unconditionally: the AOT does its own elision at COMPILE time (the
     * g_observed bit decides whether observer calls are emitted at all), so
     * a non-observing program never reaches the bookkeeping and the flag
     * costs nothing. eigs_obs_enable() is the runtime's one sanctioned
     * arming path (obs_exec_started is still 0 here, so no history gap). */
    eigs_obs_enable();
    /* Where load_file and import start (F-OURO-34, F-OURO-37). The CLI sets
     * g_script_dir to the program's real folder and g_exe_dir to its own, whose
     * ../lib is the standard library in a source checkout; eigs_open leaves "."
     * in both. The binary has to find the files that the VM finds for the same
     * program, so build.sh bakes in the program's real folder and $EIGS_DIR/src
     * of the runtime that it links, not the place of the binary. The current
     * folder is never searched. Calls in other files than the main one start in
     * the folder of their file (AOT_SOURCE). If the source tree is moved or
     * deleted, these loads fail, as they would in the VM. */
#ifdef AOT_SCRIPT_DIR
    snprintf(g_script_dir, sizeof(g_script_dir), "%s", AOT_SCRIPT_DIR);
#endif
#ifdef AOT_EXE_DIR
    snprintf(g_exe_dir, sizeof(g_exe_dir), "%s", AOT_EXE_DIR);
#endif
    return g_global_env;
}
static void aot_closure_cleanup(void);
static void aot_close_runtime(void) {
    /* A worker still running compiled code needs everything below. */
    handle_table_drain(eigs_current->state);
    aot_closure_cleanup();
    eigs_close(eigs_current->state);
}
static void aot_shutdown(Env *g) {
    (void)g;
    /* Top-level returns may still unwind native block cleanup attributes.
     * Finish those with the state attached, then drain the embed runtime. */
    if (atexit(aot_close_runtime) != 0) {
        fputs("AOT: could not register runtime shutdown\n", stderr);
        exit(EXIT_FAILURE);
    }
}

/* ---- variable access ----
 * Generated local reads check per-call binding presence before accessing
 * storage when a branch may have skipped the store. Internal loop snapshots
 * can still use aot_get's null placeholder and save the bit separately.
 * Global name reads use aot_get_named and raise on a miss. */
/* ---- per-SITE inline cache for env NAME resolution (#130) -----------------
 * Every boxed read of a global or frame-local compiles to a name lookup: a
 * hash, a chain walk, and a strcmp per access. On DMG's dispatch that is two
 * lookups (_op_table, _exec_ctx) plus a third for the callee, PER EMULATED
 * INSTRUCTION.
 *
 * The VM's own JIT already solved this and its guard is the design copied
 * here: cache the home env and slot index, and validate BOTH the starting
 * env's binding_version and the home env's (jit.c ~2600). A new binding
 * anywhere on the walked chain bumps a version, so a shadowing insert cannot
 * be missed; value writes do not bump, and must not — they land in the same
 * slot, which is exactly what the cache points at.
 *
 * Env and EnvHash are public in eigenscript.h, so the finder is mirrored here
 * rather than requiring a new upstream export. The multithreaded fall-back is
 * deliberate: the runtime takes a shared lock around find+load (#607) because
 * a concurrent module-env grow republishes `values`, and the fast path holds
 * no lock. */
typedef struct {
    Env *start, *home;
    const char *iname;   /* interned name at [idx] — the depth-0 guard */
    int idx, depth;
    uint32_t sver, tver, h;
} AotNameIC;

static inline int aot_env_hash_find(const EnvHash *ht, const char *name,
                                    uint32_t h, char **names) {
    if (!ht->generations) return -1;
    int slot = h & ht->mask;
    uint32_t gen = ht->generation;
    while (ht->generations[slot] == gen) {
        if (ht->hashes[slot] == h) {
            const char *stored = names[ht->indices[slot]];
            if (stored == name || strcmp(stored, name) == 0) return ht->indices[slot];
        }
        slot = (slot + 1) & ht->mask;
    }
    return -1;
}

static EigsSlot *aot_name_slot_slow(Env *start, const char *name, AotNameIC *c) {
    int alone = !g_vm_multithreaded;       /* threads share the cache */
    uint32_t h = c->h ? c->h : env_hash_name(name);
    int depth = 0;
    for (Env *e = start; e; e = e->parent, depth++) {
        int idx = aot_env_hash_find(&e->hash, name, h, e->names);
        if (idx >= 0) {
            if (alone) {
                c->h = h;
                c->start = start; c->home = e; c->idx = idx; c->depth = depth;
                c->iname = e->names[idx];  /* interned */
                c->sver = start->binding_version;
                c->tver = e->binding_version;
            }
            return &e->values[idx];
        }
    }
    if (alone) c->home = NULL;
    return NULL;
}

/* Two guards, because the two cases have different stability.
 *
 * depth 0 — the binding lives in the STARTING env. A frame env (__eigs_l) is
 * a fresh Env on every call, so an env-identity guard can never hit there:
 * that was aot_name_slot_slow burning 3.9% of DMG with an inline cache
 * nominally installed. Validate the SHAPE instead — names are interned, so
 * `names[idx] == iname` says this slot holds this exact binding, whichever
 * Env object we are looking at. Nothing can shadow the starting env, so a
 * hit needs no version check at all.
 *
 * depth > 0 — the walk passed through envs that could gain a shadowing
 * binding, which is precisely what binding_version is for; keep the JIT's
 * two-version guard (start's and home's). */
static inline EigsSlot *aot_name_slot(Env *start, const char *name, AotNameIC *c) {
    if (__builtin_expect(c->depth == 0 && c->home != NULL
                         && c->idx < start->count
                         && start->names[c->idx] == c->iname
                         && !g_vm_multithreaded, 1))
        return &start->values[c->idx];
    Env *home = c->home;
    if (home != NULL && c->depth > 0 && c->start == start
        && c->sver == start->binding_version
        && c->tver == home->binding_version
        && !g_vm_multithreaded)
        return &home->values[c->idx];
    return aot_name_slot_slow(start, name, c);
}

/* Materialize an immediate into the slot exactly as env_get_hashed does, so
 * the returned pointer's lifetime matches the slot's. */
static inline Value *aot_slot_value(EigsSlot *sp) {
    if (slot_is_ptr(*sp)) return slot_as_ptr(*sp);
    Value *v = slot_to_value(*sp);
    slot_decref(*sp);
    *sp = slot_from_heap(v);
    return v;
}

/* An imported module's private variables live in the program's environment,
 * under names that the compiler made: those, and what the source calls them. */
typedef struct AotPrivateName { const char *key, *source; } AotPrivateName;
static const AotPrivateName *aot_private_names = NULL;     /* ends with a NULL key */

/* Match vm_missing_module. Both roots inherit the builtins, but only
 * main and its nested scopes reach the global environment first. */
static void aot_missing_name(Env *env, const char *name) {
    const char *module = NULL;
    for (const AotPrivateName *p = aot_private_names; p && p->key; p++)
        if (strcmp(p->key, name) == 0) {
            name = p->source;
            module = aot_current_file();
            break;
        }
    for (Env *e = env; e; e = e->parent) {
        if (e == g_global_env) break;
        if (e == g_builtin_env) {
            module = aot_current_file();
            break;
        }
    }
    AotErrorSilence saved; aot_error_silence_begin(&saved);
    eigs_raise_missing_name(name, g_trace_current_line, module);
    aot_error_silence_end(&saved);
    aot_error_exit();
}
static inline Value *aot_tmp(Value *v);
/* ---- Variables that threads share (ouroboros#478) ----
 * A list, dict, buffer or text builder belongs to the thread that made it,
 * also after that thread has ended. Another thread that reads it from a shared
 * variable gets the VM's error. For a handle or a module it gets a view.
 * The compiler defines AOT_SPAWNS when the program mentions `spawn` or runs
 * code that only the interpreter sees; without it the check costs nothing. */
#ifndef AOT_SPAWNS
#define AOT_SPAWNS 0
#endif
static int aot_threads_ran;                      /* a thread has been started */
#define AOT_ARITY_ERROR "call passes %d argument%s but the callee takes %s%d"
/* The compiled functions of two or more parameters that the program has as
 * values. `spawn` raises for a wrong number of arguments before it starts the
 * thread, and the runtime can't ask a builtin how many it takes. */
typedef struct AotArity { BuiltinFn run; int required, count; } AotArity;
static const AotArity *aot_arities = NULL;               /* ends with a NULL run */
static Value *aot_spawn(Value *arg) {
    const int listed = arg && arg->type == VAL_LIST && arg->data.list.count >= 1;
    const Value *fn = listed ? list_get_ref(arg, 0) : arg;
    const int given = listed ? arg->data.list.count - 1 : 0;
    if (fn && fn->type == VAL_BUILTIN)
        for (const AotArity *a = aot_arities; a && a->run; a++)
            if (a->run == fn->data.builtin && (given > a->count || given < a->required)) {
                const int needed = given > a->count ? a->count : a->required;
                /* The runtime's function: the caller may be interpreted code. */
                (rt_error)(EK_VALUE, 0, AOT_ARITY_ERROR, given, given == 1 ? "" : "s",
                           needed < a->count ? "at least " : "", needed);
                return make_null();
            }
    __atomic_store_n(&aot_threads_ran, 1, __ATOMIC_RELAXED);
    return AOT_FOREIGN(builtin_spawn(arg));
}
static inline int aot_owners_matter(void) {
    return AOT_SPAWNS && __builtin_expect(__atomic_load_n(&aot_threads_ran, __ATOMIC_RELAXED), 0);
}
/* What this thread gets for v. Takes over the reference to v. */
static __attribute__((noinline)) Value *aot_reader(Value *v) {
    if (!value_foreign(v)) return v;
    AotErrorSilence es;
    aot_error_silence_begin(&es);
    v = value_for_reader(v);
    aot_error_silence_end(&es);
    if (!v) aot_error_exit();
    return v;
}
/* What the observer says about a variable also depends on the value that it has
 * now, and the runtime raises if another thread owns that. */
#define AOT_ASKED(call) ({ \
    AotErrorSilence __es; \
    const int __others = aot_owners_matter(); \
    if (__others) aot_error_silence_begin(&__es); \
    __auto_type __answer = (call); \
    if (__others) { \
        aot_error_silence_end(&__es); \
        if (g_has_error) aot_error_exit(); \
    } \
    __answer; \
})
/* A module variable while threads run, or NULL. Another thread can rebind it,
 * which frees the old value, between finding it and counting it. The runtime
 * does both in one hold of its lock (EigenScript#607, #1171), and asks who
 * owns the value. */
static __attribute__((noinline)) Value *aot_get_shared(Env *g, const char *name) {
    AotErrorSilence es;
    aot_error_silence_begin(&es);
    Value *v = env_get_for_host(g, name);
    aot_error_silence_end(&es);
    if (!v && g_has_error) aot_error_exit();
    return v;
}
/* The same when no other thread runs: v is the variable's, not counted. */
static inline Value *aot_counted(Value *v) {
    val_incref(v);
    return aot_owners_matter() ? aot_reader(v) : v;
}
/* A borrowed value that is no longer the variable's is held until the
 * statement ends. */
static inline Value *aot_borrowed(Value *v) {
    if (aot_owners_matter() && value_foreign(v)) return aot_tmp(aot_counted(v));
    return v;
}
/* A variable that a packed loop reads, borrowed, or null if there is none.
 * While other threads run they could change it between two passes. */
static inline EigsSlot aot_lane_var(Env *e, const char *name, AotNameIC *c) {
    if (g_vm_multithreaded || aot_owners_matter()) return slot_null();
    EigsSlot *sp = aot_name_slot(e, name, c);
    return sp ? *sp : slot_null();
}
/* The readers of a module variable. A call's own environment, __eigs_l,
 * belongs to one thread. */
static Value *aot_get_named(Env *g, const char *name) {
    Value *v = g_vm_multithreaded ? aot_get_shared(g, name) : env_get(g, name);
    if (!v) aot_missing_name(g, name);
    return g_vm_multithreaded ? v : aot_counted(v);
}
static Value *aot_get_named_ic(Env *g, const char *name, AotNameIC *c) {
    if (__builtin_expect(g_vm_multithreaded, 0)) return aot_get_named(g, name);
    EigsSlot *sp = aot_name_slot(g, name, c);
    if (!sp) aot_missing_name(g, name);
    return aot_counted(aot_slot_value(sp));
}
static Value *aot_getb_named_ic(Env *g, const char *name, AotNameIC *c) {
    if (__builtin_expect(g_vm_multithreaded, 0)) return aot_tmp(aot_get_named(g, name));
    EigsSlot *sp = aot_name_slot(g, name, c);
    if (!sp) aot_missing_name(g, name);
    return aot_borrowed(aot_slot_value(sp));
}
static Value *aot_get_ic(Env *l, const char *name, AotNameIC *c) {
    EigsSlot *sp = aot_name_slot(l, name, c);
    if (!sp) return make_null();
    Value *v = aot_slot_value(sp);
    val_incref(v);
    return v;
}
static Value *aot_getb_ic(Env *l, const char *name, AotNameIC *c) {
    EigsSlot *sp = aot_name_slot(l, name, c);
    return sp ? aot_slot_value(sp) : NULL;   /* env_get's NULL-on-miss contract */
}

static Value *aot_get(Env *g, const char *name) {
    Value *v = g_vm_multithreaded ? aot_get_shared(g, name) : env_get(g, name);
    if (!v) return make_null();
    if (!g_vm_multithreaded) val_incref(v);
    return v;
}
/* borrowed variant (call-argument reads: no incref, callee doesn't consume) */
static Value *aot_getb_named(Env *g, const char *name) {
    if (g_vm_multithreaded) return aot_tmp(aot_get_named(g, name));
    Value *v = env_get(g, name);
    if (!v) aot_missing_name(g, name);
    return aot_borrowed(v);
}
static void aot_set(Env *g, const char *name, Value *val) {
    env_set_local_owned(g, name, val);     /* adopts val's birth ref */
}

#define AOT_HIDDEN "@hidden"        /* no program has such a name: see aot_eval */
/* Is there a name that code can use in this environment? */
static inline int aot_env_used(const Env *e) {
#ifdef AOT_TEXT_CHECKS
    if (e->count == 1 && e->names[0][0] == '@') return strcmp(e->names[0], AOT_HIDDEN) != 0;
#endif
    return e->count != 0;
}
/* Most calls that can run `eval` text don't. So the environment of a call is
 * only made when something needs it, and until then its frame has the address of
 * `h`, plus one. */
static inline void aot_text_begin(AotHandler *h) {
    AotErrorFrame *f = &aot_error_frames[h->frame = aot_error_frame_n - 1];
    h->outer = f->module;
    h->env = NULL;
    h->defines = h->nparams = 0;
    f->module = (Env *)((uintptr_t)h + 1);
#ifdef AOT_TEXT_CHECKS
    f->texts = h;
    h->hidden = NULL;
    h->vars = NULL;
    h->call = NULL;
#endif
    aot_for_owned_begin(&h->own, &aot_handler_mark, NULL);
}
static __attribute__((noinline)) Env *aot_text_home(AotHandler *h) {
    if (!h->env) {
        aot_error_frames[h->frame].module = h->env = env_new(h->outer ? h->outer : g_global_env);
#ifdef AOT_TEXT_CHECKS
        if (h->hidden) aot_set(h->env, AOT_HIDDEN, make_int((int64_t)(uintptr_t)h->hidden));
#endif
    }
    return h->env;
}
/* Where a look-up for the call starts. */
static inline Env *aot_text_scope(const AotHandler *h) { return h->env ? h->env : h->outer; }
/* A block with an environment of its own. */
static void aot_block_begin(AotHandler *h) {
    Env *around = aot_code_env();
    AotErrorFrame *f = &aot_error_frames[h->frame = aot_error_frame_n - 1];
    h->outer = f->module;
    f->module = h->env = env_new(around);
    h->env->is_loop_env = 1;    /* like OP_LOOP_ENV_FRESH */
    h->defines = h->nparams = 0;
    aot_for_owned_begin(&h->own, &aot_handler_mark, NULL);
}
/* `name` is the source spelling, and the first name in the environment. */
static void aot_handler_begin(AotHandler *h, const char *name) {
    aot_block_begin(h);
    aot_set(h->env, name, aot_take_error_value());
}
/* The next pass of a loop with such a block, like OP_LOOP_ENV_CLEAR: `name` gets `v`,
 * which it adopts, and whatever else the last pass left there is gone. */
static void __attribute__((unused)) aot_block_next(Env *e, const char *name, Value *v) {
    if (e->count) {
        env_clear(e);
        observer_slot_reset(e);
    }
    aot_set(e, name, v);
}
static inline void aot_handler_close(AotHandler *h) { aot_owned_close(&h->own); }
/* aot_call_env_keep, in a function that can run text. */
static inline void aot_text_call_keep(AotCallEnv *c, Env *e) {
    c->env = e;
    aot_for_owned_begin(&c->own, &aot_text_call_mark, NULL);
}
static void aot_env_saved_begin(AotEnvSaved *r, Env *env, const char *name, Value *saved) {
    r->env = env;
    r->name = name;
    aot_for_owned_begin(&r->own, &aot_env_mark, saved);
}
static __attribute__((noinline)) void aot_env_owner_drop(AotForOwned *r) {
    if (r->slot == &aot_handler_mark) {
        AotHandler *h = (AotHandler *)r;
        aot_error_frames[h->frame].module = h->outer;
        if (h->env) {
            /* In the VM the text's variables are in the scope of the call, and so
             * in a cycle with that function. */
            if (h->defines && aot_env_used(h->env)) aot_env_defines(h->env);
            /* So are the parameters. */
            for (int i = 0; i < h->nparams && !aot_env_alone(h->env); i++)
                aot_env_param(h->env, h->params[i].as, h->params[i].value);
            env_decref(h->env);
        }
        for (int i = 0; i < h->nparams; i++) val_decref(h->params[i].value);
    } else if (r->slot == &aot_text_call_mark) {
        /* For the same reason, a closure that the text made holds the variables
         * of the call. */
        Env *own = ((AotCallEnv *)r)->env;
        AotForOwned *h = r->prev;
        while (h->slot != &aot_handler_mark) h = h->prev;
        Env *text = ((AotHandler *)h)->env;
        if (text && !aot_env_alone(text)) aot_env_hold(text, "__aot_around", own);
        aot_call_env_end(own);
    } else {
        AotEnvSaved *e = (AotEnvSaved *)r;
        aot_set(e->env, e->name, r->saved);
        r->saved = NULL;
    }
}

/* ---- nested functions (#424) ----------------------------------------------
 * A nested definition makes a new closure every time it runs. A closure is
 * made of ordinary runtime values, so one that escapes is counted, collected
 * and shared between threads by the runtime's own rules:
 *
 *   record  [scope or null, descriptor, itself (aot_rec_link), capture, ...]
 *   scope   [enclosing scope or null, record, value, record, ...]
 *   value   a VAL_FN whose body forwards its arguments to the compiled code
 *
 * The compiled function takes its record as a hidden first argument. A direct
 * call finds the record in the caller's scope; a call through the value finds
 * it in the value's own environment. Neither depends on which definition ran
 * last or on who is calling. A record and its captures never change after the
 * definition, and a definition that has not run leaves its scope entry null.
 *
 * The value is a VAL_FN because the runtime does not tell a native function
 * which Value was called. The forwarder is the smallest interpreted body that
 * says so: `return __aot_apply of [__aot_self, arguments...]`. Compiled
 * callers recognise it and skip the interpreter (aot_call_closure).
 *
 * A lambda that uses nothing from outside has one record for good. Its value
 * holds the scope that made it, for what can be asked about that later
 * (held_env in compile.eigs), and the forwarder has the two as constants. */
typedef struct AotNested {
    const char *name;          /* source name */
    Value *(*run)(Value *rec, const EigsSlot *args, int argc);  /* owned result */
    const char *forwarder;     /* EigenScript source of the value's body */
    int nparams, required;
    int by_value;              /* the program reads the name as a value */
    int wants_scope;           /* its body reaches other nested functions */
    int alone;                 /* it uses nothing from outside */
    EigsChunk *body;           /* the forwarder, compiled at boot */
    Value *record;             /* if alone */
} AotNested;
enum { AOT_REC_SCOPE, AOT_REC_INFO, AOT_REC_SELF, AOT_REC_CAPS };
enum { AOT_SCOPE_UP, AOT_SCOPE_DEFS };

static Value *aot_closure_apply(Value *arg);
static Value *aot_key_apply(Value *arg);
/* One shared Value: its address is how a compiled caller recognises a
 * closure, and as a default parameter it marks an argument as omitted. */
static Value aot_apply_fn = {.type = VAL_BUILTIN, .refcount = 1 << 28,
                             .data.builtin = aot_closure_apply};
/* The key aot_sort_by hands to sort_by. */
static Value aot_key_fn = {.type = VAL_BUILTIN, .refcount = 1 << 28,
                           .data.builtin = aot_key_apply};
/* Stands for a captured name that had no value when the definition ran. */
static Value aot_unbound = {.type = VAL_BUILTIN, .refcount = 1 << 28,
                            .data.builtin = aot_closure_apply};
static inline EigsSlot aot_unbound_slot(void) {
    val_incref(&aot_unbound);
    return slot_from_heap(&aot_unbound);
}

/* Compile the one function `source` defines. NULL when it does not parse. */
static EigsChunk *aot_compile_fn(const char *source) {
    int saved_errors = g_parse_errors;
    g_parse_errors = 0;
    TokenList tokens = tokenize(source);
    ASTNode *ast = parse(&tokens);
    EigsChunk *factory = ast && !g_parse_errors
        ? compile_ast(ast, g_builtin_env, source, aot_current_file()) : NULL;
    int failed = g_parse_errors;
    g_parse_errors = saved_errors;
    free_ast(ast);
    free_tokenlist(&tokens);
    EigsChunk *body = NULL;
    if (!failed && factory && factory->fn_count == 1) {
        body = factory->functions[0];
        chunk_incref(body);
    }
    chunk_decref(factory);
    return body;
}
/* A function value running `body` in `scope`. Consumes scope. */
static Value *aot_make_closure(EigsChunk *body, Env *scope) {
    env_mark_captured(scope);
    Value *fn = make_fn(body->name, body->local_names, body->param_count, scope);
    env_decref(scope);
    chunk_incref(body);
    fn->data.fn.body = (ASTNode **)body;
    fn->data.fn.body_count = -1;
    return fn;
}

static Value *aot_new_record(Value *scope, const AotNested *info, int ncaps, const EigsSlot *caps);
/* The source has strings where the two constants belong. */
static int aot_alone_boot(AotNested *info) {
    Value **constants = info->body->constants;
    if (info->body->const_count < 2 || constants[0]->type != VAL_STR || constants[1]->type != VAL_STR) return 0;
    info->record = aot_new_record(NULL, info, 0, NULL);
    val_decref(constants[0]);
    val_decref(constants[1]);
    val_incref(constants[0] = &aot_apply_fn);
    constants[1] = make_int((int64_t)(uintptr_t)info->record);
    return 1;
}
/* Evaluate such a lambda in the scope `e`. */
static Value *aot_lambda_alone(Env *e, const AotNested *info) {
    env_incref(e);
    return aot_make_closure(info->body, e);
}

/* Forwarders are compiled before the program starts, on its first thread:
 * chunks hold names interned by the thread that compiled them. */
static AotNested *const *aot_nested_tab;
static void aot_nested_boot(AotNested *const *tab) {
    aot_nested_tab = tab;
    /* A named native takes any argument type, bools included. */
    val_decref(make_native_fn(aot_closure_apply, "<closure>"));
    val_decref(make_native_fn(aot_key_apply, "<key>"));
    for (; *tab; tab++) {
        if (!(*tab)->by_value) continue;
        (*tab)->body = aot_compile_fn((*tab)->forwarder);
        if (!(*tab)->body || ((*tab)->alone && !aot_alone_boot(*tab))) {
            fprintf(stderr, "AOT: cannot compile the forwarder for '%s'\n", (*tab)->name);
            exit(1);
        }
    }
}

/* The record of a closure this program made, or NULL for any other function. */
static inline Value *aot_fn_record(const Value *fn) {
    if (!AOT_CLOSURES) return NULL;
    const EigsChunk *body = (const EigsChunk *)fn->data.fn.body;
    if (!body) return NULL;     /* aot_env_cell */
    if (body->const_count > 1 && body->constants[0] == &aot_apply_fn)
        return (Value *)(uintptr_t)slot_smi_val(eigs_container_slot(body->constants[1]));
    const Env *e = fn->data.fn.closure;
    if (!e || e->count < 2) return NULL;
    const EigsSlot *v = __atomic_load_n(&e->values, __ATOMIC_ACQUIRE);
    if (v[0].u != slot_from_heap(&aot_apply_fn).u) return NULL;
    return (Value *)(uintptr_t)slot_smi_val(v[1]);
}
static inline const AotNested *aot_rec_info(Value *rec) {
    return (const AotNested *)(uintptr_t)slot_smi_val(list_slot(rec, AOT_REC_INFO));
}
static inline Value *aot_rec_scope(Value *rec) { return slot_as_ptr(list_slot(rec, AOT_REC_SCOPE)); }
static inline Value *aot_scope_up(Value *scope) { return slot_as_ptr(list_slot(scope, AOT_SCOPE_UP)); }

static void aot_scope_open(AotScope *s, Value *up, int ndefs) {
    int n = AOT_SCOPE_DEFS + 2 * ndefs;
    Value *d = make_list_heap(n);
    if (up) val_incref(up);
    list_append_reserved_owned(d, up ? slot_from_heap(up) : slot_null());
    for (int i = 1; i < n; i++) list_append_reserved_owned(d, slot_null());
    s->defs = d;
    aot_for_owned_begin(&s->own, &aot_scope_mark, NULL);
}
/* Cleanup attribute: does nothing when a return or an error got there first. */
static inline void aot_scope_close(AotScope *s) {
    if (s->defs) aot_for_owned_end(&s->own);
}
/* References to v, leaving out the one the runtime keeps while v waits for
 * the cycle collector to look at it. The flag comes first: another thread can
 * take a reference and leave it with the runtime between the two reads, and
 * counting its flag but not its reference would report v as free. (The flag
 * stays set for as long as we hold v ourselves.) */
static inline int aot_held(const Value *v) {
    int waiting = __atomic_load_n(&v->gc_buffered, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&v->refcount, __ATOMIC_ACQUIRE) - waiting;
}
/* Give up a reference to v while something else we hold keeps one: not the
 * last, and no reason to look for a cycle at v. */
static inline void aot_unhold(Value *v) { __atomic_sub_fetch(&v->refcount, 1, __ATOMIC_RELEASE); }

/* A definition in a loop can run again while another thread is inside the
 * closure it replaces. As for the runtime's shared environments, the swap and
 * the other thread's read take this lock, and the read takes a reference. */
static pthread_mutex_t aot_scope_lock = PTHREAD_MUTEX_INITIALIZER;

/* Does nothing but its scope refer to this definition? A thread running the
 * closure holds its value or its environment. */
static int aot_def_unused(const EigsSlot *def) {
    int by_value = !slot_is_null(def[1]);
    if (aot_held(slot_as_ptr(def[0])) != 1 + by_value) return 0;
    if (!by_value) return 1;
    const Value *fn = slot_as_ptr(def[1]);
    return aot_held(fn) == 1 + slot_is_heap(list_slot(slot_as_ptr(def[0]), AOT_REC_SELF))
        && __atomic_load_n(&fn->data.fn.closure->env_refcount, __ATOMIC_ACQUIRE) == 1;
}
/* Freeing a closure frees its record and what that captured. Where each
 * closure holds the one before, this takes C stack for every link of the
 * chain, and there can be any number. The collector needs none, but it only
 * takes cycles apart. So a record can refer to its own value, and then only the
 * collector frees the two. In the VM every nested definition is in such a
 * cycle, through the scope that names it.
 *
 * Here a definition needs one when it captured a list or a dict: the closure
 * before can be in there, now or later. For functions captured as such the
 * record counts the links behind it, and only every 500th closes a cycle. The
 * VM frees a lambda at once, whatever its lists hold, so here only the
 * one-element list that stands for a variable is looked into. */
enum { AOT_LINKS_MAX = 500 };
static void aot_rec_link(Value *rec, Value *fn, int defined) {
    int links = 0;
    for (int i = AOT_REC_CAPS; i < rec->data.list.count; i++) {
        EigsSlot s = list_slot(rec, i);
        if (!slot_is_heap(s)) continue;
        const Value *v = slot_as_ptr(s);
        /* Another thread can assign the variable, which frees its function. */
        int variable = !defined && v->type == VAL_LIST && v->data.list.count == 1;
        int locked = variable && g_vm_multithreaded;
        if (locked) pthread_mutex_lock(&aot_scope_lock);
        if (variable) s = list_slot(v, 0);
        if (slot_is_heap(s)) {
            v = slot_as_ptr(s);
            if (v->type == VAL_FN) {
                Value *before = aot_fn_record(v);
                EigsSlot behind = before ? list_slot(before, AOT_REC_SELF) : slot_null();
                int n = 1 + (slot_is_smi(behind) ? (int)slot_smi_val(behind) : 0);
                if (n > links) links = n;
            } else if (defined && (v->type == VAL_LIST || v->type == VAL_DICT)) links = AOT_LINKS_MAX;
        }
        if (locked) pthread_mutex_unlock(&aot_scope_lock);
    }
    EigsSlot *self = &list_values_storage(rec)[AOT_REC_SELF];
    if (links < AOT_LINKS_MAX) { *self = slot_from_int(links); return; }
    gc_weak_edge_inserted();
    val_incref(fn);
    *self = slot_from_heap(fn);
}
/* Release a definition. The value's environment refers to the record too. */
static void aot_def_drop(EigsSlot rec, EigsSlot fn) {
    if (slot_is_null(fn)) { slot_decref(rec); return; }
    const EigsSlot def[2] = {rec, fn};
    EigsSlot *self = &list_values_storage(slot_as_ptr(rec))[AOT_REC_SELF];
    if (slot_is_heap(*self) && aot_def_unused(def)) {   /* no work for the collector */
        *self = slot_null();
        aot_unhold(slot_as_ptr(fn));
    }
    aot_unhold(slot_as_ptr(rec));
    slot_decref(fn);
}
/* The activation is over. Its scope and the closures that use it refer to
 * each other; when nothing else refers to them they are taken apart here, so
 * the collector only sees the scopes that a closure outlives. */
static void aot_scope_end(Value *defs) {
    EigsSlot *d = list_values_storage(defs);
    int n = defs->data.list.count, alone = aot_held(defs) == 1;
    if (!alone) {
        int inside = 1, locked = g_vm_multithreaded;
        /* No other thread can take a closure out of the scope meanwhile. */
        if (locked) pthread_mutex_lock(&aot_scope_lock);
        for (int i = AOT_SCOPE_DEFS; i < n; i += 2)
            if (!slot_is_null(d[i]) && !slot_is_null(list_slot(slot_as_ptr(d[i]), AOT_REC_SCOPE)))
                inside += aot_def_unused(d + i);
        alone = aot_held(defs) == inside;
        if (locked) pthread_mutex_unlock(&aot_scope_lock);
    }
    if (alone) {
        for (int i = AOT_SCOPE_DEFS; i < n; i += 2) {
            if (slot_is_null(d[i])) continue;
            EigsSlot rec = d[i], fn = d[i + 1];
            EigsSlot *up = &list_values_storage(slot_as_ptr(rec))[AOT_REC_SCOPE];
            d[i] = d[i + 1] = slot_null();
            if (!slot_is_null(*up)) { *up = slot_null(); aot_unhold(defs); }
            aot_def_drop(rec, fn);
        }
        /* The enclosing activation, or the record it was entered through,
         * still holds the enclosing scope. */
        if (!slot_is_null(d[AOT_SCOPE_UP])) aot_unhold(slot_as_ptr(d[AOT_SCOPE_UP]));
        d[AOT_SCOPE_UP] = slot_null();
    }
    val_decref(defs);
}

static Value *aot_new_record(Value *scope, const AotNested *info, int ncaps, const EigsSlot *caps) {
    Value *rec = make_list_heap(AOT_REC_CAPS + ncaps);
    if (info->wants_scope) val_incref(scope);
    list_append_reserved_owned(rec, info->wants_scope ? slot_from_heap(scope) : slot_null());
    list_append_reserved_owned(rec, slot_from_int((int64_t)(uintptr_t)info));
    list_append_reserved_owned(rec, slot_null());
    for (int i = 0; i < ncaps; i++) list_append_reserved_owned(rec, caps[i]);
    return rec;
}
/* The function value for a record, which its environment keeps. */
static Value *aot_record_value(const AotNested *info, Value *rec) {
    Env *env = env_new(g_builtin_env);
    env_set_local(env, "__aot_apply", &aot_apply_fn);
    env_set_local_owned(env, "__aot_self", make_int((int64_t)(uintptr_t)rec));
    /* Only the count matters. Interpreted code loads the number above:
     * loading the list itself would trip the runtime's owner check when
     * another thread calls the closure. */
    env_set_local(env, "__aot_keep", rec);
    return aot_make_closure(info->body, env);
}

/* Run a definition. Takes over the references in caps. `in` is the scope that
 * the closure holds and is a variable of (aot_env_hold), or NULL. */
static void aot_define(AotScope *s, int at, const AotNested *info, Env *in, int ncaps, const EigsSlot *caps) {
    Value *rec = aot_new_record(s->defs, info, ncaps, caps);
    EigsSlot fn = slot_null();
    if (info->by_value) {
        fn = slot_from_heap(aot_record_value(info, rec));
        aot_rec_link(rec, slot_as_ptr(fn), 1);
        if (in) aot_closure_in(in, slot_as_ptr(fn));
    }
    if (in) aot_env_defines(in);
    EigsSlot *defs = list_values_storage(s->defs) + AOT_SCOPE_DEFS + 2 * at;
    EigsSlot old_rec = defs[0], old_fn = defs[1];
    int locked = g_vm_multithreaded && !slot_is_null(old_rec);
    gc_weak_edge_inserted();
    if (locked) pthread_mutex_lock(&aot_scope_lock);
    __atomic_store_n(&defs[0].u, slot_from_heap(rec).u, __ATOMIC_RELEASE);
    __atomic_store_n(&defs[1].u, fn.u, __ATOMIC_RELEASE);
    if (locked) pthread_mutex_unlock(&aot_scope_lock);
    if (!slot_is_null(old_rec)) aot_def_drop(old_rec, old_fn);
}
/* Evaluate a lambda that captures something or uses a nested function: a
 * closure that no scope lists. Takes over the references in caps. */
static Value *aot_lambda(Value *scope, const AotNested *info, int ncaps, const EigsSlot *caps) {
    Value *rec = aot_new_record(scope, info, ncaps, caps);
    Value *fn = aot_record_value(info, rec);
    aot_rec_link(rec, fn, 0);
    aot_unhold(rec);
    return fn;
}
/* The record a direct call passes on (borrowed from the scope). */
static inline Value *aot_def(Value *scope, int at, Env *env, const char *name) {
    EigsSlot s;
    s.u = __atomic_load_n(&list_values_storage(scope)[AOT_SCOPE_DEFS + 2 * at].u, __ATOMIC_ACQUIRE);
    if (__builtin_expect(slot_is_null(s), 0)) aot_missing_name(env, name);
    return slot_as_ptr(s);
}
static Value *aot_def_own(Value *scope, int i, Env *env, const char *name) {
    int locked = g_vm_multithreaded;
    if (locked) pthread_mutex_lock(&aot_scope_lock);
    EigsSlot s = list_values_storage(scope)[i];
    slot_incref(s);
    if (locked) pthread_mutex_unlock(&aot_scope_lock);
    if (__builtin_expect(slot_is_null(s), 0)) aot_missing_name(env, name);
    return slot_as_ptr(s);
}
/* The same record when a definition that can run again may replace it during
 * the call. */
static inline Value *aot_def_held(Value *scope, int at, Env *env, const char *name) {
    if (__builtin_expect(!g_vm_multithreaded, 1)) return aot_def(scope, at, env, name);
    return aot_tmp(aot_def_own(scope, AOT_SCOPE_DEFS + 2 * at, env, name));
}
/* The function read as a value (owned). */
static inline Value *aot_def_fn(Value *scope, int at, Env *env, const char *name) {
    return aot_def_own(scope, AOT_SCOPE_DEFS + 2 * at + 1, env, name);
}

/* A captured name inside its nested function. The slot starts out borrowed
 * from the record; reading a number as a Value boxes it here, never in the
 * record, which other threads may be reading. */
typedef struct AotCap { EigsSlot s, home; } AotCap;
static inline AotCap aot_cap_load(Value *rec, int i) {
    EigsSlot s = list_slot(rec, AOT_REC_CAPS + i);
    return (AotCap){s, s};
}
static inline void aot_cap_drop(AotCap *c) {
    if (c->s.u != c->home.u) slot_decref(c->s);
}
/* A variable that its loop pass or `catch` assigns, which a lambda captured:
 * the record has the one-element list where they all find it. The pass waits
 * for a lambda it calls, so the value can be read once, on entry. In a program
 * with threads every read looks again (aot_cell_now). It takes its own
 * reference under the lock of the assignment. AotCell holds that. */
static AotCap aot_cell_load(Value *rec, int i) {
    Value *cell = slot_as_ptr(list_slot(rec, AOT_REC_CAPS + i));
    if (cell->type == VAL_FN) {
        Env *env = cell->data.fn.closure;
        env_dump_lock(env);
        EigsSlot now = env->values[0];
        slot_incref(now);
        env_dump_unlock(env);
        return (AotCap){now, slot_null()};
    }
    int locked = g_vm_multithreaded;
    if (locked) pthread_mutex_lock(&aot_scope_lock);
    EigsSlot s = list_slot(cell, 0);
    slot_incref(s);
    if (locked) pthread_mutex_unlock(&aot_scope_lock);
    return (AotCap){s, slot_null()};
}
/* The variable of a handler or a loop that has an environment, as a cell. */
static EigsSlot aot_env_cell(Env *e) {
    env_mark_captured(e);
    return slot_from_heap(make_fn("<cell>", NULL, 0, e));
}
/* The environment that a closure captured as such a cell. */
static inline Env *aot_rec_env(Value *rec, int i) {
    return slot_as_ptr(list_slot(rec, AOT_REC_CAPS + i))->data.fn.closure;
}
static void aot_cell_set(EigsSlot *cell, Value *v) {
    EigsSlot s = eigs_slot_adopt(v);
    pthread_mutex_lock(&aot_scope_lock);
    EigsSlot old = *cell;
    *cell = s;
    pthread_mutex_unlock(&aot_scope_lock);
    slot_decref(old);
}
static __attribute__((noinline)) void aot_cap_check(AotCap *c, Env *env, const char *name) {
    Value *v = slot_as_ptr(c->s);
    if (v == &aot_unbound) aot_missing_name(env, name);
    if (!value_foreign(v)) return;
    val_incref(v);
    Value *view = aot_reader(v);
    aot_cap_drop(c);
    c->s = slot_from_heap(view);
}
static inline EigsSlot *aot_cap(AotCap *c, Env *env, const char *name) {
    if (slot_is_heap(c->s) && (slot_as_ptr(c->s) == &aot_unbound || aot_owners_matter()))
        aot_cap_check(c, env, name);
    return &c->s;
}
typedef struct AotCell { AotCap cap; AotForOwned own; EigsSlot now; } AotCell;
static inline void aot_cell_open(AotCell *c, Value *rec, int i) {
    c->cap = aot_cell_load(rec, i);
    aot_for_owned_begin(&c->own, &c->cap.s, NULL);
}
static inline void aot_cell_close(AotCell *c) { aot_owned_close(&c->own); }
#if AOT_SPAWNS
/* The lambda can run on another thread, while the pass goes on and assigns the
 * variable. So every read takes a reference of its own, as with a module variable
 * (aot_getb_named), and gives it to the statement's temporaries (G_LIVE_CELLS). */
static EigsSlot *aot_cell_now(AotCell *c, Value *rec, int i, Env *env, const char *name) {
    if (!g_vm_multithreaded) return aot_cap(&c->cap, env, name);
    EigsSlot now = aot_cell_load(rec, i).s;
    Value *v = aot_tmp(slot_is_ptr(now) ? slot_as_ptr(now) : slot_to_value(now));
    if (v == &aot_unbound) aot_missing_name(env, name);
    c->now = slot_from_heap(aot_borrowed(v));
    return &c->now;
}
#endif

static void aot_closure_cleanup(void) {
    for (AotNested *const *t = aot_nested_tab; t && *t; t++) {
        chunk_decref((*t)->body);
        val_decref((*t)->record);
        (*t)->body = NULL;
    }
}

/* A module namespace is an authoritative Env projection, exactly as IMPORT.
 * A hidden namespace roots the fresh Env before initializers can raise;
 * publication installs the actual namespace/cache roots before dropping it.
 * The returned Value is owned. Static Env pointers borrow from these roots,
 * so escaped compiled wrappers keep their module authority after user aliases
 * are replaced. No implementation symbols enter the original-key Env. */
static Env *aot_module_begin(Env *g, const char *hold_name, const char *name) {
    Env *e = env_new(g_builtin_env);
#ifdef EIGS_MODULE_MEMBER_ERRORS
    /* The module root owns the name and can outlive the importing worker. */
    e->module_name = xstrdup(name);
#else
    (void)name;
#endif
    Value *holder = make_dict(0);
    eigs_module_ns_attach(holder, e);
    aot_set(g, hold_name, holder); /* hidden root, including failed initializers */
    env_decref(e);               /* no unrooted creator ref */
    return e;                   /* borrowed from holder, later cache/namespace */
}
static Value *aot_module_publish(Env **module, const char *cache_key) {
    Env *e = *module;
    Value *ns = make_dict(e->count);
    for (int i = 0; i < e->count; ++i) {
        if (!e->names[i] || e->names[i][0] == '_') continue;
        Value *v = slot_to_value(e->values[i]);
        dict_set(ns, e->names[i], v);
        val_decref(v);
    }
    eigs_module_ns_attach(ns, e);
    if (!eigs_module_cache_put(cache_key, ns, e)) {
        Value *cached = NULL;
        if (!eigs_module_cache_get(cache_key, &cached))
            rt_error(EK_UNDEFINED_NAME, g_trace_current_line, "module cache publication failed");
        *module = eigs_module_ns_env(cached);
        val_decref(ns);
        ns = cached;
    }
    return ns;
}

/* ---- boxed module-global `local` shadow (#86, F-OURO-35) ----
 * The VM's chain walk in miniature: once `local NAME is <boxed>` has
 * EXECUTED in this call, the frame binding (__eigs_l) wins; before it (and
 * in calls where the decl never runs), the module binding (__eigs_g)
 * serves reads and plain writes. env_get returns C NULL only for
 * "unbound" (a bound null is a VAL_NULL Value), so binding presence IS
 * the dispatch — which makes pre-decl occurrences, iteration carry,
 * block-outliving shadows, re-decls and per-call freshness exact without
 * any compile-time occurrence analysis (all oracle-probed at v0.39.0).
 *
 * The generated code uses aot_get_sh, aot_getb_sh (borrowed, for arguments) and
 * aot_home_sh, macros at the end of this file: `c` remembers where the module's
 * binding is. The call's own one is looked up each time, if it has any. */
static inline int aot_has_own(Env *l) {
    return l && (l->count || l->parent);
}
static inline uint32_t aot_name_hash(const char *name, AotNameIC *c) {
    if (c->h) return c->h;
    uint32_t h = env_hash_name(name);
    if (!g_vm_multithreaded) c->h = h;         /* threads share the cache */
    return h;
}
static inline Value *aot_own_value(Env *l, const char *name, AotNameIC *c) {
    return aot_has_own(l) ? env_get_hashed(l, name, aot_name_hash(name, c)) : NULL;
}
static Value *aot_shadow_get(Env *l, Env *g, const char *name, AotNameIC *c) {
    Value *v = aot_own_value(l, name, c);
    if (v) { val_incref(v); return v; }
    return aot_get_named_ic(g, name, c);
}
static Value *aot_shadow_getb(Env *l, Env *g, const char *name, AotNameIC *c) {
    Value *v = aot_own_value(l, name, c);
    if (v) return v;
    return aot_getb_named_ic(g, name, c);
}
/* plain (non-`local`) write to a shadow name: the shadow if bound, else
 * the module binding — the VM's SET_NAME chain walk, which makes a variable
 * of the function when neither exists. */
static Env *aot_shadow_home(Env *l, Env *g, const char *name, AotNameIC *c) {
    if (aot_own_value(l, name, c)) return l;
    if (g == g_global_env && !g_vm_multithreaded)
        return aot_name_slot(g, name, c) ? g : l;
    int idx = -1, depth = 0;
    Env *at = env_resolve_chain(g, name, aot_name_hash(name, c), &idx, &depth);
    /* Only the program's own files replace a builtin (env_resolve_store). */
    return !at || (at == g_builtin_env && g != g_global_env) ? l : g;
}

/* A call that has assigned such a variable remembers in `at` where it is: NULL
 * before that. */
#define AOT_FOUND(at, search) ((at) ? (at) : ((at) = (search)))
static inline Value *aot_get_at(Env *at, Env *l, const char *name, AotNameIC *c) {
    return at == l ? aot_get_ic(l, name, c) : aot_get_named_ic(at, name, c);
}
static inline Value *aot_getb_at(Env *at, Env *l, const char *name, AotNameIC *c) {
    return at == l ? aot_getb_ic(l, name, c) : aot_getb_named_ic(at, name, c);
}

/* forward declarations: the out-of-line bodies live further down, next to the
 * other dict/index helpers they belong with. */
static Value *aot_dot_get_tb_slow(Value *target, const char *key, int *ic, const char **ick);
static double aot_dot_num_tb_slow(Value *target, const char *key, int *ic, const char **ick, const char *site);
static void   aot_dot_set_num_tb_slow(Value *target, const char *key, double d, int *ic, const char **ick);
static Value *aot_index_get_ib_slow(Value *target, double d);

/* ---- inlinable fast paths (#133) -----------------------------------------
 * The three dict-field helpers plus the integer index read are 20.8% of DMG's
 * runtime across 968 call sites, and each was a plain out-of-line `static`:
 * every access paid a real call for what is, on a cache hit, a bounds check, a
 * pointer compare and an array index. Split them — an inlinable fast path that
 * handles exactly the hit, and the original body kept out of line behind
 * `noinline` so the fast path stays small enough not to cost I-cache on a
 * machine where that is the binding constraint.
 *
 * Semantics are unchanged BY CONSTRUCTION: every case the fast path does not
 * itself answer (wrong type, cold cache, missing key, negative or non-integral
 * index, a shared or non-numeric slot) falls through to the untouched original.
 * There is no second implementation to keep in step. */
/* (#1665 arm D) an OWNED read of a container slot: list_get_owned /
 * dict_value_get_owned semantics (slot_to_value), with the reference case --
 * the old `val_incref(items[i])` -- kept inline; slot_to_value is out of line
 * in eigenscript.c. */
static inline Value *aot_slot_owned(EigsSlot s) {
    if (__builtin_expect(slot_is_heap(s), 1)) { Value *v = slot_as_ptr(s); val_incref(v); return v; }
    return slot_to_value(s);
}
static inline Value *aot_dot_get_tb_ic(Value *target, const char *key,
                                       int *ic, const char **ick) {
    if (__builtin_expect(target != NULL && target->type == VAL_DICT
                         && !target->module_ns, 1)) {
        int i = *ic;
        if (__builtin_expect(i >= 0 && i < target->data.dict.count
                             && target->data.dict.keys[i] == *ick, 1))
            return aot_slot_owned(dict_value_slot(target, i));
    }
    return aot_dot_get_tb_slow(target, key, ic, ick);
}
/* ouroboros#233 tier 1a, cold path -- DELIBERATELY A SEPARATE noinline
 * FUNCTION, and this is a measured requirement rather than tidiness.
 *
 * The first cut wrote these two locals inline in aot_dot_num_tb_si and
 * passed &ic/&ick to the slow path. Taking the address of a local forces
 * it into a stack slot, a stack slot brings a frame, and a frame brings
 * the -fstack-protector-strong canary that build.sh compiles the runtime
 * with. All of that lands on the HOT path, which never executes any of it:
 *
 *   aot_dot_num_tb_ic   leaf, no frame, 0 canary refs   21 insn hot path
 *   aot_dot_num_tb_si   0x28 frame, 2 canary refs       22 insn hot path
 *
 * So the version that deleted NINE guard instructions came out one
 * instruction LONGER, and measured -1.0 Ir/cycle against a predicted -17.
 * The win that did show up (-6.04) was entirely in the CALLER, which no
 * longer materialises &__icN and &__ickN per call.
 *
 * Keeping the cold path out of line restores the leaf property. Re-deriving
 * by NAME here is also load-bearing: a record that is somehow not the shape
 * the emitter proved still produces the right answer and the right error,
 * rather than a wrong number. */
static __attribute__((noinline)) double aot_dot_num_si_cold(Value *target, const char *key,
                                                            const char *site) {
    int ic = -1; const char *ick = 0;
    return aot_dot_num_tb_slow(target, key, &ic, &ick, site);
}

/* ouroboros#233 tier 1a -- STATIC FIELD INDEX.
 *
 * The IC below caches an index and then re-proves it on every read: bounds
 * check plus a key-pointer compare, 1.9 times per emulated DMG cycle at
 * ~20.6 instructions a go. When the compiler knows the index at the call
 * site, all of that is deletable, and the deletion is sound on a property
 * of the runtime rather than of any one program:
 *
 *   dict_set_hashed_raw UPDATES an existing key in place at its index and
 *   APPENDS a new one at count++. Nothing reorders. The ONLY operation
 *   that moves an existing key is dict_remove (it shifts the tail down),
 *   and dict_remove has exactly one caller in the whole runtime -- the
 *   builtin of the same name.
 *
 * So for a program that never calls `dict_remove`, a key at position i in
 * the constructing dict literal stays at position i forever, and because
 * count only ever grows from the literal's key count, i < count holds for
 * the life of the program. That is why there is no bounds check here: it
 * is not omitted, it is discharged by the same whole-program predicate the
 * emitter checks before it may emit this call at all.
 *
 * The VAL_DICT test stays. The field maps say which FIELDS a record has,
 * not that a binding always holds a record, so the type is still a runtime
 * question -- that is tier 1b, and it is the other ~5 instructions.
 *
 * `key` and `site` are carried for the slow path's error message only, so a
 * miss reports the same diagnostic the IC would have. */
static inline double aot_dot_num_tb_si(Value *target, const char *key,
                                       int idx, const char *site) {
    if (__builtin_expect(target != NULL && target->type == VAL_DICT
                         && !target->module_ns, 1)) {
        double d;
        if (__builtin_expect(aot_slot_num_if(dict_value_slot(target, idx), &d), 1)) return d;
    }
    return aot_dot_num_si_cold(target, key, site);
}

static inline double aot_dot_num_tb_ic(Value *target, const char *key,
                                       int *ic, const char **ick, const char *site) {
    if (__builtin_expect(target != NULL && target->type == VAL_DICT
                         && !target->module_ns, 1)) {
        int i = *ic;
        if (__builtin_expect(i >= 0 && i < target->data.dict.count
                             && target->data.dict.keys[i] == *ick, 1)) {
            double v;
            if (aot_slot_num_if(dict_value_slot(target, i), &v)) return v;
        }
    }
    return aot_dot_num_tb_slow(target, key, ic, ick, site);
}
static inline void aot_dot_set_num_tb_ic(Value *target, const char *key, double d,
                                         int *ic, const char **ick) {
    if (__builtin_expect(target != NULL && target->type == VAL_DICT
                         && !target->module_ns, 1)) {
        int i = *ic;
        if (__builtin_expect(i >= 0 && i < target->data.dict.count
                             && target->data.dict.keys[i] == *ick, 1)) {
            /* The immediate float guard and store must stay adjacent.
             * A general number check would also accept boxed integers. */
            if (slot_is_f64(dict_value_slot(target, i))) {
                dict_value_rewrite_f64_over_f64(target, i, d);
                return;
            }
        }
    }
    aot_dot_set_num_tb_slow(target, key, d, ic, ick);
}
static inline int aot_idx_is_int(double d, int *out);
static inline Value *aot_index_get_ib(Value *target, double d) {
    if (__builtin_expect(target != NULL && target->type == VAL_LIST, 1)) {
        int i = 0;
        if (!aot_idx_is_int(d, &i)) i = -1;
        if (__builtin_expect((double)i == d && i >= 0
                             && i < (long)target->data.list.count, 1)) {
            /* Owned element: a fresh box for a numeric slot, the element's
             * own reference otherwise (a null slot reads as the null
             * singleton, as the slow path's make_null() does). */
            return aot_slot_owned(list_slot(target, (int)i));
        }
    }
    return aot_index_get_ib_slow(target, d);
}

/* ---- truthiness (consumes) ---- */
static int aot_truthy(Value *v) { int t = is_truthy(v); val_decref(v); return t; }

/* ---- string literal ---- */
/* Only emitted C literals reach this macro. */
#define aot_str(literal) make_str_len((literal), sizeof(literal) - 1)

/* ---- arithmetic / compare: consume operands, return owned ---- */
/* (#1637, round 4) a dict literal with a computed key, as vm.c's OP_DICT:
 * every key and value is already evaluated (owned; key0, val0, key1, ...).
 * A non-string key raises "dict key must be a string, got T" naming the
 * LAST such key (OP_DICT's rt_error does not unwind, so the last message
 * stands); otherwise the pairs are set in order. */
static Value *aot_dict_lit_dyn(int n, Value **ks, Value **vs) {
    Value *d = make_dict(n);
    const char *bad = NULL;
    int nul = 0;
    for (int i = 0; i < n; i++) {
        if (ks[i]->type != VAL_STR) { bad = val_type_name(ks[i]->type); nul = 0; }
        else if (val_str_has_nul(ks[i])) nul = 1;
        else dict_set(d, ks[i]->data.str, vs[i]);
    }
    for (int i = 0; i < n; i++) { val_decref(ks[i]); val_decref(vs[i]); }
    if (nul) {
        val_decref(d);
        rt_error(EK_VALUE, g_trace_current_line, "dict key contains NUL");
        return make_null();
    }
    if (bad) {
        val_decref(d);
        rt_error(EK_TYPE, g_trace_current_line, "dict key must be a string, got %s", bad);
        return make_null();
    }
    return d;
}

/* Compiled language functions use the native builtin calling convention.
 * Numeric and ordered operators only inspect a function's kind to report
 * an operand error. Give those operators its language kind; equality still
 * receives the actual objects so identity is preserved. */
static inline EigsSlot aot_operator_operand(Value *v) {
    static Value fn_kind = {.type = VAL_FN};
    if (v && v->type == VAL_BUILTIN && eigs_native_fn_name(v->data.builtin))
        return slot_from_heap(&fn_kind);
    return eigs_container_slot(v);
}

/* Native int64 locals use the VM's checked arithmetic. The fast path
 * has no boxing or reference-count traffic. Overflow unwinds exactly like
 * the boxed operator, including a catch in generated code. */
#define AOT_I64_BIN(name, operation, symbol)                                 \
    static inline int64_t name(int64_t a, int64_t b) {                       \
        int64_t result;                                                      \
        if (!operation(a, b, &result)) return result;                         \
        rt_error(EK_VALUE, g_trace_current_line, "integer overflow in '" symbol "'"); \
        return 0;                                                            \
    }
AOT_I64_BIN(aot_i64_add, __builtin_add_overflow, "+")
AOT_I64_BIN(aot_i64_sub, __builtin_sub_overflow, "-")
AOT_I64_BIN(aot_i64_mul, __builtin_mul_overflow, "*")
#undef AOT_I64_BIN

static inline int64_t aot_i64_neg(int64_t x) {
    if (x == INT64_MIN) {
        rt_error(EK_VALUE, g_trace_current_line, "integer overflow in unary '-'");
        return 0;
    }
    return -x;
}
/* `//` rounds down, and the remainder has the divisor's sign. */
static inline int64_t aot_i64_div(int64_t a, int64_t b) {
    if (b == 0) {
        rt_error(EK_VALUE, g_trace_current_line, "division by zero");
        return 0;
    }
    if (b == -1 && a == INT64_MIN) {
        rt_error(EK_VALUE, g_trace_current_line, "integer overflow in '//'");
        return 0;
    }
    int64_t rest = a % b;
    return a / b - (rest != 0 && ((rest < 0) != (b < 0)));
}
static inline int64_t aot_i64_mod(int64_t a, int64_t b) {
    if (b == 0) {
        rt_error(EK_VALUE, g_trace_current_line, "modulo by zero");
        return 0;
    }
    int64_t rest = b == -1 ? 0 : a % b;
    return rest != 0 && ((rest < 0) != (b < 0)) ? rest + b : rest;
}
/* The same for packed loops: 1 if the operation raises. */
static inline int aot_lane_quotient(int64_t a, int64_t b, int64_t *result) {
    if (b == 0 || (b == -1 && a == INT64_MIN)) return 1;
    *result = aot_i64_div(a, b);
    return 0;
}
static inline int aot_lane_rest(int64_t a, int64_t b, int64_t *result) {
    if (b == 0) return 1;
    *result = aot_i64_mod(a, b);
    return 0;
}

/* + - * and the comparisons of two integers, by far the commonest operands.
 * Returns 0 for every other operator and on overflow: the runtime does those. */
static inline __attribute__((always_inline)) int aot_int_binary(EigsOperator op, int64_t x, int64_t y,
                                                                int64_t *number, int *truth) {
    *truth = -1;
    switch (op) {
    case EIGS_OP_ADD: return !__builtin_add_overflow(x, y, number);
    case EIGS_OP_SUB: return !__builtin_sub_overflow(x, y, number);
    case EIGS_OP_MUL: return !__builtin_mul_overflow(x, y, number);
    case EIGS_OP_EQ: *truth = x == y; return 1;
    case EIGS_OP_NE: *truth = x != y; return 1;
    case EIGS_OP_LT: *truth = x < y; return 1;
    case EIGS_OP_LE: *truth = x <= y; return 1;
    case EIGS_OP_GT: *truth = x > y; return 1;
    case EIGS_OP_GE: *truth = x >= y; return 1;
    default: return 0;
    }
}

/* Generated operators adopt their arguments. The runtime borrows operands
 * and produces an owned slot; release all three even on a caught error. */
static __attribute__((noinline)) Value *aot_binary_any(EigsOperator op, Value *a, Value *b) {
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    int equality = op == EIGS_OP_EQ || op == EIGS_OP_NE;
    EigsSlot result = eigs_op_binary(op, equality ? eigs_container_slot(a) : aot_operator_operand(a),
                                         equality ? eigs_container_slot(b) : aot_operator_operand(b));
    aot_error_silence_end(&silence);
    val_decref(a);
    val_decref(b);
    if (g_has_error) { slot_decref(result); aot_error_exit(); }
    Value *value = slot_to_value(result);
    slot_decref(result);
    return value;
}
static inline __attribute__((always_inline)) Value *aot_binary(EigsOperator op, Value *a, Value *b) {
    int64_t x, y, number;
    int truth;
    if (__builtin_expect(aot_int_pair(a, b, &x, &y), 1) && aot_int_binary(op, x, y, &number, &truth)) {
        val_decref(b);
        if (truth < 0) return aot_int_reuse(a, number);
        val_decref(a);
        return make_bool(truth);
    }
    return aot_binary_any(op, a, b);
}
#define AOT_BINARY(name, opcode) \
    static inline Value *name(Value *a, Value *b) { return aot_binary(opcode, a, b); }
AOT_BINARY(aot_eq, EIGS_OP_EQ)
AOT_BINARY(aot_ne, EIGS_OP_NE)
AOT_BINARY(aot_add, EIGS_OP_ADD)
AOT_BINARY(aot_sub, EIGS_OP_SUB)
AOT_BINARY(aot_mul, EIGS_OP_MUL)
AOT_BINARY(aot_div, EIGS_OP_DIV)
AOT_BINARY(aot_idiv, EIGS_OP_IDIV)
AOT_BINARY(aot_mod, EIGS_OP_MOD)
AOT_BINARY(aot_band, EIGS_OP_BAND)
AOT_BINARY(aot_bor, EIGS_OP_BOR)
AOT_BINARY(aot_bxor, EIGS_OP_BXOR)
AOT_BINARY(aot_bshl, EIGS_OP_SHL)
AOT_BINARY(aot_bshr, EIGS_OP_SHR)
AOT_BINARY(aot_lt, EIGS_OP_LT)
AOT_BINARY(aot_gt, EIGS_OP_GT)
AOT_BINARY(aot_le, EIGS_OP_LE)
AOT_BINARY(aot_ge, EIGS_OP_GE)
#undef AOT_BINARY

/* Specialized (unboxed double) div/mod. Single-eval helpers so the emitter
   doesn't have to duplicate the operand expressions. */
static inline double aot_ddiv(double a, double b) { return num_guard(a / b); }
/* (round 134, #192) the VM's ARITH_FAST sets EIGS_MATH_UNDERFLOW when a
 * product or quotient of two nonzero operands is exactly zero; num_guard
 * sees only the result, so these two see both operands. Emitted only when
 * the program reads math_flags (the mention gate), so hot loops that never
 * ask keep the bare num_guard form. */
static inline double aot_mul_uf(double a, double b) {
    double r = num_guard(a * b);
    if (r == 0.0 && a != 0.0 && b != 0.0) g_math_flags |= EIGS_MATH_UNDERFLOW;
    return r;
}
static inline double aot_ddiv_uf(double a, double b) {
    double r = num_guard(a / b);
    if (r == 0.0 && a != 0.0 && isfinite(a) && isfinite(b)) g_math_flags |= EIGS_MATH_UNDERFLOW;
    return r;
}
static inline double aot_dmod(double a, double b) {
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    EigsSlot result = eigs_op_binary(EIGS_OP_MOD, slot_from_f64(a), slot_from_f64(b));
    aot_error_silence_end(&silence);
    if (g_has_error) aot_error_exit();
    return aot_slot_num_proven(result);
}
static inline double aot_f64_div(double a, double b) {
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    EigsSlot result = eigs_op_binary(EIGS_OP_IDIV, slot_from_f64(a), slot_from_f64(b));
    aot_error_silence_end(&silence);
    if (g_has_error) aot_error_exit();
    return aot_slot_num_proven(result);
}

static const char *aot_cmp_type_name(Value *v) {
    return v ? val_type_name(v->type) : "null";
}

/* ---- comparison against a numeric operand, without the boxes (#130) -------
 * DMG's emulation loop is full of `cpu.halted == 1`, `mem.x > 0`, and the
 * emitter rendered every one of them fully boxed:
 *
 *   aot_truthy(aot_eq(aot_dot_get_ic(cpu, "halted"), make_float(1)))
 *
 * — a box for the literal, a box for the result, and two frees, per
 * conditional, several times per emulated instruction. make_float called
 * DIRECTLY from run_headless_loop was 5.66% of runtime.
 *
 * The `_n` forms take the numeric side as a C double and the `_t` forms
 * return a C int for condition position. Semantics are unchanged, including
 * for a non-numeric left operand: equality falls back to values_equal against
 * a stack numeric view (aot_num_view), and the ordering forms
 * fall back to the raising AOT_CMP path. A null or string field still
 * compares false rather than dying — which is why this is not simply
 * "treat dict fields as numeric". */
/* #1637: equality is the VM's values_equal_op, which RAISES on a bool/number
 * pair (at any depth of a list or dict) naming the operator it was asked
 * with -- so `!=` passes "!=", and the raise is checked right after the
 * runtime call (values_equal records the error; it cannot exit). */
/* An allocation-free numeric Value facade on the caller's stack (#1665 arm D:
 * container.h's EigsView). It carries the view sentinel refcount, so a
 * consuming helper's val_decref only moves the count and never frees stack
 * memory; it must never be retained. Built from the raw double, never from a
 * slot encoding (a default NaN's bits are SLOT_NULL_BITS). */
static inline Value *aot_num_view(EigsView *w, double d) {
    memset(w, 0, sizeof *w);
    aot_num_init(&w->v, d);
    w->v.refcount = EIGS_VIEW_RC;
    return &w->v;
}
static inline int aot_veq_op(Value *a, Value *b, const char *op) {
    AotErrorSilence __es; aot_error_silence_begin(&__es);
    int e = values_equal_op(a, b, op);
    aot_error_silence_end(&__es);
    if (__builtin_expect(g_has_error, 0)) aot_error_exit();
    return e;
}
static inline int aot_eq_op_n_t(Value *a, double b, const char *op) {
    if (a && a->type == VAL_FLOAT) { int e = (aot_num_proven(a) == b); val_decref(a); return e; }
    EigsView bv;
    int e = aot_veq_op(a, aot_num_view(&bv, b), op);
    val_decref(a);
    return e;
}
static inline int    aot_eq_n_t(Value *a, double b){ return aot_eq_op_n_t(a, b, "=="); }
static inline Value *aot_eq_n(Value *a, double b)  { return make_bool(aot_eq_op_n_t(a, b, "==")); }
static inline int    aot_ne_n_t(Value *a, double b){ return !aot_eq_op_n_t(a, b, "!="); }
static inline Value *aot_ne_n(Value *a, double b)  { return make_bool(!aot_eq_op_n_t(a, b, "!=")); }
/* The mirrored forms (`<numeric> == <expr>`): the raise names the operands in
 * SOURCE order (`1 != flag` is "num and bool"), so the numeric side is the
 * LEFT operand of the comparison. */
static inline int aot_eq_op_nl_t(Value *b, double a, const char *op) {
    if (b && b->type == VAL_FLOAT) { int e = (a == aot_num_proven(b)); val_decref(b); return e; }
    EigsView av;
    int e = aot_veq_op(aot_num_view(&av, a), b, op);
    val_decref(b);
    return e;
}
static inline int    aot_eq_nl_t(Value *b, double a){ return aot_eq_op_nl_t(b, a, "=="); }
static inline Value *aot_eq_nl(Value *b, double a)  { return make_bool(aot_eq_op_nl_t(b, a, "==")); }
static inline int    aot_ne_nl_t(Value *b, double a){ return !aot_eq_op_nl_t(b, a, "!="); }
static inline Value *aot_ne_nl(Value *b, double a)  { return make_bool(!aot_eq_op_nl_t(b, a, "!=")); }

#define AOT_CMP_N(NAME, BASE, OP) \
    static inline int NAME##_t(Value *a, double b) { \
        if (a && a->type == VAL_FLOAT) { int r = (aot_num_proven(a) OP b) ? 1 : 0; val_decref(a); return r; } \
        EigsView bv; \
        return aot_truthy(BASE(a, aot_num_view(&bv, b))); } \
    static inline Value *NAME(Value *a, double b) { return make_bool(NAME##_t(a, b)); }
AOT_CMP_N(aot_lt_n, aot_lt, <)
AOT_CMP_N(aot_gt_n, aot_gt, >)
AOT_CMP_N(aot_le_n, aot_le, <=)
AOT_CMP_N(aot_ge_n, aot_ge, >=)

/* Mirrored forms: `<numeric> OP <expr>`, numeric side on the LEFT. The
 * fallback must NOT delegate to the swapped operator: the raise names both
 * operand types AND the operator, so `1 < "a"` has to report
 * `cannot compare num and str with '<'`, not `str and num with '>'`
 * (t65_cmp_mixed_err caught exactly that). Keep the order, keep the op. */
#define AOT_CMP_NL(NAME, BASE, OP) \
    static inline int NAME##_t(Value *b, double a) { \
        if (b && b->type == VAL_FLOAT) { int r = (a OP aot_num_proven(b)) ? 1 : 0; val_decref(b); return r; } \
        EigsView av; \
        return aot_truthy(BASE(aot_num_view(&av, a), b)); } \
    static inline Value *NAME(Value *b, double a) { return make_bool(NAME##_t(b, a)); }
AOT_CMP_NL(aot_lt_nl, aot_lt, <)
AOT_CMP_NL(aot_gt_nl, aot_gt, >)
AOT_CMP_NL(aot_le_nl, aot_le, <=)
AOT_CMP_NL(aot_ge_nl, aot_ge, >=)

/* ---- fully borrowed field-compare (#130) ---------------------------------
 * After the boxes came out of the comparisons, what was left on top of the
 * profile was pure bookkeeping: aot_dot_get_ic 11.0% with val_incref +
 * val_decref another 12.3%. A read like `mem.tima_reload_pending > 0` did
 * FOUR refcount operations — incref the target because the reader consumes
 * it, incref the result, decref the target, decref the result — every one of
 * which is provably balanced within a single expression.
 *
 * When the target is a plain C Value* variable (a dict/buffer/generic local or
 * parameter, never a temporary) it is live for the whole expression, and the
 * result is a slot of that dict which nothing in the comparison can free. So
 * borrow both. A missing key borrows as C NULL; the helpers below substitute
 * the null singleton so `null == 1` is false and `null < 1` raises naming
 * "null", exactly as the owned path does. */
static inline int aot_eq_op_nb_t(Value *a, double b, const char *op) {
    if (a && a->type == VAL_FLOAT) return aot_num_proven(a) == b;
    EigsView bv;
    return aot_veq_op(a ? a : make_null(), aot_num_view(&bv, b), op);
}
static inline int aot_eq_nb_t(Value *a, double b) { return aot_eq_op_nb_t(a, b, "=="); }
static inline int aot_ne_nb_t(Value *a, double b) { return !aot_eq_op_nb_t(a, b, "!="); }
static inline int aot_eq_op_nlb_t(Value *b, double a, const char *op) {
    if (b && b->type == VAL_FLOAT) return a == aot_num_proven(b);
    EigsView av;
    return aot_veq_op(aot_num_view(&av, a), b ? b : make_null(), op);
}
static inline int aot_eq_nlb_t(Value *b, double a) { return aot_eq_op_nlb_t(b, a, "=="); }
static inline int aot_ne_nlb_t(Value *b, double a) { return !aot_eq_op_nlb_t(b, a, "!="); }

#define AOT_CMP_NB(NAME, BASE, OP) \
    static inline int NAME(Value *a, double b) { \
        if (a && a->type == VAL_FLOAT) return (aot_num_proven(a) OP b) ? 1 : 0; \
        EigsView bv; \
        val_incref(a); /* BASE consumes both arguments. */ \
        return aot_truthy(BASE(a ? a : make_null(), aot_num_view(&bv, b))); }
#define AOT_CMP_NBL(NAME, BASE, OP) \
    static inline int NAME(Value *b, double a) { \
        if (b && b->type == VAL_FLOAT) return (a OP aot_num_proven(b)) ? 1 : 0; \
        EigsView av; \
        val_incref(b); /* BASE consumes both arguments. */ \
        return aot_truthy(BASE(aot_num_view(&av, a), b ? b : make_null())); }
AOT_CMP_NB(aot_lt_nb_t, aot_lt, <)
AOT_CMP_NB(aot_gt_nb_t, aot_gt, >)
AOT_CMP_NB(aot_le_nb_t, aot_le, <=)
AOT_CMP_NB(aot_ge_nb_t, aot_ge, >=)
AOT_CMP_NBL(aot_lt_nlb_t, aot_lt, <)
AOT_CMP_NBL(aot_gt_nlb_t, aot_gt, >)
AOT_CMP_NBL(aot_le_nlb_t, aot_le, <=)
AOT_CMP_NBL(aot_ge_nlb_t, aot_ge, >=)

/* (#1665 arm D) the same borrowed field compares over a dict-value SLOT.
 * A numeric field is an immediate with no Value to borrow, so the field
 * read hands over the slot itself (aot_dot_borrow_slot_ic; a missing key is
 * the null slot) and a number compares as a C double with no box at all.
 * Anything else is the slot's own reference (or the null/bool singleton)
 * and takes the Value form above, so every fallback and raise is shared. */
#define AOT_CMP_NBS(NAME, VFORM, OP) \
    static inline int NAME(EigsSlot a, double b) { \
        double x; \
        if (slot_f64_value(a, &x)) return (x OP b) ? 1 : 0; \
        EigsView view; return VFORM(slot_view(a, &view), b); }
#define AOT_CMP_NBSL(NAME, VFORM, OP) \
    static inline int NAME(EigsSlot b, double a) { \
        double x; \
        if (slot_f64_value(b, &x)) return (a OP x) ? 1 : 0; \
        EigsView view; return VFORM(slot_view(b, &view), a); }
AOT_CMP_NBS(aot_eq_nbs_t, aot_eq_nb_t, ==)
AOT_CMP_NBS(aot_ne_nbs_t, aot_ne_nb_t, !=)
AOT_CMP_NBS(aot_lt_nbs_t, aot_lt_nb_t, <)
AOT_CMP_NBS(aot_gt_nbs_t, aot_gt_nb_t, >)
AOT_CMP_NBS(aot_le_nbs_t, aot_le_nb_t, <=)
AOT_CMP_NBS(aot_ge_nbs_t, aot_ge_nb_t, >=)
AOT_CMP_NBSL(aot_eq_nlbs_t, aot_eq_nlb_t, ==)
AOT_CMP_NBSL(aot_ne_nlbs_t, aot_ne_nlb_t, !=)
AOT_CMP_NBSL(aot_lt_nlbs_t, aot_lt_nlb_t, <)
AOT_CMP_NBSL(aot_gt_nlbs_t, aot_gt_nlb_t, >)
AOT_CMP_NBSL(aot_le_nlbs_t, aot_le_nlb_t, <=)
AOT_CMP_NBSL(aot_ge_nlbs_t, aot_ge_nlb_t, >=)


/* ---- numeric buffers (VAL_BUFFER = double[] + count) ---- */
/* Index resolution mirrors vm_index_is_int + vm_index_resolve: integer-only,
   negative indexes count from the end, bounds-checked. (Those runtime fns are
   static to vm.c, so replicated here.) */
/* Type guard: the compiler's buffer class is inferred from usage, so an
   out-of-envelope input (a string or list reaching a buf-classified param)
   would otherwise misread the value union — a silent wrong number. Loud beats
   silent; in-envelope programs never take the branch (predictable, cold). */
/* (#86) Buffer ops name the offending VALUE. The wrapper macros at the end
 * of this block stringify the first argument's token text, so a failure
 * reports the C variable (which is the .eigs name) with no emitter change:
 *     buffer op on a non-buffer value: `asg` is str
 */
static void aot_buf_expect_at(Value *b, const char *site) {
    if (!b || b->type != VAL_BUFFER) {
        fprintf(stderr, "buffer op on a non-buffer value: `%s` is %s\n",
                site, b ? val_type_name(b->type) : "null");
        exit(1);
    }
}
static void aot_buf_expect(Value *b) { aot_buf_expect_at(b, "?"); }
/* (round 80) these deaths carry the "Error path:N:" frame the VM's raises
 * print -- the bare fprintf form failed the _err tier's normalization on
 * the frame prefix alone (line number is blanked by the normalizer; the
 * prefix is semantics). Line is g_trace_current_line: 0 unless traced,
 * per the documented siting contract. */
/* (round 97) The raise names the CONTAINER KIND. The bt class is
 * "indexable value" and lists route through this helper, but it carried a
 * single hardcoded "buffer index ..." text, so an out-of-range LIST index
 * said "buffer index 5 out of range (length 3)" where the VM says
 * "index 5 out of range (list length 3)". Same rc, different text -- and
 * the _err tier compares text. The generic aot_index_get family already
 * keeps the two apart; this one now takes the kind from its caller. */
/* EigenScript #2150 (v0.48.0, closing #2136): every out-of-range index,
 * slice and dispatch message names the value the program SUPPLIED, spelled
 * as `print of` spells numbers (eigs_num_text) -- not the clamped C int and
 * not the negative-resolved one. vm.c's raise_index_range/raise_slice_range,
 * mirrored; callers pass the original double. */
static void aot_number_text(char *buf, size_t size, EigsNum n) {
    if (n.is_int) eigs_int_text(buf, size, n.value.i64);
    else eigs_num_text(buf, size, n.value.f64);
}
static void aot_raise_typed_index_range(const char *kind, EigsNum index,
                                        const char *length_kind, long length) {
    char text[32];
    aot_number_text(text, sizeof(text), index);
    rt_error(EK_INDEX, g_trace_current_line, "%s %s out of range (%s %ld)",
             kind, text, length_kind, length);
}
static void aot_raise_index_range(const char *kind, double d,
                                  const char *length_kind, long length) {
    aot_raise_typed_index_range(kind, (EigsNum){.value.f64 = d}, length_kind, length);
}
static void aot_raise_slice_range(double start, double end, long length) {
    char start_text[32], end_text[32];
    eigs_num_text(start_text, sizeof(start_text), start);
    eigs_num_text(end_text, sizeof(end_text), end);
    rt_error(EK_INDEX, g_trace_current_line, "slice %s:%s out of range (length %ld)",
             start_text, end_text, length);
}
/* The VM checks exact int64 representability before clamping for its C index. */
static inline int aot_idx_is_int(double d, int *out) {
    return vm_index_is_int(d, out);
}
/* A subscript's integrality check owns its diagnostic, including NaN and
 * infinity. The general numeric-argument accessor rejects those earlier. */
static inline EigsNum aot_subscript_number(const Value *v) {
    EigsNum index = {0};
    eigs_number_read(v, &index, "index");
    return index;
}
static inline int aot_index_number(EigsNum n, int *out) {
    if (!n.is_int) return aot_idx_is_int(n.value.f64, out);
    *out = n.value.i64 < INT_MIN ? INT_MIN : n.value.i64 > INT_MAX ? INT_MAX : (int)n.value.i64;
    return 1;
}
static long aot_idx_k(double d, int count, int is_list) {
    int ii;
    if (!aot_idx_is_int(d, &ii)) aot_refuse_float("index must be an integer", d);
    long i = ii;
    if (i < 0) i += count;
    if (i < 0 || i >= count) {
        if (is_list) aot_raise_index_range("index", d, "list length", count);
        else         aot_raise_index_range("buffer index", d, "length", count);
    }
    return i;
}
static inline long aot_idx(double d, int count) { return aot_idx_k(d, count, 0); }
/* (round 185, #202) the AOT-model-violation diagnostics -- a value the
 * compiler classified numeric that is not one at runtime -- were hard exits
 * with AOT-only text, the one class a `try` could not catch after round 153.
 * They are now rt_error(EK_TYPE, ...): catchable, the VM's kind
 * (type_mismatch: the VM raises the consuming operator's own type error at
 * the same point), the AOT's text (a ledgered wording difference; the VM
 * cannot name the site). Uncaught, the process still exits 1 with the text. */
/* The "buf" class is really INDEXABLE VALUE: inference assigns it from
 * `x[i]` / `len of x` usage, and in consumer code the runtime value is as
 * often a VAL_LIST of numbers as a VAL_BUFFER (EigenMiniSat's DIMACS
 * `parts[i]`). Mirror the VM's polymorphic indexing rather than asserting
 * one representation — same rule aot_buf_len already follows for strings. */
static double aot_list_num_at(Value *b, long i, const char *site) {
    double d;
    if (aot_slot_num_if(list_slot(b, (int)i), &d)) return d;
    ValType t = list_elem_type(b, (int)i);
    rt_error(EK_TYPE, g_trace_current_line, "non-numeric element in `%s`[%ld] (%s)",
            site, i, val_type_name(t));
    aot_unproven_number("a value", (int)t);
}
static double aot_buf_get_at(Value *b, double idx, const char *site) {
    if (b && b->type == VAL_LIST) return aot_list_num_at(b, aot_idx_k(idx, b->data.list.count, 1), site);
    aot_buf_expect_at(b, site); return aot_buffer_read_num(b, aot_idx(idx, b->data.buffer.count));
}
static inline void aot_buffer_store(Value *buffer, int i, double value) {
    /* Storage preserves IEEE values. Arithmetic and conversions own traps. */
    buffer->data.buffer.data[i] = value;
}
static void   aot_buf_set_at(Value *b, double idx, double v, const char *site) {
    if (b && b->type == VAL_LIST) {
        long i = aot_idx_k(idx, b->data.list.count, 1);
        list_set_f64(b, (int)i, v);   /* guarded immediate; old slot released after */
        return;
    }
    aot_buf_expect_at(b, site); aot_buffer_store(b, aot_idx(idx, b->data.buffer.count), v);
}
/* Integer-index fast path: the index was computed in native `long` arithmetic
   (provably-integer induction vars + dimensions), so skip the float integer
   check. Negative-resolve + bounds-check still mirror the VM. */
static long aot_idx_ik(long i, int count, int is_list) {
    long orig = i;
    if (i < INT_MIN) i = INT_MIN;
    else if (i > INT_MAX) i = INT_MAX;
    if (i < 0) i += count;
    if (i < 0 || i >= count) {
        /* (round 97) name the container kind -- see aot_idx_k. */
        if (is_list) aot_raise_typed_index_range("index", (EigsNum){.is_int = 1, .value.i64 = orig}, "list length", count);
        else         aot_raise_typed_index_range("buffer index", (EigsNum){.is_int = 1, .value.i64 = orig}, "length", count);
    }
    return i;
}
static inline long aot_idx_i(long i, int count) { return aot_idx_ik(i, count, 0); }
static double aot_buf_get_i_at(Value *b, long idx, const char *site) {
    if (b && b->type == VAL_LIST) return aot_list_num_at(b, aot_idx_ik(idx, b->data.list.count, 1), site);
    aot_buf_expect_at(b, site); return aot_buffer_read_num(b, aot_idx_i(idx, b->data.buffer.count));
}
static void   aot_buf_set_i_at(Value *b, long idx, double v, const char *site) {
    if (b && b->type == VAL_LIST) {
        long i = aot_idx_ik(idx, b->data.list.count, 1);
        list_set_f64(b, (int)i, v);   /* guarded immediate; old slot released after */
        return;
    }
    aot_buf_expect_at(b, site); aot_buffer_store(b, aot_idx_i(idx, b->data.buffer.count), v);
}
static double aot_buf_len_at(Value *b, const char *site) {
    /* the buf class is a string/buffer union (checksum's `_blen of "abc"`,
     * EigenMiniSat's `_is_int_token`, #86): mirror the VM's `len` on both. */
    if (b && b->type == VAL_STR) return (double)val_str_len(b);
    if (b && b->type == VAL_LIST) return (double)b->data.list.count;
    aot_buf_expect_at(b, site);
    return (double)b->data.buffer.count;
}

/* Which version of a loop runs: compile.eigs, emit_if_buffers. */
static inline int aot_is_buffer(const Value *v) { return v && v->type == VAL_BUFFER; }

/* Token-stringifying wrappers: `aot_buf_get(asg, i)` reports `asg`. */
#define aot_buf_get(b, i)        aot_buf_get_at((b), (i), #b)
#define aot_buf_set(b, i, v)     aot_buf_set_at((b), (i), (v), #b)
#define aot_buf_get_i(b, i)      aot_buf_get_i_at((b), (i), #b)
#define aot_buf_set_i(b, i, v)   aot_buf_set_i_at((b), (i), (v), #b)
#define aot_buf_len(b)           aot_buf_len_at((b), #b)

/* dot of [a,b] = sum_i a[i]*b[i]. The `dot` builtin's spec leaves the summation
 * ASSOCIATION unspecified, which licenses this REASSOCIATED SIMD reduction:
 * AOT_VW parallel partial-sum lanes + horizontal sum + scalar tail. (A strict
 * left-to-right loop cannot vectorize — FP add is non-associative.) Per-lane
 * vguard + final num_guard keep the no-NaN/Inf invariant. Result agrees with
 * the VM within tolerance, not byte-for-byte — see aot/test/run.sh. */
/* (#1361) the reductions run the propagating guard and test the lanes ONCE
 * after the vector loop; a NaN lane (reachable: inf * 0 from a matmul
 * overflow, or a NaN element) raises under strict, and under EIGS_STRICT=0
 * the call is recomputed by the pre-#1361 loop verbatim (the _soft forms). */
static double __attribute__((noinline, cold)) aot_dot_soft(const double *ad, const double *bd, long n) {
    aot_vnan();
    long i = 0;
    aot_vec acc = aot_vset(0.0);
    for (; i + AOT_VW <= n; i += AOT_VW)
        acc = aot_vguard(aot_vadd(acc, aot_vguard(aot_vmul(aot_vload(ad + i), aot_vload(bd + i)))));
    double s = aot_vhsum(acc);
    for (; i < n; i++) s = num_guard(s + num_guard(ad[i] * bd[i]));
    return num_guard(s);
}
static double __attribute__((noinline, cold)) aot_sum_soft(const double *d, long n) {
    aot_vnan();
    long i = 0;
    aot_vec acc = aot_vset(0.0);
    for (; i + AOT_VW <= n; i += AOT_VW)
        acc = aot_vguard(aot_vadd(acc, aot_vload(d + i)));
    double s = aot_vhsum(acc);
    for (; i < n; i++) s = num_guard(s + d[i]);
    return num_guard(s);
}
static double __attribute__((noinline, cold)) aot_norm_soft(const double *d, long n) {
    aot_vnan();
    long i = 0;
    aot_vec acc = aot_vset(0.0);
    for (; i + AOT_VW <= n; i += AOT_VW) {
        aot_vec v = aot_vload(d + i);
        acc = aot_vguard(aot_vadd(acc, aot_vguard(aot_vmul(v, v))));
    }
    double s = aot_vhsum(acc);
    for (; i < n; i++) s = num_guard(s + num_guard(d[i] * d[i]));
    return num_guard(sqrt(s));
}
static inline double aot_dot_n(const double *ad, const double *bd, long n) {
    long i = 0;
    aot_vec acc = aot_vset(0.0);
    for (; i + AOT_VW <= n; i += AOT_VW)
        acc = aot_vguard(aot_vadd(acc, aot_vguard(aot_vmul(aot_vload(ad + i), aot_vload(bd + i)))));
    if (__builtin_expect(aot_vnanany(acc), 0)) return aot_dot_soft(ad, bd, n);
    double s = aot_vhsum(acc);
    for (; i < n; i++) s = num_guard(s + num_guard(ad[i] * bd[i]));
    return num_guard(s);
}
static inline double aot_sum_n(const double *d, long n) {
    long i = 0;
    aot_vec acc = aot_vset(0.0);
    for (; i + AOT_VW <= n; i += AOT_VW)
        acc = aot_vguard(aot_vadd(acc, aot_vload(d + i)));
    if (__builtin_expect(aot_vnanany(acc), 0)) return aot_sum_soft(d, n);
    double s = aot_vhsum(acc);
    for (; i < n; i++) s = num_guard(s + d[i]);
    return num_guard(s);
}
static inline double aot_norm_n(const double *d, long n) {
    long i = 0;
    aot_vec acc = aot_vset(0.0);
    for (; i + AOT_VW <= n; i += AOT_VW) {
        aot_vec v = aot_vload(d + i);
        acc = aot_vguard(aot_vadd(acc, aot_vguard(aot_vmul(v, v))));
    }
    if (__builtin_expect(aot_vnanany(acc), 0)) return aot_norm_soft(d, n);
    double s = aot_vhsum(acc);
    for (; i < n; i++) s = num_guard(s + num_guard(d[i] * d[i]));
    return num_guard(sqrt(s));
}
static inline double aot_dot(Value *a, Value *b) {
    long an = a->data.buffer.count, bn = b->data.buffer.count;
    return aot_dot_n(a->data.buffer.data, b->data.buffer.data, an < bn ? an : bn);
}

/* (round 91) The fast reductions index data.buffer.data with NO type check,
 * but the `bt` class is "indexable value" and `zeros of N` produces a LIST in
 * this VM -- `sum of z` returned 2.05e-309 and `norm of z` returned 0 against
 * the VM's 3 and 2.236, rc 0 both sides. The _v wrappers keep the SIMD path
 * for real buffers and defer every other shape to the runtime's OWN builtin:
 * a hand-written fallback is not faithful (measured, this VM's `dot` over
 * LISTS yields 0 while sum/norm fold elementwise), so the oracle answers by
 * construction at a cost only non-buffer shapes pay. */
static Value *aot_call_name(Env *g, const char *name, Value *arg);
static Value *aot_call_vm_builtin(Value *fn, Value *arg);   /* round 144, #191 */
static double aot_num_ck_at(Value *v, const char *site);
static double aot_reduce_poly1(Env *g, const char *name, Value *a, const char *site) {
    if (a) val_incref(a);
    Value *r = aot_call_name(g, name, a);
    return aot_num_ck_at(r, site);
}

/* sum of a / norm of a — sibling association-unspecified reductions (same
 * reassociated-SIMD license as aot_dot; tolerance oracle, not byte-exact). */
static inline double aot_sum(Value *a) { return aot_sum_n(a->data.buffer.data, a->data.buffer.count); }
static inline double aot_norm(Value *a) { return aot_norm_n(a->data.buffer.data, a->data.buffer.count); }

static inline double aot_sum_v(Env *g, Value *a, const char *site) {
    if (a && a->type == VAL_BUFFER) return aot_sum(a);
    return aot_reduce_poly1(g, "sum", a, site);
}
static inline double aot_norm_v(Env *g, Value *a, const char *site) {
    if (a && a->type == VAL_BUFFER) return aot_norm(a);
    return aot_reduce_poly1(g, "norm", a, site);
}
static inline double aot_dot_v(Env *g, Value *a, Value *b, const char *site) {
    if (a && b && a->type == VAL_BUFFER && b->type == VAL_BUFFER) return aot_dot(a, b);
    Value *l = make_list(2);
    if (a) val_incref(a);
    list_append_owned(l, a);
    if (b) val_incref(b);
    list_append_owned(l, b);
    Value *r = aot_call_name(g, "dot", l);
    return aot_num_ck_at(r, site);
}

/* ---- ranged reductions over a slice `buf[lo:hi]` (zero-copy) ----
 * `dot of [A[sa:ea], B[sb:eb]]` / `sum of A[s:e]` / `norm of A[s:e]` lower to
 * these instead of materializing the slice. Bound resolution mirrors the VM's
 * OP_SLICE_GET exactly (vm.c): integer-only, negatives count from len, then
 * 0<=start<=end<=len (<= upper end; out-of-range errors like the VM). */
/* (round 97) INT width, mirroring the VM's READ_SLICE_BOUND -> the same
 * vm_index_is_int round 96 taught the index helpers. A long-width test
 * admitted everything in (INT_MAX, LONG_MAX] that is an exact double, and
 * aot_slice_any then TRUNCATED the admitted value to int -- testing at one
 * width and storing at another, which is why `xs[-4294967296 : 3]` printed
 * a plausible 60, rc 0, where the VM refuses the bound. */
static inline int aot_sbound_is_int(double d, int *out) {
    return aot_idx_is_int(d, out);
}
static inline long aot_sbound(double x, long len) {
    int i;
    if (!aot_sbound_is_int(x, &i)) { aot_refuse_float("slice bound must be an integer", x); aot_error_exit(); return 0; }
    long r = (long)i;
    if (r < 0) r += len;
    return r;
}
/* (round 92) The VM raises ONE message for every bad slice -- out-of-range and
 * start>end alike -- naming the ORIGINAL (pre-negative-resolve) bounds:
 * "slice %d:%d out of range (length %d)". The per-bound checks printed a
 * different text ("slice bound %ld out of range") and a bare "slice start >
 * end", so these deaths matched on rc and diverged on stderr. Resolve both
 * bounds, then check once, exactly as OP_SLICE_GET does. */
static inline void aot_srange(double sa, double ea, long len, long *s_out, long *e_out) {
    long s = aot_sbound(sa, len), e = aot_sbound(ea, len);
    if (s < 0 || s > len || e < 0 || e > len || s > e)
        aot_raise_slice_range(sa, ea, len);
    *s_out = s; *e_out = e;
}
static inline double aot_dot_range(Value *A, double sa, double ea, Value *B, double sb, double eb) {
    long la = A->data.buffer.count, lb = B->data.buffer.count;
    long s1, e1, s2, e2;
    aot_srange(sa, ea, la, &s1, &e1);
    aot_srange(sb, eb, lb, &s2, &e2);
    long n1 = e1 - s1, n2 = e2 - s2;
    return aot_dot_n(A->data.buffer.data + s1, B->data.buffer.data + s2, n1 < n2 ? n1 : n2);
}
static inline double aot_sum_range(Value *A, double sa, double ea) {
    long la = A->data.buffer.count;
    long s1, e1;
    aot_srange(sa, ea, la, &s1, &e1);
    return aot_sum_n(A->data.buffer.data + s1, e1 - s1);
}
static inline double aot_norm_range(Value *A, double sa, double ea) {
    long la = A->data.buffer.count;
    long s1, e1;
    aot_srange(sa, ea, la, &s1, &e1);
    return aot_norm_n(A->data.buffer.data + s1, e1 - s1);
}
/* (round 92) Ranged siblings of the _v wrappers. Round 91 shipped these with
 * a HAND-WRITTEN materializer -- breaking the rule its own commit stated for
 * the scalar ones. Measured consequences: a nested list element was coerced
 * to 0.0 (`sum of [[1,2],[3,4]][0:2]` gave 0 where the VM FLATTENS to 10);
 * VAL_STR was called length-0 though the bt class carries strings; and dict/
 * num/null were treated as empty containers, turning the VM's "cannot slice
 * dict" into a silent 0. The slice is now a faithful mirror of the VM's
 * OP_SLICE_GET -- same length rule per type, same negative resolution, same
 * error text with the ORIGINAL bounds, element VALUES rather than doubles --
 * and its result goes to the runtime's own builtin, so the oracle answers. */
/* (round 93) The VM computes a slice's default upper bound by TYPE and
 * raises "cannot slice %s" for anything unsliceable. The emitter's default
 * `hi` was aot_buf_len, whose own message ("buffer op on a non-buffer
 * value") fired first and made aot_slice_any unreachable for dicts/numbers
 * -- the mirror could not mirror. */
static Value *aot_make_buffer(int count, int rows, int cols, const double *src);
static Value *aot_copy_slice(Value *A, int start, int end) {
    int n = end - start;
    if (A->type == VAL_LIST) {
        Value *r = make_list(n > 0 ? n : 1);
        for (int i = 0; i < n; i++)
            list_append_slot(r, list_slot(A, start + i));   /* borrows: the new list's own ref */
        return r;
    }
    if (A->type == VAL_STR) {
        char *buf = (char *)xmalloc((size_t)n + 1);
        if (n > 0) memcpy(buf, A->data.str + start, (size_t)n);
        buf[n] = '\0';
        return make_str_owned_len(buf, (size_t)n);
    }
    if (A->type == VAL_BYTES) return make_bytes(n, A->data.bytes.data + start);
    return aot_make_buffer(n, 0, 0, A->data.buffer.data + start);
}

/* Keep the source kind through validation so an exact integer is never
 * rounded for a range message. A null bound gets an integer default. */
static int aot_read_slice_index(Value *v, int fallback, EigsNum *shown) {
    if (!v || v->type == VAL_NULL) {
        *shown = (EigsNum){.is_int = 1, .value.i64 = fallback};
        return fallback;
    }
    if (!val_is_number(v)) {
        (rt_error)(v->type == VAL_BOOL ? EK_TYPE : EK_VALUE, g_trace_current_line,
                   "slice bound must be an integer or null, got %s", val_type_name(v->type));
        return 0;
    }
    eigs_number_read(v, shown, "slice");      /* also `nan` and `inf`, for the message */
    if (shown->is_int) {
        int64_t i = shown->value.i64;
        if (i >= INT_MIN && i <= INT_MAX) return (int)i;
        (rt_error)(EK_VALUE, g_trace_current_line, "slice bound %lld is out of range", (long long)i);
    } else {
        int i;
        if (aot_sbound_is_int(shown->value.f64, &i)) return i;
        aot_got_float("slice bound must be an integer", shown->value.f64);
    }
    return 0;
}

typedef struct { int start, end; } AotSliceBounds;

/* Bounds are owned stack operands, just as they are for OP_SLICE_GET.
 * Preserve both number tags until validation and error reporting finish. */
static AotSliceBounds aot_slice_bounds(Value *target, Value *lo, Value *hi) {
    int len = 0, start = 0, end = 0;
    EigsNum original_lo, original_hi;
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    if (target->type == VAL_LIST) len = target->data.list.count;
    else if (target->type == VAL_STR) len = (int)val_str_len(target);
    else if (target->type == VAL_BUFFER) len = target->data.buffer.count;
    else if (target->type == VAL_BYTES) len = target->data.bytes.count;
    else (rt_error)(EK_TYPE, g_trace_current_line, "cannot slice %s", val_type_name(target->type));
    if (!g_has_error) start = aot_read_slice_index(lo, 0, &original_lo);
    if (!g_has_error) end = aot_read_slice_index(hi, len, &original_hi);
    if (!g_has_error) {
        if (start < 0) start += len;
        if (end < 0) end += len;
        if (start < 0 || start > end || end > len) {
            char a[32], b[32];
            aot_number_text(a, sizeof(a), original_lo);
            aot_number_text(b, sizeof(b), original_hi);
            (rt_error)(EK_INDEX, g_trace_current_line, "slice %s:%s out of range (length %d)", a, b, len);
        }
    }
    aot_error_silence_end(&silence);
    val_decref(lo); val_decref(hi);
    if (g_has_error) { val_decref(target); aot_error_exit(); }
    return (AotSliceBounds){ start, end };
}

static Value *aot_slice_values(Value *target, Value *lo, Value *hi) {
    AotSliceBounds bounds = aot_slice_bounds(target, lo, hi);
    Value *out = aot_copy_slice(target, bounds.start, bounds.end);
    val_decref(target);
    return out;
}

static Value *aot_slice_any(Value *A, double sa, double ea) {
    if (!A || val_is_number(A) || A->type == VAL_NULL) {
        rt_error(EK_TYPE, g_trace_current_line, "cannot slice %s", aot_cmp_type_name(A));
        return make_null();
    }
    int len;
    if (A->type == VAL_LIST)        len = A->data.list.count;
    else if (A->type == VAL_STR)    len = (int)val_str_len(A);
    else if (A->type == VAL_BUFFER) len = A->data.buffer.count;
    else if (A->type == VAL_BYTES)  len = A->data.bytes.count;
    else {
        rt_error(EK_TYPE, g_trace_current_line, "cannot slice %s", aot_cmp_type_name(A));
        return make_null();
    }
    int orig_start, orig_end;
    if (!aot_sbound_is_int(sa, &orig_start)) { aot_refuse_float("slice bound must be an integer", sa); aot_error_exit(); return make_null(); }
    if (!aot_sbound_is_int(ea, &orig_end))   { aot_refuse_float("slice bound must be an integer", ea); aot_error_exit(); return make_null(); }
    int start = orig_start, end = orig_end;
    if (start < 0) start += len;
    if (end   < 0) end   += len;
    if (start < 0 || start > len || end < 0 || end > len || start > end) {
        aot_raise_slice_range(sa, ea, len);
        return make_null();
    }
    return aot_copy_slice(A, start, end);
}
static inline double aot_range_poly(Env *g, const char *name, Value *A, double sa, double ea, const char *site) {
    Value *r = aot_call_name(g, name, aot_slice_any(A, sa, ea));
    return aot_num_ck_at(r, site);
}
static inline double aot_sum_range_v(Env *g, Value *A, double sa, double ea, const char *site) {
    if (A && A->type == VAL_BUFFER) return aot_sum_range(A, sa, ea);
    return aot_range_poly(g, "sum", A, sa, ea, site);
}
static inline double aot_norm_range_v(Env *g, Value *A, double sa, double ea, const char *site) {
    if (A && A->type == VAL_BUFFER) return aot_norm_range(A, sa, ea);
    return aot_range_poly(g, "norm", A, sa, ea, site);
}
static inline double aot_dot_range_v(Env *g, Value *A, double sa, double ea, Value *B, double sb, double eb, const char *site) {
    if (A && B && A->type == VAL_BUFFER && B->type == VAL_BUFFER) return aot_dot_range(A, sa, ea, B, sb, eb);
    Value *l = make_list(2);
    list_append_owned(l, aot_slice_any(A, sa, ea));
    list_append_owned(l, aot_slice_any(B, sb, eb));
    Value *r = aot_call_name(g, "dot", l);
    return aot_num_ck_at(r, site);
}

/* ---- observer system ----
 * An observed numeric variable lives in the env (so it has a tracked slot) and
 * its assignment mirrors the VM's OBSERVE_NAME_POST: store, resolve the slot,
 * update its entropy/dH window, and mark it the global last-observer. Bare
 * predicates (converged/stable/...) read that last-observer's slot — exactly
 * CASE(PREDICATE). Both call the runtime's observer fns, so the VM stays the
 * oracle. (Unboxing is off for observed programs — observation needs the slot.) */
/* The runtime files the history of a name (`prev of x`, `what is x at L`) under
 * the copy of the name that belongs to the thread that compiled the code. The
 * program is compiled on the first thread, `eval` text on the one that runs it.
 * So on the first thread they share the entry (#502), and on a worker each has
 * one of its own. Compiled code looks its copy up once for each place and
 * thread. A name first seen in a sandbox run would go away with it. */
typedef struct AotHistoryName { const char *name, *key; } AotHistoryName;
static const AotHistoryName *aot_history_names = NULL;     /* ends with a NULL name */
static void aot_know_history_names(AotHistoryName *names) {
    for (AotHistoryName *p = names; p->name; p++) p->key = env_intern_name(p->name);
    aot_history_names = names;
}
static const char *aot_history_key(const char *name, const char **known) {
    if (!*known && value_owner())
        for (const AotHistoryName *p = aot_history_names; p && p->name; p++)
            if (strcmp(p->name, name) == 0) return *known = p->key;
    if (!*known) {
        uint32_t scope = g_sandbox_intern_scope;
        g_sandbox_intern_scope = 0;
        *known = env_intern_name(name);
        g_sandbox_intern_scope = scope;
    }
    return *known;
}
#define AOT_KEY(name) ({ static __thread const char *__known; aot_history_key(name, &__known); })

/* `where/why/how is x at L`: put what the observer now knows about the binding
 * on the history entry its assignment has just made (OBSERVE_NAME_POST).
 * `entry` is the name it is filed under. For an assignment that made none it is
 * NULL: the last entry of that name belongs to another variable. */
static void aot_record_slot(Env *e, int idx, const char *entry) {
    if (!entry || !g_trace_obs_hist) return;
    env_dump_lock(e);
    const ObserverSlot *s = env_obs_slot(e, idx);
    const char *key = NULL;
    if (s) trace_record_obs(aot_history_key(entry, &key), observer_slot_snapshot(s));
    env_dump_unlock(e);
}
typedef struct AotAssignCount { const char *name; long long count; } AotAssignCount;
static AotAssignCount *aot_assign_counts = NULL;
static int aot_assign_counts_n = 0;
static int aot_assign_counts_cap = 0;
static long long *aot_assign_count_slot(const char *name) {
    for (int i = 0; i < aot_assign_counts_n; i++)
        if (strcmp(aot_assign_counts[i].name, name) == 0) return &aot_assign_counts[i].count;
    if (aot_assign_counts_n >= aot_assign_counts_cap) {
        int nc = aot_assign_counts_cap ? aot_assign_counts_cap * 2 : 8;
        AotAssignCount *nn = realloc(aot_assign_counts, (size_t)nc * sizeof(*nn));
        if (!nn) { fputs("AOT: assignment counter allocation failed\n", stderr); exit(1); }
        aot_assign_counts = nn;
        aot_assign_counts_cap = nc;
    }
    aot_assign_counts[aot_assign_counts_n].name = name;
    aot_assign_counts[aot_assign_counts_n].count = 0;
    return &aot_assign_counts[aot_assign_counts_n++].count;
}
static pthread_mutex_t aot_assign_count_lock = PTHREAD_MUTEX_INITIALIZER;
/* Add `n` assignments to `name`; the total so far. */
static long long aot_assign_count_add(const char *name, int n) {
    int threads = g_vm_multithreaded;
    if (threads) pthread_mutex_lock(&aot_assign_count_lock);
    long long total = *aot_assign_count_slot(name) += n;
    if (threads) pthread_mutex_unlock(&aot_assign_count_lock);
    return total;
}
/* #871, mirrored from the VM's vm_pred_unobserved: a predicate asked inside an
 * `unobserved:` block cannot be answered, and the block's depth is DYNAMIC so
 * it covers callees too. The VM raises; generated code used to return a
 * confident verdict instead (ouroboros#122 — a bare `diverging` inside the
 * block printed 1 where the VM raised and exited 1). rt_error is macro-wrapped
 * here to exit rather than return, so this matches the VM's control flow as
 * well as its message. */
static void aot_pred_unobserved_check(int kind) {
    if (g_unobserved_depth == 0) return;
    rt_error(EK_VALUE, g_trace_current_line,
             "%s: the observer is off inside an 'unobserved:' block, so this "
             "predicate has no trajectory to classify — the block's depth is "
             "dynamic, so it also covers functions called from inside it",
             eigs_predicate_name((unsigned)kind));
}

/* Bare predicate — the last-observed binding's slot.
 *
 * CALLS THE VM's classifier rather than reimplementing it (ouroboros#119/#122).
 * The previous version switched straight onto observer_slot_* and so skipped
 * the #708 opaque band, the #711 query view and the #871 unobserved raise —
 * three documented behaviours the differential never caught, because t27/t28
 * exercise exactly the region where the copy and the original agree.
 * require_used=0 matches the bare opcode, which has never tested `used`. */
static int aot_predicate(int kind) {
    aot_pred_unobserved_check(kind);
    return AOT_ASKED(observer_predicate_at(g_last_obs_slot_env, g_last_obs_slot_idx, kind, 0));
}

/* `<predicate> of <name>` — the NAMED binding's slot (ouroboros#119), mirroring
 * OP_PREDICATE_NAME. This is the only form a multi-channel program can use
 * correctly: bare predicates read the last-observed alias, so a loop assigning
 * several observed variables per iteration can only ever ask about the last.
 * Undefined name raises, exactly like the VM's GET_NAME path. */
static int aot_predicate_of(Env *e, const char *name, int kind, int is_compiled_fn) {
    aot_pred_unobserved_check(kind);
    if (is_compiled_fn == 2) return 0;      /* a parameter that nothing has observed */
    int oidx = -1, odepth = 0;
    Env *oe = env_resolve_chain(e, name, env_hash_name(name), &oidx, &odepth);
    if (!oe) {
        /* A COMPILED FUNCTION is not env-bound here — the AOT emits it as a C
         * function and only materialises a Value when it is used AS a value —
         * but in the VM the same name IS bound, resolves fine, and answers 0
         * through the #708 opaque band (a function has no content to sample).
         * So an env miss on a known function name is not an undefined name:
         * return the band's answer rather than raising. Without this,
         * `equilibrium of g` printed `undefined variable 'g'` and exited 1
         * against the VM's `fn.equi=0` and exit 0 — a divergence this very
         * change introduced, found by attacking the fix.
         *
         * The env lookup still runs FIRST, so a later `g is 5.0` rebinding
         * wins and is classified as the number it now is, matching the VM. */
        if (is_compiled_fn) return 0;
        aot_missing_name(e, name);
    }
    return AOT_ASKED(observer_predicate_at(oe, oidx, kind, 1));
}
/* ---- the four observer special forms on an IDENT argument ----
 * compiler.c (AST_CALL) special-cases `observe of x`, `report of x`,
 * `report_value of x` and `trajectory of x` into slot-reading opcodes; a
 * non-ident argument falls through to an ordinary call in both worlds.
 * Round 109: the AOT had only `report`. `observe of x` then reached the
 * env-bound builtin_observe -- by its own comment the NO-BINDING fallback,
 * which returns a constant ["equilibrium", 0, 0, 0] (VM: ["stable",
 * 0.159, 0, 0]) -- and report_value/trajectory are not builtins at all
 * (opcodes only), so they died "undefined variable" at runtime after
 * partial output. Ten corpus rows shared that root.
 *
 * Each helper mirrors its vm.c CASE(*_NAME) line for line. Two of the
 * VM's building blocks are `static` in vm.c and are re-stated here from
 * exported primitives (a second copy, kept deliberately tiny and named
 * after the originals so a drift is a one-line diff):
 *   vm_slot_query_view (#711): a query-time view of the slot with the
 *     entropy swapped for the CURRENT value's, never written back.
 *   vm_slot_value_opaque (#708): the binding's current value is a fn or
 *     builtin, so every classification surface answers "opaque".
 *
 * Third arg `band`: 0 = resolve the name in the env; 1 = the name is a
 * COMPILED FUNCTION (env-unbound here, a VAL_FN binding in the VM -> the
 * #708 opaque band; round 70's "equilibrium" answer for this case was
 * stale against the pinned VM, measured: `report of f` is "opaque");
 * 2 = a C-emitted value class (buffer/dict/tensor, env-unbound here) ->
 * the unobserved-binding answer, which is round 87's standing guess. */
Value* builtin_observe(Value *arg);
/* What the observer knows about a binding, with the entropy of the value it has
 * now: 0 if it never saw one (with UNSEEN: if it has no place for it either).
 * Otherwise the binding is locked until env_dump_unlock, because the view shares
 * its windows. The entropy of a list takes time that grows with the list, so,
 * like the VM, this asks for it last. */
static int aot_slot_view(Env *e, int idx, ObserverSlot *view, int unseen) {
    double entropy;
    if (!e) return 0;
    env_dump_lock(e);
    const ObserverSlot *s = env_obs_slot(e, idx);
    int known = s && (s->used || unseen);
    env_dump_unlock(e);
    if (!known) return 0;
    int measured = AOT_ASKED(observer_entropy_now(e, idx, &entropy));
    env_dump_lock(e);
    *view = *env_obs_slot(e, idx);
    if (measured) view->ent_entropy = entropy;
    return 1;
}
static int aot_slot_value_opaque(Env *e, int idx) {
    if (!e || idx < 0) return 0;
    env_dump_lock(e);
    int r = 0;
    if (idx < e->count) {
        EigsSlot s = e->values[idx];
        if (slot_is_ptr(s)) {
            Value *v = slot_as_ptr(s);
            r = v && (v->type == VAL_FN || v->type == VAL_BUILTIN);
        }
    }
    env_dump_unlock(e);
    return r;
}

/* Bare question-word interrogatives.  This is the native counterpart of
 * OP_INTERROGATE / OP_INTERROGATE_NAMED: `what` projects the current value,
 * while the other five named forms query the binding's observer slot.  VAL is
 * owned, exactly like the VM stack value popped by those opcodes. */
static Value *aot_interrogate_named(Env *e, const char *name, int kind, Value *val) {
    Value *result = make_null();
    if (kind == 0) { /* what */
        val_decref(result);
        if (val && val_is_number(val)) { val_incref(val); result = val; }
        else if (val && val->type == VAL_BOOL) result = make_bool(val->data.boolean);
        else if (val && val->type == VAL_STR) result = make_int(val_str_len(val));
        else if (val && val->type == VAL_LIST) result = make_int(val->data.list.count);
        else if (val && val->type == VAL_BUFFER) result = make_int(val->data.buffer.count);
        else if (val && val->type == VAL_BYTES) result = make_int(val->data.bytes.count);
        else result = make_float(0);
    } else if (kind == 1 && name) { /* named who */
        val_decref(result);
        result = make_str(name);
    } else if (kind == 1) { /* value-form who */
        val_decref(result);
        result = make_str(!val ? "unknown" :
                          val_is_number(val) ? "number" :
                          val->type == VAL_STR ? "string" :
                          val->type == VAL_LIST ? "list" :
                          val->type == VAL_DICT ? "dict" :
                          val->type == VAL_FN ? "function" :
                          val->type == VAL_BUILTIN ? "builtin" :
                          val->type == VAL_WEAK ? "weak" :
                          val->type == VAL_BYTES ? "byte_buffer" :
                          val->type == VAL_BUFFER ? "buffer" :
                          val->type == VAL_BOOL ? "bool" :
                          val->type == VAL_NULL ? "null" : "unknown");
    } else if (kind >= 3 && kind <= 5 && name) {
        int idx = -1, depth = 0;
        Env *oe = env_resolve_chain(e, name, env_hash_name(name), &idx, &depth);
        ObserverSlot q;
        val_decref(result);
        result = NULL;
        if (aot_slot_view(oe, idx, &q, 0)) {
            result = observer_slot_readout(&q, kind);
            env_dump_unlock(oe);
        }
        if (!result) result = make_float(kind == 5 ? 1.0 : 0.0);
    } else if (kind >= 2 && kind <= 5) {
        val_decref(result);
        result = kind == 2 ? make_int(0) : make_float(kind == 5 ? 1.0 : 0.0);
    }
    val_decref(val);
    return result;
}
/* Shared resolve for the three RAISING forms (report / report_value /
 * trajectory): NULL + the VM's "undefined variable" for a never-bound name
 * (round 70: the first aot_report conflated that with bound-but-unobserved
 * and answered "equilibrium" at rc 0). */
static Env *aot_obs_resolve(Env *e, const char *name, int *oidx) {
    int odepth = 0;
    Env *oe = env_resolve_chain(e, name, env_hash_name(name), oidx, &odepth);
    if (!oe) aot_missing_name(e, name);
    return oe;
}
/* mirrors CASE(REPORT_NAME) */
static Value *aot_report(Env *e, const char *name, int band) {
    if (band == 1) return make_str("opaque");
    if (band == 2) return make_str("equilibrium");
    int oidx = -1;
    Env *oe = aot_obs_resolve(e, name, &oidx);
    if (!oe) return make_str("equilibrium"); /* unreachable: rt_error exited */
    if (aot_slot_value_opaque(oe, oidx)) return make_str("opaque");
    const char *answer = "equilibrium";
    ObserverSlot q;
    if (aot_slot_view(oe, oidx, &q, 0)) {
        answer = observer_slot_report(&q);
        env_dump_unlock(oe);
    }
    return make_str(answer);
}
/* Either form about a variable that nothing has observed; releases the value. */
static Value *aot_report_unobserved(Value *v) {
    int opaque = v->type == VAL_FN || v->type == VAL_BUILTIN;
    val_decref(v);
    return make_str(opaque ? "opaque" : "equilibrium");
}
/* mirrors CASE(REPORT_VALUE_NAME) */
static Value *aot_report_value(Env *e, const char *name, int band) {
    if (band == 1) return make_str("opaque");
    if (band == 2) return make_str("equilibrium");
    int oidx = -1;
    Env *oe = aot_obs_resolve(e, name, &oidx);
    if (!oe) return make_str("equilibrium");
    if (aot_slot_value_opaque(oe, oidx)) return make_str("opaque");
    env_dump_lock(oe);
    const ObserverSlot *s = env_obs_slot(oe, oidx);
    const char *answer = s ? observer_slot_report_value(s) : "equilibrium";
    env_dump_unlock(oe);
    return make_str(answer);
}
/* mirrors CASE(TRAJECTORY_NAME) */
static Value *aot_trajectory(Env *e, const char *name, int band) {
    if (band != 0) return observer_slot_trajectory(NULL);
    int oidx = -1;
    Env *oe = aot_obs_resolve(e, name, &oidx);
    if (!oe) return observer_slot_trajectory(NULL);
    /* Where nothing was observed or sampled the VM's environment has no slots at
     * all; a spare one from another call can have empty ones. */
    int observed = 0;
    env_dump_lock(oe);
    for (int i = 0; i < oe->count && !observed; i++) {
        const ObserverSlot *s = env_obs_slot(oe, i);
        observed = s && (s->used || s->best != 0);
    }
    env_dump_unlock(oe);
    ObserverSlot q;
    if (!observed || !aot_slot_view(oe, oidx, &q, 1)) return observer_slot_trajectory(NULL);
    Value *answer = observer_slot_trajectory(&q);
    env_dump_unlock(oe);
    return answer;
}
/* The error for a variable the compiler knows has no value here. */
static Value *aot_undefined_name(Env *e, const char *name) {
    aot_missing_name(e, name);
    return NULL; /* unreachable */
}
/* (round 117) boundness bit check for a module numeric that has no plain
 * top-level bind: the VM's binding exists only from its first EXECUTED
 * assignment, the C static from program start. A read that runs before any
 * store dies "undefined variable" exactly where the VM does. */
static inline double aot_bound_num(int bound, Env *e, const char *name, double v) {
    if (!bound) aot_undefined_name(e, name);
    return v;
}
/* (round 117) the OBSERVED regime's boundness instrument: module numerics
 * live in the env there (aot_observe_num creates the binding at the first
 * executed store), so env membership IS boundness -- the objection in
 * aot_prev_val's comment (traced-only numerics live in C doubles) does not
 * apply under g_observed. */
static inline int aot_env_bound(Env *e, const char *name) {
    int i = -1, d = 0;
    return env_resolve_chain(e, name, env_hash_name(name), &i, &d) != NULL;
}
/* The environment of `name` for code in a function or `catch` where `eval` text
 * can make names of its own, or in a closure made there: one from `scope` (an
 * AotHandler's) outwards that has the name, else `outside`. */
static __attribute__((noinline)) Env *aot_text_look(Env *scope, const char *name, Env *outside) {
    int i = -1, d = 0;
    Env *home = env_resolve_chain(scope, name, env_hash_name(name), &i, &d);
    for (Env *e = scope; home && e && e != outside; e = e->parent)
        if (e == home) return home;
    return outside;
}
static inline Env *aot_text_env(Env *scope, const char *name, Env *outside) {
    for (Env *e = scope; e && e != outside; e = e->parent)
        if (g_vm_multithreaded || aot_env_used(e)) return aot_text_look(scope, name, outside);
    return outside;
}
/* Where a call that can run text keeps `name`, if a variable that isn't in `outside`
 * is its own. */
static inline Env *aot_text_own(AotHandler *h, Env *outside, const char *name) {
    return aot_env_bound(outside, name) ? outside : aot_text_home(h);
}
static Value *aot_observe_of(Env *e, const char *name, int band) {
    if (band != 0) return AOT_FOREIGN(builtin_observe(NULL));
    int oidx = -1, odepth = 0;
    Env *oe = env_resolve_chain(e, name, env_hash_name(name), &oidx, &odepth);
    /* (round 116) EigenScript#1059: `observe of v` on an unbound name dies
     * "undefined variable" like every other read (pinned 90bcec0+). It
     * answered the no-observation tuple here, silently, while the VM died. */
    if (!oe) return aot_undefined_name(e, name);
    int opaque = aot_slot_value_opaque(oe, oidx);
    Value *list = NULL;
    ObserverSlot q;
    if (aot_slot_view(oe, oidx, &q, 0)) {
        list = make_list(4);
        list_append_owned(list, make_str(opaque ? "opaque" : observer_slot_report(&q)));
        list_append_owned(list, observer_slot_readout(&q, 3));
        list_append_owned(list, observer_slot_readout(&q, 4));
        list_append_owned(list, observer_slot_readout(&q, 6));
        env_dump_unlock(oe);
    }
    return list ? list : AOT_FOREIGN(builtin_observe(NULL));
}
/* ---- questions about the past (the trace tape) ----
 * `prev of x`, `what is x at L`, `what is x when N`, `state_at`. The runtime
 * keeps the history per name, whichever variable of that name was assigned,
 * and each entry has the line that g_trace_current_line named at the time.
 * Compiled and interpreted code share the entries.
 *
 * Only names that something asks about are kept, and only from when it does:
 * the program's own questions are known when it starts, those in `eval` text
 * when the text runs. The runtime decides, as for the VM's stores.
 *
 * These borrow the value. The slot for it is eigs_container_slot's, because
 * slot_from_value takes the reference over, and frees a number's box. */
#define AOT_RECORD(key, slot) \
    do { if (g_trace_hist) trace_assign_filtered(AOT_KEY(key), slot); } while (0)
#define aot_trace_own_val(name, val) \
    do { Value *__kept = (val); AOT_RECORD(name, eigs_container_slot(__kept)); } while (0)
/* The C type of `v` says whether it is an integer or a float. */
#define aot_trace_own(name, v) \
    do { \
        if (g_trace_hist) { \
            EigsSlot __kept = _Generic((v), int64_t: slot_from_int, default: slot_from_f64)(v); \
            trace_assign_filtered(AOT_KEY(name), __kept); \
            slot_decref(__kept); \
        } \
    } while (0)
/* A `loop while` has ended because its condition is false. */
#define aot_note_loop_end() \
    do { \
        if (g_trace_hist) { \
            Value *__why = make_str("normal"); \
            aot_trace_own_val("__loop_exit__", __why); \
            val_decref(__why); \
        } \
    } while (0)
/* The history of a name holds the assignments of every variable called that,
 * but the count belongs to the module's. Parameters, loop variables and
 * comprehension variables leave it alone. */
#define aot_trace_assign_val(counter, name, val) \
    do { aot_assign_count_add(counter, 1); aot_trace_own_val(name, val); } while (0)
#define aot_trace_assign(counter, name, v) \
    do { aot_assign_count_add(counter, 1); aot_trace_own(name, v); } while (0)
/* An assignment that finds its variable when it runs: is it `outer`'s? */
#define aot_trace_home(outer, past, counter, name, val) \
    do { if (outer) aot_assign_count_add(counter, 1); if (past) aot_trace_own_val(name, val); } while (0)
/* The program only counts the assignments of this name (`when is`). */
#define aot_count_assign(counter, v)     ((void)(v), (void)aot_assign_count_add(counter, 1))
#define aot_count_assign_val(counter, v) ((void)(v), (void)aot_assign_count_add(counter, 1))
/* The query result is polymorphic — a number, a string (`who`), or `null` on a
 * miss — so route the slot through slot_to_value (exactly like the VM's
 * INTERROGATE_NAMED_AT) rather than assuming a double, then drop the slot's ref. */
#define aot_prev_val(name) aot_prev_of(AOT_KEY(name))
static Value *aot_prev_of(const char *name) {
    /* A name that has no variable raises. The compiler decides that, because
     * a variable that is only traced is a C variable, which no look-up by name
     * finds. */
    EigsSlot out;
    if (trace_query_prev(name, &out)) {
        Value *v = slot_to_value(out);
        slot_decref(out);
        return v;
    }
    return make_null();
}
#define aot_query_at_val(kind, name, line) aot_query_at(kind, AOT_KEY(name), line)
static Value *aot_query_at(int kind, const char *name, Value *line) {
    EigsSlot slot = eigs_container_slot(line);
    int64_t exact;
    if (!slot_int_value(slot, &exact)) {
        double fraction;
        if (!slot_f64_value(slot, &fraction)) {
            const char *type = line ? val_type_name(line->type) : "null";
            val_decref(line);
            rt_error(EK_TYPE, g_trace_current_line, "'at' line must be a number, got %s", type);
            return make_null();
        }
        if (!num_to_i64_exact(fraction, &exact)) {
            val_decref(line);
            aot_refuse_float("'at' line must be a whole number", fraction);
            return make_null();
        }
    }
    val_decref(line);
    if (exact < INT_MIN || exact > INT_MAX) {
        rt_error(EK_VALUE, g_trace_current_line, "'at' line %lld is out of range", (long long)exact);
        return make_null();
    }
    EigsSlot out;
    if (trace_query_at(kind, name, (int)exact, &out)) {
        Value *v = slot_to_value(out);
        slot_decref(out);
        return v;
    }
    return make_null();
}
/* Native counterpart of OP_INTERROGATE_NAMED_WHEN. The linked runtime owns
 * the occurrence ring and its MISS/EVICTED distinction; the AOT only mirrors
 * the opcode's validation, ownership, and diagnostic surface. */
#define aot_query_when_val(kind, name, ordinal) aot_query_when(kind, AOT_KEY(name), ordinal)
static Value *aot_query_when(int kind, const char *name, Value *ord_v) {
    EigsSlot slot = eigs_container_slot(ord_v);
    int64_t exact;
    if (!slot_int_value(slot, &exact)) {
        double fraction;
        if (!slot_f64_value(slot, &fraction)) {
            val_decref(ord_v);
            rt_error(EK_TYPE, g_trace_current_line, "'when' ordinal must be a number");
            return make_null();
        }
        if (!num_to_i64_exact(fraction, &exact)) {
            val_decref(ord_v);
            aot_refuse_float("'when' ordinal must be a whole number", fraction);
            return make_null();
        }
    }
    val_decref(ord_v);
    long long ordinal = exact;
    EigsSlot out;
    long long total = 0, oldest = 0;
    int r = trace_query_when(kind, name, ordinal, &out, &total, &oldest);
    if (r == TRACE_WHEN_HIT) {
        Value *v = slot_to_value(out);
        slot_decref(out);
        return v;
    }
    if (r == TRACE_WHEN_EVICTED) {
        rt_error(EK_VALUE, g_trace_current_line,
                 "assignment %lld of '%s' is outside the retained window "
                 "(retaining %lld..%lld; raise EIGS_OCC_WINDOW, currently %d)",
                 ordinal, name, oldest, total, trace_occ_window());
    }
    return make_null();
}
/* `when is x`: how often the variable was assigned. Compiled code counts its own
 * assignments; `before` is how many there were already (a builtin has one). */
static Value *aot_when_of(const char *counter, Env *e, const char *name, int before, Value *val) {
    val_decref(val);
    long long total = aot_assign_count_add(counter, 0);
    if (total == 0) return make_int(env_get_assign_count(e, name, env_hash_name(name)));
    return make_int(total + before);
}
/* The same where `e` can also be `own`, the call's environment: that one counts
 * the assignments of the call's variable itself. */
static Value *aot_when_at(Env *own, const char *counter, Env *e, const char *name, int before, Value *val) {
    if (e != own) return aot_when_of(counter, e, name, before, val);
    val_decref(val);
    return make_int(env_get_assign_count(own, name, env_hash_name(name)));
}

/* A C cleanup attribute is the native equivalent of the VM's synthesized
 * UNOBSERVED_END edges: it runs for fallthrough, return, break and continue.
 * C longjmp does not run cleanups, so aot_try_push/aot_error_exit separately
 * snapshot and restore the depth on a caught error. */
typedef struct AotUnobservedGuard { int active; } AotUnobservedGuard;
static void aot_unobserved_guard_end(AotUnobservedGuard *g) {
    if (g->active) g_unobserved_depth--;
}
/* #1637: the one failure path of the checked unboxes. A plain site keeps the
 * AOT's own wording. An OPERAND site -- "\001" op "\001" side "\001" other,
 * built by compile.eigs's op_site when the other operand's type is known at
 * build time -- words it as the VM's operator does: "cannot apply '+' to bool
 * and num" (side L/R, with OP_ADD's two '+' hints), "cannot apply '~' to bool"
 * (U), "cannot negate bool" (N), "slice bound must be an integer or null, got
 * bool" (B), "cannot store bool in a buffer (buffers hold numbers)" (S). */
static void __attribute__((noinline, cold)) aot_nonnum_raise(const char *site, const char *tn) {
    if (site && site[0] == '\001') {
        char op[8]; int i = 0; const char *p = site + 1;
        while (*p && *p != '\001' && i < 7) op[i++] = *p++;
        op[i] = 0;
        char side = 0;
        if (*p) { p++; side = *p; if (*p) p++; if (*p) p++; }
        const char *other = p;
        if (side == 'N') rt_error(EK_TYPE, g_trace_current_line, "cannot negate %s", tn);
        /* B: a slice bound (OP_SLICE_GET's READ_SLICE_BOUND: an immediate bool
         * is a type error, a heap non-number a value error) */
        if (side == 'S') rt_error(EK_TYPE, g_trace_current_line,
                                  "cannot store %s in a buffer (buffers hold numbers)", tn);
        /* (a null bound is the VM's DEFAULT bound, not an error; the AOT's
         * numeric bound path cannot express that, so a null keeps the plain
         * text below rather than this contradictory one) */
        if (side == 'B' && strcmp(tn, "null") != 0) rt_error(strcmp(tn, "bool") == 0 ? EK_TYPE : EK_VALUE, g_trace_current_line,
                                  "slice bound must be an integer or null, got %s", tn);
        if (side == 'B') rt_error(EK_TYPE, g_trace_current_line, "non-numeric value in a numeric context at a slice bound (type %s)", tn);
        if (side == 'U') rt_error(EK_TYPE, g_trace_current_line, "cannot apply '%s' to %s", op, tn);
        const char *ta = side == 'L' ? tn : other, *tb = side == 'L' ? other : tn;
        if (op[0] == '+' && op[1] == 0) {
            int sa = strcmp(ta, "str") == 0, sb = strcmp(tb, "str") == 0;
            if (sa != sb)
                rt_error(EK_TYPE, g_trace_current_line, "cannot apply '+' to %s and %s (use an f-string or 'str of' to concatenate)", ta, tb);
            if (strcmp(ta, "list") == 0 || strcmp(tb, "list") == 0)
                rt_error(EK_TYPE, g_trace_current_line, "cannot apply '+' to %s and %s (use 'append of [xs, v]' to add an element, or 'concat of [a, b]' to join two lists)", ta, tb);
        }
        rt_error(EK_TYPE, g_trace_current_line, "cannot apply '%s' to %s and %s", op, ta, tb);
    }
    rt_error(EK_TYPE, g_trace_current_line, "non-numeric value in a numeric context at %s (type %s)", site, tn);
}
/* CHECKED numeric read (consumes): a boxed value flowing into an arithmetic
 * context must be a number — the VM raises there ("cannot apply ... to ..."),
 * so a silent 0.0 would be the worst-outcome class (compiles, prints
 * garbage). Cold, predictable branch: in-envelope programs never take it. */
static double aot_num_ck_at(Value *v, const char *site) {
    if (!v || !val_is_number(v))
        aot_nonnum_raise(site, v ? val_type_name(v->type) : "null");
    double d = aot_num_proven(v);
    val_decref(v);
    return d;
}

/* Checked unbox that does NOT consume — the boxed-wrapper argument convention
 * borrows __a. Same diagnostic as aot_num_ck_at. */
static double aot_num_ck_bat(Value *v, const char *site) {
    if (!v || !val_is_number(v))
        aot_nonnum_raise(site, v ? val_type_name(v->type) : "null");
    return aot_num_proven(v);
}

static double aot_num_ck(Value *v) {
    if (!v || !val_is_number(v)) {
        rt_error(EK_TYPE, g_trace_current_line, "non-numeric value in a numeric context (type %d; the VM raises here)",
                v ? (int)v->type : -1);
    }
    double d = aot_num_proven(v);
    val_decref(v);
    return d;
}

/* ---- LOWERED FRAME LOCALS (#132) ------------------------------------------
 * A function's boxed locals used to live in a per-call `Env* __eigs_l`, so
 * every read and write paid a name lookup — 16% of DMG's runtime across
 * aot_get_ic / aot_set_ic / env_set_local_hashed / env_decref even with a
 * per-site inline cache in front of it. The names are private to one call and
 * statically known, so they can simply be C variables.
 *
 * They are lowered to EigsSlot, NOT Value*. That is the whole point: an env
 * slot is NaN-boxed, so a number lives there UNBOXED, and lowering to Value*
 * would reintroduce a malloc/free per numeric assignment — trading a lookup
 * for an allocation and losing. An EigsSlot is a plain 8-byte union that GCC
 * register-allocates, so the representation is preserved exactly and only the
 * lookup disappears.
 *
 * slot_null() initializes storage only. A separate per-call bit distinguishes
 * a skipped binding from an explicit null before any user read (#420).
 * Lowering is refused for any function carrying a boxed
 * module shadow, because #86's aot_get_sh dispatches on binding PRESENCE in
 * __eigs_l and a C variable has no presence to test. `when is x` reads
 * assign_counts, which a C local does not have — but a `when` qualifier parses
 * to an interrogate node, and env-locals only exist when the body has none
 * (g_traced == 0), so no lowered function can observe it. */
static inline Value *aot_lv_get(EigsSlot *s) {      /* owned */
    return slot_to_value(*s);
}
static inline Value *aot_lv_getb(EigsSlot *s) {     /* borrowed, like env_get */
    if (slot_is_ptr(*s)) return slot_as_ptr(*s);
    Value *v = slot_to_value(*s);
    slot_decref(*s);
    *s = slot_from_heap(v);                          /* the local now owns it */
    return v;
}
static inline void aot_lv_set(EigsSlot *s, Value *val) {   /* adopts val */
    val_incref(val);
    EigsSlot ns = slot_from_value(val);
    slot_decref(*s);
    *s = ns;
    val_decref(val);
}
static inline void aot_lv_set_num(EigsSlot *s, double d) {
    slot_decref(*s);
    *s = slot_from_f64(d);
}
static inline double aot_lv_num(EigsSlot *s, const char *site) {
    if (slot_is_f64(*s)) return aot_slot_num_proven(*s);
    return aot_num_ck_at(slot_to_value(*s), site);
}


/* ---- numeric env access straight through the NaN-boxed slot (#130) --------
 * An env slot holds a number as an IMMEDIATE double (value_slot.h); only heap
 * types are pointers. The Value-level accessors round-trip through a box in
 * both directions and that round trip is pure waste for a numeric binding:
 *
 *   write  aot_set(e, n, make_float(d))  -> make_float allocates a VAL_FLOAT,
 *          env_set_local_hashed calls slot_from_value which collapses it back
 *          to an immediate, then the birth ref is dropped. One malloc and one
 *          free per numeric assignment, for a double that never needed a box.
 *   read   env_get_hashed on an immediate MATERIALIZES a heap Value and
 *          writes it back into the slot, so the next write re-collapses it.
 *
 * Measured on DMG after the dict ICs landed: make_float 10.7% + free_value 9.0%
 * of runtime, with env_get_hashed/env_set_local_hashed another 11.7%. These
 * read and write the slot directly: no allocation, no refcount traffic, and
 * no slot mutation on the read side.
 *
 * The hash is cached per site (a static, computed once) so the name is hashed
 * once per site rather than once per access. MISS AND NON-NUMERIC CASES DELEGATE
 * TO THE ORIGINAL EXPRESSION — the error text and exit behaviour are then
 * produced by the identical code that produced them before, which is why the
 * three variants below differ only in which accessor they fall back to
 * (aot_get_named raises on a miss; aot_get answers null and lets aot_num_ck_at
 * die; aot_shadow_get walks the shadow chain first). */
static inline double aot_get_num_named_ic(Env *g, const char *name,
                                          AotNameIC *c, const char *site) {
    if (!__builtin_expect(g_vm_multithreaded, 0)) {
        EigsSlot *sp = aot_name_slot(g, name, c);
        if (sp && slot_is_f64(*sp)) return aot_slot_num_proven(*sp);
    }
    return aot_num_ck_at(aot_get_named_ic(g, name, c), site);
}
static inline double aot_get_num_local_ic(Env *l, const char *name,
                                          AotNameIC *c, const char *site) {
    EigsSlot *sp = aot_name_slot(l, name, c);
    if (sp && slot_is_f64(*sp)) return aot_slot_num_proven(*sp);
    return aot_num_ck_at(aot_get_ic(l, name, c), site);
}
static inline double aot_get_num_sh(Env *l, Env *g, const char *name,
                                    AotNameIC *c, const char *site) {
    if (aot_has_own(l)) {
        int found = 0;
        EigsSlot s = env_get_hashed_slot(l, name, aot_name_hash(name, c), &found);
        if (found && slot_is_f64(s)) return aot_slot_num_proven(s);
        if (found) return aot_num_ck_at(aot_shadow_get(l, g, name, c), site);
    }
    return aot_get_num_named_ic(g, name, c, site);
}

/* A store in `e` itself, whatever its parents hold; takes the caller's
 * reference. The cached arm writes in place and counts the assignment just as
 * env_set_local_hashed does (`when is x` reads that counter). */
static inline void aot_set_slot_ic(Env *e, const char *name,
                                   AotNameIC *c, EigsSlot value) {
    if (__builtin_expect(c->home != NULL && c->depth == 0
                         && c->idx < e->count && e->names[c->idx] == c->iname
                         && !g_vm_multithreaded, 1)) {
        EigsSlot *sp = &e->values[c->idx];
        slot_decref(*sp);
        *sp = value;
        if (e->assign_counts) e->assign_counts[c->idx]++;
        return;
    }
    if (g_vm_multithreaded) {              /* threads share the cache */
        env_set_local_hashed_slot(e, name, 0, value);
        slot_decref(value);
        return;
    }
    if (!c->h) c->h = env_hash_name(name);
    env_set_local_hashed_slot(e, name, c->h, value);
    slot_decref(value);
    int idx = aot_env_hash_find(&e->hash, name, c->h, e->names);
    if (idx >= 0) {
        c->start = e; c->home = e; c->idx = idx; c->depth = 0;
        c->iname = e->names[idx];
        c->sver = e->binding_version; c->tver = c->sver;
    }
}

static inline void aot_set_num_ic(Env *e, const char *name, AotNameIC *c, double d) {
    aot_set_slot_ic(e, name, c, slot_from_f64(d));
}

/* The same for any value; takes the caller's reference. */
static inline void aot_set_ic(Env *e, const char *name, AotNameIC *c, Value *val) {
    aot_set_slot_ic(e, name, c, slot_from_value(val));
}

/* The index in `e` of the variable that aot_set_ic has just stored there. */
static inline int aot_stored_at(Env *e, const char *name, const AotNameIC *c) {
    if (__builtin_expect(!g_vm_multithreaded && c->home != NULL, 1)) return c->idx;
    int idx = -1, depth = 0;
    env_resolve_chain(e, name, env_hash_name(name), &idx, &depth);
    return idx;
}
/* For a sample that isn't a number the runtime only makes room. This mark tells
 * that place from the empty ones that an environment brings along from an earlier
 * call (aot_trajectory). Nothing reads `best` before the first number. */
static void aot_mark_sample(Env *e, int idx) {
    env_dump_lock(e);
    ObserverSlot *s = env_obs_slot(e, idx);
    if (s && !s->best_used) s->best = 1;
    env_dump_unlock(e);
}
/* An assignment that the observer sees, through the runtime's own updaters. They
 * take every type of value, so whatever a variable holds, its history has no
 * gaps. `entry` is for aot_record_slot. An assignment in an `unobserved` block
 * still counts for the variable's window of values (EigenScript#1049); it does
 * no entropy work and leaves the last observed variable as it is. */
static void aot_observed_slot(Env *e, const char *name, AotNameIC *c, EigsSlot number, const char *entry) {
    slot_incref(number);
    aot_set_slot_ic(e, name, c, number);
    int idx = aot_stored_at(e, name, c);
    if (idx >= 0 && g_unobserved_depth != 0) observer_slot_sample_numeric_gated(e, idx, number);
    else if (idx >= 0) {
        observer_slot_update_numeric(e, idx, number);
        g_last_obs_slot_env = e;
        g_last_obs_slot_idx = idx;
        aot_record_slot(e, idx, entry);
    }
    slot_decref(number);
}
static void aot_observed_val(Env *e, const char *name, AotNameIC *c, Value *val, const char *entry) {
    if (val && val_is_number(val)) {
        aot_observed_slot(e, name, c, slot_from_value(val), entry);
        return;
    }
    val_incref(val);                       /* the store takes the caller's */
    aot_set_ic(e, name, c, val);
    int idx = aot_stored_at(e, name, c);
    if (idx >= 0 && val && val->type != VAL_NULL) {
        if (g_unobserved_depth != 0) {
            observer_slot_sample_gated(e, idx, val);
            aot_mark_sample(e, idx);
        } else {
            observer_slot_update(e, idx, val);
            g_last_obs_slot_env = e;
            g_last_obs_slot_idx = idx;
            aot_record_slot(e, idx, entry);
        }
    }
    val_decref(val);
}

/* Unary minus on a boxed value — the VM's OP_NEG exactly: negate a number
 * (no guard: negation preserves the finite invariant), raise EK_TYPE
 * "cannot negate non-numeric" on anything else. The old emission coerced
 * through aot_num, so `-s` on a string printed 0 where the VM stops
 * (#100 item 5). Consumes v, returns owned. */
static Value *aot_unary(EigsOperator op, Value *v) {
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    EigsSlot result = eigs_op_unary(op, aot_operator_operand(v));
    aot_error_silence_end(&silence);
    val_decref(v);
    if (g_has_error) { slot_decref(result); aot_error_exit(); }
    Value *value = slot_to_value(result);
    slot_decref(result);
    return value;
}
static Value *aot_neg(Value *v) { return aot_unary(EIGS_OP_NEG, v); }
static Value *aot_bnot(Value *v) { return aot_unary(EIGS_OP_BNOT, v); }

/* ---- tensor handles -------------------------------------------------------
 * A list tensor retains its exact typed slots. Buffer-only kernels read and
 * write contiguous doubles in place. A variable owns the tensor it holds; a
 * result belongs to the statement's temporaries (aot_tmp) until then. */
typedef Value *AotTensor;
static Value *aot_tensor_to_value(AotTensor tensor) {
    if (!tensor) return make_null();
    val_incref(tensor);
    return tensor;
}
static AotTensor aot_tensor_field(Value *dict, const char *key) {
    if (!dict) return make_null();
    int found;
    EigsSlot field = dict_get_slot(dict, key, &found);
    return found ? slot_to_value(field) : make_null();
}

/* build an owned shaped VAL_BUFFER (copies src), matching the VM's make_buffer. */
static Value *aot_make_buffer(int count, int rows, int cols, const double *src) {
    Value *v = xcalloc(1, sizeof(Value));
    v->type = VAL_BUFFER;
    v->data.buffer.owner = value_owner();
    v->data.buffer.count = count;
    v->data.buffer.rows = rows;
    v->data.buffer.cols = cols;
    v->data.buffer.data = xcalloc(count > 0 ? (size_t)count : 1, sizeof(double));
    if (src && count > 0) memcpy(v->data.buffer.data, src, (size_t)count * sizeof(double));
    v->refcount = 1;
    return v;
}

/* Only positively inferred buffer tensors reach this numeric fast path. */
static inline double aot_tensor_num_at(AotTensor t, double index, const char *site) {
    return aot_buf_get_at(t, index, site);
}

static Value *aot_tensor_builtin(BuiltinFn fn, Value *arg) {
    Value *out = AOT_FOREIGN(AOT_GATED(fn, arg));
    if (g_has_error) { val_decref(out); aot_error_exit(); }
    return out;
}
static AotTensor aot_tensor_binary(BuiltinFn fn, AotTensor a, AotTensor b) {
    EigsSlot items[] = {eigs_container_slot(a), eigs_container_slot(b)};
    Value args = {.type = VAL_LIST};
    *list_values_storage_ref(&args) = items;
    args.data.list.count = args.data.list.capacity = 2;
    return aot_tensor_builtin(fn, &args);
}

static AotTensor aot_tensor_matmul(AotTensor a, AotTensor b) {
    if (!a || !b || a->type != VAL_BUFFER || b->type != VAL_BUFFER)
        return aot_tensor_binary(builtin_tensor_matmul, a, b);
    long ar = a->data.buffer.rows ? a->data.buffer.rows : 1;
    long ac = a->data.buffer.rows ? a->data.buffer.cols : a->data.buffer.count;
    long br = b->data.buffer.rows ? b->data.buffer.rows : 1;
    long bc = b->data.buffer.rows ? b->data.buffer.cols : b->data.buffer.count;
    if (ac != br || ar * bc > EIGS_TENSOR_MAX_ELEMENTS)
        return aot_tensor_binary(builtin_tensor_matmul, a, b);
    AotTensor out = aot_make_buffer((int)(ar * bc),
        a->data.buffer.rows, a->data.buffer.rows ? (int)bc : 0, NULL);
    /* Row-major i-k-j accumulation. The inner loop sweeps adjacent columns;
     * -ffp-contract=off keeps the result identical to the linked VM kernel. */
    for (long i = 0; i < ar; i++) {
        double *row = out->data.buffer.data + i * bc;
        for (long k = 0; k < ac; k++) {
            double x = a->data.buffer.data[i * ac + k];
            const double *right = b->data.buffer.data + k * bc;
            for (long j = 0; j < bc; j++) row[j] += x * right[j];
        }
    }
    /* Let the linked runtime set sticky flags or raise at the first special
     * result, without retaining a partially initialized buffer on error. */
    for (long i = 0; i < ar * bc; i++) {
        if (__builtin_expect(!isfinite(out->data.buffer.data[i]), 0)) {
            val_decref(out);
            return aot_tensor_binary(builtin_tensor_matmul, a, b);
        }
    }
    return out;
}

static AotTensor aot_tensor_add(AotTensor a, AotTensor b) {
    /* The runtime recursively preserves int/float kinds in lists and handles
     * matrix/vector broadcasting. Equal-shaped buffers use flat doubles. */
    if (!a || !b || a->type != VAL_BUFFER || b->type != VAL_BUFFER ||
        a->data.buffer.count != b->data.buffer.count ||
        a->data.buffer.rows != b->data.buffer.rows ||
        a->data.buffer.cols != b->data.buffer.cols)
        return aot_tensor_binary(builtin_tensor_add, a, b);
    int n = a->data.buffer.count;
    AotTensor out = aot_make_buffer(n, a->data.buffer.rows, a->data.buffer.cols, NULL);
    for (int i = 0; i < n; i++) {
        double sum = a->data.buffer.data[i] + b->data.buffer.data[i];
        if (__builtin_expect(!isfinite(sum), 0)) {
            val_decref(out);
            return aot_tensor_binary(builtin_tensor_add, a, b);
        }
        out->data.buffer.data[i] = sum;
    }
    return out;
}

static AotTensor aot_tensor_relu(AotTensor a) {
    if (!a || a->type != VAL_BUFFER || a->data.buffer.count == 0)
        return aot_tensor_builtin(builtin_tensor_relu, a);
    int n = a->data.buffer.count;
    AotTensor out = aot_make_buffer(n, a->data.buffer.rows, a->data.buffer.cols, NULL);
    for (int i = 0; i < n; i++) {
        double x = a->data.buffer.data[i];
        if (__builtin_expect(!isfinite(x), 0)) {
            val_decref(out);
            return aot_tensor_builtin(builtin_tensor_relu, a);
        }
        out->data.buffer.data[i] = x < 0.0 ? 0.0 : x;
    }
    return out;
}

/* ---- call a global/builtin by name, single arg (consumes arg) ---- */
/* ---- value-context indexing: target[idx] ----------------------------------
 * Mirrors vm.c jit_helper_index_get's slow path byte-for-byte: list/dict/string/
 * buffer, integer check, negative resolution then bounds (vm_index_resolve).
 * Consumes both operands; returns an owned result (null on a dict miss). The
 * error line is 0 (the AOT doesn't track VM line numbers), but a valid index —
 * the only path the differential harness exercises — is byte-exact. */
static int aot_idx_resolve(int *i, int len) { int r = (*i < 0) ? *i + len : *i; if (r < 0 || r >= len) return 0; *i = r; return 1; }
/* #1637/#1061: OP_INDEX_SET's buffer arm, in its order -- the index (an
 * integer, then in range), THEN the value. A bool/str/null value raises
 * "cannot store <type> in a buffer (buffers hold numbers)", but only after
 * the index has passed (ouroboros#266 critic, p3). Borrows val. */
static void aot_buf_store_val(Value *target, EigsNum index, Value *val) {
    double d = index.is_int ? (double)index.value.i64 : index.value.f64;
    int i; double x;
    if (!aot_index_number(index, &i))
        aot_refuse_float("index must be an integer", d);
    else if (!aot_idx_resolve(&i, target->data.buffer.count))
        aot_raise_typed_index_range("buffer index", index, "length", target->data.buffer.count);
    else if (!aot_num_if(val, &x))
        rt_error(EK_TYPE, g_trace_current_line, "cannot store %s in a buffer (buffers hold numbers)",
                 val ? val_type_name(val->type) : "null");
    else
        aot_buffer_store(target, i, x);
}

/* Another thread's view of a channel, thread or store handle has the handle's
 * identity but no field that its owner added. Reading one is an error. */
static __attribute__((noinline)) void aot_handle_miss(const Value *handle, const char *key) {
    AotErrorSilence silence;
    aot_error_silence_begin(&silence);
    resource_member_error(handle, key, g_trace_current_line);
    aot_error_silence_end(&silence);
    if (g_has_error) aot_error_exit();
}

/* byte_buffer elements. A byte reads as an int, unlike a buffer's element.
 * A store checks the index, then the value: a whole number from 0 to 255.
 * Both borrow their arguments. */
static int aot_byte_index(Value *target, EigsNum index) {
    int i = 0;
    if (!aot_index_number(index, &i))
        rt_error(EK_VALUE, g_trace_current_line, "byte_buffer index must be an integer");
    else if (!aot_idx_resolve(&i, target->data.bytes.count))
        aot_raise_typed_index_range("byte_buffer index", index, "length", target->data.bytes.count);
    return i;
}
static Value *aot_byte_get(Value *target, EigsNum index) {
    return make_int(target->data.bytes.data[aot_byte_index(target, index)]);
}
static void aot_byte_store(Value *target, EigsNum index, Value *val) {
    int i = aot_byte_index(target, index);
    if (!val || !val_is_number(val))
        rt_error(EK_TYPE, g_trace_current_line, "byte_buffer requires a number");
    AotErrorSilence silence; aot_error_silence_begin(&silence);
    uint8_t byte = eigs_elem_byte(val, "byte_buffer");
    aot_error_silence_end(&silence);
    if (g_has_error) aot_error_exit();
    target->data.bytes.data[i] = byte;
}

/* Target-borrowed integer index read/write (#130): `mem.data[addr]` is the
 * emulator's single commonest expression, and the container it indexes is a
 * dict slot that outlives the expression. Borrowing it removes the last
 * refcount pair on that path. Result ownership is unchanged. */
/* Only language reads raise. Keep the presence bit separate from the
 * slot so a present null survives, including through a borrowed base. */
/* A module's variable when it can belong to another thread, which is an error. */
static __attribute__((noinline)) EigsSlot aot_module_slot(Value *ns, const char *key, int *found) {
    AotErrorSilence es;
    aot_error_silence_begin(&es);
    EigsSlot value = dict_get_slot(ns, key, found);
    aot_error_silence_end(&es);
    if (g_has_error) aot_error_exit();
    return value;
}
static inline EigsSlot aot_member_slot(Value *target, const char *key, int *found) {
    EigsSlot value = target->module_ns && aot_owners_matter()
        ? aot_module_slot(target, key, found) : dict_get_slot(target, key, found);
#ifdef EIGS_MODULE_MEMBER_ERRORS
    if (!*found && target->module_ns) {
        AotErrorSilence silence;
        aot_error_silence_begin(&silence);
        eigs_module_member_error(target, key, g_trace_current_line);
        aot_error_silence_end(&silence);
        aot_error_exit();
    }
#endif
    if (!*found && target->handle_kind) aot_handle_miss(target, key);
    return value;
}

/* Mirror vm_bad_index on every read path. Numeric specializations have
 * already unboxed the key, so pass its type without allocating a box. */
static void aot_bad_index(const Value *target, ValType key) {
    ValType receiver = target ? target->type : VAL_NULL;
    if (receiver == VAL_DICT)
        rt_error(EK_TYPE, g_trace_current_line, "dict key must be a string, got %s", val_type_name(key));
    else if (receiver == VAL_LIST)
        rt_error(EK_TYPE, g_trace_current_line, "list index must be an integer, got %s", val_type_name(key));
    else
        rt_error(EK_TYPE, g_trace_current_line, "cannot index %s", val_type_name(receiver));
}

static __attribute__((noinline)) Value *aot_index_get_ib_slow(Value *target, double d) {
    Value *result = NULL;
    int i;
    if (target && target->type == VAL_LIST) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, target->data.list.count)) {
            result = list_get_owned(target, i);
        } else
            aot_raise_index_range("index", d, "list length", target->data.list.count);
    } else if (target && target->type == VAL_STR) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, (int)val_str_len(target))) {
            result = make_str_len(target->data.str + i, 1);
        } else
            aot_raise_index_range("string index", d, "length", (int)val_str_len(target));
    } else if (target && target->type == VAL_BUFFER) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, target->data.buffer.count))
            result = make_float(aot_buffer_read_num(target, i));
        else
            aot_raise_index_range("buffer index", d, "length", target->data.buffer.count);
    } else if (target && target->type == VAL_BYTES) {
        result = aot_byte_get(target, (EigsNum){.value.f64 = d});
    } else {
        aot_bad_index(target, VAL_FLOAT);
    }
    return result ? result : make_null();
}

/* Numeric element read straight to a double: no box for the index, and none
 * for the element when the list already holds a VAL_FLOAT. */
static inline double aot_index_num_ib(Value *target, double d, const char *site) {
    /* (round 184) the two hot shapes answer without a Value: a BUFFER slot
     * (DMG's `mem.data[addr]` on every fetch and memory read went through
     * aot_index_get_ib's slow path -- make_float, unbox, free -- because the
     * borrowed read fast-paths lists only) and a list slot holding a number
     * (no incref/decref pair). Buffer stores guard on the way in, so the slot
     * is what make_float would have returned; anything else takes the old
     * path and its error texts. */
    if (__builtin_expect(target != NULL, 1)) {
        int i = 0;
        if (!aot_idx_is_int(d, &i)) i = -1;
        if (target->type == VAL_BUFFER) {
            if (__builtin_expect((double)i == d && i >= 0 && i < (long)target->data.buffer.count, 1))
                return aot_buffer_read_num(target, i);
        } else if (target->type == VAL_BYTES) {
            if (__builtin_expect((double)i == d && i >= 0 && i < (long)target->data.bytes.count, 1))
                return target->data.bytes.data[i];
        } else if (target->type == VAL_LIST) {
            if (__builtin_expect((double)i == d && i >= 0 && i < (long)target->data.list.count, 1)) {
                double r;
                if (aot_slot_num_if(list_slot(target, (int)i), &r)) return r;
            }
        }
    }
    Value *v = aot_index_get_ib(target, d);
    if (v && val_is_number(v)) { double r = aot_num_proven(v); val_decref(v); return r; }
    return aot_num_ck_at(v, site);
}

/* (round 169) a NUMERIC store into a list element or buffer slot without
 * boxing: a list slot holding a number (an immediate since #1665 arm D) is
 * rewritten in place, a buffer slot takes the double, and anything else --
 * a non-number slot, an out-of-range index -- goes through
 * aot_index_set_ib with a fresh box so every error text is the VM's.
 * DMG's `_exec_ctx[2] is op` boxed once per emulated instruction. */
/* (round 170, #204) a BORROWED element read: the list's own reference,
 * no incref, for an argument position whose callee takes the parameter
 * borrowed and whose container (a parameter or module list) outlives the
 * call. The emitter uses it only for a base proven to be a list (it has
 * an element map), so the non-list arm is unreachable in practice and
 * raises the VM's dict-index text if it is ever reached. */
static Value *aot_index_get_ib_slow(Value *target, double d);
/* A compiled native receives the same Value* for f of [x, y] and
 * f of ([x, y]). Carry the syntactic distinction across the builtin ABI
 * only for the latter. Match the actual wrapper so callbacks invoked by
 * an intervening builtin cannot inherit its argument shape. Consume this
 * flag before running any user code, including nested or recursive calls. */
static _Thread_local BuiltinFn aot_single_list_target;
/* The same for an interpreted function or a closure: the callee Value. It is
 * consumed by the call that directly follows. */
static _Thread_local const Value *aot_single_list_fn;
static inline Value *aot_single_arg(Value *fn, Value *arg) {
    if (arg && arg->type == VAL_LIST && fn) {
        if (fn->type == VAL_BUILTIN) aot_single_list_target = fn->data.builtin;
        else if (fn->type == VAL_FN) aot_single_list_fn = fn;
    }
    return arg;
}
/* A native function's caller takes a result found in its argument for a
 * borrowed one and adds a reference (vm_borrow_compensate, aot_finish_call).
 * Compiled code returns a reference of its own, so give one back. */
static inline Value *aot_settle_owned(Value *arg, Value *res) {
    if (!res || !arg || __atomic_load_n(&res->refcount, __ATOMIC_ACQUIRE) < 2) return res;
    int found = res == arg;
    if (arg->type == VAL_LIST)
        for (int i = 0; !found && i < arg->data.list.count && i < VM_BORROW_SCAN_CAP; i++)
            found = list_get_ref(arg, i) == res;
    if (found) val_decref(res);
    return res;
}
static Value *aot_closure_run(Value *arg);
static Value *aot_run_callback(BuiltinFn wrapper, BuiltinFn fn, Value *arg) {
    AotCallback cb = {.prev = aot_callback_top, .try_depth = aot_try_n,
                      .loop_mark = aot_for_owned_top};
    int frame_n = aot_error_frame_n, quiet = g_loop_stall_count, tmp = aot_tmp_mark(), silent = 0;
    if (eigs_current->vm && g_vm.frame_count > 0 && g_vm.frames[g_vm.frame_count - 1].chunk == &aot_silence_chunk) {
        /* A builtin calls that compiled code has called. Its frame gives way, so
         * that this function can list the calls (aot_frames_enter). */
        silent = g_vm.frame_count--;
    } else if (eigs_current->vm && g_vm.frame_count > frame_n) {
        /* Interpreted code calls, and its frame is the top one. The function
         * gets the next number, and what it starts with is its caller's. */
        const CallFrame *by = &g_vm.frames[g_vm.frame_count - 1];
        g_trace_current_line = g_vm.current_line;       /* it can be that of another call */
        aot_error_frame_n = g_vm.frame_count;
        aot_error_frames[aot_error_frame_n - 1] = (AotErrorFrame){
            "", by->chunk->src ? by->chunk->src : &aot_no_source, g_trace_current_line, 1, NULL};
        /* Its count of quiet passes is its own (aot_quiet_begin). For a closure
         * the forwarder's frame has seen to that. */
        if (wrapper != aot_closure_run) g_loop_stall_count = 0;
    }
    cb.single_list = wrapper == aot_single_list_target;
    aot_single_list_target = NULL;
#ifdef AOT_RECURSES
    if (!cb.prev && value_owner() && !aot_stack_floor) aot_know_stack(1);
#endif
    aot_callback_top = &cb;
    Value *result;
    if (setjmp(cb.handler) == 0) {
        result = aot_settle_owned(arg, AOT_FOREIGN(fn(arg)));
    } else {
        /* The line, the environment and `unobserved` go back to what they were
         * where the error is caught. */
        aot_tmp_drain_to(tmp);
        result = make_null();
    }
    if (!cb.prev && value_owner()) {                            /* a worker ends */
        aot_drop_spare_envs();
        aot_tmp_free();
    }
    if (silent) {
        g_vm.frame_count = silent;
        aot_silence_frame(&g_vm.frames[silent - 1]);
    }
    aot_error_frame_n = frame_n;
    g_loop_stall_count = quiet;
    aot_callback_top = cb.prev;
    return result;
}
#define AOT_CALLBACK(name) \
    static Value *name##_body(Value *); \
    static Value *name(Value *arg) { return aot_run_callback(name, name##_body, arg); } \
    static Value *name##_body(Value *__a)

/* A BORROWED Value* for a container slot (#1665 arm D). A reference slot is
 * its own Value (or the null/bool singleton). A numeric slot is an immediate
 * with no Value to lend, so it is boxed once into this statement's temporary
 * pool and released when the statement drains -- the emitter marks the
 * statement as temp-using wherever it emits a borrowed container read. */
static __attribute__((noinline)) Value *aot_slot_borrow_cold(EigsSlot s) {
    if (!slot_is_f64(s) && !slot_is_smi(s)) return eigs_slot_ref(s);   /* null / bool singleton */
    return aot_tmp(slot_to_value(s));
}
static inline Value *aot_slot_borrow(EigsSlot s) {
    if (__builtin_expect(slot_is_heap(s), 1)) return slot_as_ptr(s);
    return aot_slot_borrow_cold(s);
}
/* The BASE-position borrow: the emitter uses it only where the pointer is
 * the target of an index or field read/store (aot_index_*_ib, aot_dot_*_tb,
 * aot_dot_borrow*_ic), and every one of those raises on a number naming only
 * its TYPE, without reading or keeping the value. So a numeric slot reads
 * as a per-thread numeric facade instead of a box: no allocation, no temp
 * pool, no drain. Never use it where the pointer is a value or an argument
 * (that is aot_slot_borrow's job). */
static __thread EigsView aot_base_facade;
static __attribute__((noinline)) Value *aot_slot_base_cold(EigsSlot s) {
    return slot_view(s, &aot_base_facade);
}
static inline Value *aot_slot_base(EigsSlot s) {
    if (__builtin_expect(slot_is_heap(s), 1)) return slot_as_ptr(s);
    return aot_slot_base_cold(s);
}
static inline Value *aot_index_borrow_base_ib(Value *target, long k) {
    if (__builtin_expect(target != NULL && target->type == VAL_LIST
                         && k >= 0 && k < (long)target->data.list.count, 1))
        return aot_slot_base(list_slot(target, (int)k));
    if (target && target->type == VAL_LIST)
        aot_raise_typed_index_range("index", (EigsNum){.is_int = 1, .value.i64 = k}, "list length", target->data.list.count);
    else
        aot_bad_index(target, VAL_INT);
    return NULL;
}
static inline Value *aot_index_borrow_ib(Value *target, long k) {
    if (__builtin_expect(target != NULL && target->type == VAL_LIST
                         && k >= 0 && k < (long)target->data.list.count, 1))
        return aot_slot_borrow(list_slot(target, (int)k));
    if (target && target->type == VAL_LIST)
        aot_raise_typed_index_range("index", (EigsNum){.is_int = 1, .value.i64 = k}, "list length", target->data.list.count);
    else
        aot_bad_index(target, VAL_INT);
    return NULL;
}
static void aot_index_set_ib(Value *target, double d, Value *val);
static inline void aot_index_set_num_ib(Value *target, double d, double v) {
    if (target) {
        int i;
        if (target->type == VAL_LIST && aot_idx_is_int(d, &i)
            && aot_idx_resolve(&i, target->data.list.count)) {
            /* No intervening write after proving the float is immediate. */
            if (slot_is_f64(list_slot(target, i))) {
                list_rewrite_f64_over_f64(target, i, v);
                return;
            }
        } else if (target->type == VAL_BYTES && v >= 0 && v <= 255 && (double)(uint8_t)v == v
                   && aot_idx_is_int(d, &i) && aot_idx_resolve(&i, target->data.bytes.count)) {
            target->data.bytes.data[i] = (uint8_t)v;
            return;
        }
    }
    aot_index_set_ib(target, d, make_float(v));
}
static void aot_index_set_ib(Value *target, double d, Value *val) {
    int i;
    if (target && target->type == VAL_LIST) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, target->data.list.count)) {
            /* Store first, release the old occupant after (OP_INDEX_SET's
             * order); the slot adopts val's reference (a number is stored as
             * an immediate and its box released). */
            EigsSlot old = list_slot(target, i);
            list_set_owned(target, i, val); val = NULL;
            slot_decref(old);
        } else
            aot_raise_index_range("index", d, "list length", target->data.list.count);
    } else if (target && target->type == VAL_BUFFER) {
        aot_buf_store_val(target, (EigsNum){.value.f64 = d}, val);
    } else if (target && target->type == VAL_BYTES) {
        aot_byte_store(target, (EigsNum){.value.f64 = d}, val);
    } else {
        rt_error(EK_TYPE, g_trace_current_line, "cannot index %s for assignment",
                 target ? val_type_name(target->type) : "null");
    }
    if (val) val_decref(val);
}

/* Integer-index read (#130). Identical to aot_index_get with a VAL_FLOAT index
 * that is already known integral, minus the box: 474 sites in DMG's generated
 * C read `aot_index_get(x, make_float(<literal>))`, each allocating and freeing
 * a VAL_FLOAT purely to carry an index. The `d` argument is the same double the
 * boxed form would have carried, so the non-integral and out-of-range
 * diagnostics stay byte-identical. */
static Value *aot_index_get_i(Value *target, double d) {
    AotForOwned owned_target;
    aot_for_owned_begin(&owned_target, NULL, target);
    Value *result = NULL;
    int i;
    if (target->type == VAL_LIST) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, target->data.list.count)) {
            result = list_get_owned(target, i);
        } else
            aot_raise_index_range("index", d, "list length", target->data.list.count);
    } else if (target->type == VAL_STR) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, (int)val_str_len(target))) {
            result = make_str_len(target->data.str + i, 1);
        } else
            aot_raise_index_range("string index", d, "length", (int)val_str_len(target));
    } else if (target->type == VAL_BUFFER) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, target->data.buffer.count))
            result = make_float(aot_buffer_read_num(target, i));
        else
            aot_raise_index_range("buffer index", d, "length", target->data.buffer.count);
    } else if (target->type == VAL_BYTES) {
        result = aot_byte_get(target, (EigsNum){.value.f64 = d});
    } else {
        aot_bad_index(target, VAL_FLOAT);
    }
    aot_for_owned_end(&owned_target);
    return result ? result : make_null();
}

static Value *aot_index_get(Value *target, Value *idx) {
    AotForOwned owned_target, owned_index;
    aot_for_owned_begin(&owned_target, NULL, target);
    aot_for_owned_begin(&owned_index, NULL, idx);
    Value *result = NULL;
    if (target->type == VAL_LIST && val_is_number(idx)) {
        EigsNum index = aot_subscript_number(idx);
        int i;
        if (!aot_index_number(index, &i))
            aot_refuse_float("index must be an integer", aot_num_proven(idx));
        else if (aot_idx_resolve(&i, target->data.list.count)) {
            result = list_get_owned(target, i);
        } else
            aot_raise_typed_index_range("index", index, "list length", target->data.list.count);
    } else if (target->type == VAL_DICT && idx->type == VAL_STR) {
        if (val_str_has_nul(idx)) rt_error(EK_VALUE, g_trace_current_line, "dict key contains NUL");
        else {
            int found;
            EigsSlot v = aot_member_slot(target, idx->data.str, &found);
            if (found) result = slot_to_value(v);
        }
    } else if (target->type == VAL_STR && val_is_number(idx)) {
        EigsNum index = aot_subscript_number(idx);
        int i;
        if (!aot_index_number(index, &i))
            aot_refuse_float("index must be an integer", aot_num_proven(idx));
        else if (aot_idx_resolve(&i, (int)val_str_len(target))) {
            result = make_str_len(target->data.str + i, 1);
        } else
            aot_raise_typed_index_range("string index", index, "length", (int)val_str_len(target));
    } else if (target->type == VAL_BUFFER && val_is_number(idx)) {
        EigsNum index = aot_subscript_number(idx);
        int i;
        if (!aot_index_number(index, &i))
            aot_refuse_float("index must be an integer", aot_num_proven(idx));
        else if (aot_idx_resolve(&i, target->data.buffer.count))
            result = make_float(aot_buffer_read_num(target, i));
        else
            aot_raise_typed_index_range("buffer index", index, "length", target->data.buffer.count);
    } else if (target->type == VAL_BYTES && val_is_number(idx)) {
        result = aot_byte_get(target, aot_subscript_number(idx));
    } else {
        aot_bad_index(target, idx->type);
    }
    aot_for_owned_end(&owned_index);
    aot_for_owned_end(&owned_target);
    return result ? result : make_null();
}

/* Indexed assignment into a lowered frame local. The emitter borrows a
 * call-local target only when neither operand contains a source call, and
 * evaluates target then index before invoking these helpers. Runtime tags,
 * not inferred element types, select the fast path. Negative, fractional,
 * out-of-range and mixed-type indices keep the original index helpers.
 * All wrappers borrow target; _s borrows index, _v adopts it. */
static inline int aot_lv_index_fast(EigsSlot *dst, EigsSlot target, double d) {
    if (!slot_is_ptr(target)) return 0;
    Value *t = slot_as_ptr(target);
    if (t && t->type == VAL_LIST && d >= 0.0 && d < t->data.list.count) {
        /* Bound the double before casting: no C overflow on huge indices. */
        int i = (int)d;
        if ((double)i == d) {
            EigsSlot r = list_slot(t, i);
            if (!slot_is_heap(r)) {
                /* The stored immediate, copied raw (storage is already
                 * guarded). Copy before releasing dst: it can own the
                 * target. */
                EigsSlot result = r;
                slot_decref(*dst);
                *dst = result;
                return 1;
            }
            /* Own a reference element before dropping dst, even when dst is
             * the target/index or an alias of the element itself. A null or
             * bool slot reads as its singleton; aot_lv_set re-encodes it. */
            Value *rv = eigs_slot_ref(r);
            val_incref(rv);
            aot_lv_set(dst, rv);
            return 1;
        }
    } else if (t && t->type == VAL_BUFFER && d >= 0.0 && d < t->data.buffer.count) {
        int i = (int)d;
        if ((double)i == d) {
            double n = aot_buffer_read_num(t, i);
            /* The old buffer read calls make_float: preserve its num_guard. */
            aot_lv_set_num(dst, n);
            return 1;
        }
    } else if (t && t->type == VAL_BYTES && d >= 0.0 && d < t->data.bytes.count) {
        int i = (int)d;
        if ((double)i == d) {
            uint8_t byte = t->data.bytes.data[i];
            slot_decref(*dst);
            *dst = slot_from_int(byte);
            return 1;
        }
    }
    return 0;
}

static inline void aot_lv_index_f64(EigsSlot *dst, EigsSlot target, double index) {
    if (aot_lv_index_fast(dst, target, index)) return;
    aot_lv_set(dst, aot_index_get_i(slot_to_value(target), index));
}

static inline void aot_lv_index_int(EigsSlot *dst, EigsSlot target, int64_t index) {
    if (index >= 0 && index <= INT_MAX && aot_lv_index_fast(dst, target, (double)index)) return;
    aot_lv_set(dst, aot_index_get(slot_to_value(target), make_int(index)));
}
/* A numeric index in generated C is either a proven integer or a double;
 * the slow path reports the original kind and digits in its diagnostic. */
#define aot_lv_index_i(dst, target, index) \
    _Generic((index), double: aot_lv_index_f64, default: aot_lv_index_int)((dst), (target), (index))

static inline void aot_lv_index_v(EigsSlot *dst, EigsSlot target, Value *index) {
    if (index && val_is_number(index) &&
        aot_lv_index_fast(dst, target, aot_num_proven(index))) {
        val_decref(index);
        return;
    }
    aot_lv_set(dst, aot_index_get(slot_to_value(target), index));
}

static inline void aot_lv_index_s(EigsSlot *dst, EigsSlot target, EigsSlot index) {
    double d;
    int numeric = 1;
    if (slot_is_smi(index) || slot_is_f64(index)) d = aot_slot_num_proven(index);
    else if (slot_is_ptr(index) && slot_as_ptr(index) &&
             val_is_number(slot_as_ptr(index)))
        d = aot_num_proven(slot_as_ptr(index)); /* aot_lv_getb can box a local */
    else numeric = 0;
    if (numeric && aot_lv_index_fast(dst, target, d)) return;
    Value *t = slot_to_value(target);
    Value *i = slot_to_value(index);
    aot_lv_set(dst, aot_index_get(t, i));
}

/* Call-free scalar consumers of lowered frame slots. Unlike assignment into
 * an EigsSlot, reading a heap numeric list element MUST NOT clamp it. A slot
 * immediate crosses slot_to_value/make_float and a buffer read crosses make_float;
 * those two boundaries DO clamp. Keep the original owned Value on uncommon
 * paths so equality and index diagnostics still use the existing helpers.
 * A null `value` means `number` is available without an owned heap object.
 * These temporaries never escape a call-free condition/index assignment. */
typedef struct { double number; Value *value; } AotScalarRead;

static inline AotScalarRead aot_scalar_number(double number) {
    AotScalarRead result = {number, NULL};
    return result;
}
static inline AotScalarRead aot_scalar_owned(Value *value) {
    AotScalarRead result = {0, value};
    return result;
}
static inline AotScalarRead aot_scalar_slot(EigsSlot slot) {
    if (slot_is_f64(slot)) return aot_scalar_number(aot_slot_num_proven(slot));
    if (slot_is_ptr(slot)) {
        Value *value = slot_as_ptr(slot);
        /* Structural equality first checks pointer identity: the same heap
         * NaN equals itself there even though NaN == NaN is false. */
        if (value && value->type == VAL_FLOAT && !isnan(aot_num_proven(value)))
            return aot_scalar_number(aot_num_proven(value));
    }
    return aot_scalar_owned(slot_to_value(slot));
}
static inline Value *aot_scalar_view(AotScalarRead scalar, EigsView *scratch) {
    if (scalar.value) return scalar.value;
    /* Existing consuming helpers may release this view: its sentinel
     * refcount absorbs the decref. */
    return aot_num_view(scratch, scalar.number);
}
static inline AotScalarRead aot_scalar_add_slots(EigsSlot left, EigsSlot right) {
    AotScalarRead l = aot_scalar_slot(left);
    AotScalarRead r = aot_scalar_slot(right);
    if (!l.value && !r.value)
        return aot_scalar_number(num_guard(l.number + r.number));
    EigsView lv, rv;
    return aot_scalar_owned(aot_add(aot_scalar_view(l, &lv), aot_scalar_view(r, &rv)));
}
static inline AotScalarRead aot_scalar_index(EigsSlot target, AotScalarRead index) {
    double number = index.number;
    int numeric = !index.value;
    if (index.value && val_is_number(index.value)) {
        number = aot_num_proven(index.value);
        numeric = 1;
    }
    if (numeric && slot_is_ptr(target)) {
        Value *container = slot_as_ptr(target);
        if (container && container->type == VAL_LIST && number >= 0 &&
            number < container->data.list.count && (double)(int)number == number) {
            double result;
            if (list_get_f64(container, (int)number, &result) && !isnan(result)) {
                val_decref(index.value);
                return aot_scalar_number(result);
            }
        } else if (container && container->type == VAL_BUFFER && number >= 0 &&
                   number < container->data.buffer.count && (double)(int)number == number) {
            double result = aot_buffer_read_num(container, (int)number);
            val_decref(index.value);
            return aot_scalar_number(result);
        }
    }
    EigsView scratch;
    return aot_scalar_owned(aot_index_get(slot_to_value(target), aot_scalar_view(index, &scratch)));
}
static inline int aot_scalar_equal(AotScalarRead left, AotScalarRead right, const char *op) {
    if (!left.value && !right.value) return left.number == right.number;
    EigsView lv, rv;
    int equal = aot_veq_op(aot_scalar_view(left, &lv), aot_scalar_view(right, &rv), op);
    val_decref(left.value);
    val_decref(right.value);
    return equal;
}
static inline void aot_lv_index_add_slots(EigsSlot *dst, EigsSlot target,
                                         EigsSlot left, EigsSlot right) {
    AotScalarRead index = aot_scalar_add_slots(left, right);
    if (!index.value) aot_lv_index_i(dst, target, index.number);
    else aot_lv_index_v(dst, target, index.value);
}

/* A function assigns `name`, and code that the compiler didn't know has called it
 * before the program has given `name` a value. In the VM the assignment then makes
 * a variable of the call; compiled code would write the program's. */
static __attribute__((cold, noinline, noreturn, unused))
void aot_called_too_early(const char *fn, const char *name) {
    fflush(stdout);
    fprintf(stderr, "AOT: function '%s' assigns '%s', and a file or text that the compiler didn't know "
            "calls it before the program gives '%s' a value. Assign '%s' before that code runs, or build "
            "the program with the file in its place.\n", fn, name, name, name);
    exit(1);
}
/* The same for a function that gives `eval` a text with that name: the text can't
 * find the call's variables. */
static __attribute__((cold, noinline, noreturn, unused))
void aot_text_cannot_see(const char *fn, const char *name) {
    fflush(stdout);
    fprintf(stderr, "AOT: function '%s' assigns '%s' and runs a text that names it, but the program hasn't "
            "given '%s' a value yet. Then it is a variable of the function, which the text can't find in "
            "compiled code. Assign '%s' before the function is called, or let the text be a function and "
            "pass it the value.\n", fn, name, name, name);
    exit(1);
}
#ifdef AOT_TEXT_CHECKS
/* ---- `eval` text that the compiler didn't know ----
 * A text finds the names that are in an environment. Many variables of compiled
 * functions aren't, and for such a name the text would get the program's variable. So
 * the environment in which the texts of a call start has a list of these names
 * (note_hidden in compile.eigs), and a text that uses one stops the program: a text of
 * the call, one that such a text runs, or one of a function that it has made.
 * A kind is '1' if the variable is the function's, '2' if it is the function's only when
 * the program has none of that name, and '3' if it is once the call has made it. */
typedef struct AotHidden { const char *fn, *kinds; const char *const *names; } AotHidden;
/* `unset`: variables of the function that have no value yet at this call. A text that
 * only reads such a name means the variable outside, as in `local x is eval of "x + 1"`.
 * `known`: the compiler has checked the text of the call itself. */
typedef struct AotTextCall { int known; const char *const *unset; } AotTextCall;
#define AOT_RUNNING_TEXT(how, ...) ({ \
    const AotTextCall *__around = __text.call; \
    __text.call = (how); \
    __auto_type __of_text = (__VA_ARGS__); \
    __text.call = __around; \
    __of_text; \
})
/* What the tree `n` does with a variable `name` that it doesn't have itself.
 * AOT_CLOSES: a function or lambda in it does so, maybe later. AOT_ASKS: `prev of` it,
 * which needs a variable of that name, but answers from the history. */
enum { AOT_READS = 1, AOT_BINDS = 2, AOT_CLOSES = 4, AOT_ASKS = 8 };
static int aot_uses(const ASTNode *n, const char *name);
static int aot_all_use(ASTNode *const *list, int n, const char *name) {
    int use = 0;
    for (int i = 0; i < n; i++) use |= aot_uses(list[i], name);
    return use;
}
static int aot_any_is(char *const *names, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], name) == 0) return 1;
    return 0;
}
/* The body of a function, which can have such a variable of its own from some
 * statement on. */
static int aot_body_uses(ASTNode *const *body, int n, const char *name) {
    int use = 0;
    for (int i = 0; i < n; i++) {
        const ASTNode *s = body[i];
        if (s->type == AST_ASSIGN && s->data.assign.local_only && strcmp(s->data.assign.name, name) == 0)
            return use | aot_uses(s->data.assign.expr, name);
        if ((s->type == AST_FUNC && strcmp(s->data.func.name, name) == 0)
            || (s->type == AST_IMPORT && strcmp(s->data.import.module_name, name) == 0)) return use;
        use |= aot_uses(s, name);
    }
    return use;
}
static int aot_uses(const ASTNode *n, const char *name) {
    if (!n) return 0;
#define USES(part) aot_uses(n->data.part, name)
#define ALL_USE(list, count) aot_all_use(n->data.list, n->data.count, name)
#define IS_NAME(word) (strcmp(n->data.word, name) == 0)
    switch (n->type) {
    case AST_IDENT: return IS_NAME(ident.name) ? AOT_READS : 0;
    case AST_ASSIGN: return USES(assign.expr) | (IS_NAME(assign.name) ? AOT_BINDS : 0);
    case AST_LIST_PATTERN_ASSIGN:
        return USES(list_pattern_assign.expr) |
            (aot_any_is(n->data.list_pattern_assign.names, n->data.list_pattern_assign.name_count, name) ? AOT_BINDS : 0);
    case AST_IMPORT: return IS_NAME(import.module_name) ? AOT_BINDS : 0;
    case AST_FUNC: {
        int use = 0;
        if (!aot_any_is(n->data.func.params, n->data.func.param_count, name)) {
            use = aot_body_uses(n->data.func.body, n->data.func.body_count, name);
            if (n->data.func.param_defaults) use |= ALL_USE(func.param_defaults, func.param_count);
        }
        return (use ? use | AOT_CLOSES : 0) | (IS_NAME(func.name) ? AOT_BINDS : 0);
    }
    case AST_LAMBDA: {
        int use = aot_any_is(n->data.lambda.params, n->data.lambda.param_count, name) ? 0 : USES(lambda.body);
        return use ? use | AOT_CLOSES : 0;
    }
    case AST_FOR:
        return USES(forloop.iter) | (IS_NAME(forloop.var) ? 0 : ALL_USE(forloop.body, forloop.body_count));
    case AST_LISTCOMP:
        return USES(listcomp.iter) | (IS_NAME(listcomp.var) ? 0 : USES(listcomp.expr) | USES(listcomp.filter));
    case AST_TRY:
        return ALL_USE(trycatch.try_body, trycatch.try_count) |
            (n->data.trycatch.err_name && IS_NAME(trycatch.err_name) ? 0 : ALL_USE(trycatch.catch_body, trycatch.catch_count));
    case AST_BINOP: return USES(binop.left) | USES(binop.right);
    case AST_UNARY: return USES(unary.operand);
    case AST_RELATION: return USES(relation.left) | USES(relation.right);
    case AST_IF:
        return USES(cond.cond) | ALL_USE(cond.if_body, cond.if_count) | ALL_USE(cond.else_body, cond.else_count);
    case AST_LOOP: return USES(loop.cond) | ALL_USE(loop.body, loop.body_count);
    case AST_RETURN: return USES(ret.expr);
    case AST_BLOCK: case AST_UNOBSERVED: return ALL_USE(block.stmts, block.count);
    case AST_PROGRAM: return ALL_USE(program.stmts, program.count);
    case AST_LIST: return ALL_USE(list.elems, list.count);
    case AST_INDEX: return USES(index.target) | USES(index.index);
    case AST_SLICE: return USES(slice.target) | USES(slice.start) | USES(slice.end);
    case AST_INTERROGATE: {
        /* `what is x at 3` and the like only go by the name (compiler.c, AST_INTERROGATE). */
        const ASTNode *about = n->data.interrogate.expr;
        const int past = n->data.interrogate.at_expr || n->data.interrogate.when_expr;
        int use = USES(interrogate.at_expr) | USES(interrogate.when_expr);
        if (!about || about->type != AST_IDENT) return use | aot_uses(about, name);
        if (past || !IS_NAME(interrogate.expr->data.ident.name)) return use;
        return use | (n->data.interrogate.kind == 6 ? AOT_ASKS : AOT_READS);
    }
    case AST_DICT: return ALL_USE(dict.keys, dict.count) | ALL_USE(dict.vals, dict.count);
    case AST_DOT: return USES(dot.target);
    case AST_DOT_ASSIGN: return USES(dot_assign.target) | USES(dot_assign.expr);
    case AST_INDEX_ASSIGN: return USES(index_assign.target) | USES(index_assign.index) | USES(index_assign.expr);
    case AST_MATCH: {
        int use = USES(match.expr) | ALL_USE(match.patterns, match.case_count);
        for (int i = 0; i < n->data.match.case_count; i++)
            use |= aot_all_use(n->data.match.bodies[i], n->data.match.body_counts[i], name);
        return use;
    }
    case AST_NUM: case AST_STR: case AST_BOOL: case AST_NULL: case AST_PREDICATE: case AST_BREAK: case AST_CONTINUE:
        return 0;
    }
#undef USES
#undef ALL_USE
#undef IS_NAME
    return 0;
}
/* The nearest environment from `from` outwards that has `name`. */
static Env *aot_env_with(Env *from, const char *name) {
    int i = -1, d = 0;
    return from ? env_resolve_chain(from, name, env_hash_name(name), &i, &d) : NULL;
}
/* Does something between `from` and `home` bind `name`? */
static int aot_bound_within(Env *from, const Env *home, const char *name) {
    const Env *at = aot_env_with(from, name);
    for (const Env *e = from; at && e != home; e = e->parent)
        if (e == at) return 1;
    return 0;
}
/* The running call whose texts start in `home`, or NULL if it has ended. */
static const AotHandler *aot_text_owner(const Env *home) {
    for (int i = aot_error_frame_n; i-- > 0;) {
        const AotHandler *h = aot_error_frames[i].texts;
        if (h && h->env == home) return h;
    }
    return NULL;
}
static int aot_unset_in(const AotHandler *h, const char *name) {
    if (h && h->call)
        for (const char *const *unset = h->call->unset; *unset; unset++)
            if (strcmp(*unset, name) == 0) return 1;
    return 0;
}
static inline int aot_in_word(char c) { return isalnum((unsigned char)c) || c == '_'; }
/* Does `name` occur in the text as a word? */
static int aot_has_word(const char *text, const char *name) {
    const size_t n = strlen(name);
    for (const char *at = text; (at = strstr(at, name)); at++)
        if ((at == text || !aot_in_word(at[-1])) && !aot_in_word(at[n])) return 1;
    return 0;
}
static __attribute__((noinline)) void aot_check_text(const char *text, Env *start) {
    TokenList tokens;
    ASTNode *tree = NULL;
    int parsed = 0;
    const int errors = g_parse_errors;
    for (Env *home = start; (home = aot_env_with(home, AOT_HIDDEN)); home = home->parent) {
        const AotHidden *hidden = (const AotHidden *)(uintptr_t)aot_unbox_i64_owned(env_get_counted(home, AOT_HIDDEN));
        const AotHandler *owner = aot_text_owner(home);
        for (int k = 0; hidden->names[k]; k++) {
            const char *name = hidden->names[k];
            if (!aot_has_word(text, name) || aot_bound_within(start, home, name)) continue;
            if (hidden->kinds[k] == '2' && aot_env_bound(home, name)) continue;
            if (hidden->kinds[k] == '3' && owner && !aot_env_bound(owner->vars, name)) continue;
            if (!parsed) {
                parsed = 1;
                eigs_diag_suppress_begin();
                tokens = tokenize(text);
                tree = parse(&tokens);
                eigs_diag_suppress_end();
            }
            const int use = g_parse_errors == errors ? aot_uses(tree, name) : 0;
            if (!use || (use == AOT_ASKS && aot_env_bound(home, name))) continue;
            if (!(use & (AOT_BINDS | AOT_CLOSES)) && aot_unset_in(owner, name)) continue;
            fflush(stdout);
            fprintf(stderr, "AOT: eval code in '%s' names '%s', a variable of that function. Compiled code keeps "
                    "it where such text can't find it. Give the variable a name that the text doesn't use, or "
                    "let the text be a function and pass it the value.\n", hidden->fn, name);
            exit(1);
        }
    }
    if (!parsed) return;
    g_parse_errors = errors;
    free_tokenlist(&tokens);
    free_ast(tree);
}
Value *builtin_eval(Value *arg);
static __attribute__((cold, noinline, noreturn)) void aot_stop_eval(const char *function) {
    fflush(stdout);
    if (strcmp(function, "<module>") == 0)
        fprintf(stderr, "AOT: a loop, comprehension or `catch` calls `eval`, which it got from code that the "
                "compiler didn't know. The text can't find its variable in compiled code. Call `eval` by its "
                "name there.\n");
    else
        fprintf(stderr, "AOT: function '%s' calls `eval`, which it got from code that the compiler didn't know. "
                "The text can't find the variables of that function in compiled code. Call `eval` by its "
                "name there.\n", function);
    exit(1);
}
/* `eval`, and `eval` as a value. */
static Value *aot_eval(Value *arg) {
    if (arg && arg->type == VAL_STR) {
        const AotErrorFrame *f = aot_error_frame_n ? &aot_error_frames[aot_error_frame_n - 1] : NULL;
        /* Or does the interpreter call it? Then it has more calls. */
        const int called_here = f && g_vm.frame_count <= aot_error_frame_n;
        if (called_here && !f->texts && strcmp(f->name, "<module>") != 0) aot_stop_eval(f->name);
        if (!(called_here && f->texts && f->texts->call && f->texts->call->known))
            aot_check_text(arg->data.str, g_builtin_call_env ? g_builtin_call_env : g_global_env);
    }
    return AOT_FOREIGN(builtin_eval(arg));
}
#else
#define aot_eval builtin_eval
#endif
/* A use of a function before its `define` has run. The compiler looks the name up
 * where it can mean something else then (G_LATE_DEFS), but not if only such code
 * can use it so early. */
static __attribute__((cold, noinline, unused))
void aot_not_defined_yet(Env *e, const char *name) {
    if (!aot_env_bound(e, name)) aot_undefined_name(e, name);
    fflush(stdout);
    fprintf(stderr, "AOT: a file or text that the compiler didn't know calls a function that uses '%s' before "
            "the program defines it. The name means something else until then, a builtin or what such a "
            "file has defined. Define '%s' before that code runs, or give it another name.\n", name, name);
    exit(1);
}

/* (#86) native argv -> the VM's args convention: builtin_args reads
 * g_argv[2..] (slot 0 = runtime, 1 = script). The native binary's user
 * args start at argv[1], so shift by one synthetic slot. */
/* (round 189, #188) The build-time refusal of task_spawn is by NAME over the
 * compiled unit's AST. A module loaded at RUN time (computed path, so never
 * spliced) is interpreted by the linked VM, and its task_spawn enqueued a task
 * that nothing ever pumped: native main() has no VM run loop, so task_join
 * returned its placeholder null at rc 0 -- silent wrong. Rebinding the name
 * at boot turns that into a named death at the call, the same
 * shape the VM uses for sandbox-blocked builtins. task_spawn is the only
 * scheduler entry point (the other task_* builtins match the VM's
 * no-scheduler behaviour without it). */
static Value *aot_task_spawn_no_loop(Value *arg) {
    (void)arg;
    rt_error(EK_LIMIT, g_trace_current_line,
             "AOT: task_spawn -- no run loop: cooperative tasks are pumped by the VM dispatch loop, which a native program does not have; interpreted code reached it at run time (eval, or a load the emitter could not splice) (ouroboros#188)");
    return make_null();
}
/* Interpreted modules see the builtins too, but not the global env. */
static void aot_replace_builtins(void) {
    aot_set(g_builtin_env, "task_spawn", make_builtin(aot_task_spawn_no_loop));
    aot_set(g_builtin_env, "spawn", make_builtin(aot_spawn));
#ifdef AOT_TEXT_CHECKS
    aot_set(g_builtin_env, "eval", make_builtin(aot_eval));
#endif
}
static void aot_args(int argc, char **argv) {
    char **shifted = (char**)malloc(((size_t)argc + 1) * sizeof(char*));
    shifted[0] = argv[0];
    shifted[1] = argv[0];
    for (int i = 1; i < argc; i++) shifted[i + 1] = argv[i];
    eigenscript_set_args(argc + 1, shifted);
}

/* general index-assign (#86): `target[idx] is val` on a boxed value.
 * Mirrors OP_INDEX_SET: list (integer index, in range -> replace, old ref
 * dropped), dict (string key -> set), buffer (numeric value). Consumes
 * target and idx; adopts val. */
/* Integer-index write (#130) — aot_index_set with the index already a known
 * double, minus the box. The twin of aot_index_get_i; the diagnostics are
 * byte-identical because `d` is the same double the box would have carried.
 * A VAL_DICT target falls to the final raise here exactly as it does there,
 * since the dict arm requires a VAL_STR index. */
static void aot_index_set_i(Value *target, double d, Value *val) {
    int i;
    if (target && target->type == VAL_LIST) {
        if (!aot_idx_is_int(d, &i))
            aot_refuse_float("index must be an integer", d);
        else if (aot_idx_resolve(&i, target->data.list.count)) {
            /* Store first, release the old occupant after (OP_INDEX_SET's
             * order); the slot adopts val's reference (a number is stored as
             * an immediate and its box released). */
            EigsSlot old = list_slot(target, i);
            list_set_owned(target, i, val); val = NULL;
            slot_decref(old);
        } else
            aot_raise_index_range("index", d, "list length", target->data.list.count);
    } else if (target && target->type == VAL_BUFFER) {
        aot_buf_store_val(target, (EigsNum){.value.f64 = d}, val);
    } else if (target && target->type == VAL_BYTES) {
        aot_byte_store(target, (EigsNum){.value.f64 = d}, val);
    } else {
        rt_error(EK_TYPE, g_trace_current_line, "cannot index %s for assignment",
                 target ? val_type_name(target->type) : "null");
    }
    if (val) val_decref(val);
    if (target) val_decref(target);
}

static void aot_index_set(Value *target, Value *idx, Value *val) {
    if (target && target->type == VAL_LIST && idx && val_is_number(idx)) {
        EigsNum index = aot_subscript_number(idx);
        int i;
        if (!aot_index_number(index, &i))
            aot_refuse_float("index must be an integer", aot_num_proven(idx));
        else if (aot_idx_resolve(&i, target->data.list.count)) {
            /* Store first, release the old occupant after (OP_INDEX_SET's
             * order); the slot adopts val's reference (a number is stored as
             * an immediate and its box released). */
            EigsSlot old = list_slot(target, i);
            list_set_owned(target, i, val); val = NULL;
            slot_decref(old);
        } else
            aot_raise_typed_index_range("index", index, "list length", target->data.list.count);
    } else if (target && target->type == VAL_DICT && idx && idx->type == VAL_STR) {
        if (val_str_has_nul(idx)) rt_error(EK_VALUE, g_trace_current_line, "dict key contains NUL");
        else { dict_set_owned(target, idx->data.str, val); val = NULL; }
    } else if (target && target->type == VAL_BUFFER && idx && val_is_number(idx)) {
        aot_buf_store_val(target, aot_subscript_number(idx), val);
    } else if (target && target->type == VAL_BYTES && idx && val_is_number(idx)) {
        aot_byte_store(target, aot_subscript_number(idx), val);
    } else {
        rt_error(EK_TYPE, g_trace_current_line, "cannot index %s for assignment",
                 target ? val_type_name(target->type) : "null");
    }
    if (val) val_decref(val);
    if (target) val_decref(target);
    if (idx) val_decref(idx);
}

/* ---- dot field access (#86) — mirrors the VM's field opcodes exactly ----
 * READ (vm.c ~1178): dict -> the field's value (missing -> null); ANY other
 * type, null included, raises EK_TYPE "cannot access field". The null
 * exemption was removed upstream by EigenScript #898 ("null is not a dict")
 * — optional-chaining through a miss is now an error rather than a quiet
 * null, so the AOT must raise where it used to answer. SET (vm.c ~1285):
 * dict -> set; a NULL-typed target is STILL a silent no-op (#898 changed the
 * read only — do not "symmetrize" this, it would diverge from the oracle);
 * any other type raises EK_TYPE "cannot set field". Both consume the owned
 * target (emit_val results are owned, same convention as aot_index_get);
 * dot_get returns owned. */
static Value *aot_dot_get(Value *target, const char *key) {
    Value *result = NULL;
    if (target && target->type == VAL_DICT) {
        int found;
        EigsSlot v = aot_member_slot(target, key, &found);
        if (found) result = slot_to_value(v);
    } else if (target) {
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    }
    if (target) val_decref(target);
    return result ? result : make_null();
}

/* MONOMORPHIC INLINE CACHE for a dict field read (ouroboros#130).
 *
 * Profiled on DMG's emulation loop: dict_get 14.9% and
 * __strcmp_sse2_unaligned 11.8%, against 3.5% for the emulation itself.
 * Two cheaper ideas were measured and BOTH did nothing — fusing the
 * read+unbox (1.025x) and pre-hashing the key (0.998x) — because the cost
 * is neither refcounting nor computing the hash: it is the bucket walk and
 * the key strcmp inside the lookup.
 *
 * So cache per SITE. A site like `cpu.pc` sees the same dict object every
 * time, so the slot index and the dict's own key POINTER are stable; a hit
 * is a bounds check plus a pointer compare plus an array index, with no
 * hash and no strcmp. A miss (different shape, grown dict, rehash) falls
 * back to the normal lookup and re-arms. Correct for any dict because the
 * guard validates the cached slot still holds that exact key pointer. */
/* Non-static in eigenscript.c but absent from eigenscript.h (EigenScript#1055);
 * declared here so the IC helpers below are not implicitly declared. */
int env_hash_find_dict(Value *dict, const char *key, uint32_t h);

/* Resolve a field to its slot index through the per-site cache, re-arming on
 * a miss. Returns -1 if the dict has no such key. Shared by all three ICs. */
static inline int aot_ic_slot(Value *target, const char *key,
                              int *ic, const char **ick) {
    int i = *ic;
    if (i >= 0 && i < target->data.dict.count &&
        target->data.dict.keys[i] == *ick) return i;
    i = env_hash_find_dict(target, key, env_hash_name(key));
    if (i >= 0) { *ic = i; *ick = target->data.dict.keys[i]; }
    return i;
}

/* Namespace slots are projections of their attached Env, not authoritative
 * dictionary array entries. Cached and static-index dot siblings must use this
 * lookup rather than reuse a possibly stale mirrored slot. Returns the
 * BORROWED value slot; *found says whether the key exists (a stored null is
 * a found null slot). */
/* Returned BY VALUE: an out-parameter would be an address-taken local in
 * every inlined caller, and on this build that is a stack frame plus a
 * -fstack-protector canary on the hot path (measured on DMG's `mem.data`
 * reads; the same effect aot_dot_num_si_cold documents). */
typedef struct { EigsSlot slot; int found; } AotFieldRead;
static __attribute__((noinline)) AotFieldRead aot_dot_ns_read(Value *target, const char *key) {
    AotFieldRead r;
    r.slot = aot_member_slot(target, key, &r.found);
    return r;
}
static inline AotFieldRead aot_dot_value_ic(Value *target, const char *key,
                                            int *ic, const char **ick) {
    if (__builtin_expect(target->module_ns != 0, 0)) return aot_dot_ns_read(target, key);
    int i = aot_ic_slot(target, key, ic, ick);
    if (i < 0 && target->handle_kind) aot_handle_miss(target, key);
    AotFieldRead r;
    r.found = i >= 0;
    r.slot = (i >= 0) ? dict_value_slot(target, i) : slot_null();
    return r;
}

static inline Value *aot_dot_borrow_ic(Value *target, const char *key,
                                       int *ic, const char **ick) {
    if (target && target->type == VAL_DICT) {
        AotFieldRead fr = aot_dot_value_ic(target, key, ic, ick);
        EigsSlot v = fr.slot; int found = fr.found;
        return found ? aot_slot_borrow(v) : NULL;
    }
    if (target)
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    return NULL;   /* null target reads null, silently — the #898 contract */
}
/* The BASE-position field borrow (see aot_slot_base). */
static inline Value *aot_dot_borrow_base_ic(Value *target, const char *key,
                                            int *ic, const char **ick) {
    if (__builtin_expect(target && target->type == VAL_DICT, 1)) {
        AotFieldRead fr = aot_dot_value_ic(target, key, ic, ick);
        EigsSlot v = fr.slot; int found = fr.found;
        return found ? aot_slot_base(v) : NULL;
    }
    if (target)
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    return NULL;
}
/* The slot form of aot_dot_borrow_ic for the borrowed numeric compares
 * (aot_*_nbs_t): no box for a numeric field. A missing key, and the silent
 * C-NULL target, read as the null slot -- what the Value form's NULL becomes
 * in those compares. */
static inline EigsSlot aot_dot_borrow_slot_ic(Value *target, const char *key,
                                              int *ic, const char **ick) {
    if (__builtin_expect(target && target->type == VAL_DICT, 1)) {
        return aot_dot_value_ic(target, key, ic, ick).slot;
    }
    if (target)
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    return slot_null();
}

/* Target-borrowed variants (#130). When the target expression is a plain C
 * Value* variable it is live for the whole statement, so the incref/decref
 * pair the consuming forms require is pure bookkeeping — measured at 11.7% of
 * runtime across val_incref/val_decref once the boxes were gone. These do not
 * consume the target; the RESULT keeps the same ownership as the form each
 * mirrors, so only the emitter's target expression changes. */
static __attribute__((noinline)) Value *aot_dot_get_tb_slow(Value *target, const char *key,
                                                           int *ic, const char **ick) {
    if (target && target->type == VAL_DICT) {
        AotFieldRead fr = aot_dot_value_ic(target, key, ic, ick);
        EigsSlot v = fr.slot; int found = fr.found;
        return found ? slot_to_value(v) : make_null();
    }
    if (target)
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    return make_null();
}

static __attribute__((noinline)) double aot_dot_num_tb_slow(Value *target, const char *key,
                                                           int *ic, const char **ick, const char *site) {
    if (target && target->type == VAL_DICT) {
        double d;
        AotFieldRead fr = aot_dot_value_ic(target, key, ic, ick);
        EigsSlot v = fr.slot; int found = fr.found;
        if (aot_slot_num_if(v, &d)) return d;
        aot_nonnum_raise(site, found ? val_type_name(slot_type(v)) : "null");
    }
    if (target)
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    rt_error(EK_TYPE, g_trace_current_line, "non-numeric value in a numeric context at %s (null)", site);
}

static __attribute__((noinline)) void aot_dot_set_num_tb_slow(Value *target, const char *key, double d,
                                                             int *ic, const char **ick) {
    if (target && target->type == VAL_DICT) {
        if (target->module_ns) {
            dict_set_owned(target, key, make_float(d));
            return;
        }
        int i = aot_ic_slot(target, key, ic, ick);
        if (i >= 0) {
            /* An immediate store over any occupant (released after). */
            dict_value_set_f64(target, i, d);
        } else {
            dict_set_owned(target, key, make_float(d));
        }
    } else if (target && target->type != VAL_NULL) {
        rt_error(EK_TYPE, g_trace_current_line, "cannot set field '%s' on %s",
                 key, val_type_name(target->type));
    }
}

static double aot_dot_num_ic(Value *target, const char *key,
                             int *ic, const char **ick, const char *site) {
    if (target && target->type == VAL_DICT) {
        double d;
        AotFieldRead fr = aot_dot_value_ic(target, key, ic, ick);
        EigsSlot v = fr.slot; int found = fr.found;
        if (aot_slot_num_if(v, &d)) {
            val_decref(target);
            return d;
        }
        aot_nonnum_raise(site, found ? val_type_name(slot_type(v)) : "null");
    }
    if (target) {
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
    }
    rt_error(EK_TYPE, g_trace_current_line, "non-numeric value in a numeric context at %s (null)", site);
}

/* IC'd generic field read — same contract as aot_dot_get (consumes the owned
 * target, returns owned). The numeric IC above only covers sites the numeric
 * inference already proved numeric; measured on DMG that was 0.9 reads per
 * emulated cycle against a dict_get still holding 10.8% of runtime, i.e. most
 * field traffic is BOXED and never saw the cache. This covers the rest. */
static Value *aot_dot_get_ic(Value *target, const char *key,
                             int *ic, const char **ick) {
    if (target && target->type == VAL_DICT) {
        AotFieldRead fr = aot_dot_value_ic(target, key, ic, ick);
        EigsSlot v = fr.slot; int found = fr.found;
        Value *r = found ? slot_to_value(v) : make_null();
        val_decref(target);
        return r;
    }
    if (target) {
        rt_error(EK_TYPE, g_trace_current_line, "cannot access field '%s' on %s",
                 key, val_type_name(target->type));
        val_decref(target);
    }
    return make_null();
}

/* IC'd NUMERIC field write. The rhs arrives as a C double, so the common
 * case — the slot already holds a sole-owned VAL_FLOAT — allocates nothing and
 * frees nothing: the existing box is reused. That is the point. `ctx.pc is
 * ctx.pc + 1` in DMG's dispatch was a make_float plus a free_value per write
 * (8.5% + 7.1% of runtime between them) on top of the lookup.
 *
 * Reuse is gated on refcount == 1, so no other holder can observe the box
 * change identity-for-value: anything that read the field through
 * aot_dot_get(_ic) increfs, which forces the replacing path instead. Slots
 * holding a shared or non-numeric value, and keys not present at all, fall
 * back to semantics identical to aot_dot_set. */
static void aot_dot_set_num_ic(Value *target, const char *key, double d,
                               int *ic, const char **ick, int assign_error) {
    if (target && target->type == VAL_DICT) {
        if (target->module_ns) {
            dict_set_owned(target, key, make_float(d));
            val_decref(target);
            return;
        }
        int i = aot_ic_slot(target, key, ic, ick);
        if (i >= 0) {
            /* An immediate store over any occupant (released after). */
            dict_value_set_f64(target, i, d);
        } else {
            dict_set_owned(target, key, make_float(d));
        }
    } else if (target && target->type != VAL_NULL) {
        rt_error(EK_TYPE, g_trace_current_line,
                 assign_error ? "cannot assign field '%s' on %s" :
                                "cannot set field '%s' on %s",
                 key, val_type_name(target->type));
    }
    if (target) val_decref(target);
}

/* IC'd generic field write — mirrors dict_set_hashed's replace arm exactly
 * (store, then release the old occupant) and then the owned-argument
 * convention of dict_set_owned. */
static void aot_dot_set_ic(Value *target, const char *key, Value *val,
                           int *ic, const char **ick, int assign_error) {
    if (target && target->type == VAL_DICT) {
        if (target->module_ns) {
            dict_set_owned(target, key, val);
            val_decref(target);
            return;
        }
        int i = aot_ic_slot(target, key, ic, ick);
        if (i >= 0) {
            EigsSlot old = dict_value_slot(target, i);
            dict_value_set_owned(target, i, val);   /* adopts val's ref */
            slot_decref(old);
        } else {
            dict_set_owned(target, key, val);
        }
    } else {
        if (target && target->type != VAL_NULL)
            rt_error(EK_TYPE, g_trace_current_line,
                     assign_error ? "cannot assign field '%s' on %s" :
                                    "cannot set field '%s' on %s",
                     key, val_type_name(target->type));
        if (val) val_decref(val);
    }
    if (target) val_decref(target);
}

static void aot_dot_set(Value *target, const char *key, Value *val) {
    if (target && target->type == VAL_DICT) {
        dict_set_owned(target, key, val);   /* adopts val's ref */
    } else {
        if (target && target->type != VAL_NULL)
            rt_error(EK_TYPE, g_trace_current_line, "cannot set field '%s' on %s",
                     key, val_type_name(target->type));
        if (val) val_decref(val);
    }
    if (target) val_decref(target);
}

/* ---- for-loop iteration over a list/buffer (range materializes to a list) ---
 * Round 71: the first version conflated "not iterable" with "iterable of
 * length 0" — a `for` over a runtime number/string/null/dict silently ran
 * zero iterations and execution continued (VM: "'for' requires a list or
 * buffer, got num", rc 1; AOT printed the untouched accumulator, rc 0 — a
 * silent wrong number). The iterable's kind is a runtime fact (`xs[1]`),
 * so no static refusal can stand in for this check. */
static long aot_iter_len(Value *v) {
    if (v) {
        if (v->type == VAL_LIST)   return v->data.list.count;
        if (v->type == VAL_BUFFER) return v->data.buffer.count;
        if (v->type == VAL_BYTES)  return v->data.bytes.count;
    }
    rt_error(EK_TYPE, g_trace_current_line,
             "'for' requires a list or buffer, got %s",
             v ? val_type_name(v->type) : "null");
    return 0; /* unreachable */
}
/* The same for a loop that reads the bytes of a byte_buffer without a box. If the
 * compiler was wrong about what is walked, the program stops here. */
static long aot_bytes_len(Value *v) {
    if (!v || v->type != VAL_BYTES) {
        fprintf(stderr, "loop over the bytes of a value that isn't a byte_buffer: %s\n",
                v ? val_type_name(v->type) : "null");
        exit(1);
    }
    return v->data.bytes.count;
}
static Value *aot_iter_get(Value *v, long k) {   /* owned element k */
    if (v->type == VAL_LIST)   return list_get_owned(v, (int)k);
    if (v->type == VAL_BUFFER) return make_float(aot_buffer_read_num(v, k));
    if (v->type == VAL_BYTES)  return make_int(v->data.bytes.data[k]);
    rt_error(EK_TYPE, g_trace_current_line,
             "'for' requires a list or buffer, got %s", val_type_name(v->type));
    return make_null(); /* unreachable */
}

/* `for i in range of …` that counts in C (#422): how many elements
 * builtin_range would put into the list. A step of 0 counts as 1 there. What it
 * refuses, it gets to refuse, with its own error. */
static __attribute__((noinline, cold)) void aot_range_refused(Env *g, int given, int64_t from, int64_t to, int64_t step) {
    Value *arg = make_int(to);
    if (given > 1) {
        Value *bounds = make_list(given);
        list_append_owned(bounds, make_int(from));
        list_append_owned(bounds, arg);
        if (given > 2) list_append_owned(bounds, make_int(step));
        arg = bounds;
    }
    val_decref(aot_call_name(g, "range", arg));
}
static inline int64_t aot_range_count(Env *g, int given, int64_t from, int64_t to, int64_t *step) {
    int64_t by = *step;
    if (from == (int)from && to == (int)to && by == (int)by) {
        if (by == 0) by = *step = 1;
        int64_t count = by > 0 ? (to - from + by - 1) / by : (from - to - by - 1) / -by;
        if (count <= 1000000) return count;
    }
    aot_range_refused(g, given, from, to, *step);
    return 0;
}
/* The same for bounds whose kind shows only now. Takes `arg` over. */
static int64_t aot_range_count_of(Env *g, Value *arg, int64_t *from, int64_t *step) {
    if (arg->type == VAL_INT)
        return aot_range_count(g, 1, 0, aot_unbox_i64_owned(arg), step);
    Value *all = aot_call_name(g, "range", arg);
    int64_t count = all->data.list.count;
    if (count > 0) *from = aot_unbox_i64_owned(list_get_owned(all, 0));
    if (count > 1) *step = aot_unbox_i64_owned(list_get_owned(all, 1)) - *from;
    val_decref(all);
    return count;
}

/* Comprehensions retain one lexical slot across iterations. Register the
 * accumulator, source and current element before executing user expressions,
 * so a caught error drops the partially constructed result. */
typedef struct {
    Value *source, *out;
    EigsSlot item;
    long index, limit;
    AotForOwned owned_out, owned_source, owned_item;
} AotComprehension;

static void aot_comp_begin(AotComprehension *c) {
    c->out = make_list(0);
    aot_for_owned_begin(&c->owned_out, NULL, c->out);
}
static void aot_comp_source(AotComprehension *c, Value *source) {
    c->source = source;
    aot_for_owned_begin(&c->owned_source, NULL, source);
    c->limit = aot_iter_len(source);
    c->index = 0;
    c->item = slot_null();
    aot_for_owned_begin(&c->owned_item, &c->item, NULL);
}
static int aot_comp_next(AotComprehension *c, const char *history) {
    if (c->index >= c->limit || c->index >= aot_iter_len(c->source)) return 0;
    Value *element = aot_iter_get(c->source, c->index++);
    if (history && g_trace_hist) trace_assign_filtered(history, eigs_container_slot(element));
    aot_lv_set(&c->item, element);
    return 1;
}
static Value *aot_comp_end(AotComprehension *c) {
    aot_for_owned_end(&c->owned_item);
    aot_for_owned_end(&c->owned_source);
    c->owned_out.saved = NULL;
    aot_for_owned_end(&c->owned_out);
    return c->out;
}

/* `dispatch of [table, key, ctx]` without heap-allocating the argument vector
 * (#130). Measured on DMG: builtin_dispatch is 27.7% of total runtime with
 * children, and every emulated instruction paid a make_list(3) plus a
 * make_float for the key before any emulation happened.
 *
 * builtin_dispatch reads items[0..2] through borrowed views, validates, and
 * calls the handler with items[2] ALONE — the vector never escapes it and
 * nothing releases it — so the vector can live on the stack. Its items are
 * BORROWED slots (#1665 arm D): the key is an immediate, so no stack Value
 * stands in for it, and a numeric context reaches a builtin handler as the
 * fresh box builtin_dispatch makes for it.
 *
 * Consumes table and ctx and returns owned, matching aot_call_name. */
static Value *aot_call_closure(Value *fn, Value *rec, Value *arg, int single);
/* The function `dispatch` finds for this table and key, borrowed, or NULL. */
static inline Value *aot_dispatch_target(const Value *table, double key) {
    int k;
    if (!table || table->type != VAL_LIST || !aot_idx_is_int(key, &k)
        || k < 0 || k >= table->data.list.count) return NULL;
    EigsSlot s = list_slot(table, k);
    return slot_is_heap(s) ? slot_as_ptr(s) : NULL;
}
/* A closure is called directly: through the builtin every level of a recursion
 * would take a second frame, for the forwarder. Consumes table and ctx when it
 * answers; NULL when `fn` is something else. */
static Value *aot_dispatch_closure(Value *fn, Value *table, Value *ctx) {
    Value *rec = fn && fn->type == VAL_FN ? aot_fn_record(fn) : NULL;
    if (!rec) return NULL;
    val_incref(fn);
    val_decref(table);
    return aot_call_closure(fn, rec, ctx, 1);
}
/* A handler that is a compiled function or an ordinary builtin doesn't need the
 * VM's list of calls. */
static inline int aot_needs_calls(const Value *fn);
static inline Value *aot_run_dispatch(const Value *fn, Value *lst) {
    if (fn && fn->type == VAL_BUILTIN && !aot_needs_calls(fn))
        return AOT_FOREIGN(AOT_GATED(builtin_dispatch, lst));
    return AOT_FOREIGN(AOT_FROM_HERE(AOT_ENTERED(AOT_GATED_VM(builtin_dispatch, lst))));
}
/* The builtin's path. Its handler takes one argument, also when that is a
 * list and the handler is a compiled function of several parameters. A native
 * handler that returns its argument returns it without a reference of its own:
 * builtin_dispatch leaves that to its caller. An error stays pending: the
 * caller releases its operands first and then asks aot_dispatched. */
static Value *aot_dispatch_builtin(Value *fn, Value *lst, Value *ctx) {
    int native = fn && fn->type == VAL_BUILTIN;
    if (native) aot_single_arg(fn, ctx);
    Value *res = aot_run_dispatch(fn, lst);
    aot_single_list_target = NULL;
    if (g_exit_requested) exit(g_exit_code);
    if (native && res == ctx) val_incref(res);
    return res;
}
/* The same for `dispatch` called by name or as a value: `arg` is its list. An
 * interpreted function's result has a reference of its own. builtin_dispatch
 * doesn't say so, and aot_finish_call would add another one (EigenScript#3301). */
static Value *aot_dispatch_named(Value *arg) {
    Value *fn = NULL;
    if (arg && arg->type == VAL_LIST && arg->data.list.count == 3) {
        EIGS_VIEW(table_view); EIGS_VIEW(key_view); EIGS_VIEW(ctx_view);
        Value *key = list_get_view(arg, 1, &key_view);
        if (key && val_is_number(key))
            fn = aot_dispatch_target(list_get_view(arg, 0, &table_view), aot_num_proven(key));
        if (fn && fn->type == VAL_BUILTIN) aot_single_arg(fn, list_get_view(arg, 2, &ctx_view));
    }
    int interpreted = fn && fn->type == VAL_FN;
    Value *res = aot_run_dispatch(fn, arg);
    aot_single_list_target = NULL;
    return interpreted ? aot_settle_owned(arg, res) : res;
}
static inline Value *aot_dispatched(Value *res) {
    if (g_has_error) {
        val_decref(res);
        aot_error_exit();
    }
    return res ? res : make_null();
}
/* (round 164) the generic dispatch with a Value key: the builtin runs its
 * own key checks ("key must be a number", "must be an integer") so the
 * shadow fast path can hand it anything it could not prove. Consumes all
 * three, returns owned, like aot_dispatch. */
static Value *aot_dispatch_v(Value *table, Value *keyv, Value *ctx) {
    Value *fn = keyv && val_is_number(keyv) ? aot_dispatch_target(table, aot_num_proven(keyv)) : NULL;
    Value *called = aot_dispatch_closure(fn, table, ctx);
    if (called) { val_decref(keyv); return called; }
    EigsSlot items[3] = { eigs_container_slot(table), eigs_container_slot(keyv),
                          eigs_container_slot(ctx) };
    Value lst;
    memset(&lst, 0, sizeof lst);
    lst.type = VAL_LIST;
    *list_values_storage_ref(&lst) = items; lst.data.list.count = 3; lst.data.list.capacity = 3;
    Value *res = aot_dispatch_builtin(fn, &lst, ctx);
    val_decref(table); val_decref(keyv); val_decref(ctx);
    return aot_dispatched(res);
}
/* (round 164) shadow dispatch: a direct C call when the key is an in-range
 * integer with a compiled handler in the shadow slot (the slot is written in
 * lockstep with the Value table at every store site); otherwise the
 * builtin's path, byte-for-byte. ctx is passed BORROWED, as compiled code
 * passes every Value* argument to a compiled callee. */
/* (round 169) the shadow dispatch in a NUMERIC context: the direct call's
 * double is returned unboxed (no make_float per emulated instruction); the
 * builtin's path is unboxed with the checked unbox, which is loud where
 * the VM would carry a null into the next operation (ouroboros#202). */
static inline double aot_dispatch_sh_num(Value *table, Value *keyv, Value *ctx,
                                         double (**sh)(Value*), int shn, const char *site) {
    if (shn >= 0 && keyv && val_is_number(keyv) && table && table->type == VAL_LIST) {
        double d = aot_num_proven(keyv);
        int k;
        if (aot_idx_is_int(d, &k) && k >= 0 && k < shn && k < table->data.list.count && sh[k]) {
            double r = AOT_FOREIGN(sh[k](ctx));
            val_decref(keyv); val_decref(table); val_decref(ctx);
            return r;
        }
    }
    /* the builtin's path answered; a number unboxes, anything else -- the
     * null of a missing entry, a handler that is not compiled -- raises a
     * CATCHABLE type error here. The VM would carry the value into the
     * consuming operator and raise that operator's own message; the kind
     * (type_mismatch) agrees, the text names this site instead (#202). */
    Value *r = aot_dispatch_v(table, keyv, ctx);
    if (r && val_is_number(r)) { double d = aot_num_proven(r); val_decref(r); return d; }
    rt_error(EK_TYPE, g_trace_current_line, "%s: dispatch answered %s where a number was needed",
             site, r ? val_type_name(r->type) : "null");
    if (r) val_decref(r);
    return 0;
}
/* (round 174) BORROWED, UNBOXED shadow dispatch: the table and the context
 * arrive borrowed and the key as a C double, so the hit path is a bounds
 * check and an indirect call -- no make_float, no incref/decref triple. DMG's
 * headless loop paid two incref'd name reads and a heap box per emulated
 * instruction for this call alone. A miss re-enters the consuming path with
 * the operands owned as it expects. */
static inline double aot_dispatch_sh_num_b(Value *table, double d, Value *ctx,
                                           double (**sh)(Value*), int shn, const char *site) {
    if (shn >= 0 && table && table->type == VAL_LIST) {
        int k;
        if (aot_idx_is_int(d, &k) && k >= 0 && k < shn && k < table->data.list.count && sh[k])
            return AOT_FOREIGN(sh[k](ctx));
    }
    val_incref(table); if (ctx) val_incref(ctx);
    return aot_dispatch_sh_num(table, make_float(d), ctx, sh, shn, site);
}
static inline Value *aot_dispatch_sh(Value *table, Value *keyv, Value *ctx,
                                     double (**sh)(Value*), int shn) {
    if (shn >= 0 && keyv && val_is_number(keyv) && table && table->type == VAL_LIST) {
        double d = aot_num_proven(keyv);
        int k;
        if (aot_idx_is_int(d, &k) && k >= 0 && k < shn && k < table->data.list.count && sh[k]) {
            double r = AOT_FOREIGN(sh[k](ctx));
            val_decref(keyv); val_decref(table); val_decref(ctx);
            return make_float(r);
        }
    }
    return aot_dispatch_v(table, keyv, ctx);
}
static Value *aot_dispatch(Value *table, double key, Value *ctx) {
    Value *fn = aot_dispatch_target(table, key);
    Value *called = aot_dispatch_closure(fn, table, ctx);
    if (called) return called;
    EigsSlot items[3] = { eigs_container_slot(table), slot_from_f64(key),
                          eigs_container_slot(ctx) };
    Value lst;
    memset(&lst, 0, sizeof lst);
    lst.type = VAL_LIST;
    *list_values_storage_ref(&lst) = items; lst.data.list.count = 3; lst.data.list.capacity = 3;

    Value *res = aot_dispatch_builtin(fn, &lst, ctx);
    val_decref(table);
    val_decref(ctx);
    return aot_dispatched(res);
}

/* The caller owns arg and may own the callee. A builtin can return arg
 * itself or a borrowed child. Settle the references before propagating a
 * pending error so a native catch cannot skip either operand's release. */
static Value *aot_finish_call(Value *owned_fn, Value *arg, Value *result) {
    if (g_exit_requested) exit(g_exit_code);
    if (arg != result) {
        if (arg && arg->type == VAL_LIST && result) {
            for (int i = 0; i < arg->data.list.count && i < VM_BORROW_SCAN_CAP; i++) {
                if (list_get_ref(arg, i) == result) { val_incref(result); break; }
            }
        }
        val_decref(arg);
    }
    val_decref(owned_fn);
    if (g_has_error) {
        val_decref(result);
        aot_error_exit();
    }
    return result ? result : make_null();
}
static Value *aot_call_value(Value *fn, Value *arg);
static Value *aot_call_name(Env *g, const char *name, Value *arg) {
    return aot_call_value(aot_get_named(g, name), arg);
}

/* One `match` case comparison (#140 follow-on). The VM compiles match as
 * compare-and-jump using ordinary equality, so a non-numeric subject is just
 * values_equal. The PATTERN is owned (emit_val's result) and consumed here;
 * the SUBJECT is borrowed, because it is compared against every pattern in
 * turn and released once by the caller. */
static inline int aot_match_eq(Value *subj, Value *pat) {
    int e = aot_veq_op(subj, pat, "==");
    val_decref(pat);
    return e;
}

/* #353: OP_CALL checks the required prefix before binding any slots. */
static void aot_raise_arity(int argc, int required, int pc) {
    rt_error(EK_VALUE, g_trace_current_line, AOT_ARITY_ERROR,
             argc, argc == 1 ? "" : "s", required < pc ? "at least " : "", required);
}

/* vm_check_arity: a function of at most one parameter takes any count. */
static inline void aot_check_arity(int argc, int required, int pc) {
    if (pc < 2 || argc == pc || (argc < pc && argc >= required)) return;
    aot_raise_arity(argc, argc < pc ? required : pc, pc);
}

/* Defensive fallback for a boxed parameter read outside the argument list.
 * Required arguments are checked first. Omitted defaults skip this read. */
static Value *aot_arg_missing(void) {
    static Value *nul = NULL;
    if (!nul) nul = make_null();
    return nul;
}
/* (round 193, #139) the VM's argument COUNT for a call through a function
 * value, as OP_DEFAULT_PARAM sees it (frame->call_argc): arity>1 receives a
 * list, one element per argument; arity 1 receives the value itself -- a bare
 * literal list is re-collected WHOLE (`g of [1, 2]` binds the list, argc 1)
 * except the empty one (`g of []` is a zero-argument call, argc 0); a null
 * value is a SUPPLIED null (argc 1). */
static inline int aot_args_spread(Value *a) {
    return a && a->type == VAL_LIST && !(aot_callback_top && aot_callback_top->single_list);
}
static inline int aot_argc(Value *a, int nparams) {
    if (aot_args_spread(a)) {
        if (nparams == 1) return a->data.list.count == 0 ? 0 : 1;
        return a->data.list.count;
    }
    return 1;
}
/* (#1665 arm D) a numeric list element has no Value to lend: aot_arg_at
 * boxes it into the statement temporary pool (aot_slot_borrow), so a value
 * wrapper that reads its arguments this way brackets its call with
 * aot_tmp_mark / aot_tmp_drain_to. A NUMERIC parameter reads the slot's
 * double through aot_arg_num_at instead and never boxes. */
static inline Value *aot_arg_at(Value *a, int k) {
    if (aot_args_spread(a)) {
        if (k >= 0 && k < a->data.list.count) return aot_slot_borrow(list_slot(a, k));
        return aot_arg_missing();
    }
    if (a && k == 0) return a;
    return aot_arg_missing();
}
static inline double aot_arg_num_at(Value *a, int k, const char *site) {
    double d;
    if (aot_args_spread(a) && k >= 0 && k < a->data.list.count
        && aot_slot_num_if(list_slot(a, k), &d)) return d;
    return aot_num_ck_bat(aot_arg_at(a, k), site);
}

/* The same two reads for a closure's boxed entry, whose arguments arrive as
 * a borrowed run of slots. */
static inline Value *aot_av_ref(const EigsSlot *av, int argc, int k) {
    return k < argc ? aot_slot_borrow(av[k]) : aot_arg_missing();
}
static inline double aot_av_num(const EigsSlot *av, int argc, int k, const char *site) {
    double d;
    if (k < argc && aot_slot_num_if(av[k], &d)) return d;
    return aot_num_ck_bat(aot_av_ref(av, argc, k), site);
}

/* Run the function of a closure's record; its temporaries go with it. */
static inline Value *aot_run_record(Value *rec, const EigsSlot *av, int argc) {
    int tmp = aot_tmp_mark();
    Value *res = AOT_FOREIGN(aot_rec_info(rec)->run(rec, av, argc));
    aot_tmp_drain_to(tmp);
    return res;
}

/* The forwarder's native half: [record, arguments...]. A defaulted parameter
 * the caller left out arrives as the marker and is not counted. */
AOT_CALLBACK(aot_closure_run) {
    const EigsSlot *av = list_values_storage(__a);
    int argc = 0, n = __a->data.list.count - 1;
    while (argc < n && av[argc + 1].u != slot_from_heap(&aot_apply_fn).u) argc++;
    return aot_run_record((Value *)(uintptr_t)slot_smi_val(av[0]), av + 1, argc);
}
/* The forwarder's frame stands aside while the compiled code runs. It is not
 * a call the program made, so it must not count towards the call limit. */
static Value *aot_closure_apply(Value *arg) {
    int top = g_vm.frame_count - 1;
    CallFrame forwarder = g_vm.frames[top];
    g_vm.frame_count = top;
    Value *res = aot_closure_run(arg);
    g_vm.frames[top] = forwarder;
    g_vm.frame_count = top + 1;
    return res;
}
/* sort_by's key while aot_sort_by runs: calls the closure of that record. */
static _Thread_local Value *aot_key_rec;
AOT_CALLBACK(aot_key_apply) {
    const EigsSlot one = eigs_container_slot(__a);
    return aot_run_record(aot_key_rec, &one, 1);
}
/* Call a closure without entering the interpreter. The ownership chain holds
 * both operands, so an error raised inside releases them on its way out. */
static Value *aot_call_closure(Value *fn, Value *rec, Value *arg, int single) {
    const AotNested *info = aot_rec_info(rec);
    const EigsSlot one = eigs_container_slot(arg);
    const EigsSlot *av = &one;
    int argc = 1;
    if (!single && arg && arg->type == VAL_LIST) {
        /* One parameter takes the list whole; an empty one lets its default fire. */
        if (info->nparams < 2) argc = arg->data.list.count > 0 || info->required;
        else { av = list_values_storage(arg); argc = arg->data.list.count; }
    }
    AotForOwned hold_fn, hold_arg;
    aot_for_owned_begin(&hold_fn, NULL, fn);
    aot_for_owned_begin(&hold_arg, NULL, arg);
    aot_check_arity(argc, info->required, info->nparams);
    Value *res = aot_run_record(rec, av, argc);
    aot_for_owned_end(&hold_arg);
    aot_for_owned_end(&hold_fn);
    return res;
}
/* Is `f of []` a call without an argument? It is for a function whose only
 * parameter has a default; any other one of a single parameter gets the list. */
static int aot_passes_nothing(const Value *fn, const Value *arg) {
    return fn->data.fn.param_count == 1 && arg && arg->type == VAL_LIST && arg->data.list.count == 0
        && ((EigsChunk *)fn->data.fn.body)->first_default == 0;
}
/* Call a VAL_FN, consuming both operands. Its result is always a reference
 * of its own, unlike a builtin's (aot_finish_call). */
static Value *aot_call_fn(Value *fn, Value *arg) {
    int single = aot_single_list_fn == fn;
    aot_single_list_fn = NULL;
    Value *rec = aot_fn_record(fn);
    if (rec) return aot_call_closure(fn, rec, arg, single);
    if (single && fn->data.fn.param_count > 1) {
        /* The runtime spreads a list over several parameters; a list that is
         * one argument has to arrive inside another. */
        Value *whole = make_list_heap(1);
        list_append_reserved_owned(whole, eigs_slot_adopt(arg));
        arg = whole;
    }
    Value *res = aot_call_eigs_fn(fn, !single && aot_passes_nothing(fn, arg) ? NULL : arg);
    val_decref(arg);
    val_decref(fn);
    if (g_has_error) {
        val_decref(res);
        aot_error_exit();
    }
    return res ? res : make_null();
}

/* Call a callee that is an EXPRESSION rather than a name (#140) — `m.fn of x`,
 * `table[i] of x`. That is how EigenScript's module pattern works: `import x`
 * binds a dict of functions and every use is a dot call, so requiring a
 * statically-known name made every stdlib-using program un-compilable.
 *
 * Identical to aot_call_name from the dispatch onward; only the resolution
 * differs. `fn` arrives OWNED (emit_val's result) and is consumed here. A
 * non-callable raises the VM's own message rather than being coerced. */
static Value *aot_call_value(Value *fn, Value *arg) {
    if (!fn || (fn->type != VAL_BUILTIN && fn->type != VAL_FN)) {
        const char *type = fn ? val_type_name(fn->type) : "null";
        val_decref(arg);
        val_decref(fn);
        rt_error(EK_TYPE, g_trace_current_line, "cannot call %s", type);
    }
    if (fn->type == VAL_FN) return aot_call_fn(fn, arg);
    Value *res = aot_call_vm_builtin(fn, arg);
    aot_single_list_target = NULL;  /* a builtin may have no callback */
    return aot_finish_call(fn, arg, res);
}
/* The same for a callee written as `x.field`, whose name is in the message
 * when there is nothing to call. */
static Value *aot_call_member(const char *name, Value *fn, Value *arg) {
    if (fn && fn->type != VAL_NULL) return aot_call_value(fn, arg);
    val_decref(arg);
    val_decref(fn);
    rt_error(EK_TYPE, g_trace_current_line, "cannot call null (%s)", name);
    return NULL;
}

/* (round 95) CALLEE-BEFORE-ARGUMENT. The VM resolves the callee first: an
 * undefined name dies with the argument NEVER evaluated (measured), and a
 * name rebound by the argument's own call still dispatches to the binding
 * that was live BEFORE it -- `f is one / r is f of (g of 5)` where g does
 * `f is two` gives 6 in the VM and gave 105 here, rc 0 both sides. The
 * resolution used to live INSIDE the call helper, so it happened after the
 * argument by construction rather than by gcc's mood.
 *
 * Split in two: resolve (+ the undefined check, which the VM performs at
 * the load, before the argument) and dispatch (+ the callability check,
 * which the VM performs at the call, after it). The incref between them is
 * load-bearing for the same reason round 93 gave for slice targets -- the
 * slot read is a borrow while the VM holds an owned callee across the
 * argument's evaluation. */
static Value *aot_call_resolve(Env *g, const char *name, AotNameIC *c) {
    return aot_get_named_ic(g, name, c);
}
#ifdef AOT_TEXT_CHECKS
/* The same for the name of a builtin, in a loop, comprehension or handler whose variable a
 * text wouldn't find (G_UNSEEN). Code that isn't known can have given `eval` that name. */
static __attribute__((unused)) Value *aot_call_builtin(Env *g, const char *name, AotNameIC *c) {
    Value *fn = aot_get_named_ic(g, name, c);
    if (fn->type == VAL_BUILTIN && fn->data.builtin == aot_eval)
        aot_stop_eval(aot_error_frames[aot_error_frame_n - 1].name);
    return fn;
}
#endif
/* sort_by calls its key once per element. A closure of this program that takes
 * one parameter is called directly; its forwarder would enter the interpreter
 * for every element. The key is held here because it may replace itself in the
 * list it was passed in. */
extern Value *builtin_sort_by(Value *arg);
static Value *aot_sort_by(Value *arg) {
    Value *key = NULL, *rec = NULL;
    if (arg && arg->type == VAL_LIST && arg->data.list.count == 2 && slot_type(list_slot(arg, 1)) == VAL_FN) {
        key = slot_as_ptr(list_slot(arg, 1));
        rec = aot_fn_record(key);
    }
    if (!rec || aot_rec_info(rec)->nparams != 1)
        return AOT_FOREIGN(AOT_FROM_HERE(AOT_ENTERED(AOT_GATED_VM(builtin_sort_by, arg))));
    Value *outer = aot_key_rec, *pair = make_list_heap(2);
    val_incref(key);
    list_append_reserved_owned(pair, slot_read_owned(list_slot(arg, 0)));
    list_append_reserved_owned(pair, slot_from_heap(&aot_key_fn));
    aot_key_rec = rec;
    Value *res = AOT_FOREIGN(AOT_GATED(builtin_sort_by, pair));
    aot_key_rec = outer;
    list_values_storage(pair)[1] = slot_null();   /* the key above is static */
    val_decref(pair);
    val_decref(key);
    return res;
}
Value *builtin_sandbox_run(Value *arg);
Value *builtin_vm_run_bytecode(Value *arg);
Value *builtin_eval(Value *arg);
Value *builtin_load_file(Value *arg);
Value *builtin_throw(Value *arg);
Value *builtin_must_not_yield(Value *arg);
Value *builtin_numerical_grad(Value *arg);
Value *builtin_numerical_grad_rows(Value *arg);
Value *builtin_numerical_grad_cols(Value *arg);
/* The builtins that run code of the program (AOT_MAY_GO_ON); compile.eigs has
 * their names in RUNS_CODE. */
static inline int aot_runs_code(const Value *fn) {
    if (!fn) return 1;                          /* `dispatch`: aot_call_three */
    if (fn->type != VAL_BUILTIN) return 0;
    static const BuiltinFn runs[] = {
        builtin_dispatch, builtin_sort_by, aot_eval, builtin_load_file,
        builtin_sandbox_run, builtin_vm_run_bytecode, builtin_must_not_yield,
        builtin_numerical_grad, builtin_numerical_grad_rows, builtin_numerical_grad_cols};
    for (size_t i = 0; i < sizeof runs / sizeof *runs; i++)
        if (fn->data.builtin == runs[i]) return 1;
    return 0;
}
/* These are called with the VM's list of calls filled in (AOT_ENTERED), and so
 * is `throw`, which writes the calls into the error that it raises. */
static inline int aot_needs_calls(const Value *fn) {
    return fn->data.builtin == builtin_throw || aot_runs_code(fn);
}
static Value *aot_call_vm_builtin(Value *fn, Value *arg) {
    BuiltinFn run = fn->data.builtin;
    if (run == builtin_sort_by) return aot_sort_by(arg);
    if (run == builtin_dispatch) return aot_dispatch_named(arg);
    if (aot_needs_calls(fn))
        return AOT_FOREIGN(AOT_FROM_HERE(AOT_ENTERED(AOT_GATED_VM(run, arg)))); /* #1637 bool gate */
    return AOT_FOREIGN(AOT_GATED(run, arg));
}

static Value *aot_call_dispatch(Value *fn, Value *arg) {
    return aot_call_value(fn, arg);
}
/* `dispatch of [a, b, c]` where the name can mean something else than the
 * builtin. `fn` is what it means now, NULL is the builtin. Consumes all four. */
static Value *aot_call_three(Value *fn, Value *a, Value *b, Value *c) {
    if (!fn || (fn->type == VAL_BUILTIN && fn->data.builtin == builtin_dispatch)) {
        val_decref(fn);
        return aot_dispatch_v(a, b, c);
    }
    Value *args = make_list(3);
    list_append_owned(args, a);
    list_append_owned(args, b);
    list_append_owned(args, c);
    return aot_call_dispatch(fn, args);
}
/* Does `dispatch` mean the builtin now? */
static inline int aot_means_dispatch(Env *e) {
    Value *fn = env_get_counted(e, "dispatch");
    int is = fn && fn->type == VAL_BUILTIN && fn->data.builtin == builtin_dispatch;
    val_decref(fn);
    return is;
}
/* A buffer slice passed immediately to a reduction is read-only. Its view
 * lives for this synchronous builtin call only. The VM implementation owns
 * the arithmetic flags, result kind, reduction order and error contract. */
extern Value *builtin_tensor_sum(Value *arg);
extern Value *builtin_tensor_norm(Value *arg);
static Value *aot_reduce_slice(Value *fn, Value *target, AotSliceBounds bounds) {
    if (target->type == VAL_BUFFER && fn->type == VAL_BUILTIN &&
        (fn->data.builtin == builtin_tensor_sum || fn->data.builtin == builtin_tensor_norm)) {
        Value view = {.type = VAL_BUFFER};
        view.data.buffer.count = bounds.end - bounds.start;
        view.data.buffer.data = target->data.buffer.data;
        if (bounds.start) view.data.buffer.data += bounds.start;
        Value *out = AOT_FOREIGN(AOT_GATED(fn->data.builtin, &view));
        val_decref(target);
        val_decref(fn);
        if (g_has_error) { val_decref(out); aot_error_exit(); }
        return out;
    }
    Value *arg = aot_copy_slice(target, bounds.start, bounds.end);
    val_decref(target);
    return aot_call_dispatch(fn, aot_single_arg(fn, arg));
}

/* The stores of the generated code, and its reads of names that can be the
 * call's own or the module's. Each place has one name and remembers where the
 * variable is (#510). */
#define aot_get_sh(l, g, name) \
    ({ static AotNameIC __outer; aot_shadow_get(l, g, name, &__outer); })
#define aot_getb_sh(l, g, name) \
    ({ static AotNameIC __outer; aot_shadow_getb(l, g, name, &__outer); })
#define aot_home_sh(l, g, name) \
    ({ static AotNameIC __outer; aot_shadow_home(l, g, name, &__outer); })
#define aot_set(e, name, val) \
    ({ static AotNameIC __store; aot_set_ic(e, name, &__store, val); })
#define aot_observe_val(e, name, val, entry) \
    ({ static AotNameIC __store; aot_observed_val(e, name, &__store, val, entry); })
#define aot_observe_num(e, name, val, entry) \
    ({ static AotNameIC __store; aot_observed_slot(e, name, &__store, slot_from_f64(val), entry); })
#define aot_observe_int(e, name, val, entry) \
    ({ static AotNameIC __store; aot_observed_slot(e, name, &__store, slot_from_int(val), entry); })
#endif /* AOT_RT_H */
