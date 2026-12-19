#define _POSIX_C_SOURCE 200809L /* open_memstream */

#include "config.h"

#include "lib/check.h"
#include "lib/linearize.h"
#include "lib/random.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The linearizability checker of tests/lib/linearize, over a register with
 * the semantics of tests/lib/kv_application.c: histories written by hand, one
 * for each rule of its header; small random histories that a search with no
 * shortcut judges too; and long ones made from a sequential execution, then
 * spoilt.
 *
 * Arguments: SEED [OPERATIONS], the first seed of the random histories
 * (default 1) and the length of the long ones (default 300).
 */

enum {
    LONG_SEEDS = 6,
    SMALL_SEEDS = 4,
    SMALL_HISTORIES = 500, /* Per seed. */
    SMALL_OPS = 7,
    STEADY_MAX = 12, /* Open at once on a key, after the first window. */
    NEVER_MAX = 3    /* Unanswered operations per key of a long history. */
};

#define NEVER LIN_NEVER
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

/* "set k v", "get k", "del k" and "incr k". The register ignores the key: the
 * checker keeps one value per key. An incr of text that is no integer fails
 * with code -1 and changes nothing. */
static void register_model(void *ctx, const struct lin_value *before,
                           const char *command, struct lin_value *after,
                           char result[LIN_TEXT], int32_t *code)
{
    uint64_t *calls = ctx;
    ++*calls;
    *after = *before;
    *code = 0;
    if (strncmp(command, "set ", 4) == 0) {
        const char *value = strchr(command + 4, ' ');
        CHECK(value != NULL);
        after->present = true;
        snprintf(after->text, LIN_TEXT, "%s", value + 1);
        snprintf(result, LIN_TEXT, "%s", value + 1);
    } else if (strncmp(command, "get ", 4) == 0) {
        snprintf(result, LIN_TEXT, "%s",
                 before->present ? before->text : "(nil)");
    } else if (strncmp(command, "del ", 4) == 0) {
        after->present = false;
        snprintf(result, LIN_TEXT, "%d", before->present ? 1 : 0);
    } else {
        char *end = NULL;
        long long number =
            before->present ? strtoll(before->text, &end, 10) : 0;
        CHECK(strncmp(command, "incr ", 5) == 0);
        if (before->present && (end == before->text || *end != '\0')) {
            snprintf(result, LIN_TEXT, "not an integer");
            *code = -1;
            return;
        }
        after->present = true;
        snprintf(after->text, LIN_TEXT, "%lld", number + 1);
        snprintf(result, LIN_TEXT, "%lld", number + 1);
    }
}

/* An operation on key 0, unless the test changes it; result NULL: unknown. */
static struct lin_op op(uint64_t invoked, uint64_t returned,
                        const char *command, const char *result)
{
    struct lin_op made = {
        .invoked = invoked, .returned = returned, .known = result != NULL};
    snprintf(made.command, LIN_TEXT, "%s", command);
    snprintf(made.result, LIN_TEXT, "%s", result == NULL ? "" : result);
    return made;
}

static struct lin_op on_key(uint32_t key, struct lin_op made)
{
    made.key = key;
    return made;
}

static int check(const struct lin_op *ops, size_t count,
                 struct lin_failure *failure)
{
    uint64_t calls = 0;
    *failure = (struct lin_failure){UINT32_MAX, SIZE_MAX, UINT32_MAX};
    return lin_check(ops, count, register_model, &calls, failure);
}

/* `line` is the caller's: the checks here are shared. */
static void accepts(const struct lin_op *ops, size_t count, int line)
{
    struct lin_failure failure;
    const int result = check(ops, count, &failure);
    if (result != 0) {
        fprintf(stderr, "history at line %d gives %d:\n", line, result);
        lin_print(stderr, ops, count, failure.key);
    }
    CHECK(result == 0);
    CHECK(failure.key == UINT32_MAX && failure.op == SIZE_MAX);
}

/* The history is refused, and the failure names the operation `stuck`. */
static void refuses(const struct lin_op *ops, size_t count, size_t stuck,
                    int line)
{
    struct lin_failure failure;
    const int result = check(ops, count, &failure);
    if (result != 1 || failure.op != stuck) {
        fprintf(stderr, "history at line %d gives %d, op %zu:\n", line, result,
                failure.op);
        lin_print(stderr, ops, count, ops[stuck].key);
    }
    CHECK(result == 1);
    CHECK(failure.op == stuck);
    CHECK(failure.key == ops[stuck].key);
    CHECK(failure.open == 0);
}

#define ACCEPTS(...)                                                           \
    do {                                                                       \
        const struct lin_op ops_[] = {__VA_ARGS__};                            \
        accepts(ops_, COUNT(ops_), __LINE__);                                  \
    } while (0)
#define REFUSES(stuck, ...)                                                    \
    do {                                                                       \
        const struct lin_op ops_[] = {__VA_ARGS__};                            \
        refuses(ops_, COUNT(ops_), stuck, __LINE__);                           \
    } while (0)

/* One operation at a time: results and codes are the model's. */
static void sequential(void)
{
    struct lin_op failed = op(13, 14, "incr k", "not an integer");
    failed.code = -1;
    accepts(NULL, 0, __LINE__);
    ACCEPTS(op(1, 2, "get k", "(nil)"), op(3, 4, "incr k", "1"),
            op(5, 6, "incr k", "2"), op(7, 8, "del k", "1"),
            op(9, 10, "del k", "0"), op(11, 12, "set k a", "a"), failed,
            op(15, 16, "get k", "a"));
    /* In any order of the array. */
    ACCEPTS(op(5, 6, "get k", "a"), op(1, 2, "get k", "(nil)"),
            op(3, 4, "set k a", "a"));
    /* The right result with another code. */
    failed.code = 0;
    REFUSES(1, op(11, 12, "set k a", "a"), failed);
}

static void concurrent_get(void)
{
    ACCEPTS(op(1, 4, "set k a", "a"), op(2, 3, "get k", "a"));
    ACCEPTS(op(1, 4, "set k a", "a"), op(2, 3, "get k", "(nil)"));
    REFUSES(1, op(1, 4, "set k a", "a"), op(2, 3, "get k", "b"));
    /* Two gets, one after the other, can't see the set come and go. */
    REFUSES(2, op(1, 9, "set k a", "a"), op(2, 3, "get k", "a"),
            op(4, 5, "get k", "(nil)"));
}

static void stale_read(void)
{
    REFUSES(2, op(1, 2, "set k a", "a"), op(3, 4, "set k b", "b"),
            op(5, 6, "get k", "a"));
    ACCEPTS(op(1, 2, "set k a", "a"), op(3, 5, "set k b", "b"),
            op(4, 6, "get k", "a"));
}

/* With no response, an operation takes effect after its invocation or never,
 * and once. */
static void no_response(void)
{
    ACCEPTS(op(1, NEVER, "set k a", NULL), op(5, 6, "get k", "a"));
    ACCEPTS(op(1, NEVER, "set k a", NULL), op(5, 6, "get k", "(nil)"),
            op(7, 8, "get k", "a"));
    ACCEPTS(op(1, NEVER, "set k a", NULL), op(5, 6, "get k", "(nil)"));
    ACCEPTS(op(1, NEVER, "set k a", NULL));
    REFUSES(0, op(1, 2, "get k", "a"), op(3, NEVER, "set k a", NULL));
    REFUSES(2, op(1, NEVER, "incr k", NULL), op(2, 3, "incr k", "2"),
            op(4, 5, "incr k", "4"));
    /* What it claims to have answered is not compared. */
    struct lin_op claimed = op(1, NEVER, "set k a", "b");
    ACCEPTS(claimed, op(5, 6, "get k", "a"));
}

/* A completed operation with an unknown result took effect by its return. */
static void unknown_result(void)
{
    ACCEPTS(op(1, 2, "set k a", NULL), op(3, 4, "get k", "a"));
    ACCEPTS(op(1, 3, "set k a", NULL), op(2, 4, "get k", "(nil)"));
    REFUSES(1, op(1, 2, "set k a", NULL), op(3, 4, "get k", "(nil)"));
    REFUSES(2, op(1, 2, "set k a", "a"), op(3, 4, "set k b", NULL),
            op(5, 6, "get k", "a"));
}

static void concurrent_incr(void)
{
    ACCEPTS(op(1, 4, "incr k", "1"), op(2, 3, "incr k", "2"));
    ACCEPTS(op(1, 4, "incr k", "2"), op(2, 3, "incr k", "1"));
    ACCEPTS(op(1, 3, "incr k", "2"), op(2, 4, "incr k", "1"));
    REFUSES(1, op(3, 4, "incr k", "1"), op(1, 2, "incr k", "2"));
    const struct lin_op ops[] = {op(1, 3, "incr k", "1"),
                                 op(2, 4, "incr k", "1"),
                                 op(5, 6, "incr k", "2")};
    struct lin_failure failure;
    CHECK(check(ops, COUNT(ops), &failure) == 1);
    CHECK(failure.key == 0 && failure.op < 2);
}

/* Each key starts absent and is judged alone; a failure names its own. */
static void keys_apart(void)
{
    struct lin_op ops[] = {
        on_key(7, op(1, 4, "set x a", "a")),
        on_key(2, op(2, 3, "incr y", "1")),
        on_key(7, op(5, 8, "get x", "a")),
        on_key(2, op(6, 7, "incr y", "2")),
        on_key(2, op(9, 12, "get y", "2")),
        on_key(7, op(10, 11, "del x", "1")),
    };
    accepts(ops, COUNT(ops), __LINE__);
    ops[5] = on_key(7, op(10, 11, "del x", "0"));
    refuses(ops, COUNT(ops), 5, __LINE__);
}

/* An operation invoked when another returns may come before it. */
static void equal_times(void)
{
    ACCEPTS(op(1, 2, "set k a", "a"), op(2, 3, "get k", "(nil)"));
    REFUSES(1, op(1, 2, "set k a", "a"), op(3, 4, "get k", "(nil)"));
    ACCEPTS(op(2, 2, "get k", "a"), op(2, 2, "set k a", "a"));
}

/* The window counts the operations of one key open at one instant, those
 * that return at it and those never answered included. */
static void window(void)
{
    struct lin_op ops[LIN_WINDOW + 2];
    struct lin_failure failure;
    const size_t last = LIN_WINDOW;
    char text[LIN_TEXT];
    for (uint32_t i = 0; i < LIN_WINDOW; i++) {
        snprintf(text, sizeof(text), "%" PRIu32, LIN_WINDOW - i);
        ops[i] = on_key(3, op(i + 1, 100 + i, "incr k", text));
    }
    accepts(ops, LIN_WINDOW, __LINE__);

    ops[last] = on_key(3, op(100, 200, "get k", "16"));
    CHECK(check(ops, last + 1, &failure) == -1);
    CHECK(failure.key == 3 && failure.open == LIN_WINDOW + 1);
    CHECK(failure.op == last);
    ops[last].invoked = 101;
    accepts(ops, last + 1, __LINE__);
    snprintf(ops[last].result, LIN_TEXT, "17");
    refuses(ops, last + 1, last, __LINE__);
    ops[last] = on_key(4, op(100, 200, "get j", "(nil)"));
    accepts(ops, last + 1, __LINE__);

    /* It counts every one, and comes before another key's failure. */
    ops[last] = on_key(3, op(50, NEVER, "get k", NULL));
    ops[last + 1] = on_key(3, op(60, NEVER, "get k", NULL));
    CHECK(check(ops, last + 2, &failure) == -1);
    CHECK(failure.key == 3 && failure.open == LIN_WINDOW + 2);
    ops[last + 1] = on_key(1, op(1, 2, "get j", "never set"));
    CHECK(check(ops, last + 2, &failure) == -1);
    CHECK(failure.key == 3 && failure.open == LIN_WINDOW + 1);
}

static void prints(void)
{
    static const char expected[] = "key 5 op 2: [1, 4] set k a -> a (code 0)\n"
                                   "key 5 op 0: [2, 3] del k -> unknown\n"
                                   "key 5 op 3: [6, never] incr k\n";
    const struct lin_op ops[] = {on_key(5, op(2, 3, "del k", NULL)),
                                 on_key(6, op(1, 2, "get j", "1")),
                                 on_key(5, op(1, 4, "set k a", "a")),
                                 on_key(5, op(6, NEVER, "incr k", NULL))};
    char *text = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    CHECK(out != NULL);
    lin_print(out, ops, 0, 5);
    lin_print(out, ops, COUNT(ops), 5);
    CHECK(fclose(out) == 0);
    CHECK(strcmp(text, expected) == 0);
    free(text);
}

/* --- small histories against a search with no shortcut ----------------- */

/* The definition itself: some order of the operations not in `taken` that
 * respects real time gives the results known. */
static bool placeable(const struct lin_op *ops, size_t count, uint32_t taken,
                      const struct lin_value *value)
{
    uint64_t limit = NEVER;
    for (size_t i = 0; i < count; i++)
        if ((taken >> i & 1) == 0 && ops[i].returned < limit)
            limit = ops[i].returned;
    if (limit == NEVER)
        return true;
    for (size_t i = 0; i < count; i++) {
        struct lin_value after;
        char result[LIN_TEXT] = {0};
        int32_t code = 0;
        uint64_t calls = 0;
        if ((taken >> i & 1) != 0 || ops[i].invoked > limit)
            continue;
        register_model(&calls, value, ops[i].command, &after, result, &code);
        if (ops[i].returned != NEVER && ops[i].known &&
            (code != ops[i].code || strcmp(result, ops[i].result) != 0))
            continue;
        if (placeable(ops, count, taken | UINT32_C(1) << i, &after))
            return true;
    }
    return false;
}

/* Commands, results and times from so few choices that both verdicts and
 * equal times are common. */
static void small_histories(uint64_t seed)
{
    static const char *const commands[] = {"set k 1", "set k 2", "get k",
                                           "get k",   "del k",   "incr k"};
    static const char *const results[] = {"1", "2", "3", "(nil)"};
    const struct lin_value absent = {0};
    struct test_random random;
    uint32_t verdicts[2] = {0, 0};
    test_random_seed(&random, seed, 1);
    for (uint32_t n = 0; n < SMALL_HISTORIES; n++) {
        struct lin_op ops[SMALL_OPS];
        struct lin_failure failure;
        const size_t count = 2 + test_random_bounded(&random, SMALL_OPS - 1);
        bool expected;
        int result;
        for (size_t i = 0; i < count; i++) {
            const uint32_t c = test_random_bounded(&random, COUNT(commands));
            const uint64_t invoked = test_random_bounded(&random, 12);
            const uint64_t span = test_random_bounded(&random, 8);
            const uint32_t fate = test_random_bounded(&random, 8);
            const char *answer =
                c < 2    ? commands[c] + 6
                : c == 4 ? (test_random_bounded(&random, 2) == 0 ? "0" : "1")
                         : results[test_random_bounded(&random, 4)];
            ops[i] = op(invoked, fate == 0 ? NEVER : invoked + span,
                        commands[c], fate < 2 ? NULL : answer);
        }
        expected = placeable(ops, count, 0, &absent);
        result = check(ops, count, &failure);
        if (result != (expected ? 0 : 1)) {
            fprintf(stderr, "seed %" PRIu64 " small history %" PRIu32 ":\n",
                    seed, n);
            lin_print(stderr, ops, count, 0);
        }
        CHECK(result == (expected ? 0 : 1));
        verdicts[expected ? 0 : 1]++;
    }
    CHECK(verdicts[0] > SMALL_HISTORIES / 10);
    CHECK(verdicts[1] > SMALL_HISTORIES / 10);
}

/* --- long histories ----------------------------------------------------- */

struct open_op {
    size_t op;
    bool applied;
};

/* One key of a long history as it is made. */
struct key {
    struct lin_value value;
    struct open_op open[LIN_WINDOW];
    uint32_t count;
    uint32_t limit;  /* Most open at once, now. */
    uint32_t steady; /* The limit once the first was reached; 0: it was. */
    uint32_t nevers;
};

/* Takes the operation's effect on its key, now. */
static void execute(struct key *key, struct open_op *open, struct lin_op *made)
{
    struct lin_value after;
    uint64_t calls = 0;
    register_model(&calls, &key->value, made->command, &after, made->result,
                   &made->code);
    key->value = after;
    open->applied = true;
}

static void invoke(struct test_random *random, struct key *key, uint32_t number,
                   size_t at, uint64_t now, struct lin_op *made)
{
    const uint32_t verb = test_random_bounded(random, 8);
    *made = (struct lin_op){.key = number, .invoked = now, .known = true};
    if (verb < 3)
        snprintf(made->command, LIN_TEXT, "set k%" PRIu32 " %zu", number,
                 at * 1000);
    else
        snprintf(made->command, LIN_TEXT, "%s k%" PRIu32,
                 verb < 5   ? "get"
                 : verb < 6 ? "del"
                            : "incr",
                 number);
    key->open[key->count++] = (struct open_op){at, false};
}

/* The operation answers, or turns out never to: then it may not have taken
 * effect, and it stays open. */
static void settle(struct test_random *random, struct key *key, uint32_t slot,
                   uint64_t now, struct lin_op *made)
{
    if (key->nevers < NEVER_MAX && key->nevers + 2 < key->limit &&
        test_random_bounded(random, 16) == 0) {
        made->returned = NEVER;
        key->nevers++;
        key->limit--;
    } else {
        if (!key->open[slot].applied)
            execute(key, &key->open[slot], made);
        made->returned = now;
        made->known = test_random_bounded(random, 16) != 0;
    }
    if (made->returned == NEVER || !made->known) {
        made->code = 0;
        memset(made->result, 0, LIN_TEXT);
    }
    key->open[slot] = key->open[--key->count];
}

/* Makes `count` operations on `keys` keys. Each takes its effect at one
 * moment between its invocation and its response, so the moments' order is
 * a linearization. Each key first opens the whole window. */
static void generate(struct test_random *random, struct lin_op *ops,
                     size_t count, struct key *keys, uint32_t key_count)
{
    size_t made = 0;
    uint64_t now = 0;
    uint32_t open = 0;
    for (uint32_t k = 0; k < key_count; k++)
        keys[k] =
            (struct key){.limit = LIN_WINDOW,
                         .steady = 1 + test_random_bounded(random, STEADY_MAX)};
    while (made < count || open > 0) {
        const uint32_t number = test_random_bounded(random, key_count);
        struct key *key = &keys[number];
        const uint32_t action = test_random_bounded(random, 8);
        now++;
        if (key->count == key->limit && key->steady != 0) {
            key->limit = key->steady;
            key->steady = 0;
        }
        if ((action < 4 || key->steady != 0) && made < count &&
            key->count < key->limit) {
            invoke(random, key, number, made, now, &ops[made]);
            made++;
            open++;
        } else if (key->count > 0) {
            const uint32_t slot = test_random_bounded(random, key->count);
            struct lin_op *chosen = &ops[key->open[slot].op];
            if (action < 6 && !key->open[slot].applied) {
                execute(key, &key->open[slot], chosen);
            } else {
                settle(random, key, slot, now, chosen);
                open--;
            }
        }
    }
}

static void long_history(uint64_t seed, size_t count)
{
    struct lin_op *ops = calloc(count, sizeof(*ops));
    struct test_random random;
    struct key keys[3];
    struct lin_failure failure;
    size_t spoilt;
    int result;
    CHECK(ops != NULL);
    test_random_seed(&random, seed, 2);
    generate(&random, ops, count, keys, 1 + test_random_bounded(&random, 3));
    result = check(ops, count, &failure);
    if (result != 0) {
        fprintf(stderr, "seed %" PRIu64 ": %d, stuck at op %zu:\n", seed,
                result, failure.op);
        lin_print(stderr, ops, count, failure.key);
    }
    CHECK(result == 0);

    do
        spoilt = test_random_bounded(&random, (uint32_t)count);
    while (!ops[spoilt].known || ops[spoilt].returned == NEVER);
    snprintf(ops[spoilt].result, LIN_TEXT, "never written");
    result = check(ops, count, &failure);
    if (result != 1 || failure.key != ops[spoilt].key) {
        fprintf(stderr, "seed %" PRIu64 ": %d with op %zu spoilt:\n", seed,
                result, spoilt);
        lin_print(stderr, ops, count, ops[spoilt].key);
    }
    CHECK(result == 1);
    CHECK(failure.key == ops[spoilt].key);
    free(ops);
}

int main(int argc, char **argv)
{
    uint64_t seed = 1;
    size_t count = 300;
    if (argc > 1)
        seed = strtoull(argv[1], NULL, 0);
    if (argc > 2)
        count = strtoul(argv[2], NULL, 0);
    CHECK(count >= 10 && count <= UINT32_MAX);
    sequential();
    concurrent_get();
    stale_read();
    no_response();
    unknown_result();
    concurrent_incr();
    keys_apart();
    equal_times();
    window();
    prints();
    printf("linearize seed %" PRIu64 "\n", seed);
    for (uint64_t i = 0; i < SMALL_SEEDS; i++)
        small_histories(seed + i);
    for (uint64_t i = 0; i < LONG_SEEDS; i++)
        long_history(seed + i, count);
    return 0;
}
