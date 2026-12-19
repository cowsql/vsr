#include "config.h"

#include "io/codec.h"
#include "io/engine.h"
#include "io/wire.h"
#include "lib/check.h"
#include "lib/io_world.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <inttypes.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * A crash at every record of a replica's engine, over the simulation: no
 * crash leaves files a replica can't start from
 * (decisions/log-created-aside, decisions/checkpoint-media-order,
 * decisions/sim-crash-loses-names).
 *
 * A sweep runs one scripted world once and notes every event of one node:
 * each record its engine submits and each completion. It then runs the same
 * seed again for each event, crashes the node as soon as the harness has
 * control after it (iow_watch: for a completion, before the engine reaps
 * it), restarts it and checks what came back.
 *
 * - member: a cluster of one starts NEW, commits, checkpoints, commits,
 *   checkpoints again, which drops the first checkpoint, and commits. After
 *   the crash the log is absent or whole. Absent: nothing was synced, and a
 *   NEW start gets to NORMAL. Present: a RECOVER start finds at least what
 *   was on media, and the checkpoint it names with its clients file and its
 *   image (W7). A durable one gets to NORMAL, installs that checkpoint,
 *   holds every synced entry and repeats every answer. A replicated one
 *   alone has no quorum to recover from, so the check ends at its store.
 *   Neither has a RECOVER of a log that holds no transaction, which counts
 *   as a missing one (decisions/recover-missing-log): the sweep runs that
 *   event once more and starts NEW, which gets to NORMAL. When a clients
 *   file outlived the log's records, NEW is refused until a RECOVER has
 *   unlinked it (decisions/stray-store-files).
 * - first_sync: a durable replica crashes right after its first OK SYNC
 *   (event 1), and after the first one that covers an entry (event 2).
 * - fetch: a member of three, cut off while the others checkpoint and trim
 *   their logs, adopts their checkpoint by FETCH. It crashes at each event
 *   from the FETCH to the end of the INSTALL, and at every fourth one from
 *   there to the DROP of the checkpoint it held before. It recovers with
 *   either checkpoint and catches up with the group.
 * - damaged_log, damaged_clients, damaged_image, strays: a backup of three
 *   with a checkpoint starts over its log damaged, over the checkpoint's
 *   clients file damaged, over the application's image damaged, and over a
 *   whole log with clients files that nothing names (store-open.md). It
 *   crashes at each event until its store is READY, and the next start
 *   brings it to NORMAL. Every byte of a damaged log and of its clients
 *   files stays in the directory, and the member casts no vote before both
 *   its peers answered its quorum recovery, as the records it sends say. A
 *   whole log is recovered, and the strays are gone.
 *
 * The expected state comes from what the harness saw before the crash and
 * from the first run's history: the digest after an op must be the one the
 * run without a crash had there.
 *
 * IOW_TEST=name runs one sweep; IOW_SEED=n shifts every seed; IOW_TRACE=1
 * prints the simulation's trace. A failure prints the arguments that replay
 * it: SWEEP DURABILITY SYNC SEED KEEP EVENT.
 */

#define EVENTS 4096u
#define SEQUENCES 1024u
#define OPS 64u
#define CLIENTS 3u

/* The run under way, and what replays it. */
static struct {
    const char *sweep; /* NULL: none. */
    uint32_t durability;
    uint8_t sync_mode;
    uint64_t seed;
    uint32_t keep; /* unsynced_keep_ppm */
    uint32_t at;   /* Crash at this event, from 1; 0: never. */
} run;

/* The events of the first run. A replay must repeat them up to its crash. */
static struct {
    uint32_t kind;
    uint32_t opcode;
    uint64_t user_data;
    int64_t result;
    uint64_t now_ns;
    bool out; /* A submission whose last completion hasn't come. */
} events[EVENTS];
static uint32_t events_count;
static uint32_t seen; /* Events of the run under way. */

static const char *opcode_name(uint32_t opcode)
{
    static const char *const names[] = {
        "NOP",      "READ",         "WRITE",      "READV",   "WRITEV",
        "FSYNC",    "FALLOCATE",    "OPENAT",     "CLOSE",   "RENAMEAT",
        "UNLINKAT", "MKDIRAT",      "STATX",      "SOCKET",  "CONNECT",
        "BIND",     "LISTEN",       "ACCEPT",     "RECV",    "SEND",
        "SHUTDOWN", "SETSOCKOPT",   "GETSOCKOPT", "TIMEOUT", "TIMEOUT_UPDATE",
        "CANCEL",   "FILES_UPDATE", "PROVIDE",    "GETDENTS"};

    return opcode < sizeof(names) / sizeof(names[0]) ? names[opcode] : "?";
}

static const char *durability_name(uint32_t durability)
{
    return durability == VSR_DURABLE ? "durable" : "replicated";
}

static const char *sync_name(uint8_t sync_mode)
{
    return sync_mode == VSR_IO_SYNC_DSYNC ? "dsync" : "fdatasync";
}

/* Every check aborts, the harness's included: say what replays the run. */
static void aborted(int signal_number)
{
    (void)signal_number;
    if (run.sweep != NULL) {
        fprintf(stderr, "crash_points: failed in: %s %s %s %" PRIu64 " %u %u\n",
                run.sweep, durability_name(run.durability),
                sync_name(run.sync_mode), run.seed, run.keep, run.at);
        if (run.at > 0 && run.at <= events_count) {
            fprintf(stderr, "  event %u of %u: %s of %s, result %" PRId64 "\n",
                    run.at, events_count,
                    events[run.at - 1].kind == VSR_SIM_TRACE_SUBMIT
                        ? "submission"
                        : "completion",
                    opcode_name(events[run.at - 1].opcode),
                    events[run.at - 1].result);
        }
    }
}

/* A completion's record, for its opcode: the oldest one out with its
 * user_data, since the records of a chain share theirs. */
static uint32_t completed_opcode(const struct vsr_sim_trace_event *event)
{
    for (uint32_t i = 0; i < events_count; ++i) {
        if (events[i].out && events[i].user_data == event->user_data) {
            events[i].out = (event->bytes & VSR_IO_CQE_MORE) != 0;
            return events[i].opcode;
        }
    }
    return UINT32_MAX;
}

static bool note_event(void *ctx, const struct vsr_sim_trace_event *event)
{
    bool submit = event->kind == VSR_SIM_TRACE_SUBMIT;

    (void)ctx;
    if (run.at == 0) {
        uint32_t opcode = submit ? event->opcode : completed_opcode(event);

        CHECK(events_count < EVENTS);
        events[events_count].kind = event->kind;
        events[events_count].opcode = opcode;
        events[events_count].user_data = event->user_data;
        events[events_count].result = event->result;
        events[events_count].now_ns = event->now_ns;
        events[events_count].out = submit;
        events_count++;
    } else {
        CHECK(seen < events_count);
        CHECK(events[seen].kind == event->kind &&
              events[seen].user_data == event->user_data &&
              events[seen].result == event->result &&
              events[seen].now_ns == event->now_ns);
    }
    seen++;
    return run.at != 0 && seen == run.at;
}

static void watch(struct iow_node *n)
{
    seen = 0;
    if (run.at == 0) {
        events_count = 0;
    }
    iow_watch(n, note_event, NULL);
}

/* Latencies over two orders of magnitude, so that records in flight
 * together complete in every order. */
static void open_world(uint32_t nodes)
{
    struct vsr_sim_faults faults;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = 1000;
    faults.disk.latency_max_ns = 200000;
    faults.disk.fsync_min_ns = 2000;
    faults.disk.fsync_max_ns = 400000;
    faults.disk.unsynced_keep_ppm = run.keep;
    faults.network.delay_min_ns = 1000;
    faults.network.delay_max_ns = 50000;
    faults.network.stall_reset_ns = 100 * IOW_MS;
    faults.network.connect_timeout_ns = 100 * IOW_MS;
    iow_open_sim(nodes, run.seed, &faults);
    iow.durability = run.durability;
    iow.store.sync_mode = run.sync_mode;
    iow.store.flush_interval_ns = 2 * IOW_MS;
    /* Thousands of worlds. Small records make small segments, which each
     * recovery reads whole; the world checks the receive buffers at each
     * crash. */
    iow.limits.batch_entries = 2;
    iow.limits.message_bytes = 1024;
    iow.io_limits.slabs = 96;
    iow.io_limits.slab_bytes = 8192;
}

static uint64_t committed_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.committed;
}

static void check_healthy(const struct iow_app *app)
{
    struct vsr_status core;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, &core, &store);
    CHECK(app->replica->store.state != VSR_IO_STORE_FAILED);
    CHECK(store.error == 0);
    CHECK(core.failure.code == VSR_FAILURE_NONE);
}

/* The last sequence an OK SYNC covered, or that was written with O_DSYNC or
 * covered by a flush: no crash may lose it. */
static uint64_t on_media(const struct iow_app *app)
{
    const struct vsr_io_store *store = &app->replica->store;
    uint64_t media =
        run.sync_mode == VSR_IO_SYNC_DSYNC ? store->written : store->flushed;

    return media > store->durable ? media : store->durable;
}

static void file_path(const struct iow_app *app, const char *name, char *path,
                      size_t size)
{
    int written = snprintf(path, size, "%s/%s", app->path, name);

    CHECK(written > 0 && (size_t)written < size);
}

static bool file_exists(const struct iow_app *app, const char *name)
{
    char path[512];
    uint64_t size = 0;

    file_path(app, name, path, sizeof(path));
    return vsr_sim_file_size(iow.sim, app->node->index, path, &size) == 0;
}

/* The clients files of the directory, a fetch's temporary ones included. */
static uint32_t clients_files(const struct iow_app *app)
{
    uint32_t count = 0;
    uint32_t clients = 0;

    CHECK(vsr_sim_dir_count(iow.sim, app->node->index, app->path, &count) == 0);
    for (uint32_t i = 0; i < count; ++i) {
        char name[VSR_SIM_NAME_BYTES];
        uint64_t size = 0;

        CHECK(vsr_sim_dir_entry(iow.sim, app->node->index, app->path, i, name,
                                sizeof(name), &size) == 0);
        clients += strncmp(name, "clients-", 8) == 0 ? 1 : 0;
    }
    return clients;
}

/* The checkpoint a recovered log names has its clients file, and nothing else
 * is left of another (decisions/stray-store-files); the world checked its
 * image as the store got READY (W7). */
static void check_recovered_files(const struct iow_app *app)
{
    char name[VSR_IO_CLIENTS_NAME_BYTES];

    CHECK(app->recovered);
    if (app->recovered_checkpoint.hi == 0 &&
        app->recovered_checkpoint.lo == 0) {
        CHECK(clients_files(app) == 0);
        return;
    }
    vsr_io_codec_clients_name(app->recovered_checkpoint, name);
    CHECK(file_exists(app, name) && clients_files(app) == 1);
}

/* The store is READY, or the start failed. */
static bool store_recovered(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->recovered || app->failed_ns != 0 ||
           app->replica->store.state == VSR_IO_STORE_FAILED;
}

/* -------------------------------------------------------------------------
 * A cluster of one
 * ---------------------------------------------------------------------- */

struct member {
    struct iow_node *n;
    struct iow_app *app;
    uint32_t answered; /* Commits with an OK reply. */
    /* What the harness saw of the store. */
    uint64_t log_end[SEQUENCES]; /* By sequence; 0 when not seen. */
    uint64_t durable;            /* The last sequence an OK SYNC covered; in
                                    replicated mode, the last on media. */
    uint64_t media;              /* on_media(). */
};

/* The first run: the digest after each op, and the checkpoints' ops. */
static uint64_t digests[OPS];
static bool digests_known[OPS];
static uint64_t checkpoint_ops[2];

static void observe(struct member *m)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(m->app->replica, NULL, &store);
    CHECK(store.readable < SEQUENCES);
    m->log_end[store.readable] = store.log_end;
    m->durable = store.durable;
    m->media = on_media(m->app);
}

/* The log's end at a sequence, at least: an iteration may pack several
 * transactions, of which the harness sees the last. */
static uint64_t log_end_at(const struct member *m, uint64_t sequence)
{
    for (uint64_t s = sequence; s > 0; --s) {
        if (m->log_end[s] != 0) {
            return m->log_end[s];
        }
    }
    return 0;
}

enum want {
    WANT_NORMAL,
    WANT_REPLY,
    WANT_ANCHOR,
    WANT_DROP,
    WANT_APPLIED,
    WANT_SYNC,
    WANT_MEDIA
};

struct member_wait {
    struct member *m;
    uint32_t want; /* enum want */
    uint64_t value;
};

static bool member_reached(void *ctx)
{
    const struct member_wait *w = ctx;
    const struct iow_app *app = w->m->app;
    struct vsr_status core;

    observe(w->m);
    if (iow.watch.halted) {
        return true;
    }
    vsr_io_replica_status(app->replica, &core, NULL);
    switch (w->want) {
    case WANT_NORMAL:
        return iow_app_normal(w->m->app);
    case WANT_REPLY:
        return app->replies >= w->value;
    case WANT_ANCHOR:
        return core.checkpoint_op >= w->value;
    case WANT_DROP:
        return app->drops >= w->value && core.outstanding_ops == 0;
    case WANT_APPLIED:
        return app->applied_op >= w->value;
    case WANT_MEDIA:
        return w->m->media >= app->replica->store.readable;
    case WANT_SYNC:
    default:
        return w->m->durable > 0 && log_end_at(w->m, w->m->durable) >= w->value;
    }
}

/* False when the run's crash is due. */
static bool member_wait(struct member *m, uint32_t want, uint64_t value)
{
    struct member_wait w = {m, want, value};

    if (!iow_run_until(member_reached, &w, 5000 * IOW_MS)) {
        iow_dump_node(m->n);
        CHECK(false);
    }
    return !iow.watch.halted;
}

static void member_start(struct member *m, uint32_t mode)
{
    m->app = iow_attach(m->n, 0, iow_cluster(1), 1, 1, mode);
}

static void member_open(struct member *m)
{
    memset(m, 0, sizeof(*m));
    open_world(1);
    /* No peer: few receive buffers to fill, and to check at each crash. */
    iow.io_limits.links = 1;
    iow.io_limits.streams = 1;
    iow.io_limits.slabs = 64;
    /* As many slots as the log may grow to, from the start: with fewer, the
     * bound on open ops leaves room for one entry at a time until the growth,
     * and a short member takes checkpoints the script doesn't ask for
     * (decisions/uncommitted-tail-moves). */
    iow.segments = 8;
    m->n = iow_node_open(0);
    iow_mesh(1, iow_cluster(1));
    iow_replica_options(&m->n->apps[0], iow_cluster(1), 1, 1, VSR_START_NEW, 0);
    iow_make_directory(m->n, m->n->apps[0].path);
    iow_sync_root(m->n);
}

/* The script's commits go round the clients, each with its next number. */
static bool member_request(struct member *m, uint32_t index)
{
    uint64_t replies = m->app->replies + 1;

    (void)iow_request(m->app, 1 + index % CLIENTS, 1 + index / CLIENTS);
    if (!member_wait(m, WANT_REPLY, replies)) {
        return false;
    }
    if (m->app->last_reply_status != VSR_REPLY_OK) {
        fprintf(stderr, "request %u: reply status %u\n", index,
                m->app->last_reply_status);
        CHECK(false);
    }
    return true;
}

static bool member_commit(struct member *m, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = m->answered;
        uint64_t before = m->app->replies_ok;
        bool went = member_request(m, index);

        /* An answer given in the iteration the crash follows counts. */
        if (m->app->replies_ok > before) {
            m->answered++;
        }
        if (!went) {
            return false;
        }
    }
    return true;
}

static bool member_checkpoint(struct member *m, uint32_t index)
{
    uint64_t op = committed_of(m->app);

    if (run.at == 0) {
        checkpoint_ops[index] = op;
    }
    iow_core_event(m->app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
    return member_wait(m, WANT_ANCHOR, op);
}

/* Every event is one of these steps'. False when the crash is due. The wait
 * for the media puts the first checkpoint's PUBLISH there before the second
 * one replaces it: a replicated store flushes on its own cadence, and what
 * a crash could bring back would otherwise be no checkpoint at all. */
static bool member_script(struct member *m)
{
    return member_wait(m, WANT_NORMAL, 0) && member_commit(m, 4) &&
           member_checkpoint(m, 0) && member_wait(m, WANT_MEDIA, 0) &&
           member_commit(m, 3) && member_checkpoint(m, 1) &&
           member_commit(m, 3) && member_wait(m, WANT_DROP, 1);
}

static void check_digest(const struct member *m)
{
    uint64_t op = m->app->applied_op;

    CHECK(op < OPS && digests_known[op]);
    CHECK(m->app->digest == digests[op]);
}

/* A start over files that hold nothing: it gets to NORMAL and commits. */
static void member_restart_new(struct member *m)
{
    m->answered = 0;
    member_start(m, VSR_START_NEW);
    CHECK(member_wait(m, WANT_NORMAL, 0));
    CHECK(member_commit(m, 1));
    check_healthy(m->app);
    check_digest(m);
}

/* A checkpoint's clients file is on media before the log says anything of it,
 * and a replicated log may lose all it held: a NEW start is refused over the
 * file and changes nothing, and a RECOVER unlinks it. */
static void member_clear_strays(struct member *m)
{
    struct vsr_status core;
    struct vsr_io_store_status store;
    uint32_t files = clients_files(m->app);

    member_start(m, VSR_START_NEW);
    CHECK(iow_run_until(store_recovered, m->app, 5000 * IOW_MS));
    vsr_io_replica_status(m->app->replica, &core, &store);
    CHECK(store.refused == VSR_IO_STORE_REFUSED_USED);
    CHECK(core.failure.code == VSR_FAILURE_IDENTITY);
    CHECK(file_exists(m->app, "log") && clients_files(m->app) == files);
    iow_crash(m->n);
    iow_restart(m->n);
    member_start(m, VSR_START_RECOVER);
    CHECK(iow_run_until(store_recovered, m->app, 5000 * IOW_MS));
    check_healthy(m->app);
    check_recovered_files(m->app);
    iow_crash(m->n);
    iow_restart(m->n);
}

enum outcome { ABSENT, EMPTY, RECOVERED, OUTCOMES };

/* Crashes the node, restarts it and checks what came back. `empty`: an
 * earlier run found the log empty, so start NEW. */
static uint32_t member_crash(struct member *m, bool empty)
{
    struct vsr_io_store_status store;
    uint64_t end = log_end_at(m, m->media);
    uint32_t again;
    bool checkpointed;

    iow_crash(m->n);
    if (iow.watch.event != NULL) {
        iow_watch_end();
    }
    iow_restart(m->n);
    if (empty || !file_exists(m->app, "log")) {
        /* The store answers nothing before its log's name is on media. */
        CHECK(m->media == 0 && (empty || m->answered == 0));
        if (clients_files(m->app) > 0) {
            CHECK(empty);
            member_clear_strays(m);
        }
        member_restart_new(m);
        return ABSENT;
    }
    member_start(m, VSR_START_RECOVER);
    CHECK(iow_run_until(store_recovered, m->app, 5000 * IOW_MS));
    check_healthy(m->app);
    check_recovered_files(m->app);
    CHECK(m->app->recovered_sequence >= m->media);
    if (m->app->recovered_sequence == 0) {
        CHECK(run.durability == VSR_REPLICATED || m->answered == 0);
        iow_run_for(5 * IOW_MS);
        check_healthy(m->app);
        return EMPTY;
    }
    vsr_io_replica_status(m->app->replica, NULL, &store);
    CHECK(store.log_end >= end);
    checkpointed = m->app->recovered_checkpoint.hi != 0 ||
                   m->app->recovered_checkpoint.lo != 0;
    if (checkpointed) {
        CHECK(m->app->recovered_checkpoint_op == checkpoint_ops[0] ||
              m->app->recovered_checkpoint_op == checkpoint_ops[1]);
    }
    if (run.durability == VSR_REPLICATED) {
        iow_run_for(5 * IOW_MS);
        check_healthy(m->app);
        return RECOVERED;
    }
    end = store.log_end;
    CHECK(member_wait(m, WANT_NORMAL, 0));
    CHECK(member_wait(m, WANT_APPLIED, end > 0 ? end - 1 : 0));
    /* At genesis the INSTALL names no checkpoint, like the log. */
    CHECK(m->app->installs == 1);
    CHECK(m->app->installed.hi == m->app->recovered_checkpoint.hi &&
          m->app->installed.lo == m->app->recovered_checkpoint.lo);
    check_digest(m);
    CHECK(m->app->applied_op >= m->answered);
    /* Each client's last answer again (W3), unless its next request was
     * recovered too, which makes the last one stale. Then the request the
     * crash cut off and one more. */
    again = m->app->applied_op > m->answered ? CLIENTS - 1 : CLIENTS;
    for (uint32_t i = 0; i < again && i < m->answered; ++i) {
        uint64_t executed = m->app->replies_executed + 1;

        CHECK(member_request(m, m->answered - 1 - i));
        CHECK(m->app->replies_executed == executed);
    }
    CHECK(member_commit(m, 2));
    check_digest(m);
    check_healthy(m->app);
    return RECOVERED;
}

static void member_keep_history(void)
{
    for (uint64_t op = 0; op < OPS; ++op) {
        digests_known[op] = iow_history_at(iow_cluster(1), 0, op, &digests[op]);
    }
    digests[0] = 0; /* Genesis: no command yet. */
    digests_known[0] = true;
}

/* The run without a crash: the events, the digests and the checkpoints. */
static void member_first_run(void)
{
    static struct member m;

    run.at = 0;
    member_open(&m);
    watch(m.n);
    member_start(&m, VSR_START_NEW);
    CHECK(member_script(&m));
    CHECK(m.app->captures == 2 && m.app->drops == 1);
    CHECK(m.app->applied_op == m.answered); /* One op for each request. */
    iow_watch_end();
    /* More history: a recovery commits past the script's end. */
    CHECK(member_commit(&m, 3));
    check_healthy(m.app);
    member_keep_history();
    iow_close();
}

static uint32_t member_at(uint32_t at, bool empty)
{
    static struct member m;
    uint32_t outcome;

    run.at = at;
    member_open(&m);
    watch(m.n);
    member_start(&m, VSR_START_NEW);
    CHECK(!member_script(&m));
    outcome = member_crash(&m, empty);
    iow_close();
    return outcome;
}

static void member_sweep(uint32_t only)
{
    uint32_t outcomes[OUTCOMES] = {0, 0, 0};

    member_first_run();
    for (uint32_t at = only != 0 ? only : 1;
         at <= (only != 0 ? only : events_count); ++at) {
        uint32_t outcome = member_at(at, false);

        outcomes[outcome]++;
        if (outcome == EMPTY) {
            (void)member_at(at, true);
        }
    }
    printf("member %s %s seed %" PRIu64 " keep %u: %u events, log absent %u, "
           "empty %u, recovered %u\n",
           durability_name(run.durability), sync_name(run.sync_mode), run.seed,
           run.keep, events_count, outcomes[ABSENT], outcomes[EMPTY],
           outcomes[RECOVERED]);
    run.sweep = NULL;
}

/* -------------------------------------------------------------------------
 * The first SYNC
 * ---------------------------------------------------------------------- */

/* A log whose name no fsync covered goes with everything a SYNC
 * acknowledged, until a checkpoint's SYNC covers the directory. */
static void first_sync_sweep(uint32_t only)
{
    static struct member m;

    member_first_run();
    events_count = 0; /* `at` names no event here. */
    /* at 1: the first OK SYNC; at 2: the first that covers an entry. */
    for (uint32_t at = 1; at <= 2; ++at) {
        if (only != 0 && at != only) {
            continue;
        }
        member_open(&m);
        member_start(&m, VSR_START_NEW);
        run.at = at;
        if (at == 2) {
            CHECK(member_wait(&m, WANT_NORMAL, 0));
            (void)iow_request(m.app, 1, 1);
        }
        CHECK(member_wait(&m, WANT_SYNC, at == 2 ? 2 : 0));
        CHECK(m.durable > 0);
        m.answered = (uint32_t)m.app->replies_ok;
        CHECK(member_crash(&m, false) == RECOVERED);
        iow_close();
    }
    printf("first_sync %s seed %" PRIu64 ": ok\n", sync_name(run.sync_mode),
           run.seed);
    run.sweep = NULL;
}

/* -------------------------------------------------------------------------
 * A fetched checkpoint
 * ---------------------------------------------------------------------- */

struct fetcher {
    struct iow_group g;
    struct iow_node *n;
    struct iow_app *app;
    uint64_t old_op; /* The checkpoint it holds, and the one it fetches. */
    uint64_t new_op;
    uint64_t installs; /* Before the FETCH. */
    uint64_t drops;
    uint32_t before;    /* The events of the rounds so far. */
    uint32_t first;     /* The FETCH's first event; 0: not yet. */
    uint32_t installed; /* The last event up to the INSTALL's end. */
};

static bool fetch_out(const struct iow_app *app)
{
    const struct vsr_io_snapshots *s = &app->replica->snapshots;

    for (uint32_t i = 0; i < s->count; ++i) {
        if (s->entries[i].op != 0 &&
            s->entries[i].op_type == VSR_OP_SNAPSHOT_FETCH) {
            return true;
        }
    }
    return false;
}

static bool fetch_over(void *ctx)
{
    struct fetcher *f = ctx;

    if (iow.watch.halted) {
        return true;
    }
    if (f->first == 0 && fetch_out(f->app)) {
        f->first = f->before + 1;
    }
    f->before = seen;
    if (f->installed == 0 && f->app->installs > f->installs) {
        f->installed = seen;
    }
    return f->installed != 0 && f->app->drops > f->drops;
}

struct others {
    const struct iow_group *g;
    const struct iow_app *except;
    uint64_t op;
    bool anchored; /* Wait for the checkpoint at op, not for the op. */
};

static bool others_reached(void *ctx)
{
    const struct others *want = ctx;

    for (uint32_t i = 0; i < want->g->count; ++i) {
        const struct iow_app *app = want->g->apps[i];
        struct vsr_status core;

        if (app == want->except) { /* Cut off. */
            continue;
        }
        vsr_io_replica_status(app->replica, &core, NULL);
        if ((want->anchored ? core.checkpoint_op : app->applied_op) <
            want->op) {
            return false;
        }
    }
    return true;
}

/* Every member but the one cut off (NULL: none) checkpoints. Returns the
 * checkpoint's op. */
static uint64_t others_checkpoint(const struct iow_group *g,
                                  const struct iow_app *except)
{
    struct others want = {g, except, committed_of(iow_group_primary(g)), false};

    CHECK(iow_run_until(others_reached, &want, 5000 * IOW_MS));
    want.anchored = true;
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != except) {
            iow_core_event(g->apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        }
    }
    CHECK(iow_run_until(others_reached, &want, 5000 * IOW_MS));
    return want.op;
}

/* A request the two other members answer, the cut off one's state aside. */
static void others_commit(struct fetcher *f, uint32_t count)
{
    struct iow_group pair = f->g;

    for (uint32_t i = 0; i < pair.count; ++i) {
        if (pair.apps[i] == f->app) {
            pair.apps[i] = NULL;
        }
    }
    iow_group_commit(&pair, count);
}

/* Every member checkpoints. Then a backup is cut off, the others commit
 * past its log, checkpoint and trim theirs; it comes back, and its engine's
 * events count. */
static void fetch_open(struct fetcher *f)
{
    const struct iow_app *primary;

    memset(f, 0, sizeof(*f));
    open_world(3);
    f->g = iow_group_open(3, iow_cluster(2));
    for (uint32_t i = 0; i < 3; ++i) {
        iow_sync_root(f->g.apps[i]->node);
        f->g.apps[i]->fetch_by_stream = true;
    }
    iow_group_commit(&f->g, 2);
    f->old_op = others_checkpoint(&f->g, NULL);
    iow_run_for(5 * IOW_MS); /* Replicated stores flush. */
    primary = iow_group_primary(&f->g);
    CHECK(primary != NULL);
    f->app = f->g.apps[(primary->node->index + 1) % 3];
    f->n = f->app->node;
    vsr_sim_isolate(iow.sim, f->n->index, 1);
    others_commit(f, 4);
    f->new_op = others_checkpoint(&f->g, f->app);
    others_commit(f, 2);
    f->installs = f->app->installs;
    f->drops = f->app->drops;
    vsr_sim_isolate(iow.sim, f->n->index, 0);
    watch(f->n);
}

static bool member_back(void *ctx)
{
    const struct fetcher *f = ctx;
    const struct iow_app *primary = iow_group_primary(&f->g);

    return f->app->failed_ns != 0 ||
           (iow_app_normal(f->app) && primary != NULL &&
            f->app->applied_op >= committed_of(primary));
}

/* The member caught up, and the group goes on with it. */
static void fetch_finish(struct fetcher *f)
{
    uint64_t committed;

    if (!iow_run_until(member_back, f, 5000 * IOW_MS)) {
        iow_dump_node(f->n);
        CHECK(false);
    }
    check_healthy(f->app);
    iow_group_commit(&f->g, 2);
    committed = committed_of(iow_group_primary(&f->g));
    CHECK(iow_run_until(member_back, f, 5000 * IOW_MS));
    for (uint32_t i = 0; i < 3; ++i) {
        check_healthy(f->g.apps[i]);
    }
    CHECK(f->app->applied_op >= committed);
}

/* Whether the member's log named the fetched checkpoint after the crash. */
static bool fetch_at(uint32_t at)
{
    static struct fetcher f;
    uint64_t media;
    bool fetched;

    run.at = at;
    fetch_open(&f);
    CHECK(iow_run_until(fetch_over, &f, 5000 * IOW_MS));
    CHECK(iow.watch.halted);
    media = on_media(f.app);
    iow_crash(f.n);
    iow_watch_end();
    iow_restart(f.n);
    f.app = iow_attach(f.n, 0, iow_cluster(2), f.n->index + 1, 3,
                       VSR_START_RECOVER);
    CHECK(iow_run_until(store_recovered, f.app, 5000 * IOW_MS));
    check_healthy(f.app);
    check_recovered_files(f.app);
    CHECK(f.app->recovered_sequence >= media);
    fetched = f.app->recovered_checkpoint_op == f.new_op;
    CHECK(fetched || f.app->recovered_checkpoint_op == f.old_op);
    fetch_finish(&f);
    iow_close();
    return fetched;
}

/* Every event up to the INSTALL's end. Every fourth one from there until
 * the replaced checkpoint's DROP, when the fetched one is on media. */
static void fetch_sweep(uint32_t only)
{
    static struct fetcher f;
    uint32_t first;
    uint32_t installed;
    uint32_t last;
    uint32_t fetched = 0;
    uint32_t points = 0;

    run.at = 0;
    fetch_open(&f);
    CHECK(iow_run_until(fetch_over, &f, 5000 * IOW_MS));
    CHECK(f.app->fetches_ok == 1 && f.first != 0);
    first = f.first;
    installed = f.installed;
    last = seen;
    iow_watch_end();
    fetch_finish(&f);
    iow_close();
    for (uint32_t at = first; at <= last; at += at <= installed ? 1 : 4) {
        if (only != 0) {
            at = last = only;
        }
        fetched += fetch_at(at) ? 1 : 0;
        points++;
    }
    printf("fetch %s %s seed %" PRIu64 " keep %u: events %u to %u, the INSTALL "
           "over at %u, %u crashes, %u recovered the fetched checkpoint\n",
           durability_name(run.durability), sync_name(run.sync_mode), run.seed,
           run.keep, first, last, installed, points, fetched);
    run.sweep = NULL;
}

/* -------------------------------------------------------------------------
 * A start over files that aren't whole
 * ---------------------------------------------------------------------- */

#define KEPT_FILES 3u
#define KEPT_BYTES 262144u /* 256 KiB */
#define FRAME_BYTES 131072u

/* What the start finds, by the sweep's name. */
enum found { FOUND_LOG, FOUND_CLIENTS, FOUND_IMAGE, FOUND_STRAYS, FOUND };

static const struct {
    const char *sweep;
    uint32_t damaged; /* enum vsr_io_store_damage */
    uint32_t strays;  /* Clients files that no log names. */
    uint32_t moved;   /* Files that the start sets aside. */
} founds[FOUND] = {
    {"damaged_log", VSR_IO_STORE_DAMAGED_LOG, 1, 3},
    {"damaged_clients", VSR_IO_STORE_DAMAGED_CLIENTS, 0, 2},
    {"damaged_image", VSR_IO_STORE_DAMAGED_IMAGE, 0, 2},
    {"strays", VSR_IO_STORE_NOT_DAMAGED, 2, 0},
};

/* A file whose bytes no start may lose. */
struct kept {
    char name[VSR_SIM_NAME_BYTES];
    size_t size;
    unsigned char bytes[KEPT_BYTES];
};

struct opener {
    uint32_t found; /* enum found */
    struct iow_group g;
    struct iow_node *n;
    struct iow_app *app;
    struct vsr_id checkpoint; /* Its log's, before the first crash. */
    uint64_t media;           /* on_media() then. */
    uint64_t acknowledged;    /* The last op of its log then. */
    struct kept kept[KEPT_FILES];
    uint32_t kept_count;
};

/* The group's messages as its engines submit them. */
static struct {
    const struct opener *o;
    bool owes;        /* The member's start owes a quorum recovery. */
    uint32_t answers; /* The peers that answered it, a bit for each. */
    uint32_t votes;   /* The member's, in this start. */
} wire;

/* Messages that promise or vouch for what the sender's log holds. */
static bool is_vote(uint32_t type)
{
    return type == VSR_MSG_PREPARE_OK || type == VSR_MSG_START_VIEW_CHANGE ||
           type == VSR_MSG_DO_VIEW_CHANGE || type == VSR_MSG_START_VIEW ||
           type == VSR_MSG_RECOVERY_RESPONSE || type == VSR_MSG_READ_ACK ||
           type == VSR_MSG_EPOCH_STARTED;
}

static void see_message(const struct iow_node *n, uint32_t type)
{
    struct vsr_status core;

    if (n != wire.o->n) {
        if (type == VSR_MSG_RECOVERY_RESPONSE) {
            wire.answers |= 1u << n->index;
        }
        return;
    }
    if (!is_vote(type)) {
        return;
    }
    wire.votes++;
    if (!wire.owes) {
        return;
    }
    vsr_io_replica_status(wire.o->app->replica, &core, NULL);
    if ((wire.answers & (wire.answers - 1)) == 0 || /* Fewer than two. */
        core.state == VSR_STATE_RECOVERING) {
        fprintf(stderr,
                "message %u before the quorum recovery: state %u, answers "
                "of %x\n",
                type, core.state, wire.answers);
        CHECK(false);
    }
}

/* A matcher that matches nothing and reads every SEND's frames: an engine
 * puts whole frames in a SEND, behind the dialer's preamble. */
static bool see_send(void *ctx, const struct vsr_io_sqe *sqe)
{
    static unsigned char bytes[FRAME_BYTES];
    const struct vsr_io_vec *vecs = sqe->addr;
    size_t size = 0;
    size_t at = 0;

    if (sqe->opcode != VSR_IO_SQE_SEND) {
        return false;
    }
    CHECK((sqe->op_flags & VSR_IO_SEND_VECTORED) != 0);
    for (uint32_t i = 0; i < sqe->length; ++i) {
        CHECK(vecs[i].length <= sizeof(bytes) - size);
        memcpy(bytes + size, vecs[i].base, vecs[i].length);
        size += vecs[i].length;
    }
    if (size >= 8 && vsr_io_get_u64(bytes) == VSR_IO_WIRE_MAGIC) {
        at = 8;
    }
    while (at < size) {
        struct vsr_io_wire_frame frame;
        struct vsr_io_wire_message message;

        CHECK(size - at >= sizeof(frame));
        memcpy(&frame, bytes + at, sizeof(frame));
        CHECK(frame.magic == VSR_IO_FRAME_MAGIC);
        at += sizeof(frame);
        CHECK(frame.length <= size - at);
        if (frame.kind == VSR_IO_FRAME_MESSAGE) {
            CHECK(frame.length >= sizeof(message));
            memcpy(&message, bytes + at, sizeof(message));
            see_message(ctx, message.type);
        }
        at += frame.length;
    }
    return false;
}

static void see_messages(struct iow_node *n)
{
    iow_rule(n, see_send, n, IOW_FAIL, 0, 1);
}

/* `name` is `of`, set aside: behind it are a dot and 16 lowercase hexadecimal
 * digits. */
static bool is_aside(const char *name, const char *of)
{
    size_t length = strlen(of);

    return strncmp(name, of, length) == 0 && name[length] == '.' &&
           strlen(name + length) == 17 &&
           strspn(name + length + 1, "0123456789abcdef") == 16;
}

static size_t file_read(const struct iow_app *app, const char *name,
                        unsigned char *bytes)
{
    char path[512];
    uint64_t size = 0;
    size_t got = 0;

    file_path(app, name, path, sizeof(path));
    CHECK(vsr_sim_file_size(iow.sim, app->node->index, path, &size) == 0);
    CHECK(size > 0 && size <= KEPT_BYTES);
    CHECK(vsr_sim_file_read(iow.sim, app->node->index, path, 0, bytes,
                            (size_t)size, &got) == 0);
    CHECK(got == size);
    return got;
}

static void keep_file(struct opener *o, const char *name)
{
    struct kept *k = &o->kept[o->kept_count];

    CHECK(o->kept_count < KEPT_FILES && strlen(name) < sizeof(k->name));
    memcpy(k->name, name, strlen(name) + 1);
    k->size = file_read(o->app, name, k->bytes);
    o->kept_count++;
}

/* Every file kept is in the directory once, byte for byte, under its name or
 * set aside. Returns how many are set aside. */
static uint32_t check_kept(const struct opener *o)
{
    static unsigned char bytes[KEPT_BYTES];
    uint32_t count = 0;
    uint32_t aside = 0;

    CHECK(vsr_sim_dir_count(iow.sim, o->n->index, o->app->path, &count) == 0);
    for (uint32_t k = 0; k < o->kept_count; ++k) {
        const struct kept *kept = &o->kept[k];
        uint32_t whole = 0;

        for (uint32_t i = 0; i < count; ++i) {
            char name[VSR_SIM_NAME_BYTES];
            uint64_t size = 0;
            bool moved;

            CHECK(vsr_sim_dir_entry(iow.sim, o->n->index, o->app->path, i, name,
                                    sizeof(name), &size) == 0);
            moved = is_aside(name, kept->name);
            if ((moved || strcmp(name, kept->name) == 0) &&
                size == kept->size &&
                file_read(o->app, name, bytes) == kept->size &&
                memcmp(bytes, kept->bytes, kept->size) == 0) {
                whole++;
                aside += moved ? 1 : 0;
            }
        }
        if (whole != 1) {
            fprintf(stderr, "%s: %u whole copies\n", kept->name, whole);
            CHECK(false);
        }
    }
    return aside;
}

static void damage(const struct opener *o, const char *name, uint64_t offset)
{
    char path[512];

    file_path(o->app, name, path, sizeof(path));
    CHECK(vsr_sim_file_corrupt(iow.sim, o->n->index, path, offset, 16) == 0);
}

/* What the case says the member's next start finds. The node is up, with no
 * replica yet, and everything here is on media. */
static void found_make(struct opener *o)
{
    char clients[VSR_IO_CLIENTS_NAME_BYTES];
    char name[VSR_IO_CLIENTS_NAME_BYTES];
    size_t header = 0;

    vsr_io_codec_clients_name(o->checkpoint, clients);
    switch ((enum found)o->found) {
    case FOUND_LOG:
        /* The first record of the log, which those behind it say was on
         * media. */
        CHECK(vsr_io_codec_segment_limit(&iow.limits, &header) == VSR_OK);
        header =
            (header + iow.block_bytes - 1) / iow.block_bytes * iow.block_bytes;
        damage(o, "log", 2 * (uint64_t)iow.block_bytes + header);
        break;
    case FOUND_CLIENTS:
        damage(o, clients, 0);
        break;
    case FOUND_IMAGE: /* Damaged already: iow_image_fault. */
    case FOUND_STRAYS:
    case FOUND:
    default:
        break;
    }
    keep_file(o, clients);
    for (uint32_t i = 0; i < founds[o->found].strays; ++i) {
        struct vsr_id id = {0x57A7 + i, 1};

        vsr_io_codec_clients_name(id, name);
        iow_make_file(o->n, o->app->path, name, o->kept[0].bytes,
                      (uint32_t)o->kept[0].size);
        if (o->found == FOUND_LOG) {
            keep_file(o, name);
        }
    }
    if (o->found == FOUND_STRAYS) {
        char cut[VSR_IO_CLIENTS_NAME_BYTES + 4]; /* A fetch cut off. */
        int written = snprintf(cut, sizeof(cut), "%s.tmp", clients);

        CHECK(written > 0 && (size_t)written < sizeof(cut));
        iow_make_file(o->n, o->app->path, cut, o->kept[0].bytes, 100);
    } else {
        keep_file(o, "log");
    }
}

/* The member's next start. */
static void opener_start(struct opener *o)
{
    wire.owes = o->found != FOUND_STRAYS || run.durability == VSR_REPLICATED;
    wire.answers = 0;
    wire.votes = 0;
    see_messages(o->n);
    o->app = iow_attach(o->n, 0, iow_cluster(3), o->n->index + 1, 3,
                        VSR_START_RECOVER);
}

/* A backup of a group of three with a checkpoint and a log behind it crashes,
 * all of it on media, and starts over what the case makes of its files. */
static void opener_open(struct opener *o, uint32_t found)
{
    const struct iow_app *primary;
    struct others all;
    struct vsr_io_store_status store;

    memset(o, 0, offsetof(struct opener, kept));
    o->kept_count = 0;
    o->found = found;
    open_world(3);
    /* As few receive buffers as two peers need: the world checks each. */
    iow.io_limits.links = 5;
    iow.io_limits.streams = 2;
    iow.io_limits.slabs = 64;
    o->g = iow_group_open(3, iow_cluster(3));
    iow_group_commit(&o->g, 2);
    (void)others_checkpoint(&o->g, NULL);
    iow_group_commit(&o->g, 2);
    primary = iow_group_primary(&o->g);
    CHECK(primary != NULL);
    all = (struct others){&o->g, NULL, committed_of(primary), false};
    CHECK(iow_run_until(others_reached, &all, 5000 * IOW_MS));
    iow_run_for(5 * IOW_MS); /* Replicated stores flush. */
    o->app = o->g.apps[(primary->node->index + 1) % 3];
    o->n = o->app->node;
    iow_sync_root(o->n);
    vsr_io_replica_status(o->app->replica, NULL, &store);
    o->checkpoint = o->app->replica->store.anchor.id;
    o->media = on_media(o->app);
    o->acknowledged = store.log_end - 1;
    CHECK(o->checkpoint.hi != 0 || o->checkpoint.lo != 0);
    CHECK(o->media == store.readable && o->acknowledged == all.op);
    wire.o = o;
    for (uint32_t i = 0; i < 3; ++i) {
        if (o->g.apps[i] != o->app) {
            see_messages(o->g.apps[i]->node);
        }
    }
    iow_crash(o->n);
    if (found == FOUND_IMAGE) {
        iow_image_fault(o->app, o->checkpoint, VSR_IO_CORRUPT);
    }
    iow_restart(o->n);
    found_make(o);
    watch(o->n);
    opener_start(o);
}

/* The start is over, and the directory holds what it should and nothing
 * else. Nothing of a log set aside reached the core. */
static void check_opened(const struct opener *o)
{
    const uint32_t moved = founds[o->found].moved;
    struct vsr_io_store_status store;

    check_healthy(o->app);
    CHECK(o->app->recovered);
    vsr_io_replica_status(o->app->replica, NULL, &store);
    CHECK(check_kept(o) == moved);
    CHECK(store.aside_files == moved);
    if (o->found == FOUND_STRAYS) {
        check_recovered_files(o->app);
        CHECK(store.damaged == VSR_IO_STORE_NOT_DAMAGED);
        CHECK(o->app->recovered_sequence >= o->media);
        CHECK(o->app->recovered_checkpoint.hi == o->checkpoint.hi &&
              o->app->recovered_checkpoint.lo == o->checkpoint.lo);
        CHECK(store.log_end > o->acknowledged);
    } else {
        CHECK(file_exists(o->app, "log"));
        CHECK(clients_files(o->app) == moved - 1);
        CHECK(o->app->recovered_sequence == 0);
    }
}

/* The member gets to NORMAL with what it had acknowledged, and the group goes
 * on with it. */
static void opener_finish(struct opener *o)
{
    struct others all = {&o->g, NULL, 0, false};
    uint64_t digest = 0;

    iow_group_commit(&o->g, 2);
    all.op = committed_of(iow_group_primary(&o->g));
    CHECK(all.op > o->acknowledged);
    CHECK(iow_run_until(others_reached, &all, 5000 * IOW_MS));
    for (uint32_t i = 0; i < 3; ++i) {
        check_healthy(o->g.apps[i]);
        CHECK(iow_app_normal(o->g.apps[i]));
    }
    CHECK(iow_history_at(iow_cluster(3), 0, o->app->applied_op, &digest));
    CHECK(o->app->digest == digest);
    CHECK(wire.votes > 0); /* The check of them saw some. */
    /* A quorum recovery may have replaced the checkpoint of a whole log. */
    CHECK(o->found == FOUND_STRAYS || check_kept(o) == founds[o->found].moved);
}

static void opener_at(uint32_t found, uint32_t at)
{
    static struct opener o;

    run.at = at;
    opener_open(&o, found);
    (void)iow_run_until(store_recovered, o.app, 5000 * IOW_MS);
    CHECK(iow.watch.halted);
    check_healthy(o.app);
    iow_crash(o.n);
    iow_watch_end();
    (void)check_kept(&o);
    iow_restart(o.n);
    opener_start(&o);
    CHECK(iow_run_until(store_recovered, o.app, 5000 * IOW_MS));
    check_opened(&o);
    opener_finish(&o);
    iow_close();
}

static uint32_t submitted(uint32_t opcode)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < events_count; ++i) {
        count +=
            events[i].kind == VSR_SIM_TRACE_SUBMIT && events[i].opcode == opcode
                ? 1
                : 0;
    }
    return count;
}

/* Every event from the start's first record to the one that makes the store
 * READY, which the records counted here must be among. */
static void opener_sweep(uint32_t found, uint32_t only)
{
    static struct opener o;
    const uint32_t moved = founds[found].moved;
    struct vsr_io_store_status store;
    uint32_t points = 0;

    run.at = 0;
    opener_open(&o, found);
    CHECK(iow_run_until(store_recovered, o.app, 5000 * IOW_MS));
    iow_watch_end();
    check_opened(&o);
    vsr_io_replica_status(o.app->replica, NULL, &store);
    CHECK(store.damaged == founds[found].damaged);
    /* The files set aside, then the log created in their stead. */
    CHECK(submitted(VSR_IO_SQE_RENAMEAT) == (moved > 0 ? moved + 1 : 0));
    CHECK(submitted(VSR_IO_SQE_UNLINKAT) ==
          (moved > 0 ? 0 : founds[found].strays + 1));
    CHECK(submitted(VSR_IO_SQE_GETDENTS) >= 2);
    CHECK(submitted(VSR_IO_SQE_FSYNC) >= (moved > 0 ? 2 : 1));
    opener_finish(&o);
    iow_close();
    for (uint32_t at = only != 0 ? only : 1;
         at <= (only != 0 ? only : events_count); ++at) {
        opener_at(found, at);
        points++;
    }
    printf("%s %s %s seed %" PRIu64 " keep %u: %u crashes, RENAMEAT %u, "
           "UNLINKAT %u, GETDENTS %u, FSYNC %u\n",
           run.sweep, durability_name(run.durability), sync_name(run.sync_mode),
           run.seed, run.keep, points, submitted(VSR_IO_SQE_RENAMEAT),
           submitted(VSR_IO_SQE_UNLINKAT), submitted(VSR_IO_SQE_GETDENTS),
           submitted(VSR_IO_SQE_FSYNC));
    CHECK(only != 0 || points == events_count);
    run.sweep = NULL;
}

/* -------------------------------------------------------------------------
 * The sweeps
 * ---------------------------------------------------------------------- */

static uint64_t seed_base;

static void begin(const char *sweep, uint32_t durability, uint8_t sync_mode,
                  uint64_t seed, uint32_t keep)
{
    run.durability = durability;
    run.sync_mode = sync_mode;
    run.seed = seed_base != 0 ? seed_base * 1000u + seed : seed;
    run.keep = keep;
    run.at = 0;
    run.sweep = sweep;
}

static const uint32_t durabilities[2] = {VSR_DURABLE, VSR_REPLICATED};
static const uint8_t sync_modes[2] = {VSR_IO_SYNC_DSYNC, VSR_IO_SYNC_FDATASYNC};

static void member_all(uint32_t keep, uint64_t seeds)
{
    for (uint64_t seed = 1; seed <= seeds; ++seed) {
        for (uint32_t d = 0; d < 2; ++d) {
            for (uint32_t s = 0; s < 2; ++s) {
                begin("member", durabilities[d], sync_modes[s], seed, keep);
                member_sweep(0);
            }
        }
    }
}

static void test_member(void)
{
    member_all(0, 1);
}

/* Some of what no fsync covered stays, so that a later change can outlive
 * an earlier one. */
static void test_member_keep(void)
{
    member_all(500000, 3);
}

static void test_first_sync(void)
{
    for (uint32_t s = 0; s < 2; ++s) {
        begin("first_sync", VSR_DURABLE, sync_modes[s], 1, 0);
        first_sync_sweep(0);
    }
}

static void test_fetch(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        begin("fetch", durabilities[d], VSR_IO_SYNC_FDATASYNC, 1, 0);
        fetch_sweep(0);
    }
}

/* The names that no FSYNC covered are lost, then kept. One sync mode, the one
 * with more records, for all but the damaged log: each sweep takes a second. */
static void opener_all(uint32_t found)
{
    for (uint32_t d = 0; d < 2; ++d) {
        for (uint32_t s = found == FOUND_LOG ? 0 : 1; s < 2; ++s) {
            for (uint32_t k = 0; k < 2; ++k) {
                begin(founds[found].sweep, durabilities[d], sync_modes[s], 1,
                      k * 1000000);
                opener_sweep(found, 0);
            }
        }
    }
}

static void test_damaged_log(void)
{
    opener_all(FOUND_LOG);
}

static void test_damaged_clients(void)
{
    opener_all(FOUND_CLIENTS);
}

static void test_damaged_image(void)
{
    opener_all(FOUND_IMAGE);
}

static void test_strays(void)
{
    opener_all(FOUND_STRAYS);
}

/* SWEEP DURABILITY SYNC SEED KEEP EVENT, as a failure prints them. */
static int replay(char **argv)
{
    uint32_t at = (uint32_t)strtoul(argv[6], NULL, 10);

    begin(argv[1],
          strcmp(argv[2], "durable") == 0 ? VSR_DURABLE : VSR_REPLICATED,
          strcmp(argv[3], "dsync") == 0 ? VSR_IO_SYNC_DSYNC
                                        : VSR_IO_SYNC_FDATASYNC,
          strtoull(argv[4], NULL, 10), (uint32_t)strtoul(argv[5], NULL, 10));
    if (strcmp(argv[1], "member") == 0) {
        member_sweep(at);
    } else if (strcmp(argv[1], "first_sync") == 0) {
        first_sync_sweep(at);
    } else if (strcmp(argv[1], "fetch") == 0) {
        fetch_sweep(at);
    } else {
        for (uint32_t i = 0; i < FOUND; ++i) {
            if (strcmp(argv[1], founds[i].sweep) == 0) {
                opener_sweep(i, at);
                return 0;
            }
        }
        return 2;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *only = getenv("IOW_TEST");
    const char *seed_env = getenv("IOW_SEED");

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(signal(SIGABRT, aborted) != SIG_ERR);
    if (argc > 1) {
        if (argc != 7) {
            fprintf(stderr,
                    "usage: %s [SWEEP DURABILITY SYNC SEED KEEP "
                    "EVENT]\n",
                    argv[0]);
            return 2;
        }
        return replay(argv);
    }
    seed_base = seed_env != NULL ? strtoull(seed_env, NULL, 10) : 0;
#define RUN(test)                                                              \
    do {                                                                       \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            test();                                                            \
            printf("%s: ok\n", #test);                                         \
        }                                                                      \
    } while (0)
    RUN(test_member);
    RUN(test_member_keep);
    RUN(test_first_sync);
    RUN(test_fetch);
    RUN(test_damaged_log);
    RUN(test_damaged_clients);
    RUN(test_damaged_image);
    RUN(test_strays);
#undef RUN
    return 0;
}
