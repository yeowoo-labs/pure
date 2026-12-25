#ifndef PURE_MODULE_RUN_H
#define PURE_MODULE_RUN_H
/* How a block runs, shared by the executor (module.c) and the compiled code
 * (module-jit.c): their frame, and the steps the compiled code calls. Not a
 * public interface. */
#include "module.h"
#include "module-ops.h"
#include <math.h>
#include <string.h>

/* The runtime's own instructions, past a module's (no module holds one): what the load makes of a module's anchor
 * instructions by what their anchor is in (027's 4c: a cursor's in a text, an index's in a list; the same arguments),
 * and a kept list's lists' steps (027's stage 3). */
enum {
    PURE_OP_CUR_LOAD = PURE_OP_COUNT, PURE_OP_CUR_START, PURE_OP_CUR_END, PURE_OP_CUR_MOVE, PURE_OP_CUR_STORE,
    PURE_OP_CUR_COUNT, PURE_OP_CUR_AT, PURE_OP_INDEX_LOAD, PURE_OP_INDEX_STORE, PURE_OP_INDEX_MOVE, PURE_OP_INDEX_FIRST,
    PURE_OP_INDEX_LAST, PURE_OP_INDEX_NUM, PURE_OP_INDEX_AT,
    PURE_OP_KEPT_GET, PURE_OP_KEPT_SET, PURE_OP_KEPT_APPEND, PURE_OP_KEPT_INSERT, PURE_OP_KEPT_APPEND_IN,
    /* A typed buffer's steps (module-list-shape.h): what the load makes of its ITEM_GET, ITEM_SET, LIST_APPEND and
     * LIST_REMOVE where the executor alone runs them (the same arguments). */
    PURE_OP_BUFFER_GET, PURE_OP_BUFFER_SET, PURE_OP_BUFFER_APPEND, PURE_OP_BUFFER_DROP,
    PURE_OP_STEPS
};
_Static_assert(PURE_OP_STEPS <= 256, "an instruction's op is a byte");

/* The operand stack as the verifier knew it at each instruction of a block (m->height, m->pops, m->pushed), kept for what
 * makes code of the block: as the instruction at pc begins, height[pc] values lie on the stack (counted from its block's
 * start; a loop's block begins with none below it, a fold's with a stack of its own); it takes pops[pc] of them off the
 * top and leaves one of the type pushed[pc] there (0: none). So a stack of types kept by these alone, from a block's
 * start, is the verifier's at every instruction (where a branch lands it is the stack the branch left with: branches go
 * forward only, so that one was seen first). PICK takes none and leaves a value of the type it copies; SLIDE takes the
 * top and the values it drops under it, and leaves the top's type; a CALL takes its function's parameters and leaves
 * its results (their types its signature's: pushed is 0); a RETURN takes its function's results; a LOOP, an EACH and a
 * FOLD take the bounds they are given (a FOLD leaves its value after its block).
 *
 * An instruction is one block's alone (the load refuses a module whose blocks share one), so these are that block's.
 * (The executor runs a part of a block as a run of its own where it reads a range's bound or a group's key: its stack
 * there is the part's, these heights less the height where the part begins.)
 *
 * A type says how its value lies in a slot: a number, a bool (0 or 1), a cursor and an index are numbers (num; a
 * cursor's and an index's with what they are in as bytes.owner); an i64 and a list (its number among the event's
 * lists, or 0) are i64s; bytes and a text are bytes. */
enum { STACK_NUM = 1, STACK_BYTES = 2, STACK_TEXT = 3, STACK_CURSOR = 4, STACK_INDEX = 6, STACK_BOOL = 10, STACK_I64 = 12,
       STACK_LIST = 13 };

/* Read from a message's bytes (little-endian). */
static inline uint32_t read32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline double read_double(const unsigned char *p) {
    uint64_t bits = read32(p) | (uint64_t)read32(p + 4) << 32;
    double value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

/* a op b as the lanes and the batches compute it one value at a time (module.c's run_lanes, module-batch.c), false where
 * run faults: their own copy of pure_op_number's meaning (module-ops.h), kept as it is while they are (defined by that
 * function, a batch's loops took up to 5 % more instructions); core/test-module.c holds the two to the same answers. */
static inline bool number_op(uint8_t op, double a, double b, double *out) {
    double value;
    switch (op) {
    case PURE_OP_ADD: value = a + b; break;
    case PURE_OP_SUB: value = a - b; break;
    case PURE_OP_MUL: value = a * b; break;
    case PURE_OP_DIV:
        if (b == 0) return false;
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
        if (b == 0) return false;
        value = fmod(a, b);
        if (value != 0 && (value < 0) != (b < 0)) value += b;
        else if (value == 0) value = copysign(0.0, b);
        break;
    default: value = maximum(a, b); break;
    }
    *out = value;
    return isfinite(value);
}

/* An item's or a key's op->plan: its cell a text; an ITEM_GET of an event's list's list field (PLAN_HOLDS, JOINED's bit:
 * the value read holds that list, so it is counted, 030); a FIND joined to the ITEM_GET after it; a FIND whose row an ITEM_SET
 * takes; a LOOP whose block a batch may run (module-batch.c); a LOCAL_STORE ending x = e of a recurrence in such a block;
 * such a LOOP whose block begins if slot >= L.count { break } (L only grows in it: a batch runs to L's count as it opens);
 * an EACH in a batch's block whose items' rounds may run apart (spread: no break, its locals its items' own or reductions);
 * a HAS in a batch's block beginning if !L.has(k) { ... } whose code only adds to L (a filter: L only grows, so a batch asks
 * each round as it opens and again, in the rounds' order, at its end). */
enum { PLAN_TEXT = 1, PLAN_JOINED = 2, PLAN_HOLDS = 2, PLAN_ROW = 4, PLAN_BATCH = 8, PLAN_RECUR = 16, PLAN_GUARD = 32, PLAN_SPREAD = 64, PLAN_FILTER = 128 };
/* An item's, a count's or a change's of an event's list that is a typed buffer (a list held as its numbers alone, 8
 * bytes each in one column: module-list-shape.h). The load reads the mark once, to give the executor's own blocks the
 * buffer's steps (PURE_OP_BUFFER_*); the batches and the tier read the list as any FLAT one (RECUR's bit, which only
 * a LOCAL_STORE's plan has). */
enum { PLAN_BUFFER = PLAN_RECUR };
#define PURE_REUSE_KEPT UINT32_MAX /* reuse_from at a root whose value later copies of its code take */

/* An item instruction's argument: its list and its field. */
static inline uint32_t list_of(uint32_t arg) { return arg & 0xFFFF; }
static inline uint32_t item_field(uint32_t arg) { return arg >> 16; }

/* What a state (or an event's list) holds: its stored form, and what the
 * app keeps for it besides while the event runs (a list's records to save
 * and to undo). */
typedef struct { size_t stored, kept; } Held;

/* A state of the event running went from before to after: false once what
 * the event has added passes the memory budget (in stored form, as the
 * budget counts), or what it holds for it all passes its room. Its two parts are macros, and here: each is a text the
 * emitted code's stencils are compiled from too (tools/stencils.py), which count an item appended to a typed buffer
 * as the executor's step counts it. */
#define HELD_MOVED(app, stored, all) ((app)->grown += (stored), (app)->spent += (all))
#define HELD_WITHIN(app) ((!(app)->memory || (app)->grown <= (int64_t)(app)->memory) && (app)->spent <= (int64_t)(app)->room)
static inline bool grows(PureApp *app, Held before, Held after) {
    HELD_MOVED(app, (int64_t)after.stored - (int64_t)before.stored,
               (int64_t)(after.stored + after.kept) - (int64_t)(before.stored + before.kept));
    return HELD_WITHIN(app);
}

/* Where a value's bytes lie (PureBytes.source): in the event's payload, the app's copy of what it was given, the module's
 * constants, a text (owner: which), the event's arena, the arguments given, or held by name (owner: which). */
enum { FROM_PAYLOAD, FROM_COPY, FROM_CONSTANT, FROM_TEXT, FROM_ARENA, FROM_ARGUMENTS, FROM_HELD };
typedef struct { union { double num; int64_t i64; }; PureBytes bytes; } Slot;

/* A walk (EACH): the list, the item it runs for, where it ends (items the
 * walk removes move it), and whether that item left. */
typedef struct { uint32_t list; size_t at, end; bool removed; } Walk;
/* A loop that runs in its block's run (LOOP, EACH): its block and where
 * the code around it ends, the arena as it began, a walk's walk and the
 * event's walk and row around it, a count's values (low + k of count) and
 * slot, and the round from which batches may run its rounds (UINT64_MAX:
 * none), how many failed and which way their lanes run. */
typedef struct {
    uint32_t start, end, outer;
    size_t mark;
    bool walking, integer;
    Walk walk, *around;
    size_t row;
    uint64_t count, k;
    PureValue low, *slot;
    uint64_t resume;
    unsigned failures;
    bool reverse; /* a batch's lanes run its rounds backwards */
} Loop;
typedef struct {
    PureApp *app;
    const PureInputShape *shape; /* message, or NULL */
    const char *key;             /* a keyed message's key */
    int64_t base;                /* the revision a message's edit was made against, or -1 */
    PureArena *arena;

    size_t row;   /* the row a column is evaluated for (in a fold, the fold's item) */
    size_t outer; /* in a fold, the row of the column it runs in */
    Walk *walk;   /* the walk the code runs in, or NULL */
    PureValue *locals; /* the event's locals (a handler's, and what runs in it), or NULL */
    bool arguments; /* FIELD reads the arguments given for a view, not the message */
    bool modified, exists;
    bool nested; /* its rows made some of the event's lists in records (027's 4a): the event begins with them */
    uint32_t (*spans)[2]; /* a message's variable fields: start and size in the payload */
} Event;

/* ---- Running a block (docs/design/021). A frame holds what a block reads
 * and changes as it runs: its operand stack and the loops open in it. step
 * runs one instruction but a branch or a loop's; run takes those itself, as
 * the compiled code does (module-jit.c), so both run the same steps. */
typedef struct {
    const PureModule *m;
    PureValue *values;
    Event *ev;
    PureApp *app;
    PureArena *arena;
    Slot *stack;
    size_t sp;
    uint32_t end;      /* where the innermost loop's block ends, or the block's */
    unsigned depth;    /* the loops open */
    PureFault kind;    /* a fault's */
    PureResult status; /* what refused or stopped it */
    uint32_t fault_pc; /* the instruction that faulted or refused */
    Loop *loops;       /* the module's nesting of them (PURE_MODULE_NESTING on the stack, more the app's), apart: a walk points into its loop */
    /* The run of a tree compiled code read an item from last (pure_run_item):
     * the list as it was (its version), its positions and each field's cells. */
    struct { const PureList *list; uint64_t version; size_t start, count; const void *columns[16]; } run;
} Frame;

/* How a step went: on to the next instruction; a fault (kind at fault_pc);
 * refused (status: past a limit or nothing found is a fault there, else it
 * is returned); stopped (status returned as it is). */
enum { STEP_NEXT, STEP_FAULT, STEP_REFUSED, STEP_RETURN };

/* The instruction after op at pc: past a fold's block, or the ITEM_GET a FIND was joined to. */
static inline uint32_t after(const PureOp *op, uint32_t pc) {
    return op->op == PURE_OP_FOLD ? pc + 1 + (op->arg >> 16) : pc + 1 + (op->op == PURE_OP_LIST_FIND && op->plan & PLAN_JOINED);
}

/* The steps compiled code takes from the executor (module.c): an
 * instruction but a branch or a loop's (how; the next is after()); a walk or
 * a loop opened at pc (STEP_NEXT: its block next, STEP_SKIP: none, past its
 * block); BREAK; a loop's block ran once (STEP_NEXT: again, STEP_DONE: the
 * loop ended). STEP_BATCH: step leaves a LOOP planned PLAN_BATCH to its
 * caller (module.c). */
enum { STEP_SKIP = 4, STEP_DONE = 5, STEP_BATCH = 6 };
/* STEP_CALL: step leaves a CALL to its caller (module.c's run_calls), and STEP_BACK a RETURN (027's 2c). */
enum { STEP_CALL = 7, STEP_BACK = 8 };
int pure_run_step(Frame *, uint32_t pc);
/* The step of the instructions of one kind (op: as pure_run_step, for an instruction of that kind alone). */
typedef int (*PureStepped)(Frame *, uint32_t pc);
PureStepped pure_step_as(unsigned op);

/* What the verifier notes of an instruction's value in m->known (module.h). */
enum { NOTED_CONSTANT = 1, NOTED_WHOLE = 2, NOTED_TAKEN = 4, NOTED_BEFORE = 8, NOTED_MOST = 16 };
/* Whether the number of the instruction at pc is a whole number under 2^53 in size and no -0, as the verifier noted;
 * and whether, being one, it is taken as one: what makes code has it as an integer then, in an i64's register. */
static inline bool pure_whole(const PureModule *m, uint32_t pc) { return m->known && m->known[pc] & NOTED_WHOLE; }
static inline bool pure_whole_taken(const PureModule *m, uint32_t pc) {
    return m->known && (m->known[pc] & (NOTED_WHOLE | NOTED_TAKEN)) == (NOTED_WHOLE | NOTED_TAKEN);
}
/* The locals that hold whole numbers so noted where the LOOP at pc is come to (a bit a local): one of them that every
 * store in the loop's block leaves a whole number in is one throughout the block. */
static inline uint64_t pure_whole_before(const PureModule *m, uint32_t pc) {
    return m->known && m->known[pc] & NOTED_BEFORE ? (uint64_t)m->constant[pc] : 0;
}
/* The most the position of the INDEX_AT at pc is, where the verifier bounded it as a whole number from 0 up (-1: not
 * bounded so). */
static inline int64_t pure_index_most(const PureModule *m, uint32_t pc) { return m->known && m->known[pc] & NOTED_MOST ? m->constant[pc] : -1; }
/* Whether the value the instruction at pc leaves is a constant the load knows, and which (its 8 bytes: a number's, a
 * bool's, an i64's): a CONST's is the instruction's own, another's what the verifier noted of it (m->known, m->constant:
 * module.h). */
static inline bool pure_known_is(const PureModule *m, uint32_t pc) {
    return m->code[pc].op == PURE_OP_CONST || (m->known && m->known[pc] & NOTED_CONSTANT);
}
static inline int64_t pure_known(const PureModule *m, uint32_t pc) {
    return m->code[pc].op == PURE_OP_CONST ? m->code[pc].integer : m->constant[pc];
}
int pure_run_each(Frame *, uint32_t pc);
int pure_run_loop(Frame *, uint32_t pc);
void pure_run_break(Frame *);
int pure_run_iterate(Frame *);
/* ITEM_GET at pc whose list is a tree its kept run does not hold: the
 * item's run kept, then the step. */
int pure_run_item(Frame *, uint32_t pc);
/* The rest of the innermost loop's round from pc, as the executor runs it
 * (the compiled code assumed what no longer holds, docs/design/022): the
 * frame as the code left it (the stack in its slots, the walks' places
 * written back). STEP_NEXT at the round's end (the loop's iteration next),
 * STEP_SKIP when it left the loop (BREAK: past its block), else how it
 * stopped. */
int pure_run_rest(Frame *, uint32_t pc);

/* Loops a batch of rounds at a time (module-batch.c, docs/design/024): the
 * innermost loop's rounds from loop->k (set up and counted; its LOOP
 * planned PLAN_BATCH) run as one batch: *done how many (0: none ran, its
 * block runs round by round next, at least until round loop->resume), the
 * frame left as the last of them leaves it, their work counted. STEP_NEXT,
 * or how an item it appends stopped at its round (as the executor's step:
 * the event is undone, the work so far counted). */
int pure_batch_run(Frame *, Loop *, unsigned *done);
/* Each batch loop's plan (docs/design/025), made once the plans of the module's instructions are final. false: no memory. */
bool pure_batch_plans(PureModule *);
void pure_batch_plans_free(PureModule *);
/* Whether the LOCAL_LOAD at pc, in a block ending at end, begins x = x op e
 * (x its local, op ADD, MIN or MAX, e computed above x with no branch or
 * loop): a reduction across a batch's rounds. *at: op's pc. */
bool pure_batch_reduces(const PureModule *, uint32_t pc, uint32_t end, uint32_t *at);
/* Whether the LOCAL_STORE at s, in a block from start setting the locals
 * of set (slot: its loop's), ends x = e with e made of x, numbers, fields,
 * states, the loop's value and locals the block does not set: a recurrence
 * run round by round ahead of a batch. *from: where its statement begins. */
bool pure_batch_recurs(const PureModule *, uint32_t s, uint32_t start, const uint64_t *set, unsigned slot, uint32_t *from);

/* Where a list keeps what compiled code reads of it (module-list.c owns the
 * layout and says where): its item count, its key set (the words, how many,
 * whether they are bits), its form (pure_list_form), its arrays and the rows
 * they hold, its version, how many keys its set holds, its stored bytes,
 * its pack (a packed list's, else NULL) and its columns' cell widths (u8
 * each: 0 a DENSE list's key, 1, 4 or 8 a number's, more a text's). */
enum {
    LIST_COUNT_AT, LIST_MEMBERS_AT, LIST_MEMBER_CAPACITY_AT, LIST_BITMAP_AT, LIST_FORM_AT, LIST_COLUMNS_AT, LIST_VERSION_AT,
    LIST_ROOM_AT, LIST_MEMBER_COUNT_AT, LIST_BYTES_AT, LIST_PACK_AT, LIST_WIDTH_AT, LIST_FULL_AT
};
extern const size_t pure_list_layout[];
/* A packed list's index (docs/design/022), where its keys are whole: the
 * first position of each bucket (u32), whether the keys are whole, the
 * buckets' width as a shift, the first bucket's start, the first key and
 * the last (i64), and how many buckets (size_t). */
enum { PACK_FIRST_AT, PACK_WHOLE_AT, PACK_SHIFT_AT, PACK_ORIGIN_AT, PACK_LOW_AT, PACK_HIGH_AT, PACK_BUCKETS_AT };
extern const size_t pure_pack_layout[];

/* A module's code compiled (AArch64 Linux; elsewhere, or with PURE_JIT=0 in
 * the environment, none): a block's code runs a frame as run does, giving how
 * it went (a STEP_). */
typedef int (*PureCompiled)(Frame *);
/* The code of a module's blocks: its memory (to be run and read only), each block's code by its start, and, where the
 * emitter made it (module-emit.c), the word of the code that follows each CALL, by the instruction after it. */
struct PureJit {
    unsigned char *memory;
    size_t size;
    struct PureEntry { uint32_t length; PureCompiled code; } *by_start;
    uint32_t code_count;
    const uint32_t *sites;
};
struct PureJit *pure_jit_make(const PureModule *);
void pure_jit_free(struct PureJit *);
PureCompiled pure_jit_code(const struct PureJit *, PureBlock);

/* Emitted code (module-emit.c): every block's, each instruction a call of the executor's step. NULL: none (not asked
 * for, another machine, a module it does not know, no memory), and the executor runs the module. What its code calls of
 * the executor besides the steps above (module.c): the loops' room of a module nesting past PURE_MODULE_NESTING;
 * a CALL (next: the instruction after it) and a RETURN, the frames the executor's own (top: the innermost one open, kept
 * by the code; a RETURN gives the code its caller goes on at); every frame still open closed; and, in the test builds,
 * the stack held to the height the verifier noted (below: the height where the block run began). */
struct PureJit *pure_emit_make(const PureModule *);
struct Call;
typedef struct { uint64_t how; const void *to; } PureBack;
int pure_emit_open(Frame *);
int pure_emit_call(Frame *, uint32_t next, struct Call **top);
PureBack pure_emit_return(Frame *, struct Call **top);
void pure_emit_unwind(Frame *, struct Call **top);
#ifdef PURE_STACK_TEST
void pure_emit_noted(Frame *, uint32_t pc, uint32_t below);
extern uint64_t pure_tier_begun, pure_grows, pure_grow_fail; /* (core/module-jit.c) */
extern uint64_t pure_emit_steps, pure_emit_quiet, pure_whole_held, pure_emit_held, pure_emit_bytes; /* (pure_whole_held: the whole numbers noted that the executor's step held to their bounds) */
#endif
#endif
