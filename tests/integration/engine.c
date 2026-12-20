#include "config.h"

#include "io/engine.h"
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
 * The engine end to end over the simulation: real engines, cores and
 * stores on simulated nodes, driven through vsr-io.h's loop by
 * tests/lib/io_world, with the purity guard armed around every primitive
 * (decisions/pure-engine-primitives). Every application checks its digest
 * against the cluster's history at every APPLY and INSTALL, and every
 * EXECUTED reply against the first one for its request (exactly once), so
 * each scenario below is also a convergence check.
 *
 * The scenarios: attach NEW, RECOVER (a retry answered from the recovered
 * client table), NEW over a used log (IDENTITY) and RECOVER over an empty
 * directory; a three-replica group's life (crash and RECOVER of a backup
 * and of the primary, a lost disk recovered through the group with a
 * snapshot fetch, a JOIN learner warmed and admitted by RECONFIGURE);
 * a dead member replaced by a new replica on a spare node;
 * the admission of clients at the primary and at a backup; STOP, detach and
 * close with work in flight; the minimum slab and file-slot counts with
 * caller_slabs = 0; a stream of commits received with the pool at the
 * minimum for the leases of the attached replica (decisions/lease-slabs);
 * commands up to the largest a slab carries, at blocks of 512 and 4096
 * bytes and slabs of 16 and 64 KiB; a full node send queue during an epoch
 * transition and a learner's node crashing (decisions/send-queue-rules); a backup's node
 * down for several batches of commits; a replicated backup whose disk fails
 * for a while; two groups on three engines through a crash; a node whose
 * listener fails, its setup and its ACCEPTs, for a while
 * (decisions/one-accept-at-a-time); a node whose submissions are refused
 * for a while (include/vsr-io.h's loop).
 *
 * IOW_TEST=name runs one test; IOW_SEED=n changes the simulation's seed
 * of every test (the default is the test's own); IOW_TRACE=1 prints the
 * simulation's trace and every iteration.
 */

static uint64_t seed_base;

static uint64_t seed(uint64_t own)
{
    return seed_base != 0 ? seed_base * 1000u + own : own;
}

static struct iow_group single(struct iow_app *app)
{
    struct iow_group g;

    memset(&g, 0, sizeof(g));
    g.count = 1;
    g.apps[0] = app;
    return g;
}

static uint32_t failure_code(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.failure.code;
}

static bool app_failed(void *ctx)
{
    const struct iow_app *app = ctx;

    return failure_code(app) != VSR_FAILURE_NONE;
}

static bool app_recovering(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return app->statuses > 0 && core.state == VSR_STATE_RECOVERING;
}

struct caught_up {
    const struct iow_app *app;
    uint64_t op;
};

static bool app_caught_up(void *ctx)
{
    const struct caught_up *want = ctx;

    return want->app->attached && want->app->applied_op >= want->op;
}

static void wait_caught_up(struct iow_app *app, uint64_t op)
{
    struct caught_up want = {app, op};

    if (!iow_run_until(app_caught_up, &want, 20000 * IOW_MS)) {
        iow_dump_node(app->node);
        CHECK(false);
    }
}

struct replies_seen {
    const struct iow_app *app;
    uint64_t replies;
};

static bool replies_seen(void *ctx)
{
    const struct replies_seen *want = ctx;

    return want->app->replies >= want->replies;
}

/* -------------------------------------------------------------------------
 * Attach modes
 * ---------------------------------------------------------------------- */

/* NEW over an empty directory creates the log; RECOVER over it brings the
 * committed prefix back (the application rebuilt by replay, its digests
 * equal to the first run's), and a retried request is answered from the
 * recovered client table, not executed again; NEW over that used log is
 * refused by the core (IDENTITY) from the recovered row; RECOVER over an
 * empty directory reports NOT_FOUND and, alone, waits for a quorum that
 * never comes. Each ends with STOP, detach and every lease back. */
static void test_attach_modes(void)
{
    struct iow_node *n;
    struct iow_app *app;
    struct iow_group g;
    struct vsr_status core;
    struct vsr_io_store_status store;
    uint64_t committed;
    uint64_t replies;
    uint64_t commands;

    iow_open_sim(1, seed(1), NULL);
    n = iow_node_open(0);
    app = iow_attach(n, 0, iow_cluster(1), 1, 1, VSR_START_NEW);
    CHECK(app->replica != NULL);
    CHECK(vsr_io_replica_find(n->io, iow_cluster(1), 1) == app->replica);
    CHECK(iow_run_until(iow_app_normal, app, 1000 * IOW_MS));
    g = single(app);
    iow_group_commit(&g, 6);
    vsr_io_replica_status(app->replica, &core, &store);
    committed = core.committed;
    CHECK(committed >= 6 && app->applied_op == committed);
    CHECK(store.readable > 0 && store.durable > 0 && store.clients == 4);
    iow_stop(app);
    CHECK(app->stopped_statuses == 1);
    iow_detach(app);
    CHECK(vsr_io_replica_find(n->io, iow_cluster(1), 1) == NULL);

    /* RECOVER: the committed prefix, replayed from genesis. */
    app = iow_attach(n, 0, iow_cluster(1), 1, 1, VSR_START_RECOVER);
    CHECK(iow_run_until(iow_app_normal, app, 1000 * IOW_MS));
    vsr_io_replica_status(app->replica, &core, &store);
    CHECK(core.committed >= committed);
    CHECK(store.clients == 4);
    wait_caught_up(app, committed);
    /* A retry of client 1's last request: the recorded reply again (the
     * reply table checks it), nothing executed. */
    replies = app->replies;
    commands = app->commands;
    (void)iow_request(app, 1, iow_last_number(1));
    iow_run_for(100 * IOW_MS);
    CHECK(app->replies == replies + 1);
    CHECK(app->last_reply_status == VSR_REPLY_OK);
    CHECK(app->replies_executed > 0 && app->commands == commands);
    g = single(app);
    iow_group_commit(&g, 2);
    CHECK(app->applied_op > committed);
    iow_stop(app);
    iow_detach(app);

    /* NEW over the used log: the recovered row names a store NEW must not
     * reuse. */
    app = iow_attach(n, 0, iow_cluster(1), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(app_failed, app, 1000 * IOW_MS));
    CHECK(failure_code(app) == VSR_FAILURE_IDENTITY);
    iow_stop(app);
    iow_detach(app);

    /* RECOVER over an empty directory: NOT_FOUND, then recovery from a
     * quorum a group of one does not have. */
    iow_replica_options(&n->apps[0], iow_cluster(1), 1, 1, VSR_START_RECOVER,
                        1);
    iow_make_directory(n, n->apps[0].path);
    app = iow_attach_with(n, 0);
    CHECK(iow_run_until(app_recovering, app, 1000 * IOW_MS));
    iow_run_for(200 * IOW_MS);
    vsr_io_replica_status(app->replica, &core, &store);
    CHECK(core.state == VSR_STATE_RECOVERING && core.committed == 0);
    CHECK(failure_code(app) == VSR_FAILURE_NONE);
    iow_stop(app);
    iow_detach(app);
    iow_close_node(n);
    iow_close();
}

/* -------------------------------------------------------------------------
 * A group's life
 * ---------------------------------------------------------------------- */

static void checkpoint_all(struct iow_group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL && g->apps[i]->attached) {
            iow_core_event(g->apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        }
    }
}

struct anchored {
    struct iow_group *g;
    uint64_t op;
};

/* Every attached member published an anchor at or past `op`. */
static bool group_anchored(void *ctx)
{
    const struct anchored *want = ctx;

    for (uint32_t i = 0; i < want->g->count; ++i) {
        const struct iow_app *app = want->g->apps[i];
        struct vsr_status core;

        if (app == NULL || !app->attached) {
            continue;
        }
        vsr_io_replica_status(app->replica, &core, NULL);
        if (core.checkpoint_op < want->op) {
            return false;
        }
    }
    return true;
}

static uint64_t committed_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.committed;
}

/* Every member applies the primary's commitment, then takes the hint; the
 * anchors reach that op. Returns it. */
static uint64_t checkpoint_group(struct iow_group *g)
{
    struct anchored anchor;
    struct iow_app *primary = iow_group_primary(g);
    uint64_t op;

    CHECK(primary != NULL);
    op = committed_of(primary);
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL && g->apps[i]->attached) {
            wait_caught_up(g->apps[i], op);
        }
    }
    checkpoint_all(g);
    anchor.g = g;
    anchor.op = op;
    if (!iow_run_until(group_anchored, &anchor, 5000 * IOW_MS)) {
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            if (iow.node[i].open) {
                iow_dump_node(&iow.node[i]);
            }
        }
        CHECK(false);
    }
    return op;
}

static struct iow_app *recover(struct iow_node *n, struct vsr_id cluster,
                               uint64_t replica, uint32_t members,
                               uint32_t generation)
{
    struct iow_app *app = &n->apps[0];

    iow_replica_options(app, cluster, replica, members, VSR_START_RECOVER,
                        generation);
    if (generation > 0) {
        /* A disk that lost everything: an empty directory, no images. */
        memset(app->snapshots, 0, sizeof(app->snapshots));
        app->options.core.join_role = VSR_MEMBER_FULL;
        iow_make_directory(n, app->path);
    }
    return iow_attach_with(n, 0);
}

static uint32_t index_of(const struct iow_group *g, const struct iow_app *app)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] == app) {
            return i;
        }
    }
    CHECK(false);
    return 0;
}

/* Three replicas on three engines commit, reply and checkpoint; a backup
 * crashes (its engine abandoned after vsr_sim_crash) and recovers from
 * its log with RECOVER; the primary crashes, the others change view and
 * go on, and it recovers as a backup; a backup loses its disk and
 * recovers through the group (NOT_FOUND, then the anchor fetched from a
 * peer); a fourth node JOINs as a learner (fetching the anchor too), and a
 * RECONFIGURE admits it. Every replica applies the same history, every
 * retried request gets its first reply, and the group closes. */
static void test_group_lifecycle(void)
{
    struct iow_group g;
    struct iow_app *primary;
    struct iow_app *backup;
    struct iow_app *learner;
    struct replies_seen seen;
    uint64_t committed;
    uint32_t index;
    struct iow_node *n;

    iow_open_sim(4, seed(2), NULL);
    g = iow_group_open(3, iow_cluster(2));
    iow_group_commit(&g, 8);
    (void)checkpoint_group(&g);
    iow_group_commit(&g, 4);

    /* A backup crashes and recovers from its own log. */
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    backup = g.apps[(index_of(&g, primary) + 1) % 3];
    n = backup->node;
    iow_crash(n);
    iow_group_commit(&g, 4);
    iow_restart(n);
    g.apps[n->index] = recover(n, iow_cluster(2), n->index + 1, 3, 0);
    committed = committed_of(primary);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    wait_caught_up(g.apps[n->index], committed);
    iow_group_commit(&g, 3);

    /* The primary crashes: a view change, then it recovers as a backup. */
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = index_of(&g, primary);
    n = primary->node;
    iow_crash(n);
    g.apps[index] = NULL;
    iow_group_commit(&g, 3);
    CHECK(iow_group_primary(&g) != NULL);
    iow_restart(n);
    g.apps[index] = recover(n, iow_cluster(2), index + 1, 3, 0);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_commit(&g, 2);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);

    /* A checkpoint every member publishes, then a backup loses its disk:
     * NOT_FOUND, recovery from the group, the anchor fetched. */
    (void)checkpoint_group(&g);
    primary = iow_group_primary(&g);
    index = (index_of(&g, primary) + 2) % 3;
    n = g.apps[index]->node;
    iow_crash(n);
    iow_group_commit(&g, 2);
    iow_restart(n);
    g.apps[index] = recover(n, iow_cluster(2), index + 1, 3, 1);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    CHECK(g.apps[index]->installs >= 1);
    CHECK(g.apps[index]->fetches_ok >= 1);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_commit(&g, 2);

    /* A learner joins, warms up from the anchor, and is admitted. */
    iow_authorize(iow_cluster(2), 4, 4);
    n = iow_node_open(3);
    learner = iow_attach(n, 0, iow_cluster(2), 4, 3, VSR_START_JOIN);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    CHECK(learner->status.state == VSR_STATE_WARMING);
    CHECK(learner->fetches_ok >= 1 && learner->installs >= 1);
    primary = iow_group_primary(&g);
    seen.app = primary;
    seen.replies = primary->replies + 1;
    (void)iow_reconfigure(primary, 9, 1, primary->status.epoch + 1, 4);
    if (!iow_run_until(replies_seen, &seen, 5000 * IOW_MS)) {
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            iow_dump_node(&iow.node[i]);
        }
        CHECK(false);
    }
    CHECK(primary->last_reply_status == VSR_REPLY_OK);
    g.apps[3] = learner;
    g.count = 4;
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    CHECK(learner->status.epoch == 1);
    iow_group_commit(&g, 4);
    committed = committed_of(iow_group_primary(&g));
    for (uint32_t i = 0; i < 4; ++i) {
        wait_caught_up(g.apps[i], committed);
    }
    iow_group_close(&g);
    iow_close();
}

/* The route of the last reply, and its status. */
static struct {
    uint64_t route;
    uint32_t status;
} last_reply;

static void note_reply(struct iow_app *app, uint64_t route,
                       const struct vsr_reply *reply)
{
    (void)app;
    last_reply.route = route;
    last_reply.status = reply->status;
}

/* Every attached member is NORMAL in epoch 1, whose handoff has completed. */
static bool group_steady(void *ctx)
{
    const struct iow_group *g = ctx;

    for (uint32_t i = 0; i < g->count; ++i) {
        const struct iow_app *app = g->apps[i];
        struct vsr_status core;

        if (!app->attached) {
            continue;
        }
        vsr_io_replica_status(app->replica, &core, NULL);
        if (core.epoch != 1 || core.configuration->phase != VSR_EPOCH_STEADY) {
            return false;
        }
    }
    return iow_group_normal(ctx);
}

/* A replica's id is not its node's: node 3 crashes for good, and replica 4, on
 * the spare fourth node, takes its place. It JOINs with the group's membership
 * of epoch 0 as its seed (iow_replica_seed), not one it is a member of, warms
 * up from the two members left, and a RECONFIGURE names {1, 2, 4}
 * (iow_reconfigure_to). The epoch's handoff completes without the dead member,
 * replica 4 holds the group's state, and it counts in the new group's quorum:
 * with node 1 crashed too, replicas 2 and 4 commit. */
static void test_replace_member(void)
{
    struct vsr_member members[3] = {{1, VSR_MEMBER_FULL, 0},
                                    {2, VSR_MEMBER_FULL, 0},
                                    {3, VSR_MEMBER_FULL, 0}};
    struct vsr_membership membership = {0, members, 3, 1};
    struct iow_group g;
    struct iow_app *primary;
    struct iow_app *joiner;
    uint64_t committed;
    uint64_t route;

    iow_open_sim(4, seed(17), NULL);
    g = iow_group_open(3, iow_cluster(17));
    iow_group_commit(&g, 8);
    (void)checkpoint_group(&g);
    iow_group_commit(&g, 4);
    iow_crash(g.apps[2]->node);
    iow_group_commit(&g, 4);

    iow_authorize(iow_cluster(17), 4, 4);
    joiner = &iow_node_open(3)->apps[0];
    iow_replica_options(joiner, iow_cluster(17), 4, 1, VSR_START_JOIN, 0);
    iow_replica_seed(joiner, &membership);
    members[0].id = 9; /* The options hold a copy. */
    CHECK(joiner->options.core.seed->count == 3 &&
          joiner->options.core.seed->faults == 1 &&
          joiner->options.core.seed->epoch == 0);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(joiner->options.core.seed->members[i].id == i + 1);
    }
    CHECK(iow_attach_with(joiner->node, 0) == joiner);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(joiner, committed);
    CHECK(joiner->status.state == VSR_STATE_WARMING);

    members[0].id = 1;
    members[2].id = 4;
    membership.epoch = 1;
    iow.reply = note_reply;
    primary = iow_group_primary(&g);
    route = iow_reconfigure_to(primary, 9, 1, &membership);
    members[0].id = 9; /* The request holds a copy. */
    {
        struct replies_seen seen = {primary, primary->replies + 1};

        CHECK(iow_run_until(replies_seen, &seen, 5000 * IOW_MS));
    }
    CHECK(last_reply.route == route && last_reply.status == VSR_REPLY_OK);
    g.apps[2] = joiner;
    if (!iow_run_until(group_steady, &g, 20000 * IOW_MS)) {
        for (uint32_t i = 0; i < g.count; ++i) {
            iow_dump_node(g.apps[i]->node);
        }
        CHECK(false);
    }
    iow_group_commit(&g, 4);
    committed = committed_of(iow_group_primary(&g));
    for (uint32_t i = 0; i < g.count; ++i) {
        wait_caught_up(g.apps[i], committed);
    }
    iow_check_answers(&g);

    iow_crash(g.apps[0]->node);
    iow_group_commit(&g, 1);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[1], committed);
    wait_caught_up(joiner, committed);
    iow_check_answers(&g);
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Admission
 * ---------------------------------------------------------------------- */

static int submit_one(struct iow_app *app, uint64_t client, uint64_t number,
                      uint64_t *lease)
{
    struct vsr_io_event event;
    uint32_t consumed = 0;
    int rc;

    iow_make_request(app, client, number, &event);
    *lease = event.event.lease;
    rc = iow_submit(app->node, &event, 1, &consumed);
    CHECK(consumed == (rc == VSR_OK ? 1u : 0u));
    if (rc != VSR_OK) {
        iow_lease_forget(app, event.event.lease);
    }
    return rc;
}

static uint32_t clients_of(const struct iow_app *app)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store.clients;
}

/* One request of `client` at `app`, taken whatever the client table holds;
 * returns the status it is answered with. */
static uint32_t answer_of(struct iow_app *app, uint64_t client, uint64_t number)
{
    struct replies_seen want = {app, app->replies + 1};
    uint64_t lease;

    CHECK(submit_one(app, client, number, &lease) == VSR_OK);
    CHECK(iow_run_until(replies_seen, &want, 1000 * IOW_MS));
    return app->last_reply_status;
}

/* max_clients is 8, and the core admits (decisions/core-admits-clients): the
 * primary answers a ninth client LIMIT, again and again, while the eight go on,
 * retries included. Nothing that a backup is asked takes a place there: full of
 * its log's clients, it answers NOT_PRIMARY and takes the next APPENDs. */
static void admission_case(uint32_t durability)
{
    struct iow_group g;
    struct iow_app *primary;
    struct iow_app *backup;

    iow_open_sim(3, seed(3), NULL);
    iow.durability = durability;
    CHECK(iow.store.max_clients == 8);
    g = iow_group_open(3, iow_cluster(3));
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    backup = g.apps[(index_of(&g, primary) + 1) % 3];
    for (uint64_t client = 1; client <= 8; ++client) {
        CHECK(answer_of(backup, 20 + client, 1) == VSR_REPLY_NOT_PRIMARY);
        CHECK(answer_of(primary, client, 1) == VSR_REPLY_OK);
    }
    iow_run_for(50 * IOW_MS);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(clients_of(g.apps[i]) == 8);
    }
    for (uint64_t number = 2; number <= 5; ++number) {
        CHECK(answer_of(primary, 9, number) == VSR_REPLY_LIMIT);
        CHECK(answer_of(backup, 9, number) == VSR_REPLY_NOT_PRIMARY);
        CHECK(answer_of(backup, 20 + number, 1) == VSR_REPLY_NOT_PRIMARY);
        for (uint64_t client = 1; client <= 8; ++client) {
            CHECK(answer_of(primary, client, number) == VSR_REPLY_OK);
        }
    }
    /* A retry of client 2's last request is the recorded reply. */
    CHECK(answer_of(primary, 2, 5) == VSR_REPLY_OK);
    CHECK(primary->replies_executed == primary->replies_ok);
    CHECK(iow_run_until(iow_group_normal, &g, 1000 * IOW_MS));
    iow_run_for(50 * IOW_MS);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(clients_of(g.apps[i]) == 8);
        CHECK(g.apps[i]->commands == 40);
        CHECK(g.apps[i]->failed_ns == 0);
    }
    iow_group_close(&g);
    iow_close();
}

static void test_admission(void)
{
    admission_case(VSR_DURABLE);
    admission_case(VSR_REPLICATED);
}

/* -------------------------------------------------------------------------
 * Stop, detach and close with work in flight
 * ---------------------------------------------------------------------- */

static bool replica_stopped_state(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.state == VSR_STATE_STOPPED;
}

static bool write_match(void *ctx, const struct vsr_io_sqe *sqe)
{
    (void)ctx;
    return VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
           (sqe->opcode == VSR_IO_SQE_WRITE ||
            sqe->opcode == VSR_IO_SQE_WRITEV) &&
           iow_slot_kind(sqe->user_data) == VSR_IO_SLOT_WRITE;
}

/* Everything the store packed has been written. */
static bool store_written(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store.written >= store.readable && store.unwritten_bytes == 0;
}

static bool held_something(void *ctx)
{
    const struct iow_node *n = ctx;

    return n->hook.held_count > 0;
}

/* Requests queued before a STOP are dropped by the stopping core with their
 * leases returned; an APPLY the application holds keeps the replica from
 * STOPPED, and detach is EBUSY until it completes; the STATUS that reports
 * STOPPED sitting in the forwarded ring (the caller not polling) keeps
 * detach EBUSY; a record write in flight at STOPPED does too, until it
 * completes; vsr_io_close is EBUSY while a replica is attached and deinit
 * until the engine closed; a caller stream cut by the source engine's
 * close ends CANCELLED there and RETRY at the requester. */
static void test_close_ordering(void)
{
    struct iow_node *a;
    struct iow_node *b;
    struct iow_app *app;
    struct iow_group g;
    struct vsr_io_event events[4];
    struct iow_rstream *r;
    struct iow_stream_request request;
    uint32_t consumed = 0;
    uint64_t releases;

    iow_open_sim(2, seed(4), NULL);
    a = iow_node_open(0);
    b = iow_node_open(1);
    app = iow_attach(a, 0, iow_cluster(4), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(iow_app_normal, app, 1000 * IOW_MS));
    g = single(app);
    iow_group_commit(&g, 2);
    CHECK(vsr_io_close(a->io) == VSR_EBUSY);

    /* The application holds an APPLY; the STOP cannot finish. */
    app->hold_apply = true;
    (void)iow_request(app, 10, 1);
    iow_run_for(20 * IOW_MS);
    CHECK(app->held_apply != 0);
    /* Three more requests and the STOP in one submission. */
    releases = app->releases;
    for (uint32_t i = 0; i < 3; ++i) {
        iow_make_request(app, 11 + i, 1, &events[i]);
    }
    memset(&events[3], 0, sizeof(events[3]));
    events[3].replica = app->replica;
    events[3].kind = VSR_IO_EVENT_CORE;
    events[3].event.type = VSR_EVENT_STOP;
    CHECK(iow_submit(a, events, 4, &consumed) == VSR_OK && consumed == 4);
    iow_run_for(200 * IOW_MS);
    CHECK(!replica_stopped_state(app));
    CHECK(vsr_io_detach(app->replica) == VSR_EBUSY);
    /* The three queued requests were dropped, their leases returned. */
    CHECK(app->releases >= releases + 3);
    /* The APPLY completes; the STATUS STOPPED waits in the ring. */
    a->hold_ops = 1;
    app->hold_apply = false;
    iow_complete_held_apply(app);
    iow_run_for(100 * IOW_MS);
    CHECK(vsr_io_detach(app->replica) == VSR_EBUSY);
    a->hold_ops = 0;
    a->ex.ops->wake(a->ex.ctx); /* The caller polls again. */
    if (!iow_run_until(iow_app_stopped, app, 1000 * IOW_MS)) {
        iow_dump_node(a);
        CHECK(false);
    }
    CHECK(app->stopped_statuses == 1);
    iow_detach(app);

    /* The durable replica recovers and goes on. */
    app = iow_attach(a, 0, iow_cluster(4), 1, 1, VSR_START_RECOVER);
    if (!iow_run_until(iow_app_normal, app, 1000 * IOW_MS)) {
        iow_dump_node(a);
        CHECK(false);
    }
    g = single(app);
    iow_group_commit(&g, 1);
    iow_stop(app);
    iow_detach(app);

    /* A replicated replica (write-behind: its commits wait for no write)
     * reaches STOPPED with a record write in flight: detach is EBUSY until
     * the write completes. */
    iow.durability = VSR_REPLICATED;
    app = iow_attach(a, 0, iow_cluster(8), 1, 1, VSR_START_NEW);
    iow.durability = VSR_DURABLE;
    CHECK(iow_run_until(iow_app_normal, app, 1000 * IOW_MS));
    g = single(app);
    iow_group_commit(&g, 1);
    CHECK(iow_run_until(store_written, app, 1000 * IOW_MS));
    iow_rule(a, write_match, NULL, IOW_HOLD, 0, 1);
    iow_group_commit(&g, 1);
    CHECK(iow_run_until(held_something, a, 1000 * IOW_MS));
    iow_stop(app);
    CHECK(a->hook.held_count > 0);
    iow_run_for(100 * IOW_MS);
    CHECK(vsr_io_detach(app->replica) == VSR_EBUSY);
    iow_release_held(a);
    iow_detach(app);

    /* A caller stream from b to a; a's engine closes under it. */
    request = iow_pattern(77, 200000, 4096);
    request.hold = 1; /* The source is mid-stream when its engine closes. */
    b->hold_data = true;
    r = iow_stream_open(b, 1, UINT64_C(0x8000000000000001), &request);
    for (uint32_t i = 0; i < 100000 && b->held_data_count == 0; ++i) {
        CHECK(iow_round());
    }
    CHECK(b->held_data_count > 0);
    iow_close_io(a);
    CHECK(vsr_io_deinit(a->io) == VSR_EBUSY);
    CHECK(iow_run_until(iow_node_closed, a, 5000 * IOW_MS));
    CHECK(vsr_io_deinit(a->io) == VSR_OK);
    a->open = false;
    CHECK(a->sstreams[0].ended && a->sstreams[0].status == VSR_IO_CANCELLED);
    iow_release_data(b);
    for (uint32_t i = 0; i < 100000 && !r->ended; ++i) {
        CHECK(iow_round());
    }
    CHECK(r->ended && r->status == VSR_IO_RETRY && !r->mismatch);
    iow_close_node(b);
    iow_close();
}

/* -------------------------------------------------------------------------
 * The minimum configuration
 * ---------------------------------------------------------------------- */

/* A pool at vsr-io.h's minimum slab count with no caller share
 * (caller_slabs = 0), a slab more for each lease region of the one replica
 * an engine hosts (decisions/lease-slabs), and file slots at the documented
 * minimum: a group of three commits and checkpoints, and a learner fetches
 * the anchor (links, a library stream, the snapshot module's staging slabs
 * and its kept files all at once), then everyone closes. */
static void test_minimum(void)
{
    struct iow_group g;
    struct iow_app *learner;
    struct vsr_io_options options;
    struct vsr_io_layout layout;
    struct iow_node *n;
    struct vsr_io_limits *l = &iow.io_limits;
    uint64_t committed;

    iow_open_sim(4, seed(5), NULL);
    l->caller_slabs = 0;
    l->slabs = 2 * l->links + l->streams * (l->stream_window + 1) +
               4 * l->replicas + 5;
    l->file_slots = 1 + l->links + l->streams + 2 * l->replicas;
    options = iow_engine_options(&iow.node[0]);
    options.limits.slabs--;
    CHECK(vsr_io_layout(&options, &layout) == VSR_ELIMIT);
    options.limits.slabs++;
    CHECK(vsr_io_layout(&options, &layout) == VSR_OK);
    l->slabs += iow.limits.input_leases + l->events;
    g = iow_group_open(3, iow_cluster(5));
    iow_group_commit(&g, 6);
    (void)checkpoint_group(&g);
    iow_group_commit(&g, 3);
    (void)checkpoint_group(&g);
    iow_authorize(iow_cluster(5), 4, 4);
    n = iow_node_open(3);
    learner = iow_attach(n, 0, iow_cluster(5), 4, 3, VSR_START_JOIN);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    CHECK(learner->fetches_ok >= 1);
    iow_group_commit(&g, 3);
    g.apps[3] = learner;
    g.count = 4;
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Receiving with the cache holding leases
 * ---------------------------------------------------------------------- */

struct applied_op {
    const struct iow_group *group;
    uint64_t op;
};

static bool group_applied_op(void *ctx)
{
    const struct applied_op *want = ctx;

    return iow_group_applied(want->group, want->op);
}

/* Guards decisions/lease-slabs: the pool covers every lease region of the
 * attached replica, so receiving never stalls on slabs the core's cache
 * holds. A MESSAGE lease keeps its whole slab, however small the message,
 * and a backup's core keeps the lease of every cached log entry until a later
 * entry overwrites it. The nodes' pools are at the rule's minimum, the
 * `vsr_io_layout` one plus a slab for each of the 48 input leases and 16
 * events; the backups' log caches and pinned bytes are large enough to keep
 * that many 1 KiB entries, so the core never releases one for want of
 * leases or bytes and refuses no input. Three replicas commit a stream of
 * requests and every member applies each of them.
 *
 * Before the rule the pool held only the `vsr_io_layout` minimum, nine slabs
 * for the ring: the cache held all of them within a few dozen commits,
 * `kernel_count` was 0, every receive ended with -ENOBUFS and no input was
 * refused, so nothing could arrive to overwrite an entry, and the backups
 * stopped applying for good. */
static void test_receive_leases(void)
{
    enum { REQUESTS = 100 };
    struct iow_group g;
    struct vsr_io_limits *l = &iow.io_limits;
    struct vsr_limits *core = &iow.limits;
    struct applied_op want;
    struct iow_app *primary;
    struct iow_app *backup;
    uint64_t number[5] = {0};
    uint64_t committed;
    uint32_t slabs;

    iow_open_sim(3, seed(7), NULL);
    iow.request_bytes = 1024;
    core->input_leases = 48;
    core->log_cache_entries = 64;
    core->command_bytes = 1024;
    core->message_bytes = 2048;
    core->batch_entries = 1;
    core->pinned_payload_bytes = 256 * 1024;
    l->replicas = 1;
    l->links = 4;
    l->streams = 1;
    l->stream_window = 1;
    l->slab_bytes = 8192;
    l->caller_slabs = 0;
    l->buffer_regions = 2;
    /* The `vsr_io_layout` minimum, and a slab for each lease region. */
    slabs = 2 * l->links + l->streams * (l->stream_window + 1) +
            4 * l->replicas + 5;
    l->slabs = slabs + core->input_leases + l->events;
    g = iow_group_open(3, iow_cluster(8));
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    backup = g.apps[(index_of(&g, primary) + 1) % 3];
    for (uint32_t i = 0; i < REQUESTS; ++i) {
        struct replies_seen seen;
        uint64_t client = 1 + i % 4;

        seen.app = primary;
        seen.replies = primary->replies + 1;
        (void)iow_request(primary, client, ++number[client]);
        if (!iow_run_until(replies_seen, &seen, 1000 * IOW_MS)) {
            break; /* No quorum is left; the check below reports it. */
        }
    }
    committed = committed_of(primary);
    want.group = &g;
    want.op = committed;
    if (committed < REQUESTS ||
        !iow_run_until(group_applied_op, &want, 5000 * IOW_MS)) {
        for (uint32_t i = 0; i < g.count; ++i) {
            const struct vsr_io *io = g.apps[i]->node->io;

            fprintf(stderr,
                    "node %u: applied %" PRIu64 " of %" PRIu64
                    ", ring %u, free %u, internal %u, starved %d, "
                    "leases free %u of %u, queued messages %u, refused %" PRIu64
                    "\n",
                    g.apps[i]->node->index, g.apps[i]->applied_op, committed,
                    io->pool.kernel_count, io->pool.free_count,
                    io->pool.internal_taken, io->pool.starved,
                    g.apps[i]->replica->leases_free,
                    g.apps[i]->replica->regions_count,
                    g.apps[i]->replica->messages_count,
                    g.apps[i]->replica->rejected + io->events_rejected);
        }
        CHECK(false);
    }
    CHECK(backup->applied_op == committed);
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * A hot LOAD in the log cache while the ring wraps
 * ---------------------------------------------------------------------- */

/* Guards decisions/hot-load-copies: a result the core's log cache keeps
 * while the tail ring wraps holds no STORE. A lagging peer needs entries the
 * sender no longer has cached (a log cache of 16 entries, a peer 30 ops
 * behind), so the sender LOADs them: the newer part of the gap is still in
 * its ring, a hot LOG load, and the cache keeps the result until later
 * entries overwrite it. The commits that follow are 1 KB entries, which wrap
 * the ring within a few of them. While a hot result pointed into the ring,
 * its lease pinned the ring from the result's first record on, and the
 * eleventh of those commits was held for ever: the pinned range reached more
 * than a ring behind `head` (the ring rule's pinned_payload_bytes term counts
 * the payload, not the range), and the entries that would have released the
 * lease needed that STORE. With the copy only unwritten bytes hold a STORE,
 * and the group commits them all. */
static void test_hot_load_wrap(void)
{
    enum { LAG = 30, WRAP = 40 };
    struct iow_group g;
    struct iow_app *primary;
    struct iow_node *lagging;
    uint64_t committed;
    uint32_t index;
    bool wrapped = false;

    iow_open_sim(3, seed(11), NULL);
    iow.limits.log_cache_entries = 16;
    iow.limits.command_bytes = 1024;
    iow.limits.pinned_payload_bytes = 16384;
    g = iow_group_open(3, iow_cluster(11));
    /* A backup is cut off while 30 small requests commit. */
    iow.request_bytes = 8;
    iow_group_commit(&g, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = (index_of(&g, primary) + 1) % 3;
    lagging = g.apps[index]->node;
    vsr_sim_isolate(iow.sim, lagging->index, 1);
    iow_group_commit(&g, LAG);
    vsr_sim_isolate(iow.sim, lagging->index, 0);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    /* Large requests wrap the ring while the results are cached. */
    iow.request_bytes = 1000;
    iow_group_commit(&g, WRAP);
    committed = committed_of(iow_group_primary(&g));
    for (uint32_t i = 0; i < 3; ++i) {
        const struct vsr_io_store *store = &g.apps[i]->replica->store;

        wait_caught_up(g.apps[i], committed);
        wrapped = wrapped || store->head > 2 * store->ring_size;
    }
    CHECK(wrapped);
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Commands up to a slab
 * ---------------------------------------------------------------------- */

/* The bytes of the COMMAND iow_make_request builds for (client, number),
 * copied into `out`; the lease is the caller's again. */
static uint32_t command_of(struct iow_app *app, uint64_t client,
                           uint64_t number, unsigned char *out)
{
    struct vsr_io_event event;
    const struct vsr_request *request;
    const struct vsr_blob *body;
    uint32_t size = 0;

    iow_make_request(app, client, number, &event);
    request = event.event.data;
    body = request->body;
    for (uint32_t i = 0; i < body->count; ++i) {
        CHECK(size + body->spans[i].size <= IOW_COMMAND_MAX);
        memcpy(out + size, body->spans[i].data, body->spans[i].size);
        size += (uint32_t)body->spans[i].size;
    }
    CHECK(size == body->size && size == iow.request_bytes);
    iow_lease_forget(app, event.event.lease);
    return size;
}

/* Commands of `size` bytes of different requests differ past their 8-byte
 * numbers, and one request's are the same each time it is built. */
static void check_command_bytes(struct iow_app *app, uint32_t size)
{
    static unsigned char a[IOW_COMMAND_MAX];
    static unsigned char b[IOW_COMMAND_MAX];

    iow.request_bytes = size;
    (void)command_of(app, 1, 5, a);
    (void)command_of(app, 2, 5, b);
    CHECK(memcmp(a, b, 8) == 0 && memcmp(a + 8, b + 8, size - 8) != 0);
    (void)command_of(app, 1, 6, b);
    CHECK(memcmp(a + 8, b + 8, size - 8) != 0);
    (void)command_of(app, 1, 5, b);
    CHECK(memcmp(a, b, size) == 0);
}

/* Commands from 64 bytes up to the largest one slab carries
 * (iow_largest_command), for the seeded I/O scheduler's sizes
 * (docs/design/iocluster.md): with blocks of 512 and 4096 bytes and slabs of
 * 16 and 64 KiB, a group of three commits commands of both sizes, and every
 * replica's digest, which folds every byte of each command, is the cluster's
 * history (W2). A command one byte larger, with message_bytes one larger
 * too, is refused by the attach's layout with ELIMIT: the largest is the
 * largest. Two commands of one size from different requests differ past
 * their numbers, and no lease holds a command's bytes (the _Static_assert of
 * tests/lib/io_world.h bounds struct iow_lease at 1536 bytes). */
static void test_large_commands(void)
{
    static const uint32_t blocks[] = {512, 4096};
    static const uint32_t slabs[] = {16384, 65536};

    CHECK(sizeof(struct iow_lease) <= 1536);
    for (uint32_t b = 0; b < 2; ++b) {
        for (uint32_t s = 0; s < 2; ++s) {
            struct vsr_io_replica_layout layout;
            struct iow_group g;
            struct iow_app *probe;
            uint32_t message = 0;
            uint32_t largest;

            iow_open_sim_sized(3, seed(12 + 2 * b + s), NULL, blocks[b]);
            CHECK(iow.store.block_bytes == blocks[b]);
            iow.io_limits.slab_bytes = slabs[s];
            largest = iow_largest_command(&message);
            printf("block %u, slab %u: largest command %u, message_bytes "
                   "%u\n",
                   blocks[b], slabs[s], largest, message);
            CHECK(largest >= 64 && largest <= IOW_COMMAND_MAX);
            CHECK(message >= largest + iow.limits.manifest_bytes);
            iow.limits.command_bytes = largest;
            iow.limits.message_bytes = message;
            /* The core's rule: a message, two commands, manifests and a
             * result; ample. */
            iow.limits.pinned_payload_bytes = 4 * (uint64_t)message + 4096;
            g = iow_group_open(3, iow_cluster(12));
            check_command_bytes(g.apps[0], 64);
            check_command_bytes(g.apps[0], largest);
            iow.request_bytes = 64;
            iow_group_commit(&g, 4);
            iow.request_bytes = largest;
            iow_group_commit(&g, 4);
            for (uint32_t i = 0; i < 3; ++i) {
                wait_caught_up(g.apps[i], committed_of(iow_group_primary(&g)));
            }
            iow_check_answers(&g);
            /* One byte over, with the message_bytes it needs, at the second
             * replica slot of a node. */
            probe = &g.apps[0]->node->apps[1];
            probe->node = g.apps[0]->node;
            iow.limits.command_bytes = (uint64_t)largest + 1;
            iow.limits.message_bytes =
                iow.limits.command_bytes + iow.limits.manifest_bytes;
            iow_replica_options(probe, iow_cluster(13), 1, 1, VSR_START_NEW, 0);
            CHECK(vsr_io_replica_layout(probe->node->io, &probe->options,
                                        &layout) == VSR_ELIMIT);
            iow_group_close(&g);
            iow_close();
        }
    }
}

/* -------------------------------------------------------------------------
 * A full send queue
 * ---------------------------------------------------------------------- */

/* A RECONFIGURE adds a fourth member whose node is not running yet: the
 * epoch transition broadcasts START_EPOCH to both groups, and every SEND
 * to the missing node fails. With its node's send queue one message deep,
 * each rebroadcast evicts the queued START_EPOCH (not on the wire) with
 * RETRY; the epochs extension restarts its broadcast at any failed SEND,
 * so an eviction completed within the same poll fed the RETRY back at
 * once and the poll never ended. Evicted SENDs wait retry_ns like refused
 * ones (decisions/step-loop): the members poll finitely, and once the fourth
 * node runs (JOIN) it completes the transition and the group of four
 * commits. */
static void test_queue_full(void)
{
    struct iow_group g;
    struct iow_app *primary;
    struct iow_app *fourth;
    struct replies_seen seen;
    struct vsr_io_stats before;
    struct vsr_io_stats after;
    uint64_t committed;

    iow_open_sim(4, seed(8), NULL);
    iow.io_limits.link_queue = 1;
    g = iow_group_open(3, iow_cluster(10));
    iow_group_commit(&g, 2);
    iow_authorize(iow_cluster(10), 4, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    vsr_io_get_stats(primary->node->io, &before);
    seen.app = primary;
    seen.replies = primary->replies + 1;
    (void)iow_reconfigure(primary, 9, 1, 1, 4);
    CHECK(iow_run_until(replies_seen, &seen, 5000 * IOW_MS));
    CHECK(primary->last_reply_status == VSR_REPLY_OK);
    iow_run_for(1000 * IOW_MS);
    vsr_io_get_stats(primary->node->io, &after);
    /* Retries paced by retry_ns: at most a few hundred per second. */
    CHECK(after.messages_retried - before.messages_retried < 2000);
    fourth =
        iow_attach(iow_node_open(3), 0, iow_cluster(10), 4, 3, VSR_START_JOIN);
    g.apps[3] = fourth;
    g.count = 4;
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_commit(&g, 3);
    committed = committed_of(iow_group_primary(&g));
    for (uint32_t i = 0; i < 4; ++i) {
        wait_caught_up(g.apps[i], committed);
    }
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * A peer that stays away
 * ---------------------------------------------------------------------- */

/* A learner warms up, then its node crashes: the members keep sending it
 * epoch messages (EPOCH_STARTED goes to an authenticated learner), which
 * queue on its node while every dial fails, until the queue (link_queue 2
 * here) is full; each later SEND then evicts the oldest one not on the
 * wire with RETRY. The core answers a failed epoch SEND by sending it
 * again, so an eviction completed within the same poll fed that RETRY
 * back at once and the poll never ended. Evicted SENDs wait retry_ns like
 * refused ones (decisions/step-loop); the members poll finitely, the group
 * commits, and the learner catches up once it returns. */
static void test_learner_down(void)
{
    struct iow_group g;
    struct iow_app *learner;
    struct iow_node *n;
    struct vsr_io_stats before;
    struct vsr_io_stats after;
    struct iow_app *primary;
    uint64_t committed;

    iow_open_sim(4, seed(7), NULL);
    iow.io_limits.link_queue = 2;
    g = iow_group_open(3, iow_cluster(9));
    iow_group_commit(&g, 2);
    iow_authorize(iow_cluster(9), 4, 4);
    n = iow_node_open(3);
    learner = iow_attach(n, 0, iow_cluster(9), 4, 3, VSR_START_JOIN);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    iow_crash(n);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    vsr_io_get_stats(primary->node->io, &before);
    iow_run_for(1000 * IOW_MS);
    iow_group_commit(&g, 4);
    vsr_io_get_stats(primary->node->io, &after);
    /* Retries are paced by retry_ns (5 ms): hundreds in a second at most,
     * not an unbounded number within one poll. */
    CHECK(after.messages_retried - before.messages_retried < 2000);
    iow_restart(n);
    iow_replica_options(&n->apps[0], iow_cluster(9), 4, 3, VSR_START_RECOVER,
                        0);
    learner = iow_attach_with(n, 0);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    g.apps[3] = learner;
    g.count = 4;
    iow_group_close(&g);
    iow_close();
}

/* A backup's node crashes and stays away while the group commits burst
 * after burst, each three times batch_entries (8 in this world) requests. A
 * SEND to it waits for a dial that fails and ends RETRY, which takes the
 * primary back to the last entry that peer prepared, so no PREPARE ever
 * carries it more than a batch past that. Applying an entry once waited
 * until the commitment had been sent to every member: with one dead the
 * group applied a batch more and then never answered anybody again. No
 * entry but an epoch's boundary waits for a peer now
 * (docs/design/core/replication.md, "Commit notification"): the same
 * primary, in the same view, answers each request the first time it is
 * asked, with RETRYs coming back from the dead peer all along. The backup
 * then recovers from its own log and catches up. */
static void test_backup_down(void)
{
    enum { BURSTS = 3, BURST = 24 };
    struct iow_group g;
    struct iow_app *primary;
    struct iow_node *n;
    struct vsr_io_stats before;
    struct vsr_io_stats after;
    uint64_t committed;
    uint64_t replies;
    uint64_t view;
    uint32_t index;

    iow_open_sim(3, seed(10), NULL);
    g = iow_group_open(3, iow_cluster(13));
    iow_group_commit(&g, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    CHECK(primary->options.core.limits.batch_entries * 3 <= BURST);
    index = (index_of(&g, primary) + 1) % 3;
    n = g.apps[index]->node;
    iow_crash(n);
    committed = committed_of(primary);
    replies = primary->replies;
    view = primary->status.view;
    for (uint32_t i = 0; i < BURSTS; ++i) {
        vsr_io_get_stats(primary->node->io, &before);
        iow_group_commit(&g, BURST);
        iow_run_for(200 * IOW_MS); /* Past the longest wait for a dial. */
        vsr_io_get_stats(primary->node->io, &after);
        CHECK(after.messages_retried > before.messages_retried);
    }
    CHECK(iow_group_primary(&g) == primary && primary->status.view == view);
    CHECK(primary->replies == replies + BURSTS * BURST);
    CHECK(committed_of(primary) >= committed + BURSTS * BURST);
    iow_restart(n);
    g.apps[index] = recover(n, iow_cluster(13), index + 1, 3, 0);
    committed = committed_of(primary);
    wait_caught_up(g.apps[index], committed);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_close(&g);
    iow_close();
}

static bool write_record(void *ctx, const struct vsr_io_sqe *sqe)
{
    (void)ctx;
    return VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
           iow_slot_kind(sqe->user_data) == VSR_IO_SLOT_WRITE;
}

static bool store_waits(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.error == 0);
    return store.waiting == EIO;
}

static bool store_flushed(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store.waiting == 0 && store.unwritten_bytes == 0 &&
           store.durable == store.readable;
}

/* A replicated group with a backup whose record writes fail for a while: it
 * says that it waits, applies what the group commits meanwhile, writes it all
 * once the disk works, and after a crash recovers it from its own log. */
static void test_write_errors(void)
{
    struct iow_group g;
    struct iow_app *primary;
    struct iow_node *n;
    struct vsr_io_store_status store;
    uint64_t committed;
    uint64_t readable;
    uint32_t index;

    iow_open_sim(3, seed(9), NULL);
    iow.durability = VSR_REPLICATED;
    g = iow_group_open(3, iow_cluster(12));
    iow_group_commit(&g, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = (index_of(&g, primary) + 1) % 3;
    n = g.apps[index]->node;
    iow_rule(n, write_record, NULL, IOW_FAIL, -EIO, 8);
    iow_group_commit(&g, 6);
    CHECK(iow_run_until(store_waits, g.apps[index], 10000 * IOW_MS));
    iow_group_commit(&g, 2);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    CHECK(iow_run_until(store_flushed, g.apps[index], 10000 * IOW_MS));
    CHECK(iow_rule_hits(n) == 8);
    vsr_io_replica_status(g.apps[index]->replica, NULL, &store);
    readable = store.readable;
    iow_crash(n);
    iow_restart(n);
    g.apps[index] = recover(n, iow_cluster(12), index + 1, 3, 0);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    vsr_io_replica_status(g.apps[index]->replica, NULL, &store);
    CHECK(store.readable >= readable && store.error == 0);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_close(&g);
    iow_close();
}

/* A backup whose application is slow has entries to apply that neither its ring
 * nor its log cache holds, and its disk fails every read for a while, so the
 * LOADs of them wait: it says so, stays NORMAL in the same view and applies no
 * more. Its writes and flushes go on: the third member is down, so the group
 * commits with the PREPARE_OKs of this backup or not at all. Once the disk
 * works the LOADs complete and the backup applies every entry. `stopped`: its
 * disk doesn't work again, and the backup is stopped and detached. */
static void read_errors(bool stopped)
{
    enum { ENTRIES = 60 };
    struct vsr_sim_disk_faults faults;
    struct iow_group g;
    struct iow_app *primary;
    struct iow_app *backup;
    struct iow_node *n;
    struct vsr_io_store_status store;
    struct vsr_status core;
    uint64_t committed;
    uint64_t behind;
    uint64_t view;
    uint32_t index;

    iow_open_sim(3, seed(stopped ? 16 : 15), NULL);
    /* The backup takes entries it can't apply: open ops, which the slots
     * bound (decisions/uncommitted-tail-moves). */
    iow.segments = 16;
    g = iow_group_open(3, iow_cluster(stopped ? 16 : 15));
    iow_group_commit(&g, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = (index_of(&g, primary) + 1) % 3;
    backup = g.apps[index];
    n = backup->node;
    backup->hold_apply = true;
    iow_group_commit(&g, ENTRIES);
    committed = committed_of(primary);
    CHECK(backup->held_apply != 0);
    faults = iow.sim_options.faults.disk;
    faults.error_ppm = 1000000;
    faults.error_ops = VSR_SIM_DISK_READ;
    vsr_sim_set_node_disk(iow.sim, n->index, &faults);
    backup->hold_apply = false;
    iow_complete_held_apply(backup);
    CHECK(iow_run_until(store_waits, backup, 10000 * IOW_MS));
    vsr_io_replica_status(backup->replica, &core, NULL);
    view = core.view;
    behind = backup->applied_op;
    CHECK(behind < committed);
    iow_crash(g.apps[(index_of(&g, primary) + 2) % 3]->node);
    for (uint32_t i = 0; i < 4; ++i) {
        iow_group_commit(&g, 2);
        iow_run_for(500 * IOW_MS);
        CHECK(store_waits(backup));
        vsr_io_replica_status(backup->replica, &core, &store);
        CHECK(core.state == VSR_STATE_NORMAL && core.view == view);
        CHECK(store.durable == store.readable);
    }
    CHECK(backup->applied_op == behind);
    committed = committed_of(primary);
    CHECK(committed >= ENTRIES + 8);
    if (stopped) {
        iow_stop(backup);
        iow_detach(backup);
        iow_group_close(&g);
        iow_close();
        return;
    }
    vsr_sim_set_node_disk(iow.sim, n->index, NULL);
    wait_caught_up(backup, committed);
    CHECK(iow_run_until(store_flushed, backup, 10000 * IOW_MS));
    vsr_io_replica_status(backup->replica, &core, &store);
    CHECK(store.error == 0 && core.view == view);
    iow_group_commit(&g, 2);
    iow_group_close(&g);
    iow_close();
}

static void test_read_errors(void)
{
    read_errors(false);
    read_errors(true);
}

/* -------------------------------------------------------------------------
 * A listener's failures (decisions/one-accept-at-a-time)
 * ---------------------------------------------------------------------- */

static int32_t waiting_of(const struct iow_node *n)
{
    struct vsr_io_stats stats;

    vsr_io_get_stats(n->io, &stats);
    return stats.waiting;
}

static bool waits_addrinuse(void *ctx)
{
    return waiting_of(ctx) == EADDRINUSE;
}

/* The rules iow_rule placed second and third: the ACCEPTs' faults. */
static uint32_t accept_hits(const struct iow_node *n)
{
    return n->hook.rules[1].hits + n->hook.rules[2].hits;
}

static bool listener_up(void *ctx)
{
    const struct iow_node *n = ctx;
    struct vsr_io_stats stats;

    vsr_io_get_stats(n->io, &stats);
    return accept_hits(n) == 4 && stats.waiting == 0 && stats.links >= 2;
}

/* No engine of the world has stopped. */
static void check_running(void)
{
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct vsr_io_stats stats;

        if (!iow.node[i].open) {
            continue;
        }
        vsr_io_get_stats(iow.node[i].io, &stats);
        CHECK(stats.failure == 0);
    }
}

/* A running group's backup comes back with a listener that fails: the
 * hook makes its ACCEPTs complete -EADDRINUSE once, then -ENOMEM three
 * times, and its own dials fail meanwhile, so that its links come from
 * its peers' dials. The first ACCEPT ends its setup chain, so the setup is
 * made again after the backoff and EADDRINUSE shows in `waiting`; the
 * -ENOMEMs fail the next setups unshown. No engine stops, the group
 * answers meanwhile, and once a setup succeeds `waiting` clears and the
 * peers' dials link. */
static void test_listener_faults(void)
{
    struct iow_group g;
    struct iow_app *primary;
    struct iow_node *n;
    uint32_t index;

    iow_open_sim(3, seed(17), NULL);
    g = iow_group_open(3, iow_cluster(17));
    iow_group_commit(&g, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = (index_of(&g, primary) + 1) % 3;
    n = g.apps[index]->node;
    iow_crash(n);
    iow_group_commit(&g, 2);
    iow_restart(n);
    iow_rule(n, iow_match_opcode, (void *)(uintptr_t)VSR_IO_SQE_CONNECT,
             IOW_FAIL, -ECONNREFUSED, 100000);
    iow_rule(n, iow_match_opcode, (void *)(uintptr_t)VSR_IO_SQE_ACCEPT,
             IOW_FAIL, -EADDRINUSE, 1);
    iow_rule(n, iow_match_opcode, (void *)(uintptr_t)VSR_IO_SQE_ACCEPT,
             IOW_FAIL, -ENOMEM, 3);
    g.apps[index] = recover(n, iow_cluster(17), index + 1, 3, 0);
    CHECK(iow_run_until(waits_addrinuse, n, 10000 * IOW_MS));
    check_running();
    iow_group_commit(&g, 2);
    check_running();
    CHECK(iow_run_until(listener_up, n, 20000 * IOW_MS));
    check_running();
    iow_rules_clear(n);
    wait_caught_up(g.apps[index], committed_of(iow_group_primary(&g)));
    iow_group_commit(&g, 2);
    check_running();
    CHECK(waiting_of(n) == 0);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Refused submissions
 * ---------------------------------------------------------------------- */

static void check_group_running(const struct iow_group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        struct vsr_io_stats stats;

        CHECK(g->apps[i]->node->open);
        vsr_io_get_stats(g->apps[i]->node->io, &stats);
        CHECK(stats.failure == 0 && stats.closed == 0);
    }
}

/* Every engine submission of the primary's node is refused ENOMEM, nothing
 * taken, for a second; then, for another, refused after taking a prefix of
 * three records. Its loop keeps what was not taken and offers it again
 * after the engine's backoff (include/vsr-io.h): no engine stops, and once
 * the fault ends the group answers a new request. */
static void test_submit_refused(void)
{
    struct iow_group g;
    struct iow_node *n;
    uint32_t refused;

    iow_open_sim(3, seed(12), NULL);
    g = iow_group_open(3, iow_cluster(14));
    iow_group_commit(&g, 2);
    n = iow_group_primary(&g)->node;
    iow_fail_submit(n, -ENOMEM, 0);
    iow_run_for(1000 * IOW_MS);
    refused = n->hook.refused;
    CHECK(refused > 0 && n->kept_count > 0);
    check_group_running(&g);
    iow_fail_submit(n, -ENOMEM, 3);
    iow_run_for(1000 * IOW_MS);
    CHECK(n->hook.refused > refused);
    check_group_running(&g);
    iow_fail_submit(n, 0, 0);
    iow_group_commit(&g, 2);
    check_group_running(&g);
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Two groups on the same engines
 * ---------------------------------------------------------------------- */

/* Each of three engines hosts a replica of two groups: both commit over
 * the same links, one engine crashes and both of its replicas recover
 * with RECOVER while the other groups' members go on. */
static void test_two_groups(void)
{
    struct iow_group g1;
    struct iow_group g2;
    uint64_t committed;
    struct iow_node *n;

    iow_open_sim(3, seed(6), NULL);
    for (uint32_t i = 0; i < 3; ++i) {
        iow_node_open(i);
    }
    iow_mesh(3, iow_cluster(6));
    iow_mesh(3, iow_cluster(7));
    memset(&g1, 0, sizeof(g1));
    memset(&g2, 0, sizeof(g2));
    g1.count = g2.count = 3;
    for (uint32_t i = 0; i < 3; ++i) {
        g1.apps[i] = iow_attach(&iow.node[i], 0, iow_cluster(6), i + 1, 3,
                                VSR_START_NEW);
        g2.apps[i] = iow_attach(&iow.node[i], 1, iow_cluster(7), i + 1, 3,
                                VSR_START_NEW);
    }
    CHECK(iow_run_until(iow_group_normal, &g1, 20000 * IOW_MS));
    CHECK(iow_run_until(iow_group_normal, &g2, 20000 * IOW_MS));
    iow_group_commit(&g1, 4);
    iow_group_commit(&g2, 4);
    n = &iow.node[2];
    iow_crash(n);
    iow_group_commit(&g1, 2);
    iow_group_commit(&g2, 2);
    iow_restart(n);
    iow_replica_options(&n->apps[0], iow_cluster(6), 3, 3, VSR_START_RECOVER,
                        0);
    g1.apps[2] = iow_attach_with(n, 0);
    iow_replica_options(&n->apps[1], iow_cluster(7), 3, 3, VSR_START_RECOVER,
                        0);
    g2.apps[2] = iow_attach_with(n, 1);
    committed = committed_of(iow_group_primary(&g1));
    wait_caught_up(g1.apps[2], committed);
    committed = committed_of(iow_group_primary(&g2));
    wait_caught_up(g2.apps[2], committed);
    iow_group_commit(&g1, 2);
    iow_group_commit(&g2, 2);
    for (uint32_t i = 0; i < 3; ++i) {
        iow_core_event(g2.apps[i], VSR_EVENT_STOP, 0, 0, NULL, 0);
    }
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(iow_run_until(iow_app_stopped, g2.apps[i], 5000 * IOW_MS));
        iow_detach(g2.apps[i]);
    }
    iow_group_close(&g1);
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
    RUN(test_attach_modes);
    RUN(test_group_lifecycle);
    RUN(test_replace_member);
    RUN(test_admission);
    RUN(test_close_ordering);
    RUN(test_minimum);
    RUN(test_receive_leases);
    RUN(test_hot_load_wrap);
    RUN(test_large_commands);
    RUN(test_two_groups);
    RUN(test_learner_down);
    RUN(test_backup_down);
    RUN(test_queue_full);
    RUN(test_write_errors);
    RUN(test_read_errors);
    RUN(test_listener_faults);
    RUN(test_submit_refused);
#undef RUN
    return 0;
}
