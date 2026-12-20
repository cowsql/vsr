#include "config.h"

#include "io/engine.h"
#include "lib/check.h"
#include "lib/io_world.h"
#include "sim/sim.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The log's room (decisions/log-room) over the simulation, with real engines,
 * cores and stores: a group of three under the largest requests, without a
 * checkpoint interval or hint, in both durability modes.
 *
 * The log that no growth can enlarge takes a checkpoint by itself, whatever
 * runs out first, down to the smallest log an attach takes; one that can grow
 * asks for the slot while it still has room, and one whose disk is full goes
 * on in the slots it has. A backup whose log is full of an entry that nobody
 * commits replaces it by the one of the next view's primary.
 *
 * IOW_TEST=name runs one test; IOW_SEED=n changes the simulation's seed;
 * IOW_TRACE=1 prints its trace.
 */

#define CLIENTS 8u
#define REQUESTS 2000u

static const uint32_t durabilities[2] = {VSR_DURABLE, VSR_REPLICATED};

static uint64_t seed_base;

/* Of the world that is open. */
static struct iow_group group;
static uint64_t numbers[CLIENTS + 1];

static void open_world(uint64_t seed, uint32_t durability)
{
    iow_open_sim(3, seed_base * 1000u + seed, NULL);
    iow.durability = durability;
    iow.request_bytes = (uint32_t)iow.limits.command_bytes;
    CHECK(iow.checkpoint_interval == 0);
    memset(numbers, 0, sizeof(numbers));
}

static void close_world(void)
{
    iow_group_close(&group);
    iow_close();
}

static struct vsr_io_store_status store_status(const struct iow_app *app)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store;
}

static uint64_t committed_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.committed;
}

static uint64_t slots_of(const struct iow_app *app)
{
    return app->replica->store.slots;
}

/* The primary and a majority. A backup without room for what it lacks, and with
 * nothing to capture, is back only once the group goes on
 * (decisions/full-log-takes-a-checkpoint). */
static bool quorum_normal(void *ctx)
{
    const struct iow_group *g = ctx;
    uint32_t normal = 0;

    for (uint32_t i = 0; i < g->count; ++i) {
        normal += iow_app_normal(g->apps[i]) ? 1 : 0;
    }
    return iow_group_primary(g) != NULL && 2 * normal > g->count;
}

struct answers {
    const struct iow_app *app;
    uint64_t replies;
};

static bool answered(void *ctx)
{
    const struct answers *want = ctx;

    return want->app->replies >= want->replies;
}

/* The next request of the first `clients`, at once, at the primary: each of
 * them is executed. */
static void commit_round(uint32_t clients)
{
    struct iow_app *primary;
    struct answers want;
    uint64_t executed;

    CHECK(iow_run_until(quorum_normal, &group, 20000 * IOW_MS));
    primary = iow_group_primary(&group);
    want.app = primary;
    want.replies = primary->replies + clients;
    executed = primary->replies_executed;
    for (uint64_t client = 1; client <= clients; ++client) {
        (void)iow_request(primary, client, ++numbers[client]);
    }
    if (!iow_run_until(answered, &want, 20000 * IOW_MS) ||
        primary->replies_executed != executed + clients) {
        for (uint32_t i = 0; i < group.count; ++i) {
            iow_dump_node(group.apps[i]->node);
        }
        fprintf(stderr, "%" PRIu64 " replies, %" PRIu64 " executed\n",
                primary->replies + clients - want.replies,
                primary->replies_executed - executed);
        CHECK(false);
    }
}

/* Each replica applies everything, with a few more requests where one of them
 * waits for the next checkpoint, and none has failed. */
static void check_group(void)
{
    uint64_t committed;

    for (uint32_t i = 0;; ++i) {
        CHECK(i < 200);
        commit_round(1);
        iow_run_for(20 * IOW_MS);
        committed = committed_of(iow_group_primary(&group));
        if (iow_group_normal(&group) && iow_group_applied(&group, committed)) {
            break;
        }
    }
    for (uint32_t i = 0; i < group.count; ++i) {
        const struct iow_app *app = group.apps[i];

        CHECK(app->failed_ns == 0);
        CHECK(app->status.failure.code == VSR_FAILURE_NONE);
        CHECK(store_status(app).error == 0);
    }
}

/* -------------------------------------------------------------------------
 * The log fills
 * ---------------------------------------------------------------------- */

enum limit { LIMIT_SEGMENTS, LIMIT_ENTRIES, LIMIT_SMALLEST, LIMITS };

static void full_case(uint32_t limit, uint32_t durability)
{
    uint32_t dry = 0;

    open_world(1 + limit, durability);
    if (limit == LIMIT_SMALLEST) {
        struct vsr_io_store_options store = iow.store;

        for (store.segments = 2;
             (store.max_segments = store.segments) < iow.store.max_segments &&
             vsr_io_store_check(&store, &iow.limits,
                                iow.io_limits.slab_bytes) == VSR_ELIMIT;) {
            store.segments++;
        }
        iow.segments = store.segments;
    } else {
        iow.segments = limit == LIMIT_SEGMENTS ? 4 : 8;
        iow.max_entries = limit == LIMIT_SEGMENTS ? 256 : 24;
    }
    group = iow_group_open(3, iow_cluster(1));
    for (uint32_t i = 0; i < REQUESTS / CLIENTS; ++i) {
        commit_round(CLIENTS);
        for (uint32_t k = 0; k < group.count; ++k) {
            CHECK(slots_of(group.apps[k]) == iow.segments);
            dry += store_status(group.apps[k]).room == 0 ? 1 : 0;
        }
    }
    CHECK(iow_group_primary(&group)->commands == REQUESTS);
    check_group();
    /* In the bursts a backup can install a peer's image before its own log
     * fills. Pace further commands so it can fill its local log too: let all
     * members catch up after each round, without asking for a checkpoint. */
    for (uint32_t i = 0; i < group.count; ++i) {
        const struct iow_app *app = group.apps[i];
        for (uint32_t round = 0;
             round < app->options.store.max_entries && app->captures == 0;
             ++round) {
            check_group();
        }
        CHECK(group.apps[i]->captures > 0);
    }
    fprintf(stderr,
            "full: limit %u durability %u: %u slots, %" PRIu64
            " checkpoints, %u rounds end without room\n",
            limit, durability, iow.segments, group.apps[0]->captures, dry);
    close_world();
}

static void test_full(void)
{
    for (uint32_t limit = 0; limit < LIMITS; ++limit) {
        for (uint32_t d = 0; d < 2; ++d) {
            full_case(limit, durabilities[d]);
        }
    }
}

/* -------------------------------------------------------------------------
 * A full log holds an entry that the next primary lacks
 * ---------------------------------------------------------------------- */

struct stale {
    struct iow_app *member;
    struct iow_app *other; /* Besides the member, for a new primary. */
    uint64_t log_end;
};

static bool log_reaches(void *ctx)
{
    const struct stale *want = ctx;

    return store_status(want->member).log_end >= want->log_end;
}

static bool all_applied(void *ctx)
{
    const struct iow_app *primary = iow_group_primary(&group);

    (void)ctx;
    return primary != NULL && iow_group_normal(&group) &&
           iow_group_applied(&group, store_status(primary).log_end - 1);
}

static bool next_primary(void *ctx)
{
    const struct stale *want = ctx;
    struct vsr_status member;
    struct vsr_status other;

    vsr_io_replica_status(want->member->replica, &member, NULL);
    vsr_io_replica_status(want->other->replica, &other, NULL);
    return member.state == VSR_STATE_NORMAL &&
           member.primary == want->member->options.core.replica &&
           other.state == VSR_STATE_NORMAL && other.view == member.view;
}

static bool went_on(void *ctx)
{
    const struct stale *want = ctx;

    return iow_app_normal(want->member) &&
           committed_of(want->member) + 1 >= want->log_end;
}

static bool executes(void *ctx)
{
    const struct answers *want = ctx;

    return want->app->replies_executed >= want->replies;
}

/* The primary is cut off with as many entries that nobody else has as the
 * smallest log takes. The next primary proposes another one at that op, and
 * its backup dies before it gets it. The old primary, now a backup, is back: the
 * group needs it, and it must replace them
 * (decisions/transfer-keeps-suffix). Every wait ends by itself. */
static void stale_case(uint32_t durability)
{
    struct iow_app *old;
    struct iow_app *next;
    struct iow_app *away;
    struct stale want;
    struct answers reply;
    uint64_t end;
    uint64_t stale;
    uint64_t executed;

    open_world(30, durability);
    iow.segments = iow_smallest_segments();
    group = iow_group_open(3, iow_cluster(1));
    commit_round(1);
    CHECK(iow_run_until(all_applied, NULL, 20000 * IOW_MS));
    old = iow_group_primary(&group);
    end = store_status(old).log_end;
    stale = store_status(old).room;
    CHECK(stale >= 1 && stale < CLIENTS);

    vsr_sim_isolate(iow.sim, old->node->index, 1);
    for (uint64_t client = 1; client <= stale; ++client) {
        (void)iow_request(old, client, ++numbers[client]);
    }
    want = (struct stale){old, NULL, end + stale};
    CHECK(iow_run_until(log_reaches, &want, 1000 * IOW_MS));

    next = group.apps[(old->options.core.replica) % 3];
    away = group.apps[(next->options.core.replica) % 3];
    want = (struct stale){next, away, 0};
    CHECK(iow_run_until(next_primary, &want, 20000 * IOW_MS));
    CHECK(store_status(next).log_end == end);
    vsr_sim_isolate(iow.sim, away->node->index, 1);
    executed = next->replies_executed;
    (void)iow_request(next, CLIENTS, ++numbers[CLIENTS]);
    want = (struct stale){next, NULL, end + 1};
    CHECK(iow_run_until(log_reaches, &want, 1000 * IOW_MS));
    iow_crash(away->node);
    CHECK(store_status(old).log_end == end + stale &&
          store_status(old).room == 0);
    CHECK(committed_of(old) == end - 1 && committed_of(next) == end - 1);

    vsr_sim_isolate(iow.sim, old->node->index, 0);
    want = (struct stale){old, NULL, end + 1};
    if (!iow_run_until(went_on, &want, 5000 * IOW_MS)) {
        iow_dump_node(old->node);
        iow_dump_node(next->node);
        fprintf(stderr, "stale: room %" PRIu64 ", log end %" PRIu64 "\n",
                store_status(old).room, store_status(old).log_end);
        CHECK(false);
    }
    CHECK(iow_group_primary(&group) == next);
    reply = (struct answers){next, executed + 1};
    /* Without the quorum it was told BUSY, and the client asks again. */
    for (uint32_t i = 0; !iow_run_until(executes, &reply, 50 * IOW_MS); ++i) {
        CHECK(i < 20);
        (void)iow_request(next, CLIENTS, numbers[CLIENTS]);
    }
    for (uint32_t i = 0; i < 20; ++i) {
        commit_round(1);
    }
    CHECK(old->failed_ns == 0 && store_status(old).error == 0);
    CHECK(next->failed_ns == 0 && store_status(next).error == 0);
    close_world();
}

static void test_stale_entry(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        stale_case(durabilities[d]);
    }
}

/* -------------------------------------------------------------------------
 * Growth
 * ---------------------------------------------------------------------- */

static bool match_growth(void *ctx, const struct vsr_io_sqe *sqe)
{
    (void)ctx;
    return sqe->opcode == VSR_IO_SQE_FALLOCATE;
}

/* The FALLOCATE of the growth goes out while the log still takes entries, and
 * requests go on in that room while it is out. */
static void test_growth_ahead(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        struct iow_app *app;

        open_world(10 + d, durabilities[d]);
        iow.max_entries = 1024; /* Not what runs out. */
        group = iow_group_open(1, iow_cluster(1));
        app = group.apps[0];
        /* Two slots bound the open ops to fewer than a slot takes, so the
         * third is due at once (decisions/uncommitted-tail-moves). */
        iow_run_for(5 * IOW_MS);
        CHECK(slots_of(app) < iow.store.max_segments);
        for (uint64_t slots = slots_of(app); slots < iow.store.max_segments;
             ++slots) {
            iow_rules_clear(app->node);
            iow_rule(app->node, match_growth, NULL, IOW_HOLD, 0, 1);
            iow_hold(app->node);
            for (uint32_t i = 0; iow_rule_hits(app->node) == 0; ++i) {
                CHECK(i < 200);
                commit_round(1);
                CHECK(store_status(app).room >= 1);
            }
            commit_round(4);
            CHECK(store_status(app).room >= 1 && app->captures == 0);
            CHECK(slots_of(app) == slots);
            iow_release_held(app->node);
            iow_run_for(5 * IOW_MS);
            CHECK(slots_of(app) == slots + 1);
        }
        check_group();
        close_world();
    }
}

static uint64_t disk_bytes(const struct iow_app *app)
{
    return iow.sim->nodes[app->node->index].disk.used_bytes;
}

/* Runs rounds until each replica of `who` has been seen to wait for the disk,
 * or to have more than `slots`, and returns those seen. A replica whose open
 * ops stay well below their bound in the slots it has asks for no growth
 * (decisions/uncommitted-tail-moves), so with no `who` it runs `rounds` and
 * wants one at least. */
static uint32_t run_until_grown(int32_t waiting, uint64_t slots, uint32_t who,
                                uint32_t rounds)
{
    uint32_t seen = 0;

    for (uint32_t i = 0; who != 0 ? (seen & who) != who : i < rounds; ++i) {
        CHECK(i < 200);
        commit_round(CLIENTS);
        for (uint32_t k = 0; k < 3; ++k) {
            if (waiting != 0 ? store_status(group.apps[k]).waiting == waiting
                             : slots_of(group.apps[k]) > slots) {
                seen |= 1u << k;
            }
        }
    }
    CHECK(seen != 0);
    return seen;
}

/* A disk without room for a slot: the status says so, and the log goes on in
 * the slots it has, with a checkpoint whenever they are full. */
static void test_growth_refused(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        struct vsr_sim_faults faults;
        uint64_t slots;
        uint64_t used = 0;
        uint32_t waited;

        open_world(20 + d, durabilities[d]);
        group = iow_group_open(3, iow_cluster(1));
        commit_round(1);
        slots = slots_of(group.apps[0]);
        for (uint32_t k = 0; k < 3; ++k) {
            CHECK(slots_of(group.apps[k]) == slots);
            if (disk_bytes(group.apps[k]) > used) {
                used = disk_bytes(group.apps[k]);
            }
        }
        CHECK(slots < iow.store.max_segments);
        faults = iow.sim_options.faults;
        faults.disk.capacity_bytes = used + iow.store.segment_bytes / 2;
        vsr_sim_set_faults(iow.sim, &faults);
        waited = run_until_grown(ENOSPC, 0, 0, 100);
        for (uint32_t i = 0; i < 100; ++i) {
            commit_round(CLIENTS);
        }
        check_group();
        for (uint32_t k = 0; k < 3; ++k) {
            CHECK(slots_of(group.apps[k]) == slots);
            CHECK(group.apps[k]->captures > 0);
        }
        /* The disk has room again, and the log takes it. */
        faults.disk.capacity_bytes = 0;
        vsr_sim_set_faults(iow.sim, &faults);
        run_until_grown(0, slots, waited, 0);
        check_group();
        close_world();
    }
}

/* -------------------------------------------------------------------------
 * Main
 * ---------------------------------------------------------------------- */

int main(void)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } tests[] = {
        {"test_full", test_full},
        {"test_stale_entry", test_stale_entry},
        {"test_growth_ahead", test_growth_ahead},
        {"test_growth_refused", test_growth_refused},
    };
    const char *only = getenv("IOW_TEST");
    const char *seed_text = getenv("IOW_SEED");

    if (seed_text != NULL) {
        seed_base = strtoull(seed_text, NULL, 10);
    }
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (only == NULL || strcmp(only, tests[i].name) == 0) {
            tests[i].run();
            printf("%s: ok\n", tests[i].name);
        }
    }
    return 0;
}
