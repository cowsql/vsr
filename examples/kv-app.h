#ifndef KV_APP_H
#define KV_APP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The replicated application: a map from keys to lists of integers.
 *
 * A command is one transaction, as text:
 *
 *     transaction = operation *3( "; " operation )
 *     operation   = "append " KEY " " INTEGER / "get " KEY
 *
 * KEY is 1 to 32 letters, digits, "-", "_" or ".". INTEGER is a signed 64-bit
 * decimal in its one shortest form. The result repeats the operations, each get
 * followed by " " INTEGER for each integer of its list, oldest first:
 *
 *     append x 1; get x; append y -7; get z
 *     append x 1; get x 1; append y -7; get z
 *
 * Every replica executes the same commands in the same order, so everything
 * here depends on the map and the command alone: no clock, no randomness, no
 * address, no allocation that could fail on one replica and not on another.
 */

#define KV_OPERATIONS 4u
#define KV_KEYS 4096u
#define KV_INTEGERS 50u
#define KV_KEY_BYTES 32u
#define KV_COMMAND_BYTES 256u
#define KV_RESULT_BYTES 4352u

/* vsr_value.code. Both failures leave the map as it was. */
enum kv_code {
    KV_EXECUTED,
    KV_SYNTAX, /* Not a transaction. */
    KV_LIMIT   /* It would pass KV_KEYS or KV_INTEGERS. */
};

struct kv_list {
    int64_t integers[KV_INTEGERS];
    uint32_t count; /* 0: the slot is free, since no key has an empty list. */
    uint32_t key_size;
    char key[KV_KEY_BYTES];
};

/* Half of the slots stay free, so a search always ends. */
#define KV_SLOTS (2 * KV_KEYS)

struct kv_map {
    struct kv_list slots[KV_SLOTS];
    uint32_t keys;
};

/* Back to the state before the first command. */
void kv_reset(struct kv_map *map);

/* Executes one command. Writes at most KV_RESULT_BYTES at result, and their
 * number at *result_size: 0 unless KV_EXECUTED. */
enum kv_code kv_execute(struct kv_map *map, const char *command, size_t size,
                        char *result, size_t *result_size);

#endif /* KV_APP_H */
