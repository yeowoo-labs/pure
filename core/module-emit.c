#include "module-run.h"
#include <stdlib.h>
#include <string.h>

/* ---- Emitted code: a module's blocks as machine code made in one walk of its verified code when it loads, each
 * instruction a call of the executor's step (module.c), so what a block answers, where it fails and what it counts are
 * the executor's. Here are the ways in and out and the flow; the instructions' own code (which takes the place of a
 * call, one kind of instruction at a time) comes after this.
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
 * The operand stack is the frame's and frame->sp its height, kept by the steps. The flow is here:
 *
 *   an instruction   step(frame, pc); not STEP_NEXT: out, with what it gave
 *   JZ               the top taken off and compared with 0 as the executor compares it; JMP a branch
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
 * A way out, whatever the depth of calls: the frames still open are closed (pure_emit_unwind), and how it went is given
 * back. What it does not know it does not make: a branch that does not stay in its loop's block, a BREAK in no loop, a
 * RETURN in no function, a block run twice (the verifier refuses these; were one to come, the module has no code and
 * the executor runs it). */

#if defined(__aarch64__) && defined(__linux__)
#include <stddef.h>
#include <sys/mman.h>

/* x19: the frame. x20: how the run went, across the closing of its calls. The machine's frame, the same for every
 * block's code (a function's code runs in the frame of the block that called): [sp] x29 x30, [sp, 16] x19 x20,
 * [sp, 32] the innermost call's frame (the executor's Call, NULL: none). */
enum { FRAME_BYTES = 48, TOP_AT = 32 };

enum { V_STEP, V_LOOP, V_EACH, V_ITERATE, V_BREAK, V_OPEN, V_CALL, V_RETURN, V_UNWIND, V_NOTED, VENEERS };

typedef struct { uint32_t at, label; } Fix; /* a B or BL at a word, to a label */
typedef struct { uint32_t pc, to, block, loop, limit; } Jump; /* a branch seen: where it is and goes, the block and loop it is in, where that ends */
typedef struct { uint32_t end, serial, body, iterate, after; } Open; /* a loop open in the walk: its block's end, its labels */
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
    Open *open;           /* the loops open in the walk: the module's nesting of them at most */
    uint32_t (*where)[2]; /* each instruction's block and loop as it was given code (0: none yet) */
    uint32_t *sites;      /* where the code after a CALL is: the label, by the instruction after it (0: none) */
    uint32_t blocks, loops; /* serials */
    uint32_t leave, veneer[VENEERS];
    bool failed;
} Emit;

static bool room_for(void **array, size_t *room, size_t need, size_t size) {
    if (need <= *room) return true;
    size_t next = *room ? *room : 256;
    while (next < need) next *= 2;
    void *grown = realloc(*array, next * size);
    if (!grown) return false;
    *array = grown, *room = next;
    return true;
}

static void put(Emit *e, uint32_t word) {
    if (e->failed || !room_for((void **)&e->words, &e->room, e->count + 1, sizeof(*e->words))) {
        e->failed = true;
        return;
    }
    e->words[e->count++] = word;
}

static uint32_t new_label(Emit *e) {
    if (e->failed || !room_for((void **)&e->labels, &e->label_room, e->label_count + 1, sizeof(*e->labels))) {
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

static void branch(Emit *e, uint32_t word, uint32_t label) { /* B (0x14000000) or BL (0x94000000) */
    if (e->failed || !room_for((void **)&e->fixes, &e->fix_room, e->fix_count + 1, sizeof(*e->fixes))) {
        e->failed = true;
        return;
    }
    e->fixes[e->fix_count++] = (Fix){(uint32_t)e->count, label};
    put(e, word);
}

static const uint32_t B = 0x14000000, BL = 0x94000000,
                      MOV_X0_FRAME = 0xAA1303E0, /* mov x0, x19 */
                      CBZ_W0_OVER = 0x34000040,  /* cbz w0, .+8 */
                      CBNZ_W0_OVER = 0x35000040, /* cbnz w0, .+8 */
                      BEQ_OVER = 0x54000040,     /* b.eq .+8 */
                      BNE_OVER = 0x54000041;     /* b.ne .+8 */
static uint32_t movz_w(unsigned r, uint32_t value) { return 0x52800000 | (value & 0xFFFF) << 5 | r; } /* mov wR, #value (16 bits) */
static uint32_t cmp_w0(uint32_t value) { return 0x7100001F | value << 10; }                           /* cmp w0, #value */
static uint32_t ldr_x(unsigned r, unsigned base, size_t at) { return 0xF9400000 | (uint32_t)(at / 8) << 10 | base << 5 | r; }
static uint32_t str_x(unsigned r, unsigned base, size_t at) { return 0xF9000000 | (uint32_t)(at / 8) << 10 | base << 5 | r; }
static uint32_t add_x_sp(unsigned r, uint32_t value) { return 0x910003E0 | value << 10 | r; } /* add xR, sp, #value */

static void call(Emit *e, unsigned helper) { branch(e, BL, e->veneer[helper]); }

/* Out, with what w0 holds, unless that is STEP_NEXT. */
static void leave_unless_next(Emit *e) {
    put(e, CBZ_W0_OVER);
    branch(e, B, e->leave);
}

/* The label of where the code goes on at an instruction's number, from within a loop (or none: depth 0) of a block
 * ending at end (done: its end's label): a loop's end is its iteration, the block's end its end. */
static uint32_t label_to(const Open *open, unsigned depth, uint32_t end, uint32_t done, uint32_t to) {
    return depth && to == open[depth - 1].end ? open[depth - 1].iterate : to == end ? done : to;
}

#ifdef PURE_STACK_TEST
/* The test builds' check, as the executor's loops make it: the stack as high as the verifier noted. */
static void noted(Emit *e, uint32_t pc, uint32_t below) {
    put(e, MOV_X0_FRAME);
    put(e, movz_w(1, pc));
    put(e, movz_w(2, below));
    call(e, V_NOTED);
}
#else
static void noted(Emit *e, uint32_t pc, uint32_t below) { (void)e, (void)pc, (void)below; }
#endif

/* A block's code from where the emitter stands: its instructions, then its end (out, with STEP_NEXT). function: it is
 * one's (a RETURN is its). */
static void emit_block(Emit *e, PureBlock block, bool function) {
    const PureModule *m = e->m;
    uint32_t end = block.start + block.length, serial = ++e->blocks, done = new_label(e);
    uint32_t below = function ? 0 : m->height[block.start];
    Open *open = e->open;
    unsigned depth = 0;
    size_t first_jump = e->jump_count;
    for (uint32_t pc = block.start; pc <= end && !e->failed;) {
        while (depth && pc == open[depth - 1].end) { /* a loop's block ran: again, or on (an inner loop's first) */
            const Open *loop = &open[--depth];
            bind(e, loop->iterate);
            put(e, MOV_X0_FRAME);
            call(e, V_ITERATE);
            put(e, CBNZ_W0_OVER);
            branch(e, B, loop->body);
            put(e, cmp_w0(STEP_DONE));
            put(e, BEQ_OVER);
            branch(e, B, e->leave);
            bind(e, loop->after);
        }
        if (pc == end) break;
        const PureOp *op = &m->code[pc];
        uint32_t next = after(op, pc);
        if (depth && next > open[depth - 1].end) { e->failed = true; break; } /* (a fold's block past its loop's) */
        if (next > end) { e->failed = true; break; }
        bind(e, pc);
        e->where[pc][0] = serial, e->where[pc][1] = depth ? open[depth - 1].serial : 0;
        noted(e, pc, below);
        switch (op->op) {
        case PURE_OP_JZ: { /* the top taken off; the branch if it is 0 as a number (the executor's top->num == 0) */
            put(e, ldr_x(9, 19, offsetof(Frame, sp)));
            put(e, 0xD1000529); /* sub x9, x9, #1 */
            put(e, str_x(9, 19, offsetof(Frame, sp)));
            put(e, ldr_x(10, 19, offsetof(Frame, stack)));
            put(e, movz_w(11, sizeof(Slot)));
            put(e, 0x9B0B292A); /* madd x10, x9, x11, x10 */
            put(e, 0xFD400140); /* ldr d0, [x10] */
            put(e, 0x1E602008); /* fcmp d0, #0.0 */
            put(e, BNE_OVER);
        }
            __attribute__((fallthrough));
        case PURE_OP_JMP:
            if (!room_for((void **)&e->jumps, &e->jump_room, e->jump_count + 1, sizeof(*e->jumps))) { e->failed = true; break; }
            e->jumps[e->jump_count++] = (Jump){pc, op->arg, serial, depth ? open[depth - 1].serial : 0, depth ? open[depth - 1].end : end};
            branch(e, B, label_to(open, depth, end, done, op->arg));
            break;
        case PURE_OP_LOOP: case PURE_OP_EACH: {
            uint32_t ends = pc + 1 + (op->arg >> 16);
            if (depth == m->nesting) { e->failed = true; break; } /* (the room for them; one that ends past where it may leaves a label unbound) */
            Open *loop = &open[depth++];
            *loop = (Open){ends, ++e->loops, new_label(e), new_label(e), new_label(e)};
            put(e, MOV_X0_FRAME);
            put(e, movz_w(1, pc));
            call(e, op->op == PURE_OP_LOOP ? V_LOOP : V_EACH);
            put(e, 0x340000A0); /* cbz w0, .+20: its block */
            put(e, cmp_w0(STEP_SKIP));
            put(e, BEQ_OVER);
            branch(e, B, e->leave);
            branch(e, B, loop->after); /* none to run: past its block */
            bind(e, loop->body);
            break;
        }
        case PURE_OP_BREAK:
            if (!depth) { e->failed = true; break; }
            put(e, MOV_X0_FRAME);
            call(e, V_BREAK);
            branch(e, B, open[depth - 1].after);
            break;
        case PURE_OP_CALL: {
            if (op->arg >= m->functions || !m->function[op->arg].code.length) { e->failed = true; break; }
            put(e, MOV_X0_FRAME);
            put(e, movz_w(1, pc + 1));
            put(e, add_x_sp(2, TOP_AT));
            call(e, V_CALL);
            leave_unless_next(e);
            branch(e, B, m->function[op->arg].code.start);
            e->sites[pc + 1] = label_to(open, depth, end, done, pc + 1) + 1; /* (+1: 0 is none) */
            break;
        }
        case PURE_OP_RETURN:
            if (!function) { e->failed = true; break; }
            put(e, MOV_X0_FRAME);
            put(e, add_x_sp(1, TOP_AT));
            call(e, V_RETURN);
            leave_unless_next(e);
            put(e, 0xD61F0020); /* br x1 */
            break;
        default: /* a step (a fold's block, and an ITEM_GET joined to its FIND, are within it: next is past them) */
            put(e, MOV_X0_FRAME);
            put(e, movz_w(1, pc));
            call(e, V_STEP);
            leave_unless_next(e);
            break;
        }
        pc = next;
    }
    bind(e, done);
    put(e, movz_w(0, STEP_NEXT));
    branch(e, B, e->leave);
    /* Each branch stays where it is: to where its own loop's block ends (the block's, in no loop), or to an instruction
     * of that block that is in no loop within it. */
    for (size_t i = first_jump; i < e->jump_count && !e->failed; ++i) {
        const Jump *j = &e->jumps[i];
        if (j->to <= j->pc || j->to > j->limit) e->failed = true;
        else if (j->to < j->limit && (e->where[j->to][0] != j->block || e->where[j->to][1] != j->loop)) e->failed = true;
    }
}

/* A block's code as run_compiled calls it: the machine's frame, then the block. */
static void emit_entry(Emit *e, PureBlock block) {
    put(e, 0xA9BD7BFD); /* stp x29, x30, [sp, #-48]! */
    put(e, 0x910003FD); /* mov x29, sp */
    put(e, 0xA90153F3); /* stp x19, x20, [sp, #16] */
    put(e, 0xF90013FF); /* str xzr, [sp, #32]: no call open */
    put(e, 0xAA0003F3); /* mov x19, x0 */
    if (e->m->nesting > PURE_MODULE_NESTING) { /* its loops in the app's room, as the executor that calls keeps them */
        put(e, MOV_X0_FRAME);
        call(e, V_OPEN);
        leave_unless_next(e);
    }
    emit_block(e, block, false);
}

struct PureJit *pure_emit_make(const PureModule *m) {
    if (!m->height || !m->code_count) return NULL;
    _Static_assert(TOP_AT == 32 && FRAME_BYTES == 48, "the words of the entry and the way out are written for this frame");
    _Static_assert(sizeof(Slot) < 65536 && offsetof(Frame, sp) % 8 == 0 && offsetof(Frame, stack) % 8 == 0 &&
                   offsetof(Frame, sp) < 32768 && offsetof(Frame, stack) < 32768, "JZ's code reads the frame so");
    static const uintptr_t helpers[VENEERS] = {
        [V_STEP] = (uintptr_t)pure_run_step, [V_LOOP] = (uintptr_t)pure_run_loop, [V_EACH] = (uintptr_t)pure_run_each,
        [V_ITERATE] = (uintptr_t)pure_run_iterate, [V_BREAK] = (uintptr_t)pure_run_break, [V_OPEN] = (uintptr_t)pure_emit_open,
        [V_CALL] = (uintptr_t)pure_emit_call, [V_RETURN] = (uintptr_t)pure_emit_return, [V_UNWIND] = (uintptr_t)pure_emit_unwind,
#ifdef PURE_STACK_TEST
        [V_NOTED] = (uintptr_t)pure_emit_noted,
#endif
    };
    Emit e = {.m = m};
    struct PureJit *jit = calloc(1, sizeof(*jit));
    struct { uint32_t word, length; } *entries = calloc((size_t)m->code_count + 1, sizeof(*entries)); /* a block's entry by its start (length 0: none) */
    e.open = malloc(((size_t)m->nesting + 1) * sizeof(*e.open));
    e.where = calloc(m->code_count, sizeof(*e.where));
    e.sites = calloc((size_t)m->code_count + 2, sizeof(*e.sites));
    e.label_count = e.label_room = (size_t)m->code_count + 1;
    e.labels = malloc(e.label_room * sizeof(*e.labels));
    bool ok = jit && entries && e.open && e.where && e.sites && e.labels;
    if (ok) {
        for (size_t i = 0; i < e.label_count; ++i) e.labels[i] = -1;
        e.leave = new_label(&e);
        for (unsigned v = 0; v < VENEERS; ++v) e.veneer[v] = new_label(&e);
        /* The handlers' blocks, the views', the folds' (wherever a FOLD is), each entered by run; then the functions'. */
        for (uint32_t k = 0; k < m->handlers + m->views; ++k) {
            PureBlock block = k < m->handlers ? m->handler[k].code : m->view_code[k - m->handlers];
            if (!block.length) continue;
            entries[block.start].word = (uint32_t)e.count, entries[block.start].length = block.length;
            emit_entry(&e, block);
        }
        for (uint32_t pc = 0; pc < m->code_count; ++pc) {
            if (m->code[pc].op != PURE_OP_FOLD || !(m->code[pc].arg >> 16)) continue;
            PureBlock block = {pc + 1, m->code[pc].arg >> 16};
            if (block.length > m->code_count - block.start) e.failed = true;
            if (e.failed) break;
            entries[block.start].word = (uint32_t)e.count, entries[block.start].length = block.length;
            emit_entry(&e, block);
        }
        for (uint32_t f = 0; f < m->functions; ++f) emit_block(&e, m->function[f].code, true);
        /* The way out: w0 how it went. The calls still open are closed first. */
        bind(&e, e.leave);
        if (m->functions) {
            put(&e, ldr_x(9, 31, TOP_AT));
            put(&e, 0xB40000C9); /* cbz x9, .+24 */
            put(&e, 0x2A0003F4); /* mov w20, w0 */
            put(&e, MOV_X0_FRAME);
            put(&e, add_x_sp(1, TOP_AT));
            call(&e, V_UNWIND);
            put(&e, 0x2A1403E0); /* mov w0, w20 */
        }
        put(&e, 0xA94153F3); /* ldp x19, x20, [sp, #16] */
        put(&e, 0xA8C37BFD); /* ldp x29, x30, [sp], #48 */
        put(&e, 0xD65F03C0); /* ret */
        /* The runtime's functions, each through its address here: the code may lie anywhere from them. */
        for (unsigned v = 0; v < VENEERS; ++v) {
            bind(&e, e.veneer[v]);
            put(&e, 0x58000050); /* ldr x16, .+8 */
            put(&e, 0xD61F0200); /* br x16 */
            put(&e, (uint32_t)helpers[v]);
            put(&e, (uint32_t)((uint64_t)helpers[v] >> 32));
        }
        for (size_t i = 0; i < e.fix_count && !e.failed; ++i) {
            int64_t to = e.labels[e.fixes[i].label], offset = to - (int64_t)e.fixes[i].at;
            if (to < 0 || offset < -(1 << 25) || offset >= (1 << 25)) e.failed = true;
            else e.words[e.fixes[i].at] |= (uint32_t)offset & 0x3FFFFFF;
        }
        for (uint32_t pc = 0; pc <= m->code_count + 1 && !e.failed; ++pc) /* a label's word, in the sites' place */
            if (e.sites[pc]) {
                if (e.labels[e.sites[pc] - 1] < 0) e.failed = true;
                else e.sites[pc] = (uint32_t)e.labels[e.sites[pc] - 1];
            }
        ok = !e.failed;
    }
    /* The code, then the sites, in one mapping: written, then to be run and read only. */
    size_t code_bytes = e.count * sizeof(uint32_t), site_bytes = ((size_t)m->code_count + 2) * sizeof(uint32_t);
    if (ok && (jit->by_start = calloc((size_t)m->code_count + 1, sizeof(*jit->by_start)))) {
        jit->size = (code_bytes + site_bytes + 4095) & ~(size_t)4095;
        jit->code_count = m->code_count;
        void *memory = mmap(NULL, jit->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory != MAP_FAILED) {
            jit->memory = memory;
            memcpy(memory, e.words, code_bytes);
            memcpy((unsigned char *)memory + code_bytes, e.sites, site_bytes);
            jit->sites = (const uint32_t *)((unsigned char *)memory + code_bytes);
            __builtin___clear_cache((char *)memory, (char *)memory + code_bytes);
            if (mprotect(memory, jit->size, PROT_READ | PROT_EXEC)) ok = false;
            for (uint32_t start = 0; ok && start < m->code_count; ++start)
                if (entries[start].length)
                    jit->by_start[start] = (struct PureEntry){entries[start].length,
                                                              (PureCompiled)((uintptr_t)jit->memory + entries[start].word * sizeof(uint32_t))};
        } else
            ok = false;
    } else
        ok = false;
    free(e.words), free(e.labels), free(e.fixes), free(e.jumps), free(e.open), free(e.where), free(e.sites), free(entries);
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
