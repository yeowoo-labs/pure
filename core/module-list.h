#ifndef PURE_MODULE_LIST_H
#define PURE_MODULE_LIST_H
#include "result.h"
#include "state.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Executor paths that run once per module or app (loading, verifying,
 * starting, replacing, reading stored states) are built for size; events
 * stay built for speed. */
#if defined(__GNUC__) || defined(__clang__)
#define PURE_COLD __attribute__((cold))
#else
#define PURE_COLD
#endif

/* Functions put in a section of their own, so that the functions before and after them lie where they lay without
 * them. A section named so is an ELF object's: elsewhere (Mach-O names a segment too and refuses this name) they lie
 * where the compiler puts them. */
#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define PURE_APART(name) __attribute__((section(name)))
#else
#define PURE_APART(name)
#endif

/* The secret the runtime's tables of keys hash with (the keys of a list,
 * a HASHED list's slots, a fold's distinct values and groups, a batch's
 * keys): random, drawn from the system once a process before anything runs,
 * and never written after (the tier's code holds it). A text key past seven
 * bytes has its SipHash-1-3 under text as its bits (a shorter one its bytes);
 * a slot (pure_key_slot) takes multiplier. Keys
 * that would share a slot cannot be chosen from outside the process, and
 * nothing a process keeps or shows depends on it (slots are read by key, or
 * in key order once sorted). */
typedef struct { uint64_t multiplier, text[2]; } PureHashSecret;
extern PureHashSecret pure_hash_secret;

/* A key's slot in a table of mask + 1 slots (a power of two, two at least)
 * probed on from it: its bits mixed by a fixed bijection (MurmurHash3's
 * finalizer's first round, which breaks up runs of keys), times the
 * secret's odd multiplier, the product's top bits (multiply-shift: any two
 * keys share a slot with odds at most 2 / slots, whatever keys they are).
 * The tier makes the same. */
static inline size_t pure_key_slot(uint64_t bits, size_t mask) {
    bits ^= bits >> 33;
    bits *= UINT64_C(0xff51afd7ed558ccd);
    bits ^= bits >> 33;
    return (size_t)(bits * pure_hash_secret.multiplier >> __builtin_clzll(mask));
}

/* Runtime-owned lists of records for the module executor. An item is one
 * cell per field: a number, an integer, or text bytes the list owns. Every
 * change made during an event is logged; a failed event undoes the log in
 * reverse and a successful one frees what it replaced. */
typedef struct { union { double num; int64_t i64; }; unsigned char *text; size_t size; } PureCell;
typedef struct PureList PureList;
/* An event's list changes; a removed item's cells wait in cells. */
typedef struct {
    void *entries;
    size_t count, capacity;
    PureCell *cells;
    size_t cell_count, cell_capacity;
} PureUndo;
/* Nodes and texts a list let go while a shared copy may still read them. */
typedef struct { void *entries; size_t count, capacity; } PureRetired;
/* Items one after another, as a leaf of the list keeps them: positions start
 * to start + count - 1, each field's cells side by side (a number field's as
 * numbers, a text field's as spans). */
typedef struct {
    size_t start;
    unsigned count;
    union { const double *numbers; const int64_t *integers; const PureSpan *texts; } column[16];
    /* Where the run is in the list's tree, for the next one (path[depth]
     * its leaf); pathless: its leaf alone is known (the next is found from
     * the root). */
    const void *path[16];
    uint8_t taken[16];
    unsigned depth;
    bool pathless;
    double cells[16][32]; /* an array's narrow cells as numbers (docs/design/022) */
} PureRun;

/* A list holds up to PURE_LIST_ITEMS items, a run up to PURE_LIST_RUN. */
enum { PURE_LIST_ITEMS = 1 << 24, PURE_LIST_RUN = 32 };

/* A field's kind: a number, a text (UTF-8, checked when read), bytes (any: a
 * runtime list's), a bool (a number 0 or 1, kept as a number is) or an
 * integer (an int64_t, ordered as one). A stored list's header names its
 * fields by these kinds, and by PURE_CELL_LIST a list field of a list kept
 * past an event (027's stage 3), which the list itself holds as bytes: its
 * value in its items' stored form. */
enum { PURE_CELL_NUMBER = 0, PURE_CELL_TEXT = 1, PURE_CELL_BYTES = 2, PURE_CELL_BOOL = 3, PURE_CELL_INTEGER = 4, PURE_CELL_LIST = 5 };
static inline bool pure_cell_text(uint8_t kind) { return kind == PURE_CELL_TEXT || kind == PURE_CELL_BYTES; }
/* Whether a number, bool or integer cell holds what its kind may: a finite
 * number, a bool 0 or 1 (either zero), any integer. */
bool pure_cell_fits(uint8_t kind, PureCell cell);
/* A number, a bool or an integer as another of them holds it (a module
 * replaced, a stored value read by another module, a waiting send recast):
 * true with *cell made the other when it fits (a bool from 0 or 1, either
 * zero false; a number from an integer within 2^53; an integer from a
 * whole number in its range), else false. Texts as themselves and as bytes, bytes as themselves. */
bool pure_cell_as(uint8_t from, uint8_t to, PureCell *cell);
PureList *pure_list_new(unsigned fields, const uint8_t *kinds);
void pure_list_free(PureList *);
/* Let every item go (retired where a shared copy may read it). */
void pure_list_clear(PureList *);
size_t pure_list_count(const PureList *);
/* Share the items as they are with a read-only copy (for readers on other
 * threads), without copying them: from then on the list copies the nodes it
 * changes, and nodes and texts it lets go go to retired instead of being
 * freed, since the copy may still read them. The copy is freed with
 * pure_list_free, on any thread, when its last reference goes
 * (pure_list_hold takes one more). Only between events (no change waits to
 * be committed or undone). epoch numbers the copy (as a snapshot of an app
 * numbers its lists' copies, one number for all of them): a node or text
 * the list makes after it has the epoch, and a copy of epoch e reads only
 * what was made before e. */
PureList *pure_list_share(PureList *, PureRetired *retired, uint64_t epoch);
/* A copy made before and still current (the list unchanged since) is read
 * as of epoch too: what the list lets go from now on is retired. */
void pure_list_mark(PureList *, uint64_t epoch);
/* Of what was retired, what a copy of epoch may still read (made before
 * it) goes to kept (none when kept is NULL), and the rest to gone, for
 * pure_retired_reuse or pure_retired_free (later, and where it pleases):
 * from is left empty, with its room (pure_retired_free lets that go). */
void pure_retired_pass(PureRetired *from, uint64_t epoch, PureRetired *kept, PureRetired *gone);
/* What was retired and no copy reads any more, on the lists' thread: each
 * node goes back to a list of its size, to be made again, as many as the
 * list made lately (at least a few: what it made counts half again at each
 * return); the rest and the texts are freed. returned is left empty, with
 * its room. */
void pure_retired_reuse(PureRetired *returned, PureList *const *lists, unsigned count);
void pure_list_hold(PureList *copy);
/* Whether copy shares list's items as they are now. */
bool pure_list_current(const PureList *copy, const PureList *list);
/* Which list, and its version: the same pair means the same items. */
void pure_list_stamp(const PureList *, uint64_t *id, uint64_t *version);
/* Free what was retired while no copy that shared it remains. */
void pure_retired_free(PureRetired *);
/* Insert a copy of cells (text bytes are copied) before position at. A NULL
 * log means the change is not undone. */
PureResult pure_list_insert(PureList *, size_t at, const PureCell *cells, PureUndo *);
/* An item into a list kept in order of a number field, where its key goes,
 * found and placed in one descent (docs/design/020): at says where (NULL:
 * not asked, so a DENSE list need not count it), exists whether an item had
 * the key (then nothing changes). Its change is logged and journaled as
 * pure_list_insert's. PURE_INVALID when the list is not such a one (search
 * it and insert then). */
PureResult pure_list_add(PureList *, const PureCell *cells, PureUndo *, size_t *at, bool *exists);
PureResult pure_list_remove(PureList *, size_t at, PureUndo *);
PureResult pure_list_set(PureList *, size_t at, unsigned field, PureCell value, PureUndo *);
PureCell pure_list_get(const PureList *, size_t at, unsigned field);
/* The run holding position at (false past the end), and the run after
 * run (false at the end): for reading item after item without finding each.
 * Valid until the list changes. */
bool pure_list_run(const PureList *, size_t at, PureRun *);
bool pure_list_next(const PureList *, PureRun *);
/* In a list ordered by field (a keyed list): the first position whose item's
 * field does not order below key (numbers and integers by value, texts by
 * bytes), and whether that item's field is key. */
size_t pure_list_seek(const PureList *, unsigned field, PureCell key, bool *found);
/* The first position whose item's field does not order below key, as
 * pure_list_seek's but without whether it is key (a slice's bound: a packed
 * list then reads its index alone). */
size_t pure_list_bound(const PureList *, unsigned field, PureCell key);
/* A slice's positions, from the first whose field does not order below low
 * up to the first not below high (never before from): pure_list_bound's
 * both, as one (a packed list's whole keys: by its buckets). */
void pure_list_slice(const PureList *, unsigned field, double low, double high, size_t *from, size_t *to);
/* A stored list keyed by a number and searched by key at least an eighth of
 * its items' times since it last changed (4,096 items or more) is packed
 * (docs/design/022): its items in arrays, each field's in order, with an
 * index of its keys in buckets, which its copies share; a change makes it a
 * tree again first. Answers are the tree's. Called between events (no run of
 * the list is open): true when it packed the list. */
bool pure_list_settle(PureList *);
bool pure_list_packed(const PureList *);
/* The field a keyed list keeps its items in order of: when it is a number
 * field, seek by it reads each level's keys from one node (field -1, or a
 * text field: none). ALLOCATION leaves the list searched as if it had none. */
PureResult pure_list_keyed(PureList *, int field);
/* A list keyed by a number keeps its keys as a set too, beside its tree
 * (docs/design/020): pure_list_contains answers whether a key is there
 * without a search. Its changes and their undoing keep the set; a share of
 * it has none. For the lists an event searches most (its own). False when
 * it is not keyed by a number, is a copy, or memory runs out (it is
 * searched as before). */
bool pure_list_hashed(PureList *);
/* Whether an event's list is as the tier's code reads it (docs/design/023):
 * needs 1, found by key: DENSE; 2, read by position: FLAT, or DENSE with
 * every key below its count (a key its position); 4, a key's position: the
 * latter; and each field in narrow a number column of four bytes (one byte
 * widened to four: the tier reads four, docs/design/023).
 * Its full (pure_list_layout's LIST_FULL_AT) then says whether every key
 * below its count is there. */
bool pure_list_suits(PureList *, unsigned needs, unsigned narrow);
/* Whether a DENSE list holds every key below its count (a key is its position). */
bool pure_list_full(PureList *);
/* Whether key is there, by the set: false when the list keeps none (search it then). */
bool pure_list_contains(const PureList *, double key, bool *found);
/* Whether a HASHED list keyed by a text has key (false: it is not one; search it). */
bool pure_list_contains_text(const PureList *list, PureCell key, bool *found);
/* Where key is, for a set of the item found (pure_list_set_row): a HASHED
 * list's slot (no position made), else its position (pure_list_seek). */
size_t pure_list_find_row(const PureList *list, unsigned field, PureCell key, bool *found);
PureResult pure_list_set_row(PureList *list, size_t row, unsigned field, PureCell value, PureUndo *undo);
/* The bytes it keeps beside its items for that. */
size_t pure_list_extra(const PureList *);
/* An event's list (empty, never shared, journaled or undone) may keep its
 * items in arrays rather than a tree (docs/design/021): in order (FLAT), or
 * at their keys when keyed by small whole numbers (DENSE), as the changes it
 * gets allow; a clear makes it FLAT again. Answers are the tree's. False
 * when the list cannot (it stays a tree). */
bool pure_list_arrays(PureList *);
/* An empty event's list of one number, bool or integer, not keyed, pinned as a typed buffer (module.h's list_buffer;
 * what reads one where it lies: module-list-shape.h): in arrays, and from now until it is freed its cells are 8 bytes
 * whatever they hold (never narrowed) and it stays FLAT whatever its size (its column grows to PURE_LIST_ITEMS cells).
 * What it answers is what any list answers. Its items must not be moved by more than a FLAT list bears (inserts and
 * removes before its end: it would be made a tree, as any list, and read the general way): the load pins those alone
 * that grow and shrink at their end. false when it is no such list (as it was). */
bool pure_list_pin(PureList *);
/* An empty list in arrays lets them go when their room is more than bytes (a call's list, kept for the next call,
 * keeps no more than a frame counts for it). */
void pure_list_slim(PureList *, size_t bytes);
/* A list's cells as a batch reads and sets them (docs/design/024): FLAT (a
 * position its row) or DENSE with every key below its count (a key its
 * position and its row); each field's column and its cells' bytes (0: a
 * DENSE list's key, the row itself; 1 or 4: whole numbers; 8: numbers; 255:
 * neither, a text or an i64); owned when a batch may set them in place (an
 * event's list, not a pack's). false when it is neither form. */
typedef struct { size_t count; void *columns[16]; uint8_t width[16]; bool owned; } PureCells;
bool pure_list_cells(PureList *, PureCells *);
/* Field's column of an owned list's cells widened to bytes (wider than it
 * is) before a batch sets cells that need it; false without memory (as it was). */
bool pure_list_widen(PureList *, unsigned field, uint8_t bytes);
/* A batch set cells of it in place: it changed (its version). */
void pure_list_touched(PureList *);
/* A list keyed by a number whose keys are a set of bits (every key a whole
 * number below its words * 64: pure_list_contains's): the bits, for a
 * batch's HAS (docs/design/024); false when its keys are kept otherwise. */
bool pure_list_bits(const PureList *, const uint64_t **bits, size_t *words);
/* A DENSE list's cells at their keys (count: the keys its columns hold;
 * width as pure_list_cells's; a key there when its bit is), for a batch's
 * fields found by key; false when it is not DENSE. */
bool pure_list_dense(const PureList *, PureCells *);
/* Whether n items of numbers and bools go into an event's list at once
 * (pure_list_add_many) as one after another they would go, the list
 * staying in its form: a FLAT list not keyed (key -1), at its end; a DENSE
 * one by keys it holds at its count now; a HASHED one by number (keys: the
 * items' key field's cells, in order). *stored and *extra: what
 * pure_list_size and pure_list_extra grow by once they are in. */
bool pure_list_takes(const PureList *, int key, size_t n, const double *keys, size_t *stored, size_t *extra);
/* The n items (fields[f][i]: item i's field f) into a list that takes
 * them, as pure_list_insert at its end or pure_list_add puts each in turn
 * (its columns grown and widened once): how many went in before one whose
 * key it had already (n: all of them); SIZE_MAX when memory ran out. */
size_t pure_list_add_many(PureList *, size_t n, const double *const *fields);
/* A list a batch added made items to at once (pure_list_add_many), its
 * table's bytes had before them (pure_list_extra), of which the executor's
 * steps would have added the first kept alone (keys: theirs, where it is
 * keyed): another list's key there already ended the event at an earlier
 * round. The event is undone and the list emptied as it ends, so its items
 * past those are not read again; what is counted is the steps': *items and
 * *table, the bytes it holds past what they would have grown it to, and a
 * DENSE list's bits, which a cleared list keeps, cut to as many words as
 * they would have made. */
void pure_list_kept(PureList *, size_t had, size_t made, size_t kept, const double *keys, size_t *items, size_t *table);
/* What it keeps its items in now: 0 a tree, 1 FLAT arrays, 2 DENSE (for tests and counts). */
unsigned pure_list_form(const PureList *);
/* A new event's list with the items of one in FLAT arrays, not keyed, its cells numbers, bools and integers: its
 * columns copied whole (what inserting its items one by one into a new list gives, in its form). NULL for any other
 * list (copy it item by item) or without memory. */
PureList *pure_list_copied(const PureList *);
/* An empty event's list of one field (a number, a bool or an integer, not keyed) given a message's rows of it where
 * they are: each 8 bytes, the cells as the stored form has them (each checked as reading it would check it), its FLAT
 * column (030's step 1: read, not copied). It is not its own: a change makes it its own first, and it must be emptied
 * (pure_list_clear, which gives the rows back whatever their size) before the rows go. false when it is not such a list,
 * the rows are none or not on an 8-byte boundary, the host is not little-endian, or a cell does not fit (nothing done). */
bool pure_list_borrow(PureList *, const unsigned char *rows, size_t size);
/* Field of the item whose key_field is key, in a list ordered by key_field
 * (seek, then get, as one: a DENSE list reads it at its key); false when no
 * item has key. */
bool pure_list_lookup(const PureList *, unsigned key_field, PureCell key, unsigned field, PureCell *cell);
/* The list's items ordered by field, as a keyed list keeps them: *out is NULL
 * when they already are, or a new list in that order with moved[position
 * before] = position after for every item. CONFLICT when two items have the
 * same key (nothing is made). */
PureResult pure_list_sorted(const PureList *, unsigned field, PureList **out, size_t *moved);
/* The stored form of items: each item's fields in order, a number as its
 * binary64 bits and an integer as its two's complement (8 bytes,
 * little-endian), a text as a u32le length and its bytes.
 * pure_list_size is the bytes of all the items so stored, and
 * pure_list_encode writes them to out. */
size_t pure_list_size(const PureList *);
void pure_list_encode(const PureList *, unsigned char *out);
/* The items from position *at on, as many whole ones as capacity holds,
 * into out: their bytes (0 at the end, or with *needed the bytes of the one
 * item that does not fit), *at moved past them. */
size_t pure_list_encode_part(const PureList *, size_t *at, unsigned char *out, size_t capacity, size_t *needed);
/* Append the items stored in bytes; each field is checked. */
PureResult pure_list_read(PureList *, const unsigned char *bytes, size_t size);
/* A stored list journals its changes (from pure_list_journal(list, true)
 * on): every insert, remove and set adds a record, a u8 kind (1 insert, 2
 * remove, 3 set) and the u32le position, then an insert's item or a set's
 * u8 field and cell in stored form. A change there is no room to record does
 * not happen. pure_list_changes are the records since pure_list_forget last
 * kept none; forgetting down to a length taken earlier drops the records of
 * changes undone since (an undo does not journal). pure_list_replay makes
 * the changes of records again, in order: a list read from its stored items
 * and given its journal is the list that wrote them. */
void pure_list_journal(PureList *, bool journaled);
PureSpan pure_list_changes(const PureList *);
void pure_list_forget(PureList *, size_t size);
PureResult pure_list_replay(PureList *, const unsigned char *bytes, size_t size);
/* Undo the changes logged after mark (a count taken earlier), newest first. */
void pure_undo_rollback(PureUndo *, size_t mark);
void pure_undo_commit(PureUndo *);
/* What the changes logged hold, in bytes (their entries and the cells kept). */
size_t pure_undo_size(const PureUndo *);
void pure_undo_free(PureUndo *);
#endif
