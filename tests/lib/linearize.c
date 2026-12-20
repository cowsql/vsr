#include "config.h"

#include "lib/linearize.h"

#include "lib/check.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/*
 * The search runs on one key's history. A state is the operations taken so
 * far, in some order that respects real time, and the value they leave. Let
 * the limit of a state be the earliest return among the completed operations
 * it has not taken. Then every completed operation that returned before the
 * limit is taken, and no operation invoked after it is: one that was would
 * follow an operation not yet placed. So the operations open at the limit, at
 * most LIN_WINDOW, are the only ones in doubt, and also the only ones that
 * can come next. A state is thus three numbers: the limit, the operations
 * taken among those open then, and the value. The history is linearizable
 * when some state has no limit left.
 */

#define SLOT_FREE UINT32_MAX

_Static_assert(sizeof(struct lin_value) == sizeof(bool) + LIN_TEXT,
               "a set compares the bytes of its items");

/* Items of one size, each once, numbered in the order they came. Their bytes
 * are compared, so they have no padding. */
struct set {
    unsigned char *items;
    size_t size;
    uint32_t count;
    uint32_t capacity; /* Items allocated; the table has twice as many slots. */
    uint32_t *table;   /* Item number plus one, by hash; 0: empty. */
};

struct state {
    uint32_t limit; /* Position in history.returns. */
    uint32_t taken; /* Bit s: the operation open in slot s is taken. */
    uint32_t value; /* Number in history.values. */
};

/* The operations open at one return, by slot; SLOT_FREE: none. An operation
 * keeps its slot while it is open. */
struct window {
    uint32_t slots[LIN_WINDOW];
};

/* One operation, in the order of keys, then of invocations. */
struct entry {
    const struct lin_op *op;
    size_t index; /* In the caller's array. */
};

struct history {
    const struct entry *entries; /* One key's, by invocation. */
    uint32_t count;
    uint32_t *returns; /* The completed ones, by return. */
    uint32_t completed;
    struct window *windows; /* At each of `returns`. */
    struct set values;
    struct set states;
};

static void *allocate(size_t count, size_t size)
{
    void *memory = calloc(count, size);
    CHECK(memory != NULL);
    return memory;
}

/* FNV-1a, its product kept to 32 bits explicitly. */
static uint32_t hash(const unsigned char *bytes, size_t size)
{
    uint32_t h = UINT32_C(2166136261);
    for (size_t i = 0; i < size; i++)
        h = (uint32_t)((uint64_t)(h ^ bytes[i]) * UINT32_C(16777619));
    return h;
}

static void set_init(struct set *set, size_t size)
{
    *set = (struct set){.size = size, .capacity = 64};
    set->items = allocate(set->capacity, size);
    set->table = allocate((size_t)set->capacity * 2, sizeof(*set->table));
}

static void set_free(struct set *set)
{
    free(set->items);
    free(set->table);
}

static const void *set_item(const struct set *set, uint32_t number)
{
    return set->items + number * set->size;
}

/* The slot of the table that holds `item`, or the empty one it would take. */
static uint32_t *set_slot(const struct set *set, const void *item)
{
    const uint32_t mask = set->capacity * 2 - 1;
    uint32_t at = hash(item, set->size) & mask;
    while (set->table[at] != 0 &&
           memcmp(set_item(set, set->table[at] - 1), item, set->size) != 0)
        at = (at + 1) & mask;
    return &set->table[at];
}

static void set_grow(struct set *set)
{
    struct set grown = *set;
    CHECK(set->capacity <= UINT32_MAX / 4);
    grown.capacity = set->capacity * 2;
    grown.items = allocate(grown.capacity, grown.size);
    grown.table = allocate((size_t)grown.capacity * 2, sizeof(*grown.table));
    memcpy(grown.items, set->items, set->count * set->size);
    for (uint32_t i = 0; i < set->count; i++)
        *set_slot(&grown, set_item(&grown, i)) = i + 1;
    set_free(set);
    *set = grown;
}

/* Adds `item` unless the set has it; returns its number. */
static uint32_t set_add(struct set *set, const void *item)
{
    uint32_t *slot;
    if (set->count == set->capacity)
        set_grow(set);
    slot = set_slot(set, item);
    if (*slot == 0) {
        memcpy(set->items + set->count * set->size, item, set->size);
        *slot = ++set->count;
    }
    return *slot - 1;
}

static int by_key_and_invocation(const void *left, const void *right)
{
    const struct entry *a = left;
    const struct entry *b = right;
    if (a->op->key != b->op->key)
        return a->op->key < b->op->key ? -1 : 1;
    if (a->op->invoked != b->op->invoked)
        return a->op->invoked < b->op->invoked ? -1 : 1;
    return a->index < b->index ? -1 : 1;
}

static struct entry *sort_entries(const struct lin_op *ops, size_t count)
{
    struct entry *entries = allocate(count, sizeof(*entries));
    for (size_t i = 0; i < count; i++)
        entries[i] = (struct entry){&ops[i], i};
    qsort(entries, count, sizeof(*entries), by_key_and_invocation);
    return entries;
}

/* How many of the sorted `entries` are the first one's key's. */
static size_t key_count(const struct entry *entries, size_t count)
{
    size_t n = 1;
    while (n < count && entries[n].op->key == entries[0].op->key)
        n++;
    return n;
}

static void check_op(const struct lin_op *op)
{
    CHECK(op->returned >= op->invoked);
    CHECK(memchr(op->command, '\0', LIN_TEXT) != NULL);
    CHECK(op->returned == LIN_NEVER || !op->known ||
          memchr(op->result, '\0', LIN_TEXT) != NULL);
}

/* Gives each operation of one key a slot that no other has while it is open;
 * `slots` come zeroed. Returns false, with *failure filled, when they need more than the window. */
static bool assign_slots(const struct entry *entries, size_t count,
                         uint32_t *slots, struct lin_failure *failure)
{
    /* Those open at the last invocation seen; past the window they are
     * counted, not placed. */
    size_t *open = allocate(count, sizeof(*open));
    size_t opened = 0;
    size_t most = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t used = 0;
        size_t kept = 0;
        for (size_t j = 0; j < opened; j++)
            if (entries[open[j]].op->returned >= entries[i].op->invoked)
                open[kept++] = open[j];
        if (kept < LIN_WINDOW) {
            for (size_t j = 0; j < kept; j++)
                used |= UINT32_C(1) << slots[open[j]];
            while ((used >> slots[i] & 1) != 0)
                slots[i]++;
        }
        open[kept++] = i;
        opened = kept;
        if (opened > most) {
            most = opened;
            failure->op = entries[i].index;
        }
    }
    free(open);
    failure->key = entries[0].op->key;
    failure->open = (uint32_t)most;
    return most <= LIN_WINDOW;
}

static const struct lin_op *op_of(const struct history *h, uint32_t entry)
{
    return h->entries[entry].op;
}

/* Lists the completed operations by return, each with the window then. */
static void history_init(struct history *h, const struct entry *entries,
                         size_t count, const uint32_t *slots)
{
    CHECK(count < SLOT_FREE);
    *h = (struct history){.entries = entries, .count = (uint32_t)count};
    h->returns = allocate(count, sizeof(*h->returns));
    h->windows = allocate(count, sizeof(*h->windows));
    set_init(&h->values, sizeof(struct lin_value));
    set_init(&h->states, sizeof(struct state));
    for (uint32_t i = 0; i < h->count; i++) {
        uint32_t at = h->completed;
        if (op_of(h, i)->returned == LIN_NEVER)
            continue;
        for (; at > 0 &&
               op_of(h, h->returns[at - 1])->returned > op_of(h, i)->returned;
             at--)
            h->returns[at] = h->returns[at - 1];
        h->returns[at] = i;
        h->completed++;
    }
    for (uint32_t r = 0; r < h->completed; r++) {
        const uint64_t time = op_of(h, h->returns[r])->returned;
        for (uint32_t s = 0; s < LIN_WINDOW; s++)
            h->windows[r].slots[s] = SLOT_FREE;
        for (uint32_t i = 0; i < h->count && op_of(h, i)->invoked <= time; i++)
            if (op_of(h, i)->returned >= time)
                h->windows[r].slots[slots[i]] = i;
    }
}

static void history_free(struct history *h)
{
    free(h->returns);
    free(h->windows);
    set_free(&h->values);
    set_free(&h->states);
}

/* The operations of the window at `to` that are taken, where `taken` are
 * those of the window at `from`. An operation opened since is not. */
static uint32_t carry(const struct history *h, uint32_t from, uint32_t to,
                      uint32_t taken)
{
    uint32_t kept = 0;
    for (uint32_t s = 0; s < LIN_WINDOW; s++)
        if (h->windows[from].slots[s] == h->windows[to].slots[s])
            kept |= taken & UINT32_C(1) << s;
    return kept;
}

/* Whether the operation that returns at `limit` is in `taken`. */
static bool limit_taken(const struct history *h, uint32_t limit, uint32_t taken)
{
    for (uint32_t s = 0; s < LIN_WINDOW; s++)
        if (h->windows[limit].slots[s] == h->returns[limit])
            return (taken >> s & 1) != 0;
    return false;
}

/* `state` with the operation in `slot` taken too, which leaves `value`. */
static struct state take(const struct history *h, struct state state,
                         uint32_t slot, uint32_t value)
{
    state.taken |= UINT32_C(1) << slot;
    state.value = value;
    while (state.limit < h->completed &&
           limit_taken(h, state.limit, state.taken)) {
        if (state.limit + 1 < h->completed)
            state.taken = carry(h, state.limit, state.limit + 1, state.taken);
        state.limit++;
    }
    return state;
}

/* Runs the model on the value numbered *value, and stores the number of the
 * one it leaves there. Returns whether `op` may have had this result. */
static bool apply(struct history *h, const struct lin_op *op, lin_model model,
                  void *ctx, uint32_t *value)
{
    struct lin_value before;
    struct lin_value after;
    struct lin_value left; /* `after` with nothing past its text's end. */
    char result[LIN_TEXT] = {0};
    int32_t code = 0;
    memcpy(&before, set_item(&h->values, *value), sizeof(before));
    memset(&after, 0, sizeof(after));
    memset(&left, 0, sizeof(left));
    model(ctx, &before, op->command, &after, result, &code);
    CHECK(memchr(result, '\0', LIN_TEXT) != NULL);
    if (op->returned != LIN_NEVER && op->known &&
        (code != op->code || strcmp(result, op->result) != 0))
        return false;
    if (after.present) {
        CHECK(memchr(after.text, '\0', LIN_TEXT) != NULL);
        left.present = true;
        memcpy(left.text, after.text, strlen(after.text));
    }
    *value = set_add(&h->values, &left);
    return true;
}

/* Adds to `next` the states that follow `state`; returns how many, at most
 * LIN_WINDOW. */
static uint32_t successors(struct history *h, struct state state,
                           lin_model model, void *ctx, struct state *next)
{
    uint32_t count = 0;
    for (uint32_t s = 0; s < LIN_WINDOW; s++) {
        const uint32_t entry = h->windows[state.limit].slots[s];
        uint32_t value = state.value;
        if (entry == SLOT_FREE || (state.taken >> s & 1) != 0 ||
            !apply(h, op_of(h, entry), model, ctx, &value))
            continue;
        /* With no response and nothing changed, it needs no place here. */
        if (value != state.value || op_of(h, entry)->returned != LIN_NEVER)
            next[count++] = take(h, state, s, value);
    }
    return count;
}

/* Whether the history has an order. If not, *stuck is the entry that no
 * state got past. */
static bool search(struct history *h, lin_model model, void *ctx,
                   uint32_t *stuck)
{
    const struct lin_value absent = {0};
    struct state first = {0, 0, set_add(&h->values, &absent)};
    uint32_t *pending = NULL; /* A stack of states still to expand. */
    size_t capacity = 0;
    size_t depth = 0;
    uint32_t furthest = 0;
    struct state next[LIN_WINDOW] = {first};
    uint32_t count = 1;
    for (;;) {
        struct state state;
        if (depth + count > capacity) {
            capacity = capacity * 2 + LIN_WINDOW;
            CHECK(capacity <= SIZE_MAX / sizeof(*pending));
            pending = realloc(pending, capacity * sizeof(*pending));
            CHECK(pending != NULL);
        }
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t seen = h->states.count;
            const uint32_t number = set_add(&h->states, &next[i]);
            if (next[i].limit > furthest)
                furthest = next[i].limit;
            if (number == seen)
                pending[depth++] = number;
        }
        if (furthest == h->completed || depth == 0)
            break;
        memcpy(&state, set_item(&h->states, pending[--depth]), sizeof(state));
        count = successors(h, state, model, ctx, next);
    }
    free(pending);
    if (furthest == h->completed)
        return true;
    *stuck = h->returns[furthest];
    return false;
}

int lin_check(const struct lin_op *ops, size_t count, lin_model model,
              void *ctx, struct lin_failure *failure)
{
    struct entry *entries;
    uint32_t *slots;
    size_t n;
    int result = 0;
    if (count == 0)
        return 0;
    for (size_t i = 0; i < count; i++)
        check_op(&ops[i]);
    entries = sort_entries(ops, count);
    slots = allocate(count, sizeof(*slots));
    for (size_t at = 0; at < count && result == 0; at += n) {
        struct lin_failure past;
        n = key_count(&entries[at], count - at);
        if (!assign_slots(&entries[at], n, &slots[at], &past)) {
            *failure = past;
            result = -1;
        }
    }
    for (size_t at = 0; at < count && result == 0; at += n) {
        struct history h;
        uint32_t stuck = 0;
        n = key_count(&entries[at], count - at);
        history_init(&h, &entries[at], n, &slots[at]);
        if (!search(&h, model, ctx, &stuck)) {
            *failure = (struct lin_failure){entries[at].op->key,
                                            entries[at + stuck].index, 0};
            result = 1;
        }
        history_free(&h);
    }
    free(slots);
    free(entries);
    return result;
}

void lin_print(FILE *out, const struct lin_op *ops, size_t count, uint32_t key)
{
    struct entry *entries;
    if (count == 0)
        return;
    entries = sort_entries(ops, count);
    for (size_t i = 0; i < count; i++) {
        const struct lin_op *op = entries[i].op;
        if (op->key != key)
            continue;
        fprintf(out, "key %" PRIu32 " op %zu: [%" PRIu64 ", ", key,
                entries[i].index, op->invoked);
        if (op->returned == LIN_NEVER)
            fprintf(out, "never] %s\n", op->command);
        else if (!op->known)
            fprintf(out, "%" PRIu64 "] %s -> unknown\n", op->returned,
                    op->command);
        else
            fprintf(out, "%" PRIu64 "] %s -> %s (code %" PRId32 ")\n",
                    op->returned, op->command, op->result, op->code);
    }
    free(entries);
}
