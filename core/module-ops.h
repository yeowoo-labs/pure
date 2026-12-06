#ifndef PURE_MODULE_OPS_H
#define PURE_MODULE_OPS_H
/* What a scalar instruction means: the value it makes of its operands, or the fault it ends in. One function an
 * instruction (a family's takes which of its instructions: where that is a constant, the instruction's alone is left),
 * taking values, not the stack's slots, so that whatever comes to run an instruction calls the one meaning: the
 * executor's step does (module.c), and a list's cell made another kind (pure_cell_as). PURE_FAULT_NONE: *out is the
 * value. What else runs a module's code today has copies of its own, which go when it does: the lanes and the batches
 * (number_op in module-run.h, held to these answers by core/test-module.c; their loops over lanes) and the tier's
 * machine code. Not a public interface. */
#include "module.h"
#include <math.h>
#include <stdint.h>

/* IEEE 754-2019 minimum and maximum on finite values: -0 orders below +0. */
static inline double minimum(double a, double b) { return a < b || (a == b && signbit(a)) ? a : b; }
static inline double maximum(double a, double b) { return a > b || (a == b && !signbit(a)) ? a : b; }

/* Whether two values that order as order (below zero: the first below) are related as a relation says (PureRelation). */
static inline bool related(uint32_t relation, int order) {
    return relation == PURE_LESS ? order < 0 : relation == PURE_LESS_EQUAL ? order <= 0 : relation == PURE_GREATER ? order > 0 :
           relation == PURE_GREATER_EQUAL ? order >= 0 : relation == PURE_EQUAL ? order == 0 : order != 0;
}

/* x / 2^n rounded down, whatever the sign (027's RIGHT). */
static inline int64_t floor_shift(int64_t x, unsigned n) { return x >= 0 ? x >> n : ~(~x >> n); }

/* MOD's and FLOORDIV's values of two numbers, the second not 0 (module.c: out of line, an fmod where the two are not
 * whole). a % b has the divisor's sign, as floor division leaves it (a zero too); a // b is its quotient exactly, as
 * Python's (027's stage 5). */
double pure_number_modulo(double a, double b);
double pure_number_floor_quotient(double a, double b);

/* Whole a and b, each below 2^53 in size (so every step is exact in an i64): a // b and a % b as floor division and MOD
 * give them in binary64, bit for bit, zeros signed alike (030: wholes are divided as integers, no fmod; whole is checked
 * here, as a proof (N1) would only spare these few compares). The two functions above take such a pair this way, and so
 * does the emitted code where the instruction stands (the emitter's stencils: any other pair is the step's there). b is
 * not 0. */
static inline bool whole_pair(double a, double b) {
    return fabs(a) < 0x1p53 && fabs(b) < 0x1p53 && a == (double)(int64_t)a && b == (double)(int64_t)b;
}
static inline double whole_divide(double a, double b) {
    int64_t x = (int64_t)a, y = (int64_t)b, q = x / y, r = x % y;
    if (r && (r < 0) != (y < 0)) --q; /* (a remainder has its dividend's sign) */
    return q ? (double)q : copysign(0.0, a / b);
}
static inline double whole_mod(double a, double b) {
    int64_t x = (int64_t)a, y = (int64_t)b, r = x % y;
    if (r && (r < 0) != (y < 0)) r += y;
    return r ? (double)r : copysign(0.0, b);
}

/* a // b and a % b where b is a power of two from 1 to 2^971 and inverse is 1 / b, which is exact: what the two functions
 * above give of any a, bit for bit, with no division and no test of a (the emitter's stencils, where the divisor is a
 * constant). a * inverse is a / b exactly but where it is too small for a number's bits (a's size under b * 2^-1022),
 * and its floor is then right too (0 of a positive a, -1 of a negative one) but where a negative a's quotient rounded
 * to -0: that one is -1. The remainder is a less b times that floor, which rounds once, as the runtime's sum of fmod's
 * remainder and b does of the same value; a multiple of b, and either zero, leaves +0. The product is exact and within
 * a number's range: the floor times b is the multiple of b at or under a, and the most negative number is a multiple
 * of 2^971 (past that power the multiple under it is -2^1024, which no number is). */
static inline double power_divide(double a, double inverse) {
    double quotient = floor(a * inverse);
    return a < 0 ? fmin(quotient, -1.0) : quotient; /* (of a negative a it is -1 or less, or the -0 that is -1) */
}
static inline double power_mod(double a, double inverse, double b) { return a - power_divide(a, inverse) * b; }

/* ---- Numbers ---------------------------------------------------------- */

/* a op b of two numbers (ADD, SUB, MUL, DIV, MOD, FLOORDIV, MIN, MAX; the relations and AND, OR give 0 or 1, their
 * operands 0 or not): DIVIDE by 0, NON_FINITE where the value is past a number's range. */
static inline __attribute__((always_inline)) PureFault pure_op_number(uint8_t op, double a, double b, double *out) {
    double value;
    switch (op) {
    case PURE_OP_ADD: value = a + b; break;
    case PURE_OP_SUB: value = a - b; break;
    case PURE_OP_MUL: value = a * b; break;
    case PURE_OP_DIV:
        if (b == 0) return PURE_FAULT_DIVIDE;
        value = a / b;
        break;
    case PURE_OP_LT: value = a < b; break;
    case PURE_OP_LE: value = a <= b; break;
    case PURE_OP_GT: value = a > b; break;
    case PURE_OP_GE: value = a >= b; break;
    case PURE_OP_EQ: value = a == b; break;
    case PURE_OP_NE: value = a != b; break;
    case PURE_OP_AND: value = a != 0 && b != 0; break;
    case PURE_OP_OR: value = a != 0 || b != 0; break;
    case PURE_OP_MIN: value = minimum(a, b); break;
    case PURE_OP_MOD:
        if (b == 0) return PURE_FAULT_DIVIDE;
        value = pure_number_modulo(a, b);
        break;
    case PURE_OP_FLOORDIV:
        if (b == 0) return PURE_FAULT_DIVIDE;
        value = pure_number_floor_quotient(a, b);
        break;
    default: value = maximum(a, b); break;
    }
    if (!isfinite(value)) return PURE_FAULT_NON_FINITE;
    *out = value;
    return PURE_FAULT_NONE;
}

/* NEG, NOT (of a bool: 0 or 1) and FLOOR: no fault. */
static inline double pure_op_neg(double a) { return -a; }
static inline double pure_op_not(double a) { return a == 0; }
static inline double pure_op_floor(double a) { return floor(a); }

/* CLAMP: *x held within low and high; CLAMP where low is above high. */
static inline __attribute__((always_inline)) PureFault pure_op_clamp(double low, double high, double *x) {
    if (low > high) return PURE_FAULT_CLAMP;
    *x = maximum(low, minimum(*x, high));
    return PURE_FAULT_NONE;
}

/* A position given as a number: LIMIT unless whole (INDEX_AT, and the counts an anchor moves by); NOT_FOUND unless
 * within the count items it is a position of (INDEX_AT). */
static inline PureFault pure_op_whole(double position) { return position != floor(position) ? PURE_FAULT_LIMIT : PURE_FAULT_NONE; }
static inline PureFault pure_op_within(double position, double count) {
    return position < 0 || position >= count ? PURE_FAULT_NOT_FOUND : PURE_FAULT_NONE;
}

/* ---- i64s: exact, failing as OVERFLOW past their range ------------------ */

/* a op b of two i64s: I64_ADD, I64_SUB, I64_MUL (OVERFLOW past the range). */
static inline __attribute__((always_inline)) PureFault pure_op_i64(uint8_t op, int64_t a, int64_t b, int64_t *out) {
    bool over = op == PURE_OP_I64_ADD ? __builtin_add_overflow(a, b, out) :
                op == PURE_OP_I64_SUB ? __builtin_sub_overflow(a, b, out) : __builtin_mul_overflow(a, b, out);
    return over ? PURE_FAULT_OVERFLOW : PURE_FAULT_NONE;
}

/* I64_DIV and I64_MOD, floored: the remainder takes the divisor's sign. DIVIDE by 0; OVERFLOW of the least i64 over -1
 * (any remainder by -1 is 0). */
static inline __attribute__((always_inline)) PureFault pure_op_i64_divide(uint8_t op, int64_t a, int64_t b, int64_t *out) {
    if (b == 0) return PURE_FAULT_DIVIDE;
    if (b == -1) {
        if (op == PURE_OP_I64_DIV && a == INT64_MIN) return PURE_FAULT_OVERFLOW;
        *out = op == PURE_OP_I64_DIV ? -a : 0;
        return PURE_FAULT_NONE;
    }
    int64_t q = a / b, r = a % b;
    if (r != 0 && (r < 0) != (b < 0)) { --q; r += b; }
    *out = op == PURE_OP_I64_DIV ? q : r;
    return PURE_FAULT_NONE;
}

/* I64_MIN, I64_MAX. */
static inline int64_t pure_op_i64_least(uint8_t op, int64_t a, int64_t b) { return (op == PURE_OP_I64_MIN ? b < a : b > a) ? b : a; }

/* I64_NEG: OVERFLOW of the least i64. */
static inline __attribute__((always_inline)) PureFault pure_op_i64_neg(int64_t a, int64_t *out) {
    if (a == INT64_MIN) return PURE_FAULT_OVERFLOW;
    *out = -a;
    return PURE_FAULT_NONE;
}

/* I64_COMPARE: whether a and b are related as relation says. */
static inline bool pure_op_i64_compare(uint32_t relation, int64_t a, int64_t b) { return related(relation, (a > b) - (a < b)); }
/* The same written as the comparison itself, for where the relation is known as the code is compiled (the emitter's
 * stencils, tools/stencils.py): of the order's three ways the compiler makes six instructions where the comparison
 * is two. The executor's step, whose relation is its instruction's argument, calls the one above (this one in its
 * place moved the executor's other instructions' code). core/test-module.c holds the two to the same answers. */
static inline bool pure_op_i64_related(uint32_t relation, int64_t a, int64_t b) {
    return relation == PURE_LESS ? a < b : relation == PURE_LESS_EQUAL ? a <= b : relation == PURE_GREATER ? a > b :
           relation == PURE_GREATER_EQUAL ? a >= b : relation == PURE_EQUAL ? a == b : a != b;
}

/* I64_BITS: on integers in two's complement without end (027): AND, OR, XOR; a shift by b (LIMIT unless 0 to 63), right
 * rounding down, left failing as OVERFLOW where bits leave. */
static inline __attribute__((always_inline)) PureFault pure_op_i64_bits(uint32_t how, int64_t a, int64_t b, int64_t *out) {
    int64_t r;
    if (how == PURE_BITS_AND) r = a & b;
    else if (how == PURE_BITS_OR) r = a | b;
    else if (how == PURE_BITS_XOR) r = a ^ b;
    else {
        if (b < 0 || b > 63) return PURE_FAULT_LIMIT;
        if (how == PURE_BITS_RIGHT) r = floor_shift(a, (unsigned)b);
        else if (floor_shift(r = (int64_t)((uint64_t)a << b), (unsigned)b) != a) return PURE_FAULT_OVERFLOW;
    }
    *out = r;
    return PURE_FAULT_NONE;
}

/* I64_FROM: a whole number in an i64's range (-2^63 is, 2^63 is not), else LIMIT. NUM_FROM: an i64 within 2^53 (every
 * such is a number exactly), else LIMIT. */
static inline __attribute__((always_inline)) PureFault pure_op_i64_from(double v, int64_t *out) {
    if (!(v >= -9223372036854775808.0 && v < 9223372036854775808.0) || v != floor(v)) return PURE_FAULT_LIMIT;
    *out = (int64_t)v;
    return PURE_FAULT_NONE;
}
static inline __attribute__((always_inline)) PureFault pure_op_num_from(int64_t v, double *out) {
    if (v > INT64_C(9007199254740992) || v < -INT64_C(9007199254740992)) return PURE_FAULT_LIMIT;
    *out = (double)v;
    return PURE_FAULT_NONE;
}

/* A LOOP's rounds: one for each whole value from low up to before high. An i64's bounds are any two; a number's are
 * whole and within 2^53 in size (PURE_LOOP_WHOLE), else the LOOP's fault is PURE_FAULT_LIMIT. (Macros, not functions:
 * the executor's loop entry is compiled from these tokens as it was from its own, and as functions gcc 14 gave it
 * other code.) */
#define PURE_LOOP_COUNT(low, high) ((high) > (low) ? (uint64_t)(high) - (uint64_t)(low) : 0)
#define PURE_LOOP_WHOLE(low, high) (fabs(low) <= 0x1p53 && fabs(high) <= 0x1p53 && (low) == floor(low) && (high) == floor(high))
#define PURE_LOOP_COUNT_NUM(low, high) ((high) > (low) ? (uint64_t)((high) - (low)) : 0)
#endif
