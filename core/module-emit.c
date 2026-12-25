#include "module-run.h"
#include <stdlib.h>
#include <string.h>

/* ---- Emitted code: a module's blocks as machine code made in one walk of its verified code when it loads. An
 * instruction's code is a stencil (core/module-stencil.h: what the C compiler made of the instruction's meaning, its
 * registers and constants filled in), or, where there is none for it, a call of the executor's step (module.c: the
 * step of the instruction's kind, which is step with no choosing among the kinds left in it): what a block answers,
 * where it fails and what it counts are the executor's either way.
 *
 * Made only where PURE_EMIT=1 is in the environment as the module loads (then the tier of module-jit.c makes nothing):
 * AArch64 Linux; elsewhere none, and the executor runs the module.
 *
 * What has code: each handler's block, each view's (a table's filter and columns among them, where run takes them a row
 * at a time), each fold's block, and each function's. A block's code is a PureCompiled: run finds it by the block
 * (pure_jit_code) and runs it on a frame of its own (run_compiled), and it gives back how it went, the frame as the
 * executor's loop would leave it. A part of a block that run takes on its own (a range's bound, a group's key) has none:
 * the executor runs it.
 *
 * The operand stack. As the emitter walks a block it keeps, for each value the verifier's stack holds there, where the
 * value is: in its slot of the frame's stack (as the executor keeps it), a constant not yet anywhere, or a register
 * (an i64's in an x register; a number's or a bool's, which is a number, in a d register). A stencil takes its operands
 * from registers and leaves its result in one; nothing is written to a slot until something needs it there. That is
 * a step (it reads the frame's stack, and frame->sp), a place two ways meet (a branch's target: there every value is
 * in its slot), a loop's edge and a call. An index is a number's 8 bytes in a d register with its list known beside it,
 * and a list (the 8 bytes that name it) is in an x register. A value of any other kind (a text, bytes, a cursor) stays
 * in its slot: a copy of it (PICK, SLIDE) is the slot whole copied to another, and what else takes it is a step.
 *
 * The flow is the emitter's:
 *
 *   JZ               the top compared with 0 as the executor compares it; JMP a branch
 *   LOOP, EACH       pure_run_loop, pure_run_each: its block next, or past it; where its block ends, pure_run_iterate:
 *                    the block again, or on. A branch to a loop's end goes to that iteration; so does a block whose
 *                    last instruction is a loop's too (the inner one's first)
 *   BREAK            pure_run_break, then past the loop's block
 *   CALL             pure_emit_call opens the function's frame as the executor does (in the app's blocks: the machine's
 *                    stack is not used, so how deep calls go is bounded by the memory they count, as there), then a
 *                    branch to the function's code
 *   RETURN           pure_emit_return closes the frame and gives where the caller goes on: the code after its CALL
 *   FOLD             a step (its block's code is run by the run inside the step); a FIND joined to the ITEM_GET after
 *                    it is one step for the two
 *
 * A fault in a stencil's code leaves by a branch to an exit, one for each instruction and kind of fault, which gives
 * the two to the way out, where they are written into the frame as the executor's step writes them. On any way out the
 * frames still open are closed (pure_emit_unwind), and how it went is given back. What it does not know it does not
 * make: a branch that does not stay in its loop's block or goes back, a BREAK in no loop, a RETURN in no function, an
 * instruction that would have code twice, a stack that is not as high there as the verifier noted (the verifier
 * refuses these; were one to come, the module has no code and the executor runs it). */

#if defined(__aarch64__) && defined(__linux__)
#include "module-stencil.h"
#include <stddef.h>
#include <sys/mman.h>

/* The registers the code keeps through a block (a call keeps them): the frame, how the run went (across the closing of
 * its calls), and what it reads often of the frame: its stack's slots, the event's locals, the states' values, the
 * app's lists (each a pointer there, read where it is used: a call changes whose a list is), the app and the work an
 * event of it may count. x15 is
 * the emitter's own for a moment (a constant on its way to a slot); x16, x17 and d16 to d31 are a stencil's. Values:
 * x0 to x14 but x8, d0 to d7 (a call keeps none of them: before one, every value is in its slot).
 * Two more that a call keeps, in a module with a loop. X_ROUNDS: the rounds left of the innermost loop whose rounds
 * the code counts in a register (what it held, a loop's around or the caller's, lies in that loop's place meanwhile).
 * X_LEFT: the work the event may still count, through the block of a loop in which nothing counts work in the
 * runtime (Emit's live: from that loop's opening, where it is the budget less the app's count, to its close, where the
 * app's count is written from it; a round's count there, or a written-in call's, is three instructions on it and no
 * memory). Everywhere else the app's count is the count, as the executor has it.
 * The machine's frame, the same for every block's code (a function's code runs in the frame of the block that called):
 * [sp] x29 x30, [sp, 16] x19 to x28, [sp, 96] the innermost call's frame (the executor's Call, NULL: none). */
enum { X_FRAME = 19, X_HOW = 20, X_STACK = 21, X_LOCALS = 22, X_VALUES = 23, X_LISTS = 24, X_APP = 25, X_BUDGET = 26, X_LEFT = 27, X_ROUNDS = 28, X_TEMP = 15 };
#ifdef PURE_STACK_TEST
enum { CHECKING = 1 };
#else
enum { CHECKING = 0 };
#endif
enum { FRAME_BYTES = 112, TOP_AT = 96 };
static const uint16_t X_POOL = 0x7EFF, D_POOL = 0x00FF; /* x0-x7, x9-x14; d0-d7 */
/* How many of them a loop's block may keep locals in: the values have the rest, and an instruction holds at most four of
 * a kind at once (the three registers a stencil of operations reads at most, and its result's). */
enum { KEPT_X = 10, KEPT_D = 4, HELD = 2 }; /* (HELD: the typed buffers a block holds at most, each in one of KEPT_X) */

enum { V_LOOP, V_EACH, V_ITERATE, V_BREAK, V_OPEN, V_CALL, V_RETURN, V_UNWIND, V_NOTED, VENEERS };

typedef struct { uint32_t at, label; uint8_t kind; } Fix; /* a branch at a word, to a label: STENCIL_B26, B19 or B14 */
typedef struct { uint32_t pc, to, block, loop, limit; } Jump; /* a branch seen: where it is and goes, the block and loop it is in, where that ends */
/* A loop open in the walk: its block's end, its labels; its LOOP's place, what a round counts, and whether its rounds
 * are the code's own (a count's, of a kind the stencils take: an i64's or a number's). Of those the rounds left are
 * X_ROUNDS' (nothing in its block stores its local but its rounds: the loader refuses a module where one does, so a
 * round's value is the one before and 1): whether what X_ROUNDS held lies in its place meanwhile (saved); and whether the work left is
 * X_LEFT's from its opening to its close (region). calls: Emit's as it opened. */
typedef struct { uint32_t end, serial, body, iterate, after, pc, amount, kept, calls; bool own, integer, saved, region; } Open; /* (kept: its Kept + 1, or 0) */
typedef struct { uint32_t pc, label; uint16_t spent; uint8_t kind; bool live; } Exit; /* a fault's way out: the instruction, the fault (spent: what is counted as held on the way; live: Emit's there) */
typedef struct { int64_t bits; uint32_t at; } Constant; /* a number's constant: its 8 bytes, the word that reads them */
/* A value of the stack: in its slot, a constant (its bits), a register, or an operation on i64s not yet made (IN_OP:
 * op, a stencil of one operation that has no fault; its operands' registers reg and other, and of them those that are
 * this value's own, own's bits 0 and 1: the others are kept locals'; its constant, bits), or the bytes held by a name as
 * BYTES_LOAD gives them, not yet made anywhere (IN_HELD: reg, which name's). kind: what the verifier noted it is
 * (STACK_; 0: not known here, as past a place two ways meet). */
typedef struct {
    uint8_t where, reg, kind, local;
    union {
        uint16_t owner; /* (an index's list) */
        struct { uint8_t other, own; };
    };
    uint8_t op, whole; /* (whole: a number that lies in an i64's register as its integer; see whole_in) */
    int64_t bits;
} Value;
enum { IN_SLOT, IN_CONST, IN_X, IN_D, IN_OP, IN_HELD };
/* The locals a loop's block keeps in registers while it runs (its LOOP's local among them): which, which of them in a
 * d register (a number's, a bool's, an index's), which the block writes (those are written to memory where the block is
 * left: memory is where a local is read outside it), and each one's register. A value of the stack may be such a
 * local's as it is read there (Value.local: not 0): the register is the local's, not the value's, and which local it
 * is the register says (a body written in has locals of its own numbers, in registers no other local is in). */
typedef struct { /* (whole: the numbers kept as integers, in i64s' registers) */
    uint64_t all, d, set, whole, fresh; /* (fresh: those of whole that the block stores before it reads them: keep_locals) */
    uint8_t reg[PURE_MODULE_LOCALS];
    /* And the typed buffers it holds (keep_locals), of a block whose own code makes no list shorter or another's (an
     * item put where its column has room leaves the cells where they lie and the count larger): each one's list and
     * the register its cells' address is in (0: the list is not held as a buffer), read where the locals are read,
     * which is where the block is come to and after every step: a step may move a list's cells. Bit 63 of the address
     * says the list has `needs` items at least, the most a position the verifier bounded is in the block and one more:
     * no part of where the address points (the hardware leaves an address's top byte out, as Linux sets up every
     * process: Documentation/arch/arm64/tagged-pointers.rst), so an item is read by it as it is, and an INDEX_AT of
     * such a position goes over its check where the bit is set.
     * An index that is an integer in its register still was made by an INDEX_AT of the block, and no list is shorter
     * since: a step the code leaves the block for puts every value in its slot, a place two ways meet takes an index
     * as a number, and the steps left to be written in such a block (an item's read or write, one put, a remainder)
     * make no list shorter. So the list's item at it is read and written where the cells lie, with no question but
     * whether cells are held. */
    uint16_t list[HELD], needs[HELD];
    uint8_t cells[HELD], lists;
    /* And the bytes one name holds (BYTES_LOAD's value; bytes: the name + 1, or 0), where a byte of them is read in
     * the block: where they lie and how many they are, each in a register, read where the lists are. Between two
     * readings the code runs nothing that changes either: what a name holds is stored by a step (BYTES_STORE), is
     * another's in a function's own code and the same again where its call comes back, and the message's, the
     * arguments' and the constants' bytes lie where they lay; so a byte is read by the two as it would be by the
     * app's own (the position held to the count: no fact says it is under it). */
    uint8_t bytes, where, size;
    uint32_t read; /* the label + 1 of its reading written once (read_again; 0: none asked for) */
} Kept;
/* What is known of a function for writing a call of it in where the call is (fits: 1 it may be; 2 it may not; 0 not
 * looked at yet). x, d: its locals, by the register each is in. once: those whose one store is among the function's
 * first instructions, which store its arguments: such a local is the register its argument is in. total: its
 * instructions with those of the calls written in within it; deep: how many calls deep they go, itself the first; high:
 * the slots its stack takes with theirs; nest_x, nest_d: the registers the calls within it may lend at once. */
typedef struct { uint64_t x, d, once; uint32_t total, frames; uint16_t high, nest_x, nest_d; uint8_t fits, deep; } Inner;
enum { BLOCK_ENTRY, BLOCK_FUNCTION, BLOCK_WRITTEN, BLOCK_ASIDE = 4 }; /* whose code a block's is: one run enters, a function's own, a call's written in; and (a bit beside) a body of it set aside */
enum { WRITTEN_DEEP = 4, VALUES_X = 4, VALUES_D = 4 }; /* calls written in within one another; the registers left to the values */
/* What a stencil does not do itself and leaves to a step (a buffer's item where the list is not held as one): the
 * step's code, out of the way, written where the block's exits are. The stack as it was where the instruction began,
 * what the step takes off it, and the register its result is wanted in. */
typedef struct {
    uint32_t pc, label, back, below;
    Value stack[PURE_MODULE_STACK];
    unsigned height, pops;
    int synced;
    bool result, result_d, live;
    uint8_t result_reg;
    uint32_t kept; /* the locals kept in registers there (+ 1) */
} Slow;
/* The stack as a place two ways meet takes it, where it is come to with values on it: where each value lay as the first
 * way left for it (its slot, or a register of its own), what kind each is on every way, and what frame->sp is on every
 * way (-1: not one thing). */
typedef struct {
    uint32_t to;
    int synced;
    unsigned height;
    Value stack[PURE_MODULE_STACK];
} Shape;
/* A body its way leaves the function by (it ends in the function's RETURN), set aside: its code is written after its
 * block's other code, the JZ over it branches to it where it would not have branched, and what follows the body is run
 * into. What the emitter knew where that branch is: the registers that hold values and those lent to locals, the
 * locals kept in registers (where their block ends is not noted: it is asked of an instruction with one after it in
 * the block, and a body's last is its RETURN), and the stack: `height` values from `at` in the one list the stacks of
 * the bodies that wait lie in (Emit's set: few values each, where a stack whole is 1 KB). */
enum { ASIDE_FAR = 4096 }; /* the words of code a body set aside waits behind its branch at most (the branch reaches 1 MB, and a body written in between may be long) */
typedef struct {
    uint32_t from, to, label, keeping, rounds_from;
    int synced;
    uint16_t used_x, used_d, lent_x, lent_d;
    bool live;
    unsigned height;
    size_t at;
} Aside;
typedef struct {
    const PureModule *m;
    uint32_t *words;
    size_t count, room;
    int64_t *labels; /* each label's word, or -1: an instruction's is its number; the rest follow */
    size_t label_count, label_room;
    Fix *fixes;
    size_t fix_count, fix_room;
    Jump *jumps;
    size_t jump_count, jump_room;
    Exit *exits; /* those of the block being made whose code is not yet written */
    size_t exit_count, exit_room, exit_from; /* (exit_from: the word of the first branch to one of them) */
    uint32_t spending; /* what the exit asked for next counts as held on its way (a written-in call's frame, refused) */
    Constant *constants; /* and the numbers' constants its code read, their 8 bytes not yet written */
    size_t constant_count, constant_room;
    Slow *slows; /* and the steps its stencils left to be written */
    size_t slow_count, slow_room;
    Shape *shapes; /* the places ahead that ways have left for with values on the stack */
    size_t shape_count, shape_room;
    Aside *asides; /* the bodies set aside in the blocks being made, whose code is not yet written */
    size_t aside_count, aside_room;
    Value *set;    /* their stacks, one after another */
    size_t set_room;
    Kept *kepts;  /* each loop's locals kept in registers, of the loops that keep any */
    size_t kept_count, kept_room;
    uint32_t keeping, kept_end; /* the one in force where the emitter stands (+ 1; 0: none), and where its block ends */
    uint16_t lent_x, lent_d; /* its registers: not among those a value may take */
    Inner *inner;     /* each function: what is known of it for writing its calls in */
    uint8_t *called;  /* each function: a call goes to its own code (1), which is made (2) */
    uint32_t shift;   /* a written-in body's instruction has the label its number + shift (0: a block's own code) */
    uint32_t floor;   /* and its values begin here on the stack: what is under is its callers', which it cannot write */
    uint32_t roof;    /* the slots the frame's stack has where the emitter stands */
    uint32_t written; /* the instructions written in so far: the module's count at most (what a load may take) */
    uint32_t within;  /* how many written-in calls the emitter stands in */
    uint64_t counted; /* the bytes those calls count, as enter_call counts a frame's */
    Open *open;           /* the loops open in the walk: the module's nesting of them at most */
    uint32_t (*where)[2]; /* each instruction's block and loop as it was given code (0: none yet) */
    uint32_t *sites;      /* where the code after a CALL is: its word, by the instruction after it (0: none) */
    uint8_t *joins;       /* the instructions a branch goes to */
    uint32_t blocks, loops; /* serials */
    uint32_t leave, quit, lost, lost_live, stop, veneer[VENEERS]; /* (quit, lost_live: out from where X_LEFT has the work left, the app's count written first; stop: the test builds') */
    uint32_t calls;       /* the calls made so far in the code that may leave the event's arena higher: a step, a function's own code (a loop or a walk the runtime opens is none: its rounds, its end and its BREAK set the arena back to where it was opened) */
    uint32_t rounds_from; /* in a function's own code: the outermost loop open whose rounds are X_ROUNDS' (+ 1; 0: none): its place has the caller's */
    bool counting;        /* the module has a loop: X_LEFT and X_ROUNDS are the code's */
    bool live;            /* X_LEFT has the work left where the emitter stands (within the block of a loop that is a region), and the app's count is not written */
    uint32_t stepped[PURE_OP_STEPS]; /* the step of each kind of instruction a step is called for: its label + 1 (0: none) */
    const PureField *fields; /* the fields FIELD reads in the block that is given code: its handler's message's, its view's arguments' (NULL: not known here) */
    uint16_t given;          /* where the app has the address of those bytes, in 8 bytes */
    Value stack[PURE_MODULE_STACK];
    unsigned height;       /* how many values the stack holds here, from where the run began */
    int synced;            /* what frame->sp is here (-1: not known) */
    uint16_t used_x, used_d, held_x, held_d; /* the registers that hold a value; those not to be given up for another just now */
    bool failed, integers; /* (integers: a whole number has been held as its integer in this code: as_numbers has something to look for) */
} Emit;

/* Room for `need` elements of a list that grows: for `first` of them at first, then twice as many. FEW: of a list
 * of which few wait at once (the shapes, each a stack long; the bodies set aside). */
enum { FEW = 4 };
static bool room_from(void **array, size_t *room, size_t need, size_t size, size_t first) {
    if (need <= *room) return true;
    size_t next = *room ? *room : first;
    while (next < need) next *= 2;
    void *grown = realloc(*array, next * size);
    if (!grown) return false;
    *array = grown, *room = next;
    return true;
}

static bool room_for(void **array, size_t *room, size_t need, size_t size) { return room_from(array, room, need, size, 256); }

static inline void put(Emit *e, uint32_t word) {
    if (__builtin_expect(e->count == e->room, 0) && !room_for((void **)&e->words, &e->room, e->count + 1, sizeof(*e->words))) {
        e->failed = true;
        return;
    }
    e->words[e->count++] = word;
}

static uint32_t new_label(Emit *e) {
    if (e->failed || (e->label_count == e->label_room && !room_for((void **)&e->labels, &e->label_room, e->label_count + 1, sizeof(*e->labels)))) {
        e->failed = true;
        return 0;
    }
    e->labels[e->label_count] = -1;
    return (uint32_t)e->label_count++;
}

/* A label is bound once: an instruction given code twice (two blocks that share it) is a module this does not know. */
static void bind(Emit *e, uint32_t label) {
    if (e->failed) return;
    if (e->labels[label] >= 0) e->failed = true;
    else e->labels[label] = (int64_t)e->count;
}

/* The word at `at` branches to a label: its field is filled once every label is bound. */
static void fix(Emit *e, size_t at, uint32_t label, unsigned kind) {
    if (e->failed || (e->fix_count == e->fix_room && !room_for((void **)&e->fixes, &e->fix_room, e->fix_count + 1, sizeof(*e->fixes)))) {
        e->failed = true;
        return;
    }
    e->fixes[e->fix_count++] = (Fix){(uint32_t)at, label, (uint8_t)kind};
}

static void branch(Emit *e, uint32_t word, uint32_t label) { /* B (0x14000000) or BL (0x94000000) */
    fix(e, e->count, label, STENCIL_B26);
    put(e, word);
}

static const uint32_t B = 0x14000000, BL = 0x94000000,
                      MOV_X0_FRAME = 0xAA1303E0, /* mov x0, x19 */
                      CBZ_W0_OVER = 0x34000040,  /* cbz w0, .+8 */
                      CBNZ_W0_OVER = 0x35000040, /* cbnz w0, .+8 */
                      BEQ_OVER = 0x54000040;     /* b.eq .+8 */
static uint32_t movz_w(unsigned r, uint32_t value) { return 0x52800000 | (value & 0xFFFF) << 5 | r; } /* mov wR, #value (16 bits) */
static uint32_t cmp_w0(uint32_t value) { return 0x7100001F | value << 10; }                           /* cmp w0, #value */
static uint32_t ldr_x(unsigned r, unsigned base, size_t at) { return 0xF9400000 | (uint32_t)(at / 8) << 10 | base << 5 | r; }
static uint32_t str_w(unsigned r, unsigned base, size_t at) { return 0xB9000000 | (uint32_t)(at / 4) << 10 | base << 5 | r; }
static uint32_t add_x_sp(unsigned r, uint32_t value) { return 0x910003E0 | value << 10 | r; } /* add xR, sp, #value */

static void call(Emit *e, unsigned helper) { branch(e, BL, e->veneer[helper]); }

/* Out, with what w0 holds, unless that is STEP_NEXT. as_is: the app's count of work is the count (X_LEFT has none of
 * it here, or was written there before what was called); else the way out writes it from X_LEFT. */
static void leave_unless_next(Emit *e, bool as_is) {
    put(e, CBZ_W0_OVER);
    branch(e, B, as_is ? e->leave : e->quit);
}

/* ---- Stencils */

/* The exit of a fault of kind at the instruction pc: its label (its code comes where the block's exits are written). */
static uint32_t exit_to(Emit *e, uint32_t pc, unsigned kind) {
    for (size_t i = e->exit_count; i-- && e->exits[i].pc == pc;) /* (an instruction's are asked for together) */
        if (e->exits[i].kind == kind) return e->exits[i].label; /* (and spends the same: a call's two are of two kinds; and is in a region as they are, or in none: a LOOP's fault before its region begins is of another kind than its work's) */
    if (!room_for((void **)&e->exits, &e->exit_room, e->exit_count + 1, sizeof(*e->exits))) {
        e->failed = true;
        return 0;
    }
    if (!e->exit_count) e->exit_from = e->count;
    e->exits[e->exit_count] = (Exit){pc, new_label(e), (uint16_t)e->spending, (uint8_t)kind, e->live};
    return e->exits[e->exit_count++].label;
}

static void place_with(Emit *e, unsigned stencil, const uint8_t *registers, int64_t constant, uint32_t pc);

/* The exits asked for so far, written: each gives its instruction and its fault to where the way out takes them from.
 * over: the code runs into here (the exits are branched over). */
static void put_exits(Emit *e, bool over) {
    if (!e->exit_count) return;
    uint32_t past = over ? new_label(e) : 0;
    if (over) branch(e, B, past);
    for (size_t i = 0; i < e->exit_count; ++i) {
        bind(e, e->exits[i].label);
        if (e->exits[i].spent) { /* (as the executor's call leaves the count where it refuses a frame: added) */
            uint8_t app = X_APP;
            place_with(e, ST_CALL_SPENT, &app, e->exits[i].spent, 0);
        }
        put(e, movz_w(1, e->exits[i].pc));
        put(e, movz_w(2, e->exits[i].kind));
        branch(e, B, e->exits[i].live ? e->lost_live : e->lost);
    }
    if (over) bind(e, past);
    e->exit_count = 0;
}

/* A number's constant in a d register. 0 is made there. Any other is read from 8 bytes that lie after its block's code
 * (put_constants): one word, where setting the bits 16 at a time in an x register and moving them is 2 to 5. (The two
 * words are the emitter's own, as a call's are: no instruction means them.) */
static void set_number(Emit *e, unsigned reg, int64_t bits) {
    if (!bits) {
        put(e, 0x2F00E400 | reg); /* movi dR, #0 */
        return;
    }
    if (e->constant_count == e->constant_room && !room_for((void **)&e->constants, &e->constant_room, e->constant_count + 1, sizeof(*e->constants))) {
        e->failed = true;
        return;
    }
    e->constants[e->constant_count++] = (Constant){bits, (uint32_t)e->count};
    put(e, 0x5C000000 | reg); /* ldr dR, the 8 bytes (how far: put_constants) */
}

/* The constants a block's code read, written after it (nothing runs into them: what is before ends in a branch), and
 * each read told how far its 8 bytes are: 19 bits of words, so a read more than 1 MB before them fails the module's
 * code (it runs in the executor). */
static void put_constants(Emit *e) {
    for (size_t i = 0; i < e->constant_count && !e->failed; ++i) {
        const Constant *c = &e->constants[i];
        if (e->count - c->at >= 1u << 18) e->failed = true;
        else e->words[c->at] |= (uint32_t)(e->count - c->at) << 5;
        put(e, (uint32_t)(uint64_t)c->bits);
        put(e, (uint32_t)((uint64_t)c->bits >> 32));
    }
    e->constant_count = 0;
}

/* A stencil placed that has ways out, or that the words have no room for yet: the room, then each way out fixed (head
 * where its other way goes, a branch's; pc the instruction whose faults its exits are; its branches to what follows it
 * are filled in the words the library keeps), then its words. Apart from place, which then keeps no register: most
 * stencils placed have no way out. */
__attribute__((noinline)) static void place_out(Emit *e, const Stencil *s, const uint8_t *registers, const int64_t *constants, uint32_t head, uint32_t pc) {
    if (e->room - e->count < s->words && !room_for((void **)&e->words, &e->room, e->count + s->words, sizeof(*e->words))) {
        e->failed = true;
        return;
    }
    size_t at = e->count;
    e->count += s->words;
    for (unsigned r = 0; r < s->relocs; ++r) {
        const StencilReloc *reloc = &stencil_relocs[s->first_reloc + r];
        uint32_t to;
        if (reloc->target == STENCIL_HEAD) to = head;
        else if (reloc->target == STENCIL_FAIL) to = exit_to(e, pc, PURE_FAULT_WORK); /* (the work's exit: nothing was counted) */
        else if (reloc->target >= STENCIL_LOSE && (reloc->target - STENCIL_LOSE) >> 4 == 2)
            to = (reloc->target & 15) == STENCIL_OTHER ? head : (reloc->target & 15) == STENCIL_STOP ? e->stop : exit_to(e, pc, reloc->target & 15); /* (what it leaves to a step: head) */
        else { e->failed = true; return; } /* (a call, an operand's fault: none is asked for yet) */
        fix(e, at + reloc->word, to, reloc->type);
    }
    stencil_fillers[s->filler](e->words + at, s, registers, constants);
}

/* A stencil's words with its registers and constants (one its hole takes each: whoever asks has looked, by taking), its
 * ways out fixed. */
static void place(Emit *e, unsigned stencil, const uint8_t *registers, const int64_t *constants, uint32_t head, uint32_t pc) {
    const Stencil *s = &stencils[stencil];
    if (s->relocs || e->room - e->count < s->words) {
        place_out(e, s, registers, constants, head, pc);
        return;
    }
    e->count += s->words;
    stencil_fillers[s->filler](e->words + e->count - s->words, s, registers, constants);
}

/* The stencil that takes value in its one constant hole: the stencil itself, the one made for that very constant, or
 * STENCIL_NONE. *written: the constant is written into it (it takes none). */
static inline unsigned taking(unsigned stencil, int64_t value, bool *written) {
    *written = false;
    if (__builtin_expect(stencil_takes(&stencils[stencil], 0, value), 1)) return stencil;
    for (unsigned k = 0; k < STENCIL_APARTS; ++k)
        if (stencil_aparts[k].stencil == stencil && stencil_aparts[k].value == value) {
            *written = true;
            return stencil_aparts[k].apart;
        }
    return STENCIL_NONE;
}

/* A stencil of registers and one constant placed (the constant's own stencil where the hole does not take it). */
static void place_with(Emit *e, unsigned stencil, const uint8_t *registers, int64_t constant, uint32_t pc) {
    bool written;
    unsigned use = taking(stencil, constant, &written);
    if (use == STENCIL_NONE) { e->failed = true; return; }
    place(e, use, registers, written ? NULL : &constant, 0, pc);
}

/* The 64 bits in an x register: 16 at a time, the first set and the others kept in beside it. */
static void set_bits(Emit *e, unsigned reg, int64_t bits) {
    static const unsigned set[] = {ST_SET, ST_SET_16, ST_SET_32, ST_SET_48}, keep[] = {ST_KEEP_0, ST_KEEP_16, ST_KEEP_32, ST_KEEP_48};
    uint8_t registers[2] = {(uint8_t)reg, (uint8_t)reg};
    bool first = true;
    if ((uint64_t)bits < 65536) { /* (what the loop below comes to for them, said at once) */
        place_with(e, ST_SET, registers, bits, 0);
        return;
    }
    for (unsigned k = 0; k < 4; ++k) {
        int64_t part = (int64_t)((uint64_t)bits >> (16 * k) & 0xFFFF);
        if (!part && (k < 3 || !first)) continue; /* (all 0: the last place sets it) */
        if (first) place_with(e, part ? set[k] : ST_SET, registers, part, 0);
        else { /* kept in, the result in its operand's register: by the stencil itself where it may be, else its other body */
            bool written;
            unsigned use = taking(keep[k], part, &written);
            if (use == STENCIL_NONE || stencils[use].alias[0] == STENCIL_NONE) { e->failed = true; return; }
            place(e, stencils[use].alias[0] == STENCIL_ITSELF ? use : stencils[use].alias[0], registers, written ? NULL : &part, 0, 0);
        }
        first = false;
    }
}

/* ---- The work an event may count */

/* X_LEFT from the app's count (where a region begins, and after what counted there within one), and the app's count
 * from X_LEFT (before it, where the region ends, and on the way out of one). */
static void work_in(Emit *e) {
    uint8_t registers[3] = {X_APP, X_BUDGET, X_LEFT};
    place(e, ST_WORK_LEFT, registers, NULL, 0, 0);
}

static void work_out(Emit *e) {
    uint8_t registers[3] = {X_APP, X_BUDGET, X_LEFT};
    place(e, ST_WORK_SYNC, registers, NULL, 0, 0);
}

/* Around a call of the runtime that is taken to count no work, where X_LEFT has the work left (it stays the code's
 * through the call). The test builds hold it to that: the app's count is written before the call, and the process
 * stops where it is another after. */
static void work_before(Emit *e, bool live) {
    if (CHECKING && live) work_out(e);
}

static void work_after(Emit *e, bool live) {
    uint8_t registers[3] = {X_APP, X_BUDGET, X_LEFT};
    if (CHECKING && live) place(e, ST_WORK_SAME, registers, NULL, 0, 0);
}

/* `amount` (one the stencils take: whoever asks has looked) counted as work at the instruction pc, or the fault WORK
 * there and nothing counted, as the executor's charge: on X_LEFT in a region, else on the app's count. */
static void charge_work(Emit *e, uint32_t amount, uint32_t pc) {
    uint8_t left = X_LEFT, work[2] = {X_APP, X_BUDGET};
    if (e->live) place_with(e, ST_CHARGE, &left, amount, pc);
    else place_with(e, ST_ROUND_WORK, work, amount, pc);
}

/* A stencil's body that leaves its result in its first operand's register. */
static unsigned in_place(unsigned stencil) { return stencils[stencil].alias[0] == STENCIL_ITSELF ? stencil : stencils[stencil].alias[0]; }

/* ---- The stack's values */

/* Where a slot's value lies from the stack's base, in the 8 bytes a stencil counts by. */
static int64_t slot_at(unsigned slot) { return (int64_t)(slot * (sizeof(Slot) / 8)); }

static void free_value(Emit *e, const Value *v) {
    if (v->where == IN_OP) { /* (an operation not made: its operands' registers that are its own) */
        if (v->own & 1) e->used_x &= (uint16_t)~(1u << v->reg);
        if (v->own & 2) e->used_x &= (uint16_t)~(1u << v->other);
        return;
    }
    if (v->local) return; /* (a local's register stays the local's) */
    if (v->where == IN_X) e->used_x &= (uint16_t)~(1u << v->reg);
    if (v->where == IN_D) e->used_d &= (uint16_t)~(1u << v->reg);
}

static unsigned take(Emit *e, bool d);

/* A number (or an index's position) held as its integer in an i64's register: one the verifier noted whole (m->known),
 * where what takes it takes it so. It is a number again, in a number's register or its slot's 8 bytes, for anything
 * else: in_register asked for a number's, store_value, as_numbers. The value says so itself (Value.whole): a number's
 * 8 bytes may lie in an i64's register too (a buffer's item on its way to its cell), and those are not its integer. */
static bool whole_in(const Value *v) { return v->where == IN_X && v->whole; }

/* A value said to be one, or not: the one place that says so (as_numbers looks only in code that has had one). */
static void whole_now(Emit *e, Value *v, bool whole) { v->whole = whole, e->integers |= whole; }

/* Whether a stencil is an operation a value may be without being made: one operation, no fault (it may be made later,
 * or within another's stencil, or never), and its result may be in any operand's register. */
static bool waits(unsigned stencil) {
    const Stencil *s = &stencils[stencil];
    return stencil < STENCIL_SINGLES && !s->relocs && s->alias[0] == STENCIL_ITSELF && (s->operands < 2 || s->alias[1] == STENCIL_ITSELF);
}

/* An operation not yet made, made: its stencil placed, the result in the register `to`, or (to < 0) in an operand's
 * register that is the value's own, or in one taken. */
static void ripen(Emit *e, Value *v, int to) {
    const Stencil *s = &stencils[v->op];
    uint8_t registers[3] = {v->reg, v->other, 0};
    unsigned own = v->own;
    if (to < 0) {
        if (own & 1) to = v->reg, own &= ~1u;
        else if (own & 2) to = v->other, own &= ~2u;
        else to = (int)take(e, false);
    }
    registers[s->operands] = (uint8_t)to;
    place(e, v->op, registers, s->consts ? &v->bits : NULL, 0, 0);
    if (own & 1) e->used_x &= (uint16_t)~(1u << v->reg);
    if (own & 2) e->used_x &= (uint16_t)~(1u << v->other);
    v->where = IN_X, v->reg = (uint8_t)to, v->owner = 0;
}

/* Every operation not yet made on the stack, made: before a stencil that leaves a step to be written (the step's code
 * writes the values to their slots from registers, and reads them back). */
static void ripen_all(Emit *e) {
    for (unsigned slot = 0; slot < e->height; ++slot)
        if (e->stack[slot].where == IN_OP) ripen(e, &e->stack[slot], -1);
}

/* A value's 8 bytes written to a slot (a number's as an i64's), and an index's list beside them, as the executor
 * keeps the two; held bytes that wait, made there. */
static void store_value(Emit *e, const Value *v, unsigned slot) {
    if (v->where == IN_SLOT) return;
    if (v->where == IN_OP) { e->failed = true; return; } /* (made before it is stored: to_slot, ripen_all) */
    if (v->where == IN_HELD) { /* held bytes: the value as the executor's BYTES_LOAD makes it */
        uint8_t made[3] = {X_APP, X_STACK, X_TEMP};
        set_bits(e, X_TEMP, v->reg);
        place_with(e, ST_HELD_MAKE, made, (int64_t)(slot * sizeof(Slot) + offsetof(Slot, bytes)), 0);
        return;
    }
    uint8_t registers[2] = {X_STACK, v->reg};
    if (v->where == IN_CONST) {
        set_bits(e, X_TEMP, v->bits);
        registers[1] = X_TEMP;
    }
    place_with(e, v->where == IN_D ? ST_STORE_NUM_AT : whole_in(v) ? ST_STORE_WHOLE_AT : ST_STORE_AT, registers, slot_at(slot), 0);
    if (v->kind == STACK_INDEX && v->owner != UINT16_MAX) { /* (one read from its slot has its list there still) */
        set_bits(e, X_TEMP, v->owner);
        registers[1] = X_TEMP;
        place_with(e, ST_STORE16_AT, registers, (int64_t)((slot * sizeof(Slot) + offsetof(Slot, bytes) + offsetof(PureBytes, owner)) / 2), 0);
    }
}

/* A value written to its slot, its register free. */
static void to_slot(Emit *e, unsigned slot) {
    Value *v = &e->stack[slot];
    if (v->where == IN_OP) ripen(e, v, X_TEMP); /* (made in the emitter's register: it is stored at once) */
    store_value(e, v, slot);
    free_value(e, v);
    v->where = IN_SLOT, v->local = 0;
}

/* A register of a kind (x, or d) that holds no value: one of the pool, or the register of the lowest value that may be
 * given up, that value written to its slot. */
static unsigned take(Emit *e, bool d) {
    uint16_t *used = d ? &e->used_d : &e->used_x, held = d ? e->held_d : e->held_x;
    uint16_t pool = (uint16_t)((d ? D_POOL : X_POOL) & ~(d ? e->lent_d : e->lent_x));
    for (unsigned r = 0; r < 16; ++r)
        if (pool >> r & 1 && !(*used >> r & 1)) {
            *used |= (uint16_t)(1u << r);
            return r;
        }
    for (unsigned slot = 0; slot < e->height; ++slot) {
        Value *v = &e->stack[slot];
        if (v->where == (d ? IN_D : IN_X) && !v->local && !(held >> v->reg & 1)) {
            unsigned r = v->reg;
            to_slot(e, slot);
            *used |= (uint16_t)(1u << r);
            return r;
        }
    }
    for (unsigned slot = 0; slot < e->height && !d; ++slot) { /* (or an operation not made that holds registers: made, to its slot) */
        Value *v = &e->stack[slot];
        if (v->where != IN_OP || !v->own || (v->own & 1 && held >> v->reg & 1) || (v->own & 2 && held >> v->other & 1)) continue;
        unsigned r = v->own & 1 ? v->reg : v->other;
        to_slot(e, slot);
        *used |= (uint16_t)(1u << r);
        return r;
    }
    e->failed = true; /* (more values held at once than registers: no instruction asks for so many) */
    return 0;
}

/* The value at a slot in a register of a kind (an i64's in x, a number's in d), read or made there if it is not; the
 * register is held until release. */
static unsigned in_register(Emit *e, unsigned slot, bool d) {
    Value *v = &e->stack[slot];
    if (v->where == IN_OP && !d) ripen(e, v, -1);
    if (d && whole_in(v)) { /* a whole number held as an integer: the number of it */
        uint8_t registers[2] = {v->reg, (uint8_t)take(e, true)};
        place(e, ST_WHOLE_NUM, registers, NULL, 0, 0);
        free_value(e, v);
        v->where = IN_D, v->reg = registers[1], v->local = 0;
    }
    if (v->where != (d ? IN_D : IN_X)) {
        if (v->where >= IN_X) { e->failed = true; return 0; } /* (a value is of one kind, and bytes are no register's) */
        unsigned r = take(e, d);
        uint8_t registers[2] = {X_STACK, (uint8_t)r};
        if (v->where == IN_SLOT) {
            place_with(e, d ? ST_LOAD_NUM_AT : ST_LOAD_AT, registers, slot_at(slot), 0);
            v->owner = UINT16_MAX;
        }
        else if (!d) set_bits(e, r, v->bits);
        else set_number(e, r, v->bits);
        v->where = d ? IN_D : IN_X, v->reg = (uint8_t)r, v->whole = 0; /* (its 8 bytes as they lie) */
    }
    if (d) e->held_d |= (uint16_t)(1u << v->reg);
    else e->held_x |= (uint16_t)(1u << v->reg);
    return v->reg;
}

static void release(Emit *e) { e->held_x = e->held_d = 0; }

/* The number at a slot as its integer in an i64's register, held until release: for what takes it so, of a number the
 * verifier noted whole (the test builds hold the number to that where the integer is made of it). */
static unsigned in_whole(Emit *e, unsigned slot) {
    Value *v = &e->stack[slot];
    if (v->where == IN_CONST) { /* a constant: its integer's bits */
        double value;
        memcpy(&value, &v->bits, sizeof(value));
        v->bits = (int64_t)value;
    } else if (!whole_in(v)) {
        uint8_t registers[2] = {(uint8_t)in_register(e, slot, true), 0}, same[2];
        registers[1] = same[0] = (uint8_t)take(e, false), same[1] = registers[0];
        place(e, ST_NUM_WHOLE, registers, NULL, 0, 0);
        if (CHECKING) place(e, ST_WHOLE_SAME, same, NULL, 0, 0);
        free_value(e, v);
        v->where = IN_X, v->reg = registers[1], v->local = 0;
    }
    unsigned reg = in_register(e, slot, false);
    whole_now(e, v, true);
    return reg;
}

/* The top n values that are whole numbers held as integers, numbers again: for what takes a number's 8 bytes as they
 * are, or leaves with them. */
static void as_numbers(Emit *e, unsigned n) {
    if (!e->integers) return; /* (no value of this code was ever one) */
    for (unsigned slot = e->height - (n < e->height ? n : e->height); slot < e->height; ++slot)
        if (whole_in(&e->stack[slot])) in_register(e, slot, true);
}

/* A value put on the stack in a register just taken. */
static void push(Emit *e, bool d, unsigned reg, unsigned kind) {
    e->stack[e->height++] = (Value){.where = d ? IN_D : IN_X, .reg = (uint8_t)reg, .kind = (uint8_t)kind};
}

/* And one made in the register result_in gave: a kept local's (local: it + 1), or one taken (0). */
static void push_in(Emit *e, bool d, unsigned reg, unsigned kind, unsigned local) {
    push(e, d, reg, kind);
    e->stack[e->height - 1].local = (uint8_t)local;
    if (!local) *(d ? &e->used_d : &e->used_x) |= (uint16_t)(1u << reg); /* (it may have been an operand's until now) */
}

/* The top n values taken off, their registers free. */
static void pop(Emit *e, unsigned n) {
    while (n--) free_value(e, &e->stack[--e->height]);
}

/* Every value in its slot and frame->sp what the stack holds: as the executor has them, for what reads them there. */
static void settle(Emit *e) {
    for (unsigned slot = 0; slot < e->height; ++slot) to_slot(e, slot);
    if (e->synced != (int)e->height) {
        uint8_t registers[2] = {X_FRAME, X_TEMP};
        set_bits(e, X_TEMP, e->height);
        place_with(e, ST_STORE_AT, registers, offsetof(Frame, sp) / 8, 0);
        e->synced = (int)e->height;
    }
}

/* The stack as it is where the code is entered from elsewhere (a branch's target, what follows a transfer): as high
 * as the verifier noted, every value in its slot, of no kind known here. */
static void arrive(Emit *e, unsigned height) {
    e->height = height, e->synced = (int)height, e->used_x = e->used_d = 0;
    for (unsigned slot = 0; slot < height; ++slot) e->stack[slot] = (Value){.where = IN_SLOT};
}

/* What the code reads often of the frame, in its registers: at a block's entry (whole), and again where a call or a
 * return has changed whose stack and locals the frame's are. */
static void read_frame(Emit *e, bool whole) {
    uint8_t registers[2] = {X_FRAME, X_STACK};
    place_with(e, ST_LOAD_AT, registers, offsetof(Frame, stack) / 8, 0);
    registers[1] = X_TEMP;
    place_with(e, ST_LOAD_AT, registers, offsetof(Frame, ev) / 8, 0);
    registers[0] = X_TEMP, registers[1] = X_LOCALS;
    place_with(e, ST_LOAD_AT, registers, offsetof(Event, locals) / 8, 0);
    if (!whole) return;
    registers[0] = X_FRAME, registers[1] = X_VALUES;
    place_with(e, ST_LOAD_AT, registers, offsetof(Frame, values) / 8, 0);
    registers[1] = X_APP;
    place_with(e, ST_LOAD_AT, registers, offsetof(Frame, app) / 8, 0);
    registers[0] = X_APP, registers[1] = X_LISTS;
    place_with(e, ST_LOAD_AT, registers, offsetof(PureApp, lists) / 8, 0);
    registers[1] = X_BUDGET;
    place(e, ST_BUDGET, registers, NULL, 0, 0);
}

/* Where a loop's round or its BREAK leaves the arena as it is (no call made in the block may have left it higher): the
 * test builds stop the process where it is not as the loop began (frame[1]: the loop's place), and count the times
 * they looked (pure_emit_quiet). */
static void arena_same(Emit *e, const uint8_t *frame) {
#ifdef PURE_STACK_TEST
    uint8_t count = X_TEMP;
    place(e, ST_ARENA_SAME, frame, NULL, 0, 0);
    set_bits(e, X_TEMP, (int64_t)(uintptr_t)&pure_emit_quiet);
    place(e, ST_COUNT_ONE, &count, NULL, 0, 0);
#else
    (void)e, (void)frame;
#endif
}

static bool fits(Emit *e, uint32_t function);

/* What the block of a LOOP whose local is `slot` (the code from `from` to before `end`) is to the code that counts
 * its rounds. *writes: something in it writes that local otherwise than the loop's rounds do: a LOCAL_STORE to it (a
 * fold's block's among them), or a LOOP within whose local it is. Returned: nothing in it counts work in the runtime
 * (a walk, a fold, a call that goes to its function's own code): the work left may be a register's through it. */
static bool loop_facts(Emit *e, uint32_t from, uint32_t end, unsigned slot, bool *writes) {
    bool apart = true;
    *writes = false;
    for (uint32_t at = from; at < end; ++at) {
        const PureOp *op = &e->m->code[at];
        if ((op->op == PURE_OP_LOCAL_STORE || op->op == PURE_OP_LOOP) && (op->arg & 0xFF) == slot) *writes = true;
        else if (op->op == PURE_OP_EACH || op->op == PURE_OP_FOLD || (op->op == PURE_OP_CALL && !fits(e, op->arg))) apart = false;
    }
    return apart;
}

/* The place of the frame's loop at a depth, its address in a register: where the frame's loops begin, and that many
 * places on. */
static void loop_at(Emit *e, uint32_t depth, unsigned reg) {
    uint8_t loops[2] = {X_FRAME, (uint8_t)(depth ? X_TEMP : reg)}, address[2] = {X_TEMP, (uint8_t)reg};
    place_with(e, ST_LOAD_AT, loops, offsetof(Frame, loops) / 8, 0);
    if (depth) place_with(e, ST_OFFSET, address, (int64_t)(depth * sizeof(Loop)), 0);
}

/* ---- A loop's locals in registers */

/* Where the app has the value a name holds, in bytes from the app's own address. */
static int64_t name_at(unsigned name) { return (int64_t)(offsetof(PureApp, held) + name * sizeof(((PureApp *)0)->held[0])); }

/* The kept locals of a set read from memory into their registers, or written there from them. */
static void move_kept(Emit *e, uint32_t kept, uint64_t which, bool write) {
    for (unsigned slot = 0; slot < PURE_MODULE_LOCALS && which >> slot; ++slot) {
        if (!(which >> slot & 1)) continue;
        bool d = e->kepts[kept - 1].d >> slot & 1, whole = e->kepts[kept - 1].whole >> slot & 1;
        uint8_t registers[2] = {X_LOCALS, e->kepts[kept - 1].reg[slot]};
        place_with(e, write ? d ? ST_STORE_NUM_AT : whole ? ST_STORE_WHOLE_AT : ST_STORE_AT : d ? ST_LOAD_NUM_AT : whole ? ST_LOAD_WHOLE_AT : ST_LOAD_AT, registers, slot, 0);
        if (CHECKING && whole && !write) place_with(e, ST_WHOLE_SAME_AT, registers, slot, 0); /* (the test builds: the integer is the number that lies there) */
    }
    for (unsigned i = 0; !write && i < e->kepts[kept - 1].lists; ++i) { /* and the lists it holds: read with the locals, where the block is entered and after each step */
        uint8_t list[2] = {X_LISTS, X_TEMP}, cells[2] = {X_TEMP, e->kepts[kept - 1].cells[i]};
        place_with(e, ST_LOAD_AT, list, e->kepts[kept - 1].list[i], 0);
        place_with(e, ST_HOLD, cells, e->kepts[kept - 1].needs[i], 0);
    }
    if (!write && e->kepts[kept - 1].bytes) { /* and the bytes it keeps: where they lie, and how many */
        const int64_t at = name_at(e->kepts[kept - 1].bytes - 1u);
        uint8_t held[2] = {X_APP, X_TEMP}, where[3] = {X_APP, X_TEMP, e->kepts[kept - 1].where}, size[2] = {X_APP, e->kepts[kept - 1].size};
        place_with(e, ST_OFFSET, held, at, 0);
        place(e, ST_BYTES_KEEP, where, NULL, 0, 0);
        place_with(e, ST_LOAD_AT, size, (at + (int64_t)offsetof(__typeof__(((PureApp *)0)->held[0]), size)) / 8, 0);
    }
}

/* A Kept's reading (all its locals, its lists, its bytes) as code written once after the module's code, which a step
 * left to be written calls where it comes back, of a block that holds lists or keeps bytes (a list's reading is some
 * ten words, the bytes' some twenty, and such a step is seldom run): its label. */
static uint32_t read_again(Emit *e, uint32_t kept) {
    if (!e->kepts[kept - 1].read) e->kepts[kept - 1].read = new_label(e) + 1;
    return e->kepts[kept - 1].read - 1;
}

/* Which of the lists the block the emitter stands in holds (Kept) a list is, or -1. */
static int held_list(const Emit *e, uint32_t list) {
    for (unsigned i = 0; e->keeping && i < e->kepts[e->keeping - 1].lists; ++i)
        if (e->kepts[e->keeping - 1].list[i] == list) return (int)i;
    return -1;
}

/* Which of the held lists a list is for the item at the index a slot has: an index that is an integer in its register
 * still, which an INDEX_AT of the block made (Kept; that it is an index, and of that list, is the verifier's); or -1. */
static int held_at(const Emit *e, unsigned slot, uint32_t list) { return whole_in(&e->stack[slot]) ? held_list(e, list) : -1; }

/* The test builds' check where the code uses a held list's cells (the address in `cells`) at a position: the cells are
 * the list's still and the position is within its count, or the process stops; and the uses counted (pure_emit_held):
 * those with cells held, or (counted: an INDEX_AT's) those that went over the check. */
static void held_same(Emit *e, uint32_t list, unsigned cells, unsigned at, bool counted) {
#ifdef PURE_STACK_TEST
    uint8_t read[2] = {X_LISTS, (uint8_t)take(e, false)}, same[3] = {read[1], (uint8_t)cells, (uint8_t)at};
    place_with(e, ST_LOAD_AT, read, list, 0);
    place(e, ST_HELD_SAME, same, NULL, 0, 0);
    set_bits(e, read[1], (int64_t)(uintptr_t)&pure_emit_held);
    place(e, counted ? ST_COUNT_COUNTED : ST_COUNT_HELD, same, NULL, 0, 0);
    e->used_x &= (uint16_t)~(1u << read[1]);
#else
    (void)e, (void)list, (void)cells, (void)at, (void)counted;
#endif
}

/* The test builds' check where the code reads a byte of the bytes a block keeps: what is kept is where those bytes lie
 * and how many they are still, or the process stops; and the read counted (pure_emit_bytes). x15 is where the app has
 * the name's value only once the count's register is taken: a value given up for a register is written by way of x15. */
static void bytes_same(Emit *e, const Kept *k, uint32_t pc) {
#ifdef PURE_STACK_TEST
    uint8_t same[4] = {X_APP, X_TEMP, k->where, k->size}, count = (uint8_t)take(e, false);
    place_with(e, ST_OFFSET, same, name_at(k->bytes - 1u), pc), place(e, ST_BYTES_SAME, same, NULL, 0, 0);
    set_bits(e, count, (int64_t)(uintptr_t)&pure_emit_bytes);
    place(e, ST_COUNT_ONE, &count, NULL, 0, 0);
    e->used_x &= (uint16_t)~(1u << count);
#else
    (void)e, (void)k, (void)pc;
#endif
}

/* Whether a local is kept in a register where the emitter stands, and which. */
static bool kept_in(const Emit *e, unsigned slot, bool *d, unsigned *reg) {
    if (!e->keeping || !(e->kepts[e->keeping - 1].all >> slot & 1)) return false;
    *d = e->kepts[e->keeping - 1].d >> slot & 1, *reg = e->kepts[e->keeping - 1].reg[slot];
    return true;
}

/* A value that is a kept local as it was read, in a register of its own: the local's value moved there. */
static void apart_from(Emit *e, Value *v) {
    bool d = v->where == IN_D;
    uint8_t registers[2] = {v->reg, (uint8_t)take(e, d)};
    place(e, d ? ST_MOVE_NUM : ST_MOVE, registers, NULL, 0, 0);
    v->reg = registers[1], v->local = 0;
}

/* A kept local's register is about to be written: each value under `upto` of the stack that is that local as it was
 * read gets a register of its own first, the local's value moved there, and each that is an operation on it is made. */
static void part_from(Emit *e, unsigned slot, unsigned upto) {
    const Kept *k = &e->kepts[e->keeping - 1];
    for (unsigned at = 0; at < upto; ++at) {
        Value *v = &e->stack[at];
        if (v->where == IN_OP) { /* (an operation not yet made that reads the local: made now) */
            if (!(k->d >> slot & 1) && ((!(v->own & 1) && v->reg == k->reg[slot]) ||
                                        (stencils[v->op].operands > 1 && !(v->own & 2) && v->other == k->reg[slot])))
                ripen(e, v, -1);
            continue;
        }
        if (!v->local || v->reg != k->reg[slot] || (v->where == IN_D) != (k->d >> slot & 1)) continue;
        apart_from(e, v);
    }
}

static Shape *shape_at(const Emit *e, uint32_t to);

/* The register the result of the instruction at pc is made in (d: a number's). Where the instruction after it is the
 * store of that result to a kept local, the result is made in the local's register: the value is then the local as it
 * is read, and its store no code (where another way comes to that store, the value goes through its slot as any does:
 * the store writes the register again, the same). Where what follows is a place ways meet that has the result in a
 * register (its shape), it is made in that one, if no value holds it but an operand this instruction takes. Else a
 * register is taken. pops: how many values the instruction takes; under them, what the stack holds of that local is
 * parted from it first. A stencil whose operand (those of `alike`, of the result's kind; operands: their registers) is
 * that register must be one that may have its result there (alias): *stencil becomes its other body, or (none) the
 * result is not made in place. *local: the local + 1, or 0. */
static unsigned result_in(Emit *e, uint32_t pc, bool d, unsigned pops, unsigned *stencil, const uint8_t *operands, unsigned alike, unsigned *local) {
    unsigned slot = 0, reg, use = stencil ? *stencil : 0, same = 0, top = e->height - pops;
    bool kept, stored = e->keeping && pc + 1 < e->kept_end && e->m->code[pc + 1].op == PURE_OP_LOCAL_STORE &&
                        kept_in(e, slot = e->m->code[pc + 1].arg & 0xFF, &kept, &reg) && kept == d;
    *local = 0;
    if (!stored) {
        const Shape *s = e->shape_count && e->joins[pc + 1] ? shape_at(e, pc + 1) : NULL;
        if (!s || s->stack[top].where != (d ? IN_D : IN_X)) return take(e, d); /* (in its slot there; or a number there, and this its integer: the place's height and the value's kind are this result's, the verifier's) */
        reg = s->stack[top].reg;
        if ((d ? e->used_d : e->used_x) >> reg & 1) { /* (held: by an operand of the result's kind, or the result is made elsewhere) */
            bool operand = false;
            for (unsigned j = 0; alike >> j; ++j) operand = operand || (alike >> j & 1 && operands[j] == reg);
            if (!operand) return take(e, d);
        }
    }
    for (unsigned j = 0; alike >> j; ++j) {
        if (!(alike >> j & 1) || operands[j] != reg) continue;
        unsigned other = stencils[*stencil].alias[j];
        if (other == STENCIL_NONE || (same++ && (other != STENCIL_ITSELF || use != *stencil))) return take(e, d);
        if (other != STENCIL_ITSELF) use = other;
    }
    if (stencil) *stencil = use;
    if (!stored) return reg; /* (the register is the result's from where it is put on the stack: push_in) */
    part_from(e, slot, e->height - pops);
    *local = slot + 1;
    return reg;
}

/* The instructions the emitter has code of its own for, whatever their operands (emit_own; a LOAD's and a LOCAL_LOAD's
 * by what they read): any other is a step, a call. 2: and that code leaves nothing to a step and reads no list, where
 * its operands are numbers, bools and i64s: what a body written in where its call is may be made of. */
static const uint8_t owned[PURE_OP_STEPS] = {
    [PURE_OP_CONST] = 1, [PURE_OP_PICK] = 2, [PURE_OP_SLIDE] = 2, [PURE_OP_STORE] = 1, [PURE_OP_LIST_COUNT] = 1, [PURE_OP_INDEX_AT] = 1,
    [PURE_OP_BUFFER_GET] = 1, [PURE_OP_BUFFER_SET] = 1, [PURE_OP_BUFFER_APPEND] = 1, [PURE_OP_BUFFER_DROP] = 1, [PURE_OP_I64_ADD] = 2, [PURE_OP_I64_SUB] = 2, [PURE_OP_I64_MUL] = 2,
    [PURE_OP_I64_BITS] = 2, [PURE_OP_I64_NEG] = 2, [PURE_OP_I64_DIV] = 2, [PURE_OP_I64_MOD] = 2, [PURE_OP_I64_MIN] = 2, [PURE_OP_I64_MAX] = 2,
    [PURE_OP_I64_COMPARE] = 2, [PURE_OP_ADD] = 2, [PURE_OP_SUB] = 2, [PURE_OP_MUL] = 2, [PURE_OP_DIV] = 2, [PURE_OP_MIN] = 2, [PURE_OP_MAX] = 2,
    [PURE_OP_LT] = 2, [PURE_OP_LE] = 2, [PURE_OP_GT] = 2, [PURE_OP_GE] = 2, [PURE_OP_EQ] = 2, [PURE_OP_NE] = 2, [PURE_OP_AND] = 2, [PURE_OP_OR] = 2,
    [PURE_OP_NEG] = 2, [PURE_OP_NOT] = 2, [PURE_OP_FLOOR] = 2, [PURE_OP_I64_FROM] = 2, [PURE_OP_NUM_FROM] = 2, [PURE_OP_JZ] = 1, [PURE_OP_JMP] = 1,
    [PURE_OP_BREAK] = 1, [PURE_OP_MOD] = 1, [PURE_OP_FLOORDIV] = 1, [PURE_OP_CLAMP] = 2, [PURE_OP_LIST_BIND] = 1, [PURE_OP_BYTES_LOAD] = 1,
    [PURE_OP_BYTE_AT] = 1, [PURE_OP_LEN] = 1, [PURE_OP_TEXT_BYTES] = 1};

static bool simple(unsigned kind, bool *d);

/* What the executor's call counts for a function's frame against the event's room (enter_call, for one with no loop and
 * no list of its own). */
static size_t frame_counts(const PureFunction *f) { return PURE_CALL_BYTES + (size_t)f->height * PURE_CALL_VALUE + (size_t)f->locals * PURE_CALL_LOCAL; }

/* Whether a call of a function may be written in where the call is: its body's code there, on the caller's stack, its
 * locals registers, no frame opened. A function that takes numbers, bools and i64s alone and whose every instruction
 * has code of its own that leaves nothing to a step: constants, its locals, states' 8 bytes, the stack's copies, the
 * numbers' and i64s' operations, branches, its return, and calls of such functions (not of itself, straight or through
 * another). Such a function has no loop, holds no value by name and keeps no list or register of its own for the call
 * (each of those is by an instruction that is none of these), so its frame counts what frame_counts says; and all it
 * puts on the stack is numbers, bools and i64s, its results among them. What is counted of it here once is what a call needs to know before any of its code is made: what it and
 * the calls within it take together, so that none within is ever found not to fit (a call cannot go to a function's
 * own code from a body written in: where it comes back to is one place a call's instruction has). */
static bool fits(Emit *e, uint32_t function) {
    const PureModule *m = e->m;
    if (function >= m->functions) return false;
    Inner *in = &e->inner[function];
    if (in->fits) return in->fits == 1;
    const PureFunction *f = &m->function[function];
    uint32_t start = f->code.start, end = start + f->code.length;
    uint8_t stores[PURE_MODULE_LOCALS] = {0};
    unsigned high = f->height, deep = 1, nest[2] = {0, 0};
    size_t frames = 0; /* what the frames of the calls within it count, the most of any */
    bool written, d;
    bool yes = taking(ST_ROUND_WORK, f->code.length, &written) != STENCIL_NONE && taking(ST_CHARGE, f->code.length, &written) != STENCIL_NONE;
    *in = (Inner){.fits = 2, .total = f->code.length}; /* (2 while it is looked at: a call of itself within is none to write in) */
    for (unsigned k = 0; yes && k < f->params; ++k) { /* what it takes: numbers, bools, i64s */
        unsigned type = m->signature_type[f->first + k];
        yes = type == PURE_RECORD_NUMBER || type == PURE_RECORD_BOOL || type == PURE_RECORD_I64;
    }
    for (uint32_t pc = start; yes && pc < end; ++pc) {
        const PureOp *op = &m->code[pc];
        unsigned slot = op->arg & 0xFF, kind = op->arg >> 8 & 0xFF;
        yes = !m->pushed[pc] || simple(m->pushed[pc], &d);
        switch (op->op) {
        case PURE_OP_JZ: case PURE_OP_JMP: case PURE_OP_RETURN: case PURE_OP_CONST: break; /* (ahead and within it, its own: the verifier's to hold) */
        case PURE_OP_LOAD: case PURE_OP_STORE: yes = yes && op->arg <= 4095; break;
        case PURE_OP_LOCAL_LOAD: case PURE_OP_LOCAL_STORE:
            if (slot >= PURE_MODULE_LOCALS) { yes = false; break; }
            *(kind == 3 ? &in->x : &in->d) |= UINT64_C(1) << slot;
            if (op->op == PURE_OP_LOCAL_STORE && stores[slot] < 2) ++stores[slot];
            break;
        case PURE_OP_CALL: { /* one within it: its body is written in where this one's is */
            if (!yes || !fits(e, op->arg)) { yes = false; break; }
            const PureFunction *g = &m->function[op->arg];
            const Inner *inner = &e->inner[op->arg];
            unsigned lends[2] = {(unsigned)__builtin_popcountll(inner->x & ~inner->once) + inner->nest_x,
                                 (unsigned)__builtin_popcountll(inner->d & ~inner->once) + inner->nest_d};
            bool read = true; /* its arguments so far, from the last, are locals read just before it, no other way coming between */
            if (m->height[pc] < g->params) { yes = false; break; }
            for (unsigned j = 0; j < g->params; ++j) { /* a local of its that takes its argument's register lends none where that is a local's of this one */
                const PureOp *store = &m->code[g->code.start + j];
                if (store->op != PURE_OP_LOCAL_STORE || !(inner->once >> (store->arg & 0xFF) & 1)) break;
                bool number = inner->d >> (store->arg & 0xFF) & 1;
                read = read && pc - start > j && m->code[pc - 1 - j].op == PURE_OP_LOCAL_LOAD && !e->joins[pc - j];
                if (!(read && ((m->code[pc - 1 - j].arg >> 8 & 0xFF) == 3) == !number)) ++lends[number];
            }
            in->total += inner->total;
            if (inner->frames > frames) frames = inner->frames;
            if (inner->deep + 1u > deep) deep = inner->deep + 1u;
            if ((unsigned)m->height[pc] - g->params + inner->high > high) high = (unsigned)m->height[pc] - g->params + inner->high;
            if (lends[0] > nest[0]) nest[0] = lends[0];
            if (lends[1] > nest[1]) nest[1] = lends[1];
            break;
        }
        default: yes = yes && owned[op->op] == 2; break;
        }
    }
    for (uint32_t pc = start; yes && pc - start < f->params && m->code[pc].op == PURE_OP_LOCAL_STORE; ++pc) {
        if (stores[m->code[pc].arg & 0xFF] != 1) break; /* (written again: a register of its own) */
        in->once |= UINT64_C(1) << (m->code[pc].arg & 0xFF);
    }
    frames += frame_counts(f);
    yes = yes && deep <= WRITTEN_DEEP && taking(ST_CALL_ROOM, (int64_t)frames, &written) != STENCIL_NONE;
    in->frames = (uint32_t)frames;
    in->deep = (uint8_t)deep, in->high = (uint16_t)high, in->nest_x = (uint16_t)nest[0], in->nest_d = (uint16_t)nest[1];
    in->fits = yes ? 1 : 2;
    return yes;
}

/* The locals the block of the LOOP at pc keeps in registers, chosen by reading the block once before its code is made
 * (its Kept + 1; 0: none). The block of an innermost loop alone (no loop, walk or call within it), its rounds the
 * code's own. A local is kept where that saves: each read of it in the block is then no code, against a read as the
 * block is entered, a write as it is left where the block writes it, and, the registers being ones a call does not keep,
 * a write and a read around each step of the block. Not kept: a list's local (it is read to be bound, or handed to a
 * call: seldom more than once a round). A local is of one kind
 * in a block (the verifier holds it to that): an i64's register or a number's. What a fold's block reads of the locals
 * around it is its step's reading of memory, which holds what the block wrote before every step: not counted. The
 * loop's own local is written by its rounds: kept, a round leaves its value in the register and not in memory. */
static uint32_t keep_locals(Emit *e, uint32_t pc) {
    const PureModule *m = e->m;
    const PureOp *loop = &m->code[pc];
    uint32_t end = pc + 1 + (loop->arg >> 16), fold = 0;
    uint16_t reads[PURE_MODULE_LOCALS] = {0}, taken[PURE_MODULE_LOCALS] = {0};
    uint64_t x = 0, d = 0, set = 0, no = 0, whole = ~UINT64_C(0), fresh = 0, seen = 0;
    unsigned calls = 0, own = loop->arg & 0xFF, lists = 0, uses[HELD] = {0}, bytes = 0, reads_of = 0, since = 0;
    uint32_t load = 0;
    Kept held = {.lists = 0};
    bool is_d, moved = false, first = true;
    if (own >= PURE_MODULE_LOCALS) return 0;
    for (uint32_t at = pc + 1; at < end; ++at) {
        const PureOp *op = &m->code[at];
        unsigned slot = op->arg & 0xFF, kind = op->arg >> 8 & 0xFF;
        /* (the block's first instructions, which every round runs and which leave it by a fault alone: code of their own that no step is left to) */
        first = first && (owned[op->op] == 2 || (op->op == PURE_OP_CONST ? simple(m->pushed[at], &is_d) : op->op == PURE_OP_LOCAL_LOAD || op->op == PURE_OP_LOCAL_STORE));
        switch (op->op) {
        case PURE_OP_LOOP: case PURE_OP_EACH: return 0;
        case PURE_OP_CALL: /* (one written in is its body's code, with no step; where it is not after all, the block's locals are written and read around it as around a step) */
            if (!fits(e, op->arg)) return 0;
            break;
        case PURE_OP_RETURN: break; /* (it leaves the registers as they are: its function's locals are no one's after it) */
        case PURE_OP_FOLD: fold = at + 1 + (op->arg >> 16), ++calls; break;
        case PURE_OP_LOCAL_LOAD: case PURE_OP_LOCAL_STORE:
            if (slot >= PURE_MODULE_LOCALS) return 0;
            if (at < fold) break;
            if (kind > 3) { no |= UINT64_C(1) << slot; break; }
            if (kind == 3) x |= UINT64_C(1) << slot;
            else d |= UINT64_C(1) << slot;
            if (op->op == PURE_OP_LOCAL_STORE) set |= UINT64_C(1) << slot;
            else if (reads[slot] < UINT16_MAX) ++reads[slot], taken[slot] += pure_whole_taken(m, at);
            if (op->op == PURE_OP_LOCAL_STORE && !pure_whole(m, at)) whole &= ~(UINT64_C(1) << slot); /* (a local of another kind has no store noted so, and is in no LOOP's note) */
            if (op->op == PURE_OP_LOCAL_STORE && first && !(seen >> slot & 1)) fresh |= UINT64_C(1) << slot;
            seen |= UINT64_C(1) << slot;
            break;
        case PURE_OP_LOAD: case PURE_OP_FIELD: calls += at >= fold && !simple(m->pushed[at], &is_d); break;
        case PURE_OP_INDEX_AT: case PURE_OP_LIST_BIND: case PURE_OP_BUFFER_DROP: do { /* a whole position held to a typed buffer, of the first HELD lists so used: the item at it is read or written where the list's cells lie */
            if (op->op != PURE_OP_INDEX_AT) { moved = true; break; } /* (a list another's or shorter by code of the block's own, by whichever of its names: nothing is held through such a block) */
            const int64_t most = pure_index_most(m, at); /* (the most the position is, where the verifier bounded it from 0) */
            unsigned i = 0;
            while (i < lists && held.list[i] != op->arg) ++i;
            if (i == HELD || op->arg > 4095 || op->arg >= m->states || !m->list_buffer[op->arg] || !pure_whole(m, at)) break;
            if (i == lists) held.list[lists++] = (uint16_t)op->arg, held.needs[i] = 1;
            if (most >= held.needs[i] && most < 4095) held.needs[i] = (uint16_t)(most + 1);
            uses[i] += 3 + (most >= 0); /* (an item's use is some ten instructions less, a bounded position's check three; a step's reading of the cells again some ten more: below) */
        } while (0); /* fall through - each of the three is counted as any other instruction is */
        case PURE_OP_BYTES_LOAD: case PURE_OP_BYTE_AT: /* a byte read of held bytes that wait since their BYTES_LOAD (no step since, and the two values the read takes above where it left them), of the first name so read */
            if (op->op == PURE_OP_BYTES_LOAD && at >= fold) load = at, since = calls;
            else if (op->op == PURE_OP_BYTE_AT && load && since == calls && m->height[at] == m->height[load] + 2u && (!bytes || bytes == (m->code[load].arg & 0xFF) + 1u))
                bytes = (m->code[load].arg & 0xFF) + 1u, ++reads_of;
            /* fall through */
        default: calls += at >= fold && !owned[op->op]; break;
        }
    }
    if (loop->arg & PURE_LOOP_INTEGER) x |= UINT64_C(1) << own;
    else d |= UINT64_C(1) << own;
    /* A number's local is kept as its integer where it is a whole number throughout the block: the loop's own (where
     * its LOOP is noted so: no read of it is taken as a whole number where it is not, and one such read at least is
     * asked below); another where every store of it in the block leaves one (a fold's block within stores none) and
     * it is one as the LOOP is come to (the verifier's note of the LOOP), or the first of those stores is among the
     * block's first instructions with no read of the local before it (fresh). The register is then the number that
     * memory would have at every instruction that may ask for it, whichever way the block is gone through, and is
     * written back as that: a fresh one's from its store on, which every round runs before anything reads the local
     * or writes it to memory and before any way leaves the block but a fault's, so it is not read from memory where
     * the block is come to (what lies there may be no whole number, and nothing asks for it).
     * And where half its reads at least are taken as whole numbers: any other read makes the number of it. */
    whole &= (pure_whole_before(m, pc) | fresh) & ~(UINT64_C(1) << own);
    whole |= UINT64_C(1) << own;
    for (uint64_t rest = whole &= d; rest; rest &= rest - 1)
        if (taken[__builtin_ctzll(rest)] * 2 < reads[__builtin_ctzll(rest)] || !taken[__builtin_ctzll(rest)]) whole &= ~(rest & -rest);
    x |= whole, d &= ~whole;
    set |= UINT64_C(1) << own;
    reads[own] = (uint16_t)(reads[own] < UINT16_MAX - 2 ? reads[own] + 2 : UINT16_MAX); /* (its round writes no memory: that much less) */
    if (!room_for((void **)&e->kepts, &e->kept_room, e->kept_count + 1, sizeof(*e->kepts))) { e->failed = true; return 0; }
    Kept *k = &e->kepts[e->kept_count];
    *k = (Kept){.d = d};
    /* The most read first, into the pool's registers from its end: of x's 14 at most KEPT_X, of d's 8 at most KEPT_D
     * (the rest are the values'). Before them the lists the block holds (no LIST_BIND and no BUFFER_DROP in it: Kept),
     * each where its uses save more than reading its cells again after each step costs. */
    unsigned left_x = KEPT_X, left_d = KEPT_D, next_x = 14, next_d = 7;
    for (unsigned i = 0; !moved && i < lists; ++i) {
        if (uses[i] <= 3 * calls) continue;
        k->list[k->lists] = held.list[i], k->needs[k->lists] = held.needs[i], k->cells[k->lists++] = (uint8_t)next_x--, --left_x;
    }
    if (reads_of > calls) /* and the bytes, where their reads save more than reading where they lie again after each step costs */
        k->bytes = (uint8_t)bytes, k->where = (uint8_t)next_x--, k->size = (uint8_t)next_x--, left_x -= 2;
    for (uint64_t open = (x | d) & ~no; open;) {
        unsigned best = PURE_MODULE_LOCALS;
        for (uint64_t rest = open; rest; rest &= rest - 1) {
            unsigned slot = (unsigned)__builtin_ctzll(rest);
            if (best == PURE_MODULE_LOCALS || reads[slot] > reads[best]) best = slot;
        }
        open &= ~(UINT64_C(1) << best);
        if (!(d >> best & 1 ? left_d : left_x) || reads[best] <= calls * (1 + (unsigned)(set >> best & 1))) continue;
        k->all |= UINT64_C(1) << best;
        if (d >> best & 1) k->reg[best] = (uint8_t)next_d--, --left_d;
        else {
            if (next_x == 8) --next_x; /* (x8 is a stencil's own) */
            k->reg[best] = (uint8_t)next_x--, --left_x;
        }
    }
    if (!k->all && !k->lists && !k->bytes) return 0;
    k->set = set & k->all, k->whole = whole & k->all, k->fresh = fresh & k->whole;
    return (uint32_t)++e->kept_count;
}

/* The label of where the code goes on at an instruction's number, from within a loop (or none: depth 0) of a block
 * ending at end (done: its end's label): a loop's end is its iteration, the block's end its end. */
static uint32_t label_to(const Open *open, unsigned depth, uint32_t end, uint32_t done, uint32_t to) {
    return depth && to == open[depth - 1].end ? open[depth - 1].iterate : to == end ? done : to;
}

/* That label as the code branches to it: an instruction's own is its number, and in a body written in where its call
 * is, the label that body's code of the instruction has (the function may be written in more than once). */
static uint32_t label_here(const Emit *e, uint32_t label, uint32_t to) { return label == to ? label + e->shift : label; }

/* ---- Where two ways meet with values on the stack */

static Shape *shape_at(const Emit *e, uint32_t to) {
    for (size_t k = 0; k < e->shape_count; ++k)
        if (e->shapes[k].to == to) return &e->shapes[k];
    return NULL;
}

/* The stack as a way may leave it for a place other ways come to: each value in its slot or in a register of its own.
 * An operation not yet made is made; a constant is set in a register; held bytes that wait are made in their slot; a
 * kept local as it was read is moved to a register of its own (the local may be written on one way and not on another: not a caller's local under a body
 * written in, which no way of the body writes). An index is as any value: its list is the same on every way to the
 * place (the verifier's), and is written beside it where it goes to its slot. */
static void own_places(Emit *e) {
    for (unsigned slot = 0; slot < e->height; ++slot) {
        Value *v = &e->stack[slot];
        if (v->where == IN_OP) ripen(e, v, -1);
        if (v->where == IN_HELD) to_slot(e, slot);
        if (v->where == IN_SLOT || (v->where != IN_CONST && (!v->local || slot < e->floor))) continue; /* (under a written-in body: a caller's local, which the body cannot write) */
        bool d = v->where == IN_D;
        if (v->where == IN_CONST) (void)simple(v->kind, &d);
        uint8_t registers[2] = {v->reg, (uint8_t)take(e, d)};
        if (v->where != IN_CONST) place(e, d ? ST_MOVE_NUM : ST_MOVE, registers, NULL, 0, 0);
        else if (d) set_number(e, registers[1], v->bits);
        else set_bits(e, registers[1], v->bits);
        *v = (Value){.where = d ? IN_D : IN_X, .reg = registers[1], .kind = v->kind, .owner = v->owner};
    }
}

/* The stack before a branch to the instruction `to`. plain: the place is a loop's or the block's end, which take every
 * value in its slot, as a place come to with no value does. Else the first way there says how the place takes the
 * stack: as this way has it, each value in a place of its own; and a later way's stack is held against that. NULL: the
 * stack is as the place takes it. Else the place's shape: this way's values are to be moved to it where the way goes
 * (conform). A value's kind is the same on every way (the verifier refuses a place its ways bring other types to), and
 * no shape's register is a kept local's (own_places); frame->sp, where the ways do not agree on it, is no longer known
 * of the place. */
static Shape *depart(Emit *e, uint32_t to, bool plain) {
    if (plain || !e->height) {
        if (!e->within) settle(e); /* (a body written in has no step: frame->sp is not its to keep, and here it has no value) */
        return NULL;
    }
    if (e->integers) as_numbers(e, e->height); /* (a place ways meet takes a number as a number) */
    Shape *s = shape_at(e, to);
    if (!s) {
        own_places(e);
        if (!room_from((void **)&e->shapes, &e->shape_room, e->shape_count + 1, sizeof(*e->shapes), FEW)) {
            e->failed = true;
            return NULL;
        }
        s = &e->shapes[e->shape_count++];
        s->to = to, s->synced = e->synced, s->height = e->height;
        memcpy(s->stack, e->stack, e->height * sizeof(*s->stack));
        return NULL;
    }
    bool same = s->height == e->height;
    if (!same) e->failed = true;
    if (s->synced != e->synced) s->synced = -1;
    for (unsigned slot = 0; slot < e->height && !e->failed; ++slot) {
        const Value *v = &e->stack[slot], *w = &s->stack[slot];
        same = same && v->where == w->where && (w->where == IN_SLOT || v->reg == w->reg);
    }
    return same ? NULL : s;
}

/* The stack moved to a place's shape. First what the shape has in a slot is written there, and so is what lies in a
 * register another value is to be in: after that each value still to be moved lies where no other is wanted. Then each
 * is brought to its register: from its slot, its constant, another register. The emitter's own stack is not brought
 * after those moves: what follows sets it (the shape, where the place's code begins; what it was, on the way that does
 * not go there). */
static void conform(Emit *e, const Shape *s) {
    uint16_t wanted[2] = {0, 0};
    for (unsigned slot = 0; slot < s->height; ++slot)
        if (s->stack[slot].where != IN_SLOT && !s->stack[slot].local) wanted[s->stack[slot].where == IN_D] |= (uint16_t)(1u << s->stack[slot].reg);
    for (unsigned slot = 0; slot < s->height; ++slot) {
        Value *v = &e->stack[slot];
        const Value *w = &s->stack[slot];
        if (v->where == IN_OP) ripen(e, v, -1);
        if (v->where == IN_SLOT || (v->where == w->where && v->reg == w->reg)) continue;
        if (w->where == IN_SLOT || (v->where != IN_CONST && wanted[v->where == IN_D] >> v->reg & 1)) to_slot(e, slot);
    }
    for (unsigned slot = 0; slot < s->height; ++slot) {
        const Value *v = &e->stack[slot], *w = &s->stack[slot];
        if (w->where == IN_SLOT || (v->where == w->where && v->reg == w->reg)) continue;
        bool d = w->where == IN_D;
        uint8_t registers[2] = {X_STACK, w->reg};
        if (v->where == IN_SLOT) place_with(e, d ? ST_LOAD_NUM_AT : ST_LOAD_AT, registers, slot_at(slot), 0);
        else if (v->where != IN_CONST) {
            registers[0] = v->reg;
            place(e, d ? ST_MOVE_NUM : ST_MOVE, registers, NULL, 0, 0);
        } else if (d) set_number(e, w->reg, v->bits);
        else set_bits(e, w->reg, v->bits);
    }
}

/* The stack as a place's shape says it, where its code begins: the shape is let go. */
static void arrive_as(Emit *e, Shape *s) {
    e->height = s->height, e->synced = s->synced, e->used_x = e->used_d = 0;
    memcpy(e->stack, s->stack, s->height * sizeof(*s->stack));
    for (unsigned slot = 0; slot < s->height; ++slot)
        if (s->stack[slot].where != IN_SLOT && !s->stack[slot].local) *(s->stack[slot].where == IN_D ? &e->used_d : &e->used_x) |= (uint16_t)(1u << s->stack[slot].reg);
    *s = e->shapes[--e->shape_count];
}

/* A branch at pc to the instruction `to` (label: its label, or its loop's or block's end's) by a stencil of two, one
 * that goes there (`sense`) and one that goes where the first does not. The stack is what the place takes: as it is,
 * or settled. Where this way's values are to be moved for the place, the other stencil goes over the moves, which
 * are then made on the way there alone: what follows has the stack as it was. */
static void branch_by(Emit *e, const uint16_t stencil[2], unsigned sense, const uint8_t *registers, const int64_t *constants, uint32_t to,
                      uint32_t label, uint32_t pc) {
    const Shape *s = depart(e, to, label != to);
    label = label_here(e, label, to);
    if (!s) {
        place(e, stencil[sense], registers, constants, label, pc);
        return;
    }
    Value stack[PURE_MODULE_STACK];
    uint16_t used_x = e->used_x, used_d = e->used_d;
    uint32_t past = new_label(e);
    memcpy(stack, e->stack, e->height * sizeof(*stack));
    place(e, stencil[!sense], registers, constants, past, pc);
    conform(e, s);
    branch(e, B, label);
    bind(e, past);
    memcpy(e->stack, stack, e->height * sizeof(*stack));
    e->used_x = used_x, e->used_d = used_d;
}

/* The call of the step of the instruction at pc: the executor's step for instructions of its kind (pure_step_as), reached
 * through its address at the code's end, as the runtime's other functions are. */
/* A call out of the code keeps none of the registers the values and a block's locals are in: the code reads none of
 * them after one before it has written it. The test builds hold it to that: there the registers are overwritten after
 * a step and after a loop's or a walk's helper (what the called C happens to leave in them is not what the code may
 * count on). x0 and x1 are the call's answer. */
static void forget(Emit *e) {
#ifdef PURE_STACK_TEST
    uint8_t number[2] = {2, 0};
    for (unsigned r = 2; r < 15; ++r)
        if (X_POOL >> r & 1) put(e, movz_w(r, 0xDEAD));
    for (number[1] = 0; number[1] < 8; ++number[1]) place(e, ST_BITS_NUM, number, NULL, 0, 0);
#else
    (void)e;
#endif
}

/* (live: in a region, where X_LEFT has the work left. No step called there counts work: the one that does, a FOLD
 * with its block's rounds, is in no region's block: loop_facts.) */
static void call_step(Emit *e, uint32_t pc, bool live) {
    unsigned op = e->m->code[pc].op;
    if (!e->stepped[op]) e->stepped[op] = new_label(e) + 1; /* (+1: 0 is none) */
    work_before(e, live);
    put(e, MOV_X0_FRAME);
    put(e, movz_w(1, pc));
    branch(e, BL, e->stepped[op] - 1);
    forget(e);
    work_after(e, live);
    leave_unless_next(e, !live);
}

/* A step: the instruction at pc run by the executor on the frame (every value in its slot first), then the stack as
 * the verifier noted the step leaves it (next: the instruction after; one joined to it is within the step). */
static void emit_step(Emit *e, uint32_t pc, uint32_t next, uint32_t below) {
    const PureModule *m = e->m;
    settle(e);
    if (e->keeping) move_kept(e, e->keeping, e->kepts[e->keeping - 1].set, true); /* (a call keeps none of their registers) */
#ifdef PURE_STACK_TEST
    put(e, MOV_X0_FRAME); /* the test builds' check, as the executor's loops make it: the stack as high as the verifier noted */
    put(e, movz_w(1, pc));
    put(e, movz_w(2, below));
    call(e, V_NOTED);
#else
    (void)below;
#endif
    call_step(e, pc, e->live);
    ++e->calls;
    if (e->keeping) move_kept(e, e->keeping, e->kepts[e->keeping - 1].all, false);
    for (uint32_t at = pc; at < next && at <= pc + 1; ++at) { /* (a fold's block is not the step's own instructions) */
        if (m->pops[at] > e->height) { e->failed = true; return; }
        e->height -= m->pops[at];
        if (m->pushed[at]) e->stack[e->height++] = (Value){.where = IN_SLOT, .kind = m->pushed[at]};
        if (m->code[pc].op == PURE_OP_FOLD) break;
    }
    e->synced = (int)e->height;
}

/* A step a stencil at pc leaves to be written (its other way goes there): the stack as it is now, before the
 * instruction's operands are taken off; the label its code will have. Such a step leaves the event's arena as it was
 * (a buffer's steps take no arena; a number's MOD and FLOORDIV are numbers): it is not among Emit's calls. */
static uint32_t slow_step(Emit *e, uint32_t pc, uint32_t below, unsigned pops, bool result, bool result_d, unsigned result_reg, uint32_t back) {
    if (!room_for((void **)&e->slows, &e->slow_room, e->slow_count + 1, sizeof(*e->slows))) {
        e->failed = true;
        return 0;
    }
    Slow *s = &e->slows[e->slow_count++];
    *s = (Slow){.pc = pc, .label = new_label(e), .back = back, .below = below, .height = e->height, .pops = pops, .synced = e->synced,
                .result = result, .result_d = result_d, .live = e->live, .result_reg = (uint8_t)result_reg, .kept = e->keeping};
    memcpy(s->stack, e->stack, e->height * sizeof(*s->stack));
    return s->label;
}

/* The steps left to be written, written: every value to its slot and frame->sp what the stack held, the step, then
 * the registers as the stencil's own way would have left them: the locals kept in registers and each value under the
 * operands read again, the result in the register it was wanted in, frame->sp what it was. Then back to what follows
 * the stencil. */
static void put_slows(Emit *e) {
    for (size_t i = 0; i < e->slow_count && !e->failed; ++i) {
        const Slow *s = &e->slows[i];
        uint8_t registers[2] = {X_FRAME, X_TEMP};
        unsigned after = s->height - s->pops + s->result;
        bind(e, s->label);
        for (unsigned slot = 0; slot < s->height; ++slot)
            if (s->stack[slot].where != IN_HELD) store_value(e, &s->stack[slot], slot); /* (held bytes that wait are no operand of such a step: they wait on) */
        set_bits(e, X_TEMP, s->height);
        place_with(e, ST_STORE_AT, registers, offsetof(Frame, sp) / 8, 0);
        if (s->kept) move_kept(e, s->kept, e->kepts[s->kept - 1].set, true); /* the locals kept in registers: to memory, and back */
#ifdef PURE_STACK_TEST
        put(e, MOV_X0_FRAME);
        put(e, movz_w(1, s->pc));
        put(e, movz_w(2, s->below));
        call(e, V_NOTED);
#endif
        call_step(e, s->pc, s->live);
        if (s->kept && (e->kepts[s->kept - 1].lists || e->kepts[s->kept - 1].bytes)) branch(e, BL, read_again(e, s->kept)); /* (with lists or bytes to read: a call of the block's one reading) */
        else if (s->kept) move_kept(e, s->kept, e->kepts[s->kept - 1].all, false);
        for (unsigned slot = 0; slot + s->pops < s->height; ++slot) {
            const Value *v = &s->stack[slot];
            if ((v->where != IN_X && v->where != IN_D) || v->local) continue; /* (a local's register is read with the locals) */
            registers[0] = X_STACK, registers[1] = v->reg;
            place_with(e, v->where == IN_D ? ST_LOAD_NUM_AT : whole_in(v) ? ST_LOAD_WHOLE_AT : ST_LOAD_AT, registers, slot_at(slot), 0);
        }
        if (s->result) {
            registers[0] = X_STACK, registers[1] = s->result_reg;
            place_with(e, s->result_d ? ST_LOAD_NUM_AT : ST_LOAD_AT, registers, slot_at(after - 1), 0);
        }
        if (s->synced >= 0 && s->synced != (int)after) {
            registers[0] = X_FRAME, registers[1] = X_TEMP;
            set_bits(e, X_TEMP, s->synced);
            place_with(e, ST_STORE_AT, registers, offsetof(Frame, sp) / 8, 0);
        }
        branch(e, B, s->back);
    }
    e->slow_count = 0;
}

/* Whether a kind of value is one a register holds (a number or a bool in d; an i64 in x), and which. */
static bool simple(unsigned kind, bool *d) {
    *d = kind == STACK_NUM || kind == STACK_BOOL;
    return *d || kind == STACK_I64;
}

/* The stencil of an operation on two operands as given (a leaf; STENCIL_LEAVES + an operation not yet made), if the
 * library has it and its holes, which are its operands' own, take the constants (the left operand's, then the right's);
 * else STENCIL_NONE. Its ways out are the operation's own faults: an operation that waits has none. */
static unsigned joined(unsigned how, unsigned left, unsigned right, const int64_t *constants, unsigned holes) {
    unsigned stencil = stencil_of(how, left, right);
    if (stencil == STENCIL_NONE) return STENCIL_NONE;
    for (unsigned h = 0; h < holes; ++h)
        if (!stencil_takes(&stencils[stencil], h, constants[h])) return STENCIL_NONE;
    return stencil;
}

/* A slot of the stack copied whole to another, as the executor copies a value of any kind (48 bytes: what the value
 * is of them is the kind's to say). The two slots' addresses are in the emitter's register and, where neither slot is
 * the stack's first (whose address the stack's register is), in one taken for these words: taken first, since a value
 * that gives its register up may go to its slot through the emitter's. */
static void slot_copy(Emit *e, unsigned from, unsigned to, uint32_t pc) {
    uint8_t address[2] = {X_STACK, X_TEMP}, slots[2] = {X_STACK, X_STACK};
    bool taken = from && to;
    if (taken) slots[1] = (uint8_t)take(e, false);
    else if (to) slots[1] = X_TEMP;
    if (from) {
        place_with(e, ST_OFFSET, address, (int64_t)(from * sizeof(Slot)), pc);
        slots[0] = X_TEMP;
    }
    if (to) {
        address[1] = slots[1];
        place_with(e, ST_OFFSET, address, (int64_t)(to * sizeof(Slot)), pc);
    }
    place(e, ST_SLOT_COPY, slots, NULL, 0, pc);
    if (taken) e->used_x &= (uint16_t)~(1u << slots[1]);
}

/* An instruction's own code, where it has a stencil and its operands are what a stencil takes: false leaves it to a
 * step. */
static bool emit_own(Emit *e, uint32_t pc, uint32_t below) {
    const PureModule *m = e->m;
    const PureOp *op = &m->code[pc];
    uint32_t arg = op->arg;
    unsigned h = e->height;
    bool d;
    /* An instruction whose value is a constant (the verifier's to know, m->known: a CONST's, a copy of one, what a scalar
     * instruction makes of constants) has no code: what it takes is let go, and its value is that constant, not yet
     * anywhere. The emitter computes nothing itself. */
    if (pure_known_is(m, pc) && simple(m->pushed[pc], &d)) {
        if (m->pops[pc] > h || h - m->pops[pc] == PURE_MODULE_STACK) return false;
        pop(e, m->pops[pc]);
        e->stack[e->height++] = (Value){.where = IN_CONST, .kind = m->pushed[pc], .bits = pure_known(m, pc)};
        return true;
    }
    static const bool wholes[PURE_OP_STEPS] = {[PURE_OP_SLIDE] = 1, [PURE_OP_ADD] = 1, [PURE_OP_SUB] = 1, [PURE_OP_MUL] = 1, [PURE_OP_INDEX_AT] = 1,
                                               [PURE_OP_BUFFER_GET] = 1, [PURE_OP_BUFFER_SET] = 1, [PURE_OP_BYTE_AT] = 1, [PURE_OP_LOCAL_STORE] = 1};
    if (e->integers && !wholes[op->op]) as_numbers(e, m->pops[pc]), release(e); /* (but for those that take a whole number as one, or as it lies) */
    switch (op->op) {
    case PURE_OP_LOCAL_LOAD: case PURE_OP_LOAD: { /* a local's or a state's 8 bytes: a number's, a bool's, an i64's; a local index's (its list the instruction's); a local list's */
        bool local = op->op == PURE_OP_LOCAL_LOAD, index = local && m->pushed[pc] == STACK_INDEX, list = local && m->pushed[pc] == STACK_LIST, kept;
        int64_t at = local ? arg & 0xFF : arg;
        unsigned reg;
        if (local && kept_in(e, (unsigned)at, &kept, &reg)) { /* a local kept in a register: the value is that register, with no code */
            if (h == PURE_MODULE_STACK) { e->failed = true; return true; }
            e->stack[e->height++] = (Value){.where = kept ? IN_D : IN_X, .reg = (uint8_t)reg, .kind = m->pushed[pc], .local = (uint8_t)(at + 1),
                                            .owner = index ? (uint16_t)(arg >> 16) : 0};
            whole_now(e, &e->stack[e->height - 1], e->kepts[e->keeping - 1].whole >> at & 1); /* (a number's local kept as its integer) */
            return true;
        }
        if (!(simple(m->pushed[pc], &d) || index || list) || at > 4095 || h == PURE_MODULE_STACK) return false;
        d = d || index; /* (a whole number taken as one is read as the number too: the integer is made of it where it is taken, the same two words) */
        unsigned to;
        uint8_t registers[2] = {local ? X_LOCALS : X_VALUES, (uint8_t)result_in(e, pc, d, 0, NULL, NULL, 0, &to)};
        place_with(e, d ? ST_LOAD_NUM_AT : ST_LOAD_AT, registers, at, pc);
        push_in(e, d, registers[1], m->pushed[pc], to);
        if (index) e->stack[e->height - 1].owner = (uint16_t)(arg >> 16);
        return true;
    }
    case PURE_OP_FIELD: { /* a field held in the prefix of the block's message or arguments (a number, an i64, a u32, a bool): read at its place there, as the step reads it */
        static const uint16_t reads[] = {[PURE_FIELD_NUMBER] = ST_FIELD_NUM, [PURE_FIELD_I64] = ST_FIELD_I64, [PURE_FIELD_U32] = ST_FIELD_U32, [PURE_FIELD_BOOL] = ST_FIELD_BOOL};
        const PureField *field = e->fields ? &e->fields[arg] : NULL;
        if (!field || !pure_field_fixed(field->type) || h == PURE_MODULE_STACK) return false; /* (bytes and a text are a step's) */
        const unsigned size = pure_field_size(field->type); /* (its place is 8 * PURE_MESSAGE_FIELDS at most: a load's offset) */
        d = field->type != PURE_FIELD_I64;
        unsigned to;
        uint8_t given[2] = {X_APP, X_TEMP}, address[2] = {X_TEMP, X_TEMP}, registers[2] = {X_TEMP, (uint8_t)result_in(e, pc, d, 0, NULL, NULL, 0, &to)};
        bool even = !(field->offset % size); /* at a multiple of its size: the load's own offset; else the address first */
        place_with(e, ST_LOAD_AT, given, e->given, pc);
        if (!even) place_with(e, ST_OFFSET, address, field->offset, pc);
        place_with(e, reads[field->type], registers, even ? field->offset / size : 0, pc);
        push_in(e, d, registers[1], m->pushed[pc], to);
        return true;
    }
    case PURE_OP_BYTES_LOAD: /* the bytes a name holds: no code. The value waits: read where the app has it (BYTE_AT, LEN), or made in its slot when anything else takes it or a way leaves with it */
        if (h == PURE_MODULE_STACK) return false;
        e->stack[e->height++] = (Value){.where = IN_HELD, .reg = (uint8_t)(arg & 0xFF), .kind = m->pushed[pc]};
        return true;
    case PURE_OP_BYTE_AT: { /* the byte at a position of held bytes that wait: the position held to their length and the byte read where they lie, as the step does of the value made; of bytes in a slot, the step */
        if (h < 2 || e->stack[h - 2].where != IN_HELD) return false;
        if (!arg && whole_in(&e->stack[h - 1])) arg = 1; /* (a whole number held as an integer: the position an i64's) */
        /* Of the bytes the block keeps: read where the kept address says they lie, the position held to the kept count. */
        const Kept *k = e->keeping && e->kepts[e->keeping - 1].bytes == e->stack[h - 2].reg + 1u ? &e->kepts[e->keeping - 1] : NULL;
        unsigned stencil = k ? arg ? ST_BYTE_KEPT_I64 : ST_BYTE_KEPT : arg ? ST_HELD_BYTE_I64 : ST_HELD_BYTE, to;
        uint8_t held[2] = {X_APP, X_TEMP}, registers[4] = {k ? k->where : X_APP, k ? k->size : X_TEMP, (uint8_t)in_register(e, h - 1, !arg), 0};
        registers[3] = (uint8_t)result_in(e, pc, false, 2, &stencil, registers, arg ? 4 : 0, &to); /* (an i64's position may be in the result's register; x15 is the held value's from here) */
        if (!k) place_with(e, ST_OFFSET, held, name_at(e->stack[h - 2].reg), pc);
        else bytes_same(e, k, pc);
        place(e, stencil, registers, NULL, 0, pc);
        release(e);
        pop(e, 2);
        push_in(e, false, registers[3], m->pushed[pc], to);
        return true;
    }
    case PURE_OP_LEN: case PURE_OP_TEXT_BYTES: { /* how many bytes a value has, as a number: the length in its slot, or of held bytes that wait the count the app has */
        if (!h) return false;
        const Value *v = &e->stack[h - 1];
        bool waits = v->where == IN_HELD, whole = pure_whole_taken(m, pc); /* (taken as a whole number: the length as it is) */
        unsigned to;
        uint8_t length[2] = {waits ? X_APP : X_STACK, X_TEMP}, registers[2] = {X_TEMP, (uint8_t)result_in(e, pc, !whole, 1, NULL, NULL, 0, &to)};
        if (whole) length[1] = registers[1];
        place_with(e, ST_LOAD_AT, length, waits ? (name_at(v->reg) + (int64_t)offsetof(__typeof__(((PureApp *)0)->held[0]), size)) / 8
                                                : slot_at(h - 1) + (int64_t)((offsetof(Slot, bytes) + offsetof(PureBytes, length)) / 8), pc);
        if (!whole) place(e, ST_SIZE_NUM, registers, NULL, 0, pc);
        pop(e, 1);
        push_in(e, !whole, registers[1], m->pushed[pc], to);
        whole_now(e, &e->stack[e->height - 1], whole);
        return true;
    }
    case PURE_OP_LIST_COUNT: { /* how many items a list has, as a number */
        if (arg > 4095 || h == PURE_MODULE_STACK) return false;
        unsigned to;
        bool whole = pure_whole_taken(m, pc); /* (taken as a whole number: the count as it is) */
        uint8_t list[2] = {X_LISTS, X_TEMP}, registers[2] = {X_TEMP, (uint8_t)result_in(e, pc, !whole, 0, NULL, NULL, 0, &to)}; /* (the register first: x15 is the list's from here) */
        place_with(e, ST_LOAD_AT, list, arg, pc);
        place(e, whole ? ST_COUNT_WHOLE : ST_COUNT_NUM, registers, NULL, 0, pc);
        push_in(e, !whole, registers[1], STACK_NUM, to);
        whole_now(e, &e->stack[e->height - 1], whole);
        return true;
    }
    case PURE_OP_INDEX_AT: { /* a position held to its list: whole, and within its count; an index of that list from there.
                              * Of a list the block holds, a position the verifier bounded from 0 to under the count the
                              * held address's bit says the list has is within it: the check is gone over where the bit is set. */
        if (arg > 4095 || !h) return false;
        bool whole = pure_whole(m, pc); /* (a whole number: held to the count as an integer, and not asked whether it is whole) */
        const int held = held_list(e, arg);
        const uint8_t cells = held < 0 ? 0 : e->kepts[e->keeping - 1].cells[held];
        const bool under = held >= 0 && whole && pure_index_most(m, pc) >= 0 && pure_index_most(m, pc) < e->kepts[e->keeping - 1].needs[held];
        /* And where the item's read is the next instruction and no other way's, the check is left to the read's code: one branch for the two. */
        const bool next = under && !e->joins[pc + 1] && m->code[pc + 1].op == PURE_OP_BUFFER_GET; /* (a read that takes this index is of this list: the verifier's) */
        uint8_t list[2] = {X_LISTS, X_TEMP}, registers[2] = {X_TEMP, (uint8_t)(whole ? in_whole(e, h - 1) : in_register(e, h - 1, true))}; /* (the position first: x15 is the list's from here) */
        const uint32_t over = under ? new_label(e) : 0;
        if (under && !next) place(e, ST_IF_COUNTED, &cells, NULL, over, pc);
        if (!next) place_with(e, ST_LOAD_AT, list, arg, pc), place(e, whole ? ST_INDEX_WHOLE : ST_INDEX_AT, registers, NULL, 0, pc);
        if (under && !next) bind(e, over), held_same(e, arg, cells, registers[1], true);
        release(e);
        e->stack[h - 1].kind = STACK_INDEX, e->stack[h - 1].owner = (uint16_t)arg;
        e->stack[h - 1].op = next; /* (an index's op: its check is the next instruction's to make) */
        return true;
    }
    case PURE_OP_BUFFER_GET: { /* a typed buffer's item at a position, where it lies; the step where the list is not held as one */
        bool number = simple(m->pushed[pc], &d) && d;
        if (!simple(m->pushed[pc], &d) || list_of(arg) > 4095 || !h) return false;
        ripen_all(e);
        unsigned to;
        bool at = whole_in(&e->stack[h - 1]); /* (the position an integer) */
        const int held = held_at(e, h - 1, list_of(arg));
        uint8_t registers[3] = {X_TEMP, (uint8_t)in_register(e, h - 1, !at), 0};
        registers[2] = (uint8_t)result_in(e, pc, number, 1, NULL, NULL, 0, &to); /* (its position is an index's: no local is that and the result's) */
        uint32_t back = new_label(e), slow = slow_step(e, pc, below, 1, true, number, registers[2], back);
        uint8_t list[2] = {X_LISTS, X_TEMP};
        if (held >= 0) { /* of a list the block holds, at a position made within its count in the block: read where the cells held lie (none held: the step, as where the list is not held as a buffer) */
            const bool check = e->stack[h - 1].op; /* (the position's check left to here: gone over where the held address says the list has the items; its fault is the INDEX_AT's) */
            const uint32_t read = new_label(e);
            uint8_t position[2] = {X_TEMP, registers[1]};
            registers[0] = e->kepts[e->keeping - 1].cells[held];
            if (check) place(e, ST_IF_COUNTED, registers, NULL, read, pc), place_with(e, ST_LOAD_AT, list, list_of(arg), pc - 1), place(e, ST_INDEX_WHOLE, position, NULL, 0, pc - 1);
            place(e, ST_LIST_NONE, registers, NULL, slow, pc);
            bind(e, read);
            if (check) held_same(e, list_of(arg), registers[0], registers[1], true);
            held_same(e, list_of(arg), registers[0], registers[1], false);
            place(e, number ? ST_LOAD_NUM : ST_LOAD, registers, NULL, 0, pc);
        } else {
            place_with(e, ST_LOAD_AT, list, list_of(arg), pc);
            place(e, number ? at ? ST_BUFFER_GET_NUM_AT : ST_BUFFER_GET_NUM : at ? ST_BUFFER_GET_AT : ST_BUFFER_GET, registers, NULL, slow, pc);
        }
        bind(e, back);
        release(e);
        e->height = h - 1; /* (the position off; the result's register is taken already) */
        free_value(e, &e->stack[h - 1]);
        push_in(e, number, registers[2], m->pushed[pc], to);
        return true;
    }
    case PURE_OP_BUFFER_SET: { /* and one written there; the step where the list is not held as one or the position is outside it */
        if (list_of(arg) > 4095 || h < 2) return false;
        ripen_all(e);
        Value *value = &e->stack[h - 1];
        as_numbers(e, 1);
        bool number = value->where == IN_D, at = whole_in(&e->stack[h - 2]);
        const int held = held_at(e, h - 2, list_of(arg));
        uint8_t position = (uint8_t)in_register(e, h - 2, !at), bits = (uint8_t)in_register(e, h - 1, number);
        uint8_t list[2] = {X_LISTS, X_TEMP};
        if (held >= 0) { /* as a get's: written where the cells held lie, from the register the 8 bytes are in; the list's version moved on */
            uint8_t there[3] = {e->kepts[e->keeping - 1].cells[held], position, bits};
            uint32_t back = new_label(e), slow = slow_step(e, pc, below, 2, false, false, 0, back);
            place(e, ST_LIST_NONE, there, NULL, slow, pc);
            held_same(e, list_of(arg), there[0], position, false);
            place(e, number ? ST_STORE_NUM : ST_STORE, there, NULL, 0, pc);
            place_with(e, ST_LOAD_AT, list, list_of(arg), pc);
            place(e, ST_LIST_CHANGED, &list[1], NULL, 0, pc);
            bind(e, back);
            release(e);
            pop(e, 2);
            return true;
        }
        uint8_t cells[2] = {X_TEMP, (uint8_t)take(e, false)}, moved[2] = {bits, 0};
        if (!number) moved[1] = (uint8_t)take(e, true); /* (the 8 bytes are stored from a number's register) */
        uint32_t back = new_label(e), slow = slow_step(e, pc, below, 2, false, false, 0, back); /* (after the registers taken, as an append's) */
        if (!number) place(e, ST_BITS_NUM, moved, NULL, 0, pc);
        uint8_t registers[4] = {X_TEMP, cells[1], position, number ? bits : moved[1]};
        place_with(e, ST_LOAD_AT, list, list_of(arg), pc);
        place(e, ST_BUFFER_CELLS, cells, NULL, slow, pc);
        place(e, at ? ST_CELL_SET_AT : ST_CELL_SET_NUM, registers, NULL, slow, pc);
        place(e, ST_LIST_CHANGED, registers, NULL, 0, pc);
        bind(e, back);
        release(e);
        e->used_x &= (uint16_t)~(1u << cells[1]);
        if (!number) e->used_d &= (uint16_t)~(1u << moved[1]);
        pop(e, 2);
        return true;
    }
    case PURE_OP_BUFFER_APPEND: case PURE_OP_BUFFER_DROP: { /* an item at a typed buffer's end, its last item taken off: the step where the list is not
                                                              * held as one, its column has no room for one more, or the position is not its last. That
                                                              * step is no fault's (a column grows in it), so what it must leave as it was is noted after
                                                              * every register this takes: a value given up for one is in its slot by then.
                                                              * An item that is a constant is the step's whole: such an item is put where a
                                                              * table or an array is first made (a literal written out an item at a time, a
                                                              * loop that fills with one value), which runs once for work that then reads
                                                              * the items, and this code is five times a step's call, each word of it paid
                                                              * by every load. */
        if (arg > 4095 || !h || e->stack[h - 1].where == IN_CONST) return false; /* (a position taken off is no constant) */
        ripen_all(e);
        bool drop = op->op == PURE_OP_BUFFER_DROP, moved = !drop && e->stack[h - 1].where == IN_D;
        uint8_t item[3] = {X_TEMP, 0, (uint8_t)in_register(e, h - 1, drop || moved)}, bits[2] = {item[2], 0};
        if (!drop) item[1] = (uint8_t)take(e, false);
        if (moved) bits[1] = (uint8_t)take(e, false); /* (a number's 8 bytes: stored from an i64's register) */
        uint32_t back = new_label(e), slow = slow_step(e, pc, below, 1, false, false, 0, back);
        uint8_t list[2] = {X_LISTS, X_TEMP}, held[2] = {X_APP, X_TEMP}, last[2] = {X_TEMP, item[2]};
        place_with(e, ST_LOAD_AT, list, arg, pc);
        if (drop) {
            place(e, ST_BUFFER_LAST, last, NULL, slow, pc);
            place(e, ST_BUFFER_TAKE, last, NULL, 0, pc);
            place(e, ST_BUFFER_SHORTER, last, NULL, 0, pc);
            place(e, ST_HELD_LESS, held, NULL, 0, pc);
        } else {
            place(e, ST_BUFFER_END, item, NULL, slow, pc);
            if (moved) {
                place(e, ST_NUM_BITS, bits, NULL, 0, pc);
                item[2] = bits[1];
            }
            place(e, ST_BUFFER_ITEM, item, NULL, 0, pc);
            place(e, ST_BUFFER_LONGER, item, NULL, 0, pc);
            place(e, ST_HELD_MORE, held, NULL, 0, pc);
            e->used_x &= (uint16_t)~(1u << item[1]);
            if (moved) e->used_x &= (uint16_t)~(1u << bits[1]);
        }
        place(e, ST_HELD_WITHIN, held, NULL, 0, pc);
        bind(e, back);
        release(e);
        pop(e, 1);
        return true;
    }
    case PURE_OP_LIST_BIND: { /* a list's name made to read the list on top, as the executor's step does: the list the name read before is kept
                               * the first time in an event (and the name noted), the name reads the list given, and that list is
                               * shared by one more; the step where no list is given (the name reads what it read before) */
        int64_t name = arg;
        bool written;
        unsigned bound = taking(ST_BIND_BOUND, name, &written);
        if (arg > 4095 || !h || bound == STENCIL_NONE) return false;
        ripen_all(e);
        uint8_t registers[3] = {X_APP, (uint8_t)in_register(e, h - 1, false), X_LISTS}, keep[2] = {X_APP, X_LISTS}, note[2] = {X_APP, X_TEMP};
        uint32_t back = new_label(e), slow = slow_step(e, pc, below, 1, false, false, 0, back), kept = new_label(e);
        place(e, ST_LIST_NONE, &registers[1], NULL, slow, pc);
        place(e, bound, registers, written ? NULL : &name, kept, pc);
        place_with(e, ST_BIND_KEEP, keep, name, pc);
        set_bits(e, X_TEMP, name);
        place(e, ST_BIND_NOTE, note, NULL, 0, pc);
        bind(e, kept);
        place_with(e, ST_BIND_SET, registers, name, pc);
        place(e, ST_BIND_SHARE, registers, NULL, 0, pc);
        bind(e, back);
        release(e);
        pop(e, 1);
        return true;
    }
    case PURE_OP_LOCAL_STORE: case PURE_OP_STORE: { /* the top's 8 bytes to a local or a state, whatever it is */
        bool local = op->op == PURE_OP_LOCAL_STORE, kept;
        int64_t at = local ? arg & 0xFF : arg;
        Value *top = &e->stack[h - 1];
        unsigned reg;
        if (at > 4095 || !h) return false;
        if (local && e->keeping && e->kepts[e->keeping - 1].whole >> at & 1) in_whole(e, h - 1); /* to a local kept as an integer: as one */
        else as_numbers(e, 1);
        release(e);
        if (local && kept_in(e, (unsigned)at, &kept, &reg)) { /* a local kept in a register: the top's 8 bytes there */
            uint8_t to[2] = {X_STACK, (uint8_t)reg};
            if (!(top->where == (kept ? IN_D : IN_X) && top->reg == reg)) { /* (else it is there: the local as it was read, made there, or a body's local that is its argument's register) */
                part_from(e, (unsigned)at, h - 1); /* (what was read of it before, and is not used yet) */
                bool made = top->where == IN_OP && !kept;
                if (made) { /* (an operation not yet made: made there) */
                    ripen(e, top, (int)reg);
                    top->local = (uint8_t)(at + 1);
                } else if (top->where == (kept ? IN_X : IN_D) || top->where == IN_OP) to_slot(e, h - 1); /* (8 bytes of the other kind: through their slot) */
                if (made) {
                } else if (top->where == IN_SLOT) place_with(e, kept ? ST_LOAD_NUM_AT : ST_LOAD_AT, to, slot_at(h - 1), pc);
                else if (top->where == IN_CONST && !kept) set_bits(e, reg, top->bits);
                else if (top->where == IN_CONST) set_number(e, reg, top->bits);
                else {
                    to[0] = top->reg;
                    place(e, kept ? ST_MOVE_NUM : ST_MOVE, to, NULL, 0, pc);
                }
            }
            pop(e, 1);
            return true;
        }
        uint8_t registers[2] = {local ? X_LOCALS : X_VALUES, X_TEMP};
        if (top->where == IN_CONST) set_bits(e, X_TEMP, top->bits);
        else registers[1] = (uint8_t)in_register(e, h - 1, top->where == IN_D);
        place_with(e, top->where == IN_D ? ST_STORE_NUM_AT : ST_STORE_AT, registers, at, pc);
        release(e);
        pop(e, 1);
        return true;
    }
    case PURE_OP_PICK: { /* a copy of a value below: of one a register holds, or its slot whole where it lies there and is of no kind a register holds */
        if (arg >= h || h == PURE_MODULE_STACK) return false;
        Value *from = &e->stack[h - 1 - arg];
        if (from->where == IN_SLOT && !simple(from->kind, &d)) {
            slot_copy(e, h - 1 - arg, h, pc);
            e->stack[e->height++] = (Value){.where = IN_SLOT, .kind = m->pushed[pc]};
            return true;
        }
        if (from->where == IN_CONST || from->where == IN_HELD || from->local) { e->stack[e->height++] = *from; return true; } /* (a constant, held bytes that wait, a kept local: no code) */
        d = from->where == IN_D || (from->where == IN_SLOT && d);
        unsigned to;
        bool whole = whole_in(from);
        uint8_t registers[2] = {(uint8_t)in_register(e, h - 1 - arg, d), 0}, kind = from->kind;
        uint16_t owner = from->owner;
        registers[1] = (uint8_t)result_in(e, pc, d, 0, NULL, NULL, 0, &to);
        place(e, d ? ST_MOVE_NUM : ST_MOVE, registers, NULL, 0, pc);
        release(e);
        push_in(e, d, registers[1], kind, to);
        e->stack[e->height - 1].owner = owner; /* (an index's copy is of its list; a whole number's, its integer) */
        whole_now(e, &e->stack[e->height - 1], whole);
        return true;
    }
    case PURE_OP_SLIDE: { /* the top in the place of the values under it: of one a register holds, or a constant; or its slot whole, as PICK's */
        if (arg >= h) return false;
        Value *top = &e->stack[h - 1];
        if (top->where == IN_SLOT && !simple(top->kind, &d)) {
            slot_copy(e, h - 1, h - 1 - arg, pc); /* (arg is 1 at least: the verifier's) */
            pop(e, arg + 1);
            e->stack[e->height++] = (Value){.where = IN_SLOT, .kind = m->pushed[pc]};
            return true;
        }
        if (top->where == IN_SLOT) {
            (void)in_register(e, h - 1, d);
            release(e);
        }
        Value kept = *top;
        e->height = h - 1;
        pop(e, arg);
        e->stack[e->height++] = kept;
        return true;
    }
    case PURE_OP_I64_ADD: case PURE_OP_I64_SUB: case PURE_OP_I64_MUL: case PURE_OP_I64_BITS: {
        static const uint8_t bits[] = {[PURE_BITS_AND] = STENCIL_AND, [PURE_BITS_OR] = STENCIL_OR, [PURE_BITS_XOR] = STENCIL_XOR,
                                       [PURE_BITS_LEFT] = STENCIL_LEFT, [PURE_BITS_RIGHT] = STENCIL_RIGHT};
        if (h < 2 || (op->op == PURE_OP_I64_BITS && arg > PURE_BITS_RIGHT)) return false;
        unsigned how = op->op == PURE_OP_I64_ADD ? STENCIL_ADD : op->op == PURE_OP_I64_SUB ? STENCIL_SUB :
                       op->op == PURE_OP_I64_MUL ? STENCIL_MUL : bits[arg];
        /* The right operand a constant the operation has a place for (a small amount, a shift's, a mask written in):
         * else it is in a register, as the left is. */
        Value *left = &e->stack[h - 2], *right = &e->stack[h - 1];
        int64_t k = right->bits, constants[2] = {0, 0};
        unsigned leaf = STENCIL_REGISTER, stencil = STENCIL_NONE, holes = 0;
        bool written = false, wait_left = left->where == IN_OP, wait_right = right->where == IN_OP, in_left = false, in_right = false;
        if (right->where == IN_CONST)
            leaf = how == STENCIL_ADD || how == STENCIL_SUB ? STENCIL_C_SMALL : how == STENCIL_LEFT || how == STENCIL_RIGHT ? STENCIL_C_SHIFT :
                   how == STENCIL_AND && k == 0xFFFFFFFF ? STENCIL_N_32 : how == STENCIL_AND && k == 0xFFFF ? STENCIL_N_16 :
                   how == STENCIL_AND && k == 0xFF ? STENCIL_N_8 : how == STENCIL_XOR && k == -1 ? STENCIL_N_ONES : STENCIL_REGISTER;
        /* An operand that is an operation not yet made: the stencil of this operation on that one (on both; else on the
         * left's, the right made; else on the right's), where the library has it and its holes take the constants. */
        for (unsigned form = 0; form < 3 && stencil == STENCIL_NONE && (wait_left || wait_right) &&
                                (!form || (wait_left && wait_right)); ++form) {
            in_left = wait_left && form != 2, in_right = wait_right && form != 1;
            unsigned code = in_right ? (unsigned)STENCIL_LEAVES + right->op : wait_right ? (unsigned)STENCIL_REGISTER : leaf;
            holes = 0;
            if (in_left && stencils[left->op].consts) constants[holes++] = left->bits;
            if (in_right ? stencils[right->op].consts : code == STENCIL_C_SMALL || code == STENCIL_C_SHIFT) constants[holes++] = k;
            stencil = joined(how, in_left ? (unsigned)STENCIL_LEAVES + left->op : (unsigned)STENCIL_REGISTER, code, constants, holes);
            if (stencil != STENCIL_NONE && !in_right && !wait_right) leaf = code;
            else if (stencil != STENCIL_NONE && !in_right) leaf = STENCIL_REGISTER;
        }
        if (stencil == STENCIL_NONE) { /* the operation alone */
            in_left = in_right = false, holes = 0;
            if (leaf != STENCIL_REGISTER && !wait_right) {
                stencil = stencil_of(how, STENCIL_REGISTER, leaf);
                if (stencil != STENCIL_NONE && (leaf == STENCIL_C_SMALL || leaf == STENCIL_C_SHIFT)) stencil = taking(stencil, k, &written);
                if (stencil == STENCIL_NONE) leaf = STENCIL_REGISTER;
            } else leaf = STENCIL_REGISTER;
            if (leaf == STENCIL_REGISTER) stencil = stencil_of(how, STENCIL_REGISTER, STENCIL_REGISTER);
            if (stencil == STENCIL_NONE) return false;
            if ((leaf == STENCIL_C_SMALL || leaf == STENCIL_C_SHIFT) && !written) constants[holes++] = k;
        }
        /* The registers, as the stencil reads them: the left's (an operation's operands, held as they are), the right's. */
        uint8_t registers[5] = {0};
        unsigned n = 0, to;
        if (in_left) e->held_x |= (uint16_t)(1u << left->reg | (stencils[left->op].operands > 1 ? 1u << left->other : 0));
        if (in_right) e->held_x |= (uint16_t)(1u << right->reg | (stencils[right->op].operands > 1 ? 1u << right->other : 0));
        if (in_left) {
            registers[n++] = left->reg;
            if (stencils[left->op].operands > 1) registers[n++] = left->other;
        } else registers[n++] = (uint8_t)in_register(e, h - 2, false);
        if (in_right) {
            registers[n++] = right->reg;
            if (stencils[right->op].operands > 1) registers[n++] = right->other;
        } else if (leaf == STENCIL_REGISTER) registers[n++] = (uint8_t)in_register(e, h - 1, false);
        if (!in_left && !in_right && !written && waits(stencil)) { /* one that may wait: no code yet, its operands' registers its own */
            Value made = {.where = IN_OP, .kind = STACK_I64, .op = (uint8_t)stencil, .reg = registers[0], .other = n > 1 ? registers[1] : 0,
                          .own = (uint8_t)((left->local ? 0 : 1) | (n > 1 && !right->local ? 2 : 0)), .bits = k};
            release(e);
            e->height = h - 2;
            e->stack[e->height++] = made;
            return true;
        }
        registers[n] = (uint8_t)result_in(e, pc, false, 2, &stencil, registers, (1u << n) - 1, &to);
        place(e, stencil, registers, holes ? constants : NULL, 0, pc);
        release(e);
        pop(e, 2);
        push_in(e, false, registers[n], STACK_I64, to);
        return true;
    }
    case PURE_OP_I64_NEG: {
        if (!h) return false;
        unsigned stencil = ST_NEG, to;
        uint8_t registers[2] = {(uint8_t)in_register(e, h - 1, false), 0};
        registers[1] = (uint8_t)result_in(e, pc, false, 1, &stencil, registers, 1, &to);
        place(e, stencil, registers, NULL, 0, pc);
        release(e);
        pop(e, 1);
        push_in(e, false, registers[1], STACK_I64, to);
        return true;
    }
    case PURE_OP_I64_DIV: case PURE_OP_I64_MOD: case PURE_OP_I64_MIN: case PURE_OP_I64_MAX: case PURE_OP_I64_COMPARE: {
        static const unsigned related[] = {[PURE_LESS] = ST_REL_LT, [PURE_LESS_EQUAL] = ST_REL_LE, [PURE_GREATER] = ST_REL_GT,
                                           [PURE_GREATER_EQUAL] = ST_REL_GE, [PURE_EQUAL] = ST_REL_EQ, [PURE_NOT_EQUAL] = ST_REL_NE};
        bool compare = op->op == PURE_OP_I64_COMPARE; /* its value a bool: a number */
        if (h < 2 || (compare && arg > PURE_NOT_EQUAL)) return false;
        unsigned stencil = compare ? related[arg] : op->op == PURE_OP_I64_DIV ? ST_DIV : op->op == PURE_OP_I64_MOD ? ST_MOD :
                           op->op == PURE_OP_I64_MIN ? ST_MIN : ST_MAX, to;
        uint8_t registers[3] = {(uint8_t)in_register(e, h - 2, false), 0, 0};
        registers[1] = (uint8_t)in_register(e, h - 1, false);
        registers[2] = (uint8_t)result_in(e, pc, compare, 2, &stencil, registers, compare ? 0 : 3, &to);
        place(e, stencil, registers, NULL, 0, pc);
        release(e);
        pop(e, 2);
        push_in(e, compare, registers[2], compare ? STACK_BOOL : STACK_I64, to);
        return true;
    }
    case PURE_OP_ADD: case PURE_OP_SUB: case PURE_OP_MUL: case PURE_OP_DIV: case PURE_OP_MIN: case PURE_OP_MAX: case PURE_OP_LT:
    case PURE_OP_LE: case PURE_OP_GT: case PURE_OP_GE: case PURE_OP_EQ: case PURE_OP_NE: case PURE_OP_AND: case PURE_OP_OR: {
        static const unsigned numbers[PURE_OP_COUNT] = {
            [PURE_OP_ADD] = ST_NUM_ADD, [PURE_OP_SUB] = ST_NUM_SUB, [PURE_OP_MUL] = ST_NUM_MUL, [PURE_OP_DIV] = ST_NUM_DIV,
            [PURE_OP_MIN] = ST_NUM_MIN, [PURE_OP_MAX] = ST_NUM_MAX, [PURE_OP_LT] = ST_NUM_LT, [PURE_OP_LE] = ST_NUM_LE,
            [PURE_OP_GT] = ST_NUM_GT, [PURE_OP_GE] = ST_NUM_GE, [PURE_OP_EQ] = ST_NUM_EQ, [PURE_OP_NE] = ST_NUM_NE,
            [PURE_OP_AND] = ST_NUM_AND, [PURE_OP_OR] = ST_NUM_OR};
        if (h < 2) return false;
        if (pure_whole(m, pc) && (op->op == PURE_OP_ADD || op->op == PURE_OP_SUB || op->op == PURE_OP_MUL)) {
            /* Of whole numbers, whole: the integers' operation, with no check (the verifier holds its bounds under
             * 2^53); a small constant on the right written into it. */
            static const uint16_t integers[PURE_OP_COUNT][2] = {[PURE_OP_ADD] = {ST_WHOLE_ADD, ST_OFFSET}, [PURE_OP_SUB] = {ST_WHOLE_SUB, ST_WHOLE_SUB_BY},
                                                                [PURE_OP_MUL] = {ST_WHOLE_MUL, ST_WHOLE_MUL}};
            const Value *right = &e->stack[h - 1];
            double by = 0;
            bool written;
            if (right->where == IN_CONST) memcpy(&by, &right->bits, sizeof(by));
            bool small = op->op != PURE_OP_MUL && by >= 1 && by <= 4095 && taking(integers[op->op][1], (int64_t)by, &written) != STENCIL_NONE;
            unsigned stencil = integers[op->op][small], n = 1, to;
            uint8_t registers[3] = {(uint8_t)in_whole(e, h - 2), 0, 0};
            if (!small) registers[n++] = (uint8_t)in_whole(e, h - 1);
            registers[n] = (uint8_t)result_in(e, pc, false, 2, &stencil, registers, (1u << n) - 1, &to);
            if (small) place_with(e, stencil, registers, (int64_t)by, pc);
            else place(e, stencil, registers, NULL, 0, pc);
            release(e);
            pop(e, 2);
            push_in(e, false, registers[n], STACK_NUM, to);
            whole_now(e, &e->stack[e->height - 1], true);
            return true;
        }
        unsigned stencil = numbers[op->op], to;
        uint8_t registers[3] = {(uint8_t)in_register(e, h - 2, true), 0, 0};
        registers[1] = (uint8_t)in_register(e, h - 1, true);
        registers[2] = (uint8_t)result_in(e, pc, true, 2, &stencil, registers, 3, &to);
        place(e, stencil, registers, NULL, 0, pc);
        release(e);
        pop(e, 2);
        push_in(e, true, registers[2], m->pushed[pc], to);
        return true;
    }
    case PURE_OP_MOD: case PURE_OP_FLOORDIV: {
        if (h < 2) return false;
        bool mod = op->op == PURE_OP_MOD;
        uint64_t by = e->stack[h - 1].where == IN_CONST ? (uint64_t)e->stack[h - 1].bits : 0;
        if (!(by & UINT64_C(0xFFFFFFFFFFFFF)) && (by >> 52) - 1023 <= 971) {
            /* By a constant power of two from 1 to 2^971 (no fraction; the sign and the exponent's 0 to 971 are one
             * comparison, which nothing that is no constant passes either): of any number, by its inverse, which is exact
             * (the exponent's other way); no way out, no step. The quotient takes the inverse alone; the remainder the
             * divisor too, the inverse in a register that is its own for these words. (Under 1 a quotient may be past a
             * number's range, which is the step's fault to find; past 2^971 the remainder's product may be.) Of the
             * operands the dividend's register alone can be the one the result is stored to: the others are constants',
             * taken here. */
            int64_t inverse = (int64_t)((2046 - (by >> 52)) << 52);
            unsigned stencil = mod ? ST_NUM_MOD_BY : ST_NUM_FLOORDIV_BY, to, spare = 0;
            uint8_t registers[4] = {(uint8_t)in_register(e, h - 2, true), 0, 0, 0};
            if (mod) set_number(e, spare = take(e, true), inverse), registers[1] = (uint8_t)spare;
            else e->stack[h - 1].bits = inverse;
            registers[1 + mod] = (uint8_t)in_register(e, h - 1, true);
            registers[2 + mod] = (uint8_t)result_in(e, pc, true, 2, &stencil, registers, 1, &to);
            place(e, stencil, registers, NULL, 0, pc);
            if (mod) e->used_d &= (uint16_t)~(1u << spare);
            release(e);
            pop(e, 2);
            push_in(e, true, registers[2 + mod], STACK_NUM, to);
            return true;
        }
        /* Of two wholes below 2^53, where it stands; of any other pair, the step. */
        ripen_all(e);
        unsigned stencil = mod ? ST_NUM_MOD : ST_NUM_FLOORDIV, to;
        uint8_t registers[3] = {(uint8_t)in_register(e, h - 2, true), 0, 0};
        registers[1] = (uint8_t)in_register(e, h - 1, true);
        registers[2] = (uint8_t)result_in(e, pc, true, 2, &stencil, registers, 3, &to);
        uint32_t back = new_label(e), slow = slow_step(e, pc, below, 2, true, true, registers[2], back);
        place(e, stencil, registers, NULL, slow, pc);
        bind(e, back);
        release(e);
        pop(e, 2);
        push_in(e, true, registers[2], STACK_NUM, to);
        return true;
    }
    case PURE_OP_CLAMP: { /* the value, then its low and high */
        if (h < 3) return false;
        unsigned stencil = ST_NUM_CLAMP, to;
        uint8_t registers[4] = {(uint8_t)in_register(e, h - 3, true), 0, 0, 0};
        registers[1] = (uint8_t)in_register(e, h - 2, true);
        registers[2] = (uint8_t)in_register(e, h - 1, true);
        registers[3] = (uint8_t)result_in(e, pc, true, 3, &stencil, registers, 7, &to);
        place(e, stencil, registers, NULL, 0, pc);
        release(e);
        pop(e, 3);
        push_in(e, true, registers[3], STACK_NUM, to);
        return true;
    }
    case PURE_OP_NEG: case PURE_OP_NOT: case PURE_OP_FLOOR: case PURE_OP_I64_FROM: case PURE_OP_NUM_FROM: {
        bool from = op->op == PURE_OP_NUM_FROM, to = op->op != PURE_OP_I64_FROM; /* the operand an i64; the result a number */
        if (!h) return false;
        unsigned stencil = op->op == PURE_OP_NEG ? ST_NUM_NEG : op->op == PURE_OP_NOT ? ST_NUM_NOT : op->op == PURE_OP_FLOOR ? ST_NUM_FLOOR :
                           from ? ST_NUM_FROM : ST_I64_FROM, in;
        uint8_t registers[2] = {(uint8_t)in_register(e, h - 1, !from), 0};
        registers[1] = (uint8_t)result_in(e, pc, to, 1, &stencil, registers, to == !from, &in);
        place(e, stencil, registers, NULL, 0, pc);
        release(e);
        pop(e, 1);
        push_in(e, to, registers[1], m->pushed[pc], in);
        return true;
    }
    default: return false;
    }
}

/* The JZ that takes the value of the instruction at pc straight from it, or 0: the instruction a relation of two
 * numbers or of two i64s, an AND, an OR, or a NOT; between it and the JZ nothing but NOTs (*nots: how many NOTs the
 * value goes through, the instruction's own among them); none of them a place another way comes to; all before
 * `end`, the block's (a loop's block ends with nothing on the stack, so no value passes its end). An instruction whose
 * value the verifier knows is none: its value is a constant, with no code. */
static uint32_t taken_by(const Emit *e, uint32_t pc, uint32_t end, unsigned *nots) {
    const PureOp *code = e->m->code;
    uint32_t at = pc + 1;
    switch (code[pc].op) {
    case PURE_OP_LT: case PURE_OP_LE: case PURE_OP_GT: case PURE_OP_GE: case PURE_OP_EQ: case PURE_OP_NE: case PURE_OP_I64_COMPARE:
    case PURE_OP_AND: case PURE_OP_OR: case PURE_OP_NOT: break;
    default: return 0;
    }
    if (pure_known_is(e->m, pc)) return 0;
    *nots = code[pc].op == PURE_OP_NOT;
    for (; at < end && !e->joins[at]; ++at, ++*nots) {
        if (code[at].op == PURE_OP_JZ) return at;
        if (code[at].op != PURE_OP_NOT) break;
    }
    return 0;
}

/* The instruction at pc and the JZ that takes its value (taken_by), in one stencil: the branch to `to` when the value
 * is 0 (the library's UNLESS_), or, the NOTs odd, when its NOT is (IF_). The stencil is the C of the instruction's
 * meaning and of JZ's: nothing here turns a relation round. An i64's right operand that is a small constant, or 0 where
 * the relation is equal or not, is the stencil's. The operands come off the stack, their registers theirs until the
 * branch; what is under them is in its slots before it, as before any branch. aside: the label of the JZ's body where
 * that is set aside: the branch goes there when the JZ would run into it, by the stencil of the other sense, and the
 * stack stays as it is (the way to the JZ's own place is run into). */
static void branch_on(Emit *e, uint32_t pc, unsigned nots, uint32_t to, uint32_t label, uint32_t aside) {
#define BOTH(name) {ST_UNLESS_##name, ST_IF_##name}
    static const uint16_t numbers[PURE_OP_COUNT][2] = {
        [PURE_OP_LT] = BOTH(NUM_LT), [PURE_OP_LE] = BOTH(NUM_LE), [PURE_OP_GT] = BOTH(NUM_GT), [PURE_OP_GE] = BOTH(NUM_GE),
        [PURE_OP_EQ] = BOTH(NUM_EQ), [PURE_OP_NE] = BOTH(NUM_NE), [PURE_OP_AND] = BOTH(NUM_AND), [PURE_OP_OR] = BOTH(NUM_OR),
        [PURE_OP_NOT] = {ST_IF_ZERO_NUM, ST_IF_NUM}}; /* (of a number as it is: its own NOT is among the NOTs counted) */
    static const uint16_t related[][3][2] = { /* of two registers; of one and a small constant; of one and 0 (equal or not) */
        [PURE_LESS] = {BOTH(LT), BOTH(LT_SMALL)}, [PURE_LESS_EQUAL] = {BOTH(LE), BOTH(LE_SMALL)},
        [PURE_GREATER] = {BOTH(GT), BOTH(GT_SMALL)}, [PURE_GREATER_EQUAL] = {BOTH(GE), BOTH(GE_SMALL)},
        [PURE_EQUAL] = {BOTH(EQ), BOTH(EQ_SMALL), BOTH(EQ_ZERO)}, [PURE_NOT_EQUAL] = {BOTH(NE), BOTH(NE_SMALL), BOTH(NE_ZERO)}};
#undef BOTH
    const PureOp *op = &e->m->code[pc];
    bool integers = op->op == PURE_OP_I64_COMPARE;
    unsigned h = e->height, takes = op->op == PURE_OP_NOT ? 1 : 2;
    const uint16_t *stencil = integers ? related[op->arg][0] : numbers[op->op];
    const Value *right = &e->stack[h - 1];
    int64_t constant = right->bits;
    const int64_t *constants = NULL;
    uint8_t registers[2] = {(uint8_t)in_register(e, h - takes, !integers), 0};
    if (integers && right->where == IN_CONST && !constant && op->arg >= PURE_EQUAL) stencil = related[op->arg][2];
    else if (integers && right->where == IN_CONST && stencil_takes(&stencils[related[op->arg][1][0]], 0, constant))
        stencil = related[op->arg][1], constants = &constant; /* (the two of a relation have one hole: they are one comparison's) */
    else if (takes == 2) registers[1] = (uint8_t)in_register(e, h - 1, !integers);
    Value taken[2] = {e->stack[h - takes], e->stack[h - 1]};
    e->height = h - takes;
    if (aside) place(e, stencil[!(nots & 1)], registers, constants, aside, pc);
    else branch_by(e, stencil, nots & 1, registers, constants, to, label, pc);
    release(e);
    for (unsigned k = 0; k < takes; ++k) free_value(e, &taken[k]);
}

/* A branch at pc to an instruction's number, noted to be held to its block and loop (emit_block's end). */
static bool note_jump(Emit *e, uint32_t pc, uint32_t to, uint32_t block, const Open *open, unsigned depth, uint32_t end) {
    if (!room_for((void **)&e->jumps, &e->jump_room, e->jump_count + 1, sizeof(*e->jumps))) return false;
    e->jumps[e->jump_count++] = (Jump){pc, to, block, depth ? open[depth - 1].serial : 0, depth ? open[depth - 1].end : end};
    return true;
}

static void emit_block(Emit *e, PureBlock block, unsigned how, uint32_t rise, uint32_t ret);

/* A JZ's body, the instructions from `from` up to `to`, set aside where it is one its way leaves the function by: it
 * ends in the function's RETURN, no way comes into it but from the JZ, and it has no JZ within (its way would go past
 * the body; after a JMP or a BREAK comes a place a way comes into, the verifier refusing an instruction none reaches),
 * no LOOP (its rounds are code made at the loop's depth among the frame's loops, which a body set aside does not
 * carry; a walk's rounds are steps, which read the depth the runtime has) and no call. Its label, the emitter to be
 * noted in it when the branch to it is placed (noted: the JZ's operands are off the stack then); 0: it stays where it
 * is. far: the code's length at which the block's first body that waits is far from its branch, set where this is
 * that body. */
static uint32_t set_aside(Emit *e, uint32_t from, uint32_t to, size_t *far) {
    const PureOp *code = e->m->code;
    if (code[to - 1].op != PURE_OP_RETURN) return 0;
    for (uint32_t pc = from; pc < to; ++pc)
        if (e->joins[pc] || code[pc].op == PURE_OP_JZ || code[pc].op == PURE_OP_LOOP || code[pc].op == PURE_OP_CALL) return 0;
    if (!room_from((void **)&e->asides, &e->aside_room, e->aside_count + 1, sizeof(*e->asides), FEW)) {
        e->failed = true;
        return 0;
    }
    uint32_t label = new_label(e);
    if (*far == SIZE_MAX) *far = e->count + ASIDE_FAR;
    e->asides[e->aside_count++] = (Aside){.from = from, .to = to, .label = label};
    return label;
}

/* What the emitter knows where it stands, noted, its stack after those of the `before` bodies that wait; and the
 * emitter as it stood where that was noted. */
static void noted(Emit *e, Aside *a, size_t before) {
    a->keeping = e->keeping, a->synced = e->synced, a->height = e->height, a->rounds_from = e->rounds_from, a->live = e->live;
    a->used_x = e->used_x, a->used_d = e->used_d, a->lent_x = e->lent_x, a->lent_d = e->lent_d;
    a->at = before ? e->asides[before - 1].at + e->asides[before - 1].height : 0;
    if (!e->height) return;
    if (!room_for((void **)&e->set, &e->set_room, a->at + e->height, sizeof(*e->set))) {
        e->failed = true, a->height = 0;
        return;
    }
    memcpy(e->set + a->at, e->stack, e->height * sizeof(*e->set));
}

static void as_noted(Emit *e, const Aside *a) {
    e->keeping = a->keeping, e->synced = a->synced, e->height = a->height, e->rounds_from = a->rounds_from, e->live = a->live;
    e->used_x = a->used_x, e->used_d = a->used_d, e->lent_x = a->lent_x, e->lent_d = a->lent_d;
    if (a->height) memcpy(e->stack, e->set + a->at, a->height * sizeof(*e->stack));
}

/* The code of the bodies set aside since the `first`: each from what its branch left, the emitter then as it stood
 * there, and after them as it stands now. */
static void put_asides(Emit *e, size_t first, unsigned how, uint32_t rise, uint32_t ret) {
    if (first == e->aside_count) return; /* (none waits: a block's end comes here whether or not one does) */
    Aside now;
    noted(e, &now, e->aside_count);
    for (size_t k = first; k < e->aside_count && !e->failed; ++k) { /* (a body set aside sets none aside: it has no JZ) */
        const Aside *a = &e->asides[k];
        as_noted(e, a);
        bind(e, a->label);
        emit_block(e, (PureBlock){a->from, a->to - a->from}, how | BLOCK_ASIDE, rise, ret);
    }
    e->aside_count = first;
    as_noted(e, &now);
}

/* The CALL at pc with its function's body written in where it stands, if the function fits (fits) and the place has
 * room for it; false: the call goes to the function's own code. What the executor's call does that a program can
 * tell is done here in the same order: the function's instructions counted as work, or the fault WORK at the CALL; what
 * its frame counts held against the event's room (with what the bodies this one is within count), or the fault MEMORY at
 * the CALL, and nothing added, since the body has no step that reads the count. No frame is opened: the arguments are
 * the top of the caller's stack as they are, and the body's stack goes on from them; its locals are registers lent
 * from the values' while its code is made, each 0 as it begins. A local the function's first instructions store an
 * argument in and nothing stores again is the register that argument is in: a kept local's of the caller as it was
 * read (the body cannot write that local), or the value's own, which is the local's from there. The room, asked once
 * where the outermost call is, for all that is written in within it: the instructions (with what is written in
 * already, the module's count at most), the stack's slots, the registers (VALUES_X and VALUES_D stay the values'). */
static bool write_in(Emit *e, uint32_t pc, uint32_t function) {
    const PureModule *m = e->m;
    if (!fits(e, function)) return false;
    const PureFunction *f = &m->function[function];
    const Inner *in = &e->inner[function];
    unsigned h = e->height, base = h - f->params, lead = 0;
    unsigned lends[2] = {(unsigned)__builtin_popcountll(in->x & ~in->once) + in->nest_x, (unsigned)__builtin_popcountll(in->d & ~in->once) + in->nest_d};
    uint16_t mine[2] = {0, 0};
    uint32_t end = f->code.start + f->code.length;
    size_t counted = frame_counts(f);
    bool room = h >= f->params;
    for (; room && lead < f->params; ++lead) { /* the locals that are their arguments' registers */
        const PureOp *store = &m->code[f->code.start + lead];
        unsigned slot = store->arg & 0xFF;
        if (store->op != PURE_OP_LOCAL_STORE || !(in->once >> slot & 1)) break;
        const Value *v = &e->stack[h - 1 - lead];
        bool number = in->d >> slot & 1;
        if (!(v->local && v->where == (number ? IN_D : IN_X))) ++lends[number];
    }
    room = room && e->written + in->total <= m->code_count && base + in->high <= e->roof &&
           (unsigned)__builtin_popcount(X_POOL & ~e->lent_x) >= lends[0] + VALUES_X && (unsigned)__builtin_popcount(D_POOL & ~e->lent_d) >= lends[1] + VALUES_D;
    if (!room) return false;
    uint8_t work[2] = {X_APP, X_BUDGET};
    charge_work(e, f->code.length, pc);
    e->spending = (uint32_t)counted;
    place_with(e, ST_CALL_ROOM, work, (int64_t)(e->counted + counted), pc);
    e->spending = 0;
    if (!room_for((void **)&e->kepts, &e->kept_room, e->kept_count + 1, sizeof(*e->kepts)) ||
        !room_for((void **)&e->labels, &e->label_room, e->label_count + f->code.length + 1, sizeof(*e->labels))) {
        e->failed = true;
        return true;
    }
    Kept kept = {.all = in->x | in->d, .d = in->d};
    for (unsigned k = 0; k < f->params; ++k) { /* an argument is what the function takes, where the code before left it unsaid (a call's result in its slot) */
        unsigned type = m->signature_type[f->first + k];
        e->stack[base + k].kind = type == PURE_RECORD_I64 ? STACK_I64 : type == PURE_RECORD_BOOL ? STACK_BOOL : STACK_NUM;
    }
    for (unsigned turn = 0; turn < 2; ++turn) /* an argument's register (held: the registers taken after are others); first those in one already */
        for (unsigned j = 0; j < lead; ++j) {
            unsigned slot = m->code[f->code.start + j].arg & 0xFF, at = h - 1 - j;
            bool number = in->d >> slot & 1;
            Value *v = &e->stack[at];
            if (v->where == (number ? IN_X : IN_D) || (v->where == IN_OP && number)) continue; /* (8 bytes of the other kind: its store moves them) */
            if ((v->where == (number ? IN_D : IN_X)) == !!turn) continue;
            kept.reg[slot] = (uint8_t)in_register(e, at, number);
            if (!v->local) mine[number] |= (uint16_t)(1u << kept.reg[slot]);
        }
    for (uint64_t rest = in->x | in->d; rest; rest &= rest - 1) { /* the others: a register of the pool's, 0 in it */
        unsigned slot = (unsigned)__builtin_ctzll(rest), j = 0;
        bool number = in->d >> slot & 1, stored = false;
        for (; j < lead && !stored; ++j) stored = (m->code[f->code.start + j].arg & 0xFF) == slot;
        if (stored) { /* (one its first instructions store: a register unless it has its argument's; no 0, the store comes first) */
            const Value *v = &e->stack[h - j];
            if (!(v->where == (number ? IN_X : IN_D) || (v->where == IN_OP && number))) continue;
        }
        kept.reg[slot] = (uint8_t)take(e, number);
        *(number ? &e->used_d : &e->used_x) &= (uint16_t)~(1u << kept.reg[slot]); /* (a local's, no value's) */
        *(number ? &e->lent_d : &e->lent_x) |= (uint16_t)(1u << kept.reg[slot]);
        mine[number] |= (uint16_t)(1u << kept.reg[slot]);
        if (stored) continue;
        if (number) set_number(e, kept.reg[slot], 0);
        else set_bits(e, kept.reg[slot], 0);
    }
    release(e);
    e->lent_x |= mine[0], e->lent_d |= mine[1];
    /* The body: its instructions' labels are its own, its locals the registers above, its stack from `base`. */
    uint32_t keeping = e->keeping, kept_end = e->kept_end, shift = e->shift, floor = e->floor, first = (uint32_t)e->label_count;
    uint64_t was = e->counted;
    for (uint32_t k = 0; k <= f->code.length; ++k) e->labels[e->label_count++] = -1;
    e->kepts[e->kept_count] = kept;
    e->keeping = (uint32_t)++e->kept_count, e->kept_end = end, e->shift = first - f->code.start, e->floor = base, e->counted += counted;
    e->written += f->code.length, ++e->within;
    emit_block(e, f->code, BLOCK_WRITTEN, base, first + f->code.length);
    --e->within, --e->kept_count;
    e->keeping = keeping, e->kept_end = kept_end, e->shift = shift, e->floor = floor, e->counted = was;
    e->lent_x &= (uint16_t)~mine[0], e->lent_d &= (uint16_t)~mine[1];
    return true;
}

/* A block's code from where the emitter stands: its instructions, then its end (out, with STEP_NEXT). how: a function's
 * own (a RETURN is its; it is entered by a CALL, the frame's stack and locals the call's), or a function's body written
 * in where a call of it is (write_in): its stack begins `rise` up the caller's, its code is run into from the call's,
 * a RETURN leaves its result where its arguments began and goes to the body's end (the label ret), and what follows the
 * call runs on from there. With BLOCK_ASIDE: a body of such a block that was set aside (put_asides): it is come to by
 * its branch alone, the emitter as it stood there, and has no end of its own. */
static void emit_block(Emit *e, PureBlock block, unsigned how, uint32_t rise, uint32_t ret) {
    const PureModule *m = e->m;
    bool aside = how & BLOCK_ASIDE, function = (how & ~BLOCK_ASIDE) == BLOCK_FUNCTION, written = (how & ~BLOCK_ASIDE) == BLOCK_WRITTEN;
    size_t first_aside = e->aside_count, far = SIZE_MAX; /* (far: set_aside's) */
    uint32_t end = block.start + block.length, serial = ++e->blocks, done = written ? ret : new_label(e);
    uint32_t frame_at = function && !aside ? block.start : UINT32_MAX; /* where a function's own code reads its frame: not where a body of it set aside begins */
    uint32_t below = how == BLOCK_ENTRY ? m->height[block.start] : 0;
    Open *open = e->open;
    unsigned depth = 0;
    size_t first_jump = e->jump_count;
    int synced = e->synced;
    bool apart = !written && !aside; /* the code here is entered from elsewhere alone (not run into from the instruction before) */
    for (uint32_t pc = block.start; pc <= end && !e->failed;) {
        if (depth && pc == open[depth - 1].end && !apart) settle(e);
        while (depth && pc == open[depth - 1].end) { /* a loop's block ran: again, or on (an inner loop's first) */
            const Open *loop = &open[--depth];
            bind(e, loop->iterate);
            if (loop->own) {
                /* A count's round as the executor's iterate makes it: the arena as the loop began; the round counted,
                 * and past the last the loop closed; the round's work counted, or the fault, at the LOOP; the loop's
                 * value in its local. The arena is left as it is where no call made in the block may have left it
                 * higher (Emit's calls: the code's own instructions do not write it). Where the rounds left are
                 * X_ROUNDS', a round is one less of them and its value the one before and 1, and nothing is read of
                 * the loop's place (the depth'th of this frame's); else both are read there (count, k and low). A
                 * region ends where its loop is closed: the app's count of work is the count again. */
                bool quiet = e->calls == loop->calls, placed = !quiet || CHECKING;
                uint8_t at = (uint8_t)take(e, false), frame[2] = {X_FRAME, at}, rounds[2] = {X_ROUNDS, X_ROUNDS}, back[2] = {at, X_ROUNDS};
                uint32_t closed = new_label(e);
                if (placed) loop_at(e, depth, at);
                if (!quiet) place(e, ST_ROUND_ARENA, frame, NULL, 0, 0);
                else arena_same(e, frame);
                place(e, ST_ROUND_LEFT, rounds, NULL, closed, 0);
                charge_work(e, loop->amount, loop->pc);
                unsigned own = m->code[loop->pc].arg & 0xFF, reg = 0;
                bool d, kept = loop->kept && kept_in(e, own, &d, &reg); /* (its local a register's: the round writes no memory) */
                if (!kept) reg = take(e, !loop->integer); /* else made in a register and stored (the code knows which local: the loop's place does not hold where it lies) */
                uint8_t local[2] = {X_LOCALS, (uint8_t)reg}, next[2] = {(uint8_t)reg, (uint8_t)reg};
                if (!kept) place_with(e, loop->integer ? ST_LOAD_AT : ST_LOAD_NUM_AT, local, own, 0);
                place(e, in_place(loop->integer || (kept && !d) ? ST_I64_NEXT : ST_NUM_NEXT), next, NULL, 0, 0); /* (a number's local kept as an integer: a whole number's) */
                if (!kept) {
                    place_with(e, loop->integer ? ST_STORE_AT : ST_STORE_NUM_AT, local, own, 0);
                    *(loop->integer ? &e->used_x : &e->used_d) &= (uint16_t)~(1u << reg);
                }
                branch(e, B, loop->body);
                bind(e, closed);
                if (loop->kept) { /* the locals its block kept in registers are memory's again, for what follows */
                    move_kept(e, loop->kept, e->kepts[loop->kept - 1].set, true);
                    e->keeping = 0, e->lent_x = e->lent_d = 0;
                }
                place(e, ST_LOOP_CLOSE, frame, NULL, 0, 0);
                if (loop->saved) { /* the rounds left are again those of the loop around it, or the caller's */
                    if (!placed) loop_at(e, depth, at);
                    place_with(e, ST_LOAD_AT, back, offsetof(Loop, k) / 8, 0);
                }
                if (e->rounds_from == depth + 1) e->rounds_from = 0;
                if (loop->region) work_out(e), e->live = false;
                e->used_x &= (uint16_t)~(1u << at);
            } else {
                /* (In a region it is a count's loop: a walk is in no region's block. The app's count, which the
                 * runtime's round counts on, is what X_LEFT says already: the code counts on X_LEFT in its own
                 * loops alone, and none lies within a loop the runtime goes round. The test builds hold it.) */
                work_after(e, e->live);
                put(e, MOV_X0_FRAME);
                call(e, V_ITERATE);
                forget(e);
                if (e->live) work_in(e);
                put(e, CBNZ_W0_OVER);
                branch(e, B, loop->body);
                put(e, cmp_w0(STEP_DONE));
                put(e, BEQ_OVER);
                branch(e, B, e->leave);
            }
            bind(e, loop->after);
            apart = true;
        }
        if (pc == end) break;
        const PureOp *op = &m->code[pc];
        uint32_t next = after(op, pc);
        if (depth && next > open[depth - 1].end) { e->failed = true; break; } /* (a fold's block past its loop's) */
        if (next > end || m->height[pc] < below) { e->failed = true; break; }
        /* Where the code is entered from elsewhere, every value is in its slot: those the code before left in
         * registers are written first. */
        uint32_t high = m->height[pc] - below + rise;
        Shape *met = e->joins[pc] ? shape_at(e, pc) : NULL;
        if (met) { /* a place ways left for with values on the stack: as its shape says, the way from above moved to it */
            const Shape *other = apart ? NULL : depart(e, pc, false);
            if (other) conform(e, other);
            arrive_as(e, met);
        } else if (written) { /* in a body written in a way leaves with values for a place that has a shape, or with none */
            if (apart && (!e->joins[pc] || high)) { /* (no way comes here: no code) */
                pc = next;
                continue;
            }
            if (apart) arrive(e, 0), e->synced = synced; /* (frame->sp is as the call found it: the body has no step) */
        } else {
            if (e->joins[pc] && !apart) settle(e);
            if (e->joins[pc] || apart) arrive(e, high);
        }
        if (e->exit_count && e->count - e->exit_from > 4096) put_exits(e, true); /* (a stencil's branch reaches 32 KB) */
        if (e->count > far) { /* the bodies set aside so far, before the first's branch is far: the way from above goes over them */
            uint32_t over = new_label(e);
            if (!apart) branch(e, B, over);
            put_asides(e, first_aside, how, rise, ret);
            bind(e, over);
            far = SIZE_MAX;
        }
        bind(e, pc + e->shift);
        if (pc == frame_at) read_frame(e, false);
        apart = false;
        e->where[pc][0] = serial, e->where[pc][1] = depth ? open[depth - 1].serial : 0;
        if (e->height != high) { e->failed = true; break; } /* the stack is as high as the verifier noted */
        unsigned nots = 0;
        uint32_t jz = taken_by(e, pc, end, &nots);
        if (jz) { /* its value is a JZ's at once: the two are one stencil, and the NOTs between have no code */
            if (!note_jump(e, jz, m->code[jz].arg, serial, open, depth, end)) { e->failed = true; break; }
            uint32_t body = set_aside(e, jz + 1, m->code[jz].arg, &far);
            branch_on(e, pc, nots, m->code[jz].arg, label_to(open, depth, end, done, m->code[jz].arg), body);
            if (body) noted(e, &e->asides[e->aside_count - 1], e->aside_count - 1);
            pc = body ? m->code[jz].arg : jz + 1; /* (its body set aside: what follows the body is run into from here) */
            continue;
        }
        switch (op->op) {
        case PURE_OP_JZ: { /* the top taken off; the branch if it is 0 as a number (the executor's top->num == 0) */
            if (!e->height) { e->failed = true; break; }
            static const uint16_t zero[2] = {ST_IF_NUM, ST_IF_ZERO_NUM};
            uint8_t condition = (uint8_t)in_register(e, e->height - 1, true);
            e->stack[--e->height].where = IN_SLOT; /* (off the stack; its register its own until the branch) */
            if (!note_jump(e, pc, op->arg, serial, open, depth, end)) { e->failed = true; break; }
            uint32_t body = set_aside(e, pc + 1, op->arg, &far);
            if (body) place(e, zero[0], &condition, NULL, body, pc); /* (to its body set aside, where the JZ would run into it) */
            else branch_by(e, zero, 1, &condition, NULL, op->arg, label_to(open, depth, end, done, op->arg), pc);
            release(e);
            e->used_d &= (uint16_t)~(1u << condition);
            if (body) noted(e, &e->asides[e->aside_count - 1], e->aside_count - 1), next = op->arg;
            break;
        }
        case PURE_OP_JMP: {
            uint32_t label = label_to(open, depth, end, done, op->arg);
            const Shape *other = depart(e, op->arg, label != op->arg);
            if (other) conform(e, other);
            if (!note_jump(e, pc, op->arg, serial, open, depth, end)) { e->failed = true; break; }
            branch(e, B, label_here(e, label, op->arg));
            apart = true;
            break;
        }
        case PURE_OP_LOOP: case PURE_OP_EACH: {
            uint32_t ends = pc + 1 + (op->arg >> 16);
            if (depth == m->nesting || written || ends > end) { e->failed = true; break; } /* (the room for them; one that ends past its block is none this knows, and nothing of it is read; one that ends past its loop's leaves a label unbound) */
            Open *loop = &open[depth];
            bool written;
            uint32_t amount = (op->arg >> 16) + 1;
            *loop = (Open){.end = ends, .serial = ++e->loops, .body = new_label(e), .iterate = new_label(e), .after = new_label(e), .pc = pc, .amount = amount,
                           .own = op->op == PURE_OP_LOOP && taking(ST_ROUND_WORK, amount, &written) != STENCIL_NONE && taking(ST_CHARGE, amount, &written) != STENCIL_NONE &&
                                  (!depth || taking(ST_OFFSET, (int64_t)(depth * sizeof(Loop)), &written) != STENCIL_NONE),
                           .integer = op->arg & PURE_LOOP_INTEGER};
            if (loop->own && e->height < 2) { e->failed = true; break; }
            if (loop->own) loop->kept = keep_locals(e, pc); /* (none where a loop is within it: no loop opens while one keeps) */
            if (loop->own) {
                bool writes;
                loop->region = loop_facts(e, pc + 1, ends, op->arg & 0xFF, &writes) && !e->live; /* (the outermost such loop's: those within are in it) */
                if (writes) { e->failed = true; break; } /* (its block stores its local: no module the loader takes) */
                for (unsigned k = 0; k < depth; ++k) loop->saved = loop->saved || open[k].own; /* its rounds left in X_ROUNDS: what that holds is kept where it is another loop's of this block, or may be a caller's */
                loop->saved = loop->saved || function;
            }
            ++depth;
            if (loop->own) {
                /* A count's loop opened as the executor's enter_loop opens it, in the code: its bounds off the stack
                 * (what is under them in its slots, frame->sp what is left: its block is come to again from its
                 * end); how many rounds they give, past its block where none, or the fault of a number's bound that
                 * is no whole number within 2^53; the first round's work counted, or the fault; then its place among
                 * the frame's loops (the depth'th) written, and its local the low bound. */
                bool d = !loop->integer;
                /* Bounds that are both constants give their rounds as the code is made: neither is asked whether it is
                 * a whole number, the high one is in no register, and how many is the code's constant. (Where they give
                 * no round, or are no whole numbers, the code is the other: it goes past the block, or faults.) */
                const Value *low = &e->stack[e->height - 2], *high = &e->stack[e->height - 1];
                uint64_t rounds = 0;
                if (low->where == IN_CONST && high->where == IN_CONST) {
                    double from, to;
                    memcpy(&from, &low->bits, sizeof(from)), memcpy(&to, &high->bits, sizeof(to));
                    if (!d) rounds = PURE_LOOP_COUNT(low->bits, high->bits);
                    else if (PURE_LOOP_WHOLE(from, to)) rounds = PURE_LOOP_COUNT_NUM(from, to);
                }
                uint8_t counted[3] = {(uint8_t)in_register(e, e->height - 2, d), rounds ? 0 : (uint8_t)in_register(e, e->height - 1, d), 0};
                Value bounds[2] = {e->stack[e->height - 2], e->stack[e->height - 1]};
                e->height -= 2;
                settle(e);
                uint8_t opened[4] = {X_FRAME, (uint8_t)take(e, false), 0, counted[0]}, local[2] = {X_LOCALS, counted[0]};
                bool held = !rounds; /* (the rounds in a register of the values' on their way: X_ROUNDS is another's until the work is counted) */
                if (held) opened[2] = counted[2] = (uint8_t)take(e, false);
                if (!rounds) place(e, d ? ST_LOOP_COUNT_NUM : ST_LOOP_COUNT, counted, NULL, loop->after, pc);
                if (rounds == 1) loop->region = false; /* (one round counts once: less than a region's two moves) */
                if (loop->region) work_in(e), e->live = true;
                charge_work(e, amount, pc);
                loop_at(e, depth - 1, opened[1]);
                { /* of its place the arena's mark alone, and what X_ROUNDS held; the rounds in X_ROUNDS */
                    uint8_t save[2] = {opened[1], X_ROUNDS}, mark[2] = {X_FRAME, opened[1]}, move[2] = {counted[2], X_ROUNDS};
                    if (loop->saved) place_with(e, ST_STORE_AT, save, offsetof(Loop, k) / 8, 0);
                    place(e, ST_LOOP_MARK, mark, NULL, 0, 0);
                    if (rounds) set_bits(e, X_ROUNDS, (int64_t)rounds);
                    else place(e, ST_MOVE, move, NULL, 0, 0);
                    if (function && !e->rounds_from) e->rounds_from = depth; /* (its number among the block's loops open, + 1) */
                }
                place(e, ST_LOOP_ENTER, opened, NULL, 0, 0);
                place_with(e, d ? ST_STORE_NUM_AT : ST_STORE_AT, local, op->arg & 0xFF, 0);
                release(e);
                e->used_x &= (uint16_t)~(1u << opened[1]);
                if (held) e->used_x &= (uint16_t)~(1u << opened[2]);
                free_value(e, &bounds[0]), free_value(e, &bounds[1]);
                loop->calls = e->calls;
            } else {
                settle(e);
                if (e->live) work_out(e); /* (its first round, or a walk's every round, is counted there) */
                put(e, MOV_X0_FRAME);
                put(e, movz_w(1, pc));
                call(e, op->op == PURE_OP_LOOP ? V_LOOP : V_EACH);
                forget(e);
                if (e->live) work_in(e);
                put(e, 0x340000A0); /* cbz w0, .+20: its block */
                put(e, cmp_w0(STEP_SKIP));
                put(e, BEQ_OVER);
                branch(e, B, e->leave);
                branch(e, B, loop->after); /* none to run: past its block */
            }
            if (loop->kept) { /* its block's locals into their registers, which are no value's until the loop is closed */
                const Kept *k = &e->kepts[loop->kept - 1];
                e->keeping = loop->kept, e->kept_end = ends;
                for (unsigned slot = 0; slot < PURE_MODULE_LOCALS; ++slot)
                    if (k->all >> slot & 1) *(k->d >> slot & 1 ? &e->lent_d : &e->lent_x) |= (uint16_t)(1u << k->reg[slot]);
                for (unsigned i = 0; i < k->lists; ++i) e->lent_x |= (uint16_t)(1u << k->cells[i]);
                if (k->bytes) e->lent_x |= (uint16_t)(1u << k->where | 1u << k->size);
                move_kept(e, loop->kept, k->all & ~k->fresh, false);
            }
            bind(e, loop->body);
            apart = true; /* (its block, and what follows it, begin with the stack less the bounds it took) */
            break;
        }
        case PURE_OP_BREAK:
            if (!depth || written) { e->failed = true; break; }
            settle(e);
            if (e->keeping) move_kept(e, e->keeping, e->kepts[e->keeping - 1].set, true); /* (as where the loop is closed) */
            if (open[depth - 1].own) {
                /* The code's own loop, closed as the executor's leave_loop closes one: the arena as it began (left as
                 * it is where no call made in the block so far may have left it higher: what a round runs before a
                 * BREAK lies before it, branches going on alone); the rounds left those of the loop around it; and
                 * where the loop is a region, the app's count of work written. */
                const Open *loop = &open[depth - 1];
                bool quiet = e->calls == loop->calls;
                uint8_t frame[2] = {X_FRAME, (uint8_t)take(e, false)}, back[2] = {frame[1], X_ROUNDS};
                if (!quiet || loop->saved || CHECKING) loop_at(e, depth - 1, frame[1]);
                if (!quiet) place(e, ST_ROUND_ARENA, frame, NULL, 0, 0);
                else arena_same(e, frame);
                place(e, ST_LOOP_CLOSE, frame, NULL, 0, 0);
                if (loop->saved) place_with(e, ST_LOAD_AT, back, offsetof(Loop, k) / 8, 0);
                if (loop->region) work_out(e);
                e->used_x &= (uint16_t)~(1u << frame[1]);
            } else {
                work_before(e, e->live);
                put(e, MOV_X0_FRAME);
                call(e, V_BREAK);
                work_after(e, e->live);
            }
            branch(e, B, open[depth - 1].after);
            apart = true;
            break;
        case PURE_OP_CALL: {
            if (op->arg >= m->functions || !m->function[op->arg].code.length) { e->failed = true; break; }
            if (write_in(e, pc, op->arg)) break; /* its body's code is here: what follows runs on from it */
            if (written) { e->failed = true; break; } /* (fits counted what the calls within a body take: each has its room) */
            settle(e);
            if (e->keeping) move_kept(e, e->keeping, e->kepts[e->keeping - 1].set, true); /* (as around a step: a call keeps none of their registers) */
            if (!e->called[op->arg]) e->called[op->arg] = 1; /* (the function's own code is to be made) */
            if (e->live) work_out(e); /* (the call counts its function's instructions on the app's count, and the function's code begins with that the count) */
            put(e, MOV_X0_FRAME);
            put(e, movz_w(1, pc + 1));
            put(e, add_x_sp(2, TOP_AT));
            call(e, V_CALL);
            leave_unless_next(e, true);
            branch(e, B, m->function[op->arg].code.start);
            ++e->calls;
            /* Where its RETURN comes back: the frame's stack and locals are the caller's again, then what follows. */
            uint32_t on = label_to(open, depth, end, done, pc + 1);
            e->sites[pc + 1] = (uint32_t)e->count;
            forget(e); /* (the test builds: a block's kept locals are read again below, and no value was in a register) */
            read_frame(e, false);
            if (e->live) work_in(e);
            if (e->keeping) move_kept(e, e->keeping, e->kepts[e->keeping - 1].all, false);
            if (on != pc + 1) branch(e, B, on);
            apart = true;
            break;
        }
        case PURE_OP_RETURN:
            if (written) { /* its result where its arguments began; then the body's end, a place its returns meet */
                unsigned results = op->arg < m->functions ? m->function[op->arg].results : 0, from = e->height - results;
                if (e->height < rise + results) { e->failed = true; break; }
                for (unsigned slot = rise; slot < from; ++slot) free_value(e, &e->stack[slot]);
                memmove(&e->stack[rise], &e->stack[from], results * sizeof(*e->stack));
                e->height = rise + results;
                if (pc + 1 == end && !aside && e->aside_count == first_aside && !shape_at(e, ret)) { /* the one way to the end: the stack as it is, but that the body's locals' registers are let go there */
                    for (unsigned slot = rise; slot < e->height; ++slot) {
                        Value *v = &e->stack[slot];
                        if (v->where == IN_OP) ripen(e, v, -1);
                        else if (v->local) apart_from(e, v);
                    }
                    break;
                }
                const Shape *other = depart(e, ret, false);
                if (other) conform(e, other);
                if (pc + 1 != end || aside) branch(e, B, ret), apart = true;
                break;
            }
            if (!function) { e->failed = true; break; }
            settle(e);
            if (e->rounds_from) { /* (from within loops whose rounds are X_ROUNDS': the caller's again, from the outermost one's place) */
                uint8_t back[2] = {(uint8_t)take(e, false), X_ROUNDS};
                loop_at(e, e->rounds_from - 1, back[0]);
                place_with(e, ST_LOAD_AT, back, offsetof(Loop, k) / 8, 0);
                e->used_x &= (uint16_t)~(1u << back[0]);
            }
            if (e->live) work_out(e); /* (and from within a region: the app's count is the count where the call comes back) */
            put(e, MOV_X0_FRAME);
            put(e, add_x_sp(1, TOP_AT));
            call(e, V_RETURN);
            leave_unless_next(e, true);
            put(e, 0xD61F0020); /* br x1 */
            apart = true;
            break;
        default: /* its own code, or a step (a fold's block, and an ITEM_GET joined to its FIND, are within it: next is past them) */
            if (emit_own(e, pc, below)) break;
            if (written) e->failed = true; /* (fits read it as one that has code of its own) */
            else emit_step(e, pc, next, below);
            break;
        }
        pc = next;
    }
    if (aside) { /* (it left by its RETURN: nothing runs on from it) */
    } else if (written) { /* the body's end: the stack as its returns left it (their shape, where they came with a value) */
        if (e->aside_count > first_aside) { /* the bodies set aside, the way that ran through the others going over them */
            if (!apart) branch(e, B, ret), apart = true;
            put_asides(e, first_aside, how, rise, ret);
        }
        Shape *met = shape_at(e, ret);
        if (met) arrive_as(e, met);
        else if (apart) arrive(e, 0), e->synced = synced; /* (each came with no value: none is under the body either) */
        bind(e, ret);
    } else {
        if (!apart) settle(e);
        bind(e, done);
        put(e, movz_w(0, STEP_NEXT));
        branch(e, B, e->leave);
        put_asides(e, first_aside, how, 0, 0);
        put_exits(e, false);
        put_slows(e);
        put_constants(e);
    }
    /* Each branch stays where it is: to where its own loop's block ends (the block's, in no loop), or to an instruction
     * of that block that is in no loop within it. */
    for (size_t i = first_jump; i < e->jump_count && !e->failed; ++i) {
        const Jump *j = &e->jumps[i];
        if (j->to <= j->pc || j->to > j->limit) e->failed = true;
        else if (j->to < j->limit && (e->where[j->to][0] != j->block || e->where[j->to][1] != j->loop)) e->failed = true;
    }
    if (written) e->jump_count = first_jump; /* (the function may be written in again: its instructions' places are this body's alone) */
}

/* A block's code as run_compiled calls it: the machine's frame, then the block. */
static void emit_entry(Emit *e, PureBlock block) {
    put(e, 0xA9B97BFD); /* stp x29, x30, [sp, #-112]! */
    put(e, 0x910003FD); /* mov x29, sp */
    put(e, 0xA90153F3); /* stp x19, x20, [sp, #16] */
    put(e, 0xA9025BF5); /* stp x21, x22, [sp, #32] */
    put(e, 0xA90363F7); /* stp x23, x24, [sp, #48] */
    put(e, 0xA9046BF9); /* stp x25, x26, [sp, #64] */
    if (e->counting) put(e, 0xA90573FB); /* stp x27, x28, [sp, #80] */
    put(e, 0xF90033FF); /* str xzr, [sp, #96]: no call open */
    put(e, 0xAA0003F3); /* mov x19, x0 */
    if (e->m->nesting > PURE_MODULE_NESTING) { /* its loops in the app's room, as the executor that calls keeps them */
        put(e, MOV_X0_FRAME);
        call(e, V_OPEN);
        leave_unless_next(e, true);
    }
    read_frame(e, true);
    e->roof = PURE_MODULE_STACK - e->m->height[block.start];
    emit_block(e, block, BLOCK_ENTRY, 0, 0);
}

struct PureJit *pure_emit_make(const PureModule *m) {
    if (!m->height || !m->code_count) return NULL;
    _Static_assert(TOP_AT == 96 && FRAME_BYTES == 112, "the words of the entry and the way out are written for this frame");
    _Static_assert(sizeof(Slot) % 8 == 0 && offsetof(Slot, num) == 0 && offsetof(Frame, sp) % 8 == 0 && offsetof(Frame, stack) % 8 == 0 &&
                   offsetof(Frame, values) % 8 == 0 && offsetof(Frame, ev) % 8 == 0 && offsetof(Event, locals) % 8 == 0 &&
                   sizeof(PureValue) == 8 && PURE_MODULE_STACK * sizeof(Slot) / 8 <= 4096 && sizeof(((Frame *)0)->sp) == 8 &&
                   offsetof(Frame, kind) % 4 == 0 && offsetof(Frame, fault_pc) % 4 == 0 && sizeof(((Frame *)0)->kind) == 4 &&
                   offsetof(Frame, app) % 8 == 0 && offsetof(PureApp, lists) % 8 == 0 && offsetof(PureApp, lists) / 8 < 4096 &&
                   offsetof(Frame, loops) % 8 == 0 && offsetof(PureApp, payload.data) % 8 == 0 && offsetof(PureApp, arguments.data) % 8 == 0 &&
                   offsetof(PureApp, payload.data) / 8 < 4096 && offsetof(PureApp, arguments.data) / 8 < 4096 && PURE_MESSAGE_FIELDS * 8 <= 4096 &&
                   (offsetof(Slot, bytes) + offsetof(PureBytes, owner)) % 2 == 0 && sizeof(((PureBytes *)0)->owner) == 2 &&
                   offsetof(PureApp, held) > 0 && offsetof(PureApp, held) % 8 == 0 && offsetof(PureApp, held) + sizeof(((PureApp *)0)->held) <= 4096 &&
                   sizeof(((PureApp *)0)->held[0]) % 8 == 0 && offsetof(__typeof__(((PureApp *)0)->held[0]), size) % 8 == 0 &&
                   (offsetof(Slot, bytes) + offsetof(PureBytes, length)) % 8 == 0 && sizeof(((PureBytes *)0)->length) == 8 && PURE_MODULE_HELD <= 256 &&
                   offsetof(Slot, bytes) > 0 && PURE_MODULE_STACK * sizeof(Slot) <= 4096 && offsetof(Loop, k) % 8 == 0 && sizeof(((Loop *)0)->k) == 8,
                   "the frame is read and written by 8 bytes at places a stencil's constant holds");
    static const uintptr_t helpers[VENEERS] = {
        [V_LOOP] = (uintptr_t)pure_run_loop, [V_EACH] = (uintptr_t)pure_run_each,
        [V_ITERATE] = (uintptr_t)pure_run_iterate, [V_BREAK] = (uintptr_t)pure_run_break, [V_OPEN] = (uintptr_t)pure_emit_open,
        [V_CALL] = (uintptr_t)pure_emit_call, [V_RETURN] = (uintptr_t)pure_emit_return, [V_UNWIND] = (uintptr_t)pure_emit_unwind,
#ifdef PURE_STACK_TEST
        [V_NOTED] = (uintptr_t)pure_emit_noted,
#endif
    };
    Emit *e = calloc(1, sizeof(*e));
    struct PureJit *jit = calloc(1, sizeof(*jit));
    struct { uint32_t start, word, length; } *entries = NULL; /* each block run enters: where it starts, its code, its length */
    size_t entry_count = 0;
    uint32_t folds = 0, first_fold = 0, last_fold = 0;
    bool ok = e && jit;
    if (ok) {
        e->m = m;
        e->open = malloc(((size_t)m->nesting + 1) * sizeof(*e->open));
        e->where = calloc(m->code_count, sizeof(*e->where));
        e->sites = calloc((size_t)m->code_count + 2, sizeof(*e->sites));
        e->joins = calloc((size_t)m->code_count + 1, 1);
        e->inner = calloc((size_t)m->functions + 1, sizeof(*e->inner));
        e->called = calloc((size_t)m->functions + 1, 1);
        e->label_count = e->label_room = (size_t)m->code_count + 1;
        e->labels = malloc(e->label_room * sizeof(*e->labels));
        ok = e->open && e->where && e->sites && e->joins && e->labels && e->inner && e->called;
    }
    if (ok) {
        for (size_t i = 0; i < e->label_count; ++i) e->labels[i] = -1;
        for (uint32_t pc = 0; pc < m->code_count; ++pc) { /* where two ways meet: a branch's target; and the folds with a block */
            unsigned op = m->code[pc].op;
            if ((op == PURE_OP_JZ || op == PURE_OP_JMP) && m->code[pc].arg <= m->code_count) e->joins[m->code[pc].arg] = 1;
            else if (op == PURE_OP_FOLD && m->code[pc].arg >> 16) first_fold = folds++ ? first_fold : pc, last_fold = pc;
            else if (op == PURE_OP_LOOP) e->counting = true; /* (a loop's rounds and its region are the two registers') */
        }
        entries = malloc(((size_t)m->handlers + m->views + folds + 1) * sizeof(*entries));
        ok = entries != NULL;
    }
    if (ok) {
        e->leave = new_label(e), e->quit = new_label(e), e->lost = new_label(e), e->lost_live = new_label(e), e->stop = new_label(e);
        for (unsigned v = 0; v < VENEERS; ++v) e->veneer[v] = new_label(e);
        /* The handlers' blocks, the views', the folds' (wherever a FOLD is), each entered by run; then the functions'. */
        for (uint32_t k = 0; k < m->handlers + m->views; ++k) {
            PureBlock block = k < m->handlers ? m->handler[k].code : m->view_code[k - m->handlers];
            if (!block.length) continue;
            /* What its FIELDs read: a handler's the message of its input, a view's the arguments given for it (argue). */
            uint32_t input = k < m->handlers ? m->handler[k].event + 1 : m->view_arguments[k - m->handlers];
            e->fields = input ? &m->field[m->input[input - 1].field_start] : NULL;
            e->given = (uint16_t)((k < m->handlers ? offsetof(PureApp, payload.data) : offsetof(PureApp, arguments.data)) / 8);
            entries[entry_count].start = block.start, entries[entry_count].word = (uint32_t)e->count, entries[entry_count++].length = block.length;
            emit_entry(e, block);
        }
        e->fields = NULL; /* (a fold's block and a function's: a FIELD there is a step) */
        for (uint32_t pc = first_fold; folds && pc <= last_fold; ++pc) {
            if (m->code[pc].op != PURE_OP_FOLD || !(m->code[pc].arg >> 16)) continue;
            PureBlock block = {pc + 1, m->code[pc].arg >> 16};
            if (block.length > m->code_count - block.start) e->failed = true;
            if (e->failed) break;
            entries[entry_count].start = block.start, entries[entry_count].word = (uint32_t)e->count, entries[entry_count++].length = block.length;
            emit_entry(e, block);
        }
        /* A function's own code is made where a call goes to it: not where every call of it has its body written in. */
        for (bool more = !e->failed; more;) {
            more = false;
            for (uint32_t f = 0; f < m->functions && !e->failed; ++f) {
                if (e->called[f] != 1) continue;
                e->called[f] = 2, e->roof = m->function[f].height, more = true;
                emit_block(e, m->function[f].code, BLOCK_FUNCTION, 0, 0);
            }
        }
        /* A fault's exits come here, the instruction in w1 and the fault in w2: written into the frame as the
         * executor's step writes them. Then the way out: w0 how it went; from within a region the app's count of work
         * written from X_LEFT first; the calls still open are closed. */
        for (unsigned live = 0; live <= e->counting; ++live) {
            bind(e, live ? e->lost_live : e->lost);
            put(e, str_w(2, X_FRAME, offsetof(Frame, kind)));
            put(e, str_w(1, X_FRAME, offsetof(Frame, fault_pc)));
            put(e, movz_w(0, STEP_FAULT));
            if (e->counting && !live) branch(e, B, e->leave);
        }
        if (e->counting) {
            bind(e, e->quit);
            work_out(e);
        }
        bind(e, e->leave);
        if (m->functions) {
            put(e, ldr_x(9, 31, TOP_AT));
            put(e, 0xB40000C9); /* cbz x9, .+24 */
            put(e, 0x2A0003F4); /* mov w20, w0 */
            put(e, MOV_X0_FRAME);
            put(e, add_x_sp(1, TOP_AT));
            call(e, V_UNWIND);
            put(e, 0x2A1403E0); /* mov w0, w20 */
        }
        put(e, 0xA94153F3); /* ldp x19, x20, [sp, #16] */
        put(e, 0xA9425BF5); /* ldp x21, x22, [sp, #32] */
        put(e, 0xA94363F7); /* ldp x23, x24, [sp, #48] */
        put(e, 0xA9446BF9); /* ldp x25, x26, [sp, #64] */
        if (e->counting) put(e, 0xA94573FB); /* ldp x27, x28, [sp, #80] */
        put(e, 0xA8C77BFD); /* ldp x29, x30, [sp], #112 */
        put(e, 0xD65F03C0); /* ret */
        if (CHECKING) { /* (the test builds: where a hold of theirs on the code fails, the process stops) */
            bind(e, e->stop);
            put(e, 0xD4200000 | 0x5E7 << 5); /* brk */
        }
        for (size_t k = 0; k < e->kept_count; ++k) { /* the readings asked for (read_again) */
            if (!e->kepts[k].read) continue;
            bind(e, e->kepts[k].read - 1);
            move_kept(e, (uint32_t)k + 1, e->kepts[k].all, false);
            put(e, 0xD65F03C0); /* ret */
        }
        /* The runtime's functions, each through its address here: the code may lie anywhere from them. */
        for (unsigned v = 0; v < VENEERS + PURE_OP_STEPS; ++v) { /* (the helpers, then the step of each kind of instruction called for) */
            bool helper = v < VENEERS;
            if (!helper && !e->stepped[v - VENEERS]) continue;
            uintptr_t to = helper ? helpers[v] : (uintptr_t)pure_step_as(v - VENEERS);
            bind(e, helper ? e->veneer[v] : e->stepped[v - VENEERS] - 1);
            put(e, 0x58000050); /* ldr x16, .+8 */
            put(e, 0xD61F0200); /* br x16 */
            put(e, (uint32_t)to);
            put(e, (uint32_t)((uint64_t)to >> 32));
        }
        for (size_t i = 0; i < e->fix_count && !e->failed; ++i) { /* each branch's field: its distance in words */
            const Fix *f = &e->fixes[i];
            int64_t to = e->labels[f->label], offset = to - (int64_t)f->at;
            int64_t reach = f->kind == STENCIL_B19 ? 1 << 18 : f->kind == STENCIL_B14 ? 1 << 13 : 1 << 25;
            if (to < 0 || offset < -reach || offset >= reach) e->failed = true;
            else if (f->kind == STENCIL_B19) e->words[f->at] |= ((uint32_t)offset & 0x7FFFF) << 5;
            else if (f->kind == STENCIL_B14) e->words[f->at] |= ((uint32_t)offset & 0x3FFF) << 5;
            else e->words[f->at] |= (uint32_t)offset & 0x3FFFFFF;
        }
        ok = !e->failed;
    }
    /* The code, then the sites, in one mapping: written, then to be run and read only. */
    size_t code_bytes = ok ? e->count * sizeof(uint32_t) : 0, site_bytes = ((size_t)m->code_count + 2) * sizeof(uint32_t);
    if (ok && (jit->by_start = calloc((size_t)m->code_count + 1, sizeof(*jit->by_start)))) {
        jit->size = (code_bytes + site_bytes + 4095) & ~(size_t)4095;
        jit->code_count = m->code_count;
        void *memory = mmap(NULL, jit->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory != MAP_FAILED) {
            jit->memory = memory;
            memcpy(memory, e->words, code_bytes);
            memcpy((unsigned char *)memory + code_bytes, e->sites, site_bytes);
            jit->sites = (const uint32_t *)((unsigned char *)memory + code_bytes);
            __builtin___clear_cache((char *)memory, (char *)memory + code_bytes);
            if (mprotect(memory, jit->size, PROT_READ | PROT_EXEC)) ok = false;
            for (size_t k = 0; ok && k < entry_count; ++k)
                if (entries[k].start < m->code_count)
                    jit->by_start[entries[k].start] = (struct PureEntry){entries[k].length,
                                                                         (PureCompiled)((uintptr_t)jit->memory + entries[k].word * sizeof(uint32_t))};
        } else
            ok = false;
    } else
        ok = false;
    if (e) free(e->words), free(e->labels), free(e->fixes), free(e->jumps), free(e->exits), free(e->constants), free(e->slows), free(e->shapes), free(e->asides), free(e->set), free(e->open), free(e->where), free(e->sites), free(e->joins), free(e->kepts), free(e->inner), free(e->called);
    free(e), free(entries);
    if (!ok) {
        pure_jit_free(jit);
        return NULL;
    }
    return jit;
}

#else

struct PureJit *pure_emit_make(const PureModule *m) {
    (void)m;
    return NULL;
}

#endif
