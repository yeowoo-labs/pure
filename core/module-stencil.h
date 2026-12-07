#ifndef PURE_MODULE_STENCIL_H
#define PURE_MODULE_STENCIL_H
/* The emitter's stencils (core/stencils-aarch64.inc, made by tools/stencils.py when Pure is built, kept in the
 * repository): machine code the C compiler made of what an instruction means (core/module-ops.h), with the places found
 * where a register's number or a constant's bits go. The emitter has a stencil's words written with its holes filled;
 * it knows no instruction's encoding. Not a public interface. AArch64.
 *
 * A stencil's operands and its result are roles (0.. its operands in the order its C reads them, then its result): a
 * hole is a field of five bits of a word that holds a role's register (an i64's, x, or a number's, d: which is the
 * stencil's to say, and the emitter's to know of each stencil it asks for). Its constants, in the order its C names them,
 * are each of a class (STENCIL_SHIFT: 1..63; STENCIL_SMALL: 1..4095; STENCIL_SLOT: 0..4095; STENCIL_SET: 0..65535):
 * runs of a word's bits that are the lowest bits of sign * v + add, or, for a shift's amount with no such run, the
 * words' change for each amount. A constant a hole does not take (the compiler treats it apart) is among its exceptions: the
 * stencil for that very constant is in stencil_aparts, or there is none and the constant goes in a register.
 *
 * The words are kept with 0 in every hole, and what fills them is code too: a stencil's filler (stencil_fillers), a
 * function the generator writes of where the stencil's holes are (stencils whose holes are the same share one). No
 * table of holes is read as a stencil is placed. A filler is held to the holes it was written from on every value a
 * one-constant hole takes (make stencils-verify).
 *
 * Its words end where what follows begins (the branch to it is left out; a branch to it from within is kept filled
 * in: how far that is, is the stencil's own length). The other ways out are relocations: a word that branches (B, B.cond or CBZ, TBZ) to the loop's or the branch's other way (STENCIL_HEAD), to where the work ran
 * out (STENCIL_FAIL: the registers as they were), or to a fault's exit (STENCIL_LOSE + 16 * site + kind: site which of
 * the stencil's operations, 0 and 1 its operands', 2 its own; kind the PureFault; nothing kept).
 *
 * alias[j]: the stencil to use when the result is to be in operand j's register: STENCIL_ITSELF (this one may), another
 * body, or STENCIL_NONE (the result goes to a register of its own and is moved). */
#include <stdint.h>

typedef struct { uint16_t first; uint8_t count; } StencilShift; /* an amount's rows of stencil_deltas (count 255: not this amount) */
typedef struct { uint8_t word; uint32_t flip; } StencilDelta;
typedef struct { uint8_t word, type, target; } StencilReloc;
typedef struct { uint8_t cls, table; uint16_t first, count, first_except, excepts; } StencilConst; /* (first, count: its amounts' rows, where table) */
typedef struct {
    uint32_t at;
    uint8_t words;
    uint16_t filler;
    uint16_t first_reloc;
    uint8_t relocs;
    uint16_t first_const;
    uint8_t consts, operands;
    uint8_t plain; /* its first constant's class where the hole takes every value of the class (0: ask stencil_takes) */
    uint16_t alias[4];
} Stencil;
typedef void (*StencilFiller)(uint32_t *out, const Stencil *s, const uint8_t *registers, const int64_t *constants);
typedef struct { uint16_t stencil, value, apart; } StencilApart;

enum { STENCIL_SHIFT = 1, STENCIL_SMALL, STENCIL_SLOT, STENCIL_SET };
enum { STENCIL_B26, STENCIL_B19, STENCIL_B14, STENCIL_CALL };              /* a relocation's type: the branch's field */
enum { STENCIL_HEAD = 1, STENCIL_FAIL, STENCIL_CALLEE, STENCIL_LOSE = 16 }; /* and what it goes to */
enum { STENCIL_ITSELF = 0xFFFE, STENCIL_NONE = 0xFFFF };
/* An exit that is no fault (in the place of a fault's kind): what the stencil leaves to the executor's step; and the
 * exit of a check the test builds alone place (the process stops there). */
enum { STENCIL_OTHER = 15, STENCIL_STOP = 14 };
/* An operand of a stencil of operations, as stencil_trees is read: a register, a constant of a class, a constant
 * written in (0xFFFFFFFF, 0xFFFF, 0xFF, -1), or (STENCIL_LEAVES + n) the n-th stencil of one operation. The operations,
 * in the table's order: + - * & | ^ << >> on i64s, as I64_ADD, I64_SUB, I64_MUL and I64_BITS mean them. */
enum { STENCIL_REGISTER, STENCIL_C_SHIFT, STENCIL_C_SMALL, STENCIL_C_SLOT, STENCIL_C_SET, STENCIL_N_32, STENCIL_N_16, STENCIL_N_8,
       STENCIL_N_ONES };
enum { STENCIL_ADD, STENCIL_SUB, STENCIL_MUL, STENCIL_AND, STENCIL_OR, STENCIL_XOR, STENCIL_LEFT, STENCIL_RIGHT, STENCIL_OPS };

#include "stencils-aarch64.inc"

/* The stencil of op on two operands (each a leaf or a stencil of one operation), or STENCIL_NONE. */
static inline unsigned stencil_of(unsigned op, unsigned left, unsigned right) {
    unsigned made = stencil_trees[(op * STENCIL_OPERANDS + left) * STENCIL_OPERANDS + right];
    return made ? made - 1 : STENCIL_NONE;
}

/* Whether a stencil's constant hole takes value. */
static inline int stencil_takes(const Stencil *s, unsigned hole, int64_t value) {
    static const uint16_t least[] = {0, 1, 1, 0, 0}, span[] = {0, 62, 4094, 4095, 65535}; /* (a class's values: least .. least + span) */
    if (!hole && s->plain) return (uint64_t)value - least[s->plain] <= span[s->plain];
    const StencilConst *c = &stencil_consts[s->first_const + hole];
    if ((uint64_t)value - least[c->cls] > span[c->cls]) return 0;
    for (unsigned k = 0; k < c->excepts; ++k) /* (a table's amounts that have no words are among them: the generator holds it) */
        if (stencil_excepts[c->first_except + k] == value) return 0;
    return 1;
}

/* A stencil's words at out, its registers and constants filled in (each constant one its hole takes). How many words. */
static inline unsigned stencil_put(uint32_t *out, unsigned stencil, const uint8_t *registers, const int64_t *constants) {
    const Stencil *s = &stencils[stencil];
    stencil_fillers[s->filler](out, s, registers, constants);
    return s->words;
}
#endif
