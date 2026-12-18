#ifndef VSR_TEST_LINEARIZE_H
#define VSR_TEST_LINEARIZE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * A linearizability checker for key-value histories, key by key, against a
 * sequential model of one key's value that the caller passes. The search is
 * Wing and Gong's with Lowe's memoization: it visits each set of operations
 * taken with each value they leave once. docs/design/harnesses.md describes
 * it.
 *
 * The window is the only bound: a key may have any number of operations and
 * of distinct values. Time and memory grow with the operations, and at worst
 * exponentially with those open at once.
 */

#define LIN_TEXT 64u   /* Bytes of a command, value or result, NUL included. */
#define LIN_WINDOW 16u /* Most operations of one key open at once. */
#define LIN_NEVER UINT64_MAX /* `returned` of an operation with no response. */

/* One key's value: absent, or text. */
struct lin_value {
    bool present;
    char text[LIN_TEXT];
};

/* The sequential model: what `command` does to one key's value, and the
 * result and code it gives. Pure: the same inputs, the same outputs. `after`,
 * `result` and `code` come zeroed: an absent value, no text and code 0. */
typedef void (*lin_model)(void *ctx, const struct lin_value *before,
                          const char *command, struct lin_value *after,
                          char result[LIN_TEXT], int32_t *code);

struct lin_op {
    uint32_t key;      /* Operations of different keys are checked apart. */
    uint64_t invoked;  /* When the client began it. */
    uint64_t returned; /* When its response arrived, not before `invoked`;
                          LIN_NEVER: none came, and it took effect once at some
                          time after `invoked`, or never. */
    bool known;        /* Its result and code are known; false: it completed
                          with a result unknown. Unused with LIN_NEVER. */
    char command[LIN_TEXT];
    char result[LIN_TEXT];
    int32_t code;
};

struct lin_failure {
    uint32_t key;  /* The key whose history failed. */
    size_t op;     /* Index in the caller's array of an operation the search
                      could not place, for the message; with -1, of one whose
                      invocation opened the most. */
    uint32_t open; /* With -1: the most operations it found open at once;
                      with 1: 0. */
};

/* Whether every key's operations, starting from an absent value, have a
 * sequential order that respects real time (an operation precedes another
 * when it returned strictly before the other was invoked; equal times are
 * concurrent), in which each operation that took effect has the model's
 * result and code when they are known. Returns 0 when linearizable, 1 when
 * not, and -1 when a key has more than LIN_WINDOW operations open at one
 * instant (an operation is open from `invoked` to `returned`, both included);
 * fills *failure on 1 and -1. A key past the window gives -1 whatever the
 * other keys hold; otherwise the lowest key that fails is named. `ops` may be
 * in any order and is not changed. */
int lin_check(const struct lin_op *ops, size_t count, lin_model model,
              void *ctx, struct lin_failure *failure);
/* Prints the operations of `key`, in invocation order, one per line. */
void lin_print(FILE *out, const struct lin_op *ops, size_t count, uint32_t key);

#endif /* VSR_TEST_LINEARIZE_H */
