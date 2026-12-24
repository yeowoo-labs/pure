#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE /* mkdtemp, which _POSIX_C_SOURCE hides there */
#endif
#include "module.h"
#include "module-list-shape.h"
#include "module-run.h"
#include "module-save.h"
#include "module-store.h"
#include "module-text.h"
#include "store.h"
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

/* Store faults: a stage fails (or the process dies there when crash is set). */
static int fail_stage = -1;
static int crash;
int pure_store_test_fault(PureStoreStage stage) {
    if ((int)stage != fail_stage) return 0;
    if (crash) _exit(77);
    return 1;
}

typedef struct { const char *name; double initial; } S;
typedef struct { const char *name; uint32_t type; } F;
/* kind 0 is a key input, TEXT_INPUT a text input, TIMER_INPUT a timer; otherwise PURE_KIND_MESSAGE with fields.
 * Arguments name their view by its number in key. A module has messages bound so (027's 4d): expand writes them. */
typedef struct { const char *name, *key; int kind; const F *fields; size_t nfields; } I;
/* POINT_INPUT: a pointing message (one u32 field), its table the view numbered key. DT and TI (250, 251): dt and a
 * text input's text, which a module reads as fields. */
enum { TEXT_INPUT = 100, TIMER_INPUT = 101, POINT_INPUT = 102, TEST_DT = 250, TEST_TEXT_IN = 251 };
#define KEY(name, key) {name, key, 0, NULL, 0}
/* A timer's period (milliseconds) rides in nfields. */
#define TIMER(name, period) {name, NULL, TIMER_INPUT, NULL, period}
/* A number view, or a bool (i64) view when its length carries BOOL_VIEW (I64_VIEW). */
typedef struct { const char *name; uint32_t start, length; } V;
#define BOOL_VIEW (1u << 31)
#define I64_VIEW (1u << 30)
typedef struct { uint32_t event, start, length; } H;
typedef struct { uint8_t op; uint32_t arg; double value; } O;
/* Text (type 1, ref = constant), cursor (type 2, ref = text state), list
 * (type 3, ref = record), index (type 4, ref = list state), bool (type 5,
 * ref = its initial value) and i64 (type 6, ref = its initial value, a
 * 32-bit two's complement) states follow the number states; text views
 * follow the number views. */
typedef struct { const char *name; uint32_t type, ref; } T; /* type: the state type, its flags from bit 8 */
#define TR (1u << 24) /* in a T's type: a transient state */
/* A record field: a number and its default, text (text = 1) whose default
 * is the constant numbered initial, a bool (text = 2) or an i64 (text = 3)
 * and its default, a list (4, initial its record) or bytes (5, its default
 * a constant as a text's). */
typedef struct { const char *name; uint32_t text; double initial; } RF;
typedef struct { const char *name; const RF *fields; size_t nfields; } R;
/* A further view: a table (type 2, start = list state, or bits 8-15 its
 * list + 1 with a filter's block) or a column of the view numbered table - 1
 * (0 a number, 1 a text, 3 a bool, 4 an i64, as views were numbered before
 * 027's 4e; 5 bytes); 6 a list view of a record (bits 16-23 its record + 1,
 * bits 8-15 its list + 1 or none: its block leaves its list), 7 a list
 * column (bits 16-23 its record + 1). Types from 8 on are written as they
 * are. */
typedef struct { const char *name; uint32_t type, table, start, length; } W;
enum { W_BYTES = 5, W_OF = 6, W_LIST = 7 };
/* A function (027's 2c): its block, and its parameters' then its results' types (a record field's: 0 a number, 1 a
 * text, 2 a bool, 3 an i64, 4 a list whose record is beside it; 5 bytes). */
typedef struct { uint32_t start, length; uint8_t params, results, types[16]; uint16_t records[16]; } FN;
typedef struct {
    const S *s; size_t ns; const I *in; size_t ni; const V *v; size_t nv;
    const H *h; size_t nh; const O *o; size_t no; const char *const *c; size_t nc;
    const T *t; size_t nt; const char *const *k; size_t nk; const V *tv; size_t ntv;
    const R *r; size_t nr; const W *w; size_t nw;
} Spec;
/* The functions the next build writes (load_functions sets them a moment). */
static const FN *spec_fn;
static size_t spec_nfn;

static unsigned char *put32(unsigned char *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (8 * i));
    return p + 4;
}

static unsigned char *put_double(unsigned char *p, double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    put32(p, (uint32_t)bits);
    return put32(p + 4, (uint32_t)(bits >> 32));
}

/* Test-side encoder for format v6; the toolchain has its own. */
/* The tests write states and code as the runtime holds them (a cursor, an index, the steps of each: module-run.h); a
 * module has their anchor (027's 4c), its type 2, and its instructions, which name the text or list (bits 0-15 of a
 * MOVE's and a COUNT's argument: IN), so a test gives that where a step does not name it. */
#define IN(target, unit) ((uint32_t)(target) | (uint32_t)(unit) << PURE_ANCHOR_UNIT)
#define T_BYTES_STATE 64 /* in a T's type: a bytes state (028), ref its constant as a text's */
static uint32_t module_type(uint32_t type) {
    if (type == T_BYTES_STATE) return PURE_MODULE_BYTES;
    static const uint8_t types[] = {[PURE_STATE_NUM] = PURE_MODULE_NUM, [PURE_STATE_TEXT] = PURE_MODULE_TEXT,
                                    [PURE_STATE_CURSOR] = PURE_MODULE_ANCHOR, [PURE_STATE_LIST] = PURE_MODULE_LIST,
                                    [PURE_STATE_INDEX] = PURE_MODULE_ANCHOR, [PURE_STATE_BOOL] = PURE_MODULE_BOOL,
                                    [PURE_STATE_I64] = PURE_MODULE_I64};
    return type < sizeof(types) ? types[type] : type;
}
static uint8_t module_op(uint8_t op) {
    switch (op) {
    case PURE_OP_CUR_LOAD: case PURE_OP_INDEX_LOAD: return PURE_OP_ANCHOR_LOAD;
    case PURE_OP_CUR_STORE: case PURE_OP_INDEX_STORE: return PURE_OP_ANCHOR_STORE;
    case PURE_OP_CUR_START: case PURE_OP_INDEX_FIRST: return PURE_OP_ANCHOR_START;
    case PURE_OP_CUR_END: case PURE_OP_INDEX_LAST: return PURE_OP_ANCHOR_END;
    case PURE_OP_CUR_MOVE: case PURE_OP_INDEX_MOVE: return PURE_OP_ANCHOR_MOVE;
    case PURE_OP_CUR_COUNT: case PURE_OP_INDEX_NUM: return PURE_OP_ANCHOR_COUNT;
    case PURE_OP_CUR_AT: case PURE_OP_INDEX_AT: return PURE_OP_ANCHOR_AT;
    default: return op;
    }
}

/* A test's inputs, handlers and code as a module has them (027's 4d): a key input a message its press makes, one more
 * its release makes for a key up's handler (event 2 + 2i), a frame's message (one number field) for a frame's handler
 * (event 0), a text input a message of one text field, a timer a message its ticks make; a handler's event its
 * message's number; dt (DT, 250) the frame's field in its handler and 0 elsewhere, a text input's text (TI, 251) its
 * field. */
static I expanded_in[64];
static struct { uint8_t binding; uint32_t period; } expanded_bound[64];
static H expanded_h[64];
static O expanded_o[8192];
static Spec expand(Spec spec) {
    static const F text_field[] = {{"text", PURE_FIELD_TEXT}}, dt_field[] = {{"dt", PURE_FIELD_NUMBER}};
    static char release_names[64][PURE_MODULE_NAME];
    static const F position_field[] = {{"position", PURE_FIELD_U32}};
    size_t ni = 0;
    for (size_t i = 0; i < spec.ni; ++i) {
        I in = spec.in[i];
        uint8_t binding = 0;
        uint32_t period = 0;
        if (!in.kind) in = (I){in.name, in.key, PURE_KIND_MESSAGE, NULL, 0}, binding = PURE_BIND_PRESS;
        else if (in.kind == TEXT_INPUT) in = (I){in.name, NULL, PURE_KIND_MESSAGE, text_field, 1}, binding = PURE_BIND_TEXT;
        else if (in.kind == TIMER_INPUT)
            period = (uint32_t)in.nfields, in = (I){in.name, NULL, PURE_KIND_MESSAGE, NULL, 0}, binding = PURE_BIND_TIMER;
        else if (in.kind == POINT_INPUT) in = (I){in.name, in.key, PURE_KIND_MESSAGE, position_field, 1}, binding = PURE_BIND_POINT;
        expanded_bound[ni].binding = binding, expanded_bound[ni].period = period;
        expanded_in[ni++] = in;
    }
    int release[64], frame = -1;
    for (size_t i = 0; i < spec.ni; ++i) release[i] = -1;
    for (size_t h = 0; h < spec.nh; ++h) {
        uint32_t e = spec.h[h].event;
        if (!e && frame < 0) {
            frame = (int)ni;
            expanded_bound[ni].binding = PURE_BIND_FRAME, expanded_bound[ni].period = 0;
            expanded_in[ni++] = (I){"frame", NULL, PURE_KIND_MESSAGE, dt_field, 1};
        } else if (e && !(e & 1) && (e - 2) / 2 < spec.ni && release[(e - 2) / 2] < 0 &&
                   expanded_bound[(e - 2) / 2].binding == PURE_BIND_PRESS) {
            uint32_t of = (e - 2) / 2;
            snprintf(release_names[of], PURE_MODULE_NAME, "%s.up", spec.in[of].name);
            release[of] = (int)ni;
            expanded_bound[ni].binding = PURE_BIND_RELEASE, expanded_bound[ni].period = 0;
            expanded_in[ni++] = (I){release_names[of], spec.in[of].key, PURE_KIND_MESSAGE, NULL, 0};
        }
    }
    CHECK(ni <= 64 && spec.nh <= 64 && spec.no <= 8192);
    for (size_t h = 0; h < spec.nh; ++h) {
        uint32_t e = spec.h[h].event;
        expanded_h[h] = spec.h[h];
        /* an event past the inputs, or a release of what is not a key, past them all (a test of a refusal) */
        int up = !(e & 1) && e && (e - 2) / 2 < spec.ni ? release[(e - 2) / 2] : -1;
        expanded_h[h].event = !e ? (uint32_t)frame : e & 1 ? (e - 1) / 2 : up >= 0 ? (uint32_t)up : 1000 + e;
    }
    for (size_t k = 0; k < spec.no; ++k) {
        expanded_o[k] = spec.o[k];
        if (spec.o[k].op == TEST_TEXT_IN) expanded_o[k] = (O){PURE_OP_FIELD, 0, 0};
        if (spec.o[k].op != TEST_DT) continue;
        bool in_frame = false;
        for (size_t h = 0; h < spec.nh; ++h)
            in_frame = in_frame || (!spec.h[h].event && k >= spec.h[h].start && k < spec.h[h].start + spec.h[h].length);
        expanded_o[k] = in_frame ? (O){PURE_OP_FIELD, 0, 0} : (O){PURE_OP_CONST, 0, 0};
    }
    spec.in = expanded_in, spec.ni = ni;
    spec.h = expanded_h;
    spec.o = expanded_o;
    return spec;
}

static size_t build(unsigned char *out, Spec spec) {
    spec = expand(spec);
    static unsigned char strings[PURE_MODULE_STRINGS], blob[4096];
    size_t used = 0, blob_used = 0;
    static const char *text[6144]; /* (a module of 4,100 states is among these: emitted_calls) */
    static uint32_t offset[6144];
    size_t names = 0;
    for (size_t i = 0; i < spec.ns; ++i) text[names++] = spec.s[i].name;
    for (size_t i = 0; i < spec.nt; ++i) text[names++] = spec.t[i].name;
    for (size_t i = 0; i < spec.ni; ++i) {
        text[names++] = spec.in[i].name;
        if (expanded_bound[i].binding == PURE_BIND_PRESS || expanded_bound[i].binding == PURE_BIND_RELEASE) text[names++] = spec.in[i].key;
        for (size_t f = 0; f < spec.in[i].nfields; ++f) text[names++] = spec.in[i].fields[f].name;
    }
    for (size_t i = 0; i < spec.nv; ++i) text[names++] = spec.v[i].name;
    for (size_t i = 0; i < spec.ntv; ++i) text[names++] = spec.tv[i].name;
    for (size_t i = 0; i < spec.nw; ++i) text[names++] = spec.w[i].name;
    size_t record_names = names, record_fields = 0;
    for (size_t i = 0; i < spec.nr; ++i) {
        text[names++] = spec.r[i].name;
        for (size_t f = 0; f < spec.r[i].nfields; ++f) text[names++] = spec.r[i].fields[f].name;
        record_fields += spec.r[i].nfields;
    }
    for (size_t i = 0; i < names; ++i) {
        size_t length = strlen(text[i]);
        offset[i] = (uint32_t)used;
        strings[used++] = (unsigned char)length;
        memcpy(strings + used, text[i], length);
        used += length;
    }
    size_t fields = 0;
    for (size_t i = 0; i < spec.ni; ++i) fields += spec.in[i].nfields;
    for (size_t i = 0; i < spec.nk; ++i) { memcpy(blob + blob_used, spec.k[i], strlen(spec.k[i])); blob_used += strlen(spec.k[i]); }
    unsigned char *p = out;
    CHECK(!spec.nc); /* (collections are gone: 027's 4b) */
    memset(p, 0, 38);
    memcpy(p, "PUREMOD7", 8);
    size_t states = spec.ns + spec.nt, views = spec.nv + spec.ntv + spec.nw;
    p[8] = (unsigned char)states; p[9] = (unsigned char)(states >> 8);
    p[10] = (unsigned char)spec.ni; p[12] = (unsigned char)views; p[14] = (unsigned char)spec.nh;
    put32(p + 16, (uint32_t)spec.no);
    put32(p + 20, (uint32_t)used);
    p[24] = (unsigned char)fields; p[26] = (unsigned char)spec.nk; p[28] = (unsigned char)spec.nr;
    p[34] = (unsigned char)record_fields; p[36] = (unsigned char)spec_nfn;
    put32(p + 30, (uint32_t)blob_used);
    p += 38;
    size_t n = 0;
    for (size_t i = 0; i < spec.ns; ++i) { p = put32(p, offset[n++]); p = put32(p, 0); p = put_double(p, spec.s[i].initial); }
    for (size_t i = 0; i < spec.nt; ++i) {
        p = put32(p, offset[n++]);
        p = put32(p, module_type((spec.t[i].type & 0xFF)) | (spec.t[i].type & TR ? PURE_STATE_TRANSIENT : 0));
        if ((spec.t[i].type & 0xFF) == PURE_STATE_BOOL) { p = put_double(p, spec.t[i].ref); continue; }
        if ((spec.t[i].type & 0xFF) == PURE_STATE_I64) {
            int64_t initial = (int32_t)spec.t[i].ref;
            p = put32(p, (uint32_t)(uint64_t)initial);
            p = put32(p, (uint32_t)((uint64_t)initial >> 32));
            continue;
        }
        p = put32(p, spec.t[i].ref);
        p = put32(p, (spec.t[i].type & ~TR) >> 8);
    }
    uint32_t field_offsets[255], field_start = 0; /* (the fields' count above is a byte of this header: emitted_bytes has 66) */
    CHECK(fields <= 255);
    size_t nf = 0;
    for (size_t i = 0; i < spec.ni; ++i) {
        const I *in = &spec.in[i];
        uint8_t binding = expanded_bound[i].binding;
        bool keyed = binding == PURE_BIND_PRESS || binding == PURE_BIND_RELEASE;
        p = put32(p, offset[n++]);
        *p++ = (unsigned char)in->kind; *p++ = binding; *p++ = 0; *p++ = 0;
        p = put32(p, binding == PURE_BIND_TIMER ? expanded_bound[i].period :
                     in->kind == PURE_KIND_ARGUMENTS || binding == PURE_BIND_POINT ? (uint32_t)strtoul(in->key, NULL, 10) :
                     keyed ? offset[n++] : 0);
        *p++ = (unsigned char)field_start; *p++ = (unsigned char)(field_start >> 8);
        *p++ = (unsigned char)in->nfields; *p++ = 0;
        for (size_t f = 0; f < in->nfields; ++f) field_offsets[nf++] = offset[n++];
        field_start += (uint32_t)in->nfields;
    }
    nf = 0;
    for (size_t i = 0; i < spec.ni; ++i)
        for (size_t f = 0; f < spec.in[i].nfields; ++f) {
            p = put32(p, field_offsets[nf++]);
            p = put32(p, spec.in[i].fields[f].type);
        }
    for (size_t i = 0, at = 0; i < spec.nk; ++i) { p = put32(p, (uint32_t)at); p = put32(p, (uint32_t)strlen(spec.k[i])); at += strlen(spec.k[i]); }
    size_t record_field = record_names;
    for (size_t i = 0, first = 0; i < spec.nr; ++i) {
        p = put32(p, offset[record_field]);
        record_field += 1 + spec.r[i].nfields;
        *p++ = (unsigned char)first; *p++ = 0; *p++ = (unsigned char)spec.r[i].nfields; *p++ = 0;
        first += spec.r[i].nfields;
    }
    for (size_t i = 0, n = record_names; i < spec.nr; ++i, ++n)
        for (size_t f = 0; f < spec.r[i].nfields; ++f) {
            const RF *field = &spec.r[i].fields[f];
            p = put32(p, offset[++n]);
            p = put32(p, field->text);
            if (field->text == 1 || field->text == 5) { p = put32(p, (uint32_t)field->initial); p = put32(p, 0); }
            else if (field->text == 3 || field->text == 4) { /* an i64's default, a list's record */
                int64_t initial = (int64_t)field->initial;
                p = put32(p, (uint32_t)(uint64_t)initial);
                p = put32(p, (uint32_t)((uint64_t)initial >> 32));
            }
            else p = put_double(p, field->initial);
        }
    for (size_t i = 0; i < spec.nv; ++i) {
        p = put32(p, offset[n++]);
        p = put32(p, spec.v[i].length & BOOL_VIEW ? PURE_VIEW_BOOL : spec.v[i].length & I64_VIEW ? PURE_VIEW_I64 : 0);
        p = put32(p, 0);
        p = put32(p, spec.v[i].start);
        p = put32(p, spec.v[i].length & ~(BOOL_VIEW | I64_VIEW));
    }
    for (size_t i = 0; i < spec.ntv; ++i) {
        p = put32(p, offset[n++]); p = put32(p, PURE_VIEW_TEXT); p = put32(p, 0);
        p = put32(p, spec.tv[i].start); p = put32(p, spec.tv[i].length);
    }
    static const uint8_t w_types[] = {PURE_VIEW_NUM, PURE_VIEW_TEXT, PURE_VIEW_LIST, PURE_VIEW_BOOL, PURE_VIEW_I64,
                                      PURE_VIEW_BYTES, PURE_VIEW_LIST, PURE_VIEW_LIST};
    for (size_t i = 0; i < spec.nw; ++i) { /* 20 bytes (027's 4e): type, 0, table + 1, record + 1, list + 1, block */
        const W *w = &spec.w[i];
        uint32_t code = w->type & 0xFF, list = w->type >> 8 & 0xFF, record = w->type >> 16 & 0xFF, start = w->start;
        if (code == 2 && !list) list = start + 1, start = 0; /* a table without a filter named its list in start */
        p = put32(p, offset[n++]);
        *p++ = code < sizeof(w_types) ? w_types[code] : (unsigned char)code; *p++ = 0;
        *p++ = (unsigned char)w->table; *p++ = (unsigned char)(w->table >> 8);
        *p++ = (unsigned char)record; *p++ = 0;
        *p++ = (unsigned char)list; *p++ = 0;
        p = put32(p, start);
        p = put32(p, w->length);
    }
    for (size_t i = 0; i < spec.nh; ++i) { p = put32(p, spec.h[i].event); p = put32(p, spec.h[i].start); p = put32(p, spec.h[i].length); }
    for (size_t i = 0; i < spec_nfn; ++i) {
        p = put32(p, spec_fn[i].start);
        p = put32(p, spec_fn[i].length);
        *p++ = spec_fn[i].params; *p++ = spec_fn[i].results; *p++ = 0; *p++ = 0;
    }
    for (size_t i = 0; i < spec_nfn; ++i)
        for (unsigned k = 0; k < (unsigned)spec_fn[i].params + spec_fn[i].results; ++k) {
            *p++ = spec_fn[i].types[k]; *p++ = 0;
            *p++ = (unsigned char)spec_fn[i].records[k]; *p++ = (unsigned char)(spec_fn[i].records[k] >> 8);
        }
    for (size_t i = 0; i < spec.no; ++i) {
        *p++ = module_op(spec.o[i].op); *p++ = 0; *p++ = 0; *p++ = 0;
        p = put32(p, spec.o[i].arg);
        p = put_double(p, spec.o[i].value);
    }
    memcpy(p, strings, used);
    memcpy(p + used, blob, blob_used);
    return (size_t)(p + used + blob_used - out);
}

static PureModule module_a, module_b;

/* A device's events as a module takes them (027's 4d): a key's press and release, a frame, a tick, text, each the
 * message bound so (a release or a frame no message takes is no event); one for an input not bound so is INVALID. */
static PureResult press(PureApp *app, uint32_t input) {
    if (input >= app->module->inputs || app->module->input[input].binding != PURE_BIND_PRESS) return PURE_INVALID;
    return pure_app_message(app, input, (PureSpan){0});
}
static PureResult release(PureApp *app, uint32_t input) {
    const PureModule *m = app->module;
    if (input >= m->inputs || m->input[input].binding != PURE_BIND_PRESS) return PURE_INVALID;
    for (uint32_t i = 0; i < m->inputs; ++i)
        if (m->input[i].binding == PURE_BIND_RELEASE && !strcmp(m->input_keys[i], m->input_keys[input]))
            return pure_app_message(app, i, (PureSpan){0});
    return PURE_OK;
}
static PureResult frame(PureApp *app) {
    static const double dt = 1.0 / 60.0;
    for (uint32_t i = 0; i < app->module->inputs; ++i)
        if (app->module->input[i].binding == PURE_BIND_FRAME) return pure_app_message(app, i, (PureSpan){(const unsigned char *)&dt, 8});
    return PURE_OK;
}
static PureResult tick(PureApp *app, uint32_t input) {
    if (input >= app->module->inputs || app->module->input[input].binding != PURE_BIND_TIMER) return PURE_INVALID;
    return pure_app_message(app, input, (PureSpan){0});
}
/* A test's index put on an item, as a host's pointing did before 027's 4d (now a message an app takes: pointing), and
 * saved unless deferred. */
static PureResult place(PureApp *app, uint32_t state, size_t position) {
    const PureModule *m = app->module;
    if (state >= m->states || m->state_type[state] != PURE_STATE_INDEX) return PURE_INVALID;
    if (position >= pure_list_count(app->lists[m->state_ref[state]])) return PURE_NOT_FOUND;
    app->values[state].num = (double)position;
    ++app->changes;
    return app->deferred ? PURE_OK : pure_app_save(app);
}
static PureResult type_in(PureApp *app, uint32_t input, PureSpan text) {
    if (input >= app->module->inputs || app->module->input[input].binding != PURE_BIND_TEXT) return PURE_INVALID;
    return pure_app_message(app, input, text);
}
static char error[128];

/* Whether a module loads with the emitter's code (module-emit.c: PURE_EMIT=1 and not PURE_JIT=0), not the tier's; and
 * a module's code made again as its load made it (a test changed its plans). */
static bool emitting(void) {
    const char *emit = getenv("PURE_EMIT"), *code = getenv("PURE_JIT");
    return emit && !strcmp(emit, "1") && !(code && !strcmp(code, "0"));
}
static struct PureJit *code_again(const PureModule *m) { return emitting() ? pure_emit_make(m) : pure_jit_make(m); }

static PureResult load(Spec spec, PureModule *out) {
    static unsigned char bytes[1 << 18]; /* (expand's 8,192 instructions are 16 bytes each) */
    size_t size = build(bytes, spec);
    PureResult result = pure_module_load(bytes, size, out, error, sizeof(error));
#if defined(__aarch64__) && defined(__linux__)
    /* The emitter makes code of every module with code that these tests load, and of each of its blocks that run
     * enters (a handler's, a view's, a fold's): none is a module it does not know (one it made no code of would run in
     * the executor, and the tests would pass without it). */
    if (result == PURE_OK && emitting() && out->code_count) {
        bool whole = out->jit != NULL;
        for (uint32_t k = 0; whole && k < out->handlers + out->views; ++k) {
            PureBlock block = k < out->handlers ? out->handler[k].code : out->view_code[k - out->handlers];
            whole = !block.length || pure_jit_code(out->jit, block);
        }
        for (uint32_t pc = 0; whole && pc < out->code_count; ++pc)
            if (out->code[pc].op == PURE_OP_FOLD && out->code[pc].arg >> 16)
                whole = pure_jit_code(out->jit, (PureBlock){pc + 1, out->code[pc].arg >> 16}) != NULL;
        if (!whole) { fprintf(stderr, "a module loaded without emitted code for a block of it\n"); abort(); }
    }
#endif
    return result;
}

static PureResult load_functions(Spec spec, const FN *fns, size_t count, PureModule *out) {
    spec_fn = fns, spec_nfn = count;
    PureResult result = load(spec, out);
    spec_fn = NULL, spec_nfn = 0;
    return result;
}

#define LEN(a) (sizeof(a) / sizeof(*(a)))
#define SPEC(s, in, v, h, o) ((Spec){s, LEN(s), in, LEN(in), v, LEN(v), h, LEN(h), o, LEN(o), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0})

enum { C = PURE_OP_CONST, L = PURE_OP_LOAD, DT = TEST_DT, ADD = PURE_OP_ADD,
       MUL = PURE_OP_MUL, DIV = PURE_OP_DIV, GT = PURE_OP_GT, MIN = PURE_OP_MIN,
       MAX = PURE_OP_MAX, CL = PURE_OP_CLAMP, ST = PURE_OP_STORE, JZ = PURE_OP_JZ,
       JMP = PURE_OP_JMP, NEG = PURE_OP_NEG };

static const S counter_states[] = {{"count", 0}, {"x", 3}};
static const I counter_inputs[] = {KEY("tap", "Space"), KEY("move", "ArrowRight")};
static const V counter_views[] = {{"label", 0, 1}, {"width", 1, 6}};
static const O counter_code[] = {
    {L, 0, 0},                                                   /* 0 view label */
    {C, 0, 40}, {L, 0, 0}, {C, 0, 20}, {MIN, 0, 0}, {C, 0, 8},   /* 1 view width */
    {MUL, 0, 0},
    /* 7: fixed-up below: 40 + min(count, 20) * 8 needs an ADD; see width2 */
    {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},               /* 7 tap.down */
    /* 11 move.down: if x > 5 { x = 0 } else { x = x + 1 } */
    {L, 1, 0}, {C, 0, 5}, {GT, 0, 0}, {JZ, 18, 0}, {C, 0, 0}, {ST, 1, 0}, {JMP, 22, 0},
    {L, 1, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 1, 0},
    /* 22 frame: x = x + dt */
    {L, 1, 0}, {DT, 0, 0}, {ADD, 0, 0}, {ST, 1, 0},
    /* 26 view width2 = 40 + min(count, 20) * 8 */
    {C, 0, 40}, {L, 0, 0}, {C, 0, 20}, {MIN, 0, 0}, {C, 0, 8}, {MUL, 0, 0}, {ADD, 0, 0},
};
static const H counter_handlers[] = {{1, 7, 4}, {3, 11, 11}, {0, 22, 4}};

static void behaviour(void) {
    /* width at 1..7 leaves two values: rejected at load. */
    CHECK(load(SPEC(counter_states, counter_inputs, counter_views, counter_handlers, counter_code), &module_a) == PURE_INVALID);
    CHECK(strstr(error, "view must leave one value of its type"));
    static const V views[] = {{"label", 0, 1}, {"width", 26, 7}};
    CHECK(load(SPEC(counter_states, counter_inputs, views, counter_handlers, counter_code), &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    double value;
    CHECK(pure_app_view(&app, 1, &value) && value == 40);
    for (int i = 0; i < 25; ++i) CHECK(press(&app, 0) == PURE_OK);
    CHECK(app.values[0].num == 25 && pure_app_view(&app, 1, &value) && value == 200);
    CHECK(release(&app, 0) == PURE_OK && app.events == 25);
    /* if / else with forward JZ and JMP */
    CHECK(press(&app, 1) == PURE_OK && app.values[1].num == 4);
    CHECK(press(&app, 1) == PURE_OK && app.values[1].num == 5);
    CHECK(press(&app, 1) == PURE_OK && app.values[1].num == 6);
    CHECK(press(&app, 1) == PURE_OK && app.values[1].num == 0);
    CHECK(frame(&app) == PURE_OK && app.values[1].num == 1.0 / 60.0);
    CHECK(press(&app, 2) == PURE_INVALID);
    CHECK(pure_module_input(&module_a, "move") == 1 && pure_module_view(&module_a, "width") == 1 &&
          pure_module_state(&module_a, "missing") == -1);

    /* Replacement keeps values by name. */
    static const S next_states[] = {{"fresh", 7}, {"count", 99}};
    static const I no_inputs[1];
    static const V no_views[1];
    static const H no_handlers[1];
    static const O no_code[1];
    CHECK(load((Spec){next_states, 2, no_inputs, 0, no_views, 0, no_handlers, 0, no_code, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, &module_b) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK);
    CHECK(app.module == &module_b && app.values[0].num == 7 && app.values[1].num == 25);
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK);
    CHECK(app.values[0].num == 25 && app.values[1].num == 3);
    pure_app_stop(&app);
}

/* A fault leaves every state exactly as before the event. */
static void faults(void) {
    static const S states[] = {{"a", 1}, {"b", 2}};
    static const I inputs[] = {KEY("one", "KeyA"), KEY("two", "KeyB"), KEY("three", "Digit3")};
    static const O code[] = {
        {C, 0, 9}, {ST, 0, 0}, {C, 0, 1}, {C, 0, 0}, {DIV, 0, 0}, {ST, 1, 0},        /* 0 divide */
        {C, 0, 9}, {ST, 0, 0}, {C, 0, 1e308}, {C, 0, 10}, {MUL, 0, 0}, {ST, 1, 0},  /* 6 overflow */
        {C, 0, 9}, {ST, 0, 0}, {C, 0, 1}, {C, 0, 3}, {C, 0, 2}, {CL, 0, 0}, {ST, 1, 0}, /* 12 clamp */
        {C, 0, 5}, {ST, 0, 0},                                                         /* 19 ok */
        {C, 0, 0}, {NEG, 0, 0}, {C, 0, 0}, {MIN, 0, 0},                                /* 21 view -0 */
        {C, 0, 0}, {C, 0, 0}, {NEG, 0, 0}, {MAX, 0, 0},                                /* 25 view +0 */
    };
    static const H handlers[] = {{1, 0, 6}, {3, 6, 6}, {5, 12, 7}, {5, 19, 2}};
    static const V views[] = {{"low", 21, 4}, {"high", 25, 4}};
    CHECK(load(SPEC(states, inputs, views, handlers, code), &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    const PureFault expected[] = {PURE_FAULT_DIVIDE, PURE_FAULT_NON_FINITE, PURE_FAULT_CLAMP};
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(press(&app, i) == PURE_INVALID && app.fault == expected[i]);
        CHECK(app.values[0].num == 1 && app.values[1].num == 2 && app.events == 0);
    }
    /* A later handler of the same event does not run after a fault. */
    CHECK(app.fault_pc == 17);
    double value;
    CHECK(pure_app_view(&app, 0, &value) && value == 0 && signbit(value));
    CHECK(pure_app_view(&app, 1, &value) && value == 0 && !signbit(value));
    pure_app_stop(&app);
}

typedef struct { const char *reason; Spec spec; PureResult result; } Rejection;

static char *new_store(void);
static void remove_store(const char *path);
static void rejections(void) {
    static const S s1[] = {{"a", 0}};
    static const S dup[] = {{"a", 0}, {"a", 1}};
    static const S bad_name[] = {{"1a", 0}};
    static const S long_name[] = {{"abcdefghijklmnopqrstuvwxyz012345", 0}};
    static const S non_finite[] = {{"a", INFINITY}};
    static const I i1[] = {KEY("k", "Space")};
    static const I bad_key[] = {KEY("k", "KeyAA")};
    static const I dup_key[] = {KEY("k", "Space"), KEY("j", "Space")};
    static const V clash[] = {{"a", 0, 1}};
    static const V v_store[] = {{"v", 0, 2}};
    static const V v_field[] = {{"v", 2, 1}};
    static const V v_empty[] = {{"v", 0, 0}};
    static const H none[1];
    static const O load_a[] = {{L, 0, 0}};
    static const O store[] = {{C, 0, 1}, {ST, 0, 0}, {PURE_OP_FIELD, 0, 0}};
    static const H h0[] = {{0, 0, 2}};
    static const H h_bad_event[] = {{3, 0, 2}};
    static const O back[] = {{C, 1, 1}, {JZ, 0, 0}};
    static const O beyond[] = {{C, 1, 1}, {JZ, 3, 0}};
    static const O under[] = {{ADD, 0, 0}};
    static const O join[] = {{C, 1, 1}, {JZ, 4, 0}, {C, 0, 1}, {C, 0, 1}, {ST, 0, 0}};
    static const O leftover[] = {{C, 0, 1}, {C, 0, 2}};
    static const O unknown_state[] = {{L, 1, 0}, {ST, 0, 0}};
    static const O nan_const[] = {{C, 0, NAN}, {ST, 0, 0}};
    static const O noncanon[] = {{C, 0, 1}, {NEG, 1, 0}, {ST, 0, 0}};
    static const O unreachable[] = {{JMP, 2, 0}, {C, 0, 1}, {C, 0, 1}, {ST, 0, 0}};
    static const O bad_op[] = {{PURE_OP_KEPT_GET, 0, 0}, {ST, 0, 0}}; /* past a module's opcodes: the runtime's own */
    static const H h_all[] = {{0, 0, 1}};
    static const H h_two[] = {{0, 0, 2}};
    static const H h_five[] = {{0, 0, 5}};
    static const H h_four[] = {{0, 0, 4}};
    O overflow[66];
    for (int i = 0; i < 65; ++i) overflow[i] = (O){C, 0, 1};
    overflow[65] = (O){ST, 0, 0};
    const Rejection cases[] = {
        {"duplicate name", {dup, 2, i1, 0, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"state name", {bad_name, 1, i1, 0, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"state name", {long_name, 1, i1, 0, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"non-finite initial value", {non_finite, 1, i1, 0, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"input key", {s1, 1, bad_key, 1, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"duplicate key", {s1, 1, dup_key, 2, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"duplicate name", {s1, 1, i1, 0, clash, 1, none, 0, load_a, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"view with an effect", {s1, 1, i1, 0, v_store, 1, none, 0, store, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"view with an effect", {s1, 1, i1, 0, v_field, 1, none, 0, store, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"empty view", {s1, 1, i1, 0, v_empty, 1, none, 0, store, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"handler event", {s1, 1, i1, 1, clash, 0, h_bad_event, 1, store, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"branch not forward", {s1, 1, i1, 0, clash, 0, h_two, 1, back, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"branch not forward", {s1, 1, i1, 0, clash, 0, h_two, 1, beyond, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"stack underflow", {s1, 1, i1, 0, clash, 0, h_all, 1, under, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"join with different stacks", {s1, 1, i1, 0, clash, 0, h_five, 1, join, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"handler must leave no value", {s1, 1, i1, 0, clash, 0, h_two, 1, leftover, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"no such state", {s1, 1, i1, 0, clash, 0, h_two, 1, unknown_state, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"non-canonical operand", {s1, 1, i1, 0, clash, 0, h_two, 1, nan_const, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"non-canonical operand", {s1, 1, i1, 0, clash, 0, h0, 1, noncanon, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"unreachable instruction", {s1, 1, i1, 0, clash, 0, h_four, 1, unreachable, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"unknown opcode", {s1, 1, i1, 0, clash, 0, h_two, 1, bad_op, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
        {"stack overflow", {s1, 1, i1, 0, clash, 0, (H[]){{0, 0, 66}}, 1, overflow, 66, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0}, PURE_INVALID},
    };
    for (size_t i = 0; i < LEN(cases); ++i) {
        PureResult result = load(cases[i].spec, &module_a);
        if (result != cases[i].result || !strstr(error, cases[i].reason)) {
            fprintf(stderr, "case %zu: expected '%s', got %d '%s'\n", i, cases[i].reason, (int)result, error);
            abort();
        }
    }
    /* No fixed count of states (027's 4f-2): 300 of them (sets of them past a word), the last one counted by a key; a
     * module of as many runs in the executor alone (the JIT's sets are a word). */
    enum { MANY = 300 };
    static S many[MANY];
    static char many_names[MANY][8];
    for (unsigned i = 0; i < MANY; ++i) { snprintf(many_names[i], 8, "s%u", i); many[i] = (S){many_names[i], 0}; }
    static const O count_last[] = {{L, MANY - 1, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, MANY - 1, 0}};
    static const I key_in[] = {KEY("go", "KeyG")};
    static const H go[] = {{1, 0, 4}};
    CHECK(load((Spec){many, MANY, key_in, 1, clash, 0, go, 1, count_last, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0},
               &module_a) == PURE_OK && module_a.state_words == 5 && (!module_a.jit || emitting()));
    PureApp wide;
    CHECK(pure_app_start(&wide, &module_a, (PureData){0}) == PURE_OK && press(&wide, 0) == PURE_OK && press(&wide, 0) == PURE_OK &&
          wide.values[MANY - 1].num == 2 && wide.values[0].num == 0);
    pure_app_stop(&wide);
    /* Nor of inputs, views or handlers (027's 4f-3a): 40 messages (the last counted), 70 views (the last its count). */
    enum { INPUTS = 40, VIEWS = 70 };
    static I messages[INPUTS];
    static V views[VIEWS];
    static char message_names[INPUTS][8], view_names[VIEWS][8];
    for (unsigned i = 0; i < INPUTS; ++i) {
        snprintf(message_names[i], 8, "m%u", i);
        messages[i] = (I){message_names[i], NULL, PURE_KIND_MESSAGE, NULL, 0};
    }
    static O counted[4 + VIEWS] = {{L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}}; /* then each view's own instruction */
    for (unsigned i = 0; i < VIEWS; ++i) {
        snprintf(view_names[i], 8, "v%u", i), views[i] = (V){view_names[i], 4 + i, 1};
        counted[4 + i] = (O){L, 0, 0};
    }
    static const H last[] = {{1 + 2 * (INPUTS - 1), 0, 4}};
    CHECK(load((Spec){s1, 1, messages, INPUTS, views, VIEWS, last, 1, counted, 4 + VIEWS, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                      NULL, 0}, &module_a) == PURE_OK && module_a.inputs == INPUTS && module_a.views == VIEWS);
    CHECK(pure_app_start(&wide, &module_a, (PureData){0}) == PURE_OK);
    CHECK(pure_app_message(&wide, INPUTS - 1, (PureSpan){0}) == PURE_OK && pure_app_message(&wide, 0, (PureSpan){0}) == PURE_OK &&
          pure_app_view(&wide, VIEWS - 1, &(double){0}));
    double shown;
    CHECK(pure_app_view(&wide, VIEWS - 1, &shown) && shown == 1);
    pure_app_stop(&wide);
    /* Nor of records or their fields in all (027's 4f-3b): 20 records of 10 fields, an item of the last appended. */
    enum { RECORDS = 20, EACH = 10 };
    static RF record_fields[RECORDS][EACH];
    static R records[RECORDS];
    static char record_names[RECORDS][8], field_names[EACH][8];
    for (unsigned f = 0; f < EACH; ++f) snprintf(field_names[f], 8, "f%u", f);
    for (unsigned r = 0; r < RECORDS; ++r) {
        snprintf(record_names[r], 8, "R%u", r);
        for (unsigned f = 0; f < EACH; ++f) record_fields[r][f] = (RF){field_names[f], 0, 0};
        records[r] = (R){record_names[r], record_fields[r], EACH};
    }
    static const T last_list[] = {{"items", 3, RECORDS - 1}};
    static O appended[EACH + 3];
    for (unsigned f = 0; f < EACH; ++f) appended[f] = (O){C, 0, f};
    appended[EACH] = (O){PURE_OP_LIST_APPEND, 1, 0};
    appended[EACH + 1] = (O){PURE_OP_LIST_COUNT, 1, 0};
    appended[EACH + 2] = (O){ST, 0, 0};
    static const H appending[] = {{1, 0, EACH + 3}};
    CHECK(load((Spec){s1, 1, key_in, 1, NULL, 0, appending, 1, appended, EACH + 3, NULL, 0, last_list, 1, NULL, 0, NULL, 0,
                      records, RECORDS, NULL, 0}, &module_a) == PURE_OK && module_a.records == RECORDS &&
          module_a.record_fields == RECORDS * EACH);
    CHECK(pure_app_start(&wide, &module_a, (PureData){0}) == PURE_OK && press(&wide, 0) == PURE_OK && wide.values[0].num == 1 &&
          pure_list_get(wide.lists[1], 0, EACH - 1).num == EACH - 1);
    pure_app_stop(&wide);
    /* A stored list's record graph past the few a layout holds itself: six records, each a list of the next. */
    enum { DEEP = 6 };
    static RF chain_fields[DEEP][2];
    static R chain[DEEP];
    for (unsigned r = 0; r < DEEP; ++r) {
        chain_fields[r][0] = (RF){"n", 0, 0};
        chain_fields[r][1] = (RF){"next", 4, r + 1 < DEEP ? r + 1 : r}; /* the last a list of itself */
        chain[r] = (R){record_names[r], chain_fields[r], 2};
    }
    static const T chained[] = {{"items", 3, 0}, {"let.none", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}};
    static const O add_one[] = {{C, 0, 7}, {PURE_OP_LIST_VALUE, 2, 0}, {PURE_OP_LIST_APPEND, 1, 0}, {PURE_OP_LIST_COUNT, 1, 0},
                                {ST, 0, 0}};
    static const H adding[] = {{1, 0, 5}};
    Spec deep = {s1, 1, key_in, 1, NULL, 0, adding, 1, add_one, 5, NULL, 0, chained, 2, NULL, 0, NULL, 0, chain, DEEP, NULL, 0};
    CHECK(load(deep, &module_a) == PURE_OK);
    char *deep_path = new_store();
    CHECK(pure_app_start(&wide, &module_a, pure_tree_data(deep_path)) == PURE_OK && press(&wide, 0) == PURE_OK &&
          press(&wide, 0) == PURE_OK && pure_app_save(&wide) == PURE_OK);
    pure_app_stop(&wide);
    CHECK(pure_app_start(&wide, &module_a, pure_tree_data(deep_path)) == PURE_OK && pure_list_count(wide.lists[1]) == 2 &&
          pure_list_get(wide.lists[1], 1, 0).num == 7);
    pure_app_stop(&wide);
    remove_store(deep_path);
    static unsigned char bytes[65536];
    size_t size = build(bytes, (Spec){s1, 1, i1, 0, clash, 0, none, 0, load_a, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0});
    CHECK(pure_module_load(bytes, size - 1, &module_a, error, sizeof(error)) == PURE_INVALID);
    CHECK(pure_module_load(bytes, size + 1, &module_a, error, sizeof(error)) == PURE_INVALID);
    bytes[0] = 'X';
    CHECK(pure_module_load(bytes, size, &module_a, error, sizeof(error)) == PURE_INVALID);
}

static uint32_t next_random(uint32_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

/* Arbitrary damage is either rejected or yields a module that runs safely. */
static void mutations(void) {
    static const V views[] = {{"label", 0, 1}, {"width", 26, 7}};
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, SPEC(counter_states, counter_inputs, views, counter_handlers, counter_code));
    uint32_t state = 0x2545f491u;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        unsigned flips = 1 + next_random(&state) % 4;
        for (unsigned f = 0; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_a, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
        for (unsigned e = 0; e < 16; ++e) {
            if (e % 3 == 0) frame(&app);
            else (e & 1 ? release(&app, e % 4) : press(&app, e % 4));
            for (uint32_t v = 0; v < module_a.views; ++v) { double value; pure_app_view(&app, v, &value); }
            for (uint32_t s = 0; s < module_a.states; ++s) CHECK(isfinite(app.values[s].num));
        }
        pure_app_stop(&app);
    }
    printf("{\"module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

static Spec message_spec;

typedef struct { unsigned char bytes[256]; size_t size, spans; } Collected;

static bool count_bytes(void *context, PureSpan span) {
    *(size_t *)context += span.size;
    return true;
}

static bool collect(void *context, PureSpan span) {
    Collected *c = context;
    CHECK(c->size + span.size <= sizeof(c->bytes));
    memcpy(c->bytes + c->size, span.data, span.size);
    c->size += span.size;
    ++c->spans;
    return true;
}

static bool replied(const PureApp *app, const char *text) {
    Collected c = {{0}, 0, 0};
    CHECK(pure_app_reply(app, collect, &c) == PURE_OK);
    return c.size == strlen(text) && !memcmp(c.bytes, text, c.size);
}

static PureSpan edit_payload(unsigned char *buffer, uint32_t start, uint32_t remove, const char *insert) {
    put32(buffer, start);
    put32(buffer + 4, remove);
    memcpy(buffer + 8, insert, strlen(insert));
    return (PureSpan){buffer, 8 + strlen(insert)};
}

enum { FIELD = PURE_OP_FIELD, LEN_ = PURE_OP_LEN, REPLY = PURE_OP_REPLY, REQ = PURE_OP_REQUIRE, LE = PURE_OP_LE };

/* Messages: echo replies its insert; edit adds start + remove to sum, counts itself and replies its insert; guarded
 * counts itself if its insert holds 8 bytes at most. A payload that does not hold the fields fails as limit, a failed
 * require changes nothing, and a key's press, a message with no fields, is one no handler takes here. */
static void messages(void) {
    static const F edit_fields[] = {{"start", 1}, {"remove", 1}, {"insert", 2}};
    static const I inputs[] = {
        {"echo", NULL, PURE_KIND_MESSAGE, edit_fields + 2, 1},
        {"edit", NULL, PURE_KIND_MESSAGE, edit_fields, 3},
        {"guarded", NULL, PURE_KIND_MESSAGE, edit_fields, 3},
        KEY("tick", "Space"),
    };
    static const S states[] = {{"edits", 0}, {"sum", 0}};
    static const O code[] = {
        {FIELD, 0, 0}, {REPLY, 0, 0},                                                  /* 0 echo */
        {FIELD, 0, 0}, {FIELD, 1, 0}, {ADD, 0, 0}, {L, 1, 0}, {ADD, 0, 0}, {ST, 1, 0}, /* 2 edit */
        {FIELD, 2, 0}, {REPLY, 0, 0}, {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},                                 /* 14 guarded */
        {FIELD, 2, 0}, {LEN_, 0, 0}, {C, 0, 8}, {LE, 0, 0}, {REQ, 0, 0},
    };
    static const H handlers[] = {{1, 0, 2}, {3, 2, 12}, {5, 14, 9}};
    static const V views[] = {{"count", 0, 0}};
    Spec spec = {states, 2, inputs, 4, views, 0, handlers, 3, code, LEN(code), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    message_spec = spec;
    PureResult loaded = load(spec, &module_a);
    if (loaded != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    unsigned char buffer[64];
    CHECK(pure_app_message(&app, 0, (PureSpan){(const unsigned char *)"hello", 5}) == PURE_OK && replied(&app, "hello"));
    CHECK(pure_app_message(&app, 1, edit_payload(buffer, 2, 3, "xy")) == PURE_OK && replied(&app, "xy"));
    CHECK(app.values[0].num == 1 && app.values[1].num == 5);
    CHECK(pure_app_message(&app, 1, (PureSpan){buffer, 7}) == PURE_LIMIT && app.fault == PURE_FAULT_LIMIT);
    CHECK(pure_app_message(&app, 2, edit_payload(buffer, 0, 0, "123456789")) == PURE_LIMIT);
    CHECK(app.values[0].num == 1 && app.values[1].num == 5);
    CHECK(pure_app_message(&app, 2, edit_payload(buffer, 0, 0, "12345678")) == PURE_OK && app.values[0].num == 2);
    CHECK(pure_app_message(&app, 3, (PureSpan){0}) == PURE_OK && app.values[0].num == 2 && app.events == 4);
    pure_app_stop(&app);

    /* Verifier rules for typed operations. */
    static const O field_in_key[] = {{FIELD, 0, 0}, {ST, 0, 0}};
    static const H key_handler[] = {{7, 0, 2}};
    Spec bad = spec;
    bad.o = field_in_key; bad.no = 2; bad.h = key_handler; bad.nh = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "no such state, field")); /* a press holds no fields */
    static const O bytes_state[] = {{FIELD, 2, 0}, {ST, 0, 0}};
    static const H edit_handler[] = {{3, 0, 2}};
    bad.o = bytes_state; bad.no = 2; bad.h = edit_handler;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    static const O far_field[] = {{FIELD, 3, 0}, {REPLY, 0, 0}};
    bad.o = far_field; bad.h = edit_handler;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "no such state, field"));
    static const F unknown_type[] = {{"insert", 8}, {"start", 1}};
    static const I misplaced[] = {{"edit", NULL, PURE_KIND_MESSAGE, unknown_type, 2}};
    bad = (Spec){states, 1, misplaced, 1, views, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "message field"));
    static const H even[] = {{2, 0, 0}};
    bad = (Spec){states, 1, inputs, 1, views, 0, even, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "handler event"));
    static const V field_view[] = {{"v", 0, 1}};
    static const O field_only[] = {{FIELD, 0, 0}};
    bad = (Spec){states, 1, inputs, 2, field_view, 1, NULL, 0, field_only, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view with an effect"));
    /* A value may cross a join when every path brings the same stack. */
    static const O branch_value[] = {{C, 0, 1}, {C, 1, 1}, {JZ, 3, 0}, {ST, 0, 0}};
    static const O branch_mismatch[] = {{C, 0, 1}, {C, 1, 1}, {JZ, 4, 0}, {C, 0, 2}, {ST, 0, 0}};
    static const H frame_handler[] = {{0, 0, 4}};
    bad = (Spec){states, 1, inputs, 0, views, 0, frame_handler, 1, branch_value, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_OK);
    static const H frame_five[] = {{0, 0, 5}};
    bad.o = branch_mismatch; bad.no = 5; bad.h = frame_five;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "join with different stacks"));
}

/* Damaged message modules either fail to load or run messages safely. */
static void message_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, message_spec);
    uint32_t state = 0x9e3779b9u;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        unsigned flips = 1 + next_random(&state) % 3;
        for (unsigned f = 0; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
        unsigned char payload[32];
        for (unsigned e = 0; e < 12; ++e) {
            for (size_t k = 0; k < sizeof(payload); ++k) payload[k] = (unsigned char)next_random(&state);
            put32(payload, next_random(&state) % 12);
            put32(payload + 4, next_random(&state) % 4);
            PureSpan span = {payload, next_random(&state) % sizeof(payload)};
            uint32_t input = next_random(&state) % module_b.inputs;
            if (module_b.input[input].kind == PURE_KIND_MESSAGE) {
                if (pure_app_message(&app, input, span) == PURE_OK) {
                    size_t reply = 0;
                    CHECK(pure_app_reply(&app, count_bytes, &reply) == PURE_OK && reply <= 256);
                }
            } else (e & 1 ? release(&app, input) : press(&app, input));
            frame(&app);
            for (uint32_t s = 0; s < module_b.states; ++s) CHECK(isfinite(app.values[s].num));
        }
        pure_app_stop(&app);
    }
    printf("{\"message_module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

static Spec text_spec;

typedef struct { char text[256]; size_t size; } Text;

static bool text_span(void *context, PureSpan span) {
    Text *t = context;
    CHECK(t->size + span.size < sizeof(t->text));
    memcpy(t->text + t->size, span.data, span.size);
    t->size += span.size;
    t->text[t->size] = 0;
    return true;
}

static const char *view_text(PureApp *app, uint32_t view) {
    static Text t;
    t.size = 0;
    t.text[0] = 0;
    CHECK(pure_app_view_text(app, view, text_span, &t) == PURE_OK);
    return t.text;
}

static const char *state_text(const PureApp *app, uint32_t state) {
    static Text t;
    t.size = 0;
    t.text[0] = 0;
    CHECK(pure_draft_read(app->texts[state], 0, pure_draft_size(app->texts[state]), text_span, &t) == PURE_OK);
    return t.text;
}

/* A stored value's first four bytes (or fewer). */
static const char *read_state(const PureDraft *draft) {
    static Text t;
    t.size = 0;
    size_t size = pure_draft_size(draft) < 4 ? pure_draft_size(draft) : 4;
    CHECK(pure_draft_read(draft, 0, size, text_span, &t) == PURE_OK);
    return t.text;
}

static double number_view(PureApp *app, uint32_t view) {
    double value;
    CHECK(pure_app_view(app, view, &value));
    return value;
}

enum { CUL = PURE_OP_CUR_LOAD, CS = PURE_OP_CUR_STORE, CM = PURE_OP_CUR_MOVE, TI = TEST_TEXT_IN,
       TINS = PURE_OP_TEXT_INSERT, TREM = PURE_OP_TEXT_REMOVE, TL = PURE_OP_TEXT_LOAD, TK = PURE_OP_TEXT_CONST,
       CHR = PURE_OP_CHARS, NT = PURE_OP_NUM_TEXT, CAT = PURE_OP_CONCAT, TLN = PURE_OP_TEXT_LINE,
       CC = PURE_OP_CUR_COUNT, CST = PURE_OP_CUR_START };

/* A small text editor module: states edits (num), note (text), at (cursor in
 * note), title (text). The runtime keeps at on character boundaries and
 * moves it with edits; a failed event restores text and cursor. */
static void texts(void) {
    static const S nums[] = {{"edits", 0}};
    static const T textual[] = {{"note", 1, 0}, {"at", 2, 1}, {"title", 1, 1}};
    static const char *const constants[] = {("\xea\xb0\x80" "a\nbc"), /* apart: \x80a would be one escape */
                                            "\xeb\xa9\x94\xeb\xaa\xa8", "XYZ",
                                            " \xc2\xb7 ", "\xec\x9e\x90"};
    static const I inputs[] = {
        {"typed", NULL, TEXT_INPUT, NULL, 0}, KEY("left", "ArrowLeft"), KEY("right", "ArrowRight"),
        KEY("up", "ArrowUp"), KEY("down", "ArrowDown"), KEY("back", "Backspace"), KEY("home", "Home"), KEY("bad", "KeyB"),
    };
    static const O code[] = {
        {CUL, 2, 0}, {TI, 0, 0}, {TINS, 1, 0}, {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},  /* 0 typed */
        {CUL, 2, 0}, {C, 0, -1}, {CM, IN(1, 0), 0}, {CS, 2, 0},                              /* 7 left */
        {CUL, 2, 0}, {C, 0, 1}, {CM, IN(1, 0), 0}, {CS, 2, 0},                               /* 11 right */
        {CUL, 2, 0}, {C, 0, -1}, {CM, IN(1, 1), 0}, {CS, 2, 0},                              /* 15 up */
        {CUL, 2, 0}, {C, 0, 1}, {CM, IN(1, 1), 0}, {CS, 2, 0},                               /* 19 down */
        {CUL, 2, 0}, {C, 0, -1}, {CM, IN(1, 0), 0}, {CUL, 2, 0}, {TREM, 1, 0},                /* 23 back */
        {CST, 1, 0}, {CS, 2, 0},                                                            /* 28 home */
        {CUL, 2, 0}, {TK, 2, 0}, {TINS, 1, 0}, {C, 0, 1}, {C, 0, 0}, {DIV, 0, 0}, {ST, 0, 0}, /* 30 bad */
        {TL, 1, 0}, {CHR, 0, 0},                                                            /* 37 view chars */
        {CUL, 2, 0}, {CC, IN(1, 0), 0},                                                      /* 39 view offset */
        {CUL, 2, 0}, {CC, IN(1, 1), 0},                                                      /* 41 view line_no */
        {CUL, 2, 0}, {TLN, 1, 0},                                                            /* 43 view line */
        {TL, 3, 0}, {TK, 3, 0}, {CAT, 0, 0}, {TL, 1, 0}, {CHR, 0, 0}, {NT, 0, 0}, {CAT, 0, 0},
        {TK, 4, 0}, {CAT, 0, 0},                                                            /* 45 view header */
        {C, 0, 1}, {C, 0, 3}, {DIV, 0, 0}, {NT, 0, 0},                                      /* 54 view ratio */
    };
    static const H handlers[] = {{1, 0, 7}, {3, 7, 4}, {5, 11, 4}, {7, 15, 4}, {9, 19, 4}, {11, 23, 5},
                                 {13, 28, 2}, {15, 30, 7}};
    static const V number_views[] = {{"chars", 37, 2}, {"offset", 39, 2}, {"line_no", 41, 2}};
    static const V text_views[] = {{"line", 43, 2}, {"header", 45, 9}, {"ratio", 54, 4}};
    Spec spec = {nums, 1, inputs, LEN(inputs), number_views, 3, handlers, LEN(handlers), code, LEN(code),
                 NULL, 0, textual, 3, constants, LEN(constants), text_views, 3, NULL, 0, NULL, 0};
    text_spec = spec;
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(!strcmp(state_text(&app, 1), "\xea\xb0\x80" "a\nbc") && app.values[2].num == 0);
    for (int i = 0; i < 6; ++i) CHECK(press(&app, 2) == PURE_OK);
    CHECK(app.values[2].num == 7);                               /* stops at the end */
    CHECK(number_view(&app, 0) == 5 && number_view(&app, 2) == 1 && !strcmp(view_text(&app, 3), "bc"));
    CHECK(press(&app, 3) == PURE_OK && app.values[2].num == 4);   /* up keeps column 2 */
    const char *han = "\xed\x95\x9c";
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)han, 3}) == PURE_OK);
    CHECK(!strcmp(state_text(&app, 1), "\xea\xb0\x80" "a\xed\x95\x9c\nbc") && app.values[2].num == 7 && app.values[0].num == 1);
    CHECK(press(&app, 5) == PURE_OK && app.values[2].num == 4);   /* back over 3 bytes */
    CHECK(press(&app, 5) == PURE_OK && app.values[2].num == 3);
    CHECK(!strcmp(state_text(&app, 1), "\xea\xb0\x80\nbc"));
    CHECK(press(&app, 1) == PURE_OK && app.values[2].num == 0);
    CHECK(press(&app, 1) == PURE_OK && app.values[2].num == 0);   /* stops at the start */
    CHECK(press(&app, 5) == PURE_OK && app.values[2].num == 0);   /* nothing before */
    CHECK(press(&app, 4) == PURE_OK && app.values[2].num == 4);   /* down to column 0 */
    /* A failing event restores the text, the cursor and the states. */
    CHECK(press(&app, 7) == PURE_INVALID && app.fault == PURE_FAULT_DIVIDE);
    CHECK(!strcmp(state_text(&app, 1), "\xea\xb0\x80\nbc") && app.values[2].num == 4 && app.values[0].num == 1);
    CHECK(!strcmp(view_text(&app, 4), "\xeb\xa9\x94\xeb\xaa\xa8 \xc2\xb7 4\xec\x9e\x90"));
    CHECK(!strcmp(view_text(&app, 5), "0.3333333333333333"));
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"\xff", 1}) == PURE_INVALID);
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"\xed\xa0\x80", 3}) == PURE_INVALID); /* surrogate */
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"\xf0\x9f\x98\x80", 4}) == PURE_OK);
    CHECK(app.values[2].num == 8 && number_view(&app, 1) == 3);   /* offset in characters */
    CHECK(press(&app, 1) == PURE_OK && app.values[2].num == 4);  /* back over the emoji */
    CHECK(press(&app, 6) == PURE_OK && app.values[2].num == 0);
    /* Replacement keeps the text and its cursor by name. */
    static const S fresh[] = {{"fresh", 7}};
    static const T kept[] = {{"note", 1, 0}, {"at", 2, 1}};
    static const char *const other[] = {"ignored"};
    Spec next = {fresh, 1, inputs, 0, number_views, 0, handlers, 0, code, 0, NULL, 0, kept, 2, other, 1, text_views, 0, NULL, 0, NULL, 0};
    CHECK(load(next, &module_b) == PURE_OK);
    CHECK(press(&app, 2) == PURE_OK && app.values[2].num == 3);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK);
    CHECK(app.values[0].num == 7 && app.values[2].num == 3 && !strcmp(state_text(&app, 1), "\xea\xb0\x80\n\xf0\x9f\x98\x80" "bc"));
    pure_app_stop(&app);

    /* Verification of text operations. */
    static const T two[] = {{"one", 1, 0}, {"two", 1, 0}, {"c", 2, 1}};
    static const O wrong_text[] = {{CUL, 3, 0}, {TK, 0, 0}, {TINS, 2, 0}};
    static const H frame[] = {{0, 0, 3}};
    Spec bad = {nums, 1, inputs, 0, number_views, 0, frame, 1, wrong_text, 3, NULL, 0, two, 3, constants, 1, text_views, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "cursor of another text"));
    static const O input_in_frame[] = {{CUL, 3, 0}, {TI, 0, 0}, {TINS, 1, 0}};
    bad.o = input_in_frame;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type")); /* a frame's field is its dt */
    static const O store_text[] = {{TK, 0, 0}, {ST, 0, 0}};
    static const H frame2[] = {{0, 0, 2}};
    bad.o = store_text; bad.no = 2; bad.h = frame2;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    static const O load_text[] = {{L, 1, 0}, {ST, 0, 0}};
    bad.o = load_text;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "no such state"));
    static const V text_as_number[] = {{"v", 0, 1}};
    static const O constant_only[] = {{TK, 0, 0}};
    bad = (Spec){nums, 1, inputs, 0, text_as_number, 1, NULL, 0, constant_only, 1, NULL, 0, two, 3, constants, 1, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view must leave one value of its type"));
    static const T cursor_on_number[] = {{"c", 2, 0}};
    bad = (Spec){nums, 1, inputs, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, cursor_on_number, 1, constants, 1, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "state reference"));
    static const char *const broken[] = {"\xc0\xaf"};
    bad = (Spec){nums, 1, inputs, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, broken, 1, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "text constant"));
}

static bool ignore_span(void *context, PureSpan span) {
    (void)context;
    CHECK(pure_utf8_valid(span) || span.size);
    return true;
}

/* Damaged text modules either fail to load or edit text safely: every cursor
 * stays within its text and every text stays valid UTF-8. */
static void text_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, text_spec);
    static const char *const words[] = {"a", "\xea\xb0\x80", "\n", "\xf0\x9f\x98\x80", "xy\nz", ""};
    uint32_t state = 0x1b873593u;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        unsigned flips = 1 + next_random(&state) % 3;
        for (unsigned f = 0; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        if (pure_app_start(&app, &module_b, (PureData){0}) != PURE_OK) continue;
        for (unsigned e = 0; e < 16; ++e) {
            uint32_t input = next_random(&state) % 8;
            if (module_b.input[input].binding == PURE_BIND_TEXT) {
                const char *word = words[next_random(&state) % LEN(words)];
                type_in(&app, input, (PureSpan){(const unsigned char *)word, strlen(word)});
            } else if (module_b.input[input].binding == PURE_BIND_PRESS) press(&app, input);
            else frame(&app);
            for (uint32_t v = 0; v < module_b.views; ++v) {
                double value;
                if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_view_text(&app, v, ignore_span, NULL);
                else pure_app_view(&app, v, &value);
            }
            for (uint32_t s = 0; s < module_b.states; ++s) {
                if (module_b.state_type[s] == PURE_STATE_CURSOR) {
                    PureDraft *text = app.texts[module_b.state_ref[s]];
                    size_t length = pure_draft_size(text), at = (size_t)app.values[s].num;
                    CHECK(app.values[s].num >= 0 && at <= length && app.values[s].num == (double)at);
                    if (at < length) { /* never inside a multi-byte character */
                        Text t = {{0}, 0};
                        pure_draft_read(text, at, 1, text_span, &t);
                        CHECK(((unsigned char)t.text[0] & 0xC0) != 0x80);
                    }
                } else if (module_b.state_type[s] == PURE_STATE_TEXT) {
                    unsigned utf8 = 0;
                    bool ok = true;
                    Text t = {{0}, 0};
                    if (pure_draft_size(app.texts[s]) < 200) {
                        pure_draft_read(app.texts[s], 0, pure_draft_size(app.texts[s]), text_span, &t);
                        ok = pure_utf8_step(&utf8, (PureSpan){(const unsigned char *)t.text, t.size}) &&
                             pure_utf8_complete(utf8);
                    }
                    CHECK(ok);
                } else CHECK(isfinite(app.values[s].num));
            }
        }
        pure_app_stop(&app);
    }
    printf("{\"text_module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

static Spec list_spec;

enum { LC = PURE_OP_LIST_COUNT, LA = PURE_OP_LIST_APPEND, LI = PURE_OP_LIST_INSERT, LR = PURE_OP_LIST_REMOVE,
       IG = PURE_OP_ITEM_GET, IS = PURE_OP_ITEM_SET, XL = PURE_OP_INDEX_LOAD, XS = PURE_OP_INDEX_STORE,
       XM = PURE_OP_INDEX_MOVE, XF = PURE_OP_INDEX_FIRST, XE = PURE_OP_INDEX_LAST, XN = PURE_OP_INDEX_NUM,
       NOT = PURE_OP_NOT, TITLE = 1, DONE = 1 | 1u << 16 };

static const char *item_title(const PureApp *app, uint32_t list, size_t at) {
    static char title[64];
    PureCell cell = pure_list_get(app->lists[list], at, 0);
    CHECK(cell.size < sizeof(title));
    if (cell.size) memcpy(title, cell.text, cell.size);
    title[cell.size] = 0;
    return title;
}

/* A task list: made (num), tasks (list of task {title, done}), at (index of
 * tasks). Indices follow their item across inserts and removes; a failed
 * event undoes every list change. */
/* ---- Lists as persistent trees (module-list.c): a model array beside a list
 * of thousands of items, changed by events that are committed or undone at
 * random, with a stored copy (a draft) kept byte for byte, shares (a
 * snapshot's copies) that keep what they shared while the list changes on,
 * and a keyed list searched by key. */

typedef struct { double key; char text[12]; size_t size; } ModelItem;
typedef struct { ModelItem *items; size_t count, capacity; } Model;

static void model_insert(Model *m, size_t at, ModelItem item) {
    if (m->count == m->capacity) {
        m->capacity = m->capacity ? 2 * m->capacity : 64;
        m->items = realloc(m->items, m->capacity * sizeof(*m->items));
        CHECK(m->items);
    }
    memmove(m->items + at + 1, m->items + at, (m->count - at) * sizeof(*m->items));
    m->items[at] = item;
    ++m->count;
}

static void model_copy(Model *to, const Model *from) {
    to->count = from->count;
    if (to->capacity < from->count) {
        to->capacity = from->capacity;
        to->items = realloc(to->items, to->capacity * sizeof(*to->items));
        CHECK(to->items);
    }
    if (from->count) memcpy(to->items, from->items, from->count * sizeof(*to->items));
}

static bool same_item(const Model *m, size_t i, double key, PureSpan text) {
    return key == m->items[i].key && text.size == m->items[i].size && (!text.size || !memcmp(text.data, m->items[i].text, text.size));
}

/* The items by position, and run after run from the first and from a middle one. */
static bool same_items(const PureList *list, const Model *m) {
    if (pure_list_count(list) != m->count) return false;
    for (size_t i = 0; i < m->count; ++i) {
        PureCell key = pure_list_get(list, i, 0), text = pure_list_get(list, i, 1);
        if (!same_item(m, i, key.num, (PureSpan){text.text, text.size})) return false;
    }
    PureRun run;
    for (size_t from = 0; from < m->count; from += m->count / 2 + 1) {
        size_t at = 0;
        bool more = pure_list_run(list, from, &run);
        if (!more || from < run.start || from >= run.start + run.count) return false;
        for (at = run.start; more; more = pure_list_next(list, &run)) {
            if (run.start != at || !run.count || run.count > PURE_LIST_RUN) return false;
            for (unsigned i = 0; i < run.count; ++i, ++at)
                if (!same_item(m, at, run.column[0].numbers[i], run.column[1].texts[i])) return false;
        }
        if (at != m->count) return false;
    }
    return !pure_list_run(list, m->count, &run);
}

typedef struct { unsigned char *bytes; size_t size, capacity; } Grown;

static bool collect_bytes(void *context, PureSpan span) {
    Grown *b = context;
    if (b->size + span.size > b->capacity) {
        b->capacity = 2 * (b->size + span.size);
        b->bytes = realloc(b->bytes, b->capacity);
        CHECK(b->bytes);
    }
    if (span.size) memcpy(b->bytes + b->size, span.data, span.size); /* none: a save of changes all undone */
    b->size += span.size;
    return true;
}

/* The stored form of the model: a number's binary64 bits, a text's u32le length and bytes. */
static bool stored_as(const PureList *list, const Model *m) {
    Grown got = {pure_list_size(list) ? malloc(pure_list_size(list)) : NULL, pure_list_size(list), 0};
    CHECK(got.bytes || !got.size);
    pure_list_encode(list, got.bytes);
    size_t at = 0;
    bool same = true;
    for (size_t i = 0; i < m->count && same; ++i) {
        uint64_t bits, size = 0;
        memcpy(&bits, &m->items[i].key, 8);
        for (unsigned k = 0; k < 8; ++k) same = same && at + k < got.size && got.bytes[at + k] == (unsigned char)(bits >> (8 * k));
        at += 8;
        for (unsigned k = 0; k < 4 && at + k < got.size; ++k) size |= (uint64_t)got.bytes[at + k] << (8 * k);
        at += 4;
        same = same && size == m->items[i].size && at + size <= got.size && !memcmp(got.bytes + at, m->items[i].text, size);
        at += size;
    }
    same = same && at == got.size;
    free(got.bytes);
    return same;
}

/* A list read from stored items and given the records stored after them. */
static PureList *stored_list(const Grown *stored, size_t items) {
    static const uint8_t text_fields[2] = {0, 1};
    PureList *list = pure_list_new(2, text_fields);
    CHECK(list && pure_list_read(list, stored->bytes, items) == PURE_OK);
    if (pure_list_replay(list, stored->bytes + items, stored->size - items) != PURE_OK) {
        pure_list_free(list);
        return NULL;
    }
    return list;
}

/* A node no copy reads any more comes back to its list (pure_retired_reuse):
 * the next node the list makes is that one, and a copy still held reads
 * what it shared. */
static void retired_come_back(void) {
    static const uint8_t numbers[1] = {0};
    PureList *list = pure_list_new(1, numbers);
    CHECK(list);
    for (unsigned i = 0; i < 8; ++i) CHECK(pure_list_insert(list, i, &(PureCell){.num = i}, NULL) == PURE_OK);
    PureRetired retired[2] = {{0}};
    PureRun run;
    PureList *older = pure_list_share(list, &retired[0], 1);
    CHECK(older && pure_list_run(list, 0, &run));
    const void *first = run.path[run.depth]; /* the one leaf, which the copy reads */
    CHECK(pure_list_set(list, 0, 0, (PureCell){.num = 100}, NULL) == PURE_OK); /* the list copies it */
    CHECK(pure_list_run(list, 0, &run) && run.path[run.depth] != first);
    PureList *newer = pure_list_share(list, &retired[1], 2);
    CHECK(newer);
    pure_list_free(older); /* no copy reads the first leaf now: it comes back */
    pure_retired_reuse(&retired[0], &list, 1);
    CHECK(pure_list_set(list, 1, 0, (PureCell){.num = 101}, NULL) == PURE_OK); /* a copy of the second, made of it */
    CHECK(pure_list_run(list, 0, &run) && run.path[run.depth] == first);
    CHECK(pure_list_get(list, 0, 0).num == 100 && pure_list_get(list, 1, 0).num == 101);
    CHECK(pure_list_get(newer, 0, 0).num == 100 && pure_list_get(newer, 1, 0).num == 1);
    pure_list_free(newer);
    pure_list_free(list);
    pure_retired_free(&retired[0]);
    pure_retired_free(&retired[1]);
}

/* ---- A keyed list's keys as a set, and fingers (docs/design/020): a list
 * keeping its keys as a set beside its tree answers as a model array does at
 * every step of a random run of adds, removes and key changes (some undone),
 * searches by key, reads by position and clears. Its keys go from bits to a
 * table (a key not a small whole number), leave a table's runs from their
 * middle, and grow bits past what a clear keeps; shares (a snapshot's copies,
 * the same list as it was) and other lists read between, so a finger kept
 * for one is never taken for another. */

static size_t model_lower(const Model *m, double key) {
    size_t low = 0, high = m->count;
    while (low < high) {
        size_t middle = (low + high) / 2;
        if (m->items[middle].key < key) low = middle + 1;
        else high = middle;
    }
    return low;
}

/* A key the set keeps as a bit. */
static bool small_whole(double key) { return key >= 0 && key < 4194304 && floor(key) == key; }

static bool model_has(const Model *m, double key) {
    size_t at = model_lower(m, key);
    return at < m->count && m->items[at].key == key;
}

/* Position at read as the model has it, by get, and the search for its key. */
static bool reads_as(const PureList *list, const Model *m, size_t at) {
    PureCell key = pure_list_get(list, at, 0), text = pure_list_get(list, at, 1);
    bool found;
    return same_item(m, at, key.num, (PureSpan){text.text, text.size}) &&
           pure_list_seek(list, 0, (PureCell){.num = m->items[at].key}, &found) == at && found;
}

static void key_sets(void) {
    static const uint8_t fields[2] = {PURE_CELL_NUMBER, PURE_CELL_TEXT};
    enum { ROUNDS = 120000, OTHERS = 4 };
    uint32_t seed = 0x6b657973u;
    PureList *list = pure_list_new(2, fields), *others[OTHERS], *copy = NULL;
    PureRetired retired = {0};
    PureUndo undo = {0};
    Model model = {0}, shared = {0};
    CHECK(list && pure_list_keyed(list, 0) == PURE_OK);
    /* Items there before it keeps a set: the set starts with them. */
    for (unsigned i = 0; i < 300; ++i) {
        double key = (double)(i * 7);
        PureCell cells[2] = {{.num = key}, {.text = (unsigned char *)"a", .size = 1}};
        CHECK(pure_list_insert(list, i, cells, NULL) == PURE_OK);
        model_insert(&model, i, (ModelItem){key, "a", 1});
    }
    CHECK(pure_list_hashed(list) && pure_list_hashed(list) && pure_list_extra(list) > 0);
    bool found;
    CHECK(pure_list_contains(list, 7, &found) && found && pure_list_contains(list, 8, &found) && !found);
    CHECK(pure_list_contains(list, -0.0, &found) && found); /* -0 is the key 0 */
    for (unsigned o = 0; o < OTHERS; ++o) { /* other lists, read between: key i at i */
        CHECK((others[o] = pure_list_new(2, fields)) && pure_list_keyed(others[o], 0) == PURE_OK);
        for (unsigned i = 0; i < 2000; ++i)
            CHECK(pure_list_insert(others[o], i, (PureCell[]){{.num = i + o}, {.size = 0}}, NULL) == PURE_OK);
    }
    {
        PureList *texts = pure_list_new(2, (const uint8_t[]){PURE_CELL_TEXT, PURE_CELL_NUMBER});
        CHECK(texts && pure_list_keyed(texts, 0) == PURE_OK && !pure_list_hashed(texts) && !pure_list_contains(texts, 1, &found));
        pure_list_free(texts);
    }
    size_t adds = 0, removes = 0, changes = 0, undone = 0, clears = 0, tables = 0, shares = 0;
    bool table = false;
    for (unsigned round = 0; round < ROUNDS; ++round) {
        /* The keys: small whole ones (bits); some past what a clear keeps;
         * then quarters too (a table), dense, so runs are long and removes
         * from their middle many; then whole ones past the bits. */
        unsigned phase = round / (ROUNDS / 4), r = next_random(&seed);
        double key = phase == 0   ? (double)(r % 30000)
                     : phase == 1 ? (r % 997 ? (double)(r % 30000) : (double)(r % 4000000))
                     : phase == 2 ? (double)(r % 24000) / 4
                                  : (r % 5 ? (double)(r % 30000) : 4194304.0 + (double)(r % 100000));
        if (phase == 2 && r % 7 == 0) key = -key; /* negative keys too */
        CHECK(pure_list_contains(list, key, &found) && found == model_has(&model, key));
        unsigned op = next_random(&seed) % 16;
        bool undoing = next_random(&seed) % 9 == 0;
        if (op < 7) { /* add */
            char text[12];
            size_t size = (size_t)snprintf(text, sizeof(text), "%u", round % 100000);
            PureCell cells[2] = {{.num = key}, {.text = (unsigned char *)text, .size = size}};
            size_t at, low = model_lower(&model, key);
            bool exists;
            CHECK(pure_list_add(list, cells, undoing ? &undo : NULL, &at, &exists) == PURE_OK);
            CHECK(at == low && exists == found);
            if (!exists && undoing) {
                pure_undo_rollback(&undo, 0);
                ++undone;
                CHECK(pure_list_contains(list, key, &found) && !found && pure_list_count(list) == model.count);
            } else if (!exists) {
                ModelItem item = {key, {0}, size};
                memcpy(item.text, text, size);
                model_insert(&model, at, item);
                ++adds;
                if (!table && !small_whole(key)) {
                    table = true, ++tables; /* a table: at most half full */
                    CHECK(pure_list_extra(list) >= 2 * model.count * sizeof(uint64_t));
                }
            }
            pure_undo_commit(&undo);
        } else if (op < 10 && model.count) { /* remove */
            size_t at = next_random(&seed) % model.count;
            double gone = model.items[at].key;
            CHECK(pure_list_remove(list, at, undoing ? &undo : NULL) == PURE_OK);
            CHECK(pure_list_contains(list, gone, &found) && !found);
            if (undoing) {
                pure_undo_rollback(&undo, 0);
                ++undone;
                CHECK(pure_list_contains(list, gone, &found) && found && reads_as(list, &model, at));
            } else {
                memmove(model.items + at, model.items + at + 1, (model.count - at - 1) * sizeof(*model.items));
                --model.count;
                ++removes;
            }
            pure_undo_commit(&undo);
        } else if (op < 12 && model.count) { /* a key changed to one between its neighbours */
            size_t at = next_random(&seed) % model.count;
            double was = model.items[at].key, low = at ? model.items[at - 1].key : was - 4,
                   high = at + 1 < model.count ? model.items[at + 1].key : was + 4;
            double to = phase == 2 ? low + (high - low) * (double)(1 + next_random(&seed) % 3) / 4
                                   : floor(low) + 1 + (double)(next_random(&seed) % 3);
            if (to > low && to < high && (phase == 2 || to >= 0)) {
                CHECK(pure_list_set(list, at, 0, (PureCell){.num = to}, undoing ? &undo : NULL) == PURE_OK);
                CHECK(pure_list_contains(list, to, &found) && found);
                CHECK(to == was || (pure_list_contains(list, was, &found) && !found));
                if (undoing) {
                    pure_undo_rollback(&undo, 0);
                    ++undone;
                    CHECK(pure_list_contains(list, was, &found) && found);
                    CHECK(to == was || (pure_list_contains(list, to, &found) && !found));
                } else {
                    model.items[at].key = to;
                    ++changes;
                    if (!table && !small_whole(to)) table = true, ++tables;
                }
                CHECK(reads_as(list, &model, at));
                pure_undo_commit(&undo);
            }
        } else if (op < 14) { /* a search, and the items around what it found */
            size_t at = pure_list_seek(list, 0, (PureCell){.num = key}, &found);
            CHECK(at == model_lower(&model, key) && found == model_has(&model, key));
            for (size_t i = at ? at - 1 : 0; i < at + 2 && i < model.count; ++i) CHECK(reads_as(list, &model, i));
        } else if (model.count) { /* items read in order from one */
            size_t at = next_random(&seed) % model.count;
            for (size_t i = at; i < at + 40 && i < model.count; ++i) {
                PureCell k = pure_list_get(list, i, 0), t = pure_list_get(list, i, 1);
                CHECK(same_item(&model, i, k.num, (PureSpan){t.text, t.size}));
            }
        }
        /* Another list read between: the finger is another's then. */
        unsigned o = next_random(&seed) % OTHERS, i = next_random(&seed) % 2000;
        CHECK(pure_list_get(others[o], i, 0).num == i + o);
        CHECK(pure_list_seek(others[o], 0, (PureCell){.num = i + o + 0.5}, &found) == i + 1 && !found);
        /* A share: the list as it was, read beside it while it changes. */
        if (copy) {
            CHECK(pure_list_count(copy) == shared.count && !pure_list_contains(copy, key, &found));
            if (shared.count) CHECK(reads_as(copy, &shared, next_random(&seed) % shared.count));
            size_t at = pure_list_seek(copy, 0, (PureCell){.num = key}, &found);
            CHECK(at == model_lower(&shared, key) && found == model_has(&shared, key));
        }
        if (round % 6000 == 3000) {
            if (copy) {
                CHECK(same_items(copy, &shared));
                pure_list_free(copy);
            }
            CHECK((copy = pure_list_share(list, &retired, round + 1)) && !pure_list_hashed(copy));
            model_copy(&shared, &model);
            ++shares;
        }
        if (round % 9973 == 9972) { /* cleared: an event's list begins each event empty */
            CHECK(same_items(list, &model));
            for (size_t k = 0; k < model.count; ++k) CHECK(pure_list_contains(list, model.items[k].key, &found) && found);
            pure_list_clear(list);
            model.count = 0, table = false, ++clears;
            CHECK(pure_list_count(list) == 0 && pure_list_contains(list, key, &found) && !found);
        }
    }
    CHECK(same_items(list, &model));
    for (size_t k = 0; k < model.count; ++k) CHECK(pure_list_contains(list, model.items[k].key, &found) && found);
    CHECK(adds > 10000 && removes > 5000 && changes > 1000 && undone > 1000 && tables >= 2 && clears >= 10);
    if (copy) pure_list_free(copy);
    pure_list_free(list);
    for (unsigned o = 0; o < OTHERS; ++o) pure_list_free(others[o]);
    pure_retired_free(&retired);
    pure_undo_free(&undo);
    free(model.items);
    free(shared.items);
    printf("{\"key_sets\":{\"adds\":%zu,\"removes\":%zu,\"changes\":%zu,\"undone\":%zu,\"tables\":%zu,\"clears\":%zu,\"shares\":%zu}}\n",
           adds, removes, changes, undone, tables, clears, shares);
}

/* A stored keyed list adds by key too (an append to it, as an event's):
 * what it journals after the items stored whole makes the list again, with
 * adds of keys it has (no record), adds undone (their records forgotten),
 * removes and key changes among them. */
static void keyed_journal(void) {
    static const uint8_t fields[2] = {PURE_CELL_NUMBER, PURE_CELL_TEXT};
    uint32_t seed = 0x6a6f7572u;
    PureList *list = pure_list_new(2, fields);
    CHECK(list && pure_list_keyed(list, 0) == PURE_OK);
    pure_list_journal(list, true);
    Grown stored = {0};
    size_t stored_items = 0, adds = 0, had = 0, undone = 0, restarts = 0;
    PureUndo undo = {0};
    Model model = {0}, before = {0};
    for (unsigned event = 0; event < 3000; ++event) {
        size_t mark = undo.count, journal = pure_list_changes(list).size;
        model_copy(&before, &model);
        for (unsigned change = 1 + (unsigned)(next_random(&seed) % 12); change--;) {
            unsigned roll = (unsigned)(next_random(&seed) % 100);
            if (roll < 60 || !model.count) {
                ModelItem item = {(double)(next_random(&seed) % 20000) / 2 - 2000, "", next_random(&seed) % 11};
                for (size_t k = 0; k < item.size; ++k) item.text[k] = (char)('a' + next_random(&seed) % 26);
                PureCell cells[2] = {{.num = item.key}, {.text = (unsigned char *)item.text, .size = item.size}};
                size_t at;
                bool exists;
                CHECK(pure_list_add(list, cells, &undo, &at, &exists) == PURE_OK);
                CHECK(at == model_lower(&model, item.key) && exists == model_has(&model, item.key));
                if (exists) ++had;
                else model_insert(&model, at, item), ++adds;
            } else if (roll < 85) {
                size_t at = next_random(&seed) % model.count;
                CHECK(pure_list_remove(list, at, &undo) == PURE_OK);
                memmove(model.items + at, model.items + at + 1, (model.count - at - 1) * sizeof(*model.items));
                --model.count;
            } else { /* a key changed to one between its neighbours */
                size_t at = next_random(&seed) % model.count;
                double low = at ? model.items[at - 1].key : model.items[at].key - 1,
                       high = at + 1 < model.count ? model.items[at + 1].key : model.items[at].key + 1;
                double to = low + (high - low) / 2;
                if (to > low && to < high) {
                    CHECK(pure_list_set(list, at, 0, (PureCell){.num = to}, &undo) == PURE_OK);
                    model.items[at].key = to;
                }
            }
        }
        if (next_random(&seed) % 5 == 0) { /* undone: the list and its journal as before */
            pure_undo_rollback(&undo, mark);
            pure_list_forget(list, journal);
            model_copy(&model, &before);
            ++undone;
        } else
            pure_undo_commit(&undo);
        if (event % 3 == 0) { /* a save: its records after the stored ones, or now and then the items whole */
            if (event % 120 == 0) {
                stored.size = 0;
                Grown whole = {malloc(pure_list_size(list) + 1), 0, 0};
                CHECK(whole.bytes);
                pure_list_encode(list, whole.bytes);
                collect_bytes(&stored, (PureSpan){whole.bytes, pure_list_size(list)});
                free(whole.bytes);
                stored_items = pure_list_size(list);
            } else
                collect_bytes(&stored, pure_list_changes(list));
            pure_list_forget(list, 0);
            if (event % 17 == 0) { /* what a restart finds is the list as it is */
                PureList *restarted = stored_list(&stored, stored_items);
                CHECK(restarted && same_items(restarted, &model));
                pure_list_free(restarted);
                ++restarts;
            }
        }
    }
    CHECK(same_items(list, &model) && adds > 5000 && had > 500 && undone > 400 && restarts > 40);
    pure_list_free(list);
    pure_undo_free(&undo);
    free(stored.bytes);
    free(model.items);
    free(before.items);
    printf("{\"keyed_journal\":{\"adds\":%zu,\"had\":%zu,\"undone\":%zu,\"restarts\":%zu}}\n", adds, had, undone, restarts);
}

/* An event's list in arrays (docs/design/021): beside a list that is a tree
 * alone, the same random run of changes and questions gets the same answers
 * at every step, whatever the arrays are then (FLAT, DENSE, or a tree after
 * all): adds by key (where asked and not), inserts and removes anywhere,
 * changes of a text and of a key, finds, reads by position and run by run,
 * the field found by key, clears between events. Keys run small and whole
 * (DENSE), past what DENSE may hold, and fractional (then the set is a
 * table), so every change of form happens, back and forth. */
static void same_list(const PureList *a, const PureList *t) {
    CHECK(pure_list_count(a) == pure_list_count(t) && pure_list_size(a) == pure_list_size(t));
    size_t n = pure_list_count(t);
    for (size_t i = 0; i < n; i += 1 + i / 64) {
        PureCell x = pure_list_get(a, i, 0), y = pure_list_get(t, i, 0), u = pure_list_get(a, i, 1), v = pure_list_get(t, i, 1),
                 w = pure_list_get(a, i, 2), z = pure_list_get(t, i, 2);
        CHECK(x.i64 == y.i64 && u.size == v.size && (!u.size || !memcmp(u.text, v.text, u.size)) && w.i64 == z.i64);
    }
}

/* A third field's number: in some events small, in some large, in some
 * anything (fractions, -0, below 0), so its column narrows and widens
 * (docs/design/022). */
static double some_number(unsigned event, uint32_t r) {
    switch (event % 4) {
    case 0: case 3: return (double)(r % 250);
    case 1: return (double)(r % 4000000000u);
    default: return r % 5 == 0 ? -0.0 : r % 5 == 1 ? -(double)(r % 77) : r % 5 == 2 ? (double)(r % 1000) / 8 : (double)(r % 300);
    }
}

/* An item into a list keyed by its text field 0, as the executor does: added at once (HASHED; not when where it went is
 * asked, as an index state asks), else found and inserted. */
static PureResult text_add(PureList *list, const PureCell *cells, bool ask, bool *exists) {
    size_t where;
    PureResult result = pure_list_add(list, cells, NULL, ask ? &where : NULL, exists);
    if (result != PURE_INVALID) return result;
    size_t at = pure_list_seek(list, 0, cells[0], exists);
    return *exists ? PURE_OK : pure_list_insert(list, at, cells, NULL);
}

/* An event's list keyed by a text (HASHED by its texts' hashes, docs/design
 * 023) against a tree keyed so: adds, has, a field by key, a set where its
 * key was found, positions, runs, removes, and the event's end. */
static void text_keys_equivalence(void) {
    static const uint8_t fields[3] = {PURE_CELL_TEXT, PURE_CELL_NUMBER, PURE_CELL_TEXT};
    uint32_t seed = 0x74657874u;
    size_t hashed = 0, steps = 0;
    PureList *a = pure_list_new(3, fields), *t = pure_list_new(3, fields);
    CHECK(a && t && pure_list_keyed(a, 0) == PURE_OK && pure_list_keyed(t, 0) == PURE_OK && pure_list_arrays(a));
    for (unsigned event = 0; event < 120; ++event) {
        unsigned changes = 20 + next_random(&seed) % (event % 5 == 0 ? 3000 : 300), words = 1 + next_random(&seed) % 2000;
        for (unsigned c = 0; c < changes; ++c, ++steps) {
            uint32_t r = next_random(&seed);
            char key[24], other[16];
            size_t size = (size_t)snprintf(key, sizeof(key), r % 7 ? "w%u" : "%u-word", (r >> 3) % words);
            size_t other_size = (size_t)snprintf(other, sizeof(other), "o%u", r % 97);
            PureCell cells[3] = {{.text = (unsigned char *)key, .size = size}, {.num = (double)(r % 1000)},
                                 {.text = (unsigned char *)other, .size = r % 5 ? other_size : 0}};
            size_t n = pure_list_count(t);
            unsigned op = next_random(&seed) % (event % 4 == 1 ? 10 : 16); /* some events by key alone: HASHED stays */
            if (op < 5) {
                bool ea, et;
                CHECK(text_add(a, cells, event % 3 == 2 && r % 31 == 0, &ea) == PURE_OK && text_add(t, cells, false, &et) == PURE_OK && ea == et);
            } else if (op < 8) { /* has, and fields by key */
                bool ha, ht, fa, ft;
                PureCell ca, ct;
                if (!pure_list_contains_text(a, cells[0], &ha)) (void)pure_list_seek(a, 0, cells[0], &ha);
                (void)pure_list_seek(t, 0, cells[0], &ht);
                CHECK(ha == ht);
                fa = pure_list_lookup(a, 0, cells[0], 1, &ca);
                ft = pure_list_lookup(t, 0, cells[0], 1, &ct);
                CHECK(fa == ft && fa == ht && (!fa || ca.i64 == ct.i64));
                fa = pure_list_lookup(a, 0, cells[0], 2, &ca);
                ft = pure_list_lookup(t, 0, cells[0], 2, &ct);
                CHECK(fa == ft && (!fa || (ca.size == ct.size && (!ca.size || !memcmp(ca.text, ct.text, ca.size)))));
            } else if (op < 10) { /* set where its key was found (a slot, in a HASHED list) */
                bool fa, ft;
                size_t ra = pure_list_find_row(a, 0, cells[0], &fa), rt = pure_list_seek(t, 0, cells[0], &ft);
                CHECK(fa == ft);
                if (fa) {
                    unsigned field = r % 2 ? 1 : 2;
                    CHECK(pure_list_set_row(a, ra, field, cells[field], NULL) == PURE_OK &&
                          pure_list_set(t, rt, field, cells[field], NULL) == PURE_OK);
                }
            } else if (op < 12 && n) { /* by position: in order now */
                size_t at = next_random(&seed) % n;
                PureCell x = pure_list_get(a, at, 0), y = pure_list_get(t, at, 0), w = pure_list_get(a, at, 1), z = pure_list_get(t, at, 1);
                CHECK(x.size == y.size && !memcmp(x.text, y.text, x.size) && w.i64 == z.i64);
            } else if (op < 14 && n) { /* a run from somewhere */
                size_t at = next_random(&seed) % n;
                PureRun ra, rt;
                CHECK(pure_list_run(a, at, &ra) && pure_list_run(t, at, &rt));
                PureSpan sa = ra.column[0].texts[at - ra.start], st = rt.column[0].texts[at - rt.start];
                CHECK(sa.size == st.size && (!sa.size || !memcmp(sa.data, st.data, sa.size)));
            } else if (op < 16 && n) { /* remove */
                size_t at = next_random(&seed) % n;
                CHECK(pure_list_remove(a, at, NULL) == PURE_OK && pure_list_remove(t, at, NULL) == PURE_OK);
            }
            hashed += pure_list_form(a) == 3;
        }
        CHECK(pure_list_count(a) == pure_list_count(t) && pure_list_size(a) == pure_list_size(t));
        for (size_t i = 0; i < pure_list_count(t); i += 1 + i / 64)
            for (unsigned f = 0; f < 3; ++f) {
                PureCell x = pure_list_get(a, i, f), y = pure_list_get(t, i, f);
                CHECK(f == 1 ? x.i64 == y.i64 : x.size == y.size && (!x.size || !memcmp(x.text, y.text, x.size)));
            }
        pure_list_clear(a);
        pure_list_clear(t);
    }
    pure_list_free(a);
    pure_list_free(t);
    printf("{\"text_keys\":{\"steps\":%zu,\"hashed\":%zu}}\n", steps, hashed);
    CHECK(hashed > 8000);
}

/* Two lists of fields cells each (no text): the same items, every cell (its bits). */
static void same_cells(const PureList *a, const PureList *b, unsigned fields) {
    CHECK(pure_list_count(a) == pure_list_count(b) && pure_list_size(a) == pure_list_size(b));
    for (size_t i = 0; i < pure_list_count(a); ++i)
        for (unsigned f = 0; f < fields; ++f) CHECK(pure_list_get(a, i, f).i64 == pure_list_get(b, i, f).i64);
}

/* An event's list in FLAT arrays copied whole (pure_list_copied, after 140's LIST_VALUE review): random lists of
 * numbers (narrow and wide), bools and integers, the copy the same as one made item by item, and each changed apart
 * after (the copy grows and widens as a list does; neither sees the other's changes). A list in a tree, keyed, or
 * with texts is not copied so. */
static void copied_lists(void) {
    static const uint8_t fields[4] = {PURE_CELL_NUMBER, PURE_CELL_BOOL, PURE_CELL_INTEGER, PURE_CELL_NUMBER};
    uint32_t seed = 0x636f7079u;
    unsigned copies = 0;
    for (unsigned round = 0; round < 300; ++round) {
        PureList *a = pure_list_new(4, fields);
        CHECK(a && pure_list_arrays(a));
        unsigned changes = next_random(&seed) % (round % 10 == 0 ? 3000 : 60);
        for (unsigned c = 0; c < changes; ++c) {
            uint32_t r = next_random(&seed);
            size_t n = pure_list_count(a);
            PureCell cells[4] = {{.num = some_number(round, r)}, {.num = r % 2}, {.i64 = (int64_t)r * (r % 3 ? 1 : -977)},
                                 {.num = some_number(round + 1, r >> 5)}};
            if (r % 7 == 0 && n) CHECK(pure_list_remove(a, r % n, NULL) == PURE_OK);
            else if (r % 11 == 0 && n) CHECK(pure_list_set(a, r % n, 3, (PureCell){.num = 1e300 / (1 + r % 9)}, NULL) == PURE_OK);
            else CHECK(pure_list_insert(a, r % 5 ? n : r % (n + 1), cells, NULL) == PURE_OK);
        }
        if (pure_list_form(a) != 1) { /* a tree since (moved too much): not copied so */
            CHECK(!pure_list_copied(a));
            pure_list_free(a);
            continue;
        }
        PureList *copy = pure_list_copied(a), *each = pure_list_new(4, fields);
        CHECK(copy && each && pure_list_arrays(each) && pure_list_form(copy) == 1);
        for (size_t i = 0; i < pure_list_count(a); ++i) {
            PureCell cells[4];
            for (unsigned f = 0; f < 4; ++f) cells[f] = pure_list_get(a, i, f);
            CHECK(pure_list_insert(each, i, cells, NULL) == PURE_OK);
        }
        same_cells(copy, each, 4);
        same_cells(copy, a, 4);
        for (unsigned c = 0; c < 40; ++c) { /* apart: the copy and the one made item by item alike, the list otherwise */
            uint32_t r = next_random(&seed);
            PureCell cells[4] = {{.num = 1.5 * r}, {.num = 1}, {.i64 = -(int64_t)r}, {.num = -0.0}};
            size_t n = pure_list_count(copy);
            if (r % 3 == 0 && n) {
                CHECK(pure_list_set(copy, r % n, 0, cells[0], NULL) == PURE_OK);
                CHECK(pure_list_set(each, r % n, 0, cells[0], NULL) == PURE_OK);
            } else {
                CHECK(pure_list_insert(copy, n, cells, NULL) == PURE_OK && pure_list_insert(each, n, cells, NULL) == PURE_OK);
            }
            if (pure_list_count(a)) CHECK(pure_list_remove(a, 0, NULL) == PURE_OK);
        }
        same_cells(copy, each, 4);
        pure_list_free(a);
        pure_list_free(each);
        pure_list_free(copy);
        ++copies;
    }
    CHECK(copies > 200);
    static const uint8_t texts[2] = {PURE_CELL_NUMBER, PURE_CELL_TEXT};
    PureList *t = pure_list_new(2, texts), *k = pure_list_new(4, fields), *tree = pure_list_new(4, fields);
    CHECK(t && k && tree && pure_list_arrays(t) && pure_list_keyed(k, 0) == PURE_OK && pure_list_arrays(k));
    CHECK(pure_list_insert(t, 0, (PureCell[]){{.num = 1}, {.text = (unsigned char *)"x", .size = 1}}, NULL) == PURE_OK);
    CHECK(pure_list_insert(tree, 0, (PureCell[]){{.num = 1}, {.num = 0}, {.i64 = 2}, {.num = 3}}, NULL) == PURE_OK);
    CHECK(!pure_list_copied(t) && !pure_list_copied(k) && !pure_list_copied(tree)); /* texts, a key, a tree */
    pure_list_free(t);
    pure_list_free(k);
    pure_list_free(tree);
}

static void arrays_equivalence(void) {
    static const uint8_t fields[3] = {PURE_CELL_NUMBER, PURE_CELL_TEXT, PURE_CELL_NUMBER};
    uint32_t seed = 0x61727261u;
    size_t forms[4] = {0}, conversions = 0, steps = 0;
    for (unsigned keyed = 0; keyed < 2; ++keyed) {
        PureList *a = pure_list_new(3, fields), *t = pure_list_new(3, fields);
        CHECK(a && t);
        if (keyed) {
            CHECK(pure_list_keyed(a, 0) == PURE_OK && pure_list_keyed(t, 0) == PURE_OK);
            CHECK(pure_list_hashed(a) && pure_list_hashed(t));
        }
        CHECK(pure_list_arrays(a) && pure_list_form(a) == 1);
        unsigned form = pure_list_form(a);
        for (unsigned event = 0; event < 400; ++event) {
            /* Each event's keys: small and whole, sparse, or with fractions. */
            unsigned kind = event % 5, changes = 50 + next_random(&seed) % (event % 7 == 0 ? 4000 : 400);
            for (unsigned c = 0; c < changes; ++c, ++steps) {
                uint32_t r = next_random(&seed);
                size_t n = pure_list_count(t);
                double key = kind < 3 ? (double)(r % 20000)
                             : kind == 3 ? (double)(r % 4000000)
                                         : (double)(r % 80000) / 4;
                char text[16];
                size_t size = (size_t)snprintf(text, sizeof(text), "t%u", r % 1000);
                PureCell cells[3] = {{.num = key}, {.text = (unsigned char *)text, .size = r % 11 ? size : 0},
                                     {.num = some_number(event, r >> 7)}};
                unsigned op = next_random(&seed) % 20;
                if (keyed && event % 3 == 1) op = op < 12 ? 1 + op % 8 : 13 + op % 2; /* by key alone, as a search does: DENSE stays */
                if (keyed && op < 9) { /* add by key, where it went asked or not */
                    bool ask = op == 0, ea, et;
                    size_t at_a = 0, at_t = 0;
                    CHECK(pure_list_add(a, cells, NULL, ask ? &at_a : NULL, &ea) == PURE_OK);
                    CHECK(pure_list_add(t, cells, NULL, &at_t, &et) == PURE_OK);
                    CHECK(ea == et && (!ask || at_a == at_t));
                } else if (!keyed && op < 9) { /* insert anywhere: mostly the end */
                    size_t at = op < 6 ? n : n ? next_random(&seed) % (n + 1) : 0;
                    CHECK(pure_list_insert(a, at, cells, NULL) == PURE_OK && pure_list_insert(t, at, cells, NULL) == PURE_OK);
                } else if (op < 11 && n) { /* remove */
                    size_t at = next_random(&seed) % n;
                    CHECK(pure_list_remove(a, at, NULL) == PURE_OK && pure_list_remove(t, at, NULL) == PURE_OK);
                } else if (op < 12 && n) { /* a text changed; in a keyed list now and then its key, between its neighbours */
                    size_t at = next_random(&seed) % n;
                    CHECK(pure_list_set(a, at, 1, cells[1], NULL) == PURE_OK && pure_list_set(t, at, 1, cells[1], NULL) == PURE_OK);
                    if (r % 2) /* the third field: wider now and then */
                        CHECK(pure_list_set(a, at, 2, (PureCell){.num = some_number(event + r % 3, r >> 9)}, NULL) == PURE_OK &&
                              pure_list_set(t, at, 2, (PureCell){.num = some_number(event + r % 3, r >> 9)}, NULL) == PURE_OK);
                    if (keyed && at + 1 < n && r % 3 == 0) {
                        double low = pure_list_get(t, at, 0).num, high = pure_list_get(t, at + 1, 0).num, to = low + (high - low) / 2;
                        if (to > low && to < high) {
                            CHECK(pure_list_set(a, at, 0, (PureCell){.num = to}, NULL) == PURE_OK);
                            CHECK(pure_list_set(t, at, 0, (PureCell){.num = to}, NULL) == PURE_OK);
                        }
                    }
                } else if (keyed && op < 15) { /* found, has, and its field by key */
                    bool fa, ft, ha, ht;
                    PureCell ca, ct;
                    if (op == 12) CHECK(pure_list_seek(a, 0, cells[0], &fa) == pure_list_seek(t, 0, cells[0], &ft) && fa == ft);
                    CHECK(pure_list_contains(a, key, &ha) && pure_list_contains(t, key, &ht) && ha == ht);
                    fa = pure_list_lookup(a, 0, cells[0], 1, &ca);
                    ft = pure_list_lookup(t, 0, cells[0], 1, &ct);
                    CHECK(fa == ft && fa == ht && (!fa || (ca.size == ct.size && (!ca.size || !memcmp(ca.text, ct.text, ca.size)))));
                    fa = pure_list_lookup(a, 0, cells[0], 2, &ca);
                    ft = pure_list_lookup(t, 0, cells[0], 2, &ct);
                    CHECK(fa == ft && (!fa || ca.i64 == ct.i64));
                    fa = pure_list_lookup(a, 0, cells[0], 0, &ca); /* the key itself: a DENSE list's slot */
                    ft = pure_list_lookup(t, 0, cells[0], 0, &ct);
                    CHECK(fa == ft && (!fa || ca.i64 == ct.i64));
                } else if (op < 17 && n) { /* by position */
                    size_t at = next_random(&seed) % n;
                    PureCell x = pure_list_get(a, at, 0), y = pure_list_get(t, at, 0), w = pure_list_get(a, at, 2),
                             z = pure_list_get(t, at, 2);
                    CHECK(x.i64 == y.i64 && w.i64 == z.i64);
                } else if (op < 18 && n) { /* run by run from somewhere */
                    size_t at = next_random(&seed) % n, seen = 0;
                    PureRun ra, rt;
                    CHECK(pure_list_run(a, at, &ra) && pure_list_run(t, at, &rt));
                    size_t ia = at, it = at;
                    for (bool ma = true, mt = true; seen < 200 && ma && mt; ++seen) {
                        while (ma && ia >= ra.start + ra.count) ma = pure_list_next(a, &ra);
                        while (mt && it >= rt.start + rt.count) mt = pure_list_next(t, &rt);
                        if (!ma || !mt) {
                            CHECK(ma == mt);
                            break;
                        }
                        CHECK(ra.column[0].numbers[ia - ra.start] == rt.column[0].numbers[it - rt.start]);
                        CHECK(!memcmp(&ra.column[2].numbers[ia - ra.start], &rt.column[2].numbers[it - rt.start], sizeof(double)));
                        PureSpan sa = ra.column[1].texts[ia - ra.start], st = rt.column[1].texts[it - rt.start];
                        CHECK(sa.size == st.size && (!sa.size || !memcmp(sa.data, st.data, sa.size)));
                        ++ia, ++it;
                    }
                }
                if (pure_list_form(a) != form) ++conversions, form = pure_list_form(a);
                ++forms[form];
            }
            same_list(a, t);
            pure_list_clear(a); /* the event's end */
            pure_list_clear(t);
            CHECK(pure_list_count(a) == 0 && pure_list_form(a) == 1);
            form = 1;
        }
        pure_list_free(a);
        pure_list_free(t);
    }
    CHECK(forms[0] > 10000 && forms[1] > 10000 && forms[2] > 10000 && forms[3] > 10000 && conversions > 100);
    /* A snapshot shares every list: an event's, empty between events, stays in arrays; one with items is a tree for its copy. */
    {
        PureList *list = pure_list_new(3, fields);
        PureRetired retired = {0};
        CHECK(list && pure_list_arrays(list));
        PureList *copy = pure_list_share(list, &retired, 1);
        CHECK(copy && pure_list_count(copy) == 0 && pure_list_form(list) == 1);
        pure_list_free(copy);
        for (unsigned i = 0; i < 100; ++i)
            CHECK(pure_list_insert(list, i, (PureCell[]){{.num = i}, {.size = 0}, {.num = i * 1000.5}}, NULL) == PURE_OK);
        CHECK((copy = pure_list_share(list, &retired, 2)) && pure_list_form(list) == 0 && pure_list_count(copy) == 100);
        CHECK(pure_list_get(copy, 99, 0).num == 99 && pure_list_get(copy, 99, 2).num == 99049.5);
        pure_list_free(copy);
        pure_list_clear(list);
        CHECK(pure_list_form(list) == 1); /* arrays again, the next event */
        pure_list_free(list);
        pure_retired_free(&retired);
    }
    printf("{\"arrays\":{\"steps\":%zu,\"tree\":%zu,\"flat\":%zu,\"dense\":%zu,\"hashed\":%zu,\"conversions\":%zu}}\n", steps,
           forms[0], forms[1], forms[2], forms[3], conversions);
}

/* The first position in a model (in key order) whose key is not below key. */
static size_t model_bound(const Model *m, double key) {
    size_t low = 0, high = m->count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (m->items[middle].key < key) low = middle + 1;
        else high = middle;
    }
    return low;
}

/* Two lists' stored forms, whole and a part at a time, the same. */
static bool stored_numbers_same(const PureList *a, const PureList *b) {
    size_t size = pure_list_size(a);
    unsigned char *x = malloc(size + 1), *y = malloc(size + 1);
    CHECK(x && y && size == pure_list_size(b));
    pure_list_encode(a, x);
    pure_list_encode(b, y);
    bool same = !memcmp(x, y, size);
    free(x), free(y);
    return same;
}

/* The stored form of a list a part at a time, against it whole. */
static bool encoded_in_parts(const PureList *list, size_t capacity) {
    size_t size = pure_list_size(list), at = 0, used = 0, needed;
    unsigned char *whole = malloc(size + 1), *parts = malloc(size + 1), *buffer = malloc(capacity);
    CHECK(whole && parts && buffer);
    pure_list_encode(list, whole);
    for (;;) {
        size_t got = pure_list_encode_part(list, &at, buffer, capacity, &needed);
        if (!got) {
            if (!needed) break;
            unsigned char *grown = realloc(buffer, needed);
            CHECK(grown);
            buffer = grown, capacity = needed;
            continue;
        }
        CHECK(used + got <= size);
        memcpy(parts + used, buffer, got);
        used += got;
    }
    bool same = used == size && at == pure_list_count(list) && (!size || !memcmp(whole, parts, size));
    free(whole), free(parts), free(buffer);
    return same;
}

/* A stored keyed list packed between events once searched often (docs/design
 * 022): at every step its answers are a model's, through searches by key at
 * a bucket's start and between, its changes (a tree again), their undoing
 * (also of changes made before it was packed), its journal and stored form,
 * a restart from them, and its copies, which share its pack and outlive its
 * changes. Then packs of keys at the edges of the index: fractions, near
 * 2^53, negative, and a span too wide for buckets. */
static void packed_lists(void) {
    static const uint8_t fields[2] = {PURE_CELL_NUMBER, PURE_CELL_TEXT};
    uint32_t seed = 0x7061636bu;
    PureList *list = pure_list_new(2, fields);
    CHECK(list && pure_list_keyed(list, 0) == PURE_OK && pure_list_hashed(list));
    pure_list_journal(list, true);
    PureUndo undo = {0};
    Model model = {0}, before = {0};
    Grown stored = {0};
    size_t stored_items = 0;
    enum { SHARES = 4 };
    PureList *copies[SHARES];
    Model shared[SHARES] = {{0}};
    PureRetired retired[SHARES] = {{0}};
    unsigned first = 0, held = 0, open = 0;
    uint64_t epoch = 0;
    size_t packs = 0, unpacked = 0, searches = 0, packed_searches = 0, undone_packed = 0, mark = 0, journal = 0;
    for (unsigned event = 0; event < 3000; ++event) {
        if (!open) mark = undo.count, journal = pure_list_changes(list).size, model_copy(&before, &model);
        bool was_packed = pure_list_packed(list);
        /* Grow to some thousands, searched at times in bursts (packing it), changed at others. */
        unsigned changes = event < 300 ? 60 : next_random(&seed) % 4 ? 0 : 1 + next_random(&seed) % 6;
        for (unsigned c = 0; c < changes; ++c) {
            uint32_t r = next_random(&seed);
            unsigned roll = r % 100;
            if (roll < 60 || model.count < 100) {
                ModelItem item = {(double)(next_random(&seed) % 700) * 1024 + next_random(&seed) % 1000, "", r % 11};
                for (size_t k = 0; k < item.size; ++k) item.text[k] = (char)('a' + next_random(&seed) % 26);
                PureCell cells[2] = {{.num = item.key}, {.text = (unsigned char *)item.text, .size = item.size}};
                size_t at;
                bool exists;
                CHECK(pure_list_add(list, cells, &undo, &at, &exists) == PURE_OK);
                size_t want = model_bound(&model, item.key);
                CHECK(at == want && exists == (want < model.count && model.items[want].key == item.key));
                if (!exists) model_insert(&model, at, item);
            } else if (roll < 80) {
                size_t at = next_random(&seed) % model.count;
                CHECK(pure_list_remove(list, at, &undo) == PURE_OK);
                memmove(model.items + at, model.items + at + 1, (model.count - at - 1) * sizeof(*model.items));
                --model.count;
            } else {
                size_t at = next_random(&seed) % model.count;
                ModelItem *item = &model.items[at];
                if (r % 3 == 0 && at + 1 < model.count && item[1].key - item[0].key > 1) { /* its key, between its neighbours */
                    double key = item[0].key + 1;
                    CHECK(pure_list_set(list, at, 0, (PureCell){.num = key}, &undo) == PURE_OK);
                    item->key = key;
                } else {
                    item->size = next_random(&seed) % 11;
                    for (size_t k = 0; k < item->size; ++k) item->text[k] = (char)('A' + next_random(&seed) % 26);
                    CHECK(pure_list_set(list, at, 1, (PureCell){.text = (unsigned char *)item->text, .size = item->size}, &undo) ==
                          PURE_OK);
                }
            }
        }
        unpacked += was_packed && !pure_list_packed(list);
        /* Searches: a node's slice bounds (at a bucket's start once packed), a key between, by halves of keys, a field by key. */
        unsigned burst = event % 9 == 4 ? 1500 + next_random(&seed) % 1500 : next_random(&seed) % 40;
        for (unsigned k = 0; k < burst && model.count; ++k, ++searches) {
            uint32_t r = next_random(&seed);
            double key = r % 4 == 0 ? (double)(r % 720) * 1024
                         : r % 4 == 1 ? model.items[r % model.count].key
                         : r % 4 == 2 ? (double)(next_random(&seed) % 740000) - 10000
                                      : (double)(next_random(&seed) % 2900000) / 4;
            size_t want = model_bound(&model, key);
            bool found, want_found = want < model.count && model.items[want].key == key;
            packed_searches += pure_list_packed(list);
            CHECK(pure_list_bound(list, 0, (PureCell){.num = key}) == want);
            if (r % 3 == 0) CHECK(pure_list_seek(list, 0, (PureCell){.num = key}, &found) == want && found == want_found);
            if (r % 5 == 0) {
                PureCell text;
                CHECK(pure_list_lookup(list, 0, (PureCell){.num = key}, 1, &text) == want_found);
                if (want_found) CHECK(same_item(&model, want, key, (PureSpan){text.text, text.size}));
            }
        }
        /* The event's end: kept, or undone (now and then with the one before it, packed between them). */
        if (open || next_random(&seed) % 8) {
            if (!open && next_random(&seed) % 12 == 0) {
                ++open; /* left open across one more event */
            } else if (next_random(&seed) % 6 == 0) {
                undone_packed += pure_list_packed(list);
                pure_undo_rollback(&undo, mark);
                pure_list_forget(list, journal);
                model_copy(&model, &before);
                open = 0;
            } else {
                pure_undo_commit(&undo);
                open = 0;
            }
        } else {
            pure_undo_rollback(&undo, mark);
            pure_list_forget(list, journal);
            model_copy(&model, &before);
        }
        if (pure_list_settle(list)) ++packs;
        if (event % 11 == 0) CHECK(same_items(list, &model));
        if (!open && event % 3 == 0) { /* a save: records, or now and then the items whole */
            if (event % 90 == 0) {
                stored.size = 0;
                Grown whole = {malloc(pure_list_size(list) + 1), 0, 0};
                CHECK(whole.bytes);
                pure_list_encode(list, whole.bytes);
                collect_bytes(&stored, (PureSpan){whole.bytes, pure_list_size(list)});
                free(whole.bytes);
                stored_items = pure_list_size(list);
            } else
                collect_bytes(&stored, pure_list_changes(list));
            pure_list_forget(list, 0);
        }
        if (!open && event % 3 == 0 && event % 51 == 0) {
            PureList *restarted = stored_list(&stored, stored_items);
            CHECK(restarted && same_items(restarted, &model));
            pure_list_free(restarted);
            CHECK(stored_as(list, &model) && encoded_in_parts(list, 64 + next_random(&seed) % 4096));
        }
        if (!open && event % 30 == 15) { /* a share, as a snapshot takes one */
            if (held == SHARES) {
                CHECK(same_items(copies[first], &shared[first]) && stored_as(copies[first], &shared[first]));
                CHECK(encoded_in_parts(copies[first], 100));
                pure_list_free(copies[first]);
                pure_retired_reuse(&retired[first], &list, 1);
                first = (first + 1) % SHARES;
                --held;
            }
            unsigned slot = (first + held) % SHARES;
            CHECK((copies[slot] = pure_list_share(list, &retired[slot], ++epoch)));
            CHECK(pure_list_packed(copies[slot]) == pure_list_packed(list));
            model_copy(&shared[slot], &model);
            ++held;
        }
        if (event % 25 == 0)
            for (unsigned i = 0; i < held; ++i) {
                const PureList *copy = copies[(first + i) % SHARES];
                const Model *m = &shared[(first + i) % SHARES];
                CHECK(same_items(copy, m));
                for (unsigned k = 0; k < 50 && m->count; ++k) {
                    double key = (double)(next_random(&seed) % 720) * 1024;
                    CHECK(pure_list_bound(copy, 0, (PureCell){.num = key}) == model_bound(m, key));
                }
            }
    }
    CHECK(same_items(list, &model) && stored_as(list, &model));
    CHECK(packs > 20 && unpacked > 10 && packed_searches > 10000 && undone_packed > 0);
    pure_list_free(list); /* first, as an app's: its copies read on what they share */
    for (; held; --held, first = (first + 1) % SHARES) {
        CHECK(same_items(copies[first], &shared[first]));
        pure_list_free(copies[first]);
        pure_retired_free(&retired[first]);
    }
    pure_undo_free(&undo);
    free(stored.bytes);
    free(model.items);
    free(before.items);
    for (unsigned i = 0; i < SHARES; ++i) free(shared[i].items);

    /* The index's edges: each list packed, then searched as its tree (never packed) is; its second field's
     * cells packed as narrow as they let (docs/design/022) and read back as they were, by position and by runs. */
    static const uint8_t number[2] = {PURE_CELL_NUMBER, PURE_CELL_NUMBER};
    size_t indexed = 0;
    for (unsigned kind = 0; kind < 5; ++kind) {
        PureList *packed = pure_list_new(2, number), *tree = pure_list_new(2, number);
        CHECK(packed && tree && pure_list_keyed(packed, 0) == PURE_OK && pure_list_keyed(tree, 0) == PURE_OK);
        double keys[6000];
        size_t n = 0;
        for (size_t i = 0; i < 6000; ++i) {
            double key = kind == 0 ? (double)i * 0.25 - 700         /* fractions, negative and positive, -0 among them */
                         : kind == 1 ? 9007199254740992.0 - 2 * (double)(6000 - i) * 2 /* near 2^53: the keys' last bits */
                         : kind == 2 ? -1e300 + (double)i * 1e296   /* wide, negative */
                         : kind == 3 ? (i % 2 ? 1e300 : -1e300) * (double)(i + 1) / 6000 /* too wide for buckets */
                                     : (double)(i / 7) * 65536 + (double)(i % 7) * 3; /* slices at multiples of 2^16 */
            if (kind == 0 && i == 2800) key = -0.0;
            bool exists;
            double second = some_number(kind, (uint32_t)(i * 2654435761u)), third = kind == 4 ? (double)(i % 200) : second;
            CHECK(pure_list_add(packed, (PureCell[]){{.num = key}, {.num = third}}, NULL, NULL, &exists) == PURE_OK);
            CHECK(pure_list_add(tree, (PureCell[]){{.num = key}, {.num = third}}, NULL, NULL, &exists) == PURE_OK);
            keys[n++] = key;
        }
        for (size_t i = 0; i < 1000; ++i) { /* searched enough, at the slices' starts for the last kind */
            bool found;
            double key = kind == 4 ? (double)(next_random(&seed) % 900) * 65536 : keys[next_random(&seed) % n];
            (void)pure_list_seek(packed, 0, (PureCell){.num = key}, &found);
        }
        CHECK(pure_list_settle(packed) && pure_list_packed(packed));
        for (size_t i = 0; i < n; ++i) {
            PureCell x = pure_list_get(packed, i, 1), y = pure_list_get(tree, i, 1);
            CHECK(x.i64 == y.i64);
        }
        PureRun rp, rt;
        size_t at = n / 3, read = 0;
        CHECK(pure_list_run(packed, at, &rp) && pure_list_run(tree, at, &rt));
        for (size_t ip = at, it = at; read < 500; ++read, ++ip, ++it) {
            bool mp = true, mt = true;
            while (mp && ip >= rp.start + rp.count) mp = pure_list_next(packed, &rp);
            while (mt && it >= rt.start + rt.count) mt = pure_list_next(tree, &rt);
            CHECK(mp == mt);
            if (!mp) break;
            CHECK(!memcmp(&rp.column[1].numbers[ip - rp.start], &rt.column[1].numbers[it - rt.start], sizeof(double)));
        }
        CHECK(stored_numbers_same(packed, tree));
        for (size_t i = 0; i < 20000; ++i) {
            uint32_t r = next_random(&seed);
            double a = keys[r % n], b = keys[(r / 7) % n];
            double key = r % 5 == 0 ? a : r % 5 == 1 ? a + (b - a) * 0.37 : r % 5 == 2 ? -a : r % 5 == 3 ? a * 1.0000001
                         : kind == 4 ? (double)(r % 900) * 65536 : (r % 2 ? 1 : -1) * 1e308;
            bool fp, ft;
            size_t got = pure_list_seek(packed, 0, (PureCell){.num = key}, &fp), want = pure_list_seek(tree, 0, (PureCell){.num = key}, &ft);
            CHECK(got == want && fp == ft && pure_list_bound(packed, 0, (PureCell){.num = key}) == want);
        }
        indexed += kind != 3; /* the too wide one has no buckets: searched by halves */
        pure_list_free(packed);
        pure_list_free(tree);
    }
    printf("{\"packed\":{\"searches\":%zu,\"packed_searches\":%zu,\"packs\":%zu,\"unpacked\":%zu,\"undone_packed\":%zu,\"edges\":%zu}}\n",
           searches, packed_searches, packs, unpacked, undone_packed, indexed);
}

static void list_trees(void) {
    static const uint8_t text_fields[2] = {0, 1};
    uint32_t seed = 0x5eed1234u;
    PureList *list = pure_list_new(2, text_fields);
    CHECK(list);
    pure_list_journal(list, true);
    /* What a store would hold: the items as last stored whole, then the
     * records of each save since. */
    Grown stored = {0};
    size_t stored_items = 0, saves = 0, rewrites = 0;
    PureUndo undo = {0};
    Model model = {0}, before = {0};
    /* Up to four shares at a time, each with what it shared and the items
     * and nodes retired while it was the newest: when the oldest goes, no
     * copy reads those, and the list makes its next nodes of them. */
    enum { SHARES = 4 };
    PureList *copies[SHARES];
    Model shared[SHARES] = {{0}};
    PureRetired retired[SHARES + 1] = {{0}};
    unsigned first = 0, held = 0;
    uint64_t epoch = 0; /* the copies', one after another */
    size_t largest = 0, events = 0, undone = 0;
    for (unsigned event = 0; event < 6000; ++event) {
        size_t mark = undo.count, journal = pure_list_changes(list).size;
        model_copy(&before, &model);
        /* Mostly growing to a few thousand, then shrinking back down, so the
         * tree gains and loses levels. */
        unsigned grow = event < 2500 ? 70 : event < 4500 ? 30 : 60;
        for (unsigned change = 1 + (unsigned)(next_random(&seed) % 12); change--;) {
            unsigned roll = (unsigned)(next_random(&seed) % 100);
            if (roll < grow || !model.count) {
                size_t at = model.count ? next_random(&seed) % (model.count + 1) : 0;
                ModelItem item = {(double)(next_random(&seed) % 100000) - 50000, "", next_random(&seed) % 11};
                for (size_t k = 0; k < item.size; ++k) item.text[k] = (char)('a' + next_random(&seed) % 26);
                PureCell cells[2] = {{.num = item.key}, {.text = (unsigned char *)item.text, .size = item.size}};
                CHECK(pure_list_insert(list, at, cells, &undo) == PURE_OK);
                model_insert(&model, at, item);
            } else if (roll < grow + 25) {
                size_t at = next_random(&seed) % model.count;
                CHECK(pure_list_remove(list, at, &undo) == PURE_OK);
                memmove(model.items + at, model.items + at + 1, (model.count - at - 1) * sizeof(*model.items));
                --model.count;
            } else {
                size_t at = next_random(&seed) % model.count;
                if (next_random(&seed) % 2) {
                    double key = (double)(next_random(&seed) % 1000);
                    CHECK(pure_list_set(list, at, 0, (PureCell){.num = key}, &undo) == PURE_OK);
                    model.items[at].key = key;
                } else {
                    ModelItem *item = &model.items[at];
                    item->size = next_random(&seed) % 11;
                    for (size_t k = 0; k < item->size; ++k) item->text[k] = (char)('A' + next_random(&seed) % 26);
                    CHECK(pure_list_set(list, at, 1, (PureCell){.text = (unsigned char *)item->text, .size = item->size}, &undo) == PURE_OK);
                }
            }
        }
        if (next_random(&seed) % 5 == 0) { /* undone: the list and its journal as before */
            pure_undo_rollback(&undo, mark);
            pure_list_forget(list, journal);
            model_copy(&model, &before);
            ++undone;
        } else
            pure_undo_commit(&undo);
        ++events;
        largest = model.count > largest ? model.count : largest;
        if (event % 7 == 0) CHECK(same_items(list, &model));
        /* A save every few events: its records after the stored ones, or now
         * and then the items stored whole with none after them. */
        if (event % 3 == 0) {
            PureSpan changes = pure_list_changes(list);
            if (event % 240 == 0) {
                stored.size = 0;
                Grown whole = {malloc(pure_list_size(list) + 1), 0, 0};
                CHECK(whole.bytes);
                pure_list_encode(list, whole.bytes);
                collect_bytes(&stored, (PureSpan){whole.bytes, pure_list_size(list)});
                free(whole.bytes);
                stored_items = pure_list_size(list);
                ++rewrites;
            } else
                collect_bytes(&stored, changes);
            pure_list_forget(list, 0);
            ++saves;
        }
        if (event % 51 == 0) { /* just saved: what a restart finds is the list as it is */
            PureList *restarted = stored_list(&stored, stored_items);
            CHECK(restarted && same_items(restarted, &model));
            pure_list_free(restarted);
            CHECK(stored_as(list, &model));
        }
        /* A share now and then, as a snapshot takes one; the oldest goes with
         * the items and nodes retired while it was the newest. */
        if (event % 40 == 20) {
            if (held == SHARES) {
                CHECK(same_items(copies[first], &shared[first]));
                pure_list_free(copies[first]);
                pure_retired_reuse(&retired[first], &list, 1);
                first = (first + 1) % SHARES;
                --held;
            }
            unsigned slot = (first + held) % SHARES;
            CHECK((copies[slot] = pure_list_share(list, &retired[slot], ++epoch)));
            model_copy(&shared[slot], &model);
            ++held;
        }
        if (event % 25 == 0)
            for (unsigned i = 0; i < held; ++i) CHECK(same_items(copies[(first + i) % SHARES], &shared[(first + i) % SHARES]));
    }
    CHECK(same_items(list, &model) && stored_as(list, &model) && largest > 2000 && undone > 500 && rewrites > 20);
    /* Damaged records are refused: cut short, past the end, of no kind or no field. */
    collect_bytes(&stored, pure_list_changes(list));
    pure_list_forget(list, 0);
    PureList *whole = stored_list(&stored, stored_items);
    CHECK(whole && same_items(whole, &model));
    pure_list_free(whole);
    size_t length = stored.size;
    static const unsigned char damaged[][8] = {
        {1, 0xff, 0xff, 0xff, 0}, {2, 0xff, 0xff, 0xff, 0}, {9, 0, 0, 0, 0}, {3, 0, 0, 0, 0, 7}, {3, 0, 0, 0, 0, 0, 1}};
    static const size_t damaged_size[] = {5, 5, 5, 6, 7};
    for (unsigned d = 0; d < 5; ++d) {
        stored.size = length;
        collect_bytes(&stored, (PureSpan){damaged[d], damaged_size[d]});
        CHECK(!stored_list(&stored, stored_items));
    }
    CHECK(length > stored_items);
    stored.size = length - 1; /* the last record cut short */
    CHECK(!stored_list(&stored, stored_items));
    free(stored.bytes);
    /* Compact records keep every number bit for bit: integers, -0, the edges of 2^53, the rest. */
    static const uint8_t number_field[1] = {0};
    static const double edges[] = {0.0, -0.0, 1, -1, 127, -128, 9007199254740991.0, -9007199254740991.0,
                                   9007199254740992.0, -9007199254740994.0, 1e300, -1e-300, 0.1, 3.5e15 + 0.5, 4.9e-324};
    PureList *numbers = pure_list_new(1, number_field), *read_back = pure_list_new(1, number_field);
    CHECK(numbers && read_back);
    pure_list_journal(numbers, true);
    for (size_t k = 0; k < sizeof(edges) / sizeof(*edges); ++k) {
        CHECK(pure_list_insert(numbers, k, (PureCell[]){{.num = edges[k]}}, NULL) == PURE_OK);
        CHECK(pure_list_set(numbers, k, 0, (PureCell){.num = edges[k]}, NULL) == PURE_OK);
    }
    PureSpan edge_records = pure_list_changes(numbers);
    CHECK(edge_records.size < sizeof(edges) / sizeof(*edges) * 2 * 14 && pure_list_replay(read_back, edge_records.data, edge_records.size) == PURE_OK);
    for (size_t k = 0; k < sizeof(edges) / sizeof(*edges); ++k) {
        double got = pure_list_get(read_back, k, 0).num;
        CHECK(!memcmp(&got, &edges[k], sizeof(got)));
    }
    pure_list_free(numbers);
    pure_list_free(read_back);
    printf("{\"journal_saves\":%zu,\"journal_rewrites\":%zu}\n", saves, rewrites);
    for (; held; --held, first = (first + 1) % SHARES) {
        CHECK(same_items(copies[first], &shared[first]));
        pure_list_free(copies[first]);
        pure_retired_free(&retired[first]);
    }
    pure_list_free(list);
    pure_undo_free(&undo);

    /* A keyed list: items kept in key order, found by key; from halfway on
     * keyed, so found through each node's guide (made for the items there
     * then, beside a share that keeps reading its own). */
    PureList *keyed = pure_list_new(2, text_fields);
    PureRetired keyed_retired = {0};
    Model keys = {0};
    CHECK(keyed);
    for (unsigned round = 0; round < 40000; ++round) {
        if (round == 20000) {
            PureList *copy = pure_list_share(keyed, &keyed_retired, 1);
            CHECK(copy && pure_list_keyed(keyed, 0) == PURE_OK && same_items(copy, &keys) && same_items(keyed, &keys));
            pure_list_free(copy);
        }
        double key = (double)(next_random(&seed) % 20000);
        bool found;
        size_t at = pure_list_seek(keyed, 0, (PureCell){.num = key}, &found);
        size_t low = 0, high = keys.count;
        while (low < high) {
            size_t middle = (low + high) / 2;
            if (keys.items[middle].key < key) low = middle + 1;
            else high = middle;
        }
        CHECK(at == low && found == (low < keys.count && keys.items[low].key == key));
        if (!found) {
            PureCell cells[2] = {{.num = key}, {.text = (unsigned char *)"k", .size = 1}};
            if (round % 7 == 0) { /* an insert undone first: the guides as they were */
                PureUndo undone_insert = {0};
                CHECK(pure_list_insert(keyed, at, cells, &undone_insert) == PURE_OK);
                pure_undo_rollback(&undone_insert, 0);
                pure_undo_free(&undone_insert);
            }
            CHECK(pure_list_insert(keyed, at, cells, NULL) == PURE_OK);
            model_insert(&keys, at, (ModelItem){key, "k", 1});
        } else if (next_random(&seed) % 3 == 0) {
            PureUndo removal = {0};
            CHECK(pure_list_remove(keyed, at, &removal) == PURE_OK);
            pure_undo_commit(&removal);
            pure_undo_free(&removal);
            memmove(keys.items + at, keys.items + at + 1, (keys.count - at - 1) * sizeof(*keys.items));
            --keys.count;
        }
    }
    CHECK(same_items(keyed, &keys) && keys.count > 5000 && pure_list_size(keyed) == keys.count * 13);
    pure_list_free(keyed);
    pure_retired_free(&keyed_retired);
    free(model.items);
    free(before.items);
    free(keys.items);
    for (unsigned i = 0; i < SHARES; ++i) free(shared[i].items);
    for (unsigned i = 0; i <= SHARES; ++i) pure_retired_free(&retired[i]);
    printf("{\"list_tree_events\":%zu,\"undone\":%zu,\"largest\":%zu,\"keyed_items\":%zu}\n", events, undone,
           largest, keys.count);
}

static void lists(void) {
    static const S nums[] = {{"made", 0}};
    static const T states[] = {{"tasks", 3, 0}, {"at", 4, 1}};
    static const RF task_fields[] = {{"title", 1, 0}, {"done", 2, 0}};
    static const R records[] = {{"task", task_fields, 2}};
    static const char *const constants[] = {"", "new", "x"};
    static const I inputs[] = {
        {"typed", NULL, TEXT_INPUT, NULL, 0}, KEY("ins", "KeyI"), KEY("del", "Delete"),
        KEY("up", "ArrowUp"), KEY("down", "ArrowDown"), KEY("toggle", "Space"), KEY("rename", "KeyR"), KEY("bad", "KeyB"),
    };
    static const O code[] = {
        {TI, 0, 0}, {C, 1, 0}, {LA, 1, 0}, {XE, 1, 0}, {XS, 2, 0}, {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, /* 0 typed */
        {XL, 2, 0}, {TK, 1, 0}, {C, 1, 0}, {LI, 1, 0},                                           /* 9 ins */
        {XL, 2, 0}, {LR, 1, 0},                                                                  /* 13 del */
        {XL, 2, 0}, {C, 0, -1}, {XM, 1, 0}, {XS, 2, 0},                                          /* 15 up */
        {XL, 2, 0}, {C, 0, 1}, {XM, 1, 0}, {XS, 2, 0},                                           /* 19 down */
        {XL, 2, 0}, {XL, 2, 0}, {IG, DONE, 0}, {NOT, 0, 0}, {IS, DONE, 0},                         /* 23 toggle */
        {XL, 2, 0}, {XL, 2, 0}, {IG, TITLE, 0}, {TK, 2, 0}, {CAT, 0, 0}, {IS, TITLE, 0},           /* 28 rename */
        {XL, 2, 0}, {TK, 2, 0}, {IS, TITLE, 0}, {XL, 2, 0}, {LR, 1, 0}, {TK, 1, 0}, {C, 1, 0},     /* 34 bad */
        {LA, 1, 0}, {C, 0, 1}, {C, 0, 0}, {DIV, 0, 0}, {ST, 0, 0},
        {LC, 1, 0},                                                                              /* 46 view count */
        {XL, 2, 0}, {XN, 1, 0},                                                                  /* 47 view position */
        {XL, 2, 0}, {IG, DONE, 0},                                                               /* 49 view done */
        {XL, 2, 0}, {IG, TITLE, 0},                                                              /* 51 view current */
    };
    static const H handlers[] = {{1, 0, 9}, {3, 9, 4}, {5, 13, 2}, {7, 15, 4}, {9, 19, 4}, {11, 23, 5},
                                 {13, 28, 6}, {15, 34, 12}};
    static const V number_views[] = {{"count", 46, 1}, {"position", 47, 2}, {"done", 49, 2 | BOOL_VIEW}};
    static const V text_views[] = {{"current", 51, 2}};
    Spec spec = {nums, 1, inputs, LEN(inputs), number_views, 3, handlers, LEN(handlers), code, LEN(code),
                 NULL, 0, states, 2, constants, 3, text_views, 1, records, 1, NULL, 0};
    list_spec = spec;
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    double value;
    CHECK(number_view(&app, 0) == 0 && number_view(&app, 1) == 0 && !pure_app_view(&app, 2, &value));
    CHECK(pure_app_view_text(&app, 3, text_span, &(Text){{0}, 0}) == PURE_NOT_FOUND);  /* no item yet */
    CHECK(app.fault == PURE_FAULT_NONE);                                                /* views leave faults alone */
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"a", 1}) == PURE_OK);
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"b", 1}) == PURE_OK);
    CHECK(pure_list_count(app.lists[1]) == 2 && app.values[2].num == 1 && app.values[0].num == 2);
    CHECK(press(&app, 3) == PURE_OK && app.values[2].num == 0);
    CHECK(press(&app, 3) == PURE_OK && app.values[2].num == 0);   /* stops at the first */
    /* Inserting before the current item: the index follows it. */
    CHECK(press(&app, 1) == PURE_OK && app.values[2].num == 1);
    CHECK(!strcmp(item_title(&app, 1, 0), "new") && !strcmp(view_text(&app, 3), "a"));
    CHECK(press(&app, 5) == PURE_OK && number_view(&app, 2) == 1);
    CHECK(press(&app, 6) == PURE_OK && !strcmp(view_text(&app, 3), "ax"));
    CHECK(press(&app, 4) == PURE_OK && app.values[2].num == 2);
    CHECK(press(&app, 4) == PURE_OK && app.values[2].num == 2);   /* stops at the last */
    /* Removing the last item: the index moves to the new last. */
    CHECK(press(&app, 2) == PURE_OK && app.values[2].num == 1 && pure_list_count(app.lists[1]) == 2);
    CHECK(press(&app, 3) == PURE_OK && app.values[2].num == 0);
    /* Removing the current item: the index names the next. */
    CHECK(press(&app, 2) == PURE_OK && app.values[2].num == 0 && !strcmp(view_text(&app, 3), "ax"));
    /* A failing event undoes a set, a remove and an append. */
    CHECK(press(&app, 7) == PURE_INVALID && app.fault == PURE_FAULT_DIVIDE);
    CHECK(pure_list_count(app.lists[1]) == 1 && !strcmp(item_title(&app, 1, 0), "ax") &&
          pure_list_get(app.lists[1], 0, 1).num == 1 && app.values[2].num == 0 && app.values[0].num == 2);
    CHECK(press(&app, 2) == PURE_OK && pure_list_count(app.lists[1]) == 0 && app.values[2].num == 0);
    CHECK(press(&app, 2) == PURE_NOT_FOUND && app.fault == PURE_FAULT_NOT_FOUND);
    CHECK(press(&app, 5) == PURE_NOT_FOUND);
    CHECK(press(&app, 1) == PURE_OK && pure_list_count(app.lists[1]) == 1 && app.values[2].num == 0);
    for (int i = 0; i < 3; ++i) CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"\xea\xb0\x80", 3}) == PURE_OK);
    CHECK(press(&app, 3) == PURE_OK && app.values[2].num == 2);
    CHECK(press(&app, 5) == PURE_OK);

    /* Replacement keeps the list by name. The same record keeps the list
     * itself; a changed record keeps each field by name and kind and gives new
     * fields their default. */
    static const S no_nums[] = {{"made", 0}};
    Spec same = {no_nums, 1, inputs, 0, number_views, 0, handlers, 0, code, 0, NULL, 0, states, 2, constants, 3,
                 text_views, 0, records, 1, NULL, 0};
    CHECK(load(same, &module_b) == PURE_OK);
    const PureList *before = app.lists[1];
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && app.lists[1] == before && app.values[2].num == 2);
    static const RF changed_fields[] = {{"done", 0, 0}, {"note", 1, 1}, {"title", 0, 7}, {"rank", 0, 5}};
    static const R changed[] = {{"task", changed_fields, 4}};
    Spec next = same;
    next.r = changed;
    CHECK(load(next, &module_a) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK && pure_list_count(app.lists[1]) == 4 && app.values[2].num == 2);
    PureCell cell = pure_list_get(app.lists[1], 2, 0);
    CHECK(cell.num == 1);                                           /* done kept by name */
    cell = pure_list_get(app.lists[1], 2, 1);
    CHECK(cell.size == 3 && !memcmp(cell.text, "new", 3));          /* note: its default */
    CHECK(pure_list_get(app.lists[1], 2, 2).num == 7);              /* title is now a number: default */
    CHECK(pure_list_get(app.lists[1], 0, 3).num == 5);
    /* A state whose kind changed starts again. */
    static const T swapped_kinds[] = {{"tasks", 1, 0}, {"at", 3, 0}};
    next.t = swapped_kinds;
    CHECK(load(next, &module_b) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && !app.lists[1] && pure_draft_size(app.texts[1]) == 0 &&
          pure_list_count(app.lists[2]) == 0);
    pure_app_stop(&app);

    /* Verification of list operations. */
    static const T two_lists[] = {{"a", 3, 0}, {"b", 3, 0}, {"ia", 4, 1}};
    static const O other_index[] = {{XL, 3, 0}, {LR, 2, 0}};
    static const H frame[] = {{0, 0, 2}};
    Spec bad = {nums, 1, inputs, 0, number_views, 0, frame, 1, other_index, 2, NULL, 0, two_lists, 3, constants, 3,
                text_views, 0, records, 1, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "index of another list"));
    static const O swapped[] = {{C, 0, 0}, {TK, 0, 0}, {LA, 1, 0}};
    static const H frame3[] = {{0, 0, 3}};
    bad.o = swapped; bad.no = 3; bad.h = frame3;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    static const O short_record[] = {{TK, 0, 0}, {LA, 1, 0}};
    bad.o = short_record; bad.no = 2; bad.h = frame;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "stack underflow"));
    static const O no_field[] = {{XL, 3, 0}, {IG, 1 | 2u << 16, 0}, {ST, 0, 0}};
    bad.o = no_field; bad.no = 3; bad.h = frame3;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "no such state"));
    static const O index_as_number[] = {{XL, 3, 0}, {ST, 0, 0}};
    bad.o = index_as_number; bad.no = 2; bad.h = frame;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    static const V append_view[] = {{"v", 0, 3}};
    bad = (Spec){nums, 1, inputs, 0, append_view, 1, NULL, 0, (O[]){{TK, 0, 0}, {C, 0, 0}, {LA, 1, 0}}, 3, NULL, 0,
                 two_lists, 3, constants, 3, NULL, 0, records, 1, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view changes a state")); /* a body changes its event's lists alone */
    static const T index_of_number[] = {{"ia", 4, 0}};
    bad = (Spec){nums, 1, inputs, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, index_of_number, 1, constants, 3, NULL, 0,
                 records, 1, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "state reference"));
    static const T list_of_nothing[] = {{"a", 3, 1}};
    bad.t = list_of_nothing;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "state reference"));
    bad.t = NULL; bad.nt = 0;
    static const RF repeated[] = {{"x", 0, 0}, {"x", 1, 0}};
    bad.r = (R[]){{"task", repeated, 2}};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "duplicate record field"));
    static const RF far_default[] = {{"x", 1, 3}};
    bad.r = (R[]){{"task", far_default, 1}};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "record field default"));
    static const RF infinite[] = {{"x", 0, INFINITY}};
    bad.r = (R[]){{"task", infinite, 1}};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "record field default"));
    bad.r = (R[]){{"task", NULL, 0}};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "record"));
    bad.r = (R[]){{"made", task_fields, 2}};
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "duplicate name"));
}

/* Damaged list modules either fail to load or keep every index on an item
 * of its list and every text field valid UTF-8. */
static void list_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, list_spec);
    static const char *const words[] = {"a", "\xea\xb0\x80", "\n", ""};
    uint32_t state = 0x85ebca6bu;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        unsigned flips = 1 + next_random(&state) % 3;
        for (unsigned f = 0; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        if (pure_app_start(&app, &module_b, (PureData){0}) != PURE_OK) continue;
        for (unsigned e = 0; e < 24; ++e) {
            uint32_t input = next_random(&state) % 8;
            if (module_b.input[input].binding == PURE_BIND_TEXT) {
                const char *word = words[next_random(&state) % LEN(words)];
                type_in(&app, input, (PureSpan){(const unsigned char *)word, strlen(word)});
            } else if (module_b.input[input].binding == PURE_BIND_PRESS) press(&app, input);
            else frame(&app);
            for (uint32_t v = 0; v < module_b.views; ++v) {
                double value;
                if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_view_text(&app, v, ignore_span, NULL);
                else pure_app_view(&app, v, &value);
            }
            for (uint32_t s = 0; s < module_b.states; ++s) {
                if (module_b.state_type[s] == PURE_STATE_INDEX) {
                    size_t count = pure_list_count(app.lists[module_b.state_ref[s]]);
                    CHECK(app.values[s].num == floor(app.values[s].num) && app.values[s].num >= 0 &&
                          app.values[s].num <= (count ? (double)(count - 1) : 0));
                } else if (module_b.state_type[s] == PURE_STATE_LIST) {
                    const PureRecord *record = &module_b.record[module_b.state_ref[s]];
                    for (size_t at = 0; at < pure_list_count(app.lists[s]); ++at)
                        for (unsigned f = 0; f < record->count; ++f) {
                            PureCell cell = pure_list_get(app.lists[s], at, f);
                            if (module_b.record_field_type[record->first + f] == PURE_RECORD_TEXT)
                                CHECK(pure_utf8_valid((PureSpan){cell.text, cell.size}));
                            else CHECK(isfinite(cell.num));
                        }
                } else if (module_b.state_type[s] == PURE_STATE_NUM) CHECK(isfinite(app.values[s].num));
            }
        }
        pure_app_stop(&app);
    }
    printf("{\"list_module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

static Spec table_spec;

static const char *cell_text(PureApp *app, uint32_t column, size_t row) {
    static Text t;
    t.size = 0;
    t.text[0] = 0;
    CHECK(pure_app_cell_text(app, column, row, text_span, &t) == PURE_OK);
    return t.text;
}

enum { ROW = PURE_OP_ROW, EQ = PURE_OP_EQ, LT = PURE_OP_LT, PICK = PURE_OP_PICK, SLIDE = PURE_OP_SLIDE };

/* A table view has a row per item; its columns read the row and may branch.
 * A value crosses a join when every path brings the same stack. */
static void tables(void) {
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"tasks", 3, 0}, {"at", 4, 1}};
    static const RF task_fields[] = {{"title", 1, 0}, {"done", 2, 0}};
    static const R records[] = {{"task", task_fields, 2}};
    static const char *const constants[] = {"", "x", " ", "empty"};
    static const I inputs[] = {{"typed", NULL, TEXT_INPUT, NULL, 0}, KEY("toggle", "Space")};
    static const O code[] = {
        {TI, 0, 0}, {C, 1, 0}, {LA, 1, 0}, {XE, 1, 0}, {XS, 2, 0},                          /* 0 typed */
        {XL, 2, 0}, {XL, 2, 0}, {IG, DONE, 0}, {NOT, 0, 0}, {IS, DONE, 0},                     /* 5 toggle */
        {LC, 1, 0}, {C, 0, 0}, {GT, 0, 0}, {JZ, 17, 0}, {XL, 2, 0}, {IG, TITLE, 0}, {JMP, 18, 0},
        {TK, 3, 0},                                                                          /* 10 current */
        {ROW, 1, 0}, {IG, TITLE, 0},                                                         /* 18 title */
        {ROW, 1, 0}, {IG, DONE, 0}, {JZ, 25, 0}, {TK, 1, 0}, {JMP, 26, 0}, {TK, 2, 0},         /* 20 mark */
        {ROW, 1, 0}, {XN, 1, 0},                                                             /* 26 pos */
        {ROW, 1, 0}, {XN, 1, 0}, {XL, 2, 0}, {XN, 1, 0}, {EQ, 0, 0},                           /* 28 here */
        {ROW, 1, 0}, {IG, TITLE, 0},                                                         /* 33 a title of another table's */
    };
    static const H handlers[] = {{1, 0, 5}, {3, 5, 5}};
    static const V text_views[] = {{"current", 10, 8}};
    static const W table[] = {{"board", 2, 0, 1, 0}, {"title", 1, 2, 18, 2}, {"mark", 1, 2, 20, 6},
                              {"pos", 0, 2, 26, 2}, {"here", 3, 2, 28, 5}};
    Spec spec = {nums, 1, inputs, 2, NULL, 0, handlers, 2, code, LEN(code), NULL, 0, states, 2, constants, 4,
                 text_views, 1, records, 1, table, 5};
    table_spec = spec;
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(pure_module_view(&module_a, "board") == 1 && pure_module_view(&module_a, "title") == -1 &&
          pure_module_column(&module_a, 1, "title") == 2 && pure_module_column(&module_a, 1, "current") == -1);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    double value;
    CHECK(pure_app_rows(&app, 1) == 0 && !strcmp(view_text(&app, 0), "empty"));   /* the else branch */
    CHECK(pure_app_cell_text(&app, 2, 0, text_span, &(Text){{0}, 0}) == PURE_NOT_FOUND);
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"a", 1}) == PURE_OK);
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"\xeb\xb9\xb5", 3}) == PURE_OK);
    CHECK(press(&app, 1) == PURE_OK);
    CHECK(pure_app_rows(&app, 1) == 2 && !strcmp(view_text(&app, 0), "\xeb\xb9\xb5"));
    CHECK(!strcmp(cell_text(&app, 2, 0), "a") && !strcmp(cell_text(&app, 2, 1), "\xeb\xb9\xb5"));
    CHECK(!strcmp(cell_text(&app, 3, 0), " ") && !strcmp(cell_text(&app, 3, 1), "x"));
    CHECK(pure_app_cell(&app, 4, 1, &value) && value == 1 && pure_app_cell(&app, 5, 0, &value) && value == 0 &&
          pure_app_cell(&app, 5, 1, &value) && value == 1);
    CHECK(!pure_app_cell(&app, 4, 2, &value) && pure_app_cell_text(&app, 2, 2, text_span, &(Text){{0}, 0}) == PURE_NOT_FOUND);
    /* Columns are read by row, other views without one. */
    CHECK(!pure_app_view(&app, 4, &value) && pure_app_view_text(&app, 2, text_span, &(Text){{0}, 0}) == PURE_INVALID);
    CHECK(pure_app_cell_text(&app, 0, 0, text_span, &(Text){{0}, 0}) == PURE_INVALID && pure_app_rows(&app, 0) == 0);
    CHECK(pure_app_view_text(&app, 1, text_span, &(Text){{0}, 0}) == PURE_INVALID);
    pure_app_stop(&app);

    /* Verification of rows, tables and joins. */
    Spec bad = spec;
    static const V row_view[] = {{"current", 18, 2}};
    bad.tv = row_view;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "row outside a column"));
    static const H row_handler[] = {{3, 26, 2}};
    bad = spec; bad.h = row_handler; bad.nh = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "row outside a column"));
    static const W twice[] = {{"board", 2, 0, 1, 0}, {"title", 1, 2, 18, 2}, {"title", 1, 2, 18, 2}};
    bad = spec; bad.w = twice; bad.nw = 3;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "duplicate column"));
    static const W two_tables[] = {{"board", 2, 0, 1, 0}, {"title", 1, 2, 18, 2}, {"other", 2, 0, 1, 0},
                                   {"title", 1, 4, 33, 2}, {"tasks", 0, 4, 26, 2}};
    bad = spec; bad.w = two_tables; bad.nw = 5;
    CHECK(load(bad, &module_b) == PURE_OK);   /* column names belong to their table */
    static const W not_a_table[] = {{"title", 1, 1, 18, 2}};
    bad = spec; bad.w = not_a_table; bad.nw = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view type"));
    static const W over_number[] = {{"board", 2, 0, 0, 0}};
    bad = spec; bad.w = over_number; bad.nw = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "list view's list"));
    static const O other_row[] = {{ROW, 2, 0}, {XN, 2, 0}};
    static const W other_row_column[] = {{"board", 2, 0, 1, 0}, {"pos", 0, 1, 0, 2}};
    bad = spec; bad.o = other_row; bad.no = 2; bad.h = NULL; bad.nh = 0; bad.tv = NULL; bad.ntv = 0;
    bad.w = other_row_column; bad.nw = 2;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "no such state"));
    static const O typed_join[] = {{C, 1, 1}, {JZ, 4, 0}, {TK, 0, 0}, {JMP, 5, 0}, {C, 0, 1}};
    static const V mixed[] = {{"current", 0, 5}};
    bad = spec; bad.o = typed_join; bad.no = 5; bad.h = NULL; bad.nh = 0; bad.tv = mixed; bad.w = NULL; bad.nw = 0;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "join with different stacks"));
    static const O truth_join[] = {{C, 1, 1}, {JZ, 4, 0}, {C, 1, 1}, {JMP, 5, 0}, {C, 0, 1}}; /* a bool is not a number */
    static const V truth_view[] = {{"v", 0, 5}};
    bad.o = truth_join; bad.tv = NULL; bad.ntv = 0; bad.v = truth_view; bad.nv = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "join with different stacks"));
    /* At most 8 joins with a value may be ahead at once. */
    for (unsigned open = 8; open <= 9; ++open) {
        static O nested[1 + 2 * 9 + 9 + 1];
        unsigned n = 0;
        nested[n++] = (O){C, 0, 1};
        for (unsigned k = 0; k < open; ++k) { nested[n++] = (O){C, 1, 0}; nested[n++] = (O){JZ, 1 + 2 * open + k, 0}; }
        for (unsigned k = 0; k < open; ++k) nested[n++] = (O){NEG, 0, 0};
        nested[n++] = (O){ST, 0, 0};
        H frame = {0, 0, n};
        bad = spec; bad.o = nested; bad.no = n; bad.h = &frame; bad.nh = 1; bad.tv = NULL; bad.ntv = 0; bad.w = NULL; bad.nw = 0;
        CHECK(load(bad, &module_b) == (open == 8 ? PURE_OK : PURE_INVALID));
    }
    CHECK(strstr(error, "more than 8 joins ahead"));

    /* PICK copies a value from below, SLIDE drops values under the top: a
     * value used twice is computed once. (3 + 4) * (3 + 4) with a text between. */
    static const O picked[] = {{C, 0, 3}, {C, 0, 4}, {ADD, 0, 0}, {TK, 1, 0}, {PICK, 1, 0}, {PICK, 2, 0}, {MUL, 0, 0},
                               {SLIDE, 2, 0}};
    static const V squared[] = {{"sq", 0, 8}};
    bad = (Spec){nums, 1, inputs, 0, squared, 1, NULL, 0, picked, 8, NULL, 0, NULL, 0, constants, 2, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(bad, &module_b) == PURE_OK);
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK && number_view(&app, 0) == 49);
    pure_app_stop(&app);
    static const O pick_text[] = {{TK, 1, 0}, {C, 0, 1}, {PICK, 1, 0}, {SLIDE, 2, 0}};
    static const V text_left[] = {{"t", 0, 4}};
    bad.v = NULL; bad.nv = 0; bad.tv = text_left; bad.ntv = 1; bad.o = pick_text; bad.no = 4;
    CHECK(load(bad, &module_b) == PURE_OK);
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK && !strcmp(view_text(&app, 0), "x"));
    pure_app_stop(&app);
    static const O pick_type[] = {{TK, 1, 0}, {PICK, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {SLIDE, 1, 0}};
    static const V five[] = {{"sq", 0, 5}}, three[] = {{"sq", 0, 3}};
    bad.o = pick_type; bad.no = 5; bad.tv = NULL; bad.ntv = 0; bad.v = five; bad.nv = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));   /* a copy keeps its type */
    static const O pick_far[] = {{C, 0, 1}, {PICK, 1, 0}, {SLIDE, 1, 0}};
    bad.o = pick_far; bad.no = 3; bad.v = three;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "stack underflow"));
    static const O slide_all[] = {{C, 0, 1}, {C, 0, 2}, {SLIDE, 2, 0}};
    bad.o = slide_all;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "stack underflow"));
    static const O slide_none[] = {{C, 0, 1}, {C, 0, 2}, {SLIDE, 0, 0}};
    bad.o = slide_none;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "stack underflow"));
}

/* Damaged table modules either fail to load or evaluate every cell safely. */
static void table_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, table_spec);
    uint32_t state = 0xc2b2ae35u;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        unsigned flips = 1 + next_random(&state) % 3;
        for (unsigned f = 0; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        if (pure_app_start(&app, &module_b, (PureData){0}) != PURE_OK) continue;
        for (unsigned e = 0; e < 12; ++e) {
            uint32_t input = next_random(&state) % 2;
            if (module_b.input[input].binding == PURE_BIND_TEXT) type_in(&app, input, (PureSpan){(const unsigned char *)"t", 1});
            else if (module_b.input[input].binding == PURE_BIND_PRESS) press(&app, input);
            for (uint32_t v = 0; v < module_b.views; ++v) {
                double value;
                if (!module_b.view_table[v]) {
                    if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_view_text(&app, v, ignore_span, NULL);
                    else pure_app_view(&app, v, &value);
                    continue;
                }
                size_t rows = pure_app_rows(&app, module_b.view_table[v] - 1u);
                for (size_t row = 0; row <= rows; ++row) {
                    if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_cell_text(&app, v, row, ignore_span, NULL);
                    else if (pure_app_cell(&app, v, row, &value)) CHECK(isfinite(value));
                }
            }
        }
        pure_app_stop(&app);
    }
    printf("{\"table_module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

/* ---- Stored states ---------------------------------------------------- */

static char *new_store(void) {
    static char path[64];
    snprintf(path, sizeof(path), "/tmp/pure-module-store-XXXXXX");
    CHECK(mkdtemp(path) && pure_store_init(path) == PURE_OK);
    return path;
}

static void remove_store(const char *path) {
    DIR *entries = opendir(path);
    CHECK(entries);
    struct dirent *entry;
    while ((entry = readdir(entries)))
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) CHECK(unlinkat(dirfd(entries), entry->d_name, 0) == 0);
    CHECK(closedir(entries) == 0 && rmdir(path) == 0);
}

typedef struct { unsigned char bytes[4096]; size_t size; } Bytes;

static bool bytes_span(void *context, PureSpan span) {
    Bytes *b = context;
    CHECK(b->size + span.size <= sizeof(b->bytes));
    memcpy(b->bytes + b->size, span.data, span.size);
    b->size += span.size;
    return true;
}

/* Two apps of one module hold equal states: numbers bit for bit, texts and
 * list items byte for byte. */
static void same_states(const PureApp *a, const PureApp *b) {
    const PureModule *m = a->module;
    for (uint32_t i = 0; i < m->states; ++i) {
        if (m->state_type[i] == PURE_STATE_TEXT) {
            static Bytes x, y;
            x.size = y.size = 0;
            CHECK(pure_draft_read(a->texts[i], 0, pure_draft_size(a->texts[i]), bytes_span, &x) == PURE_OK);
            CHECK(pure_draft_read(b->texts[i], 0, pure_draft_size(b->texts[i]), bytes_span, &y) == PURE_OK);
            CHECK(x.size == y.size && !memcmp(x.bytes, y.bytes, x.size));
        } else if (m->state_type[i] == PURE_STATE_LIST) {
            const PureRecord *r = &m->record[m->state_ref[i]];
            CHECK(pure_list_count(a->lists[i]) == pure_list_count(b->lists[i]));
            for (size_t at = 0; at < pure_list_count(a->lists[i]); ++at)
                for (unsigned f = 0; f < r->count; ++f) {
                    PureCell x = pure_list_get(a->lists[i], at, f), y = pure_list_get(b->lists[i], at, f);
                    CHECK(!memcmp(&x.num, &y.num, sizeof(x.num)) && x.size == y.size && (!x.size || !memcmp(x.text, y.text, x.size)));
                }
        } else CHECK(!memcmp(&a->values[i].num, &b->values[i].num, sizeof(double)));
    }
}

/* The same random events on an app in memory and on one whose states are
 * stored and which restarts from them every few events: equal after every
 * step, failed events included. */
static void stored_equivalence(Spec spec, const char *const *words, size_t word_count, uint32_t seed) {
    char *path = new_store();
    CHECK(load(spec, &module_a) == PURE_OK);
    PureApp memory, stored;
    CHECK(pure_app_start(&memory, &module_a, (PureData){0}) == PURE_OK);
    CHECK(pure_app_start(&stored, &module_a, pure_tree_data(path)) == PURE_OK);
    unsigned restarts = 0;
    for (unsigned step = 0; step < 400; ++step) {
        uint32_t input = next_random(&seed) % module_a.inputs;
        PureResult a, b;
        if (module_a.input[input].binding == PURE_BIND_TEXT) {
            const char *word = words[next_random(&seed) % word_count];
            PureSpan text = {(const unsigned char *)word, strlen(word)};
            a = type_in(&memory, input, text);
            b = type_in(&stored, input, text);
        } else {
            a = press(&memory, input);
            b = press(&stored, input);
        }
        CHECK(a == b);
        same_states(&memory, &stored);
        if (next_random(&seed) % 7 == 0) {
            pure_app_stop(&stored);
            CHECK(pure_app_start(&stored, &module_a, pure_tree_data(path)) == PURE_OK);
            same_states(&memory, &stored);
            ++restarts;
        }
    }
    CHECK(restarts > 20);
    pure_app_stop(&memory);
    pure_app_stop(&stored);
    remove_store(path);
}

/* One event changes a number, a text and a list; the process dies at each
 * commit stage. Starting again finds all three as before or all as after. */
enum { NOTE = 1, TASKS = 3 };
static const S crash_nums[] = {{"n", 0}};
static const T crash_states[] = {{"note", 1, 0}, {"at", 2, 1}, {"tasks", 3, 0}, {"i", 4, 3}};
static const RF crash_fields[] = {{"title", 1, 0}, {"done", 0, 0}};
static const R crash_records[] = {{"task", crash_fields, 2}};
static const char *const crash_constants[] = {"", "x"};
static const I crash_inputs[] = {KEY("go", "KeyG")};
static const O crash_code[] = {
    {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},              /* n = n + 1 */
    {CUL, 2, 0}, {TK, 1, 0}, {TINS, 1, 0},                      /* note.insert(at, "x") */
    {TK, 1, 0}, {L, 0, 0}, {LA, 3, 0},                          /* tasks.append(task { "x", n }) */
    {XE, 3, 0}, {XS, 4, 0},                                     /* i = tasks.last */
};
static const H crash_handlers[] = {{1, 0, 12}};

static unsigned consistent(const PureApp *app) {
    unsigned n = (unsigned)app->values[0].num;
    CHECK(app->values[0].num == n && pure_draft_size(app->texts[NOTE]) == n && app->values[2].num == n);
    CHECK(pure_list_count(app->lists[TASKS]) == n && app->values[4].num == (n ? n - 1 : 0));
    for (unsigned k = 0; k < n; ++k) CHECK(pure_list_get(app->lists[TASKS], k, 1).num == k + 1);
    return n;
}

/* A checkpoint whose image cannot be written (its write fails every time) costs each save one try: the save returns
 * and the next one tries again (it used to pick the same list again at once, forever); once writes succeed the image
 * is written, and after a start the list is as the saves left it. A list of one item changed in place: what is logged
 * outgrows its items at once, so a checkpoint is due within a few saves. */
static void failing_checkpoints(void) {
    extern unsigned long pure_save_test_checkpoints;
    enum { TASK_LIST = 1 };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"tasks", 3, 0}};
    static const RF fields[] = {{"title", 1, 0}, {"done", 0, 0}};
    static const R records[] = {{"task", fields, 2}};
    static const char *const constants[] = {"", "x"};
    static const I inputs[] = {KEY("add", "KeyA"), KEY("set", "KeyS")};
    static const O code[] = {
        {TK, 1, 0}, {L, 0, 0}, {LA, TASK_LIST, 0},                                       /* add: tasks.append(task { "x", n }) */
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, {XF, TASK_LIST, 0}, {L, 0, 0}, {IS, TASK_LIST | 1u << 16, 0}, /* set: n += 1; tasks.first.done = n */
    };
    static const H handlers[] = {{1, 0, 3}, {3, 3, 7}};
    Spec spec = {nums, 1, inputs, 2, NULL, 0, handlers, 2, code, LEN(code), NULL, 0, states, 1, constants, 2, NULL, 0, records, 1,
                 NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "failing checkpoints: %s\n", error); abort(); }
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && press(&app, 0) == PURE_OK);
    unsigned long before = pure_save_test_checkpoints;
    fail_stage = PURE_IMAGE_BEFORE_RENAME;
    for (int k = 0; k < 40; ++k) CHECK(press(&app, 1) == PURE_OK); /* due within a few: every write fails */
    CHECK(pure_save_test_checkpoints == before);
    fail_stage = -1;
    CHECK(press(&app, 1) == PURE_OK && pure_save_test_checkpoints > before);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(app.values[0].num == 41 && pure_list_count(app.lists[TASK_LIST]) == 1 && pure_list_get(app.lists[TASK_LIST], 0, 1).num == 41);
    pure_app_stop(&app);
    remove_store(path);
    printf("{\"failing_checkpoints\":{\"saves\":42}}\n");
}

/* A stored text does not hold a list's image back: a checkpoint's snapshot
 * shares each stored text as its store holds it, and a draft opened by path
 * (pure_tree_data: pure-run's and Vega's) shared none, so no checkpoint ever
 * began and the log kept every change; and since the snapshot shared the
 * lists before it came to the text, each failed one left them marked, and
 * the items they let go piled up as retired, one more each save. The list of
 * one item changed in place (as above) beside a text "x", on a path and
 * through a handle: as many checkpoints both ways, none of that piling up, a
 * snapshot that reads the text, and a start that finds the saves. */
static void checkpoints_beside_texts(void) {
    extern unsigned long pure_save_test_checkpoints;
    enum { TASK_LIST = 1, NOTE_TEXT = 2 };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"tasks", 3, 0}, {"note", 1, 1}};
    static const RF fields[] = {{"title", 1, 0}, {"done", 0, 0}};
    static const R records[] = {{"task", fields, 2}};
    static const char *const constants[] = {"", "x"};
    static const I inputs[] = {KEY("add", "KeyA"), KEY("set", "KeyS")};
    static const O code[] = {
        {TK, 1, 0}, {L, 0, 0}, {LA, TASK_LIST, 0},                                       /* add: tasks.append(task { "x", n }) */
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, {XF, TASK_LIST, 0}, {L, 0, 0}, {IS, TASK_LIST | 1u << 16, 0}, /* set: n += 1; tasks.first.done = n */
    };
    static const H handlers[] = {{1, 0, 3}, {3, 3, 7}};
    Spec spec = {nums, 1, inputs, 2, NULL, 0, handlers, 2, code, LEN(code), NULL, 0, states, 2, constants, 2, NULL, 0, records, 1,
                 NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "checkpoints beside texts: %s\n", error); abort(); }
    unsigned long written[2];
    size_t most[2] = {0, 0};
    for (int handle = 0; handle < 2; ++handle) {
        char *path = new_store();
        PureStore *store = NULL;
        PureApp app;
        CHECK(!handle || pure_store_open(path, &store) == PURE_OK);
        CHECK(pure_app_start(&app, &module_a, handle ? pure_store_data(store) : pure_tree_data(path)) == PURE_OK &&
              press(&app, 0) == PURE_OK);
        unsigned long before = pure_save_test_checkpoints;
        for (int k = 0; k < 40; ++k) {
            CHECK(press(&app, 1) == PURE_OK);
            if (app.retired.count > most[handle]) most[handle] = app.retired.count;
        }
        written[handle] = pure_save_test_checkpoints - before;
        PureSnapshot *snapshot = pure_app_snapshot(&app);
        PureApp reader = {0};
        CHECK(snapshot && pure_app_read(&reader, snapshot) && !strcmp(state_text(&reader, NOTE_TEXT), "x"));
        pure_app_stop(&reader);
        pure_snapshot_release(snapshot);
        pure_app_stop(&app);
        CHECK(pure_app_start(&app, &module_a, handle ? pure_store_data(store) : pure_tree_data(path)) == PURE_OK);
        CHECK(app.values[0].num == 40 && pure_list_count(app.lists[TASK_LIST]) == 1 &&
              pure_list_get(app.lists[TASK_LIST], 0, 1).num == 40);
        pure_app_stop(&app);
        pure_store_close(store);
        remove_store(path);
    }
    /* Between two snapshots the retired hold the items let go since the newer: a few here, not one a save. */
    CHECK(written[0] && written[0] == written[1] && most[0] == most[1] && most[0] < 10);
    printf("{\"checkpoints_beside_texts\":{\"path\":%lu,\"handle\":%lu,\"retired_at_most\":%zu}}\n", written[0], written[1],
           most[0]);
}

/* A file's bytes (NULL when it cannot be read). */
static unsigned char *read_file(const char *name, size_t *size) {
    FILE *file = fopen(name, "rb");
    unsigned char *bytes = NULL;
    long length = file && !fseek(file, 0, SEEK_END) ? ftell(file) : -1;
    if (length >= 0 && !fseek(file, 0, SEEK_SET) && (bytes = malloc((size_t)length + 1)) &&
        fread(bytes, 1, (size_t)length, file) != (size_t)length) free(bytes), bytes = NULL;
    if (file) fclose(file);
    *size = length > 0 ? (size_t)length : 0;
    return bytes;
}

/* An app holds its store while it runs: another process's app on it does not
 * start (busy) and leaves the log as it was, the first goes on saving, and
 * once it stops the other starts on what it saved. */
static void one_app_a_store(void) {
    char *path = new_store();
    Spec spec = {crash_nums, 1, crash_inputs, 1, NULL, 0, crash_handlers, 1, crash_code, LEN(crash_code), NULL, 0,
                 crash_states, 4, crash_constants, 2, NULL, 0, crash_records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && press(&app, 0) == PURE_OK);
    char log[512];
    snprintf(log, sizeof(log), "%s/log-0", path);
    size_t size, again;
    unsigned char *before = read_file(log, &size), *after;
    CHECK(before);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        PureApp other;
        _exit(pure_app_start(&other, &module_a, pure_tree_data(path)) == PURE_BUSY ? 0 : 1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK((after = read_file(log, &again)) && again == size && !memcmp(after, before, size));
    free(before), free(after);
    CHECK(press(&app, 0) == PURE_OK && consistent(&app) == 2);
    pure_app_stop(&app);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        PureApp other;
        bool started = pure_app_start(&other, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&other) == 2;
        pure_app_stop(&other);
        _exit(started ? 0 : 1);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    remove_store(path);
    printf("{\"one_app_a_store\":{\"refused\":1}}\n");
}

static void stored_crashes(void) {
    char *path = new_store();
    Spec spec = {crash_nums, 1, crash_inputs, 1, NULL, 0, crash_handlers, 1, crash_code, LEN(crash_code), NULL, 0,
                 crash_states, 4, crash_constants, 2, NULL, 0, crash_records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && consistent(&app) == 1);
    pure_app_stop(&app);
    unsigned expected = 1;
    for (int stage = PURE_AFTER_HEADER; stage <= PURE_BEFORE_DIR_SYNC; ++stage) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            PureApp doomed;
            if (pure_app_start(&doomed, &module_a, pure_tree_data(path)) != PURE_OK) _exit(1);
            crash = 1;
            fail_stage = stage;
            press(&doomed, 0);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
        if (stage == PURE_BEFORE_DIR_SYNC) ++expected; /* the head was written */
        CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == expected);
        pure_app_stop(&app);
    }
    /* The list's change goes to the log before the tree commits: dying before
     * or after writing it there, the save's entry does not count (the tree
     * has not its number), and all three are as before. */
    for (int stage = PURE_LOG_BEFORE_WRITE; stage <= PURE_LOG_BEFORE_SYNC; ++stage) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            PureApp doomed;
            if (pure_app_start(&doomed, &module_a, pure_tree_data(path)) != PURE_OK) _exit(1);
            crash = 1;
            fail_stage = stage;
            press(&doomed, 0);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
        CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == expected);
        pure_app_stop(&app);
    }
    /* A failed commit leaves the app and the store as they were; after an
     * uncertain one the app no longer matches the store and its events fail
     * until it starts again, from what the store has. */
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    for (fail_stage = PURE_AFTER_HEADER; fail_stage <= PURE_BEFORE_RENAME; ++fail_stage) {
        CHECK(press(&app, 0) == PURE_STORE_ERROR && consistent(&app) == expected);
    }
    fail_stage = PURE_BEFORE_DIR_SYNC;
    CHECK(press(&app, 0) == PURE_UNCERTAIN && consistent(&app) == expected);
    fail_stage = -1;
    CHECK(press(&app, 0) == PURE_CONFLICT && consistent(&app) == expected);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == expected + 1);
    CHECK(press(&app, 0) == PURE_OK && consistent(&app) == expected + 2);
    /* The log refusing its entry fails the save and changes nothing; the log
     * failing its sync leaves it uncertain: no save follows until the app
     * starts again, and then the entry does not count (the tree has not its
     * number). */
    fail_stage = PURE_LOG_BEFORE_WRITE;
    CHECK(press(&app, 0) == PURE_STORE_ERROR && consistent(&app) == expected + 2);
    fail_stage = PURE_LOG_BEFORE_SYNC;
    CHECK(press(&app, 0) == PURE_UNCERTAIN && consistent(&app) == expected + 2);
    fail_stage = -1;
    CHECK(press(&app, 0) == PURE_CONFLICT);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == expected + 2);
    CHECK(press(&app, 0) == PURE_OK && consistent(&app) == expected + 3);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == expected + 3);
    pure_app_stop(&app);
    remove_store(path);
}

/* A save that changes numbers alone (no list, so no log entry) and whose
 * commit may yet be stored leaves the app uncertain all the same: the next
 * event, which changes a list alone, is refused, and starting again finds
 * what the store has (review 004, F2). */
static void uncertain_numbers(void) {
    char *path = new_store();
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"rows", 3, 0}};
    static const RF fields[] = {{"value", 0, 0}};
    static const R records[] = {{"row", fields, 1}};
    static const I inputs[] = {KEY("inc", "KeyI"), KEY("add", "KeyA")};
    static const O code[] = {
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, /* n = n + 1 */
        {L, 0, 0}, {LA, 1, 0},                         /* rows.append(row { n }) */
    };
    static const H handlers[] = {{1, 0, 4}, {3, 4, 2}};
    Spec spec = {nums, 1, inputs, 2, NULL, 0, handlers, 2, code, LEN(code), NULL, 0, states, 1, NULL, 0, NULL, 0,
                 records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    fail_stage = PURE_BEFORE_DIR_SYNC;
    CHECK(press(&app, 0) == PURE_UNCERTAIN && app.uncertain && app.values[0].num == 0);
    fail_stage = -1;
    CHECK(press(&app, 1) == PURE_CONFLICT && !pure_list_count(app.lists[1]));
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 1 &&
          !pure_list_count(app.lists[1]));
    CHECK(press(&app, 1) == PURE_OK && pure_list_get(app.lists[1], 0, 0).num == 1);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 1 &&
          pure_list_count(app.lists[1]) == 1 && pure_list_get(app.lists[1], 0, 0).num == 1);
    pure_app_stop(&app);
    remove_store(path);
}

/* The same through a handle the host keeps open while the app starts again:
 * the writer it holds reads its head again at once after the uncertain
 * commit (and makes it durable), so the new start finds what the store has
 * there too. */
static void uncertain_on_a_handle(void) {
    char *path = new_store();
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"rows", 3, 0}};
    static const RF fields[] = {{"value", 0, 0}};
    static const R records[] = {{"row", fields, 1}};
    static const I inputs[] = {KEY("inc", "KeyI"), KEY("add", "KeyA")};
    static const O code[] = {
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, /* n = n + 1 */
        {L, 0, 0}, {LA, 1, 0},                         /* rows.append(row { n }) */
    };
    static const H handlers[] = {{1, 0, 4}, {3, 4, 2}};
    Spec spec = {nums, 1, inputs, 2, NULL, 0, handlers, 2, code, LEN(code), NULL, 0, states, 1, NULL, 0, NULL, 0,
                 records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    PureStore *store;
    PureApp app;
    CHECK(pure_store_open(path, &store) == PURE_OK && pure_app_start(&app, &module_a, pure_store_data(store)) == PURE_OK);
    fail_stage = PURE_BEFORE_DIR_SYNC;
    CHECK(press(&app, 0) == PURE_UNCERTAIN && app.uncertain && app.values[0].num == 0);
    fail_stage = -1;
    CHECK(press(&app, 1) == PURE_CONFLICT && !pure_list_count(app.lists[1]));
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_store_data(store)) == PURE_OK && app.values[0].num == 1 &&
          !pure_list_count(app.lists[1]));
    CHECK(press(&app, 1) == PURE_OK && pure_list_get(app.lists[1], 0, 0).num == 1);
    pure_app_stop(&app);
    pure_store_close(store);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 1 &&
          pure_list_count(app.lists[1]) == 1 && pure_list_get(app.lists[1], 0, 0).num == 1);
    pure_app_stop(&app);
    remove_store(path);
}

/* Frames a host defers (027's 4d: a frame is a message, saved as each is unless deferred) are stored by a save or by
 * the next event it does not defer; a stop alone leaves them out. */
static void stored_frames(void) {
    char *path = new_store();
    static const O code[] = {{L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}};
    static const H handlers[] = {{0, 0, 4}, {1, 0, 0}};
    Spec spec = {crash_nums, 1, crash_inputs, 1, NULL, 0, handlers, 2, code, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                 NULL, 0, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && pure_app_defer(&app, true));
    for (int i = 0; i < 5; ++i) CHECK(frame(&app) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 0);
    CHECK(pure_app_defer(&app, true));
    for (int i = 0; i < 3; ++i) CHECK(frame(&app) == PURE_OK);
    CHECK(pure_app_save(&app) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 3);
    CHECK(pure_app_defer(&app, true));
    for (int i = 0; i < 2; ++i) CHECK(frame(&app) == PURE_OK);
    CHECK(pure_app_defer(&app, false) && press(&app, 0) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 5);
    pure_app_stop(&app);
    remove_store(path);
}

/* A message's changes are stored with its event, and one that fails stores nothing. */
static void stored_messages(void) {
    char *path = new_store();
    CHECK(load(message_spec, &module_a) == PURE_OK);
    PureApp app;
    unsigned char buffer[64];
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(pure_app_message(&app, 1, edit_payload(buffer, 2, 3, "hello")) == PURE_OK && replied(&app, "hello"));
    CHECK(pure_app_message(&app, 2, edit_payload(buffer, 0, 0, "-world, long")) == PURE_LIMIT && app.values[0].num == 1);
    CHECK(pure_app_message(&app, 2, edit_payload(buffer, 0, 0, "!")) == PURE_OK && app.values[0].num == 2);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[0].num == 2 && app.values[1].num == 5);
    pure_app_stop(&app);
    remove_store(path);
}

/* A stored list whose record changed keeps each field by name, when the app
 * starts from it and when its module is replaced; stored values that no
 * longer fit fall back, and damaged stored values stop the start. */
static void stored_migration(void) {
    char *path = new_store();
    static const RF changed_fields[] = {{"done", 0, 0}, {"note", 1, 1}, {"title", 1, 0}, {"rank", 0, 5}};
    static const R changed[] = {{"task", changed_fields, 4}};
    Spec before = {crash_nums, 1, crash_inputs, 1, NULL, 0, crash_handlers, 1, crash_code, LEN(crash_code), NULL, 0,
                   crash_states, 4, crash_constants, 2, NULL, 0, crash_records, 1, NULL, 0};
    Spec after = before;
    after.r = changed;
    after.h = NULL;
    after.nh = 0;
    CHECK(load(before, &module_a) == PURE_OK && load(after, &module_b) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK);
    pure_app_stop(&app);
    for (int round = 0; round < 2; ++round) { /* migrated, then stored as migrated */
        CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK && pure_list_count(app.lists[TASKS]) == 2);
        PureCell note = pure_list_get(app.lists[TASKS], 1, 1), title = pure_list_get(app.lists[TASKS], 1, 2);
        CHECK(pure_list_get(app.lists[TASKS], 1, 0).num == 2 && pure_list_get(app.lists[TASKS], 1, 3).num == 5);
        CHECK(note.size == 1 && note.text[0] == 'x' && title.size == 1 && title.text[0] == 'x');
        CHECK(app.values[0].num == 2 && app.values[4].num == 1 && pure_draft_size(app.texts[NOTE]) == 2);
        pure_app_stop(&app);
    }
    /* Back to the first record by replacing the module; the next save stores it. */
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK && press(&app, 0) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == 3);
    pure_app_stop(&app);
    /* Stored numbers that no longer fit their state start again. */
    PureDraft *values;
    int64_t revision;
    CHECK(pure_state_open(path, "values", &values) == PURE_OK);
    unsigned char record[64] = "PVS1";
    size_t at = 4;
    const char *names[] = {"at", "i", "n"};
    double stored[] = {100, 7.5, 9};
    uint8_t types[] = {PURE_STATE_CURSOR, PURE_STATE_INDEX, PURE_STATE_NUM};
    for (unsigned k = 0; k < 3; ++k) {
        record[at++] = types[k];
        record[at++] = (unsigned char)strlen(names[k]);
        memcpy(record + at, names[k], strlen(names[k]));
        at += strlen(names[k]);
        uint64_t bits;
        memcpy(&bits, &stored[k], sizeof(bits));
        for (unsigned b = 0; b < 8; ++b) record[at++] = (unsigned char)(bits >> (8 * b));
    }
    CHECK(pure_draft_splice(values, 0, pure_draft_size(values), (PureSpan){record, at}) == PURE_OK);
    CHECK(pure_draft_commit(values, &revision) == PURE_OK);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(app.values[0].num == 9 && app.values[2].num == 0 && app.values[4].num == 0);
    pure_app_stop(&app);
    /* Damaged stored lists (their images) and texts are refused, not replaced. */
    char image[128];
    snprintf(image, sizeof(image), "%s/image-tasks", path);
    int fd = open(image, O_RDWR);
    unsigned char byte;
    CHECK(fd >= 0 && pread(fd, &byte, 1, 20) == 1);
    byte ^= 0x40;
    CHECK(pwrite(fd, &byte, 1, 20) == 1);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_STORE_ERROR);
    byte ^= 0x40;
    CHECK(pwrite(fd, &byte, 1, 20) == 1 && !close(fd));
    PureDraft *draft;
    CHECK(pure_state_open(path, "text-note", &draft) == PURE_OK);
    CHECK(pure_draft_splice(draft, 0, 0, (PureSpan){(const unsigned char *)"\xff", 1}) == PURE_OK);
    CHECK(pure_draft_commit(draft, &revision) == PURE_OK);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_STORE_ERROR);
    CHECK(pure_draft_splice(draft, 0, 1, (PureSpan){0}) == PURE_OK && pure_draft_commit(draft, &revision) == PURE_OK);
    pure_draft_close(draft);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(pure_list_count(app.lists[TASKS]) == 3 && pure_draft_size(app.texts[NOTE]) == 3 && app.values[0].num == 9);
    pure_app_stop(&app);
    pure_draft_close(values);
    remove_store(path);
}

extern unsigned long pure_save_test_checkpoints;

/* Transient states (018) are the app's while it runs, undone with a failed
 * event, never stored: a start begins them anew. Replacing the module moves
 * a state between stored and transient: one stored from then on is saved,
 * and one no longer stored is to the store as a dropped state. */
static void transient_states(void) {
    enum { N, T_, NOTE_, LOG, I_, KEEP, PICK, REQ = PURE_OP_REQUIRE, TSET_ = PURE_OP_TEXT_SET };
    static const S nums[] = {{"n", 0}};
    static const T a_states[] = {{"t", 0 | TR, 0}, {"note", 1 | TR, 1}, {"log", 3 | TR, 0}, {"i", 4 | TR, LOG},
                                 {"keep", 3, 0}, {"pick", 4 | TR, KEEP}};
    static const T b_states[] = {{"t", 0, 0}, {"note", 1, 1}, {"log", 3, 0}, {"i", 4 | TR, LOG},
                                 {"keep", 3 | TR, 0}, {"pick", 4 | TR, KEEP}};
    static const T stored_index[] = {{"t", 0 | TR, 0}, {"note", 1 | TR, 1}, {"log", 3 | TR, 0}, {"i", 4, LOG},
                                     {"keep", 3, 0}, {"pick", 4 | TR, KEEP}};
    static const RF fields[] = {{"value", 0, 0}};
    static const R records[] = {{"row", fields, 1}};
    static const char *const constants[] = {"", "x"};
    static const I inputs[] = {KEY("inc", "KeyI"), KEY("fail", "KeyF"), KEY("touch", "KeyT")};
    static const O code[] = {
        {L, N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, N, 0},                 /* n = n + 1 */
        {L, T_, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, T_, 0},               /* t = t + 1 */
        {L, T_, 0}, {LA, LOG, 0}, {L, N, 0}, {LA, KEEP, 0},            /* log.append(row { t }), keep.append(row { n }) */
        {XE, LOG, 0}, {XS, I_, 0}, {XE, KEEP, 0}, {XS, PICK, 0},       /* i = log.last, pick = keep.last */
        {TL, NOTE_, 0}, {TK, 1, 0}, {CAT, 0, 0}, {TSET_, NOTE_, 0},     /* note = note + "x" */
        /* fail: the transient changes, then a require that fails */
        {L, T_, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, T_, 0}, {L, T_, 0}, {LA, LOG, 0},
        {TL, NOTE_, 0}, {TK, 1, 0}, {CAT, 0, 0}, {TSET_, NOTE_, 0}, {C, 1, 0}, {REQ, 0, 0},
        /* touch: only transient states */
        {L, T_, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, T_, 0}, {L, T_, 0}, {LA, LOG, 0},
    };
    static const H handlers[] = {{1, 0, 20}, {3, 20, 12}, {5, 32, 6}};
    Spec a = {nums, 1, inputs, 3, NULL, 0, handlers, 3, code, LEN(code), NULL, 0, a_states, 6, constants, 2, NULL, 0,
              records, 1, NULL, 0};
    Spec b = a, c = a;
    b.t = b_states;
    c.t = stored_index;
    PureModule refused = {0};
    CHECK(load(c, &refused) != PURE_OK && strstr(error, "stored position in a transient state"));
    CHECK(load(a, &module_a) == PURE_OK && load(b, &module_b) == PURE_OK);
    CHECK(pure_state_transient(&module_a, T_) && !pure_state_transient(&module_a, KEEP) && !pure_state_transient(&module_b, T_));
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK);
    CHECK(app.values[N].num == 2 && app.values[T_].num == 2 && pure_list_count(app.lists[LOG]) == 2 &&
          pure_list_count(app.lists[KEEP]) == 2 && app.values[I_].num == 1 && app.values[PICK].num == 1 &&
          pure_draft_size(app.texts[NOTE_]) == 3);
    /* A snapshot copies a transient text, and shares its lists as any other. */
    PureSnapshot *snapshot = pure_app_snapshot(&app);
    PureApp reader = {0};
    CHECK(snapshot);
    pure_app_read(&reader, snapshot);
    CHECK(pure_draft_size(reader.texts[NOTE_]) == 3 && pure_list_count(reader.lists[LOG]) == 2 && reader.values[T_].num == 2);
    pure_app_stop(&reader);
    pure_snapshot_release(snapshot);
    /* A failed event undoes transient states too. */
    CHECK(press(&app, 1) != PURE_OK && app.values[T_].num == 2 &&
          pure_list_count(app.lists[LOG]) == 2 && pure_draft_size(app.texts[NOTE_]) == 3);
    /* Changing only transient states stores nothing. */
    uint64_t seq = app.seq;
    for (int k = 0; k < 3; ++k) CHECK(press(&app, 2) == PURE_OK);
    CHECK(app.seq == seq && app.values[T_].num == 5 && pure_list_count(app.lists[LOG]) == 5);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(app.values[N].num == 2 && pure_list_count(app.lists[KEEP]) == 2 && app.values[T_].num == 0 &&
          !pure_list_count(app.lists[LOG]) && app.values[I_].num == 0 && app.values[PICK].num == 0 &&
          pure_draft_size(app.texts[NOTE_]) == 1);
    /* Into b: t, note and log are stored from now on, keep is not. */
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && app.values[T_].num == 2 && pure_list_count(app.lists[LOG]) == 2 &&
          pure_list_count(app.lists[KEEP]) == 4 && pure_draft_size(app.texts[NOTE_]) == 3);
    CHECK(press(&app, 0) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK);
    CHECK(app.values[N].num == 5 && app.values[T_].num == 3 && pure_list_count(app.lists[LOG]) == 3 &&
          pure_list_get(app.lists[LOG], 2, 0).num == 3 && pure_draft_size(app.texts[NOTE_]) == 4 &&
          !pure_list_count(app.lists[KEEP]));
    pure_app_stop(&app);
    /* Back in a, keep is stored again: what the store has of it is what it held when it stopped being stored. */
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(app.values[N].num == 5 && pure_list_count(app.lists[KEEP]) == 4 && app.values[T_].num == 0 &&
          !pure_list_count(app.lists[LOG]) && pure_draft_size(app.texts[NOTE_]) == 1);
    pure_app_stop(&app);
    remove_store(path);
}

static void stored_states(void) {
    static const char *const list_words[] = {"a", "\xea\xb0\x80", "", "\n", "\xf0\x9f\x98\x80"};
    static const char *const text_words[] = {"a", "\xea\xb0\x80", "\n", "\xf0\x9f\x98\x80", "xy\nz", ""};
    unsigned long checkpoints = pure_save_test_checkpoints;
    stored_equivalence(list_spec, list_words, LEN(list_words), 0x9e3779b9u);
    CHECK(pure_save_test_checkpoints > checkpoints + 5); /* images written again as the log grew */
    stored_equivalence(text_spec, text_words, LEN(text_words), 0x7f4a7c15u);
    stored_crashes();
    failing_checkpoints();
    checkpoints_beside_texts();
    one_app_a_store();
    uncertain_numbers();
    uncertain_on_a_handle();
    stored_frames();
    stored_messages();
    stored_migration();
    transient_states();
}

/* ---- Deferred saving ---------------------------------------------------- */

typedef struct { uint32_t input; const char *word; } Step;

static PureResult apply_step(PureApp *app, Step step) {
    if (step.word) return type_in(app, step.input, (PureSpan){(const unsigned char *)step.word, strlen(step.word)});
    return press(app, step.input);
}

/* Deferred events apply at once and last only through a save: an app that
 * stops without saving comes back as it was at the last save. The oracle is
 * an app in memory that replays exactly the saved events. */
static void deferred_equivalence(Spec spec, const char *const *words, size_t word_count, uint32_t seed) {
    char *path = new_store();
    CHECK(load(spec, &module_a) == PURE_OK);
    static Step history[2000];
    size_t saved = 0, applied = 0;
    PureApp memory, stored;
    CHECK(pure_app_start(&memory, &module_a, (PureData){0}) == PURE_OK);
    CHECK(pure_app_start(&stored, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(pure_app_defer(&stored, true) && !pure_app_defer(&memory, true));
    unsigned lost = 0, saves = 0;
    for (unsigned step = 0; step < 600; ++step) {
        Step next = {next_random(&seed) % module_a.inputs, NULL};
        if (module_a.input[next.input].binding == PURE_BIND_TEXT) next.word = words[next_random(&seed) % word_count];
        PureResult a = apply_step(&memory, next), b = apply_step(&stored, next);
        CHECK(a == b);
        if (a == PURE_OK) history[applied++] = next;
        same_states(&memory, &stored);
        uint32_t roll = next_random(&seed) % 16;
        if (roll < 3) {
            CHECK(pure_app_save(&stored) == PURE_OK);
            saved = applied;
            ++saves;
        } else if (roll == 3) {
            /* Stop without saving: only saved events come back. */
            pure_app_stop(&stored);
            pure_app_stop(&memory);
            CHECK(pure_app_start(&stored, &module_a, pure_tree_data(path)) == PURE_OK && pure_app_defer(&stored, true));
            CHECK(pure_app_start(&memory, &module_a, (PureData){0}) == PURE_OK);
            for (size_t k = 0; k < saved; ++k) CHECK(apply_step(&memory, history[k]) == PURE_OK);
            lost += (unsigned)(applied - saved);
            applied = saved;
            same_states(&memory, &stored);
        }
    }
    CHECK(saves > 50 && lost > 0);
    pure_app_stop(&memory);
    pure_app_stop(&stored);
    remove_store(path);
}

/* A burst of events is saved with one commit: when that commit fails every
 * event of the burst is undone, and a process that dies while saving comes
 * back with all of the burst or none of it. */
static void deferred_bursts(void) {
    char *path = new_store();
    Spec spec = {crash_nums, 1, crash_inputs, 1, NULL, 0, crash_handlers, 1, crash_code, LEN(crash_code), NULL, 0,
                 crash_states, 4, crash_constants, 2, NULL, 0, crash_records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && pure_app_defer(&app, true));
    for (int i = 0; i < 5; ++i) CHECK(press(&app, 0) == PURE_OK);
    CHECK(consistent(&app) == 5 && app.events == 5);
    for (fail_stage = PURE_AFTER_HEADER; fail_stage <= PURE_BEFORE_RENAME; fail_stage += 2) {
        CHECK(pure_app_save(&app) == PURE_STORE_ERROR && consistent(&app) == 0 && app.events == 0);
        for (int i = 0; i < 5; ++i) CHECK(press(&app, 0) == PURE_OK);
    }
    fail_stage = -1;
    CHECK(pure_app_save(&app) == PURE_OK && consistent(&app) == 5);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == 5);
    pure_app_stop(&app);
    unsigned expected = 5;
    for (int stage = PURE_AFTER_HEADER; stage <= PURE_BEFORE_DIR_SYNC; ++stage) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            PureApp doomed;
            if (pure_app_start(&doomed, &module_a, pure_tree_data(path)) != PURE_OK || !pure_app_defer(&doomed, true)) _exit(1);
            for (int i = 0; i < 7; ++i) if (press(&doomed, 0) != PURE_OK) _exit(2);
            crash = 1;
            fail_stage = stage;
            pure_app_save(&doomed);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
        if (stage == PURE_BEFORE_DIR_SYNC) expected += 7;
        CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && consistent(&app) == expected);
        pure_app_stop(&app);
    }
    remove_store(path);
}

static void deferred(void) {
    static const char *const list_words[] = {"a", "\xea\xb0\x80", "", "\n", "\xf0\x9f\x98\x80"};
    static const char *const text_words[] = {"a", "\xea\xb0\x80", "\n", "\xf0\x9f\x98\x80", "xy\nz", ""};
    deferred_equivalence(list_spec, list_words, LEN(list_words), 0x2545f491u);
    deferred_equivalence(text_spec, text_words, LEN(text_words), 0x1b873593u);
    deferred_bursts();
}

/* Text inserted at a cursor goes before it; at a mark (a cursor that stays),
 * after it. Everywhere else, and when text is removed, both move alike. */
static void marks(void) {
    enum { MARK = 2 | PURE_CURSOR_STAYS << 8 };
    static const T textual[] = {{"note", 1, 0}, {"at", 2, 0}, {"mark", MARK, 0}};
    static const char *const constants[] = {"ab"};
    static const I inputs[] = {{"typed", NULL, TEXT_INPUT, NULL, 0}, KEY("keep", "KeyK"), KEY("back", "Backspace")};
    static const O code[] = {
        {CUL, 1, 0}, {TI, 0, 0}, {TINS, 0, 0},                                  /* 0 typed: at the cursor */
        {CUL, 1, 0}, {CS, 2, 0},                                                /* 3 keep: mark = at */
        {CUL, 1, 0}, {C, 0, -1}, {CM, 0, 0}, {CUL, 1, 0}, {TREM, 0, 0},          /* 5 back */
    };
    static const H handlers[] = {{1, 0, 3}, {3, 3, 2}, {5, 5, 5}};
    Spec spec = {NULL, 0, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code),
                 NULL, 0, textual, 3, constants, 1, NULL, 0, NULL, 0, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(module_a.state_flags[2] == PURE_CURSOR_STAYS && !module_a.state_flags[1]);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"x", 1}) == PURE_OK);
    CHECK(!strcmp(state_text(&app, 0), "xab") && app.values[1].num == 1 && app.values[2].num == 0); /* the mark stayed */
    CHECK(press(&app, 1) == PURE_OK && app.values[2].num == 1);
    CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"yz", 2}) == PURE_OK);
    CHECK(!strcmp(state_text(&app, 0), "xyzab") && app.values[1].num == 3 && app.values[2].num == 1);
    CHECK(press(&app, 2) == PURE_OK && app.values[1].num == 2 && app.values[2].num == 1);
    CHECK(press(&app, 2) == PURE_OK && app.values[1].num == 1 && app.values[2].num == 1); /* gathered */
    pure_app_stop(&app);
    /* A flag only on a cursor, and only this one. */
    static const T wrong_flag[] = {{"note", 1, 0}, {"at", 2 | 2 << 8, 0}, {"mark", MARK, 0}};
    static const T flagged_text[] = {{"note", 1 | PURE_CURSOR_STAYS << 8, 0}, {"at", 2, 0}, {"mark", 2, 0}};
    Spec bad = spec;
    bad.t = wrong_flag;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "state reference"));
    bad.t = flagged_text;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "state reference"));
}

/* Folds: a block run once per item of a list, as a column of it, gives a
 * count, a sum, a maximum or a minimum; an empty maximum has no value. */
enum { FOLD = PURE_OP_FOLD };
#define FOLDING(kind, list, length) ((uint32_t)(kind) | (uint32_t)(list) << 8 | (uint32_t)(length) << 16)
static const RF fold_fields[] = {{"title", 1, 0}, {"done", 2, 0}, {"points", 0, 0}};
static const R fold_records[] = {{"task", fold_fields, 3}};
static const T fold_states[] = {{"tasks", 3, 0}, {"at", 4, 0}};
static const char *const fold_constants[] = {""};
static const I fold_inputs[] = {{"typed", NULL, TEXT_INPUT, NULL, 0}, KEY("toggle", "KeyT")};
enum { F_TITLE = 0, F_DONE = 1u << 16, F_POINTS = 2u << 16 };
static const O fold_code[] = {
    {TI, 0, 0}, {C, 1, 0}, {TI, 0, 0}, {CHR, 0, 0}, {LA, 0, 0}, {XE, 0, 0}, {XS, 1, 0},     /* 0 typed */
    {XL, 1, 0}, {XL, 1, 0}, {IG, F_DONE, 0}, {NOT, 0, 0}, {IS, F_DONE, 0},                 /* 7 toggle */
    {FOLD, FOLDING(PURE_FOLD_COUNT, 0, 3), 0}, {ROW, 0, 0}, {IG, F_DONE, 0}, {NOT, 0, 0},   /* 12 open */
    {FOLD, FOLDING(PURE_FOLD_SUM, 0, 3), 0}, {ROW, 0, 0}, {IG, F_POINTS, 0}, {C, 1, 1},     /* 16 points */
    {FOLD, FOLDING(PURE_FOLD_MAX, 0, 4), 0}, {ROW, 0, 0}, {IG, F_TITLE, 0}, {CHR, 0, 0},    /* 20 longest */
    {C, 1, 1},
    {FOLD, FOLDING(PURE_FOLD_SUM, 0, 4), 0}, {ROW, 0, 0}, {IG, F_POINTS, 0}, {ROW, 0, 0},   /* 25 done_points */
    {IG, F_DONE, 0},
    {FOLD, FOLDING(PURE_FOLD_MIN, 0, 5), 0}, {ROW, 0, 0}, {IG, F_POINTS, 0}, {ROW, 0, 0},   /* 30 fewest_open */
    {IG, F_DONE, 0}, {NOT, 0, 0},
    {C, 0, 10}, {FOLD, FOLDING(PURE_FOLD_COUNT, 0, 1), 0}, {C, 1, 1}, {ADD, 0, 0},         /* 36 count_plus */
    {FOLD, FOLDING(PURE_FOLD_FIRST, 0, 3), 0}, {ROW, 0, 0}, {IG, F_DONE, 0}, {NOT, 0, 0},   /* 40 first_open */
    {XN, 0, 0},
};
static const H fold_handlers[] = {{1, 0, 7}, {3, 7, 5}};
static const V fold_views[] = {{"open", 12, 4}, {"points", 16, 4}, {"longest", 20, 5}, {"done_points", 25, 5},
                               {"fewest_open", 30, 6}, {"count_plus", 36, 4}, {"first_open", 40, 5}};
static Spec fold_spec(const O *code, size_t count, const V *views, size_t nviews, const H *handlers, size_t nhandlers) {
    return (Spec){NULL, 0, fold_inputs, LEN(fold_inputs), views, nviews, handlers, nhandlers, code, count, NULL, 0,
                  fold_states, 2, fold_constants, 1, NULL, 0, fold_records, 1, NULL, 0};
}

static void folds(void) {
    CHECK(load(fold_spec(fold_code, LEN(fold_code), fold_views, LEN(fold_views), fold_handlers, 2), &module_a) == PURE_OK);
    PureApp app;
    double value;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(number_view(&app, 0) == 0 && number_view(&app, 1) == 0 && !pure_app_view(&app, 2, &value));
    CHECK(number_view(&app, 3) == 0 && !pure_app_view(&app, 4, &value) && number_view(&app, 5) == 10);
    CHECK(!pure_app_view(&app, 6, &value));                           /* no first open task yet */
    const char *const words[] = {"a", "bbb", "\xea\xb0\x80\xea\xb0\x80"}; /* one, three and two characters */
    for (size_t i = 0; i < 3; ++i)
        CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)words[i], strlen(words[i])}) == PURE_OK);
    CHECK(number_view(&app, 0) == 3 && number_view(&app, 1) == 6 && number_view(&app, 2) == 3);
    CHECK(number_view(&app, 3) == 0 && number_view(&app, 4) == 1 && number_view(&app, 5) == 13);
    CHECK(press(&app, 1) == PURE_OK);   /* the last task is done */
    CHECK(number_view(&app, 0) == 2 && number_view(&app, 3) == 2 && number_view(&app, 4) == 1);
    CHECK(number_view(&app, 6) == 0);                                 /* the first open one: an index */
    CHECK(place(&app, 1, 0) == PURE_OK && press(&app, 1) == PURE_OK);
    CHECK(number_view(&app, 6) == 1);
    CHECK(place(&app, 1, 1) == PURE_OK && press(&app, 1) == PURE_OK);
    CHECK(!pure_app_view(&app, 6, &value));
    CHECK(number_view(&app, 0) == 0 && number_view(&app, 3) == 6 && !pure_app_view(&app, 4, &value)); /* none open */
    pure_app_stop(&app);

    /* What a fold may not be. */
    static const O nested[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, 0, 2), 0}, {FOLD, FOLDING(PURE_FOLD_COUNT, 0, 1), 0}, {C, 1, 1}};
    static const O into[] = {{C, 1, 1}, {JZ, 3, 0}, {FOLD, FOLDING(PURE_FOLD_COUNT, 0, 1), 0}, {C, 1, 1}};
    static const O effect[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, 0, 3), 0}, {ROW, 0, 0}, {XS, 1, 0}, {C, 1, 1},
                               {C, 0, 0}, {GT, 0, 0}, {PURE_OP_REQUIRE, 0, 0}};
    static const O short_sum[] = {{FOLD, FOLDING(PURE_FOLD_SUM, 0, 1), 0}, {C, 1, 1}};
    static const O outside[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, 0, 5), 0}, {C, 1, 1}};
    static const O not_list[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, 1, 1), 0}, {C, 1, 1}};
    /* Whether an item counts is a bool, not a number; a sum's value is a number. */
    static const O count_number[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, 0, 1), 0}, {C, 0, 1}};
    static const O sum_numbers[] = {{FOLD, FOLDING(PURE_FOLD_SUM, 0, 2), 0}, {C, 0, 1}, {C, 0, 1}};
    static const O sum_bools[] = {{FOLD, FOLDING(PURE_FOLD_SUM, 0, 2), 0}, {C, 1, 1}, {C, 1, 1}};
    static const O first_number[] = {{FOLD, FOLDING(PURE_FOLD_FIRST, 0, 1), 0}, {C, 0, 0}, {XN, 0, 0}};
    static const struct { const O *code; size_t count, length; bool handler; const char *reason; } refused[] = {
        {nested, LEN(nested), 3, false, "fold inside a fold"},
        {into, LEN(into), 4, false, "branch into a fold"},
        {effect, LEN(effect), 7, true, "fold with an effect"},
        {short_sum, LEN(short_sum), 2, false, "fold block must leave a number and a bool"},
        {outside, LEN(outside), 2, false, "fold block outside its block"},
        {not_list, LEN(not_list), 2, false, "no such state"},
        {count_number, LEN(count_number), 2, false, "fold block must leave one bool"},
        {sum_numbers, LEN(sum_numbers), 3, false, "fold block must leave a number and a bool"},
        {sum_bools, LEN(sum_bools), 3, false, "fold block must leave a number and a bool"},
        {first_number, LEN(first_number), 3, false, "fold block must leave one bool"},
    };
    for (size_t i = 0; i < LEN(refused); ++i) {
        V view = {"v", 0, (uint32_t)refused[i].length};
        H handler = {3, 0, (uint32_t)refused[i].length};
        Spec spec = refused[i].handler ? fold_spec(refused[i].code, refused[i].count, NULL, 0, &handler, 1)
                                       : fold_spec(refused[i].code, refused[i].count, &view, 1, NULL, 0);
        if (load(spec, &module_b) != PURE_INVALID || !strstr(error, refused[i].reason)) {
            fprintf(stderr, "fold case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    }
}

/* A filtered table: one row per item its filter keeps; its columns read the
 * item (ROW is the item, not the row), and hosts turn rows into items and
 * back. The rows follow every change. */
static const O filter_code[] = {
    {TI, 0, 0}, {C, 1, 0}, {TI, 0, 0}, {CHR, 0, 0}, {LA, 0, 0}, {XE, 0, 0}, {XS, 1, 0},     /* 0 typed */
    {XL, 1, 0}, {XL, 1, 0}, {IG, F_DONE, 0}, {NOT, 0, 0}, {IS, F_DONE, 0},                 /* 7 toggle */
    {ROW, 0, 0}, {IG, F_DONE, 0}, {NOT, 0, 0},                                            /* 12 filter: open */
    {ROW, 0, 0}, {IG, F_TITLE, 0},                                                        /* 15 title */
    {ROW, 0, 0}, {XN, 0, 0},                                                              /* 17 pos */
};
enum { FILTERED = 2 | 1 << 8 }; /* a table over state 0, filtered */
static const W filter_views[] = {{"open", FILTERED, 0, 12, 3}, {"title", 1, 1, 15, 2}, {"pos", 0, 1, 17, 2}};

static Spec filter_spec(const O *code, size_t count, const W *views, size_t nviews) {
    return (Spec){NULL, 0, fold_inputs, LEN(fold_inputs), NULL, 0, fold_handlers, 2, code, count, NULL, 0,
                  fold_states, 2, fold_constants, 1, NULL, 0, fold_records, 1, views, nviews};
}

static const char *cell_title(PureApp *app, uint32_t column, size_t row) {
    static Text text;
    text = (Text){{0}, 0};
    CHECK(pure_app_cell_text(app, column, row, text_span, &text) == PURE_OK && text.size < sizeof(text.text));
    text.text[text.size] = 0;
    return text.text;
}

static void filters(void) {
    CHECK(load(filter_spec(filter_code, LEN(filter_code), filter_views, 3), &module_a) == PURE_OK);
    PureApp app;
    double value;
    size_t at;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && pure_app_rows(&app, 0) == 0);
    for (const char *word = "abc"; *word; ++word)
        CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)word, 1}) == PURE_OK);
    CHECK(pure_app_rows(&app, 0) == 3 && !strcmp(cell_title(&app, 1, 2), "c") && pure_app_cell(&app, 2, 2, &value) && value == 2);
    CHECK(press(&app, 1) == PURE_OK);   /* c is done: it leaves */
    CHECK(pure_app_rows(&app, 0) == 2 && !pure_app_cell(&app, 2, 2, &value) && !pure_app_item_row(&app, 0, 2, &at));
    CHECK(place(&app, 1, 0) == PURE_OK && press(&app, 1) == PURE_OK); /* a too */
    CHECK(pure_app_rows(&app, 0) == 1 && !strcmp(cell_title(&app, 1, 0), "b"));
    CHECK(pure_app_cell(&app, 2, 0, &value) && value == 1);      /* the item's position, not the row's */
    CHECK(pure_app_row_item(&app, 0, 0, &at) && at == 1 && !pure_app_row_item(&app, 0, 1, &at));
    CHECK(pure_app_item_row(&app, 0, 1, &at) && at == 0 && !pure_app_item_row(&app, 0, 0, &at));
    CHECK(press(&app, 1) == PURE_OK);   /* a comes back, before b */
    CHECK(pure_app_rows(&app, 0) == 2 && !strcmp(cell_title(&app, 1, 0), "a") && pure_app_item_row(&app, 0, 1, &at) && at == 1);
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK && pure_app_rows(&app, 0) == 2);
    pure_app_stop(&app);

    /* What a filter may not be. */
    static const O effect[] = {{ROW, 0, 0}, {XS, 1, 0}, {C, 1, 1}};
    static const O text_filter[] = {{ROW, 0, 0}, {IG, F_TITLE, 0}};
    static const O number_filter[] = {{ROW, 0, 0}, {IG, F_POINTS, 0}};
    static const O folded[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, 0, 1), 0}, {C, 1, 1}};
    static const W filtered_by[] = {{"open", W_OF | 1 << 16, 0, 0, 0}}, open3[] = {{"open", FILTERED, 0, 0, 3}},
                   open2[] = {{"open", FILTERED, 0, 0, 2}};
    static const W not_a_list[] = {{"open", 2 | 2 << 8, 0, 0, 3}};
    static const W flagged_column[] = {{"open", FILTERED, 0, 0, 3}, {"c", 0 | 1 << 8, 1, 0, 3}};
    static const struct { const O *code; size_t count; const W *views; size_t nviews; const char *reason; } refused[] = {
        {effect, LEN(effect), open3, 1, "filter with an effect"},
        {text_filter, LEN(text_filter), open2, 1, "filter must leave one bool"},
        {number_filter, LEN(number_filter), open2, 1, "filter must leave one bool"},
        {folded, LEN(folded), open2, 1, "fold inside a filter"},
        {effect, LEN(effect), filtered_by, 1, "list view's list"}, /* a computed list view needs its block */
        {effect, LEN(effect), not_a_list, 1, "list view's list"},  /* state 1 is an index */
        {effect, LEN(effect), flagged_column, 2, "view type"},     /* only a table has a list byte */
    };
    for (size_t i = 0; i < LEN(refused); ++i)
        if (load(filter_spec(refused[i].code, refused[i].count, refused[i].views, refused[i].nviews), &module_b) != PURE_INVALID ||
            !strstr(error, refused[i].reason)) {
            fprintf(stderr, "filter case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
}

/* ---- Folds and filters a leaf at a time --------------------------------
 * Random well-typed folds (plain views, a table's columns reading their row,
 * a handler storing them), filters and lists: a module whose folds run a
 * leaf at a time answers bit for bit as the same module run item by item,
 * faults included (their kind and instruction). */
/* tree: no PICK or SLIDE (a shaped fold's block is a tree). A fold_list of
 * -1 makes code that reads no fold's item. */
typedef struct { O code[8192]; size_t count; uint32_t seed; int fold_list, outer; bool tree; } Gen;
enum { LANE_K = 0, LANE_L = 4, LANE_M = 5 };

static void put_op(Gen *g, uint8_t op, uint32_t arg, double value) {
    CHECK(g->count < LEN(g->code));
    g->code[g->count++] = (O){op, arg, value};
}

static unsigned roll(Gen *g, unsigned n) { return next_random(&g->seed) % n; }

static void gen_num(Gen *g, int depth);

/* An index of list: the fold's item, the column's row, a key found, an end, or one moved. */
static void gen_index(Gen *g, int list, int depth) {
    unsigned choice = roll(g, depth <= 0 ? 3 : 7);
    if (choice == 0 && list == g->fold_list) put_op(g, PURE_OP_ROW, (uint32_t)list, 0);
    else if (choice == 1 && list == LANE_L && g->outer >= 0) put_op(g, PURE_OP_OUTER_ROW, LANE_L, 0);
    else if (choice >= 3 && choice <= 4 && list == LANE_L) {
        gen_num(g, depth - 1);
        put_op(g, PURE_OP_LIST_FIND, LANE_L, 0);
    } else if (choice == 5) {
        gen_index(g, list, depth - 1);
        gen_num(g, depth - 1);
        put_op(g, PURE_OP_INDEX_MOVE, (uint32_t)list, 0);
    } else
        put_op(g, roll(g, 2) ? PURE_OP_INDEX_FIRST : PURE_OP_INDEX_LAST, (uint32_t)list, 0);
}

static void gen_bool(Gen *g, int depth);

/* An item's field: a number (L's key, a or b, M's x or y) or a bool (L's c, M's z). */
static void gen_field(Gen *g, int depth, bool flag) {
    int list = g->fold_list >= 0 && (depth <= 0 || roll(g, 3)) ? g->fold_list : roll(g, 2) ? LANE_L : LANE_M;
    gen_index(g, list, depth - 1);
    uint32_t field = flag ? (list == LANE_L ? 3 : 2) : roll(g, list == LANE_L ? 3 : 2);
    put_op(g, PURE_OP_ITEM_GET, (uint32_t)list | field << 16, 0);
}

static void gen_num(Gen *g, int depth) {
    static const double pool[] = {0, -0.0, 1, -1, 2, 0.5, 3, 7, 100, -3.5, 1e308, -1e308, 4, 10};
    static const uint8_t binary[] = {PURE_OP_ADD, PURE_OP_SUB, PURE_OP_MUL, PURE_OP_DIV, PURE_OP_MIN, PURE_OP_MAX, PURE_OP_MOD};
    static const uint8_t unary[] = {PURE_OP_NEG, PURE_OP_FLOOR};
    unsigned choice = roll(g, depth <= 0 ? 4 : 11);
    if (g->tree && (choice == 8 || choice == 9)) choice = 10;
    switch (choice) {
    case 0: put_op(g, C, 0, pool[roll(g, LEN(pool))]); return;
    case 1: put_op(g, L, LANE_K, 0); return;
    case 2: case 3: gen_field(g, depth, false); return;
    case 4: put_op(g, PURE_OP_LIST_COUNT, roll(g, 2) ? LANE_L : LANE_M, 0); return;
    case 5: {
        int list = roll(g, 2) ? LANE_L : LANE_M;
        gen_index(g, list, depth - 1);
        put_op(g, PURE_OP_INDEX_NUM, (uint32_t)list, 0);
        return;
    }
    case 6: gen_num(g, depth - 1); put_op(g, unary[roll(g, LEN(unary))], 0, 0); return;
    case 7: gen_num(g, depth - 1); gen_num(g, depth - 1); gen_num(g, depth - 1); put_op(g, CL, 0, 0); return;
    case 8: gen_num(g, depth - 1); put_op(g, PURE_OP_PICK, 0, 0); put_op(g, binary[roll(g, LEN(binary))], 0, 0); return;
    case 9: /* a value of either type dropped under a number */
        if (roll(g, 2)) gen_bool(g, depth - 1);
        else gen_num(g, depth - 1);
        gen_num(g, depth - 1);
        put_op(g, PURE_OP_SLIDE, 1, 0);
        return;
    default: gen_num(g, depth - 1); gen_num(g, depth - 1); put_op(g, binary[roll(g, LEN(binary))], 0, 0); return;
    }
}

/* A bool: a constant, an item's flag, a key looked up, numbers or bools
 * compared, or bools combined. */
static void gen_bool(Gen *g, int depth) {
    static const uint8_t compare[] = {PURE_OP_LT, PURE_OP_LE, PURE_OP_GT, PURE_OP_GE, PURE_OP_EQ, PURE_OP_NE};
    static const uint8_t logic[] = {PURE_OP_AND, PURE_OP_OR, PURE_OP_EQ, PURE_OP_NE};
    unsigned choice = roll(g, depth <= 0 ? 2 : 10);
    if (g->tree && (choice == 8 || choice == 9)) choice = 7;
    switch (choice) {
    case 0: put_op(g, C, 1, roll(g, 2)); return;
    case 1: gen_field(g, depth, true); return;
    case 2: gen_num(g, depth - 1); put_op(g, PURE_OP_LIST_HAS, LANE_L, 0); return;
    case 3: case 4: gen_num(g, depth - 1); gen_num(g, depth - 1); put_op(g, compare[roll(g, LEN(compare))], 0, 0); return;
    case 5: gen_bool(g, depth - 1); put_op(g, PURE_OP_NOT, 0, 0); return;
    case 8: gen_bool(g, depth - 1); put_op(g, PURE_OP_PICK, 0, 0); put_op(g, logic[roll(g, LEN(logic))], 0, 0); return;
    case 9: /* a value of either type dropped under a bool */
        if (roll(g, 2)) gen_bool(g, depth - 1);
        else gen_num(g, depth - 1);
        gen_bool(g, depth - 1);
        put_op(g, PURE_OP_SLIDE, 1, 0);
        return;
    default: gen_bool(g, depth - 1); gen_bool(g, depth - 1); put_op(g, logic[roll(g, LEN(logic))], 0, 0); return;
    }
}

/* What reads only the fold's list, its item and constants (a shaped fold's
 * own parts): a number, or a bool (flag). */
static void gen_own(Gen *g, int depth, bool flag) {
    static const double pool[] = {0, -0.0, 1, -1, 2, 0.5, 3, 5, 1e308};
    static const uint8_t binary[] = {PURE_OP_ADD, PURE_OP_SUB, PURE_OP_MUL, PURE_OP_DIV, PURE_OP_MIN, PURE_OP_MOD};
    static const uint8_t compare[] = {PURE_OP_LT, PURE_OP_GT, PURE_OP_EQ, PURE_OP_NE};
    static const uint8_t logic[] = {PURE_OP_AND, PURE_OP_OR, PURE_OP_EQ, PURE_OP_NE};
    int list = g->fold_list;
    switch (roll(g, depth <= 0 ? 3 : 7)) {
    case 0:
        if (flag) put_op(g, C, 1, roll(g, 2));
        else put_op(g, C, 0, pool[roll(g, LEN(pool))]);
        return;
    case 1: case 2:
        if (roll(g, 4)) put_op(g, PURE_OP_ROW, (uint32_t)list, 0);
        else put_op(g, roll(g, 2) ? PURE_OP_INDEX_FIRST : PURE_OP_INDEX_LAST, (uint32_t)list, 0);
        put_op(g, PURE_OP_ITEM_GET, (uint32_t)list | (flag ? (list == LANE_L ? 3u : 2u) : (uint32_t)roll(g, list == LANE_L ? 3 : 2)) << 16, 0);
        return;
    case 3:
        if (flag) { gen_own(g, depth - 1, false); gen_own(g, depth - 1, false); put_op(g, compare[roll(g, LEN(compare))], 0, 0); }
        else put_op(g, PURE_OP_LIST_COUNT, (uint32_t)list, 0);
        return;
    case 4: gen_own(g, depth - 1, flag); put_op(g, flag ? PURE_OP_NOT : NEG, 0, 0); return;
    default:
        gen_own(g, depth - 1, flag);
        gen_own(g, depth - 1, flag);
        put_op(g, flag ? logic[roll(g, LEN(logic))] : binary[roll(g, LEN(binary))], 0, 0);
        return;
    }
}

/* A fold in a column of L with a shape's test: the item's field against a
 * key the row gives, ANDed with the item's own tests, and an own value. */
static void gen_shaped(Gen *g, int list) {
    static const uint8_t relations[] = {PURE_OP_EQ, PURE_OP_EQ, PURE_OP_LT, PURE_OP_LE, PURE_OP_GT, PURE_OP_GE};
    unsigned how = roll(g, 5) < 2 ? PURE_FOLD_COUNT : roll(g, 6), before = roll(g, 3) ? 0 : 1 + roll(g, 2),
             after = roll(g, 3) ? 0 : 1;
    size_t at = g->count;
    put_op(g, PURE_OP_FOLD, 0, 0);
    int fold_list = g->fold_list, fold_outer = g->outer;
    g->fold_list = list, g->outer = LANE_L, g->tree = true;
    if (how != PURE_FOLD_COUNT && how != PURE_FOLD_FIRST) gen_own(g, 2, false);
    for (unsigned k = 0; k < before; ++k) {
        gen_own(g, 2, true);
        if (k) put_op(g, PURE_OP_AND, 0, 0);
    }
    bool field_first = roll(g, 2);
    for (unsigned side = 0; side < 2; ++side) {
        if (side == !field_first) { /* the item's field */
            put_op(g, PURE_OP_ROW, (uint32_t)list, 0);
            put_op(g, PURE_OP_ITEM_GET, (uint32_t)list | (uint32_t)roll(g, list == LANE_L ? 3 : 2) << 16, 0);
        } else { /* the key: the column's row's field, mostly */
            g->fold_list = -1;
            if (roll(g, 5)) {
                put_op(g, PURE_OP_OUTER_ROW, LANE_L, 0);
                put_op(g, PURE_OP_ITEM_GET, LANE_L | (uint32_t)roll(g, 3) << 16, 0);
            } else
                gen_num(g, 2);
            g->fold_list = list;
        }
    }
    put_op(g, relations[roll(g, LEN(relations))], 0, 0);
    if (before) put_op(g, PURE_OP_AND, 0, 0);
    for (unsigned k = 0; k < after; ++k) {
        gen_own(g, 2, true);
        put_op(g, PURE_OP_AND, 0, 0);
    }
    g->fold_list = fold_list, g->outer = fold_outer, g->tree = false;
    g->code[at].arg = FOLDING(how, list, g->count - at - 1);
    if (how == PURE_FOLD_FIRST) put_op(g, PURE_OP_INDEX_NUM, (uint32_t)list, 0);
}

/* A fold over list leaving a number (first's index as one), in a column of L (outer) or not. */
static void gen_fold(Gen *g, int list, int outer) {
    unsigned how = roll(g, 6); /* count, sum, max, min, first, distinct */
    size_t at = g->count;
    put_op(g, PURE_OP_FOLD, 0, 0);
    int fold_list = g->fold_list, fold_outer = g->outer;
    g->fold_list = list, g->outer = outer;
    if (how != PURE_FOLD_COUNT && how != PURE_FOLD_FIRST) gen_num(g, 3);
    gen_bool(g, 3);
    g->fold_list = fold_list, g->outer = fold_outer;
    g->code[at].arg = FOLDING(how, list, g->count - at - 1);
    if (how == PURE_FOLD_FIRST) put_op(g, PURE_OP_INDEX_NUM, (uint32_t)list, 0);
}

static bool same_number(bool a_ok, double a, bool b_ok, double b) {
    return a_ok == b_ok && (!a_ok || !memcmp(&a, &b, sizeof(a)));
}

static void lane_folds(void) {
    static const S numbers[] = {{"k", 3}, {"h0", 0}, {"h1", 0}, {"h2", 0}};
    static const T lists[] = {{"l", 3 | 1 << 8, 0}, {"m", 3, 1}};
    static const RF l_fields[] = {{"key", 0, 0}, {"a", 0, 0}, {"b", 0, 0}, {"c", 2, 0}},
                    m_fields[] = {{"x", 0, 0}, {"y", 0, 0}, {"z", 2, 1}};
    static const R records[] = {{"lrec", l_fields, 4}, {"mrec", m_fields, 3}};
    static const I inputs[] = {KEY("go", "KeyG")};
    static const double values[] = {0, -0.0, 1, -1, 2, 3, 0.5, -2.5, 5, 10, 1e308, -7};
    enum { VIEWS = 6, COLUMNS = 3, HANDLED = 3 };
    static Gen g;
    uint32_t seed = 0x1a2b3c4du;
    unsigned planned = 0, folds = 0, faults = 0, cells = 0, shaped[3] = {0}, passes = 0;
    for (unsigned round = 0; round < 300; ++round) {
        g = (Gen){.seed = next_random(&seed), .fold_list = -1, .outer = -1};
        V views[VIEWS];
        char names[VIEWS + 1 + COLUMNS][4];
        W tables[1 + COLUMNS];
        for (unsigned v = 0; v < VIEWS; ++v) {
            snprintf(names[v], sizeof(names[v]), "v%u", v);
            views[v] = (V){names[v], (uint32_t)g.count, 0};
            gen_fold(&g, roll(&g, 3) ? LANE_L : LANE_M, -1);
            views[v].length = (uint32_t)(g.count - views[v].start);
        }
        tables[0] = (W){"t", 2 | (LANE_L + 1) << 8, 0, (uint32_t)g.count, 0};
        g.fold_list = LANE_L;
        gen_bool(&g, 3);
        g.fold_list = -1;
        tables[0].length = (uint32_t)(g.count - tables[0].start);
        for (unsigned c = 0; c < COLUMNS; ++c) {
            snprintf(names[VIEWS + 1 + c], sizeof(names[0]), "c%u", c);
            tables[1 + c] = (W){names[VIEWS + 1 + c], 0, VIEWS + 1, (uint32_t)g.count, 0};
            if (roll(&g, 3)) gen_shaped(&g, roll(&g, 3) ? LANE_L : LANE_M);
            else gen_fold(&g, roll(&g, 3) ? LANE_L : LANE_M, LANE_L);
            tables[1 + c].length = (uint32_t)(g.count - tables[1 + c].start);
        }
        H handler = {1, (uint32_t)g.count, 0};
        for (unsigned h = 0; h < HANDLED; ++h) {
            gen_fold(&g, roll(&g, 2) ? LANE_L : LANE_M, -1);
            put_op(&g, ST, 1 + h, 0);
        }
        handler.length = (uint32_t)(g.count - handler.start);
        Spec spec = {numbers, LEN(numbers), inputs, LEN(inputs), views, VIEWS, &handler, 1, g.code, g.count, NULL, 0,
                     lists, LEN(lists), NULL, 0, NULL, 0, records, LEN(records), tables, LEN(tables)};
        if (load(spec, &module_a) != PURE_OK || load(spec, &module_b) != PURE_OK) {
            fprintf(stderr, "lane round %u: %s\n", round, error);
            abort();
        }
        for (uint32_t i = 0; i < module_b.code_count; ++i) {
            folds += module_a.code[i].op == PURE_OP_FOLD;
            planned += module_a.code[i].plan;
            shaped[module_a.code[i].shape ? module_a.shape[module_a.code[i].shape - 1].form : 0] +=
                module_a.code[i].op == PURE_OP_FOLD;
            module_b.code[i].plan = module_b.code[i].shape = 0;
        }
        planned += module_a.view_plan[VIEWS];
        memset(module_b.view_plan, 0, module_b.views * sizeof(*module_b.view_plan));
        pure_jit_free(module_b.jit); /* its code changed: compiled again (021) */
        module_b.jit = code_again(&module_b);
        PureApp a, b;
        CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
        pure_app_work(&a, UINT64_MAX); /* counted, never past it */
        pure_app_work(&b, UINT64_MAX);
        size_t l_items = roll(&g, 4) ? roll(&g, 200) : 0, m_items = roll(&g, 4) ? roll(&g, 100) : 0;
        for (size_t i = 0; i < l_items + m_items; ++i) {
            bool in_l = i < l_items;
            double flag = roll(&g, 2);
            PureCell cells_[4] = {{.num = in_l ? 2.0 * (double)i : values[roll(&g, LEN(values))]},
                                  {.num = values[roll(&g, LEN(values))]},
                                  {.num = in_l ? values[roll(&g, LEN(values))] : flag}, {.num = flag}};
            PureList *list_a = a.lists[in_l ? LANE_L : LANE_M], *list_b = b.lists[in_l ? LANE_L : LANE_M];
            CHECK(pure_list_insert(list_a, pure_list_count(list_a), cells_, NULL) == PURE_OK &&
                  pure_list_insert(list_b, pure_list_count(list_b), cells_, NULL) == PURE_OK);
        }
        for (unsigned v = 0; v < VIEWS; ++v) {
            double x = 0, y = 0;
            bool ok_a = pure_app_view(&a, v, &x), ok_b = pure_app_view(&b, v, &y);
            faults += !ok_a;
            CHECK(a.work == b.work); /* counted as written, however it ran */
            if (!same_number(ok_a, x, ok_b, y)) {
                fprintf(stderr, "lane round %u view %u: %d %g / %d %g\n", round, v, ok_a, x, ok_b, y);
                abort();
            }
        }
        size_t rows = pure_app_rows(&a, VIEWS);
        CHECK(rows == pure_app_rows(&b, VIEWS) && a.work == b.work);
        for (size_t row = 0; row < rows; ++row) {
            size_t item_a, item_b;
            CHECK(pure_app_row_item(&a, VIEWS, row, &item_a) && pure_app_row_item(&b, VIEWS, row, &item_b) && item_a == item_b);
            for (unsigned c = 0; c < COLUMNS; ++c) {
                double x = 0, y = 0;
                bool ok_a = pure_app_cell(&a, VIEWS + 1 + c, row, &x), ok_b = pure_app_cell(&b, VIEWS + 1 + c, row, &y);
                ++cells;
                CHECK(a.work == b.work);
                if (!same_number(ok_a, x, ok_b, y)) {
                    fprintf(stderr, "lane round %u column %u row %zu: %d %g / %d %g\n", round, c, row, ok_a, x, ok_b, y);
                    abort();
                }
            }
        }
        passes += pure_app_passes(&a);
        PureResult went_a = press(&a, 0), went_b = press(&b, 0);
        if (went_a != went_b || a.fault != b.fault || a.fault_pc != b.fault_pc || a.work != b.work ||
            memcmp(a.values, b.values, 4 * sizeof(double))) {
            fprintf(stderr, "lane round %u handler: %d %d %u / %d %d %u\n", round, went_a, a.fault, a.fault_pc, went_b, b.fault,
                    b.fault_pc);
            abort();
        }
        faults += went_a != PURE_OK;
        pure_app_stop(&a);
        pure_app_stop(&b);
        pure_module_release(&module_a);
        pure_module_release(&module_b);
    }
    CHECK(planned > folds / 2 && faults > 100 && cells > 1000 && shaped[PURE_SHAPE_GROUP] > 80 &&
          shaped[PURE_SHAPE_RANK] > 100 && passes > 60);
    printf("{\"lane_folds\":%u,\"planned\":%u,\"groups\":%u,\"ranks\":%u,\"passes\":%u,\"faults_alike\":%u,"
           "\"cells\":%u}\n", folds, planned, shaped[PURE_SHAPE_GROUP], shaped[PURE_SHAPE_RANK], passes, faults, cells);
}

/* ---- Walks and a message's rows ----------------------------------------
 * A shop: stock is keyed by item; an order's rows (a message's rows field,
 * filling the list order.lines) each take their quantity from the item's
 * stock and are logged, all or nothing (an item not stocked, or not enough of
 * it, fails the order); clean walks the stock, removing an item with none
 * left, removing the first item for one with one left, and adding one to
 * the others. Random events against a model: the walk visits every item
 * still there when it comes, once, in order, and the rows are gone after
 * every event. */
enum { EACH = PURE_OP_EACH, W_N = 0, W_SUM = 1, W_STOCK = 2, W_LINES = 3, W_LOG = 4 };
#define WALKING(list, length) ((uint32_t)(list) << 8 | (uint32_t)(length) << 16)
#define ITEM(list, field) ((uint32_t)(list) | (uint32_t)(field) << 16)
static const S walk_numbers[] = {{"n", 0}, {"sum", 0}};
static const T walk_lists[] = {{"stock", 3 | 1 << 8, 0}, {"order.lines", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}, {"log", 3, 2}};
static const RF stock_fields[] = {{"item", 0, 0}, {"left", 0, 0}}, line_fields[] = {{"item", 0, 0}, {"qty", 0, 0}},
                entry_fields[] = {{"item", 0, 0}, {"qty", 0, 0}};
static const R walk_records[] = {{"Stock", stock_fields, 2}, {"Line", line_fields, 2}, {"Entry", entry_fields, 2}};
static const F order_fields[] = {{"lines", PURE_FIELD_ROWS | W_LINES << 8}}, restock_fields[] = {{"item", 1}, {"left", 1}};
static const I walk_inputs[] = {{"order", NULL, PURE_KIND_MESSAGE, order_fields, 1}, KEY("clean", "KeyC"),
                                {"restock", NULL, PURE_KIND_MESSAGE, restock_fields, 2}};
static const O walk_code[] = {
    /* 0 order: for l in order.lines { stock[l.item].left -= l.qty (not below 0); log.append(l) } */
    {EACH, WALKING(W_LINES, 20), 0},
    {ROW, W_LINES, 0}, {IG, ITEM(W_LINES, 0), 0}, {PURE_OP_LIST_FIND, W_STOCK, 0},
    {ROW, W_LINES, 0}, {IG, ITEM(W_LINES, 0), 0}, {PURE_OP_LIST_FIND, W_STOCK, 0}, {IG, ITEM(W_STOCK, 1), 0},
    {ROW, W_LINES, 0}, {IG, ITEM(W_LINES, 1), 0}, {PURE_OP_SUB, 0, 0},
    {PICK, 0, 0}, {C, 0, 0}, {PURE_OP_GE, 0, 0}, {REQ, 0, 0},
    {IS, ITEM(W_STOCK, 1), 0},
    {ROW, W_LINES, 0}, {IG, ITEM(W_LINES, 0), 0}, {ROW, W_LINES, 0}, {IG, ITEM(W_LINES, 1), 0}, {LA, W_LOG, 0},
    /* 21: n += 1; sum += sum(l.qty for l in order.lines) */
    {L, W_N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, W_N, 0},
    {L, W_SUM, 0}, {FOLD, FOLDING(PURE_FOLD_SUM, W_LINES, 3), 0}, {ROW, W_LINES, 0}, {IG, ITEM(W_LINES, 1), 0},
    {C, 1, 1}, {ADD, 0, 0}, {ST, W_SUM, 0},
    /* 32 clean: for s in stock { if s.left == 0 { stock.remove(s) } else if s.left == 1 { stock.remove(stock.first) }
     *                             else { s.left = s.left + 1 } } */
    {EACH, WALKING(W_STOCK, 22), 0},
    {ROW, W_STOCK, 0}, {IG, ITEM(W_STOCK, 1), 0}, {C, 0, 0}, {EQ, 0, 0}, {JZ, 41, 0},
    {ROW, W_STOCK, 0}, {LR, W_STOCK, 0}, {JMP, 55, 0},
    {ROW, W_STOCK, 0}, {IG, ITEM(W_STOCK, 1), 0}, {C, 0, 1}, {EQ, 0, 0}, {JZ, 49, 0},
    {XF, W_STOCK, 0}, {LR, W_STOCK, 0}, {JMP, 55, 0},
    {ROW, W_STOCK, 0}, {ROW, W_STOCK, 0}, {IG, ITEM(W_STOCK, 1), 0}, {C, 0, 1}, {ADD, 0, 0}, {IS, ITEM(W_STOCK, 1), 0},
    /* 55 restock: stock.add(Stock { item, left }) */
    {FIELD, 0, 0}, {FIELD, 1, 0}, {LA, W_STOCK, 0},
};
static const H walk_handlers[] = {{1, 0, 32}, {3, 32, 23}, {5, 55, 3}};

static Spec walk_spec(const O *code, size_t count, const I *inputs, size_t ninputs, const H *handlers, size_t nhandlers,
                      const T *lists, const V *views, size_t nviews) {
    return (Spec){walk_numbers, LEN(walk_numbers), inputs, ninputs, views, nviews, handlers, nhandlers, code, count, NULL, 0,
                  lists, 3, NULL, 0, NULL, 0, walk_records, LEN(walk_records), NULL, 0};
}

typedef struct { double item, left; } StockItem;
typedef struct { StockItem stock[64]; size_t stocked; double log[4096][2]; size_t logged; double n, sum; } Shop;

static bool same_shop(const PureApp *app, const Shop *shop) {
    const PureList *stock = app->lists[W_STOCK], *log = app->lists[W_LOG];
    if (pure_list_count(stock) != shop->stocked || pure_list_count(log) != shop->logged ||
        pure_list_count(app->lists[W_LINES]) || app->values[W_N].num != shop->n || app->values[W_SUM].num != shop->sum)
        return false;
    for (size_t i = 0; i < shop->stocked; ++i)
        if (pure_list_get(stock, i, 0).num != shop->stock[i].item || pure_list_get(stock, i, 1).num != shop->stock[i].left)
            return false;
    for (size_t i = 0; i < shop->logged; ++i)
        if (pure_list_get(log, i, 0).num != shop->log[i][0] || pure_list_get(log, i, 1).num != shop->log[i][1]) return false;
    return true;
}

static size_t put_row(unsigned char *out, double item, double qty) {
    put_double(out, item);
    put_double(out + 8, qty);
    return 16;
}

static void walks(void) {
    CHECK(load(walk_spec(walk_code, LEN(walk_code), walk_inputs, 3, walk_handlers, 3, walk_lists, NULL, 0), &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    static Shop shop, before;
    shop = (Shop){.stocked = 0};
    uint32_t seed = 0x5a1e5eedu;
    unsigned orders = 0, failed = 0, cleaned = 0, removed = 0, earlier = 0;
    for (unsigned round = 0; round < 3000; ++round) {
        before = shop;
        unsigned roll_ = next_random(&seed) % 10;
        PureResult result;
        bool ok = true;
        if (roll_ < 3) { /* restock an item, maybe one there already */
            double item = (double)(next_random(&seed) % 12), left = (double)(next_random(&seed) % 4);
            unsigned char payload[8];
            put32(payload, (uint32_t)item);
            put32(payload + 4, (uint32_t)left);
            result = pure_app_message(&app, 2, (PureSpan){payload, 8});
            size_t at = 0;
            while (at < shop.stocked && shop.stock[at].item < item) ++at;
            if (at < shop.stocked && shop.stock[at].item == item) ok = false;
            else {
                memmove(&shop.stock[at + 1], &shop.stock[at], (shop.stocked - at) * sizeof(*shop.stock));
                shop.stock[at] = (StockItem){item, left};
                ++shop.stocked;
            }
        } else if (roll_ < 8) { /* an order of up to 6 lines */
            unsigned char payload[6 * 16];
            size_t size = 0, lines = next_random(&seed) % 7;
            double qty_total = 0;
            for (size_t k = 0; k < lines && ok; ++k) {
                double item = (double)(next_random(&seed) % 13), qty = (double)(next_random(&seed) % 3);
                size += put_row(payload + size, item, qty);
                size_t at = 0;
                while (at < shop.stocked && shop.stock[at].item != item) ++at;
                if (at == shop.stocked || shop.stock[at].left - qty < 0) { ok = false; break; }
                shop.stock[at].left -= qty;
                shop.log[shop.logged][0] = item;
                shop.log[shop.logged++][1] = qty;
                qty_total += qty;
            }
            for (size_t k = 0; !ok && k < lines; ++k) /* the rest of the rows, for the payload */
                if (size < (k + 1) * 16) size += put_row(payload + size, (double)(next_random(&seed) % 13), 1);
            result = pure_app_message(&app, 0, (PureSpan){size ? payload : NULL, size});
            if (ok) {
                shop.n += 1;
                shop.sum += qty_total;
                ++orders;
            }
        } else { /* clean */
            result = press(&app, 1);
            size_t at = 0;
            while (at < shop.stocked) {
                bool gone = false;
                if (shop.stock[at].left == 0) {
                    memmove(&shop.stock[at], &shop.stock[at + 1], (shop.stocked - at - 1) * sizeof(*shop.stock));
                    --shop.stocked;
                    gone = true;
                    ++removed;
                } else if (shop.stock[at].left == 1) {
                    memmove(&shop.stock[0], &shop.stock[1], (shop.stocked - 1) * sizeof(*shop.stock));
                    --shop.stocked;
                    if (at == 0) gone = true;
                    else --at, ++earlier;
                    ++removed;
                } else
                    shop.stock[at].left += 1;
                if (!gone) ++at;
            }
            ++cleaned;
            release(&app, 1);
        }
        if (!ok) {
            shop = before;
            ++failed;
        }
        if ((result == PURE_OK) != ok || !same_shop(&app, &shop)) {
            fprintf(stderr, "walk round %u: result %d, expected %s\n", round, result, ok ? "ok" : "a fault");
            abort();
        }
        if (shop.logged > 4000) { /* start over before the model's log fills */
            pure_app_stop(&app);
            CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
            shop = (Shop){.stocked = 0};
        }
    }
    /* Rows that are not whole fail the message and change nothing. */
    before = shop;
    unsigned char short_row[12] = {0}, not_finite[16];
    put_double(not_finite, 1);
    put_double(not_finite + 8, NAN);
    CHECK(pure_app_message(&app, 0, (PureSpan){short_row, 12}) == PURE_LIMIT && same_shop(&app, &before));
    CHECK(pure_app_message(&app, 0, (PureSpan){not_finite, 16}) == PURE_LIMIT && same_shop(&app, &before));
    pure_app_stop(&app);

    /* What a walk and a rows field may not be. */
    static const F note_fields[] = {{"lines", PURE_FIELD_ROWS | W_LINES << 8}, {"text", 4}};
    static const I note_inputs[] = {{"order", NULL, PURE_KIND_MESSAGE, note_fields, 2}};
    static const O into_walked[] = {{EACH, WALKING(W_STOCK, 3), 0}, {C, 0, 1}, {C, 0, 2}, {LA, W_STOCK, 0}};
    static const O nested[] = {{EACH, WALKING(W_STOCK, 4), 0}, {EACH, WALKING(W_LOG, 3), 0}, {C, 0, 1}, {C, 0, 2},
                               {LA, W_STOCK, 0}};
    static const O nested_remove[] = {{EACH, WALKING(W_STOCK, 3), 0}, {EACH, WALKING(W_LOG, 2), 0}, {XF, W_STOCK, 0},
                                      {LR, W_STOCK, 0}};
    static const O replied[] = {{EACH, WALKING(W_STOCK, 2), 0}, {FIELD, 1, 0}, {REPLY, 0, 0}};
    static const O rows_read[] = {{FIELD, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {REPLY, 0, 0}};
    static const O into_each[] = {{C, 1, 1}, {JZ, 3, 0}, {EACH, WALKING(W_STOCK, 2), 0}, {C, 0, 1}, {ST, W_N, 0}};
    static const O view_each[] = {{EACH, WALKING(W_STOCK, 2), 0}, {C, 0, 1}, {ST, W_N, 0}, {C, 0, 1}};
    static const H first3[] = {{1, 0, 4}}, first3b[] = {{1, 0, 3}}, first4[] = {{1, 0, 4}}, first5[] = {{1, 0, 5}};
    static const V walk_view[] = {{"v", 0, 4}};
    static const T unnamed[] = {{"stock", 3 | 1 << 8, 0}, {"lines", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}, {"log", 3, 2}};
    static const F logged_rows[] = {{"lines", PURE_FIELD_ROWS | W_LOG << 8}};
    static const I logged_inputs[] = {{"order", NULL, PURE_KIND_MESSAGE, logged_rows, 1}};
    static const I sent_rows[] = {{"order", NULL, PURE_KIND_OUTPUT, order_fields, 1}};
    const struct { Spec spec; const char *reason; } refused[] = {
        {walk_spec(into_walked, LEN(into_walked), note_inputs, 1, first3, 1, walk_lists, NULL, 0), "insert into the list walked"},
        {walk_spec(nested, LEN(nested), note_inputs, 1, first5, 1, walk_lists, NULL, 0), "insert into the list walked"},
        {walk_spec(nested_remove, LEN(nested_remove), note_inputs, 1, first4, 1, walk_lists, NULL, 0),
         "remove from a list an outer walk walks"},
        {walk_spec(replied, LEN(replied), note_inputs, 1, first3b, 1, walk_lists, NULL, 0), "reply inside a loop"},
        {walk_spec(rows_read, LEN(rows_read), note_inputs, 1, first3b, 1, walk_lists, NULL, 0), "no such state, field"},
        {walk_spec(into_each, LEN(into_each), note_inputs, 1, first5, 1, walk_lists, NULL, 0), "branch into an each"},
        {walk_spec(view_each, LEN(view_each), note_inputs, 1, NULL, 0, walk_lists, walk_view, 1), "view with an effect"},
        {walk_spec(NULL, 0, note_inputs, 1, NULL, 0, unnamed, NULL, 0), "state name"},
        {walk_spec(NULL, 0, logged_inputs, 1, NULL, 0, walk_lists, NULL, 0), "rows field"},
        {walk_spec(NULL, 0, sent_rows, 1, NULL, 0, walk_lists, NULL, 0), "rows field"},
    };
    for (size_t i = 0; i < LEN(refused); ++i)
        if (load(refused[i].spec, &module_b) != PURE_INVALID || !strstr(error, refused[i].reason)) {
            fprintf(stderr, "walk case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    CHECK(orders > 300 && failed > 300 && cleaned > 200 && removed > 50 && earlier > 10);
    printf("{\"walks\":{\"orders\":%u,\"failed\":%u,\"cleaned\":%u,\"removed_while_walking\":%u,\"removed_before\":%u}}\n",
           orders, failed, cleaned, removed, earlier);
}

/* Damaged walk modules: whatever loads runs safely, rows and all. */
static void walk_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, walk_spec(walk_code, LEN(walk_code), walk_inputs, 3, walk_handlers, 3, walk_lists, NULL, 0));
    uint32_t state = 0x2f6b1c3du;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        for (unsigned f = 0, flips = 1 + next_random(&state) % 3; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        if (pure_app_start(&app, &module_b, (PureData){0}) != PURE_OK) continue;
        unsigned char payload[96];
        for (unsigned e = 0; e < 24; ++e) {
            uint32_t input = next_random(&state) % module_b.inputs;
            size_t length = next_random(&state) % sizeof(payload);
            for (size_t k = 0; k < length; ++k) payload[k] = (unsigned char)next_random(&state);
            for (size_t k = 0; k + 16 <= length && next_random(&state) % 2; k += 16)
                put_row(payload + k, (double)(next_random(&state) % 8), (double)(next_random(&state) % 3));
            if (module_b.input[input].kind == PURE_KIND_MESSAGE)
                pure_app_message(&app, input, (PureSpan){payload, length});
            else if (module_b.input[input].binding == PURE_BIND_PRESS)
                press(&app, input);
            for (uint32_t s_ = 0; s_ < module_b.states; ++s_)
                if (module_b.state_type[s_] == PURE_STATE_LIST && module_b.state_flags[s_] & PURE_LIST_ROWS >> 8)
                    CHECK(!pure_list_count(app.lists[s_])); /* rows go with their event */
        }
        pure_app_stop(&app);
    }
    printf("{\"walk_module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

/* ---- Views that take arguments -----------------------------------------
 * balance(aid) finds an account by key, rich(min) counts accounts above an
 * argument (a leaf at a time), echo(name) shows a text argument as it is,
 * branch(b) is a table filtered by an argument whose column folds with it;
 * a handler's fold reads its message. Given again, arguments are read
 * anew: a filter's rows are kept for the arguments they were made for. */
enum { A_N = 0, A_ACCOUNTS = 1 };
static const S argued_numbers[] = {{"n", 0}};
static const T argued_lists[] = {{"accounts", 3 | 1 << 8, 0}};
static const RF account_fields[] = {{"aid", 0, 0}, {"bid", 0, 0}, {"balance", 0, 0}};
static const R argued_records[] = {{"Account", account_fields, 3}};
static const F pay_fields[] = {{"b", 1}}, add_fields[] = {{"aid", 1}, {"bid", 1}, {"balance", 3}},
               aid_fields[] = {{"aid", 1}}, min_fields[] = {{"min", 3}}, name_fields[] = {{"name", 4}}, b_fields[] = {{"b", 1}};
static const I argued_inputs[] = {
    {"pay", NULL, PURE_KIND_MESSAGE, pay_fields, 1}, {"add", NULL, PURE_KIND_MESSAGE, add_fields, 3},
    {"balance.args", "0", PURE_KIND_ARGUMENTS, aid_fields, 1},
    {"rich.args", "1", PURE_KIND_ARGUMENTS, min_fields, 1},
    {"echo.args", "2", PURE_KIND_ARGUMENTS, name_fields, 1},
    {"branch.args", "3", PURE_KIND_ARGUMENTS, b_fields, 1}};
static const O argued_code[] = {
    /* 0 balance(aid) = accounts[aid].balance */
    {FIELD, 0, 0}, {PURE_OP_LIST_FIND, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 2), 0},
    /* 3 rich(min) = count(a in accounts where a.balance > min) */
    {FOLD, FOLDING(PURE_FOLD_COUNT, A_ACCOUNTS, 4), 0}, {ROW, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 2), 0}, {FIELD, 0, 0},
    {GT, 0, 0},
    /* 8 echo(name) = name */
    {FIELD, 0, 0},
    /* 9 branch(b): each a in accounts where a.bid == b */
    {ROW, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 1), 0}, {FIELD, 0, 0}, {EQ, 0, 0},
    /* 13 aid = a.aid */
    {ROW, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 0), 0},
    /* 15 share = a.balance / sum(x.balance for x in accounts where x.bid == b) */
    {ROW, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 2), 0}, {FOLD, FOLDING(PURE_FOLD_SUM, A_ACCOUNTS, 6), 0}, {ROW, A_ACCOUNTS, 0},
    {IG, ITEM(A_ACCOUNTS, 2), 0}, {ROW, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 1), 0}, {FIELD, 0, 0}, {EQ, 0, 0},
    {DIV, 0, 0},
    /* 25 on pay: n = count(a in accounts where a.bid == pay.b) */
    {FOLD, FOLDING(PURE_FOLD_COUNT, A_ACCOUNTS, 4), 0}, {ROW, A_ACCOUNTS, 0}, {IG, ITEM(A_ACCOUNTS, 1), 0}, {FIELD, 0, 0},
    {EQ, 0, 0}, {ST, A_N, 0},
    /* 31 on add: accounts.add(Account { aid, bid, balance }) */
    {FIELD, 0, 0}, {FIELD, 1, 0}, {FIELD, 2, 0}, {LA, A_ACCOUNTS, 0},
};
static const V argued_views[] = {{"balance", 0, 3}, {"rich", 3, 5}};
static const V argued_texts[] = {{"echo", 8, 1}};
static const W argued_tables[] = {{"branch", 2 | (A_ACCOUNTS + 1) << 8, 0, 9, 4}, {"aid", 0, 4, 13, 2}, {"share", 0, 4, 15, 10}};
static const H argued_handlers[] = {{1, 25, 6}, {3, 31, 4}};

static Spec argued_spec(const I *inputs, size_t ninputs, const H *handlers, size_t nhandlers) {
    return (Spec){argued_numbers, 1, inputs, ninputs, argued_views, 2, handlers, nhandlers, argued_code, LEN(argued_code), NULL, 0,
                  argued_lists, 1, NULL, 0, argued_texts, 1, argued_records, 1, argued_tables, 3};
}

static PureResult give(PureApp *app, uint32_t view, const unsigned char *payload, size_t size) {
    return pure_app_arguments(app, view, (PureSpan){payload, size}, NULL);
}

static void view_arguments(void) {
    CHECK(load(argued_spec(argued_inputs, LEN(argued_inputs), argued_handlers, 2), &module_a) == PURE_OK);
    CHECK(pure_module_arguments(&module_a, 0) == 2 && pure_module_arguments(&module_a, 5) == 5 &&
          pure_module_arguments(&module_a, 3) == 5 && module_a.code[3].plan && module_a.code[25].plan);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (uint32_t aid = 1; aid <= 30; ++aid) {
        unsigned char payload[16];
        put32(payload, aid);
        put32(payload + 4, aid % 3);
        put_double(payload + 8, aid * 10.0);
        CHECK(pure_app_message(&app, 1, (PureSpan){payload, 16}) == PURE_OK);
    }
    double value;
    unsigned char four[8];
    CHECK(!pure_app_view(&app, 0, &value)); /* no arguments given */
    put32(four, 7);
    CHECK(give(&app, 0, four, 4) == PURE_OK && pure_app_view(&app, 0, &value) && value == 70);
    put32(four, 99);
    CHECK(give(&app, 0, four, 4) == PURE_OK && !pure_app_view(&app, 0, &value)); /* no such account */
    CHECK(give(&app, 0, four, 3) == PURE_LIMIT && !pure_app_view(&app, 0, &value));
    for (double min = -1; min <= 310; min += 7.5) {
        put_double(four, min);
        size_t above = 0;
        for (uint32_t aid = 1; aid <= 30; ++aid) above += aid * 10.0 > min;
        CHECK(give(&app, 1, four, 8) == PURE_OK && pure_app_view(&app, 1, &value) && value == (double)above);
    }
    put_double(four, NAN);
    CHECK(give(&app, 1, four, 8) == PURE_INVALID);
    const char *name = "argument: 한글 ✓";
    CHECK(give(&app, 2, (const unsigned char *)name, strlen(name)) == PURE_OK);
    Text shown = {{0}, 0};
    CHECK(pure_app_view_text(&app, 2, text_span, &shown) == PURE_OK && shown.size == strlen(name) &&
          !memcmp(shown.text, name, shown.size));
    CHECK(give(&app, 2, (const unsigned char *)"\xff", 1) == PURE_INVALID);
    for (uint32_t b = 0; b < 3; ++b) {
        put32(four, b);
        CHECK(give(&app, 3, four, 4) == PURE_OK && pure_app_rows(&app, 3) == 10);
        double total = 0;
        for (uint32_t aid = 1; aid <= 30; ++aid) if (aid % 3 == b) total += aid * 10.0;
        for (size_t row = 0; row < 10; ++row) {
            double aid, share;
            CHECK(pure_app_cell(&app, 4, row, &aid) && (uint32_t)aid % 3 == b && pure_app_cell(&app, 5, row, &share) &&
                  share == aid * 10.0 / total);
        }
    }
    put32(four, 2);
    CHECK(pure_app_message(&app, 0, (PureSpan){four, 4}) == PURE_OK && app.values[A_N].num == 10);
    pure_app_stop(&app);

    /* What arguments may not be. */
    static const I on_column[] = {{"pay", NULL, PURE_KIND_MESSAGE, pay_fields, 1},
                                  {"aid.args", "4", PURE_KIND_ARGUMENTS, aid_fields, 1}};
    static const I misnamed[] = {{"pay", NULL, PURE_KIND_MESSAGE, pay_fields, 1},
                                 {"balance.argz", "0", PURE_KIND_ARGUMENTS, aid_fields, 1}};
    static const I twice[] = {{"pay", NULL, PURE_KIND_MESSAGE, pay_fields, 1},
                              {"balance.args", "0", PURE_KIND_ARGUMENTS, aid_fields, 1},
                              {"balance.args", "0", PURE_KIND_ARGUMENTS, aid_fields, 1}};
    static const H handled[] = {{5, 31, 4}};
    const struct { Spec spec; const char *reason; } refused[] = {
        {argued_spec(on_column, 2, NULL, 0), "arguments"},
        {argued_spec(misnamed, 2, NULL, 0), "arguments"},
        {argued_spec(twice, 3, NULL, 0), "arguments"},
        {argued_spec(argued_inputs, LEN(argued_inputs), handled, 1), "handler event"},
        {argued_spec(argued_inputs, 2, NULL, 0), "view with an effect"}, /* FIELD without arguments */
    };
    for (size_t i = 0; i < LEN(refused); ++i)
        if (load(refused[i].spec, &module_b) != PURE_INVALID || !strstr(error, refused[i].reason)) {
            fprintf(stderr, "arguments case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    printf("{\"view_arguments\":{\"accounts\":30,\"branches\":3}}\n");
}

/* ---- Locals ----------------------------------------------------------
 * A handler's locals start at 0 each event, are shared by its walks and the
 * folds in them, and are never saved: total sums the items in a walk, a fold
 * counts the items below it, an index local finds the last item, and every
 * event begins again. */
enum { LOCAL_L = PURE_OP_LOCAL_LOAD, LOCAL_S = PURE_OP_LOCAL_STORE, L_N = 0, L_M = 1, L_XS = 2 };
#define LOCAL(slot, list) ((uint32_t)(slot) | ((list) >= 0 ? 1u << 8 | (uint32_t)(list) << 16 : 0))
static const S local_numbers[] = {{"n", 0}, {"m", 0}};
static const T local_lists[] = {{"xs", 3, 0}};
static const RF local_fields[] = {{"a", 0, 0}};
static const R local_records[] = {{"X", local_fields, 1}};
static const F local_add_fields[] = {{"a", 3}};
static const I local_inputs[] = {KEY("sum", "KeyS"), {"add", NULL, PURE_KIND_MESSAGE, local_add_fields, 1}};
static const O local_code[] = {
    /* 0 on sum: total = total + x.a for each x (total starts at 0); n = count(x in xs where x.a < total);
     *   last = xs.last; m = total + last.a (every event: total is 0 again) */
    {LOCAL_L, LOCAL(0, -1), 0}, {C, 0, 1}, {ADD, 0, 0}, {LOCAL_S, LOCAL(0, -1), 0}, /* starts at 0 each event: 1 */
    {EACH, WALKING(L_XS, 5), 0}, {LOCAL_L, LOCAL(0, -1), 0}, {ROW, L_XS, 0}, {IG, ITEM(L_XS, 0), 0}, {ADD, 0, 0},
    {LOCAL_S, LOCAL(0, -1), 0},
    {FOLD, FOLDING(PURE_FOLD_COUNT, L_XS, 4), 0}, {ROW, L_XS, 0}, {IG, ITEM(L_XS, 0), 0}, {LOCAL_L, LOCAL(0, -1), 0},
    {PURE_OP_LT, 0, 0}, {ST, L_N, 0},
    {XE, L_XS, 0}, {LOCAL_S, LOCAL(1, L_XS), 0},
    {LOCAL_L, LOCAL(0, -1), 0}, {LOCAL_L, LOCAL(1, L_XS), 0}, {IG, ITEM(L_XS, 0), 0}, {ADD, 0, 0}, {ST, L_M, 0},
    /* 23 on add: xs.append(X { a }) */
    {FIELD, 0, 0}, {LA, L_XS, 0},
};
static const H local_handlers[] = {{1, 0, 23}, {3, 23, 2}};

static Spec local_spec(const O *code, size_t count, const H *handlers, size_t nhandlers, const V *views, size_t nviews) {
    return (Spec){local_numbers, 2, local_inputs, 2, views, nviews, handlers, nhandlers, code, count, NULL, 0, local_lists, 1,
                  NULL, 0, NULL, 0, local_records, 1, NULL, 0};
}

static void locals(void) {
    CHECK(load(local_spec(local_code, LEN(local_code), local_handlers, 2, NULL, 0), &module_a) == PURE_OK && module_a.code[10].plan);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    double items[64];
    size_t count = 0;
    uint32_t seed = 0x10ca15u;
    for (unsigned round = 0; round < 40; ++round) {
        unsigned char payload[8];
        items[count] = (double)(next_random(&seed) % 20) - 5;
        put_double(payload, items[count++]);
        CHECK(pure_app_message(&app, 1, (PureSpan){payload, 8}) == PURE_OK);
        CHECK(press(&app, 0) == PURE_OK);
        double total = 1, below = 0;
        for (size_t i = 0; i < count; ++i) total += items[i];
        for (size_t i = 0; i < count; ++i) below += items[i] < total;
        CHECK(app.values[L_N].num == below && app.values[L_M].num == total + items[count - 1]);
    }
    pure_app_stop(&app);

    /* What a local may not be. */
    static const O view_local[] = {{LOCAL_L, LOCAL(0, -1), 0}};
    static const V local_view[] = {{"v", 0, 1}};
    static const O fold_store[] = {{FOLD, FOLDING(PURE_FOLD_COUNT, L_XS, 3), 0}, {C, 0, 1}, {LOCAL_S, LOCAL(0, -1), 0}, {C, 0, 1},
                                   {ST, L_N, 0}};
    static const O two_things[] = {{C, 0, 1}, {LOCAL_S, LOCAL(0, -1), 0}, {XF, L_XS, 0}, {LOCAL_S, LOCAL(0, L_XS), 0}};
    static const O other_list[] = {{XF, L_XS, 0}, {LOCAL_S, LOCAL(0, 3), 0}};
    static const O far_slot[] = {{C, 0, 1}, {LOCAL_S, LOCAL(64, -1), 0}};
    static const H first2[] = {{1, 0, 2}}, first4[] = {{1, 0, 4}}, first5[] = {{1, 0, 5}};
    /* A view outside a table computes (018): its locals begin at 0. */
    CHECK(load(local_spec(view_local, 1, NULL, 0, local_view, 1), &module_b) == PURE_OK && module_b.view_body[0]);
    pure_module_release(&module_b);
    const struct { Spec spec; const char *reason; } refused[] = {
        {local_spec(fold_store, LEN(fold_store), first5, 1, NULL, 0), "fold with an effect"},
        {local_spec(two_things, LEN(two_things), first4, 1, NULL, 0), "local used as two things"},
        {local_spec(other_list, LEN(other_list), first2, 1, NULL, 0), "no such state"},
        {local_spec(far_slot, LEN(far_slot), first2, 1, NULL, 0), "no such state"},
    };
    for (size_t i = 0; i < LEN(refused); ++i)
        if (load(refused[i].spec, &module_b) != PURE_INVALID || !strstr(error, refused[i].reason)) {
            fprintf(stderr, "local case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    printf("{\"locals\":{\"events\":80}}\n");
}

/* ---- Key ranges -----------------------------------------------------------
 * Folds, a filter and walks whose tests bound a keyed list's key read only
 * the items in bounds; each answers as the same module reading every item:
 * two bounds, one, an equality, a bound on the right, a test that may fault
 * (no range), a walk that changes and removes items in its range, and a
 * walk whose body moves its own bound (no range). */
enum { R_LO = 0, R_HI = 1, R_N = 2, R_L = 3 };
static const S range_numbers[] = {{"lo", 0}, {"hi", 0}, {"n", 0}};
static const T range_lists[] = {{"l", 3 | 1 << 8, 0}};
static const RF range_fields[] = {{"key", 0, 0}, {"a", 0, 0}, {"b", 0, 0}};
static const R range_records[] = {{"K", range_fields, 3}};
static const F bounds_fields[] = {{"lo", 3}, {"hi", 3}};
static const I range_inputs[] = {{"bounds", NULL, PURE_KIND_MESSAGE, bounds_fields, 2}, KEY("walk", "KeyW"),
                                 KEY("drift", "KeyD"), KEY("slice", "KeyS")};
#define KEYED(field) {IG, ITEM(R_L, field), 0}
static const O range_code[] = {
    /* 0 v0 = count(x in l where x.key >= lo && x.key < hi) */
    {FOLD, FOLDING(PURE_FOLD_COUNT, R_L, 9), 0}, {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {PURE_OP_GE, 0, 0},
    {ROW, R_L, 0}, KEYED(0), {L, R_HI, 0}, {PURE_OP_LT, 0, 0}, {PURE_OP_AND, 0, 0},
    /* 10 v1 = sum(x.a for x in l where x.key > lo && x.key <= hi && x.b > 0) */
    {FOLD, FOLDING(PURE_FOLD_SUM, R_L, 16), 0}, {ROW, R_L, 0}, KEYED(1),
    {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {GT, 0, 0}, {ROW, R_L, 0}, KEYED(0), {L, R_HI, 0}, {PURE_OP_LE, 0, 0},
    {PURE_OP_AND, 0, 0}, {ROW, R_L, 0}, KEYED(2), {C, 0, 0}, {GT, 0, 0}, {PURE_OP_AND, 0, 0},
    /* 27 v2 = first(x in l where x.key == lo).position */
    {FOLD, FOLDING(PURE_FOLD_FIRST, R_L, 4), 0}, {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {EQ, 0, 0}, {XN, R_L, 0},
    /* 33 v3 = min(x.b for x in l where hi > x.key && x.key >= lo) */
    {FOLD, FOLDING(PURE_FOLD_MIN, R_L, 11), 0}, {ROW, R_L, 0}, KEYED(2),
    {L, R_HI, 0}, {ROW, R_L, 0}, KEYED(0), {GT, 0, 0}, {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {PURE_OP_GE, 0, 0},
    {PURE_OP_AND, 0, 0},
    /* 45 v4 = count(x in l where x.key >= lo && x.a / x.b > 0): a test that may fault */
    {FOLD, FOLDING(PURE_FOLD_COUNT, R_L, 12), 0}, {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {PURE_OP_GE, 0, 0},
    {ROW, R_L, 0}, KEYED(1), {ROW, R_L, 0}, KEYED(2), {DIV, 0, 0}, {C, 0, 0}, {GT, 0, 0}, {PURE_OP_AND, 0, 0},
    /* 58 table t: each x in l where x.key >= lo && x.key < hi && x.a > 1 */
    {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {PURE_OP_GE, 0, 0}, {ROW, R_L, 0}, KEYED(0), {L, R_HI, 0}, {PURE_OP_LT, 0, 0},
    {PURE_OP_AND, 0, 0}, {ROW, R_L, 0}, KEYED(1), {C, 0, 1}, {GT, 0, 0}, {PURE_OP_AND, 0, 0},
    /* 72 column c = x.b */
    {ROW, R_L, 0}, KEYED(2),
    /* 74 on bounds: lo = bounds.lo; hi = bounds.hi */
    {FIELD, 0, 0}, {ST, R_LO, 0}, {FIELD, 1, 0}, {ST, R_HI, 0},
    /* 78 on walk: for x in l where x.key >= lo && x.key < hi { x.a = x.a + 1; if x.b < 0 { l.remove(x) } } */
    {EACH, WALKING(R_L, 23), 0},
    {ROW, R_L, 0}, KEYED(0), {L, R_LO, 0}, {PURE_OP_GE, 0, 0}, {ROW, R_L, 0}, KEYED(0), {L, R_HI, 0}, {PURE_OP_LT, 0, 0},
    {PURE_OP_AND, 0, 0}, {JZ, 102, 0},
    {ROW, R_L, 0}, {ROW, R_L, 0}, KEYED(1), {C, 0, 1}, {ADD, 0, 0}, {IS, ITEM(R_L, 1), 0},
    {ROW, R_L, 0}, KEYED(2), {C, 0, 0}, {PURE_OP_LT, 0, 0}, {JZ, 102, 0}, {ROW, R_L, 0}, {LR, R_L, 0},
    /* 102 on drift: for x in l where x.key < hi { hi = hi - 1; n = n + 1 }: its bound moves */
    {EACH, WALKING(R_L, 13), 0},
    {ROW, R_L, 0}, KEYED(0), {L, R_HI, 0}, {PURE_OP_LT, 0, 0}, {JZ, 116, 0},
    {L, R_HI, 0}, {C, 0, 1}, {PURE_OP_SUB, 0, 0}, {ST, R_HI, 0}, {L, R_N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, R_N, 0},
    /* 116 v5 = count(x in l[lo .. hi] where x.a / x.b > 0): a slice, whose items alone may fault */
    {L, R_LO, 0}, {L, R_HI, 0}, {FOLD, FOLDING(PURE_FOLD_COUNT | PURE_FOLD_SLICED, R_L, 7), 0}, {ROW, R_L, 0}, KEYED(1),
    {ROW, R_L, 0}, KEYED(2), {DIV, 0, 0}, {C, 0, 0}, {GT, 0, 0},
    /* 126 on slice: for x in l[lo .. hi] { x.b = x.b * 2 } */
    {L, R_LO, 0}, {L, R_HI, 0}, {EACH, WALKING(R_L, 6) | PURE_EACH_SLICED, 0}, {ROW, R_L, 0}, {ROW, R_L, 0}, KEYED(2),
    {C, 0, 2}, {MUL, 0, 0}, {IS, ITEM(R_L, 2), 0},
};
#undef KEYED
static const V range_views[] = {{"v0", 0, 10}, {"v1", 10, 17}, {"v2", 27, 6}, {"v3", 33, 12}, {"v4", 45, 13},
                                 {"v5", 116, 10}};
static const W range_tables[] = {{"t", 2 | (R_L + 1) << 8, 0, 58, 14}, {"c", 0, 7, 72, 2}};
static const H range_handlers[] = {{1, 74, 4}, {3, 78, 24}, {5, 102, 14}, {7, 126, 9}};

static bool same_lists(const PureApp *a, const PureApp *b) {
    const PureList *x = a->lists[R_L], *y = b->lists[R_L];
    if (pure_list_count(x) != pure_list_count(y)) return false;
    for (size_t i = 0; i < pure_list_count(x); ++i)
        for (unsigned f = 0; f < 3; ++f)
            if (pure_list_get(x, i, f).num != pure_list_get(y, i, f).num) return false;
    return true;
}

static void ranges(void) {
    Spec spec = {range_numbers, 3, range_inputs, 4, range_views, 6, range_handlers, 4, range_code, LEN(range_code), NULL, 0,
                 range_lists, 1, NULL, 0, NULL, 0, range_records, 1, range_tables, 2};
    CHECK(load(spec, &module_a) == PURE_OK && load(spec, &module_b) == PURE_OK);
    CHECK(module_a.code[0].range && module_a.code[10].range && module_a.code[27].range && module_a.code[33].range &&
          !module_a.code[45].range && module_a.view_range[6] && module_a.code[78].range && !module_a.code[102].range &&
          !module_a.code[118].range && module_a.code[118].plan);
    for (uint32_t i = 0; i < module_b.code_count; ++i) module_b.code[i].range = 0;
    memset(module_b.view_range, 0, module_b.views * sizeof(*module_b.view_range));
    pure_jit_free(module_b.jit); /* its code changed: compiled again (021) */
    module_b.jit = code_again(&module_b);
    uint32_t seed = 0x7a45e11u;
    unsigned compared = 0, walked = 0;
    for (unsigned round = 0; round < 60; ++round) {
        PureApp a, b;
        CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
        double key = (double)(next_random(&seed) % 5);
        for (size_t i = 0, items = next_random(&seed) % 400; i < items; ++i) {
            key += 1 + next_random(&seed) % 3;
            PureCell cells[3] = {{.num = key}, {.num = (double)(next_random(&seed) % 9) - 3},
                                 {.num = (double)(next_random(&seed) % 7) - 3}};
            CHECK(pure_list_insert(a.lists[R_L], i, cells, NULL) == PURE_OK && pure_list_insert(b.lists[R_L], i, cells, NULL) == PURE_OK);
        }
        for (unsigned step = 0; step < 12; ++step) {
            unsigned char payload[16];
            double lo = (double)(next_random(&seed) % 900) - 50, hi = lo + (double)(next_random(&seed) % 400) - 20;
            put_double(payload, lo);
            put_double(payload + 8, hi);
            CHECK(pure_app_message(&a, 0, (PureSpan){payload, 16}) == PURE_OK &&
                  pure_app_message(&b, 0, (PureSpan){payload, 16}) == PURE_OK);
            /* The slice: its items alone, a division by zero among them failing it. */
            size_t sliced = 0;
            bool divided = true;
            for (size_t i = 0; i < pure_list_count(a.lists[R_L]); ++i) {
                double k = pure_list_get(a.lists[R_L], i, 0).num, x = pure_list_get(a.lists[R_L], i, 1).num,
                       y = pure_list_get(a.lists[R_L], i, 2).num;
                if (k < lo || k >= hi) continue;
                if (y == 0) divided = false;
                else sliced += x / y > 0;
            }
            double shown;
            CHECK(pure_app_view(&a, 5, &shown) == divided && (!divided || shown == (double)sliced));
            for (uint32_t v = 0; v < 6; ++v) {
                double x = 0, y = 0;
                bool ok_a = pure_app_view(&a, v, &x), ok_b = pure_app_view(&b, v, &y);
                if (!same_number(ok_a, x, ok_b, y)) {
                    fprintf(stderr, "range round %u view %u: %d %g / %d %g\n", round, v, ok_a, x, ok_b, y);
                    abort();
                }
                ++compared;
            }
            size_t rows = pure_app_rows(&a, 6);
            CHECK(rows == pure_app_rows(&b, 6));
            for (size_t row = 0; row < rows; ++row) {
                double x, y;
                CHECK(pure_app_cell(&a, 7, row, &x) && pure_app_cell(&b, 7, row, &y) && x == y);
            }
            unsigned input = 1 + next_random(&seed) % 3;
            PureResult went_a = press(&a, input), went_b = press(&b, input);
            CHECK(went_a == went_b && same_lists(&a, &b) && !memcmp(a.values, b.values, 3 * sizeof(double)));
            walked += input == 1;
        }
        pure_app_stop(&a);
        pure_app_stop(&b);
    }
    printf("{\"ranges\":{\"compared\":%u,\"walks\":%u}}\n", compared, walked);
}

/* Damaged fold and filter modules: whatever loads runs safely. */
static void fold_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, fold_spec(fold_code, LEN(fold_code), fold_views, LEN(fold_views), fold_handlers, 2));
    for (unsigned kind = 0; kind < 2; ++kind) {
    if (kind) size = build(valid, filter_spec(filter_code, LEN(filter_code), filter_views, 3));
    uint32_t state = kind ? 0x165667b1u : 0x27d4eb2fu;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        for (unsigned f = 0, flips = 1 + next_random(&state) % 3; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        if (pure_app_start(&app, &module_b, (PureData){0}) != PURE_OK) continue;
        for (unsigned e = 0; e < 16; ++e) {
            uint32_t input = next_random(&state) % 2;
            if (module_b.input[input].binding == PURE_BIND_TEXT) type_in(&app, input, (PureSpan){(const unsigned char *)"ab", 2});
            else if (module_b.input[input].binding == PURE_BIND_PRESS) press(&app, input);
            for (uint32_t v = 0; v < module_b.views; ++v) {
                double value;
                size_t item;
                if (module_b.view_type[v] == PURE_VIEW_LIST) {
                    size_t rows = pure_app_rows(&app, v);
                    for (size_t row = 0; row < rows + 1; ++row) pure_app_row_item(&app, v, row, &item);
                } else if (module_b.view_table[v]) {
                    for (size_t row = 0; row < 4; ++row)
                        if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_cell_text(&app, v, row, ignore_span, NULL);
                        else pure_app_cell(&app, v, row, &value);
                } else if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_view_text(&app, v, ignore_span, NULL);
                else pure_app_view(&app, v, &value);
            }
        }
        pure_app_stop(&app);
    }
    printf("{\"%s_module_mutations\":20000,\"accepted_after_damage\":%u}\n", kind ? "filter" : "fold", accepted);
    }
}

/* A host points at a row (027's 4d): a message bound to the table (one u32 field, the row's item), whose handler moves
 * the index there; saved like any other event, and deferred, it joins the burst. A pointing names a table. */
static void pointing(void) {
    enum { XAT_ = PURE_OP_INDEX_AT };
    static const S nums[] = {{"made", 0}};
    static const T states[] = {{"tasks", 3, 0}, {"at", 4, 1}};
    static const RF task_fields[] = {{"title", 1, 0}};
    static const R records[] = {{"task", task_fields, 1}};
    static const char *const constants[] = {""};
    static const I inputs[] = {{"typed", NULL, TEXT_INPUT, NULL, 0}, {"rows.point", "1", POINT_INPUT, NULL, 0}};
    static const O code[] = {
        {TI, 0, 0}, {LA, 1, 0}, {XE, 1, 0}, {XS, 2, 0},     /* 0 typed: a task, at it */
        {FIELD, 0, 0}, {XAT_, 1, 0}, {XS, 2, 0},            /* 4 rows.point: at the row's item */
        {XL, 2, 0}, {XN, 1, 0},                             /* 7 view position */
        {ROW, 1, 0}, {IG, 1, 0},                            /* 9 column title */
    };
    static const H handlers[] = {{1, 0, 4}, {3, 4, 3}};
    static const V views[] = {{"position", 7, 2}};
    static const W tables[] = {{"rows", 2, 0, 1, 0}, {"title", 1, 2, 9, 2}};
    Spec spec = {nums, 1, inputs, LEN(inputs), views, 1, handlers, LEN(handlers), code, LEN(code), NULL, 0, states, 2,
                 constants, 1, NULL, 0, records, 1, tables, 2};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "pointing: %s\n", error); abort(); }
    char path[] = "/tmp/pure-point-XXXXXX";
    CHECK(mkdtemp(path) && pure_store_init(path) == PURE_OK);
    PureApp app;
    unsigned char row[4];
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(pure_app_message(&app, 1, (PureSpan){put32(row, 0) - 4, 4}) == PURE_NOT_FOUND); /* nothing to point at */
    for (int i = 0; i < 3; ++i) CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)"a", 1}) == PURE_OK);
    uint64_t events = app.events;
    CHECK(app.values[2].num == 2 && pure_app_message(&app, 1, (PureSpan){put32(row, 0) - 4, 4}) == PURE_OK);
    CHECK(app.values[2].num == 0 && app.events == events + 1);
    CHECK(pure_app_message(&app, 1, (PureSpan){put32(row, 3) - 4, 4}) == PURE_NOT_FOUND && app.values[2].num == 0);
    CHECK(pure_app_message(&app, 1, (PureSpan){put32(row, 1) - 4, 4}) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[2].num == 1);
    CHECK(pure_app_defer(&app, true) && pure_app_message(&app, 1, (PureSpan){put32(row, 2) - 4, 4}) == PURE_OK && app.open &&
          app.values[2].num == 2);
    CHECK(pure_app_save(&app) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && app.values[2].num == 2);
    pure_app_stop(&app);
    remove_store(path);
    static const W columns_only[] = {{"rows", 1, 0, 9, 2}}; /* no table: a pointing has none to point at */
    Spec bad = spec;
    bad.w = columns_only, bad.nw = 1;
    CHECK(load(bad, &module_b) != PURE_OK && strstr(error, "pointing's table"));
}

/* Keyed lists: items in key order (texts by bytes, numbers by value), each
 * key once; found by key; a list that becomes keyed is put in order with
 * its indices following their items, or refused when two items share a key. */
enum { FIND = PURE_OP_LIST_FIND, HAS = PURE_OP_LIST_HAS, TCMP = PURE_OP_TEXT_COMPARE,
       PEOPLE = 1, K_AT = 2, SCORES = 3, K_FOUND = 4, K_NAME = 0, K_VISITS = 1u << 16 };
static const S keyed_nums[] = {{"n", 0}};
static const T keyed_states[] = {{"people", 3 | 1 << 8, 0}, {"at", 4, 1}, {"scores", 3 | 1 << 8, 1}, {"found", 5, 0}};
static const T unkeyed_states[] = {{"people", 3, 0}, {"at", 4, 1}, {"scores", 3, 1}, {"found", 5, 0}};
static const RF person_fields[] = {{"name", 1, 0}, {"visits", 0, 0}};
static const RF score_fields[] = {{"score", 0, 0}}, flag_fields[] = {{"on", 2, 0}};
static const R keyed_records[] = {{"person", person_fields, 2}, {"score", score_fields, 1}, {"flag", flag_fields, 1}};
static const char *const keyed_constants[] = {"", "bob", "m"};
static const I keyed_inputs[] = {
    {"typed", NULL, TEXT_INPUT, NULL, 0}, {"seek", NULL, TEXT_INPUT, NULL, 0},
    {"has", NULL, TEXT_INPUT, NULL, 0}, KEY("drop", "Delete"), KEY("bump", "KeyB"),
    KEY("two", "KeyN"), KEY("zero", "KeyO"), KEY("minus_zero", "KeyM"), {"twice", NULL, TEXT_INPUT, NULL, 0},
};
static const O keyed_code[] = {
    {TI, 0, 0}, {C, 0, 0}, {LA, PEOPLE, 0}, {TI, 0, 0}, {FIND, PEOPLE, 0}, {XS, K_AT, 0},        /* 0 typed: add, point at it */
    {TI, 0, 0}, {FIND, PEOPLE, 0}, {XS, K_AT, 0},                                               /* 6 seek */
    {TI, 0, 0}, {HAS, PEOPLE, 0}, {ST, K_FOUND, 0},                                             /* 9 has */
    {XL, K_AT, 0}, {LR, PEOPLE, 0},                                                             /* 12 drop */
    {XL, K_AT, 0}, {XL, K_AT, 0}, {IG, PEOPLE | K_VISITS, 0}, {C, 0, 1}, {ADD, 0, 0},            /* 14 bump */
    {IS, PEOPLE | K_VISITS, 0},
    {C, 0, 2}, {LA, SCORES, 0}, {C, 0, 0}, {LA, SCORES, 0}, {C, 0, -0.0}, {LA, SCORES, 0},       /* 20 two, zero, minus_zero */
    {TI, 0, 0}, {C, 0, 0}, {LA, PEOPLE, 0}, {TI, 0, 0}, {C, 0, 0}, {LA, PEOPLE, 0},              /* 26 twice: always exists */
    {LC, PEOPLE, 0},                                                                            /* 32 view count */
    {XL, K_AT, 0}, {XN, PEOPLE, 0},                                                             /* 33 view position */
    {XL, K_AT, 0}, {IG, PEOPLE | K_NAME, 0}, {TK, 1, 0}, {TCMP, PURE_EQUAL, 0},                  /* 35 view is_bob */
    {XL, K_AT, 0}, {IG, PEOPLE | K_NAME, 0}, {TK, 2, 0}, {TCMP, PURE_LESS, 0},                   /* 39 view before_m */
    {LC, SCORES, 0},                                                                            /* 43 view scores */
    {XL, K_AT, 0}, {IG, PEOPLE | K_NAME, 0},                                                    /* 44 view current */
};
static const H keyed_handlers[] = {{1, 0, 6}, {3, 6, 3}, {5, 9, 3}, {7, 12, 2}, {9, 14, 6}, {11, 20, 2}, {13, 22, 2},
                                   {15, 24, 2}, {17, 26, 6}};
static const V keyed_views[] = {{"count", 32, 1}, {"position", 33, 2}, {"is_bob", 35, 4 | BOOL_VIEW}, {"before_m", 39, 4 | BOOL_VIEW},
                                {"scores_count", 43, 1}};
static const V keyed_text_views[] = {{"current", 44, 2}};
/* Unkeyed, the same states: typed appends and points at the new last item. */
static const O unkeyed_code[] = {{TI, 0, 0}, {C, 0, 0}, {LA, PEOPLE, 0}, {XE, PEOPLE, 0}, {XS, K_AT, 0}};
static const H unkeyed_handlers[] = {{1, 0, 5}};

static Spec keyed_spec(const T *states, const O *code, size_t count, const H *handlers, size_t nhandlers) {
    bool views = code == keyed_code;
    return (Spec){keyed_nums, 1, keyed_inputs, LEN(keyed_inputs), keyed_views, views ? LEN(keyed_views) : 0, handlers,
                  nhandlers, code, count, NULL, 0, states, LEN(keyed_states), keyed_constants, LEN(keyed_constants),
                  keyed_text_views, views ? 1 : 0, keyed_records, LEN(keyed_records), NULL, 0};
}

static PureResult type_text(PureApp *app, uint32_t input, const char *text) {
    return type_in(app, input, (PureSpan){(const unsigned char *)text, strlen(text)});
}

/* A list's first field (text) of every item, comma separated. */
static const char *names_of(const PureApp *app, uint32_t list) {
    static char out[512];
    size_t used = 0;
    for (size_t at = 0; at < pure_list_count(app->lists[list]); ++at) {
        PureCell cell = pure_list_get(app->lists[list], at, 0);
        CHECK(used + cell.size + 2 < sizeof(out));
        if (at) out[used++] = ',';
        if (cell.size) memcpy(out + used, cell.text, cell.size);
        used += cell.size;
    }
    out[used] = 0;
    return out;
}

static void keyed(void) {
    CHECK(load(keyed_spec(keyed_states, keyed_code, LEN(keyed_code), keyed_handlers, LEN(keyed_handlers)), &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (const char *const *word = (const char *const[]){"m", "b", "z", "a", NULL}; *word; ++word)
        CHECK(type_text(&app, 0, *word) == PURE_OK);
    CHECK(!strcmp(names_of(&app, PEOPLE), "a,b,m,z") && app.values[K_AT].num == 0 && !strcmp(view_text(&app, 5), "a"));
    /* A key once: the add fails, and so does an event whose second add repeats its first. */
    CHECK(type_text(&app, 0, "b") == PURE_CONFLICT && app.fault == PURE_FAULT_EXISTS);
    CHECK(type_text(&app, 8, "c") == PURE_CONFLICT && !strcmp(names_of(&app, PEOPLE), "a,b,m,z") && app.values[K_AT].num == 0);
    CHECK(type_text(&app, 1, "z") == PURE_OK && app.values[K_AT].num == 3 && !strcmp(view_text(&app, 5), "z"));
    CHECK(type_text(&app, 1, "q") == PURE_NOT_FOUND && app.fault == PURE_FAULT_NOT_FOUND && app.values[K_AT].num == 3);
    CHECK(type_text(&app, 2, "m") == PURE_OK && app.values[K_FOUND].num == 1);
    CHECK(type_text(&app, 2, "c") == PURE_OK && app.values[K_FOUND].num == 0);
    CHECK(press(&app, 4) == PURE_OK && pure_list_get(app.lists[PEOPLE], 3, 1).num == 1);
    CHECK(press(&app, 3) == PURE_OK && !strcmp(names_of(&app, PEOPLE), "a,b,m"));
    CHECK(app.values[K_AT].num == 2 && number_view(&app, 2) == 0 && number_view(&app, 3) == 0);  /* "m": not bob, not before m */
    CHECK(type_text(&app, 1, "b") == PURE_OK && number_view(&app, 2) == 0 && number_view(&app, 3) == 1);
    CHECK(type_text(&app, 0, "bob") == PURE_OK && number_view(&app, 2) == 1 && number_view(&app, 3) == 1);
    /* Bytes order texts: a text before the longer ones it begins, UTF-8 after ASCII, the empty text first. */
    CHECK(type_text(&app, 0, "\xea\xb0\x80") == PURE_OK && type_text(&app, 0, "ab") == PURE_OK);
    CHECK(type_text(&app, 0, "") == PURE_OK && type_text(&app, 0, "") == PURE_CONFLICT);
    CHECK(!strcmp(names_of(&app, PEOPLE), ",a,ab,b,bob,m,\xea\xb0\x80") && app.values[K_AT].num == 0);
    /* Numbers order by value, and -0 is the key 0. */
    CHECK(press(&app, 5) == PURE_OK && press(&app, 6) == PURE_OK);
    CHECK(press(&app, 7) == PURE_CONFLICT && number_view(&app, 4) == 2);
    CHECK(pure_list_get(app.lists[SCORES], 0, 0).num == 0 && !signbit(pure_list_get(app.lists[SCORES], 0, 0).num) &&
          pure_list_get(app.lists[SCORES], 1, 0).num == 2);

    /* Replacing: unkeyed, the list stays as it is and takes appends at its end. */
    CHECK(load(keyed_spec(unkeyed_states, unkeyed_code, LEN(unkeyed_code), unkeyed_handlers, 1), &module_b) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && type_text(&app, 0, "c") == PURE_OK);
    CHECK(!strcmp(names_of(&app, PEOPLE), ",a,ab,b,bob,m,\xea\xb0\x80,c") && app.values[K_AT].num == 7);
    CHECK(place(&app, K_AT, 6) == PURE_OK);                     /* at the Korean name */
    /* Keyed again: put in order, the index following its item. */
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK && !strcmp(names_of(&app, PEOPLE), ",a,ab,b,bob,c,m,\xea\xb0\x80"));
    CHECK(app.values[K_AT].num == 7 && !strcmp(view_text(&app, 5), "\xea\xb0\x80"));
    /* Two items with one key cannot become keyed: the app keeps its module and items. */
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && type_text(&app, 0, "a") == PURE_OK);
    CHECK(pure_app_replace(&app, &module_a) == PURE_CONFLICT && app.module == &module_b && pure_list_count(app.lists[PEOPLE]) == 9);
    pure_app_stop(&app);

    /* Stored: a list that becomes keyed is stored in order, once. */
    char *path = new_store();
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK);
    for (const char *const *word = (const char *const[]){"m", "b", "z", NULL}; *word; ++word)
        CHECK(type_text(&app, 0, *word) == PURE_OK);
    CHECK(place(&app, K_AT, 1) == PURE_OK);
    pure_app_stop(&app);
    for (int round = 0; round < 2; ++round) {
        CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
        CHECK(!strcmp(names_of(&app, PEOPLE), "b,m,z") && app.values[K_AT].num == 0);
        pure_app_stop(&app);
    }
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK && type_text(&app, 0, "m") == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_CONFLICT);
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK && !strcmp(names_of(&app, PEOPLE), "b,m,z,m"));
    pure_app_stop(&app);
    remove_store(path);
    static const char *const words[] = {"a", "b", "ab", "", "\xea\xb0\x80", "zz"};
    for (uint32_t seed = 1; seed <= 3; ++seed)
        stored_equivalence(keyed_spec(keyed_states, keyed_code, LEN(keyed_code), keyed_handlers, LEN(keyed_handlers)),
                           words, LEN(words), seed * 0x9e3779b9u);

    /* What a keyed list and a text comparison may not be. */
    static const O insert[] = {{XF, PEOPLE, 0}, {TK, 0, 0}, {C, 0, 0}, {LI, PEOPLE, 0}};
    static const O set_key[] = {{XL, K_AT, 0}, {TK, 0, 0}, {IS, PEOPLE | K_NAME, 0}};
    static const O find_number[] = {{C, 0, 1}, {FIND, PEOPLE, 0}, {XS, K_AT, 0}};
    static const O find[] = {{TI, 0, 0}, {FIND, PEOPLE, 0}, {XS, K_AT, 0}};
    static const O relation[] = {{TI, 0, 0}, {TI, 0, 0}, {TCMP, PURE_NOT_EQUAL + 1, 0}, {ST, K_FOUND, 0}};
    static const O compare_numbers[] = {{C, 0, 1}, {C, 0, 1}, {TCMP, PURE_EQUAL, 0}, {ST, K_FOUND, 0}};
    static const O has_number[] = {{TI, 0, 0}, {HAS, PEOPLE, 0}, {ST, 0, 0}}; /* a bool is not a number */
    static const T far_key[] = {{"people", 3 | 3 << 8, 0}, {"at", 4, 1}, {"scores", 3, 1}, {"found", 5, 0}};
    static const T keyed_index[] = {{"people", 3, 0}, {"at", 4 | 1 << 8, 1}, {"scores", 3, 1}, {"found", 5, 0}};
    static const T bool_key[] = {{"people", 3, 0}, {"at", 4, 1}, {"scores", 3 | 1 << 8, 2}, {"found", 5, 0}};
    static const struct { const T *states; const O *code; size_t count; const char *reason; } refused[] = {
        {keyed_states, insert, LEN(insert), "insert by position into a keyed list"},
        {keyed_states, set_key, LEN(set_key), "change of a keyed list's key"},
        {keyed_states, find_number, LEN(find_number), "operand type"},
        {unkeyed_states, find, LEN(find), "no such state"},
        {keyed_states, relation, LEN(relation), "no such state"},
        {keyed_states, compare_numbers, LEN(compare_numbers), "operand type"},
        {keyed_states, has_number, LEN(has_number), "operand type"},
        {bool_key, unkeyed_code, LEN(unkeyed_code), "state reference"},  /* a bool is no key */
        {far_key, unkeyed_code, LEN(unkeyed_code), "state reference"},
        {keyed_index, unkeyed_code, LEN(unkeyed_code), "state reference"},
    };
    for (size_t i = 0; i < LEN(refused); ++i) {
        H handler = {1, 0, (uint32_t)refused[i].count};
        if (load(keyed_spec(refused[i].states, refused[i].code, refused[i].count, &handler, 1), &module_b) != PURE_INVALID ||
            !strstr(error, refused[i].reason)) {
            fprintf(stderr, "keyed case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    }
}

/* Damaged keyed modules: whatever loads keeps every keyed list in strict key
 * order and every index on an item. */
static void keyed_mutations(void) {
    static unsigned char valid[65536], bytes[65536];
    size_t size = build(valid, keyed_spec(keyed_states, keyed_code, LEN(keyed_code), keyed_handlers, LEN(keyed_handlers)));
    static const char *const words[] = {"a", "b", "ab", "", "\xea\xb0\x80"};
    uint32_t state = 0x6c8e9cf5u;
    unsigned accepted = 0;
    for (unsigned round = 0; round < 20000; ++round) {
        memcpy(bytes, valid, size);
        for (unsigned f = 0, flips = 1 + next_random(&state) % 3; f < flips; ++f)
            bytes[next_random(&state) % size] ^= (unsigned char)(1u << (next_random(&state) % 8));
        if (pure_module_load(bytes, size, &module_b, error, sizeof(error)) != PURE_OK) continue;
        ++accepted;
        PureApp app;
        if (pure_app_start(&app, &module_b, (PureData){0}) != PURE_OK) continue;
        for (unsigned e = 0; e < 24; ++e) {
            uint32_t input = next_random(&state) % module_b.inputs;
            if (module_b.input[input].binding == PURE_BIND_TEXT) type_text(&app, input, words[next_random(&state) % LEN(words)]);
            else if (module_b.input[input].binding == PURE_BIND_PRESS) press(&app, input);
            for (uint32_t v = 0; v < module_b.views; ++v) {
                double value;
                if (module_b.view_type[v] == PURE_VIEW_TEXT) pure_app_view_text(&app, v, ignore_span, NULL);
                else pure_app_view(&app, v, &value);
            }
            for (uint32_t s = 0; s < module_b.states; ++s) {
                if (module_b.state_type[s] == PURE_STATE_INDEX) {
                    size_t count = pure_list_count(app.lists[module_b.state_ref[s]]);
                    CHECK(app.values[s].num == floor(app.values[s].num) && app.values[s].num >= 0 &&
                          app.values[s].num <= (count ? (double)(count - 1) : 0));
                }
                if (module_b.state_type[s] != PURE_STATE_LIST || !module_b.state_key[s]) continue;
                unsigned key = module_b.state_key[s] - 1u;
                bool text = module_b.record_field_type[module_b.record[module_b.state_ref[s]].first + key] == PURE_RECORD_TEXT;
                for (size_t at = 1; at < pure_list_count(app.lists[s]); ++at) {
                    PureCell a = pure_list_get(app.lists[s], at - 1, key), b = pure_list_get(app.lists[s], at, key);
                    if (!text) { CHECK(a.num < b.num); continue; }
                    size_t shorter = a.size < b.size ? a.size : b.size;
                    int order = shorter ? memcmp(a.text, b.text, shorter) : 0;
                    CHECK(order < 0 || (!order && a.size < b.size));
                }
            }
        }
        pure_app_stop(&app);
    }
    printf("{\"keyed_module_mutations\":20000,\"accepted_after_damage\":%u}\n", accepted);
}

/* ---- Snapshots. Everything an app's states and views show, as text (safe
 * on any thread): a reader of a snapshot must show what the app showed. */
typedef struct { char *text; size_t used, size; } Shown;

static bool show_span(void *context, PureSpan span) {
    Shown *s = context;
    CHECK(s->used + span.size < s->size);
    if (span.size) memcpy(s->text + s->used, span.data, span.size);
    s->used += span.size;
    return true;
}

static void show(Shown *s, const char *format, double value) {
    int n = snprintf(s->text + s->used, s->size - s->used, format, value);
    CHECK(n >= 0 && (size_t)n < s->size - s->used);
    s->used += (size_t)n;
}

static void describe(PureApp *app, Shown *s) {
    const PureModule *m = app->module;
    s->used = 0;
    for (uint32_t i = 0; i < m->states; ++i) {
        if (m->state_type[i] == PURE_STATE_TEXT)
            CHECK(pure_draft_read(app->texts[i], 0, pure_draft_size(app->texts[i]), show_span, s) == PURE_OK);
        else if (m->state_type[i] == PURE_STATE_LIST) {
            const PureRecord *r = &m->record[m->state_ref[i]];
            for (size_t at = 0; at < pure_list_count(app->lists[i]); ++at)
                for (unsigned f = 0; f < r->count; ++f) {
                    PureCell cell = pure_list_get(app->lists[i], at, f);
                    if (m->record_field_type[r->first + f] == PURE_RECORD_TEXT) show_span(s, (PureSpan){cell.text, cell.size});
                    else show(s, "%g", cell.num);
                    show(s, f + 1 < r->count ? "," : ";", 0);
                }
        } else show(s, "%g", app->values[i].num);
        show(s, "|", 0);
    }
    for (uint32_t v = 0; v < m->views; ++v) {
        double value;
        if (m->view_table[v] || m->view_type[v] == PURE_VIEW_LIST) continue;
        if (m->view_type[v] == PURE_VIEW_TEXT) {
            if (pure_app_view_text(app, v, show_span, s) != PURE_OK) show(s, "!", 0);
        } else if (pure_app_view(app, v, &value)) show(s, "%g", value);
        else show(s, "!", 0);
        show(s, "|", 0);
    }
    s->text[s->used] = 0;
}

/* One random event of the keyed app (see keyed), saved as it returns. */
static void keyed_event(PureApp *app, uint32_t *seed) {
    static const char *const names[] = {"a", "b", "ab", "", "\xea\xb0\x80", "zz", "bob", "m", "q", "c"};
    uint32_t input = next_random(seed) % app->module->inputs;
    if (app->module->input[input].binding == PURE_BIND_TEXT) type_text(app, input, names[next_random(seed) % LEN(names)]);
    else press(app, input);
}

/* A snapshot shows the states of the save before it, as they were, however
 * the app goes on (items it changes or drops, a module it switches to, even
 * after it stops and its store closes); a change not saved yet refuses one,
 * and a save that fails is never shown. */
static size_t snapshot_retired, snapshot_reads;

static void snapshots_kept(Spec spec, const Spec *other, void (*event)(PureApp *, uint32_t *), unsigned steps) {
    enum { KEPT = 8, SIZE = 1 << 16 };
    static char texts[KEPT + 2][SIZE];
    char *path = new_store();
    PureStore *store;
    CHECK(load(spec, &module_a) == PURE_OK && pure_store_open(path, &store) == PURE_OK);
    CHECK(!other || load(*other, &module_b) == PURE_OK);
    PureApp app, reader = {0};
    CHECK(pure_app_start(&app, &module_a, pure_store_data(store)) == PURE_OK);
    PureSnapshot *kept[KEPT] = {NULL};
    Shown seen[KEPT], now = {texts[KEPT], 0, SIZE}, shown = {texts[KEPT + 1], 0, SIZE};
    for (unsigned k = 0; k < KEPT; ++k) seen[k] = (Shown){texts[k], 0, SIZE};
    uint32_t seed = 0x51a95u;
    for (unsigned step = 0; step < steps; ++step) {
        /* Late on, another module (the keyed app unkeyed), and back if it can. */
        if (other && (step == steps - 400 || step == steps - 300))
            CHECK(pure_app_replace(&app, app.module == &module_a ? &module_b : &module_a) != PURE_INVALID);
        event(&app, &seed);
        snapshot_retired += app.retired.count;
        PureSnapshot *made = pure_app_snapshot(&app);
        CHECK(made);
        describe(&app, &now);
        pure_app_read(&reader, made);
        describe(&reader, &shown);
        CHECK(!strcmp(now.text, shown.text));
        unsigned slot = next_random(&seed) % KEPT;
        if (kept[slot]) {
            pure_app_read(&reader, kept[slot]);
            describe(&reader, &shown);
            CHECK(!strcmp(seen[slot].text, shown.text));
            pure_snapshot_release(kept[slot]);
        }
        kept[slot] = made;
        memcpy(seen[slot].text, now.text, now.used + 1);
    }
    /* Deferred: an unsaved change refuses a snapshot, and a failed save
     * leaves the one before it true. */
    CHECK(pure_app_defer(&app, true));
    describe(&app, &now);
    PureResult saved = PURE_OK;
    for (unsigned tries = 0; tries < 64 && saved == PURE_OK; ++tries) {
        event(&app, &seed);
        if (!app.open) continue;
        CHECK(!pure_app_snapshot(&app));
        /* Its lists' changes fail before the log has them, the rest before the tree does. */
        fail_stage = tries % 2 ? PURE_AFTER_HEADER : PURE_LOG_BEFORE_WRITE;
        saved = pure_app_save(&app); /* OK when the event changed nothing the stage stores */
        fail_stage = -1;
    }
    CHECK(saved == PURE_STORE_ERROR);
    PureSnapshot *made = pure_app_snapshot(&app);
    CHECK(made);
    pure_app_read(&reader, made);
    describe(&reader, &shown);
    CHECK(!strcmp(now.text, shown.text));
    pure_snapshot_release(made);
    /* The kept ones outlive the app and its store. */
    pure_app_stop(&app);
    pure_store_close(store);
    for (unsigned k = 0; k < KEPT; ++k) {
        pure_app_read(&reader, kept[k]);
        describe(&reader, &shown);
        CHECK(!strcmp(seen[k].text, shown.text));
        pure_snapshot_release(kept[k]);
    }
    pure_app_stop(&reader);
    remove_store(path);
}

/* Readers on two threads take the newest snapshot while the app applies
 * events and makes one after each save: each shows what the app showed. */
typedef struct {
    pthread_mutex_t lock;
    PureSnapshot *newest;
    char *seen;
    bool done;
    unsigned reads;
} Published;

static void *read_newest(void *context) {
    Published *p = context;
    PureApp reader = {0};
    static _Thread_local char a[1 << 16], b[1 << 16];
    Shown expected = {a, 0, sizeof(a)}, shown = {b, 0, sizeof(b)};
    for (bool done = false; !done;) {
        pthread_mutex_lock(&p->lock);
        PureSnapshot *s = p->newest;
        if (s) {
            pure_snapshot_hold(s);
            strcpy(expected.text, p->seen);
        }
        done = p->done;
        pthread_mutex_unlock(&p->lock);
        if (!s) continue;
        pure_app_read(&reader, s);
        describe(&reader, &shown);
        CHECK(!strcmp(expected.text, shown.text));
        pure_snapshot_release(s);
        __atomic_add_fetch(&p->reads, 1, __ATOMIC_RELAXED);
    }
    pure_app_stop(&reader);
    return NULL;
}

static void snapshots_read(Spec spec, void (*event)(PureApp *, uint32_t *), unsigned steps) {
    static char seen[1 << 16], now[1 << 16];
    char *path = new_store();
    PureStore *store;
    CHECK(load(spec, &module_a) == PURE_OK && pure_store_open(path, &store) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_store_data(store)) == PURE_OK);
    Published p = {.lock = PTHREAD_MUTEX_INITIALIZER, .seen = seen};
    pthread_t readers[2];
    for (unsigned r = 0; r < 2; ++r) CHECK(pthread_create(&readers[r], NULL, read_newest, &p) == 0);
    Shown shown = {now, 0, sizeof(now)};
    uint32_t seed = 0x7eadu;
    for (unsigned step = 0; step < steps; ++step) {
        event(&app, &seed);
        PureSnapshot *made = pure_app_snapshot(&app);
        CHECK(made);
        describe(&app, &shown);
        pthread_mutex_lock(&p.lock);
        PureSnapshot *old = p.newest;
        p.newest = made;
        memcpy(seen, shown.text, shown.used + 1);
        pthread_mutex_unlock(&p.lock);
        pure_snapshot_release(old);
    }
    pthread_mutex_lock(&p.lock);
    p.done = true;
    pthread_mutex_unlock(&p.lock);
    for (unsigned r = 0; r < 2; ++r) CHECK(pthread_join(readers[r], NULL) == 0);
    CHECK(p.reads > steps / 4);
    snapshot_reads += p.reads;
    pure_snapshot_release(p.newest);
    pure_app_stop(&app);
    pure_store_close(store);
    remove_store(path);
}

/* A snapshot held while the app goes on for long keeps the states as they
 * were then, and nothing the app makes and lets go after it: holding one
 * costs the states of its time, however many events and snapshots follow
 * (it held them all before, each snapshot holding the next). */
static size_t snapshot_held_growth;

static void snapshot_held(Spec spec, void (*event)(PureApp *, uint32_t *)) {
    static char was[1 << 16], shown_text[1 << 16];
    char *path = new_store();
    PureStore *store;
    CHECK(load(spec, &module_a) == PURE_OK && pure_store_open(path, &store) == PURE_OK);
    PureApp app, reader = {0};
    CHECK(pure_app_start(&app, &module_a, pure_store_data(store)) == PURE_OK);
    uint32_t seed = 0x401du;
    for (unsigned step = 0; step < 200; ++step) event(&app, &seed);
    PureSnapshot *held = pure_app_snapshot(&app);
    CHECK(held);
    Shown before = {was, 0, sizeof(was)}, shown = {shown_text, 0, sizeof(shown_text)};
    describe(&app, &before);
#ifdef __GLIBC__
    size_t used[3] = {0, 0, 0};
#endif
    for (unsigned half = 0; half < 2; ++half) {
#ifdef __GLIBC__
        used[half] = mallinfo2().uordblks;
#endif
        for (unsigned step = 0; step < 20000; ++step) {
            event(&app, &seed);
            pure_snapshot_release(pure_app_snapshot(&app));
        }
    }
#ifdef __GLIBC__
    used[2] = mallinfo2().uordblks;
    /* The first half may make the app's own copies of what the held one shares; the second makes none to keep. */
    snapshot_held_growth = used[2] > used[1] ? used[2] - used[1] : 0;
    CHECK(snapshot_held_growth < 256 * 1024);
#endif
    pure_app_read(&reader, held);
    describe(&reader, &shown);
    CHECK(!strcmp(before.text, shown.text));
    pure_snapshot_release(held);
    pure_app_stop(&reader);
    pure_app_stop(&app);
    pure_store_close(store);
    remove_store(path);
}

static void crash_event(PureApp *app, uint32_t *seed) {
    (void)seed;
    CHECK(press(app, 0) == PURE_OK);
}

static void snapshots(void) {
    Spec keyed = keyed_spec(keyed_states, keyed_code, LEN(keyed_code), keyed_handlers, LEN(keyed_handlers));
    Spec crashing = {crash_nums, 1, crash_inputs, 1, NULL, 0, crash_handlers, 1, crash_code, LEN(crash_code), NULL, 0,
                     crash_states, 4, crash_constants, 2, NULL, 0, crash_records, 1, NULL, 0};
    Spec unkeyed = keyed_spec(unkeyed_states, unkeyed_code, LEN(unkeyed_code), unkeyed_handlers, 1);
    snapshots_kept(keyed, &unkeyed, keyed_event, 3000);
    snapshots_kept(crashing, NULL, crash_event, 300);
    snapshots_read(keyed, keyed_event, 3000);
    snapshot_held(keyed, keyed_event);
    snapshots_read(crashing, crash_event, 300);
    /* Without stored states (texts only in memory) there is no snapshot. */
    CHECK(load(crashing, &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && !pure_app_snapshot(&app));
    pure_app_stop(&app);
    CHECK(snapshot_retired > 100);
    printf("{\"snapshots\":6600,\"items_retired\":%zu,\"reads_on_threads\":%zu,\"held_growth_bytes\":%zu}\n",
           snapshot_retired, snapshot_reads, snapshot_held_growth);
}

/* A message of a text, a number, bytes and a u32, in that order: the prefix
 * holds the text's length, the number and the u32; the text's bytes come
 * first after it and the bytes (the last variable field) take the rest. A
 * length past the payload, a text that is not UTF-8 or a number that is not
 * finite fails the message. */
enum { TSET = PURE_OP_TEXT_SET };
static void message_fields(void) {
    static const S nums[] = {{"n", 0}};
    static const T texts[] = {{"title", 1, 0}};
    static const char *const constants[] = {""};
    static const F fields[] = {{"title", PURE_FIELD_TEXT}, {"points", PURE_FIELD_NUMBER}, {"note", PURE_FIELD_BYTES},
                               {"count", PURE_FIELD_U32}};
    static const I inputs[] = {{"post", NULL, PURE_KIND_MESSAGE, fields, 4}};
    static const O code[] = {{FIELD, 1, 0}, {FIELD, 3, 0}, {ADD, 0, 0}, {ST, 0, 0}, {FIELD, 0, 0}, {TSET, 1, 0},
                             {FIELD, 2, 0}, {REPLY, 0, 0}};
    static const H handlers[] = {{1, 0, 8}};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, handlers, 1, code, LEN(code), NULL, 0, texts, 1, constants, 1, NULL, 0,
                 NULL, 0, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(module_a.input[0].prefix == 16 && module_a.field[0].offset == 0 && module_a.field[1].offset == 4 &&
          module_a.field[2].offset == PURE_FIELD_REST && module_a.field[3].offset == 12);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    unsigned char payload[64];
    /* title "가나" (6 bytes), points 2.5, count 3, then the title's bytes and note "xyz". */
    size_t size = 0;
    uint32_t title_size = 6, count = 3;
    double points = 2.5;
    memcpy(payload, &title_size, 4);
    memcpy(payload + 4, &points, 8);
    memcpy(payload + 12, &count, 4);
    memcpy(payload + 16, "\xea\xb0\x80\xeb\x82\x98" "xyz", 9);
    size = 25;
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, size}) == PURE_OK);
    CHECK(app.values[0].num == 5.5 && !strcmp(state_text(&app, 1), "\xea\xb0\x80\xeb\x82\x98") && replied(&app, "xyz"));
    pure_app_finish(&app);
    /* Empty variable fields. */
    title_size = 0;
    memcpy(payload, &title_size, 4);
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, 16}) == PURE_OK && !*state_text(&app, 1) && replied(&app, ""));
    pure_app_finish(&app);
    /* A title longer than what is there, a title that is not UTF-8, a number that is not finite, a short prefix. */
    title_size = 10;
    memcpy(payload, &title_size, 4);
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, 25}) == PURE_LIMIT && app.fault == PURE_FAULT_LIMIT);
    title_size = 2;
    memcpy(payload, &title_size, 4);
    memcpy(payload + 16, "\xff\xfe", 2);
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, 18}) == PURE_INVALID && app.fault == PURE_FAULT_ENCODING);
    title_size = 0;
    points = NAN;
    memcpy(payload, &title_size, 4);
    memcpy(payload + 4, &points, 8);
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, 16}) == PURE_INVALID && app.fault == PURE_FAULT_NON_FINITE);
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, 15}) == PURE_LIMIT);
    CHECK(app.values[0].num == 5.5 && !*state_text(&app, 1)); /* failed messages changed nothing */
    pure_app_stop(&app);
    /* A text field is text and a bytes field bytes. */
    static const O text_as_bytes[] = {{FIELD, 0, 0}, {LEN_, 0, 0}, {ST, 0, 0}};
    static const O bytes_as_text[] = {{FIELD, 2, 0}, {TSET, 1, 0}};
    static const H three[] = {{1, 0, 3}}, two[] = {{1, 0, 2}};
    Spec bad = spec;
    bad.o = text_as_bytes; bad.no = 3; bad.h = three;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    bad.o = bytes_as_text; bad.no = 2; bad.h = two;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));

    /* Placed by the host: the variable fields wherever they are in the
     * payload (here a JSON body after the prefix), in any order; the
     * prefix's lengths are not read. */
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    static const char body[] = "{\"note\":\"xyz\",\"title\":\"\xea\xb0\x80\xeb\x82\x98\"}";
    points = 2.5;
    title_size = 999;
    memcpy(payload, &title_size, 4);
    memcpy(payload + 4, &points, 8);
    memcpy(payload + 12, &count, 4);
    memcpy(payload + 16, body, sizeof(body) - 1);
    size = 16 + sizeof(body) - 1;
    uint32_t placed[8] = {16 + 23, 6, 0, 0, 16 + 9, 3, 0, 0};
    CHECK(pure_app_message_fields(&app, 0, (PureSpan){payload, size}, placed) == PURE_OK);
    CHECK(app.values[0].num == 5.5 && !strcmp(state_text(&app, 1), "\xea\xb0\x80\xeb\x82\x98") && replied(&app, "xyz"));
    pure_app_finish(&app);
    /* A field that starts or ends past the payload, or a title that is not UTF-8 there. */
    placed[0] = (uint32_t)size + 1;
    CHECK(pure_app_message_fields(&app, 0, (PureSpan){payload, size}, placed) == PURE_LIMIT);
    placed[0] = (uint32_t)size - 2;
    placed[1] = 3;
    CHECK(pure_app_message_fields(&app, 0, (PureSpan){payload, size}, placed) == PURE_LIMIT);
    placed[0] = 16 + 24;
    placed[1] = 2;
    CHECK(pure_app_message_fields(&app, 0, (PureSpan){payload, size}, placed) == PURE_INVALID &&
          app.fault == PURE_FAULT_ENCODING);
    CHECK(app.values[0].num == 5.5);
    pure_app_stop(&app);

    /* Fields in groups: a name is a path of identifiers (user.name), and
     * never both a field and a group. */
    static const F grouped[] = {{"user.name", PURE_FIELD_TEXT}, {"user.age", PURE_FIELD_U32}, {"plan", PURE_FIELD_TEXT}};
    static const I grouped_inputs[] = {{"post", NULL, PURE_KIND_MESSAGE, grouped, 3}};
    static const O grouped_code[] = {{FIELD, 1, 0}, {ST, 0, 0}, {FIELD, 0, 0}, {TSET, 1, 0}};
    static const H grouped_handlers[] = {{1, 0, 4}};
    Spec groups = spec;
    groups.in = grouped_inputs; groups.o = grouped_code; groups.no = LEN(grouped_code); groups.h = grouped_handlers;
    CHECK(load(groups, &module_b) == PURE_OK && !strcmp(module_b.field[0].name, "user.name"));
    static const char *const refused_paths[] = {"user..name", ".user", "user.", "user.1st", "user name"};
    for (size_t i = 0; i < LEN(refused_paths); ++i) {
        F renamed[3] = {grouped[0], grouped[1], grouped[2]};
        renamed[0].name = refused_paths[i];
        I renamed_inputs[1] = {{"post", NULL, PURE_KIND_MESSAGE, renamed, 3}};
        groups.in = renamed_inputs;
        CHECK(load(groups, &module_b) == PURE_INVALID && strstr(error, "message field"));
    }
    F both[3] = {{"user", PURE_FIELD_TEXT}, grouped[1], grouped[2]};
    I both_inputs[1] = {{"post", NULL, PURE_KIND_MESSAGE, both, 3}};
    groups.in = both_inputs;
    CHECK(load(groups, &module_b) == PURE_INVALID && strstr(error, "field and group"));
}

/* ---- Connections between apps (docs/research/078-app-connections.md): a
 * send is part of its event and is seen once saved; a receiver applies each
 * numbered message once, counts a refused one as heard, and forgets what a
 * failed save undid. */
enum { SEND = PURE_OP_SEND };
typedef struct { uint32_t output; uint64_t seq; unsigned char payload[64]; size_t size; } Sent;
typedef struct { Sent items[16]; size_t count; } Outbox;
typedef struct { size_t count; uint64_t first, last; } Tally;

static bool tally_sent(void *context, uint32_t output, uint64_t seq, PureSpan payload) {
    (void)output, (void)payload;
    Tally *t = context;
    if (!t->count++) t->first = seq;
    t->last = seq;
    return true;
}

static bool collect_sent(void *context, uint32_t output, uint64_t seq, PureSpan payload) {
    Outbox *o = context;
    CHECK(o->count < 16 && payload.size <= 64);
    Sent *s = &o->items[o->count++];
    *s = (Sent){output, seq, {0}, payload.size};
    memcpy(s->payload, payload.data, payload.size);
    return true;
}

static Outbox outbox_of(const PureApp *app) {
    Outbox o = {.count = 0};
    pure_app_outbox(app, collect_sent, &o);
    return o;
}

/* buy/fail {item: text, count: u32}: the count at 0, then the item. */
static PureResult buy(PureApp *app, uint32_t input, const char *item, uint32_t count) {
    unsigned char payload[64];
    size_t length = strlen(item);
    memcpy(payload, &count, 4);
    memcpy(payload + 4, item, length);
    PureResult result = pure_app_message(app, input, (PureSpan){payload, 4 + length});
    pure_app_finish(app);
    return result;
}

/* order {item: text, count: u32, total: number}: count, total, then item. */
static PureResult deliver(PureApp *app, const char *source, uint64_t seq, const char *item, uint32_t count) {
    unsigned char payload[64];
    size_t length = strlen(item);
    double total = 0;
    memcpy(payload, &count, 4);
    memcpy(payload + 4, &total, 8);
    memcpy(payload + 12, item, length);
    PureResult result = pure_app_deliver(app, 0, source, seq, (PureSpan){payload, 12 + length}, NULL);
    pure_app_finish(app);
    return result;
}

static void links(void) {
    static const S sender_nums[] = {{"n", 0}};
    static const F order_fields[] = {{"item", PURE_FIELD_TEXT}, {"count", PURE_FIELD_U32}};
    static const F ordered_fields[] = {{"item", PURE_FIELD_TEXT}, {"count", PURE_FIELD_U32}, {"total", PURE_FIELD_NUMBER}};
    static const I sender_inputs[] = {{"buy", NULL, PURE_KIND_MESSAGE, order_fields, 2},
                                      {"fail", NULL, PURE_KIND_MESSAGE, order_fields, 2},
                                      {"ordered", NULL, PURE_KIND_OUTPUT, ordered_fields, 3}};
    static const O sender_code[] = {{L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, {FIELD, 0, 0}, {FIELD, 1, 0},
                                    {L, 0, 0}, {SEND, 2, 0},                                           /* buy */
                                    {FIELD, 0, 0}, {FIELD, 1, 0}, {C, 0, 0}, {SEND, 2, 0}, {C, 1, 0}, {REQ, 0, 0}}; /* fail */
    static const H sender_handlers[] = {{1, 0, 8}, {3, 8, 6}};
    Spec sender = {sender_nums, 1, sender_inputs, 3, NULL, 0, sender_handlers, 2, sender_code, LEN(sender_code),
                   NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    static const S receiver_nums[] = {{"stock", 0}};
    static const T receiver_texts[] = {{"last", 1, 0}};
    static const char *const receiver_constants[] = {""};
    static const I receiver_inputs[] = {{"order", NULL, PURE_KIND_MESSAGE, ordered_fields, 3}};
    static const O receiver_code[] = {{FIELD, 1, 0}, {L, 0, 0}, {ADD, 0, 0}, {ST, 0, 0}, {FIELD, 0, 0}, {TSET, 1, 0},
                                      {FIELD, 1, 0}, {C, 0, 100}, {LT, 0, 0}, {REQ, 0, 0}}; /* refuses 100 or more */
    static const H receiver_handlers[] = {{1, 0, 10}};
    Spec receiver = {receiver_nums, 1, receiver_inputs, 1, NULL, 0, receiver_handlers, 1, receiver_code,
                     LEN(receiver_code), NULL, 0, receiver_texts, 1, receiver_constants, 1, NULL, 0, NULL, 0, NULL, 0};
    if (load(sender, &module_a) != PURE_OK || load(receiver, &module_b) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(module_a.input[2].prefix == 12);

    /* In memory: a send is its event's; the receiver applies it once per source. */
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    CHECK(buy(&a, 0, "pen", 2) == PURE_OK && buy(&a, 1, "ink", 3) == PURE_LIMIT);
    Outbox o = outbox_of(&a);
    CHECK(o.count == 1 && o.items[0].output == 2 && o.items[0].seq == 1 && o.items[0].size == 15 && a.values[0].num == 1);
    PureSpan sent = {o.items[0].payload, o.items[0].size};
    CHECK(pure_app_deliver(&b, 0, "orders.ordered", 1, sent, NULL) == PURE_OK && !b.duplicate && b.values[0].num == 2 &&
          !strcmp(state_text(&b, 1), "pen"));
    pure_app_finish(&b);
    CHECK(pure_app_deliver(&b, 0, "orders.ordered", 1, sent, NULL) == PURE_OK && b.duplicate && b.values[0].num == 2);
    CHECK(deliver(&b, "other", 1, "cup", 5) == PURE_OK && !b.duplicate && b.values[0].num == 7);
    CHECK(deliver(&b, "orders.ordered", 3, "hat", 1) == PURE_OK && b.values[0].num == 8); /* numbers may skip */
    CHECK(deliver(&b, "orders.ordered", 2, "old", 1) == PURE_OK && b.duplicate && b.values[0].num == 8);
    /* Refused (count 100): delivered all the same, never applied again. */
    CHECK(deliver(&b, "other", 2, "big", 100) == PURE_LIMIT && b.values[0].num == 7 + 1);
    CHECK(deliver(&b, "other", 2, "big", 1) == PURE_OK && b.duplicate && b.values[0].num == 8);
    /* Bad deliveries change nothing. */
    CHECK(deliver(&b, "", 4, "x", 1) == PURE_INVALID && deliver(&b, "a b", 4, "x", 1) == PURE_INVALID);
    CHECK(deliver(&b, "other", 0, "x", 1) == PURE_INVALID && pure_app_deliver(&a, 2, "s", 1, sent, NULL) == PURE_INVALID);
    CHECK(pure_app_message(&a, 2, sent) == PURE_INVALID);
    /* Trimmed, a send is gone at once for the host and from the store at the next save. */
    pure_app_trim(&a, 2, 1);
    CHECK(outbox_of(&a).count == 0 && pure_app_save(&a) == PURE_OK && pure_list_count(a.outbox) == 0);
    CHECK(buy(&a, 0, "cap", 1) == PURE_OK && outbox_of(&a).items[0].seq == 2);
    pure_app_stop(&a);
    pure_app_stop(&b);

    /* Stored: sends and heard numbers survive restarts; a deferred burst's sends
     * appear with its save, and a failed save takes them and their numbers back. */
    char path_a[64], path_b[64];
    snprintf(path_a, sizeof(path_a), "%s", new_store());
    snprintf(path_b, sizeof(path_b), "%s", new_store());
    CHECK(pure_app_start(&a, &module_a, pure_tree_data(path_a)) == PURE_OK);
    CHECK(pure_app_start(&b, &module_b, pure_tree_data(path_b)) == PURE_OK);
    CHECK(buy(&a, 0, "pen", 2) == PURE_OK && buy(&a, 0, "ink", 3) == PURE_OK);
    pure_app_stop(&a);
    CHECK(pure_app_start(&a, &module_a, pure_tree_data(path_a)) == PURE_OK);
    o = outbox_of(&a);
    CHECK(o.count == 2 && o.items[0].seq == 1 && o.items[1].seq == 2 && a.values[0].num == 2);
    CHECK(pure_app_defer(&a, true));
    for (int i = 0; i < 3; ++i) CHECK(buy(&a, 0, "box", 1) == PURE_OK);
    CHECK(outbox_of(&a).count == 2 && pure_app_save(&a) == PURE_OK);
    o = outbox_of(&a);
    CHECK(o.count == 5 && o.items[4].seq == 5);
    CHECK(buy(&a, 0, "lost", 1) == PURE_OK);
    pure_app_trim(&a, 2, 3);
    fail_stage = PURE_AFTER_HEADER;
    CHECK(pure_app_save(&a) == PURE_STORE_ERROR);
    fail_stage = -1;
    o = outbox_of(&a);
    CHECK(o.count == 5 && o.items[0].seq == 1 && a.values[0].num == 5);         /* the trim and the send undone */
    CHECK(buy(&a, 0, "next", 1) == PURE_OK && pure_app_save(&a) == PURE_OK);
    o = outbox_of(&a);
    CHECK(o.count == 6 && o.items[5].seq == 6);                              /* numbered on from 5 */
    pure_app_trim(&a, 2, 4);
    CHECK(pure_app_save(&a) == PURE_OK);
    pure_app_stop(&a);
    CHECK(pure_app_start(&a, &module_a, pure_tree_data(path_a)) == PURE_OK);
    o = outbox_of(&a);
    CHECK(o.count == 2 && o.items[0].seq == 5 && o.items[1].seq == 6);
    /* The receiver: heard numbers stay heard after a restart; a refused one too. */
    CHECK(deliver(&b, "orders.ordered", 1, "pen", 2) == PURE_OK && deliver(&b, "x", 1, "big", 100) == PURE_LIMIT);
    pure_app_stop(&b);
    CHECK(pure_app_start(&b, &module_b, pure_tree_data(path_b)) == PURE_OK && b.values[0].num == 2);
    CHECK(deliver(&b, "orders.ordered", 1, "pen", 2) == PURE_OK && b.duplicate && b.values[0].num == 2);
    CHECK(deliver(&b, "x", 1, "big", 1) == PURE_OK && b.duplicate);
    /* A save that fails forgets what it heard. */
    CHECK(pure_app_defer(&b, true) && deliver(&b, "orders.ordered", 2, "ink", 3) == PURE_OK && b.values[0].num == 5);
    fail_stage = PURE_AFTER_HEADER;
    CHECK(pure_app_save(&b) == PURE_STORE_ERROR && b.values[0].num == 2);
    fail_stage = -1;
    CHECK(deliver(&b, "orders.ordered", 2, "ink", 3) == PURE_OK && !b.duplicate && b.values[0].num == 5);
    CHECK(pure_app_save(&b) == PURE_OK);
    pure_app_stop(&b);
    /* Links stored before the heard list kept its numbers: a start moves them
     * there (the larger number of a source wins) and stores the links without. */
    PureDraft *stored_links;
    int64_t revision;
    unsigned char old_links[64] = "PLK1";
    size_t at = 5;
    old_links[4] = 0; /* no outputs */
    old_links[at++] = 2, old_links[at++] = 0;
    const char *old_sources[] = {"legacy", "orders.ordered"};
    uint64_t old_numbers[] = {5, 1};
    for (unsigned k = 0; k < 2; ++k) {
        old_links[at++] = (unsigned char)strlen(old_sources[k]);
        memcpy(old_links + at, old_sources[k], strlen(old_sources[k]));
        at += strlen(old_sources[k]);
        for (unsigned i = 0; i < 8; ++i) old_links[at++] = (unsigned char)(old_numbers[k] >> (8 * i));
    }
    CHECK(pure_state_open(path_b, "links", &stored_links) == PURE_OK);
    CHECK(pure_draft_splice(stored_links, 0, pure_draft_size(stored_links), (PureSpan){old_links, at}) == PURE_OK);
    CHECK(pure_draft_commit(stored_links, &revision) == PURE_OK);
    pure_draft_close(stored_links);
    CHECK(pure_app_start(&b, &module_b, pure_tree_data(path_b)) == PURE_OK);
    CHECK(pure_app_heard(&b, "legacy") == 5 && pure_app_heard(&b, "orders.ordered") == 2 && pure_app_heard(&b, "x") == 1);
    CHECK(deliver(&b, "legacy", 5, "old", 1) == PURE_OK && b.duplicate && deliver(&b, "legacy", 6, "new", 1) == PURE_OK && !b.duplicate);
    pure_app_stop(&b);
    CHECK(pure_state_open(path_b, "links", &stored_links) == PURE_OK && !memcmp(read_state(stored_links), "PLK4", 4));
    pure_draft_close(stored_links);
    /* Links stored before the outbox list kept the sends: a start moves them
     * to it; numbering goes on from the output's last number. */
    char path_c[64];
    PureApp c;
    snprintf(path_c, sizeof(path_c), "%s", new_store());
    unsigned char sends[128] = "PLK2";
    at = 5;
    sends[4] = 1; /* one output: ordered {item, count, total} */
    sends[at++] = 7;
    memcpy(sends + at, "ordered", 7);
    at += 7;
    sends[at++] = 3, sends[at++] = PURE_FIELD_TEXT, sends[at++] = PURE_FIELD_U32, sends[at++] = PURE_FIELD_NUMBER;
    for (unsigned i = 0; i < 8; ++i) sends[at++] = i ? 0 : 2; /* its last number */
    for (unsigned k = 1; k <= 2; ++k) {
        sends[at++] = 0;
        for (unsigned i = 0; i < 8; ++i) sends[at++] = i ? 0 : (unsigned char)k;
        for (unsigned i = 0; i < 4; ++i) sends[at++] = i ? 0 : 4;
        memcpy(sends + at, "abcd", 4);
        at += 4;
    }
    CHECK(pure_state_open(path_c, "links", &stored_links) == PURE_OK);
    CHECK(pure_draft_splice(stored_links, 0, pure_draft_size(stored_links), (PureSpan){sends, at}) == PURE_OK);
    CHECK(pure_draft_commit(stored_links, &revision) == PURE_OK);
    pure_draft_close(stored_links);
    CHECK(pure_app_start(&c, &module_a, pure_tree_data(path_c)) == PURE_OK);
    o = outbox_of(&c);
    CHECK(o.count == 2 && o.items[0].output == 2 && o.items[0].seq == 1 && o.items[1].seq == 2 && o.items[1].size == 4 &&
          !memcmp(o.items[1].payload, "abcd", 4));
    CHECK(buy(&c, 0, "next", 1) == PURE_OK && outbox_of(&c).items[2].seq == 3);
    pure_app_stop(&c);
    CHECK(pure_state_open(path_c, "links", &stored_links) == PURE_OK && !memcmp(read_state(stored_links), "PLK4", 4));
    pure_draft_close(stored_links);
    /* A large outbox costs a save only its changes: the links stay small, the
     * sends and trims come back after a start. */
    CHECK(pure_app_start(&c, &module_a, pure_tree_data(path_c)) == PURE_OK && pure_list_count(c.outbox) == 3);
    CHECK(pure_app_defer(&c, true));
    for (unsigned k = 0; k < 20000; ++k) {
        CHECK(buy(&c, 0, "many", 1) == PURE_OK);
        if (k % 1000 == 999) CHECK(pure_app_save(&c) == PURE_OK);
    }
    CHECK(pure_state_open(path_c, "links", &stored_links) == PURE_OK && pure_draft_size(stored_links) < 256);
    pure_draft_close(stored_links);
    pure_app_trim(&c, 2, 15000);
    CHECK(pure_list_count(c.outbox) == 20003 - 15000 && pure_app_save(&c) == PURE_OK);
    pure_app_stop(&c);
    CHECK(pure_app_start(&c, &module_a, pure_tree_data(path_c)) == PURE_OK);
    Tally tally = {0};
    pure_app_outbox(&c, tally_sent, &tally);
    CHECK(tally.count == 5003 && tally.first == 15001 && tally.last == 20003);
    pure_app_stop(&c);
    remove_store(path_c);
    /* Numbers heard from more sources than two bytes count stay heard across
     * a start; a save logs only the numbers it changed, and the heard list's
     * image is written again once they outgrow it (from a snapshot: through a
     * store handle). */
    PureStore *store;
    CHECK(pure_store_open(path_b, &store) == PURE_OK);
    CHECK(pure_app_start(&b, &module_b, pure_store_data(store)) == PURE_OK && pure_app_heard(&b, "legacy") == 6);
    unsigned long checkpoints = pure_save_test_checkpoints;
    for (unsigned k = 0; k < 400; ++k) CHECK(deliver(&b, "s1", 1 + k, "more", 1) == PURE_OK);
    CHECK(pure_save_test_checkpoints > checkpoints && pure_app_heard(&b, "s1") == 400);
    CHECK(pure_app_defer(&b, true));
    char many[16];
    for (unsigned k = 0; k < 70000; ++k) {
        snprintf(many, sizeof(many), "s%u", k);
        CHECK(deliver(&b, many, 400 + k % 3, "one", 1) == PURE_OK && b.duplicate == (k == 1 && k % 3 == 0));
        if (k % 5000 == 4999) CHECK(pure_app_save(&b) == PURE_OK);
    }
    CHECK(pure_app_save(&b) == PURE_OK);
    pure_app_stop(&b);
    CHECK(pure_app_start(&b, &module_b, pure_store_data(store)) == PURE_OK && pure_list_count(b.heard) == 70003);
    CHECK(pure_app_heard(&b, "s0") == 400 && pure_app_heard(&b, "s1") == 401 && pure_app_heard(&b, "s65537") == 402);
    CHECK(deliver(&b, "s65537", 402, "again", 1) == PURE_OK && b.duplicate);
    pure_app_stop(&b);
    pure_store_close(store);

    /* Replacing: a module without the output is refused while sends are left
     * on it; once they are trimmed it replaces, and the output's number is
     * kept for a module that has it again. */
    static const I plain_inputs[] = {{"buy", NULL, PURE_KIND_MESSAGE, order_fields, 2}};
    static const O plain_code[] = {{L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}};
    static const H plain_handlers[] = {{1, 0, 4}};
    Spec plain = {sender_nums, 1, plain_inputs, 1, NULL, 0, plain_handlers, 1, plain_code, LEN(plain_code),
                  NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(plain, &module_b) == PURE_OK);
    CHECK(pure_app_replace(&a, &module_b) == PURE_CONFLICT && a.module == &module_a);
    pure_app_trim(&a, 2, 6);
    CHECK(pure_app_save(&a) == PURE_OK && pure_app_replace(&a, &module_b) == PURE_OK);
    CHECK(buy(&a, 0, "plain", 1) == PURE_OK && pure_app_save(&a) == PURE_OK);
    pure_app_stop(&a);
    CHECK(pure_app_start(&a, &module_b, pure_tree_data(path_a)) == PURE_OK); /* the number kept in the store */
    CHECK(pure_app_replace(&a, &module_a) == PURE_OK && buy(&a, 0, "back", 1) == PURE_OK && pure_app_save(&a) == PURE_OK);
    o = outbox_of(&a);
    CHECK(o.count == 1 && o.items[0].seq == 7);
    /* A stored send whose output the module lacks refuses the start. */
    pure_app_stop(&a);
    CHECK(pure_app_start(&a, &module_b, pure_tree_data(path_a)) == PURE_CONFLICT);
    remove_store(path_a);
    remove_store(path_b);

    /* A process that dies at each commit stage leaves an event and its send
     * together or neither, and a delivery and its effect together or neither. */
    snprintf(path_a, sizeof(path_a), "%s", new_store());
    snprintf(path_b, sizeof(path_b), "%s", new_store());
    CHECK(load(receiver, &module_b) == PURE_OK);
    uint64_t heard = 0;
    size_t kept[2] = {0, 0}; /* sends and deliveries a death left in place */
    for (int round = 0; round < 2; ++round)
    for (int stage = PURE_AFTER_HEADER; stage <= PURE_BEFORE_DIR_SYNC; ++stage) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            PureApp doomed, taker;
            if (pure_app_start(&doomed, &module_a, pure_tree_data(path_a)) != PURE_OK ||
                pure_app_start(&taker, &module_b, pure_tree_data(path_b)) != PURE_OK) _exit(1);
            crash = 1;
            fail_stage = stage;
            if (round) buy(&doomed, 0, "crash", 1);
            else deliver(&taker, "orders.ordered", heard + 1, "crash", 1);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
        CHECK(pure_app_start(&a, &module_a, pure_tree_data(path_a)) == PURE_OK);
        CHECK(pure_app_start(&b, &module_b, pure_tree_data(path_b)) == PURE_OK);
        o = outbox_of(&a);
        CHECK(o.count == (size_t)a.values[0].num && (!o.count || o.items[o.count - 1].seq == o.count));
        heard = pure_app_heard(&b, "orders.ordered");
        CHECK(b.values[0].num == (double)heard);
        kept[0] = (size_t)heard;
        kept[1] = o.count;
        pure_app_stop(&a);
        pure_app_stop(&b);
    }
    CHECK(kept[0] == 1 && kept[1] == 1); /* only a death after the head was written keeps it */
    remove_store(path_a);
    remove_store(path_b);

    /* What an output and SEND may not be. */
    const struct { const O *code; size_t count; const char *reason; } refused[] = {
        {(const O[]){{FIELD, 1, 0}, {FIELD, 0, 0}, {L, 0, 0}, {SEND, 2, 0}}, 4, "operand type"},
        {(const O[]){{FIELD, 0, 0}, {FIELD, 1, 0}, {L, 0, 0}, {SEND, 1, 0}}, 4, "no such state"},
        {(const O[]){{FIELD, 0, 0}, {FIELD, 1, 0}, {SEND, 2, 0}}, 3, "stack underflow"},
    };
    for (size_t i = 0; i < LEN(refused); ++i) {
        Spec bad = sender;
        H handler = {1, 0, (uint32_t)refused[i].count};
        bad.o = refused[i].code; bad.no = refused[i].count; bad.h = &handler; bad.nh = 1;
        if (load(bad, &module_b) != PURE_INVALID || !strstr(error, refused[i].reason)) {
            fprintf(stderr, "links case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    }
    H on_output[] = {{1, 0, 8}, {5, 8, 6}};
    Spec bad = sender;
    bad.h = on_output;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "handler event"));
}

/* The app's memory budget (docs/design/013-memory-budget.md): an event that
 * would leave the states over it and holding more is refused and changes
 * nothing; one that frees them goes on; sends waiting for their receivers
 * count, so a full outbox refuses more until some are trimmed; a delivery
 * refused so is not heard, and comes again; an answer has its send's room. */
/* ---- Work budgets (docs/design/017) ------------------------------------
 * An event, or one evaluation of a view, runs at most the app's work
 * budget, counted as written as it begins: a block's length, and a fold's or
 * a walk's block length for every item of its list. Past it an event fails
 * with work and changes nothing; a view, a cell or a table's rows have no
 * value, and pure_app_view_fault says why. (lane_folds checks that a planned
 * fold counts what the same fold run item by item counts.) */
static void work_budget(void) {
    CHECK(!strcmp(pure_fault_name(PURE_FAULT_WORK), "work"));
    /* The shop: restock runs 3 instructions; clean 23, and its walk's 22 for each item stocked. */
    CHECK(load(walk_spec(walk_code, LEN(walk_code), walk_inputs, 3, walk_handlers, 3, walk_lists, NULL, 0), &module_a) == PURE_OK);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    pure_app_work(&app, UINT64_MAX); /* counted, never past it */
    unsigned char payload[8];
    for (uint32_t item = 0; item < 5; ++item) {
        put32(put32(payload, item), 2);
        CHECK(pure_app_message(&app, 2, (PureSpan){payload, 8}) == PURE_OK && app.work == 3);
    }
    pure_app_work(&app, 23 + 22 * 5 - 1);
    CHECK(press(&app, 1) == PURE_LIMIT && app.fault == PURE_FAULT_WORK);
    for (size_t i = 0; i < 5; ++i) CHECK(pure_list_get(app.lists[W_STOCK], i, 1).num == 2); /* nothing changed */
    pure_app_work(&app, 23 + 22 * 5);
    CHECK(press(&app, 1) == PURE_OK && app.work == 23 + 22 * 5);
    for (size_t i = 0; i < 5; ++i) CHECK(pure_list_get(app.lists[W_STOCK], i, 1).num == 3);
    pure_app_work(&app, 2);
    put32(put32(payload, 9), 1);
    CHECK(pure_app_message(&app, 2, (PureSpan){payload, 8}) == PURE_LIMIT && app.fault == PURE_FAULT_WORK);
    CHECK(pure_list_count(app.lists[W_STOCK]) == 5);
    pure_app_work(&app, 0); /* the default */
    CHECK(pure_app_message(&app, 2, (PureSpan){payload, 8}) == PURE_OK && pure_list_count(app.lists[W_STOCK]) == 6);
    pure_app_stop(&app);
    pure_module_release(&module_a);

    /* Views: open is 4 instructions and its fold's 3 for each task. */
    CHECK(load(fold_spec(fold_code, LEN(fold_code), fold_views, LEN(fold_views), fold_handlers, 2), &module_a) == PURE_OK);
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    pure_app_work(&app, UINT64_MAX);
    for (const char *word = "abc"; *word; ++word)
        CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)word, 1}) == PURE_OK && app.work == 7);
    double value;
    CHECK(number_view(&app, 0) == 3 && app.work == 4 + 3 * 3);
    pure_app_work(&app, 4 + 3 * 3 - 1);
    CHECK(!pure_app_view(&app, 0, &value) && pure_app_view_fault(&app) == PURE_FAULT_WORK);
    CHECK(app.fault == PURE_FAULT_NONE); /* a view leaves the app's own fault alone */
    pure_app_work(&app, 4 + 3 * 3);
    CHECK(number_view(&app, 0) == 3);
    pure_app_work(&app, 0);
    CHECK(press(&app, 1) == PURE_OK && place(&app, 1, 0) == PURE_OK &&
          press(&app, 1) == PURE_OK && place(&app, 1, 1) == PURE_OK &&
          press(&app, 1) == PURE_OK); /* all done */
    CHECK(!pure_app_view(&app, 4, &value) && pure_app_view_fault(&app) == PURE_FAULT_NOT_FOUND); /* fewest open: none */
    pure_app_stop(&app);
    pure_module_release(&module_a);

    /* A table's filter is a unit of its own: 3 instructions for each task; a cell's column is 2. */
    CHECK(load(filter_spec(filter_code, LEN(filter_code), filter_views, 3), &module_a) == PURE_OK);
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (const char *word = "abcd"; *word; ++word)
        CHECK(type_in(&app, 0, (PureSpan){(const unsigned char *)word, 1}) == PURE_OK);
    pure_app_work(&app, 3 * 4 - 1);
    size_t at;
    CHECK(pure_app_rows(&app, 0) == 0 && pure_app_view_fault(&app) == PURE_FAULT_WORK && !pure_app_row_item(&app, 0, 0, &at));
    CHECK(!pure_app_cell(&app, 2, 0, &value) && pure_app_view_fault(&app) == PURE_FAULT_WORK);
    pure_app_work(&app, 3 * 4); /* the rows refused before are asked again */
    CHECK(pure_app_rows(&app, 0) == 4 && app.work == 3 * 4 && pure_app_view_fault(&app) == PURE_FAULT_NONE);
    CHECK(pure_app_cell(&app, 2, 3, &value) && value == 3 && app.work == 2);
    pure_app_stop(&app);
    pure_module_release(&module_a);
    puts("{\"work_budget\":\"events-views-cells-rows-rolled-back\"}");
}

static void memory_budget(void) {
    enum { ADD, DROP, SEND_KEY, OUT, TAKE, ANSWER };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"rows", 3, 0}};
    static const RF fields[] = {{"value", 0, 0}};
    static const R records[] = {{"row", fields, 1}};
    static const F value[] = {{"value", PURE_FIELD_NUMBER}};
    static const I inputs[] = {KEY("add", "KeyA"), KEY("drop", "KeyD"), KEY("send", "KeyS"),
                               {"out", NULL, PURE_KIND_OUTPUT, value, 1},
                               {"take", NULL, PURE_KIND_MESSAGE, value, 1},
                               {"answer", NULL, PURE_KIND_MESSAGE, value, 1}};
    static const O code[] = {
        {L, 0, 0}, {LA, 1, 0},     /* add: rows.append(row { n }) */
        {XF, 1, 0}, {LR, 1, 0},    /* drop: rows.remove(rows.first) */
        {C, 0, 1}, {SEND, 3, 0},   /* send: send out { value: 1 } */
        {FIELD, 0, 0}, {LA, 1, 0}, /* take: rows.append(row { take.value }) */
        {FIELD, 0, 0}, {LA, 1, 0}, {FIELD, 0, 0}, {LA, 1, 0}, {FIELD, 0, 0}, {LA, 1, 0}, /* answer: six rows */
        {FIELD, 0, 0}, {LA, 1, 0}, {FIELD, 0, 0}, {LA, 1, 0}, {FIELD, 0, 0}, {LA, 1, 0},
    };
    static const H handlers[] = {{1 + 2 * ADD, 0, 2}, {1 + 2 * DROP, 2, 2}, {1 + 2 * SEND_KEY, 4, 2}, {1 + 2 * TAKE, 6, 2},
                                 {1 + 2 * ANSWER, 8, 12}};
    Spec spec = {nums, 1, inputs, 6, NULL, 0, handlers, 5, code, LEN(code), NULL, 0, states, 1, NULL, 0, NULL, 0,
                 records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    for (int k = 0; k < 3; ++k) CHECK(press(&app, ADD) == PURE_OK);
    size_t three = pure_app_state_bytes(&app);
    CHECK(three == 3 * 8); /* a row's number as it is stored */
    /* Room for one row more: the next is refused, and nothing of it stays. */
    pure_app_memory(&app, three + 8);
    CHECK(press(&app, ADD) == PURE_OK && pure_list_count(app.lists[1]) == 4);
    CHECK(press(&app, ADD) == PURE_BUDGET && app.fault == PURE_FAULT_MEMORY &&
          pure_list_count(app.lists[1]) == 4 && pure_app_state_bytes(&app) == three + 8);
    /* Over the budget (made smaller), what frees goes on and what grows does not. */
    pure_app_memory(&app, 8);
    CHECK(press(&app, ADD) == PURE_BUDGET);
    CHECK(press(&app, DROP) == PURE_OK && pure_list_count(app.lists[1]) == 3);
    /* Sends count while they wait: a full outbox refuses the next until some are trimmed. */
    size_t before = pure_app_state_bytes(&app);
    pure_app_memory(&app, before);
    CHECK(press(&app, SEND_KEY) == PURE_BUDGET && !pure_list_count(app.outbox));
    pure_app_memory(&app, 0);
    CHECK(press(&app, SEND_KEY) == PURE_OK && pure_list_count(app.outbox) == 1);
    size_t one = pure_app_state_bytes(&app) - before;
    pure_app_memory(&app, before + 2 * one);
    CHECK(press(&app, SEND_KEY) == PURE_OK);
    CHECK(press(&app, SEND_KEY) == PURE_BUDGET && pure_list_count(app.outbox) == 2);
    pure_app_trim(&app, OUT, 1);
    CHECK(pure_app_save(&app) == PURE_OK && pure_list_count(app.outbox) == 1);
    CHECK(press(&app, SEND_KEY) == PURE_OK && outbox_of(&app).items[1].seq == 3);
    /* A delivery refused for memory is not heard: given again with room, it is applied once. */
    double taken = 7;
    pure_app_memory(&app, pure_app_state_bytes(&app));
    CHECK(pure_app_deliver(&app, TAKE, "far.out", 1, (PureSpan){(const unsigned char *)&taken, 8}, NULL) == PURE_BUDGET &&
          app.fault == PURE_FAULT_MEMORY && pure_app_heard(&app, "far.out") == 0 && pure_list_count(app.lists[1]) == 3);
    pure_app_finish(&app);
    pure_app_memory(&app, 0);
    CHECK(pure_app_deliver(&app, TAKE, "far.out", 1, (PureSpan){(const unsigned char *)&taken, 8}, NULL) == PURE_OK &&
          !app.duplicate && pure_app_heard(&app, "far.out") == 1 && pure_list_count(app.lists[1]) == 4);
    pure_app_finish(&app);
    CHECK(pure_list_get(app.lists[1], 3, 0).num == 7);
    /* An answer takes its send out of the outbox in its own event: one that
     * keeps more than the send held is refused whole at the budget (the send
     * stays), and goes on with room; one that keeps less goes on at it. */
    size_t full = pure_app_state_bytes(&app);
    CHECK(one < 6 * 8 && one > 8);
    double paid = 9;
    PureSpan nine = {(const unsigned char *)&paid, 8};
    pure_app_memory(&app, full);
    CHECK(pure_app_answer(&app, ANSWER, OUT, "wire.out", 2, nine, NULL) == PURE_BUDGET &&
          app.fault == PURE_FAULT_MEMORY && pure_list_count(app.outbox) == 2 && pure_list_count(app.lists[1]) == 4 &&
          pure_app_heard(&app, "wire.out") == 0 && pure_app_state_bytes(&app) == full);
    pure_app_finish(&app);
    size_t heard = 4 + strlen("wire.out") + 8; /* its source among the numbers heard */
    pure_app_memory(&app, full + 6 * 8 + heard - one);
    CHECK(pure_app_answer(&app, ANSWER, OUT, "wire.out", 2, nine, NULL) == PURE_OK && pure_list_count(app.outbox) == 1 &&
          outbox_of(&app).items[0].seq == 3 && pure_list_count(app.lists[1]) == 10 &&
          pure_app_heard(&app, "wire.out") == 2 && pure_app_state_bytes(&app) == full + 6 * 8 + heard - one);
    pure_app_finish(&app);
    pure_app_memory(&app, pure_app_state_bytes(&app));
    CHECK(pure_app_answer(&app, TAKE, OUT, "wire.out", 3, nine, NULL) == PURE_OK && !pure_list_count(app.outbox) &&
          pure_list_count(app.lists[1]) == 11);
    pure_app_finish(&app);
    CHECK(pure_app_answer(&app, TAKE, TAKE, "wire.out", 4, nine, NULL) == PURE_INVALID); /* not an output */
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && pure_list_count(app.lists[1]) == 11 &&
          !pure_list_count(app.outbox) && pure_app_heard(&app, "far.out") == 1 && pure_app_heard(&app, "wire.out") == 3);
    pure_app_stop(&app);
    remove_store(path);
}

/* A send laid out for some fields, made anew for others by name: values
 * the new types can hold go over (a u32 widened, a number narrowed when it
 * is one; text to bytes, and bytes that are UTF-8 to text), the rest start
 * at 0 or empty. There and back again, nothing changes. */
static void send_recast(void) {
    PureField ordered[3] = {{"item", PURE_FIELD_TEXT, 0, 0}, {"count", PURE_FIELD_U32, 0, 0},
                            {"total", PURE_FIELD_NUMBER, 0, 0}};
    PureField kept[5] = {{"total", PURE_FIELD_NUMBER, 0, 0}, {"item", PURE_FIELD_TEXT, 0, 0},
                         {"count", PURE_FIELD_NUMBER, 0, 0}, {"memo", PURE_FIELD_BYTES, 0, 0},
                         {"extra", PURE_FIELD_U32, 0, 0}};
    CHECK(pure_fields_lay_out(ordered, 3) == 12 && ordered[0].offset == PURE_FIELD_REST);
    CHECK(pure_fields_lay_out(kept, 5) == 24 && kept[1].offset == 8 && kept[3].offset == PURE_FIELD_REST);
    unsigned char payload[15] = {2, 0, 0, 0}; /* count 2, total 7.5, then the item */
    double total = 7.5;
    memcpy(payload + 4, &total, 8);
    memcpy(payload + 12, "pen", 3);
    unsigned char *made, *back;
    size_t size, back_size;
    CHECK(pure_send_recast(ordered, 3, kept, 5, (PureSpan){payload, 15}, &made, &size) == PURE_OK && size == 27);
    double count, first;
    memcpy(&first, made, 8);
    memcpy(&count, made + 12, 8);
    CHECK(first == 7.5 && made[8] == 3 && count == 2 && !memcmp(made + 20, "\0\0\0\0", 4) && !memcmp(made + 24, "pen", 3));
    CHECK(pure_send_recast(kept, 5, ordered, 3, (PureSpan){made, size}, &back, &back_size) == PURE_OK &&
          back_size == 15 && !memcmp(back, payload, 15));
    free(back);
    /* A number that is not a u32, and bytes that are not UTF-8, start empty. */
    PureField narrow[2] = {{"count", PURE_FIELD_U32, 0, 0}, {"memo", PURE_FIELD_TEXT, 0, 0}};
    pure_fields_lay_out(narrow, 2);
    count = 2.5;
    memcpy(made + 12, &count, 8);
    memcpy(made + 24, "p\xffn", 3); /* the memo (the rest) is those three bytes now, the item none */
    made[8] = 0;
    CHECK(pure_send_recast(kept, 5, narrow, 2, (PureSpan){made, 24 + 3}, &back, &back_size) == PURE_OK &&
          back_size == 4 && !memcmp(back, "\0\0\0\0", 4));
    free(back);
    PureField bytes_memo[1] = {{"memo", PURE_FIELD_BYTES, 0, 0}};
    pure_fields_lay_out(bytes_memo, 1);
    CHECK(pure_send_recast(kept, 5, bytes_memo, 1, (PureSpan){made, 24 + 3}, &back, &back_size) == PURE_OK &&
          back_size == 3 && !memcmp(back, "p\xffn", 3));
    free(back);
    /* A payload not laid out by its fields is the store's error. */
    CHECK(pure_send_recast(kept, 5, ordered, 3, (PureSpan){made, 10}, &back, &back_size) == PURE_STORE_ERROR && !back);
    free(made);
}

/* Two numbers of a waiting send, as laid out (pay's fields in the app's module). */
static bool pay_reads(const PureApp *app, size_t k, double first, double second) {
    Outbox o = outbox_of(app);
    double a, b;
    if (k >= o.count || o.items[k].size != 16) return false;
    memcpy(&a, o.items[k].payload, 8);
    memcpy(&b, o.items[k].payload + 8, 8);
    return a == first && b == second;
}

/* An output whose fields are named otherwise (here two numbers swapped)
 * would mean something else of the bytes its sends wait with: replacing or
 * starting the module recasts them by field name, as a list's items move.
 * The outbox's image names the fields it holds its sends in, so a start
 * after a replace whose save never came (the links still naming the old
 * fields) reads them right. A module without the output is refused while
 * sends wait on it, and says so. */
static void output_meaning(void) {
    static const S nums[] = {{"n", 0}};
    static const F was_fields[] = {{"debit", PURE_FIELD_NUMBER}, {"credit", PURE_FIELD_NUMBER}};
    static const F now_fields[] = {{"credit", PURE_FIELD_NUMBER}, {"debit", PURE_FIELD_NUMBER}};
    static const I was_inputs[] = {KEY("tap", "KeyT"), {"pay", NULL, PURE_KIND_OUTPUT, was_fields, 2}};
    static const I now_inputs[] = {KEY("tap", "KeyT"), {"pay", NULL, PURE_KIND_OUTPUT, now_fields, 2}};
    static const I none_inputs[] = {KEY("tap", "KeyT")};
    static const O was_code[] = {{C, 0, 10}, {C, 0, 20}, {SEND, 1, 0}}; /* pay { debit: 10, credit: 20 } */
    static const O now_code[] = {{C, 0, 20}, {C, 0, 10}, {SEND, 1, 0}}; /* the same, fields in the new order */
    static const O none_code[] = {{C, 0, 1}, {ST, 0, 0}};
    static const H handlers[] = {{1, 0, 3}}, none_handlers[] = {{1, 0, 2}};
    Spec was = {nums, 1, was_inputs, 2, NULL, 0, handlers, 1, was_code, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                NULL, 0};
    Spec now = {nums, 1, now_inputs, 2, NULL, 0, handlers, 1, now_code, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                NULL, 0};
    Spec none = {nums, 1, none_inputs, 1, NULL, 0, none_handlers, 1, none_code, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                 NULL, 0, NULL, 0};
    PureModule without = {0};
    CHECK(load(was, &module_a) == PURE_OK && load(now, &module_b) == PURE_OK && load(none, &without) == PURE_OK);
    CHECK(pure_module_shape(&module_a, 1) != pure_module_shape(&module_b, 1));
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && pay_reads(&app, 0, 10, 20));
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && app.module == &module_b && pay_reads(&app, 0, 20, 10));
    pure_app_stop(&app); /* no save since: the links name a's fields, the outbox's image b's */
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK && pay_reads(&app, 0, 20, 10));
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && pay_reads(&app, 0, 10, 20));
    CHECK(press(&app, 0) == PURE_OK && pay_reads(&app, 1, 10, 20));
    CHECK(outbox_of(&app).items[1].seq == 2);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK && pay_reads(&app, 0, 20, 10) &&
          pay_reads(&app, 1, 20, 10) && outbox_of(&app).items[1].seq == 2);
    /* Sent with b's fields, logged after the image named them. */
    CHECK(press(&app, 0) == PURE_OK && pay_reads(&app, 2, 20, 10));
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && pay_reads(&app, 2, 10, 20));
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &without, pure_tree_data(path)) == PURE_CONFLICT && strstr(app.why, "'pay'"));
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && !app.why[0]);
    CHECK(pure_app_replace(&app, &without) == PURE_CONFLICT && app.module == &module_a && strstr(app.why, "'pay'"));
    pure_app_trim(&app, 1, 3);
    CHECK(pure_app_save(&app) == PURE_OK && pure_app_replace(&app, &without) == PURE_OK && !app.why[0]);
    pure_app_stop(&app);
    pure_module_release(&without);
    remove_store(path);
}

/* ---- Bools (docs/design/016-bool-and-i64.md) -----------------------------
 * A bool is its own type: comparisons, has and logic give one; branches,
 * require, filters and folds' tests take one; a number is never one, nor a
 * bool a number. It runs as 0 or 1 in a number's place, a message holds it
 * in a byte, and it is written true or false. A number that becomes a bool
 * (a module replaced, a stored state or item) keeps 0 and 1, of either sign,
 * and takes the default for any other; a bool that becomes a number is 0 or 1. */
enum { B_N = 0, B_ON = 1, B_OFF = 2, B_TOLD = 5 };
#define TRUTH_LOCAL(slot) ((uint32_t)(slot) | 2u << 8)
static const S bool_nums[] = {{"n", 0}};
static const T bool_states[] = {{"on", 5, 1}, {"off", 5, 0}};
static const F set_fields[] = {{"on", PURE_FIELD_BOOL}, {"n", PURE_FIELD_NUMBER}};
static const F told_fields[] = {{"on", PURE_FIELD_BOOL}, {"big", PURE_FIELD_BOOL}, {"n", PURE_FIELD_NUMBER}};
static const I bool_inputs[] = {KEY("flip", "KeyF"), KEY("count", "KeyC"), KEY("check", "KeyK"), KEY("tell", "KeyT"),
                                {"set", NULL, PURE_KIND_MESSAGE, set_fields, 2},
                                {"told", NULL, PURE_KIND_OUTPUT, told_fields, 3}};
static const O bool_code[] = {
    {L, B_ON, 0}, {NOT, 0, 0}, {ST, B_ON, 0},                                           /* 0 flip: on = !on */
    {L, B_ON, 0}, {JZ, 9, 0}, {L, B_N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, B_N, 0},          /* 3 count: if on { n += 1 } */
    {C, 1, 1}, {ST, B_OFF, 0}, {L, B_N, 0}, {C, 0, 3}, {LT, 0, 0}, {REQ, 0, 0},         /* 9 check: off = true; require n < 3 */
    {L, B_ON, 0}, {L, B_N, 0}, {C, 0, 2}, {GT, 0, 0}, {L, B_N, 0}, {SEND, B_TOLD, 0},   /* 15 tell: told { on, big: n > 2, n } */
    {FIELD, 0, 0}, {ST, B_ON, 0}, {FIELD, 1, 0}, {ST, B_N, 0},                          /* 21 set */
    {L, B_ON, 0},                                                                       /* 25 view lit */
    {L, B_N, 0}, {C, 0, 2}, {GT, 0, 0},                                                 /* 26 view big */
    {L, B_ON, 0}, {L, B_OFF, 0}, {EQ, 0, 0},                                            /* 29 view same */
    {L, B_ON, 0}, {L, B_OFF, 0}, {PURE_OP_OR, 0, 0}, {L, B_N, 0}, {C, 0, 0}, {PURE_OP_NE, 0, 0},
    {PURE_OP_AND, 0, 0},                                                                /* 32 view either */
    {L, B_ON, 0}, {NT, 1, 0}, {C, 0, 1}, {NT, 0, 0}, {CAT, 0, 0},                       /* 39 view said */
};
static const H bool_handlers[] = {{1, 0, 3}, {3, 3, 6}, {5, 9, 6}, {7, 15, 6}, {9, 21, 4}};
static const V bool_views[] = {{"lit", 25, 1 | BOOL_VIEW}, {"big", 26, 3 | BOOL_VIEW}, {"same", 29, 3 | BOOL_VIEW},
                               {"either", 32, 7 | BOOL_VIEW}};
static const V bool_texts[] = {{"said", 39, 5}};

static void bools(void) {
    Spec spec = {bool_nums, 1, bool_inputs, LEN(bool_inputs), bool_views, LEN(bool_views), bool_handlers,
                 LEN(bool_handlers), bool_code, LEN(bool_code), NULL, 0, bool_states, LEN(bool_states), NULL, 0,
                 bool_texts, 1, NULL, 0, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(module_a.state_type[B_ON] == PURE_STATE_BOOL && module_a.view_type[0] == PURE_VIEW_BOOL &&
          module_a.input[4].prefix == 9 && module_a.input[B_TOLD].prefix == 10);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && app.values[B_ON].num == 1 && app.values[B_OFF].num == 0);
    CHECK(number_view(&app, 0) == 1 && number_view(&app, 1) == 0 && number_view(&app, 2) == 0 && number_view(&app, 3) == 0);
    CHECK(!strcmp(view_text(&app, 4), "true1"));
    for (int k = 0; k < 3; ++k) CHECK(press(&app, 1) == PURE_OK);
    CHECK(app.values[B_N].num == 3 && number_view(&app, 1) == 1 && number_view(&app, 3) == 1);
    CHECK(press(&app, 2) == PURE_LIMIT && app.values[B_OFF].num == 0); /* require failed: undone */
    CHECK(press(&app, 0) == PURE_OK && app.values[B_ON].num == 0 && !strcmp(view_text(&app, 4), "false1"));
    CHECK(press(&app, 1) == PURE_OK && app.values[B_N].num == 3 && number_view(&app, 2) == 1);
    /* A message's bool is a byte, 0 or 1; any other byte fails the message. */
    unsigned char payload[9] = {1};
    double five = 5;
    memcpy(payload + 1, &five, 8);
    CHECK(pure_app_message(&app, 4, (PureSpan){payload, 9}) == PURE_OK && app.values[B_ON].num == 1 && app.values[B_N].num == 5);
    pure_app_finish(&app);
    payload[0] = 2;
    five = 6;
    memcpy(payload + 1, &five, 8);
    CHECK(pure_app_message(&app, 4, (PureSpan){payload, 9}) == PURE_LIMIT && app.values[B_N].num == 5);
    pure_app_finish(&app);
    /* A send holds its bools as bytes. */
    CHECK(press(&app, 3) == PURE_OK);
    Outbox o = outbox_of(&app);
    double n;
    memcpy(&n, o.items[0].payload + 2, 8);
    CHECK(o.count == 1 && o.items[0].size == 10 && o.items[0].payload[0] == 1 && o.items[0].payload[1] == 1 && n == 5);
    /* Stored, a waiting send keeps its bools. */
    char *sends = new_store();
    PureApp kept;
    CHECK(pure_app_start(&kept, &module_a, pure_tree_data(sends)) == PURE_OK && press(&kept, 1) == PURE_OK);
    CHECK(press(&kept, 3) == PURE_OK && pure_app_save(&kept) == PURE_OK);
    pure_app_stop(&kept);
    CHECK(pure_app_start(&kept, &module_a, pure_tree_data(sends)) == PURE_OK);
    Outbox stored_sends = outbox_of(&kept);
    CHECK(stored_sends.count == 1 && stored_sends.items[0].size == 10 && stored_sends.items[0].payload[0] == 1 &&
          stored_sends.items[0].payload[1] == 0);
    pure_app_stop(&kept);
    remove_store(sends);
    /* A link delivers a bool to a bool only; a module's outputs replaced
     * recast a waiting send's values as its states are kept. */
    static const unsigned char same[] = {2, PURE_FIELD_BOOL, 2, 'o', 'n', PURE_FIELD_NUMBER, 1, 'n'};
    static const unsigned char number_on[] = {1, PURE_FIELD_NUMBER, 2, 'o', 'n'}, bool_n[] = {1, PURE_FIELD_BOOL, 1, 'n'};
    CHECK(pure_module_takes(&module_a, 4, same, sizeof(same)) && !pure_module_takes(&module_a, 4, number_on, sizeof(number_on)) &&
          !pure_module_takes(&module_a, 4, bool_n, sizeof(bool_n)));
    PureField told[3] = {{"on", PURE_FIELD_BOOL, 0, 0}, {"big", PURE_FIELD_BOOL, 0, 0}, {"n", PURE_FIELD_NUMBER, 0, 0}};
    PureField other[3] = {{"n", PURE_FIELD_BOOL, 0, 0}, {"on", PURE_FIELD_NUMBER, 0, 0}, {"big", PURE_FIELD_U32, 0, 0}};
    CHECK(pure_fields_lay_out(told, 3) == 10 && pure_fields_lay_out(other, 3) == 13);
    unsigned char *made, *back;
    size_t size, back_size;
    CHECK(pure_send_recast(told, 3, other, 3, (PureSpan){o.items[0].payload, 10}, &made, &size) == PURE_OK && size == 13);
    double on;
    uint32_t big;
    memcpy(&on, made + 1, 8);
    memcpy(&big, made + 9, 4);
    CHECK(made[0] == 0 && on == 1 && big == 1); /* n = 5 is no bool */
    CHECK(pure_send_recast(other, 3, told, 3, (PureSpan){made, size}, &back, &back_size) == PURE_OK && back_size == 10);
    memcpy(&n, back + 2, 8);
    CHECK(back[0] == 1 && back[1] == 1 && n == 0 && !signbit(n));
    free(made);
    free(back);
    /* Replaced: n (5) becomes a bool (its default, false), on a number (1); back again, 0 and 1. */
    static const S swapped_nums[] = {{"on", 7}};
    static const T swapped_states[] = {{"n", 5, 0}, {"off", 5, 1}};
    Spec swapped = {swapped_nums, 1, bool_inputs, LEN(bool_inputs), NULL, 0, NULL, 0, NULL, 0, NULL, 0, swapped_states, 2,
                    NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(swapped, &module_b) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK && app.values[0].num == 1 && app.values[1].num == 0 && app.values[2].num == 0);
    app.values[0].num = -0.0; /* on, a number: -0 is 0 */
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK && app.values[B_N].num == 0 && app.values[B_ON].num == 0 &&
          !signbit(app.values[B_ON].num) && app.values[B_OFF].num == 0);
    pure_app_stop(&app);

    /* What mixes bools and numbers is refused. */
    static const O add_bools[] = {{C, 1, 1}, {C, 1, 0}, {ADD, 0, 0}, {ST, B_N, 0}};
    static const O branch_number[] = {{C, 0, 1}, {JZ, 2, 0}};
    static const O bool_in_number[] = {{C, 1, 1}, {ST, B_N, 0}};
    static const O number_in_bool[] = {{C, 0, 1}, {ST, B_ON, 0}};
    static const O order_bools[] = {{C, 1, 1}, {C, 1, 0}, {LT, 0, 0}, {ST, B_ON, 0}};
    static const O bool_is_number[] = {{C, 1, 1}, {C, 0, 0}, {EQ, 0, 0}, {ST, B_ON, 0}};
    static const O not_number[] = {{C, 0, 1}, {NOT, 0, 0}, {ST, B_ON, 0}};
    static const O require_number[] = {{C, 0, 1}, {REQ, 0, 0}};
    static const O and_number[] = {{C, 1, 1}, {C, 0, 1}, {PURE_OP_AND, 0, 0}, {ST, B_ON, 0}};
    static const O min_bools[] = {{C, 1, 1}, {C, 1, 1}, {MIN, 0, 0}, {ST, B_N, 0}};
    static const O neg_bool[] = {{C, 1, 1}, {NEG, 0, 0}, {ST, B_N, 0}};
    static const O send_number[] = {{C, 1, 1}, {C, 0, 1}, {C, 0, 2}, {SEND, B_TOLD, 0}};
    static const O local_number[] = {{C, 0, 1}, {LOCAL_S, TRUTH_LOCAL(0), 0}};
    static const O local_bool[] = {{C, 1, 1}, {LOCAL_S, LOCAL(0, -1), 0}};
    static const O field_number[] = {{FIELD, 0, 0}, {ST, B_N, 0}};
    static const O two[] = {{C, 1, 2}, {ST, B_ON, 0}};
    static const O minus_zero[] = {{C, 1, -0.0}, {ST, B_ON, 0}};
    static const O half[] = {{C, 1, 0.5}, {ST, B_ON, 0}};
    static const O kind_three[] = {{C, 3, 1}, {ST, B_ON, 0}};
    static const struct { const O *code; size_t count; uint32_t event; const char *reason; } refused[] = {
        {add_bools, LEN(add_bools), 1, "operand type"},
        {branch_number, LEN(branch_number), 1, "operand type"},
        {bool_in_number, LEN(bool_in_number), 1, "operand type"},
        {number_in_bool, LEN(number_in_bool), 1, "operand type"},
        {order_bools, LEN(order_bools), 1, "operand type"},
        {bool_is_number, LEN(bool_is_number), 1, "operand type"},
        {not_number, LEN(not_number), 1, "operand type"},
        {require_number, LEN(require_number), 1, "operand type"},
        {and_number, LEN(and_number), 1, "operand type"},
        {min_bools, LEN(min_bools), 1, "operand type"},
        {neg_bool, LEN(neg_bool), 1, "operand type"},
        {send_number, LEN(send_number), 1, "operand type"},
        {local_number, LEN(local_number), 1, "operand type"},
        {local_bool, LEN(local_bool), 1, "operand type"},
        {field_number, LEN(field_number), 9, "operand type"},   /* set's on is a bool */
        {two, LEN(two), 1, "non-canonical operand"},
        {minus_zero, LEN(minus_zero), 1, "non-canonical operand"},
        {half, LEN(half), 1, "non-canonical operand"},
        {kind_three, LEN(kind_three), 1, "operand names no such"},
    };
    for (size_t i = 0; i < LEN(refused); ++i) {
        H handler = {refused[i].event, 0, (uint32_t)refused[i].count};
        Spec bad = spec;
        bad.o = refused[i].code, bad.no = refused[i].count, bad.h = &handler, bad.nh = 1;
        bad.v = NULL, bad.nv = 0, bad.tv = NULL, bad.ntv = 0;
        if (load(bad, &module_b) != PURE_INVALID || !strstr(error, refused[i].reason)) {
            fprintf(stderr, "bool case %zu: expected '%s', got '%s'\n", i, refused[i].reason, error);
            abort();
        }
    }
    static const O one_number[] = {{C, 0, 1}}, one_bool[] = {{C, 1, 1}};
    static const O text_of_number[] = {{C, 0, 1}, {NT, 1, 0}}, text_of_bool[] = {{C, 1, 1}, {NT, 0, 0}},
                   text_kind[] = {{C, 1, 1}, {NT, 3, 0}};
    V as_bool = {"v", 0, 1 | BOOL_VIEW}, as_number = {"v", 0, 1}, as_text = {"v", 0, 2};
    Spec bad = spec;
    bad.h = NULL, bad.nh = 0, bad.tv = NULL, bad.ntv = 0, bad.no = 1, bad.nv = 1;
    bad.o = one_number, bad.v = &as_bool;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view must leave one value of its type"));
    bad.o = one_bool, bad.v = &as_number;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view must leave one value of its type"));
    bad.v = NULL, bad.nv = 0, bad.tv = &as_text, bad.ntv = 1, bad.no = 2;
    bad.o = text_of_number;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    bad.o = text_of_bool;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand type"));
    bad.o = text_kind;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand names no such"));
    /* A bool's initial value and default are 0 or 1; types past bool are none. */
    static const T two_initial[] = {{"on", 5, 2}, {"off", 5, 0}}, seventh[] = {{"on", 7, 0}, {"off", 5, 0}};
    static const RF two_default[] = {{"done", 2, 2}};
    static const R two_record[] = {{"r", two_default, 1}};
    static const T with_list[] = {{"on", 5, 1}, {"off", 5, 0}, {"rs", 3, 0}};
    static const W fifth_view[] = {{"x", 8, 0, 25, 1}};
    bad = spec;
    bad.t = two_initial;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "bool initial value"));
    bad.t = seventh;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "state type"));
    bad.t = with_list, bad.nt = 3, bad.r = two_record, bad.nr = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "record field default"));
    bad = spec;
    bad.w = fifth_view, bad.nw = 1;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view type"));

    /* Stored: n and the items' done, numbers, become bools (1 kept, 2 and 3
     * the default, false) and done a number again. */
    char *path = new_store();
    Spec numbers = {crash_nums, 1, crash_inputs, 1, NULL, 0, crash_handlers, 1, crash_code, LEN(crash_code), NULL, 0,
                    crash_states, 4, crash_constants, 2, NULL, 0, crash_records, 1, NULL, 0};
    static const T flagged_states[] = {{"n", 5, 0}, {"note", 1, 0}, {"at", 2, 1}, {"tasks", 3, 0}, {"i", 4, 3}};
    static const RF flagged_fields[] = {{"title", 1, 0}, {"done", 2, 0}};
    static const R flagged_records[] = {{"task", flagged_fields, 2}};
    Spec flagged = {NULL, 0, crash_inputs, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, flagged_states, 5, crash_constants, 2,
                    NULL, 0, flagged_records, 1, NULL, 0};
    CHECK(load(numbers, &module_a) == PURE_OK && load(flagged, &module_b) == PURE_OK);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    for (int k = 0; k < 3; ++k) CHECK(press(&app, 0) == PURE_OK);
    pure_app_stop(&app);
    for (int round = 0; round < 2; ++round) { /* migrated, then stored as migrated */
        CHECK(pure_app_start(&app, &module_b, pure_tree_data(path)) == PURE_OK && app.values[0].num == 0);
        CHECK(pure_list_count(app.lists[TASKS]) == 3 && pure_list_get(app.lists[TASKS], 0, 1).num == 1 &&
              pure_list_get(app.lists[TASKS], 1, 1).num == 0 && pure_list_get(app.lists[TASKS], 2, 1).num == 0);
        pure_app_stop(&app);
    }
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && pure_list_count(app.lists[TASKS]) == 3);
    CHECK(pure_list_get(app.lists[TASKS], 0, 1).num == 1 && pure_list_get(app.lists[TASKS], 2, 1).num == 0);
    pure_app_stop(&app);
    remove_store(path);
    printf("{\"bools\":{\"refused\":%zu}}\n", LEN(refused) + 9);
}

/* ---- i64s (docs/design/016-bool-and-i64.md) ------------------------------
 * An i64 is its own type, exact over its range: arithmetic past it fails
 * as overflow, division and remainder floor, conversions to and from
 * numbers happen only where the value fits. Keyed lists order i64 keys as
 * integers; folds sum, keep the most or least, count the different ones;
 * stores, logs, messages, sends and replacements keep every bit. */
enum { IADD = PURE_OP_I64_ADD, ISUB = PURE_OP_I64_SUB, IMUL = PURE_OP_I64_MUL, IDIV = PURE_OP_I64_DIV,
       IMOD = PURE_OP_I64_MOD, INEG = PURE_OP_I64_NEG, ICMP = PURE_OP_I64_COMPARE, IMIN = PURE_OP_I64_MIN,
       IMAX = PURE_OP_I64_MAX, IFROM = PURE_OP_I64_FROM, NFROM = PURE_OP_NUM_FROM };
static const int64_t STEP = INT64_MAX / 7; /* seven of them make the largest i64 */

/* An i64 constant's 8 bytes where an instruction keeps its value. */
static double integer_bits(int64_t value) {
    double bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}
#define IC(v) ((O){C, 2, integer_bits(v)})

/* Code run as a key's handler over the states n (a number), i (an i64) and
 * b (a bool): the fault it ends with, and the states after. */
typedef struct { PureFault fault; PureValue values[3]; } Ran;
static Ran run_code(const O *code, uint32_t count) {
    static const S nums[] = {{"n", 0}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"b", PURE_STATE_BOOL, 0}};
    static const I inputs[] = {KEY("go", "KeyG")};
    H handler = {1, 0, count};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, count, NULL, 0, others, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    if (load(spec, &module_b) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    Ran ran = {press(&app, 0) == PURE_OK ? PURE_FAULT_NONE : app.fault, {{0}}};
    memcpy(ran.values, app.values, sizeof(ran.values));
    pure_app_stop(&app);
    return ran;
}

/* The keyed list app: items keyed by an i64 id, next the id to add. */
enum { KI_N = 0, KI_NEXT = 1, KI_ITEMS = 2, KI_FOUND = 3 };
static const S keyed_i64_nums[] = {{"n", 0}};
static const T keyed_i64_states[] = {{"next", PURE_STATE_I64, 0}, {"items", 3 | 1 << 8, 0}, {"found", PURE_STATE_BOOL, 0}};
static const RF item_i64_fields[] = {{"id", 3, 0}, {"qty", 0, 0}};
static const R item_i64_records[] = {{"Item", item_i64_fields, 2}};
static const F put_i64_fields[] = {{"id", PURE_FIELD_I64}, {"qty", PURE_FIELD_NUMBER}};
static const F echo_i64_fields[] = {{"id", PURE_FIELD_I64}};
static const I keyed_i64_inputs[] = {KEY("add", "KeyA"), KEY("low", "KeyL"), KEY("drop", "KeyD"), KEY("ask", "KeyK"),
                                     {"put", NULL, PURE_KIND_MESSAGE, put_i64_fields, 2},
                                     {"echo", NULL, PURE_KIND_OUTPUT, echo_i64_fields, 1}};

static Spec keyed_i64_spec(O *code) {
    O made[] = {
        /* 0 add: items.add(Item { id: next, qty: n }); next = next + STEP; n = n + 1 */
        {L, KI_NEXT, 0}, {L, KI_N, 0}, {LA, KI_ITEMS, 0}, {L, KI_NEXT, 0}, IC(STEP), {IADD, 0, 0}, {ST, KI_NEXT, 0},
        {L, KI_N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, KI_N, 0},
        /* 11 low: items.add(Item { id: -next, qty: -1 }) */
        {L, KI_NEXT, 0}, {INEG, 0, 0}, {C, 0, -1}, {LA, KI_ITEMS, 0},
        /* 15 drop: items.remove(items.first) */
        {XF, KI_ITEMS, 0}, {LR, KI_ITEMS, 0},
        /* 17 ask: found = items.has(next - STEP) */
        {L, KI_NEXT, 0}, IC(STEP), {ISUB, 0, 0}, {HAS, KI_ITEMS, 0}, {ST, KI_FOUND, 0},
        /* 22 view total = sum(i.id for i in items), 26 most, 30 least, 34 kinds (distinct) */
        {FOLD, FOLDING(PURE_FOLD_SUM | PURE_FOLD_INTEGER, KI_ITEMS, 3), 0}, {ROW, KI_ITEMS, 0}, {IG, ITEM(KI_ITEMS, 0), 0}, {C, 1, 1},
        {FOLD, FOLDING(PURE_FOLD_MAX | PURE_FOLD_INTEGER, KI_ITEMS, 3), 0}, {ROW, KI_ITEMS, 0}, {IG, ITEM(KI_ITEMS, 0), 0}, {C, 1, 1},
        {FOLD, FOLDING(PURE_FOLD_MIN | PURE_FOLD_INTEGER, KI_ITEMS, 3), 0}, {ROW, KI_ITEMS, 0}, {IG, ITEM(KI_ITEMS, 0), 0}, {C, 1, 1},
        {FOLD, FOLDING(PURE_FOLD_DISTINCT | PURE_FOLD_INTEGER, KI_ITEMS, 3), 0}, {ROW, KI_ITEMS, 0}, {IG, ITEM(KI_ITEMS, 0), 0},
        {C, 1, 1},
        /* 38 view first_id = items.first.id, 40 view said = "{next}" */
        {XF, KI_ITEMS, 0}, {IG, ITEM(KI_ITEMS, 0), 0}, {L, KI_NEXT, 0}, {NT, 2, 0},
        /* 42 put: items.add(Item { id: put.id, qty: put.qty }); send echo { id: put.id } */
        {FIELD, 0, 0}, {FIELD, 1, 0}, {LA, KI_ITEMS, 0}, {FIELD, 0, 0}, {SEND, 5, 0},
    };
    memcpy(code, made, sizeof(made));
    static const H handlers[] = {{1, 0, 11}, {3, 11, 4}, {5, 15, 2}, {7, 17, 5}, {9, 42, 5}};
    static const V views[] = {{"total", 22, 4 | I64_VIEW}, {"most", 26, 4 | I64_VIEW}, {"least", 30, 4 | I64_VIEW},
                              {"kinds", 34, 4}, {"first_id", 38, 2 | I64_VIEW}};
    static const V texts[] = {{"said", 40, 2}};
    return (Spec){keyed_i64_nums, 1, keyed_i64_inputs, LEN(keyed_i64_inputs), views, LEN(views), handlers, LEN(handlers),
                  code, LEN(made), NULL, 0, keyed_i64_states, LEN(keyed_i64_states), NULL, 0, texts, 1, item_i64_records, 1,
                  NULL, 0};
}

static int64_t i64_view(PureApp *app, uint32_t view) {
    int64_t value = 0;
    CHECK(pure_app_view_i64(app, view, &value));
    return value;
}

static void integers(void) {
    /* Arithmetic at the ends of the range, floored division and remainders. */
    static const struct { uint8_t op; int64_t a, b; PureFault fault; int64_t result; } cases[] = {
        {IADD, INT64_MAX - 1, 1, PURE_FAULT_NONE, INT64_MAX}, {IADD, INT64_MAX, 1, PURE_FAULT_OVERFLOW, 0},
        {IADD, INT64_MIN, -1, PURE_FAULT_OVERFLOW, 0}, {ISUB, INT64_MIN + 1, 1, PURE_FAULT_NONE, INT64_MIN},
        {ISUB, INT64_MIN, 1, PURE_FAULT_OVERFLOW, 0}, {ISUB, 0, INT64_MIN, PURE_FAULT_OVERFLOW, 0},
        {IMUL, 3037000499, 3037000499, PURE_FAULT_NONE, INT64_C(9223372030926249001)},
        {IMUL, INT64_MAX, 2, PURE_FAULT_OVERFLOW, 0}, {IMUL, INT64_MIN, -1, PURE_FAULT_OVERFLOW, 0},
        {IMUL, INT64_MIN, 1, PURE_FAULT_NONE, INT64_MIN},
        {IDIV, 7, 2, PURE_FAULT_NONE, 3}, {IDIV, -7, 2, PURE_FAULT_NONE, -4}, {IDIV, 7, -2, PURE_FAULT_NONE, -4},
        {IDIV, -7, -2, PURE_FAULT_NONE, 3}, {IDIV, INT64_MIN, -1, PURE_FAULT_OVERFLOW, 0},
        {IDIV, INT64_MIN, 1, PURE_FAULT_NONE, INT64_MIN}, {IDIV, INT64_MAX, -1, PURE_FAULT_NONE, -INT64_MAX},
        {IDIV, 5, 0, PURE_FAULT_DIVIDE, 0},
        {IMOD, 7, 2, PURE_FAULT_NONE, 1}, {IMOD, -7, 2, PURE_FAULT_NONE, 1}, {IMOD, 7, -2, PURE_FAULT_NONE, -1},
        {IMOD, -7, -2, PURE_FAULT_NONE, -1}, {IMOD, INT64_MIN, -1, PURE_FAULT_NONE, 0}, {IMOD, 6, -3, PURE_FAULT_NONE, 0},
        {IMOD, INT64_MIN, INT64_MAX, PURE_FAULT_NONE, INT64_MAX - 1}, {IMOD, 5, 0, PURE_FAULT_DIVIDE, 0},
        {IMIN, -1, INT64_MIN, PURE_FAULT_NONE, INT64_MIN}, {IMAX, -1, INT64_MAX, PURE_FAULT_NONE, INT64_MAX},
    };
    for (size_t k = 0; k < LEN(cases); ++k) {
        O code[] = {IC(cases[k].a), IC(cases[k].b), {cases[k].op, 0, 0}, {ST, 1, 0}};
        Ran ran = run_code(code, LEN(code));
        if (ran.fault != cases[k].fault || ran.values[1].i64 != (cases[k].fault ? 0 : cases[k].result)) {
            fprintf(stderr, "i64 case %zu: fault %d, %" PRId64 "\n", k, (int)ran.fault, ran.values[1].i64);
            abort();
        }
    }
    O neg_most[] = {IC(INT64_MIN), {INEG, 0, 0}, {ST, 1, 0}}, neg_max[] = {IC(INT64_MAX), {INEG, 0, 0}, {ST, 1, 0}};
    CHECK(run_code(neg_most, 3).fault == PURE_FAULT_OVERFLOW);
    CHECK(run_code(neg_max, 3).values[1].i64 == -INT64_MAX);
    /* Comparisons give bools, by each relation. */
    static const struct { int64_t a, b; uint8_t truths; } pairs[] = {{-1, 0, 0x23}, {INT64_MAX, INT64_MIN, 0x2C}, {5, 5, 0x1A}};
    for (size_t k = 0; k < LEN(pairs); ++k)
        for (uint32_t relation = 0; relation <= PURE_NOT_EQUAL; ++relation) {
            O code[] = {IC(pairs[k].a), IC(pairs[k].b), {ICMP, relation, 0}, {ST, 2, 0}};
            CHECK(run_code(code, LEN(code)).values[2].num == (pairs[k].truths >> relation & 1));
        }
    /* Conversions only where the value fits. */
    static const struct { double from; PureFault fault; int64_t to; } wholes[] = {
        {9007199254740994.0, PURE_FAULT_NONE, INT64_C(9007199254740994)}, {-0.0, PURE_FAULT_NONE, 0},
        {-9223372036854775808.0, PURE_FAULT_NONE, INT64_MIN}, {9223372036854775808.0, PURE_FAULT_LIMIT, 0},
        {0.5, PURE_FAULT_LIMIT, 0}, {-1e300, PURE_FAULT_LIMIT, 0}};
    for (size_t k = 0; k < LEN(wholes); ++k) {
        O code[] = {{C, 0, wholes[k].from}, {IFROM, 0, 0}, {ST, 1, 0}};
        Ran ran = run_code(code, LEN(code));
        CHECK(ran.fault == wholes[k].fault && ran.values[1].i64 == wholes[k].to);
    }
    static const struct { int64_t from; PureFault fault; double to; } numbers_[] = {
        {INT64_C(9007199254740992), PURE_FAULT_NONE, 9007199254740992.0}, {-INT64_C(9007199254740992), PURE_FAULT_NONE, -9007199254740992.0},
        {INT64_C(9007199254740993), PURE_FAULT_LIMIT, 0}, {INT64_MIN, PURE_FAULT_LIMIT, 0}};
    for (size_t k = 0; k < LEN(numbers_); ++k) {
        O code[] = {IC(numbers_[k].from), {NFROM, 0, 0}, {ST, 0, 0}};
        Ran ran = run_code(code, LEN(code));
        CHECK(ran.fault == numbers_[k].fault && ran.values[0].num == numbers_[k].to);
    }

    /* The keyed list app: ids ordered as integers, a sum that overflows, every digit shown. */
    O code[64];
    Spec spec = keyed_i64_spec(code);
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(module_a.state_type[KI_NEXT] == PURE_STATE_I64 && module_a.view_type[0] == PURE_VIEW_I64 &&
          module_a.input[4].prefix == 16 && module_a.input[5].prefix == 8);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    int64_t value;
    CHECK(i64_view(&app, 0) == 0 && !pure_app_view_i64(&app, 1, &value) && !pure_app_view_i64(&app, 4, &value));
    double number;
    CHECK(!pure_app_view(&app, 0, &number) && pure_app_view(&app, 3, &number) && number == 0);
    for (int k = 0; k < 3; ++k) CHECK(press(&app, 0) == PURE_OK);
    CHECK(press(&app, 1) == PURE_OK); /* -3 steps */
    CHECK(pure_list_count(app.lists[KI_ITEMS]) == 4 && pure_list_get(app.lists[KI_ITEMS], 0, 0).i64 == -3 * STEP &&
          pure_list_get(app.lists[KI_ITEMS], 1, 0).i64 == 0 && pure_list_get(app.lists[KI_ITEMS], 3, 0).i64 == 2 * STEP);
    CHECK(i64_view(&app, 0) == 0 && i64_view(&app, 1) == 2 * STEP && i64_view(&app, 2) == -3 * STEP &&
          pure_app_view(&app, 3, &number) && number == 4 && i64_view(&app, 4) == -3 * STEP);
    CHECK(press(&app, 1) == PURE_CONFLICT && app.fault == PURE_FAULT_EXISTS); /* -3 steps again */
    for (int k = 0; k < 4; ++k) CHECK(press(&app, 0) == PURE_OK);
    CHECK(app.values[KI_NEXT].i64 == INT64_MAX && !pure_app_view_i64(&app, 0, &value)); /* the sum overflows */
    CHECK(!strcmp(view_text(&app, 5), "9223372036854775807"));
    CHECK(press(&app, 0) == PURE_INVALID && app.fault == PURE_FAULT_OVERFLOW);
    CHECK(pure_list_count(app.lists[KI_ITEMS]) == 8 && app.values[KI_NEXT].i64 == INT64_MAX && app.values[KI_N].num == 7);
    CHECK(press(&app, 3) == PURE_OK && app.values[KI_FOUND].num == 1);
    CHECK(press(&app, 2) == PURE_OK && i64_view(&app, 4) == 0);
    /* A message's i64 is 8 bytes, a send's too. */
    unsigned char payload[16];
    int64_t least = INT64_MIN;
    double qty = 2.5;
    memcpy(payload, &least, 8);
    memcpy(payload + 8, &qty, 8);
    CHECK(pure_app_message(&app, 4, (PureSpan){payload, 16}) == PURE_OK && i64_view(&app, 2) == INT64_MIN);
    pure_app_finish(&app);
    Outbox o = outbox_of(&app);
    CHECK(o.count == 1 && o.items[0].size == 8 && !memcmp(o.items[0].payload, &least, 8));
    pure_app_stop(&app);

    /* Recast by name: a u32 widens to an i64; to and from numbers only where the value fits. */
    PureField wide[2] = {{"id", PURE_FIELD_I64, 0, 0}, {"n", PURE_FIELD_NUMBER, 0, 0}};
    PureField narrow[2] = {{"id", PURE_FIELD_NUMBER, 0, 0}, {"n", PURE_FIELD_I64, 0, 0}};
    PureField small[1] = {{"id", PURE_FIELD_U32, 0, 0}};
    CHECK(pure_fields_lay_out(wide, 2) == 16 && pure_fields_lay_out(narrow, 2) == 16 && pure_fields_lay_out(small, 1) == 4);
    unsigned char given[16], *made;
    size_t size;
    int64_t id = INT64_C(9007199254740993);
    double n = 2.5;
    memcpy(given, &id, 8);
    memcpy(given + 8, &n, 8);
    CHECK(pure_send_recast(wide, 2, narrow, 2, (PureSpan){given, 16}, &made, &size) == PURE_OK && size == 16);
    double read_id;
    int64_t read_n;
    memcpy(&read_id, made, 8);
    memcpy(&read_n, made + 8, 8);
    CHECK(read_id == 0 && read_n == 0); /* 2^53 + 1 is no number, 2.5 no i64 */
    free(made);
    uint32_t u = UINT32_MAX;
    CHECK(pure_send_recast(small, 1, wide, 2, (PureSpan){(unsigned char *)&u, 4}, &made, &size) == PURE_OK && size == 16);
    memcpy(&id, made, 8);
    CHECK(id == UINT32_MAX);
    free(made);
    static const unsigned char u32_id[] = {1, PURE_FIELD_U32, 2, 'i', 'd'}, number_id[] = {1, PURE_FIELD_NUMBER, 2, 'i', 'd'};
    CHECK(pure_module_takes(&module_a, 4, u32_id, sizeof(u32_id)) && !pure_module_takes(&module_a, 4, number_id, sizeof(number_id)));

    /* What mixes i64s and numbers is refused. */
    const struct { O code[4]; uint32_t count; const char *reason; } refused[] = {
        {{{C, 0, 1}, {C, 0, 2}, {IADD, 0, 0}, {ST, 1, 0}}, 4, "operand type"},
        {{IC(1), IC(2), {ADD, 0, 0}, {ST, 1, 0}}, 4, "operand type"},
        {{IC(1), {ST, 0, 0}}, 2, "operand type"},
        {{{C, 0, 1}, {ST, 1, 0}}, 2, "operand type"},
        {{IC(1), IC(2), {ICMP, PURE_NOT_EQUAL + 1, 0}, {ST, 2, 0}}, 4, "operand names no such"},
        {{IC(1), IC(2), {LT, 0, 0}, {ST, 2, 0}}, 4, "operand type"},
        {{IC(1), {JZ, 2, 0}}, 2, "operand type"},
        {{{C, 0, 1}, {NFROM, 0, 0}, {ST, 0, 0}}, 3, "operand type"},
        {{IC(1), {IFROM, 0, 0}, {ST, 1, 0}}, 3, "operand type"},
        {{{C, 0, 1}, {LOCAL_S, 3u << 8, 0}}, 2, "operand type"},
        {{IC(1), {LOCAL_S, LOCAL(0, -1), 0}}, 2, "operand type"},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        static const S nums[] = {{"n", 0}};
        static const T others[] = {{"i", PURE_STATE_I64, 0}, {"b", PURE_STATE_BOOL, 0}};
        static const I inputs[] = {KEY("go", "KeyG")};
        H handler = {1, 0, refused[k].count};
        Spec bad = {nums, 1, inputs, 1, NULL, 0, &handler, 1, refused[k].code, refused[k].count, NULL, 0, others, 2, NULL, 0,
                    NULL, 0, NULL, 0, NULL, 0};
        if (load(bad, &module_b) != PURE_INVALID || !strstr(error, refused[k].reason)) {
            fprintf(stderr, "i64 refusal %zu: expected '%s', got '%s'\n", k, refused[k].reason, error);
            abort();
        }
    }
    /* A fold's value is a number or an i64 as its kind says; count and first take no i64. */
    O sum_number[] = {{FOLD, FOLDING(PURE_FOLD_SUM | PURE_FOLD_INTEGER, KI_ITEMS, 3), 0}, {ROW, KI_ITEMS, 0},
                      {IG, ITEM(KI_ITEMS, 1), 0}, {C, 1, 1}};
    O sum_i64[] = {{FOLD, FOLDING(PURE_FOLD_SUM, KI_ITEMS, 3), 0}, {ROW, KI_ITEMS, 0}, {IG, ITEM(KI_ITEMS, 0), 0}, {C, 1, 1}};
    O count_i64[] = {{FOLD, FOLDING(PURE_FOLD_COUNT | PURE_FOLD_INTEGER, KI_ITEMS, 1), 0}, {C, 1, 1}};
    V as_i64 = {"v", 0, 4 | I64_VIEW}, as_number = {"v", 0, 4}, as_count = {"v", 0, 2};
    Spec bad = spec;
    bad.h = NULL, bad.nh = 0, bad.tv = NULL, bad.ntv = 0, bad.nv = 1;
    bad.o = sum_number, bad.no = 4, bad.v = &as_i64;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "fold block must leave an i64 and a bool"));
    bad.o = sum_i64, bad.v = &as_number;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "fold block must leave a number and a bool"));
    bad.o = count_i64, bad.no = 2, bad.v = &as_count;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "operand names no such"));

    /* Replaced: a number, a bool and an i64 carry over each other where the value fits, else take the default. */
    static const S was_nums[] = {{"x", 5}, {"y", 2.5}};
    static const T was_others[] = {{"w", PURE_STATE_I64, 7}, {"v", PURE_STATE_I64, 0}, {"rows", 3, 0}};
    static const RF was_fields[] = {{"a", 0, 0}};
    static const R was_records[] = {{"Row", was_fields, 1}};
    static const S now_nums[] = {{"w", 3}};
    static const T now_others[] = {{"x", PURE_STATE_I64, (uint32_t)-1}, {"y", PURE_STATE_I64, (uint32_t)-2},
                                   {"v", PURE_STATE_BOOL, 0}, {"rows", 3, 0}};
    static const RF now_fields[] = {{"a", 3, 9}};
    static const R now_records[] = {{"Row", now_fields, 1}};
    Spec was = {was_nums, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, was_others, 3, NULL, 0, NULL, 0, was_records, 1, NULL, 0};
    Spec now = {now_nums, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, now_others, 4, NULL, 0, NULL, 0, now_records, 1, NULL, 0};
    CHECK(load(was, &module_a) == PURE_OK && load(now, &module_b) == PURE_OK);
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && app.values[2].i64 == 7);
    app.values[3].i64 = INT64_C(9007199254740993);
    static const double rows[] = {3, 2.5, -0.0, 1e300};
    for (size_t k = 0; k < LEN(rows); ++k) CHECK(pure_list_insert(app.lists[4], k, (PureCell[]){{.num = rows[k]}}, NULL) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK);
    /* now: w (a number), x, y (i64s), v (a bool), rows of i64s */
    CHECK(app.values[0].num == 7 && app.values[1].i64 == 5 && app.values[2].i64 == -2 && app.values[3].num == 0);
    static const int64_t migrated[] = {3, 9, 0, 9};
    for (size_t k = 0; k < LEN(migrated); ++k) CHECK(pure_list_get(app.lists[4], k, 0).i64 == migrated[k]);
    app.values[3].num = 1; /* v true: an i64 1 when it goes back */
    CHECK(pure_app_replace(&app, &module_a) == PURE_OK);
    CHECK(app.values[0].num == 5 && app.values[1].num == -2 && app.values[2].i64 == 7 && app.values[3].i64 == 1);
    for (size_t k = 0; k < LEN(migrated); ++k) CHECK(pure_list_get(app.lists[4], k, 0).num == (double)migrated[k]);
    pure_app_stop(&app);

    /* Stored: random adds, drops and asks, restarting now and then, as in memory; extremes logged and imaged. */
    static const char *const none[] = {""};
    unsigned long checkpoints = pure_save_test_checkpoints;
    for (uint32_t seed = 1; seed <= 3; ++seed) stored_equivalence(keyed_i64_spec(code), none, 1, seed * 0x2545f491u);
    printf("{\"integers\":{\"cases\":%zu,\"refused\":%zu,\"checkpoints\":%lu}}\n", LEN(cases), LEN(refused) + 3,
           pure_save_test_checkpoints - checkpoints);
}

/* ---- Bits and bytes (docs/design/027, stage 1) ---------------------------
 * I64_BITS works on integers in two's complement without end: a left shift
 * past the range fails as overflow, a right shift rounds down, a shift
 * outside 0-63 fails as limit. BYTE_AT reads the byte at a whole position
 * of any bytes value (here a constant's and a text state's), BYTES_OF makes
 * the bytes of a list of one i64, INDEX_AT finds a list's item by position,
 * failing where there is none. */
enum { BITS = PURE_OP_I64_BITS, BAT = PURE_OP_BYTE_AT, BOF = PURE_OP_BYTES_OF, XAT = PURE_OP_INDEX_AT };

/* Code run as a key's handler over n (a number), note (text "Az\xc3\xa9"),
 * bytes (a list of Byte { v: i64 }), i (an i64) and said (text): the fault,
 * and n, i, said and the list's count after it. */
typedef struct { PureFault fault; double n; int64_t i; char said[64]; size_t count; } Byted;
static Byted run_bytes(const O *code, uint32_t count) {
    static const S nums[] = {{"n", 0}};
    static const T others[] = {{"note", 1, 0}, {"bytes", 3, 0}, {"i", PURE_STATE_I64, 0}, {"said", 1, 1}};
    static const RF byte_fields[] = {{"v", 3, 0}};
    static const R records[] = {{"Byte", byte_fields, 1}};
    static const char *const constants[] = {"Az\xc3\xa9", ""};
    static const I inputs[] = {KEY("go", "KeyG")};
    H handler = {1, 0, count};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, count, NULL, 0, others, LEN(others), constants,
                 LEN(constants), NULL, 0, records, 1, NULL, 0};
    if (load(spec, &module_b) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    Byted ran = {press(&app, 0) == PURE_OK ? PURE_FAULT_NONE : app.fault, app.values[0].num,
                 app.values[3].i64, {0}, pure_list_count(app.lists[2])};
    snprintf(ran.said, sizeof(ran.said), "%s", state_text(&app, 4));
    pure_app_stop(&app);
    return ran;
}

static void bits_and_bytes(void) {
    enum { AND = PURE_BITS_AND, OR = PURE_BITS_OR, XOR = PURE_BITS_XOR, LEFT = PURE_BITS_LEFT, RIGHT = PURE_BITS_RIGHT };
    static const struct { uint32_t how; int64_t a, b; PureFault fault; int64_t result; } cases[] = {
        {AND, 0xF0F0, 0x0FF0, PURE_FAULT_NONE, 0x00F0}, {AND, -1, 5, PURE_FAULT_NONE, 5},
        {AND, INT64_MIN, -1, PURE_FAULT_NONE, INT64_MIN}, {AND, -8, 0xFF, PURE_FAULT_NONE, 0xF8},
        {OR, 0xF000, 0x000F, PURE_FAULT_NONE, 0xF00F}, {OR, -8, 3, PURE_FAULT_NONE, -5},
        {XOR, 5, -1, PURE_FAULT_NONE, -6}, {XOR, 0x55, 0xFF, PURE_FAULT_NONE, 0xAA}, {XOR, INT64_MAX, -1, PURE_FAULT_NONE, INT64_MIN},
        {LEFT, 1, 62, PURE_FAULT_NONE, INT64_C(1) << 62}, {LEFT, 1, 63, PURE_FAULT_OVERFLOW, 0},
        {LEFT, -1, 63, PURE_FAULT_NONE, INT64_MIN}, {LEFT, 3, 62, PURE_FAULT_OVERFLOW, 0}, {LEFT, 0, 63, PURE_FAULT_NONE, 0},
        {LEFT, 0x80000000, 32, PURE_FAULT_OVERFLOW, 0}, {LEFT, 0xFFFFFFFF, 7, PURE_FAULT_NONE, INT64_C(0x7FFFFFFF80)},
        {LEFT, -3, 2, PURE_FAULT_NONE, -12}, {LEFT, 5, -1, PURE_FAULT_LIMIT, 0}, {LEFT, 5, 64, PURE_FAULT_LIMIT, 0},
        {RIGHT, 7, 1, PURE_FAULT_NONE, 3}, {RIGHT, -7, 1, PURE_FAULT_NONE, -4}, {RIGHT, INT64_MIN, 63, PURE_FAULT_NONE, -1},
        {RIGHT, -1, 63, PURE_FAULT_NONE, -1}, {RIGHT, 1, 63, PURE_FAULT_NONE, 0}, {RIGHT, INT64_MAX, 0, PURE_FAULT_NONE, INT64_MAX},
        {RIGHT, 5, 64, PURE_FAULT_LIMIT, 0}, {RIGHT, 5, -64, PURE_FAULT_LIMIT, 0},
    };
    for (size_t k = 0; k < LEN(cases); ++k) {
        O code[] = {IC(cases[k].a), IC(cases[k].b), {BITS, cases[k].how, 0}, {ST, 1, 0}};
        Ran ran = run_code(code, LEN(code));
        if (ran.fault != cases[k].fault || ran.values[1].i64 != (cases[k].fault ? 0 : cases[k].result)) {
            fprintf(stderr, "bits case %zu: fault %d, %" PRId64 "\n", k, (int)ran.fault, ran.values[1].i64);
            abort();
        }
    }
    /* A byte at a position: of a constant's bytes, of a text state's, by a number or an i64. */
    static const struct { uint32_t text_state; uint32_t as_i64; double at; PureFault fault; int64_t byte; } reads[] = {
        {0, 0, 0, PURE_FAULT_NONE, 'A'}, {0, 0, 3, PURE_FAULT_NONE, 0xA9}, {0, 1, 2, PURE_FAULT_NONE, 0xC3},
        {0, 0, 4, PURE_FAULT_LIMIT, 0}, {0, 0, -1, PURE_FAULT_LIMIT, 0}, {0, 0, 1.5, PURE_FAULT_LIMIT, 0},
        {0, 1, 4, PURE_FAULT_LIMIT, 0}, {0, 1, -1, PURE_FAULT_LIMIT, 0}, {1, 0, 1, PURE_FAULT_NONE, 'z'},
        {1, 1, 3, PURE_FAULT_NONE, 0xA9}, {1, 0, 4, PURE_FAULT_LIMIT, 0},
    };
    for (size_t k = 0; k < LEN(reads); ++k) {
        O position = reads[k].as_i64 ? IC((int64_t)reads[k].at) : (O){C, 0, reads[k].at};
        O code[] = {reads[k].text_state ? (O){TL, 1, 0} : (O){TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, position,
                    {BAT, reads[k].as_i64, 0}, {ST, 3, 0}};
        Byted ran = run_bytes(code, LEN(code));
        if (ran.fault != reads[k].fault || ran.i != reads[k].byte) {
            fprintf(stderr, "byte read %zu: fault %d, %" PRId64 "\n", k, (int)ran.fault, ran.i);
            abort();
        }
    }
    /* Bytes of a list of one i64: said = text(bytes(list)); a value past a byte fails and leaves nothing. */
    O made[] = {IC('H'), {LA, 2, 0}, IC('i'), {LA, 2, 0}, {BOF, 2, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    Byted ran = run_bytes(made, LEN(made));
    CHECK(ran.fault == PURE_FAULT_NONE && !strcmp(ran.said, "Hi") && ran.count == 2);
    O none[] = {{BOF, 2, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    ran = run_bytes(none, LEN(none));
    CHECK(ran.fault == PURE_FAULT_NONE && !strcmp(ran.said, "") && ran.count == 0);
    O past[] = {IC('H'), {LA, 2, 0}, IC(256), {LA, 2, 0}, {BOF, 2, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    ran = run_bytes(past, LEN(past));
    CHECK(ran.fault == PURE_FAULT_LIMIT && !strcmp(ran.said, "") && ran.count == 0);
    O negative[] = {IC(-1), {LA, 2, 0}, {BOF, 2, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    CHECK(run_bytes(negative, LEN(negative)).fault == PURE_FAULT_LIMIT);
    /* An item by position: i = bytes[at].v, where there is one. */
    static const struct { double at; PureFault fault; int64_t v; } items[] = {
        {0, PURE_FAULT_NONE, 7}, {1, PURE_FAULT_NONE, 9}, {2, PURE_FAULT_NOT_FOUND, 0}, {-1, PURE_FAULT_NOT_FOUND, 0},
        {0.5, PURE_FAULT_LIMIT, 0}};
    for (size_t k = 0; k < LEN(items); ++k) {
        O code[] = {IC(7), {LA, 2, 0}, IC(9), {LA, 2, 0}, {C, 0, items[k].at}, {XAT, 2, 0}, {IG, ITEM(2, 0), 0}, {ST, 3, 0}};
        Byted at = run_bytes(code, LEN(code));
        CHECK(at.fault == items[k].fault && at.i == items[k].v && at.count == (items[k].fault ? 0 : 2));
    }
    /* Refused: bits of numbers or of no such kind, a byte of a text, by a position of the other type or of no such kind,
     * bytes of a number state, an item by an i64's position. */
    const O refused[][4] = {
        {{C, 0, 1}, {C, 0, 2}, {BITS, AND, 0}, {ST, 0, 0}}, {IC(1), IC(2), {BITS, RIGHT + 1, 0}, {ST, 3, 0}},
        {{TK, 0, 0}, {C, 0, 0}, {BAT, 0, 0}, {ST, 3, 0}}, {{TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, IC(0), {BAT, 0, 0}},
        {{TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {C, 0, 0}, {BAT, 2, 0}}, {{BOF, 0, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}},
        {IC(0), {XAT, 2, 0}, {IG, ITEM(2, 0), 0}, {ST, 3, 0}},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        static const S nums[] = {{"n", 0}};
        static const T others[] = {{"note", 1, 0}, {"bytes", 3, 0}, {"i", PURE_STATE_I64, 0}, {"said", 1, 1}};
        static const RF byte_fields[] = {{"v", 3, 0}};
        static const R records[] = {{"Byte", byte_fields, 1}};
        static const char *const constants[] = {"Az\xc3\xa9", ""};
        static const I inputs[] = {KEY("go", "KeyG")};
        uint32_t length = k == 5 ? 3 : 4;
        H handler = {1, 0, length};
        Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, refused[k], length, NULL, 0, others, LEN(others), constants,
                     LEN(constants), NULL, 0, records, 1, NULL, 0};
        if (load(spec, &module_b) == PURE_OK) { fprintf(stderr, "bits and bytes: refused %zu loaded\n", k); abort(); }
    }
    printf("{\"bits_and_bytes\":{\"bits\":%zu,\"reads\":%zu,\"refused\":%zu}}\n", LEN(cases), LEN(reads), LEN(refused));
}

/* ---- Bytes alone as a state (docs/design/028) ----------------------------
 * A bytes state is held as a text is (one draft) and read and set whole as
 * bytes, UTF-8 asked of none of it: 0xff and 0x00 kept across a restart.
 * Text and bytes of a name carry over each other when exact, on a replace
 * and on a start from a store: a text always, bytes when UTF-8, else the
 * initial value (the values record marks a bytes state, so a text's bytes
 * that are no UTF-8 are a move, not a store gone wrong). Refused: an anchor
 * in it, a cursor's op on it, a text set into it, its bytes into a text. */
typedef struct { unsigned char *at; size_t used; } Gathered64;
static bool gathered64(void *context, PureSpan span) {
    Gathered64 *g = context;
    if (g->used + span.size > 64) return false;
    if (span.size) memcpy(g->at + g->used, span.data, span.size);
    g->used += span.size;
    return true;
}
static size_t draft_bytes(const PureApp *app, uint32_t state, unsigned char *out) {
    Gathered64 g = {out, 0};
    return pure_draft_read(app->texts[state], 0, pure_draft_size(app->texts[state]), gathered64, &g) == PURE_OK ? g.used
                                                                                                               : (size_t)-1;
}

static void bytes_states(void) {
    enum { TS = PURE_OP_TEXT_SET, CAT_ = PURE_OP_CONCAT, BYTE_ = PURE_OP_BYTE, LEN_ = PURE_OP_LEN, CH = PURE_OP_CHARS };
    static const S nums[] = {{"n", 0}};
    static const char *const constants[] = {"Az\xc3\xa9", ""};
    static const I inputs[] = {KEY("go", "KeyG"), KEY("set", "KeyS")};
    static const H handlers[] = {{1, 0, 11}, {3, 11, 6}}, text_handlers[] = {{1, 0, 3}, {3, 3, 5}};
    /* As bytes: go appends ff 00 (n its length), set gives it "Az\xc3\xa9"'s bytes. */
    const O as_bytes[] = {{TL, 1, 0}, IC(0xFF), {BYTE_, 0, 0}, {CAT_, 1, 0}, IC(0), {BYTE_, 0, 0}, {CAT_, 1, 0}, {TS, 1, 0},
                          {TL, 1, 0}, {LEN_, 0, 0}, {ST, 0, 0},
                          {TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {TS, 1, 0}, {TL, 1, 0}, {LEN_, 0, 0}, {ST, 0, 0}};
    /* As a text: go counts its characters, set gives it "Az\xc3\xa9". */
    static const O as_text[] = {{TL, 1, 0}, {CH, 0, 0}, {ST, 0, 0}, {TK, 0, 0}, {TS, 1, 0}, {TL, 1, 0}, {CH, 0, 0}, {ST, 0, 0}};
    static const T bytes_state[] = {{"data", T_BYTES_STATE, 1}}, text_state[] = {{"data", 1, 1}};
    Spec bytes_spec = {nums, 1, inputs, 2, NULL, 0, handlers, 2, as_bytes, LEN(as_bytes), NULL, 0, bytes_state, 1, constants,
                       2, NULL, 0, NULL, 0, NULL, 0};
    Spec text_spec = {nums, 1, inputs, 2, NULL, 0, text_handlers, 2, as_text, LEN(as_text), NULL, 0, text_state, 1, constants,
                      2, NULL, 0, NULL, 0, NULL, 0};
    static PureModule bytes_module, text_module;
    if (load(bytes_spec, &bytes_module) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    if (load(text_spec, &text_module) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(bytes_module.state_type[1] == PURE_STATE_TEXT && bytes_module.state_flags[1] & PURE_TEXT_BYTES &&
          !(text_module.state_flags[1] & PURE_TEXT_BYTES));
    unsigned char got[64];
    static const unsigned char twice[] = {0xFF, 0, 0xFF, 0}, word[] = {'A', 'z', 0xC3, 0xA9};
    /* Stored: 0xff and 0x00 kept across a restart. */
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &bytes_module, pure_tree_data(path)) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK && app.values[0].num == 4);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &bytes_module, pure_tree_data(path)) == PURE_OK);
    CHECK(draft_bytes(&app, 1, got) == 4 && !memcmp(got, twice, 4));
    pure_app_stop(&app);
    /* Bytes to a text across a start: no UTF-8, the record says bytes: its initial value (not a store gone wrong). */
    CHECK(pure_app_start(&app, &text_module, pure_tree_data(path)) == PURE_OK);
    CHECK(pure_draft_size(app.texts[1]) == 0 && press(&app, 1) == PURE_OK && app.values[0].num == 3);
    pure_app_stop(&app);
    /* Back to bytes: the text's bytes; then ff 00 after them; then to a text again: no UTF-8 now, initial again. */
    CHECK(pure_app_start(&app, &bytes_module, pure_tree_data(path)) == PURE_OK);
    CHECK(draft_bytes(&app, 1, got) == 4 && !memcmp(got, word, 4) && press(&app, 0) == PURE_OK && app.values[0].num == 6);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &text_module, pure_tree_data(path)) == PURE_OK && pure_draft_size(app.texts[1]) == 0);
    pure_app_stop(&app);
    /* Bytes that are UTF-8 become the text. */
    CHECK(pure_app_start(&app, &bytes_module, pure_tree_data(path)) == PURE_OK && press(&app, 1) == PURE_OK);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &text_module, pure_tree_data(path)) == PURE_OK);
    CHECK(!strcmp(state_text(&app, 1), "Az\xc3\xa9") && press(&app, 0) == PURE_OK && app.values[0].num == 3);
    pure_app_stop(&app);
    remove_store(path);
    /* In memory, by replace: bytes that are no UTF-8 become a new text; UTF-8 ones the text; a text the bytes. */
    CHECK(pure_app_start(&app, &bytes_module, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK);
    CHECK(pure_app_replace(&app, &text_module) == PURE_OK && pure_draft_size(app.texts[1]) == 0);
    CHECK(press(&app, 1) == PURE_OK && pure_app_replace(&app, &bytes_module) == PURE_OK);
    CHECK(draft_bytes(&app, 1, got) == 4 && !memcmp(got, word, 4) && press(&app, 1) == PURE_OK);
    CHECK(pure_app_replace(&app, &text_module) == PURE_OK && !strcmp(state_text(&app, 1), "Az\xc3\xa9"));
    pure_app_stop(&app);
    /* Refused: a text set into it, its bytes into a text, a cursor's op on it, an anchor in it. */
    const O refused[][2] = {
        {{TK, 0, 0}, {TS, 1, 0}},                              /* a text into the bytes state */
        {{PURE_OP_CUR_START, 1, 0}, {PURE_OP_TEXT_LINE, 1, 0}}, /* a cursor of it */
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        H handler = {1, 0, 2};
        Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, refused[k], 2, NULL, 0, bytes_state, 1, constants, 2, NULL, 0,
                     NULL, 0, NULL, 0};
        if (load(spec, &module_b) == PURE_OK) { fprintf(stderr, "bytes states: refused %zu loaded\n", k); abort(); }
    }
    static const O into_text[] = {{TL, 1, 0}, {TS, 2, 0}, {C, 0, 0}}; /* the bytes state's bytes into a text */
    static const T both[] = {{"data", T_BYTES_STATE, 1}, {"note", 1, 1}};
    H handler = {1, 0, 2};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, into_text, 2, NULL, 0, both, 2, constants, 2, NULL, 0, NULL, 0, NULL, 0};
    CHECK(load(spec, &module_b) != PURE_OK);
    static const T anchored[] = {{"data", T_BYTES_STATE, 1}, {"at", PURE_STATE_CURSOR, 1}};
    static const O nothing[] = {{C, 0, 0}, {ST, 0, 0}};
    Spec with_anchor = {nums, 1, inputs, 1, NULL, 0, &handler, 1, nothing, 2, NULL, 0, anchored, 2, constants, 2, NULL, 0, NULL, 0,
                        NULL, 0};
    CHECK(load(with_anchor, &module_b) != PURE_OK);
    printf("{\"bytes_states\":{\"starts\":7,\"replaces\":3,\"refused\":%zu}}\n", LEN(refused) + 2);
}

/* ---- Bytes compared (after research 140's DNS and HTTP) --------------------
 * TEXT_COMPARE with PURE_COMPARE_BYTES relates two bytes by their bytes, as
 * it relates texts (a shorter before a longer it begins), UTF-8 asked of
 * neither; without the bit it takes texts alone, with it bytes alone. */
static void bytes_compared(void) {
    enum { CMP = PURE_OP_TEXT_COMPARE, BF = PURE_OP_BYTES_FROM, JZ_ = PURE_OP_JZ, BYTE_ = PURE_OP_BYTE, B = PURE_COMPARE_BYTES };
    const O word = {TK, 0, 0}, none = {TK, 1, 0}; /* "Az\xc3\xa9" and "" */
    const struct { O a[2], b[2]; uint32_t relation; double holds; } cases[] = {
        {{word, {BF, 0, 0}}, {word, {BF, 0, 0}}, PURE_EQUAL, 1},
        {{word, {BF, 0, 0}}, {none, {BF, 0, 0}}, PURE_GREATER, 1},
        {{none, {BF, 0, 0}}, {word, {BF, 0, 0}}, PURE_LESS, 1},
        {{none, {BF, 0, 0}}, {none, {BF, 0, 0}}, PURE_LESS_EQUAL, 1},
        {{IC(0xFF), {BYTE_, 0, 0}}, {word, {BF, 0, 0}}, PURE_GREATER, 1},           /* no UTF-8: 0xff after 'A' */
        {{IC(0xFF), {BYTE_, 0, 0}}, {IC(0xFF), {BYTE_, 0, 0}}, PURE_NOT_EQUAL, 0},
        {{word, {BF, 0, 0}}, {IC('A'), {BYTE_, 0, 0}}, PURE_GREATER_EQUAL, 1},      /* longer, the same first byte */
        {{word, {BF, 0, 0}}, {IC('A'), {BYTE_, 0, 0}}, PURE_EQUAL, 0},
    };
    for (size_t k = 0; k < LEN(cases); ++k) {
        O code[] = {cases[k].a[0], cases[k].a[1], cases[k].b[0], cases[k].b[1], {CMP, cases[k].relation | B, 0}, {JZ_, 8, 0},
                    {C, 0, 1}, {ST, 0, 0}};
        Byted ran = run_bytes(code, LEN(code));
        if (ran.fault != PURE_FAULT_NONE || ran.n != cases[k].holds) {
            fprintf(stderr, "bytes compared %zu: fault %d, %g\n", k, (int)ran.fault, ran.n);
            abort();
        }
    }
    /* Refused: the bit on texts, no bit on bytes, a text with bytes, a relation past NE. */
    const O refused[][5] = {
        {word, none, {CMP, PURE_EQUAL | B, 0}, {JZ_, 5, 0}, {C, 0, 1}},
        {word, {BF, 0, 0}, none, {BF, 0, 0}, {CMP, PURE_EQUAL, 0}},
        {word, {BF, 0, 0}, none, {CMP, PURE_EQUAL | B, 0}, {JZ_, 5, 0}},
        {word, {BF, 0, 0}, none, {BF, 0, 0}, {CMP, (PURE_NOT_EQUAL + 1) | B, 0}},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        static const S nums[] = {{"n", 0}};
        static const T others[] = {{"note", 1, 0}, {"bytes", 3, 0}, {"i", PURE_STATE_I64, 0}, {"said", 1, 1}};
        static const RF byte_fields[] = {{"v", 3, 0}};
        static const R records[] = {{"Byte", byte_fields, 1}};
        static const char *const constants[] = {"Az\xc3\xa9", ""};
        static const I inputs[] = {KEY("go", "KeyG")};
        H handler = {1, 0, 5};
        Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, refused[k], 5, NULL, 0, others, LEN(others), constants,
                     LEN(constants), NULL, 0, records, 1, NULL, 0};
        if (load(spec, &module_b) == PURE_OK) { fprintf(stderr, "bytes compared: refused %zu loaded\n", k); abort(); }
    }
    printf("{\"bytes_compared\":{\"cases\":%zu,\"refused\":%zu}}\n", LEN(cases), LEN(refused));
}

/* ---- Formats, slices and values held by name (docs/design/027, stage 2a) --
 * NUM_TEXT writes a number, a bool or an i64 in a width, with zeros or
 * spaces, in a base or with fixed digits, or an integer in minor units
 * (money's: 1234 at two digits is 12.34); an integer's form fails as limit
 * on a number that is not whole. BYTES_SLICE takes whole positions inside
 * the value; BYTE makes one byte. BYTES_LOAD and BYTES_STORE keep bytes
 * and texts by name for the event (a text's slots hold text alone): set,
 * appended, set to a part of itself, counted in the room, empty at the next
 * event; a reply of one is kept as it was. */
enum { NTX = PURE_OP_NUM_TEXT, SLC = PURE_OP_BYTES_SLICE, BYT = PURE_OP_BYTE, HLD = PURE_OP_BYTES_LOAD, HST = PURE_OP_BYTES_STORE };
#define FMT(type, width, zeros, form, digits) ((uint32_t)(type) | (uint32_t)(width) << PURE_FORMAT_WIDTH | \
    ((zeros) ? (uint32_t)PURE_FORMAT_ZEROS : 0) | (uint32_t)(form) << PURE_FORMAT_FORM | (uint32_t)(digits) << PURE_FORMAT_DIGITS)

static void formats_and_held(void) {
    static const struct { int i64; double value; uint32_t format; PureFault fault; const char *text; } shown[] = {
        {1, 255, FMT(2, 0, 0, PURE_FORMAT_HEX, 0), PURE_FAULT_NONE, "ff"},
        {1, 255, FMT(2, 8, 1, PURE_FORMAT_HEX, 0), PURE_FAULT_NONE, "000000ff"},
        {1, -255, FMT(2, 6, 1, PURE_FORMAT_HEX_UPPER, 0), PURE_FAULT_NONE, "-000FF"},
        {1, -5, FMT(2, 4, 0, PURE_FORMAT_DECIMAL, 0), PURE_FAULT_NONE, "  -5"},
        {1, 5, FMT(2, 0, 0, PURE_FORMAT_BINARY, 0), PURE_FAULT_NONE, "101"},
        {1, 8, FMT(2, 0, 0, PURE_FORMAT_OCTAL, 0), PURE_FAULT_NONE, "10"},
        {1, 0, FMT(2, 3, 1, PURE_FORMAT_PLAIN, 0), PURE_FAULT_NONE, "000"},
        {0, 2.5, FMT(0, 0, 0, PURE_FORMAT_FIXED, 3), PURE_FAULT_NONE, "2.50"},
        {0, 1.005, FMT(0, 0, 0, PURE_FORMAT_FIXED, 3), PURE_FAULT_NONE, "1.00"}, /* the binary value is below 1.005 */
        {0, -0.0, FMT(0, 0, 0, PURE_FORMAT_FIXED, 2), PURE_FAULT_NONE, "0.0"},
        {0, -1.25, FMT(0, 7, 1, PURE_FORMAT_FIXED, 2), PURE_FAULT_NONE, "-0001.2"},
        {0, 3, FMT(0, 0, 0, PURE_FORMAT_FIXED, 0), PURE_FAULT_NONE, "3.000000"},
        {0, 0.1, FMT(0, 6, 0, PURE_FORMAT_PLAIN, 0), PURE_FAULT_NONE, "   0.1"},
        {0, 42, FMT(0, 0, 0, PURE_FORMAT_HEX, 0), PURE_FAULT_NONE, "2a"},
        {0, 2.5, FMT(0, 0, 0, PURE_FORMAT_HEX, 0), PURE_FAULT_LIMIT, ""},
        {0, 1, FMT(1, 6, 0, PURE_FORMAT_PLAIN, 0), PURE_FAULT_NONE, "  true"},
        /* Money's form (027's stage 5): an integer in minor units, its last digits after a point. */
        {1, 1234, FMT(2, 0, 0, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_NONE, "12.34"},
        {1, -5, FMT(2, 0, 0, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_NONE, "-0.05"},
        {1, 0, FMT(2, 0, 0, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_NONE, "0.00"},
        {1, -5, FMT(2, 7, 1, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_NONE, "-000.05"},
        {1, 100, FMT(2, 6, 0, PURE_FORMAT_DECIMAL, 2), PURE_FAULT_NONE, "  10.0"},
        {1, 7, FMT(2, 0, 0, PURE_FORMAT_DECIMAL, 1), PURE_FAULT_NONE, "7"},
        {1, 5, FMT(2, 0, 0, PURE_FORMAT_DECIMAL, 26), PURE_FAULT_NONE, "0.0000000000000000000000005"},
        {1, -0x1p63, FMT(2, 0, 0, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_NONE, "-92233720368547758.08"},
        {0, 1234, FMT(0, 0, 0, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_NONE, "12.34"},
        {0, 12.5, FMT(0, 0, 0, PURE_FORMAT_DECIMAL, 3), PURE_FAULT_LIMIT, ""},
    };
    for (size_t k = 0; k < LEN(shown); ++k) {
        O value = shown[k].i64 ? IC((int64_t)shown[k].value) : (O){C, shown[k].format & 3, shown[k].value};
        O code[] = {value, {NTX, shown[k].format, 0}, {PURE_OP_TEXT_SET, 4, 0}};
        Byted ran = run_bytes(code, LEN(code));
        if (ran.fault != shown[k].fault || strcmp(ran.said, shown[k].text)) {
            fprintf(stderr, "format %zu: fault %d, '%s'\n", k, (int)ran.fault, ran.said);
            abort();
        }
    }
    /* Slices of a constant's bytes ("Az\xc3\xa9") and of a text state's, by numbers or i64s; one byte. */
    static const struct { uint32_t text_state, as_i64; double from, to; PureFault fault; const char *text; } slices[] = {
        {0, 0, 0, 2, PURE_FAULT_NONE, "Az"}, {0, 1, 2, 4, PURE_FAULT_NONE, "\xc3\xa9"}, {1, 0, 1, 1, PURE_FAULT_NONE, ""},
        {1, 1, 0, 4, PURE_FAULT_NONE, "Az\xc3\xa9"}, {0, 0, 2, 1, PURE_FAULT_LIMIT, ""}, {0, 0, 0, 5, PURE_FAULT_LIMIT, ""},
        {0, 0, 0.5, 2, PURE_FAULT_LIMIT, ""}, {0, 1, -1, 2, PURE_FAULT_LIMIT, ""}, {0, 0, 2, 3, PURE_FAULT_ENCODING, ""},
    };
    for (size_t k = 0; k < LEN(slices); ++k) {
        O from = slices[k].as_i64 ? IC((int64_t)slices[k].from) : (O){C, 0, slices[k].from};
        O to = slices[k].as_i64 ? IC((int64_t)slices[k].to) : (O){C, 0, slices[k].to};
        O code[] = {slices[k].text_state ? (O){TL, 1, 0} : (O){TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, from, to,
                    {SLC, slices[k].as_i64, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
        Byted ran = run_bytes(code, LEN(code));
        CHECK(ran.fault == slices[k].fault && !strcmp(ran.said, slices[k].text));
    }
    O bytes_joined[] = {IC('O'), {BYT, 0, 0}, IC('k'), {BYT, 0, 0}, {CAT, 1, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    CHECK(!strcmp(run_bytes(bytes_joined, LEN(bytes_joined)).said, "Ok"));
    O past[] = {IC(256), {BYT, 0, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    CHECK(run_bytes(past, LEN(past)).fault == PURE_FAULT_LIMIT);
    /* Held: bytes slot 3 set to "Az", appended "Az\xc3\xa9", set to a part of itself, then shown; a text slot. */
    O held[] = {{TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {C, 0, 0}, {C, 0, 2}, {SLC, 0, 0}, {HST, 3, 0},
                {TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {HST, 3 | PURE_HELD_APPEND, 0},
                {HLD, 3, 0}, {HLD, 3, 0}, {CAT, 1, 0}, {HST, 3, 0},                              /* "AzAz\xc3\xa9" twice */
                {HLD, 3, 0}, {C, 0, 1}, {C, 0, 6}, {SLC, 0, 0}, {HST, 3 | PURE_HELD_APPEND, 0},   /* itself, appended */
                {HLD, 3, 0}, {C, 0, 2}, {C, 0, 8}, {SLC, 0, 0}, {HST, 3, 0},                      /* a part of itself */
                {HLD, 3, 0}, {PURE_OP_TEXT_FROM, 0, 0}, {HST, 20, 0}, {HLD, 20, 0}, {PURE_OP_TEXT_SET, 4, 0}};
    Byted ran = run_bytes(held, LEN(held));
    CHECK(ran.fault == PURE_FAULT_NONE && !strcmp(ran.said, "Az\xc3\xa9" "Az"));
    /* Held values start empty each event; doubling past the room fails as memory and leaves nothing. */
    static const S nums[] = {{"n", 0}};
    static const T others[] = {{"note", 1, 0}, {"bytes", 3, 0}, {"i", PURE_STATE_I64, 0}, {"said", 1, 1}};
    static const RF byte_fields[] = {{"v", 3, 0}};
    static const R records[] = {{"Byte", byte_fields, 1}};
    static const char *const constants[] = {"Az\xc3\xa9", ""};
    static const I inputs[] = {KEY("go", "KeyG"), KEY("grow", "KeyH"), {"ask", NULL, PURE_KIND_MESSAGE, NULL, 0}};
    static const O code[] = {
        /* 0 go: held5 = held5 + bytes(note); said = text(held5) */
        {HLD, 5, 0}, {TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {CAT, 1, 0}, {HST, 5, 0}, {HLD, 5, 0}, {PURE_OP_TEXT_FROM, 0, 0},
        {PURE_OP_TEXT_SET, 4, 0},
        /* 8 grow: held6 = bytes(note); for 40 rounds held6 = held6 + held6; said = "x" */
        {TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {HST, 6, 0}, {C, 0, 0}, {C, 0, 40}, {PURE_OP_LOOP, 0 | 2u << 16, 0},
        {HLD, 6, 0}, {HST, 6 | PURE_HELD_APPEND, 0}, {TK, 0, 0}, {PURE_OP_TEXT_SET, 4, 0},
        /* 18 ask: held7 = bytes(note); reply held7; held7 = "" */
        {TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {HST, 7, 0}, {HLD, 7, 0}, {PURE_OP_REPLY, 0, 0}, {TK, 1, 0},
        {PURE_OP_BYTES_FROM, 0, 0}, {HST, 7, 0},
    };
    static const H handlers[] = {{1, 0, 8}, {3, 8, 10}, {5, 18, 8}};
    Spec spec = {nums, 1, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0, others, LEN(others),
                 constants, LEN(constants), NULL, 0, records, 1, NULL, 0};
    if (load(spec, &module_b) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK);
    CHECK(!strcmp(state_text(&app, 4), "Az\xc3\xa9")); /* held5 began empty again */
    CHECK(press(&app, 1) == PURE_BUDGET && app.fault == PURE_FAULT_MEMORY);
    CHECK(!strcmp(state_text(&app, 4), "Az\xc3\xa9")); /* nothing changed */
    CHECK(pure_app_message(&app, 2, (PureSpan){NULL, 0}) == PURE_OK);
    Text replied = {{0}, 0};
    CHECK(pure_app_reply(&app, text_span, &replied) == PURE_OK && !strcmp(replied.text, "Az\xc3\xa9"));
    pure_app_stop(&app);
    /* Refused: bytes into a text's slot, a slot past the last, a format that does not fit its type. */
    const O refused[][3] = {
        {{TK, 0, 0}, {PURE_OP_BYTES_FROM, 0, 0}, {HST, PURE_HELD_TEXT, 0}}, {{TK, 0, 0}, {HST, 3, 0}, {C, 0, 0}},
        {{TK, 0, 0}, {HST, PURE_MODULE_HELD, 0}, {C, 0, 0}}, {{C, 1, 1}, {NTX, FMT(1, 0, 0, PURE_FORMAT_HEX, 0), 0}, {PURE_OP_TEXT_SET, 4, 0}},
        {IC(1), {NTX, FMT(2, 0, 0, PURE_FORMAT_FIXED, 2), 0}, {PURE_OP_TEXT_SET, 4, 0}},
        {IC(1), {NTX, FMT(2, 0, 0, PURE_FORMAT_HEX, 2), 0}, {PURE_OP_TEXT_SET, 4, 0}},
        {{TK, 0, 0}, {TK, 0, 0}, {CAT, 1, 0}},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        H one = {1, 0, 3};
        Spec bad = {nums, 1, inputs, 1, NULL, 0, &one, 1, refused[k], 3, NULL, 0, others, LEN(others), constants,
                    LEN(constants), NULL, 0, records, 1, NULL, 0};
        if (load(bad, &module_b) == PURE_OK) { fprintf(stderr, "formats and held: refused %zu loaded\n", k); abort(); }
    }
    printf("{\"formats_and_held\":{\"formats\":%zu,\"slices\":%zu,\"refused\":%zu}}\n", LEN(shown), LEN(slices), LEN(refused));
}

/* ---- Lists in records (docs/design/027, stage 2b) ------------------------
 * A Node's kids are a list of Leaf. A list made a value (LIST_VALUE) is a
 * copy; a value stored in a second cell shares the list, and an append into
 * either (APPEND_IN) makes that cell's own first; a register (LIST_BIND)
 * reads the list as it was bound, appends after it go to a copy. A value
 * holds its list too (one made, and one read from a cell): an append into a
 * cell another value holds goes to a copy (check.py's module_list_values). */
enum { LV = PURE_OP_LIST_VALUE, BIND = PURE_OP_LIST_BIND, AIN = PURE_OP_APPEND_IN };
#define NEXT_DIGIT(list) {L, 0, 0}, {C, 0, 10}, {MUL, 0, 0}, {LC, list, 0}, {ADD, 0, 0}, {ST, 0, 0}

static void lists_in_records(void) {
    static const S nums[] = {{"n", 0}};
    static const RF leaf_fields[] = {{"v", 3, 0}};
    static const RF node_fields[] = {{"name", 3, 0}, {"kids", 4, 0}}; /* kids: a list of record 0, Leaf */
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Node", node_fields, 2}};
    static const T others[] = {{"let.nodes", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}, {"let.leaves", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.view", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 0}, {"i", PURE_STATE_I64, 0}};
    static const I inputs[] = {KEY("go", "KeyG")};
    const O code[] = {
        {C, 0, 0}, {ST, 0, 0},                                                  /* 0 n = 0 */
        IC(7), {LA, 2, 0}, IC(9), {LA, 2, 0},                                   /* 2 leaves = [7, 9] */
        IC(1), {LV, 2, 0}, {LA, 1, 0},                                          /* 6 nodes.append(Node { 1, leaves }) */
        IC(11), {LA, 2, 0},                                                     /* 9 leaves.append(11): kids keep 2 */
        {XF, 1, 0}, IC(5), {AIN, ITEM(1, 1), 0},                                /* 11 nodes[0].kids += 5 */
        IC(2), {XF, 1, 0}, {IG, ITEM(1, 1), 0}, {LA, 1, 0},                     /* 14 nodes.append(Node { 2, nodes[0].kids }) */
        {C, 0, 1}, {XAT, 1, 0}, IC(6), {AIN, ITEM(1, 1), 0},                    /* 18 nodes[1].kids += 6: its own first */
        {XF, 1, 0}, {IG, ITEM(1, 1), 0}, {BIND, 3, 0},                          /* 22 view = nodes[0].kids (3) */
        NEXT_DIGIT(3),                                                          /* 25 */
        {XF, 1, 0}, IC(8), {AIN, ITEM(1, 1), 0},                                /* 31 nodes[0].kids += 8: bound, so a copy */
        NEXT_DIGIT(3),                                                          /* 34 the view still 3 */
        {XF, 1, 0}, {IG, ITEM(1, 1), 0}, {BIND, 3, 0}, NEXT_DIGIT(3),           /* 40 nodes[0].kids now 4 */
        {C, 0, 1}, {XAT, 1, 0}, {IG, ITEM(1, 1), 0}, {BIND, 3, 0}, NEXT_DIGIT(3), /* 49 nodes[1].kids: 7 9 5 6 */
        {FOLD, FOLDING(PURE_FOLD_SUM | PURE_FOLD_INTEGER, 3, 3), 0}, {ROW, 3, 0}, {IG, ITEM(3, 0), 0}, {C, 1, 1}, {ST, 4, 0},
        NEXT_DIGIT(2),                                                          /* 64 leaves: 3 */
    };
    H handler = {1, 0, LEN(code)};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, LEN(code), NULL, 0, others, LEN(others), NULL, 0, NULL, 0,
                 records, 2, NULL, 0};
    if (load(spec, &module_b) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    for (int round = 0; round < 3; ++round) { /* each event begins with its lists and theirs empty */
        CHECK(press(&app, 0) == PURE_OK);
        if (app.values[0].num != 33443 || app.values[4].i64 != 27) {
            fprintf(stderr, "lists in records: n %g, i %" PRId64 "\n", app.values[0].num, app.values[4].i64);
            abort();
        }
        CHECK(pure_list_count(app.lists[1]) == 0 && app.lists[3] && pure_list_count(app.lists[3]) == 0);
    }
    pure_app_stop(&app);
    /* Refused: a change of a register, a bind to a list not bound, an append into a field not a list, a list of another
     * record; a stored list of records holding lists. */
    const O refused[][4] = {
        {IC(1), {LA, 3, 0}, {C, 0, 0}, {ST, 0, 0}},
        {{XF, 1, 0}, {IG, ITEM(1, 1), 0}, {BIND, 2, 0}, {C, 0, 0}},
        {{XF, 1, 0}, IC(1), {AIN, ITEM(1, 0), 0}, {C, 0, 0}},
        {IC(1), {LV, 1, 0}, {LA, 1, 0}, {C, 0, 0}},
        {{LV, 4, 0}, {C, 0, 0}, {C, 0, 0}, {C, 0, 0}},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        H one = {1, 0, 3};
        Spec bad = {nums, 1, inputs, 1, NULL, 0, &one, 1, refused[k], 3, NULL, 0, others, LEN(others), NULL, 0, NULL, 0,
                    records, 2, NULL, 0};
        if (load(bad, &module_b) == PURE_OK) { fprintf(stderr, "lists in records: refused %zu loaded\n", k); abort(); }
    }
    static const T stored[] = {{"nodes", 3, 1}};
    static const O nothing[] = {{C, 0, 0}, {ST, 0, 0}};
    H two = {1, 0, 2};
    Spec kept = {nums, 1, inputs, 1, NULL, 0, &two, 1, nothing, 2, NULL, 0, stored, 1, NULL, 0, NULL, 0, records, 2, NULL, 0};
    CHECK(load(kept, &module_b) == PURE_OK); /* a stored list's records hold lists too since 027's stage 3 */
    printf("{\"lists_in_records\":{\"rounds\":3,\"refused\":%zu}}\n", LEN(refused));
}

/* Functions and characters (027's 2c): a function calls itself; each call has its own locals, lists, registers and
 * held values (a caller's as they were when it returns); a walk goes on around a call; calls count as work and memory;
 * the verifier keeps to a function's types and to what a walk around a call keeps to. */
enum { CALL = PURE_OP_CALL, RET = PURE_OP_RETURN, CHAT = PURE_OP_CHAR_AT, CHAR_ = PURE_OP_CHAR, FN_TEXT = 1, FN_I64 = 3,
       FN_LIST = 4 };
#define I64_LOCAL(slot) ((uint32_t)(slot) | 3u << 8)
#define WALK_OF(list, length) ((uint32_t)(list) << 8 | (uint32_t)(length) << 16)
#define LIST_LOCAL(slot, record) ((uint32_t)(slot) | 4u << 8 | (uint32_t)(record) << 16)
static void functions_and_characters(void) {
    static const S nums[] = {{"n", 0}};
    static const RF leaf_fields[] = {{"v", 3, 0}};
    static const RF node_fields[] = {{"v", 3, 0}, {"kids", 4, 1}}; /* kids: a list of Node */
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Node", node_fields, 2}};
    enum { IV = 1, SAID, OWN, NODES, KIDS, R_, STORED, NONE };
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"said", 1, 0}, {"let.own", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.nodes", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}, {"let.kids", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1},
                               {"let.r", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 1}, {"stored", 3, 0},
                               {"let.none", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}};
    static const char *const constants[] = {"", "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80"}; /* a é € 😀 */
    static const I inputs[] = {KEY("fib", "KeyF"), KEY("tree", "KeyT"), KEY("own", "KeyO"), KEY("held", "KeyH"),
                               KEY("chars", "KeyC"), KEY("deep", "KeyD")};
    enum { LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD };
    const O code[] = {
        /* 0 fib(n): n < 2 ? n : fib(n - 1) + fib(n - 2) */
        {LS_, I64_LOCAL(0), 0}, {LL_, I64_LOCAL(0), 0}, IC(2), {ICMP, PURE_LESS, 0}, {JZ, 7, 0},
        {LL_, I64_LOCAL(0), 0}, {RET, 0, 0},
        {LL_, I64_LOCAL(0), 0}, IC(1), {ISUB, 0, 0}, {CALL, 0, 0}, {LL_, I64_LOCAL(0), 0}, IC(2), {ISUB, 0, 0}, {CALL, 0, 0},
        {IADD, 0, 0}, {RET, 0, 0},
        /* 17 sum(xs): the v of every node in xs and under it, by a walk of its register that calls itself */
        {BIND, R_, 0}, IC(0), {LS_, I64_LOCAL(0), 0}, {EACH, WALK_OF(R_, 9), 0},
        {LL_, I64_LOCAL(0), 0}, {ROW, R_, 0}, {IG, ITEM(R_, 0), 0}, {IADD, 0, 0}, {ROW, R_, 0}, {IG, ITEM(R_, 1), 0}, {CALL, 1, 0},
        {IADD, 0, 0}, {LS_, I64_LOCAL(0), 0},
        {LL_, I64_LOCAL(0), 0}, {RET, 1, 0},
        /* 32 own(n): own.append(n); n == 0 ? own.count : own(n - 1) * 10 + own.count (each call's own list holds one) */
        {LS_, I64_LOCAL(0), 0}, {LL_, I64_LOCAL(0), 0}, {LA, OWN, 0}, {LL_, I64_LOCAL(0), 0}, IC(0), {ICMP, PURE_EQUAL, 0},
        {JZ, 42, 0}, {LC, OWN, 0}, {IFROM, 0, 0}, {RET, 2, 0},
        {LL_, I64_LOCAL(0), 0}, IC(1), {ISUB, 0, 0}, {CALL, 2, 0}, IC(10), {IMUL, 0, 0}, {LC, OWN, 0}, {IFROM, 0, 0}, {IADD, 0, 0},
        {RET, 2, 0},
        /* 52 held(t, k): s = t + "k"; k == 0 ? s : held(s, k - 1) + s (each call's s its own) */
        {LS_, I64_LOCAL(0), 0}, {LL_, I64_LOCAL(0), 0}, {NTX, 2, 0}, {CAT, 0, 0}, {HST, 16, 0},
        {LL_, I64_LOCAL(0), 0}, IC(0), {ICMP, PURE_EQUAL, 0}, {JZ, 63, 0}, {HLD, 16, 0}, {RET, 3, 0},
        {HLD, 16, 0}, {LL_, I64_LOCAL(0), 0}, IC(1), {ISUB, 0, 0}, {CALL, 3, 0}, {HLD, 16, 0}, {CAT, 0, 0}, {RET, 3, 0},
        /* 71 deep(n): deep(n + 1), never returning */
        IC(1), {IADD, 0, 0}, {CALL, 4, 0}, {RET, 4, 0},
        /* 75 handler fib: i = fib(20) */
        IC(20), {CALL, 0, 0}, {ST, IV, 0},
        /* 78 handler tree: kids = [4, 1 [2 [4], 3]]; i = sum(kids) + r[0].v, r bound by the handler around the calls */
        IC(4), {LV, NONE, 0}, {LA, KIDS, 0}, IC(2), {LV, KIDS, 0}, {LA, NODES, 0}, IC(3), {LV, NONE, 0}, {LA, NODES, 0},
        {LV, NONE, 0}, {CALL, 1, 0}, {ST, IV, 0},                                           /* sum of nothing: 0 */
        IC(1), {LV, NODES, 0}, {LA, KIDS, 0}, {LV, KIDS, 0}, {BIND, R_, 0},
        {LV, KIDS, 0}, {LS_, LIST_LOCAL(0, 1), 0}, {LL_, LIST_LOCAL(0, 1), 0}, {CALL, 1, 0}, /* by way of a local */
        {XF, R_, 0}, {IG, ITEM(R_, 0), 0}, {IADD, 0, 0}, {ST, IV, 0},                    /* 14 + 4 */
        /* 103 handler own: own = [7]; i = own(3); n = own.count */
        IC(7), {LA, OWN, 0}, IC(3), {CALL, 2, 0}, {ST, IV, 0}, {LC, OWN, 0}, {ST, 0, 0},
        /* 110 handler held: said = held("", 2) */
        {TK, 0, 0}, IC(2), {CALL, 3, 0}, {PURE_OP_TEXT_SET, SAID, 0},
        /* 114 handler chars: i = the code points at 0, 1, 3 and 6, packed; said = char(...) joined, the constant again */
        {TK, 1, 0}, IC(0), {CHAT, 0, 0}, {TK, 1, 0}, IC(1), {CHAT, 0, 0}, {IADD, 0, 0}, {TK, 1, 0}, IC(3), {CHAT, 0, 0},
        {IADD, 0, 0}, {TK, 1, 0}, IC(6), {CHAT, 0, 0}, {IADD, 0, 0}, {ST, IV, 0},
        IC(0x61), {CHAR_, 0, 0}, IC(0xE9), {CHAR_, 0, 0}, {CAT, 0, 0}, IC(0x20AC), {CHAR_, 0, 0}, {CAT, 0, 0}, IC(0x1F600), {CHAR_, 0, 0},
        {CAT, 0, 0}, {PURE_OP_TEXT_SET, SAID, 0},
        /* 142 handler deep: own = [5]; deep(0) */
        IC(5), {LA, OWN, 0}, IC(0), {CALL, 4, 0}, {ST, IV, 0},
    };
    static const FN fns[] = {{0, 17, 1, 1, {FN_I64, FN_I64}, {0}}, {17, 15, 1, 1, {FN_LIST, FN_I64}, {1, 0}},
                             {32, 20, 1, 1, {FN_I64, FN_I64}, {0}}, {52, 19, 2, 1, {FN_TEXT, FN_I64, FN_TEXT}, {0}},
                             {71, 4, 1, 1, {FN_I64, FN_I64}, {0}}};
    static const H handlers[] = {{1, 75, 3}, {3, 78, 25}, {5, 103, 7}, {7, 110, 4}, {9, 114, 28}, {11, 142, 5}};
    CHECK(LEN(code) == 147);
    Spec spec = {nums, 1, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0,
                 others, LEN(others), constants, LEN(constants), NULL, 0, records, 2, NULL, 0};
    if (load_functions(spec, fns, LEN(fns), &module_b) != PURE_OK) { fprintf(stderr, "functions: %s\n", error); abort(); }
    CHECK(module_b.state_words == 1 && module_b.function_lists[2] == UINT64_C(1) << OWN &&
          module_b.function_registers[1] == UINT64_C(1) << R_ && module_b.function[3].held == UINT32_C(1) << 16 &&
          module_b.runner == 2);
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    for (int round = 0; round < 3; ++round) { /* the frames' room used again, each event alike */
        CHECK(press(&app, 0) == PURE_OK && app.values[IV].i64 == 6765);
        CHECK(press(&app, 1) == PURE_OK && app.values[IV].i64 == 18);
        CHECK(press(&app, 2) == PURE_OK && app.values[IV].i64 == 1111 && app.values[0].num == 1);
        CHECK(press(&app, 3) == PURE_OK && !strcmp(state_text(&app, SAID), "210212"));
        CHECK(press(&app, 4) == PURE_OK && app.values[IV].i64 == 0x61 + 0xE9 + 0x20AC + 0x1F600 &&
              !strcmp(state_text(&app, SAID), constants[1]));
    }
    /* A call without end: the room runs out (MEMORY) where the work does not; with a smaller work budget, WORK. Either
     * way nothing changed, and the lists are the app's own again. */
    uint64_t before = (uint64_t)app.values[IV].i64;
    CHECK(press(&app, 5) == PURE_BUDGET && app.fault == PURE_FAULT_MEMORY);
    CHECK((uint64_t)app.values[IV].i64 == before && pure_list_count(app.lists[OWN]) == 0 && app.calls.at == 0 && !app.calls.used);
    pure_app_work(&app, 100000);
    CHECK(press(&app, 5) == PURE_LIMIT && app.fault == PURE_FAULT_WORK);
    CHECK(press(&app, 2) == PURE_OK && app.values[IV].i64 == 1111 && app.values[0].num == 1);
    pure_app_stop(&app);
    /* Characters that fail: within one (é at 2), past the end, a surrogate, past U+10FFFF, below 0. */
    const O chars_bad[][3] = {{{TK, 1, 0}, IC(2), {CHAT, 0, 0}}, {{TK, 1, 0}, IC(10), {CHAT, 0, 0}},
                              {IC(0xD800), {CHAR_, 0, 0}, {PURE_OP_TEXT_SET, SAID, 0}}, {IC(0x110000), {CHAR_, 0, 0}, {PURE_OP_TEXT_SET, SAID, 0}},
                              {IC(-1), {CHAR_, 0, 0}, {PURE_OP_TEXT_SET, SAID, 0}}};
    static const PureFault chars_fault[] = {PURE_FAULT_LIMIT, PURE_FAULT_LIMIT, PURE_FAULT_ENCODING, PURE_FAULT_LIMIT, PURE_FAULT_LIMIT};
    for (size_t k = 0; k < LEN(chars_bad); ++k) {
        O one[4] = {chars_bad[k][0], chars_bad[k][1], chars_bad[k][2], {ST, IV, 0}};
        H go = {1, 0, chars_bad[k][2].op == CHAT ? 4 : 3};
        Spec bad = {nums, 1, inputs, 1, NULL, 0, &go, 1, one, LEN(one), NULL, 0, others, LEN(others), constants, LEN(constants),
                    NULL, 0, records, 2, NULL, 0};
        if (load(bad, &module_a) != PURE_OK) { fprintf(stderr, "chars %zu: %s\n", k, error); abort(); }
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
        CHECK(press(&app, 0) != PURE_OK && app.fault == chars_fault[k]);
        pure_app_stop(&app);
    }
    /* Refused: no return; a result of another type; code after a return; RETURN outside a function; a call with an
     * argument of another type, in a view, or changing a list a walk around it walks; a message's field in a function;
     * a loop above values; a signature's type or record. */
    const struct { O code[6]; uint32_t count; FN fn; const char *why; } refused[] = {
        {{IC(1), {ST, IV, 0}}, 2, {0, 2, 0, 0, {0}, {0}}, "function ends without return"},
        {{{C, 0, 1}, {RET, 0, 0}}, 2, {0, 2, 0, 1, {FN_I64}, {0}}, "operand type"},
        {{{RET, 0, 0}, {C, 0, 0}}, 2, {0, 2, 0, 0, {0}, {0}}, "unreachable instruction"},
        {{{C, 0, 1}, {CALL, 0, 0}, {RET, 0, 0}}, 3, {0, 3, 1, 0, {FN_I64}, {0}}, "operand type"},
        {{IC(1), {LA, STORED, 0}, {RET, 0, 0}}, 3, {0, 3, 0, 0, {0}, {0}}, NULL},
        {{{PURE_OP_FIELD, 0, 0}, {RET, 0, 0}}, 2, {0, 2, 0, 0, {0}, {0}}, "message operation outside a message handler"},
        {{IC(0), IC(1), IC(0), IC(1), {PURE_OP_LOOP, PURE_LOOP_INTEGER, 0}, {RET, 0, 0}}, 6,
         {0, 6, 0, 0, {0}, {0}}, "loop above values"},
        {{{RET, 0, 0}}, 1, {0, 1, 0, 0, {6}, {0}}, "function signature"},
        /* a call of a function the module has not (its one function is 0): refused, and what the functions change is
         * not read past the module's own functions before it is */
        {{{CALL, 63, 0}, {RET, 0, 0}}, 2, {0, 2, 0, 0, {0}, {0}}, "operand names no such state, field, constant or unit"},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        FN fn = refused[k].fn;
        if (k == 7) fn.params = 1;
        O all[12];
        uint32_t n = refused[k].count;
        memcpy(all, refused[k].code, n * sizeof(O));
        H go = {1, n, 1};
        all[n] = (O){C, 0, 0}; /* a handler that stores nothing: C, ST */
        all[n + 1] = (O){ST, 0, 0};
        go.length = 2;
        if (k == 4) { /* the call in a walk of the list it appends to */
            all[n] = (O){EACH, WALK_OF(STORED, 1), 0}, all[n + 1] = (O){CALL, 0, 0};
        }
        Spec bad = {nums, 1, inputs, 1, NULL, 0, &go, 1, all, n + 2, NULL, 0, others, LEN(others), constants, LEN(constants),
                    NULL, 0, records, 2, NULL, 0};
        const char *why = refused[k].why ? refused[k].why : "call that changes a list walked";
        if (load_functions(bad, &fn, 1, &module_a) == PURE_OK || !strstr(error, why)) {
            fprintf(stderr, "functions: refused %zu: %s\n", k, error);
            abort();
        }
    }
    static const O in_view[] = {{CALL, 0, 0}, {RET, 0, 0}, {RET, 0, 0}};
    static const V call_view[] = {{"v", 0, 1}};
    static const FN nothing = {1, 1, 0, 0, {0}, {0}};
    Spec viewed = {nums, 1, inputs, 1, call_view, 1, NULL, 0, in_view, 2, NULL, 0, others, LEN(others), constants, LEN(constants),
                   NULL, 0, records, 2, NULL, 0};
    CHECK(load_functions(viewed, &nothing, 1, &module_a) != PURE_OK && strstr(error, "call outside a handler or a function"));
    static const H returning = {1, 2, 1};
    Spec handler_return = {nums, 1, inputs, 1, NULL, 0, &returning, 1, in_view, 3, NULL, 0, others,
                           LEN(others), constants, LEN(constants), NULL, 0, records, 2, NULL, 0};
    CHECK(load_functions(handler_return, &nothing, 1, &module_a) != PURE_OK && strstr(error, "return outside a function"));
    /* An instruction in two blocks: a handler's block, own.append(7) and its value, inside a function's that returns it
     * (the handler's plan, a lent list, ran in the function too: the call's list, emptied as it returned). */
    const O shared[] = {IC(7), {LA, OWN, 0}, {LV, OWN, 0}, {LS_, LIST_LOCAL(0, 0), 0}, {LL_, LIST_LOCAL(0, 0), 0},
                        {RET, 0, 0}};
    static const FN sharing = {0, 6, 0, 1, {FN_LIST}, {0}};
    static const H inside = {1, 0, 4};
    Spec overlapping = {nums, 1, inputs, 1, NULL, 0, &inside, 1, shared, LEN(shared), NULL, 0, others, LEN(others), constants,
                        LEN(constants), NULL, 0, records, 2, NULL, 0};
    CHECK(load_functions(overlapping, &sharing, 1, &module_a) != PURE_OK && strstr(error, "instruction in two blocks"));
    /* A handler's loop above values: its block would begin above them (once past the run's stack). */
    const O above[] = {IC(0), IC(0), IC(1), {PURE_OP_LOOP, PURE_LOOP_INTEGER, 0}, {ST, IV, 0}};
    static const H whole = {1, 0, 5};
    Spec looped = {nums, 1, inputs, 1, NULL, 0, &whole, 1, above, LEN(above), NULL, 0, others, LEN(others), constants,
                   LEN(constants), NULL, 0, records, 2, NULL, 0};
    CHECK(load(looped, &module_a) != PURE_OK && strstr(error, "loop above values"));
    printf("{\"functions_and_characters\":{\"rounds\":3,\"refused\":%zu}}\n", LEN(refused) + 4);
}

/* 030's N4 in functions: a list a call made and returns (LIST_VALUE, nothing in the call naming it after) is moved to
 * the value, the call going on with an empty one: kids(i) returns i + 1 leaves, make(k) k nodes, each holding the kids
 * of its own call (a record holding lists, moved at both levels). Copied: a list read after its value is taken (peek), a
 * value taken in a loop (looped), a keyed list's (keyed). a = make(2) is whole after b = make(3) has used the calls'
 * spare lists again, each event alike; under ASan, nothing is freed twice nor kept past the app. */
static void moved_values(void) {
    enum { N1, N2, N3, N4, N5, KS, NODES_, NONE_, KEYED_, RK, RN, LOOP_ = PURE_OP_LOOP, LL_ = PURE_OP_LOCAL_LOAD,
           LS_ = PURE_OP_LOCAL_STORE, LEAF = 0, NODE = 1 };
    static const S nums[] = {{"n1", 0}, {"n2", 0}, {"n3", 0}, {"n4", 0}, {"n5", 0}};
    static const RF leaf_fields[] = {{"v", 0, 0}};
    static const RF node_fields[] = {{"v", 0, 0}, {"kids", 4, LEAF}};
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Node", node_fields, 2}};
    static const T others[] = {{"let.ks", 3 | (uint32_t)PURE_LIST_ROWS << 8, LEAF}, {"let.nodes", 3 | (uint32_t)PURE_LIST_ROWS << 8, NODE},
                               {"let.none", 3 | (uint32_t)PURE_LIST_ROWS << 8, LEAF},
                               {"let.keyed", 3 | (uint32_t)(PURE_LIST_ROWS | 1) << 8, LEAF},
                               {"let.rk", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, LEAF},
                               {"let.rn", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, NODE}};
    static const I inputs[] = {KEY("go", "KeyG")};
    static const O code[] = {
        /* 0 kids(i): for j in 0 .. i + 1 { ks.append(Leaf { j }) }; ks */
        {LS_, 0, 0}, {C, 0, 0}, {LL_, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {LOOP_, 1 | 2u << 16, 0}, {LL_, 1, 0}, {LA, KS, 0},
        {LV, KS, 0}, {RET, 0, 0},
        /* 10 make(k): for i in 0 .. k { nodes.append(Node { i, kids(i) }) }; nodes */
        {LS_, 0, 0}, {C, 0, 0}, {LL_, 0, 0}, {LOOP_, 1 | 4u << 16, 0}, {LL_, 1, 0}, {LL_, 1, 0}, {CALL, 0, 0}, {LA, NODES_, 0},
        {LV, NODES_, 0}, {RET, 1, 0},
        /* 20 peek(): nodes.append(Node { 7, [] }); nodes, nodes.count */
        {C, 0, 7}, {LV, NONE_, 0}, {LA, NODES_, 0}, {LV, NODES_, 0}, {LC, NODES_, 0}, {RET, 2, 0},
        /* 26 looped(k): for i in 0 .. k { nodes.append(Node { i, [] }); v = nodes }; v */
        {LS_, 0, 0}, {C, 0, 0}, {LL_, 0, 0}, {LOOP_, 1 | 5u << 16, 0}, {LL_, 1, 0}, {LV, NONE_, 0}, {LA, NODES_, 0},
        {LV, NODES_, 0}, {LS_, LIST_LOCAL(2, NODE), 0}, {LL_, LIST_LOCAL(2, NODE), 0}, {RET, 3, 0},
        /* 37 keyed(): keyed.add(Leaf { 5 }); keyed */
        {C, 0, 5}, {LA, KEYED_, 0}, {LV, KEYED_, 0}, {RET, 4, 0},
        /* 41 size(l): l.count */
        {BIND, RK, 0}, {LC, RK, 0}, {RET, 5, 0},
        /* 44 total(l): the sum of each node's v and its kids' count */
        {BIND, RN, 0}, {C, 0, 0}, {LS_, 0, 0}, {EACH, WALK_OF(RN, 9), 0},
        {LL_, 0, 0}, {ROW, RN, 0}, {IG, ITEM(RN, 0), 0}, {ADD, 0, 0}, {ROW, RN, 0}, {IG, ITEM(RN, 1), 0}, {CALL, 5, 0},
        {ADD, 0, 0}, {LS_, 0, 0},
        {LL_, 0, 0}, {RET, 6, 0},
        /* 59 handler go: a = make(2); b = make(3); n1 = total(a); n2 = total(b); p, c = peek(); n3 = total(p) * 10 + c;
         * n4 = total(looped(3)); n5 = size(keyed()) */
        {C, 0, 2}, {CALL, 1, 0}, {LS_, LIST_LOCAL(0, NODE), 0}, {C, 0, 3}, {CALL, 1, 0}, {LS_, LIST_LOCAL(1, NODE), 0},
        {LL_, LIST_LOCAL(0, NODE), 0}, {CALL, 6, 0}, {ST, N1, 0}, {LL_, LIST_LOCAL(1, NODE), 0}, {CALL, 6, 0}, {ST, N2, 0},
        {CALL, 2, 0}, {LS_, 2, 0}, {CALL, 6, 0}, {C, 0, 10}, {MUL, 0, 0}, {LL_, 2, 0}, {ADD, 0, 0}, {ST, N3, 0},
        {C, 0, 3}, {CALL, 3, 0}, {CALL, 6, 0}, {ST, N4, 0}, {CALL, 4, 0}, {CALL, 5, 0}, {ST, N5, 0},
    };
    static const FN fns[] = {{0, 10, 1, 1, {0, FN_LIST}, {0, LEAF}}, {10, 10, 1, 1, {0, FN_LIST}, {0, NODE}},
                             {20, 6, 0, 2, {FN_LIST, 0}, {NODE, 0}}, {26, 11, 1, 1, {0, FN_LIST}, {0, NODE}},
                             {37, 4, 0, 1, {FN_LIST}, {LEAF}}, {41, 3, 1, 1, {FN_LIST, 0}, {LEAF, 0}},
                             {44, 15, 1, 1, {FN_LIST, 0}, {NODE, 0}}};
    static const H go = {1, 59, 27};
    CHECK(LEN(code) == 86);
    Spec spec = {nums, LEN(nums), inputs, 1, NULL, 0, &go, 1, code, LEN(code), NULL, 0, others, LEN(others), NULL, 0, NULL, 0,
                 records, 2, NULL, 0};
    if (load_functions(spec, fns, LEN(fns), &module_b) != PURE_OK) { fprintf(stderr, "moved values: %s\n", error); abort(); }
    CHECK(module_b.code[8].plan == 2 && module_b.code[18].plan == 2); /* kids', make's: moved */
    CHECK(!module_b.code[23].plan && !module_b.code[33].plan && !module_b.code[39].plan); /* peek's, looped's, keyed's */
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    for (int round = 0; round < 3; ++round) {
        CHECK(press(&app, 0) == PURE_OK);
        CHECK(app.values[N1].num == 4 && app.values[N2].num == 9 && app.values[N3].num == 71 && app.values[N4].num == 3 &&
              app.values[N5].num == 1);
    }
    pure_app_stop(&app);
    pure_module_release(&module_b);
    printf("{\"moved_values\":{\"rounds\":3,\"moved\":2,\"copied\":3}}\n");
}

/* A handler's locals are its own: 0 as it begins, whatever an earlier handler of the same event left in the slots
 * (PSA-2026-022). The verifier holds a slot to one thing within a handler (locals_agree), so what a handler reads of a
 * slot is 0 or what that handler stored there as that thing. Three handlers of one event: the first stores a number in
 * slot 0 and an i64 in slot 1, and reads its own number back; the second reads both slots as numbers; the third reads
 * slot 1 as a list value, gives it to a register and counts it (no list: the register's own, empty). Before, the second
 * read 7 and the i64's bits, and the third's list was whatever number the first had left. */
static void handlers_own_locals(void) {
    enum { N, M, K, P, RK, LL_ = PURE_OP_LOCAL_LOAD, LS_ = PURE_OP_LOCAL_STORE, LEAF = 0 };
    static const S nums[] = {{"n", 0}, {"m", 0}, {"k", 0}, {"p", 0}};
    static const RF leaf_fields[] = {{"v", 0, 0}};
    static const R records[] = {{"Leaf", leaf_fields, 1}};
    static const T others[] = {{"let.rk", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, LEAF}};
    static const I inputs[] = {KEY("go", "KeyG")};
    const O code[] = {
        /* 0 */ {C, 0, 7}, {LS_, 0, 0}, IC(5), {LS_, I64_LOCAL(1), 0}, {LL_, 0, 0}, {ST, P, 0},
        /* 6 */ {LL_, 0, 0}, {ST, N, 0}, {LL_, 1, 0}, {ST, M, 0},
        /* 10 */ {LL_, LIST_LOCAL(1, LEAF), 0}, {BIND, RK, 0}, {LC, RK, 0}, {C, 0, 10}, {ADD, 0, 0}, {ST, K, 0},
    };
    static const H handlers[] = {{1, 0, 6}, {1, 6, 4}, {1, 10, 6}};
    Spec spec = {nums, LEN(nums), inputs, 1, NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0, others, LEN(others),
                 NULL, 0, NULL, 0, records, 1, NULL, 0};
    if (load(spec, &module_b) != PURE_OK) { fprintf(stderr, "handlers' locals: %s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    for (int round = 0; round < 3; ++round) {
        CHECK(press(&app, 0) == PURE_OK);
        if (app.values[P].num != 7 || app.values[N].num != 0 || app.values[M].i64 != 0 || app.values[K].num != 10) {
            fprintf(stderr, "handlers' locals: p %g, n %g, m's bits %lld, k %g\n", app.values[P].num, app.values[N].num,
                    (long long)app.values[M].i64, app.values[K].num);
            abort();
        }
    }
    pure_app_stop(&app);
    pure_module_release(&module_b);
    printf("{\"handlers_own_locals\":{\"handlers\":3,\"rounds\":3}}\n");
}

/* 027's stage 3: an event changes a number and the list in a stored list's item's field (APPEND_IN: read in, appended,
 * written back); the process dies at each commit stage, or the commit fails. Starting again finds both as before or
 * both as after. */
enum { NESTED_BOARDS = 1, NESTED_NONE = 2 };
static unsigned nested_consistent(const PureApp *app) {
    unsigned n = (unsigned)app->values[0].num;
    CHECK(app->values[0].num == n && pure_list_count(app->lists[NESTED_BOARDS]) == (n > 0));
    if (!n) return 0;
    PureCell items = pure_list_get(app->lists[NESTED_BOARDS], 0, 1); /* the leaves' stored form: an i64 each */
    CHECK(items.size == 8u * n);
    for (unsigned k = 0; k < n; ++k) {
        int64_t v;
        memcpy(&v, items.text + 8 * k, 8);
        CHECK(v == (int64_t)k + 1);
    }
    return n;
}

static void nested_crashes(void) {
    enum { LC_ = PURE_OP_LIST_COUNT, LV_ = PURE_OP_LIST_VALUE, AIN_ = PURE_OP_APPEND_IN, EQ_ = PURE_OP_EQ };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"boards", 3, 1}, {"let.none", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF leaf_fields[] = {{"v", 3, 0}};
    static const RF board_fields[] = {{"id", 3, 0}, {"items", 4, 0}};
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Board", board_fields, 2}};
    static const I inputs[] = {KEY("go", "KeyG")};
    const O code[] = {
        {LC_, NESTED_BOARDS, 0}, {C, 0, 0}, {EQ_, 0, 0}, {JZ, 7, 0}, IC(0), {LV_, NESTED_NONE, 0}, {LA, NESTED_BOARDS, 0},
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},                                      /* n = n + 1 */
        {XF, NESTED_BOARDS, 0}, {L, 0, 0}, {PURE_OP_I64_FROM, 0, 0}, {AIN_, ITEM(NESTED_BOARDS, 1), 0}, /* items += n */
    };
    H handler = {1, 0, LEN(code)};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, LEN(code), NULL, 0, states, LEN(states), NULL, 0, NULL, 0,
                 records, 2, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "nested crashes: %s\n", error); abort(); }
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK);
    CHECK(nested_consistent(&app) == 2);
    pure_app_stop(&app);
    unsigned expected = 2;
    for (int stage = PURE_AFTER_HEADER; stage <= PURE_BEFORE_DIR_SYNC + 2; ++stage) { /* the tree's stages, then the log's */
        int at = stage <= PURE_BEFORE_DIR_SYNC ? stage : PURE_LOG_BEFORE_WRITE + (stage - PURE_BEFORE_DIR_SYNC - 1);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            PureApp doomed;
            if (pure_app_start(&doomed, &module_a, pure_tree_data(path)) != PURE_OK) _exit(1);
            crash = 1;
            fail_stage = at;
            press(&doomed, 0);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
        if (at == PURE_BEFORE_DIR_SYNC) ++expected; /* the head was written */
        CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && nested_consistent(&app) == expected);
        pure_app_stop(&app);
    }
    crash = 0;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    for (fail_stage = PURE_AFTER_HEADER; fail_stage <= PURE_BEFORE_RENAME; ++fail_stage) /* a failed commit: nothing */
        CHECK(press(&app, 0) == PURE_STORE_ERROR && nested_consistent(&app) == expected);
    fail_stage = PURE_LOG_BEFORE_WRITE;
    CHECK(press(&app, 0) == PURE_STORE_ERROR && nested_consistent(&app) == expected);
    fail_stage = -1;
    CHECK(press(&app, 0) == PURE_OK && nested_consistent(&app) == expected + 1);
    pure_app_stop(&app);
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK && nested_consistent(&app) == expected + 1);
    pure_app_stop(&app);
    remove_store(path);
    printf("{\"nested_crashes\":{\"stages\":%d,\"kept\":%u}}\n", PURE_BEFORE_DIR_SYNC + 3 - PURE_AFTER_HEADER, expected + 1);
}

/* 027's stage 3: a module replaced while the app runs moves a stored and a transient list's items, and the items of the
 * lists in their fields, by field name: a field the items' record gains takes its default, a field it moves keeps its
 * values. */
static void nested_replace(void) {
    enum { LC_ = PURE_OP_LIST_COUNT, LV_ = PURE_OP_LIST_VALUE, AIN_ = PURE_OP_APPEND_IN, EQ_ = PURE_OP_EQ };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"boards", 3, 1}, {"let.none", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"cache", 3 | TR, 1}};
    static const RF leaf_fields[] = {{"v", 3, 0}};
    static const RF board_fields[] = {{"id", 3, 0}, {"items", 4, 0}};
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Board", board_fields, 2}};
    static const I inputs[] = {KEY("go", "KeyG")};
    const O code[] = {
        {LC_, 1, 0}, {C, 0, 0}, {EQ_, 0, 0}, {JZ, 10, 0}, IC(9), {LV_, 2, 0}, {LA, 1, 0}, IC(8), {LV_, 2, 0}, {LA, 3, 0},
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},
        {XF, 1, 0}, {L, 0, 0}, {PURE_OP_I64_FROM, 0, 0}, {AIN_, ITEM(1, 1), 0}, /* boards.first.items += n */
        {XF, 3, 0}, {L, 0, 0}, {C, 0, 10}, {MUL, 0, 0}, {PURE_OP_I64_FROM, 0, 0}, {AIN_, ITEM(3, 1), 0}, /* cache's += 10n */
    };
    H handler = {1, 0, LEN(code)};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, LEN(code), NULL, 0, states, LEN(states), NULL, 0, NULL, 0,
                 records, 2, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "nested replace: %s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (int k = 0; k < 3; ++k) CHECK(press(&app, 0) == PURE_OK);
    /* The leaves gain w (7 by default) and the boards' fields swap places. */
    static const RF leaf_wider[] = {{"v", 3, 0}, {"w", 0, 7}};
    static const RF board_swapped[] = {{"items", 4, 0}, {"id", 3, 0}};
    static const R wider[] = {{"Leaf", leaf_wider, 2}, {"Board", board_swapped, 2}};
    static const O nothing[] = {{C, 0, 0}, {ST, 0, 0}};
    H two = {1, 0, 2};
    Spec next = {nums, 1, inputs, 1, NULL, 0, &two, 1, nothing, 2, NULL, 0, states, LEN(states), NULL, 0, NULL, 0, wider, 2,
                 NULL, 0};
    CHECK(load(next, &module_b) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK);
    for (unsigned list = 1; list <= 3; list += 2) { /* boards, then cache */
        CHECK(pure_list_count(app.lists[list]) == 1 && pure_list_get(app.lists[list], 0, 1).i64 == (list == 1 ? 9 : 8));
        PureCell items = pure_list_get(app.lists[list], 0, 0);
        CHECK(items.size == 3 * 16);
        for (unsigned k = 0; k < 3; ++k) {
            int64_t v;
            double w;
            memcpy(&v, items.text + 16 * k, 8);
            memcpy(&w, items.text + 16 * k + 8, 8);
            CHECK(v == (int64_t)(k + 1) * (list == 1 ? 1 : 10) && w == 7);
        }
    }
    pure_app_stop(&app);
    printf("{\"nested_replace\":{\"lists\":2,\"items\":3}}\n");
}

/* 027's 4a: a message's rows whose records hold lists. Each node's kids come in as one of the event's lists, read
 * through a register; the rows and their lists go as the event ends, and rows that are not whole fail it with nothing
 * changed. */
static size_t put_node(unsigned char *out, int64_t name, const int64_t *kids, uint32_t count) {
    memcpy(out, &name, 8);
    put32(out + 8, 8 * count);
    for (uint32_t k = 0; k < count; ++k) memcpy(out + 12 + 8 * k, &kids[k], 8);
    return 12 + 8 * (size_t)count;
}

static void nested_rows(void) {
    enum { LC_ = PURE_OP_LIST_COUNT, BIND_ = PURE_OP_LIST_BIND, NODES = 1, KIDS = 2, TOTAL = 3 };
    static const S nums[] = {{"n", 0}};
    static const RF leaf_fields[] = {{"v", 3, 0}};
    static const RF node_fields[] = {{"name", 3, 0}, {"kids", 4, 0}};
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Node", node_fields, 2}};
    static const T others[] = {{"order.nodes", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1},
                               {"let.kids", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 0}, {"total", PURE_STATE_I64, 0}};
    static const F fields[] = {{"nodes", PURE_FIELD_ROWS | NODES << 8}};
    static const I inputs[] = {{"order", NULL, PURE_KIND_MESSAGE, fields, 1}};
    static const O code[] = {
        /* 0: for x in order.nodes { total += sum(k.v for k in x.kids) } */
        {EACH, WALKING(NODES, 10), 0}, {ROW, NODES, 0}, {IG, ITEM(NODES, 1), 0}, {BIND_, KIDS, 0},
        {L, TOTAL, 0}, {FOLD, FOLDING(PURE_FOLD_SUM | PURE_FOLD_INTEGER, KIDS, 3), 0}, {ROW, KIDS, 0}, {IG, ITEM(KIDS, 0), 0},
        {C, 1, 1}, {IADD, 0, 0}, {ST, TOTAL, 0},
        /* 11: n = n * 10 + order.nodes.count */
        {L, 0, 0}, {C, 0, 10}, {MUL, 0, 0}, {LC_, NODES, 0}, {ADD, 0, 0}, {ST, 0, 0},
    };
    H handler = {1, 0, LEN(code)};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, LEN(code), NULL, 0, others, LEN(others), NULL, 0, NULL, 0,
                 records, 2, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "nested rows: %s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    static const int64_t first[] = {7, 9}, second[] = {5};
    unsigned char payload[64];
    size_t size = put_node(payload, 1, first, 2);
    size += put_node(payload + size, 2, second, 1);
    size += put_node(payload + size, 3, NULL, 0);
    for (int round = 1; round <= 3; ++round) { /* each event begins with its lists and theirs empty */
        CHECK(pure_app_message(&app, 0, (PureSpan){payload, size}) == PURE_OK);
        CHECK(app.values[TOTAL].i64 == 21 * round && app.values[0].num == (round == 1 ? 3 : round == 2 ? 33 : 333));
        CHECK(pure_list_count(app.lists[NODES]) == 0 && app.nested.count == 2); /* the third node's kids are none */
    }
    /* Not whole: a node's kids past the end, a kid cut short, a node cut short. */
    const size_t cuts[] = {size - 1, size - 12 - 4, 4};
    unsigned char broken[64];
    memcpy(broken, payload, size);
    put32(broken + 8, 1000);
    CHECK(pure_app_message(&app, 0, (PureSpan){broken, size}) == PURE_LIMIT && app.fault == PURE_FAULT_LIMIT);
    for (size_t k = 0; k < LEN(cuts); ++k)
        CHECK(pure_app_message(&app, 0, (PureSpan){payload, cuts[k]}) == PURE_LIMIT && app.fault == PURE_FAULT_LIMIT);
    CHECK(app.values[TOTAL].i64 == 63 && app.values[0].num == 333 && pure_list_count(app.lists[NODES]) == 0 && !app.nested.count);
    CHECK(pure_app_message(&app, 0, (PureSpan){payload, size}) == PURE_OK && app.values[TOTAL].i64 == 84);
    pure_app_stop(&app);
    printf("{\"nested_rows\":{\"rounds\":3,\"refused\":%zu}}\n", LEN(cuts) + 1);
}

/* 030's step 1: a message's rows of one number field read where the payload has them (pure_list_borrow), the list
 * holding the payload's address until its event ends. An empty slice inside a payload (an address there, not the list's
 * to free) is not lent, an event's end gives the loan back whatever its size, and a change makes the rows the list's
 * own first. Messages of rows, empty slices placed inside a payload, rows placed there, then the app stopped: under the
 * sanitizer a free or a growth of a payload's address stops the test. */
static void borrowed_rows(void) {
    enum { SEEN = 1, ROWS = 2 };
    static const S nums[] = {{"n", 0}};
    static const RF one_fields[] = {{"n", 0, 0}};
    static const R records[] = {{"One", one_fields, 1}};
    static const T others[] = {{"seen", 3, 0}, {"batch.rows", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const F fields[] = {{"rows", PURE_FIELD_ROWS | ROWS << 8}};
    static const I inputs[] = {{"batch", NULL, PURE_KIND_MESSAGE, fields, 1}};
    static const O code[] = { /* for r in batch.rows { seen.append(One { n: r.n }); n += r.n } */
        {EACH, WALKING(ROWS, 8), 0}, {ROW, ROWS, 0}, {IG, ITEM(ROWS, 0), 0}, {LA, SEEN, 0},
        {L, 0, 0}, {ROW, ROWS, 0}, {IG, ITEM(ROWS, 0), 0}, {ADD, 0, 0}, {ST, 0, 0},
    };
    H handler = {1, 0, LEN(code)};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, LEN(code), NULL, 0, others, LEN(others), NULL, 0, NULL, 0,
                 records, 1, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "borrowed rows: %s\n", error); abort(); }
    unsigned char body[32];
    for (int k = 0; k < 4; ++k) put_double(body + 8 * k, k + 2); /* rows 2, 3, 4, 5 */
    /* each message: its payload's size, where its rows are placed (none: after the prefix), and n and seen after it */
    static const struct { size_t size; uint32_t start, rows; bool placed; double n; size_t seen; } sent[] = {
        {8, 0, 0, false, 2, 1}, {16, 8, 0, true, 2, 1}, {16, 8, 0, true, 2, 1}, {32, 8, 16, true, 9, 3},
        {32, 32, 0, true, 9, 3}, {32, 0, 0, false, 23, 7}, {32, 0, 0, true, 23, 7}, {24, 16, 8, true, 27, 8},
    };
    PureApp app;
    for (int stop_after = 2; stop_after <= (int)LEN(sent); stop_after += (int)LEN(sent) - 2) { /* stopped after an empty one too */
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
        for (int k = 0; k < stop_after; ++k) {
            uint32_t placed[2] = {sent[k].start, sent[k].rows};
            PureSpan payload = {body, sent[k].size};
            CHECK((sent[k].placed ? pure_app_message_fields(&app, 0, payload, placed) : pure_app_message(&app, 0, payload)) == PURE_OK);
            CHECK(app.values[0].num == sent[k].n && pure_list_count(app.lists[SEEN]) == sent[k].seen);
            PureCells cells; /* the event is over: its rows are gone, and no address of the payload is kept */
            CHECK(pure_list_count(app.lists[ROWS]) == 0 && (!pure_list_cells(app.lists[ROWS], &cells) ||
                  (uintptr_t)cells.columns[0] < (uintptr_t)body || (uintptr_t)cells.columns[0] > (uintptr_t)(body + 32)));
        }
        pure_app_stop(&app);
    }
    /* The list's loans as such: none of an empty slice (nothing done), the payload's address while lent, given back by
     * clear, and its own before it grows. */
    static const uint8_t kinds[] = {PURE_CELL_NUMBER};
    PureList *list = pure_list_new(1, kinds);
    CHECK(list && pure_list_arrays(list));
    PureCells cells;
    CHECK(pure_list_cells(list, &cells));
    void *own = cells.columns[0];
    CHECK(!pure_list_borrow(list, body + 8, 0) && pure_list_count(list) == 0 && pure_list_cells(list, &cells) && cells.columns[0] == own);
    CHECK(pure_list_borrow(list, body + 8, 16) && pure_list_count(list) == 2 && pure_list_cells(list, &cells) &&
          cells.columns[0] == (void *)(body + 8) && !cells.owned && pure_list_get(list, 1, 0).num == 4);
    pure_list_clear(list);
    CHECK(pure_list_count(list) == 0 && pure_list_cells(list, &cells) && cells.columns[0] != (void *)(body + 8));
    CHECK(pure_list_borrow(list, body, 32));
    const double six = 6, *column = &six;
    CHECK(pure_list_add_many(list, 1, &column) != SIZE_MAX && pure_list_count(list) == 5 && pure_list_cells(list, &cells) &&
          cells.columns[0] != (void *)body && pure_list_get(list, 0, 0).num == 2 && pure_list_get(list, 4, 0).num == 6);
    double first;
    memcpy(&first, body, 8);
    CHECK(first == 2); /* the payload as it was */
    pure_list_free(list);
    printf("{\"borrowed_rows\":{\"messages\":%zu,\"stopped\":2}}\n", LEN(sent));
}

/* A reader's round begins with no register bound: a view's binding holds what it read, the snapshot before's lists,
 * which are gone once that snapshot is let go (an executor started again with the same module makes new ones), so a
 * later unbind must not put them back (pure_app_read forgets them). */
static void reader_bindings(void) {
    enum { XS = 1, REG = 2, LV_ = PURE_OP_LIST_VALUE, BIND_ = PURE_OP_LIST_BIND };
    static const S nums[] = {{"n", 0}};
    static const RF leaf_fields[] = {{"v", 0, 0}};
    static const R records[] = {{"Leaf", leaf_fields, 1}};
    static const T others[] = {{"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.r", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 0}};
    static const I inputs[] = {KEY("go", "KeyG")};
    static const O code[] = {
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0},                                 /* 0 go: n += 1 */
        {C, 0, 7}, {LA, XS, 0}, {LV_, XS, 0}, {BIND_, REG, 0}, {LC, REG, 0},           /* 4 view: xs.append(7); r = xs; r.count */
    };
    static const V views[] = {{"bound", 4, 5}};
    H handler = {1, 0, 4};
    Spec spec = {nums, 1, inputs, 1, views, 1, &handler, 1, code, LEN(code), NULL, 0, others, LEN(others), NULL, 0, NULL, 0,
                 records, 1, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "reader bindings: %s\n", error); abort(); }
    PureApp app, reader = {0};
    double value;
    for (int round = 0; round < 3; ++round) { /* the executor started again with the same module each round */
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK);
        PureSnapshot *made = pure_app_snapshot(&app);
        CHECK(made && pure_app_read(&reader, made));
        CHECK(!reader.bound_count && !reader.unbound[REG]); /* nothing the round before bound is left */
        CHECK(pure_app_view(&reader, 0, &value) && value == 1 && reader.bound_count == 1);
        CHECK(pure_app_view(&reader, 0, &value) && value == 1);
        /* xs is a typed buffer (it goes nowhere but r): the reader's own list of it is pinned as the app's is. Not
         * held as one (its pin taken off here), it is counted where the view lets it go, and so is what r was bound
         * to (xs itself, lent) where the next view lets the binding go. */
        CHECK(module_a.list_buffer[XS] && module_a.list_buffer[REG] && app.lists[XS]->pinned && reader.own[XS] &&
              reader.own[XS]->pinned && !reader.buffers_missed);
        reader.own[XS]->pinned = false;
        CHECK(pure_app_view(&reader, 0, &value) && value == 1 && reader.buffers_missed == 1);
        CHECK(pure_app_view(&reader, 0, &value) && value == 1 && reader.buffers_missed == 3);
        reader.own[XS]->pinned = true, reader.buffers_missed = 0;
        pure_snapshot_release(made);
        pure_app_stop(&app); /* its snapshot let go too: the lists the reader's register held are freed */
    }
    pure_app_stop(&reader);
    printf("{\"reader_bindings\":{\"rounds\":3}}\n");
}

/* 027's 4b: a record field holding bytes. A message's bytes (any, UTF-8 or not) go into a list's item and come back
 * as they were; a text goes where bytes go only as bytes (BYTES_FROM), and bytes never where a text goes. Replaced, a
 * text field becomes a bytes field keeping its value, and a new bytes field takes its constant. */
static void bytes_fields(void) {
    enum { BF = PURE_OP_BYTES_FROM, TC = PURE_OP_TEXT_CONST, XL_ = PURE_OP_INDEX_LAST, ITEMS = 1, BLOB = 2 };
    static const S nums[] = {{"n", 0}};
    static const char *const constants[] = {"", "zz"};
    static const RF text_fields[] = {{"t", 1, 0}};
    static const RF bytes_fields_[] = {{"t", 5, 0}, {"b", 5, 1}};
    static const R before[] = {{"Item", text_fields, 1}}, after[] = {{"Item", bytes_fields_, 2}};
    static const T others[] = {{"items", 3, 0}, {"blob", PURE_STATE_TEXT, 0}};
    static const F text_in[] = {{"t", PURE_FIELD_TEXT}}, bytes_in[] = {{"b", PURE_FIELD_BYTES}};
    static const I inputs_a[] = {{"put", NULL, PURE_KIND_MESSAGE, text_in, 1}};
    static const I inputs_b[] = {{"put", NULL, PURE_KIND_MESSAGE, bytes_in, 1}};
    /* A: items.append(Item { t: put.t }); n = items.count */
    static const O code_a[] = {{FIELD, 0, 0}, {LA, ITEMS, 0}, {LC, ITEMS, 0}, {ST, 0, 0}};
    /* B: items.append(Item { t: put.b, b: bytes("zz") + put.b }); n = items.last.b's length */
    static const O code_b[] = {{FIELD, 0, 0}, {TC, 1, 0}, {BF, 0, 0}, {FIELD, 0, 0}, {CAT, 1, 0}, {LA, ITEMS, 0},
                               {XL_, ITEMS, 0}, {IG, ITEM(ITEMS, 1), 0}, {PURE_OP_LEN, 0, 0}, {ST, 0, 0}};
    H ha = {1, 0, LEN(code_a)}, hb = {1, 0, LEN(code_b)};
    Spec a = {nums, 1, inputs_a, 1, NULL, 0, &ha, 1, code_a, LEN(code_a), NULL, 0, others, LEN(others), constants, LEN(constants),
              NULL, 0, before, 1, NULL, 0};
    Spec b = {nums, 1, inputs_b, 1, NULL, 0, &hb, 1, code_b, LEN(code_b), NULL, 0, others, LEN(others), constants, LEN(constants),
              NULL, 0, after, 1, NULL, 0};
    if (load(a, &module_a) != PURE_OK || load(b, &module_b) != PURE_OK) { fprintf(stderr, "bytes fields: %s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(pure_app_message(&app, 0, (PureSpan){(const unsigned char *)"héllo", 6}) == PURE_OK);
    CHECK(pure_app_replace(&app, &module_b) == PURE_OK);
    PureCell t = pure_list_get(app.lists[ITEMS], 0, 0), zz = pure_list_get(app.lists[ITEMS], 0, 1);
    CHECK(t.size == 6 && !memcmp(t.text, "héllo", 6) && zz.size == 2 && !memcmp(zz.text, "zz", 2));
    static const unsigned char raw[] = {0xFF, 0x00, 0xC3, 0x28, 0x80}; /* no UTF-8 */
    CHECK(pure_app_message(&app, 0, (PureSpan){raw, sizeof(raw)}) == PURE_OK && app.values[0].num == 2 + sizeof(raw));
    PureCell back = pure_list_get(app.lists[ITEMS], 1, 0), joined = pure_list_get(app.lists[ITEMS], 1, 1);
    CHECK(back.size == sizeof(raw) && !memcmp(back.text, raw, sizeof(raw)) && joined.size == 2 + sizeof(raw) &&
          !memcmp(joined.text, "zz", 2) && !memcmp(joined.text + 2, raw, sizeof(raw)));
    pure_app_stop(&app);
    /* Refused: a text where bytes go, bytes where a text goes (the field read into a text state). */
    static const O text_in_bytes[] = {{TC, 0, 0}, {TC, 1, 0}, {LA, ITEMS, 0}, {C, 0, 0}, {ST, 0, 0}};
    static const O bytes_as_text[] = {{XL_, ITEMS, 0}, {IG, ITEM(ITEMS, 0), 0}, {PURE_OP_TEXT_SET, BLOB, 0}, {C, 0, 0}, {ST, 0, 0}};
    const O *refused[] = {text_in_bytes, bytes_as_text};
    for (size_t k = 0; k < LEN(refused); ++k) {
        H one = {1, 0, 5};
        Spec bad = {nums, 1, inputs_b, 1, NULL, 0, &one, 1, refused[k], 5, NULL, 0, others, LEN(others), constants, LEN(constants),
                    NULL, 0, after, 1, NULL, 0};
        CHECK(load(bad, &module_a) != PURE_OK && strstr(error, "operand type"));
    }
    static const T keyed[] = {{"items", 3 | 1u << 8, 0}, {"blob", PURE_STATE_TEXT, 0}}; /* keyed by t, bytes */
    H one = {1, 0, LEN(code_b)};
    Spec by_bytes = {nums, 1, inputs_b, 1, NULL, 0, &one, 1, code_b, LEN(code_b), NULL, 0, keyed, LEN(keyed), constants,
                     LEN(constants), NULL, 0, after, 1, NULL, 0};
    CHECK(load(by_bytes, &module_a) != PURE_OK && strstr(error, "bytes as a key"));
    printf("{\"bytes_fields\":{\"items\":2,\"refused\":%zu}}\n", LEN(refused) + 1);
}

/* 027's 4c: an anchor's instructions name what it is in. AT finds the place so many characters or lines from a text's
 * start, or the item so many from a list's (past the end: NOT_FOUND, not whole: LIMIT); COUNT gives it back. Refused:
 * an instruction naming a list on a cursor and a text on an index, a list's unit other than an item, a mark in a list. */
static void anchors(void) {
    enum { CAT_ = PURE_OP_CUR_AT, XAT_ = PURE_OP_INDEX_AT, NOTE = 0, TASKS = 1, AT = 2, CARET = 3 };
    static const char *const constants[] = {"ab\ncd\nef"};
    static const T states[] = {{"note", PURE_STATE_TEXT, 0}, {"tasks", PURE_STATE_LIST, 0}, {"at", PURE_STATE_INDEX, 1},
                               {"caret", PURE_STATE_CURSOR, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"Task", fields, 1}};
    static const I inputs[] = {KEY("add", "KeyA")};
    static const O code[] = {
        {C, 0, 7}, {LA, TASKS, 0},                                                       /* 0 add: a task */
        {C, 0, 4}, {CAT_, IN(NOTE, 0), 0}, {CC, IN(NOTE, 0), 0},                        /* 2 view chars: 4 */
        {C, 0, 2}, {CAT_, IN(NOTE, 1), 0}, {CC, IN(NOTE, 0), 0},                        /* 5 view line_at: 6 */
        {C, 0, 2}, {CAT_, IN(NOTE, 1), 0}, {CC, IN(NOTE, 1), 0},                        /* 8 view line: 2 */
        {C, 0, 9}, {CAT_, IN(NOTE, 0), 0}, {CC, IN(NOTE, 0), 0},                        /* 11 view past: none */
        {C, 0, 1.5}, {CAT_, IN(NOTE, 0), 0}, {CC, IN(NOTE, 0), 0},                      /* 14 view half: none */
        {C, 0, 1}, {XAT_, TASKS, 0}, {XN, TASKS, 0},                                    /* 17 view second: 1 */
    };
    static const H handlers[] = {{1, 0, 2}};
    static const V views[] = {{"chars", 2, 3}, {"line_at", 5, 3}, {"line", 8, 3}, {"past", 11, 3}, {"half", 14, 3},
                              {"second", 17, 3}};
    Spec spec = {NULL, 0, inputs, 1, views, LEN(views), handlers, 1, code, LEN(code), NULL, 0, states, LEN(states), constants,
                 LEN(constants), NULL, 0, records, 1, NULL, 0};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "anchors: %s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    double value;
    CHECK(number_view(&app, 0) == 4 && number_view(&app, 1) == 6 && number_view(&app, 2) == 2);
    CHECK(!pure_app_view(&app, 3, &value) && pure_app_view_fault(&app) == PURE_FAULT_NOT_FOUND);
    CHECK(!pure_app_view(&app, 4, &value) && pure_app_view_fault(&app) == PURE_FAULT_LIMIT);
    CHECK(!pure_app_view(&app, 5, &value) && pure_app_view_fault(&app) == PURE_FAULT_NOT_FOUND);
    for (int k = 0; k < 2; ++k) CHECK(press(&app, 0) == PURE_OK);
    CHECK(number_view(&app, 5) == 1);
    pure_app_stop(&app);
    const struct { O code[4]; uint32_t count; const char *why; } refused[] = {
        {{{CUL, CARET, 0}, {C, 0, 1}, {XM, TASKS, 0}, {XN, TASKS, 0}}, 4, "operand type"}, /* a list's move of a cursor */
        {{{XL, AT, 0}, {CC, IN(NOTE, 0), 0}}, 2, "operand type"},                          /* a text's count of an index */
        {{{C, 0, 0}, {XAT_, IN(TASKS, 1), 0}, {XN, TASKS, 0}}, 3, "no such state"},        /* a list's unit not an item */
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        V one[] = {{"v", 0, refused[k].count}};
        Spec bad = {NULL, 0, inputs, 1, one, 1, NULL, 0, refused[k].code, refused[k].count, NULL, 0, states, LEN(states),
                    constants, LEN(constants), NULL, 0, records, 1, NULL, 0};
        if (load(bad, &module_b) == PURE_OK || !strstr(error, refused[k].why)) {
            fprintf(stderr, "anchors: refused %zu: %s\n", k, error);
            abort();
        }
    }
    static const T marked[] = {{"note", PURE_STATE_TEXT, 0}, {"tasks", PURE_STATE_LIST, 0},
                               {"at", PURE_STATE_INDEX | PURE_CURSOR_STAYS << 8, 1}, {"caret", PURE_STATE_CURSOR, 0}};
    Spec mark = spec;
    mark.t = marked;
    CHECK(load(mark, &module_b) != PURE_OK && strstr(error, "state reference"));
    printf("{\"anchors\":{\"views\":6,\"refused\":%zu}}\n", LEN(refused) + 1);
}

/* List views (027's 4e): a list state as it is and filtered (its record's fields its columns, made at load, a list
 * field's cell lent in its stored form), a list a view's body builds (kept for its rows and cells until a change), a
 * map's list and bytes columns, a bytes view; refused: a computed view without its block, a record not its list's, a
 * column of a view of a record, a list column without its record, a body leaving a list of another record, a pointing
 * at a computed list. */
static bool tags_are(PureApp *app, uint32_t column, size_t row, const int64_t *want, size_t count) {
    PureSpan items;
    PureCell cells[PURE_RECORD_FIELDS];
    if (pure_app_cell_items(app, column, row, &items) != PURE_OK) return false;
    size_t at = 0, seen = 0;
    while (pure_items_next(app->module, 0, items, &at, cells))
        if (seen >= count || cells[0].i64 != want[seen++]) return false;
    return seen == count && at == items.size;
}

static void list_views(void) {
    enum { BF = PURE_OP_BYTES_FROM, TB = PURE_OP_TEXT_BYTES, ITEMS = 1, TAGS = 2, MADE = 3 };
    enum { ALL, LONG, COMPUTED, MAP, MAP_TAGS, MAP_RAW, BLOB };
    static const S nums[] = {{"n", 0}};
    static const char *const constants[] = {"", "a", "zz", "bb"};
    static const RF tag_fields[] = {{"v", 3, 0}};
    static const RF item_fields[] = {{"name", 1, 0}, {"raw", 5, 0}, {"tags", 4, 0}};
    static const R records[] = {{"Tag", tag_fields, 1}, {"Item", item_fields, 3}};
    static const T others[] = {{"items", 3, 1}, {"let.tags", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.made", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}};
    static const I inputs[] = {KEY("go", "KeyG")};
    const O code[] = {
        IC(7), {LA, TAGS, 0}, IC(9), {LA, TAGS, 0},                                /* 0 tags = [7, 9] */
        {TK, 1, 0}, {TK, 2, 0}, {BF, 0, 0}, {LV, TAGS, 0}, {LA, ITEMS, 0},          /* 4 items += { a, zz, tags } */
        IC(11), {LA, TAGS, 0},                                                     /* 9 tags += 11 */
        {TK, 3, 0}, {TK, 0, 0}, {BF, 0, 0}, {LV, TAGS, 0}, {LA, ITEMS, 0},          /* 11 items += { bb, "", tags } */
        {LC, ITEMS, 0}, {ST, 0, 0},                                                /* 16 n = items.count */
        {ROW, ITEMS, 0}, {IG, ITEM(ITEMS, 0), 0}, {TB, 0, 0}, {C, 0, 1}, {GT, 0, 0}, /* 18 long: a name past a byte */
        IC(5), {LA, TAGS, 0}, {TK, 1, 0}, {TK, 2, 0}, {BF, 0, 0}, {LV, TAGS, 0},    /* 23 computed: [{ a, zz, [5] }] */
        {LA, MADE, 0}, {LV, MADE, 0},
        {ROW, ITEMS, 0}, {IG, ITEM(ITEMS, 2), 0},                                  /* 31 map's tags */
        {ROW, ITEMS, 0}, {IG, ITEM(ITEMS, 1), 0},                                  /* 33 map's raw */
        {TK, 2, 0}, {BF, 0, 0},                                                    /* 35 blob */
    };
    static const W views[] = {{"all", W_OF | 2 << 16 | (ITEMS + 1) << 8, 0, 0, 0}, {"long", W_OF | 2 << 16 | (ITEMS + 1) << 8, 0, 18, 5},
                              {"computed", W_OF | 2 << 16, 0, 23, 8}, {"map", 2, 0, ITEMS, 0},
                              {"tags", W_LIST | 1 << 16, MAP + 1, 31, 2}, {"raw", W_BYTES, MAP + 1, 33, 2},
                              {"blob", W_BYTES, 0, 35, 2}};
    H handler = {1, 0, 18};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, &handler, 1, code, LEN(code), NULL, 0, others, LEN(others), constants,
                 LEN(constants), NULL, 0, records, 2, views, LEN(views)};
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "list views: %s\n", error); abort(); }
    const PureModule *m = &module_a;
    int name = pure_module_column(m, ALL, "name"), raw = pure_module_column(m, ALL, "raw"), tags = pure_module_column(m, ALL, "tags");
    int long_name = pure_module_column(m, LONG, "name"), long_tags = pure_module_column(m, LONG, "tags");
    int made_name = pure_module_column(m, COMPUTED, "name"), made_tags = pure_module_column(m, COMPUTED, "tags");
    CHECK(name >= (int)LEN(views) && raw > name && tags > raw && long_tags > long_name && made_tags > made_name);
    CHECK(m->view_type[name] == PURE_VIEW_TEXT && m->view_type[raw] == PURE_VIEW_BYTES && m->view_type[tags] == PURE_VIEW_LIST &&
          m->view_record[tags] == 1 && m->view_type[COMPUTED] == PURE_VIEW_LIST && m->view_record[COMPUTED] == 2);
    PureApp app;
    CHECK(pure_app_start(&app, m, (PureData){0}) == PURE_OK);
    CHECK(pure_app_rows(&app, ALL) == 0 && pure_app_rows(&app, COMPUTED) == 1);
    CHECK(press(&app, 0) == PURE_OK && app.values[0].num == 2);
    static const int64_t two[] = {7, 9}, three[] = {7, 9, 11}, five[] = {5};
    CHECK(pure_app_rows(&app, ALL) == 2 && !strcmp(cell_text(&app, (uint32_t)name, 1), "bb") &&
          !strcmp(cell_text(&app, (uint32_t)raw, 0), "zz") && tags_are(&app, (uint32_t)tags, 0, two, 2) &&
          tags_are(&app, (uint32_t)tags, 1, three, 3));
    CHECK(pure_app_rows(&app, LONG) == 1 && !strcmp(cell_text(&app, (uint32_t)long_name, 0), "bb") &&
          tags_are(&app, (uint32_t)long_tags, 0, three, 3));
    CHECK(pure_app_rows(&app, COMPUTED) == 1 && !strcmp(view_text(&app, BLOB), "zz") && /* another evaluation between */
          !strcmp(cell_text(&app, (uint32_t)made_name, 0), "a") && tags_are(&app, (uint32_t)made_tags, 0, five, 1));
    CHECK(pure_app_rows(&app, MAP) == 2 && tags_are(&app, MAP_TAGS, 0, two, 2) && tags_are(&app, MAP_TAGS, 1, three, 3) &&
          !strcmp(cell_text(&app, MAP_RAW, 0), "zz") && !strcmp(cell_text(&app, MAP_RAW, 1), ""));
    double number;
    CHECK(!pure_app_cell(&app, (uint32_t)name, 0, &number) && !pure_app_cell(&app, (uint32_t)name, 2, &number));
    CHECK(press(&app, 0) == PURE_OK && pure_app_rows(&app, ALL) == 4 && pure_app_rows(&app, LONG) == 2 &&
          pure_app_rows(&app, COMPUTED) == 1);
    size_t item;
    CHECK(pure_app_row_item(&app, LONG, 1, &item) && item == 3 && pure_app_row_item(&app, COMPUTED, 0, &item) && item == 0 &&
          !pure_app_row_item(&app, COMPUTED, 1, &item));
    pure_app_stop(&app);
    static const W no_block[] = {{"x", W_OF | 2 << 16, 0, 0, 0}}, not_its_record[] = {{"x", W_OF | 1 << 16 | (ITEMS + 1) << 8, 0, 0, 0}},
                   made_column[] = {{"all", W_OF | 2 << 16 | (ITEMS + 1) << 8, 0, 0, 0}, {"c", 0, ALL + 1, 18, 2}},
                   unrecorded[] = {{"map", 2, 0, ITEMS, 0}, {"tags", W_LIST, 1, 31, 2}},
                   another_record[] = {{"x", W_OF | 1 << 16, 0, 23, 8}},
                   pointed[] = {{"computed", W_OF | 2 << 16, 0, 23, 8}};
    static const I pointing_at[] = {KEY("go", "KeyG"), {"computed.point", "0", POINT_INPUT, NULL, 0}};
    const struct { const W *w; size_t nw; const I *in; size_t ni; const char *why; } refused[] = {
        {no_block, 1, inputs, 1, "list view's list"},
        {not_its_record, 1, inputs, 1, "list view's list"},
        {made_column, 2, inputs, 1, "view type"},
        {unrecorded, 2, inputs, 1, "view type"},
        {another_record, 1, inputs, 1, "view must leave one value of its type"},
        {pointed, 1, pointing_at, 2, "pointing's table"},
    };
    for (size_t k = 0; k < LEN(refused); ++k) {
        Spec bad = spec;
        bad.w = refused[k].w, bad.nw = refused[k].nw, bad.in = refused[k].in, bad.ni = refused[k].ni;
        if (load(bad, &module_b) == PURE_OK || !strstr(error, refused[k].why)) {
            fprintf(stderr, "list views: refused %zu: %s\n", k, error);
            abort();
        }
    }
    printf("{\"list_views\":{\"views\":%zu,\"refused\":%zu}}\n", LEN(views), LEN(refused));
}

/* A timer's tick sees the time the host set; floor and a floored modulo
 * take it apart. now is for handlers only. */
enum { NOW = PURE_OP_NOW, FLOOR = PURE_OP_FLOOR, MOD = PURE_OP_MOD };
static void timers(void) {
    static const S nums[] = {{"clock", 0}, {"seconds", 0}, {"ticks", 0}, {"rest", 0}};
    static const I inputs[] = {TIMER("tick", 1000), KEY("left", "KeyL"), KEY("zero", "KeyZ")};
    static const O code[] = {
        {NOW, 0, 0}, {ST, 0, 0}, {NOW, 0, 0}, {C, 0, 1000}, {DIV, 0, 0}, {FLOOR, 0, 0}, {C, 0, 60}, {MOD, 0, 0},
        {ST, 1, 0}, {L, 2, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 2, 0},                      /* 0 tick */
        {C, 0, -7}, {C, 0, 3}, {MOD, 0, 0}, {C, 0, 7}, {C, 0, -3}, {MOD, 0, 0}, {C, 0, 10}, {MUL, 0, 0},
        {ADD, 0, 0}, {ST, 3, 0},                                                         /* 13 left: 2 + -20 */
        {C, 0, 1}, {C, 0, 0}, {MOD, 0, 0}, {ST, 3, 0},                                   /* 23 zero */
    };
    static const H handlers[] = {{1, 0, 13}, {3, 13, 10}, {5, 23, 4}};
    static const V one_view[] = {{"v", 0, 1}};
    Spec spec = SPEC(nums, inputs, one_view, handlers, code);
    spec.nv = 0;
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
    CHECK(module_a.input[0].binding == PURE_BIND_TIMER && module_a.input[0].period == 1000);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    app.now = 1700000123456.0;
    CHECK(tick(&app, 0) == PURE_OK && app.values[0].num == 1700000123456.0 &&
          app.values[1].num == (double)(1700000123 % 60) && app.values[2].num == 1);
    CHECK(tick(&app, 1) == PURE_INVALID && press(&app, 0) == PURE_INVALID);
    CHECK(press(&app, 1) == PURE_OK && app.values[3].num == 2 - 20);
    /* A zero takes the divisor's sign too. */
    static const O zeros[] = {{C, 0, -6}, {C, 0, 3}, {MOD, 0, 0}, {ST, 0, 0}, {C, 0, 6}, {C, 0, -3}, {MOD, 0, 0}, {ST, 1, 0}};
    static const H zero_handler[] = {{3, 0, 8}};
    Spec signs = spec;
    signs.o = zeros; signs.no = 8; signs.h = zero_handler; signs.nh = 1;
    CHECK(load(signs, &module_b) == PURE_OK);
    PureApp zero;
    CHECK(pure_app_start(&zero, &module_b, (PureData){0}) == PURE_OK && press(&zero, 1) == PURE_OK);
    CHECK(zero.values[0].num == 0 && !signbit(zero.values[0].num) && zero.values[1].num == 0 && signbit(zero.values[1].num));
    pure_app_stop(&zero);
    CHECK(press(&app, 2) == PURE_INVALID && app.fault == PURE_FAULT_DIVIDE);
    pure_app_stop(&app);
    /* A timer's period is 1 ms to a day, and it has nothing else; now is for handlers. */
    static const I no_period[] = {TIMER("tick", 0)}, too_long[] = {TIMER("tick", PURE_TIMER_LONGEST + 1)};
    static const O now_view[] = {{NOW, 0, 0}};
    Spec bad = spec;
    bad.in = no_period; bad.ni = 1; bad.nh = 1; bad.o = code; bad.no = 13;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "timer input"));
    bad.in = too_long;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "timer input"));
    bad = SPEC(nums, inputs, one_view, handlers, now_view);
    bad.nh = 0;
    CHECK(load(bad, &module_b) == PURE_INVALID && strstr(error, "view with an effect"));
}

/* Floor division of numbers (027's stage 5): as Python's //, the quotient MOD's remainder leaves, exactly (1 // 0.1 is 9:
 * 0.1 is a little more than a tenth), its zero signed as a / b; by zero it fails as divide. */
static void floor_division(void) {
    enum { FDIV = PURE_OP_FLOORDIV };
    static const S nums[] = {{"a", 0}, {"b", 0}, {"c", 0}, {"d", 0}, {"e", 0}, {"f", 0}};
    static const I inputs[] = {KEY("go", "KeyG"), KEY("zero", "KeyZ")};
    static const O code[] = {
        {C, 0, 7}, {C, 0, 2}, {FDIV, 0, 0}, {ST, 0, 0},       {C, 0, -7}, {C, 0, 2}, {FDIV, 0, 0}, {ST, 1, 0},
        {C, 0, 7}, {C, 0, -2}, {FDIV, 0, 0}, {ST, 2, 0},      {C, 0, 1}, {C, 0, 0.1}, {FDIV, 0, 0}, {ST, 3, 0},
        {C, 0, 0}, {C, 0, -3}, {FDIV, 0, 0}, {ST, 4, 0},      {C, 0, 1e300}, {C, 0, 7}, {FDIV, 0, 0}, {ST, 5, 0},
        {C, 0, 1}, {C, 0, 0}, {FDIV, 0, 0}, {ST, 0, 0},
    };
    static const H handlers[] = {{1, 0, 24}, {3, 24, 4}};
    static const V none[] = {{"v", 0, 1}};
    Spec spec = SPEC(nums, inputs, none, handlers, code);
    spec.nv = 0;
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "floor division: %s\n", error); abort(); }
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK);
    double huge = 1e300, quotient = (huge - fmod(huge, 7)) / 7;
    CHECK(app.values[0].num == 3 && app.values[1].num == -4 && app.values[2].num == -4 && app.values[3].num == 9 &&
          app.values[4].num == 0 && signbit(app.values[4].num) && app.values[5].num == floor(quotient));
    CHECK(press(&app, 1) == PURE_INVALID && app.fault == PURE_FAULT_DIVIDE && app.values[0].num == 3);
    pure_app_stop(&app);
    /* Wholes are divided as integers (no fmod): each pair's quotient and remainder are what binary64 gives, bit for bit,
     * zeros signed alike, for pairs of every sign and size, those past 2^53 and fractions too (left to binary64). */
    static const S two[] = {{"q", 0}, {"r", 0}};
    static const F pair_fields[] = {{"a", PURE_FIELD_NUMBER}, {"b", PURE_FIELD_NUMBER}};
    static const I pair_in[] = {{"pair", NULL, PURE_KIND_MESSAGE, pair_fields, 2}};
    static const O pair_code[] = {{FIELD, 0, 0}, {FIELD, 1, 0}, {FDIV, 0, 0}, {ST, 0, 0},
                                  {FIELD, 0, 0}, {FIELD, 1, 0}, {PURE_OP_MOD, 0, 0}, {ST, 1, 0}};
    static const H pair_handler[] = {{1, 0, 8}};
    Spec pairs = SPEC(two, pair_in, none, pair_handler, pair_code);
    pairs.nv = 0;
    if (load(pairs, &module_b) != PURE_OK) { fprintf(stderr, "floor division pairs: %s\n", error); abort(); }
    CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK);
    static const double edges[] = {0.0, -0.0, 1, -1, 2, -2, 3, -3, 7, -7, 0x1p53 - 1, -0x1p53 + 1, 0x1p53, -0x1p53, 0x1p53 + 2,
                                   0x1p62, -0x1p63, 1e300, -1e300, 0.5, -2.5, 4503599627370495.5};
    uint32_t seed = 0x6469763fu;
    size_t pairs_checked = 0;
    for (unsigned k = 0; k < 200000; ++k) {
        double a, b;
        if (k < LEN(edges) * LEN(edges)) a = edges[k / LEN(edges)], b = edges[k % LEN(edges)];
        else {
            uint64_t r = (uint64_t)next_random(&seed) << 32 | next_random(&seed);
            int shift = (int)(r % 64); /* sizes from 1 up to past 2^63 */
            a = (double)((int64_t)(r >> 1) >> shift) * (r & 1 ? -1 : 1);
            r = (uint64_t)next_random(&seed) << 32 | next_random(&seed);
            b = (double)((int64_t)(r >> 1) >> (r % 64 < 40 ? 40 + r % 23 : r % 64)) * (r & 1 ? -1 : 1);
        }
        if (b == 0) continue;
        unsigned char payload[16];
        memcpy(payload, &a, 8), memcpy(payload + 8, &b, 8);
        double mod = fmod(a, b), want_r = mod;
        if (want_r != 0 && (want_r < 0) != (b < 0)) want_r += b;
        else if (want_r == 0) want_r = copysign(0.0, b);
        double quotient = (a - mod) / b, want_q;
        if (mod != 0 && (b < 0) != (mod < 0)) quotient -= 1.0;
        if (quotient == 0) want_q = copysign(0.0, a / b);
        else want_q = quotient - floor(quotient) > 0.5 ? floor(quotient) + 1.0 : floor(quotient);
        bool finite = isfinite(want_q) && isfinite(want_r);
        PureResult got = pure_app_message(&app, 0, (PureSpan){payload, 16});
        CHECK(finite ? got == PURE_OK : got != PURE_OK);
        if (!finite) continue;
        CHECK(!memcmp(&app.values[0].num, &want_q, 8) && !memcmp(&app.values[1].num, &want_r, 8));
        ++pairs_checked;
    }
    pure_app_stop(&app);
    printf("{\"floor_division\":{\"cases\":6,\"pairs\":%zu}}\n", pairs_checked);
}

/* A number is written with the fewest digits that read back as it, the
 * digits %g gives (with its exponent's leading zeros dropped): the same
 * text as that search over precisions, for values of every kind. */
static void number_texts(void) {
    uint32_t seed = 0x6e756d73u;
    size_t checked = 0;
    for (unsigned i = 0; i < 300000; ++i) {
        double value;
        uint64_t bits = (uint64_t)next_random(&seed) << 32 | next_random(&seed);
        switch (i % 5) {
        case 0: value = (double)((int64_t)(bits % 2000001) - 1000000) / 100.0; break;         /* money */
        case 1: value = (double)(bits % 20000001) / pow(10, (double)(bits >> 40 & 7)); break; /* decimals */
        case 2: memcpy(&value, &bits, sizeof(value)); if (!isfinite(value)) value = 0.75; break;
        case 3: value = (double)(bits % 100000) / 7.0; break;
        default: value = ldexp((double)(bits >> 11), (int)(bits % 80) - 60); break;
        }
        char got[32], want[32];
        pure_format_number(value, got);
        if (value == 0) strcpy(want, "0");
        else if (value == floor(value) && fabs(value) < 1e15) snprintf(want, sizeof(want), "%.0f", value);
        else {
            for (int precision = 1; precision <= 17; ++precision) {
                snprintf(want, sizeof(want), "%.*g", precision, value);
                if (strtod(want, NULL) == value) break;
            }
            char *exponent = strchr(want, 'e');
            if (exponent)
                while (exponent[2] == '0' && exponent[3]) memmove(exponent + 2, exponent + 3, strlen(exponent + 2));
        }
        CHECK(!strcmp(got, want) && strtod(got, NULL) == value);
        ++checked;
    }
    printf("{\"number_texts\":%zu}\n", checked);
}

/* The tier's facts of a nest's values are facts only once they have settled (core/module-jit.c, tier_facts): a loop's
 * local is kept as an integer where every value the loop gives it is a whole number, and a value the passes had not
 * come to know was no objection. Each handler runs as the module loads and on the executor alone, to the same result,
 * fault, place, work and n, and to what C computes:
 *   past     x = x + a * a / 1e18, a 2^30 + 1: the product is whole and never below 2^53, so its bounds held to 2^53
 *            were turned about, which is what "not known yet" looks like; what the loop adds has a fraction
 *   grows    x = x * 48271.5 - b * b, b 2^31 - 1: not finite at its 63rd round, a fault at the first product
 *   against  twenty locals, each given the next one's value and the last a half more: "no whole number" goes one local
 *            a pass, against the order the values are made in
 *   along    the same the other way about (a quarter more): one pass */
static void settled_facts(void) {
    enum { N, PAST = 0, GROWS, AGAINST, ALONG, CASES, LOOP = PURE_OP_LOOP, LL = PURE_OP_LOCAL_LOAD, LS = PURE_OP_LOCAL_STORE,
           SUB = PURE_OP_SUB, CHAIN = 20, ROUNDS = 100 };
    static const S nums[] = {{"n", 0}};
    static const I inputs[] = {KEY("past", "KeyP"), KEY("grows", "KeyG"), KEY("against", "KeyA"), KEY("along", "KeyL")};
    static O code[2 * 16 + 2 * (4 * CHAIN + 8)];
    H handlers[CASES];
    uint32_t count = 0, product = 0;
    const double a = 1073741825, b = 2147483647;
    for (uint32_t k = 0; k < CASES; ++k) {
        handlers[k] = (H){2 * k + 1, count, 0};
        if (k == PAST || k == GROWS) {
            const O made[] = {{C, 0, k == GROWS}, {LS, 0, 0}, {C, 0, 0}, {C, 0, ROUNDS}, {LOOP, 1 | 8u << 16, 0},
                              {LL, 0, 0}, {C, 0, k == PAST ? a : 48271.5}, {k == PAST ? C : MUL, 0, k == PAST ? a : 0},
                              {k == PAST ? MUL : C, 0, k == PAST ? 0 : b}, {C, 0, k == PAST ? 1e18 : b}, {k == PAST ? DIV : MUL, 0, 0},
                              {k == PAST ? ADD : SUB, 0, 0}, {LS, 0, 0}, {LL, 0, 0}, {ST, N, 0}};
            memcpy(code + count, made, sizeof(made));
            if (k == GROWS) product = count + 7;
            count += LEN(made);
        } else {
            for (uint32_t j = 0; j < CHAIN; ++j) code[count++] = (O){C, 0, 0}, code[count++] = (O){LS, j, 0};
            code[count++] = (O){C, 0, 0}, code[count++] = (O){C, 0, ROUNDS}, code[count++] = (O){LOOP, CHAIN | (uint32_t)(2 * CHAIN + 2) << 16, 0};
            for (uint32_t j = 0; j + 1 < CHAIN; ++j) { /* against: a0 = a1, a1 = a2, ...; along: a19 = a18, a18 = a17, ... */
                uint32_t to = k == AGAINST ? j : CHAIN - 1 - j;
                code[count++] = (O){LL, k == AGAINST ? to + 1 : to - 1, 0}, code[count++] = (O){LS, to, 0};
            }
            uint32_t last = k == AGAINST ? CHAIN - 1 : 0;
            code[count++] = (O){LL, last, 0}, code[count++] = (O){C, 0, k == AGAINST ? 0.5 : 0.25}, code[count++] = (O){ADD, 0, 0};
            code[count++] = (O){LS, last, 0}, code[count++] = (O){LL, CHAIN - 1 - last, 0}, code[count++] = (O){ST, N, 0};
        }
        handlers[k].length = count - handlers[k].start;
    }
    CHECK(count <= LEN(code));
    Spec spec = {nums, 1, inputs, CASES, NULL, 0, handlers, CASES, code, count, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    struct { PureResult result; PureFault fault; uint32_t pc; uint64_t work; double n; } got[2][CASES];
    char *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    for (int alone = 0; alone < 2; ++alone) {
        if (alone) setenv("PURE_JIT", "0", 1);
        if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
        CHECK(!alone || !module_a.jit);
        PureApp app;
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
        for (uint32_t k = 0; k < CASES; ++k) {
            got[alone][k].result = press(&app, k);
            got[alone][k].fault = app.fault, got[alone][k].pc = app.fault_pc, got[alone][k].work = app.work, got[alone][k].n = app.values[N].num;
        }
        pure_app_stop(&app);
        pure_module_release(&module_a);
    }
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(jit);
    double past = 0, taps[2][CHAIN] = {{0}};
    for (int r = 0; r < ROUNDS; ++r) {
        past = past + a * a / 1e18;
        for (int j = 0; j + 1 < CHAIN; ++j) taps[0][j] = taps[0][j + 1], taps[1][CHAIN - 1 - j] = taps[1][CHAIN - 2 - j];
        taps[0][CHAIN - 1] += 0.5, taps[1][0] += 0.25;
    }
    const double wanted[CASES] = {past, past, taps[0][0], taps[1][CHAIN - 1]}; /* (the fault leaves n as it was) */
    for (uint32_t k = 0; k < CASES; ++k) {
        if (got[0][k].result != got[1][k].result || got[0][k].fault != got[1][k].fault || got[0][k].pc != got[1][k].pc ||
            got[0][k].work != got[1][k].work || got[0][k].n != got[1][k].n || got[0][k].n != wanted[k] ||
            got[0][k].result != (k == GROWS ? PURE_INVALID : PURE_OK)) {
            fprintf(stderr, "settled_facts %u: result %d fault %d at %u work %llu n %.17g as loaded; %d, %d at %u, %llu, %.17g alone; wanted %.17g\n", k,
                    (int)got[0][k].result, (int)got[0][k].fault, got[0][k].pc, (unsigned long long)got[0][k].work, got[0][k].n,
                    (int)got[1][k].result, (int)got[1][k].fault, got[1][k].pc, (unsigned long long)got[1][k].work, got[1][k].n, wanted[k]);
            abort();
        }
    }
    CHECK(got[0][GROWS].fault == PURE_FAULT_NON_FINITE && got[0][GROWS].pc == product && past != floor(past) &&
          wanted[AGAINST] == 0.5 * (ROUNDS - CHAIN + 1) && wanted[ALONG] == 0.25 * (ROUNDS - CHAIN + 1));
    printf("{\"settled_facts\":%d}\n", (int)CASES);
}

/* A variable a nest assigns is to the tier what the module says it is, wherever the tier meets it first (core/module-jit.c,
 * tin): an index is of its own list and a bool a bool where they enter a nest's loop, and a bool field's cell is a bool
 * (by its position and by its key). Each handler runs as the module loads and on the executor alone, to the same
 * result, fault, place, work and states (each state's 8 bytes), and to what is written here. In a checking build each
 * but one begins its nest's tier code (pure_tier_begun): the one copies an index made at -0, which the tier refuses where
 * it begins, as it refuses any local it takes as whole whose bits are no whole number's, so the generic code runs it.
 * The lists have two fields: a list of one field and no key is a typed buffer, whose cells the tier never reads.
 *   bools  or, not, local   a bool state or local the loop sets and reads (a state was left at 8.0 and 9.0)
 *          oneway           set on two ways, so that where they meet the first way is the loop's own value
 *          both             two bool states, the first true where the nest begins
 *          break            a bool state as a BREAK leaves it
 *          cell, localcell  `if (n < 2 ? row.f : n < 4)`: the cell of a bool field where two ways meet
 *          found            the same by a key
 *          seven, half      a number state beside a bool: a whole one that enters the nest at 7, and one at 2.5 that
 *                           the loop adds halves to (a whole one at 2.5 is refused where the tier begins)
 *   sums   cell             the same of a number's cell (no bool: a half stays a half)
 *          two              two indexes of two lists moved on in one loop
 *          enter            an index that enters the loop at 2
 *          inner            an index moved on in an inner loop alone
 *          sum              n = n + p.v; p = p + 1, state 0 a number and no list (the process stopped)
 *          giveup           a move by 2^64, which the tier gives to the executor with the index on the stack
 *          zero             an index at -0 copied in the loop: refused where the tier begins */
static void carried_kinds(void) {
    enum { N, FLAG, MARK, FS, KS, XS = 1, YS = 2, LOOP_ = PURE_OP_LOOP, BREAK_ = PURE_OP_BREAK, LL_ = PURE_OP_LOCAL_LOAD,
           LS_ = PURE_OP_LOCAL_STORE, EQ_ = PURE_OP_EQ, LT_ = PURE_OP_LT, NOT_ = PURE_OP_NOT, AND_ = PURE_OP_AND, OR_ = PURE_OP_OR,
           EACH_ = PURE_OP_EACH, ROW_ = PURE_OP_ROW, FIND_ = PURE_OP_LIST_FIND, AT_ = PURE_OP_INDEX_AT, BOOLS = 11, SUMS = 7,
           B = 2 | 2u << 8, A = 1, PX = 0 | 1u << 8 | XS << 16, PY = 0 | 1u << 8 | YS << 16, QX = 1 | 1u << 8 | XS << 16 };
    static const S nums[] = {{"n", 0}};
    static const T bool_states[] = {{"flag", 5, 0}, {"mark", 5, 0}, {"let.fs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                                    {"let.ks", 3 | (uint32_t)(PURE_LIST_ROWS | 1) << 8, 1}};
    static const T sum_states[] = {{"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"let.ys", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF flag_fields[] = {{"f", 2, 0}, {"g", 0, 0}}, keyed_fields[] = {{"k", 0, 0}, {"f", 2, 0}},
                    row_fields[] = {{"v", 0, 0}, {"w", 0, 0}};
    static const R bool_records[] = {{"Flag", flag_fields, 2}, {"Keyed", keyed_fields, 2}}, sum_records[] = {{"Row", row_fields, 2}};
    static const char *const bool_names[BOOLS] = {"or", "not", "local", "oneway", "both", "break", "cell", "localcell", "found",
                                                  "seven", "half"};
    static const char *const sum_names[SUMS] = {"cell", "two", "enter", "inner", "sum", "giveup", "zero"};
    static const double bool_wanted[BOOLS][3] = {{5, 1, 0}, {5, 0, 0}, {1, 0, 0}, {4, 0, 0}, {1, 1, 0}, {6, 0, 1}, {4, 0, 0}, {4, 0, 0},
                                                 {4, 0, 0}, {10, 1, 0}, {4, 0, 1}};
    static const double sum_wanted[SUMS][3] = {{7}, {31}, {4}, {141}, {410}, {1}, {-0.0}};
    static I inputs[BOOLS];
    static char input_names[BOOLS][8], keys[BOOLS][8];
    for (uint32_t k = 0; k < BOOLS; ++k) {
        snprintf(input_names[k], sizeof(input_names[k]), "k%u", k), snprintf(keys[k], sizeof(keys[k]), "Key%c", 'A' + (int)k);
        inputs[k] = (I){input_names[k], keys[k], 0, NULL, 0};
    }
    static O code[2][400];
    H handlers[2][BOOLS];
    uint32_t count = 0, at, ways[3];
    O *c = code[0];
#define OP(o, a, v) (c[count++] = (O){(uint8_t)(o), (uint32_t)(a), (double)(v)})
#define BEGIN(k, n0, f0, m0) (handlers[0][k] = (H){2 * (k) + 1, count, 0}, OP(C, 0, n0), OP(ST, N, 0), OP(C, 1, f0), OP(ST, FLAG, 0), \
                              OP(C, 1, m0), OP(ST, MARK, 0))
#define ROUNDS(n, slot) (OP(C, 0, 0), OP(C, 0, n), at = count, OP(LOOP_, slot, 0))
#define CLOSE(slot) (c[at].arg = (uint32_t)(slot) | (count - at - 1) << 16)
#define WAY(w, o) (ways[w] = count, OP(o, 0, 0))
#define LAND(w) (c[ways[w]].arg = count)
#define ADD1 (OP(L, N, 0), OP(C, 0, 1), OP(ADD, 0, 0), OP(ST, N, 0))
#define FILLF for (int r = 0; r < 5; ++r) OP(C, 1, r == 0 || r == 2 || r == 3), OP(C, 0, 0), OP(LA, FS, 0)
#define FILLK for (int r = 0; r < 6; ++r) OP(C, 0, r), OP(C, 1, r < 2), OP(LA, KS, 0)
    BEGIN(0, 0, 0, 0), ROUNDS(10, 0); /* or: flag = flag or i == 5; if flag { n = n + 1 } */
    OP(L, FLAG, 0), OP(LL_, 0, 0), OP(C, 0, 5), OP(EQ_, 0, 0), OP(OR_, 0, 0), OP(ST, FLAG, 0), OP(L, FLAG, 0), WAY(0, JZ), ADD1, LAND(0), CLOSE(0);
    BEGIN(1, 0, 0, 0), ROUNDS(10, 0); /* not: mark = not mark; if mark { n = n + 1 } */
    OP(L, MARK, 0), OP(NOT_, 0, 0), OP(ST, MARK, 0), OP(L, MARK, 0), WAY(0, JZ), ADD1, LAND(0), CLOSE(0);
    BEGIN(2, 0, 0, 0), OP(C, 1, 0), OP(LS_, B, 0), ROUNDS(10, 0); /* local: if b { n = n + 1 }; b = i == 5 */
    OP(LL_, B, 0), WAY(0, JZ), ADD1, LAND(0), OP(LL_, 0, 0), OP(C, 0, 5), OP(EQ_, 0, 0), OP(LS_, B, 0), CLOSE(0);
    BEGIN(3, 0, 0, 0), OP(C, 1, 0), OP(LS_, B, 0), ROUNDS(10, 0); /* oneway: if i == 3 { b = i < 9 }; if i == 7 { b = i < 2 }; if b { n = n + 1 } */
    OP(LL_, 0, 0), OP(C, 0, 3), OP(EQ_, 0, 0), WAY(0, JZ), OP(LL_, 0, 0), OP(C, 0, 9), OP(LT_, 0, 0), OP(LS_, B, 0), LAND(0);
    OP(LL_, 0, 0), OP(C, 0, 7), OP(EQ_, 0, 0), WAY(0, JZ), OP(LL_, 0, 0), OP(C, 0, 2), OP(LT_, 0, 0), OP(LS_, B, 0), LAND(0);
    OP(LL_, B, 0), WAY(0, JZ), ADD1, LAND(0), CLOSE(0);
    BEGIN(4, 0, 1, 0), ROUNDS(5, 0); /* both: if flag and not mark { n = n + 1 }; mark = flag and i < 3; flag = mark or i == 4 */
    OP(L, FLAG, 0), OP(L, MARK, 0), OP(NOT_, 0, 0), OP(AND_, 0, 0), WAY(0, JZ), ADD1, LAND(0);
    OP(L, FLAG, 0), OP(LL_, 0, 0), OP(C, 0, 3), OP(LT_, 0, 0), OP(AND_, 0, 0), OP(ST, MARK, 0);
    OP(L, MARK, 0), OP(LL_, 0, 0), OP(C, 0, 4), OP(EQ_, 0, 0), OP(OR_, 0, 0), OP(ST, FLAG, 0), CLOSE(0);
    BEGIN(5, 0, 0, 0), ROUNDS(10, 0); /* break: mark = not mark; if i == 6 { break }; n = n + 1 */
    OP(L, MARK, 0), OP(NOT_, 0, 0), OP(ST, MARK, 0), OP(LL_, 0, 0), OP(C, 0, 6), OP(EQ_, 0, 0), WAY(0, JZ), OP(BREAK_, 0, 0), LAND(0), ADD1, CLOSE(0);
    for (int local = 0; local < 2; ++local) { /* cell, localcell: for row in fs { if (n < 2 ? row.f : n < 4) { n = n + 1 } } */
        BEGIN(6 + local, 0, 0, 0);
        FILLF;
        at = count, OP(EACH_, 0, 0);
        OP(L, N, 0), OP(C, 0, 2), OP(LT_, 0, 0), WAY(0, JZ), OP(ROW_, FS, 0), OP(IG, ITEM(FS, 0), 0);
        if (local) OP(LS_, B, 0);
        WAY(1, JMP), LAND(0), OP(L, N, 0), OP(C, 0, 4), OP(LT_, 0, 0);
        if (local) OP(LS_, B, 0);
        LAND(1);
        if (local) OP(LL_, B, 0);
        WAY(0, JZ), ADD1, LAND(0);
        c[at].arg = WALKING(FS, count - at - 1);
    }
    BEGIN(8, 0, 0, 0); /* found: for i in 0 .. 6 { if (n < 2 ? ks.find(i).f : n < 4) { n = n + 1 } } */
    FILLK;
    ROUNDS(6, 0), OP(L, N, 0), OP(C, 0, 2), OP(LT_, 0, 0), WAY(0, JZ), OP(LL_, 0, 0), OP(FIND_, KS, 0), OP(IG, ITEM(KS, 1), 0);
    WAY(1, JMP), LAND(0), OP(L, N, 0), OP(C, 0, 4), OP(LT_, 0, 0), LAND(1), WAY(0, JZ), ADD1, LAND(0), CLOSE(0);
    BEGIN(9, 7, 0, 0), ROUNDS(3, 0), OP(L, FLAG, 0), OP(NOT_, 0, 0), OP(ST, FLAG, 0), ADD1, CLOSE(0); /* seven: flag = not flag; n = n + 1 */
    BEGIN(10, 2.5, 0, 0), ROUNDS(3, 0), OP(L, MARK, 0), OP(NOT_, 0, 0), OP(ST, MARK, 0); /* half: mark = not mark; n = n + 0.5 */
    OP(L, N, 0), OP(C, 0, 0.5), OP(ADD, 0, 0), OP(ST, N, 0), CLOSE(0);
    for (uint32_t k = 0; k < BOOLS; ++k) handlers[0][k].length = (k + 1 < BOOLS ? handlers[0][k + 1].start : count) - handlers[0][k].start;
    const uint32_t bool_count = count;
#undef BEGIN
    count = 0, c = code[1];
#define BEGIN(k) (handlers[1][k] = (H){2 * (k) + 1, count, 0}, OP(C, 0, 0), OP(ST, N, 0))
#define FILL for (int r = 0; r < 7; ++r) OP(C, 0, r + 1), OP(C, 0, 0), OP(LA, r < 5 ? XS : YS, 0)
    BEGIN(0);
    FILL; /* cell: for row in xs { a = n < 4 ? row.v : 0.5; n = n + a } */
    at = count, OP(EACH_, 0, 0), OP(L, N, 0), OP(C, 0, 4), OP(LT_, 0, 0), WAY(0, JZ), OP(ROW_, XS, 0), OP(IG, ITEM(XS, 0), 0), OP(LS_, A, 0);
    WAY(1, JMP), LAND(0), OP(C, 0, 0.5), OP(LS_, A, 0), LAND(1), OP(L, N, 0), OP(LL_, A, 0), OP(ADD, 0, 0), OP(ST, N, 0);
    c[at].arg = WALKING(XS, count - at - 1);
    BEGIN(1);
    FILL;
    OP(XF, YS, 0), OP(LS_, PY, 0), OP(XF, XS, 0), OP(LS_, QX, 0); /* two: three times p = p + 1 (of ys), q = q + 1 (of xs); n = p + 10 q */
    ROUNDS(3, 2), OP(LL_, PY, 0), OP(C, 0, 1), OP(XM, YS, 0), OP(LS_, PY, 0), OP(LL_, QX, 0), OP(C, 0, 1), OP(XM, XS, 0), OP(LS_, QX, 0), CLOSE(2);
    OP(LL_, PY, 0), OP(XN, YS, 0), OP(LL_, QX, 0), OP(XN, XS, 0), OP(C, 0, 10), OP(MUL, 0, 0), OP(ADD, 0, 0), OP(ST, N, 0);
    BEGIN(2);
    FILL;
    OP(XF, XS, 0), OP(C, 0, 2), OP(XM, XS, 0), OP(LS_, QX, 0); /* enter: q = xs's item 2; twice q = q + 1; n = q */
    ROUNDS(2, 2), OP(LL_, QX, 0), OP(C, 0, 1), OP(XM, XS, 0), OP(LS_, QX, 0), CLOSE(2), OP(LL_, QX, 0), OP(XN, XS, 0), OP(ST, N, 0);
    BEGIN(3);
    FILL;
    OP(XF, YS, 0), OP(LS_, PY, 0), ROUNDS(2, 2); /* inner: twice, three times n = n + p.v; p = p + 1 (of ys); n = n + 100 p */
    {
        uint32_t outer = at;
        ROUNDS(3, 3), OP(L, N, 0), OP(LL_, PY, 0), OP(IG, ITEM(YS, 0), 0), OP(ADD, 0, 0), OP(ST, N, 0);
        OP(LL_, PY, 0), OP(C, 0, 1), OP(XM, YS, 0), OP(LS_, PY, 0), CLOSE(3);
        at = outer, CLOSE(2);
    }
    OP(LL_, PY, 0), OP(XN, YS, 0), OP(C, 0, 100), OP(MUL, 0, 0), OP(L, N, 0), OP(ADD, 0, 0), OP(ST, N, 0);
    BEGIN(4);
    FILL;
    OP(XF, XS, 0), OP(LS_, PX, 0), ROUNDS(4, 2); /* sum: four times n = n + p.v; p = p + 1 (of xs); n = n + 100 p */
    OP(L, N, 0), OP(LL_, PX, 0), OP(IG, ITEM(XS, 0), 0), OP(ADD, 0, 0), OP(ST, N, 0), OP(LL_, PX, 0), OP(C, 0, 1), OP(XM, XS, 0), OP(LS_, PX, 0), CLOSE(2);
    OP(LL_, PX, 0), OP(XN, XS, 0), OP(C, 0, 100), OP(MUL, 0, 0), OP(L, N, 0), OP(ADD, 0, 0), OP(ST, N, 0);
    BEGIN(5);
    FILL;
    OP(XF, YS, 0), OP(LS_, PY, 0), ROUNDS(3, 2); /* giveup: three times p = p moved on by 2^64 (of ys); n = p */
    OP(LL_, PY, 0), OP(C, 0, 0x1p64), OP(XM, YS, 0), OP(LS_, PY, 0), CLOSE(2), OP(LL_, PY, 0), OP(XN, YS, 0), OP(ST, N, 0);
    BEGIN(6);
    FILL;
    OP(C, 0, -0.0), OP(AT_, XS, 0), OP(LS_, QX, 0), ROUNDS(3, 2); /* zero: q = xs's item at -0; three times p = q; n = p */
    OP(LL_, QX, 0), OP(LS_, PX, 0), CLOSE(2), OP(LL_, PX, 0), OP(XN, XS, 0), OP(ST, N, 0);
    for (uint32_t k = 0; k < SUMS; ++k) handlers[1][k].length = (k + 1 < SUMS ? handlers[1][k + 1].start : count) - handlers[1][k].start;
    const uint32_t sum_count = count;
#undef OP
#undef BEGIN
#undef ROUNDS
#undef CLOSE
#undef WAY
#undef LAND
#undef ADD1
#undef FILLF
#undef FILLK
#undef FILL
    CHECK(bool_count <= LEN(code[0]) && sum_count <= LEN(code[1]));
    const Spec specs[2] = {
        {nums, 1, inputs, BOOLS, NULL, 0, handlers[0], BOOLS, code[0], bool_count, NULL, 0, bool_states, 4, NULL, 0, NULL, 0, bool_records, 2, NULL, 0},
        {nums, 1, inputs, SUMS, NULL, 0, handlers[1], SUMS, code[1], sum_count, NULL, 0, sum_states, 2, NULL, 0, NULL, 0, sum_records, 1, NULL, 0}};
    const uint32_t cases[2] = {BOOLS, SUMS}, states[2] = {3, 1};
    const char *const *names[2] = {bool_names, sum_names};
    const double (*wanted[2])[3] = {bool_wanted, sum_wanted};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    unsetenv("PURE_EMIT"); /* (the emitted code is not the tier: the tier is what this holds) */
    unsigned begun_count = 0;
    for (int s = 0; s < 2; ++s) { /* the sums last: its first handler that fails stops the process */
        struct { PureResult result; PureFault fault; uint32_t pc; uint64_t work, begun; PureValue v[3]; } got[2][BOOLS];
        bool tiered = false;
        for (int alone = 0; alone < 2; ++alone) {
            if (alone) setenv("PURE_JIT", "0", 1);
            else unsetenv("PURE_JIT");
            if (load(specs[s], &module_a) != PURE_OK) { fprintf(stderr, "carried_kinds: %s\n", error); abort(); }
            CHECK(!alone || !module_a.jit);
            if (!alone) tiered = module_a.jit != NULL;
            CHECK(!module_a.list_buffer[s ? XS : FS] && !module_a.list_buffer[s ? YS : KS]); /* (no typed buffers) */
            PureApp app;
            CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
            for (uint32_t k = 0; k < cases[s]; ++k) {
                uint64_t begun = 0;
#if defined(__aarch64__) && defined(__linux__) && defined(PURE_STACK_TEST)
                begun = pure_tier_begun;
#endif
                got[alone][k].result = press(&app, k);
#if defined(__aarch64__) && defined(__linux__) && defined(PURE_STACK_TEST)
                begun = pure_tier_begun - begun;
#endif
                got[alone][k].fault = app.fault, got[alone][k].pc = app.fault_pc, got[alone][k].work = app.work, got[alone][k].begun = begun;
                for (uint32_t v = 0; v < states[s]; ++v) got[alone][k].v[v] = app.values[v];
            }
            pure_app_stop(&app);
            pure_module_release(&module_a);
        }
        bool wrong = false;
        for (uint32_t k = 0; k < cases[s]; ++k) {
            bool same = got[0][k].result == PURE_OK && got[1][k].result == PURE_OK && got[0][k].fault == got[1][k].fault &&
                        got[0][k].pc == got[1][k].pc && got[0][k].work == got[1][k].work;
            for (uint32_t v = 0; v < states[s]; ++v)
                same = same && !memcmp(&got[0][k].v[v], &got[1][k].v[v], sizeof(double)) && !memcmp(&got[1][k].v[v], &wanted[s][k][v], sizeof(double));
            if (same) continue;
            wrong = true;
            fprintf(stderr, "carried_kinds %s/%s: result %d and %d, work %llu and %llu", s ? "sums" : "bools", names[s][k], (int)got[0][k].result,
                    (int)got[1][k].result, (unsigned long long)got[0][k].work, (unsigned long long)got[1][k].work);
            for (uint32_t v = 0; v < states[s]; ++v) {
                uint64_t a, b, w;
                memcpy(&a, &got[0][k].v[v], 8), memcpy(&b, &got[1][k].v[v], 8), memcpy(&w, &wanted[s][k][v], 8);
                fprintf(stderr, "; state %u %016llx as loaded, %016llx alone, %016llx wanted", v, (unsigned long long)a, (unsigned long long)b,
                        (unsigned long long)w);
            }
            fputc('\n', stderr);
        }
        if (wrong) abort();
#if defined(__aarch64__) && defined(__linux__) && defined(PURE_STACK_TEST)
        if (tiered)
            for (uint32_t k = 0; k < cases[s]; ++k) { /* each nest's tier code began, but the one refused where it begins */
                bool refused = s == 1 && k == SUMS - 1;
                if ((got[0][k].begun > 0) == refused) {
                    fprintf(stderr, "carried_kinds %s/%s: the tier's code began %llu times\n", s ? "sums" : "bools", names[s][k],
                            (unsigned long long)got[0][k].begun);
                    abort();
                }
                begun_count += !refused;
            }
#endif
        (void)tiered;
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"carried_kinds\":{\"cases\":%u,\"begun\":%u}}\n", BOOLS + SUMS, begun_count);
}

/* Loops (docs/design/018): LOOP counts from low up to before high with a
 * local holding the value, BREAK ends the innermost loop, walks nest, and
 * an event's list (let.name) is the event's alone. Work counts as a loop
 * goes round, and what an event adds counts as it adds it: a loop that
 * would not end, or would fill the memory, fails and changes nothing. */
static void loops(void) {
    enum { N, S_, XS, SEEN, PAGES, LOOP = PURE_OP_LOOP, BREAK = PURE_OP_BREAK, LL = PURE_OP_LOCAL_LOAD,
           EQ_ = PURE_OP_EQ, MOD_ = PURE_OP_MOD, HAS_ = PURE_OP_LIST_HAS, EACH_ = PURE_OP_EACH, REQ = PURE_OP_REQUIRE };
#define BODY(slot, length) ((uint32_t)(slot) | (uint32_t)(length) << 16)
    static const S nums[] = {{"n", 0}, {"s", 0}};
    static const T states[] = {{"xs", 3, 0}, {"let.seen", 3 | (uint32_t)(PURE_LIST_ROWS | 1) << 8, 0},
                               {"let.pages", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}};
    static const RF row_fields[] = {{"value", 0, 0}}, page_fields[] = {{"body", 1, 0}};
    static const R records[] = {{"row", row_fields, 1}, {"page", page_fields, 1}};
    static char page[4001];
    memset(page, 'p', 4000);
    static const char *constants[2];
    constants[0] = "";
    constants[1] = page;
    static const I inputs[] = {KEY("sum", "KeyS"), KEY("brk", "KeyB"), KEY("nest", "KeyN"), KEY("seen", "KeyE"),
                               KEY("huge", "KeyH"), KEY("pages", "KeyP"), KEY("wide", "KeyI"), KEY("frac", "KeyF"),
                               KEY("idle", "KeyZ"), KEY("add", "KeyA"), KEY("mid", "KeyM")};
    O code[] = {
        /* sum: s = 0; for i in 0 .. n { s = s + i } (9) */
        {C, 0, 0}, {ST, S_, 0}, {C, 0, 0}, {L, N, 0}, {LOOP, BODY(0, 4), 0}, {L, S_, 0}, {LL, 0, 0}, {ADD, 0, 0}, {ST, S_, 0},
        /* brk at 9: s = 0; for i in 0 .. 100 { if i == 5 { break }; s = s + 1 } (14) */
        {C, 0, 0}, {ST, S_, 0}, {C, 0, 0}, {C, 0, 100}, {LOOP, BODY(0, 9), 0},
        {LL, 0, 0}, {C, 0, 5}, {EQ_, 0, 0}, {JZ, 19, 0}, {BREAK, 0, 0}, {L, S_, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, S_, 0},
        /* nest at 23: s = 0; for a in xs { for b in xs { s = s + 1 } };
         * for i in 0 .. 3 { for j in 0 .. 10 { if j == 2 { break }; s = s + 100 } } (23) */
        {C, 0, 0}, {ST, S_, 0}, {EACH_, WALKING(XS, 5), 0}, {EACH_, WALKING(XS, 4), 0}, {L, S_, 0}, {C, 0, 1}, {ADD, 0, 0},
        {ST, S_, 0},
        {C, 0, 0}, {C, 0, 3}, {LOOP, BODY(0, 12), 0}, {C, 0, 0}, {C, 0, 10}, {LOOP, BODY(1, 9), 0},
        {LL, 1, 0}, {C, 0, 2}, {EQ_, 0, 0}, {JZ, 42, 0}, {BREAK, 0, 0}, {L, S_, 0}, {C, 0, 100}, {ADD, 0, 0}, {ST, S_, 0},
        /* seen at 46: for i in 0 .. 10 { if !seen.has(i mod 3) { seen.add(row { i mod 3 }) } };
         * s = seen.count (15) */
        {C, 0, 0}, {C, 0, 10}, {LOOP, BODY(0, 10), 0}, {LL, 0, 0}, {C, 0, 3}, {MOD_, 0, 0}, {HAS_, SEEN, 0}, {NOT, 0, 0},
        {JZ, 59, 0}, {LL, 0, 0}, {C, 0, 3}, {MOD_, 0, 0}, {LA, SEEN, 0}, {LC, SEEN, 0}, {ST, S_, 0},
        /* huge at 61: for i in 0 .. 1e15 { s = s + 1 } (7) */
        {C, 0, 0}, {C, 0, 1e15}, {LOOP, BODY(0, 4), 0}, {L, S_, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, S_, 0},
        /* pages at 68: s = 1; for i in 0 .. 1e6 { pages.append(page { big }) } (7) */
        {C, 0, 1}, {ST, S_, 0}, {C, 0, 0}, {C, 0, 1e6}, {LOOP, BODY(0, 2), 0}, {TK, 1, 0}, {LA, PAGES, 0},
        /* wide at 75: s = 0; for i in max - 3 .. max (i64s) { s = s + 1 }; require the last i was max - 1 (12) */
        {C, 0, 0}, {ST, S_, 0}, {C, 2, 0}, {C, 2, 0}, {LOOP, BODY(2, 4) | PURE_LOOP_INTEGER, 0}, {L, S_, 0}, {C, 0, 1},
        {ADD, 0, 0}, {ST, S_, 0}, {LL, 2 | 3 << 8, 0}, {C, 2, 0}, {PURE_OP_I64_COMPARE, PURE_EQUAL, 0},
        /* frac at 88: for i in 0 .. 2.5 { } (3) */
        {REQ, 0, 0}, {C, 0, 0}, {C, 0, 2.5}, {LOOP, BODY(0, 0), 0},
        /* idle at 91: for i in 0 .. 1e15 { } (3); add at 94: xs.append(row { n }); n = n + 1 (6) */
        {C, 0, 0}, {C, 0, 1e15}, {LOOP, BODY(0, 0), 0},
        {L, N, 0}, {LA, XS, 0}, {L, N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, N, 0},
        /* mid at 100: a = 0; x = 1; for i in 0 .. 40 { t = x * 3 - x, with x = 5 set while x * 3 and x wait on the
         * stack; a = a + t }; s = a (21). A set that does not end its statement, as all but the last set of a
         * statement of several are (u, t = 5, t * 3): x is no recurrence of the loop's batches (their x = e is a
         * whole statement). */
        {C, 0, 0}, {PURE_OP_LOCAL_STORE, 3, 0}, {C, 0, 1}, {PURE_OP_LOCAL_STORE, 1, 0}, {C, 0, 0}, {C, 0, 40},
        {LOOP, BODY(0, 12), 0}, {LL, 1, 0}, {C, 0, 3}, {PURE_OP_MUL, 0, 0}, {LL, 1, 0}, {C, 0, 5}, {PURE_OP_LOCAL_STORE, 1, 0},
        {PURE_OP_SUB, 0, 0}, {PURE_OP_LOCAL_STORE, 2, 0}, {LL, 3, 0}, {LL, 2, 0}, {ADD, 0, 0}, {PURE_OP_LOCAL_STORE, 3, 0},
        {LL, 3, 0}, {ST, S_, 0},
    };
    code[77] = IC(INT64_MAX - 3);
    code[78] = IC(INT64_MAX);
    code[85] = IC(INT64_MAX - 1);
    static const H handlers[] = {{1, 0, 9}, {3, 9, 14}, {5, 23, 23}, {7, 46, 15}, {9, 61, 7}, {11, 68, 7},
                                 {13, 75, 13}, {15, 88, 3}, {17, 91, 3}, {19, 94, 6}, {21, 100, 21}};
    Spec spec = {nums, 2, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0, states, 3,
                 constants, 2, NULL, 0, records, 2, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    CHECK(module_a.state_key[SEEN] == 1 && module_a.state_flags[SEEN] == PURE_LIST_ROWS >> 8);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (int k = 0; k < 10; ++k) CHECK(press(&app, 9) == PURE_OK);
    CHECK(app.values[N].num == 10 && pure_list_count(app.lists[XS]) == 10);
    CHECK(press(&app, 0) == PURE_OK && app.values[S_].num == 45);
    CHECK(app.work == 9 + 10 * (4 + 1)); /* the LOOP counts its block and itself each time round */
    CHECK(press(&app, 1) == PURE_OK && app.values[S_].num == 5);
    CHECK(press(&app, 2) == PURE_OK && app.values[S_].num == 100 + 3 * 2 * 100);
    CHECK(press(&app, 3) == PURE_OK && app.values[S_].num == 3 && !pure_list_count(app.lists[SEEN]));
    CHECK(press(&app, 3) == PURE_OK && app.values[S_].num == 3); /* each event's own */
    CHECK(press(&app, 6) == PURE_OK && app.values[S_].num == 3);
    CHECK(press(&app, 10) == PURE_OK && app.values[S_].num == 2 + 39 * 10); /* x: 1, then 5 */
    CHECK(press(&app, 3) == PURE_OK && app.values[S_].num == 3);
    /* A loop that would not end runs out of work, by default too, and changes nothing. */
    CHECK(press(&app, 4) == PURE_LIMIT && app.fault == PURE_FAULT_WORK && app.values[S_].num == 3);
    CHECK(app.work <= PURE_WORK_DEFAULT && app.work > PURE_WORK_DEFAULT - 5);
    CHECK(press(&app, 8) == PURE_LIMIT && app.fault == PURE_FAULT_WORK);
    CHECK(press(&app, 7) == PURE_LIMIT && app.fault == PURE_FAULT_LIMIT); /* not a whole number */
    /* A list that would fill the memory fails as it passes the default room, or the budget. */
    CHECK(press(&app, 5) == PURE_BUDGET && app.fault == PURE_FAULT_MEMORY &&
          app.values[S_].num == 3 && !pure_list_count(app.lists[PAGES]));
    CHECK(app.grown > (int64_t)PURE_GROWTH_DEFAULT && app.grown < (int64_t)PURE_GROWTH_DEFAULT + 8192);
    pure_app_memory(&app, 1 << 20);
    CHECK(press(&app, 5) == PURE_BUDGET && app.fault == PURE_FAULT_MEMORY &&
          app.grown < (1 << 20) + 8192 && !pure_list_count(app.lists[PAGES]));
    pure_app_memory(&app, 0);
    pure_app_work(&app, 10); /* a budget of its own: the sum's 9, and not one time round */
    CHECK(press(&app, 0) == PURE_LIMIT && app.values[S_].num == 3);
    pure_app_stop(&app);
    /* Without the tier's machine code the executor runs the loops, by batches where the load planned them: the
     * same answers ("mid", of 40 rounds where a batch takes 16 or more, by rounds: its x is not a batch's
     * recurrence). */
    pure_jit_free(module_a.jit);
    module_a.jit = NULL;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (int k = 0; k < 10; ++k) CHECK(press(&app, 9) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && app.values[S_].num == 45);
    CHECK(press(&app, 10) == PURE_OK && app.values[S_].num == 2 + 39 * 10);
    CHECK(press(&app, 2) == PURE_OK && app.values[S_].num == 100 + 3 * 2 * 100);
    pure_app_stop(&app);
    /* The plan and the pass made to disagree (test-only: "mid"'s set taken for a recurrence's, as it was before):
     * the batch finds its stack short, fails, and the rounds answer. Before, it read and wrote outside its stack. */
    extern bool pure_batch_test_loose;
    pure_batch_test_loose = true;
    CHECK(load(spec, &module_a) == PURE_OK);
    pure_jit_free(module_a.jit);
    module_a.jit = NULL;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(press(&app, 10) == PURE_OK && app.values[S_].num == 2 + 39 * 10);
    for (int k = 0; k < 10; ++k) CHECK(press(&app, 9) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && app.values[S_].num == 45);
    pure_app_stop(&app);
    pure_batch_test_loose = false;
    CHECK(load(spec, &module_a) == PURE_OK);

    /* What the verifier refuses. */
    static const O outside[] = {{BREAK, 0, 0}};
    static const O valued[] = {{C, 0, 0}, {C, 0, 1}, {LOOP, BODY(0, 3), 0}, {C, 0, 1}, {BREAK, 0, 0}, {ST, S_, 0}};
    static const O into[] = {{C, 1, 1}, {JZ, 5, 0}, {C, 0, 0}, {C, 0, 1}, {LOOP, BODY(0, 2), 0}, {C, 0, 1}, {ST, S_, 0}};
    static const O typed[] = {{C, 1, 1}, {C, 0, 1}, {LOOP, BODY(0, 0), 0}};
    static const O flagged[] = {{C, 0, 0}, {C, 0, 1}, {LOOP, BODY(0, 0) | 1u << 9, 0}};
    static const O two_ways[] = {{C, 0, 0}, {C, 0, 1}, {LOOP, BODY(0, 0), 0}, {XF, XS, 0}, {PURE_OP_LOCAL_STORE, 0 | 1 << 8 | XS << 16, 0}};
    static const O into_outer[] = {{EACH_, WALKING(XS, 5), 0}, {C, 0, 0}, {C, 0, 1}, {LOOP, BODY(0, 2), 0}, {C, 0, 1}, {LA, XS, 0}};
    /* A loop's slot is its own while it runs: its block does not store to it, and no loop within counts in it. */
    static const O slot_stored[] = {{C, 0, 0}, {C, 0, 3}, {LOOP, BODY(0, 2), 0}, {C, 0, 7}, {PURE_OP_LOCAL_STORE, 0, 0}};
    static const O slot_shared[] = {{C, 0, 0}, {C, 0, 3}, {LOOP, BODY(0, 3), 0}, {C, 0, 0}, {C, 0, 2}, {LOOP, BODY(0, 0), 0}};
    O deep[8 * 3 + 2];
    for (unsigned d = 0; d < 9; ++d) {
        if (d == 8) { deep[24] = (O){C, 0, 1}; deep[25] = (O){ST, S_, 0}; break; }
        deep[3 * d] = (O){C, 0, 0};
        deep[3 * d + 1] = (O){C, 0, 1};
        deep[3 * d + 2] = (O){LOOP, BODY(d, 26 - 3 * d - 3), 0}; /* (each counts in a slot of its own) */
    }
    enum { DEEPER = 40 }; /* nested past what a run keeps on its stack (027's 4f-4): its app's room */
    O deeper[DEEPER * 3 + 4];
    for (unsigned d = 0; d < DEEPER; ++d) {
        deeper[3 * d] = (O){C, 0, 0};
        deeper[3 * d + 1] = (O){C, 0, 2}; /* each twice: the innermost 2^40 times past any budget, so its first fault */
        deeper[3 * d + 2] = (O){LOOP, BODY(d, DEEPER * 3 + 4 - 3 * d - 3), 0};
    }
    deeper[3 * DEEPER] = (O){PURE_OP_LOAD, S_, 0};
    deeper[3 * DEEPER + 1] = (O){C, 0, 1};
    deeper[3 * DEEPER + 2] = (O){PURE_OP_ADD, 0, 0};
    deeper[3 * DEEPER + 3] = (O){ST, S_, 0};
    const struct { const O *code; size_t count; const char *why; } refused[] = {
        {outside, LEN(outside), "break outside a loop"},
        {valued, LEN(valued), "break with values on the stack"},
        {into, LEN(into), "branch into a loop"},
        {typed, LEN(typed), "operand type"},
        {flagged, LEN(flagged), "no such state"},
        {two_ways, LEN(two_ways), "local used as two things"},
        {into_outer, LEN(into_outer), "insert into the list walked"},
        {slot_stored, LEN(slot_stored), "loop's slot set in its block"},
        {slot_shared, LEN(slot_shared), "loop's slot set in its block"},
    };
    for (size_t i = 0; i < LEN(refused); ++i) {
        H one[] = {{1, 0, (uint32_t)refused[i].count}};
        Spec bad = spec;
        bad.o = refused[i].code;
        bad.no = refused[i].count;
        bad.h = one;
        bad.nh = 1;
        if (load(bad, &module_b) == PURE_OK || !strstr(error, refused[i].why)) {
            fprintf(stderr, "loop case %zu: expected '%s', got '%s'\n", i, refused[i].why, error);
            abort();
        }
    }
    H eight[] = {{1, 0, LEN(deep)}};
    Spec nested = spec;
    nested.o = deep;
    nested.no = LEN(deep);
    nested.h = eight;
    nested.nh = 1;
    CHECK(load(nested, &module_b) == PURE_OK && module_b.nesting == 8 && module_b.runner != 2); /* on the stack */
    H forty[] = {{1, 0, LEN(deeper)}};
    nested.o = deeper, nested.no = LEN(deeper), nested.h = forty;
    CHECK(load(nested, &module_b) == PURE_OK && module_b.nesting == DEEPER && module_b.runner == 2 && (!module_b.jit || emitting()));
    PureApp deep_app;
    CHECK(pure_app_start(&deep_app, &module_b, (PureData){0}) == PURE_OK);
    pure_app_work(&deep_app, 100000); /* (2^40 rounds would never end) */
    CHECK(press(&deep_app, 0) == PURE_LIMIT && deep_app.fault == PURE_FAULT_WORK && deep_app.values[S_].num == 0);
    pure_app_work(&deep_app, 0);
    pure_app_stop(&deep_app);
    for (unsigned d = 0; d < DEEPER; ++d) deeper[3 * d + 1] = (O){C, 0, d % 2 ? 1 : 2}; /* 2^20 rounds */
    CHECK(load(nested, &module_b) == PURE_OK && pure_app_start(&deep_app, &module_b, (PureData){0}) == PURE_OK);
    pure_app_work(&deep_app, UINT64_C(1) << 40);
    CHECK(press(&deep_app, 0) == PURE_OK && deep_app.values[S_].num == 1 << 20 && press(&deep_app, 0) == PURE_OK &&
          deep_app.values[S_].num == 2 << 20);
    pure_app_stop(&deep_app);
    pure_module_release(&module_b);
    pure_module_release(&module_a);
#undef BODY
    puts("{\"loops\":\"count-break-nested-walks-event-lists-work-memory-refusals\"}");
}

/* Views that compute (docs/design/018): a body's locals begin at 0 and
 * the event's lists it fills begin empty at each evaluation, on the app and
 * on readers of one snapshot at once (each its own lists); its loops count
 * as a view's work, its lists as an event's growth. */
typedef struct { PureSnapshot *snapshot; double total, distinct; unsigned rounds; } BodyReads;

static void *read_bodies(void *context) {
    BodyReads *r = context;
    PureApp reader = {0};
    for (unsigned k = 0; k < r->rounds; ++k) {
        pure_app_read(&reader, r->snapshot);
        double total, distinct;
        CHECK(pure_app_view(&reader, 1, &distinct) && distinct == r->distinct);
        CHECK(pure_app_view(&reader, 0, &total) && total == r->total);
    }
    CHECK(reader.own[3] && !pure_list_count(reader.own[3]));
    pure_app_stop(&reader);
    return NULL;
}

static void view_bodies(void) {
    enum { N, XS = 2, SEEN, LOOP = PURE_OP_LOOP, LL = PURE_OP_LOCAL_LOAD, LS = PURE_OP_LOCAL_STORE, HAS_ = PURE_OP_LIST_HAS,
           EACH_ = PURE_OP_EACH, MOD_ = PURE_OP_MOD };
    static const S nums[] = {{"n", 0}, {"m", 0}};
    static const T states[] = {{"xs", 3, 0}, {"let.seen", 3 | (uint32_t)(PURE_LIST_ROWS | 1) << 8, 0}};
    static const RF fields[] = {{"value", 0, 0}};
    static const R records[] = {{"row", fields, 1}};
    static const I inputs[] = {KEY("add", "KeyA")};
    static const O code[] = {
        /* add: xs.append(row { n mod 7 }); n = n + 1 (8) */
        {L, N, 0}, {C, 0, 7}, {MOD_, 0, 0}, {LA, XS, 0}, {L, N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, N, 0},
        /* total at 8: s = 0; for i in 0 .. xs.count { s = s + (xs.first + i).value }; s (13) */
        {C, 0, 0}, {LS, 1, 0}, {C, 0, 0}, {LC, XS, 0}, {LOOP, 0 | 7u << 16, 0},
        {LL, 1, 0}, {XF, XS, 0}, {LL, 0, 0}, {XM, XS, 0}, {IG, XS, 0}, {ADD, 0, 0}, {LS, 1, 0}, {LL, 1, 0},
        /* distinct at 21: for x in xs { if !seen.has(x.value) { seen.add(row { x.value }) } }; seen.count (10) */
        {EACH_, WALKING(XS, 8), 0}, {ROW, XS, 0}, {IG, XS, 0}, {HAS_, SEEN, 0}, {NOT, 0, 0}, {JZ, 30, 0}, {ROW, XS, 0},
        {IG, XS, 0}, {LA, SEEN, 0}, {LC, SEEN, 0},
        /* spin at 31: for i in 0 .. 1e15 { }; 1 (4) */
        {C, 0, 0}, {C, 0, 1e15}, {LOOP, 0, 0}, {C, 0, 1},
        /* fill at 35: for i in 0 .. 1e6 { seen.add(row { i }) }; seen.count (6) */
        {C, 0, 0}, {C, 0, 1e6}, {LOOP, 0 | 2u << 16, 0}, {LL, 0, 0}, {LA, SEEN, 0}, {LC, SEEN, 0},
    };
    static const H handlers[] = {{1, 0, 8}};
    static const V views[] = {{"total", 8, 13}, {"distinct", 21, 10}, {"spin", 31, 4}, {"fill", 35, 6}};
    Spec spec = {nums, 2, inputs, 1, views, 4, handlers, 1, code, LEN(code), NULL, 0, states, 2, NULL, 0, NULL, 0,
                 records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    CHECK(module_a.view_body[0] && module_a.view_body[1] && module_a.state_words == 1 && !module_a.view_lists[0] &&
          module_a.view_lists[1] == UINT64_C(1) << SEEN);
    char *path = new_store();
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, pure_tree_data(path)) == PURE_OK);
    double total = 0, value;
    for (int k = 0; k < 20; ++k) {
        CHECK(press(&app, 0) == PURE_OK);
        total += k % 7;
    }
    for (int round = 0; round < 2; ++round) /* each evaluation begins anew */
        CHECK(number_view(&app, 0) == total && number_view(&app, 1) == 7 && !pure_list_count(app.lists[SEEN]));
    CHECK(!pure_app_view(&app, 2, &value) && pure_app_view_fault(&app) == PURE_FAULT_WORK);
    CHECK(number_view(&app, 3) == 1e6 && !pure_list_count(app.lists[SEEN]));
    pure_app_memory(&app, 4096);
    CHECK(!pure_app_view(&app, 3, &value) && pure_app_view_fault(&app) == PURE_FAULT_MEMORY && !pure_list_count(app.lists[SEEN]));
    pure_app_memory(&app, 0);
    CHECK(press(&app, 0) == PURE_OK); /* the app goes on */
    total += 20 % 7;
    /* Readers of one snapshot compute at once, each in its own lists. */
    BodyReads reads = {pure_app_snapshot(&app), total, 7, 2000};
    CHECK(reads.snapshot);
    pthread_t threads[3];
    for (int t = 0; t < 3; ++t) CHECK(!pthread_create(&threads[t], NULL, read_bodies, &reads));
    for (int t = 0; t < 3; ++t) pthread_join(threads[t], NULL);
    pure_snapshot_release(reads.snapshot);
    pure_app_stop(&app);
    remove_store(path);

    /* A body changes no state. */
    static const O stores[] = {{C, 0, 0}, {C, 0, 2}, {LOOP, 0 | 2u << 16, 0}, {C, 0, 1}, {ST, N, 0}, {C, 0, 1}};
    static const O appends[] = {{C, 0, 1}, {LA, XS, 0}, {C, 0, 1}};
    static const O breaks[] = {{PURE_OP_BREAK, 0, 0}, {C, 0, 1}};
    const struct { const O *code; size_t count; const char *why; } refused[] = {
        {stores, LEN(stores), "view with an effect"},
        {appends, LEN(appends), "view changes a state"},
        {breaks, LEN(breaks), "break outside a loop"},
    };
    for (size_t i = 0; i < LEN(refused); ++i) {
        V one[] = {{"v", 0, (uint32_t)refused[i].count}};
        Spec bad = spec;
        bad.o = refused[i].code;
        bad.no = refused[i].count;
        bad.h = NULL;
        bad.nh = 0;
        bad.v = one;
        bad.nv = 1;
        if (load(bad, &module_b) == PURE_OK || !strstr(error, refused[i].why)) {
            fprintf(stderr, "body case %zu: expected '%s', got '%s'\n", i, refused[i].why, error);
            abort();
        }
    }
    pure_module_release(&module_a);
    puts("{\"view_bodies\":\"locals-loops-own-lists-readers-work-memory-refusals\"}");
}

/* Typed buffers (module-list-shape.h): a pinned list holds what a list not pinned holds after the same changes at
 * their ends, whatever the values (those a list not pinned keeps in 1 or 4 bytes, and those it widens for), while it
 * stays FLAT with 8 bytes a cell, its column the items' bits. It stays so past the size at which another list
 * becomes a tree; its copy is one; a message's rows are not lent to it; a call's keeps no more than slim leaves it.
 * The load pins the lists it judged buffers, and a list an insert names is none (aup writes no insert into such a
 * list: a module by hand); a list of a buffer's let go not held as one is counted. */
static void typed_buffers(void) {
    static const uint8_t number[] = {PURE_CELL_NUMBER}, integer[] = {PURE_CELL_INTEGER}, flag[] = {PURE_CELL_BOOL},
                         text[] = {PURE_CELL_TEXT}, two[] = {PURE_CELL_NUMBER, PURE_CELL_NUMBER};
    static const double values[] = {0, 1, 7, 255, 256, 65535, 4294967295.0, 4294967296.0, 0.5, -1, -0.0, 1e300, 9007199254740993.0};
    PureList *t = pure_list_new(1, text), *w = pure_list_new(2, two), *k = pure_list_new(1, number), *held = pure_list_new(1, number);
    CHECK(t && w && k && held && !pure_list_pin(t) && !pure_list_pin(w)); /* a text; two fields */
    CHECK(pure_list_keyed(k, 0) == PURE_OK && !pure_list_pin(k)); /* a key */
    CHECK(pure_list_insert(held, 0, &(PureCell){.num = 1}, NULL) == PURE_OK && !pure_list_pin(held)); /* not empty */
    CHECK(!pure_buffer_cells(t) && !pure_buffer_cells(held));
    pure_list_clear(held); /* (in arrays, holding an item in a byte: not pinned, and its item as it was) */
    CHECK(pure_list_arrays(held) && pure_list_insert(held, 0, &(PureCell){.num = 3}, NULL) == PURE_OK && !pure_list_pin(held) &&
          held->width[0] == 1 && pure_list_get(held, 0, 0).num == 3);
    pure_list_free(t), pure_list_free(w), pure_list_free(k), pure_list_free(held);
    uint32_t seed = 20261124;
    size_t steps = 0, direct = 0;
    for (unsigned kind = 0; kind < 3; ++kind) {
        const uint8_t *cell = kind == 0 ? number : kind == 1 ? integer : flag;
        PureList *a = pure_list_new(1, cell), *b = pure_list_new(1, cell);
        CHECK(a && b && pure_list_pin(a) && pure_list_pin(a) && pure_list_arrays(b) && pure_list_form(a) == 1 && !pure_buffer_cells(a));
        for (unsigned step = 0; step < 30000; ++step, ++steps) {
            uint32_t r = next_random(&seed), what = r % 16;
            PureCell v = {0};
            if (kind == 1) v.i64 = (int64_t)((uint64_t)next_random(&seed) << 32 | next_random(&seed)) >> (r >> 8) % 64;
            else v.num = kind == 2 ? (double)(r >> 8 & 1) : values[(r >> 8) % LEN(values)];
            size_t count = pure_list_count(a), at = count ? next_random(&seed) % count : 0;
            int64_t *own = pure_buffer_cells(a); /* three times in four by the buffer's own functions, where it has a column */
            if (what < 9) { /* an item at its end */
                if (own && r >> 30 && pure_buffer_append(a, own, v.i64)) ++direct;
                else CHECK(pure_list_insert(a, count, &v, NULL) == PURE_OK);
                CHECK(pure_list_insert(b, count, &v, NULL) == PURE_OK);
            } else if (what < 12 && count) {
                if (own && r >> 30) pure_buffer_set(a, own, at, v.i64), ++direct;
                else CHECK(pure_list_set(a, at, 0, v, NULL) == PURE_OK);
                CHECK(pure_list_set(b, at, 0, v, NULL) == PURE_OK);
            } else if (what < 15 && count) {
                if (own && r >> 30) pure_buffer_drop(a), ++direct;
                else CHECK(pure_list_remove(a, count - 1, NULL) == PURE_OK);
                CHECK(pure_list_remove(b, count - 1, NULL) == PURE_OK);
            } else if (what == 15 && !(r >> 8 & 15)) {
                pure_list_clear(a), pure_list_clear(b);
            }
            count = pure_list_count(a);
            const int64_t *cells = pure_buffer_cells(a);
            CHECK(count == pure_list_count(b) && pure_list_size(a) == pure_list_size(b) && a->version == b->version);
            CHECK(pure_list_form(a) == 1 && a->width[0] == 8 && (cells || !a->room) && count <= a->room);
            for (size_t i = count > 3 ? count - 3 : 0; i < count; ++i) { /* its end, and now and then all of it */
                PureCell in_a = pure_list_get(a, i, 0), in_b = pure_list_get(b, i, 0);
                CHECK(!memcmp(&in_a.i64, &in_b.i64, 8) && !memcmp(&cells[i], &in_b.i64, 8));
            }
            for (size_t i = 0; !(step % 997) && i < count; ++i) CHECK(!memcmp(&cells[i], &(PureCell){.i64 = pure_list_get(b, i, 0).i64}.i64, 8));
        }
        /* Its copy is a buffer with its cells; a message's rows are lent to the list not pinned alone. */
        pure_list_clear(a), pure_list_clear(b);
        for (unsigned i = 0; i < 40; ++i) {
            PureCell v = {.i64 = kind == 1 ? (int64_t)i * 1000003 : 0};
            if (kind != 1) v.num = kind == 2 ? i % 2 : values[i % LEN(values)];
            CHECK(pure_list_insert(a, i, &v, NULL) == PURE_OK);
        }
        PureList *copy = pure_list_copied(a);
        CHECK(copy && pure_list_count(copy) == 40 && pure_buffer_cells(copy) && pure_buffer_cells(copy) != pure_buffer_cells(a) &&
              !memcmp(pure_buffer_cells(copy), pure_buffer_cells(a), 40 * 8));
        pure_list_free(copy);
        pure_list_clear(a);
        static _Alignas(8) unsigned char rows[16];
        CHECK(!pure_list_borrow(a, rows, 16) && pure_list_borrow(b, rows, 16) && pure_list_count(b) == 2);
        pure_list_clear(b);
        /* slim: an empty one's column let go when it is more than the bytes given. */
        for (unsigned i = 0; i < 200; ++i) CHECK(pure_list_insert(a, i, &(PureCell){0}, NULL) == PURE_OK);
        pure_list_clear(a);
        CHECK(a->room >= 200);
        pure_list_slim(a, 8 * a->room);
        CHECK(a->room >= 200);
        pure_list_slim(a, 1024);
        CHECK(!a->room && !pure_buffer_cells(a) && a->width[0] == 8 && pure_list_form(a) == 1);
        CHECK(pure_list_insert(a, 0, &(PureCell){.i64 = 1}, NULL) == PURE_OK && pure_buffer_cells(a)[0] == 1);
        pure_list_free(a), pure_list_free(b);
    }
    /* Past the size at which a list not pinned becomes a tree (64 MiB of cells), it is FLAT still. */
    PureList *large = pure_list_new(1, integer);
    CHECK(large && pure_list_pin(large));
    size_t many = ((size_t)1 << 23) + 5;
    for (size_t i = 0; i < many; ++i) CHECK(pure_list_insert(large, i, &(PureCell){.i64 = (int64_t)i}, NULL) == PURE_OK);
    CHECK(pure_list_count(large) == many && pure_list_form(large) == 1 && pure_buffer_cells(large)[many - 1] == (int64_t)many - 1 &&
          pure_list_size(large) == 8 * many && pure_list_get(large, many / 2, 0).i64 == (int64_t)(many / 2));
    pure_list_free(large);

    /* The load: xs grows and shrinks at its end (a buffer); ys takes an insert (none); zs is removed from at its first
     * item (none). run: xs = [5, 300, 0.5] less its last, xs[0] = 7; ys = [9]; zs = [1, 2] less its first;
     * n = xs[1] + xs.count + xs[0] + zs[0] + sum(x for x in xs). */
    enum { N, XS, YS, ZS, AT = PURE_OP_INDEX_AT };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"let.ys", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.zs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"One", fields, 1}};
    static const I inputs[] = {KEY("run", "KeyR"), KEY("peek", "KeyP")};
    static const O code[] = {
        {C, 0, 5}, {LA, XS, 0}, {C, 0, 300}, {LA, XS, 0}, {C, 0, 0.5}, {LA, XS, 0},
        {LC, XS, 0}, {C, 0, 1}, {PURE_OP_SUB, 0, 0}, {AT, XS, 0}, {LR, XS, 0},
        {C, 0, 0}, {AT, XS, 0}, {C, 0, 7}, {IS, ITEM(XS, 0), 0},
        {C, 0, 1}, {AT, XS, 0}, {IG, ITEM(XS, 0), 0}, {LC, XS, 0}, {ADD, 0, 0},
        {XF, XS, 0}, {IG, ITEM(XS, 0), 0}, {ADD, 0, 0},
        {XF, YS, 0}, {C, 0, 9}, {LI, YS, 0}, {C, 0, 1}, {LA, ZS, 0}, {C, 0, 2}, {LA, ZS, 0}, {XF, ZS, 0}, {LR, ZS, 0},
        {XF, ZS, 0}, {IG, ITEM(ZS, 0), 0}, {ADD, 0, 0},
        {PURE_OP_FOLD, FOLDING(PURE_FOLD_SUM, XS, 3), 0}, {PURE_OP_ROW, XS, 0}, {IG, ITEM(XS, 0), 0}, {C, 1, 1}, {ADD, 0, 0}, {ST, N, 0},
        {LC, XS, 0}, {ST, N, 0}, /* peek: n = xs.count */
        {XF, XS, 0}, {IG, ITEM(XS, 0), 0}, /* the view first: xs's first item (no body: it changes nothing) */
    };
    static const H handlers[] = {{1, 0, LEN(code) - 4}, {3, LEN(code) - 4, 2}};
    static const V viewed[] = {{"first", LEN(code) - 2, 2}};
    Spec spec = {nums, 1, inputs, 2, viewed, 1, handlers, 2, code, LEN(code), NULL, 0, states, 3, NULL, 0, NULL, 0, records, 1, NULL, 0};
    CHECK(load(spec, &module_a) == PURE_OK);
    CHECK(module_a.list_buffer[XS] == 1 && !module_a.list_buffer[YS] && !module_a.list_buffer[ZS]);
    unsigned gets = 0, sets = 0, appends = 0, drops = 0, folded = 0;
    for (uint32_t pc = 0; pc < module_a.code_count; ++pc) { /* xs's instructions are a buffer's, the others' not */
        const PureOp *op = &module_a.code[pc];
        bool of_list = op->op == LA || op->op == LI || op->op == LR || op->op == LC || op->op == IG || op->op == IS || op->op == AT ||
                       op->op == XF;
        if (of_list) CHECK(!(op->plan & PLAN_BUFFER) == ((op->arg & 0xFFFF) != XS));
        /* and its get, set, append and remove have the buffer's steps (no loop here: the executor alone runs it) */
        if (op->op >= PURE_OP_BUFFER_GET && op->op <= PURE_OP_BUFFER_DROP) CHECK((op->arg & 0xFFFF) == XS && op->plan & PLAN_BUFFER);
        gets += op->op == PURE_OP_BUFFER_GET, sets += op->op == PURE_OP_BUFFER_SET, appends += op->op == PURE_OP_BUFFER_APPEND,
        drops += op->op == PURE_OP_BUFFER_DROP;
        /* (a count, a position and a first item are read as any list's; and the get in the fold's block, and the one
         * in the view that is no body, are the instructions as they were: those are run in lanes, or may be, which
         * read the instructions themselves) */
        if (of_list && (op->arg & 0xFFFF) == XS)
            CHECK(op->op == LC || op->op == AT || op->op == XF || (op->op == IG && (op[-1].op == PURE_OP_ROW || pc == LEN(code) - 1)));
        folded += op->op == IG && (op->arg & 0xFFFF) == XS;
    }
    CHECK(gets == 2 && sets == 1 && appends == 3 && drops == 1 && folded == 2 && !module_a.view_body[0]);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(app.lists[XS]->pinned && !app.lists[YS]->pinned && !app.lists[ZS]->pinned);
    /* (a buffer that held nothing, with no column yet, is let go as one: nothing counted) */
    CHECK(press(&app, 1) == PURE_OK && app.values[N].num == 0 && !pure_buffer_cells(app.lists[XS]) && !app.buffers_missed);
    for (int k = 0; k < 3; ++k) CHECK(press(&app, 0) == PURE_OK && app.values[N].num == 300 + 2 + 7 + 2 + 307 && !app.buffers_missed);
    CHECK(app.lists[XS]->pinned && pure_list_form(app.lists[XS]) == 1 && app.lists[XS]->width[0] == 8 && app.lists[XS]->room);
    /* A buffer's list not held as one (its pin taken off here) answers the same, and is counted as the event lets it
     * go holding its two items; a pinned list that is no buffer (zs, by hand) answers as any list, its first item removed. */
    app.lists[XS]->pinned = false;
    CHECK(pure_list_pin(app.lists[ZS]));
    for (uint64_t k = 1; k <= 2; ++k) CHECK(press(&app, 0) == PURE_OK && app.values[N].num == 300 + 2 + 7 + 2 + 307 && app.buffers_missed == k);
    /* And were the judgment wrong (zs's instructions given the buffer's steps here, by hand), the remove takes the item
     * it was asked for, its first, by the list's function: the same answer. */
    for (uint32_t pc = 0; pc < module_a.code_count; ++pc) {
        PureOp *op = &module_a.code[pc];
        if ((op->arg & 0xFFFF) != ZS) continue;
        op->op = (uint8_t)(op->op == LA ? PURE_OP_BUFFER_APPEND : op->op == LR ? PURE_OP_BUFFER_DROP : op->op == IG ? PURE_OP_BUFFER_GET : op->op);
    }
    if (emitting()) { /* (the emitted code is of the instructions as they were when it was made: made again of these) */
        bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine: then none again) */
        pure_jit_free(module_a.jit);
        module_a.jit = code_again(&module_a);
        CHECK(made == (module_a.jit != NULL));
    }
    CHECK(press(&app, 0) == PURE_OK && app.values[N].num == 300 + 2 + 7 + 2 + 307 && app.buffers_missed == 3);
    app.buffers_missed = 0;
    pure_app_stop(&app);
    pure_module_release(&module_a);
    /* A call's list: big() appends 300 items to its own and returns their count. The call's list is pinned as it is
     * made, and let go it keeps no column past what a frame counts for a list. */
    enum { OWN = 1 };
    static const T owned[] = {{"let.own", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const O calling[] = {
        {C, 0, 0}, {C, 0, 300}, {PURE_OP_LOOP, 0 | 2u << 16, 0}, {PURE_OP_LOCAL_LOAD, 0, 0}, {LA, OWN, 0}, {LC, OWN, 0}, {RET, 0, 0},
        {CALL, 0, 0}, {ST, N, 0},
    };
    static const H calls[] = {{1, 7, 2}};
    static const FN big = {0, 7, 0, 1, {0}, {0}};
    Spec called = {nums, 1, inputs, 1, NULL, 0, calls, 1, calling, LEN(calling), NULL, 0, owned, 1, NULL, 0, NULL, 0, records, 1, NULL, 0};
    CHECK(load_functions(called, &big, 1, &module_a) == PURE_OK && module_a.list_buffer[OWN] == 1);
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    for (int k = 0; k < 3; ++k) {
        CHECK(press(&app, 0) == PURE_OK && app.values[N].num == 300 && !app.buffers_missed);
        CHECK(app.spare[OWN].count == 1 && app.spare[OWN].lists[0]->pinned && !pure_list_count(app.spare[OWN].lists[0]) &&
              app.spare[OWN].lists[0]->room * 8 <= PURE_CALL_LIST);
    }
    app.spare[OWN].lists[0]->pinned = false; /* the call's list not held as a buffer: counted as the call lets it go */
    CHECK(press(&app, 0) == PURE_OK && app.values[N].num == 300 && app.buffers_missed == 1);
    app.buffers_missed = 0;
    pure_app_stop(&app);
    pure_module_release(&module_a);
    /* Where the buffer's steps are not given: a block the tier made code of (its code is of the instructions as they
     * were), and an append or a remove of a list an index state is in (they move the index's place). */
    enum { TS = 1, IX = 2 };
    static const T tiered[] = {{"let.ts", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const O looping[] = { /* ts.append(1); for i in 0 .. 10 { n = n + 1 }; n = n + ts.count */
        {C, 0, 1}, {LA, TS, 0}, {C, 0, 0}, {C, 0, 10}, {PURE_OP_LOOP, 0 | 4u << 16, 0}, {L, N, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, N, 0},
        {L, N, 0}, {LC, TS, 0}, {ADD, 0, 0}, {ST, N, 0},
    };
    static const H loops_[] = {{1, 0, LEN(looping)}};
    Spec with_loop = {nums, 1, inputs, 1, NULL, 0, loops_, 1, looping, LEN(looping), NULL, 0, tiered, 1, NULL, 0, NULL, 0, records, 1, NULL, 0};
    CHECK(load(with_loop, &module_a) == PURE_OK && module_a.list_buffer[TS] == 1);
    bool made = !emitting() && pure_jit_code(module_a.jit, module_a.handler[0].code) != NULL; /* (the tier's: the emitter's code takes steps) */
    CHECK(made == (module_a.code[1].op == LA) && (made || module_a.code[1].op == PURE_OP_BUFFER_APPEND));
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK && app.values[N].num == 11 &&
          !app.buffers_missed);
    pure_app_stop(&app);
    pure_module_release(&module_a);
    static const T indexed[] = {{"let.ts", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"at", PURE_STATE_INDEX, TS}};
    static const O pointing_[] = { /* ts.append(1); ts.append(2); ts.remove(ts.last); n = ts[0] + ts.count */
        {C, 0, 1}, {LA, TS, 0}, {C, 0, 2}, {LA, TS, 0}, {XE, TS, 0}, {LR, TS, 0},
        {XF, TS, 0}, {IG, ITEM(TS, 0), 0}, {LC, TS, 0}, {ADD, 0, 0}, {ST, N, 0},
    };
    static const H points_[] = {{1, 0, LEN(pointing_)}};
    Spec with_index = {nums, 1, inputs, 1, NULL, 0, points_, 1, pointing_, LEN(pointing_), NULL, 0, indexed, 2, NULL, 0, NULL, 0, records, 1, NULL, 0};
    if (load(with_index, &module_a) == PURE_OK) { /* (an index state in an event's list, where the load takes one) */
        CHECK(module_a.list_buffer[TS] == 1 && module_a.state_indexed[TS]);
        CHECK(module_a.code[1].op == LA && module_a.code[3].op == LA && module_a.code[5].op == LR && module_a.code[7].op == PURE_OP_BUFFER_GET);
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK && app.values[N].num == 2 &&
              !app.buffers_missed);
        pure_app_stop(&app);
        pure_module_release(&module_a);
        ++steps; /* (counted, so the line below says it ran) */
    }
    printf("{\"typed_buffers\":%zu,\"by_the_buffers_own\":%zu,\"large\":%zu}\n", steps, direct, many);
}

/* A typed buffer's instructions fail where any list's do, for the reason they do, having counted the work they do: a
 * memory budget at an append, a work budget at a loop of appends and at one of sets and gets, an index gone past the
 * end at a get and at a set, a position past the end at its making, a remove of nothing, a walk that removes. The
 * numbers are those of the executor before a buffer's list was pinned (pure 7f6c84c), which this was run on: what
 * comes to read a buffer's cells where they lie is held to them. */
static void buffer_budgets(void) {
    enum { N, XS, FILL = 0, SETS, PAST, STALE_GET, STALE_SET, EMPTY, WALKED, LOOP = PURE_OP_LOOP, LL = PURE_OP_LOCAL_LOAD,
           AT = PURE_OP_INDEX_AT };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"One", fields, 1}};
    static const I inputs[] = {KEY("fill", "KeyF"), KEY("sets", "KeyS"), KEY("past", "KeyP"), KEY("get", "KeyG"), KEY("set", "KeyT"),
                               KEY("empty", "KeyE"), KEY("walked", "KeyW")};
    static const O code[] = {
        /* fill at 0: for i in 0 .. 1e6 { xs.append(i) }; n = xs.count (7) */
        {C, 0, 0}, {C, 0, 1e6}, {LOOP, 0 | 2u << 16, 0}, {LL, 0, 0}, {LA, XS, 0}, {LC, XS, 0}, {ST, N, 0},
        /* sets at 7: xs.append(0); for i in 0 .. 1e15 { xs[0] = xs[0] + 1 } (13) */
        {C, 0, 0}, {LA, XS, 0}, {C, 0, 0}, {C, 0, 1e15}, {LOOP, 0 | 8u << 16, 0},
        {C, 0, 0}, {AT, XS, 0}, {C, 0, 0}, {AT, XS, 0}, {IG, ITEM(XS, 0), 0}, {C, 0, 1}, {ADD, 0, 0}, {IS, ITEM(XS, 0), 0},
        /* past at 20: xs.append(1); xs.append(2); n = xs[2] (8) */
        {C, 0, 1}, {LA, XS, 0}, {C, 0, 2}, {LA, XS, 0}, {C, 0, 2}, {AT, XS, 0}, {IG, ITEM(XS, 0), 0}, {ST, N, 0},
        /* get at 28: xs.append(1); the last item's index, kept while the item is removed, read (10) */
        {C, 0, 1}, {LA, XS, 0}, {XE, XS, 0}, {LC, XS, 0}, {C, 0, 1}, {PURE_OP_SUB, 0, 0}, {AT, XS, 0}, {LR, XS, 0},
        {IG, ITEM(XS, 0), 0}, {ST, N, 0},
        /* set at 38: the same, set (10) */
        {C, 0, 1}, {LA, XS, 0}, {XE, XS, 0}, {LC, XS, 0}, {C, 0, 1}, {PURE_OP_SUB, 0, 0}, {AT, XS, 0}, {LR, XS, 0},
        {C, 0, 9}, {IS, ITEM(XS, 0), 0},
        /* empty at 48: xs.remove(xs.last), xs holding nothing (2) */
        {XE, XS, 0}, {LR, XS, 0},
        /* walked at 50: xs = [1, 2, 3, 4]; for x in xs { xs.remove(xs.last) }; n = xs.count (13): the walk ends where the list does */
        {C, 0, 1}, {LA, XS, 0}, {C, 0, 2}, {LA, XS, 0}, {C, 0, 3}, {LA, XS, 0}, {C, 0, 4}, {LA, XS, 0},
        {PURE_OP_EACH, WALKING(XS, 2), 0}, {XE, XS, 0}, {LR, XS, 0}, {LC, XS, 0}, {ST, N, 0},
    };
    static const H handlers[] = {{1, 0, 7}, {3, 7, 13}, {5, 20, 8}, {7, 28, 10}, {9, 38, 10}, {11, 48, 2}, {13, 50, 13}};
    Spec spec = {nums, 1, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0, states, 1,
                 NULL, 0, NULL, 0, records, 1, NULL, 0};
    /* An event's budgets, and what it ends as: its result, its fault, the instruction at fault, the work counted, n. */
    static const struct { uint32_t input; size_t memory; uint64_t budget; PureResult result; PureFault fault; uint32_t pc; uint64_t work; double n; } runs[] = {
        {FILL, 8 * 1000, 0, PURE_BUDGET, PURE_FAULT_MEMORY, 4, 3010, 0},     /* the 1,001st item */
        {FILL, 8 * 1000 + 7, 0, PURE_BUDGET, PURE_FAULT_MEMORY, 4, 3010, 0}, /* (an item is 8 bytes or none) */
        {FILL, 8, 0, PURE_BUDGET, PURE_FAULT_MEMORY, 4, 13, 0},
        {FILL, 0, 3000, PURE_LIMIT, PURE_FAULT_WORK, 2, 2998, 0},            /* a round is 3: the loop and its block */
        {FILL, 0, 3001, PURE_LIMIT, PURE_FAULT_WORK, 2, 3001, 0},
        {FILL, 0, 3002, PURE_LIMIT, PURE_FAULT_WORK, 2, 3001, 0},
        {SETS, 0, 5000, PURE_LIMIT, PURE_FAULT_WORK, 11, 4999, 0},           /* a round is 9 */
        {SETS, 0, 5001, PURE_LIMIT, PURE_FAULT_WORK, 11, 4999, 0},
        {SETS, 8, 100, PURE_LIMIT, PURE_FAULT_WORK, 11, 94, 0},              /* (a set adds nothing to what the event holds) */
        {PAST, 0, 0, PURE_NOT_FOUND, PURE_FAULT_NOT_FOUND, 25, 8, 0},        /* where the position is made an index */
        {STALE_GET, 0, 0, PURE_NOT_FOUND, PURE_FAULT_NOT_FOUND, 36, 10, 0},  /* at the get */
        {STALE_SET, 0, 0, PURE_NOT_FOUND, PURE_FAULT_NOT_FOUND, 47, 10, 0},  /* at the set */
        {FILL, 1 << 20, 0, PURE_BUDGET, PURE_FAULT_MEMORY, 4, 393226, 0},    /* the 131,073rd item: its column grown 14 times */
        {EMPTY, 0, 0, PURE_NOT_FOUND, PURE_FAULT_NOT_FOUND, 49, 2, 0},       /* at the remove: no item to take */
        {WALKED, 0, 0, PURE_OK, PURE_FAULT_NONE, UINT32_MAX, 21, 2},         /* two rounds: the walk's end comes to meet it */
        {WALKED, 0, 15, PURE_LIMIT, PURE_FAULT_WORK, 58, 13, 2},             /* (n as the run before left it) */
        {WALKED, 24, 0, PURE_BUDGET, PURE_FAULT_MEMORY, 57, 13, 2},          /* the fourth item */
    };
    /* Three times: as the module loads (where the tier makes code of a block, its instructions stay as they are);
     * loaded for the executor alone (every block but a batch's loop given the buffer's steps); and so with the list
     * not held as a buffer (its pin taken off by hand: the steps do it by the list's functions, and each event that
     * lets it go holding items counts it). */
    char *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    unsigned steps[3] = {0, 0, 0};
    for (int alone = 0; alone < 3; ++alone) {
        if (alone) setenv("PURE_JIT", "0", 1);
        CHECK(load(spec, &module_a) == PURE_OK && module_a.list_buffer[XS]);
        if (alone) CHECK(!module_a.jit);
        for (uint32_t pc = 0; pc < module_a.code_count; ++pc)
            steps[alone] += module_a.code[pc].op >= PURE_OP_BUFFER_GET && module_a.code[pc].op <= PURE_OP_BUFFER_DROP;
        CHECK(module_a.code[60].op == LR); /* the walk's remove: its list is the walk's, so the instruction as it was */
        /* fill's append: in a loop planned as batches it is the instruction as it was (the batch executor reads it) */
        CHECK(module_a.code[2].op == LOOP && !(module_a.code[2].plan & PLAN_BATCH) == (module_a.code[4].op == PURE_OP_BUFFER_APPEND) &&
              (module_a.code[4].op == PURE_OP_BUFFER_APPEND || module_a.code[4].op == LA));
        PureApp app;
        CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
        if (alone == 2) app.lists[XS]->pinned = false;
        for (size_t r = 0; r < LEN(runs); ++r) {
            pure_app_memory(&app, runs[r].memory);
            pure_app_work(&app, runs[r].budget);
            CHECK(press(&app, runs[r].input) == runs[r].result && app.fault == runs[r].fault && app.fault_pc == runs[r].pc &&
                  app.work == runs[r].work);
            CHECK(app.values[N].num == runs[r].n && pure_list_count(app.lists[XS]) == 0 && (alone == 2 || !app.buffers_missed));
        }
        CHECK(alone < 2 || app.buffers_missed >= 12); /* (the events that ended with items in it) */
        app.buffers_missed = 0;
        pure_app_stop(&app);
        pure_module_release(&module_a);
    }
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(jit);
    CHECK(steps[1] >= steps[0] && steps[1] >= 12 && steps[2] == steps[1]);
    printf("{\"buffer_budgets\":%zu,\"steps\":[%u,%u]}\n", LEN(runs), steps[0], steps[1]);
}

/* ---- An instruction is one block's alone ---------------------------------
 * What the load finds out of an instruction (the stack's height there, its plan, the step it is given) it finds for the
 * block the instruction is in: a module whose blocks share one is refused, views' too. Here a view's body reads a
 * typed buffer, and a table's filter is that body's last two instructions: the body's get was given the buffer's step,
 * which the lanes that run a filter do not know (they took it for an arithmetic of two numbers, of a stack that held
 * one). */
static void blocks_apart(void) {
    enum { N, ITEMS, BS };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"items", 3, 1}, {"let.bs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF flag[] = {{"v", 2, 0}}, number[] = {{"x", 0, 0}};
    static const R records[] = {{"One", flag, 1}, {"Item", number, 1}};
    static const I inputs[] = {KEY("add", "KeyA")};
    static const O code[] = {
        {C, 0, 1}, {LA, ITEMS, 0}, /* 0 add: items.add(Item { x: 1 }) */
        /* 2 the view any, a body: bs.add(One { v: true }), a local set, bs's first item */
        {C, 1, 1}, {LA, BS, 0}, {C, 0, 0}, {LOCAL_S, LOCAL(0, -1), 0}, {XF, BS, 0}, {IG, ITEM(BS, 0), 0},
        {XF, BS, 0}, {IG, ITEM(BS, 0), 0}, /* 8 a filter of its own: the same two instructions */
    };
    static const H handlers[] = {{1, 0, 2}};
    static const V any[] = {{"any", 2, 6 | BOOL_VIEW}}, two[] = {{"any", 2, 6 | BOOL_VIEW}, {"first", 6, 2 | BOOL_VIEW}};
    /* a table of items whose filter is the body's last two instructions; a view that is them (the executor would run
     * it, knowing the step: refused all the same); and two tables of one filter */
    static const W within[] = {{"open", 2 | (ITEMS + 1) << 8, 0, 6, 2}},
                   same[] = {{"open", 2 | (ITEMS + 1) << 8, 0, 8, 2}, {"shut", 2 | (ITEMS + 1) << 8, 0, 8, 2}},
                   apart[] = {{"open", 2 | (ITEMS + 1) << 8, 0, 8, 2}};
    const struct { const V *views; size_t nviews; const W *tables; size_t ntables; uint32_t at; } shared[] = {
        {any, 1, within, 1, 6}, {two, 2, apart, 1, 6}, {any, 1, same, 2, 8}};
    for (size_t i = 0; i < LEN(shared); ++i) {
        Spec spec = {nums, 1, inputs, 1, shared[i].views, shared[i].nviews, handlers, 1, code, LEN(code), NULL, 0, states, 2, NULL, 0,
                     NULL, 0, records, 2, shared[i].tables, shared[i].ntables};
        char where[16];
        snprintf(where, sizeof(where), "(%u)", (unsigned)shared[i].at);
        if (load(spec, &module_a) != PURE_INVALID || !strstr(error, "instruction in two blocks") || !strstr(error, where)) {
            fprintf(stderr, "shared case %zu: %s\n", i, error);
            abort();
        }
    }
    /* Apart, it loads and runs: the body's get has the buffer's step, the filter's is the instruction it was, and the
     * filter (bs holds nothing outside the view's evaluation: no item passes) answers as the executor does. */
    Spec spec = {nums, 1, inputs, 1, any, 1, handlers, 1, code, LEN(code), NULL, 0, states, 2, NULL, 0, NULL, 0, records, 2, apart, 1};
    CHECK(load(spec, &module_a) == PURE_OK && module_a.list_buffer[BS] && module_a.view_body[0] && module_a.view_plan[1]);
    CHECK(module_a.code[7].op == PURE_OP_BUFFER_GET && module_a.code[9].op == IG);
    PureApp app;
    double value = 0;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && press(&app, 0) == PURE_OK && pure_list_count(app.lists[ITEMS]) == 2);
    CHECK(pure_app_view(&app, 0, &value) && value == 1 && pure_app_rows(&app, 1) == 0 && !app.buffers_missed);
    pure_app_stop(&app);
    pure_module_release(&module_a);
}

/* ---- The scalar instructions' meanings (module-ops.h) -------------------
 * Each family at its edges: the value, or the fault. And number_op, the lanes' and the batches' own copy of the numbers'
 * meaning (module-run.h), gives the same answers bit for bit. */
static PureFault whole_op(uint8_t op, int64_t a, int64_t b, int64_t *out) {
    if (op == PURE_OP_I64_DIV || op == PURE_OP_I64_MOD) return pure_op_i64_divide(op, a, b, out);
    if (op == PURE_OP_I64_MIN || op == PURE_OP_I64_MAX) { *out = pure_op_i64_least(op, a, b); return PURE_FAULT_NONE; }
    return pure_op_i64(op, a, b, out);
}

static void scalar_ops(void) {
    enum { NONE = PURE_FAULT_NONE, OVER = PURE_FAULT_OVERFLOW, DIVIDE = PURE_FAULT_DIVIDE, LIMIT = PURE_FAULT_LIMIT,
           IADD = PURE_OP_I64_ADD, ISUB = PURE_OP_I64_SUB, IMUL = PURE_OP_I64_MUL, IDIV = PURE_OP_I64_DIV, IMOD = PURE_OP_I64_MOD,
           IMIN = PURE_OP_I64_MIN, IMAX = PURE_OP_I64_MAX };
    const int64_t least = INT64_MIN, most = INT64_MAX;
    const struct { uint8_t op; int64_t a, b; int fault; int64_t value; } wholes[] = {
        {IADD, most, 0, NONE, most}, {IADD, most, 1, OVER, 0}, {IADD, least, -1, OVER, 0}, {IADD, -5, 7, NONE, 2},
        {IADD, least, most, NONE, -1},
        {ISUB, least, 1, OVER, 0}, {ISUB, least, 0, NONE, least}, {ISUB, 0, least, OVER, 0}, {ISUB, -1, least, NONE, most},
        {ISUB, most, -1, OVER, 0},
        {IMUL, least, -1, OVER, 0}, {IMUL, least, 1, NONE, least}, {IMUL, INT64_C(3037000500), INT64_C(3037000500), OVER, 0},
        {IMUL, INT64_C(3037000499), INT64_C(3037000499), NONE, INT64_C(9223372030926249001)}, {IMUL, -3, 4, NONE, -12},
        /* floored: the quotient rounds down and the remainder takes the divisor's sign */
        {IDIV, 7, 2, NONE, 3}, {IDIV, -7, 2, NONE, -4}, {IDIV, 7, -2, NONE, -4}, {IDIV, -7, -2, NONE, 3}, {IDIV, 6, -3, NONE, -2},
        {IDIV, 1, 0, DIVIDE, 0}, {IDIV, least, -1, OVER, 0}, {IDIV, most, -1, NONE, -most}, {IDIV, least, 1, NONE, least},
        {IMOD, 7, 2, NONE, 1}, {IMOD, -7, 2, NONE, 1}, {IMOD, 7, -2, NONE, -1}, {IMOD, -7, -2, NONE, -1}, {IMOD, 6, 3, NONE, 0},
        {IMOD, -6, 3, NONE, 0}, {IMOD, 1, 0, DIVIDE, 0}, {IMOD, least, -1, NONE, 0}, {IMOD, least, most, NONE, most - 1},
        {IMIN, 3, -3, NONE, -3}, {IMAX, 3, -3, NONE, 3}, {IMIN, least, most, NONE, least}, {IMAX, least, most, NONE, most},
        {IMIN, 4, 4, NONE, 4}, {IMAX, 4, 4, NONE, 4},
    };
    for (size_t i = 0; i < LEN(wholes); ++i) {
        int64_t out = 0;
        if ((int)whole_op(wholes[i].op, wholes[i].a, wholes[i].b, &out) != wholes[i].fault || (!wholes[i].fault && out != wholes[i].value)) {
            fprintf(stderr, "i64 case %zu\n", i);
            abort();
        }
    }
    const struct { uint32_t how; int64_t a, b; int fault; int64_t value; } bits[] = {
        {PURE_BITS_AND, 12, 10, NONE, 8}, {PURE_BITS_OR, 12, 10, NONE, 14}, {PURE_BITS_XOR, 12, 10, NONE, 6},
        {PURE_BITS_AND, -1, least, NONE, least}, {PURE_BITS_XOR, -1, most, NONE, least}, {PURE_BITS_AND, 5, 64, NONE, 0},
        /* a shift is by 0 to 63; left fails where bits leave (the sign too), right rounds down */
        {PURE_BITS_LEFT, 1, 62, NONE, INT64_C(1) << 62}, {PURE_BITS_LEFT, 1, 63, OVER, 0}, {PURE_BITS_LEFT, -1, 63, NONE, least},
        {PURE_BITS_LEFT, -2, 63, OVER, 0}, {PURE_BITS_LEFT, 0, 63, NONE, 0}, {PURE_BITS_LEFT, 3, 0, NONE, 3},
        {PURE_BITS_LEFT, 1, 64, LIMIT, 0}, {PURE_BITS_LEFT, 1, -1, LIMIT, 0}, {PURE_BITS_LEFT, most, 1, OVER, 0},
        {PURE_BITS_RIGHT, -1, 1, NONE, -1}, {PURE_BITS_RIGHT, -8, 1, NONE, -4}, {PURE_BITS_RIGHT, -7, 1, NONE, -4},
        {PURE_BITS_RIGHT, 7, 1, NONE, 3}, {PURE_BITS_RIGHT, least, 63, NONE, -1}, {PURE_BITS_RIGHT, most, 63, NONE, 0},
        {PURE_BITS_RIGHT, 5, 64, LIMIT, 0}, {PURE_BITS_RIGHT, 5, -1, LIMIT, 0}, {PURE_BITS_RIGHT, 5, 0, NONE, 5},
    };
    for (size_t i = 0; i < LEN(bits); ++i) {
        int64_t out = 0;
        if ((int)pure_op_i64_bits(bits[i].how, bits[i].a, bits[i].b, &out) != bits[i].fault || (!bits[i].fault && out != bits[i].value)) {
            fprintf(stderr, "bits case %zu\n", i);
            abort();
        }
    }
    int64_t whole = 1;
    double number = 1;
    CHECK(pure_op_i64_neg(least, &whole) == PURE_FAULT_OVERFLOW && whole == 1 && pure_op_i64_neg(most, &whole) == PURE_FAULT_NONE &&
          whole == -most && pure_op_i64_neg(0, &whole) == PURE_FAULT_NONE && whole == 0);
    static const uint32_t relations[] = {PURE_LESS, PURE_LESS_EQUAL, PURE_GREATER, PURE_GREATER_EQUAL, PURE_EQUAL, PURE_NOT_EQUAL};
    static const bool held[3][6] = {{1, 1, 0, 0, 0, 1}, {0, 1, 0, 1, 1, 0}, {0, 0, 1, 1, 0, 1}}; /* 1 ? 2, 2 ? 2, 2 ? 1 */
    for (unsigned r = 0; r < 6; ++r)
        CHECK(pure_op_i64_compare(relations[r], 1, 2) == held[0][r] && pure_op_i64_compare(relations[r], 2, 2) == held[1][r] &&
              pure_op_i64_compare(relations[r], 2, 1) == held[2][r] && pure_op_i64_compare(relations[r], least, most) == held[0][r]);
    /* And the comparison written for a relation that is known (the emitter's stencils) answers as it, each relation
     * written out so that it is known here too. */
    static const int64_t ends[] = {INT64_MIN, INT64_MIN + 1, -2, -1, 0, 1, 2, INT64_MAX - 1, INT64_MAX};
    for (unsigned i = 0; i < LEN(ends); ++i)
        for (unsigned j = 0; j < LEN(ends); ++j) {
            int64_t x = ends[i], y = ends[j];
            CHECK(pure_op_i64_related(PURE_LESS, x, y) == pure_op_i64_compare(relations[0], x, y) &&
                  pure_op_i64_related(PURE_LESS_EQUAL, x, y) == pure_op_i64_compare(relations[1], x, y) &&
                  pure_op_i64_related(PURE_GREATER, x, y) == pure_op_i64_compare(relations[2], x, y) &&
                  pure_op_i64_related(PURE_GREATER_EQUAL, x, y) == pure_op_i64_compare(relations[3], x, y) &&
                  pure_op_i64_related(PURE_EQUAL, x, y) == pure_op_i64_compare(relations[4], x, y) &&
                  pure_op_i64_related(PURE_NOT_EQUAL, x, y) == pure_op_i64_compare(relations[5], x, y));
            for (unsigned r = 0; r < 6; ++r) CHECK(pure_op_i64_related(relations[r], x, y) == pure_op_i64_compare(relations[r], x, y));
        }
    /* A number an i64 where it is whole and in range (-2^63 is, 2^63 is not); an i64 a number within 2^53. */
    CHECK(pure_op_i64_from(0.0, &whole) == PURE_FAULT_NONE && whole == 0 && pure_op_i64_from(-0.0, &whole) == PURE_FAULT_NONE && whole == 0);
    CHECK(pure_op_i64_from(-9223372036854775808.0, &whole) == PURE_FAULT_NONE && whole == least);
    CHECK(pure_op_i64_from(9223372036854774784.0, &whole) == PURE_FAULT_NONE && whole == INT64_C(9223372036854774784));
    whole = 7;
    CHECK(pure_op_i64_from(9223372036854775808.0, &whole) == PURE_FAULT_LIMIT && pure_op_i64_from(-9223372036854777856.0, &whole) == PURE_FAULT_LIMIT &&
          pure_op_i64_from(1.5, &whole) == PURE_FAULT_LIMIT && pure_op_i64_from(-0.5, &whole) == PURE_FAULT_LIMIT &&
          pure_op_i64_from(1e300, &whole) == PURE_FAULT_LIMIT && whole == 7);
    CHECK(pure_op_num_from(INT64_C(9007199254740992), &number) == PURE_FAULT_NONE && number == 9007199254740992.0 &&
          pure_op_num_from(-INT64_C(9007199254740992), &number) == PURE_FAULT_NONE && number == -9007199254740992.0 &&
          pure_op_num_from(0, &number) == PURE_FAULT_NONE && number == 0 && !signbit(number));
    number = 7;
    CHECK(pure_op_num_from(INT64_C(9007199254740993), &number) == PURE_FAULT_LIMIT && pure_op_num_from(-INT64_C(9007199254740993), &number) == PURE_FAULT_LIMIT &&
          pure_op_num_from(most, &number) == PURE_FAULT_LIMIT && pure_op_num_from(least, &number) == PURE_FAULT_LIMIT && number == 7);
    /* (a list's cell made another kind is those two: pure_cell_as) */
    PureCell cell = {.num = 1.5};
    CHECK(!pure_cell_as(PURE_CELL_NUMBER, PURE_CELL_INTEGER, &cell) && cell.num == 1.5);
    cell.num = -3;
    CHECK(pure_cell_as(PURE_CELL_NUMBER, PURE_CELL_INTEGER, &cell) && cell.i64 == -3 && pure_cell_as(PURE_CELL_INTEGER, PURE_CELL_NUMBER, &cell) && cell.num == -3);
    cell.i64 = INT64_C(9007199254740993);
    CHECK(!pure_cell_as(PURE_CELL_INTEGER, PURE_CELL_NUMBER, &cell) && cell.i64 == INT64_C(9007199254740993));
    /* Positions. */
    CHECK(pure_op_whole(3) == PURE_FAULT_NONE && pure_op_whole(-0.0) == PURE_FAULT_NONE && pure_op_whole(0.5) == PURE_FAULT_LIMIT &&
          pure_op_whole(-1e300) == PURE_FAULT_NONE && pure_op_within(0, 1) == PURE_FAULT_NONE && pure_op_within(-0.0, 1) == PURE_FAULT_NONE &&
          pure_op_within(1, 1) == PURE_FAULT_NOT_FOUND && pure_op_within(-1, 1) == PURE_FAULT_NOT_FOUND &&
          pure_op_within(0, 0) == PURE_FAULT_NOT_FOUND && pure_op_within(16777215, 16777216) == PURE_FAULT_NONE);
    /* Numbers: one value's, CLAMP, and two. */
    CHECK(signbit(pure_op_neg(0.0)) && pure_op_neg(-2.5) == 2.5 && pure_op_not(0.0) == 1 && pure_op_not(-0.0) == 1 && pure_op_not(1) == 0 &&
          pure_op_floor(-0.5) == -1 && pure_op_floor(2.5) == 2 && signbit(pure_op_floor(-0.0)));
    number = 5;
    CHECK(pure_op_clamp(1, 3, &number) == PURE_FAULT_NONE && number == 3);
    number = -5;
    CHECK(pure_op_clamp(1, 3, &number) == PURE_FAULT_NONE && number == 1);
    number = 2;
    CHECK(pure_op_clamp(2, 2, &number) == PURE_FAULT_NONE && number == 2 && pure_op_clamp(3, 1, &number) == PURE_FAULT_CLAMP && number == 2);
    number = 0.0;
    CHECK(pure_op_clamp(-0.0, -0.0, &number) == PURE_FAULT_NONE && signbit(number)); /* -0 is below +0 */
    const struct { uint8_t op; double a, b; int fault; double value; } numbers[] = {
        {PURE_OP_ADD, 1e308, 1e308, PURE_FAULT_NON_FINITE, 0}, {PURE_OP_ADD, 0.1, 0.2, NONE, 0.1 + 0.2}, {PURE_OP_SUB, -1e308, 1e308, PURE_FAULT_NON_FINITE, 0},
        {PURE_OP_SUB, 5, 7, NONE, -2}, {PURE_OP_MUL, 1e200, 1e200, PURE_FAULT_NON_FINITE, 0}, {PURE_OP_MUL, -3, 0.5, NONE, -1.5},
        {PURE_OP_DIV, 1, 0, DIVIDE, 0}, {PURE_OP_DIV, 1, -0.0, DIVIDE, 0}, {PURE_OP_DIV, 0, 0, DIVIDE, 0}, {PURE_OP_DIV, 1, 4, NONE, 0.25},
        {PURE_OP_DIV, 1e308, 1e-308, PURE_FAULT_NON_FINITE, 0},
        {PURE_OP_LT, 1, 2, NONE, 1}, {PURE_OP_LT, 2, 2, NONE, 0}, {PURE_OP_LE, 2, 2, NONE, 1}, {PURE_OP_GT, 2, 1, NONE, 1}, {PURE_OP_GE, 1, 2, NONE, 0},
        {PURE_OP_EQ, 0.0, -0.0, NONE, 1}, {PURE_OP_NE, 0.0, -0.0, NONE, 0}, {PURE_OP_NE, 1, 2, NONE, 1},
        {PURE_OP_AND, 1, 1, NONE, 1}, {PURE_OP_AND, 1, 0, NONE, 0}, {PURE_OP_AND, 0, -0.0, NONE, 0}, {PURE_OP_OR, 0, 1, NONE, 1}, {PURE_OP_OR, 0, -0.0, NONE, 0},
        {PURE_OP_MIN, 1, 2, NONE, 1}, {PURE_OP_MAX, 1, 2, NONE, 2}, {PURE_OP_MIN, -1e308, 1e308, NONE, -1e308},
        /* the remainder takes the divisor's sign, as floor division leaves it; // is its quotient */
        {PURE_OP_MOD, 7, 3, NONE, 1}, {PURE_OP_MOD, -7, 3, NONE, 2}, {PURE_OP_MOD, 7, -3, NONE, -2}, {PURE_OP_MOD, -7, -3, NONE, -1},
        {PURE_OP_MOD, 5.5, 2, NONE, 1.5}, {PURE_OP_MOD, -5.5, 2, NONE, 0.5}, {PURE_OP_MOD, 1, 0, DIVIDE, 0}, {PURE_OP_MOD, 1, -0.0, DIVIDE, 0},
        {PURE_OP_FLOORDIV, 7, 2, NONE, 3}, {PURE_OP_FLOORDIV, -7, 2, NONE, -4}, {PURE_OP_FLOORDIV, 7, -2, NONE, -4}, {PURE_OP_FLOORDIV, -7, -2, NONE, 3},
        {PURE_OP_FLOORDIV, 5.5, 2, NONE, 2}, {PURE_OP_FLOORDIV, -5.5, 2, NONE, -3}, {PURE_OP_FLOORDIV, 1, 0, DIVIDE, 0},
        {PURE_OP_FLOORDIV, 1e308, 1e-308, PURE_FAULT_NON_FINITE, 0},
    };
    for (size_t i = 0; i < LEN(numbers); ++i) {
        double out = 0;
        if ((int)pure_op_number(numbers[i].op, numbers[i].a, numbers[i].b, &out) != numbers[i].fault || (!numbers[i].fault && out != numbers[i].value)) {
            fprintf(stderr, "number case %zu\n", i);
            abort();
        }
    }
    /* (zeros are signed: the lesser of the two zeros is -0, a remainder of nothing has the divisor's sign, a quotient
     * of nothing the sign of the division) */
    CHECK(pure_op_number(PURE_OP_MIN, 0.0, -0.0, &number) == PURE_FAULT_NONE && signbit(number) &&
          pure_op_number(PURE_OP_MAX, -0.0, 0.0, &number) == PURE_FAULT_NONE && !signbit(number) &&
          pure_op_number(PURE_OP_MOD, 6, -3, &number) == PURE_FAULT_NONE && number == 0 && signbit(number) &&
          pure_op_number(PURE_OP_MOD, -6, 3, &number) == PURE_FAULT_NONE && number == 0 && !signbit(number) &&
          pure_op_number(PURE_OP_FLOORDIV, 0, -5, &number) == PURE_FAULT_NONE && number == 0 && signbit(number) &&
          pure_op_number(PURE_OP_FLOORDIV, 1, 1e300, &number) == PURE_FAULT_NONE && number == 0 && !signbit(number));
    /* The lanes' and the batches' copy: the same answers (its instructions: every one of two numbers but FLOORDIV). */
    static const uint8_t ops[] = {PURE_OP_ADD, PURE_OP_SUB, PURE_OP_MUL, PURE_OP_DIV, PURE_OP_LT, PURE_OP_LE, PURE_OP_GT, PURE_OP_GE,
                                  PURE_OP_EQ, PURE_OP_NE, PURE_OP_AND, PURE_OP_OR, PURE_OP_MIN, PURE_OP_MAX, PURE_OP_MOD};
    static const double pool[] = {0, -0.0, 1, -1, 2, 0.5, 3, 7, -3.5, 100, 255, 256, 65536.5, 1e308, -1e308, 4.9406564584124654e-324,
                                  1e-308, 9007199254740992.0, 9007199254740994.0, -9007199254740992.0, 1e17, 0.1, -0.3};
    uint32_t seed = 20261130;
    for (unsigned round = 0; round < LEN(pool) * LEN(pool) + 100000; ++round) {
        double a, b;
        if (round < LEN(pool) * LEN(pool)) a = pool[round / LEN(pool)], b = pool[round % LEN(pool)];
        else { /* wholes small and large, halves, and what is in the pool */
            unsigned kind = next_random(&seed) % 4;
            a = kind == 0 ? (double)((int)(next_random(&seed) % 2001) - 1000) : kind == 1 ? (double)next_random(&seed) * 4097.0 :
                kind == 2 ? ((int)(next_random(&seed) % 2001) - 1000) / 8.0 : pool[next_random(&seed) % LEN(pool)];
            kind = next_random(&seed) % 4;
            b = kind == 0 ? (double)((int)(next_random(&seed) % 41) - 20) : kind == 1 ? (double)next_random(&seed) * 4097.0 :
                kind == 2 ? ((int)(next_random(&seed) % 2001) - 1000) / 8.0 : pool[next_random(&seed) % LEN(pool)];
        }
        for (size_t o = 0; o < LEN(ops); ++o) {
            double one = 0, other = 0;
            bool ran = pure_op_number(ops[o], a, b, &one) == PURE_FAULT_NONE, also = number_op(ops[o], a, b, &other);
            if (ran != also || (ran && memcmp(&one, &other, sizeof(one)))) {
                fprintf(stderr, "op %u of %a and %a: %a (%d), the lanes' %a (%d)\n", (unsigned)ops[o], a, b, one, ran, other, also);
                abort();
            }
        }
    }
}

/* ---- What the verifier notes of the stack (module-run.h) ----------------
 * A module written by hand, an instruction of each kind: at each, the stack's height, how many values the instruction
 * takes and the type of the one it leaves, as the load keeps them for what makes code of a block. */
static void stack_notes(void) {
    enum { N, XS, AT = PURE_OP_INDEX_AT, LOOP = PURE_OP_LOOP, EACH = PURE_OP_EACH };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"One", fields, 1}};
    static const I inputs[] = {KEY("run", "KeyR")};
    const struct { O op; uint8_t height, pops, pushed; } noted[] = {
        {{C, 0, 5}, 0, 0, STACK_NUM}, {{C, 0, 2}, 1, 0, STACK_NUM}, {{LT, 0, 0}, 2, 2, STACK_BOOL}, {{JZ, 6, 0}, 1, 1, 0},
        {{C, 0, 1}, 0, 0, STACK_NUM}, {{ST, N, 0}, 1, 1, 0},
        /* 6: a list's instructions (an append takes its record's fields; PICK leaves a copy, SLIDE the top) */
        {{C, 0, 7}, 0, 0, STACK_NUM}, {{LA, XS, 0}, 1, 1, 0}, {{XF, XS, 0}, 0, 0, STACK_INDEX}, {{IG, ITEM(XS, 0), 0}, 1, 1, STACK_NUM},
        {{PICK, 0, 0}, 1, 0, STACK_NUM}, {{LC, XS, 0}, 2, 0, STACK_NUM}, {{SLIDE, 1, 0}, 3, 2, STACK_NUM}, {{ADD, 0, 0}, 2, 2, STACK_NUM},
        {{ST, N, 0}, 1, 1, 0},
        {{C, 0, 0}, 0, 0, STACK_NUM}, {{AT, XS, 0}, 1, 1, STACK_INDEX}, {{C, 0, 9}, 1, 0, STACK_NUM}, {{IS, ITEM(XS, 0), 0}, 2, 2, 0},
        /* 19: i64s, and a call (it takes its parameter; its result is its signature's) */
        {IC(3), 0, 0, STACK_I64}, {{PURE_OP_CALL, 0, 0}, 1, 1, 0}, {IC(4), 1, 0, STACK_I64}, {{PURE_OP_I64_ADD, 0, 0}, 2, 2, STACK_I64},
        {{PURE_OP_NUM_FROM, 0, 0}, 1, 1, STACK_NUM}, {{ST, N, 0}, 1, 1, 0},
        /* 25: a loop takes its bounds and its block begins with nothing; so a walk's, and a fold's (its value left after) */
        {{C, 0, 0}, 0, 0, STACK_NUM}, {{C, 0, 3}, 1, 0, STACK_NUM}, {{LOOP, 1 | 4u << 16, 0}, 2, 2, 0},
        {{L, N, 0}, 0, 0, STACK_NUM}, {{PURE_OP_LOCAL_LOAD, 1, 0}, 1, 0, STACK_NUM}, {{ADD, 0, 0}, 2, 2, STACK_NUM}, {{ST, N, 0}, 1, 1, 0},
        {{EACH, WALKING(XS, 3), 0}, 0, 0, 0}, {{ROW, XS, 0}, 0, 0, STACK_INDEX}, {{IG, ITEM(XS, 0), 0}, 1, 1, STACK_NUM}, {{ST, N, 0}, 1, 1, 0},
        {{FOLD, FOLDING(PURE_FOLD_SUM, XS, 3), 0}, 0, 0, STACK_NUM}, {{ROW, XS, 0}, 0, 0, STACK_INDEX},
        {{IG, ITEM(XS, 0), 0}, 1, 1, STACK_NUM}, {{C, 1, 1}, 1, 0, STACK_BOOL}, {{ST, N, 0}, 1, 1, 0},
        /* 41: a join (the branch at 44 brings the stack it left with) */
        {{C, 1, 1}, 0, 0, STACK_BOOL}, {{JZ, 45, 0}, 1, 1, 0}, {{C, 0, 1}, 0, 0, STACK_NUM}, {{JMP, 46, 0}, 1, 0, 0},
        {{C, 0, 2}, 0, 0, STACK_NUM}, {{ST, N, 0}, 1, 1, 0},
        /* 47: the function: its parameter on its stack as it begins; RETURN takes its result */
        {{PURE_OP_LOCAL_STORE, 0 | 3u << 8, 0}, 1, 1, 0}, {{PURE_OP_LOCAL_LOAD, 0 | 3u << 8, 0}, 0, 0, STACK_I64}, {{PURE_OP_RETURN, 0, 0}, 1, 1, 0},
        /* 50: in no block: never verified, never run (the load makes it CONST 0) */
        {{PURE_OP_I64_ADD, 0, 0}, 0, 0, STACK_NUM},
    };
    O code[LEN(noted)];
    for (size_t i = 0; i < LEN(noted); ++i) code[i] = noted[i].op;
    static const H handlers[] = {{1, 0, 47}};
    static const FN fns[] = {{47, 3, 1, 1, {3, 3}, {0}}};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, handlers, 1, code, LEN(code), NULL, 0, states, 1, NULL, 0, NULL, 0, records, 1, NULL, 0};
    CHECK(load_functions(spec, fns, 1, &module_a) == PURE_OK);
    for (uint32_t pc = 0; pc < LEN(noted); ++pc)
        if (module_a.height[pc] != noted[pc].height || module_a.pops[pc] != noted[pc].pops || module_a.pushed[pc] != noted[pc].pushed) {
            fprintf(stderr, "instruction %u: noted height %u, pops %u, pushed %u\n", (unsigned)pc, (unsigned)module_a.height[pc],
                    (unsigned)module_a.pops[pc], (unsigned)module_a.pushed[pc]);
            abort();
        }
    /* (and it runs: 5 < 2 is not so; xs = [7], n = 7 + 1, xs[0] = 9; f(3) + 4; + 0 + 1 + 2; the item; the sum; 1) */
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK);
    CHECK(press(&app, 0) == PURE_OK && app.values[N].num == 1);
    pure_app_stop(&app);
    pure_module_release(&module_a);
}

/* The emitter's code (module-emit.c) against the executor on the flow it writes itself: two loops whose blocks end at one
 * instruction, a branch to that end (the inner loop's next round), a BREAK, a CALL in the middle of a loop's block and
 * one as its last instruction (the caller goes on at the loop's next round), a function that calls itself, and one
 * that never returns (its frames closed on the way out, out of work and out of room). The module loaded both ways answers
 * the same, and under every work budget from 1 up fails at the same instruction with the same work counted and nothing
 * left open. */
static void emitted_flow(void) {
    static const S nums[] = {{"n", 0}};
    enum { IV = 1, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD, LOOP_ = PURE_OP_LOOP, BREAK_ = PURE_OP_BREAK };
    static const T others[] = {{"i", PURE_STATE_I64, 0}};
    static const I inputs[] = {KEY("loops", "KeyL"), KEY("deep", "KeyD")};
    const O code[] = {
        /* 0 fib(n): n < 2 ? n : fib(n - 1) + fib(n - 2) */
        {LS_, I64_LOCAL(0), 0}, {LL_, I64_LOCAL(0), 0}, IC(2), {ICMP, PURE_LESS, 0}, {JZ, 7, 0},
        {LL_, I64_LOCAL(0), 0}, {RET, 0, 0},
        {LL_, I64_LOCAL(0), 0}, IC(1), {ISUB, 0, 0}, {CALL, 0, 0}, {LL_, I64_LOCAL(0), 0}, IC(2), {ISUB, 0, 0}, {CALL, 0, 0},
        {IADD, 0, 0}, {RET, 0, 0},
        /* 17 bump(): n = n + 1 */
        {L, 0, 0}, {C, 0, 1}, {ADD, 0, 0}, {ST, 0, 0}, {RET, 1, 0},
        /* 22 deep(k): deep(k + 1), never returning */
        IC(1), {IADD, 0, 0}, {CALL, 2, 0}, {RET, 2, 0},
        /* 26 handler loops: acc = 0; for a in 0 .. 5 { for b in 0 .. 4 { if b == 1 { continue }; if a == 3 { break };
         * acc = acc + fib(b); bump() } } (both blocks end at 50) */
        IC(0), {LS_, I64_LOCAL(2), 0}, IC(0), IC(5), {LOOP_, 0 | PURE_LOOP_INTEGER | 19u << 16, 0},
        IC(0), IC(4), {LOOP_, 1 | PURE_LOOP_INTEGER | 16u << 16, 0},
        {LL_, I64_LOCAL(1), 0}, IC(1), {ICMP, PURE_EQUAL, 0}, {JZ, 39, 0}, {JMP, 50, 0},
        {LL_, I64_LOCAL(0), 0}, IC(3), {ICMP, PURE_EQUAL, 0}, {JZ, 44, 0}, {BREAK_, 0, 0},
        {LL_, I64_LOCAL(2), 0}, {LL_, I64_LOCAL(1), 0}, {CALL, 0, 0}, {IADD, 0, 0}, {LS_, I64_LOCAL(2), 0}, {CALL, 1, 0},
        /* 50 i = (acc == 12 ? 5 + 0 : 5 * 0) + acc: a branch on a value with two under it (the 0 just under is what a
         * branch reading another slot would take for it) */
        IC(5), IC(0), {LL_, I64_LOCAL(2), 0}, IC(12), {ICMP, PURE_EQUAL, 0}, {JZ, 58, 0}, {IADD, 0, 0}, {JMP, 59, 0}, {IMUL, 0, 0},
        {LL_, I64_LOCAL(2), 0}, {IADD, 0, 0}, {ST, IV, 0},
        /* 62 handler deep: i = deep(0) */
        IC(0), {CALL, 2, 0}, {ST, IV, 0},
    };
    static const FN fns[] = {{0, 17, 1, 1, {FN_I64, FN_I64}, {0}}, {17, 5, 0, 0, {0}, {0}}, {22, 4, 1, 1, {FN_I64, FN_I64}, {0}}};
    static const H handlers[] = {{1, 26, 36}, {3, 62, 3}};
    CHECK(LEN(code) == 65);
    Spec spec = {nums, 1, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0,
                 others, LEN(others), NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, fns, LEN(fns), &module_a) != PURE_OK) { fprintf(stderr, "emitted flow: %s\n", error); abort(); }
#if defined(__aarch64__) && defined(__linux__)
    CHECK(module_a.jit && pure_jit_code(module_a.jit, module_a.handler[0].code) && pure_jit_code(module_a.jit, module_a.handler[1].code) &&
          !pure_jit_code(module_a.jit, module_a.function[0].code)); /* (a function's code is entered by a CALL alone) */
    /* What the emitter does not know it makes no code of (the verifier refuses each of these; here the loaded code is
     * changed by hand): a branch into a loop's block from outside it, a branch that goes back, a BREAK in no loop, a
     * RETURN in no function, a loop's block past its block's end; and of a JZ that its comparison's code takes, one
     * that goes back and one that leaves its loop's block for a place past it. */
    const struct { uint32_t pc; PureOp op; } unknown[] = {
        {28, {.op = JMP, .arg = 34}}, {38, {.op = JMP, .arg = 34}}, {26, {.op = BREAK_}}, {26, {.op = RET}},
        {33, {.op = LOOP_, .arg = 1 | PURE_LOOP_INTEGER | 40u << 16}}, {55, {.op = JZ, .arg = 34}}, {37, {.op = JZ, .arg = 60}},
    };
    for (size_t k = 0; k < LEN(unknown); ++k) {
        PureOp was = module_a.code[unknown[k].pc];
        module_a.code[unknown[k].pc] = unknown[k].op;
        struct PureJit *made = pure_emit_make(&module_a);
        CHECK(!made);
        module_a.code[unknown[k].pc] = was;
    }
    PureBlock second = module_a.handler[1].code; /* and two blocks that are one (an instruction would have code twice) */
    module_a.handler[1].code = module_a.handler[0].code;
    CHECK(!pure_emit_make(&module_a));
    module_a.handler[1].code = second;
    struct PureJit *again = pure_emit_make(&module_a); /* (and of the code as it was, it makes it) */
    CHECK(again && pure_jit_code(again, module_a.handler[0].code));
    pure_jit_free(again);
#else
    CHECK(!module_a.jit);
#endif
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, fns, LEN(fns), &module_b) == PURE_OK && !module_b.jit);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    CHECK(press(&a, 0) == PURE_OK && a.values[IV].i64 == 17 && a.values[0].num == 12);
    CHECK(press(&b, 0) == PURE_OK && b.values[IV].i64 == 17 && b.values[0].num == 12 && a.work == b.work);
    uint64_t whole = a.work;
    unsigned passed = 0;
    for (uint64_t budget = 1; budget <= 2000; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (uint32_t input = 0; input < 2; ++input) {
            PureResult ra = press(&a, input), rb = press(&b, input);
            CHECK(ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown &&
                  a.spent == b.spent && a.values[IV].i64 == b.values[IV].i64 && a.values[0].num == b.values[0].num);
            CHECK(a.calls.at == 0 && !a.calls.used && b.calls.at == 0 && !b.calls.used);
            passed += ra == PURE_OK;
        }
    }
    CHECK(whole > 100 && whole < 2000 && passed == 2001 - whole && a.values[0].num == 12.0 * (1 + passed)); /* loops ran whole from its work up */
    pure_app_work(&a, 0), pure_app_work(&b, 0); /* deep with work to spare: out of room, a few hundred thousand frames open */
    CHECK(press(&a, 1) == PURE_BUDGET && press(&b, 1) == PURE_BUDGET && a.fault == PURE_FAULT_MEMORY && b.fault == PURE_FAULT_MEMORY &&
          a.fault_pc == b.fault_pc && a.work == b.work && a.work > 400000 && a.calls.at == 0 && !a.calls.used);
    CHECK(press(&a, 0) == PURE_OK && press(&b, 0) == PURE_OK && a.values[IV].i64 == 17 && a.work == b.work);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    puts("{\"emitted\":\"flow-calls-budgets\"}");
}

/* ---- The constants the verifier knows (module.h: known, constant) -----------
 * Where the value an instruction leaves is the same constant each time: a CONST's, a copy of one (PICK, SLIDE), and what
 * a scalar instruction makes of constants, by its meaning (core/module-ops.h). Not where an operand is no constant (a
 * state's value), where two ways meet with different constants (with the same one, it is known still), or where the
 * meaning fails for them: that instruction fails as it runs, at its own place. The emitted code makes no code of what is
 * known, so the handlers' answers are held too. */
static void known_constants(void) {
    enum { N, IV, B, SUB = PURE_OP_SUB, PICK_ = PURE_OP_PICK, SLIDE_ = PURE_OP_SLIDE, FROM = PURE_OP_I64_FROM, NUMF = PURE_OP_NUM_FROM,
           BITS = PURE_OP_I64_BITS, NOT_ = PURE_OP_NOT, LT_ = PURE_OP_LT, AND_ = PURE_OP_AND, FLOOR_ = PURE_OP_FLOOR,
           MOD_ = PURE_OP_MOD, FD = PURE_OP_FLOORDIV };
#define NUMBER(v) 1, false, (v), 0
#define I64(v) 1, true, 0, (v)
#define NOT_KNOWN 0, false, 0, 0
    typedef struct { O op; int known; bool integer; double number; int64_t i64; } KnownAt;
    /* What an instruction that is no CONST makes of constants is noted where the load makes code of the blocks, and in the
     * builds that hold the executor's step to the notes; elsewhere only a CONST's is known. */
#ifdef PURE_STACK_TEST
    const bool notes = true;
#else
    const bool notes = emitting();
#endif
#define WANTED(at) ((at).known && (notes || (at).op.op == C))
    const KnownAt noted[] = {
        /* 0: numbers through copies and arithmetic, to an i64 and back: n = ((5 - 2) * 4 as i64 << 3) + 1 = 97 */
        {{C, 0, 5}, NUMBER(5)}, {{C, 0, 2}, NUMBER(2)}, {{SUB, 0, 0}, NUMBER(3)}, {{PICK_, 0, 0}, NUMBER(3)}, {{C, 0, 4}, NUMBER(4)},
        {{MUL, 0, 0}, NUMBER(12)}, {{SLIDE_, 1, 0}, NUMBER(12)}, {{FROM, 0, 0}, I64(12)}, {IC(3), I64(3)},
        {{BITS, PURE_BITS_LEFT, 0}, I64(96)}, {IC(1), I64(1)}, {{IADD, 0, 0}, I64(97)}, {{NUMF, 0, 0}, NUMBER(97)}, {{ST, N, 0}, NOT_KNOWN},
        /* 14: a state's value is no constant, nor what is made of it: n = n + 1 */
        {{L, N, 0}, NOT_KNOWN}, {{C, 0, 1}, NUMBER(1)}, {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        /* 18: what two ways bring to where they meet is no constant, though it be the same (b is false: the second way is
         * taken); what is made after they meet is one. n = n + (7 + 1) */
        {{L, N, 0}, NOT_KNOWN}, {{L, B, 0}, NOT_KNOWN}, {{JZ, 23, 0}, NOT_KNOWN}, {{C, 0, 7}, NUMBER(7)}, {{JMP, 24, 0}, NOT_KNOWN},
        {{C, 0, 7}, NUMBER(7)}, {{C, 0, 1}, NUMBER(1)}, {{ADD, 0, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        /* 28: two ways with different constants. n = n + (9 + 1) */
        {{L, N, 0}, NOT_KNOWN}, {{L, B, 0}, NOT_KNOWN}, {{JZ, 33, 0}, NOT_KNOWN}, {{C, 0, 7}, NUMBER(7)}, {{JMP, 34, 0}, NOT_KNOWN},
        {{C, 0, 9}, NUMBER(9)}, {{C, 0, 1}, NUMBER(1)}, {{ADD, 0, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        /* 38: i64s' division, least and order; a relation's value is a bool: i = max(-7 // 2, 7 % -2) = -1; b = (i64 2 < 3) */
        {IC(-7), I64(-7)}, {IC(2), I64(2)}, {{IDIV, 0, 0}, I64(-4)}, {IC(7), I64(7)}, {IC(-2), I64(-2)}, {{IMOD, 0, 0}, I64(-1)},
        {{PURE_OP_I64_MAX, 0, 0}, I64(-1)}, {{ST, IV, 0}, NOT_KNOWN},
        {IC(2), I64(2)}, {IC(3), I64(3)}, {{ICMP, PURE_LESS, 0}, NUMBER(1)}, {{ST, B, 0}, NOT_KNOWN},
        /* 50: bools and the numbers' others: b = b and not (3 < 4) = false; n = n + floor(clamp(7.5, 0, 3.5)) + 7 % -2 + -7 // 2 */
        {{L, B, 0}, NOT_KNOWN}, {{C, 0, 3}, NUMBER(3)}, {{C, 0, 4}, NUMBER(4)}, {{LT_, 0, 0}, NUMBER(1)}, {{NOT_, 0, 0}, NUMBER(0)},
        {{AND_, 0, 0}, NOT_KNOWN}, {{ST, B, 0}, NOT_KNOWN},
        {{L, N, 0}, NOT_KNOWN}, {{C, 0, 7.5}, NUMBER(7.5)}, {{C, 0, 0}, NUMBER(0)}, {{C, 0, 3.5}, NUMBER(3.5)}, {{CL, 0, 0}, NUMBER(3.5)},
        {{FLOOR_, 0, 0}, NUMBER(3)}, {{C, 0, 7}, NUMBER(7)}, {{C, 0, -2}, NUMBER(-2)}, {{MOD_, 0, 0}, NUMBER(-1)}, {{ADD, 0, 0}, NUMBER(2)},
        {{C, 0, -7}, NUMBER(-7)}, {{C, 0, 2}, NUMBER(2)}, {{FD, 0, 0}, NUMBER(-4)}, {{NEG, 0, 0}, NUMBER(4)}, {{MIN, 0, 0}, NUMBER(2)},
        {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        /* 74: a copy from under constants; and what is made of a constant and a value that is none is none:
         * n = (1 + (2 + 1)) + n + 5, the 5 put down before n was read */
        {{C, 0, 1}, NUMBER(1)}, {{C, 0, 2}, NUMBER(2)}, {{PICK_, 1, 0}, NUMBER(1)}, {{ADD, 0, 0}, NUMBER(3)}, {{ADD, 0, 0}, NUMBER(4)},
        {{C, 0, 5}, NUMBER(5)}, {{L, N, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        /* 84: a constant put down before a branch is held after it on the way that goes on (the branch took its
         * condition alone), and where the ways meet again nothing is: n = n + (b ? 2 + 100 : 2) + (3 * 4), b false */
        {{L, N, 0}, NOT_KNOWN}, {{C, 0, 2}, NUMBER(2)}, {{L, B, 0}, NOT_KNOWN}, {{JZ, 91, 0}, NOT_KNOWN}, {{C, 0, 100}, NUMBER(100)},
        {{ADD, 0, 0}, NUMBER(102)}, {{JMP, 91, 0}, NOT_KNOWN},
        {{C, 0, 3}, NUMBER(3)}, {{C, 0, 4}, NUMBER(4)}, {{MUL, 0, 0}, NUMBER(12)}, {{ADD, 0, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN},
        {{ST, N, 0}, NOT_KNOWN},
        /* 97: a copy looks no further back than where two ways meet: the 9 lies just before the 1 in the instructions'
         * order, and the way taken brought the 7 (b is false). n = n + 7 + (1 + 7) */
        {{L, N, 0}, NOT_KNOWN}, {{L, B, 0}, NOT_KNOWN}, {{NOT_, 0, 0}, NOT_KNOWN}, {{JZ, 103, 0}, NOT_KNOWN}, {{C, 0, 7}, NUMBER(7)},
        {{JMP, 104, 0}, NOT_KNOWN}, {{C, 0, 9}, NUMBER(9)},
        {{C, 0, 1}, NUMBER(1)}, {{PICK_, 1, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN},
        {{ST, N, 0}, NOT_KNOWN},
        /* 110: a constant is held under values that are none and past instructions that leave none (one of them the
         * executor's step in the emitted code, which writes the constant to its slot first: a number's remainder):
         * n = n % 1000, itself; i = 5 + 5 */
        {IC(5), I64(5)}, {{L, N, 0}, NOT_KNOWN}, {{C, 0, 1000}, NUMBER(1000)}, {{MOD_, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        {{PICK_, 0, 0}, I64(5)}, {{IADD, 0, 0}, I64(10)}, {{ST, IV, 0}, NOT_KNOWN},
        /* 118: a function's body written where it is called, its second argument a constant (sha256's rotr(x, n): the
         * copies of n, what is made of them and their conversions are constants, the shifts of x are not):
         * i = i >> 11 | i << (32 - 11), of 10 */
        {{L, IV, 0}, NOT_KNOWN}, {{C, 0, 11}, NUMBER(11)}, {{PICK_, 1, 0}, NOT_KNOWN}, {{PICK_, 1, 0}, NUMBER(11)}, {{FROM, 0, 0}, I64(11)},
        {{BITS, PURE_BITS_RIGHT, 0}, NOT_KNOWN}, {{PICK_, 2, 0}, NOT_KNOWN}, {{C, 0, 32}, NUMBER(32)}, {{PICK_, 3, 0}, NUMBER(11)},
        {{SUB, 0, 0}, NUMBER(21)}, {{FROM, 0, 0}, I64(21)}, {{BITS, PURE_BITS_LEFT, 0}, NOT_KNOWN}, {{BITS, PURE_BITS_OR, 0}, NOT_KNOWN},
        {{SLIDE_, 2, 0}, NOT_KNOWN}, {{ST, IV, 0}, NOT_KNOWN},
    };
    O code[LEN(noted)];
    for (size_t i = 0; i < LEN(noted); ++i) code[i] = noted[i].op;
    Ran ran = run_code(code, LEN(code));
    for (uint32_t pc = 0; pc < LEN(noted); ++pc) {
        int64_t bits = noted[pc].i64;
        if (!noted[pc].integer) memcpy(&bits, &noted[pc].number, sizeof(bits));
        if (pure_known_is(&module_b, pc) != WANTED(noted[pc]) || (WANTED(noted[pc]) && pure_known(&module_b, pc) != bits)) {
            fprintf(stderr, "instruction %u: known %u, constant %lld\n", (unsigned)pc, (unsigned)pure_known_is(&module_b, pc),
                    pure_known_is(&module_b, pc) ? (long long)pure_known(&module_b, pc) : 0LL);
            abort();
        }
    }
    CHECK(ran.fault == PURE_FAULT_NONE && ran.values[N].num == (97 + 1 + 8 + 10 + 2 + 4 + 5) + 2 + 12 + 15 && ran.values[IV].i64 == 10 << 21 &&
          ran.values[B].num == 0);
    pure_module_release(&module_b);
    /* A loop (it is opened on an empty stack): the round's own number is none, what a round makes of constants is the
     * same constant each round, and after the loop constants are known as before it.
     * n = sum for r in 0..3 of (r + 2 * 3), + (5 + 1) */
    const KnownAt looped[] = {
        {{C, 0, 0}, NUMBER(0)}, {{ST, N, 0}, NOT_KNOWN}, {{C, 0, 0}, NUMBER(0)}, {{C, 0, 4}, NUMBER(4)},
        {{PURE_OP_LOOP, 0 | 8u << 16, 0}, NOT_KNOWN},
        {{PURE_OP_LOCAL_LOAD, 0, 0}, NOT_KNOWN}, {{C, 0, 2}, NUMBER(2)}, {{C, 0, 3}, NUMBER(3)}, {{MUL, 0, 0}, NUMBER(6)},
        {{ADD, 0, 0}, NOT_KNOWN}, {{L, N, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
        {{C, 0, 5}, NUMBER(5)}, {{C, 0, 1}, NUMBER(1)}, {{ADD, 0, 0}, NUMBER(6)}, {{L, N, 0}, NOT_KNOWN}, {{ADD, 0, 0}, NOT_KNOWN},
        {{ST, N, 0}, NOT_KNOWN},
    };
    O round[LEN(looped)];
    for (size_t i = 0; i < LEN(looped); ++i) round[i] = looped[i].op;
    ran = run_code(round, LEN(round));
    for (uint32_t pc = 0; pc < LEN(looped); ++pc) {
        int64_t bits = looped[pc].i64;
        if (!looped[pc].integer) memcpy(&bits, &looped[pc].number, sizeof(bits));
        if (pure_known_is(&module_b, pc) != WANTED(looped[pc]) || (WANTED(looped[pc]) && pure_known(&module_b, pc) != bits)) {
            fprintf(stderr, "in a loop, instruction %u: known %u, constant %lld\n", (unsigned)pc, (unsigned)pure_known_is(&module_b, pc),
                    pure_known_is(&module_b, pc) ? (long long)pure_known(&module_b, pc) : 0LL);
            abort();
        }
    }
    CHECK(ran.fault == PURE_FAULT_NONE && ran.values[N].num == (0 + 1 + 2 + 3) + 4 * 6 + (5 + 1));
    pure_module_release(&module_b);
    /* What constants make costs the emitted code nothing: the code of a product of two constants is as long as the code
     * of a constant left in another's place (neither has code of its own, and the store writes the one constant 6). */
    if (emitting()) {
        const O product[] = {{C, 0, 2}, {C, 0, 3}, {MUL, 0, 0}, {ST, N, 0}}, left[] = {{C, 0, 2}, {C, 0, 6}, {SLIDE_, 1, 0}, {ST, N, 0}};
        ran = run_code(product, LEN(product));
        bool made = module_b.jit != NULL; /* (none where the emitter makes no code for the machine) */
        size_t bytes = made ? (size_t)((const unsigned char *)module_b.jit->sites - module_b.jit->memory) : 0;
        CHECK(ran.fault == PURE_FAULT_NONE && ran.values[N].num == 6);
        pure_module_release(&module_b);
        ran = run_code(left, LEN(left));
        CHECK(ran.fault == PURE_FAULT_NONE && ran.values[N].num == 6 && made == (module_b.jit != NULL));
        if (made && (size_t)((const unsigned char *)module_b.jit->sites - module_b.jit->memory) != bytes) {
            fprintf(stderr, "a product of constants: %zu bytes of code, a constant in another's place: %zu\n", bytes,
                    (size_t)((const unsigned char *)module_b.jit->sites - module_b.jit->memory));
            abort();
        }
        pure_module_release(&module_b);
    }
    /* Where the meaning fails for its constants nothing is known, nor of what is made of the value it would have left,
     * and the instruction fails as it runs, at its place. */
    const struct { O code[4]; uint32_t count, at; PureFault fault; } failing[] = {
        {{IC(INT64_MAX), IC(1), {IADD, 0, 0}, {ST, IV, 0}}, 4, 2, PURE_FAULT_OVERFLOW},
        {{IC(INT64_MIN), {INEG, 0, 0}, {ST, IV, 0}}, 3, 1, PURE_FAULT_OVERFLOW},
        {{IC(1), IC(0), {IDIV, 0, 0}, {ST, IV, 0}}, 4, 2, PURE_FAULT_DIVIDE},
        {{IC(1), IC(64), {BITS, PURE_BITS_LEFT, 0}, {ST, IV, 0}}, 4, 2, PURE_FAULT_LIMIT},
        {{{C, 0, 1}, {C, 0, 0}, {DIV, 0, 0}, {ST, N, 0}}, 4, 2, PURE_FAULT_DIVIDE},
        {{{C, 0, 1e308}, {C, 0, 10}, {MUL, 0, 0}, {ST, N, 0}}, 4, 2, PURE_FAULT_NON_FINITE},
        {{{C, 0, 0.5}, {FROM, 0, 0}, {ST, IV, 0}}, 3, 1, PURE_FAULT_LIMIT},
        {{IC(INT64_C(1) << 60), {NUMF, 0, 0}, {ST, N, 0}}, 3, 1, PURE_FAULT_LIMIT},
        {{{C, 0, 1}, {C, 0, 5}, {C, 0, 2}, {CL, 0, 0}}, 4, 3, PURE_FAULT_CLAMP},
        {{{C, 0, 1}, {C, 0, 0}, {DIV, 0, 0}, {NEG, 0, 0}}, 4, 2, PURE_FAULT_DIVIDE},
    };
    for (size_t k = 0; k < LEN(failing); ++k) {
        O with_store[5];
        memcpy(with_store, failing[k].code, sizeof(failing[k].code));
        uint32_t count = failing[k].count;
        if (with_store[count - 1].op != ST) with_store[count++] = (O){ST, N, 0};
        ran = run_code(with_store, count);
        for (uint32_t pc = failing[k].at; pc < count; ++pc)
            if (ran.fault != failing[k].fault || pure_known_is(&module_b, pc)) {
                fprintf(stderr, "failing constants %zu: fault %d, instruction %u known %u\n", k, (int)ran.fault, (unsigned)pc,
                        (unsigned)pure_known_is(&module_b, pc));
                abort();
            }
        for (uint32_t pc = 0; pc < failing[k].at; ++pc) CHECK(pure_known_is(&module_b, pc)); /* (its operands are constants) */
        pure_module_release(&module_b);
    }
    /* A call's results are no constants, whatever its arguments were: they lie where the arguments began, and what was
     * held there is held no more. n = twice(1.5) + twice(2.5); i = 7 + less(10, 3) * 2 */
    {
        static const S nums[] = {{"n", 0}};
        static const T others[] = {{"i", PURE_STATE_I64, 0}};
        static const I inputs[] = {KEY("go", "KeyG")};
        const KnownAt called[] = {
            {{C, 0, 2}, NUMBER(2)}, {{MUL, 0, 0}, NOT_KNOWN}, {{PURE_OP_RETURN, 0, 0}, NOT_KNOWN}, /* 0 twice(x) = x * 2 */
            {{ISUB, 0, 0}, NOT_KNOWN}, {{PURE_OP_RETURN, 1, 0}, NOT_KNOWN},                         /* 3 less(a, b) = a - b */
            {{C, 0, 1.5}, NUMBER(1.5)}, {{PURE_OP_CALL, 0, 0}, NOT_KNOWN}, {{C, 0, 2.5}, NUMBER(2.5)}, {{PURE_OP_CALL, 0, 0}, NOT_KNOWN},
            {{ADD, 0, 0}, NOT_KNOWN}, {{ST, N, 0}, NOT_KNOWN},
            {IC(7), I64(7)}, {IC(10), I64(10)}, {IC(3), I64(3)}, {{PURE_OP_CALL, 1, 0}, NOT_KNOWN}, {IC(2), I64(2)}, {{IMUL, 0, 0}, NOT_KNOWN},
            {{IADD, 0, 0}, NOT_KNOWN}, {{ST, IV, 0}, NOT_KNOWN},
        };
        static const FN fns[] = {{0, 3, 1, 1, {0, 0}, {0}}, {3, 2, 2, 1, {FN_I64, FN_I64, FN_I64}, {0}}};
        static const H handlers[] = {{1, 5, 14}};
        O call_code[LEN(called)];
        for (size_t i = 0; i < LEN(called); ++i) call_code[i] = called[i].op;
        Spec spec = {nums, 1, inputs, 1, NULL, 0, handlers, 1, call_code, LEN(call_code), NULL, 0, others, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
        if (load_functions(spec, fns, LEN(fns), &module_b) != PURE_OK) { fprintf(stderr, "%s\n", error); abort(); }
        for (uint32_t pc = 0; pc < LEN(called); ++pc) {
            int64_t bits = called[pc].i64;
            if (!called[pc].integer) memcpy(&bits, &called[pc].number, sizeof(bits));
            if (pure_known_is(&module_b, pc) != WANTED(called[pc]) || (WANTED(called[pc]) && pure_known(&module_b, pc) != bits)) {
                fprintf(stderr, "after a call, instruction %u: known %u, constant %lld\n", (unsigned)pc, (unsigned)pure_known_is(&module_b, pc),
                        pure_known_is(&module_b, pc) ? (long long)pure_known(&module_b, pc) : 0LL);
                abort();
            }
        }
        PureApp app;
        CHECK(pure_app_start(&app, &module_b, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK && app.values[N].num == 8 && app.values[IV].i64 == 21);
        pure_app_stop(&app);
        pure_module_release(&module_b);
    }
#undef NUMBER
#undef I64
#undef NOT_KNOWN
#undef WANTED
    puts("{\"verifier\":\"known-constants-copies-meanings-straight-runs-loops-failing-calls\"}");
}

/* The step of each kind of instruction (pure_step_as: what the emitted code calls where an instruction has no code of its
 * own): every kind has its own but the flow's, which the emitted code does itself and never calls a step for. (That a
 * kind's step is called for instructions of that kind alone is held where the code runs: the test builds stop there.) */
static void step_kinds(void) {
    for (unsigned op = 0; op < PURE_OP_STEPS; ++op) {
        bool flow = op == JZ || op == JMP || op == PURE_OP_LOOP || op == PURE_OP_EACH || op == PURE_OP_BREAK || op == CALL || op == RET;
        if ((pure_step_as(op) == pure_run_step) != flow) {
            fprintf(stderr, "kind %u: %s step of its own\n", op, flow ? "a" : "no");
            abort();
        }
    }
    CHECK(pure_step_as(PURE_OP_STEPS) == pure_run_step && pure_step_as(100000) == pure_run_step);
    puts("{\"emitted\":\"step-kinds\"}");
}

/* The instructions the emitter has code of its own for (core/module-emit.c: a stencil, its operands in registers),
 * each against the executor: one handler an instruction and a pair of operands, read from locals (so they are in
 * registers) or the right one a constant (so the stencil with a place for it is used), at the values where it fails and
 * where it does not. The module loaded both ways gives each handler the same result, fault, place of the fault, work
 * and states. */
static void emitted_values(void) {
    static const S nums[] = {{"n", 0}};
    enum { IV = 1, FLAG, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD, NUM_LOCAL = 0, CASES = 128 };
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"b", PURE_STATE_BOOL, 0}};
    static const int64_t least = INT64_MIN, most = INT64_MAX;
    /* An i64's instruction of two operands: with both in locals, and with the right one a constant. */
    const struct { uint8_t op; uint32_t arg; int64_t a, b; } twos[] = {
        {IADD, 0, 1, 2}, {IADD, 0, most, 1}, {IADD, 0, 5, 4095}, {IADD, 0, 5, 4096}, {IADD, 0, least, -1}, {ISUB, 0, 5, 3}, {ISUB, 0, least, 1},
        {ISUB, 0, 0, 4095}, {IMUL, 0, 6, 7}, {IMUL, 0, most, 2}, {IMUL, 0, -3, 5},
        {BITS, PURE_BITS_AND, 0x123456789ABCDEF, 0xFF}, {BITS, PURE_BITS_AND, 0x123456789ABCDEF, 0xFFFF},
        {BITS, PURE_BITS_AND, 0x123456789ABCDEF, 0xFFFFFFFF}, {BITS, PURE_BITS_AND, 0x123456789ABCDEF, 0x0F0F},
        {BITS, PURE_BITS_OR, 0x1200, 0x34}, {BITS, PURE_BITS_XOR, 0x1234, -1}, {BITS, PURE_BITS_XOR, 0x1234, 0xFF},
        {BITS, PURE_BITS_LEFT, 5, 3}, {BITS, PURE_BITS_LEFT, 5, 64}, {BITS, PURE_BITS_LEFT, most, 1}, {BITS, PURE_BITS_LEFT, 1, 63},
        {BITS, PURE_BITS_LEFT, 5, -1}, {BITS, PURE_BITS_LEFT, 5, 0}, {BITS, PURE_BITS_RIGHT, -80, 3}, {BITS, PURE_BITS_RIGHT, 80, 64},
        {BITS, PURE_BITS_RIGHT, 80, -1}, {BITS, PURE_BITS_RIGHT, least, 63}, {IDIV, 0, 7, 2}, {IDIV, 0, -7, 2}, {IDIV, 0, 7, 0},
        {IDIV, 0, least, -1}, {IMOD, 0, -7, 2}, {IMOD, 0, 7, 0}, {IMOD, 0, least, -1}, {IMIN, 0, 3, -4}, {IMAX, 0, 3, -4},
    };
    const double huge = 1.7e308;
    const struct { uint8_t op; double a, b; } numbers[] = {
        {ADD, 1.5, 2.25}, {ADD, huge, huge}, {PURE_OP_SUB, 1.5, 2.25}, {PURE_OP_SUB, -huge, huge}, {MUL, 3, -0.5}, {MUL, huge, 10},
        {DIV, 7, 2}, {DIV, 7, 0}, {DIV, huge, 1e-10}, {MIN, 0.0, -0.0}, {MAX, 0.0, -0.0}, {MIN, 3, 4}, {MAX, 3, 4},
    };
    static O code[4096];
    static H handlers[CASES];
    static I inputs[CASES];
    static char names[CASES][8], keys[CASES][8];
    unsigned count = 0, cases = 0;
#define BEGIN() (handlers[cases] = (H){2 * (cases % 48) + 1, count, 0}) /* (48 a module: a key an input, and there are 50 keys) */
#define END() (handlers[cases].length = count - handlers[cases].start, ++cases)
    for (size_t k = 0; k < LEN(twos); ++k)
        for (int constant = 0; constant < 2; ++constant) { /* i = a op b */
            BEGIN();
            code[count++] = IC(twos[k].a), code[count++] = (O){LS_, I64_LOCAL(0), 0};
            if (!constant) code[count++] = IC(twos[k].b), code[count++] = (O){LS_, I64_LOCAL(1), 0};
            code[count++] = (O){LL_, I64_LOCAL(0), 0};
            code[count++] = constant ? IC(twos[k].b) : (O){LL_, I64_LOCAL(1), 0};
            code[count++] = (O){twos[k].op, twos[k].arg, 0}, code[count++] = (O){ST, IV, 0};
            END();
        }
    for (int64_t v = -1; v < 2; ++v) { /* i = -v, and of the least i64 */
        BEGIN();
        code[count++] = IC(v < 1 ? v : least), code[count++] = (O){LS_, I64_LOCAL(0), 0}, code[count++] = (O){LL_, I64_LOCAL(0), 0};
        code[count++] = (O){INEG, 0, 0}, code[count++] = (O){ST, IV, 0};
        END();
    }
    for (uint32_t relation = PURE_LESS; relation <= PURE_NOT_EQUAL; ++relation) { /* b = 3 ? 4; then i by a branch on 4 ? 4 with a value under it */
        BEGIN();
        code[count++] = IC(3), code[count++] = (O){LS_, I64_LOCAL(0), 0}, code[count++] = IC(4), code[count++] = (O){LS_, I64_LOCAL(1), 0};
        code[count++] = (O){LL_, I64_LOCAL(0), 0}, code[count++] = (O){LL_, I64_LOCAL(1), 0}, code[count++] = (O){ICMP, relation, 0};
        code[count++] = (O){ST, FLAG, 0};
        code[count++] = IC(100), code[count++] = (O){LL_, I64_LOCAL(1), 0}, code[count++] = (O){LL_, I64_LOCAL(1), 0};
        code[count++] = (O){ICMP, relation, 0}, code[count] = (O){JZ, count + 4, 0}, ++count;
        code[count++] = IC(1), code[count++] = (O){IADD, 0, 0}, code[count] = (O){JMP, count + 3, 0}, ++count;
        code[count++] = IC(2), code[count++] = (O){ISUB, 0, 0}, code[count++] = (O){ST, IV, 0};
        END();
    }
    for (size_t k = 0; k < LEN(numbers); ++k) { /* n = a op b */
        BEGIN();
        code[count++] = (O){C, 0, numbers[k].a}, code[count++] = (O){LS_, NUM_LOCAL | 2, 0};
        code[count++] = (O){C, 0, numbers[k].b}, code[count++] = (O){LS_, NUM_LOCAL | 3, 0};
        code[count++] = (O){LL_, NUM_LOCAL | 2, 0}, code[count++] = (O){LL_, NUM_LOCAL | 3, 0};
        code[count++] = (O){numbers[k].op, 0, 0}, code[count++] = (O){ST, 0, 0};
        END();
    }
    static const uint8_t compares[] = {LT, LE, GT, PURE_OP_GE, EQ, PURE_OP_NE};
    for (size_t k = 0; k < LEN(compares); ++k) /* b = (1 ? 2) and not (2 ? 2), or (2 ? 1) */
        for (int how = 0; how < 2; ++how) {
            BEGIN();
            code[count++] = (O){C, 0, 1}, code[count++] = (O){LS_, NUM_LOCAL | 2, 0}, code[count++] = (O){C, 0, 2}, code[count++] = (O){LS_, NUM_LOCAL | 3, 0};
            code[count++] = (O){LL_, NUM_LOCAL | 2, 0}, code[count++] = (O){LL_, NUM_LOCAL | 3, 0}, code[count++] = (O){compares[k], 0, 0};
            code[count++] = (O){LL_, NUM_LOCAL | 3, 0}, code[count++] = (O){LL_, NUM_LOCAL | 3, 0}, code[count++] = (O){compares[k], 0, 0};
            code[count++] = (O){PURE_OP_NOT, 0, 0}, code[count++] = (O){how ? PURE_OP_OR : PURE_OP_AND, 0, 0};
            code[count++] = (O){LL_, NUM_LOCAL | 3, 0}, code[count++] = (O){LL_, NUM_LOCAL | 2, 0}, code[count++] = (O){compares[k], 0, 0};
            code[count++] = (O){how ? PURE_OP_AND : PURE_OP_OR, 0, 0}, code[count++] = (O){ST, FLAG, 0};
            END();
        }
    const double ones[] = {2.5, -2.5, 3, -0.0, 9.3e18, -9.3e18, 0x1p63, -0x1p63};
    for (size_t k = 0; k < LEN(ones); ++k) { /* n = floor(-v); i = the i64 of v (a whole number in range) */
        BEGIN();
        code[count++] = (O){C, 0, ones[k]}, code[count++] = (O){LS_, NUM_LOCAL | 2, 0}, code[count++] = (O){LL_, NUM_LOCAL | 2, 0};
        code[count++] = (O){NEG, 0, 0}, code[count++] = (O){PURE_OP_FLOOR, 0, 0}, code[count++] = (O){ST, 0, 0};
        code[count++] = (O){LL_, NUM_LOCAL | 2, 0}, code[count++] = (O){IFROM, 0, 0}, code[count++] = (O){ST, IV, 0};
        END();
    }
    const int64_t wholes[] = {5, -5, INT64_C(9007199254740992), INT64_C(9007199254740993), -INT64_C(9007199254740993), 0x123456789ABCDEF0};
    for (size_t k = 0; k < LEN(wholes); ++k) { /* n = the number of v (an i64 within 2^53), by way of PICK and SLIDE */
        BEGIN();
        code[count++] = IC(wholes[k]), code[count++] = (O){LS_, I64_LOCAL(0), 0}, code[count++] = IC(7), code[count++] = (O){LL_, I64_LOCAL(0), 0};
        code[count++] = (O){PICK, 0, 0}, code[count++] = (O){SLIDE, 2, 0}, code[count++] = (O){NFROM, 0, 0}, code[count++] = (O){ST, 0, 0};
        END();
    }
#undef BEGIN
#undef END
    CHECK(cases <= CASES && count <= LEN(code));
    for (unsigned k = 0; k < 48; ++k) {
        static const char *const named[] = {"Space", "Enter", "ArrowLeft", "ArrowRight", "ArrowUp", "ArrowDown", "Backspace", "Delete",
                                            "Home", "End", "Tab", "Escape"};
        snprintf(names[k], sizeof(names[k]), "c%u", k);
        if (k < 26) snprintf(keys[k], sizeof(keys[k]), "Key%c", 'A' + (int)k);
        else if (k < 36) snprintf(keys[k], sizeof(keys[k]), "Digit%c", '0' + (int)(k - 26));
        inputs[k] = (I){names[k], k < 36 ? keys[k] : named[k - 36], 0, NULL, 0};
    }
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    unsigned faults[PURE_FAULT_COUNT] = {0}, passed = 0;
    for (unsigned from = 0; from < cases; from += 48) {
        unsigned many = cases - from < 48 ? cases - from : 48;
        Spec spec = {nums, 1, inputs, many, NULL, 0, handlers + from, many, code, count, NULL, 0, others, LEN(others), NULL, 0, NULL, 0, NULL, 0, NULL, 0};
        setenv("PURE_EMIT", "1", 1);
        unsetenv("PURE_JIT");
        if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "emitted values: %s\n", error); abort(); }
        setenv("PURE_JIT", "0", 1);
        CHECK(load(spec, &module_b) == PURE_OK && !module_b.jit);
        PureApp a, b;
        CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
        for (unsigned k = 0; k < many; ++k) {
            PureResult ra = press(&a, k), rb = press(&b, k);
            if (ra != rb || a.fault != b.fault || a.fault_pc != b.fault_pc || a.work != b.work || a.values[IV].i64 != b.values[IV].i64 ||
                memcmp(&a.values[0], &b.values[0], sizeof(a.values[0])) || a.values[FLAG].num != b.values[FLAG].num) {
                fprintf(stderr, "emitted values: case %u (instruction %u): result %d and %d, fault %d at %u and %d at %u, i %lld and %lld, n %g and %g\n",
                        from + k, (unsigned)handlers[from + k].start, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                        (long long)a.values[IV].i64, (long long)b.values[IV].i64, a.values[0].num, b.values[0].num);
                abort();
            }
            ++faults[rb == PURE_OK ? PURE_FAULT_NONE : b.fault], passed += rb == PURE_OK;
        }
        pure_app_stop(&a);
        pure_app_stop(&b);
        pure_module_release(&module_a);
        pure_module_release(&module_b);
    }
    /* (the cases are what they were written to be: each kind of fault these instructions have is met, and two in three pass) */
    CHECK(cases == 122 && faults[PURE_FAULT_OVERFLOW] == 15 && faults[PURE_FAULT_LIMIT] == 16 && faults[PURE_FAULT_DIVIDE] == 5 &&
          faults[PURE_FAULT_NON_FINITE] == 4 && passed == 82);
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_values\":{\"cases\":%u,\"passed\":%u}}\n", cases, passed);
}

/* An index the emitted code holds in a register is of its list where the executor reads that (an index's move: it is
 * held within its list's count): one made by INDEX_AT, one read from a local, and a copy of either (PICK). Two lists,
 * so that another list's count gives another answer; both ways the same, and the answer the one written here. */
static void emitted_lists(void) {
    enum { N, XS, YS, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD, AT_ = PURE_OP_INDEX_AT };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"let.ys", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"One", fields, 1}};
    static const I inputs[] = {KEY("made", "KeyM"), KEY("kept", "KeyK"), KEY("slow", "KeyS"), KEY("sets", "KeyT"), KEY("meet", "KeyJ"), KEY("loop", "KeyL"),
                               KEY("copy", "KeyC"), KEY("other", "KeyO"), KEY("read", "KeyR"), KEY("under", "KeyU")};
#define FILL {C, 0, 1}, {LA, XS, 0}, {C, 0, 2}, {LA, XS, 0}, {C, 0, 3}, {LA, XS, 0}, {C, 0, 4}, {LA, XS, 0}, {C, 0, 5}, {LA, XS, 0}, \
             {C, 0, 6}, {LA, YS, 0}, {C, 0, 7}, {LA, YS, 0}
    const O code[] = {
        /* made at 0: xs = [1 .. 5]; ys = [6, 7]; n = the position of xs's item 1 moved on by 3 (20) */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {C, 0, 3}, {XM, XS, 0}, {XN, XS, 0}, {ST, N, 0},
        /* kept at 20: the same, the index kept in a local between (22) */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {LS_, 0 | 1u << 8 | (uint32_t)XS << 16, 0}, {LL_, 0 | 1u << 8 | (uint32_t)XS << 16, 0},
        {C, 0, 3}, {XM, XS, 0}, {XN, XS, 0}, {ST, N, 0},
        /* slow at 42: x = 10 (an i64); n = x + xs[1]; n = n + the position of xs's last item (29): with xs not held as
         * a buffer the read is the executor's step, x in a register across it (one a call does not keep) and the
         * stack's height what it was after it */
        FILL, IC(10), {LS_, I64_LOCAL(1), 0}, {LL_, I64_LOCAL(1), 0}, {C, 0, 1}, {AT_, XS, 0}, {IG, ITEM(XS, 0), 0}, {IFROM, 0, 0},
        {IADD, 0, 0}, {NFROM, 0, 0}, {ST, N, 0}, {XE, XS, 0}, {XN, XS, 0}, {L, N, 0}, {ADD, 0, 0}, {ST, N, 0},
        /* sets at 71: xs[1] = 9, three times; n = xs[1] (30): each moves the list's version on */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {C, 0, 7}, {IS, ITEM(XS, 0), 0}, {C, 0, 1}, {AT_, XS, 0}, {C, 0, 8}, {IS, ITEM(XS, 0), 0},
        {C, 0, 1}, {AT_, XS, 0}, {C, 0, 9}, {IS, ITEM(XS, 0), 0}, {C, 0, 1}, {AT_, XS, 0}, {IG, ITEM(XS, 0), 0}, {ST, N, 0},
        /* meet at 101: an index on the stack where two ways meet, in a register on the way that leaves first: n = the
         * position of xs's item 1, moved on by 3 if n > 0, and then by 0 (26): the move after the place is a step,
         * which reads the index's list from beside it in its slot */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {L, N, 0}, {C, 0, 0}, {GT, 0, 0}, {JZ, 123, 0}, {C, 0, 3}, {XM, XS, 0}, {C, 0, 0}, {XM, XS, 0},
        {XN, XS, 0}, {ST, N, 0},
        /* loop at 127: the same of indexes a loop's block keeps in registers. i = the position of xs's item 1, j = of
         * item 3; three times n = n + xs[(n < 100 ? j : i) moved on by 1] + xs[i] + xs[j] (42) */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {LS_, 0 | 1u << 8 | (uint32_t)XS << 16, 0}, {C, 0, 3}, {AT_, XS, 0}, {LS_, 2 | 1u << 8 | (uint32_t)XS << 16, 0},
        {C, 0, 0}, {C, 0, 3}, {PURE_OP_LOOP, 1 | 19u << 16, 0},
        {LL_, 0 | 1u << 8 | (uint32_t)XS << 16, 0}, {L, N, 0}, {C, 0, 100}, {LT, 0, 0}, {JZ, 157, 0},
        {LL_, 2 | 1u << 8 | (uint32_t)XS << 16, 0}, {PURE_OP_SLIDE, 1, 0}, {C, 0, 1}, {XM, XS, 0}, {IG, ITEM(XS, 0), 0},
        {LL_, 0 | 1u << 8 | (uint32_t)XS << 16, 0}, {IG, ITEM(XS, 0), 0}, {ADD, 0, 0},
        {LL_, 2 | 1u << 8 | (uint32_t)XS << 16, 0}, {IG, ITEM(XS, 0), 0}, {ADD, 0, 0}, {L, N, 0}, {ADD, 0, 0}, {ST, N, 0},
        /* copy at 169: n = the position of a copy of the index of xs's item 1, moved on by 3 (22): the copy is in a
         * register too, and goes to its slot for the move with its list beside it, as the index it was copied from */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {PURE_OP_PICK, 0, 0}, {C, 0, 3}, {XM, XS, 0}, {PURE_OP_SLIDE, 1, 0}, {XN, XS, 0}, {ST, N, 0},
        /* other at 191: the same of ys's item 0 (22): held within ys's two items, not xs's five */
        FILL, {C, 0, 0}, {AT_, YS, 0}, {PURE_OP_PICK, 0, 0}, {C, 0, 3}, {XM, YS, 0}, {PURE_OP_SLIDE, 1, 0}, {XN, YS, 0}, {ST, N, 0},
        /* read at 213: and of an index read from a local, which no loop keeps (24) */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {LS_, 0 | 1u << 8 | (uint32_t)XS << 16, 0}, {LL_, 0 | 1u << 8 | (uint32_t)XS << 16, 0},
        {PURE_OP_PICK, 0, 0}, {C, 0, 3}, {XM, XS, 0}, {PURE_OP_SLIDE, 1, 0}, {XN, XS, 0}, {ST, N, 0},
        /* under at 237: and of the index of xs's item 1 under one of ys's item 0 (24): the copy is of xs, not of the
         * list of the index above the one copied */
        FILL, {C, 0, 1}, {AT_, XS, 0}, {C, 0, 0}, {AT_, YS, 0}, {PURE_OP_PICK, 1, 0}, {C, 0, 3}, {XM, XS, 0}, {PURE_OP_SLIDE, 2, 0},
        {XN, XS, 0}, {ST, N, 0},
    };
#undef FILL
    static const H handlers[] = {{1, 0, 20}, {3, 20, 22}, {5, 42, 29}, {7, 71, 30}, {9, 101, 26}, {11, 127, 42},
                                 {13, 169, 22}, {15, 191, 22}, {17, 213, 24}, {19, 237, 24}};
    CHECK(LEN(code) == 261);
    Spec spec = {nums, 1, inputs, LEN(inputs), NULL, 0, handlers, LEN(handlers), code, LEN(code), NULL, 0, states, 2,
                 NULL, 0, NULL, 0, records, 1, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "emitted lists: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load(spec, &module_b) == PURE_OK && !module_b.jit);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    for (uint32_t input = 0; input < 2; ++input) {
        a.values[N].num = b.values[N].num = 0;
        PureResult ra = press(&a, input), rb = press(&b, input);
        CHECK(ra == PURE_OK && rb == PURE_OK && a.work == b.work && a.values[N].num == 4 && b.values[N].num == 4);
    }
    CHECK(module_a.list_buffer[XS] && a.lists[XS]->pinned && b.lists[XS]->pinned);
    for (int held = 1; held >= 0; --held) { /* held as a buffer (the stencil reads the item), then not (it leaves the read to the step) */
        a.lists[XS]->pinned = b.lists[XS]->pinned = held;
        CHECK(press(&a, 2) == PURE_OK && press(&b, 2) == PURE_OK && a.work == b.work && a.values[N].num == 16 && b.values[N].num == 16);
    }
    a.lists[XS]->pinned = b.lists[XS]->pinned = true, a.buffers_missed = b.buffers_missed = 0;
    uint64_t id, before[2], after[2];
    pure_list_stamp(a.lists[XS], &id, &before[0]), pure_list_stamp(b.lists[XS], &id, &before[1]);
    CHECK(press(&a, 3) == PURE_OK && press(&b, 3) == PURE_OK && a.work == b.work && a.values[N].num == 9 && b.values[N].num == 9);
    pure_list_stamp(a.lists[XS], &id, &after[0]), pure_list_stamp(b.lists[XS], &id, &after[1]);
    CHECK(after[0] - before[0] == after[1] - before[1] && after[0] - before[0] >= 8); /* (five items put, three written; and what empties it) */
    for (int moved = 0; moved < 2; ++moved) {
        a.values[N].num = b.values[N].num = moved;
        CHECK(press(&a, 4) == PURE_OK && press(&b, 4) == PURE_OK && a.work == b.work && a.values[N].num == (moved ? 4 : 1) && b.values[N].num == a.values[N].num);
    }
    for (int high = 0; high < 2; ++high) {
        a.values[N].num = b.values[N].num = high ? 100 : 0;
        CHECK(press(&a, 5) == PURE_OK && press(&b, 5) == PURE_OK && a.work == b.work && a.values[N].num == (high ? 127 : 33) && b.values[N].num == a.values[N].num);
    }
    /* The copies: 1 + 3 held within xs's five, 0 + 3 within ys's two. Each of xs after one of ys and each of ys after
     * one of xs: the slot the copy goes to has the other list's number, left by the event before, until the copy's own
     * is written there. */
    static const uint8_t copies[] = {6, 7, 6, 7, 8, 7, 9};
    for (unsigned k = 0; k < LEN(copies); ++k) {
        a.values[N].num = b.values[N].num = 0;
        const double want = copies[k] == 7 ? 1 : 4;
        CHECK(press(&a, copies[k]) == PURE_OK && a.values[N].num == want);
        CHECK(press(&b, copies[k]) == PURE_OK && a.work == b.work && b.values[N].num == want);
    }
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    puts("{\"emitted_lists\":\"an index's list\"}");
}

/* What the emitted code does itself of lists and of values that lie in their slots: a list's local read (its 8 bytes
 * in a register), a copy of a value no register holds (PICK, SLIDE: the slot whole, of a list, a text, bytes, an index
 * with its list beside it), and LIST_BIND: the name's own list kept the first time in an event and the name noted, the
 * name reading the list given, that list shared by one more; where no list is given (0: an empty list's value) the
 * executor's step. Each handler on the emitted code and on the executor alone: the same result, fault and its place,
 * work, growth, what is spent and states, the answer written here, and after every event the names their own lists'
 * again; then the same under every work budget. Two names, so that one's first bind is not the other's. */
enum { BINDS_CASES = 11 };
static unsigned binds_build(O *code, H *handlers, FN *fns, int statement, unsigned times) {
    enum { N, IV, SAID, LEAVES, NODES, R_, Q_, NONE, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD, BF_ = PURE_OP_BYTES_FROM };
    unsigned count = 0;
#define P(...) (code[count++] = (O){__VA_ARGS__})
#define FILL() (P(C, 2, integer_bits(7)), P(LA, LEAVES, 0), P(C, 2, integer_bits(9)), P(LA, LEAVES, 0), P(C, 2, integer_bits(1)), P(LV, LEAVES, 0), \
                P(LA, NODES, 0), P(C, 2, integer_bits(11)), P(LA, LEAVES, 0), P(C, 2, integer_bits(2)), P(LV, LEAVES, 0), P(LA, NODES, 0))
#define KIDS(k) (P(C, 0, k), P(XAT, NODES, 0), P(IG, ITEM(NODES, 1), 0))
#define DIGIT(list) (P(L, N, 0), P(C, 0, 10), P(MUL, 0, 0), P(LC, list, 0), P(ADD, 0, 0), P(ST, N, 0))
    /* both(xs): xs bound to both names from its local; r.count + q.count */
    fns[0] = (FN){count, 10, 1, 1, {FN_LIST, FN_I64}, {0, 0}};
    P(LS_, LIST_LOCAL(0, 0), 0), P(LL_, LIST_LOCAL(0, 0), 0), P(BIND, R_, 0), P(LL_, LIST_LOCAL(0, 0), 0), P(BIND, Q_, 0);
    P(LC, R_, 0), P(LC, Q_, 0), P(ADD, 0, 0), P(IFROM, 0, 0), P(RET, 0, 0);
    /* first(xs): xs bound from where a call leaves its argument; r.count */
    fns[1] = (FN){count, 4, 1, 1, {FN_LIST, FN_I64}, {0, 0}};
    P(BIND, R_, 0), P(LC, R_, 0), P(IFROM, 0, 0), P(RET, 1, 0);
    if (statement >= 0) { /* one statement so many times over, for its code's length */
        handlers[0].event = 1, handlers[0].start = count;
        FILL(), KIDS(0), P(LS_, LIST_LOCAL(0, 0), 0);
        if (statement == 4) P(C, 0, 0), P(LS_, 3, 0), P(C, 0, 0), P(C, 0, 2), P(PURE_OP_LOOP, 2 | (6 * times) << 16, 0); /* (a loop has no value under it) */
        else P(TK, 1, 0);
        for (unsigned t = 0; t < times; ++t)
            switch (statement) {
            case 0: P(LL_, LIST_LOCAL(0, 0), 0), P(BIND, R_, 0); break;           /* r = xs */
            case 1: P(PICK, 0, 0), P(SLIDE, 1, 0); break;                         /* a text's copy in the text's place: slot 0 to 1, and back */
            case 2: P(L, N, 0), P(PICK, 1, 0), P(SLIDE, 2, 0); break;            /* the copy made over a number: slot 0 to 2, and back */
            case 3: P(PICK, 0, 0), P(PICK, 0, 0), P(SLIDE, 1, 0), P(SLIDE, 1, 0); break; /* slot 0 to 1, 1 to 2, and 2 to 1, 1 to 0 */
            default: P(LL_, LIST_LOCAL(0, 0), 0), P(BIND, R_, 0), P(LL_, 3, 0), P(LC, R_, 0), P(ADD, 0, 0), P(LS_, 3, 0); break; /* r = xs; t = t + r.count, in a loop */
            }
        if (statement == 4) P(TK, 1, 0);
        P(PURE_OP_TEXT_SET, SAID, 0);
        handlers[0].length = count - handlers[0].start;
        return count;
    }
    unsigned k = 0;
#define CASE() (k ? (void)(handlers[k - 1].length = count - handlers[k - 1].start) : (void)0, handlers[k].event = 2 * k + 1, handlers[k++].start = count)
    /* 0 bind: r = nodes[0].kids (2), r = nodes[1].kids (3), q = nodes[0].kids (2), and r as it was (3): each list
     * read from a cell by a step, so bound from its slot; r's first bind, r bound already, q's first */
    CASE(), FILL(), KIDS(0), P(BIND, R_, 0), DIGIT(R_), KIDS(1), P(BIND, R_, 0), DIGIT(R_), KIDS(0), P(BIND, Q_, 0), DIGIT(Q_), DIGIT(R_);
    /* 1 local: xs = nodes[1].kids; r = xs (3); ys = nodes[0].kids; ys and xs read, then r = xs (3), q = ys (2): two
     * lists in registers at once, the one read last bound first; under them i | i, an operation not yet made where
     * the binds are (it is made before a bind leaves its step to be written); i = (i | i) + 3 */
    CASE(), FILL(), KIDS(1), P(LS_, LIST_LOCAL(0, 0), 0), P(LL_, LIST_LOCAL(0, 0), 0), P(BIND, R_, 0), DIGIT(R_);
    KIDS(0), P(LS_, LIST_LOCAL(1, 0), 0), P(L, IV, 0), P(L, IV, 0), P(BITS, PURE_BITS_OR, 0), P(LL_, LIST_LOCAL(1, 0), 0), P(LL_, LIST_LOCAL(0, 0), 0);
    P(BIND, R_, 0), P(BIND, Q_, 0), P(C, 2, integer_bits(3)), P(IADD, 0, 0), P(ST, IV, 0), DIGIT(R_), DIGIT(Q_);
    /* 2 none: r = no list (its own: 0), the step's, which is r's first bind; r = nodes[0].kids (2), bound already;
     * r = no list (0); q = nodes[1].kids (3), q's first bind and the code's own; q = no list read from a local (0),
     * with i + 2 in a register under it around the step; i = that */
    CASE(), FILL(), P(LV, NONE, 0), P(BIND, R_, 0), DIGIT(R_), KIDS(0), P(BIND, R_, 0), DIGIT(R_), P(LV, NONE, 0), P(BIND, R_, 0), DIGIT(R_);
    KIDS(1), P(BIND, Q_, 0), DIGIT(Q_), P(LV, NONE, 0), P(LS_, LIST_LOCAL(0, 0), 0), P(L, IV, 0), P(C, 2, integer_bits(2)), P(IADD, 0, 0);
    P(LL_, LIST_LOCAL(0, 0), 0), P(BIND, Q_, 0), P(ST, IV, 0), DIGIT(Q_);
    /* 3 loop: xs = nodes[0].kids, ys = no list, t = 1; five times r = (i < 2 ? xs : ys), t = t * 10 + r.count + i;
     * n = t (123234). The loop keeps t and i in registers, around the bind and around its step (the rounds from the
     * third: no list); the list comes to the bind by two ways, in a register */
    CASE(), FILL(), KIDS(0), P(LS_, LIST_LOCAL(0, 0), 0), P(LV, NONE, 0), P(LS_, LIST_LOCAL(1, 0), 0), P(C, 0, 1), P(LS_, 3, 0);
    P(C, 0, 0), P(C, 0, 5), P(PURE_OP_LOOP, 2 | 16u << 16, 0);
    const unsigned other = count + 6, bound = count + 7;
    P(LL_, 2, 0), P(C, 0, 2), P(LT, 0, 0), P(JZ, other, 0), P(LL_, LIST_LOCAL(0, 0), 0), P(JMP, bound, 0), P(LL_, LIST_LOCAL(1, 0), 0);
    P(BIND, R_, 0), P(LL_, 3, 0), P(C, 0, 10), P(MUL, 0, 0), P(LC, R_, 0), P(ADD, 0, 0), P(LL_, 2, 0), P(ADD, 0, 0), P(LS_, 3, 0);
    P(LL_, 3, 0), P(ST, N, 0);
    /* 4 call: r = nodes[1].kids; i = both(nodes[0].kids) + first(nodes[1].kids) + first(no list); and r as it was (3):
     * a call's names are its own. first(no list) is r's own list in the call: 0 */
    CASE(), FILL(), KIDS(1), P(BIND, R_, 0), KIDS(0), P(CALL, 0, 0), KIDS(1), P(CALL, 1, 0), P(IADD, 0, 0), P(LV, NONE, 0), P(CALL, 1, 0), P(IADD, 0, 0);
    P(ST, IV, 0), DIGIT(R_);
    /* 5 copies: a list in its slot copied (PICK) and both bound (2, 2); one put in a number's place (SLIDE) at the
     * stack's first slot (3) and at its second (2); a copy made over a number, the two bound (3, 3); a copy from under a
     * number, bound, and the list under it (2, 2) */
    CASE(), FILL(), KIDS(0), P(PICK, 0, 0), P(BIND, R_, 0), P(BIND, Q_, 0), DIGIT(R_), DIGIT(Q_);
    P(L, N, 0), KIDS(1), P(SLIDE, 1, 0), P(BIND, R_, 0), DIGIT(R_);
    P(L, N, 0), P(L, N, 0), KIDS(0), P(SLIDE, 1, 0), P(BIND, Q_, 0), P(C, 0, 10), P(MUL, 0, 0), P(LC, Q_, 0), P(ADD, 0, 0), P(ST, N, 0);
    P(L, N, 0), KIDS(1), P(PICK, 0, 0), P(BIND, R_, 0), P(BIND, Q_, 0), P(C, 0, 10), P(MUL, 0, 0), P(LC, R_, 0), P(ADD, 0, 0);
    P(C, 0, 10), P(MUL, 0, 0), P(LC, Q_, 0), P(ADD, 0, 0), P(ST, N, 0);
    KIDS(0), P(L, N, 0), P(PICK, 1, 0), P(BIND, R_, 0), P(C, 0, 10), P(MUL, 0, 0), P(LC, R_, 0), P(ADD, 0, 0), P(ST, N, 0), P(BIND, Q_, 0), DIGIT(Q_);
    /* 6 texts: said = "x-" + ("abc" + "abc"), by a text's copy joined to it, a copy from under another text, and the
     * result put in the first's place; i = "abc"'s bytes at 0 and at 1, each read of a copy of the bytes; n = the
     * length of bytes put in a constant's place (3). Then "x-" over two numbers, copied and put back thirty times (the
     * register a copy between two slots that are not the first takes is let go each time) and put in the first
     * number's place, two slots down; n = n + its length (5) */
    CASE(), P(TK, 1, 0), P(PICK, 0, 0), P(CAT, 0, 0), P(TK, 0, 0), P(PICK, 1, 0), P(CAT, 0, 0), P(SLIDE, 1, 0), P(PURE_OP_TEXT_SET, SAID, 0);
    P(TK, 1, 0), P(BF_, 0, 0), P(PICK, 0, 0), P(C, 0, 0), P(BAT, 0, 0), P(PICK, 1, 0), P(C, 0, 1), P(BAT, 0, 0), P(IADD, 0, 0), P(SLIDE, 1, 0), P(ST, IV, 0);
    P(C, 0, 5), P(TK, 1, 0), P(BF_, 0, 0), P(SLIDE, 1, 0), P(PURE_OP_LEN, 0, 0), P(ST, N, 0);
    P(L, N, 0), P(L, N, 0), P(TK, 0, 0);
    for (unsigned t = 0; t < 30; ++t) P(PICK, 0, 0), P(SLIDE, 1, 0);
    P(SLIDE, 2, 0), P(BF_, 0, 0), P(PURE_OP_LEN, 0, 0), P(L, N, 0), P(ADD, 0, 0), P(ST, N, 0);
    /* 7, 8 index: the index of leaves' (of nodes') first item, a step's, so in its slot; a copy of it moved on by 5,
     * held within its list's three (two) items, put in the first's place; n = its position (2, 1). The copy's slot
     * holds its list beside it, as the slot copied did */
    for (unsigned list = LEAVES; list <= NODES; ++list)
        CASE(), FILL(), P(XF, list, 0), P(PICK, 0, 0), P(C, 0, 5), P(XM, list, 0), P(SLIDE, 1, 0), P(XN, list, 0), P(ST, N, 0);
    /* 9 shared: nodes[0].kids += 5 (the cell's own: 3); r = nodes[0].kids; nodes[0].kids += 8: r holds the list, so
     * the 8 goes to a copy and r reads 3 still; r = nodes[0].kids (4) */
    CASE(), FILL(), P(XF, NODES, 0), P(C, 2, integer_bits(5)), P(AIN, ITEM(NODES, 1), 0), KIDS(0), P(BIND, R_, 0);
    P(XF, NODES, 0), P(C, 2, integer_bits(8)), P(AIN, ITEM(NODES, 1), 0), DIGIT(R_), KIDS(0), P(BIND, R_, 0), DIGIT(R_);
    /* 10 full: a text under seven operations not yet made, i | i each, which hold every register the values have; a
     * copy of the text from under them: the register its slot's address takes is given up by the lowest of the seven,
     * made and written to its slot by way of the emitter's own register, before the other slot's address is put
     * there. said = the copy; i = the seven's sum; n = the text's length, the text put in a number's place */
    CASE(), P(L, N, 0), P(TK, 1, 0);
    for (unsigned t = 0; t < 7; ++t) P(L, IV, 0), P(L, IV, 0), P(BITS, PURE_BITS_OR, 0);
    P(PICK, 7, 0), P(PURE_OP_TEXT_SET, SAID, 0);
    for (unsigned t = 0; t < 6; ++t) P(IADD, 0, 0);
    P(ST, IV, 0), P(SLIDE, 1, 0), P(BF_, 0, 0), P(PURE_OP_LEN, 0, 0), P(ST, N, 0);
    handlers[k - 1].length = count - handlers[k - 1].start;
    if (k != BINDS_CASES) abort();
#undef CASE
#undef DIGIT
#undef KIDS
#undef FILL
#undef P
    return count;
}

static void emitted_binds(void) {
    enum { N, IV, SAID, LEAVES, NODES, R_, Q_, NONE };
    static const S nums[] = {{"n", 0}};
    static const RF leaf_fields[] = {{"v", 3, 0}};
    static const RF node_fields[] = {{"v", 3, 0}, {"kids", 4, 0}}; /* kids: a list of Leaf */
    static const R records[] = {{"Leaf", leaf_fields, 1}, {"Node", node_fields, 2}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"said", 1, 0}, {"let.leaves", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.nodes", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}, {"let.r", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 0},
                               {"let.q", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 0}, {"let.none", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const char *const constants[] = {"x-", "abc"};
    static const I inputs[BINDS_CASES] = {KEY("bind", "KeyA"), KEY("local", "KeyB"), KEY("none", "KeyC"), KEY("loop", "KeyD"), KEY("call", "KeyE"),
                                          KEY("copies", "KeyF"), KEY("texts", "KeyG"), KEY("index", "KeyH"), KEY("other", "KeyI"), KEY("shared", "KeyJ"),
                                          KEY("full", "KeyK")};
    /* What each leaves (n is 1 and i is 5 before each), and how many steps its emitted code calls: those of the
     * instructions that have no code of their own here (the filling's seven: five appends and two lists made values;
     * an item's read; a list made a value; an append into a field; a text's constant, its join, its store; bytes of
     * a text, a byte of them; an index's first, its move, its number), and of this test's own a bind of no list
     * alone. (The bytes' length is the code's own: a load from the slot.) */
    static const struct { double n; int64_t i; const char *said; unsigned steps; } wanted[BINDS_CASES] = {
        {12323, 5, "", 7 + 3}, {1332, 8, "", 7 + 2}, {102030, 7, "", 7 + 3 + 2 + 3}, {123234, 5, "", 7 + 2 + 3}, {13, 7, "", 7 + 3 + 1 + 1},
        {122323322, 5, "", 7 + 5}, {5, 'a' + 'b', "x-abcabc", 5 + 4 + 2 + 2}, {2, 5, "", 7 + 3}, {1, 5, "", 7 + 3}, {134, 5, "", 7 + 6},
        {3, 35, "abc", 3},
    };
    static O code[1024];
    H handlers[BINDS_CASES];
    FN fns[2];
    unsigned count = binds_build(code, handlers, fns, -1, 0);
    CHECK(count <= LEN(code));
    Spec spec = {nums, 1, inputs, BINDS_CASES, NULL, 0, handlers, BINDS_CASES, code, count, NULL, 0, others, LEN(others), constants, LEN(constants),
                 NULL, 0, records, 2, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, fns, 2, &module_a) != PURE_OK) { fprintf(stderr, "emitted binds: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, fns, 2, &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    CHECK(module_b.function_registers[0] == (UINT64_C(1) << R_ | UINT64_C(1) << Q_) && module_b.function_registers[1] == UINT64_C(1) << R_);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    const PureList *own[2][2] = {{a.lists[R_], a.lists[Q_]}, {b.lists[R_], b.lists[Q_]}};
    unsigned passed = 0;
    /* (the two of an index alternate, the emitted code first each time: the slot its copy goes to holds the other
     * list's number, left by the event before, until the copy's own is written there) */
    static const uint8_t order[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 7, 8, 9, 10, 2, 0};
    for (uint64_t budget = 0; budget <= 400; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (unsigned at = 0; at < LEN(order); ++at) {
            const unsigned k = order[at];
            a.values[N].num = b.values[N].num = 1, a.values[IV].i64 = b.values[IV].i64 = 5;
#ifdef PURE_STACK_TEST
            const uint64_t steps = pure_emit_steps;
#endif
            PureResult ra = press(&a, k);
#ifdef PURE_STACK_TEST
            const uint64_t stepped = pure_emit_steps - steps;
#endif
            PureResult rb = press(&b, k);
            bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown && a.spent == b.spent &&
                        a.values[IV].i64 == b.values[IV].i64 && !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N])) &&
                        !strcmp(state_text(&a, SAID), state_text(&b, SAID));
            bool right = budget || (rb == PURE_OK && b.values[N].num == wanted[k].n && b.values[IV].i64 == wanted[k].i &&
                                    (!*wanted[k].said || !strcmp(state_text(&b, SAID), wanted[k].said)));
            bool own_again = a.lists[R_] == own[0][0] && a.lists[Q_] == own[0][1] && b.lists[R_] == own[1][0] && b.lists[Q_] == own[1][1] &&
                             !a.bound_count && !b.bound_count && !a.unbound[R_] && !a.unbound[Q_] && !pure_list_count(a.lists[R_]) &&
                             !pure_list_count(a.lists[Q_]);
            if (!same || !right || !own_again) {
                fprintf(stderr, "emitted binds: case %u with %llu of work: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, n %.17g and %.17g "
                                "(wanted %.17g), i %lld and %lld (wanted %lld), said \"%s\" and \"%s\"; the names their own lists' again: %d\n",
                        k, (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, (unsigned long long)a.work,
                        (unsigned long long)b.work, a.values[N].num, b.values[N].num, wanted[k].n, (long long)a.values[IV].i64, (long long)b.values[IV].i64,
                        (long long)wanted[k].i, state_text(&a, SAID), state_text(&b, SAID), own_again);
                abort();
            }
#ifdef PURE_STACK_TEST
            if (made && !budget && stepped != wanted[k].steps) {
                fprintf(stderr, "emitted binds: case %u: %llu steps, not %u\n", k, (unsigned long long)stepped, wanted[k].steps);
                abort();
            }
#endif
            passed += budget && ra == PURE_OK;
        }
    }
    CHECK(passed > 400 && passed < 400 * LEN(order));
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    /* What it is for, counted in the code's length: a statement written five times over is four times its words longer.
     * `r = xs`: the local's read, 1; the bind, 24 (no list: 1; bound already: 3; its own list kept, 3, and the name
     * noted, 7; the name's read, 4; the list shared, 6); and out of the way the step where there is no list, 9 (in the
     * test builds 24 more: the stack held to the verifier's, and the registers overwritten where it comes back). A
     * text's copy and the copy put in its place: a slot's address and the slot's copy, 5 each; the same over a
     * number, with the number's read, 11; and where neither slot is the stack's first, a second address: of four
     * copies two, 22. In a loop that keeps t in a register, `r = xs; t = t + r.count`: the bind's 25; the count, 3; the
     * sum, made in t's register, 6, and its fault's exit, 3; and in the step's way the loop's two locals written and
     * read again, 4 (with t in memory its read and its write are 2, and the step's way has none: 48 in all, not 50). */
#ifdef PURE_STACK_TEST
    enum { STEP_WORDS = 9 + 24, STEP_WORK = 6 }; /* (and in a loop where the work left is a register's: the app's count written before a step, 2, and held to that after, 4) */
#else
    enum { STEP_WORDS = 9, STEP_WORK = 0 };
#endif
    static const unsigned statements[] = {25 + STEP_WORDS, 10, 11, 22, 25 + 3 + 6 + 3 + STEP_WORDS + 4 + STEP_WORK};
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    for (int f = 0; made && f < (int)LEN(statements); ++f) {
        size_t bytes[2];
        H one[1];
        for (unsigned times = 1; times <= 5; times += 4) {
            Spec lengths = spec;
            lengths.no = binds_build(code, one, fns, f, times), lengths.h = one, lengths.ni = lengths.nh = 1;
            if (load_functions(lengths, fns, 2, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted binds: statement %d: %s\n", f, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * statements[f] * sizeof(uint32_t)) {
            fprintf(stderr, "emitted binds: statement %d is %zu words of code a time, not %u\n", f, (bytes[1] - bytes[0]) / 16, statements[f]);
            abort();
        }
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_binds\":{\"cases\":%u,\"passed\":%u}}\n", (unsigned)BINDS_CASES, passed);
}

/* What the emitted code reads itself of the fields a handler's message gives, and of those a view's arguments give: a
 * number's and an i64's 8 bytes, a u32 and a bool's byte as numbers, each at its fixed place among the bytes given; at a
 * multiple of its size the load's own offset, elsewhere the address made first. Bytes are the step's, and so is any
 * field read in a fold's block (its code is made with no message known). Each handler on the emitted code and on the
 * executor alone over twelve messages (zeros of either sign, the least and the most numbers and i64s, a u32's every
 * bit): the same result, fault and its place, work, growth, what is spent and states, and the answer C computes here;
 * then the same under every work budget. The inputs are of two shapes in turn (a number first, an i64 first), so a
 * handler given the fields of the input beside its own reads another kind at another place; the view's arguments lie
 * elsewhere than the message does, hold other bytes and are of a third shape. */
enum { FIELDS_CASES = 5 };
static unsigned fields_build(O *code, H *handlers, V *views, int statement, unsigned times) {
    enum { N, X, Y, A, C_, IV, JV, OK_, NO_, ROWS, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD };
    enum { F_X, F_BIG, F_A, F_FLAG, F_Y, F_FAR, F_C, F_OFF, F_TAIL, G_BIG = 0, G_X = 1 }; /* (G: the second and fourth inputs', whose first two fields lie the other way round) */
    unsigned count = 0;
#define P(...) (code[count++] = (O){__VA_ARGS__})
    /* the view: q + p of its arguments, a u32 and then a number (at 4: no multiple of 8); as statement 8, p added so
     * many times */
    const unsigned adds = statement == 8 ? times : 1;
    views[0] = (V){"v", count, 1 + 2 * adds};
    P(FIELD, 0, 0);
    for (unsigned t = 0; t < adds; ++t) P(FIELD, 1, 0), P(ADD, 0, 0);
    if (statement >= 0) { /* one statement so many times over, for its code's length */
        handlers[0].event = 1, handlers[0].start = count;
        if (statement == 5 || statement == 6) P(C, 0, 0), P(LS_, 1, 0), P(C, 0, 0), P(C, 0, 2), P(PURE_OP_LOOP, 0 | ((statement == 5 ? 4 : 6) * times) << 16, 0);
        if (statement == 8) P(C, 0, 0), P(ST, N, 0); /* (the view's: the handler is nothing) */
        for (unsigned t = 0; t < times; ++t)
            switch (statement) {
            case 0: P(FIELD, F_X, 0), P(ST, X, 0); break;      /* x = m.x: a number at 0 */
            case 1: P(FIELD, F_Y, 0), P(ST, Y, 0); break;      /* y = m.y: a number at 21 */
            case 2: P(FIELD, F_A, 0), P(ST, A, 0); break;      /* a = m.a: a u32 at 16 */
            case 3: P(FIELD, F_C, 0), P(ST, C_, 0); break;     /* c = m.c: a u32 at 37 */
            case 4: P(FIELD, F_FLAG, 0), P(ST, OK_, 0); break; /* ok = m.flag: a bool at 20 */
            case 7: P(FIELD, F_BIG, 0), P(ST, IV, 0); break;   /* i = m.big: an i64 at 8 */
            case 8: break;
            case 5: P(LL_, 1, 0), P(FIELD, F_A, 0), P(ADD, 0, 0), P(LS_, 1, 0); break; /* t = t + m.a, in a loop */
            default: P(LL_, 1, 0), P(FIELD, F_TAIL, 0), P(FIELD, F_A, 0), P(SLIDE, 1, 0), P(ADD, 0, 0), P(LS_, 1, 0); break; /* the same with the bytes read and let go */
            }
        if (statement == 5 || statement == 6) P(LL_, 1, 0), P(ST, N, 0);
        handlers[0].length = count - handlers[0].start;
        return count;
    }
    unsigned k = 0;
#define CASE() (k ? (void)(handlers[k - 1].length = count - handlers[k - 1].start) : (void)0, handlers[k].event = 2 * k + 1, handlers[k++].start = count)
    /* 0 each: every fixed field read alone and stored */
    CASE(), P(FIELD, F_X, 0), P(ST, X, 0), P(FIELD, F_Y, 0), P(ST, Y, 0), P(FIELD, F_A, 0), P(ST, A, 0), P(FIELD, F_C, 0), P(ST, C_, 0);
    P(FIELD, F_BIG, 0), P(ST, IV, 0), P(FIELD, F_FAR, 0), P(ST, JV, 0), P(FIELD, F_FLAG, 0), P(ST, OK_, 0), P(FIELD, F_OFF, 0), P(ST, NO_, 0);
    /* 1 sum: n = x + y + a + c, the four in registers at once; i = big ^ far; c = a where off, then a = c where flag:
     * a bool's field is what a branch takes */
    CASE(), P(FIELD, G_X, 0), P(FIELD, F_Y, 0), P(FIELD, F_A, 0), P(FIELD, F_C, 0), P(ADD, 0, 0), P(ADD, 0, 0), P(ADD, 0, 0), P(ST, N, 0);
    P(FIELD, G_BIG, 0), P(FIELD, F_FAR, 0), P(BITS, PURE_BITS_XOR, 0), P(ST, IV, 0);
    const unsigned first = count + 4, second = count + 8;
    P(FIELD, F_OFF, 0), P(JZ, first, 0), P(FIELD, F_A, 0), P(ST, C_, 0);
    P(FIELD, F_FLAG, 0), P(JZ, second, 0), P(FIELD, F_C, 0), P(ST, A, 0);
    /* 2 loop: t = 0; five times t = t + a * i + y; n = t. The loop keeps t and i in registers: a field's read is no step */
    CASE(), P(C, 0, 0), P(LS_, 1, 0), P(C, 0, 0), P(C, 0, 5), P(PURE_OP_LOOP, 0 | 8u << 16, 0);
    P(LL_, 1, 0), P(FIELD, F_A, 0), P(LL_, 0, 0), P(MUL, 0, 0), P(ADD, 0, 0), P(FIELD, F_Y, 0), P(ADD, 0, 0), P(LS_, 1, 0);
    P(LL_, 1, 0), P(ST, N, 0);
    /* 3 tail: n = x + len(tail) + a and i = big ^ len(tail): the bytes are a step's, with a number's and an i64's field
     * in registers under it around the step */
    CASE(), P(FIELD, G_X, 0), P(FIELD, F_TAIL, 0), P(LEN_, 0, 0), P(ADD, 0, 0), P(FIELD, F_A, 0), P(ADD, 0, 0), P(ST, N, 0);
    P(FIELD, G_BIG, 0), P(FIELD, F_TAIL, 0), P(LEN_, 0, 0), P(IFROM, 0, 0), P(BITS, PURE_BITS_XOR, 0), P(ST, IV, 0);
    /* 4 fold: three rows made, and i = the sum of big over them as an integer (such a fold runs its block a row at a
     * time): a field read in a fold's block, whose code is made with no message known, so it is a step there (the
     * view's arguments, whose code is made last before it, have a number at 4 where the message has this i64 at 8) */
    CASE(), P(C, 2, integer_bits(7)), P(LA, ROWS, 0), P(C, 2, integer_bits(9)), P(LA, ROWS, 0), P(C, 2, integer_bits(1)), P(LA, ROWS, 0);
    P(FOLD, FOLDING(PURE_FOLD_SUM | PURE_FOLD_INTEGER, ROWS, 2), 0), P(FIELD, F_BIG, 0), P(C, 1, 1), P(ST, IV, 0);
    handlers[k - 1].length = count - handlers[k - 1].start;
    if (k != FIELDS_CASES) abort();
#undef CASE
#undef P
    return count;
}

static void emitted_fields(void) {
    enum { N, X, Y, A, C_, IV, JV, OK_, NO_, STATES };
    static const S nums[] = {{"n", 0}, {"x", 0}, {"y", 0}, {"a", 0}, {"c", 0}};
    static const RF row_fields[] = {{"v", 3, 0}};
    static const R records[] = {{"Row", row_fields, 1}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"j", PURE_STATE_I64, 0}, {"ok", PURE_STATE_BOOL, 0}, {"no", PURE_STATE_BOOL, 0},
                               {"let.rows", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const F put_fields[] = {{"x", PURE_FIELD_NUMBER}, {"big", PURE_FIELD_I64}, {"a", PURE_FIELD_U32}, {"flag", PURE_FIELD_BOOL},
                                   {"y", PURE_FIELD_NUMBER}, {"far", PURE_FIELD_I64}, {"c", PURE_FIELD_U32}, {"off", PURE_FIELD_BOOL},
                                   {"tail", PURE_FIELD_BYTES}};
    static const F alt_fields[] = {{"big", PURE_FIELD_I64}, {"x", PURE_FIELD_NUMBER}, {"a", PURE_FIELD_U32}, {"flag", PURE_FIELD_BOOL},
                                   {"y", PURE_FIELD_NUMBER}, {"far", PURE_FIELD_I64}, {"c", PURE_FIELD_U32}, {"off", PURE_FIELD_BOOL},
                                   {"tail", PURE_FIELD_BYTES}}; /* the i64 first: the input after or before is of another shape */
    static const F arg_fields[] = {{"q", PURE_FIELD_U32}, {"p", PURE_FIELD_NUMBER}};
    static const I inputs[] = {{"each", NULL, PURE_KIND_MESSAGE, put_fields, 9}, {"sum", NULL, PURE_KIND_MESSAGE, alt_fields, 9},
                               {"loop", NULL, PURE_KIND_MESSAGE, put_fields, 9}, {"tail", NULL, PURE_KIND_MESSAGE, alt_fields, 9},
                               {"fold", NULL, PURE_KIND_MESSAGE, put_fields, 9}, {"v.args", "0", PURE_KIND_ARGUMENTS, arg_fields, 2}};
    static const double numbers[] = {0.0, -0.0, 1.5, -2.25e10, 1.7976931348623157e308, 5e-324};
    static const int64_t wholes[] = {0, 1, -1, INT64_MIN, INT64_MAX, INT64_C(0x0123456789ABCDEF)};
    static const uint32_t smalls[] = {0, 1, 7, UINT32_MAX, UINT32_C(0x80000000)};
    static const char *const tails[] = {"", "abc", "0123456789"};
    static O code[256];
    H handlers[FIELDS_CASES];
    V views[1];
    unsigned count = fields_build(code, handlers, views, -1, 0);
    CHECK(count <= LEN(code));
    Spec spec = {nums, LEN(nums), inputs, LEN(inputs), views, 1, handlers, FIELDS_CASES, code, count, NULL, 0, others, LEN(others), NULL, 0,
                 NULL, 0, records, 1, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "emitted fields: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load(spec, &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    unsigned passed = 0;
    for (uint64_t budget = 0; budget <= 80; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (unsigned v = 0; v < 12; ++v) {
            const double x = numbers[v % 6], y = numbers[(v + 2) % 6];
            const int64_t big = wholes[(v + 1) % 6], far_ = wholes[(v + 3) % 6];
            const uint32_t small = smalls[v % 5], c = smalls[(v + 2) % 5];
            const bool flag = v & 1, off = v >> 1 & 1;
            const char *tail = tails[v % 3];
            const size_t length = strlen(tail);
            unsigned char payload[64], other[64], given[12];
            put_double(payload, x), put32(payload + 8, (uint32_t)(uint64_t)big), put32(payload + 12, (uint32_t)((uint64_t)big >> 32));
            put32(payload + 16, small), payload[20] = flag, put_double(payload + 21, y);
            put32(payload + 29, (uint32_t)(uint64_t)far_), put32(payload + 33, (uint32_t)((uint64_t)far_ >> 32)), put32(payload + 37, c);
            payload[41] = off, memcpy(payload + 42, tail, length);
            memcpy(other, payload, sizeof(other)), memcpy(other, payload + 8, 8), memcpy(other + 8, payload, 8); /* big, then x */
            for (unsigned k = 0; k < FIELDS_CASES; ++k) {
                for (PureApp *app = &a; app; app = app == &a ? &b : NULL) {
                    for (unsigned s = N; s <= C_; ++s) app->values[s].num = 3;
                    app->values[IV].i64 = app->values[JV].i64 = 4, app->values[OK_].num = app->values[NO_].num = 0;
                }
#ifdef PURE_STACK_TEST
                const uint64_t steps = pure_emit_steps;
#endif
                PureResult ra = pure_app_message(&a, k, (PureSpan){k & 1 ? other : payload, 42 + length});
#ifdef PURE_STACK_TEST
                const uint64_t stepped = pure_emit_steps - steps;
#endif
                PureResult rb = pure_app_message(&b, k, (PureSpan){k & 1 ? other : payload, 42 + length});
                bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown && a.spent == b.spent &&
                            !memcmp(a.values, b.values, STATES * sizeof(*a.values));
                double n = 3, sx = 3, sy = 3, sa = 3, sc = 3, ok = 0, no = 0;
                int64_t i = 4, j = 4;
                bool finite = true, over = false;
                if (k == 0) sx = x, sy = y, sa = small, sc = c, i = big, j = far_, ok = flag, no = off;
                else if (k == 1) {
                    n = x + (y + ((double)small + (double)c)), i = big ^ far_;
                    if (off) sc = small;
                    if (flag) sa = c;
                } else if (k == 2) {
                    double t = 0;
                    for (unsigned r = 0; r < 5; ++r) t = t + (double)small * r + y, finite = finite && isfinite(t);
                    n = t;
                } else if (k == 3) n = x + (double)length + small, i = big ^ (int64_t)length;
                else if (__builtin_mul_overflow(big, (int64_t)3, &i)) over = true;
                finite = finite && isfinite(n);
                bool right = budget || (over ? rb != PURE_OK && b.fault == PURE_FAULT_OVERFLOW : finite ? rb == PURE_OK && !memcmp(&b.values[N].num, &n, 8) && !memcmp(&b.values[X].num, &sx, 8) &&
                                                 !memcmp(&b.values[Y].num, &sy, 8) && b.values[A].num == sa && b.values[C_].num == sc &&
                                                 b.values[IV].i64 == i && b.values[JV].i64 == j && b.values[OK_].num == ok && b.values[NO_].num == no
                                               : rb != PURE_OK && b.fault == PURE_FAULT_NON_FINITE);
                if (!same || !right) {
                    fprintf(stderr, "emitted fields: case %u, message %u with %llu of work: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, "
                                    "n %.17g and %.17g (wanted %.17g), i %lld and %lld (wanted %lld)\n",
                            k, v, (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                            (unsigned long long)a.work, (unsigned long long)b.work, a.values[N].num, b.values[N].num, n,
                            (long long)a.values[IV].i64, (long long)b.values[IV].i64, (long long)i);
                    abort();
                }
#ifdef PURE_STACK_TEST
                /* the steps the emitted code calls: of the bytes' field (two where the bytes are read: their length
                 * is the code's own), and of the rows' appends, their fold and the field read in its block, a row a time */
                if (made && !budget && finite && !over && stepped != (k == 3 ? 2u : k == 4 ? 3u + 1u + 3u : 0u)) {
                    fprintf(stderr, "emitted fields: case %u: %llu steps\n", k, (unsigned long long)stepped);
                    abort();
                }
#endif
                passed += budget && ra == PURE_OK;
            }
            /* the view: its arguments' own bytes (the message's lie elsewhere and are others) */
            double va = -1, vb = -1;
            put32(given, c), put_double(given + 4, x);
            bool ga = pure_app_arguments(&a, 0, (PureSpan){given, 12}, NULL) == PURE_OK && pure_app_view(&a, 0, &va);
            bool gb = pure_app_arguments(&b, 0, (PureSpan){given, 12}, NULL) == PURE_OK && pure_app_view(&b, 0, &vb);
            const double sum = (double)c + x;
            if (ga != gb || memcmp(&va, &vb, 8) || (!budget && (!gb || memcmp(&vb, &sum, 8)))) {
                fprintf(stderr, "emitted fields: the view, message %u with %llu of work: %d and %d, %.17g and %.17g (wanted %.17g)\n", v,
                        (unsigned long long)budget, ga, gb, va, vb, sum);
                abort();
            }
        }
    }
    CHECK(passed > 80);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    /* What it is for, counted in the code's length: a statement written five times over is four times its words longer.
     * The bytes' address read from the app, 1; a number at 0, its load 1, and its store 1; a number at 21, its address
     * made first, 1 more; a u32 at 16, its load and its number 2; at 37, the address first; a bool's byte and its
     * number 2. And in a loop that keeps t in a register, `t = t + m.a`: the address 1, the u32 2, the sum made in t's
     * register 6 and its fault's exit 3 (were a field's read a step there, t would lie in memory: 2 more). The same
     * with the message's bytes read too and let go (their field is a step, so the loop keeps nothing: t's read 1 and
     * its store 1, the u32's 3, the sum 9, and the step's way). An i64 at 8: its load and its store, as a number's.
     * And in the view, `+ p` of its arguments' number at 4: the arguments' address 1, the number's made first 1, its
     * load 1, the sum 9. */
#ifdef PURE_STACK_TEST
    enum { STEP_WAY = 33 + 6 }; /* (the checking builds note the stack around a step, and in a loop where the work left is a register's hold the app's count to what it was) */
#else
    enum { STEP_WAY = 9 };
#endif
    static const unsigned statements[] = {3, 4, 4, 5, 4, 12, 14 + STEP_WAY, 3, 12};
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    for (int f = 0; made && f < (int)LEN(statements); ++f) {
        size_t bytes[2];
        H one[1];
        for (unsigned times = 1; times <= 5; times += 4) {
            Spec lengths = spec;
            lengths.no = fields_build(code, one, views, f, times), lengths.h = one, lengths.ni = LEN(inputs), lengths.nh = 1;
            if (load(lengths, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted fields: statement %d: %s\n", f, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * statements[f] * sizeof(uint32_t)) {
            fprintf(stderr, "emitted fields: statement %d is %zu words of code a time, not %u\n", f, (bytes[1] - bytes[0]) / 16, statements[f]);
            abort();
        }
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_fields\":{\"cases\":%u,\"passed\":%u}}\n", (unsigned)FIELDS_CASES, passed);
}

/* The bytes a name holds, in the emitted code (BYTES_LOAD, BYTE_AT, LEN, TEXT_BYTES): BYTES_LOAD makes no code and its
 * value waits; a byte is read and a length taken where the app has the held bytes (those it holds by reference, of the
 * message, of a view's arguments or of the module's constants, and those that are its own); and the value is made in
 * its slot, as the executor's BYTES_LOAD makes it, where a step takes the stack, a call or a return does, or a way goes
 * to a place other ways come to. Each handler on the emitted code and on the executor alone over 160 messages (bytes of
 * four lengths, 0 to 300; positions as numbers and as i64s on both sides of each length, negative, not whole, past an
 * i64): the same result, fault and its place, work, growth, what is spent and states, and the answer C computes here;
 * then the same under every work budget to 200 for twenty-three of them. */
enum { BYTES_CASES = 16, BYTES_STATEMENTS = 11 };
static unsigned bytes_build(O *code, H *handlers, V *views, FN *fns, int statement, unsigned times) {
    enum { N, X, IV, JV, F_P = 0, F_Q, F_FLAG, F_D, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD, LOOP_ = PURE_OP_LOOP,
           BF = PURE_OP_BYTES_FROM, TB = PURE_OP_TEXT_BYTES };
    unsigned count = 0;
#define P(...) (code[count++] = (O){__VA_ARGS__})
#define HELD_D(name) (P(FIELD, F_D, 0), P(HST, name, 0))                                     /* the message's bytes, by reference */
#define HELD_DD(name) (HELD_D(name), P(FIELD, F_D, 0), P(HST, (name) | PURE_HELD_APPEND, 0)) /* them twice: the app's own bytes */
#define HELD_K(name) (P(TK, 0, 0), P(BF, 0, 0), P(HST, name, 0))                             /* a constant's, by reference */
#define READS(name) (P(HLD, name, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, IV, 0), P(HLD, name, 0), P(LEN_, 0, 0), P(ST, N, 0), \
                     P(HLD, name, 0), P(FIELD, F_Q, 0), P(BAT, 1, 0), P(ST, JV, 0))           /* i = h[p]; n = len(h); j = h[q] */
    /* the view: v = num(h[q]) + len(h), h its arguments' bytes held by name */
    views[0].name = "v", views[0].start = count;
    P(FIELD, 1, 0), P(HST, 0, 0), P(HLD, 0, 0), P(FIELD, 0, 0), P(BAT, 1, 0), P(NFROM, 0, 0), P(HLD, 0, 0), P(LEN_, 0, 0), P(ADD, 0, 0);
    views[0].length = count - views[0].start;
    /* at(b, q): b[q], b held by the function's own name 0 */
    fns[0] = (FN){count, 6, 2, 1, {5, 3, 3}, {0}};
    P(LS_, I64_LOCAL(0), 0), P(HST, 0, 0), P(HLD, 0, 0), P(LL_, I64_LOCAL(0), 0), P(BAT, 1, 0), P(RET, 0, 0);
    /* twice(b): b + b, made in its name 0 and returned as that name's value waits */
    fns[1] = (FN){count, 5, 1, 1, {5, 5}, {0}};
    P(PICK, 0, 0), P(HST, 0, 0), P(HST, 0 | PURE_HELD_APPEND, 0), P(HLD, 0, 0), P(RET, 1, 0);
    /* least0(q): q < 0 ? 0 : q, of scalars alone: written in where it is called, its two ways meeting at its end */
    fns[2] = (FN){count, 9, 1, 1, {3, 3}, {0}};
    P(LS_, I64_LOCAL(0), 0), P(LL_, I64_LOCAL(0), 0), P(C, 2, integer_bits(0)), P(ICMP, PURE_LESS, 0), P(JZ, fns[2].start + 7, 0);
    P(C, 2, integer_bits(0)), P(RET, 2, 0), P(LL_, I64_LOCAL(0), 0), P(RET, 2, 0);
    /* own(q): q + len(h), h the function's own name 0, which is empty: no body written in where it is called (there
     * the name would be the caller's) */
    fns[3] = (FN){count, 7, 1, 1, {3, 3}, {0}};
    P(LS_, I64_LOCAL(0), 0), P(HLD, 0, 0), P(LEN_, 0, 0), P(IFROM, 0, 0), P(LL_, I64_LOCAL(0), 0), P(IADD, 0, 0), P(RET, 3, 0);
    if (statement >= 0) { /* one statement so many times over, for its code's length */
        handlers[0].event = 1, handlers[0].start = count;
        const bool i64s = statement == 5, loop = statement == 5 || statement == 6;
        static const uint8_t lengths[BYTES_STATEMENTS] = {4, 4, 3, 3, 3, 4, 4, 6, 4, 5, 5};
        if (loop) P(C, i64s ? 2 : 0, 0), P(C, i64s ? 2 : 0, i64s ? integer_bits(9) : 9), P(LOOP_, 0 | (i64s ? PURE_LOOP_INTEGER : 0) | (lengths[statement] * times) << 16, 0);
        for (unsigned t = 0; t < times; ++t)
            switch (statement) {
            case 0: P(HLD, 0, 0), P(FIELD, F_Q, 0), P(BAT, 1, 0), P(ST, IV, 0); break;                     /* i = h[m.q] */
            case 1: P(HLD, 0, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, IV, 0); break;                     /* i = h[m.p] */
            case 2: P(HLD, 0, 0), P(LEN_, 0, 0), P(ST, N, 0); break;                                       /* n = len(h) */
            case 3: P(HLD, 16, 0), P(TB, 0, 0), P(ST, N, 0); break;                                        /* n = bytes(t), t a text held */
            case 4: P(FIELD, F_D, 0), P(LEN_, 0, 0), P(ST, N, 0); break;                                   /* n = len(m.data): the bytes a step's, their length the code's */
            case 5: P(HLD, 0, 0), P(LL_, I64_LOCAL(1), 0), P(BAT, 1, 0), P(LS_, I64_LOCAL(1), 0); break;   /* y = h[y], in a loop that keeps y */
            case 6: P(HLD, 0, 0), P(LL_, 0, 0), P(BAT, 0, 0), P(LS_, I64_LOCAL(1), 0); break;              /* y = h[c], c the loop's number */
            case 7: P(HLD, 0, 0), P(FIELD, F_P, 0), P(C, 0, 3), P(MOD, 0, 0), P(BAT, 0, 0), P(ST, IV, 0); break; /* i = h[m.p mod 3]: h waits around the remainder's step */
            case 8: P(FIELD, F_P, 0), P(C, 0, 3), P(MOD, 0, 0), P(ST, N, 0); break;                        /* n = m.p mod 3 */
            case 9: P(HLD, 0, 0), P(FIELD, F_D, 0), P(LEN_, 0, 0), P(SLIDE, 1, 0), P(ST, N, 0); break;     /* statement 4 with h under it: made in its slot for the step */
            default: P(HLD, 0, 0), P(PICK, 0, 0), P(LEN_, 0, 0), P(SLIDE, 1, 0), P(ST, N, 0); break;       /* n = len(h) of a copy: a copy and what lies under it are no code */
            }
        handlers[0].length = count - handlers[0].start;
        return count;
    }
    unsigned k = 0;
#define CASE() (k ? (void)(handlers[k - 1].length = count - handlers[k - 1].start) : (void)0, handlers[k].event = 2 * k + 1, handlers[k++].start = count)
    /* 0 by reference: the message's bytes; 1 the app's own: them twice; 2 a constant's */
    CASE(), HELD_D(0), READS(0);
    CASE(), HELD_DD(2), READS(2);
    CASE(), HELD_K(3), READS(3);
    /* 3 lengths, of three names at once, no read that may fault; and a waiting value let go from under a number */
    CASE(), HELD_D(1), HELD_DD(14), HELD_K(15), P(HLD, 1, 0), P(LEN_, 0, 0), P(ST, N, 0), P(HLD, 14, 0), P(LEN_, 0, 0), P(ST, X, 0);
    P(HLD, 15, 0), P(LEN_, 0, 0), P(IFROM, 0, 0), P(ST, IV, 0), P(HLD, 15, 0), P(HLD, 1, 0), P(LEN_, 0, 0), P(SLIDE, 1, 0), P(IFROM, 0, 0), P(ST, JV, 0);
    /* 4 names: i = 2 * k[p] + len(m.data), k of name 15, the byte in its slot around the step that reads the message's
     * bytes and copied from there; j = d[q] of name 1 */
    CASE(), HELD_D(1), HELD_K(15), P(HLD, 15, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(FIELD, F_D, 0), P(LEN_, 0, 0), P(IFROM, 0, 0), P(PICK, 1, 0);
    P(IADD, 0, 0), P(IADD, 0, 0), P(ST, IV, 0), P(HLD, 1, 0), P(FIELD, F_Q, 0), P(BAT, 1, 0), P(ST, JV, 0);
    /* 5 copies: i = h[q] by copies of both with the two let go after (a reader's shape); j = h[p], h moved down over a
     * number; n = len of a copy, the one under it let go */
    CASE(), HELD_DD(0), P(HLD, 0, 0), P(FIELD, F_Q, 0), P(PICK, 1, 0), P(PICK, 1, 0), P(BAT, 1, 0), P(SLIDE, 2, 0), P(ST, IV, 0);
    P(C, 0, 7), P(HLD, 0, 0), P(SLIDE, 1, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, JV, 0);
    P(HLD, 0, 0), P(PICK, 0, 0), P(LEN_, 0, 0), P(SLIDE, 1, 0), P(ST, N, 0);
    /* 6 made for a step: the message's bytes read over the waiting value (a step), which is then in its slot, by
     * reference and the app's own: read there by the step, and copied whole */
    CASE(), HELD_D(0), HELD_DD(2), P(HLD, 0, 0), P(FIELD, F_D, 0), P(LEN_, 0, 0), P(ST, N, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, IV, 0);
    P(HLD, 2, 0), P(FIELD, F_D, 0), P(LEN_, 0, 0), P(ST, X, 0), P(PICK, 0, 0), P(FIELD, F_Q, 0), P(BAT, 1, 0), P(SLIDE, 1, 0), P(ST, JV, 0);
    /* 7 a store between the load and the read: the value is the one loaded (by reference: the message's, where the
     * name holds a constant's after; its own: as long as it was, where the name holds more after) */
    CASE(), HELD_D(0), P(HLD, 0, 0), P(TK, 0, 0), P(BF, 0, 0), P(HST, 0, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, IV, 0), P(HLD, 0, 0), P(LEN_, 0, 0), P(ST, N, 0);
    HELD_DD(2), P(HLD, 2, 0), P(FIELD, F_D, 0), P(HST, 2 | PURE_HELD_APPEND, 0), P(FIELD, F_Q, 0), P(BAT, 1, 0), P(ST, JV, 0), P(HLD, 2, 0), P(LEN_, 0, 0), P(ST, X, 0);
    /* 8 ways meet: a waiting value and another name's; a waiting value and bytes in a slot, either way round; a
     * waiting value under a place two ways bring a position to */
    CASE(), HELD_D(0), HELD_K(1);
    unsigned at = count; /* i = (flag ? h0 : h1)[p] */
    P(FIELD, F_FLAG, 0), P(JZ, at + 4, 0), P(HLD, 0, 0), P(JMP, at + 5, 0), P(HLD, 1, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, IV, 0);
    at = count; /* j = (flag ? h0 : bytes of a constant)[q] */
    P(FIELD, F_FLAG, 0), P(JZ, at + 4, 0), P(HLD, 0, 0), P(JMP, at + 6, 0), P(TK, 0, 0), P(BF, 0, 0), P(FIELD, F_Q, 0), P(BAT, 1, 0), P(ST, JV, 0);
    at = count; /* n = len(flag ? bytes of a constant : h0) */
    P(FIELD, F_FLAG, 0), P(JZ, at + 5, 0), P(TK, 0, 0), P(BF, 0, 0), P(JMP, at + 6, 0), P(HLD, 0, 0), P(LEN_, 0, 0), P(ST, N, 0);
    at = count; /* x = h1[flag ? 1 : 2] */
    P(HLD, 1, 0), P(FIELD, F_FLAG, 0), P(JZ, at + 5, 0), P(C, 0, 1), P(JMP, at + 6, 0), P(C, 0, 2), P(BAT, 0, 0), P(NFROM, 0, 0), P(ST, X, 0);
    /* 9 a stencil's other way: i = h[p mod 3], h waiting under the remainder, whose pair is the step's where p is not
     * whole or too large */
    CASE(), HELD_DD(0), P(HLD, 0, 0), P(FIELD, F_P, 0), P(C, 0, 3), P(MOD, 0, 0), P(BAT, 0, 0), P(ST, IV, 0), P(HLD, 0, 0), P(LEN_, 0, 0), P(ST, N, 0);
    /* 10 loops that keep their locals in registers: n = the bytes' sum by a number's position; i = their fold by an
     * i64's, an operation waiting as the byte is read; j = y after five rounds of y = h[y], the result in its
     * position's register */
    CASE(), HELD_DD(0), P(C, 0, 0), P(LS_, 1, 0), P(C, 0, 0), P(HLD, 0, 0), P(LEN_, 0, 0), P(LOOP_, 0 | 7u << 16, 0);
    P(LL_, 1, 0), P(HLD, 0, 0), P(LL_, 0, 0), P(BAT, 0, 0), P(NFROM, 0, 0), P(ADD, 0, 0), P(LS_, 1, 0), P(LL_, 1, 0), P(ST, N, 0);
    P(C, 2, integer_bits(0)), P(LS_, I64_LOCAL(3), 0), P(C, 2, integer_bits(0)), P(HLD, 0, 0), P(LEN_, 0, 0), P(IFROM, 0, 0), P(LOOP_, 2 | PURE_LOOP_INTEGER | 10u << 16, 0);
    P(LL_, I64_LOCAL(3), 0), P(C, 2, integer_bits(3)), P(IMUL, 0, 0), P(HLD, 0, 0), P(LL_, I64_LOCAL(2), 0), P(BAT, 1, 0), P(IADD, 0, 0);
    P(C, 2, integer_bits(0xFFFFFF)), P(BITS, PURE_BITS_AND, 0), P(LS_, I64_LOCAL(3), 0), P(LL_, I64_LOCAL(3), 0), P(ST, IV, 0);
    P(FIELD, F_Q, 0), P(LS_, I64_LOCAL(5), 0), P(C, 2, integer_bits(0)), P(C, 2, integer_bits(5)), P(LOOP_, 4 | PURE_LOOP_INTEGER | 4u << 16, 0);
    P(HLD, 0, 0), P(LL_, I64_LOCAL(5), 0), P(BAT, 1, 0), P(LS_, I64_LOCAL(5), 0), P(LL_, I64_LOCAL(5), 0), P(ST, JV, 0);
    /* 11 a function's own code: a waiting value is a call's argument (made in its slot for it), read there by the
     * function's own name; and a function returns its name's value as it waits */
    CASE(), HELD_D(5), P(HLD, 5, 0), P(FIELD, F_Q, 0), P(CALL, 0, 0), P(ST, IV, 0), P(HLD, 5, 0), P(CALL, 1, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, JV, 0);
    P(HLD, 5, 0), P(CALL, 1, 0), P(LEN_, 0, 0), P(ST, N, 0);
    /* 12 a waiting value under a body written in, across the place its two ways meet; and a function that reads its own
     * name 0, empty, where the handler's name 0 holds bytes */
    CASE(), HELD_DD(0), P(HLD, 0, 0), P(FIELD, F_Q, 0), P(CALL, 2, 0), P(BAT, 1, 0), P(ST, IV, 0), P(FIELD, F_Q, 0), P(CALL, 3, 0), P(ST, JV, 0);
    /* 13 texts held (names from 16): their bytes counted, by reference and the app's own, of the last name; and one
     * made in its slot for a step */
    CASE(), P(TK, 1, 0), P(HST, 16, 0), P(HLD, 16, 0), P(TB, 0, 0), P(ST, N, 0);
    P(TK, 1, 0), P(HST, 17, 0), P(TK, 0, 0), P(HST, 17 | PURE_HELD_APPEND, 0), P(HLD, 17, 0), P(TB, 0, 0), P(ST, X, 0);
    P(TK, 0, 0), P(HST, 31, 0), P(HLD, 31, 0), P(TB, 0, 0), P(IFROM, 0, 0), P(ST, JV, 0);
    P(HLD, 16, 0), P(BF, 0, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(ST, IV, 0);
    /* 14 the length of bytes in a slot: the message's, a constant's, a text's */
    CASE(), P(FIELD, F_D, 0), P(LEN_, 0, 0), P(ST, N, 0), P(TK, 0, 0), P(BF, 0, 0), P(LEN_, 0, 0), P(ST, X, 0), P(TK, 1, 0), P(TB, 0, 0), P(IFROM, 0, 0), P(ST, IV, 0);
    /* 15 deep in the stack: thirty numbers under a waiting value, which is made at its slot for a step with a copy
     * of it two slots on, the copy read by the step; and read as it waits there */
    CASE(), HELD_DD(9);
    for (unsigned t = 0; t < 30; ++t) P(C, 0, 1);
    P(HLD, 9, 0), P(FIELD, F_Q, 0), P(PICK, 1, 0), P(FIELD, F_D, 0), P(LEN_, 0, 0), P(ST, N, 0), P(PICK, 1, 0), P(BAT, 1, 0), P(SLIDE, 32, 0), P(ST, IV, 0);
    for (unsigned t = 0; t < 30; ++t) P(C, 0, 1);
    P(HLD, 9, 0), P(FIELD, F_P, 0), P(BAT, 0, 0), P(SLIDE, 30, 0), P(ST, JV, 0);
    handlers[k - 1].length = count - handlers[k - 1].start;
    if (k != BYTES_CASES) abort();
#undef CASE
#undef READS
#undef HELD_K
#undef HELD_DD
#undef HELD_D
#undef P
    return count;
}

/* What a handler of bytes_build leaves, as C says it: false where a position it reads is none of its value's (the
 * fault). d: the message's bytes; dd: them twice. */
static bool bytes_wanted(unsigned k, double p, int64_t q, bool flag, const unsigned char *d, size_t length, double *n, double *x, int64_t *i, int64_t *j) {
    static const unsigned char fox[] = "The quick brown fox", jumps[] = "jumps";
    enum { FOX = 19, JUMPS = 5 };
    static unsigned char dd[600];
    const size_t twice = 2 * length;
    if (twice > sizeof(dd)) abort();
    if (length) memcpy(dd, d, length), memcpy(dd + length, d, length);
#define BY_NUM(bytes, size, at) ((at) >= 0 && (at) < (double)(size) && (at) == floor(at) ? (int)(bytes)[(size_t)(at)] : -1)
#define BY_I64(bytes, size, at) ((at) >= 0 && (uint64_t)(at) < (uint64_t)(size) ? (int)(bytes)[(size_t)(at)] : -1)
    int a = 0, b = 0;
    switch (k) {
    case 0: a = BY_NUM(d, length, p), b = BY_I64(d, length, q), *i = a, *j = b, *n = (double)length; break;
    case 1: a = BY_NUM(dd, twice, p), b = BY_I64(dd, twice, q), *i = a, *j = b, *n = (double)twice; break;
    case 2: a = BY_NUM(fox, FOX, p), b = BY_I64(fox, FOX, q), *i = a, *j = b, *n = FOX; break;
    case 3: *n = (double)length, *x = (double)twice, *i = FOX, *j = (int64_t)length; break;
    case 4: a = BY_NUM(fox, FOX, p), b = BY_I64(d, length, q), *i = 2 * a + (int64_t)length, *j = b; break;
    case 5: a = BY_I64(dd, twice, q), b = BY_NUM(dd, twice, p), *i = a, *j = b, *n = (double)twice; break;
    case 6: a = BY_NUM(d, length, p), b = BY_I64(dd, twice, q), *i = a, *j = b, *n = *x = (double)length; break;
    case 7: a = BY_NUM(d, length, p), b = BY_I64(dd, twice, q), *i = a, *j = b, *n = FOX, *x = (double)(3 * length); break;
    case 8:
        a = flag ? BY_NUM(d, length, p) : BY_NUM(fox, FOX, p), b = flag ? BY_I64(d, length, q) : BY_I64(fox, FOX, q);
        *i = a, *j = b, *n = flag ? FOX : (double)length, *x = fox[flag ? 1 : 2];
        break;
    case 9: {
        const double r = pure_number_modulo(p, 3);
        a = BY_NUM(dd, twice, r), *i = a, *n = (double)twice;
        break;
    }
    case 10: {
        double sum = 0;
        int64_t fold = 0, y = q;
        for (size_t at = 0; at < twice; ++at) sum += dd[at], fold = (fold * 3 + dd[at]) & 0xFFFFFF;
        for (unsigned round = 0; round < 5 && b >= 0; ++round) b = BY_I64(dd, twice, y), y = b;
        *n = sum, *i = fold, *j = y;
        break;
    }
    case 11: a = BY_I64(d, length, q), b = BY_NUM(dd, twice, p), *i = a, *j = b, *n = (double)twice; break;
    case 12: { const int64_t at = q < 0 ? 0 : q; a = BY_I64(dd, twice, at), *i = a, *j = q; break; }
    case 13: a = BY_NUM(jumps, JUMPS, p), *i = a, *n = JUMPS, *x = JUMPS + FOX, *j = FOX; break;
    case 14: *n = (double)length, *x = FOX, *i = JUMPS; break;
    default: a = BY_I64(dd, twice, q), b = BY_NUM(dd, twice, p), *i = a, *j = b, *n = (double)length; break;
    }
#undef BY_NUM
#undef BY_I64
    return a >= 0 && b >= 0;
}

static void emitted_bytes(void) {
    enum { N, X, IV, JV, STATES };
    static const S nums[] = {{"n", 0}, {"x", 0}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"j", PURE_STATE_I64, 0}};
    static const char *const constants[] = {"The quick brown fox", "jumps"};
    static const F put_fields[] = {{"p", PURE_FIELD_NUMBER}, {"q", PURE_FIELD_I64}, {"flag", PURE_FIELD_BOOL}, {"data", PURE_FIELD_BYTES}};
    static const F arg_fields[] = {{"q", PURE_FIELD_I64}, {"data", PURE_FIELD_BYTES}};
    static const char *const names[BYTES_CASES] = {"b0", "b1", "b2", "b3", "b4", "b5", "b6", "b7", "b8", "b9", "b10", "b11", "b12", "b13", "b14", "b15"};
    static const double ps[] = {0.0, -0.0, 1, 2, 4, 5, 9, 10, 18, 19, 20, 39, 40, 299, 599, 600, -1, 0.5, 1e300, 4294967296.0};
    static const int64_t qs[] = {0, 1, 2, 4, 5, 9, 10, 11, 18, 19, 20, 39, 40, 299, 599, 600, -1, INT64_MAX, INT64_MIN, INT64_C(1) << 32};
    /* twenty bytes that are positions among forty (but two, past any): y = h[y] goes on, or leaves the bytes */
    static const unsigned char walk[20] = {3, 7, 1, 19, 0, 12, 5, 2, 9, 4, 18, 255, 128, 6, 11, 8, 10, 13, 14, 15};
    static unsigned char long_[300];
    for (unsigned at = 0; at < sizeof(long_); ++at) long_[at] = (unsigned char)(at * 7 + 3);
    const struct { const unsigned char *bytes; size_t length; } datas[] = {{(const unsigned char *)"", 0}, {(const unsigned char *)"abcde", 5}, {walk, 20}, {long_, 300}};
    I inputs[BYTES_CASES + 1];
    for (unsigned k = 0; k < BYTES_CASES; ++k) inputs[k] = (I){names[k], NULL, PURE_KIND_MESSAGE, put_fields, 4};
    inputs[BYTES_CASES] = (I){"v.args", "0", PURE_KIND_ARGUMENTS, arg_fields, 2};
    static O code[640];
    H handlers[BYTES_CASES];
    V views[1];
    FN fns[4];
    unsigned count = bytes_build(code, handlers, views, fns, -1, 0);
    CHECK(count <= LEN(code));
    Spec spec = {nums, LEN(nums), inputs, BYTES_CASES + 1, views, 1, handlers, BYTES_CASES, code, count, NULL, 0, others, LEN(others),
                 constants, LEN(constants), NULL, 0, NULL, 0, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, fns, LEN(fns), &module_a) != PURE_OK) { fprintf(stderr, "emitted bytes: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, fns, LEN(fns), &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    unsigned passed = 0, faults = 0, plain = 0, read[BYTES_CASES] = {0}, least = ~0u;
    for (uint64_t budget = 0; budget <= 200; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (unsigned v = 0; v < 160; v += budget ? 7 : 1) {
            const unsigned which = v % 4, at = v / 4 % 20, turn = v / 80;
            const double p = ps[turn ? (at * 3 + 1) % 20 : at];
            const int64_t q = qs[turn ? at : (at * 7 + which * 3) % 20];
            const bool flag = (at + which + turn) & 1;
            const unsigned char *d = datas[which].bytes;
            const size_t length = datas[which].length;
            unsigned char payload[17 + 300], given[8 + 300];
            put_double(payload, p), put32(payload + 8, (uint32_t)(uint64_t)q), put32(payload + 12, (uint32_t)((uint64_t)q >> 32)), payload[16] = flag;
            if (length) memcpy(payload + 17, d, length);
            for (unsigned k = 0; k < BYTES_CASES; ++k) {
                for (PureApp *app = &a; app; app = app == &a ? &b : NULL)
                    app->values[N].num = app->values[X].num = 3, app->values[IV].i64 = app->values[JV].i64 = 4;
#ifdef PURE_STACK_TEST
                const uint64_t steps = pure_emit_steps;
#endif
                PureResult ra = pure_app_message(&a, k, (PureSpan){payload, 17 + length});
#ifdef PURE_STACK_TEST
                const uint64_t stepped = pure_emit_steps - steps;
#endif
                PureResult rb = pure_app_message(&b, k, (PureSpan){payload, 17 + length});
                bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown && a.spent == b.spent &&
                            !memcmp(a.values, b.values, STATES * sizeof(*a.values));
                double n = 3, x = 3;
                int64_t i = 4, j = 4;
                const bool reads = bytes_wanted(k, p, q, flag, d, length, &n, &x, &i, &j);
                bool right = budget || (reads ? rb == PURE_OK && b.values[N].num == n && b.values[X].num == x && b.values[IV].i64 == i && b.values[JV].i64 == j
                                              : rb != PURE_OK && b.fault == PURE_FAULT_LIMIT);
                if (!same || !right) {
                    fprintf(stderr, "emitted bytes: case %u, message %u with %llu of work: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, "
                                    "n %.17g and %.17g (wanted %.17g), x %.17g and %.17g (%.17g), i %lld and %lld (%lld), j %lld and %lld (%lld)%s\n",
                            k, v, (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                            (unsigned long long)a.work, (unsigned long long)b.work, a.values[N].num, b.values[N].num, n, a.values[X].num, b.values[X].num, x,
                            (long long)a.values[IV].i64, (long long)b.values[IV].i64, (long long)i, (long long)a.values[JV].i64, (long long)b.values[JV].i64,
                            (long long)j, reads ? "" : " (wanted a fault)");
                    abort();
                }
#ifdef PURE_STACK_TEST
                /* The steps the emitted code calls: those that bring bytes to a slot or hold them by name (a field of
                 * bytes, a text's constant, its bytes, BYTES_STORE), and a read of bytes in a slot. None for a read of
                 * a value that waits, its length, a copy or a move of it; in 9 the remainder's, where its pair is no
                 * two wholes below 2^53; in 8 as many on either way; in 11 the two functions' own (a call and a return
                 * are no steps); in 12 the read after the body written in, whose ways meet with the value in its slot. */
                static const uint8_t wanted[BYTES_CASES] = {2, 4, 3, 9, 6, 4, 10, 13, 10, 4, 4, 8, 5, 10, 4, 6};
                const unsigned slow = k == 9 && !(fabs(p) < 0x1p53 && p == floor(p));
                if (made && !budget && reads && stepped != wanted[k] + slow) {
                    fprintf(stderr, "emitted bytes: case %u, message %u: %llu steps, not %u\n", k, v, (unsigned long long)stepped, wanted[k] + slow);
                    abort();
                }
#endif
                passed += budget && ra == PURE_OK, faults += !budget && !reads, plain += !budget, read[k] += !budget && reads;
            }
            /* the view: its arguments' bytes (the message's lie elsewhere), held by reference */
            double va = -1, vb = -1;
            put32(given, (uint32_t)(uint64_t)q), put32(given + 4, (uint32_t)((uint64_t)q >> 32));
            for (size_t r = 0; r < length; ++r) given[8 + r] = (unsigned char)(d[length - 1 - r] ^ 0x55); /* (others than the message's) */
            bool ga = pure_app_arguments(&a, 0, (PureSpan){given, 8 + length}, NULL) == PURE_OK && pure_app_view(&a, 0, &va);
            bool gb = pure_app_arguments(&b, 0, (PureSpan){given, 8 + length}, NULL) == PURE_OK && pure_app_view(&b, 0, &vb);
            const bool within = q >= 0 && (uint64_t)q < length;
            const double value = within ? (double)given[8 + q] + (double)length : -1;
            if (ga != gb || memcmp(&va, &vb, 8) || (!budget && (gb != within || (within && vb != value)))) {
                fprintf(stderr, "emitted bytes: the view, message %u with %llu of work: %d and %d, %.17g and %.17g (wanted %.17g)\n", v,
                        (unsigned long long)budget, ga, gb, va, vb, value);
                abort();
            }
        }
    }
    for (unsigned k = 0; k < BYTES_CASES; ++k) least = read[k] < least ? read[k] : least; /* (the messages each handler reads through, with no fault) */
    CHECK(passed > 2000 && faults > 400 && least >= 16);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    /* What it is for, counted in the code's length: a statement written five times over is four times its words longer.
     * `i = h[m.q]`: the field's address and its load 2, the held value's address 1, the read 22 (the position held to
     * the length, the bytes found by how they are held, the byte), its fault's exit 3, the store 1; by a number 32 for
     * 22. A length: its load, its number, the store. `n = len(m.data)`: the field's step, then those 3. In a loop that
     * keeps y, `y = h[y]`: the address, the read with its result in the position's register and the exit, no more; by
     * the loop's number, 27: the verifier noted that number whole, the loop keeps it as its integer, and the read is as
     * by an i64 (as a number's it was 37). `i = h[m.p mod 3]` is `n = m.p mod 3` and 36, the address, the read
     * and its exit: the remainder's other way writes nothing for the value that waits under it. `n = len(m.data)` with
     * h under it is 18 more: h made in its slot for the step (its name 1, the value 17). And the length of a copy of
     * h with h let go after is a length's 3: the copy and the move are no code. */
#ifdef PURE_STACK_TEST
    enum { STEP_NOTED = 24 }; /* (the checking builds note the stack around a step) */
#else
    enum { STEP_NOTED = 0 };
#endif
    static const unsigned statements[BYTES_STATEMENTS] = {29, 39, 3, 3, 10 + STEP_NOTED, 26, 27, 91 + STEP_NOTED, 55 + STEP_NOTED, 28 + STEP_NOTED, 3};
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    unsigned words[BYTES_STATEMENTS] = {0};
    bool as_said = true;
    for (int f = 0; made && f < BYTES_STATEMENTS; ++f) {
        size_t bytes[2];
        H one[1];
        for (unsigned times = 1; times <= 5; times += 4) {
            Spec lengths = spec;
            lengths.no = bytes_build(code, one, views, fns, f, times), lengths.h = one, lengths.nh = 1;
            if (load_functions(lengths, fns, LEN(fns), &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted bytes: statement %d: %s\n", f, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        words[f] = (unsigned)((bytes[1] - bytes[0]) / 16);
        as_said = as_said && (bytes[1] - bytes[0]) % 16 == 0 && words[f] == statements[f];
    }
    if (!as_said) {
        fprintf(stderr, "emitted bytes: the statements are");
        for (int f = 0; f < BYTES_STATEMENTS; ++f) fprintf(stderr, " %u", words[f]);
        fprintf(stderr, " words of code a time\n");
        abort();
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_bytes\":{\"cases\":%u,\"events\":%u,\"faults\":%u,\"least\":%u,\"passed\":%u}}\n", (unsigned)BYTES_CASES, plain, faults, least, passed);
}

/* A count's rounds in the emitted code (its own code, core/module-emit.c) put the event's arena back where the loop
 * began, as the executor's do: 20,000 rounds that each make a text leave the arena no larger than one round needs. */
static void emitted_rounds(void) {
    static const S nums[] = {{"n", 0}};
    enum { SAID = 1, LS_ = PURE_OP_LOCAL_STORE, LL_ = PURE_OP_LOCAL_LOAD, LOOP_ = PURE_OP_LOOP };
    static const T others[] = {{"said", 1, 0}};
    static const char *const constants[] = {""};
    static const I inputs[] = {KEY("count", "KeyC")};
    const O code[] = {IC(0), IC(20000), {LOOP_, 0 | PURE_LOOP_INTEGER | 3u << 16, 0}, {LL_, I64_LOCAL(0), 0}, {NTX, 2, 0},
                      {PURE_OP_TEXT_SET, SAID, 0}};
    static const H handlers[] = {{1, 0, 6}};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, handlers, 1, code, LEN(code), NULL, 0, others, 1, constants, 1, NULL, 0, NULL, 0, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "emitted rounds: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load(spec, &module_b) == PURE_OK && !module_b.jit);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    CHECK(press(&a, 0) == PURE_OK && press(&b, 0) == PURE_OK && a.work == b.work && !strcmp(state_text(&a, SAID), "19999") &&
          !strcmp(state_text(&b, SAID), "19999"));
    CHECK(a.arena.capacity == b.arena.capacity && a.arena.capacity <= 4096);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    puts("{\"emitted_rounds\":\"the arena\"}");
}

/* What sha256-like work asks of the emitted code (core/module-emit.c), against the executor: a loop's locals kept in
 * registers through its block (read with no code, written where the block is left, around a step and around a stencil's
 * step; not a list's local; not in a block that walks, loops or calls), a result made in the
 * register of the local it is stored to (not over a value the stack still holds of that local, nor by a stencil's body
 * that writes its result before it has read that operand), and i64 operations that wait to be made within another's
 * stencil (made first where a local they read is written, where a buffer's stencil may leave a step, and where there
 * are more of them than registers). Each handler both ways: the same result, fault, place, work and states, under
 * every work budget too; the answers are the ones computed here. And what it is for is counted: a read of a kept local,
 * a store in place and the second of two operations are no words of code. */
static int64_t waiting_ops(int64_t a, int64_t b, int64_t c, int64_t acc) {
    acc ^= ((a >> 3) | b) & 0xFFFFFFFF;
    acc ^= ~a & b;
    acc ^= (a & 0xFFFFFFFF) ^ (b & 0xFFFFFFFF);
    acc ^= (a >> 5) + 7;
    acc ^= (a & 0xFF) * (b & 0xFFFF);
    acc ^= (a | b) & (c >> 2);
    acc ^= ~(a ^ b);
    acc ^= (a >> 3) + 5000;
    acc ^= (a & c) | (b ^ c);
    acc ^= (c >> 9) - (a >> 4);
    acc ^= (a & 0xFFFF) - 100;
    return acc;
}

enum { LOCALS_N, LOCALS_I, LOCALS_LIST, LOCALS_CASES = 21 };
#define LOCALS_A INT64_C(0x123456789A)
#define LOCALS_B (-INT64_C(0x0FEDCBA987))
#define LOCALS_C INT64_C(0x7777777777)
static O locals_code[1280];
static H locals_handlers[LOCALS_CASES];
static I locals_inputs[LOCALS_CASES];
static char locals_names[LOCALS_CASES][8], locals_keys[LOCALS_CASES][8];
#define P(...) (code[count++] = (O){__VA_ARGS__})
#define PI(v) (code[count++] = IC(v))
#define LL(slot) P(PURE_OP_LOCAL_LOAD, I64_LOCAL(slot), 0)
#define LS(slot) P(PURE_OP_LOCAL_STORE, I64_LOCAL(slot), 0)
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define BIT(how) P(BITS, (how), 0)
#define BEGIN() (snprintf(locals_names[cases], 8, "c%u", cases), snprintf(locals_keys[cases], 8, "Key%c", 'A' + (int)cases), \
                 locals_inputs[cases] = (I){locals_names[cases], locals_keys[cases], 0, NULL, 0}, locals_handlers[cases] = (H){2 * cases + 1, count, 0})
#define END() (locals_handlers[cases].length = count - locals_handlers[cases].start, ++cases)
#define LOOP(slot, flags) (opened[depth++] = count, P(PURE_OP_LOOP, (slot) | (flags), 0))
#define WALK(list) (opened[depth++] = count, P(PURE_OP_EACH, WALKING(list, 0), 0))
#define CLOSE() (--depth, code[opened[depth]].arg |= (count - opened[depth] - 1) << 16)
#define FILL() (P(C, 0, 1), P(LA, XS_, 0), P(C, 0, 2), P(LA, XS_, 0), P(C, 0, 3), P(LA, XS_, 0), P(C, 0, 4), P(LA, XS_, 0))
/* acc (local 4) ^= each of waiting_ops' expressions of a, b, c (locals 1 to 3) */
#define WAITING_OPS() \
    (LL(4), LL(1), PI(3), BIT(SHR), LL(2), BIT(OR_), PI(0xFFFFFFFF), BIT(AND_), BIT(XOR_), LS(4), \
     LL(4), LL(1), PI(-1), BIT(XOR_), LL(2), BIT(AND_), BIT(XOR_), LS(4), \
     LL(4), LL(1), PI(0xFFFFFFFF), BIT(AND_), LL(2), PI(0xFFFFFFFF), BIT(AND_), BIT(XOR_), BIT(XOR_), LS(4), \
     LL(4), LL(1), PI(5), BIT(SHR), PI(7), P(IADD, 0, 0), BIT(XOR_), LS(4), \
     LL(4), LL(1), PI(0xFF), BIT(AND_), LL(2), PI(0xFFFF), BIT(AND_), P(IMUL, 0, 0), BIT(XOR_), LS(4), \
     LL(4), LL(1), LL(2), BIT(OR_), LL(3), PI(2), BIT(SHR), BIT(AND_), BIT(XOR_), LS(4), \
     LL(4), LL(1), LL(2), BIT(XOR_), PI(-1), BIT(XOR_), BIT(XOR_), LS(4), \
     LL(4), LL(1), PI(3), BIT(SHR), PI(5000), P(IADD, 0, 0), BIT(XOR_), LS(4), \
     LL(4), LL(1), LL(3), BIT(AND_), LL(2), LL(3), BIT(XOR_), BIT(OR_), BIT(XOR_), LS(4), \
     LL(4), LL(3), PI(9), BIT(SHR), LL(1), PI(4), BIT(SHR), P(ISUB, 0, 0), BIT(XOR_), LS(4), \
     LL(4), LL(1), PI(0xFFFF), BIT(AND_), PI(100), P(ISUB, 0, 0), BIT(XOR_), LS(4))

/* The handlers, and a function before them; how many instructions. */
static unsigned locals_cases(FN *function) {
    enum { N = LOCALS_N, IV = LOCALS_I, XS_ = LOCALS_LIST, INT = PURE_LOOP_INTEGER, AT_ = PURE_OP_INDEX_AT, BREAK_ = PURE_OP_BREAK,
           AND_ = PURE_BITS_AND, OR_ = PURE_BITS_OR, XOR_ = PURE_BITS_XOR, SHL = PURE_BITS_LEFT, SHR = PURE_BITS_RIGHT };
    O *code = locals_code;
    unsigned count = 0, cases = 0, depth = 0, opened[4], at, other;
    /* first(k): for i in 0 .. 100 { if !(i * i < k) { return i } }; return -1 (a RETURN in a block that keeps k and i) */
    LS(0), PI(0), PI(100), LOOP(1, INT), LL(1), LL(1), P(IMUL, 0, 0), LL(0), P(ICMP, PURE_LESS, 0), at = count, P(JZ, 0, 0), other = count, P(JMP, 0, 0);
    code[at].arg = count, LL(1), P(RET, 0, 0), code[other].arg = count, CLOSE();
    PI(-1), P(RET, 0, 0);
    *function = (FN){0, count, 1, 1, {FN_I64, FN_I64}, {0}};
    /* 0 a block whose steps are called more often than a local is read: s is left in memory and the loop's local, read
     * three times, is kept (written to memory before a step and read again after): s = 1; for k in 0 .. 5 { s = (s mod
     * 7 as a text, read again) + k + k - k }; n = s + k. The steps are NUM_TEXT's and NUM_PARSE's (a number's MOD has
     * code of its own), the remainder in a register as the first is called; they are C that leaves few registers as
     * they were, which is what tells a plain build that the locals are read again (the checking builds write over the
     * registers after a step themselves). */
    BEGIN();
    P(C, 0, 1), NS(1), P(C, 0, 0), P(C, 0, 5), LOOP(0, 0), NL(1), P(C, 0, 7), P(PURE_OP_MOD, 0, 0), P(PURE_OP_NUM_TEXT, 0, 0),
        P(PURE_OP_NUM_PARSE, 0, 0), NL(0), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NL(0), P(PURE_OP_SUB, 0, 0), NS(1), CLOSE();
    NL(1), NL(0), P(ADD, 0, 0), P(ST, N, 0);
    END();
    /* 1 sum: acc = 0; for i in 0 .. 10 { acc = acc + i }; i = acc * 100 + (the loop's local as it was left) */
    BEGIN();
    PI(0), LS(1), PI(0), PI(10), LOOP(0, INT), LL(1), LL(0), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), PI(100), P(IMUL, 0, 0), LL(0), P(IADD, 0, 0), P(ST, IV, 0);
    END();
    /* 2 numbers: s = 0.5; for k in 0 .. 8 { s = s * 2 + k }; n = s + k */
    BEGIN();
    P(C, 0, 0.5), NS(1), P(C, 0, 0), P(C, 0, 8), LOOP(0, 0), NL(1), P(C, 0, 2), P(MUL, 0, 0), NL(0), P(ADD, 0, 0), NS(1), CLOSE();
    NL(1), NL(0), P(ADD, 0, 0), P(ST, N, 0);
    END();
    /* 3 a loop of no round (its locals are memory's as they were: n = acc), then one left by a BREAK:
     * for i in 0 .. 10 { if i == 5 { break }; acc = acc + i }; i = acc * 1000 + i */
    BEGIN();
    PI(10), LS(1), PI(7), PI(7), LOOP(2, INT), LL(1), PI(1), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), P(NFROM, 0, 0), P(ST, N, 0);
    PI(0), PI(10), LOOP(0, INT), LL(0), PI(5), P(ICMP, PURE_EQUAL, 0), at = count, P(JZ, 0, 0), P(BREAK_, 0, 0);
    code[at].arg = count, LL(1), LL(0), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), PI(1000), P(IMUL, 0, 0), LL(0), P(IADD, 0, 0), P(ST, IV, 0);
    END();
    /* 4 steps in the block (NUM_TEXT's and NUM_PARSE's, as in 0), a local the block only reads (c) kept across them
     * too, and an operation waiting on the stack as the first is called: acc = c * acc + i; t = (acc & 0xFFFF) + (acc
     * as a text, read again) mod 7; acc = acc + t + c - 2 (and + acc - acc + c - c + i - i: each is read more often than
     * twice the steps, or than the steps where the block does not write it, and so is kept) */
    BEGIN();
    PI(1), LS(1), PI(3), LS(3), PI(0), PI(6), LOOP(0, INT);
    LL(3), LL(1), P(IMUL, 0, 0), LL(0), P(IADD, 0, 0), LS(1);
    LL(1), PI(0xFFFF), BIT(AND_), LL(1), P(NFROM, 0, 0), P(PURE_OP_NUM_TEXT, 0, 0), P(PURE_OP_NUM_PARSE, 0, 0), P(C, 0, 7), P(PURE_OP_MOD, 0, 0),
        P(IFROM, 0, 0), P(IADD, 0, 0), LS(2);
    LL(1), LL(2), P(IADD, 0, 0), LL(3), P(IADD, 0, 0), PI(2), P(ISUB, 0, 0), LL(1), P(IADD, 0, 0), LL(1), P(ISUB, 0, 0), LL(3), P(IADD, 0, 0), LL(3),
        P(ISUB, 0, 0), LL(0), P(IADD, 0, 0), LL(0), P(ISUB, 0, 0), LS(1), CLOSE();
    LL(1), P(ST, IV, 0);
    END();
    /* 5 a fold in the block, which reads in memory the loop's local and one the block wrote just before, both kept:
     * xs = [1, 2, 3, 4]; t = 2k; s = s + sum(x + t + k for x in xs) + t + t + t */
    BEGIN();
    FILL(), P(C, 0, 0), NS(2), P(C, 0, 0), P(C, 0, 4), LOOP(0, 0), NL(0), P(C, 0, 2), P(MUL, 0, 0), NS(1);
    P(FOLD, FOLDING(PURE_FOLD_SUM, XS_, 7), 0), P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), NL(1), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), P(C, 1, 1);
    NL(2), P(ADD, 0, 0), NL(1), P(ADD, 0, 0), NL(1), P(ADD, 0, 0), NL(1), P(ADD, 0, 0), NS(2), CLOSE();
    NL(2), P(ST, N, 0);
    END();
    /* 6 a local written while the stack holds it as it was: acc = acc + x; x = x + 5 (the sum made in x's register);
     * acc = acc + x; x = y (another local's register moved there); y = y + i; and constants stored to kept locals:
     * z = 7; acc = acc + z; q = 2.5; w = w + q; then i = acc + (x + y) * 1000000, n = w (to its last bit) */
    BEGIN();
    PI(3), LS(1), PI(10), LS(2), PI(0), LS(3), PI(0), PI(4), LOOP(0, INT);
    LL(3), LL(1), LL(1), PI(5), P(IADD, 0, 0), LS(1), P(IADD, 0, 0), LS(3);
    LL(3), LL(1), LL(2), LS(1), P(IADD, 0, 0), LS(3);
    LL(2), LL(0), P(IADD, 0, 0), LS(2);
    PI(7), LS(4), LL(3), LL(4), P(IADD, 0, 0), LS(3), P(C, 0, 2.5), NS(5), NL(6), NL(5), P(ADD, 0, 0), NS(6), CLOSE();
    LL(3), LL(1), LL(2), P(IADD, 0, 0), PI(1000000), P(IMUL, 0, 0), P(IADD, 0, 0), P(ST, IV, 0), NL(6), P(ST, N, 0);
    END();
    /* 7 an operation that waits on a local written meanwhile: t = x & 0xFF; x = x + 3 (made in x's register);
     * acc = acc ^ t; u = x | i; x = i (a move to x's register); acc = u + acc */
    BEGIN();
    PI(0x1234), LS(1), PI(0), LS(2), PI(0), PI(5), LOOP(0, INT);
    LL(2), LL(1), PI(0xFF), BIT(AND_), LL(1), PI(3), P(IADD, 0, 0), LS(1), BIT(XOR_), LS(2);
    LL(1), LL(0), BIT(OR_), LL(0), LS(1), LL(2), P(IADD, 0, 0), LS(2), CLOSE();
    LL(2), P(ST, IV, 0), LL(1), P(NFROM, 0, 0), P(ST, N, 0);
    END();
    /* 8 operations within another's stencil, their operands read from memory; 9 the same in a loop, from kept locals */
    for (int looped = 0; looped < 2; ++looped) {
        BEGIN();
        PI(LOCALS_A), LS(1), PI(LOCALS_B), LS(2), PI(LOCALS_C), LS(3), PI(0), LS(4);
        if (looped) PI(0), PI(3), LOOP(0, INT), LL(1), LL(0), P(IADD, 0, 0), LS(1);
        WAITING_OPS();
        if (looped) CLOSE();
        LL(4), P(ST, IV, 0);
        END();
    }
    /* 10 more operations waiting, each on two registers of its own, than there are registers: i = the nine, ^ed */
    BEGIN();
    for (int k = 0; k < 10; ++k) PI(INT64_C(0x0101010101) * (k + 1) + k), LS(1 + k);
    for (int k = 0; k < 9; ++k) LL(1 + k), LL(2 + k), BIT(k % 3 == 0 ? AND_ : k % 3 == 1 ? OR_ : XOR_);
    for (int k = 0; k < 8; ++k) BIT(XOR_);
    P(ST, IV, 0);
    END();
    /* 11 a buffer's item read (into a kept local's register) and written, operations waiting under both, and a kept
     * local that is an index (p, xs's third): v = xs[k]; s = s + v * v + xs[p]; x = (x & 0xFF) + x; xs[k] = v + 1;
     * x = (x | 1) + x; then n = s + xs[3] */
    BEGIN();
    FILL(), P(C, 0, 2), P(AT_, XS_, 0), P(PURE_OP_LOCAL_STORE, 4 | 1u << 8 | (uint32_t)XS_ << 16, 0);
    P(C, 0, 0), NS(1), PI(0x5A5A), LS(3), P(C, 0, 0), P(C, 0, 4), LOOP(0, 0);
    LL(3), PI(0xFF), BIT(AND_), NL(0), P(AT_, XS_, 0), P(IG, ITEM(XS_, 0), 0), NS(2);
    NL(2), NL(2), P(MUL, 0, 0), NL(1), P(ADD, 0, 0), P(PURE_OP_LOCAL_LOAD, 4 | 1u << 8 | (uint32_t)XS_ << 16, 0), P(IG, ITEM(XS_, 0), 0), P(ADD, 0, 0),
        NS(1), LL(3), P(IADD, 0, 0), LS(3);
    LL(3), PI(1), BIT(OR_), NL(0), P(AT_, XS_, 0), NL(2), P(C, 0, 1), P(ADD, 0, 0), P(IS, ITEM(XS_, 0), 0);
    LL(3), P(IADD, 0, 0), LS(3), CLOSE();
    NL(1), P(C, 0, 3), P(AT_, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(ADD, 0, 0), P(ST, N, 0), LL(3), P(ST, IV, 0);
    END();
    /* 12 a store where two ways meet, and one inside a branch: acc = i odd ? acc + i : acc - y; if i > 2 { y = y - i } */
    BEGIN();
    PI(0), LS(1), PI(100), LS(2), PI(0), PI(6), LOOP(0, INT);
    LL(0), PI(1), BIT(AND_), PI(1), P(ICMP, PURE_EQUAL, 0), at = count, P(JZ, 0, 0);
    LL(1), LL(0), P(IADD, 0, 0), other = count, P(JMP, 0, 0);
    code[at].arg = count, LL(1), LL(2), P(ISUB, 0, 0);
    code[other].arg = count, LS(1);
    LL(0), PI(2), P(ICMP, PURE_GREATER, 0), at = count, P(JZ, 0, 0), LL(2), LL(0), P(ISUB, 0, 0), LS(2);
    code[at].arg = count, CLOSE();
    LL(1), P(ST, IV, 0), LL(2), P(NFROM, 0, 0), P(ST, N, 0);
    END();
    /* 13 a loop in a loop (the inner one's block keeps; the outer's, a loop within it, does not): acc = acc + a * b in
     * the inner one; acc = acc + (the inner loop's local as it was left) + a; then i = acc + (the outer's as it was left) */
    BEGIN();
    PI(0), LS(2), PI(0), PI(5), LOOP(0, INT), PI(0), PI(4), LOOP(1, INT), LL(2), LL(0), LL(1), P(IMUL, 0, 0), P(IADD, 0, 0), LS(2), CLOSE();
    LL(2), LL(1), P(IADD, 0, 0), LL(0), P(IADD, 0, 0), LS(2), CLOSE();
    LL(2), LL(0), P(IADD, 0, 0), P(ST, IV, 0);
    END();
    /* 14 a result in the register of an operand: x = x * y; w = y * w; z = z << 4; z = z << s; s = z << s; s = y - s;
     * s = s + s; z = z * z (stencils that write their result before they have read an operand have another body; z * z
     * is past 32 bits, so a product read back as an operand would be seen) */
    BEGIN();
    PI(INT64_C(1) << 31), LS(1), PI(INT64_C(1) << 31), LS(2), PI(0x30000), LS(3), PI(2), LS(4), PI(5), LS(5), PI(0), PI(1), LOOP(0, INT);
    LL(1), LL(2), P(IMUL, 0, 0), LS(1), LL(2), LL(5), P(IMUL, 0, 0), LS(5), LL(3), PI(4), BIT(SHL), LS(3);
    LL(3), LL(4), BIT(SHL), LS(3), LL(3), LL(4), BIT(SHL), LS(4), LL(2), LL(4), P(ISUB, 0, 0), LS(4);
    LL(4), LL(4), P(IADD, 0, 0), LS(4), LL(3), LL(3), P(IMUL, 0, 0), LS(3), CLOSE();
    LL(1), LL(5), BIT(XOR_), LL(3), BIT(XOR_), LL(4), BIT(XOR_), P(ST, IV, 0);
    END();
    /* 15 a fault in the block, at its own place (the fourth round's product is past an i64); 16 and of an operation
     * whose result is stored at once */
    BEGIN();
    PI(1), LS(1), PI(0), PI(100), LOOP(0, INT), LL(1), PI(0xFF), BIT(AND_), LL(1), P(IADD, 0, 0), LS(2);
    LL(1), PI(1000003), P(IMUL, 0, 0), LS(1), CLOSE();
    LL(1), P(ST, IV, 0);
    END();
    BEGIN();
    PI(INT64_MAX), LS(1), PI(0), PI(2), LOOP(0, INT), LL(1), PI(1), P(IADD, 0, 0), LS(2), CLOSE();
    LL(2), P(ST, IV, 0);
    END();
    /* 17 as many locals kept as may be (of twelve read, ten), a kept local read and under it five values made, each
     * in a register, with four registers left: the oldest goes to its slot, and no local's register is taken */
    BEGIN();
    for (int k = 1; k <= 11; ++k) PI(INT64_C(0x1111) * k), LS(k);
    PI(0), PI(3), LOOP(0, INT), LL(2);
    for (int k = 3; k <= 7; ++k) LL(k), PI(1), P(IADD, 0, 0);
    for (int k = 0; k < 5; ++k) BIT(XOR_);
    LL(1), BIT(XOR_), LS(1), LL(1);
    for (int k = 2; k <= 11; ++k) LL(k), BIT(XOR_);
    LL(0), BIT(XOR_), LS(1), CLOSE();
    LL(1), P(ST, IV, 0);
    END();
    /* 18 a call in the block (it keeps none: the function's block keeps its own): acc = acc + first(10 * i) + i */
    BEGIN();
    PI(0), LS(1), PI(0), PI(4), LOOP(0, INT), LL(1), LL(0), PI(10), P(IMUL, 0, 0), P(CALL, 0, 0), P(IADD, 0, 0), LL(0), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), P(ST, IV, 0);
    END();
    /* 19 a walk in the block (it keeps none, however often the block reads k):
     * for k in 0 .. 3 { for x in xs { s = s + x * k + k + k + k + k + k } } */
    BEGIN();
    FILL(), P(C, 0, 0), NS(1), P(C, 0, 0), P(C, 0, 3), LOOP(0, 0), WALK(XS_), NL(1), P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), NL(0), P(MUL, 0, 0),
        P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NS(1), CLOSE(), CLOSE();
    NL(1), P(ST, N, 0);
    END();
    /* 20 a list's local read in the block (a step reads it in memory: not kept): ys = xs; zs = ys, three times a round */
    BEGIN();
    FILL(), P(LV, XS_, 0), P(PURE_OP_LOCAL_STORE, LIST_LOCAL(5, 0), 0), PI(0), LS(1), PI(0), PI(3), LOOP(0, INT);
    for (int k = 0; k < 3; ++k) P(PURE_OP_LOCAL_LOAD, LIST_LOCAL(5, 0), 0), P(PURE_OP_LOCAL_STORE, LIST_LOCAL(6, 0), 0);
    LL(1), LL(0), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), P(ST, IV, 0);
    END();
    CHECK(cases == LOCALS_CASES && count <= LEN(locals_code) && !depth);
    return count;
}

/* What it is for, counted in the code's length: a block's statement written five times over is four times that
 * statement's words longer than the block with it once. y = x of two kept locals is a word (a move); x = x ^ y is a
 * word (made in x's register, with no read and no store); x = x + 1 is two and its fault's way out three; and
 * z = (x | y) & 0xFFFFFFFF is a word (the two operations' stencil, in z's register). */
static void locals_lengths(Spec spec) {
    enum { IV = LOCALS_I, INT = PURE_LOOP_INTEGER };
    const struct { O body[6]; unsigned length, words; } counted[] = {
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(1), 0}, {PURE_OP_LOCAL_STORE, I64_LOCAL(2), 0}}, 2, 1},
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(1), 0}, {PURE_OP_LOCAL_LOAD, I64_LOCAL(2), 0}, {BITS, PURE_BITS_XOR, 0}, {PURE_OP_LOCAL_STORE, I64_LOCAL(1), 0}}, 4, 1},
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(1), 0}, IC(1), {IADD, 0, 0}, {PURE_OP_LOCAL_STORE, I64_LOCAL(1), 0}}, 4, 5},
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(1), 0}, {PURE_OP_LOCAL_LOAD, I64_LOCAL(2), 0}, {BITS, PURE_BITS_OR, 0}, IC(0xFFFFFFFF), {BITS, PURE_BITS_AND, 0},
          {PURE_OP_LOCAL_STORE, I64_LOCAL(3), 0}}, 6, 1},
    };
    O *code = locals_code;
    for (size_t k = 0; k < LEN(counted); ++k) {
        size_t bytes[2];
        for (unsigned times = 1; times <= 5; times += 4) {
            /* x = 1; y = 2; z = 3; for i in 0 .. 3 { the statement, `times` times; y = y + z; z = z + x } (each of the three read in the block) */
            unsigned count = 0, depth = 0, opened[1];
            PI(1), LS(1), PI(2), LS(2), PI(3), LS(3), PI(0), PI(3), LOOP(0, INT);
            for (unsigned t = 0; t < times; ++t)
                for (unsigned i = 0; i < counted[k].length; ++i) code[count++] = counted[k].body[i];
            LL(2), LL(3), P(IADD, 0, 0), LS(2), LL(3), LL(1), P(IADD, 0, 0), LS(3), CLOSE();
            LL(1), LL(2), P(IADD, 0, 0), LL(3), P(IADD, 0, 0), P(ST, IV, 0);
            H one = {1, 0, count};
            spec.in = locals_inputs, spec.ni = 1, spec.h = &one, spec.nh = 1, spec.o = code, spec.no = count;
            CHECK(load(spec, &module_a) == PURE_OK && module_a.jit);
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * counted[k].words * sizeof(uint32_t)) {
            fprintf(stderr, "emitted locals: statement %zu is %zu bytes of code a time, not %zu\n", k, (bytes[1] - bytes[0]) / 4,
                    counted[k].words * sizeof(uint32_t));
            abort();
        }
    }
}
#undef P
#undef PI
#undef LL
#undef LS
#undef NL
#undef NS
#undef BIT
#undef BEGIN
#undef END
#undef LOOP
#undef WALK
#undef CLOSE
#undef FILL
#undef WAITING_OPS

static void emitted_locals(void) {
    enum { N = LOCALS_N, IV = LOCALS_I, LIST = LOCALS_LIST, CASES = LOCALS_CASES };
    static const S nums[] = {{"n", 0}};
    static const T states[] = {{"i", PURE_STATE_I64, 0}, {"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"One", fields, 1}};
    FN function;
    unsigned count = locals_cases(&function);
    Spec spec = {nums, 1, locals_inputs, CASES, NULL, 0, locals_handlers, CASES, locals_code, count, NULL, 0, states, 2, NULL, 0, NULL, 0, records, 1, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, &function, 1, &module_a) != PURE_OK) { fprintf(stderr, "emitted locals: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, &function, 1, &module_b) == PURE_OK && !module_b.jit);
    /* The answers, as this C computes them. */
    struct { bool has_i, has_n; int64_t i; double n; PureFault fault; } wanted[CASES] = {{0}};
    const int64_t a0 = LOCALS_A, b0 = LOCALS_B, c0 = LOCALS_C;
    int64_t acc = 1, x = 3, y = 10, z, s, w, m[12], all = 0;
    double q = 0;
    wanted[0].has_n = true, wanted[0].n = 4 + 4;
    wanted[1].has_i = true, wanted[1].i = 45 * 100 + 9;
    wanted[2].has_n = true, wanted[2].n = 382;
    wanted[3].has_i = wanted[3].has_n = true, wanted[3].i = 20 * 1000 + 5, wanted[3].n = 10;
    for (int64_t i = 0; i < 6; ++i) acc = 3 * acc + i, acc = acc + (acc & 0xFFFF) + acc % 7 + 1;
    wanted[4].has_i = true, wanted[4].i = acc;
    wanted[5].has_n = true, wanted[5].n = 148;
    acc = 0;
    for (int64_t i = 0; i < 4; ++i) acc += x, x += 5, acc += x, x = y, y += i, acc += 7, q += 2.5;
    wanted[6].has_i = wanted[6].has_n = true, wanted[6].i = acc + (x + y) * 1000000, wanted[6].n = q;
    acc = 0, x = 0x1234;
    for (int64_t i = 0; i < 5; ++i) {
        int64_t t = x & 0xFF, u;
        x += 3, acc ^= t, u = x | i, x = i, acc = u + acc;
    }
    wanted[7].has_i = wanted[7].has_n = true, wanted[7].i = acc, wanted[7].n = (double)x;
    wanted[8].has_i = true, wanted[8].i = waiting_ops(a0, b0, c0, 0);
    acc = 0, x = a0;
    for (int64_t i = 0; i < 3; ++i) x += i, acc = waiting_ops(x, b0, c0, acc);
    wanted[9].has_i = true, wanted[9].i = acc;
    for (int k = 0; k < 10; ++k) m[k] = INT64_C(0x0101010101) * (k + 1) + k;
    for (int k = 0; k < 9; ++k) all ^= k % 3 == 0 ? m[k] & m[k + 1] : k % 3 == 1 ? m[k] | m[k + 1] : m[k] ^ m[k + 1];
    wanted[10].has_i = true, wanted[10].i = all;
    x = 0x5A5A;
    for (int k = 0; k < 4; ++k) x = (x & 0xFF) + x, x = (x | 1) + x;
    wanted[11].has_i = wanted[11].has_n = true, wanted[11].i = x, wanted[11].n = 1 + 4 + 9 + 16 + (3 + 3 + 3 + 4) + 5;
    acc = 0, y = 100;
    for (int64_t i = 0; i < 6; ++i) acc = i & 1 ? acc + i : acc - y, y -= i > 2 ? i : 0;
    wanted[12].has_i = wanted[12].has_n = true, wanted[12].i = acc, wanted[12].n = (double)y;
    wanted[13].has_i = true, wanted[13].i = 10 * 6 + 5 * 3 + 10 + 4;
    x = INT64_C(1) << 31, y = INT64_C(1) << 31, z = 0x30000, s = 2, w = 5;
    x *= y, w = y * w, z <<= 4, z <<= s, s = z << s, s = y - s, s = s + s, z = z * z;
    wanted[14].has_i = true, wanted[14].i = x ^ w ^ z ^ s;
    wanted[15].fault = wanted[16].fault = PURE_FAULT_OVERFLOW;
    for (int k = 1; k <= 11; ++k) m[k] = INT64_C(0x1111) * k;
    for (int64_t i = 0; i < 3; ++i) {
        m[1] ^= m[2] ^ (m[3] + 1) ^ (m[4] + 1) ^ (m[5] + 1) ^ (m[6] + 1) ^ (m[7] + 1);
        for (int k = 2; k <= 11; ++k) m[1] ^= m[k];
        m[1] ^= i;
    }
    wanted[17].has_i = true, wanted[17].i = m[1];
    wanted[18].has_i = true, wanted[18].i = 0 + 4 + 5 + 6 + 0 + 1 + 2 + 3;
    wanted[19].has_n = true, wanted[19].n = (10 + 5 * 4) * (0 + 1 + 2);
    wanted[20].has_i = true, wanted[20].i = 0 + 1 + 2;
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    for (uint32_t k = 0; k < CASES; ++k) {
        PureResult ra = press(&a, k), rb = press(&b, k);
        bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.values[IV].i64 == b.values[IV].i64 &&
                    !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N]));
        bool right = (wanted[k].fault ? rb != PURE_OK && b.fault == wanted[k].fault : rb == PURE_OK) &&
                     (!wanted[k].has_i || b.values[IV].i64 == wanted[k].i) && (!wanted[k].has_n || b.values[N].num == wanted[k].n);
        if (!same || !right) {
            fprintf(stderr, "emitted locals: case %u (instruction %u): result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, "
                            "i %lld and %lld (wanted %lld), n %g and %g (wanted %g)\n",
                    (unsigned)k, (unsigned)locals_handlers[k].start, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                    (unsigned long long)a.work, (unsigned long long)b.work, (long long)a.values[IV].i64, (long long)b.values[IV].i64,
                    (long long)wanted[k].i, a.values[N].num, b.values[N].num, wanted[k].n);
            abort();
        }
    }
    /* The buffer's stencils with the list not held as one: they leave the read and the write to the executor's step,
     * the kept locals written to memory before it and read again after. */
    CHECK(module_a.list_buffer[LIST] && a.lists[LIST]->pinned && b.lists[LIST]->pinned);
    a.lists[LIST]->pinned = b.lists[LIST]->pinned = false;
    a.values[N].num = b.values[N].num = 0, a.values[IV].i64 = b.values[IV].i64 = 0;
    CHECK(press(&a, 11) == PURE_OK && press(&b, 11) == PURE_OK && a.work == b.work && a.values[N].num == wanted[11].n &&
          b.values[N].num == wanted[11].n && a.values[IV].i64 == wanted[11].i && b.values[IV].i64 == wanted[11].i);
    a.lists[LIST]->pinned = b.lists[LIST]->pinned = true;
    /* Under every work budget: the same result, fault, place, work and states. */
    unsigned passed = 0;
    for (uint64_t budget = 1; budget <= 600; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (uint32_t k = 0; k < CASES; ++k) {
            PureResult ra = press(&a, k), rb = press(&b, k);
            CHECK(ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.values[IV].i64 == b.values[IV].i64 &&
                  !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N])));
            passed += ra == PURE_OK;
        }
    }
    CHECK(passed > 600 && passed < 600 * CASES);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_b);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
    pure_module_release(&module_a);
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (made) locals_lengths(spec);
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    puts("{\"emitted_locals\":\"kept-in-place-waiting\"}");
}

/* A count's loop opened, gone round and broken out of by the emitted code itself, and a typed buffer's item put at its
 * end and taken off it by stencils (core/module-emit.c), against the executor. A LOOP's bounds of every relation, an
 * i64's and a number's (the local as it was where there is no round; a number's bound that is no whole number within
 * 2^53 the LOOP's fault; a first round's -0), and bounds that are constants, whose rounds the code has as a constant
 * (three rounds, 2^53 and 2^64 less 1 of them, none, and constants that are no whole numbers: the fault); loops three
 * deep, each left by its BREAK; a count's loop in a walk, a walk in a count's loop and a walk in a walk, the inner
 * one left by its BREAK (the runtime's); a loop whose block is longer than a round's stencil counts (the runtime's own) with the
 * code's own within; a function's loops with calls and texts in their rounds, the function called where the arena
 * holds little and where it holds more (a round leaves the arena as its loop began it: above the function's own
 * frame), its caller's loop open; and 400 loops each left by a BREAK after a text.
 * Items appended from a number's register, an i64's, a constant, a slot and an operation that waits, past the column's
 * room (the step) and with every register holding a value under the item; a literal's items (constants one after
 * another to one list: each the step's); an item put by a function, whose list is the call's own; the last item
 * taken off by both ways of saying it, down to none. Each handler both ways: the same result, fault, place, work, what the event holds and
 * states, under every work budget and under memory budgets too; with the lists not held as buffers (every item the
 * step's); the answers are the ones computed here. And what it is for is counted: the code's length a statement, and
 * the steps the emitted code calls. */
enum { LOOPS_N, LOOPS_M, LOOPS_K, LOOPS_LO, LOOPS_HI, LOOPS_I, LOOPS_J, LOOPS_ILO, LOOPS_IHI, LOOPS_XS, LOOPS_YS, LOOPS_BS, LOOPS_SAID,
       LOOPS_SAID2, LOOPS_SAID3, LOOPS_STATES,
       LOOPS_RANGE = 0, LOOPS_RANGE_NUM, LOOPS_KNOWN, LOOPS_LIMIT_A, LOOPS_LIMIT_B, LOOPS_LIMIT_C, LOOPS_MARKS, LOOPS_BREAKS, LOOPS_DEEP, LOOPS_WALKS, LOOPS_APART, LOOPS_LONG,
       LOOPS_FILL, LOOPS_FILL_I64, LOOPS_DROPS, LOOPS_FULL, LOOPS_BOOLS, LOOPS_CASES };
#define LOOPS_TEXT INT64_C(1234567890123456789)
static O loops_code[9000];
static H loops_handlers[LOOPS_CASES];
static I loops_inputs[LOOPS_CASES];
static char loops_names[LOOPS_CASES][8], loops_keys[LOOPS_CASES][8];
#define P(...) (code[count++] = (O){__VA_ARGS__})
#define PI(v) (code[count++] = IC(v))
#define LL(slot) P(PURE_OP_LOCAL_LOAD, I64_LOCAL(slot), 0)
#define LS(slot) P(PURE_OP_LOCAL_STORE, I64_LOCAL(slot), 0)
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define BIT(how) P(BITS, (how), 0)
#define BEGIN() (snprintf(loops_names[cases], 8, "c%u", cases), snprintf(loops_keys[cases], 8, "Key%c", 'A' + (int)cases), \
                 loops_inputs[cases] = (I){loops_names[cases], loops_keys[cases], 0, NULL, 0}, loops_handlers[cases] = (H){2 * cases + 1, count, 0})
#define END() (loops_handlers[cases].length = count - loops_handlers[cases].start, ++cases)
#define LOOP(slot, flags) (opened[depth++] = count, P(PURE_OP_LOOP, (slot) | (flags), 0))
#define WALK(list) (opened[depth++] = count, P(PURE_OP_EACH, WALKING(list, 0), 0))
#define CLOSE() (--depth, code[opened[depth]].arg |= (count - opened[depth] - 1) << 16)
#define UNLESS(...) (__VA_ARGS__, at = count, P(JZ, 0, 0)) /* a condition, and what follows it up to THEN() where it holds */
#define THEN() (code[at].arg = count)

/* The handlers, and two functions before them; how many instructions. */
static unsigned loops_cases(FN *functions) {
    enum { N = LOOPS_N, M = LOOPS_M, K = LOOPS_K, LO = LOOPS_LO, HI = LOOPS_HI, IV = LOOPS_I, JV = LOOPS_J, ILO = LOOPS_ILO, IHI = LOOPS_IHI,
           XS_ = LOOPS_XS, YS_ = LOOPS_YS, BS_ = LOOPS_BS, SAID = LOOPS_SAID, SAID2 = LOOPS_SAID2, SAID3 = LOOPS_SAID3,
           INT = PURE_LOOP_INTEGER, AT_ = PURE_OP_INDEX_AT, BREAK_ = PURE_OP_BREAK, TSET_ = PURE_OP_TEXT_SET,
           AND_ = PURE_BITS_AND, XOR_ = PURE_BITS_XOR, SHL = PURE_BITS_LEFT };
    O *code = loops_code;
    unsigned count = 0, cases = 0, depth = 0, opened[4], at;
    /* square(k): acc = 0; for i in 0 .. k { acc = acc + k }; return acc (a loop of its own frame, never written in) */
    LS(0), PI(0), LS(2), PI(0), LL(0), LOOP(1, INT), LL(2), LL(0), P(IADD, 0, 0), LS(2), CLOSE(), LL(2), P(RET, 0, 0);
    functions[0] = (FN){0, count, 1, 1, {FN_I64, FN_I64}, {0}};
    /* rounds(k): acc = 0; for a in 0 .. 3 { acc = acc + square(k + a); said2 = acc as a text; for b in 0 .. 2 { acc = acc +
     * square(b + k); said2 = acc as a text } }; return acc (calls and texts in the rounds of its two loops: each takes
     * room in the arena above this function's own frame, and a round gives it back) */
    LS(0), PI(0), LS(3), PI(0), PI(3), LOOP(1, INT), LL(3), LL(0), LL(1), P(IADD, 0, 0), P(CALL, 0, 0), P(IADD, 0, 0), LS(3);
    LL(3), P(NTX, 2, 0), P(TSET_, SAID2, 0), PI(0), PI(2), LOOP(2, INT);
    LL(3), LL(2), LL(0), P(IADD, 0, 0), P(CALL, 0, 0), P(IADD, 0, 0), LS(3), LL(3), P(NTX, 2, 0), P(TSET_, SAID2, 0), CLOSE(), CLOSE();
    LL(3), P(RET, 1, 0);
    functions[1] = (FN){functions[0].length, count - functions[0].length, 1, 1, {FN_I64, FN_I64}, {0}};
    /* put(k): ys.append(k); return k (a function of scalars that is never written in where it is called: the ys it
     * names is the call's own, an empty list its return lets go, and an item's code holds what the event holds to
     * what it may, which a body written in does not count its frame into) */
    LS(0), LL(0), P(LA, YS_, 0), LL(0), P(RET, 2, 0);
    functions[2] = (FN){functions[1].start + functions[1].length, count - functions[1].start - functions[1].length, 1, 1, {FN_I64, FN_I64}, {0}};
    /* RANGE: v = 77; for v in ilo .. ihi { acc = acc ^ v ^ (rounds << 8); rounds = rounds + 1; if rounds == 5 { break } };
     * i = acc, j = v, n = rounds */
    BEGIN();
    PI(77), LS(0), PI(0), LS(1), PI(0), LS(2), P(L, ILO, 0), P(L, IHI, 0), LOOP(0, INT);
    LL(1), LL(0), BIT(XOR_), LL(2), PI(8), BIT(SHL), BIT(XOR_), LS(1), LL(2), PI(1), P(IADD, 0, 0), LS(2);
    UNLESS(LL(2), PI(5), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    LL(1), P(ST, IV, 0), LL(0), P(ST, JV, 0), LL(2), P(NFROM, 0, 0), P(ST, N, 0);
    END();
    /* RANGE_NUM: the same of numbers: v = 77; for v in lo .. hi { if rounds == 0 { m = v }; acc = acc + v + rounds; ... };
     * n = acc, k = v, i = rounds */
    BEGIN();
    P(C, 0, 77), NS(0), P(C, 0, 0), NS(1), P(C, 0, 0), NS(2), P(L, LO, 0), P(L, HI, 0), LOOP(0, 0);
    UNLESS(NL(2), P(C, 0, 0), P(PURE_OP_EQ, 0, 0)), NL(0), P(ST, M, 0), THEN();
    NL(1), NL(0), P(ADD, 0, 0), NL(2), P(ADD, 0, 0), NS(1), NL(2), P(C, 0, 1), P(ADD, 0, 0), NS(2);
    UNLESS(NL(2), P(C, 0, 5), P(PURE_OP_EQ, 0, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    NL(1), P(ST, N, 0), NL(0), P(ST, K, 0), NL(2), P(IFROM, 0, 0), P(ST, IV, 0);
    END();
    /* KNOWN: bounds that are constants. Of i64s: 0 .. 3 and -2 .. 2 { acc = acc << 3 ^ v }; 3 .. 0 and 7 .. 7 (no
     * round: the local as it was); the least i64 .. the most { acc = acc ^ v } (2^64 less 1 rounds; left at the
     * second); 0 .. 100000 { acc = acc ^ v } left at 70000 (a count of two words). Of numbers: 0 .. 5 { s = s + x }; -3 .. 2 { s = s * 2 + x };
     * 5 .. 2 (none); -0 .. 3 { if x == 0 { m = x }; s = s + x } (the first round's local is -0); 0 .. 2^53 left at 2;
     * 2^53 - 2 .. 2^53 { s = s + (x - 2^53) }. And one bound a constant, the other a local's (2, and 1): of i64s
     * the local .. 6 { acc = acc + v } and -5 .. the local { acc = acc ^ v }; of numbers the local .. 4 { s = s + x }
     * and -2 .. the local { s = s * 2 + x }. i = acc, j = v after the i64s' BREAK, n = s, k = x after the last */
    BEGIN();
    PI(0), LS(1), PI(0), PI(3), LOOP(0, INT), LL(1), PI(3), BIT(SHL), LL(0), BIT(XOR_), LS(1), CLOSE();
    PI(-2), PI(2), LOOP(0, INT), LL(1), PI(3), BIT(SHL), LL(0), BIT(XOR_), LS(1), CLOSE();
    PI(3), PI(0), LOOP(0, INT), LL(1), PI(1000), P(IADD, 0, 0), LS(1), CLOSE();
    PI(7), PI(7), LOOP(0, INT), LL(1), PI(1000), P(IADD, 0, 0), LS(1), CLOSE();
    PI(INT64_MIN), PI(INT64_MAX), LOOP(0, INT), LL(1), LL(0), BIT(XOR_), LS(1);
    UNLESS(LL(0), PI(INT64_MIN + 1), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    LL(0), P(ST, JV, 0);
    PI(0), PI(100000), LOOP(0, INT), LL(1), LL(0), BIT(XOR_), LS(1), UNLESS(LL(0), PI(70000), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    PI(2), LS(4), LL(4), PI(6), LOOP(0, INT), LL(1), LL(0), P(IADD, 0, 0), LS(1), CLOSE();
    PI(-5), LL(4), LOOP(0, INT), LL(1), LL(0), BIT(XOR_), LS(1), CLOSE();
    LL(1), P(ST, IV, 0);
    P(C, 0, 0), NS(2), P(C, 0, 0), P(C, 0, 5), LOOP(3, 0), NL(2), NL(3), P(ADD, 0, 0), NS(2), CLOSE();
    P(C, 0, -3), P(C, 0, 2), LOOP(3, 0), NL(2), P(C, 0, 2), P(MUL, 0, 0), NL(3), P(ADD, 0, 0), NS(2), CLOSE();
    P(C, 0, 5), P(C, 0, 2), LOOP(3, 0), NL(2), P(C, 0, 1000), P(ADD, 0, 0), NS(2), CLOSE();
    P(C, 0, -0.0), P(C, 0, 3), LOOP(3, 0), UNLESS(NL(3), P(C, 0, 0), P(PURE_OP_EQ, 0, 0)), NL(3), P(ST, M, 0), THEN();
    NL(2), NL(3), P(ADD, 0, 0), NS(2), CLOSE();
    P(C, 0, 1), NS(5), NL(5), P(C, 0, 4), LOOP(3, 0), NL(2), NL(3), P(ADD, 0, 0), NS(2), CLOSE();
    P(C, 0, -2), NL(5), LOOP(3, 0), NL(2), P(C, 0, 2), P(MUL, 0, 0), NL(3), P(ADD, 0, 0), NS(2), CLOSE();
    P(C, 0, 0), P(C, 0, 0x1p53), LOOP(3, 0), NL(2), NL(3), P(ADD, 0, 0), NS(2), UNLESS(NL(3), P(C, 0, 2), P(PURE_OP_EQ, 0, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    P(C, 0, 0x1p53 - 2), P(C, 0, 0x1p53), LOOP(3, 0), NL(2), NL(3), P(C, 0, 0x1p53), P(PURE_OP_SUB, 0, 0), P(ADD, 0, 0), NS(2), CLOSE();
    NL(2), P(ST, N, 0), NL(3), P(ST, K, 0);
    END();
    /* LIMIT_A, _B, _C: constants that are no whole numbers within 2^53: the LOOP's fault, as of any other bounds */
    for (int f = 0; f < 3; ++f) {
        BEGIN();
        P(C, 0, f == 0 ? 0.5 : 0), P(C, 0, f == 0 ? 3 : f == 1 ? 2.5 : 0x1p53 + 2), LOOP(0, 0), NL(0), P(ST, N, 0), CLOSE(), P(C, 0, 1), P(ST, N, 0);
        END();
    }
    /* MARKS: said = a text; x = rounds(5); said3 = another text; i = x + rounds(7) * 1000 (the second call's frame lies
     * higher in the arena than the first's, x under it on the stack) */
    BEGIN();
    PI(LOOPS_TEXT), P(NTX, 2, 0), P(TSET_, SAID, 0), PI(5), P(CALL, 1, 0), LS(1), PI(LOOPS_TEXT - 1), P(NTX, 2, 0), P(TSET_, SAID3, 0);
    LL(1), PI(7), P(CALL, 1, 0), PI(1000), P(IMUL, 0, 0), P(IADD, 0, 0), P(ST, IV, 0);
    END();
    /* BREAKS: 400 loops one after another, each left by a BREAK after it made a text (the arena as each began it) */
    BEGIN();
    for (int r = 0; r < 400; ++r)
        PI(0), PI(3), LOOP(0, INT), PI(LOOPS_TEXT - r), P(NTX, 2, 0), P(TSET_, SAID2, 0), P(BREAK_, 0, 0), CLOSE();
    END();
    /* DEEP: for a in 0 .. 4 { for b in 0 .. 5 { for c in 0 .. 6 { if c == 3 { break }; acc = acc + a * 100 + b * 10 + c };
     * if b == a { break } }; if a == 2 { break } }; i = acc * 1000 + a * 100 + b * 10 + c */
    BEGIN();
    PI(0), LS(3), PI(0), PI(4), LOOP(0, INT), PI(0), PI(5), LOOP(1, INT), PI(0), PI(6), LOOP(2, INT);
    UNLESS(LL(2), PI(3), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN();
    LL(3), LL(0), PI(100), P(IMUL, 0, 0), P(IADD, 0, 0), LL(1), PI(10), P(IMUL, 0, 0), P(IADD, 0, 0), LL(2), P(IADD, 0, 0), LS(3), CLOSE();
    UNLESS(LL(1), LL(0), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    UNLESS(LL(0), PI(2), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    LL(3), PI(1000), P(IMUL, 0, 0), LL(0), PI(100), P(IMUL, 0, 0), P(IADD, 0, 0), LL(1), PI(10), P(IMUL, 0, 0), P(IADD, 0, 0), LL(2), P(IADD, 0, 0),
        P(ST, IV, 0);
    END();
    /* WALKS: xs = [1, 2, 3, 4]; ys = [5, 6]; for x in xs { for j in 0 .. 10 { if j == 2 { break }; s = s + x * j }; if x == 3 { break } };
     * for j in 0 .. 3 { for x in xs { if x == 2 { break }; s = s + x + j }; if j == 1 { break } };
     * for x in xs { for y in ys { if y == 5 { break } }; s = s + x } (the walk's BREAK is the runtime's, which makes
     * the walk around it the event's again: the row read after it is xs's); n = s */
    BEGIN();
    P(C, 0, 1), P(LA, XS_, 0), P(C, 0, 2), P(LA, XS_, 0), P(C, 0, 3), P(LA, XS_, 0), P(C, 0, 4), P(LA, XS_, 0), P(C, 0, 0), NS(1);
    PI(5), P(LA, YS_, 0), PI(6), P(LA, YS_, 0);
    WALK(XS_), PI(0), PI(10), LOOP(2, INT), UNLESS(LL(2), PI(2), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN();
    NL(1), P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), LL(2), P(NFROM, 0, 0), P(MUL, 0, 0), P(ADD, 0, 0), NS(1), CLOSE();
    UNLESS(P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(C, 0, 3), P(PURE_OP_EQ, 0, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    PI(0), PI(3), LOOP(2, INT), WALK(XS_), UNLESS(P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(C, 0, 2), P(PURE_OP_EQ, 0, 0)), P(BREAK_, 0, 0), THEN();
    NL(1), P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(ADD, 0, 0), LL(2), P(NFROM, 0, 0), P(ADD, 0, 0), NS(1), CLOSE();
    UNLESS(LL(2), PI(1), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    WALK(XS_), WALK(YS_), UNLESS(P(ROW, YS_, 0), P(IG, ITEM(YS_, 0), 0), PI(5), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    NL(1), P(ROW, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(ADD, 0, 0), NS(1), CLOSE();
    NL(1), P(ST, N, 0);
    END();
    /* APART: a number's loop whose local is memory's (a loop within), and one within it that keeps its own:
     * for a in 0 .. 4 { for b in 0 .. 3 { s = s + a * b + 0.25 }; s = s + b + a }; n = s + a */
    BEGIN();
    P(C, 0, 0), NS(2), P(C, 0, 0), P(C, 0, 4), LOOP(0, 0), P(C, 0, 0), P(C, 0, 3), LOOP(1, 0);
    NL(2), NL(0), NL(1), P(MUL, 0, 0), P(ADD, 0, 0), P(C, 0, 0.25), P(ADD, 0, 0), NS(2), CLOSE();
    NL(2), NL(1), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NS(2), CLOSE();
    NL(2), NL(0), P(ADD, 0, 0), P(ST, N, 0);
    END();
    /* LONG: a loop whose block is longer than a round's stencil counts (the runtime opens and closes it), the code's
     * own within it, each left by a BREAK: for o in 0 .. 3 { for j in 0 .. 4 { acc = acc + j; if j == 2 { break } };
     * acc = acc + 1, 1030 times; if o == 1 { break } }; i = acc */
    BEGIN();
    PI(0), LS(1), PI(0), PI(3), LOOP(0, INT), PI(0), PI(4), LOOP(2, INT), LL(1), LL(2), P(IADD, 0, 0), LS(1);
    UNLESS(LL(2), PI(2), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    for (int f = 0; f < 1030; ++f) LL(1), PI(1), P(IADD, 0, 0), LS(1);
    UNLESS(LL(0), PI(1), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
    LL(1), P(ST, IV, 0);
    END();
    /* FILL: numbers appended from a register, a constant and a slot (a step's result), 120 of them from none:
     * for k in 0 .. 40 { xs.append(k * 1.5); xs.append(2.5); xs.append(k as a text, read again) };
     * n = sum(xs[j] * (j + 1)), m = xs.count */
    BEGIN();
    P(C, 0, 0), P(C, 0, 40), LOOP(0, 0), NL(0), P(C, 0, 1.5), P(MUL, 0, 0), P(LA, XS_, 0), P(C, 0, 2.5), P(LA, XS_, 0);
    NL(0), P(PURE_OP_NUM_TEXT, 0, 0), P(PURE_OP_NUM_PARSE, 0, 0), P(LA, XS_, 0), CLOSE();
    P(C, 0, 0), NS(1), P(C, 0, 0), P(LC, XS_, 0), LOOP(2, 0);
    NL(1), NL(2), P(AT_, XS_, 0), P(IG, ITEM(XS_, 0), 0), NL(2), P(C, 0, 1), P(ADD, 0, 0), P(MUL, 0, 0), P(ADD, 0, 0), NS(1), CLOSE();
    NL(1), P(ST, N, 0), P(LC, XS_, 0), P(ST, M, 0);
    END();
    /* FILL_I64: i64s appended from a kept local's register, a constant and an operation that waits, then from a slot
     * (a call's result, the call's own loop run while this one is open):
     * for k in 0 .. 30 { ys.append(k); ys.append(-7); ys.append(k & 3) }; for k in 0 .. 9 { ys.append(square(k)) };
     * for k in 0 .. 5 { x = put(k) } (the function's own code puts each in the call's own ys: the handler's has
     * none of the five); i = each ys[j] + j * 1000, ^ed; m = ys.count, j = x */
    BEGIN();
    PI(0), PI(30), LOOP(0, INT), LL(0), P(LA, YS_, 0), PI(-7), P(LA, YS_, 0), LL(0), PI(3), BIT(AND_), P(LA, YS_, 0), CLOSE();
    PI(0), PI(9), LOOP(0, INT), LL(0), P(CALL, 0, 0), P(LA, YS_, 0), CLOSE();
    PI(0), PI(5), LOOP(0, INT), LL(0), P(CALL, 2, 0), LS(3), CLOSE();
    PI(0), LS(1), P(C, 0, 0), P(LC, YS_, 0), LOOP(2, 0);
    LL(1), NL(2), P(AT_, YS_, 0), P(IG, ITEM(YS_, 0), 0), NL(2), P(IFROM, 0, 0), PI(1000), P(IMUL, 0, 0), P(IADD, 0, 0), BIT(XOR_), LS(1), CLOSE();
    LL(1), P(ST, IV, 0), P(LC, YS_, 0), P(ST, M, 0), LL(3), P(ST, JV, 0);
    END();
    /* DROPS: xs = [1 .. 6] less its last by its count, less its last by name, then four more in a loop (none left);
     * xs.append(9); xs.append(8); less its last; ys = [5, 6] less its last, ys's count lying under the position (a
     * number in the first register, so the position is in the second: code that asked the first for it would leave
     * to the step, which the steps' count below holds); n = xs[0] * 10 + xs.count, i = ys[0]
     * (a list an item is taken out of anywhere but its end is no typed buffer: the load says which removes take the
     * last, so no handler here can ask the code for another) */
    BEGIN();
    for (int k = 1; k <= 6; ++k) P(C, 0, k), P(LA, XS_, 0);
    P(LC, XS_, 0), P(C, 0, 1), P(PURE_OP_SUB, 0, 0), P(AT_, XS_, 0), P(LR, XS_, 0), P(XE, XS_, 0), P(LR, XS_, 0);
    P(C, 0, 0), P(C, 0, 4), LOOP(0, 0), P(XE, XS_, 0), P(LR, XS_, 0), CLOSE();
    P(LC, XS_, 0), P(ST, M, 0);
    P(C, 0, 9), P(LA, XS_, 0), P(C, 0, 8), P(LA, XS_, 0), P(XE, XS_, 0), P(LR, XS_, 0);
    PI(5), P(LA, YS_, 0), PI(6), P(LA, YS_, 0), P(LC, YS_, 0), P(LC, YS_, 0), P(C, 0, 1), P(PURE_OP_SUB, 0, 0), P(AT_, YS_, 0), P(LR, YS_, 0), NS(1);
    P(C, 0, 0), P(AT_, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(C, 0, 10), P(MUL, 0, 0), P(LC, XS_, 0), P(ADD, 0, 0), P(ST, N, 0);
    P(C, 0, 0), P(AT_, YS_, 0), P(IG, ITEM(YS_, 0), 0), P(ST, IV, 0);
    END();
    /* FULL: every register a value's as an item is put: thirteen i64s read from locals lie under an i64 appended (the
     * cells' register is the lowest's, which goes to its slot); two more, and a number appended (the cells' and the
     * bits' are the next two's); i = the fifteen, ^ed, n = xs[0], j = ys[0] */
    BEGIN();
    for (int k = 1; k <= 13; ++k) PI(INT64_C(0x1111111) * k), LS(k);
    P(C, 0, 6.5), NS(14);
    for (int k = 1; k <= 13; ++k) LL(k);
    LL(13), P(LA, YS_, 0), LL(1), LL(2), NL(14), P(LA, XS_, 0);
    for (int k = 0; k < 14; ++k) BIT(XOR_);
    P(ST, IV, 0), P(C, 0, 0), P(AT_, XS_, 0), P(IG, ITEM(XS_, 0), 0), P(ST, N, 0), P(C, 0, 0), P(AT_, YS_, 0), P(IG, ITEM(YS_, 0), 0), P(ST, JV, 0);
    END();
    /* BOOLS: a list of bools, which a number's register holds: for k in 0 .. 12 { bs.append(k < 5) } of i64s; then
     * for k in 0 .. 3 { bs.append(k < 2) } of numbers, a loop the load plans for the executor's lanes, in whose block
     * it leaves a typed buffer's instructions as they were (each append there the list's own step); less its last;
     * n = how many hold, m = bs.count */
    BEGIN();
    PI(0), PI(12), LOOP(0, INT), LL(0), PI(5), P(ICMP, PURE_LESS, 0), P(LA, BS_, 0), CLOSE();
    P(C, 0, 0), P(C, 0, 3), LOOP(3, 0), NL(3), P(C, 0, 2), P(PURE_OP_LT, 0, 0), P(LA, BS_, 0), CLOSE();
    P(XE, BS_, 0), P(LR, BS_, 0), P(C, 0, 0), NS(1), P(C, 0, 0), P(LC, BS_, 0), LOOP(2, 0);
    UNLESS(NL(2), P(AT_, BS_, 0), P(IG, ITEM(BS_, 0), 0)), NL(1), P(C, 0, 1), P(ADD, 0, 0), NS(1), THEN(), CLOSE();
    NL(1), P(ST, N, 0), P(LC, BS_, 0), P(ST, M, 0);
    END();
    CHECK(cases == LOOPS_CASES && count <= LEN(loops_code) && !depth);
    return count;
}

/* What it is for, counted in the code's length: a handler's statement written five times over is four times that
 * statement's words longer than the handler with it once. */
static void loops_lengths(Spec spec, const FN *functions) {
    enum { IV = LOOPS_I, XS_ = LOOPS_XS, YS_ = LOOPS_YS, INT = PURE_LOOP_INTEGER, AT_ = PURE_OP_INDEX_AT, BREAK_ = PURE_OP_BREAK };
#ifdef PURE_STACK_TEST
    /* (in the builds that check a step's way is 24 words longer, 30 in a loop where the work left is a register's; and a round or a BREAK that leaves the arena as it is holds it to the loop's mark.
     * A list's count less 1 as a position, statements 6 and 11: the count and the difference are integers', the verifier having noted
     * them whole, and the position is held to the count as one: 20 words fewer than as numbers) */
    static const unsigned words[] = {56, 61, 70, 79, 80, 112, 121, 33, 61, 89, 224, 154, 16 * 79, 16 * 80, 34};
#else
    static const unsigned words[] = {42, 47, 42, 55, 56, 64, 73, 9, 47, 75, 150, 110, 16 * 55, 16 * 56, 14};
#endif
    O *code = loops_code;
    for (unsigned k = 0; k < LEN(words); ++k) {
        size_t bytes[2];
        for (unsigned times = 1; times <= 5; times += 4) {
            unsigned count = functions[0].length + functions[1].length + functions[2].length, start = count, depth = 0, opened[2], at;
            PI(3), P(LA, YS_, 0), P(C, 0, 4), P(LA, XS_, 0), PI(1), LS(1), P(C, 0, 2), NS(2);
            for (unsigned t = 0; t < times; ++t) {
                if (k == 0) PI(0), PI(3), LOOP(0, INT), LL(1), LL(0), P(IADD, 0, 0), LS(1), CLOSE(); /* for i in 0 .. 3 { x = x + i } */
                if (k == 1) P(C, 0, 0), P(C, 0, 3), LOOP(0, 0), NL(2), NL(0), P(ADD, 0, 0), NS(2), CLOSE(); /* the same of numbers */
                if (k == 2) /* for i in 0 .. 3 { if i == x { break } } */
                    PI(0), PI(3), LOOP(0, INT), UNLESS(LL(0), LL(1), P(ICMP, PURE_EQUAL, 0)), P(BREAK_, 0, 0), THEN(), CLOSE();
                if (k == 3) LL(1), P(LA, YS_, 0);  /* ys.append(x) */
                if (k == 4) NL(2), P(LA, XS_, 0);  /* xs.append(y) */
                if (k == 5) LL(1), P(LA, YS_, 0), P(C, 0, 2.5), P(LA, XS_, 0);  /* ys.append(x); xs.append(2.5): an item that is a constant is the step's call */
                if (k == 6) P(C, 0, 5), P(LA, XS_, 0), P(LC, XS_, 0), P(C, 0, 1), P(PURE_OP_SUB, 0, 0), P(AT_, XS_, 0), P(LR, XS_, 0); /* xs.append(5); xs less its last */
                if (k == 7) P(C, 0, 2.5), P(LA, XS_, 0);  /* xs.append(2.5) */
                if (k == 8) LL(1), PI(3), LOOP(0, INT), LL(1), LL(0), P(IADD, 0, 0), LS(1), CLOSE(); /* for i in x .. 3 { x = x + i }: a bound that is no constant */
                if (k == 9) NL(2), P(C, 0, 3), LOOP(0, 0), NL(2), NL(0), P(ADD, 0, 0), NS(2), CLOSE(); /* the same of numbers */
                /* an item put, and one taken off, is no step where a loop's locals are chosen: x a register's through the block */
                if (k == 10) PI(0), PI(3), LOOP(0, INT), LL(1), P(LA, YS_, 0), LL(1), P(LA, YS_, 0), CLOSE(); /* for i in 0 .. 3 { ys.append(x); ys.append(x) } */
                if (k == 11) /* for i in 0 .. 3 { x = x + x; xs less its last } */
                    PI(0), PI(3), LOOP(0, INT), LL(1), LL(1), P(IADD, 0, 0), LS(1), P(LC, XS_, 0), P(C, 0, 1), P(PURE_OP_SUB, 0, 0), P(AT_, XS_, 0), P(LR, XS_, 0), CLOSE();
                /* sixteen one after another, more than there are registers: each gives back those it took */
                if (k == 12) for (int f = 0; f < 16; ++f) LL(1), P(LA, YS_, 0);
                if (k == 13) for (int f = 0; f < 16; ++f) NL(2), P(LA, XS_, 0);
                if (k == 14) LL(1), P(CALL, 2, 0), LS(1); /* x = put(x): a call of the function's own code, the item's code not written in here */
            }
            LL(1), P(ST, IV, 0);
            H one = {1, start, count - start};
            spec.in = loops_inputs, spec.ni = 1, spec.h = &one, spec.nh = 1, spec.o = code, spec.no = count;
            if (load_functions(spec, functions, 3, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted loops: statement %u: %s\n", k, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * words[k] * sizeof(uint32_t)) {
            fprintf(stderr, "emitted loops: statement %u is %zu words of code a time, not %u\n", k, (bytes[1] - bytes[0]) / 16, words[k]);
            abort();
        }
    }
}
#undef P
#undef PI
#undef LL
#undef LS
#undef NL
#undef NS
#undef BIT
#undef BEGIN
#undef END
#undef LOOP
#undef WALK
#undef CLOSE
#undef UNLESS
#undef THEN

/* Whether a text state is the same text in two apps. */
static bool texts_same(const PureApp *a, const PureApp *b, uint32_t state) {
    char first[128];
    snprintf(first, sizeof(first), "%s", state_text(a, state));
    return !strcmp(first, state_text(b, state));
}

static void emitted_loops(void) {
    enum { N = LOOPS_N, M = LOOPS_M, K = LOOPS_K, LO = LOOPS_LO, HI = LOOPS_HI, IV = LOOPS_I, JV = LOOPS_J, ILO = LOOPS_ILO, IHI = LOOPS_IHI,
           XS_ = LOOPS_XS, YS_ = LOOPS_YS, BS_ = LOOPS_BS, SAID = LOOPS_SAID, SAID2 = LOOPS_SAID2, SAID3 = LOOPS_SAID3, CASES = LOOPS_CASES };
    static const S nums[] = {{"n", 0}, {"m", 0}, {"k", 0}, {"lo", 0}, {"hi", 0}};
    static const T states[] = {{"i", PURE_STATE_I64, 0}, {"j", PURE_STATE_I64, 0}, {"ilo", PURE_STATE_I64, 0}, {"ihi", PURE_STATE_I64, 0},
                               {"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"let.ys", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1},
                               {"let.bs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 2}, {"said", 1, 0}, {"said2", 1, 0}, {"said3", 1, 0}};
    static const RF of_number[] = {{"v", 0, 0}}, of_i64[] = {{"v", 3, 0}}, of_bool[] = {{"v", 2, 0}};
    static const R records[] = {{"One", of_number, 1}, {"Big", of_i64, 1}, {"Flag", of_bool, 1}};
    static const char *const constants[] = {""};
    FN functions[3];
    unsigned count = loops_cases(functions);
    Spec spec = {nums, LEN(nums), loops_inputs, CASES, NULL, 0, loops_handlers, CASES, loops_code, count, NULL, 0, states, LEN(states),
                 constants, 1, NULL, 0, records, LEN(records), NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, functions, 3, &module_a) != PURE_OK) { fprintf(stderr, "emitted loops: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, functions, 3, &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    CHECK(module_a.list_buffer[XS_] && module_a.list_buffer[YS_] && module_a.list_buffer[BS_]);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
#define BOTH(...) for (PureApp *app = &a; app; app = app == &a ? &b : NULL) { __VA_ARGS__; }
#define SAME() (ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown && a.spent == b.spent && \
                !memcmp(a.values, b.values, (IHI + 1) * sizeof(*a.values)) && texts_same(&a, &b, SAID) && texts_same(&a, &b, SAID2) && \
                texts_same(&a, &b, SAID3))
#ifdef PURE_STACK_TEST
#define STEPPED() pure_emit_steps
#else
#define STEPPED() UINT64_C(0)
#endif
    unsigned events = 0, faults = 0;
    uint64_t ranged = 0;
    /* The bounds of an i64's loop, each pair both ways and against this C. */
    static const int64_t wholes[][2] = {{0, 3}, {0, 0}, {3, 0}, {-2, 2}, {5, 6}, {INT64_MAX - 2, INT64_MAX}, {INT64_MIN, INT64_MIN + 2},
                                        {INT64_MIN, INT64_MAX}, {INT64_MAX, INT64_MIN}, {-1, INT64_MAX}, {7, 7}, {INT64_MIN, INT64_MIN},
                                        {INT64_MAX - 1, INT64_MAX}, {-9, 0}, {0, 40}};
    for (size_t p = 0; p < LEN(wholes); ++p) {
        const int64_t low = wholes[p][0], high = wholes[p][1];
        BOTH(app->values[ILO].i64 = low, app->values[IHI].i64 = high, app->values[IV].i64 = app->values[JV].i64 = -5, app->values[N].num = -5)
        const uint64_t before = STEPPED();
        PureResult ra = press(&a, LOOPS_RANGE), rb = press(&b, LOOPS_RANGE);
        ranged += STEPPED() - before;
        int64_t acc = 0, v = 77, rounds = 0;
        for (uint64_t k = 0, n = high > low ? (uint64_t)high - (uint64_t)low : 0; k < n; ++k) {
            v = (int64_t)((uint64_t)low + k), acc ^= v ^ (rounds << 8);
            if (++rounds == 5) break;
        }
        if (!SAME() || rb != PURE_OK || b.values[IV].i64 != acc || b.values[JV].i64 != v || b.values[N].num != (double)rounds) {
            fprintf(stderr, "emitted loops: from %lld to %lld: result %d and %d, work %llu and %llu, i %lld and %lld (wanted %lld), j %lld and %lld "
                            "(wanted %lld), n %g and %g (wanted %lld)\n", (long long)low, (long long)high, ra, rb, (unsigned long long)a.work,
                    (unsigned long long)b.work, (long long)a.values[IV].i64, (long long)b.values[IV].i64, (long long)acc,
                    (long long)a.values[JV].i64, (long long)b.values[JV].i64, (long long)v, a.values[N].num, b.values[N].num, (long long)rounds);
            abort();
        }
        ++events;
    }
    /* And a number's: no whole number within 2^53, the LOOP's fault. */
    static const double numbers[][2] = {{0, 5}, {2, 2}, {5, 2}, {-3, 2}, {0.5, 3}, {0, 2.5}, {0x1p53 - 2, 0x1p53}, {0x1p53, 0x1p53 + 2},
                                        {-0x1p53, -0x1p53 + 3}, {-0.0, 3}, {0, -0.0}, {-0x1p53 - 2, 0}, {-0x1p53, 0x1p53}, {1e300, 2e300},
                                        {3, 1e15}, {-0.0, 0.0}, {-7, -6}, {0, 0x1p53 + 2}, {-0.5, -0.5}, {4, 3.5}};
    for (size_t p = 0; p < LEN(numbers); ++p) {
        const double low = numbers[p][0], high = numbers[p][1];
        BOTH(app->values[LO].num = low, app->values[HI].num = high, app->values[N].num = app->values[M].num = app->values[K].num = -5,
             app->values[IV].i64 = -5)
        const uint64_t before = STEPPED();
        PureResult ra = press(&a, LOOPS_RANGE_NUM), rb = press(&b, LOOPS_RANGE_NUM);
        ranged += STEPPED() - before;
        const bool whole_ = fabs(low) <= 0x1p53 && fabs(high) <= 0x1p53 && low == floor(low) && high == floor(high);
        double acc = 0, v = 77, first = -5;
        int64_t rounds = 0;
        for (uint64_t k = 0, n = whole_ && high > low ? (uint64_t)(high - low) : 0; k < n; ++k) {
            v = k ? low + (double)k : low, first = k ? first : v, acc = acc + v + (double)rounds;
            if (++rounds == 5) break;
        }
        bool right = whole_ ? rb == PURE_OK && !memcmp(&b.values[N].num, &acc, 8) && !memcmp(&b.values[K].num, &v, 8) &&
                                  !memcmp(&b.values[M].num, &first, 8) && b.values[IV].i64 == rounds
                            : rb != PURE_OK && b.fault == PURE_FAULT_LIMIT && b.values[N].num == -5;
        if (!SAME() || !right) {
            fprintf(stderr, "emitted loops: from %.17g to %.17g: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, n %.17g and %.17g "
                            "(wanted %.17g), k %.17g and %.17g (wanted %.17g), m %.17g and %.17g (wanted %.17g)\n", low, high, ra, rb, a.fault,
                    (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, (unsigned long long)a.work, (unsigned long long)b.work, a.values[N].num,
                    b.values[N].num, acc, a.values[K].num, b.values[K].num, v, a.values[M].num, b.values[M].num, first);
            abort();
        }
        ++events, faults += !whole_;
    }
    /* The answers of the others, as this C computes them. */
    struct { bool has_i, has_j, has_n, has_m, has_k, limit; int64_t i, j; double n, m, k; } wanted[CASES] = {{0}};
    int64_t acc = 0, x, y, z;
    double s = 0;
    uint64_t bits = 0;
    for (int64_t v = 0; v < 3; ++v) bits = bits << 3 ^ (uint64_t)v;
    for (int64_t v = -2; v < 2; ++v) bits = bits << 3 ^ (uint64_t)v;
    bits ^= (uint64_t)INT64_MIN, bits ^= (uint64_t)(INT64_MIN + 1);
    for (int64_t v = 0; v <= 70000; ++v) bits ^= (uint64_t)v;
    bits += 2 + 3 + 4 + 5;
    for (int64_t v = -5; v < 2; ++v) bits ^= (uint64_t)v;
    for (x = 0; x < 5; ++x) s = s + (double)x;
    for (x = -3; x < 2; ++x) s = s * 2 + (double)x;
    for (x = 0; x < 3; ++x) s = s + (double)x;
    for (x = 1; x < 4; ++x) s = s + (double)x;
    for (x = -2; x < 1; ++x) s = s * 2 + (double)x;
    for (x = 0; x <= 2; ++x) s = s + (double)x;
    s = s + (0x1p53 - 2 - 0x1p53) + (0x1p53 - 1 - 0x1p53);
    wanted[LOOPS_KNOWN].has_i = wanted[LOOPS_KNOWN].has_j = wanted[LOOPS_KNOWN].has_n = wanted[LOOPS_KNOWN].has_m = wanted[LOOPS_KNOWN].has_k = true;
    wanted[LOOPS_KNOWN].i = (int64_t)bits, wanted[LOOPS_KNOWN].j = INT64_MIN + 1, wanted[LOOPS_KNOWN].n = s, wanted[LOOPS_KNOWN].m = -0.0,
    wanted[LOOPS_KNOWN].k = 0x1p53 - 1;
    wanted[LOOPS_LIMIT_A].limit = wanted[LOOPS_LIMIT_B].limit = wanted[LOOPS_LIMIT_C].limit = true;
    s = 0;
    int64_t called[2] = {0, 0};
    for (int c = 0; c < 2; ++c)
        for (int64_t k = c ? 7 : 5, a_ = 0; a_ < 3; ++a_) {
            called[c] += (k + a_) * (k + a_);
            for (int64_t b_ = 0; b_ < 2; ++b_) called[c] += (b_ + k) * (b_ + k);
        }
    wanted[LOOPS_MARKS].has_i = true, wanted[LOOPS_MARKS].i = called[0] + called[1] * 1000;
    for (acc = 0, x = 0; x < 4; ++x) {
        for (y = 0; y < 5; ++y) {
            for (z = 0; z < 6 && z != 3; ++z) acc += x * 100 + y * 10 + z;
            if (y == x) break;
        }
        if (x == 2) break;
    }
    wanted[LOOPS_DEEP].has_i = true, wanted[LOOPS_DEEP].i = acc * 1000 + x * 100 + y * 10 + z;
    wanted[LOOPS_WALKS].has_n = true, wanted[LOOPS_WALKS].n = (1 + 2 + 3) + (1 + 0) + (1 + 1) + (1 + 2 + 3 + 4);
    for (int a_ = 0; a_ < 4; ++a_) {
        for (int b_ = 0; b_ < 3; ++b_) s = s + a_ * b_ + 0.25;
        s = s + 2 + a_;
    }
    wanted[LOOPS_APART].has_n = true, wanted[LOOPS_APART].n = s + 3;
    wanted[LOOPS_LONG].has_i = true, wanted[LOOPS_LONG].i = 2 * (0 + 1 + 2 + 1030);
    double filled[120];
    for (int k = 0; k < 40; ++k) filled[3 * k] = k * 1.5, filled[3 * k + 1] = 2.5, filled[3 * k + 2] = k;
    for (s = 0, x = 0; x < 120; ++x) s = s + filled[x] * (double)(x + 1);
    wanted[LOOPS_FILL].has_n = wanted[LOOPS_FILL].has_m = true, wanted[LOOPS_FILL].n = s, wanted[LOOPS_FILL].m = 120;
    for (acc = 0, x = 0; x < 99; ++x) acc ^= (x < 90 ? x % 3 == 0 ? x / 3 : x % 3 == 1 ? -7 : (x / 3) & 3 : (x - 90) * (x - 90)) + x * 1000;
    wanted[LOOPS_FILL_I64].has_i = wanted[LOOPS_FILL_I64].has_j = wanted[LOOPS_FILL_I64].has_m = true;
    wanted[LOOPS_FILL_I64].i = acc, wanted[LOOPS_FILL_I64].j = 4, wanted[LOOPS_FILL_I64].m = 99;
    wanted[LOOPS_DROPS].has_i = wanted[LOOPS_DROPS].has_n = wanted[LOOPS_DROPS].has_m = true, wanted[LOOPS_DROPS].i = 5, wanted[LOOPS_DROPS].n = 91,
    wanted[LOOPS_DROPS].m = 0;
    for (acc = 0, x = 1; x <= 13; ++x) acc ^= INT64_C(0x1111111) * x;
    wanted[LOOPS_FULL].has_i = wanted[LOOPS_FULL].has_j = wanted[LOOPS_FULL].has_n = true;
    wanted[LOOPS_FULL].i = acc ^ INT64_C(0x1111111) ^ INT64_C(0x1111111) * 2, wanted[LOOPS_FULL].j = INT64_C(0x1111111) * 13, wanted[LOOPS_FULL].n = 6.5;
    wanted[LOOPS_BOOLS].has_n = wanted[LOOPS_BOOLS].has_m = true, wanted[LOOPS_BOOLS].n = 7, wanted[LOOPS_BOOLS].m = 14;
    /* Each as the lists are first met (no column yet: its first item is the step's), again (the column of the event
     * before), and with the lists not held as buffers (each item the step's: the pin taken off here). */
    uint64_t steps[3][CASES] = {{0}};
    for (unsigned round = 0; round < 3; ++round) {
        BOTH(app->lists[XS_]->pinned = app->lists[YS_]->pinned = app->lists[BS_]->pinned = round < 2)
        for (uint32_t k = LOOPS_KNOWN; k < CASES; ++k) {
            BOTH(app->values[N].num = app->values[M].num = app->values[K].num = -5, app->values[IV].i64 = app->values[JV].i64 = -5)
            const uint64_t before = STEPPED();
            PureResult ra = press(&a, k), rb = press(&b, k);
            steps[round][k] = STEPPED() - before;
            bool right = rb == PURE_OK && (!wanted[k].has_i || b.values[IV].i64 == wanted[k].i) && (!wanted[k].has_j || b.values[JV].i64 == wanted[k].j) &&
                         (!wanted[k].has_n || b.values[N].num == wanted[k].n) && (!wanted[k].has_m || !memcmp(&b.values[M].num, &wanted[k].m, 8)) &&
                         (!wanted[k].has_k || b.values[K].num == wanted[k].k);
            if (wanted[k].limit) right = rb != PURE_OK && b.fault == PURE_FAULT_LIMIT && b.values[N].num == -5, faults += right;
            if (k == LOOPS_MARKS) {
                char first[32], third[32], last[32];
                snprintf(first, sizeof(first), "%lld", (long long)LOOPS_TEXT), snprintf(third, sizeof(third), "%lld", (long long)LOOPS_TEXT - 1);
                snprintf(last, sizeof(last), "%lld", (long long)called[1]);
                right = right && !strcmp(state_text(&b, SAID), first) && !strcmp(state_text(&b, SAID3), third) && !strcmp(state_text(&b, SAID2), last);
            }
            if (!SAME() || !right) {
                fprintf(stderr, "emitted loops: case %u (instruction %u), round %u: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, "
                                "grown %lld and %lld, i %lld and %lld (wanted %lld), j %lld and %lld, n %.17g and %.17g (wanted %.17g), m %g and %g\n",
                        (unsigned)k, (unsigned)loops_handlers[k].start, round, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                        (unsigned long long)a.work, (unsigned long long)b.work, (long long)a.grown, (long long)b.grown, (long long)a.values[IV].i64,
                        (long long)b.values[IV].i64, (long long)wanted[k].i, (long long)a.values[JV].i64, (long long)b.values[JV].i64, a.values[N].num,
                        b.values[N].num, wanted[k].n, a.values[M].num, b.values[M].num);
                abort();
            }
            ++events;
        }
    }
    BOTH(app->lists[XS_]->pinned = app->lists[YS_]->pinned = app->lists[BS_]->pinned = true)
    /* (a BREAK left the arena as its loop began it, 400 times: no text of the 400 is held past its loop) */
    CHECK(a.arena.capacity == b.arena.capacity && a.arena.capacity <= 4096);
#ifdef PURE_STACK_TEST
    /* The steps the emitted code called. A count's loop and its BREAK are none: the bounds' handlers, DEEP, APART and
     * LONG call no step at all (the runtime's opening of LONG's long loop is no instruction's step), MARKS and BREAKS
     * the texts' alone (a NUM_TEXT and a TEXT_SET: twice in MARKS' handler and in each of its functions' eighteen
     * rounds, once in each of the 400 loops), WALKS its 23 ROWs and its literals' six items. An item that is a
     * constant is a step wherever it is put (FILL's 40 and FILL_I64's 30 in their loops, DROPS' ten); any other the
     * code puts is a step where the list has no column yet or its column no room (the first event: ys's column grown
     * in FILL_I64, its first WALKS' literal's, and the first item a call of put puts, in a new list that is the
     * call's own; xs's grown in FILL, bs's first in BOOLS), and none else: FILL's other 80 are its texts made and
     * read, DROPS' other six its INDEX_LASTs, BOOLS' 4 an INDEX_LAST and the appends of the loop left to the lanes.
     * With the lists not held as buffers each item appended, taken off and read is a step, but what a call of put
     * puts: its list is held as one whatever the handler's is. */
    static const uint64_t stepped[3][LOOPS_CASES] = {{0, 0, 0, 0, 0, 0, 40, 800, 0, 29, 0, 0, 121, 32, 16, 0, 5}, {0, 0, 0, 0, 0, 0, 40, 800, 0, 29, 0, 0, 120, 30, 16, 0, 4},
                                                     {0, 0, 0, 0, 0, 0, 40, 800, 0, 23 + 6 + 23, 0, 0, 80 + 120 + 120, 99 + 99, 6 + 10 + 8 + 2, 2 + 2, 4 + 12 + 1 + 14}};
    for (unsigned round = 0; made && round < 3; ++round)
        for (unsigned k = 0; k < CASES; ++k)
            if (steps[round][k] != stepped[round][k]) {
                fprintf(stderr, "emitted loops: case %u, round %u: the emitted code called %llu steps, not %llu\n", k, round,
                        (unsigned long long)steps[round][k], (unsigned long long)stepped[round][k]);
                abort();
            }
    CHECK(!ranged);
#else
    (void)steps, (void)ranged;
#endif
    /* Under every work budget: the same result, fault, place, work, what is held and states. */
    unsigned passed = 0;
    BOTH(app->values[ILO].i64 = -3, app->values[IHI].i64 = INT64_MAX, app->values[LO].num = -0.0, app->values[HI].num = 0x1p53)
    for (uint64_t budget = 1; budget <= 700; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (uint32_t k = 0; k < CASES; ++k) {
            PureResult ra = press(&a, k), rb = press(&b, k);
            if (!SAME()) {
                fprintf(stderr, "emitted loops: case %u under %llu of work: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu\n", (unsigned)k,
                        (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, (unsigned long long)a.work,
                        (unsigned long long)b.work);
                abort();
            }
            passed += ra == PURE_OK, ++events, faults += ra != PURE_OK;
        }
    }
    CHECK(passed > 700 && passed < 700 * CASES);
    pure_app_work(&a, 0), pure_app_work(&b, 0);
    /* Under memory budgets, of every size an item more or less: the fault at the item that passes it. */
    unsigned held = 0;
    for (size_t memory = 1; memory <= 1000; memory += memory < 64 ? 1 : 8) {
        pure_app_memory(&a, memory), pure_app_memory(&b, memory);
        for (uint32_t k = LOOPS_WALKS; k < CASES; k += k == LOOPS_WALKS ? LOOPS_FILL - LOOPS_WALKS : 1) {
            PureResult ra = press(&a, k), rb = press(&b, k);
            if (!SAME() || (ra != PURE_OK && a.fault != PURE_FAULT_MEMORY)) {
                fprintf(stderr, "emitted loops: case %u under %zu bytes: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, grown %lld and %lld\n",
                        (unsigned)k, memory, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, (unsigned long long)a.work,
                        (unsigned long long)b.work, (long long)a.grown, (long long)b.grown);
                abort();
            }
            held += ra == PURE_OK, ++events, faults += ra != PURE_OK;
        }
    }
    CHECK(held > 100 && faults > 100);
    pure_app_memory(&a, 0), pure_app_memory(&b, 0);
#undef BOTH
#undef SAME
#undef STEPPED
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_b);
    pure_module_release(&module_a);
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (made) loops_lengths(spec, functions);
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_loops\":{\"cases\":%u,\"events\":%u,\"faults\":%u,\"passed\":%u,\"held\":%u}}\n", (unsigned)CASES, events, faults, passed, held);
}

/* A number's MOD and FLOORDIV in the emitted code (docs/design/030). By a constant power of two from 1 to 2^971: of any
 * number, a product with the constant's inverse and its floor, no division, no way out. Else of two whole numbers below
 * 2^53 in size the code's own integer division (a zero's sign as the runtime has it), and of any other pair the
 * executor's step, come to from the stencil, the registers after it as the stencil's own way leaves them. And CLAMP,
 * whose code is whole. Each handler reads x, y, z and i from the states (nothing of them is known as the module loads)
 * and is run both ways on each of a list of them: the same result, fault, place, work and states' bytes, and the answer
 * this C computes with the runtime's meanings (pure_op_number, pure_op_clamp); under every work budget too. In the
 * checking builds the steps the emitted code calls are counted: one for each MOD or FLOORDIV of a pair that is not
 * whole whose divisor is no such constant, and no other (but the two each of the last four handlers asks for). */
enum { WHOLES_N, WHOLES_X, WHOLES_Y, WHOLES_Z, WHOLES_I, WHOLES_CASES = 42 };
typedef struct { double n; int64_t i; PureFault fault; unsigned slow; } Wholes;
static O wholes_code[960];
static H wholes_handlers[WHOLES_CASES];
static I wholes_inputs[WHOLES_CASES];
static char wholes_names[WHOLES_CASES][8], wholes_keys[WHOLES_CASES][12];

static bool wholes_op(Wholes *w, uint8_t op, double a, double b, double *out) {
    w->slow += (op == PURE_OP_MOD || op == PURE_OP_FLOORDIV) && b != 0 && !whole_pair(a, b);
    return (w->fault = pure_op_number(op, a, b, out)) == PURE_FAULT_NONE;
}
static bool wholes_clamp(Wholes *w, double v, double low, double high, double *out) {
    w->fault = pure_op_clamp(low, high, &v);
    *out = v;
    return w->fault == PURE_FAULT_NONE;
}

/* What handler k leaves in n and in i, the fault it ends in, and how many of its divisions were of pairs not whole. */
static Wholes wholes_wanted(unsigned k, double x, double y, double z, int64_t i) {
    Wholes w = {.n = 0.5, .i = i}; /* (n is 0.5 before each: 8 and 35 write it as it was) */
    double a = 0, b = 0, l1 = x, l2 = y, l3 = z, acc = 0;
    int64_t t = i;
#define OP(op, left, right, out) \
    do { \
        if (!wholes_op(&w, PURE_OP_##op, (left), (right), &(out))) return w; \
    } while (0)
#define HELD(v, low, high, out) \
    do { \
        if (!wholes_clamp(&w, (v), (low), (high), &(out))) return w; \
    } while (0)
#define BY(op, left, right, out) /* by a constant power of two: no step, whatever the dividend */ \
    do { \
        if ((w.fault = pure_op_number(PURE_OP_##op, (left), (right), &(out))) != PURE_FAULT_NONE) return w; \
    } while (0)
    switch (k) {
    case 0: OP(MOD, x, y, w.n); break;
    case 1: OP(FLOORDIV, x, y, w.n); break;
    case 2: OP(MOD, x, 7, w.n); break;
    case 3: OP(FLOORDIV, x, -3, w.n); break;
    case 4: OP(MOD, 1000003, y, w.n); break;
    case 5: OP(FLOORDIV, -1000003, y, w.n); break;
    case 6: OP(MOD, x, 2.5, w.n); break;
    case 7:
        OP(MOD, x, y, a);
        OP(FLOORDIV, x, y, b);
        OP(MUL, b, 3, b);
        OP(ADD, a, b, w.n);
        break;
    case 8:
        OP(MOD, x, y, a);
        if ((w.fault = pure_op_i64_from(a, &t)) != PURE_FAULT_NONE || (w.fault = pure_op_i64(PURE_OP_I64_ADD, i & 0xFF, t, &w.i)) != PURE_FAULT_NONE)
            return w;
        break;
    case 9: HELD(x, y, z, w.n); break;
    case 10: HELD(x, 0, 255, w.n); break;
    case 11:
        HELD(x, y, z, a);
        OP(MUL, a, 2, a);
        HELD(a, y, z, w.n);
        break;
    case 12:
        if (x < y) OP(MOD, x, y, w.n);
        else OP(FLOORDIV, x, y, w.n);
        break;
    case 13:
        a = 3;
        if (z != 0) OP(MOD, x, y, a);
        OP(ADD, 100, a, w.n);
        break;
    case 14:
        for (int r = 0; r < 6; ++r) {
            OP(MOD, l1, l2, l1);
            OP(MUL, r, 1000, a);
            OP(ADD, l1, a, l1);
            OP(ADD, l2, 2, l2);
        }
        OP(MUL, l1, 4096, a);
        OP(ADD, a, l2, w.n);
        break;
    case 15:
        for (int r = 0; r < 5; ++r) {
            OP(MOD, l1, l2, l2);
            OP(ADD, l2, 5, l2);
            OP(FLOORDIV, l1, l2, l1);
            OP(MUL, l1, 3, l1);
            OP(ADD, l1, r, l1);
            OP(ADD, l1, 100, l1);
        }
        OP(MUL, l1, 4096, a);
        OP(ADD, a, l2, w.n);
        break;
    case 16:
        for (int r = 0; r < 4; ++r) {
            OP(MOD, l3, l3, l3);
            OP(ADD, acc, l3, acc);
            OP(ADD, l3, r, l3);
            OP(ADD, l3, 1, l3);
            OP(FLOORDIV, l3, l3, l3);
            OP(ADD, acc, l3, acc);
            OP(ADD, l3, z, l3);
        }
        OP(MUL, acc, 8, a);
        OP(ADD, a, l3, w.n);
        break;
    case 17:
        for (int r = 0; r < 6; ++r) {
            OP(MUL, r, 5, a);
            OP(ADD, r, 1, b);
            OP(MOD, b, y, b);
            OP(ADD, a, b, a);
            OP(ADD, acc, a, acc);
            if ((w.fault = pure_op_i64(PURE_OP_I64_ADD, t, 3, &t)) != PURE_FAULT_NONE) return w;
        }
        w.n = acc, w.i = t;
        break;
    case 18:
        for (int r = 0; r < 5; ++r) {
            OP(SUB, y, r, a);
            OP(MOD, x, a, a);
            OP(ADD, acc, a, acc);
        }
        w.n = acc;
        break;
    case 19:
        for (int r = 0; r < 4; ++r) {
            OP(FLOORDIV, l1, l2, a);
            OP(ADD, acc, a, acc);
            OP(DIV, l2, 1e100, l2);
        }
        w.n = acc;
        break;
    case 20:
        for (int r = 0; r < 5; ++r) {
            OP(FLOORDIV, l1, l2, a);
            OP(MOD, l1, l2, b);
            OP(ADD, a, b, l1);
            OP(ADD, l2, 1, l2);
        }
        OP(MUL, l1, 64, a);
        OP(ADD, a, l2, w.n);
        break;
    case 21:
        for (int r = 0; r < 5; ++r) {
            HELD(l1, l2, l3, l1);
            HELD(r, l2, l3, l2);
            OP(ADD, r, 3, a);
            HELD(a, l2, l3, l3);
            OP(ADD, l1, r, l1);
        }
        OP(MUL, l2, 16, a);
        OP(ADD, l1, a, a);
        OP(MUL, l3, 256, b);
        OP(ADD, a, b, w.n);
        break;
    case 22: BY(FLOORDIV, x, 8, w.n); break;
    case 23: BY(MOD, x, 8, w.n); break;
    case 24: BY(FLOORDIV, x, 1, w.n); break;
    case 25: BY(MOD, x, 1, w.n); break;
    case 26: BY(FLOORDIV, x, 0x1p971, w.n); break;
    case 27: BY(MOD, x, 0x1p971, w.n); break;
    case 28: OP(MOD, x, 0x1p972, w.n); break;
    case 29: OP(MOD, x, 0.5, w.n); break;
    case 30: OP(FLOORDIV, x, -8, w.n); break;
    case 31:
        for (int r = 0; r < 6; ++r) {
            BY(MOD, l1, 8, a);
            OP(ADD, acc, a, acc);
            BY(FLOORDIV, l1, 8, l1);
        }
        OP(MUL, acc, 4096, a);
        OP(ADD, a, l1, w.n);
        break;
    case 32:
        for (int r = 0; r < 5; ++r) {
            BY(MOD, l1, 16, l1);
            OP(MUL, l1, 3, l1);
            OP(ADD, l1, l2, l1);
        }
        w.n = l1;
        break;
    case 33:
        BY(MOD, x, 8, a);
        BY(FLOORDIV, x, 8, b);
        OP(MUL, b, 3, b);
        OP(ADD, a, b, w.n);
        break;
    case 34:
        if (x < y) BY(MOD, x, 8, w.n);
        else BY(FLOORDIV, x, 8, w.n);
        break;
    case 35:
        BY(FLOORDIV, x, 8, a);
        if ((w.fault = pure_op_i64_from(a, &t)) != PURE_FAULT_NONE || (w.fault = pure_op_i64(PURE_OP_I64_ADD, i & 0xFF, t, &w.i)) != PURE_FAULT_NONE)
            return w;
        break;
    case 36: OP(FLOORDIV, x, 6, w.n); break;
    case 37: OP(MOD, x, 0x1.0000000000001p3, w.n); break;
    case 38:
        w.slow += 2; /* (y to a text and read again) */
        OP(FLOORDIV, x, 8, w.n);
        break;
    case 39: case 40: default: /* (then y to a text and read again, and the result added to itself) */
        if (k == 39) BY(MOD, x, 8, a);
        else if (k == 40) OP(FLOORDIV, x, y, a);
        else HELD(x, y, z, a);
        w.slow += 2;
        OP(ADD, a, a, w.n);
        break;
    }
#undef OP
#undef HELD
#undef BY
    return w;
}

#define P(...) (code[count++] = (O){__VA_ARGS__})
#define PI(v) (code[count++] = IC(v))
#define LL(slot) P(PURE_OP_LOCAL_LOAD, I64_LOCAL(slot), 0)
#define LS(slot) P(PURE_OP_LOCAL_STORE, I64_LOCAL(slot), 0)
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define NUM(v) P(C, 0, (v))
#define X() P(L, WHOLES_X, 0)
#define Y() P(L, WHOLES_Y, 0)
#define Z() P(L, WHOLES_Z, 0)
#define OP(op) P(PURE_OP_##op, 0, 0)
#define BEGIN() (snprintf(wholes_names[cases], 8, "c%u", cases), wholes_key(wholes_keys[cases], cases), \
                 wholes_inputs[cases] = (I){wholes_names[cases], wholes_keys[cases], 0, NULL, 0}, wholes_handlers[cases] = (H){2 * cases + 1, count, 0})
#define END() (P(ST, WHOLES_N, 0), wholes_handlers[cases].length = count - wholes_handlers[cases].start, ++cases)
#define LOOP(rounds) (NUM(0), NUM(rounds), opened = count, P(PURE_OP_LOOP, 0, 0))
#define CLOSE() (code[opened].arg |= (count - opened - 1) << 16)
static void wholes_key(char out[12], unsigned k) { /* an input's key: the letters, the digits, and six more */
    static const char *const more[] = {"ArrowUp", "Home", "Space", "Delete", "ArrowDown", "Backspace"};
    if (k < 26) snprintf(out, 12, "Key%c", 'A' + (int)k);
    else if (k < 36) snprintf(out, 12, "Digit%c", '0' + (int)k - 26);
    else snprintf(out, 12, "%s", more[k - 36]);
}
static unsigned wholes_cases(void) {
    O *code = wholes_code;
    unsigned count = 0, cases = 0, opened, at, other;
    BEGIN(), X(), Y(), OP(MOD), END();                            /* 0 n = x mod y */
    BEGIN(), X(), Y(), OP(FLOORDIV), END();                       /* 1 n = x // y */
    BEGIN(), X(), NUM(7), OP(MOD), END();                         /* 2 n = x mod 7 */
    BEGIN(), X(), NUM(-3), OP(FLOORDIV), END();                   /* 3 n = x // -3 */
    BEGIN(), NUM(1000003), Y(), OP(MOD), END();                   /* 4 n = 1000003 mod y */
    BEGIN(), NUM(-1000003), Y(), OP(FLOORDIV), END();             /* 5 n = -1000003 // y */
    BEGIN(), X(), NUM(2.5), OP(MOD), END();                       /* 6 n = x mod 2.5: the step, whatever x */
    /* 7 n = x mod y + x // y * 3: the remainder in a register under the quotient's operands */
    BEGIN(), X(), Y(), OP(MOD), X(), Y(), OP(FLOORDIV), NUM(3), OP(MUL), OP(ADD), END();
    /* 8 i = (i & 0xFF) + the i64 of x mod y: an i64's operation waits as the remainder is made (n is written as it was) */
    BEGIN(), P(L, WHOLES_I, 0), PI(0xFF), P(BITS, PURE_BITS_AND, 0), X(), Y(), OP(MOD), P(IFROM, 0, 0), P(IADD, 0, 0), P(ST, WHOLES_I, 0);
    P(L, WHOLES_N, 0), END();
    BEGIN(), X(), Y(), Z(), OP(CLAMP), END();                     /* 9 n = x held within y and z */
    BEGIN(), X(), NUM(0), NUM(255), OP(CLAMP), END();             /* 10 n = x held within 0 and 255 */
    BEGIN(), X(), Y(), Z(), OP(CLAMP), NUM(2), OP(MUL), Y(), Z(), OP(CLAMP), END(); /* 11 n = twice that, held again */
    /* 12 n = x < y ? x mod y : x // y: each made in the register the place they meet has it in */
    BEGIN(), X(), Y(), OP(LT), at = count, P(JZ, 0, 0), X(), Y(), OP(MOD), other = count, P(JMP, 0, 0);
    code[at].arg = count, X(), Y(), OP(FLOORDIV), code[other].arg = count, END();
    /* 13 n = 100 + (z != 0 ? x mod y : 3): a value under the remainder across the place */
    BEGIN(), NUM(100), Z(), NUM(0), OP(NE), at = count, P(JZ, 0, 0), X(), Y(), OP(MOD), other = count, P(JMP, 0, 0);
    code[at].arg = count, NUM(3), code[other].arg = count, OP(ADD), END();
    /* 14 a = x; b = y; for k in 0 .. 6 { a = a mod b; a = a + k * 1000; b = b + 2 }; n = a * 4096 + b: the remainder
     * made in the register of the local it is stored to, which is its left operand's */
    BEGIN(), X(), NS(1), Y(), NS(2), LOOP(6), NL(1), NL(2), OP(MOD), NS(1), NL(1), NL(0), NUM(1000), OP(MUL), OP(ADD), NS(1);
    NL(2), NUM(2), OP(ADD), NS(2), CLOSE(), NL(1), NUM(4096), OP(MUL), NL(2), OP(ADD), END();
    /* 15 for k in 0 .. 5 { b = a mod b; b = b + 5; a = a // b; a = a * 3 + k + 100 }: in its right operand's, and the
     * quotient in its left's */
    BEGIN(), X(), NS(1), Y(), NS(2), LOOP(5), NL(1), NL(2), OP(MOD), NS(2), NL(2), NUM(5), OP(ADD), NS(2), NL(1), NL(2), OP(FLOORDIV), NS(1);
    NL(1), NUM(3), OP(MUL), NL(0), OP(ADD), NUM(100), OP(ADD), NS(1), CLOSE(), NL(1), NUM(4096), OP(MUL), NL(2), OP(ADD), END();
    /* 16 c = z; for k in 0 .. 4 { c = c mod c; acc += c; c = c + k + 1; c = c // c; acc += c; c = c + z }: both
     * operands the register the result is made in */
    BEGIN(), Z(), NS(3), NUM(0), NS(4), LOOP(4), NL(3), NL(3), OP(MOD), NS(3), NL(4), NL(3), OP(ADD), NS(4);
    NL(3), NL(0), OP(ADD), NUM(1), OP(ADD), NS(3), NL(3), NL(3), OP(FLOORDIV), NS(3), NL(4), NL(3), OP(ADD), NS(4), NL(3), Z(), OP(ADD), NS(3);
    CLOSE(), NL(4), NUM(8), OP(MUL), NL(3), OP(ADD), END();
    /* 17 w = i; b = y; for k in 0 .. 6 { acc = acc + k * 5 + (k + 1) mod b; w = w + 3 }; n = acc; i = w: a value in a
     * register and the locals a loop keeps (numbers' and an i64's) around the step */
    BEGIN(), NUM(0), NS(4), P(L, WHOLES_I, 0), LS(5), Y(), NS(2), LOOP(6), NL(4), NL(0), NUM(5), OP(MUL), NL(0), NUM(1), OP(ADD), NL(2), OP(MOD);
    OP(ADD), OP(ADD), NS(4), LL(5), PI(3), P(IADD, 0, 0), LS(5), CLOSE(), LL(5), P(ST, WHOLES_I, 0), NL(4), END();
    /* 18 b = y; for k in 0 .. 5 { acc = acc + x mod (b - k) }: the divisor 0 at a round */
    BEGIN(), NUM(0), NS(4), Y(), NS(2), LOOP(5), NL(4), X(), NL(2), NL(0), OP(SUB), OP(MOD), OP(ADD), NS(4), CLOSE(), NL(4), END();
    /* 19 for k in 0 .. 4 { acc = acc + a // b; b = b / 1e100 }: a quotient past a number's range, the step's fault */
    BEGIN(), X(), NS(1), Y(), NS(2), NUM(0), NS(4), LOOP(4), NL(4), NL(1), NL(2), OP(FLOORDIV), OP(ADD), NS(4), NL(2), NUM(1e100), OP(DIV), NS(2);
    CLOSE(), NL(4), END();
    /* 20 for k in 0 .. 5 { a = a // b + a mod b; b = b + 1 }: the quotient in a register under the remainder's
     * operands, which are the locals as they were read */
    BEGIN(), X(), NS(1), Y(), NS(2), LOOP(5), NL(1), NL(2), OP(FLOORDIV), NL(1), NL(2), OP(MOD), OP(ADD), NS(1), NL(2), NUM(1), OP(ADD), NS(2);
    CLOSE(), NL(1), NUM(64), OP(MUL), NL(2), OP(ADD), END();
    /* 21 a = x; b = y; c = z; for k in 0 .. 5 { a = a held within b and c; b = k held within b and c;
     * c = k + 3 held within b and c; a = a + k }; n = a + b * 16 + c * 256: made in the register of each operand */
    BEGIN(), X(), NS(1), Y(), NS(2), Z(), NS(3), LOOP(5), NL(1), NL(2), NL(3), OP(CLAMP), NS(1), NL(0), NL(2), NL(3), OP(CLAMP), NS(2);
    NL(0), NUM(3), OP(ADD), NL(2), NL(3), OP(CLAMP), NS(3), NL(1), NL(0), OP(ADD), NS(1), CLOSE();
    NL(1), NL(2), NUM(16), OP(MUL), OP(ADD), NL(3), NUM(256), OP(MUL), OP(ADD), END();
    BEGIN(), X(), NUM(8), OP(FLOORDIV), END();                    /* 22 n = x // 8: by a constant power of two */
    BEGIN(), X(), NUM(8), OP(MOD), END();                         /* 23 n = x mod 8 */
    BEGIN(), X(), NUM(1), OP(FLOORDIV), END();                    /* 24 n = x // 1: the least of them */
    BEGIN(), X(), NUM(1), OP(MOD), END();                         /* 25 n = x mod 1 */
    BEGIN(), X(), NUM(0x1p971), OP(FLOORDIV), END();              /* 26 n = x // 2^971: the most */
    BEGIN(), X(), NUM(0x1p971), OP(MOD), END();                   /* 27 n = x mod 2^971 */
    /* 28 n = x mod 2^972: past them (of the most negative number the multiple of 2^972 under it is no number), and no
     * whole pair: the step */
    BEGIN(), X(), NUM(0x1p972), OP(MOD), END();
    BEGIN(), X(), NUM(0.5), OP(MOD), END();                       /* 29 n = x mod 0.5: under them: the step */
    BEGIN(), X(), NUM(-8), OP(FLOORDIV), END();                   /* 30 n = x // -8: not one of them: as any pair */
    /* 31 a = x; for k in 0 .. 6 { acc = acc + a mod 8; a = a // 8 }; n = acc * 4096 + a: the quotient made in the
     * register of the local it is stored to, its dividend's */
    BEGIN(), X(), NS(1), NUM(0), NS(4), LOOP(6), NL(4), NL(1), NUM(8), OP(MOD), OP(ADD), NS(4), NL(1), NUM(8), OP(FLOORDIV), NS(1), CLOSE();
    NL(4), NUM(4096), OP(MUL), NL(1), OP(ADD), END();
    /* 32 a = x; b = y; for k in 0 .. 5 { a = a mod 16; a = a * 3 + b }; n = a: and the remainder */
    BEGIN(), X(), NS(1), Y(), NS(2), LOOP(5), NL(1), NUM(16), OP(MOD), NS(1), NL(1), NUM(3), OP(MUL), NL(2), OP(ADD), NS(1), CLOSE(), NL(1), END();
    /* 33 n = x mod 8 + x // 8 * 3: the remainder in a register under the quotient's operands */
    BEGIN(), X(), NUM(8), OP(MOD), X(), NUM(8), OP(FLOORDIV), NUM(3), OP(MUL), OP(ADD), END();
    /* 34 n = x < y ? x mod 8 : x // 8: each made in the register the place they meet has it in */
    BEGIN(), X(), Y(), OP(LT), at = count, P(JZ, 0, 0), X(), NUM(8), OP(MOD), other = count, P(JMP, 0, 0);
    code[at].arg = count, X(), NUM(8), OP(FLOORDIV), code[other].arg = count, END();
    /* 35 i = (i & 0xFF) + the i64 of x // 8: an i64's operation waits across the quotient (n is written as it was) */
    BEGIN(), P(L, WHOLES_I, 0), PI(0xFF), P(BITS, PURE_BITS_AND, 0), X(), NUM(8), OP(FLOORDIV), P(IFROM, 0, 0), P(IADD, 0, 0), P(ST, WHOLES_I, 0);
    P(L, WHOLES_N, 0), END();
    /* 36 n = x // 6; 37 n = x mod 8 and its last bit: a constant whose fraction is its first bit alone, or its last, is no
     * power of two */
    BEGIN(), X(), NUM(6), OP(FLOORDIV), END();
    BEGIN(), X(), NUM(0x1.0000000000001p3), OP(MOD), END();
    /* 38 n = x // 8, steps called between the 8 and the quotient (y to a text and read again, written to n): the 8 is in
     * its slot as the quotient is made, a value as any other and no constant the code may take the inverse of */
    BEGIN(), X(), NUM(8), Y(), OP(NUM_TEXT), OP(NUM_PARSE), P(ST, WHOLES_N, 0), OP(FLOORDIV), END();
    /* 39, 40, 41 n = twice x mod 8, twice x // y, twice x held within y and z: the result added to a copy of itself after
     * steps (y to a text and read again, written to n). The result is in its slot as it is copied, and a value read from
     * its slot is read by the kind it was said to be (a number's register, as the sum takes it) */
    BEGIN(), X(), NUM(8), OP(MOD), Y(), OP(NUM_TEXT), OP(NUM_PARSE), P(ST, WHOLES_N, 0), P(PURE_OP_PICK, 0, 0), OP(ADD), END();
    BEGIN(), X(), Y(), OP(FLOORDIV), Y(), OP(NUM_TEXT), OP(NUM_PARSE), P(ST, WHOLES_N, 0), P(PURE_OP_PICK, 0, 0), OP(ADD), END();
    BEGIN(), X(), Y(), Z(), OP(CLAMP), Y(), OP(NUM_TEXT), OP(NUM_PARSE), P(ST, WHOLES_N, 0), P(PURE_OP_PICK, 0, 0), OP(ADD), END();
    CHECK(cases == WHOLES_CASES && count <= LEN(wholes_code));
    return count;
}

/* What it is for, counted in the code's length: a statement written five times over is four times that statement's
 * words longer; each is of locals a loop keeps in registers, its result made where it is stored (the reads and the
 * store no code). By a constant power of two a remainder is 17 words and a quotient 12: the constants read (each a
 * word, and its 8 bytes after the code), the product, its floor, the -1 a negative dividend's is at most, and for the
 * remainder the product back and the difference. Of any other pair a remainder is 33 words where it stands and a
 * quotient 34: the divisor's test, the pair's, the division, and a zero's sign; out of the way, the step for a pair
 * not whole is 24 (three values to their slots, frame->sp, the locals written and read again, the call, the result
 * read). */
#ifdef PURE_STACK_TEST
enum { WHOLES_STEP = 54 }; /* (the checking builds call their check before a step, write over the registers after it, and hold the app's count of work to what it was) */
#else
enum { WHOLES_STEP = 24 };
#endif
enum { WHOLES_MOD = 33, WHOLES_FLOORDIV = 34, WHOLES_CLAMP = 26, WHOLES_CLAMP_LOW = 35, WHOLES_CLAMP_HIGH = 27, WHOLES_MOD_BY = 17, WHOLES_FLOORDIV_BY = 12 };
static void wholes_lengths(Spec spec) {
    const struct { O body[5]; unsigned length, words; } counted[] = {
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 8}, {PURE_OP_MOD, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_MOD_BY},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 8}, {PURE_OP_FLOORDIV, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_FLOORDIV_BY},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_MOD, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_MOD + WHOLES_STEP},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_FLOORDIV, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_FLOORDIV + WHOLES_STEP},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_LOCAL_LOAD, 3, 0}, {PURE_OP_CLAMP, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 5, WHOLES_CLAMP},
        /* the least of the constants, the most, and the one past it (its 3 words: it is read into a register as any constant
         * is) */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 1}, {PURE_OP_MOD, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_MOD_BY},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 1}, {PURE_OP_FLOORDIV, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_FLOORDIV_BY},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 0x1p971}, {PURE_OP_MOD, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_MOD_BY},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 0x1p971}, {PURE_OP_FLOORDIV, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_FLOORDIV_BY},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 0x1p972}, {PURE_OP_MOD, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_MOD + WHOLES_STEP + 3},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 0x1p972}, {PURE_OP_FLOORDIV, 0, 0}, {PURE_OP_LOCAL_STORE, 1, 0}}, 4, WHOLES_FLOORDIV + WHOLES_STEP + 3},
        /* the result made in the divisor's register (a quotient's code is a word less there), and in a CLAMP's low's
         * and high's */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_MOD, 0, 0}, {PURE_OP_LOCAL_STORE, 2, 0}}, 4, WHOLES_MOD + WHOLES_STEP},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_FLOORDIV, 0, 0}, {PURE_OP_LOCAL_STORE, 2, 0}}, 4, WHOLES_FLOORDIV - 1 + WHOLES_STEP},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_LOCAL_LOAD, 3, 0}, {PURE_OP_CLAMP, 0, 0}, {PURE_OP_LOCAL_STORE, 2, 0}}, 5, WHOLES_CLAMP_LOW},
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_LOCAL_LOAD, 3, 0}, {PURE_OP_CLAMP, 0, 0}, {PURE_OP_LOCAL_STORE, 3, 0}}, 5, WHOLES_CLAMP_HIGH},
    };
    O *code = wholes_code;
    bool wrong = false;
    for (size_t k = 0; k < LEN(counted); ++k) {
        size_t bytes[2];
        for (unsigned times = 1; times <= 5; times += 4) {
            /* a = x; b = y; c = z; for k in 0 .. 3 { the statement, `times` times; b = b + c; c = c + a } */
            unsigned count = 0, opened;
            X(), NS(1), Y(), NS(2), Z(), NS(3), LOOP(3);
            for (unsigned t = 0; t < times; ++t)
                for (unsigned i = 0; i < counted[k].length; ++i) code[count++] = counted[k].body[i];
            NL(2), NL(3), OP(ADD), NS(2), NL(3), NL(1), OP(ADD), NS(3), CLOSE(), NL(1), NL(2), OP(ADD), NL(3), OP(ADD), P(ST, WHOLES_N, 0);
            H one = {1, 0, count};
            spec.in = wholes_inputs, spec.ni = 1, spec.h = &one, spec.nh = 1, spec.o = code, spec.no = count;
            CHECK(load(spec, &module_a) == PURE_OK && module_a.jit);
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * counted[k].words * sizeof(uint32_t)) {
            fprintf(stderr, "emitted wholes: statement %zu is %zu bytes of code a time, not %zu\n", k, (bytes[1] - bytes[0]) / 4,
                    counted[k].words * sizeof(uint32_t));
            wrong = true;
        }
    }
    if (wrong) abort();
}

/* In a function. A CLAMP's code is whole, so a function of scalars with one has its body where its call stands; a MOD's
 * or a FLOORDIV's may leave to the step, which a body written in has not, so a function with one is called, whatever its
 * divisor (rem8's is a constant power of two: a function is not read that far). Which of the two is read off the code: a
 * call that goes to its function's own code has a place its RETURN comes back to. */
enum { CALLED_REM, CALLED_QUO, CALLED_HOLD, CALLED_REM8, CALLED_FNS, CALLED_CASES = 5, CALLED_SITES = 6 };
static O called_code[80];
static FN called_fns[CALLED_FNS];
static H called_handlers[CALLED_CASES];
static struct { uint32_t pc; bool own; } called_sites[CALLED_SITES];

static Wholes called_wanted(unsigned k, double x, double y, double z) {
    Wholes w = {.n = 0.5};
    double a = x, b = 0;
    switch (k) {
    case 0: if (wholes_op(&w, PURE_OP_MOD, x, y, &a)) w.n = a; break;
    case 1: if (wholes_op(&w, PURE_OP_FLOORDIV, x, y, &a)) w.n = a; break;
    case 2: if (wholes_clamp(&w, x, y, z, &a)) w.n = a; break;
    case 3:
        for (int r = 0; r < 4; ++r)
            if (!wholes_op(&w, PURE_OP_MUL, a, 3, &a) || !wholes_op(&w, PURE_OP_ADD, a, r, &a) || !wholes_clamp(&w, a, y, z, &a) ||
                !wholes_op(&w, PURE_OP_ADD, a, r, &a))
                return w;
        w.n = a;
        break;
    default:
        for (int r = 0; r < 4; ++r)
            if (!wholes_op(&w, PURE_OP_MOD, a, 8, &b) || !wholes_op(&w, PURE_OP_ADD, a, b, &a) || !wholes_op(&w, PURE_OP_MUL, a, 5, &a) ||
                !wholes_op(&w, PURE_OP_ADD, a, r, &a) || !wholes_op(&w, PURE_OP_FLOORDIV, a, y, &a))
                return w;
        w.n = a;
        break;
    }
    return w;
}

static unsigned called_build(void) {
    O *code = called_code;
    unsigned count = 0, sites = 0, opened;
#define FUNCTION(f, takes) (called_fns[f] = (FN){count, 0, (takes), 1, {0}, {0}})
#define RETURNS(f) (P(RET, (f), 0), called_fns[f].length = count - called_fns[f].start)
#define CALLS(f, goes) (called_sites[sites].pc = count, called_sites[sites++].own = (goes), P(CALL, (f), 0))
#define HANDLER(k) (called_handlers[k] = (H){2 * (k) + 1, count, 0})
#define ENDS(k) (P(ST, WHOLES_N, 0), called_handlers[k].length = count - called_handlers[k].start)
    FUNCTION(CALLED_REM, 2), OP(MOD), RETURNS(CALLED_REM);           /* rem(a, b) = a mod b */
    FUNCTION(CALLED_QUO, 2), OP(FLOORDIV), RETURNS(CALLED_QUO);      /* quo(a, b) = a // b */
    FUNCTION(CALLED_HOLD, 3), OP(CLAMP), RETURNS(CALLED_HOLD);       /* hold(v, low, high) = v held within low and high */
    FUNCTION(CALLED_REM8, 1), NUM(8), OP(MOD), RETURNS(CALLED_REM8); /* rem8(a) = a mod 8 */
    HANDLER(0), X(), Y(), CALLS(CALLED_REM, true), ENDS(0);          /* 0 n = rem(x, y) */
    HANDLER(1), X(), Y(), CALLS(CALLED_QUO, true), ENDS(1);          /* 1 n = quo(x, y) */
    HANDLER(2), X(), Y(), Z(), CALLS(CALLED_HOLD, false), ENDS(2);   /* 2 n = hold(x, y, z) */
    /* 3 a = x; for k in 0 .. 4 { a = hold(a * 3 + k, y, z) + k }; n = a: the body in a loop that keeps a and k */
    HANDLER(3), X(), NS(1), LOOP(4), NL(1), NUM(3), OP(MUL), NL(0), OP(ADD), Y(), Z(), CALLS(CALLED_HOLD, false), NL(0), OP(ADD), NS(1), CLOSE();
    NL(1), ENDS(3);
    /* 4 a = x; for k in 0 .. 4 { a = a + rem8(a); a = quo(a * 5 + k, y) }; n = a */
    HANDLER(4), X(), NS(1), LOOP(4), NL(1), NL(1), CALLS(CALLED_REM8, true), OP(ADD), NS(1);
    NL(1), NUM(5), OP(MUL), NL(0), OP(ADD), Y(), CALLS(CALLED_QUO, true), NS(1), CLOSE(), NL(1), ENDS(4);
#undef FUNCTION
#undef RETURNS
#undef CALLS
#undef HANDLER
#undef ENDS
    CHECK(sites == CALLED_SITES && count <= LEN(called_code));
    return count;
}
#undef P
#undef PI
#undef LL
#undef LS
#undef NL
#undef NS
#undef NUM
#undef X
#undef Y
#undef Z
#undef OP
#undef BEGIN
#undef END
#undef LOOP
#undef CLOSE

/* (PURE_EMIT is 1 here, and PURE_JIT not set) */
static void wholes_called(const double pairs[][2], size_t pair_count, const double *zs, size_t z_count) {
    static const S nums[] = {{"n", 0}, {"x", 0}, {"y", 0}, {"z", 0}};
    unsigned count = called_build();
    Spec spec = {nums, LEN(nums), wholes_inputs, CALLED_CASES, NULL, 0, called_handlers, CALLED_CASES, called_code, count, NULL, 0, NULL, 0,
                 NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    if (load_functions(spec, called_fns, CALLED_FNS, &module_a) != PURE_OK) { fprintf(stderr, "emitted wholes, in a function: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, called_fns, CALLED_FNS, &module_b) == PURE_OK && !module_b.jit);
    unsetenv("PURE_JIT");
    for (unsigned k = 0; module_a.jit && k < CALLED_SITES; ++k)
        if ((module_a.jit->sites[called_sites[k].pc + 1] != 0) != called_sites[k].own) {
            fprintf(stderr, "emitted wholes: the call at %u (of function %u) %s\n", (unsigned)called_sites[k].pc, (unsigned)called_code[called_sites[k].pc].arg,
                    called_sites[k].own ? "does not go to its function's code" : "is not written in where it is");
            abort();
        }
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    unsigned faults[PURE_FAULT_COUNT] = {0}, passed = 0, ended = 0;
    for (uint64_t budget = 0; budget <= 80; ++budget) { /* (0: none) */
        if (budget) pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (size_t p = 0; p < (budget ? 3 : pair_count); ++p)
            for (uint32_t k = 0; k < CALLED_CASES; ++k) {
                const double x = pairs[p][0], y = pairs[p][1], z = zs[(p + k) % z_count];
                const Wholes want = called_wanted(k, x, y, z);
                a.values[WHOLES_N].num = b.values[WHOLES_N].num = 0.5, a.values[WHOLES_X].num = b.values[WHOLES_X].num = x;
                a.values[WHOLES_Y].num = b.values[WHOLES_Y].num = y, a.values[WHOLES_Z].num = b.values[WHOLES_Z].num = z;
                PureResult ra = press(&a, k), rb = press(&b, k);
                bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work &&
                            !memcmp(&a.values[WHOLES_N], &b.values[WHOLES_N], sizeof(a.values[WHOLES_N]));
                bool right = budget || (want.fault ? rb != PURE_OK && b.fault == want.fault && b.values[WHOLES_N].num == 0.5
                                                   : rb == PURE_OK && !memcmp(&b.values[WHOLES_N].num, &want.n, sizeof(double)));
                if (!same || !right) {
                    fprintf(stderr, "emitted wholes, in a function: handler %u of x %a, y %a, z %a under budget %llu: result %d and %d, fault %d at %u and "
                                    "%d at %u (wanted %d), work %llu and %llu, n %a and %a (wanted %a)\n",
                            (unsigned)k, x, y, z, (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                            want.fault, (unsigned long long)a.work, (unsigned long long)b.work, a.values[WHOLES_N].num, b.values[WHOLES_N].num, want.n);
                    abort();
                }
                if (budget) ended += ra == PURE_OK;
                else ++faults[want.fault], passed += !want.fault;
            }
    }
    CHECK(faults[PURE_FAULT_DIVIDE] && faults[PURE_FAULT_CLAMP] && faults[PURE_FAULT_NON_FINITE] && 2 * passed > pair_count * CALLED_CASES);
    CHECK(ended > 80 && ended < 80 * 3 * CALLED_CASES);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
}

static void emitted_wholes(void) {
    enum { N = WHOLES_N, X = WHOLES_X, Y = WHOLES_Y, Z = WHOLES_Z, IV = WHOLES_I, CASES = WHOLES_CASES };
    static const S nums[] = {{"n", 0}, {"x", 0}, {"y", 0}, {"z", 0}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}};
    static const double pairs[][2] = {
        {7, 3}, {-7, 3}, {7, -3}, {-7, -3}, {6, 3}, {6, -3}, {-6, 3}, {-6, -3}, {0, 5}, {0, -5}, {-0.0, 5}, {-0.0, -5}, {1, 7}, {2, 2}, {-2, 2},
        {123456789, 1000}, {0x1p53 - 1, 2}, {0x1p53 - 1, -7}, {-(0x1p53 - 1), 7}, {0x1p53 - 1, 1}, {0x1p53 - 1, -1}, {-(0x1p53 - 1), -1},
        {3, 0x1p53 - 1}, {-3, 0x1p53 - 1}, {3, -(0x1p53 - 1)},
        /* not whole pairs: one of them 2^53 or past it in size, or not whole */
        {0x1p53, 3}, {3, 0x1p53}, {-0x1p53, 3}, {3, -0x1p53}, {0x1p53 + 2, 0x1p53 - 1}, {5.5, 2}, {-5.5, 2}, {7, 2.5}, {7, -2.5}, {0.5, 0.25},
        {1, 0.1}, {1e300, 7}, {7, 1e300}, {-7, 1e300}, {1e308, 1e-308}, {1e200, 1}, {1e200, 1e-90}, {4.5, 4.5},
        /* a divisor 0, whatever the dividend */
        {1, 0}, {1, -0.0}, {0, 0}, {5.5, 0}, {0x1p53, 0},
        /* dividends for the constant divisors: the least numbers, the most, halves and those not whole */
        {-0x1p-1074, 3}, {0x1p-1074, 3}, {-0x1p-1072, 7}, {0x1.8p-1030, 2}, {0.1, 3}, {-0.1, 3}, {0x1.fffffffffffffp1023, 7},
        {-0x1.fffffffffffffp1023, 7}, {8, 8}, {-8, 8}, {0x1p60, 3}, {-0x1p60, 3}, {-1e300, 7}, {-0.5, 2}, {15.75, 4}, {-15.75, 4}, {4095, 16},
    };
    static const double zs[] = {4, 0, -1, 2.5, 10, 255, -0.0, 1e300};
    /* What the runtime gives of a whole pair (whole_divide and whole_mod, which the stencils of any pair compute too) is
     * the floored quotient and its remainder, as integers say them with no division of numbers: q * b + r is a, and r is
     * 0 or has b's sign and is less than b in size; a remainder 0 is signed as b, a quotient 0 as a / b. Of the pairs above
     * that are whole and of 20,000 more of every size to 2^53. */
    unsigned wholes = 0;
    uint64_t draw = UINT64_C(0x2545F4914F6CDD1D);
    for (size_t n = 0; n < LEN(pairs) + 20000; ++n) {
        double x, y;
        if (n < LEN(pairs)) x = pairs[n][0], y = pairs[n][1];
        else {
            draw = draw * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
            x = (double)((int64_t)(draw >> 11 >> n % 53) * (n & 1 ? -1 : 1));
            draw = draw * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
            y = (double)((int64_t)(draw >> 11 >> n / 53 % 53) * (n & 2 ? -1 : 1));
        }
        if (y == 0 || !whole_pair(x, y)) continue;
        const double q = pure_number_floor_quotient(x, y), r = pure_number_modulo(x, y);
        const int64_t xi = (int64_t)x, yi = (int64_t)y, qi = (int64_t)q, ri = (int64_t)r;
        if (q != (double)qi || r != (double)ri || qi * yi + ri != xi || (ri && (ri < 0) != (yi < 0)) || llabs(ri) >= llabs(yi) ||
            (!ri && signbit(r) != signbit(y)) || (!qi && signbit(q) != signbit(x / y))) {
            fprintf(stderr, "emitted wholes: %a and %a: the runtime's quotient %a, its remainder %a\n", x, y, q, r);
            abort();
        }
        ++wholes;
    }
    CHECK(wholes > 15000);
    /* What the stencils of a constant power of two compute (power_divide, power_mod) is the runtime's quotient and
     * remainder, bit for bit: by each power from 1 to 2^971, of the numbers at the edges (zeros, the least and the most, those
     * around the power and its multiples, those whose quotient is too small for a number's bits) and of patterns of bits
     * and small numbers of quarters (3,000 of each by the powers to 2^52, 200 by those past it). */
    unsigned held = 0;
    for (int power = 0; power <= 971; ++power) {
        const double by = ldexp(1, power), inverse = ldexp(1, -power);
        double edges[] = {0, 1, 7, 8, 0.5, 5.5, 0x1p53 - 1, 0x1p53, 0x1p60, 1e300, 0x1.fffffffffffffp1023, 0x1.ffffffffffffep1023, 0x1p1023,
                          0x1p-1074, 0x1p-1072, 0x1p-1022, 0x1.8p-1030, by - 1, by, by + 1, 3 * by + 0.5, by / 2, by * 1.5, by * 0x1.fffffffffffffp0,
                          ldexp(1, power + 53 < 1024 ? power + 53 : 1023), ldexp(0x1.fffffffffffffp0, power + 52 < 1024 ? power + 52 : 1023),
                          ldexp(1, power - 1075), ldexp(1, power - 1074), ldexp(3, power - 1075), ldexp(1, power - 1073),
                          ldexp(0x1.fffffffffffffp0, power - 1023)};
        uint64_t bits = UINT64_C(0x9E3779B97F4A7C15) + (uint64_t)power;
        for (unsigned n = 0; n < 2 * LEN(edges) + (power <= 52 ? 6000 : 400); ++n) {
            double a;
            if (n < 2 * LEN(edges)) a = n & 1 ? -edges[n / 2] : edges[n / 2];
            else {
                bits = bits * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
                if (n & 1) a = (double)((int64_t)bits >> 40) / 4;
                else memcpy(&a, &bits, sizeof(a));
                if (!isfinite(a)) continue;
            }
            const double quotient = power_divide(a, inverse), wanted_quotient = pure_number_floor_quotient(a, by);
            const double remainder = power_mod(a, inverse, by), wanted_remainder = pure_number_modulo(a, by);
            if (memcmp(&quotient, &wanted_quotient, sizeof(double)) || memcmp(&remainder, &wanted_remainder, sizeof(double))) {
                fprintf(stderr, "emitted wholes: %a by 2^%d: quotient %a (the runtime's %a), remainder %a (the runtime's %a)\n", a, power,
                        quotient, wanted_quotient, remainder, wanted_remainder);
                abort();
            }
            ++held;
        }
    }
    CHECK(held > 53 * 5000 + 919 * 300);
    unsigned count = wholes_cases();
    Spec spec = {nums, LEN(nums), wholes_inputs, CASES, NULL, 0, wholes_handlers, CASES, wholes_code, count, NULL, 0, others, LEN(others),
                 NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "emitted wholes: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load(spec, &module_b) == PURE_OK && !module_b.jit);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    unsigned faults[PURE_FAULT_COUNT] = {0}, passed = 0, slow = 0, whole = 0;
    for (size_t p = 0; p < LEN(pairs); ++p)
        for (uint32_t k = 0; k < CASES; ++k) {
            const double x = pairs[p][0], y = pairs[p][1], z = zs[(p + k) % LEN(zs)];
            const int64_t i = 0x1234 + 7919 * (int64_t)p;
            const Wholes want = wholes_wanted(k, x, y, z, i);
            a.values[N].num = b.values[N].num = 0.5, a.values[X].num = b.values[X].num = x, a.values[Y].num = b.values[Y].num = y;
            a.values[Z].num = b.values[Z].num = z, a.values[IV].i64 = b.values[IV].i64 = i;
#ifdef PURE_STACK_TEST
            const uint64_t steps = pure_emit_steps;
#endif
            PureResult ra = press(&a, k), rb = press(&b, k);
#ifdef PURE_STACK_TEST
            if (module_a.jit && pure_emit_steps - steps != want.slow) {
                fprintf(stderr, "emitted wholes: handler %u of %g and %g: %llu steps, not %u\n", (unsigned)k, x, y,
                        (unsigned long long)(pure_emit_steps - steps), want.slow);
                abort();
            }
#endif
            bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.values[IV].i64 == b.values[IV].i64 &&
                        !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N]));
            bool right = want.fault ? rb != PURE_OK && b.fault == want.fault && b.values[N].num == 0.5 && b.values[IV].i64 == i
                                    : rb == PURE_OK && !memcmp(&b.values[N].num, &want.n, sizeof(double)) && b.values[IV].i64 == want.i;
            if (!same || !right) {
                fprintf(stderr, "emitted wholes: handler %u of x %a, y %a, z %a: result %d and %d, fault %d at %u and %d at %u (wanted %d), "
                                "work %llu and %llu, n %a and %a (wanted %a), i %lld and %lld (wanted %lld)\n",
                        (unsigned)k, x, y, z, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, want.fault,
                        (unsigned long long)a.work, (unsigned long long)b.work, a.values[N].num, b.values[N].num, want.n,
                        (long long)a.values[IV].i64, (long long)b.values[IV].i64, (long long)want.i);
                abort();
            }
            ++faults[want.fault], passed += !want.fault, slow += want.slow != 0, whole += !want.slow;
        }
    /* (the list is what it was written to be: every fault these have is met, and handlers with a step and without) */
    printf("{\"emitted_wholes\":{\"whole_pairs\":%u,\"meanings\":%u,\"runs\":%zu,\"passed\":%u,\"divide\":%u,\"non_finite\":%u,\"clamp\":%u,\"limit\":%u,\"with_a_step\":%u}}\n",
           wholes, held, LEN(pairs) * CASES, passed, faults[PURE_FAULT_DIVIDE], faults[PURE_FAULT_NON_FINITE], faults[PURE_FAULT_CLAMP], faults[PURE_FAULT_LIMIT], slow);
    CHECK(faults[PURE_FAULT_DIVIDE] && faults[PURE_FAULT_NON_FINITE] && faults[PURE_FAULT_CLAMP] && faults[PURE_FAULT_LIMIT] && slow && whole &&
          2 * passed > LEN(pairs) * CASES);
    /* Under every work budget: the same result, fault, place, work and states, of a whole pair and of one that is not. */
    unsigned ended = 0;
    for (uint64_t budget = 1; budget <= 200; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (unsigned which = 0; which < 2; ++which)
            for (uint32_t k = 0; k < CASES; ++k) {
                a.values[N].num = b.values[N].num = 0.5, a.values[X].num = b.values[X].num = which ? 1000003.5 : 1000003;
                a.values[Y].num = b.values[Y].num = 7, a.values[Z].num = b.values[Z].num = 4096, a.values[IV].i64 = b.values[IV].i64 = 77;
                PureResult ra = press(&a, k), rb = press(&b, k);
                CHECK(ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.values[IV].i64 == b.values[IV].i64 &&
                      !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N])));
                ended += ra == PURE_OK;
            }
    }
    CHECK(ended > 200 && ended < 200 * 2 * CASES);
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_b);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    pure_module_release(&module_a);
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (made) wholes_lengths(spec);
    wholes_called(pairs, LEN(pairs), zs, LEN(zs));
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
}

/* The emitted code's branches (docs/design/030): an instruction whose value a JZ takes (a comparison of numbers or of
 * i64s, an AND, an OR, a NOT, through the NOTs between them and the JZ) is one stencil with the branch, and a number's
 * constant is 0 made in place or 8 bytes read after the code. A condition here is a bit of an i64
 * (acc = acc * 2 + the condition, by a branch over the + 1), computed beside it in C. */
enum { BRANCH_N, BRANCH_M, BRANCH_I, BRANCH_CASES = 16 };
static O branch_code[8192];
static H branch_handlers[BRANCH_CASES];
static I branch_inputs[BRANCH_CASES];
static char branch_names[BRANCH_CASES][8], branch_keys[BRANCH_CASES][8];
static struct { bool has_n, has_m; int64_t i; double n, m; } branch_wanted[BRANCH_CASES];
static unsigned branch_count, branch_cases, branch_bits, branch_conditions;
static int64_t branch_acc;
static bool branch_value;
#define P(...) (branch_code[branch_count++] = (O){__VA_ARGS__})
#define PI(v) (branch_code[branch_count++] = IC(v))
#define LL(slot) P(PURE_OP_LOCAL_LOAD, I64_LOCAL(slot), 0)
#define LS(slot) P(PURE_OP_LOCAL_STORE, I64_LOCAL(slot), 0)
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define BL(slot) P(PURE_OP_LOCAL_LOAD, (slot) | 2u << 8, 0)
#define BS(slot) P(PURE_OP_LOCAL_STORE, (slot) | 2u << 8, 0)
#define NUM(v) P(C, 0, (v))
#define FLAG(v) P(C, 1, (v))
#define IF() (at = branch_count, P(JZ, 0, 0))
#define FI() (branch_code[at].arg = branch_count)
#define LOOP(slot, flags) (opened[depth++] = branch_count, P(PURE_OP_LOOP, (slot) | (flags), 0))
#define CLOSE() (--depth, branch_code[opened[depth]].arg |= (branch_count - opened[depth] - 1) << 16)

/* A handler: acc (the i64 local 0) = 1 ... i = acc. */
static void branch_begin(void) {
    unsigned c = branch_cases;
    snprintf(branch_names[c], 8, "c%u", c), snprintf(branch_keys[c], 8, "Key%c", 'A' + (int)c);
    branch_inputs[c] = (I){branch_names[c], branch_keys[c], 0, NULL, 0}, branch_handlers[c] = (H){2 * c + 1, branch_count, 0};
    PI(1), LS(0);
    branch_acc = 1, branch_bits = 0;
}
static void branch_end(void) {
    LL(0), P(ST, BRANCH_I, 0);
    branch_wanted[branch_cases].i = branch_acc;
    branch_handlers[branch_cases].length = branch_count - branch_handlers[branch_cases].start, ++branch_cases;
}
/* Room in acc for that many conditions more: another handler where there is none. */
static void branch_room(unsigned many) {
    if (branch_bits + many > 60) branch_end(), branch_begin();
}
/* acc = acc * 2 + a condition: what is before the condition's instructions and what is after them. value: acc * 2 lies
 * on the stack across the branch, whose target is then where two ways meet with a value; else it is stored first and
 * the target is reached with nothing. nots: so many NOTs between the condition and its JZ; is: what the condition is. */
static void bit_begin(bool value) {
    LL(0), PI(2), P(IMUL, 0, 0);
    if (!value) LS(0);
    branch_value = value;
}
static void bit_end(unsigned nots, bool is) {
    for (unsigned k = 0; k < nots; ++k) P(PURE_OP_NOT, 0, 0);
    unsigned at = branch_count;
    P(JZ, 0, 0);
    if (branch_value) PI(1), P(IADD, 0, 0), branch_code[at].arg = branch_count, LS(0);
    else LL(0), PI(1), P(IADD, 0, 0), LS(0), branch_code[at].arg = branch_count;
    branch_acc = branch_acc * 2 + ((nots & 1) != is), ++branch_bits, ++branch_conditions;
}
/* What a relation is of two numbers and of two i64s, as C has it (not the runtime's own function of an order). */
static bool holds(unsigned relation, double a, double b) {
    switch (relation) {
    case PURE_LESS: return a < b;
    case PURE_LESS_EQUAL: return a <= b;
    case PURE_GREATER: return a > b;
    case PURE_GREATER_EQUAL: return a >= b;
    case PURE_EQUAL: return a == b;
    default: return a != b;
    }
}
static bool holds_wholes(unsigned relation, int64_t a, int64_t b) {
    switch (relation) {
    case PURE_LESS: return a < b;
    case PURE_LESS_EQUAL: return a <= b;
    case PURE_GREATER: return a > b;
    case PURE_GREATER_EQUAL: return a >= b;
    case PURE_EQUAL: return a == b;
    default: return a != b;
    }
}

/* The handlers of one of three modules (a module of these tests is 8,192 instructions at most); how many instructions. */
static unsigned branch_build(unsigned part) {
    static const uint8_t ops[] = {PURE_OP_LT, PURE_OP_LE, PURE_OP_GT, PURE_OP_GE, PURE_OP_EQ, PURE_OP_NE};
    static const double pairs[][2] = {{1.5, 2.25}, {2.25, 1.5}, {1.5, 1.5}, {0.0, -0.0}, {-0.0, 0.0}, {-1e300, 1e300}, {1e300, 1e300}, {-3, -3.5}};
    /* (the two least numbers above 0 and one of 4,095 times the least: their 8 bytes read as an i64 are 1, 2 and 4095,
     * which an i64's comparison takes in its own field; a number's does not) */
    static const double held[] = {1.5, -0.0, 0.0, 0x0.0000000000001p-1022},
                        constants[] = {0.0, -0.0, 1.5, 2.5, -1e300, 0.1, 0x0.0000000000001p-1022, 0x0.0000000000002p-1022, 0x0.0000000000fffp-1022};
    static const int64_t wholes[][2] = {{3, 4}, {4, 3}, {3, 3}, {INT64_MIN, INT64_MAX}, {INT64_MAX, INT64_MIN}, {-1, 0}, {0, -1}, {INT64_MIN, INT64_MIN}};
    static const int64_t xs[] = {0, 5, -1, 4096, 65535, 65536}, ks[] = {0, 1, 4095, 4096, -1, INT64_C(1) << 40};
    unsigned at, other, depth = 0, opened[2];
    branch_count = branch_cases = branch_conditions = 0;
    memset(branch_wanted, 0, sizeof(branch_wanted));
    branch_begin();
    if (part == 0) {
        /* Two numbers in locals, by each relation: through no NOT, one, two. */
        for (unsigned nots = 0; nots < 3; ++nots)
            for (unsigned k = 0; k < LEN(pairs); ++k) {
                branch_room(6);
                NUM(pairs[k][0]), NS(1), NUM(pairs[k][1]), NS(2);
                for (unsigned r = 0; r < 6; ++r)
                    bit_begin((r + k) & 1), NL(1), NL(2), P(ops[r], 0, 0), bit_end(nots, holds(r, pairs[k][0], pairs[k][1]));
            }
        /* A number and a constant, the constant on either side: 0 (made in place), -0 and the others (read). */
        for (unsigned i = 0; i < LEN(held); ++i)
            for (unsigned k = 0; k < LEN(constants); ++k) {
                branch_room(6);
                NUM(held[i]), NS(1);
                for (unsigned r = 0; r < 6; ++r) {
                    bool left = (k + r) & 1;
                    bit_begin(r & 1);
                    if (left) NUM(constants[k]), NL(1);
                    else NL(1), NUM(constants[k]);
                    P(ops[r], 0, 0);
                    bit_end((i + k) % 3, left ? holds(r, constants[k], held[i]) : holds(r, held[i], constants[k]));
                }
            }
        /* AND and OR: of two bools in locals, and of two comparisons made on the stack ((x < 5) and (y >= 2.5)). */
        for (unsigned p = 0; p < 2; ++p)
            for (unsigned q = 0; q < 2; ++q) {
                branch_room(10);
                FLAG(p), BS(5), FLAG(q), BS(6), PI(p ? 3 : 7), LS(3), NUM(q ? 4.5 : 1.5), NS(1);
                for (unsigned o = 0; o < 2; ++o)
                    for (unsigned nots = 0; nots < 3; ++nots)
                        bit_begin(nots & 1), BL(5), BL(6), P(o ? PURE_OP_OR : PURE_OP_AND, 0, 0), bit_end(nots, o ? p | q : p & q);
                for (unsigned o = 0; o < 2; ++o)
                    for (unsigned nots = 0; nots < 2; ++nots)
                        bit_begin(o), LL(3), PI(5), P(ICMP, PURE_LESS, 0), NL(1), NUM(2.5), P(PURE_OP_GE, 0, 0), P(o ? PURE_OP_OR : PURE_OP_AND, 0, 0),
                            bit_end(nots, o ? p | q : p & q);
            }
        /* A bool in a local: as it is, and through one NOT to three. */
        for (unsigned p = 0; p < 2; ++p) {
            branch_room(4);
            FLAG(p), BS(5);
            for (unsigned nots = 0; nots < 4; ++nots) bit_begin(nots & 1), BL(5), bit_end(nots, p);
        }
    }
    if (part == 1) {
        /* Two i64s in locals. */
        for (unsigned nots = 0; nots < 3; ++nots)
            for (unsigned k = 0; k < LEN(wholes); ++k) {
                branch_room(6);
                PI(wholes[k][0]), LS(3), PI(wholes[k][1]), LS(4);
                for (unsigned r = 0; r < 6; ++r)
                    bit_begin((r + k) & 1), LL(3), LL(4), P(ICMP, r, 0), bit_end(nots, holds_wholes(r, wholes[k][0], wholes[k][1]));
            }
        /* An i64 and a constant: 0, one the comparison's own field takes (to 4095), one it does not; on either side. */
        for (unsigned i = 0; i < LEN(xs); ++i)
            for (unsigned k = 0; k < LEN(ks); ++k) {
                branch_room(12);
                PI(xs[i]), LS(3);
                for (unsigned r = 0; r < 6; ++r) {
                    bit_begin(r & 1), LL(3), PI(ks[k]), P(ICMP, r, 0), bit_end((i + k + r) % 3, holds_wholes(r, xs[i], ks[k]));
                    bit_begin(!(r & 1)), PI(ks[k]), LL(3), P(ICMP, r, 0), bit_end((i + k + r + 1) % 3, holds_wholes(r, ks[k], xs[i]));
                }
            }
        /* And equal to a constant the comparison's field takes: the least and the greatest. */
        for (unsigned i = 0; i < 2; ++i) {
            branch_room(6);
            PI(i ? 4095 : 1), LS(3);
            for (unsigned r = 0; r < 6; ++r) bit_begin(r & 1), LL(3), PI(i ? 4095 : 1), P(ICMP, r, 0), bit_end((i + r) % 3, holds_wholes(r, 1, 1));
        }
        /* What is no branch's. */
        for (unsigned p = 0; p < 2; ++p)
            for (unsigned less = 0; less < 2; ++less) {
                branch_room(6);
                FLAG(p), BS(5), NUM(less ? 1 : 3), NS(1), NUM(2), NS(2);
                /* a comparison's value stored */
                NL(1), NL(2), P(PURE_OP_LT, 0, 0), BS(6), bit_begin(0), BL(6), bit_end(0, less);
                /* two ways meet at the JZ, one of them the comparison's before it: if p { true } else { a < b } */
                bit_begin(p), BL(5), at = branch_count, P(JZ, 0, 0), FLAG(1), other = branch_count, P(JMP, 0, 0);
                branch_code[at].arg = branch_count, NL(1), NL(2), P(PURE_OP_LT, 0, 0), branch_code[other].arg = branch_count, bit_end(0, p | less);
                /* and at a NOT: not (if p { false } else { a < b }) */
                bit_begin(!p), BL(5), at = branch_count, P(JZ, 0, 0), FLAG(0), other = branch_count, P(JMP, 0, 0);
                branch_code[at].arg = branch_count, NL(1), NL(2), P(PURE_OP_LT, 0, 0), branch_code[other].arg = branch_count, bit_end(1, !p && less);
                /* constants compared (the verifier holds what they make: nothing is compared), and a constant taken */
                bit_begin(0), NUM(1), NUM(2), P(less ? PURE_OP_LT : PURE_OP_GT, 0, 0), bit_end(p, less);
                bit_begin(1), PI(3), PI(4), P(ICMP, less ? PURE_LESS : PURE_GREATER, 0), bit_end(p, less);
                bit_begin(less), FLAG(p), bit_end(less, p);
            }
        /* Branches within branches, no place between them that ways meet: eight of i64s, five of numbers (each
         * comparison's two registers are free again after it; there are 14 for i64s and 8 for numbers), the innermost
         * condition holding or not. */
        for (unsigned inner = 0; inner < 2; ++inner) {
            unsigned ats[8];
            branch_room(2);
            PI(3), LS(3), PI(4), LS(4), NUM(1.5), NS(1), NUM(2.5), NS(2);
            bit_begin(0);
            for (unsigned k = 0; k < 8; ++k) LL(3), LL(4), P(ICMP, k < 7 || inner ? PURE_LESS : PURE_GREATER, 0), ats[k] = branch_count, P(JZ, 0, 0);
            LL(0), PI(1), P(IADD, 0, 0), LS(0);
            for (unsigned k = 0; k < 8; ++k) branch_code[ats[k]].arg = branch_count;
            branch_acc = branch_acc * 2 + inner, ++branch_bits, ++branch_conditions;
            bit_begin(0);
            for (unsigned k = 0; k < 5; ++k) NL(1), NL(2), P(k < 4 || inner ? PURE_OP_LT : PURE_OP_GT, 0, 0), ats[k] = branch_count, P(JZ, 0, 0);
            LL(0), PI(1), P(IADD, 0, 0), LS(0);
            for (unsigned k = 0; k < 5; ++k) branch_code[ats[k]].arg = branch_count;
            branch_acc = branch_acc * 2 + inner, ++branch_bits, ++branch_conditions;
        }
    }
    if (part == 2) {
        /* A counted loop whose block keeps its locals: the comparisons read the registers, an operation that waits is an
         * operand, a BREAK leaves. for i in 0 .. 12 { if i < x { acc += i }; if not (i == 3) { acc += 100 };
         * if i & 1 == 0 { acc *= 2 }; if q < 9 { q *= 1.5 }; if i > 5 and q >= 9 { acc += 1000 }; if acc > 5000 { break } } */
        branch_end(), branch_begin();
        PI(7), LS(3), NUM(2.5), NS(1), PI(5000), LS(4), PI(0), PI(12), LOOP(7, PURE_LOOP_INTEGER);
        LL(7), LL(3), P(ICMP, PURE_LESS, 0), IF(), LL(0), LL(7), P(IADD, 0, 0), LS(0), FI();
        LL(7), PI(3), P(ICMP, PURE_EQUAL, 0), P(PURE_OP_NOT, 0, 0), IF(), LL(0), PI(100), P(IADD, 0, 0), LS(0), FI();
        LL(7), PI(1), P(BITS, PURE_BITS_AND, 0), PI(0), P(ICMP, PURE_EQUAL, 0), IF(), LL(0), PI(2), P(IMUL, 0, 0), LS(0), FI();
        NL(1), NUM(9), P(PURE_OP_LT, 0, 0), IF(), NL(1), NUM(1.5), P(MUL, 0, 0), NS(1), FI();
        LL(7), PI(5), P(ICMP, PURE_GREATER, 0), NL(1), NUM(9), P(PURE_OP_GE, 0, 0), P(PURE_OP_AND, 0, 0), IF(), LL(0), PI(1000), P(IADD, 0, 0), LS(0), FI();
        LL(0), LL(4), P(ICMP, PURE_GREATER, 0), IF(), P(PURE_OP_BREAK, 0, 0), FI(), CLOSE();
        LL(0), PI(16), P(IMUL, 0, 0), LL(7), P(IADD, 0, 0), LS(0), NL(1), P(ST, BRANCH_N, 0);
        {
            int64_t acc = 1, i, left = 11;
            double q = 2.5;
            for (i = 0; i < 12; ++i) {
                if (i < 7) acc += i;
                if (!(i == 3)) acc += 100;
                if ((i & 1) == 0) acc *= 2;
                if (q < 9) q *= 1.5;
                if (i > 5 && q >= 9) acc += 1000;
                if (acc > 5000) { left = i; break; }
            }
            branch_acc = acc * 16 + left, branch_wanted[branch_cases].has_n = true, branch_wanted[branch_cases].n = q;
        }
        /* A count of numbers, its locals kept: a constant stored to one is made in its register (0 in place, -0 read).
         * for k in 0 .. 6 { if k >= 2 { if not (k == 4) { s += k } }; if k < 2.5 { t = z }; s += u; z = -0; u = 0 } */
        branch_end(), branch_begin();
        NUM(0), NS(9), NUM(1), NS(10), NUM(0), NS(11), NUM(3), NS(13), NUM(0), NUM(6), LOOP(8, 0);
        NL(8), NUM(2), P(PURE_OP_GE, 0, 0), at = branch_count, P(JZ, 0, 0), NL(8), NUM(4), P(PURE_OP_EQ, 0, 0), P(PURE_OP_NOT, 0, 0), other = branch_count, P(JZ, 0, 0);
        NL(9), NL(8), P(ADD, 0, 0), NS(9), branch_code[at].arg = branch_code[other].arg = branch_count;
        NL(8), NUM(2.5), P(PURE_OP_LT, 0, 0), IF(), NL(10), NS(11), FI();
        NL(9), NL(13), P(ADD, 0, 0), NS(9), NUM(-0.0), NS(10), NUM(0), NS(13), CLOSE();
        NL(9), NL(11), P(ADD, 0, 0), P(ST, BRANCH_M, 0), NL(10), P(ST, BRANCH_N, 0);
        {
            double s = 0, z = 1, t = 0, u = 3;
            for (int k = 0; k < 6; ++k) {
                if (k >= 2 && !(k == 4)) s += k;
                if (k < 2.5) t = z;
                s += u, z = -0.0, u = 0;
            }
            branch_wanted[branch_cases].has_n = branch_wanted[branch_cases].has_m = true, branch_wanted[branch_cases].n = z, branch_wanted[branch_cases].m = s + t;
        }
        /* Numbers' constants: 24 of them, twice over. */
        branch_end(), branch_begin();
        double sum = 0;
        NUM(0), NS(1);
        for (unsigned j = 0; j < 48; ++j) {
            double c = 0.1 + 0.37 * (j % 24);
            NL(1), NUM(c), P(ADD, 0, 0), NS(1), sum += c;
        }
        NL(1), P(ST, BRANCH_N, 0);
        branch_wanted[branch_cases].has_n = true, branch_wanted[branch_cases].n = sum;
        /* A long block (1,200 constants; over 32 KB of code): each constant is read from after the block, over what
         * lies between, and the comparisons' branches are among the block's. */
        branch_end(), branch_begin();
        sum = 0;
        NUM(0), NS(1);
        for (unsigned j = 0; j < 1200; ++j) {
            double c = 1 + 0.25 * (j % 64);
            NL(1), NUM(c), P(ADD, 0, 0), NS(1), sum += c;
            if (j % 50 == 49) NL(1), NUM(c * 400), P(PURE_OP_GT, 0, 0), IF(), LL(0), PI(1), P(IADD, 0, 0), LS(0), FI(), branch_acc += sum > c * 400;
        }
        NL(1), P(ST, BRANCH_N, 0);
        branch_wanted[branch_cases].has_n = true, branch_wanted[branch_cases].n = sum;
    }
    if (part == 3) {
        /* Places two ways meet with values on the stack. Each case's value goes into n: n = n * 31 + the value (the
         * number local 7 on the way). */
#define FOLD() (NL(7), NUM(31), P(MUL, 0, 0), P(ADD, 0, 0), NS(7), fold = fold * 31 + made)
#define OPEN_CASE() (NUM(0), NS(7), fold = 0)
#define CLOSE_CASE() (NL(7), P(ST, BRANCH_N, 0), branch_wanted[branch_cases].has_n = true, branch_wanted[branch_cases].n = fold, branch_end(), branch_begin())
        double fold, made;
        unsigned jump, ats[8];
        /* A value of two ways: v = a < b ? a + 1 : b * 2, then v * v by a PICK; two constants under a local, then the
         * top alone by a SLIDE; two i64s, one an operation that waited. */
        OPEN_CASE();
        for (unsigned k = 0; k < 3; ++k) {
            static const double ab[][2] = {{1, 2}, {2, 1}, {3, 3}};
            double a = ab[k][0], b = ab[k][1], v = a < b ? a + 1 : b * 2;
            NUM(a), NS(1), NUM(b), NS(2), PI((int64_t)a), LS(3), PI((int64_t)b), LS(4);
            NL(1), NL(2), P(PURE_OP_LT, 0, 0), IF(), NL(1), NUM(1), P(ADD, 0, 0), jump = branch_count, P(JMP, 0, 0), FI(), NL(2), NUM(2), P(MUL, 0, 0);
            branch_code[jump].arg = branch_count, P(PICK, 0, 0), P(MUL, 0, 0), made = v * v, FOLD();
            NL(1), NL(1), NL(2), P(PURE_OP_LT, 0, 0), IF(), NUM(5), jump = branch_count, P(JMP, 0, 0), FI(), NUM(7);
            branch_code[jump].arg = branch_count, P(SLIDE, 1, 0), made = a < b ? 5 : 7, FOLD();
            LL(3), LL(4), P(ICMP, PURE_LESS, 0), IF(), LL(3), PI(5), P(IADD, 0, 0), jump = branch_count, P(JMP, 0, 0), FI(), LL(4), PI(3), P(BITS, PURE_BITS_LEFT, 0);
            branch_code[jump].arg = branch_count, P(NFROM, 0, 0), made = a < b ? a + 5 : b * 8, FOLD();
        }
        CLOSE_CASE();
        /* The shape short-circuit leaves: (x == 1 or x == 2 or x == 3) ? 10 : 20, each `or` a value of two ways that a JZ
         * takes where they meet. */
        OPEN_CASE();
        for (unsigned x = 1; x <= 4; ++x) {
            NUM(x), NS(1);
            NL(1), NUM(1), P(PURE_OP_EQ, 0, 0), IF(), FLAG(1), jump = branch_count, P(JMP, 0, 0), FI(), NL(1), NUM(2), P(PURE_OP_EQ, 0, 0);
            branch_code[jump].arg = branch_count, IF(), FLAG(1), jump = branch_count, P(JMP, 0, 0), FI(), NL(1), NUM(3), P(PURE_OP_EQ, 0, 0);
            branch_code[jump].arg = branch_count, IF(), NUM(10), jump = branch_count, P(JMP, 0, 0), FI(), NUM(20);
            branch_code[jump].arg = branch_count, made = x <= 3 ? 10 : 20, FOLD();
        }
        CLOSE_CASE();
        /* Two values that lie in each other's registers on a later way, which is a branch on a condition: a bool's JZ, a
         * comparison of numbers and its JZ, an i64's with a small constant, a NOT's. [a, b]; if f { [b, a]; if g { [b, a + 1] } }; a - b
         * of what is there. */
        for (unsigned variant = 0; variant < 4; ++variant) {
            OPEN_CASE();
            for (unsigned flags = 0; flags < 4; ++flags) {
                bool f = flags & 1, g = flags >> 1, on = variant == 3 ? !g : g;
                NUM(9), NS(1), NUM(4), NS(2), FLAG(f), BS(5), FLAG(g), BS(6), NUM(g), NS(8), PI(g ? 3 : 9), LS(3);
                NL(1), NL(2), BL(5), ats[0] = branch_count, P(JZ, 0, 0), P(SLIDE, 1, 0), NL(1);
                if (variant == 0) BL(6);
                else if (variant == 1) NL(8), NUM(0.5), P(PURE_OP_GT, 0, 0);
                else if (variant == 2) LL(3), PI(7), P(ICMP, PURE_LESS, 0);
                else BL(6), P(PURE_OP_NOT, 0, 0);
                ats[1] = branch_count, P(JZ, 0, 0), NUM(1), P(ADD, 0, 0);
                branch_code[ats[0]].arg = branch_code[ats[1]].arg = branch_count, P(PURE_OP_SUB, 0, 0), made = !f ? 9 - 4 : !on ? 4 - 9 : 4 - 10, FOLD();
            }
            CLOSE_CASE();
        }
        /* Eight places ahead at once, each with one value more than the last (more than the registers hold beside a
         * comparison's operands): a[0] .. a[7], leaving at the first k with not (c > k); the sum of what is there. */
        OPEN_CASE();
        for (unsigned c = 0; c <= 9; c += 3) {
            NUM(c), NS(1), made = 0;
            for (unsigned k = 0; k < 8; ++k) NUM(k + 1), NL(1), NUM(k), P(PURE_OP_GT, 0, 0), ats[k] = branch_count, P(JZ, 0, 0), made += k <= c ? k + 1 : 0;
            NUM(100), P(ADD, 0, 0), made += c > 7 ? 100 : 0;
            for (unsigned k = 8; k-- > 0;) {
                branch_code[ats[k]].arg = branch_count;
                if (k) P(ADD, 0, 0);
            }
            FOLD();
        }
        CLOSE_CASE();
        /* One way through a step (its value in a slot, frame->sp written), the other not; a step after they meet. Either
         * way first. (f ? 17 mod 5 : 17 * 2) mod 7, the remainder of 17 and 5 and the value where they meet each
         * through its text and back (THROUGH: two steps, the same number; a MOD has code of its own). */
#define THROUGH() (P(PURE_OP_NUM_TEXT, 0, 0), P(PURE_OP_NUM_PARSE, 0, 0))
        OPEN_CASE();
        for (unsigned k = 0; k < 4; ++k) {
            bool f = k & 1, first = k >> 1;
            NUM(17), NS(1), NUM(5), NS(2), FLAG(f == first), BS(5), BL(5), IF();
            if (first) NL(1), NL(2), P(PURE_OP_MOD, 0, 0), THROUGH();
            else NL(1), NUM(2), P(MUL, 0, 0);
            jump = branch_count, P(JMP, 0, 0), FI();
            if (first) NL(1), NUM(2), P(MUL, 0, 0);
            else NL(1), NL(2), P(PURE_OP_MOD, 0, 0), THROUGH();
            branch_code[jump].arg = branch_count, THROUGH(), NUM(7), P(PURE_OP_MOD, 0, 0), made = f ? 2 : 6, FOLD();
        }
        CLOSE_CASE();
        /* In a loop that keeps its locals: a value that is a kept local as it was read, across a branch and across a
         * jump. for i in 0 .. 6 { s += i < 3 ? x + 1 : x; t += i < 4 ? x : x + i; [x]; if i < 2 { x = 100 }; x = it }:
         * the last writes the local on one way while what was read of it lies on the stack, and stores that back
         * where the ways meet (the value there is no longer the local's register as read: its store has code). */
        OPEN_CASE();
        NUM(0), NS(8), NUM(0), NS(10), NUM(3), NS(9), NUM(0), NUM(6), LOOP(1, 0);
        NL(9), NL(1), NUM(3), P(PURE_OP_LT, 0, 0), IF(), NUM(1), P(ADD, 0, 0), FI(), NL(8), P(ADD, 0, 0), NS(8);
        NL(1), NUM(4), P(PURE_OP_LT, 0, 0), IF(), NL(9), jump = branch_count, P(JMP, 0, 0), FI(), NL(9), NL(1), P(ADD, 0, 0);
        branch_code[jump].arg = branch_count, NL(10), P(ADD, 0, 0), NS(10);
        NL(9), NL(1), NUM(2), P(PURE_OP_LT, 0, 0), IF(), NUM(100), NS(9), FI(), NS(9), CLOSE();
        NL(8), made = 3 * 3 + 3 * 4, FOLD(), NL(10), made = 4 * 3 + (3 + 4) + (3 + 5), FOLD();
        /* A place ahead with a value, and a loop on the way there. [v]; if f { s = v; for i in 0 .. 4 { s += i }; [s] } */
        for (unsigned f = 0; f < 2; ++f) {
            NUM(11), NS(1), FLAG(f), BS(5), NL(1), BL(5), IF(), NS(8), NUM(0), NUM(4), LOOP(2, 0), NL(8), NL(2), P(ADD, 0, 0), NS(8), CLOSE(), NL(8), FI();
            made = f ? 11 + 6 : 11, FOLD();
        }
        CLOSE_CASE();
        /* An operation that waits (a & 12 of i64s), on the way that leaves first for the place and on the one that
         * comes after it. The other way's value is 24, whose & with 12, with a and with b is not itself, whichever of
         * them the operation's registers hold on that way; and where the operation comes after, a value is slid from
         * under it, so that its operand lies in another register than the place's. a < b ? a & 12 : c, and
         * a < b ? c : a & 12. */
        OPEN_CASE();
        for (unsigned k = 0; k < 4; ++k) {
            bool less = k & 1, first = k >> 1;
            int64_t a = less ? 13 : 7, b = less ? 14 : 3;
            PI(a), LS(3), PI(b), LS(4), PI(24), LS(6), LL(3), LL(4), P(ICMP, PURE_LESS, 0), IF();
            if (first) LL(3), PI(12), P(BITS, PURE_BITS_AND, 0);
            else LL(6);
            jump = branch_count, P(JMP, 0, 0), FI();
            if (first) LL(6);
            else LL(4), LL(3), PI(12), P(BITS, PURE_BITS_AND, 0), P(PURE_OP_SLIDE, 1, 0);
            branch_code[jump].arg = branch_count, P(NFROM, 0, 0), made = (double)(less == first ? a & 12 : 24), FOLD();
        }
        CLOSE_CASE();
        /* A constant on one way where the other's value is in its slot (it came through a step), either way first:
         * (f ? 17 mod 5 : 3) mod 7 and (f ? 3 : 17 mod 5) mod 7. */
        OPEN_CASE();
        for (unsigned k = 0; k < 4; ++k) {
            bool f = k & 1, first = k >> 1;
            NUM(17), NS(1), NUM(5), NS(2), FLAG(f), BS(5), BL(5), IF();
            if (first) NL(1), NL(2), P(PURE_OP_MOD, 0, 0), THROUGH();
            else NUM(3);
            jump = branch_count, P(JMP, 0, 0), FI();
            if (first) NUM(3);
            else NL(1), NL(2), P(PURE_OP_MOD, 0, 0), THROUGH();
            branch_code[jump].arg = branch_count, THROUGH(), NUM(7), P(PURE_OP_MOD, 0, 0), made = f == first ? 2 : 3, FOLD();
        }
        CLOSE_CASE();
        /* frame->sp is not known of a place its ways have otherwise: one way goes through a step that leaves two values
         * (m and 17 mod 5), the other comes with frame->sp as the step before left it, at one value, and a constant
         * above; a step where they meet, either way first. m = 17 mod 7 (3), through its text and back; where they
         * meet the value above m becomes its text's length (the text made by a step, of the value frame->sp says is
         * the top, and its characters counted by a step: a text's bytes are counted by the code itself, from the slot
         * the code says, where another run may have left the right text): f ? m mod length(17 mod 5) :
         * m mod length(1234), which are 0 and 3, and the other way round. With frame->sp one too low those steps take
         * m: 1 mod 1234, which is neither answer. */
        OPEN_CASE();
        for (unsigned k = 0; k < 4; ++k) {
            bool f = k & 1, first = k >> 1;
            NUM(17), NS(1), NUM(5), NS(2), FLAG(f), BS(5), NL(1), NUM(7), P(PURE_OP_MOD, 0, 0), THROUGH(), BL(5), IF();
            if (first) NL(1), NL(2), P(PURE_OP_MOD, 0, 0), THROUGH();
            else NUM(1234);
            jump = branch_count, P(JMP, 0, 0), FI();
            if (first) NUM(1234);
            else NL(1), NL(2), P(PURE_OP_MOD, 0, 0), THROUGH();
            branch_code[jump].arg = branch_count, P(PURE_OP_NUM_TEXT, 0, 0), P(PURE_OP_CHARS, 0, 0), P(PURE_OP_MOD, 0, 0);
            made = f == first ? 0 : 3, FOLD();
        }
#undef THROUGH
        CLOSE_CASE();
        /* Three ways to one place: the second that jumps there comes after the first and is moved to the place's shape
         * (its value a constant, the place's register holding the bool the branch before read). f ? a : g ? 7 : b. */
        OPEN_CASE();
        for (unsigned k = 0; k < 4; ++k) {
            bool f = k & 1, g = k >> 1;
            NUM(1.5), NS(1), NUM(2.5), NS(2), FLAG(f), BS(5), FLAG(g), BS(6), BL(5), IF(), NL(1), jump = branch_count, P(JMP, 0, 0), FI();
            BL(6), IF(), NUM(7), other = branch_count, P(JMP, 0, 0), FI(), NL(2);
            branch_code[jump].arg = branch_code[other].arg = branch_count, made = f ? 1.5 : g ? 7 : 2.5, FOLD();
        }
        CLOSE_CASE();
        /* A result made in the register the place ahead has it in, with an operation under it that waits and holds no
         * register of its own (its operands are locals the loop keeps): where the way is moved to the place the
         * operation is made in a register taken then, which is not the result's. The first way leaves its lower value
         * in the higher register. Twice: f ? (c + d) - (a + b) : (a & b) - (c + d). */
        OPEN_CASE();
        for (unsigned f = 0; f < 2; ++f) {
            PI(13), LS(3), PI(7), LS(4), PI(100), LS(6), PI(20), LS(11), NUM(0), NS(8), FLAG(f), BS(5), NUM(0), NUM(2), LOOP(1, 0), BL(5), IF();
            LL(3), LL(4), P(IADD, 0, 0), LL(6), LL(11), P(IADD, 0, 0), P(PURE_OP_SLIDE, 1, 0), LL(3), LL(4), P(IADD, 0, 0);
            jump = branch_count, P(JMP, 0, 0), FI(), LL(3), LL(4), P(BITS, PURE_BITS_AND, 0), LL(6), LL(11), P(IADD, 0, 0);
            branch_code[jump].arg = branch_count, P(ISUB, 0, 0), P(NFROM, 0, 0), NL(8), P(ADD, 0, 0), NS(8), CLOSE();
            NL(8), made = 2 * (f ? (100 + 20) - (13 + 7) : (13 & 7) - (100 + 20)), FOLD();
        }
        CLOSE_CASE();
#undef FOLD
#undef OPEN_CASE
#undef CLOSE_CASE
    }
    branch_end();
    CHECK(branch_cases <= BRANCH_CASES && branch_count <= LEN(branch_code) && !depth);
    return branch_count;
}

/* What it is for, counted in the code's length: a statement written five times over is four times that statement's
 * words longer. Each is a condition and its branch (to the instruction after it), its operands read from memory. */
/* (the checking builds write over the registers after a step: 24 words more a step) */
#ifdef PURE_STACK_TEST
enum { STEP_FORGETS = 24 };
#else
enum { STEP_FORGETS = 0 };
#endif
enum { JOIN_WORDS_VALUE = 28, JOIN_WORDS_PLACE = 18, JOIN_WORDS_SP = 46 + 3 * STEP_FORGETS, JOIN_WORDS_FREE = 37, JOIN_WORDS_ONE = 18 };
static void branch_lengths(Spec spec) {
    const struct { O body[12]; unsigned length, words; } counted[] = {
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_LT, 0, 0}, {JZ, 0, 0}}, 4, 4},  /* two reads, the comparison, the branch */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 2.5}, {PURE_OP_LT, 0, 0}, {JZ, 0, 0}}, 4, 6},                 /* (the constant's read a word, and its 8 bytes) */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {C, 0, 0}, {PURE_OP_LT, 0, 0}, {JZ, 0, 0}}, 4, 4},                   /* (0 made: a word) */
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(3), 0}, IC(7), {ICMP, PURE_LESS, 0}, {JZ, 0, 0}}, 4, 3},          /* (the constant in the comparison) */
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(3), 0}, IC(0), {ICMP, PURE_EQUAL, 0}, {JZ, 0, 0}}, 4, 2},         /* (a branch on 0) */
        {{{PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {PURE_OP_NOT, 0, 0}, {JZ, 0, 0}}, 3, 3},
        {{{PURE_OP_LOCAL_LOAD, I64_LOCAL(3), 0}, {PURE_OP_LOCAL_LOAD, I64_LOCAL(4), 0}, {ICMP, PURE_LESS, 0}, {PURE_OP_NOT, 0, 0}, {JZ, 0, 0}}, 5, 4},
        {{{PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {PURE_OP_LOCAL_LOAD, 6 | 2u << 8, 0}, {PURE_OP_AND, 0, 0}, {JZ, 0, 0}}, 4, 6}, /* (0 made, each against it, the branch) */
        {{{C, 0, 1.5}, {C, 0, 2.5}, {PURE_OP_LT, 0, 0}, {JZ, 0, 0}}, 4, 5}, /* (a value the verifier knows is no comparison's: the constant read, and the branch on it) */
        /* Where ways meet with a value (a JZ's or a JMP's place here is counted from its statement's first instruction).
         * n = a < b ? a + b : a - b: the value of each way is made in one register and stored from it. */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_LT, 0, 0}, {JZ, 8, 0}, {PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {ADD, 0, 0},
          {JMP, 11, 0}, {PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_SUB, 0, 0}, {PURE_OP_LOCAL_STORE, 7, 0}}, 12, JOIN_WORDS_VALUE},
        /* [a]; if f { if g { a + b } }: the second branch finds its value where the place has it and is one word. */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {JZ, 7, 0}, {PURE_OP_LOCAL_LOAD, 6 | 2u << 8, 0}, {JZ, 7, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {ADD, 0, 0},
          {PURE_OP_LOCAL_STORE, 7, 0}}, 8, JOIN_WORDS_PLACE},
        /* [a, now]; if f { + b }; through its text and back; +: every way has frame->sp as the first step (NOW's) left
         * it, and the step where they meet (the text's) does not write it again. */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_NOW, 0, 0}, {PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {JZ, 6, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {ADD, 0, 0},
          {PURE_OP_NUM_TEXT, 0, 0}, {PURE_OP_NUM_PARSE, 0, 0}, {ADD, 0, 0}, {PURE_OP_LOCAL_STORE, 7, 0}}, 10, JOIN_WORDS_SP},
        /* [a]; if f { [b] in a's place }; + a + a + a: the registers a way holds before the place are free after it. The
         * way from above has its value in another register than the place's; with that one not given back each time,
         * the fifth time has no register for its four values and writes one to its slot. */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {JZ, 5, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_SLIDE, 1, 0},
          {PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 1, 0}, {ADD, 0, 0}, {ADD, 0, 0}, {ADD, 0, 0},
          {PURE_OP_LOCAL_STORE, 7, 0}}, 12, JOIN_WORDS_FREE},
        /* [a, b]; if f { 7 in b's place }; a + b: of the two values the way from above brings, the one that lies where
         * the place has it is not moved. */
        {{{PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 2, 0}, {PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {JZ, 6, 0}, {C, 0, 7}, {PURE_OP_SLIDE, 1, 0},
          {ADD, 0, 0}, {PURE_OP_LOCAL_STORE, 7, 0}}, 8, JOIN_WORDS_ONE},
    };
    for (size_t k = 0; k < LEN(counted); ++k) {
        size_t bytes[2];
        for (unsigned times = 1; times <= 5; times += 4) {
            branch_count = 0;
            NUM(1.5), NS(1), NUM(2.5), NS(2), PI(3), LS(3), PI(4), LS(4), FLAG(1), BS(5), FLAG(0), BS(6);
            for (unsigned t = 0; t < times; ++t)
                for (unsigned i = 0, first = branch_count; i < counted[k].length; ++i) {
                    branch_code[branch_count] = counted[k].body[i];
                    if (branch_code[branch_count].op == JZ || branch_code[branch_count].op == JMP)
                        branch_code[branch_count].arg = branch_code[branch_count].arg ? first + branch_code[branch_count].arg : branch_count + 1;
                    ++branch_count;
                }
            NL(1), P(ST, BRANCH_N, 0);
            H one = {1, 0, branch_count};
            spec.in = branch_inputs, spec.ni = 1, spec.h = &one, spec.nh = 1, spec.o = branch_code, spec.no = branch_count;
            if (load(spec, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted branches: statement %zu: %s\n", k, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * counted[k].words * sizeof(uint32_t)) {
            fprintf(stderr, "emitted branches: statement %zu is %zu bytes of code a time, not %zu\n", k, (bytes[1] - bytes[0]) / 4,
                    counted[k].words * sizeof(uint32_t));
            abort();
        }
    }
}
#undef P
#undef PI
#undef LL
#undef LS
#undef NL
#undef NS
#undef BL
#undef BS
#undef NUM
#undef FLAG
#undef IF
#undef FI
#undef LOOP
#undef CLOSE

/* One of the three modules, on the emitted code and on the executor alone; whether code was made (none where the
 * emitter makes none for the machine). */
static bool branches_of(unsigned part, Spec *spec, unsigned *cases) {
    enum { N = BRANCH_N, M = BRANCH_M, IV = BRANCH_I };
    static const S nums[] = {{"n", 0}, {"m", 0}};
    static const T states[] = {{"i", PURE_STATE_I64, 0}};
    unsigned count = branch_build(part);
    *cases = branch_cases;
    *spec = (Spec){nums, 2, branch_inputs, branch_cases, NULL, 0, branch_handlers, branch_cases, branch_code, count, NULL, 0, states, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load(*spec, &module_a) != PURE_OK) { fprintf(stderr, "emitted branches: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load(*spec, &module_b) == PURE_OK && !module_b.jit);
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    for (uint32_t k = 0; k < branch_cases; ++k) {
        PureResult ra = press(&a, k), rb = press(&b, k);
        bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.values[IV].i64 == b.values[IV].i64 &&
                    !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N])) && !memcmp(&a.values[M], &b.values[M], sizeof(a.values[M]));
        bool right = rb == PURE_OK && b.values[IV].i64 == branch_wanted[k].i &&
                     (!branch_wanted[k].has_n || !memcmp(&b.values[N].num, &branch_wanted[k].n, sizeof(double))) &&
                     (!branch_wanted[k].has_m || !memcmp(&b.values[M].num, &branch_wanted[k].m, sizeof(double)));
        if (!same || !right) {
            fprintf(stderr, "emitted branches: module %u, case %u (instruction %u): result %d and %d, fault %d at %u and %d at %u, work %llu and %llu, "
                            "i %llx and %llx (wanted %llx), n %g and %g (wanted %g), m %g and %g (wanted %g)\n",
                    part, (unsigned)k, (unsigned)branch_handlers[k].start, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc,
                    (unsigned long long)a.work, (unsigned long long)b.work, (unsigned long long)a.values[IV].i64, (unsigned long long)b.values[IV].i64,
                    (unsigned long long)branch_wanted[k].i, a.values[N].num, b.values[N].num, branch_wanted[k].n, a.values[M].num, b.values[M].num,
                    branch_wanted[k].m);
            abort();
        }
    }
    /* Under every work budget: the same result, fault, place, work and states. */
    unsigned passed = 0;
    for (uint64_t budget = 1; budget <= 600; ++budget) {
        pure_app_work(&a, budget), pure_app_work(&b, budget);
        for (uint32_t k = 0; k < branch_cases; ++k) {
            PureResult ra = press(&a, k), rb = press(&b, k);
            CHECK(ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.values[IV].i64 == b.values[IV].i64 &&
                  !memcmp(&a.values[N], &b.values[N], sizeof(a.values[N])) && !memcmp(&a.values[M], &b.values[M], sizeof(a.values[M])));
            passed += ra == PURE_OK;
        }
    }
    CHECK(passed < 600 * branch_cases && (part != 2 || passed));
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_b);
    bool made = module_a.jit != NULL;
    pure_module_release(&module_a);
    return made;
}

/* The emitter reads no further than its block. A view's block is the last of the code and ends in a comparison; after
 * the code are the constants' offsets (0, 7, 14, 20), which read as an instruction are a JZ (20) of 14. */
static void branch_within(void) {
    static const S nums[] = {{"n", 0}};
    static const I inputs[] = {KEY("more", "KeyM")};
    /* (and before it a view whose branch goes to its block's end with a value on the stack: n > 3 ? n + 1 : n. The
     * block's end takes the value in its slot, where the view's value is read) */
    static const O code[] = {{L, 0, 0}, {C, 0, 2}, {ADD, 0, 0}, {ST, 0, 0}, {L, 0, 0}, {L, 0, 0}, {C, 0, 3}, {GT, 0, 0}, {JZ, 11, 0}, {C, 0, 1}, {ADD, 0, 0},
                             {L, 0, 0}, {C, 0, 3}, {GT, 0, 0}};
    static const H handlers[] = {{1, 0, 4}};
    static const V views[] = {{"step", 4, 7}, {"big", 11, 3 | BOOL_VIEW}};
    static const char *const texts[] = {"aaaaaaa", "bbbbbbb", "cccccc", "d"};
    Spec spec = {nums, 1, inputs, 1, views, 2, handlers, 1, code, LEN(code), NULL, 0, NULL, 0, texts, 4, NULL, 0, NULL, 0, NULL, 0};
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load(spec, &module_a) != PURE_OK) { fprintf(stderr, "a branch within its block: %s\n", error); abort(); }
    const PureOp *after = module_a.code + module_a.code_count; /* (the module's own bytes: the offsets' table) */
    CHECK(module_a.views == 2 && module_a.view_code[1].start + module_a.view_code[1].length == module_a.code_count &&
          module_a.code[module_a.code_count - 1].op == PURE_OP_GT && (const void *)after == (const void *)module_a.constant_offset &&
          module_a.constants == 4 && module_a.constant_offset[2] == 14 && module_a.constant_offset[3] == PURE_OP_JZ);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && number_view(&app, 1) == 0 && number_view(&app, 0) == 0);
    CHECK(press(&app, 0) == PURE_OK && number_view(&app, 1) == 0 && number_view(&app, 0) == 2);
    CHECK(press(&app, 0) == PURE_OK && number_view(&app, 1) == 1 && number_view(&app, 0) == 5);
    app.values[0].num = 9;
    CHECK(number_view(&app, 0) == 10);
    app.values[0].num = 2; /* (the way that goes to the block's end, after one that left another number in the slot) */
    CHECK(number_view(&app, 0) == 2 && number_view(&app, 1) == 0);
    pure_app_stop(&app);
    pure_module_release(&module_a);
}

/* The emitter holds a way's height to its place's itself. n = a; if f { [b]; if g { }; + b }: the second JZ, changed
 * by hand to go where the first does, leaves for that place with two values where the first way left with one (the
 * verifier refuses such a module): no code is made of it. */
static void branch_heights(void) {
#if defined(__aarch64__) && defined(__linux__)
    static const S nums[] = {{"n", 0}};
    static const I inputs[] = {KEY("more", "KeyM")};
    static const O code[] = {
        {C, 0, 1.5}, {PURE_OP_LOCAL_STORE, 1, 0}, {C, 0, 2.5}, {PURE_OP_LOCAL_STORE, 2, 0}, {C, 1, 1}, {PURE_OP_LOCAL_STORE, 5 | 2u << 8, 0},
        {C, 1, 1}, {PURE_OP_LOCAL_STORE, 6 | 2u << 8, 0},
        {PURE_OP_LOCAL_LOAD, 1, 0}, {PURE_OP_LOCAL_LOAD, 5 | 2u << 8, 0}, {JZ, 15, 0}, {PURE_OP_LOCAL_LOAD, 2, 0},
        {PURE_OP_LOCAL_LOAD, 6 | 2u << 8, 0}, {JZ, 14, 0}, {ADD, 0, 0}, {ST, 0, 0},
    };
    static const H handlers[] = {{1, 0, 16}};
    Spec spec = {nums, 1, inputs, 1, NULL, 0, handlers, 1, code, LEN(code), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
    if (load(spec, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "a branch's height: %s\n", error); abort(); }
    CHECK(module_a.code[13].op == JZ && module_a.code[13].arg == 14 && module_a.code[10].op == JZ && module_a.code[10].arg == 15);
    module_a.code[13].arg = 15;
    CHECK(!pure_emit_make(&module_a));
    module_a.code[13].arg = 14;
    struct PureJit *again = pure_emit_make(&module_a); /* (and of the code as it was, it makes it) */
    CHECK(again);
    pure_jit_free(again);
    PureApp app;
    CHECK(pure_app_start(&app, &module_a, (PureData){0}) == PURE_OK && press(&app, 0) == PURE_OK && app.values[0].num == 4);
    pure_app_stop(&app);
    pure_module_release(&module_a);
#endif
}

static void emitted_branches(void) {
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    unsigned cases = 0, conditions = 0, many;
    bool made = true;
    Spec spec;
    for (unsigned part = 0; part < 4; ++part) made = branches_of(part, &spec, &many) && made, cases += many, conditions += branch_conditions;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (made) branch_lengths(spec);
    branch_within();
    branch_heights();
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_branches\":{\"cases\":%u,\"conditions\":%u}}\n", cases, conditions);
}

/* ---- A call written in where it is (docs/design/030) ------------------------------------------------------------
 * The emitted code has a function's body where a call of it stands, when the function is made of scalars alone: its
 * locals registers, no frame opened, its work and what its frame would count held as the executor's call holds them.
 * Each handler runs on the emitted code and on the executor alone: the same result, fault and its place, work, growth
 * and states, and the answers as this C computes them. Which CALLs have the body where they stand is read off the
 * code: a call that goes to a function's own code has a place its RETURN comes back to. */
enum { CALLS_N, CALLS_M, CALLS_I, CALLS_ROWS, CALLS_HANDLERS = 26, CALLS_FNS = 57, CALLS_SITES = 164 };
static O calls_code[8192];
static unsigned calls_count, calls_cases, calls_fn_count, calls_site_count;
static FN calls_fns[CALLS_FNS];
static H calls_handlers[CALLS_HANDLERS];
static I calls_inputs[CALLS_HANDLERS];
static char calls_names[CALLS_HANDLERS][8], calls_keys[CALLS_HANDLERS][8];
static struct { bool has_i, has_n, has_m; int64_t i; double n, m; PureFault fault; uint32_t fault_pc; } calls_wanted[CALLS_HANDLERS];
static struct { uint32_t pc; bool own; } calls_sites[CALLS_SITES]; /* a CALL, and whether it goes to the function's own code */

static unsigned calls_fn(unsigned params, unsigned results, unsigned t0, unsigned t1, unsigned t2, unsigned t3) {
    calls_fns[calls_fn_count] = (FN){calls_count, 0, (uint8_t)params, (uint8_t)results, {(uint8_t)t0, (uint8_t)t1, (uint8_t)t2, (uint8_t)t3}, {0}};
    return calls_fn_count;
}
static void calls_fn_end(void) {
    calls_fns[calls_fn_count].length = calls_count - calls_fns[calls_fn_count].start;
    ++calls_fn_count;
}
static void calls_call(unsigned function, bool own) {
    calls_sites[calls_site_count].pc = calls_count, calls_sites[calls_site_count++].own = own;
    calls_code[calls_count++] = (O){CALL, function, 0};
}

/* The functions as C has them. */
static int64_t c_add3(int64_t a, int64_t b, int64_t c) { return a + b + c; }
static double c_mix(double x, int64_t k) {
    double t = x * 2;
    if (k < 3) t = t + 1;
    return t + (double)k;
}
static int64_t c_sel(int64_t a, int64_t b) { return a < b ? b ^ a : a == b ? 7 : a; }
static int64_t c_bits(int64_t a) { return (int64_t)((uint64_t)a << 3) ^ a; }
static int64_t c_nest2(int64_t a, int64_t b) { return c_sel(c_add3(a, b, 1), c_bits(b)); }
static int64_t c_nest3(int64_t a) {
    int64_t u = c_nest2(a, 5);
    return c_nest2(u, a) + u;
}
static int64_t c_quot(int64_t a, int64_t b) { /* floored */
    int64_t q = a / b;
    return a % b && (a < 0) != (b < 0) ? q - 1 : q;
}
static int64_t c_fib(int64_t n) { return n < 2 ? n : c_fib(n - 1) + c_fib(n - 2); }
static double c_both(double a, double b) { return a < b ? b - a : a - b; }
static int64_t c_zero(int64_t a) {
    int64_t t = 0;
    if (a > 0) t = a;
    return t + 1;
}
static int64_t c_pick(int64_t a, int64_t b) { return (a > b ? a : b) + 1; }
static int64_t c_tall(int64_t a) { return 36 * a; }
static double c_zeron(double x) {
    double t = 0;
    if (x > 0) t = x;
    return t + 1;
}
static int64_t c_duo(int64_t a) { return (a + 1) * 100 + a * 2; }
static double c_ahead(double c, int deep) { /* a[0] .. a[7] = 1 .. 8, as far as the first k with not (c > k); past the eighth, what is one deeper */
    double s = 0;
    for (int k = 0; k < 8; ++k) s += k <= c ? k + 1 : 0;
    return c > 7 ? s + (deep ? c_ahead(c, deep - 1) : c_zeron(c)) : s;
}

/* And the functions whose bodies are set aside (a body its way leaves the function by). */
static int64_t c_early(int64_t a) { return a < 3 ? a + 1 : a * 2; }
static int64_t c_rank(int64_t a) {
    for (int k = 1; k <= 10; ++k)
        if (a < k) return k * 11;
    return a;
}
static int64_t c_gate(int64_t a, bool p) { return p ? a + 1 : a != 7 ? a * 2 : -7; }
static double c_nums(double x, double y) { return x > 0 && y > 0 ? x * y : !(x < y) ? x - y : -1; }
static int64_t c_safe(int64_t a, int64_t b) { return a < 0 ? c_quot(a, b) : a + b; } /* (a 10 at most: past it the sum is over an i64's end) */
static int64_t c_deepret(int64_t a) { return a < 5 ? a + 1 : a * 3 + 7; }
static int64_t c_mixr(int64_t a, int64_t b) {
    int64_t v = a > b ? a : b;
    return a < 0 ? -1 : b == 9 ? v * 2 : v + 1;
}
static int64_t c_nested(int64_t a) { return a < 5 ? 1 : a; }
static int64_t c_into(int64_t a) { return a >= 0 ? 2 : a < -5 ? 3 : 30; }
static int64_t c_find(int64_t k) {
    int64_t acc = 0;
    for (int64_t i = 0; i < 100; ++i) {
        acc += i;
        if (acc > k) {
            int64_t sum = k + i + acc;
            for (int64_t j = 1; j <= 12; ++j) sum += acc / j;
            return sum;
        }
    }
    return -1;
}
static int64_t c_kept(int64_t k) {
    int64_t acc = 0;
    for (int64_t i = 0; i < 100; ++i) {
        acc += i;
        if (acc > k) return acc * 2 + i;
    }
    return -1;
}
static double c_findn(double x) {
    double s = 0;
    for (int i = 0; i < 100; ++i) {
        s += 1.5;
        if (s > x) return 7 * s + 21 + x + i; /* ((s + 1) + ... + (s + 6)) + x + i + s */
    }
    return -1;
}
static double c_numr(double x, double y) { return y > 4 ? x * 3 + y * 2 : x * 3 - y; }
static int64_t c_scan(int64_t k) {
    for (int64_t i = 0; i < 10; ++i)
        if (i == k) {
            int64_t s = 0;
            for (int64_t j = 0; j < i; ++j) s += j;
            return s + 100;
        }
    return -1;
}

enum { CALLS_DEEP_CASE = 25, CALLS_STATEMENTS = 12, CALLS_NEST3 = 10, CALLS_LONG = 11, CALLS_FAR = 12, CALLS_LATE = 13, CALLS_ASIDE = 14, CALLS_EARLY = 15, CALLS_RANK = 16,
       CALLS_ASIDE_CASES = 10, CALLS_FAR_STATES = 4100, CALLS_LATE_SUMS = 870, CALLS_LATE_FIRST = 690 };
static uint32_t calls_divide, calls_overflow, calls_sum, calls_deep_a, calls_deep_b, calls_deep_r, calls_dead;
static uint32_t calls_fib_first, calls_late, calls_aside_divide[2], calls_aside_overflow[2], calls_ret_first, calls_ret_second;
static unsigned calls_rec, calls_ha, calls_hb, calls_tall, calls_nest3, calls_wide[2], calls_long[2], calls_nest3_total, calls_first_statement, calls_statement_fns[CALLS_STATEMENTS];

#define P(...) (calls_code[calls_count++] = (O){__VA_ARGS__})
#define PI(v) (calls_code[calls_count++] = IC(v))
#define LL(slot) P(PURE_OP_LOCAL_LOAD, I64_LOCAL(slot), 0)
#define LS(slot) P(PURE_OP_LOCAL_STORE, I64_LOCAL(slot), 0)
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define BL(slot) P(PURE_OP_LOCAL_LOAD, (slot) | 2u << 8, 0)
#define BS(slot) P(PURE_OP_LOCAL_STORE, (slot) | 2u << 8, 0)
#define NUM(v) P(C, 0, (v))
#define FLAG(v) P(C, 1, (v))
#define BIT(how) P(PURE_OP_I64_BITS, (how), 0)
#define IF() (at = calls_count, P(JZ, 0, 0))
#define FI() (calls_code[at].arg = calls_count)
#define LOOP(slot, flags) (opened = calls_count, P(PURE_OP_LOOP, (slot) | (flags), 0))
#define CLOSE() (calls_code[opened].arg |= (calls_count - opened - 1) << 16)
#define INL(f) calls_call((f), false) /* a call whose function's body is where it stands */
#define OWN(f) calls_call((f), true) /* a call that goes to its function's own code */
#define BEGIN() (snprintf(calls_names[calls_cases], 8, "c%u", calls_cases), snprintf(calls_keys[calls_cases], 8, "Key%c", 'A' + (int)calls_cases), \
                 calls_inputs[calls_cases] = (I){calls_names[calls_cases], calls_keys[calls_cases], 0, NULL, 0}, calls_handlers[calls_cases] = (H){2 * calls_cases + 1, calls_count, 0})
#define END() (calls_handlers[calls_cases].length = calls_count - calls_handlers[calls_cases].start, ++calls_cases)
#define WANT_I(v) (calls_wanted[calls_cases].has_i = true, calls_wanted[calls_cases].i = (v))
#define WANT_N(v) (calls_wanted[calls_cases].has_n = true, calls_wanted[calls_cases].n = (v))
#define WANT_M(v) (calls_wanted[calls_cases].has_m = true, calls_wanted[calls_cases].m = (v))
#define WANT_FAULT(kind, pc) (calls_wanted[calls_cases].fault = (kind), calls_wanted[calls_cases].fault_pc = (pc))

/* The functions and the handlers after them; how many instructions. statement: instead of the handlers, one
 * handler that is `x = f(x)` so many times over, f the statement'th of calls_statement_fns (the code's length a time). */
static unsigned calls_build(int statement, unsigned times) {
    enum { NUMBER = 0, BOOL = 2, INT = FN_I64, SHL = PURE_BITS_LEFT, XOR_ = PURE_BITS_XOR, AND_ = PURE_BITS_AND, WHOLE = PURE_LOOP_INTEGER };
    unsigned at, other, opened, within, chain[5], ats[8];
    int64_t acc;
    double s;
    calls_count = calls_cases = calls_fn_count = calls_site_count = 0;
    memset(calls_wanted, 0, sizeof(calls_wanted));
    if (statement == CALLS_FAR) { /* a module of 4,100 states: near() and far() read the 4,096th and the one after, setn(v) and setf(v) write them */
        unsigned near = calls_fn(0, 1, NUMBER, 0, 0, 0);
        P(L, 4095, 0), NUM(1), P(ADD, 0, 0), P(RET, near, 0);
        calls_fn_end();
        unsigned far = calls_fn(0, 1, NUMBER, 0, 0, 0);
        P(L, 4096, 0), NUM(1), P(ADD, 0, 0), P(RET, far, 0);
        calls_fn_end();
        unsigned setn = calls_fn(1, 0, NUMBER, 0, 0, 0);
        P(ST, 4095, 0), P(RET, setn, 0);
        calls_fn_end();
        unsigned setf = calls_fn(1, 0, NUMBER, 0, 0, 0);
        P(ST, 4096, 0), P(RET, setf, 0);
        calls_fn_end();
        BEGIN();
        NUM(2), INL(setn), NUM(3), OWN(setf), INL(near), OWN(far), P(ADD, 0, 0), P(ST, 0, 0);
        END();
        return calls_count;
    }
    if (statement == CALLS_LATE) { /* lng(a): if a < 0 { return a }; t = a + 65,537 + 65,537 ..., CALLS_LATE_FIRST times; if t == 9 { return 2 }; t = t + 65,537 ...,
                                    * to CALLS_LATE_SUMS times; if t == 7 { return 1 }; if t > 2^40 { return lng(t - 2^41) }; t. A sum is 5 words of code: fewer than
                                    * ASIDE_FAR words lie between the first body's branch and the second's (words 87 and 3,545 of the module's code as it is made
                                    * today), more between the first's and the call at lng's end (its return comes back to word 6,944: the sums' 818 exits are
                                    * written on the way, 3 words each), and fewer between the second's and that call */
        unsigned lng = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), LL(0), PI(0), P(ICMP, PURE_LESS, 0), IF(), LL(0), P(RET, lng, 0), FI(), LL(0);
        for (int k = 0; k < CALLS_LATE_FIRST; ++k) PI(65537), P(IADD, 0, 0);
        LS(1), LL(1), PI(9), P(ICMP, PURE_EQUAL, 0), IF(), PI(2), P(RET, lng, 0), FI(), LL(1);
        for (int k = CALLS_LATE_FIRST; k < CALLS_LATE_SUMS; ++k) PI(65537), P(IADD, 0, 0);
        LS(1), LL(1), PI(7), P(ICMP, PURE_EQUAL, 0), IF(), PI(1), P(RET, lng, 0), FI();
        LL(1), PI(INT64_C(1) << 40), P(ICMP, PURE_GREATER, 0), IF(), LL(1), PI(INT64_C(1) << 41), P(ISUB, 0, 0), calls_late = calls_count, P(CALL, lng, 0), P(RET, lng, 0), FI();
        LL(1), P(RET, lng, 0);
        calls_fn_end();
        /* kept(k): acc = 0; for i in 0 .. 100 { acc = acc + i; if acc > k { t = acc * 2; return t + i } }; -1 (the loop
         * keeps acc, i and t in registers: in the body set aside too, where t's product is made in t's register) */
        unsigned kept = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), PI(0), LS(2), PI(0), PI(100), LOOP(1, WHOLE), LL(2), LL(1), P(IADD, 0, 0), LS(2), LL(2), LL(0), P(ICMP, PURE_GREATER, 0), IF();
        LL(2), PI(2), P(IMUL, 0, 0), LS(3), LL(3), LL(1), P(IADD, 0, 0), P(RET, kept, 0), FI(), CLOSE();
        PI(-1), P(RET, kept, 0);
        calls_fn_end();
        BEGIN();
        PI(5), P(CALL, lng, 0), PI(-3), P(CALL, lng, 0), P(IADD, 0, 0), PI(50), P(CALL, kept, 0), P(IADD, 0, 0), P(ST, CALLS_I, 0);
        END();
        return calls_count;
    }
    if (statement == CALLS_ASIDE || statement == CALLS_EARLY || statement == CALLS_RANK) { /* The bodies set aside, in a module of their own: a module has 64 functions */
        unsigned fib = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), LL(0), PI(2), P(ICMP, PURE_LESS, 0), IF(), LL(0), P(RET, fib, 0), FI();
        LL(0), PI(1), P(ISUB, 0, 0), OWN(fib), LL(0), PI(2), P(ISUB, 0, 0), OWN(fib), P(IADD, 0, 0), P(RET, fib, 0);
        calls_fn_end();
        /* The functions with a body its way leaves the function by: such a body's code is set aside, after its function's
         * other code. Each twice: as it is (its calls written in), and reading a list's count first, which no body written
         * in may do, so that its calls go to its own code. */
        unsigned early[2], rank[2], gate[2], nums[2], mark[2], safe[2], deepret[2], mixr[2], nested[2], into[2], numr[2];
        for (int own = 0; own < 2; ++own) {
#define NEVER() (own ? (void)(P(LC, CALLS_ROWS, 0), NS(5)) : (void)0)
            /* early(a): if a < 3 { return a + 1 }; a * 2 */
            early[own] = calls_fn(1, 1, INT, INT, 0, 0);
            NEVER(), LS(0), LL(0), PI(3), P(ICMP, PURE_LESS, 0), IF(), LL(0), PI(1), P(IADD, 0, 0), P(RET, early[own], 0), FI(), LL(0), PI(2), P(IMUL, 0, 0), P(RET, early[own], 0);
            calls_fn_end();
            /* rank(a): if a < 1 { return 11 }; if a < 2 { return 22 }; ... if a < 10 { return 110 }; a (ten bodies wait at once) */
            rank[own] = calls_fn(1, 1, INT, INT, 0, 0);
            NEVER(), LS(0);
            for (int k = 1; k <= 10; ++k) LL(0), PI(k), P(ICMP, PURE_LESS, 0), IF(), PI(k * 11), P(RET, rank[own], 0), FI();
            LL(0), P(RET, rank[own], 0);
            calls_fn_end();
            /* gate(a, p): if p { return a + 1 }; if not (a == 7) { return a * 2 }; -7 (a JZ of a bool as it is, and one through a NOT) */
            gate[own] = calls_fn(2, 1, INT, BOOL, INT, 0);
            NEVER(), BS(1), LS(0), BL(1), IF(), LL(0), PI(1), P(IADD, 0, 0), P(RET, gate[own], 0), FI();
            LL(0), PI(7), P(ICMP, PURE_EQUAL, 0), P(PURE_OP_NOT, 0, 0), IF(), LL(0), PI(2), P(IMUL, 0, 0), P(RET, gate[own], 0), FI(), PI(-7), P(RET, gate[own], 0);
            calls_fn_end();
            /* nums(x, y): if x > 0 and y > 0 { return x * y }; if not (x < y) { return x - y }; -1 (numbers; an AND's JZ) */
            nums[own] = calls_fn(2, 1, NUMBER, NUMBER, NUMBER, 0);
            NEVER(), NS(1), NS(0), NL(0), NUM(0), P(PURE_OP_GT, 0, 0), NL(1), NUM(0), P(PURE_OP_GT, 0, 0), P(PURE_OP_AND, 0, 0), IF(), NL(0), NL(1), P(MUL, 0, 0), P(RET, nums[own], 0), FI();
            NL(0), NL(1), P(PURE_OP_LT, 0, 0), P(PURE_OP_NOT, 0, 0), IF(), NL(0), NL(1), P(PURE_OP_SUB, 0, 0), P(RET, nums[own], 0), FI(), NUM(-1), P(RET, nums[own], 0);
            calls_fn_end();
            /* mark(a): if a < 0 { m = 1; return }; if a > 8 { m = m + 2; return }; n = a (no result: its returns come to its
             * end with nothing, the first body's over the second) */
            mark[own] = calls_fn(1, 0, INT, 0, 0, 0);
            NEVER(), LS(0), LL(0), PI(0), P(ICMP, PURE_LESS, 0), IF(), NUM(1), P(ST, CALLS_M, 0), P(RET, mark[own], 0), FI();
            LL(0), PI(8), P(ICMP, PURE_GREATER, 0), IF(), P(L, CALLS_M, 0), NUM(2), P(ADD, 0, 0), P(ST, CALLS_M, 0), P(RET, mark[own], 0), FI();
            LL(0), P(NFROM, 0, 0), P(ST, CALLS_N, 0), P(RET, mark[own], 0);
            calls_fn_end();
            /* safe(a, b): if a < 0 { return a / b }; if a > 10 { return a + the greatest i64 }; a + b (a fault within a body set aside) */
            safe[own] = calls_fn(2, 1, INT, INT, INT, 0);
            NEVER(), LS(1), LS(0), LL(0), PI(0), P(ICMP, PURE_LESS, 0), IF(), LL(0), LL(1), calls_aside_divide[own] = calls_count, P(IDIV, 0, 0), P(RET, safe[own], 0), FI();
            LL(0), PI(10), P(ICMP, PURE_GREATER, 0), IF(), LL(0), PI(INT64_MAX), calls_aside_overflow[own] = calls_count, P(IADD, 0, 0), P(RET, safe[own], 0), FI();
            LL(0), LL(1), P(IADD, 0, 0), P(RET, safe[own], 0);
            calls_fn_end();
            /* deepret(a): a * 3 on the stack; if a < 5 { return a + 1 }; that + 7 (a value under the JZ, left under the body's result) */
            deepret[own] = calls_fn(1, 1, INT, INT, 0, 0);
            NEVER(), LS(0), LL(0), PI(3), P(IMUL, 0, 0), LL(0), PI(5), P(ICMP, PURE_LESS, 0), IF(), LL(0), PI(1), P(IADD, 0, 0), P(RET, deepret[own], 0), FI(), PI(7), P(IADD, 0, 0), P(RET, deepret[own], 0);
            calls_fn_end();
            /* mixr(a, b): if a < 0 { return -1 }; v = a > b ? a : b on the stack; if b == 9 { return v * 2 }; v + 1 (a place two
             * ways meet with a value while a body waits, and a body whose branch finds that value in the place's register) */
            mixr[own] = calls_fn(2, 1, INT, INT, INT, 0);
            NEVER(), LS(1), LS(0), LL(0), PI(0), P(ICMP, PURE_LESS, 0), IF(), PI(-1), P(RET, mixr[own], 0), FI();
            LL(0), LL(1), P(ICMP, PURE_GREATER, 0), IF(), LL(0), other = calls_count, P(JMP, 0, 0), FI(), LL(1);
            calls_code[other].arg = calls_count, LL(1), PI(9), P(ICMP, PURE_EQUAL, 0), IF(), PI(2), P(IMUL, 0, 0), P(RET, mixr[own], 0), FI(), PI(1), P(IADD, 0, 0), P(RET, mixr[own], 0);
            calls_fn_end();
            /* nested(a): if a < 10 { if a < 5 { return 1 } }; a (the outer body ends in the inner's return and has a branch
             * that goes past it: it stays where it is, and the inner one is set aside) */
            nested[own] = calls_fn(1, 1, INT, INT, 0, 0);
            NEVER(), LS(0), LL(0), PI(10), P(ICMP, PURE_LESS, 0), other = calls_count, P(JZ, 0, 0), LL(0), PI(5), P(ICMP, PURE_LESS, 0), IF(), PI(1), P(RET, nested[own], 0), FI();
            calls_code[other].arg = calls_count, LL(0), P(RET, nested[own], 0);
            calls_fn_end();
            /* into(a): if not (a < 0) goto M; if a < -5 { t = 1; M: return t + 2 }; 30 (a way from before comes into the
             * body: it stays where it is) */
            into[own] = calls_fn(1, 1, INT, INT, 0, 0);
            NEVER(), LS(0), LL(0), PI(0), P(ICMP, PURE_LESS, 0), other = calls_count, P(JZ, 0, 0), LL(0), PI(-5), P(ICMP, PURE_LESS, 0), IF(), PI(1), LS(1);
            calls_code[other].arg = calls_count, LL(1), PI(2), P(IADD, 0, 0), P(RET, into[own], 0), FI(), PI(30), P(RET, into[own], 0);
            calls_fn_end();
            /* numr(x, y): x * 3 on the stack; if y > 4 { return that + y * 2 }; that - y (a number under the JZ that the body
             * takes: its register is no one else's while the body's code is made) */
            numr[own] = calls_fn(2, 1, NUMBER, NUMBER, NUMBER, 0);
            NEVER(), NS(1), NS(0), NL(0), NUM(3), P(MUL, 0, 0), NL(1), NUM(4), P(PURE_OP_GT, 0, 0), IF(), NL(1), NUM(2), P(MUL, 0, 0), P(ADD, 0, 0), P(RET, numr[own], 0), FI();
            NL(1), P(PURE_OP_SUB, 0, 0), P(RET, numr[own], 0);
            calls_fn_end();
#undef NEVER
        }
        /* find(k): acc = 0; for i in 0 .. 100 { acc = acc + i; if acc > k { return acc / 1 + acc / 2 + ... + acc / 12 + k + i + acc } }; -1 (in its own code: the
         * body is set aside from within a loop that keeps its locals in registers, and reads them there).
         * tail(a): if a > 1000 { t = a; u = a; return tail(t - u) }; t * 1000 + u + a (its code is made next after find's:
         * t and u are 0, read where nothing wrote them, and their numbers are those find's loop kept) */
        unsigned find = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), PI(0), LS(2), PI(0), PI(100), LOOP(1, WHOLE), LL(2), LL(1), P(IADD, 0, 0), LS(2), LL(2), LL(0), P(ICMP, PURE_GREATER, 0), IF();
        for (int j = 1; j <= 12; ++j) LL(2), PI(j), P(IDIV, 0, 0); /* (twelve quotients on the stack at once: one more than the registers left to values beside the loop's three) */
        for (int j = 1; j < 12; ++j) P(IADD, 0, 0);
        LL(0), P(IADD, 0, 0), LL(1), P(IADD, 0, 0), LL(2), P(IADD, 0, 0), P(RET, find, 0), FI(), CLOSE();
        PI(-1), P(RET, find, 0);
        calls_fn_end();
        /* findn(x): s = 0; for i in 0 .. 100 { s = s + 1.5; if s > x { return (s + 1) + ... + (s + 6) + x + i + s } }; -1 (the
         * same of numbers, six sums at once: what the body makes on the way is in no register the loop keeps a local in) */
        unsigned findn = calls_fn(1, 1, NUMBER, NUMBER, 0, 0);
        NS(0), NUM(0), NS(2), NUM(0), NUM(100), LOOP(1, 0), NL(2), NUM(1.5), P(ADD, 0, 0), NS(2), NL(2), NL(0), P(PURE_OP_GT, 0, 0), IF();
        for (int j = 1; j <= 6; ++j) NL(2), NUM(j), P(ADD, 0, 0);
        for (int j = 1; j < 6; ++j) P(ADD, 0, 0);
        NL(0), P(ADD, 0, 0), NL(1), P(ADD, 0, 0), NL(2), P(ADD, 0, 0), P(RET, findn, 0), FI(), CLOSE();
        NUM(-1), P(RET, findn, 0);
        calls_fn_end();
        unsigned tail = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), LL(0), PI(1000), P(ICMP, PURE_GREATER, 0), IF(), LL(0), LS(1), LL(0), LS(2), LL(1), LL(2), P(ISUB, 0, 0), OWN(tail), P(RET, tail, 0), FI();
        LL(1), PI(1000), P(IMUL, 0, 0), LL(2), P(IADD, 0, 0), LL(0), P(IADD, 0, 0), P(RET, tail, 0);
        calls_fn_end();
        /* scan(k): for i in 0 .. 10 { if i == k { s = 0; for j in 0 .. i { s = s + j }; return s + 100 } }; -1 (a body with a
         * loop within stays where it is: its loop is the frame's second, and is counted there) */
        unsigned scan = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), PI(0), PI(10), LOOP(1, WHOLE), LL(1), LL(0), P(ICMP, PURE_EQUAL, 0), IF(), PI(0), LS(2), PI(0), LL(1);
        within = calls_count, P(PURE_OP_LOOP, 3 | WHOLE, 0), LL(2), LL(3), P(IADD, 0, 0), LS(2), calls_code[within].arg |= (calls_count - within - 1) << 16;
        LL(2), PI(100), P(IADD, 0, 0), P(RET, scan, 0), FI(), CLOSE();
        PI(-1), P(RET, scan, 0);
        calls_fn_end();
        /* callret(a): 3 on the stack; if a < 0 { return fib(that) }; that + fib(a) (a body with a call within, here its
         * first instruction, stays where it is: the place its call comes back to is before the one after it) */
        unsigned callret = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0), PI(3), LL(0), PI(0), P(ICMP, PURE_LESS, 0), IF(), calls_ret_first = calls_count, OWN(fib), P(RET, callret, 0), FI();
        LL(0), calls_ret_second = calls_count, OWN(fib), P(IADD, 0, 0), P(RET, callret, 0);
        calls_fn_end();
        /* walk(k): for i in 0 .. 3 { if i == k { s = 0; for row in rows { s = s + row.v }; return s + i } }; -1 (a body with
         * a walk within, set aside from inside a loop: the walk's rounds are steps) */
        unsigned walk = calls_fn(1, 1, INT, NUMBER, 0, 0);
        LS(0), PI(0), PI(3), LOOP(1, WHOLE), LL(1), LL(0), P(ICMP, PURE_EQUAL, 0), IF(), NUM(0), NS(2);
        within = calls_count, P(PURE_OP_EACH, WALKING(CALLS_ROWS, 0), 0), NL(2), P(ROW, CALLS_ROWS, 0), P(IG, ITEM(CALLS_ROWS, 0), 0), P(ADD, 0, 0), NS(2);
        calls_code[within].arg |= (calls_count - within - 1) << 16;
        NL(2), LL(1), P(NFROM, 0, 0), P(ADD, 0, 0), P(RET, walk, 0), FI(), CLOSE();
        NUM(-1), P(RET, walk, 0);
        calls_fn_end();
        if (statement != CALLS_ASIDE) { /* `x = early(x)` or `x = rank(x)` so many times over */
            BEGIN();
            PI(5), LS(1);
            calls_first_statement = calls_count;
            for (unsigned t = 0; t < times; ++t) LL(1), P(CALL, (statement == CALLS_EARLY ? early : rank)[0], 0), LS(1);
            LL(1), P(ST, CALLS_I, 0);
            END();
            return calls_count;
        }
        /* 0 and 1 the bodies set aside, in bodies written in and in the functions' own code: each function's every way, in
         * a loop (which keeps its locals where the calls are written in), a value waiting under each call; and the numbers' */
        for (int own = 0; own < 2; ++own) {
#define F(f) calls_call((f)[own], own)
            BEGIN();
            PI(0), LS(1), PI(-6), PI(11), LOOP(0, WHOLE), LL(1), PI(3), BIT(SHL), LL(0), F(early), LL(0), F(rank), P(IADD, 0, 0), LL(0), F(deepret), P(IADD, 0, 0);
            LL(0), FLAG(1), F(gate), P(IADD, 0, 0), LL(0), FLAG(0), F(gate), P(IADD, 0, 0), LL(0), PI(9), F(mixr), P(IADD, 0, 0), LL(0), PI(4), F(mixr), P(IADD, 0, 0);
            LL(0), PI(4), F(safe), P(IADD, 0, 0), LL(0), F(nested), P(IADD, 0, 0), LL(0), F(into), P(IADD, 0, 0), BIT(XOR_), LS(1), LL(0), F(mark), CLOSE();
            LL(1), P(ST, CALLS_I, 0);
            P(L, CALLS_N, 0), P(L, CALLS_M, 0), P(ADD, 0, 0), NUM(2), NUM(3), F(nums), P(ADD, 0, 0), NUM(5), NUM(-1), F(nums), P(ADD, 0, 0), NUM(-2), NUM(3), F(nums), P(ADD, 0, 0);
            NUM(3), NUM(3), F(nums), NUM(100), P(MUL, 0, 0), P(ADD, 0, 0), NUM(1.5), NUM(6), F(numr), P(ADD, 0, 0), NUM(2.5), NUM(1), F(numr), P(ADD, 0, 0), P(ST, CALLS_N, 0);
            acc = 0;
            for (int64_t a = -6; a < 11; ++a)
                acc = (int64_t)((uint64_t)acc << 3) ^ (c_early(a) + c_rank(a) + c_deepret(a) + c_gate(a, true) + c_gate(a, false) + c_mixr(a, 9) + c_mixr(a, 4) + c_safe(a, 4) + c_nested(a) + c_into(a));
            WANT_I(acc), WANT_N(8 + 5 + c_nums(2, 3) + c_nums(5, -1) + c_nums(-2, 3) + c_nums(3, 3) * 100 + c_numr(1.5, 6) + c_numr(2.5, 1)), WANT_M(5); /* (mark: n the last a of 0 to 8, m 1 and 2 twice) */
            END();
#undef F
        }
        /* 2 a body set aside from within a loop that keeps its locals, and the code made after it; a body with a loop within
         * and one with a call within, which stay where they are */
        BEGIN();
        PI(50), OWN(find), PI(7), OWN(tail), P(IADD, 0, 0), PI(100000), OWN(find), P(IADD, 0, 0), PI(2000), OWN(tail), P(IADD, 0, 0), PI(4), OWN(scan), P(IADD, 0, 0);
        PI(20), OWN(scan), P(IADD, 0, 0), PI(-5), OWN(callret), P(IADD, 0, 0), PI(6), OWN(callret), P(IADD, 0, 0), P(ST, CALLS_I, 0), NUM(40), OWN(findn), NUM(1000), OWN(findn), P(ADD, 0, 0), P(ST, CALLS_N, 0);
        WANT_I(c_find(50) + 7 + c_find(100000) + 0 + c_scan(4) + c_scan(20) + c_fib(3) + 3 + c_fib(6)), WANT_N(c_findn(40) + c_findn(1000));
        END();
        /* 3 to 6 a fault within a body set aside, at the body's instruction: a division by 0 and an overflow, in a body
         * written in and in the function's own code */
        for (int own = 0; own < 2; ++own) {
            BEGIN();
            PI(-6), LS(1), LL(1), PI(0), calls_call(safe[own], own), P(ST, CALLS_I, 0);
            WANT_FAULT(PURE_FAULT_DIVIDE, calls_aside_divide[own]);
            END();
            BEGIN();
            PI(11), PI(1), calls_call(safe[own], own), P(ST, CALLS_I, 0);
            WANT_FAULT(PURE_FAULT_OVERFLOW, calls_aside_overflow[own]);
            END();
        }
        /* 7 and 8 each once, under no loop: what a work budget of a few hundred lets through */
        for (int own = 0; own < 2; ++own) {
#define F(f) calls_call((f)[own], own)
            BEGIN();
            PI(1), F(early), PI(5), F(early), P(IADD, 0, 0), PI(3), F(rank), P(IADD, 0, 0), PI(20), F(rank), P(IADD, 0, 0), PI(2), FLAG(1), F(gate), P(IADD, 0, 0);
            PI(7), FLAG(0), F(gate), P(IADD, 0, 0), PI(2), F(deepret), P(IADD, 0, 0), PI(8), F(deepret), P(IADD, 0, 0), PI(-4), PI(2), F(safe), P(IADD, 0, 0), PI(-2), F(mark);
            P(ST, CALLS_I, 0), NUM(4), NUM(0.5), F(nums), P(ST, CALLS_N, 0);
            WANT_I(c_early(1) + c_early(5) + c_rank(3) + c_rank(20) + c_gate(2, true) + c_gate(7, false) + c_deepret(2) + c_deepret(8) + c_safe(-4, 2)), WANT_N(2), WANT_M(1);
            END();
#undef F
        }
        /* 9 a body with a walk within: two rows more each time, and their sum */
        BEGIN();
        NUM(7), P(LA, CALLS_ROWS, 0), NUM(5), P(LA, CALLS_ROWS, 0), PI(2), OWN(walk), PI(9), OWN(walk), P(ADD, 0, 0), P(ST, CALLS_N, 0);
        WANT_N(7 + 5 + 2 - 1);
        END();
        CHECK(calls_cases == CALLS_ASIDE_CASES && calls_count <= LEN(calls_code) && calls_fn_count <= CALLS_FNS && calls_site_count <= CALLS_SITES);
        return calls_count;
    }
    /* add3(a, b, c) = a + b + c: each local is the register its argument is in */
    unsigned add3 = calls_fn(3, 1, INT, INT, INT, INT);
    LS(2), LS(1), LS(0), LL(0), LL(1), P(IADD, 0, 0), LL(2), P(IADD, 0, 0), P(RET, add3, 0);
    calls_fn_end();
    /* mix(x, k): t = x * 2; if k < 3 { t = t + 1 }; t + k as a number. A number and an i64; a local written on one way */
    unsigned mix = calls_fn(2, 1, NUMBER, INT, NUMBER, 0);
    LS(1), NS(0), NL(0), NUM(2), P(MUL, 0, 0), NS(2), LL(1), PI(3), P(ICMP, PURE_LESS, 0), IF(), NL(2), NUM(1), P(ADD, 0, 0), NS(2), FI();
    NL(2), LL(1), P(NFROM, 0, 0), P(ADD, 0, 0), P(RET, mix, 0);
    calls_fn_end();
    /* sel(a, b): if a < b { return b ^ a }; if a == b { return 7 }; return a. Three returns: an operation not yet
     * made, a constant, a local as it was read */
    unsigned sel = calls_fn(2, 1, INT, INT, INT, 0);
    LS(1), LS(0), LL(0), LL(1), P(ICMP, PURE_LESS, 0), IF(), LL(1), LL(0), BIT(XOR_), P(RET, sel, 0), FI();
    LL(0), LL(1), P(ICMP, PURE_EQUAL, 0), IF(), PI(7), P(RET, sel, 0), FI(), LL(0), P(RET, sel, 0);
    calls_fn_end();
    /* bits(a) = (a << 3) ^ a: one return, of an operation not yet made */
    unsigned bits = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), PI(3), BIT(SHL), LL(0), BIT(XOR_), P(RET, bits, 0);
    calls_fn_end();
    /* nest2(a, b) = sel(add3(a, b, 1), bits(b)) */
    unsigned nest2 = calls_fn(2, 1, INT, INT, INT, 0);
    LS(1), LS(0), LL(0), LL(1), PI(1), INL(add3), LL(1), INL(bits), INL(sel), P(RET, nest2, 0);
    calls_fn_end();
    /* nest3(a): u = nest2(a, 5); nest2(u, a) + u */
    unsigned nest3 = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), PI(5), INL(nest2), LS(1), LL(1), LL(0), INL(nest2), LL(1), P(IADD, 0, 0), P(RET, nest3, 0);
    calls_fn_end();
    /* quot(a, b) = a / b; over(a) = a + the greatest i64; nestq(a) = quot(100, a - 3) + over(a - 5) */
    unsigned quot = calls_fn(2, 1, INT, INT, INT, 0);
    calls_divide = calls_count, P(IDIV, 0, 0), P(RET, quot, 0);
    calls_fn_end();
    unsigned over = calls_fn(1, 1, INT, INT, 0, 0);
    PI(INT64_MAX), calls_overflow = calls_count, P(IADD, 0, 0), P(RET, over, 0);
    calls_fn_end();
    unsigned nestq = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), PI(100), LL(0), PI(3), P(ISUB, 0, 0), INL(quot), LL(0), PI(5), P(ISUB, 0, 0), INL(over), calls_sum = calls_count, P(IADD, 0, 0), P(RET, nestq, 0);
    calls_fn_end();
    /* c5(a) = a * 2, and ck(a) = c(k + 1)(a + 1) + 1: c1 is five bodies deep, one more than are written in */
    chain[4] = calls_fn(1, 1, INT, INT, 0, 0);
    PI(2), P(IMUL, 0, 0), P(RET, chain[4], 0);
    calls_fn_end();
    for (int k = 3; k >= 0; --k) {
        chain[k] = calls_fn(1, 1, INT, INT, 0, 0);
        PI(1), P(IADD, 0, 0), INL(chain[k + 1]), PI(1), P(IADD, 0, 0), P(RET, chain[k], 0);
        calls_fn_end();
    }
    /* fib(n) (it calls itself: never written in) */
    unsigned fib = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), PI(2), P(ICMP, PURE_LESS, 0), IF(), LL(0), P(RET, fib, 0), FI();
    LL(0), PI(1), P(ISUB, 0, 0), calls_fib_first = calls_count, OWN(fib), LL(0), PI(2), P(ISUB, 0, 0), OWN(fib), P(IADD, 0, 0), P(RET, fib, 0);
    calls_fn_end();
    /* bump(): n = n + 1; put(v): m = v (a state's 8 bytes; no result) */
    unsigned bump = calls_fn(0, 0, 0, 0, 0, 0);
    P(L, CALLS_N, 0), NUM(1), P(ADD, 0, 0), P(ST, CALLS_N, 0), P(RET, bump, 0);
    calls_fn_end();
    unsigned put = calls_fn(1, 0, NUMBER, 0, 0, 0);
    P(ST, CALLS_M, 0), P(RET, put, 0);
    calls_fn_end();
    /* twice(a): a = a + a; a (its argument's local written again: a register of its own) */
    unsigned twice = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), LL(0), P(IADD, 0, 0), LS(0), LL(0), P(RET, twice, 0);
    calls_fn_end();
    /* both(a, b): if a < b { return b - a }; a - b (numbers; two returns with a value each) */
    unsigned both = calls_fn(2, 1, NUMBER, NUMBER, NUMBER, 0);
    NS(1), NS(0), NL(0), NL(1), P(PURE_OP_LT, 0, 0), IF(), NL(1), NL(0), P(PURE_OP_SUB, 0, 0), P(RET, both, 0), FI();
    NL(0), NL(1), P(PURE_OP_SUB, 0, 0), P(RET, both, 0);
    calls_fn_end();
    /* flag(a, p) = a > 3 and p (a bool's local; a bool returned) */
    unsigned flag = calls_fn(2, 1, INT, BOOL, BOOL, 0);
    BS(1), LS(0), LL(0), PI(3), P(ICMP, PURE_GREATER, 0), BL(1), P(PURE_OP_AND, 0, 0), P(RET, flag, 0);
    calls_fn_end();
    /* zero(a): if a > 0 { t = a }; t + 1 (t is 0 on the other way, at every call) */
    unsigned zero = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), PI(0), P(ICMP, PURE_GREATER, 0), IF(), LL(0), LS(1), FI(), LL(1), PI(1), P(IADD, 0, 0), P(RET, zero, 0);
    calls_fn_end();
    /* pick(a, b) = (a > b ? a : b) + 1 (a place within the body two ways come to with a value) */
    unsigned pick = calls_fn(2, 1, INT, INT, INT, 0);
    LS(1), LS(0), LL(0), LL(1), P(ICMP, PURE_GREATER, 0), IF(), LL(0), other = calls_count, P(JMP, 0, 0), FI(), LL(1);
    calls_code[other].arg = calls_count, PI(1), P(IADD, 0, 0), P(RET, pick, 0);
    calls_fn_end();
    /* ident(a) = a through its local; same(x) = x, its argument never off the stack */
    unsigned ident = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), P(RET, ident, 0);
    calls_fn_end();
    unsigned same = calls_fn(1, 1, NUMBER, NUMBER, 0, 0);
    P(RET, same, 0);
    calls_fn_end();
    /* tall(a) = a * 1 + a * 2 + ... + a * 8, the eight on the stack at once */
    unsigned tall = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0);
    for (int k = 1; k <= 8; ++k) LL(0), PI(k), P(IMUL, 0, 0);
    for (int k = 1; k < 8; ++k) P(IADD, 0, 0);
    P(RET, tall, 0);
    calls_fn_end();
    /* first(k): for i in 0 .. 100 { if !(i * i < k) { return i } }; -1 (a loop within: never written in) */
    unsigned first = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), PI(0), PI(100), LOOP(1, WHOLE), LL(1), LL(1), P(IMUL, 0, 0), LL(0), P(ICMP, PURE_LESS, 0), IF(), other = calls_count, P(JMP, 0, 0);
    FI(), LL(1), P(RET, first, 0), calls_code[other].arg = calls_count, CLOSE();
    PI(-1), P(RET, first, 0);
    calls_fn_end();
    /* hb(a) = a + 1; ha(a) = hb(a) ^ a; rec(k): a frame of many slots; ha(k); rec(k + 1), never returning */
    unsigned hb = calls_fn(1, 1, INT, INT, 0, 0);
    PI(1), P(IADD, 0, 0), P(RET, hb, 0);
    calls_fn_end();
    unsigned ha = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), calls_deep_b = calls_count, INL(hb), LL(0), BIT(XOR_), P(RET, ha, 0);
    calls_fn_end();
    unsigned rec = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0);
    for (int k = 0; k < 56; ++k) PI(k);
    for (int k = 1; k < 56; ++k) BIT(XOR_);
    LS(1), LL(0), calls_deep_a = calls_count, INL(ha), LS(1), LL(0), PI(1), P(IADD, 0, 0), calls_deep_r = calls_count, OWN(rec), P(RET, rec, 0);
    calls_fn_end();
    calls_rec = rec, calls_ha = ha, calls_hb = hb, calls_tall = tall;
    calls_nest3_total = calls_fns[nest3].length + 2 * (calls_fns[nest2].length + calls_fns[add3].length + calls_fns[bits].length + calls_fns[sel].length);
    /* cnt() = rows' count + 1 (it reads a list: never written in); ign(t, a) = a + 1, t a text (what it takes is not
     * scalars alone: never written in, though its every instruction could be) */
    unsigned cnt = calls_fn(0, 1, NUMBER, 0, 0, 0);
    P(LC, CALLS_ROWS, 0), NUM(1), P(ADD, 0, 0), P(RET, cnt, 0);
    calls_fn_end();
    unsigned ign = calls_fn(2, 1, 1, INT, INT, 0);
    PI(1), P(IADD, 0, 0), P(RET, ign, 0);
    calls_fn_end();
    /* wide57(a) and wide58(a) = a ^ 1 ^ 2 ^ ..., the constants on the stack at once: 57 of them, and the frame counts 4,040
     * of the event's room; 58, and it counts 4,104, which is more than the code that holds it at a call takes.
     * long4095(a) = -(-a ^ 1 ^ 1 ^ ...) and long4096(a) = -a ^ 1 ^ 1 ^ ...: 4,095 instructions, and 4,096, more than the code that counts
     * a call's work takes (the one in the module of the cases, the other in a module of its own: together they are more
     * instructions than these tests' modules have). */
    for (int w = 0; w < 2; ++w) {
        calls_wide[w] = calls_fn(1, 1, INT, INT, 0, 0);
        LS(0);
        for (int k = 1; k <= 57 + w; ++k) PI(k);
        LL(0);
        for (int k = 1; k <= 57 + w; ++k) BIT(XOR_);
        P(RET, calls_wide[w], 0);
        calls_fn_end();
    }
    for (int w = statement == CALLS_LONG ? 0 : 1; w < (statement < 0 ? 2 : statement == CALLS_LONG ? 1 : 0); ++w) {
        calls_long[w] = calls_fn(1, 1, INT, INT, 0, 0);
        P(PURE_OP_I64_NEG, 0, 0);
        for (int k = 0; k < 2046; ++k) PI(1), BIT(XOR_);
        if (w) PI(0), BIT(XOR_); /* (long4096(a) = -a) */
        else P(PURE_OP_I64_NEG, 0, 0);
        P(RET, calls_long[w], 0);
        calls_fn_end();
    }
    /* two(a) = (a + 1, a * 2); pair(a): if a < 3 { return (a, 1) }; (a * 2, a + 1): two results, by one return and by two */
    unsigned two = calls_fn(1, 2, INT, INT, INT, 0);
    LS(0), LL(0), PI(1), P(IADD, 0, 0), LL(0), PI(2), P(IMUL, 0, 0), P(RET, two, 0);
    calls_fn_end();
    unsigned pair = calls_fn(1, 2, INT, INT, INT, 0);
    LS(0), LL(0), PI(3), P(ICMP, PURE_LESS, 0), IF(), LL(0), PI(1), P(RET, pair, 0), FI(), LL(0), PI(2), P(IMUL, 0, 0), LL(0), PI(1), P(IADD, 0, 0), P(RET, pair, 0);
    calls_fn_end();
    /* under(a) = a + 1, a value it made left under its result where it returns; along(a) = a + pick(a, 3), its local
     * read and left on the stack while pick's body writes pick's local of the same number */
    unsigned under = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), PI(3), P(IMUL, 0, 0), LL(0), PI(1), P(IADD, 0, 0), P(RET, under, 0);
    calls_fn_end();
    unsigned along = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), LL(0), PI(3), INL(pick), P(IADD, 0, 0), P(RET, along, 0);
    calls_fn_end();
    /* dead(a) = fib(a) + 1: no call goes to it, and it has no code (the call within it has no place to come back to) */
    unsigned dead = calls_fn(1, 1, INT, INT, 0, 0);
    calls_dead = calls_count, P(CALL, fib, 0), PI(1), P(IADD, 0, 0), P(RET, dead, 0);
    calls_fn_end();
    /* odd() = 5, an index of rows put on the stack under it and taken away: what it puts there is not numbers, bools and
     * i64s alone, and it is never written in, though each of its instructions has code of its own */
    unsigned odd = calls_fn(0, 1, INT, 0, 0, 0);
    P(PURE_OP_LOCAL_LOAD, 0 | 1u << 8 | (uint32_t)CALLS_ROWS << 16, 0), PI(5), P(PURE_OP_SLIDE, 1, 0), P(RET, odd, 0);
    calls_fn_end();
    /* lift(a) = tall(a) + 1: its own stack two high, the body within it ten; dbl(a) = twice(a) and mixed(x, k) = mix(x, k):
     * no local of their own, and a register for the body's within. What a call asks room for is what the bodies within
     * take too. (In lift's and dbl's own code the frame is the function's own height: tall and twice do not fit it.) */
    unsigned lift = calls_fn(1, 1, INT, INT, 0, 0);
    OWN(tall), PI(1), P(IADD, 0, 0), P(RET, lift, 0);
    calls_fn_end();
    unsigned dbl = calls_fn(1, 1, INT, INT, 0, 0);
    OWN(twice), P(RET, dbl, 0);
    calls_fn_end();
    unsigned mixed = calls_fn(2, 1, NUMBER, INT, NUMBER, 0);
    INL(mix), P(RET, mixed, 0);
    calls_fn_end();
    /* zeron(x): if x > 0 { t = x }; t + 1, numbers (t is 0 on the other way, at every call: a number's register made 0) */
    unsigned zeron = calls_fn(1, 1, NUMBER, NUMBER, 0, 0);
    NS(0), NL(0), NUM(0), P(PURE_OP_GT, 0, 0), IF(), NL(0), NS(1), FI(), NL(1), NUM(1), P(ADD, 0, 0), P(RET, zeron, 0);
    calls_fn_end();
    /* duo(a): t = a + 1; u = a * 2; t * 100 + u (two locals that are no argument's: a register each) */
    unsigned duo = calls_fn(1, 1, INT, INT, 0, 0);
    LS(0), LL(0), PI(1), P(IADD, 0, 0), LS(1), LL(0), PI(2), P(IMUL, 0, 0), LS(2), LL(1), PI(100), P(IMUL, 0, 0), LL(2), P(IADD, 0, 0), P(RET, duo, 0);
    calls_fn_end();
    /* plus(a) = a + a, a copied on the stack where it lies (no local) */
    unsigned plus = calls_fn(1, 1, INT, INT, 0, 0);
    P(PURE_OP_PICK, 0, 0), P(IADD, 0, 0), P(RET, plus, 0);
    calls_fn_end();
    /* ahead(c): eight places ahead at once, each with a value more than the last (1 .. 8, leaving at the first k with
     * not (c > k)), and past the eighth zeron(c) where it stands, whose own place waits beside the eight; the sum of what
     * is there */
    unsigned ahead = calls_fn(1, 1, NUMBER, NUMBER, 0, 0);
    NS(0);
    for (unsigned k = 0; k < 8; ++k) NUM(k + 1), NL(0), NUM(k), P(PURE_OP_GT, 0, 0), ats[k] = calls_count, P(JZ, 0, 0);
    NL(0), INL(zeron), P(ADD, 0, 0);
    for (unsigned k = 8; k-- > 0;) {
        calls_code[ats[k]].arg = calls_count;
        if (k) P(ADD, 0, 0);
    }
    P(RET, ahead, 0);
    calls_fn_end();
    calls_nest3 = nest3;
    calls_statement_fns[0] = ident, calls_statement_fns[1] = bits, calls_statement_fns[2] = twice, calls_statement_fns[3] = zero;
    calls_statement_fns[4] = chain[1], calls_statement_fns[5] = chain[0], calls_statement_fns[6] = fib, calls_statement_fns[7] = first;
    calls_statement_fns[8] = along, calls_statement_fns[9] = under, calls_statement_fns[CALLS_NEST3] = nest3, calls_statement_fns[CALLS_LONG] = calls_long[0];
    if (statement >= 0) {
        BEGIN();
        PI(5), LS(1);
        calls_first_statement = calls_count;
        for (unsigned t = 0; t < times; ++t) LL(1), P(CALL, calls_statement_fns[statement], 0), LS(1);
        LL(1), P(ST, CALLS_I, 0);
        END();
        return calls_count;
    }
    /* 0 arguments that are constants, locals read from memory, a result, operations not yet made; and the small bodies */
    BEGIN();
    PI(11), LS(1), PI(22), LS(2), PI(1), PI(2), PI(3), INL(add3), LS(0);
    LL(0), PI(1000), P(IMUL, 0, 0), LL(1), LL(2), LL(1), INL(add3), P(IADD, 0, 0), LS(0);
    LL(0), PI(1000), P(IMUL, 0, 0), LL(1), PI(1), P(IADD, 0, 0), LL(2), PI(2), BIT(SHL), LL(1), LL(2), BIT(XOR_), INL(add3), P(IADD, 0, 0), LS(0);
    LL(0), LL(1), INL(ident), P(IADD, 0, 0), LL(2), INL(bits), P(IADD, 0, 0), LL(1), LL(2), INL(pick), P(IADD, 0, 0), LL(2), LL(1), INL(pick), P(IADD, 0, 0);
    P(ST, CALLS_I, 0);
    WANT_I((6 * 1000 + 44) * INT64_C(1000) + (12 + 88 + (11 ^ 22)) + 11 + c_bits(22) + c_pick(11, 22) + c_pick(22, 11));
    END();
    /* 1 numbers: n = mix(1.5, 2) + mix(2.5, 7); m = same(mix(n, 1)), n read from its state */
    BEGIN();
    NUM(1.5), PI(2), INL(mix), NUM(2.5), PI(7), INL(mix), P(ADD, 0, 0), P(ST, CALLS_N, 0);
    P(L, CALLS_N, 0), PI(1), INL(mix), INL(same), P(ST, CALLS_M, 0);
    WANT_N(c_mix(1.5, 2) + c_mix(2.5, 7)), WANT_M(c_mix(c_mix(1.5, 2) + c_mix(2.5, 7), 1));
    END();
    /* 2 each of sel's three returns. And seventeen places ahead at once: the handler's eight (as ahead's own), the eight
     * of ahead's body past them and the one of zeron's body past those (a module's own code has eight at most: the
     * verifier's). With c = 3 the way leaves at the fourth; with 9 it goes through all of them. */
    BEGIN();
    PI(1), LS(1), PI(5), LS(2), LL(1), LL(2), INL(sel), PI(10000), P(IMUL, 0, 0), PI(4), PI(4), INL(sel), PI(100), P(IMUL, 0, 0), P(IADD, 0, 0);
    LL(2), LL(1), INL(sel), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(c_sel(1, 5) * 10000 + c_sel(4, 4) * 100 + c_sel(5, 1));
    for (unsigned c = 3; c <= 9; c += 6) {
        NUM(c), NS(3);
        for (unsigned k = 0; k < 8; ++k) NUM(k + 1), NL(3), NUM(k), P(PURE_OP_GT, 0, 0), ats[k] = calls_count, P(JZ, 0, 0);
        NL(3), INL(ahead), P(ADD, 0, 0);
        for (unsigned k = 8; k-- > 0;) {
            calls_code[ats[k]].arg = calls_count;
            if (k) P(ADD, 0, 0);
        }
        if (c == 3) NS(4);
    }
    NL(4), NUM(1000), P(MUL, 0, 0), P(ADD, 0, 0), P(ST, CALLS_N, 0);
    WANT_N(c_ahead(3, 1) * 1000 + c_ahead(9, 1));
    END();
    /* 3 bodies within bodies, two and three deep */
    BEGIN();
    PI(4), LS(1), PI(9), LS(2), LL(1), INL(nest3), LL(2), PI(3), INL(nest2), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(c_nest3(4) + c_nest2(9, 3));
    END();
    /* 4 in a loop that keeps its locals in registers: acc = 0; for i in 0 .. 20 { acc = acc + nest2(i, acc & 7) } */
    BEGIN();
    PI(0), LS(1), PI(0), PI(20), LOOP(0, WHOLE), LL(1), LL(0), LL(1), PI(7), BIT(AND_), INL(nest2), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), P(ST, CALLS_I, 0);
    acc = 0;
    for (int64_t i = 0; i < 20; ++i) acc = acc + c_nest2(i, acc & 7);
    WANT_I(acc);
    END();
    /* 5 and numbers there: s = 0.25; for k in 0 .. 10 { s = both(s, k) + mix(k, 2) + zeron(2 - k) } (zeron's t is what the
     * round before left in its register unless it is made 0) */
    BEGIN();
    NUM(0.25), NS(1), NUM(0), NUM(10), LOOP(0, 0), NL(1), NL(0), INL(both), NL(0), PI(2), INL(mix), P(ADD, 0, 0);
    NUM(2), NL(0), P(PURE_OP_SUB, 0, 0), INL(zeron), P(ADD, 0, 0), NS(1), CLOSE();
    NL(1), P(ST, CALLS_N, 0);
    s = 0.25;
    for (int k = 0; k < 10; ++k) s = c_both(s, k) + c_mix(k, 2) + c_zeron(2 - k);
    WANT_N(s);
    END();
    /* 6 to 9 a fault within a body, at the function's instruction: a division by 0 one deep and two deep, an overflow two
     * deep, and one of the body's own sum after two bodies ran whole */
    BEGIN();
    PI(0), LS(1), PI(10), LL(1), INL(quot), P(ST, CALLS_I, 0);
    WANT_FAULT(PURE_FAULT_DIVIDE, calls_divide);
    END();
    BEGIN();
    PI(3), INL(nestq), P(ST, CALLS_I, 0);
    WANT_FAULT(PURE_FAULT_DIVIDE, calls_divide);
    END();
    BEGIN();
    PI(6), LS(1), LL(1), INL(nestq), P(ST, CALLS_I, 0);
    WANT_FAULT(PURE_FAULT_OVERFLOW, calls_overflow);
    END();
    BEGIN();
    PI(5), LS(1), LL(1), INL(nestq), P(ST, CALLS_I, 0);
    WANT_FAULT(PURE_FAULT_OVERFLOW, calls_sum);
    END();
    /* 10 and with no fault */
    BEGIN();
    PI(-200), LS(1), LL(1), INL(nestq), P(ST, CALLS_I, 0);
    WANT_I(c_quot(100, -203) + (INT64_MAX - 205));
    END();
    /* 11 five deep: the outermost goes to its function's own code, where the four within it are written in */
    BEGIN();
    PI(1), OWN(chain[0]), PI(100), P(IMUL, 0, 0), PI(1), INL(chain[1]), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(((1 + 4) * 2 + 4) * 100 + ((1 + 3) * 2 + 3));
    END();
    /* 12 calls that go to their functions' code beside ones written in, a value under them; and such a call's result (in
     * its slot, what it is unsaid by the code before) the argument of a body that copies it where it lies */
    BEGIN();
    PI(7), PI(10), OWN(fib), P(IADD, 0, 0), PI(5), OWN(fib), PI(1), PI(2), INL(add3), PI(1000), P(IMUL, 0, 0), P(IADD, 0, 0), PI(30), OWN(first), P(IADD, 0, 0);
    PI(6), OWN(fib), INL(plus), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(7 + c_fib(10) + c_add3(c_fib(5), 1, 2) * 1000 + 6 + 2 * c_fib(6));
    END();
    /* 13 states: n = 0; bump(); bump(); put(n + 0.5) */
    BEGIN();
    NUM(0), P(ST, CALLS_N, 0), INL(bump), INL(bump), P(L, CALLS_N, 0), NUM(0.5), P(ADD, 0, 0), INL(put);
    WANT_N(2), WANT_M(2.5);
    END();
    /* 14 a local that is 0 as each call begins, and one written twice: for i in 0 .. 4 { acc = acc * 10 + zero(2 - i) };
     * then twice sixteen times over (its local's register is free again after each), and duo's two locals */
    BEGIN();
    PI(0), LS(1), PI(0), PI(4), LOOP(0, WHOLE), LL(1), PI(10), P(IMUL, 0, 0), PI(2), LL(0), P(ISUB, 0, 0), INL(zero), P(IADD, 0, 0), LS(1), CLOSE();
    LL(1), PI(100), P(IMUL, 0, 0), PI(21), INL(twice), P(IADD, 0, 0), PI(1), LS(2);
    for (int k = 0; k < 16; ++k) LL(2), INL(twice), LS(2);
    LL(2), P(IADD, 0, 0), PI(7), INL(duo), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    acc = 0;
    for (int64_t i = 0; i < 4; ++i) acc = acc * 10 + c_zero(2 - i);
    WANT_I(acc * 100 + 42 + 65536 + c_duo(7));
    END();
    /* 15 a bool's: a call's result a branch's condition; and numbers by two returns */
    BEGIN();
    PI(1), LS(0);
    for (unsigned k = 0; k < 4; ++k) LL(0), PI(2), P(IMUL, 0, 0), LS(0), PI(k < 2 ? 5 : 2), FLAG(!(k & 1)), INL(flag), IF(), LL(0), PI(1), P(IADD, 0, 0), LS(0), FI();
    PI(9), LS(1), FLAG(1), BS(5), LL(0), PI(2), P(IMUL, 0, 0), LS(0), LL(1), BL(5), INL(flag), IF(), LL(0), PI(1), P(IADD, 0, 0), LS(0), FI();
    LL(0), P(ST, CALLS_I, 0), NUM(1.5), NUM(4), INL(both), NUM(10), P(MUL, 0, 0), NUM(4), NUM(1.5), INL(both), P(ADD, 0, 0), P(ST, CALLS_M, 0);
    WANT_I(0x31), WANT_M(c_both(1.5, 4) * 10 + c_both(4, 1.5));
    END();
    /* 16 a body whose stack is eight high, four values under it */
    BEGIN();
    PI(3), LS(1), PI(4), LS(2), LL(1), LL(2), LL(1), LL(2), LL(1), INL(tall), P(IADD, 0, 0), P(IADD, 0, 0), P(IADD, 0, 0), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(3 + 4 + 3 + 4 + 36 * 3);
    END();
    /* 17 a loop that keeps ten i64 locals: twice wants a register more than are left and goes to its own code (the
     * block's locals written before it and read after), and so does dbl, which has no local but twice's body within it;
     * add3's locals are its arguments' registers and it is written in */
    BEGIN();
    for (int k = 1; k <= 10; ++k) PI(k), LS(k);
    PI(0), PI(3), LOOP(0, WHOLE), LL(1), LL(2), OWN(twice), P(IADD, 0, 0), LL(2), OWN(dbl), P(IADD, 0, 0), LL(3), LL(4), LL(5), INL(add3), P(IADD, 0, 0);
    for (int k = 6; k <= 10; ++k) LL(k), P(IADD, 0, 0);
    LL(0), P(IADD, 0, 0), LS(1), CLOSE(), LL(1), P(ST, CALLS_I, 0);
    acc = 1;
    for (int64_t i = 0; i < 3; ++i) acc = acc + 2 * 2 + 2 * 2 + (3 + 4 + 5) + (6 + 7 + 8 + 9 + 10) + i;
    WANT_I(acc);
    END();
    /* 18 arguments that are an i64 made a number where it is passed, and a state's 8 bytes as they were read */
    BEGIN();
    NUM(2), P(ST, CALLS_N, 0), NUM(27.5), P(ST, CALLS_M, 0), P(L, CALLS_N, 0), P(IFROM, 0, 0), LS(1);
    LL(1), P(NFROM, 0, 0), PI(4), INL(mix), P(L, CALLS_M, 0), LL(1), INL(mix), P(ADD, 0, 0), P(ST, CALLS_M, 0);
    WANT_M(c_mix(2, 4) + c_mix(27.5, 2));
    END();
    /* 19 a call's result under another call's arguments, and a call whose every argument is a call's result; and bits of a
     * value made for it (a + 1, in a register that is the value's own): its result is made where it returns, before
     * that register is another value's (b's, read next) */
    BEGIN();
    PI(3), LS(1), LL(1), INL(bits), LL(1), INL(ident), LL(1), INL(zero), LL(1), INL(twice), INL(add3), INL(pick);
    PI(10), LS(2), LL(1), PI(1), P(IADD, 0, 0), INL(bits), LL(2), PI(1), P(IADD, 0, 0), INL(zero), P(IADD, 0, 0), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(c_pick(c_bits(3), c_add3(3, c_zero(3), 6)) + c_bits(4) + c_zero(11));
    END();
    /* 20 what is never written in for what it reads, takes or puts on the stack: n = cnt(); i = ign("t", 4) + odd() */
    BEGIN();
    OWN(cnt), P(ST, CALLS_N, 0), P(TK, 0, 0), PI(4), OWN(ign), OWN(odd), P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_N(1), WANT_I(5 + 5);
    END();
    /* 21 a body that leaves a value under its result, sixteen times (the registers of what it left are free again), and
     * a body within one whose local has its caller's local's number */
    BEGIN();
    PI(2), LS(1);
    for (int k = 0; k < 16; ++k) LL(1), INL(under), LS(1);
    LL(1), INL(along), LL(1), INL(under), INL(along), P(IADD, 0, 0);
    PI(5), INL(two), P(ISUB, 0, 0), P(IADD, 0, 0), PI(2), LS(2), LL(2), INL(pair), P(ISUB, 0, 0), P(IADD, 0, 0), LL(1), INL(pair), P(ISUB, 0, 0), P(IADD, 0, 0);
    P(ST, CALLS_I, 0);
    WANT_I(18 + c_pick(18, 3) + 19 + c_pick(19, 3) + (6 - 10) + (2 - 1) + (36 - 19));
    END();
    /* 22 the stack's room: tall's frame is ten high, and with 54 values under its argument the body is written in (the
     * 64 slots a block's stack has); with 55 the call goes to the function's code, which has a frame of its own; and so
     * does a call of lift there, whose own stack is two high and would fit: the body within it would not */
    BEGIN();
    PI(3), LS(1);
    for (int k = 1; k <= 54; ++k) PI(k);
    LL(1), INL(tall);
    for (int k = 1; k <= 54; ++k) P(IADD, 0, 0);
    for (int k = 1; k <= 55; ++k) PI(k);
    LL(1), OWN(tall);
    for (int k = 1; k <= 55; ++k) P(IADD, 0, 0);
    P(IADD, 0, 0);
    for (int k = 1; k <= 55; ++k) PI(k);
    LL(1), OWN(lift);
    for (int k = 1; k <= 55; ++k) P(IADD, 0, 0);
    P(IADD, 0, 0), P(ST, CALLS_I, 0);
    WANT_I(54 * 55 / 2 + c_tall(3) + 55 * 56 / 2 + c_tall(3) + 55 * 56 / 2 + c_tall(3) + 1);
    END();
    /* 23 what a call's own code takes: a frame that counts under 4,096, and under 4,096 instructions */
    BEGIN();
    PI(100), LS(1), LL(1), INL(calls_wide[0]), LL(1), OWN(calls_wide[1]), P(IADD, 0, 0), LL(1), OWN(calls_long[1]), P(IADD, 0, 0);
    P(ST, CALLS_I, 0);
    acc = 100;
    for (int k = 1; k <= 57; ++k) acc ^= k;
    WANT_I(acc + (acc ^ 58) - 100);
    END();
    /* 24 a loop that keeps four numbers' locals: mix wants a number's register more than are left and goes to its own
     * code, and so does mixed, which has no local but mix's body within it; same has no local and is written in */
    BEGIN();
    NUM(0.5), NS(1), NUM(1.5), NS(2), NUM(2.5), NS(3), NUM(0), NUM(3), LOOP(0, 0);
    NL(1), NL(2), P(ADD, 0, 0), NL(3), P(ADD, 0, 0), NL(0), PI(2), OWN(mix), P(ADD, 0, 0), NL(0), PI(2), OWN(mixed), P(ADD, 0, 0), NL(2), NL(3), P(ADD, 0, 0), INL(same), P(ADD, 0, 0), NL(0), P(ADD, 0, 0), NS(1), CLOSE();
    NL(1), P(ST, CALLS_N, 0);
    s = 0.5;
    for (int k = 0; k < 3; ++k) s = s + 1.5 + 2.5 + c_mix(k, 2) + c_mix(k, 2) + (1.5 + 2.5) + k;
    WANT_N(s);
    END();
    CHECK(calls_cases == CALLS_DEEP_CASE);
    /* 25 out of room, deep in rec */
    BEGIN();
    PI(0), OWN(rec), P(ST, CALLS_I, 0);
    END();
    CHECK(calls_cases <= CALLS_HANDLERS && calls_count <= LEN(calls_code) && calls_fn_count <= CALLS_FNS && calls_site_count <= CALLS_SITES);
    return calls_count;
}
#undef P
#undef PI
#undef LL
#undef LS
#undef NL
#undef NS
#undef BL
#undef BS
#undef NUM
#undef FLAG
#undef BIT
#undef IF
#undef FI
#undef LOOP
#undef CLOSE
#undef INL
#undef OWN
#undef BEGIN
#undef END
#undef WANT_I
#undef WANT_N
#undef WANT_M
#undef WANT_FAULT

/* Which calls have the body where they stand: a call that goes to its function's code has a place to come back to. */
static unsigned calls_misplaced(const PureModule *m) {
    unsigned wrong = 0;
    for (unsigned k = 0; k < calls_site_count; ++k)
        if ((m->jit->sites[calls_sites[k].pc + 1] != 0) != calls_sites[k].own) {
            unsigned in = 0;
            while (in < calls_cases && calls_sites[k].pc >= calls_handlers[in].start + calls_handlers[in].length) ++in;
            fprintf(stderr, "emitted calls: the call at %u (of function %u; case %u or a function before the cases) %s\n", (unsigned)calls_sites[k].pc,
                    (unsigned)calls_code[calls_sites[k].pc].arg, in, calls_sites[k].own ? "does not go to its function's code" : "is not written in where it is");
            ++wrong;
        }
    return wrong;
}

static bool calls_same(const PureApp *a, const PureApp *b) {
    return a->fault == b->fault && a->fault_pc == b->fault_pc && a->work == b->work && a->grown == b->grown && a->spent == b->spent &&
           a->values[CALLS_I].i64 == b->values[CALLS_I].i64 && !memcmp(&a->values[CALLS_N], &b->values[CALLS_N], sizeof(a->values[CALLS_N])) &&
           !memcmp(&a->values[CALLS_M], &b->values[CALLS_M], sizeof(a->values[CALLS_M]));
}

/* The first so many handlers, each on the emitted code and on the executor alone: the same result, fault and its place,
 * work, growth, what is spent and states, and what is wanted of it; then the same under every work budget from 1 to
 * 700 (a call's work is counted where the executor counts it: at the CALL, before any of the body). How many passed
 * under a budget. */
static unsigned calls_agree(PureApp *a, PureApp *b, uint32_t cases) {
    for (uint32_t k = 0; k < cases; ++k) {
        PureResult ra = press(a, k), rb = press(b, k);
        bool right = calls_wanted[k].fault ? rb != PURE_OK && b->fault == calls_wanted[k].fault && b->fault_pc == calls_wanted[k].fault_pc : rb == PURE_OK;
        right = right && (!calls_wanted[k].has_i || b->values[CALLS_I].i64 == calls_wanted[k].i) && (!calls_wanted[k].has_n || b->values[CALLS_N].num == calls_wanted[k].n) &&
                (!calls_wanted[k].has_m || b->values[CALLS_M].num == calls_wanted[k].m);
        if (ra != rb || !calls_same(a, b) || !right) {
            fprintf(stderr, "emitted calls: case %u (instruction %u): result %d and %d, fault %d at %u and %d at %u (wanted %d at %u), work %llu and %llu, "
                            "spent %lld and %lld, i %lld and %lld (wanted %lld), n %g and %g (wanted %g), m %g and %g (wanted %g)\n",
                    (unsigned)k, (unsigned)calls_handlers[k].start, ra, rb, a->fault, (unsigned)a->fault_pc, b->fault, (unsigned)b->fault_pc,
                    calls_wanted[k].fault, (unsigned)calls_wanted[k].fault_pc, (unsigned long long)a->work, (unsigned long long)b->work,
                    (long long)a->spent, (long long)b->spent, (long long)a->values[CALLS_I].i64, (long long)b->values[CALLS_I].i64, (long long)calls_wanted[k].i,
                    a->values[CALLS_N].num, b->values[CALLS_N].num, calls_wanted[k].n, a->values[CALLS_M].num, b->values[CALLS_M].num, calls_wanted[k].m);
            abort();
        }
    }
    unsigned passed = 0;
    for (uint64_t budget = 1; budget <= 700; ++budget) {
        pure_app_work(a, budget), pure_app_work(b, budget);
        for (uint32_t k = 0; k < cases; ++k) {
            PureResult ra = press(a, k), rb = press(b, k);
            if (ra != rb || !calls_same(a, b)) {
                fprintf(stderr, "emitted calls: case %u with %llu of work: result %d and %d, fault %d at %u and %d at %u, work %llu and %llu\n", (unsigned)k,
                        (unsigned long long)budget, ra, rb, a->fault, (unsigned)a->fault_pc, b->fault, (unsigned)b->fault_pc, (unsigned long long)a->work,
                        (unsigned long long)b->work);
                abort();
            }
            passed += ra == PURE_OK;
        }
    }
    pure_app_work(a, 0), pure_app_work(b, 0);
    return passed;
}

static void emitted_calls(void) {
    enum { N = CALLS_N, M = CALLS_M, IV = CALLS_I, DEEP = CALLS_DEEP_CASE };
    static const S nums[] = {{"n", 0}, {"m", 0}};
    static const T states[] = {{"i", PURE_STATE_I64, 0}, {"rows", 3, 0}};
    static const char *const texts[] = {"t"};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"row", fields, 1}};
    unsigned count = calls_build(-1, 0), cases = calls_cases, calls = calls_site_count;
    Spec spec = {nums, 2, calls_inputs, calls_cases, NULL, 0, calls_handlers, calls_cases, calls_code, count, NULL, 0, states, 2, texts, 1, NULL, 0, records, 1, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, calls_fns, calls_fn_count, &module_a) != PURE_OK) { fprintf(stderr, "emitted calls: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, calls_fns, calls_fn_count, &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    CHECK(module_b.function[calls_tall].height == 10 && PURE_MODULE_STACK == 64);
    for (int w = 0; w < 2; ++w) {
        const PureFunction *f = &module_b.function[calls_wide[w]];
        CHECK(PURE_CALL_BYTES + (size_t)f->height * PURE_CALL_VALUE + (size_t)f->locals * PURE_CALL_LOCAL == (w ? 4104 : 4040));
    }
    CHECK(module_b.function[calls_long[1]].code.length == 4096);
    CHECK(!made || !calls_misplaced(&module_a));
    CHECK(!made || !module_a.jit->sites[calls_dead + 1]); /* (a function no call goes to has no code) */
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    unsigned passed = calls_agree(&a, &b, DEEP);
    CHECK(passed > 700 && passed < 700 * (DEEP - 4));
    /* What a frame would count, held at the CALL as the executor's call holds it. rec opens frames until the event's
     * room is spent, and where it faults is by what is left of the room then: less than ha's frame counts, at the call
     * of ha (written in); less than ha's and hb's together, at the call of hb within ha's body; else at rec's own call. */
    const PureFunction *fr = &module_a.function[calls_rec], *fa = &module_a.function[calls_ha], *fb = &module_a.function[calls_hb];
    size_t kr = PURE_CALL_BYTES + (size_t)fr->height * PURE_CALL_VALUE + (size_t)fr->locals * PURE_CALL_LOCAL;
    size_t ka = PURE_CALL_BYTES + (size_t)fa->height * PURE_CALL_VALUE + (size_t)fa->locals * PURE_CALL_LOCAL;
    size_t kb = PURE_CALL_BYTES + (size_t)fb->height * PURE_CALL_VALUE + (size_t)fb->locals * PURE_CALL_LOCAL;
    CHECK(kr > ka + kb + 16 && ka > 16 && kb > 16);
    const struct { size_t left; uint32_t pc; } rooms[] = {{0, calls_deep_a},      {ka - 8, calls_deep_a},  {ka, calls_deep_b},
                                                          {ka + kb - 8, calls_deep_b}, {ka + kb, calls_deep_r}, {kr - 8, calls_deep_r}};
    for (size_t k = 0; k < LEN(rooms); ++k) {
        size_t memory = PURE_GROWTH_DEFAULT + kr + (rooms[k].left + kr - PURE_GROWTH_DEFAULT % kr) % kr;
        pure_app_memory(&a, memory), pure_app_memory(&b, memory);
        PureResult ra = press(&a, DEEP), rb = press(&b, DEEP);
        if (ra != PURE_BUDGET || rb != PURE_BUDGET || b.fault != PURE_FAULT_MEMORY || b.fault_pc != rooms[k].pc || !calls_same(&a, &b)) {
            fprintf(stderr, "emitted calls: out of room with %zu left (frames of %zu, %zu, %zu): result %d and %d, fault %d at %u and %d at %u (wanted at %u), "
                            "work %llu and %llu, spent %lld and %lld\n", rooms[k].left, kr, ka, kb, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault,
                    (unsigned)b.fault_pc, (unsigned)rooms[k].pc, (unsigned long long)a.work, (unsigned long long)b.work, (long long)a.spent, (long long)b.spent);
            abort();
        }
    }
    pure_app_memory(&a, 0), pure_app_memory(&b, 0); /* (and with no budget: the default room) */
    CHECK(press(&a, DEEP) == PURE_BUDGET && press(&b, DEEP) == PURE_BUDGET && b.fault == PURE_FAULT_MEMORY && calls_same(&a, &b));
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_b);
    pure_module_release(&module_a);
    /* The bodies set aside: their module's cases the same way. A body with a call within is where it was: the place its
     * call comes back to is before the one the call after it has. */
    spec.no = calls_build(CALLS_ASIDE, 0), spec.ni = spec.nh = calls_cases;
    unsigned aside_calls = calls_site_count;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, calls_fns, calls_fn_count, &module_a) != PURE_OK) { fprintf(stderr, "emitted calls: the bodies set aside: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, calls_fns, calls_fn_count, &module_b) == PURE_OK && !module_b.jit && (module_a.jit != NULL) == made);
    CHECK(!made || !calls_misplaced(&module_a));
    CHECK(!made || module_a.jit->sites[calls_ret_first + 1] < module_a.jit->sites[calls_ret_second + 1]);
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    passed = calls_agree(&a, &b, CALLS_ASIDE_CASES);
    if (passed < 700 || passed >= 700 * (CALLS_ASIDE_CASES - 4)) { fprintf(stderr, "emitted calls: the bodies set aside: %u passed under a work budget\n", passed); abort(); }
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_b);
    pure_module_release(&module_a);
    /* What it is for, counted in the code's length: `x = f(x)` written five times over is four times a statement's words
     * longer. Written in (ident): the local's read; the work counted, 6; what the frame would count held, 5; the body, a
     * move; the local's write; and out of the way the two faults' exits, 3 and 6. bits' body is 5 and an exit; four
     * bodies deep, each has its own two checks. A call that goes to the function's code is 14 words whatever the
     * function (in the test builds 20 more: the registers overwritten where it comes back). */
#ifdef PURE_STACK_TEST
    enum { OWN_WORDS = 34 };
#else
    enum { OWN_WORDS = 14 };
#endif
    static const struct { unsigned words; bool own; } statements[] = {{23, false},  {30, false},       {30, false},       {32, false},      {120, false},
                                                                      {OWN_WORDS, true}, {OWN_WORDS, true}, {OWN_WORDS, true}, {58, false}, {35, false},
                                                                      {40, false}, {64, false}}; /* (early and rank: with the one jump over the bodies set aside) */
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    for (int f = 0; made && f < (int)LEN(statements); ++f) {
        size_t bytes[2];
        for (unsigned times = 1; times <= 5; times += 4) {
            spec.no = calls_build(f < CALLS_NEST3 ? f : CALLS_EARLY + f - CALLS_NEST3, times), spec.ni = spec.nh = 1;
            if (load_functions(spec, calls_fns, calls_fn_count, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted calls: statement %d: %s\n", f, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            CHECK((module_a.jit->sites[calls_first_statement + 2] != 0) == statements[f].own);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * statements[f].words * sizeof(uint32_t)) {
            fprintf(stderr, "emitted calls: statement %d is %zu words of code a time, not %u\n", f, (bytes[1] - bytes[0]) / 16, statements[f].words);
            abort();
        }
    }
    /* The bodies written in are no more instructions than the module has: `x = nest3(x)` sixteen times over is written
     * in while what is written in so far and nest3's whole (its own and the bodies within it) are the module's count at
     * most, and goes to nest3's code from there. */
    if (made) {
        spec.no = calls_build(CALLS_NEST3, 16), spec.ni = spec.nh = 1;
        if (load_functions(spec, calls_fns, calls_fn_count, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted calls: nest3: %s\n", error); abort(); }
        unsigned fit = module_a.code_count / calls_nest3_total;
        CHECK(fit >= 2 && fit <= 10);
        CHECK(module_a.code_count % calls_nest3_total >= module_a.function[calls_nest3].code.length); /* (nest3's own instructions alone would fit once more) */
        for (unsigned t = 0; t < 16; ++t)
            if ((module_a.jit->sites[calls_first_statement + 3 * t + 2] != 0) != (t >= fit)) {
                fprintf(stderr, "emitted calls: of sixteen calls of nest3 (%u instructions each written in, the module's %u) the %u'th %s\n", calls_nest3_total,
                        (unsigned)module_a.code_count, t + 1, t >= fit ? "is written in" : "goes to its function's code");
                abort();
            }
        pure_module_release(&module_a);
        /* And a body of 4,095 instructions is written in: x = long4095(x), x 5 before it. */
        spec.no = calls_build(CALLS_LONG, 1), spec.ni = spec.nh = 1;
        if (load_functions(spec, calls_fns, calls_fn_count, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted calls: long4095: %s\n", error); abort(); }
        CHECK(module_a.function[calls_long[0]].code.length == 4095 && !module_a.jit->sites[calls_first_statement + 2]);
        CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && press(&a, 0) == PURE_OK && a.values[IV].i64 == 5);
        pure_app_stop(&a);
        pure_module_release(&module_a);
        /* A state's 8 bytes are read and written by a body's own code where the state's number is one that code takes
         * (4,095 at most): of a module's 4,097th state the function has a step, and its calls go to its own code. */
        static S far_states[CALLS_FAR_STATES];
        static char far_names[CALLS_FAR_STATES][8];
        for (unsigned k = 0; k < CALLS_FAR_STATES; ++k) snprintf(far_names[k], sizeof(far_names[k]), "s%u", k), far_states[k] = (S){far_names[k], 0};
        Spec far = {far_states, CALLS_FAR_STATES, calls_inputs, 1, NULL, 0, calls_handlers, 1, calls_code, calls_build(CALLS_FAR, 0), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0};
        if (load_functions(far, calls_fns, calls_fn_count, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted calls: far states: %s\n", error); abort(); }
        CHECK(!calls_misplaced(&module_a));
        CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && press(&a, 0) == PURE_OK && a.values[0].num == 7 && a.values[4095].num == 2 && a.values[4096].num == 3);
        pure_app_stop(&a);
        pure_module_release(&module_a);
        /* A body its way leaves the function by is set aside in a function's own code too. The code of a return there
         * ends in the one `br x1`. fib's `if n < 2 { return n }`: no return's code lies before the place the first call
         * within fib comes back to (the body's lay there), and two after it: the function's last, and FIB_BODY words
         * after that the body's (the frame is not read again where a body set aside begins). And a body set aside does
         * not wait far behind its branch: lng's first body is written before the place the call at lng's end comes
         * back to, where more than ASIDE_FAR words lie after its branch, and the way from above goes over it; its
         * second, set aside 690 sums on, is written with the first (how far is counted from the first that
         * waits: from the second's own branch the function's end is not far); the body of its `if t == 7`, set aside
         * after those were written and with the function's end near, waits for that end as fib's does. kept, whose code
         * is the module's last: its body set aside is KEPT_BODY words after its last return (the loop's kept locals are
         * registers there too, and what is stored in one is made in it; and it leaves from within a loop whose rounds
         * left and whose work left registers have: the caller's rounds are read again from the loop's place, 2, and the
         * app's count of work written, 2). */
        enum { FIB_BODY = 10, KEPT_BODY = 22 };
        for (int late = 0; late < 2; ++late) {
            spec.no = late ? calls_build(CALLS_LATE, 0) : calls_build(6, 1), spec.ni = spec.nh = 1;
            if (load_functions(spec, calls_fns, calls_fn_count, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted calls: %s: %s\n", late ? "lng" : "fib", error); abort(); }
            const uint32_t *code = (const uint32_t *)(const void *)module_a.jit->memory;
            uint32_t back = module_a.jit->sites[(late ? calls_late : calls_fib_first) + 1], before = 0, all = 0;
            size_t count = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory) / sizeof(uint32_t), last = 0, body = 0;
            for (size_t w = 0; w < count; ++w)
                if (code[w] == 0xD61F0020) ++all, before += w < back, body = w - last, last = w;
            if (!back || before != (late ? 2u : 0u) || all != (late ? 7u : 2u) || body != (late ? KEPT_BODY : FIB_BODY)) {
                fprintf(stderr, "emitted calls: %s: the code of %u returns before the place its call comes back to (word %u of %zu), of %u in all, the last %zu words after the one before it\n",
                        late ? "lng" : "fib", (unsigned)before, (unsigned)back, count, (unsigned)all, body);
                abort();
            }
            CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && press(&a, 0) == PURE_OK && a.values[IV].i64 == (late ? 5 + CALLS_LATE_SUMS * INT64_C(65537) - 3 + c_kept(50) : c_fib(5)));
            pure_app_stop(&a);
            pure_module_release(&module_a);
        }
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_calls\":{\"cases\":%u,\"calls\":%u,\"aside_cases\":%u,\"aside_calls\":%u}}\n", cases, calls, (unsigned)CALLS_ASIDE_CASES, aside_calls);
}

#undef P
#undef K
#undef PI
#undef NL
#undef NS
#undef OP
#undef LOOP
#undef CLOSE
#undef IF
#undef ELSE
#undef ENDIF
#undef CNT
#undef AT
#undef GET
#undef SET
#undef HELD
#undef HLEN
#undef FP
#undef FLAG
#undef SUMS
#undef FILL
#undef CASE
#undef ABR
#undef WHEN
#undef LOW
#undef HIGH
/* Whole numbers the verifier noted, in the emitted code (core/module-emit.c: such a number is an integer in an i64's
 * register where what takes it takes it as one, and a number again where it goes to a slot, a step, a call, a way out
 * or a place ways meet), against the executor. What is noted: a count's loop's number (its low bound whole: a constant,
 * a list's count, a difference of such; its high bound anything), a list's count and a value's length, whole constants,
 * the sums, differences, products, least and most of such where the bounds stay under 2^53, the floored quotient and
 * the remainder of two that cannot be under 0 and under 1, a local as a whole store left it, across places ways meet
 * where no way stored it since the first branch there, and not across a loop that stores it. What is not, each with the
 * number that tells: a product where one may be under 0 (-1 * 0 is -0), a constant -0 as a loop's low bound, a sum
 * whose bound is past 2^53 ((2^53 - 1 + 20) - 20 is 2^53 as numbers add), a quotient as it is (a list's count over 2:
 * 2.5 is no position), a remainder of a number that may be under 0 and a quotient by one that may be (-3 mod 3 and
 * 0 // -5 are -0), a local stored on one way to a place (0.5 there is no position), a local stored in a loop where the
 * loop is come to. Positions: an item's and a byte's by a whole number, in the list or the bytes, before them and past
 * them (the same fault at the same place as by a number: the position is held to the count still); an item written by
 * one (a constant's 8 bytes beside the position); an index of one kept in a local. Locals kept as integers through a
 * loop's block: the loop's own, one not stored there, one every store there leaves whole; around steps (a number's
 * text and its reading back), a fold that reads them in memory, a call; and one that is not whole where the loop is
 * come to, or has a store that is not, kept as a number. Whole values on the stack: more of them than registers, one
 * under a step, a copy and a value moved down, one under a place two ways meet and one each way brings there. Loops in
 * loops with the outer one's number the inner one's bound; a function's loop left by its RETURN, called from a loop's
 * rounds; a loop left by its BREAK with its number read after.
 * Each handler on the emitted code and on the executor alone over 160 messages (bytes of four lengths, 0 to 300, which
 * are the list's items; a number p on both sides of each length, negative, not whole, -0, past 2^53): the same result,
 * fault and its place, work, growth, what is spent and states, and the answer C computes here; with the list not held
 * as a buffer (every item the step's); then the same under every work budget to 300. And what it is for is counted:
 * the code's length a statement.
 * And each rule of the bounds where it decides something the code does (the bounds themselves are held by the checking
 * builds alone: what a build without them shows is a decision): a product by 0 is the integers' where neither number
 * may be under 0, and a number's, -0 of a number under 0, where one may; so of each operation's result the difference
 * from one more than its least and from one less than its most, times 0, is -0 for the list that reaches that bound.
 * The same of a count's and a length's bounds, of a loop's number (its low bound's least, its high bound's most, a
 * high bound nothing is held of, a quotient as the high bound), of quotients and remainders of numbers that may be
 * under 0 or by numbers that may be under 1, of a product past what an integer holds. Locals: one that is no whole
 * number where a loop is come to whose block's one store of it is whole (it stays what it was through a block that
 * never stores it); one whole before a place two ways meet and not after; a store between two branches to one
 * place; after a loop of no round, the loop's own and one its block stores; a loop's number held before the loop,
 * with a low bound nothing is held of; an inner loop's number read in the outer block before it. A value a place
 * has from two ways, whole from the one walked last. What a call gives back where its arguments lay (a function of
 * two results). A function whose own loop is closed before a walk and its RETURN, called from a loop's rounds. And
 * 44 loops one in another: the inner ones are the runtime's (their places lie past what the stencils reach), in a
 * loop whose work the code counts in a register. More places: two branches to one place with a bounded value under
 * them; a local whole on the way walked last and not on the other, kept through a loop after; a branch straight to
 * a LOOP, over a store; a local stored twice on one way, bounded then not. A sum under -2^53. A product whose right
 * side may be under 0. Quotients as they are, added to a loop's bound (each is under one more than its bounds'
 * quotient, and 0 at least), and remainders of them (no whole numbers: nothing is held of those). A function with a
 * loop in a loop left by its RETURN from the inner one, and one left from its one loop, each called from a loop's
 * rounds; a loop in a loop left by its BREAK; and a call whose body has no room on the stack where it stands, in a
 * loop whose work the code counts in a register (the call is made, and counts on the app's count). A LOOP a branch
 * goes to, with bounds on the stack that the way walked last put there. A quotient as it is kept in a local and
 * read. Locals in loops in loops: one a block stores after a loop within that keeps it, one read as the bound of a
 * loop within before the block stores it; one a walk's block stores, after the walk; one a loop of no round would
 * have made whole, kept through the next loop. A value moved down over a count. A whole value under a buffer's
 * read (around its step, where the list is not held as a buffer). Items written with whole values. A text's bytes
 * counted. A count moved down and then taken whole. A loop from a quotient as it is, and one to such a quotient. An
 * i64's loop from 0 (nothing is noted of it). A walk in a count's loop. A function's own code that takes of the
 * event's arena, called from a loop's rounds (the arena of the app that ran the code is as large as the other's
 * after all). A whole value gone to its slot around a step and then written as an item. A function written in
 * where its call stands, given a whole value. A local whole where a loop is come to, read as a whole number in the
 * block after a whole store and then stored a number. Three values a place has from two ways, numbers from the one
 * walked first and whole from the other. An item written at a position that was the list's last before the list
 * lost its last item (the position is held to the count where it is used, too). A whole result at a place two ways
 * meet that has a number there in a register, in a loop that keeps ten locals as integers (the i64s' register of
 * that number is a local's: the result is made in one that holds nothing). What the way walked last left as
 * constants where two ways meet: a store there, and a LOOP there whose bounds they are (the walk's constants are a
 * straight run's, as the bounds are: the other way brought a number that is none of them). A loop with nothing in
 * its block: of no round where the list is empty, its number is then what it was before, p (the instruction after
 * such a loop is the next one whether a round ran or not; the checking build's hold of a LOOP's number is of a LOOP
 * that opened).
 * And what the verifier noted of the handlers' module is counted: the numbers held whole, those taken as such, the
 * locals whole where a loop is come to (a rule that gives a fact less is another count; one that gives a fact too
 * many is a wrong answer above). */
enum { WN_N, WN_X, WN_Y, WN_Z, WN_I, WN_J, WN_XS, WN_STATES = 6, WN_CASES = 36, WN_STATEMENTS = 14, WN_P = 0, WN_FLAG, WN_D,
       WN_FIRST = 0, WN_TRI, WN_PAIR, WN_AFTER, WN_DEEP, WN_INC, WN_TX, WN_FNS };
enum { WN_NOTED_WHOLE = 752, WN_NOTED_TAKEN = 247, WN_NOTED_BEFORE = 1027, WN_NOTED_AT = 267367, WN_MORE = 9 }; /* what the verifier notes of the handlers' module (AT: the places of those taken, added up); a statement's words */
typedef struct { double n, x, y, z; int64_t i, j; } WholeNumbers;

static unsigned whole_numbers_build(O *code, H *handlers, FN *fns, int statement, unsigned times) {
    enum { N = WN_N, X = WN_X, Y = WN_Y, Z = WN_Z, IV = WN_I, JV = WN_J, LIST = WN_XS, F_P = WN_P, F_FLAG = WN_FLAG, F_D = WN_D };
    unsigned count = 0, depth = 0, opened[48], nifs = 0, ifs[4], k = 0;
#define P(...) (code[count++] = (O){__VA_ARGS__})
#define K(v) P(C, 0, (v))
#define PI(v) (code[count++] = IC(v))
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define OP(name) P(PURE_OP_##name, 0, 0)
#define LOOP(slot) (opened[depth++] = count, P(PURE_OP_LOOP, (slot), 0))
#define CLOSE() (--depth, code[opened[depth]].arg |= (count - opened[depth] - 1) << 16)
#define IF() (ifs[nifs++] = count, P(JZ, 0, 0))
#define ELSE() (P(JMP, 0, 0), code[ifs[nifs - 1]].arg = count, ifs[nifs - 1] = count - 1)
#define ENDIF() (--nifs, code[ifs[nifs]].arg = count)
#define CNT() P(LC, LIST, 0)
#define AT() P(XAT, LIST, 0)
#define GET() P(IG, ITEM(LIST, 0), 0)
#define SET() P(IS, ITEM(LIST, 0), 0)
#define HELD() P(HLD, 0, 0)
#define HLEN() (HELD(), P(LEN_, 0, 0))
#define FP() P(FIELD, F_P, 0)
#define FLAG() P(FIELD, F_FLAG, 0)
#define SUMS(length) P(FOLD, FOLDING(PURE_FOLD_SUM, LIST, (length)), 0)
/* h = m.data; for k in 0 .. len(h) { xs.append(num(h[k])) }: the list is the message's bytes */
#define FILL() (P(FIELD, F_D, 0), P(HST, 0, 0), K(0), HLEN(), LOOP(0), HELD(), NL(0), P(BAT, 0, 0), P(NFROM, 0, 0), P(LA, LIST, 0), CLOSE())
    /* first(v): for k in 0 .. 100 { if k * k >= v { return k } }; return -1 (a RETURN from a loop that keeps its number) */
    fns[WN_FIRST] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(0), K(0), K(100), LOOP(1), NL(1), NL(1), OP(MUL), NL(0), OP(GE), IF(), NL(1), P(RET, WN_FIRST, 0), ENDIF(), CLOSE(), K(-1), P(RET, WN_FIRST, 0);
    fns[WN_FIRST].length = count - fns[WN_FIRST].start;
    /* tri(n): s = 0; for k in 0 .. n { s = s + k }; return s (its bound the caller's number) */
    fns[WN_TRI] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(0), K(0), NS(1), K(0), NL(0), LOOP(2), NL(1), NL(2), OP(ADD), NS(1), CLOSE(), NL(1), P(RET, WN_TRI, 0);
    fns[WN_TRI].length = count - fns[WN_TRI].start;
    /* pair(v): return v - 30, v + 1 (two results, where its one argument lay and above) */
    fns[WN_PAIR] = (FN){count, 0, 1, 2, {0}, {0}};
    NS(0), NL(0), K(30), OP(SUB), NL(0), K(1), OP(ADD), P(RET, WN_PAIR, 0);
    fns[WN_PAIR].length = count - fns[WN_PAIR].start;
    /* after(v): s = v; for k in 0 .. 2 { s = s + k }; xs.append(7); for row in xs { s = s + row.v }; return s (its own
     * loop closed, then a walk in the same place of its frame's loops, then its RETURN; the list is the call's own) */
    fns[WN_AFTER] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(1), K(0), K(2), LOOP(2), NL(1), NL(2), OP(ADD), NS(1), CLOSE(), K(7), P(LA, LIST, 0);
    opened[depth++] = count, P(PURE_OP_EACH, WALKING(LIST, 0), 0), NL(1), P(ROW, LIST, 0), P(IG, ITEM(LIST, 0), 0), OP(ADD), NS(1), CLOSE();
    NL(1), P(RET, WN_AFTER, 0);
    fns[WN_AFTER].length = count - fns[WN_AFTER].start;
    /* deep(v): for a in 0 .. 3 { for b in 0 .. 3 { if a * 3 + b >= v { return a * 3 + b } } }; return 9 (a RETURN from
     * the inner of two loops of its own) */
    fns[WN_DEEP] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(0), K(0), K(3), LOOP(1), K(0), K(3), LOOP(2), NL(1), K(3), OP(MUL), NL(2), OP(ADD), NL(0), OP(GE), IF();
    NL(1), K(3), OP(MUL), NL(2), OP(ADD), P(RET, WN_DEEP, 0), ENDIF(), CLOSE(), CLOSE(), K(9), P(RET, WN_DEEP, 0);
    fns[WN_DEEP].length = count - fns[WN_DEEP].start;
    /* inc(v): return v + (1 + 0) (of scalars: its body is written in where its call stands, where there is room) */
    fns[WN_INC] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(0), NL(0), K(1), K(0), OP(ADD), OP(ADD), P(RET, WN_INC, 0);
    fns[WN_INC].length = count - fns[WN_INC].start;
    /* tx(v): return number(text(v)) (steps that take of the event's arena: its call is made, and leaves the arena higher) */
    fns[WN_TX] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(0), NL(0), P(NTX, 0, 0), OP(NUM_PARSE), P(RET, WN_TX, 0);
    fns[WN_TX].length = count - fns[WN_TX].start;
    if (statement >= 0) { /* one statement so many times over in a loop that keeps its locals, for its code's length */
        handlers[0].event = 1, handlers[0].start = count;
        /* h = m.data; s = 0; m = 3; y = 0; for k in 0 .. 9 { the statement; y = m + k, six times over; s = s + xs[y] }:
         * k and m are each read as a whole number six times in the block whatever the statement, so each is kept as
         * its integer where the statement is there once and where it is there five times (a local is kept so where
         * half its reads take it so) */
        P(FIELD, F_D, 0), P(HST, 0, 0), K(0), NS(1), K(3), NS(3), K(0), NS(4);
        for (unsigned t = 0; statement == 13 && t < times; ++t) NL(3), K(1), OP(ADD), NS(6); /* u = m + 1, before the loop: m read from memory */
        K(0), K(9), LOOP(2);
        for (unsigned t = 0; t < times; ++t)
            switch (statement) {
            case 0: NL(1), NL(2), AT(), GET(), OP(ADD), NS(1); break;                  /* s = s + xs[k] */
            case 1: NL(1), NL(2), K(1), OP(ADD), AT(), GET(), OP(ADD), NS(1); break;   /* s = s + xs[k + 1] */
            case 2: NL(2), NL(3), OP(ADD), NS(4); break;                               /* y = k + m */
            case 3: NL(2), K(3), OP(MUL), NS(4); break;                                /* y = k * 3 */
            case 4: NL(3), NL(2), OP(SUB), NS(4); break;                               /* y = m - k */
            case 5: NL(2), AT(), K(2.5), SET(); break;                                 /* xs[k] = 2.5 */
            case 6: NL(1), NL(2), OP(ADD), NS(1); break;                               /* s = s + k: the number of it */
            case 7: NL(2), NL(3), OP(MIN), NS(4); break;                               /* y = min(k, m): a number's least, whole */
            case 8: NL(1), HELD(), NL(2), K(1), OP(ADD), P(BAT, 0, 0), P(NFROM, 0, 0), OP(ADD), NS(1); break; /* s = s + num(h[k + 1]) */
            case 9: HLEN(), NL(2), OP(SUB), NS(4); break;                              /* y = len(h) - k */
            case 10: CNT(), NL(2), OP(SUB), NS(4); break;                              /* y = count(xs) - k */
            case 11: NL(2), NL(3), OP(ADD), P(PICK, 0, 0), OP(ADD), NS(4); break;      /* y = (k + m) + (k + m), by a copy */
            case 12: NL(3), NL(2), NL(3), OP(ADD), P(SLIDE, 1, 0), NS(4); break;       /* y = k + m, moved down over m */
            default: break;
            }
        NL(3), NL(2), OP(ADD);
        for (int t = 0; t < 5; ++t) NL(3), OP(ADD), NL(2), OP(ADD);
        NS(4), NL(1), NL(4), AT(), GET(), OP(ADD), NS(1), CLOSE();
        NL(1), P(ST, N, 0), NL(4), P(ST, X, 0);
        handlers[0].length = count - handlers[0].start;
        return count;
    }
#define CASE() (k ? (void)(handlers[k - 1].length = count - handlers[k - 1].start) : (void)0, handlers[k].event = 2 * k + 1, handlers[k++].start = count, FILL())
    /* 0 by a loop's number to a list's count: s = sum of xs[k] * k; n = s; x = count(xs) + 1 */
    CASE(), K(0), NS(1), K(0), CNT(), LOOP(2), NL(1), NL(2), AT(), GET(), NL(2), OP(MUL), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0), CNT(), K(1), OP(ADD), P(ST, X, 0);
    /* 1 positions that are sums and differences: s = sum of (xs[k + 1] - xs[k]) * xs[count(xs) - 1 - k], k to count(xs) - 1 */
    CASE(), K(0), NS(1), K(0), CNT(), K(1), OP(SUB), LOOP(2);
    NL(1), NL(2), K(1), OP(ADD), AT(), GET(), NL(2), AT(), GET(), OP(SUB), CNT(), K(1), OP(SUB), NL(2), OP(SUB), AT(), GET(), OP(MUL), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0);
    /* 2 bytes by whole positions: s = sum of num(h[len(h) - 1 - k]) * (k + 1); n = s; i = h[len(h) - 3] (before the
     * bytes where they are fewer than 3); j = h[p], by a number as it is */
    CASE(), K(0), NS(1), K(0), HLEN(), LOOP(2);
    NL(1), HELD(), HLEN(), K(1), OP(SUB), NL(2), OP(SUB), P(BAT, 0, 0), P(NFROM, 0, 0), NL(2), K(1), OP(ADD), OP(MUL), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0), HELD(), HLEN(), K(3), OP(SUB), P(BAT, 0, 0), P(ST, IV, 0), HELD(), FP(), P(BAT, 0, 0), P(ST, JV, 0);
    /* 3 whole positions before the list and past it: n = xs[count(xs) - 7]; x = xs[count(xs) * 2 - 39] */
    CASE(), CNT(), K(7), OP(SUB), AT(), GET(), P(ST, N, 0), CNT(), K(2), OP(MUL), K(39), OP(SUB), AT(), GET(), P(ST, X, 0);
    /* 4 a number's position, as it is: n = xs[p]; x = xs[p + 1] */
    CASE(), FP(), AT(), GET(), P(ST, N, 0), FP(), K(1), OP(ADD), AT(), GET(), P(ST, X, 0);
    /* 5 locals whole through a loop's block, kept as integers: m, not stored there; b, whose one store there is whole.
     * m = count(xs) - 1; b = 0; for k in 0 .. min(count(xs), 6) { b = k + 1; s = s + xs[m - k] + xs[b - 1] * b };
     * n = s; x = b + m */
    CASE(), CNT(), K(1), OP(SUB), NS(3), K(0), NS(4), K(0), NS(1), K(0), CNT(), K(6), OP(MIN), LOOP(2);
    NL(2), K(1), OP(ADD), NS(4);
    NL(1), NL(3), NL(2), OP(SUB), AT(), GET(), OP(ADD), NL(4), K(1), OP(SUB), AT(), GET(), NL(4), OP(MUL), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0), NL(4), NL(3), OP(ADD), P(ST, X, 0);
    /* 6 a local that is not whole where the loop is come to, and whole after its store there: a number's through the
     * block. m = p; for k in 0 .. 3 { s = s + m; m = k + 1; s = s + m * 2 }; n = s; x = m */
    CASE(), FP(), NS(3), K(0), NS(1), K(0), K(3), LOOP(2);
    NL(1), NL(3), OP(ADD), NS(1), NL(2), K(1), OP(ADD), NS(3), NL(1), NL(3), K(2), OP(MUL), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0), NL(3), P(ST, X, 0);
    /* 7 a local whole where the loop is come to, with a store in the block that is not, on one of two ways:
     * m = 2; for k in 0 .. 4 { if flag { m = p } else { m = k }; s = s + xs[m] + k }; n = s; x = m */
    CASE(), K(2), NS(3), K(0), NS(1), K(0), K(4), LOOP(2);
    FLAG(), IF(), FP(), NS(3), ELSE(), NL(2), NS(3), ENDIF();
    NL(1), NL(3), AT(), GET(), OP(ADD), NL(2), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0), NL(3), P(ST, X, 0);
    /* 8 a store on one way to a place: m = 1; if flag { m = p }; n = xs[m] (m is p there, whatever it is); and a
     * store before the branch, none after: w = count(xs) - 1; if flag { j = 7 }; x = xs[w] (whole still) */
    CASE(), K(1), NS(3), FLAG(), IF(), FP(), NS(3), ENDIF(), NL(3), AT(), GET(), P(ST, N, 0);
    CNT(), K(1), OP(SUB), NS(4), FLAG(), IF(), PI(7), P(ST, JV, 0), ENDIF(), NL(4), AT(), GET(), P(ST, X, 0);
    /* 9 zeros: z = 5; for k in -3 .. 0 { z = k * 0 }; n = z (-0: a product of a number that may be under 0 is a
     * number's); for k in -0 .. 1 { x = k } (the first round's number is the low bound, -0: no whole number's) */
    CASE(), K(5), NS(3), K(-3), K(0), LOOP(2), NL(2), K(0), OP(MUL), NS(3), CLOSE(), NL(3), P(ST, N, 0);
    K(-0.0), K(1), LOOP(2), NL(2), P(ST, X, 0), CLOSE();
    /* 10 sums at 2^53: n = (2^53 - 1 + count(xs)) - count(xs), a number's sum (its bound is past 2^53, and it rounds);
     * x = (2^53 - 1 - 2^24 + count(xs)) - count(xs), whole; y = (-(2^53 - 1) - count(xs)) + count(xs), a number's
     * difference (its bound is under -2^53) */
    CASE(), K(9007199254740991.0), CNT(), OP(ADD), CNT(), OP(SUB), P(ST, N, 0);
    K(9007199237963775.0), CNT(), OP(ADD), CNT(), OP(SUB), P(ST, X, 0);
    K(-9007199254740991.0), CNT(), OP(SUB), CNT(), OP(ADD), P(ST, Y, 0);
    /* 11 a loop's bounds the list's and the message's: for k in count(xs) - 2 .. p { s = s + xs[k] }; n = s (the LOOP's
     * fault where p is no whole number within 2^53; a position before the list, in it, past it) */
    CASE(), K(0), NS(1), CNT(), K(2), OP(SUB), FP(), LOOP(2), NL(1), NL(2), AT(), GET(), OP(ADD), NS(1), CLOSE(), NL(1), P(ST, N, 0);
    /* 12 items written by whole positions: for k in 0 .. count(xs) { xs[k] = xs[k] * 2 + k }; for k in 1 .. count(xs)
     * { xs[k - 1] = 2.5 } (a constant's 8 bytes beside the position); xs.append(count(xs) + 1); n = xs[count(xs) - 1] + xs[0] */
    CASE(), K(0), CNT(), LOOP(2), NL(2), AT(), NL(2), AT(), GET(), K(2), OP(MUL), NL(2), OP(ADD), SET(), CLOSE();
    K(1), CNT(), LOOP(2), NL(2), K(1), OP(SUB), AT(), K(2.5), SET(), CLOSE();
    CNT(), K(1), OP(ADD), P(LA, LIST, 0), CNT(), K(1), OP(SUB), AT(), GET(), K(0), AT(), GET(), OP(ADD), P(ST, N, 0);
    /* 13 steps in a block that keeps integers (a number's text and its reading back): m = count(xs) - 1;
     * for k in 0 .. min(count(xs), 4) { t = number(text(k + m)); s = s + t + xs[m - k] + (m - k) }; n = s */
    CASE(), CNT(), K(1), OP(SUB), NS(3), K(0), NS(1), K(0), CNT(), K(4), OP(MIN), LOOP(2);
    NL(2), NL(3), OP(ADD), P(NTX, 0, 0), OP(NUM_PARSE), NS(4);
    NL(1), NL(4), OP(ADD), NL(3), NL(2), OP(SUB), AT(), GET(), OP(ADD), NL(3), NL(2), OP(SUB), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0);
    /* 14 a loop in a loop, the outer one's number the inner one's low bound and kept there:
     * for a in 0 .. min(count(xs), 3) { for b in a .. count(xs) { s = s + xs[b] * xs[b - a] + a } }; n = s */
    CASE(), K(0), NS(1), K(0), CNT(), K(3), OP(MIN), LOOP(2), NL(2), CNT(), LOOP(3);
    NL(1), NL(3), AT(), GET(), NL(3), NL(2), OP(SUB), AT(), GET(), OP(MUL), OP(ADD), NL(2), OP(ADD), NS(1), CLOSE(), CLOSE();
    NL(1), P(ST, N, 0);
    /* 15 a function's loop left by its RETURN, and a loop left by its BREAK with its number read after:
     * n = first(p); for k in 0 .. count(xs) { if xs[k] > p { break } }; x = k; i = int(first(count(xs))) */
    CASE(), FP(), P(CALL, WN_FIRST, 0), P(ST, N, 0);
    K(0), CNT(), LOOP(2), NL(2), AT(), GET(), FP(), OP(GT), IF(), OP(BREAK), ENDIF(), CLOSE();
    NL(2), P(ST, X, 0), CNT(), P(CALL, WN_FIRST, 0), P(IFROM, 0, 0), P(ST, IV, 0);
    /* 16 whole values on the stack: six sums at once (more than the registers), then added; one under a step;
     * a copy; one moved down over a number. c = count(xs): n = (c+1)+(c+2)+(c+3)+(c+4)+(c+5)+(c+6);
     * x = (c + 1) + number(text(c + 2)); i = int((c + 3) * (c + 3)); j = int(c + 4) */
    CASE();
    for (int t = 1; t <= 6; ++t) CNT(), K(t), OP(ADD);
    for (int t = 0; t < 5; ++t) OP(ADD);
    P(ST, N, 0), CNT(), K(1), OP(ADD), CNT(), K(2), OP(ADD), P(NTX, 0, 0), OP(NUM_PARSE), OP(ADD), P(ST, X, 0);
    CNT(), K(3), OP(ADD), P(PICK, 0, 0), OP(MUL), P(IFROM, 0, 0), P(ST, IV, 0);
    K(99), CNT(), K(4), OP(ADD), P(SLIDE, 1, 0), P(IFROM, 0, 0), P(ST, JV, 0);
    /* 17 places ways meet: a whole value each way brings, and one that waits under the place.
     * for k in 0 .. count(xs) { t = k < count(xs) - 1 ? k + 1 : k; u = (k + 2) + (flag ? k : k + 1); s = s + xs[t] + u } */
    CASE(), K(0), NS(1), K(0), CNT(), LOOP(2);
    NL(2), CNT(), K(1), OP(SUB), OP(LT), IF(), NL(2), K(1), OP(ADD), ELSE(), NL(2), ENDIF(), NS(3);
    NL(2), K(2), OP(ADD), FLAG(), IF(), NL(2), ELSE(), NL(2), K(1), OP(ADD), ENDIF(), OP(ADD), NS(4);
    NL(1), NL(3), AT(), GET(), OP(ADD), NL(4), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0);
    /* 18 folds, which read the locals in memory: one at a place ways meet (m = 2; if flag { m = 0.5 };
     * n = sum of x + m), and one in a loop that keeps its number: for k in 0 .. 3 { s = s + (sum of x * k) + xs[k] }; x = s */
    CASE(), K(2), NS(3), FLAG(), IF(), K(0.5), NS(3), ENDIF();
    SUMS(5), P(ROW, LIST, 0), P(IG, ITEM(LIST, 0), 0), NL(3), OP(ADD), P(C, 1, 1), P(ST, N, 0);
    K(0), NS(1), K(0), K(3), LOOP(2);
    NL(1), SUMS(5), P(ROW, LIST, 0), P(IG, ITEM(LIST, 0), 0), NL(2), OP(MUL), P(C, 1, 1), OP(ADD), NL(2), AT(), GET(), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, X, 0);
    /* 19 a count and a length as numbers, and as integers: n = count(xs) / 2; x = len(h) * 0.5 + count(xs);
     * i = int(len(h)); j = int(count(xs) + len(h)); and a quotient as it is, kept in a local: q = count(xs) / 2;
     * y = q + 1 */
    CASE(), CNT(), K(2), OP(DIV), P(ST, N, 0), HLEN(), K(0.5), OP(MUL), CNT(), OP(ADD), P(ST, X, 0);
    HLEN(), P(IFROM, 0, 0), P(ST, IV, 0), CNT(), HLEN(), OP(ADD), P(IFROM, 0, 0), P(ST, JV, 0);
    CNT(), K(2), OP(DIV), NS(3), NL(3), K(1), OP(ADD), P(ST, Y, 0);
    /* 20 loops in loops and a function's loop called from their rounds:
     * for a in 0 .. 3 { for b in 0 .. 4 { s = s + tri(a + b) }; s = s + tri(a) }; n = s; x = a */
    CASE(), K(0), NS(1), K(0), K(3), LOOP(2), K(0), K(4), LOOP(3), NL(1), NL(2), NL(3), OP(ADD), P(CALL, WN_TRI, 0), OP(ADD), NS(1), CLOSE();
    NL(1), NL(2), P(CALL, WN_TRI, 0), OP(ADD), NS(1), CLOSE();
    NL(1), P(ST, N, 0), NL(2), P(ST, X, 0);
    /* 21 an index of a whole position kept in a local; a quotient as it is (no whole number: 2.5 of five items is no
     * position); a remainder and a floored quotient of whole numbers not under 0: p = index(count(xs) - 1); n = xs[p];
     * x = xs[count(xs) / 2]; for k in 0 .. count(xs) { s = s + xs[k mod 3] + xs[count(xs) // 2] }; j = int(s) */
    CASE(), CNT(), K(1), OP(SUB), AT(), P(PURE_OP_LOCAL_STORE, 5 | 1u << 8 | (uint32_t)LIST << 16, 0);
    P(PURE_OP_LOCAL_LOAD, 5 | 1u << 8 | (uint32_t)LIST << 16, 0), GET(), P(ST, N, 0), CNT(), K(2), OP(DIV), AT(), GET(), P(ST, X, 0);
    K(0), NS(1), K(0), CNT(), LOOP(2), NL(1), NL(2), K(3), OP(MOD), AT(), GET(), OP(ADD), CNT(), K(2), OP(FLOORDIV), AT(), GET(), OP(ADD), NS(1), CLOSE();
    NL(1), P(IFROM, 0, 0), P(ST, JV, 0);
    /* 22 a remainder of a number that may be under 0, and a quotient by one that may be: numbers' (each is -0 here,
     * and its product by 1 is): for k in -3 .. -2 { n = (k mod 3) * 1 }; for k in 0 .. 1 { x = (k // -5) * 1 } */
    CASE(), K(-3), K(-2), LOOP(2), NL(2), K(3), OP(MOD), K(1), OP(MUL), P(ST, N, 0), CLOSE();
    K(0), K(1), LOOP(2), NL(2), K(-5), OP(FLOORDIV), K(1), OP(MUL), P(ST, X, 0), CLOSE();
/* a = max(min(count(xs), 6), 2), from 2 to 6; b = max(min(count(xs), 3), 1), from 1 to 3; r = 4 - b, from 1 to 3:
 * (a, b, r) is (2, 1, 3) of no item, (5, 3, 1) of five, (6, 3, 1) of more */
#define ABR() (CNT(), K(6), OP(MIN), K(2), OP(MAX), NS(3), CNT(), K(3), OP(MIN), K(1), OP(MAX), NS(4), K(4), NL(4), OP(SUB), NS(6))
#define WHEN(v) (FP(), K(v), OP(EQ), IF())
/* state = (the value - c) * 0 and state = (c - the value) * 0: -0 where the value is under c, or over it */
#define LOW(c, state, ...) (__VA_ARGS__, K(c), OP(SUB), K(0), OP(MUL), P(ST, (state), 0))
#define HIGH(c, state, ...) (K(c), __VA_ARGS__, OP(SUB), K(0), OP(MUL), P(ST, (state), 0))
    /* 23 the bounds of each operation, each where it decides: a product by 0 of a difference that may be under 0 is a
     * number's (-0 where it is under 0). For each operation of a and b (or r) the difference from one more than its
     * least and from one less than its most, each under 0 for one list: p says which operation. And a function whose
     * own loop is closed before a walk and its RETURN, called from a loop's rounds: i = int(sum of after(a), a to 3) */
    CASE(), ABR(), K(0), NS(1), K(0), K(3), LOOP(2), NL(1), NL(2), P(CALL, WN_AFTER, 0), OP(ADD), NS(1), CLOSE(), NL(1), P(IFROM, 0, 0), P(ST, IV, 0);
    WHEN(1), LOW(4, X, NL(3), NL(4), OP(ADD)), HIGH(8, N, NL(3), NL(4), OP(ADD)), ENDIF();
    WHEN(2), NL(3), NL(6), OP(SUB), K(0), OP(MUL), P(ST, X, 0), HIGH(4, N, NL(3), NL(6), OP(SUB)), ENDIF();
    WHEN(3), LOW(3, X, NL(3), NL(4), OP(MUL)), HIGH(17, N, NL(3), NL(4), OP(MUL)), ENDIF();
    WHEN(4), LOW(3, X, NL(3), NL(4), K(2), OP(ADD), OP(MIN)), HIGH(4, N, NL(3), NL(4), K(2), OP(ADD), OP(MIN)), ENDIF();
    WHEN(5), LOW(4, X, NL(3), NL(4), K(2), OP(ADD), OP(MAX)), HIGH(5, N, NL(3), NL(4), K(2), OP(ADD), OP(MAX)), ENDIF();
    WHEN(6), LOW(1, X, NL(3), NL(6), OP(FLOORDIV)), HIGH(5, N, NL(3), NL(6), OP(FLOORDIV)), ENDIF();
    WHEN(13), LOW(1, X, NL(3), NL(4), OP(MOD)), HIGH(1, N, NL(3), NL(4), OP(MOD)), ENDIF();
    WHEN(19), HIGH(7, X, CNT()), HIGH(7, N, HLEN()), ENDIF();   /* a count and a length are 0 at least, and as many as there are */
    WHEN(20), LOW(1, X, CNT()), LOW(1, N, HLEN()), ENDIF();
    /* a number nothing is held of, where one was that had bounds: y = -count(xs) * 0; a product whose bound is past
     * what an integer holds: z = (0 - len(h) * len(h)) * 0; a product whose right side may be under 0:
     * x = 0 * (0 - count(xs)) */
    WHEN(21), CNT(), OP(NEG), K(0), OP(MUL), P(ST, Y, 0), K(0), HLEN(), HLEN(), OP(MUL), OP(SUB), K(0), OP(MUL), P(ST, Z, 0);
    K(0), K(0), CNT(), OP(SUB), OP(MUL), P(ST, X, 0), ENDIF();
    /* 24 the bounds of a loop's number, of a quotient as a loop's bound, of quotients and remainders that may be under
     * 0 or by what may be; and what a call gives back lies where its arguments were: (q, t) = pair(count(xs));
     * y = t; z = q * 0 (a number's product: nothing is held of q, whatever was held of the count) */
    CASE(), ABR(), CNT(), P(CALL, WN_PAIR, 0), P(ST, Y, 0), K(0), OP(MUL), P(ST, Z, 0);
    WHEN(1), NL(3), NL(3), K(1), OP(ADD), LOOP(2), LOW(3, X, NL(2)), HIGH(5, N, NL(2)), CLOSE(), ENDIF(); /* for k in a .. a + 1: from 2 to 6 */
    WHEN(2), K(0), FP(), LOOP(2), HIGH(0, N, NL(2)), CLOSE(), ENDIF();                                    /* for k in 0 .. p: to anything */
    /* for k in 0 .. a / 4 + a / 4: to under 4 (each quotient is under 2: one more than 6 // 4) */
    WHEN(3), K(0), NL(3), K(4), OP(DIV), NL(3), K(4), OP(DIV), OP(ADD), LOOP(2), HIGH(1, N, NL(2)), CLOSE(), ENDIF();
    /* for k in 0 .. (a / 2 mod 3) + (a / 2 mod 3): to anything (a remainder of a number that is not whole: 2.5 twice is 5) */
    WHEN(19), K(0), NL(3), K(2), OP(DIV), K(3), OP(MOD), NL(3), K(2), OP(DIV), K(3), OP(MOD), OP(ADD), LOOP(2), HIGH(3, N, NL(2)), CLOSE(), ENDIF();
    /* for k in 0 .. 6 - a / 4 - a / 4: to under 6 (each quotient is 0 at least) */
    WHEN(20), K(0), K(6), NL(3), K(4), OP(DIV), OP(SUB), NL(3), K(4), OP(DIV), OP(SUB), LOOP(2), HIGH(3, N, NL(2)), CLOSE(), ENDIF();
    WHEN(4), NL(3), K(3), OP(SUB), NL(4), OP(FLOORDIV), K(0), OP(MUL), P(ST, X, 0), ENDIF();              /* x = ((a - 3) // b) * 0 */
    WHEN(5), NL(3), NL(6), K(3), OP(SUB), OP(MOD), K(0), OP(MUL), P(ST, N, 0), ENDIF();                   /* n = (a mod (r - 3)) * 0 */
    WHEN(6), K(-5), NL(3), K(9), OP(SUB), NL(4), OP(DIV), LOOP(2), HIGH(-3, N, NL(2)), CLOSE(), ENDIF();  /* for k in -5 .. (a - 9) / b */
    WHEN(13), K(0), NL(3), NL(6), K(2), OP(SUB), OP(DIV), LOOP(2), HIGH(0, N, NL(2)), CLOSE(), ENDIF();   /* for k in 0 .. a / (r - 2) */
    /* 25 locals across a loop and across places ways meet. m = count(xs) / 2 (no whole number of five items);
     * for k in 0 .. 2 { if count(xs) > 1000 { m = k; s = s + xs[m] } }; x = m (as it was: the block's one store is
     * whole and its one read takes a whole number, and m is none where the loop is come to). w = 3; if flag { w = p };
     * the same loop of w; n = w (w was whole before the place the two ways meet, and is not after). u = p; if flag
     * { u = 7; if count(xs) > 1000 { j = 1 } }; y = (7 - u) * 0 (two branches to one place, the store between them;
     * the place begins with a constant).
     * z = (flag ? p : count(xs) + 1) * 0 (the value a place has is the last way's alone to the walk) */
    CASE(), CNT(), K(2), OP(DIV), NS(3), K(0), K(2), LOOP(2), CNT(), K(1000), OP(GT), IF(), NL(2), NS(3), NL(1), NL(3), AT(), GET(), OP(ADD), NS(1), ENDIF(), CLOSE();
    NL(3), P(ST, X, 0);
    K(3), NS(4), FLAG(), IF(), FP(), NS(4), ENDIF();
    K(0), K(2), LOOP(2), CNT(), K(1000), OP(GT), IF(), NL(2), NS(4), NL(1), NL(4), AT(), GET(), OP(ADD), NS(1), ENDIF(), CLOSE(), NL(4), P(ST, N, 0);
    FP(), NS(6), FLAG(), IF(), K(7), NS(6), CNT(), K(1000), OP(GT), IF(), PI(1), P(ST, JV, 0), ENDIF(), ENDIF(), HIGH(7, Y, NL(6));
    FLAG(), IF(), FP(), ELSE(), CNT(), K(1), OP(ADD), ENDIF(), K(0), OP(MUL), P(ST, Z, 0);
    /* 26 locals after loops and at their beginning. A loop's number after a loop of no round is what it was
     * (stored before, so that the place of its last store is one the walk wrote): k7 = 3;
     * for k7 in 5 .. min(p, 9) { s = s + 1 }; x = (k7 - 5) * 0. And a local its block stores: m = 2;
     * for k in 0 .. min(p, 3) { m = 7 }; n = (m - 7) * 0. A loop's number whose low bound is not known, held before:
     * k8 = 3; for k8 in min(p, 1) .. 2 { y = (k8 - 3) * 0 }. An inner loop's number read in the outer block before it:
     * j9 = 3; for a in 0 .. 2 { z = (j9 - 3) * 0; for j9 in 0 .. 2 { s = s + 1 } } */
    CASE(), K(3), NS(7), K(5), FP(), K(9), OP(MIN), LOOP(7), NL(1), K(1), OP(ADD), NS(1), CLOSE(), LOW(5, X, NL(7));
    K(2), NS(3), K(0), FP(), K(3), OP(MIN), LOOP(2), K(7), NS(3), CLOSE(), LOW(7, N, NL(3));
    K(3), NS(8), FP(), K(1), OP(MIN), K(2), LOOP(8), LOW(3, Y, NL(8)), CLOSE();
    K(3), NS(9), K(0), K(2), LOOP(2), LOW(3, Z, NL(9)), K(0), K(2), LOOP(9), NL(1), K(1), OP(ADD), NS(1), CLOSE(), CLOSE();
    /* 27 loops the runtime goes round within a loop whose work the code counts in a register: 44 loops one in another
     * (the places of the inner ones lie past what the code's stencils reach), each of one round but the outermost, of
     * two (a loop of one round counts its work on the app's count), and the innermost, of three: { y = y + 1 }; n = y */
    CASE(), K(0), NS(4);
    for (unsigned t = 0; t < 44; ++t) K(0), K(t == 43 ? 3 : t ? 1 : 2), LOOP(10 + t);
    NL(4), K(1), OP(ADD), NS(4);
    for (unsigned t = 0; t < 44; ++t) CLOSE();
    NL(4), P(ST, N, 0);
    /* 28 more places. Two branches to one place, the store between them, with a bounded value under them (the walk
     * has something of the stack at each branch): u = p; c = count(xs); if flag { u = 7; if c > 1000 { j = 1 } };
     * n = c * ((u - 7) * 0). A local whole on the way walked last and none on the other, kept through a loop after:
     * w = p; if flag { w = 7 }; for k in 0 .. 2 { if count(xs) > 1000 { w = k; s = s + xs[w] } }; x = w. A branch
     * straight to a LOOP, over a store: v = p; the bounds 0 and 5; if flag { v = 7 }; LOOP { z = (v - 7) * 0 }. A
     * local stored twice on one way, bounded and then not: t = 3; t = p; for k in 0 .. min(t, 9) { y = (2 - k) * 0 } */
    CASE(), FP(), NS(6), CNT(), FLAG(), IF(), K(7), NS(6), CNT(), K(1000), OP(GT), IF(), PI(1), P(ST, JV, 0), ENDIF(), ENDIF();
    NL(6), K(7), OP(SUB), K(0), OP(MUL), OP(MUL), P(ST, N, 0);
    K(0), NS(1), FP(), NS(4), FLAG(), IF(), K(7), NS(4), ENDIF();
    K(0), K(2), LOOP(2), CNT(), K(1000), OP(GT), IF(), NL(2), NS(4), NL(1), NL(4), AT(), GET(), OP(ADD), NS(1), ENDIF(), CLOSE(), NL(4), P(ST, X, 0);
    FP(), NS(7), K(0), K(5), FLAG(), IF(), K(7), NS(7), ENDIF(), LOOP(2), LOW(7, Z, NL(7)), CLOSE();
    K(3), NS(8), FP(), NS(8), K(0), NL(8), K(9), OP(MIN), LOOP(2), HIGH(2, Y, NL(2)), CLOSE();
    /* 29 calls from a loop's rounds of functions left from within their loops (the rounds left are the caller's
     * again): for k in 0 .. 4 { s = s + deep(k + count(xs)) + first(k) }; i = int(s). A loop in a loop left by its
     * BREAK: for a in 0 .. 3 { for b in 0 .. count(xs) { if xs[b] > p { break }; t = t + 1 } }; j = int(t). And a
     * call whose body has no room where it stands (62 values under its argument, and its body three high), in a loop
     * whose work the code counts in a register: y = 0; for k in 0 .. 3 { y = inc(y) }; n = y. And a LOOP a branch
     * goes to, whose bounds the way walked last put on the stack: the bounds p and 5; if flag { x = p + 5; the
     * bounds count(xs) and 5 }; LOOP { if k < 0 { z = (k - 0) * 0 } } (the loop's number is p's on the other way) */
    CASE(), K(0), NS(1), K(0), K(4), LOOP(2), NL(1), NL(2), CNT(), OP(ADD), P(CALL, WN_DEEP, 0), OP(ADD), NL(2), P(CALL, WN_FIRST, 0), OP(ADD), NS(1), CLOSE();
    NL(1), P(IFROM, 0, 0), P(ST, IV, 0);
    K(0), NS(3), K(0), K(3), LOOP(2), K(0), CNT(), LOOP(4), NL(4), AT(), GET(), FP(), OP(GT), IF(), OP(BREAK), ENDIF(), NL(3), K(1), OP(ADD), NS(3), CLOSE(), CLOSE();
    NL(3), P(IFROM, 0, 0), P(ST, JV, 0);
    K(0), NS(6), K(0), K(3), LOOP(2);
    for (unsigned t = 0; t < 62; ++t) K(1);
    NL(6), P(CALL, WN_INC, 0), P(SLIDE, 62, 0), NS(6), CLOSE(), NL(6), P(ST, N, 0);
    FP(), K(5), FLAG(), IF(), OP(ADD), P(ST, X, 0), CNT(), K(5), ENDIF(), LOOP(2), NL(2), K(0), OP(LT), IF(), LOW(0, Z, NL(2)), ENDIF(), CLOSE();
    /* 30 locals in loops in loops. One a block stores after a loop within that would keep it: m = 3; for a in 0 .. 2
     * { for b in 0 .. 2 { if count(xs) > 1000 { m = b; s = s + xs[m] } }; z = m; m = 0.5 } (0.5 in the second round).
     * One read as the bound of a loop within before the block stores it: w = 2; for a in 0 .. 3 { for b in 0 .. w
     * { n = (1 - b) * 0 }; w = 7 }. One a walk's block stores, after the walk: v = 2; for row in xs { v = 7 };
     * x = (v - 7) * 0. One a loop of no round would have made whole, kept through the next loop: u = p;
     * for k in 0 .. min(count(xs), 1) { u = 7 }; for k in 0 .. 2 { if count(xs) > 1000 { u = k; s = s + xs[u] } }; y = u */
    CASE(), K(0), NS(1), K(3), NS(6), K(0), K(2), LOOP(2), K(0), K(2), LOOP(4);
    CNT(), K(1000), OP(GT), IF(), NL(4), NS(6), NL(1), NL(6), AT(), GET(), OP(ADD), NS(1), ENDIF(), CLOSE(), NL(6), P(ST, Z, 0), K(0.5), NS(6), CLOSE();
    K(2), NS(7), K(0), K(3), LOOP(2), K(0), NL(7), LOOP(4), HIGH(1, N, NL(4)), CLOSE(), K(7), NS(7), CLOSE();
    K(2), NS(8), (opened[depth++] = count, P(PURE_OP_EACH, WALKING(LIST, 0), 0)), K(7), NS(8), CLOSE(), LOW(7, X, NL(8));
    FP(), NS(9), K(0), CNT(), K(1), OP(MIN), LOOP(2), K(7), NS(9), CLOSE();
    K(0), K(2), LOOP(2), CNT(), K(1000), OP(GT), IF(), NL(2), NS(9), NL(1), NL(9), AT(), GET(), OP(ADD), NS(1), ENDIF(), CLOSE(), NL(9), P(ST, Y, 0);
    /* 31 a value moved down over a count (nothing is held of it, whatever was of the count): x = p moved down * 0.
     * A whole value under a buffer's read: for k in 0 .. min(count(xs), 4) { s = s + ((k + 3) * 2 + xs[k]) }; y = s.
     * Items written with whole values: for k in 0 .. count(xs) { xs[k] = k + 7 }; n = xs[count(xs) - 1] */
    CASE(), CNT(), FP(), P(SLIDE, 1, 0), K(0), OP(MUL), P(ST, X, 0);
    K(0), NS(1), K(0), CNT(), K(4), OP(MIN), LOOP(2), NL(1), NL(2), K(3), OP(ADD), K(2), OP(MUL), NL(2), AT(), GET(), OP(ADD), OP(ADD), NS(1), CLOSE(), NL(1), P(ST, Y, 0);
    K(0), CNT(), LOOP(2), NL(2), AT(), NL(2), K(7), OP(ADD), SET(), CLOSE(), CNT(), K(1), OP(SUB), AT(), GET(), P(ST, N, 0);
    /* 32 a text's bytes counted (whole, and added as an integer): x = text_bytes(text(count(xs) + 10)) + count(xs). A
     * count moved down over a constant and then taken whole: i = int(count(xs) moved down + 1). A loop from a quotient
     * as it is (whole to the loop that opens, not to the walk) and one to such a quotient, a sum whole in each:
     * for k in (count(xs) + count(xs)) / 2 .. count(xs) + 2 { y = k + 1 }; for k in 0 .. (count(xs) + count(xs)) / 2
     * { z = k + 1 }. An i64's loop from 0: for k in 0 .. 3 { j = k }. A walk in a count's loop, its block the code's
     * own: for a in 0 .. 2 { for row in xs { t = t + 1 } }; n = t */
    CASE(), CNT(), K(10), OP(ADD), P(NTX, 0, 0), OP(TEXT_BYTES), CNT(), OP(ADD), P(ST, X, 0);
    K(99), CNT(), P(SLIDE, 1, 0), K(1), OP(ADD), P(IFROM, 0, 0), P(ST, IV, 0);
    CNT(), CNT(), OP(ADD), K(2), OP(DIV), CNT(), K(2), OP(ADD), LOOP(2), NL(2), K(1), OP(ADD), P(ST, Y, 0), CLOSE();
    K(0), CNT(), CNT(), OP(ADD), K(2), OP(DIV), LOOP(2), NL(2), K(1), OP(ADD), P(ST, Z, 0), CLOSE();
    PI(0), PI(3), (opened[depth++] = count, P(PURE_OP_LOOP, 11 | PURE_LOOP_INTEGER, 0)), P(PURE_OP_LOCAL_LOAD, 11 | 3u << 8, 0), P(ST, JV, 0), CLOSE();
    K(0), NS(3), K(0), K(2), LOOP(2), (opened[depth++] = count, P(PURE_OP_EACH, WALKING(LIST, 0), 0)), NL(3), K(1), OP(ADD), NS(3), CLOSE(), CLOSE(), NL(3), P(ST, N, 0);
    /* 33 a whole value gone to its slot around a step, then written as an item (its 8 bytes read back are the
     * number's): for k in 0 .. count(xs) { xs[k] = k + 7, with t = number(text(k)) between the value and the write };
     * y = sum of xs. A function written in where its call stands, given a whole value: for k in 0 .. 3 { u = inc(k + 1) };
     * x = inc(count(xs) + 1) + u. A local whole where the loop is come to, read as a whole number in its block after
     * a whole store, and then stored a number: m = 2; for k in 0 .. min(count(xs), 3) { m = k; v = v + xs[m]; m = p };
     * n = m; j = int(v). Three values a place has from two ways, numbers from the way walked first and whole from the
     * other: z = flag ? p + (p + p) : (count(xs) + 1) + ((count(xs) + 2) + (count(xs) + 3)). An item written at the
     * position that was the last before the list lost its last item, where p is 299: q = index(count(xs) - 1);
     * xs.remove(last); xs[q] = 3 (no item is there). And a function's own code that takes of the event's arena,
     * called from a loop's rounds: for k in 0 .. 700 { s = s + tx(k) }; i = int(s) */
    CASE(), K(0), CNT(), LOOP(2), NL(2), AT(), NL(2), K(7), OP(ADD), NL(2), P(NTX, 0, 0), OP(NUM_PARSE), NS(4), SET(), CLOSE();
    K(0), NS(1), K(0), CNT(), LOOP(2), NL(1), NL(2), AT(), GET(), OP(ADD), NS(1), CLOSE(), NL(1), P(ST, Y, 0);
    K(0), NS(6), K(0), K(3), LOOP(2), NL(2), K(1), OP(ADD), P(CALL, WN_INC, 0), NS(6), CLOSE(), CNT(), K(1), OP(ADD), P(CALL, WN_INC, 0), NL(6), OP(ADD), P(ST, X, 0);
    K(2), NS(3), K(0), NS(7), K(0), CNT(), K(3), OP(MIN), LOOP(2), NL(2), NS(3), NL(7), NL(3), AT(), GET(), OP(ADD), NS(7), FP(), NS(3), CLOSE();
    NL(3), P(ST, N, 0), NL(7), P(IFROM, 0, 0), P(ST, JV, 0);
    FLAG(), IF(), FP(), FP(), FP(), ELSE(), CNT(), K(1), OP(ADD), CNT(), K(2), OP(ADD), CNT(), K(3), OP(ADD), ENDIF(), OP(ADD), OP(ADD), P(ST, Z, 0);
    WHEN(299), CNT(), K(1), OP(SUB), AT(), CNT(), K(1), OP(SUB), AT(), P(LR, LIST, 0), K(3), SET(), ENDIF();
    K(0), NS(1), K(0), K(700), LOOP(2), NL(1), NL(2), P(CALL, WN_TX, 0), OP(ADD), NS(1), CLOSE(), NL(1), P(IFROM, 0, 0), P(ST, IV, 0);
    /* 34 a whole result where the place two ways meet has a number in a register, in a loop that keeps ten locals as
     * integers: the registers lent to those reach down to x4, and the place has its number in d4, four numbers lying
     * under it; the result is made in an i64's register that holds nothing, not in x4, which is a local's (a8's).
     * a0 .. a8 = 0; for k in 0 .. min(count(xs), 3) { v = p + (p + (p + (p + (flag ? p : k + a0))));
     * s = s + xs[k + a0 + a1 + .. + a8] }; z = v; n = s */
    CASE(), K(0), NS(1), K(0), NS(3);
    for (unsigned t = 0; t < 9; ++t) K(0), NS(10 + t);
    K(0), CNT(), K(3), OP(MIN), LOOP(2);
    FP(), FP(), FP(), FP(), FLAG(), IF(), FP(), ELSE(), NL(2), NL(10), OP(ADD), ENDIF(), OP(ADD), OP(ADD), OP(ADD), OP(ADD), NS(1);
    NL(3), NL(2);
    for (unsigned t = 0; t < 9; ++t) NL(10 + t), OP(ADD);
    AT(), GET(), OP(ADD), NS(3), CLOSE();
    NL(1), P(ST, Z, 0), NL(3), P(ST, N, 0);
    /* 35 what the way walked last left as constants is not the place's. A store where two ways meet, of a local
     * held before them: w = 1; w = flag ? p : 4; n = (w - 4) * 0 (the way walked last brought the constant 4).
     * And a LOOP a branch goes to, whose bounds the way walked last put on the stack as constants: the bounds p
     * and 4; if flag { x = p + 4; the bounds 0 and 4 }; LOOP { if k < 0 { y = (k - 0) * 0 } } (the loop's number
     * is p's on the other way, under 0 where p is). Before them a loop with nothing in its block: u = p;
     * for u in 0 .. count(xs) { }; z = u (p where the list is empty: no round, and the instruction after the LOOP
     * is the next one all the same) */
    CASE(), FP(), NS(5), K(0), CNT(), LOOP(5), CLOSE(), NL(5), P(ST, Z, 0);
    K(1), NS(3), FLAG(), IF(), FP(), ELSE(), K(4), ENDIF(), NS(3), LOW(4, N, NL(3));
    FP(), K(4), FLAG(), IF(), OP(ADD), P(ST, X, 0), K(0), K(4), ENDIF(), LOOP(2), NL(2), K(0), OP(LT), IF(), LOW(0, Y, NL(2)), ENDIF(), CLOSE();
    handlers[k - 1].length = count - handlers[k - 1].start;
    if (k != WN_CASES || depth || nifs) abort();
#undef HIGH
#undef LOW
#undef WHEN
#undef ABR
#undef CASE
#undef FILL
#undef SUMS
#undef FLAG
#undef FP
#undef HLEN
#undef HELD
#undef SET
#undef GET
#undef AT
#undef CNT
#undef ENDIF
#undef ELSE
#undef IF
#undef CLOSE
#undef LOOP
#undef OP
#undef NS
#undef NL
#undef PI
#undef K
#undef P
    return count;
}

/* An item by a position given as a number, as INDEX_AT and ITEM_GET give it. */
static PureFault whole_numbers_at(const double *xs, size_t count, double position, double *out) {
    if (position != floor(position)) return PURE_FAULT_LIMIT;
    if (position < 0 || position >= (double)count) return PURE_FAULT_NOT_FOUND;
    *out = xs[(size_t)position];
    return PURE_FAULT_NONE;
}

static double whole_numbers_first(double v) {
    for (int k = 0; k < 100; ++k)
        if ((double)(k * k) >= v) return k;
    return -1;
}

static double whole_numbers_tri(double n) {
    double s = 0;
    for (double k = 0; k < n; ++k) s += k;
    return s;
}

/* What a handler of whole_numbers_build leaves, as C says it (w: the states as they were), or its fault. d: the
 * message's bytes. */
static PureFault whole_numbers_wanted(unsigned k, double p, bool flag, const unsigned char *d, size_t length, WholeNumbers *w) {
    static double xs[304];
    size_t c = length;
    const double cn = (double)length;
    double s = 0, v = 0, v2 = 0;
    WholeNumbers o = *w;
    if (length > 300) abort();
    for (size_t at = 0; at < length; ++at) xs[at] = d[at];
#define XS_AT(position, out) do { PureFault fault_ = whole_numbers_at(xs, c, (position), &(out)); if (fault_) return fault_; } while (0)
    switch (k) {
    case 0:
        for (size_t at = 0; at < c; ++at) s += xs[at] * (double)at;
        o.n = s, o.x = cn + 1;
        break;
    case 1:
        for (size_t at = 0; at + 1 < c; ++at) s += (xs[at + 1] - xs[at]) * xs[c - 1 - at];
        o.n = s;
        break;
    case 2:
        for (size_t at = 0; at < c; ++at) s += d[c - 1 - at] * (double)(at + 1);
        o.n = s;
        if (c < 3) return PURE_FAULT_LIMIT;
        o.i = d[c - 3];
        if (!(p >= 0 && p < cn && p == floor(p))) return PURE_FAULT_LIMIT;
        o.j = d[(size_t)p];
        break;
    case 3: XS_AT(cn - 7, o.n); XS_AT(cn * 2 - 39, o.x); break;
    case 4: XS_AT(p, o.n); XS_AT(p + 1, o.x); break;
    case 5: {
        const double m = cn - 1;
        double b = 0;
        for (double at = 0; at < (cn < 6 ? cn : 6); ++at) {
            b = at + 1;
            XS_AT(m - at, v);
            XS_AT(b - 1, v2);
            s = s + v + v2 * b;
        }
        o.n = s, o.x = b + m;
        break;
    }
    case 6: {
        double m = p;
        for (double at = 0; at < 3; ++at) s = s + m, m = at + 1, s = s + m * 2;
        o.n = s, o.x = m;
        break;
    }
    case 7: {
        double m = 2;
        for (double at = 0; at < 4; ++at) {
            m = flag ? p : at;
            XS_AT(m, v);
            s = s + v + at;
        }
        o.n = s, o.x = m;
        break;
    }
    case 8:
        XS_AT(flag ? p : 1, o.n);
        if (flag) o.j = 7;
        XS_AT(cn - 1, o.x);
        break;
    case 9: o.n = -0.0, o.x = -0.0; break;
    case 10: {
        volatile double sum = 9007199254740991.0 + cn;
        volatile double less = -9007199254740991.0 - cn;
        o.n = sum - cn, o.x = 9007199237963775.0, o.y = less + cn;
        break;
    }
    case 11: {
        const double low = cn - 2;
        if (!PURE_LOOP_WHOLE(low, p)) return PURE_FAULT_LIMIT;
        for (double at = low; at < p; ++at) {
            XS_AT(at, v);
            s += v;
        }
        o.n = s;
        break;
    }
    case 12:
        for (size_t at = 0; at < c; ++at) xs[at] = xs[at] * 2 + (double)at;
        for (size_t at = 1; at < c; ++at) xs[at - 1] = 2.5;
        xs[c] = cn + 1, ++c;
        o.n = xs[c - 1] + xs[0];
        break;
    case 13: {
        const double m = cn - 1;
        for (double at = 0; at < (cn < 4 ? cn : 4); ++at) {
            XS_AT(m - at, v);
            s = s + (at + m) + v + (m - at);
        }
        o.n = s;
        break;
    }
    case 14:
        for (size_t a = 0; a < (c < 3 ? c : 3); ++a)
            for (size_t b = a; b < c; ++b) s = s + xs[b] * xs[b - a] + (double)a;
        o.n = s;
        break;
    case 15: {
        double at = 0;
        o.n = whole_numbers_first(p);
        for (size_t r = 0; r < c; ++r) {
            at = (double)r;
            if (xs[r] > p) break;
        }
        o.x = at, o.i = (int64_t)whole_numbers_first(cn);
        break;
    }
    case 16: o.n = 6 * cn + 21, o.x = (cn + 1) + (cn + 2), o.i = (int64_t)((cn + 3) * (cn + 3)), o.j = (int64_t)cn + 4; break;
    case 17:
        for (size_t at = 0; at < c; ++at) {
            const double a = (double)at;
            s = s + xs[at + 1 < c ? at + 1 : at] + ((a + 2) + (flag ? a : a + 1));
        }
        o.n = s;
        break;
    case 18: {
        const double m = flag ? 0.5 : 2;
        double sum = 0, all = 0;
        for (size_t at = 0; at < c; ++at) sum += xs[at] + m, all += xs[at];
        o.n = sum;
        for (double at = 0; at < 3; ++at) {
            XS_AT(at, v);
            s = s + all * at + v;
        }
        o.x = s;
        break;
    }
    case 19: o.n = cn / 2, o.x = cn * 0.5 + cn, o.i = (int64_t)c, o.j = (int64_t)(2 * c), o.y = cn / 2 + 1; break;
    case 20:
        for (double a = 0; a < 3; ++a) {
            for (double b = 0; b < 4; ++b) s += whole_numbers_tri(a + b);
            s += whole_numbers_tri(a);
        }
        o.n = s, o.x = 2;
        break;
    case 21:
        XS_AT(cn - 1, o.n);
        XS_AT(cn / 2, o.x);
        for (size_t at = 0; at < c; ++at) s = s + xs[at % 3] + xs[c / 2];
        o.j = (int64_t)s;
        break;
    case 22: o.n = pure_number_modulo(-3, 3) * 1, o.x = pure_number_floor_quotient(0, -5) * 1; break;
    case 23: {
        const double a = fmax(fmin(cn, 6), 2), b = fmax(fmin(cn, 3), 1), r = 4 - b;
        o.i = 27; /* (after(a) is a + 1 + 7, for a to 3) */
        if (p == 1) o.x = ((a + b) - 4) * 0.0, o.n = (8 - (a + b)) * 0.0;
        if (p == 2) o.x = (a - r) * 0.0, o.n = (4 - (a - r)) * 0.0;
        if (p == 3) o.x = (a * b - 3) * 0.0, o.n = (17 - a * b) * 0.0;
        if (p == 4) o.x = (fmin(a, b + 2) - 3) * 0.0, o.n = (4 - fmin(a, b + 2)) * 0.0;
        if (p == 5) o.x = (fmax(a, b + 2) - 4) * 0.0, o.n = (5 - fmax(a, b + 2)) * 0.0;
        if (p == 6) o.x = (floor(a / r) - 1) * 0.0, o.n = (5 - floor(a / r)) * 0.0;
        if (p == 13) o.x = (fmod(a, b) - 1) * 0.0, o.n = (1 - fmod(a, b)) * 0.0;
        if (p == 19) o.x = o.n = (7 - cn) * 0.0;
        if (p == 20) o.x = o.n = (cn - 1) * 0.0;
        if (p == 21) o.y = -cn * 0.0, o.z = (0 - cn * cn) * 0.0, o.x = 0.0 * (0 - cn);
        break;
    }
    case 24: {
        const double a = fmax(fmin(cn, 6), 2), b = fmax(fmin(cn, 3), 1), r = 4 - b;
        o.y = cn + 1, o.z = (cn - 30) * 0.0;
        if (p == 1) o.x = (a - 3) * 0.0, o.n = (5 - a) * 0.0;
        if (p == 2) o.n = (0 - 1.0) * 0.0; /* (its last round: k is 1) */
        if (p == 3 || p == 6 || p == 13 || p == 19 || p == 20) {
            const double low = p == 6 ? -5 : 0;
            const double high = p == 3 ? a / 4 + a / 4 : p == 6 ? (a - 9) / b : p == 13 ? a / (r - 2) : p == 19 ? fmod(a / 2, 3) + fmod(a / 2, 3) : 6 - a / 4 - a / 4;
            if (high != floor(high)) return PURE_FAULT_LIMIT;
            if (high > low) o.n = ((p == 3 ? 1 : p == 6 ? -3 : p == 13 ? 0 : 3) - (high - 1)) * 0.0;
        }
        if (p == 4) o.x = pure_number_floor_quotient(a - 3, b) * 0.0;
        if (p == 5) {
            if (r == 3) return PURE_FAULT_DIVIDE;
            o.n = pure_number_modulo(a, r - 3) * 0.0;
        }
        break;
    }
    case 25: o.x = cn / 2, o.n = flag ? p : 3, o.y = (7 - (flag ? 7 : p)) * 0.0, o.z = (flag ? p : cn + 1) * 0.0; break;
    case 26: {
        const double high = fmin(p, 9);
        if (high != floor(high)) return PURE_FAULT_LIMIT;
        o.x = ((high > 5 ? high - 1 : 3) - 5) * 0.0;
        o.n = ((fmin(p, 3) > 0 ? 7 : 2) - 7.0) * 0.0;
        o.y = o.z = -0.0;
        break;
    }
    case 27: o.n = 6; break; /* (the innermost loop's three rounds, twice) */
    case 28: {
        const double u = flag ? 7 : p, high = fmin(p, 9);
        o.n = cn * ((u - 7) * 0.0), o.x = u, o.z = (u - 7) * 0.0;
        if (high != floor(high)) return PURE_FAULT_LIMIT;
        if (high >= 1) o.y = (2 - (high - 1)) * 0.0;
        break;
    }
    case 29: {
        size_t lead = 0;
        while (lead < c && !(xs[lead] > p)) ++lead;
        for (double at = 0; at < 4; ++at) s = s + (at + cn <= 8 ? at + cn : 9) + whole_numbers_first(at);
        o.i = (int64_t)s, o.j = (int64_t)(3 * lead), o.n = 3;
        if (flag) o.x = p + 5;
        else if (!PURE_LOOP_WHOLE(p, 5.0)) return PURE_FAULT_LIMIT;
        else if (p < 0) o.z = -0.0;
        break;
    }
    case 30: o.z = 0.5, o.n = -0.0, o.x = ((cn > 0 ? 7 : 2) - 7.0) * 0.0, o.y = cn >= 1 ? 7 : p; break;
    case 31:
        o.x = p * 0.0;
        for (size_t at = 0; at < (c < 4 ? c : 4); ++at) s = s + (((double)at + 3) * 2 + xs[at]);
        o.y = s;
        if (!c) return PURE_FAULT_NOT_FOUND;
        o.n = cn + 6;
        break;
    case 32:
        o.x = (cn + 10 >= 100 ? 3 : 2) + cn, o.i = (int64_t)c + 1, o.y = cn + 2, o.j = 2, o.n = 2 * cn;
        if (c) o.z = cn;
        break;
    case 33: {
        const size_t rounds = c < 3 ? c : 3;
        if (p == 299) return PURE_FAULT_NOT_FOUND;
        for (double at = 0; at < 700; ++at) s += at;
        o.i = (int64_t)s, o.y = cn * (cn - 1) / 2 + 7 * cn, o.x = cn + 6;
        o.n = rounds ? p : 2, o.j = rounds == 3 ? 24 : 0;
        o.z = flag ? p + (p + p) : 3 * cn + 6;
        break;
    }
    case 34: {
        const size_t rounds = c < 3 ? c : 3;
        for (size_t at = 0; at < rounds; ++at) s += xs[at];
        v = 0;
        if (rounds) {
            v = flag ? p : (double)(rounds - 1);
            for (int more = 0; more < 4; ++more) v = p + v;
        }
        o.z = v, o.n = s;
        break;
    }
    default:
        o.n = ((flag ? p : 4.0) - 4.0) * 0.0, o.z = c ? cn - 1 : p;
        if (flag) o.x = p + 4;
        else if (!PURE_LOOP_WHOLE(p, 4.0)) return PURE_FAULT_LIMIT;
        else if (p < 0) o.y = -0.0;
        break;
    }
#undef XS_AT
    *w = o;
    return PURE_FAULT_NONE;
}

static void emitted_whole_numbers(void) {
    enum { N = WN_N, X = WN_X, Y = WN_Y, Z = WN_Z, IV = WN_I, JV = WN_J, LIST = WN_XS, CASES = WN_CASES };
    static const S nums[] = {{"n", 0}, {"x", 0}, {"y", 0}, {"z", 0}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"j", PURE_STATE_I64, 0}, {"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}};
    static const RF fields[] = {{"v", 0, 0}};
    static const R records[] = {{"One", fields, 1}};
    static const F put_fields[] = {{"p", PURE_FIELD_NUMBER}, {"flag", PURE_FIELD_BOOL}, {"data", PURE_FIELD_BYTES}};
    static const double ps[] = {0.0, -0.0, 1, 2, 3, 4, 5, 6, 13, 19, 20, 21, 299, 300, 301, -1, 0.5, 2.5, 1e300, 9007199254740992.0};
    static const unsigned char some[20] = {3, 7, 1, 19, 0, 12, 5, 2, 9, 4, 18, 255, 128, 6, 11, 8, 10, 13, 14, 15};
    static unsigned char long_[300];
    for (unsigned at = 0; at < sizeof(long_); ++at) long_[at] = (unsigned char)(at * 7 + 3);
    const struct { const unsigned char *bytes; size_t length; } datas[] = {{(const unsigned char *)"", 0}, {(const unsigned char *)"abcde", 5}, {some, 20}, {long_, 300}};
    static char names[WN_CASES][8];
    I inputs[WN_CASES];
    for (unsigned k = 0; k < CASES; ++k) snprintf(names[k], sizeof(names[k]), "w%u", k), inputs[k] = (I){names[k], NULL, PURE_KIND_MESSAGE, put_fields, 3};
    static O code[4000];
    H handlers[WN_CASES];
    FN fns[WN_FNS];
    unsigned count = whole_numbers_build(code, handlers, fns, -1, 0);
    CHECK(count <= LEN(code));
    Spec spec = {nums, LEN(nums), inputs, CASES, NULL, 0, handlers, CASES, code, count, NULL, 0, others, LEN(others), NULL, 0, NULL, 0, records, 1, NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, fns, LEN(fns), &module_a) != PURE_OK) { fprintf(stderr, "emitted whole numbers: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, fns, LEN(fns), &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    /* What the verifier noted of the module, where the load notes (it makes code, or the build checks). */
    unsigned noted[4] = {0, 0, 0, 0};
    for (uint32_t pc = 0; module_a.known && pc < module_a.code_count; ++pc) {
        noted[0] += pure_whole(&module_a, pc), noted[1] += pure_whole_taken(&module_a, pc), noted[2] += (unsigned)__builtin_popcountll(pure_whole_before(&module_a, pc));
        if (pure_whole_taken(&module_a, pc)) noted[3] += pc;
    }
    if ((made || module_a.known) && !(noted[0] == WN_NOTED_WHOLE && noted[1] == WN_NOTED_TAKEN && noted[2] == WN_NOTED_BEFORE && noted[3] == WN_NOTED_AT)) {
        fprintf(stderr, "emitted whole numbers: noted %u whole, %u taken as such (their places add up to %u), %u locals before loops\n", noted[0], noted[1], noted[3], noted[2]);
        abort();
    }
#ifdef PURE_STACK_TEST
    const uint64_t held = pure_whole_held, quiet = pure_emit_quiet;
#endif
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    CHECK(module_a.list_buffer[LIST]);
    unsigned passed = 0, faults = 0, plain = 0, read[WN_CASES] = {0}, failed[WN_CASES] = {0}, least = ~0u;
    /* budget 0: no budget, the list held as a buffer; 301: none, and the list not held as one (every item the step's) */
    for (uint64_t budget = 0; budget <= 301; ++budget) {
        const bool whole = budget == 0 || budget == 301;
        pure_app_work(&a, whole ? 0 : budget), pure_app_work(&b, whole ? 0 : budget);
        for (unsigned v = 0; v < 160; v += whole ? 1 : 7) {
            const unsigned which = v % 4, at = v / 4 % 20, turn = v / 80;
            const double p = ps[turn ? (at * 3 + 1) % 20 : at];
            const bool flag = (at + which + turn) & 1;
            const unsigned char *d = datas[which].bytes;
            const size_t length = datas[which].length;
            unsigned char payload[9 + 300];
            put_double(payload, p), payload[8] = flag;
            if (length) memcpy(payload + 9, d, length);
            for (unsigned k = 0; k < CASES; ++k) {
                for (PureApp *app = &a; app; app = app == &a ? &b : NULL) {
                    app->values[N].num = app->values[X].num = app->values[Y].num = app->values[Z].num = 3, app->values[IV].i64 = app->values[JV].i64 = 4;
                    if (app->lists[LIST]) app->lists[LIST]->pinned = budget != 301;
                }
                PureResult ra = pure_app_message(&a, k, (PureSpan){payload, 9 + length});
                PureResult rb = pure_app_message(&b, k, (PureSpan){payload, 9 + length});
                bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown && a.spent == b.spent &&
                            !memcmp(a.values, b.values, WN_STATES * sizeof(*a.values));
                WholeNumbers w = {3, 3, 3, 3, 4, 4};
                const PureFault fault = whole ? whole_numbers_wanted(k, p, flag, d, length, &w) : PURE_FAULT_NONE;
                bool right = !whole || ((fault ? rb != PURE_OK && b.fault == fault : rb == PURE_OK) && !memcmp(&b.values[N].num, &w.n, 8) &&
                                        !memcmp(&b.values[X].num, &w.x, 8) && !memcmp(&b.values[Y].num, &w.y, 8) && !memcmp(&b.values[Z].num, &w.z, 8) &&
                                        b.values[IV].i64 == w.i && b.values[JV].i64 == w.j);
                if (!same || !right) {
                    fprintf(stderr, "emitted whole numbers: case %u, message %u with %llu of work: result %d and %d, fault %d at %u and %d at %u (wanted %d), "
                                    "work %llu and %llu, n %.17g and %.17g (wanted %.17g), x %.17g and %.17g (%.17g), y %.17g and %.17g (%.17g), z %.17g and %.17g (%.17g), "
                                    "i %lld and %lld (%lld), j %lld and %lld (%lld)\n",
                            k, v, (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, (int)fault,
                            (unsigned long long)a.work, (unsigned long long)b.work, a.values[N].num, b.values[N].num, w.n, a.values[X].num, b.values[X].num, w.x,
                            a.values[Y].num, b.values[Y].num, w.y, a.values[Z].num, b.values[Z].num, w.z,
                            (long long)a.values[IV].i64, (long long)b.values[IV].i64, (long long)w.i, (long long)a.values[JV].i64, (long long)b.values[JV].i64,
                            (long long)w.j);
                    abort();
                }
                passed += !whole && ra == PURE_OK, faults += whole && fault, plain += whole, read[k] += !budget && !fault, failed[k] += !budget && fault;
            }
        }
    }
    for (unsigned k = 0; k < CASES; ++k) least = read[k] < least ? read[k] : least; /* (the messages each handler reads through, with no fault) */
    CHECK(passed > 2000 && faults > 400 && least >= 16);
    /* the faults are each handler's own: of those with a position the message may put outside, some messages fault */
    CHECK(failed[2] && failed[3] && failed[4] && failed[7] && failed[8] && failed[11] && failed[18] && failed[21] && failed[33]);
    /* What the code took of the event's arena it gave back as the executor does: the two apps' arenas are as large. */
    if (a.arena.capacity != b.arena.capacity) {
        fprintf(stderr, "emitted whole numbers: the arena of the app that ran the code is %zu bytes, the other's %zu\n", (size_t)a.arena.capacity, (size_t)b.arena.capacity);
        abort();
    }
#ifdef PURE_STACK_TEST
    /* The checking builds hold each whole number noted to its bounds as the executor steps (pure_whole_held), and the
     * emitted code holds each integer to the number its slot has; a loop's round that leaves the arena as it is finds
     * it as the loop began (pure_emit_quiet). */
    CHECK(pure_whole_held - held > 100000);
    if (made) CHECK(pure_emit_quiet - quiet > 10000);
#endif
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    /* What it is for, counted in the code's length: a statement written five times over in a loop's block is four
     * times its words longer; k is the loop's number and m a local the block does not store, each kept as its integer,
     * y one every store leaves whole, s a number. `y = k + m` and `y = m - k` are a word, the integers' sum and
     * difference made in y's register with no test (the bounds say it is whole and under 2^53); `y = k * 3` is two, the
     * constant and the product. `s = s + xs[k]` is 41, of which 13 lie where they run, the list's cells held through the
     * block (its own code makes no list shorter or another's: the cells' address is a register's, read where the
     * block is come to and after each step): the position 5 (a branch over its check where the held address says the list has the
     * nine items the loop's bounds ask, and the check, 4: no test that it is whole, and no integer made of it), the
     * read 2 (the branch where no cells are held, the load), the sum with its test that it is finite 6; the rest
     * lies out of the way, the read's step and two faults' exits. With `k + 1` for k a word more. `xs[k] = 2.5` is 34,
     * of which 12 lie where they run: the position 5, the constant, the branch, the store, and the list's version
     * moved on, 4. `s = s + k` is 10: the number made of the integer (a word),
     * the sum with its test 6, its exit 3; so a local read as a number more often than as a whole number is kept as a
     * number. `y = min(k, m)` is 23: the two numbers made, a number's least, and the integer made of that for y (the
     * least of two integers is not built). `s = s + num(h[k + 1])` is 46. `y = len(h) - k` is 2, the length as it lies
     * and the difference; `y = count(xs) - k` 3, the list, its count and the difference; `y = (k + m) + (k + m)` by a
     * copy 3 and `y = k + m` moved down over m 2 (a copy and a value moved are integers as what they are of). And
     * before the loop, where no local is a register's, `u = m + 1` is 5: m's 8 bytes read and the integer made of
     * them, 1 added, the number made and stored. The checking builds hold each integer made of a number to that
     * number, and note the stack around a step. */
#ifdef PURE_STACK_TEST
    static const unsigned statements[WN_STATEMENTS] = {122, 123, 1, 2, 1, 115, 10, 31, 46, 2, 3, 3, 2, 13};
#else
    static const unsigned statements[WN_STATEMENTS] = {41, 42, 1, 2, 1, 34, 10, 23, 46, 2, 3, 3, 2, 5};
#endif
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    unsigned words[WN_STATEMENTS] = {0};
    bool as_said = true;
    for (int f = 0; made && f < WN_STATEMENTS; ++f) {
        size_t bytes[2];
        H one[1];
        for (unsigned times = 1; times <= 5; times += 4) {
            Spec lengths = spec;
            lengths.no = whole_numbers_build(code, one, fns, f, times), lengths.h = one, lengths.nh = 1;
            if (load_functions(lengths, fns, LEN(fns), &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted whole numbers: statement %d: %s\n", f, error); abort(); }
            bytes[times > 1] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        words[f] = (unsigned)((bytes[1] - bytes[0]) / 16);
        as_said = as_said && (bytes[1] - bytes[0]) % 16 == 0 && words[f] == statements[f];
    }
    if (made && !as_said) {
        fprintf(stderr, "emitted whole numbers: the statements are");
        for (int f = 0; f < WN_STATEMENTS; ++f) fprintf(stderr, " %u", words[f]);
        fprintf(stderr, " words of code a time\n");
        abort();
    }
    /* And `s = s + k` eight times and nine times over, where k is read as a number more often than as a whole number
     * (six times, whatever the statement): k is kept as a number, and one statement more is the sum alone, with no
     * number made of an integer. */
    if (made) {
        size_t bytes[2];
        H one[1];
        for (unsigned times = 8; times <= 9; ++times) {
            Spec lengths = spec;
            lengths.no = whole_numbers_build(code, one, fns, 6, times), lengths.h = one, lengths.nh = 1;
            if (load_functions(lengths, fns, LEN(fns), &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted whole numbers: statement 6, %u times: %s\n", times, error); abort(); }
            bytes[times - 8] = (size_t)((const unsigned char *)module_a.jit->sites - module_a.jit->memory);
            pure_module_release(&module_a);
        }
        if (bytes[1] - bytes[0] != 4 * WN_MORE) {
            fprintf(stderr, "emitted whole numbers: `s = s + k` a ninth time is %zu words of code\n", (bytes[1] - bytes[0]) / 4);
            abort();
        }
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_whole_numbers\":{\"cases\":%u,\"events\":%u,\"faults\":%u,\"least\":%u,\"passed\":%u}}\n", (unsigned)CASES, plain, faults, least, passed);
}

/* ---- A typed buffer's cells held through a loop's block (the emitter's Kept: its lists). Each handler fills four
 * lists from the message's bytes (xs: each byte as a number; ys: three times each as an i64; bs: whether each is
 * under 100; zs: each and a half), then reads and writes them in loops, on the emitted code and on the executor
 * alone: the same result, fault and its place, work, growth, what is spent, the states and how far each list's
 * version moved, and the answer C computes; under no budget, under every work budget, and with the lists not held as
 * buffers (unpinned by hand: every item is then the step's). What the handlers are for:
 *   0  positions a loop's constant bounds give, of a list with as many items, more, and fewer (the fault is the
 *      INDEX_AT's, at the round whose position the list does not have)
 *   1  two lists in one block, one of i64s, read and written; 2 three lists, of which the block holds the first two
 *   3  a list of bools, read for a branch and written; 4 positions to the list's count, which nothing bounds below it
 *   5  steps in the block between the uses (a number's text made and read again); 6 a remainder of two numbers, whose
 *      step is left to be written where they are not whole, and its fault by 0
 *   7  a block that takes the list's last item off between a position and its use; 9 one that binds another list to
 *      the name it reads by: in neither is anything held; 8 a block that puts an item each round and reads and writes
 *      another: held, the cells read again where an item's step moved them
 *   10 a block with more steps than its one item saves; 11 positions past the list's end that a condition keeps
 *      from use: no fault, whatever the list has; 12 a position bounded from below 0
 *   13 a function written in where it is called, between a position and its use
 *   14 positions to 4094, the most a block may ask a list to have, and in the same block to 4095, which it does not
 *      ask: the list has 4,095 items where the message has none, and the last position's check is not gone over
 *   15 a position the verifier does not know whole; 16 one item and two steps, 17 one item, bounded from below 0, and
 *      one step: less saved than the steps' reading of the cells again costs; 18 a list that is no typed buffer: in
 *      none of the four is anything held
 *   19 a read two ways come to, each with a position of its own: neither position's check is the read's to make
 *   20 a block that keeps no local in a register and holds a list; 21 thirteen i64s on the stack at once in a block
 *      that holds a list: more than the registers left to values (the cells' register is no value's: the last of
 *      the thirteen are no zeros, so that one lying in that register is taken for an address, not for "no cells")
 *   22 two lists of different counts in one block, the first read and written, with fewer items than the block asks:
 *      its positions are held to its count, the other's go over their checks
 *   23 an index made before an item is put and one made before a remainder is taken, each used after: an index that
 *      is an integer in its register through code of the block's own, and through a step left to be written (the
 *      item's where its column has no room, the remainder's where its pair is not whole), which reads the cells again
 * The first handler has a loop of no round before the rest, which holds a list and has a step left to be written: the
 * module's first block with a reading of its own, which is no other block's.
 * The checking builds count the uses of cells held and the checks gone over (pure_emit_held): each event's count is
 * held to what C says the handler makes of the message, and is none where the lists are not held as buffers. And each
 * handler's code is counted in words, alone in a module: which lists a block holds, and what it places for them, is
 * another count. */
enum { HD_N, HD_X, HD_I, HD_J, HD_XS, HD_YS, HD_BS, HD_ZS, HD_R, HD_WS, HD_STATES = 4, HD_CASES = 24, HD_P = 0, HD_Q, HD_FLAG, HD_D, HD_MOST = 300, HD_MORE = 4095 };
enum { HD_NOTED = 48, HD_NOTED_SUM = 50339971 };
#define HD_ANY UINT64_MAX /* (a count C does not say: it is as the list's column had room) */ /* the INDEX_ATs whose position the verifier bounded from 0, and their mosts added up */
static unsigned held_build(O *code, H *handlers, FN *fns) {
    enum { N = HD_N, X = HD_X, IV = HD_I, XS_ = HD_XS, YS_ = HD_YS, BS_ = HD_BS, ZS_ = HD_ZS, R_ = HD_R, WS_ = HD_WS };
    unsigned count = 0, depth = 0, opened[4], nifs = 0, ifs[4], k = 0;
#define P(...) (code[count++] = (O){__VA_ARGS__})
#define K(v) P(C, 0, (v))
#define NL(slot) P(PURE_OP_LOCAL_LOAD, (slot), 0)
#define NS(slot) P(PURE_OP_LOCAL_STORE, (slot), 0)
#define OP(name) P(PURE_OP_##name, 0, 0)
#define LOOP(slot) (opened[depth++] = count, P(PURE_OP_LOOP, (slot), 0))
#define CLOSE() (--depth, code[opened[depth]].arg |= (count - opened[depth] - 1) << 16)
#define IF() (ifs[nifs++] = count, P(JZ, 0, 0))
#define ENDIF() (--nifs, code[ifs[nifs]].arg = count)
#define CNT(list) P(LC, (list), 0)
#define AT(list) P(XAT, (list), 0)
#define GET(list) P(IG, ITEM((list), 0), 0)
#define SET(list) P(IS, ITEM((list), 0), 0)
#define BYTES() P(HLD, 0, 0)
#define BYTE() (BYTES(), NL(0), P(BAT, 0, 0))
#define SUM(...) (NL(1), __VA_ARGS__, OP(ADD), NS(1)) /* s = s + ... */
#define OVER(from, to) (K(0), NS(1), K(from), K(to), LOOP(2)) /* s = 0; for k in from .. to */
#define DONE() (CLOSE(), NL(1), P(ST, N, 0)) /* n = s */
#define TEXTED() (NL(2), P(NTX, 0, 0), OP(NUM_PARSE)) /* number(text(k)) */
    /* inc(v): v + 1 (of scalars: its body is written in where its call stands) */
    fns[0] = (FN){count, 0, 1, 1, {0}, {0}};
    NS(0), NL(0), K(1), OP(ADD), P(RET, 0, 0);
    fns[0].length = count;
    /* h = m.data; for k in 0 .. len(h) { xs.append(num(h[k])); ys.append(h[k] * 3); bs.append(h[k] < 100); zs.append(num(h[k]) + 0.5) } */
#define CASE() (k ? (void)(handlers[k - 1].length = count - handlers[k - 1].start) : (void)0, handlers[k].event = 2 * k + 1, handlers[k++].start = count, \
                (k == 1 ? (void)(K(0), K(0), LOOP(3), NL(3), AT(XS_), GET(XS_), NS(4), CLOSE()) : (void)0), /* (for j in 0 .. 0 { t = xs[j] }) */ \
                P(FIELD, HD_D, 0), P(HST, 0, 0), K(0), BYTES(), P(LEN_, 0, 0), LOOP(0), BYTE(), P(NFROM, 0, 0), P(LA, XS_, 0), \
                BYTE(), (code[count++] = IC(3)), P(IMUL, 0, 0), P(LA, YS_, 0), BYTE(), (code[count++] = IC(100)), P(ICMP, PURE_LESS, 0), P(LA, BS_, 0), \
                BYTE(), P(NFROM, 0, 0), K(0.5), OP(ADD), P(LA, ZS_, 0), CLOSE())
    /* 0 for k in 0 .. 8 { s = s + xs[k] } */
    CASE(), OVER(0, 8), SUM(NL(2), AT(XS_), GET(XS_)), DONE();
    /* 1 for k in 0 .. 6 { s = s + xs[k] * num(ys[k]); ys[k] = ys[k] + i64(k) }; i = ys[5] */
    CASE(), OVER(0, 6), SUM(NL(2), AT(XS_), GET(XS_), NL(2), AT(YS_), GET(YS_), P(NFROM, 0, 0), OP(MUL));
    NL(2), AT(YS_), NL(2), AT(YS_), GET(YS_), NL(2), P(IFROM, 0, 0), P(IADD, 0, 0), SET(YS_), DONE(), K(5), AT(YS_), GET(YS_), P(ST, IV, 0);
    /* 2 for k in 0 .. 4 { zs[k] = xs[k] + num(ys[k]) }; for k in 0 .. 4 { s = s + zs[k] } */
    CASE(), K(0), K(4), LOOP(2), NL(2), AT(ZS_), NL(2), AT(XS_), GET(XS_), NL(2), AT(YS_), GET(YS_), P(NFROM, 0, 0), OP(ADD), SET(ZS_), CLOSE();
    OVER(0, 4), SUM(NL(2), AT(ZS_), GET(ZS_)), DONE();
    /* 3 for k in 0 .. 5 { if bs[k] { s = s + 1 }; bs[k] = not bs[k] }; for k in 0 .. 5 { if bs[k] { s = s + 10 } } */
    CASE(), OVER(0, 5), NL(2), AT(BS_), GET(BS_), IF(), SUM(K(1)), ENDIF(), NL(2), AT(BS_), NL(2), AT(BS_), GET(BS_), OP(NOT), SET(BS_), CLOSE();
    K(0), K(5), LOOP(2), NL(2), AT(BS_), GET(BS_), IF(), SUM(K(10)), ENDIF(), DONE();
    /* 4 for k in 0 .. count(xs) { xs[k] = xs[k] * 2 + k }; for k in 0 .. count(xs) { s = s + xs[k] }; x = count(xs) */
    CASE(), K(0), CNT(XS_), LOOP(2), NL(2), AT(XS_), NL(2), AT(XS_), GET(XS_), K(2), OP(MUL), NL(2), OP(ADD), SET(XS_), CLOSE();
    K(0), NS(1), K(0), CNT(XS_), LOOP(2), SUM(NL(2), AT(XS_), GET(XS_)), DONE(), CNT(XS_), P(ST, X, 0);
    /* 5 for k in 0 .. 5 { s = s + xs[k]; s = s + number(text(k)); s = s + xs[k] } */
    CASE(), OVER(0, 5), SUM(NL(2), AT(XS_), GET(XS_)), SUM(TEXTED()), SUM(NL(2), AT(XS_), GET(XS_)), DONE();
    /* 6 for k in 0 .. 5 { s = s + p mod q + xs[k] } */
    CASE(), OVER(0, 5), SUM(P(FIELD, HD_P, 0), P(FIELD, HD_Q, 0), OP(MOD)), SUM(NL(2), AT(XS_), GET(XS_)), DONE();
    /* 7 for k in 0 .. 3 { s = s + (the item at xs's last position, read after xs lost its last item) } */
    CASE(), OVER(0, 3), NL(1), CNT(XS_), K(1), OP(SUB), AT(XS_), P(XE, XS_, 0), P(LR, XS_, 0), GET(XS_), OP(ADD), NS(1), DONE();
    /* 8 for k in 0 .. 40 { xs.append(1); xs[0] = xs[0] + 1; s = s + xs[0] }; x = xs[0] */
    CASE(), OVER(0, 40), K(1), P(LA, XS_, 0), K(0), AT(XS_), K(0), AT(XS_), GET(XS_), K(1), OP(ADD), SET(XS_), SUM(K(0), AT(XS_), GET(XS_)), DONE();
    K(0), AT(XS_), GET(XS_), P(ST, X, 0);
    /* 9 r = zs; for k in 0 .. 3 { r = xs; s = s + r[k] } */
    CASE(), P(LV, ZS_, 0), P(BIND, R_, 0), OVER(0, 3), P(LV, XS_, 0), P(BIND, R_, 0), SUM(NL(2), AT(R_), GET(R_)), DONE();
    /* 10 for k in 0 .. 3 { s = s + xs[k] + number(text(k)) + number(text(k)) } */
    CASE(), OVER(0, 3), SUM(NL(2), AT(XS_), GET(XS_)), SUM(TEXTED()), SUM(TEXTED()), DONE();
    /* 11 for k in 0 .. 12 { if k < count(xs) { s = s + xs[k] } } */
    CASE(), OVER(0, 12), NL(2), CNT(XS_), OP(LT), IF(), SUM(NL(2), AT(XS_), GET(XS_)), ENDIF(), DONE();
    /* 12 for k in -1 .. 4 { s = s + xs[k] } */
    CASE(), OVER(-1, 4), SUM(NL(2), AT(XS_), GET(XS_)), DONE();
    /* 13 for k in 0 .. 5 { s = s + inc(xs[k]); xs[k] = inc(xs[k]) } */
    CASE(), OVER(0, 5), SUM(NL(2), AT(XS_), GET(XS_), P(CALL, 0, 0)), NL(2), AT(XS_), NL(2), AT(XS_), GET(XS_), P(CALL, 0, 0), SET(XS_), DONE();
    /* 14 for k in 0 .. 4095 { xs.append(k) }; for k in 4090 .. 4095 { s = s + xs[k]; s = s + xs[k + 1] } */
    CASE(), K(0), K(HD_MORE), LOOP(2), NL(2), P(LA, XS_, 0), CLOSE();
    OVER(HD_MORE - 5, HD_MORE), SUM(NL(2), AT(XS_), GET(XS_)), SUM(NL(2), K(1), OP(ADD), AT(XS_), GET(XS_)), DONE();
    /* 15 for k in 0 .. 8 { s = s + xs[k + (p - p)] } */
    CASE(), OVER(0, 8), SUM(NL(2), P(FIELD, HD_P, 0), P(FIELD, HD_P, 0), OP(SUB), OP(ADD), AT(XS_), GET(XS_)), DONE();
    /* 16 for k in 0 .. 3 { s = s + xs[k]; s = s + number(text(k)) } */
    CASE(), OVER(0, 3), SUM(NL(2), AT(XS_), GET(XS_)), SUM(TEXTED()), DONE();
    /* 17 for k in 0 .. 3 { s = s + xs[count(xs) - 1 - k]; s = s + (xs's last item) } */
    CASE(), OVER(0, 3), SUM(CNT(XS_), K(1), OP(SUB), NL(2), OP(SUB), AT(XS_), GET(XS_)), SUM(P(XE, XS_, 0), GET(XS_)), DONE();
    /* 18 if count(ws) < 2 { ws.append(1); ws.append(2) }; for k in 0 .. 2 { s = s + (the position of ws's item k) }: ws is a state's list */
    CASE(), CNT(WS_), K(2), OP(LT), IF(), K(1), P(LA, WS_, 0), K(2), P(LA, WS_, 0), ENDIF(), OVER(0, 2), SUM(NL(2), AT(WS_), P(XN, WS_, 0)), DONE();
    /* 19 for k in 0 .. 8 { s = s + xs[flag ? k : k + 4] }: the position made on each way, the read where they meet */
    CASE(), OVER(0, 8), NL(1), P(FIELD, HD_FLAG, 0), IF(), NL(2), AT(XS_), P(JMP, 0, 0), code[ifs[nifs - 1]].arg = count, ifs[nifs - 1] = count - 1;
    NL(2), K(4), OP(ADD), AT(XS_), ENDIF(), GET(XS_), OP(ADD), NS(1), DONE();
    /* 20 for k in 0 .. 3 { xs[0] = xs[0] + (the position of xs's last item) }; n = xs[0] */
    CASE(), K(0), K(3), LOOP(2), K(0), AT(XS_), K(0), AT(XS_), GET(XS_), P(XE, XS_, 0), P(XN, XS_, 0), OP(ADD), SET(XS_), CLOSE();
    K(0), AT(XS_), GET(XS_), P(ST, N, 0);
    /* 21 a = i; for k in 0 .. 2 { s = s + num(a / 13 + a / 12 + ... + a / 1) + xs[k] } */
    CASE(), P(L, HD_I, 0), P(PURE_OP_LOCAL_STORE, I64_LOCAL(3), 0), OVER(0, 2), NL(1);
    for (int j = 13; j >= 1; --j) P(PURE_OP_LOCAL_LOAD, I64_LOCAL(3), 0), (code[count++] = IC(j)), P(IDIV, 0, 0);
    for (int j = 1; j < 13; ++j) P(IADD, 0, 0);
    P(NFROM, 0, 0), OP(ADD), NL(2), AT(XS_), GET(XS_), OP(ADD), NS(1), DONE();
    /* 22 zs less its last two items; for k in 0 .. 4 { zs[k] = zs[k] + xs[k] }; for k in 0 .. 4 { s = s + zs[k] } */
    CASE(), P(XE, ZS_, 0), P(LR, ZS_, 0), P(XE, ZS_, 0), P(LR, ZS_, 0);
    K(0), K(4), LOOP(2), NL(2), AT(ZS_), NL(2), AT(ZS_), GET(ZS_), NL(2), AT(XS_), GET(XS_), OP(ADD), SET(ZS_), CLOSE();
    OVER(0, 4), SUM(NL(2), AT(ZS_), GET(ZS_)), DONE();
    /* 23 for k in 0 .. 3 { s = s + (xs[k], its index made before xs.append(k)); xs[k] = p mod q (its index made before the remainder) }; x = xs[0] */
    CASE(), OVER(0, 3), NL(1), NL(2), AT(XS_), NL(2), P(LA, XS_, 0), GET(XS_), OP(ADD), NS(1);
    NL(2), AT(XS_), P(FIELD, HD_P, 0), P(FIELD, HD_Q, 0), OP(MOD), SET(XS_), DONE(), K(0), AT(XS_), GET(XS_), P(ST, X, 0);
    handlers[k - 1].length = count - handlers[k - 1].start;
    if (k != HD_CASES || depth || nifs) abort();
#undef CASE
#undef TEXTED
#undef DONE
#undef OVER
#undef SUM
#undef BYTE
#undef BYTES
#undef SET
#undef GET
#undef AT
#undef CNT
#undef ENDIF
#undef IF
#undef CLOSE
#undef LOOP
#undef OP
#undef NS
#undef NL
#undef K
#undef P
    return count;
}

/* What C makes of a handler and a message: the fault, or none and n, x and i (an event that faults leaves them as
 * they were); *uses: the uses of cells held and the checks gone over that the checking builds count where the lists
 * are held as buffers. */
typedef struct { double n, x; int64_t i; } HeldStates;
static PureFault held_wanted(unsigned k, double p, double q, bool flag, const unsigned char *d, size_t length, HeldStates *w, uint64_t *uses) {
    static double xs[HD_MOST + 1 + HD_MORE + 40], zs[HD_MOST + 1];
    int64_t ys[HD_MOST + 1];
    bool bs[HD_MOST + 1];
    size_t c = length;
    double s = 0;
    if (length > HD_MOST) abort();
    for (size_t at = 0; at < length; ++at) xs[at] = d[at], ys[at] = (int64_t)d[at] * 3, bs[at] = d[at] < 100, zs[at] = (double)d[at] + 0.5;
    *uses = 0;
#define SHORT(rounds, each) do { if (c < (rounds)) { *uses = (each) * (uint64_t)c; return PURE_FAULT_NOT_FOUND; } } while (0) /* (the rounds before the one whose position the list does not have) */
    switch (k) {
    case 0:
        SHORT(8, 1);
        for (size_t at = 0; at < 8; ++at) s = s + xs[at];
        *uses = 16;
        break;
    case 1:
        SHORT(6, 4);
        for (size_t at = 0; at < 6; ++at) s = s + xs[at] * (double)ys[at], ys[at] += (int64_t)at;
        w->i = ys[5], *uses = 48;
        break;
    case 2:
        SHORT(4, 2);
        for (size_t at = 0; at < 4; ++at) zs[at] = xs[at] + (double)ys[at];
        for (size_t at = 0; at < 4; ++at) s = s + zs[at];
        *uses = 24;
        break;
    case 3:
        SHORT(5, 3);
        for (size_t at = 0; at < 5; ++at) s = bs[at] ? s + 1 : s, bs[at] = !bs[at];
        for (size_t at = 0; at < 5; ++at) s = bs[at] ? s + 10 : s;
        *uses = 40;
        break;
    case 4:
        for (size_t at = 0; at < c; ++at) xs[at] = xs[at] * 2 + (double)at;
        for (size_t at = 0; at < c; ++at) s = s + xs[at];
        w->x = (double)c, *uses = 3 * (uint64_t)c;
        break;
    case 5:
        SHORT(5, 2);
        for (size_t at = 0; at < 5; ++at) s = s + xs[at], s = s + (double)at, s = s + xs[at];
        *uses = 20;
        break;
    case 6:
        if (q == 0) return PURE_FAULT_DIVIDE;
        SHORT(5, 1);
        for (size_t at = 0; at < 5; ++at) s = s + pure_number_modulo(p, q), s = s + xs[at];
        *uses = 10;
        break;
    case 7: return PURE_FAULT_NOT_FOUND; /* (the position is the list's last no more, or the list has none) */
    case 8:
        *uses = c ? 240 : HD_ANY; /* (of an empty list the first rounds' positions are held to the count: until a step, which the column's room says) */
        for (size_t at = 0; at < 40; ++at) xs[c++] = 1, xs[0] = xs[0] + 1, s = s + xs[0];
        w->x = xs[0];
        break;
    case 9:
        SHORT(3, 0);
        for (size_t at = 0; at < 3; ++at) s = s + xs[at];
        break;
    case 10:
        SHORT(3, 0);
        for (size_t at = 0; at < 3; ++at) s = s + xs[at], s = s + (double)at, s = s + (double)at;
        break;
    case 11:
        for (size_t at = 0; at < 12 && at < c; ++at) s = s + xs[at];
        *uses = c < 12 ? (uint64_t)c : 24;
        break;
    case 12: return PURE_FAULT_NOT_FOUND; /* (its first position is -1) */
    case 13:
        SHORT(5, 3);
        for (size_t at = 0; at < 5; ++at) s = s + (xs[at] + 1), xs[at] = xs[at] + 1;
        *uses = 30;
        break;
    case 15:
        SHORT(8, 0);
        for (size_t at = 0; at < 8; ++at) s = s + xs[at];
        break;
    case 16:
        SHORT(3, 0);
        for (size_t at = 0; at < 3; ++at) s = s + xs[at], s = s + (double)at;
        break;
    case 17:
        SHORT(3, 0);
        for (size_t at = 0; at < 3; ++at) s = s + xs[c - 1 - at], s = s + xs[c - 1];
        break;
    case 18: s = 1; break;
    case 19:
        if (c < (flag ? 8u : 12u)) return PURE_FAULT_NOT_FOUND;
        for (size_t at = 0; at < 8; ++at) s = s + xs[flag ? at : at + 4];
        *uses = c >= 12 ? 8 : 0; /* (the read's index is a number again where the ways meet: the step's or the stencil's, by no cells held) */
        break;
    case 20:
        SHORT(1, 0);
        for (size_t at = 0; at < 3; ++at) xs[0] = xs[0] + (double)(c - 1);
        s = xs[0], *uses = 9; /* (a round's write is the stencil's own: its index was in its slot around the two steps) */
        break;
    case 21:
        SHORT(2, 1);
        for (size_t at = 0; at < 2; ++at) s = s + 8, s = s + xs[at]; /* (nine quotients of 0, then 4 / 4 + 4 / 3 + 4 / 2 + 4 / 1) */
        *uses = 4;
        break;
    case 22:
        if (c < 2) return PURE_FAULT_NOT_FOUND;
        if (c < 6) { *uses = (uint64_t)(c - 2) * (c >= 4 ? 4 : 3); return PURE_FAULT_NOT_FOUND; } /* (zs has two items fewer: its positions are held to its count each round) */
        for (size_t at = 0; at < 4; ++at) zs[at] = zs[at] + xs[at];
        for (size_t at = 0; at < 4; ++at) s = s + zs[at];
        *uses = 32;
        break;
    case 23:
        SHORT(1, 0);
        /* (a list of fewer than three items has its positions held to its count until a step reads it again with three: which round that is, the column's room and the pair say) */
        if (q == 0) { *uses = length < 3 ? HD_ANY : 3; return PURE_FAULT_DIVIDE; }
        for (size_t at = 0; at < 3; ++at) s = s + xs[at], xs[c++] = (double)at, xs[at] = pure_number_modulo(p, q);
        w->x = xs[0], *uses = length < 3 ? HD_ANY : 12;
        break;
    default:
        for (size_t at = 0; at < HD_MORE; ++at) xs[c++] = (double)at;
        *uses = c > HD_MORE ? 15 : 14;
        for (size_t at = HD_MORE - 5; at < HD_MORE; ++at) {
            s = s + xs[at];
            if (at + 1 >= c) return PURE_FAULT_NOT_FOUND; /* (4095, which the list of 4,095 items does not have) */
            s = s + xs[at + 1];
        }
        break;
    }
#undef SHORT
    w->n = s;
    return PURE_FAULT_NONE;
}

static void emitted_held(void) {
    enum { N = HD_N, X = HD_X, IV = HD_I, JV = HD_J, CASES = HD_CASES };
    static const S nums[] = {{"n", 0}, {"x", 0}};
    static const T others[] = {{"i", PURE_STATE_I64, 0}, {"j", PURE_STATE_I64, 0}, {"let.xs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0},
                               {"let.ys", 3 | (uint32_t)PURE_LIST_ROWS << 8, 1}, {"let.bs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 2},
                               {"let.zs", 3 | (uint32_t)PURE_LIST_ROWS << 8, 0}, {"let.r", 3 | (uint32_t)(PURE_LIST_ROWS | PURE_LIST_BOUND) << 8, 0},
                               {"ws", 3, 0}};
    static const RF of_number[] = {{"v", 0, 0}}, of_i64[] = {{"v", 3, 0}}, of_bool[] = {{"v", 2, 0}};
    static const R records[] = {{"One", of_number, 1}, {"Big", of_i64, 1}, {"Flag", of_bool, 1}};
    static const F put_fields[] = {{"p", PURE_FIELD_NUMBER}, {"q", PURE_FIELD_NUMBER}, {"flag", PURE_FIELD_BOOL}, {"data", PURE_FIELD_BYTES}};
    static const double ps[] = {0, 1, 5.5, -7, 1e300, 12}, qs[] = {2.5, 0, 1, -3, 8, 0.5};
    static const unsigned char some[20] = {3, 7, 1, 19, 0, 12, 5, 2, 9, 4, 18, 255, 128, 6, 11, 8, 10, 13, 14, 15};
    static const size_t lengths[] = {0, 1, 3, 4, 5, 6, 7, 8, 11, 12, 20};
    static char names[HD_CASES][8];
    I inputs[HD_CASES];
    for (unsigned k = 0; k < CASES; ++k) snprintf(names[k], sizeof(names[k]), "h%u", k), inputs[k] = (I){names[k], NULL, PURE_KIND_MESSAGE, put_fields, 4};
    static O code[1500];
    H handlers[HD_CASES];
    FN fns[1];
    unsigned count = held_build(code, handlers, fns);
    CHECK(count <= LEN(code));
    Spec spec = {nums, LEN(nums), inputs, CASES, NULL, 0, handlers, CASES, code, count, NULL, 0, others, LEN(others), NULL, 0, NULL, 0, records, LEN(records), NULL, 0};
    char *emit = getenv("PURE_EMIT") ? strdup(getenv("PURE_EMIT")) : NULL, *jit = getenv("PURE_JIT") ? strdup(getenv("PURE_JIT")) : NULL;
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    if (load_functions(spec, fns, 1, &module_a) != PURE_OK) { fprintf(stderr, "emitted held: %s\n", error); abort(); }
    setenv("PURE_JIT", "0", 1);
    CHECK(load_functions(spec, fns, 1, &module_b) == PURE_OK && !module_b.jit);
    bool made = module_a.jit != NULL; /* (none where the emitter makes no code for the machine) */
#if defined(__aarch64__) && defined(__linux__)
    CHECK(made);
#endif
    for (unsigned list = HD_XS; list <= HD_R; ++list) CHECK(module_a.list_buffer[list] && module_b.list_buffer[list]);
    CHECK(!module_a.list_buffer[HD_WS]);
    /* What the verifier noted of the positions, where the load notes (it makes code, or the build checks). */
    unsigned noted[2] = {0, 0};
    for (uint32_t pc = 0; module_a.known && pc < module_a.code_count; ++pc)
        if (pure_index_most(&module_a, pc) >= 0) ++noted[0], noted[1] += (unsigned)pure_index_most(&module_a, pc);
    if ((made || module_a.known) && !(noted[0] == HD_NOTED && noted[1] == HD_NOTED_SUM)) {
        fprintf(stderr, "emitted held: %u positions bounded from 0, their mosts %u in all\n", noted[0], noted[1]);
        abort();
    }
    PureApp a, b;
    CHECK(pure_app_start(&a, &module_a, (PureData){0}) == PURE_OK && pure_app_start(&b, &module_b, (PureData){0}) == PURE_OK);
    unsigned passed = 0, faults = 0, plain = 0, read[HD_CASES] = {0}, failed[HD_CASES] = {0};
    uint64_t counted = 0, id, moved[2][4] = {{0}};
    enum { BUDGETS = 400 };
    /* budget 0: no budget; BUDGETS + 1: none, and the lists not held as buffers (every item the step's) */
    for (uint64_t budget = 0; budget <= BUDGETS + 1; ++budget) {
        const bool whole = budget == 0 || budget == BUDGETS + 1;
        pure_app_work(&a, whole ? 0 : budget), pure_app_work(&b, whole ? 0 : budget);
        for (unsigned v = 0; v < LEN(lengths) * 6; v += whole ? 1 : 5) {
            const size_t length = lengths[v % LEN(lengths)];
            const double p = ps[v / LEN(lengths)], q = qs[(v / LEN(lengths) + v % LEN(lengths)) % 6];
            unsigned char payload[17 + 20];
            put_double(payload, p), put_double(payload + 8, q), payload[16] = v & 1;
            memcpy(payload + 17, some, length);
            for (unsigned k = 0; k < CASES; ++k) {
                if (k == 14 && !whole) continue; /* (4,095 items put: under no budget alone) */
                uint64_t before[2][4], after;
                for (PureApp *app = &a; app; app = app == &a ? &b : NULL) {
                    app->values[N].num = app->values[X].num = 3, app->values[IV].i64 = app->values[JV].i64 = 4;
                    for (unsigned list = HD_XS; list <= HD_ZS; ++list) {
                        if (app->lists[list]) app->lists[list]->pinned = budget != BUDGETS + 1;
                        before[app == &b][list - HD_XS] = 0;
                        if (app->lists[list]) pure_list_stamp(app->lists[list], &id, &before[app == &b][list - HD_XS]);
                    }
                }
#ifdef PURE_STACK_TEST
                const uint64_t used = pure_emit_held;
#else
                const uint64_t used = 0, pure_emit_held = 0;
#endif
                PureResult ra = pure_app_message(&a, k, (PureSpan){payload, 17 + length});
                const uint64_t uses = pure_emit_held - used;
                PureResult rb = pure_app_message(&b, k, (PureSpan){payload, 17 + length});
                bool same = ra == rb && a.fault == b.fault && a.fault_pc == b.fault_pc && a.work == b.work && a.grown == b.grown && a.spent == b.spent &&
                            !memcmp(a.values, b.values, HD_STATES * sizeof(*a.values));
                for (unsigned list = HD_XS; list <= HD_ZS; ++list)
                    for (PureApp *app = &a; app; app = app == &a ? &b : NULL)
                        if (app->lists[list]) pure_list_stamp(app->lists[list], &id, &after), moved[app == &b][list - HD_XS] += after - before[app == &b][list - HD_XS];
                same = same && !memcmp(moved[0], moved[1], sizeof(moved[0]));
                HeldStates w = {3, 3, 4};
                uint64_t each = 0;
                const PureFault fault = whole ? held_wanted(k, p, q, v & 1, some, length, &w, &each) : PURE_FAULT_NONE;
                bool right = !whole || ((fault ? rb != PURE_OK && b.fault == fault : rb == PURE_OK) && !memcmp(&b.values[N].num, &w.n, 8) &&
                                        !memcmp(&b.values[X].num, &w.x, 8) && b.values[IV].i64 == w.i && b.values[JV].i64 == 4);
#ifdef PURE_STACK_TEST
                /* (the checking builds: the uses of cells held, each held to the list first, are as many as C says; none with the lists unpinned) */
                right = right && (!made || !whole || (budget ? !uses : each == HD_ANY || uses == each));
#endif
                if (!same || !right) {
                    fprintf(stderr, "emitted held: case %u, message %u with %llu of work: result %d and %d, fault %d at %u and %d at %u (wanted %d), "
                                    "work %llu and %llu, n %.17g and %.17g (wanted %.17g), x %.17g and %.17g (%.17g), i %lld and %lld (%lld), "
                                    "versions moved %llu %llu %llu %llu and %llu %llu %llu %llu, %llu uses of cells held (%llu)\n",
                            k, v, (unsigned long long)budget, ra, rb, a.fault, (unsigned)a.fault_pc, b.fault, (unsigned)b.fault_pc, (int)fault,
                            (unsigned long long)a.work, (unsigned long long)b.work, a.values[N].num, b.values[N].num, w.n, a.values[X].num, b.values[X].num, w.x,
                            (long long)a.values[IV].i64, (long long)b.values[IV].i64, (long long)w.i,
                            (unsigned long long)moved[0][0], (unsigned long long)moved[0][1], (unsigned long long)moved[0][2], (unsigned long long)moved[0][3],
                            (unsigned long long)moved[1][0], (unsigned long long)moved[1][1], (unsigned long long)moved[1][2], (unsigned long long)moved[1][3],
                            (unsigned long long)uses, (unsigned long long)(budget ? 0 : each));
                    abort();
                }
                passed += !whole && ra == PURE_OK, faults += whole && fault, plain += whole, read[k] += !budget && !fault, failed[k] += !budget && fault;
                counted += uses;
            }
        }
    }
    CHECK(passed > 1000 && faults > 300);
    for (unsigned k = 0; k < CASES; ++k) CHECK((k == 7 || k == 12 ? !read[k] : read[k] >= 6) && (k == 4 || k == 8 || k == 11 || k == 18 ? !failed[k] : failed[k] >= 6));
    if (a.arena.capacity != b.arena.capacity) {
        fprintf(stderr, "emitted held: the arena of the app that ran the code is %zu bytes, the other's %zu\n", (size_t)a.arena.capacity, (size_t)b.arena.capacity);
        abort();
    }
#ifdef PURE_STACK_TEST
    if (made) CHECK(counted > 100000); /* (the checking builds: the uses were made) */
#else
    (void)counted;
#endif
    pure_app_stop(&a);
    pure_app_stop(&b);
    pure_module_release(&module_a);
    pure_module_release(&module_b);
    /* What each handler's code is, in words: the handler alone in a module, with the function. A block that holds a
     * list has the list's reading where it is come to and after each step, a branch for each item, and one reading
     * for the steps left to be written; the checking builds' are longer by their holds. */
#ifdef PURE_STACK_TEST
    static const unsigned lengths_wanted[HD_CASES] = {1244, 1484, 1459, 1473, 1340, 1269, 1109, 1042, 1342, 1156, 1099, 1014, 984, 1296, 1186, 949, 1013, 1071, 990, 1039, 1251, 1371, 1714, 1379};
#else
    static const unsigned lengths_wanted[HD_CASES] = {790, 876, 894, 857, 880, 783, 738, 724, 817, 754, 713, 673, 668, 793, 759, 677, 687, 717, 666, 699, 803, 1030, 1002, 873};
#endif
    setenv("PURE_EMIT", "1", 1);
    unsetenv("PURE_JIT");
    unsigned words[HD_CASES] = {0};
    bool as_said = true;
    for (unsigned k = 0; made && k < CASES; ++k) {
        static O one[1500];
        unsigned n = fns[0].length;
        memcpy(one, code, n * sizeof(*one));
        for (uint32_t pc = handlers[k].start; pc < handlers[k].start + handlers[k].length; ++pc, ++n) {
            one[n] = code[pc];
            if (one[n].op == JZ || one[n].op == JMP) one[n].arg = one[n].arg - handlers[k].start + fns[0].length;
        }
        const H alone = {1, fns[0].length, handlers[k].length};
        Spec single = spec;
        single.ni = 1, single.h = &alone, single.nh = 1, single.o = one, single.no = n;
        if (load_functions(single, fns, 1, &module_a) != PURE_OK || !module_a.jit) { fprintf(stderr, "emitted held: handler %u alone: %s\n", k, error); abort(); }
        words[k] = (unsigned)(((const unsigned char *)module_a.jit->sites - module_a.jit->memory) / 4);
        as_said = as_said && words[k] == lengths_wanted[k];
        pure_module_release(&module_a);
    }
    if (made && !as_said) {
        fprintf(stderr, "emitted held: the handlers are");
        for (unsigned k = 0; k < CASES; ++k) fprintf(stderr, " %u,", words[k]);
        fprintf(stderr, " words of code\n");
        abort();
    }
    if (emit) setenv("PURE_EMIT", emit, 1);
    else unsetenv("PURE_EMIT");
    if (jit) setenv("PURE_JIT", jit, 1);
    else unsetenv("PURE_JIT");
    free(emit), free(jit);
    printf("{\"emitted_held\":{\"cases\":%u,\"events\":%u,\"faults\":%u,\"passed\":%u}}\n", (unsigned)CASES, plain, faults, passed);
}

int main(void) {

    number_texts();
    behaviour();
    faults();
    rejections();
    mutations();
    messages();
    message_fields();
    timers();
    message_mutations();
    texts();
    marks();
    text_mutations();
    lists();
    retired_come_back();
    list_trees();
    key_sets();
    keyed_journal();
    text_keys_equivalence();
    arrays_equivalence();
    copied_lists();
    packed_lists();
    folds();
    filters();
    lane_folds();
    walks();
    walk_mutations();
    view_arguments();
    locals();
    loops();
    settled_facts();
    carried_kinds();
    typed_buffers();
    buffer_budgets();
    blocks_apart();
    scalar_ops();
    stack_notes();
    known_constants();
    step_kinds();
    emitted_flow();
    emitted_values();
    emitted_lists();
    emitted_binds();
    emitted_fields();
    emitted_bytes();
    emitted_rounds();
    emitted_locals();
    emitted_loops();
    emitted_wholes();
    emitted_branches();
    emitted_calls();
    emitted_whole_numbers();
    emitted_held();
    view_bodies();
    ranges();
    keyed();
    keyed_mutations();
    snapshots();
    links();
    send_recast();
    output_meaning();
    bools();
    integers();
    bits_and_bytes();
    bytes_compared();
    bytes_states();
    formats_and_held();
    lists_in_records();
    functions_and_characters();
    moved_values();
    handlers_own_locals();
    nested_crashes();
    nested_replace();
    nested_rows();
    borrowed_rows();
    reader_bindings();
    bytes_fields();
    anchors();
    list_views();
    floor_division();
    memory_budget();
    work_budget();
    fold_mutations();
    pointing();
    list_mutations();
    tables();
    table_mutations();
    stored_states();
    deferred();
    printf("{\"sizeof_module\":%zu,\"sizeof_app\":%zu}\n", sizeof(PureModule), sizeof(PureApp));
    puts("{\"module_tests\":\"verified-load-atomic-events-faults-signed-zero-if-else-bools-replace-by-name-rejections-mutations-messages-typed-verification-text-cursors-utf8-views-rollback-replace-lists-indices-undo-migration-joins-tables-columns-pick-slide-stored-equivalence-crashes-frames-messages-migration-deferred-bursts-pointing-marks-folds-filters-keyed-lists-key-sets-arrays-text-order-message-fields-timers-now-snapshots-links\"}");
    return 0;
}
