#include "config.h"

#include "io/engine.h"
#include "lib/check.h"
#include "lib/io_world.h"
#include "sim/sim.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Full and failing disks and full logs, over the simulation with real engines,
 * cores and stores: replicas wait them out (decisions/store-waits-for-disk,
 * decisions/full-log-takes-a-checkpoint). Every case runs in both durability
 * modes and both sync modes, with clients that go on asking before, during and
 * after the fault, on disks that lose whatever a crash finds unsynced.
 *
 * What each case checks, besides its own:
 * - at every round of the loop, no replica is FAILED and no store has an
 *   error, and a store whose disk works waits for nothing;
 * - while a disk fails, the status of its store names the errno, and 0 after;
 * - once the fault is over every client is answered again, and no replica was
 *   restarted for it;
 * - once the group is even again, no core waits for anything;
 * - every request answered as executed is applied on every member, once and in
 *   the order of its client, and still is after each member crashed and
 *   started again (iow_check_answers).
 *
 * A member whose disk is stuck stands aside (decisions/stuck-disk-stands-aside):
 * where a case says so, stuck_check holds it to what the group does meanwhile,
 * on a backup, on the primary and on all.
 *
 * The cases: growth (no room for another segment), errors (each kind of record
 * fails with EIO, or reads hang), flaky (one in five fails), hang (every record
 * hangs), full (no free byte), checkpoint (the faults begin under a capture or
 * the sync of its image), entries (the index of the log is full), crash (a
 * member whose disk refuses everything), restarts (with a log close to full),
 * behind (a member that can't capture restarts), donor (no snapshot can be
 * fetched for long), clients (more than the table takes), reads (those of the
 * primary fail or hang while a backup lags), smallest (the smallest log with a
 * member away), cut (a member cut off with entries nobody commits), and hot
 * (the primary's reads hang while what it loads is in its tail ring).
 *
 * IOW_TEST=name runs one case; IOW_SEED=n shifts every seed; IOW_TRACE=1
 * prints the simulation's trace. IOW_VIEWS=n sets for how many view timeouts
 * `reads` with requests keeps its views still, by default as many as without,
 * and at least 50.
 * A failure names the case and its seed.
 */

#define MEMBERS 3u
#define KNOWN 6u    /* Clients that ask all the time. */
#define CLIENTS 12u /* With those that a case adds. */
#define WAIT_NS (30000 * IOW_MS)
#define FLUSH_NS (20 * IOW_MS)
#define SETTLE_NS (5 * FLUSH_NS) /* All is on media, the durable floor too. */
#define WRITE_BEHIND_BYTES 4096u /* Of 512-byte blocks. */

struct mode {
    uint32_t durability;
    uint32_t sync;
};

static const struct mode modes[4] = {
    {VSR_DURABLE, VSR_IO_SYNC_FDATASYNC},
    {VSR_DURABLE, VSR_IO_SYNC_DSYNC},
    {VSR_REPLICATED, VSR_IO_SYNC_FDATASYNC},
    {VSR_REPLICATED, VSR_IO_SYNC_DSYNC},
};

/* The disk refuses all it is asked, names included. */
static const uint32_t every_op = VSR_SIM_DISK_READ | VSR_SIM_DISK_WRITE |
                                 VSR_SIM_DISK_FALLOCATE | VSR_SIM_DISK_FSYNC |
                                 VSR_SIM_DISK_PATH;

static uint64_t seed_base;
static uint64_t asked_views; /* IOW_VIEWS: of reads with requests, or 0. */
static char running[160];    /* The case under way. */

/* A client asks one request at a time, and the same one again until it is
 * answered as executed. */
struct client {
    uint64_t number; /* The last one it asked. */
    bool active;
    bool open;  /* `number` isn't answered. */
    bool asked; /* Its request is at `app`, on `route`. */
    struct iow_app *app;
    uint32_t incarnation; /* Of the app's node, when it asked. */
    uint64_t view;        /* Of the app, then. */
    uint64_t route;
    uint64_t next_ns; /* It asks no sooner. */
    uint64_t answers;
    uint64_t limits; /* LIMIT replies. */
    uint64_t busy;   /* BUSY replies. */
};

/* Of the world that is open. */
static struct iow_group group;
static struct client clients[CLIENTS + 1];
static uint64_t think_ns;         /* Between an answer and the next request. */
static uint64_t served;           /* Answers to all clients. */
static int32_t expected[MEMBERS]; /* The errno a store may wait for; 0: none. */
static uint64_t dry[MEMBERS];     /* Rounds that found a log without room. */
static uint32_t segments[MEMBERS]; /* Of each log, iow.segments. */

static void aborted(int signal_number)
{
    (void)signal_number;
    fprintf(stderr, "full_disk: failed in: %s, at %" PRIu64 " ms\n", running,
            iow.sim != NULL ? iow_now() / IOW_MS : 0);
    for (uint32_t i = 0; iow.sim != NULL && i < iow.nodes; ++i) {
        if (iow.node[i].open) {
            iow_dump_node(&iow.node[i]);
        }
    }
}

static const char *mode_name(const struct mode *m)
{
    static char name[32];

    (void)snprintf(name, sizeof(name), "%s, %s",
                   m->durability == VSR_DURABLE ? "durable" : "replicated",
                   m->sync == VSR_IO_SYNC_DSYNC ? "dsync" : "fdatasync");
    return name;
}

static struct vsr_io_store_status store_status(const struct iow_app *app)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store;
}

static struct vsr_status core_status(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core;
}

static uint64_t disk_bytes(const struct iow_app *app)
{
    return iow.sim->nodes[app->node->index].disk.used_bytes;
}

/* -------------------------------------------------------------------------
 * The clients
 * ---------------------------------------------------------------------- */

/* The causal read under way, and whether a reply turned it away. */
static struct {
    struct iow_app *app;
    uint64_t cookie;
    bool replied;
} reading;

static void replied(struct iow_app *app, uint64_t route,
                    const struct vsr_reply *reply)
{
    if (app == reading.app && route == reading.cookie) {
        reading.replied = true;
        return;
    }
    for (uint64_t i = 1; i <= CLIENTS; ++i) {
        struct client *c = &clients[i];

        if (!c->asked || c->app != app || c->route != route) {
            continue;
        }
        c->asked = false;
        c->next_ns = iow_now() + 5 * IOW_MS;
        switch (reply->status) {
        case VSR_REPLY_OK:
            CHECK((reply->flags & VSR_REPLY_EXECUTED) != 0);
            c->open = false;
            c->next_ns = iow_now() + think_ns;
            c->answers++;
            served++;
            return;
        case VSR_REPLY_LIMIT:
            c->limits++;
            return;
        case VSR_REPLY_BUSY:
            c->busy++;
            return;
        case VSR_REPLY_NOT_PRIMARY:
            return;
        default:
            fprintf(stderr, "client %" PRIu64 ": reply status %u\n", i,
                    reply->status);
            CHECK(false);
        }
    }
}

/* The NORMAL primary of the latest view. */
static struct iow_app *primary_of(void)
{
    struct iow_app *found = NULL;

    for (uint32_t i = 0; i < group.count; ++i) {
        struct iow_app *app = group.apps[i];

        if (app->attached && iow_app_normal(app) &&
            app->status.primary == app->options.core.replica &&
            (found == NULL || app->status.view > found->status.view)) {
            found = app;
        }
    }
    return found;
}

static void clients_poll(void)
{
    struct iow_app *primary = primary_of();

    for (uint64_t i = 1; i <= CLIENTS; ++i) {
        struct client *c = &clients[i];

        /* A crash, or a primary of a later view, ends the wait. */
        if (c->asked &&
            (!c->app->attached || c->app->node->incarnation != c->incarnation ||
             (primary != NULL && primary != c->app &&
              primary->status.view > c->view))) {
            c->asked = false;
        }
        if (c->asked || (!c->active && !c->open) || primary == NULL ||
            iow_now() < c->next_ns) {
            continue;
        }
        if (!c->open) {
            c->open = true;
            c->number++;
        }
        c->asked = true;
        c->app = primary;
        c->incarnation = primary->node->incarnation;
        c->view = primary->status.view;
        c->route = iow_request(primary, i, c->number);
    }
}

static void clients_active(uint64_t first, uint64_t last, bool active)
{
    for (uint64_t i = first; i <= last; ++i) {
        clients[i].active = active;
    }
}

static uint64_t busy_replies(void)
{
    uint64_t busy = 0;

    for (uint64_t i = 1; i <= CLIENTS; ++i) {
        busy += clients[i].busy;
    }
    return busy;
}

/* -------------------------------------------------------------------------
 * What the cores do while disks are stuck (stuck-disk.md 5)
 * ---------------------------------------------------------------------- */

/* A member that reports either can't store. */
#define STUCK (VSR_WAITING_STORE | VSR_WAITING_ROOM)
/* Fewer than a quorum can store once this many can't: count - q + 1. */
#define SHORT ((MEMBERS - 1u) / 2u + 1u)

/* What the rounds saw from stuck_begin on. */
static struct {
    bool on;
    uint32_t victims;
    uint32_t flag;          /* Of enum vsr_waiting, that the victims show. */
    uint64_t view[MEMBERS]; /* At the start. */
    uint64_t high[MEMBERS]; /* The highest since. */
    uint64_t moved_ns;      /* When a view first changed; 0: none did. */
    uint32_t flagged;       /* The victims seen with `flag`. */
    bool onset;             /* Every victim was. */
    uint64_t onset_served;  /* `served` then. */
    uint32_t leaders;       /* The members seen as NORMAL primary. */
    /* From the first round at which SHORT members couldn't store. */
    bool few;
    uint64_t from[MEMBERS]; /* Their views then. */
    uint64_t top[MEMBERS];  /* The highest since. */
    uint64_t busy;          /* BUSY replies then. */
    bool read;              /* A causal read got READ_READY meanwhile. */
    bool still;             /* finish checks that no view changed. */
} stuck;

static void stuck_watch(void)
{
    uint32_t stores = 0;

    if (!stuck.on) {
        return;
    }
    for (uint32_t i = 0; i < group.count; ++i) {
        const struct iow_app *app = group.apps[i];
        struct vsr_status core;

        if (!app->attached) {
            continue;
        }
        core = core_status(app);
        stuck.high[i] = core.view > stuck.high[i] ? core.view : stuck.high[i];
        if (core.view != stuck.view[i] && stuck.moved_ns == 0) {
            stuck.moved_ns = iow_now();
        }
        if ((core.waiting & stuck.flag) != 0) {
            stuck.flagged |= 1u << i;
        }
        if (core.state == VSR_STATE_NORMAL &&
            core.primary == app->options.core.replica) {
            stuck.leaders |= 1u << i;
        }
        stores += (core.waiting & STUCK) != 0 ? 1u : 0u;
        stuck.top[i] = core.view > stuck.top[i] ? core.view : stuck.top[i];
    }
    if (!stuck.onset && (stuck.victims & ~stuck.flagged) == 0) {
        stuck.onset = true;
        stuck.onset_served = served;
    }
    if (!stuck.few && stores >= SHORT) {
        stuck.few = true;
        stuck.busy = busy_replies();
        for (uint32_t i = 0; i < group.count; ++i) {
            stuck.from[i] = stuck.top[i] = core_status(group.apps[i]).view;
        }
    }
}

/* Before the fault: the victims will show `flag` (0: no flag is looked
 * for). */
static void stuck_begin(uint32_t victims, uint32_t flag)
{
    memset(&stuck, 0, sizeof(stuck));
    stuck.victims = victims;
    stuck.flag = flag;
    for (uint32_t i = 0; i < group.count; ++i) {
        stuck.view[i] = stuck.high[i] = core_status(group.apps[i]).view;
    }
    stuck.on = true;
}

/* -------------------------------------------------------------------------
 * The loop
 * ---------------------------------------------------------------------- */

/* Before and after every round. */
static void watch_group(void)
{
    stuck_watch();
    for (uint32_t i = 0; i < group.count; ++i) {
        const struct iow_app *app = group.apps[i];
        struct vsr_io_store_status store;
        struct vsr_status core;

        if (!app->attached) {
            continue;
        }
        vsr_io_replica_status(app->replica, &core, &store);
        CHECK(core.state != VSR_STATE_FAILED);
        CHECK(core.failure.code == VSR_FAILURE_NONE && app->failed_ns == 0);
        CHECK(store.error == 0);
        dry[i] += store.room == 0 ? 1 : 0;
        if (store.waiting != 0 && store.waiting != expected[i]) {
            fprintf(stderr, "member %u waits for %d, not %d\n", i + 1,
                    store.waiting, expected[i]);
            CHECK(false);
        }
    }
    clients_poll();
}

struct goal {
    iow_predicate reached;
    void *ctx;
};

static bool goal_reached(void *ctx)
{
    const struct goal *goal = ctx;

    watch_group();
    return goal->reached != NULL && goal->reached(goal->ctx);
}

static bool run_until(iow_predicate reached, void *ctx, uint64_t ns)
{
    struct goal goal = {reached, ctx};

    return iow_run_until(goal_reached, &goal, ns);
}

static void run_for(uint64_t ns)
{
    CHECK(!run_until(NULL, NULL, ns));
}

static void wait_for(iow_predicate reached, void *ctx)
{
    CHECK(run_until(reached, ctx, WAIT_NS));
}

static bool served_enough(void *ctx)
{
    return served >= *(uint64_t *)ctx;
}

/* That many more answers, whoever gets them. */
static void serve(uint64_t count)
{
    uint64_t want = served + count;

    wait_for(served_enough, &want);
}

static bool each_answered(void *ctx)
{
    const uint64_t *want = ctx;

    for (uint64_t i = 1; i <= CLIENTS; ++i) {
        if (clients[i].active && clients[i].answers < want[i]) {
            return false;
        }
    }
    return true;
}

/* That many more answers for every client that asks. */
static void serve_each(uint64_t count)
{
    uint64_t want[CLIENTS + 1];

    for (uint64_t i = 0; i <= CLIENTS; ++i) {
        want[i] = clients[i].answers + count;
    }
    wait_for(each_answered, want);
}

static bool none_asks(void *ctx)
{
    (void)ctx;
    for (uint64_t i = 1; i <= CLIENTS; ++i) {
        if (clients[i].open) {
            return false;
        }
    }
    return true;
}

/* The clients stop, each once its last request is answered. */
static void quiet(void)
{
    clients_active(1, CLIENTS, false);
    wait_for(none_asks, NULL);
}

/* Every member is NORMAL in one view and has applied all that is committed. */
static bool group_even(void *ctx)
{
    const struct iow_app *primary = iow_group_primary(&group);

    (void)ctx;
    return iow_group_normal(&group) && primary != NULL &&
           iow_group_applied(&group, core_status(primary).committed);
}

/* So many requests of the known clients, one after the other. */
static void serve_one_by_one(uint32_t count)
{
    static uint64_t turn;

    for (uint32_t i = 0; i < count; ++i) {
        struct client *c = &clients[1 + turn++ % KNOWN];

        c->next_ns = 0;
        c->active = true;
        while (!c->open) {
            run_for(1000);
        }
        c->active = false;
        wait_for(none_asks, NULL);
    }
}

/* The clients stop, and the group gets even. A member without room, and with
 * nothing to capture, is back only once the group goes on
 * (decisions/full-log-takes-a-checkpoint): where one waits for that, a few more
 * requests come. */
static void settle(void)
{
    quiet();
    for (uint32_t i = 0; !run_until(group_even, NULL, 1000 * IOW_MS); ++i) {
        CHECK(i < 20);
        serve_one_by_one(1);
    }
}

/* -------------------------------------------------------------------------
 * The world
 * ---------------------------------------------------------------------- */

static void open_world(uint32_t members, const struct mode *m,
                       const char *format, ...)
    __attribute__((format(printf, 3, 4)));

/* A crash loses every write and name that no fsync covered. The test sets the
 * rest of iow before it opens the group. */
static void open_world(uint32_t members, const struct mode *m,
                       const char *format, ...)
{
    struct vsr_sim_faults faults;
    uint64_t seed = seed_base * 1000u + (uint64_t)(m - modes);
    size_t used;
    va_list args;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = 1000;
    faults.disk.latency_max_ns = 20000;
    faults.disk.fsync_min_ns = 1000;
    faults.disk.fsync_max_ns = 50000;
    faults.network.delay_min_ns = 1000;
    faults.network.delay_max_ns = 50000;
    faults.network.stall_reset_ns = 100 * IOW_MS;
    faults.network.connect_timeout_ns = 100 * IOW_MS;
    iow_open_sim(members, seed, &faults);
    iow.durability = m->durability;
    iow.store.sync_mode = (uint8_t)m->sync;
    iow.store.flush_interval_ns = FLUSH_NS;
    iow.request_bytes = (uint32_t)iow.limits.command_bytes;
    iow.io_limits.links = 16;
    va_start(args, format);
    (void)vsnprintf(running, sizeof(running), format, args);
    va_end(args);
    used = strlen(running);
    (void)snprintf(running + used, sizeof(running) - used,
                   ", %s (seed %" PRIu64 ")", mode_name(m), seed);
    /* Small, so that a member whose disk is stuck holds its STOREs soon under
     * VSR_REPLICATED too: eight blocks, about a dozen entries (stuck-disk.md 5,
     * decisions/store-waits-for-disk). */
    iow.store.write_behind_bytes = WRITE_BEHIND_BYTES;
    memset(clients, 0, sizeof(clients));
    memset(&reading, 0, sizeof(reading));
    memset(&stuck, 0, sizeof(stuck));
    memset(expected, 0, sizeof(expected));
    memset(dry, 0, sizeof(dry));
    memset(segments, 0, sizeof(segments));
    think_ns = 25 * IOW_MS;
    served = 0;
}

/* A new group is NORMAL and serves its clients. Each log has iow.segments slots
 * but for those that `segments` says. */
static void open_group(uint32_t members)
{
    const uint32_t common = iow.segments;

    memset(&group, 0, sizeof(group));
    for (uint32_t i = 0; i < members; ++i) {
        iow_node_open(i);
    }
    iow_mesh(members, iow_cluster(1));
    group.count = members;
    for (uint32_t i = 0; i < members; ++i) {
        segments[i] = segments[i] != 0 ? segments[i] : common;
        iow.segments = segments[i];
        group.apps[i] = iow_attach(&iow.node[i], 0, iow_cluster(1), i + 1,
                                   members, VSR_START_NEW);
    }
    wait_for(iow_group_normal, &group);
    for (uint32_t i = 0; i < members; ++i) {
        iow_sync_root(group.apps[i]->node);
        group.apps[i]->fetch_by_stream = true;
    }
    iow.reply = replied;
    clients_active(1, KNOWN, true);
    serve_each(2);
}

static void recover(struct iow_app *app)
{
    iow_restart(app->node);
    iow.segments = segments[app->node->index];
    iow_replica_options(app, app->options.core.cluster,
                        app->options.core.replica, app->seed.count,
                        VSR_START_RECOVER, 0);
    CHECK(iow_attach_with(app->node, 0) == app);
}

/* All members crash and start again: at once when their disks hold what was
 * answered, else one after the other, each recovering from the rest. */
static void restart_all(void)
{
    if (iow.durability == VSR_DURABLE) {
        for (uint32_t i = 0; i < group.count; ++i) {
            iow_crash(group.apps[i]->node);
        }
        for (uint32_t i = 0; i < group.count; ++i) {
            recover(group.apps[i]);
        }
        settle();
        return;
    }
    for (uint32_t i = 0; i < group.count; ++i) {
        iow_crash(group.apps[i]->node);
        recover(group.apps[i]);
        settle();
    }
}

/* What every case ends with, its faults being over: see the top. */
static void finish(void)
{
    uint32_t incarnations[MEMBERS];

    for (uint32_t i = 0; i < group.count; ++i) {
        incarnations[i] = group.apps[i]->node->incarnation;
    }
    clients_active(1, KNOWN, true);
    serve_each(3);
    settle();
    for (uint32_t i = 0; i < group.count; ++i) {
        const struct vsr_status core = core_status(group.apps[i]);

        CHECK(group.apps[i]->node->incarnation == incarnations[i]);
        CHECK(store_status(group.apps[i]).waiting == 0);
        CHECK(core.waiting == 0);
        CHECK(!stuck.still ||
              (core.view == stuck.view[i] && stuck.high[i] == stuck.view[i]));
    }
    stuck.on = false;
    iow_check_answers(&group);
    restart_all();
    iow_check_answers(&group);
    clients_active(1, KNOWN, true);
    serve_each(2);
    settle();
    iow_check_answers(&group);
    iow.reply = NULL;
    iow_group_close(&group);
    iow_close();
}

/* -------------------------------------------------------------------------
 * The faults
 * ---------------------------------------------------------------------- */

struct fault {
    const char *name;
    int32_t error;    /* What the status names. */
    uint32_t ops;     /* Set of enum vsr_sim_disk_op that fail with EIO. */
    uint32_t ppm;     /* How often. */
    uint32_t percent; /* ENOSPC: free, of a segment. */
    uint32_t hung;    /* Set of enum vsr_sim_disk_op that hang instead. */
};

/* No free byte: the log can't grow and no clients file can be written. */
static const struct fault full = {"full", ENOSPC, 0, 0, 0, 0};
static const struct fault no_segment = {
    "no room for a segment", ENOSPC, 0, 0, 50, 0};
static const struct fault reads_fail = {"reads", EIO, VSR_SIM_DISK_READ,
                                        1000000, 0,   0};
static const struct fault reads_hang = {"hung reads",     0, 0, 0, 0,
                                        VSR_SIM_DISK_READ};
static const struct fault hang = {"hang", 0, 0, 0, 0, every_op};
static const struct fault all_fail = {"all", EIO, 0, 1000000, 0, 0};
static const struct fault refuses = {"everything", EIO, every_op,
                                     1000000,      0,   0};
static const struct fault all_flaky = {
    "all, one in five", EIO, 0, 200000, 0, 0};
static const struct fault kinds[] = {
    {"writes", EIO, VSR_SIM_DISK_WRITE, 1000000, 0, 0},
    {"fsyncs", EIO, VSR_SIM_DISK_FSYNC, 1000000, 0, 0},
    {"growths", EIO, VSR_SIM_DISK_FALLOCATE, 1000000, 0, 0},
    {"reads", EIO, VSR_SIM_DISK_READ, 1000000, 0, 0},
    {"all", EIO, 0, 1000000, 0, 0},
    {"hung reads", 0, 0, 0, 0, VSR_SIM_DISK_READ},
};

/* Members as a set: bit i is group.apps[i]. */
#define ALL ((1u << MEMBERS) - 1u)

static uint32_t member_of(const struct iow_app *app)
{
    return 1u << app->node->index;
}

/* Which members a fault hits. */
enum victims { BACKUP, PRIMARY, EVERY, VICTIMS };

static const char *const victim_names[VICTIMS] = {"a backup", "the primary",
                                                  "all"};

static uint32_t victims_of(uint32_t who)
{
    const struct iow_app *primary = iow_group_primary(&group);

    CHECK(primary != NULL);
    return who == EVERY     ? ALL
           : who == PRIMARY ? member_of(primary)
                            : 1u << (primary->node->index + 1) % MEMBERS;
}

static void fault_begin(uint32_t members, const struct fault *fault)
{
    for (uint32_t i = 0; i < group.count; ++i) {
        struct vsr_sim_disk_faults disk = iow.sim_options.faults.disk;

        if ((members & 1u << i) == 0) {
            continue;
        }
        if (fault->hung != 0) {
            vsr_sim_disk_hang_ops(iow.sim, i, fault->hung);
        } else if (fault->error == ENOSPC) {
            disk.capacity_bytes =
                disk_bytes(group.apps[i]) +
                iow.store.segment_bytes * fault->percent / 100;
        } else {
            disk.error_ppm = fault->ppm;
            disk.error_ops = fault->ops;
        }
        vsr_sim_set_node_disk(iow.sim, i, &disk);
        expected[i] = fault->error;
    }
}

static bool none_waits(void *ctx)
{
    (void)ctx;
    for (uint32_t i = 0; i < group.count; ++i) {
        if (group.apps[i]->attached &&
            store_status(group.apps[i]).waiting != 0) {
            return false;
        }
    }
    return true;
}

/* The disks work, and the stores say so. */
static void fault_end(void)
{
    for (uint32_t i = 0; i < group.count; ++i) {
        vsr_sim_set_node_disk(iow.sim, i, NULL);
        vsr_sim_disk_hang_ops(iow.sim, i, 0);
    }
    wait_for(none_waits, NULL);
    memset(expected, 0, sizeof(expected));
}

/* While the fault lasts, after stuck_begin (stuck-disk.md 5):
 * - on a backup, the group answers more than 100 requests once the backup
 *   shows its flag, and finish finds every view where it was at the start;
 * - on the primary, it shows its flag, another member becomes primary, and
 *   the group answers more than 100 requests from then;
 * - on all, from the first round at which fewer than a quorum could store
 *   every view rose by at most one, requests were answered BUSY, and a causal
 *   read was answered (causal_read). */
static void stuck_check(uint32_t who)
{
    CHECK(stuck.on && stuck.onset);
    if (who == BACKUP || who == PRIMARY) {
        CHECK(served > stuck.onset_served + 100);
    }
    if (who == BACKUP) {
        stuck.still = true;
    }
    if (who == PRIMARY) {
        CHECK((stuck.leaders & ~stuck.victims) != 0);
    }
    if (who == EVERY) {
        CHECK(stuck.few && stuck.read);
        CHECK(busy_replies() > stuck.busy);
        for (uint32_t i = 0; i < group.count; ++i) {
            CHECK(stuck.top[i] <= stuck.from[i] + 1);
        }
    }
}

static bool few_can_store(void *ctx)
{
    (void)ctx;
    return stuck.few;
}

static bool flags_shown(void *ctx)
{
    (void)ctx;
    return stuck.onset;
}

static bool read_answered(void *ctx)
{
    return reading.replied || reading.app->read_ready > *(uint64_t *)ctx;
}

/* Once fewer than a quorum can store: a NORMAL member answers a causal read
 * of what it has applied, with READ_READY. */
static void causal_read(void)
{
    uint64_t before;

    wait_for(few_can_store, NULL);
    reading.app = NULL;
    for (uint32_t i = 0; i < group.count && reading.app == NULL; ++i) {
        if (core_status(group.apps[i]).state == VSR_STATE_NORMAL) {
            reading.app = group.apps[i];
        }
    }
    CHECK(reading.app != NULL);
    before = reading.app->read_ready;
    reading.replied = false;
    reading.cookie = iow_read(reading.app, core_status(reading.app).applied,
                              VSR_READ_CAUSAL);
    wait_for(read_answered, &before);
    CHECK(!reading.replied && reading.app->read_ready == before + 1);
    stuck.read = true;
}

/* Each of `members` has been seen to wait since `seen` was empty. */
struct waits {
    uint32_t members;
    uint32_t seen;
};

static bool all_waited(void *ctx)
{
    struct waits *w = ctx;

    for (uint32_t i = 0; i < group.count; ++i) {
        if (expected[i] != 0 && group.apps[i]->attached &&
            store_status(group.apps[i]).waiting == expected[i]) {
            w->seen |= 1u << i;
        }
    }
    return (w->members & ~w->seen) == 0;
}

static void wait_waiting(uint32_t members)
{
    struct waits w = {members, 0};

    wait_for(all_waited, &w);
}

static void check_waiting(uint32_t members)
{
    for (uint32_t i = 0; i < group.count; ++i) {
        CHECK((members & 1u << i) == 0 ||
              store_status(group.apps[i]).waiting == expected[i]);
    }
}

/* -------------------------------------------------------------------------
 * 1: no room for another segment
 * ---------------------------------------------------------------------- */

static uint64_t slots_of(const struct iow_app *app)
{
    return app->replica->store.slots;
}

static bool logs_grown(void *ctx)
{
    const uint64_t *slots = ctx;

    for (uint32_t i = 0; i < group.count; ++i) {
        if (slots_of(group.apps[i]) <= slots[i]) {
            return false;
        }
    }
    return true;
}

static void growth_case(const struct mode *m, uint32_t who)
{
    uint64_t slots[MEMBERS];
    uint32_t victims;

    open_world(MEMBERS, m, "growth: %s", victim_names[who]);
    open_group(MEMBERS);
    victims = victims_of(who);
    think_ns = 5 * IOW_MS;
    fault_begin(victims, &no_segment);
    wait_waiting(victims);
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        slots[i] = slots_of(group.apps[i]);
        CHECK(slots[i] < iow.store.max_segments);
    }
    serve(400);
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        if ((victims & 1u << i) != 0) {
            CHECK(slots_of(group.apps[i]) == slots[i]);
            CHECK(group.apps[i]->captures > 0);
        }
    }
    /* Only the victims' logs must grow: the others may have grown ahead of
     * their open ops' bound before the fault, as far as they need
     * (decisions/uncommitted-tail-moves). */
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        if ((victims & 1u << i) == 0) {
            slots[i] = 0;
        }
    }
    fault_end();
    wait_for(logs_grown, slots);
    finish();
}

static void test_growth(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        for (uint32_t who = 0; who < VICTIMS; ++who) {
            growth_case(&modes[m], who);
        }
    }
}

/* -------------------------------------------------------------------------
 * 2: a kind of record fails
 * ---------------------------------------------------------------------- */

/* The victims are behind with what they apply, and the records of all clients
 * but one are out of memory: both need cold reads. */
static void cool(uint32_t victims)
{
    const struct iow_app *primary = iow_group_primary(&group);

    quiet();
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        group.apps[i]->hold_apply =
            (victims & 1u << i) != 0 && group.apps[i] != primary;
    }
    clients[1].active = true;
    think_ns = 0;
    serve(60);
}

static void thaw(void)
{
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        struct iow_app *app = group.apps[i];

        if (app->hold_apply) {
            CHECK(app->held_apply != 0);
            app->hold_apply = false;
            iow_complete_held_apply(app);
        }
    }
    clients_active(1, KNOWN, true);
}

static void checkpoint(uint32_t members)
{
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        if ((members & 1u << i) != 0) {
            iow_core_event(group.apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        }
    }
}

/* Failed writes make the victims wait for their STOREs, and reads that fail or
 * hang for their LOADs. Each is checked as stuck_check says, reads on a backup
 * only: those of the primary are the case `reads`. */
static void errors_case(const struct mode *m, const struct fault *fault,
                        uint32_t who)
{
    const bool reads = ((fault->ops | fault->hung) & VSR_SIM_DISK_READ) != 0;
    const bool growths = (fault->ops & VSR_SIM_DISK_FALLOCATE) != 0;
    const bool writes = fault->error == EIO &&
                        (fault->ops == 0 || fault->ops == VSR_SIM_DISK_WRITE);
    const uint32_t flag = writes  ? VSR_WAITING_STORE
                          : reads ? VSR_WAITING_LOAD
                                  : 0;
    uint32_t victims;
    uint64_t before;

    open_world(MEMBERS, m, "errors: %s of %s", fault->name, victim_names[who]);
    iow.limits.client_cache_entries = 1;
    if (reads) {
        /* Members that can't read take entries they can't apply: open ops,
         * which the slots bound (decisions/uncommitted-tail-moves). */
        iow.segments = 16;
    }
    iow.retry_ns = 25 * IOW_MS; /* Fewer timers to run through. */
    open_group(MEMBERS);
    victims = victims_of(who);
    if (reads) {
        cool(victims);
    }
    think_ns = 5 * IOW_MS;
    before = served;
    stuck_begin(victims, flag);
    fault_begin(victims, fault);
    if (reads) {
        thaw();
    }
    if (fault->ops == VSR_SIM_DISK_FSYNC) {
        checkpoint(ALL); /* The flushes there are with O_DSYNC writes. */
    }
    if (fault->hung != 0) {
        wait_for(flags_shown, NULL); /* A hang has no errno. */
    } else {
        wait_waiting(victims);
    }
    if (writes && who == EVERY) {
        causal_read();
    }
    think_ns = 100 * IOW_MS;
    run_for(3000 * IOW_MS);
    if (!growths) {
        check_waiting(victims);
    }
    if (who == BACKUP || growths) {
        CHECK(served > before + 100);
    }
    if (writes || (reads && who == BACKUP)) {
        stuck_check(who);
    }
    fault_end();
    finish();
}

static void test_errors(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        for (uint32_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
            for (uint32_t who = 0; who < VICTIMS; ++who) {
                errors_case(&modes[m], &kinds[k], who);
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * 3: every disk fails now and then
 * ---------------------------------------------------------------------- */

static void test_flaky(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        open_world(MEMBERS, &modes[m], "flaky");
        iow.checkpoint_interval = 20;
        open_group(MEMBERS);
        fault_begin(ALL, &all_flaky);
        wait_waiting(ALL);
        serve(1000);
        for (uint32_t i = 0; i < MEMBERS; ++i) {
            CHECK(core_status(group.apps[i]).checkpoint_op > 0);
        }
        fault_end();
        finish();
    }
}

/* -------------------------------------------------------------------------
 * 4: a disk hangs, or has no free byte
 * ---------------------------------------------------------------------- */

/* Every record of the victims' disks hangs for `ns`: their STOREs wait, and
 * the group goes on as stuck_check says. */
static void hang_case(const struct mode *m, uint32_t who, uint64_t ns)
{
    uint32_t victims;
    uint64_t end;

    open_world(MEMBERS, m, "hang: %s for %" PRIu64 " s", victim_names[who],
               ns / (1000 * IOW_MS));
    iow.checkpoint_interval = 50;
    if (ns > 10000 * IOW_MS) { /* Fewer timers to run through. */
        iow.heartbeat_ns = 100 * IOW_MS;
        iow.view_timeout_ns = 500 * IOW_MS;
    }
    open_group(MEMBERS);
    victims = victims_of(who);
    think_ns = ns / 200;
    end = iow_now() + ns;
    stuck_begin(victims, VSR_WAITING_STORE);
    fault_begin(victims, &hang);
    if (who == EVERY) {
        causal_read();
    }
    CHECK(iow_now() < end);
    run_for(end - iow_now());
    stuck_check(who);
    fault_end();
    think_ns = 25 * IOW_MS;
    finish();
}

static void test_hang(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        hang_case(&modes[m], BACKUP, 1000 * IOW_MS);
        hang_case(&modes[m], PRIMARY, 1000 * IOW_MS);
        hang_case(&modes[m], BACKUP, 60000 * IOW_MS);
        hang_case(&modes[m], PRIMARY, 60000 * IOW_MS);
        hang_case(&modes[m], EVERY, 10000 * IOW_MS);
    }
}

/* The victims' disks have no free byte: their logs fill, and their checkpoints
 * fail for want of a clients file, so they wait for room (stuck-disk.md 2.1)
 * and the group goes on as stuck_check says. */
static void full_case(const struct mode *m, uint32_t who)
{
    uint32_t victims;

    open_world(MEMBERS, m, "full: %s", victim_names[who]);
    open_group(MEMBERS);
    victims = victims_of(who);
    think_ns = 5 * IOW_MS;
    stuck_begin(victims, VSR_WAITING_ROOM);
    fault_begin(victims, &full);
    wait_for(flags_shown, NULL);
    check_waiting(victims);
    if (who == EVERY) {
        causal_read();
    }
    run_for(1000 * IOW_MS);
    stuck_check(who);
    fault_end();
    finish();
}

static void test_full(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        for (uint32_t who = 0; who < VICTIMS; ++who) {
            full_case(&modes[m], who);
        }
    }
}

/* -------------------------------------------------------------------------
 * 5: under a checkpoint
 * ---------------------------------------------------------------------- */

/* A member whose snapshot module is at `state` with an image. */
struct image_at {
    uint32_t state;
    const struct iow_app *app;
};

static bool image_reached(void *ctx)
{
    struct image_at *at = ctx;

    for (uint32_t i = 0; i < MEMBERS; ++i) {
        const struct vsr_io_snapshots *s = &group.apps[i]->replica->snapshots;

        for (uint32_t e = 0; e < s->count && at->app == NULL; ++e) {
            if (s->entries[e].state == at->state) {
                at->app = group.apps[i];
            }
        }
    }
    return at->app != NULL;
}

struct anchored {
    const struct iow_app *app;
    uint64_t op;
};

static bool anchor_reached(void *ctx)
{
    const struct anchored *want = ctx;

    return core_status(want->app).checkpoint_op >= want->op;
}

static void under_checkpoint(const struct mode *m, const struct fault *fault,
                             uint32_t state, uint32_t who)
{
    /* A full disk still syncs what it holds. */
    const bool lost = state == VSR_IO_SNAPSHOT_WRITING ||
                      (fault->error == EIO && fault->ops != VSR_SIM_DISK_WRITE);
    struct image_at at = {state, NULL};
    struct anchored want;
    uint32_t victims;
    uint64_t captures;

    open_world(MEMBERS, m, "checkpoint: %s of %s under the %s", fault->name,
               victim_names[who],
               state == VSR_IO_SNAPSHOT_WRITING ? "capture" : "sync");
    iow.retry_ns = 25 * IOW_MS;
    open_group(MEMBERS);
    victims = victims_of(who);
    checkpoint(victims);
    wait_for(image_reached, &at);
    CHECK((victims & member_of(at.app)) != 0);
    captures = at.app->captures;
    want.app = at.app;
    want.op = at.app->applied_op;
    CHECK(core_status(at.app).checkpoint_op == 0);
    fault_begin(victims, fault);
    run_for(1500 * IOW_MS);
    if (fault->error == EIO || lost) {
        check_waiting(member_of(at.app));
    }
    CHECK(!lost || core_status(at.app).checkpoint_op == 0);
    fault_end();
    wait_for(anchor_reached, &want);
    CHECK(!lost || at.app->captures > captures);
    finish();
}

static void test_checkpoint(void)
{
    static const struct fault *const faults[] = {&full, &kinds[0], &kinds[1],
                                                 &kinds[4]};

    for (uint32_t m = 0; m < 4; ++m) {
        for (uint32_t f = 0; f < 4; ++f) {
            for (uint32_t who = 0; who < VICTIMS; who += EVERY) {
                under_checkpoint(&modes[m], faults[f], VSR_IO_SNAPSHOT_WRITING,
                                 who);
                under_checkpoint(&modes[m], faults[f], VSR_IO_SNAPSHOT_SYNCING,
                                 who);
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * 6: the index of the log is full
 * ---------------------------------------------------------------------- */

static void entries_case(const struct mode *m, const struct fault *fault,
                         uint32_t who)
{
    uint32_t victims;
    uint32_t fills; /* The members whose log does. */

    open_world(MEMBERS, m, "entries: %s of %s", fault->name, victim_names[who]);
    iow.segments = 8;
    iow.max_entries = 24;
    open_group(MEMBERS);
    victims = victims_of(who);
    memset(dry, 0, sizeof(dry));
    fault_begin(victims, fault);
    wait_waiting(victims);
    run_for(1500 * IOW_MS);
    fault_end();
    /* Nothing is written to a disk that fails, nor without the primary's; one
     * that is full takes no checkpoint. */
    fills = victims;
    if (fault == &all_fail) {
        fills = who == BACKUP ? ALL & ~victims : 0;
    }
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        CHECK((fills & 1u << i) == 0 || dry[i] > 0);
    }
    finish();
}

static void test_entries(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        for (uint32_t who = 0; who < VICTIMS; ++who) {
            entries_case(&modes[m], &all_fail, who);
            entries_case(&modes[m], &full, who);
        }
    }
}

/* -------------------------------------------------------------------------
 * 7: a crash while the disk refuses everything
 * ---------------------------------------------------------------------- */

static void test_crash(void)
{
    for (uint32_t k = 0; k < 8; ++k) {
        const uint32_t who = k % 2 == 0 ? BACKUP : PRIMARY;
        struct iow_app *app;
        uint32_t victims;

        open_world(MEMBERS, &modes[k / 2], "crash: %s", victim_names[who]);
        iow.checkpoint_interval = 20;
        open_group(MEMBERS);
        victims = victims_of(who);
        app = group.apps[who == PRIMARY ? iow_group_primary(&group)->node->index
                                        : (uint32_t)__builtin_ctz(victims)];
        fault_begin(victims, &refuses);
        wait_waiting(victims);
        run_for(1000 * IOW_MS);
        check_waiting(victims);
        iow_crash(app->node);
        vsr_sim_set_node_disk(iow.sim, app->node->index, NULL);
        expected[app->node->index] = 0;
        serve_each(2); /* By the others. */
        recover(app);
        wait_for(group_even, NULL);
        CHECK(app->recovered);
        finish();
    }
}

/* -------------------------------------------------------------------------
 * 8: restarts of a log close to full
 * ---------------------------------------------------------------------- */

static bool checkpoints_past(void *ctx)
{
    for (uint32_t i = 0; i < group.count; ++i) {
        if (core_status(group.apps[i]).checkpoint_op < *(uint64_t *)ctx) {
            return false;
        }
    }
    return true;
}

/* A checkpoint of all that is applied, by each member. */
static void checkpoint_all(void)
{
    uint64_t op;

    quiet();
    wait_for(group_even, NULL);
    op = group.apps[0]->applied_op;
    checkpoint((1u << group.count) - 1u);
    wait_for(checkpoints_past, &op);
    run_for(SETTLE_NS);
}

/* Requests until `app` has room for `left` entries, and their count. */
static uint32_t fill(const struct iow_app *app, uint64_t left)
{
    uint32_t count = 0;

    for (; store_status(app).room > left; ++count) {
        serve_one_by_one(1);
        run_for(2 * IOW_MS);
        CHECK(count < 200);
    }
    wait_for(group_even, NULL);
    return count;
}

static void restart_one(struct iow_app *app)
{
    run_for(SETTLE_NS);
    iow_crash(app->node);
    recover(app);
    wait_for(group_even, NULL);
}

/* A start of a member that took no checkpoint stores its view, and how far it is
 * committed, where the group has to tell it and nothing where its log does. */
static bool started_cheaply(const struct iow_app *app)
{
    return core_status(app).stored_sequence - app->recovered_sequence ==
           (iow.durability == VSR_REPLICATED ? 2 : 0);
}

static void restarts_case(const struct mode *m, uint32_t members)
{
    struct iow_app *app;
    uint64_t op;

    open_world(members, m, "restarts: of %u", members);
    /* With fewer slots the bound on open ops leaves room for two entries
     * before the log fills (decisions/uncommitted-tail-moves). */
    iow.segments = 3;
    open_group(members);
    checkpoint_all();
    app = group.apps[members - 1];
    CHECK(fill(app, 2) >= 45);
    op = app->applied_op;
    for (uint32_t i = 0; i < 60; ++i) {
        restart_one(app);
        CHECK(app->applied_op == op);
        CHECK(app->captures > 0 || started_cheaply(app));
    }
    for (uint32_t i = 0; i < 60 && members > 1; ++i) {
        run_for(SETTLE_NS);
        restart_all();
        CHECK(app->applied_op == op);
    }
    finish();
}

static void test_restarts(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        restarts_case(&modes[m], MEMBERS);
        if (modes[m].durability == VSR_DURABLE) {
            restarts_case(&modes[m], 1);
        }
    }
}

/* Its own captures fail while the others take a newer checkpoint. */
static void test_behind(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        struct iow_app *app;
        uint64_t own;

        open_world(MEMBERS, &modes[m], "behind");
        iow.segments = 3;
        open_group(MEMBERS);
        checkpoint_all();
        app = group.apps[__builtin_ctz(victims_of(BACKUP))];
        own = core_status(app).checkpoint_op;
        app->capture_status = VSR_IO_RETRY;
        serve_one_by_one(5);
        wait_for(group_even, NULL);
        checkpoint(ALL & ~member_of(app));
        run_for(SETTLE_NS);
        CHECK(fill(app, 2) >= 45);
        for (uint32_t i = 0; i < MEMBERS; ++i) {
            CHECK((core_status(group.apps[i]).checkpoint_op == own) ==
                  (group.apps[i] == app));
        }
        for (uint32_t i = 0; i < 30; ++i) {
            if (i == 5) {
                app->capture_status = VSR_IO_OK;
            }
            restart_one(app);
            /* Its log has it all: nothing replaces it, and no image comes. */
            CHECK(iow.durability == VSR_DURABLE ||
                  (app->fetches == 0 && started_cheaply(app)));
            CHECK(iow.durability == VSR_DURABLE || i >= 5 ||
                  core_status(app).checkpoint_op == own);
        }
        app->capture_status = VSR_IO_OK;
        finish();
    }
}

/* -------------------------------------------------------------------------
 * 9: no donor serves a snapshot
 * ---------------------------------------------------------------------- */

static bool fetched_enough(void *ctx)
{
    const struct anchored *want = ctx;

    return want->app->fetches >= want->op;
}

static void donor_case(const struct mode *m, bool lost)
{
    struct iow_app *app;
    struct anchored want;
    uint32_t index;

    open_world(MEMBERS, m, "donor: %s",
               lost ? "a lost log" : "a log that is behind");
    iow.segments = 3;
    iow.retry_ns = 2 * IOW_MS;
    open_group(MEMBERS);
    checkpoint_all();
    index = (uint32_t)__builtin_ctz(victims_of(BACKUP));
    app = group.apps[index];
    (void)fill(app, 2);
    run_for(SETTLE_NS);
    app->fetch_status = VSR_IO_RETRY;
    if (lost) {
        char log[300];

        iow_crash(app->node);
        (void)snprintf(log, sizeof(log), "%s/log", app->path);
        for (uint32_t copy = 0; copy < 2; ++copy) {
            CHECK(vsr_sim_file_corrupt(iow.sim, index, log,
                                       (uint64_t)copy * iow.block_bytes,
                                       8) == 0);
        }
    } else {
        vsr_sim_isolate(iow.sim, index, 1);
    }
    /* The others empty their logs meanwhile. */
    clients_active(1, KNOWN, true);
    serve(60);
    checkpoint(ALL & ~member_of(app));
    run_for(SETTLE_NS);
    if (lost) {
        recover(app);
    } else {
        vsr_sim_isolate(iow.sim, index, 0);
    }
    think_ns = 200 * IOW_MS;
    want.app = app;
    want.op = app->fetches + 600;
    wait_for(fetched_enough, &want);
    app->fetch_status = VSR_IO_FAILED;
    want.op = app->fetches + 600;
    wait_for(fetched_enough, &want);
    CHECK(app->fetches_ok == 0 && !iow_app_normal(app));
    app->fetch_status = VSR_IO_OK;
    think_ns = 25 * IOW_MS;
    quiet();
    wait_for(group_even, NULL);
    CHECK(app->fetches_ok > 0);
    finish();
}

static void test_donor(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        donor_case(&modes[m], true);
        donor_case(&modes[m], false);
    }
}

/* -------------------------------------------------------------------------
 * 10: more clients than the table takes
 * ---------------------------------------------------------------------- */

static bool known_wait(void *ctx)
{
    (void)ctx;
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        if (store_status(group.apps[i]).room != 0) {
            return false;
        }
    }
    return true;
}

/* Every client past the table that asks has been told LIMIT. */
static bool extra_limited(void *ctx)
{
    for (uint32_t i = *(const uint32_t *)ctx + 1; i <= CLIENTS; ++i) {
        if (clients[i].limits == 0) {
            return false;
        }
    }
    return true;
}

/* The table is full before the disks are. While they are, the primary waits
 * for its disk and turns every request away BUSY, those of clients past the
 * table too (decisions/stuck-disk-stands-aside); once they work, those get
 * LIMIT and the table stays as it was. */
static void test_clients(void)
{
    uint32_t table = 8; /* iow.store.max_clients */

    for (uint32_t m = 0; m < 4; ++m) {
        uint64_t before;

        open_world(MEMBERS, &modes[m], "clients");
        CHECK(iow.store.max_clients == table);
        /* Room for more open ops than the clients ask for at once, so that
         * room 0 means a full log (decisions/uncommitted-tail-moves). */
        iow.segments = 4;
        iow.limits.pending_requests = 16;
        iow.limits.input_leases = 24;
        open_group(MEMBERS);
        clients_active(1, table, true);
        serve_each(2);
        think_ns = 5 * IOW_MS;
        fault_begin(ALL, &full);
        wait_for(known_wait, NULL);
        wait_waiting(ALL);
        run_for(200 * IOW_MS);
        before = served;
        clients_active(table + 1, CLIENTS, true);
        run_for(2000 * IOW_MS);
        for (uint32_t i = 1; i <= CLIENTS; ++i) {
            CHECK(clients[i].open && clients[i].limits == 0);
            CHECK(i <= table || clients[i].busy > 0);
        }
        CHECK(served == before);
        check_waiting(ALL);
        think_ns = 25 * IOW_MS;
        fault_end();
        wait_for(extra_limited, &table);
        clients_active(table + 1, CLIENTS, false);
        for (uint32_t i = table + 1; i <= CLIENTS; ++i) {
            CHECK(clients[i].answers == 0);
            clients[i].open = clients[i].asked = false;
        }
        serve_each(2);
        for (uint32_t i = 0; i < MEMBERS; ++i) {
            CHECK(store_status(group.apps[i]).clients == table);
        }
        finish();
    }
}

/* -------------------------------------------------------------------------
 * 11: the primary's reads fail or hang for very long
 * ---------------------------------------------------------------------- */

static uint64_t last_view(void)
{
    uint64_t view = 0;

    for (uint32_t i = 0; i < MEMBERS; ++i) {
        const uint64_t v = core_status(group.apps[i]).view;

        view = v > view ? v : view;
    }
    return view;
}

/* Members 2 and 3 are NORMAL in one view, which one of them leads. */
static bool two_serve(void *ctx)
{
    const struct vsr_status lagging = core_status(group.apps[1]);
    const struct vsr_status away = core_status(group.apps[2]);

    (void)ctx;
    return lagging.state == VSR_STATE_NORMAL &&
           away.state == VSR_STATE_NORMAL && lagging.view == away.view &&
           lagging.primary != group.apps[0]->options.core.replica;
}

static bool left_view(void *ctx)
{
    (void)ctx;
    return core_status(group.apps[0]).view != 0;
}

/* Member 1 is the primary whose reads fail with EIO or hang, member 2 lags.
 * Member 3 is away while member 2 asks member 1 for entries it can't read.
 * Member 1 sends member 2 heartbeats while their LOAD is young, then stands
 * aside: it falls silent, and calls and votes in no view change
 * (decisions/stuck-disk-stands-aside). Member 2 calls alone, so the views
 * stand (decisions/view-called-by-quorum). Once member 3 is back, it and
 * member 2 are NORMAL in one view within a few view timeouts, after at most
 * READS_VIEWS view changes since the fault began, and serve when there are
 * requests. The views then stay still while the fault lasts, for twice as many
 * view timeouts as hard states would fill a log of the two and at least
 * READS_STILL, and the two store at most READS_STORES times, and
 * READS_PER_ANSWER more for each answer. Member 1 still waits for its LOAD
 * then. */
static void reads_case(const struct mode *m, const struct fault *fault,
                       bool asking)
{
    enum {
        READS_VIEWS = 3,
        READS_STILL = 50,
        READS_STORES = 4,
        READS_PER_ANSWER = 6
    };
    const uint32_t lagging = 1;
    const uint32_t away = 2;
    uint64_t fills;
    uint64_t views;
    uint64_t begun;
    uint64_t view;
    uint64_t answers;
    uint64_t stored[MEMBERS];

    open_world(MEMBERS, m, "reads: %s, %s requests", fault->name,
               asking ? "with" : "without");
    iow.segments = 3;
    iow.limits.batch_entries = 2;
    iow.limits.message_bytes = 1024;
    iow.limits.log_cache_entries = 8;
    iow.limits.client_cache_entries = 1;
    iow.view_timeout_ns = 20 * IOW_MS;
    iow.heartbeat_ns = 4 * IOW_MS;
    segments[0] = 16; /* Nothing frees its log while it can't read. */
    open_group(MEMBERS);
    CHECK(iow_group_primary(&group) == group.apps[0]);
    /* A hard state takes a block at least. */
    fills = iow.store.segment_bytes * iow.segments / iow.block_bytes;
    views = asking && asked_views != 0 ? asked_views : 2 * fills;
    views = views < READS_STILL ? READS_STILL : views;
    quiet();
    vsr_sim_isolate(iow.sim, lagging, 1);
    serve_one_by_one(30);
    begun = last_view();
    fault_begin(1u, fault);
    vsr_sim_isolate(iow.sim, lagging, 0);
    vsr_sim_isolate(iow.sim, away, 1);
    wait_for(left_view, NULL);
    run_for(7 * iow.view_timeout_ns);
    view = last_view();
    run_for(7 * iow.view_timeout_ns);
    CHECK(last_view() == view);
    vsr_sim_isolate(iow.sim, away, 0);
    think_ns = 200 * IOW_MS;
    clients_active(1, 8, asking);
    CHECK(run_until(two_serve, NULL, 4 * iow.view_timeout_ns));
    CHECK(last_view() <= begun + READS_VIEWS);
    view = last_view();
    answers = served;
    for (uint32_t i = lagging; i <= away; ++i) {
        stored[i] = core_status(group.apps[i]).stored_sequence;
    }
    run_for(views * iow.view_timeout_ns);
    CHECK(last_view() == view && two_serve(NULL));
    CHECK(!asking || served > answers);
    for (uint32_t i = lagging; i <= away; ++i) {
        CHECK(core_status(group.apps[i]).stored_sequence - stored[i] <=
              READS_STORES + READS_PER_ANSWER * (served - answers));
    }
    check_waiting(1u);
    CHECK((core_status(group.apps[0]).waiting & VSR_WAITING_LOAD) != 0);
    think_ns = 25 * IOW_MS;
    fault_end();
    finish();
}

static void test_reads(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        reads_case(&modes[m], &reads_fail, false);
        reads_case(&modes[m], &reads_fail, true);
        reads_case(&modes[m], &reads_hang, true);
    }
}

/* -------------------------------------------------------------------------
 * 12: the smallest log with a member away
 * ---------------------------------------------------------------------- */

/* Two members are left, so each request needs both. A member without room and
 * with nothing to capture waits for the others to take a checkpoint, and here
 * they may need that very member to get there. */
static void smallest_case(const struct mode *m)
{
    struct vsr_io_store_options store;
    struct iow_app *away;
    uint64_t view;

    open_world(MEMBERS, m, "smallest");
    store = iow.store;
    for (store.segments = 2;; store.segments++) {
        store.max_segments = store.segments;
        if (vsr_io_store_check(&store, &iow.limits, iow.io_limits.slab_bytes) ==
            VSR_OK) {
            break;
        }
        CHECK(store.segments < 64);
    }
    iow.segments = store.segments;
    open_group(MEMBERS);
    away = group.apps[__builtin_ctz(victims_of(BACKUP))];
    iow_crash(away->node);
    memset(dry, 0, sizeof(dry));
    view = last_view();
    think_ns = 0;
    serve(300);
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        CHECK(group.apps[i] == away ||
              (dry[i] > 0 && group.apps[i]->captures > 1));
    }
    CHECK(last_view() == view);
    think_ns = 25 * IOW_MS;
    recover(away);
    finish();
}

static void test_smallest(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        smallest_case(&modes[m]);
    }
}

/* -------------------------------------------------------------------------
 * 13: a member cut off with entries nobody commits
 * ---------------------------------------------------------------------- */

static struct iow_app *cut_member;

static bool all_asked(void *ctx)
{
    (void)ctx;
    for (uint64_t i = 1; i <= KNOWN; ++i) {
        if (!clients[i].asked) {
            return false;
        }
    }
    return true;
}

/* The cut member holds more entries above its commitment than one STORE
 * takes. */
static bool cut_open(void)
{
    return store_status(cut_member).log_end - 1 -
               core_status(cut_member).committed >
           iow.limits.batch_entries;
}

static bool cut_caught_up(void *ctx)
{
    const struct iow_app *primary = primary_of();
    const struct vsr_status cut = core_status(cut_member);

    (void)ctx;
    return primary != NULL && cut.state == VSR_STATE_NORMAL &&
           cut.view == core_status(primary).view &&
           cut.committed >= core_status(primary).committed;
}

/* A backup holds entries whose commitment it never heard of, more than one
 * STORE takes: the primary that sent them crashed. Its log has two slots more
 * than the smallest, whose bound on open entries would allow only one. The
 * backup is cut off from the other two, which go on, for CUT_VIEWS view
 * timeouts. No quorum calls for a view it can reach, so it goes at most one
 * view on and stores at most CUT_STORES times (decisions/view-called-by-quorum):
 * it never fails, and its log never fills. It catches up once it is back, and
 * the others' view moves at most once from then. */
static void cut_case(const struct mode *m)
{
    enum { CUT_VIEWS = 2000, CUT_STORES = 4 };
    struct iow_app *primary;
    uint32_t away = 0;
    uint64_t views[MEMBERS];
    uint64_t view;
    uint64_t stored;

    open_world(MEMBERS, m, "cut");
    iow.limits.batch_entries = 2;
    iow.limits.message_bytes = 1024;
    iow.limits.log_cache_entries = 8;
    iow.limits.client_cache_entries = 1;
    iow.view_timeout_ns = 20 * IOW_MS;
    iow.heartbeat_ns = 4 * IOW_MS;
    iow.segments = iow_smallest_segments() + 2;
    open_group(MEMBERS);
    checkpoint_all();
    primary = primary_of();
    cut_member = group.apps[primary == group.apps[0] ? 1 : 0];
    while (group.apps[away] == primary || group.apps[away] == cut_member) {
        away++;
    }
    vsr_sim_isolate(iow.sim, away, 1);
    for (uint64_t i = 1; i <= KNOWN; ++i) {
        clients[i].next_ns = 0;
    }
    clients_active(1, KNOWN, true);
    wait_for(all_asked, NULL);
    clients_active(1, KNOWN, false);
    for (uint32_t k = 0; k < 400 && !cut_open(); ++k) {
        run_for(5000);
    }
    iow_crash(primary->node);
    CHECK(cut_open());
    vsr_sim_isolate(iow.sim, away, 0);
    vsr_sim_isolate(iow.sim, cut_member->node->index, 1);
    view = core_status(cut_member).view;
    stored = core_status(cut_member).stored_sequence;
    recover(primary);
    run_for(CUT_VIEWS * iow.view_timeout_ns);
    CHECK(core_status(cut_member).view <= view + 1);
    CHECK(core_status(cut_member).stored_sequence - stored <= CUT_STORES);
    CHECK(cut_open());
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        views[i] = core_status(group.apps[i]).view;
    }
    vsr_sim_isolate(iow.sim, cut_member->node->index, 0);
    wait_for(cut_caught_up, NULL);
    for (uint32_t i = 0; i < MEMBERS; ++i) {
        CHECK(group.apps[i] == cut_member ||
              core_status(group.apps[i]).view <= views[i] + 1);
    }
    finish();
}

static void test_cut(void)
{
    cut_case(&modes[0]);
    cut_case(&modes[2]);
}

/* -------------------------------------------------------------------------
 * 14: the primary's reads hang while all it loads is in memory
 * ---------------------------------------------------------------------- */

/* Notes in *ctx, a bool, that the watched node's disk was given a read. */
static bool cold_read(void *ctx, const struct vsr_sim_trace_event *event)
{
    if (event->kind == VSR_SIM_TRACE_SUBMIT &&
        vsr_sim_disk_kind((uint8_t)event->opcode) == VSR_SIM_DISK_READ) {
        *(bool *)ctx = true;
    }
    return false;
}

static bool cold_seen(void *ctx)
{
    return *(const bool *)ctx;
}

/* The primary loads a client's record for every request, as its cache holds
 * one, and no backup lags: every LOAD of the known clients is of records in the
 * tail ring. The primary's reads hang. Its log was emptied by a checkpoint just
 * before, so none falls due meanwhile.
 * - The group answers HOT_ANSWERS requests with no view change, and the disk is
 *   given no read: nothing the known clients ask needs one.
 * - Then a client whose record left the ring asks: its LOAD is cold, and its
 *   read hangs. The LOADs of the known clients pass it
 *   (decisions/hot-loads-pass-cold-reads): the group answers HOT_ANSWERS more
 *   with no view change, all before the primary's LOAD is view_timeout_ns old
 *   and it stands aside, which a longer view timeout leaves room for. */
static void hot_case(const struct mode *m)
{
    enum { HOT_ANSWERS = 200 };
    const uint64_t late = KNOWN + 1; /* The client whose record is cold. */
    struct iow_app *primary;
    bool cold = false;
    uint64_t want;

    open_world(MEMBERS, m, "hot");
    iow.limits.client_cache_entries = 1;
    iow.segments = 16;
    iow.max_entries = 1024;
    iow.heartbeat_ns = 100 * IOW_MS;
    iow.view_timeout_ns = 1000 * IOW_MS;
    open_group(MEMBERS);
    clients_active(late, late, true);
    serve_each(1);
    checkpoint_all();
    clients_active(1, KNOWN, true);
    serve(100); /* The late client's record leaves the ring. */
    serve_each(2);
    primary = primary_of();
    CHECK(primary != NULL);
    think_ns = 5 * IOW_MS;
    want = served + HOT_ANSWERS;
    stuck_begin(0, 0);
    iow_watch(primary->node, cold_read, &cold);
    fault_begin(member_of(primary), &reads_hang);
    wait_for(served_enough, &want);
    CHECK(!cold && stuck.moved_ns == 0);
    CHECK(core_status(primary).waiting == 0);
    clients[late].next_ns = 0;
    clients_active(late, late, true);
    wait_for(cold_seen, &cold);
    want = served + HOT_ANSWERS;
    CHECK(run_until(served_enough, &want, iow.view_timeout_ns));
    CHECK(stuck.moved_ns == 0 && clients[late].open);
    CHECK(primary_of() == primary);
    iow_watch_end();
    fault_end();
    finish();
}

static void test_hot(void)
{
    for (uint32_t m = 0; m < 4; ++m) {
        hot_case(&modes[m]);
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
        {"growth", test_growth},     {"errors", test_errors},
        {"flaky", test_flaky},       {"hang", test_hang},
        {"full", test_full},         {"checkpoint", test_checkpoint},
        {"entries", test_entries},   {"crash", test_crash},
        {"restarts", test_restarts}, {"behind", test_behind},
        {"donor", test_donor},       {"clients", test_clients},
        {"reads", test_reads},       {"smallest", test_smallest},
        {"cut", test_cut},           {"hot", test_hot},
    };
    const char *only = getenv("IOW_TEST");
    const char *seed_text = getenv("IOW_SEED");
    const char *views_text = getenv("IOW_VIEWS");

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(signal(SIGABRT, aborted) != SIG_ERR);
    if (seed_text != NULL) {
        seed_base = strtoull(seed_text, NULL, 10);
    }
    if (views_text != NULL) {
        asked_views = strtoull(views_text, NULL, 10);
    }
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (only == NULL || strcmp(only, tests[i].name) == 0) {
            tests[i].run();
            printf("%s: ok\n", tests[i].name);
        }
    }
    return 0;
}
