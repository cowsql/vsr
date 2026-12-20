#include "config.h"

#include "kv-app.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* The longest result: gets of keys of the greatest size, whose lists are full
 * of integers of 20 characters. */
_Static_assert(KV_OPERATIONS * (sizeof("get ") - 1 + KV_KEY_BYTES +
                                KV_INTEGERS *
                                    (sizeof(" -9223372036854775808") - 1)) +
                       (KV_OPERATIONS - 1) * (sizeof("; ") - 1) <
                   KV_RESULT_BYTES,
               "a result can pass KV_RESULT_BYTES");

/* -------------------------------------------------------------------------
 * The text of a transaction
 * ---------------------------------------------------------------------- */

struct text {
    const char *bytes;
    size_t size;
};

struct operation {
    bool append;
    struct text source; /* The operation as the command has it. */
    struct text key;
    int64_t integer; /* append only */
};

/* Each take_* moves past what it names at the front of the text, or returns
 * false. */

static bool take(struct text *in, const char *word)
{
    size_t size = strlen(word);

    if (in->size < size || memcmp(in->bytes, word, size) != 0) {
        return false;
    }
    in->bytes += size;
    in->size -= size;
    return true;
}

static bool digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool key_character(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || digit(c) ||
           c == '-' || c == '_' || c == '.';
}

static bool take_key(struct text *in, struct text *key)
{
    key->bytes = in->bytes;
    key->size = 0;
    while (in->size > 0 && key_character(in->bytes[0])) {
        in->bytes++;
        in->size--;
        key->size++;
    }
    return key->size >= 1 && key->size <= KV_KEY_BYTES;
}

static bool take_integer(struct text *in, int64_t *integer)
{
    bool negative = take(in, "-");
    uint64_t limit = (uint64_t)INT64_MAX + (negative ? 1 : 0);
    uint64_t value = 0;

    if (take(in, "0")) {
        /* A digit after it is left for the caller to stumble on. */
        *integer = 0;
        return !negative;
    }
    if (in->size == 0 || !digit(in->bytes[0])) {
        return false;
    }
    while (in->size > 0 && digit(in->bytes[0])) {
        uint64_t next = (uint64_t)(in->bytes[0] - '0');

        if (value > (limit - next) / 10) {
            return false;
        }
        value = value * 10 + next;
        in->bytes++;
        in->size--;
    }
    /* The value is at least 1, and -INT64_MIN is no int64_t. */
    *integer = negative ? -(int64_t)(value - 1) - 1 : (int64_t)value;
    return true;
}

static bool take_operation(struct text *in, struct operation *operation)
{
    memset(operation, 0, sizeof(*operation));
    operation->source.bytes = in->bytes;
    if (take(in, "append ")) {
        operation->append = true;
        if (!take_key(in, &operation->key) || !take(in, " ") ||
            !take_integer(in, &operation->integer)) {
            return false;
        }
    } else if (!take(in, "get ") || !take_key(in, &operation->key)) {
        return false;
    }
    operation->source.size = (size_t)(in->bytes - operation->source.bytes);
    return true;
}

/* The number of operations, or 0 for a syntax error. */
static uint32_t parse(const char *command, size_t size,
                      struct operation operations[KV_OPERATIONS])
{
    struct text in = {command, size};
    uint32_t count = 0;

    do {
        if (count == KV_OPERATIONS ||
            !take_operation(&in, &operations[count])) {
            return 0;
        }
        count++;
    } while (take(&in, "; "));
    return in.size == 0 ? count : 0;
}

/* -------------------------------------------------------------------------
 * The map: open addressing with linear probing
 * ---------------------------------------------------------------------- */

/* The key's slot, or the free one where it would go. */
static struct kv_list *find(struct kv_map *map, struct text key)
{
    uint32_t hash = UINT32_C(2166136261); /* FNV-1a */

    for (size_t i = 0; i < key.size; ++i) {
        hash = (hash ^ (unsigned char)key.bytes[i]) * UINT32_C(16777619);
    }
    for (uint32_t i = hash % KV_SLOTS;; i = (i + 1) % KV_SLOTS) {
        struct kv_list *list = &map->slots[i];

        if (list->count == 0 || (list->key_size == key.size &&
                                 memcmp(list->key, key.bytes, key.size) == 0)) {
            return list;
        }
    }
}

/* The list that took the integer, or NULL at a limit. */
static struct kv_list *append(struct kv_map *map,
                              const struct operation *operation)
{
    struct kv_list *list = find(map, operation->key);

    if (list->count == KV_INTEGERS ||
        (list->count == 0 && map->keys == KV_KEYS)) {
        return NULL;
    }
    if (list->count == 0) {
        list->key_size = (uint32_t)operation->key.size;
        memcpy(list->key, operation->key.bytes, operation->key.size);
        map->keys++;
    }
    list->integers[list->count++] = operation->integer;
    return list;
}

/* Takes back the newest append of all. Undone in that order, a key that goes
 * was the last one to come, so no other key was placed past its slot. */
static void undo_append(struct kv_map *map, struct kv_list *list)
{
    list->count--;
    if (list->count == 0) {
        map->keys--;
    }
}

void kv_reset(struct kv_map *map)
{
    memset(map, 0, sizeof(*map));
}

/* -------------------------------------------------------------------------
 * Execution
 * ---------------------------------------------------------------------- */

static char *put(char *out, const char *bytes, size_t size)
{
    memcpy(out, bytes, size);
    return out + size;
}

enum kv_code kv_execute(struct kv_map *map, const char *command, size_t size,
                        char *result, size_t *result_size)
{
    struct operation operations[KV_OPERATIONS];
    struct kv_list *appended[KV_OPERATIONS];
    uint32_t appends = 0;
    uint32_t count = parse(command, size, operations);
    char *out = result;

    *result_size = 0;
    if (count == 0) {
        return KV_SYNTAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const struct operation *operation = &operations[i];

        if (i > 0) {
            out = put(out, "; ", 2);
        }
        out = put(out, operation->source.bytes, operation->source.size);
        if (operation->append) {
            struct kv_list *list = append(map, operation);

            if (list == NULL) {
                while (appends > 0) {
                    undo_append(map, appended[--appends]);
                }
                return KV_LIMIT;
            }
            appended[appends++] = list;
        } else {
            const struct kv_list *list = find(map, operation->key);

            for (uint32_t j = 0; j < list->count; ++j) {
                out += snprintf(out, KV_RESULT_BYTES - (size_t)(out - result),
                                " %" PRId64, list->integers[j]);
            }
        }
    }
    *result_size = (size_t)(out - result);
    return KV_EXECUTED;
}
