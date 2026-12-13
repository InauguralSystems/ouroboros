/* Direct ownership/representation companion to t337--t341.
 * Compile with SLOT_INDEX_BASELINE and the old aot_rt.h for the A/B control;
 * both arms call the original consuming helpers on their fallback paths.
 * Run both with ASan. No shutdown leak allowance is assumed by this file.
 */
#include "aot_rt.h"
#include <assert.h>

#ifdef SLOT_INDEX_BASELINE
static void index_i(EigsSlot *dst, EigsSlot target, double index) {
    aot_lv_set(dst, aot_index_get_i(slot_to_value(target), index));
}
static void index_s(EigsSlot *dst, EigsSlot target, EigsSlot index) {
    Value *t = slot_to_value(target);
    Value *i = slot_to_value(index);
    aot_lv_set(dst, aot_index_get(t, i));
}
static void index_v(EigsSlot *dst, EigsSlot target, Value *index) {
    aot_lv_set(dst, aot_index_get(slot_to_value(target), index));
}
#else
#define index_i aot_lv_index_i
#define index_s aot_lv_index_s
#define index_v aot_lv_index_v
#endif

static EigsSlot one_item(Value *owned) {
    Value *list = make_list(1);
    list_append_owned(list, owned);
    return slot_from_value(list);
}

static void check_aliases(void) {
    for (int k = 0; k < 300; ++k) {
        EigsSlot child = one_item(make_str("retained"));
        /* Transfer child into a new parent: parent is its only owner. */
        EigsSlot parent = one_item(slot_as_ptr(child));
        index_i(&parent, parent, 0);
        Value *result = slot_as_ptr(parent);
        assert(result->type == VAL_LIST && result->data.list.count == 1);
        assert(strcmp(list_get_ref(result, 0)->data.str, "retained") == 0);

        EigsSlot index = slot_from_heap(make_float(0));
        /* Destination aliases a heap-number index, then contains a pointer. */
        index_s(&index, parent, index);
        assert(slot_is_ptr(index));
        assert(strcmp(slot_as_ptr(index)->data.str, "retained") == 0);
        slot_decref(parent);
        assert(strcmp(slot_as_ptr(index)->data.str, "retained") == 0);
        slot_decref(index);

        EigsSlot numbers = one_item(make_float(k));
        EigsSlot replaced = one_item(make_str("old destination"));
        index_v(&replaced, numbers, make_float(0));
        assert(slot_is_f64(replaced) && aot_slot_num_proven(replaced) == k);
        index_i(&numbers, numbers, 0);
        assert(slot_is_f64(numbers) && aot_slot_num_proven(numbers) == k);
        slot_decref(replaced);
        slot_decref(numbers);
    }
}

static void check_int_operators(void) {
    Value *result = aot_add(make_int(INT64_C(9007199254740993)), make_int(2));
    int64_t exact;
    assert(slot_int_value(eigs_container_slot(result), &exact) && exact == INT64_C(9007199254740995));
    val_decref(result);
    result = aot_idiv(make_int(-7), make_int(3));
    assert(slot_int_value(eigs_container_slot(result), &exact) && exact == -3);
    val_decref(result);
    result = aot_bshr(make_int(-1), make_int(63));
    assert(slot_int_value(eigs_container_slot(result), &exact) && exact == 1);
    val_decref(result);

    jmp_buf handler;
    VM *vm_before = eigs_current->vm;
    aot_try_push(&handler);
    if (setjmp(handler) == 0) {
        /* A compiled callback may raise across the builtin's VM frame. */
        AotErrorSilence caller;
        aot_error_silence_begin(&caller);
        aot_add(make_int(INT64_MAX), make_int(1));
        aot_error_silence_end(&caller);
        assert(!"expected signed integer overflow to raise");
    }
    aot_try_pop();
    assert(eigs_current->vm == vm_before);
    assert(g_error_kind == EK_VALUE && strstr(g_error_raw, "integer overflow"));
    g_has_error = g_error_print_pending = 0;
}

static void check_number_boundaries(void) {
    EigsSlot result = slot_null();
    EigsSlot numbers = one_item(make_float(INFINITY));
    g_math_flags = 0;
    index_i(&result, numbers, 0);
    assert(slot_is_f64(result) && aot_slot_num_proven(result) == INFINITY);
    assert(g_math_flags == 0);
    slot_decref(numbers);

    /* A large integer needs a real box. Replacing its sole owning container
     * must retain the element without changing its exact value or kind. */
    const int64_t cases[] = {SLOT_SMI_MIN, 0, SLOT_SMI_MAX, INT64_MIN, INT64_MAX};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        EigsSlot list = one_item(make_int(cases[i]));
        index_s(&list, list, slot_from_int(0));
        int64_t got;
        assert(slot_int_value(list, &got) && got == cases[i]);
        slot_decref(list);
    }

    /* Plain cells preserve IEEE values without raising or setting flags.
     * Converting a cell to a finite-only representation still traps. */
    Value *buffer = aot_make_buffer(1, 0, 0, NULL);
    const double cells[] = {INFINITY, NAN};
    for (size_t i = 0; i < sizeof(cells) / sizeof(cells[0]); ++i) {
        jmp_buf handler;
        g_math_flags = 0;
        aot_buffer_store(buffer, 0, cells[i]);
        double got = aot_buffer_read_num(buffer, 0);
        assert(isnan(cells[i]) ? isnan(got) : got == cells[i]);
        assert(!g_has_error && !g_math_flags);
        aot_try_push(&handler);
        if (setjmp(handler) == 0) {
            AotErrorSilence caller;
            aot_error_silence_begin(&caller);
            (void)buffer_conversion_f64(buffer, 0);
            aot_error_silence_end(&caller);
            if (g_has_error) aot_error_exit();
            assert(!"expected a nonfinite conversion to raise");
        }
        aot_try_pop();
        assert(g_error_kind == EK_VALUE);
        assert(strstr(g_error_raw, "finite number"));
        g_has_error = g_error_print_pending = 0;
    }
    val_decref(buffer);
    slot_decref(result);
}

static int scalar_index_eq(EigsSlot table, EigsSlot index, EigsSlot rhs) {
#ifdef SLOT_INDEX_BASELINE
    Value *left = aot_index_get(slot_to_value(table), slot_to_value(index));
    Value *right = slot_to_value(rhs);
    return aot_truthy(aot_eq(left, right));
#else
    AotScalarRead left = aot_scalar_index(table, aot_scalar_slot(index));
    AotScalarRead right = aot_scalar_slot(rhs);
    return aot_scalar_equal(left, right, "==");
#endif
}
static int scalar_index_eq_num(EigsSlot table, EigsSlot index, double rhs) {
#ifdef SLOT_INDEX_BASELINE
    return aot_eq_n_t(aot_index_get(slot_to_value(table), slot_to_value(index)), rhs);
#else
    AotScalarRead left = aot_scalar_index(table, aot_scalar_slot(index));
    return aot_scalar_equal(left, aot_scalar_number(rhs), "==");
#endif
}
static void scalar_sum_store(EigsSlot *dst, EigsSlot table, EigsSlot left, EigsSlot right) {
#ifdef SLOT_INDEX_BASELINE
    Value *l = slot_to_value(left);
    Value *r = slot_to_value(right);
    aot_lv_index_v(dst, table, aot_add(l, r));
#else
    aot_lv_index_add_slots(dst, table, left, right);
#endif
}
static int scalar_sum_eq_num(EigsSlot left, EigsSlot right, double expected) {
#ifdef SLOT_INDEX_BASELINE
    Value *l = slot_to_value(left);
    Value *r = slot_to_value(right);
    return aot_eq_n_t(aot_add(l, r), expected);
#else
    return aot_scalar_equal(aot_scalar_add_slots(left, right), aot_scalar_number(expected), "==");
#endif
}
static void check_scalar_consumers(void) {
    g_math_flags = 0;
    assert(scalar_sum_eq_num(slot_from_f64(1e308), slot_from_f64(1e308), INFINITY));
    assert(g_math_flags == EIGS_MATH_OVERFLOW);
    g_math_flags = 0;
    assert(scalar_sum_eq_num(slot_from_f64(-1e308), slot_from_f64(-1e308), -INFINITY));
    assert(g_math_flags == EIGS_MATH_OVERFLOW);

    EigsSlot numbers = one_item(make_float(INFINITY));
    g_math_flags = 0;
    assert(scalar_index_eq_num(numbers, slot_from_int(0), INFINITY));
    assert(g_math_flags == 0);
    slot_decref(numbers);

    numbers = one_item(make_int(INT64_C(9007199254740993)));
    assert(!scalar_index_eq_num(numbers, slot_from_int(-1), 9007199254740992.0));
    slot_decref(numbers);

    double cell = 2.5;
    EigsSlot values = slot_from_value(aot_make_buffer(1, 0, 0, &cell));
    assert(scalar_index_eq_num(values, slot_from_int(0), cell));
    slot_decref(values);

    for (int k = 0; k < 300; ++k) {
        EigsSlot child = one_item(make_str("scalar retained"));
        EigsSlot parent = one_item(slot_as_ptr(child));
        EigsSlot right = one_item(make_str("scalar retained"));
        assert(scalar_index_eq(parent, slot_from_f64(0), right));
        slot_decref(right);
        scalar_sum_store(&parent, parent, slot_from_f64(0), slot_from_f64(0));
        assert(strcmp(list_get_ref(slot_as_ptr(parent), 0)->data.str, "scalar retained") == 0);
        slot_decref(parent);
    }
}

int main(void) {
    Env *env = aot_boot();
    check_aliases();
    check_number_boundaries();
    check_int_operators();
    check_scalar_consumers();
    puts("slot index: 300 alias cycles; heap/buffer boundaries OK; scalar consumers OK");
    /* LSan's nonzero exit can bypass the normal stdio flush. */
    fflush(stdout);
    aot_shutdown(env);
    return 0;
}
