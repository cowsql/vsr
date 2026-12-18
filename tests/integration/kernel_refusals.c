#include "config.h"

#include "io/slots.h"
#include "lib/check.h"
#include "lib/io_world.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The sweep of docs/design/decisions/errno-classes: real engines, cores and
 * stores on three simulated nodes, one replica each, driven by
 * tests/lib/io_world, while the kernel refuses the engine's work with each
 * errno of the shortage and the environment lists.
 *
 * - test_records: rules fail, with the errno, every counted completion of
 *   the link module's records, the listeners' and the slot clears' (slot
 *   kinds LISTEN, CONNECT, RECV, SEND, SHUTDOWN and FILES) of every node for
 *   a span of world time. The store's and the snapshot module's records keep
 *   their own classes, and PROVIDE stays fatal, so neither is touched.
 * - test_submissions: every engine submission of the primary's node, then of
 *   every node, is refused with the errno for a span, once with nothing
 *   taken and once after a prefix that ends at a chain boundary.
 * - test_links, test_links_listeners and test_links_unreached: the dial
 *   side (CONNECT, and the SENDs and RECVs that carry the handshake) of
 *   every node fails, in the second the listeners too, and in the third no
 *   node reaches another, so that a CONNECT hangs; each long enough for the
 *   backoff to reach its cap. From the fault's end every node is linked to
 *   every peer again within the bound of io/link.md "Dialing and
 *   LINK_WANTED", plus the listener's own capped backoff in the second.
 * - test_programming: -EINVAL on a listener's setup stops that engine.
 *
 * At every iteration of every node (iow.iterated) no engine but the one
 * test_programming stops has its failure set, and `waiting` never shows a
 * shortage. After each span the group commits a new request and the answers
 * check against the history.
 *
 * The errnos are written here from the decision's table, not taken from
 * src/io/errors.h, so that the sweep holds the classification to it.
 *
 * IOW_TEST=name runs one test; IOW_ERRNO=name (ENOMEM, ...) sweeps one
 * errno; IOW_SEED=n changes every test's seed; IOW_TRACE=1 prints the
 * simulation's trace and every iteration.
 */

struct named_errno {
    int value;
    const char *name;
};

#define NAMED(e) {e, #e}

static const struct named_errno shortage[] = {
    NAMED(ENOMEM), NAMED(ENOBUFS), NAMED(EAGAIN), NAMED(EBUSY),
    NAMED(EINTR),  NAMED(EMFILE),  NAMED(ENFILE),
};

static const struct named_errno environment[] = {
    NAMED(EADDRINUSE),   NAMED(EADDRNOTAVAIL), NAMED(EACCES),
    NAMED(EPERM),        NAMED(EROFS),         NAMED(ENOSPC),
    NAMED(EDQUOT),       NAMED(EIO),           NAMED(ENODEV),
    NAMED(ENOENT),       NAMED(ENETDOWN),      NAMED(ENETUNREACH),
    NAMED(ENONET),       NAMED(EHOSTDOWN),     NAMED(EHOSTUNREACH),
    NAMED(ECONNREFUSED), NAMED(ECONNRESET),    NAMED(ECONNABORTED),
    NAMED(ETIMEDOUT),    NAMED(EPIPE),         NAMED(ESHUTDOWN),
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SPAN_NS (300 * IOW_MS)
#define FOREVER 1000000u /* A rule's count: more than any span marks. */

static uint64_t seed_base;

static uint64_t seed(uint64_t own)
{
    return seed_base != 0 ? seed_base * 1000u + own : own;
}

/* IOW_ERRNO=name sweeps that errno alone. */
static bool swept(const struct named_errno *e)
{
    const char *only = getenv("IOW_ERRNO");

    return only == NULL || strcmp(only, e->name) == 0;
}

static bool is_shortage(int32_t waiting)
{
    for (uint32_t i = 0; i < COUNT(shortage); ++i) {
        if (waiting == shortage[i].value) {
            return true;
        }
    }
    return false;
}

/* -------------------------------------------------------------------------
 * What holds at every iteration
 * ---------------------------------------------------------------------- */

static const struct iow_node *may_fail; /* test_programming's node. */
static int32_t shown_errno;             /* Watched for in `waiting`. */
static bool shown;           /* Some engine's `waiting` was shown_errno. */
static uint32_t shown_count; /* Errnos of a sweep that were shown. */

static void check_iteration(struct iow_node *n)
{
    struct vsr_io_stats stats;

    vsr_io_get_stats(n->io, &stats);
    if (n != may_fail && stats.failure != 0) {
        fprintf(stderr, "node %u stopped: %d\n", n->index, stats.failure);
        iow_dump_node(n);
        CHECK(false);
    }
    if (is_shortage(stats.waiting)) {
        fprintf(stderr, "node %u shows a shortage: %d\n", n->index,
                stats.waiting);
        CHECK(false);
    }
    shown = shown || (shown_errno != 0 && stats.waiting == shown_errno);
}

static void open_world(uint64_t own)
{
    iow_open_sim(3, seed(own), NULL);
    iow.iterated = check_iteration;
    may_fail = NULL;
    shown_errno = 0;
    shown = false;
    shown_count = 0;
}

/* -------------------------------------------------------------------------
 * The group answers again
 * ---------------------------------------------------------------------- */

struct applied {
    const struct iow_group *g;
    uint64_t op;
};

static bool group_applied(void *ctx)
{
    const struct applied *want = ctx;

    return iow_group_applied(want->g, want->op);
}

/* The fault has ended: the group commits a new request, every member
 * applies it, and every answer is on the history. */
static void answers_again(struct iow_group *g)
{
    struct applied want;

    iow_group_commit(g, 1);
    want.g = g;
    want.op = 0;
    for (uint32_t i = 0; i < iow.replies_count; ++i) {
        want.op = iow.replies[i].op > want.op ? iow.replies[i].op : want.op;
    }
    CHECK(want.op > 0);
    CHECK(iow_run_until(group_applied, &want, 20000 * IOW_MS));
    iow_check_answers(g);
}

/* -------------------------------------------------------------------------
 * Records
 * ---------------------------------------------------------------------- */

/* The engine's records of the slot kinds in `kinds` whose completion counts:
 * a record with SKIP_SUCCESS completes only when it fails, so a setup
 * chain's errno lands on its last record. Each is made to fail in the
 * kernel before it runs (IOW_FAIL_CHAINED): a RECV takes no buffer, a SEND
 * moves no byte, a SOCKET makes no descriptor. Some fail only once they ran
 * (IOW_FAIL), as Linux would have them:
 *
 * - the teardown's records (slot kind SHUTDOWN: CANCEL, SHUTDOWN, CLOSE):
 *   Linux closes a descriptor whatever close returns, and a teardown whose
 *   CANCEL and SHUTDOWN both never ran leaves its link closing for good
 *   (open/link-teardown-refused);
 * - an ACCEPT's ECONNABORTED: it says that a connection left the backlog,
 *   and is re-armed at once (io/link.md), so it fails a real accept.
 *
 * A RECV's ENOBUFS says that the provided-buffer ring is empty: the link
 * waits for the pool, and re-arms at once when the pool holds buffers, so
 * the hook can't give it without a ring that is empty. RECVs are left out
 * of that errno's span. */
struct kinds {
    uint32_t kinds;
    int error;
    uint64_t hits[VSR_IO_SLOT_KINDS];
};

#define KIND(k) (1u << (k))
#define LINK_KINDS                                                             \
    (KIND(VSR_IO_SLOT_LISTEN) | KIND(VSR_IO_SLOT_CONNECT) |                    \
     KIND(VSR_IO_SLOT_RECV) | KIND(VSR_IO_SLOT_SEND) |                         \
     KIND(VSR_IO_SLOT_SHUTDOWN) | KIND(VSR_IO_SLOT_FILES))

static bool runs_first(const struct kinds *k, const struct vsr_io_sqe *sqe)
{
    return iow_slot_kind(sqe->user_data) == VSR_IO_SLOT_SHUTDOWN ||
           (sqe->opcode == VSR_IO_SQE_ACCEPT && k->error == ECONNABORTED);
}

static bool match_kinds(struct kinds *k, const struct vsr_io_sqe *sqe)
{
    uint8_t kind = iow_slot_kind(sqe->user_data);

    if (VSR_IO_OWNER(sqe->user_data) != IOW_OWNER ||
        (sqe->flags & VSR_IO_SQE_SKIP_SUCCESS) != 0 ||
        kind >= VSR_IO_SLOT_KINDS || (k->kinds & KIND(kind)) == 0 ||
        (sqe->opcode == VSR_IO_SQE_RECV && k->error == ENOBUFS)) {
        return false;
    }
    k->hits[kind]++;
    return true;
}

static bool match_in_kernel(void *ctx, const struct vsr_io_sqe *sqe)
{
    return !runs_first(ctx, sqe) && match_kinds(ctx, sqe);
}

static bool match_once_ran(void *ctx, const struct vsr_io_sqe *sqe)
{
    return runs_first(ctx, sqe) && match_kinds(ctx, sqe);
}

/* Rules on every node, each counting its own hits in k[node]. */
static void fail_records(struct kinds *k, uint32_t kinds, int error)
{
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        k[i].kinds = kinds;
        k[i].error = error;
        iow_rule(&iow.node[i], match_in_kernel, &k[i], IOW_FAIL_CHAINED, -error,
                 FOREVER);
        iow_rule(&iow.node[i], match_once_ran, &k[i], IOW_FAIL, -error,
                 FOREVER);
    }
}

static void records_clear(void)
{
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        iow_rules_clear(&iow.node[i]);
    }
}

static uint64_t hits_of(const struct kinds *k, uint32_t kind)
{
    uint64_t hits = 0;

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        hits += k[i].hits[kind];
    }
    return hits;
}

static uint64_t node_hits(const struct kinds *k)
{
    uint64_t hits = 0;

    for (uint32_t i = 0; i < VSR_IO_SLOT_KINDS; ++i) {
        hits += k->hits[i];
    }
    return hits;
}

struct listeners_hit {
    const struct kinds *k;
    uint64_t before[IOW_NODES];
};

static bool listeners_hit(void *ctx)
{
    const struct listeners_hit *want = ctx;

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        if (want->k[i].hits[VSR_IO_SLOT_LISTEN] <= want->before[i]) {
            return false;
        }
    }
    return true;
}

/* A listener's record fails only once one is armed under the rule, which
 * takes a connection: the dials go out whole until every listener has
 * failed, then they fail too, for the span. */
static void records_case(struct iow_group *g, struct kinds *k,
                         const struct named_errno *e)
{
    struct listeners_hit listening;
    uint64_t before[IOW_NODES];
    uint64_t failed = 0;

    listening.k = k;
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        listening.before[i] = k[i].hits[VSR_IO_SLOT_LISTEN];
        before[i] = node_hits(&k[i]);
    }
    for (uint32_t i = 0; i < VSR_IO_SLOT_KINDS; ++i) {
        failed -= hits_of(k, i);
    }
    shown_errno = e->value;
    shown = false;
    fail_records(k, LINK_KINDS & ~KIND(VSR_IO_SLOT_CONNECT), e->value);
    CHECK(iow_run_until(listeners_hit, &listening, SPAN_NS));
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        k[i].kinds = LINK_KINDS;
    }
    iow_run_for(SPAN_NS);
    records_clear();
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        CHECK(node_hits(&k[i]) > before[i]);
    }
    for (uint32_t i = 0; i < VSR_IO_SLOT_KINDS; ++i) {
        failed += hits_of(k, i);
    }
    /* A shortage is never shown (check_iteration). An environment errno
     * is, unless a listener still shows an earlier span's: a listener's
     * comes first and stays until its next ACCEPT succeeds. */
    CHECK(!shown || !is_shortage(e->value));
    shown_count += shown ? 1u : 0u;
    answers_again(g);
    printf("  records %s: %" PRIu64 " failed%s\n", e->name, failed,
           shown ? ", shown in waiting" : "");
}

/* One world: each errno fails the records of every node for a span, after
 * the group answered again from the last one's. */
static void test_records(void)
{
    struct kinds k[IOW_NODES];
    struct iow_group g;

    memset(k, 0, sizeof(k));
    open_world(1);
    g = iow_group_open(3, iow_cluster(1));
    iow_group_commit(&g, 2);
    for (uint32_t i = 0; i < COUNT(shortage); ++i) {
        if (swept(&shortage[i])) {
            records_case(&g, k, &shortage[i]);
        }
    }
    for (uint32_t i = 0; i < COUNT(environment); ++i) {
        if (swept(&environment[i])) {
            records_case(&g, k, &environment[i]);
        }
    }
    CHECK(shown_count > 0 || getenv("IOW_ERRNO") != NULL);
    /* Every kind was failed in the sweep. */
    for (uint32_t i = 0; i < VSR_IO_SLOT_KINDS; ++i) {
        if ((LINK_KINDS & KIND(i)) != 0 && getenv("IOW_ERRNO") == NULL) {
            printf("  slot kind %u: %" PRIu64 " failed\n", i, hits_of(k, i));
            CHECK(hits_of(k, i) > 0);
        }
    }
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Submissions
 * ---------------------------------------------------------------------- */

#define PREFIX 3u /* Records a refused call takes, up to a chain's end. */

static void submissions_case(struct iow_group *g, const struct named_errno *e,
                             bool every, uint32_t take)
{
    struct iow_node *one = iow_group_primary(g)->node;
    uint32_t refused[IOW_NODES];

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];

        refused[i] = n->hook.refused;
        if (every || n == one) {
            iow_fail_submit(n, -e->value, take);
        }
    }
    iow_run_for(SPAN_NS);
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];

        if (every || n == one) {
            CHECK(n->hook.refused > refused[i]);
        }
        iow_fail_submit(n, 0, 0);
    }
    answers_again(g);
}

/* One world: each errno refuses the submissions of the primary's node,
 * then of every node, each with nothing taken and with a prefix taken. */
static void test_submissions(void)
{
    struct iow_group g;

    open_world(2);
    g = iow_group_open(3, iow_cluster(2));
    iow_group_commit(&g, 2);
    for (uint32_t l = 0; l < 2; ++l) {
        const struct named_errno *list = l == 0 ? shortage : environment;
        uint32_t count = l == 0 ? COUNT(shortage) : COUNT(environment);

        for (uint32_t i = 0; i < count; ++i) {
            if (!swept(&list[i])) {
                continue;
            }
            submissions_case(&g, &list[i], false, 0);
            submissions_case(&g, &list[i], false, PREFIX);
            submissions_case(&g, &list[i], true, 0);
            submissions_case(&g, &list[i], true, PREFIX);
            printf("  submissions %s: answered after each\n", list[i].name);
        }
    }
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Links come back
 * ---------------------------------------------------------------------- */

/* The dial options, chosen so that the bound is tight: the backoff's cap,
 * 16 * BACKOFF_NS = 32 ms, is far above a fault-free dial, and the dial
 * timeout is the shortest that still leaves such a dial its time many times
 * over. The margin is one fault-free dial's round trips at the simulated
 * network's longest delay: the CONNECT's and the HELLOs'. */
#define BACKOFF_NS (2 * IOW_MS)
#define DIAL_TIMEOUT_NS (4 * IOW_MS)
#define DELAY_MAX_NS 50000u /* iow_open_sim's network.delay_max_ns. */
#define MARGIN_NS (4u * DELAY_MAX_NS)
#define HOLD_NS (100 * BACKOFF_NS) /* Five failed dials reach the cap. */

static struct iow_group links_group(uint64_t own)
{
    struct iow_group g;

    open_world(own);
    CHECK(iow.sim_options.faults.network.delay_max_ns == DELAY_MAX_NS);
    memset(&g, 0, sizeof(g));
    for (uint32_t i = 0; i < 3; ++i) {
        struct vsr_io_options options = iow_engine_options(&iow.node[i]);

        options.connect_backoff_ns = BACKOFF_NS;
        options.dial_timeout_ns = DIAL_TIMEOUT_NS;
        iow_node_open_with(i, &options);
    }
    iow_mesh(3, iow_cluster(own));
    g.count = 3;
    for (uint32_t i = 0; i < 3; ++i) {
        g.apps[i] = iow_attach(&iow.node[i], 0, iow_cluster(own), i + 1, 3,
                               VSR_START_NEW);
    }
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_commit(&g, 2);
    return g;
}

struct relink {
    uint64_t start;
    uint64_t linked[IOW_NODES]; /* World time each node had every peer. */
};

static bool every_peer_linked(void *ctx)
{
    struct relink *r = ctx;
    bool all = true;

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        bool linked = true;

        if (r->linked[i] != 0) {
            continue;
        }
        for (uint32_t j = 0; j < iow.nodes; ++j) {
            struct vsr_io_node_status status;

            if (j == i) {
                continue;
            }
            CHECK(vsr_io_node_status(iow.node[i].io, j + 1, &status) == VSR_OK);
            linked = linked && status.state == VSR_IO_NODE_LINKED;
        }
        if (linked) {
            r->linked[i] = iow_now();
        } else {
            all = false;
        }
    }
    return all;
}

/* Five failures in a row bring a backoff to its cap. */
#define CAP_FAILURES 5u

static bool listeners_capped(void *ctx)
{
    const struct kinds *k = ctx;

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        if (k[i].hits[VSR_IO_SLOT_LISTEN] < CAP_FAILURES) {
            return false;
        }
    }
    return true;
}

/* Counts the dials' CONNECTs, and fails none. */
static bool count_dials(void *ctx, const struct vsr_io_sqe *sqe)
{
    struct kinds *k = ctx;

    if (VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
        sqe->opcode == VSR_IO_SQE_CONNECT) {
        k->hits[VSR_IO_SLOT_CONNECT]++;
    }
    return false;
}

enum dial_fault {
    DIAL_RECORDS,   /* The dial side's records fail. */
    DIAL_LISTENERS, /* Those and every listener's. */
    DIAL_UNREACHED  /* No node reaches another: a CONNECT hangs. */
};

static void links_case(uint64_t own, enum dial_fault fault)
{
    struct kinds k[IOW_NODES];
    struct relink r;
    struct iow_group g;
    uint32_t dial = KIND(VSR_IO_SLOT_CONNECT) | KIND(VSR_IO_SLOT_RECV) |
                    KIND(VSR_IO_SLOT_SEND);
    uint64_t bound = DIAL_TIMEOUT_NS + (BACKOFF_NS << 4) + MARGIN_NS;

    memset(k, 0, sizeof(k));
    g = links_group(own);
    switch (fault) {
    case DIAL_RECORDS:
        fail_records(k, dial, ECONNRESET);
        break;
    case DIAL_LISTENERS:
        /* The ACCEPT armed before the rule ends only with a connection:
         * the dials connect, and fail in their handshakes, until every
         * listener has failed often enough to back off at its cap; then
         * they fail from their first record. */
        bound += BACKOFF_NS << 4;
        fail_records(k,
                     KIND(VSR_IO_SLOT_LISTEN) | KIND(VSR_IO_SLOT_RECV) |
                         KIND(VSR_IO_SLOT_SEND),
                     ECONNRESET);
        CHECK(iow_run_until(listeners_capped, k, 20000 * IOW_MS));
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            k[i].kinds |= dial;
        }
        break;
    case DIAL_UNREACHED:
        /* Each CONNECT would hang for the network's connect_timeout_ns;
         * the dial timeout ends it first, and the dial in flight when the
         * fault ends is one of them. */
        CHECK(iow.sim_options.faults.network.connect_timeout_ns >
              10 * DIAL_TIMEOUT_NS);
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            iow_rule(&iow.node[i], count_dials, &k[i], IOW_FAIL, 0, FOREVER);
            vsr_sim_isolate(iow.sim, i, 1);
        }
        break;
    }
    iow_run_for(HOLD_NS);
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        CHECK(k[i].hits[VSR_IO_SLOT_CONNECT] >= CAP_FAILURES);
    }
    records_clear();
    if (fault == DIAL_UNREACHED) {
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            vsr_sim_isolate(iow.sim, i, 0);
        }
    }
    memset(&r, 0, sizeof(r));
    r.start = iow_now();
    CHECK(iow_run_until(every_peer_linked, &r, 10 * bound));
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        uint64_t took = r.linked[i] - r.start;

        printf("  node %u linked %" PRIu64 " us after the fault's end, bound "
               "%" PRIu64 " us\n",
               i, took / 1000u, bound / 1000u);
        CHECK(took <= bound);
    }
    answers_again(&g);
    iow_group_close(&g);
    iow_close();
}

static void test_links(void)
{
    links_case(3, DIAL_RECORDS);
}

static void test_links_listeners(void)
{
    links_case(4, DIAL_LISTENERS);
}

static void test_links_unreached(void)
{
    links_case(6, DIAL_UNREACHED);
}

/* -------------------------------------------------------------------------
 * The programming class still stops
 * ---------------------------------------------------------------------- */

static bool engine_failed(void *ctx)
{
    const struct iow_node *n = ctx;
    struct vsr_io_stats stats;

    vsr_io_get_stats(n->io, &stats);
    return stats.failure != 0;
}

/* The third node's listener setup ends -EINVAL (on its ACCEPT, the chain's
 * counted record): that engine's failure is set and vsr_io_run returns it
 * at once. The others keep running, and the two answer as a group. */
static void test_programming(void)
{
    struct kinds k;
    struct iow_group g;
    struct iow_node *n;
    struct vsr_io_stats stats;

    memset(&k, 0, sizeof(k));
    k.kinds = KIND(VSR_IO_SLOT_LISTEN);
    k.error = EINVAL;
    open_world(5);
    for (uint32_t i = 0; i < 3; ++i) {
        iow_node_open(i);
    }
    n = &iow.node[2];
    may_fail = n;
    iow_rule(n, match_in_kernel, &k, IOW_FAIL_CHAINED, -EINVAL, 1);
    iow_mesh(3, iow_cluster(5));
    memset(&g, 0, sizeof(g));
    g.count = 3;
    for (uint32_t i = 0; i < 3; ++i) {
        g.apps[i] = iow_attach(&iow.node[i], 0, iow_cluster(5), i + 1, 3,
                               VSR_START_NEW);
    }
    CHECK(iow_run_until(engine_failed, n, 20000 * IOW_MS));
    vsr_io_get_stats(n->io, &stats);
    CHECK(stats.failure == -EINVAL);
    CHECK(vsr_io_run(n->io, NULL) == -EINVAL);
    iow_crash(n);
    answers_again(&g);
    iow_group_close(&g);
    iow_close();
}

int main(int argc, char **argv)
{
    const char *only = getenv("IOW_TEST");
    const char *seed_env = getenv("IOW_SEED");

    (void)argc;
    (void)argv;
    seed_base = seed_env != NULL ? strtoull(seed_env, NULL, 10) : 0;
#define RUN(test)                                                              \
    do {                                                                       \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            test();                                                            \
            printf("%s: ok\n", #test);                                         \
        }                                                                      \
    } while (0)
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(test_records);
    RUN(test_submissions);
    RUN(test_links);
    RUN(test_links_listeners);
    RUN(test_links_unreached);
    RUN(test_programming);
#undef RUN
    return 0;
}
