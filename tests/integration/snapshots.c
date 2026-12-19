#include "config.h"

#include "io/engine.h"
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
 * Snapshots end to end over the simulation: the joint ops with engines on
 * both sides of a fetch. Each application puts its digest in the manifest
 * at CAPTURE and serves the image over a caller stream (fetch_by_stream),
 * while the engine's snapshot module writes, syncs, serves, fetches,
 * verifies, renames, loads and drops the clients files over library
 * streams; the harness checks every APPLY, INSTALL and reply against the
 * cluster's history (tests/lib/io_world), with the purity guard armed.
 *
 * The scenarios: a JOIN learner fetching a member's clients file (byte for
 * byte) and the application's image over a caller stream beside it,
 * RESTORE and INSTALL, and recovery of the anchor's file after a crash
 * (decisions/base-file-at-recovery); durable files and drops over repeated
 * checkpoints; a replicated replica's DROP ending without a request, or
 * under a STOP; a CAPTURE cut short by a crash, whose clients file the next
 * start unlinks (decisions/stray-store-files); a corrupt source's FETCH completing FAILED, never fencing
 * the learner; an outcome the module decides in its prepare waking the
 * loop at once (decisions/snapshot-fetch); a member whose application lost or
 * damaged the image of its checkpoint recovering from its peers
 * (decisions/image-installed-before-the-row).
 *
 * IOW_TEST=name runs one test; IOW_SEED=n shifts every test's seed;
 * IOW_TRACE=1 prints the simulation's trace.
 */

static uint64_t seed_base;

static uint64_t seed(uint64_t own)
{
    return seed_base != 0 ? seed_base * 1000u + own : own;
}

static uint64_t committed_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.committed;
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

struct anchored {
    struct iow_group *g;
    uint64_t op;
};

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

/* Every member applies the primary's commitment and checkpoints there. */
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
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL && g->apps[i]->attached) {
            iow_core_event(g->apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        }
    }
    anchor.g = g;
    anchor.op = op;
    CHECK(iow_run_until(group_anchored, &anchor, 5000 * IOW_MS));
    return op;
}

/* The clients files of a replica's directory on its node. */
struct listing {
    uint32_t count;
    char names[16][VSR_SIM_NAME_BYTES];
    uint64_t sizes[16];
    uint32_t temporary; /* Names ending in .tmp. */
};

static void list_clients(const struct iow_app *app, struct listing *out)
{
    uint32_t count = 0;

    memset(out, 0, sizeof(*out));
    CHECK(vsr_sim_dir_count(iow.sim, app->node->index, app->path, &count) == 0);
    for (uint32_t i = 0; i < count; ++i) {
        char name[VSR_SIM_NAME_BYTES];
        uint64_t size = 0;
        size_t length;

        CHECK(vsr_sim_dir_entry(iow.sim, app->node->index, app->path, i, name,
                                sizeof(name), &size) == 0);
        if (strncmp(name, "clients-", 8) != 0) {
            continue;
        }
        length = strlen(name);
        if (length > 4 && strcmp(name + length - 4, ".tmp") == 0) {
            out->temporary++;
            continue;
        }
        CHECK(out->count < 16);
        memcpy(out->names[out->count], name, length + 1);
        out->sizes[out->count] = size;
        out->count++;
    }
}

static void read_file(const struct iow_app *app, const char *name,
                      unsigned char *bytes, size_t size, bool durable)
{
    char path[512];
    size_t read = 0;

    snprintf(path, sizeof(path), "%s/%s", app->path, name);
    if (durable) {
        CHECK(vsr_sim_file_read_durable(iow.sim, app->node->index, path, 0,
                                        bytes, size, &read) == 0);
    } else {
        CHECK(vsr_sim_file_read(iow.sim, app->node->index, path, 0, bytes, size,
                                &read) == 0);
    }
    CHECK(read == size);
}

static uint32_t clients_of(const struct iow_app *app)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store.clients;
}

static void fetch_by_stream(struct iow_group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL) {
            g->apps[i]->fetch_by_stream = true;
        }
    }
}

/* -------------------------------------------------------------------------
 * Capture, fetch, restore
 * ---------------------------------------------------------------------- */

/* Three members commit for four clients and checkpoint: each captures its
 * own clients file (the module's library half) and the application's
 * digest (the caller's half), then syncs and publishes it. A JOIN learner
 * adopts a member's anchor: its engine pulls the clients file over a
 * library stream from the member's node, verifies it as it arrives,
 * renames it into place and forwards the FETCH, whose caller pulls the
 * application's image over a caller stream beside it; the RESTORE loads
 * the file as the learner's client base and INSTALL takes the digest.
 * The fetched file is byte for byte the member's, the learner's store
 * knows every client, and after a crash the learner recovers the anchor's
 * clients file with its log (decisions/base-file-at-recovery). */
static void test_fetch_restore(void)
{
    struct iow_group g;
    struct iow_app *learner;
    struct iow_node *n;
    struct listing mine;
    uint64_t committed;
    bool matched = false;

    iow_open_sim(4, seed(1), NULL);
    g = iow_group_open(3, iow_cluster(1));
    fetch_by_stream(&g);
    iow_group_commit(&g, 8);
    (void)checkpoint_group(&g);
    iow_group_commit(&g, 2);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(g.apps[i]->captures >= 1 && g.apps[i]->syncs >= 1);
        CHECK(clients_of(g.apps[i]) == 4);
    }
    iow_authorize(iow_cluster(1), 4, 4);
    n = iow_node_open(3);
    learner = iow_attach(n, 0, iow_cluster(1), 4, 3, VSR_START_JOIN);
    learner->fetch_by_stream = true;
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    CHECK(learner->fetches_ok >= 1 && learner->installs >= 1);
    CHECK(clients_of(learner) == 4);
    /* The fetched clients file is a member's, byte for byte, and no
     * temporary file is left. */
    list_clients(learner, &mine);
    CHECK(mine.count >= 1 && mine.temporary == 0);
    for (uint32_t i = 0; i < 3 && !matched; ++i) {
        struct listing theirs;

        list_clients(g.apps[i], &theirs);
        for (uint32_t k = 0; k < theirs.count; ++k) {
            for (uint32_t m = 0; m < mine.count; ++m) {
                if (strcmp(theirs.names[k], mine.names[m]) == 0) {
                    static unsigned char a[65536];
                    static unsigned char b[65536];

                    CHECK(theirs.sizes[k] == mine.sizes[m]);
                    CHECK(mine.sizes[m] <= sizeof(a));
                    read_file(g.apps[i], theirs.names[k], a, theirs.sizes[k],
                              false);
                    read_file(learner, mine.names[m], b, mine.sizes[m], false);
                    CHECK(memcmp(a, b, mine.sizes[m]) == 0);
                    matched = true;
                }
            }
        }
    }
    CHECK(matched);
    /* A crash and RECOVER: the anchor's clients file comes back with the
     * log. */
    iow_group_commit(&g, 2);
    iow_crash(n);
    iow_restart(n);
    iow_replica_options(&n->apps[0], iow_cluster(1), 4, 3, VSR_START_RECOVER,
                        0);
    learner = iow_attach_with(n, 0);
    learner->fetch_by_stream = true;
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    CHECK(clients_of(learner) == 4);
    g.apps[3] = learner;
    g.count = 4;
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Sync and drop
 * ---------------------------------------------------------------------- */

/* Durable replicas checkpoint repeatedly: every clients file a published
 * anchor names is on the medium (the durable prefix the crash model keeps
 * equals the file), and the files of anchors the core moved past are
 * dropped, so a directory never holds more than a few. */
static void test_sync_drop(void)
{
    struct iow_group g;

    iow_open_sim(3, seed(2), NULL);
    g = iow_group_open(3, iow_cluster(2));
    for (uint32_t round = 0; round < 5; ++round) {
        iow_group_commit(&g, 3);
        (void)checkpoint_group(&g);
        iow_run_for(50 * IOW_MS);
        for (uint32_t i = 0; i < 3; ++i) {
            struct listing files;

            list_clients(g.apps[i], &files);
            CHECK(files.count >= 1 && files.count <= 3);
            CHECK(files.temporary == 0);
            for (uint32_t k = 0; k < files.count; ++k) {
                static unsigned char now[65536];
                static unsigned char durable[65536];

                CHECK(files.sizes[k] <= sizeof(now));
                read_file(g.apps[i], files.names[k], now, files.sizes[k],
                          false);
                read_file(g.apps[i], files.names[k], durable, files.sizes[k],
                          true);
                CHECK(memcmp(now, durable, files.sizes[k]) == 0);
            }
        }
    }
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(g.apps[i]->captures >= 5 && g.apps[i]->drops >= 2);
    }
    iow_group_close(&g);
    iow_close();
}

static bool one_file(void *ctx)
{
    struct listing files;

    list_clients(ctx, &files);
    return files.count == 1 && files.temporary == 0;
}

/* A replicated replica checkpoints twice and then gets no further request.
 * The DROP of the first checkpoint may have to wait for the store to flush
 * the second one's PUBLISH (decisions/checkpoint-media-order), which the
 * write-behind cadence does by itself: the DROP ends and the old file goes
 * within a flush interval. Stopped right after a PUBLISH instead, with that
 * DROP still out or not, the replica gets to STOPPED in the same time. */
static void test_replicated_drop(void)
{
    const uint64_t interval = 300 * IOW_MS;
    const uint64_t slack = 20 * IOW_MS;

    for (uint32_t stopped = 0; stopped < 2; ++stopped) {
        struct iow_node *n;
        struct iow_app *app;
        struct iow_group g;

        iow_open_sim(1, seed(5 + stopped), NULL);
        iow.durability = VSR_REPLICATED;
        iow.store.flush_interval_ns = interval;
        n = iow_node_open(0);
        app = iow_attach(n, 0, iow_cluster(5), 1, 1, VSR_START_NEW);
        CHECK(iow_run_until(iow_app_normal, app, 5000 * IOW_MS));
        memset(&g, 0, sizeof(g));
        g.count = 1;
        g.apps[0] = app;
        iow_group_commit(&g, 3);
        (void)checkpoint_group(&g);
        iow_run_for(2 * interval); /* The first is on media. */
        CHECK(one_file(app) && app->drops == 0);
        iow_group_commit(&g, 3);
        (void)checkpoint_group(&g);
        if (!stopped) {
            CHECK(iow_run_until(one_file, app, interval + slack));
            CHECK(app->captures == 2 && app->drops == 1);
        }
        iow_core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
        CHECK(iow_run_until(iow_app_stopped, app, interval + slack));
        CHECK(app->drops == 1 && one_file(app));
        iow_detach(app);
        iow_close_node(n);
        iow_close();
    }
}

static bool two_files(void *ctx)
{
    struct listing files;

    list_clients(ctx, &files);
    return files.count == 2;
}

/* A cluster of one checkpoints, commits on and crashes in the next CAPTURE,
 * whose clients file the crash keeps. The log names the first checkpoint: the
 * start unlinks the other file, and a JOIN learner gets its checkpoint from
 * the one left. */
static void test_capture_crash(void)
{
    struct iow_group g;
    struct iow_app *app;
    struct iow_app *learner;
    struct iow_node *n;
    struct listing before;
    struct listing after;
    uint64_t committed;
    uint64_t op;

    iow_open_sim(2, seed(7), NULL);
    n = iow_node_open(0);
    iow_mesh(1, iow_cluster(6));
    app = iow_attach(n, 0, iow_cluster(6), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(iow_app_normal, app, 5000 * IOW_MS));
    memset(&g, 0, sizeof(g));
    g.count = 1;
    g.apps[0] = app;
    iow_group_commit(&g, 4);
    op = checkpoint_group(&g);
    iow_run_for(50 * IOW_MS);
    list_clients(app, &before);
    CHECK(before.count == 1 && app->captures == 1);
    iow_group_commit(&g, 3);
    committed = committed_of(app);
    iow_core_event(app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
    CHECK(iow_run_until(two_files, app, 5000 * IOW_MS));
    iow_crash(n);
    iow_restart(n);
    list_clients(app, &after);
    CHECK(after.count == 2);
    iow_replica_options(app, iow_cluster(6), 1, 1, VSR_START_RECOVER, 0);
    app = iow_attach_with(n, 0);
    app->fetch_by_stream = true;
    wait_caught_up(app, committed);
    CHECK(app->recovered_checkpoint_op == op);
    list_clients(app, &after);
    CHECK(after.count == 1 && after.temporary == 0);
    CHECK(strcmp(after.names[0], before.names[0]) == 0);
    /* It serves a FETCH. */
    iow_authorize(iow_cluster(6), 2, 2);
    n = iow_node_open(1);
    learner = iow_attach(n, 0, iow_cluster(6), 2, 1, VSR_START_JOIN);
    learner->fetch_by_stream = true;
    wait_caught_up(learner, committed);
    CHECK(learner->fetches_ok == 1 && learner->installs >= 1);
    list_clients(learner, &after);
    CHECK(after.count == 1 && after.temporary == 0);
    CHECK(strcmp(after.names[0], before.names[0]) == 0);
    g.apps[1] = learner;
    g.count = 2;
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * A corrupt source (decisions/snapshot-fetch)
 * ---------------------------------------------------------------------- */

static void corrupt_files(const struct iow_app *app)
{
    struct listing files;

    list_clients(app, &files);
    for (uint32_t k = 0; k < files.count; ++k) {
        char path[512];

        snprintf(path, sizeof(path), "%s/%s", app->path, files.names[k]);
        CHECK(vsr_sim_file_corrupt(iow.sim, app->node->index, path,
                                   files.sizes[k] / 2, 1) == 0);
    }
}

/* Every member's clients file is damaged on its disk: a learner's fetch
 * receives bytes that fail verification and the FETCH completes FAILED,
 * never CORRUPT (that would latch the learner's snapshot failure for the
 * source's damage): the learner is not fenced, its caller never sees the
 * FETCH, and no file stays behind. Once the members checkpoint again
 * (fresh files), the learner's next discovery fetches the new anchor. */
static void test_corrupt_source(void)
{
    struct iow_group g;
    struct iow_app *learner;
    struct iow_node *n;
    struct listing mine;
    struct vsr_status core;
    uint64_t committed;

    iow_open_sim(4, seed(3), NULL);
    g = iow_group_open(3, iow_cluster(3));
    iow_group_commit(&g, 6);
    (void)checkpoint_group(&g);
    for (uint32_t i = 0; i < 3; ++i) {
        corrupt_files(g.apps[i]);
    }
    iow_authorize(iow_cluster(3), 4, 4);
    n = iow_node_open(3);
    learner = iow_attach(n, 0, iow_cluster(3), 4, 3, VSR_START_JOIN);
    iow_run_for(2000 * IOW_MS);
    vsr_io_replica_status(learner->replica, &core, NULL);
    CHECK(core.failure.code == VSR_FAILURE_NONE);
    CHECK(learner->fetches == 0 && learner->installs == 0);
    list_clients(learner, &mine);
    CHECK(mine.count == 0);
    {
        struct vsr_io_stats stats;

        vsr_io_get_stats(n->io, &stats);
        CHECK(stats.streams <= 1);
    }
    /* A fresh anchor. */
    iow_group_commit(&g, 3);
    (void)checkpoint_group(&g);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(learner, committed);
    vsr_io_replica_status(learner->replica, &core, NULL);
    CHECK(core.failure.code == VSR_FAILURE_NONE);
    CHECK(learner->fetches_ok >= 1 && learner->installs >= 1);
    list_clients(learner, &mine);
    CHECK(mine.count >= 1 && mine.temporary == 0);
    g.apps[3] = learner;
    g.count = 4;
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * An outcome decided in the module's prepare (decisions/snapshot-fetch)
 * ---------------------------------------------------------------------- */

static bool app_failed(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->failed_ns != 0;
}

/* A path of `bytes` bytes to the directory `path` names. */
static void long_path(char *out, size_t bytes, const char *path)
{
    size_t length = strlen(path);
    size_t at = 0;

    CHECK(length < bytes);
    while (at + 2 + length <= bytes) {
        memcpy(out + at, "./", 2);
        at += 2;
    }
    memset(out + at, '/', bytes - length - at); /* At most one. */
    memcpy(out + bytes - length, path, length + 1);
}

/* A replica recovers its log under a path that leaves room for the names
 * of the log and not for the anchor's clients file. The module finds out
 * when it builds the load's OPENAT, in its prepare, after the core's poll
 * and the links' prepare ran: it arms the replica's CAPTURE deadline at the
 * engine's time (decisions/snapshot-fetch), so the loop comes straight back
 * and the core hears that its RECOVERY load FAILED within the same instant,
 * not at its next deadline, a second away here. */
static void test_prepare_wake(void)
{
    static char path[4096 - sizeof("/log.tmp") + 1];
    struct iow_node *n;
    struct iow_app *app;
    struct iow_group g;
    struct vsr_status core;
    uint64_t started;

    iow_open_sim(1, seed(4), NULL);
    n = iow_node_open(0);
    app = iow_attach(n, 0, iow_cluster(4), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(iow_app_normal, app, 5000 * IOW_MS));
    memset(&g, 0, sizeof(g));
    g.count = 1;
    g.apps[0] = app;
    iow_group_commit(&g, 3);
    (void)checkpoint_group(&g);
    iow_run_for(100 * IOW_MS);
    iow_stop(app);
    iow_detach(app);
    iow.retry_ns = 1000 * IOW_MS;
    iow.heartbeat_ns = 1000 * IOW_MS;
    iow.view_timeout_ns = 5000 * IOW_MS;
    iow_replica_options(app, iow_cluster(4), 1, 1, VSR_START_RECOVER, 0);
    long_path(path, sizeof(path) - 1, app->path);
    app->options.path = path;
    app = iow_attach_with(n, 0);
    started = iow_now();
    CHECK(iow_run_until(app_failed, app, 5000 * IOW_MS));
    CHECK(app->replica->snapshots.error == -ENAMETOOLONG);
    vsr_io_replica_status(app->replica, &core, NULL);
    CHECK(core.failure.code != VSR_FAILURE_NONE);
    CHECK(core.failure.operation_type == VSR_OP_LOAD);
    /* Well within the second: the wake, not the next core deadline. */
    CHECK(app->failed_ns - started < 100 * IOW_MS);
    iow_stop(app);
    iow_detach(app);
    iow_close_node(n);
    iow_close();
}

/* -------------------------------------------------------------------------
 * A lost or damaged image (decisions/image-installed-before-the-row)
 * ---------------------------------------------------------------------- */

static struct vsr_id anchor_of(const struct iow_app *app)
{
    return app->replica->store.anchor.id;
}

/* Member `i` crashes with the image of its checkpoint gone or damaged, the
 * others commit, and it starts again: the log is set aside and the member gets
 * the state from the group, with every digest of the history. Its application
 * sees the INSTALL that tells, and then the one of `peers`, the checkpoint the
 * others have, or of none. */
static void image_fault_restart(struct iow_group *g, uint32_t i, int32_t status,
                                struct vsr_id peers, uint32_t aside)
{
    struct iow_app *app = g->apps[i];
    struct iow_node *n = app->node;
    struct vsr_id bad = anchor_of(app);
    const bool fetches = peers.hi != 0 || peers.lo != 0;
    struct vsr_io_store_status store;
    uint64_t digest = 0;

    CHECK(bad.hi != 0 || bad.lo != 0);
    iow_crash(n);
    iow_image_fault(app, bad, status);
    CHECK(iow_run_until(iow_group_normal, g, 20000 * IOW_MS));
    iow_group_commit(g, 3);
    iow_restart(n);
    iow_replica_options(&n->apps[0], app->options.core.cluster, i + 1, g->count,
                        VSR_START_RECOVER, 0);
    g->apps[i] = app = iow_attach_with(n, 0);
    app->fetch_by_stream = true;
    CHECK(iow_run_until(iow_group_normal, g, 20000 * IOW_MS));
    wait_caught_up(app, committed_of(iow_group_primary(g)));
    iow_group_commit(g, 3);
    wait_caught_up(app, committed_of(iow_group_primary(g)));
    CHECK(app->status.failure.code == VSR_FAILURE_NONE);
    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.damaged == VSR_IO_STORE_DAMAGED_IMAGE);
    CHECK(store.aside_files == aside);
    CHECK(app->image_faults == 1 && app->installs == 2);
    CHECK(app->fetches_ok == (fetches ? 1u : 0u));
    CHECK(app->installed.hi == peers.hi && app->installed.lo == peers.lo);
    CHECK(iow_history_at(app->options.core.cluster, app->status.restart,
                         app->applied_op, &digest));
    CHECK(app->digest == digest);
}

/* In both durability modes, for an image lost and one damaged: a member
 * recovers the state with a peer's checkpoint, and when it loses the image of
 * that one too, fetches it whole under the same id. Where no peer has a
 * checkpoint, the application goes back to genesis and applies the whole
 * log. */
static void test_image_fault(void)
{
    for (uint32_t variant = 0; variant < 8; ++variant) {
        const int32_t status =
            (variant & 1) != 0 ? VSR_IO_CORRUPT : VSR_IO_NOT_FOUND;
        const bool alone = (variant & 4) != 0;
        struct iow_group g;
        struct vsr_id peers = {0, 0};
        uint32_t victim = 0;

        iow_open_sim(3, seed(7 + variant), NULL);
        iow.durability = (variant & 2) != 0 ? VSR_REPLICATED : VSR_DURABLE;
        g = iow_group_open(3, iow_cluster(6));
        fetch_by_stream(&g);
        iow_group_commit(&g, 6);
        while (g.apps[victim] == iow_group_primary(&g)) {
            victim++;
        }
        if (alone) {
            struct iow_group one = {1, {g.apps[victim]}};
            struct anchored anchor = {&one,
                                      committed_of(iow_group_primary(&g))};

            wait_caught_up(g.apps[victim], anchor.op);
            iow_core_event(g.apps[victim], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
            CHECK(iow_run_until(group_anchored, &anchor, 5000 * IOW_MS));
        } else {
            (void)checkpoint_group(&g);
        }
        iow_group_commit(&g, 2);
        iow_run_for(500 * IOW_MS); /* All of it is on media. */
        if (!alone) {
            peers = anchor_of(iow_group_primary(&g));
        }
        image_fault_restart(&g, victim, status, peers, 2);
        if (!alone) {
            iow_run_for(500 * IOW_MS);
            peers = g.apps[victim]->installed;
            CHECK(anchor_of(g.apps[victim]).hi == peers.hi &&
                  anchor_of(g.apps[victim]).lo == peers.lo);
            image_fault_restart(&g, victim, status, peers, 4);
        }
        iow_group_close(&g);
        iow_close();
    }
}

/* -------------------------------------------------------------------------
 * Failed reads and syncs (docs/design/io/snapshot.md)
 * ---------------------------------------------------------------------- */

/* Every record of these kinds (enum vsr_sim_disk_op) fails on the node with
 * -EIO from now on; 0: none does any more. */
static void disk_fails(const struct iow_node *n, uint32_t kinds)
{
    struct vsr_sim_disk_faults faults = iow.sim_options.faults.disk;

    faults.error_ppm = 1000000;
    faults.error_ops = kinds;
    vsr_sim_set_node_disk(iow.sim, n->index, kinds != 0 ? &faults : NULL);
}

static bool files_wait(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.error == 0);
    return store.waiting == EIO;
}

static bool nothing_waits(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.error == 0);
    return store.waiting == 0;
}

/* A RESTORE or a PUBLISH is held for its clients file. */
static bool file_wanted(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->replica->store.base_state != 0;
}

struct count_reached {
    const uint64_t *counter;
    uint64_t least;
};

static bool count_at_least(void *ctx)
{
    const struct count_reached *want = ctx;

    return *want->counter >= want->least;
}

static void wait_count(const uint64_t *counter, uint64_t least)
{
    struct count_reached want = {counter, least};

    CHECK(iow_run_until(count_at_least, &want, 20000 * IOW_MS));
}

static uint64_t checkpoint_op(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    CHECK(core.state == VSR_STATE_NORMAL);
    return core.checkpoint_op;
}

/* A member takes a checkpoint while every FSYNC of its node fails, or while
 * its application answers RETRY for its half of the SNAPSHOT_SYNC: the image is
 * dropped, with its clients file, and another is captured, over and over, with
 * the member NORMAL and the group committing. Once the disk or the application
 * works the next image is published. The store's own writes are O_DSYNC ones,
 * so only a snapshot's sync runs an FSYNC. */
static void test_capture_sync_errors(void)
{
    for (uint32_t own = 0; own < 2; ++own) {
        struct iow_group g;
        struct iow_app *app;
        struct anchored anchor;
        struct listing files;
        uint64_t before;
        uint64_t captures;

        iow_open_sim(3, seed(8 + own), NULL);
        g = iow_group_open(3, iow_cluster(8 + own));
        iow_group_commit(&g, 4);
        before = checkpoint_group(&g);
        iow_group_commit(&g, 4);
        app = g.apps[1];
        wait_caught_up(app, committed_of(iow_group_primary(&g)));
        captures = app->captures;
        if (own == 0) {
            disk_fails(app->node, VSR_SIM_DISK_FSYNC);
        } else {
            app->sync_status = VSR_IO_RETRY;
        }
        iow_core_event(app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        wait_count(&app->captures, captures + 3);
        CHECK(own == 1 || files_wait(app));
        iow_group_commit(&g, 2);
        CHECK(checkpoint_op(app) == before);
        /* The images that were lost leave no file: there are the published one,
         * the one in hand and at most the one whose DROP runs. */
        list_clients(app, &files);
        CHECK(files.count <= 3 && files.temporary <= 1);
        disk_fails(app->node, 0);
        app->sync_status = VSR_IO_OK;
        anchor.g = &(struct iow_group){.count = 1, .apps = {app}};
        anchor.op = before + 1;
        CHECK(iow_run_until(group_anchored, &anchor, 5000 * IOW_MS));
        CHECK(iow_run_until(nothing_waits, app, 5000 * IOW_MS));
        CHECK(checkpoint_op(app) > before);
        CHECK(iow_run_until(one_file, app, 5000 * IOW_MS));
        iow_group_commit(&g, 2);
        iow_group_close(&g);
        iow_close();
    }
}

/* A learner that gets its state from the group while its disk fails. First
 * every FSYNC fails, so the snapshot it fetched is dropped and fetched again
 * until the disk works. Then, with the snapshot published, every read and every
 * open fails, so the RESTORE, held for the clients file, waits. The learner
 * stays up all along and ends with the group's state. `stopped`: its disk
 * doesn't work again, and the learner is stopped and detached. */
static void fetch_errors(bool stopped)
{
    struct iow_group g;
    struct iow_app *learner;
    struct iow_node *n;

    iow_open_sim(4, seed(stopped ? 11 : 10), NULL);
    g = iow_group_open(3, iow_cluster(stopped ? 11 : 10));
    fetch_by_stream(&g);
    iow_group_commit(&g, 8);
    (void)checkpoint_group(&g);
    iow_group_commit(&g, 2);
    iow_authorize(iow_cluster(stopped ? 11 : 10), 4, 4);
    n = iow_node_open(3);
    learner =
        iow_attach(n, 0, iow_cluster(stopped ? 11 : 10), 4, 3, VSR_START_JOIN);
    learner->fetch_by_stream = true;
    wait_count(&learner->fetches, 1);
    disk_fails(n, VSR_SIM_DISK_FSYNC);
    wait_count(&learner->fetches_ok, 3);
    CHECK(learner->drops >= 1 && learner->installs == 0);
    CHECK(files_wait(learner));
    disk_fails(n, 0);
    CHECK(iow_run_until(file_wanted, learner, 10000 * IOW_MS));
    CHECK(learner->installs == 0);
    disk_fails(n, VSR_SIM_DISK_READ | VSR_SIM_DISK_PATH);
    CHECK(iow_run_until(files_wait, learner, 10000 * IOW_MS));
    iow_group_commit(&g, 4);
    iow_run_for(3000 * IOW_MS);
    CHECK(files_wait(learner));
    CHECK(learner->applied_op < committed_of(iow_group_primary(&g)));
    if (stopped) {
        iow_stop(learner);
        iow_detach(learner);
        iow_group_close(&g);
        iow_close();
        return;
    }
    disk_fails(n, 0);
    wait_caught_up(learner, committed_of(iow_group_primary(&g)));
    CHECK(iow_run_until(nothing_waits, learner, 5000 * IOW_MS));
    CHECK(learner->installs >= 1 && clients_of(learner) == 4);
    g.apps[3] = learner;
    g.count = 4;
    iow_group_close(&g);
    iow_close();
}

static void test_fetch_errors(void)
{
    fetch_errors(false);
    fetch_errors(true);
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
    RUN(test_fetch_restore);
    RUN(test_sync_drop);
    RUN(test_replicated_drop);
    RUN(test_capture_crash);
    RUN(test_corrupt_source);
    RUN(test_prepare_wake);
    RUN(test_image_fault);
    RUN(test_capture_sync_errors);
    RUN(test_fetch_errors);
#undef RUN
    return 0;
}
